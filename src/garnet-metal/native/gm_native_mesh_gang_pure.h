/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_mesh_gang_pure.h - Pure C++17 GFX12 Object+Mesh validation,
 * task-ring control block initializer, ACE TASKMESH PM4 emitters/validator
 * (0xA9/0xAA/0xAD from Mesa sid.h), and gang-submit lifecycle helper.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_MESH_GANG_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_MESH_GANG_PURE_H

#include "gm_native_ws_policy.h"
#include "gm_native_compute_pure.h"
#include "gm_native_mesh_stage_a_pure.h"
#include "gm_native_mesh_tess.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <string>

namespace gm::native::mesh {

/* ---- Exact GFX12 Task/Mesh ACE PM4 Opcodes (Mesa sid.h:232-241) ---- */

inline constexpr uint32_t kPm4OpDispatchTaskStateInit            = 0xA9u; /* 3 DW (hdr + 2) */
inline constexpr uint32_t kPm4OpDispatchTaskmeshDirectAce        = 0xAAu; /* 6 DW (hdr + 5) */
inline constexpr uint32_t kPm4OpDispatchTaskmeshIndirectMultiAce = 0xADu; /* 11 DW (hdr + 10) */

/* Exact GFX12 COMPUTE_DISPATCH_INITIATOR flags (Mesa gfx12.json). */
inline constexpr uint32_t kComputeDispatchInitComputeShaderEn    = (1u << 0);
inline constexpr uint32_t kComputeDispatchInitCsW32En            = (1u << 15);
inline constexpr uint32_t kComputeDispatchInitDisableDispPremptEn = (1u << 17);

/* Exact DISPATCH_TASKMESH_INDIRECT_MULTI_ACE DW3 flags (Mesa sid.h:236-240). */
inline constexpr uint32_t kAd3ThreadTraceMarkerEn = (1u << 0);
inline constexpr uint32_t kAd3CountIndirectEn     = (1u << 1);
inline constexpr uint32_t kAd3DrawIndexEn         = (1u << 2);
inline constexpr uint32_t kAd3XyzDimEn            = (1u << 3);

/* ---- Exact ring_offsets_bo_ V# Byte Offsets & Task/Mesh User SGPR Layout ---- */

inline constexpr uint32_t kRingOffAttrDesc        = 0u;  /* Mesh s[0:1] + 0 */
inline constexpr uint32_t kRingOffTaskDrawDesc    = 16u; /* Mesh s[0:1] + 16, Task s[4:5] + 0 */
inline constexpr uint32_t kRingOffTaskPayloadDesc = 32u; /* Mesh s[0:1] + 32, Task s[4:5] + 16 */
inline constexpr uint32_t kRingOffMeshScratchDesc = 48u; /* Mesh s[0:1] + 48 */

/* Task shader user SGPRs matching gm_mesa_gfx_mesh_tess.cpp:183-190. */
inline constexpr uint32_t kTaskUserSgprStageTable    = 0u;  /* s[0:1] */
inline constexpr uint32_t kTaskUserSgprTier2Heap     = 2u;  /* s[2:3] */
inline constexpr uint32_t kTaskUserSgprRingOffsets   = 4u;  /* s[4:5] = ring_offsets_bo + 16 */
inline constexpr uint32_t kTaskUserSgprNumWorkGroups = 6u;  /* s[6:7] */
inline constexpr uint32_t kTaskUserSgprRingEntry     = 8u;  /* s[8] (HW-written by 0xAA/0xAD) */
inline constexpr uint32_t kTaskUserSgprDrawId        = 9u;  /* s[9] */
inline constexpr uint32_t kTaskNumUserSgprs          = 10u;

/* Mesh shader user SGPR for task_ring_entry (gm_mesa_gfx_mesh_tess.cpp:360). */
inline constexpr uint32_t kMeshTaskRingEntryUserSgpr = 7u;  /* ud[7] */

/* Metal object-stage threadgroup memory limit (32 KiB). */
inline constexpr uint32_t kMeshMaxObjectTgMemBytes   = 32768u;

/* ---- Capability / Kill-Switch Policy (Default ON with =0 kill-switch; WS false) ---- */

inline bool native_mesh_object_enabled(const char *env_val) {
    return !(env_val != nullptr && env_val[0] == '0' && env_val[1] == '\0');
}

inline bool native_mesh_object_ready(bool is_window_server,
                                     const char *mesh_env,
                                     const char *object_env) {
    if (ws_refuses(is_window_server, WsFeature::MeshObject)) {
        return false;
    }
    if (!native_mesh_enabled(mesh_env)) {
        return false;
    }
    return native_mesh_object_enabled(object_env);
}

/* ---- Object+Mesh Pipeline Descriptor Validation ---- */

struct MeshObjectPipelineDescInput {
    bool     has_object_function                = false;
    bool     has_mesh_function                  = false;
    bool     has_fragment_function              = false;
    uint32_t max_threads_per_object_tg          = 0u;
    uint32_t max_threads_per_mesh_tg            = 0u;
    uint64_t max_total_threadgroups_per_mesh_grid = 0ull;
    uint32_t payload_memory_length              = 0u;
    uint32_t shader_payload_bytes               = 0u;
    uint32_t object_lds_bytes                   = 0u;
    uint32_t mesh_lds_bytes                     = 0u;
    uint32_t max_output_vertices                = 0u;
    uint32_t max_output_primitives              = 0u;
    uint32_t footnote10_flags                   = 0u;
};

inline bool validate_mesh_object_pipeline_desc(const MeshObjectPipelineDescInput &in,
                                               std::string &out_error) {
    if (!in.has_mesh_function) {
        out_error = "meshFunction must not be nil";
        return false;
    }
    if (!check_footnote10_flags(in.footnote10_flags, out_error)) {
        return false;
    }
    if (in.has_object_function) {
        if (in.max_threads_per_object_tg == 0u ||
            in.max_threads_per_object_tg > kMeshMaxThreadgroupThreads) {
            out_error = "maxTotalThreadsPerObjectThreadgroup must be in [1..1024]";
            return false;
        }
        if (in.object_lds_bytes > GM_NATIVE_GFX12_MAX_LDS_BYTES) {
            out_error = "object LDS exceeds GFX12 64 KiB limit";
            return false;
        }
        if (in.payload_memory_length > kMeshMaxPayloadBytes) {
            out_error = "payloadMemoryLength exceeds 16384-byte Metal limit";
            return false;
        }
        if ((in.payload_memory_length & (kMeshPayloadAlignBytes - 1u)) != 0u) {
            out_error = "payloadMemoryLength must be 16-byte aligned";
            return false;
        }
        if (in.payload_memory_length < in.shader_payload_bytes) {
            out_error = "payloadMemoryLength is smaller than shader object payload size";
            return false;
        }
    } else if (in.payload_memory_length != 0u) {
        out_error = "payloadMemoryLength must be 0 when objectFunction is nil";
        return false;
    }

    if (in.max_total_threadgroups_per_mesh_grid > kMeshMaxTotalThreadgroups) {
        out_error = "maxTotalThreadgroupsPerMeshGrid exceeds hardware 2^24 limit";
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

inline bool validate_object_footnote10_binding(bool is_fn_ptr_or_vft,
                                               bool is_rt_binding,
                                               std::string &out_error) {
    if (is_fn_ptr_or_vft) {
        out_error = "Footnote 10: setObjectVisibleFunctionTable is forbidden on mesh pipelines";
        return false;
    }
    if (is_rt_binding) {
        out_error = "Footnote 10: ray tracing bindings are forbidden on object stages";
        return false;
    }
    return true;
}

inline bool validate_object_tg_mem_length(uint32_t current_total_bytes,
                                          uint32_t additional_bytes,
                                          std::string &out_error) {
    const uint64_t total = static_cast<uint64_t>(current_total_bytes) +
                           static_cast<uint64_t>(additional_bytes);
    if (total > kMeshMaxObjectTgMemBytes) {
        out_error = "object threadgroup memory exceeds 32 KiB limit";
        return false;
    }
    return true;
}

/* Draw-time sizes that select a pipeline variant: mesh threads, object threads, then the object
 * stage's threadgroup memory length per slot. */
using MeshDrawSizes = std::array<uint32_t, 6u + 31u>;

/* ceil_div grid computation for drawMeshThreads:threadsPerObjectThreadgroup:threadsPerMeshThreadgroup:. */
inline bool compute_mesh_threads_grid(uint32_t threads_x,
                                      uint32_t threads_y,
                                      uint32_t threads_z,
                                      uint32_t tg_x,
                                      uint32_t tg_y,
                                      uint32_t tg_z,
                                      uint32_t out_groups[3]) {
    if (!out_groups || threads_x == 0u || threads_y == 0u || threads_z == 0u ||
        tg_x == 0u || tg_y == 0u || tg_z == 0u) {
        return false;
    }
    const uint64_t gx = (static_cast<uint64_t>(threads_x) + tg_x - 1ull) / tg_x;
    const uint64_t gy = (static_cast<uint64_t>(threads_y) + tg_y - 1ull) / tg_y;
    const uint64_t gz = (static_cast<uint64_t>(threads_z) + tg_z - 1ull) / tg_z;
    if (gx == 0ull || gy == 0ull || gz == 0ull ||
        gx > kMeshMaxGridDimAxis || gy > kMeshMaxGridDimAxis || gz > kMeshMaxGridDimAxis) {
        return false;
    }
    if (gx * gy > kMeshMaxTotalThreadgroups || (gx * gy) * gz > kMeshMaxTotalThreadgroups) {
        return false;
    }
    out_groups[0] = static_cast<uint32_t>(gx);
    out_groups[1] = static_cast<uint32_t>(gy);
    out_groups[2] = static_cast<uint32_t>(gz);
    return true;
}

/* ---- Task Ring Control Block (Mesa radv_initialise_task_control_buffer) ---- */

inline bool fill_task_control_block(uint32_t out_dw[9],
                                    uint32_t num_entries,
                                    uint64_t draw_ring_va) {
    if (!out_dw || num_entries == 0u || (num_entries & (num_entries - 1u)) != 0u ||
        num_entries < kMeshTaskRingMinEntries || num_entries > kMeshTaskRingMaxEntries) {
        return false;
    }
    if (draw_ring_va == 0ull || (draw_ring_va & 0xFFull) != 0ull) {
        return false;
    }
    out_dw[0] = num_entries; /* write_ptr lo */
    out_dw[1] = 0u;          /* write_ptr hi */
    out_dw[2] = num_entries; /* read_ptr lo */
    out_dw[3] = 0u;          /* read_ptr hi */
    out_dw[4] = num_entries; /* dealloc_ptr lo */
    out_dw[5] = 0u;          /* dealloc_ptr hi */
    out_dw[6] = num_entries; /* num_entries */
    out_dw[7] = static_cast<uint32_t>(draw_ring_va & 0xFFFFFFFFull);
    out_dw[8] = static_cast<uint32_t>(draw_ring_va >> 32);
    return true;
}

/* ---- GFX12 ACE PM4 Packet Emitters & Validator ---- */

inline bool is_canonical_va48(uint64_t va) {
    const uint64_t top = va >> 47;
    return top == 0ull || top == 0x1FFFFull;
}

inline uint32_t make_ace_pkt3_hdr(uint32_t op, uint32_t count_minus1, bool is_ace) {
    return (3u << 30) | ((count_minus1 & 0x3FFFu) << 16) | ((op & 0xFFu) << 8) |
           (is_ace ? (1u << 1) : 0u);
}

inline bool emit_task_state_init_pm4(uint32_t *buf,
                                     uint32_t cap_dw,
                                     uint32_t &len_dw,
                                     uint64_t ctrlbuf_va,
                                     bool is_ace,
                                     std::string &out_error) {
    if (!buf || cap_dw < len_dw || cap_dw - len_dw < 3u) {
        out_error = "IB overflow emitting DISPATCH_TASK_STATE_INIT";
        return false;
    }
    if (ctrlbuf_va == 0ull || !is_canonical_va48(ctrlbuf_va) || (ctrlbuf_va & 0xFFull) != 0ull) {
        out_error = "DISPATCH_TASK_STATE_INIT requires canonical 256B-aligned control buffer VA";
        return false;
    }
    buf[len_dw++] = make_ace_pkt3_hdr(kPm4OpDispatchTaskStateInit, 1u, is_ace);
    buf[len_dw++] = static_cast<uint32_t>(ctrlbuf_va & 0xFFFFFF00ull);
    buf[len_dw++] = static_cast<uint32_t>(ctrlbuf_va >> 32);
    return true;
}

struct TaskDirectAceDesc {
    uint32_t x                    = 0u;
    uint32_t y                    = 0u;
    uint32_t z                    = 0u;
    uint32_t ring_entry_user_sgpr = kTaskUserSgprRingEntry;
    bool     wave32               = true;
};

inline bool emit_dispatch_taskmesh_direct_ace_pm4(uint32_t *buf,
                                                  uint32_t cap_dw,
                                                  uint32_t &len_dw,
                                                  const TaskDirectAceDesc &desc,
                                                  std::string &out_error) {
    if (!buf || cap_dw < len_dw || cap_dw - len_dw < 6u) {
        out_error = "IB overflow emitting DISPATCH_TASKMESH_DIRECT_ACE";
        return false;
    }
    if (desc.x == 0u || desc.y == 0u || desc.z == 0u ||
        desc.x > kMeshMaxGridDimAxis || desc.y > kMeshMaxGridDimAxis || desc.z > kMeshMaxGridDimAxis) {
        out_error = "DISPATCH_TASKMESH_DIRECT_ACE grid dimensions out of range";
        return false;
    }
    if (desc.ring_entry_user_sgpr >= GM_NATIVE_COMPUTE_MAX_USER_SGPRS) {
        out_error = "DISPATCH_TASKMESH_DIRECT_ACE ring_entry user SGPR out of range";
        return false;
    }
    const uint32_t ring_entry_reg = gm_native_gfx12_sh_reg_off(
        GM_NATIVE_R_00B900_COMPUTE_USER_DATA_0 + desc.ring_entry_user_sgpr * 4u);
    const uint32_t initiator = kComputeDispatchInitComputeShaderEn |
                               kComputeDispatchInitDisableDispPremptEn |
                               (desc.wave32 ? kComputeDispatchInitCsW32En : 0u);
    buf[len_dw++] = make_ace_pkt3_hdr(kPm4OpDispatchTaskmeshDirectAce, 4u, true);
    buf[len_dw++] = desc.x;
    buf[len_dw++] = desc.y;
    buf[len_dw++] = desc.z;
    buf[len_dw++] = initiator;
    buf[len_dw++] = ring_entry_reg & 0xFFFFu;
    return true;
}

struct TaskIndirectMultiAceDesc {
    uint64_t indirect_data_va     = 0ull;
    uint32_t draw_count           = 1u;
    uint64_t count_buffer_va      = 0ull;
    uint32_t stride_bytes         = kMeshIndirectStructMinStrideBytes;
    uint32_t ring_entry_user_sgpr = kTaskUserSgprRingEntry;
    uint32_t draw_id_user_sgpr    = kTaskUserSgprDrawId;
    uint32_t xyz_dim_user_sgpr    = 0u;
    bool     draw_id_enable       = false;
    bool     xyz_dim_enable       = false;
    bool     count_indirect_en    = false;
    bool     wave32               = true;
};

inline bool emit_dispatch_taskmesh_indirect_multi_ace_pm4(uint32_t *buf,
                                                          uint32_t cap_dw,
                                                          uint32_t &len_dw,
                                                          const TaskIndirectMultiAceDesc &desc,
                                                          std::string &out_error) {
    if (!buf || cap_dw < len_dw || cap_dw - len_dw < 11u) {
        out_error = "IB overflow emitting DISPATCH_TASKMESH_INDIRECT_MULTI_ACE";
        return false;
    }
    if (desc.indirect_data_va == 0ull || !is_canonical_va48(desc.indirect_data_va) ||
        (desc.indirect_data_va & 3ull) != 0ull) {
        out_error = "DISPATCH_TASKMESH_INDIRECT_MULTI_ACE data VA invalid or misaligned";
        return false;
    }
    if (desc.xyz_dim_enable) {
        /* s[6:7] holds num_work_groups VA rather than raw uint32 grid dimensions. */
        out_error = "DISPATCH_TASKMESH_INDIRECT_MULTI_ACE requires xyz_dim_enable=false";
        return false;
    }
    if (desc.count_indirect_en &&
        (desc.count_buffer_va == 0ull || !is_canonical_va48(desc.count_buffer_va) ||
         (desc.count_buffer_va & 3ull) != 0ull)) {
        out_error = "DISPATCH_TASKMESH_INDIRECT_MULTI_ACE count VA invalid or misaligned";
        return false;
    }
    if (desc.draw_count == 0u || desc.draw_count > kMeshIndirectMaxDrawCount ||
        desc.stride_bytes < kMeshIndirectStructMinStrideBytes || (desc.stride_bytes & 3u) != 0u) {
        out_error = "DISPATCH_TASKMESH_INDIRECT_MULTI_ACE draw_count or stride out of range";
        return false;
    }
    if (desc.ring_entry_user_sgpr >= GM_NATIVE_COMPUTE_MAX_USER_SGPRS ||
        (desc.draw_id_enable && desc.draw_id_user_sgpr >= GM_NATIVE_COMPUTE_MAX_USER_SGPRS)) {
        out_error = "DISPATCH_TASKMESH_INDIRECT_MULTI_ACE user SGPR index out of range";
        return false;
    }
    const uint32_t ring_entry_reg = gm_native_gfx12_sh_reg_off(
        GM_NATIVE_R_00B900_COMPUTE_USER_DATA_0 + desc.ring_entry_user_sgpr * 4u);
    const uint32_t draw_id_reg = desc.draw_id_enable
                                     ? gm_native_gfx12_sh_reg_off(
                                           GM_NATIVE_R_00B900_COMPUTE_USER_DATA_0 +
                                           desc.draw_id_user_sgpr * 4u)
                                     : 0u;
    const uint32_t dw3 = (desc.count_indirect_en ? kAd3CountIndirectEn : 0u) |
                         (desc.draw_id_enable ? (kAd3DrawIndexEn | ((draw_id_reg & 0xFFFFu) << 16)) : 0u);
    const uint32_t initiator = kComputeDispatchInitComputeShaderEn |
                               kComputeDispatchInitDisableDispPremptEn |
                               (desc.wave32 ? kComputeDispatchInitCsW32En : 0u);

    buf[len_dw++] = make_ace_pkt3_hdr(kPm4OpDispatchTaskmeshIndirectMultiAce, 9u, true);
    buf[len_dw++] = static_cast<uint32_t>(desc.indirect_data_va & 0xFFFFFFFFull);
    buf[len_dw++] = static_cast<uint32_t>(desc.indirect_data_va >> 32);
    buf[len_dw++] = ring_entry_reg & 0xFFFFu;
    buf[len_dw++] = dw3;
    buf[len_dw++] = 0u; /* XYZ_DIM_REG disabled */
    buf[len_dw++] = desc.draw_count;
    buf[len_dw++] = static_cast<uint32_t>(desc.count_buffer_va & 0xFFFFFFFFull);
    buf[len_dw++] = static_cast<uint32_t>(desc.count_buffer_va >> 32);
    buf[len_dw++] = desc.stride_bytes;
    buf[len_dw++] = initiator;
    return true;
}

inline bool emit_ace_set_sh_reg(uint32_t *buf,
                                uint32_t cap_dw,
                                uint32_t &len_dw,
                                uint32_t byte_addr,
                                const uint32_t *vals,
                                uint32_t n_vals,
                                std::string &out_error) {
    if (!buf || !vals || n_vals == 0u || cap_dw < len_dw || cap_dw - len_dw < (2u + n_vals)) {
        out_error = "IB overflow emitting ACE SET_SH_REG";
        return false;
    }
    if (!gm_native_gfx12_is_sh_reg(byte_addr)) {
        out_error = "ACE SET_SH_REG address out of SH range";
        return false;
    }
    buf[len_dw++] = make_ace_pkt3_hdr(GM_NATIVE_PM4_OP_SET_SH_REG, n_vals, true);
    buf[len_dw++] = gm_native_gfx12_sh_reg_off(byte_addr);
    for (uint32_t i = 0u; i < n_vals; ++i) {
        buf[len_dw++] = vals[i];
    }
    return true;
}

struct TaskAcePm4ValidationResult {
    bool        valid                   = false;
    uint32_t    task_state_init_pkts    = 0u;
    uint32_t    direct_ace_pkts         = 0u;
    uint32_t    indirect_multi_ace_pkts = 0u;
    uint32_t    set_sh_reg_pkts         = 0u;
    std::string error;
};

inline TaskAcePm4ValidationResult validate_taskmesh_ace_pm4(const uint32_t *dwords, uint32_t len_dw) {
    TaskAcePm4ValidationResult res{};
    if (!dwords && len_dw > 0u) {
        res.error = "null ACE PM4 buffer";
        return res;
    }
    uint32_t i = 0u;
    while (i < len_dw) {
        const uint32_t hdr = dwords[i];
        if (hdr == 0xFFFF1000u) {
            ++i;
            continue;
        }
        if ((hdr >> 30) != 3u) {
            res.error = "non-type3 packet in ACE PM4 stream";
            return res;
        }
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t payload_dw = ((hdr >> 16) & 0x3FFFu) + 1u;
        if (i + 1u + payload_dw > len_dw) {
            res.error = "truncated ACE PM4 packet";
            return res;
        }
        const bool is_ace = ((hdr >> 1) & 1u) != 0u;
        const uint32_t *p = dwords + i + 1u;

        switch (op) {
        case kPm4OpDispatchTaskStateInit:
            if (!is_ace || payload_dw != 2u) {
                res.error = "DISPATCH_TASK_STATE_INIT must have SHADER_TYPE=1 and 2 payload dwords";
                return res;
            }
            if ((p[0] & 0xFFu) != 0u || (p[0] == 0u && p[1] == 0u)) {
                res.error = "DISPATCH_TASK_STATE_INIT invalid control buffer VA";
                return res;
            }
            ++res.task_state_init_pkts;
            break;

        case kPm4OpDispatchTaskmeshDirectAce:
            if (!is_ace || payload_dw != 5u) {
                res.error = "DISPATCH_TASKMESH_DIRECT_ACE must have SHADER_TYPE=1 and 5 payload dwords";
                return res;
            }
            if (p[0] == 0u || p[1] == 0u || p[2] == 0u ||
                (p[3] & kComputeDispatchInitComputeShaderEn) == 0u ||
                (p[3] & kComputeDispatchInitDisableDispPremptEn) == 0u ||
                !gm_native_gfx12_is_sh_reg(GM_NATIVE_GFX12_SH_REG_BASE + ((p[4] & 0xFFFFu) << 2))) {
                res.error = "DISPATCH_TASKMESH_DIRECT_ACE invalid grid, initiator, or ring_entry_reg";
                return res;
            }
            ++res.direct_ace_pkts;
            break;

        case kPm4OpDispatchTaskmeshIndirectMultiAce:
            if (!is_ace || payload_dw != 10u) {
                res.error = "DISPATCH_TASKMESH_INDIRECT_MULTI_ACE must have SHADER_TYPE=1 and 10 payload dwords";
                return res;
            }
            if ((p[0] & 3u) != 0u || (p[0] == 0u && p[1] == 0u) ||
                (p[3] & kAd3XyzDimEn) != 0u ||
                p[5] == 0u || p[8] < kMeshIndirectStructMinStrideBytes || (p[8] & 3u) != 0u ||
                (p[9] & kComputeDispatchInitComputeShaderEn) == 0u ||
                (p[9] & kComputeDispatchInitDisableDispPremptEn) == 0u ||
                !gm_native_gfx12_is_sh_reg(GM_NATIVE_GFX12_SH_REG_BASE + ((p[2] & 0xFFFFu) << 2))) {
                res.error = "DISPATCH_TASKMESH_INDIRECT_MULTI_ACE malformed payload";
                return res;
            }
            ++res.indirect_multi_ace_pkts;
            break;

        case GM_NATIVE_PM4_OP_SET_SH_REG:
            if (!is_ace || payload_dw < 2u ||
                !gm_native_gfx12_is_sh_reg(GM_NATIVE_GFX12_SH_REG_BASE + (p[0] << 2))) {
                res.error = "ACE SET_SH_REG invalid header or register offset";
                return res;
            }
            ++res.set_sh_reg_pkts;
            break;

        case GM_NATIVE_PM4_OP_SET_UCONFIG_REG:
            /* Only the border color table. */
            if (payload_dw != 3u || p[0] != ((GM_NATIVE_R_030E00_TA_CS_BC_BASE_ADDR - 0x00030000u) >> 2)) {
                res.error = "ACE SET_UCONFIG_REG names an unexpected register";
                return res;
            }
            break;

        case 0x10u: /* NOP */
            break;

        default:
            res.error = "unexpected opcode in ACE task PM4 stream";
            return res;
        }
        i += 1u + payload_dw;
    }
    res.valid = true;
    return res;
}

/* ---- Gang Submit Lifecycle Helper (Mockable for Offline Tests) ---- */

struct MeshGangSubmitResult {
    int      rc           = 0;
    uint64_t gfx_seqno    = 0ull;
    uint64_t comp_seqno   = 0ull;
    bool     gfx_drained  = true;
    bool     comp_drained = true;
};

/*
 * Submits a paired ACE+GFX gang and guarantees that:
 * 1) If gfx launch fails after comp already launched (comp_seqno != 0), comp_seqno is
 *    still drained so task-ring/IB slots are never recycled prematurely.
 * 2) When wait_for_retire is true, both gfx_seqno and comp_seqno are waited on.
 * 3) gfx_drained / comp_drained honestly reflect whether each launched seqno was
 *    confirmed retired so callers never abort() an IB slot that may still be live.
 */
inline bool run_mesh_gang_submit(
    const std::function<int(uint64_t &out_gfx, uint64_t &out_comp)> &submit_fn,
    const std::function<bool(uint64_t seq, uint64_t timeout_ns)> &wait_fn,
    bool wait_for_retire,
    uint64_t timeout_ns,
    MeshGangSubmitResult &out_res,
    std::string &out_error) {
    out_res = {};
    if (!submit_fn) {
        out_error = "gang submit callback unavailable";
        return false;
    }
    out_res.rc = submit_fn(out_res.gfx_seqno, out_res.comp_seqno);
    if (out_res.rc != 0) {
        if (out_res.comp_seqno != 0ull) {
            out_res.comp_drained = wait_fn ? wait_fn(out_res.comp_seqno, timeout_ns) : false;
        }
        if (out_res.gfx_seqno != 0ull) {
            out_res.gfx_drained = wait_fn ? wait_fn(out_res.gfx_seqno, timeout_ns) : false;
        }
        out_error = "ac_drm_darwin_submit_pm4_gang_timeline failed: " + std::to_string(out_res.rc);
        return false;
    }
    if (out_res.gfx_seqno == 0ull || out_res.comp_seqno == 0ull) {
        if (out_res.comp_seqno != 0ull) {
            out_res.comp_drained = wait_fn ? wait_fn(out_res.comp_seqno, timeout_ns) : false;
        }
        if (out_res.gfx_seqno != 0ull) {
            out_res.gfx_drained = wait_fn ? wait_fn(out_res.gfx_seqno, timeout_ns) : false;
        }
        out_error = "gang submit returned zero gfx or compute seqno";
        return false;
    }
    if (wait_for_retire) {
        if (!wait_fn) {
            out_res.gfx_drained = false;
            out_res.comp_drained = false;
            out_error = "gang retire wait callback unavailable";
            return false;
        }
        /* Wait on both seqnos without short-circuiting so comp_seqno always drains. */
        out_res.gfx_drained = wait_fn(out_res.gfx_seqno, timeout_ns);
        out_res.comp_drained = wait_fn(out_res.comp_seqno, timeout_ns);
        if (!out_res.gfx_drained || !out_res.comp_drained) {
            out_error = "failed waiting for gang gfx/compute seqnos";
            return false;
        }
    }
    return true;
}

} // namespace gm::native::mesh

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_MESH_GANG_PURE_H */
