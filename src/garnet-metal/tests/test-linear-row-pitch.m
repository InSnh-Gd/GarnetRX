/* Textures over caller memory must show the caller's rows for every pitch, and pick up changes
 * after didModifyData. XR10 textures over a buffer are converted in both directions. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <sys/mman.h>

#define CHECK(x, msg) do { if (!(x)) { printf("FAIL %s: %s\n", msg, #x); exit(1); } } while (0)

@interface NSObject (ClientTexture)
- (id)newTiledTextureWithBytesNoCopy:(void *)p length:(NSUInteger)l descriptor:(id)d offset:(NSUInteger)o
                         bytesPerRow:(NSUInteger)r;
- (void)didModifyData;
@end

static NSString *const kSource = @"#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "kernel void copyout(texture2d<float, access::sample> t [[texture(0)]], device uint *o [[buffer(0)]],\n"
    "                    uint2 p [[thread_position_in_grid]]) {\n"
    "  uint4 c = uint4(round(t.read(p) * 255.0)); o[p.y * t.get_width() + p.x] = c.x | c.y << 8 | c.z << 16 | c.w << 24; }\n"
    /* XR10 stores (code - 384) / 510. */
    "kernel void xrread(texture2d<float, access::read> t [[texture(0)]], device uint *o [[buffer(0)]],\n"
    "                   uint2 p [[thread_position_in_grid]]) {\n"
    "  uint3 c = uint3(round(t.read(p).rgb * 510.0 + 384.0)); o[p.y * t.get_width() + p.x] = c.b | c.g << 10 | c.r << 20; }\n"
    "kernel void xrwrite(texture2d<float, access::write> t [[texture(0)]], device const uint *i [[buffer(0)]],\n"
    "                    uint2 p [[thread_position_in_grid]]) {\n"
    "  uint v = i[p.y * t.get_width() + p.x]; float3 c = float3(v >> 20 & 1023u, v >> 10 & 1023u, v & 1023u);\n"
    "  t.write(float4((c - 384.0) / 510.0, 1.0), p); }\n";
static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static id<MTLComputePipelineState> pso;

static uint32_t value(uint32_t x, uint32_t y, uint32_t seed) { return (x * 2654435761u) ^ (y * 40503u + seed * 77777u); }

static void fill(uint8_t *base, uint32_t w, uint32_t h, size_t stride, uint32_t seed) {
    memset(base, 0xee, stride * h);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) ((uint32_t *)(base + y * stride))[x] = value(x, y, seed);
}

