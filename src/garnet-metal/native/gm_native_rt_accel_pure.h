/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_rt_accel_pure.h - Pure C++17 validation, scratch alignment,
 * bundle path resolution, instance transposing, and exact GFX12 BVH8
 * push-args ABI structs for pure-native MTLAccelerationStructure /
 * MTLAccelerationStructureCommandEncoder.
 *
 * Zero Vulkan, zero SPIR-V, zero Objective-C dependencies so every rule is
 * exhaustively tested offline on Linux under ASan+UBSan.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_RT_ACCEL_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_RT_ACCEL_PURE_H

#include "gm_native_rt_bvh8.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace gm::native::rt {

/* ---- Exact Mesa GFX12 BVH8 shader ABI structs (zero Vulkan deps) ---- */
struct Bvh8VkIrHeader {
    int32_t  min_bounds[3];
    int32_t  max_bounds[3];
    uint32_t active_leaf_count;
    uint32_t tmp_active_leaf_count;
    uint32_t ir_internal_node_count;
    uint32_t dispatch_size_y;
    uint32_t dispatch_size_z;
    uint32_t sync_data[8];
    uint32_t dst_node_offset;
    uint32_t dst_leaf_node_offset;
    uint32_t driver_internal[6];
};
static_assert(sizeof(Bvh8VkIrHeader) == 108u, "vk_ir_header size");

struct Bvh8GeomData {
    uint64_t data;
    uint64_t indices;
    uint64_t transform;
    uint32_t geometry_id;
    uint32_t geometry_type;
    uint32_t first_id;
    uint32_t stride;
    uint32_t vertex_format;
    uint32_t index_format;
};
static_assert(sizeof(Bvh8GeomData) == 48u, "vk_bvh_geometry_data size");

struct Bvh8LeafArgs {
    uint64_t     bvh;
    uint64_t     header;
    uint64_t     ids;
    Bvh8GeomData geom_data;
};
static_assert(sizeof(Bvh8LeafArgs) == 72u, "leaf_args size");

struct Bvh8MortonSortArgs {
    uint64_t bvh;
    uint64_t header;
    uint64_t ids_even;
    uint64_t ids_odd;
    uint64_t counts;
    uint32_t leaf_count;
    uint32_t pad;
};
static_assert(sizeof(Bvh8MortonSortArgs) == 48u, "morton_sort_args size");

struct Bvh8LbvhMainArgs {
    uint64_t bvh;
    uint64_t src_ids;
    uint64_t node_info;
    uint64_t header;
    uint32_t internal_node_base;
    uint32_t pad;
};
static_assert(sizeof(Bvh8LbvhMainArgs) == 40u, "lbvh_main_args size");

struct Bvh8LbvhGenIrArgs {
    uint64_t bvh;
    uint64_t node_info;
    uint64_t header;
    uint32_t internal_node_base;
    uint32_t pad;
};
static_assert(sizeof(Bvh8LbvhGenIrArgs) == 32u, "lbvh_generate_ir_args size");

struct Bvh8HplocArgs {
    uint64_t header;
    uint64_t bvh;
    uint64_t ids;
    uint64_t ranges;
    uint32_t internal_node_base;
    uint32_t pad;
};
static_assert(sizeof(Bvh8HplocArgs) == 40u, "hploc_args size");

struct Bvh8PlocArgs {
    uint64_t bvh;
    uint64_t prefix_scan_partitions;
    uint64_t header;
    uint64_t ids_0;
    uint64_t ids_1;
    uint32_t internal_node_offset;
    uint32_t pad;
};
static_assert(sizeof(Bvh8PlocArgs) == 48u, "ploc_args size");

struct Bvh8EncodeGfx12Args {
    uint64_t intermediate_bvh;
    uint64_t output_base;
    uint64_t header;
    uint32_t output_bvh_offset;
    uint32_t leaf_node_offsets_offset;
    uint32_t leaf_node_count;
    uint32_t geometry_type;
};
static_assert(sizeof(Bvh8EncodeGfx12Args) == 40u, "encode_gfx12_args size");

