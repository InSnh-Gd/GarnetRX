// SPDX-License-Identifier: MIT
// Run with the executable of an isolated native GarnetMetal bundle.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <Metal/MTL4ArgumentTable.h>
#import <Metal/MTL4CommandAllocator.h>
#import <Metal/MTL4CommandBuffer.h>
#import <Metal/MTL4CommandQueue.h>
#import <Metal/MTL4CommitFeedback.h>
#import <Metal/MTL4Compiler.h>
#import <Metal/MTL4ComputeCommandEncoder.h>
#import <Metal/MTL4ComputePipeline.h>
#import <Metal/MTL4LibraryDescriptor.h>
#import <Metal/MTL4LibraryFunctionDescriptor.h>
#import <Metal/MTLTensor.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>

@interface NSObject (GarnetTensorTest)
+ (id<MTLDevice>)createDefaultDeviceWithError:(NSError **)error;
@end

static void check(BOOL ok, NSString *what) {
    if (!ok) {
        fprintf(stderr, "FAIL %s\n", what.UTF8String);
        exit(1);
    }
}

enum { offset = 256, first = offset / sizeof(float), count = 256 };
static const float guardValue = -71.0f;

static id<MTLBuffer> storage(id<MTLDevice> device) {
    id<MTLBuffer> buffer = [device newBufferWithLength:count * sizeof(float) options:MTLResourceStorageModeShared];
    check(buffer.contents != NULL, @"shared allocation");
    for (unsigned i = 0; i < count; ++i) ((float *)buffer.contents)[i] = guardValue;
    return buffer;
}

API_AVAILABLE(macos(26.0))
static id<MTLTensor> view(id<MTLBuffer> buffer, NSUInteger rank, MTLTensorDataType type) {
    const NSInteger shape[] = {4, 3, 2}, strides[] = {1, 8, 32};
    MTLTensorDescriptor *desc = [MTLTensorDescriptor new];
    desc.dimensions = [[MTLTensorExtents alloc] initWithRank:rank values:shape];
    desc.strides = [[MTLTensorExtents alloc] initWithRank:rank values:strides];
    desc.usage = MTLTensorUsageCompute;
    desc.dataType = type;
    NSError *error = nil;
    id<MTLTensor> tensor = [buffer newTensorWithDescriptor:desc offset:offset error:&error];
    check(tensor != nil, error.localizedDescription ?: @"tensor view");
    return tensor;
}

API_AVAILABLE(macos(26.0))
static id<MTLComputePipelineState> make_pipeline(id<MTL4Compiler> compiler, NSString *name, NSString *source) {
    NSError *error = nil;
    MTL4LibraryDescriptor *lib = [MTL4LibraryDescriptor new];
    lib.options = [MTLCompileOptions new];
    lib.options.languageVersion = MTLLanguageVersion4_0;
    lib.source = [@"#include <metal_tensor>\nusing namespace metal;\n" stringByAppendingString:source];
    MTL4LibraryFunctionDescriptor *fn = [MTL4LibraryFunctionDescriptor new];
    fn.library = [compiler newLibraryWithDescriptor:lib error:&error];
    check(fn.library != nil, error.localizedDescription ?: @"library");
    fn.name = name;
    MTL4ComputePipelineDescriptor *pd = [MTL4ComputePipelineDescriptor new];
    pd.computeFunctionDescriptor = fn;
    id<MTLComputePipelineState> pso = [compiler newComputePipelineStateWithDescriptor:pd
                                                                compilerTaskOptions:nil error:&error];
    check(pso != nil, error.localizedDescription ?: @"pipeline");
    return pso;
}

API_AVAILABLE(macos(26.0))
static void finish(id<MTL4CommandQueue> queue, id<MTL4CommandAllocator> allocator,
                   id<MTL4CommandBuffer> cmd, BOOL reject) {
    [cmd endCommandBuffer];
    MTL4CommitOptions *opts = [MTL4CommitOptions new];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block NSError *error = nil;
    [opts addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
        error = feedback.error;
        dispatch_semaphore_signal(done);
    }];
    id<MTL4CommandBuffer> cmds[] = {cmd};
    [queue commit:cmds count:1 options:opts];
    check(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)), @"feedback timeout");
    check(reject ? error.code == 5 : error == nil, error.localizedDescription ?: @"missing validation error");
    [allocator reset];
}

