/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_rt_accel.cpp - Offline ASan+UBSan tests for Phase 3 RT01
 * pure-native helpers (kill-switch/WindowServer policy, bundle resolution,
 * scratch alignment, build/refit/copy/compacted-size negative guards, motion
 * gating, instance transpose, and Mesa GFX12 BVH8 push-args ABI offsets).
 */
#include "native/gm_native_compute_pure.h"
#include "native/gm_native_gfx_pure.h"
#include "native/gm_native_rt_accel_pure.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                  \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
            g_fail++;                                                     \
            return;                                                       \
        }                                                                 \
    } while (0)

using namespace gm::native::rt;

static void test_policy_and_bundle_path(void) {
    CHECK(native_rt_enabled(nullptr), "default NULL env must be enabled");
    CHECK(native_rt_enabled(""), "empty env must be enabled");
    CHECK(native_rt_enabled("1"), "env=1 must be enabled");
    CHECK(!native_rt_enabled("0"), "GARNET_NATIVE_RT=0 must disable RT");

    CHECK(!native_rt_ready(true, nullptr, true), "WindowServer must force rt_ready=false");
    CHECK(!native_rt_ready(false, "0", true), "env=0 must force rt_ready=false");
    CHECK(!native_rt_ready(false, nullptr, false), "unloaded bundle must force rt_ready=false");
    CHECK(native_rt_ready(false, nullptr, true), "loaded bundle + non-WS + default env must be ready");

    CHECK(resolve_bvh8_bundle_path("/custom/bvh8.gmnirb1", "/bundle/Resources") ==
              "/custom/bvh8.gmnirb1",
          "GARNET_BVH8_BUNDLE_PATH must take priority");
    CHECK(resolve_bvh8_bundle_path("", "/bundle/Resources") ==
              "/bundle/Resources/bvh8_gfx12.gmnirb1",
          "fallback to bundle Resources/bvh8_gfx12.gmnirb1");
    CHECK(resolve_bvh8_bundle_path(nullptr, "").empty(),
          "empty env and resources dir must return empty path");
    g_pass++;
}

static void test_ir_header_and_abi_offsets(void) {
    Bvh8VkIrHeader hdr;
    init_vk_ir_header(hdr);
    CHECK(hdr.min_bounds[0] == to_emulated_float(std::numeric_limits<float>::infinity()),
          "min_bounds init must be emulated +inf");
    CHECK(hdr.max_bounds[0] == to_emulated_float(-std::numeric_limits<float>::infinity()),
          "max_bounds init must be emulated -inf");
    CHECK(hdr.dispatch_size_y == 1u && hdr.dispatch_size_z == 1u,
          "dispatch_size_y/z must be 1");
    CHECK(hdr.dst_node_offset == gm::native::kNativeRtBvh8NodeBytes,
          "dst_node_offset must start after 128B root box node");
    CHECK(hdr.driver_internal[1] == 1u && hdr.driver_internal[2] == 1u &&
              hdr.driver_internal[4] == 1u && hdr.driver_internal[5] == 1u,
          "driver_internal Y/Z invocation dims must be 1");

    /* Exact field offsets locked to radv_acceleration_structure.c & test_native_m4b_rt_live.cpp. */
    CHECK(offsetof(Bvh8LeafArgs, geom_data) == 24u, "leaf_args.geom_data offset");
    CHECK(offsetof(Bvh8MortonSortArgs, leaf_count) == 40u, "morton_sort_args.leaf_count offset");
    CHECK(offsetof(Bvh8LbvhMainArgs, internal_node_base) == 32u, "lbvh_main_args base offset");
    CHECK(offsetof(Bvh8HplocArgs, internal_node_base) == 32u, "hploc_args base offset");
    CHECK(offsetof(Bvh8PlocArgs, internal_node_offset) == 40u, "ploc_args offset");
    CHECK(offsetof(Bvh8EncodeGfx12Args, output_bvh_offset) == 24u, "encode_gfx12_args offset");
    CHECK(offsetof(Bvh8EncodeTrianglesGfx12Args, batches_size) == 32u, "encode_tri batches_size");
    CHECK(offsetof(Bvh8HeaderInitData, leaf_node_offsets_offset) == 40u, "header_init offset");
    CHECK(offsetof(Bvh8UpdateGfx12Args, geom_data0) == 48u, "update_gfx12_args.geom_data0 offset");
    CHECK(offsetof(Bvh8CopyArgs, mode) == 16u, "copy_args.mode offset");
    g_pass++;
}

