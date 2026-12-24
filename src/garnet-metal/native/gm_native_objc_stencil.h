// SPDX-License-Identifier: MIT
#pragma once

#import "gm_native_objc_texture.h"

namespace gm::native::mtl {

bool has_depth_stencil_aspect(id texture);

/* Depth and stencil planes keep their compression metadata only through the DB, so both are
 * copied by drawing. Any level and slice; multisampled textures only texture to texture. */
void record_depth_stencil_buffer_copy(GarnetNativeCommandBuffer *cmd, bool upload,
                                      id buffer, NSUInteger offset, NSUInteger rowBytes, NSUInteger imageBytes,
                                      id texture, NSUInteger slice, NSUInteger level, MTLOrigin origin,
                                      MTLSize size, MTLBlitOption options);

void record_depth_stencil_texture_copy(GarnetNativeCommandBuffer *cmd,
                                       id source, NSUInteger srcSlice, NSUInteger srcLevel, MTLOrigin from,
                                       id destination, NSUInteger dstSlice, NSUInteger dstLevel, MTLOrigin to,
                                       MTLSize size, MTLBlitOption options);

} // namespace gm::native::mtl
