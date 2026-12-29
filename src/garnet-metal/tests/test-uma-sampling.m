// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// test-uma-sampling.m - user-space probes for what unified-memory style Metal code costs on a
// discrete GPU. Each subcommand prints key=value lines and never loads a kext.
//
// Build via: bash src/garnet-metal/tests/run-metal-test.sh --iokit --build-only test-uma-sampling <out>
//
//   device    what an app sees when it asks whether memory is unified
//   cpu       CPU write, plain read, streaming read (1 and 4 threads) and single loads per mode
//   gpu       GPU read, shader store and blit bandwidth per mode
//   nocopy    create / first GPU use / release cost of newBufferWithBytesNoCopy by size
//   weights   GPU read bandwidth of a read-only mmap'd file wrapped with NoCopy (model weights)
//   readback  Private -> CPU readback of 32 MiB through three destinations
//   buftex    buffer-backed texture: per-command-buffer cost and in-place CPU / GPU visibility
//   sync      synchronizeResource: on 64 MiB after a 4 KiB GPU write, against a 4 KiB blit
//   pingpong  commit, wait, CPU reads 4 bytes, repeated
//
// Exit status: 0 done, 1 wrong data, 2 could not run.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#if defined(__x86_64__) || defined(__i386__)
#include <smmintrin.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define KIB(n) ((NSUInteger)(n) << 10)
#define MIB(n) ((NSUInteger)(n) << 20)

static uint64_t now_ns(void) {
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (mach_absolute_time() * tb.numer) / tb.denom;
}

static int cmp_u64(const void *a, const void *b) {
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static double pct_us(uint64_t *v, size_t n, unsigned pct) {
    qsort(v, n, sizeof(*v), cmp_u64);
    return (double)v[(n * pct) / 100u] / 1e3;
}

static void *page_alloc(size_t len) {
    void *p = NULL;
    if (posix_memalign(&p, 16384, len) != 0) return NULL;
    memset(p, 0, len);
    return p;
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
        /* Match Metal framework loading: principal class + accelerator port. Never fall back to
         * the installed driver, or an A/B run would compare it with itself. */
        Class cls = NSClassFromString(@"GarnetDevice");
        Dl_info where;
        if (!cls || !dladdr((__bridge const void *)cls, &where) || strcmp(where.dli_fname, path) != 0) {
            fprintf(stderr, "GarnetDevice does not come from %s\n", path);
            return nil;
        }
        const io_service_t port =
            IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("GarnetAccelerator"));
        if (!port) {
            fprintf(stderr, "GarnetAccelerator service not found\n");
            return nil;
        }
        id raw = ((id (*)(Class, SEL))objc_msgSend)(cls, sel_registerName("alloc"));
        return ((id<MTLDevice> (*)(id, SEL, uint32_t))objc_msgSend)(
            raw, sel_registerName("initWithAcceleratorPort:"), port);
    }
    return MTLCreateSystemDefaultDevice();
}

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void sum_read(device const uint4 *src [[buffer(0)]], device atomic_uint *out [[buffer(1)]],\n"
     "                     uint i [[thread_position_in_grid]]) {\n"
     "    uint4 v = 0;\n"
     "    for (uint k = 0; k < 16; ++k) v += src[i * 16 + k];\n"
     "    if (all(v == uint4(0x9E3779B9u))) atomic_fetch_add_explicit(out, 1u, memory_order_relaxed);\n"
     "}\n"
     "kernel void store_all(device uint4 *dst [[buffer(0)]], constant uint &seed [[buffer(1)]],\n"
     "                      uint i [[thread_position_in_grid]]) {\n"
     "    for (uint k = 0; k < 16; ++k) dst[i * 16 + k] = uint4(i * 16 + k) + seed;\n"
     "}\n"
     "kernel void bump(device uint *c [[buffer(0)]]) { c[0] = c[0] + 1; }\n"
     "kernel void one_texel(texture2d<uint, access::read> t [[texture(0)]], device uint *out [[buffer(0)]]) {\n"
     "    out[0] = t.read(uint2(5, 7)).x;\n"
     "}\n"
     "kernel void all_texels(texture2d<uint, access::read> t [[texture(0)]],\n"
     "                       device atomic_uint *out [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {\n"
     "    if (t.read(p).x == 0x9E3779B9u) atomic_fetch_add_explicit(out, 1u, memory_order_relaxed);\n"
     "}\n"
     "kernel void write_texels(texture2d<uint, access::write> t [[texture(0)]],\n"
     "                         uint2 p [[thread_position_in_grid]]) {\n"
     "    t.write(uint4(p.y * 4096 + p.x + 1), p);\n"
     "}\n";

typedef struct {
    id<MTLDevice> dev;
    id<MTLCommandQueue> q;
    id<MTLLibrary> lib;
} ctx_t;

static id<MTLComputePipelineState> pso(ctx_t *c, NSString *name) {
    NSError *err = nil;
    id<MTLFunction> fn = [c->lib newFunctionWithName:name];
    id<MTLComputePipelineState> p = fn ? [c->dev newComputePipelineStateWithFunction:fn error:&err] : nil;
    if (!p) {
        fprintf(stderr, "pipeline %s failed: %s\n", name.UTF8String,
                err ? err.localizedDescription.UTF8String : "no function");
        exit(2);
    }
    return p;
}

/* Commits, waits and returns the wall time in nanoseconds; exits on a GPU error. */
static uint64_t finish_cb(id<MTLCommandBuffer> cb, const char *what) {
    const uint64_t t0 = now_ns();
    [cb commit];
    [cb waitUntilCompleted];
    const uint64_t dt = now_ns() - t0;
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "%s: command buffer failed: %s\n", what,
                cb.error ? cb.error.localizedDescription.UTF8String : "unknown");
        exit(2);
    }
    return dt;
}

