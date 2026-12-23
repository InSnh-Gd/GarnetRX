/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_hybrid_blit.h - Pure C++17 Hybrid Blit/Clear decision router,
 * fused Color0+DS single-pass clear builder, private tiled 2D raw-view blit
 * planner, 4B pitched `buf_copy_plane4` router, DCC depth copy iron-rule
 * enforcer, and multi-SKU SDMA0/1 engine balancer (`sdma_active_instance_count`).
 *
 * Intentionally free of Objective-C, Darwin, and Mesa headers so every routing
 * rule and fail-closed boundary is exhaustively unit-tested under Linux
 * ASan+UBSan.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_HYBRID_BLIT_H
#define GARNET_METAL_NATIVE_GM_NATIVE_HYBRID_BLIT_H

#include "gm_native_blit_pure.h"

#include <cstdint>

namespace gm::native::hybrid {

/* ---- Environment Kill-Switches (default enabled) ---- */
inline constexpr const char *kEnvHybridBlit = "GARNET_NATIVE_HYBRID_BLIT";
inline constexpr const char *kEnvSdmaDual   = "GARNET_NATIVE_SDMA_DUAL";

/* Narrow/pitched threshold below which buf_copy_plane4 beats SDMA pitched copy. */
inline constexpr uint64_t kPlane4NarrowRowBytesThreshold = 256ull;
inline constexpr uint32_t kPlane4PitchAlignBytes         = 64u;

/* Returns true unless env var (or override) is "0", "false", "off", or "no". */
bool hybrid_blit_env_enabled(const char *env_override = nullptr);
bool sdma_dual_env_enabled(const char *env_override = nullptr);

/* ---- 1. Multi-SKU SDMA0/1 Routing (`sdma_active_instance_count`) ---- */
class SdmaEngineRouter {
public:
    explicit SdmaEngineRouter(uint32_t sdma_active_instance_count = 1u,
                              const char *dual_env_override = nullptr);

    /* Fail-closed clamp: <= 1 -> 1 (SDMA0 only), >= 2 -> 2 (SDMA0 + SDMA1). */
    static uint32_t sanitize_active_instance_count(uint32_t reported_count);

    /*
     * Construct from reported `sdma_active_instance_count` when non-zero (matches
     * sdma_v7_0.cpp::sdma_active_instance_count, where IP-discovered SDMA1 reports
     * 2 active engines even on GC 12.0.0 / Navi 44). Falls back to
     * gm_native_sdma_instance_count_for_gc(gc_version) only when no discovered
     * count is supplied (0).
     */
    static SdmaEngineRouter for_gc_version(uint32_t gc_version,
                                           const char *dual_env_override = nullptr,
                                           uint32_t reported_sdma_count = 0u);

    void reset();
    uint32_t select_engine(uint64_t estimated_bytes = 0ull);
    void complete_bytes(uint32_t engine, uint64_t bytes);

    uint32_t active_instance_count() const { return active_instances_; }
    uint32_t effective_instance_count() const { return effective_instances_; }
    bool     dual_enabled() const { return dual_enabled_; }
    uint64_t engine_ops(uint32_t engine) const;
    uint64_t engine_bytes(uint32_t engine) const;

private:
    uint32_t active_instances_    = 1u;
    uint32_t effective_instances_ = 1u;
    bool     dual_enabled_        = false;
    uint32_t rr_cursor_           = 0u;
    uint64_t inflight_bytes_[GM_NATIVE_SDMA_MAX_INSTANCES] = {0ull, 0ull};
    uint64_t assigned_bytes_[GM_NATIVE_SDMA_MAX_INSTANCES] = {0ull, 0ull};
    uint64_t assigned_ops_[GM_NATIVE_SDMA_MAX_INSTANCES]   = {0ull, 0ull};
};

/* ---- 2. Fused Color0 + Depth/Stencil Single-Pass Clear Planner & Builder ---- */
enum class ClearRoute : uint8_t {
    NoOp                    = 0u,
    FusedColor0DsSinglePass = 1u,
    SplitColor0AndDs        = 2u,
    Color0Only              = 3u,
    DsOnly                  = 4u,
    Invalid                 = 5u,
};

enum class ClearFallbackReason : uint8_t {
    None                      = 0u,
    DisabledByKillSwitch      = 1u,
    GeometryMismatch          = 2u,
    LayerCountMismatch        = 3u,
    SampleCountMismatch       = 4u,
    ClearRectMismatch         = 5u,
    FormatIncompatible        = 6u,
    NonCanonicalVa            = 7u,
    RectOutOfBounds           = 8u,
    DepthStencilAspectMissing = 9u,
    InvalidSampleCount        = 10u,
};

struct ClearRect {
    uint32_t x = 0u;
    uint32_t y = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
};

struct ClearPassRequest {
    /* Color0 attachment */
    bool      has_color0         = false;
    bool      color0_clear       = false;
    uint32_t  color0_width       = 0u;
    uint32_t  color0_height      = 0u;
    uint32_t  color0_layers      = 1u;
    uint32_t  color0_samples     = 1u;
    uint32_t  color0_mtl_format  = 0u;
    uint64_t  color0_gpu_va      = 0ull;
    bool      color0_has_dcc     = false;
    bool      color0_has_rect    = false;
    ClearRect color0_rect        = {};
    float     color0_rgba[4]     = {0.0f, 0.0f, 0.0f, 1.0f};

