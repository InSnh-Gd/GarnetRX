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
#import <Metal/MTL4RenderCommandEncoder.h>
#import <Metal/MTL4RenderPass.h>
#import <Metal/MTL4RenderPipeline.h>
#import <Metal/MTLTensor.h>
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
static MTL4LibraryFunctionDescriptor *function(id<MTL4Compiler> compiler, NSString *name, NSString *source) {
    NSError *error = nil;
    MTL4LibraryDescriptor *lib = [MTL4LibraryDescriptor new];
    lib.options = [MTLCompileOptions new];
    lib.options.languageVersion = MTLLanguageVersion4_0;
    lib.source = [@"#include <metal_tensor>\nusing namespace metal;\n" stringByAppendingString:source];
    MTL4LibraryFunctionDescriptor *fn = [MTL4LibraryFunctionDescriptor new];
    fn.library = [compiler newLibraryWithDescriptor:lib error:&error];
    check(fn.library != nil, error.localizedDescription ?: @"library");
    fn.name = name;
    return fn;
}

API_AVAILABLE(macos(26.0))
static id<MTLComputePipelineState> make_pipeline(id<MTL4Compiler> compiler, NSString *name, NSString *source) {
    NSError *error = nil;
    MTL4LibraryFunctionDescriptor *fn = function(compiler, name, source);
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

API_AVAILABLE(macos(26.0))
static id<MTLTensor> matrix(id<MTLDevice> device, MTLTensorDataType type, NSInteger columns, NSInteger rows, id<MTLBuffer> *backing) {
    const BOOL packed = type == MTLTensorDataTypeInt4;
    const NSInteger shape[] = {columns, rows}, strides[] = {1, packed ? 256 : columns + 3};
    MTLTensorDescriptor *desc = [MTLTensorDescriptor new];
    desc.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:shape];
    desc.strides = [[MTLTensorExtents alloc] initWithRank:2 values:strides];
    desc.usage = MTLTensorUsageCompute | MTLTensorUsageRender;
    desc.dataType = type;
    *backing = [device newBufferWithLength:(NSUInteger)(strides[1] * rows * 4) options:MTLResourceStorageModeShared];
    NSError *error = nil;
    id<MTLTensor> tensor = [*backing newTensorWithDescriptor:desc offset:0 error:&error];
    check(tensor != nil, error.localizedDescription ?: @"matrix");
    return tensor;
}

