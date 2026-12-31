/*
 * SPDX-License-Identifier: MIT
 * Live check that Managed uploads and synchronizeResource: run in order with the GPU work around them.
 * Build via: bash src/garnet-metal/tests/run-metal-test.sh --iokit --build-only test-managed-copies <out>
 * Runs every test, or the one named on the command line.
 * GARNET_METAL_BUNDLE names a candidate GarnetMetal binary, so no installation is needed.
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fails, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fails; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* Never falls back to the installed driver: a comparison would then compare it with itself. */
static id<MTLDevice> open_device(void) {
    const char *path = getenv("GARNET_METAL_BUNDLE");
    if (!path || !path[0]) return MTLCreateSystemDefaultDevice();
    if (!dlopen(path, RTLD_NOW | RTLD_LOCAL)) { fprintf(stderr, "dlopen: %s\n", dlerror()); return nil; }
    Class cls = NSClassFromString(@"GarnetDevice");
    Dl_info where;
    if (!cls || !dladdr((__bridge const void *)cls, &where) || strcmp(where.dli_fname, path) != 0) return nil;
    const io_service_t port = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("GarnetAccelerator"));
    if (!port) return nil;
    id raw = ((id (*)(Class, SEL))objc_msgSend)(cls, sel_registerName("alloc"));
    return ((id<MTLDevice> (*)(id, SEL, uint32_t))objc_msgSend)(raw, sel_registerName("initWithAcceleratorPort:"), port);
}

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void add_seed(device const uint *src [[buffer(0)]], device uint *dst [[buffer(1)]],\n"
     "                     constant uint &seed [[buffer(2)]], uint i [[thread_position_in_grid]]) {\n"
     "    dst[i] = src[i] + seed;\n"
     "}\n"
     "struct VOut { float4 pos [[position]]; };\n"
     "vertex VOut vs(uint v [[vertex_id]]) {\n"
     "    return { float4(v == 1 ? 3 : -1, v == 2 ? 3 : -1, 0, 1) };\n"
     "}\n"
     "fragment uint fs(VOut in [[stage_in]], device const uint *src [[buffer(0)]]) {\n"
     "    return src[uint(in.pos.y) * 256 + uint(in.pos.x)];\n"
     "}\n";

static id<MTLDevice> dev;
static id<MTLCommandQueue> q1, q2;
static id<MTLComputePipelineState> add;
static id<MTLRenderPipelineState> draw;

static id<MTLBuffer> buffer(NSUInteger bytes, MTLResourceOptions mode) { return [dev newBufferWithLength:bytes options:mode]; }

static void fill(id<MTLBuffer> b, NSUInteger first, NSUInteger count, uint32_t base) {
    uint32_t *p = (uint32_t *)b.contents;
    for (NSUInteger i = first; i < first + count; ++i) p[i] = base + (uint32_t)i;
    [b didModifyRange:NSMakeRange(first * 4, count * 4)];
}

static void dispatch_add(id<MTLCommandBuffer> cb, id<MTLBuffer> src, id<MTLBuffer> dst, uint32_t seed, NSUInteger count) {
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:add];
    [e setBuffer:src offset:0 atIndex:0];
    [e setBuffer:dst offset:0 atIndex:1];
    [e setBytes:&seed length:4 atIndex:2];
    [e dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [e endEncoding];
}

static void sync_to_cpu(id<MTLCommandBuffer> cb, id<MTLBuffer> b) {
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e synchronizeResource:b];
    [e endEncoding];
}

static BOOL finish(id<MTLCommandBuffer> cb) {
    [cb waitUntilCompleted];
    return cb.status == MTLCommandBufferStatusCompleted && !cb.error;
}

/* Index of the first element that is not base + i, or the end. Large Shared buffers live in VRAM, where CPU
 * reads are very slow, so only some elements of those are looked at. */