    /* Depth/Stencil attachment */
    bool      has_depth          = false;
    bool      depth_clear        = false;
    bool      has_stencil        = false;
    bool      stencil_clear      = false;
    uint32_t  ds_width           = 0u;
    uint32_t  ds_height          = 0u;
    uint32_t  ds_layers          = 1u;
    uint32_t  ds_samples         = 1u;
    uint32_t  ds_mtl_format      = 0u;
    uint64_t  ds_gpu_va          = 0ull;
    bool      ds_has_dcc         = false;
    bool      ds_has_rect        = false;
    ClearRect ds_rect            = {};
    float     clear_depth        = 1.0f;
    uint8_t   clear_stencil      = 0u;

    /* Policy override (nullptr => read GARNET_NATIVE_HYBRID_BLIT). */
    const char *hybrid_env_override = nullptr;
};

struct ClearPlan {
    ClearRoute          route                 = ClearRoute::Invalid;
    ClearFallbackReason fallback_reason       = ClearFallbackReason::None;
    bool                clear_color0          = false;
    bool                clear_depth           = false;
    bool                clear_stencil         = false;
    bool                forbids_cp_dma        = false;
    uint32_t            gfx_pass_count        = 0u;
    uint32_t            cb_db_flushes_saved   = 0u;
    uint32_t            ds_aspect_mask        = 0u; /* bit0=depth, bit1=stencil */
    ClearRect           color0_effective_rect = {};
    ClearRect           ds_effective_rect     = {};
};

struct FusedClearCommand {
    bool      valid                 = false;
    bool      single_pass_fused     = false;
    bool      clear_color0          = false;
    bool      clear_depth           = false;
    bool      clear_stencil         = false;
    bool      forbids_cp_dma        = false;
    uint64_t  color0_gpu_va         = 0ull;
    uint64_t  ds_gpu_va             = 0ull;
    uint32_t  color0_rgba_bits[4]   = {};
    uint32_t  db_depth_clear_bits   = 0u;
    uint32_t  db_stencil_clear_val  = 0u;
    ClearRect scissor_rect          = {};
    uint32_t  layer_count           = 0u;
    uint32_t  sample_count          = 0u;
    uint32_t  flush_count_after     = 0u;
};

ClearPlan plan_clear(const ClearPassRequest &req);
bool build_fused_clear_cmd(const ClearPassRequest &req, FusedClearCommand &out_cmd);

/* ---- 3. Texture Copy Router (Raw-View Tiled 2D + DCC Depth Iron Rule) ---- */
enum class BlitRouteKind : uint8_t {
    Invalid                   = 0u,
    RawViewTiled2DCopy        = 1u,
    DbFullscreenDepthDrawCopy = 2u, /* Mandatory for ANY DCC depth/stencil copy */
    ComputeTexCopy            = 3u,
    SdmaLinearCopy            = 4u,
    SdmaTiledToTiled          = 6u,
    CpDmaLinearCopy           = 5u, /* Strictly non-DCC, non-depth/stencil, linear only */
};

enum class TexCopyRouteReason : uint8_t {
    None                     = 0u,
    DccDepthIronRule         = 1u,
    RawViewSameBppTiled2D    = 2u,
    DisabledByKillSwitch     = 3u,
    BppMismatch              = 4u,
    BlockDimMismatch         = 5u,
    TileModeMismatch         = 6u,
    DccCompatibilityMismatch = 7u,
    MipLevelMismatch         = 8u,
    SampleCountMismatch      = 9u,
    Non2DSurface             = 10u,
    DepthStencilNoDcc        = 11u,
    UnsupportedBpp           = 12u,
    LinearSameBpp            = 13u,
    InvalidRequest           = 14u,
};

struct TiledSdmaPacket {
    uint32_t dwords = 0;
    uint32_t data[GM_NATIVE_SDMA7_TILED_SW_DCC_DWORDS] = {};