// Tensors in an argument buffer, slices, inline tensors, cooperative results and packed operands,
// next to each other in one kernel, against plain loops. Values are small integers: results are exact.
API_AVAILABLE(macos(26.0))
static void run_products(id<MTLDevice> device) {
    enum { M = 40, N = 45, K = 37, Threads = 64 };
    NSError *error = nil;
    id<MTL4Compiler> compiler = [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error];
    id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
    id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
    id<MTL4CommandBuffer> cmd = [device newCommandBuffer];
    MTL4ArgumentTableDescriptor *desc = [MTL4ArgumentTableDescriptor new];
    desc.maxBufferBindCount = 5;
    id<MTL4ArgumentTable> table = [device newArgumentTableWithDescriptor:desc error:&error];
    id<MTLComputePipelineState> pso = make_pipeline(compiler, @"products",
        @"#include <MetalPerformancePrimitives/MetalPerformancePrimitives.h>\n"
         "using namespace mpp::tensor_ops;\n"
         "typedef tensor<device half, dextents<int, 2>> H; typedef tensor<device float, dextents<int, 2>> F;\n"
         "struct Args { H a; device float *scale; F c; };\n"
         "kernel void products(constant Args &s [[buffer(0)]], H b [[buffer(1)]],"
         " tensor<device int4b_format, dextents<int, 2>> q [[buffer(2)]], F d [[buffer(3)]], device float *sum [[buffer(4)]],"
         " uint2 g [[threadgroup_position_in_grid]], uint i [[thread_index_in_threadgroup]]) {\n"
         "  constexpr matmul2d_descriptor k(32, 32, dynamic_length_v<int>, false, false, false, matmul2d_descriptor::mode::multiply);\n"
         "  matmul2d<k, execution_simdgroups<2>> op;\n"
         "  H left = s.a; F out = s.c; auto l = left.slice(0, int(g.y * 32));\n"
         "  threadgroup float scratch[32 * 32];\n"
         "  auto t = tensor<threadgroup float, extents<int, 32, 32>, tensor_inline>(scratch, extents<int, 32, 32>());\n"
         "  auto right = b.slice(int(g.x * 32), 0); op.run(l, right, t);\n"
         "  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
         "  for (uint e = i; e < 1024; e += 64) {\n"
         "    const int x = e % 32, y = e / 32;\n"
         "    out[int(g.x * 32) + x, int(g.y * 32) + y] = t[x, y] * s.scale[0] + left.get_extent(1);\n"
         "  }\n"
         "  auto r = q.slice(int(g.x * 32), 0);\n"
         "  auto ct = op.get_destination_cooperative_tensor<decltype(l), decltype(r), float>();\n"
         "  op.run(l, r, ct);\n"
         "  for (ushort e = 0; e < ct.get_capacity(); ++e) if (ct.is_valid_element(e)) {\n"
         "    auto at = ct.get_multidimensional_index(e); ct[e] = max(ct[e], 0.0f) + at[0] + 2 * at[1]; }\n"
         "  auto to = d.slice(int(g.x * 32), int(g.y * 32)); ct.store(to);\n"
         "  if (i == 0 && g.x == 0 && g.y == 0) { sum[0] = q.get_extent(0); sum[1] = q.get_stride(1); sum[2] = l.get_extent(1); }\n"
         "}\n");
    check(compiler && queue && allocator && cmd && table && pso, error.localizedDescription ?: @"product objects");

    id<MTLBuffer> ab, bb, qb, cb, db;
    id<MTLTensor> a = matrix(device, MTLTensorDataTypeFloat16, K, M, &ab), b = matrix(device, MTLTensorDataTypeFloat16, N, K, &bb);
    id<MTLTensor> q = matrix(device, MTLTensorDataTypeInt4, N + 1, K, &qb);
    id<MTLTensor> c = matrix(device, MTLTensorDataTypeFloat32, N, M, &cb), d = matrix(device, MTLTensorDataTypeFloat32, N, M, &db);
    __fp16 *av = ab.contents, *bv = bb.contents;
    uint8_t *qv = qb.contents;
    float *cv = cb.contents, *dv = db.contents;
    memset(qv, 0, qb.length);
    for (int y = 0; y < M; ++y) for (int x = 0; x < K; ++x) av[y * (K + 3) + x] = (x * 7 + y * 13 + x * y) % 9 - 4;
    for (int y = 0; y < K; ++y) for (int x = 0; x < N; ++x) {
        bv[y * (N + 3) + x] = (x * 5 + y * 3 + x * y) % 7 - 3;
        qv[y * 128 + x / 2] |= (uint8_t)((((x * 3 + y * 11) % 15 - 7) & 15) << (x % 2 * 4));
    }
    for (int i = 0; i < M * (N + 3); ++i) cv[i] = dv[i] = guardValue;
    id<MTLBuffer> scale = storage(device), args = storage(device), sum = storage(device);
    ((float *)scale.contents)[0] = 2;
    uint64_t *fields = args.contents;
    fields[0] = a.gpuResourceID._impl;
    fields[1] = scale.gpuAddress;
    fields[2] = c.gpuResourceID._impl;
    [table setAddress:args.gpuAddress atIndex:0];
    [table setResource:b.gpuResourceID atBufferIndex:1];
    [table setResource:q.gpuResourceID atBufferIndex:2];
    [table setResource:d.gpuResourceID atBufferIndex:3];
    [table setAddress:sum.gpuAddress atIndex:4];
    MTLResidencySetDescriptor *rd = [MTLResidencySetDescriptor new];
    id<MTLResidencySet> resident = [device newResidencySetWithDescriptor:rd error:&error];
    const id<MTLAllocation> all[] = {a, c, scale};
    [resident addAllocations:all count:3];
    [resident commit];
    [queue addResidencySet:resident];
    [cmd beginCommandBufferWithAllocator:allocator];
    id<MTL4ComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setArgumentTable:table];
    [enc dispatchThreadgroups:MTLSizeMake(2, 2, 1) threadsPerThreadgroup:MTLSizeMake(Threads, 1, 1)];
    [enc endEncoding];
    finish(queue, allocator, cmd, NO);
    for (int y = 0; y < M; ++y) for (int x = 0; x < N + 3; ++x) {
        float first_product = 0, packed = 0;
        for (int k = 0; k < K && x < N; ++k) {
            const float l = av[y * (K + 3) + k];
            first_product += l * bv[k * (N + 3) + x];
            packed += l * ((x * 3 + k * 11) % 15 - 7);
        }
        const BOOL inside = x < N;
        const float wantC = inside ? 2 * first_product + M : guardValue;
        const float wantD = inside ? fmaxf(packed, 0) + x % 32 + 2 * (y % 32) : guardValue;
        const float gotC = cv[y * (N + 3) + x], gotD = dv[y * (N + 3) + x];
        check(gotC == wantC, [NSString stringWithFormat:@"argument buffer product [%d,%d] %g, expected %g", x, y, gotC, wantC]);
        check(gotD == wantD, [NSString stringWithFormat:@"packed cooperative product [%d,%d] %g, expected %g", x, y, gotD, wantD]);
    }
    const float *sizes = sum.contents;
    check(sizes[0] == N + 1 && sizes[1] == 256 && sizes[2] == M, @"tensor queries");
    puts("PASS argument buffer tensors, slices, inline and cooperative tensors, packed operand, guards");
}

