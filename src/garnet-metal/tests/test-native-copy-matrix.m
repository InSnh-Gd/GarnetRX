// SPDX-License-Identifier: MIT
// Copy coverage over texture types, storage modes, element sizes, mip levels, slices and
// planes. Every expected value is computed on the CPU.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

@interface NSObject (GmTestDevice)
+ (id)createDefaultDeviceWithError:(NSError **)error;
@end

/* Blit SPI that the public headers do not declare. */
typedef struct {
    __unsafe_unretained id origin;
    __unsafe_unretained id dimensions;
} TensorSlice;
@interface NSObject (GmBlitSpi)
- (void)fillBuffer:(id)buffer range:(NSRange)range pattern4:(uint32_t)pattern;
- (void)fillTexture:(id)texture level:(NSUInteger)level slice:(NSUInteger)slice region:(MTLRegion)region
              bytes:(const void *)bytes length:(NSUInteger)length;
- (void)fillTexture:(id)texture level:(NSUInteger)level slice:(NSUInteger)slice region:(MTLRegion)region
              color:(MTLClearColor)color;
- (void)fillTexture:(id)texture level:(NSUInteger)level slice:(NSUInteger)slice region:(MTLRegion)region
              color:(MTLClearColor)color pixelFormat:(MTLPixelFormat)format;
- (void)copyFromTensor:(id)source sourceSlice:(TensorSlice)sourceSlice
              toTensor:(id)destination destinationSlice:(TensorSlice)destinationSlice;
@end

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { if (++failures < 40) \
    NSLog(@"FAIL line %d: %@", __LINE__, [NSString stringWithFormat:__VA_ARGS__]); } } while (0)

static id<MTLDevice> device;
static id<MTLCommandQueue> queue;

static BOOL run(id<MTLCommandBuffer> cb) {
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) NSLog(@"command buffer error %@", cb.error);
    return cb.status == MTLCommandBufferStatusCompleted;
}

static id<MTLBuffer> shared_buffer(NSUInteger length) {
    return [device newBufferWithLength:length ? length : 1 options:MTLResourceStorageModeShared];
}

static void fill_pattern(uint8_t *p, NSUInteger n, uint32_t seed) {
    for (NSUInteger i = 0; i < n; ++i) {
        uint32_t v = (uint32_t)i * 2654435761u + seed * 40503u;
        p[i] = (uint8_t)((v >> 13) ^ v);
    }
}

typedef struct {
    MTLTextureType type;
    MTLPixelFormat format;
    NSUInteger bpe, block;      /* bytes per element, block edge */
    NSUInteger width, height, depth, layers, levels;
} Shape;

static NSUInteger slices_of(Shape s) {
    if (s.type == MTLTextureTypeCube) return 6;
    if (s.type == MTLTextureTypeCubeArray) return 6 * s.layers;
    return s.layers;
}

static id<MTLTexture> make(Shape s, MTLStorageMode storage) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.textureType = s.type;
    td.pixelFormat = s.format;
    td.width = s.width;
    td.height = s.height;
    td.depth = s.depth;
    td.arrayLength = s.type == MTLTextureTypeCube ? 1 : s.layers;
    td.mipmapLevelCount = s.levels;
    td.storageMode = storage;
    td.usage = MTLTextureUsageShaderRead;
    return [device newTextureWithDescriptor:td];
}

typedef struct { NSUInteger w, h, d, bw, bh; } Level; /* pixels, then elements */

static Level level_of(Shape s, NSUInteger l) {
    Level v = {MAX(s.width >> l, 1u), MAX(s.height >> l, 1u), MAX(s.depth >> l, 1u), 0, 0};
    v.bw = (v.w + s.block - 1) / s.block;
    v.bh = (v.h + s.block - 1) / s.block;
    return v;
}

/* Tightly packed expected contents of one subresource. */
static NSMutableData *expected(Shape s, NSUInteger l, uint32_t seed) {
    const Level v = level_of(s, l);
    NSMutableData *data = [NSMutableData dataWithLength:v.bw * v.bh * v.d * s.bpe];
    fill_pattern(data.mutableBytes, data.length, seed);
    return data;
}

/* A buffer image of a region with padding between rows and images and a leading offset. */
typedef struct { NSUInteger offset, row, image, length; } Pitch;

static Pitch pitch_for(Shape s, Level v, NSUInteger offset, NSUInteger rowPad) {
    Pitch p = {offset, (v.bw + rowPad) * s.bpe, 0, 0};
    p.image = p.row * (v.bh + 1);
    p.length = offset + p.image * v.d;
    return p;
}

static void upload(id<MTLBlitCommandEncoder> blit, Shape s, id<MTLTexture> tex, NSUInteger level,
                   NSUInteger slice, NSData *tight, NSUInteger offset, NSUInteger rowPad) {
    const Level v = level_of(s, level);
    const Pitch p = pitch_for(s, v, offset, rowPad);
    id<MTLBuffer> buf = shared_buffer(p.length);
    for (NSUInteger z = 0; z < v.d; ++z)
        for (NSUInteger y = 0; y < v.bh; ++y)
            memcpy((uint8_t *)buf.contents + p.offset + z * p.image + y * p.row,
                   (const uint8_t *)tight.bytes + (z * v.bh + y) * v.bw * s.bpe, v.bw * s.bpe);
    [blit copyFromBuffer:buf sourceOffset:p.offset sourceBytesPerRow:p.row sourceBytesPerImage:p.image
              sourceSize:MTLSizeMake(v.w, v.h, v.d) toTexture:tex destinationSlice:slice
        destinationLevel:level destinationOrigin:MTLOriginMake(0, 0, 0)];
}

typedef struct { id<MTLBuffer> buf; Pitch p; } Download;

static Download download(id<MTLBlitCommandEncoder> blit, Shape s, id<MTLTexture> tex, NSUInteger level,
                         NSUInteger slice, NSUInteger offset, NSUInteger rowPad) {
    const Level v = level_of(s, level);
    Download d = {nil, pitch_for(s, v, offset, rowPad)};
    d.buf = shared_buffer(d.p.length);
    memset(d.buf.contents, 0xcd, d.buf.length);
    [blit copyFromTexture:tex sourceSlice:slice sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(v.w, v.h, v.d) toBuffer:d.buf destinationOffset:d.p.offset
   destinationBytesPerRow:d.p.row destinationBytesPerImage:d.p.image];
    return d;
}

