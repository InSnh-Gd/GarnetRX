/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_sample_positions.mm - sample positions programmed by a render pass.
 */
#import "gm_native_objc_render_internal.h"

#include <cstring>

namespace gm::native::render_detail {

bool read_sample_positions(MTLRenderPassDescriptor *pass, uint32_t sampleCount,
                           gm_native_gfx_sample_positions_t &out) {
    out = {};
    const NSUInteger count = [pass getSamplePositions:nullptr count:0u];
    if (count == 0u) return true;
    if (count > 8u) return false;
    MTLSamplePosition mtl[8] = {};
    [pass getSamplePositions:mtl count:count];
    float xy[16] = {};
    for (NSUInteger i = 0u; i < count; ++i) {
        xy[i * 2u] = mtl[i].x;
        xy[i * 2u + 1u] = mtl[i].y;
    }
    return gm_native_gfx_sample_positions_init(&out, xy, static_cast<uint32_t>(count), sampleCount);
}

void write_stage_sample_positions(uint8_t *stageTable, const gm_native_gfx_sample_positions_t &positions,
                                  uint32_t sampleCount) {
    const float (*standard)[2] = gm_native_gfx_default_sample_positions(sampleCount);
    if (!standard) return;
    float xy[8][2] = {};
    for (uint32_t i = 0u; i < sampleCount; ++i) {
        for (uint32_t c = 0u; c < 2u; ++c)
            xy[i][c] = positions.count ? static_cast<float>(positions.xy[i][c] + 8) / 16.0f : standard[i][c];
    }
    static_assert(gm::air::kGmStageTableSamplePositionsBase + sizeof(xy) <= kStageTableAllocBytes);
    std::memcpy(stageTable + gm::air::kGmStageTableSamplePositionsBase, xy, sizeof(xy));
}

} // namespace gm::native::render_detail
