/* IOSurface contents must stay coherent between CPU, GPU and another process. */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <spawn.h>
#include <sys/wait.h>

#define CHECK(x, msg) do { if (!(x)) { printf("FAIL %s: %s\n", msg, #x); exit(1); } } while (0)

static double msSince(uint64_t t0) {
    mach_timebase_info_data_t t; mach_timebase_info(&t);
    return (double)(mach_absolute_time() - t0) * t.numer / t.denom / 1e6;
}

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static id<MTLComputePipelineState> fillPso, readPso;

static NSString *const kSrc = @"#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "kernel void fill(texture2d<uint, access::write> t [[texture(0)]], constant uint &seed [[buffer(0)]],\n"
    "                 uint2 p [[thread_position_in_grid]]) {\n"
    "  uint v = (p.x + p.y * 7 + seed) & 255; t.write(uint4(v, (v + 1) & 255, seed & 255, 255), p); }\n"
    "kernel void copyout(texture2d<uint, access::read> t [[texture(0)]], device uint *o [[buffer(0)]],\n"
    "                    uint2 p [[thread_position_in_grid]]) {\n"
    "  uint4 c = t.read(p); o[p.y * t.get_width() + p.x] = c.x | c.y << 8 | c.z << 16 | c.w << 24; }\n";

static void setup(const char *bundle) {
    CHECK([[NSBundle bundleWithPath:@(bundle)] load], "bundle");
    dev = [[NSClassFromString(@"GarnetDevice") alloc] init];
    if ([(id)dev respondsToSelector:sel_registerName("initLimits")])
        ((void (*)(id, SEL))objc_msgSend)(dev, sel_registerName("initLimits"));
    CHECK(dev, "device");
    queue = [dev newCommandQueue];
    NSError *error = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kSrc options:nil error:&error];
    CHECK(lib, "library");
    fillPso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fill"] error:&error];
    readPso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"copyout"] error:&error];
    CHECK(fillPso && readPso, "pipelines");
}

/* The pixel both `fill` and the CPU writer produce; bytes are R,G,B,A of an RGBA8Uint view. */
static uint32_t pixel(uint32_t x, uint32_t y, uint32_t seed) {
    uint32_t v = (x + y * 7 + seed) & 255;
    return v | ((v + 1) & 255) << 8 | (seed & 255) << 16 | 255u << 24;
}

static id<MTLTexture> firstWrap;

static id<MTLTexture> wrap(IOSurfaceRef s) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Uint
                                     width:IOSurfaceGetWidth(s) height:IOSurfaceGetHeight(s)
                                 mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
    d.storageMode = MTLStorageModeShared;
    /* A driver may import a surface only once it has been seen twice. */
    id<MTLTexture> first = [dev newTextureWithDescriptor:d iosurface:s plane:0];
    CHECK(first, "first texture");
    id<MTLTexture> t = [dev newTextureWithDescriptor:d iosurface:s plane:0];
    CHECK(t, "texture");
    firstWrap = first;
    return t;
}

static void run(id<MTLComputePipelineState> pso, id<MTLTexture> t, id<MTLBuffer> out, uint32_t seed) {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:pso];
    [e setTexture:t atIndex:0];
    if (out) [e setBuffer:out offset:0 atIndex:0];
    else [e setBytes:&seed length:4 atIndex:0];
    [e dispatchThreads:MTLSizeMake(t.width, t.height, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted, "command buffer");
}

static void cpuWrite(IOSurfaceRef s, uint32_t seed) {
    CHECK(IOSurfaceLock(s, 0, NULL) == 0, "lock");
    uint8_t *base = IOSurfaceGetBaseAddress(s);
    size_t stride = IOSurfaceGetBytesPerRow(s);
    for (uint32_t y = 0; y < IOSurfaceGetHeight(s); ++y)
        for (uint32_t x = 0; x < IOSurfaceGetWidth(s); ++x)
            ((uint32_t *)(base + y * stride))[x] = pixel(x, y, seed);
    IOSurfaceUnlock(s, 0, NULL);
}

