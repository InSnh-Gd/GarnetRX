// SPDX-License-Identifier: MIT
// Sparse textures and buffers of every supported shape: contents survive a full mapping,
// unmapped tiles read zero and drop writes, and mapping copies alias the same memory.
// Sparse color, depth and stencil attachments, single and multisample, take draws and
// are read by shaders.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>

@interface NSObject (GarnetDeviceFactory)
+ (id)createDefaultDeviceWithError:(NSError **)error;
@end

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "FAIL line %d: %s [%s]\n", __LINE__, #expr, g_case); return NO; } } while (0)

static char g_case[128];
static id<MTLDevice> g_dev;
static id<MTLCommandQueue> g_queue;
static id<MTL4CommandQueue> g_queue4;

static BOOL run(id<MTLCommandBuffer> cb) {
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) NSLog(@"%@", cb.error);
    return cb.status == MTLCommandBufferStatusCompleted && !cb.error;
}

typedef struct { MTLPixelFormat format; NSUInteger bytes, block; const char *name; } Format;
typedef struct { MTLTextureType type; NSUInteger w, h, d, layers, levels; const char *name; } Shape;

static NSUInteger dim(NSUInteger v, NSUInteger level) { return MAX(v >> level, (NSUInteger)1); }
static NSUInteger sliceCount(const Shape *s) {
    return (s->type == MTLTextureTypeCube || s->type == MTLTextureTypeCubeArray ? 6 : 1) * s->layers;
}
static NSUInteger rowBytes(const Format *f, const Shape *s, NSUInteger level) {
    return (dim(s->w, level) + f->block - 1) / f->block * f->bytes;
}
static NSUInteger rows(const Format *f, const Shape *s, NSUInteger level) {
    return (dim(s->h, level) + f->block - 1) / f->block;
}
static NSUInteger levelBytes(const Format *f, const Shape *s, NSUInteger level) {
    return rowBytes(f, s, level) * rows(f, s, level) * dim(s->d, level);
}

/* One buffer holds every subresource, slice by slice and level by level. */
static NSUInteger totalBytes(const Format *f, const Shape *s) {
    NSUInteger total = 0;
    for (NSUInteger l = 0; l < s->levels; ++l) total += levelBytes(f, s, l);
    return total * sliceCount(s);
}

static void transfer(id<MTLTexture> tex, const Format *f, const Shape *s, id<MTLBuffer> data, BOOL upload,
                     id<MTLBlitCommandEncoder> blit) {
    NSUInteger offset = 0;
    for (NSUInteger slice = 0; slice < sliceCount(s); ++slice)
        for (NSUInteger l = 0; l < s->levels; ++l) {
            const MTLSize size = MTLSizeMake(dim(s->w, l), dim(s->h, l), dim(s->d, l));
            const NSUInteger row = rowBytes(f, s, l), image = row * rows(f, s, l);
            if (upload)
                [blit copyFromBuffer:data sourceOffset:offset sourceBytesPerRow:row sourceBytesPerImage:image
                          sourceSize:size toTexture:tex destinationSlice:slice destinationLevel:l
                   destinationOrigin:MTLOriginMake(0, 0, 0)];
            else
                [blit copyFromTexture:tex sourceSlice:slice sourceLevel:l sourceOrigin:MTLOriginMake(0, 0, 0)
                           sourceSize:size toBuffer:data destinationOffset:offset destinationBytesPerRow:row
             destinationBytesPerImage:image];
            offset += image * dim(s->d, l);
        }
}

static void fillPattern(uint8_t *p, NSUInteger n, uint32_t seed, BOOL depth) {
    for (NSUInteger i = 0; i + 4 <= n; i += 4) {
        uint32_t v = (uint32_t)i * 2654435761u + seed;
        if (depth) { /* a valid depth value */
            const float z = (float)(v & 0xffff) / 65536.0f;
            memcpy(&v, &z, 4);
        }
        memcpy(p + i, &v, 4);
    }
    for (NSUInteger i = n & ~(NSUInteger)3; i < n; ++i) p[i] = (uint8_t)(i + seed);
}

