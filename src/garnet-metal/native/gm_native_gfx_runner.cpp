/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_gfx_runner.cpp - Standalone pure-native GFX12 3D graphics command
 * runner directly over Mesa ac_darwin_* (AMDGPU_HW_IP_GFX / ACD_RING_GFX),
 * gm_native_mem, gm_native_surface, and gm_native_sync.
 */
#include "gm_native_gfx_runner.h"

#ifdef HAVE_AMDGPU_DARWIN
#if __has_include("garnet_mesa_abi_flags.h")
#include "garnet_mesa_abi_flags.h"
#endif
#include "amd/common/ac_descriptors.h"
#include "amd/common/ac_gpu_info.h"
#include "gm_native_gpu_profile.h"
#include "gm_native_gpu_wait.h"
#include "amd/common/ac_linux_drm.h"
#include "amd/common/darwin/ac_darwin_drm.h"
#include "amd/common/darwin/ac_darwin_kext.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace gm::native {

namespace {

[[maybe_unused]] constexpr uint32_t kGfxIbRingSlots = 32u;
[[maybe_unused]] constexpr uint32_t kGfxIbChunkCount = 8u;
[[maybe_unused]] constexpr uint64_t kGfxIbChunkBytes = 64ull * 1024ull; /* 64 KiB per chained IB chunk per ring slot */
[[maybe_unused]] constexpr uint64_t kAcdSeqRingUmq = 1ull << 59; /* Matches ac_darwin_umq.h */
[[maybe_unused]] constexpr uint64_t kGfxShutdownDrainTimeoutNs = 2000000000ull;

#ifdef HAVE_AMDGPU_DARWIN
extern "C" struct acd_kext *ac_drm_darwin_kext(struct ac_drm_device *dev, uint32_t *abi_minor);
extern "C" uint64_t ac_drm_darwin_peek_retired_seqno(struct ac_drm_device *dev, uint32_t hw_ip_type);
#endif

[[maybe_unused]] inline void cpu_full_fence() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_mfence();
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

} // namespace

