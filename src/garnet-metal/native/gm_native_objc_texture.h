/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_texture.h - Hidden-visibility Objective-C++ MTLTexture,
 * MTLSamplerState, and MTLDepthStencilState objects plus texture<->buffer and
 * texture<->texture blit execution helpers backed by gm_native_surface,
 * gm_native_iosurface, and gm_native_mtl_gfx_state.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_TEXTURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_TEXTURE_H

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>

#include "gm_native_copy_pure.h"
#include "gm_native_iosurface.h"
#include "gm_native_mtl_gfx_state.h"
#include "gm_native_objc_objects.h"
#include "gm_native_sync.h"
#include "gm_native_surface.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <vector>

namespace gm::native::mtl {
struct SparseResource;
}

NS_ASSUME_NONNULL_BEGIN

@class GarnetNativeTexture;
@class GarnetNativeSamplerState;
@class GarnetNativeDepthStencilState;
@class GarnetNativeHeap;

/* Names the command buffer whose GPU writes to shared surfaces this thread is submitting. */
struct SurfaceWriteOwner {
    explicit SurfaceWriteOwner(const void *owner);
    ~SurfaceWriteOwner();
    const void *previous;
};

/* Starts a run of passes this thread submits together. Within it, a texture that copies its rows
 * from a buffer does so once, not for every draw that samples it. */
void begin_parent_copy_run();

__attribute__((visibility("hidden")))
@interface GarnetNativeTexture : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly) MTLTextureType textureType;
@property (nonatomic, readonly) MTLPixelFormat pixelFormat;
@property (nonatomic, readonly) NSUInteger width;
@property (nonatomic, readonly) NSUInteger height;
@property (nonatomic, readonly) NSUInteger depth;
@property (nonatomic, readonly) NSUInteger mipmapLevelCount;
@property (nonatomic, readonly) NSUInteger arrayLength;
@property (nonatomic, readonly) NSUInteger sampleCount;
@property (nonatomic, readonly) MTLTextureUsage usage;
@property (nonatomic, readonly) MTLStorageMode storageMode;
@property (nonatomic, readonly) MTLCPUCacheMode cpuCacheMode;
@property (nonatomic, readonly) MTLResourceOptions resourceOptions;
@property (nonatomic, readonly, nullable) id heap;
@property (nonatomic, readonly) NSUInteger heapOffset;
@property (nonatomic, readonly) NSUInteger allocatedSize;
@property (nonatomic, readonly, getter=isFramebufferOnly) BOOL framebufferOnly;
@property (nonatomic, readonly, nullable) GarnetNativeTexture *parentTexture;
@property (nonatomic, readonly) NSUInteger parentRelativeLevel;
@property (nonatomic, readonly) NSUInteger parentRelativeSlice;
/* First level and slice counted from the root texture, which owns the memory. */
@property (nonatomic, readonly) NSUInteger gmRootLevel;
@property (nonatomic, readonly) NSUInteger gmRootSlice;
@property (nonatomic, readonly) GarnetNativeTexture *gmRootTexture;
/* For views the driver binds itself: Metal's mipmap generation does not depend on usage flags. */
- (void)gmAllowShaderAccess;
@property (nonatomic, readonly, nullable) IOSurfaceRef iosurface;
@property (nonatomic, readonly) NSUInteger iosurfacePlane;
@property (nonatomic, readonly, nullable) id buffer;
@property (nonatomic, readonly) NSUInteger bufferOffset;
@property (nonatomic, readonly) NSUInteger bufferBytesPerRow;
@property (nonatomic, readonly) MTLTextureSwizzleChannels swizzle;
@property (nonatomic, copy, nullable) NSString *label;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                            iosurface:(IOSurfaceRef)surface
                                plane:(NSUInteger)plane
                                error:(NSError * _Nullable * _Nullable)error;

- (nullable instancetype)initWithHeap:(GarnetNativeHeap *)heap
                                 core:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                   bo:(const gm::native::NativeBuffer &)subBO
                               offset:(NSUInteger)offset
                           heapHandle:(uint64_t)heapHandle
                                error:(NSError * _Nullable * _Nullable)error;

- (nullable instancetype)initWithBuffer:(GarnetNativeBuffer *)buffer
                                   core:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                                 device:(GarnetDevice *)device
                             descriptor:(id)descriptor
                                     bo:(const gm::native::NativeBuffer &)subBO
                                 offset:(NSUInteger)offset
                            bytesPerRow:(NSUInteger)bytesPerRow
                                  error:(NSError * _Nullable * _Nullable)error;

- (void)makeAliasable;
- (BOOL)isAliasable;
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state;

- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level
                slice:(NSUInteger)slice
            withBytes:(const void *)pixelBytes
          bytesPerRow:(NSUInteger)bytesPerRow
        bytesPerImage:(NSUInteger)bytesPerImage;

- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level
            withBytes:(const void *)pixelBytes
          bytesPerRow:(NSUInteger)bytesPerRow;

- (void)getBytes:(void *)pixelBytes
     bytesPerRow:(NSUInteger)bytesPerRow
   bytesPerImage:(NSUInteger)bytesPerImage
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level
           slice:(NSUInteger)slice;

- (void)getBytes:(void *)pixelBytes
     bytesPerRow:(NSUInteger)bytesPerRow
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level;

- (nullable id)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat;
- (nullable id)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                 textureType:(MTLTextureType)textureType
                                      levels:(NSRange)levelRange
                                      slices:(NSRange)sliceRange;
- (nullable id)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                 textureType:(MTLTextureType)textureType
                                      levels:(NSRange)levelRange
                                      slices:(NSRange)sliceRange
                                     swizzle:(MTLTextureSwizzleChannels)swizzle;

/* Internal pure-native accessors (hidden). */
- (uint64_t)gmBaseGpuVA;
- (uint64_t)gmAllocationSize;
- (nullable void *)gmCpuPointer;
- (BOOL)gmIsLinear;
- (BOOL)gmHasIoSurface;
- (uint64_t)gmIoSurfaceAliasKey;
- (BOOL)gmIsReadOnly;
- (BOOL)gmIsIoAccelVram;
- (nullable id)gmIoAccelAnchor;
- (unsigned int)gmIoAccelResourceID;
- (BOOL)gmIsIoSurfaceHostImport;
- (BOOL)gmConsumeIoAccelNeedsGl2Inv;
- (BOOL)gmSyncIoAccelSeedWithSkipPageon:(BOOL)skipPageon
                               forWrite:(BOOL)forWrite
                                  error:(NSError * _Nullable * _Nullable)error;
- (BOOL)gmSyncIoAccelSeedWithSkipPageon:(BOOL)skipPageon
                               forWrite:(BOOL)forWrite
                          outFenceToken:(uint64_t * _Nullable)outFenceToken
                          outFenceValue:(uint64_t * _Nullable)outFenceValue
                                  error:(NSError * _Nullable * _Nullable)error;
- (BOOL)gmPublishIoAccelWriteWithError:(NSError * _Nullable * _Nullable)error;
- (BOOL)gmPublishIoAccelWriteWithSyncobj:(uint32_t)syncobjHandle
                              fenceValue:(uint64_t)fenceValue
                                   error:(NSError * _Nullable * _Nullable)error;
- (BOOL)gmHasHiZ;
- (uint64_t)gmHiZGpuVA;
- (uint64_t)gmHiZMetadataVA;
- (BOOL)gmHiZNeedsInit;
- (void)gmSetHiZValid:(BOOL)valid;
- (void)gmInvalidateHiZ;
- (const gm::native::mtl::ValidatedTexDesc &)gmValidatedDesc;
- (const gm::native::mtl::LinearTexLayout &)gmLinearLayout;
- (const gm::native::NativeSurfaceLayout &)gmSurfaceLayout;
- (const gm::native::IoSurfaceImportPlan &)gmIoSurfacePlan;
/* Sparse storage; null for ordinary textures. */
- (nullable instancetype)initSparseWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                                     device:(GarnetDevice *)device
                                 descriptor:(MTLTextureDescriptor *)descriptor
                                       heap:(nullable GarnetNativeHeap *)heap
                                   pageSize:(NSUInteger)pageSize
                                      error:(NSError * _Nullable * _Nullable)error;
- (std::shared_ptr<gm::native::mtl::SparseResource>)gmSparse;
@property (nonatomic, readonly) BOOL isSparse;

- (BOOL)gmBuildSqImgRsrc:(uint32_t *)outDesc8
                   error:(NSError * _Nullable * _Nullable)error;
- (BOOL)gmBuildAttachmentRsrc:(uint32_t *)outDesc8 level:(uint32_t)level slice:(uint32_t)slice layers:(uint32_t)layers;
- (void)gmInvalidateSqImgRsrcCache;
/* Call when a GPU access is about to be submitted: picks up CPU changes to the surface unless an
 * earlier GPU write is still pending. Each write needs one gmSyncToIoSurface or gmAbandonIoSurfaceWrite. */
- (void)gmBeginIoSurfaceUse:(BOOL)write overwrite:(BOOL)overwrite;
- (void)gmBeginIoSurfaceUse:(BOOL)write
                  overwrite:(BOOL)overwrite
              outFenceToken:(uint64_t * _Nullable)outFenceToken
              outFenceValue:(uint64_t * _Nullable)outFenceValue;
