// SPDX-License-Identifier: MIT
// State of the Metal 4 encoders, shared between the files that implement them.
#import "gm_native_objc_mtl4.h"
#import "gm_native_objc_compiler.h"
#import "gm_native_objc_objects_internal.h"
#import "gm_native_objc_render.h"
#import "gm_native_objc_rt.h"

#include "gm_native_ai_wmma.h"
#include "gm_native_mtl4.h"

#include <map>

NS_ASSUME_NONNULL_BEGIN

__attribute__((visibility("hidden")))
@interface GarnetNativeMTL4ComputePipelineState : NSObject
@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly) NSUInteger maxTotalThreadsPerThreadgroup;
@property (nonatomic, readonly) NSUInteger threadExecutionWidth;
@property (nonatomic, readonly) NSUInteger staticThreadgroupMemoryLength;
@property (nonatomic, readonly) BOOL isWmmaGemm;
@property (nonatomic, assign) gm::native::mtl::Mtl4MatmulGrid gmMatmulGrid;
@property (nonatomic, strong, nullable) GarnetNativeMTL4ComputePipelineState *gmAlignedVariant;
@property (nonatomic, readonly, copy, nullable) NSString *label;

- (instancetype)initWithWrappedPipeline:(GarnetNativeComputePipelineState *)wrapped;
- (instancetype)initWithWmmaKernel:(const gm::native::NativeCompiledKernel &)kernel
                              spec:(const gm::native::NativeMlxWmmaCompileDesc &)spec
                            device:(GarnetDevice *)device
                             label:(NSString *)label;
- (nullable GarnetNativeComputePipelineState *)gmWrapped;
- (const gm::native::NativeCompiledKernel &)gmWmmaKernel;
- (const gm::native::NativeMlxWmmaCompileDesc &)gmWmmaSpec;
- (NSString *)rdna4MatmulPath;
@end

@interface GarnetNativeMTL4ComputeCommandEncoder () {
    GarnetNativeMTL4CommandBuffer *_cmdBuf;
    GarnetNativeCommandBuffer *_innerCB;
    GarnetNativeComputeCommandEncoder *_innerCompute;
    GarnetNativeBlitCommandEncoder *_innerBlit;
    GarnetNativeMTL4ComputePipelineState *_pipeline;
    GarnetNativeMTL4ArgumentTable *_argTable;
    uint32_t _boundBufferMask;
    /* Applied when the inner compute encoder is created on first dispatch. */
    std::map<NSUInteger, NSUInteger> _tgLengths;
    GarnetNativeMTL4CommandAllocator *_allocator;
    BOOL _ended;
    BOOL _drainAfter;
}
- (BOOL)gmBindComputePipeline;
- (void)dispatchThreadgroupsWithIndirectBuffer:(id)indirectBuffer
                          indirectBufferOffset:(NSUInteger)offset
                         threadsPerThreadgroup:(MTLSize)local;
- (nullable GarnetNativeBlitCommandEncoder *)gmInlineBlit;
@end

@interface GarnetNativeBlitCommandEncoder (GarnetMtl4InlineBlit)
- (void)copyFromBuffer:(id)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
            sourceSize:(MTLSize)sourceSize
             toTexture:(id)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin
               options:(MTLBlitOption)options;
- (void)copyFromTexture:(id)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
               toBuffer:(id)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
 destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
destinationBytesPerImage:(NSUInteger)destinationBytesPerImage
                options:(MTLBlitOption)options;
- (void)copyFromTexture:(id)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
              toTexture:(id)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin
                options:(MTLBlitOption)options;
- (void)copyFromTexture:(id)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
              toTexture:(id)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
             sliceCount:(NSUInteger)sliceCount
             levelCount:(NSUInteger)levelCount;
- (void)copyFromTexture:(id)sourceTexture toTexture:(id)destinationTexture;
- (void)copyIndirectCommandBuffer:(id)source
                      sourceRange:(NSRange)range
                      destination:(id)destination
                 destinationIndex:(NSUInteger)destinationIndex;
- (void)resetCommandsInBuffer:(id)icb withRange:(NSRange)range;
- (void)generateMipmapsForTexture:(id)texture;
@end

@interface GarnetNativeComputeCommandEncoder (GarnetMtl4ThreadgroupMemory)
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)executeCommandsInBuffer:(id)icb withRange:(NSRange)range;
- (void)executeCommandsInBuffer:(id)icb indirectBuffer:(id)range indirectBufferOffset:(NSUInteger)offset;
@end

@interface GarnetNativeMTL4CounterHeap (GarnetMtl4Storage)
- (uint64_t)gmSlotGpuVA:(NSUInteger)index;
- (std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)gmCore;
- (GarnetNativeBuffer *)gmBuffer;
@end

@interface GarnetNativeMTL4ArgumentTable (GarnetMtl4Strides)
/* MTLAttributeStrideStatic keeps the stride of the pipeline's vertex descriptor. */
- (NSUInteger)gmStrideAtIndex:(NSUInteger)index;
- (BOOL)gmUsesAttributeStrides;
- (nullable id)gmStructureAtIndex:(NSUInteger)index;
@end

/* The buffer of `device` that holds [address, address + length), or nil. A length of
 * UINT64_MAX means "to the end of the buffer"; `remaining` receives the usable bytes. */
GarnetNativeBuffer * _Nullable gm_mtl4_buffer_for_address(
    GarnetDevice *device, uint64_t address, uint64_t length, NSUInteger * _Nullable offset,
    uint64_t * _Nullable remaining);

/* Non-empty known stages on both sides and known visibility options. */
extern "C" BOOL gm_mtl4_valid_barrier(NSUInteger after, NSUInteger before, NSUInteger visibility);

/* The structure of `device` with this resource ID, or nil. */
id _Nullable gm_mtl4_structure_for_id(GarnetDevice *device, uint64_t resourceID);

/* Turns a Metal 4 acceleration structure descriptor into the Metal 3 one the builder takes.
 * `forBuild` also resolves the buffers; sizing only needs counts and formats. */
API_AVAILABLE(macos(26.0))
MTLAccelerationStructureDescriptor * _Nullable gm_mtl4_as_descriptor(
    GarnetDevice *device, MTL4AccelerationStructureDescriptor *descriptor, BOOL forBuild,
    NSError * _Nullable * _Nullable error);

NS_ASSUME_NONNULL_END