static bool encode_ace_task_draw_list(const std::vector<NativeGfxDrawCall> &draws,
                                      uint64_t task_ctrlbuf_va,
                                      uint64_t task_scratch_va,
                                      uint32_t task_scratch_tmpring_size,
                                      uint64_t border_color_va,
                                      uint32_t *ace_buf,
                                      uint32_t ace_cap_dw,
                                      uint32_t &out_ace_len_dw,
                                      bool &emitted_init,
                                      bool &emitted_task_scratch,
                                      std::string &out_error) {
    for (const auto &d : draws) {
        if (!d.has_task_shader) {
            continue;
        }
        if (!d.has_mesh_plan || !d.special().mesh_plan.valid || !d.special().mesh_plan.uses_task_stage) {
            out_error = "encode_ace_task_pass: task draw missing valid task MeshDispatchPlan";
            return false;
        }
        if (d.special().task_shader.code_va == 0ull || (d.special().task_shader.code_va & 0xFFull) != 0ull) {
            out_error = "encode_ace_task_pass: task shader code VA missing or unaligned";
            return false;
        }
        if (d.special().task_shader.scratch_bytes_per_wave > 0u) {
            if (task_scratch_tmpring_size == 0u ||
                task_scratch_va == 0ull ||
                (task_scratch_va & (GM_NATIVE_GFX12_SCRATCH_ALIGN_BYTES - 1ull)) != 0ull ||
                !gm_native_va_is_canonical_48(task_scratch_va)) {
                out_error = "encode_ace_task_pass: task scratch VA missing, unaligned, non-canonical, or invalid TMPRING_SIZE";
                return false;
            }
        }
        if (!emitted_init) {
            if (!mesh::emit_task_state_init_pm4(ace_buf, ace_cap_dw, out_ace_len_dw,
                                                task_ctrlbuf_va, true, out_error)) {
                return false;
            }
            /* GFX12 MEC/ACE compute preamble (matches ComputeRunner): enable all SE/CUs,
             * 1D 64-thread interleave, zero START_X/Y/Z and RESTART_X/Y/Z/TT_EN. */
            static constexpr uint32_t kAllSeMask[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
            static constexpr uint32_t kInterleave = GM_NATIVE_COMPUTE_DISPATCH_INTERLEAVE_1D_64;
            static constexpr uint32_t kZero3[3] = {0u, 0u, 0u};
            static constexpr uint32_t kZero4[4] = {0u, 0u, 0u, 0u};
            static constexpr uint32_t kRegComputeRestartX = 0x0000B890u;
            if (!mesh::emit_ace_set_sh_reg(ace_buf, ace_cap_dw, out_ace_len_dw,
                                           GM_NATIVE_R_00B858_COMPUTE_STATIC_THREAD_MGMT_SE0,
                                           kAllSeMask, 2u, out_error) ||
                !mesh::emit_ace_set_sh_reg(ace_buf, ace_cap_dw, out_ace_len_dw,
                                           GM_NATIVE_R_00B864_COMPUTE_STATIC_THREAD_MGMT_SE2,
                                           kAllSeMask, 2u, out_error) ||
                !mesh::emit_ace_set_sh_reg(ace_buf, ace_cap_dw, out_ace_len_dw,
                                           GM_NATIVE_R_00B8BC_COMPUTE_DISPATCH_INTERLEAVE,
                                           &kInterleave, 1u, out_error) ||
                !mesh::emit_ace_set_sh_reg(ace_buf, ace_cap_dw, out_ace_len_dw,
                                           GM_NATIVE_R_00B810_COMPUTE_START_X,
                                           kZero3, 3u, out_error) ||
                !mesh::emit_ace_set_sh_reg(ace_buf, ace_cap_dw, out_ace_len_dw,
                                           kRegComputeRestartX,
                                           kZero4, 4u, out_error)) {
                return false;
            }
            if (border_color_va != 0ull) {
                gm_native_compute_ib_t bc_ib;
                if (!gm_native_ib_init(&bc_ib, ace_buf + out_ace_len_dw, ace_cap_dw - out_ace_len_dw) ||
                    !gm_native_ib_emit_border_colors(&bc_ib, border_color_va)) {
                    out_error = "encode_ace_task_pass: border color table address or IB space";
                    return false;
                }
                out_ace_len_dw += bc_ib.len_dw;
            }
            emitted_init = true;
        }
        if (d.special().task_shader.scratch_bytes_per_wave > 0u && !emitted_task_scratch) {
            const uint32_t scratch_base[2] = {
                static_cast<uint32_t>(task_scratch_va >> 8),
                static_cast<uint32_t>((task_scratch_va >> 40) & 0xFFu),
            };
            if (!mesh::emit_ace_set_sh_reg(ace_buf, ace_cap_dw, out_ace_len_dw,
                                           GM_NATIVE_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO,
                                           scratch_base, 2u, out_error) ||
                !mesh::emit_ace_set_sh_reg(ace_buf, ace_cap_dw, out_ace_len_dw,
                                           GM_NATIVE_R_00B860_COMPUTE_TMPRING_SIZE,
                                           &task_scratch_tmpring_size, 1u, out_error)) {
                return false;
            }
            emitted_task_scratch = true;
        }

        const uint32_t pgm_vals[2] = {
            static_cast<uint32_t>((d.special().task_shader.code_va >> 8) & 0xFFFFFFFFull),
            static_cast<uint32_t>((d.special().task_shader.code_va >> 40) & 0xFFull),
        };
        const uint32_t rsrc12[2] = {d.special().task_shader.rsrc1, d.special().task_shader.rsrc2};
        const uint32_t num_threads[3] = {
            d.special().task_shader.threads_x ? d.special().task_shader.threads_x : 32u,
            d.special().task_shader.threads_y ? d.special().task_shader.threads_y : 1u,
            d.special().task_shader.threads_z ? d.special().task_shader.threads_z : 1u,
        };
        const uint32_t res_limits = 0u;
        if (!mesh::emit_ace_set_sh_reg(ace_buf, ace_cap_dw, out_ace_len_dw,
                                       GM_NATIVE_R_00B830_COMPUTE_PGM_LO, pgm_vals, 2u, out_error) ||
            !mesh::emit_ace_set_sh_reg(ace_buf, ace_cap_dw, out_ace_len_dw,
                                       GM_NATIVE_R_00B848_COMPUTE_PGM_RSRC1, rsrc12, 2u, out_error) ||
            !mesh::emit_ace_set_sh_reg(ace_buf, ace_cap_dw, out_ace_len_dw,
                                       GM_NATIVE_R_00B8A0_COMPUTE_PGM_RSRC3,
                                       &d.special().task_shader.rsrc3, 1u, out_error) ||
            !mesh::emit_ace_set_sh_reg(ace_buf, ace_cap_dw, out_ace_len_dw,
                                       GM_NATIVE_R_00B81C_COMPUTE_NUM_THREAD_X,
                                       num_threads, 3u, out_error) ||
            !mesh::emit_ace_set_sh_reg(ace_buf, ace_cap_dw, out_ace_len_dw,
                                       GM_NATIVE_R_00B854_COMPUTE_RESOURCE_LIMITS,
                                       &res_limits, 1u, out_error)) {
            return false;
        }
        if (!d.special().task_user_data.empty()) {
            const uint32_t ud_count =
                std::min<uint32_t>(static_cast<uint32_t>(d.special().task_user_data.size()),
                                   GM_NATIVE_COMPUTE_MAX_USER_SGPRS);
            if (!mesh::emit_ace_set_sh_reg(ace_buf, ace_cap_dw, out_ace_len_dw,
                                           GM_NATIVE_R_00B900_COMPUTE_USER_DATA_0,
                                           d.special().task_user_data.data(), ud_count, out_error)) {
                return false;
            }
        }

        /* Emit one paired ACE packet per GFX subpass so 2-pass primitive split
         * uses a clean task ring entry for each pass. */
        for (uint32_t pass = 0u; pass < d.special().mesh_plan.split_factor; ++pass) {
            if (d.kind == NativeGfxDrawKind::MeshDirect) {
                mesh::TaskDirectAceDesc ddesc{};
                ddesc.x = d.special().task_grid_dims[0];
                ddesc.y = d.special().task_grid_dims[1];
                ddesc.z = d.special().task_grid_dims[2];
                ddesc.ring_entry_user_sgpr = mesh::kTaskUserSgprRingEntry;
                ddesc.wave32 = d.special().task_shader.wave32;
                if (!mesh::emit_dispatch_taskmesh_direct_ace_pm4(
                        ace_buf, ace_cap_dw, out_ace_len_dw, ddesc, out_error)) {
                    return false;
                }
            } else if (d.kind == NativeGfxDrawKind::MeshIndirect) {
                mesh::TaskIndirectMultiAceDesc idesc = d.special().task_indirect_desc;
                idesc.ring_entry_user_sgpr = mesh::kTaskUserSgprRingEntry;
                idesc.xyz_dim_enable = false;
                idesc.wave32 = d.special().task_shader.wave32;
                if (!mesh::emit_dispatch_taskmesh_indirect_multi_ace_pm4(
                        ace_buf, ace_cap_dw, out_ace_len_dw, idesc, out_error)) {
                    return false;
                }
            } else {
                out_error = "encode_ace_task_pass: task shader requires MeshDirect or MeshIndirect draw";
                return false;
            }
        }
    }
    return true;
}

bool encode_ace_task_pass(const NativeGfxRenderPassSpec &spec,
                          uint64_t task_ctrlbuf_va,
                          uint32_t *ace_buf,
                          uint32_t ace_cap_dw,
                          uint32_t &out_ace_len_dw,
                          std::string &out_error,
                          uint64_t task_scratch_va,
                          uint32_t task_scratch_tmpring_size,
                          uint64_t border_color_va) {
    out_ace_len_dw = 0u;
    if (!ace_buf || ace_cap_dw == 0u) {
        out_error = "encode_ace_task_pass: invalid ACE IB buffer";
        return false;
    }
    bool emitted_init = false;
    bool emitted_task_scratch = false;
    if (!spec.subpasses.empty()) {
        for (const auto &sp : spec.subpasses) {
            if (!encode_ace_task_draw_list(sp.draws, task_ctrlbuf_va,
                                           task_scratch_va, task_scratch_tmpring_size, border_color_va,
                                           ace_buf, ace_cap_dw, out_ace_len_dw,
                                           emitted_init, emitted_task_scratch, out_error)) {
                return false;
            }
        }
    } else if (!encode_ace_task_draw_list(spec.draws, task_ctrlbuf_va,
                                          task_scratch_va, task_scratch_tmpring_size, border_color_va,
                                          ace_buf, ace_cap_dw, out_ace_len_dw,
                                          emitted_init, emitted_task_scratch, out_error)) {
        return false;
    }
    /* GFX12 MEC requires ACE IB length padded to 8-dword alignment with NOP1. */
    if (out_ace_len_dw > 0u) {
        const uint32_t pad = (8u - (out_ace_len_dw & 7u)) & 7u;
        if (out_ace_len_dw + pad > ace_cap_dw) {
            out_error = "encode_ace_task_pass: ACE IB overflow padding to 8-dword alignment";
            return false;
        }
        for (uint32_t p = 0u; p < pad; ++p) {
            ace_buf[out_ace_len_dw++] = GM_NATIVE_PM4_PKT3_NOP1;
        }
    }
    return true;
}

namespace {

struct SubpassView {
    const gm_native_gfx_scissor_t *screen_scissor = nullptr;
    const gm_native_gfx_viewport_t *initial_viewport = nullptr;
    const gm_native_gfx_scissor_t *initial_scissor = nullptr;
    const gm_native_gfx_raster_state_t *initial_raster = nullptr;
    const gm_native_gfx_depth_stencil_state_t *initial_depth_stencil = nullptr;
    const gm_native_gfx_pipeline_state_t *initial_pipeline = nullptr;
    const gm_native_gfx_pso_pm4_chunk_t *initial_baked_pso_pm4 = nullptr;
    const std::vector<gm_native_gfx_color_target_t> *color_targets = nullptr;
    bool has_depth_target = false;
    gm_native_gfx_depth_target_t depth_target = {};
    gm_native_gfx_sample_positions_t sample_positions = {};
    uint32_t bare_sample_count = 0u;
    bool emit_pre_barrier_cb_db_to_tc = false;
    const std::vector<NativeGfxDrawCall> *draws = nullptr;
};

/* True when both lists describe exactly the same surfaces, mips, slices and formats. */
static bool same_color_targets(const std::vector<gm_native_gfx_color_target_t> &a,
                               const std::vector<gm_native_gfx_color_target_t> &b) {
    for (size_t i = 0u; i < std::max(a.size(), b.size()); ++i) {
        const bool ea = i < a.size() && a[i].enabled;
        const bool eb = i < b.size() && b[i].enabled;
        if (ea != eb) return false;
        if (!ea) continue;
        const auto &x = a[i];
        const auto &y = b[i];
        if (x.gpu_va != y.gpu_va || x.format != y.format || x.width != y.width || x.height != y.height ||
            x.linear_pitch_pixels != y.linear_pitch_pixels || x.depth != y.depth ||
            x.resource_type != y.resource_type || x.mip_level != y.mip_level || x.max_mip != y.max_mip ||
            x.slice_start != y.slice_start || x.slice_max != y.slice_max ||
            x.sample_count != y.sample_count || x.swizzle_mode != y.swizzle_mode ||
            x.tile_swizzle != y.tile_swizzle || x.dcc_enable != y.dcc_enable ||
            x.has_dcc_max_compressed_block_size != y.has_dcc_max_compressed_block_size ||
            x.dcc_max_compressed_block_size != y.dcc_max_compressed_block_size)
            return false;
    }
    return true;
}

static bool encode_gfx_subpass(gm_native_gfx_encoder_t &enc,
                               gm_native_hazard_tracker_t &hazard,
                               gm_native_gfx_ib_chain_t &chain,
                               const SubpassView &sp,
                               bool emit_pre_barrier,
                               bool flush_cb,
                               bool flush_db,
                               uint64_t tess_ring_va,
                               const MeshTessRingLayout *tess_rings,
                               uint64_t tile_scratch_va,
                               uint32_t tile_scratch_tmpring,
                               std::string &out_error) {
    if (emit_pre_barrier || sp.emit_pre_barrier_cb_db_to_tc) {
        if (!gm_native_gfx_encoder_end_batch(&enc)) {
            out_error = "IB flush failed before subpass barrier";
            return false;
        }
        /* Flush only the CB/DB outputs the hazard actually touched through the GFX12 PWS TS path. */
        bool cb = flush_cb;
        bool db = flush_db;
        if (sp.emit_pre_barrier_cb_db_to_tc && !emit_pre_barrier) {
            cb = true;
            db = true;
        }
        if (!cb && !db)
            cb = db = true;
        if (!gm_native_gfx_emit_barrier(&chain, GM_NATIVE_BARRIER_L0_COHERENT,
                                        cb, db, false)) {
            out_error = "subpass CB/DB -> TC/L0 barrier emission failed";
            return false;
        }
        const uint64_t saved_elided = hazard.barriers_elided;
        gm_native_hazard_reset(&hazard);
        hazard.barriers_elided = saved_elided;
        enc.pass_ds_state_set = false;
    }

    if (sp.screen_scissor->width > 0u && sp.screen_scissor->height > 0u) {
        if (!gm_native_gfx_encoder_set_screen_scissor(&enc, sp.screen_scissor)) {
            out_error = "set_screen_scissor failed";
            return false;
        }
    }

    if (!gm_native_gfx_encoder_set_color_targets(
            &enc,
            sp.color_targets->empty() ? nullptr : sp.color_targets->data(),
            static_cast<uint32_t>(sp.color_targets->size()))) {
        out_error = "set_color_targets failed";
        return false;
    }

    if (sp.has_depth_target) {
        if (!gm_native_gfx_encoder_set_depth_target(&enc, &sp.depth_target)) {
            out_error = "set_depth_target failed";
            return false;
        }
    } else {
        if (!gm_native_gfx_encoder_set_depth_target(&enc, nullptr)) {
            out_error = "clear depth target failed";
            return false;
        }
    }

    uint32_t max_samples = std::max(sp.bare_sample_count, 1u);
    for (const auto &ct : *sp.color_targets) {
        if (ct.enabled && ct.sample_count > max_samples) {
            max_samples = ct.sample_count;
        }
    }
    if (sp.has_depth_target && sp.depth_target.sample_count > max_samples) {
        max_samples = sp.depth_target.sample_count;
    }
    if (!gm_native_gfx_encoder_set_msaa_state_ex(&enc, max_samples, &sp.sample_positions)) {
        out_error = "set_msaa_state failed";
        return false;
    }

    if (!gm_native_gfx_encoder_set_viewport(&enc, 0u, sp.initial_viewport)) {
        out_error = "set_viewport failed";
        return false;
    }
    if (!gm_native_gfx_encoder_set_scissor(&enc, 0u, sp.initial_scissor)) {
        out_error = "set_scissor failed";
        return false;
    }
    if (!gm_native_gfx_encoder_set_raster_state(&enc, sp.initial_raster)) {
        out_error = "set_raster_state failed";
        return false;
    }
    if (!gm_native_gfx_encoder_set_depth_stencil_state(&enc, sp.initial_depth_stencil)) {
        out_error = "set_depth_stencil_state failed";
        return false;
    }
    if (sp.initial_baked_pso_pm4 != nullptr && sp.initial_baked_pso_pm4->valid) {
        if (!gm_native_gfx_encoder_bind_baked_pipeline(&enc, sp.initial_pipeline,
                                                       sp.initial_baked_pso_pm4)) {
            out_error = "bind_baked_pipeline failed";
            return false;
        }
    } else if (sp.initial_pipeline->gs_code_va != 0ull) {
        if (!gm_native_gfx_encoder_set_pipeline(&enc, sp.initial_pipeline)) {
            out_error = "set_pipeline failed";
            return false;
        }
    }

    uint32_t cur_rt_slice_offset = 0u;
    const std::vector<gm_native_gfx_color_target_t> *cur_color_targets = sp.color_targets;
    for (const auto &d : *sp.draws) {
        if (d.kind == NativeGfxDrawKind::TimestampSample) {
            if (!gm_native_gfx_emit_timestamp_sample_ex(
                    &chain, d.timestamp.dst_gpu_va, d.timestamp.with_barrier,
                    d.timestamp.inv_l2, d.timestamp.vs_partial_flush)) {
                out_error = "in-IB GFX timestamp RELEASE_MEM failed (invalid VA or IB overflow)";
                return false;
            }
            continue;
        }
        if (d.kind == NativeGfxDrawKind::OcclusionBegin) {
            if (!gm_native_gfx_emit_set_ctx_reg(
                    &chain, GM_NATIVE_R_028060_DB_COUNT_CONTROL,
                    GM_NATIVE_DB_COUNT_CONTROL_GFX12_OCCLUSION_ON) ||
                !gm_native_gfx_emit_zpass_done(&chain, d.occlusion_va)) {
                out_error = "in-IB GFX occlusion begin failed (invalid VA or IB overflow)";
                return false;
            }
            continue;
        }
        if (d.kind == NativeGfxDrawKind::OcclusionEnd) {
            if (!gm_native_gfx_emit_zpass_done(&chain, d.occlusion_va + 8ull) ||
                !gm_native_gfx_emit_set_ctx_reg(&chain, GM_NATIVE_R_028060_DB_COUNT_CONTROL, 0u)) {
                out_error = "in-IB GFX occlusion end failed (invalid VA or IB overflow)";
                return false;
            }
            continue;
        }
        if (d.kind == NativeGfxDrawKind::TileDispatch) {
            if (!d.has_tile_dispatch || !d.special().tile_plan.valid ||
                d.special().tile_plan.code_va == 0ull || (d.special().tile_plan.code_va & 0xFFull) != 0ull ||
                !gm_native_va_is_canonical_48(d.special().tile_plan.code_va)) {
                out_error = "tile dispatch missing valid TilePipelinePlan or aligned canonical code VA";
                return false;
            }
            const bool need_tile_scratch = (d.special().tile_plan.scratch_bytes_per_wave > 0u);
            if (need_tile_scratch &&
                (tile_scratch_va == 0ull || (tile_scratch_va & 0xFFull) != 0ull ||
                 !gm_native_va_is_canonical_48(tile_scratch_va) || tile_scratch_tmpring == 0u)) {
                out_error = "tile dispatch requires scratch memory but scratch VA or COMPUTE_TMPRING_SIZE is missing";
                return false;
            }
            if (!gm_native_gfx_encoder_end_batch(&enc)) {
                out_error = "IB flush failed before tile dispatch";
                return false;
            }
            /* Flush CB/DB outputs before compute-on-GFX tile shader reads imageblock/targets. */
            if (!gm_native_gfx_emit_barrier(&chain, GM_NATIVE_BARRIER_L0_COHERENT,
                                            true, true, false)) {
                out_error = "pre-tile CB/DB -> L0 barrier emission failed";
                return false;
            }
            gm_native_hazard_on_barrier(&hazard, GM_NATIVE_HAZARD_L0_COHERENT);
            /* Reserve full tile dispatch footprint up front so chunk splitting happens
             * cleanly and the trailing GM_NATIVE_GFX_IB_CHAIN_DWORDS chain slot stays intact. */
            constexpr uint32_t kMaxTileDispatchDwords = 192u;
            if (!gm_native_gfx_ib_reserve(&chain, kMaxTileDispatchDwords)) {
                out_error = "IB chain exhausted reserving space for tile dispatch";
                return false;
            }
            if (chain.active_chunk >= chain.chunk_count) {
                out_error = "IB chain exhausted before tile dispatch";
                return false;
            }
            gm_native_gfx_ib_chunk_t *chk = &chain.chunks[chain.active_chunk];
            const uint32_t usable_cap =
                (chk->cap_dw > GM_NATIVE_GFX_IB_CHAIN_DWORDS)
                    ? (chk->cap_dw - GM_NATIVE_GFX_IB_CHAIN_DWORDS)
                    : 0u;
            if (!chk->buf || chk->len_dw >= usable_cap) {
                out_error = "IB chunk full before tile dispatch (chain tail protected)";
                return false;
            }
            gm_native_compute_ib_t cib{};
            gm_native_ib_init(&cib, chk->buf + chk->len_dw, usable_cap - chk->len_dw);
            if (!gm_native_gfx_emit_compute_preamble(&cib)) {
                out_error = "tile compute preamble overflowed IB";
                return false;
            }
            if (need_tile_scratch) {
                if (!gm_native_ib_reserve(&cib, 7u)) {
                    out_error = "tile compute scratch register emission overflowed IB";
                    return false;
                }
                const uint32_t sbase[2] = {
                    static_cast<uint32_t>(tile_scratch_va >> 8),
                    static_cast<uint32_t>((tile_scratch_va >> 40) & 0xFFu),
                };
                gm_native_ib_emit_sh_seq(&cib, GM_NATIVE_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO,
                                         sbase, 2u);
                gm_native_ib_emit_sh_seq(&cib, GM_NATIVE_R_00B860_COMPUTE_TMPRING_SIZE,
                                         &tile_scratch_tmpring, 1u);
            }
            /* Pass nullptr hazard tracker and clear require_imageblock_barrier so
             * emit_tile_dispatch_pm4 never emits MEC-format ACQUIRE_MEM into GFX IB. */
            gm_native_compute_encoder_t cenc{};
            gm_native_encoder_init(&cenc, &cib, nullptr);
            TileDispatchRequest tile_req_gfx = d.special().tile_req;
            tile_req_gfx.require_imageblock_barrier = false;
            TileDispatchResult tres{};
            std::string terr;
            if (emit_tile_dispatch_pm4(&cenc, d.special().tile_plan, tile_req_gfx, tres, &terr) != TileStatus::Ok) {
                out_error = terr.empty() ? "emit_tile_dispatch_pm4 failed" : terr;
                return false;
            }
            chk->len_dw += cib.len_dw;
            /* GFX-ring post-tile sync: CS_PARTIAL_FLUSH + GFX-format ACQUIRE_MEM (L0 coherent). */
            if (!gm_native_gfx_emit_event_write(&chain, GM_NATIVE_EVENT_CS_PARTIAL_FLUSH, 4u) ||
                !gm_native_gfx_emit_barrier(&chain, GM_NATIVE_BARRIER_L0_COHERENT, false, false, false)) {
                out_error = "post-tile CS_PARTIAL_FLUSH + GFX L0 barrier emission failed";
                return false;
            }
            gm_native_hazard_on_barrier(&hazard, GM_NATIVE_HAZARD_L0_COHERENT);
            gm_native_gfx_encoder_reset_shadow(&enc);
            continue;
        }
        if (d.has_viewport && !gm_native_gfx_encoder_set_viewport(&enc, 0u, &d.viewport)) {
            out_error = "per-draw set_viewport failed";
            return false;
        }
        if (d.has_scissor && !gm_native_gfx_encoder_set_scissor(&enc, 0u, &d.scissor)) {
            out_error = "per-draw set_scissor failed";
            return false;
        }
        for (size_t vi = 0u; vi < d.more_viewports.size(); ++vi) {
            if (!gm_native_gfx_encoder_set_viewport(&enc, static_cast<uint32_t>(vi + 1u), &d.more_viewports[vi]) ||
                !gm_native_gfx_encoder_set_scissor(&enc, static_cast<uint32_t>(vi + 1u), &d.more_scissors[vi])) {
                out_error = "per-draw viewport array failed";
                return false;
            }
        }
        const uint32_t target_slice_off = d.has_rt_slice_offset ? d.rt_slice_offset : 0u;
        if (target_slice_off != cur_rt_slice_offset) {
            if (cur_color_targets) {
                for (uint32_t ci = 0u; ci < static_cast<uint32_t>(cur_color_targets->size()); ++ci) {
                    const auto &rt = (*cur_color_targets)[ci];
                    if (!rt.enabled) continue;
                    if (target_slice_off > UINT32_MAX - rt.slice_start ||
                        rt.slice_start + target_slice_off > rt.slice_max) {
                        out_error = "per-draw color renderTargetArrayIndexOffset out of bounds";
                        return false;
                    }
                    const uint32_t new_start = rt.slice_start + target_slice_off;
                    const uint32_t view = (new_start & 0x3FFFu) | ((rt.slice_max & 0x3FFFu) << 14);
                    if (!gm_native_gfx_set_ctx_reg(
                            &enc,
                            GM_NATIVE_R_CB_COLOR0_VIEW + ci * GM_NATIVE_CB_COLOR_BLOCK_STRIDE,
                            view)) {
                        out_error = "per-draw CB_COLOR_VIEW emission failed";
                        return false;
                    }
                }
            }
            if (sp.has_depth_target) {
                if (target_slice_off > UINT32_MAX - sp.depth_target.slice_start ||
                    sp.depth_target.slice_start + target_slice_off > sp.depth_target.slice_max) {
                    out_error = "per-draw depth renderTargetArrayIndexOffset out of bounds";
                    return false;
                }
                const uint32_t new_start = sp.depth_target.slice_start + target_slice_off;
                const uint32_t depth_view =
                    (new_start & 0x3FFFu) | ((sp.depth_target.slice_max & 0x3FFFu) << 16);
                if (!gm_native_gfx_set_ctx_reg(
                        &enc, GM_NATIVE_R_028004_DB_DEPTH_VIEW, depth_view)) {
                    out_error = "per-draw DB_DEPTH_VIEW emission failed";
                    return false;
                }
            }
            cur_rt_slice_offset = target_slice_off;
        }
        if (d.has_raster && !gm_native_gfx_encoder_set_raster_state(&enc, &d.raster)) {
            out_error = "per-draw set_raster_state failed";
            return false;
        }
        if (d.has_depth_stencil &&
            !gm_native_gfx_encoder_set_depth_stencil_state(&enc, &d.depth_stencil)) {
            out_error = "per-draw set_depth_stencil_state failed";
            return false;
        }
        if (d.has_pipeline) {
            const bool pipe_ok = (d.baked_pso_pm4 != nullptr && d.baked_pso_pm4->valid)
                                     ? gm_native_gfx_encoder_bind_baked_pipeline(
                                           &enc, &d.pipeline, d.baked_pso_pm4)
                                     : gm_native_gfx_encoder_set_pipeline(&enc, &d.pipeline);
            if (!pipe_ok) {
                out_error = "per-draw set_pipeline failed";
                return false;
            }
        }
        if (d.has_color_blends &&
            !gm_native_gfx_encoder_set_blend_states(&enc, d.color_blends, enc.pass_color_enable_mask)) {
            out_error = "per-draw set_blend_states failed";
            return false;
        }
        if (d.has_blend_constants &&
            !gm_native_gfx_encoder_set_blend_constants(&enc,
                                                       d.blend_constants[0],
                                                       d.blend_constants[1],
                                                       d.blend_constants[2],
                                                       d.blend_constants[3])) {
            out_error = "per-draw set_blend_constants failed";
            return false;
        }
        if (!d.gs_user_data.empty() &&
            !gm_native_gfx_encoder_set_user_data_gs(&enc, d.gs_user_start,
                                                    d.gs_user_data.data(),
                                                    static_cast<uint32_t>(d.gs_user_data.size()))) {
            out_error = "per-draw set_user_data_gs failed";
            return false;
        }
        if (!d.ps_user_data.empty() &&
            !gm_native_gfx_encoder_set_user_data_ps(&enc, d.ps_user_start,
                                                    d.ps_user_data.data(),
                                                    static_cast<uint32_t>(d.ps_user_data.size()))) {
            out_error = "per-draw set_user_data_ps failed";
            return false;
        }

        gm_native_hazard_op_t h_op = {};
        const gm_native_hazard_op_t *h_ptr = nullptr;
        if (d.is_indirect_hazard && d.accesses.empty() &&
            (d.kind == NativeGfxDrawKind::Indirect ||
             d.kind == NativeGfxDrawKind::IndexedIndirect || d.special().tess_indirect_va != 0ull)) {
            if (!gm_native_gfx_emit_barrier(&chain, GM_NATIVE_BARRIER_INDIRECT, true, true, true)) {
                out_error = "indirect draw barrier emission failed";
                return false;
            }
            gm_native_hazard_on_barrier(&hazard, GM_NATIVE_HAZARD_INDIRECT);
        } else if (!d.accesses.empty() || d.is_indirect_hazard) {
            h_op.accesses = d.accesses.empty() ? nullptr : d.accesses.data();
            h_op.count = static_cast<uint32_t>(d.accesses.size());
            h_op.is_indirect_dispatch = d.is_indirect_hazard;
            h_ptr = &h_op;
        }

        /* Points take their size from the shader; radv uses the largest one the registers can hold. */
        const bool indexed_or_auto = d.kind == NativeGfxDrawKind::Auto || d.kind == NativeGfxDrawKind::Indexed ||
                                     d.kind == NativeGfxDrawKind::Indirect ||
                                     d.kind == NativeGfxDrawKind::IndexedIndirect;
        const bool points = indexed_or_auto && d.prim_type == GM_NATIVE_PRIM_POINTLIST;
        const bool lines = indexed_or_auto && (d.prim_type == GM_NATIVE_PRIM_LINELIST ||
                                               d.prim_type == GM_NATIVE_PRIM_LINESTRIP);
        if (!gm_native_gfx_encoder_set_prim_extent(
                &enc, points ? 8191.875f : lines ? (d.has_raster ? d.raster.line_width_px : 8191.875f) : 0.0f)) {
            out_error = "guard band emission failed";
            return false;
        }
        if (d.kind != NativeGfxDrawKind::Barrier && d.kind != NativeGfxDrawKind::ColorTargets &&
            !gm_native_gfx_encoder_emit_binning(&enc)) {
            out_error = "primitive binning state emission failed";
            return false;
        }

        bool ok = false;
        switch (d.kind) {
        case NativeGfxDrawKind::TimestampSample:
        case NativeGfxDrawKind::OcclusionBegin:
        case NativeGfxDrawKind::OcclusionEnd:
        case NativeGfxDrawKind::TileDispatch:
            ok = true;
            break;
        case NativeGfxDrawKind::Barrier: {
            bool has_cb = false;
            if (cur_color_targets) {
                for (const auto &rt : *cur_color_targets) {
                    if (rt.enabled) { has_cb = true; break; }
                }
            }
            const bool flush_cb = d.barrier_flush_cb && has_cb;
            const bool flush_db = d.barrier_flush_db && sp.has_depth_target;
            ok = gm_native_gfx_encoder_end_batch(&enc) &&
                 gm_native_gfx_emit_barrier(&chain, GM_NATIVE_BARRIER_L0_COHERENT,
                                            flush_cb, flush_db, d.barrier_sync_pfp);
            if (ok) {
                const uint64_t elided = hazard.barriers_elided;
                gm_native_hazard_reset(&hazard);
                hazard.barriers_elided = elided;
            }
            break;
        }
        case NativeGfxDrawKind::ColorTargets:
            /* The color cache holds the old bindings until it is flushed (CB-only, no DB/PFP). */
            ok = d.color_targets && gm_native_gfx_encoder_end_batch(&enc) &&
                 gm_native_gfx_emit_barrier(&chain, GM_NATIVE_BARRIER_L0_COHERENT, true, false, false) &&
                 gm_native_gfx_encoder_set_color_targets(&enc, d.color_targets->data(),
                                                         static_cast<uint32_t>(d.color_targets->size()));
            if (ok) {
                const uint64_t elided = hazard.barriers_elided;
                gm_native_hazard_reset(&hazard);
                hazard.barriers_elided = elided;
                cur_color_targets = d.color_targets.get();
                cur_rt_slice_offset = 0u; /* set_color_targets wrote the base views */
            }
            break;
        case NativeGfxDrawKind::ExecuteIcb: {
            NativeGfxIcbExpansion icb{};
            if (!d.icb_prepare || !gm_native_gfx_encoder_flush_pending(&enc) ||
                !d.icb_prepare(enc, icb, out_error)) {
                if (out_error.empty()) out_error = "indirect command buffer expansion failed";
                return false;
            }
            const uint64_t ib_va = icb.ib_va;
            const uint32_t ib_dw = icb.ib_dw;
            ok = true;
            if (ib_dw != 0u) {
                ok = gm_native_gfx_emit_icb_expander(&chain, &icb.expander) &&
                     gm_native_gfx_ib_reserve(&chain, 4u);
                if (ok) {
                    gm_native_gfx_ib_emit_dw(&chain, gm_native_pm4_pkt3_gfx(
                                                         GM_NATIVE_PM4_OP_INDIRECT_BUFFER, 2u));
                    gm_native_gfx_ib_emit_dw(&chain, static_cast<uint32_t>(ib_va));
                    gm_native_gfx_ib_emit_dw(&chain, static_cast<uint32_t>(ib_va >> 32));
                    gm_native_gfx_ib_emit_dw(&chain, ib_dw | GM_NATIVE_IB_CNTL_VALID);
                    gm_native_gfx_ib_active(&chain)->draws_emitted++;
                    chain.total_draws_emitted++;
                }
                /* The expanded commands bound their own state. */
                gm_native_gfx_encoder_reset_shadow(&enc);
            }
            break;
        }
        case NativeGfxDrawKind::Auto:
            ok = gm_native_gfx_encoder_draw_auto(
                &enc, d.prim_type, d.vertex_count, d.instance_count,
                static_cast<uint32_t>(d.base_vertex), d.base_instance, h_ptr);
            break;
        case NativeGfxDrawKind::Indexed:
            ok = gm_native_gfx_encoder_set_prim_restart(&enc, d.prim_restart, d.prim_restart_index) &&
                 gm_native_gfx_encoder_draw_indexed(
                &enc, d.prim_type, d.index_type, d.index_va, d.max_index_count,
                d.index_count, d.instance_count, d.base_vertex, d.base_instance, h_ptr);
            break;
        case NativeGfxDrawKind::Indirect:
            ok = gm_native_gfx_encoder_draw_indirect(
                &enc, d.prim_type, d.indirect_va, d.base_vtx_sh_reg, d.base_inst_sh_reg, h_ptr);
            break;
        case NativeGfxDrawKind::IndexedIndirect:
            ok = gm_native_gfx_encoder_set_prim_restart(&enc, d.prim_restart, d.prim_restart_index) &&
                 gm_native_gfx_encoder_draw_indexed_indirect(
                &enc, d.prim_type, d.index_type, d.index_va, d.max_index_count,
                d.indirect_va, d.base_vtx_sh_reg, d.base_inst_sh_reg, h_ptr);
            break;
        case NativeGfxDrawKind::MeshDirect:
        case NativeGfxDrawKind::MeshIndirect: {
            if (!d.has_mesh_plan || !d.special().mesh_plan.valid) {
                out_error = "mesh draw missing valid MeshDispatchPlan";
                return false;
            }
            if (!gm_native_gfx_encoder_end_batch(&enc)) {
                out_error = "IB flush failed before mesh draw";
                return false;
            }
            std::string merr;
            if (emit_mesh_state_pm4(enc.chain, d.special().mesh_plan, &merr) != MeshTessStatus::Ok) {
                out_error = merr.empty() ? "emit_mesh_state_pm4 failed" : merr;
                return false;
            }
            ok = true;
            for (uint32_t pass = 0u; pass < d.special().mesh_plan.split_factor; ++pass) {
                if (emit_mesh_subpass_state_pm4(enc.chain, d.special().mesh_plan, pass, &merr) != MeshTessStatus::Ok) {
                    out_error = merr.empty() ? "emit_mesh_subpass_state_pm4 failed" : merr;
                    return false;
                }
                if (pass == 1u && d.has_mesh_pass1_pipeline && d.special().mesh_pass1_pipeline.gs_code_va != 0ull) {
                    const auto &p1 = d.special().mesh_pass1_pipeline;
                    const uint32_t gs_pgm_hi = static_cast<uint32_t>((p1.gs_code_va >> 40) & 0xFFu);
                    const uint32_t gs_pgm_lo = static_cast<uint32_t>((p1.gs_code_va >> 8) & 0xFFFFFFFFu);
                    const uint32_t gs_rsrc4 = p1.gs_rsrc4 ? p1.gs_rsrc4 : ((127u << 16) | (1u << 11) | 0x3FFu);
                    if (!gm_native_gfx_emit_set_sh_reg(enc.chain, GM_NATIVE_R_00B218_SPI_SHADER_PGM_HI_ES, gs_pgm_hi) ||
                        (p1.gs_rsrc3 != 0u &&
                         !gm_native_gfx_emit_set_sh_reg(enc.chain, GM_NATIVE_R_00B21C_SPI_SHADER_PGM_RSRC3_GS, p1.gs_rsrc3)) ||
                        !gm_native_gfx_emit_set_sh_reg(enc.chain, GM_NATIVE_R_00B220_SPI_SHADER_PGM_RSRC4_GS, gs_rsrc4) ||
                        !gm_native_gfx_emit_set_sh_reg(enc.chain, GM_NATIVE_R_00B224_SPI_SHADER_PGM_LO_ES, gs_pgm_lo) ||
                        !gm_native_gfx_emit_set_sh_reg(enc.chain, GM_NATIVE_R_00B228_SPI_SHADER_PGM_RSRC1_GS, p1.gs_rsrc1) ||
                        !gm_native_gfx_emit_set_sh_reg(enc.chain, GM_NATIVE_R_00B22C_SPI_SHADER_PGM_RSRC2_GS, p1.gs_rsrc2)) {
                        out_error = "IB overflow switching mesh pass-1 shader";
                        return false;
                    }
                    if (p1.ps_code_va != 0ull) {
                        const uint32_t ps_pgm_lo = static_cast<uint32_t>((p1.ps_code_va >> 8) & 0xFFFFFFFFu);
                        const uint32_t ps_pgm_hi = static_cast<uint32_t>((p1.ps_code_va >> 40) & 0xFFu);
                        const uint32_t ps_rsrc4 = p1.ps_rsrc4 ? p1.ps_rsrc4 : ((1u << 10) | 0x3FFu);
                        if ((p1.ps_rsrc3 != 0u &&
                             !gm_native_gfx_emit_set_sh_reg(enc.chain, GM_NATIVE_R_00B018_SPI_SHADER_PGM_RSRC3_PS, p1.ps_rsrc3)) ||
                            !gm_native_gfx_emit_set_sh_reg(enc.chain, GM_NATIVE_R_00B01C_SPI_SHADER_PGM_RSRC4_PS, ps_rsrc4) ||
                            !gm_native_gfx_emit_set_sh_reg(enc.chain, GM_NATIVE_R_00B020_SPI_SHADER_PGM_LO_PS, ps_pgm_lo) ||
                            !gm_native_gfx_emit_set_sh_reg(enc.chain, GM_NATIVE_R_00B024_SPI_SHADER_PGM_HI_PS, ps_pgm_hi) ||
                            !gm_native_gfx_emit_set_sh_reg(enc.chain, GM_NATIVE_R_00B028_SPI_SHADER_PGM_RSRC1_PS, p1.ps_rsrc1) ||
                            !gm_native_gfx_emit_set_sh_reg(enc.chain, GM_NATIVE_R_00B02C_SPI_SHADER_PGM_RSRC2_PS, p1.ps_rsrc2) ||
                            !gm_native_gfx_emit_set_sh_reg(enc.chain, GM_NATIVE_R_00B0C4_SPI_SHADER_GS_OUT_CONFIG_PS, p1.spi_gs_out_config_ps)) {
                            out_error = "IB overflow switching mesh pass-1 PS shader";
                            return false;
                        }
                        uint32_t ps_in_cntl = p1.spi_ps_in_control;
                        if (p1.ps_wave32) ps_in_cntl |= (1u << 15);
                        if (!gm_native_gfx_emit_set_ctx_reg(enc.chain, GM_NATIVE_R_028640_SPI_PS_IN_CONTROL, ps_in_cntl) ||
                            !gm_native_gfx_emit_set_ctx_reg(enc.chain, GM_NATIVE_R_02865C_SPI_PS_INPUT_ENA, p1.spi_ps_input_ena) ||
                            !gm_native_gfx_emit_set_ctx_reg(enc.chain, GM_NATIVE_R_028660_SPI_PS_INPUT_ADDR, p1.spi_ps_input_addr)) {
                            out_error = "IB overflow switching mesh pass-1 PS input state";
                            return false;
                        }
                        if (p1.num_ps_inputs > 0u &&
                            !gm_native_gfx_emit_set_ctx_reg_seq(enc.chain, GM_NATIVE_R_028664_SPI_PS_INPUT_CNTL_0,
                                                                p1.spi_ps_input_cntl,
                                                                std::min<uint32_t>(p1.num_ps_inputs, 32u))) {
                            out_error = "IB overflow switching mesh pass-1 PS input cntl";
                            return false;
                        }
                    }
                }
                MeshTessStatus dst_st = MeshTessStatus::Ok;
                if (d.has_task_shader && d.special().mesh_plan.uses_task_stage) {
                    MeshTaskGfxDispatchDesc gdesc{};
                    gdesc.ring_entry_user_sgpr = mesh::kMeshTaskRingEntryUserSgpr;
                    gdesc.xyz_dim_user_sgpr = 0u;
                    gdesc.disable_xyz_dim = true;
                    dst_st = emit_dispatch_taskmesh_gfx_pass_pm4(enc.chain, d.special().mesh_plan, pass, gdesc, &merr);
                } else if (d.kind == NativeGfxDrawKind::MeshDirect) {
                    dst_st = emit_dispatch_mesh_direct_pass_pm4(enc.chain, d.special().mesh_plan, pass, &merr);
                } else {
                    dst_st = emit_dispatch_mesh_indirect_multi_pass_pm4(enc.chain, d.special().mesh_plan, pass,
                                                                          d.special().mesh_indirect_desc, &merr);
                }
                if (dst_st != MeshTessStatus::Ok) {
                    out_error = merr.empty() ? "mesh draw packet emission failed" : merr;
                    ok = false;
                    break;
                }
            }
            gm_native_gfx_encoder_reset_shadow(&enc);
            break;
        }
        case NativeGfxDrawKind::TessPatches:
        case NativeGfxDrawKind::TessIndexedPatches: {
            if (!d.has_tess_config || !d.special().tess_regs.valid) {
                out_error = "tess patch draw missing valid TessEncodedRegs";
                return false;
            }
            /* Strictly forbid HS_EN=1 with null/misaligned/non-canonical LS+HS shader PC. */
            if (d.special().hs_code_va == 0ull || (d.special().hs_code_va & 0xFFull) != 0ull ||
                !gm_native_va_is_canonical_48(d.special().hs_code_va)) {
                out_error = "tess patch draw requires non-zero 256B-aligned canonical hs_code_va";
                return false;
            }
            if (d.special().hs_ring_offsets_va != 0ull && !gm_native_va_is_canonical_48(d.special().hs_ring_offsets_va)) {
                out_error = "tess patch draw hs_ring_offsets_va is non-canonical";
                return false;
            }
            if (!tess_rings || !tess_rings->valid || tess_ring_va == 0ull ||
                !gm_native_va_is_canonical_48(tess_ring_va) ||
                (tess_ring_va & (kTessRingBaseAlignBytes - 1ull)) != 0ull) {
                out_error = "tess patch draw missing valid 256B-aligned canonical tess factor ring VA";
                return false;
            }
            if (d.special().tess_factor_va == 0ull ||
                (d.special().tess_factor_va & 3ull) != 0ull || !gm_native_va_is_canonical_48(d.special().tess_factor_va)) {
                out_error = "tessFactorBuffer VA must be non-zero, 4-byte aligned, and canonical 48-bit";
                return false;
            }
            if (d.special().tess_cp_count == 0u || d.special().tess_cp_count > kTessMaxControlPoints ||
                (d.special().tess_indirect_va == 0ull &&
                 (d.special().tess_patch_count == 0u || d.instance_count == 0u))) {
                out_error = "tess patch draw control points, patch count, or instance count invalid";
                return false;
            }
            const uint64_t total_verts =
                static_cast<uint64_t>(d.special().tess_patch_count) * static_cast<uint64_t>(d.special().tess_cp_count);
            if (d.special().tess_indirect_va == 0ull && (total_verts == 0ull || total_verts > UINT32_MAX)) {
                out_error = "tess patch draw vertex count overflow";
                return false;
            }
            if (!gm_native_gfx_encoder_end_batch(&enc)) {
                out_error = "IB flush failed before tess patch draw";
                return false;
            }
            /* Emit GFX12 merged LS+HS program registers verified against Mesa gfx12.json:
             * R_00B410/B414 = ring_offsets_va, R_00B41C..B420 = RSRC3/4,
             * R_00B424 (PGM_LO_LS) = hs_code_va >> 8, R_00B428/B42C = RSRC1/2. */
            if (d.special().hs_ring_offsets_va != 0ull) {
                const uint32_t hs_ring[2] = {
                    static_cast<uint32_t>(d.special().hs_ring_offsets_va & 0xFFFFFFFFu),
                    static_cast<uint32_t>(d.special().hs_ring_offsets_va >> 32),
                };
                if (!gm_native_gfx_emit_set_sh_reg_seq(enc.chain, GM_NATIVE_R_00B410_SPI_SHADER_PGM_LO_HS,
                                                       hs_ring, 2u)) {
                    out_error = "IB overflow emitting SPI_SHADER_PGM_LO_HS/HI_HS";
                    return false;
                }
            }
            const uint32_t hs_rsrc3 = d.special().hs_rsrc3 ? d.special().hs_rsrc3 : 0xFFFFFFFFu;
            const uint32_t hs_rsrc4 = d.special().hs_rsrc4 ? d.special().hs_rsrc4 : ((1u << 10) | 0x3FFu);
            const uint32_t hs_pgm_seq[6] = {
                static_cast<uint32_t>((d.special().hs_code_va >> 40) & 0xFFu), /* 0xB418 PGM_HI_LS */
                hs_rsrc3,                                            /* 0xB41C RSRC3_HS */
                hs_rsrc4,                                            /* 0xB420 RSRC4_HS */
                static_cast<uint32_t>((d.special().hs_code_va >> 8) & 0xFFFFFFFFu), /* 0xB424 PGM_LO_LS */
                d.special().hs_rsrc1,                                          /* 0xB428 RSRC1_HS */
                d.special().hs_rsrc2,                                          /* 0xB42C RSRC2_HS */
            };
            if (!gm_native_gfx_emit_set_sh_reg_seq(enc.chain, GM_NATIVE_R_00B418_SPI_SHADER_PGM_HI_LS,
                                                   hs_pgm_seq, 6u)) {
                out_error = "IB overflow emitting GFX12 merged LS+HS shader registers";
                return false;
            }
            if (!d.special().hs_user_data.empty()) {
                if (d.special().hs_user_data.size() > 32u ||
                    !gm_native_gfx_emit_set_sh_reg_seq(enc.chain, GM_NATIVE_R_00B430_SPI_SHADER_USER_DATA_HS_0,
                                                       d.special().hs_user_data.data(),
                                                       static_cast<uint32_t>(d.special().hs_user_data.size()))) {
                    out_error = "HS user SGPR emit failed or exceeds 32 SGPRs";
                    return false;
                }
            }
            std::string terr;
            if (emit_tess_ring_setup_pm4(enc.chain, *tess_rings, tess_ring_va, &terr) != MeshTessStatus::Ok ||
                emit_tess_pipeline_pm4(enc.chain, d.special().tess_regs, &terr) != MeshTessStatus::Ok) {
                out_error = terr.empty() ? "tess ring/pipeline PM4 emission failed" : terr;
                return false;
            }
            const uint32_t patch_prim =
                GM_NATIVE_PRIM_PATCH | ((d.special().tess_cp_count & 0x3Fu) << 6u);
            /* HS user SGPR 11/12 are unused; they take the CP's base vertex/instance writes. */
            constexpr uint32_t kHsUser = GM_NATIVE_R_00B430_SPI_SHADER_USER_DATA_HS_0;
            if (d.special().tess_indirect_va != 0ull) {
                /* The shader's patch base (SGPR 9) is only known on the GPU. */
                if (!gm_native_gfx_ib_reserve(enc.chain, 6u)) {
                    out_error = "IB overflow emitting tess patch base";
                    return false;
                }
                const uint64_t src = d.special().tess_indirect_va + 5u * 4u;
                gm_native_gfx_ib_emit_dw(enc.chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_COPY_DATA, 4u));
                gm_native_gfx_ib_emit_dw(enc.chain, 2u /* src: GL2 */ | (1u << 20) /* WR_CONFIRM */);
                gm_native_gfx_ib_emit_dw(enc.chain, static_cast<uint32_t>(src));
                gm_native_gfx_ib_emit_dw(enc.chain, static_cast<uint32_t>(src >> 32));
                gm_native_gfx_ib_emit_dw(enc.chain, (kHsUser + 9u * 4u) >> 2);
                gm_native_gfx_ib_emit_dw(enc.chain, 0u);
                ok = d.kind == NativeGfxDrawKind::TessPatches
                         ? gm_native_gfx_encoder_draw_indirect(&enc, patch_prim, d.special().tess_indirect_va,
                                                               kHsUser + 44u, kHsUser + 48u, h_ptr)
                         : gm_native_gfx_encoder_draw_indexed_indirect(
                               &enc, patch_prim, d.index_type, d.index_va, d.max_index_count,
                               d.special().tess_indirect_va, kHsUser + 44u, kHsUser + 48u, h_ptr);
            } else if (d.kind == NativeGfxDrawKind::TessPatches) {
                const uint64_t start_vtx =
                    static_cast<uint64_t>(d.special().tess_patch_start) * static_cast<uint64_t>(d.special().tess_cp_count);
                if (start_vtx > UINT32_MAX) {
                    out_error = "tess patch draw start vertex offset overflow";
                    return false;
                }
                ok = gm_native_gfx_encoder_draw_auto(
                    &enc, patch_prim,
                    static_cast<uint32_t>(total_verts), d.instance_count,
                    static_cast<uint32_t>(start_vtx),
                    d.base_instance, h_ptr);
            } else {
                const uint64_t idx_align = (d.index_type == GM_NATIVE_INDEX_TYPE_U32) ? 3ull : 1ull;
                if (d.index_va == 0ull || (d.index_va & idx_align) != 0ull || d.index_count == 0u) {
                    out_error = "indexed tess patch draw has invalid index buffer VA, alignment, or count";
                    return false;
                }
                ok = gm_native_gfx_encoder_draw_indexed(
                    &enc, patch_prim, d.index_type, d.index_va, d.max_index_count,
                    d.index_count, d.instance_count, d.base_vertex, d.base_instance, h_ptr);
            }
            gm_native_gfx_encoder_reset_shadow(&enc);
            break;
        }
        }
        if (!ok) {
            out_error = "draw packet emission failed (or IB chain exhausted)";
            return false;
        }
    }
    return true;
}

} // namespace

