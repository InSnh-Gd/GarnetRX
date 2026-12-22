/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m4b_rt.cpp - Host ASan+UBSan regression & randomized fail-closed
 * bounds suite for pure-native GFX12 Hardware Ray Tracing:
 *  - BVH8 BLAS (triangles, AABBs, curves, motion keyframes), TLAS/MDLAS
 *    (instances + Class A transpose + refit/update + compaction) memory sizing
 *    & ordered GFX12 PM4 compute dispatch + GL2/barrier emission
 *  - Dual traversal stack selector: single-level HW stack (bvh_stack_rtn_amd)
 *    vs MLAS software stack across all 6 RDNA 4 SKUs (tools/emu/rdna4/)
 *  - Dual-strategy IFT/VFT planner (inline switch vs ACO native indirect call),
 *    64-byte descriptor VA packing, whitelist & alignment enforcement, and
 *    fail-closed retirement of legacy Vulkan SBT (GARNET_RT_PIPELINE)
 *  - GMNIRB1 Wave64 (requiredSubgroupSize=64) enforcement & zero-SPIR-V checks
 */
#include "native/gm_native_nir_bundle.h"
#include "native/gm_native_rt_bvh8.h"
#include "native/gm_native_rt_ift.h"
#include "rdna4_emu_types.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

#define EXPECT(cond, msg)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));                 \
            ++g_fail;                                                                              \
            return;                                                                                \
        }                                                                                          \
    } while (0)

struct SplitMix64 {
    uint64_t state;
    explicit SplitMix64(uint64_t seed) : state(seed) {}

    uint64_t next_u64() {
        uint64_t z = (state += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27u)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31u);
    }

    uint32_t next_u32() { return static_cast<uint32_t>(next_u64()); }
    uint32_t range(uint32_t lo, uint32_t hi) {
        return lo + (next_u32() % (hi - lo + 1u));
    }
};

gm_native_gpu_profile_t profile_from_emu_sku(rdna4_sku_id_t sku_id) {
    const rdna4_sku_profile_t *sku = rdna4_get_sku_profile(sku_id);
    gm_native_gpu_profile_t prof = {};
    if (!sku)
        return prof;
    const uint32_t gc_ver = (static_cast<uint32_t>(sku->gc_major) << 16u) |
                            (static_cast<uint32_t>(sku->gc_minor) << 8u) |
                            static_cast<uint32_t>(sku->gc_rev);
    gm_native_gpu_profile_from_geometry(&prof, gc_ver, sku->num_se, sku->num_cu_total);
    return prof;
}

uint32_t default_wg_x_for_pass(gm::native::NativeRtBvh8Pass pass) {
    using P = gm::native::NativeRtBvh8Pass;
    switch (pass) {
    case P::MortonSort32:
    case P::MortonSort64:  return gm::native::kNativeRtMortonWorkgroupSize;
    case P::PairTriangles:
    case P::IdPrefixSum:   return gm::native::kNativeRtPairTriWorkgroupSize;
    case P::Ploc:          return gm::native::kNativeRtPlocWorkgroupSize;
    default:               return 64u;
    }
}

bool build_test_bvh8_bundle(gm::native::Gmnirb1Bundle &out_bundle,
                            gm::native::NativeRtBvh8Pass omit_pass = gm::native::NativeRtBvh8Pass::Count,
                            gm::native::NativeRtBvh8Pass break_w64_pass = gm::native::NativeRtBvh8Pass::Count,
                            uint32_t break_w64_flags = gm::native::GMNIRB1_FLAG_NONE,
                            uint32_t break_wg_x = 0u) {
    const uint64_t kAbi = gm::native::gmnirb1_compute_wire_abi_hash("test-mesa-v27-bvh8");
    gm::native::Gmnirb1Builder builder(kAbi, "test-mesa-v27-bvh8");
    for (uint8_t p = 0u; p < static_cast<uint8_t>(gm::native::NativeRtBvh8Pass::Count); ++p) {
        const auto pass = static_cast<gm::native::NativeRtBvh8Pass>(p);
        if (pass == omit_pass)
            continue;

        gm::native::Gmnirb1EntryInput in{};
        in.name = gm::native::native_rt_bvh8_pass_entry_name(pass);
        in.kind = gm::native::native_rt_bvh8_pass_expected_kind(pass);
        in.variant_key = 0x1000ull + p;
        in.workgroup_size[0] = (pass == break_w64_pass && break_wg_x != 0u)
                                   ? break_wg_x
                                   : default_wg_x_for_pass(pass);
        in.workgroup_size[1] = 1u;
        in.workgroup_size[2] = 1u;
        if (pass == break_w64_pass && break_wg_x == 0u) {
            in.flags = break_w64_flags;
        } else {
            in.flags = gm::native::native_rt_bvh8_pass_requires_wave64(pass)
                           ? gm::native::GMNIRB1_FLAG_REQUIRE_WAVE64
                           : gm::native::GMNIRB1_FLAG_NONE;
        }
        /* Synthetic serialized-NIR-like payload (strictly zero SPIR-V magic). */
        in.nir_bytes = {0x4Eu, 0x49u, 0x52u, 0x31u, p, 0x12u, 0x34u, 0x56u};
        if (builder.add_entry(in) != gm::native::Gmnirb1Status::Ok)
            return false;
    }

    std::vector<uint8_t> bytes;
    if (builder.finalize(bytes) != gm::native::Gmnirb1Status::Ok)
        return false;
    if (gm::native::gmnirb1_contains_spirv_magic(bytes.data(), bytes.size()))
        return false;
    return out_bundle.load_from_bytes(std::move(bytes), kAbi) ==
           gm::native::Gmnirb1Status::Ok;
}

void build_test_shader_table(
    gm::native::NativeRtBvh8PassShader out_shaders[static_cast<size_t>(gm::native::NativeRtBvh8Pass::Count)],
    uint32_t elf_mach = GM_NATIVE_EF_AMDGPU_MACH_GFX1201) {
    for (uint8_t p = 0u; p < static_cast<uint8_t>(gm::native::NativeRtBvh8Pass::Count); ++p) {
        const auto pass = static_cast<gm::native::NativeRtBvh8Pass>(p);
        auto &s = out_shaders[p];
        s = {};
        s.pass = pass;
        s.code_va = 0x0000000400000000ull + static_cast<uint64_t>(p) * 4096ull;
        s.rsrc1 = 0x002C0041u;
        s.rsrc2 = 0x0000008Cu;
        s.rsrc3 = 0x00000100u;
        s.workgroup_size[0] = default_wg_x_for_pass(pass);
        s.workgroup_size[1] = 1u;
        s.workgroup_size[2] = 1u;
        s.wave_size = 64u;
        s.elf_e_flags = elf_mach;
        s.lds_bytes = 2048u;
        s.valid = true;
    }
}

struct Pm4ScanStats {
    uint32_t direct_w64 = 0u;
    uint32_t direct_w32 = 0u;
    uint32_t indirect_w64 = 0u;
    uint32_t indirect_w32 = 0u;
    uint32_t partial_tg_violations = 0u;
    uint32_t cs_flushes = 0u;
    uint32_t l0_acquires = 0u;
    uint32_t indirect_acquires = 0u;
    uint32_t host_acquires = 0u;
    bool     valid = false;
};

