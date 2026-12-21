// SPDX-License-Identifier: MIT
// A fully backed texture must report resident for every in-bounds sparse operation.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <unistd.h>

@interface NSObject (GarnetSparseRead)
+ (id)createDefaultDeviceWithError:(NSError **)error;
@end

enum { Side = 8, Count = Side*Side };
typedef struct { float color[4][4]; uint32_t resident[4]; } Sample;

static BOOL run(id<MTLDevice> device) {
    NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
       "struct Sample { float4 a,b,c,d; uint4 resident; };\n"
       "kernel void probe(texture2d<float> t [[texture(0)]], texture2d<half> h [[texture(1)]],"
       " sampler s [[sampler(0)]], device Sample *out [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {"
       " float2 uv=(float2(p)+0.5f)/8.0f;"
       " auto a=t.sparse_read(p); auto b=t.sparse_sample(s,uv);"
       " auto c=h.sparse_read(p); auto d=h.sparse_sample(s,uv);"
       " out[p.y*8+p.x]={a.value(), b.value(), float4(c.value()), float4(d.value()),"
       " uint4(a.resident(),b.resident(),c.resident(),d.resident())}; }";
    NSError *e = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&e];
    if (!lib) { NSLog(@"sparse library %@", e); return NO; }
    id<MTLFunction> fn = [lib newFunctionWithName:@"probe"];
    if (!fn) return NO;
    id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:fn error:&e];
    if (!pipeline) { NSLog(@"sparse pipeline %@", e); return NO; }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
        width:Side height:Side mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [device newTextureWithDescriptor:td];
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest;
    sd.normalizedCoordinates = YES;
    id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:sd];
    id<MTLBuffer> output = [device newBufferWithLength:(Count + 2)*sizeof(Sample) options:0];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    if (!enc || !output.contents || !sampler || !t) return NO;
    uint8_t data[Count][4];
    for (unsigned i=0; i<Count; ++i)
        for (unsigned j=0; j<4; ++j) data[i][j] = (uint8_t)(31*i+7*j+3);
    [t replaceRegion:MTLRegionMake2D(0,0,Side,Side) mipmapLevel:0 withBytes:data bytesPerRow:4*Side];
    memset(output.contents, 0xa5, output.length);
    [enc setComputePipelineState:pipeline];
    [enc setTexture:t atIndex:0];
    [enc setTexture:t atIndex:1];
    [enc setSamplerState:sampler atIndex:0];
    [enc setBuffer:output offset:sizeof(Sample) atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(Side,Side,1)];
    [enc endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
    if (cmd.status != MTLCommandBufferStatusCompleted || cmd.error) {
        NSLog(@"sparse read %@",cmd.error);
        return NO;
    }
    Sample result[Count + 2];
    memcpy(result, output.contents, sizeof(result));
    for (unsigned i=0; i<sizeof(Sample); ++i)
        if (((uint8_t *)&result[0])[i] != 0xa5 || ((uint8_t *)&result[Count+1])[i] != 0xa5) return NO;
    unsigned wrongFlags = 0, wrongColors = 0;
    for (unsigned i=0; i<Count; ++i) {
        const Sample *r = &result[i+1];
        for (unsigned k=0; k<4; ++k) {
            wrongFlags += r->resident[k] != 1;
            for (unsigned j=0; j<4; ++j) {
                const float expected = data[i][j] / 255.0f;
                if (!(fabsf(r->color[k][j] - expected) <= 0.0005f)) ++wrongColors;
            }
        }
    }
    printf("sparse_read/sparse_sample float+half resident errors=%u/256 color errors=%u/1024 guards=ok\n",
           wrongFlags, wrongColors);
    return !wrongFlags && !wrongColors;
}

int main(int argc, const char **argv) {
    if (argc != 2) return 2;
    alarm(45);
    @autoreleasepool {
        NSError *e = nil;
        id<MTLDevice> device = nil;
        if (!strcmp(argv[1],"--reference")) device = MTLCreateSystemDefaultDevice();
        else {
            NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
            if (![bundle loadAndReturnError:&e]) return 2;
            device = [[bundle classNamed:@"GarnetDevice"] createDefaultDeviceWithError:&e];
        }
        if (!device) return 2;
        return run(device) ? 0 : 1;
    }
}