- (void)gmAbandonIoSurfaceWrite;
- (BOOL)gmSyncFromIoSurfaceWithError:(NSError * _Nullable * _Nullable)error;
- (BOOL)gmSyncToIoSurfaceWithError:(NSError * _Nullable * _Nullable)error;
- (BOOL)gmIsRepitchedShadow;
/* Private color memory that only this device's GPU queues can see. */
- (BOOL)gmIsPlainPrivateColor;
- (void)gmSyncFromParentBuffer;
- (void)gmExpectParentChangeNotices;
- (void)gmNoteParentChanged;
- (void)gmBeginRepitchWrite:(BOOL)overwrite;
- (void)gmAbandonRepitchWrite;
- (void)gmSyncToParentBuffer;
- (void)gmFlushRepitchToParentBuffer;

/* Track and wait for GPU writes submitted by another command queue. */
- (void)gmTrackPendingGpuWrite:(gm::native::PendingGpuTicket)ticket;
- (BOOL)gmWaitForPendingGpuWrites:(NSError * _Nullable * _Nullable)error;

@end

/* Passes through anything that is not a native sampler so the setter reports it. */
/* IOSurface pixel format the native texture import expects for an MTLPixelFormat, or 0. */
uint32_t gm_iosurface_fourcc_for_format(uint32_t mtl_fmt);

id _Nullable gm_sampler_with_lod(id _Nullable sampler, float lodMin, float lodMax,
                                 const float * _Nullable bias);

__attribute__((visibility("hidden")))
@interface GarnetNativeSamplerState : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly, copy, nullable) NSString *label;
@property (nonatomic, readonly) BOOL supportArgumentBuffers;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error;

- (void)gmCopySqImgSamp:(uint32_t *)outDesc4;
/* Same sampler with no device, kept by the core for the lifetime of its resource ID. */
- (GarnetNativeSamplerState *)gmStandIn;

/* This sampler with other LOD limits (MTL setSamplerState:lodMinClamp:...); bias nil keeps its own. */
- (nullable GarnetNativeSamplerState *)gmVariantWithLodMin:(float)lodMin max:(float)lodMax
                                                      bias:(const float * _Nullable)bias;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeDepthStencilState : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly, copy, nullable) NSString *label;

- (nullable instancetype)initWithDevice:(GarnetDevice *)device
                             descriptor:(id)descriptor
                                  error:(NSError * _Nullable * _Nullable)error;

- (const gm_native_gfx_depth_stencil_state_t &)gmState;
/* Only argument buffers carry this: unique and nonzero while the state is alive. */
- (MTLResourceID)gpuResourceID;

@end