Pm4ScanStats scan_compute_pm4(const std::vector<uint32_t> &dw) {
    Pm4ScanStats st{};
    if (dw.empty() || (dw.size() % 8u) != 0u)
        return st;
    size_t i = 0u;
    while (i < dw.size()) {
        const uint32_t hdr = dw[i];
        if (hdr == GM_NATIVE_PM4_PKT3_NOP1) {
            ++i;
            continue;
        }
        const uint32_t type = (hdr >> 30u) & 3u;
        const uint32_t count = ((hdr >> 16u) & 0x3FFFu) + 1u;
        const uint32_t op = (hdr >> 8u) & 0xFFu;
        if (type != GM_NATIVE_PM4_TYPE3 || i + 1u + count > dw.size())
            return st;

        if (op == GM_NATIVE_PM4_OP_DISPATCH_DIRECT && count == 4u) {
            const uint32_t init = dw[i + 4u];
            if ((init & GM_NATIVE_DISP_PARTIAL_TG_EN) != 0u)
                ++st.partial_tg_violations;
            if ((init & GM_NATIVE_DISP_CS_W32_EN) == 0u)
                ++st.direct_w64;
            else if ((init & GM_NATIVE_DISP_CS_W32_EN) != 0u)
                ++st.direct_w32;
        } else if (op == GM_NATIVE_PM4_OP_DISPATCH_INDIRECT && count == 3u) {
            const uint32_t init = dw[i + 3u];
            if ((init & GM_NATIVE_DISP_PARTIAL_TG_EN) != 0u)
                ++st.partial_tg_violations;
            if ((init & GM_NATIVE_DISP_CS_W32_EN) == 0u)
                ++st.indirect_w64;
            else if ((init & GM_NATIVE_DISP_CS_W32_EN) != 0u)
                ++st.indirect_w32;
        } else if (op == GM_NATIVE_PM4_OP_EVENT_WRITE && count == 1u) {
            if (dw[i + 1u] == GM_NATIVE_EVENT_WORD_CS_PARTIAL_FLUSH)
                ++st.cs_flushes;
        } else if (op == GM_NATIVE_PM4_OP_ACQUIRE_MEM && count == 7u) {
            const uint32_t gcr = dw[i + 7u];
            if (gcr == GM_NATIVE_GCR_CNTL_L0_COHERENT)
                ++st.l0_acquires;
            else if (gcr == GM_NATIVE_GCR_CNTL_INDIRECT)
                ++st.indirect_acquires;
            else if (gcr == GM_NATIVE_GCR_CNTL_HOST_VISIBLE)
                ++st.host_acquires;
        }
        i += 1u + count;
    }
    st.valid = (i == dw.size());
    return st;
}