    bool valid() const {
        constexpr uint32_t copy = GM_NATIVE_SDMA7_OP_COPY;
        if (dwords == GM_NATIVE_SDMA7_TILED_SW_DWORDS)
            return (data[0] & ~(1u << 31)) == (copy | (GM_NATIVE_SDMA7_SUBOP_COPY_TILED_SUB_WIN << 8));
        return dwords == GM_NATIVE_SDMA7_T2T_DWORDS &&
               data[0] == (copy | (GM_NATIVE_SDMA7_SUBOP_COPY_T2T_SUB_WIN << 8));
    }
};

struct TexSurfaceDesc {
    bool     single_level_2d  = false;
    uint8_t  tile_swizzle     = 0u;
    uint64_t gpu_va           = 0ull;
    uint32_t width            = 0u;
    uint32_t height           = 0u;
    uint32_t depth            = 1u;
    uint32_t array_layers     = 1u;
    uint32_t mip_level        = 0u;
    uint32_t array_slice      = 0u;
    uint32_t sample_count     = 1u;
    uint32_t mtl_pixel_format = 0u;
    uint32_t bpp              = 0u; /* Bytes per pixel or per compressed block */
    uint32_t block_dim        = 1u; /* 1 uncompressed, 4 BC/ASTC */
    uint8_t  swizzle_mode     = 0u; /* 0 linear, 3 SW_64KB_2D */
    bool     is_linear        = false;
    bool     is_private       = true;
    bool     has_dcc          = false;
    bool     is_depth         = false;
    bool     is_stencil       = false;
    bool     is_read_only     = false;
};

struct TexCopyRouteRequest {
    TexSurfaceDesc src;
    TexSurfaceDesc dst;
    uint32_t src_origin_x = 0u;
    uint32_t src_origin_y = 0u;
    uint32_t src_origin_z = 0u;
    uint32_t dst_origin_x = 0u;
    uint32_t dst_origin_y = 0u;
    uint32_t dst_origin_z = 0u;
    uint32_t width        = 0u;
    uint32_t height       = 0u;
    uint32_t depth        = 1u;
    uint32_t slice_count  = 1u;

