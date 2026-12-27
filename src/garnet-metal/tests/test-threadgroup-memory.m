/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test-threadgroup-memory.m - several threadgroup arguments sized at run time
 * must not overlap, and a compute imageblock must have its own memory.
 *
 * Usage: test-threadgroup-memory [bundle]
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#define FAIL(...) do { printf("THREADGROUP_MEMORY_FAIL "); printf(__VA_ARGS__); printf("\n"); exit(1); } while (0)

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void three(threadgroup uint *b [[threadgroup(3)]],\n"
     "                  threadgroup ushort *a [[threadgroup(0)]],\n"
     "                  threadgroup float4 *c [[threadgroup(20)]],\n"
     "                  device uint *out [[buffer(0)]],\n"
     "                  uint i [[thread_index_in_threadgroup]], uint g [[thread_position_in_grid]]) {\n"
     "    a[i] = ushort(1000 + g); b[i] = 200000 + g; c[i] = float4(300000 + g);\n"
     "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    uint j = 63 - i, h = g - i + j;\n"
     "    out[g] = (a[j] == 1000 + h) + 2 * (b[j] == 200000 + h) + 4 * all(c[j] == float4(300000 + h));\n"
     "}\n"
     "kernel void low(threadgroup uint *b [[threadgroup(1)]], threadgroup uint *a [[threadgroup(0)]],\n"
     "                device uint *out [[buffer(0)]],\n"
     "                uint i [[thread_index_in_threadgroup]], uint g [[thread_position_in_grid]]) {\n"
     "    a[i] = 1000 + g; b[i] = 200000 + g;\n"
     "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    uint j = 63 - i, h = g - i + j;\n"
     "    out[g] = 4 + (a[j] == 1000 + h) + 2 * (b[j] == 200000 + h);\n"
     "}\n"
     "kernel void unaligned_dual(threadgroup uint *hist [[threadgroup(0)]],\n"
     "                           threadgroup atomic_int *peak [[threadgroup(1)]],\n"
     "                           device uint *out [[buffer(0)]],\n"
     "                           uint i [[thread_index_in_threadgroup]], uint g [[thread_position_in_grid]]) {\n"
     "    if (i == 0) atomic_store_explicit(peak, 0, memory_order_relaxed);\n"
     "    for (uint k = i; k < 256; k += 64) hist[k] = k + 1;\n"
     "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    if (i == 0) atomic_fetch_max_explicit(peak, (int)hist[255], memory_order_relaxed);\n"
     "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    int m = atomic_load_explicit(peak, memory_order_relaxed);\n"
     "    out[g] = (hist[i] == i + 1) + 2 * (m == 256) + 4;\n"
     "}\n"
     "struct Pixel { half4 color; half2 extra; };\n"
     "kernel void block(imageblock<Pixel, imageblock_layout_explicit> tile,\n"
     "                  threadgroup uint *a [[threadgroup(0)]], threadgroup uint *b [[threadgroup(1)]],\n"
     "                  texture2d<half, access::write> color [[texture(0)]],\n"
     "                  texture2d<half, access::write> extra [[texture(1)]],\n"
     "                  device atomic_uint &bad [[buffer(0)]],\n"
     "                  ushort2 p [[thread_position_in_threadgroup]], ushort2 g [[thread_position_in_grid]],\n"
     "                  uint i [[thread_index_in_threadgroup]]) {\n"
     "    a[i] = i + 7; b[i] = i + 9000;\n"
     "    threadgroup_imageblock Pixel *t = tile.data(p);\n"
     "    t->color = half4(g.x, g.y, 3, 1); t->extra = half2(g.y, g.x);\n"
     "    threadgroup_barrier(mem_flags::mem_threadgroup | mem_flags::mem_threadgroup_imageblock);\n"
     "    if (a[i] != i + 7 || b[i] != i + 9000) atomic_fetch_add_explicit(&bad, 1, memory_order_relaxed);\n"
     "    if (all(p == 0)) {\n"
     "        color.write(tile.slice(t->color), g);\n"
     "        extra.write(tile.slice(t->extra), g);\n"
     "    }\n"
     "}\n";

enum { kThreads = 64 * 16, kWidth = 64, kHeight = 32 };

static void check(id<MTLBuffer> out, const char *name) {
    const uint32_t *v = out.contents;
    for (uint32_t i = 0; i < kThreads; ++i)
        if (v[i] != 7u) FAIL("%s: thread %u saw mask %u, expected 7", name, i, v[i]);
    memset(out.contents, 0, out.length);
}

static id<MTLComputePipelineState> pipeline(id<MTLDevice> device, id<MTLLibrary> library, NSString *name, BOOL icb) {
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    d.computeFunction = [library newFunctionWithName:name];
    d.supportIndirectCommandBuffers = icb;
    NSError *error = nil;
    id<MTLComputePipelineState> state = [device newComputePipelineStateWithDescriptor:d options:0 reflection:nil error:&error];
    if (!state) FAIL("pipeline %s: %s", name.UTF8String, error.description.UTF8String);
    return state;
}

static void finish(id<MTLCommandBuffer> cb, const char *name) {
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) FAIL("%s: %s", name, cb.error.description.UTF8String);
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        id<MTLDevice> device = nil;
        if (argc > 1) {
            [[NSBundle bundleWithPath:@(argv[1])] load];
            device = [NSClassFromString(@"GarnetDevice") new];
        } else {
            device = MTLCreateSystemDefaultDevice();
        }
        id<MTLCommandQueue> queue = [device newCommandQueue];
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
        if (!library) FAIL("library: %s", error.description.UTF8String);
        id<MTLBuffer> out = [device newBufferWithLength:kThreads * 4 options:MTLResourceStorageModeShared];
        const MTLSize groups = MTLSizeMake(16, 1, 1), local = MTLSizeMake(64, 1, 1);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:pipeline(device, library, @"three", NO)];
        [e setBuffer:out offset:0 atIndex:0];
        [e setThreadgroupMemoryLength:128 atIndex:0];
        [e setThreadgroupMemoryLength:256 atIndex:3];
        [e setThreadgroupMemoryLength:1024 atIndex:20];
        [e dispatchThreadgroups:groups threadsPerThreadgroup:local];
        [e endEncoding];
        finish(cb, "three");
        check(out, "three");

        cb = [queue commandBuffer];
        e = [cb computeCommandEncoder];
        [e setComputePipelineState:pipeline(device, library, @"unaligned_dual", NO)];
        [e setBuffer:out offset:0 atIndex:0];
        [e setThreadgroupMemoryLength:1024 atIndex:0];
        [e setThreadgroupMemoryLength:4 atIndex:1];
        [e dispatchThreadgroups:groups threadsPerThreadgroup:local];
        [e endEncoding];
        finish(cb, "unaligned_dual");
        check(out, "unaligned_dual");

        MTLIndirectCommandBufferDescriptor *id_ = [MTLIndirectCommandBufferDescriptor new];
        id_.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
        id_.inheritBuffers = NO;
        id_.inheritPipelineState = NO;
        id_.maxKernelBufferBindCount = 1;
        id<MTLIndirectCommandBuffer> icb = [device newIndirectCommandBufferWithDescriptor:id_ maxCommandCount:1
                                                                                  options:MTLResourceStorageModeShared];
        id<MTLIndirectComputeCommand> command = [icb indirectComputeCommandAtIndex:0];
        [command setComputePipelineState:pipeline(device, library, @"low", YES)];
        [command setKernelBuffer:out offset:0 atIndex:0];
        [command setThreadgroupMemoryLength:256 atIndex:0];
        [command setThreadgroupMemoryLength:256 atIndex:1];
        [command concurrentDispatchThreadgroups:groups threadsPerThreadgroup:local];
        cb = [queue commandBuffer];
        e = [cb computeCommandEncoder];
        [e useResource:out usage:MTLResourceUsageWrite];
        [e executeCommandsInBuffer:icb withRange:NSMakeRange(0, 1)];
        [e endEncoding];
        finish(cb, "indirect command");
        check(out, "indirect command");

        id<MTLTexture> textures[2];
        const MTLPixelFormat formats[2] = {MTLPixelFormatRGBA16Float, MTLPixelFormatRG16Float};
        for (int i = 0; i < 2; ++i) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:formats[i]
                                                                                          width:kWidth height:kHeight mipmapped:NO];
            td.usage = MTLTextureUsageShaderWrite;
            td.storageMode = MTLStorageModeShared;
            textures[i] = [device newTextureWithDescriptor:td];
        }
        id<MTLComputePipelineState> block = pipeline(device, library, @"block", NO);
        for (int explicitSize = 0; explicitSize < 2; ++explicitSize) {
            memset(out.contents, 0, out.length);
            cb = [queue commandBuffer];
            e = [cb computeCommandEncoder];
            [e setComputePipelineState:block];
            [e setBuffer:out offset:0 atIndex:0];
            [e setTexture:textures[0] atIndex:0];
            [e setTexture:textures[1] atIndex:1];
            [e setThreadgroupMemoryLength:32 * 16 * 4 atIndex:0];
            [e setThreadgroupMemoryLength:32 * 16 * 4 atIndex:1];
            if (explicitSize) [e setImageblockWidth:32 height:16];
            [e dispatchThreadgroups:MTLSizeMake(kWidth / 32, kHeight / 16, 1) threadsPerThreadgroup:MTLSizeMake(32, 16, 1)];
            [e endEncoding];
            finish(cb, "imageblock");
            if (*(uint32_t *)out.contents) FAIL("imageblock overlaps threadgroup memory");
            __fp16 color[kHeight][kWidth][4], extra[kHeight][kWidth][2];
            [textures[0] getBytes:color bytesPerRow:kWidth * 8 fromRegion:MTLRegionMake2D(0, 0, kWidth, kHeight) mipmapLevel:0];
            [textures[1] getBytes:extra bytesPerRow:kWidth * 4 fromRegion:MTLRegionMake2D(0, 0, kWidth, kHeight) mipmapLevel:0];
            for (int y = 0; y < kHeight; ++y)
                for (int x = 0; x < kWidth; ++x)
                    if (color[y][x][0] != x || color[y][x][1] != y || color[y][x][2] != 3 || extra[y][x][0] != y ||
                        extra[y][x][1] != x)
                        FAIL("imageblock pixel %d,%d is %g %g %g / %g %g", x, y, (double)color[y][x][0],
                             (double)color[y][x][1], (double)color[y][x][2], (double)extra[y][x][0], (double)extra[y][x][1]);
        }
        printf("THREADGROUP_MEMORY_PASS\n");
    }
    return 0;
}
