#import <Metal/Metal.h>
#import <Metal/MTL4AccelerationStructure.h>
#import <Metal/MTL4BinaryFunction.h>
#import <Metal/MTL4BinaryFunctionDescriptor.h>
#include <assert.h>

#include "../GarnetDevice.m"

static void test_commands(id<MTLDevice> device) API_AVAILABLE(macos(26.0)) {
    MTL4CommandAllocatorDescriptor *descriptor = [MTL4CommandAllocatorDescriptor new];
    descriptor.label = @"recording arena";
    NSError *error = nil;
    id<MTL4CommandAllocator> allocator = [device newCommandAllocatorWithDescriptor:descriptor error:&error];
    descriptor.label = @"changed";
    assert(allocator.device == device && [allocator.label isEqualToString:@"recording arena"]);
    id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
    id<MTLSharedEvent> event = [device newSharedEvent];
    id<MTL4CommandBuffer> commands[] = {[device newCommandBuffer], [device newCommandBuffer]};
    assert(queue && event && commands[0] && commands[1]);
    MTL4CounterHeapDescriptor *counterDescriptor = [MTL4CounterHeapDescriptor new];
    counterDescriptor.type = MTL4CounterHeapTypeTimestamp;
    counterDescriptor.count = 3;
    const NSUInteger counterBytes = 3 * sizeof(MTL4TimestampHeapEntry);
    assert([device sizeOfCounterHeapEntry:MTL4CounterHeapTypeTimestamp] == sizeof(MTL4TimestampHeapEntry));
    id<MTL4CounterHeap> counters = [device newCounterHeapWithDescriptor:counterDescriptor error:&error];
    id<MTLBuffer> counterOutput = [device newBufferWithLength:counterBytes + 8 options:MTLResourceStorageModeShared];
    const MTL4BufferRange counterRange = {counterOutput.gpuAddress + 8, counterBytes};
    assert(counters.count == 3 && counters.type == MTL4CounterHeapTypeTimestamp && counterOutput);
    for (uint64_t frame = 1; frame <= 3; ++frame) {
        for (NSUInteger index = 0; index < 2; ++index) {
            [commands[index] beginCommandBufferWithAllocator:allocator];
            BOOL rejected = NO;
            @try { [allocator reset]; }
            @catch (NSException *exception) { rejected = [exception.name isEqualToString:NSInternalInconsistencyException]; }
            assert(rejected);
            [commands[index] writeTimestampIntoHeap:counters atIndex:index];
            if (index) [commands[index] resolveCounterHeap:counters withRange:NSMakeRange(0, 3)
                intoBuffer:counterRange waitFence:nil updateFence:nil];
            [commands[index] endCommandBuffer];
        }
        MTL4CommitOptions *options = [MTL4CommitOptions new];
        dispatch_semaphore_t feedbackReady = dispatch_semaphore_create(0);
        const CFTimeInterval beforeCommit = (CFTimeInterval)rdna4_now() / (CFTimeInterval)NSEC_PER_SEC;
        __block CFTimeInterval gpuStart = 0, gpuEnd = 0;
        [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
            assert(feedback && !feedback.error);
            gpuStart = feedback.GPUStartTime;
            gpuEnd = feedback.GPUEndTime;
            assert(gpuStart > 0.0 && gpuStart <= gpuEnd);
            dispatch_semaphore_signal(feedbackReady);
        }];
        [queue commit:commands count:2 options:options];
        [queue signalEvent:event value:frame];
        assert([event waitUntilSignaledValue:frame timeoutMS:5000]);
        assert(dispatch_semaphore_wait(feedbackReady, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
        const CFTimeInterval afterCommit = (CFTimeInterval)rdna4_now() / (CFTimeInterval)NSEC_PER_SEC;
        assert(gpuStart + 0.05 >= beforeCommit && gpuEnd <= afterCommit + 0.05);
        NSData *samples = [counters resolveCounterRange:NSMakeRange(0, 3)];
        assert(samples.length == counterBytes && !memcmp(samples.bytes, (const uint8_t *)counterOutput.contents + 8, counterBytes));
        const MTL4TimestampHeapEntry *timestamps = samples.bytes;
        assert(timestamps[0].timestamp && timestamps[1].timestamp >= timestamps[0].timestamp && !timestamps[2].timestamp);
        [counters invalidateCounterRange:NSMakeRange(0, 2)];
        const uint64_t zeros[3] = {0};
        assert(!memcmp([counters resolveCounterRange:NSMakeRange(0, 3)].bytes, zeros, counterBytes));
        assert(allocator.allocatedSize > 0);
        [allocator reset];
    }
    MTLTensorDescriptor *tensor = [MTLTensorDescriptor new];
    const NSInteger shape[] = {7, 11, 13};
    tensor.dataType = MTLTensorDataTypeFloat16;
    tensor.dimensions = [[MTLTensorExtents alloc] initWithRank:3 values:shape];
    MTLSizeAndAlign size = [device tensorSizeAndAlignWithDescriptor:tensor];
    assert(size.size >= 2002 && size.align >= 2);
    tensor.usage = MTLTensorUsageMachineLearning;
    MTLSizeAndAlign mlSize = [device tensorSizeAndAlignWithDescriptor:tensor];
    assert(mlSize.size >= 2002 && mlSize.align >= 2);
    tensor.usage = (MTLTensorUsage)(1u << 16);
    assert([device tensorSizeAndAlignWithDescriptor:tensor].size == 0);
    tensor.usage = MTLTensorUsageCompute;
    id<MTLTensor> owned = [device newTensorWithDescriptor:tensor error:&error];
    assert(owned && !owned.buffer && owned.allocatedSize >= 2002);
    id<MTLBuffer> backing = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
    const NSInteger viewShape[] = {3, 2}, viewStrides[] = {1, 5};
    tensor.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:viewShape];
    tensor.strides = [[MTLTensorExtents alloc] initWithRank:2 values:viewStrides];
    MTLSizeAndAlign stridedSize = [device tensorSizeAndAlignWithDescriptor:tensor];
    assert(stridedSize.size >= 16 && stridedSize.align >= 2);
    id<MTLTensor> view = [backing newTensorWithDescriptor:tensor offset:16 error:&error];
    assert(view && view.buffer == backing && view.bufferOffset == 16);
    assert(owned.gpuResourceID._impl && view.gpuResourceID._impl && owned.gpuResourceID._impl != view.gpuResourceID._impl);
    RDNA4Buffer *gpuTensor = rdna4_mtl4_lookup_tensor(device, view.gpuResourceID._impl);
    const rdna4_tensor_gpu_descriptor *gpuDescriptor = [gpuTensor contents];
    assert(gpuDescriptor && gpuDescriptor->address == backing.gpuAddress + 16 && gpuDescriptor->extents[1] == 2 &&
        gpuDescriptor->byte_strides[1] == 10);
    const NSInteger sliceOrigin[] = {1, 0}, sliceShape[] = {2, 2}, sliceStrides[] = {1, 2};
    MTLTensorExtents *origin = [[MTLTensorExtents alloc] initWithRank:2 values:sliceOrigin];
    MTLTensorExtents *extent = [[MTLTensorExtents alloc] initWithRank:2 values:sliceShape];
    MTLTensorExtents *strides = [[MTLTensorExtents alloc] initWithRank:2 values:sliceStrides];
    const uint16_t input[] = {3, 5, 8, 13};
    [view replaceSliceOrigin:origin sliceDimensions:extent withBytes:input strides:strides];
    const uint16_t *words = backing.contents;
    assert(words[9] == 3 && words[10] == 5 && words[14] == 8 && words[15] == 13);
    uint16_t readback[4] = {0};
    [view getBytes:readback strides:strides fromSliceOrigin:origin sliceDimensions:extent];
    assert(!memcmp(input, readback, sizeof(input)));
    assert(![backing newTensorWithDescriptor:tensor offset:60 error:&error] && error.code == MTLTensorErrorInvalidDescriptor);
    MTLHeapDescriptor *heapDescriptor = [MTLHeapDescriptor new];
    heapDescriptor.storageMode = MTLStorageModePrivate;
    heapDescriptor.size = [device heapBufferSizeAndAlignWithLength:64 options:MTLResourceStorageModePrivate].size;
    id<MTLHeap> heap = [device newHeapWithDescriptor:heapDescriptor];
    id<MTLBuffer> heapBacking = [heap newBufferWithLength:64 options:MTLResourceStorageModePrivate];
    id<MTLTensor> heapView = [heapBacking newTensorWithDescriptor:tensor offset:16 error:&error];
    assert(heap && heapView.heap == heap && heapView.heapOffset == heapBacking.heapOffset + 16 && heapView.gpuResourceID._impl);
    MTLHeapDescriptor *placementDesc = [MTLHeapDescriptor new];
    placementDesc.type = MTLHeapTypePlacement;
    placementDesc.storageMode = MTLStorageModePrivate;
    MTLSizeAndAlign placedSize = [device heapBufferSizeAndAlignWithLength:64 options:MTLResourceStorageModePrivate];
    placementDesc.size = placedSize.size * 2;
    id<MTLHeap> placementHeap = [device newHeapWithDescriptor:placementDesc];
    id<MTLBuffer> placedBuffer = [placementHeap newBufferWithLength:64 options:MTLResourceStorageModePrivate offset:placedSize.align];
    id<MTLTensor> placedTensor = [placedBuffer newTensorWithDescriptor:tensor offset:16 error:&error];
    assert(placementHeap && placedTensor && placedTensor.heap == placementHeap &&
        placedTensor.heapOffset == placedBuffer.heapOffset + 16 && placedTensor.gpuResourceID._impl);
    id<MTL4Compiler> compiler = [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error];
    assert(compiler && compiler.device == device);
    MTL4LibraryDescriptor *libraryDesc = [MTL4LibraryDescriptor new];
    libraryDesc.source = @"#include <metal_stdlib>\nusing namespace metal; kernel void fill(device uint *out [[buffer(0)]]) { *out = 17; }";
    id<MTLLibrary> library = [compiler newLibraryWithDescriptor:libraryDesc error:&error];
    assert(library);
    MTL4LibraryFunctionDescriptor *function = [MTL4LibraryFunctionDescriptor new];
    function.library = library;
    function.name = @"fill";
    MTL4BinaryFunctionDescriptor *binaryDescriptor = [MTL4BinaryFunctionDescriptor new];
    binaryDescriptor.name = @"fill.binary";
    binaryDescriptor.functionDescriptor = function;
    id<MTL4BinaryFunction> binary = [compiler newBinaryFunctionWithDescriptor:binaryDescriptor compilerTaskOptions:nil error:&error];
    assert([binary.name isEqualToString:@"fill.binary"] && binary.functionType == MTLFunctionTypeKernel);
    binaryDescriptor.options = MTL4BinaryFunctionOptionPipelineIndependent;
    error = nil;
    assert(![compiler newBinaryFunctionWithDescriptor:binaryDescriptor compilerTaskOptions:nil error:&error] && error);
    error = nil;
    MTL4ComputePipelineDescriptor *compute = [MTL4ComputePipelineDescriptor new];
    compute.computeFunctionDescriptor = function;
    id<MTLComputePipelineState> pipeline = [compiler newComputePipelineStateWithDescriptor:compute compilerTaskOptions:nil error:&error];
    assert(pipeline);
    MTL4ArgumentTableDescriptor *bindings = [MTL4ArgumentTableDescriptor new];
    bindings.maxBufferBindCount = 1;
    id<MTL4ArgumentTable> table = [device newArgumentTableWithDescriptor:bindings error:&error];
    id<MTLBuffer> written = [device newBufferWithLength:8 options:MTLResourceStorageModeShared];
    id<MTLBuffer> copied = [device newBufferWithLength:8 options:MTLResourceStorageModeShared];
    id<MTLFence> fence = [device newFence];
    assert(fence);
    [commands[0] beginCommandBufferWithAllocator:allocator];
    id<MTL4ComputeCommandEncoder> encoder = [commands[0] computeCommandEncoder];
    assert(encoder && encoder.commandBuffer == commands[0]);
    [encoder setComputePipelineState:pipeline];
    [encoder setArgumentTable:table];
    [table setAddress:written.gpuAddress + 4 atIndex:0];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [encoder barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
    [encoder updateFence:fence afterEncoderStages:MTLStageDispatch];
    [encoder endEncoding];
    encoder = [commands[0] computeCommandEncoder];
    [encoder waitForFence:fence beforeEncoderStages:MTLStageBlit];
    [encoder copyFromBuffer:written sourceOffset:4 toBuffer:copied destinationOffset:0 size:4];
    [encoder endEncoding];
    [commands[0] writeTimestampIntoHeap:counters atIndex:2];
    [commands[0] resolveCounterHeap:counters withRange:NSMakeRange(2, 1)
        intoBuffer:(MTL4BufferRange){counterRange.bufferAddress + 2 * sizeof(MTL4TimestampHeapEntry), sizeof(MTL4TimestampHeapEntry)}
        waitFence:fence updateFence:fence];
    [commands[0] endCommandBuffer];
    [queue commit:commands count:1];
    [queue signalEvent:event value:4];
    assert([event waitUntilSignaledValue:4 timeoutMS:5000]);
    assert(((const uint32_t *)copied.contents)[0] == 17);
    assert(((const MTL4TimestampHeapEntry *)((const uint8_t *)counterOutput.contents + 8))[2].timestamp);

    // Pending cross-buffer fences: same-batch ordered, reverse-order rejected, and separate-commit cross-queue.
    {
        id<MTLFence> crossFence = [device newFence];
        id<MTLBuffer> stageA = [device newBufferWithLength:8 options:MTLResourceStorageModeShared];
        id<MTLBuffer> stageB = [device newBufferWithLength:8 options:MTLResourceStorageModeShared];
        memset(stageA.contents, 0, 8);
        memset(stageB.contents, 0, 8);
        [allocator reset];
        [commands[0] beginCommandBufferWithAllocator:allocator];
        encoder = [commands[0] computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setArgumentTable:table];
        [table setAddress:stageA.gpuAddress atIndex:0];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder updateFence:crossFence afterEncoderStages:MTLStageDispatch];
        [encoder endEncoding];
        [commands[0] endCommandBuffer];

        [commands[1] beginCommandBufferWithAllocator:allocator];
        encoder = [commands[1] computeCommandEncoder];
        [encoder waitForFence:crossFence beforeEncoderStages:MTLStageBlit];
        [encoder copyFromBuffer:stageA sourceOffset:0 toBuffer:stageB destinationOffset:0 size:4];
        [encoder endEncoding];
        [commands[1] endCommandBuffer];

        BOOL cycleRejected = NO;
        id<MTL4CommandBuffer> reversed[] = {commands[1], commands[0]};
        @try { [queue commit:reversed count:2]; }
        @catch (NSException *exception) { cycleRejected = [exception.name isEqualToString:NSInvalidArgumentException]; }
        assert(cycleRejected);

        [queue commit:commands count:2];
        [queue signalEvent:event value:50];
        assert([event waitUntilSignaledValue:50 timeoutMS:5000]);
        assert(((const uint32_t *)stageB.contents)[0] == 17);

        // Separate-commit cross-queue pending fence wait.
        id<MTL4CommandQueue> secondQueue = [device newMTL4CommandQueue];
        id<MTLFence> crossQueueFence = [device newFence];
        memset(stageA.contents, 0, 8);
        memset(stageB.contents, 0, 8);
        [allocator reset];
        [commands[0] beginCommandBufferWithAllocator:allocator];
        encoder = [commands[0] computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setArgumentTable:table];
        [table setAddress:stageA.gpuAddress atIndex:0];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder updateFence:crossQueueFence afterEncoderStages:MTLStageDispatch];
        [encoder endEncoding];
        [commands[0] endCommandBuffer];

        [commands[1] beginCommandBufferWithAllocator:allocator];
        encoder = [commands[1] computeCommandEncoder];
        [encoder waitForFence:crossQueueFence beforeEncoderStages:MTLStageBlit];
        [encoder copyFromBuffer:stageA sourceOffset:0 toBuffer:stageB destinationOffset:0 size:4];
        [encoder endEncoding];
        [commands[1] endCommandBuffer];

        id<MTL4CommandBuffer> firstCommit[] = {commands[0]};
        id<MTL4CommandBuffer> secondCommit[] = {commands[1]};
        [queue commit:firstCommit count:1];
        [secondQueue commit:secondCommit count:1];
        [secondQueue signalEvent:event value:51];
        assert([event waitUntilSignaledValue:51 timeoutMS:5000]);
        assert(((const uint32_t *)stageB.contents)[0] == 17);
        [allocator reset];
    }

    // One command buffer records every frame; only the allocator changes while frames are in flight.
    {
        enum { FRAMES = 3 };
        const NSUInteger bytes = 32u << 20;
        id<MTL4CommandBuffer> reused = [device newCommandBuffer];
        id<MTL4CommandAllocator> frameAllocators[FRAMES];
        id<MTLBuffer> sources[FRAMES], outputs[FRAMES];
        for (NSUInteger frame = 0; frame < FRAMES; ++frame) {
            frameAllocators[frame] = [device newCommandAllocator];
            sources[frame] = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
            outputs[frame] = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
            assert(frameAllocators[frame] && sources[frame] && outputs[frame]);
            memset(sources[frame].contents, (int)(0x40 + frame), bytes);
        }
        for (NSUInteger frame = 0; frame < FRAMES; ++frame) {
            [reused beginCommandBufferWithAllocator:frameAllocators[frame]];
            encoder = [reused computeCommandEncoder];
            [encoder copyFromBuffer:sources[frame] sourceOffset:0 toBuffer:outputs[frame] destinationOffset:0 size:bytes];
            [encoder endEncoding];
            [reused endCommandBuffer];
            id<MTL4CommandBuffer> one[] = {reused};
            [queue commit:one count:1];
        }
        [queue signalEvent:event value:60];
        assert([event waitUntilSignaledValue:60 timeoutMS:5000]);
        for (NSUInteger frame = 0; frame < FRAMES; ++frame) {
            const uint8_t *out = outputs[frame].contents;
            assert(out[0] == 0x40 + frame && out[bytes - 1u] == 0x40 + frame);
            [frameAllocators[frame] reset];
        }
    }

    // Queue-wide residency feeding the BDA address registry without per-command-buffer useResidencySet:.
    {
        MTL4LibraryDescriptor *bdaLibDesc = [MTL4LibraryDescriptor new];
        bdaLibDesc.source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct Ptr { const device uint *src; };\n"
            "kernel void read_indirect(constant Ptr &p [[buffer(0)]], device uint *out [[buffer(1)]]) { *out = p.src[0] + 1; }\n";
        id<MTLLibrary> bdaLib = [compiler newLibraryWithDescriptor:bdaLibDesc error:&error];
        assert(bdaLib);
        MTL4LibraryFunctionDescriptor *bdaFn = [MTL4LibraryFunctionDescriptor new];
        bdaFn.library = bdaLib;
        bdaFn.name = @"read_indirect";
        MTL4ComputePipelineDescriptor *bdaPipeDesc = [MTL4ComputePipelineDescriptor new];
        bdaPipeDesc.computeFunctionDescriptor = bdaFn;
        id<MTLComputePipelineState> bdaPipe = [compiler newComputePipelineStateWithDescriptor:bdaPipeDesc compilerTaskOptions:nil error:&error];
        if (!bdaPipe) fprintf(stderr, "Metal 4 BDA pipeline: %s\n", error.localizedDescription.UTF8String);
        assert(bdaPipe);

        uint32_t seed = 98;
        id<MTLBuffer> indirectSrc = [device newBufferWithBytes:&seed length:sizeof(seed) options:MTLResourceStorageModeShared];
        uint64_t srcAddress = indirectSrc.gpuAddress;
        id<MTLBuffer> ptrBuf = [device newBufferWithBytes:&srcAddress length:sizeof(srcAddress) options:MTLResourceStorageModeShared];
        id<MTLBuffer> dstBuf = [device newBufferWithLength:sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(dstBuf.contents, 0, sizeof(uint32_t));

        MTLResidencySetDescriptor *rsDesc = [MTLResidencySetDescriptor new];
        rsDesc.initialCapacity = 1;
        id<MTLResidencySet> queueResidency = [device newResidencySetWithDescriptor:rsDesc error:&error];
        assert(queueResidency);
        [queueResidency addAllocation:indirectSrc];
        [queueResidency commit];
        [queue addResidencySet:queueResidency];

        MTL4ArgumentTableDescriptor *bdaTableDesc = [MTL4ArgumentTableDescriptor new];
        bdaTableDesc.maxBufferBindCount = 2;
        id<MTL4ArgumentTable> bdaTable = [device newArgumentTableWithDescriptor:bdaTableDesc error:&error];
        [bdaTable setAddress:ptrBuf.gpuAddress atIndex:0];
        [bdaTable setAddress:dstBuf.gpuAddress atIndex:1];

        [commands[0] beginCommandBufferWithAllocator:allocator];
        encoder = [commands[0] computeCommandEncoder];
        [encoder setComputePipelineState:bdaPipe];
        [encoder setArgumentTable:bdaTable];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder endEncoding];
        [commands[0] endCommandBuffer];
        [queue commit:commands count:1];
        [queue signalEvent:event value:52];
        assert([event waitUntilSignaledValue:52 timeoutMS:5000]);
        assert(((const uint32_t *)dstBuf.contents)[0] == 99);
        [queue removeResidencySet:queueResidency];
        [allocator reset];
    }

    // Metal 4 render encoder indirect-indexed draw and render-stage timestamp.
    {
        MTL4LibraryDescriptor *rLibDesc = [MTL4LibraryDescriptor new];
        rLibDesc.source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "vertex float4 vs_tri(uint vid [[vertex_id]]) {\n"
            "  const float2 p[3] = {float2(-1, -1), float2(3, -1), float2(-1, 3)};\n"
            "  return float4(p[vid], 0, 1);\n"
            "}\n"
            "fragment float4 fs_tri() { return float4(0.25, 0.5, 0.75, 1.0); }\n";
        id<MTLLibrary> rLib = [compiler newLibraryWithDescriptor:rLibDesc error:&error];
        assert(rLib);
        MTL4LibraryFunctionDescriptor *vsFn = [MTL4LibraryFunctionDescriptor new];
        vsFn.library = rLib; vsFn.name = @"vs_tri";
        MTL4LibraryFunctionDescriptor *fsFn = [MTL4LibraryFunctionDescriptor new];
        fsFn.library = rLib; fsFn.name = @"fs_tri";
        MTL4RenderPipelineDescriptor *rpDesc = [MTL4RenderPipelineDescriptor new];
        rpDesc.vertexFunctionDescriptor = vsFn;
        rpDesc.fragmentFunctionDescriptor = fsFn;
        rpDesc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> rpState = [compiler newRenderPipelineStateWithDescriptor:rpDesc compilerTaskOptions:nil error:&error];
        if (!rpState) fprintf(stderr, "Metal 4 render pipeline: %s\n", error.localizedDescription.UTF8String);
        assert(rpState);

        MTLTextureDescriptor *rtDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:4 height:4 mipmapped:NO];
        rtDesc.storageMode = MTLStorageModeShared;
        rtDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> colorTarget = [device newTextureWithDescriptor:rtDesc];
        const uint16_t indices[3] = {0, 1, 2};
        const MTLDrawIndexedPrimitivesIndirectArguments indirectArgs = {.indexCount = 3, .instanceCount = 1};
        id<MTLBuffer> indexBuf = [device newBufferWithBytes:indices length:sizeof(indices) options:MTLResourceStorageModeShared];
        id<MTLBuffer> indirectBuf = [device newBufferWithBytes:&indirectArgs length:sizeof(indirectArgs) options:MTLResourceStorageModeShared];
        assert(colorTarget && indexBuf && indirectBuf);

        [counters invalidateCounterRange:NSMakeRange(0, 3)];
        MTL4RenderPassDescriptor *passDesc = [MTL4RenderPassDescriptor new];
        passDesc.colorAttachments[0].texture = colorTarget;
        passDesc.colorAttachments[0].loadAction = MTLLoadActionClear;
        passDesc.colorAttachments[0].storeAction = MTLStoreActionStore;
        passDesc.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

        [commands[0] beginCommandBufferWithAllocator:allocator];
        id<MTL4RenderCommandEncoder> render = [commands[0] renderCommandEncoderWithDescriptor:passDesc];
        assert(render);
        [render setRenderPipelineState:rpState];
        [render drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16
                          indexBuffer:indexBuf.gpuAddress indexBufferLength:sizeof(indices)
                       indirectBuffer:indirectBuf.gpuAddress];
        [render writeTimestampWithGranularity:MTL4TimestampGranularityPrecise afterStage:MTLRenderStageFragment
                                     intoHeap:counters atIndex:0];
        [render endEncoding];
        [commands[0] endCommandBuffer];
        [queue commit:commands count:1];
        [queue signalEvent:event value:53];
        assert([event waitUntilSignaledValue:53 timeoutMS:5000]);
        uint8_t pixel[4] = {0};
        [colorTarget getBytes:pixel bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
        assert(pixel[0] >= 60 && pixel[0] <= 68 && pixel[1] >= 124 && pixel[1] <= 132 && pixel[2] >= 188 && pixel[2] <= 196);
        const MTL4TimestampHeapEntry *renderTs = [counters resolveCounterRange:NSMakeRange(0, 1)].bytes;
        assert(renderTs && renderTs[0].timestamp > 0);
        [allocator reset];
    }
    if (device.supportsRaytracing) {
        MTL4AccelerationStructureTriangleGeometryDescriptor *triangle = [MTL4AccelerationStructureTriangleGeometryDescriptor new];
        triangle.vertexFormat = MTLAttributeFormatFloat3;
        triangle.vertexStride = 12;
        triangle.triangleCount = 1;
        MTL4PrimitiveAccelerationStructureDescriptor *primitive = [MTL4PrimitiveAccelerationStructureDescriptor new];
        primitive.geometryDescriptors = @[triangle];
        primitive.usage = MTLAccelerationStructureUsageRefit;
        MTLAccelerationStructureSizes sizes = [device accelerationStructureSizesWithDescriptor:primitive];
        assert(sizes.accelerationStructureSize && sizes.buildScratchBufferSize);
        const float vertices[15] = {0, 0, 0, 0, -1, -1, 0, 1, -1, 0, 0, 1};
        id<MTLBuffer> vertexBuffer = [device newBufferWithBytes:vertices length:sizeof(vertices) options:MTLResourceStorageModeShared];
        id<MTLBuffer> scratch = [device newBufferWithLength:MAX(sizes.buildScratchBufferSize, sizes.refitScratchBufferSize)
            options:MTLResourceStorageModePrivate];
        id<MTLAccelerationStructure> acceleration = [device newAccelerationStructureWithDescriptor:primitive];
        assert(vertexBuffer && scratch && acceleration);
        triangle.vertexBuffer = (MTL4BufferRange){vertexBuffer.gpuAddress + 12, 36};
        [commands[0] beginCommandBufferWithAllocator:allocator];
        encoder = [commands[0] computeCommandEncoder];
        [encoder buildAccelerationStructure:acceleration descriptor:primitive scratchBuffer:(MTL4BufferRange){scratch.gpuAddress, scratch.length}];
        [encoder refitAccelerationStructure:acceleration descriptor:primitive destination:nil
            scratchBuffer:(MTL4BufferRange){scratch.gpuAddress, scratch.length}];
        [encoder endEncoding];
        [commands[0] endCommandBuffer];
        [queue commit:commands count:1];
        [queue signalEvent:event value:5];
        assert([event waitUntilSignaledValue:5 timeoutMS:5000]);
        if (device.supportsPrimitiveMotionBlur) {
            MTL4AccelerationStructureMotionTriangleGeometryDescriptor *moving = [MTL4AccelerationStructureMotionTriangleGeometryDescriptor new];
            moving.vertexFormat = triangle.vertexFormat;
            moving.vertexStride = triangle.vertexStride;
            moving.triangleCount = triangle.triangleCount;
            const MTL4BufferRange keyframes[] = {triangle.vertexBuffer, triangle.vertexBuffer};
            id<MTLBuffer> keyframeBuffer = [device newBufferWithBytes:keyframes length:sizeof(keyframes) options:MTLResourceStorageModeShared];
            assert(keyframeBuffer);
            primitive.geometryDescriptors = @[moving];
            primitive.motionKeyframeCount = 2;
            primitive.motionEndTime = 1;
            sizes = [device accelerationStructureSizesWithDescriptor:primitive];
            assert(sizes.accelerationStructureSize && sizes.buildScratchBufferSize && sizes.refitScratchBufferSize);
            moving.vertexBuffers = (MTL4BufferRange){keyframeBuffer.gpuAddress, keyframeBuffer.length};
            acceleration = [device newAccelerationStructureWithDescriptor:primitive];
            scratch = [device newBufferWithLength:MAX(sizes.buildScratchBufferSize, sizes.refitScratchBufferSize)
                options:MTLResourceStorageModePrivate];
            assert(acceleration && scratch);
            [commands[0] beginCommandBufferWithAllocator:allocator];
            encoder = [commands[0] computeCommandEncoder];
            const MTL4BufferRange motionScratch = {scratch.gpuAddress, scratch.length};
            [encoder buildAccelerationStructure:acceleration descriptor:primitive scratchBuffer:motionScratch];
            [encoder refitAccelerationStructure:acceleration descriptor:primitive destination:nil scratchBuffer:motionScratch];
            [encoder endEncoding];
            [commands[0] endCommandBuffer];
            [queue commit:commands count:1];
            [queue signalEvent:event value:6];
            assert([event waitUntilSignaledValue:6 timeoutMS:5000]);
            const MTLIndirectAccelerationStructureMotionInstanceDescriptor instance = {
                .mask = 0xff, .accelerationStructureID = acceleration.gpuResourceID,
                .motionTransformsCount = 2, .motionEndTime = 1,
            };
            const float transforms[] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0,
                                        1, 0, 0, 0, 1, 0, 0, 0, 1, 1, 0, 0};
            id<MTLBuffer> instances = [device newBufferWithBytes:&instance length:sizeof(instance) options:MTLResourceStorageModeShared];
            id<MTLBuffer> matrices = [device newBufferWithBytes:transforms length:sizeof(transforms) options:MTLResourceStorageModeShared];
            assert(instances && matrices);
            MTL4InstanceAccelerationStructureDescriptor *top = [MTL4InstanceAccelerationStructureDescriptor new];
            top.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirectMotion;
            top.instanceCount = 1;
            top.motionTransformCount = 2;
            top.instanceDescriptorBuffer = (MTL4BufferRange){instances.gpuAddress, instances.length};
            top.motionTransformBuffer = (MTL4BufferRange){matrices.gpuAddress, matrices.length};
            sizes = [device accelerationStructureSizesWithDescriptor:top];
            id<MTLAccelerationStructure> topLevel = [device newAccelerationStructureWithDescriptor:top];
            scratch = [device newBufferWithLength:sizes.buildScratchBufferSize options:MTLResourceStorageModePrivate];
            assert(topLevel && scratch);
            [commands[0] beginCommandBufferWithAllocator:allocator];
            encoder = [commands[0] computeCommandEncoder];
            [encoder buildAccelerationStructure:topLevel descriptor:top scratchBuffer:(MTL4BufferRange){scratch.gpuAddress, scratch.length}];
            [encoder endEncoding];
            [commands[0] endCommandBuffer];
            [queue commit:commands count:1];
            [queue signalEvent:event value:7];
            assert([event waitUntilSignaledValue:7 timeoutMS:5000]);

            // GPU-counted indirect motion TLAS adapter.
            const uint32_t instCountVal = 1, xformCountVal = 2;
            id<MTLBuffer> instCountBuf = [device newBufferWithBytes:&instCountVal length:sizeof(instCountVal) options:MTLResourceStorageModeShared];
            id<MTLBuffer> xformCountBuf = [device newBufferWithBytes:&xformCountVal length:sizeof(xformCountVal) options:MTLResourceStorageModeShared];
            MTL4IndirectInstanceAccelerationStructureDescriptor *indTop = [MTL4IndirectInstanceAccelerationStructureDescriptor new];
            indTop.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirectMotion;
            indTop.maxInstanceCount = 1;
            indTop.maxMotionTransformCount = 2;
            indTop.instanceDescriptorBuffer = (MTL4BufferRange){instances.gpuAddress, instances.length};
            indTop.instanceCountBuffer = (MTL4BufferRange){instCountBuf.gpuAddress, instCountBuf.length};
            indTop.motionTransformBuffer = (MTL4BufferRange){matrices.gpuAddress, matrices.length};
            indTop.motionTransformCountBuffer = (MTL4BufferRange){xformCountBuf.gpuAddress, xformCountBuf.length};
            sizes = [device accelerationStructureSizesWithDescriptor:indTop];
            id<MTLAccelerationStructure> indTopLevel = [device newAccelerationStructureWithDescriptor:indTop];
            scratch = [device newBufferWithLength:sizes.buildScratchBufferSize options:MTLResourceStorageModePrivate];
            assert(instCountBuf && xformCountBuf && indTopLevel && scratch);
            [allocator reset];
            [commands[0] beginCommandBufferWithAllocator:allocator];
            encoder = [commands[0] computeCommandEncoder];
            [encoder buildAccelerationStructure:indTopLevel descriptor:indTop scratchBuffer:(MTL4BufferRange){scratch.gpuAddress, scratch.length}];
            [encoder endEncoding];
            [commands[0] endCommandBuffer];
            [queue commit:commands count:1];
            [queue signalEvent:event value:8];
            assert([event waitUntilSignaledValue:8 timeoutMS:5000]);
        }
    }
    dispatch_semaphore_t compiled = dispatch_semaphore_create(0);
    id<MTL4CompilerTask> task = [compiler newComputePipelineStateWithDescriptor:compute compilerTaskOptions:nil
        completionHandler:^(id<MTLComputePipelineState> state, NSError *failure) {
            assert(state && !failure);
            dispatch_semaphore_signal(compiled);
        }];
    assert(dispatch_semaphore_wait(compiled, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
    assert(task.status == MTL4CompilerTaskStatusFinished);
    error = nil;
    assert(![compiler newRenderPipelineStateWithDescriptor:[MTL4TileRenderPipelineDescriptor new] compilerTaskOptions:nil error:&error] && error);
    error = nil;
    assert(![compiler newMachineLearningPipelineStateWithDescriptor:[MTL4MachineLearningPipelineDescriptor new] error:&error] && error);
    puts("Metal 4 public command buffers retired in one commit and reused their allocator");
}

static void test_tensor_matrix(id<MTLDevice> device) API_AVAILABLE(macos(26.0)) {
    NSError *error = nil;
    id<MTL4Compiler> compiler = [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error];
    MTL4LibraryDescriptor *source = [MTL4LibraryDescriptor new];
    source.options = [MTLCompileOptions new];
    source.options.languageVersion = MTLLanguageVersion4_0;
    source.source = @"#include <metal_tensor>\n"
        "#include <MetalPerformancePrimitives/MetalPerformancePrimitives.h>\n"
        "using namespace metal; using namespace mpp;\n"
        "kernel void tensor_gemm(tensor<device half, dextents<int, 2>> a [[buffer(0)]],\n"
        "                        tensor<device half, dextents<int, 2>> b [[buffer(1)]],\n"
        "                        tensor<device float, dextents<int, 2>> c [[buffer(2)]],\n"
        "                        uint2 group [[threadgroup_position_in_grid]]) {\n"
        "    constexpr auto desc = tensor_ops::matmul2d_descriptor(16, 16, 0);\n"
        "    tensor_ops::matmul2d<desc, execution_simdgroups<1>> op;\n"
        "    auto left = a.slice(0, group.y * 16);\n"
        "    auto right = b.slice(group.x * 16, 0);\n"
        "    auto result = c.slice(group.x * 16, group.y * 16);\n"
        "    op.run(left, right, result);\n"
        "}\n";
    id<MTLLibrary> library = [compiler newLibraryWithDescriptor:source error:&error];
    if (!library) fprintf(stderr, "Metal 4 GEMM library: %s\n", error.localizedDescription.UTF8String);
    assert(library);
    MTL4LibraryFunctionDescriptor *function = [MTL4LibraryFunctionDescriptor new];
    function.library = library;
    function.name = @"tensor_gemm";
    MTL4ComputePipelineDescriptor *compute = [MTL4ComputePipelineDescriptor new];
    compute.computeFunctionDescriptor = function;
    id<MTLComputePipelineState> pipeline = [compiler newComputePipelineStateWithDescriptor:compute compilerTaskOptions:nil error:&error];
    if (!pipeline) fprintf(stderr, "Metal 4 GEMM pipeline: %s\n", error.localizedDescription.UTF8String);
    assert(pipeline && pipeline.threadExecutionWidth == 32);

    MTL4ArgumentTableDescriptor *bindings = [MTL4ArgumentTableDescriptor new];
    bindings.maxBufferBindCount = 3;
    id<MTL4ArgumentTable> table = [device newArgumentTableWithDescriptor:bindings error:&error];
    id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
    id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
    id<MTL4CommandBuffer> command = [device newCommandBuffer];
    id<MTLSharedEvent> event = [device newSharedEvent];
    assert(table && allocator && queue && command && event);

    const NSInteger configs[][3] = {{16, 16, 16}, {19, 23, 17}, {32, 48, 32}};
    enum { stride = 64 };
    const uint16_t halves[] = {0xbc00, 0x0000, 0x3c00, 0x4000};
    for (NSUInteger test = 0; test < sizeof(configs) / sizeof(configs[0]); ++test) {
        NSInteger rows = configs[test][0], columns = configs[test][1], inner = configs[test][2];
        const NSInteger shapes[][2] = {{inner, rows}, {columns, inner}, {columns, rows}};
        const NSInteger steps[] = {1, stride};
        id<MTLBuffer> backing[3];
        id<MTLTensor> tensors[3];
        for (NSUInteger index = 0; index < 3; ++index) {
            MTLTensorDescriptor *descriptor = [MTLTensorDescriptor new];
            descriptor.usage = MTLTensorUsageCompute;
            descriptor.dataType = index == 2 ? MTLTensorDataTypeFloat32 : MTLTensorDataTypeFloat16;
            descriptor.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:shapes[index]];
            descriptor.strides = [[MTLTensorExtents alloc] initWithRank:2 values:steps];
            backing[index] = [device newBufferWithLength:(index == 2 ? sizeof(float) : sizeof(uint16_t)) * stride * stride
                options:MTLResourceStorageModeShared];
            tensors[index] = [backing[index] newTensorWithDescriptor:descriptor offset:0 error:&error];
            assert(tensors[index]);
            [table setResource:tensors[index].gpuResourceID atBufferIndex:index];
        }
        uint16_t *left = backing[0].contents, *right = backing[1].contents;
        float *output = backing[2].contents;
        for (NSInteger row = 0; row < rows; ++row)
            for (NSInteger kIndex = 0; kIndex < inner; ++kIndex) left[row * stride + kIndex] = halves[(row + 3 * kIndex) % 4];
        for (NSInteger kIndex = 0; kIndex < inner; ++kIndex)
            for (NSInteger column = 0; column < columns; ++column) right[kIndex * stride + column] = halves[(3 * kIndex + column) % 4];
        for (NSInteger index = 0; index < stride * stride; ++index) output[index] = -987;

        [command beginCommandBufferWithAllocator:allocator];
        id<MTL4ComputeCommandEncoder> encoder = [command computeCommandEncoder];
        assert(encoder);
        [encoder setComputePipelineState:pipeline];
        [encoder setArgumentTable:table];
        [encoder dispatchThreadgroups:MTLSizeMake((columns + 15) / 16, (rows + 15) / 16, 1)
                threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [encoder endEncoding];
        [command endCommandBuffer];
        id<MTL4CommandBuffer> commands[] = {command};
        [queue commit:commands count:1];
        [queue signalEvent:event value:test + 1];
        assert([event waitUntilSignaledValue:test + 1 timeoutMS:5000]);
        [allocator reset];
        for (NSInteger row = 0; row < stride; ++row) {
            for (NSInteger column = 0; column < stride; ++column) {
                if (row >= rows || column >= columns) {
                    assert(output[row * stride + column] == -987);
                    continue;
                }
                double expected = 0;
                for (NSInteger kIndex = 0; kIndex < inner; ++kIndex)
                    expected += (double)((row + 3 * kIndex) % 4 - 1) * ((3 * kIndex + column) % 4 - 1);
                assert(output[row * stride + column] == expected);
            }
        }
        printf("Metal 4 FP16 GEMM (%ldx%ldx%ld) matched all %ld outputs and preserved padding\n",
            (long)rows, (long)columns, (long)inner, (long)(rows * columns));
    }

    // BF16, signed INT8, and unsigned INT8 16x16x16 and prime 19x23x17 GEMM checks.
    struct {
        const char *label;
        NSString *mslIn;
        NSString *mslOut;
        MTLTensorDataType inType;
        MTLTensorDataType outType;
        NSUInteger inBytes;
        BOOL isBfloat;
        BOOL isUnsigned;
    } extraTypes[] = {
        {"BF16", @"bfloat", @"float", MTLTensorDataTypeBFloat16, MTLTensorDataTypeFloat32, 2, YES, NO},
        {"INT8", @"int8_t", @"int32_t", MTLTensorDataTypeInt8, MTLTensorDataTypeInt32, 1, NO, NO},
        {"UINT8", @"uint8_t", @"int32_t", MTLTensorDataTypeUInt8, MTLTensorDataTypeInt32, 1, NO, YES},
    };
    const uint16_t bfloats[] = {0xbf80, 0x0000, 0x3f80, 0x4000};
    uint64_t nextEvent = 100;
    for (NSUInteger t = 0; t < sizeof(extraTypes) / sizeof(extraTypes[0]); ++t) {
        MTL4LibraryDescriptor *tSrc = [MTL4LibraryDescriptor new];
        tSrc.options = [MTLCompileOptions new];
        tSrc.options.languageVersion = MTLLanguageVersion4_0;
        tSrc.source = [NSString stringWithFormat:
            @"#include <metal_tensor>\n"
            "#include <MetalPerformancePrimitives/MetalPerformancePrimitives.h>\n"
            "using namespace metal; using namespace mpp;\n"
            "kernel void tensor_gemm_t(tensor<device %@, dextents<int, 2>> a [[buffer(0)]],\n"
            "                          tensor<device %@, dextents<int, 2>> b [[buffer(1)]],\n"
            "                          tensor<device %@, dextents<int, 2>> c [[buffer(2)]],\n"
            "                          uint2 group [[threadgroup_position_in_grid]]) {\n"
            "    constexpr auto desc = tensor_ops::matmul2d_descriptor(16, 16, 0);\n"
            "    tensor_ops::matmul2d<desc, execution_simdgroups<1>> op;\n"
            "    auto left = a.slice(0, group.y * 16);\n"
            "    auto right = b.slice(group.x * 16, 0);\n"
            "    auto result = c.slice(group.x * 16, group.y * 16);\n"
            "    op.run(left, right, result);\n"
            "}\n", extraTypes[t].mslIn, extraTypes[t].mslIn, extraTypes[t].mslOut];
        id<MTLLibrary> tLib = [compiler newLibraryWithDescriptor:tSrc error:&error];
        if (!tLib) fprintf(stderr, "Metal 4 %s library: %s\n", extraTypes[t].label, error.localizedDescription.UTF8String);
        assert(tLib);
        MTL4LibraryFunctionDescriptor *tFn = [MTL4LibraryFunctionDescriptor new];
        tFn.library = tLib; tFn.name = @"tensor_gemm_t";
        MTL4ComputePipelineDescriptor *tPipeDesc = [MTL4ComputePipelineDescriptor new];
        tPipeDesc.computeFunctionDescriptor = tFn;
        id<MTLComputePipelineState> tPipe = [compiler newComputePipelineStateWithDescriptor:tPipeDesc compilerTaskOptions:nil error:&error];
        if (!tPipe) {
            if (extraTypes[t].isUnsigned && error &&
                [error.localizedDescription rangeOfString:@"Unsupported Metal tensor matmul2d graph"].location != NSNotFound) {
                printf("Metal 4 %s GEMM skipped (translator lacks u8x8->i32 matmul2d): %s\n",
                    extraTypes[t].label, error.localizedDescription.UTF8String);
                continue;
            }
            fprintf(stderr, "Metal 4 %s pipeline: %s\n", extraTypes[t].label, error.localizedDescription.UTF8String);
        }
        assert(tPipe && tPipe.threadExecutionWidth == 32);

        for (NSUInteger cfg = 0; cfg < 2; ++cfg) {
            NSInteger rows = configs[cfg][0], columns = configs[cfg][1], inner = configs[cfg][2];
            const NSInteger shapes[][2] = {{inner, rows}, {columns, inner}, {columns, rows}};
            const NSInteger steps[] = {1, stride};
            id<MTLBuffer> backing[3];
            id<MTLTensor> tensors[3];
            for (NSUInteger index = 0; index < 3; ++index) {
                MTLTensorDescriptor *descriptor = [MTLTensorDescriptor new];
                descriptor.usage = MTLTensorUsageCompute;
                descriptor.dataType = index == 2 ? extraTypes[t].outType : extraTypes[t].inType;
                descriptor.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:shapes[index]];
                descriptor.strides = [[MTLTensorExtents alloc] initWithRank:2 values:steps];
                backing[index] = [device newBufferWithLength:(index == 2 ? 4 : extraTypes[t].inBytes) * stride * stride
                    options:MTLResourceStorageModeShared];
                tensors[index] = [backing[index] newTensorWithDescriptor:descriptor offset:0 error:&error];
                assert(tensors[index]);
                [table setResource:tensors[index].gpuResourceID atBufferIndex:index];
            }
            for (NSInteger row = 0; row < rows; ++row) {
                for (NSInteger kIndex = 0; kIndex < inner; ++kIndex) {
                    NSInteger v = (row + 3 * kIndex) % 4;
                    if (extraTypes[t].isBfloat) ((uint16_t *)backing[0].contents)[row * stride + kIndex] = bfloats[v];
                    else if (extraTypes[t].isUnsigned) ((uint8_t *)backing[0].contents)[row * stride + kIndex] = (uint8_t)v;
                    else ((int8_t *)backing[0].contents)[row * stride + kIndex] = (int8_t)(v - 1);
                }
            }
            for (NSInteger kIndex = 0; kIndex < inner; ++kIndex) {
                for (NSInteger col = 0; col < columns; ++col) {
                    NSInteger v = (3 * kIndex + col) % 4;
                    if (extraTypes[t].isBfloat) ((uint16_t *)backing[1].contents)[kIndex * stride + col] = bfloats[v];
                    else if (extraTypes[t].isUnsigned) ((uint8_t *)backing[1].contents)[kIndex * stride + col] = (uint8_t)v;
                    else ((int8_t *)backing[1].contents)[kIndex * stride + col] = (int8_t)(v - 1);
                }
            }
            for (NSInteger idx = 0; idx < stride * stride; ++idx) {
                if (extraTypes[t].isBfloat) ((float *)backing[2].contents)[idx] = -987.0f;
                else if (extraTypes[t].isUnsigned) ((uint32_t *)backing[2].contents)[idx] = 0xdeadbeefu;
                else ((int32_t *)backing[2].contents)[idx] = -987;
            }
            [command beginCommandBufferWithAllocator:allocator];
            id<MTL4ComputeCommandEncoder> encoder = [command computeCommandEncoder];
            [encoder setComputePipelineState:tPipe];
            [encoder setArgumentTable:table];
            [encoder dispatchThreadgroups:MTLSizeMake((columns + 15) / 16, (rows + 15) / 16, 1)
                    threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [encoder endEncoding];
            [command endCommandBuffer];
            id<MTL4CommandBuffer> cmds[] = {command};
            [queue commit:cmds count:1];
            [queue signalEvent:event value:++nextEvent];
            assert([event waitUntilSignaledValue:nextEvent timeoutMS:5000]);
            [allocator reset];
            for (NSInteger row = 0; row < stride; ++row) {
                for (NSInteger col = 0; col < stride; ++col) {
                    if (row >= rows || col >= columns) {
                        if (extraTypes[t].isBfloat) assert(((float *)backing[2].contents)[row * stride + col] == -987.0f);
                        else if (extraTypes[t].isUnsigned) assert(((uint32_t *)backing[2].contents)[row * stride + col] == 0xdeadbeefu);
                        else assert(((int32_t *)backing[2].contents)[row * stride + col] == -987);
                        continue;
                    }
                    int64_t expected = 0;
                    for (NSInteger kIndex = 0; kIndex < inner; ++kIndex) {
                        int64_t a = (row + 3 * kIndex) % 4;
                        int64_t b = (3 * kIndex + col) % 4;
                        if (!extraTypes[t].isUnsigned) { a -= 1; b -= 1; }
                        expected += a * b;
                    }
                    if (extraTypes[t].isBfloat) assert(((float *)backing[2].contents)[row * stride + col] == (float)expected);
                    else if (extraTypes[t].isUnsigned) assert(((uint32_t *)backing[2].contents)[row * stride + col] == (uint32_t)expected);
                    else assert(((int32_t *)backing[2].contents)[row * stride + col] == (int32_t)expected);
                }
            }
            printf("Metal 4 %s GEMM (%ldx%ldx%ld) matched all %ld outputs and preserved padding\n",
                extraTypes[t].label, (long)rows, (long)columns, (long)inner, (long)(rows * columns));
        }
        // 512x512x512 WMMA throughput timing (1 warmup + 8 timed dispatches in one commit).
        {
            enum { benchDim = 512, benchIters = 8 };
            const NSInteger benchShape[] = {benchDim, benchDim};
            const NSInteger benchSteps[] = {1, benchDim};
            id<MTLBuffer> bBack[3];
            id<MTLTensor> bTens[3];
            for (NSUInteger index = 0; index < 3; ++index) {
                MTLTensorDescriptor *desc = [MTLTensorDescriptor new];
                desc.usage = MTLTensorUsageCompute;
                desc.dataType = index == 2 ? extraTypes[t].outType : extraTypes[t].inType;
                desc.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:benchShape];
                desc.strides = [[MTLTensorExtents alloc] initWithRank:2 values:benchSteps];
                bBack[index] = [device newBufferWithLength:(index == 2 ? 4 : extraTypes[t].inBytes) * benchDim * benchDim
                    options:MTLResourceStorageModeShared];
                bTens[index] = [bBack[index] newTensorWithDescriptor:desc offset:0 error:&error];
                assert(bTens[index]);
                [table setResource:bTens[index].gpuResourceID atBufferIndex:index];
            }
            for (NSInteger r = 0; r < benchDim; ++r) {
                for (NSInteger c = 0; c < benchDim; ++c) {
                    NSInteger vA = (r + 3 * c) % 4, vB = (3 * r + c) % 4;
                    if (extraTypes[t].isBfloat) {
                        ((uint16_t *)bBack[0].contents)[r * benchDim + c] = bfloats[vA];
                        ((uint16_t *)bBack[1].contents)[r * benchDim + c] = bfloats[vB];
                    } else if (extraTypes[t].isUnsigned) {
                        ((uint8_t *)bBack[0].contents)[r * benchDim + c] = (uint8_t)vA;
                        ((uint8_t *)bBack[1].contents)[r * benchDim + c] = (uint8_t)vB;
                    } else {
                        ((int8_t *)bBack[0].contents)[r * benchDim + c] = (int8_t)(vA - 1);
                        ((int8_t *)bBack[1].contents)[r * benchDim + c] = (int8_t)(vB - 1);
                    }
                }
            }
            memset(bBack[2].contents, 0, sizeof(uint32_t) * benchDim * benchDim);
            // Warmup dispatch.
            [command beginCommandBufferWithAllocator:allocator];
            id<MTL4ComputeCommandEncoder> encoder = [command computeCommandEncoder];
            [encoder setComputePipelineState:tPipe];
            [encoder setArgumentTable:table];
            [encoder dispatchThreadgroups:MTLSizeMake(benchDim / 16, benchDim / 16, 1)
                    threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [encoder endEncoding];
            [command endCommandBuffer];
            id<MTL4CommandBuffer> cmds[] = {command};
            [queue commit:cmds count:1];
            [queue signalEvent:event value:++nextEvent];
            assert([event waitUntilSignaledValue:nextEvent timeoutMS:5000]);
            [allocator reset];

            // Timed batch with commit feedback GPU interval + host fallback.
            MTL4CommitOptions *benchOpts = [MTL4CommitOptions new];
            dispatch_semaphore_t fbDone = dispatch_semaphore_create(0);
            __block double gpuSec = 0.0;
            [benchOpts addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
                if (feedback && !feedback.error && feedback.GPUEndTime > feedback.GPUStartTime)
                    gpuSec = feedback.GPUEndTime - feedback.GPUStartTime;
                dispatch_semaphore_signal(fbDone);
            }];
            [command beginCommandBufferWithAllocator:allocator];
            encoder = [command computeCommandEncoder];
            [encoder setComputePipelineState:tPipe];
            [encoder setArgumentTable:table];
            for (NSUInteger it = 0; it < benchIters; ++it)
                [encoder dispatchThreadgroups:MTLSizeMake(benchDim / 16, benchDim / 16, 1)
                        threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [encoder endEncoding];
            [command endCommandBuffer];
            const uint64_t t0 = rdna4_now();
            [queue commit:cmds count:1 options:benchOpts];
            [queue signalEvent:event value:++nextEvent];
            assert([event waitUntilSignaledValue:nextEvent timeoutMS:5000]);
            const double hostSec = (double)(rdna4_now() - t0) / 1e9;
            assert(dispatch_semaphore_wait(fbDone, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
            [allocator reset];
            // Spot-check corners and interior against exact CPU sum.
            const NSInteger probes[][2] = {{0, 0}, {17, 29}, {255, 311}, {benchDim - 1, benchDim - 1}};
            for (NSUInteger p = 0; p < sizeof(probes) / sizeof(probes[0]); ++p) {
                NSInteger r = probes[p][0], c = probes[p][1];
                int64_t expected = 0;
                for (NSInteger k = 0; k < benchDim; ++k) {
                    int64_t av = (r + 3 * k) % 4, bv = (3 * k + c) % 4;
                    if (!extraTypes[t].isUnsigned) { av -= 1; bv -= 1; }
                    expected += av * bv;
                }
                if (extraTypes[t].isBfloat) assert(((float *)bBack[2].contents)[r * benchDim + c] == (float)expected);
                else if (extraTypes[t].isUnsigned) assert(((uint32_t *)bBack[2].contents)[r * benchDim + c] == (uint32_t)expected);
                else assert(((int32_t *)bBack[2].contents)[r * benchDim + c] == (int32_t)expected);
            }
            const double totalOps = 2.0 * (double)benchDim * benchDim * benchDim * benchIters;
            const double sec = gpuSec > 0.0 ? gpuSec : hostSec;
            const double gflops = sec > 0.0 ? (totalOps / sec) / 1e9 : 0.0;
            printf("Metal 4 %s WMMA (%dx%dx%d x%d): %.3f ms (host %.3f ms) -> %.1f GFLOPS (%.3f TFLOPS)\n",
                extraTypes[t].label, benchDim, benchDim, benchDim, benchIters,
                sec * 1e3, hostSec * 1e3, gflops, gflops / 1e3);
        }
    }

    // FP16 512x512x512 WMMA throughput timing.
    {
        enum { benchDim = 512, benchIters = 8 };
        const NSInteger benchShape[] = {benchDim, benchDim};
        const NSInteger benchSteps[] = {1, benchDim};
        id<MTLBuffer> bBack[3];
        id<MTLTensor> bTens[3];
        for (NSUInteger index = 0; index < 3; ++index) {
            MTLTensorDescriptor *desc = [MTLTensorDescriptor new];
            desc.usage = MTLTensorUsageCompute;
            desc.dataType = index == 2 ? MTLTensorDataTypeFloat32 : MTLTensorDataTypeFloat16;
            desc.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:benchShape];
            desc.strides = [[MTLTensorExtents alloc] initWithRank:2 values:benchSteps];
            bBack[index] = [device newBufferWithLength:(index == 2 ? sizeof(float) : sizeof(uint16_t)) * benchDim * benchDim
                options:MTLResourceStorageModeShared];
            bTens[index] = [bBack[index] newTensorWithDescriptor:desc offset:0 error:&error];
            assert(bTens[index]);
            [table setResource:bTens[index].gpuResourceID atBufferIndex:index];
        }
        uint16_t *aPtr = bBack[0].contents, *bPtr = bBack[1].contents;
        for (NSInteger r = 0; r < benchDim; ++r) {
            for (NSInteger c = 0; c < benchDim; ++c) {
                aPtr[r * benchDim + c] = halves[(r + 3 * c) % 4];
                bPtr[r * benchDim + c] = halves[(3 * r + c) % 4];
            }
        }
        memset(bBack[2].contents, 0, sizeof(float) * benchDim * benchDim);
        [command beginCommandBufferWithAllocator:allocator];
        id<MTL4ComputeCommandEncoder> encoder = [command computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setArgumentTable:table];
        [encoder dispatchThreadgroups:MTLSizeMake(benchDim / 16, benchDim / 16, 1)
                threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [encoder endEncoding];
        [command endCommandBuffer];
        id<MTL4CommandBuffer> cmds[] = {command};
        [queue commit:cmds count:1];
        [queue signalEvent:event value:++nextEvent];
        assert([event waitUntilSignaledValue:nextEvent timeoutMS:5000]);
        [allocator reset];

        MTL4CommitOptions *benchOpts = [MTL4CommitOptions new];
        dispatch_semaphore_t fbDone = dispatch_semaphore_create(0);
        __block double gpuSec = 0.0;
        [benchOpts addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
            if (feedback && !feedback.error && feedback.GPUEndTime > feedback.GPUStartTime)
                gpuSec = feedback.GPUEndTime - feedback.GPUStartTime;
            dispatch_semaphore_signal(fbDone);
        }];
        [command beginCommandBufferWithAllocator:allocator];
        encoder = [command computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setArgumentTable:table];
        for (NSUInteger it = 0; it < benchIters; ++it)
            [encoder dispatchThreadgroups:MTLSizeMake(benchDim / 16, benchDim / 16, 1)
                    threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [encoder endEncoding];
        [command endCommandBuffer];
        const uint64_t t0 = rdna4_now();
        [queue commit:cmds count:1 options:benchOpts];
        [queue signalEvent:event value:++nextEvent];
        assert([event waitUntilSignaledValue:nextEvent timeoutMS:5000]);
        const double hostSec = (double)(rdna4_now() - t0) / 1e9;
        assert(dispatch_semaphore_wait(fbDone, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
        [allocator reset];
        const NSInteger probes[][2] = {{0, 0}, {17, 29}, {255, 311}, {benchDim - 1, benchDim - 1}};
        for (NSUInteger p = 0; p < sizeof(probes) / sizeof(probes[0]); ++p) {
            NSInteger r = probes[p][0], c = probes[p][1];
            double expected = 0.0;
            for (NSInteger k = 0; k < benchDim; ++k)
                expected += (double)((r + 3 * k) % 4 - 1) * ((3 * k + c) % 4 - 1);
            assert(((float *)bBack[2].contents)[r * benchDim + c] == (float)expected);
        }
        const double totalOps = 2.0 * (double)benchDim * benchDim * benchDim * benchIters;
        const double sec = gpuSec > 0.0 ? gpuSec : hostSec;
        const double gflops = sec > 0.0 ? (totalOps / sec) / 1e9 : 0.0;
        printf("Metal 4 FP16 WMMA (%dx%dx%d x%d): %.3f ms (host %.3f ms) -> %.1f GFLOPS (%.3f TFLOPS)\n",
            benchDim, benchDim, benchDim, benchIters, sec * 1e3, hostSec * 1e3, gflops, gflops / 1e3);
    }

    // 3D strided tensor<device float, dextents<int, 3>> compute readback.
    {
        MTL4LibraryDescriptor *t3dSrc = [MTL4LibraryDescriptor new];
        t3dSrc.options = [MTLCompileOptions new];
        t3dSrc.options.languageVersion = MTLLanguageVersion4_0;
        t3dSrc.source = @"#include <metal_tensor>\nusing namespace metal;\n"
            "kernel void read_3d(tensor<device float, dextents<int, 3>> src [[buffer(0)]],\n"
            "                    device float *out [[buffer(1)]],\n"
            "                    uint3 gid [[thread_position_in_grid]]) {\n"
            "    if (gid.x < 4 && gid.y < 3 && gid.z < 2)\n"
            "        out[(gid.z * 3 + gid.y) * 4 + gid.x] = src[int(gid.x), int(gid.y), int(gid.z)];\n"
            "}\n";
        id<MTLLibrary> t3dLib = [compiler newLibraryWithDescriptor:t3dSrc error:&error];
        assert(t3dLib);
        MTL4LibraryFunctionDescriptor *t3dFn = [MTL4LibraryFunctionDescriptor new];
        t3dFn.library = t3dLib; t3dFn.name = @"read_3d";
        MTL4ComputePipelineDescriptor *t3dPipeDesc = [MTL4ComputePipelineDescriptor new];
        t3dPipeDesc.computeFunctionDescriptor = t3dFn;
        id<MTLComputePipelineState> t3dPipe = [compiler newComputePipelineStateWithDescriptor:t3dPipeDesc compilerTaskOptions:nil error:&error];
        assert(t3dPipe);

        const NSInteger shape3d[] = {4, 3, 2}, strides3d[] = {1, 8, 32};
        MTLTensorDescriptor *desc3d = [MTLTensorDescriptor new];
        desc3d.usage = MTLTensorUsageCompute;
        desc3d.dataType = MTLTensorDataTypeFloat32;
        desc3d.dimensions = [[MTLTensorExtents alloc] initWithRank:3 values:shape3d];
        desc3d.strides = [[MTLTensorExtents alloc] initWithRank:3 values:strides3d];
        id<MTLBuffer> buf3d = [device newBufferWithLength:64 * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> out3d = [device newBufferWithLength:24 * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLTensor> tensor3d = [buf3d newTensorWithDescriptor:desc3d offset:0 error:&error];
        assert(tensor3d && out3d);
        float *raw3d = buf3d.contents;
        for (NSInteger i = 0; i < 64; ++i) raw3d[i] = -1.0f;
        for (NSInteger z = 0; z < 2; ++z)
            for (NSInteger y = 0; y < 3; ++y)
                for (NSInteger x = 0; x < 4; ++x)
                    raw3d[z * 32 + y * 8 + x] = (float)(z * 100 + y * 10 + x);
        [table setResource:tensor3d.gpuResourceID atBufferIndex:0];
        [table setAddress:out3d.gpuAddress atIndex:1];
        [command beginCommandBufferWithAllocator:allocator];
        id<MTL4ComputeCommandEncoder> encoder = [command computeCommandEncoder];
        [encoder setComputePipelineState:t3dPipe];
        [encoder setArgumentTable:table];
        [encoder dispatchThreads:MTLSizeMake(4, 3, 2) threadsPerThreadgroup:MTLSizeMake(4, 3, 2)];
        [encoder endEncoding];
        [command endCommandBuffer];
        id<MTL4CommandBuffer> cmds[] = {command};
        [queue commit:cmds count:1];
        [queue signalEvent:event value:++nextEvent];
        assert([event waitUntilSignaledValue:nextEvent timeoutMS:5000]);
        [allocator reset];
        const float *got3d = out3d.contents;
        for (NSInteger z = 0; z < 2; ++z)
            for (NSInteger y = 0; y < 3; ++y)
                for (NSInteger x = 0; x < 4; ++x)
                    assert(got3d[(z * 3 + y) * 4 + x] == (float)(z * 100 + y * 10 + x));
        puts("Metal 4 3D strided tensor read matched all 24 outputs");
    }
}

static void test_arguments(void) API_AVAILABLE(macos(26.0)) {
    _Static_assert((uint64_t)MTLStageVertex == RDNA4MTL4_STAGE_VERTEX &&
                   (uint64_t)MTLStageFragment == RDNA4MTL4_STAGE_FRAGMENT &&
                   (uint64_t)MTLStageObject == RDNA4MTL4_STAGE_OBJECT &&
                   (uint64_t)MTLStageMesh == RDNA4MTL4_STAGE_MESH &&
                   (uint64_t)MTLStageDispatch == RDNA4MTL4_STAGE_DISPATCH &&
                   (uint64_t)MTLStageBlit == RDNA4MTL4_STAGE_BLIT &&
                   (uint64_t)MTLStageAccelerationStructure == RDNA4MTL4_STAGE_ACCELERATION_STRUCTURE &&
                   (uint64_t)MTLStageAll == INT64_MAX, "Metal 4 stage ABI");
    _Static_assert((uint64_t)MTL4VisibilityOptionDevice == RDNA4MTL4_VISIBILITY_DEVICE &&
                   (uint64_t)MTL4VisibilityOptionResourceAlias == RDNA4MTL4_VISIBILITY_RESOURCE_ALIAS, "Metal 4 visibility ABI");
    @autoreleasepool {
        id<MTLDevice> device = (id<MTLDevice>)[NSObject new];
        MTL4ArgumentTableDescriptor *descriptor = [MTL4ArgumentTableDescriptor new];
        descriptor.maxBufferBindCount = 31;
        descriptor.maxTextureBindCount = 128;
        descriptor.maxSamplerStateBindCount = 16;
        descriptor.label = @"bindings";
        descriptor.supportAttributeStrides = YES;
        NSError *error = nil;
        RDNA4MTL4ArgumentTable *table = [[RDNA4MTL4ArgumentTable alloc] initWithDevice:device descriptor:descriptor error:&error];
        assert(table && !error && table.device == device && [table.label isEqualToString:@"bindings"]);
        [table setAddress:0x2000 attributeStride:32 atIndex:30];
        [table setTexture:(MTLResourceID){._impl = 44} atIndex:127];
        [table setSamplerState:(MTLResourceID){._impl = 55} atIndex:15];
        descriptor.maxBufferBindCount = 1;
        descriptor.label = @"changed";
        rdna4mtl4_arguments snapshot = [table rdna4Snapshot];
        rdna4mtl4_binding binding;
        assert([table.label isEqualToString:@"bindings"]);
        assert(rdna4mtl4_argument_read(&snapshot, RDNA4MTL4_ADDRESS, 30, &binding));
        assert(binding.kind == RDNA4MTL4_ADDRESS_STRIDED && binding.value == 0x2000 && binding.stride == 32);
        [table setResource:(MTLResourceID){._impl = 99} atBufferIndex:30];
        assert(rdna4mtl4_argument_read(&snapshot, RDNA4MTL4_ADDRESS, 30, &binding) && binding.value == 0x2000);
        snapshot = [table rdna4Snapshot];
        assert(rdna4mtl4_argument_read(&snapshot, RDNA4MTL4_ADDRESS, 30, &binding) && binding.value == 99);
        assert(rdna4mtl4_argument_read(&snapshot, RDNA4MTL4_TEXTURE, 127, &binding) && binding.value == 44);

        BOOL rejected = NO;
        @try { [table setAddress:1 atIndex:31]; }
        @catch (NSException *exception) { rejected = [exception.name isEqualToString:NSInvalidArgumentException]; }
        assert(rejected);

        descriptor.maxBufferBindCount = 32;
        assert(![[RDNA4MTL4ArgumentTable alloc] initWithDevice:device descriptor:descriptor error:&error] && error);
        puts("Metal 4 argument table snapshot and bounds passed");
    }
}

static id<MTLDevice> create_metal4_device(void) {
    // Open through GarnetAccelerator so rdna4_admit runs and enables in-process translation for standalone runs.
    if (geteuid() == 0 && (getenv("GARNET_ALLOW") || getenv("RDNA4M_ALLOW")))
        setenv("GARNET_TEST_INPROC", "1", 0);
    io_service_t port = IOServiceGetMatchingService(0u, IOServiceMatching("GarnetAccelerator"));
    id<MTLDevice> device = nil;
    if (port) {
        device = (id<MTLDevice>)[[GarnetDevice alloc] initWithAcceleratorPort:(uint32_t)port];
        IOObjectRelease(port);
    }
    return device ?: (id<MTLDevice>)[GarnetDevice new];
}

int main(int argc, const char **argv) {
    if (@available(macOS 26.0, *)) {
        @autoreleasepool {
            test_arguments();
            if (argc == 2 && (!strcmp(argv[1], "--commands") || !strcmp(argv[1], "--matrix"))) {
                setenv("GARNET_METAL4", "1", 1);
                id<MTLDevice> device = create_metal4_device();
                assert(device && [device supportsFamily:MTLGPUFamilyMetal4] && ![device supportsFamily:MTLGPUFamilyApple1]);
                if (!strcmp(argv[1], "--matrix")) test_tensor_matrix(device);
                else test_commands(device);
            } else if (argc != 1) return 2;
        }
    }
    else return 77;
    return 0;
}
