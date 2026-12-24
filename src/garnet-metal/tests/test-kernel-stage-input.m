// Kernels with [[stage_in]]: attributes come from bound buffers at the thread's place in the stage-in region.
//   clang -arch x86_64 -fobjc-arc -framework Foundation -framework Metal -o /tmp/t test-kernel-stage-input.m && /tmp/t GarnetMetal.bundle
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

@interface NSObject (GarnetDevice)
+ (id)createDefaultDeviceWithError:(NSError **)error;
- (void)dispatchThreadsWithIndirectBuffer:(id<MTLBuffer>)buffer indirectBufferOffset:(NSUInteger)offset;
@end

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d %s\n", __LINE__, #x); exit(1); } } while (0)

enum { W = 24, H = 5, Elements = 40 };

static NSString *const shaders = @
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "struct In { float4 color [[attribute(0)]]; int2 pair [[attribute(3)]]; half row [[attribute(5)]]; uint one [[attribute(7)]]; };\n"
    "struct Out { float4 color; int2 pair; float row; uint one; uint3 origin; uint3 size; };\n"
    "kernel void fetch(In in [[stage_in]], device Out *out [[buffer(9)]], uint3 p [[thread_position_in_grid]],\n"
    "                  uint3 origin [[grid_origin]], uint3 size [[grid_size]], uint3 grid [[threads_per_grid]]) {\n"
    "  out[p.y * grid.x + p.x] = {in.color, in.pair, float(in.row), in.one, origin, size}; }\n"
    "kernel void produce(device uint *args [[buffer(0)]]) { uint v[6] = {3, 1, 0, 24, 5, 1}; for (int i = 0; i < 6; ++i) args[i] = v[i]; }\n"
    "struct Args { command_buffer commands [[id(0)]]; };\n"
    "kernel void encode(device Args &a [[buffer(0)]], device const void *c [[buffer(1)]], device const void *pairs [[buffer(2)]],\n"
    "                   device const void *rows [[buffer(3)]], device const void *one [[buffer(4)]],\n"
    "                   device const void *index [[buffer(5)]], device void *out [[buffer(6)]]) {\n"
    "  compute_command k(a.commands, 0);\n"
    "  k.set_kernel_buffer((device const float *)c, 1); k.set_kernel_buffer((device const float *)pairs, 2);\n"
    "  k.set_kernel_buffer((device const float *)rows, 4); k.set_kernel_buffer((device const float *)one, 6);\n"
    "  k.set_kernel_buffer((device const float *)index, 8); k.set_kernel_buffer((device float *)out, 9);\n"
    "  k.set_stage_in_region(uint3(3, 1, 0), uint3(24, 5, 1));\n"
    "  k.concurrent_dispatch_threads(uint3(24, 5, 1), uint3(8, 1, 1)); }\n";

typedef struct { float color[4]; int32_t pair[2]; float row; uint32_t one, origin[4], size[4]; } Out;

typedef struct {
    MTLStepFunction pairStep;
    MTLIndexType indexType;
    NSUInteger rate, ox, oy;
    BOOL dynamic, indirectRegion, indirectThreads, commands, gpuCommands;
} Case;

static id<MTLDevice> device;
static id<MTLLibrary> library;
static id<MTLBuffer> colors, pairs, rows, one, index16, index32, shortRows;

static MTLComputePipelineDescriptor *describe(Case c) {
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    d.computeFunction = [library newFunctionWithName:@"fetch"];
    d.supportIndirectCommandBuffers = c.commands || c.gpuCommands;
    MTLStageInputOutputDescriptor *s = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
    s.attributes[0].format = MTLAttributeFormatUChar4Normalized_BGRA;
    s.attributes[0].bufferIndex = 1;
    s.attributes[0].offset = 4;
    s.attributes[3].format = MTLAttributeFormatShort2;
    s.attributes[3].bufferIndex = 2;
    s.attributes[5].format = MTLAttributeFormatFloat;
    s.attributes[5].bufferIndex = 4;
    s.attributes[7].format = MTLAttributeFormatUShort;
    s.attributes[7].bufferIndex = 6;
    s.attributes[7].offset = 2;
    s.layouts[1].stride = c.dynamic ? MTLBufferLayoutStrideDynamic : 12;
    s.layouts[1].stepFunction = MTLStepFunctionThreadPositionInGridX;
    s.layouts[1].stepRate = c.rate;
    s.layouts[2].stride = 4;
    s.layouts[2].stepFunction = c.pairStep;
    s.layouts[4].stride = 4;
    s.layouts[4].stepFunction = MTLStepFunctionThreadPositionInGridY;
    s.layouts[6].stride = 4;
    s.layouts[6].stepFunction = MTLStepFunctionConstant;
    s.layouts[6].stepRate = 0;
    s.indexType = c.indexType;
    s.indexBufferIndex = 8;
    d.stageInputDescriptor = s;
    return d;
}