static void cpuExpect(IOSurfaceRef s, uint32_t seed, const char *what) {
    CHECK(IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL) == 0, "lock");
    const uint8_t *base = IOSurfaceGetBaseAddress(s);
    size_t stride = IOSurfaceGetBytesPerRow(s), bad = 0;
    for (uint32_t y = 0; y < IOSurfaceGetHeight(s); ++y)
        for (uint32_t x = 0; x < IOSurfaceGetWidth(s); ++x)
            bad += ((const uint32_t *)(base + y * stride))[x] != pixel(x, y, seed);
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
    if (bad) printf("FAIL %s: %zu wrong pixels\n", what, bad), exit(1);
    printf("ok %s\n", what);
}

static void gpuExpect(id<MTLTexture> t, uint32_t seed, const char *what) {
    id<MTLBuffer> out = [dev newBufferWithLength:t.width * t.height * 4
                                         options:MTLResourceStorageModeShared];
    run(readPso, t, out, 0);
    size_t bad = 0;
    for (uint32_t y = 0; y < t.height; ++y)
        for (uint32_t x = 0; x < t.width; ++x)
            bad += ((uint32_t *)out.contents)[y * t.width + x] != pixel(x, y, seed);
    if (bad) printf("FAIL %s: %zu wrong pixels\n", what, bad), exit(1);
    printf("ok %s\n", what);
}

static IOSurfaceRef surface(uint32_t w, uint32_t h) {
    return IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h), (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA'), @"IOSurfaceIsGlobal": @YES});
}

static int child(uint32_t sid) {
    IOSurfaceRef s = IOSurfaceLookup(sid);
    CHECK(s, "lookup in second process");
    cpuExpect(s, 41, "other process reads GPU writes with the CPU");
    id<MTLTexture> t = wrap(s);
    gpuExpect(t, 41, "other process reads GPU writes with the GPU");
    cpuWrite(s, 42);
    return 0;
}

static void spawnChild(const char *self, const char *bundle, uint32_t sid) {
    char id[16];
    snprintf(id, sizeof(id), "%u", sid);
    char *args[] = {(char *)self, (char *)bundle, "child", id, NULL};
    extern char **environ;
    pid_t pid;
    int status = 0;
    fflush(stdout);
    CHECK(posix_spawn(&pid, self, NULL, NULL, args, environ) == 0, "spawn");
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status), "second process");
}

/* A texture over a buffer whose rows are not aligned for the GPU keeps a copy of them. Draws that
 * sample it must see what the CPU and the GPU wrote last, in every submission. */