static void test_scratch_alignment_and_negative_guards(void) {
    uint64_t alignedOff = 0ull;
    std::string err;

    /* Unaligned 16B scratch offset (test-metal3-rt-accel.m:186) rounds up to 256B. */
    CHECK(align_scratch_window(2048u, 16u, 1024u, alignedOff, err),
          "16B offset in 2048B scratch for 1024B need must succeed");
    CHECK(alignedOff == 256u, "16B offset must align up to 256B");
    CHECK(!align_scratch_window(1200u, 16u, 1024u, alignedOff, err),
          "insufficient remaining bytes after 256B align must fail");

    /* Build checks: undersized AS & undersized scratch. */
    CHECK(validate_as_build(4096u, 2048u, 2048u, 16u, 1024u, alignedOff, err),
          "valid build must pass");
    CHECK(!validate_as_build(16u, 2048u, 2048u, 0u, 1024u, alignedOff, err),
          "undersized AS must fail");
    CHECK(!validate_as_build(4096u, 2048u, 16u, 0u, 1024u, alignedOff, err),
          "undersized scratch must fail");
    CHECK(!validate_as_build(0u, 2048u, 2048u, 0u, 1024u, alignedOff, err),
          "size 0 AS must fail");

    /* Refit checks: unbuilt, non-refittable, compacted. */
    CHECK(validate_as_refit(true, true, false, true, 4096u, 2048u, 2048u, 0u, 1024u, alignedOff, err),
          "valid in-place refit must pass");
    CHECK(!validate_as_refit(false, true, false, true, 4096u, 2048u, 2048u, 0u, 1024u, alignedOff, err),
          "refit unbuilt AS must fail");
    CHECK(!validate_as_refit(true, false, false, true, 4096u, 2048u, 2048u, 0u, 1024u, alignedOff, err),
          "refit non-refittable AS must fail");
    CHECK(!validate_as_refit(true, true, true, true, 4096u, 2048u, 2048u, 0u, 1024u, alignedOff, err),
          "refit compacted AS must fail");

    /* Copy checks: self-copy, unbuilt, undersized dst. */
    CHECK(validate_as_copy(false, true, 1024u, 2048u, err), "valid copy must pass");
    CHECK(!validate_as_copy(true, true, 1024u, 2048u, err), "self-copy must fail");
    CHECK(!validate_as_copy(false, false, 1024u, 2048u, err), "copy unbuilt AS must fail");
    CHECK(!validate_as_copy(false, true, 2048u, 1024u, err), "copy to undersized dst must fail");

    /* writeCompactedSize: unbuilt, UInt32 (4B), UInt64 (8B) bounds. */
    CHECK(validate_write_compacted_size(true, 16u, 4u, false, err), "UInt32 offset 4 in 16B");
    CHECK(validate_write_compacted_size(true, 24u, 8u, true, err), "UInt64 offset 8 in 24B");
    CHECK(!validate_write_compacted_size(false, 16u, 0u, false, err), "unbuilt writeCompactedSize must fail");
    CHECK(!validate_write_compacted_size(true, 16u, 14u, false, err), "OOB UInt32 write must fail");
    CHECK(!validate_write_compacted_size(true, 16u, 12u, true, err), "OOB UInt64 write must fail");

    /* Motion keyframe gating. */
    CHECK(validate_motion_keyframes(0u), "0 keyframes (static) allowed");
    CHECK(validate_motion_keyframes(1u), "1 keyframe (static) allowed");
    CHECK(!validate_motion_keyframes(2u), "motionKeyframeCount > 1 must fail closed");

    /* Encode-pass selection matching Mesa GFX12 specialization flags. */
    CHECK(select_bvh8_encode_pass(true, false, false) == gm::native::NativeRtBvh8Pass::EncodeOffsets,
          "TLAS must use EncodeOffsets");
    CHECK(select_bvh8_encode_pass(true, false, true) == gm::native::NativeRtBvh8Pass::EncodeOffsets,
          "refittable TLAS must use EncodeOffsets");
    CHECK(select_bvh8_encode_pass(false, true, false) == gm::native::NativeRtBvh8Pass::EncodeGeneric,
          "AABB BLAS must use EncodeGeneric");
    CHECK(select_bvh8_encode_pass(false, false, true) == gm::native::NativeRtBvh8Pass::EncodePair,
          "refittable triangle BLAS must use EncodePair");
    CHECK(select_bvh8_encode_pass(false, false, false) == gm::native::NativeRtBvh8Pass::Encode,
          "static triangle BLAS must use Encode + batch compact");
    CHECK(bvh8_encode_uses_batch_compact(gm::native::NativeRtBvh8Pass::Encode),
          "static triangle Encode uses batch compact");
    CHECK(!bvh8_encode_uses_batch_compact(gm::native::NativeRtBvh8Pass::EncodeOffsets),
          "EncodeOffsets must not run triangle batch compact");
    CHECK(!bvh8_encode_uses_batch_compact(gm::native::NativeRtBvh8Pass::EncodeGeneric),
          "EncodeGeneric must not run triangle batch compact");
    CHECK(!bvh8_encode_uses_batch_compact(gm::native::NativeRtBvh8Pass::EncodePair),
          "EncodePair must not run triangle batch compact");

    /* Out-of-place BLAS refit seeds dstAS before in-place update_gfx12. */
    CHECK(refit_needs_src_to_dst_copy(false, false), "out-of-place BLAS refit must copy src->dst");
    CHECK(!refit_needs_src_to_dst_copy(false, true), "in-place BLAS refit skips copy");
    CHECK(!refit_needs_src_to_dst_copy(true, false), "TLAS refit rebuilds directly into dst");

    /* TLAS refit rebuilds via EncodeOffsets, so scratch size matches max(update, build). */
    CHECK(effective_refit_scratch_bytes(true, 1024ull, 8192ull) == 8192ull,
          "TLAS refit scratch must cover build scratch when build > update");
    CHECK(effective_refit_scratch_bytes(true, 12288ull, 8192ull) == 12288ull,
          "TLAS refit scratch must preserve update scratch when update > build");
    CHECK(effective_refit_scratch_bytes(false, 1024ull, 8192ull) == 1024ull,
          "BLAS refit scratch stays update_scratch_bytes");

    /* IR header sizing includes retry_batch_indices (4B * leaf_count). */
    const uint64_t hdr1000 = compute_ir_header_buffer_bytes(1000u);
    CHECK(hdr1000 >= 128ull + 1000ull * (68ull + 4ull),
          "bHdr sizing must include 68B tasks + 4B retry indices per leaf");
    CHECK((hdr1000 & 255ull) == 0ull, "bHdr sizing must be 256B aligned");

    /* Verify bvh_offset-relative dst_leaf_node_offset & dst_node_offset/internal_nodes_offset
     * match Mesa radv_acceleration_structure.c for all 4 encode passes. */
    {
        uint32_t leafRel = 0u, intRel = 0u;

        /* Static triangle BLAS (BATCH_COMPRESS_TRIANGLES): leaf=0, internal=128. */
        gm::native::NativeRtBvh8BuildRequest req{};
        req.level = gm::native::NativeRtAsLevel::Blas;
        gm::native::NativeRtGeometryDesc g{};
        g.kind = gm::native::NativeRtGeometryKind::Triangles;
        g.primitive_count = 2u;
        req.geometries.push_back(g);
        gm::native::NativeRtBvh8MemoryPlan plan{};
        CHECK(gm::native::native_rt_bvh8_plan_memory(req, plan) == gm::native::NativeRtBvh8Status::Ok,
              "static tri BLAS plan must succeed");
        CHECK(compute_ir_node_offsets(true, plan.bvh_offset, plan.leaf_nodes_offset,
                                      plan.internal_nodes_offset, leafRel, intRel),
              "static tri node offsets must succeed");
        CHECK(leafRel == 0u && intRel == 128u,
              "static tri BLAS (Encode) must use leaf=0, internal=128");

        /* Refittable triangle BLAS (EncodePair): leaf=128, internal=128 + 2*128 = 384. */
        req.usage_flags = gm::native::NATIVE_RT_USAGE_ALLOW_REFIT;
        CHECK(gm::native::native_rt_bvh8_plan_memory(req, plan) == gm::native::NativeRtBvh8Status::Ok,
              "refittable tri BLAS plan must succeed");
        CHECK(compute_ir_node_offsets(false, plan.bvh_offset, plan.leaf_nodes_offset,
                                      plan.internal_nodes_offset, leafRel, intRel),
              "refittable tri node offsets must succeed");
        CHECK(leafRel == 128u && intRel == 128u + 2u * 128u,
              "refittable tri BLAS (EncodePair) must use leaf=128, internal=128+N*128");

        /* AABB BLAS (EncodeGeneric): leaf=128, internal=128 + 2*128 = 384. */
        req.usage_flags = 0u;
        req.geometries[0].kind = gm::native::NativeRtGeometryKind::Aabbs;
        req.geometries[0].vertex_stride = 24u;
        CHECK(gm::native::native_rt_bvh8_plan_memory(req, plan) == gm::native::NativeRtBvh8Status::Ok,
              "AABB BLAS plan must succeed");
        CHECK(compute_ir_node_offsets(false, plan.bvh_offset, plan.leaf_nodes_offset,
                                      plan.internal_nodes_offset, leafRel, intRel),
              "AABB node offsets must succeed");
        CHECK(leafRel == 128u && intRel == 128u + 2u * 128u,
              "AABB BLAS (EncodeGeneric) must use leaf=128, internal=128+N*128");

        /* TLAS (EncodeOffsets, 65 instances): leaf=128, internal=128 + 65*256. */
        gm::native::NativeRtBvh8BuildRequest treq{};
        treq.level = gm::native::NativeRtAsLevel::Tlas;
        treq.instances.instance_count = 65u;
        CHECK(gm::native::native_rt_bvh8_plan_memory(treq, plan) == gm::native::NativeRtBvh8Status::Ok,
              "TLAS plan must succeed");
        CHECK(compute_ir_node_offsets(false, plan.bvh_offset, plan.leaf_nodes_offset,
                                      plan.internal_nodes_offset, leafRel, intRel),
              "TLAS node offsets must succeed");
        CHECK(leafRel == 128u && intRel == 128u + 65u * 256u,
              "TLAS (EncodeOffsets) must use leaf=128, internal=128+N*256");
        CHECK(gm::native::kNativeRtBvh8IrInstanceNodeBytes == 96u &&
                  (plan.scratch_ir_internal_offset - plan.scratch_ir_offset) == 65ull * 96ull,
              "TLAS scratch_ir_internal_offset must match leaf_count * 96B (vk_ir_instance_node)");

        /* Invalid/underflowing offsets fail closed. */
        CHECK(!compute_ir_node_offsets(false, 256ull, 128ull, 512ull, leafRel, intRel),
              "leaf_nodes_offset < bvh_offset must fail closed");
        CHECK(!compute_ir_node_offsets(false, 256ull, 384ull, 128ull, leafRel, intRel),
              "internal_nodes_offset < bvh_offset must fail closed");
        CHECK(!compute_ir_node_offsets(false, 0ull, 128ull, 0x100000000ull, leafRel, intRel),
              "internal offset > UINT32_MAX must fail closed");
    }
    g_pass++;
}

