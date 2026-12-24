// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

@interface NSObject (ComputeProbe)
+ (id)createDefaultDeviceWithError:(NSError **)error;
@end

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static int probe(id<MTLDevice> device, BOOL reference) {
    NSError *error = nil;
    id<MTLCommandQueue> queue = [device newCommandQueue];
    NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void paint(texture2d<float,access::write> t [[texture(3)]], uint2 p [[thread_position_in_grid]]) {"
        "  t.write(float4(float(p.x + 8*p.y + 1)/255.0f, 0, 0, 1), p); }\n"
        "kernel void fetch(texture2d<float> t [[texture(3)]], sampler s [[sampler(2)]],"
        "                  device float *out [[buffer(1)]], uint2 p [[thread_position_in_grid]]) {"
        "  out[p.x+8*p.y] = t.sample(s, (float2(p) + 0.5f) / 8.0f, level(0.0f)).x; }";
    id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&error];
    if (!lib) NSLog(@"library %@", error);
    CHECK(queue && lib);
    id<MTLComputePipelineState> paint =
        [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"paint"] error:&error];
    if (!paint) NSLog(@"paint %@", error);
    CHECK(paint);
    id<MTLComputePipelineState> fetch =
        [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fetch"] error:&error];
    if (!fetch) NSLog(@"fetch %@", error);
    CHECK(fetch);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
        width:8 height:8 mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLBuffer> result = [device newBufferWithLength:66 * sizeof(float) options:MTLResourceStorageModeShared];
    CHECK(result.contents);
    float *pixels = result.contents;
    for (int explicitBarrier = 0; explicitBarrier < 2; ++explicitBarrier) {
        for (unsigned i = 0; i < 66; ++i) pixels[i] = -1;
        id<MTLCommandBuffer> command = [queue commandBuffer];
        @autoreleasepool {
            id<MTLTexture> texture = [device newTextureWithDescriptor:td];
            id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
            id<MTLComputeCommandEncoder> encoder = [command computeCommandEncoder];
            CHECK(texture && sampler && encoder);
            id<MTLTexture> __unsafe_unretained textures[] = {texture};
            id<MTLSamplerState> __unsafe_unretained samplers[] = {sampler};
            [encoder setTextures:textures withRange:NSMakeRange(3, 1)];
            [encoder setComputePipelineState:paint];
            [encoder dispatchThreads:MTLSizeMake(8,8,1) threadsPerThreadgroup:MTLSizeMake(4,4,1)];
            if (explicitBarrier) [encoder memoryBarrierWithScope:MTLBarrierScopeTextures];
            [encoder setComputePipelineState:fetch];
            [encoder setSamplerStates:samplers withRange:NSMakeRange(2, 1)];
            [encoder setBuffer:result offset:sizeof(float) atIndex:1];
            [encoder dispatchThreads:MTLSizeMake(8,8,1) threadsPerThreadgroup:MTLSizeMake(4,4,1)];
            [encoder setTexture:nil atIndex:3];
            [encoder setSamplerState:nil atIndex:2];
            [encoder endEncoding];
        }
        [command commit];
        [command waitUntilCompleted];
        if (command.error) NSLog(@"compute %@", command.error);
        CHECK(command.status == MTLCommandBufferStatusCompleted && !command.error);
        CHECK(pixels[0] == -1 && pixels[65] == -1);
        for (unsigned i = 1; i <= 64; ++i) {
            if (!isfinite(pixels[i]) || fabsf(pixels[i] - i / 255.f) > 1.e-5f) {
                fprintf(stderr, "FAIL pixel %u received %g expected %g\n", i, pixels[i], i / 255.f);
                return 1;
            }
        }
        printf("PASS %s texture write/sample pixels=64 barrier=%d\n", reference ? "reference" : "native", explicitBarrier);
    }
    if (reference) return 0;
    id<MTLTexture> t = [device newTextureWithDescriptor:td];
    CHECK(t);
    for (int test = 0; test < 8; ++test) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        id<MTLTexture> __unsafe_unretained two[] = {t, t};
        CHECK(enc);
        switch (test) {
            case 0: [enc setTexture:t atIndex:128]; break;
            case 1: [enc setTextures:two withRange:NSMakeRange(NSUIntegerMax, 2)]; break;
            case 2: [enc setSamplerState:nil atIndex:16]; break;
            case 3: [enc setBuffer:result offset:0 atIndex:1ull << 32]; break;
            case 4: [enc setBytes:&test length:sizeof(test) atIndex:1ull << 32]; break;
            case 5: [enc setTexture:(id)result atIndex:3]; break;
            case 6: [enc memoryBarrierWithScope:(MTLBarrierScope)0]; break;
            case 7:
                [enc setComputePipelineState:paint];
                [enc setTexture:t atIndex:3];
                [enc setTexture:nil atIndex:3];
                [enc dispatchThreads:MTLSizeMake(8,8,1) threadsPerThreadgroup:MTLSizeMake(4,4,1)];
                break;
        }
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        /* Unbinding a texture is legal: the dispatch runs and its writes are dropped. */
        if (test == 7) CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error);
        else CHECK(cb.status == MTLCommandBufferStatusError && cb.error);
    }
    puts("PASS native invalid bindings=7 unbound texture=1");

    // Metal allows a resource to be made aliasable once it is encoded, as long as nothing
    // reuses its memory before the GPU is done: both batches around the fence still run.
    id<MTLTexture> first = [device newTextureWithDescriptor:td];
    id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    id<MTLFence> fence = [device newFence];
    id<MTLCommandBuffer> fail = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [fail computeCommandEncoder];
    CHECK(first && sampler && fence && enc);
    pixels[64] = -1;
    [enc setComputePipelineState:paint];
    [enc setTexture:first atIndex:3];
    [enc dispatchThreads:MTLSizeMake(8,8,1) threadsPerThreadgroup:MTLSizeMake(4,4,1)];
    [enc setComputePipelineState:fetch];
    [enc setSamplerState:sampler atIndex:2];
    [enc setBuffer:result offset:sizeof(float) atIndex:1];
    [enc dispatchThreads:MTLSizeMake(8,8,1) threadsPerThreadgroup:MTLSizeMake(4,4,1)];
    [enc updateFence:fence];
    [enc setComputePipelineState:paint];
    [enc setTexture:t atIndex:3];
    [enc dispatchThreads:MTLSizeMake(8,8,1) threadsPerThreadgroup:MTLSizeMake(4,4,1)];
    [enc endEncoding];
    [t makeAliasable];
    [fail commit];
    [fail waitUntilCompleted];
    CHECK(fail.status == MTLCommandBufferStatusCompleted && !fail.error);
    CHECK(fabsf(pixels[64] - 64.f / 255.f) < 1.e-5f);
    puts("PASS native aliasing after encoding and both batches completed");
    return 0;
}

int main(int argc, const char **argv) {
    if (argc != 2) return 2;
    alarm(60);
    @autoreleasepool {
        if (!strcmp(argv[1], "--reference")) return probe(MTLCreateSystemDefaultDevice(), YES);
        NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
        NSError *error = nil;
        CHECK([bundle loadAndReturnError:&error]);
        id<MTLDevice> device = [[bundle classNamed:@"GarnetDevice"] createDefaultDeviceWithError:&error];
        CHECK(device);
        return probe(device, NO);
    }
}