// ---- memory modes -----------------------------------------------------------------------------

typedef enum { M_PRIVATE, M_SHARED, M_SHARED_WC, M_MANAGED, M_NOCOPY, M_HEAP, M_COUNT } mem_mode_t;
static const char *const kModeName[M_COUNT] = { "private", "shared", "shared_wc", "managed", "nocopy",
                                                "shared_heap" };

/* Heap buffers keep their heap alive; the NoCopy buffer frees its pages through the deallocator. */
static id<MTLBuffer> make_buffer(ctx_t *c, mem_mode_t m, NSUInteger len) {
    switch (m) {
    case M_PRIVATE:   return [c->dev newBufferWithLength:len options:MTLResourceStorageModePrivate];
    case M_SHARED:    return [c->dev newBufferWithLength:len options:MTLResourceStorageModeShared];
    case M_SHARED_WC: return [c->dev newBufferWithLength:len options:MTLResourceStorageModeShared |
                                                             MTLResourceCPUCacheModeWriteCombined];
    case M_MANAGED:   return [c->dev newBufferWithLength:len options:MTLResourceStorageModeManaged];
    case M_NOCOPY: {
        void *p = page_alloc(len);
        if (!p) return nil;
        return [c->dev newBufferWithBytesNoCopy:p length:len options:MTLResourceStorageModeShared
                                    deallocator:^(void *ptr, NSUInteger n) { (void)n; free(ptr); }];
    }
    case M_HEAP: {
        MTLHeapDescriptor *d = [MTLHeapDescriptor new];
        d.size = len + MIB(1);
        d.storageMode = MTLStorageModeShared;
        id<MTLHeap> h = [c->dev newHeapWithDescriptor:d];
        return [h newBufferWithLength:len options:MTLResourceStorageModeShared];
    }
    default: return nil;
    }
}

// ---- device -----------------------------------------------------------------------------------

