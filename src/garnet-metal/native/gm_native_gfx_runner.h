/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_gfx_runner.h - Standalone pure-native GFX12 3D graphics command
 * runner directly over Mesa ac_darwin_* (AMDGPU_HW_IP_GFX / ACD_RING_GFX),
 * gm_native_mem, gm_native_surface, and gm_native_sync.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_GFX_RUNNER_H
#define GARNET_METAL_NATIVE_GM_NATIVE_GFX_RUNNER_H

#include "gm_native_gfx_pure.h"
#include "gm_native_gfx_state.h"
#include "gm_native_mem.h"
#include "gm_native_mesh_gang_pure.h"
#include "gm_native_mesh_tess.h"
#include "gm_native_tile.h"
#include "gm_native_render_arena.h"
#include "gm_native_surface.h"
#include "gm_native_sync.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace gm::native {

enum class NativeGfxDrawKind : uint8_t {
    Auto            = 0u,
    Indexed         = 1u,
    Indirect        = 2u,
    IndexedIndirect = 3u,
    MeshDirect      = 4u,
    MeshIndirect    = 5u,
    TimestampSample = 6u,
    OcclusionBegin     = 7u,
    OcclusionEnd       = 8u,
    TileDispatch       = 9u,
    TessPatches        = 10u,
    TessIndexedPatches = 11u,
    Barrier            = 12u, /* textureBarrier / memoryBarrier between draws */
    ExecuteIcb         = 13u, /* expanded indirect command buffer, run as an IB2 */
    ColorTargets       = 14u, /* rebind the color slots, for a color attachment map */
};

struct NativeGfxTimestampSample {
    uint64_t dst_gpu_va = 0ull;
    bool     with_barrier = false;
    bool     inv_l2 = false;
    bool     vs_partial_flush = false;
};

struct NativeGfxSurface {
    NativeBo            bo;
    NativeSurfaceLayout layout;
    PixelFormat         pixel_format = PixelFormat::Invalid;
    bool                is_depth_stencil = false;
};

/* The expander dispatch to run in front of an indirect command buffer, and the first chunk
 * of the PM4 chain it writes; ib_dw 0 means there is nothing to run. */
struct NativeGfxIcbExpansion {
    gm_native_compute_dispatch_t expander{};
    uint64_t ib_va = 0ull;
    uint32_t ib_dw = 0u;
};

/* State of mesh, object, tile and patch draws. It is as large as everything else a draw records,
 * so an ordinary draw carries only the pointer. */
struct NativeGfxSpecialDraw {
    /* Optional mesh-only draw plan and pass-1 pipeline (for >256-primitive 2-pass split). */
    MeshDispatchPlan               mesh_plan = {};
    MeshIndirectMultiDesc          mesh_indirect_desc = {};
    gm_native_gfx_pipeline_state_t mesh_pass1_pipeline = {};

    /* Optional object/task shader state for paired ACE+GFX gang execution. */
    struct TaskShaderState {
        uint64_t code_va       = 0ull;
        uint32_t rsrc1         = 0u;
        uint32_t rsrc2         = 0u;
        uint32_t rsrc3         = 0u;
        uint32_t scratch_bytes_per_wave = 0u;
        uint32_t threads_x     = 32u;
        uint32_t threads_y     = 1u;
        uint32_t threads_z     = 1u;
        bool     wave32        = true;
    } task_shader;
    uint32_t                       task_grid_dims[3] = {0u, 0u, 0u};
    SmallInlineVec<uint32_t, 12>   task_user_data;
    mesh::TaskIndirectMultiAceDesc task_indirect_desc = {};

    /* Optional tile shader compute-on-GFX dispatch (NativeGfxDrawKind::TileDispatch). */
    TilePipelinePlan    tile_plan = {};
    TileDispatchRequest tile_req = {};