struct Bvh8EncodeTrianglesGfx12Args {
    uint64_t intermediate_bvh;
    uint64_t output_base;
    uint64_t header;
    uint32_t output_bvh_offset;
    uint32_t leaf_node_offsets_offset;
    uint32_t batches_size;
    uint32_t pad;
};
static_assert(sizeof(Bvh8EncodeTrianglesGfx12Args) == 40u, "encode_triangles_gfx12_args size");

struct Bvh8HeaderInitData {
    uint64_t src;
    uint64_t dst;
    uint32_t bvh_offset;
    uint32_t internal_nodes_offset;
    uint32_t primitive_count;
    uint32_t type;
    uint32_t geometry_type;
    uint32_t geometry_count;
    uint32_t leaf_node_offsets_offset;
    uint32_t build_flags;
};
static_assert(sizeof(Bvh8HeaderInitData) == 48u, "radv_header_init_data size");

struct Bvh8CopyArgs {
    uint64_t src_addr;
    uint64_t dst_addr;
    uint32_t mode;
    uint32_t pad;
};
static_assert(sizeof(Bvh8CopyArgs) == 24u, "copy_args size");

struct Bvh8UpdateGfx12Args {
    uint64_t     src;
    uint64_t     dst;
    uint64_t     geom_data;
    uint64_t     bounds;
    uint64_t     internal_ready_count;
    uint32_t     leaf_node_count;
    uint32_t     pad;
    Bvh8GeomData geom_data0;
};
static_assert(sizeof(Bvh8UpdateGfx12Args) == 96u, "update_gfx12_args size");

struct Bvh8VkInstance {
    float    transform[3][4];
    uint32_t custom_instance_and_mask;
    uint32_t sbt_offset_and_flags;
    uint64_t accel_struct_ref;
};
static_assert(sizeof(Bvh8VkInstance) == 64u, "AccelerationStructureInstance size");

struct Bvh8Key32IdPair {
    uint32_t id;
    uint32_t key;
};
static_assert(sizeof(Bvh8Key32IdPair) == 8u, "key32_id_pair size");

struct Bvh8Key64IdPair {
    uint32_t id;
    uint32_t key_lo;
    uint32_t key_hi;
};
static_assert(sizeof(Bvh8Key64IdPair) == 12u, "key64_id_pair size");

/* Vk constants mirroring Mesa vk_bvh_defines.h (zero Vulkan header dep). */
inline constexpr uint32_t kVkGeomTypeTriangles     = 0u;
inline constexpr uint32_t kVkGeomTypeAabbs         = 1u;
inline constexpr uint32_t kVkGeomTypeInstances     = 2u;
inline constexpr uint32_t kVkAsTypeTopLevel        = 0u;
inline constexpr uint32_t kVkAsTypeBottomLevel     = 1u;
inline constexpr uint32_t kVkFormatR32G32B32Float  = 106u;
inline constexpr uint32_t kVkIndexTypeUint16       = 0u;
inline constexpr uint32_t kVkIndexTypeUint32       = 1u;
inline constexpr uint32_t kVkIndexTypeNone         = 1000165000u;
inline constexpr uint32_t kVkGeomOpaqueFlag        = (1u << 31);
inline constexpr uint32_t kVkInstCullDisable       = 1u;
inline constexpr uint32_t kVkInstFlipFacing        = 2u;
inline constexpr uint32_t kVkInstForceOpaque       = 4u;
inline constexpr uint32_t kVkInstForceNonOpaque    = 8u;
inline constexpr uint32_t kVkBuildFlagAllowUpdate  = (1u << 0);
inline constexpr uint32_t kVkCopyModeCopy          = 0u;

/* Default-ON kill-switch: GARNET_NATIVE_RT=0 disables pure-native RT. */
inline bool native_rt_enabled(const char *env_val) {
    if (!env_val || env_val[0] == '\0') {
        return true;
    }
    return !(env_val[0] == '0' && env_val[1] == '\0');
}

inline bool native_rt_ready(bool is_window_server,
                            const char *env_val,
                            bool bundle_loaded) {
    if (is_window_server || !bundle_loaded) {
        return false;
    }
    return native_rt_enabled(env_val);
}

