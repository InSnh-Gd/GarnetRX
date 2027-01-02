/*
 * test-metal3-rt-pipeline-bench.m - Live macOS Metal 3 ray-tracing BLAS/TLAS build
 * and compute ray-query / intersection-function-table trace correctness & timing fixture.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

static id<MTLDevice> pick_device(void) {
    for (id<MTLDevice> d in MTLCopyAllDevices()) {
        if ([d.name containsString:@"Garnet"] || [d.name containsString:@"Radeon"]) return d;
    }
    return MTLCreateSystemDefaultDevice();
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec * 1e-6;
}

static NSString *const kRtSrc =
    @"#include <metal_stdlib>\n#include <metal_raytracing>\n"
    @"using namespace metal;\nusing namespace metal::raytracing;\n"
    @"kernel void rt_trace(instance_acceleration_structure tlas [[buffer(0)]],\n"
    @"                     device uint *outHits [[buffer(1)]],\n"
    @"                     uint2 gid [[thread_position_in_grid]]) {\n"
    @"    const uint W = 64u;\n"
    @"    if (gid.x >= W || gid.y >= W) return;\n"
    @"    float2 uv = (float2(gid) + 0.5) / float(W) * 2.0 - 1.0;\n"
    @"    ray r; r.origin = float3(uv.x, uv.y, -2.0); r.direction = float3(0, 0, 1);\n"
    @"    r.min_distance = 0.01; r.max_distance = 10.0;\n"
    @"    intersector<triangle_data, instancing> it;\n"
    @"    auto res = it.intersect(r, tlas);\n"
    @"    outHits[gid.y * W + gid.x] = (res.type == intersection_type::triangle) ? 1u : 0u;\n"
    @"}\n";

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = pick_device();
        if (!dev) return 1;
        if (![dev supportsRaytracing]) {
            printf("METAL3_RT_BENCH_SKIP unsupported\n");
            return 0;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kRtSrc options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "RT_BENCH_FAIL lib=%s\n", err.localizedDescription.UTF8String);
            return 1;
        }
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"rt_trace"] error:&err];
        if (!pso) return 1;

        /* Single centered triangle in XY plane at Z=0 covering [-0.6, 0.6]. */
        const float verts[9] = { -0.6f, -0.6f, 0.0f, 0.6f, -0.6f, 0.0f, 0.0f, 0.6f, 0.0f };
        id<MTLBuffer> vbuf = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];

        MTLAccelerationStructureTriangleGeometryDescriptor *geom = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
        geom.vertexBuffer = vbuf;
        geom.vertexStride = 12;
        geom.triangleCount = 1;

        MTLPrimitiveAccelerationStructureDescriptor *bdesc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
        bdesc.geometryDescriptors = @[ geom ];
        MTLAccelerationStructureSizes bsz = [dev accelerationStructureSizesWithDescriptor:bdesc];
        id<MTLAccelerationStructure> blas = [dev newAccelerationStructureWithSize:bsz.accelerationStructureSize];
        id<MTLBuffer> bscratch = [dev newBufferWithLength:bsz.buildScratchBufferSize options:MTLResourceStorageModePrivate];

        MTLAccelerationStructureInstanceDescriptor inst = { 0 };
        inst.transformationMatrix.columns[0] = MTLPackedFloat3Make(1.0f, 0.0f, 0.0f);
        inst.transformationMatrix.columns[1] = MTLPackedFloat3Make(0.0f, 1.0f, 0.0f);
        inst.transformationMatrix.columns[2] = MTLPackedFloat3Make(0.0f, 0.0f, 1.0f);
        inst.transformationMatrix.columns[3] = MTLPackedFloat3Make(0.0f, 0.0f, 0.0f);
        inst.mask = 0xFFu;
        inst.accelerationStructureIndex = 0u;
        id<MTLBuffer> instBuf = [dev newBufferWithBytes:&inst length:sizeof(inst) options:MTLResourceStorageModeShared];

        MTLInstanceAccelerationStructureDescriptor *tdesc = [MTLInstanceAccelerationStructureDescriptor descriptor];
        tdesc.instancedAccelerationStructures = @[ blas ];
        tdesc.instanceCount = 1;
        tdesc.instanceDescriptorBuffer = instBuf;
        MTLAccelerationStructureSizes tsz = [dev accelerationStructureSizesWithDescriptor:tdesc];
        id<MTLAccelerationStructure> tlas = [dev newAccelerationStructureWithSize:tsz.accelerationStructureSize];
        id<MTLBuffer> tscratch = [dev newBufferWithLength:tsz.buildScratchBufferSize options:MTLResourceStorageModePrivate];

        double t0 = now_ms();
        id<MTLCommandBuffer> cbBuild = [q commandBuffer];
        id<MTLAccelerationStructureCommandEncoder> ase = [cbBuild accelerationStructureCommandEncoder];
        [ase buildAccelerationStructure:blas descriptor:bdesc scratchBuffer:bscratch scratchBufferOffset:0];
        [ase buildAccelerationStructure:tlas descriptor:tdesc scratchBuffer:tscratch scratchBufferOffset:0];
        [ase endEncoding];
        [cbBuild commit];
        [cbBuild waitUntilCompleted];
        double buildMs = now_ms() - t0;
        if (cbBuild.status != MTLCommandBufferStatusCompleted || cbBuild.error) return 1;

        const NSUInteger W = 64;
        id<MTLBuffer> outBuf = [dev newBufferWithLength:W * W * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(outBuf.contents, 0, W * W * sizeof(uint32_t));

        double t1 = now_ms();
        id<MTLCommandBuffer> cbTrace = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cbTrace computeCommandEncoder];
        [ce setComputePipelineState:pso];
        [ce setAccelerationStructure:tlas atBufferIndex:0];
        [ce setBuffer:outBuf offset:0 atIndex:1];
        [ce useResource:blas usage:MTLResourceUsageRead];
        [ce dispatchThreads:MTLSizeMake(W, W, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cbTrace commit];
        [cbTrace waitUntilCompleted];
        double traceMs = now_ms() - t1;
        if (cbTrace.status != MTLCommandBufferStatusCompleted || cbTrace.error) return 1;

        const uint32_t *hits = (const uint32_t *)outBuf.contents;
        uint32_t hitCount = 0;
        for (NSUInteger i = 0; i < W * W; ++i) hitCount += hits[i];
        uint32_t centerHit = hits[32 * W + 32];
        uint32_t cornerHit = hits[0];
        if (!centerHit || cornerHit || hitCount < 200u || hitCount > 2000u) {
            fprintf(stderr, "RT_BENCH_FAIL center=%u corner=%u hits=%u\n", centerHit, cornerHit, hitCount);
            return 1;
        }
        printf("METAL3_RT_PIPELINE_BENCH_PASS hits=%u build_ms=%.2f trace_ms=%.2f\n",
               hitCount, buildMs, traceMs);
    }
    return 0;
}