    /* Optional tessellation patch draw state (TessPatches / TessIndexedPatches). */
    TessEncodedRegs tess_regs = {};
    uint64_t        hs_code_va = 0ull; /* 256B-aligned canonical 48-bit merged LS+HS ISA VA */
    uint32_t        hs_rsrc1 = 0u;
    uint32_t        hs_rsrc2 = 0u;
    uint32_t        hs_rsrc3 = 0u;
    uint32_t        hs_rsrc4 = 0u;
    uint64_t        hs_ring_offsets_va = 0ull;  /* HS_0..1 (+64u): +0 TF V#, +16 offchip V# (+80u) */
    SmallInlineVec<uint32_t, 16> hs_user_data;
    uint32_t        tess_offchip_layout = 0u; /* Preserved at GS_4 / HS_8 (ac.tcs_offchip_layout) */
    uint32_t        tess_cp_count = 0u;
    uint32_t        tess_patch_start = 0u;
    uint32_t        tess_patch_count = 0u;
    uint64_t        tess_factor_va = 0ull;
    uint64_t        tess_patch_index_va = 0ull;
    /* Indirect patch draws: draw arguments built by a compute prepass; dword 5 is patchStart. */
    uint64_t        tess_indirect_va = 0ull;
    uint32_t        tess_factor_stride = 0u;
    uint32_t        tess_factor_patch_stride = 0u;
    float           tess_factor_scale = 1.0f;
};

struct NativeGfxDrawCall {
    /* ExecuteIcb: builds the expander's inputs against the live pass state. */
    std::function<bool(const gm_native_gfx_encoder_t &enc, NativeGfxIcbExpansion &out,
                       std::string &error)> icb_prepare;
    std::shared_ptr<const std::vector<gm_native_gfx_color_target_t>> color_targets; /* ColorTargets */
    NativeGfxDrawKind kind = NativeGfxDrawKind::Auto;
    uint32_t          prim_type = GM_NATIVE_PRIM_TRILIST;

    /* Direct / Indexed parameters */
    uint32_t vertex_count = 0u;
    uint32_t index_count = 0u;
    uint32_t instance_count = 1u;
    int32_t  base_vertex = 0;
    uint32_t base_instance = 0u;

    /* Indexed buffer binding */
    uint32_t index_type = GM_NATIVE_INDEX_TYPE_U16;
    uint64_t index_va = 0ull;
    uint32_t max_index_count = 0u;
    /* Strip cut: Metal restarts strips at the all-ones index of the index type. */
    bool     prim_restart = false;
    uint32_t prim_restart_index = 0xFFFFFFFFu;

    /* Indirect buffer binding */
    uint64_t indirect_va = 0ull;
    uint32_t base_vtx_sh_reg = GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 4u * 4u;
    uint32_t base_inst_sh_reg = GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 5u * 4u;

    /* In-IB GPU timestamp sample (used when kind == TimestampSample). */
    NativeGfxTimestampSample timestamp = {};

    /* Per-query base GPU VA (16B * rb_count) for OcclusionBegin/OcclusionEnd. */
    uint64_t occlusion_va = 0ull;

    /* Optional per-draw state overrides (dirty-state shadow elides unchanged writes) */
    bool has_viewport = false;
    gm_native_gfx_viewport_t viewport = {};

    bool has_scissor = false;
    gm_native_gfx_scissor_t scissor = {};

    /* Viewports and scissors 1..n for shaders that write [[viewport_array_index]]. */
    std::vector<gm_native_gfx_viewport_t> more_viewports;
    std::vector<gm_native_gfx_scissor_t> more_scissors;

    /* Optional per-draw render-target / depth array slice offset (vertex amplification). */
    bool     has_rt_slice_offset = false;
    uint32_t rt_slice_offset = 0u;

    bool has_raster = false;
    gm_native_gfx_raster_state_t raster = {};

    bool has_depth_stencil = false;
    gm_native_gfx_depth_stencil_state_t depth_stencil = {};

    bool has_pipeline = false;
    gm_native_gfx_pipeline_state_t pipeline = {};
    const gm_native_gfx_pso_pm4_chunk_t *baked_pso_pm4 = nullptr;