static void test_instance_transpose_user_id(void) {
    /* Metal packed_float4x3 (column-major) UserID descriptor (68B). */
    struct MtlUserIdInst {
        float    cols[4][3];
        uint32_t options;
        uint32_t mask;
        uint32_t ift_offset;
        uint32_t blas_index;
        uint32_t user_id;
    };
    static_assert(sizeof(MtlUserIdInst) == 68u, "UserID descriptor size");

    MtlUserIdInst src[2] = {};
    /* col0=(2,0,0), col1=(0,3,0), col2=(0,0,4), col3=(5,6,7) */
    src[0].cols[0][0] = 2.0f; src[0].cols[1][1] = 3.0f; src[0].cols[2][2] = 4.0f;
    src[0].cols[3][0] = 5.0f; src[0].cols[3][1] = 6.0f; src[0].cols[3][2] = 7.0f;
    src[0].options = 4u; /* MTLAccelerationStructureInstanceOptionOpaque */
    src[0].mask = 0xAAu;
    src[0].ift_offset = 1u;
    src[0].blas_index = 0u;
    src[0].user_id = 101u;

    src[1].cols[0][0] = 1.0f; src[1].cols[1][1] = 1.0f; src[1].cols[2][2] = 1.0f;
    src[1].cols[3][0] = -2.0f; src[1].cols[3][1] = 0.5f; src[1].cols[3][2] = 4.0f;
    src[1].options = 1u | 8u; /* DisableTriangleCulling | NonOpaque */
    src[1].mask = 0x0Fu;
    src[1].ift_offset = 2u;
    src[1].blas_index = 1u;
    src[1].user_id = 202u;

    std::vector<uint64_t> blasVAs = {0x100000ull, 0x200000ull};
    std::vector<Bvh8VkInstance> dst;
    std::string err;
    CHECK(pack_metal_instances_to_vk(
              reinterpret_cast<const uint8_t *>(src), sizeof(src),
              2u, 68u, true, blasVAs, dst, err),
          "pack UserID instances must succeed");
    CHECK(dst.size() == 2u, "expected 2 packed instances");
    CHECK(dst[0].transform[0][0] == 2.0f && dst[0].transform[0][3] == 5.0f &&
              dst[0].transform[1][1] == 3.0f && dst[0].transform[1][3] == 6.0f &&
              dst[0].transform[2][2] == 4.0f && dst[0].transform[2][3] == 7.0f,
          "transposed 3x4 row-major matrix mismatch");
    CHECK((dst[0].custom_instance_and_mask & 0xFFFFFFu) == 101u &&
              (dst[0].custom_instance_and_mask >> 24u) == 0xAAu,
          "userID / mask packing mismatch");
    CHECK((dst[0].sbt_offset_and_flags & 0xFFFFFFu) == 1u &&
              ((dst[0].sbt_offset_and_flags >> 24u) & kVkInstForceOpaque) != 0u,
          "sbt / opaque flag mismatch");
    CHECK(dst[0].accel_struct_ref == 0x100000ull && dst[1].accel_struct_ref == 0x200000ull,
          "BLAS VA lookup mismatch");
    CHECK(((dst[1].sbt_offset_and_flags >> 24u) & (kVkInstCullDisable | kVkInstForceNonOpaque)) ==
              (kVkInstCullDisable | kVkInstForceNonOpaque),
          "instance cull/non-opaque flag mapping mismatch");

    /* Out-of-range blas_index must fail closed. */
    src[1].blas_index = 99u;
    CHECK(!pack_metal_instances_to_vk(
              reinterpret_cast<const uint8_t *>(src), sizeof(src),
              2u, 68u, true, blasVAs, dst, err),
          "out-of-range blas_index must fail closed");
    g_pass++;
}