/* Compare the region and require the padding to be untouched. */
static NSUInteger mismatches(Shape s, NSUInteger level, Download d, NSData *tight) {
    const Level v = level_of(s, level);
    NSMutableData *want = [NSMutableData dataWithLength:d.p.length];
    memset(want.mutableBytes, 0xcd, want.length);
    for (NSUInteger z = 0; z < v.d; ++z)
        for (NSUInteger y = 0; y < v.bh; ++y)
            memcpy((uint8_t *)want.mutableBytes + d.p.offset + z * d.p.image + y * d.p.row,
                   (const uint8_t *)tight.bytes + (z * v.bh + y) * v.bw * s.bpe, v.bw * s.bpe);
    NSUInteger bad = 0;
    const uint8_t *a = d.buf.contents, *b = want.bytes;
    for (NSUInteger i = 0; i < want.length; ++i) bad += a[i] != b[i];
    return bad;
}

/* Copy the model's region the way the GPU should. */
static void model_copy(Shape s, NSData *src, NSUInteger srcLevel, MTLOrigin from, NSMutableData *dst,
                       NSUInteger dstLevel, MTLOrigin to, MTLSize size) {
    const Level a = level_of(s, srcLevel), b = level_of(s, dstLevel);
    const NSUInteger w = (size.width + s.block - 1) / s.block, h = (size.height + s.block - 1) / s.block;
    for (NSUInteger z = 0; z < size.depth; ++z)
        for (NSUInteger y = 0; y < h; ++y)
            memcpy((uint8_t *)dst.mutableBytes +
                       (((to.z + z) * b.bh + to.y / s.block + y) * b.bw + to.x / s.block) * s.bpe,
                   (const uint8_t *)src.bytes +
                       (((from.z + z) * a.bh + from.y / s.block + y) * a.bw + from.x / s.block) * s.bpe,
                   w * s.bpe);
}

static const char *storage_name(MTLStorageMode m) { return m == MTLStorageModeShared ? "shared" : "private"; }

static void check_shape(Shape s, MTLStorageMode sa, MTLStorageMode sb, NSUInteger offset, NSUInteger rowPad) {
    const int before = failures;
    id<MTLTexture> a = make(s, sa), b = make(s, sb);
    CHECK(a && b, @"textures type %lu fmt %lu", (unsigned long)s.type, (unsigned long)s.format);
    if (!a || !b) return;
    const NSUInteger slices = slices_of(s);
    NSMutableArray<NSMutableData *> *ma = [NSMutableArray array], *mb = [NSMutableArray array];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    for (NSUInteger sl = 0; sl < slices; ++sl)
        for (NSUInteger l = 0; l < s.levels; ++l) {
            [ma addObject:expected(s, l, (uint32_t)(1 + sl * 16 + l))];
            [mb addObject:expected(s, l, (uint32_t)(1001 + sl * 16 + l))];
            upload(blit, s, a, l, sl, ma.lastObject, offset, rowPad);
            upload(blit, s, b, l, sl, mb.lastObject, offset, rowPad);
        }
    /* A region of each level into the other texture, moved by one block and one slice. */
    for (NSUInteger sl = 0; sl < slices; ++sl)
        for (NSUInteger l = 0; l < s.levels; ++l) {
            const Level v = level_of(s, l);
            const NSUInteger ds = (sl + 1) % slices;
            MTLOrigin from = MTLOriginMake(v.w > 2 * s.block ? s.block : 0, v.h > 2 * s.block ? s.block : 0,
                                           v.d > 2 ? 1 : 0);
            MTLSize size = MTLSizeMake(v.w - from.x, v.h - from.y, v.d - from.z);
            if (size.width > s.block && size.width % s.block == 0) size.width -= s.block;
            MTLOrigin to = MTLOriginMake(0, 0, 0);
            [blit copyFromTexture:a sourceSlice:sl sourceLevel:l sourceOrigin:from sourceSize:size toTexture:b
                 destinationSlice:ds destinationLevel:l destinationOrigin:to];
            model_copy(s, ma[sl * s.levels + l], l, from, mb[ds * s.levels + l], l, to, size);
        }
    NSMutableArray *outs = [NSMutableArray array];
    Download *d = calloc(slices * s.levels, sizeof(Download));
    for (NSUInteger sl = 0; sl < slices; ++sl)
        for (NSUInteger l = 0; l < s.levels; ++l) {
            d[sl * s.levels + l] = download(blit, s, b, l, sl, offset, rowPad);
            [outs addObject:d[sl * s.levels + l].buf];
        }
    [blit endEncoding];
    CHECK(run(cb), @"commands type %lu fmt %lu %s->%s", (unsigned long)s.type, (unsigned long)s.format,
          storage_name(sa), storage_name(sb));
    for (NSUInteger i = 0; i < slices * s.levels; ++i) {
        const NSUInteger bad = mismatches(s, i % s.levels, d[i], mb[i]);
        CHECK(!bad, @"type %lu fmt %lu %s->%s slice %lu level %lu: %lu bytes", (unsigned long)s.type,
              (unsigned long)s.format, storage_name(sa), storage_name(sb), (unsigned long)(i / s.levels),
              (unsigned long)(i % s.levels), (unsigned long)bad);
    }
    free(d);

    /* CPU access on shared textures: read everything, then rewrite one region. */
    if (sb == MTLStorageModeShared) {
        for (NSUInteger sl = 0; sl < slices; ++sl)
            for (NSUInteger l = 0; l < s.levels; ++l) {
                const Level v = level_of(s, l);
                NSMutableData *model = mb[sl * s.levels + l];
                NSMutableData *got = [NSMutableData dataWithLength:model.length];
                const BOOL one = s.type == MTLTextureType1D || s.type == MTLTextureType1DArray;
                [b getBytes:got.mutableBytes bytesPerRow:v.bw * s.bpe
                    bytesPerImage:one ? 0 : v.bw * v.bh * s.bpe
                       fromRegion:MTLRegionMake3D(0, 0, 0, v.w, v.h, v.d) mipmapLevel:l slice:sl];
                CHECK([got isEqualToData:model], @"getBytes type %lu fmt %lu slice %lu level %lu",
                      (unsigned long)s.type, (unsigned long)s.format, (unsigned long)sl, (unsigned long)l);
                NSData *fresh = expected(s, l, (uint32_t)(5000 + sl * 16 + l));
                [b replaceRegion:MTLRegionMake3D(0, 0, 0, v.w, v.h, v.d) mipmapLevel:l slice:sl
                       withBytes:fresh.bytes bytesPerRow:v.bw * s.bpe
                   bytesPerImage:one ? 0 : v.bw * v.bh * s.bpe];
                [model setData:fresh];
            }
        cb = [queue commandBuffer];
        blit = [cb blitCommandEncoder];
        NSMutableArray *keep = [NSMutableArray array];
        Download *r = calloc(slices * s.levels, sizeof(Download));
        for (NSUInteger sl = 0; sl < slices; ++sl)
            for (NSUInteger l = 0; l < s.levels; ++l) {
                r[sl * s.levels + l] = download(blit, s, b, l, sl, 0, 0);
                [keep addObject:r[sl * s.levels + l].buf];
            }
        [blit endEncoding];
        CHECK(run(cb), @"readback");
        for (NSUInteger i = 0; i < slices * s.levels; ++i)
            CHECK(!mismatches(s, i % s.levels, r[i], mb[i]), @"replaceRegion type %lu fmt %lu sub %lu",
                  (unsigned long)s.type, (unsigned long)s.format, (unsigned long)i);
        free(r);
    }
    if (failures != before)
        NSLog(@"shape type %lu fmt %lu %s->%s offset %lu pad %lu failed", (unsigned long)s.type,
              (unsigned long)s.format, storage_name(sa), storage_name(sb), (unsigned long)offset,
              (unsigned long)rowPad);
}

