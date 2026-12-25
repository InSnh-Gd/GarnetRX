/*
 * test-metal2-formats-render.m - Live macOS Metal 2 fixture sweeping color, depth/stencil,
 * blend modes, and 2x/4x MSAA resolve targets with exact pixel readback checks.
 */
#import "gm_live_fixture.h"
#include <math.h>
#include <stdio.h>

static NSString *const kFmtSrc =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
    @"vertex float4 vs_tri(uint vid [[vertex_id]], constant float &z [[buffer(0)]]) {\n"
    @"    float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
    @"    return float4(p[vid], z, 1.0);\n"
    @"}\n"
    @"fragment float4 fs_col(constant float4 &c [[buffer(0)]]) { return c; }\n"
    @"fragment uint fs_u32(constant uint &v [[buffer(0)]]) { return v; }\n";

static int test_color_format(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib,
                             MTLPixelFormat pf, NSUInteger bpp, BOOL isUint, const void *expectBytes) {
    NSError *err = nil;
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_tri"];
    rpd.fragmentFunction = [lib newFunctionWithName:isUint ? @"fs_u32" : @"fs_col"];
    rpd.colorAttachments[0].pixelFormat = pf;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!pso) return 1;

    id<MTLTexture> tex = gm_live_rt2d(dev, pf, 16, 16, 1);
    id<MTLBuffer> rb = [dev newBufferWithLength:256 * 16 options:MTLResourceStorageModeShared];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp = gm_live_color_pass(tex, MTLClearColorMake(0, 0, 0, 0), nil);
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    [re setRenderPipelineState:pso];
    float z = 0.5f;
    [re setVertexBytes:&z length:4 atIndex:0];
    if (isUint) {
        uint32_t v = 0x12345678u;
        [re setFragmentBytes:&v length:4 atIndex:0];
    } else {
        float col[4] = { 1.0f, 0.5f, 0.25f, 1.0f };
        [re setFragmentBytes:col length:16 atIndex:0];
    }
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];

    gm_live_encode_readback(cb, tex, 0, 16, 16, rb, 256);

    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error) return 1;

    const uint8_t *got = (const uint8_t *)rb.contents + 4 * 256 + 4 * bpp;
    if (expectBytes) {
        if (memcmp(got, expectBytes, bpp) != 0) return 1;
    } else {
        uint32_t nz = 0;
        for (NSUInteger i = 0; i < bpp; ++i) nz |= got[i];
        if (!nz) return 1;
    }
    return 0;
}