bool encode_gfx_render_pass(const NativeGfxRenderPassSpec &spec,
                            const gm_native_gfx12_preamble_config_t *preamble_cfg,
                            gm_native_gfx_ib_chain_t &chain,
                            NativeGfxSubmitResult &out_result,
                            uint64_t task_ctrlbuf_va,
                            const gm_native_gfx12_wa_config_t *wa_override,
                            uint64_t tess_ring_va,
                            const MeshTessRingLayout *tess_rings,
                            uint64_t tile_scratch_va,
                            uint32_t tile_scratch_tmpring) {
    out_result = {};
    const auto t0 = std::chrono::steady_clock::now();

    if (chain.chunk_count == 0u) {
        out_result.error = "encode_gfx_render_pass: IB chain has no chunks";
        return false;
    }

    const gm_native_gfx12_wa_config_t &eff_wa = wa_override ? *wa_override : spec.wa;

    gm_native_hazard_tracker_t hazard;
    gm_native_hazard_init(&hazard, spec.enable_hazard_tracking);

    gm_native_gfx_encoder_t enc;
    gm_native_gfx_encoder_init(&enc, &chain, &hazard, &eff_wa);
    if (preamble_cfg != nullptr)
        gm_native_gfx_encoder_configure_binning(&enc, preamble_cfg->max_render_backends,
                                                preamble_cfg->num_tcc_blocks);

    if (spec.emit_preamble && preamble_cfg != nullptr) {
        if (!gm_native_gfx_emit_preamble(&chain, preamble_cfg, nullptr)) {
            out_result.error = "gm_native_gfx_emit_preamble failed";
            return false;
        }
        if (gm_native_gfx_vport_prime_enabled()) {
            if (!gm_native_gfx_emit_vport_prime(&enc)) {
                out_result.error = "gm_native_gfx_emit_vport_prime failed";
                return false;
            }
        }
    }

    bool has_task_draws = false;
    if (!spec.subpasses.empty()) {
        for (const auto &sp : spec.subpasses) {
            for (const auto &d : sp.draws) {
                if (d.has_task_shader) {
                    has_task_draws = true;
                    break;
                }
            }
            if (has_task_draws) break;
        }
    } else {
        for (const auto &d : spec.draws) {
            if (d.has_task_shader) {
                has_task_draws = true;
                break;
            }
        }
    }
    if (has_task_draws) {
        if (task_ctrlbuf_va == 0ull) {
            out_result.error = "task+mesh render pass requires non-zero task control buffer VA";
            return false;
        }
        uint32_t init_dw[3] = {};
        uint32_t init_len = 0u;
        if (!mesh::emit_task_state_init_pm4(init_dw, 3u, init_len, task_ctrlbuf_va, false,
                                            out_result.error) ||
            !gm_native_gfx_ib_reserve(&chain, init_len)) {
            if (out_result.error.empty()) {
                out_result.error = "IB overflow emitting GFX DISPATCH_TASK_STATE_INIT";
            }
            return false;
        }
        for (uint32_t w = 0u; w < init_len; ++w) {
            gm_native_gfx_ib_emit_dw(&chain, init_dw[w]);
        }
    }

    if (spec.emit_pre_pass_gl2_inv) {
        if (!gm_native_gfx_emit_barrier(&chain, GM_NATIVE_BARRIER_GL2_INV,
                                        false, false, false)) {
            out_result.error = "pre-pass GL2_INV barrier emission failed";
            return false;
        }
    }

    for (const auto &ts : spec.start_timestamps) {
        if (!gm_native_gfx_emit_timestamp_sample_ex(
                &chain, ts.dst_gpu_va, ts.with_barrier, ts.inv_l2, ts.vs_partial_flush)) {
            out_result.error = "pass-start GFX timestamp RELEASE_MEM failed (invalid VA or IB overflow)";
            return false;
        }
    }

    bool pass_has_cb = false;
    bool pass_has_db = false;
    auto target_list_has_cb = [](const std::vector<gm_native_gfx_color_target_t> &cts) {
        for (const auto &rt : cts) {
            if (rt.enabled) return true;
        }
        return false;
    };

    if (!spec.subpasses.empty()) {
        auto push_unique = [](std::vector<uint64_t> &keys, uint64_t key) {
            if (key == 0ull) return;
            if (std::find(keys.begin(), keys.end(), key) == keys.end())
                keys.push_back(key);
        };
        auto contains = [](const std::vector<uint64_t> &keys, uint64_t key) {
            return key != 0ull &&
                   std::find(keys.begin(), keys.end(), key) != keys.end();
        };
        std::vector<uint64_t> written_cb;
        std::vector<uint64_t> written_db;
        std::vector<uint64_t> written_generic;
        std::vector<uint64_t> read_keys; /* since the last barrier, for write-after-read */
        bool any_undeclared_read = false;
        const std::vector<gm_native_gfx_color_target_t> *cb_order_targets = nullptr;
        std::vector<uint64_t> cb_order_generic;
        bool any_cb_written = false;
        bool any_db_written = false;
        for (size_t sp_idx = 0u; sp_idx < spec.subpasses.size(); ++sp_idx) {
            const auto &sp = spec.subpasses[sp_idx];
            const bool sp_has_cb = target_list_has_cb(sp.color_targets);
            const bool sp_has_db = sp.has_depth_target;
            pass_has_cb = pass_has_cb || sp_has_cb;
            pass_has_db = pass_has_db || sp_has_db;

            std::vector<uint64_t> cur_cb_writes;
            std::vector<uint64_t> cur_db_writes;
            std::vector<uint64_t> cur_generic_writes;
            std::vector<uint64_t> cur_reads;
            for (const auto &rt : sp.color_targets) {
                if (rt.enabled) push_unique(cur_cb_writes, rt.gpu_va);
            }
            if (sp.has_depth_target) {
                push_unique(cur_db_writes, sp.depth_target.z_gpu_va);
                push_unique(cur_db_writes, sp.depth_target.stencil_gpu_va);
            }
            for (uint64_t key : sp.hazard_write_keys)
                push_unique(cur_generic_writes, key);
            for (uint64_t key : sp.hazard_read_keys)
                push_unique(cur_reads, key);

            bool emit_barrier = false;
            bool flush_cb = false;
            bool flush_db = false;
            /* The color block keeps the order of draws that write the same surface with the same
             * state, so continuing on the targets of the previous subpass needs no barrier. */
            const bool same_targets =
                sp_idx > 0u && cb_order_targets && !sp.reads_undeclared &&
                same_color_targets(*cb_order_targets, sp.color_targets) &&
                cb_order_generic == cur_generic_writes;
            if (sp_idx > 0u) {
                bool hazard_cb = false;
                bool hazard_db = false;
                bool hazard_war = any_undeclared_read && (!cur_cb_writes.empty() || !cur_db_writes.empty());
                for (uint64_t key : cur_cb_writes) if (contains(read_keys, key)) hazard_war = true;
                for (uint64_t key : cur_db_writes) if (contains(read_keys, key)) hazard_war = true;
                for (uint64_t key : cur_generic_writes) if (contains(read_keys, key)) hazard_war = true;
                if (sp.reads_undeclared) {
                    hazard_cb = any_cb_written;
                    hazard_db = any_db_written;
                }
                for (uint64_t key : cur_cb_writes)
                    if (!same_targets && contains(written_cb, key)) hazard_cb = true;
                for (uint64_t key : cur_db_writes)
                    if (contains(written_db, key)) hazard_db = true;
                for (uint64_t key : cur_reads) {
                    if (contains(written_cb, key)) hazard_cb = true;
                    if (contains(written_db, key)) hazard_db = true;
                }
                auto any_generic_match = [&](uint64_t key) {
                    return contains(written_generic, key) ||
                           contains(written_cb, key) ||
                           contains(written_db, key);
                };
                for (uint64_t key : cur_generic_writes) {
                    if ((!same_targets || !cur_db_writes.empty()) && any_generic_match(key)) {
                        hazard_cb = hazard_cb || any_cb_written;
                        hazard_db = hazard_db || any_db_written;
                    }
                }
                for (uint64_t key : cur_reads) {
                    if (any_generic_match(key)) {
                        hazard_cb = hazard_cb || any_cb_written;
                        hazard_db = hazard_db || any_db_written;
                    }
                }
                for (uint64_t key : written_generic) {
                    if (!same_targets && contains(cur_cb_writes, key))
                        hazard_cb = hazard_cb || any_cb_written;
                    if (contains(cur_db_writes, key))
                        hazard_db = hazard_db || any_db_written;
                    if (contains(cur_reads, key)) {
                        hazard_cb = hazard_cb || any_cb_written;
                        hazard_db = hazard_db || any_db_written;
                    }
                }
                if (sp.emit_pre_barrier_cb_db_to_tc) {
                    hazard_cb = hazard_cb || any_cb_written;
                    hazard_db = hazard_db || any_db_written;
                }
                flush_cb = hazard_cb && any_cb_written;
                flush_db = hazard_db && any_db_written;
                if (hazard_war && !flush_cb && !flush_db) {
                    /* Only the earlier texture reads must finish; the event waits for them. */
                    flush_cb = any_cb_written || !any_db_written;
                    flush_db = !flush_cb;
                }
                emit_barrier = flush_cb || flush_db;
                if (sp.emit_pre_barrier_cb_db_to_tc && !emit_barrier) {
                    flush_cb = true;
                    flush_db = true;
                    emit_barrier = true;
                }
            } else if (sp.emit_pre_barrier_cb_db_to_tc) {
                emit_barrier = true;
                flush_cb = true;
                flush_db = true;
            }

            SubpassView view;
            view.screen_scissor = &sp.screen_scissor;
            view.initial_viewport = &sp.initial_viewport;
            view.initial_scissor = &sp.initial_scissor;
            view.initial_raster = &sp.initial_raster;
            view.initial_depth_stencil = &sp.initial_depth_stencil;
            view.initial_pipeline = &sp.initial_pipeline;
            view.initial_baked_pso_pm4 = sp.initial_baked_pso_pm4;
            view.color_targets = &sp.color_targets;
            view.has_depth_target = sp.has_depth_target;
            view.depth_target = sp.depth_target;
            view.depth_target.hiz_is_meta_op = sp.hiz_is_meta_op;
            view.sample_positions = sp.sample_positions;
            view.bare_sample_count = sp.bare_sample_count;
            view.emit_pre_barrier_cb_db_to_tc = sp.emit_pre_barrier_cb_db_to_tc;
            view.draws = &sp.draws;
            if (!encode_gfx_subpass(enc, hazard, chain, view, emit_barrier,
                                    flush_cb, flush_db,
                                    tess_ring_va, tess_rings,
                                    tile_scratch_va, tile_scratch_tmpring,
                                    out_result.error)) {
                return false;
            }
            if (emit_barrier) {
                /* Everything before the barrier has finished and the flushed block is clean. */
                read_keys.clear();
                any_undeclared_read = false;
                if (flush_cb) { written_cb.clear(); any_cb_written = false; }
                if (flush_db) { written_db.clear(); any_db_written = false; }
                if (!any_cb_written && !any_db_written) written_generic.clear();
            }
            for (uint64_t key : cur_reads) push_unique(read_keys, key);
            any_undeclared_read = any_undeclared_read || sp.reads_undeclared;
            cb_order_targets = sp_has_cb ? &sp.color_targets : nullptr;
            cb_order_generic = cur_generic_writes;
            for (uint64_t key : cur_cb_writes) push_unique(written_cb, key);
            for (uint64_t key : cur_db_writes) push_unique(written_db, key);
            for (uint64_t key : cur_generic_writes)
                push_unique(written_generic, key);
            any_cb_written = any_cb_written || sp_has_cb;
            any_db_written = any_db_written || sp_has_db;
        }
    } else if (!spec.draws.empty() ||
               (spec.start_timestamps.empty() && spec.end_timestamps.empty())) {
        pass_has_cb = target_list_has_cb(spec.color_targets);
        pass_has_db = spec.has_depth_target;
        SubpassView view;
        view.screen_scissor = &spec.screen_scissor;
        view.initial_viewport = &spec.initial_viewport;
        view.initial_scissor = &spec.initial_scissor;
        view.initial_raster = &spec.initial_raster;
        view.initial_depth_stencil = &spec.initial_depth_stencil;
        view.initial_pipeline = &spec.initial_pipeline;
        view.initial_baked_pso_pm4 = spec.initial_baked_pso_pm4;
        view.color_targets = &spec.color_targets;
        view.has_depth_target = spec.has_depth_target;
        view.depth_target = spec.depth_target;
        view.sample_positions = spec.sample_positions;
        view.draws = &spec.draws;
        if (!encode_gfx_subpass(enc, hazard, chain, view, false,
                                false, false,
                                tess_ring_va, tess_rings,
                                tile_scratch_va, tile_scratch_tmpring,
                                out_result.error)) {
            return false;
        }
    }

    for (const auto &ts : spec.end_timestamps) {
        if (!gm_native_gfx_emit_timestamp_sample_ex(
                &chain, ts.dst_gpu_va, ts.with_barrier, ts.inv_l2, ts.vs_partial_flush)) {
            out_result.error = "pass-end GFX timestamp RELEASE_MEM failed (invalid VA or IB overflow)";
            return false;
        }
    }

    gm_native_barrier_kind_t end_kind = GM_NATIVE_BARRIER_HOST_VISIBLE;
    bool end_flush_cb = true;
    bool end_flush_db = true;
    if (spec.end_barrier_mode == NativeGfxEndBarrierMode::GpuPrivate) {
        end_kind = GM_NATIVE_BARRIER_L0_COHERENT;
        end_flush_cb = pass_has_cb;
        end_flush_db = pass_has_db;
    } else if (spec.end_barrier_mode == NativeGfxEndBarrierMode::HostScanoutWrite) {
        end_kind = GM_NATIVE_BARRIER_GL2_WB;
        end_flush_cb = pass_has_cb;
        end_flush_db = pass_has_db;
    }
    if (!gm_native_gfx_ib_chain_finalize_ex(
            &chain, spec.emit_host_end_barrier, end_kind, end_flush_cb, end_flush_db)) {
        out_result.error = "gm_native_gfx_ib_chain_finalize failed";
        return false;
    }

    if (spec.validate_with_oracle) {
        if (!gm_native_oracle_parse_chain(&out_result.oracle, &chain)) {
            out_result.error = "IB register-state oracle validation failed";
            return false;
        }
    }

    const auto t1 = std::chrono::steady_clock::now();
    out_result.encode_us =
        std::chrono::duration<double, std::micro>(t1 - t0).count();

    uint32_t total_dw = 0u;
    for (uint32_t i = 0u; i <= chain.active_chunk; ++i)
        total_dw += chain.chunks[i].len_dw;

    out_result.ok = true;
    out_result.chunks_used = chain.active_chunk + 1u;
    out_result.total_ib_dwords = total_dw;
    out_result.draws_emitted = chain.total_draws_emitted;
    out_result.ctx_reg_writes = enc.ctx_reg_writes;
    out_result.ctx_reg_elisions = enc.ctx_reg_elisions;
    out_result.sh_reg_writes = enc.sh_reg_writes;
    out_result.sh_reg_elisions = enc.sh_reg_elisions;
    out_result.ucfg_reg_writes = enc.ucfg_reg_writes;
    out_result.ucfg_reg_elisions = enc.ucfg_reg_elisions;
    out_result.wa_bop_emitted = enc.wa_bop_emitted;
    out_result.cond_exec_emitted = enc.cond_exec_emitted;
    out_result.barriers_elided = static_cast<uint32_t>(hazard.barriers_elided);
    return true;
}