static void test_bind_accel_slot_and_scratch_bounds(void) {
    uint64_t outVa = 0xDEADBEEFull;
    uint64_t outLen = 0xCAFEBABEull;

    /* nil / zero VA clears binding. */
    CHECK(native_rt_bind_accel_slot(0ull, 0ull, 2u, 32u, outVa, outLen),
          "nil AS binding must succeed and clear slot");
    CHECK(outVa == 0ull && outLen == 0ull, "nil AS binding must zero out_va/out_len");

    /* Valid 256B-aligned canonical 48-bit VA + non-zero size. */
    CHECK(native_rt_bind_accel_slot(0x100000ull, 4096ull, 2u, 32u, outVa, outLen),
          "valid AS binding must succeed");
    CHECK(outVa == 0x100000ull && outLen == 4096ull,
          "valid AS binding must propagate VA and size");

    /* Fail-closed negative cases. */
    CHECK(!native_rt_bind_accel_slot(0x100000ull, 4096ull, 32u, 32u, outVa, outLen),
          "slot == max_slots must fail closed");
    CHECK(!native_rt_bind_accel_slot(0x100000ull, 4096ull, 99u, 32u, outVa, outLen),
          "slot > max_slots must fail closed");
    CHECK(!native_rt_bind_accel_slot(0x100080ull, 4096ull, 2u, 32u, outVa, outLen),
          "non-256B-aligned AS VA must fail closed");
    CHECK(!native_rt_bind_accel_slot(0x100001ull, 4096ull, 2u, 32u, outVa, outLen),
          "unaligned AS VA must fail closed");
    CHECK(!native_rt_bind_accel_slot(0x0001000000000000ull, 4096ull, 2u, 32u, outVa, outLen),
          "non-canonical 48-bit AS VA must fail closed");
    CHECK(!native_rt_bind_accel_slot(0x100000ull, 0ull, 2u, 32u, outVa, outLen),
          "non-zero AS VA with zero size must fail closed");
    CHECK(!native_rt_bind_accel_slot(0ull, 4096ull, 2u, 32u, outVa, outLen),
          "zero AS VA with non-zero size must fail closed");

    /* Compute runner scratch sizing bounds for GFX12 wave spill / RT stack. */
    gm_native_gpu_profile_t prof = {};
    prof.is_gfx12 = true;
    prof.max_se = 2u;
    prof.max_scratch_waves = 256u;
    prof.scratch_wavesize_granularity_shift = 8u; /* 256B */

    const uint32_t aligned1 = gm_native_align_scratch_bytes_per_wave(&prof, 1u);
    const uint32_t aligned512 = gm_native_align_scratch_bytes_per_wave(&prof, 512u);
    CHECK(aligned1 == 256u, "1B scratch aligns to 256B odd multiple");
    CHECK(aligned512 == 768u, "512B scratch aligns to 768B odd multiple");

    uint32_t tmpring = 0u;
    uint64_t totalBytes = 0ull;
    CHECK(gm_native_derive_scratch_tmpring_size(
              &prof, prof.max_scratch_waves, aligned512, &tmpring, &totalBytes),
          "valid GFX12 scratch derivation must succeed");
    CHECK(totalBytes == 256ull * 768ull && tmpring != 0u,
          "scratch total bytes must equal max_scratch_waves * aligned_bpw");

    /* Exceeding 18-bit wavesize field (0x3FFFF * 256 = 64 MiB - 256B) fails closed. */
    CHECK(!gm_native_derive_scratch_tmpring_size(
              &prof, prof.max_scratch_waves, 0x40000u * 256u, &tmpring, &totalBytes),
          "oversized scratch_bytes_per_wave must fail closed");

    /* Reported scratch size includes 256B alignment slack for unaligned caller offsets. */
    constexpr uint64_t kReq = 4096ull;
    CHECK(reported_scratch_size_with_align_slack(0ull) == 0ull,
          "zero required scratch stays zero");
    const uint64_t reported = reported_scratch_size_with_align_slack(kReq);
    CHECK(reported == kReq + 255ull, "reported scratch must add kNativeRtScratchAlignBytes - 1 slack");
    uint64_t alignedOff = 0ull;
    std::string aerr;
    CHECK(align_scratch_window(reported + 64ull, 16ull, kReq, alignedOff, aerr) &&
              alignedOff == 256ull,
          "reported + 64 with offset=16 must pass 256B alignment");
    CHECK(align_scratch_window(reported + 1ull, 1ull, kReq, alignedOff, aerr) &&
              alignedOff == 256ull,
          "reported + offset worst-case offset=1 must pass 256B alignment");
    CHECK(!align_scratch_window(16ull, 0ull, kReq, alignedOff, aerr),
          "undersized 16B scratch buffer must still fail closed");
    CHECK(reported_scratch_size_with_align_slack(std::numeric_limits<uint64_t>::max()) == 0ull,
          "reported scratch overflow must fail closed to 0");
    g_pass++;
}

