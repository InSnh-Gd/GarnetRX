/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_icb_render.h - Render indirect command buffers: the pipeline
 * handle table, CPU command recording and execution inside a render pass.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_ICB_RENDER_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_ICB_RENDER_H

#import "gm_native_objc_icb.h"
#import "gm_native_objc_render.h"

#include "gm_native_gfx_runner.h"
#include "gm_native_icb.h"
#include "gm_native_objc_render_encoder_internal.h"

#include <memory>

namespace gm::native::mtl {

/* One executeCommandsInBuffer recorded in a render pass. */
struct RenderIcbExec {
    GarnetNativeIndirectCommandBuffer *icb = nil;
    uint32_t location = 0u;
    uint32_t length = 0u;
    uint64_t indirectRangeVA = 0ull; /* non-zero: the range is read on the GPU */
    uint32_t parentId = 0u;
    uint64_t logVA = 0ull; /* where os_log of the command buffer goes */
    bool restartOverride = false;
    bool restartEnabled = false;
    uint32_t restartIndex = 0xFFFFFFFFu;
};

/* Returns the id of pipeline, registering it on first use; UINT32_MAX on failure. */
uint32_t register_render_icb_pipeline(GarnetDeviceCore &core,
                                      GarnetNativeRenderPipelineState *pipeline,
                                      uint64_t * _Nullable outHandleVA);

using ColorTargetList =
    std::array<gm::native::render_detail::RecordedColorTarget, kGfx12MaxColorTargets>;
using GfxColorTargetList = std::array<gm_native_gfx_color_target_t, kGfx12MaxColorTargets>;

/* [[color(n)]] mask of every registered pipeline together. */
uint32_t render_icb_color_fetch_mask(GarnetDeviceCore &core);
bool render_icb_writes_memory(GarnetDeviceCore &core);

/* Fills call.icb_prepare for an ExecuteIcb draw. keep receives the buffers the
 * GPU reads and must live until the pass completes. */
void bind_render_icb_prepare(std::shared_ptr<GarnetDeviceCore> core,
                             const gm::native::render_detail::RecordedDraw &draw,
                             uint32_t colorEnableMask, uint32_t passColorEnableMask,
                             uint32_t colorMap, const GfxColorTargetList &passTargets,
                             uint64_t heapVA, uint64_t zeroPageVA,
                             uint32_t ampId, const ColorTargetList &colors, uint32_t colorBinding,
                             uint32_t layerOff, NSMutableArray *keep,
                             gm::native::NativeGfxDrawCall &call);

/* Largest scratch demand of any pipeline an ICB may name. */
uint32_t render_icb_max_scratch(GarnetDeviceCore &core);

} // namespace gm::native::mtl

NS_ASSUME_NONNULL_BEGIN

__attribute__((visibility("hidden")))
@interface GarnetNativeIndirectRenderCommand : NSObject
- (instancetype)initWithCommandBuffer:(GarnetNativeIndirectCommandBuffer *)icb
                                index:(NSUInteger)index;
@end

NS_ASSUME_NONNULL_END

#endif
