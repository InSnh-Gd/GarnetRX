// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// test-followup-sampling.m - user-space sampling probes that decide whether dispatch splitting,
// inline command-buffer finish, PTE fragments, PM4 copies and cpuCacheMode-aware Shared placement
// are worth doing. Each subcommand prints key=value lines and never loads a kext.
//
//   dispatch  dispatches with Y/Z threadgroup counts around 65535, by direct call, indirect buffer
//             (CPU- and GPU-written), indirect command buffer and fixed threadgroup size
//             (exits 1 on lost groups)
//   indirect  GPU time and encoding cost of small in-range indirect dispatches
//   finish    commit / wait latency and CPU cost of empty and tiny command buffers
//   cpubar    CPU read/write and GPU read bandwidth of Shared buffers by cpuCacheMode and size
//   tlb       GPU random reads over a 2 MiB-multiple buffer versus one 64 KiB longer
//   blit      Private -> Private copy bandwidth at 256 KiB .. 256 MiB
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

static uint64_t now_ns(void) {
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (mach_absolute_time() * tb.numer) / tb.denom;
}

static double proc_cpu_us(void) {
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) return 0.0;
    return (double)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1e6 +
           (double)(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec);
}

static int cmp_u64(const void *a, const void *b) {
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void print_percentiles(const char *key, uint64_t *v, size_t n) {
    qsort(v, n, sizeof(*v), cmp_u64);
    printf("%s p50_us=%.2f p95_us=%.2f p99_us=%.2f\n", key, (double)v[n / 2] / 1e3,
           (double)v[(n * 95) / 100] / 1e3, (double)v[(n * 99) / 100] / 1e3);
}

/* GARNET_METAL_BUNDLE names a candidate GarnetMetal binary so A/B runs need no installation. */
static id<MTLDevice> open_device(void) {
    const char *path = getenv("GARNET_METAL_BUNDLE");
    if (path && path[0]) {
        void *handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!handle) {
            fprintf(stderr, "dlopen %s: %s\n", path, dlerror());
            return nil;
        }
        /* As the Metal framework does: principal class + accelerator port. Never fall back to the
         * installed driver, or an A/B run would compare it with itself. */
        Class cls = NSClassFromString(@"GarnetDevice");
        Dl_info where;
        if (!cls || !dladdr((__bridge const void *)cls, &where) || strcmp(where.dli_fname, path)) {
            fprintf(stderr, "GarnetDevice does not come from %s\n", path);
            return nil;
        }
        const io_service_t port =
            IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("GarnetAccelerator"));
        id raw = ((id (*)(Class, SEL))objc_msgSend)(cls, sel_registerName("alloc"));
        return port ? ((id<MTLDevice> (*)(id, SEL, uint32_t))objc_msgSend)(
                          raw, sel_registerName("initWithAcceleratorPort:"), port)
                    : nil;
    }
    return MTLCreateSystemDefaultDevice();
}

static id<MTLFunction> make_function(id<MTLDevice> dev, NSString *msl, NSString *name) {
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    return lib ? [lib newFunctionWithName:name] : nil;
}

static id<MTLComputePipelineState> make_pso(id<MTLDevice> dev, NSString *msl, NSString *name) {
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    id<MTLFunction> fn = lib ? [lib newFunctionWithName:name] : nil;
    id<MTLComputePipelineState> pso = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
    if (!pso) {
        fprintf(stderr, "pipeline %s failed: %s\n", name.UTF8String,
                err ? err.localizedDescription.UTF8String : "no function");
    }
    return pso;
}

static BOOL finish_cb(id<MTLCommandBuffer> cb, const char *what) {
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status == MTLCommandBufferStatusCompleted) return YES;
    fprintf(stderr, "%s: command buffer failed: %s\n", what,
            cb.error ? cb.error.localizedDescription.UTF8String : "unknown");
    return NO;
}

// ---- dispatch ---------------------------------------------------------------------------------

typedef struct { uint32_t x, y, z, count; } grid_info_t;

/* Every threadgroup (or thread) bumps its own counter, so lost and repeated ones both show. A
 * position outside the grid bumps the extra counter past the end instead of writing wild. */
static NSString *const kMarkSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct Grid { uint x, y, z, count; };\n"
     "static inline uint slot(uint3 p, constant Grid &g) {\n"
     "    if (p.x >= g.x || p.y >= g.y || p.z >= g.z) return g.count;\n"
     "    return (p.z * g.y + p.y) * g.x + p.x;\n"
     "}\n"
     "kernel void mark_groups(device atomic_uint *hits [[buffer(0)]], constant Grid &g [[buffer(1)]],\n"
     "                        device uint *dims [[buffer(2)]],\n"
     "                        uint3 tg [[threadgroup_position_in_grid]],\n"
     "                        uint3 n [[threadgroups_per_grid]],\n"
     "                        uint lid [[thread_index_in_threadgroup]]) {\n"
     "    if (lid != 0) return;\n"
     "    atomic_fetch_add_explicit(&hits[slot(tg, g)], 1u, memory_order_relaxed);\n"
     "    if (all(tg == uint3(0))) { dims[0] = n.x; dims[1] = n.y; dims[2] = n.z; }\n"
     "}\n"
     "kernel void mark_threads(device atomic_uint *hits [[buffer(0)]], constant Grid &g [[buffer(1)]],\n"
     "                         device uint *dims [[buffer(2)]],\n"
     "                         uint3 p [[thread_position_in_grid]], uint3 n [[threads_per_grid]]) {\n"
     "    atomic_fetch_add_explicit(&hits[slot(p, g)], 1u, memory_order_relaxed);\n"
     "    if (all(p == uint3(0))) { dims[0] = n.x; dims[1] = n.y; dims[2] = n.z; }\n"
     "}\n"
     /* Reads threads_per_threadgroup too, so the ragged grid keeps Metal's partial threadgroups. */
     "kernel void mark_threads_tg(device atomic_uint *hits [[buffer(0)]], constant Grid &g [[buffer(1)]],\n"
     "                            device uint *dims [[buffer(2)]],\n"
     "                            uint3 tg [[threadgroup_position_in_grid]],\n"
     "                            uint3 l [[thread_position_in_threadgroup]],\n"
     "                            uint3 full [[dispatch_threads_per_threadgroup]],\n"
     "                            uint3 n [[threads_per_grid]]) {\n"
     "    const uint3 p = tg * full + l;\n"
     "    atomic_fetch_add_explicit(&hits[slot(p, g)], 1u, memory_order_relaxed);\n"
     "    if (all(p == uint3(0))) { dims[0] = n.x; dims[1] = n.y; dims[2] = n.z; }\n"
     "}\n";