static NSUInteger mismatch(id<MTLBuffer> b, NSUInteger first, NSUInteger count, uint32_t base) {
    const volatile uint32_t *p = (const volatile uint32_t *)b.contents;
    const NSUInteger step = b.storageMode == MTLStorageModeShared ? 1021 : 1;
    for (NSUInteger i = first; i < first + count; i += step) if (p[i] != base + (uint32_t)i) return i;
    return p[first + count - 1] == base + (uint32_t)(first + count - 1) ? first + count : first + count - 1;
}

static void test_compute(void) {
    const NSUInteger sizes[] = {16384, 16387, 65536, 262144, 1048576, 2097155};
    for (NSUInteger s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        const NSUInteger n = sizes[s];
        id<MTLBuffer> src = buffer(n * 4, MTLResourceStorageModeManaged), dst = buffer(n * 4, MTLResourceStorageModeManaged);
        for (uint32_t round = 0; round < 40; ++round) {
            fill(src, 0, n, round * 1000);
            id<MTLCommandBuffer> cb = [q1 commandBuffer];
            dispatch_add(cb, src, dst, 7, n);
            sync_to_cpu(cb, dst);
            [cb commit];
            const BOOL ok = finish(cb);
            const NSUInteger at = mismatch(dst, 0, n, round * 1000 + 7);
            CHECK(ok && at == n, "compute n=%lu round=%u ok=%d first bad=%lu", (unsigned long)n, round, ok, (unsigned long)at);
            if (at != n) break;
        }
    }
}

/* Work on both sides of a synchronizeResource: in one command buffer, and later writes that follow it. */
static void test_order_in_command_buffer(void) {
    const NSUInteger n = 131072;
    id<MTLBuffer> a = buffer(n * 4, MTLResourceStorageModeManaged), b = buffer(n * 4, MTLResourceStorageModeManaged);
    for (uint32_t round = 0; round < 40; ++round) {
        fill(a, 0, n, round);
        id<MTLCommandBuffer> cb = [q1 commandBuffer];
        dispatch_add(cb, a, b, 1, n);
        sync_to_cpu(cb, b);
        dispatch_add(cb, b, a, 1, n);
        dispatch_add(cb, a, b, 1, n);
        sync_to_cpu(cb, a);
        sync_to_cpu(cb, b);
        [cb commit];
        const BOOL ok = finish(cb);
        CHECK(ok && mismatch(a, 0, n, round + 2) == n && mismatch(b, 0, n, round + 3) == n, "in-buffer order round=%u ok=%d", round, ok);
    }
}

/* A partial upload leaves the bytes around it, which only the GPU has written, alone. */
static void test_partial_upload(void) {
    const NSUInteger n = 524288, first = 131072, count = 100000;
    id<MTLBuffer> zero = buffer(n * 4, MTLResourceStorageModeManaged), b = buffer(n * 4, MTLResourceStorageModeManaged);
    id<MTLBuffer> out = buffer(n * 4, MTLResourceStorageModeShared);
    fill(zero, 0, n, 0);
    for (uint32_t round = 1; round < 30; ++round) {
        id<MTLCommandBuffer> cb = [q1 commandBuffer];
        dispatch_add(cb, zero, b, round, n);
        [cb commit];
        BOOL ok = finish(cb);
        fill(b, first, count, round * 5000);
        cb = [q1 commandBuffer];
        dispatch_add(cb, b, out, 0, n);
        [cb commit];
        ok = finish(cb) && ok;
        CHECK(ok && mismatch(out, 0, first, round) == first && mismatch(out, first, count, round * 5000) == first + count &&
                  mismatch(out, first + count, n - first - count, round) == n, "partial upload round=%u ok=%d", round, ok);
    }
}