struct NativeGfxRunner::Impl {
#ifdef HAVE_AMDGPU_DARWIN
    ac_drm_device *drm_dev = nullptr;
    uint32_t drm_major = 0u;
    uint32_t drm_minor = 0u;
    uint32_t ctx_id = 0u;
    bool has_ctx = false;
    struct radeon_info rad_info = {};
    BarClassification bar_info = {};

    NativeMemBackendOps mem_ops = {};
    std::unique_ptr<PureVramRecyclePool> pool;
    NativeCodeHeap code_heap;
    NativeSurfaceContext surface_ctx;
    NativeTimelineBackendOps timeline_ops = {};
    /* Signalled by submits that wait but have nothing to signal, so that a submit the kernel
     * defers can still be confirmed. */
    NativeTimelineEvent wait_only_signal;
    uint64_t wait_only_value = 0ull;
    bool last_submit_used_umq = false;
    NativeInFlightRing ib_ring{kGfxIbRingSlots};
    DualTagRetiredSeq retired_gfx;
    DualTagRetiredSeq retired_comp;
    std::atomic<uint64_t> last_comp_seq{0ull};
    std::atomic<uint64_t> slot_comp_seq[kGfxIbRingSlots] = {};
#if defined(__APPLE__)
    NativeTimelineRoPage tl_ro_page;
#endif
#else
    int placeholder = 0;
#endif
};

