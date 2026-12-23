/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Render encoder state: range setters, dynamic vertex strides, primitive
 * restart, depth bias, deferred store actions, MSAA colour and depth resolve,
 * sampler LOD clamps and barriers. Every case reads pixels back.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>

#define W 16
static int failures;
#define CHECK(c, ...) do { if (!(c)) { ++failures; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static NSString *const source = @R"(
#include <metal_stdlib>
using namespace metal;
struct VIn { float2 p [[attribute(0)]]; };
struct V { float4 p [[position]]; };
vertex V vs(VIn in [[stage_in]], constant float &z [[buffer(1)]]) { return { float4(in.p, z, 1) }; }
fragment float4 fs(constant float4 &c [[buffer(0)]]) { return c; }
fragment uint4 fs_uint() { return uint4(7, 9, 11, 13); }
fragment float4 fs_tex(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    return t.sample(s, float2(0.5));
}
)";

static id<MTLTexture> texture(id<MTLDevice> d, MTLPixelFormat f, NSUInteger samples) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:W
                                                                                 height:W mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;
    if (samples > 1) {
        td.textureType = MTLTextureType2DMultisample;
        td.sampleCount = samples;
    }
    return [d newTextureWithDescriptor:td];
}

/* Copies the texture into shared memory; four bytes per pixel for every format used here. */
static id<MTLBuffer> readback(id<MTLCommandBuffer> cb, id<MTLTexture> t) {
    id<MTLBuffer> b = [t.device newBufferWithLength:W * W * 4 options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(W, W, 1) toBuffer:b destinationOffset:0
   destinationBytesPerRow:W * 4 destinationBytesPerImage:W * W * 4];
    [blit endEncoding];
    return b;
}

static uint32_t pixel(id<MTLBuffer> b, int x, int y) {
    return ((const uint32_t *)b.contents)[y * W + x];
}

static void finish(id<MTLCommandBuffer> cb) {
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted, "command buffer: %s",
          cb.error.description.UTF8String);
}

static MTLRenderPassDescriptor *colorPass(id<MTLTexture> t) {
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = t;
    p.colorAttachments[0].loadAction = MTLLoadActionClear;
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    p.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    return p;
}