inline std::string resolve_bvh8_bundle_path(const char *env_path,
                                            const std::string &bundle_resources_dir) {
    if (env_path && env_path[0] != '\0') {
        return std::string(env_path);
    }
    if (!bundle_resources_dir.empty()) {
        if (bundle_resources_dir.back() == '/') {
            return bundle_resources_dir + "bvh8_gfx12.gmnirb1";
        }
        return bundle_resources_dir + "/bvh8_gfx12.gmnirb1";
    }
    return {};
}

inline int32_t to_emulated_float(float f) {
    int32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    return (bits < 0) ? (static_cast<int32_t>(0x80000000u) - bits) : bits;
}

inline void init_vk_ir_header(Bvh8VkIrHeader &hdr) {
    std::memset(&hdr, 0, sizeof(hdr));
    const int32_t epi = to_emulated_float(std::numeric_limits<float>::infinity());
    const int32_t eni = to_emulated_float(-std::numeric_limits<float>::infinity());
    for (int a = 0; a < 3; ++a) {
        hdr.min_bounds[a] = epi;
        hdr.max_bounds[a] = eni;
    }
    hdr.dispatch_size_y = 1u;
    hdr.dispatch_size_z = 1u;
    hdr.dst_node_offset = kNativeRtBvh8NodeBytes;
    hdr.dst_leaf_node_offset = 0u;
    hdr.driver_internal[0] = 0u;
    hdr.driver_internal[1] = 1u;
    hdr.driver_internal[2] = 1u;
    hdr.driver_internal[3] = 0u;
    hdr.driver_internal[4] = 1u;
    hdr.driver_internal[5] = 1u;
}

inline bool align_scratch_window(uint64_t scratch_len,
                                 uint64_t scratch_offset,
                                 uint64_t required_bytes,
                                 uint64_t &out_aligned_offset,
                                 std::string &out_error) {
    out_aligned_offset = 0ull;
    constexpr uint64_t kAlign = kNativeRtScratchAlignBytes;
    if (scratch_offset > scratch_len) {
        out_error = "scratchBufferOffset exceeds scratch buffer length";
        return false;
    }
    if (scratch_offset > std::numeric_limits<uint64_t>::max() - (kAlign - 1ull)) {
        out_error = "scratchBufferOffset alignment overflow";
        return false;
    }
    const uint64_t aligned = (scratch_offset + (kAlign - 1ull)) & ~(kAlign - 1ull);
    if (aligned > scratch_len || required_bytes > scratch_len - aligned) {
        out_error = "scratch buffer too small after 256B alignment";
        return false;
    }
    out_aligned_offset = aligned;
    return true;
}

inline bool validate_as_build(uint64_t dst_as_size,
                              uint64_t required_as_bytes,
                              uint64_t scratch_len,
                              uint64_t scratch_offset,
                              uint64_t required_scratch_bytes,
                              uint64_t &out_aligned_scratch_offset,
                              std::string &out_error) {
    out_aligned_scratch_offset = 0ull;
    if (required_as_bytes == 0ull || dst_as_size < required_as_bytes) {
        out_error = "destination acceleration structure is smaller than required size";
        return false;
    }
    return align_scratch_window(scratch_len, scratch_offset, required_scratch_bytes,
                                out_aligned_scratch_offset, out_error);
}

inline bool validate_as_refit(bool src_built,
                              bool src_refittable,
                              bool src_compacted,
                              bool is_in_place,
                              uint64_t dst_as_size,
                              uint64_t required_as_bytes,
                              uint64_t scratch_len,
                              uint64_t scratch_offset,
                              uint64_t required_scratch_bytes,
                              uint64_t &out_aligned_scratch_offset,
                              std::string &out_error) {
    (void)is_in_place;
    out_aligned_scratch_offset = 0ull;
    if (!src_built) {
        out_error = "cannot refit an unbuilt acceleration structure";
        return false;
    }
    if (!src_refittable) {
        out_error = "cannot refit an acceleration structure created without UsageRefit";
        return false;
    }
    if (src_compacted) {
        out_error = "cannot refit a compacted acceleration structure";
        return false;
    }
    if (required_as_bytes == 0ull || dst_as_size < required_as_bytes) {
        out_error = "refit destination acceleration structure is smaller than required size";
        return false;
    }
    return align_scratch_window(scratch_len, scratch_offset, required_scratch_bytes,
                                out_aligned_scratch_offset, out_error);
}