static void bufferRows(void) {
    enum { W = 100, H = 40, ROW = 464 };
    NSError *error = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
        "vertex float4 v(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }\n"
        "fragment uint4 f(float4 p [[position]], texture2d<uint> t [[texture(0)]]) { return t.read(uint2(p.xy)); }\n"
        options:nil error:&error];
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"v"];
    pd.fragmentFunction = [lib newFunctionWithName:@"f"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Uint;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&error];
    CHECK(pso, "buffer rows pipeline");
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Uint
                                                                                 width:W height:H mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLBuffer> rows = [dev newBufferWithLength:ROW * H options:MTLResourceStorageModeShared];
    id<MTLTexture> src = [rows newTextureWithDescriptor:d offset:0 bytesPerRow:ROW];
    CHECK(src, "buffer rows texture");
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> targets[2] = {[dev newTextureWithDescriptor:d], [dev newTextureWithDescriptor:d]};
    id<MTLBuffer> out = [dev newBufferWithLength:512 * H * 2 options:MTLResourceStorageModeShared];
    for (uint32_t step = 0; step < 6; ++step) {
        const uint32_t seed = 20 + step * 3;
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x)
                ((uint32_t *)((uint8_t *)rows.contents + y * ROW))[x] = pixel(x, y, seed);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int pass = 0; pass < 2; ++pass) {
            if (pass == 1 && step % 2) { /* the GPU writes the rows between the passes */
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                const uint32_t next = seed + 1;
                [ce setComputePipelineState:fillPso];
                [ce setTexture:src atIndex:0];
                [ce setBytes:&next length:4 atIndex:0];
                [ce dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                [ce endEncoding];
            }
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = targets[pass];
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso];
            [re setFragmentTexture:src atIndex:0];
            for (int n = 0; n < 3; ++n) [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding];
        }
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        for (int pass = 0; pass < 2; ++pass)
            [be copyFromTexture:targets[pass] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                     sourceSize:MTLSizeMake(W, H, 1) toBuffer:out destinationOffset:512 * H * pass
         destinationBytesPerRow:512 destinationBytesPerImage:512 * H];
        [be endEncoding];
        SEL submit = sel_registerName("commitAndWaitUntilSubmitted");
        if (step >= 2 && [(id)cb respondsToSelector:submit]) ((BOOL (*)(id, SEL))objc_msgSend)(cb, submit);
        else [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "buffer rows command buffer");
        for (int pass = 0; pass < 2; ++pass) {
            const uint32_t want = seed + (pass == 1 && step % 2 ? 1 : 0);
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x)
                    CHECK(((uint32_t *)((uint8_t *)out.contents + 512 * (H * pass + y)))[x] == pixel(x, y, want),
                          pass ? "second pass sees the latest rows" : "first pass sees the CPU rows");
        }
    }
    printf("ok buffer rows\n");
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        setbuf(stdout, NULL);
        setup(argv[1]);
        if (argc == 4) return child((uint32_t)strtoul(argv[3], NULL, 10));
        bufferRows();

        /* 1000 is not a multiple of 64, so the row pitch is not the obvious one. */
        IOSurfaceRef s = surface(1000, 600);
        cpuWrite(s, 1);
        id<MTLTexture> t = wrap(s);
        BOOL (*direct)(id, SEL) = (BOOL (*)(id, SEL))objc_msgSend;
        SEL sel = sel_registerName("gmIsIoAccelVram");
        printf("zerocopy=%d\n", [(id)t respondsToSelector:sel] ? direct((id)t, sel) : 0);
        gpuExpect(t, 1, "GPU reads CPU writes");
        cpuWrite(s, 2);
        gpuExpect(t, 2, "GPU reads a later CPU write");
        run(fillPso, t, nil, 3);
        cpuExpect(s, 3, "CPU reads GPU writes");
        cpuWrite(s, 4);
        gpuExpect(t, 4, "CPU write after a GPU write");
        run(fillPso, t, nil, 5);
        gpuExpect(t, 5, "GPU reads GPU writes");

        /* Both textures over one surface stay in step, however each of them reaches it. */
        id<MTLTexture> other = firstWrap;
        run(fillPso, t, nil, 11);
        gpuExpect(other, 11, "a second texture reads writes through the first");
        run(fillPso, other, nil, 12);
        gpuExpect(t, 12, "and the other way around");
        run(fillPso, t, nil, 13);
        gpuExpect(other, 13, "again after both were used");

        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = t;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(10, 20, 30, 40);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        uint32_t got = 0;
        [t getBytes:&got bytesPerRow:4000 fromRegion:MTLRegionMake2D(999, 599, 1, 1) mipmapLevel:0];
        if (got != 0x281e140a) printf("getBytes returned %08x\n", got);
        CHECK(got == 0x281e140a, "getBytes after a render pass");
        IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
        got = *(uint32_t *)((uint8_t *)IOSurfaceGetBaseAddress(s) + 599 * IOSurfaceGetBytesPerRow(s) + 999 * 4);
        IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
        CHECK(got == 0x281e140a, "CPU reads a render pass");
        printf("ok render pass\n");

        const uint32_t marker = 0x55667788;
        [t replaceRegion:MTLRegionMake2D(5, 7, 1, 1) mipmapLevel:0 withBytes:&marker bytesPerRow:4];
        IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
        got = *(uint32_t *)((uint8_t *)IOSurfaceGetBaseAddress(s) + 7 * IOSurfaceGetBytesPerRow(s) + 5 * 4);
        IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
        CHECK(got == marker, "CPU reads replaceRegion");
        id<MTLBuffer> one = [dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
        cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(5, 7, 0)
                   sourceSize:MTLSizeMake(1, 1, 1) toBuffer:one destinationOffset:0
       destinationBytesPerRow:4 destinationBytesPerImage:4];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(*(uint32_t *)one.contents == marker, "GPU reads replaceRegion");
        printf("ok replaceRegion\n");

        run(fillPso, t, nil, 41);
        spawnChild(argv[0], argv[1], IOSurfaceGetID(s));
        gpuExpect(t, 42, "GPU reads the other process's CPU write");

        IOSurfaceRef big = surface(3840, 2160);
        cpuWrite(big, 9);
        id<MTLTexture> bt = wrap(big);
        printf("zerocopy4k=%d\n", [(id)bt respondsToSelector:sel] ? direct((id)bt, sel) : 0);
        id<MTLBuffer> out = [dev newBufferWithLength:3840 * 2160 * 4 options:MTLResourceStorageModeShared];
        const int frames = 30;
        double upload = 0, gpu = 0, readback = 0;
        for (int i = 0; i < frames; ++i) {
            IOSurfaceLock(big, 0, NULL);
            memset(IOSurfaceGetBaseAddress(big), i, IOSurfaceGetAllocSize(big));
            IOSurfaceUnlock(big, 0, NULL);
            uint64_t t0 = mach_absolute_time();
            run(readPso, bt, out, 0);
            upload += msSince(t0);
            CHECK(((uint32_t *)out.contents)[1234567] == 0x01010101u * (uint32_t)i, "frame data");
            t0 = mach_absolute_time();
            run(fillPso, bt, nil, (uint32_t)i);
            gpu += msSince(t0);
            t0 = mach_absolute_time();
            IOSurfaceLock(big, kIOSurfaceLockReadOnly, NULL);
            volatile uint32_t sum = 0;
            for (uint32_t y = 0; y < 2160; ++y)
                sum += *(uint32_t *)((uint8_t *)IOSurfaceGetBaseAddress(big) +
                                     y * IOSurfaceGetBytesPerRow(big));
            IOSurfaceUnlock(big, kIOSurfaceLockReadOnly, NULL);
            readback += msSince(t0);
        }
        cpuExpect(big, frames - 1, "4K contents after the loop");
        printf("4K ms per frame: gpu_read_after_cpu_write=%.2f gpu_write=%.2f cpu_read_lock=%.2f\n",
               upload / frames, gpu / frames, readback / frames);

        /* Two planes, as video frames have. */
        IOSurfaceRef nv = IOSurfaceCreate((__bridge CFDictionaryRef)@{
            (id)kIOSurfaceWidth: @640, (id)kIOSurfaceHeight: @360,
            (id)kIOSurfacePixelFormat: @((uint32_t)'420v'),
            (id)kIOSurfacePlaneInfo: @[
                @{(id)kIOSurfacePlaneWidth: @640, (id)kIOSurfacePlaneHeight: @360,
                  (id)kIOSurfacePlaneBytesPerElement: @1, (id)kIOSurfacePlaneBytesPerRow: @768,
                  (id)kIOSurfacePlaneOffset: @0},
                @{(id)kIOSurfacePlaneWidth: @320, (id)kIOSurfacePlaneHeight: @180,
                  (id)kIOSurfacePlaneBytesPerElement: @2, (id)kIOSurfacePlaneBytesPerRow: @768,
                  (id)kIOSurfacePlaneOffset: @(768 * 360)}],
            (id)kIOSurfaceAllocSize: @(768 * 540)});
        CHECK(nv, "two-plane surface");
        for (int round = 0; round < 2; ++round) {
            IOSurfaceLock(nv, 0, NULL);
            memset(IOSurfaceGetBaseAddressOfPlane(nv, 0), 50 + round, 768 * 360);
            memset(IOSurfaceGetBaseAddressOfPlane(nv, 1), 90 + round, 768 * 180);
            IOSurfaceUnlock(nv, 0, NULL);
            for (NSUInteger plane = 0; plane < 2; ++plane) {
                MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
                    plane ? MTLPixelFormatRG8Uint : MTLPixelFormatR8Uint
                    width:plane ? 320 : 640 height:plane ? 180 : 360 mipmapped:NO];
                id<MTLTexture> p = [dev newTextureWithDescriptor:d iosurface:nv plane:plane];
                CHECK(p, "plane texture");
                uint8_t px[2] = {0};
                id<MTLBuffer> out = [dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> c = [queue commandBuffer];
                id<MTLBlitCommandEncoder> b = [c blitCommandEncoder];
                [b copyFromTexture:p sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(17, 9, 0)
                        sourceSize:MTLSizeMake(1, 1, 1) toBuffer:out destinationOffset:0
            destinationBytesPerRow:plane + 1 destinationBytesPerImage:plane + 1];
                [b endEncoding];
                [c commit];
                [c waitUntilCompleted];
                memcpy(px, out.contents, plane + 1);
                CHECK(px[0] == (plane ? 90 : 50) + round, "plane contents");
            }
        }
        printf("ok two planes\n");

        /* A process can hold a surface it may only read. It can be sampled; a write must fail instead of
         * faulting the GPU. */
        const mach_vm_address_t nvBase = (mach_vm_address_t)IOSurfaceGetBaseAddress(nv);
        memory_object_size_t nvSize = IOSurfaceGetAllocSize(nv);
        mach_port_t nvEntry = MACH_PORT_NULL;
        CHECK(mach_make_memory_entry_64(mach_task_self(), &nvSize, nvBase, VM_PROT_READ, &nvEntry, 0) == 0,
              "read-only entry");
        mach_vm_address_t nvAt = nvBase;
        CHECK(mach_vm_map(mach_task_self(), &nvAt, nvSize, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, nvEntry, 0,
                          0, VM_PROT_READ, VM_PROT_READ, VM_INHERIT_NONE) == 0, "read-only mapping");
        /* A new width keeps the import cached above from being used. */
        MTLTextureDescriptor *rd = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Uint width:512 height:360 mipmapped:NO];
        rd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ro = [dev newTextureWithDescriptor:rd iosurface:nv plane:0];
        CHECK(ro, "read-only texture");
        id<MTLBuffer> bytes = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared];
        for (int write = 0; write < 2; ++write) {
            memset(bytes.contents, 7, 512);
            id<MTLCommandBuffer> c = [queue commandBuffer];
            id<MTLBlitCommandEncoder> b = [c blitCommandEncoder];
            if (write)
                [b copyFromBuffer:bytes sourceOffset:0 sourceBytesPerRow:512 sourceBytesPerImage:512
                       sourceSize:MTLSizeMake(512, 1, 1) toTexture:ro destinationSlice:0 destinationLevel:0
                destinationOrigin:MTLOriginMake(0, 0, 0)];
            else
                [b copyFromTexture:ro sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                        sourceSize:MTLSizeMake(512, 1, 1) toBuffer:bytes destinationOffset:0
            destinationBytesPerRow:512 destinationBytesPerImage:512];
            [b endEncoding];
            [c commit];
            [c waitUntilCompleted];
            if (write)
                CHECK(c.error, "write to a read-only surface fails");
            else
                CHECK(!c.error && ((uint8_t *)bytes.contents)[100] == 51, "read-only surface contents");
        }
        CHECK(((uint8_t *)nvBase)[0] == 51, "read-only surface unchanged");
        printf("ok read-only surface\n");
        printf("PASS\n");
    }
    return 0;
}