static NSString *const products_header =
    @"#include <metal_cooperative_tensor>\n#include <MetalPerformancePrimitives/MetalPerformancePrimitives.h>\n"
     "using namespace mpp::tensor_ops;\n"
     "typedef tensor<device half, dextents<int, 2>> H; typedef tensor<device float, dextents<int, 2>> F;\n"
     "typedef tensor<device bfloat, dextents<int, 2>> B; typedef tensor<device float, dextents<int, 4>> F4;\n";

API_AVAILABLE(macos(26.0))
typedef struct API_AVAILABLE(macos(26.0)) {
    id<MTL4Compiler> compiler;
    id<MTL4CommandQueue> queue;
    id<MTL4CommandAllocator> allocator;
    id<MTL4CommandBuffer> cmd;
    id<MTL4ArgumentTable> table;
} Objects;

API_AVAILABLE(macos(26.0))
static Objects objects(id<MTLDevice> device) {
    NSError *error = nil;
    MTL4ArgumentTableDescriptor *desc = [MTL4ArgumentTableDescriptor new];
    desc.maxBufferBindCount = 5;
    Objects o = {[device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error], [device newMTL4CommandQueue],
                 [device newCommandAllocator], [device newCommandBuffer], [device newArgumentTableWithDescriptor:desc error:&error]};
    check(o.compiler && o.queue && o.allocator && o.cmd && o.table, error.localizedDescription ?: @"Metal 4 objects");
    return o;
}

API_AVAILABLE(macos(26.0))
static void dispatch(Objects o, id<MTLComputePipelineState> pso, NSUInteger threads) {
    [o.cmd beginCommandBufferWithAllocator:o.allocator];
    id<MTL4ComputeCommandEncoder> enc = [o.cmd computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setArgumentTable:o.table];
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(threads, 1, 1)];
    [enc endEncoding];
    finish(o.queue, o.allocator, o.cmd, NO);
}

static int small_value(int x, int y, int seed) { return (x * 7 + y * 13 + x * y + seed) % 9 - 4; }