inline bool validate_as_copy(bool same_object,
                             bool src_built,
                             uint64_t src_required_bytes,
                             uint64_t dst_as_size,
                             std::string &out_error) {
    if (same_object) {
        out_error = "copyAccelerationStructure source and destination must be distinct";
        return false;
    }
    if (!src_built) {
        out_error = "cannot copy an unbuilt acceleration structure";
        return false;
    }
    if (src_required_bytes == 0ull || dst_as_size < src_required_bytes) {
        out_error = "copy destination acceleration structure is smaller than source size";
        return false;
    }
    return true;
}

inline bool validate_write_compacted_size(bool src_built,
                                          uint64_t dst_buf_len,
                                          uint64_t dst_offset,
                                          bool is_u64,
                                          std::string &out_error) {
    if (!src_built) {
        out_error = "writeCompactedAccelerationStructureSize requires a built source AS";
        return false;
    }
    const uint64_t elem = is_u64 ? 8ull : 4ull;
    if (dst_offset > dst_buf_len || elem > dst_buf_len - dst_offset) {
        out_error = "writeCompactedAccelerationStructureSize destination range out of bounds";
        return false;
    }
    return true;
}

inline bool validate_motion_keyframes(uint64_t keyframe_count) {
    return keyframe_count <= 1ull;
}

/* Match Mesa GFX12 encode_gfx12.comp specialization selection (gm_bvh8_nir_baker.cpp:434-441):
 * - TLAS: EncodeOffsets (WRITE_LEAF_NODE_OFFSETS)
 * - AABB BLAS: EncodeGeneric (0)
 * - Refittable triangle BLAS: EncodePair (PAIR_COMPRESS_TRIANGLES)
 * - Static triangle BLAS: Encode (BATCH_COMPRESS_TRIANGLES + EncodeCompact/Retry) */
inline NativeRtBvh8Pass select_bvh8_encode_pass(bool is_tlas,
                                                bool is_aabb,
                                                bool is_refittable) {
    if (is_tlas) {
        return NativeRtBvh8Pass::EncodeOffsets;
    }
    if (is_aabb) {
        return NativeRtBvh8Pass::EncodeGeneric;
    }
    if (is_refittable) {
        return NativeRtBvh8Pass::EncodePair;
    }
    return NativeRtBvh8Pass::Encode;
}

inline bool bvh8_encode_uses_batch_compact(NativeRtBvh8Pass encode_pass) {
    return encode_pass == NativeRtBvh8Pass::Encode;
}

/* Compute bvh_offset-relative dst_leaf_node_offset and dst_node_offset/internal_nodes_offset
 * matching Mesa radv_acceleration_structure.c:160-174, 611-614, 1062-1063. */
inline bool compute_ir_node_offsets(bool uses_batch_compact,
                                    uint64_t bvh_offset,
                                    uint64_t leaf_nodes_offset,
                                    uint64_t internal_nodes_offset,
                                    uint32_t &out_dst_leaf_rel,
                                    uint32_t &out_dst_internal_rel) {
    out_dst_leaf_rel = 0u;
    out_dst_internal_rel = 0u;
    if (internal_nodes_offset < bvh_offset || leaf_nodes_offset < bvh_offset) {
        return false;
    }
    const uint64_t internal_rel = internal_nodes_offset - bvh_offset;
    const uint64_t leaf_rel = uses_batch_compact ? 0ull : (leaf_nodes_offset - bvh_offset);
    if (internal_rel > std::numeric_limits<uint32_t>::max() ||
        leaf_rel > std::numeric_limits<uint32_t>::max()) {
        return false;
    }
    if (!uses_batch_compact && leaf_rel < kNativeRtBvh8NodeBytes) {
        return false;
    }
    if (internal_rel < kNativeRtBvh8NodeBytes) {
        return false;
    }
    out_dst_leaf_rel = static_cast<uint32_t>(leaf_rel);
    out_dst_internal_rel = static_cast<uint32_t>(internal_rel);
    return true;
}