    bool has_blend_constants = false;
    float blend_constants[4] = {0.0f, 0.0f, 0.0f, 0.0f};

    bool has_color_blends = false;
    gm_native_gfx_blend_state_t color_blends[GM_NATIVE_MAX_COLOR_TARGETS] = {};

    /* Optional per-draw shader user SGPRs */
    uint32_t gs_user_start = 0u;
    SmallInlineVec<uint32_t, 20> gs_user_data;
    uint32_t ps_user_start = 0u;
    SmallInlineVec<uint32_t, 20> ps_user_data;

    /* Optional resource hazard accesses */
    SmallInlineVec<gm_native_bo_access_t, 4> accesses;
    bool is_indirect_hazard = false;

    /* Per-barrier scope controls (used when kind == NativeGfxDrawKind::Barrier). */
    bool barrier_flush_cb = true;
    bool barrier_flush_db = true;
    bool barrier_sync_pfp = true;

    /* What `special()` holds is valid for a draw when its flag is set. */
    bool has_mesh_plan = false;
    bool has_mesh_pass1_pipeline = false;
    bool has_task_shader = false;
    bool has_tile_dispatch = false;
    bool has_tess_config = false;
    using TaskShaderState = NativeGfxSpecialDraw::TaskShaderState;

    const NativeGfxSpecialDraw &special() const {
        static const NativeGfxSpecialDraw none;
        return special_.ptr ? *special_.ptr : none;
    }
    NativeGfxSpecialDraw &special() {
        if (!special_.ptr) special_.ptr = std::make_unique<NativeGfxSpecialDraw>();
        return *special_.ptr;
    }
    bool has_special() const { return special_.ptr != nullptr; }

private:
    struct SpecialPtr {
        std::unique_ptr<NativeGfxSpecialDraw> ptr;
        SpecialPtr() = default;
        SpecialPtr(SpecialPtr &&) noexcept = default;
        SpecialPtr &operator=(SpecialPtr &&) noexcept = default;
        SpecialPtr(const SpecialPtr &o) : ptr(o.ptr ? std::make_unique<NativeGfxSpecialDraw>(*o.ptr) : nullptr) {}
        SpecialPtr &operator=(const SpecialPtr &o) { return *this = SpecialPtr(o); }
    } special_;
};

struct NativeGfxSubpassSpec {
    gm_native_gfx_scissor_t             screen_scissor = {};
    gm_native_gfx_viewport_t            initial_viewport = {};
    gm_native_gfx_scissor_t             initial_scissor = {};
    gm_native_gfx_raster_state_t        initial_raster = {};
    gm_native_gfx_depth_stencil_state_t initial_depth_stencil = {};
    gm_native_gfx_pipeline_state_t      initial_pipeline = {};
    const gm_native_gfx_pso_pm4_chunk_t *initial_baked_pso_pm4 = nullptr;

    std::vector<gm_native_gfx_color_target_t> color_targets;
    bool                         has_depth_target = false;
    gm_native_gfx_depth_target_t depth_target = {};
    bool                         hiz_is_meta_op = false;
    gm_native_gfx_sample_positions_t sample_positions = {};
    uint32_t                     bare_sample_count = 0u; /* for a pass without attachments */
    bool                         emit_pre_barrier_cb_db_to_tc = false;

    /* Cross-subpass hazard identities for coalesced multi-pass IB emission.
     * Write keys carry opaque alias identities (e.g. IOSurface alias keys) for
     * attachments not covered by color/depth target VAs; read keys identify
     * sampled views or aliases that may match an earlier subpass write. */
    std::vector<uint64_t> hazard_write_keys;
    std::vector<uint64_t> hazard_read_keys;
    bool reads_undeclared = false; /* may read any earlier target, e.g. through an argument buffer */

    std::vector<NativeGfxDrawCall> draws;
};

