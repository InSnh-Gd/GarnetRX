/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_rt_bvh8.cpp - Pure-native GFX12 BVH8 Acceleration Structure host
 * orchestrator, memory sizing/compaction planner, single-level HW-stack vs
 * MLAS software-stack traversal selector, GMNIRB1 Wave64 selector, and ordered
 * GFX12 PM4 compute dispatch + GL2/barrier stream emitter.
 */
#include "gm_native_rt_bvh8.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace gm::native {

namespace {

/* Locks the seven GFX12 BVH8 specialization constants baked by gm_bvh8_nir_baker
 * (SUBGROUP_SIZE_ID..AS_TYPE_OFFSET_ID) to the host header and planner layouts.
 * BUILD_FLAGS_ID (id 2) is baked per GMNIRB1 entry from the RADV build flags; the six
 * fixed values below must match the host header/planner layouts. */
static_assert(kNativeRtWave64SubgroupSize == 64u, "SUBGROUP_SIZE_ID drift");
static_assert(offsetof(NativeRtBvh8AccelHeader, aabb) == 8u, "BVH_BOUNDS_OFFSET_ID drift");
static_assert(offsetof(NativeRtBvh8AccelHeader, root_flags) == 4u, "ROOT_FLAGS_OFFSET_ID drift");
static_assert(offsetof(NativeRtBvh8AccelHeader, type) == 112u, "AS_TYPE_OFFSET_ID drift");
static_assert(kNativeRtMortonWorkgroupSize == 512u, "MORTON_SORT_WORKGROUP_SIZE_ID drift");
static_assert(kNativeRtMortonKvsPerThread == 2u, "MORTON_SORT_KVS_PER_THREAD_ID drift");

bool checked_add_u64(uint64_t a, uint64_t b, uint64_t &out) {
    if (b > std::numeric_limits<uint64_t>::max() - a)
        return false;
    out = a + b;
    return true;
}

bool checked_mul_u64(uint64_t a, uint64_t b, uint64_t &out) {
    if (a != 0ull && b > std::numeric_limits<uint64_t>::max() / a)
        return false;
    out = a * b;
    return true;
}

bool checked_align_up_u64(uint64_t v, uint64_t align, uint64_t &out) {
    if (align == 0ull || (align & (align - 1ull)) != 0ull)
        return false;
    uint64_t tmp = 0ull;
    if (!checked_add_u64(v, align - 1ull, tmp))
        return false;
    out = tmp & ~(align - 1ull);
    return true;
}

uint32_t div_round_up_u32(uint32_t n, uint32_t d) {
    if (n == 0u || d == 0u)
        return 0u;
    return static_cast<uint32_t>((static_cast<uint64_t>(n) + static_cast<uint64_t>(d) - 1ull) /
                                 static_cast<uint64_t>(d));
}

uint32_t ceil_log2_u32(uint32_t v) {
    if (v <= 1u)
        return 0u;
    uint32_t r = 0u;
    uint32_t x = v - 1u;
    while (x > 0u) {
        x >>= 1u;
        ++r;
    }
    return r;
}

bool is_aligned_va(uint64_t va, uint64_t align) {
    return va != 0ull && align != 0ull && ((va & (align - 1ull)) == 0ull);
}

bool ranges_overlap(uint64_t a_base, uint64_t a_size, uint64_t b_base, uint64_t b_size) {
    if (a_size == 0ull || b_size == 0ull)
        return false;
    uint64_t a_end = 0ull;
    uint64_t b_end = 0ull;
    if (!checked_add_u64(a_base, a_size, a_end) || !checked_add_u64(b_base, b_size, b_end))
        return true; /* Treat wrap-around as overlapping (fail closed). */
    return a_base < b_end && b_base < a_end;
}

bool validate_va_range(uint64_t va, uint64_t bytes, uint64_t align, NativeRtBvh8Status &err) {
    if (va == 0ull) {
        err = NativeRtBvh8Status::MisalignedVa;
        return false;
    }
    if (!gm_native_va_is_canonical_48(va)) {
        err = NativeRtBvh8Status::NonCanonicalVa;
        return false;
    }
    if (!is_aligned_va(va, align)) {
        err = NativeRtBvh8Status::MisalignedVa;
        return false;
    }
    uint64_t end = 0ull;
    if (!checked_add_u64(va, bytes, end)) {
        err = NativeRtBvh8Status::ArithmeticOverflow;
        return false;
    }
    if (bytes > 0ull && !gm_native_va_is_canonical_48(end - 1ull)) {
        err = NativeRtBvh8Status::NonCanonicalVa;
        return false;
    }
    return true;
}

bool is_valid_curve_cp_count(NativeRtCurveBasis basis, uint32_t seg_cp_count) {
    switch (basis) {
    case NativeRtCurveBasis::Linear:     return seg_cp_count == 2u;
    case NativeRtCurveBasis::CatmullRom: return seg_cp_count == 4u;
    case NativeRtCurveBasis::BSpline:
    case NativeRtCurveBasis::Bezier:     return seg_cp_count == 3u || seg_cp_count == 4u;
    }
    return false;
}

uint32_t instance_desc_min_stride(NativeRtInstanceDescFormat fmt) {
    switch (fmt) {
    case NativeRtInstanceDescFormat::Default:        return 64u;
    case NativeRtInstanceDescFormat::UserId:         return 68u;
    case NativeRtInstanceDescFormat::Motion:         return 44u;
    case NativeRtInstanceDescFormat::Indirect:       return 72u;
    case NativeRtInstanceDescFormat::IndirectMotion: return 48u;
    }
    return 0u;
}

bool is_motion_geometry(NativeRtGeometryKind k) {
    return k == NativeRtGeometryKind::MotionTriangles ||
           k == NativeRtGeometryKind::MotionAabbs ||
           k == NativeRtGeometryKind::MotionCurves;
}

bool is_curve_geometry(NativeRtGeometryKind k) {
    return k == NativeRtGeometryKind::Curves || k == NativeRtGeometryKind::MotionCurves;
}

uint32_t motion_prim_stride(NativeRtGeometryKind k) {
    switch (k) {
    case NativeRtGeometryKind::MotionTriangles: return kNativeRtMotionTriStrideBytes;
    case NativeRtGeometryKind::MotionAabbs:     return kNativeRtMotionAabbStrideBytes;
    case NativeRtGeometryKind::MotionCurves:    return kNativeRtMotionCurveStrideBytes;
    default:                                    return 0u;
    }
}

bool validate_motion_spec(const NativeRtMotionSpec &m) {
    if (m.keyframe_count == 0u || m.keyframe_count > kNativeRtMaxMotionKeyframes)
        return false;
    if (!std::isfinite(m.start_time) || !std::isfinite(m.end_time))
        return false;
    if (m.start_time > m.end_time)
        return false;
    return true;
}

bool validate_curve_spec(const NativeRtCurveSpec &c, uint32_t seg_count) {
    if (!is_valid_curve_cp_count(c.basis, c.segment_control_point_count))
        return false;
    if (c.sub_splits == 0u || c.sub_splits > kNativeRtMaxCurveSubSplits)
        return false;
    if (seg_count > 0u && c.control_point_count < c.segment_control_point_count)
        return false;
    if (c.control_point_stride < 4u || (c.control_point_stride & 1u) != 0u)
        return false;
    if (c.radius_stride < 2u || (c.radius_stride & 1u) != 0u)
        return false;
    return true;
}

/* GFX12 COMPUTE_DISPATCH_INITIATOR.USE_THREAD_DIMENSIONS: indirect x/y/z carry
 * invocation counts instead of workgroup counts (matches radv_compute_dispatch
 * for unaligned indirect BVH8 passes). */
constexpr uint32_t kGfx12DispUseThreadDimensions = 1u << 5u;

bool emit_dispatch_indirect_ex(gm_native_compute_encoder_t *enc,
                               const gm_native_compute_dispatch_t *d,
                               uint64_t indirect_va,
                               bool use_thread_dimensions,
                               bool ordered) {
    if (!enc || !enc->ib || !gm_native_validate_dispatch_common(d, false))
        return false;
    if (indirect_va == 0ull || (indirect_va & 3ull) != 0ull ||
        !gm_native_va_is_canonical_48(indirect_va)) {
        return false;
    }
    if (!gm_native_encoder_flush_state_and_reserve(enc, d, 4u))
        return false;

    uint32_t initiator =
        (d->wave_size == 32u) ? GM_NATIVE_DISP_INITIATOR_W32 : GM_NATIVE_DISP_INITIATOR_W64;
    if (use_thread_dimensions)
        initiator |= kGfx12DispUseThreadDimensions;
    /* RADV clears ORDER_MODE for .ordered ray-tracing passes (wave launch in order). */
    if (ordered)
        initiator &= ~GM_NATIVE_DISP_ORDER_MODE;

    gm_native_ib_put(enc->ib, gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_DISPATCH_INDIRECT, 2u));
    gm_native_ib_put(enc->ib, static_cast<uint32_t>(indirect_va & 0xFFFFFFFFull));
    gm_native_ib_put(enc->ib, static_cast<uint32_t>(indirect_va >> 32u));
    gm_native_ib_put(enc->ib, initiator);
    enc->ib->dispatches_emitted++;
    enc->indirect_dispatches++;
    return true;
}

bool emit_dispatch_direct_ex(gm_native_compute_encoder_t *enc,
                             const gm_native_compute_dispatch_t *d,
                             uint32_t start_x_wg,
                             bool ordered) {
    if (!enc || !enc->ib || !gm_native_validate_dispatch_common(d, true))
        return false;
    if (!gm_native_encoder_flush_state_and_reserve(enc, d, 5u))
        return false;

    uint32_t initiator =
        (d->wave_size == 32u) ? GM_NATIVE_DISP_INITIATOR_W32 : GM_NATIVE_DISP_INITIATOR_W64;
    if (ordered)
        initiator &= ~GM_NATIVE_DISP_ORDER_MODE;
    if (start_x_wg != 0u) {
        if (!gm_native_ib_reserve(enc->ib, 5u))
            return false;
        const uint32_t starts[3] = {start_x_wg, 0u, 0u};
        gm_native_ib_emit_sh_seq(enc->ib, GM_NATIVE_R_00B810_COMPUTE_START_X, starts, 3u);
        /* With non-zero start offsets the packet X/Y/Z are end values, not counts. */
        initiator &= ~GM_NATIVE_DISP_FORCE_START_AT_000;
    }

    gm_native_ib_put(enc->ib, gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_DISPATCH_DIRECT, 3u));
    gm_native_ib_put(enc->ib, start_x_wg + d->groups[0]);
    gm_native_ib_put(enc->ib, d->groups[1]);
    gm_native_ib_put(enc->ib, d->groups[2]);
    gm_native_ib_put(enc->ib, initiator);
    enc->ib->dispatches_emitted++;
    enc->direct_dispatches++;
    return true;
}

} // namespace