static uint16_t bfloat_bits(float v) {
    uint32_t w;
    memcpy(&w, &v, 4);
    return (uint16_t)(w >> 16);
}

// Two packed elements are one byte, also behind a slice.
API_AVAILABLE(macos(26.0))
static void run_packed(id<MTLDevice> device) {
    enum { N = 16 };
    Objects o = objects(device);
    id<MTLComputePipelineState> pso = make_pipeline(o.compiler, @"packed",
        @"kernel void packed(tensor<device int4b_format, dextents<int, 2>> q [[buffer(0)]], device uint *out [[buffer(1)]],"
         " uint i [[thread_position_in_grid]]) {"
         " const int x = int(i) * 2; auto s = q.slice(2, 1);"
         " out[i] = uchar(q[x, 1]); out[16 + i] = uchar(s[x, 0]); q[x, 0] = uchar(x * 5 + 3); }");
    id<MTLBuffer> qb, out = storage(device);
    id<MTLTensor> q = matrix(device, MTLTensorDataTypeInt4, 2 * N, 3, &qb);
    uint8_t *qv = qb.contents;
    for (int i = 0; i < 3 * 128; ++i) qv[i] = (uint8_t)(i * 11 + 1);
    [o.table setResource:q.gpuResourceID atBufferIndex:0];
    [o.table setAddress:out.gpuAddress atIndex:1];
    dispatch(o, pso, N);
    const uint32_t *got = out.contents;
    for (int i = 0; i < N; ++i) {
        const uint32_t sliced = i + 1 < N ? qv[128 + i + 1] : 0;
        check(got[i] == qv[128 + i] && got[16 + i] == sliced && qv[i] == (uint8_t)(i * 10 + 3),
              [NSString stringWithFormat:@"packed element %d", i]);
    }
    check(qv[N] == (uint8_t)(N * 11 + 1), @"packed padding");
    puts("PASS packed 4-bit element reads, writes and slices");
}

