/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_hybrid_blit.cpp - Implementation of the pure C++17 Hybrid
 * Blit/Clear router, fused Color0+DS clear planner/builder, private tiled 2D
 * raw-view copy router, 4B pitched `buf_copy_plane4` router, DCC depth iron
 * rule, and multi-SKU SDMA0/1 engine balancer.
 */
#include "gm_native_hybrid_blit.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>

namespace gm::native::hybrid {

namespace {

bool env_flag_enabled(const char *env_name, const char *env_override) {
    const char *val = env_override ? env_override : std::getenv(env_name);
    if (!val || val[0] == '\0')
        return true;
    auto eq_nocase = [](const char *a, const char *b) {
        while (*a && *b) {
            if (std::tolower(static_cast<unsigned char>(*a)) !=
                std::tolower(static_cast<unsigned char>(*b))) {
                return false;
            }
            ++a;
            ++b;
        }
        return *a == '\0' && *b == '\0';
    };
    if (std::strcmp(val, "0") == 0 ||
        eq_nocase(val, "false") ||
        eq_nocase(val, "off") ||
        eq_nocase(val, "no")) {
        return false;
    }
    return true;
}

bool is_valid_sample_count(uint32_t samples) {
    return samples == 1u || samples == 2u || samples == 4u || samples == 8u;
}

bool is_valid_raw_bpe(uint32_t bpp) {
    return bpp == 1u || bpp == 2u || bpp == 4u || bpp == 8u || bpp == 16u;
}

bool is_ds_mtl_format(uint32_t fmt) {
    return fmt == 250u || /* Depth16Unorm */
           fmt == 252u || /* Depth32Float */
           fmt == 253u || /* Stencil8 */
           fmt == 255u || /* Depth24Unorm_Stencil8 */
           fmt == 260u || /* Depth32Float_Stencil8 */
           fmt == 261u;   /* X32_Stencil8 */
}

bool is_color_mtl_format(uint32_t fmt) {
    switch (fmt) {
        case 1u:
        case 10u: case 11u: case 12u: case 13u: case 14u:
        case 20u: case 22u: case 23u: case 24u: case 25u:
        case 30u: case 31u: case 32u: case 33u: case 34u:
        case 53u: case 54u: case 55u:
        case 60u: case 62u: case 63u: case 64u: case 65u:
        case 70u: case 71u: case 72u: case 73u: case 74u:
        case 80u: case 81u:
        case 90u: case 91u: case 92u: case 93u: case 94u:
        case 103u: case 104u: case 105u:
        case 110u: case 112u: case 113u: case 114u: case 115u:
        case 123u: case 124u: case 125u:
        case 130u: case 131u: case 132u: case 133u: case 134u: case 135u:
        case 140u: case 141u: case 142u: case 143u:
        case 150u: case 151u: case 152u: case 153u:
            return true;
        default:
            return false;
    }
}

bool ds_format_has_depth(uint32_t fmt) {
    return fmt == 250u || fmt == 252u || fmt == 255u || fmt == 260u;
}

bool ds_format_has_stencil(uint32_t fmt) {
    return fmt == 253u || fmt == 255u || fmt == 260u || fmt == 261u;
}

bool rect_in_bounds(const ClearRect &r, uint32_t w, uint32_t h) {
    if (r.width == 0u || r.height == 0u)
        return false;
    return static_cast<uint64_t>(r.x) + static_cast<uint64_t>(r.width) <= static_cast<uint64_t>(w) &&
           static_cast<uint64_t>(r.y) + static_cast<uint64_t>(r.height) <= static_cast<uint64_t>(h);
}

bool rect_equal(const ClearRect &a, const ClearRect &b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

uint32_t float_to_bits(float v) {
    uint32_t bits = 0u;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

} // namespace

bool hybrid_blit_env_enabled(const char *env_override) {
    return env_flag_enabled(kEnvHybridBlit, env_override);
}

bool sdma_dual_env_enabled(const char *env_override) {
    return env_flag_enabled(kEnvSdmaDual, env_override);
}

/* ---- 1. Multi-SKU SDMA0/1 Router ---- */

uint32_t SdmaEngineRouter::sanitize_active_instance_count(uint32_t reported_count) {
    if (reported_count <= 1u)
        return 1u;
    return std::min(reported_count, GM_NATIVE_SDMA_MAX_INSTANCES);
}

SdmaEngineRouter::SdmaEngineRouter(uint32_t sdma_active_instance_count,
                                   const char *dual_env_override)
    : active_instances_(sanitize_active_instance_count(sdma_active_instance_count)),
      dual_enabled_(sdma_dual_env_enabled(dual_env_override)) {
    effective_instances_ = (active_instances_ >= 2u && dual_enabled_) ? 2u : 1u;
}

SdmaEngineRouter SdmaEngineRouter::for_gc_version(uint32_t gc_version,
                                                  const char *dual_env_override,
                                                  uint32_t reported_sdma_count) {
    const uint32_t count = (reported_sdma_count > 0u)
        ? reported_sdma_count
        : gm_native_sdma_instance_count_for_gc(gc_version);
    return SdmaEngineRouter(count, dual_env_override);
}

void SdmaEngineRouter::reset() {
    rr_cursor_ = 0u;
    for (uint32_t i = 0u; i < GM_NATIVE_SDMA_MAX_INSTANCES; ++i) {
        inflight_bytes_[i] = 0ull;
        assigned_bytes_[i] = 0ull;
        assigned_ops_[i] = 0ull;
    }
}

uint32_t SdmaEngineRouter::select_engine(uint64_t estimated_bytes) {
    uint32_t chosen = GM_NATIVE_SDMA_ENGINE_0;
    if (effective_instances_ >= 2u) {
        const uint64_t load0 = inflight_bytes_[0];
        const uint64_t load1 = inflight_bytes_[1];
        if (load0 < load1) {
            chosen = GM_NATIVE_SDMA_ENGINE_0;
        } else if (load1 < load0) {
            chosen = GM_NATIVE_SDMA_ENGINE_1;
        } else {
            chosen = rr_cursor_ & 1u;
        }
        rr_cursor_ = (chosen + 1u) & 1u;
    }
    inflight_bytes_[chosen] += estimated_bytes;
    assigned_bytes_[chosen] += estimated_bytes;
    assigned_ops_[chosen] += 1ull;
    return chosen;
}

void SdmaEngineRouter::complete_bytes(uint32_t engine, uint64_t bytes) {
    if (engine >= effective_instances_)
        return;
    if (bytes >= inflight_bytes_[engine]) {
        inflight_bytes_[engine] = 0ull;
    } else {
        inflight_bytes_[engine] -= bytes;
    }
}

uint64_t SdmaEngineRouter::engine_ops(uint32_t engine) const {
    return (engine < GM_NATIVE_SDMA_MAX_INSTANCES) ? assigned_ops_[engine] : 0ull;
}

uint64_t SdmaEngineRouter::engine_bytes(uint32_t engine) const {
    return (engine < GM_NATIVE_SDMA_MAX_INSTANCES) ? assigned_bytes_[engine] : 0ull;
}

/* ---- 2. Fused Color0 + Depth/Stencil Clear Planner & Builder ---- */

ClearPlan plan_clear(const ClearPassRequest &req) {
    ClearPlan plan{};
    const bool want_c = req.has_color0 && req.color0_clear;
    const bool want_d = req.has_depth && req.depth_clear;
    const bool want_s = req.has_stencil && req.stencil_clear;
    const bool want_ds = want_d || want_s;

    if (!want_c && !want_ds) {
        plan.route = ClearRoute::NoOp;
        plan.forbids_cp_dma = false;
        return plan;
    }

    plan.forbids_cp_dma = want_ds || req.color0_has_dcc || req.ds_has_dcc;

    /* Validate Color0 when clearing color0. */
    if (want_c) {
        if (req.color0_width == 0u || req.color0_height == 0u || req.color0_layers == 0u ||
            req.color0_mtl_format == 0u || is_ds_mtl_format(req.color0_mtl_format)) {
            plan.fallback_reason = ClearFallbackReason::FormatIncompatible;
            return plan;
        }
        if (!is_valid_sample_count(req.color0_samples)) {
            plan.fallback_reason = ClearFallbackReason::InvalidSampleCount;
            return plan;
        }
        if (req.color0_gpu_va == 0ull || !gm_native_va_is_canonical_48(req.color0_gpu_va)) {
            plan.fallback_reason = ClearFallbackReason::NonCanonicalVa;
            return plan;
        }
        plan.color0_effective_rect = req.color0_has_rect
            ? req.color0_rect
            : ClearRect{0u, 0u, req.color0_width, req.color0_height};
        if (!rect_in_bounds(plan.color0_effective_rect, req.color0_width, req.color0_height)) {
            plan.fallback_reason = ClearFallbackReason::RectOutOfBounds;
            return plan;
        }
    }

    /* Validate DS when clearing depth and/or stencil. */
    if (want_ds) {
        if (req.ds_width == 0u || req.ds_height == 0u || req.ds_layers == 0u ||
            !is_ds_mtl_format(req.ds_mtl_format)) {
            plan.fallback_reason = ClearFallbackReason::FormatIncompatible;
            return plan;
        }
        if ((want_d && !ds_format_has_depth(req.ds_mtl_format)) ||
            (want_s && !ds_format_has_stencil(req.ds_mtl_format))) {
            plan.fallback_reason = ClearFallbackReason::DepthStencilAspectMissing;
            return plan;
        }
        if (!is_valid_sample_count(req.ds_samples)) {
            plan.fallback_reason = ClearFallbackReason::InvalidSampleCount;
            return plan;
        }
        if (req.ds_gpu_va == 0ull || !gm_native_va_is_canonical_48(req.ds_gpu_va)) {
            plan.fallback_reason = ClearFallbackReason::NonCanonicalVa;
            return plan;
        }
        plan.ds_effective_rect = req.ds_has_rect
            ? req.ds_rect
            : ClearRect{0u, 0u, req.ds_width, req.ds_height};
        if (!rect_in_bounds(plan.ds_effective_rect, req.ds_width, req.ds_height)) {
            plan.fallback_reason = ClearFallbackReason::RectOutOfBounds;
            return plan;
        }
    }

    plan.clear_color0 = want_c;
    plan.clear_depth = want_d;
    plan.clear_stencil = want_s;
    plan.ds_aspect_mask = (want_d ? 1u : 0u) | (want_s ? 2u : 0u);

    if (want_c && !want_ds) {
        plan.route = ClearRoute::Color0Only;
        plan.gfx_pass_count = 1u;
        return plan;
    }
    if (!want_c && want_ds) {
        plan.route = ClearRoute::DsOnly;
        plan.gfx_pass_count = 1u;
        return plan;
    }

    /* Both Color0 and DS want clear: check fused single-pass eligibility. */
    if (!hybrid_blit_env_enabled(req.hybrid_env_override)) {
        plan.route = ClearRoute::SplitColor0AndDs;
        plan.fallback_reason = ClearFallbackReason::DisabledByKillSwitch;
        plan.gfx_pass_count = 2u;
        return plan;
    }
    if (req.color0_width != req.ds_width || req.color0_height != req.ds_height) {
        plan.route = ClearRoute::SplitColor0AndDs;
        plan.fallback_reason = ClearFallbackReason::GeometryMismatch;
        plan.gfx_pass_count = 2u;
        return plan;
    }
    if (req.color0_layers != req.ds_layers) {
        plan.route = ClearRoute::SplitColor0AndDs;
        plan.fallback_reason = ClearFallbackReason::LayerCountMismatch;
        plan.gfx_pass_count = 2u;
        return plan;
    }
    if (req.color0_samples != req.ds_samples) {
        plan.route = ClearRoute::SplitColor0AndDs;
        plan.fallback_reason = ClearFallbackReason::SampleCountMismatch;
        plan.gfx_pass_count = 2u;
        return plan;
    }
    if (!rect_equal(plan.color0_effective_rect, plan.ds_effective_rect)) {
        plan.route = ClearRoute::SplitColor0AndDs;
        plan.fallback_reason = ClearFallbackReason::ClearRectMismatch;
        plan.gfx_pass_count = 2u;
        return plan;
    }

    plan.route = ClearRoute::FusedColor0DsSinglePass;
    plan.fallback_reason = ClearFallbackReason::None;
    plan.gfx_pass_count = 1u;
    plan.cb_db_flushes_saved = 1u;
    return plan;
}

bool build_fused_clear_cmd(const ClearPassRequest &req, FusedClearCommand &out_cmd) {
    out_cmd = {};
    const ClearPlan plan = plan_clear(req);
    if (plan.route != ClearRoute::FusedColor0DsSinglePass &&
        plan.route != ClearRoute::Color0Only &&
        plan.route != ClearRoute::DsOnly) {
        return false;
    }

    out_cmd.valid = true;
    out_cmd.single_pass_fused = (plan.route == ClearRoute::FusedColor0DsSinglePass);
    out_cmd.clear_color0 = plan.clear_color0;
    out_cmd.clear_depth = plan.clear_depth;
    out_cmd.clear_stencil = plan.clear_stencil;
    out_cmd.forbids_cp_dma = plan.forbids_cp_dma;
    out_cmd.color0_gpu_va = plan.clear_color0 ? req.color0_gpu_va : 0ull;
    out_cmd.ds_gpu_va = (plan.clear_depth || plan.clear_stencil) ? req.ds_gpu_va : 0ull;
    for (int i = 0; i < 4; ++i) {
        out_cmd.color0_rgba_bits[i] = float_to_bits(req.color0_rgba[i]);
    }
    out_cmd.db_depth_clear_bits = float_to_bits(req.clear_depth);
    out_cmd.db_stencil_clear_val = static_cast<uint32_t>(req.clear_stencil);
    out_cmd.scissor_rect = plan.clear_color0 ? plan.color0_effective_rect : plan.ds_effective_rect;
    out_cmd.layer_count = plan.clear_color0 ? req.color0_layers : req.ds_layers;
    out_cmd.sample_count = plan.clear_color0 ? req.color0_samples : req.ds_samples;
    out_cmd.flush_count_after = plan.gfx_pass_count;
    return true;
}

/* ---- 3. Texture Copy Router (Raw-View Tiled 2D + DCC Depth Iron Rule) ---- */

uint32_t raw_view_format_for_bpp(uint32_t bpp) {
    switch (bpp) {
        case 1u:  return 13u;  /* R8Uint */
        case 2u:  return 23u;  /* R16Uint */
        case 4u:  return 53u;  /* R32Uint */
        case 8u:  return 103u; /* RG32Uint */
        case 16u: return 123u; /* RGBA32Uint */
        default:  return 0u;
    }
}

bool tex_copy_forbids_cp_dma(const TexSurfaceDesc &src, const TexSurfaceDesc &dst) {
    return src.is_depth || src.is_stencil || dst.is_depth || dst.is_stencil ||
           !is_color_mtl_format(src.mtl_pixel_format) || !is_color_mtl_format(dst.mtl_pixel_format) ||
           src.has_dcc || dst.has_dcc ||
           !src.is_linear || !dst.is_linear ||
           src.swizzle_mode != 0u || dst.swizzle_mode != 0u;
}

/* GFX12 SDMA T2T has no tiling conversion. Restrict both endpoints to
 * single-level color surfaces with aligned 256-byte microtiles. */
static bool build_t2t(const TexCopyRouteRequest &r, TiledSdmaPacket &pkt) {
    const auto eligible = [](const TexSurfaceDesc &s) {
        return s.single_level_2d && !s.has_dcc && s.block_dim == 1u && s.mip_level == 0u &&
               s.array_layers == 1u && s.width <= GM_NATIVE_SDMA7_TILED_MAX_EXTENT_PX &&
               s.height <= GM_NATIVE_SDMA7_TILED_MAX_EXTENT_PX &&
               (s.gpu_va & (GM_NATIVE_SDMA7_TILED_64K_ALIGN - 1u)) == 0u;
    };
    if (!eligible(r.src) || !eligible(r.dst) || r.src.gpu_va == r.dst.gpu_va ||
        r.src.mtl_pixel_format != r.dst.mtl_pixel_format || r.slice_count != 1u)
        return false;
    const unsigned log_bpe = __builtin_ctz(r.src.bpp);
    const unsigned micro_w = 16u >> (log_bpe / 2u);
    const unsigned micro_h = 16u >> ((log_bpe + 1u) / 2u);
    if (((r.src_origin_x | r.dst_origin_x | r.width) % micro_w) ||
        ((r.src_origin_y | r.dst_origin_y | r.height) % micro_h))
        return false;
    const auto emit = [log_bpe](uint32_t *dw, const TexSurfaceDesc &s, uint32_t x, uint32_t y) {
        dw[0] = static_cast<uint32_t>(s.gpu_va) | (static_cast<uint32_t>(s.tile_swizzle) << 8);
        dw[1] = static_cast<uint32_t>(s.gpu_va >> 32);
        dw[2] = x | (y << 16);
        dw[3] = (s.width - 1u) << 16;
        dw[4] = s.height - 1u;
        dw[5] = log_bpe | (GM_NATIVE_SDMA7_SW_64KB_2D << 3);
    };
    pkt.data[0] = GM_NATIVE_SDMA7_OP_COPY | (GM_NATIVE_SDMA7_SUBOP_COPY_T2T_SUB_WIN << 8);
    emit(pkt.data + 1, r.src, r.src_origin_x, r.src_origin_y);
    emit(pkt.data + 7, r.dst, r.dst_origin_x, r.dst_origin_y);
    pkt.data[13] = (r.width - 1u) | ((r.height - 1u) << 16);
    pkt.data[14] = (GM_NATIVE_SDMA7_MALL_POLICY_NT << 20) | (GM_NATIVE_SDMA7_MALL_POLICY_NT << 28);
    pkt.dwords = GM_NATIVE_SDMA7_T2T_DWORDS;
    return true;
}

TexCopyRoutePlan plan_tex_copy_route(const TexCopyRouteRequest &req) {
    TexCopyRoutePlan out{};
    const bool src_ds = is_ds_mtl_format(req.src.mtl_pixel_format);
    const bool dst_ds = is_ds_mtl_format(req.dst.mtl_pixel_format);
    if ((!src_ds && !is_color_mtl_format(req.src.mtl_pixel_format)) ||
        (!dst_ds && !is_color_mtl_format(req.dst.mtl_pixel_format)))
        return out;
    out.forbids_cp_dma = tex_copy_forbids_cp_dma(req.src, req.dst);

    /* Validate common geometry/VA bounds via shared gm_native_blit_plan_tex_copy. */
    gm_native_blit_tex_copy_req_t tq{};
    tq.src_gpu_va = req.src.gpu_va;
    tq.src_width = req.src.width;
    tq.src_height = req.src.height;
    tq.src_depth = req.src.depth;
    tq.src_array_layers = req.src.array_layers;
    tq.src_mip_level = req.src.mip_level;
    tq.src_slice = req.src.array_slice;
    tq.src_origin_x = req.src_origin_x;
    tq.src_origin_y = req.src_origin_y;
    tq.src_origin_z = req.src_origin_z;

    tq.dst_gpu_va = req.dst.gpu_va;
    tq.dst_width = req.dst.width;
    tq.dst_height = req.dst.height;
    tq.dst_depth = req.dst.depth;
    tq.dst_array_layers = req.dst.array_layers;
    tq.dst_mip_level = req.dst.mip_level;
    tq.dst_slice = req.dst.array_slice;
    tq.dst_origin_x = req.dst_origin_x;
    tq.dst_origin_y = req.dst_origin_y;
    tq.dst_origin_z = req.dst_origin_z;

    tq.width = req.width;
    tq.height = req.height;
    tq.depth = req.depth;
    tq.slice_count = req.slice_count;
    tq.bpp = req.src.bpp;
    tq.block_dim = req.src.block_dim;
    tq.dst_read_only = req.dst.is_read_only;

    gm_native_blit_tex_copy_plan_t tplan{};
    const gm_native_blit_status_t st = gm_native_blit_plan_tex_copy(&tq, &tplan);
    out.status = st;
    if (st != GM_NATIVE_BLIT_OK) {
        out.route = BlitRouteKind::Invalid;
        out.reason = TexCopyRouteReason::InvalidRequest;
        return out;
    }

    out.dispatch_groups[0] = tplan.dispatch_groups[0];
    out.dispatch_groups[1] = tplan.dispatch_groups[1];
    out.dispatch_groups[2] = tplan.dispatch_groups[2];

    const bool involves_ds = src_ds || dst_ds || req.src.is_depth || req.src.is_stencil ||
                             req.dst.is_depth || req.dst.is_stencil;
    const bool involves_dcc = req.src.has_dcc || req.dst.has_dcc;

    /*
     * CRITICAL IRON RULE (unconditional, NEVER bypassed by kill-switch):
     * Any copy involving a DCC-compressed depth/stencil surface MUST route
     * through the DB fullscreen depth-write draw-copy path. CP DMA ignores
     * PTE.D and corrupts DCC depth metadata.
     */
    if (involves_ds && involves_dcc) {
        out.route = BlitRouteKind::DbFullscreenDepthDrawCopy;
        out.reason = TexCopyRouteReason::DccDepthIronRule;
        out.avoids_staging_bounce = true;
        out.forbids_cp_dma = true;
        return out;
    }

    /* Non-DCC depth/stencil copies never use CP DMA either. */
    if (involves_ds) {
        out.route = BlitRouteKind::DbFullscreenDepthDrawCopy;
        out.reason = TexCopyRouteReason::DepthStencilNoDcc;
        out.avoids_staging_bounce = true;
        out.forbids_cp_dma = true;
        return out;
    }

    const bool hybrid_on = hybrid_blit_env_enabled(req.hybrid_env_override);
    const uint32_t s_bd = req.src.block_dim ? req.src.block_dim : 1u;
    const uint32_t d_bd = req.dst.block_dim ? req.dst.block_dim : 1u;

    /* Private tiled 2D <-> tiled 2D raw-view fast path. */
    if (req.src.is_private && req.dst.is_private &&
        !req.src.is_linear && !req.dst.is_linear) {
        if (!hybrid_on) {
            out.route = BlitRouteKind::ComputeTexCopy;
            out.reason = TexCopyRouteReason::DisabledByKillSwitch;
            return out;
        }
        if (req.depth > 1u || req.src.depth > 1u || req.dst.depth > 1u) {
            out.route = BlitRouteKind::ComputeTexCopy;
            out.reason = TexCopyRouteReason::Non2DSurface;
            return out;
        }
        if (req.src.sample_count != req.dst.sample_count || req.src.sample_count != 1u) {
            out.route = BlitRouteKind::ComputeTexCopy;
            out.reason = TexCopyRouteReason::SampleCountMismatch;
            return out;
        }
        if (req.src.bpp != req.dst.bpp) {
            out.route = BlitRouteKind::ComputeTexCopy;
            out.reason = TexCopyRouteReason::BppMismatch;
            return out;
        }
        if (s_bd != d_bd) {
            out.route = BlitRouteKind::ComputeTexCopy;
            out.reason = TexCopyRouteReason::BlockDimMismatch;
            return out;
        }
        const uint32_t raw_fmt = raw_view_format_for_bpp(req.src.bpp);
        if (raw_fmt == 0u) {
            out.route = BlitRouteKind::ComputeTexCopy;
            out.reason = TexCopyRouteReason::UnsupportedBpp;
            return out;
        }
        if (req.src.swizzle_mode != req.dst.swizzle_mode ||
            req.src.swizzle_mode != GM_NATIVE_SDMA7_SW_64KB_2D) {
            out.route = BlitRouteKind::ComputeTexCopy;
            out.reason = TexCopyRouteReason::TileModeMismatch;
            return out;
        }
        if (req.src.has_dcc != req.dst.has_dcc) {
            out.route = BlitRouteKind::ComputeTexCopy;
            out.reason = TexCopyRouteReason::DccCompatibilityMismatch;
            return out;
        }
        if (req.src.mip_level != req.dst.mip_level) {
            out.route = BlitRouteKind::ComputeTexCopy;
            out.reason = TexCopyRouteReason::MipLevelMismatch;
            return out;
        }

        if (build_t2t(req, out.tiled)) {
            out.route = BlitRouteKind::SdmaTiledToTiled;
            out.reason = TexCopyRouteReason::None;
            out.avoids_staging_bounce = true;
            return out;
        }
        out.route = BlitRouteKind::RawViewTiled2DCopy;
        out.reason = TexCopyRouteReason::RawViewSameBppTiled2D;
        out.raw_view_bpp = req.src.bpp;
        out.raw_view_mtl_format = raw_fmt;
        out.avoids_staging_bounce = true;
        out.forbids_cp_dma = true;
        return out;
    }

    /* Linear non-DCC non-DS same-bpp path: route through SDMA0/1 (or CP DMA if requested). */
    if (req.src.is_linear && req.dst.is_linear && !out.forbids_cp_dma &&
        req.src.bpp == req.dst.bpp && s_bd == d_bd && is_valid_raw_bpe(req.src.bpp)) {
        if (req.prefer_cp_dma_for_linear) {
            out.route = BlitRouteKind::CpDmaLinearCopy;
            out.reason = TexCopyRouteReason::LinearSameBpp;
            return out;
        }
        const uint64_t est_bytes = static_cast<uint64_t>(req.width) *
                                   static_cast<uint64_t>(req.height) *
                                   static_cast<uint64_t>(req.src.bpp);
        if (req.sdma_router) {
            out.sdma_engine = req.sdma_router->select_engine(est_bytes);
        } else {
            SdmaEngineRouter local(req.sdma_active_instance_count, req.sdma_dual_env_override);
            out.sdma_engine = local.select_engine(est_bytes);
        }
        out.route = BlitRouteKind::SdmaLinearCopy;
        out.reason = TexCopyRouteReason::LinearSameBpp;
        return out;
    }

    /* Fail-closed general fallback: compute texture copy. */
    out.route = BlitRouteKind::ComputeTexCopy;
    out.reason = (req.src.bpp != req.dst.bpp)
        ? TexCopyRouteReason::BppMismatch
        : ((req.src.has_dcc != req.dst.has_dcc)
               ? TexCopyRouteReason::DccCompatibilityMismatch
               : TexCopyRouteReason::TileModeMismatch);
    return out;
}

/* ---- 4. Pitched Buffer Copy Router (`buf_copy_plane4`) ---- */

PitchedBufCopyRoutePlan plan_pitched_buf_copy_route(const PitchedBufCopyRouteRequest &req) {
    PitchedBufCopyRoutePlan out{};
    out.forbids_cp_dma = true;

    /* Defense-in-depth: never route DCC depth through SDMA/CP DMA/linear blit. */
    if (req.involves_dcc_depth) {
        out.route = BufCopyRouteKind::Invalid;
        out.status = GM_NATIVE_BLIT_ERR_INVALID_ARG;
        return out;
    }

    const gm_native_blit_status_t p4_st =
        gm_native_blit_plan_buf_copy_plane4(&req.copy, &out.plane4_plan);
    out.status = p4_st;

    const bool hybrid_on = hybrid_blit_env_enabled(req.hybrid_env_override);
    const uint32_t slices = req.copy.slice_count ? req.copy.slice_count : 1u;
    const uint64_t src_pitch = req.copy.src_row_pitch_bytes
        ? req.copy.src_row_pitch_bytes
        : req.copy.row_bytes;
    const uint64_t dst_pitch = req.copy.dst_row_pitch_bytes
        ? req.copy.dst_row_pitch_bytes
        : req.copy.row_bytes;
    const bool is_tight_contiguous = (req.copy.row_count == 1u && slices == 1u) ||
                                     (src_pitch == req.copy.row_bytes &&
                                      dst_pitch == req.copy.row_bytes);

    if (p4_st == GM_NATIVE_BLIT_ERR_UNALIGNED) {
        out.route = BufCopyRouteKind::ComputeByte;
        return out;
    }
    if (p4_st != GM_NATIVE_BLIT_OK) {
        out.route = BufCopyRouteKind::Invalid;
        return out;
    }

    const bool pitch_unaligned_for_sdma =
        ((src_pitch | dst_pitch) & (kPlane4PitchAlignBytes - 1u)) != 0ull;
    const bool narrow_pitched =
        (!is_tight_contiguous) &&
        (req.copy.row_bytes <= kPlane4NarrowRowBytesThreshold || pitch_unaligned_for_sdma);

    if (hybrid_on && narrow_pitched) {
        out.route = BufCopyRouteKind::Plane4Compute;
        return out;
    }

    if (is_tight_contiguous) {
        out.forbids_cp_dma = false;
        const uint64_t est = out.plane4_plan.total_copy_bytes;
        if (est <= GM_NATIVE_SDMA7_COPY_LINEAR_MAX_BYTES) {
            if (req.sdma_router) {
                out.sdma_engine = req.sdma_router->select_engine(est);
            } else {
                SdmaEngineRouter local(req.sdma_active_instance_count,
                                       req.sdma_dual_env_override);
                out.sdma_engine = local.select_engine(est);
            }
            out.route = BufCopyRouteKind::SdmaLinear;
            return out;
        }
        out.route = BufCopyRouteKind::ComputeVec16;
        return out;
    }

    /* Non-narrow pitched copy with kill-switch disabled falls back to vec16/byte compute. */
    out.route = hybrid_on ? BufCopyRouteKind::Plane4Compute : BufCopyRouteKind::ComputeVec16;
    return out;
}

BufTexBlitRoutePlan plan_buf_tex_blit_route(const gm_native_blit_buf_tex_req_t &req,
                                            bool is_depth,
                                            bool is_stencil,
                                            uint32_t sdma_active_instance_count,
                                            const char *hybrid_env_override,
                                            const char *sdma_dual_env_override,
                                            SdmaEngineRouter *sdma_router) {
    BufTexBlitRoutePlan out{};
    out.forbids_cp_dma = true;

    const gm_native_blit_status_t st = gm_native_blit_plan_buf_tex(&req, &out.buf_tex_plan);
    out.status = st;
    if (st != GM_NATIVE_BLIT_OK) {
        out.route = BufTexBlitRouteKind::Invalid;
        out.detail = "buffer-texture copy validation failed";
        return out;
    }

    /*
     * Unconditional iron rule (never bypassed by kill-switch): depth/stencil
     * surfaces (especially DCC-compressed) must never traverse CP DMA or SDMA.
     */
    if (is_depth || is_stencil) {
        out.buf_tex_plan.sdma_tiled_eligible = false;
        out.route = BufTexBlitRouteKind::DbFullscreenDepthDrawCopy;
        out.forbids_cp_dma = true;
        out.detail = req.tex_has_dcc
            ? "DCC depth/stencil forbids CP DMA/SDMA; requires DB fullscreen depth draw-copy"
            : "depth/stencil forbids CP DMA/SDMA; requires DB fullscreen depth draw-copy";
        return out;
    }

    auto pick_engine = [&](uint64_t est_bytes) -> uint32_t {
        if (sdma_router) {
            return sdma_router->select_engine(est_bytes);
        }
        SdmaEngineRouter local(sdma_active_instance_count, sdma_dual_env_override);
        return local.select_engine(est_bytes);
    };

    if (req.tex_is_linear && !req.tex_has_dcc) {
        out.forbids_cp_dma = false;
        out.sdma_engine = pick_engine(out.buf_tex_plan.min_required_buf_bytes);
        out.route = BufTexBlitRouteKind::SdmaLinearCopy;
        out.detail = "linear non-DCC color copy via SDMA COPY_LINEAR";
        return out;
    }

    /* Never route DCC color textures through un-flagged (PTE.DCC=0) SDMA. */
    if (req.tex_has_dcc) {
        out.route = BufTexBlitRouteKind::ComputeBufTex;
        out.detail = "DCC color surface requires DCC-aware compute/raw-view blit";
        return out;
    }

    const bool hybrid_on = hybrid_blit_env_enabled(hybrid_env_override);
    if (hybrid_on && out.buf_tex_plan.sdma_tiled_eligible && req.bpp > 0u &&
        (out.buf_tex_plan.row_stride_bytes % req.bpp) == 0ull) {
        const uint64_t pitch_px = out.buf_tex_plan.row_stride_bytes / req.bpp;
        const uint64_t slice_px = pitch_px * static_cast<uint64_t>(req.height);
        if (pitch_px > 0ull && pitch_px <= 65536ull &&
            slice_px > 0ull && slice_px <= (1ull << 28u)) {
            gm_native_sdma7_tiled_sw_op_t tsw{};
            tsw.tiled_va = req.tex_gpu_va;
            tsw.linear_va = out.buf_tex_plan.buf_start_va;
            tsw.tiled_x = req.origin_x;
            tsw.tiled_y = req.origin_y;
            tsw.tiled_width = req.tex_width;
            tsw.tiled_height = req.tex_height;
            tsw.linear_x = 0u;
            tsw.linear_y = 0u;
            tsw.linear_pitch_px = static_cast<uint32_t>(pitch_px);
            tsw.linear_slice_pitch_px = static_cast<uint32_t>(slice_px);
            tsw.copy_width = req.width;
            tsw.copy_height = req.height;
            tsw.bpe = static_cast<uint8_t>(req.bpp);
            tsw.swizzle_mode = req.tex_swizzle_mode;
            tsw.detile = (req.dir == GM_NATIVE_BLIT_TEX_TO_BUF);
            tsw.dcc = false;
            if (gm_native_sdma7_build_tiled_sub_window(&tsw, out.tiled.data, &out.tiled.dwords)) {
                out.tiled.data[1] |= static_cast<uint32_t>(req.tile_swizzle) << 8;
                out.sdma_engine = pick_engine(out.buf_tex_plan.min_required_buf_bytes);
                out.route = BufTexBlitRouteKind::SdmaTiledSubWindow;
                out.detail = tsw.detile
                    ? "SDMA7 COPY_TILED_SUB_WINDOW detile (SW_64KB_2D)"
                    : "SDMA7 COPY_TILED_SUB_WINDOW tile (SW_64KB_2D)";
                return out;
            }
        }
    }

    out.route = BufTexBlitRouteKind::ComputeBufTex;
    if (!hybrid_on) {
        out.detail = "hybrid blit disabled by GARNET_NATIVE_HYBRID_BLIT; requires compute tiled blit";
    } else if (req.depth > 1u) {
        out.detail = "3D tiled slice copy requires compute buf_to_tex/tex_to_buf dispatch";
    } else if (req.block_dim > 1u) {
        out.detail = "block-compressed tiled copy requires compute buf_to_tex/tex_to_buf dispatch";
    } else if (req.mip_level > 0u || req.array_slice > 0u) {
        out.detail = "mip/array-slice tiled copy requires compute buf_to_tex/tex_to_buf dispatch";
    } else {
        out.detail = "unaligned or non-SW_64KB_2D tiled copy requires compute buf_to_tex/tex_to_buf dispatch";
    }
    return out;
}

bool build_linear_sub_window_packet(const gm_native_sdma7_linear_sw_op_t &op,
                                    LinearSdmaPacket &out) {
    out = {};
    if (!gm_native_sdma7_build_linear_sub_window(&op, out.data)) {
        return false;
    }
    out.dwords = GM_NATIVE_SDMA7_LINEAR_SW_DWORDS;
    return true;
}

const char *clear_route_name(ClearRoute r) {
    switch (r) {
        case ClearRoute::NoOp:                    return "NoOp";
        case ClearRoute::FusedColor0DsSinglePass: return "FusedColor0DsSinglePass";
        case ClearRoute::SplitColor0AndDs:        return "SplitColor0AndDs";
        case ClearRoute::Color0Only:              return "Color0Only";
        case ClearRoute::DsOnly:                  return "DsOnly";
        case ClearRoute::Invalid:                 return "Invalid";
    }
    return "Unknown";
}

const char *blit_route_name(BlitRouteKind r) {
    switch (r) {
        case BlitRouteKind::Invalid:                   return "Invalid";
        case BlitRouteKind::SdmaTiledToTiled:          return "SdmaTiledToTiled";
        case BlitRouteKind::RawViewTiled2DCopy:        return "RawViewTiled2DCopy";
        case BlitRouteKind::DbFullscreenDepthDrawCopy: return "DbFullscreenDepthDrawCopy";
        case BlitRouteKind::ComputeTexCopy:            return "ComputeTexCopy";
        case BlitRouteKind::SdmaLinearCopy:            return "SdmaLinearCopy";
        case BlitRouteKind::CpDmaLinearCopy:           return "CpDmaLinearCopy";
    }
    return "Unknown";
}

const char *buf_copy_route_name(BufCopyRouteKind r) {
    switch (r) {
        case BufCopyRouteKind::Invalid:       return "Invalid";
        case BufCopyRouteKind::Plane4Compute: return "Plane4Compute";
        case BufCopyRouteKind::SdmaLinear:    return "SdmaLinear";
        case BufCopyRouteKind::ComputeVec16:  return "ComputeVec16";
        case BufCopyRouteKind::ComputeByte:   return "ComputeByte";
    }
    return "Unknown";
}

const char *buf_tex_blit_route_name(BufTexBlitRouteKind r) {
    switch (r) {
        case BufTexBlitRouteKind::Invalid:                   return "Invalid";
        case BufTexBlitRouteKind::SdmaLinearCopy:            return "SdmaLinearCopy";
        case BufTexBlitRouteKind::SdmaTiledSubWindow:        return "SdmaTiledSubWindow";
        case BufTexBlitRouteKind::ComputeBufTex:             return "ComputeBufTex";
        case BufTexBlitRouteKind::DbFullscreenDepthDrawCopy: return "DbFullscreenDepthDrawCopy";
    }
    return "Unknown";
}

} // namespace gm::native::hybrid
