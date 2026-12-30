/* Textures over caller memory must show the caller's rows for every pitch, and pick up changes
 * after didModifyData. */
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
    "  uint4 c = uint4(round(t.read(p) * 255.0)); o[p.y * t.get_width() + p.x] = c.x | c.y << 8 | c.z << 16 | c.w << 24; }\n";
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
        printf("PASS: %d pitches\n", cases);
    }
}