static int cmd_device(ctx_t *c) {
    id<MTLDevice> d = c->dev;
    printf("device name=\"%s\" unified=%d low_power=%d location=%lu max_transfer_mb_s=%.0f\n",
           d.name.UTF8String, d.hasUnifiedMemory, d.isLowPower, (unsigned long)d.location,
           (double)d.maxTransferRate / 1e6);
    printf("device max_buffer_mib=%lu working_set_mib=%lu apple7=%d mac2=%d metal3=%d\n",
           (unsigned long)(d.maxBufferLength >> 20), (unsigned long)(d.recommendedMaxWorkingSetSize >> 20),
           [d supportsFamily:MTLGPUFamilyApple7], [d supportsFamily:MTLGPUFamilyMac2],
           [d supportsFamily:MTLGPUFamilyMetal3]);
    return 0;
}

// ---- cpu --------------------------------------------------------------------------------------

#if defined(__x86_64__) || defined(__i386__)
__attribute__((target("sse4.1"), noinline))
static void stream_read(uint8_t *dst, const uint8_t *src, size_t len) {
    for (size_t i = 0; i < len; i += 64) {
        const __m128i a = _mm_stream_load_si128((__m128i *)(uintptr_t)(src + i));
        const __m128i b = _mm_stream_load_si128((__m128i *)(uintptr_t)(src + i + 16));
        const __m128i d = _mm_stream_load_si128((__m128i *)(uintptr_t)(src + i + 32));
        const __m128i e = _mm_stream_load_si128((__m128i *)(uintptr_t)(src + i + 48));
        _mm_store_si128((__m128i *)(uintptr_t)(dst + i), a);
        _mm_store_si128((__m128i *)(uintptr_t)(dst + i + 16), b);
        _mm_store_si128((__m128i *)(uintptr_t)(dst + i + 32), d);
        _mm_store_si128((__m128i *)(uintptr_t)(dst + i + 48), e);
    }
}
#else
static void stream_read(uint8_t *dst, const uint8_t *src, size_t len) {
    memcpy(dst, src, len);
}
#endif

typedef enum { CPU_WRITE, CPU_READ, CPU_STREAM } cpu_op_t;

static double cpu_mb_s(cpu_op_t op, uint8_t *mem, uint8_t *host, size_t len, size_t threads) {
    const size_t part = len / threads;
    const uint64_t t0 = now_ns();
    size_t done = 0;
    do {
        dispatch_apply(threads, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) {
            uint8_t *m = mem + i * part, *h = host + i * part;
            if (op == CPU_WRITE) memcpy(m, h, part);
            else if (op == CPU_READ) memcpy(h, m, part);
            else {
#if defined(__x86_64__) || defined(__i386__)
                _mm_mfence();
#endif
                stream_read(h, m, part);
            }
        });
#if defined(__x86_64__) || defined(__i386__)
        _mm_sfence();
#endif
        done += part * threads;
    } while (now_ns() - t0 < 100000000ull);
    return (double)done / ((double)(now_ns() - t0) / 1e3);
}

static int cmd_cpu(ctx_t *c) {
    const NSUInteger len = MIB(16);
    uint8_t *host = page_alloc(len);
    if (!host) return 2;
    for (int m = M_SHARED; m < M_COUNT; ++m) {
        @autoreleasepool {
            id<MTLBuffer> b = make_buffer(c, (mem_mode_t)m, len);
            uint8_t *p = b.contents;
            if (!p) { printf("cpu mode=%s unavailable=1\n", kModeName[m]); continue; }
            const double w1 = cpu_mb_s(CPU_WRITE, p, host, len, 1), w4 = cpu_mb_s(CPU_WRITE, p, host, len, 4);
            const double r1 = cpu_mb_s(CPU_READ, p, host, len, 1), r4 = cpu_mb_s(CPU_READ, p, host, len, 4);
            const double s1 = cpu_mb_s(CPU_STREAM, p, host, len, 1), s4 = cpu_mb_s(CPU_STREAM, p, host, len, 4);
            /* Dependent single loads, one per page: what an app pays to look at one value. */
            uint32_t idx = 0;
            const uint64_t t0 = now_ns();
            for (uint32_t i = 0; i < 4096; ++i)
                idx = (idx + 4096u + *(volatile uint32_t *)(void *)(p + idx)) & (uint32_t)(len - 4096u);
            const double load_ns = (double)(now_ns() - t0) / 4096.0;
            printf("cpu mode=%s write1_mb_s=%.0f write4_mb_s=%.0f read1_mb_s=%.0f read4_mb_s=%.0f "
                   "stream1_mb_s=%.0f stream4_mb_s=%.0f load_ns=%.0f\n",
                   kModeName[m], w1, w4, r1, r4, s1, s4, load_ns);
        }
    }
    free(host);
    return 0;
}