NativeGfxRunner::NativeGfxRunner() : impl_(std::make_unique<Impl>()) {}

NativeGfxRunner::~NativeGfxRunner() {
    shutdown();
}

bool NativeGfxRunner::init([[maybe_unused]] uint64_t border_color_va, std::string &out_error) {
#ifndef HAVE_AMDGPU_DARWIN
    out_error = "NativeGfxRunner::init requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (initialized_)
        return true;

    impl_->drm_dev = nullptr;
    (void)acd_kext_set_service_class(
        native_darwin_service_class(native_process_is_window_server()));
    int r = ac_drm_device_initialize(-1, false, &impl_->drm_major, &impl_->drm_minor, &impl_->drm_dev);
    if (r != 0 || !impl_->drm_dev) {
        /* Mesa ac_linux_drm.c frees *dev without clearing *dev on failure; never keep or
         * pass the dangling pointer to ac_drm_device_deinitialize(). */
        impl_->drm_dev = nullptr;
        char msg[128];
        std::snprintf(msg, sizeof(msg), "ac_drm_device_initialize failed: %d", r);
        out_error = msg;
        shutdown();
        return false;
    }

    impl_->rad_info = {};
    impl_->rad_info.drm_major = impl_->drm_major;
    impl_->rad_info.drm_minor = impl_->drm_minor;
    if (!ac_query_gpu_info(-1, impl_->drm_dev, &impl_->rad_info, false, false)) {
        out_error = "ac_query_gpu_info failed";
        shutdown();
        return false;
    }

    gpu_profile_ = gpu_profile_from_radeon_info(impl_->rad_info);
    if (!gpu_profile_.is_gfx12) {
        out_error = "NativeGfxRunner requires GFX12 (RDNA 4) hardware";
        shutdown();
        return false;
    }

    if (!gm_native_gfx_derive_ge_rings(&gpu_profile_, &ge_rings_)) {
        out_error = "gm_native_gfx_derive_ge_rings failed";
        shutdown();
        return false;
    }

    marketing_name_ = impl_->rad_info.marketing_name[0] ? impl_->rad_info.marketing_name : "AMD RDNA 4";
    impl_->bar_info = classify_bar_from_radeon_info(&impl_->rad_info);

    r = ac_drm_cs_ctx_create2(impl_->drm_dev, AMDGPU_CTX_PRIORITY_NORMAL, &impl_->ctx_id);
    if (r != 0) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "ac_drm_cs_ctx_create2 failed: %d", r);
        out_error = msg;
        shutdown();
        return false;
    }
    impl_->has_ctx = true;

    impl_->mem_ops = make_darwin_mem_backend(impl_->drm_dev);
    impl_->pool = std::make_unique<PureVramRecyclePool>(
        impl_->mem_ops, kDefaultVramRecycleCap,
        default_gtt_recycle_cap(native_process_is_window_server()));

    if (!impl_->code_heap.init(impl_->mem_ops, kDefaultCodeHeapBytes, out_error)) {
        shutdown();
        return false;
    }

    if (!impl_->surface_ctx.init_from_radeon_info(&impl_->rad_info, out_error)) {
        shutdown();
        return false;
    }

    /* Timeline wait/signal deps are forwarded directly through submit_with_timelines / 'GRTL'. */
#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
    if (struct acd_kext *k = ac_drm_darwin_kext(impl_->drm_dev, nullptr)) {
        impl_->timeline_ops = make_darwin_timeline_backend(k);
        (void)impl_->tl_ro_page.attach(impl_->timeline_ops);
    }
#endif

    /* Allocate zero-page sentinel BO and GE attribute/pos/prim ring BO. */
    const PlacementDecision shared_wc =
        choose_memory_placement(impl_->bar_info.bar_class, StorageMode::Shared,
                                CpuCacheMode::WriteCombined, false);
    const MemDomain cpu_dom = shared_wc.valid ? shared_wc.domain : MemDomain::Gtt;

    bool reused = false;
    if (!impl_->pool->acquire(kPageBytes, kPageBytes, cpu_dom,
                              kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeUc,
                              true, 1ull, true, zero_page_bo_, &reused, out_error)) {
        shutdown();
        return false;
    }
    /* GE Attribute/Pos/Prim ring must be 64 KiB aligned with high32 == address32_hi. */
    if (!impl_->pool->acquire(ge_rings_.total_ring_bytes, GM_NATIVE_GFX12_ATTR_RING_ALIGN_BYTES,
                              MemDomain::Vram,
                              kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeNc,
                              false, 1ull, false, attr_ring_bo_, &reused, out_error)) {
        shutdown();
        return false;
    }

    /* Ring-offsets descriptor table (s[0:1] via R_00B210_SPI_SHADER_PGM_LO_GS):
     * offset 0 holds the 16-byte GFX12 Attribute Ring SQ_BUF_RSRC V# descriptor. */
    if (!impl_->pool->acquire(kPageBytes, kPageBytes, cpu_dom,
                              kVmFlagReadable | kVmFlagMtypeUc,
                              true, 1ull, true, ring_offsets_bo_, &reused, out_error)) {
        shutdown();
        return false;
    }
    if (ring_offsets_bo_.cpu != nullptr) {
        uint32_t attr_desc[4] = {};
        ac_build_attr_ring_descriptor(GFX12,
                                      impl_->rad_info.compiler_info.has_desc_resource_level,
                                      attr_ring_bo_.gpu_va,
                                      ge_rings_.attribute_ring_total_bytes,
                                      0u,
                                      attr_desc);
        std::memcpy(ring_offsets_bo_.cpu, attr_desc, sizeof(attr_desc));
        cpu_full_fence();
    }

    /* Allocate chained IB chunk BOs in GTT with EXECUTABLE + MTYPE_UC PTEs.
     * Each chunk BO holds kGfxIbRingSlots contiguous slices so in-flight render
     * passes never overwrite an active IB before its retire_seq completes. */
    ib_chunks_.resize(kGfxIbChunkCount);
    const uint64_t ib_vm_flags =
        kVmFlagReadable | kVmFlagWriteable | kVmFlagExecutable | kVmFlagMtypeUc;
    for (uint32_t i = 0u; i < kGfxIbChunkCount; ++i) {
        if (!impl_->pool->acquire(kGfxIbChunkBytes * kGfxIbRingSlots, kPageBytes,
                                  MemDomain::Gtt,
                                  ib_vm_flags,
                                  true, 1ull, false, ib_chunks_[i], &reused, out_error)) {
            shutdown();
            return false;
        }
    }
    impl_->ib_ring.reset(kGfxIbRingSlots);
    impl_->retired_gfx.reset();
    impl_->retired_comp.reset();

    preamble_cfg_ = {};
    preamble_cfg_.gpu_profile = gpu_profile_;
    preamble_cfg_.attr_ring_va = attr_ring_bo_.gpu_va;
    preamble_cfg_.address32_hi = static_cast<uint32_t>(attr_ring_bo_.gpu_va >> 32);
    preamble_cfg_.ring_offsets_va = ring_offsets_bo_.gpu_va;
    preamble_cfg_.border_color_va = border_color_va;
    preamble_cfg_.max_render_backends = impl_->rad_info.max_render_backends
                                            ? impl_->rad_info.max_render_backends
                                            : (gpu_profile_.num_se * 4u);
    preamble_cfg_.num_tcc_blocks = impl_->rad_info.num_tcc_blocks;
    preamble_cfg_.tile_steering_override = impl_->rad_info.pa_sc_tile_steering_override;
    preamble_cfg_.allow_big_page = impl_->rad_info.discardable_allows_big_page;
    preamble_cfg_.wa = gm_native_gfx12_default_wa_config(impl_->rad_info.pfp_fw_version);
    preamble_cfg_.wa.is_chip_rev_0 =
        (impl_->rad_info.gfx_level == GFX12 && impl_->rad_info.chip_rev == 0u);

    initialized_ = true;
    return true;
#endif
}

void NativeGfxRunner::shutdown() {
#ifdef HAVE_AMDGPU_DARWIN
    if (initialized_ && impl_) {
        std::string drain_err;
        (void)impl_->ib_ring.drain_all(
            [this](uint64_t seq) { return is_seq_retired(seq); },
            [this, &drain_err](uint64_t seq, uint64_t rem_ns) {
                return wait_seqno(seq, rem_ns, drain_err);
            },
            kGfxShutdownDrainTimeoutNs);
        for (uint32_t i = 0u; i < kGfxIbRingSlots; ++i) {
            const uint64_t sc = impl_->slot_comp_seq[i].load(std::memory_order_acquire);
            if (sc != 0ull) {
                (void)wait_comp_seqno(sc, kGfxShutdownDrainTimeoutNs, drain_err);
                impl_->slot_comp_seq[i].store(0ull, std::memory_order_release);
            }
        }
        const uint64_t pending_comp = impl_->last_comp_seq.load(std::memory_order_acquire);
        if (pending_comp != 0ull) {
            (void)wait_comp_seqno(pending_comp, kGfxShutdownDrainTimeoutNs, drain_err);
        }
    }
#if defined(__APPLE__)
    if (impl_) {
        impl_->tl_ro_page.detach();
    }
#endif
    if (impl_) {
        impl_->wait_only_signal.destroy();
        impl_->timeline_ops = {};
        impl_->ib_ring.reset(kGfxIbRingSlots);
        impl_->retired_gfx.reset();
        impl_->retired_comp.reset();
        impl_->last_comp_seq.store(0ull, std::memory_order_release);
        for (uint32_t i = 0u; i < kGfxIbRingSlots; ++i) {
            impl_->slot_comp_seq[i].store(0ull, std::memory_order_release);
        }
    }
    if (impl_ && impl_->pool) {
        for (auto &bo : ace_ib_chunks_) {
            if (bo.gpu_va != 0ull)
                impl_->pool->recycle(bo);
        }
        ace_ib_chunks_.clear();
        for (auto &bo : ib_chunks_) {
            if (bo.gpu_va != 0ull)
                impl_->pool->recycle(bo);
        }
        ib_chunks_.clear();
        if (task_ring_bo_.gpu_va != 0ull)
            impl_->pool->recycle(task_ring_bo_);
        if (tess_ring_bo_.gpu_va != 0ull)
            impl_->pool->recycle(tess_ring_bo_);
        if (task_scratch_bo_.gpu_va != 0ull)
            impl_->pool->recycle(task_scratch_bo_);
        if (scratch_bo_.gpu_va != 0ull)
            impl_->pool->recycle(scratch_bo_);
        if (ring_offsets_bo_.gpu_va != 0ull)
            impl_->pool->recycle(ring_offsets_bo_);
        if (mesh_scratch_ring_bo_.gpu_va != 0ull)
            impl_->pool->recycle(mesh_scratch_ring_bo_);
        if (attr_ring_bo_.gpu_va != 0ull)
            impl_->pool->recycle(attr_ring_bo_);
        if (zero_page_bo_.gpu_va != 0ull)
            impl_->pool->recycle(zero_page_bo_);
        impl_->pool->flush_all();
        impl_->pool.reset();
    }
    if (impl_) {
        impl_->code_heap.shutdown();
        impl_->surface_ctx.shutdown();
        if (impl_->has_ctx && impl_->drm_dev) {
            ac_drm_cs_ctx_free(impl_->drm_dev, impl_->ctx_id);
        }
        impl_->has_ctx = false;
        impl_->ctx_id = 0u;
        if (impl_->drm_dev) {
            ac_drm_device *dev = impl_->drm_dev;
            impl_->drm_dev = nullptr;
            ac_drm_device_deinitialize(dev);
        }
    }
#endif
    ace_ib_chunks_.clear();
    ib_chunks_.clear();
    task_ring_bo_ = {};
    task_ring_layout_ = {};
    tess_ring_bo_ = {};
    tess_ring_layout_ = {};
    scratch_bo_ = {};
    task_scratch_bo_ = {};
    ring_offsets_bo_ = {};
    mesh_scratch_ring_bo_ = {};
    attr_ring_bo_ = {};
    zero_page_bo_ = {};
    gpu_profile_ = {};
    ge_rings_ = {};
    preamble_cfg_ = {};
    marketing_name_.clear();
    initialized_ = false;
}

