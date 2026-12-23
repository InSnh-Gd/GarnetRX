// SPDX-License-Identifier: MIT
#import "gm_native_objc_stencil.h"
#import "gm_native_objc_render.h"
#import "gm_native_objc_shell.h"

namespace gm::native::mtl {

bool has_stencil_aspect(id texture) {
    return [texture isKindOfClass:[GarnetNativeTexture class]] &&
           [static_cast<GarnetNativeTexture *>(texture) gmValidatedDesc].is_stencil;
}

namespace {

bool supported(GarnetNativeTexture *tex, GarnetDevice *device) {
    if (![tex isKindOfClass:[GarnetNativeTexture class]] || !device || tex.device != device ||
        tex.isAliasable || tex.parentTexture || ![tex gmBaseGpuVA]) return false;
    const auto &sl = [tex gmSurfaceLayout];
    const uint64_t bytes = [tex gmAllocationSize];
    return sl.valid && sl.has_stencil && sl.stencil_size && sl.stencil_offset < bytes &&
           sl.stencil_size <= bytes - sl.stencil_offset &&
           (tex.pixelFormat == MTLPixelFormatStencil8 ? !sl.stencil_offset : sl.stencil_offset >= sl.surf_size) &&
           !sl.is_linear && sl.desc.texture_type == TextureType::Tex2D &&
           sl.desc.sample_count == 1 && sl.desc.mipmap_levels == 1 &&
           (tex.pixelFormat == MTLPixelFormatStencil8 || tex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 ||
            tex.pixelFormat == MTLPixelFormatDepth24Unorm_Stencil8);
}

// Both combined formats have separate D32F and S8 planes on GFX12. A stencil export
// replaces only S8. A depth export leaves stencil tests and writes disabled.
NSError *draw_plane(GarnetNativeCommandBuffer *cmd, bool stencil, MTLSize size,
                    GarnetNativeTexture *src, MTLOrigin from, GarnetNativeTexture *dst, MTLOrigin to,
                    GarnetNativeBuffer *buf, NSUInteger offset, NSUInteger pitch) {
    GarnetDevice *device = cmd.device;
    const MTLPixelFormat format = (src ?: dst).pixelFormat;
    const bool d24 = !stencil && format == MTLPixelFormatDepth24Unorm_Stencil8;
    const NSUInteger step = stencil ? 1 : 4;
    if (!size.width || !size.height || size.width > UINT16_MAX || size.height > UINT16_MAX ||
        size.depth != 1 || offset % step || pitch % step || pitch > UINT32_MAX / size.height)
        return make_native_objc_error(5, @"unsupported stencil copy layout");

    NSError *err = nil;
    if (src && stencil && format != MTLPixelFormatStencil8) {
        src = [src newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8];
        if (!src) return make_native_objc_error(4, @"stencil view creation failed");
    }
    uint32_t descriptor[8];
    if (src && ![src gmBuildSqImgRsrc:descriptor error:&err])
        return err ?: make_native_objc_error(4, @"missing source plane descriptor");

    NSString *word = stencil ? @"uchar" : d24 ? @"uint" : @"float";
    // n/(2^24-1) is between half and one float ULP above n*2^-24 for nonzero
    // 24-bit n. Step once to avoid a fast reciprocal changing the low bit.
    NSString *decode = d24
        ? @"float unorm24(uint x) { uint n=x&0xffffffu; "
           "return as_type<float>(as_type<uint>(float(n)*0x1p-24f)+uint(n!=0)); }\n"
        : @"";
    NSString *source = [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\n"
        "vertex float4 plane_vs(uint i [[vertex_id]]) {"
        " return float4(float((i << 1) & 2)*2-1, float(i & 2)*2-1, 0, 1); }\n"
        "struct Out { %@ value [[%@]]; };\n"
        "using Tex = %@;\n%@"
        "fragment Out upload(float4 p [[position]], constant uint4 &a [[buffer(0)]],"
        " device const %@ *b [[buffer(1)]]) {"
        " uint2 q=uint2(p.xy)-a.xy;"
        " if(any(q>=uint2(a.w&65535u,a.w>>16))) return Out{0};"
        " auto v=b[q.y*a.z+q.x]; return Out{%@}; }\n"
        "fragment Out transfer(float4 p [[position]], constant uint4 &a [[buffer(0)]],"
        " Tex t [[texture(0)]]) { return Out{t.read(uint2(p.xy)+a.xy)%@}; }\n"
        "fragment float download(float4 p [[position]], constant uint4 &a [[buffer(0)]],"
        " device %@ *b [[buffer(1)]], Tex t [[texture(0)]]) {"
        " uint2 q=uint2(p.xy); auto v=t.read(q+a.xy)%@; b[q.y*a.z+q.x]=%@; return float(v); }",
        stencil ? @"uint" : @"float", stencil ? @"stencil" : @"depth(any)",
        stencil ? @"texture2d<uint,access::read>" : @"depth2d<float,access::read>", decode,
        word, d24 ? @"unorm24(v)" : @"v",
        stencil ? @".x" : @"", word, stencil ? @".x" : @"", d24 ? @"uint(round(saturate(v)*16777215.0f))" : @"v"];
    id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&err];
    if (!lib) return err ?: make_native_objc_error(4, @"plane blit library failed");
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"plane_vs"];
    pd.fragmentFunction = [lib newFunctionWithName:!src ? @"upload" : !dst ? @"download" : @"transfer"];
    if (!pd.vertexFunction || !pd.fragmentFunction)
        return make_native_objc_error(4, @"missing plane blit functions");

    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    id state = nil;
    if (dst) {
        MTLDepthStencilDescriptor *ds = [MTLDepthStencilDescriptor new];
        MTLRenderPassAttachmentDescriptor *attachment = nil;
        if (stencil) {
            pd.stencilAttachmentPixelFormat = format;
            attachment = pass.stencilAttachment;
            MTLStencilDescriptor *face = [MTLStencilDescriptor new];
            face.stencilCompareFunction = MTLCompareFunctionAlways;
            face.depthStencilPassOperation = MTLStencilOperationReplace;
            ds.frontFaceStencil = ds.backFaceStencil = face;
        } else {
            pd.depthAttachmentPixelFormat = format;
            attachment = pass.depthAttachment;
            ds.depthCompareFunction = MTLCompareFunctionAlways;
            ds.depthWriteEnabled = YES;
        }
        attachment.texture = (id<MTLTexture>)dst;
        attachment.loadAction = MTLLoadActionLoad;
        attachment.storeAction = MTLStoreActionStore;
        state = [device newDepthStencilStateWithDescriptor:ds];
        if (!state) return make_native_objc_error(4, @"plane blit state failed");
    } else {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float
            width:size.width height:size.height mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModePrivate;
        pd.colorAttachments[0].pixelFormat = td.pixelFormat;
        pass.colorAttachments[0].texture = [device newTextureWithDescriptor:td];
        pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        pass.colorAttachments[0].storeAction = MTLStoreActionDontCare;
        if (!pass.colorAttachments[0].texture) return make_native_objc_error(4, @"plane read target failed");
    }
    id pipeline = [device newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!pipeline) return err ?: make_native_objc_error(4, @"plane blit pipeline failed");
    GarnetNativeRenderCommandEncoder *enc = [[GarnetNativeRenderCommandEncoder alloc]
        initWithCommandBuffer:cmd device:device descriptor:pass error:&err];
    if (!enc) return err ?: make_native_objc_error(4, @"plane blit encoder failed");
    [enc setRenderPipelineState:pipeline];
    if (state) [enc setDepthStencilState:state];
    [enc setScissorRect:MTLScissorRect{to.x, to.y, size.width, size.height}];
    const uint32_t params[] = {uint32_t(src ? from.x - to.x : to.x), uint32_t(src ? from.y - to.y : to.y),
                               uint32_t(pitch / step), uint32_t(size.width | (size.height << 16))};
    [enc setFragmentBytes:params length:sizeof(params) atIndex:0];
    if (buf) [enc setFragmentBuffer:buf offset:offset atIndex:1];
    if (src) [enc setFragmentTexture:src atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    return nil;
}

} // namespace