// Products without a matrix instruction, and operands that are cooperative tensors themselves.
API_AVAILABLE(macos(26.0))
static void run_operands(id<MTLDevice> device) {
    Objects o = objects(device);
    NSString *source = [products_header stringByAppendingString:
        @"template <int M, int N, int K, int G, typename T> void go(tensor<device T, dextents<int, 2>> a,"
         " tensor<device T, dextents<int, 2>> b, F c) {\n"
         "  constexpr matmul2d_descriptor d(M, N, K, false, false, false, matmul2d_descriptor::mode::multiply);\n"
         "  matmul2d<d, execution_simdgroups<G>> op;\n"
         "  auto l = op.template get_left_input_cooperative_tensor<T, T, float>();\n"
         "  auto r = op.template get_right_input_cooperative_tensor<T, T, float>(); l.load(a); r.load(b);\n"
         "  auto t = op.template get_destination_cooperative_tensor<decltype(l), decltype(r), float>();\n"
         "  op.run(l, r, t); t.store(c); }\n"
         "kernel void coop_f32(F a [[buffer(0)]], F b [[buffer(1)]], F c [[buffer(2)]]) { go<32, 32, 32, 1, float>(a, b, c); }\n"
         "kernel void coop_f32x4(F a [[buffer(0)]], F b [[buffer(1)]], F c [[buffer(2)]]) { go<64, 64, 32, 4, float>(a, b, c); }\n"
         "kernel void coop_h4(H a [[buffer(0)]], H b [[buffer(1)]], F c [[buffer(2)]]) { go<64, 64, 32, 4, half>(a, b, c); }\n"
         "kernel void plain_f32(F a [[buffer(0)]], F b [[buffer(1)]], F c [[buffer(2)]]) {\n"
         "  constexpr matmul2d_descriptor d(64, 64, dynamic_length_v<int>); matmul2d<d, execution_simdgroups<4>> op; op.run(a, b, c); }\n"
         "kernel void mixed(H a [[buffer(0)]], B b [[buffer(1)]], F c [[buffer(2)]]) {\n"
         "  constexpr matmul2d_descriptor d(32, 32, dynamic_length_v<int>); matmul2d<d, execution_simdgroups<2>> op; op.run(a, b, c); }\n"];
    const struct {
        const char *name;
        MTLTensorDataType left, right;
        int m, n, k, threads;
    } forms[] = {
        {"plain_f32", MTLTensorDataTypeFloat32, MTLTensorDataTypeFloat32, 61, 64, 37, 128},
        {"mixed", MTLTensorDataTypeFloat16, MTLTensorDataTypeBFloat16, 32, 30, 33, 64},
        {"coop_f32", MTLTensorDataTypeFloat32, MTLTensorDataTypeFloat32, 32, 32, 32, 32},
        {"coop_f32x4", MTLTensorDataTypeFloat32, MTLTensorDataTypeFloat32, 64, 60, 32, 128},
        {"coop_h4", MTLTensorDataTypeFloat16, MTLTensorDataTypeFloat16, 64, 64, 32, 128},
    };
    for (size_t f = 0; f < sizeof(forms) / sizeof(forms[0]); ++f) {
        const int m = forms[f].m, n = forms[f].n, k = forms[f].k;
        id<MTLComputePipelineState> pso = make_pipeline(o.compiler, @(forms[f].name), source);
        id<MTLBuffer> buffers[3];
        id<MTLTensor> a = matrix(device, forms[f].left, k, m, &buffers[0]), b = matrix(device, forms[f].right, n, k, &buffers[1]);
        id<MTLTensor> c = matrix(device, MTLTensorDataTypeFloat32, n, m, &buffers[2]);
        for (int side = 0; side < 2; ++side) {
            const int rows = side ? k : m, columns = side ? n : k;
            const MTLTensorDataType type = side ? forms[f].right : forms[f].left;
            for (int y = 0; y < rows; ++y) for (int x = 0; x < columns; ++x) {
                const int at = y * (columns + 3) + x;
                const float v = small_value(x, y, side);
                if (type == MTLTensorDataTypeFloat32) ((float *)buffers[side].contents)[at] = v;
                else if (type == MTLTensorDataTypeFloat16) ((__fp16 *)buffers[side].contents)[at] = v;
                else ((uint16_t *)buffers[side].contents)[at] = bfloat_bits(v);
            }
        }
        float *cv = buffers[2].contents;
        for (int i = 0; i < m * (n + 3); ++i) cv[i] = guardValue;
        [o.table setResource:a.gpuResourceID atBufferIndex:0];
        [o.table setResource:b.gpuResourceID atBufferIndex:1];
        [o.table setResource:c.gpuResourceID atBufferIndex:2];
        dispatch(o, pso, (NSUInteger)forms[f].threads);
        for (int y = 0; y < m; ++y) for (int x = 0; x < n + 3; ++x) {
            float want = x < n ? 0 : guardValue;
            for (int i = 0; i < k && x < n; ++i) want += small_value(i, y, 0) * small_value(x, i, 1);
            check(cv[y * (n + 3) + x] == want,
                  [NSString stringWithFormat:@"%s [%d,%d] %g, expected %g", forms[f].name, x, y, cv[y * (n + 3) + x], want]);
        }
        printf("PASS product %s\n", forms[f].name);
    }
}