// ---- gpu --------------------------------------------------------------------------------------

static double gpu_kernel_gb_s(ctx_t *c, id<MTLComputePipelineState> p, id<MTLBuffer> b, BOOL store) {
    id<MTLBuffer> out = [c->dev newBufferWithLength:16 options:MTLResourceStorageModePrivate];
    const int reps = 8;
    double best = 0.0;
    for (uint32_t round = 0; round < 3; ++round) {
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [c->q commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:p];
            [e setBuffer:b offset:0 atIndex:0];
            if (store) [e setBytes:&round length:sizeof(round) atIndex:1];
            else [e setBuffer:out offset:0 atIndex:1];
            for (int i = 0; i < reps; ++i)
                [e dispatchThreads:MTLSizeMake(b.length / 256u, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [e endEncoding];
            const double gb_s = (double)b.length * reps / (double)finish_cb(cb, store ? "store" : "read");
            if (gb_s > best) best = gb_s;
        }
    }
    return best;
}

static double blit_gb_s(ctx_t *c, id<MTLBuffer> src, id<MTLBuffer> dst) {
    double best = 0.0;
    for (int round = 0; round < 3; ++round) {
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [c->q commandBuffer];
            id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
            [e copyFromBuffer:src sourceOffset:0 toBuffer:dst destinationOffset:0 size:src.length];
            [e endEncoding];
            const double gb_s = (double)src.length / (double)finish_cb(cb, "blit");
            if (gb_s > best) best = gb_s;
        }
    }
    return best;
}

static int cmd_gpu(ctx_t *c) {
    id<MTLComputePipelineState> rd = pso(c, @"sum_read"), wr = pso(c, @"store_all");
    /* 64 MiB is past the MALL, so these are VRAM or PCIe figures. Blit times include one submit. */
    id<MTLBuffer> vram = make_buffer(c, M_PRIVATE, MIB(64));
    if (!vram) return 2;
    for (int m = M_PRIVATE; m < M_COUNT; ++m) {
        @autoreleasepool {
            id<MTLBuffer> b = make_buffer(c, (mem_mode_t)m, MIB(64));
            if (!b) { printf("gpu mode=%s unavailable=1\n", kModeName[m]); continue; }
            const double w = gpu_kernel_gb_s(c, wr, b, YES), r = gpu_kernel_gb_s(c, rd, b, NO);
            printf("gpu mode=%s read_gb_s=%.2f store_gb_s=%.2f blit_in_gb_s=%.2f blit_out_gb_s=%.2f\n",
                   kModeName[m], r, w, blit_gb_s(c, b, vram), blit_gb_s(c, vram, b));
        }
    }
    return 0;
}

// ---- nocopy -----------------------------------------------------------------------------------

