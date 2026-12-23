/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_objects_internal.h - Private (hidden-visibility) cross-TU
 * declarations shared solely among gm_native_objc_objects.mm,
 * gm_native_objc_command.mm, and gm_native_objc_encoders.mm.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_OBJECTS_INTERNAL_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_OBJECTS_INTERNAL_H

#import "gm_native_objc_objects.h"
#import "gm_native_objc_counters.h"

#include <cstdint>
#include <vector>

NS_ASSUME_NONNULL_BEGIN

@class GarnetNativeTexture;
@class GarnetNativeSparseTexture;

namespace gm::native::objc_detail {

struct ComputeIcbExecParams {
    uint64_t icb_va = 0ull;
    uint32_t max_commands = 0u;
    uint32_t allowed_mask = 0u;
    uint32_t flags = 0u;
    uint32_t parent_pso_id = 0u;
    uint32_t direct_location = 0u;
    uint32_t direct_length = 0u;
    uint64_t indirect_range_va = 0ull;
    std::vector<uint64_t> parent_vas;
};

__attribute__((visibility("hidden")))
NSInteger status_to_err_code(gm::native::mtl::MtlStatus st);

__attribute__((visibility("hidden")))
NSError * _Nullable gmRunComputeIcbBlock(gm::native::mtl::GarnetDeviceCore &core,
                                         const ComputeIcbExecParams &p,
                                         bool * _Nullable out_unconfirmed = nullptr);

} // namespace gm::native::objc_detail

namespace gm::native::mtl {

struct ComputeDispatchItem {
    GarnetNativeComputePipelineState *pipeline = nil;
    bool hasPrebuiltKernel = false;
    gm::native::NativeCompiledKernel prebuiltKernel;
    uint32_t local[3] = {1u, 1u, 1u};
    uint32_t groups[3] = {1u, 1u, 1u};
    uint32_t grid[3] = {0u, 0u, 0u};
    bool useDispatchThreads = false;
    bool isNonUniform = false;
    std::vector<uint64_t> bufferVAs;
    std::vector<uint32_t> bufferAccessFlags;
    std::vector<gm_native_bo_access_t> bufferRanges;
    std::vector<BindingRef> bindingRefs;
    std::vector<GarnetNativeBuffer *> retainedBuffers;
    uint64_t imageTableVA = 0;
    std::vector<GarnetNativeTexture *> textures;
    std::vector<GarnetNativeSparseTexture *> sparseTextures;
    uint32_t dynamicLdsBytes = 0u;
};

struct BlitCopyItem {
    GarnetNativeBuffer *srcBuf = nil;
    GarnetNativeBuffer *dstBuf = nil;
    uint64_t srcVA = 0ull;
    uint64_t dstVA = 0ull;
    uint64_t size = 0ull;
};

struct BlitFillItem {
    GarnetNativeBuffer *dstBuf = nil;
    uint64_t dstVA = 0ull;
    uint64_t size = 0ull;
    uint8_t value = 0u;
};

} // namespace gm::native::mtl

/* -------------------------------------------------------------------------
 * Internal command-buffer recording bridge (hidden, cross-TU categories)
 * ------------------------------------------------------------------------- */

@interface GarnetNativeCommandBuffer (InternalRecording)
- (void)gmAppendComputeBarrier;
- (void)gmAppendComputeDispatch:(gm::native::mtl::ComputeDispatchItem)item;
- (void)gmAppendBlitCopy:(gm::native::mtl::BlitCopyItem)item;
- (void)gmAppendBlitFill:(gm::native::mtl::BlitFillItem)item;
- (BOOL)gmIsEncoderActive:(id)encoder;
- (void)gmMarkRetirementUnconfirmed;
@end

@interface GarnetNativeComputeCommandEncoder (InternalInit)
- (instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                               device:(GarnetDevice *)device;
- (void)gmSetEndSampleTimestamps:(std::vector<gm::native::mtl::PassSampleRequest>)endSamples;
- (void)gmExecuteComputeIcb:(id)icb
             indirectBuffer:(nullable id)indirectBuffer
             indirectOffset:(NSUInteger)offset
                      range:(NSRange)range
                 isIndirect:(BOOL)isIndirect;
@end

@interface GarnetNativeBlitCommandEncoder (InternalInit)
- (instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                               device:(GarnetDevice *)device;
- (void)gmSetEndSampleTimestamps:(std::vector<gm::native::mtl::PassSampleRequest>)endSamples;
@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_OBJECTS_INTERNAL_H */