static NSString *const kFixedSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct Grid { uint x, y, z, count; };\n"
     "[[required_threads_per_threadgroup(4, 2, 1)]]\n"
     "kernel void mark_fixed(device atomic_uint *hits [[buffer(0)]], constant Grid &g [[buffer(1)]],\n"
     "                       device uint *dims [[buffer(2)]], uint3 tg [[threadgroup_position_in_grid]],\n"
     "                       uint3 n [[threadgroups_per_grid]], uint t [[thread_index_in_threadgroup]]) {\n"
     "    if (t != 0) return;\n"
     "    const uint i = (tg.z * g.y + tg.y) * g.x + tg.x;\n"
     "    atomic_fetch_add_explicit(&hits[all(tg < uint3(g.x, g.y, g.z)) ? i : g.count], 1u, memory_order_relaxed);\n"
     "    if (all(tg == uint3(0))) { dims[0] = n.x; dims[1] = n.y; dims[2] = n.z; }\n"
     "}\n";

static NSString *const kEncodeICBSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct Args { command_buffer icb [[id(0)]]; compute_pipeline_state pso [[id(1)]]; };\n"
     "kernel void encode_icb(constant Args &a [[buffer(0)]], device uint *hits [[buffer(1)]],\n"
     "                       device const uint *grid [[buffer(2)]], device uint *dims [[buffer(3)]],\n"
     "                       constant uint4 &local [[buffer(4)]], uint t [[thread_position_in_grid]]) {\n"
     "    if (t != 0u) return;\n"
     "    compute_command c(a.icb, 0);\n"
     "    c.reset();\n"
     "    c.set_compute_pipeline_state(a.pso);\n"
     "    c.set_kernel_buffer(hits, 0);\n"
     "    c.set_kernel_buffer(grid, 1);\n"
     "    c.set_kernel_buffer(dims, 2);\n"
     "    c.concurrent_dispatch_threadgroups(uint3(grid[0], grid[1], grid[2]), local.xyz);\n"
     "}\n";

typedef enum {
    kRouteGroups,       /* dispatchThreadgroups */
    kRouteThreads,      /* dispatchThreads */
    kRouteIndirect,     /* indirect arguments in a Shared buffer */
    kRouteIndirectGPU,  /* indirect arguments blitted into a Private buffer in the same encoder chain */
    kRouteICB,          /* CPU-encoded indirect command buffer */
    kRouteICBRange,     /* the same, executed with an indirect range */
    kRouteICBThreads,   /* dispatchThreads command executed with an indirect range */
    kRouteICBGPU,       /* GPU-encoded indirect command buffer, indirect range */
} route_t;

/* `indirect` reuses one encoder: an in-range dispatch follows the case, so state that a skipped or
 * folded dispatch leaves behind shows up as wrong marks in `tail`. */