static int cmd_nocopy(ctx_t *c) {
    id<MTLComputePipelineState> bump = pso(c, @"bump");
    const NSUInteger sizes[] = { KIB(16), KIB(256), MIB(4), MIB(32), MIB(256) };
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        const int n = sizes[s] >= MIB(32) ? 5 : 40;
        uint64_t create[40], use[40], drop[40];
        void *p = page_alloc(sizes[s]);
        if (!p) return 2;
        BOOL refused = NO;
        for (int i = 0; i < n; ++i) {
            uint64_t t0 = now_ns(), t1 = 0;
            @autoreleasepool {
                id<MTLBuffer> b = [c->dev newBufferWithBytesNoCopy:p length:sizes[s]
                                                           options:MTLResourceStorageModeShared deallocator:nil];
                create[i] = now_ns() - t0;
                if (!b) {
                    printf("nocopy size_kib=%lu refused=1\n", (unsigned long)(sizes[s] >> 10));
                    refused = YES;
                } else {
                    id<MTLCommandBuffer> cb = [c->q commandBuffer];
                    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
                    [e setComputePipelineState:bump];
                    [e setBuffer:b offset:0 atIndex:0];
                    [e dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                    [e endEncoding];
                    use[i] = finish_cb(cb, "nocopy");
                    t1 = now_ns();
                }
            }
            if (refused) break;
            drop[i] = now_ns() - t1;
        }
        if (!refused) {
            if (*(volatile uint32_t *)p != (uint32_t)n) {
                fprintf(stderr, "nocopy: GPU writes missing, got %u want %d\n", *(uint32_t *)p, n);
                free(p);
                return 1;
            }
            printf("nocopy size_kib=%lu create_first_us=%.1f create_p50_us=%.1f use_p50_us=%.1f release_p50_us=%.1f\n",
                   (unsigned long)(sizes[s] >> 10), (double)create[0] / 1e3, pct_us(create, (size_t)n, 50),
                   pct_us(use, (size_t)n, 50), pct_us(drop, (size_t)n, 50));
        }
        /* The driver may still hold the pages until the queue drains. */
        finish_cb([c->q commandBuffer], "drain");
        free(p);
    }
    return 0;
}

// ---- weights ----------------------------------------------------------------------------------

static int cmd_weights(ctx_t *c) {
    const size_t len = MIB(256);
    const char *dir = getenv("TMPDIR");
    char path[1024];
    snprintf(path, sizeof(path), "%s/garnet-uma-weights.XXXXXX", dir && dir[0] ? dir : "/tmp");
    const int fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp"); return 2; }
    unlink(path);
    uint32_t *chunk = page_alloc(MIB(1));
    if (!chunk) { close(fd); return 2; }
    for (uint32_t i = 0; i < 256; ++i) {
        for (uint32_t w = 0; w < MIB(1) / 4u; ++w) chunk[w] = i * (uint32_t)(MIB(1) / 4u) + w;
        if (write(fd, chunk, MIB(1)) != (ssize_t)MIB(1)) {
            perror("write");
            free(chunk);
            close(fd);
            return 2;
        }
    }
    free(chunk);
    void *map = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (map == MAP_FAILED) { perror("mmap"); return 2; }
    int bad = 0;
    BOOL refused = NO;
    @autoreleasepool {
        const uint64_t t0 = now_ns();
        id<MTLBuffer> b = [c->dev newBufferWithBytesNoCopy:map length:len options:MTLResourceStorageModeShared
                                               deallocator:nil];
        const double create_ms = (double)(now_ns() - t0) / 1e6;
        if (!b) {
            printf("weights refused=1\n");
            refused = YES;
        } else {
            const double gb_s = gpu_kernel_gb_s(c, pso(c, @"sum_read"), b, NO);
            id<MTLBuffer> check = make_buffer(c, M_SHARED, KIB(4));
            if (!check) {
                refused = YES;
            } else {
                id<MTLCommandBuffer> cb = [c->q commandBuffer];
                id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
                for (NSUInteger i = 0; i < 1024; ++i)
                    [e copyFromBuffer:b sourceOffset:i * KIB(256) + 252u toBuffer:check destinationOffset:i * 4u size:4];
                [e endEncoding];
                finish_cb(cb, "weights");
                const uint32_t *w = (const uint32_t *)check.contents;
                for (uint32_t i = 0; i < 1024; ++i)
                    if (w[i] != i * 65536u + 63u) bad = 1;
                printf("weights size_mib=256 create_ms=%.2f gpu_read_gb_s=%.2f data=%s\n", create_ms, gb_s,
                       bad ? "WRONG" : "ok");
            }
        }
    }
    munmap(map, len);
    return refused ? 2 : bad;
}