/* Without GPU writes there is nothing to copy back, and CPU data must survive. */
static void test_sync_without_gpu_writes(void) {
    const NSUInteger n = 65536;
    id<MTLBuffer> b = buffer(n * 4, MTLResourceStorageModeManaged), out = buffer(n * 4, MTLResourceStorageModeShared);
    fill(b, 0, n, 11);
    id<MTLCommandBuffer> cb = [q1 commandBuffer];
    dispatch_add(cb, b, out, 0, n);
    [cb commit];
    BOOL ok = finish(cb);
    fill(b, 0, n, 99);
    cb = [q1 commandBuffer];
    sync_to_cpu(cb, b);
    [cb commit];
    ok = finish(cb) && ok;
    CHECK(ok && mismatch(b, 0, n, 99) == n, "CPU data after a sync without GPU writes");
}

static void test_render(void) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:256 height:256 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
    id<MTLBuffer> src = buffer(256 * 256 * 4, MTLResourceStorageModeManaged), out = buffer(256 * 256 * 4, MTLResourceStorageModeManaged);
    for (uint32_t round = 0; round < 40; ++round) {
        fill(src, 0, 65536, round * 77);
        id<MTLCommandBuffer> cb = [q1 commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:draw];
        [e setFragmentBuffer:src offset:0 atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e endEncoding];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(256, 256, 1)
                     toBuffer:out destinationOffset:0 destinationBytesPerRow:1024 destinationBytesPerImage:1024 * 256];
        [blit synchronizeResource:out];
        [blit endEncoding];
        [cb commit];
        const BOOL ok = finish(cb);
        const NSUInteger at = mismatch(out, 0, 65536, round * 77);
        CHECK(ok && at == 65536, "render round=%u ok=%d first bad=%lu", round, ok, (unsigned long)at);
        if (at != 65536) break;
    }
}

/* Two queues start using one freshly written buffer at the same time. */
static void test_two_queues(void) {
    const NSUInteger n = 1048576;
    id<MTLBuffer> src = buffer(n * 4, MTLResourceStorageModeManaged);
    id<MTLBuffer> outs[2] = {buffer(n * 4, MTLResourceStorageModeShared), buffer(n * 4, MTLResourceStorageModeShared)};
    id<MTLBuffer> o0 = outs[0], o1 = outs[1];
    for (uint32_t round = 0; round < 60; ++round) {
        fill(src, 0, n, round * 3000);
        __block BOOL ok0 = NO, ok1 = NO;
        dispatch_apply(2, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) {
            id<MTLCommandBuffer> cb = [(i ? q2 : q1) commandBuffer];
            dispatch_add(cb, src, i ? o1 : o0, (uint32_t)i, n);
            [cb commit];
            if (i) ok1 = finish(cb); else ok0 = finish(cb);
        });
        const NSUInteger at0 = mismatch(o0, 0, n, round * 3000), at1 = mismatch(o1, 0, n, round * 3000 + 1);
        CHECK(ok0 && ok1 && at0 == n && at1 == n, "two queues round=%u ok=%d/%d bad=%lu/%lu off by %d/%d", round, ok0, ok1,
              (unsigned long)at0, (unsigned long)at1,
              at0 < n ? (int)(((const uint32_t *)o0.contents)[at0] - round * 3000 - (uint32_t)at0) : 0,
              at1 < n ? (int)(((const uint32_t *)o1.contents)[at1] - round * 3000 - 1 - (uint32_t)at1) : 0);
    }
}

/* One queue writes, the other reads the result back after an event. */
static void test_event_between_queues(void) {
    const NSUInteger n = 262144;
    id<MTLEvent> ev = [dev newEvent];
    id<MTLBuffer> src = buffer(n * 4, MTLResourceStorageModeManaged), dst = buffer(n * 4, MTLResourceStorageModeManaged);
    for (uint32_t round = 1; round < 40; ++round) {
        fill(src, 0, n, round);
        id<MTLCommandBuffer> w = [q1 commandBuffer];
        dispatch_add(w, src, dst, 5, n);
        [w encodeSignalEvent:ev value:round];
        [w commit];
        id<MTLCommandBuffer> r = [q2 commandBuffer];
        [r encodeWaitForEvent:ev value:round];
        sync_to_cpu(r, dst);
        [r commit];
        const BOOL ok = finish(r) && finish(w);
        CHECK(ok && mismatch(dst, 0, n, round + 5) == n, "event between queues round=%u ok=%d", round, ok);
    }
}