/* Exact vk_ir_header (128B aligned) + triangle encode tasks (68B * N) + retry indices (4B * N). */
inline uint64_t compute_ir_header_buffer_bytes(uint32_t leaf_count) {
    constexpr uint64_t kPerLeaf = static_cast<uint64_t>(kNativeRtBvh8TriEncodeTaskBytes) + 4ull;
    if (leaf_count > kNativeRtMaxPrimitives) {
        return 0ull;
    }
    const uint64_t raw = 128ull + static_cast<uint64_t>(leaf_count) * kPerLeaf + 256ull;
    const uint64_t aligned = (raw + 255ull) & ~255ull;
    return aligned < 8192ull ? 8192ull : aligned;
}

/* Pair Morton sort key width with the matching BVH8 tree builder pass:
 * - TLAS: MortonSort64 (12B key64_id_pair) + Hploc (kVkBuildFlag64BitKeys).
 * - BLAS: MortonSort32 (8B key32_id_pair) + LbvhMain/LbvhGenerateIr (0u flags).
 * Never pair MortonSort64 with LbvhMain (reads key0_hi as children[1] -> VM fault). */
inline void select_bvh8_sort_and_builder(bool is_tlas,
                                         NativeRtBvh8Pass &out_morton_pass,
                                         bool &out_uses_hploc) {
    if (is_tlas) {
        out_morton_pass = NativeRtBvh8Pass::MortonSort64;
        out_uses_hploc = true;
    } else {
        out_morton_pass = NativeRtBvh8Pass::MortonSort32;
        out_uses_hploc = false;
    }
}

/* Compute 256B-aligned buffer size for HPLOC ranges[] (initialized to 0xFFFFFFFF). */
inline uint64_t compute_hploc_ranges_bytes(uint32_t ir_internal_node_count) {
    const uint64_t raw = static_cast<uint64_t>(ir_internal_node_count) * 4ull;
    const uint64_t aligned = (raw + 255ull) & ~255ull;
    return aligned < 256ull ? 256ull : aligned;
}

/* Compute encode_gfx12 dispatch workgroups (8 invocations/node, 64 threads/WG).
 * Matches Mesa radv_acceleration_structure.c:868-871 without multiplication overflow. */
inline uint32_t compute_encode_dispatch_groups(uint32_t ir_internal_node_count) {
    if (ir_internal_node_count == 0u) {
        return 1u;
    }
    return ((ir_internal_node_count - 1u) / 8u) + 1u;
}

/* Fill HPLOC parent range slots with sentinel 0xFFFFFFFF (unvisited). */
inline void init_hploc_ranges(uint32_t *dst, uint32_t count) {
    if (!dst || count == 0u) {
        return;
    }
    std::memset(dst, 0xFF, static_cast<size_t>(count) * sizeof(uint32_t));
}

/* Decide whether BLAS refit requires an upfront src->dst copy before in-place update_gfx12. */
inline bool refit_needs_src_to_dst_copy(bool is_tlas, bool is_in_place) {
    return !is_tlas && !is_in_place;
}

/* TLAS refit rebuilds via EncodeOffsets, so it requires max(update, build) scratch. */
inline uint64_t effective_refit_scratch_bytes(bool is_tlas,
                                              uint64_t update_scratch_bytes,
                                              uint64_t build_scratch_bytes) {
    if (!is_tlas) {
        return update_scratch_bytes;
    }
    return build_scratch_bytes > update_scratch_bytes
               ? build_scratch_bytes
               : update_scratch_bytes;
}

/* Include worst-case 256B alignment slack so callers passing unaligned offsets
 * (e.g. buffer length = reported + 64 with offset = 16) still fit after rounding up. */
inline uint64_t reported_scratch_size_with_align_slack(uint64_t required_bytes) {
    if (required_bytes == 0ull) {
        return 0ull;
    }
    constexpr uint64_t kSlack = static_cast<uint64_t>(kNativeRtScratchAlignBytes) - 1ull;
    if (required_bytes > std::numeric_limits<uint64_t>::max() - kSlack) {
        return 0ull;
    }
    return required_bytes + kSlack;
}