static void color_matrix(void) {
    const struct { MTLPixelFormat format; NSUInteger bpe; } formats[] = {
        {MTLPixelFormatR8Unorm, 1}, {MTLPixelFormatRG8Unorm, 2}, {MTLPixelFormatRGBA8Unorm, 4},
        {MTLPixelFormatRGBA16Uint, 8}, {MTLPixelFormatRGBA32Uint, 16}};
    const Shape shapes[] = {
        {MTLTextureType1D, 0, 0, 1, 67, 1, 1, 1, 1},
        {MTLTextureType1DArray, 0, 0, 1, 33, 1, 1, 3, 1},
        {MTLTextureType2D, 0, 0, 1, 67, 35, 1, 1, 4},
        {MTLTextureType2DArray, 0, 0, 1, 37, 21, 1, 3, 3},
        {MTLTextureTypeCube, 0, 0, 1, 24, 24, 1, 1, 3},
        {MTLTextureTypeCubeArray, 0, 0, 1, 12, 12, 1, 2, 2},
        {MTLTextureType3D, 0, 0, 1, 35, 19, 9, 1, 4},
    };
    for (unsigned f = 0; f < 5; ++f)
        for (unsigned t = 0; t < 7; ++t) {
            Shape s = shapes[t];
            s.format = formats[f].format;
            s.bpe = formats[f].bpe;
            const NSUInteger offset = s.bpe < 16 ? s.bpe : 4;
            check_shape(s, MTLStorageModePrivate, MTLStorageModePrivate, offset, 1);
            check_shape(s, MTLStorageModeShared, MTLStorageModePrivate, 0, 0);
            check_shape(s, MTLStorageModePrivate, MTLStorageModeShared, offset, 3);
        }
    /* Buffer offsets below the element size, and large textures. */
    Shape odd = {MTLTextureType2DArray, MTLPixelFormatRGBA8Unorm, 4, 1, 31, 17, 1, 2, 2};
    check_shape(odd, MTLStorageModePrivate, MTLStorageModePrivate, 1, 1);
    Shape wide = {MTLTextureType2DArray, MTLPixelFormatRGBA32Uint, 16, 1, 29, 13, 1, 2, 2};
    check_shape(wide, MTLStorageModePrivate, MTLStorageModePrivate, 2, 1);
    Shape big = {MTLTextureType2D, MTLPixelFormatRGBA8Unorm, 4, 1, 1030, 517, 1, 1, 5};
    check_shape(big, MTLStorageModePrivate, MTLStorageModePrivate, 4, 1);
    Shape volume = {MTLTextureType3D, MTLPixelFormatRGBA8Unorm, 4, 1, 130, 70, 33, 1, 5};
    check_shape(volume, MTLStorageModePrivate, MTLStorageModePrivate, 4, 1);
    NSLog(@"color matrix done, %d failures", failures);
}

/* BC4 blocks with equal endpoints decode to one value: sampling then shows that every block
 * of every level landed where the texture unit looks for it. */
static void compressed_decode(Shape s, MTLStorageMode storage, id<MTLComputePipelineState> pso) {
    id<MTLTexture> src = make(s, storage), tex = make(s, MTLStorageModePrivate);
    CHECK(src && tex, @"bc4 textures");
    if (!src || !tex) return;
    const NSUInteger slices = slices_of(s);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    for (NSUInteger sl = 0; sl < slices; ++sl)
        for (NSUInteger l = 0; l < s.levels; ++l) {
            const Level v = level_of(s, l);
            NSMutableData *blocks = [NSMutableData dataWithLength:v.bw * v.bh * v.d * 8];
            uint8_t *p = blocks.mutableBytes;
            for (NSUInteger i = 0; i < v.bw * v.bh * v.d; ++i, p += 8)
                p[0] = p[1] = (uint8_t)(i * 7 + l * 53 + sl * 101 + 1);
            upload(blit, s, src, l, sl, blocks, 8, 1);
            [blit copyFromTexture:src sourceSlice:sl sourceLevel:l sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(v.w, v.h, v.d) toTexture:tex destinationSlice:sl
                 destinationLevel:l destinationOrigin:MTLOriginMake(0, 0, 0)];
        }
    [blit endEncoding];
    CHECK(run(cb), @"bc4 upload");
    for (NSUInteger sl = 0; sl < slices; ++sl)
        for (NSUInteger l = 0; l < s.levels; ++l) {
            const Level v = level_of(s, l);
            id<MTLBuffer> out = shared_buffer(v.w * v.h * v.d * 4);
            const uint32_t args[2] = {(uint32_t)sl, (uint32_t)l};
            cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pso];
            [enc setTexture:tex atIndex:0];
            [enc setBuffer:out offset:0 atIndex:0];
            [enc setBytes:args length:sizeof(args) atIndex:1];
            [enc dispatchThreads:MTLSizeMake(v.w, v.h, v.d) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [enc endEncoding];
            CHECK(run(cb), @"bc4 sample");
            const float *got = out.contents;
            NSUInteger bad = 0;
            for (NSUInteger z = 0; z < v.d; ++z)
                for (NSUInteger y = 0; y < v.h; ++y)
                    for (NSUInteger x = 0; x < v.w; ++x) {
                        const NSUInteger block = (z * v.bh + y / 4) * v.bw + x / 4;
                        const int want = (uint8_t)(block * 7 + l * 53 + sl * 101 + 1);
                        bad += labs(lroundf(got[(z * v.h + y) * v.w + x] * 255.0f) - want) > 1;
                    }
            CHECK(!bad, @"bc4 type %lu %s slice %lu level %lu %lux%lu: %lu texels", (unsigned long)s.type,
                  storage_name(storage), (unsigned long)sl, (unsigned long)l, (unsigned long)v.w,
                  (unsigned long)v.h, (unsigned long)bad);
        }
}