bool NativeGfxRunner::ensure_gfx_scratch(uint32_t required_bpw,
                                         uint64_t timeout_ns,
                                         std::string &out_error) {
#ifndef HAVE_AMDGPU_DARWIN
    (void)required_bpw;
    (void)timeout_ns;
    out_error = "ensure_gfx_scratch requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (required_bpw == 0u)
        return true;
    const uint32_t aligned_bpw =
        gm_native_align_scratch_bytes_per_wave(&gpu_profile_, required_bpw);
    if (aligned_bpw == 0u) {
        out_error = "GFX12 scratch bytes per wave overflow or invalid granularity";
        return false;
    }
    uint32_t tmpring = 0u;
    uint64_t total_bytes = 0ull;
    if (!gm_native_derive_scratch_tmpring_size(&gpu_profile_,
                                               gpu_profile_.max_scratch_waves,
                                               aligned_bpw,
                                               &tmpring,
                                               &total_bytes) ||
        tmpring == 0u || total_bytes == 0ull) {
        out_error = "failed to derive GFX12 SPI_TMPRING_SIZE";
        return false;
    }
    if (scratch_bo_.gpu_va != 0ull && scratch_bo_.size >= total_bytes) {
        preamble_cfg_.gfx_scratch_va = scratch_bo_.gpu_va;
        preamble_cfg_.gfx_scratch_bpw = aligned_bpw;
        return true;
    }
    if (scratch_bo_.gpu_va != 0ull) {
        auto is_complete = [this](uint64_t s) { return is_seq_retired(s); };
        auto wait_one = [this](uint64_t s, uint64_t rem_ns) {
            std::string werr;
            return wait_seqno(s, rem_ns, werr);
        };
        if (!impl_->ib_ring.drain_all(is_complete, wait_one, timeout_ns)) {
            out_error = "GFX queue did not drain before scratch reallocation";
            return false;
        }
        impl_->pool->recycle(scratch_bo_);
        scratch_bo_ = {};
    }
    bool reused = false;
    if (!impl_->pool->acquire(total_bytes, kPageBytes, MemDomain::Vram,
                              kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeNc,
                              false, 1ull, false, scratch_bo_, &reused, out_error)) {
        return false;
    }
    preamble_cfg_.gfx_scratch_va = scratch_bo_.gpu_va;
    preamble_cfg_.gfx_scratch_bpw = aligned_bpw;
    return true;
#endif
}

bool NativeGfxRunner::ensure_task_scratch(uint32_t required_bpw,
                                          uint64_t timeout_ns,
                                          uint32_t &out_tmpring,
                                          std::string &out_error) {
    out_tmpring = 0u;
#ifndef HAVE_AMDGPU_DARWIN
    (void)required_bpw;
    (void)timeout_ns;
    out_error = "ensure_task_scratch requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (required_bpw == 0u)
        return true;
    const uint32_t aligned_bpw =
        gm_native_align_scratch_bytes_per_wave(&gpu_profile_, required_bpw);
    if (aligned_bpw == 0u) {
        out_error = "GFX12 ACE task scratch bytes per wave overflow or invalid granularity";
        return false;
    }
    uint32_t tmpring = 0u;
    uint64_t total_bytes = 0ull;
    if (!gm_native_derive_scratch_tmpring_size(&gpu_profile_,
                                               gpu_profile_.max_scratch_waves,
                                               aligned_bpw,
                                               &tmpring,
                                               &total_bytes) ||
        tmpring == 0u || total_bytes == 0ull) {
        out_error = "failed to derive GFX12 COMPUTE_TMPRING_SIZE for ACE task scratch";
        return false;
    }
    if (task_scratch_bo_.gpu_va != 0ull && task_scratch_bo_.size >= total_bytes) {
        out_tmpring = tmpring;
        return true;
    }
    if (task_scratch_bo_.gpu_va != 0ull) {
        /* Drain every in-flight ACE gang seqno before recycling task_scratch_bo_. */
        for (uint32_t i = 0u; i < kGfxIbRingSlots; ++i) {
            const uint64_t sc = impl_->slot_comp_seq[i].load(std::memory_order_acquire);
            if (sc != 0ull) {
                if (!wait_comp_seqno(sc, timeout_ns, out_error)) {
                    return false;
                }
                impl_->slot_comp_seq[i].store(0ull, std::memory_order_release);
            }
        }
        const uint64_t last_c = impl_->last_comp_seq.load(std::memory_order_acquire);
        if (last_c != 0ull) {
            if (!wait_comp_seqno(last_c, timeout_ns, out_error)) {
                return false;
            }
            impl_->last_comp_seq.store(0ull, std::memory_order_release);
        }
        impl_->pool->recycle(task_scratch_bo_);
        task_scratch_bo_ = {};
    }
    bool reused = false;
    if (!impl_->pool->acquire(total_bytes, kPageBytes, MemDomain::Vram,
                              kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeNc,
                              false, 1ull, false, task_scratch_bo_, &reused, out_error)) {
        return false;
    }
    out_tmpring = tmpring;
    return true;
#endif
}

bool NativeGfxRunner::ensure_tess_rings(std::string &out_error) {
#ifndef HAVE_AMDGPU_DARWIN
    out_error = "ensure_tess_rings requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (tess_ring_bo_.gpu_va != 0ull && tess_ring_layout_.valid)
        return true;
    MeshTessRingLayoutRequest req{};
    req.small_bar = (impl_ && impl_->bar_info.bar_class == BarClass::SmallBar);
    if (derive_mesh_tess_ring_layout(&gpu_profile_, req, tess_ring_layout_, &out_error) !=
            MeshTessStatus::Ok ||
        tess_ring_layout_.tess_total_ring_bytes == 0ull) {
        tess_ring_layout_ = {};
        return false;
    }
    bool reused = false;
    if (!impl_->pool->acquire(tess_ring_layout_.tess_total_ring_bytes, kTessRingBaseAlignBytes,
                              MemDomain::Vram,
                              kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeNc,
                              false, 1ull, false, tess_ring_bo_, &reused, out_error)) {
        tess_ring_bo_ = {};
        tess_ring_layout_ = {};
        return false;
    }
    if (ring_offsets_bo_.cpu != nullptr) {
        /* Unified non-overlapping tessellation descriptor slots in ring_offsets_bo_
         * matching NMA gm_mesa_gfx_bridge.h (zero collision with Task+Mesh +16/+32/+48):
         *   +64u = kRingOffTessFactorDesc  (HS_0..1 + 0)
         *   +80u = kRingOffTessOffchipDesc (HS_0..1 + 16, TES s[0:1] + 80u) */
        auto *base = static_cast<uint8_t *>(ring_offsets_bo_.cpu);
        uint32_t tf_desc[4] = {};
        uint32_t offchip_desc[4] = {};
        ac_build_raw_buffer_descriptor(GFX12,
                                       impl_->rad_info.compiler_info.has_desc_resource_level,
                                       tess_ring_bo_.gpu_va,
                                       tess_ring_layout_.tess_factor_total_bytes,
                                       tf_desc);
        ac_build_raw_buffer_descriptor(GFX12,
                                       impl_->rad_info.compiler_info.has_desc_resource_level,
                                       tess_ring_bo_.gpu_va + tess_ring_layout_.tess_offchip_offset,
                                       tess_ring_layout_.tess_offchip_total_bytes,
                                       offchip_desc);
        std::memcpy(base + kRingOffTessFactorDesc, tf_desc, sizeof(tf_desc));
        std::memcpy(base + kRingOffTessOffchipDesc, offchip_desc, sizeof(offchip_desc));
        cpu_full_fence();
    }
    return true;
#endif
}

bool NativeGfxRunner::ensure_mesh_scratch_ring(std::string &out_error) {
#ifndef HAVE_AMDGPU_DARWIN
    out_error = "ensure_mesh_scratch_ring requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (mesh_scratch_ring_bo_.gpu_va != 0ull)
        return true;
    constexpr uint64_t kMeshScratchRingBytes = 1024ull * 1024ull; /* 1 MiB lazy mesh scratch ring */
    bool reused = false;
    if (!impl_->pool->acquire(kMeshScratchRingBytes, kPageBytes, MemDomain::Vram,
                              kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeNc,
                              false, 1ull, false, mesh_scratch_ring_bo_, &reused, out_error)) {
        return false;
    }
    if (ring_offsets_bo_.cpu != nullptr) {
        uint32_t scratch_desc[4] = {};
        ac_build_raw_buffer_descriptor(GFX12,
                                       impl_->rad_info.compiler_info.has_desc_resource_level,
                                       mesh_scratch_ring_bo_.gpu_va,
                                       mesh_scratch_ring_bo_.size,
                                       scratch_desc);
        /* ring_offsets_bo_ + 48 holds the mesh scratch ring V# (gm_mesa_gfx_mesh_tess.cpp). */
        std::memcpy(static_cast<uint8_t *>(ring_offsets_bo_.cpu) + 48u,
                    scratch_desc, sizeof(scratch_desc));
        cpu_full_fence();
    }
    return true;
#endif
}

bool NativeGfxRunner::ensure_task_rings(uint32_t payload_bytes, std::string &out_error) {
#ifndef HAVE_AMDGPU_DARWIN
    (void)payload_bytes;
    out_error = "ensure_task_rings requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (!initialized_ || !impl_ || !impl_->pool) {
        out_error = "NativeGfxRunner is not initialized";
        return false;
    }
    const uint32_t eff_payload =
        std::max<uint32_t>(kMeshPayloadAlignBytes,
                           (payload_bytes + kMeshPayloadAlignBytes - 1u) & ~(kMeshPayloadAlignBytes - 1u));
    if (eff_payload > kMeshMaxPayloadBytes) {
        out_error = "task payload size exceeds 16384-byte limit";
        return false;
    }
    if (task_ring_bo_.gpu_va != 0ull &&
        task_ring_layout_.task_payload_stride_bytes >= eff_payload &&
        !ace_ib_chunks_.empty()) {
        return true;
    }
    if (task_ring_bo_.gpu_va != 0ull) {
        std::string werr;
        const uint64_t comp_seq = impl_->last_comp_seq.load(std::memory_order_acquire);
        if (comp_seq != 0ull) {
            (void)wait_comp_seqno(comp_seq, kGfxShutdownDrainTimeoutNs, werr);
        }
        if (!impl_->ib_ring.drain_all(
                [this](uint64_t s) { return is_seq_retired(s); },
                [this](uint64_t s, uint64_t rem) {
                    std::string e;
                    return wait_seqno(s, rem, e);
                },
                kGfxShutdownDrainTimeoutNs)) {
            out_error = "GFX queue did not drain before task ring reallocation";
            return false;
        }
        impl_->pool->recycle(task_ring_bo_);
        task_ring_bo_ = {};
        task_ring_layout_ = {};
    }

    MeshTessRingLayoutRequest req{};
    req.task_ring_entries = kMeshTaskRingDefaultEntries;
    req.max_payload_bytes = eff_payload;
    if (derive_mesh_tess_ring_layout(&gpu_profile_, req, task_ring_layout_, &out_error) !=
        MeshTessStatus::Ok) {
        task_ring_layout_ = {};
        return false;
    }

    const PlacementDecision shared_wc =
        choose_memory_placement(impl_->bar_info.bar_class, StorageMode::Shared,
                                CpuCacheMode::WriteCombined, false);
    const MemDomain cpu_dom = shared_wc.valid ? shared_wc.domain : MemDomain::Gtt;
    bool reused = false;
    if (!impl_->pool->acquire(task_ring_layout_.task_total_ring_bytes, kMeshRingAlignBytes,
                              cpu_dom,
                              kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeUc,
                              true, 1ull, true, task_ring_bo_, &reused, out_error) ||
        !task_ring_bo_.cpu) {
        task_ring_bo_ = {};
        task_ring_layout_ = {};
        return false;
    }
    uint32_t ctrl[9] = {};
    const uint64_t draw_ring_va = task_ring_bo_.gpu_va + task_ring_layout_.task_draw_ring_offset;
    if (!mesh::fill_task_control_block(ctrl, task_ring_layout_.task_ring_entries, draw_ring_va)) {
        impl_->pool->recycle(task_ring_bo_);
        task_ring_bo_ = {};
        task_ring_layout_ = {};
        out_error = "failed to initialize task ring control block";
        return false;
    }
    std::memcpy(task_ring_bo_.cpu, ctrl, sizeof(ctrl));

    if (ring_offsets_bo_.cpu != nullptr) {
        uint32_t draw_desc[4] = {};
        uint32_t payload_desc[4] = {};
        const uint64_t payload_ring_va =
            task_ring_bo_.gpu_va + task_ring_layout_.task_payload_ring_offset;
        ac_build_raw_buffer_descriptor(GFX12,
                                       impl_->rad_info.compiler_info.has_desc_resource_level,
                                       draw_ring_va,
                                       task_ring_layout_.task_draw_ring_bytes,
                                       draw_desc);
        ac_build_raw_buffer_descriptor(GFX12,
                                       impl_->rad_info.compiler_info.has_desc_resource_level,
                                       payload_ring_va,
                                       task_ring_layout_.task_payload_ring_bytes,
                                       payload_desc);
        std::memcpy(static_cast<uint8_t *>(ring_offsets_bo_.cpu) + mesh::kRingOffTaskDrawDesc,
                    draw_desc, sizeof(draw_desc));
        std::memcpy(static_cast<uint8_t *>(ring_offsets_bo_.cpu) + mesh::kRingOffTaskPayloadDesc,
                    payload_desc, sizeof(payload_desc));
    }

    if (ace_ib_chunks_.empty()) {
        ace_ib_chunks_.resize(1u);
        const uint64_t ib_vm_flags =
            kVmFlagReadable | kVmFlagWriteable | kVmFlagExecutable | kVmFlagMtypeUc;
        if (!impl_->pool->acquire(kGfxIbChunkBytes * kGfxIbRingSlots, kPageBytes,
                                  MemDomain::Gtt, ib_vm_flags, true, 1ull, false,
                                  ace_ib_chunks_[0], &reused, out_error)) {
            ace_ib_chunks_.clear();
            impl_->pool->recycle(task_ring_bo_);
            task_ring_bo_ = {};
            task_ring_layout_ = {};
            return false;
        }
    }
    cpu_full_fence();
    return true;
#endif
}

bool NativeGfxRunner::alloc_buffer(uint64_t size_bytes,
                                   StorageMode storage_mode,
                                   NativeBo &out_bo,
                                   std::string &out_error) {
#ifndef HAVE_AMDGPU_DARWIN
    (void)size_bytes;
    (void)storage_mode;
    (void)out_bo;
    out_error = "NativeGfxRunner::alloc_buffer requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (!initialized_ || !impl_->pool) {
        out_error = "NativeGfxRunner is not initialized";
        return false;
    }
    const PlacementDecision p =
        choose_memory_placement(impl_->bar_info.bar_class, storage_mode,
                                CpuCacheMode::DefaultCache, false);
    if (!p.valid) {
        out_error = "invalid buffer storage mode";
        return false;
    }
    bool reused = false;
    return impl_->pool->acquire(size_bytes, kPageBytes, p.domain, p.vm_flags,
                                p.cpu_mapped, 1ull, false, out_bo, &reused, out_error);
