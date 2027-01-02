/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_state_spi.mm - private getters and hints that Metal's base classes normally provide.
 * The native classes do not derive from those, and system frameworks call them without asking first.
 */
#import <Metal/Metal.h>
#import <objc/runtime.h>

#include <mutex>

#import "gm_native_objc_binary_archive.h"
#import "gm_native_objc_objects_internal.h"
#import "gm_native_objc_render.h"
#import "gm_native_objc_rt.h"
#import "gm_native_objc_sparse.h"
#import "gm_native_objc_sync.h"
#import "gm_native_objc_texture.h"

/* barrierAfterQueueStages:beforeStages: is implemented per encoder class (not in
 * GM_ENCODER_SPI) so GarnetNativeRenderCommandEncoder(State) has no category collision
 * and every non-render encoder emits a real command-buffer barrier. */
@class GarnetDevice;
@interface GarnetNativeResourceStateEncoder : NSObject
@property(nonatomic, strong) GarnetNativeCommandBuffer *command;
@end

#define GM_ENCODER_SPI \
    - (void)insertSplit {} \
    - (id)endEncodingAndRetrieveProgramAddressTable { [(id<MTLCommandEncoder>)self endEncoding]; return nil; } \
    - (uint64_t)globalTraceObjectID { return 0u; }

@implementation GarnetNativeRenderCommandEncoder (BaseSpi)
GM_ENCODER_SPI
- (void)addSplitHandler:(id)handler {}
- (BOOL)isMemorylessRender { return NO; }
@end

@implementation GarnetNativeComputeCommandEncoder (BaseSpi)
GM_ENCODER_SPI
/* barrierAfterQueueStages:beforeStages: is implemented on GarnetNativeComputeCommandEncoder
 * in gm_native_objc_encoders.mm with direct access to _cmdBuf and _ended. */
- (void)enableNullBufferBinds:(BOOL)enabled {}
- (void)insertCompressedTextureReinterpretationFlush {}
- (void)insertUncompressedToCompressedFlush {}
- (id)newKernelDebugInfo { return nil; }
- (void)setThreadgroupDistributionMode:(NSInteger)mode {}
- (void)setThreadgroupDistributionModeWithClusterGroupIndex:(uint32_t)index {}
- (void)setThreadgroupPackingDisabled:(BOOL)disabled {}
@end

@implementation GarnetNativeBlitCommandEncoder (BaseSpi)
GM_ENCODER_SPI
- (void)barrierAfterQueueStages:(NSUInteger)after beforeStages:(NSUInteger)before {
    GarnetNativeCommandBuffer *cmd = [self gmLiveCommandBuffer];
    if (!cmd) return;
    if (!after || !before) {
        [cmd gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"a barrier needs stages on both sides")];
        return;
    }
    [cmd gmAppendBarrier];
}
/* Compression state is tracked per texture; these are layout hints. */
- (void)invalidateCompressedTexture:(id)texture {}
- (void)invalidateCompressedTexture:(id)texture slice:(NSUInteger)slice level:(NSUInteger)level {}
- (void)optimizeContentsForTexture:(id)texture readAccessPattern:(NSInteger)pattern readAccessor:(NSInteger)accessor {}
- (void)optimizeContentsForTexture:(id)texture readAccessPattern:(NSInteger)pattern readAccessor:(NSInteger)accessor
                             slice:(NSUInteger)slice level:(NSUInteger)level {}
@end

@implementation GarnetNativeAccelerationStructureCommandEncoder (BaseSpi)
GM_ENCODER_SPI
- (void)barrierAfterQueueStages:(NSUInteger)after beforeStages:(NSUInteger)before {
    static Ivar cmdIvar = class_getInstanceVariable([GarnetNativeAccelerationStructureCommandEncoder class], "_cmdBuf");
    static Ivar endedIvar = class_getInstanceVariable([GarnetNativeAccelerationStructureCommandEncoder class], "_ended");
    if (endedIvar) {
        const auto *raw = reinterpret_cast<const uint8_t *>((__bridge const void *)self);
        if (*reinterpret_cast<const BOOL *>(raw + ivar_getOffset(endedIvar))) return;
    }
    GarnetNativeCommandBuffer *cmd = cmdIvar ? (GarnetNativeCommandBuffer *)object_getIvar(self, cmdIvar) : nil;
    if (!cmd) return;
    if (!after || !before) {
        [cmd gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"a barrier needs stages on both sides")];
        return;
    }
    [cmd gmAppendBarrier];
}
@end