const char *native_rt_bvh8_status_name(NativeRtBvh8Status status) {
    switch (status) {
    case NativeRtBvh8Status::Ok:                      return "Ok";
    case NativeRtBvh8Status::InvalidArg:              return "InvalidArg";
    case NativeRtBvh8Status::UnsupportedGeometryKind: return "UnsupportedGeometryKind";
    case NativeRtBvh8Status::UnsupportedCountOrLimit: return "UnsupportedCountOrLimit";
    case NativeRtBvh8Status::ArithmeticOverflow:      return "ArithmeticOverflow";
    case NativeRtBvh8Status::MisalignedVa:            return "MisalignedVa";
    case NativeRtBvh8Status::NonCanonicalVa:          return "NonCanonicalVa";
    case NativeRtBvh8Status::OverlappingMemoryRange:  return "OverlappingMemoryRange";
    case NativeRtBvh8Status::BufferTooSmall:          return "BufferTooSmall";
    case NativeRtBvh8Status::InvalidCurveConfig:      return "InvalidCurveConfig";
    case NativeRtBvh8Status::InvalidMotionConfig:     return "InvalidMotionConfig";
    case NativeRtBvh8Status::InvalidInstanceConfig:   return "InvalidInstanceConfig";
    case NativeRtBvh8Status::UnsupportedMlasDepth:    return "UnsupportedMlasDepth";
    case NativeRtBvh8Status::BundleNotLoaded:         return "BundleNotLoaded";
    case NativeRtBvh8Status::BundleEntryMissing:      return "BundleEntryMissing";
    case NativeRtBvh8Status::BundleEntryWrongKind:    return "BundleEntryWrongKind";
    case NativeRtBvh8Status::BundleWave64Violation:   return "BundleWave64Violation";
    case NativeRtBvh8Status::InvalidGpuProfile:       return "InvalidGpuProfile";
    case NativeRtBvh8Status::Pm4EmitFailed:           return "Pm4EmitFailed";
    }
    return "Unknown";
}

const char *native_rt_bvh8_pass_entry_name(NativeRtBvh8Pass pass) {
    switch (pass) {
    case NativeRtBvh8Pass::InstanceTranspose:  return "rt_instance_transpose";
    case NativeRtBvh8Pass::CurvesExpand:       return "bvh8_curves_expand";
    case NativeRtBvh8Pass::MotionBlasExpand:   return "bvh8_motion_blas";
    case NativeRtBvh8Pass::MotionTlasExpand:   return "bvh8_motion_tlas";
    case NativeRtBvh8Pass::Leaf:               return "bvh8_leaf";
    case NativeRtBvh8Pass::MortonSort32:       return "bvh8_morton_sort_32";
    case NativeRtBvh8Pass::MortonSort64:       return "bvh8_morton_sort_64";
    case NativeRtBvh8Pass::PairTriangles:      return "bvh8_pair_triangles";
    case NativeRtBvh8Pass::IdPrefixSum:        return "bvh8_id_prefix_sum";
    case NativeRtBvh8Pass::LbvhMain:           return "bvh8_lbvh_main";
    case NativeRtBvh8Pass::LbvhGenerateIr:     return "bvh8_lbvh_generate_ir";
    case NativeRtBvh8Pass::Ploc:               return "bvh8_ploc";
    case NativeRtBvh8Pass::Hploc:              return "bvh8_hploc";
    case NativeRtBvh8Pass::Encode:             return "bvh8_encode_batch";
    case NativeRtBvh8Pass::EncodeGeneric:      return "bvh8_encode_generic";
    case NativeRtBvh8Pass::EncodeOffsets:      return "bvh8_encode_offsets";
    case NativeRtBvh8Pass::EncodePair:         return "bvh8_encode_pair";
    case NativeRtBvh8Pass::EncodeCompact:      return "bvh8_encode_compact";
    case NativeRtBvh8Pass::EncodeCompactRetry: return "bvh8_encode_compact_retry";
    case NativeRtBvh8Pass::HeaderInit:         return "bvh8_header";
    case NativeRtBvh8Pass::Update:             return "bvh8_update";
    case NativeRtBvh8Pass::Copy:               return "bvh8_copy";
    case NativeRtBvh8Pass::CopyAddrs:          return "bvh8_copy_addrs";
    case NativeRtBvh8Pass::Count:              break;
    }
    return nullptr;
}

Gmnirb1ShaderKind native_rt_bvh8_pass_expected_kind(NativeRtBvh8Pass pass) {
    if (pass == NativeRtBvh8Pass::InstanceTranspose)
        return Gmnirb1ShaderKind::ClassA_Mtl4;
    return kGmnirb1KindClassBRtBvh8;
}

bool native_rt_bvh8_pass_requires_wave64(NativeRtBvh8Pass pass) {
    /* All Mesa GFX12 BVH8 kernels and Class B RT kernels require Wave64 (subgroupSize=64). */
    return pass != NativeRtBvh8Pass::InstanceTranspose && pass != NativeRtBvh8Pass::Count;
}

