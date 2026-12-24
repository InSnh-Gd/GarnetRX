// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <unistd.h>

@interface NSObject (NativeStencilTest)
+ (id)createDefaultDeviceWithError:(NSError **)error;
@end

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL %d %s\n",__LINE__,#x); return NO; } } while (0)

enum { W=37, H=19, Pitch=256, Start=256, Bytes=Pitch*(H+2) };

static void upload(id<MTLBlitCommandEncoder> enc, id<MTLBuffer> b, NSUInteger off,
                   id<MTLTexture> t, MTLOrigin origin, MTLSize size, MTLBlitOption option) {
    if (option)
        [enc copyFromBuffer:b sourceOffset:off sourceBytesPerRow:Pitch sourceBytesPerImage:Pitch*size.height
                 sourceSize:size toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:origin options:option];
    else
        [enc copyFromBuffer:b sourceOffset:off sourceBytesPerRow:Pitch sourceBytesPerImage:Pitch*size.height
                 sourceSize:size toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:origin];
}

static BOOL checkBytes(const uint8_t *dst, const uint8_t *expected, const char *plane) {
    for (unsigned i=0; i<Bytes; ++i) {
        if (dst[i] != expected[i]) {
            fprintf(stderr, "FAIL %s offset=%u actual=%02x expected=%02x\n", plane, i, dst[i], expected[i]);
            return NO;
        }
    }
    return YES;
}

