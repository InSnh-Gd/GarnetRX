/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_render_pipeline_spi.h - Facts a render pipeline keeps from its descriptor.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RENDER_PIPELINE_SPI_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RENDER_PIPELINE_SPI_H

#import "gm_native_objc_mesh.h"
#import "gm_native_objc_render.h"
#import "gm_native_objc_tile.h"

NS_ASSUME_NONNULL_BEGIN

@interface NSObject (GmRenderPipelineDescription)
/* Keeps what later queries need: thread limits and the functions of an extensible pipeline. */
- (void)gmSetPipelineDescriptor:(id)descriptor;
/* The Metal 4 descriptor a pipeline came from. */
- (void)gmSetSpecializationDescriptor:(id)descriptor;
@end

NS_ASSUME_NONNULL_END

#endif