NativeRtBvh8Status native_rt_bvh8_plan_memory(const NativeRtBvh8BuildRequest &req,
                                              NativeRtBvh8MemoryPlan &out_plan) {
    out_plan = {};
    if ((req.usage_flags & ~NATIVE_RT_USAGE_KNOWN_MASK) != 0u)
        return NativeRtBvh8Status::InvalidArg;

    const bool is_instance_level =
        (req.level == NativeRtAsLevel::Tlas || req.level == NativeRtAsLevel::Mdlas);
    const bool allow_refit = (req.usage_flags & NATIVE_RT_USAGE_ALLOW_REFIT) != 0u;
    const bool prefer_fast_build = (req.usage_flags & NATIVE_RT_USAGE_PREFER_FAST_BUILD) != 0u;
    const bool allow_data_access = (req.usage_flags & NATIVE_RT_USAGE_ALLOW_DATA_ACCESS) != 0u;

    if (req.mode == NativeRtBuildMode::Refit && is_instance_level) {
        /* TLAS/MDLAS refit rebuilds topology on GFX12 (matches Mesa radv_acceleration_structure). */
    }

    uint64_t total_leaves_u64 = 0ull;
    uint64_t sidecar_bytes = 0ull;
    uint64_t aux_aabb_bytes = 0ull;
    uint64_t inst_staging_bytes = 0ull;
    bool all_static_triangles = !is_instance_level;
    bool needs_curve = false;
    bool needs_motion = false;
    bool needs_inst_transpose = false;
    uint32_t geom_count_for_update = 1u;

    if (is_instance_level) {
        if (!req.geometries.empty())
            return NativeRtBvh8Status::InvalidInstanceConfig;
        const auto &inst = req.instances;
        if (inst.instance_count == 0u || inst.instance_count > kNativeRtMaxInstances)
            return NativeRtBvh8Status::UnsupportedCountOrLimit;

        const uint32_t min_stride = instance_desc_min_stride(inst.format);
        if (min_stride == 0u || inst.stride_bytes < min_stride || (inst.stride_bytes & 3u) != 0u)
            return NativeRtBvh8Status::InvalidInstanceConfig;
        if (inst.matrix_layout != NativeRtMatrixLayout::ColumnMajor &&
            inst.matrix_layout != NativeRtMatrixLayout::RowMajor) {
            return NativeRtBvh8Status::InvalidInstanceConfig;
        }

        const bool is_motion_inst =
            (inst.format == NativeRtInstanceDescFormat::Motion ||
             inst.format == NativeRtInstanceDescFormat::IndirectMotion ||
             inst.has_motion_transforms);
        if (is_motion_inst) {
            needs_motion = true;
            if (inst.motion_transform_count == 0u ||
                inst.motion_transform_count > kNativeRtMaxInstances * 4u) {
                return NativeRtBvh8Status::InvalidMotionConfig;
            }
            /* Sidecar: 32B header + instance_count * 64B meta + motion_transform_count * 64B SRT/4x3. */
            uint64_t meta_bytes = 0ull;
            uint64_t xform_bytes = 0ull;
            if (!checked_mul_u64(inst.instance_count, kNativeRtMotionTlasInstBytes, meta_bytes) ||
                !checked_mul_u64(inst.motion_transform_count, 64ull, xform_bytes) ||
                !checked_add_u64(kNativeRtMotionTlasHeaderBytes, meta_bytes, sidecar_bytes) ||
                !checked_add_u64(sidecar_bytes, xform_bytes, sidecar_bytes) ||
                !checked_align_up_u64(sidecar_bytes, kNativeRtAsAlignBytes, sidecar_bytes)) {
                return NativeRtBvh8Status::ArithmeticOverflow;
            }
        }

        /* Class A instance transpose is only required for Metal column-major 4x3 records;
         * row-major 3x4 records already match the GFX12 BVH8 input layout. Motion TLAS
         * expansion still stages its output even when no transpose is scheduled. */
        needs_inst_transpose = (inst.matrix_layout == NativeRtMatrixLayout::ColumnMajor);
        if (needs_inst_transpose || is_motion_inst) {
            if (!checked_mul_u64(inst.instance_count, kNativeRtBvh8HwInstInputBytes,
                                 inst_staging_bytes) ||
                !checked_align_up_u64(inst_staging_bytes, kNativeRtScratchAlignBytes,
                                      inst_staging_bytes)) {
                return NativeRtBvh8Status::ArithmeticOverflow;
            }
        }

        if (req.require_va_validation) {
            NativeRtBvh8Status va_err = NativeRtBvh8Status::Ok;
            uint64_t src_inst_bytes = 0ull;
            if (!checked_mul_u64(inst.instance_count, inst.stride_bytes, src_inst_bytes))
                return NativeRtBvh8Status::ArithmeticOverflow;
            if (!validate_va_range(inst.instances_va, src_inst_bytes, 4ull, va_err))
                return va_err;
            if (inst.blas_table_count == 0u ||
                !validate_va_range(inst.blas_table_va,
                                   static_cast<uint64_t>(inst.blas_table_count) * 16ull, 8ull,
                                   va_err)) {
                return va_err == NativeRtBvh8Status::Ok ? NativeRtBvh8Status::InvalidInstanceConfig
                                                        : va_err;
            }
            if (is_motion_inst &&
                !validate_va_range(inst.motion_transforms_va,
                                   static_cast<uint64_t>(inst.motion_transform_count) * 48ull,
                                   16ull, va_err)) {
                return va_err;
            }
        }

        total_leaves_u64 = inst.instance_count;
        geom_count_for_update = 1u;
    } else {
        /* BLAS */
        if (req.geometries.empty() || req.geometries.size() > kNativeRtMaxGeometries)
            return NativeRtBvh8Status::UnsupportedCountOrLimit;

        geom_count_for_update = static_cast<uint32_t>(req.geometries.size());
        const bool first_is_tri = (req.geometries[0].kind == NativeRtGeometryKind::Triangles);
        all_static_triangles = first_is_tri;

        for (const auto &g : req.geometries) {
            if (g.kind == NativeRtGeometryKind::Instances)
                return NativeRtBvh8Status::UnsupportedGeometryKind;
            if (g.primitive_count == 0u || g.primitive_count > kNativeRtMaxPrimitives)
                return NativeRtBvh8Status::UnsupportedCountOrLimit;

            if (g.kind != NativeRtGeometryKind::Triangles)
                all_static_triangles = false;

            if (g.index_bytes != 0u && g.index_bytes != 2u && g.index_bytes != 4u)
                return NativeRtBvh8Status::InvalidArg;

            uint64_t geom_leaves = g.primitive_count;
            if (is_curve_geometry(g.kind)) {
                if (!validate_curve_spec(g.curve, g.primitive_count))
                    return NativeRtBvh8Status::InvalidCurveConfig;
                needs_curve = true;
                if (!checked_mul_u64(g.primitive_count, g.curve.sub_splits, geom_leaves))
                    return NativeRtBvh8Status::ArithmeticOverflow;
                uint64_t curve_sidecar = 0ull;
                uint64_t curve_aabbs = 0ull;
                if (!checked_mul_u64(g.primitive_count, kNativeRtCurveSegmentSidecarBytes,
                                     curve_sidecar) ||
                    !checked_mul_u64(geom_leaves, kNativeRtBvh8AabbBytes, curve_aabbs) ||
                    !checked_add_u64(sidecar_bytes, curve_sidecar, sidecar_bytes) ||
                    !checked_add_u64(aux_aabb_bytes, curve_aabbs, aux_aabb_bytes)) {
                    return NativeRtBvh8Status::ArithmeticOverflow;
                }
            }

            if (is_motion_geometry(g.kind)) {
                if (!validate_motion_spec(g.motion))
                    return NativeRtBvh8Status::InvalidMotionConfig;
                needs_motion = true;
                const uint32_t pstride = motion_prim_stride(g.kind);
                uint64_t kf_prims = 0ull;
                uint64_t payload_bytes = 0ull;
                uint64_t geom_motion_bytes = 0ull;
                uint64_t union_aabbs = 0ull;
                if (!checked_mul_u64(g.primitive_count, g.motion.keyframe_count, kf_prims) ||
                    !checked_mul_u64(kf_prims, pstride, payload_bytes) ||
                    !checked_add_u64(kNativeRtMotionGeomHeaderBytes, payload_bytes,
                                     geom_motion_bytes) ||
                    !checked_add_u64(sidecar_bytes, geom_motion_bytes, sidecar_bytes) ||
                    !checked_mul_u64(geom_leaves, kNativeRtBvh8AabbBytes, union_aabbs) ||
                    !checked_add_u64(aux_aabb_bytes, union_aabbs, aux_aabb_bytes)) {
                    return NativeRtBvh8Status::ArithmeticOverflow;
                }
            }

            if (g.kind == NativeRtGeometryKind::Triangles) {
                if (g.vertex_stride < 8u || (g.vertex_stride & 1u) != 0u)
                    return NativeRtBvh8Status::InvalidArg;
            } else if (g.kind == NativeRtGeometryKind::Aabbs) {
                if (g.vertex_stride < kNativeRtBvh8AabbBytes || (g.vertex_stride & 3u) != 0u)
                    return NativeRtBvh8Status::InvalidArg;
            }

            if (req.require_va_validation) {
                NativeRtBvh8Status va_err = NativeRtBvh8Status::Ok;
                const uint64_t data_align = (g.kind == NativeRtGeometryKind::Aabbs) ? 8ull : 4ull;
                if (!validate_va_range(g.data_va, g.vertex_stride, data_align, va_err))
                    return va_err;
                if (g.index_bytes != 0u) {
                    uint64_t idx_bytes = 0ull;
                    if (!checked_mul_u64(g.primitive_count, g.index_bytes, idx_bytes))
                        return NativeRtBvh8Status::ArithmeticOverflow;
                    if (!validate_va_range(g.index_va, idx_bytes, g.index_bytes, va_err))
                        return va_err;
                }
                if (g.has_transform) {
                    if (!validate_va_range(g.transform_va, 48ull, 16ull, va_err))
                        return va_err;
                }
                if (is_curve_geometry(g.kind) || is_motion_geometry(g.kind)) {
                    if (!validate_va_range(g.aux_va, 8ull, 4ull, va_err))
                        return va_err;
                }
            }

            if (!checked_add_u64(total_leaves_u64, geom_leaves, total_leaves_u64))
                return NativeRtBvh8Status::ArithmeticOverflow;
            if (total_leaves_u64 > kNativeRtMaxPrimitives)
                return NativeRtBvh8Status::UnsupportedCountOrLimit;
        }

        if (sidecar_bytes > 0ull &&
            !checked_align_up_u64(sidecar_bytes, kNativeRtAsAlignBytes, sidecar_bytes)) {
            return NativeRtBvh8Status::ArithmeticOverflow;
        }
        if (aux_aabb_bytes > 0ull &&
            !checked_align_up_u64(aux_aabb_bytes, kNativeRtScratchAlignBytes, aux_aabb_bytes)) {
            return NativeRtBvh8Status::ArithmeticOverflow;
        }
    }

    const uint32_t leaf_count = static_cast<uint32_t>(total_leaves_u64);
    const uint32_t ir_internal_count = (leaf_count > 2u ? leaf_count : 2u) - 1u;

    /* Select Mesa GFX12 BVH8 internal builder algorithm (matches radv_get_build_config). */
    NativeRtInternalBuilder builder = NativeRtInternalBuilder::Lbvh;
    bool u64_keys = false;
    if (req.mode == NativeRtBuildMode::Refit && !is_instance_level) {
        builder = NativeRtInternalBuilder::Update;
    } else if (is_instance_level) {
        /* radv_get_build_config forces HPLOC + 64-bit keys for every instance-bearing build. */
        builder = NativeRtInternalBuilder::Hploc;
        u64_keys = true;
    } else if (leaf_count <= 4u || prefer_fast_build || allow_refit) {
        builder = NativeRtInternalBuilder::Lbvh;
    } else {
        builder = NativeRtInternalBuilder::Ploc;
    }

    /* GFX12 BVH8 encode variants mirror RADV build flags. Batch compression is for
     * non-updatable triangles. Updatable triangles use the in-encode pair variant.
     * AABBs, curves, motion and instance builds use generic variants, with the
     * leaf-offset specialization reserved for data access and instance-bearing AS. */
    const bool write_leaf_node_offsets = allow_data_access || is_instance_level;
    const bool pair_compress = all_static_triangles && allow_refit && !allow_data_access;
    const bool batch_compress = all_static_triangles && !allow_data_access && !allow_refit;

    /* Exact GFX12 BVH8 internal node count (CalcAccelStructInternalNodeCount from Mesa). */
    const uint64_t max_children = 8ull;
    const uint64_t min_children_last = (pair_compress || batch_compress) ? 3ull : 2ull;
    uint64_t hw_internal_u64 = 0ull;
    if (!checked_mul_u64(leaf_count, max_children, hw_internal_u64))
        return NativeRtBvh8Status::ArithmeticOverflow;
    hw_internal_u64 = (hw_internal_u64 / (min_children_last * (max_children - 1ull))) + 1ull;
    if (hw_internal_u64 > std::numeric_limits<uint32_t>::max())
        return NativeRtBvh8Status::ArithmeticOverflow;
    const uint32_t hw_internal_count = static_cast<uint32_t>(hw_internal_u64);

    const uint32_t hw_leaf_count =
        batch_compress ? div_round_up_u32(leaf_count, 2u) : leaf_count;
    const uint64_t bvh_leaf_size =
        is_instance_level ? kNativeRtBvh8InstanceLeafBytes : kNativeRtBvh8NodeBytes;

    /* Exact AS destination buffer layout (matches radv_get_acceleration_structure_layout). */
    uint64_t as_off = kNativeRtBvh8HeaderBytes;
    const uint64_t leaf_node_offsets_off = as_off;
    if (write_leaf_node_offsets) {
        uint64_t lno_bytes = 0ull;
        if (!checked_mul_u64(leaf_count, 4ull, lno_bytes) ||
            !checked_add_u64(as_off, lno_bytes, as_off)) {
            return NativeRtBvh8Status::ArithmeticOverflow;
        }
    }

    uint64_t bvh_offset = 0ull;
    if (!checked_align_up_u64(as_off, kNativeRtBvhOffsetAlignBytes, bvh_offset))
        return NativeRtBvh8Status::ArithmeticOverflow;
    as_off = bvh_offset;

    /* Root BVH8 box node (128B). */
    if (!checked_add_u64(as_off, kNativeRtBvh8NodeBytes, as_off))
        return NativeRtBvh8Status::ArithmeticOverflow;

    uint64_t leaf_nodes_bytes = 0ull;
    uint64_t rem_internal_bytes = 0ull;
    if (!checked_mul_u64(hw_leaf_count, bvh_leaf_size, leaf_nodes_bytes) ||
        !checked_mul_u64(hw_internal_count - 1u, kNativeRtBvh8NodeBytes, rem_internal_bytes)) {
        return NativeRtBvh8Status::ArithmeticOverflow;
    }

    uint64_t leaf_nodes_offset = 0ull;
    uint64_t internal_nodes_offset = 0ull;
    if (!batch_compress) {
        leaf_nodes_offset = as_off;
        if (!checked_add_u64(as_off, leaf_nodes_bytes, as_off))
            return NativeRtBvh8Status::ArithmeticOverflow;
        internal_nodes_offset = as_off;
        if (!checked_add_u64(as_off, rem_internal_bytes, as_off))
            return NativeRtBvh8Status::ArithmeticOverflow;
    } else {
        internal_nodes_offset = as_off;
        if (!checked_add_u64(as_off, rem_internal_bytes, as_off))
            return NativeRtBvh8Status::ArithmeticOverflow;
        leaf_nodes_offset = as_off;
        if (!checked_add_u64(as_off, leaf_nodes_bytes, as_off))
            return NativeRtBvh8Status::ArithmeticOverflow;
    }

    uint64_t result_bytes = 0ull;
    if (!checked_align_up_u64(as_off, kNativeRtAsAlignBytes, result_bytes))
        return NativeRtBvh8Status::ArithmeticOverflow;

    /* Conservative lower bound on compacted AS size: header + bvh_offset + root +
     * optimal 8-way packed internals + compacted leaves (at least 1 node per 8 leaves for tri). */
    const uint32_t min_compacted_internals =
        (leaf_count <= 8u) ? 1u : (div_round_up_u32(leaf_count, 7u));
    const uint32_t min_compacted_leaves =
        all_static_triangles ? div_round_up_u32(leaf_count, 4u) : hw_leaf_count;
    uint64_t comp_bytes = bvh_offset;
    uint64_t comp_int_b = 0ull;
    uint64_t comp_leaf_b = 0ull;
    if (!checked_mul_u64(min_compacted_internals, kNativeRtBvh8NodeBytes, comp_int_b) ||
        !checked_mul_u64(min_compacted_leaves, bvh_leaf_size, comp_leaf_b) ||
        !checked_add_u64(comp_bytes, comp_int_b, comp_bytes) ||
        !checked_add_u64(comp_bytes, comp_leaf_b, comp_bytes) ||
        !checked_align_up_u64(comp_bytes, kNativeRtAsAlignBytes, comp_bytes)) {
        return NativeRtBvh8Status::ArithmeticOverflow;
    }
    if (comp_bytes > result_bytes)
        comp_bytes = result_bytes;

    /* Exact Build Scratch Layout (matches vk_acceleration_structure_build_state_init). */
    const uint32_t morton_kvs_per_wg = kNativeRtMortonWorkgroupSize * kNativeRtMortonKvsPerThread;
    const uint32_t morton_dispatch = div_round_up_u32(leaf_count, morton_kvs_per_wg);
    const uint32_t morton_passes = ceil_log2_u32(morton_dispatch) + 1u;
    const uint64_t morton_internal_bytes =
        static_cast<uint64_t>(morton_passes) * kNativeRtBvh8MortonReadyBytes;

    const uint64_t keyval_bytes = u64_keys ? kNativeRtBvh8Key64PairBytes : kNativeRtBvh8Key32PairBytes;
    uint64_t sort_buf_bytes = 0ull;
    if (!checked_mul_u64(leaf_count, keyval_bytes, sort_buf_bytes))
        return NativeRtBvh8Status::ArithmeticOverflow;

    uint64_t ploc_scratch = 0ull;
    uint64_t hploc_scratch = 0ull;
    uint64_t lbvh_scratch = 0ull;
    if (builder == NativeRtInternalBuilder::Ploc) {
        ploc_scratch = static_cast<uint64_t>(div_round_up_u32(leaf_count, kNativeRtPlocWorkgroupSize)) *
                       kNativeRtBvh8PrefixPartBytes;
    } else if (builder == NativeRtInternalBuilder::Hploc) {
        hploc_scratch = static_cast<uint64_t>(ir_internal_count) * 4ull;
    } else {
        lbvh_scratch = static_cast<uint64_t>(ir_internal_count) * kNativeRtBvh8LbvhNodeInfoBytes;
    }

    uint64_t encode_scratch_bytes = 0ull;
    if (batch_compress) {
        if (!checked_mul_u64(leaf_count, kNativeRtBvh8TriEncodeTaskBytes + 4ull,
                             encode_scratch_bytes)) {
            return NativeRtBvh8Status::ArithmeticOverflow;
        }
    }

    /* Match the baked Mesa shaders' runtime vk_ir_node_size(): baked Leaf/Encode build flags
     * omit VK_BUILD_FLAG_HAS_QUADS, so triangle leaves are 68B (vk_ir_triangle_node), AABBs and
     * curve/motion-expanded leaves are 32B, and instances are 104B. */
    uint64_t ir_leaf_size = kNativeRtBvh8IrAabbNodeBytes;
    if (is_instance_level)
        ir_leaf_size = kNativeRtBvh8IrInstanceNodeBytes;
    else if (!req.geometries.empty() &&
             req.geometries[0].kind == NativeRtGeometryKind::Triangles)
        ir_leaf_size = kNativeRtBvh8IrTriangleNodeBytes;

    uint64_t ir_leaves_bytes = 0ull;
    uint64_t ir_internals_bytes = 0ull;
    if (!checked_mul_u64(leaf_count, ir_leaf_size, ir_leaves_bytes) ||
        !checked_mul_u64(ir_internal_count, kNativeRtBvh8IrBoxNodeBytes, ir_internals_bytes)) {
        return NativeRtBvh8Status::ArithmeticOverflow;
    }

    uint64_t sc_off = 0ull;
    const uint64_t sc_header_off = sc_off;
    sc_off += kNativeRtBvh8IrHeaderBytes;
    const uint64_t sc_encode_off = sc_off;
    uint64_t encode_scratch_end = 0ull;
    if (!checked_add_u64(sc_encode_off, encode_scratch_bytes, encode_scratch_end))
        return NativeRtBvh8Status::ArithmeticOverflow;

    const uint64_t sc_sort0_off = sc_off;
    if (!checked_add_u64(sc_off, sort_buf_bytes, sc_off))
        return NativeRtBvh8Status::ArithmeticOverflow;
    const uint64_t sc_sort1_off = sc_off;
    if (!checked_add_u64(sc_off, sort_buf_bytes, sc_off))
        return NativeRtBvh8Status::ArithmeticOverflow;

    const uint64_t sc_sort_int_off = sc_off;
    const uint64_t aliased_aux =
        std::max({morton_internal_bytes, ploc_scratch, lbvh_scratch});
    if (!checked_add_u64(sc_off, aliased_aux, sc_off))
        return NativeRtBvh8Status::ArithmeticOverflow;

    const uint64_t sc_hploc_off = sc_off;
    if (!checked_add_u64(sc_off, hploc_scratch, sc_off))
        return NativeRtBvh8Status::ArithmeticOverflow;

    if (sc_off < encode_scratch_end)
        sc_off = encode_scratch_end;
    if (!checked_align_up_u64(sc_off, 16ull, sc_off))
        return NativeRtBvh8Status::ArithmeticOverflow;

    const uint64_t sc_ir_off = sc_off;
    if (!checked_add_u64(sc_off, ir_leaves_bytes, sc_off))
        return NativeRtBvh8Status::ArithmeticOverflow;

    const uint64_t sc_ir_int_off = sc_off;
    if (!checked_add_u64(sc_off, ir_internals_bytes, sc_off))
        return NativeRtBvh8Status::ArithmeticOverflow;

    uint64_t sc_inst_staging_off = 0ull;
    if (inst_staging_bytes > 0ull) {
        if (!checked_align_up_u64(sc_off, kNativeRtScratchAlignBytes, sc_off))
            return NativeRtBvh8Status::ArithmeticOverflow;
        sc_inst_staging_off = sc_off;
        if (!checked_add_u64(sc_off, inst_staging_bytes, sc_off))
            return NativeRtBvh8Status::ArithmeticOverflow;
    }

    uint64_t sc_aux_aabb_off = 0ull;
    if (aux_aabb_bytes > 0ull) {
        if (!checked_align_up_u64(sc_off, kNativeRtScratchAlignBytes, sc_off))
            return NativeRtBvh8Status::ArithmeticOverflow;
        sc_aux_aabb_off = sc_off;
        if (!checked_add_u64(sc_off, aux_aabb_bytes, sc_off))
            return NativeRtBvh8Status::ArithmeticOverflow;
    }

    uint64_t build_scratch_bytes = 0ull;
    if (!checked_align_up_u64(sc_off, kNativeRtScratchAlignBytes, build_scratch_bytes))
        return NativeRtBvh8Status::ArithmeticOverflow;

    /* Exact Update/Refit Scratch Layout (matches radv_get_update_scratch_layout). */
    uint64_t up_off = 0ull;
    const uint64_t up_geom_off = up_off;
    uint64_t up_geom_bytes = 0ull;
    uint64_t up_bounds_bytes = 0ull;
    uint64_t up_ready_bytes = 0ull;
    if (!checked_mul_u64(geom_count_for_update, kNativeRtBvh8GeomDataBytes, up_geom_bytes) ||
        !checked_mul_u64(ir_internal_count, kNativeRtBvh8AabbBytes, up_bounds_bytes) ||
        !checked_mul_u64(ir_internal_count, 4ull, up_ready_bytes) ||
        !checked_add_u64(up_off, up_geom_bytes, up_off)) {
        return NativeRtBvh8Status::ArithmeticOverflow;
    }
    const uint64_t up_bounds_off = up_off;
    if (!checked_add_u64(up_off, up_bounds_bytes, up_off))
        return NativeRtBvh8Status::ArithmeticOverflow;
    const uint64_t up_ready_off = up_off;
    if (!checked_add_u64(up_off, up_ready_bytes, up_off))
        return NativeRtBvh8Status::ArithmeticOverflow;
    uint64_t update_scratch_bytes = 0ull;
    if (!checked_align_up_u64(up_off, kNativeRtScratchAlignBytes, update_scratch_bytes))
        return NativeRtBvh8Status::ArithmeticOverflow;

    /* Optional VA & capacity validation when planning a concrete GPU build/refit/compact. */
    if (req.require_va_validation) {
        NativeRtBvh8Status va_err = NativeRtBvh8Status::Ok;
        const uint64_t required_dst = result_bytes;
        const uint64_t required_scratch =
            (req.mode == NativeRtBuildMode::Refit)
                ? update_scratch_bytes
                : ((req.mode == NativeRtBuildMode::Compact) ? kNativeRtScratchAlignBytes
                                                            : build_scratch_bytes);

        if (req.dst_as_capacity < required_dst)
            return NativeRtBvh8Status::BufferTooSmall;
        if (!validate_va_range(req.dst_as_va, required_dst, kNativeRtAsAlignBytes, va_err))
            return va_err;

        if (req.mode == NativeRtBuildMode::Refit || req.mode == NativeRtBuildMode::Compact) {
            if (!validate_va_range(req.src_as_va, required_dst, kNativeRtAsAlignBytes, va_err))
                return va_err;
            if (req.mode == NativeRtBuildMode::Compact &&
                ranges_overlap(req.src_as_va, result_bytes, req.dst_as_va, required_dst)) {
                return NativeRtBvh8Status::OverlappingMemoryRange;
            }
            if (req.mode == NativeRtBuildMode::Refit && !req.in_place_refit &&
                req.src_as_va != req.dst_as_va &&
                ranges_overlap(req.src_as_va, result_bytes, req.dst_as_va, result_bytes)) {
                return NativeRtBvh8Status::OverlappingMemoryRange;
            }
        }

        if (req.mode != NativeRtBuildMode::Compact) {
            if (req.scratch_capacity < required_scratch)
                return NativeRtBvh8Status::BufferTooSmall;
            if (!validate_va_range(req.scratch_va, required_scratch, kNativeRtScratchAlignBytes,
                                   va_err)) {
                return va_err;
            }
            if (ranges_overlap(req.scratch_va, required_scratch, req.dst_as_va, required_dst))
                return NativeRtBvh8Status::OverlappingMemoryRange;
        }

        if (sidecar_bytes > 0ull) {
            if (req.sidecar_capacity < sidecar_bytes)
                return NativeRtBvh8Status::BufferTooSmall;
            if (!validate_va_range(req.sidecar_va, sidecar_bytes, kNativeRtAsAlignBytes, va_err))
                return va_err;
            if (ranges_overlap(req.sidecar_va, sidecar_bytes, req.dst_as_va, required_dst))
                return NativeRtBvh8Status::OverlappingMemoryRange;
            if (req.mode != NativeRtBuildMode::Compact &&
                ranges_overlap(req.sidecar_va, sidecar_bytes, req.scratch_va, required_scratch)) {
                return NativeRtBvh8Status::OverlappingMemoryRange;
            }
        }
    }

    out_plan.level = req.level;
    out_plan.builder = builder;
    out_plan.u64_morton_keys = u64_keys;
    out_plan.pair_compress_triangles = pair_compress;
    out_plan.batch_compress_triangles = batch_compress;
    out_plan.write_leaf_node_offsets = write_leaf_node_offsets;
    out_plan.needs_instance_transpose = needs_inst_transpose;
    out_plan.needs_curve_expansion = needs_curve;
    out_plan.needs_motion_expansion = needs_motion;

    out_plan.total_leaf_count = leaf_count;
    out_plan.hw_leaf_count = hw_leaf_count;
    out_plan.ir_internal_node_count = ir_internal_count;
    out_plan.hw_internal_node_count = hw_internal_count;

    out_plan.header_bytes = kNativeRtBvh8HeaderBytes;
    out_plan.leaf_node_offsets_offset = leaf_node_offsets_off;
    out_plan.bvh_offset = bvh_offset;
    out_plan.leaf_nodes_offset = leaf_nodes_offset;
    out_plan.internal_nodes_offset = internal_nodes_offset;
    out_plan.result_bytes = result_bytes;
    out_plan.compacted_min_bytes = comp_bytes;

    out_plan.scratch_header_offset = sc_header_off;
    out_plan.scratch_sort_buf0_offset = sc_sort0_off;
    out_plan.scratch_sort_buf1_offset = sc_sort1_off;
    out_plan.scratch_sort_internal_offset = sc_sort_int_off;
    out_plan.scratch_hploc_ranges_offset = sc_hploc_off;
    out_plan.scratch_encode_offset = sc_encode_off;
    out_plan.scratch_ir_offset = sc_ir_off;
    out_plan.scratch_ir_internal_offset = sc_ir_int_off;
    out_plan.scratch_instance_staging_offset = sc_inst_staging_off;
    out_plan.scratch_aux_aabb_offset = sc_aux_aabb_off;
    out_plan.build_scratch_bytes = build_scratch_bytes;

    out_plan.update_geom_data_offset = up_geom_off;
    out_plan.update_bounds_offset = up_bounds_off;
    out_plan.update_ready_count_offset = up_ready_off;
    out_plan.update_scratch_bytes = update_scratch_bytes;

    out_plan.sidecar_bytes = sidecar_bytes;
    out_plan.morton_sort_dispatch_groups = morton_dispatch;
    out_plan.morton_sort_passes = morton_passes;
    return NativeRtBvh8Status::Ok;
}