#endif
}

void NativeGfxRunner::free_buffer(NativeBo &bo) {
#ifdef HAVE_AMDGPU_DARWIN
    if (impl_ && impl_->pool && bo.gpu_va != 0ull)
        impl_->pool->recycle(bo);
#else
    (void)bo;
#endif
}

bool NativeGfxRunner::alloc_surface(const NativeTextureDesc &desc,
                                    StorageMode storage_mode,
                                    NativeGfxSurface &out_surf,
                                    std::string &out_error) {
#ifndef HAVE_AMDGPU_DARWIN
    (void)desc;
    (void)storage_mode;
    (void)out_surf;
    out_error = "NativeGfxRunner::alloc_surface requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (!initialized_ || !impl_->pool) {
        out_error = "NativeGfxRunner is not initialized";
        return false;
    }
    if (!impl_->surface_ctx.compute_layout(desc, out_surf.layout, out_error))
        return false;

    const PlacementDecision p =
        choose_memory_placement(impl_->bar_info.bar_class, storage_mode,
                                CpuCacheMode::DefaultCache, false);
    if (!p.valid) {
        out_error = "invalid surface storage mode";
        return false;
    }
    const uint64_t base_align = std::max<uint64_t>(out_surf.layout.alignment,
                                                   out_surf.layout.is_linear ? kPageBytes : kTiled64KAlignBytes);
    const bool dev_has_dcc = compute_radeon_has_gfx12_dcc(
        impl_->rad_info.gfx_level == GFX12,
        impl_->rad_info.drm_minor,
        impl_->rad_info.gfx12_supports_dcc_write_compress_disable);
    const PrivateTextureDccPlan dcc_plan = plan_private_texture_dcc_alloc(
        storage_mode == StorageMode::Private,
        out_surf.layout.is_linear,
        out_surf.layout.gfx12_dcc_enabled,
        dev_has_dcc,
        false,
        out_surf.layout.total_size,
        base_align);
    bool alloc_ok = false;
    if (dcc_plan.allow_dcc && impl_->mem_ops.alloc_bo) {
        std::string dcc_err;
        alloc_ok = impl_->mem_ops.alloc_bo(
            impl_->mem_ops.ctx, dcc_plan.alloc_size, dcc_plan.alignment,
            MemDomain::Vram, p.vm_flags | kVmFlagGfx12Dcc, false, &out_surf.bo, &dcc_err);
    }
    if (!alloc_ok) {
        bool reused = false;
        if (!impl_->pool->acquire(out_surf.layout.total_size, base_align, p.domain, p.vm_flags,
                                  p.cpu_mapped, 1ull, p.cpu_mapped, out_surf.bo, &reused, out_error)) {
            return false;
        }
        out_surf.bo.has_gfx12_dcc = false;
    }
    if (!out_surf.bo.has_gfx12_dcc) {
        out_surf.layout.gfx12_dcc_enabled = false;
        out_surf.layout.dcc_max_compressed_block_size = 0u;
    }
    out_surf.pixel_format = desc.pixel_format;
    const PixelFormatInfo *fi = lookup_pixel_format(desc.pixel_format);
    out_surf.is_depth_stencil = fi ? (fi->is_depth || fi->is_stencil) : false;
    return true;
#endif
}

void NativeGfxRunner::free_surface(NativeGfxSurface &surf) {
#ifdef HAVE_AMDGPU_DARWIN
    if (impl_ && impl_->pool && surf.bo.gpu_va != 0ull)
        impl_->pool->recycle(surf.bo);
#else
    (void)surf;
#endif
}

bool NativeGfxRunner::upload_shader_isa(const uint32_t *code_words,
                                        size_t word_count,
                                        uint64_t &out_code_va,
                                        std::string &out_error) {
#ifndef HAVE_AMDGPU_DARWIN
    (void)code_words;
    (void)word_count;
    (void)out_code_va;
    out_error = "NativeGfxRunner::upload_shader_isa requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (!initialized_) {
        out_error = "NativeGfxRunner is not initialized";
        return false;
    }
    return impl_->code_heap.upload_isa(code_words, word_count, out_code_va, out_error);
#endif
}

bool NativeGfxRunner::wait_seqno(uint64_t seqno, uint64_t timeout_ns, std::string &out_error) {
#ifndef HAVE_AMDGPU_DARWIN
    (void)seqno;
    (void)timeout_ns;
    out_error = "NativeGfxRunner::wait_seqno requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (!initialized_ || !impl_ || !impl_->drm_dev) {
        out_error = "NativeGfxRunner is not initialized";
        return false;
    }
    if (seqno == 0ull || is_seq_retired(seqno)) {
        return true;
    }
    bool busy = false;
    const int r = darwin_wait_seqno_progressing(impl_->drm_dev, seqno, timeout_ns, &busy);
    if (r != 0 || busy) {
        char msg[160];
        std::snprintf(msg, sizeof(msg),
                      "ac_drm_darwin_wait_seqno(GFX seq=0x%llx) failed: r=%d busy=%d",
                      (unsigned long long)seqno, r, busy ? 1 : 0);
        out_error = msg;
        return false;
    }
    impl_->retired_gfx.advance(seqno);
    cpu_full_fence();
    return true;
#endif
}

bool NativeGfxRunner::wait_comp_seqno(uint64_t seqno, uint64_t timeout_ns, std::string &out_error) {
#ifndef HAVE_AMDGPU_DARWIN
    (void)seqno;
    (void)timeout_ns;
    out_error = "NativeGfxRunner::wait_comp_seqno requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (!initialized_ || !impl_ || !impl_->drm_dev) {
        out_error = "NativeGfxRunner is not initialized";
        return false;
    }
    if (seqno == 0ull || is_comp_seq_retired(seqno)) {
        return true;
    }
    bool busy = false;
    const int r = darwin_wait_seqno_progressing(impl_->drm_dev, seqno, timeout_ns, &busy);
    if (r != 0 || busy) {
        char msg[160];
        std::snprintf(msg, sizeof(msg),
                      "ac_drm_darwin_wait_seqno(GFX-COMP seq=0x%llx) failed: r=%d busy=%d",
                      (unsigned long long)seqno, r, busy ? 1 : 0);
        out_error = msg;
        return false;
    }
    impl_->retired_comp.advance(seqno);
    cpu_full_fence();
    return true;
#endif
}

bool NativeGfxRunner::is_seq_retired(uint64_t seqno) const {
    if (seqno == 0ull) return true;
#ifdef HAVE_AMDGPU_DARWIN
    if (!impl_) return false;
    uint64_t peek = 0ull;
    if (initialized_ && impl_->drm_dev) {
        peek = ac_drm_darwin_peek_retired_seqno(impl_->drm_dev, AMDGPU_HW_IP_GFX);
    }
    return impl_->retired_gfx.is_retired(seqno, peek);
#else
    return false;
#endif
}

bool NativeGfxRunner::is_comp_seq_retired(uint64_t seqno) const {
    if (seqno == 0ull) return true;
#ifdef HAVE_AMDGPU_DARWIN
    if (!impl_) return false;
    uint64_t peek = 0ull;
    if (initialized_ && impl_->drm_dev) {
        peek = ac_drm_darwin_peek_retired_seqno(impl_->drm_dev, AMDGPU_HW_IP_COMPUTE);
    }
    return impl_->retired_comp.is_retired(seqno, peek);
#else
    return false;
#endif
}

uint64_t NativeGfxRunner::completed_seq() const {
#ifdef HAVE_AMDGPU_DARWIN
    if (!impl_) return 0ull;
    uint64_t peek = 0ull;
    if (initialized_ && impl_->drm_dev) {
        peek = ac_drm_darwin_peek_retired_seqno(impl_->drm_dev, AMDGPU_HW_IP_GFX);
    }
    return impl_->retired_gfx.latest_for_peek(peek);
#else
    return 0ull;
#endif
}

uint64_t NativeGfxRunner::completed_comp_seq() const {
#ifdef HAVE_AMDGPU_DARWIN
    if (!impl_) return 0ull;
    uint64_t peek = 0ull;
    if (initialized_ && impl_->drm_dev) {
        peek = ac_drm_darwin_peek_retired_seqno(impl_->drm_dev, AMDGPU_HW_IP_COMPUTE);
    }
    return impl_->retired_comp.latest_for_peek(peek);
#else
    return 0ull;
#endif
}

bool NativeGfxRunner::has_timeline_ro_page() const {
#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
    return impl_ && impl_->tl_ro_page.is_attached();
#else
    return false;
#endif
}

const NativeTimelineRoPage *NativeGfxRunner::timeline_ro_page() const {
#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
    return (impl_ && impl_->tl_ro_page.is_attached()) ? &impl_->tl_ro_page : nullptr;
#else
    return nullptr;
#endif
}

const NativeTimelineBackendOps &NativeGfxRunner::timeline_backend() const {
    static const NativeTimelineBackendOps kEmpty{};
#ifdef HAVE_AMDGPU_DARWIN
    return impl_ ? impl_->timeline_ops : kEmpty;
#else
    return kEmpty;
#endif
}

uint32_t NativeGfxRunner::in_flight_slots() const {
#ifdef HAVE_AMDGPU_DARWIN
    return impl_ ? impl_->ib_ring.in_flight_count() : 0u;
#else
    return 0u;
#endif
}

uint32_t NativeGfxRunner::ib_ring_capacity() const {
#ifdef HAVE_AMDGPU_DARWIN
    return impl_ ? impl_->ib_ring.capacity() : 0u;
#else
    return 0u;
#endif
}

NativeGfxSubmitResult NativeGfxRunner::run_render_pass(const NativeGfxRenderPassSpec &spec) {
    uint64_t seq = 0ull;
    NativeGfxSubmitResult res = submit_async(spec, seq);
    if (!res.ok) {
        return res;
    }
    const auto wait_t0 = std::chrono::steady_clock::now();
    const NativeWaitDeadline deadline(spec.timeout_ns);
    if (!wait_seqno(seq, deadline.remaining_ns(), res.error)) {
#ifdef HAVE_AMDGPU_DARWIN
        if (impl_ && res.ib_ring_slot != UINT32_MAX)
            impl_->ib_ring.quarantine(res.ib_ring_slot);
#endif
        res.retirement_unconfirmed = true;
        if (res.comp_seqno != 0ull) {
            std::string comp_err;
            (void)wait_comp_seqno(res.comp_seqno, deadline.remaining_ns(), comp_err);
        }
        res.ok = false;
        return res;
    }
    if (res.comp_seqno != 0ull &&
        !wait_comp_seqno(res.comp_seqno, deadline.remaining_ns(), res.error)) {
#ifdef HAVE_AMDGPU_DARWIN
        if (impl_ && res.ib_ring_slot != UINT32_MAX)
            impl_->ib_ring.quarantine(res.ib_ring_slot);
#endif
        res.retirement_unconfirmed = true;
        res.ok = false;
        return res;
    }
#ifdef HAVE_AMDGPU_DARWIN
    if (impl_) {
        (void)impl_->ib_ring.reclaim_slots([this](uint32_t slot, uint64_t s) {
            if (!is_seq_retired(s)) return false;
            const uint64_t comp = impl_->slot_comp_seq[slot].load(std::memory_order_acquire);
            if (comp != 0ull && !is_comp_seq_retired(comp)) return false;
            if (comp != 0ull)
                impl_->slot_comp_seq[slot].store(0ull, std::memory_order_release);
            return true;
        });
    }
#endif
    const auto wait_t1 = std::chrono::steady_clock::now();
    res.submit_wait_us += std::chrono::duration<double, std::micro>(wait_t1 - wait_t0).count();
    return res;
}

