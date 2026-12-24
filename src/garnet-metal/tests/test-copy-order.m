/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Copies, dispatches and render passes that each read what the one before them wrote, all in one
 * command buffer. A missing dependency shows up as a wrong value; the time shows whether the CPU
 * waits at every change between copying and other work.
 *
 * Usage: test-copy-order [bundle]
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void step(device uint *a [[buffer(0)]], uint i [[thread_position_in_grid]]) { a[i] += i + 1; }\n"
     "struct V { float4 p [[position]]; };\n"
     "vertex V vs(uint i [[vertex_id]]) { return {float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1)}; }\n"
     "fragment float4 fs() { return float4(1); }\n";

enum { kSide = 64, kCount = kSide * kSide, kSteps = 60 };
static id<MTLDevice> gDevice;
static id<MTLCommandQueue> gQueue;

static id<MTLTexture> texture(MTLTextureType type, NSUInteger width, NSUInteger height, NSUInteger depth) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor new];
    d.textureType = type;
    d.pixelFormat = MTLPixelFormatR32Uint;
    d.width = width;
    d.height = height;
    d.depth = depth;
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageShaderRead;
    return [gDevice newTextureWithDescriptor:d];
}

/* Runs `encode` four times and prints the best time. */
static BOOL measure(const char *name, void (^encode)(id<MTLCommandBuffer>), BOOL (^check)(void)) {
    double best = 1e9;
    for (int round = 0; round < 4; ++round) {
        const CFAbsoluteTime start = CFAbsoluteTimeGetCurrent();
        id<MTLCommandBuffer> cb = [gQueue commandBuffer];
        encode(cb);
        [cb commit];
        [cb waitUntilCompleted];
        best = MIN(best, (CFAbsoluteTimeGetCurrent() - start) * 1e3);
        if (cb.status != MTLCommandBufferStatusCompleted || !check()) {
            printf("COPY_ORDER_FAIL %s: %s\n", name, cb.error.localizedDescription.UTF8String ?: "wrong contents");
            return NO;
        }
    }
    printf("%s: %.2f ms\n", name, best);
    return YES;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc > 1) {
            [[NSBundle bundleWithPath:@(argv[1])] load];
            gDevice = [NSClassFromString(@"GarnetDevice") new];
        } else {
            gDevice = MTLCreateSystemDefaultDevice();
        }
        gQueue = [gDevice newCommandQueue];
        NSError *error = nil;
        id<MTLLibrary> library = [gDevice newLibraryWithSource:kSource options:nil error:&error];
        id<MTLComputePipelineState> step =
            library ? [gDevice newComputePipelineStateWithFunction:[library newFunctionWithName:@"step"] error:&error] : nil;
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [library newFunctionWithName:@"vs"];
        pd.fragmentFunction = [library newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> draw =
            step ? [gDevice newRenderPipelineStateWithDescriptor:pd error:&error] : nil;
        if (!draw) {
            printf("COPY_ORDER_FAIL setup: %s\n", error.description.UTF8String);
            return 1;
        }
        const NSUInteger bytes = kCount * 4;
        id<MTLBuffer> a = [gDevice newBufferWithLength:bytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [gDevice newBufferWithLength:bytes + 16 options:MTLResourceStorageModeShared];
        void (^dispatch)(id<MTLCommandBuffer>) = ^(id<MTLCommandBuffer> cb) {
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:step];
            [e setBuffer:a offset:0 atIndex:0];
            [e dispatchThreads:MTLSizeMake(kCount, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [e endEncoding];
        };
        BOOL (^sums)(void) = ^{
            const uint32_t *v = a.contents;
            for (uint32_t i = 0; i < kCount; ++i)
                if (v[i] != (i + 1) * kSteps) return NO;
            return YES;
        };
        BOOL ok = YES;

        ok &= measure("buffer copies between dispatches", ^(id<MTLCommandBuffer> cb) {
            memset(a.contents, 0, bytes);
            for (int s = 0; s < kSteps; ++s) {
                dispatch(cb);
                id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
                [e copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:4 size:bytes];
                [e fillBuffer:a range:NSMakeRange(0, bytes) value:0xff];
                [e copyFromBuffer:b sourceOffset:4 toBuffer:a destinationOffset:0 size:bytes];
                [e endEncoding];
            }
        }, sums);

        for (int volume = 0; volume < 2; ++volume) {
            const MTLSize size = volume ? MTLSizeMake(16, 16, 16) : MTLSizeMake(kSide, kSide, 1);
            const MTLTextureType type = volume ? MTLTextureType3D : MTLTextureType2D;
            id<MTLTexture> t0 = texture(type, size.width, size.height, size.depth);
            id<MTLTexture> t1 = texture(type, size.width, size.height, size.depth);
            const NSUInteger row = size.width * 4, image = row * size.height;
            ok &= measure(volume ? "volume copies between dispatches" : "texture copies between dispatches",
                          ^(id<MTLCommandBuffer> cb) {
                memset(a.contents, 0, bytes);
                for (int s = 0; s < kSteps; ++s) {
                    dispatch(cb);
                    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
                    [e copyFromBuffer:a sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:image
                           sourceSize:size toTexture:t0 destinationSlice:0 destinationLevel:0
                    destinationOrigin:MTLOriginMake(0, 0, 0)];
                    [e copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                            sourceSize:size toTexture:t1 destinationSlice:0 destinationLevel:0
                     destinationOrigin:MTLOriginMake(0, 0, 0)];
                    [e copyFromTexture:t1 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                            sourceSize:size toBuffer:a destinationOffset:0 destinationBytesPerRow:row
              destinationBytesPerImage:image];
                    [e endEncoding];
                }
            }, sums);
        }

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:kSide height:kSide mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> target = [gDevice newTextureWithDescriptor:td];
        id<MTLBuffer> frames = [gDevice newBufferWithLength:bytes * kSteps options:MTLResourceStorageModeShared];
        id<MTLBuffer> visible = [gDevice newBufferWithLength:8 * kSteps options:MTLResourceStorageModeShared];
        for (int query = 0; query < 2; ++query) {
            ok &= measure(query ? "read back render passes with occlusion queries" : "read back render passes",
                          ^(id<MTLCommandBuffer> cb) {
                memset(frames.contents, 0, frames.length);
                memset(visible.contents, 0, visible.length);
                for (int s = 0; s < kSteps; ++s) {
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = target;
                    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rp.colorAttachments[0].clearColor = MTLClearColorMake((s + 1) / 255.0, 0, 0, 1);
                    if (query) rp.visibilityResultBuffer = visible;
                    id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:rp];
                    if (query) {
                        [r setRenderPipelineState:draw];
                        [r setVisibilityResultMode:MTLVisibilityResultModeCounting offset:s * 8];
                        [r setScissorRect:(MTLScissorRect){0, 0, s + 1, 1}];
                        [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    }
                    [r endEncoding];
                    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
                    [e copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                            sourceSize:MTLSizeMake(kSide, kSide, 1) toBuffer:frames destinationOffset:s * bytes
                destinationBytesPerRow:kSide * 4 destinationBytesPerImage:bytes];
                    [e endEncoding];
                }
            }, ^BOOL {
                const uint32_t *v = frames.contents;
                const uint64_t *n = visible.contents;
                for (uint32_t s = 0; s < kSteps; ++s) {
                    if (query && n[s] != s + 1) return NO;
                    for (uint32_t i = 0; i < kCount; ++i) {
                        const BOOL covered = query && i <= s;
                        if (v[s * kCount + i] != (covered ? 0xffffffffu : 0xff000000u | (s + 1))) return NO;
                    }
                }
                return YES;
            });
        }

        /* More dispatches with bindings of their own than one submission can hold. */
        const uint32_t many = 3000;
        id<MTLBuffer> slots = [gDevice newBufferWithLength:many * 256 options:MTLResourceStorageModeShared];
        ok &= measure("3000 dispatches", ^(id<MTLCommandBuffer> cb) {
            memset(slots.contents, 0, slots.length);
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:step];
            for (uint32_t s = 0; s < many; ++s) {
                [e setBuffer:slots offset:s * 256 atIndex:0];
                [e dispatchThreads:MTLSizeMake(5, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
            }
            [e endEncoding];
        }, ^BOOL {
            const uint32_t *v = slots.contents;
            for (uint32_t i = 0; i < many * 64; ++i)
                if (v[i] != (i % 64 < 5 ? i % 64 + 1 : 0)) return NO;
            return YES;
        });

        const NSUInteger side = 4096;
        id<MTLBuffer> pixels = [gDevice newBufferWithLength:side * side * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> back = [gDevice newBufferWithLength:pixels.length options:MTLResourceStorageModeShared];
        uint32_t *p = pixels.contents;
        for (uint32_t i = 0; i < side * side; ++i) p[i] = i * 2654435761u;
        id<MTLTexture> large = texture(MTLTextureType2D, side, side, 1);
        ok &= measure("64 MB upload and read back", ^(id<MTLCommandBuffer> cb) {
           
            id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
            [e copyFromBuffer:pixels sourceOffset:0 sourceBytesPerRow:side * 4 sourceBytesPerImage:0
                   sourceSize:MTLSizeMake(side, side, 1) toTexture:large destinationSlice:0 destinationLevel:0
            destinationOrigin:MTLOriginMake(0, 0, 0)];
            [e copyFromTexture:large sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                    sourceSize:MTLSizeMake(side, side, 1) toBuffer:back destinationOffset:0
        destinationBytesPerRow:side * 4 destinationBytesPerImage:0];
            [e endEncoding];
        }, ^BOOL { return !memcmp(pixels.contents, back.contents, back.length); });

        printf(ok ? "COPY_ORDER_PASS\n" : "COPY_ORDER_FAIL\n");
        return ok ? 0 : 1;
    }
}