static id<MTLLibrary> library(NSString *source) {
    NSError *error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:[@"#include <metal_stdlib>\nusing namespace metal;\n"
                                                          stringByAppendingString:source]
                                              options:nil error:&error];
    CHECK(lib, @"library %@", error);
    return lib;
}

static id<MTLComputePipelineState> kernel(id<MTLLibrary> lib, NSString *name) {
    NSError *error = nil;
    id<MTLComputePipelineState> pso =
        [device newComputePipelineStateWithFunction:[lib newFunctionWithName:name] error:&error];
    CHECK(pso, @"pipeline %@ %@", name, error);
    return pso;
}

static void compressed(void) {
    const Shape bc1 = {MTLTextureType2D, MTLPixelFormatBC1_RGBA, 8, 4, 100, 60, 1, 1, 7};
    const Shape bc7 = {MTLTextureType2DArray, MTLPixelFormatBC7_RGBAUnorm, 16, 4, 68, 36, 1, 3, 4};
    const Shape cube = {MTLTextureTypeCube, MTLPixelFormatBC3_RGBA, 16, 4, 40, 40, 1, 1, 4};
    const Shape big = {MTLTextureType2D, MTLPixelFormatBC7_RGBAUnorm, 16, 4, 1028, 516, 1, 1, 6};
    const Shape volume = {MTLTextureType3D, MTLPixelFormatBC1_RGBA, 8, 4, 36, 20, 5, 1, 3};
    const Shape all[] = {bc1, bc7, cube, big, volume};
    for (unsigned i = 0; i < 5; ++i) {
        check_shape(all[i], MTLStorageModePrivate, MTLStorageModePrivate, all[i].bpe, 1);
        check_shape(all[i], MTLStorageModeShared, MTLStorageModePrivate, 0, 0);
        check_shape(all[i], MTLStorageModePrivate, MTLStorageModeShared, 0, 2);
    }
    id<MTLLibrary> lib = library(
        @"kernel void bc_array(texture2d_array<float> t [[texture(0)]], device float *out [[buffer(0)]],\n"
         " constant uint2 &a [[buffer(1)]], uint3 p [[thread_position_in_grid]],\n"
         " uint3 size [[threads_per_grid]]) { out[p.y*size.x+p.x] = t.read(p.xy, a.x, a.y).x; }\n"
         "kernel void bc_2d(texture2d<float> t [[texture(0)]], device float *out [[buffer(0)]],\n"
         " constant uint2 &a [[buffer(1)]], uint3 p [[thread_position_in_grid]],\n"
         " uint3 size [[threads_per_grid]]) { out[p.y*size.x+p.x] = t.read(p.xy, a.y).x; }\n"
         "kernel void bc_3d(texture3d<float> t [[texture(0)]], device float *out [[buffer(0)]],\n"
         " constant uint2 &a [[buffer(1)]], uint3 p [[thread_position_in_grid]],\n"
         " uint3 size [[threads_per_grid]]) { out[(p.z*size.y+p.y)*size.x+p.x] = t.read(p, a.y).x; }\n");
    if (!lib) return;
    const Shape d2 = {MTLTextureType2D, MTLPixelFormatBC4_RUnorm, 8, 4, 500, 300, 1, 1, 9};
    const Shape array = {MTLTextureType2DArray, MTLPixelFormatBC4_RUnorm, 8, 4, 100, 60, 1, 3, 7};
    const Shape d3 = {MTLTextureType3D, MTLPixelFormatBC4_RUnorm, 8, 4, 68, 36, 6, 1, 4};
    compressed_decode(d2, MTLStorageModePrivate, kernel(lib, @"bc_2d"));
    compressed_decode(d2, MTLStorageModeShared, kernel(lib, @"bc_2d"));
    compressed_decode(array, MTLStorageModePrivate, kernel(lib, @"bc_array"));
    compressed_decode(d3, MTLStorageModePrivate, kernel(lib, @"bc_3d"));
    NSLog(@"compressed done, %d failures", failures);
}

static const char *kRenderSource =
    "vertex float4 full_vs(uint i [[vertex_id]]) {"
    " return float4(float((i << 1) & 2) * 2 - 1, float(i & 2) * 2 - 1, 0, 1); }\n"
    "fragment uint color_fs(float4 p [[position]], uint s [[sample_id]]) {"
    " return uint(p.x) * 7 + uint(p.y) * 131 + s * 100000 + 1; }\n"
    "struct Z { float z [[depth(any)]]; };\n"
    "fragment Z depth_fs(float4 p [[position]], uint s [[sample_id]]) {"
    " return Z{float(uint(p.x) + uint(p.y) * 32 + s * 1024 + 1) / 8192.0f}; }\n"
    "kernel void read_color(texture2d_ms<uint> t [[texture(0)]], device uint *out [[buffer(0)]],"
    " uint3 p [[thread_position_in_grid]], uint3 size [[threads_per_grid]]) {"
    " out[(p.z * size.y + p.y) * size.x + p.x] = t.read(p.xy, p.z).x; }\n"
    "kernel void read_depth(depth2d_ms<float> t [[texture(0)]], device float *out [[buffer(0)]],"
    " uint3 p [[thread_position_in_grid]], uint3 size [[threads_per_grid]]) {"
    " out[(p.z * size.y + p.y) * size.x + p.x] = t.read(p.xy, p.z); }\n";