API_AVAILABLE(macos(26.0))
static void run(id<MTLDevice> device) {
    NSError *error = nil;
    id<MTL4Compiler> compiler = [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error];
    id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
    id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
    id<MTL4CommandBuffer> cmd = [device newCommandBuffer];
    MTL4ArgumentTableDescriptor *desc = [MTL4ArgumentTableDescriptor new];
    desc.maxBufferBindCount = 5;
    id<MTL4ArgumentTable> table = [device newArgumentTableWithDescriptor:desc error:&error];
    check(compiler && queue && allocator && cmd && table, error.localizedDescription ?: @"Metal 4 objects");

    id<MTLComputePipelineState> read = make_pipeline(compiler, @"read_3d",
        @"kernel void read_3d(tensor<device float, dextents<int, 3>> s [[buffer(0)]],"
         " device float *out [[buffer(1)]], uint3 p [[thread_position_in_grid]]) {"
         " out[(p.z*3+p.y)*4+p.x] = s[int(p.x),int(p.y),int(p.z)]; }");
    id<MTLComputePipelineState> raw = make_pipeline(compiler, @"raw_data",
        @"kernel void raw_data(device const float *s [[buffer(0)]], device float *out [[buffer(1)]],"
         " uint i [[thread_position_in_grid]]) { out[i] = s[i] + 5.0f; }");
    id<MTLComputePipelineState> copy = make_pipeline(compiler, @"copy_2d",
        @"kernel void copy_2d(tensor<device float, dextents<int, 2>> s [[buffer(3)]],"
         " tensor<device float, dextents<int, 2>> d [[buffer(1)]], uint2 p [[thread_position_in_grid]]) {"
         " d[int(p.x),int(p.y)] = s[int(p.x),int(p.y)] + 1.25f; }");

    id<MTLComputePipelineState> write = make_pipeline(compiler, @"write_2d",
        @"kernel void write_2d(device const float *src [[buffer(1)]],"
         " tensor<device float, dextents<int, 2>> dst [[buffer(4)]], uint2 p [[thread_position_in_grid]]) {"
         " dst[int(p.x),int(p.y)] = src[p.y*4+p.x] * 2.0f; }");
    id<MTLComputePipelineState> bounds = make_pipeline(compiler, @"read_edges",
        @"kernel void read_edges(tensor<device float, dextents<int, 2>> s [[buffer(3)]],"
         " device float *dst [[buffer(1)]], uint2 p [[thread_position_in_grid]]) {"
         " dst[p.y*6+p.x] = s[int(p.x)-1,int(p.y)-1]; }");

    id<MTLBuffer> out = storage(device);
    __weak id<MTLBuffer> firstBacking = nil;
    [cmd beginCommandBufferWithAllocator:allocator];
    id<MTL4ComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setArgumentTable:table];
    for (unsigned batch = 0; batch < 2; ++batch) {
        @autoreleasepool {
            id<MTLBuffer> input = storage(device);
            if (!batch) firstBacking = input;
            float *data = input.contents;
            for (unsigned i = 0; i < 24; ++i)
                data[first + (i / 12) * 32 + (i / 4 % 3) * 8 + i % 4] = 100 * batch + i;
            id<MTLTensor> t = view(input, 3, MTLTensorDataTypeFloat32);
            [table setResource:t.gpuResourceID atBufferIndex:0];
            [table setAddress:out.gpuAddress + offset + batch * 128 atIndex:1];
            [enc setComputePipelineState:read];
            [enc dispatchThreads:MTLSizeMake(4, 3, 2) threadsPerThreadgroup:MTLSizeMake(4, 3, 2)];
            [enc setComputePipelineState:raw];
            [table setAddress:out.gpuAddress + offset + batch * 128 + 96 atIndex:1];
            [enc dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
            [table setAddress:0 atIndex:0];
        }
    }
    [enc endEncoding];
    check(firstBacking != nil, @"backing released before commit");
    finish(queue, allocator, cmd, NO);
    for (unsigned i = 0; i < count; ++i) {
        float expected = guardValue;
        if (i >= first && i < first + 64) {
            const unsigned j = i - first, x = j % 32;
            if (x < 28) expected = 100 * (j / 32) + (x < 24 ? x : x - 24 + 5);
        }
        check(((float *)out.contents)[i] == expected, [NSString stringWithFormat:@"rebind word %u", i]);
    }
    puts("PASS tensor and raw slots, rebinding, pre-commit lifetime, guards");

    id<MTLBuffer> dst = storage(device);
    id<MTLTensor> srcView = view(out, 2, MTLTensorDataTypeFloat32);
    id<MTLTensor> dstView = view(dst, 2, MTLTensorDataTypeFloat32);
    [table setResource:srcView.gpuResourceID atBufferIndex:3];
    [table setResource:dstView.gpuResourceID atBufferIndex:1];
    [cmd beginCommandBufferWithAllocator:allocator];
    enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:copy];
    [enc setArgumentTable:table];
    [enc dispatchThreads:MTLSizeMake(4, 3, 1) threadsPerThreadgroup:MTLSizeMake(4, 3, 1)];
    [enc endEncoding];
    finish(queue, allocator, cmd, NO);
    for (unsigned i = 0; i < count; ++i) {
        const BOOL used = i >= first && i < first + 24 && (i - first) % 8 < 4;
        const float expected = used ? ((float *)out.contents)[i] + 1.25f : guardValue;
        check(((float *)dst.contents)[i] == expected, [NSString stringWithFormat:@"copy word %u", i]);
    }
    puts("PASS nonsequential tensor slots, strided write and padding");

    id<MTLBuffer> edges = storage(device);
    [table setAddress:edges.gpuAddress + offset atIndex:1];
    [cmd beginCommandBufferWithAllocator:allocator];
    enc = [cmd computeCommandEncoder];
    [enc setArgumentTable:table];
    [enc setComputePipelineState:bounds];
    [enc dispatchThreads:MTLSizeMake(6, 5, 1) threadsPerThreadgroup:MTLSizeMake(6, 5, 1)];
    [enc endEncoding];
    finish(queue, allocator, cmd, NO);
    for (unsigned i = 0; i < count; ++i) {
        float expected = guardValue;
        if (i >= first && i < first + 30) {
            const unsigned x = (i - first) % 6, y = (i - first) / 6;
            expected = (x >= 1 && x <= 4 && y >= 1 && y <= 3)
                         ? ((float *)out.contents)[first + (y - 1) * 8 + x - 1] : 0;
        }
        check(((float *)edges.contents)[i] == expected, [NSString stringWithFormat:@"edge word %u", i]);
    }
    puts("PASS negative and high tensor coordinates return zero, guards intact");

    [table setAddress:0 atIndex:3];
    [table setAddress:out.gpuAddress + offset atIndex:1];
    [table setResource:dstView.gpuResourceID atBufferIndex:4];
    [cmd beginCommandBufferWithAllocator:allocator];
    enc = [cmd computeCommandEncoder];
    [enc setArgumentTable:table];
    [enc setComputePipelineState:write];
    [enc dispatchThreads:MTLSizeMake(5, 4, 1) threadsPerThreadgroup:MTLSizeMake(5, 4, 1)];
    [enc endEncoding];
    finish(queue, allocator, cmd, NO);
    for (unsigned i = 0; i < count; ++i) {
        const BOOL used = i >= first && i < first + 24 && (i - first) % 8 < 4;
        const unsigned j = i - first;
        const float expected = used ? 2 * ((float *)out.contents)[first + j / 8 * 4 + j % 8] : guardValue;
        check(((float *)dst.contents)[i] == expected, [NSString stringWithFormat:@"write word %u", i]);
    }
    puts("PASS slot 4 strided write, out-of-range stores dropped, guards intact");
    [table setAddress:0 atIndex:4];
    for (unsigned i = 0; i < 4; ++i) {
        if (i < 2) {
            id<MTLTensor> invalid = view(dst, i ? 3 : 2, i ? MTLTensorDataTypeInt32 : MTLTensorDataTypeFloat32);
            [table setResource:invalid.gpuResourceID atBufferIndex:0];
        } else {
            [table setAddress:i == 2 ? dst.gpuAddress + offset : 0 atIndex:0];
        }
        [cmd beginCommandBufferWithAllocator:allocator];
        enc = [cmd computeCommandEncoder];
        [enc setComputePipelineState:read];
        [enc setArgumentTable:table];
        [enc dispatchThreads:MTLSizeMake(4, 3, 2) threadsPerThreadgroup:MTLSizeMake(4, 3, 2)];
        [enc endEncoding];
        finish(queue, allocator, cmd, YES);
        printf("PASS rejected %s\n", (const char *[]){"rank", "type", "raw address", "missing slot"}[i]);
    }
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2) return 2;
        if (@available(macOS 26.0, *)) {
            char *path = realpath(argv[1], NULL);
            if (!path) {
                perror(argv[1]);
                return 1;
            }
            void *bundle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
            free(path);
            if (!bundle) {
                fprintf(stderr, "%s\n", dlerror());
                return 1;
            }
            NSError *error = nil;
            id<MTLDevice> dev = [NSClassFromString(@"GarnetDevice") createDefaultDeviceWithError:&error];
            check(dev != nil, error.localizedDescription ?: @"native device");
            run(dev);
            return 0;
        }
        return 77;
    }
}
