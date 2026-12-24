/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* NGG culling in the vertex stage: the subgroup limits of a culling pipeline and
 * the per-draw state its shader reads from the stage table. */
#pragma once

#include "gm_mesa_gfx_bridge.h"
#include "gm_native_gfx_state.h"
#include "gm_native_render_arena.h"

#include <cstring>

namespace gm::native {

/* Zero limits mean the shader does not cull and the passthrough setup stays. */
inline void apply_ngg_culling(gm_native_gfx_pipeline_state_t &pso, uint32_t maxEsVerts,
                              uint32_t maxGsPrims, uint32_t maxOutVerts) {
    if (maxEsVerts == 0u) return;
    pso.ngg_culling = true;
    /* PRIMS_PER_SUBGRP, VERTS_PER_SUBGRP, PRIM_GRP_SIZE, DIS_PG_SIZE_ADJUST_FOR_STRIP */
    pso.ge_cntl = (maxGsPrims & 0x1FFu) | ((maxEsVerts & 0x1FFu) << 9u) | (256u << 21u) | (1u << 31u);
    pso.ge_max_output_per_subgroup = maxOutVerts;
    pso.ge_ngg_subgrp_cntl = 1u;
}

inline gm::air::GmNggCullState ngg_cull_state_for_draw(const gm_native_gfx_raster_state_t &raster,
                                                       const gm_native_gfx_viewport_t &viewport,
                                                       const gm_native_gfx_viewport_t *all,
                                                       uint32_t viewportCount, uint32_t samples,
                                                       bool customSamplePositions) {
    gm::air::GmNggCullInput in;
    in.front_ccw = raster.front_face == GM_NATIVE_WINDING_CCW;
    in.cull_front = raster.cull_mode == GM_NATIVE_CULL_FRONT;
    in.cull_back = raster.cull_mode == GM_NATIVE_CULL_BACK;
    in.fill_lines = raster.fill_mode == GM_NATIVE_FILL_LINES ||
                    (raster.split_fill_mode && raster.fill_mode_back == GM_NATIVE_FILL_LINES);
    in.rasterizer_discard = raster.rasterizer_discard;
    in.custom_sample_positions = customSamplePositions;
    in.samples = samples;
    in.origin_x = viewport.origin_x;
    in.origin_y = viewport.origin_y;
    in.width = viewport.width;
    in.height = viewport.height;
    /* A shader that selects the viewport may pick one mirrored the other way. */
    for (uint32_t i = 0u; i < viewportCount; ++i)
        in.viewports_disagree |= ((all[i].width < 0.0f) != (all[i].height < 0.0f)) !=
                                 ((viewport.width < 0.0f) != (viewport.height < 0.0f));
    return gm::air::gm_ngg_cull_state(in);
}

inline void write_stage_cull_state(uint8_t *stageTable, const gm::air::GmNggCullState &state) {
    std::memcpy(stageTable + kGmStageTableNggcSettingsOffset, &state.settings, sizeof(state.settings));
    std::memcpy(stageTable + kGmStageTableNggcViewportOffset, state.viewport, sizeof(state.viewport));
}

/* Part of the stage table reuse key: a table written for one state cannot serve another. */
inline StageTableState ngg_cull_reuse_key(const gm::air::GmNggCullState &state) {
    static_assert(sizeof(state) == sizeof(StageTableState));
    StageTableState key;
    std::memcpy(key.data(), &state, sizeof(state));
    return key;
}

} // namespace gm::native