static void multisample(BOOL depth) {
    enum { W = 27, H = 19, S = 4 };
    id<MTLLibrary> lib = library(@(kRenderSource));
    if (!lib) return;
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.textureType = MTLTextureType2DMultisample;
    td.pixelFormat = depth ? MTLPixelFormatDepth32Float : MTLPixelFormatR32Uint;
    td.width = W;
    td.height = H;
    td.sampleCount = S;
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> a = [device newTextureWithDescriptor:td], b = [device newTextureWithDescriptor:td];
    CHECK(a && b, @"msaa textures");
    if (!a || !b) return;
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"full_vs"];
    pd.fragmentFunction = [lib newFunctionWithName:depth ? @"depth_fs" : @"color_fs"];
    pd.rasterSampleCount = S;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    id<MTLDepthStencilState> state = nil;
    if (depth) {
        pd.depthAttachmentPixelFormat = td.pixelFormat;
        MTLDepthStencilDescriptor *ds = [MTLDepthStencilDescriptor new];
        ds.depthCompareFunction = MTLCompareFunctionAlways;
        ds.depthWriteEnabled = YES;
        state = [device newDepthStencilStateWithDescriptor:ds];
    } else {
        pd.colorAttachments[0].pixelFormat = td.pixelFormat;
    }
    NSError *error = nil;
    id<MTLRenderPipelineState> pso = [device newRenderPipelineStateWithDescriptor:pd error:&error];
    CHECK(pso, @"msaa pipeline %@", error);
    if (!pso) return;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    for (id<MTLTexture> target in @[a, b]) {
        if (depth) {
            pass.depthAttachment.texture = target;
            pass.depthAttachment.loadAction = MTLLoadActionClear;
            pass.depthAttachment.clearDepth = 0;
            pass.depthAttachment.storeAction = MTLStoreActionStore;
        } else {
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        }
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
        if (target == a) {
            [enc setRenderPipelineState:pso];
            if (state) [enc setDepthStencilState:state];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding];
    }
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:a sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(3, 2, 0)
               sourceSize:MTLSizeMake(20, 11, 1) toTexture:b destinationSlice:0 destinationLevel:0
        destinationOrigin:MTLOriginMake(5, 4, 0)];
    [blit endEncoding];
    id<MTLBuffer> out = shared_buffer(W * H * S * 4);
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:kernel(lib, depth ? @"read_depth" : @"read_color")];
    [enc setTexture:b atIndex:0];
    [enc setBuffer:out offset:0 atIndex:0];
    [enc dispatchThreads:MTLSizeMake(W, H, S) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    CHECK(run(cb), @"msaa commands depth=%d", depth);
    NSUInteger bad = 0;
    for (NSUInteger s = 0; s < S; ++s)
        for (NSUInteger y = 0; y < H; ++y)
            for (NSUInteger x = 0; x < W; ++x) {
                const BOOL inside = x >= 5 && x < 25 && y >= 4 && y < 15;
                const NSUInteger i = (s * H + y) * W + x, sx = x - 2, sy = y - 2;
                if (depth) {
                    const float want = inside ? (float)(sx + sy * 32 + s * 1024 + 1) / 8192.0f : 0.0f;
                    bad += ((const float *)out.contents)[i] != want;
                } else {
                    const uint32_t want = inside ? (uint32_t)(sx * 7 + sy * 131 + s * 100000 + 1) : 0;
                    bad += ((const uint32_t *)out.contents)[i] != want;
                }
            }
    CHECK(!bad, @"multisample copy depth=%d: %lu samples", depth, (unsigned long)bad);
}

/* One plane of a depth/stencil texture through buffers and between textures. */
static void plane(MTLTextureType type, MTLPixelFormat format, NSUInteger bpe, MTLBlitOption option,
                  NSUInteger layers, NSUInteger levels) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.textureType = type;
    td.pixelFormat = format;
    td.width = type == MTLTextureTypeCube ? 40 : 57;
    td.height = type == MTLTextureTypeCube ? 40 : 31;
    td.arrayLength = type == MTLTextureType2DArray ? layers : 1;
    td.mipmapLevelCount = levels;
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> a = [device newTextureWithDescriptor:td], b = [device newTextureWithDescriptor:td];
    CHECK(a && b, @"plane textures %lu", (unsigned long)format);
    if (!a || !b) return;
    const NSUInteger slices = type == MTLTextureTypeCube ? 6 : layers;
    NSMutableArray *in = [NSMutableArray array], *out = [NSMutableArray array];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    for (NSUInteger sl = 0; sl < slices; ++sl)
        for (NSUInteger l = 0; l < levels; ++l) {
            const NSUInteger w = MAX(td.width >> l, 1u), h = MAX(td.height >> l, 1u);
            id<MTLBuffer> src = shared_buffer(w * h * bpe);
            if (format == MTLPixelFormatDepth16Unorm || format == MTLPixelFormatStencil8 ||
                option == MTLBlitOptionStencilFromDepthStencil) {
                fill_pattern(src.contents, src.length, (uint32_t)(sl * 16 + l + 3));
            } else {
                for (NSUInteger i = 0; i < w * h; ++i)
                    ((float *)src.contents)[i] = (float)((i * 13 + sl * 977 + l * 311) % 4096) / 4096.0f;
            }
            [in addObject:src];
            [blit copyFromBuffer:src sourceOffset:0 sourceBytesPerRow:w * bpe sourceBytesPerImage:w * h * bpe
                      sourceSize:MTLSizeMake(w, h, 1) toTexture:a destinationSlice:sl destinationLevel:l
               destinationOrigin:MTLOriginMake(0, 0, 0) options:option];
        }
    [blit copyFromTexture:a sourceSlice:0 sourceLevel:0 toTexture:b destinationSlice:0 destinationLevel:0
               sliceCount:slices levelCount:levels];
    for (NSUInteger sl = 0; sl < slices; ++sl)
        for (NSUInteger l = 0; l < levels; ++l) {
            const NSUInteger w = MAX(td.width >> l, 1u), h = MAX(td.height >> l, 1u);
            id<MTLBuffer> dst = shared_buffer(w * h * bpe);
            [out addObject:dst];
            [blit copyFromTexture:b sourceSlice:sl sourceLevel:l sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(w, h, 1) toBuffer:dst destinationOffset:0
           destinationBytesPerRow:w * bpe destinationBytesPerImage:w * h * bpe options:option];
        }
    [blit endEncoding];
    CHECK(run(cb), @"plane commands %lu", (unsigned long)format);
    for (NSUInteger i = 0; i < in.count; ++i) {
        const uint8_t *want = [in[i] contents], *got = [out[i] contents];
        NSUInteger bad = 0, first = 0;
        for (NSUInteger k = [in[i] length]; k-- > 0;)
            if (want[k] != got[k]) { ++bad; first = k; }
        CHECK(!bad, @"plane fmt %lu option %lu slice %lu level %lu: %lu bytes, first %lu want %02x got %02x",
              (unsigned long)format, (unsigned long)option, (unsigned long)(i / levels),
              (unsigned long)(i % levels), (unsigned long)bad, (unsigned long)first, want[first], got[first]);
    }
}