/* q1 has committed its synchronizeResource: but waits, so the one on q2 is what the CPU reads first. */
static void test_sync_behind_wait(void) {
    const NSUInteger n = 262144;
    id<MTLSharedEvent> ev = [dev newSharedEvent];
    id<MTLBuffer> src = buffer(n * 4, MTLResourceStorageModeManaged), dst = buffer(n * 4, MTLResourceStorageModeManaged);
    for (uint32_t round = 1; round < 40; ++round) {
        fill(src, 0, n, round * 100);
        id<MTLCommandBuffer> w = [q2 commandBuffer];
        dispatch_add(w, src, dst, 1, n);
        [w commit];
        [w waitUntilScheduled];
        id<MTLCommandBuffer> a = [q1 commandBuffer];
        [a encodeWaitForEvent:ev value:round];
        sync_to_cpu(a, dst);
        [a commit];
        usleep(2000);
        id<MTLCommandBuffer> b = [q2 commandBuffer];
        sync_to_cpu(b, dst);
        [b commit];
        const BOOL ok = finish(b) && finish(w);
        const NSUInteger at = mismatch(dst, 0, n, round * 100 + 1);
        ev.signaledValue = round;
        CHECK(ok && at == n && finish(a), "sync behind a wait round=%u ok=%d first bad=%lu", round, ok, (unsigned long)at);
    }
}

/* q1 owns the upload but cannot run before q2, which reads the same buffer. */
static void test_queues_wait_for_each_other(void) {
    const NSUInteger n = 262144;
    id<MTLSharedEvent> ev = [dev newSharedEvent];
    id<MTLBuffer> src = buffer(n * 4, MTLResourceStorageModeManaged);
    id<MTLBuffer> o1 = buffer(n * 4, MTLResourceStorageModeShared), o2 = buffer(n * 4, MTLResourceStorageModeShared);
    for (uint32_t round = 1; round < 40; ++round) {
        fill(src, 0, n, round * 100);
        id<MTLCommandBuffer> a = [q1 commandBuffer];
        [a encodeWaitForEvent:ev value:round];
        dispatch_add(a, src, o1, 1, n);
        [a commit];
        id<MTLCommandBuffer> b = [q2 commandBuffer];
        dispatch_add(b, src, o2, 2, n);
        [b encodeSignalEvent:ev value:round];
        [b commit];
        const BOOL ok = finish(b) && finish(a);
        CHECK(ok && mismatch(o1, 0, n, round * 100 + 1) == n && mismatch(o2, 0, n, round * 100 + 2) == n,
              "queues that wait for each other round=%u ok=%d", round, ok);
    }
}

/* The second queue uploads newer ranges, small or large, while the first upload may still run. */
static void test_newer_upload_from_other_queue(void) {
    const NSUInteger n = 4194304, part[2] = {256, 1048576};
    id<MTLBuffer> src = buffer(n * 4, MTLResourceStorageModeManaged);
    id<MTLBuffer> o1 = buffer(n * 4, MTLResourceStorageModePrivate), o2 = buffer(n * 4, MTLResourceStorageModeShared);
    for (uint32_t round = 0; round < 40; ++round) {
        const NSUInteger m = part[round & 1], at = (n - m) / 2;
        fill(src, 0, n, round * 1000);
        id<MTLCommandBuffer> a = [q1 commandBuffer];
        dispatch_add(a, src, o1, 0, n);
        [a commit];
        fill(src, at, m, round * 1000 + 500);
        id<MTLCommandBuffer> b = [(round % 4 < 2 ? q2 : q1) commandBuffer];
        dispatch_add(b, src, o2, 0, n);
        [b commit];
        const BOOL ok = finish(b) && finish(a);
        const NSUInteger bad = mismatch(o2, at, m, round * 1000 + 500), rest = mismatch(o2, 0, at, round * 1000);
        CHECK(ok && bad == at + m && rest == at, "newer upload round=%u ok=%d bad=%lu/%lu", round, ok,
              (unsigned long)bad, (unsigned long)rest);
    }
}