static void test_argbuf_as_and_render_gfx_scratch(void) {
    /* Slice A: MTLArgumentEncoder 64-bit BDA AS encoding. */
    uint8_t buf[64];
    std::memset(buf, 0xAA, sizeof(buf));
    constexpr size_t kBaseOff = 16u;
    constexpr size_t kEncLen = 32u;

    /* Valid 256B-aligned canonical 48-bit VA writes 8B LE BDA at offset + idx*8. */
    CHECK(native_rt_encode_argbuf_as(buf, kBaseOff, kEncLen, 8u, 0u, 2u, 0x12345600ull, 4096ull),
          "valid argbuf AS[0] encode must succeed");
    uint64_t got = 0ull;
    std::memcpy(&got, buf + kBaseOff + 8u, sizeof(got));
    CHECK(got == 0x12345600ull, "argbuf AS[0] must write exact 64-bit BDA");

    CHECK(native_rt_encode_argbuf_as(buf, kBaseOff, kEncLen, 8u, 1u, 2u, 0x20000000ull, 8192ull),
          "valid argbuf AS[1] encode must succeed");
    std::memcpy(&got, buf + kBaseOff + 16u, sizeof(got));
    CHECK(got == 0x20000000ull, "argbuf AS[1] must write at byte_offset + 8");

    /* nil clears the slot to 0. */
    CHECK(native_rt_encode_argbuf_as(buf, kBaseOff, kEncLen, 8u, 0u, 2u, 0ull, 0ull),
          "nil argbuf AS encode must succeed");
    std::memcpy(&got, buf + kBaseOff + 8u, sizeof(got));
    CHECK(got == 0ull, "nil argbuf AS must clear slot to 0");

    /* Negative fail-closed cases. */
    CHECK(!native_rt_encode_argbuf_as(nullptr, 0u, kEncLen, 0u, 0u, 1u, 0x100000ull, 4096ull),
          "null argbuf base must fail closed");
    CHECK(!native_rt_encode_argbuf_as(buf, kBaseOff, kEncLen, 8u, 2u, 2u, 0x100000ull, 4096ull),
          "array index == array len must fail closed");
    CHECK(!native_rt_encode_argbuf_as(buf, kBaseOff, kEncLen, 28u, 0u, 1u, 0x100000ull, 4096ull),
          "field extending past encodedLength must fail closed");
    CHECK(!native_rt_encode_argbuf_as(buf, kBaseOff, kEncLen, 0u, 0u, 1u, 0x100080ull, 4096ull),
          "non-256B-aligned AS VA must fail closed");
    CHECK(!native_rt_encode_argbuf_as(buf, kBaseOff, kEncLen, 0u, 0u, 1u, 0x0001000000000000ull, 4096ull),
          "non-canonical 48-bit AS VA must fail closed");
    CHECK(!native_rt_encode_argbuf_as(buf, kBaseOff, kEncLen, 0u, 0u, 1u, 0x100000ull, 0ull),
          "non-zero AS VA with zero size must fail closed");
    CHECK(!native_rt_encode_argbuf_as(buf, kBaseOff, kEncLen, 0u, 0u, 1u, 0ull, 4096ull),
          "zero AS VA with non-zero size must fail closed");
    CHECK(!native_rt_encode_argbuf_as(buf, kBaseOff, kEncLen, 0xFFFFFFFCu, 1u, 2u, 0x100000ull, 4096ull),
          "overflowing field offset must fail closed");

    /* Slice B: GFX12 preamble emits SPI_TMPRING_SIZE + SPI_GFX_SCRATCH_BASE_LO/HI when bpw > 0. */
    gm_native_gfx12_preamble_config_t cfg = {};
    cfg.gpu_profile.is_gfx12 = true;
    cfg.gpu_profile.gc_version = GM_NATIVE_GC_12_0_0_NAVI44;
    cfg.gpu_profile.num_se = 2u;
    cfg.gpu_profile.max_se = 2u;
    cfg.gpu_profile.max_sa_per_se = 2u;
    cfg.gpu_profile.max_good_cu_per_sa = 8u;
    cfg.gpu_profile.max_good_cu_per_se = 16u;
    cfg.gpu_profile.num_cu = 32u;
    cfg.gpu_profile.max_scratch_waves = 256u;
    cfg.gpu_profile.scratch_wavesize_granularity_shift = 8u;
    cfg.attr_ring_va = 0x0000000100000000ull;
    cfg.address32_hi = 1u;
    cfg.ring_offsets_va = 0x0000000100100000ull;
    cfg.border_color_va = 0x0000000100200000ull;
    cfg.gfx_scratch_va = 0x0000000100300000ull;
    cfg.gfx_scratch_bpw = gm_native_align_scratch_bytes_per_wave(&cfg.gpu_profile, 512u);
    cfg.max_render_backends = 8u;

    uint32_t expectedTmpring = 0u;
    uint64_t expectedTotal = 0ull;
    CHECK(gm_native_derive_scratch_tmpring_size(
              &cfg.gpu_profile, cfg.gpu_profile.max_scratch_waves,
              cfg.gfx_scratch_bpw, &expectedTmpring, &expectedTotal),
          "GFX12 scratch tmpring derivation must succeed");
    CHECK(expectedTmpring != 0u && expectedTotal == 256ull * 768ull,
          "512B scratch must round up to odd multiple 768B * max_scratch_waves");

    uint32_t ibWords[1024] = {};
    gm_native_gfx_ib_chain_t chain = {};
    gm_native_gfx_ib_chain_init(&chain, 16u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, ibWords, 0x0000000100400000ull, 1024u),
          "add IB chunk must succeed");
    gm_native_gfx12_ge_ring_layout_t rings = {};
    CHECK(gm_native_gfx_emit_preamble(&chain, &cfg, &rings),
          "GFX12 preamble with valid scratch must succeed");

    bool foundTmpring = false;
    const uint32_t expectedHdr = gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_SET_CONTEXT_REG, 3u);
    const uint32_t targetOff = (GM_NATIVE_R_0286E8_SPI_TMPRING_SIZE - GM_NATIVE_GFX12_CONTEXT_REG_BASE) >> 2;
    for (uint32_t i = 0u; i + 4u < chain.chunks[0].len_dw; ++i) {
        const uint32_t hdr = ibWords[i];
        if (hdr == expectedHdr && ibWords[i + 1u] == targetOff) {
            const uint32_t gotTmpring = ibWords[i + 2u];
            const uint32_t gotLo = ibWords[i + 3u];
            const uint32_t gotHi = ibWords[i + 4u];
            CHECK(gotTmpring == expectedTmpring, "SPI_TMPRING_SIZE mismatch");
            CHECK(gotLo == static_cast<uint32_t>((cfg.gfx_scratch_va >> 8) & 0xFFFFFFFFu),
                  "SPI_GFX_SCRATCH_BASE_LO mismatch");
            CHECK(gotHi == static_cast<uint32_t>((cfg.gfx_scratch_va >> 40) & 0xFFu),
                  "SPI_GFX_SCRATCH_BASE_HI mismatch");
            foundTmpring = true;
            break;
        }
    }
    CHECK(foundTmpring, "GFX12 preamble must emit SPI_TMPRING_SIZE + SCRATCH_BASE_LO/HI");

    /* Unaligned / non-canonical GFX scratch VA fails closed. */
    cfg.gfx_scratch_va = 0x0000000100300080ull;
    gm_native_gfx_ib_chain_init(&chain, 16u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, ibWords, 0x0000000100400000ull, 1024u),
          "add IB chunk must succeed");
    CHECK(!gm_native_gfx_emit_preamble(&chain, &cfg, &rings),
          "unaligned gfx_scratch_va must fail closed");
    cfg.gfx_scratch_va = 0x0001000100300000ull;
    CHECK(!gm_native_gfx_emit_preamble(&chain, &cfg, &rings),
          "non-canonical gfx_scratch_va must fail closed");

    /* TLAS MortonSort64 (12B) must pair with Hploc (64-bit keys), never LbvhMain (8B). */
    gm::native::NativeRtBvh8Pass mortonPass = gm::native::NativeRtBvh8Pass::Leaf;
    bool usesHploc = false;
    select_bvh8_sort_and_builder(true, mortonPass, usesHploc);
    CHECK(mortonPass == gm::native::NativeRtBvh8Pass::MortonSort64 && usesHploc,
          "TLAS must pair MortonSort64 with Hploc");
    select_bvh8_sort_and_builder(false, mortonPass, usesHploc);
    CHECK(mortonPass == gm::native::NativeRtBvh8Pass::MortonSort32 && !usesHploc,
          "BLAS must pair MortonSort32 with LbvhMain");
    CHECK(offsetof(Bvh8HplocArgs, header) == 0u &&
              offsetof(Bvh8HplocArgs, bvh) == 8u &&
              offsetof(Bvh8HplocArgs, ids) == 16u &&
              offsetof(Bvh8HplocArgs, ranges) == 24u &&
              offsetof(Bvh8HplocArgs, internal_node_base) == 32u &&
              sizeof(Bvh8HplocArgs) == 40u,
          "Bvh8HplocArgs ABI layout mismatch");
    CHECK(compute_hploc_ranges_bytes(0u) == 256u &&
              compute_hploc_ranges_bytes(1u) == 256u &&
              compute_hploc_ranges_bytes(100u) == 512u,
          "HPLOC ranges buffer sizing must be >= 256B and 256B aligned");
    uint32_t hplocRanges[64] = {};
    init_hploc_ranges(hplocRanges, 64u);
    CHECK(hplocRanges[0] == 0xFFFFFFFFu && hplocRanges[63] == 0xFFFFFFFFu,
          "init_hploc_ranges must fill every slot with 0xFFFFFFFF");
    CHECK(compute_encode_dispatch_groups(0u) == 1u &&
              compute_encode_dispatch_groups(1u) == 1u &&
              compute_encode_dispatch_groups(8u) == 1u &&
              compute_encode_dispatch_groups(9u) == 2u &&
              compute_encode_dispatch_groups(64u) == 8u,
          "encode_gfx12 dispatch must use 8 invocations per IR internal node (64 threads/WG)");
    CHECK((gm_native_compute_initiator(64u, false) & GM_NATIVE_DISP_ORDER_MODE) != 0u,
          "default unordered W64 dispatch must preserve ORDER_MODE");
    CHECK((gm_native_compute_initiator(32u, false) & GM_NATIVE_DISP_ORDER_MODE) != 0u,
          "default unordered W32 dispatch must preserve ORDER_MODE");
    CHECK((gm_native_compute_initiator(64u, true) & GM_NATIVE_DISP_ORDER_MODE) == 0u,
          "ordered W64 dispatch must clear ORDER_MODE");
    CHECK((gm_native_compute_initiator(32u, true) & GM_NATIVE_DISP_ORDER_MODE) == 0u,
          "ordered W32 dispatch must clear ORDER_MODE");
    CHECK(gm_native_compute_initiator(64u, true) == (GM_NATIVE_DISP_INITIATOR_W64 & ~GM_NATIVE_DISP_ORDER_MODE),
          "ordered W64 initiator must only clear ORDER_MODE");
    CHECK(gm_native_compute_initiator(32u, true) == (GM_NATIVE_DISP_INITIATOR_W32 & ~GM_NATIVE_DISP_ORDER_MODE),
          "ordered W32 initiator must only clear ORDER_MODE");
    g_pass++;
}

int main(void) {
    test_policy_and_bundle_path();
    test_ir_header_and_abi_offsets();
    test_scratch_alignment_and_negative_guards();
    test_instance_transpose_user_id();
    test_bind_accel_slot_and_scratch_bounds();
    test_argbuf_as_and_render_gfx_scratch();
    std::printf("test_native_m3_rt_accel: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
