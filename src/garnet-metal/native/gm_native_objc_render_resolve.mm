/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_render_resolve.mm - Depth, stencil and y-inverted colour
 * resolves, drawn as internal passes that read the multisample attachment.
 */
#import "gm_native_objc_render_encoder_internal.h"
#import "gm_native_objc_texture.h"

#import <objc/runtime.h>
#include <simd/simd.h>

using gm::native::mtl::make_native_objc_error;
using gm::native::render_detail::RecordedResolve;

namespace {

NSString *const kResolveSource = @R"(
#include <metal_stdlib>
using namespace metal;
struct V { float4 p [[position]]; };
/* x: height when the destination is y-inverted, else 0; y: resolve filter; z: depth filter */
static uint2 gm_coord(float4 p, constant uint3 &a) {
    uint2 c = uint2(p.xy);
    if (a.x) c.y = a.x - 1 - c.y;
    return c;
}
vertex V gm_resolve_vs(uint i [[vertex_id]]) {
    float2 p = float2((i << 1) & 2, i & 2);
    return { float4(p * 2 - 1, 0, 1) };
}
fragment float4 gm_resolve_color(V in [[stage_in]], texture2d_ms<float> t [[texture(0)]],
                                 constant uint3 &a [[buffer(0)]]) {
    uint2 c = gm_coord(in.p, a);
    float4 sum = 0;
    for (uint s = 0; s < t.get_num_samples(); ++s) sum += t.read(c, s);
    return sum / float(t.get_num_samples());
}
/* Integers have no average, so sample 0 stands for the pixel. */
fragment uint4 gm_resolve_uint(V in [[stage_in]], texture2d_ms<uint> t [[texture(0)]],
                               constant uint3 &a [[buffer(0)]]) { return t.read(gm_coord(in.p, a), 0); }
fragment int4 gm_resolve_int(V in [[stage_in]], texture2d_ms<int> t [[texture(0)]],
                             constant uint3 &a [[buffer(0)]]) { return t.read(gm_coord(in.p, a), 0); }
fragment float4 gm_copy_color(V in [[stage_in]], texture2d<float> t [[texture(0)]],
                              constant uint3 &a [[buffer(0)]]) { return t.read(gm_coord(in.p, a)); }
fragment uint4 gm_copy_uint(V in [[stage_in]], texture2d<uint> t [[texture(0)]],
                            constant uint3 &a [[buffer(0)]]) { return t.read(gm_coord(in.p, a)); }
fragment int4 gm_copy_int(V in [[stage_in]], texture2d<int> t [[texture(0)]],
                          constant uint3 &a [[buffer(0)]]) { return t.read(gm_coord(in.p, a)); }
static uint gm_depth_sample(depth2d_ms<float> t, uint2 c, uint filter) {
    uint best = 0;
    for (uint s = 1; filter && s < t.get_num_samples(); ++s) {
        float d = t.read(c, s), b = t.read(c, best);
        if (filter == 1 ? d < b : d > b) best = s;
    }
    return best;
}
struct D { float d [[depth(any)]]; };
fragment D gm_resolve_depth(V in [[stage_in]], depth2d_ms<float> t [[texture(0)]],
                            constant uint3 &a [[buffer(0)]]) {
    uint2 c = gm_coord(in.p, a);
    return { t.read(c, gm_depth_sample(t, c, a.y)) };
}
struct S { uint s [[stencil]]; };
fragment S gm_resolve_stencil(V in [[stage_in]], texture2d_ms<uint> t [[texture(0)]],
                              constant uint3 &a [[buffer(0)]]) {
    return { t.read(gm_coord(in.p, a), 0).x };
}
fragment S gm_resolve_stencil_by_depth(V in [[stage_in]], texture2d_ms<uint> t [[texture(0)]],
                                       depth2d_ms<float> z [[texture(1)]],
                                       constant uint3 &a [[buffer(0)]]) {
    uint2 c = gm_coord(in.p, a);
    return { t.read(c, gm_depth_sample(z, c, a.z)).x };
}
)";

enum class ResolveKind { Color, Depth, Stencil, StencilByDepth, Uint, Int, Copy, CopyUint, CopyInt };

bool is_color(ResolveKind kind) { return kind == ResolveKind::Color || kind >= ResolveKind::Uint; }

ResolveKind color_resolve_kind(GarnetNativeTexture *source) {
    const bool copy = source.sampleCount <= 1;
    const auto *t = gm::native::mtl::lookup_mtl_format_traits(static_cast<uint32_t>(source.pixelFormat));
    if (!t || !t->is_integer) return copy ? ResolveKind::Copy : ResolveKind::Color;
    switch (source.pixelFormat) {
    case MTLPixelFormatR8Sint: case MTLPixelFormatR16Sint: case MTLPixelFormatRG8Sint:
    case MTLPixelFormatR32Sint: case MTLPixelFormatRG16Sint: case MTLPixelFormatRGBA8Sint:
    case MTLPixelFormatRG32Sint: case MTLPixelFormatRGBA16Sint: case MTLPixelFormatRGBA32Sint:
        return copy ? ResolveKind::CopyInt : ResolveKind::Int;
    default: return copy ? ResolveKind::CopyUint : ResolveKind::Uint;
    }
}