/* ---- Test 1: BVH8 BLAS sizing (Triangles, AABBs, Curves, Motion) ---- */
void test_bvh8_blas_sizing_and_pm4() {
    gm::native::Gmnirb1Bundle bundle;
    EXPECT(build_test_bvh8_bundle(bundle), "build valid test BVH8 GMNIRB1 bundle");

    gm::native::NativeRtBvh8PassShader shaders[static_cast<size_t>(gm::native::NativeRtBvh8Pass::Count)];
    build_test_shader_table(shaders);
    const gm_native_gpu_profile_t prof = profile_from_emu_sku(RDNA4_SKU_NAVI44_FULL_BAR);

    /* 1a. Static Triangles BLAS -> PLOC + batch_compress + indirect encode_compact + retry */
    {
        gm::native::NativeRtBvh8BuildRequest req{};
        req.level = gm::native::NativeRtAsLevel::Blas;
        req.mode = gm::native::NativeRtBuildMode::Build;
        req.usage_flags = gm::native::NATIVE_RT_USAGE_PREFER_FAST_TRACE |
                          gm::native::NATIVE_RT_USAGE_ALLOW_COMPACTION;
        req.require_va_validation = true;
        req.dst_as_va = 0x0000000100000000ull;
        req.dst_as_capacity = 64ull * 1024ull * 1024ull;
        req.scratch_va = 0x0000000120000000ull;
        req.scratch_capacity = 64ull * 1024ull * 1024ull;

        gm::native::NativeRtGeometryDesc g{};
        g.kind = gm::native::NativeRtGeometryKind::Triangles;
        g.primitive_count = 4096u;
        g.vertex_stride = 12u;
        g.index_bytes = 4u;
        g.data_va = 0x0000000140000000ull;
        g.index_va = 0x0000000141000000ull;
        req.geometries.push_back(g);

        gm::native::NativeRtBvh8DispatchPlan dplan{};
        EXPECT(gm::native::native_rt_bvh8_build_dispatch_plan(req, bundle, dplan) ==
                   gm::native::NativeRtBvh8Status::Ok,
               "static triangle BLAS plan succeeds");
        const auto &m = dplan.memory;
        EXPECT(m.builder == gm::native::NativeRtInternalBuilder::Ploc, "static tri uses PLOC");
        EXPECT(m.batch_compress_triangles && !m.pair_compress_triangles,
               "static tri uses GFX12 batch compression");
        EXPECT(m.hw_leaf_count == 2048u, "batch compress halves worst-case triangle leaf nodes");
        EXPECT((m.bvh_offset % 128u) == 0u, "bvh_offset 128B aligned");
        EXPECT((m.result_bytes % 256u) == 0u, "result_bytes 256B aligned");
        EXPECT((m.build_scratch_bytes % 256u) == 0u, "scratch_bytes 256B aligned");
        EXPECT(m.compacted_min_bytes <= m.result_bytes && (m.compacted_min_bytes % 256u) == 0u,
               "compacted bound valid and <= result_bytes");
        EXPECT(m.sidecar_bytes == 0ull, "static tri has zero sidecar");

        gm::native::NativeRtBvh8Pm4Result pm4{};
        EXPECT(gm::native::native_rt_bvh8_emit_pm4(
                   prof, dplan, shaders, 0x0000000160000000ull, 0x0000000170000000ull, pm4) ==
                   gm::native::NativeRtBvh8Status::Ok,
               "static tri BLAS PM4 emission succeeds");
        const Pm4ScanStats scan = scan_compute_pm4(pm4.dwords);
        EXPECT(scan.valid, "PM4 stream parses cleanly");
        EXPECT(scan.partial_tg_violations == 0u, "PARTIAL_TG_EN strictly 0");
        EXPECT(scan.direct_w32 == 0u && scan.indirect_w32 == 0u, "all BVH8 dispatches Wave64");
        EXPECT(scan.indirect_w64 == 2u, "encode_compact + retry emitted as 2 indirect W64 dispatches");
        EXPECT(scan.indirect_acquires == 2u, "2 indirect GL2_WB barriers before indirect dispatches");
        EXPECT(scan.host_acquires == 1u, "final host-visible GL2 rinse barrier emitted");
    }

    /* 1b. Curves BLAS (Metal 3.1 BSpline + sub_splits=4) */
    {
        gm::native::NativeRtBvh8BuildRequest req{};
        req.level = gm::native::NativeRtAsLevel::Blas;
        req.mode = gm::native::NativeRtBuildMode::Build;
        req.require_va_validation = true;
        req.dst_as_va = 0x0000000100000000ull;
        req.dst_as_capacity = 64ull * 1024ull * 1024ull;
        req.scratch_va = 0x0000000120000000ull;
        req.scratch_capacity = 64ull * 1024ull * 1024ull;
        req.sidecar_va = 0x0000000130000000ull;
        req.sidecar_capacity = 16ull * 1024ull * 1024ull;

        gm::native::NativeRtGeometryDesc g{};
        g.kind = gm::native::NativeRtGeometryKind::Curves;
        g.primitive_count = 512u;
        g.data_va = 0x0000000140000000ull;
        g.aux_va = 0x0000000141000000ull;
        g.curve.curve_type = gm::native::NativeRtCurveType::Round;
        g.curve.basis = gm::native::NativeRtCurveBasis::BSpline;
        g.curve.segment_control_point_count = 4u;
        g.curve.sub_splits = 4u;
        g.curve.control_point_count = 2048u;
        req.geometries.push_back(g);

        gm::native::NativeRtBvh8DispatchPlan dplan{};
        EXPECT(gm::native::native_rt_bvh8_build_dispatch_plan(req, bundle, dplan) ==
                   gm::native::NativeRtBvh8Status::Ok,
               "curves BLAS plan succeeds");
        EXPECT(dplan.memory.needs_curve_expansion, "curves expansion enabled");
        EXPECT(dplan.memory.total_leaf_count == 2048u, "512 segments * 4 splits = 2048 AABB leaves");
        EXPECT(dplan.memory.sidecar_bytes == 512ull * 64ull, "exact curve segment sidecar size");
        EXPECT(dplan.steps[0].pass == gm::native::NativeRtBvh8Pass::CurvesExpand,
               "first pass is CurvesExpand");
    }

    /* 1c. Motion Triangles BLAS (8 keyframes, RTMG sidecar) */
    {
        gm::native::NativeRtBvh8BuildRequest req{};
        req.level = gm::native::NativeRtAsLevel::Blas;
        req.mode = gm::native::NativeRtBuildMode::Build;
        req.require_va_validation = true;
        req.dst_as_va = 0x0000000100000000ull;
        req.dst_as_capacity = 64ull * 1024ull * 1024ull;
        req.scratch_va = 0x0000000120000000ull;
        req.scratch_capacity = 64ull * 1024ull * 1024ull;
        req.sidecar_va = 0x0000000130000000ull;
        req.sidecar_capacity = 16ull * 1024ull * 1024ull;

        gm::native::NativeRtGeometryDesc g{};
        g.kind = gm::native::NativeRtGeometryKind::MotionTriangles;
        g.primitive_count = 256u;
        g.data_va = 0x0000000140000000ull;
        g.aux_va = 0x0000000141000000ull;
        g.motion.keyframe_count = 8u;
        g.motion.start_time = 0.0f;
        g.motion.end_time = 1.0f;
        g.motion.start_border = gm::native::NativeRtMotionBorderMode::Clamp;
        g.motion.end_border = gm::native::NativeRtMotionBorderMode::Vanish;
        req.geometries.push_back(g);

        gm::native::NativeRtBvh8DispatchPlan dplan{};
        EXPECT(gm::native::native_rt_bvh8_build_dispatch_plan(req, bundle, dplan) ==
                   gm::native::NativeRtBvh8Status::Ok,
               "motion triangles BLAS plan succeeds");
        EXPECT(dplan.memory.needs_motion_expansion, "motion expansion enabled");
        const uint64_t expected_raw = 48ull + 256ull * 8ull * 36ull;
        const uint64_t expected_aligned = (expected_raw + 255ull) & ~255ull;
        EXPECT(dplan.memory.sidecar_bytes == expected_aligned, "exact motion BLAS sidecar bytes");
        EXPECT(dplan.steps[0].pass == gm::native::NativeRtBvh8Pass::MotionBlasExpand,
               "first pass is MotionBlasExpand");
    }

    /* 1d. BLAS Refit (Update) & Compaction Copy */
    {
        gm::native::NativeRtBvh8BuildRequest req{};
        req.level = gm::native::NativeRtAsLevel::Blas;
        req.mode = gm::native::NativeRtBuildMode::Refit;
        req.usage_flags = gm::native::NATIVE_RT_USAGE_ALLOW_REFIT;
        req.require_va_validation = true;
        req.in_place_refit = true;
        req.src_as_va = 0x0000000100000000ull;
        req.dst_as_va = 0x0000000100000000ull;
        req.dst_as_capacity = 16ull * 1024ull * 1024ull;
        req.scratch_va = 0x0000000120000000ull;
        req.scratch_capacity = 16ull * 1024ull * 1024ull;

        gm::native::NativeRtGeometryDesc g{};
        g.kind = gm::native::NativeRtGeometryKind::Triangles;
        g.primitive_count = 1024u;
        g.data_va = 0x0000000140000000ull;
        req.geometries.push_back(g);

        gm::native::NativeRtBvh8DispatchPlan dplan{};
        EXPECT(gm::native::native_rt_bvh8_build_dispatch_plan(req, bundle, dplan) ==
                   gm::native::NativeRtBvh8Status::Ok,
               "in-place BLAS refit plan succeeds");
        EXPECT(dplan.steps.size() == 1u &&
                   dplan.steps[0].pass == gm::native::NativeRtBvh8Pass::Update &&
                   dplan.steps[0].is_indirect,
               "BLAS refit emits single indirect update_gfx12 pass");

        gm::native::NativeRtBvh8Pm4Result pm4{};
        EXPECT(gm::native::native_rt_bvh8_emit_pm4(
                   prof, dplan, shaders, 0x0000000160000000ull, 0x0000000170000000ull, pm4) ==
                   gm::native::NativeRtBvh8Status::Ok,
               "BLAS refit PM4 emission succeeds");
        EXPECT(pm4.indirect_dispatches == 1u && pm4.indirect_barriers == 1u,
               "BLAS refit emits indirect dispatch + indirect barrier");

        /* Compaction Copy */
        req.mode = gm::native::NativeRtBuildMode::Compact;
        req.dst_as_va = 0x0000000150000000ull;
        EXPECT(gm::native::native_rt_bvh8_build_dispatch_plan(req, bundle, dplan) ==
                   gm::native::NativeRtBvh8Status::Ok,
               "BLAS compaction copy plan succeeds");
        EXPECT(dplan.steps.size() == 1u && dplan.steps[0].pass == gm::native::NativeRtBvh8Pass::Copy,
               "compaction emits Copy pass");
    }

    ++g_pass;
}

