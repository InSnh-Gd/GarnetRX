/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_render_internal.h - Private (hidden-visibility) cross-TU
 * declarations shared solely between gm_native_objc_render.mm and
 * gm_native_objc_render_encoder.mm.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RENDER_INTERNAL_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RENDER_INTERNAL_H

#import "gm_native_objc_render.h"

#include "gm_mesa_gfx_bridge.h"

#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

NS_ASSUME_NONNULL_BEGIN

namespace gm::native::render_detail {

inline constexpr uint64_t kStageTableAllocBytes = 8192ull;
inline constexpr uint32_t kStBufVaBase = 0u;
inline constexpr uint32_t kStBufLenBase = 512u;
inline constexpr uint32_t kStTexBase = 1024u;
inline constexpr uint32_t kStSampBase = 5120u;
inline constexpr uint32_t kStVtxStrideBase = 5632u;

__attribute__((visibility("hidden")))
NSInteger status_code(gm::native::mtl::MtlStatus st);

__attribute__((visibility("hidden")))
void populate_stage_table(
    uint8_t *cpu,
    uint64_t zeroPageVA,
    const uint64_t bufVAs[gm::native::mtl::kMaxBufferBindings],
    const uint32_t bufLens[gm::native::mtl::kMaxBufferBindings],
    const std::pair<uint32_t, GarnetNativeTexture *> * _Nullable textures,
    size_t texCount,
    const std::pair<uint32_t, GarnetNativeSamplerState *> * _Nullable samplers,
    size_t sampCount);

__attribute__((visibility("hidden")))
gm_native_gfx_pipeline_state_t meta_to_gfx_pso(const gm::native::mtl::CachedMetaGfxPipeline &m,
                                               uint32_t raster_samples = 1u);

__attribute__((visibility("hidden")))
const gm::native::mtl::CachedMetaGfxPipeline * _Nullable get_clear_meta_pipeline(
    gm::native::mtl::GarnetDeviceCore &core,
    enum radeon_family family,
    uint8_t color_rt_mask,
    const std::array<GmColorAttachmentFormat, kGmGfx12MaxColorTargets> &color_fmts,
    bool clear_depth,
    std::string &out_error);

__attribute__((visibility("hidden")))
const gm::native::mtl::CachedMetaGfxPipeline * _Nullable get_resolve_meta_pipeline(
    gm::native::mtl::GarnetDeviceCore &core,
    enum radeon_family family,
    uint32_t sample_count,
    GmColorAttachmentFormat color_fmt,
    std::string &out_error);

__attribute__((visibility("hidden")))
const gm::native::mtl::CachedMetaGfxPipeline * _Nullable get_stencil_clear_vs_pipeline(
    gm::native::mtl::GarnetDeviceCore &core,
    enum radeon_family family,
    std::string &out_error);

/* Caller holds core.runnerMutex. Lazily compiles and uploads the GFX12 occlusion-query
 * resolve compute kernel for the runtime active render-backend count. */
__attribute__((visibility("hidden")))
const gm::native::NativeCompiledKernel * _Nullable get_occlusion_resolve_kernel(
    gm::native::mtl::GarnetDeviceCore &core,
    enum radeon_family family,
    uint32_t rb_count,
    bool boolean_mode,
    std::string &out_error);

} // namespace gm::native::render_detail

@interface GarnetNativeRenderPipelineState (RenderInternal)
- (void)gmWriteInlineSamplers:(void *)table fragment:(BOOL)fragment;
- (BOOL)gmFsWritesStencil;
@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RENDER_INTERNAL_H */
