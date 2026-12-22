/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_mesh_stage_a_pure.h - Pure C++17 validation, Footnote 10 checks,
 * indirect-draw bounds validation, and capability/kill-switch policy for
 * pure-native mesh-only pipelines (single GFX ring, no object/ACE stage).
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_MESH_STAGE_A_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_MESH_STAGE_A_PURE_H

#include "gm_native_mesh_tess.h"

#include <cstdint>
#include <limits>
#include <string>

namespace gm::native::mesh {

/* Footnote 10 bitmask matching src/garnet-metal/garnet_mesh.h:269-275. */
inline constexpr uint32_t kMeshFn10PublicFunctions    = (1u << 0);
inline constexpr uint32_t kMeshFn10BinaryFunctions    = (1u << 1);
inline constexpr uint32_t kMeshFn10Groups             = (1u << 2);
inline constexpr uint32_t kMeshFn10SupportAddBinFns   = (1u << 3);
inline constexpr uint32_t kMeshFn10VftMetadata        = (1u << 4);
inline constexpr uint32_t kMeshFn10Raytracing         = (1u << 5);
inline constexpr uint32_t kMeshFn10PrivateFunctions   = (1u << 6); /* Allowed */

inline constexpr uint32_t kMeshMaxThreadsPerThreadgroup = 256u;
inline constexpr uint32_t kMeshIndirectArgsMinBytes = 12u; /* 3 * uint32_t */
inline constexpr uint32_t kMeshScratchRingOffsetsByteOffset = 48u; /* ring_offsets_bo_ + 48 */

struct MeshStageADescInput {
    bool     has_object_function = false;
    bool     has_mesh_function = false;
    bool     has_fragment_function = false;
    uint32_t max_threads_per_mesh_tg = 0u;
    uint32_t max_output_vertices = 0u;
    uint32_t max_output_primitives = 0u;
    uint32_t mesh_lds_bytes = 0u;
    uint32_t footnote10_flags = 0u;
};

/* Default-ON kill-switch: GARNET_NATIVE_MESH=0 disables mesh-only pipelines. */
inline bool native_mesh_enabled(const char *env_val) {
    if (!env_val || env_val[0] == '\0') {
        return true;
    }
    return !(env_val[0] == '0' && env_val[1] == '\0');
}

/* Keep caps.mesh_tess_ready false until live RX 9060 XT verification passes. */
inline bool native_mesh_ready(bool is_window_server,
                              const char *env_val,
                              bool live_verified) {
    if (is_window_server || !live_verified) {
        return false;
    }
    return native_mesh_enabled(env_val);
}

inline bool check_footnote10_flags(uint32_t flags, std::string &out_error) {
    constexpr uint32_t kDisallowedFnPtr =
        kMeshFn10PublicFunctions | kMeshFn10BinaryFunctions |
        kMeshFn10Groups | kMeshFn10SupportAddBinFns | kMeshFn10VftMetadata;
    if ((flags & kDisallowedFnPtr) != 0u) {
        out_error = "Footnote 10: mesh pipelines disallow public/binary/group linked functions and VFTs";
        return false;
    }
    if ((flags & kMeshFn10Raytracing) != 0u) {
        out_error = "Footnote 10: mesh pipelines disallow ray tracing resources and queries";
        return false;
    }
    return true;
}

inline bool validate_mesh_stage_a_pipeline_desc(const MeshStageADescInput &in,
                                                std::string &out_error) {
    if (in.has_object_function) {
        out_error = "UNSUPPORTED: objectFunction pipelines require ACE task-ring gang submit";
        return false;
    }
    if (!in.has_mesh_function) {
        out_error = "meshFunction must not be nil";
        return false;
    }
    if (!check_footnote10_flags(in.footnote10_flags, out_error)) {
        return false;
    }
    if (in.max_threads_per_mesh_tg == 0u ||
        in.max_threads_per_mesh_tg > kMeshMaxThreadsPerThreadgroup) {
        out_error = "maxTotalThreadsPerMeshThreadgroup must be in [1..256]";
        return false;
    }
    if (in.max_output_vertices == 0u ||
        in.max_output_vertices > kMeshGfx12NggMaxOutputVertices) {
        out_error = "max_output_vertices must be in [1..256]";
        return false;
    }
    if (in.max_output_primitives == 0u ||
        in.max_output_primitives > kMeshMetalMaxOutputPrimitives) {
        out_error = "max_output_primitives must be in [1..512]";
        return false;
    }
    if (in.mesh_lds_bytes > GM_NATIVE_GFX12_MAX_LDS_BYTES) {
        out_error = "mesh LDS exceeds GFX12 64 KiB limit";
        return false;
    }
    return true;
}

inline bool validate_mesh_indirect_draw_args(uint64_t buffer_len,
                                             uint64_t offset,
                                             std::string &out_error) {
    if ((offset & 3ull) != 0ull) {
        out_error = "indirectBufferOffset must be 4-byte aligned";
        return false;
    }
    if (offset > buffer_len || buffer_len - offset < kMeshIndirectArgsMinBytes) {
        out_error = "indirect mesh draw buffer too small for 12-byte arguments at offset";
        return false;
    }
    return true;
}

/* Fold full 64-bit indirectBufferOffset into indirect_buffer_va so data_offset never truncates. */
inline bool resolve_mesh_indirect_address(uint64_t base_va,
                                          uint64_t offset,
                                          uint64_t &out_va,
                                          uint32_t &out_data_offset) {
    out_va = 0ull;
    out_data_offset = 0u;
    if (base_va == 0ull || (offset & 3ull) != 0ull) {
        return false;
    }
    if (base_va > std::numeric_limits<uint64_t>::max() - offset) {
        return false;
    }
    out_va = base_va + offset;
    return true;
}

/* Derive total logical primitive count from lowered pass-0 and pass-1 NIR metadata. */
inline uint32_t compute_split_mesh_total_prims(uint32_t split_passes,
                                               uint32_t pass0_prims,
                                               uint32_t pass1_prims) {
    if (split_passes <= 1u) {
        return (pass0_prims > 0u && pass0_prims <= kMeshGfx12NggMaxOutputPrimitives)
                   ? pass0_prims
                   : 0u;
    }
    if (pass1_prims == 0u || pass1_prims > kMeshGfx12NggMaxOutputPrimitives) {
        return 0u;
    }
    return kMeshGfx12NggMaxOutputPrimitives + pass1_prims;
}

inline bool validate_mesh_footnote10_binding(bool is_fn_ptr_or_vft,
                                             bool is_rt_binding,
                                             std::string &out_error) {
    if (is_fn_ptr_or_vft) {
        out_error = "Footnote 10: setMeshVisibleFunctionTable is forbidden on mesh pipelines";
        return false;
    }
    if (is_rt_binding) {
        out_error = "Footnote 10: ray tracing bindings are forbidden on mesh pipelines";
        return false;
    }
    return true;
}

} // namespace gm::native::mesh

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_MESH_STAGE_A_PURE_H */