static void depth_stencil(void) {
    plane(MTLTextureType2D, MTLPixelFormatDepth32Float, 4, MTLBlitOptionNone, 1, 5);
    plane(MTLTextureType2DArray, MTLPixelFormatDepth32Float, 4, MTLBlitOptionNone, 3, 4);
    plane(MTLTextureTypeCube, MTLPixelFormatDepth32Float, 4, MTLBlitOptionNone, 1, 3);
    plane(MTLTextureType2DArray, MTLPixelFormatDepth16Unorm, 2, MTLBlitOptionNone, 2, 4);
    plane(MTLTextureType2DArray, MTLPixelFormatStencil8, 1, MTLBlitOptionNone, 2, 4);
    plane(MTLTextureType2DArray, MTLPixelFormatDepth32Float_Stencil8, 4,
          MTLBlitOptionDepthFromDepthStencil, 2, 3);
    plane(MTLTextureType2DArray, MTLPixelFormatDepth32Float_Stencil8, 1,
          MTLBlitOptionStencilFromDepthStencil, 2, 3);
    NSLog(@"depth/stencil done, %d failures", failures);
}

/* A one-texel checkerboard averages to mid grey in linear light at every level. */
static void mipmaps(MTLTextureType type, MTLPixelFormat format) {
    const BOOL srgb = format == MTLPixelFormatRGBA8Unorm_sRGB || format == MTLPixelFormatBGRA8Unorm_sRGB;
    Shape s = {type, format, 4, 1, 32, 32, type == MTLTextureType3D ? 8 : 1,
               type == MTLTextureType2DArray ? 3 : type == MTLTextureTypeCubeArray ? 2 : 1, 6};
    id<MTLTexture> tex = make(s, MTLStorageModePrivate);
    CHECK(tex, @"mip texture %lu", (unsigned long)type);
    if (!tex) return;
    const NSUInteger slices = slices_of(s);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    for (NSUInteger sl = 0; sl < slices; ++sl) {
        NSMutableData *base = expected(s, 0, 0);
        uint8_t *p = base.mutableBytes;
        for (NSUInteger z = 0; z < s.depth; ++z)
            for (NSUInteger y = 0; y < 32; ++y)
                for (NSUInteger x = 0; x < 32; ++x, p += 4) {
                    p[0] = p[1] = (x + y + z) & 1 ? 255 : 0;
                    p[2] = (uint8_t)(sl * 20); /* tells the slices apart */
                    p[3] = 255;
                }
        upload(blit, s, tex, 0, sl, base, 0, 0);
    }
    [blit generateMipmapsForTexture:tex];
    NSMutableArray *keep = [NSMutableArray array];
    Download *d = calloc(slices * s.levels, sizeof(Download));
    for (NSUInteger sl = 0; sl < slices; ++sl)
        for (NSUInteger l = 1; l < s.levels; ++l) {
            d[sl * s.levels + l] = download(blit, s, tex, l, sl, 0, 0);
            [keep addObject:d[sl * s.levels + l].buf];
        }
    [blit endEncoding];
    CHECK(run(cb), @"mipmap commands %lu", (unsigned long)type);
    const int grey = srgb ? 188 : 128;
    for (NSUInteger sl = 0; sl < slices; ++sl)
        for (NSUInteger l = 1; l < s.levels; ++l) {
            const Level v = level_of(s, l);
            const uint8_t *got = d[sl * s.levels + l].buf.contents;
            NSUInteger bad = 0;
            for (NSUInteger i = 0; i < v.w * v.h * v.d; ++i) {
                const uint8_t *t = got + i / (v.w * v.h) * d[sl * s.levels + l].p.image + i % (v.w * v.h) * 4;
                bad += abs(t[0] - grey) > 2 || abs(t[1] - grey) > 2 ||
                       abs(t[2] - (int)(sl * 20)) > 2 || t[3] != 255;
            }
            CHECK(!bad, @"mipmap type %lu fmt %lu slice %lu level %lu: %lu texels", (unsigned long)type,
                  (unsigned long)format, (unsigned long)sl, (unsigned long)l, (unsigned long)bad);
        }
    free(d);
}

static void fills(void) {
    const NSUInteger length = (1u << 22) + 64;
    for (int storage = 0; storage < 2; ++storage) {
        id<MTLBuffer> buf = [device newBufferWithLength:length
            options:storage ? MTLResourceStorageModePrivate : MTLResourceStorageModeShared];
        id<MTLBuffer> out = shared_buffer(length);
        uint8_t *want = malloc(length);
        memset(want, 0x11, length);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit fillBuffer:buf range:NSMakeRange(0, length) value:0x11];
        NSUInteger at = 16;
        for (NSUInteger head = 0; head < 5; ++head)
            for (NSUInteger count = 0; count < 10; ++count, at += 32) {
                [blit fillBuffer:buf range:NSMakeRange(at + head, count) value:(uint8_t)(count + 0x40)];
                memset(want + at + head, (int)(count + 0x40), count);
            }
        [blit fillBuffer:buf range:NSMakeRange(4099, length - 4099 - 7) value:0xa7];
        memset(want + 4099, 0xa7, length - 4099 - 7);
        [blit fillBuffer:buf range:NSMakeRange(length, 0) value:1];
        [blit fillBuffer:buf range:NSMakeRange(length - 1, 1) value:2];
        want[length - 1] = 2;
        [blit copyFromBuffer:buf sourceOffset:0 toBuffer:out destinationOffset:0 size:length];
        [blit endEncoding];
        CHECK(run(cb), @"fill commands");
        CHECK(!memcmp(want, out.contents, length), @"fillBuffer storage %d", storage);
        free(want);
    }
}

typedef struct {
    MTLPixelFormat format, colorFormat; /* colorFormat: the pixelFormat: variant when not the texture's */
    NSUInteger bpe, block;
    BOOL color;
    MTLClearColor value;
    uint8_t texel[16];
} Fill;

