/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_color_map.h - color attachment maps of pipelines and encoders.
 */
#import <Metal/Metal.h>

#include "gm_native_color_map_pure.h"

namespace gm::native::render_detail {

/* Records that a pipeline takes the encoder's map, with the logical attachments it declares. */
void set_pipeline_inherits_color_map(id _Nullable pipeline,
                                     MTLRenderPipelineColorAttachmentDescriptorArray *_Nonnull targets);
/* 0 for a pipeline that does not inherit a map. */
uint32_t pipeline_color_map_declared(id _Nullable pipeline);
/* A packed copy of an MTLLogicalToPhysicalColorAttachmentMap; nil is the identity. */
bool read_color_map(id _Nullable map, uint32_t &out);

} // namespace gm::native::render_detail
