/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_resource.mm - behaviour shared by the native classes: protocol
 * conformance for all of them, and the MTLResource/MTLAllocation properties that
 * every resource answers the same way. Methods are added only where a class (or
 * its superclass) does not implement its own.
 */
#import <Metal/Metal.h>
#import <objc/runtime.h>

#include <atomic>
#include <cstdlib>
#include <mutex>
#include <os/log.h>
#include <string>

#include "gm_native_managed_lifecycle.h"
#include "gm_native_mem.h"
#import "gm_native_objc_objects.h"
#include "gm_native_objc_resource.h"

@interface NSObject (GarnetNativeResourceProbe)
- (NSUInteger)heapOffset;
- (NSUInteger)allocatedSize;
- (id)heap;
- (MTLStorageMode)storageMode;
- (MTLCPUCacheMode)cpuCacheMode;
- (MTLHazardTrackingMode)hazardTrackingMode;
- (MTLResourceOptions)resourceOptions;
@end

__attribute__((visibility("hidden")))
@interface GarnetNativeResourceState : NSObject {
@public
    std::mutex mu;
    gm::native::NativePurgeableTracker purgeable;
    BOOL aliasable;
    int responsibleProcess;
    uint64_t uid;
}
@end
@implementation GarnetNativeResourceState
@end

static GarnetNativeResourceState *gm_resource_state(id obj) {
    static std::mutex mu;
    static std::atomic<uint64_t> nextUid{1ull};
    static char key;
    std::lock_guard<std::mutex> lock(mu);
    GarnetNativeResourceState *st = objc_getAssociatedObject(obj, &key);
    if (!st) {
        st = [GarnetNativeResourceState new];
        st->uid = nextUid.fetch_add(1ull);
        objc_setAssociatedObject(obj, &key, st, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return st;
}

__attribute__((visibility("hidden")))
@interface GarnetNativeResourceMixin : NSObject
@end

@implementation GarnetNativeResourceMixin

- (id)heap { return nil; }
- (NSUInteger)heapOffset { return 0u; }
- (MTLStorageMode)storageMode { return MTLStorageModePrivate; }
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheModeDefaultCache; }

- (MTLHazardTrackingMode)hazardTrackingMode {
    id heap = [(NSObject *)self heap];
    if ([(NSObject *)self respondsToSelector:@selector(resourceOptions)]) {
        const NSUInteger bits = ([(NSObject *)self resourceOptions] >> MTLResourceHazardTrackingModeShift) & 3u;
        if (bits != MTLHazardTrackingModeDefault) return (MTLHazardTrackingMode)bits;
    }
    /* Metal's default: tracked, except inside a heap, which decides for its resources. */
    return heap ? [(NSObject *)heap hazardTrackingMode] : MTLHazardTrackingModeTracked;
}

- (MTLResourceOptions)resourceOptions {
    NSObject *me = (NSObject *)self;
    return (MTLResourceOptions)(([me storageMode] << MTLResourceStorageModeShift) |
                                ([me cpuCacheMode] << MTLResourceCPUCacheModeShift) |
                                ([me hazardTrackingMode] << MTLResourceHazardTrackingModeShift));
}
- (MTLResourceOptions)unfilteredResourceOptions { return [(NSObject *)self resourceOptions]; }

- (BOOL)isAliasable {
    GarnetNativeResourceState *st = gm_resource_state(self);
    std::lock_guard<std::mutex> lock(st->mu);
    return st->aliasable;
}
- (void)makeAliasable {
    GarnetNativeResourceState *st = gm_resource_state(self);
    std::lock_guard<std::mutex> lock(st->mu);
    st->aliasable = YES;
}

- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    GarnetNativeResourceState *st = gm_resource_state(self);
    std::lock_guard<std::mutex> lock(st->mu);
    return (MTLPurgeableState)st->purgeable.set_state((uint32_t)state);
}
- (BOOL)isPurgeable {
    const MTLPurgeableState cur = [(id<MTLResource>)self setPurgeableState:MTLPurgeableStateKeepCurrent];
    return cur == MTLPurgeableStateVolatile || cur == MTLPurgeableStateEmpty;
}

/* Memory stays charged to the allocating task; KERN_SUCCESS as on the older backend. */
- (int)setOwnerWithIdentity:(uint32_t)identity { (void)identity; return 0; }
- (int)responsibleProcess { return gm_resource_state(self)->responsibleProcess; }
- (void)setResponsibleProcess:(int)pid { gm_resource_state(self)->responsibleProcess = pid; }
- (NSUInteger)protectionOptions { return 0u; }

- (uint64_t)uniqueIdentifier { return gm_resource_state(self)->uid; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ ._impl = gm_resource_state(self)->uid }; }