// ---- readback ---------------------------------------------------------------------------------

static int cmd_readback(ctx_t *c) {
    const NSUInteger len = MIB(32); /* about one 4K RGBA8 frame */
    id<MTLComputePipelineState> wr = pso(c, @"store_all");
    id<MTLBuffer> src = make_buffer(c, M_PRIVATE, len);
    uint8_t *host = page_alloc(len);
    if (!src || !host) { free(host); return 2; }
    const char *const names[] = { "shared_reused", "shared_new_each_time", "nocopy_reused" };
    id<MTLBuffer> reused[3] = { make_buffer(c, M_SHARED, len), nil, make_buffer(c, M_NOCOPY, len) };
    int bad = 0;
    for (int way = 0; way < 3; ++way) {
        double best = 1e9, best_gpu = 0.0;
        for (uint32_t round = 0; round < 4; ++round) {
            @autoreleasepool {
                id<MTLCommandBuffer> fill = [c->q commandBuffer];
                id<MTLComputeCommandEncoder> e = [fill computeCommandEncoder];
                [e setComputePipelineState:wr];
                [e setBuffer:src offset:0 atIndex:0];
                [e setBytes:&round length:sizeof(round) atIndex:1];
                [e dispatchThreads:MTLSizeMake(len / 256u, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [e endEncoding];
                finish_cb(fill, "fill");
                const uint64_t t0 = now_ns();
                id<MTLBuffer> dst = way == 1 ? make_buffer(c, M_SHARED, len) : reused[way];
                if (!dst) { free(host); return 2; }
                id<MTLCommandBuffer> cb = [c->q commandBuffer];
                id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                [b copyFromBuffer:src sourceOffset:0 toBuffer:dst destinationOffset:0 size:len];
                [b endEncoding];
                const double gpu_ms = (double)finish_cb(cb, "readback") / 1e6;
                memcpy(host, dst.contents, len);
                const double ms = (double)(now_ns() - t0) / 1e6;
                if (ms < best) { best = ms; best_gpu = gpu_ms; }
                const uint32_t *w = (const uint32_t *)(void *)host;
                const size_t last = len / 4u - 1u;
                if (w[0] != round || w[last] != (uint32_t)(last / 4u) + round) bad = 1;
            }
        }
        printf("readback dst=%s total_ms=%.2f gpu_copy_ms=%.2f cpu_read_ms=%.2f\n", names[way], best, best_gpu,
               best - best_gpu);
    }
    free(host);
    if (bad) fprintf(stderr, "readback: data mismatch\n");
    return bad;
}

// ---- buftex -----------------------------------------------------------------------------------

static double texture_pass(ctx_t *c, id<MTLComputePipelineState> p, id<MTLTexture> t, id<MTLBuffer> out,
                           MTLSize grid, id<MTLBuffer> sync) {
    id<MTLCommandBuffer> cb = [c->q commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:p];
    [e setTexture:t atIndex:0];
    if (out) [e setBuffer:out offset:0 atIndex:0];
    [e dispatchThreads:grid threadsPerThreadgroup:grid.width > 8 ? MTLSizeMake(8, 8, 1) : MTLSizeMake(1, 1, 1)];
    [e endEncoding];
    if (sync) {
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b synchronizeResource:sync];
        [b endEncoding];
    }
    return (double)finish_cb(cb, "buftex") / 1e3;
}

static int cmd_buftex(ctx_t *c) {
    id<MTLComputePipelineState> one = pso(c, @"one_texel"), all = pso(c, @"all_texels"), wr = pso(c, @"write_texels");
    const NSUInteger side = 2048, bpr = side * 4u, len = bpr * side;
    const mem_mode_t modes[] = { M_SHARED, M_MANAGED, M_NOCOPY };
    int bad = 0;
    for (size_t m = 0; m < 3; ++m) {
        @autoreleasepool {
            const BOOL managed = modes[m] == M_MANAGED;
            id<MTLBuffer> b = make_buffer(c, modes[m], len);
            id<MTLBuffer> out = [c->dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
                                                                                         width:side height:side
                                                                                     mipmapped:NO];
            d.storageMode = b.storageMode;
            d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            id<MTLTexture> t = b ? [b newTextureWithDescriptor:d offset:0 bytesPerRow:bpr] : nil;
            if (!t || !out) { printf("buftex mode=%s unavailable=1\n", kModeName[modes[m]]); continue; }
            uint32_t *px = (uint32_t *)b.contents;
            int wrong = 0;
            uint64_t first[32], again[32], full[8];
            /* first: the CPU changed one texel in place. again: nothing changed. */
            for (uint32_t i = 0; i < 32; ++i) {
                @autoreleasepool {
                    px[7 * side + 5] = 1000u + i;
                    if (managed) [b didModifyRange:NSMakeRange((7 * side + 5) * 4u, 4)];
                    first[i] = (uint64_t)(texture_pass(c, one, t, out, MTLSizeMake(1, 1, 1), nil) * 1e3);
                    if (*(volatile uint32_t *)out.contents != 1000u + i) wrong |= 1;
                    again[i] = (uint64_t)(texture_pass(c, one, t, out, MTLSizeMake(1, 1, 1), nil) * 1e3);
                }
            }
            for (int i = 0; i < 8; ++i)
                full[i] = (uint64_t)(texture_pass(c, all, t, out, MTLSizeMake(side, side, 1), nil) * 1e3);
            /* GPU writes through the texture must show up in the buffer. */
            const double w_us = texture_pass(c, wr, t, nil, MTLSizeMake(side, side, 1), managed ? b : nil);
            for (NSUInteger y = 0; y < side; y += 511)
                for (NSUInteger x = 0; x < side; x += 509)
                    if (px[y * side + x] != (uint32_t)(y * 4096u + x + 1u)) wrong |= 2;
            printf("buftex mode=%s one_texel_after_cpu_write_us=%.1f one_texel_unchanged_us=%.1f "
                   "all_texels_us=%.1f gpu_write_us=%.1f data=%s\n",
                   kModeName[modes[m]], pct_us(first, 32, 50), pct_us(again, 32, 50), pct_us(full, 8, 50), w_us,
                   wrong ? "WRONG" : "ok");
            bad |= wrong;
        }
    }
    if (bad) fprintf(stderr, "buftex: wrong data (1 = GPU missed a CPU write, 2 = CPU missed a GPU write): %d\n", bad);
    return bad ? 1 : 0;
}

// ---- sync -------------------------------------------------------------------------------------

static int cmd_sync(ctx_t *c) {
    id<MTLBuffer> big = make_buffer(c, M_MANAGED, MIB(64));
    id<MTLBuffer> small = make_buffer(c, M_SHARED, KIB(4));
    if (!big || !small) return 2;
    uint64_t write[20], whole[20], range[20];
    for (uint32_t i = 0; i < 20; ++i) {
        for (int way = 0; way < 3; ++way) {
            @autoreleasepool {
                id<MTLCommandBuffer> cb = [c->q commandBuffer];
                id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
                [e fillBuffer:big range:NSMakeRange(MIB(32), KIB(4)) value:(uint8_t)(i + 1u)];
                if (way == 1) [e synchronizeResource:big];
                if (way == 2)
                    [e copyFromBuffer:big sourceOffset:MIB(32) toBuffer:small destinationOffset:0 size:KIB(4)];
                [e endEncoding];
                (way == 0 ? write : way == 1 ? whole : range)[i] = finish_cb(cb, "sync");
                const uint8_t *seen = way == 1 ? (const uint8_t *)big.contents + MIB(32)
                                               : (const uint8_t *)small.contents;
                if (way && *(volatile const uint8_t *)seen != (uint8_t)(i + 1u)) {
                    fprintf(stderr, "sync: stale data\n");
                    return 1;
                }
            }
        }
    }
    printf("sync buffer_mib=64 written_kib=4 write_only_us=%.1f synchronize_us=%.1f range_blit_us=%.1f\n",
           pct_us(write, 20, 50), pct_us(whole, 20, 50), pct_us(range, 20, 50));
    return 0;
}

// ---- pingpong ---------------------------------------------------------------------------------

static int cmd_pingpong(ctx_t *c) {
    id<MTLComputePipelineState> bump = pso(c, @"bump");
    const NSUInteger sizes[] = { KIB(4), MIB(1) }; /* below and above the 64 KiB placement limit */
    enum { N = 1000 };
    static uint64_t v[N];
    for (size_t s = 0; s < 2; ++s) {
        id<MTLBuffer> b = make_buffer(c, M_SHARED, sizes[s]);
        if (!b) return 2;
        *(volatile uint32_t *)b.contents = 0;
        for (uint32_t i = 0; i < N; ++i) {
            @autoreleasepool {
                const uint64_t t0 = now_ns();
                id<MTLCommandBuffer> cb = [c->q commandBuffer];
                id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
                [e setComputePipelineState:bump];
                [e setBuffer:b offset:0 atIndex:0];
                [e dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                [e endEncoding];
                finish_cb(cb, "pingpong");
                if (*(volatile uint32_t *)b.contents != i + 1u) {
                    fprintf(stderr, "pingpong: stale value at %u\n", i);
                    return 1;
                }
                v[i] = now_ns() - t0;
            }
        }
        const double p50 = pct_us(v, N, 50);
        printf("pingpong size_kib=%lu p50_us=%.1f p95_us=%.1f p99_us=%.1f\n", (unsigned long)(sizes[s] >> 10), p50,
               pct_us(v, N, 95), pct_us(v, N, 99));
    }
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        static const struct { const char *name; int (*fn)(ctx_t *); } cmds[] = {
            { "device", cmd_device }, { "cpu", cmd_cpu }, { "gpu", cmd_gpu }, { "nocopy", cmd_nocopy },
            { "weights", cmd_weights }, { "readback", cmd_readback }, { "buftex", cmd_buftex }, { "sync", cmd_sync },
            { "pingpong", cmd_pingpong },
        };
        const size_t ncmds = sizeof(cmds) / sizeof(cmds[0]);
        size_t i = 0;
        while (argc == 2 && i < ncmds && strcmp(cmds[i].name, argv[1]) != 0) ++i;
        if (argc != 2 || i == ncmds) {
            fprintf(stderr, "usage: %s device|cpu|gpu|nocopy|weights|readback|buftex|sync|pingpong\n", argv[0]);
            return 2;
        }
        setvbuf(stdout, NULL, _IOLBF, 0);
        ctx_t c = { .dev = open_device() };
        if (!c.dev) { fprintf(stderr, "no Metal device\n"); return 2; }
        NSError *err = nil;
        c.q = [c.dev newCommandQueue];
        c.lib = [c.dev newLibraryWithSource:kSource options:nil error:&err];
        if (!c.q || !c.lib) {
            fprintf(stderr, "setup failed: %s\n", err ? err.localizedDescription.UTF8String : "unknown");
            return 2;
        }
        return cmds[i].fn(&c);
    }
}
