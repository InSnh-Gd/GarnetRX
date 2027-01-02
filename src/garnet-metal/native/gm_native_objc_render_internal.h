/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_render_internal.h - Private (hidden-visibility) cross-TU
 * declarations shared among the render, mesh and tile pipeline units.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RENDER_INTERNAL_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RENDER_INTERNAL_H

#import "gm_native_objc_render.h"

#include "nm_air_to_nir.h"
#include "gm_mesa_gfx_bridge.h"
#include "gm_native_mrt_selfread_pure.h"

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

NS_ASSUME_NONNULL_BEGIN

namespace gm::native::render_detail {

inline constexpr uint64_t kStageTableAllocBytes = 8192ull;
static_assert(kStageTableAllocBytes == nm::air::kNmStageTableAllocBytes);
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
    uint64_t logVA, /* of the command buffer; 0 = os_log goes nowhere */
    const uint64_t bufVAs[gm::native::mtl::kMaxBufferBindings],
    const uint32_t bufLens[gm::native::mtl::kMaxBufferBindings],
    const std::pair<uint32_t, GarnetNativeTexture *> * _Nullable textures,
    size_t texCount,
    const std::pair<uint32_t, GarnetNativeSamplerState *> * _Nullable samplers,
    size_t sampCount,
    uint32_t * _Nullable texDirty = nullptr, /* see RenderStageArena::alloc_table */
    const std::pair<uint32_t, GarnetNativeTexture *> * _Nullable texOverrides = nullptr,
    size_t texOverrideCount = 0u);

__attribute__((visibility("hidden")))
uint32_t texture_total_slices(GarnetNativeTexture * _Nullable tex);

/* False when two attachments cannot share the depth block: see gm_native_objc_render_ds.mm. */
__attribute__((visibility("hidden")))
bool depth_stencil_share_layout(GarnetNativeTexture * _Nullable depth, uint32_t depthLevel,
                                GarnetNativeTexture * _Nullable stencil, uint32_t stencilLevel);

struct DepthStencilBinding {
    GarnetNativeTexture * _Nullable depth;
    uint32_t depthLevel, depthSlice;
    GarnetNativeTexture * _Nullable stencil;
    uint32_t stencilLevel, stencilSlice;
    uint32_t sampleCount;
    bool layered; /* shaders select layers of the attachments */
    bool hizAllowed;
};

__attribute__((visibility("hidden")))
gm_native_gfx_depth_target_t build_depth_target(const DepthStencilBinding &binding);

/* Reads the positions a pass programs. False when their count or range does not fit the targets. */
__attribute__((visibility("hidden")))
bool read_sample_positions(MTLRenderPassDescriptor *pass, uint32_t sampleCount,
                           gm_native_gfx_sample_positions_t &out);

/* False when a [[color(n)]] input could not get a descriptor at draw time. */
__attribute__((visibility("hidden")))
bool color_inputs_bindable(uint32_t mask, MTLRenderPipelineColorAttachmentDescriptorArray *targets,
                           std::string &err);

/* Tells the fragment stage where the samples are, for interpolateAtSample and friends. */
__attribute__((visibility("hidden")))
void write_stage_sample_positions(uint8_t *stageTable, const gm_native_gfx_sample_positions_t &positions,
                                  uint32_t sampleCount);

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

/* Functions linked into one shader stage. */
struct StageLinks {
    std::vector<std::string> names;
    std::unordered_map<std::string, std::vector<std::string>> groups;
    std::vector<gm::native::NativeExternalLinkedTarget> external;
};

/* Gather a stage's MTLLinkedFunctions and preloaded libraries. */
__attribute__((visibility("hidden")))
bool collect_stage_links(GarnetDevice *device, GarnetNativeFunction *entryFn, id _Nullable linkedObj,
                         NSArray * _Nullable preloadedLibs, StageLinks &out, std::string &outErr);

/* The one AIR to NIR entry for every render stage: applies the function's constants and links on
 * top of the caller's stage options. */
__attribute__((visibility("hidden")))
nir_shader * _Nullable lower_air_func_to_nir(GarnetNativeFunction *fn,
                                             const struct nir_shader_compiler_options *nir_opts,
                                             const StageLinks &links,
                                             nm::air::NmAirLoweringOptions lowOpts,
                                             uint32_t default_wave_size,
                                             nm::air::NmAirNirOutput &out,
                                             std::string &out_error,
                                             gm::native::MrtWritableTexMask * _Nullable out_writable_tex_mask = nullptr);

} // namespace gm::native::render_detail

@interface GarnetNativeRenderPipelineState (RenderInternal)
- (void)gmWriteInlineSamplers:(void *)table fragment:(BOOL)fragment;
- (BOOL)gmFsWritesStencil;
- (const gm::native::MrtWritableTexMask &)gmVsWritableTexMask;
- (const gm::native::MrtWritableTexMask &)gmFsWritableTexMask;
@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RENDER_INTERNAL_H */
