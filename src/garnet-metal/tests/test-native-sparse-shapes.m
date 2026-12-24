// SPDX-License-Identifier: MIT
// Sparse textures and buffers of every supported shape: contents survive a full mapping,
// unmapped tiles read zero and drop writes, and mapping copies alias the same memory.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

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
            MTLRenderPassAttachmentDescriptor *a = depth ? (id)pass.depthAttachment : (id)pass.colorAttachments[0];
            a.texture = tex;
            a.loadAction = MTLLoadActionClear;
            a.storeAction = MTLStoreActionStore;
            if (depth) pass.depthAttachment.clearDepth = 0.0;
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
                    if (volume && (formats[f].block > 1 || formats[f].format == MTLPixelFormatDepth32Float))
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
        return ok ? 0 : 1;
    }
}