enum class NativeGfxEndBarrierMode : uint8_t {
    LegacyHostVisible = 0, /* emit_host_end_barrier ? HOST_VISIBLE(cb+db) : none */
    GpuPrivate        = 1, /* L0_COHERENT(active cb/db only) — keeps GL2/MALL & I$ hot */
    HostScanoutWrite  = 2, /* GL2_WB(active cb/db only) — no GL2_INV / GLI_INV_ALL */
};

/* Select render-pass end barrier mode (default-ON smart GL2_WB|L0_INV barriers;
 * GARNET_SMART_PASS_BARRIER=0 kill-switch reverts to LegacyHostVisible).
 * Always uses GL2_WB (never L0-only) because GFX12 SDMA and host UAV reads
 * bypass dirty GL2 lines, while still preserving clean GL2/MALL and I-cache. */
inline NativeGfxEndBarrierMode select_pass_end_barrier_mode(
    const char *env_smart_pass_barrier) {
    if (env_smart_pass_barrier && env_smart_pass_barrier[0] == '0' &&
        env_smart_pass_barrier[1] == '\0') {
        return NativeGfxEndBarrierMode::LegacyHostVisible;
    }
    return NativeGfxEndBarrierMode::HostScanoutWrite;
}

struct NativeGfxRenderPassSpec {
    gm_native_gfx_scissor_t             screen_scissor = {};
    gm_native_gfx_viewport_t            initial_viewport = {};
    gm_native_gfx_scissor_t             initial_scissor = {};
    gm_native_gfx_raster_state_t        initial_raster = {};
    gm_native_gfx_depth_stencil_state_t initial_depth_stencil = {};
    gm_native_gfx_pipeline_state_t      initial_pipeline = {};
    const gm_native_gfx_pso_pm4_chunk_t *initial_baked_pso_pm4 = nullptr;

    std::vector<gm_native_gfx_color_target_t> color_targets;
    bool                         has_depth_target = false;
    gm_native_gfx_depth_target_t depth_target = {};

    gm_native_gfx_sample_positions_t sample_positions = {};

    std::vector<NativeGfxDrawCall>    draws;
    /* Optional multi-subpass batch encoded into a single GFX IB. When non-empty,
     * encode_gfx_render_pass executes subpasses sequentially with one preamble
     * and one IB-end host barrier. */
    std::vector<NativeGfxSubpassSpec> subpasses;

    /* Execution & TDR guard options */
    uint32_t max_draws_per_ib = GM_NATIVE_GFX_DEFAULT_MAX_DRAWS_PER_IB;
    uint32_t required_scratch_bytes_per_wave = 0u;
    uint32_t required_task_scratch_bytes_per_wave = 0u;
    uint64_t timeout_ns = 5000000000ull;
    bool     emit_preamble = true;
    bool     emit_pre_pass_gl2_inv = false; /* Clean GL2_INV|L0_INV before draws (e.g. after SDMA pageon) */
    bool     emit_host_end_barrier = true;
    NativeGfxEndBarrierMode end_barrier_mode = NativeGfxEndBarrierMode::LegacyHostVisible;
    bool     enable_hazard_tracking = true;
    bool     validate_with_oracle = false;
    gm_native_gfx12_wa_config_t wa = gm_native_gfx12_default_wa_config(2680u);

    /* Optional in-IB GFX12 RELEASE_MEM(BOTTOM_OF_PIPE_TS) pass-start / pass-end samples. */
    std::vector<NativeGfxTimestampSample> start_timestamps;
    std::vector<NativeGfxTimestampSample> end_timestamps;

    /* Optional timeline wait / signal dependencies */
    std::vector<NativeTimelineSubmitWait>   waits;
    std::vector<NativeTimelineSubmitSignal> signals;
};