id resolve_pipeline(GarnetDevice *device, ResolveKind kind, MTLPixelFormat format, NSError **error) {
    static char key;
    id<MTLDevice> dev = (id<MTLDevice>)device;
    @synchronized (device) {
        NSMutableDictionary *cache = objc_getAssociatedObject(device, &key);
        if (!cache) {
            cache = [NSMutableDictionary dictionary];
            objc_setAssociatedObject(device, &key, cache, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        NSNumber *slot = @((static_cast<uint64_t>(format) << 4) | static_cast<uint64_t>(kind));
        id pipeline = cache[slot];
        if (pipeline) return pipeline;
        id<MTLLibrary> library = cache[@"library"];
        if (!library) {
            library = [dev newLibraryWithSource:kResolveSource options:nil error:error];
            if (!library) return nil;
            cache[@"library"] = library;
        }
        NSString *const names[] = {@"gm_resolve_color", @"gm_resolve_depth", @"gm_resolve_stencil",
                                   @"gm_resolve_stencil_by_depth", @"gm_resolve_uint", @"gm_resolve_int",
                                   @"gm_copy_color", @"gm_copy_uint", @"gm_copy_int"};
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [library newFunctionWithName:@"gm_resolve_vs"];
        d.fragmentFunction = [library newFunctionWithName:names[static_cast<int>(kind)]];
        if (is_color(kind)) {
            d.colorAttachments[0].pixelFormat = format;
        } else {
            if (kind == ResolveKind::Depth) d.depthAttachmentPixelFormat = format;
            else d.stencilAttachmentPixelFormat = format;
        }
        pipeline = [dev newRenderPipelineStateWithDescriptor:d error:error];
        if (pipeline) cache[slot] = pipeline;
        return pipeline;
    }
}

GarnetNativeTexture *slice_view(GarnetNativeTexture *texture, MTLPixelFormat format,
                                NSUInteger level, NSUInteger slice, bool multisample) {
    if (!multisample && level == 0 && slice == 0 && texture.arrayLength <= 1 &&
        texture.textureType == MTLTextureType2D && format == texture.pixelFormat)
        return texture;
    return (GarnetNativeTexture *)[(id<MTLTexture>)texture
        newTextureViewWithPixelFormat:format
                          textureType:multisample ? MTLTextureType2DMultisample : MTLTextureType2D
                               levels:NSMakeRange(level, 1)
                               slices:NSMakeRange(slice, 1)];
}

bool resolves(MTLStoreAction action) {
    return action == MTLStoreActionMultisampleResolve ||
           action == MTLStoreActionStoreAndMultisampleResolve;
}

/* A pass that covers part of its attachments resolves that part. */
bool gmFits(NSUInteger size, uint32_t area, BOOL limited) {
    return limited ? size >= area : size == area;
}

} // namespace

@implementation GarnetNativeRenderCommandEncoder (Resolve)

- (BOOL)gmValidResolveTarget:(GarnetNativeTexture *)target level:(NSUInteger)level
                       slice:(NSUInteger)slice source:(GarnetNativeTexture *)source {
    const auto *t = gm::native::mtl::lookup_mtl_format_traits(static_cast<uint32_t>(source.pixelFormat));
    const bool color = t && !t->is_depth && !t->is_stencil;
    if ([target isKindOfClass:GarnetNativeTexture.class] && target.device == self.device &&
        target.sampleCount == 1 && (source.sampleCount > 1 || color) && level < target.mipmapLevelCount &&
        slice < std::max<NSUInteger>(1, target.arrayLength) * (target.textureType == MTLTextureTypeCube ||
                                                             target.textureType == MTLTextureTypeCubeArray ? 6 : 1) &&
        gmFits(std::max<NSUInteger>(1, target.width >> level), _targetW, _areaLimited) &&
        gmFits(std::max<NSUInteger>(1, target.height >> level), _targetH, _areaLimited) &&
        (target.pixelFormat == source.pixelFormat || color) && ![target gmIsReadOnly])
        return YES;
    [_cmdBuf gmRecordEncodeError:make_native_objc_error(5, @"invalid resolve texture for this pass")];
    return NO;
}

- (BOOL)gmEncodeResolve:(ResolveKind)kind source:(GarnetNativeTexture *)source
            sourceLevel:(NSUInteger)sourceLevel sourceSlice:(NSUInteger)sourceSlice depthSource:(nullable GarnetNativeTexture *)depth
             depthSlice:(NSUInteger)depthSlice into:(const RecordedResolve &)to slice:(NSUInteger)slice params:(simd_uint3)params {
    const bool stencil = kind == ResolveKind::Stencil || kind == ResolveKind::StencilByDepth;
    const MTLPixelFormat readFormat =
        stencil && source.pixelFormat == MTLPixelFormatDepth32Float_Stencil8
            ? MTLPixelFormatX32_Stencil8 : source.pixelFormat;
    GarnetNativeTexture *src = slice_view(source, readFormat, sourceLevel, sourceSlice, source.sampleCount > 1);
    /* Depth/stencil attachments can target arbitrary mip levels; using level 0
     * here silently resolves the wrong subresource for non-zero render-pass
     * levels. The caller passes the attachment's actual level below. */
    GarnetNativeTexture *zsrc = depth ? slice_view(depth, depth.pixelFormat, sourceLevel, depthSlice, true) : nil;
    NSError *error = nil;
    id pipeline = resolve_pipeline(self.device, kind, to.texture.pixelFormat, &error);
    if (!src || (depth && !zsrc) || !pipeline) {
        [_cmdBuf gmRecordEncodeError:error ?: make_native_objc_error(5, @"resolve view or pipeline unavailable")];
        return NO;
    }
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    MTLRenderPassAttachmentDescriptor *out =
        is_color(kind) ? pass.colorAttachments[0]
        : stencil ? (MTLRenderPassAttachmentDescriptor *)pass.stencilAttachment : pass.depthAttachment;
    out.texture = (id<MTLTexture>)to.texture;
    out.level = to.level;
    out.slice = slice;
    out.loadAction = MTLLoadActionLoad;
    out.storeAction = MTLStoreActionStore;
    GarnetNativeRenderCommandEncoder *encoder = [_cmdBuf renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return NO;
    [encoder setRenderPipelineState:pipeline];
    if (!is_color(kind)) {
        MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
        d.depthWriteEnabled = kind == ResolveKind::Depth;
        if (stencil) {
            d.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
            d.backFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        }
        [encoder setDepthStencilState:[(id<MTLDevice>)self.device newDepthStencilStateWithDescriptor:d]];
    }
    [encoder setFragmentTexture:src atIndex:0];
    if (zsrc) [encoder setFragmentTexture:zsrc atIndex:1];
    [encoder setFragmentBytes:&params length:sizeof(params) atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    [_cmdBuf gmRetainInFlight:src];
    if (zsrc) [_cmdBuf gmRetainInFlight:zsrc];
    return YES;
}

- (BOOL)gmDrawsColorResolve:(uint32_t)index {
    const auto &c = _colors[index];
    const auto *t = gm::native::mtl::lookup_mtl_format_traits(static_cast<uint32_t>(c.texture.pixelFormat));
    return _colorResolveYInvert[index] || c.texture.sampleCount <= 1 ||
           c.resolveTexture.pixelFormat != c.texture.pixelFormat || (t && t->is_integer);
}

- (void)gmEncodeSeparateResolves:(uint32_t)layers {
    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
        const auto &c = _colors[i];
        if (!c.needsResolve || !c.resolveTexture || ![self gmDrawsColorResolve:i]) continue;
        RecordedResolve to;
        to.texture = c.resolveTexture;
        to.level = c.resolveLevel;
        for (uint32_t layer = 0u; layer < layers; ++layer)
            if (![self gmEncodeResolve:color_resolve_kind(c.texture) source:c.texture
                           sourceLevel:c.level sourceSlice:c.slice + layer
                           depthSource:nil depthSlice:0 into:to slice:c.resolveSlice + layer
                                params:simd_make_uint3(_colorResolveYInvert[i] ? _targetH : 0, 0, 0)])
                return;
    }
    if (_depthResolve.texture && resolves(_depthStore)) {
        for (uint32_t layer = 0u; layer < layers; ++layer)
            if (![self gmEncodeResolve:ResolveKind::Depth source:_depthTex sourceLevel:_depthLevel sourceSlice:_depthSlice + layer
                           depthSource:nil depthSlice:0 into:_depthResolve slice:_depthResolve.slice + layer
                                params:simd_make_uint3(_depthResolve.yInvert ? _targetH : 0,
                                                       static_cast<uint32_t>(_depthResolve.filter), 0)])
                return;
    }
    if (_stencilResolve.texture && resolves(_stencilStore)) {
        const bool byDepth = _stencilResolve.filter == MTLMultisampleStencilResolveFilterDepthResolvedSample &&
                             _depthTex && _depthResolve.filter != MTLMultisampleDepthResolveFilterSample0;
        for (uint32_t layer = 0u; layer < layers; ++layer)
            if (![self gmEncodeResolve:byDepth ? ResolveKind::StencilByDepth : ResolveKind::Stencil
                                source:_stencilTex sourceLevel:_stencilLevel sourceSlice:_stencilSlice + layer
                           depthSource:byDepth ? _depthTex : nil
                            depthSlice:_depthSlice + layer into:_stencilResolve slice:_stencilResolve.slice + layer
                                params:simd_make_uint3(_stencilResolve.yInvert ? _targetH : 0, 0,
                                                       static_cast<uint32_t>(_depthResolve.filter))])
                return;
    }
}

@end