API_AVAILABLE(macos(26.0))
static id<MTLTensor> volume(id<MTLDevice> device, const NSInteger shape[4], id<MTLBuffer> *backing) {
    const NSInteger strides[4] = {1, shape[0], shape[0] * shape[1], shape[0] * shape[1] * shape[2]};
    MTLTensorDescriptor *desc = [MTLTensorDescriptor new];
    desc.dimensions = [[MTLTensorExtents alloc] initWithRank:4 values:shape];
    desc.strides = [[MTLTensorExtents alloc] initWithRank:4 values:strides];
    desc.usage = MTLTensorUsageCompute;
    desc.dataType = MTLTensorDataTypeFloat32;
    *backing = [device newBufferWithLength:(NSUInteger)(strides[3] * shape[3] * 4) options:MTLResourceStorageModeShared];
    for (NSInteger i = 0; i < strides[3] * shape[3]; ++i) ((float *)(*backing).contents)[i] = (i * 5 + i / 7) % 9 - 4;
    NSError *error = nil;
    id<MTLTensor> tensor = [*backing newTensorWithDescriptor:desc offset:0 error:&error];
    check(tensor != nil, error.localizedDescription ?: @"volume");
    return tensor;
}

API_AVAILABLE(macos(26.0))
static void run_convolution(id<MTLDevice> device) {
    enum { O = 4, C = 3, W = 5, H = 6, KW = 3, KH = 2 };
    Objects o = objects(device);
    id<MTLComputePipelineState> pso = make_pipeline(o.compiler, @"conv", [products_header stringByAppendingString:
        @"kernel void conv(F4 a [[buffer(0)]], F4 w [[buffer(1)]], F4 c [[buffer(2)]], F4 e [[buffer(3)]]) {\n"
         "  constexpr convolution2d_descriptor d(int4(4, 5, 6, 1), int4(3, 5, 6, 1), int2(3, 2));\n"
         "  convolution2d<d, execution_simdgroups<1>> op; op.set_offsets(int2(-1, -1)); op.run(a, w, c);\n"
         "  auto t = op.get_destination_cooperative_tensor<F4, F4, float>(); op.run(a, w, t); t.store(e); }\n"]);
    id<MTLBuffer> buffers[4];
    const NSInteger shapes[4][4] = {{C, W, H, 1}, {O, C, KW, KH}, {O, W, H, 1}, {O, W, H, 1}};
    id<MTLTensor> tensors[4]; // the table does not own them
    for (NSUInteger i = 0; i < 4; ++i) {
        tensors[i] = volume(device, shapes[i], &buffers[i]);
        [o.table setResource:tensors[i].gpuResourceID atBufferIndex:i];
    }
    dispatch(o, pso, 32);
    const float *a = buffers[0].contents, *w = buffers[1].contents, *c = buffers[2].contents, *e = buffers[3].contents;
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) for (int k = 0; k < O; ++k) {
        float want = 0;
        for (int j = 0; j < KH; ++j) for (int i = 0; i < KW; ++i) {
            const int sx = x + i - 1, sy = y + j - 1;
            if (sx < 0 || sy < 0 || sx >= W || sy >= H) continue;
            for (int n = 0; n < C; ++n) want += a[(sy * W + sx) * C + n] * w[((j * KW + i) * C + n) * O + k];
        }
        const int at = (y * W + x) * O + k;
        check(c[at] == want && e[at] == want,
              [NSString stringWithFormat:@"convolution [%d,%d,%d] %g and %g, expected %g", k, x, y, c[at], e[at], want]);
    }
    puts("PASS convolution, direct and cooperative results");
}

