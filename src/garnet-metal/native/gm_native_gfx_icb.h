/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_gfx_icb.h - Register state block of one pipeline for indirect
 * command buffer execution: the same encoder calls a normal draw makes,
 * recorded into memory so the expander can copy it into each command.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_GFX_ICB_H
#define GARNET_METAL_NATIVE_GM_NATIVE_GFX_ICB_H

#include "gm_native_gfx_state.h"

#include <memory>
#include <vector>

namespace gm::native {

struct GfxIcbStateBlock {
    /* barrier_dw of barrier PM4, copied for commands with a barrier, then state_dw copied for
     * every command. A pipeline that reads its color targets has its barrier in state_dw. */
    std::vector<uint32_t> dwords;
    uint32_t barrier_dw = 0u;
    uint32_t state_dw = 0u;
    bool post_draw_bop = false;
};

/* live is the pass encoder at the point of execution; it is not modified.
 * When color_targets is non-null, each command flushes the color cache and
 * rebinds the color targets (used for embedded-pipeline ICBs with a color map). */
inline bool build_gfx_icb_state_block(const gm_native_gfx_encoder_t &live,
                                      const gm_native_gfx_pipeline_state_t &pipeline,
                                      const gm_native_gfx_pso_pm4_chunk_t *baked,
                                      const gm_native_gfx_raster_state_t &raster,
                                      const gm_native_gfx_depth_stencil_state_t &depth_stencil,
                                      const gm_native_gfx_blend_state_t *blends,
                                      GfxIcbStateBlock &out,
                                      const gm_native_gfx_color_target_t *color_targets = nullptr,
                                      uint32_t color_target_count = 0u) {
    constexpr uint32_t kCapDw = 2048u;
    std::vector<uint32_t> buf(kCapDw);
    auto chain = std::make_unique<gm_native_gfx_ib_chain_t>();
    gm_native_gfx_ib_chain_init(chain.get(), 0u);
    if (!gm_native_gfx_ib_chain_add_chunk(chain.get(), buf.data(), 0x1000ull, kCapDw))
        return false;
    /* Commands of one execution may overlap, so each draw that reads its color targets
     * or rebinds color slots flushes the color cache first. */
    const bool fetches = pipeline.ps_color_fetch_mask != 0u;
    const bool rebinds_color = (color_targets != nullptr && color_target_count > 0u);
    const bool flush_color = fetches || rebinds_color;
    if (!gm_native_gfx_emit_barrier(chain.get(), GM_NATIVE_BARRIER_L0_COHERENT, flush_color, false,
                                    flush_color))
        return false;
    out.barrier_dw = flush_color ? 0u : chain->chunks[0].len_dw;

    auto enc = std::make_unique<gm_native_gfx_encoder_t>(live);
    enc->chain = chain.get();
    enc->hazard = nullptr;
    enc->enable_shadow = false;
    enc->batch_depth = 0u;
    gm_native_gfx_encoder_reset_shadow(enc.get());
    const bool color_ok =
        rebinds_color
            ? gm_native_gfx_encoder_set_color_targets(enc.get(), color_targets, color_target_count)
            : gm_native_gfx_encoder_set_blend_states(enc.get(), blends, enc->pass_color_enable_mask);
    const bool ok =
        gm_native_gfx_encoder_set_raster_state(enc.get(), &raster) &&
        gm_native_gfx_encoder_set_depth_stencil_state(enc.get(), &depth_stencil) &&
        ((baked && baked->valid)
             ? gm_native_gfx_encoder_bind_baked_pipeline(enc.get(), &pipeline, baked)
             : gm_native_gfx_encoder_set_pipeline(enc.get(), &pipeline)) &&
        color_ok &&
        gm_native_gfx_encoder_emit_binning(enc.get()) &&
        gm_native_gfx_encoder_flush_pending(enc.get());
    if (!ok || chain->overflowed || chain->active_chunk != 0u)
        return false;
    out.state_dw = chain->chunks[0].len_dw - out.barrier_dw;
    out.dwords.assign(buf.begin(), buf.begin() + chain->chunks[0].len_dw);
    out.post_draw_bop =
        (enc->wa.hiz_wa == GM_NATIVE_GFX12_HIZ_WA_PARTIAL && enc->pass_has_hiz) ||
        (enc->wa.has_vrs_export_bug && enc->pass_pipeline_exports_vrs);
    return true;
}

} // namespace gm::native

#endif
