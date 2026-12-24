// Metal 4 encoder commands on the native backend: indirect dispatches and draws,
// acceleration structures, timestamps and attribute-table bindings.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "#include <metal_raytracing>\n"
     "using namespace metal;\nusing namespace metal::raytracing;\n"
     "kernel void fill(device uint *out [[buffer(0)]], uint3 p [[thread_position_in_grid]],\n"
     "                 uint3 grid [[threads_per_grid]]) { out[p.x] = grid.x * 100 + p.x; }\n"
     "kernel void paint(texture2d<uint, access::write> out [[texture(0)]],\n"
     "                  uint2 p [[thread_position_in_grid]], uint2 grid [[threads_per_grid]]) {\n"
     "  out.write(uint4(grid.x * 100 + grid.y), p); }\n"
     "struct Out { float4 position [[position]]; };\n"
     "vertex Out vs(const device float2 *p [[buffer(0)]], uint v [[vertex_id]]) {\n"
     "  return {float4(p[v], 0, 1)}; }\n"
     "fragment float4 fs() { return float4(0, 1, 0, 1); }\n"
     "kernel void trace(instance_acceleration_structure scene [[buffer(0)]],\n"
     "                  device uint *out [[buffer(1)]]) {\n"
     "  intersector<triangle_data, instancing> it;\n"
     "  ray r(float3(0, 0, 0), float3(0, 0, 1), 0.0, 10.0);\n"
     "  auto hit = it.intersect(r, scene, 0xff);\n"
     "  out[0] = hit.type == intersection_type::triangle ? 7 + hit.user_instance_id : 1; }\n";

/* A Metal 4 commit returns before the GPU has run the work. */
API_AVAILABLE(macos(26.0))
static void run_and_wait(id<MTL4CommandQueue> queue, const id<MTL4CommandBuffer> *batch) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    MTL4CommitOptions *options = [MTL4CommitOptions new];
    [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
        (void)feedback;
        dispatch_semaphore_signal(done);
    }];
    [queue commit:batch count:1 options:options];
    dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
}