/* Validate and resolve a compute encoder setAccelerationStructure:atBufferIndex: binding. */
inline bool native_rt_bind_accel_slot(uint64_t as_va,
                                      uint64_t as_size,
                                      uint32_t slot,
                                      uint32_t max_slots,
                                      uint64_t &out_va,
                                      uint64_t &out_len) {
    out_va = 0ull;
    out_len = 0ull;
    if (slot >= max_slots) {
        return false;
    }
    if (as_va == 0ull && as_size == 0ull) {
        return true;
    }
    if (as_va == 0ull || as_size == 0ull) {
        return false;
    }
    if ((as_va & (kNativeRtAsAlignBytes - 1ull)) != 0ull) {
        return false;
    }
    const uint64_t hi = as_va >> 47u;
    if (hi != 0ull && hi != 0x1FFFFull) {
        return false;
    }
    if (as_va > std::numeric_limits<uint64_t>::max() - as_size) {
        return false;
    }
    out_va = as_va;
    out_len = as_size;
    return true;
}

/* Encode an AccelerationStructure 64-bit BDA into a mapped MTLArgumentEncoder buffer. */
inline bool native_rt_encode_argbuf_as(uint8_t *argbuf_base,
                                       size_t argbuf_offset,
                                       size_t argbuf_encoded_len,
                                       uint32_t field_byte_offset,
                                       uint32_t field_array_index,
                                       uint32_t field_array_len,
                                       uint64_t as_va,
                                       uint64_t as_size) {
    if (!argbuf_base || field_array_index >= field_array_len) {
        return false;
    }
    const uint64_t rel_off =
        static_cast<uint64_t>(field_byte_offset) +
        static_cast<uint64_t>(field_array_index) * 8ull;
    if (rel_off > static_cast<uint64_t>(argbuf_encoded_len) ||
        static_cast<uint64_t>(argbuf_encoded_len) - rel_off < 8ull) {
        return false;
    }
    uint64_t out_va = 0ull;
    uint64_t out_len = 0ull;
    if (!native_rt_bind_accel_slot(as_va, as_size, 0u, 1u, out_va, out_len)) {
        return false;
    }
    std::memcpy(argbuf_base + argbuf_offset + static_cast<size_t>(rel_off),
                &out_va, sizeof(out_va));
    return true;
}

/* Pack Metal column-major Default (64B) or UserID (68B) instance descriptors
 * into Mesa 64B row-major AccelerationStructureInstance[] records. */
inline bool pack_metal_instances_to_vk(const uint8_t *src_bytes,
                                       size_t src_len,
                                       uint32_t instance_count,
                                       uint32_t stride_bytes,
                                       bool has_user_id,
                                       const std::vector<uint64_t> &blas_vas,
                                       std::vector<Bvh8VkInstance> &out_instances,
                                       std::string &out_error) {
    out_instances.clear();
    const uint32_t min_stride = has_user_id ? 68u : 64u;
    if (!src_bytes || instance_count == 0u || stride_bytes < min_stride) {
        out_error = "invalid instance descriptor buffer or stride";
        return false;
    }
    const uint64_t needed = static_cast<uint64_t>(instance_count - 1u) * stride_bytes + min_stride;
    if (needed > static_cast<uint64_t>(src_len)) {
        out_error = "instance descriptor buffer too small for instanceCount";
        return false;
    }
    out_instances.resize(instance_count);
    for (uint32_t i = 0u; i < instance_count; ++i) {
        const uint8_t *p = src_bytes + static_cast<size_t>(i) * stride_bytes;
        float cols[4][3] = {};
        std::memcpy(cols, p, sizeof(cols));

        uint32_t options = 0u, mask = 0u, ift_off = 0u, blas_idx = 0u, user_id = i;
        std::memcpy(&options, p + 48u, 4u);
        std::memcpy(&mask, p + 52u, 4u);
        std::memcpy(&ift_off, p + 56u, 4u);
        std::memcpy(&blas_idx, p + 60u, 4u);
        if (has_user_id) {
            std::memcpy(&user_id, p + 64u, 4u);
        }
        if (blas_idx >= blas_vas.size() || blas_vas[blas_idx] == 0ull) {
            out_instances.clear();
            out_error = "instance accelerationStructureIndex out of range or nil";
            return false;
        }

        uint32_t vk_flags = 0u;
        /* Metal MTLAccelerationStructureInstanceOption flags:
         * 1 = DisableTriangleCulling, 2 = TriangleFrontFacingWindingCounterClockwise,
         * 4 = Opaque, 8 = NonOpaque. */
        if (options & 1u) vk_flags |= kVkInstCullDisable;
        if (options & 2u) vk_flags |= kVkInstFlipFacing;
        if (options & 4u) vk_flags |= kVkInstForceOpaque;
        if (options & 8u) vk_flags |= kVkInstForceNonOpaque;

        Bvh8VkInstance &dst = out_instances[i];
        dst = {};
        /* Transpose column-major packed_float4x3 -> row-major mat3x4. */
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 4; ++c) {
                dst.transform[r][c] = cols[c][r];
            }
        }
        dst.custom_instance_and_mask = (user_id & 0xFFFFFFu) | ((mask & 0xFFu) << 24u);
        dst.sbt_offset_and_flags = (ift_off & 0xFFFFFFu) | ((vk_flags & 0xFFu) << 24u);
        dst.accel_struct_ref = blas_vas[blas_idx];
    }
    return true;
}