/* Large blits and dispatches that depend on each other, committed much faster than the GPU runs them. */
static void test_long_chain(void) {
    enum { kDepth = 24 };
    const NSUInteger n = 524288;
    id<MTLBuffer> src = buffer(n * 4, MTLResourceStorageModeShared), a = buffer(n * 4, MTLResourceStorageModePrivate);
    id<MTLBuffer> b = buffer(n * 4, MTLResourceStorageModePrivate), out = buffer(n * 4, MTLResourceStorageModeShared);
    fill(src, 0, n, 0);
    for (int round = 0; round < 8; ++round) {
        NSMutableArray<id<MTLCommandBuffer>> *all = [NSMutableArray array];
        for (int i = 0; i < kDepth; ++i) {
            id<MTLCommandBuffer> cb = [q1 commandBuffer];
            id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
            [e copyFromBuffer:(i ? b : src) sourceOffset:0 toBuffer:a destinationOffset:0 size:n * 4];
            [e endEncoding];
            dispatch_add(cb, a, b, 1, n);
            if (i == kDepth - 1) {
                e = [cb blitCommandEncoder];
                [e copyFromBuffer:b sourceOffset:0 toBuffer:out destinationOffset:0 size:n * 4];
                [e endEncoding];
            }
            [cb commit];
            [all addObject:cb];
        }
        for (id<MTLCommandBuffer> cb in all)
            CHECK(finish(cb), "chain round=%d: %s", round, cb.error.localizedDescription.UTF8String ?: "not completed");
        const NSUInteger at = mismatch(out, 0, n, kDepth);
        CHECK(at == n, "chain round=%d first bad=%lu", round, (unsigned long)at);
    }
}

/* Every command buffer waits, so that no driver can merge several uploads into one. */
/* Metal clears a new buffer, also when its memory was used before. CPU and GPU see the zeros. */
static void test_new_buffer_is_clear(void) {
    const MTLResourceOptions modes[] = {MTLResourceStorageModeShared, MTLResourceStorageModeManaged,
                                        MTLResourceStorageModePrivate,
                                        MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined};
    const NSUInteger sizes[] = {4096, 64 << 10, 1 << 20};
    for (int m = 0; m < 4; ++m) for (int k = 0; k < 3; ++k) {
        const NSUInteger bytes = sizes[k];
        for (int round = 0; round < 8; ++round) @autoreleasepool {
            id<MTLBuffer> used = buffer(bytes, modes[m]);
            id<MTLCommandBuffer> cb = [q1 commandBuffer];
            id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
            [e fillBuffer:used range:NSMakeRange(0, bytes) value:0xAB];
            [e endEncoding];
            [cb commit];
            CHECK(finish(cb), "fill failed");
        }
        for (int round = 0; round < 8; ++round) @autoreleasepool {
            id<MTLBuffer> fresh = buffer(bytes, modes[m]), copy = buffer(bytes, MTLResourceStorageModeShared);
            const uint32_t *cpu = m == 2 ? NULL : fresh.contents;
            NSUInteger bad = 0;
            for (NSUInteger i = 0; cpu && i < bytes / 4; i += 61) bad += cpu[i] != 0;
            id<MTLCommandBuffer> cb = [q1 commandBuffer];
            id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
            [e copyFromBuffer:fresh sourceOffset:0 toBuffer:copy destinationOffset:0 size:bytes];
            [e endEncoding];
            [cb commit];
            CHECK(finish(cb), "copy failed");
            const uint32_t *gpu = copy.contents;
            NSUInteger badGpu = 0;
            for (NSUInteger i = 0; i < bytes / 4; i += 61) badGpu += gpu[i] != 0;
            CHECK(bad == 0 && badGpu == 0, "mode %d size %lu: %lu words (CPU) and %lu (GPU) hold old data",
                  m, (unsigned long)bytes, (unsigned long)bad, (unsigned long)badGpu);
        }
    }
}