struct NativeGfxSubmitResult {
    bool     ok = false;
    bool     used_umq = false;
    bool     retirement_unconfirmed = false;
    uint64_t seqno = 0ull;
    uint64_t comp_seqno = 0ull;
    uint32_t ib_ring_slot = UINT32_MAX;
    uint32_t chunks_used = 0u;
    uint32_t total_ib_dwords = 0u;
    uint32_t draws_emitted = 0u;
    uint32_t ctx_reg_writes = 0u;
    uint32_t ctx_reg_elisions = 0u;
    uint32_t sh_reg_writes = 0u;
    uint32_t sh_reg_elisions = 0u;
    uint32_t ucfg_reg_writes = 0u;
    uint32_t ucfg_reg_elisions = 0u;
    uint32_t wa_bop_emitted = 0u;
    uint32_t cond_exec_emitted = 0u;
    uint32_t barriers_elided = 0u;
    double   encode_us = 0.0;
    double   submit_wait_us = 0.0;
    gm_native_gfx_ib_oracle_t oracle = {};
    std::string error;
};

/*
 * Platform-independent render-pass PM4 encoding helper shared between offline
 * Linux verification and live macOS GFX UMQ execution.
 */
bool encode_gfx_render_pass(const NativeGfxRenderPassSpec &spec,
                            const gm_native_gfx12_preamble_config_t *preamble_cfg,
                            gm_native_gfx_ib_chain_t &chain,
                            NativeGfxSubmitResult &out_result,
                            uint64_t task_ctrlbuf_va = 0ull,
                            const gm_native_gfx12_wa_config_t *wa_override = nullptr,
                            uint64_t tess_ring_va = 0ull,
                            const MeshTessRingLayout *tess_rings = nullptr,
                            uint64_t tile_scratch_va = 0ull,
                            uint32_t tile_scratch_tmpring = 0u);

bool encode_ace_task_pass(const NativeGfxRenderPassSpec &spec,
                          uint64_t task_ctrlbuf_va,
                          uint32_t *ace_buf,
                          uint32_t ace_cap_dw,
                          uint32_t &out_ace_len_dw,
                          std::string &out_error,
                          uint64_t task_scratch_va = 0ull,
                          uint32_t task_scratch_tmpring_size = 0u,
                          uint64_t border_color_va = 0ull);

class NativeGfxRunner {
public:
    NativeGfxRunner();
    ~NativeGfxRunner();

    NativeGfxRunner(const NativeGfxRunner &) = delete;
    NativeGfxRunner &operator=(const NativeGfxRunner &) = delete;

    bool init(uint64_t border_color_va, std::string &out_error);
    void shutdown();

    bool is_initialized() const { return initialized_; }
    const gm_native_gpu_profile_t &gpu_profile() const { return gpu_profile_; }
    const gm_native_gfx12_ge_ring_layout_t &ge_rings() const { return ge_rings_; }
    const gm_native_gfx12_preamble_config_t &preamble_config() const { return preamble_cfg_; }
    const std::string &marketing_name() const { return marketing_name_; }
    uint64_t attr_ring_va() const { return attr_ring_bo_.gpu_va; }
    uint64_t ring_offsets_va() const { return ring_offsets_bo_.gpu_va; }
    uint64_t zero_page_va() const { return zero_page_bo_.gpu_va; }
    uint64_t task_ring_ctrlbuf_va() const { return task_ring_bo_.gpu_va; }
    uint64_t task_ring_offsets_va() const {
        return ring_offsets_bo_.gpu_va ? (ring_offsets_bo_.gpu_va + mesh::kRingOffTaskDrawDesc) : 0ull;
    }
    const MeshTessRingLayout &task_ring_layout() const { return task_ring_layout_; }
    bool ensure_task_rings(uint32_t payload_bytes, std::string &out_error);
    uint64_t tess_ring_va() const { return tess_ring_bo_.gpu_va; }
    static constexpr uint32_t kRingOffTessFactorDesc  = 64u; /* HS_0..1 + 0  = TF ring V# */
    static constexpr uint32_t kRingOffTessOffchipDesc = 80u; /* HS_0..1 + 16 = TES + 80u = offchip ring V# */
    uint64_t tess_hs_ring_offsets_va() const {
        return ring_offsets_bo_.gpu_va ? (ring_offsets_bo_.gpu_va + kRingOffTessFactorDesc) : 0ull;
    }
    const MeshTessRingLayout &tess_ring_layout() const { return tess_ring_layout_; }
    bool ensure_tess_rings(std::string &out_error);

