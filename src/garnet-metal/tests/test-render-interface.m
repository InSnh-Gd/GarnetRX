// SPDX-License-Identifier: MIT
/* The render objects answer every method of their Metal protocols. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <stdio.h>

static int failures;

static void check(id object, Protocol *protocol, NSMutableSet *seen) {
    if (!object || !protocol || [seen containsObject:NSStringFromProtocol(protocol)]) return;
    [seen addObject:NSStringFromProtocol(protocol)];
    if (protocol_isEqual(protocol, @protocol(NSObject))) return;
    for (int required = 0; required < 2; ++required) {
        unsigned n = 0;
        struct objc_method_description *list = protocol_copyMethodDescriptionList(protocol, required, YES, &n);
        for (unsigned i = 0; i < n; ++i)
            if (![object respondsToSelector:list[i].name]) {
                ++failures;
                printf("%s %s: no %s\n", object_getClassName(object), protocol_getName(protocol), sel_getName(list[i].name));
            }
        free(list);
    }
    unsigned n = 0;
    Protocol *__unsafe_unretained *parents = protocol_copyProtocolList(protocol, &n);
    for (unsigned i = 0; i < n; ++i) check(object, parents[i], seen);
    free(parents);
}

static void conforms(const char *what, id object, Protocol *protocol) {
    if (!object) { ++failures; printf("no %s\n", what); return; }
    check(object, protocol, [NSMutableSet set]);
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2) { fprintf(stderr, "usage: test-render-interface BUNDLE\n"); return 2; }
        NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
        id<MTLDevice> dev = [bundle load] ? [[[bundle classNamed:@"GarnetDevice"] alloc] init] : nil;
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:
            @"#include <metal_stdlib>\nusing namespace metal;\n"
             "vertex float4 v(uint i [[vertex_id]]) { return float4(float2((i << 1u) & 2u, i & 2u) * 2.0f - 1.0f, 0, 1); }\n"
             "fragment float4 f() { return float4(1.0f); }\n"
             "struct V { float4 p [[position]]; };\n"
             "[[mesh]] void m(mesh<V, void, 3, 1, topology::triangle> o) { o.set_primitive_count(0); }\n"
             "struct B { float4 c [[color(0)]]; };\n"
             "kernel void t(imageblock<B> b, ushort2 at [[thread_position_in_threadgroup]]) { B x = b.read(at); b.write(x, at); }\n"
            options:nil error:&error];
        if (!lib) printf("library: %s\n", error.description.UTF8String);
        MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
        rd.vertexFunction = [lib newFunctionWithName:@"v"];
        rd.fragmentFunction = [lib newFunctionWithName:@"f"];
        rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        conforms("render pipeline", [dev newRenderPipelineStateWithDescriptor:rd error:&error], @protocol(MTLRenderPipelineState));
        MTLMeshRenderPipelineDescriptor *md = [MTLMeshRenderPipelineDescriptor new];
        md.meshFunction = [lib newFunctionWithName:@"m"];
        md.fragmentFunction = rd.fragmentFunction;
        md.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        conforms("mesh pipeline", [dev newRenderPipelineStateWithMeshDescriptor:md options:0 reflection:nil error:&error],
                 @protocol(MTLRenderPipelineState));
        MTLTileRenderPipelineDescriptor *td = [MTLTileRenderPipelineDescriptor new];
        td.tileFunction = [lib newFunctionWithName:@"t"];
        td.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        conforms("tile pipeline", [dev newRenderPipelineStateWithTileDescriptor:td options:0 reflection:nil error:&error],
                 @protocol(MTLRenderPipelineState));

        MTLTextureDescriptor *xd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                     width:16 height:16 mipmapped:NO];
        xd.usage = MTLTextureUsageRenderTarget;
        xd.storageMode = MTLStorageModePrivate;
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = [dev newTextureWithDescriptor:xd];
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        conforms("render encoder", e, @protocol(MTLRenderCommandEncoder));
        [e endEncoding];
        id<MTLParallelRenderCommandEncoder> pe = [cb parallelRenderCommandEncoderWithDescriptor:rp];
        conforms("parallel encoder", pe, @protocol(MTLParallelRenderCommandEncoder));
        [pe endEncoding];
        if (@available(macOS 26.0, *)) {
            MTL4RenderPassDescriptor *p4 = [MTL4RenderPassDescriptor new];
            p4.colorAttachments[0].texture = rp.colorAttachments[0].texture;
            p4.colorAttachments[0].loadAction = MTLLoadActionClear;
            p4.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTL4CommandBuffer> c4 = [dev newCommandBuffer];
            [c4 beginCommandBufferWithAllocator:[dev newCommandAllocator]];
            id<MTL4RenderCommandEncoder> e4 = [c4 renderCommandEncoderWithDescriptor:p4];
            conforms("Metal 4 render encoder", e4, @protocol(MTL4RenderCommandEncoder));
            [e4 endEncoding];
            [c4 endCommandBuffer];
        }
        printf("RENDER_INTERFACE %s (%d)\n", failures ? "FAIL" : "PASS", failures);
        return failures != 0;
    }
}