- (BOOL)doesAliasResource:(id)other {
    if (other == (id)self) return YES;
    NSObject *me = (NSObject *)self;
    id heap = [me heap];
    if (!heap || ![other respondsToSelector:@selector(heap)] || [(NSObject *)other heap] != heap ||
        ![other respondsToSelector:@selector(allocatedSize)]) {
        return NO;
    }
    const NSUInteger a = [me heapOffset], b = [(NSObject *)other heapOffset];
    return a < b + [(NSObject *)other allocatedSize] && b < a + [me allocatedSize];
}
- (BOOL)doesAliasAnyResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count {
    for (NSUInteger i = 0; resources && i < count; ++i) {
        if ([(GarnetNativeResourceMixin *)self doesAliasResource:resources[i]]) return YES;
    }
    return NO;
}
- (BOOL)doesAliasAllResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count {
    for (NSUInteger i = 0; resources && i < count; ++i) {
        if (![(GarnetNativeResourceMixin *)self doesAliasResource:resources[i]]) return NO;
    }
    return resources && count > 0u;
}

/* Reads and writes are not told apart, so write completion also waits for readers. */
- (BOOL)isComplete { return !gm::native::mtl::resource_in_use(self); }
- (BOOL)isWriteComplete { return !gm::native::mtl::resource_in_use(self); }
- (void)waitUntilComplete { gm::native::mtl::resource_wait_until_unused(self); }

@end

namespace gm::native::mtl {

void move_shared_buffer_for_cpu_read(GarnetDeviceCore *core, NativeBuffer &bo, std::mutex &bufferMutex,
                                     const bool &contentsExposed, SharedContentsMoveInput use) {
    if (!core) return;
    {
        std::lock_guard<std::mutex> lock(bufferMutex);
        if (contentsExposed || !bo.is_vram) return;
    }
    static const bool kIsWs = is_current_process_window_server();
    static const char *const kEnv = std::getenv(kSharedReadbackGttEnvVar);
    use.is_window_server = kIsWs;
    use.env_override = kEnv;
    std::lock_guard<std::mutex> runLock(core->runnerMutex);
    std::lock_guard<std::mutex> lock(bufferMutex);
    use.bo_is_vram = bo.is_vram;
    use.contents_exposed = contentsExposed;
    use.gpu_busy = any_command_buffer_in_flight();
    if (!plan_shared_contents_move(use) || !core->runner || !core->runner->is_initialized()) return;
    std::string err;
    if (!core->runner->move_to_host_memory(bo, err)) {
        os_log_error(OS_LOG_DEFAULT, "GarnetMetal: moving a buffer for CPU reads failed: %{public}s", err.c_str());
        return;
    }
    core->gl2CpuWaitEpoch.fetch_add(1ull, std::memory_order_release);
    core->gl2ExternalDirtyGen.fetch_add(1ull, std::memory_order_release);
}

} // namespace gm::native::mtl

static void gm_add_resource_methods(const char *className) {
    Class cls = objc_getClass(className);
    if (!cls) return;
    unsigned int count = 0u;
    Method *methods = class_copyMethodList(GarnetNativeResourceMixin.class, &count);
    for (unsigned int i = 0; i < count; ++i) {
        const SEL sel = method_getName(methods[i]);
        if (!class_getInstanceMethod(cls, sel)) {
            class_addMethod(cls, sel, method_getImplementation(methods[i]),
                            method_getTypeEncoding(methods[i]));
        }
    }
    free(methods);
}

/* Protocol names rather than @protocol(): private and newer-OS ones are skipped when absent. */
static void gm_add_protocols(const char *className, const char *names) {
    Class cls = objc_getClass(className);
    if (!cls) return;
    for (NSString *name in [@(names) componentsSeparatedByString:@" "]) {
        Protocol *proto = objc_getProtocol(name.UTF8String);
        if (proto) class_addProtocol(cls, proto);
    }
}