NativeRtBvh8Status native_rt_bvh8_select_traversal_stack(
    const gm_native_gpu_profile_t &gpu_profile,
    const NativeRtTraversalStackRequest &req,
    NativeRtTraversalStackPlan &out_plan) {
    out_plan = {};
    if (!gpu_profile.is_gfx12 || gpu_profile.num_se == 0u || gpu_profile.num_cu == 0u)
        return NativeRtBvh8Status::InvalidGpuProfile;
    if (req.wave_size != 32u && req.wave_size != 64u)
        return NativeRtBvh8Status::InvalidArg;
    if (req.active_ray_queries == 0u || req.active_ray_queries > 64u)
        return NativeRtBvh8Status::UnsupportedCountOrLimit;
    if (req.existing_lds_bytes > GM_NATIVE_GFX12_MAX_LDS_BYTES)
        return NativeRtBvh8Status::UnsupportedCountOrLimit;
    if (req.max_instance_depth == 0u || req.max_instance_depth > kNativeRtMaxMlasDepth)
        return NativeRtBvh8Status::UnsupportedMlasDepth;

    /* Multi-level (depth > 1) requires allow_multi_level; fail closed if inconsistent. */
    const bool mlas = req.allow_multi_level || (req.max_instance_depth > 1u);
    if (req.max_instance_depth > 1u && !req.allow_multi_level)
        return NativeRtBvh8Status::UnsupportedMlasDepth;

    uint64_t wg_total_u64 = 1ull;
    if (req.is_compute_stage) {
        if (req.workgroup_size[0] == 0u || req.workgroup_size[1] == 0u ||
            req.workgroup_size[2] == 0u) {
            return NativeRtBvh8Status::InvalidArg;
        }
        wg_total_u64 = static_cast<uint64_t>(req.workgroup_size[0]) *
                       static_cast<uint64_t>(req.workgroup_size[1]) *
                       static_cast<uint64_t>(req.workgroup_size[2]);
        if (wg_total_u64 == 0ull || wg_total_u64 > 1024ull)
            return NativeRtBvh8Status::UnsupportedCountOrLimit;
    }

    const uint32_t wg_size = static_cast<uint32_t>(wg_total_u64);
    const uint32_t shared_offset = (req.existing_lds_bytes + 3u) & ~3u;
    const uint32_t shared_entries =
        (req.active_ray_queries == 1u) ? kNativeRtHwStackEntriesSingleRq
                                       : kNativeRtHwStackEntriesMultiRq;

    /* Single-level GFX12 HW stack (`ds_bvh_stack_rtn` / `bvh_stack_rtn_amd`) eligibility:
     *  - Must NOT be MLAS (GFX12 ds_bvh_stack_rtn hardware flags track single TLAS->BLAS level).
     *  - Must be compute stage with non-array ray query.
     *  - Must fit in GFX12 64 KiB LDS and 14-bit GFX12 base encoding (< 16384 dwords). */
    bool selected_hw_stack = false;
    bool selected_shared_lds = false;
    uint32_t lds_stack_bytes = 0u;
    uint32_t max_base_dwords = 0u;

    if (!mlas && req.is_compute_stage && !req.ray_query_is_array) {
        const uint32_t aligned_wg =
            (wg_size + kNativeRtHwStackStrideThreads - 1u) & ~(kNativeRtHwStackStrideThreads - 1u);
        const uint64_t req_lds_stack =
            static_cast<uint64_t>(aligned_wg) * static_cast<uint64_t>(shared_entries) * 4ull;
        if (static_cast<uint64_t>(shared_offset) + req_lds_stack <= GM_NATIVE_GFX12_MAX_LDS_BYTES) {
            const uint32_t num_wave32_groups = aligned_wg / kNativeRtHwStackStrideThreads;
            const uint32_t max_group_base =
                (num_wave32_groups - 1u) * kNativeRtHwStackStrideThreads * shared_entries;
            max_base_dwords = (shared_offset / 4u) + max_group_base;
            lds_stack_bytes = static_cast<uint32_t>(req_lds_stack);
            selected_shared_lds = true;
            if (max_base_dwords < kNativeRtHwStackMaxBaseDwords)
                selected_hw_stack = true;
        }
    }

    uint32_t stack_entries = 0u;
    uint32_t rt_scratch_per_lane = 0u;

    if (mlas) {
        /* MLAS software stack: never uses ds_bvh_stack_rtn; reserves 76-entry ring stack
         * plus per-level saved traversal state (up to 3 nested levels) per ray query. */
        out_plan.stack_kind = NativeRtTraversalStackKind::MlasSoftwareStack;
        out_plan.use_bvh_stack_rtn_amd = false;
        out_plan.use_shared_lds_stack = false;
        out_plan.mlas_enabled = true;
        stack_entries = kNativeRtSwScratchStackEntries;

        uint64_t per_rq_bytes = static_cast<uint64_t>(stack_entries) * 4ull +
                                static_cast<uint64_t>(req.max_instance_depth) *
                                    kNativeRtMlasLevelStateBytes;
        uint64_t total_rt_scratch = 0ull;
        if (!checked_mul_u64(per_rq_bytes, req.active_ray_queries, total_rt_scratch) ||
            total_rt_scratch > (1ull << 20)) {
            return NativeRtBvh8Status::UnsupportedCountOrLimit;
        }
        rt_scratch_per_lane = static_cast<uint32_t>(total_rt_scratch);
    } else if (selected_hw_stack) {
        out_plan.stack_kind = NativeRtTraversalStackKind::HwBvhStackRtnLds;
        out_plan.use_bvh_stack_rtn_amd = true;
        out_plan.use_shared_lds_stack = true;
        out_plan.mlas_enabled = false;
        stack_entries = shared_entries;
        out_plan.lds_stack_base_offset = shared_offset;
        out_plan.lds_stack_bytes = lds_stack_bytes;
        out_plan.total_lds_bytes = shared_offset + lds_stack_bytes;
        out_plan.hw_stack_max_base_dwords = max_base_dwords;
        rt_scratch_per_lane = 0u;
    } else if (selected_shared_lds) {
        out_plan.stack_kind = NativeRtTraversalStackKind::SwSharedLdsStack;
        out_plan.use_bvh_stack_rtn_amd = false;
        out_plan.use_shared_lds_stack = true;
        out_plan.mlas_enabled = false;
        stack_entries = shared_entries;
        out_plan.lds_stack_base_offset = shared_offset;
        out_plan.lds_stack_bytes = lds_stack_bytes;
        out_plan.total_lds_bytes = shared_offset + lds_stack_bytes;
        out_plan.hw_stack_max_base_dwords = max_base_dwords;
        rt_scratch_per_lane = 0u;
    } else {
        /* Single-level software scratch fallback (non-compute, array of ray queries, or LDS full). */
        out_plan.stack_kind = NativeRtTraversalStackKind::SwScratchStack;
        out_plan.use_bvh_stack_rtn_amd = false;
        out_plan.use_shared_lds_stack = false;
        out_plan.mlas_enabled = false;
        stack_entries = kNativeRtSwScratchStackEntries;
        uint64_t total_rt_scratch = 0ull;
        if (!checked_mul_u64(static_cast<uint64_t>(stack_entries) * 4ull,
                             req.active_ray_queries, total_rt_scratch) ||
            total_rt_scratch > (1ull << 20)) {
            return NativeRtBvh8Status::UnsupportedCountOrLimit;
        }
        rt_scratch_per_lane = static_cast<uint32_t>(total_rt_scratch);
    }

    if (!out_plan.use_shared_lds_stack)
        out_plan.total_lds_bytes = req.existing_lds_bytes;

    uint64_t total_scratch_lane_u64 = 0ull;
    if (!checked_add_u64(req.existing_scratch_bytes_per_lane, rt_scratch_per_lane,
                         total_scratch_lane_u64) ||
        total_scratch_lane_u64 > (1ull << 20)) {
        return NativeRtBvh8Status::UnsupportedCountOrLimit;
    }

    const uint32_t total_scratch_lane = static_cast<uint32_t>(total_scratch_lane_u64);
    uint64_t raw_wave_scratch_u64 = 0ull;
    if (!checked_mul_u64(total_scratch_lane, req.wave_size, raw_wave_scratch_u64) ||
        raw_wave_scratch_u64 > (64ull * 1024ull * 1024ull)) {
        return NativeRtBvh8Status::UnsupportedCountOrLimit;
    }

    const uint32_t aligned_wave_scratch =
        gm_native_align_scratch_bytes_per_wave(&gpu_profile,
                                               static_cast<uint32_t>(raw_wave_scratch_u64));
    uint32_t tmpring_size = 0u;
    uint64_t pool_bytes = 0ull;
    if (!gm_native_derive_scratch_tmpring_size(&gpu_profile, gpu_profile.max_scratch_waves,
                                               aligned_wave_scratch, &tmpring_size, &pool_bytes)) {
        return NativeRtBvh8Status::UnsupportedCountOrLimit;
    }

    out_plan.max_instance_depth = req.max_instance_depth;
    out_plan.stack_entries_per_lane = stack_entries;
    out_plan.scratch_bytes_per_lane = total_scratch_lane;
    out_plan.scratch_bytes_per_wave = aligned_wave_scratch;
    out_plan.scratch_tmpring_size = tmpring_size;
    out_plan.total_scratch_pool_bytes = pool_bytes;
    return NativeRtBvh8Status::Ok;
}