namespace gm::native::mtl {

/* One side of an image copy: a level and slice of a texture, or memory. x and y are
 * elements (blocks); z is the depth slice of a 3D texture. */
struct CopyEnd {
    GarnetNativeTexture * _Nullable texture = nil;
    NSUInteger level = 0, slice = 0;
    uint32_t x = 0, y = 0, z = 0;
    copy::MemRegion mem;
};

/* Compute copy of `extent` elements of `bpe` bytes; a linear texture is given as memory.
 * Multisampled textures copy all samples, only between themselves. */
NSError * _Nullable submit_image_copy(GarnetDeviceCore &core, const CopyEnd &src, const CopyEnd &dst,
                                       const copy::Extent &extent, uint32_t bpe);

/* The same copy as a dispatch of the command buffer, in order with its other work.
 * `used` is kept alive; `written` is the destination texture, if any. */
NSError * _Nullable append_image_copy_dispatch(GarnetNativeCommandBuffer *cmd, const CopyEnd &src,
                                                const CopyEnd &dst, const copy::Extent &extent, uint32_t bpe,
                                                GarnetNativeTexture * _Nullable written,
                                                const std::vector<id> &used,
                                                const gm_native_bo_access_t * _Nullable bufAccess = nullptr);

/* GPU XR10 pack/unpack compute copy converting between packed Apple XR10 ('w30r' 4B /
 * 'w40a' 8B) and linear RGBA16Float (8B, raw R32G32_UINT view when image-backed).
 * `pack == false` unpacks XR10 -> RGBA16Float; `pack == true` packs RGBA16Float -> XR10. */
NSError * _Nullable submit_xr10_copy(GarnetDeviceCore &core, uint32_t mtlFormat, bool pack,
                                      const CopyEnd &src, const CopyEnd &dst,
                                      const copy::Extent &extent);

NSError * _Nullable append_xr10_copy_dispatch(GarnetNativeCommandBuffer *cmd, uint32_t mtlFormat,
                                               bool pack, const CopyEnd &src, const CopyEnd &dst,
                                               const copy::Extent &extent,
                                               GarnetNativeTexture * _Nullable written,
                                               const std::vector<id> &used,
                                               const gm_native_bo_access_t * _Nullable bufAccess = nullptr);

/* Lazily-imported GPU host BO backing Compute UMQ XR10 IOSurface syncs. */
struct Xr10IosHostCache {
    std::mutex mu;
    gm::native::NativeBuffer bo = {};
    uintptr_t surf_base = 0u;
    size_t alloc_size = 0u;
    bool import_tried = false;
};

void retire_xr10_ios_host_cache(GarnetDeviceCore &core, Xr10IosHostCache &cache,
                                IOSurfaceRef _Nullable surf);

bool sync_buffer_shadow_from_parent(GarnetDeviceCore &core, const ValidatedTexDesc &desc,
                                    uint64_t parentGpuVA, const void * _Nullable parentCpu,
                                    uint64_t parentBpr, bool managedDual,
                                    uint64_t shadowGpuVA, void * _Nullable shadowCpu,
                                    uint64_t shadowBpr, NSError * _Nullable * _Nullable outError);

void sync_buffer_shadow_to_parent(GarnetDeviceCore &core, const ValidatedTexDesc &desc,
                                  uint64_t shadowGpuVA, const void * _Nullable shadowCpu,
                                  uint64_t shadowBpr, uint64_t parentGpuVA,
                                  void * _Nullable parentCpu, uint64_t parentBpr,
                                  bool managedDual);

void sync_xr10_iosurface_rows(GarnetDeviceCore * _Nullable core, Xr10IosHostCache &cache,
                              const ValidatedTexDesc &desc, bool pack,
                              uintptr_t surfBase, size_t allocSize, size_t planeOff,
                              uint32_t iosBytesPerRow, void *iosPlaneCpu,
                              uint64_t fp16GpuVA, void *fp16Cpu, uint32_t fp16Pitch);

/* Texture<->buffer and texture<->texture blit recorders (invoked by BlitCommandEncoder). */
void record_blit_buf_to_tex(GarnetNativeCommandBuffer *cmdBuf,
                            id sourceBuffer, NSUInteger sourceOffset,
                            NSUInteger sourceBytesPerRow, NSUInteger sourceBytesPerImage,
                            MTLSize sourceSize, id destinationTexture,
                            NSUInteger destinationSlice, NSUInteger destinationLevel,
                            MTLOrigin destinationOrigin);

void record_blit_tex_to_buf(GarnetNativeCommandBuffer *cmdBuf,
                            id sourceTexture, NSUInteger sourceSlice,
                            NSUInteger sourceLevel, MTLOrigin sourceOrigin,
                            MTLSize sourceSize, id destinationBuffer,
                            NSUInteger destinationOffset, NSUInteger destinationBytesPerRow,
                            NSUInteger destinationBytesPerImage);

void record_blit_tex_to_tex(GarnetNativeCommandBuffer *cmdBuf,
                            id sourceTexture, NSUInteger sourceSlice,
                            NSUInteger sourceLevel, MTLOrigin sourceOrigin,
                            MTLSize sourceSize, id destinationTexture,
                            NSUInteger destinationSlice, NSUInteger destinationLevel,
                            MTLOrigin destinationOrigin);

} // namespace gm::native::mtl

NS_ASSUME_NONNULL_END

namespace gm::native::mtl {

inline void publish_compute_ioaccel_writes(
    const std::vector<GarnetNativeTexture *> &batchWrittenIoAccel,
    gm::native::NativeTimelineEvent * _Nullable queueTl,
    uint64_t computeTlSig,
    std::vector<GarnetNativeTexture *> &pendingWriteSyncTextures) {
    if (batchWrittenIoAccel.empty() || computeTlSig == 0ull || !queueTl) return;
    const uint32_t pubKh = queueTl->kernel_handle();
    if (pubKh == 0u) return;
    for (GarnetNativeTexture *tex : batchWrittenIoAccel) {
        if (tex && [tex gmPublishIoAccelWriteWithSyncobj:pubKh fenceValue:computeTlSig error:nil]) {
            auto wit = std::find(pendingWriteSyncTextures.begin(), pendingWriteSyncTextures.end(), tex);
            if (wit != pendingWriteSyncTextures.end()) pendingWriteSyncTextures.erase(wit);
        }
    }
}

} // namespace gm::native::mtl

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_TEXTURE_H */
