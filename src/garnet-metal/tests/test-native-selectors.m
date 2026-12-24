// SPDX-License-Identifier: MIT
// Live checks for public Metal selectors on classic encoders and argument encoders.
// Run: test-native-selectors GarnetMetal.bundle
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

@interface NSObject (NativeSelectorsTest)
+ (id)createDefaultDeviceWithError:(NSError **)error;
- (void)dispatchThreadsWithIndirectBuffer:(id<MTLBuffer>)buffer indirectBufferOffset:(NSUInteger)offset;
- (void)setDepthStencilState:(id<MTLDepthStencilState>)state atIndex:(NSUInteger)index;
- (void)setDepthStencilStates:(const id<MTLDepthStencilState> __unsafe_unretained *)states withRange:(NSRange)range;
@end

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); return NO; } } while (0)

/* Present on the system's encoders, though the public headers only have them on command buffers. */
@protocol EncoderResidency
- (void)useResidencySet:(id<MTLResidencySet>)set;
- (void)useResidencySets:(const id<MTLResidencySet> _Nonnull [_Nonnull])sets count:(NSUInteger)count;
@end

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct Args { device const uint *src; };\n"
     "kernel void make_counts(device uint *a [[buffer(0)]]) {\n"
     "  a[2] = 13; a[3] = 3; a[4] = 2; a[5] = 4; a[6] = 2; a[7] = 1; }\n"
     "kernel void mark(device uint *out [[buffer(0)]], uint3 t [[thread_position_in_grid]]) {\n"
     "  out[(t.z * 3 + t.y) * 13 + t.x] += 0x100 + t.x + 16 * t.y + 256 * t.z; }\n"
     "kernel void read_args(constant Args &args [[buffer(0)]], device uint *out [[buffer(1)]],\n"
     "                      uint i [[thread_position_in_grid]]) { out[i] = args.src[i] ^ 0x55aa; }\n"
     "vertex float4 vs(uint v [[vertex_id]]) {\n"
     "  return float4(float2((v << 1) & 2, v & 2) * 2.0 - 1.0, 0.0, 1.0); }\n"
     "fragment uint4 fs(constant Args &args [[buffer(0)]]) { return uint4(args.src[7]); }\n"
     "[[visible]] uint times_three(uint v) { return v * 3; }\n"
     "[[visible]] uint plus_nine(uint v) { return v + 9; }\n"
     "kernel void call(visible_function_table<uint(uint)> table [[buffer(0)]], device uint *out [[buffer(1)]],\n"
     "                 uint i [[thread_position_in_grid]]) { out[i] = table[i & 1](i); }\n"
     "struct View { texture2d<uint> tex; };\n"
     "kernel void views(constant View *v [[buffer(0)]], device uint *out [[buffer(1)]],\n"
     "                  uint i [[thread_position_in_grid]]) { out[i] = v[i].tex.read(uint2(0)).x; }\n"
     "kernel void tile_mark(device uint *out [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {\n"
     "  out[p.y * 32 + p.x] = 7 + p.x + 32 * p.y; }\n"
     "struct MeshVertex { float4 position [[position]]; };\n"
     "using Triangle = mesh<MeshVertex, void, 3, 1, topology::triangle>;\n"
     "[[mesh]] void cover(Triangle out) {\n"
     "  out.set_primitive_count(1);\n"
     "  for (uint v = 0; v < 3; ++v) {\n"
     "    MeshVertex m; m.position = float4(float2((v << 1) & 2, v & 2) * 2.0 - 1.0, 0.0, 1.0);\n"
     "    out.set_vertex(v, m); out.set_index(v, v); } }\n"
     "fragment uint4 solid() { return uint4(42); }\n";

static BOOL finish(id<MTLCommandBuffer> commands) {
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted)
        fprintf(stderr, "command buffer: %s\n", commands.error.description.UTF8String ?: "incomplete");
    return commands.status == MTLCommandBufferStatusCompleted;
}

static id<MTLComputePipelineState> compute(id<MTLDevice> device, id<MTLLibrary> library, NSString *name) {
    NSError *error = nil;
    id<MTLComputePipelineState> state =
        [device newComputePipelineStateWithFunction:[library newFunctionWithName:name] error:&error];
    if (!state) fprintf(stderr, "%s: %s\n", name.UTF8String, error.description.UTF8String);
    return state;
}