void record_stencil_buffer_copy(GarnetNativeCommandBuffer *cmd, bool upload,
                                id buffer, NSUInteger offset, NSUInteger rowBytes, NSUInteger imageBytes,
                                id texture, NSUInteger slice, NSUInteger level, MTLOrigin origin,
                                MTLSize size, MTLBlitOption options) {
    GarnetNativeBuffer *buf = buffer;
    GarnetNativeTexture *tex = texture;
    if (!supported(tex, cmd.device) || ![buf isKindOfClass:[GarnetNativeBuffer class]] ||
        buf.device != cmd.device || buf.isAliasable) {
        [cmd gmRecordEncodeError:make_native_objc_error(5, @"invalid stencil blit resources")];
        return;
    }
    const bool combined = tex.pixelFormat != MTLPixelFormatStencil8;
    if (combined ? (options != MTLBlitOptionDepthFromDepthStencil &&
                    options != MTLBlitOptionStencilFromDepthStencil) : options != MTLBlitOptionNone) {
        [cmd gmRecordEncodeError:make_native_objc_error(5, @"invalid plane selection for stencil blit")];
        return;
    }
    const bool stencil = options != MTLBlitOptionDepthFromDepthStencil;
    auto plane = [tex gmValidatedDesc];
    plane.bpe = stencil ? 1 : 4;
    BufTexCopyValidation v;
    std::string err;
    if (validate_buf_tex_copy(upload, buf.length, offset, rowBytes, imageBytes, plane, slice, level,
                              origin.x, origin.y, origin.z, size.width, size.height, size.depth, v, err) != MtlStatus::Ok) {
        [cmd gmRecordEncodeError:make_native_objc_error(5, [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    if (v.is_noop) return;
    if (upload ? [tex gmIsReadOnly] : [buf gmIsReadOnly]) {
        [cmd gmRecordEncodeError:make_native_objc_error(5, @"stencil blit destination is read-only")];
        return;
    }
    NSError *failure = upload
        ? draw_plane(cmd, stencil, size, nil, {}, tex, origin, buf, offset, v.buf_row_stride)
        : draw_plane(cmd, stencil, size, tex, origin, nil, {}, buf, offset, v.buf_row_stride);
    if (failure) [cmd gmRecordEncodeError:failure];
}

void record_stencil_texture_copy(GarnetNativeCommandBuffer *cmd,
                                 id source, NSUInteger srcSlice, NSUInteger srcLevel, MTLOrigin from,
                                 id destination, NSUInteger dstSlice, NSUInteger dstLevel, MTLOrigin to,
                                 MTLSize size) {
    GarnetNativeTexture *src = source, *dst = destination;
    if (!supported(src, cmd.device) || !supported(dst, cmd.device) ||
        src.pixelFormat != dst.pixelFormat || [src gmBaseGpuVA] == [dst gmBaseGpuVA]) {
        [cmd gmRecordEncodeError:make_native_objc_error(5, @"invalid stencil texture copy")];
        return;
    }
    std::string err;
    bool noop = false;
    if (validate_tex_tex_copy([src gmValidatedDesc], srcSlice, srcLevel, from.x, from.y, from.z,
                              [dst gmValidatedDesc], dstSlice, dstLevel, to.x, to.y, to.z,
                              size.width, size.height, size.depth, noop, err) != MtlStatus::Ok) {
        [cmd gmRecordEncodeError:make_native_objc_error(5, [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    if (noop) return;
    NSError *failure = draw_plane(cmd, true, size, src, from, dst, to, nil, 0, 0);
    if (!failure && src.pixelFormat != MTLPixelFormatStencil8)
        failure = draw_plane(cmd, false, size, src, from, dst, to, nil, 0, 0);
    if (failure) [cmd gmRecordEncodeError:failure];
}

} // namespace gm::native::mtl