static BOOL readBack(id<MTLTexture> tex, const Format *f, const Shape *s, id<MTLBuffer> out) {
    memset(out.contents, 0xCD, out.length);
    id<MTLCommandBuffer> cb = [g_queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    transfer(tex, f, s, out, NO, blit);
    [blit endEncoding];
    return run(cb);
}

static BOOL upload(id<MTLTexture> tex, const Format *f, const Shape *s, id<MTLBuffer> in) {
    id<MTLCommandBuffer> cb = [g_queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    transfer(tex, f, s, in, YES, blit);
    [blit endEncoding];
    return run(cb);
}

/* Expected contents after unmapping the first level-0 tile of the last slice. */
static void clearTile(uint8_t *p, const Format *f, const Shape *s, MTLSize tile) {
    NSUInteger perSlice = 0;
    for (NSUInteger l = 0; l < s->levels; ++l) perSlice += levelBytes(f, s, l);
    p += perSlice * (sliceCount(s) - 1);
    const NSUInteger row = rowBytes(f, s, 0), image = row * rows(f, s, 0);
    const NSUInteger w = (MIN(tile.width, s->w) + f->block - 1) / f->block * f->bytes;
    const NSUInteger h = (MIN(tile.height, s->h) + f->block - 1) / f->block;
    for (NSUInteger z = 0; z < MIN(tile.depth, s->d); ++z)
        for (NSUInteger y = 0; y < h; ++y) memset(p + z * image + y * row, 0, w);
}

/* Maps or unmaps every tile; heap tiles are taken in order from *next. */
static BOOL mapAll(id<MTLTexture> tex, id<MTLHeap> heap, const Shape *s, MTLSize tile, NSUInteger page,
                   NSUInteger *next) {
    const NSUInteger tail = tex.firstMipmapInTail;
    for (NSUInteger slice = 0; slice < sliceCount(s); ++slice)
        for (NSUInteger l = 0; l < s->levels && l <= tail; ++l) {
            MTL4UpdateSparseTextureMappingOperation op = {0};
            op.mode = MTLSparseTextureMappingModeMap;
            op.textureLevel = l;
            op.textureSlice = slice;
            const BOOL inTail = l == tail;
            op.textureRegion = MTLRegionMake3D(0, 0, 0,
                inTail ? 1 : (dim(s->w, l) + tile.width - 1) / tile.width,
                inTail ? 1 : (dim(s->h, l) + tile.height - 1) / tile.height,
                inTail ? 1 : (dim(s->d, l) + tile.depth - 1) / tile.depth);
            op.heapOffset = *next;
            [g_queue4 updateTextureMappings:tex heap:heap operations:&op count:1];
            *next += inTail ? tex.tailSizeInBytes / page
                            : op.textureRegion.size.width * op.textureRegion.size.height *
                              op.textureRegion.size.depth;
        }
    return YES;
}

static id<MTLHeap> placementHeap(MTLSparsePageSize pageSize, NSUInteger bytes) {
    MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
    hd.type = MTLHeapTypePlacement;
    hd.storageMode = MTLStorageModePrivate;
    hd.maxCompatiblePlacementSparsePageSize = pageSize;
    hd.size = bytes;
    return [g_dev newHeapWithDescriptor:hd];
}

static BOOL textureCase(const Format *f, const Shape *s, MTLSparsePageSize pageSize, NSUInteger page) {
    snprintf(g_case, sizeof(g_case), "%s %s %luK", f->name, s->name, (unsigned long)(page / 1024));
    const BOOL depth = f->format == MTLPixelFormatDepth32Float;
    const BOOL depth16 = f->format == MTLPixelFormatDepth16Unorm;
    const BOOL stencil = f->format == MTLPixelFormatStencil8;
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.textureType = s->type;
    td.pixelFormat = f->format;
    td.width = s->w;
    td.height = s->h;
    td.depth = s->d;
    td.arrayLength = s->layers;
    td.mipmapLevelCount = s->levels;
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead | (f->block == 1 && s->type == MTLTextureType2D ? MTLTextureUsageRenderTarget : 0);
    td.placementSparsePageSize = pageSize;
    id<MTLTexture> tex = [g_dev newTextureWithDescriptor:td];
    CHECK(tex && tex.isSparse && !tex.allocatedSize);
    const MTLSize tile = [g_dev sparseTileSizeWithTextureType:s->type pixelFormat:f->format sampleCount:1
                                               sparsePageSize:pageSize];
    CHECK(tile.width && tile.height);

    const NSUInteger bytes = totalBytes(f, s);
    id<MTLHeap> heap = placementHeap(pageSize, (bytes / page + sliceCount(s) * (s->levels + 8) + 64) * page * 2);
    id<MTLBuffer> in = [g_dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> out = [g_dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    CHECK(heap && in && out);
    fillPattern(in.contents, bytes, 7, depth);

    NSUInteger next = 0;
    CHECK(mapAll(tex, heap, s, tile, page, &next) && next);
    CHECK(tex.allocatedSize == next * page);
    CHECK(upload(tex, f, s, in) && readBack(tex, f, s, out));
    CHECK(!memcmp(in.contents, out.contents, bytes));

    /* A second texture given the same memory sees the same texels. */
    if (s->levels == 1 || tex.firstMipmapInTail > 0) {
        id<MTLTexture> alias = [g_dev newTextureWithDescriptor:td];
        CHECK(alias);
        MTL4CopySparseTextureMappingOperation copies[64];
        NSUInteger n = 0;
        for (NSUInteger slice = 0; slice < sliceCount(s); ++slice)
            for (NSUInteger l = 0; l < s->levels && l <= tex.firstMipmapInTail; ++l) {
                const BOOL inTail = l == tex.firstMipmapInTail;
                MTL4CopySparseTextureMappingOperation op = {0};
                op.sourceRegion = MTLRegionMake3D(0, 0, 0,
                    inTail ? 1 : (dim(s->w, l) + tile.width - 1) / tile.width,
                    inTail ? 1 : (dim(s->h, l) + tile.height - 1) / tile.height,
                    inTail ? 1 : (dim(s->d, l) + tile.depth - 1) / tile.depth);
                op.sourceLevel = op.destinationLevel = l;
                op.sourceSlice = op.destinationSlice = slice;
                CHECK(n < 64);
                copies[n++] = op;
            }
        [g_queue4 copyTextureMappingsFromTexture:tex toTexture:alias operations:copies count:n];
        CHECK(readBack(alias, f, s, out) && !memcmp(in.contents, out.contents, bytes));
    }

    /* Unmap one tile: it reads zero, writes to it are dropped, the rest is untouched. */
    if (tex.firstMipmapInTail > 0) {
        MTL4UpdateSparseTextureMappingOperation op = {0};
        op.mode = MTLSparseTextureMappingModeUnmap;
        op.textureSlice = sliceCount(s) - 1;
        op.textureRegion = MTLRegionMake3D(0, 0, 0, 1, 1, 1);
        [g_queue4 updateTextureMappings:tex heap:nil operations:&op count:1];
        CHECK(tex.allocatedSize == (next - 1) * page);
        uint8_t *expect = malloc(bytes);
        memcpy(expect, in.contents, bytes);
        clearTile(expect, f, s, tile);
        CHECK(readBack(tex, f, s, out));
        const BOOL dropped = !memcmp(expect, out.contents, bytes);
        CHECK(dropped);
        fillPattern(in.contents, bytes, 99, depth);
        CHECK(upload(tex, f, s, in) && readBack(tex, f, s, out));
        memcpy(expect, in.contents, bytes);
        clearTile(expect, f, s, tile);
        CHECK(!memcmp(expect, out.contents, bytes));
        /* A render pass over the hole: the clear reaches every mapped texel of level 0 only. */
        if (td.usage & MTLTextureUsageRenderTarget) {
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
            MTLRenderPassAttachmentDescriptor *a = depth || depth16 ? (id)pass.depthAttachment
                : stencil ? (id)pass.stencilAttachment : (id)pass.colorAttachments[0];
            a.texture = tex;
            a.loadAction = MTLLoadActionClear;
            a.storeAction = MTLStoreActionStore;
            if (depth || depth16) pass.depthAttachment.clearDepth = 0.0;
            else if (stencil) pass.stencilAttachment.clearStencil = 0;
            else pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
            id<MTLCommandBuffer> cb = [g_queue commandBuffer];
            [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
            CHECK(run(cb) && readBack(tex, f, s, out));
            memset(expect, 0, levelBytes(f, s, 0));
            CHECK(!memcmp(expect, out.contents, bytes));
        }
        free(expect);
    }
    printf("PASS texture %s tail=%lu tiles=%lu\n", g_case, (unsigned long)tex.firstMipmapInTail,
           (unsigned long)next);
    return YES;
}

static NSString *const kShaders = @
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "vertex float4 vs(uint v [[vertex_id]]) { return float4(float2((v << 1) & 2, v & 2) * 2 - 1, 0.25, 1); }\n"
    "fragment float4 fs(float4 p [[position]], uint s [[sample_id]]) {\n"
    "  return float4(uint(p.x) & 255, uint(p.y) & 255, s + 1, 255) / 255.0; }\n"
    "struct Out { float4 color; float depth; uint stencil; };\n"
    "kernel void rd(texture2d<float> c [[texture(0)]], depth2d<float> d [[texture(1)]],\n"
    "               texture2d<uint> t [[texture(2)]], device Out *o [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {\n"
    "  o[p.y * c.get_width() + p.x] = Out{c.read(p), d.read(p), t.read(p).x}; }\n"
    "kernel void rdms(texture2d_ms<float> c [[texture(0)]], depth2d_ms<float> d [[texture(1)]],\n"
    "                 texture2d_ms<uint> t [[texture(2)]], device Out *o [[buffer(0)]],\n"
    "                 uint3 p [[thread_position_in_grid]]) {\n"
    "  o[(p.y * c.get_width() + p.x) * c.get_num_samples() + p.z] =\n"
    "      Out{c.read(p.xy, p.z), d.read(p.xy, p.z), t.read(p.xy, p.z).x}; }\n";

/* A sparse attachment of 512x384 with every tile mapped but the first. */
static id<MTLTexture> attachment(MTLPixelFormat format, NSUInteger samples, MTLSize *tile) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.textureType = samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
    td.pixelFormat = format;
    td.width = 512;
    td.height = 384;
    td.sampleCount = samples;
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    td.placementSparsePageSize = MTLSparsePageSize64;
    id<MTLTexture> tex = [g_dev newTextureWithDescriptor:td];
    *tile = [g_dev sparseTileSizeWithTextureType:td.textureType pixelFormat:format sampleCount:samples
                                  sparsePageSize:MTLSparsePageSize64];
    if (!tex || !tile->width || !tile->height) return nil;
    const Shape shape = {td.textureType, 512, 384, 1, 1, 1, "attachment"};
    id<MTLHeap> heap = placementHeap(MTLSparsePageSize64, 64u << 20);
    NSUInteger next = 0;
    mapAll(tex, heap, &shape, *tile, 65536, &next);
    MTL4UpdateSparseTextureMappingOperation op = {0};
    op.mode = MTLSparseTextureMappingModeUnmap;
    op.textureRegion = MTLRegionMake3D(0, 0, 0, 1, 1, 1);
    [g_queue4 updateTextureMappings:tex heap:nil operations:&op count:1];
    objc_setAssociatedObject(tex, "heap", heap, OBJC_ASSOCIATION_RETAIN);
    return tex;
}

static BOOL drawCase(MTLPixelFormat depthFormat, NSUInteger samples) {
    snprintf(g_case, sizeof(g_case), "draw depth format %lu, %lu samples", (unsigned long)depthFormat,
             (unsigned long)samples);
    MTLSize colorTile, depthTile, stencilTile;
    id<MTLTexture> color = attachment(MTLPixelFormatRGBA8Unorm, samples, &colorTile);
    id<MTLTexture> depth = attachment(depthFormat, samples, &depthTile);
    id<MTLTexture> stencil = attachment(MTLPixelFormatStencil8, samples, &stencilTile);
    CHECK(color && depth && stencil);
    NSError *error = nil;
    id<MTLLibrary> lib = [g_dev newLibraryWithSource:kShaders options:nil error:&error];
    CHECK(lib);
    /* Depth and stencil live in two textures, so each is drawn by its own pass. */
    id<MTLRenderPipelineState> render[2];
    for (int i = 0; i < 2; ++i) {
        MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
        rd.vertexFunction = [lib newFunctionWithName:@"vs"];
        rd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        rd.rasterSampleCount = samples;
        rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        if (i) rd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        else rd.depthAttachmentPixelFormat = depthFormat;
        render[i] = [g_dev newRenderPipelineStateWithDescriptor:rd error:&error];
    }
    id<MTLComputePipelineState> read = [g_dev newComputePipelineStateWithFunction:
        [lib newFunctionWithName:samples > 1 ? @"rdms" : @"rd"] error:&error];
    CHECK(render[0] && render[1] && read);
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = MTLCompareFunctionAlways;
    dd.depthWriteEnabled = YES; /* ignored by the stencil pass, which has no depth */
    dd.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
    dd.backFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;

    const NSUInteger count = 512 * 384 * samples;
    typedef struct { float color[4]; float depth; uint32_t stencil; uint32_t pad[2]; } Out;
    id<MTLBuffer> out = [g_dev newBufferWithLength:count * sizeof(Out) options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [g_queue commandBuffer];
    for (int i = 0; i < 2; ++i) {
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
        MTLRenderPassAttachmentDescriptor *ds = i ? (id)pass.stencilAttachment : (id)pass.depthAttachment;
        ds.texture = i ? stencil : depth;
        ds.loadAction = MTLLoadActionClear;
        ds.storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].texture = color;
        pass.colorAttachments[0].loadAction = i ? MTLLoadActionLoad : MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> draw = [cb renderCommandEncoderWithDescriptor:pass];
        [draw setRenderPipelineState:render[i]];
        [draw setDepthStencilState:[g_dev newDepthStencilStateWithDescriptor:dd]];
        [draw setStencilReferenceValue:7];
        [draw drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [draw endEncoding];
    }
    id<MTLComputeCommandEncoder> compute = [cb computeCommandEncoder];
    [compute setComputePipelineState:read];
    [compute setTexture:color atIndex:0];
    [compute setTexture:depth atIndex:1];
    [compute setTexture:stencil atIndex:2];
    [compute setBuffer:out offset:0 atIndex:0];
    [compute dispatchThreads:MTLSizeMake(512, 384, samples) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [compute endEncoding];
    CHECK(run(cb));

    const Out *o = out.contents;
    for (NSUInteger y = 0; y < 384; ++y)
        for (NSUInteger x = 0; x < 512; ++x)
            for (NSUInteger s = 0; s < samples; ++s) {
                const Out *p = o + (y * 512 + x) * samples + s;
                const BOOL c = x >= colorTile.width || y >= colorTile.height;
                const BOOL d = x >= depthTile.width || y >= depthTile.height;
                const BOOL t = x >= stencilTile.width || y >= stencilTile.height;
                const float want[4] = {c ? (x & 255) / 255.0f : 0, c ? (y & 255) / 255.0f : 0,
                                       c ? (s + 1) / 255.0f : 0, c ? 1 : 0};
                BOOL ok = fabsf(p->depth - (d ? 0.25f : 0)) < 1e-4f && p->stencil == (t ? 7u : 0u);
                for (int i = 0; i < 4; ++i) ok &= fabsf(p->color[i] - want[i]) < 1e-3f;
                if (!ok) {
                    fprintf(stderr, "FAIL %s at %lu,%lu sample %lu: color %g %g %g %g depth %g stencil %u\n", g_case,
                            (unsigned long)x, (unsigned long)y, (unsigned long)s, p->color[0], p->color[1],
                            p->color[2], p->color[3], p->depth, p->stencil);
                    return NO;
                }
            }
    printf("PASS %s: draw, holes, shader reads\n", g_case);
    return YES;
}

static BOOL bufferCase(MTLSparsePageSize pageSize, NSUInteger page) {
    snprintf(g_case, sizeof(g_case), "buffer %luK", (unsigned long)(page / 1024));
    const NSUInteger length = page * 6 - 12;
    id<MTLBuffer> sparse = [g_dev newBufferWithLength:length options:MTLResourceStorageModePrivate
                              placementSparsePageSize:pageSize];
    id<MTLBuffer> other = [g_dev newBufferWithLength:length options:MTLResourceStorageModePrivate
                             placementSparsePageSize:pageSize];
    id<MTLHeap> heap = placementHeap(pageSize, page * 16);
    id<MTLBuffer> in = [g_dev newBufferWithLength:length options:MTLResourceStorageModeShared];
    id<MTLBuffer> out = [g_dev newBufferWithLength:length options:MTLResourceStorageModeShared];
    CHECK(sparse && other && heap && in && out && !sparse.contents && sparse.length == length);
    CHECK(!sparse.allocatedSize);

    MTL4UpdateSparseBufferMappingOperation map = {0};
    map.mode = MTLSparseTextureMappingModeMap;
    map.bufferRange = NSMakeRange(0, 6);
    map.heapOffset = 2;
    [g_queue4 updateBufferMappings:sparse heap:heap operations:&map count:1];
    CHECK(sparse.allocatedSize == 6 * page);

    BOOL (^copy)(id<MTLBuffer>, id<MTLBuffer>) = ^BOOL(id<MTLBuffer> from, id<MTLBuffer> to) {
        id<MTLCommandBuffer> cb = [g_queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:from sourceOffset:0 toBuffer:to destinationOffset:0 size:length];
        [blit endEncoding];
        return run(cb);
    };
    fillPattern(in.contents, length, 3, NO);
    CHECK(copy(in, sparse) && copy(sparse, out) && !memcmp(in.contents, out.contents, length));

    /* An unaligned fill, then unmap the second tile. */
    id<MTLCommandBuffer> cb = [g_queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit fillBuffer:sparse range:NSMakeRange(5, page * 2 + 3) value:0x5A];
    [blit endEncoding];
    CHECK(run(cb));
    uint8_t *expect = malloc(length);
    memcpy(expect, in.contents, length);
    memset(expect + 5, 0x5A, page * 2 + 3);
    CHECK(copy(sparse, out) && !memcmp(expect, out.contents, length));
    MTL4UpdateSparseBufferMappingOperation unmap = {0};
    unmap.mode = MTLSparseTextureMappingModeUnmap;
    unmap.bufferRange = NSMakeRange(1, 1);
    [g_queue4 updateBufferMappings:sparse heap:nil operations:&unmap count:1];
    memset(expect + page, 0, page);
    CHECK(copy(sparse, out) && !memcmp(expect, out.contents, length));
    CHECK(copy(in, sparse) && copy(sparse, out));
    memcpy(expect, in.contents, length);
    memset(expect + page, 0, page);
    CHECK(!memcmp(expect, out.contents, length));

    /* Tiles 2..3 of the first buffer become tiles 0..1 of the second. */
    MTL4CopySparseBufferMappingOperation alias = {0};
    alias.sourceRange = NSMakeRange(2, 2);
    alias.destinationOffset = 0;
    [g_queue4 copyBufferMappingsFromBuffer:sparse toBuffer:other operations:&alias count:1];
    CHECK(other.allocatedSize == 2 * page);
    CHECK(copy(other, out) && !memcmp(out.contents, (uint8_t *)in.contents + 2 * page, 2 * page));
    for (NSUInteger i = 2 * page; i < length; ++i) CHECK(((uint8_t *)out.contents)[i] == 0);

    /* Out-of-range requests are refused. */
    map.heapOffset = 15;
    BOOL refused = NO;
    @try { [g_queue4 updateBufferMappings:sparse heap:heap operations:&map count:1]; }
    @catch (NSException *e) { refused = [e.name isEqualToString:NSInvalidArgumentException]; }
    CHECK(refused);
    free(expect);
    printf("PASS %s: map, copy, fill, unmap, alias, bounds\n", g_case);
    return YES;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2 || ![[NSBundle bundleWithPath:@(argv[1])] load]) return 2;
        NSError *error = nil;
        g_dev = [NSClassFromString(@"GarnetDevice") createDefaultDeviceWithError:&error];
        g_queue = [g_dev newCommandQueue];
        g_queue4 = [g_dev newMTL4CommandQueue];
        if (!g_dev || !g_queue || !g_queue4) { NSLog(@"%@", error); return 2; }

        const Format formats[] = {
            {MTLPixelFormatR8Unorm, 1, 1, "r8"},           {MTLPixelFormatRG8Unorm, 2, 1, "rg8"},
            {MTLPixelFormatRGBA8Unorm, 4, 1, "rgba8"},     {MTLPixelFormatRG32Float, 8, 1, "rg32f"},
            {MTLPixelFormatRGBA32Uint, 16, 1, "rgba32u"},  {MTLPixelFormatBC1_RGBA, 8, 4, "bc1"},
            {MTLPixelFormatBC7_RGBAUnorm, 16, 4, "bc7"},   {MTLPixelFormatDepth32Float, 4, 1, "depth32f"},
            {MTLPixelFormatDepth16Unorm, 2, 1, "depth16"}, {MTLPixelFormatStencil8, 1, 1, "stencil8"},
        };
        const Shape shapes[] = {
            {MTLTextureType2D, 768, 520, 1, 1, 1, "2d"},
            {MTLTextureType2D, 1024, 1024, 1, 1, 11, "2d-mips"},
            {MTLTextureType2DArray, 512, 384, 1, 3, 10, "array"},
            {MTLTextureTypeCube, 512, 512, 1, 1, 10, "cube"},
            {MTLTextureTypeCubeArray, 256, 256, 1, 2, 1, "cube-array"},
            {MTLTextureType3D, 160, 128, 48, 1, 1, "3d"},
            {MTLTextureType3D, 128, 128, 64, 1, 8, "3d-mips"},
        };
        BOOL ok = YES;
        for (int p = 0; p < 2; ++p) {
            const MTLSparsePageSize pageSize = p ? MTLSparsePageSize64 : MTLSparsePageSize16;
            const NSUInteger page = p ? 65536 : 16384;
            for (size_t f = 0; f < sizeof(formats) / sizeof(formats[0]); ++f)
                for (size_t s = 0; s < sizeof(shapes) / sizeof(shapes[0]); ++s) {
                    const BOOL volume = shapes[s].type == MTLTextureType3D;
                    if (volume && (formats[f].block > 1 || formats[f].format == MTLPixelFormatDepth32Float ||
                                   formats[f].format == MTLPixelFormatDepth16Unorm ||
                                   formats[f].format == MTLPixelFormatStencil8))
                        continue;
                    @autoreleasepool {
                        @try { ok &= textureCase(&formats[f], &shapes[s], pageSize, page); }
                        @catch (NSException *e) {
                            fprintf(stderr, "FAIL %s: %s\n", g_case, e.description.UTF8String);
                            ok = NO;
                        }
                    }
                }
            @autoreleasepool { ok &= bufferCase(pageSize, page); }
        }
        for (NSUInteger samples = 1; samples <= 8; samples *= 2) {
            if (![g_dev supportsTextureSampleCount:samples]) continue;
            for (int d = 0; d < 2; ++d) {
                @autoreleasepool {
                    @try { ok &= drawCase(d ? MTLPixelFormatDepth16Unorm : MTLPixelFormatDepth32Float, samples); }
                    @catch (NSException *e) {
                        fprintf(stderr, "FAIL %s: %s\n", g_case, e.description.UTF8String);
                        ok = NO;
                    }
                }
            }
        }
        return ok ? 0 : 1;
    }
}