NativeRtBvh8Status native_rt_bvh8_select_bundle_entry(const Gmnirb1Bundle &bundle,
                                                      NativeRtBvh8Pass pass,
                                                      const Gmnirb1EntryView **out_entry) {
    if (out_entry)
        *out_entry = nullptr;
    if (!bundle.is_loaded())
        return NativeRtBvh8Status::BundleNotLoaded;
    const char *name = native_rt_bvh8_pass_entry_name(pass);
    if (!name)
        return NativeRtBvh8Status::InvalidArg;

    const Gmnirb1EntryView *entry = bundle.find(name);
    if (!entry)
        return NativeRtBvh8Status::BundleEntryMissing;

    const Gmnirb1ShaderKind expected_kind = native_rt_bvh8_pass_expected_kind(pass);
    if (entry->kind != expected_kind)
        return NativeRtBvh8Status::BundleEntryWrongKind;

    /* Enforce requiredSubgroupSize=64 (GMNIRB1_FLAG_REQUIRE_WAVE64) strictly for all Class B
     * Mesa GFX12 BVH8 kernels; reject any Wave32 conflict fail-closed. */
    if (native_rt_bvh8_pass_requires_wave64(pass)) {
        if ((entry->flags & GMNIRB1_FLAG_REQUIRE_WAVE64) == 0u ||
            (entry->flags & GMNIRB1_FLAG_REQUIRE_WAVE32) != 0u) {
            return NativeRtBvh8Status::BundleWave64Violation;
        }
    }

    const uint64_t wg_total = static_cast<uint64_t>(entry->workgroup_size[0]) *
                              static_cast<uint64_t>(entry->workgroup_size[1]) *
                              static_cast<uint64_t>(entry->workgroup_size[2]);
    if (entry->workgroup_size[0] == 0u || entry->workgroup_size[1] == 0u ||
        entry->workgroup_size[2] == 0u || wg_total > 1024ull) {
        return NativeRtBvh8Status::InvalidArg;
    }
    if (native_rt_bvh8_pass_requires_wave64(pass) && (wg_total % kNativeRtWave64SubgroupSize) != 0ull)
        return NativeRtBvh8Status::BundleWave64Violation;

    if (out_entry)
        *out_entry = entry;
    return NativeRtBvh8Status::Ok;
}

