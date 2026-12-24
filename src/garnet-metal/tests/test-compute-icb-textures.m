/*
 * test-compute-icb-textures.m - kernels in a compute indirect command buffer read
 * and write textures, take a sampler argument and hold a constexpr sampler. The
 * commands use two pipelines, and must leave what direct dispatches leave.
 * Usage: test-compute-icb-textures [bundle]
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <stdio.h>
#include <string.h>

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "ICB_TEXTURES_FAIL %s\n", what);                                       \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

static NSString *const kSrc =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
    @"kernel void sampled(texture2d<float> src [[texture(0)]], sampler s [[sampler(0)]],\n"
    @"    device float4 *out [[buffer(0)]], constant uint &k [[buffer(1)]],\n"
    @"    uint i [[thread_position_in_grid]]) {\n"
    @"    constexpr sampler fixed(coord::pixel, address::clamp_to_edge, filter::nearest);\n"
    @"    out[i] = src.sample(s, float2((i + 0.5) / 4.0, 0.5), level(0))\n"
    @"           + src.sample(fixed, float2(float(i + k) + 0.5, 0.5), level(0)) * 2.0;\n"
    @"}\n"
    @"kernel void copied(texture2d<float> src [[texture(0)]],\n"
    @"    texture2d<float, access::write> dst [[texture(1)]], constant uint &row [[buffer(1)]],\n"
    @"    uint i [[thread_position_in_grid]]) {\n"
    @"    dst.write(src.read(uint2(3 - i, 0)), uint2(i, row));\n"
    @"}\n";

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        id<MTLDevice> dev = nil;
        if (argc == 2) {
            CHECK([[NSBundle bundleWithPath:@(argv[1])] load], "bundle");
            dev = [[NSClassFromString(@"GarnetDevice") alloc] init];
            if ([(id)dev respondsToSelector:sel_registerName("initLimits")])
                ((void (*)(id, SEL))objc_msgSend)(dev, sel_registerName("initLimits"));
        } else {
            dev = MTLCreateSystemDefaultDevice();
        }
        CHECK(dev, "device");
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSrc options:nil error:&error];
        CHECK(lib, error.localizedDescription.UTF8String);
        id<MTLComputePipelineState> pso[2];
        NSString *const names[2] = { @"sampled", @"copied" };
        for (int i = 0; i < 2; ++i) {
            MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
            d.computeFunction = [lib newFunctionWithName:names[i]];
            d.supportIndirectCommandBuffers = YES;
            pso[i] = [dev newComputePipelineStateWithDescriptor:d options:0 reflection:nil
                                                          error:&error];
            CHECK(pso[i], error.localizedDescription.UTF8String);
        }

        MTLTextureDescriptor *td = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:1
                                     mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td];
        uint8_t texels[16];
        for (int i = 0; i < 16; ++i) texels[i] = (uint8_t)(8 + i * 7);
        [src replaceRegion:MTLRegionMake2D(0, 0, 4, 1) mipmapLevel:0 withBytes:texels bytesPerRow:16];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.supportArgumentBuffers = NO;
        id<MTLSamplerState> sampler = [dev newSamplerStateWithDescriptor:sd];

        const uint32_t numbers[2] = { 1, 1 };
        id<MTLBuffer> k0 = [dev newBufferWithBytes:&numbers[0] length:4 options:0];
        id<MTLBuffer> k1 = [dev newBufferWithBytes:&numbers[1] length:4 options:0];
        static float results[2][4 * 4];
        static uint8_t written[2][4 * 2 * 4];
        for (int indirect = 0; indirect < 2; ++indirect) {
            id<MTLBuffer> out = [dev newBufferWithLength:sizeof(results[0]) options:0];
            td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                   width:4 height:2 mipmapped:NO];
            td.storageMode = MTLStorageModeShared;
            td.usage = MTLTextureUsageShaderWrite;
            id<MTLTexture> dst = [dev newTextureWithDescriptor:td];
            id<MTLIndirectCommandBuffer> icb = nil;
            if (indirect) {
                MTLIndirectCommandBufferDescriptor *desc = [MTLIndirectCommandBufferDescriptor new];
                desc.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
                desc.inheritPipelineState = NO;
                desc.inheritBuffers = NO;
                desc.maxKernelBufferBindCount = 2;
                icb = [dev newIndirectCommandBufferWithDescriptor:desc maxCommandCount:2 options:0];
                CHECK(icb, "indirect command buffer");
                for (int i = 0; i < 2; ++i) {
                    id<MTLIndirectComputeCommand> c = [icb indirectComputeCommandAtIndex:i];
                    [c setComputePipelineState:pso[i]];
                    if (i == 0) [c setKernelBuffer:out offset:0 atIndex:0];
                    [c setKernelBuffer:i ? k1 : k0 offset:0 atIndex:1];
                    [c concurrentDispatchThreadgroups:MTLSizeMake(1, 1, 1)
                                threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
                }
            }
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setTexture:src atIndex:0];
            [enc setTexture:dst atIndex:1];
            [enc setSamplerState:sampler atIndex:0];
            if (indirect) {
                [enc useResource:out usage:MTLResourceUsageWrite];
                [enc useResource:k0 usage:MTLResourceUsageRead];
                [enc useResource:k1 usage:MTLResourceUsageRead];
                [enc executeCommandsInBuffer:icb withRange:NSMakeRange(0, 2)];
            } else {
                for (int i = 0; i < 2; ++i) {
                    [enc setComputePipelineState:pso[i]];
                    if (i == 0) [enc setBuffer:out offset:0 atIndex:0];
                    [enc setBuffer:i ? k1 : k0 offset:0 atIndex:1];
                    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1)
                        threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
                }
            }
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error,
                  cb.error.localizedDescription.UTF8String ?: "command buffer");
            memcpy(results[indirect], out.contents, sizeof(results[0]));
            [dst getBytes:written[indirect] bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 4, 2)
                mipmapLevel:0];
        }
        fprintf(stderr, "direct %.3f %.3f %u indirect %.3f %.3f %u\n", results[0][0],
                results[0][5], written[0][16], results[1][0], results[1][5], written[1][16]);
        CHECK(results[0][0] > 0.1f && written[0][16] == texels[12], "direct dispatch results");
        CHECK(memcmp(results[0], results[1], sizeof(results[0])) == 0, "sampled values differ");
        CHECK(memcmp(written[0], written[1], sizeof(written[0])) == 0, "written texels differ");
    }
    printf("ICB_TEXTURES_PASS\n");
    return 0;
}
