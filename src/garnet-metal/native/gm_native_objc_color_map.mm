/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_color_map.mm - color attachment maps: what a pipeline inherits.
 */
#import "gm_native_objc_color_map.h"

#import <objc/runtime.h>

static char kColorMapKey;

namespace gm::native::render_detail {

void set_pipeline_inherits_color_map(id pipeline, MTLRenderPipelineColorAttachmentDescriptorArray *targets) {
    uint32_t declared = 0u;
    for (NSUInteger i = 0; i < kColorSlots; ++i)
        if (targets[i].pixelFormat != MTLPixelFormatInvalid) declared |= 1u << i;
    if (pipeline && declared)
        objc_setAssociatedObject(pipeline, &kColorMapKey, @(declared), OBJC_ASSOCIATION_RETAIN);
}

uint32_t pipeline_color_map_declared(id _Nullable pipeline) {
    return pipeline ? [objc_getAssociatedObject(pipeline, &kColorMapKey) unsignedIntValue] : 0u;
}

bool read_color_map(id _Nullable map, uint32_t &out) {
    out = kColorMapIdentity;
    if (!map) return true;
    if (@available(macOS 26.0, *)) {
        if (![map isKindOfClass:MTLLogicalToPhysicalColorAttachmentMap.class]) return false;
        auto *source = static_cast<MTLLogicalToPhysicalColorAttachmentMap *>(map);
        for (NSUInteger i = 0; i < kColorSlots; ++i) {
            const NSUInteger physical = [source getPhysicalIndexForLogicalIndex:i];
            if (physical >= kColorSlots) return false;
            out = color_map_with(out, static_cast<uint32_t>(i), static_cast<uint32_t>(physical));
        }
        return true;
    }
    return false;
}

} // namespace gm::native::render_detail