static id<MTLComputePipelineState> helper(NSString *name) {
    NSError *error = nil;
    id<MTLComputePipelineState> p = [device newComputePipelineStateWithFunction:[library newFunctionWithName:name] error:&error];
    if (!p) fprintf(stderr, "%s\n", error.description.UTF8String);
    CHECK(p);
    return p;
}

static void run(Case c, const char *name) {
    NSError *error = nil;
    id<MTLComputePipelineState> pso = [device newComputePipelineStateWithDescriptor:describe(c) options:0 reflection:nil error:&error];
    if (!pso) fprintf(stderr, "%s: %s\n", name, error.description.UTF8String);
    CHECK(pso);
    const NSUInteger bytes = W * H * sizeof(Out);
    id<MTLBuffer> out = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    memset(out.contents, 0xEE, bytes);
    id<MTLBuffer> index = c.indexType == MTLIndexTypeUInt32 ? index32 : index16;
    id<MTLBuffer> region = [device newBufferWithLength:64 options:MTLResourceStorageModePrivate];
    id<MTLBuffer> threads = [device newBufferWithLength:sizeof(MTLDispatchThreadsIndirectArguments) options:MTLResourceStorageModeShared];
    *(MTLDispatchThreadsIndirectArguments *)threads.contents = (MTLDispatchThreadsIndirectArguments){{W, H, 1}, {8, 1, 1}};

    id<MTLIndirectCommandBuffer> icb = nil;
    id<MTLBuffer> arguments = nil;
    if (c.commands || c.gpuCommands) {
        MTLIndirectCommandBufferDescriptor *d = [MTLIndirectCommandBufferDescriptor new];
        d.commandTypes = MTLIndirectCommandTypeConcurrentDispatchThreads;
        d.inheritPipelineState = c.gpuCommands;
        d.inheritBuffers = NO;
        d.maxKernelBufferBindCount = 10;
        icb = [device newIndirectCommandBufferWithDescriptor:d maxCommandCount:1 options:0];
        CHECK(icb);
    }
    if (c.commands) {
        id<MTLIndirectComputeCommand> k = [icb indirectComputeCommandAtIndex:0];
        [k setComputePipelineState:pso];
        [k setKernelBuffer:colors offset:0 atIndex:1];
        [k setKernelBuffer:pairs offset:0 atIndex:2];
        [k setKernelBuffer:rows offset:0 atIndex:4];
        [k setKernelBuffer:one offset:0 atIndex:6];
        [k setKernelBuffer:index offset:0 atIndex:8];
        [k setKernelBuffer:out offset:0 atIndex:9];
        [k setStageInRegion:MTLRegionMake3D(c.ox, c.oy, 0, W, H, 1)];
        [k concurrentDispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
    }

    id<MTLCommandBuffer> cb = [[device newCommandQueue] commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    if (c.indirectRegion) {
        [e setComputePipelineState:helper(@"produce")];
        [e setBuffer:region offset:16 atIndex:0];
        [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    }
    if (c.gpuCommands) {
        id<MTLFunction> f = [library newFunctionWithName:@"encode"];
        id<MTLArgumentEncoder> ae = [f newArgumentEncoderWithBufferIndex:0];
        arguments = [device newBufferWithLength:ae.encodedLength options:MTLResourceStorageModeShared];
        [ae setArgumentBuffer:arguments offset:0];
        [ae setIndirectCommandBuffer:icb atIndex:0];
        [e setComputePipelineState:helper(@"encode")];
        [e setBuffer:arguments offset:0 atIndex:0];
        [e useResource:icb usage:MTLResourceUsageWrite];
        id<MTLBuffer> bound[6] = {colors, pairs, rows, one, index, out};
        for (int i = 0; i < 6; ++i) [e setBuffer:bound[i] offset:0 atIndex:i + 1];
        [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [e memoryBarrierWithScope:MTLBarrierScopeBuffers];
    }
    [e setComputePipelineState:pso];
    if (c.dynamic) [e setBuffer:colors offset:0 attributeStride:12 atIndex:1];
    else [e setBuffer:colors offset:0 atIndex:1];
    [e setBuffer:pairs offset:0 atIndex:2];
    [e setBuffer:rows offset:0 atIndex:4];
    [e setBuffer:one offset:0 atIndex:6];
    [e setBuffer:index offset:0 atIndex:8];
    [e setBuffer:out offset:0 atIndex:9];
    if (c.indirectRegion) [e setStageInRegionWithIndirectBuffer:region indirectBufferOffset:16];
    else [e setStageInRegion:MTLRegionMake3D(c.ox, c.oy, 0, W, H, 1)];
    if (icb) {
        id<MTLResource> used[6] = {colors, pairs, rows, one, index, out};
        [e useResources:used count:6 usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [e executeCommandsInBuffer:icb withRange:NSMakeRange(0, 1)];
    } else if (c.indirectThreads) {
        [(NSObject *)e dispatchThreadsWithIndirectBuffer:threads indirectBufferOffset:0];
    } else {
        [e dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
    }
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) fprintf(stderr, "%s: %s\n", name, cb.error.description.UTF8String);
    CHECK(cb.status == MTLCommandBufferStatusCompleted);

    const Out *o = out.contents;
    const BOOL indexed = c.pairStep >= MTLStepFunctionThreadPositionInGridXIndexed;
    const BOOL alongY = c.pairStep == MTLStepFunctionThreadPositionInGridY || c.pairStep == MTLStepFunctionThreadPositionInGridYIndexed;
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x, ++o) {
            const uint32_t at = (uint32_t)((x + c.ox) / c.rate);
            uint32_t pair = (uint32_t)(alongY ? y + c.oy : x + c.ox);
            if (indexed) pair = Elements - 1 - pair;
            BOOL ok = o->pair[0] == -5 * (int)pair && o->pair[1] == 7 * (int)pair && o->one == 777 &&
                      o->row == 0.5f * (y + c.oy) && o->origin[0] == c.ox && o->origin[1] == c.oy && !o->origin[2] &&
                      o->size[0] == W && o->size[1] == H && o->size[2] == 1;
            for (uint32_t k = 0; k < 4; ++k)
                ok &= fabsf(o->color[k < 3 ? 2 - k : 3] - (at * 4 + k) / 255.0f) < 1e-5f;
            if (!ok)
                fprintf(stderr, "%s at %u,%u: color %g %g %g %g pair %d %d row %g one %u origin %u %u size %u %u\n", name, x, y,
                        o->color[0], o->color[1], o->color[2], o->color[3], o->pair[0], o->pair[1], o->row, o->one,
                        o->origin[0], o->origin[1], o->size[0], o->size[1]);
            CHECK(ok);
        }
    }
    printf("  %s\n", name);
}

/* Threads beyond the end of a buffer read zero; a descriptor that does not fit the kernel is an error. */
static void limits(void) {
    Case c = {.pairStep = MTLStepFunctionThreadPositionInGridX, .rate = 1};
    id<MTLComputePipelineState> pso = [device newComputePipelineStateWithDescriptor:describe(c) options:0 reflection:nil error:nil];
    id<MTLBuffer> out = [device newBufferWithLength:W * H * sizeof(Out) options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [[device newCommandQueue] commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:pso];
    [e setBuffer:colors offset:0 atIndex:1];
    [e setBuffer:pairs offset:0 atIndex:2];
    [e setBuffer:shortRows offset:0 atIndex:4];
    [e setBuffer:one offset:0 atIndex:6];
    [e setBuffer:out offset:0 atIndex:9];
    [e dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted);
    const Out *o = out.contents;
    CHECK(o[W].row == 0.5f && o[2 * W].row == 0 && o[4 * W + 1].row == 0);

    NSError *error = nil;
    MTLComputePipelineDescriptor *d = describe(c);
    d.stageInputDescriptor.attributes[3].format = MTLAttributeFormatInvalid;
    CHECK(![device newComputePipelineStateWithDescriptor:d options:0 reflection:nil error:&error] && error);
    error = nil;
    CHECK(![device newComputePipelineStateWithFunction:d.computeFunction error:&error] && error);
}

/* The stage input is part of what identifies a pipeline in a binary archive. */
static void archive(void) {
    NSError *error = nil;
    id<MTLBinaryArchive> a = [device newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&error];
    CHECK(a);
    MTLComputePipelineDescriptor *d = describe((Case){.pairStep = MTLStepFunctionThreadPositionInGridX, .rate = 1});
    CHECK([a addComputePipelineFunctionsWithDescriptor:d error:&error]);
    d.binaryArchives = @[a];
    CHECK([device newComputePipelineStateWithDescriptor:d options:MTLPipelineOptionFailOnBinaryArchiveMiss reflection:nil error:&error]);
    MTLComputePipelineDescriptor *other = describe((Case){.pairStep = MTLStepFunctionThreadPositionInGridY, .rate = 1});
    other.binaryArchives = @[a];
    CHECK(![device newComputePipelineStateWithDescriptor:other options:MTLPipelineOptionFailOnBinaryArchiveMiss reflection:nil error:nil]);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        CHECK(argc > 1);
        NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
        NSError *error = nil;
        CHECK([bundle loadAndReturnError:&error]);
        device = [bundle.principalClass createDefaultDeviceWithError:&error];
        CHECK(device);
        library = [device newLibraryWithSource:shaders options:nil error:&error];
        if (!library) fprintf(stderr, "%s\n", error.description.UTF8String);
        CHECK(library);
        const MTLResourceOptions shared = MTLResourceStorageModeShared;
        colors = [device newBufferWithLength:Elements * 12 options:shared];
        pairs = [device newBufferWithLength:Elements * 4 options:shared];
        rows = [device newBufferWithLength:Elements * 4 options:shared];
        one = [device newBufferWithLength:4 options:shared];
        index16 = [device newBufferWithLength:Elements * 2 options:shared];
        index32 = [device newBufferWithLength:Elements * 4 options:shared];
        for (int i = 0; i < Elements; ++i) {
            for (int k = 0; k < 4; ++k) ((uint8_t *)colors.contents)[i * 12 + 4 + k] = (uint8_t)(i * 4 + k);
            ((int16_t *)pairs.contents)[i * 2] = (int16_t)(-5 * i);
            ((int16_t *)pairs.contents)[i * 2 + 1] = (int16_t)(7 * i);
            ((float *)rows.contents)[i] = 0.5f * i;
            ((uint16_t *)index16.contents)[i] = (uint16_t)(Elements - 1 - i);
            ((uint32_t *)index32.contents)[i] = (uint32_t)(Elements - 1 - i);
        }
        ((uint16_t *)one.contents)[1] = 777;
        shortRows = [device newBufferWithBytes:rows.contents length:8 options:shared];

        const MTLStepFunction X = MTLStepFunctionThreadPositionInGridX, Y = MTLStepFunctionThreadPositionInGridY,
                              XI = MTLStepFunctionThreadPositionInGridXIndexed, YI = MTLStepFunctionThreadPositionInGridYIndexed;
        run((Case){.pairStep = X, .rate = 1}, "direct");
        run((Case){.pairStep = Y, .rate = 3, .ox = 5, .oy = 2}, "region and step rate");
        run((Case){.pairStep = XI, .rate = 1, .ox = 2}, "16-bit indices");
        run((Case){.pairStep = YI, .rate = 2, .indexType = MTLIndexTypeUInt32, .oy = 3}, "32-bit indices");
        run((Case){.pairStep = X, .rate = 1, .dynamic = YES}, "dynamic stride");
        run((Case){.pairStep = X, .rate = 1, .ox = 3, .oy = 1, .indirectRegion = YES}, "region written by the GPU");
        run((Case){.pairStep = X, .rate = 1, .ox = 6, .indirectThreads = YES}, "indirect threads");
        run((Case){.pairStep = X, .rate = 1, .ox = 3, .oy = 1, .indirectThreads = YES, .indirectRegion = YES, .dynamic = YES}, "all indirect");
        run((Case){.pairStep = XI, .rate = 1, .ox = 4, .oy = 1, .commands = YES}, "indirect command buffer");
        run((Case){.pairStep = XI, .rate = 1, .ox = 3, .oy = 1, .gpuCommands = YES}, "commands encoded by the GPU");
        limits();
        archive();
        printf("kernel stage input: PASS\n");
    }
    return 0;
}