static void bench(void) {
    for (NSUInteger n = 65536; n <= 4194304; n *= 8) {
        id<MTLBuffer> src = buffer(n * 4, MTLResourceStorageModeManaged), dst = buffer(n * 4, MTLResourceStorageModeManaged);
        fill(src, 0, n, 0);
        double best = 1e9;
        for (int rep = 0; rep < 5; ++rep) {
            const CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
            for (int i = 0; i < 40; ++i) {
                @autoreleasepool {
                    [src didModifyRange:NSMakeRange(0, n * 4)];
                    id<MTLCommandBuffer> cb = [q1 commandBuffer];
                    dispatch_add(cb, src, dst, (uint32_t)i, n);
                    sync_to_cpu(cb, dst);
                    [cb commit];
                    if (!finish(cb)) {
                        CHECK(false, "bench n=%lu: %s", (unsigned long)n, cb.error.localizedDescription.UTF8String ?: "");
                        return;
                    }
                }
            }
            best = MIN(best, (CFAbsoluteTimeGetCurrent() - t0) / 40 * 1e6);
            CHECK(mismatch(dst, 0, n, 39) == n, "bench n=%lu rep=%d: wrong data", (unsigned long)n, rep);
        }
        printf("bench upload+dispatch+sync %8lu KiB: %8.1f us per command buffer\n", (unsigned long)(n / 256), best);
    }
}

static id<MTLBuffer> shared_ones(NSUInteger n) {
    id<MTLBuffer> b = buffer(n * 4, MTLResourceStorageModeShared);
    fill(b, 0, n, 0);
    return b;
}

static NSUInteger full_mismatch(const uint32_t *p, NSUInteger n, uint32_t base) {
    for (NSUInteger i = 0; i < n; ++i) if (p[i] != base + (uint32_t)i) return i;
    return n;
}

/* The CPU pointer of a Shared buffer is first taken after a shader wrote it: its memory may move, its GPU
 * address and its contents may not change. */
static void test_shared_first_read(void) {
    const NSUInteger sizes[] = {16384, 16387, 262144, 4194304};
    for (NSUInteger s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        const NSUInteger n = sizes[s];
        id<MTLBuffer> src = shared_ones(n), dst = buffer(n * 4, MTLResourceStorageModeShared);
        const uint64_t before = dst.gpuAddress;
        id<MTLCommandBuffer> cb = [q1 commandBuffer];
        dispatch_add(cb, src, dst, 3, n);
        [cb commit];
        CHECK(finish(cb), "shared %lu: %s", n, cb.error.description.UTF8String);
        const CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
        const uint32_t *p = (const uint32_t *)dst.contents;
        const NSUInteger bad = full_mismatch(p, n, 3);
        const double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1e3;
        CHECK(bad == n, "shared %lu: element %lu is %u", n, bad, p[bad < n ? bad : 0]);
        CHECK(n < 4194304 || ms < 200.0, "shared: reading 16 MiB took %.0f ms", ms);
        if (n == 4194304) printf("  first read of 16 MiB: %.1f ms\n", ms);
        CHECK(dst.gpuAddress == before, "shared %lu: the GPU address changed", n);
        /* Both directions still work through the pointer the program now holds. */
        for (uint32_t round = 0; round < 20; ++round) {
            cb = [q1 commandBuffer];
            dispatch_add(cb, src, dst, 100 + round, n);
            [cb commit];
            CHECK(finish(cb) && dst.contents == p && p[n - 1] == 100 + round + (uint32_t)(n - 1) && p[0] == 100 + round,
                  "shared %lu: round %u is not visible", n, round);
            ((uint32_t *)p)[1] = round;
            cb = [q2 commandBuffer];
            id<MTLBuffer> out = buffer(4096, MTLResourceStorageModeShared);
            dispatch_add(cb, dst, out, 1, 64);
            [cb commit];
            CHECK(finish(cb) && ((const uint32_t *)out.contents)[1] == round + 1, "shared %lu: CPU write %u is lost", n, round);
        }
    }
}