/* Pack Metal column-major Indirect (72B, MTLIndirectAccelerationStructureInstanceDescriptor)
 * instance descriptors into Mesa 64B row-major AccelerationStructureInstance[] records.
 * Layout: 0..47 packed_float4x3, 48 options, 52 mask, 56 ift_offset, 60 userID, 64..71 resourceID. */
inline bool pack_metal_indirect_instances_to_vk(const uint8_t *src_bytes,
                                                size_t src_len,
                                                uint32_t instance_count,
                                                uint32_t stride_bytes,
                                                const std::vector<uint64_t> &resolved_child_vas,
                                                std::vector<Bvh8VkInstance> &out_instances,
                                                std::string &out_error) {
    out_instances.clear();
    constexpr uint32_t kMinStride = 72u;
    if (!src_bytes || instance_count == 0u || stride_bytes < kMinStride) {
        out_error = "invalid indirect instance descriptor buffer or stride";
        return false;
    }
    if (resolved_child_vas.size() != instance_count) {
        out_error = "resolved indirect child VA count mismatch";
        return false;
    }
    const uint64_t needed = static_cast<uint64_t>(instance_count - 1u) * stride_bytes + kMinStride;
    if (needed > static_cast<uint64_t>(src_len)) {
        out_error = "indirect instance descriptor buffer too small for instanceCount";
        return false;
    }
    out_instances.resize(instance_count);
    for (uint32_t i = 0u; i < instance_count; ++i) {
        if (resolved_child_vas[i] == 0ull) {
            out_instances.clear();
            out_error = "indirect instance accelerationStructureID unresolved or zero";
            return false;
        }
        const uint8_t *p = src_bytes + static_cast<size_t>(i) * stride_bytes;
        float cols[4][3] = {};
        std::memcpy(cols, p, sizeof(cols));

        uint32_t options = 0u, mask = 0u, ift_off = 0u, user_id = 0u;
        std::memcpy(&options, p + 48u, 4u);
        std::memcpy(&mask, p + 52u, 4u);
        std::memcpy(&ift_off, p + 56u, 4u);
        std::memcpy(&user_id, p + 60u, 4u);

        uint32_t vk_flags = 0u;
        if (options & 1u) vk_flags |= kVkInstCullDisable;
        if (options & 2u) vk_flags |= kVkInstFlipFacing;
        if (options & 4u) vk_flags |= kVkInstForceOpaque;
        if (options & 8u) vk_flags |= kVkInstForceNonOpaque;

        Bvh8VkInstance &dst = out_instances[i];
        dst = {};
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 4; ++c) {
                dst.transform[r][c] = cols[c][r];
            }
        }
        dst.custom_instance_and_mask = (user_id & 0xFFFFFFu) | ((mask & 0xFFu) << 24u);
        dst.sbt_offset_and_flags = (ift_off & 0xFFFFFFu) | ((vk_flags & 0xFFu) << 24u);
        dst.accel_struct_ref = resolved_child_vas[i];
    }
    return true;
}

/* ---- GPU Private instanceDescriptorBuffer Transpose UBO (Exact NMA ABI) ---- */

struct NativeRtInstanceTransposeUbo {
    uint32_t instance_count;
    uint32_t src_stride;
    uint32_t desc_type;      /* 0 = Default (64B), 1 = UserId (68B) */
    uint32_t blas_count;
    uint64_t src_byte_offset;
    uint32_t reserved0;
    uint32_t reserved1;
};
static_assert(sizeof(NativeRtInstanceTransposeUbo) == 32u, "RtInstanceTranspose UBO size");