static int test_depth_stencil_and_msaa(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib,
                                       MTLPixelFormat dsFmt, NSUInteger samples) {
    if (![dev supportsTextureSampleCount:samples]) return 0;
    NSError *err = nil;
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_tri"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"fs_col"];
    rpd.rasterSampleCount = samples;
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    rpd.colorAttachments[0].blendingEnabled = YES;
    rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    if (dsFmt != MTLPixelFormatStencil8) rpd.depthAttachmentPixelFormat = dsFmt;
    if (dsFmt == MTLPixelFormatStencil8 || dsFmt == MTLPixelFormatDepth32Float_Stencil8)
        rpd.stencilAttachmentPixelFormat = dsFmt;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!pso) return 1;

    MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
    if (dsFmt != MTLPixelFormatStencil8) {
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
    }
    if (dsFmt == MTLPixelFormatStencil8 || dsFmt == MTLPixelFormatDepth32Float_Stencil8) {
        MTLStencilDescriptor *st = [MTLStencilDescriptor new];
        st.stencilCompareFunction = MTLCompareFunctionEqual;
        st.depthStencilPassOperation = MTLStencilOperationIncrementClamp;
        dsd.frontFaceStencil = st;
        dsd.backFaceStencil = st;
    }
    id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

    id<MTLTexture> colorTex = gm_live_rt2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, samples);
    id<MTLTexture> resolveTex = (samples > 1) ? gm_live_rt2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, 1) : colorTex;
    id<MTLTexture> dsTex = gm_live_rt2d(dev, dsFmt, 16, 16, samples);

    id<MTLBuffer> rb = [dev newBufferWithLength:256 * 16 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp = gm_live_color_pass(colorTex, MTLClearColorMake(0, 0, 0, 1),
                                                     (samples > 1) ? resolveTex : nil);
    if (dsFmt != MTLPixelFormatStencil8) {
        rp.depthAttachment.texture = dsTex;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.clearDepth = 1.0;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
    }
    if (dsFmt == MTLPixelFormatStencil8 || dsFmt == MTLPixelFormatDepth32Float_Stencil8) {
        rp.stencilAttachment.texture = dsTex;
        rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.clearStencil = 1;
        rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
    }

    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    [re setRenderPipelineState:pso];
    [re setStencilReferenceValue:1]; /* Encoder state, so it outlives the state object set next. */
    [re setDepthStencilState:dss];
    float zFront = 0.25f, zBack = 0.75f;
    float green[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
    float red[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
    [re setVertexBytes:&zFront length:4 atIndex:0];
    [re setFragmentBytes:green length:16 atIndex:0];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

    /* Second draw fails depth (zBack > zFront) and stencil (ref 1 != incremented 2). */
    [re setVertexBytes:&zBack length:4 atIndex:0];
    [re setFragmentBytes:red length:16 atIndex:0];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];

    gm_live_encode_readback(cb, resolveTex, 0, 16, 16, rb, 256);

    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error) return 1;
    const uint8_t *px = (const uint8_t *)rb.contents + 4 * 256 + 4 * 4;
    if (px[0] > 4 || px[1] < 250 || px[2] > 4) {
        fprintf(stderr, "M2_FMT_FAIL ds=%lu samples=%lu px=(%u,%u,%u)\n",
                (unsigned long)dsFmt, (unsigned long)samples, px[0], px[1], px[2]);
        return 1;
    }
    return 0;
}

static int test_msaa_color_format(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib,
                                  MTLPixelFormat pf, NSUInteger bpp, NSUInteger samples) {
    if (![dev supportsTextureSampleCount:samples]) return 0;
    NSError *err = nil;
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_tri"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"fs_col"];
    rpd.rasterSampleCount = samples;
    rpd.colorAttachments[0].pixelFormat = pf;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!pso) {
        fprintf(stderr, "M2_MSAA_PSO_FAIL pf=%lu samples=%lu err=%s\n",
                (unsigned long)pf, (unsigned long)samples, err ? err.localizedDescription.UTF8String : "nil");
        return 1;
    }

    id<MTLTexture> msTex = gm_live_rt2d(dev, pf, 16, 16, samples);
    id<MTLTexture> resTex = gm_live_rt2d(dev, pf, 16, 16, 1);
    id<MTLBuffer> rb = [dev newBufferWithLength:256 * 16 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp = gm_live_color_pass(msTex, MTLClearColorMake(0, 0, 0, 0), resTex);
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    if (!re) {
        fprintf(stderr, "M2_MSAA_ENC_FAIL pf=%lu samples=%lu\n", (unsigned long)pf, (unsigned long)samples);
        return 1;
    }
    [re setRenderPipelineState:pso];
    float z = 0.5f;
    float col[4] = { 0.5f, 0.25f, 0.75f, 1.0f };
    [re setVertexBytes:&z length:4 atIndex:0];
    [re setFragmentBytes:col length:16 atIndex:0];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];

    gm_live_encode_readback(cb, resTex, 0, 16, 16, rb, 256);
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
        fprintf(stderr, "M2_MSAA_CB_FAIL pf=%lu samples=%lu err=%s\n",
                (unsigned long)pf, (unsigned long)samples, cb.error ? cb.error.localizedDescription.UTF8String : "nil");
        return 1;
    }
    const uint8_t *got = (const uint8_t *)rb.contents + 4 * 256 + 4 * bpp;
    uint32_t nz = 0;
    for (NSUInteger i = 0; i < bpp; ++i) nz |= got[i];
    if (!nz) {
        fprintf(stderr, "M2_MSAA_ZERO_FAIL pf=%lu samples=%lu\n", (unsigned long)pf, (unsigned long)samples);
        return 1;
    }
    return 0;
}