    /* Allocate CPU-accessible or private buffers via PureVramRecyclePool. */
    bool alloc_buffer(uint64_t size_bytes,
                      StorageMode storage_mode,
                      NativeBo &out_bo,
                      std::string &out_error);
    void free_buffer(NativeBo &bo);

    /* Allocate a GFX12 color or depth/stencil texture using ac_surface + PureVramRecyclePool. */
    bool alloc_surface(const NativeTextureDesc &desc,
                       StorageMode storage_mode,
                       NativeGfxSurface &out_surf,
                       std::string &out_error);
    void free_surface(NativeGfxSurface &surf);

    /* Upload compiled GFX12 graphics shader ISA into executable VRAM code heap. */
    bool upload_shader_isa(const uint32_t *code_words,
                           size_t word_count,
                           uint64_t &out_code_va,
                           std::string &out_error);

    /* Encode and submit a 3D graphics render pass directly on AMDGPU_HW_IP_GFX / ACD_RING_GFX.
     * `run_render_pass` is synchronous (submit_async + wait_seqno).
     * `submit_async` returns a real hardware timeline ticket without blocking unless
     * GARNET_NATIVE_SYNC_SUBMIT=1 is set. */
    NativeGfxSubmitResult run_render_pass(const NativeGfxRenderPassSpec &spec);
    NativeGfxSubmitResult submit_async(const NativeGfxRenderPassSpec &spec, uint64_t &out_seq);

    /* Wait for a previously submitted GFX timeline ticket (thread-safe). */
    bool wait_seqno(uint64_t seqno, uint64_t timeout_ns, std::string &out_error);
    /* Wait for a previously submitted GFX-side ACE gang compute ticket (separate ring tag). */
    bool wait_comp_seqno(uint64_t seqno, uint64_t timeout_ns, std::string &out_error);

    /* Lock-free monotonic completed seqno query ('GRTL' / RO seqno page when mapped). */
    uint64_t completed_seq() const;
    uint64_t completed_comp_seq() const;
    bool is_seq_retired(uint64_t seqno) const;
    bool is_comp_seq_retired(uint64_t seqno) const;
    bool has_timeline_ro_page() const;
    const NativeTimelineRoPage *timeline_ro_page() const;
    const NativeTimelineBackendOps &timeline_backend() const;
    uint32_t in_flight_slots() const;
    uint32_t ib_ring_capacity() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;

    bool initialized_ = false;
    gm_native_gpu_profile_t gpu_profile_ = {};
    gm_native_gfx12_ge_ring_layout_t ge_rings_ = {};
    gm_native_gfx12_preamble_config_t preamble_cfg_ = {};
    std::string marketing_name_;

    NativeBo attr_ring_bo_ = {};
    NativeBo mesh_scratch_ring_bo_ = {};
    NativeBo task_ring_bo_ = {};
    MeshTessRingLayout task_ring_layout_ = {};
    NativeBo tess_ring_bo_ = {};
    MeshTessRingLayout tess_ring_layout_ = {};
    NativeBo ring_offsets_bo_ = {};
    NativeBo zero_page_bo_ = {};
    NativeBo scratch_bo_ = {};
    NativeBo task_scratch_bo_ = {};
    std::vector<NativeBo> ib_chunks_;
    std::vector<NativeBo> ace_ib_chunks_;

    bool ensure_gfx_scratch(uint32_t required_bpw, uint64_t timeout_ns, std::string &out_error);
    bool ensure_task_scratch(uint32_t required_bpw,
                             uint64_t timeout_ns,
                             uint32_t &out_tmpring,
                             std::string &out_error);
    bool ensure_mesh_scratch_ring(std::string &out_error);
};

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_GFX_RUNNER_H */