@implementation GarnetNativeResourceStateEncoder (BaseSpi)
GM_ENCODER_SPI
- (void)barrierAfterQueueStages:(NSUInteger)after beforeStages:(NSUInteger)before {
    GarnetNativeCommandBuffer *cmd = self.command;
    if (!cmd) return;
    if (!after || !before) {
        [cmd gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"a barrier needs stages on both sides")];
        return;
    }
    [cmd gmAppendBarrier];
}
@end

@implementation GarnetNativeCommandBuffer (BaseSpi)
- (void)commitWithDeadline:(uint64_t)deadline { [self commit]; }
- (BOOL)commitAndWaitUntilSubmittedWithDeadline:(uint64_t)deadline {
    return [self commitAndWaitUntilSubmitted];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable options:(id)options { [(id<MTLCommandBuffer>)self presentDrawable:drawable]; }
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value agentMask:(uint64_t)mask {
    [(id<MTLCommandBuffer>)self encodeSignalEvent:event value:value];
}
- (void)encodeSignalEventScheduled:(id<MTLEvent>)event value:(uint64_t)value {
    [(id<MTLCommandBuffer>)self encodeSignalEvent:event value:value];
}
- (void)addPurgedResource:(id)resource {}
- (void)addPurgedHeap:(id)heap {}
- (void)setResponsibleTaskIDs:(const uint32_t *)ids count:(uint32_t)count {}
- (void)setSharedIndirectionTable:(BOOL)shared {}
- (BOOL)sharedIndirectionTable { return NO; }
- (uint64_t)globalTraceObjectID { return 0u; }
- (NSUInteger)getListIndex { return 0u; }
- (id)deadlineProfile { return nil; }
/* Frameworks attach their own objects to a command buffer through this.
 * Use a private static mutex rather than @synchronized(self) so callers that lock
 * the command buffer object (such as Unity 6) never deadlock with userDictionary. */
- (NSMutableDictionary *)userDictionary {
    static std::mutex sUserDictMutex;
    std::lock_guard<std::mutex> lock(sUserDictMutex);
    NSMutableDictionary *dictionary = objc_getAssociatedObject(self, @selector(userDictionary));
    if (!dictionary) {
        dictionary = [NSMutableDictionary dictionary];
        objc_setAssociatedObject(self, @selector(userDictionary), dictionary, OBJC_ASSOCIATION_RETAIN);
    }
    return dictionary;
}
- (id)profilingResults { return nil; }
- (id)logs { return nil; }
- (void)setLogs:(id)logs {}
- (id)videoCommandEncoder { return nil; }
- (id)debugCommandEncoder { return nil; }
@end

@implementation GarnetNativeEvent (BaseSpi)
- (BOOL)enableBarrier { return NO; }
- (void)setEnableBarrier:(BOOL)enabled {}
- (BOOL)supportsRollback { return NO; }
@end

@implementation GarnetNativeSharedEvent (BaseSpi)
- (id)IOSurfaceSharedEvent {
    MTLSharedEventHandle *handle = [(id<MTLSharedEvent>)self newSharedEventHandle];
    return handle ? [self gmSystemEvent] : nil;
}
@end

@implementation GarnetNativeSamplerState (BaseSpi)
- (uint64_t)gpuHandle { return ((id<MTLSamplerState>)self).gpuResourceID._impl; }
- (NSUInteger)uniqueIdentifier { return ((id<MTLSamplerState>)self).gpuResourceID._impl; }
- (NSUInteger)resourceIndex { return 0u; }
- (uint64_t)gpuAddress { return 0u; }
- (MTLPixelFormat)pixelFormat { return MTLPixelFormatInvalid; }
@end

@implementation GarnetNativeDepthStencilState (BaseSpi)
- (NSUInteger)resourceIndex { return 0u; }
- (NSUInteger)uniqueIdentifier { return reinterpret_cast<NSUInteger>((__bridge void *)self); }
@end
