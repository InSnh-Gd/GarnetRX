// SPDX-License-Identifier: MIT
/* Metal objects answer every method of their protocols. */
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
             "[[max_total_threads_per_threadgroup(64)]] kernel void limited(device uint *o [[buffer(0)]]) { o[0] = 1; }\n"
             "kernel void plain(device uint *o [[buffer(0)]]) { o[0] = 1; }\n"
            options:nil error:&error];
        if (!lib) printf("library: %s\n", error.description.UTF8String);
        id<MTLComputePipelineState> plain = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"plain"] error:&error];
        id<MTLComputePipelineState> limited = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"limited"] error:&error];
        conforms("compute pipeline", plain, @protocol(MTLComputePipelineState));
        if (limited.maxTotalThreadsPerThreadgroup != 64 || plain.maxTotalThreadsPerThreadgroup <= 64) {
            ++failures;
            printf("the limit of a kernel: %lu, without one %lu\n", limited.maxTotalThreadsPerThreadgroup,
                   plain.maxTotalThreadsPerThreadgroup);
        }
        conforms("buffer", [dev newBufferWithLength:64 options:0], @protocol(MTLBuffer));
        conforms("function", [lib newFunctionWithName:@"plain"], @protocol(MTLFunction));
        conforms("library", lib, @protocol(MTLLibrary));
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.size = 1 << 20;
        hd.storageMode = MTLStorageModePrivate;
        conforms("heap", [dev newHeapWithDescriptor:hd], @protocol(MTLHeap));
        if (@available(macOS 26.0, *)) {
            MTLCompileOptions *options = [MTLCompileOptions new];
            options.languageVersion = MTLLanguageVersion4_0;
            id<MTLLibrary> fixed = [dev newLibraryWithSource:
                @"#include <metal_stdlib>\nusing namespace metal;\n"
                 "[[required_threads_per_threadgroup(8, 4, 2)]] kernel void k(device uint *o [[buffer(0)]]) { o[0] = 1; }\n"
                options:options error:&error];
            id<MTLComputePipelineState> p = fixed ? [dev newComputePipelineStateWithFunction:[fixed newFunctionWithName:@"k"] error:&error] : nil;
            const MTLSize s = p.requiredThreadsPerThreadgroup, none = plain.requiredThreadsPerThreadgroup;
            if (s.width != 8 || s.height != 4 || s.depth != 2 || p.maxTotalThreadsPerThreadgroup != 64 || none.width) {
                ++failures;
                printf("the size a kernel requires: %lu %lu %lu, limit %lu\n", s.width, s.height, s.depth, p.maxTotalThreadsPerThreadgroup);
            }
            MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new];
            cd.computeFunction = [lib newFunctionWithName:@"plain"];
            cd.requiredThreadsPerThreadgroup = MTLSizeMake(4, 4, 1);
            p = [dev newComputePipelineStateWithDescriptor:cd options:0 reflection:nil error:&error];
            if (p.requiredThreadsPerThreadgroup.width != 4 || p.maxTotalThreadsPerThreadgroup != 16) {
                ++failures;
                printf("the size a descriptor requires is lost\n");
            }
        }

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
        conforms("texture", rp.colorAttachments[0].texture, @protocol(MTLTexture));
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