/* ---- Test 2: TLAS / MDLAS + Class A Instance Transpose + Motion TLAS ---- */
void test_bvh8_tlas_mdlas_and_transpose() {
    gm::native::Gmnirb1Bundle bundle;
    EXPECT(build_test_bvh8_bundle(bundle), "build valid test BVH8 bundle");

    gm::native::NativeRtBvh8PassShader shaders[static_cast<size_t>(gm::native::NativeRtBvh8Pass::Count)];
    build_test_shader_table(shaders);

    for (int level_idx = 0; level_idx < 2; ++level_idx) {
        gm::native::NativeRtBvh8BuildRequest req{};
        req.level = (level_idx == 0) ? gm::native::NativeRtAsLevel::Tlas
                                     : gm::native::NativeRtAsLevel::Mdlas;
        req.mode = gm::native::NativeRtBuildMode::Build;
        req.require_va_validation = true;
        req.dst_as_va = 0x0000000200000000ull;
        req.dst_as_capacity = 64ull * 1024ull * 1024ull;
        req.scratch_va = 0x0000000220000000ull;
        req.scratch_capacity = 64ull * 1024ull * 1024ull;
        req.sidecar_va = 0x0000000230000000ull;
        req.sidecar_capacity = 16ull * 1024ull * 1024ull;

        req.instances.instance_count = 512u;
        req.instances.format = (level_idx == 0) ? gm::native::NativeRtInstanceDescFormat::Motion
                                                : gm::native::NativeRtInstanceDescFormat::UserId;
        req.instances.stride_bytes = (level_idx == 0) ? 44u : 68u;
        req.instances.has_motion_transforms = (level_idx == 0);
        req.instances.motion_transform_count = (level_idx == 0) ? 2048u : 0u;
        req.instances.instances_va = 0x0000000240000000ull;
        req.instances.blas_table_va = 0x0000000241000000ull;
        req.instances.blas_table_count = 64u;
        req.instances.motion_transforms_va = (level_idx == 0) ? 0x0000000242000000ull : 0ull;

        gm::native::NativeRtBvh8DispatchPlan dplan{};
        EXPECT(gm::native::native_rt_bvh8_build_dispatch_plan(req, bundle, dplan) ==
                   gm::native::NativeRtBvh8Status::Ok,
               "TLAS/MDLAS dispatch plan succeeds");
        EXPECT(dplan.memory.builder == gm::native::NativeRtInternalBuilder::Hploc,
               "TLAS/MDLAS >4 instances uses HPLOC");
        EXPECT(dplan.memory.u64_morton_keys, "TLAS/MDLAS uses 64-bit Morton keys");
        EXPECT(dplan.memory.needs_instance_transpose, "Class A instance transpose scheduled");
        EXPECT(dplan.memory.write_leaf_node_offsets, "TLAS/MDLAS writes leaf node offsets");

        bool saw_transpose = false;
        bool saw_morton64 = false;
        bool saw_hploc = false;
        bool saw_motion_tlas = false;
        for (const auto &s : dplan.steps) {
            if (s.pass == gm::native::NativeRtBvh8Pass::InstanceTranspose) saw_transpose = true;
            if (s.pass == gm::native::NativeRtBvh8Pass::MortonSort64) saw_morton64 = true;
            if (s.pass == gm::native::NativeRtBvh8Pass::Hploc) saw_hploc = true;
            if (s.pass == gm::native::NativeRtBvh8Pass::MotionTlasExpand) saw_motion_tlas = true;
        }
        EXPECT(saw_transpose && saw_morton64 && saw_hploc,
               "TLAS/MDLAS includes InstanceTranspose + MortonSort64 + HPLOC");
        EXPECT(saw_motion_tlas == (level_idx == 0), "MotionTlasExpand only when motion instances");

        /* Emit across all 6 RDNA 4 SKUs */
        for (int s = 0; s < RDNA4_SKU_COUNT; ++s) {
            const gm_native_gpu_profile_t prof =
                profile_from_emu_sku(static_cast<rdna4_sku_id_t>(s));
            gm::native::NativeRtBvh8Pm4Result pm4{};
            EXPECT(gm::native::native_rt_bvh8_emit_pm4(
                       prof, dplan, shaders, 0x0000000260000000ull, 0x0000000270000000ull, pm4) ==
                       gm::native::NativeRtBvh8Status::Ok,
                   "TLAS/MDLAS PM4 emission succeeds on all 6 RDNA 4 SKUs");
            const Pm4ScanStats scan = scan_compute_pm4(pm4.dwords);
            EXPECT(scan.valid && scan.partial_tg_violations == 0u,
                   "TLAS/MDLAS PM4 valid with PARTIAL_TG_EN=0");
        }
    }

    ++g_pass;
}

/* ---- Test 3: Single-Level HW Stack (bvh_stack_rtn_amd) vs MLAS Software Stack ---- */
void test_traversal_stack_selection_all_skus() {
    for (int s = 0; s < RDNA4_SKU_COUNT; ++s) {
        const gm_native_gpu_profile_t prof =
            profile_from_emu_sku(static_cast<rdna4_sku_id_t>(s));

        /* 3a. Single-level compute ray query -> GFX12 HW ds_bvh_stack_rtn in LDS */
        {
            gm::native::NativeRtTraversalStackRequest req{};
            req.is_compute_stage = true;
            req.allow_multi_level = false;
            req.max_instance_depth = 1u;
            req.active_ray_queries = 1u;
            req.workgroup_size[0] = 64u;
            req.wave_size = 64u;
            req.existing_lds_bytes = 1024u;

            gm::native::NativeRtTraversalStackPlan plan{};
            EXPECT(gm::native::native_rt_bvh8_select_traversal_stack(prof, req, plan) ==
                       gm::native::NativeRtBvh8Status::Ok,
                   "single-level HW stack plan succeeds");
            EXPECT(plan.stack_kind == gm::native::NativeRtTraversalStackKind::HwBvhStackRtnLds,
                   "selected HwBvhStackRtnLds");
            EXPECT(plan.use_bvh_stack_rtn_amd && plan.use_shared_lds_stack && !plan.mlas_enabled,
                   "HW bvh_stack_rtn_amd active");
            EXPECT(plan.stack_entries_per_lane == 16u, "single RQ gets 16 LDS stack entries");
            EXPECT(plan.lds_stack_bytes == 64u * 16u * 4u, "exact LDS stack size");
            EXPECT(plan.hw_stack_max_base_dwords < gm::native::kNativeRtHwStackMaxBaseDwords,
                   "GFX12 14-bit HW stack base in range");
            EXPECT(plan.scratch_bytes_per_lane == 0u, "zero scratch required for pure HW LDS stack");
        }

        /* 3b. MLAS depth=3 -> strictly MLAS software stack (NEVER bvh_stack_rtn_amd) */
        {
            gm::native::NativeRtTraversalStackRequest req{};
            req.is_compute_stage = true;
            req.allow_multi_level = true;
            req.max_instance_depth = 3u;
            req.active_ray_queries = 1u;
            req.workgroup_size[0] = 64u;
            req.wave_size = 64u;

            gm::native::NativeRtTraversalStackPlan plan{};
            EXPECT(gm::native::native_rt_bvh8_select_traversal_stack(prof, req, plan) ==
                       gm::native::NativeRtBvh8Status::Ok,
                   "MLAS depth=3 stack plan succeeds");
            EXPECT(plan.stack_kind == gm::native::NativeRtTraversalStackKind::MlasSoftwareStack,
                   "selected MlasSoftwareStack");
            EXPECT(!plan.use_bvh_stack_rtn_amd && plan.mlas_enabled,
                   "MLAS never enables single-level HW bvh_stack_rtn_amd");
            EXPECT(plan.stack_entries_per_lane == 76u, "MLAS uses 76-entry ring stack");
            EXPECT(plan.scratch_bytes_per_lane == 76u * 4u + 3u * 52u,
                   "MLAS scratch includes 76 entries + 3 level states");
            EXPECT((plan.scratch_bytes_per_wave & 255u) == 0u &&
                       (plan.scratch_bytes_per_wave & 256u) != 0u,
                   "GFX12 scratch bytes per wave is 256B odd-channel aligned");
            EXPECT(plan.scratch_tmpring_size != 0u && plan.total_scratch_pool_bytes > 0ull,
                   "valid GFX12 COMPUTE_TMPRING_SIZE derived per SKU");
        }

        /* 3c. LDS exhausted -> fallback to SwScratchStack */
        {
            gm::native::NativeRtTraversalStackRequest req{};
            req.is_compute_stage = true;
            req.allow_multi_level = false;
            req.max_instance_depth = 1u;
            req.workgroup_size[0] = 256u;
            req.existing_lds_bytes = 60000u;

            gm::native::NativeRtTraversalStackPlan plan{};
            EXPECT(gm::native::native_rt_bvh8_select_traversal_stack(prof, req, plan) ==
                       gm::native::NativeRtBvh8Status::Ok,
                   "LDS-full single-level fallback succeeds");
            EXPECT(plan.stack_kind == gm::native::NativeRtTraversalStackKind::SwScratchStack &&
                       !plan.use_bvh_stack_rtn_amd && plan.stack_entries_per_lane == 76u,
                   "LDS-full falls back to 76-entry scratch stack");
        }

        /* 3d. Fail-closed MLAS depth violations */
        {
            gm::native::NativeRtTraversalStackRequest bad{};
            bad.allow_multi_level = true;
            bad.max_instance_depth = 4u; /* > kNativeRtMaxMlasDepth (3) */
            gm::native::NativeRtTraversalStackPlan plan{};
            EXPECT(gm::native::native_rt_bvh8_select_traversal_stack(prof, bad, plan) ==
                       gm::native::NativeRtBvh8Status::UnsupportedMlasDepth,
                   "reject MLAS depth > 3");

            bad.allow_multi_level = false;
            bad.max_instance_depth = 2u; /* inconsistent */
            EXPECT(gm::native::native_rt_bvh8_select_traversal_stack(prof, bad, plan) ==
                       gm::native::NativeRtBvh8Status::UnsupportedMlasDepth,
                   "reject depth > 1 without allow_multi_level");
        }
    }

    ++g_pass;
}