static void compare(id<MTLTexture> t, uint32_t seed, const char *what) {
    id<MTLBuffer> out = [dev newBufferWithLength:t.width * t.height * 4 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:pso];
    [e setTexture:t atIndex:0];
    [e setBuffer:out offset:0 atIndex:0];
    [e dispatchThreads:MTLSizeMake(t.width, t.height, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [e endEncoding];
    [cb commit]; [cb waitUntilCompleted];
    CHECK(!cb.error, what);
    const uint32_t *got = out.contents;
    for (uint32_t y = 0; y < t.height; ++y)
        for (uint32_t x = 0; x < t.width; ++x)
            if (got[y * t.width + x] != value(x, y, seed)) {
                printf("FAIL %s: width %lu at (%u,%u) got %08x want %08x\n", what, (unsigned long)t.width, x, y,
                       got[y * t.width + x], value(x, y, seed));
                exit(1);
            }
}

static void runXr(id<MTLComputePipelineState> p, id<MTLTexture> t, id<MTLBuffer> b, const char *what) {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:p];
    [e setTexture:t atIndex:0];
    [e setBuffer:b offset:0 atIndex:0];
    [e dispatchThreads:MTLSizeMake(t.width, t.height, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [e endEncoding];
    [cb commit]; [cb waitUntilCompleted];
    CHECK(!cb.error, what);
}

static void checkXr10(id<MTLComputePipelineState> read, id<MTLComputePipelineState> write) {
    const uint32_t w = 108, h = 108;
    for (size_t stride = w * 4; stride <= 512; stride += 16) @autoreleasepool {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGR10_XR
                                                                                    width:w height:h mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        d.storageMode = MTLStorageModeShared;
        id<MTLBuffer> b = [dev newBufferWithLength:stride * h options:MTLResourceStorageModeShared];
        id<MTLBuffer> flat = [dev newBufferWithLength:w * h * 4 options:MTLResourceStorageModeShared];
        fill(b.contents, w, h, stride, 5);
        id<MTLTexture> t = [b newTextureWithDescriptor:d offset:0 bytesPerRow:stride];
        CHECK(t && t.pixelFormat == MTLPixelFormatBGR10_XR && t.bufferBytesPerRow == stride, "XR10 buffer texture");
        for (uint32_t seed = 5; seed <= 6; ++seed) {
            fill(b.contents, w, h, stride, seed);
            runXr(read, t, flat, "XR10 read");
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x)
                    CHECK(((uint32_t *)flat.contents)[y * w + x] == (value(x, y, seed) & 0x3fffffffu), "XR10 read");
        }
        for (uint32_t i = 0; i < w * h; ++i) ((uint32_t *)flat.contents)[i] = value(i, 1, 7) & 0x3fffffffu;
        runXr(write, t, flat, "XR10 write");
        for (uint32_t y = 0; y < h; ++y) {
            const uint32_t *row = (const uint32_t *)((const uint8_t *)b.contents + y * stride);
            for (uint32_t x = 0; x < w; ++x) CHECK((row[x] & 0x3fffffffu) == (value(y * w + x, 1, 7) & 0x3fffffffu), "XR10 write");
            for (size_t x = w * 4; x < stride; ++x) CHECK(((const uint8_t *)row)[x] == 0xee, "row padding");
        }
    }
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGR10_XR
                                                                                width:w height:h mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    id<MTLBuffer> small = [dev newBufferWithLength:448 * h - 32 options:MTLResourceStorageModeShared];
    CHECK(![small newTextureWithDescriptor:d offset:0 bytesPerRow:448], "a buffer that is too short");
    CHECK(![small newTextureWithDescriptor:d offset:0 bytesPerRow:428], "a pitch that is too short");
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        CHECK(argc > 1 && [[NSBundle bundleWithPath:@(argv[1])] load], "bundle");
        dev = [[NSClassFromString(@"GarnetDevice") alloc] init];
        if ([(id)dev respondsToSelector:sel_registerName("initLimits")])
            ((void (*)(id, SEL))objc_msgSend)(dev, sel_registerName("initLimits"));
        CHECK(dev, "device");
        queue = [dev newCommandQueue];
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&error];
        pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"copyout"] error:&error];
        CHECK(pso, "pipeline");
        int cases = 0;
        for (uint32_t w = 3; w <= 700; w += 29) {
            const uint32_t h = 37;
            for (size_t align = 64; align <= 256; align *= 2) @autoreleasepool {
                const size_t stride = (w * 4 + align - 1) & ~(align - 1), length = (stride * h + 16383) & ~(size_t)16383;
                MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                            width:w height:h mipmapped:NO];
                d.usage = MTLTextureUsageShaderRead;
                d.storageMode = MTLStorageModeShared;
                uint8_t *mem = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
                CHECK(mem != MAP_FAILED, "memory");
                fill(mem, w, h, stride, 1);
                id<MTLTexture> t = [(NSObject *)dev newTiledTextureWithBytesNoCopy:mem length:length descriptor:d
                                                                            offset:0 bytesPerRow:stride];
                CHECK(t, "client texture");
                compare(t, 1, "client memory");
                fill(mem, w, h, stride, 2);
                [(NSObject *)t didModifyData];
                compare(t, 2, "client memory after didModifyData");
                t = nil;
                /* Without a notice the driver has to look at the buffer again on every submission. */
                id<MTLBuffer> b = [dev newBufferWithLength:length options:MTLResourceStorageModeShared];
                fill(b.contents, w, h, stride, 3);
                t = [b newTextureWithDescriptor:d offset:0 bytesPerRow:stride];
                if (t) {
                    compare(t, 3, "buffer texture");
                    fill(b.contents, w, h, stride, 4);
                    compare(t, 4, "buffer texture after a CPU write");
                }
                munmap(mem, length);
                ++cases;
            }
        }
        id<MTLComputePipelineState> read = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"xrread"] error:&error];
        id<MTLComputePipelineState> write = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"xrwrite"] error:&error];
        CHECK(read && write, "XR10 pipelines");
        checkXr10(read, write);
        printf("PASS: %d pitches\n", cases);
    }
}
