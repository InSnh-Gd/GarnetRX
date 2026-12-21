// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

@interface NSObject (NativeComputeTextureDevice)
+ (id)createDefaultDeviceWithError:(NSError **)error;
@end

enum {
    kTextureSide = 16,
    kOutputCount = kTextureSide * kTextureSide,
};

static int fail(const char *message) {
    fprintf(stderr, "NATIVE_COMPUTE_TEXTURES_FAIL %s\n", message);
    return 1;
}

int main(int argc, const char **argv) {
    if (argc != 2) {
        fprintf(stderr, "NATIVE_COMPUTE_TEXTURES_USAGE expected --reference or absolute bundle path\n");
        return 2;
    }
    BOOL reference = !strcmp(argv[1], "--reference");
    if (!reference && argv[1][0] != '/') {
        fprintf(stderr, "NATIVE_COMPUTE_TEXTURES_USAGE expected --reference or absolute bundle path\n");
        return 2;
    }

    alarm(60);
    @autoreleasepool {
        @try {
            NSError *error = nil;
            id<MTLDevice> device = nil;
            if (reference) {
                device = MTLCreateSystemDefaultDevice();
                if (device == nil) {
                    return fail("reference device unavailable");
                }
            } else {
                NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
                if (bundle == nil || ![bundle loadAndReturnError:&error]) {
                    fprintf(stderr, "NATIVE_COMPUTE_TEXTURES_FAIL bundle load: %s\n",
                        error.localizedDescription.UTF8String ?: "unknown");
                    return 1;
                }
                Class deviceClass = [bundle classNamed:@"GarnetDevice"];
                if (deviceClass == nil) {
                    return fail("GarnetDevice class unavailable");
                }
                device = [deviceClass createDefaultDeviceWithError:&error];
                if (device == nil) {
                    fprintf(stderr, "NATIVE_COMPUTE_TEXTURES_FAIL createDefaultDeviceWithError: %s\n",
                        error.localizedDescription.UTF8String ?: "unknown");
                    return 1;
                }
            }

            id<MTLCommandQueue> queue = [device newCommandQueue];
            NSString *source =
                @"#include <metal_stdlib>\n"
                 "using namespace metal;\n"
                 "kernel void accumulate_texture(texture2d<uint, access::read> t [[texture(0)]],\n"
                 "                               device uint *out [[buffer(0)]],\n"
                 "                               uint2 xy [[thread_position_in_grid]]) {\n"
                 "    uint i = xy.y * 16u + xy.x;\n"
                 "    out[i] = out[i] * 3u + t.read(xy).x;\n"
                 "}\n";
            MTLCompileOptions *options = [MTLCompileOptions new];
            options.languageVersion = MTLLanguageVersion2_1;
            id<MTLLibrary> library = [device newLibraryWithSource:source options:options error:&error];
            if (library == nil) {
                fprintf(stderr, "NATIVE_COMPUTE_TEXTURES_FAIL shader compile: %s\n",
                    error.localizedDescription.UTF8String ?: "unknown");
                return 1;
            }
            id<MTLFunction> function = [library newFunctionWithName:@"accumulate_texture"];
            if (function == nil) {
                return fail("shader function unavailable");
            }
            id<MTLComputePipelineState> pipeline =
                [device newComputePipelineStateWithFunction:function error:&error];
            if (pipeline == nil) {
                fprintf(stderr, "NATIVE_COMPUTE_TEXTURES_FAIL pipeline creation: %s\n",
                    error.localizedDescription.UTF8String ?: "unknown");
                return 1;
            }

            MTLTextureDescriptor *textureDescriptor =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Uint
                    width:kTextureSide height:kTextureSide mipmapped:NO];
            textureDescriptor.storageMode = MTLStorageModeShared;
            textureDescriptor.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> textures[2] = {
                [device newTextureWithDescriptor:textureDescriptor],
                [device newTextureWithDescriptor:textureDescriptor],
            };
            if (textures[0] == nil || textures[1] == nil) {
                return fail("texture allocation unavailable");
            }
            static const uint8_t kTextureConstants[2][4] = {
                {0x11, 0x22, 0x33, 0x44},
                {0x55, 0x66, 0x77, 0x88},
            };
            uint8_t pixels[kOutputCount * 4];
            for (unsigned textureIndex = 0; textureIndex < 2; ++textureIndex) {
                for (NSUInteger pixel = 0; pixel < kOutputCount; ++pixel) {
                    memcpy(pixels + pixel * 4, kTextureConstants[textureIndex], 4);
                }
                [textures[textureIndex] replaceRegion:MTLRegionMake2D(0, 0, kTextureSide, kTextureSide)
                    mipmapLevel:0 withBytes:pixels bytesPerRow:kTextureSide * 4];
            }

            id<MTLBuffer> output = [device newBufferWithLength:kOutputCount * sizeof(uint32_t)
                options:MTLResourceStorageModeShared];
            if (!output.contents) {
                return fail("output buffer unavailable");
            }
            memset(output.contents, 0, kOutputCount * sizeof(uint32_t));

            id<MTLCommandBuffer> command = [queue commandBuffer];
            id<MTLComputeCommandEncoder> encoder = [command computeCommandEncoder];
            if (![encoder respondsToSelector:@selector(setTexture:atIndex:)])
                return fail("unsupported setTexture:atIndex:");
            if (![encoder respondsToSelector:@selector(memoryBarrierWithScope:)])
                return fail("unsupported memoryBarrierWithScope:");

            [encoder setComputePipelineState:pipeline];
            [encoder setBuffer:output offset:0 atIndex:0];
            MTLSize threadgroups = MTLSizeMake(kTextureSide, kTextureSide, 1);
            MTLSize threadsPerThreadgroup = MTLSizeMake(1, 1, 1);
            [encoder setTexture:textures[0] atIndex:0];
            [encoder dispatchThreadgroups:threadgroups threadsPerThreadgroup:threadsPerThreadgroup];
            [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers];
            [encoder setTexture:textures[1] atIndex:0];
            [encoder dispatchThreadgroups:threadgroups threadsPerThreadgroup:threadsPerThreadgroup];
            [encoder endEncoding];
            [command commit];
            [command waitUntilCompleted];

            if (command.status != MTLCommandBufferStatusCompleted || command.error != nil) {
                fprintf(stderr, "NATIVE_COMPUTE_TEXTURES_FAIL command status=%d error=%s\n",
                    (int)command.status,
                    command.error.localizedDescription.UTF8String ?: "none");
                return 1;
            }

            uint32_t expected = 0;
            expected = expected * 3u + kTextureConstants[0][0];
            expected = expected * 3u + kTextureConstants[1][0];
            const uint32_t *values = (const uint32_t *)output.contents;
            for (NSUInteger index = 0; index < kOutputCount; ++index) {
                if (values[index] != expected) {
                    fprintf(stderr, "NATIVE_COMPUTE_TEXTURES_FAIL index=%lu got=%u expected=%u\n",
                        (unsigned long)index, values[index], expected);
                    return 1;
                }
            }

            printf("NATIVE_COMPUTE_TEXTURES_PASS outputs=%d expected=%u dispatches=2\n",
                kOutputCount, expected);
            return 0;
        } @catch (NSException *exception) {
            fprintf(stderr, "NATIVE_COMPUTE_TEXTURES_FAIL exception %s: %s\n",
                exception.name.UTF8String, exception.reason.UTF8String ?: "unknown");
            return 1;
        }
    }
}