/* ---- Test 4: GMNIRB1 Wave64 Enforcement ---- */
void test_gmnirb1_wave64_enforcement() {
    /* Missing GMNIRB1_FLAG_REQUIRE_WAVE64 on Encode -> rejected */
    {
        gm::native::Gmnirb1Bundle bad_bundle;
        EXPECT(build_test_bvh8_bundle(bad_bundle, gm::native::NativeRtBvh8Pass::Count,
                                      gm::native::NativeRtBvh8Pass::Encode,
                                      gm::native::GMNIRB1_FLAG_NONE),
               "build bundle missing Wave64 flag on Encode");
        const gm::native::Gmnirb1EntryView *v = nullptr;
        EXPECT(gm::native::native_rt_bvh8_select_bundle_entry(
                   bad_bundle, gm::native::NativeRtBvh8Pass::Encode, &v) ==
                   gm::native::NativeRtBvh8Status::BundleWave64Violation,
               "reject BVH8 entry without GMNIRB1_FLAG_REQUIRE_WAVE64");
    }

    /* Conflicting WAVE32 + WAVE64 flags -> rejected */
    {
        gm::native::Gmnirb1Bundle bad_bundle;
        EXPECT(build_test_bvh8_bundle(bad_bundle, gm::native::NativeRtBvh8Pass::Count,
                                      gm::native::NativeRtBvh8Pass::Ploc,
                                      gm::native::GMNIRB1_FLAG_REQUIRE_WAVE64 |
                                          gm::native::GMNIRB1_FLAG_REQUIRE_WAVE32),
               "build bundle with conflicting W32|W64 flags");
        const gm::native::Gmnirb1EntryView *v = nullptr;
        EXPECT(gm::native::native_rt_bvh8_select_bundle_entry(
                   bad_bundle, gm::native::NativeRtBvh8Pass::Ploc, &v) ==
                   gm::native::NativeRtBvh8Status::BundleWave64Violation,
               "reject conflicting Wave32+Wave64 flags");
    }

    /* Non-Wave64-multiple workgroup size (32) on Class B BVH8 pass -> rejected */
    {
        gm::native::Gmnirb1Bundle bad_bundle;
        EXPECT(build_test_bvh8_bundle(bad_bundle, gm::native::NativeRtBvh8Pass::Count,
                                      gm::native::NativeRtBvh8Pass::Hploc,
                                      gm::native::GMNIRB1_FLAG_REQUIRE_WAVE64, 32u),
               "build bundle with wg_x=32 on Hploc");
        const gm::native::Gmnirb1EntryView *v = nullptr;
        EXPECT(gm::native::native_rt_bvh8_select_bundle_entry(
                   bad_bundle, gm::native::NativeRtBvh8Pass::Hploc, &v) ==
                   gm::native::NativeRtBvh8Status::BundleWave64Violation,
               "reject non-Wave64 workgroup size on BVH8 pass");
    }

    /* Missing entry -> BundleEntryMissing */
    {
        gm::native::Gmnirb1Bundle bad_bundle;
        EXPECT(build_test_bvh8_bundle(bad_bundle, gm::native::NativeRtBvh8Pass::MortonSort64),
               "build bundle omitting MortonSort64");
        const gm::native::Gmnirb1EntryView *v = nullptr;
        EXPECT(gm::native::native_rt_bvh8_select_bundle_entry(
                   bad_bundle, gm::native::NativeRtBvh8Pass::MortonSort64, &v) ==
                   gm::native::NativeRtBvh8Status::BundleEntryMissing,
               "reject missing MortonSort64 entry");
    }

    /* PM4 emitter rejects Wave32 compiled shader on Class B BVH8 pass */
    {
        gm::native::Gmnirb1Bundle bundle;
        EXPECT(build_test_bvh8_bundle(bundle), "build valid bundle");
        gm::native::NativeRtBvh8BuildRequest req{};
        req.level = gm::native::NativeRtAsLevel::Blas;
        gm::native::NativeRtGeometryDesc g{};
        g.kind = gm::native::NativeRtGeometryKind::Aabbs;
        g.primitive_count = 32u;
        g.vertex_stride = 24u;
        req.geometries.push_back(g);

        gm::native::NativeRtBvh8DispatchPlan dplan{};
        EXPECT(gm::native::native_rt_bvh8_build_dispatch_plan(req, bundle, dplan) ==
                   gm::native::NativeRtBvh8Status::Ok,
               "AABB BLAS plan succeeds");

        gm::native::NativeRtBvh8PassShader shaders[static_cast<size_t>(gm::native::NativeRtBvh8Pass::Count)];
        build_test_shader_table(shaders);
        shaders[static_cast<size_t>(gm::native::NativeRtBvh8Pass::EncodeGeneric)].wave_size = 32u;

        const gm_native_gpu_profile_t prof = profile_from_emu_sku(RDNA4_SKU_NAVI48_32G_FULL_BAR);
        gm::native::NativeRtBvh8Pm4Result pm4{};
        EXPECT(gm::native::native_rt_bvh8_emit_pm4(
                   prof, dplan, shaders, 0x0000000160000000ull, 0x0000000170000000ull, pm4) ==
                   gm::native::NativeRtBvh8Status::BundleWave64Violation,
               "PM4 emitter rejects Wave32 shader for BVH8 Encode");
    }

    ++g_pass;
}