NativeRtBvh8Status native_rt_bvh8_build_dispatch_plan(const NativeRtBvh8BuildRequest &req,
                                                      const Gmnirb1Bundle &bundle,
                                                      NativeRtBvh8DispatchPlan &out_plan) {
    out_plan = {};
    NativeRtBvh8Status st = native_rt_bvh8_plan_memory(req, out_plan.memory);
    if (st != NativeRtBvh8Status::Ok)
        return st;
    if (!bundle.is_loaded())
        return NativeRtBvh8Status::BundleNotLoaded;

    const auto &mem = out_plan.memory;
    const uint64_t scratch_va = req.scratch_va;
    const uint64_t ir_header_va = scratch_va + mem.scratch_header_offset;

    auto append_step = [&](NativeRtBvh8Pass pass,
                           uint32_t gx, uint32_t gy, uint32_t gz,
                           bool is_indirect, uint64_t indirect_va,
                           bool barrier_before, gm_native_barrier_kind_t barrier_kind,
                           uint64_t push_va, uint32_t push_bytes,
                           uint32_t wg_x_override = 0u) -> NativeRtBvh8Status {
        const Gmnirb1EntryView *entry = nullptr;
        NativeRtBvh8Status sel_st = native_rt_bvh8_select_bundle_entry(bundle, pass, &entry);
        if (sel_st != NativeRtBvh8Status::Ok)
            return sel_st;

        NativeRtBvh8PassStep step{};
        step.pass = pass;
        step.entry_name = native_rt_bvh8_pass_entry_name(pass);
        step.workgroup_size[0] = (wg_x_override != 0u) ? wg_x_override : entry->workgroup_size[0];
        step.workgroup_size[1] = entry->workgroup_size[1];
        step.workgroup_size[2] = entry->workgroup_size[2];
        step.groups[0] = is_indirect ? 0u : std::max(1u, gx);
        step.groups[1] = is_indirect ? 0u : std::max(1u, gy);
        step.groups[2] = is_indirect ? 0u : std::max(1u, gz);
        step.is_indirect = is_indirect;
        step.indirect_args_va = indirect_va;
        step.emit_barrier_before = barrier_before;
        step.barrier_before = barrier_kind;
        step.push_args_va = push_va;
        step.push_args_bytes = push_bytes;
        out_plan.steps.push_back(step);
        return NativeRtBvh8Status::Ok;
    };

    /* 1. Compaction copy mode */
    if (req.mode == NativeRtBuildMode::Compact) {
        const bool use_indirect = (req.src_as_va != 0ull);
        const uint64_t copy_indirect_va =
            req.src_as_va + offsetof(NativeRtBvh8AccelHeader, copy_dispatch_size);
        const uint32_t copy_groups = div_round_up_u32(
            static_cast<uint32_t>(std::min<uint64_t>(mem.result_bytes / 16ull, UINT32_MAX)), 64u);
        st = append_step(NativeRtBvh8Pass::Copy, copy_groups, 1u, 1u,
                         use_indirect, copy_indirect_va,
                         use_indirect, GM_NATIVE_BARRIER_INDIRECT,
                         req.src_as_va, 24u);
        if (st != NativeRtBvh8Status::Ok)
            return st;
        out_plan.emit_host_visible_end_barrier = true;
        return NativeRtBvh8Status::Ok;
    }

    /* 2. Refit / Update mode (BLAS in-place/out-of-place via update_gfx12) */
    if (req.mode == NativeRtBuildMode::Refit && req.level == NativeRtAsLevel::Blas) {
        /* Out-of-place refit needs src header + node metadata in dst before update_gfx12
         * (matches radv_encode's src->dst metadata copy). copy.comp copies compacted_size
         * bytes, which includes the full header and leaf-node-offset table. */
        if (!req.in_place_refit && req.src_as_va != 0ull && req.dst_as_va != 0ull &&
            req.src_as_va != req.dst_as_va) {
            const uint64_t copy_indirect_va =
                req.src_as_va + offsetof(NativeRtBvh8AccelHeader, copy_dispatch_size);
            const uint32_t copy_groups = div_round_up_u32(
                static_cast<uint32_t>(std::min<uint64_t>(mem.result_bytes / 16ull, UINT32_MAX)),
                64u);
            st = append_step(NativeRtBvh8Pass::Copy, copy_groups, 1u, 1u,
                             true, copy_indirect_va, true, GM_NATIVE_BARRIER_INDIRECT,
                             req.src_as_va, 24u);
            if (st != NativeRtBvh8Status::Ok)
                return st;
        }
        const uint64_t update_indirect_va =
            req.src_as_va + offsetof(NativeRtBvh8AccelHeader, update_dispatch_size);
        const bool use_indirect = (req.src_as_va != 0ull);
        const uint32_t fallback_groups =
            div_round_up_u32(mem.ir_internal_node_count * 8u, 64u);
        st = append_step(NativeRtBvh8Pass::Update, fallback_groups, 1u, 1u,
                         use_indirect, update_indirect_va,
                         use_indirect, GM_NATIVE_BARRIER_INDIRECT,
                         scratch_va + mem.update_geom_data_offset, 96u);
        if (st != NativeRtBvh8Status::Ok)
            return st;
        out_plan.emit_host_visible_end_barrier = true;
        return NativeRtBvh8Status::Ok;
    }

    /* 3. Full GFX12 BVH8 Build Pipeline */
    bool need_barrier = false;

    /* 3a. Optional pre-leaf Class A / Class B expansion passes */
    const bool is_instance_level =
        (req.level == NativeRtAsLevel::Tlas || req.level == NativeRtAsLevel::Mdlas);
    if (is_instance_level) {
        if (mem.needs_motion_expansion) {
            const uint32_t g = div_round_up_u32(mem.total_leaf_count, 64u);
            st = append_step(NativeRtBvh8Pass::MotionTlasExpand, g, 1u, 1u,
                             false, 0ull, need_barrier, GM_NATIVE_BARRIER_L0_COHERENT,
                             scratch_va + mem.scratch_instance_staging_offset, 88u);
            if (st != NativeRtBvh8Status::Ok)
                return st;
            need_barrier = true;
        }
        if (mem.needs_instance_transpose) {
            const uint32_t g = div_round_up_u32(mem.total_leaf_count, 64u);
            st = append_step(NativeRtBvh8Pass::InstanceTranspose, g, 1u, 1u,
                             false, 0ull, need_barrier, GM_NATIVE_BARRIER_L0_COHERENT,
                             scratch_va + mem.scratch_instance_staging_offset, 48u);
            if (st != NativeRtBvh8Status::Ok)
                return st;
            need_barrier = true;
        }
    } else {
        if (mem.needs_curve_expansion) {
            const uint32_t g = div_round_up_u32(mem.total_leaf_count, 64u);
            st = append_step(NativeRtBvh8Pass::CurvesExpand, g, 1u, 1u,
                             false, 0ull, need_barrier, GM_NATIVE_BARRIER_L0_COHERENT,
                             scratch_va + mem.scratch_aux_aabb_offset, 64u);
            if (st != NativeRtBvh8Status::Ok)
                return st;
            need_barrier = true;
        }
        if (mem.needs_motion_expansion) {
            const uint32_t g = div_round_up_u32(mem.total_leaf_count, 64u);
            st = append_step(NativeRtBvh8Pass::MotionBlasExpand, g, 1u, 1u,
                             false, 0ull, need_barrier, GM_NATIVE_BARRIER_L0_COHERENT,
                             scratch_va + mem.scratch_aux_aabb_offset, 64u);
            if (st != NativeRtBvh8Status::Ok)
                return st;
            need_barrier = true;
        }
    }

    /* 3b. Leaf IR emission */
    {
        /* leaf.comp has no bounds check and must run with the exact leaf invocation count.
         * Emit full Wave64 groups plus one exact remainder group (PARTIAL_TG_EN stays 0). */
        const uint32_t leaf_wg = kNativeRtWave64SubgroupSize;
        const uint32_t full_groups = mem.total_leaf_count / leaf_wg;
        const uint32_t rem_threads = mem.total_leaf_count % leaf_wg;
        if (full_groups > 0u) {
            st = append_step(NativeRtBvh8Pass::Leaf, full_groups, 1u, 1u,
                             false, 0ull, need_barrier, GM_NATIVE_BARRIER_L0_COHERENT,
                             scratch_va + mem.scratch_ir_offset, 72u, leaf_wg);
            if (st != NativeRtBvh8Status::Ok)
                return st;
            need_barrier = true;
        }
        if (rem_threads > 0u) {
            st = append_step(NativeRtBvh8Pass::Leaf, 1u, 1u, 1u,
                             false, 0ull, need_barrier, GM_NATIVE_BARRIER_L0_COHERENT,
                             scratch_va + mem.scratch_ir_offset, 72u, rem_threads);
            if (st != NativeRtBvh8Status::Ok)
                return st;
            need_barrier = true;
        }
    }

    /* 3c. Morton sort (64-bit keys for TLAS/MDLAS, 32-bit keys for BLAS) */
    {
        const NativeRtBvh8Pass sort_pass =
            mem.u64_morton_keys ? NativeRtBvh8Pass::MortonSort64 : NativeRtBvh8Pass::MortonSort32;
        st = append_step(sort_pass, std::max(1u, mem.morton_sort_dispatch_groups), 1u, 1u,
                         false, 0ull, need_barrier, GM_NATIVE_BARRIER_L0_COHERENT,
                         scratch_va + mem.scratch_sort_buf0_offset, 44u);
        if (st != NativeRtBvh8Status::Ok)
            return st;
        need_barrier = true;
    }

    /* 3d. RADV GFX12 leaves late_pair_compression disabled: pair_triangles/id_prefix_sum are
     * not scheduled (with HAS_QUADS absent from the baked flags they would also overwrite the
     * next 68B-stride triangle IR node with an 84B quad payload). */

    /* 3e. Internal BVH IR builder (LBVH / PLOC / HPLOC) */
    if (mem.builder == NativeRtInternalBuilder::Ploc) {
        const uint32_t g = div_round_up_u32(mem.total_leaf_count, kNativeRtPlocWorkgroupSize);
        st = append_step(NativeRtBvh8Pass::Ploc, g, 1u, 1u,
                         false, 0ull, need_barrier, GM_NATIVE_BARRIER_L0_COHERENT,
                         scratch_va + mem.scratch_ir_internal_offset, 44u);
        if (st != NativeRtBvh8Status::Ok)
            return st;
    } else if (mem.builder == NativeRtInternalBuilder::Hploc) {
        const uint32_t g = div_round_up_u32(mem.total_leaf_count, 64u);
        st = append_step(NativeRtBvh8Pass::Hploc, g, 1u, 1u,
                         false, 0ull, need_barrier, GM_NATIVE_BARRIER_L0_COHERENT,
                         scratch_va + mem.scratch_hploc_ranges_offset, 36u);
        if (st != NativeRtBvh8Status::Ok)
            return st;
    } else {
        const uint32_t g = div_round_up_u32(mem.ir_internal_node_count, 64u);
        st = append_step(NativeRtBvh8Pass::LbvhMain, g, 1u, 1u,
                         false, 0ull, need_barrier, GM_NATIVE_BARRIER_L0_COHERENT,
                         scratch_va + mem.scratch_sort_internal_offset, 36u);
        if (st != NativeRtBvh8Status::Ok)
            return st;
        st = append_step(NativeRtBvh8Pass::LbvhGenerateIr, g, 1u, 1u,
                         false, 0ull, true, GM_NATIVE_BARRIER_L0_COHERENT,
                         scratch_va + mem.scratch_ir_internal_offset, 28u);
        if (st != NativeRtBvh8Status::Ok)
            return st;
    }

    /* 3f. GFX12 BVH8 Encode. The shader specialization must match the
     * geometry/build flags, since encode_gfx12 has compile-time layout branches. */
    {
        const uint32_t encode_groups = div_round_up_u32(mem.ir_internal_node_count * 8u, 64u);
        const NativeRtBvh8Pass encode_pass =
            mem.batch_compress_triangles ? NativeRtBvh8Pass::Encode
            : mem.pair_compress_triangles ? NativeRtBvh8Pass::EncodePair
            : mem.write_leaf_node_offsets ? NativeRtBvh8Pass::EncodeOffsets
                                          : NativeRtBvh8Pass::EncodeGeneric;
        st = append_step(encode_pass, encode_groups, 1u, 1u,
                         false, 0ull, true, GM_NATIVE_BARRIER_L0_COHERENT,
                         scratch_va + mem.scratch_encode_offset, 40u);
        if (st != NativeRtBvh8Status::Ok)
            return st;
    }

    /* 3g. GFX12 Triangle Batch Compression Pass 1 + Retry Pass 2 (indirect dispatch via ir_header) */
    if (mem.batch_compress_triangles) {
        /* driver_internal[0..2] at offset 84B, driver_internal[3..5] at offset 96B in vk_ir_header. */
        const bool use_indirect = (scratch_va != 0ull);
        const uint64_t tri_ind_va = ir_header_va + 84ull;
        const uint64_t retry_ind_va = ir_header_va + 96ull;
        const uint32_t fallback_g = div_round_up_u32(mem.total_leaf_count, 64u);

        st = append_step(NativeRtBvh8Pass::EncodeCompact, fallback_g, 1u, 1u,
                         use_indirect, tri_ind_va, true, GM_NATIVE_BARRIER_INDIRECT,
                         scratch_va + mem.scratch_encode_offset, 36u);
        if (st != NativeRtBvh8Status::Ok)
            return st;

        st = append_step(NativeRtBvh8Pass::EncodeCompactRetry, fallback_g, 1u, 1u,
                         use_indirect, retry_ind_va, true, GM_NATIVE_BARRIER_INDIRECT,
                         scratch_va + mem.scratch_encode_offset, 36u);
        if (st != NativeRtBvh8Status::Ok)
            return st;
    }

    /* 3h. Header Init (populates radv_accel_struct_header_gfx12) */
    {
        /* header.comp indexes radv_header_init_data by gl_GlobalInvocationID.x with no
         * bounds check; one build initializes exactly one entry with a single invocation. */
        st = append_step(NativeRtBvh8Pass::HeaderInit, 1u, 1u, 1u,
                         false, 0ull, true, GM_NATIVE_BARRIER_L0_COHERENT,
                         ir_header_va, 8u, 1u);
        if (st != NativeRtBvh8Status::Ok)
            return st;
    }

    out_plan.emit_host_visible_end_barrier = true;
    return NativeRtBvh8Status::Ok;
}

