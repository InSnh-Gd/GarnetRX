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
                        const std::array<RecordedColorTarget, gm::native::mtl::kGfx12MaxColorTargets> &colors,
                        uint32_t binding, uint32_t layerOff) {
    for (uint32_t i = 0u; i < colors.size(); ++i) {
        const uint32_t attachment = color_map_get(binding, i);
        if (!((mask >> i) & 1u) || attachment >= colors.size() || !colors[attachment].enabled)
            continue; /* the zeroed descriptor reads as 0 */
        const RecordedColorTarget &ct = colors[attachment];
        const uint32_t slice = static_cast<uint32_t>(ct.slice);
        const uint32_t layers = color_fetch_layers(texture_total_slices(ct.texture), slice, layerOff);
        uint32_t *desc = reinterpret_cast<uint32_t *>(stageTable + gm::air::kGmStageTableColorFetchBase + i * 32u);
        if (layers == 0u || ![ct.texture gmBuildAttachmentRsrc:desc level:static_cast<uint32_t>(ct.level)
                                                         slice:slice + layerOff layers:layers]) return false;
    }
    return true;
}

} // namespace gm::native::render_detail