/* ---- Test 5: IFT / VFT Inline vs ACO Indirect Call + Security & Retirement ---- */
void test_ift_vft_planner_and_security() {
    EXPECT(gm::native::native_rt_is_legacy_sbt_retired(), "legacy Vulkan SBT is retired");
    EXPECT(gm::native::native_rt_reject_legacy_sbt(true) ==
               gm::native::NativeRtIftStatus::LegacySbtRetired,
           "reject legacy GARNET_RT_PIPELINE SBT fail-closed");
    EXPECT(gm::native::native_rt_reject_legacy_sbt(false) == gm::native::NativeRtIftStatus::Ok,
           "accept non-SBT native path");

    for (int s = 0; s < RDNA4_SKU_COUNT; ++s) {
        const gm_native_gpu_profile_t prof =
            profile_from_emu_sku(static_cast<rdna4_sku_id_t>(s));

        gm::native::NativeRtFnWhitelist wl;
        /* Register 6 IFT intersection functions + 6 VFT visible callable functions. */
        for (uint32_t i = 0u; i < 6u; ++i) {
            gm::native::NativeRtCompiledFunction ifn{};
            ifn.code_va = 0x0000000500000000ull + static_cast<uint64_t>(i) * 512ull;
            ifn.code_size_bytes = 256u;
            ifn.rsrc1 = 0x002C0041u;
            ifn.rsrc2 = 0x0000008Cu;
            ifn.rsrc3 = 0x00000080u;
            ifn.wave_size = 64u;
            ifn.elf_e_flags = (i & 1u) ? GM_NATIVE_EF_AMDGPU_MACH_GFX1200
                                       : GM_NATIVE_EF_AMDGPU_MACH_GFX1201;
            ifn.scratch_bytes_per_lane = 64u + i * 16u;
            ifn.signature_hash = 0x11223344u;
            ifn.kind = (i == 0u) ? gm::native::NativeRtFnKind::TriangleIntersection
                                 : (i == 1u ? gm::native::NativeRtFnKind::BoundingBoxIntersection
                                            : gm::native::NativeRtFnKind::AnyHit);
            EXPECT(wl.register_function(prof, ifn) == gm::native::NativeRtIftStatus::Ok,
                   "register IFT function in whitelist");

            gm::native::NativeRtCompiledFunction vfn = ifn;
            vfn.code_va = 0x0000000600000000ull + static_cast<uint64_t>(i) * 512ull;
            vfn.kind = gm::native::NativeRtFnKind::VisibleCallable;
            vfn.signature_hash = 0x55667788u;
            EXPECT(wl.register_function(prof, vfn) == gm::native::NativeRtIftStatus::Ok,
                   "register VFT function in whitelist");
        }

        /* 5a. Small IFT (3 unique functions <= threshold 4) -> InlineSwitch */
        {
            gm::native::NativeRtFnTablePlanRequest req{};
            req.table_kind = gm::native::NativeRtFnTableKind::IntersectionFunctionTable;
            req.capability_flags = gm::native::NATIVE_RT_IFT_CAP_TRIANGLE |
                                   gm::native::NATIVE_RT_IFT_CAP_BOUNDING_BOX |
                                   gm::native::NATIVE_RT_IFT_CAP_ANY_HIT;
            req.slot_count = 8u;
            req.caller_wave_size = 64u;
            req.inline_threshold = 4u;
            req.table_gpu_va = 0x0000000700000000ull;
            req.table_capacity_bytes = 8u * gm::native::kNativeRtFnTableEntryBytes;
            for (uint32_t i = 0u; i < 3u; ++i) {
                gm::native::NativeRtFnTableSlotBinding b{};
                b.slot_index = i;
                b.code_va = 0x0000000500000000ull + static_cast<uint64_t>(i) * 512ull;
                b.arg_buffer_va = 0x0000000710000000ull + static_cast<uint64_t>(i) * 64ull;
                b.arg_buffer_bytes = 64u;
                req.bindings.push_back(b);
            }

            gm::native::NativeRtFnTablePlan plan{};
            EXPECT(gm::native::native_rt_ift_plan_table(prof, wl, req, plan) ==
                       gm::native::NativeRtIftStatus::Ok,
                   "small IFT plan succeeds");
            EXPECT(plan.strategy == gm::native::NativeRtFnDispatchStrategy::InlineSwitch,
                   "small IFT selects InlineSwitch");
            EXPECT(plan.unique_function_count == 3u && plan.inline_target_vas.size() == 3u,
                   "inline target VA list matches 3 unique functions");
            EXPECT(gm::native::native_rt_ift_verify_packed_table(
                       wl, req.table_kind, 64u, plan.packed_bytes.data(), plan.packed_bytes.size(),
                       req.slot_count) == gm::native::NativeRtIftStatus::Ok,
                   "packed small IFT passes whitelist verification");
        }

        /* 5b. Large IFT (6 unique functions > threshold 4) -> ACO Native Indirect Call */
        {
            gm::native::NativeRtFnTablePlanRequest req{};
            req.table_kind = gm::native::NativeRtFnTableKind::IntersectionFunctionTable;
            req.capability_flags = gm::native::NATIVE_RT_IFT_CAP_TRIANGLE |
                                   gm::native::NATIVE_RT_IFT_CAP_BOUNDING_BOX |
                                   gm::native::NATIVE_RT_IFT_CAP_ANY_HIT;
            req.slot_count = 16u;
            req.caller_wave_size = 64u;
            req.inline_threshold = 4u;
            req.table_gpu_va = 0x0000000700010000ull;
            req.table_capacity_bytes = 16u * gm::native::kNativeRtFnTableEntryBytes;
            for (uint32_t i = 0u; i < 6u; ++i) {
                gm::native::NativeRtFnTableSlotBinding b{};
                b.slot_index = i * 2u;
                b.code_va = 0x0000000500000000ull + static_cast<uint64_t>(i) * 512ull;
                req.bindings.push_back(b);
            }

            gm::native::NativeRtFnTablePlan plan{};
            EXPECT(gm::native::native_rt_ift_plan_table(prof, wl, req, plan) ==
                       gm::native::NativeRtIftStatus::Ok,
                   "large IFT plan succeeds");
            EXPECT(plan.strategy == gm::native::NativeRtFnDispatchStrategy::AcoIndirectCall,
                   "large IFT selects AcoIndirectCall");
            EXPECT((plan.aco_driver_attributes & gm::native::kNativeRtAcoFnAttribAbiMask) ==
                       gm::native::kNativeRtAcoCallAbiAhitIsec,
                   "IFT uses ACO_NIR_CALL_ABI_AHIT_ISEC");
            EXPECT((plan.aco_driver_attributes & gm::native::kNativeRtAcoFnAttribDivergentCall) != 0u,
                   "divergent call attribute set");
            EXPECT(plan.inline_target_vas.empty(), "indirect plan does not emit inline targets");
            EXPECT(plan.combined_scratch_bytes_per_wave > 0u && plan.combined_tmpring_size != 0u,
                   "ACO indirect call reserves combined scratch frame");

            /* Tampering a packed code_va to an unwhitelisted VA must fail verification! */
            std::vector<uint8_t> tampered = plan.packed_bytes;
            const uint64_t rogue_va = 0x0000000599999900ull;
            std::memcpy(tampered.data(), &rogue_va, sizeof(rogue_va));
            EXPECT(gm::native::native_rt_ift_verify_packed_table(
                       wl, req.table_kind, 64u, tampered.data(), tampered.size(),
                       req.slot_count) == gm::native::NativeRtIftStatus::UnwhitelistedFunctionVa,
                   "tampered unwhitelisted function VA rejected fail-closed");
        }

        /* 5c. Large VFT (6 VisibleCallable functions) -> ACO_NIR_CALL_ABI_RT_RECURSIVE */
        {
            gm::native::NativeRtFnTablePlanRequest req{};
            req.table_kind = gm::native::NativeRtFnTableKind::VisibleFunctionTable;
            req.capability_flags = gm::native::NATIVE_RT_IFT_CAP_VISIBLE_CALL;
            req.slot_count = 6u;
            req.caller_wave_size = 64u;
            req.inline_threshold = 4u;
            req.table_gpu_va = 0x0000000700020000ull;
            req.table_capacity_bytes = 6u * gm::native::kNativeRtFnTableEntryBytes;
            for (uint32_t i = 0u; i < 6u; ++i) {
                gm::native::NativeRtFnTableSlotBinding b{};
                b.slot_index = i;
                b.code_va = 0x0000000600000000ull + static_cast<uint64_t>(i) * 512ull;
                req.bindings.push_back(b);
            }
            gm::native::NativeRtFnTablePlan plan{};
            EXPECT(gm::native::native_rt_ift_plan_table(prof, wl, req, plan) ==
                       gm::native::NativeRtIftStatus::Ok,
                   "large VFT plan succeeds");
            EXPECT(plan.strategy == gm::native::NativeRtFnDispatchStrategy::AcoIndirectCall,
                   "large VFT selects AcoIndirectCall");
            EXPECT((plan.aco_driver_attributes & gm::native::kNativeRtAcoFnAttribAbiMask) ==
                       gm::native::kNativeRtAcoCallAbiRtRecursive,
                   "VFT uses ACO_NIR_CALL_ABI_RT_RECURSIVE");
        }

        /* 5d. Fail-closed OOB, misalignment, unwhitelisted, and IFT/VFT type mismatches */
        {
            gm::native::NativeRtFnTablePlanRequest bad{};
            bad.table_kind = gm::native::NativeRtFnTableKind::VisibleFunctionTable;
            bad.capability_flags = gm::native::NATIVE_RT_IFT_CAP_VISIBLE_CALL;
            bad.slot_count = 4u;
            bad.caller_wave_size = 64u;
            bad.table_gpu_va = 0x0000000700030000ull;
            bad.table_capacity_bytes = 4u * gm::native::kNativeRtFnTableEntryBytes;

            /* Binding an IFT TriangleIntersection function into a VFT -> FunctionKindMismatch */
            bad.bindings = {{0u, 0x0000000500000000ull, gm::native::NativeRtFnKind::None, 0ull, 0u, false}};
            gm::native::NativeRtFnTablePlan plan{};
            EXPECT(gm::native::native_rt_ift_plan_table(prof, wl, bad, plan) ==
                       gm::native::NativeRtIftStatus::FunctionKindMismatch,
                   "reject IFT function in VFT");

            /* OOB slot index -> SlotOutOfBounds */
            bad.bindings = {{4u, 0x0000000600000000ull, gm::native::NativeRtFnKind::None, 0ull, 0u, false}};
            EXPECT(gm::native::native_rt_ift_plan_table(prof, wl, bad, plan) ==
                       gm::native::NativeRtIftStatus::SlotOutOfBounds,
                   "reject OOB slot index");

            /* Misaligned code VA -> MisalignedCodeVa */
            bad.bindings = {{0u, 0x0000000600000080ull, gm::native::NativeRtFnKind::None, 0ull, 0u, false}};
            EXPECT(gm::native::native_rt_ift_plan_table(prof, wl, bad, plan) ==
                       gm::native::NativeRtIftStatus::MisalignedCodeVa,
                   "reject non-256B-aligned code VA");

            /* Unwhitelisted 256B-aligned code VA -> UnwhitelistedFunctionVa */
            bad.bindings = {{0u, 0x00000006000F0000ull, gm::native::NativeRtFnKind::None, 0ull, 0u, false}};
            EXPECT(gm::native::native_rt_ift_plan_table(prof, wl, bad, plan) ==
                       gm::native::NativeRtIftStatus::UnwhitelistedFunctionVa,
                   "reject unwhitelisted code VA");

            /* Wave size mismatch -> WaveSizeMismatch */
            bad.caller_wave_size = 32u;
            bad.bindings = {{0u, 0x0000000600000000ull, gm::native::NativeRtFnKind::None, 0ull, 0u, false}};
            EXPECT(gm::native::native_rt_ift_plan_table(prof, wl, bad, plan) ==
                       gm::native::NativeRtIftStatus::WaveSizeMismatch,
                   "reject wave-size mismatch between caller and callee");
        }
    }

    ++g_pass;
}

