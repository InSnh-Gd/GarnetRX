/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_color_inputs.mm - fragment functions that read their color targets, [[color(n)]].
 */
#import "gm_native_objc_render_encoder_internal.h"

#include <string>

namespace gm::native::render_detail {

bool color_inputs_bindable(uint32_t mask, MTLRenderPipelineColorAttachmentDescriptorArray *targets,
                           bool indirect, std::string &err) {
    static_assert(gm::air::kGmStageTableColorFetchBase + 8u * 32u <= kStageTableAllocBytes);
    if (mask != 0u && indirect) {
        err = "UNSUPPORTED: [[color(n)]] inputs in pipelines for indirect command buffers";
        return false;
    }
    for (uint32_t i = 0u; i < 32u; ++i) {
        if (!((mask >> i) & 1u)) continue;
        if (i < 8u && targets[i].pixelFormat != MTLPixelFormatInvalid) continue;
        err = "the fragment function reads [[color(" + std::to_string(i) +
              ")]], but the pipeline has no such color attachment";
        return false;
    }
    return true;
}

bool write_color_inputs(uint8_t *stageTable, uint32_t mask,
                        const std::array<RecordedColorTarget, gm::native::mtl::kGfx12MaxColorTargets> &colors) {
    for (uint32_t i = 0u; i < colors.size(); ++i) {
        if (!((mask >> i) & 1u) || !colors[i].enabled) continue; /* the zeroed descriptor reads as 0 */
        uint32_t *desc = reinterpret_cast<uint32_t *>(stageTable + gm::air::kGmStageTableColorFetchBase + i * 32u);
        if (![colors[i].texture gmBuildAttachmentRsrc:desc level:static_cast<uint32_t>(colors[i].level)
                                                slice:static_cast<uint32_t>(colors[i].slice)]) return false;
    }
    return true;
}

} // namespace gm::native::render_detail