/* A level is filled with 0x33 texel by texel, then a box inside it with the value under test. */
static void texture_fill(Fill f, MTLTextureType type, NSUInteger number) {
    const BOOL volume = type == MTLTextureType3D, array = type == MTLTextureType2DArray;
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.textureType = type;
    td.pixelFormat = f.format;
    td.width = 64;
    td.height = 48;
    td.depth = volume ? 8 : 1;
    td.arrayLength = array ? 3 : 1;
    td.mipmapLevelCount = 3;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> tex = [device newTextureWithDescriptor:td];
    CHECK(tex, @"fill texture %lu", (unsigned long)number);
    const NSUInteger level = 1, slice = array ? 2 : 0, w = 32, h = 24, d = volume ? 4 : 1;
    const NSUInteger row = w / f.block * f.bpe, image = row * (h / f.block);
    const MTLRegion all = MTLRegionMake3D(0, 0, 0, w, h, d);
    const MTLRegion box = MTLRegionMake3D(4, 8, volume ? 1 : 0, 20, 12, volume ? 2 : 1);
    uint8_t base[16];
    memset(base, 0x33, sizeof(base));
    id<MTLBuffer> out = shared_buffer(image * d);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id blit = [cb blitCommandEncoder];
    [blit fillTexture:tex level:level slice:slice region:all bytes:base length:f.bpe];
    if (!f.color) [blit fillTexture:tex level:level slice:slice region:box bytes:f.texel length:f.bpe];
    else if (f.colorFormat) [blit fillTexture:tex level:level slice:slice region:box color:f.value
                                  pixelFormat:f.colorFormat];
    else [blit fillTexture:tex level:level slice:slice region:box color:f.value];
    [blit copyFromTexture:tex sourceSlice:slice sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:all.size toBuffer:out destinationOffset:0 destinationBytesPerRow:row
   destinationBytesPerImage:image];
    [blit endEncoding];
    CHECK(run(cb), @"texture fill %lu", (unsigned long)number);
    NSUInteger bad = 0;
    for (NSUInteger z = 0; z < d; ++z)
        for (NSUInteger y = 0; y < h / f.block; ++y)
            for (NSUInteger x = 0; x < w / f.block; ++x) {
                const NSUInteger px = x * f.block, py = y * f.block;
                const BOOL in = px >= box.origin.x && px < box.origin.x + box.size.width && py >= box.origin.y &&
                                py < box.origin.y + box.size.height && z >= box.origin.z &&
                                z < box.origin.z + box.size.depth;
                bad += memcmp((uint8_t *)out.contents + z * image + y * row + x * f.bpe, in ? f.texel : base,
                              f.bpe) != 0;
            }
    CHECK(!bad, @"texture fill %lu type %lu: %lu texels", (unsigned long)number, (unsigned long)type,
          (unsigned long)bad);
}

static void texture_fills(void) {
    const double mid = 0.2158605; /* sRGB 128 */
    const Fill cases[] = {
        {MTLPixelFormatRGBA8Unorm, 0, 4, 1, YES, {1, 128 / 255.0, 0, 1}, {255, 128, 0, 255}},
        {MTLPixelFormatBGRA8Unorm, 0, 4, 1, YES, {1, 128 / 255.0, 0, 1}, {0, 128, 255, 255}},
        {MTLPixelFormatRGBA8Unorm_sRGB, 0, 4, 1, YES, {mid, 0, 1, 1}, {128, 0, 255, 255}},
        {MTLPixelFormatR16Float, 0, 2, 1, YES, {1.5, 0, 0, 0}, {0x00, 0x3e}},
        {MTLPixelFormatRGBA32Uint, 0, 16, 1, YES, {1, 2, 3, 4000000000.0},
         {1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0, 0x00, 0x28, 0x6b, 0xee}},
        {MTLPixelFormatRG16Sint, 0, 4, 1, YES, {-2, 300, 0, 0}, {0xfe, 0xff, 0x2c, 0x01}},
        {MTLPixelFormatRG11B10Float, 0, 4, 1, YES, {1, 0.5, 2, 0}, {0xc0, 0x03, 0x1c, 0x80}},
        {MTLPixelFormatBGR10A2Unorm, 0, 4, 1, YES, {1, 0, 0, 1}, {0x00, 0x00, 0xf0, 0xff}},
        {MTLPixelFormatRGBA8Unorm, MTLPixelFormatR32Uint, 4, 1, YES, {0x04030201, 0, 0, 0}, {1, 2, 3, 4}},
        {MTLPixelFormatR8Unorm, 0, 1, 1, NO, {0}, {0x5c}},
        {MTLPixelFormatRGBA32Float, 0, 16, 1, NO, {0}, {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}},
        {MTLPixelFormatBC1_RGBA, 0, 8, 4, NO, {0}, {9, 8, 7, 6, 5, 4, 3, 2}},
        {MTLPixelFormatDepth32Float, 0, 4, 1, NO, {0}, {0, 0, 0x40, 0x3f}},
    };
    const MTLTextureType types[] = {MTLTextureType2D, MTLTextureType2DArray, MTLTextureType3D};
    for (NSUInteger i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
        for (unsigned t = 0; t < 3; ++t) {
            /* No 3D texture of a depth or BC format. */
            if (t == 2 && (cases[i].block > 1 || cases[i].format == MTLPixelFormatDepth32Float)) continue;
            texture_fill(cases[i], types[t], i);
        }

    /* Invalid fills end in a command buffer error, not in GPU work. */
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:16 height:16 mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> tex = [device newTextureWithDescriptor:td];
    const uint32_t texel = 0;
    for (int bad = 0; bad < 5; ++bad) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id blit = [cb blitCommandEncoder];
        if (bad == 0) [blit fillTexture:tex level:0 slice:0 region:MTLRegionMake2D(8, 0, 9, 1) bytes:&texel length:4];
        if (bad == 1) [blit fillTexture:tex level:1 slice:0 region:MTLRegionMake2D(0, 0, 1, 1) bytes:&texel length:4];
        if (bad == 2) [blit fillTexture:tex level:0 slice:1 region:MTLRegionMake2D(0, 0, 1, 1) bytes:&texel length:4];
        if (bad == 3) [blit fillTexture:tex level:0 slice:0 region:MTLRegionMake2D(0, 0, 1, 1) bytes:&texel length:3];
        if (bad == 4) [blit fillBuffer:shared_buffer(64) range:NSMakeRange(2, 8) pattern4:1];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusError, @"invalid fill %d accepted", bad);
    }
}

static void pattern_fills(void) {
    const NSUInteger length = (3u << 20) + 128;
    for (int storage = 0; storage < 2; ++storage) {
        id<MTLBuffer> buf = [device newBufferWithLength:length
            options:storage ? MTLResourceStorageModePrivate : MTLResourceStorageModeShared];
        id<MTLBuffer> out = shared_buffer(length);
        uint32_t *want = malloc(length);
        for (NSUInteger i = 0; i < length / 4; ++i) want[i] = 0x11111111u;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id blit = [cb blitCommandEncoder];
        [blit fillBuffer:buf range:NSMakeRange(0, length) pattern4:0x11111111u];
        [blit fillBuffer:buf range:NSMakeRange(8, (2u << 20) + 12) pattern4:0xdeadbeefu];
        for (NSUInteger i = 0; i < ((2u << 20) + 12) / 4; ++i) want[2 + i] = 0xdeadbeefu;
        [blit fillBuffer:buf range:NSMakeRange(length - 4, 4) pattern4:0x01020304u];
        want[length / 4 - 1] = 0x01020304u;
        [blit copyFromBuffer:buf sourceOffset:0 toBuffer:out destinationOffset:0 size:length];
        [blit endEncoding];
        CHECK(run(cb), @"pattern fills");
        CHECK(!memcmp(want, out.contents, length), @"fillBuffer pattern4 storage %d", storage);
        free(want);
    }
}