int main(void) {
    @autoreleasepool {
        NSBundle *bundle = [NSBundle bundleWithPath:
            NSProcessInfo.processInfo.environment[@"GARNET_TEST_BUNDLE"]];
        [bundle load];
        Class cls = NSClassFromString(@"GarnetDevice");
        id<MTLDevice> d = cls ? [[cls alloc] init] : MTLCreateSystemDefaultDevice();
        if ([(id)d respondsToSelector:sel_registerName("initLimits")])
            ((void (*)(id, SEL))objc_msgSend)(d, sel_registerName("initLimits"));
        NSError *error = nil;
        id<MTLLibrary> lib = [d newLibraryWithSource:source options:nil error:&error];
        if (!lib) { fprintf(stderr, "library: %s\n", error.description.UTF8String); return 1; }
        id<MTLCommandQueue> queue = [d newCommandQueue];

        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;
        vd.layouts[0].stride = 8;
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.vertexDescriptor = vd;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> plain = [d newRenderPipelineStateWithDescriptor:pd error:&error];
        CHECK(plain, "pipeline: %s", error.description.UTF8String);
        vd.layouts[0].stride = MTLBufferLayoutStrideDynamic;
        pd.vertexDescriptor = vd;
        id<MTLRenderPipelineState> dynamicStride =
            [d newRenderPipelineStateWithDescriptor:pd error:&error];
        CHECK(dynamicStride, "dynamic stride pipeline: %s", error.description.UTF8String);
        vd.layouts[0].stride = 8;
        pd.vertexDescriptor = vd;
        if (failures) return 1;

        const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
        /* The same quad with 8 unused bytes after each position. */
        const float wide[] = {-1, -1, 9, 9, 1, -1, 9, 9, -1, 1, 9, 9, 1, 1, 9, 9};
        const float red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1};
        const float z = 0.5f;
        const uint32_t RED = 0xFF0000FFu, GREEN = 0xFF00FF00u, BLACK = 0xFF000000u;

        /* Dynamic stride, range setters and a barrier between two draws. */
        id<MTLTexture> target = texture(d, MTLPixelFormatRGBA8Unorm, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:colorPass(target)];
        [e pushDebugGroup:@"stride"];
        [e setRenderPipelineState:dynamicStride];
        [e setVertexBytes:wide length:sizeof(wide) attributeStride:16 atIndex:0];
        [e setVertexBytes:&z length:sizeof(z) atIndex:1];
        [e setFragmentBytes:red length:sizeof(red) atIndex:0];
        [e setScissorRect:(MTLScissorRect){0, 0, W / 2, W}];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e textureBarrier];
        [e setRenderPipelineState:plain];
        id<MTLBuffer> quadBuffer = [d newBufferWithBytes:quad length:sizeof(quad) options:0];
        id<MTLBuffer> vbs[1] = {quadBuffer};
        const NSUInteger offsets[1] = {0};
        [e setVertexBuffers:vbs offsets:offsets withRange:NSMakeRange(0, 1)];
        [e setFragmentBytes:green length:sizeof(green) atIndex:0];
        [e setScissorRect:(MTLScissorRect){W / 2, 0, W / 2, W}];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e popDebugGroup];
        [e endEncoding];
        id<MTLBuffer> out = readback(cb, target);
        finish(cb);
        CHECK(pixel(out, 1, 8) == RED && pixel(out, 14, 8) == GREEN, "stride/range %08x %08x",
              pixel(out, 1, 8), pixel(out, 14, 8));

        /* Primitive restart: two strips, the left and right quarters, in one indexed draw. */
        const float bars[] = {-1, -1, -.5f, -1, -1, 1, -.5f, 1, .5f, -1, 1, -1, .5f, 1, 1, 1};
        const uint16_t indices[] = {0, 1, 2, 3, 0xFFFF, 4, 5, 6, 7};
        id<MTLBuffer> ib = [d newBufferWithBytes:indices length:sizeof(indices) options:0];
        cb = [queue commandBuffer];
        e = [cb renderCommandEncoderWithDescriptor:colorPass(target)];
        [e setRenderPipelineState:plain];
        [e setVertexBytes:bars length:sizeof(bars) atIndex:0];
        [e setVertexBytes:&z length:sizeof(z) atIndex:1];
        [e setFragmentBytes:red length:sizeof(red) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9
                       indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
        [e endEncoding];
        out = readback(cb, target);
        finish(cb);
        CHECK(pixel(out, 1, 8) == RED && pixel(out, 14, 8) == RED, "restart strips %08x %08x",
              pixel(out, 1, 8), pixel(out, 14, 8));
        CHECK(pixel(out, 6, 8) == BLACK && pixel(out, 9, 8) == BLACK, "restart gap %08x %08x",
              pixel(out, 6, 8), pixel(out, 9, 8));

        /* Depth bias: the same depth passes LESS only once it is pulled toward the viewer. */
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> less = [d newDepthStencilStateWithDescriptor:dsd];
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> depthed = [d newRenderPipelineStateWithDescriptor:pd error:&error];
        id<MTLTexture> depth = texture(d, MTLPixelFormatDepth32Float, 1);
        MTLRenderPassDescriptor *pass = colorPass(target);
        pass.depthAttachment.texture = depth;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.clearDepth = 0.5;
        cb = [queue commandBuffer];
        e = [cb renderCommandEncoderWithDescriptor:pass];
        [e setRenderPipelineState:depthed];
        [e setDepthStencilState:less];
        [e setVertexBytes:quad length:sizeof(quad) atIndex:0];
        [e setVertexBytes:&z length:sizeof(z) atIndex:1];
        [e setFragmentBytes:red length:sizeof(red) atIndex:0];
        [e setScissorRect:(MTLScissorRect){0, 0, W / 2, W}];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e setDepthBias:-64 slopeScale:0 clamp:0];
        [e setScissorRect:(MTLScissorRect){W / 2, 0, W / 2, W}];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e endEncoding];
        out = readback(cb, target);
        finish(cb);
        CHECK(pixel(out, 1, 8) == BLACK && pixel(out, 14, 8) == RED, "depth bias %08x %08x",
              pixel(out, 1, 8), pixel(out, 14, 8));

        /* Deferred store action plus colour and depth resolve of a 4x pass. */
        pd.rasterSampleCount = 4;
        id<MTLRenderPipelineState> msaa = [d newRenderPipelineStateWithDescriptor:pd error:&error];
        CHECK(msaa, "msaa pipeline: %s", error.description.UTF8String);
        id<MTLTexture> msColor = texture(d, MTLPixelFormatRGBA8Unorm, 4);
        id<MTLTexture> msDepth = texture(d, MTLPixelFormatDepth32Float, 4);
        id<MTLTexture> resolved = texture(d, MTLPixelFormatRGBA8Unorm, 1);
        id<MTLTexture> resolvedDepth = texture(d, MTLPixelFormatDepth32Float, 1);
        pass = colorPass(msColor);
        pass.colorAttachments[0].resolveTexture = resolved;
        pass.colorAttachments[0].storeAction = MTLStoreActionUnknown;
        pass.depthAttachment.texture = msDepth;
        pass.depthAttachment.resolveTexture = resolvedDepth;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.clearDepth = 1.0;
        pass.depthAttachment.storeAction = MTLStoreActionUnknown;
        cb = [queue commandBuffer];
        e = [cb renderCommandEncoderWithDescriptor:pass];
        [e setRenderPipelineState:msaa];
        [e setDepthStencilState:less];
        [e setVertexBytes:quad length:sizeof(quad) atIndex:0];
        const float quarter = 0.25f;
        [e setVertexBytes:&quarter length:sizeof(quarter) atIndex:1];
        [e setFragmentBytes:green length:sizeof(green) atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e setColorStoreAction:MTLStoreActionMultisampleResolve atIndex:0];
        [e setDepthStoreAction:MTLStoreActionMultisampleResolve];
        [e endEncoding];
        out = readback(cb, resolved);
        id<MTLBuffer> depthOut = readback(cb, resolvedDepth);
        finish(cb);
        CHECK(pixel(out, 8, 8) == GREEN, "colour resolve %08x", pixel(out, 8, 8));
        CHECK(((const float *)depthOut.contents)[8 * W + 8] == 0.25f, "depth resolve %f",
              ((const float *)depthOut.contents)[8 * W + 8]);

        /* A LOD minimum clamp forces the second mip. */
        MTLTextureDescriptor *td = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:2 height:2 mipmapped:YES];
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> mips = [d newTextureWithDescriptor:td];
        const uint32_t texels[5] = {RED, RED, RED, RED, GREEN};
        id<MTLBuffer> texelBuffer = [d newBufferWithBytes:texels length:sizeof(texels) options:0];
        id<MTLCommandBuffer> upload = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [upload blitCommandEncoder];
        for (NSUInteger level = 0; level < 2; ++level)
            [blit copyFromBuffer:texelBuffer sourceOffset:level * 16 sourceBytesPerRow:8 >> level
             sourceBytesPerImage:16 >> (2 * level) sourceSize:MTLSizeMake(2 >> level, 2 >> level, 1)
                       toTexture:mips destinationSlice:0 destinationLevel:level
               destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
        finish(upload);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> sampler = [d newSamplerStateWithDescriptor:sd];
        pd.rasterSampleCount = 1;
        pd.depthAttachmentPixelFormat = MTLPixelFormatInvalid;
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_tex"];
        id<MTLRenderPipelineState> sampled = [d newRenderPipelineStateWithDescriptor:pd error:&error];
        cb = [queue commandBuffer];
        e = [cb renderCommandEncoderWithDescriptor:colorPass(target)];
        [e setRenderPipelineState:sampled];
        [e setVertexBytes:quad length:sizeof(quad) atIndex:0];
        [e setVertexBytes:&z length:sizeof(z) atIndex:1];
        [e setFragmentTexture:mips atIndex:0];
        [e setFragmentSamplerState:sampler atIndex:0];
        [e setScissorRect:(MTLScissorRect){0, 0, W / 2, W}];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e setFragmentSamplerState:sampler lodMinClamp:1 lodMaxClamp:1 atIndex:0];
        [e setScissorRect:(MTLScissorRect){W / 2, 0, W / 2, W}];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e endEncoding];
        out = readback(cb, target);
        finish(cb);
        CHECK(pixel(out, 1, 8) == RED && pixel(out, 14, 8) == GREEN, "lod clamp %08x %08x",
              pixel(out, 1, 8), pixel(out, 14, 8));

        /* Narrow, packed, integer and 16-bit normalized colour attachments. */
        const float value[4] = {0.5f, 0.25f, 0.75f, 1.0f};
        const struct {
            MTLPixelFormat format;
            NSUInteger bytes;
            uint8_t expect[8];
        } formats[] = {
            {MTLPixelFormatR8Unorm, 1, {128}},
            {MTLPixelFormatRG8Unorm, 2, {128, 64}},
            {MTLPixelFormatRG16Float, 4, {0x00, 0x38, 0x00, 0x34}},
            {MTLPixelFormatRGBA16Unorm, 8, {0x00, 0x80, 0x00, 0x40, 0xFF, 0xBF, 0xFF, 0xFF}},
            {MTLPixelFormatR32Uint, 4, {7, 0, 0, 0}},
            {MTLPixelFormatRG16Uint, 4, {7, 0, 9, 0}},
            {MTLPixelFormatR8Uint, 1, {7}},
        };
        for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i) {
            const BOOL integer = formats[i].format == MTLPixelFormatR32Uint ||
                                 formats[i].format == MTLPixelFormatRG16Uint ||
                                 formats[i].format == MTLPixelFormatR8Uint;
            pd.fragmentFunction = [lib newFunctionWithName:integer ? @"fs_uint" : @"fs"];
            pd.colorAttachments[0].pixelFormat = formats[i].format;
            id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:pd error:&error];
            CHECK(p, "format %lu: %s", (unsigned long)formats[i].format, error.description.UTF8String);
            if (!p) continue;
            id<MTLTexture> t = texture(d, formats[i].format, 1);
            id<MTLBuffer> b = [d newBufferWithLength:W * W * 8 options:MTLResourceStorageModeShared];
            cb = [queue commandBuffer];
            e = [cb renderCommandEncoderWithDescriptor:colorPass(t)];
            [e setRenderPipelineState:p];
            [e setVertexBytes:quad length:sizeof(quad) atIndex:0];
            [e setVertexBytes:&z length:sizeof(z) atIndex:1];
            [e setFragmentBytes:value length:sizeof(value) atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            [e endEncoding];
            id<MTLBlitCommandEncoder> copy = [cb blitCommandEncoder];
            [copy copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(W, W, 1) toBuffer:b destinationOffset:0
           destinationBytesPerRow:W * formats[i].bytes
         destinationBytesPerImage:W * W * formats[i].bytes];
            [copy endEncoding];
            finish(cb);
            const uint8_t *got = (const uint8_t *)b.contents + (8 * W + 8) * formats[i].bytes;
            for (NSUInteger c = 0; c < formats[i].bytes; ++c)
                CHECK(abs((int)got[c] - (int)formats[i].expect[c]) <= 1, "format %lu byte %lu: %u",
                      (unsigned long)formats[i].format, (unsigned long)c, got[c]);
        }
    }
    if (failures) return 1;
    printf("ENCODER_STATE_OK\n");
    return 0;
}