/* Another part of the buffer is still being written when the pointer is taken. */
static void test_shared_read_while_busy(void) {
    const NSUInteger n = 1048576;
    for (uint32_t round = 0; round < 40; ++round) {
        id<MTLBuffer> src = shared_ones(n), dst = buffer(n * 4, MTLResourceStorageModeShared);
        id<MTLCommandBuffer> first = [q1 commandBuffer], last = nil;
        dispatch_add(first, src, dst, round, n / 2);
        [first commit];
        if (round & 1u) [first waitUntilCompleted];
        for (uint32_t i = 0; i < 6; ++i) {
            last = [q2 commandBuffer];
            dispatch_add(last, src, dst, round, n);
            [last commit];
        }
        const uint32_t *seen[4];
        const uint32_t **out = seen;
        dispatch_apply(4, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) { out[i] = (const uint32_t *)dst.contents; });
        CHECK(seen[0] == seen[1] && seen[1] == seen[2] && seen[2] == seen[3], "shared busy: threads saw different pointers");
        [first waitUntilCompleted];
        CHECK(finish(last), "shared busy: %s", last.error.description.UTF8String);
        for (NSUInteger i = 0; i < n; i += 9973)
            if (seen[0][i] != round + (uint32_t)i) { CHECK(0, "shared busy: round %u element %lu is %u", round, i, seen[0][i]); break; }
        ++g_checks;
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        dev = open_device();
        if (!dev) { fprintf(stderr, "no device\n"); return 2; }
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&err];
        q1 = [dev newCommandQueue];
        q2 = [dev newCommandQueue];
        add = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"add_seed"] error:&err] : nil;
        MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
        rd.vertexFunction = [lib newFunctionWithName:@"vs"];
        rd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        rd.colorAttachments[0].pixelFormat = MTLPixelFormatR32Uint;
        draw = lib ? [dev newRenderPipelineStateWithDescriptor:rd error:&err] : nil;
        if (!add || !draw || !q1 || !q2) { fprintf(stderr, "setup: %s\n", err.description.UTF8String); return 2; }
        const struct { const char *name; void (*run)(void); } tests[] = {
            {"compute", test_compute}, {"order", test_order_in_command_buffer}, {"partial", test_partial_upload},
            {"unwritten", test_sync_without_gpu_writes}, {"render", test_render}, {"queues", test_two_queues},
            {"event", test_event_between_queues}, {"mutual", test_queues_wait_for_each_other}, {"behind", test_sync_behind_wait},
            {"newer", test_newer_upload_from_other_queue}, {"chain", test_long_chain}, {"clear", test_new_buffer_is_clear},
            {"shared", test_shared_first_read}, {"busy", test_shared_read_while_busy}, {"bench", bench},
        };
        for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
            if (argc > 1 && strcmp(argv[1], tests[i].name) != 0) continue;
            const CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
            tests[i].run();
            printf("%s: %.2f s\n", tests[i].name, CFAbsoluteTimeGetCurrent() - t0);
        }
        printf("test-managed-copies: %d checks, %d failed\n", g_checks, g_fails);
        return g_fails ? 1 : 0;
    }
}