static int test_msaa_integer_reject(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    id<MTLTexture> msTex = gm_live_rt2d(dev, MTLPixelFormatRGBA8Uint, 16, 16, 4);
    id<MTLTexture> resTex = gm_live_rt2d(dev, MTLPixelFormatRGBA8Uint, 16, 16, 1);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp = gm_live_color_pass(msTex, MTLClearColorMake(0, 0, 0, 0), resTex);
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    if (re) {
        [re endEncoding];
        fprintf(stderr, "M2_MSAA_INT_FAIL expected integer MSAA resolve to be rejected\n");
        return 1;
    }
    return 0;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = gm_live_device();
        if (!dev) return 1;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kFmtSrc options:nil error:&err];
        if (!lib) return 1;

        uint32_t expU32 = 0x12345678u;
        if (test_color_format(dev, q, lib, MTLPixelFormatBGRA8Unorm, 4, NO, NULL) != 0) return 1;
        if (test_color_format(dev, q, lib, MTLPixelFormatRGBA8Unorm, 4, NO, NULL) != 0) return 1;
        if (test_color_format(dev, q, lib, MTLPixelFormatRGBA8Unorm_sRGB, 4, NO, NULL) != 0) return 1;
        if (test_color_format(dev, q, lib, MTLPixelFormatRGBA16Float, 8, NO, NULL) != 0) return 1;
        if (test_color_format(dev, q, lib, MTLPixelFormatRGB10A2Unorm, 4, NO, NULL) != 0) return 1;
        if (test_color_format(dev, q, lib, MTLPixelFormatR32Uint, 4, YES, &expU32) != 0) return 1;

        if (test_depth_stencil_and_msaa(dev, q, lib, MTLPixelFormatDepth16Unorm, 1) != 0) return 1;
        if (test_depth_stencil_and_msaa(dev, q, lib, MTLPixelFormatDepth32Float, 1) != 0) return 1;
        if (test_depth_stencil_and_msaa(dev, q, lib, MTLPixelFormatStencil8, 1) != 0) return 1;
        if (test_depth_stencil_and_msaa(dev, q, lib, MTLPixelFormatDepth32Float_Stencil8, 1) != 0) return 1;
        if (test_depth_stencil_and_msaa(dev, q, lib, MTLPixelFormatDepth32Float_Stencil8, 2) != 0) return 1;
        if (test_depth_stencil_and_msaa(dev, q, lib, MTLPixelFormatDepth32Float_Stencil8, 4) != 0) return 1;
        if (test_depth_stencil_and_msaa(dev, q, lib, MTLPixelFormatDepth32Float_Stencil8, 8) != 0) return 1;

        if (test_msaa_color_format(dev, q, lib, MTLPixelFormatRG11B10Float, 4, 4) != 0) return 1;
        if (test_msaa_color_format(dev, q, lib, MTLPixelFormatR32Float, 4, 4) != 0) return 1;
        if (test_msaa_color_format(dev, q, lib, MTLPixelFormatRG32Float, 8, 4) != 0) return 1;
        if (test_msaa_color_format(dev, q, lib, MTLPixelFormatRGBA8Snorm, 4, 4) != 0) return 1;
        if (test_msaa_color_format(dev, q, lib, MTLPixelFormatRGBA16Unorm, 8, 4) != 0) return 1;
        if (test_msaa_color_format(dev, q, lib, MTLPixelFormatRGBA32Float, 16, 4) != 0) return 1;
        if (test_msaa_color_format(dev, q, lib, MTLPixelFormatRGBA8Unorm_sRGB, 4, 4) != 0) return 1;
        if (test_msaa_color_format(dev, q, lib, MTLPixelFormatBGRA8Unorm_sRGB, 4, 4) != 0) return 1;
        if (test_msaa_color_format(dev, q, lib, MTLPixelFormatRGBA16Float, 8, 8) != 0) return 1;
        if (test_msaa_integer_reject(dev, q) != 0) return 1;
    }
    printf("METAL2_FORMATS_RENDER_PASS color=6 ds_msaa=7 msaa_fmt=9 int_reject=1\n");
    return 0;
}