    uint32_t sdma_active_instance_count = 1u; /* Fail-closed to SDMA0 */
    bool     prefer_cp_dma_for_linear   = false;
    const char *hybrid_env_override     = nullptr;
    const char *sdma_dual_env_override  = nullptr;
    SdmaEngineRouter *sdma_router       = nullptr; /* Optional shared balancer */
};

struct LinearSdmaPacket {
    uint32_t data[GM_NATIVE_SDMA7_LINEAR_SW_DWORDS] = {};
    uint32_t dwords = 0u;
    bool valid() const { return dwords == GM_NATIVE_SDMA7_LINEAR_SW_DWORDS; }
};

/* Build a 13-DW GFX12 SDMA v7.0 COPY_LINEAR_SUB_WINDOW packet when src/dst VAs
 * and pitches are 4B-aligned and extents fit hardware limits. Returns false on
 * any alignment/bounds mismatch so callers fall back cleanly. */
bool build_linear_sub_window_packet(const gm_native_sdma7_linear_sw_op_t &op,
                                    LinearSdmaPacket &out);

struct TexCopyRoutePlan {
    TiledSdmaPacket         tiled;
    BlitRouteKind           route                 = BlitRouteKind::Invalid;
    TexCopyRouteReason      reason                = TexCopyRouteReason::InvalidRequest;
    gm_native_blit_status_t status                = GM_NATIVE_BLIT_ERR_INVALID_ARG;
    uint32_t                raw_view_bpp          = 0u;
    uint32_t                raw_view_mtl_format   = 0u;
    uint32_t                sdma_engine           = 0u;
    uint32_t                dispatch_groups[3]    = {0u, 0u, 0u};
    bool                    avoids_staging_bounce = false;
    bool                    forbids_cp_dma        = true; /* Fail-closed default */
};

/* Maps valid uncompressed/raw bpp (1, 2, 4, 8, 16) to bit-identical UINT format. */
uint32_t raw_view_format_for_bpp(uint32_t bpp);

/* True if the surface pair MUST forbid CP DMA (DCC depth/stencil, DCC, tiled, DS). */
bool tex_copy_forbids_cp_dma(const TexSurfaceDesc &src, const TexSurfaceDesc &dst);

/* Pure hybrid texture-copy router enforcing the DCC depth iron rule FIRST. */
TexCopyRoutePlan plan_tex_copy_route(const TexCopyRouteRequest &req);

/* ---- 4. Buffer / Pitched Copy Router (`buf_copy_plane4` vs SDMA vs vec16) ---- */
enum class BufCopyRouteKind : uint8_t {
    Invalid       = 0u,
    Plane4Compute = 1u,
    SdmaLinear    = 2u,
    ComputeVec16  = 3u,
    ComputeByte   = 4u,
};

struct PitchedBufCopyRouteRequest {
    gm_native_buf_copy_plane4_req_t copy = {};
    bool     involves_dcc_depth          = false; /* Defense-in-depth guard */
    uint32_t sdma_active_instance_count  = 1u;
    const char *hybrid_env_override      = nullptr;
    const char *sdma_dual_env_override   = nullptr;
    SdmaEngineRouter *sdma_router        = nullptr;
};

struct PitchedBufCopyRoutePlan {
    BufCopyRouteKind                 route          = BufCopyRouteKind::Invalid;
    gm_native_blit_status_t          status         = GM_NATIVE_BLIT_ERR_INVALID_ARG;
    gm_native_buf_copy_plane4_plan_t plane4_plan    = {};
    uint32_t                         sdma_engine    = 0u;
    bool                             forbids_cp_dma = true;
};

PitchedBufCopyRoutePlan plan_pitched_buf_copy_route(const PitchedBufCopyRouteRequest &req);

/* ---- 5. Buffer <-> Texture Blit Route Planner (Linear SDMA / Tiled SDMA7 / DCC Depth) ---- */
enum class BufTexBlitRouteKind : uint8_t {
    Invalid                   = 0u,
    SdmaLinearCopy            = 1u,
    SdmaTiledSubWindow        = 2u,
    ComputeBufTex             = 3u,
    DbFullscreenDepthDrawCopy = 4u, /* Mandatory for ANY depth/stencil surface */
};

struct BufTexBlitRoutePlan {
    BufTexBlitRouteKind           route           = BufTexBlitRouteKind::Invalid;
    gm_native_blit_status_t       status          = GM_NATIVE_BLIT_ERR_INVALID_ARG;
    gm_native_blit_buf_tex_plan_t buf_tex_plan    = {};
    TiledSdmaPacket               tiled;
    uint32_t                      sdma_engine     = 0u;
    bool                          forbids_cp_dma  = true; /* Fail-closed default */
    const char                   *detail          = "";
};

BufTexBlitRoutePlan plan_buf_tex_blit_route(const gm_native_blit_buf_tex_req_t &req,
                                            bool is_depth,
                                            bool is_stencil,
                                            uint32_t sdma_active_instance_count = 1u,
                                            const char *hybrid_env_override = nullptr,
                                            const char *sdma_dual_env_override = nullptr,
                                            SdmaEngineRouter *sdma_router = nullptr);

/* Readable diagnostic names for logs and tests. */
const char *clear_route_name(ClearRoute r);
const char *blit_route_name(BlitRouteKind r);
const char *buf_copy_route_name(BufCopyRouteKind r);
const char *buf_tex_blit_route_name(BufTexBlitRouteKind r);

} // namespace gm::native::hybrid

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_HYBRID_BLIT_H */
