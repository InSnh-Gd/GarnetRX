// garnet_probe_harness.h - Self-contained pure Garnet Metal render probe harness
// for test-execution-probe.m and test-render-preparation.m (MIT license).
#ifndef GARNET_PROBE_HARNESS_H
#define GARNET_PROBE_HARNESS_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static id<MTLTexture> garnet_probe_make_tex(id<MTLDevice> dev, MTLPixelFormat fmt,
                                            NSUInteger w, NSUInteger h,
                                            NSUInteger samples, MTLTextureUsage usage,
                                            MTLStorageMode storage) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                                  width:w
                                                                                 height:h
                                                                              mipmapped:NO];
    td.textureType = (samples > 1) ? MTLTextureType2DMultisample : MTLTextureType2D;
    td.sampleCount = samples;
    td.usage = usage;
    td.storageMode = storage;
    return [dev newTextureWithDescriptor:td];
}

static id<MTLRenderPipelineState> garnet_probe_make_pso(id<MTLDevice> dev,
                                                        id<MTLLibrary> lib,
                                                        NSString *vsName,
                                                        NSString *fsName,
                                                        MTLPixelFormat colorFmt,
                                                        MTLPixelFormat depthFmt,
                                                        NSUInteger samples,
                                                        BOOL alphaBlend,
                                                        NSError **errOut) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:vsName];
    d.fragmentFunction = [lib newFunctionWithName:fsName];
    d.rasterSampleCount = samples;
    d.colorAttachments[0].pixelFormat = colorFmt;
    if (alphaBlend) {
        d.colorAttachments[0].blendingEnabled = YES;
        d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    }
    if (depthFmt != MTLPixelFormatInvalid) {
        d.depthAttachmentPixelFormat = depthFmt;
    }
    return [dev newRenderPipelineStateWithDescriptor:d error:errOut];
}

static int garnet_probe_read_center_rgba(id<MTLTexture> tex, uint8_t outPx[4]) {
    if (!tex) return -1;
    NSUInteger cx = tex.width / 2;
    NSUInteger cy = tex.height / 2;
    [tex getBytes:outPx bytesPerRow:4 * sizeof(uint8_t)
       fromRegion:MTLRegionMake2D(cx, cy, 1, 1) mipmapLevel:0];
    return 0;
}