static int run(id<MTLDevice> device) API_AVAILABLE(macos(26.0)) {
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
    if (!library) NSLog(@"%@", error);
    CHECK(library);
    id<MTLComputePipelineState> (^compute)(NSString *) = ^(NSString *name) {
        NSError *e = nil;
        id<MTLComputePipelineState> p =
            [device newComputePipelineStateWithFunction:[library newFunctionWithName:name] error:&e];
        if (!p) printf("pipeline %s: %s\n", name.UTF8String, e.description.UTF8String);
        return p;
    };
    id<MTLComputePipelineState> fill = compute(@"fill"), paint = compute(@"paint");
    CHECK(fill && paint);

    MTL4ArgumentTableDescriptor *tableDescriptor = [MTL4ArgumentTableDescriptor new];
    tableDescriptor.maxBufferBindCount = 4;
    tableDescriptor.maxTextureBindCount = 1;
    id<MTL4ArgumentTable> table = [device newArgumentTableWithDescriptor:tableDescriptor error:&error];
    id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
    id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
    id<MTL4CommandBuffer> command = [device newCommandBuffer];
    CHECK(table && allocator && queue && command);
    const id<MTL4CommandBuffer> batch[] = {command};

    id<MTLBuffer> (^shared)(NSUInteger) = ^(NSUInteger length) {
        id<MTLBuffer> b = [device newBufferWithLength:length options:MTLResourceStorageModeShared];
        memset(b.contents, 0, length);
        return b;
    };
    MTL4BufferRange (^whole)(id<MTLBuffer>) = ^(id<MTLBuffer> b) {
        return MTL4BufferRangeMake(b.gpuAddress, b.length);
    };

    /* Indirect dispatches whose arguments the GPU writes. */
    id<MTLBuffer> source = shared(48);
    const uint32_t arguments[12] = {3, 1, 1, 0, /* threads */ 10, 1, 1, 4, 1, 1, 0, 0};
    memcpy(source.contents, arguments, sizeof(arguments));
    id<MTLBuffer> indirect = [device newBufferWithLength:48 options:MTLResourceStorageModePrivate];
    id<MTLBuffer> byGroups = shared(64), byThreads = shared(64), pixels = shared(6 * 5 * 4);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
                                                                                  width:6 height:5 mipmapped:NO];
    td.usage = MTLTextureUsageShaderWrite;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> image = [device newTextureWithDescriptor:td];
    id<MTLBuffer> imageArguments = shared(24);
    const uint32_t imageSizes[6] = {6, 5, 1, 4, 4, 1};
    memcpy(imageArguments.contents, imageSizes, sizeof(imageSizes));

    MTL4CounterHeapDescriptor *heapDescriptor = [MTL4CounterHeapDescriptor new];
    heapDescriptor.type = MTL4CounterHeapTypeTimestamp;
    heapDescriptor.count = 3;
    id<MTL4CounterHeap> counters = [device newCounterHeapWithDescriptor:heapDescriptor error:&error];
    id<MTLBuffer> resolved = shared(3 * sizeof(MTL4TimestampHeapEntry));
    CHECK(counters);

    [command beginCommandBufferWithAllocator:allocator];
    [command writeTimestampIntoHeap:counters atIndex:0];
    id<MTL4ComputeCommandEncoder> encoder = [command computeCommandEncoder];
    CHECK(encoder.commandBuffer == command);
    [encoder pushDebugGroup:@"indirect"];
    [encoder copyFromBuffer:source sourceOffset:0 toBuffer:indirect destinationOffset:0 size:48];
    [encoder setArgumentTable:table];
    [encoder setComputePipelineState:fill];
    [table setAddress:byGroups.gpuAddress atIndex:0];
    [encoder dispatchThreadgroupsWithIndirectBuffer:indirect.gpuAddress
                              threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
    [table setAddress:byThreads.gpuAddress atIndex:0];
    [encoder dispatchThreadsWithIndirectBuffer:indirect.gpuAddress + 16];
    [encoder setComputePipelineState:paint];
    [table setTexture:image.gpuResourceID atIndex:0];
    [encoder dispatchThreadsWithIndirectBuffer:imageArguments.gpuAddress];
    [encoder barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit
                     visibilityOptions:MTL4VisibilityOptionDevice];
    [encoder copyFromTexture:image sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                  sourceSize:MTLSizeMake(6, 5, 1) toBuffer:pixels destinationOffset:0
      destinationBytesPerRow:24 destinationBytesPerImage:120];
    [encoder popDebugGroup];
    [encoder endEncoding];
    [command writeTimestampIntoHeap:counters atIndex:1];
    [command resolveCounterHeap:counters withRange:NSMakeRange(0, 3) intoBuffer:whole(resolved)
                      waitFence:nil updateFence:nil];
    [command endCommandBuffer];
    run_and_wait(queue, batch);
    if ([(id)command error]) NSLog(@"%@", [(id)command error]);
    CHECK(![(id)command error]);
    for (uint32_t i = 0; i < 16; ++i) {
        CHECK(((uint32_t *)byGroups.contents)[i] == (i < 12 ? 1200 + i : 0));
        CHECK(((uint32_t *)byThreads.contents)[i] == (i < 10 ? 1000 + i : 0));
    }
    for (uint32_t i = 0; i < 30; ++i) CHECK(((uint32_t *)pixels.contents)[i] == 605);
    NSData *samples = [counters resolveCounterRange:NSMakeRange(0, 3)];
    CHECK(samples.length == resolved.length && !memcmp(samples.bytes, resolved.contents, resolved.length));
    const MTL4TimestampHeapEntry *stamps = samples.bytes;
    CHECK(stamps[0].timestamp && stamps[1].timestamp >= stamps[0].timestamp && !stamps[2].timestamp);
    puts("PASS indirect dispatch and counter resolve");

    /* Indexed and indirect draws. */
    MTL4LibraryFunctionDescriptor *vertex = [MTL4LibraryFunctionDescriptor new];
    vertex.library = library;
    vertex.name = @"vs";
    MTL4LibraryFunctionDescriptor *fragment = [MTL4LibraryFunctionDescriptor new];
    fragment.library = library;
    fragment.name = @"fs";
    MTL4RenderPipelineDescriptor *rpd = [MTL4RenderPipelineDescriptor new];
    rpd.vertexFunctionDescriptor = vertex;
    rpd.fragmentFunctionDescriptor = fragment;
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTL4Compiler> compiler = [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error];
    id<MTLRenderPipelineState> draw =
        [compiler newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:nil error:&error];
    CHECK(draw);
    id<MTLBuffer> positions = shared(24), indices = shared(12), drawArguments = shared(16);
    const float triangle[6] = {-1, -1, 3, -1, -1, 3};
    memcpy(positions.contents, triangle, sizeof(triangle));
    const uint32_t order[3] = {0, 1, 2};
    memcpy(indices.contents, order, sizeof(order));
    const uint32_t drawn[4] = {3, 1, 0, 0};
    memcpy(drawArguments.contents, drawn, sizeof(drawn));
    MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:8 height:8 mipmapped:NO];
    cd.usage = MTLTextureUsageRenderTarget;
    cd.storageMode = MTLStorageModeShared;
    for (int variant = 0; variant < 2; ++variant) {
        id<MTLTexture> target = [device newTextureWithDescriptor:cd];
        MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        [allocator reset];
        [command beginCommandBufferWithAllocator:allocator];
        id<MTL4RenderCommandEncoder> render = [command renderCommandEncoderWithDescriptor:pass];
        CHECK(render && render.commandBuffer == command);
        [render setRenderPipelineState:draw];
        [render setTriangleFillMode:MTLTriangleFillModeFill];
        [table setAddress:positions.gpuAddress atIndex:0];
        [render setArgumentTable:table atStages:MTLRenderStageVertex];
        if (variant)
            [render drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:drawArguments.gpuAddress];
        else
            [render drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt32
                              indexBuffer:indices.gpuAddress indexBufferLength:12];
        [render writeTimestampWithGranularity:MTL4TimestampGranularityPrecise
                                   afterStage:MTLRenderStageFragment intoHeap:counters atIndex:2];
        [render endEncoding];
        [command endCommandBuffer];
        run_and_wait(queue, batch);
        if ([(id)command error]) NSLog(@"%@", [(id)command error]);
    CHECK(![(id)command error]);
        uint8_t pixel[4] = {0};
        [target getBytes:pixel bytesPerRow:32 fromRegion:MTLRegionMake2D(3, 3, 1, 1) mipmapLevel:0];
        CHECK(pixel[1] == 255 && !pixel[0]);
    }
    CHECK(((const MTL4TimestampHeapEntry *)[counters resolveCounterRange:NSMakeRange(2, 1)].bytes)->timestamp);
    puts("PASS indexed and indirect draws");

    if (!device.supportsRaytracing) return 0;
    id<MTLComputePipelineState> trace = compute(@"trace");
    CHECK(trace);
    id<MTLBuffer> vertices = shared(36);
    const float corners[9] = {-1, -1, 1, 3, -1, 1, -1, 3, 1};
    memcpy(vertices.contents, corners, sizeof(corners));
    MTL4AccelerationStructureTriangleGeometryDescriptor *geometry =
        [MTL4AccelerationStructureTriangleGeometryDescriptor new];
    geometry.vertexBuffer = whole(vertices);
    geometry.vertexFormat = MTLAttributeFormatFloat3;
    geometry.vertexStride = 12;
    geometry.triangleCount = 1;
    geometry.opaque = YES;
    MTL4PrimitiveAccelerationStructureDescriptor *primitive = [MTL4PrimitiveAccelerationStructureDescriptor new];
    primitive.geometryDescriptors = @[geometry];
    MTLAccelerationStructureSizes sizes = [device accelerationStructureSizesWithDescriptor:primitive];
    CHECK(sizes.accelerationStructureSize);
    id<MTLAccelerationStructure> bottom = [device newAccelerationStructureWithSize:sizes.accelerationStructureSize];
    id<MTLBuffer> scratch = [device newBufferWithLength:sizes.buildScratchBufferSize + 256
                                                options:MTLResourceStorageModePrivate];
    id<MTLBuffer> compactSize = shared(8);
    CHECK(bottom && scratch);
    [allocator reset];
    [command beginCommandBufferWithAllocator:allocator];
    encoder = [command computeCommandEncoder];
    [encoder buildAccelerationStructure:bottom descriptor:primitive scratchBuffer:whole(scratch)];
    [encoder writeCompactedAccelerationStructureSize:bottom toBuffer:whole(compactSize)];
    [encoder endEncoding];
    [command endCommandBuffer];
    run_and_wait(queue, batch);
    if ([(id)command error]) NSLog(@"%@", [(id)command error]);
    CHECK(![(id)command error]);
    const uint64_t compactBytes = *(uint64_t *)compactSize.contents;
    CHECK(compactBytes && compactBytes <= sizes.accelerationStructureSize);
    id<MTLAccelerationStructure> compacted = [device newAccelerationStructureWithSize:compactBytes];

    id<MTLBuffer> instances = shared(sizeof(MTLIndirectAccelerationStructureInstanceDescriptor));
    MTLIndirectAccelerationStructureInstanceDescriptor *instance = instances.contents;
    instance->transformationMatrix.columns[0].x = 1;
    instance->transformationMatrix.columns[1].y = 1;
    instance->transformationMatrix.columns[2].z = 1;
    instance->mask = 0xff;
    instance->userID = 5;
    instance->accelerationStructureID = compacted.gpuResourceID;
    MTL4InstanceAccelerationStructureDescriptor *scene = [MTL4InstanceAccelerationStructureDescriptor new];
    scene.instanceDescriptorBuffer = whole(instances);
    scene.instanceCount = 1;
    scene.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirect;
    MTLAccelerationStructureSizes topSizes = [device accelerationStructureSizesWithDescriptor:scene];
    CHECK(topSizes.accelerationStructureSize);
    id<MTLAccelerationStructure> top = [device newAccelerationStructureWithSize:topSizes.accelerationStructureSize];
    id<MTLBuffer> topScratch = [device newBufferWithLength:topSizes.buildScratchBufferSize + 256
                                                   options:MTLResourceStorageModePrivate];
    id<MTLBuffer> hit = shared(4);
    [allocator reset];
    [command beginCommandBufferWithAllocator:allocator];
    encoder = [command computeCommandEncoder];
    [encoder copyAndCompactAccelerationStructure:bottom toAccelerationStructure:compacted];
    [encoder buildAccelerationStructure:top descriptor:scene scratchBuffer:whole(topScratch)];
    [table setResource:top.gpuResourceID atBufferIndex:0];
    [table setAddress:hit.gpuAddress atIndex:1];
    [encoder setComputePipelineState:trace];
    [encoder setArgumentTable:table];
    [encoder dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [encoder endEncoding];
    [command endCommandBuffer];
    run_and_wait(queue, batch);
    if ([(id)command error]) NSLog(@"%@", [(id)command error]);
    CHECK(![(id)command error]);
    CHECK(*(uint32_t *)hit.contents == 12);
    puts("PASS acceleration structure build, compaction and trace");
    return 0;
}

int main(int argc, const char **argv) {
    if (argc != 2) return 2;
    alarm(60);
    @autoreleasepool {
        if (@available(macOS 26.0, *)) {
            NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
            NSError *error = nil;
            CHECK([bundle loadAndReturnError:&error]);
            id<MTLDevice> device = [[bundle classNamed:@"GarnetDevice"] new];
            CHECK(device);
            return run(device);
        }
        return 77;
    }
}
