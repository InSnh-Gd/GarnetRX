/*
 * test-mesh-fragment-buffers.m - the fragment function of a mesh pipeline reads
 * setFragmentBytes: and setFragmentBuffer:.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <stdio.h>

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "MESH_FRAGMENT_FAIL %s\n", what);                                      \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

static NSString *const kSrc =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
    @"struct V { float4 pos [[position]]; };\n"
    @"using M = metal::mesh<V, void, 3, 1, topology::triangle>;\n"
    @"[[mesh]] void ms(M m) {\n"
    @"    const float2 p[3] = { float2(-1, -1), float2(3, -1), float2(-1, 3) };\n"
    @"    m.set_primitive_count(1);\n"
    @"    for (uint i = 0; i < 3; ++i) {\n"
    @"        V v; v.pos = float4(p[i], 0, 1); m.set_vertex(i, v); m.set_index(i, i);\n"
    @"    }\n"
    @"}\n"
    @"fragment float4 fs(constant float4 &a [[buffer(0)]], device const float4 *b [[buffer(1)]]) {\n"
    @"    return a + b[0];\n"
    @"}\n";

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        id<MTLDevice> dev = nil;
        if (argc == 2) {
            CHECK([[NSBundle bundleWithPath:@(argv[1])] load], "bundle");
            dev = [[NSClassFromString(@"GarnetDevice") alloc] init];
            if ([(id)dev respondsToSelector:sel_registerName("initLimits")])
                ((void (*)(id, SEL))objc_msgSend)(dev, sel_registerName("initLimits"));
        } else {
            dev = MTLCreateSystemDefaultDevice();
        }
        CHECK(dev, "device");
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSrc options:nil error:&error];
        CHECK(lib, error.localizedDescription.UTF8String);
        MTLMeshRenderPipelineDescriptor *d = [MTLMeshRenderPipelineDescriptor new];
        d.meshFunction = [lib newFunctionWithName:@"ms"];
        d.fragmentFunction = [lib newFunctionWithName:@"fs"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithMeshDescriptor:d
                                                                               options:0
                                                                            reflection:nil
                                                                                 error:&error];
        CHECK(pso, error.localizedDescription.UTF8String);

        MTLTextureDescriptor *td = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16
                                     mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> target = [dev newTextureWithDescriptor:td];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        const float bytes[4] = { 1, 0, 0, 0 }, held[4] = { 0, 0, 1, 1 };
        id<MTLBuffer> buffer = [dev newBufferWithBytes:held length:sizeof(held)
                                               options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
        [enc setRenderPipelineState:pso];
        [enc setFragmentBytes:bytes length:sizeof(bytes) atIndex:0];
        [enc setFragmentBuffer:buffer offset:0 atIndex:1];
        [enc drawMeshThreadgroups:MTLSizeMake(1, 1, 1)
            threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1)
              threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error,
              cb.error.localizedDescription.UTF8String ?: "command buffer");
        uint8_t px[4];
        [target getBytes:px bytesPerRow:16 * 4 fromRegion:MTLRegionMake2D(8, 8, 1, 1) mipmapLevel:0];
        fprintf(stderr, "centre=%u,%u,%u,%u\n", px[0], px[1], px[2], px[3]);
        CHECK(px[0] == 255 && px[1] == 0 && px[2] == 255 && px[3] == 255, "wrong fragment inputs");
    }
    printf("MESH_FRAGMENT_PASS\n");
    return 0;
}