// A vertex function reads its positions from a tensor; the fragment function reads one, writes another
// and multiplies on its own.
API_AVAILABLE(macos(26.0))
static void run_graphics(id<MTLDevice> device) {
    enum { W = 8, H = 4 };
    NSError *error = nil;
    Objects o = objects(device);
    NSString *source = [products_header stringByAppendingString:
        @"vertex float4 vs(uint i [[vertex_id]], F p [[buffer(0)]]) { return float4(p[0, int(i)], p[1, int(i)], 0, 1); }\n"
         "fragment float4 fs(float4 p [[position]], H a [[buffer(1)]], H b [[buffer(2)]], F w [[buffer(3)]]) {\n"
         "  constexpr matmul2d_descriptor d(4, 1, 16); matmul2d<d, execution_thread> op; half s[4];\n"
         "  auto t = tensor<thread half, extents<int, 1, 4>, tensor_inline>(s, extents<int, 1, 4>()); op.run(a, b, t);\n"
         "  const int2 c = int2(p.xy); w[c.x, c.y] = a[c.x, c.y] + 1;\n"
         "  return float4(a[c.x, c.y], a.get_extent(0), s[1], s[3]); }\n"];
    MTL4RenderPipelineDescriptor *pd = [MTL4RenderPipelineDescriptor new];
    pd.vertexFunctionDescriptor = function(o.compiler, @"vs", source);
    pd.fragmentFunctionDescriptor = function(o.compiler, @"fs", source);
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    id<MTLRenderPipelineState> pso = [o.compiler newRenderPipelineStateWithDescriptor:pd compilerTaskOptions:nil error:&error];
    check(pso != nil, error.localizedDescription ?: @"render pipeline");
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                  width:W height:H mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [device newTextureWithDescriptor:td];
    id<MTLBuffer> pb, ab, bb, wb;
    id<MTLTensor> p = matrix(device, MTLTensorDataTypeFloat32, 2, 3, &pb), a = matrix(device, MTLTensorDataTypeFloat16, 16, 8, &ab);
    id<MTLTensor> b = matrix(device, MTLTensorDataTypeFloat16, 1, 16, &bb), w = matrix(device, MTLTensorDataTypeFloat32, W, H, &wb);
    const float corners[3][2] = {{-1, -1}, {3, -1}, {-1, 3}};
    for (int i = 0; i < 3; ++i) for (int c = 0; c < 2; ++c) ((float *)pb.contents)[i * 5 + c] = corners[i][c];
    for (int y = 0; y < 8; ++y) for (int x = 0; x < 16; ++x) ((__fp16 *)ab.contents)[y * 19 + x] = small_value(x, y, 0);
    for (int y = 0; y < 16; ++y) ((__fp16 *)bb.contents)[y * 4] = small_value(0, y, 1);
    for (int i = 0; i < H * (W + 3); ++i) ((float *)wb.contents)[i] = guardValue;
    [o.table setResource:p.gpuResourceID atBufferIndex:0];
    [o.table setResource:a.gpuResourceID atBufferIndex:1];
    [o.table setResource:b.gpuResourceID atBufferIndex:2];
    [o.table setResource:w.gpuResourceID atBufferIndex:3];
    MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    [o.cmd beginCommandBufferWithAllocator:o.allocator];
    id<MTL4RenderCommandEncoder> enc = [o.cmd renderCommandEncoderWithDescriptor:pass];
    [enc setRenderPipelineState:pso];
    [enc setArgumentTable:o.table atStages:MTLRenderStageVertex | MTLRenderStageFragment];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    finish(o.queue, o.allocator, o.cmd, NO);
    float pixels[H][W][4], product[4] = {0};
    [target getBytes:pixels bytesPerRow:sizeof(pixels[0]) fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
    for (int r = 0; r < 4; ++r) for (int k = 0; k < 16; ++k) product[r] += small_value(k, r, 0) * small_value(0, k, 1);
    for (int y = 0; y < H; ++y) for (int x = 0; x < W + 3; ++x) {
        const float written = ((float *)wb.contents)[y * (W + 3) + x], v = small_value(x, y, 0);
        check(written == (x < W ? v + 1 : guardValue), [NSString stringWithFormat:@"fragment write [%d,%d] %g", x, y, written]);
        if (x >= W) continue;
        const float *got = pixels[y][x];
        check(got[0] == v && got[1] == 16 && got[2] == product[1] && got[3] == product[3],
              [NSString stringWithFormat:@"pixel [%d,%d] %g %g %g %g", x, y, got[0], got[1], got[2], got[3]]);
    }
    puts("PASS tensors in vertex and fragment functions");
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
            run_products(dev);
            run_packed(dev);
            run_operands(dev);
            run_convolution(dev);
            run_graphics(dev);
            return 0;
        }
        return 77;
    }
}