/* The sizes are written by an earlier dispatch of the same encoder into private memory. */
static BOOL indirectThreads(id<MTLDevice> device, id<MTLLibrary> library) {
    id<MTLComputePipelineState> generate = compute(device, library, @"make_counts");
    id<MTLComputePipelineState> mark = compute(device, library, @"mark");
    id<MTLBuffer> arguments = [device newBufferWithLength:32 options:MTLResourceStorageModePrivate];
    enum { threads = 13 * 3 * 2, words = threads + 16 };
    id<MTLBuffer> output = [device newBufferWithLength:words * 4 options:MTLResourceStorageModeShared];
    CHECK(generate && mark && arguments && output);
    memset(output.contents, 0, output.length);
    id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:generate];
    [encoder setBuffer:arguments offset:0 atIndex:0];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [encoder setComputePipelineState:mark];
    [encoder setBuffer:output offset:0 atIndex:0];
    [(id)encoder dispatchThreadsWithIndirectBuffer:arguments indirectBufferOffset:8];
    [encoder endEncoding];
    CHECK(finish(commands));
    const uint32_t *out = output.contents;
    for (uint32_t z = 0; z < 2; ++z)
        for (uint32_t y = 0; y < 3; ++y)
            for (uint32_t x = 0; x < 13; ++x) CHECK(out[(z * 3 + y) * 13 + x] == 0x100 + x + 16 * y + 256 * z);
    for (uint32_t i = threads; i < words; ++i) CHECK(out[i] == 0);
    return YES;
}

/* The source buffer is reachable only through an address in an argument buffer and the
 * residency set declared on the encoder. */