/* ---- Test 6: Randomized Fail-Closed Adversarial Bounds Suite (3,000 iterations) ---- */
void test_randomized_fail_closed_bounds() {
    SplitMix64 rng(0xC0FFEE4B90607590ull);
    const gm_native_gpu_profile_t prof = profile_from_emu_sku(RDNA4_SKU_NAVI48_16G_FULL_BAR);

    gm::native::NativeRtFnWhitelist wl;
    for (uint32_t i = 0u; i < 8u; ++i) {
        gm::native::NativeRtCompiledFunction fn{};
        fn.code_va = 0x0000000800000000ull + static_cast<uint64_t>(i) * 256ull;
        fn.code_size_bytes = 256u;
        fn.wave_size = 64u;
        fn.elf_e_flags = GM_NATIVE_EF_AMDGPU_MACH_GFX1201;
        fn.scratch_bytes_per_lane = 32u;
        fn.kind = (i < 4u) ? gm::native::NativeRtFnKind::TriangleIntersection
                           : gm::native::NativeRtFnKind::VisibleCallable;
        EXPECT(wl.register_function(prof, fn) == gm::native::NativeRtIftStatus::Ok,
               "fuzz whitelist init");
    }

    uint32_t bvh_ok = 0u;
    uint32_t bvh_rejected = 0u;
    uint32_t stack_ok = 0u;
    uint32_t stack_rejected = 0u;
    uint32_t ift_ok = 0u;
    uint32_t ift_rejected = 0u;

    for (uint32_t iter = 0u; iter < 3000u; ++iter) {
        /* 6a. Fuzz BVH8 memory planner (alignment, overlap, counts, curves, motion) */
        {
            gm::native::NativeRtBvh8BuildRequest req{};
            req.level = static_cast<gm::native::NativeRtAsLevel>(rng.range(0u, 2u));
            req.mode = static_cast<gm::native::NativeRtBuildMode>(rng.range(0u, 2u));
            req.usage_flags = (rng.next_u32() & 0x7Fu) |
                              ((rng.next_u32() % 17u == 0u) ? (1u << 20u) : 0u);
            req.require_va_validation = true;

            const bool bad_align = (rng.next_u32() % 5u) == 0u;
            const bool overlap = (rng.next_u32() % 7u) == 0u;
            req.dst_as_va = 0x0000000100000000ull + (bad_align ? 128ull : 0ull);
            req.src_as_va = (req.mode == gm::native::NativeRtBuildMode::Refit && !overlap)
                                ? 0x0000000180000000ull
                                : 0x0000000100000000ull;
            req.dst_as_capacity = (rng.next_u32() % 6u == 0u) ? 256ull : (128ull * 1024ull * 1024ull);
            req.scratch_va = overlap ? req.dst_as_va : 0x0000000200000000ull;
            req.scratch_capacity = 128ull * 1024ull * 1024ull;
            req.sidecar_va = 0x0000000300000000ull;
            req.sidecar_capacity = 64ull * 1024ull * 1024ull;

            if (req.level == gm::native::NativeRtAsLevel::Blas) {
                gm::native::NativeRtGeometryDesc g{};
                g.kind = static_cast<gm::native::NativeRtGeometryKind>(rng.range(0u, 6u));
                g.primitive_count = (rng.next_u32() % 9u == 0u) ? 0u : rng.range(1u, 2048u);
                g.vertex_stride = (g.kind == gm::native::NativeRtGeometryKind::Aabbs) ? 24u : 12u;
                g.data_va = 0x0000000400000000ull;
                g.aux_va = 0x0000000410000000ull;
                g.curve.basis = static_cast<gm::native::NativeRtCurveBasis>(rng.range(0u, 3u));
                g.curve.segment_control_point_count = rng.range(1u, 5u);
                g.curve.sub_splits = rng.range(0u, 10u);
                g.curve.control_point_count = rng.range(0u, 4096u);
                g.motion.keyframe_count = rng.range(0u, 16u);
                g.motion.start_time = (rng.next_u32() % 11u == 0u) ? 2.0f : 0.0f;
                g.motion.end_time = 1.0f;
                req.geometries.push_back(g);
            } else {
                req.instances.instance_count =
                    (rng.next_u32() % 9u == 0u) ? 0u : rng.range(1u, 1024u);
                req.instances.format =
                    static_cast<gm::native::NativeRtInstanceDescFormat>(rng.range(0u, 4u));
                req.instances.stride_bytes = rng.range(32u, 96u) & ~3u;
                req.instances.instances_va = 0x0000000400000000ull;
                req.instances.blas_table_va = 0x0000000410000000ull;
                req.instances.blas_table_count = rng.range(0u, 32u);
                req.instances.motion_transform_count = rng.range(0u, 256u);
                req.instances.motion_transforms_va = 0x0000000420000000ull;
            }

            gm::native::NativeRtBvh8MemoryPlan plan{};
            const auto st = gm::native::native_rt_bvh8_plan_memory(req, plan);
            if (st == gm::native::NativeRtBvh8Status::Ok) {
                EXPECT((plan.result_bytes % 256u) == 0u, "fuzz result_bytes 256B aligned");
                EXPECT((plan.bvh_offset % 128u) == 0u, "fuzz bvh_offset 128B aligned");
                EXPECT(plan.compacted_min_bytes <= plan.result_bytes, "fuzz compacted <= result");
                EXPECT(!bad_align && !overlap, "fuzz never accepts misaligned/overlapping VAs");
                ++bvh_ok;
            } else {
                ++bvh_rejected;
            }
        }

        /* 6b. Fuzz traversal stack selector */
        {
            gm::native::NativeRtTraversalStackRequest sreq{};
            sreq.is_compute_stage = (rng.next_u32() & 1u) != 0u;
            sreq.ray_query_is_array = (rng.next_u32() % 5u) == 0u;
            sreq.allow_multi_level = (rng.next_u32() & 1u) != 0u;
            sreq.max_instance_depth = rng.range(0u, 5u);
            sreq.active_ray_queries = rng.range(0u, 8u);
            sreq.workgroup_size[0] = (rng.next_u32() % 8u == 0u) ? 2048u : (rng.range(1u, 16u) * 32u);
            sreq.wave_size = (rng.next_u32() & 1u) ? 64u : 32u;
            sreq.existing_lds_bytes = rng.range(0u, 70000u);

            gm::native::NativeRtTraversalStackPlan splan{};
            const auto st = gm::native::native_rt_bvh8_select_traversal_stack(prof, sreq, splan);
            if (st == gm::native::NativeRtBvh8Status::Ok) {
                EXPECT(splan.total_lds_bytes <= GM_NATIVE_GFX12_MAX_LDS_BYTES,
                       "fuzz LDS never exceeds 64 KiB");
                if (splan.mlas_enabled) {
                    EXPECT(!splan.use_bvh_stack_rtn_amd,
                           "fuzz MLAS never enables HW single-level stack");
                }
                ++stack_ok;
            } else {
                ++stack_rejected;
            }
        }

        /* 6c. Fuzz IFT/VFT planner */
        {
            gm::native::NativeRtFnTablePlanRequest ireq{};
            ireq.table_kind = (rng.next_u32() & 1u)
                                  ? gm::native::NativeRtFnTableKind::IntersectionFunctionTable
                                  : gm::native::NativeRtFnTableKind::VisibleFunctionTable;
            ireq.capability_flags =
                (ireq.table_kind == gm::native::NativeRtFnTableKind::IntersectionFunctionTable)
                    ? gm::native::NATIVE_RT_IFT_CAP_TRIANGLE
                    : gm::native::NATIVE_RT_IFT_CAP_VISIBLE_CALL;
            ireq.slot_count = rng.range(0u, 16u);
            ireq.caller_wave_size = 64u;
            ireq.inline_threshold = rng.range(0u, 10u);
            ireq.table_gpu_va =
                0x0000000900000000ull + ((rng.next_u32() % 7u == 0u) ? 32ull : 0ull);
            ireq.table_capacity_bytes =
                static_cast<uint64_t>(ireq.slot_count) * gm::native::kNativeRtFnTableEntryBytes;

            const uint32_t nb = rng.range(1u, 6u);
            for (uint32_t bi = 0u; bi < nb; ++bi) {
                gm::native::NativeRtFnTableSlotBinding b{};
                b.slot_index = rng.range(0u, 20u);
                const uint32_t pick = rng.range(0u, 10u);
                if (pick < 8u) {
                    b.code_va = 0x0000000800000000ull + static_cast<uint64_t>(pick) * 256ull;
                } else if (pick == 8u) {
                    b.code_va = 0x0000000800000040ull; /* misaligned */
                } else if (pick == 9u) {
                    b.code_va = 0x00000008000F0000ull; /* unwhitelisted */
                } else {
                    b.code_va = 0ull; /* explicit null */
                }
                ireq.bindings.push_back(b);
            }

            gm::native::NativeRtFnTablePlan iplan{};
            const auto st = gm::native::native_rt_ift_plan_table(prof, wl, ireq, iplan);
            if (st == gm::native::NativeRtIftStatus::Ok) {
                EXPECT(gm::native::native_rt_ift_verify_packed_table(
                           wl, ireq.table_kind, 64u, iplan.packed_bytes.data(),
                           iplan.packed_bytes.size(), ireq.slot_count) ==
                           gm::native::NativeRtIftStatus::Ok,
                       "every accepted fuzz table passes strict whitelist verification");
                ++ift_ok;
            } else {
                ++ift_rejected;
            }
        }
    }

    EXPECT(bvh_ok > 0u && bvh_rejected > 0u, "fuzz exercised both valid and fail-closed BVH8 paths");
    EXPECT(stack_ok > 0u && stack_rejected > 0u, "fuzz exercised both valid and fail-closed stack paths");
    EXPECT(ift_ok > 0u && ift_rejected > 0u, "fuzz exercised both valid and fail-closed IFT/VFT paths");
    ++g_pass;
}

} // namespace

int main() {
    test_bvh8_blas_sizing_and_pm4();
    test_bvh8_tlas_mdlas_and_transpose();
    test_traversal_stack_selection_all_skus();
    test_gmnirb1_wave64_enforcement();
    test_ift_vft_planner_and_security();
    test_randomized_fail_closed_bounds();

    std::printf("test_native_m4b_rt: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