NativeRtBvh8Status native_rt_bvh8_emit_pm4(
    const gm_native_gpu_profile_t &gpu_profile,
    const NativeRtBvh8DispatchPlan &plan,
    const NativeRtBvh8PassShader shaders[static_cast<size_t>(NativeRtBvh8Pass::Count)],
    uint64_t stage_table_base_va,
    uint64_t zero_page_va,
    NativeRtBvh8Pm4Result &out_pm4) {
    out_pm4 = {};
    if (!gpu_profile.is_gfx12 || gpu_profile.num_se == 0u || gpu_profile.num_cu == 0u)
        return NativeRtBvh8Status::InvalidGpuProfile;
    if (!shaders || plan.steps.empty())
        return NativeRtBvh8Status::InvalidArg;

    NativeRtBvh8Status va_err = NativeRtBvh8Status::Ok;
    if (!validate_va_range(stage_table_base_va, 256ull, 64ull, va_err))
        return va_err;
    if (!validate_va_range(zero_page_va, 4096ull, 256ull, va_err))
        return va_err;

    /* Reserve generous PM4 buffer: preamble (~32 dw) + up to 64 dw per step + finalize (~18 dw). */
    const size_t cap_dw = 64u + plan.steps.size() * 80u + 32u;
    std::vector<uint32_t> buf(cap_dw, 0u);
    gm_native_compute_ib_t ib = {};
    if (!gm_native_ib_init(&ib, buf.data(), static_cast<uint32_t>(cap_dw)))
        return NativeRtBvh8Status::Pm4EmitFailed;

    if (!gm_native_ib_emit_preamble(&ib, 0ull, 0u))
        return NativeRtBvh8Status::Pm4EmitFailed;

    gm_native_compute_encoder_t enc = {};
    if (!gm_native_encoder_init(&enc, &ib, nullptr))
        return NativeRtBvh8Status::Pm4EmitFailed;

    uint32_t wave64_count = 0u;
    uint32_t leaf_wg_cursor = 0u;
    for (size_t i = 0u; i < plan.steps.size(); ++i) {
        const auto &step = plan.steps[i];
        const size_t pidx = static_cast<size_t>(step.pass);
        if (pidx >= static_cast<size_t>(NativeRtBvh8Pass::Count))
            return NativeRtBvh8Status::InvalidArg;

        const auto &sh = shaders[pidx];
        if (!sh.valid || sh.pass != step.pass)
            return NativeRtBvh8Status::BundleEntryMissing;
        if (!gm_native_gfx12_elf_mach_valid(gpu_profile.is_gfx12, sh.elf_e_flags))
            return NativeRtBvh8Status::InvalidGpuProfile;
        if (sh.lds_bytes > GM_NATIVE_GFX12_MAX_LDS_BYTES)
            return NativeRtBvh8Status::UnsupportedCountOrLimit;

        /* Strictly enforce Wave64 for Class B Mesa GFX12 BVH8 passes. */
        if (native_rt_bvh8_pass_requires_wave64(step.pass) &&
            sh.wave_size != kNativeRtWave64SubgroupSize) {
            return NativeRtBvh8Status::BundleWave64Violation;
        }
        if (sh.wave_size != 32u && sh.wave_size != 64u)
            return NativeRtBvh8Status::InvalidArg;

        if (step.emit_barrier_before) {
            if (!gm_native_ib_emit_barrier(&ib, step.barrier_before))
                return NativeRtBvh8Status::Pm4EmitFailed;
        }

        const uint64_t wg_threads = static_cast<uint64_t>(step.workgroup_size[0]) *
                                    static_cast<uint64_t>(step.workgroup_size[1]) *
                                    static_cast<uint64_t>(step.workgroup_size[2]);
        const uint32_t waves_per_wg =
            std::max(1u, static_cast<uint32_t>((wg_threads + sh.wave_size - 1ull) / sh.wave_size));
        const uint32_t limits =
            gm_native_derive_compute_resource_limits(&gpu_profile, waves_per_wg, 0u);

        gm_native_compute_dispatch_t d = {};
        d.code_va = sh.code_va;
        d.rsrc1 = sh.rsrc1;
        d.rsrc2 = sh.rsrc2;
        d.rsrc3 = sh.rsrc3;
        d.compute_resource_limits = limits;
        d.wave_size = sh.wave_size;
        d.threads[0] = step.workgroup_size[0];
        d.threads[1] = step.workgroup_size[1];
        d.threads[2] = step.workgroup_size[2];
        d.groups[0] = step.groups[0];
        d.groups[1] = step.groups[1];
        d.groups[2] = step.groups[2];
        d.partial_tg_requested = false; /* Never PARTIAL_TG_EN on GFX12. */

        uint32_t direct_start_x_wg = 0u;
        if (step.pass == NativeRtBvh8Pass::Leaf) {
            /* The planner splits a non-multiple-of-64 leaf count into full Wave64
             * groups plus one exact remainder group; the remainder continues at the
             * next workgroup id so leaf.h observes the true global invocation ids. */
            if (step.workgroup_size[0] < kNativeRtWave64SubgroupSize)
                direct_start_x_wg = leaf_wg_cursor;
            leaf_wg_cursor += step.groups[0];
        }

        /* Pack user SGPRs: s[0:1] = per-step stage table VA, s[2:3] = push args VA (or zero page). */
        const uint64_t step_stage_va =
            stage_table_base_va + static_cast<uint64_t>(i) * GM_NATIVE_STAGE_TABLE_TOTAL_BYTES;
        const uint64_t args_va =
            (step.push_args_va != 0ull && gm_native_va_is_canonical_48(step.push_args_va))
                ? step.push_args_va
                : zero_page_va;
        if (!gm_native_pack_inline_user_sgprs(step_stage_va, args_va, 0u, nullptr, 0u,
                                              zero_page_va, d.user_data, &d.num_user_sgprs)) {
            return NativeRtBvh8Status::Pm4EmitFailed;
        }

        if (step.is_indirect) {
            const bool thread_dims =
                (step.pass == NativeRtBvh8Pass::Update ||
                 step.pass == NativeRtBvh8Pass::EncodeCompact ||
                 step.pass == NativeRtBvh8Pass::EncodeCompactRetry);
            const bool ordered =
                (step.pass == NativeRtBvh8Pass::Update ||
                 step.pass == NativeRtBvh8Pass::Encode ||
                 step.pass == NativeRtBvh8Pass::EncodeGeneric ||
                 step.pass == NativeRtBvh8Pass::EncodeOffsets ||
                 step.pass == NativeRtBvh8Pass::EncodePair);
            if (!emit_dispatch_indirect_ex(&enc, &d, step.indirect_args_va, thread_dims, ordered)) {
                return NativeRtBvh8Status::Pm4EmitFailed;
            }
        } else {
            const bool ordered =
                (step.pass == NativeRtBvh8Pass::Update ||
                 step.pass == NativeRtBvh8Pass::Encode ||
                 step.pass == NativeRtBvh8Pass::EncodeGeneric ||
                 step.pass == NativeRtBvh8Pass::EncodeOffsets ||
                 step.pass == NativeRtBvh8Pass::EncodePair);
            if (!emit_dispatch_direct_ex(&enc, &d, direct_start_x_wg, ordered))
                return NativeRtBvh8Status::Pm4EmitFailed;
        }

        if (sh.wave_size == 64u)
            ++wave64_count;
    }

    if (plan.emit_host_visible_end_barrier) {
        if (!gm_native_ib_finalize(&ib))
            return NativeRtBvh8Status::Pm4EmitFailed;
    }

    if (ib.overflowed || ib.len_dw == 0u)
        return NativeRtBvh8Status::Pm4EmitFailed;

    buf.resize(ib.len_dw);
    out_pm4.dwords = std::move(buf);
    out_pm4.direct_dispatches = enc.direct_dispatches;
    out_pm4.indirect_dispatches = enc.indirect_dispatches;
    out_pm4.l0_barriers = ib.l0_barriers_emitted;
    out_pm4.indirect_barriers = ib.indirect_barriers_emitted;
    out_pm4.host_barriers = ib.host_barriers_emitted;
    out_pm4.wave64_dispatches = wave64_count;
    return NativeRtBvh8Status::Ok;
}

} // namespace gm::native