__attribute__((constructor)) static void gm_native_declare_classes(void) {
    @autoreleasepool {
        static const struct { const char *cls; const char *protocols; bool resource; } kClasses[] = {
            {"GarnetDevice", "MTLDevice MTLDeviceSPI", false},
            {"GarnetNativeBuffer", "MTLBuffer MTLBufferSPI MTLResource MTLResourceSPI MTLAllocation", true},
            {"GarnetNativeTexture", "MTLTexture MTLTextureSPI MTLResource MTLResourceSPI MTLAllocation", true},
            {"GarnetNativeTensor", "MTLTensor MTLResource MTLAllocation", true},
            {"GarnetNativeAccelerationStructure", "MTLAccelerationStructure MTLResource MTLAllocation", true},
            {"GarnetNativeVisibleFunctionTable", "MTLVisibleFunctionTable MTLResource MTLAllocation", true},
            {"GarnetNativeIntersectionFunctionTable", "MTLIntersectionFunctionTable MTLResource MTLAllocation", true},
            {"GarnetNativeIndirectCommandBuffer", "MTLIndirectCommandBuffer MTLResource MTLAllocation", true},
            {"GarnetNativeHeap", "MTLHeap MTLHeapSPI MTLAllocation", true},
            {"GarnetNativeSparseHeap", "MTLHeap MTLHeapSPI MTLAllocation", true},
            {"GarnetNativeSamplerState", "MTLSamplerState MTLSamplerStateSPI", false},
            {"GarnetNativeDepthStencilState", "MTLDepthStencilState", false},
            {"GarnetNativeCommandQueue", "MTLCommandQueue MTLCommandQueueSPI", false},
            {"GarnetNativeCommandBuffer", "MTLCommandBuffer MTLCommandBufferSPI", false},
            {"GarnetNativeBlitCommandEncoder", "MTLBlitCommandEncoder MTLCommandEncoder", false},
            {"GarnetNativeComputeCommandEncoder", "MTLComputeCommandEncoder MTLCommandEncoder", false},
            {"GarnetNativeRenderCommandEncoder", "MTLRenderCommandEncoder MTLCommandEncoder", false},
            {"GarnetNativeResourceStateEncoder", "MTLResourceStateCommandEncoder MTLCommandEncoder", false},
            {"GarnetNativeAccelerationStructureCommandEncoder", "MTLAccelerationStructureCommandEncoder MTLCommandEncoder", false},
            {"GarnetNativeArgumentEncoder", "MTLArgumentEncoder", false},
            {"GarnetNativeIndirectComputeCommand", "MTLIndirectComputeCommand", false},
            {"GarnetNativeFence", "MTLFence", false},
            {"GarnetNativeEvent", "MTLEvent", false},
            {"GarnetNativeSharedEvent", "MTLSharedEvent MTLEvent", false},
            {"GarnetNativeLibrary", "MTLLibrary", false},
            {"GarnetNativeFunction", "MTLFunction", false},
            {"GarnetNativeFunctionHandle", "MTLFunctionHandle", false},
            {"GarnetNativeComputePipelineState", "MTLComputePipelineState MTLAllocation", false},
            {"GarnetNativeRenderPipelineState", "MTLRenderPipelineState MTLAllocation", false},
            {"GarnetNativeMeshRenderPipelineState", "MTLRenderPipelineState MTLAllocation", false},
            {"GarnetNativeTileRenderPipelineState", "MTLRenderPipelineState MTLAllocation", false},
            {"GarnetNativeBinaryArchive", "MTLBinaryArchive", false},
            {"GarnetNativeDynamicLibrary", "MTLDynamicLibrary", false},
            {"GarnetNativeCounter", "MTLCounter", false},
            {"GarnetNativeCounterSet", "MTLCounterSet", false},
            {"GarnetNativeCounterSampleBuffer", "MTLCounterSampleBuffer", false},
            {"GarnetNativeDrawable", "CAMetalDrawable MTLDrawable", false},
            {"GarnetNativeIOCommandQueue", "MTLIOCommandQueue", false},
            {"GarnetNativeIOCommandBuffer", "MTLIOCommandBuffer", false},
            {"GarnetNativeIOFileHandle", "MTLIOFileHandle", false},
            {"GarnetNativeResidencySet", "MTLResidencySet", false},
            {"GarnetNativeMTL4ArgumentTable", "MTL4ArgumentTable", false},
            {"GarnetNativeMTL4CommandAllocator", "MTL4CommandAllocator", false},
            {"GarnetNativeMTL4CommandBuffer", "MTL4CommandBuffer", false},
            {"GarnetNativeMTL4CommandQueue", "MTL4CommandQueue", false},
            {"GarnetNativeMTL4CommitFeedback", "MTL4CommitFeedback", false},
            {"GarnetNativeMTL4Compiler", "MTL4Compiler", false},
            {"GarnetNativeMTL4CompilerTask", "MTL4CompilerTask", false},
            {"GarnetNativeMTL4Archive", "MTL4Archive", false},
            {"GarnetNativeMTL4PipelineDataSetSerializer", "MTL4PipelineDataSetSerializer", false},
            {"GarnetNativeBinaryFunction", "MTL4BinaryFunction", false},
            {"GarnetNativeMTL4ComputeCommandEncoder", "MTL4ComputeCommandEncoder MTL4CommandEncoder", false},
            {"GarnetNativeMTL4RenderEncoder", "MTL4RenderCommandEncoder MTL4CommandEncoder", false},
            {"GarnetNativeMTL4ComputePipelineState", "MTLComputePipelineState MTLAllocation", false},
            {"GarnetNativeMTL4CounterHeap", "MTL4CounterHeap", false},
            {"GarnetNativeFXTemporalScaler", "MTLFXTemporalScaler MTLFXTemporalScalerBase MTLFXFrameInterpolatableScaler", false},
            {"GarnetNativeFXFrameInterpolator", "MTLFXFrameInterpolator MTLFXFrameInterpolatorBase", false},
        };
        for (const auto &e : kClasses) {
            gm_add_protocols(e.cls, e.protocols);
            if (e.resource) gm_add_resource_methods(e.cls);
        }
    }
}