static int garnet_probe_dispatch(id<MTLDevice> dev, int argc, char **argv) {
    if (!dev || argc < 2) return 2;
    const char *cmd = argv[1];
    NSError *err = nil;

    NSString *msl =
        @"#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct VSOut { float4 pos [[position]]; float2 uv; };\n"
        "vertex VSOut gp_full_vs(uint vid [[vertex_id]], constant float *zval [[buffer(0)]]) {\n"
        "    float2 pts[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };\n"
        "    VSOut o;\n"
        "    float z = zval ? zval[0] : 0.5;\n"
        "    o.pos = float4(pts[vid % 3], z, 1.0);\n"
        "    o.uv = pts[vid % 3] * 0.5 + 0.5;\n"
        "    return o;\n"
        "}\n"
        "fragment float4 gp_solid_fs(VSOut in [[stage_in]], constant float4 &col [[buffer(0)]]) {\n"
        "    return col;\n"
        "}\n"
        "fragment float4 gp_sky_fs(VSOut in [[stage_in]], constant float4 *stops [[buffer(0)]]) {\n"
        "    return mix(stops[0], stops[1], clamp(in.uv.y, 0.0, 1.0));\n"
        "}\n"
        "fragment float4 gp_sample_fs(VSOut in [[stage_in]], texture2d<float> src [[texture(0)]]) {\n"
        "    constexpr sampler s(filter::nearest, address::clamp_to_edge);\n"
        "    return src.sample(s, clamp(in.uv, 0.0, 1.0));\n"
        "}\n"
        "fragment float4 gp_fetch_fs(float4 dst [[color(0)]]) {\n"
        "    return float4(1.0 - dst.rgb, 1.0);\n"
        "}\n";

    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    if (!lib) {
        fprintf(stderr, "GARNET_PROBE_FAIL shader compile: %s\n",
                err ? err.localizedDescription.UTF8String : "unknown");
        return 1;
    }

    id<MTLCommandQueue> queue = [dev newCommandQueue];
    if (!queue) {
        fprintf(stderr, "GARNET_PROBE_FAIL no command queue\n");
        return 1;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
        fprintf(stderr, "GARNET_PROBE_FAIL no command buffer\n");
        return 1;
    }

    const NSUInteger W = 64, H = 64;
    id<MTLTexture> target = garnet_probe_make_tex(
        dev, MTLPixelFormatRGBA8Unorm, W, H, 1,
        MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead,
        MTLStorageModeShared);
    if (!target) {
        fprintf(stderr, "GARNET_PROBE_FAIL target texture alloc\n");
        return 1;
    }

    float zMid = 0.5f;
    if (!strcmp(cmd, "sysdraw")) {
        id<MTLRenderPipelineState> pso = garnet_probe_make_pso(
            dev, lib, @"gp_full_vs", @"gp_solid_fs",
            MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, NO, &err);
        if (!pso) { fprintf(stderr, "GARNET_PROBE_FAIL sysdraw pso: %s\n", err.description.UTF8String); return 1; }
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = target;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        float col[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBytes:&zMid length:sizeof(zMid) atIndex:0];
        [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
    } else if (!strcmp(cmd, "skydraw")) {
        id<MTLRenderPipelineState> pso = garnet_probe_make_pso(
            dev, lib, @"gp_full_vs", @"gp_sky_fs",
            MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, NO, &err);
        if (!pso) { fprintf(stderr, "GARNET_PROBE_FAIL skydraw pso\n"); return 1; }
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = target;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        float stops[8] = { 0.1f, 0.2f, 0.6f, 1.0f, 0.7f, 0.85f, 1.0f, 1.0f };
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBytes:&zMid length:sizeof(zMid) atIndex:0];
        [enc setFragmentBytes:stops length:sizeof(stops) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
    } else if (!strcmp(cmd, "fbsover")) {
        id<MTLRenderPipelineState> basePso = garnet_probe_make_pso(
            dev, lib, @"gp_full_vs", @"gp_solid_fs",
            MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, NO, &err);
        id<MTLRenderPipelineState> overPso = garnet_probe_make_pso(
            dev, lib, @"gp_full_vs", @"gp_solid_fs",
            MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, YES, &err);
        if (!basePso || !overPso) { fprintf(stderr, "GARNET_PROBE_FAIL fbsover pso\n"); return 1; }
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = target;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        float baseCol[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
        float overCol[4] = { 1.0f, 0.0f, 0.0f, 0.5f };
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setVertexBytes:&zMid length:sizeof(zMid) atIndex:0];
        [enc setRenderPipelineState:basePso];
        [enc setFragmentBytes:baseCol length:sizeof(baseCol) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setRenderPipelineState:overPso];
        [enc setFragmentBytes:overCol length:sizeof(overCol) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
    } else if (!strcmp(cmd, "fbcopy")) {
        id<MTLTexture> mid = garnet_probe_make_tex(
            dev, MTLPixelFormatRGBA8Unorm, W, H, 1,
            MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead,
            MTLStorageModeShared);
        id<MTLTexture> copyDst = garnet_probe_make_tex(
            dev, MTLPixelFormatRGBA8Unorm, W, H, 1,
            MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead,
            MTLStorageModeShared);
        id<MTLRenderPipelineState> p0 = garnet_probe_make_pso(
            dev, lib, @"gp_full_vs", @"gp_solid_fs",
            MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, NO, &err);
        id<MTLRenderPipelineState> p1 = garnet_probe_make_pso(
            dev, lib, @"gp_full_vs", @"gp_sample_fs",
            MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, NO, &err);
        id<MTLRenderPipelineState> p2 = garnet_probe_make_pso(
            dev, lib, @"gp_full_vs", @"gp_solid_fs",
            MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, YES, &err);
        if (!mid || !copyDst || !p0 || !p1 || !p2) {
            fprintf(stderr, "GARNET_PROBE_FAIL fbcopy setup\n");
            return 1;
        }
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = mid;
        rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        float col[4] = { 0.2f, 0.8f, 0.4f, 1.0f };
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:p0];
        [e1 setVertexBytes:&zMid length:sizeof(zMid) atIndex:0];
        [e1 setFragmentBytes:col length:sizeof(col) atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];

        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:mid sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                 sourceSize:MTLSizeMake(W, H, 1)
                  toTexture:copyDst destinationSlice:0 destinationLevel:0
          destinationOrigin:MTLOriginMake(0, 0, 0)];
        [bl endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = target;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        float tint[4] = { 0.5f, 0.5f, 0.5f, 0.25f };
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setVertexBytes:&zMid length:sizeof(zMid) atIndex:0];
        [e2 setRenderPipelineState:p1];
        [e2 setFragmentTexture:copyDst atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e2 setRenderPipelineState:p2];
        [e2 setFragmentBytes:tint length:sizeof(tint) atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e2 endEncoding];
    } else if (!strcmp(cmd, "fbfetch")) {
        id<MTLRenderPipelineState> basePso = garnet_probe_make_pso(
            dev, lib, @"gp_full_vs", @"gp_solid_fs",
            MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, NO, &err);
        id<MTLRenderPipelineState> fetchPso = garnet_probe_make_pso(
            dev, lib, @"gp_full_vs", @"gp_fetch_fs",
            MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, NO, &err);
        if (!basePso || !fetchPso) { fprintf(stderr, "GARNET_PROBE_FAIL fbfetch pso\n"); return 1; }
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = target;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        float col[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setVertexBytes:&zMid length:sizeof(zMid) atIndex:0];
        [enc setRenderPipelineState:basePso];
        [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setRenderPipelineState:fetchPso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
    } else if (!strcmp(cmd, "depth")) {
        id<MTLTexture> depthTex = garnet_probe_make_tex(
            dev, MTLPixelFormatDepth32Float, W, H, 1,
            MTLTextureUsageRenderTarget, MTLStorageModePrivate);
        id<MTLRenderPipelineState> pso = garnet_probe_make_pso(
            dev, lib, @"gp_full_vs", @"gp_solid_fs",
            MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 1, NO, &err);
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        if (!depthTex || !pso || !dss) { fprintf(stderr, "GARNET_PROBE_FAIL depth setup\n"); return 1; }
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = target;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = depthTex;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.depthAttachment.clearDepth = 1.0;
        float zNear = 0.25f, zFar = 0.75f;
        float nearCol[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
        float farCol[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss];
        [enc setVertexBytes:&zNear length:sizeof(zNear) atIndex:0];
        [enc setFragmentBytes:nearCol length:sizeof(nearCol) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setVertexBytes:&zFar length:sizeof(zFar) atIndex:0];
        [enc setFragmentBytes:farCol length:sizeof(farCol) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
    } else if (!strcmp(cmd, "msaa")) {
        id<MTLTexture> msaaTex = garnet_probe_make_tex(
            dev, MTLPixelFormatRGBA8Unorm, W, H, 4,
            MTLTextureUsageRenderTarget, MTLStorageModePrivate);
        id<MTLRenderPipelineState> pso = garnet_probe_make_pso(
            dev, lib, @"gp_full_vs", @"gp_solid_fs",
            MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 4, NO, &err);
        if (!msaaTex || !pso) { fprintf(stderr, "GARNET_PROBE_FAIL msaa setup\n"); return 1; }
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = msaaTex;
        rp.colorAttachments[0].resolveTexture = target;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        float col[4] = { 0.1f, 0.6f, 0.9f, 1.0f };
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBytes:&zMid length:sizeof(zMid) atIndex:0];
        [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
    } else {
        fprintf(stderr, "GARNET_PROBE_FAIL unknown command: %s\n", cmd);
        return 2;
    }

    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) {
        fprintf(stderr, "GARNET_PROBE_FAIL command=%s error=%s\n",
                cmd, cb.error.localizedDescription.UTF8String);
        return 1;
    }

    uint8_t px[4] = { 0, 0, 0, 0 };
    (void)garnet_probe_read_center_rgba(target, px);
    printf("GARNET_PROBE_PASS command=%s center_rgba=%u,%u,%u,%u\n",
           cmd, px[0], px[1], px[2], px[3]);
    return 0;
}

#endif /* GARNET_PROBE_HARNESS_H */