static int run_dispatch_case(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLComputePipelineState> pso,
                             const char *name, route_t route, MTLSize grid, MTLSize local) {
    const grid_info_t g = { (uint32_t)grid.width, (uint32_t)grid.height, (uint32_t)grid.depth,
                            (uint32_t)(grid.width * grid.height * grid.depth) };
    id<MTLBuffer> hits = [dev newBufferWithLength:((NSUInteger)g.count + 1u) * 4u
                                          options:MTLResourceStorageModeShared];
    id<MTLBuffer> dims = [dev newBufferWithLength:16u options:MTLResourceStorageModeShared];
    if (!hits || !dims) return 1;
    memset(hits.contents, 0, hits.length);
    memset(dims.contents, 0, dims.length);
    const BOOL indirect = route == kRouteIndirect || route == kRouteIndirectGPU;
    const uint32_t kTail = 5u;
    const uint32_t args[6] = { g.x, g.y, g.z, 1u, kTail, 1u };
    const grid_info_t tailGrid = { 1u, kTail, 1u, kTail };
    const BOOL viaICB = route == kRouteICB || route == kRouteICBRange || route == kRouteICBThreads || route == kRouteICBGPU;
    id<MTLBuffer> argBuf = nil, tail = nil, gridBuf = nil;
    id<MTLIndirectCommandBuffer> icb = nil;

    id<MTLCommandBuffer> cb = [q commandBuffer];
    if (indirect) {
        argBuf = [dev newBufferWithBytes:args length:sizeof(args) options:MTLResourceStorageModeShared];
        tail = [dev newBufferWithLength:(kTail + 1u) * 4u options:MTLResourceStorageModeShared];
        if (!argBuf || !tail) return 1;
        memset(tail.contents, 0, tail.length);
        if (route == kRouteIndirectGPU) {
            id<MTLBuffer> priv = [dev newBufferWithLength:sizeof(args) options:MTLResourceStorageModePrivate];
            if (!priv) return 1;
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromBuffer:argBuf sourceOffset:0 toBuffer:priv destinationOffset:0 size:sizeof(args)];
            [blit endEncoding];
            argBuf = priv;
        }
    } else if (viaICB) {
        MTLIndirectCommandBufferDescriptor *desc = [MTLIndirectCommandBufferDescriptor new];
        desc.commandTypes = route == kRouteICBThreads ? MTLIndirectCommandTypeConcurrentDispatchThreads
                                                      : MTLIndirectCommandTypeConcurrentDispatch;
        desc.inheritBuffers = NO;
        desc.inheritPipelineState = NO;
        desc.maxKernelBufferBindCount = 3;
        icb = [dev newIndirectCommandBufferWithDescriptor:desc maxCommandCount:1
                   options:route == kRouteICBGPU ? MTLResourceStorageModePrivate : MTLResourceStorageModeShared];
        gridBuf = [dev newBufferWithBytes:&g length:sizeof(g) options:MTLResourceStorageModeShared];
        if (!icb || !gridBuf) return 1;
        const MTLIndirectCommandBufferExecutionRange range = { 0u, 1u };
        argBuf = [dev newBufferWithBytes:&range length:sizeof(range) options:MTLResourceStorageModeShared];
        if (!argBuf) return 1;
        if (route != kRouteICBGPU) {
            id<MTLIndirectComputeCommand> cmd = [icb indirectComputeCommandAtIndex:0];
            [cmd setComputePipelineState:pso];
            [cmd setKernelBuffer:hits offset:0 atIndex:0];
            [cmd setKernelBuffer:gridBuf offset:0 atIndex:1];
            [cmd setKernelBuffer:dims offset:0 atIndex:2];
            if (route == kRouteICBThreads) [cmd concurrentDispatchThreads:grid threadsPerThreadgroup:local];
            else [cmd concurrentDispatchThreadgroups:grid threadsPerThreadgroup:local];
        }
    }
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    if (route == kRouteICBGPU) {
        id<MTLFunction> fn = make_function(dev, kEncodeICBSource, @"encode_icb");
        id<MTLComputePipelineState> encode = make_pso(dev, kEncodeICBSource, @"encode_icb");
        id<MTLArgumentEncoder> ae = [fn newArgumentEncoderWithBufferIndex:0];
        id<MTLBuffer> ab = ae ? [dev newBufferWithLength:ae.encodedLength options:MTLResourceStorageModeShared] : nil;
        if (!encode || !ab) { [enc endEncoding]; return 1; }
        [ae setArgumentBuffer:ab offset:0];
        [ae setIndirectCommandBuffer:icb atIndex:0];
        [ae setComputePipelineState:pso atIndex:1];
        const uint32_t l[4] = { (uint32_t)local.width, (uint32_t)local.height, (uint32_t)local.depth, 0u };
        [enc useResource:icb usage:MTLResourceUsageWrite];
        [enc setComputePipelineState:encode];
        [enc setBuffer:ab offset:0 atIndex:0];
        [enc setBuffer:hits offset:0 atIndex:1];
        [enc setBuffer:gridBuf offset:0 atIndex:2];
        [enc setBuffer:dims offset:0 atIndex:3];
        [enc setBytes:l length:sizeof(l) atIndex:4];
        [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [enc memoryBarrierWithScope:MTLBarrierScopeBuffers];
    }
    [enc setComputePipelineState:pso];
    [enc setBuffer:hits offset:0 atIndex:0];
    [enc setBytes:&g length:sizeof(g) atIndex:1];
    [enc setBuffer:dims offset:0 atIndex:2];
    if (viaICB) {
        [enc useResource:hits usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [enc useResource:dims usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [enc useResource:gridBuf usage:MTLResourceUsageRead];
        if (route == kRouteICB) [enc executeCommandsInBuffer:icb withRange:NSMakeRange(0, 1)];
        else [enc executeCommandsInBuffer:icb indirectBuffer:argBuf indirectBufferOffset:0];
    } else if (indirect) {
        [enc dispatchThreadgroupsWithIndirectBuffer:argBuf indirectBufferOffset:0 threadsPerThreadgroup:local];
        [enc setBuffer:tail offset:0 atIndex:0];
        [enc setBytes:&tailGrid length:sizeof(tailGrid) atIndex:1];
        id<MTLBuffer> scratch = [dev newBufferWithLength:16u options:MTLResourceStorageModeShared];
        [enc setBuffer:scratch offset:0 atIndex:2];
        [enc dispatchThreadgroupsWithIndirectBuffer:argBuf indirectBufferOffset:12 threadsPerThreadgroup:local];
    } else if (route == kRouteThreads) {
        [enc dispatchThreads:grid threadsPerThreadgroup:local];
    } else {
        [enc dispatchThreadgroups:grid threadsPerThreadgroup:local];
    }
    [enc endEncoding];
    if (!finish_cb(cb, name)) return 1;

    const uint32_t *h = (const uint32_t *)hits.contents;
    const uint32_t *d = (const uint32_t *)dims.contents;
    uint64_t missing = 0, repeated = 0;
    long long first = -1;
    for (uint32_t i = 0; i < g.count; ++i) {
        if (h[i] == 0u) {
            if (first < 0) first = (long long)i;
            ++missing;
        } else if (h[i] > 1u) {
            ++repeated;
        }
    }
    const BOOL dimsOk = d[0] == g.x && d[1] == g.y && d[2] == g.z;
    BOOL tailOk = YES;
    for (uint32_t i = 0; tail && i <= kTail; ++i)
        if (((const uint32_t *)tail.contents)[i] != (i < kTail ? 1u : 0u)) tailOk = NO;
    const BOOL ok = missing == 0u && repeated == 0u && h[g.count] == 0u && dimsOk && tailOk;
    printf("dispatch case=%s grid=%ux%ux%u missing=%llu first_missing=%lld repeated=%llu stray=%u "
           "reported_grid=%ux%ux%u tail=%s result=%s\n",
           name, g.x, g.y, g.z, (unsigned long long)missing, first, (unsigned long long)repeated,
           h[g.count], d[0], d[1], d[2], tail ? (tailOk ? "ok" : "bad") : "-", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

static int cmd_dispatch(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    id<MTLComputePipelineState> groups = make_pso(dev, kMarkSource, @"mark_groups");
    id<MTLComputePipelineState> pos = make_pso(dev, kMarkSource, @"mark_threads");
    id<MTLComputePipelineState> part = make_pso(dev, kMarkSource, @"mark_threads_tg");
    if (!groups || !pos || !part) return 2;
    const MTLSize one = MTLSizeMake(1, 1, 1);
    int bad = 0;
    bad += run_dispatch_case(dev, q, groups, "control_y_65535", kRouteGroups, MTLSizeMake(1, 65535, 1), one);
    bad += run_dispatch_case(dev, q, groups, "control_x_70000", kRouteGroups, MTLSizeMake(70000, 1, 1), one);
    bad += run_dispatch_case(dev, q, groups, "y_65536", kRouteGroups, MTLSizeMake(1, 65536, 1), one);
    bad += run_dispatch_case(dev, q, groups, "y_70000", kRouteGroups, MTLSizeMake(1, 70000, 1), MTLSizeMake(4, 2, 1));
    bad += run_dispatch_case(dev, q, groups, "z_70000", kRouteGroups, MTLSizeMake(2, 1, 70000), one);
    bad += run_dispatch_case(dev, q, groups, "y_524281", kRouteGroups, MTLSizeMake(1, 524281, 1), one);
    bad += run_dispatch_case(dev, q, pos, "threads_uniform", kRouteThreads, MTLSizeMake(1, 140000, 1), MTLSizeMake(1, 2, 1));
    bad += run_dispatch_case(dev, q, pos, "threads_ragged", kRouteThreads, MTLSizeMake(3, 140001, 1), MTLSizeMake(2, 2, 1));
    bad += run_dispatch_case(dev, q, part, "threads_ragged_tg", kRouteThreads, MTLSizeMake(3, 140001, 1), MTLSizeMake(2, 2, 1));
    const struct { const char *name; route_t route; MTLSize grid, local; } more[] = {
        { "indirect_y_65535", kRouteIndirect, MTLSizeMake(1, 65535, 1), one },
        { "indirect_x_70000", kRouteIndirect, MTLSizeMake(70000, 1, 1), one },
        { "indirect_y_65536", kRouteIndirect, MTLSizeMake(1, 65536, 1), one },
        { "indirect_y_70000", kRouteIndirect, MTLSizeMake(1, 70000, 1), MTLSizeMake(4, 2, 1) },
        { "indirect_z_70000", kRouteIndirect, MTLSizeMake(2, 1, 70000), one },
        { "indirect_y_524281", kRouteIndirect, MTLSizeMake(1, 524281, 1), one },
        { "indirect_gpu_xyz", kRouteIndirectGPU, MTLSizeMake(7, 11, 13), MTLSizeMake(4, 2, 1) },
        { "indirect_gpu_y_70000", kRouteIndirectGPU, MTLSizeMake(3, 70000, 1), MTLSizeMake(4, 2, 1) },
        { "icb_y_65535", kRouteICB, MTLSizeMake(1, 65535, 1), one },
        { "icb_y_70000", kRouteICB, MTLSizeMake(1, 70000, 1), one },
        { "icb_z_70000", kRouteICB, MTLSizeMake(2, 1, 70000), one },
        { "icb_range_xyz", kRouteICBRange, MTLSizeMake(7, 11, 13), MTLSizeMake(4, 2, 1) },
        { "icb_range_y_65535", kRouteICBRange, MTLSizeMake(1, 65535, 1), one },
        { "icb_range_y_70000", kRouteICBRange, MTLSizeMake(3, 70000, 1), MTLSizeMake(4, 2, 1) },
        { "icb_range_z_70000", kRouteICBRange, MTLSizeMake(2, 1, 70000), one },
        { "icb_threads_ragged", kRouteICBThreads, MTLSizeMake(3, 140001, 1), MTLSizeMake(2, 2, 1) },
        { "icb_gpu_xyz", kRouteICBGPU, MTLSizeMake(7, 11, 13), MTLSizeMake(8, 8, 1) },
        { "icb_gpu_y_70000", kRouteICBGPU, MTLSizeMake(3, 70000, 1), MTLSizeMake(8, 8, 1) },
        { "icb_gpu_z_70000", kRouteICBGPU, MTLSizeMake(2, 1, 70000), one },
    };
    MTLComputePipelineDescriptor *icbDesc = [MTLComputePipelineDescriptor new];
    icbDesc.computeFunction = make_function(dev, kMarkSource, @"mark_groups");
    icbDesc.supportIndirectCommandBuffers = YES;
    NSError *err = nil;
    id<MTLComputePipelineState> icbPso =
        [dev newComputePipelineStateWithDescriptor:icbDesc options:0 reflection:nil error:&err];
    icbDesc.computeFunction = make_function(dev, kMarkSource, @"mark_threads");
    id<MTLComputePipelineState> icbThreadsPso =
        [dev newComputePipelineStateWithDescriptor:icbDesc options:0 reflection:nil error:&err];
    for (size_t i = 0; i < sizeof(more) / sizeof(more[0]); ++i) {
        id<MTLComputePipelineState> p = more[i].route < kRouteICB ? groups
            : more[i].route == kRouteICBThreads ? icbThreadsPso : icbPso;
        if (!p) { printf("dispatch case=%s result=SKIP\n", more[i].name); continue; }
        bad += run_dispatch_case(dev, q, p, more[i].name, more[i].route, more[i].grid, more[i].local);
    }
    id<MTLComputePipelineState> fixed = make_pso(dev, kFixedSource, @"mark_fixed");
    if (fixed) {
        const MTLSize l = MTLSizeMake(4, 2, 1);
        bad += run_dispatch_case(dev, q, fixed, "fixed_y_300", kRouteGroups, MTLSizeMake(3, 300, 1), l);
        bad += run_dispatch_case(dev, q, fixed, "fixed_y_70000", kRouteGroups, MTLSizeMake(1, 70000, 1), l);
        bad += run_dispatch_case(dev, q, fixed, "fixed_indirect_z_70000", kRouteIndirect, MTLSizeMake(2, 1, 70000), l);
    } else {
        printf("dispatch case=fixed result=SKIP reason=no_required_threads_per_threadgroup\n");
    }
    printf("dispatch failed_cases=%d\n", bad);
    return bad ? 1 : 0;
}

// ---- stress -----------------------------------------------------------------------------------

static NSString *const kSumSource =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct Slot { atomic_uint n, sum; };\n"
     "static uint mix(uint3 p, uint3 c) { return (p.x * 73856093u) ^ (p.y * 19349663u + c.y) ^ (p.z * 83492791u + c.z); }\n"
     "#define BODY(name) (device Slot *s [[buffer(0)]], constant uint &i [[buffer(1)]],\\\n"
     "    uint3 p [[threadgroup_position_in_grid]], uint3 c [[threadgroups_per_grid]], uint l [[thread_index_in_threadgroup]]) {\\\n"
     "    if (l != 0u) return;\\\n"
     "    atomic_fetch_add_explicit(&s[i].n, 1u, memory_order_relaxed);\\\n"
     "    atomic_fetch_add_explicit(&s[i].sum, mix(p, c), memory_order_relaxed); }\n"
     "kernel void sum_free BODY(a)\n"
     "[[required_threads_per_threadgroup(4, 2, 1)]] kernel void sum_fixed BODY(b)\n";

/* Random indirect dispatches around the limit, eight to an encoder: each must run each of its
 * threadgroups once and see its own position and grid. GARNET_STRESS_SEED replays a run. */
static int cmd_stress(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    enum { kRounds = 400, kPer = 8, kArgBytes = 256 };
    static const uint32_t kWide[] = { 65535, 65536, 65537, 70000, 131072 };
    id<MTLComputePipelineState> pso[2] = { make_pso(dev, kSumSource, @"sum_free"), make_pso(dev, kSumSource, @"sum_fixed") };
    id<MTLBuffer> shared = [dev newBufferWithLength:kPer * kArgBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> vram = [dev newBufferWithLength:kPer * kArgBytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> out = [dev newBufferWithLength:kPer * 8 options:MTLResourceStorageModeShared];
    if (!pso[0] || !pso[1] || !shared || !vram || !out) return 2;
    const char *seedText = getenv("GARNET_STRESS_SEED");
    srandom(seedText ? (unsigned)atoi(seedText) : 1u);
    int bad = 0;
    for (int r = 0; r < kRounds; ++r) {
        @autoreleasepool {
            uint32_t c[kPer][3], off[kPer], kernel[kPer], priv[kPer];
            for (int i = 0; i < kPer; ++i) {
                for (int d = 0; d < 3; ++d) c[i][d] = 1u + (uint32_t)(random() % 5);
                const long shape = random() % 8;
                if (shape < 5) c[i][shape < 2 ? 1 : shape < 4 ? 2 : 0] = kWide[random() % 5];
                if (shape == 5) c[i][random() % 3] = 0u;
                off[i] = (uint32_t)(i * kArgBytes) + 4u * (uint32_t)(random() % 60);
                kernel[i] = (uint32_t)(random() & 1);
                priv[i] = (uint32_t)(random() & 1);
                memcpy((uint8_t *)shared.contents + off[i], c[i], sizeof(c[i]));
            }
            memset(out.contents, 0, out.length);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
            [b copyFromBuffer:shared sourceOffset:0 toBuffer:vram destinationOffset:0 size:shared.length];
            [b endEncoding];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoderWithDispatchType:
                (r & 1) ? MTLDispatchTypeSerial : MTLDispatchTypeConcurrent];
            [e setBuffer:out offset:0 atIndex:0];
            for (uint32_t i = 0; i < kPer; ++i) {
                [e setComputePipelineState:pso[kernel[i]]];
                [e setBytes:&i length:4 atIndex:1];
                [e dispatchThreadgroupsWithIndirectBuffer:priv[i] ? vram : shared indirectBufferOffset:off[i]
                                    threadsPerThreadgroup:MTLSizeMake(4, 2, 1)];
            }
            [e endEncoding];
            if (!finish_cb(cb, "stress")) return 1;
            const uint32_t *got = out.contents;
            for (int i = 0; i < kPer; ++i) {
                uint32_t sum = 0;
                for (uint32_t z = 0; z < c[i][2]; ++z)
                    for (uint32_t y = 0; y < c[i][1]; ++y)
                        for (uint32_t x = 0; x < c[i][0]; ++x)
                            sum += (x * 73856093u) ^ (y * 19349663u + c[i][1]) ^ (z * 83492791u + c[i][2]);
                const uint32_t n = c[i][0] * c[i][1] * c[i][2];
                if (got[2 * i] == n && got[2 * i + 1] == sum) continue;
                if (++bad <= 12)
                    printf("stress round=%d slot=%d grid=%ux%ux%u off=%u fixed=%u private=%u ran=%u of %u sum=%s\n", r, i,
                           c[i][0], c[i][1], c[i][2], off[i], kernel[i], priv[i], got[2 * i], n,
                           got[2 * i + 1] == sum ? "ok" : "bad");
            }
        }
    }
    printf("stress dispatches=%d bad=%d\n", kRounds * kPer, bad);
    return bad != 0;
}

/* One encoder, many dispatches, and between them any mix of a new buffer, a new offset, new bytes or
 * no change at all: a descriptor kept from an earlier binding would count in the wrong place. */
static int cmd_rebind(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    enum { kRounds = 60, kPer = 48, kBufs = 5, kSlots = 4, kSlotBytes = 1 << 20, kWide = 66000 };
    id<MTLComputePipelineState> pso[2] = { make_pso(dev, kMarkSource, @"mark_groups"),
                                          make_pso(dev, kMarkSource, @"mark_threads_tg") };
    const uint32_t args[2][3] = { { 3u, 2u, 1u }, { 1u, kWide, 1u } };
    const grid_info_t grid[2] = { { 3u, 2u, 1u, 6u }, { 1u, kWide, 1u, kWide } };
    id<MTLBuffer> shared = [dev newBufferWithBytes:args length:sizeof(args) options:MTLResourceStorageModeShared];
    id<MTLBuffer> vram = [dev newBufferWithLength:sizeof(args) options:MTLResourceStorageModePrivate];
    id<MTLBuffer> dims = [dev newBufferWithLength:16 options:MTLResourceStorageModePrivate];
    id<MTLBuffer> hits[kBufs];
    if (!pso[0] || !pso[1] || !shared || !vram || !dims) return 2;
    for (int i = 0; i < kBufs; ++i) {
        hits[i] = [dev newBufferWithLength:kSlots * kSlotBytes options:MTLResourceStorageModeShared];
        if (!hits[i]) return 2;
    }
    srandom(7u);
    int bad = 0;
    for (int round = 0; round < kRounds; ++round) {
        @autoreleasepool {
            uint32_t want[kBufs][kSlots][2] = { 0 };
            for (int i = 0; i < kBufs; ++i) memset(hits[i].contents, 0, hits[i].length);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
            [b copyFromBuffer:shared sourceOffset:0 toBuffer:vram destinationOffset:0 size:sizeof(args)];
            [b endEncoding];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            uint32_t buf = 0, slot = 0, wide = 0;
            [e setComputePipelineState:pso[0]];
            [e setBuffer:hits[0] offset:0 atIndex:0];
            [e setBytes:&grid[0] length:sizeof(grid[0]) atIndex:1];
            [e setBuffer:dims offset:0 atIndex:2];
            for (int i = 0; i < kPer; ++i) {
                const long what = random() % 6;
                if (what == 1) {
                    buf = (uint32_t)(random() % kBufs);
                    slot = (uint32_t)(random() % kSlots);
                    [e setBuffer:hits[buf] offset:slot * kSlotBytes atIndex:0];
                } else if (what == 2) {
                    slot = (uint32_t)(random() % kSlots);
                    [e setBufferOffset:slot * kSlotBytes atIndex:0];
                } else if (what == 3) {
                    wide = (uint32_t)(random() & 1);
                    [e setBytes:&grid[wide] length:sizeof(grid[0]) atIndex:1];
                } else if (what == 4) {
                    [e setComputePipelineState:pso[random() & 1]];
                }
                const MTLSize one = MTLSizeMake(1, 1, 1);
                const long route = random() % 3;
                if (route == 0) [e dispatchThreadgroups:MTLSizeMake(args[wide][0], args[wide][1], args[wide][2])
                                  threadsPerThreadgroup:one];
                else [e dispatchThreadgroupsWithIndirectBuffer:route == 1 ? shared : vram
                                          indirectBufferOffset:wide * sizeof(args[0]) threadsPerThreadgroup:one];
                ++want[buf][slot][wide];
            }
            [e endEncoding];
            if (!finish_cb(cb, "rebind")) return 1;
            for (int i = 0; i < kBufs; ++i) {
                for (int k = 0; k < kSlots; ++k) {
                    const uint32_t *got = (const uint32_t *)((const uint8_t *)hits[i].contents + k * kSlotBytes);
                    for (uint32_t n = 0; n <= kWide; ++n) {
                        const uint32_t expect = (n < 6u ? want[i][k][0] : 0u) + (n < kWide ? want[i][k][1] : 0u);
                        if (got[n] == expect) continue;
                        if (++bad <= 8) printf("rebind round=%d buffer=%d slot=%d index=%u got=%u want=%u\n",
                                               round, i, k, n, got[n], expect);
                        break;
                    }
                }
            }
        }
    }
    printf("rebind dispatches=%d bad=%d\n", kRounds * kPer, bad);
    return bad != 0;
}

// ---- indirect ---------------------------------------------------------------------------------

/* Many one-group indirect dispatches in one Concurrent encoder: GPU and encode time per dispatch. */
static int cmd_indirect(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    enum { kPer = 4000, kRounds = 15 };
    id<MTLComputePipelineState> pso = make_pso(dev, kMarkSource, @"mark_groups");
    const uint32_t args[3] = { 1u, 1u, 1u };
    const grid_info_t g = { 1u, 1u, 1u, 1u };
    id<MTLBuffer> shared = [dev newBufferWithBytes:args length:sizeof(args) options:MTLResourceStorageModeShared];
    id<MTLBuffer> vram = [dev newBufferWithLength:sizeof(args) options:MTLResourceStorageModePrivate];
    {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromBuffer:shared sourceOffset:0 toBuffer:vram destinationOffset:0 size:sizeof(args)];
        [b endEncoding];
        if (!finish_cb(cb, "indirect args")) return 1;
    }
    id<MTLBuffer> hits = [dev newBufferWithLength:8 options:MTLResourceStorageModePrivate];
    id<MTLBuffer> dims = [dev newBufferWithLength:16 options:MTLResourceStorageModePrivate];
    if (!pso || !shared || !vram || !hits || !dims) return 2;
    for (int serial = 0; serial < 2; ++serial) {
        for (int ind = 0; ind < 3; ++ind) {
            id<MTLBuffer> ab = ind == 2 ? vram : shared;
            uint64_t gpu[kRounds], enc_ns[kRounds];
            for (int r = -2; r < kRounds; ++r) {
                @autoreleasepool {
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoderWithDispatchType:
                        serial ? MTLDispatchTypeSerial : MTLDispatchTypeConcurrent];
                    [e setComputePipelineState:pso];
                    [e setBuffer:hits offset:0 atIndex:0];
                    [e setBytes:&g length:sizeof(g) atIndex:1];
                    [e setBuffer:dims offset:0 atIndex:2];
                    const uint64_t t0 = now_ns();
                    for (int i = 0; i < kPer; ++i) {
                        if (ind) [e dispatchThreadgroupsWithIndirectBuffer:ab indirectBufferOffset:0
                                                     threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                        else [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                    }
                    const uint64_t t1 = now_ns();
                    [e endEncoding];
                    if (!finish_cb(cb, "indirect")) return 1;
                    if (r >= 0) {
                        gpu[r] = (uint64_t)((cb.GPUEndTime - cb.GPUStartTime) * 1e9);
                        enc_ns[r] = t1 - t0;
                    }
                }
            }
            qsort(gpu, kRounds, sizeof(gpu[0]), cmp_u64);
            qsort(enc_ns, kRounds, sizeof(enc_ns[0]), cmp_u64);
            printf("indirect order=%s kind=%s gpu_ns_per_dispatch=%.1f encode_ns_per_dispatch=%.1f\n",
                   serial ? "serial" : "concurrent", ind == 0 ? "direct" : ind == 1 ? "indirect_shared" : "indirect_private",
                   (double)gpu[kRounds / 2] / kPer, (double)enc_ns[kRounds / 2] / kPer);
        }
    }
    return 0;
}

// ---- finish -----------------------------------------------------------------------------------

enum { kFinishIters = 4000 };

static int run_finish_case(id<MTLCommandQueue> q, id<MTLBuffer> small, const char *name,
                           BOOL work, BOOL handler) {
    uint64_t *commitNs = calloc(kFinishIters, sizeof(uint64_t));
    uint64_t *totalNs = calloc(kFinishIters, sizeof(uint64_t));
    uint64_t *handlerNs = calloc(kFinishIters, sizeof(uint64_t));
    if (!commitNs || !totalNs || !handlerNs) return 2;
    int rc = 0;
    const double cpu0 = proc_cpu_us();
    const uint64_t wall0 = now_ns();
    for (int i = 0; i < kFinishIters && rc == 0; ++i) {
        @autoreleasepool {
            const uint64_t t0 = now_ns();
            id<MTLCommandBuffer> cb = [q commandBuffer];
            if (work) {
                id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                [b fillBuffer:small range:NSMakeRange(0, 256) value:(uint8_t)i];
                [b endEncoding];
            }
            dispatch_semaphore_t sem = handler ? dispatch_semaphore_create(0) : nil;
            __block uint64_t fired = 0;
            if (handler) {
                [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
                    (void)done;
                    fired = now_ns();
                    dispatch_semaphore_signal(sem);
                }];
            }
            const uint64_t t1 = now_ns();
            [cb commit];
            const uint64_t t2 = now_ns();
            if (handler) {
                dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
                handlerNs[i] = fired - t1;
            }
            [cb waitUntilCompleted];
            commitNs[i] = t2 - t1;
            totalNs[i] = now_ns() - t0;
            if (cb.status != MTLCommandBufferStatusCompleted) rc = 1;
        }
    }
    const double wallUs = (double)(now_ns() - wall0) / 1e3;
    usleep(20000); /* let background retirement finish so its CPU time is counted */
    const double cpuUs = proc_cpu_us() - cpu0;
    char key[96];
    snprintf(key, sizeof(key), "finish case=%s commit", name);
    print_percentiles(key, commitNs, kFinishIters);
    snprintf(key, sizeof(key), "finish case=%s total", name);
    print_percentiles(key, totalNs, kFinishIters);
    if (handler) {
        snprintf(key, sizeof(key), "finish case=%s commit_to_handler", name);
        print_percentiles(key, handlerNs, kFinishIters);
    }
    printf("finish case=%s wall_us_per_cb=%.2f cpu_us_per_cb=%.2f result=%s\n", name,
           wallUs / kFinishIters, cpuUs / kFinishIters, rc ? "FAIL" : "PASS");
    free(commitNs);
    free(totalNs);
    free(handlerNs);
    return rc;
}

/* An empty buffer committed behind real work must never report Completed first. */
static int run_finish_order(id<MTLCommandQueue> q, id<MTLBuffer> big) {
    int early = 0, observed = 0;
    for (int i = 0; i < 200; ++i) {
        @autoreleasepool {
            id<MTLCommandBuffer> work = [q commandBuffer];
            id<MTLBlitCommandEncoder> b = [work blitCommandEncoder];
            [b fillBuffer:big range:NSMakeRange(0, big.length) value:(uint8_t)i];
            [b endEncoding];
            id<MTLCommandBuffer> empty = [q commandBuffer];
            [work commit];
            [empty commit];
            while (empty.status < MTLCommandBufferStatusCompleted) { }
            ++observed;
            if (work.status < MTLCommandBufferStatusCompleted) ++early;
            [work waitUntilCompleted];
        }
    }
    printf("finish case=order observed=%d empty_completed_first=%d\n", observed, early);
    return 0;
}

static int cmd_finish(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    id<MTLBuffer> small = [dev newBufferWithLength:4096 options:MTLResourceStorageModePrivate];
    id<MTLBuffer> big = [dev newBufferWithLength:32u << 20 options:MTLResourceStorageModePrivate];
    if (!small || !big) return 2;
    int rc = run_finish_case(q, small, "empty_fresh_queue", NO, NO);
    rc |= run_finish_case(q, small, "tiny_fill", YES, NO);
    rc |= run_finish_case(q, small, "empty_after_work", NO, NO);
    rc |= run_finish_case(q, small, "empty_with_handler", NO, YES);
    rc |= run_finish_order(q, big);
    return rc;
}

// ---- cpubar -----------------------------------------------------------------------------------

static NSString *const kReadSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void sum_read(device const uint4 *src [[buffer(0)]], device atomic_uint *out [[buffer(1)]],\n"
     "                     uint i [[thread_position_in_grid]]) {\n"
     "    uint4 v = 0;\n"
     "    for (uint k = 0; k < 16; ++k) v += src[i * 16 + k];\n"
     "    if (all(v == uint4(0x9E3779B9u))) atomic_fetch_add_explicit(out, 1u, memory_order_relaxed);\n"
     "}\n"
     "struct Rnd { uint mask; uint steps; };\n"
     "kernel void random_read(device const uint *src [[buffer(0)]], device atomic_uint *out [[buffer(1)]],\n"
     "                        constant Rnd &r [[buffer(2)]], uint i [[thread_position_in_grid]]) {\n"
     "    uint s = i * 2654435761u + 1u, acc = 0;\n"
     "    for (uint k = 0; k < r.steps; ++k) {\n"
     "        s = s * 1664525u + 1013904223u + acc;\n"
     "        acc += src[(s >> 2) & r.mask];\n" /* buffer is zero-filled: the next address depends on it */
     "    }\n"
     "    if (acc != 0u) atomic_fetch_add_explicit(out, 1u, memory_order_relaxed);\n"
     "}\n";

static double gpu_read_gbs(id<MTLCommandQueue> q, id<MTLComputePipelineState> pso, id<MTLBuffer> src,
                           id<MTLBuffer> out) {
    const NSUInteger threads = src.length / 256u;
    const int reps = src.length < (4u << 20) ? 64 : 8;
    double best = 0.0;
    for (int round = 0; round < 5; ++round) {
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:pso];
            [e setBuffer:src offset:0 atIndex:0];
            [e setBuffer:out offset:0 atIndex:1];
            for (int i = 0; i < reps; ++i)
                [e dispatchThreads:MTLSizeMake(threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [e endEncoding];
            const uint64_t t0 = now_ns();
            if (!finish_cb(cb, "gpu_read")) return 0.0;
            const double gbs = (double)(threads * 256u) * reps / (double)(now_ns() - t0);
            if (gbs > best) best = gbs;
        }
    }
    return best;
}

static int cmd_cpubar(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    id<MTLComputePipelineState> pso = make_pso(dev, kReadSource, @"sum_read");
    id<MTLBuffer> out = [dev newBufferWithLength:16 options:MTLResourceStorageModePrivate];
    if (!pso || !out) return 2;
    /* 64 MiB is past every GPU cache, so its GPU figure is the real VRAM or PCIe bandwidth. */
    const NSUInteger sizes[] = { 32u << 10, 256u << 10, 4u << 20, 64u << 20 };
    void *host = NULL;
    if (posix_memalign(&host, 4096, 64u << 20) != 0) return 2;
    memset(host, 0x5A, 64u << 20);
    for (int wc = 0; wc < 2; ++wc) {
        const MTLResourceOptions opt = MTLResourceStorageModeShared |
            (wc ? MTLResourceCPUCacheModeWriteCombined : MTLResourceCPUCacheModeDefaultCache);
        for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
            @autoreleasepool {
                id<MTLBuffer> b = [dev newBufferWithLength:sizes[i] options:opt];
                if (!b) return 2;
                uint64_t t0 = now_ns();
                int n = 0;
                do { memcpy(b.contents, host, sizes[i]); ++n; } while (now_ns() - t0 < 100000000ull);
                const double wr = (double)sizes[i] * n / ((double)(now_ns() - t0) / 1e3);
                const double gpu = gpu_read_gbs(q, pso, b, out);
                /* Two passes: the second one shows whether the mapping is cached at all. */
                double rd[2];
                for (int pass = 0; pass < 2; ++pass) {
                    t0 = now_ns();
                    n = 0;
                    do { memcpy(host, b.contents, sizes[i]); ++n; } while (pass && now_ns() - t0 < 100000000ull);
                    rd[pass] = (double)sizes[i] * n / ((double)(now_ns() - t0) / 1e3);
                }
                printf("cpubar cache=%s size_kib=%lu cpu_write_mb_s=%.0f cpu_first_read_mb_s=%.0f "
                       "cpu_read_mb_s=%.0f gpu_read_gb_s=%.1f\n",
                       wc ? "write_combined" : "default", (unsigned long)(sizes[i] >> 10), wr, rd[0], rd[1], gpu);
            }
        }
    }
    free(host);
    return 0;
}

// ---- tlb --------------------------------------------------------------------------------------

typedef struct { uint32_t mask, steps; } rnd_t;

static double random_read_ms(id<MTLCommandQueue> q, id<MTLComputePipelineState> pso, id<MTLBuffer> src,
                             id<MTLBuffer> out, uint32_t spanBytes) {
    const rnd_t r = { spanBytes / 4u - 1u, 64u };
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:pso];
    [e setBuffer:src offset:0 atIndex:0];
    [e setBuffer:out offset:0 atIndex:1];
    [e setBytes:&r length:sizeof(r) atIndex:2];
    [e dispatchThreads:MTLSizeMake(1u << 20, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [e endEncoding];
    const uint64_t t0 = now_ns();
    return finish_cb(cb, "tlb") ? (double)(now_ns() - t0) / 1e6 : -1.0;
}

/* All buffers are read over the same span; only the length, and so the alignment and page size,
 * differs. The kernel aligns a BO to 2 MiB only when its size is a 2 MiB multiple, and allocates
 * first-fit, so an odd-sized one can still land on a 2 MiB boundary by luck. Three back-to-back
 * odd-sized buffers cannot all do so: the slowest of them shows the 4 KiB PTE case. */
enum { kTlbOdd = 3 };

static int cmd_tlb(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    id<MTLComputePipelineState> pso = make_pso(dev, kReadSource, @"random_read");
    id<MTLBuffer> out = [dev newBufferWithLength:16 options:MTLResourceStorageModePrivate];
    if (!pso || !out) return 2;
    const uint32_t spans[] = { 64u << 20, 128u << 20, 256u << 20, 512u << 20 };
    for (size_t i = 0; i < sizeof(spans) / sizeof(spans[0]); ++i) {
        @autoreleasepool {
            id<MTLBuffer> buf[1 + kTlbOdd];
            double best[1 + kTlbOdd];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
            for (int k = 0; k <= kTlbOdd; ++k) {
                buf[k] = [dev newBufferWithLength:spans[i] + (k ? 64u << 10 : 0u)
                                          options:MTLResourceStorageModePrivate];
                if (!buf[k]) return 2;
                best[k] = 1e30;
                [b fillBuffer:buf[k] range:NSMakeRange(0, buf[k].length) value:0];
            }
            [b endEncoding];
            if (!finish_cb(cb, "tlb fill")) return 1;
            for (int round = 0; round < 10; ++round) { /* interleaved; the first two warm up */
                for (int k = 0; k <= kTlbOdd; ++k) {
                    const double t = random_read_ms(q, pso, buf[k], out, spans[i]);
                    if (t < 0.0) return 1;
                    if (round >= 2 && t < best[k]) best[k] = t;
                }
            }
            double worst = 0.0;
            printf("tlb span_mib=%u multiple_of_2mib_ms=%.3f plus_64kib_ms=", spans[i] >> 20, best[0]);
            for (int k = 1; k <= kTlbOdd; ++k) {
                printf("%s%.3f", k > 1 ? "," : "", best[k]);
                if (best[k] > worst) worst = best[k];
            }
            printf(" worst_slowdown=%.3f\n", worst / best[0]);
        }
    }
    return 0;
}

// ---- smallbo ----------------------------------------------------------------------------------

static NSString *const kScatterSource =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct Table { device const uint *p[512]; };\n"
     "kernel void scatter(device const Table &t [[buffer(0)]], device atomic_uint *out [[buffer(1)]],\n"
     "                    uint i [[thread_position_in_grid]]) {\n"
     "    uint s = i * 747796405u + 2891336453u, acc = 0u;\n"
     "    for (uint k = 0u; k < 64u; ++k) {\n"
     "        s = s * 1664525u + 1013904223u;\n"
     "        acc += t.p[s >> 23][(s >> 3) & 0x3FFFFu];\n"
     "    }\n"
     "    if (acc == 0xFFFFFFFFu) atomic_store_explicit(out, acc, memory_order_relaxed);\n"
     "}\n";

/* The same random reads through 512 pointers: into 512 buffers of 1 MiB, and into one 512 MiB buffer. */
static int cmd_smallbo(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    enum { kN = 512 };
    id<MTLComputePipelineState> pso = make_pso(dev, kScatterSource, @"scatter");
    id<MTLBuffer> out = [dev newBufferWithLength:16 options:MTLResourceStorageModePrivate];
    id<MTLBuffer> whole = [dev newBufferWithLength:512u << 20 options:MTLResourceStorageModePrivate];
    id<MTLBuffer> table[2];
    for (int k = 0; k < 2; ++k) table[k] = [dev newBufferWithLength:kN * 8 options:MTLResourceStorageModeShared];
    NSMutableArray<id<MTLBuffer>> *small = [NSMutableArray array];
    if (!pso || !out || !whole || !table[0] || !table[1]) return 2;
    for (int i = 0; i < kN; ++i) {
        id<MTLBuffer> b = [dev newBufferWithLength:1u << 20 options:MTLResourceStorageModePrivate];
        if (!b) return 2;
        [small addObject:b];
        ((uint64_t *)table[0].contents)[i] = whole.gpuAddress + ((uint64_t)i << 20);
        ((uint64_t *)table[1].contents)[i] = b.gpuAddress;
    }
    id<MTLCommandBuffer> fill = [q commandBuffer];
    id<MTLBlitCommandEncoder> b = [fill blitCommandEncoder];
    [b fillBuffer:whole range:NSMakeRange(0, whole.length) value:0];
    for (id<MTLBuffer> s in small) [b fillBuffer:s range:NSMakeRange(0, s.length) value:0];
    [b endEncoding];
    if (!finish_cb(fill, "smallbo fill")) return 1;
    double best[2] = { 1e30, 1e30 };
    for (int round = 0; round < 12; ++round) {
        for (int k = 0; k < 2; ++k) {
            @autoreleasepool {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
                [e setComputePipelineState:pso];
                [e setBuffer:table[k] offset:0 atIndex:0];
                [e setBuffer:out offset:0 atIndex:1];
                if (k) for (id<MTLBuffer> s in small) [e useResource:s usage:MTLResourceUsageRead];
                else [e useResource:whole usage:MTLResourceUsageRead];
                [e dispatchThreads:MTLSizeMake(1u << 20, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [e endEncoding];
                if (!finish_cb(cb, "smallbo")) return 1;
                const double ms = (cb.GPUEndTime - cb.GPUStartTime) * 1e3;
                if (round >= 2 && ms < best[k]) best[k] = ms;
            }
        }
    }
    printf("smallbo one_512mib_ms=%.3f separate_1mib_ms=%.3f slowdown=%.3f\n", best[0], best[1], best[1] / best[0]);
    return 0;
}

// ---- blit -------------------------------------------------------------------------------------

static int cmd_blit(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    const NSUInteger sizes[] = { 256u << 10, 1u << 20, 4u << 20, 16u << 20, 64u << 20, 256u << 20 };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        @autoreleasepool {
            id<MTLBuffer> src = [dev newBufferWithLength:sizes[i] options:MTLResourceStorageModePrivate];
            id<MTLBuffer> dst = [dev newBufferWithLength:sizes[i] options:MTLResourceStorageModePrivate];
            if (!src || !dst) return 2;
            const int reps = sizes[i] >= (64u << 20) ? 8 : 50;
            double best = 0.0;
            for (int round = 0; round < 6; ++round) {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                for (int k = 0; k < reps; ++k)
                    [b copyFromBuffer:src sourceOffset:0 toBuffer:dst destinationOffset:0 size:sizes[i]];
                [b endEncoding];
                const uint64_t t0 = now_ns();
                if (!finish_cb(cb, "blit")) return 1;
                const double gbs = (double)sizes[i] * reps / (double)(now_ns() - t0);
                if (round > 0 && gbs > best) best = gbs;
            }
            printf("blit size_kib=%lu copied_gb_s=%.1f\n", (unsigned long)(sizes[i] >> 10), best);
        }
    }
    return 0;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        const char *cmd = argc == 2 ? argv[1] : "";
        int (*run)(id<MTLDevice>, id<MTLCommandQueue>) =
            !strcmp(cmd, "dispatch") ? cmd_dispatch : !strcmp(cmd, "finish") ? cmd_finish :
            !strcmp(cmd, "cpubar") ? cmd_cpubar : !strcmp(cmd, "tlb") ? cmd_tlb :
            !strcmp(cmd, "blit") ? cmd_blit : !strcmp(cmd, "indirect") ? cmd_indirect :
            !strcmp(cmd, "rebind") ? cmd_rebind : !strcmp(cmd, "stress") ? cmd_stress : !strcmp(cmd, "smallbo") ? cmd_smallbo : NULL;
        if (!run) {
            fprintf(stderr, "usage: %s dispatch|stress|rebind|indirect|finish|cpubar|tlb|smallbo|blit\n", argv[0]);
            return 2;
        }
        setvbuf(stdout, NULL, _IOLBF, 0);
        id<MTLDevice> dev = open_device();
        id<MTLCommandQueue> q = dev ? [dev newCommandQueue] : nil;
        if (!q) {
            fprintf(stderr, "no Metal device\n");
            return 2;
        }
        printf("device=%s\n", dev.name.UTF8String);
        return run(dev, q);
    }
}
