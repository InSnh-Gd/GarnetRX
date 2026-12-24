// SPDX-License-Identifier: MIT
#import <Metal/Metal.h>
#import <Foundation/Foundation.h>
#include <math.h>
#include <stdio.h>
#include <unistd.h>

@interface NSObject (ImageProbe)
+ (id)createDefaultDeviceWithError:(NSError **)error;
- (NSError *)error;
@end

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

/* A Metal 4 commit returns before the GPU has run the work. */
API_AVAILABLE(macos(26.0))
static void run_and_wait(id<MTL4CommandQueue> queue, const id<MTL4CommandBuffer> *batch) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    MTL4CommitOptions *options = [MTL4CommitOptions new];
    [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
        (void)feedback;
        dispatch_semaphore_signal(done);
    }];
    [queue commit:batch count:1 options:options];
    dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
}

static int run(id<MTLDevice> dev) API_AVAILABLE(macos(26.0)) {
    NSError *err = nil;
    id<MTL4CommandQueue> queue = [dev newMTL4CommandQueue];
    id<MTL4CommandAllocator> allocator = [dev newCommandAllocator];
    id<MTL4CommandBuffer> cmd = [dev newCommandBuffer];
    id<MTL4Compiler> compiler = [dev newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&err];
    CHECK(queue && allocator && cmd && compiler);
    MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
    ld.source = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void probe(texture2d<float> tex [[texture(3)]], sampler s [[sampler(2)]],"
        "device float *out [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {"
        "uint i = p.x + 8*p.y; out[i] = out[i]*3.f + tex.sample(s, (float2(p)+0.5f)/8.f,level(0.f)).x; }";
    id<MTLLibrary> lib = [compiler newLibraryWithDescriptor:ld error:&err];
    CHECK(lib);
    MTL4LibraryFunctionDescriptor *fn = [MTL4LibraryFunctionDescriptor new];
    fn.name = @"probe";
    fn.library = lib;
    MTL4ComputePipelineDescriptor *pd = [MTL4ComputePipelineDescriptor new];
    pd.computeFunctionDescriptor = fn;
    id<MTLComputePipelineState> pipeline = [compiler newComputePipelineStateWithDescriptor:pd
        compilerTaskOptions:nil error:&err];
    CHECK(pipeline);
    MTL4ArgumentTableDescriptor *ad = [MTL4ArgumentTableDescriptor new];
    ad.maxBufferBindCount = 1;
    ad.maxTextureBindCount = 4;
    ad.maxSamplerStateBindCount = 3;
    ad.label = @"direct";
    id<MTL4ArgumentTable> table = [dev newArgumentTableWithDescriptor:ad error:&err];
    CHECK(table && [table.label isEqual:@"direct"]);
    ad.maxTextureBindCount = 129;
    CHECK(![dev newArgumentTableWithDescriptor:ad error:&err] && err);
    for (int i = 0; i < 3; ++i) {
        BOOL rejected = NO;
        @try {
            if (i == 0) [table setTexture:(MTLResourceID){} atIndex:4];
            if (i == 1) [table setSamplerState:(MTLResourceID){} atIndex:3];
            if (i == 2) [table setAddress:0 atIndex:1];
        } @catch (NSException *ex) {
            rejected = [ex.name isEqual:NSInvalidArgumentException];
        }
        CHECK(rejected);
    }
    puts("PASS Metal 4 declared slot limits and descriptor snapshots");
    id<MTLBuffer> result = [dev newBufferWithLength:66 * sizeof(float) options:MTLResourceStorageModeShared];
    id<MTLSamplerState> sampler = [dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    CHECK(result.contents && sampler);
    float *out = result.contents;
    memset(out, 0, result.length);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
        width:8 height:8 mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageShaderRead;
    [table setAddress:result.gpuAddress + sizeof(float) atIndex:0];
    [table setSamplerState:sampler.gpuResourceID atIndex:2];
    MTLResourceID stale;
    @autoreleasepool {
        id<MTLTexture> expired = [dev newTextureWithDescriptor:td];
        stale = expired.gpuResourceID;
        CHECK(stale._impl && stale._impl == expired.gpuResourceID._impl);
    }
    MTLSize size = MTLSizeMake(8,8,1);
    id<MTL4CommandBuffer> batch[] = {cmd};
    [cmd beginCommandBufferWithAllocator:allocator];
    @autoreleasepool {
        id<MTL4ComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        [enc setArgumentTable:table];
        [enc setComputePipelineState:pipeline];
        for (int j = 0; j < 2; ++j) {
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            CHECK(tex && tex.gpuResourceID._impl != stale._impl);
            uint32_t pixels[64];
            for (unsigned i = 0; i < 64; ++i) pixels[i] = i + 1 + 64*j;
            [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:pixels bytesPerRow:32];
            [table setTexture:tex.gpuResourceID atIndex:3];
            [enc dispatchThreads:size threadsPerThreadgroup:size];
        }
        [enc endEncoding];
    }
    [cmd endCommandBuffer];
    run_and_wait(queue, batch);
    if ([(id)cmd error]) NSLog(@"command %@", [(id)cmd error]);
    CHECK(![(id)cmd error] && out[0] == 0 && out[65] == 0);
    for (unsigned i = 1; i <= 64; ++i) CHECK(fabsf(out[i] - (4*i + 64)/255.f) < 1.e-5f);
    puts("PASS Metal 4 compute texture rebinding and sampling, 64 values and guards");
    for (unsigned i = 0; i < 3; ++i) {
        [allocator reset];
        [cmd beginCommandBufferWithAllocator:allocator];
        id<MTL4ComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        [enc setArgumentTable:table];
        [enc setComputePipelineState:pipeline];
        [table setTexture:i == 0 ? stale : i == 1 ? sampler.gpuResourceID : (MTLResourceID){} atIndex:3];
        [enc dispatchThreads:size threadsPerThreadgroup:size];
        [enc endEncoding];
        [cmd endCommandBuffer];
        run_and_wait(queue, batch);
        /* An empty ID is an unbound slot, which reads zero like a nil texture. */
        if (i < 2) CHECK([(id)cmd error]);
        else {
            CHECK(![(id)cmd error] && out[0] == 0 && out[65] == 0);
            /* The kernel computes out = out * 3 + sample, so a zero read triples the first result. */
            for (unsigned j = 1; j <= 64; ++j) CHECK(fabsf(out[j] - 3.f * (4*j + 64)/255.f) < 1.e-4f);
        }
    }
    puts("PASS expired and wrong-kind IDs rejected, empty ID reads zero");
    return 0;
}

int main(int argc, const char **argv) {
    if (argc != 2) return 2;
    alarm(60);
    @autoreleasepool {
        if (@available(macOS 26.0, *)) {
            NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
            NSError *error = nil;
            CHECK([bundle loadAndReturnError:&error]);
            id<MTLDevice> device = [[bundle classNamed:@"GarnetDevice"] createDefaultDeviceWithError:&error];
            CHECK(device);
            return run(device);
        }
        return 77;
    }
}