static BOOL run(id<MTLDevice> dev, MTLPixelFormat fmt) {
    const BOOL combined = fmt != MTLPixelFormatStencil8;
    const MTLBlitOption stencil = combined ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionNone;
    const MTLBlitOption depth = MTLBlitOptionDepthFromDepthStencil;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:W height:H mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    id<MTLTexture> a = [dev newTextureWithDescriptor:td], b = [dev newTextureWithDescriptor:td];
    id<MTLCommandQueue> queue = [dev newCommandQueue];
    id<MTLBuffer> s = [dev newBufferWithLength:Bytes options:0], z = [dev newBufferWithLength:Bytes options:0];
    id<MTLBuffer> result = [dev newBufferWithLength:Bytes options:0], other = [dev newBufferWithLength:Bytes options:0];
    CHECK(a && b && queue && s.contents && z.contents && result.contents && other.contents);
    uint8_t *input = s.contents, *depthBytes = z.contents;
    uint8_t expected[Bytes], expectedZ[Bytes];
    memset(expected, 0xa5, Bytes);
    memset(expectedZ, 0x5a, Bytes);
    memset(result.contents, 0xa5, Bytes);
    memset(other.contents, 0x5a, Bytes);
    for (unsigned y=0; y<H; ++y) {
        for (unsigned x=0; x<W; ++x) {
            input[Start+y*Pitch+x] = (uint8_t)(17 + 31*x + 73*y);
            unsigned index = Start + y*Pitch + 4*x;
            if (fmt == MTLPixelFormatDepth24Unorm_Stencil8) {
                const uint32_t edges[] = {0, 1, 2, 0x3fffff, 0x400000, 0x7fffff,
                                          0x800000, 0x800001, 0xfffffe, 0xffffff};
                *(uint32_t *)(depthBytes+index) = (!y && x < sizeof(edges)/sizeof(edges[0]))
                    ? edges[x] : ((x + y*W) * 3164131u) & 0xffffffu;
            } else *(float *)(depthBytes+index) = (x + y*W)/1024.f;
        }
        memcpy(expected + Start+y*Pitch, input + Start+y*Pitch, W);
        memcpy(expectedZ + Start+y*Pitch, depthBytes + Start+y*Pitch, W*4);
    }
    MTLSize all = MTLSizeMake(W,H,1);
    MTLOrigin zero = MTLOriginMake(0,0,0);
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLBlitCommandEncoder> enc = [cmd blitCommandEncoder];
    CHECK(enc);
    if (combined) CHECK([enc respondsToSelector:@selector(copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:options:)]);
    for (id<MTLTexture> tex in @[a,b]) {
        if (combined) upload(enc, z, Start, tex, zero, all, depth);
        upload(enc, s, Start, tex, zero, all, stencil);
    }
    [enc copyFromTexture:a sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(3,2,0)
               sourceSize:MTLSizeMake(17,9,1) toTexture:b destinationSlice:0 destinationLevel:0
        destinationOrigin:MTLOriginMake(11,6,0)];
    for (unsigned y=0; y<9; ++y) {
        memcpy(expected+Start+(6+y)*Pitch+11, input+Start+(2+y)*Pitch+3, 17);
        memcpy(expectedZ+Start+(6+y)*Pitch+44, depthBytes+Start+(2+y)*Pitch+12, 68);
    }
    upload(enc, s, Start+Pitch+3, b, MTLOriginMake(12,7,0), MTLSizeMake(7,3,1), stencil);
    for (unsigned y=0; y<3; ++y)
        memcpy(expected+Start+(7+y)*Pitch+12, input+Start+(1+y)*Pitch+3, 7);
    if (combined) {
        upload(enc, z, Start+4*Pitch, b, MTLOriginMake(15,3,0), MTLSizeMake(3,5,1), depth);
        for (unsigned y=0; y<5; ++y)
            memcpy(expectedZ+Start+(3+y)*Pitch+60, depthBytes+Start+(4+y)*Pitch, 12);
        [enc copyFromTexture:b sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:all toBuffer:other
          destinationOffset:Start destinationBytesPerRow:Pitch destinationBytesPerImage:Pitch*H options:depth];
        [enc copyFromTexture:b sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:all toBuffer:result
          destinationOffset:Start destinationBytesPerRow:Pitch destinationBytesPerImage:Pitch*H options:stencil];
    } else {
        [enc copyFromTexture:b sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:all toBuffer:result
          destinationOffset:Start destinationBytesPerRow:Pitch destinationBytesPerImage:Pitch*H];
    }
    [enc copyFromTexture:b sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(10,8,0)
               sourceSize:MTLSizeMake(13,1,1) toBuffer:result destinationOffset:Start+H*Pitch+5
   destinationBytesPerRow:Pitch destinationBytesPerImage:Pitch options:stencil];
    memcpy(expected+Start+H*Pitch+5, expected+Start+8*Pitch+10, 13);
    [enc endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
    if (cmd.error) NSLog(@"copy format %lu %@", (unsigned long)fmt, cmd.error);
    CHECK(cmd.status == MTLCommandBufferStatusCompleted && !cmd.error);
    CHECK(checkBytes(result.contents, expected, "stencil"));
    if (combined) CHECK(checkBytes(other.contents, expectedZ, "depth"));

    // Clear through a separate render pass, then verify the blit reads real S8 data
    // and the combined allocation's depth plane still contains the original image.
    MTLRenderPassDescriptor *clear = [MTLRenderPassDescriptor renderPassDescriptor];
    clear.stencilAttachment.texture = b;
    clear.stencilAttachment.loadAction = MTLLoadActionClear;
    clear.stencilAttachment.clearStencil = 0xd3;
    clear.stencilAttachment.storeAction = MTLStoreActionStore;
    cmd = [queue commandBuffer];
    id<MTLRenderCommandEncoder> render = [cmd renderCommandEncoderWithDescriptor:clear];
    CHECK(render);
    [render endEncoding];
    memset(result.contents, 0xa5, Bytes);
    memset(other.contents, 0x5a, Bytes);
    memset(expected, 0xa5, Bytes);
    for (unsigned y=0; y<H; ++y) memset(expected+Start+y*Pitch, 0xd3, W);
    enc = [cmd blitCommandEncoder];
    CHECK(enc);
    [enc copyFromTexture:b sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:all toBuffer:result
        destinationOffset:Start destinationBytesPerRow:Pitch destinationBytesPerImage:Pitch*H options:stencil];
    if (combined)
        [enc copyFromTexture:b sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:all toBuffer:other
            destinationOffset:Start destinationBytesPerRow:Pitch destinationBytesPerImage:Pitch*H options:depth];
    [enc endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
    CHECK(cmd.status == MTLCommandBufferStatusCompleted && !cmd.error);
    CHECK(checkBytes(result.contents, expected, "clear stencil"));
    if (combined) CHECK(checkBytes(other.contents, expectedZ, "depth after stencil clear"));

    for (int test=0; test<8; ++test) {
        cmd = [queue commandBuffer];
        enc = [cmd blitCommandEncoder];
        CHECK(enc);
        if (test == 0) upload(enc, s, Start, b, MTLOriginMake(1,0,0), all, stencil);
        if (test == 1) upload(enc, s, Bytes-1, b, zero, all, stencil);
        if (test == 2) upload(enc, s, Start, b, zero, all, depth | MTLBlitOptionStencilFromDepthStencil);
        if (test == 3) [enc copyFromTexture:a sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:all
                                toTexture:b destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,1,0)];
        if (test == 4) [enc copyFromTexture:b sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:all
                                 toBuffer:result destinationOffset:Start destinationBytesPerRow:W-1
                  destinationBytesPerImage:Pitch*H options:stencil];
        if (test == 5) [enc copyFromTexture:b sourceSlice:0 sourceLevel:1 sourceOrigin:zero sourceSize:all
                                 toBuffer:result destinationOffset:Start destinationBytesPerRow:Pitch
                  destinationBytesPerImage:Pitch*H options:stencil];
        if (test == 6) upload(enc, s, Start, b, zero, all, combined ? MTLBlitOptionNone : depth);
        if (test == 7) [enc copyFromTexture:a sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:all
                                toTexture:a destinationSlice:0 destinationLevel:0 destinationOrigin:zero];
        [enc endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        CHECK(cmd.status == MTLCommandBufferStatusError && cmd.error);
    }
    if (combined) {
        // Reject different depth and stencil textures before a pass can clear the wrong plane.
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.depthAttachment.texture = a;
        pass.stencilAttachment.texture = b;
        cmd = [queue commandBuffer];
        CHECK(![cmd renderCommandEncoderWithDescriptor:pass]);
        [cmd commit];
        [cmd waitUntilCompleted];
        CHECK(cmd.status == MTLCommandBufferStatusError && cmd.error);
    }
    printf("plane copy and clear %u pixels, %u guarded bytes per plane, %d rejected operations\n",
           W*H, Bytes, combined ? 9 : 8);
    return YES;
}

static BOOL testRenderIndices(id<MTLDevice> dev) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8
                                                                                 width:W height:H mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.stencilAttachment.texture = [dev newTextureWithDescriptor:td];
    pass.stencilAttachment.loadAction = MTLLoadActionLoad;
    id<MTLCommandQueue> queue = [dev newCommandQueue];
    id<MTLBuffer> buffer = [dev newBufferWithLength:256 options:0];
    CHECK(queue && buffer && pass.stencilAttachment.texture);
    const NSUInteger index = 1ull << 32;
    for (int i=0; i<6; ++i) {
        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:pass];
        CHECK(enc);
        if (i == 0) [enc setVertexBuffer:buffer offset:0 atIndex:index];
        if (i == 1) [enc setFragmentBuffer:buffer offset:0 atIndex:index];
        if (i == 2) [enc setVertexBytes:&i length:sizeof(i) atIndex:index];
        if (i == 3) [enc setFragmentBytes:&i length:sizeof(i) atIndex:index];
        if (i == 4) [enc setVertexBufferOffset:0 atIndex:index];
        if (i == 5) [enc setFragmentBufferOffset:0 atIndex:index];
        [enc endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        CHECK(cmd.status == MTLCommandBufferStatusError && cmd.error);
    }
    return YES;
}

/* Depth and stencil in two textures of one pass: load, store, clear, resolve, multisample and a
 * different array slice for each plane. */
static NSString *const kRectShaders = @
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "struct Rect { float x0, y0, x1, y1, z; };\n"
    "vertex float4 rect_vs(uint v [[vertex_id]], constant Rect &r [[buffer(0)]]) {\n"
    "  return float4(v & 1 ? r.x1 : r.x0, v & 2 ? r.y1 : r.y0, r.z, 1); }\n";

typedef struct { float x0, y0, x1, y1, z; } Rect;

enum { DSW = 70, DSH = 50, DSLayers = 3 };

static BOOL separate(id<MTLDevice> dev, MTLPixelFormat depthFormat, NSUInteger samples,
                     NSUInteger depthSlice, NSUInteger stencilSlice) {
    id<MTLCommandQueue> queue = [dev newCommandQueue];
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.textureType = samples > 1 ? MTLTextureType2DMultisampleArray : MTLTextureType2DArray;
    td.width = DSW;
    td.height = DSH;
    td.arrayLength = DSLayers;
    td.sampleCount = samples;
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.pixelFormat = depthFormat;
    id<MTLTexture> depth = [dev newTextureWithDescriptor:td];
    td.pixelFormat = MTLPixelFormatStencil8;
    id<MTLTexture> stencil = [dev newTextureWithDescriptor:td];
    /* The single-sample results: resolve targets, or the attachments themselves. */
    td.textureType = MTLTextureType2DArray;
    td.sampleCount = 1;
    td.pixelFormat = depthFormat;
    id<MTLTexture> depthOut = samples > 1 ? [dev newTextureWithDescriptor:td] : depth;
    td.pixelFormat = MTLPixelFormatStencil8;
    id<MTLTexture> stencilOut = samples > 1 ? [dev newTextureWithDescriptor:td] : stencil;
    CHECK(depth && stencil && depthOut && stencilOut);

    NSError *error = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kRectShaders options:nil error:&error];
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"rect_vs"];
    pd.rasterSampleCount = samples;
    pd.depthAttachmentPixelFormat = depthFormat;
    pd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
    pd.rasterizationEnabled = YES;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&error];
    CHECK(pso);
    MTLDepthStencilDescriptor *write = [MTLDepthStencilDescriptor new];
    write.depthCompareFunction = MTLCompareFunctionLess;
    write.depthWriteEnabled = YES;
    write.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
    write.backFaceStencil = write.frontFaceStencil;
    /* Second pass: only where the loaded stencil still holds its clear value. */
    MTLDepthStencilDescriptor *test = [MTLDepthStencilDescriptor new];
    test.depthCompareFunction = MTLCompareFunctionLess;
    test.depthWriteEnabled = YES;
    test.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
    test.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementClamp;
    test.backFaceStencil = test.frontFaceStencil;

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    /* Every slice starts with its own values, so a pass that reaches the wrong one shows. */
    for (NSUInteger l = 0; l < DSLayers; ++l) {
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
        pass.depthAttachment.texture = depth;
        pass.depthAttachment.slice = l;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        pass.depthAttachment.clearDepth = 0.75;
        pass.stencilAttachment.texture = stencil;
        pass.stencilAttachment.slice = l;
        pass.stencilAttachment.loadAction = MTLLoadActionClear;
        pass.stencilAttachment.storeAction = MTLStoreActionStore;
        pass.stencilAttachment.clearStencil = 3;
        if (samples > 1) {
            pass.depthAttachment.resolveTexture = depthOut;
            pass.depthAttachment.resolveSlice = l;
            pass.depthAttachment.storeAction = MTLStoreActionStoreAndMultisampleResolve;
            pass.stencilAttachment.resolveTexture = stencilOut;
            pass.stencilAttachment.resolveSlice = l;
            pass.stencilAttachment.storeAction = MTLStoreActionStoreAndMultisampleResolve;
        }
        [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
    }
    const Rect rects[2] = {{-1, -1, 0, 1, 0.25f}, {-1, 0, 1, 1, 0.5f}}; /* left half, top half */
    for (int i = 0; i < 2; ++i) {
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
        pass.depthAttachment.texture = depth;
        pass.depthAttachment.slice = depthSlice;
        pass.depthAttachment.loadAction = MTLLoadActionLoad;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        pass.stencilAttachment.texture = stencil;
        pass.stencilAttachment.slice = stencilSlice;
        pass.stencilAttachment.loadAction = MTLLoadActionLoad;
        pass.stencilAttachment.storeAction = MTLStoreActionStore;
        if (samples > 1) {
            pass.depthAttachment.resolveTexture = depthOut;
            pass.depthAttachment.resolveSlice = depthSlice;
            pass.depthAttachment.storeAction = MTLStoreActionStoreAndMultisampleResolve;
            pass.stencilAttachment.resolveTexture = stencilOut;
            pass.stencilAttachment.resolveSlice = stencilSlice;
            pass.stencilAttachment.storeAction = MTLStoreActionStoreAndMultisampleResolve;
        }
        id<MTLRenderCommandEncoder> draw = [cb renderCommandEncoderWithDescriptor:pass];
        [draw setRenderPipelineState:pso];
        [draw setDepthStencilState:[dev newDepthStencilStateWithDescriptor:i ? test : write]];
        [draw setStencilReferenceValue:i ? 3 : 9];
        [draw setVertexBytes:&rects[i] length:sizeof(Rect) atIndex:0];
        [draw drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [draw endEncoding];
    }
    const NSUInteger bpe = depthFormat == MTLPixelFormatDepth16Unorm ? 2 : 4;
    id<MTLBuffer> z = [dev newBufferWithLength:DSW * DSH * bpe * DSLayers options:MTLResourceStorageModeShared];
    id<MTLBuffer> st = [dev newBufferWithLength:DSW * DSH * DSLayers options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    for (NSUInteger l = 0; l < DSLayers; ++l) {
        [blit copyFromTexture:depthOut sourceSlice:l sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(DSW, DSH, 1) toBuffer:z destinationOffset:l * DSW * DSH * bpe
       destinationBytesPerRow:DSW * bpe destinationBytesPerImage:DSW * DSH * bpe];
        [blit copyFromTexture:stencilOut sourceSlice:l sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(DSW, DSH, 1) toBuffer:st destinationOffset:l * DSW * DSH
       destinationBytesPerRow:DSW destinationBytesPerImage:DSW * DSH];
    }
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted);

    for (NSUInteger l = 0; l < DSLayers; ++l)
        for (NSUInteger y = 0; y < DSH; ++y)
            for (NSUInteger x = 0; x < DSW; ++x) {
                const BOOL left = x < DSW / 2, top = y < DSH / 2;
                /* Depth and stencil of one pass may come from different slices. */
                float wantZ = 0.75f;
                if (l == depthSlice && left) wantZ = 0.25f;
                uint8_t wantS = 3;
                if (l == stencilSlice && left) wantS = 9;
                if (top && !left) { /* stencil still 3 there, and 0.5 is nearer than the clear */
                    if (l == depthSlice) wantZ = 0.5f;
                    if (l == stencilSlice) wantS = 4;
                }
                const NSUInteger at = (l * DSH + y) * DSW + x;
                const float gotZ = bpe == 2 ? ((const uint16_t *)z.contents)[at] / 65535.0f
                                            : ((const float *)z.contents)[at];
                const uint8_t gotS = ((const uint8_t *)st.contents)[at];
                if (fabsf(gotZ - wantZ) > 1e-4f || gotS != wantS) {
                    fprintf(stderr, "FAIL separate slice %lu at %lu,%lu: depth %g want %g, stencil %u want %u\n",
                            (unsigned long)l, (unsigned long)x, (unsigned long)y, gotZ, wantZ, gotS, wantS);
                    return NO;
                }
            }
    return YES;
}

int main(int argc, const char **argv) {
    if (argc != 2) return 2;
    alarm(60);
    @autoreleasepool {
        NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
        NSError *error = nil;
        if (![bundle loadAndReturnError:&error]) return 1;
        id<MTLDevice> device = [[bundle classNamed:@"GarnetDevice"] createDefaultDeviceWithError:&error];
        if (!device) return 1;
        for (NSNumber *f in @[@(MTLPixelFormatStencil8), @(MTLPixelFormatDepth32Float_Stencil8),
                              @(MTLPixelFormatDepth24Unorm_Stencil8)]) {
            BOOL ok = run(device, f.unsignedIntegerValue);
            printf("stencil format=%lu %s\n", f.unsignedLongValue, ok ? "PASS" : "FAIL");
            if (!ok) return 1;
        }
        for (NSUInteger samples = 1; samples <= 4; samples *= 4)
            for (int f = 0; f < 2; ++f) {
                const MTLPixelFormat format = f ? MTLPixelFormatDepth16Unorm : MTLPixelFormatDepth32Float;
                const NSUInteger slices[3][2] = {{0, 0}, {1, 2}, {2, 0}};
                for (int i = 0; i < 3; ++i) {
                    BOOL ok = separate(device, format, samples, slices[i][0], slices[i][1]);
                    printf("separate depth/stencil format=%lu samples=%lu slices=%lu,%lu %s\n",
                           (unsigned long)format, (unsigned long)samples, (unsigned long)slices[i][0],
                           (unsigned long)slices[i][1], ok ? "PASS" : "FAIL");
                    if (!ok) return 1;
                }
            }
        if (!testRenderIndices(device)) return 1;
        puts("render large binding indices 6/6 PASS");
        return 0;
    }
}
