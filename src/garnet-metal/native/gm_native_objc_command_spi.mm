/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_command_spi.mm - command queue and command buffer properties,
 * descriptors and the MTLCommandQueueSPI surface.
 */
#import <Metal/Metal.h>

#import "gm_native_objc_counters.h"
#import "gm_native_objc_log.h"
#import "gm_native_objc_objects_internal.h"
#import "gm_native_objc_rt.h"
#import "gm_native_objc_sync.h"

static char gm_retire_key;

@implementation GarnetNativeCommandQueue (GarnetNativeSpi)

- (id)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor {
    GarnetNativeCommandBuffer *buffer = [self commandBuffer];
    if (buffer && descriptor) {
        buffer->_unretainedReferences = !descriptor.retainedReferences;
        buffer->_errorOptions = descriptor.errorOptions;
        if (@available(macOS 15.0, *)) {
            if (descriptor.logState) [buffer gmSetLogState:descriptor.logState];
        }
    }
    return buffer;
}

/* Priorities are recorded for the caller; the kernel scheduler has no priority lanes yet. */
- (BOOL)setGPUPriority:(NSUInteger)priority { _gpuPriority = priority; return YES; }
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset {
    (void)offset;
    return [self setGPUPriority:priority];
}
- (NSUInteger)getGPUPriority { return _gpuPriority; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority { _bgPriority = priority; return YES; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(unsigned short)offset {
    (void)offset;
    return [self setBackgroundGPUPriority:priority];
}
- (NSUInteger)getBackgroundGPUPriority { return _bgPriority; }
- (BOOL)_setGPUPriority:(NSUInteger)priority backgroundPriority:(NSUInteger)background {
    _gpuPriority = priority;
    _bgPriority = background;
    return YES;
}

- (BOOL)isOpenGLQueue { return _openGLQueue; }
- (BOOL)skipRender { return _skipRender; }
- (void)setSkipRender:(BOOL)skip { _skipRender = skip; }
- (BOOL)isProfilingEnabled { return _profilingEnabled; }
- (void)setProfilingEnabled:(BOOL)enabled { _profilingEnabled = enabled; }
- (void)setCompletionQueue:(dispatch_queue_t)queue { _completionQueue = queue; }
- (void)setSubmissionQueue:(dispatch_queue_t)queue { _submissionQueue = queue; }
- (void)insertDebugCaptureBoundary {}

- (void)submitCommandBuffers:(const id<MTLCommandBuffer> *)buffers count:(NSUInteger)count {
    for (NSUInteger i = 0; buffers && i < count; ++i) [buffers[i] commit];
}
- (void)completeCommandBuffers:(const id<MTLCommandBuffer> *)buffers count:(NSUInteger)count {
    for (NSUInteger i = 0; buffers && i < count; ++i) [buffers[i] waitUntilCompleted];
}

/* Waits for everything committed so far: both queues are serial and FIFO. */
- (void)finish {
    [self gmFlushHeldCommandBuffers];
    /* Called from a completion handler on the retirement queue: already drained up to here. */
    if ([self gmIsOnRetireQueue]) return;
    dispatch_sync([self gmExecQueue], ^{});
    dispatch_sync([self gmRetireQueue], ^{});
}

- (void)gmMarkRetireQueue {
    dispatch_queue_t retire = [self gmRetireQueue];
    dispatch_queue_set_specific(retire, &gm_retire_key, (__bridge void *)retire, NULL);
}
- (BOOL)gmIsOnRetireQueue {
    return dispatch_get_specific(&gm_retire_key) == (__bridge void *)[self gmRetireQueue];
}

@end

@implementation GarnetNativeCommandBuffer (GarnetNativeSpi)

- (CFTimeInterval)kernelStartTime { return _kernelStartTime.load(); }
- (CFTimeInterval)kernelEndTime { return _kernelEndTime.load(); }
/* Host-clock bounds around submission and retirement, as on the older backend. */
- (CFTimeInterval)GPUStartTime { return _gpuStartTime.load(); }
- (CFTimeInterval)GPUEndTime { return _gpuEndTime.load(); }

- (BOOL)retainedReferences { return !_unretainedReferences; }
- (MTLCommandBufferErrorOption)errorOptions { return (MTLCommandBufferErrorOption)_errorOptions; }
- (NSUInteger)protectionOptions { return _protectionOptions; }
- (void)setProtectionOptions:(NSUInteger)options { _protectionOptions = options; }

/* Debug groups only label captures; there is no GPU-visible effect. */
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}

- (id)computeCommandEncoderWithDispatchType:(MTLDispatchType)dispatchType {
    /* Encoders track hazards themselves, so a concurrent request may run serially. */
    GarnetNativeComputeCommandEncoder *encoder = [self computeCommandEncoder];
    [encoder gmSetDispatchType:dispatchType];
    return encoder;
}

- (id)accelerationStructureCommandEncoderWithDescriptor:(id)descriptor API_AVAILABLE(macos(13.0)) {
    std::vector<gm::native::mtl::PassSampleRequest> start, end;
    NSError *error = nil;
    if (!gm::native::mtl::extract_pass_sample_attachments(descriptor, self.device, start, end, &error)) {
        [self gmRecordEncodeError:error];
        return nil;
    }
    for (const auto &s : start) {
        [self gmAppendSampleTimestamp:s.sampleBuffer sampleIndex:s.sampleIndex dstGpuVA:s.dstGpuVA invL2:NO];
    }
    GarnetNativeAccelerationStructureCommandEncoder *encoder = [self accelerationStructureCommandEncoder];
    [encoder gmSetEndSampleTimestamps:std::move(end)];
    return encoder;
}

- (id)resourceStateCommandEncoderWithDescriptor:(id)descriptor {
    std::vector<gm::native::mtl::PassSampleRequest> start, end;
    NSError *error = nil;
    if (!gm::native::mtl::extract_pass_sample_attachments(descriptor, self.device, start, end, &error)) {
        [self gmRecordEncodeError:error];
        return nil;
    }
    if (!end.empty()) {
        [self gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"resource state passes support start-of-pass sample attachments only")];
        return nil;
    }
    for (const auto &s : start) {
        [self gmAppendSampleTimestamp:s.sampleBuffer sampleIndex:s.sampleIndex dstGpuVA:s.dstGpuVA invL2:NO];
    }
    return [(id<MTLCommandBuffer>)self resourceStateCommandEncoder];
}

- (BOOL)commitAndWaitUntilSubmitted {
    self.gmCallerWaitsForSubmit = YES;
    [self commit];
    if (self.gmLagTicket != 0ull) return self.status != MTLCommandBufferStatusError;
    /* Surfaces the CPU stages are only current after retirement, when scheduling is reported. */
    [self waitUntilScheduled];
    return self.status != MTLCommandBufferStatusError;
}

@end
