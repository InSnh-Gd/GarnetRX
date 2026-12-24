/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_tess.h - Hidden-visibility Objective-C++ Tessellation
 * descriptor validation and GarnetNativeRenderCommandEncoder category
 * (default-OFF via GARNET_NATIVE_TESS=1; WindowServer always disabled).
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_TESS_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_TESS_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#import "gm_native_objc_render.h"
#include "gm_mesa_gfx_bridge.h"

NS_ASSUME_NONNULL_BEGIN

namespace gm::native::mtl {

struct TessPipelineMeta {
    bool is_tess_pipeline = false;
    gm::native::TessPipelineConfig config{};
    gm::native::TessEncodedRegs regs{};
    uint32_t patch_type = 1u; /* 1=Tri, 2=Quad */
    uint32_t cp_index_type = 0u; /* 0=None, 1=UInt16, 2=UInt32 */
    uint32_t input_control_points = 0u;
    uint32_t tcs_num_patches = 1u;
    bool fixed_cp_count = false;
    bool zero_control_points = false; /* [[patch(..., 0)]]: draws pass 0, the hardware runs 1 */
    bool factor_per_instance = false;
    uint32_t factor_patch_stride = 0u; /* 0=Constant/PerInstance, 8=Tri, 12=Quad */
    uint32_t max_tess_factor = 16u;
    uint32_t tcs_offchip_layout = 0u;

    /* [[stage_in]] attributes the post-tessellation vertex function reads, which the
     * hull shader fetches through the vertex descriptor. */
    std::shared_ptr<const GmVertexDescriptor> vertex_descriptor;
    uint32_t per_vertex_mask = 0u;
    uint32_t per_patch_mask = 0u;
    int instance_id_patch_slot = -1; /* the hull shader writes [[instance_id]] there */

    /* Compiled direct (!has_patch_index_buf) merged LS+HS program */
    uint64_t hs_code_va = 0ull;
    uint32_t hs_rsrc1 = 0u;
    uint32_t hs_rsrc2 = 0u;
    uint32_t hs_rsrc3 = 0u;
    uint32_t hs_rsrc4 = 0u;

    /* Lazily compiled indirect (patchIndexBuffer uint32) merged LS+HS program */
    uint64_t hs_pidx_code_va = 0ull;
    uint32_t hs_pidx_rsrc1 = 0u;
    uint32_t hs_pidx_rsrc2 = 0u;
    uint32_t hs_pidx_rsrc3 = 0u;
    uint32_t hs_pidx_rsrc4 = 0u;
};

/* Returns YES when descriptor tessellation fields are valid (and enabled if active). */
BOOL validate_tess_render_descriptor(MTLRenderPipelineDescriptor *rpd,
                                     bool isWindowServer,
                                     NSError * _Nullable * _Nullable error);

/* Compile a post-tessellation vertex shader + optional FS via NativeMetal-AMD
 * (gm_mesa_compile_tess_eval_gfx12) plus passthrough merged LS+HS via
 * gm_mesa_compile_tess_ctrl_passthrough_gfx12, uploading HS ISA to NativeCodeHeap. */
GmGfxCompiledPipeline compile_tess_render_pipeline(
    std::shared_ptr<GarnetDeviceCore> core,
    MTLRenderPipelineDescriptor *rpd,
    nir_shader *tesNir,
    nir_shader * _Nullable fsNir,
    const struct radeon_info *radInfo,
    const gm_native_gpu_profile_t &gpuProfile,
    uint32_t sampleCount,
    const std::array<GmColorAttachmentFormat, kGmGfx12MaxColorTargets> &colorFormats,
    const uint8_t colorWriteMasks[kGmGfx12MaxColorTargets],
    bool tesRequiresSimdgroup32,
    bool fsRequiresSimdgroup32,
    const GmVertexDescriptor &vertexDescriptor,
    TessPipelineMeta &outMeta,
    NSError * _Nullable * _Nullable error);

void set_tess_pipeline_meta(GarnetNativeRenderPipelineState *pso,
                            std::shared_ptr<GarnetDeviceCore> core,
                            const TessPipelineMeta &meta);
bool get_tess_pipeline_meta(GarnetNativeRenderPipelineState * _Nullable pso,
                            TessPipelineMeta &outMeta);

/* The hull shader's per-draw fetch table (kGmTessFetchTableBytes). bufferVAs, bufferLengths
 * and dynamicStrides are indexed by vertex buffer binding; unbound bindings are zero. */
void write_tess_fetch_table(const TessPipelineMeta &meta, void *table, uint64_t controlPointIndexVA,
                            const uint64_t *bufferVAs, const uint32_t *bufferLengths,
                            const uint32_t *dynamicStrides);

} // namespace gm::native::mtl

@interface GarnetNativeRenderCommandEncoder (Tessellation)

- (void)setTessellationFactorBuffer:(nullable id)buffer
                             offset:(NSUInteger)offset
                     instanceStride:(NSUInteger)instanceStride;
- (void)setTessellationFactorScale:(float)scale;
- (void)drawPatches:(NSUInteger)numberOfPatchControlPoints
         patchStart:(NSUInteger)patchStart
         patchCount:(NSUInteger)patchCount
   patchIndexBuffer:(nullable id)patchIndexBuffer
patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
      instanceCount:(NSUInteger)instanceCount
       baseInstance:(NSUInteger)baseInstance;
- (void)drawIndexedPatches:(NSUInteger)numberOfPatchControlPoints
                patchStart:(NSUInteger)patchStart
                patchCount:(NSUInteger)patchCount
          patchIndexBuffer:(nullable id)patchIndexBuffer
    patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
   controlPointIndexBuffer:(id)controlPointIndexBuffer
controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset
             instanceCount:(NSUInteger)instanceCount
              baseInstance:(NSUInteger)baseInstance;

@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_TESS_H */
