/*
 * test-metal3-counters-amp.m - Live macOS Metal 3 fixture testing timestamp counter sampling
 * (compute/blit/render pass boundaries, unsampled MTLCounterErrorValue, Private/OOB rejections,
 * calibrated sampleTimestamps:) and vertex amplification (baseline count=1 fail-closed when
 * count=2 is unsupported, or 2-slice layered RT when count=2 is advertised).
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

@interface NSObject (GarnetTestCounterDeviceInit)
+ (nullable id<MTLDevice>)createDefaultDeviceWithError:(NSError **)error;
@end

static id<MTLDevice> pick_device(int argc, const char **argv) {
    if (argc >= 2 && argv[1] && argv[1][0] != '\0') {
        if (strcmp(argv[1], "--reference") == 0) {
            return MTLCreateSystemDefaultDevice();
        }
        NSString *bundlePath = [NSString stringWithUTF8String:argv[1]];
        NSBundle *bundle = [NSBundle bundleWithPath:bundlePath];
        if (!bundle || ![bundle load]) {
            fprintf(stderr, "COUNTERS_AMP_FAIL failed to load bundle %s\n", argv[1]);
            return nil;
        }
        Class cls = [bundle principalClass];
        if (!cls) cls = NSClassFromString(@"GarnetDevice");
        if (!cls) {
            fprintf(stderr, "COUNTERS_AMP_FAIL missing GarnetDevice class in %s\n", argv[1]);
            return nil;
        }
        if ([cls respondsToSelector:@selector(createDefaultDeviceWithError:)]) {
            NSError *err = nil;
            id<MTLDevice> d = [cls createDefaultDeviceWithError:&err];
            if (!d) {
                fprintf(stderr, "COUNTERS_AMP_FAIL createDefaultDeviceWithError: %s\n",
                        err.localizedDescription.UTF8String);
            }
            return d;
        }
        id<MTLDevice> d = [[cls alloc] init];
        if (d && [d respondsToSelector:sel_registerName("initLimits")]) {
            ((void (*)(id, SEL))objc_msgSend)(d, sel_registerName("initLimits"));
        }
        return d;
    }
    for (id<MTLDevice> d in MTLCopyAllDevices()) {
        if ([d.name containsString:@"Garnet"] || [d.name containsString:@"Radeon"]) return d;
    }
    return MTLCreateSystemDefaultDevice();
}

static NSString *const kCounterAmpSrc =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
    @"struct VOut {\n"
    @"    float4 pos [[position]];\n"
    @"    float4 col;\n"
    @"};\n"
    @"vertex VOut vs_one(uint vid [[vertex_id]]) {\n"
    @"    float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
    @"    VOut o;\n"
    @"    o.pos = float4(p[vid], 0.0, 1.0);\n"
    @"    o.col = float4(1,0,0,1);\n"
    @"    return o;\n"
    @"}\n"
    @"fragment float4 fs_one(VOut in [[stage_in]]) { return in.col; }\n"
    @"kernel void cs_burn(device uint *buf [[buffer(0)]], uint tid [[thread_position_in_grid]]) {\n"
    @"    uint acc = tid; for (uint i = 0; i < 64; ++i) acc = acc * 1664525u + 1013904223u;\n"
    @"    buf[tid] = acc;\n"
    @"}\n";

static NSString *const kAmp2Src =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
    @"struct AmpOut {\n"
    @"    float4 pos [[position]];\n"
    @"    uint layer [[render_target_array_index]];\n"
    @"    float4 col;\n"
    @"};\n"
    @"vertex AmpOut vs_amp(uint vid [[vertex_id]], ushort amp_id [[amplification_id]]) {\n"
    @"    float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
    @"    AmpOut o;\n"
    @"    o.pos = float4(p[vid], 0.0, 1.0);\n"
    @"    o.layer = (uint)amp_id;\n"
    @"    o.col = (amp_id == 0) ? float4(1,0,0,1) : float4(0,0,1,1);\n"
    @"    return o;\n"
    @"}\n"
    @"fragment float4 fs_amp(AmpOut in [[stage_in]]) { return in.col; }\n";

static int check_ts_pair(NSData *data, const char *label) {
    if (!data || data.length < 2 * sizeof(uint64_t)) {
        fprintf(stderr, "COUNTERS_AMP_FAIL %s: missing resolved data\n", label);
        return 0;
    }
    const uint64_t *ts = (const uint64_t *)data.bytes;
    if (ts[0] == 0u || ts[0] == MTLCounterErrorValue ||
        ts[1] == 0u || ts[1] == MTLCounterErrorValue ||
        ts[1] < ts[0]) {
        fprintf(stderr, "COUNTERS_AMP_FAIL %s: timestamps=(%llu, %llu)\n",
                label, (unsigned long long)ts[0], (unsigned long long)ts[1]);
        return 0;
    }
    return 1;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        id<MTLDevice> dev = pick_device(argc, argv);
        if (!dev) { fprintf(stderr, "COUNTERS_AMP_FAIL no device\n"); return 1; }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kCounterAmpSrc options:nil error:&err];
        if (!lib) { fprintf(stderr, "COUNTERS_AMP_FAIL compile: %s\n", err.localizedDescription.UTF8String); return 1; }

        /* 1. Strict counter capability matrix & counterSet requirement (no silent skip). */
        if (![dev supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary] ||
            ![dev supportsCounterSampling:MTLCounterSamplingPointAtDispatchBoundary] ||
            ![dev supportsCounterSampling:MTLCounterSamplingPointAtBlitBoundary] ||
            ![dev supportsCounterSampling:MTLCounterSamplingPointAtDrawBoundary] ||
            [dev supportsCounterSampling:MTLCounterSamplingPointAtTileDispatchBoundary]) {
            fprintf(stderr, "COUNTERS_AMP_FAIL unexpected supportsCounterSampling matrix\n");
            return 1;
        }

        id<MTLCounterSet> tsSet = nil;
        for (id<MTLCounterSet> cs in dev.counterSets) {
            if ([cs.name isEqualToString:MTLCommonCounterSetTimestamp]) { tsSet = cs; break; }
        }
        if (!tsSet) {
            fprintf(stderr, "COUNTERS_AMP_FAIL MTLCommonCounterSetTimestamp missing from counterSets\n");
            return 1;
        }

        /* 2. Calibrated CPU/GPU sampleTimestamps: monotonic non-zero pair. */
        MTLTimestamp cpu0 = 0, gpu0 = 0, cpu1 = 0, gpu1 = 0;
        [dev sampleTimestamps:&cpu0 gpuTimestamp:&gpu0];
        [dev sampleTimestamps:&cpu1 gpuTimestamp:&gpu1];
        if (cpu0 == 0 || gpu0 == 0 || cpu1 < cpu0 || gpu1 < gpu0) {
            fprintf(stderr, "COUNTERS_AMP_FAIL sampleTimestamps cpu=(%llu,%llu) gpu=(%llu,%llu)\n",
                    (unsigned long long)cpu0, (unsigned long long)cpu1,
                    (unsigned long long)gpu0, (unsigned long long)gpu1);
            return 1;
        }

        /* 3. CounterSampleBuffer creation, Private/OOB rejections. */
        MTLCounterSampleBufferDescriptor *csd = [MTLCounterSampleBufferDescriptor new];
        csd.counterSet = tsSet;
        csd.storageMode = MTLStorageModeShared;
        csd.sampleCount = 8; /* [0,1]=compute, [2]=unsampled, [3,4]=render, [5,6]=blit */
        err = nil;
        id<MTLCounterSampleBuffer> csb = [dev newCounterSampleBufferWithDescriptor:csd error:&err];
        if (!csb) {
            fprintf(stderr, "COUNTERS_AMP_FAIL newCounterSampleBuffer Shared: %s\n",
                    err.localizedDescription.UTF8String);
            return 1;
        }
        if ([csb resolveCounterRange:NSMakeRange(6, 4)] != nil) {
            fprintf(stderr, "COUNTERS_AMP_FAIL OOB resolveCounterRange must return nil\n");
            return 1;
        }
        MTLCounterSampleBufferDescriptor *pcsd = [MTLCounterSampleBufferDescriptor new];
        pcsd.counterSet = tsSet;
        pcsd.storageMode = MTLStorageModePrivate;
        pcsd.sampleCount = 4;
        err = nil;
        id<MTLCounterSampleBuffer> pcsb = [dev newCounterSampleBufferWithDescriptor:pcsd error:&err];
        if (!pcsb || [pcsb resolveCounterRange:NSMakeRange(0, 2)] != nil) {
            fprintf(stderr, "COUNTERS_AMP_FAIL Private CSB resolveCounterRange must return nil\n");
            return 1;
        }

        id<MTLComputePipelineState> cpso =
            [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_burn"] error:&err];
        if (!cpso) { fprintf(stderr, "COUNTERS_AMP_FAIL cpso: %s\n", err.localizedDescription.UTF8String); return 1; }
        id<MTLBuffer> burnBuf = [dev newBufferWithLength:4096 options:MTLResourceStorageModePrivate];

        /* 4. Vertex Amplification check (baseline count=1; count=2 if advertised). */
        if (![dev supportsVertexAmplificationCount:1]) {
            fprintf(stderr, "COUNTERS_AMP_FAIL supportsVertexAmplificationCount:1 must be YES\n");
            return 1;
        }
        const BOOL amp2 = [dev supportsVertexAmplificationCount:2];

        id<MTLRenderPipelineState> rpso = nil;
        if (amp2) {
            err = nil;
            id<MTLLibrary> lib2 = [dev newLibraryWithSource:kAmp2Src options:nil error:&err];
            if (!lib2) { fprintf(stderr, "COUNTERS_AMP_FAIL amp2 lib: %s\n", err.localizedDescription.UTF8String); return 1; }
            MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
            rpd.vertexFunction = [lib2 newFunctionWithName:@"vs_amp"];
            rpd.fragmentFunction = [lib2 newFunctionWithName:@"fs_amp"];
            rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            rpd.maxVertexAmplificationCount = 2;
            rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
            if (!rpso) { fprintf(stderr, "COUNTERS_AMP_FAIL amp2 rpso: %s\n", err.localizedDescription.UTF8String); return 1; }
        } else {
            /* Fail-closed verification: maxVertexAmplificationCount = 2 must be rejected. */
            MTLRenderPipelineDescriptor *badRpd = [MTLRenderPipelineDescriptor new];
            badRpd.vertexFunction = [lib newFunctionWithName:@"vs_one"];
            badRpd.fragmentFunction = [lib newFunctionWithName:@"fs_one"];
            badRpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            badRpd.maxVertexAmplificationCount = 2;
            err = nil;
            id<MTLRenderPipelineState> badPso = [dev newRenderPipelineStateWithDescriptor:badRpd error:&err];
            if (badPso != nil || err == nil) {
                fprintf(stderr, "COUNTERS_AMP_FAIL maxVertexAmplificationCount=2 must fail closed\n");
                return 1;
            }
            MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
            rpd.vertexFunction = [lib newFunctionWithName:@"vs_one"];
            rpd.fragmentFunction = [lib newFunctionWithName:@"fs_one"];
            rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            rpd.maxVertexAmplificationCount = 1;
            err = nil;
            rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
            if (!rpso) { fprintf(stderr, "COUNTERS_AMP_FAIL amp1 rpso: %s\n", err.localizedDescription.UTF8String); return 1; }
        }

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.textureType = amp2 ? MTLTextureType2DArray : MTLTextureType2D;
        td.arrayLength = amp2 ? 2 : 1;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> arrTex = [dev newTextureWithDescriptor:td];
        id<MTLBuffer> rb0 = [dev newBufferWithLength:256 * 16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> rb1 = amp2 ? [dev newBufferWithLength:256 * 16 options:MTLResourceStorageModeShared] : nil;

        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLComputePassDescriptor *cp = [MTLComputePassDescriptor computePassDescriptor];
        cp.sampleBufferAttachments[0].sampleBuffer = csb;
        cp.sampleBufferAttachments[0].startOfEncoderSampleIndex = 0;
        cp.sampleBufferAttachments[0].endOfEncoderSampleIndex = 1;
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoderWithDescriptor:cp];
        [ce setComputePipelineState:cpso];
        [ce setBuffer:burnBuf offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(1024, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = arrTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        if (amp2) rp.renderTargetArrayLength = 2;
        rp.sampleBufferAttachments[0].sampleBuffer = csb;
        rp.sampleBufferAttachments[0].startOfVertexSampleIndex = 3;
        rp.sampleBufferAttachments[0].endOfFragmentSampleIndex = 4;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:rpso];
        if (amp2) {
            /* Shader already sets o.layer = (uint)amp_id; keep offset 0 so slice1 stays in bounds. */
            MTLVertexAmplificationViewMapping maps[2] = { { 0, 0 }, { 0, 0 } };
            [re setVertexAmplificationCount:2 viewMappings:maps];
        } else {
            [re setVertexAmplificationCount:1 viewMappings:nil];
        }
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];

        MTLBlitPassDescriptor *bp = [MTLBlitPassDescriptor blitPassDescriptor];
        bp.sampleBufferAttachments[0].sampleBuffer = csb;
        bp.sampleBufferAttachments[0].startOfEncoderSampleIndex = 5;
        bp.sampleBufferAttachments[0].endOfEncoderSampleIndex = 6;
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoderWithDescriptor:bp];
        [be copyFromTexture:arrTex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                 sourceSize:MTLSizeMake(16, 16, 1) toBuffer:rb0 destinationOffset:0
          destinationBytesPerRow:256 destinationBytesPerImage:256 * 16];
        if (amp2) {
            [be copyFromTexture:arrTex sourceSlice:1 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                     sourceSize:MTLSizeMake(16, 16, 1) toBuffer:rb1 destinationOffset:0
              destinationBytesPerRow:256 destinationBytesPerImage:256 * 16];
        }
        [be endEncoding];

        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
            fprintf(stderr, "COUNTERS_AMP_FAIL cb status=%lu err=%s\n",
                    (unsigned long)cb.status, cb.error.localizedDescription.UTF8String);
            return 1;
        }

        /* Verify compute (0,1), unsampled (2 == MTLCounterErrorValue), render (3,4), blit (5,6). */
        if (!check_ts_pair([csb resolveCounterRange:NSMakeRange(0, 2)], "compute") ||
            !check_ts_pair([csb resolveCounterRange:NSMakeRange(3, 2)], "render") ||
            !check_ts_pair([csb resolveCounterRange:NSMakeRange(5, 2)], "blit")) {
            return 1;
        }
        NSData *unsampled = [csb resolveCounterRange:NSMakeRange(2, 1)];
        if (!unsampled || unsampled.length != sizeof(uint64_t) ||
            *(const uint64_t *)unsampled.bytes != MTLCounterErrorValue) {
            fprintf(stderr, "COUNTERS_AMP_FAIL unsampled slot 2 must be MTLCounterErrorValue\n");
            return 1;
        }

        const uint8_t *p0 = (const uint8_t *)rb0.contents + 4 * 256 + 4 * 4;
        if (p0[0] < 250 || p0[2] > 4) {
            fprintf(stderr, "COUNTERS_AMP_FAIL slice0=(%u,%u,%u)\n", p0[0], p0[1], p0[2]);
            return 1;
        }
        if (amp2) {
            const uint8_t *p1 = (const uint8_t *)rb1.contents + 4 * 256 + 4 * 4;
            if (p1[0] > 4 || p1[2] < 250) {
                fprintf(stderr, "COUNTERS_AMP_FAIL slice1=(%u,%u,%u)\n", p1[0], p1[1], p1[2]);
                return 1;
            }
        }
        printf("METAL3_COUNTERS_AMP_PASS counters=1 amp_views=%d\n", amp2 ? 2 : 1);
    }
    return 0;
}