inline bool pack_rt_instance_transpose_ubo(uint64_t src_buf_len,
                                           uint64_t src_byte_offset,
                                           uint32_t instance_count,
                                           uint32_t src_stride,
                                           bool has_user_id,
                                           uint32_t blas_count,
                                           NativeRtInstanceTransposeUbo &out,
                                           std::string &out_error) {
    out = {};
    const uint32_t min_stride = has_user_id ? 68u : 64u;
    if (instance_count == 0u) {
        out_error = "GPU instance transpose requires instance_count > 0";
        return false;
    }
    if (blas_count == 0u) {
        out_error = "GPU instance transpose requires non-empty instancedAccelerationStructures";
        return false;
    }
    if (src_stride < min_stride || (src_stride & 3u) != 0u) {
        out_error = "GPU instance transpose stride must be 4-byte aligned and >= min descriptor size";
        return false;
    }
    if ((src_byte_offset & 3u) != 0u) {
        out_error = "GPU instance transpose instanceDescriptorBufferOffset must be 4-byte aligned";
        return false;
    }
    if (instance_count - 1u > (std::numeric_limits<uint64_t>::max() - min_stride) / src_stride) {
        out_error = "GPU instance transpose span overflow";
        return false;
    }
    const uint64_t needed =
        static_cast<uint64_t>(instance_count - 1u) * static_cast<uint64_t>(src_stride) + min_stride;
    if (src_byte_offset > src_buf_len || needed > src_buf_len - src_byte_offset) {
        out_error = "GPU instance transpose source buffer too small for instanceCount";
        return false;
    }
    out.instance_count = instance_count;
    out.src_stride = src_stride;
    out.desc_type = has_user_id ? 1u : 0u;
    out.blas_count = blas_count;
    out.src_byte_offset = src_byte_offset;
    out.reserved0 = 0u;
    out.reserved1 = 0u;
    return true;
}

/* ---- Multi-Geometry BLAS Refit Validation & Offset Planning ---- */

struct NativeRtBlasGeomSignature {
    uint32_t kind = 0u;            /* NativeRtGeometryKind raw value */
    uint32_t primitive_count = 0u; /* Expanded leaf/primitive count */
};

inline bool validate_multi_geom_blas_refit(
    const std::vector<NativeRtBlasGeomSignature> &src_geoms,
    const std::vector<NativeRtBlasGeomSignature> &req_geoms,
    std::vector<uint32_t> &out_prim_offsets,
    std::string &out_error) {
    out_prim_offsets.clear();
    if (src_geoms.empty() || req_geoms.empty()) {
        out_error = "multi-geometry BLAS refit requires non-empty geometry list";
        return false;
    }
    if (src_geoms.size() != req_geoms.size()) {
        out_error = "multi-geometry BLAS refit geometry count mismatch";
        return false;
    }
    out_prim_offsets.reserve(src_geoms.size());
    uint64_t cursor = 0ull;
    for (size_t i = 0u; i < src_geoms.size(); ++i) {
        if (src_geoms[i].kind != req_geoms[i].kind) {
            out_prim_offsets.clear();
            out_error = "multi-geometry BLAS refit geometry kind mismatch";
            return false;
        }
        if (src_geoms[i].primitive_count != req_geoms[i].primitive_count) {
            out_prim_offsets.clear();
            out_error = "multi-geometry BLAS refit primitive count mismatch";
            return false;
        }
        if (cursor > std::numeric_limits<uint32_t>::max()) {
            out_prim_offsets.clear();
            out_error = "multi-geometry BLAS refit cumulative primitive offset overflow";
            return false;
        }
        out_prim_offsets.push_back(static_cast<uint32_t>(cursor));
        cursor += static_cast<uint64_t>(req_geoms[i].primitive_count);
    }
    if (cursor > std::numeric_limits<uint32_t>::max()) {
        out_prim_offsets.clear();
        out_error = "multi-geometry BLAS refit total primitive count overflow";
        return false;
    }
    return true;
}

} // namespace gm::native::rt

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_RT_ACCEL_PURE_H */