static void tensor_copies(void) {
    if (@available(macOS 26.0, *)) {
        const NSInteger shape[2] = {8, 6}, strides[2] = {1, 8};
        MTLTensorDescriptor *desc = [MTLTensorDescriptor new];
        desc.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:shape];
        desc.strides = [[MTLTensorExtents alloc] initWithRank:2 values:strides];
        desc.usage = MTLTensorUsageCompute;
        desc.dataType = MTLTensorDataTypeInt32;
        const NSInteger from[2] = {1, 2}, to[2] = {3, 1}, count[2] = {4, 3};
        MTLTensorExtents *a = [[MTLTensorExtents alloc] initWithRank:2 values:from];
        MTLTensorExtents *b = [[MTLTensorExtents alloc] initWithRank:2 values:to];
        MTLTensorExtents *n = [[MTLTensorExtents alloc] initWithRank:2 values:count];
        for (int variant = 0; variant < 2; ++variant) {
            id<MTLBuffer> src = shared_buffer(48 * 4), dst = shared_buffer(48 * 4);
            int32_t want[48];
            for (int i = 0; i < 48; ++i) {
                ((int32_t *)src.contents)[i] = 100 + i;
                ((int32_t *)dst.contents)[i] = want[i] = -i;
            }
            for (int y = 0; y < 3; ++y)
                for (int x = 0; x < 4; ++x) want[(1 + y) * 8 + 3 + x] = 100 + (2 + y) * 8 + 1 + x;
            id<MTLTensor> ta = [src newTensorWithDescriptor:desc offset:0 error:nil];
            id<MTLTensor> tb = [dst newTensorWithDescriptor:desc offset:0 error:nil];
            CHECK(ta && tb, @"tensors");
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            if (variant) {
                [(id)blit copyFromTensor:ta sourceSlice:(TensorSlice){a, n} toTensor:tb
                        destinationSlice:(TensorSlice){b, n}];
            } else {
                [blit copyFromTensor:ta sourceOrigin:a sourceDimensions:n toTensor:tb destinationOrigin:b
               destinationDimensions:n];
            }
            [blit endEncoding];
            CHECK(run(cb), @"tensor copy");
            CHECK(!memcmp(want, dst.contents, sizeof(want)), @"tensor copy variant %d", variant);
        }
    }
}

/* The Metal 4 compute encoder forwards the same selectors to a blit encoder. */
static void mtl4_forwarding(void) {
    if (@available(macOS 26.0, *)) {
        id<MTL4CommandQueue> q = [device newMTL4CommandQueue];
        id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
        id<MTL4CommandBuffer> cb = [device newCommandBuffer];
        id<MTLSharedEvent> done = [device newSharedEvent];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:8 height:8 mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [device newTextureWithDescriptor:td];
        id<MTLBuffer> buf = shared_buffer(64), src = shared_buffer(64), dst = shared_buffer(64);
        const NSInteger shape[1] = {16}, strides[1] = {1}, zero[1] = {0};
        MTLTensorDescriptor *desc = [MTLTensorDescriptor new];
        desc.dimensions = [[MTLTensorExtents alloc] initWithRank:1 values:shape];
        desc.strides = [[MTLTensorExtents alloc] initWithRank:1 values:strides];
        desc.usage = MTLTensorUsageCompute;
        desc.dataType = MTLTensorDataTypeInt32;
        for (int i = 0; i < 16; ++i) ((int32_t *)src.contents)[i] = i * 3 + 1;
        id<MTLTensor> ta = [src newTensorWithDescriptor:desc offset:0 error:nil];
        id<MTLTensor> tb = [dst newTensorWithDescriptor:desc offset:0 error:nil];
        MTLTensorExtents *origin = [[MTLTensorExtents alloc] initWithRank:1 values:zero];
        MTLTensorExtents *all = [[MTLTensorExtents alloc] initWithRank:1 values:shape];
        [cb beginCommandBufferWithAllocator:allocator];
        id<MTL4ComputeCommandEncoder> encoder = [cb computeCommandEncoder];
        [(id)encoder fillBuffer:buf range:NSMakeRange(0, 64) pattern4:0xcafef00du];
        [(id)encoder fillTexture:tex level:0 slice:0 region:MTLRegionMake2D(0, 0, 8, 8)
                           color:MTLClearColorMake(0, 1, 0, 1)];
        [encoder copyFromTensor:ta sourceOrigin:origin sourceDimensions:all toTensor:tb destinationOrigin:origin
          destinationDimensions:all];
        [encoder endEncoding];
        [cb endCommandBuffer];
        [q commit:&cb count:1];
        [q signalEvent:done value:1];
        CHECK([done waitUntilSignaledValue:1 timeoutMS:5000], @"Metal 4 fills did not finish");
        uint32_t texels[64];
        [tex getBytes:texels bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
        NSUInteger bad = 0;
        for (int i = 0; i < 16; ++i) bad += ((uint32_t *)buf.contents)[i] != 0xcafef00du;
        for (int i = 0; i < 64; ++i) bad += texels[i] != 0xff00ff00u;
        CHECK(!bad && !memcmp(src.contents, dst.contents, 64), @"Metal 4 fills: %lu wrong", (unsigned long)bad);
    }
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2) return 2;
        NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
        NSError *error = nil;
        if (![bundle loadAndReturnError:&error]) {
            NSLog(@"bundle %@", error);
            return 1;
        }
        device = [[bundle classNamed:@"GarnetDevice"] createDefaultDeviceWithError:&error];
        queue = [device newCommandQueue];
        if (!device || !queue) return 1;
        depth_stencil();
        multisample(NO);
        multisample(YES);
        compressed();
        color_matrix();
        const MTLTextureType types[] = {MTLTextureType2D, MTLTextureType2DArray, MTLTextureTypeCube,
                                        MTLTextureTypeCubeArray, MTLTextureType3D};
        for (unsigned t = 0; t < 5; ++t) {
            mipmaps(types[t], MTLPixelFormatRGBA8Unorm);
            mipmaps(types[t], MTLPixelFormatRGBA8Unorm_sRGB);
        }
        fills();
        pattern_fills();
        texture_fills();
        tensor_copies();
        mtl4_forwarding();
        printf("%s copy matrix: %d failures\n", failures ? "FAIL" : "PASS", failures);
        return failures != 0;
    }
}