NativeGfxSubmitResult NativeGfxRunner::submit_async(const NativeGfxRenderPassSpec &spec,
                                                    uint64_t &out_seq) {
    out_seq = 0ull;
    NativeGfxSubmitResult res;
#ifndef HAVE_AMDGPU_DARWIN
    (void)spec;
    res.error = "NativeGfxRunner::submit_async requires macOS build with HAVE_AMDGPU_DARWIN";
    return res;
#else
    if (!initialized_) {
        res.error = "NativeGfxRunner is not initialized";
        return res;
    }
    bool has_task_draws = false;
    bool has_tess_draws = false;
    uint32_t max_task_payload = 0u;
    uint32_t max_task_scratch_bpw = spec.required_task_scratch_bytes_per_wave;
    uint32_t max_tile_scratch_bpw = 0u;
    auto inspectDrawList = [&](const std::vector<NativeGfxDrawCall> &draws) -> bool {
        for (const auto &d : draws) {
            if ((d.kind == NativeGfxDrawKind::MeshDirect ||
                 d.kind == NativeGfxDrawKind::MeshIndirect) &&
                d.has_mesh_plan &&
                (d.special().mesh_plan.vgt_shader_stages_en & kVgtStagesNggWaveIdEn) != 0u) {
                if (!ensure_mesh_scratch_ring(res.error)) {
                    return false;
                }
            }
            if (d.kind == NativeGfxDrawKind::TileDispatch && d.has_tile_dispatch) {
                max_tile_scratch_bpw = std::max(max_tile_scratch_bpw,
                                                d.special().tile_plan.scratch_bytes_per_wave);
            }
            if (d.kind == NativeGfxDrawKind::TessPatches ||
                d.kind == NativeGfxDrawKind::TessIndexedPatches) {
                has_tess_draws = true;
            }
            if (d.has_task_shader) {
                has_task_draws = true;
                max_task_payload = std::max<uint32_t>(max_task_payload, kMeshMaxPayloadBytes);
                max_task_scratch_bpw = std::max(max_task_scratch_bpw,
                                                d.special().task_shader.scratch_bytes_per_wave);
            }
        }
        return true;
    };
    if (!spec.subpasses.empty()) {
        for (const auto &sp : spec.subpasses) {
            if (!inspectDrawList(sp.draws)) return res;
        }
    } else if (!inspectDrawList(spec.draws)) {
        return res;
    }
    if (has_task_draws) {
        if (!ensure_task_rings(max_task_payload, res.error)) {
            return res;
        }
    }
    if (has_tess_draws) {
        if (!ensure_tess_rings(res.error)) {
            return res;
        }
    }

    const uint32_t max_gfx_or_tile_bpw =
        std::max(spec.required_scratch_bytes_per_wave, max_tile_scratch_bpw);
    if (max_gfx_or_tile_bpw > 0u) {
        if (!ensure_gfx_scratch(max_gfx_or_tile_bpw, spec.timeout_ns, res.error)) {
            return res;
        }
    }
    uint32_t tile_scratch_tmpring = 0u;
    uint64_t tile_scratch_va = 0ull;
    if (max_tile_scratch_bpw > 0u) {
        const uint32_t aligned_tile_bpw =
            gm_native_align_scratch_bytes_per_wave(&gpu_profile_, max_tile_scratch_bpw);
        uint64_t tile_scratch_total = 0ull;
        if (aligned_tile_bpw == 0u ||
            !gm_native_derive_scratch_tmpring_size(&gpu_profile_,
                                                   gpu_profile_.max_scratch_waves,
                                                   aligned_tile_bpw,
                                                   &tile_scratch_tmpring,
                                                   &tile_scratch_total) ||
            tile_scratch_tmpring == 0u || scratch_bo_.gpu_va == 0ull ||
            scratch_bo_.size < tile_scratch_total) {
            res.error = "failed to derive GFX12 COMPUTE_TMPRING_SIZE for tile shader scratch";
            return res;
        }
        tile_scratch_va = scratch_bo_.gpu_va;
    }
    uint32_t task_scratch_tmpring = 0u;
    if (max_task_scratch_bpw > 0u) {
        if (!ensure_task_scratch(max_task_scratch_bpw, spec.timeout_ns,
                                 task_scratch_tmpring, res.error)) {
            return res;
        }
    }

    uint32_t ring_slot = 0u;
    auto is_complete = [this](uint32_t slot, uint64_t s) {
        if (!is_seq_retired(s)) return false;
        const uint64_t comp = impl_->slot_comp_seq[slot].load(std::memory_order_acquire);
        if (comp != 0ull && !is_comp_seq_retired(comp)) return false;
        if (comp != 0ull)
            impl_->slot_comp_seq[slot].store(0ull, std::memory_order_release);
        return true;
    };
    auto wait_one = [this](uint32_t slot, uint64_t s, uint64_t rem_ns) {
        std::string werr;
        const auto t0 = std::chrono::steady_clock::now();
        if (!wait_seqno(s, rem_ns, werr)) return false;
        const uint64_t comp = impl_->slot_comp_seq[slot].load(std::memory_order_acquire);
        if (comp == 0ull) return true;
        uint64_t comp_rem = rem_ns;
        if (rem_ns != kTimelineTimeoutInfinite) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - t0).count();
            comp_rem = (elapsed >= static_cast<int64_t>(rem_ns))
                ? 0ull : rem_ns - static_cast<uint64_t>(elapsed);
        }
        if (!wait_comp_seqno(comp, comp_rem, werr)) return false;
        impl_->slot_comp_seq[slot].store(0ull, std::memory_order_release);
        return true;
    };
    if (!impl_->ib_ring.acquire_with_backpressure_slots(is_complete, wait_one, spec.timeout_ns, ring_slot)) {
        res.error = "GFX IB ring exhausted (backpressure timeout)";
        return res;
    }
    res.ib_ring_slot = ring_slot;
    /* Ensure any previous ACE task IB submitted on this slot has retired before reuse. */
    const uint64_t prev_comp_seq = impl_->slot_comp_seq[ring_slot].load(std::memory_order_acquire);
    if (prev_comp_seq != 0ull) {
        if (!wait_comp_seqno(prev_comp_seq, spec.timeout_ns, res.error)) {
            impl_->ib_ring.quarantine(ring_slot);
            res.retirement_unconfirmed = true;
            res.ok = false;
            return res;
        }
        impl_->slot_comp_seq[ring_slot].store(0ull, std::memory_order_release);
    }
    const uint64_t slice_off = static_cast<uint64_t>(ring_slot) * kGfxIbChunkBytes;

    gm_native_gfx_ib_chain_t chain;
    gm_native_gfx_ib_chain_init(&chain, spec.max_draws_per_ib);
    for (const auto &chunk_bo : ib_chunks_) {
        auto *slice_cpu = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(chunk_bo.cpu) + slice_off);
        const uint64_t slice_va = chunk_bo.gpu_va + slice_off;
        if (!gm_native_gfx_ib_chain_add_chunk(
                &chain,
                slice_cpu,
                slice_va,
                static_cast<uint32_t>(kGfxIbChunkBytes / sizeof(uint32_t)))) {
            impl_->ib_ring.abort(ring_slot);
            res.error = "failed to attach IB chunk BO to chain";
            return res;
        }
    }

    gm_native_gfx12_preamble_config_t pre = preamble_cfg_;
    if (spec.required_scratch_bytes_per_wave > 0u) {
        const uint32_t aligned_bpw = gm_native_align_scratch_bytes_per_wave(
            &gpu_profile_, spec.required_scratch_bytes_per_wave);
        pre.gfx_scratch_bpw = aligned_bpw;
        pre.gfx_scratch_va = scratch_bo_.gpu_va;
    } else {
        pre.gfx_scratch_bpw = 0u;
        pre.gfx_scratch_va = 0ull;
    }
    gm_native_gfx12_wa_config_t eff_wa = spec.wa;
    if (preamble_cfg_.wa.is_chip_rev_0)
        eff_wa.is_chip_rev_0 = true;
    pre.wa = eff_wa;
    if (pre.wa.pfp_fw_version == 0u)
        pre.wa.pfp_fw_version = preamble_cfg_.wa.pfp_fw_version;
    if (!encode_gfx_render_pass(spec, spec.emit_preamble ? &pre : nullptr, chain, res,
                                has_task_draws ? task_ring_bo_.gpu_va : 0ull, &eff_wa,
                                has_tess_draws ? tess_ring_bo_.gpu_va : 0ull,
                                has_tess_draws ? &tess_ring_layout_ : nullptr,
                                tile_scratch_va, tile_scratch_tmpring)) {
        impl_->ib_ring.abort(ring_slot);
        return res;
    }

    uint32_t ace_len_dw = 0u;
    uint64_t ace_va = 0ull;
    if (has_task_draws) {
        if (ace_ib_chunks_.empty() || !ace_ib_chunks_[0].cpu) {
            impl_->ib_ring.abort(ring_slot);
            res.ok = false;
            res.error = "ACE IB ring unavailable for task+mesh gang submit";
            return res;
        }
        const uint64_t task_scratch_va = (max_task_scratch_bpw > 0u) ? task_scratch_bo_.gpu_va : 0ull;
        if (max_task_scratch_bpw > 0u &&
            (task_scratch_va == 0ull || task_scratch_tmpring == 0u)) {
            impl_->ib_ring.abort(ring_slot);
            res.ok = false;
            res.error = "ACE task scratch ring unavailable";
            return res;
        }
        auto *ace_cpu = reinterpret_cast<uint32_t *>(
            static_cast<uint8_t *>(ace_ib_chunks_[0].cpu) + slice_off);
        ace_va = ace_ib_chunks_[0].gpu_va + slice_off;
        if (!encode_ace_task_pass(spec, task_ring_bo_.gpu_va, ace_cpu,
                                  static_cast<uint32_t>(kGfxIbChunkBytes / sizeof(uint32_t)),
                                  ace_len_dw, res.error,
                                  task_scratch_va, task_scratch_tmpring,
                                  preamble_cfg_.border_color_va)) {
            impl_->ib_ring.abort(ring_slot);
            res.ok = false;
            return res;
        }
    }

    cpu_full_fence();

    const auto sub_t0 = std::chrono::steady_clock::now();

    /* Root IB submission on AMDGPU_HW_IP_GFX / ACD_RING_GFX; hardware follows INDIRECT_BUFFER chains. */
    struct rdna4n_cs_ib cs_ibs[2] = {};
    cs_ibs[0].va_start = chain.chunks[0].gpu_va;
    cs_ibs[0].ib_bytes = chain.chunks[0].len_dw * static_cast<uint32_t>(sizeof(uint32_t));
    cs_ibs[0].ip_type = AMDGPU_HW_IP_GFX;
    cs_ibs[0].flags = 0u;

    struct rdna4n_cs_timeline_out submit_out = {};
    uint64_t comp_seqno = 0ull;
    if (has_task_draws) {
        if (!spec.waits.empty() || !spec.signals.empty()) {
            std::vector<NativeTimelineDep> tl_waits;
            std::vector<NativeTimelineDep> tl_signals;
            uint32_t elided = 0u;
            std::string tl_err;
            if (!prepare_timeline_deps(spec.waits, spec.signals,
                                       tl_waits, tl_signals, &elided, tl_err)) {
                impl_->ib_ring.abort(ring_slot);
                res.ok = false;
                res.error = tl_err;
                return res;
            }
            /* Mesa acd_submit_pm4_gang_timeline chains ACE -> link_dep -> GFX serially when
             * timeline deps are non-empty, which can deadlock the bounded 1024-entry task ring.
             * Allow only RO-elided waits with no remaining unsatisfied waits/signals until the
             * kernel supports concurrent gang timeline deps. */
            if (!tl_waits.empty() || !tl_signals.empty()) {
                impl_->ib_ring.abort(ring_slot);
                res.ok = false;
                res.error = "UNSUPPORTED: unsatisfied timeline waits/signals on Task+Mesh gang would serialize ACE->GFX and deadlock the bounded task ring";
                return res;
            }
        }
        cs_ibs[1].va_start = ace_va;
        cs_ibs[1].ib_bytes = ace_len_dw * static_cast<uint32_t>(sizeof(uint32_t));
        cs_ibs[1].ip_type = AMDGPU_HW_IP_COMPUTE;
        cs_ibs[1].flags = 0u;

        struct acd_cs_plan plan = {};
        plan.ctx_id = impl_->ctx_id;
        plan.ibs = cs_ibs;
        plan.n_ibs = 2u;
        plan.ring_mask = (1u << ACD_RING_GFX) | (1u << ACD_RING_COMPUTE);

        mesh::MeshGangSubmitResult gang_res{};
        auto gang_submit_cb = [&](uint64_t &out_gfx, uint64_t &out_comp) -> int {
            int gr = ac_drm_darwin_submit_pm4_gang_timeline(
                impl_->drm_dev, &plan, nullptr, 0u, nullptr, 0u,
                spec.timeout_ns, &submit_out, &comp_seqno);
            out_gfx = submit_out.seqno;
            out_comp = comp_seqno;
            return gr;
        };
        auto gang_wait_cb = [&](uint64_t seq, uint64_t tns) -> bool {
            std::string werr;
            return wait_seqno(seq, tns, werr);
        };
        if (!mesh::run_mesh_gang_submit(gang_submit_cb, gang_wait_cb,
                                        native_sync_submit_enabled(), spec.timeout_ns,
                                        gang_res, res.error)) {
            const bool gfx_live = (gang_res.gfx_seqno != 0ull && !gang_res.gfx_drained);
            const bool comp_live = (gang_res.comp_seqno != 0ull && !gang_res.comp_drained);
            if (gfx_live || comp_live) {
                /* Keep ring_slot pinned while any ring has an unconfirmed live seqno. */
                if (gfx_live) {
                    impl_->ib_ring.commit(ring_slot, gang_res.gfx_seqno);
                } else {
                    impl_->ib_ring.quarantine(ring_slot);
                }
                if (comp_live) {
                    impl_->slot_comp_seq[ring_slot].store(gang_res.comp_seqno,
                                                          std::memory_order_release);
                    impl_->last_comp_seq.store(gang_res.comp_seqno, std::memory_order_release);
                }
                out_seq = gang_res.gfx_seqno;
                res.retirement_unconfirmed = true;
            } else {
                impl_->ib_ring.abort(ring_slot);
            }
            res.ok = false;
            res.seqno = gang_res.gfx_seqno;
            res.comp_seqno = gang_res.comp_seqno;
            return res;
        }
        submit_out.seqno = gang_res.gfx_seqno;
        comp_seqno = gang_res.comp_seqno;
        impl_->slot_comp_seq[ring_slot].store(
            native_sync_submit_enabled() ? 0ull : comp_seqno,
            std::memory_order_release);
        impl_->last_comp_seq.store(comp_seqno, std::memory_order_release);
    } else if (!spec.waits.empty() || !spec.signals.empty()) {
        /* Without signal events, drain unsatisfied waits on CPU before submit so the kext
         * cannot return DEFERRED (seqno==0) with no completion handle to wait on. */
        std::vector<NativeTimelineSubmitWait> eff_waits = spec.waits;
        std::vector<NativeTimelineSubmitSignal> eff_signals = spec.signals;
        /* The kernel ring lets the GPU wait. A user queue would have to drain first to change
         * rings, so there the CPU keeps waiting. */
        const bool must_wait = std::any_of(eff_waits.begin(), eff_waits.end(), [](const auto &w) {
            return w.event && w.event->completed_seq() < w.value;
        });
        if (eff_signals.empty() && must_wait && !impl_->last_submit_used_umq) {
            std::string serr;
            if (impl_->wait_only_signal.is_valid() ||
                impl_->wait_only_signal.create(impl_->timeline_ops, 0ull, false, serr)) {
                eff_signals.push_back({&impl_->wait_only_signal, ++impl_->wait_only_value, 0u});
            }
        }
        if (eff_signals.empty() && !eff_waits.empty()) {
            for (const auto &w : eff_waits) {
                if (!w.event || !w.event->is_valid() || w.event->is_poisoned()) {
                    impl_->ib_ring.abort(ring_slot);
                    res.ok = false;
                    res.error = "GFX render timeline wait references invalid or poisoned event";
                    return res;
                }
                if (w.event->completed_seq() < w.value &&
                    w.event->wait(w.value, spec.timeout_ns, nullptr) !=
                        TimelineWaitStatus::Satisfied) {
                    impl_->ib_ring.abort(ring_slot);
                    res.ok = false;
                    res.error = "GFX render timeline wait failed before submit";
                    return res;
                }
            }
            eff_waits.clear();
        }

        std::vector<NativeTimelineDep> pw, ps;
        uint32_t elided = 0u;
        std::string tl_err;
        if (!prepare_timeline_deps(eff_waits, eff_signals, pw, ps, &elided, tl_err)) {
            impl_->ib_ring.abort(ring_slot);
            res.ok = false;
            res.error = tl_err;
            return res;
        }
        struct rdna4n_timeline_dep wire_waits[RDNA4N_TIMELINE_MAX_DEPS] = {};
        struct rdna4n_timeline_dep wire_sigs[RDNA4N_TIMELINE_MAX_DEPS] = {};
        const uint32_t n_wire_waits = static_cast<uint32_t>(pw.size());
        const uint32_t n_wire_sigs = static_cast<uint32_t>(ps.size());
        for (uint32_t i = 0u; i < n_wire_waits; ++i) {
            wire_waits[i].handle = pw[i].handle; wire_waits[i].flags = pw[i].flags; wire_waits[i].value = pw[i].value;
        }
        for (uint32_t i = 0u; i < n_wire_sigs; ++i) {
            wire_sigs[i].handle = ps[i].handle; wire_sigs[i].flags = ps[i].flags; wire_sigs[i].value = ps[i].value;
        }
        struct acd_cs_plan plan = {};
        plan.ctx_id = impl_->ctx_id;
        plan.ibs = &cs_ibs[0];
        plan.n_ibs = 1u;
        plan.ring_mask = (1u << ACD_RING_GFX);
        const int r = ac_drm_darwin_submit_pm4_timeline(
            impl_->drm_dev, &plan,
            n_wire_waits ? wire_waits : nullptr, n_wire_waits,
            n_wire_sigs ? wire_sigs : nullptr, n_wire_sigs,
            spec.timeout_ns, &submit_out);
        if (r != 0) {
            impl_->ib_ring.abort(ring_slot);
            char msg[128];
            std::snprintf(msg, sizeof(msg), "ac_drm_darwin_submit_pm4_timeline(GFX) failed: %d", r);
            res.ok = false;
            res.error = msg;
            return res;
        }
        if (submit_out.seqno == 0ull) {
            /* Kernel deferred submission (RDNA4N_CS_TL_OUT_DEFERRED): confirm completion via
             * signal events before returning seqno==0; otherwise pin ring_slot and fail closed. */
            if (!timeline_signals_reached(eff_signals, spec.timeout_ns)) {
                impl_->ib_ring.quarantine(ring_slot);
                res.ok = false;
                res.retirement_unconfirmed = true;
                res.error = "deferred GFX timeline submit did not confirm completion";
                return res;
            }
            impl_->ib_ring.abort(ring_slot);
            const auto sub_t1 = std::chrono::steady_clock::now();
            res.submit_wait_us =
                std::chrono::duration<double, std::micro>(sub_t1 - sub_t0).count();
            res.seqno = 0ull;
            res.comp_seqno = 0ull;
            return res;
        }
    } else {
        struct acd_cs_plan plan = {};
        plan.ctx_id = impl_->ctx_id;
        plan.ibs = &cs_ibs[0];
        plan.n_ibs = 1u;
        plan.ring_mask = (1u << ACD_RING_GFX);

        int r = ac_drm_darwin_submit_pm4_timeline(impl_->drm_dev, &plan,
                                                  nullptr, 0u, nullptr, 0u,
                                                  spec.timeout_ns, &submit_out);
        if (r != 0) {
            impl_->ib_ring.abort(ring_slot);
            char msg[128];
            std::snprintf(msg, sizeof(msg), "ac_drm_darwin_submit_pm4_timeline(GFX) failed: %d", r);
            res.ok = false;
            res.error = msg;
            return res;
        }
    }

    impl_->ib_ring.commit(ring_slot, submit_out.seqno);
    out_seq = submit_out.seqno;
    for (const auto &s : spec.signals) if (s.event) s.event->note_scheduled(s.value);

    if (!has_task_draws && native_sync_submit_enabled()) {
        if (!wait_seqno(submit_out.seqno, spec.timeout_ns, res.error)) {
            impl_->ib_ring.quarantine(ring_slot);
            res.retirement_unconfirmed = true;
            res.ok = false;
            return res;
        }
        (void)impl_->ib_ring.reclaim_slots(is_complete);
    } else if (has_task_draws && native_sync_submit_enabled()) {
        (void)impl_->ib_ring.reclaim_slots(is_complete);
    }

    const auto sub_t1 = std::chrono::steady_clock::now();
    res.submit_wait_us =
        std::chrono::duration<double, std::micro>(sub_t1 - sub_t0).count();
    res.used_umq = impl_->last_submit_used_umq = (submit_out.seqno & kAcdSeqRingUmq) != 0ull;
    res.seqno = submit_out.seqno;
    res.comp_seqno = comp_seqno;
    return res;
#endif
}

} // namespace gm::native