static BOOL encoderResidency(id<MTLDevice> device, id<MTLLibrary> library) API_AVAILABLE(macos(15.0)) {
    NSError *error = nil;
    id<MTLComputePipelineState> read = compute(device, library, @"read_args");
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [library newFunctionWithName:@"vs"];
    pd.fragmentFunction = [library newFunctionWithName:@"fs"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatR32Uint;
    id<MTLRenderPipelineState> draw = [device newRenderPipelineStateWithDescriptor:pd error:&error];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
        width:4 height:4 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> target = [device newTextureWithDescriptor:td];
    id<MTLResidencySet> set = [device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&error];
    id<MTLBuffer> table = [device newBufferWithLength:8 options:MTLResourceStorageModeShared];
    id<MTLBuffer> output = [device newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
    CHECK(read && draw && target && set && table && output);
    id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
    @autoreleasepool {
        id<MTLBuffer> source = [device newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        CHECK(source);
        for (uint32_t i = 0; i < 64; ++i) ((uint32_t *)source.contents)[i] = 1000 + i;
        *(uint64_t *)table.contents = source.gpuAddress;
        [set addAllocation:source];
        [set commit];
        id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [(id<EncoderResidency>)encoder useResidencySet:set];
        [encoder setComputePipelineState:read];
        [encoder setBuffer:table offset:0 atIndex:0];
        [encoder setBuffer:output offset:0 atIndex:1];
        [encoder dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [encoder endEncoding];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> render = [commands renderCommandEncoderWithDescriptor:pass];
        id<MTLResidencySet> sets[] = {set};
        [(id<EncoderResidency>)render useResidencySets:sets count:1];
        [render setRenderPipelineState:draw];
        [render setFragmentBuffer:table offset:0 atIndex:0];
        [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [render endEncoding];
    }
    CHECK(finish(commands));
    for (uint32_t i = 0; i < 64; ++i) CHECK(((uint32_t *)output.contents)[i] == ((1000 + i) ^ 0x55aa));
    uint32_t pixels[16];
    [target getBytes:pixels bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0];
    for (uint32_t i = 0; i < 16; ++i) CHECK(pixels[i] == 1007);
    return YES;
}

static BOOL depthStencilArguments(id<MTLDevice> device) API_AVAILABLE(macos(26.0)) {
    MTLArgumentDescriptor *argument = [MTLArgumentDescriptor new];
    argument.dataType = (MTLDataType)132; /* MTLDataTypeDepthStencilState */
    argument.index = 0;
    argument.arrayLength = 3;
    id<MTLArgumentEncoder> encoder = [device newArgumentEncoderWithArguments:@[argument]];
    CHECK(encoder && encoder.encodedLength >= 24);
    id<MTLDepthStencilState> one = [device newDepthStencilStateWithDescriptor:[MTLDepthStencilDescriptor new]];
    MTLDepthStencilDescriptor *descriptor = [MTLDepthStencilDescriptor new];
    descriptor.depthCompareFunction = MTLCompareFunctionLess;
    id<MTLDepthStencilState> two = [device newDepthStencilStateWithDescriptor:descriptor];
    CHECK(one && two && one.gpuResourceID._impl && one.gpuResourceID._impl != two.gpuResourceID._impl);
    id<MTLBuffer> buffer = [device newBufferWithLength:encoder.encodedLength options:MTLResourceStorageModeShared];
    CHECK(buffer);
    memset(buffer.contents, 0xff, buffer.length);
    [encoder setArgumentBuffer:buffer offset:0];
    [(id)encoder setDepthStencilState:one atIndex:0];
    __unsafe_unretained id<MTLDepthStencilState> rest[] = {two, nil};
    [(id)encoder setDepthStencilStates:rest withRange:NSMakeRange(1, 2)];
    const uint64_t *words = buffer.contents;
    CHECK(words[0] == one.gpuResourceID._impl && words[1] == two.gpuResourceID._impl && words[2] == 0);
    return YES;
}

/* Handles taken from the device go into a table of any pipeline that links the functions. */
static BOOL deviceFunctionHandles(id<MTLDevice> device, id<MTLLibrary> library) API_AVAILABLE(macos(26.0)) {
    NSError *error = nil;
    id<MTLFunction> triple = [library newFunctionWithName:@"times_three"];
    id<MTLFunction> add = [library newFunctionWithName:@"plus_nine"];
    MTLComputePipelineDescriptor *descriptor = [MTLComputePipelineDescriptor new];
    descriptor.computeFunction = [library newFunctionWithName:@"call"];
    MTLLinkedFunctions *linked = [MTLLinkedFunctions new];
    linked.functions = @[add, triple];
    descriptor.linkedFunctions = linked;
    id<MTLComputePipelineState> state = [device newComputePipelineStateWithDescriptor:descriptor
        options:MTLPipelineOptionNone reflection:nil error:&error];
    CHECK(state);
    MTLVisibleFunctionTableDescriptor *td = [MTLVisibleFunctionTableDescriptor new];
    td.functionCount = 2;
    id<MTLVisibleFunctionTable> table = [state newVisibleFunctionTableWithDescriptor:td];
    id<MTLFunctionHandle> first = [device functionHandleWithFunction:triple];
    id<MTLFunctionHandle> second = [device functionHandleWithFunction:add];
    CHECK(table && first && second && ![device functionHandleWithFunction:descriptor.computeFunction]);
    [table setFunction:first atIndex:0];
    [table setFunction:second atIndex:1];
    id<MTLBuffer> output = [device newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:state];
    [encoder setVisibleFunctionTable:table atBufferIndex:0];
    [encoder setBuffer:output offset:0 atIndex:1];
    [encoder dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
    [encoder endEncoding];
    CHECK(finish(commands));
    for (uint32_t i = 0; i < 64; ++i) CHECK(((uint32_t *)output.contents)[i] == ((i & 1) ? i + 9 : i * 3));
    return YES;
}

/* Pool views have consecutive IDs that a kernel can use straight from a buffer. */
/* AMD Macs have no rasterization rate maps: the query says so and creation returns nil. */
static BOOL rateMaps(id<MTLDevice> device) {
    CHECK(![device supportsRasterizationRateMapWithLayerCount:1]);
    MTLRasterizationRateMapDescriptor *descriptor = [MTLRasterizationRateMapDescriptor
        rasterizationRateMapDescriptorWithScreenSize:MTLSizeMake(64, 64, 0)];
    CHECK(![device newRasterizationRateMapWithDescriptor:descriptor]);
    return YES;
}

static BOOL textureViewPool(id<MTLDevice> device, id<MTLLibrary> library) API_AVAILABLE(macos(26.0)) {
    NSError *error = nil;
    MTLResourceViewPoolDescriptor *descriptor = [MTLResourceViewPoolDescriptor new];
    descriptor.resourceViewCount = 4;
    id<MTLTextureViewPool> pool = [device newTextureViewPoolWithDescriptor:descriptor error:&error];
    id<MTLTextureViewPool> copy = [device newTextureViewPoolWithDescriptor:descriptor error:&error];
    CHECK(pool && copy && pool.resourceViewCount == 4);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
        width:1 height:1 mipmapped:NO];
    id<MTLBuffer> ids = [device newBufferWithLength:8 * 8 options:MTLResourceStorageModeShared];
    id<MTLBuffer> output = [device newBufferWithLength:8 * 4 options:MTLResourceStorageModeShared];
    CHECK(ids && output);
    uint64_t *slot = ids.contents;
    NSMutableArray<id<MTLTexture>> *textures = [NSMutableArray new];
    for (uint32_t i = 0; i < 3; ++i) {
        id<MTLTexture> texture = [device newTextureWithDescriptor:td];
        CHECK(texture);
        const uint32_t value = 500 + i;
        [texture replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:&value bytesPerRow:4];
        [textures addObject:texture];
        slot[i] = [pool setTextureView:texture atIndex:i]._impl;
    }
    id<MTLBuffer> backing = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
    CHECK(backing);
    *(uint32_t *)backing.contents = 503;
    MTLTextureDescriptor *linear = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:MTLPixelFormatR32Uint
        width:1 resourceOptions:MTLResourceStorageModeShared usage:MTLTextureUsageShaderRead];
    linear.textureType = MTLTextureType2D;
    slot[3] = [pool setTextureViewFromBuffer:backing descriptor:linear offset:0 bytesPerRow:256 atIndex:3]._impl;
    for (uint32_t i = 0; i < 4; ++i) CHECK(slot[i] == pool.baseResourceID._impl + i);
    CHECK([copy copyResourceViewsFromPool:pool sourceRange:NSMakeRange(0, 4) destinationIndex:0]._impl ==
          copy.baseResourceID._impl);
    for (uint32_t i = 0; i < 4; ++i) slot[4 + i] = copy.baseResourceID._impl + i;
    id<MTLComputePipelineState> state = compute(device, library, @"views");
    CHECK(state);
    id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:state];
    [encoder setBuffer:ids offset:0 atIndex:0];
    [encoder setBuffer:output offset:0 atIndex:1];
    for (id<MTLTexture> texture in textures) [encoder useResource:texture usage:MTLResourceUsageRead];
    [encoder useResource:backing usage:MTLResourceUsageRead];
    [encoder dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
    [encoder endEncoding];
    CHECK(finish(commands));
    for (uint32_t i = 0; i < 8; ++i) CHECK(((uint32_t *)output.contents)[i] == 500 + (i & 3));
    return YES;
}

/* A pipeline that must come from an archive fails on an empty one and works after the archive
 * was filled, written to disk and loaded again. */
static id<MTLBinaryArchive> archiveFrom(id<MTLDevice> device, NSURL *url) {
    MTLBinaryArchiveDescriptor *descriptor = [MTLBinaryArchiveDescriptor new];
    descriptor.url = url;
    NSError *error = nil;
    id<MTLBinaryArchive> archive = [device newBinaryArchiveWithDescriptor:descriptor error:&error];
    if (!archive) fprintf(stderr, "archive: %s\n", error.description.UTF8String);
    return archive;
}

static BOOL tileAndMeshArchives(id<MTLDevice> device, id<MTLLibrary> library) API_AVAILABLE(macos(15.0)) {
    NSError *error = nil;
    MTLTileRenderPipelineDescriptor *tile = [MTLTileRenderPipelineDescriptor new];
    tile.tileFunction = [library newFunctionWithName:@"tile_mark"];
    tile.colorAttachments[0].pixelFormat = MTLPixelFormatR32Uint;
    MTLMeshRenderPipelineDescriptor *mesh = [MTLMeshRenderPipelineDescriptor new];
    mesh.meshFunction = [library newFunctionWithName:@"cover"];
    mesh.fragmentFunction = [library newFunctionWithName:@"solid"];
    mesh.colorAttachments[0].pixelFormat = MTLPixelFormatR32Uint;
    id<MTLBinaryArchive> empty = archiveFrom(device, nil);
    CHECK(empty);
    tile.binaryArchives = @[empty];
    mesh.binaryArchives = @[empty];
    const MTLPipelineOption only = MTLPipelineOptionFailOnBinaryArchiveMiss;
    CHECK(![device newRenderPipelineStateWithTileDescriptor:tile options:only reflection:nil error:&error]);
    CHECK(![device newRenderPipelineStateWithMeshDescriptor:mesh options:only reflection:nil error:&error]);
    CHECK([empty addTileRenderPipelineFunctionsWithDescriptor:tile error:&error]);
    CHECK([empty addMeshRenderPipelineFunctionsWithDescriptor:mesh error:&error]);
    NSURL *url = [NSURL fileURLWithPath:[NSTemporaryDirectory()
        stringByAppendingPathComponent:NSProcessInfo.processInfo.globallyUniqueString]];
    CHECK([empty serializeToURL:url error:&error]);
    id<MTLBinaryArchive> loaded = archiveFrom(device, url);
    [NSFileManager.defaultManager removeItemAtURL:url error:nil];
    CHECK(loaded);
    tile.binaryArchives = @[loaded];
    mesh.binaryArchives = @[loaded];
    id<MTLRenderPipelineState> tileState =
        [device newRenderPipelineStateWithTileDescriptor:tile options:only reflection:nil error:&error];
    id<MTLRenderPipelineState> meshState =
        [device newRenderPipelineStateWithMeshDescriptor:mesh options:only reflection:nil error:&error];
    CHECK(tileState && meshState);

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
        width:32 height:32 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> target = [device newTextureWithDescriptor:td];
    id<MTLBuffer> output = [device newBufferWithLength:32 * 32 * 4 options:MTLResourceStorageModeShared];
    CHECK(target && output);
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
    id<MTLRenderCommandEncoder> render = [commands renderCommandEncoderWithDescriptor:pass];
    [render setRenderPipelineState:meshState];
    [render drawMeshThreadgroups:MTLSizeMake(1, 1, 1) threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1)
        threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
    [render setRenderPipelineState:tileState];
    [render setTileBuffer:output offset:0 atIndex:0];
    [render dispatchThreadsPerTile:MTLSizeMake(render.tileWidth, render.tileHeight, 1)];
    [render endEncoding];
    CHECK(finish(commands));
    uint32_t pixels[32 * 32];
    [target getBytes:pixels bytesPerRow:128 fromRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0];
    for (uint32_t i = 0; i < 32 * 32; ++i) {
        CHECK(pixels[i] == 42);
        CHECK(((uint32_t *)output.contents)[i] == 7 + i);
    }
    return YES;
}

int main(int argc, const char **argv) {
    if (argc != 2) return 2;
    alarm(60);
    @autoreleasepool {
        if (@available(macOS 26.0, *)) {
            NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
            NSError *error = nil;
            if (![bundle loadAndReturnError:&error]) return 1;
            id<MTLDevice> device = [[bundle classNamed:@"GarnetDevice"] createDefaultDeviceWithError:&error];
            if (!device) return 1;
            id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
            if (!library) { fprintf(stderr, "library: %s\n", error.description.UTF8String); return 1; }
            BOOL all = YES;
            BOOL ok = indirectThreads(device, library);
            printf("%s classic indirect thread dispatch\n", ok ? "PASS" : "FAIL"); all &= ok;
            ok = encoderResidency(device, library);
            printf("%s encoder residency sets\n", ok ? "PASS" : "FAIL"); all &= ok;
            ok = depthStencilArguments(device);
            printf("%s depth-stencil argument setters\n", ok ? "PASS" : "FAIL"); all &= ok;
            ok = deviceFunctionHandles(device, library);
            printf("%s device function handles\n", ok ? "PASS" : "FAIL"); all &= ok;
            ok = textureViewPool(device, library);
            printf("%s texture view pool\n", ok ? "PASS" : "FAIL"); all &= ok;
            ok = rateMaps(device);
            printf("%s no rasterization rate maps\n", ok ? "PASS" : "FAIL"); all &= ok;
            ok = tileAndMeshArchives(device, library);
            printf("%s tile and mesh pipelines from archives\n", ok ? "PASS" : "FAIL"); all &= ok;
            return all ? 0 : 1;
        }
        return 77;
    }
}
