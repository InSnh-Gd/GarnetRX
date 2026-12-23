/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_render_encoder.mm - Pure-native Objective-C++
 * MTLRenderCommandEncoder over direct GFX12 PM4 (NativeGfxRunner).
 */
#import "gm_native_objc_render_internal.h"
#import <objc/message.h>
#import "gm_native_objc_counters.h"
#import "gm_native_objc_mesh.h"
#import "gm_native_objc_rt.h"
#import "gm_native_objc_sparse.h"
#import "gm_native_objc_sync.h"
#import "gm_native_objc_tile.h"
#import "gm_native_objc_vft.h"

#include "gm_mesa_gfx_bridge.h"
#include "gm_native_mtl_heap_sync_state.h"
#include "gm_native_rt_accel_pure.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <vector>

namespace {

using gm::native::render_detail::get_clear_meta_pipeline;
using gm::native::render_detail::get_resolve_meta_pipeline;
using gm::native::render_detail::kStageTableAllocBytes;
using gm::native::render_detail::meta_to_gfx_pso;
using gm::native::render_detail::populate_stage_table;
using gm::native::render_detail::status_code;

struct StageBindSlot {
    GarnetNativeBuffer *buffer = nil;
    uint64_t baseVA = 0ull;
    uint64_t effectiveVA = 0ull;
    uint64_t length = 0ull;
    bool isTransient = false;
};

struct RecordedColorTarget {
    GarnetNativeTexture *texture = nil;
    NSUInteger level = 0;
    NSUInteger slice = 0;
    GarnetNativeTexture *resolveTexture = nil;
    NSUInteger resolveLevel = 0;
    NSUInteger resolveSlice = 0;
    bool needsResolve = false;
    MTLLoadAction loadAction = MTLLoadActionDontCare;
    MTLStoreAction storeAction = MTLStoreActionDontCare;
    MTLClearColor clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    bool enabled = false;
};

struct RecordedDraw {
    GarnetNativeRenderPipelineState *pipeline = nil;
    GarnetNativeMeshRenderPipelineState *meshPipeline = nil;
    gm::native::NativeGfxDrawCall call;
    gm_native_gfx_viewport_t viewport = {};
    bool hasViewport = false;
    gm_native_gfx_scissor_t scissor = {};
    bool hasScissor = false;
    gm_native_gfx_raster_state_t raster = {};
    bool hasRaster = false;
    gm_native_gfx_depth_stencil_state_t depthStencil = {};
    bool hasDepthStencil = false;
    float blendConstants[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    bool hasBlendConstants = false;

    uint64_t vsBufVAs[gm::native::mtl::kMaxBufferBindings] = {};
    uint32_t vsBufLens[gm::native::mtl::kMaxBufferBindings] = {};
    uint64_t fsBufVAs[gm::native::mtl::kMaxBufferBindings] = {};
    uint32_t fsBufLens[gm::native::mtl::kMaxBufferBindings] = {};
    uint64_t objBufVAs[gm::native::mtl::kMaxBufferBindings] = {};
    uint32_t objBufLens[gm::native::mtl::kMaxBufferBindings] = {};
    std::vector<std::pair<uint32_t, GarnetNativeTexture *>> vsTextures;
    std::vector<std::pair<uint32_t, GarnetNativeTexture *>> fsTextures;
    std::vector<std::pair<uint32_t, GarnetNativeTexture *>> objTextures;
    std::vector<std::pair<uint32_t, GarnetNativeSamplerState *>> vsSamplers;
    std::vector<std::pair<uint32_t, GarnetNativeSamplerState *>> fsSamplers;
    std::vector<std::pair<uint32_t, GarnetNativeSamplerState *>> objSamplers;
    std::vector<GarnetNativeBuffer *> retainedBuffers;
};

static gm_native_gfx_depth_stencil_state_t default_depth_stencil_state() {
    gm_native_gfx_depth_stencil_state_t ds = {};
    ds.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
    ds.front_stencil = {GM_NATIVE_CMP_ALWAYS, GM_NATIVE_STENCIL_KEEP,
                        GM_NATIVE_STENCIL_KEEP, GM_NATIVE_STENCIL_KEEP, 0xFFu, 0xFFu, 0u};
    ds.back_stencil = ds.front_stencil;
    ds.early_z_enable = true;
    return ds;
}

} // namespace

/* -------------------------------------------------------------------------
 * GarnetNativeRenderCommandEncoder
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeRenderCommandEncoder {
    GarnetNativeCommandBuffer *_cmdBuf;
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    uint32_t _targetW;
    uint32_t _targetH;
    uint32_t _targetSamples;
    std::array<RecordedColorTarget, gm::native::mtl::kGfx12MaxColorTargets> _colors;
    GarnetNativeTexture *_depthTex;
    MTLLoadAction _depthLoad;
    MTLStoreAction _depthStore;
    double _clearDepth;
    GarnetNativeTexture *_stencilTex;
    MTLLoadAction _stencilLoad;
    MTLStoreAction _stencilStore;
    uint32_t _clearStencil;
    std::vector<std::pair<GarnetNativeFence *, uint64_t>> _pendingUpdateFences;

    GarnetNativeRenderPipelineState *_pipeline;
    GarnetNativeMeshRenderPipelineState *_meshPipeline;
    GarnetNativeTileEncoderState *_tileState;
    gm_native_gfx_viewport_t _viewport;
    gm_native_gfx_scissor_t _scissor;
    gm_native_gfx_raster_state_t _raster;
    gm_native_gfx_depth_stencil_state_t _depthStencil;
    float _blendConst[4];
    bool _hasBlendConst;

    StageBindSlot _vsBuffers[gm::native::mtl::kMaxBufferBindings];
    StageBindSlot _fsBuffers[gm::native::mtl::kMaxBufferBindings];
    StageBindSlot _objBuffers[gm::native::mtl::kMaxBufferBindings];
    uint32_t _objTgMemBytes[gm::native::mtl::kMaxBufferBindings];
    GarnetNativeTexture *_vsTextures[gm::native::mtl::kGfx12MaxTexBindings];
    GarnetNativeTexture *_fsTextures[gm::native::mtl::kGfx12MaxTexBindings];
    GarnetNativeTexture *_objTextures[gm::native::mtl::kGfx12MaxTexBindings];
    GarnetNativeSamplerState *_vsSamplers[gm::native::mtl::kGfx12MaxSamplerBindings];
    GarnetNativeSamplerState *_fsSamplers[gm::native::mtl::kGfx12MaxSamplerBindings];
    GarnetNativeSamplerState *_objSamplers[gm::native::mtl::kGfx12MaxSamplerBindings];

    std::vector<RecordedDraw> _draws;
    std::vector<gm::native::mtl::PassSampleRequest> _endSampleTimestamps;
    BOOL _ended;
}

- (nullable instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                                        device:(GarnetDevice *)device
                                    descriptor:(id)descriptor
                                         error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!cmdBuf || !descriptor || ![descriptor isKindOfClass:[MTLRenderPassDescriptor class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"renderCommandEncoderWithDescriptor requires MTLRenderPassDescriptor");
        }
        return nil;
    }

    MTLRenderPassDescriptor *rpd = static_cast<MTLRenderPassDescriptor *>(descriptor);
    gm::native::mtl::RenderPassTargetCheck check;
    check.color_count = gm::native::mtl::kGfx12MaxColorTargets;

    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
        MTLRenderPassColorAttachmentDescriptor *ca = rpd.colorAttachments[i];
        if (!ca || !ca.texture) continue;
        if (![ca.texture isKindOfClass:[GarnetNativeTexture class]]) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"colorAttachment texture must be a GarnetNativeTexture");
            }
            return nil;
        }
        GarnetNativeTexture *tex = static_cast<GarnetNativeTexture *>(ca.texture);
        _colors[i].texture = tex;
        _colors[i].level = ca.level;
        _colors[i].slice = ca.slice;
        _colors[i].loadAction = ca.loadAction;
        _colors[i].storeAction = ca.storeAction;
        _colors[i].clearColor = ca.clearColor;
        _colors[i].enabled = true;

        gm::native::mtl::MsaaResolveValidationInput rvi;
        rvi.color_enabled = true;
        rvi.store_action = static_cast<uint64_t>(ca.storeAction);
        rvi.src_w = static_cast<uint32_t>(std::max<NSUInteger>(1, tex.width >> ca.level));
        rvi.src_h = static_cast<uint32_t>(std::max<NSUInteger>(1, tex.height >> ca.level));
        rvi.src_samples = static_cast<uint32_t>(tex.sampleCount);
        rvi.src_format = static_cast<uint32_t>(tex.pixelFormat);
        if (ca.resolveTexture) {
            if (![ca.resolveTexture isKindOfClass:[GarnetNativeTexture class]]) {
                if (error) {
                    *error = gm::native::mtl::make_native_objc_error(
                        5, @"resolveTexture must be a GarnetNativeTexture");
                }
                return nil;
            }
            GarnetNativeTexture *rt = static_cast<GarnetNativeTexture *>(ca.resolveTexture);
            _colors[i].resolveTexture = rt;
            _colors[i].resolveLevel = ca.resolveLevel;
            _colors[i].resolveSlice = ca.resolveSlice;
            rvi.has_resolve = true;
            rvi.dst_w = static_cast<uint32_t>(std::max<NSUInteger>(1, rt.width >> ca.resolveLevel));
            rvi.dst_h = static_cast<uint32_t>(std::max<NSUInteger>(1, rt.height >> ca.resolveLevel));
            rvi.dst_samples = static_cast<uint32_t>(rt.sampleCount);
            rvi.dst_format = static_cast<uint32_t>(rt.pixelFormat);
            rvi.dst_mip_level = static_cast<uint32_t>(ca.resolveLevel);
            rvi.dst_mip_count = static_cast<uint32_t>(rt.mipmapLevelCount);
            rvi.dst_slice = static_cast<uint32_t>(ca.resolveSlice);
            rvi.dst_slices = static_cast<uint32_t>(rt.arrayLength * (rt.textureType == MTLTextureTypeCube || rt.textureType == MTLTextureTypeCubeArray ? 6 : 1));
        }
        bool needsResolve = false;
        std::string rerr;
        const auto rst = gm::native::mtl::validate_msaa_resolve_attachment(rvi, needsResolve, rerr);
        if (rst != gm::native::mtl::MtlStatus::Ok) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    status_code(rst), [NSString stringWithUTF8String:rerr.c_str()]);
            }
            return nil;
        }
        _colors[i].needsResolve = needsResolve;

        check.color_enabled[i] = true;
        check.color_w[i] = static_cast<uint32_t>(std::max<NSUInteger>(1, tex.width >> ca.level));
        check.color_h[i] = static_cast<uint32_t>(std::max<NSUInteger>(1, tex.height >> ca.level));
        check.color_samples[i] = static_cast<uint32_t>(tex.sampleCount);
        check.color_load_action[i] = static_cast<uint64_t>(ca.loadAction);
        check.color_store_action[i] = static_cast<uint64_t>(ca.storeAction);
    }

    if (rpd.depthAttachment && rpd.depthAttachment.texture) {
        if (![rpd.depthAttachment.texture isKindOfClass:[GarnetNativeTexture class]]) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"depthAttachment texture must be a GarnetNativeTexture");
            }
            return nil;
        }
        GarnetNativeTexture *dt = static_cast<GarnetNativeTexture *>(rpd.depthAttachment.texture);
        _depthTex = dt;
        _depthLoad = rpd.depthAttachment.loadAction;
        _depthStore = rpd.depthAttachment.storeAction;
        _clearDepth = rpd.depthAttachment.clearDepth;
        check.has_depth = true;
        check.depth_w = static_cast<uint32_t>(dt.width);
        check.depth_h = static_cast<uint32_t>(dt.height);
        check.depth_samples = static_cast<uint32_t>(dt.sampleCount);
    }
    if (rpd.stencilAttachment.texture) {
        _clearStencil = rpd.stencilAttachment.clearStencil;
        _stencilLoad = rpd.stencilAttachment.loadAction;
        _stencilStore = rpd.stencilAttachment.storeAction;
        if (![rpd.stencilAttachment.texture isKindOfClass:[GarnetNativeTexture class]]) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"stencilAttachment texture must be a GarnetNativeTexture");
            }
            return nil;
        }
        GarnetNativeTexture *stTex = static_cast<GarnetNativeTexture *>(rpd.stencilAttachment.texture);
        if (_depthTex && _depthTex != stTex) {
            if (error) *error = gm::native::mtl::make_native_objc_error(
                5, @"separate depth and stencil targets are unsupported");
            return nil;
        }
        _stencilTex = stTex;
        if (!check.has_depth) {
            check.has_depth = true;
            check.depth_w = static_cast<uint32_t>(stTex.width);
            check.depth_h = static_cast<uint32_t>(stTex.height);
            check.depth_samples = static_cast<uint32_t>(stTex.sampleCount);
        }
    }

    std::string err;
    const auto st = gm::native::mtl::validate_render_pass_targets(
        check, _targetW, _targetH, _targetSamples, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                status_code(st), [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }

    std::vector<gm::native::mtl::PassSampleRequest> startSamples;
    std::vector<gm::native::mtl::PassSampleRequest> endSamples;
    if (!gm::native::mtl::extract_pass_sample_attachments(
            rpd, device, startSamples, endSamples, error)) {
        return nil;
    }

    _cmdBuf = cmdBuf;
    _core = [cmdBuf gmCore];
    _device = device;
    _viewport = {0.0f, 0.0f, static_cast<float>(_targetW), static_cast<float>(_targetH), 0.0f, 1.0f, true};
    _scissor = {0u, 0u, _targetW, _targetH};
    _raster = gm_native_gfx_default_metal_raster_state();
    _depthStencil = default_depth_stencil_state();
    _hasBlendConst = false;
    _endSampleTimestamps = std::move(endSamples);
    _ended = NO;
    for (const auto &s : startSamples) {
        [_cmdBuf gmAppendSampleTimestamp:s.sampleBuffer
                             sampleIndex:s.sampleIndex
                                dstGpuVA:s.dstGpuVA
                                   invL2:NO];
    }
    return self;
}

- (void)setRenderPipelineState:(id)pipelineState {
    if (_ended) return;
    if ([pipelineState isKindOfClass:[GarnetNativeTileRenderPipelineState class]]) {
        _pipeline = nil;
        _meshPipeline = nil;
        if (!_tileState) {
            _tileState = [[GarnetNativeTileEncoderState alloc] initWithCommandBuffer:_cmdBuf device:_device];
        }
        [_tileState setTilePipelineState:static_cast<GarnetNativeTileRenderPipelineState *>(pipelineState)];
        return;
    }
    if ([pipelineState isKindOfClass:[GarnetNativeMeshRenderPipelineState class]]) {
        _pipeline = nil;
        if (_tileState) [_tileState setTilePipelineState:nil];
        _meshPipeline = static_cast<GarnetNativeMeshRenderPipelineState *>(pipelineState);
        return;
    }
    if (!pipelineState || ![pipelineState isKindOfClass:[GarnetNativeRenderPipelineState class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setRenderPipelineState requires GarnetNativeRenderPipelineState, GarnetNativeMeshRenderPipelineState, or GarnetNativeTileRenderPipelineState")];
        return;
    }
    _meshPipeline = nil;
    if (_tileState) [_tileState setTilePipelineState:nil];
    _pipeline = static_cast<GarnetNativeRenderPipelineState *>(pipelineState);
}

- (void)setVertexAmplificationCount:(NSUInteger)count
                       viewMappings:(const MTLVertexAmplificationViewMapping * _Nullable)viewMappings {
    if (_ended) return;
    static_assert(sizeof(MTLVertexAmplificationViewMapping) == sizeof(rdna4amp_mapping),
                  "MTLVertexAmplificationViewMapping layout must match rdna4amp_mapping");
    rdna4amp_mapping mapped = {};
    const rdna4amp_mapping *mp = nullptr;
    if (viewMappings && count == 1u) {
        mapped.viewport_offset = viewMappings[0].viewportArrayIndexOffset;
        mapped.layer_offset = viewMappings[0].renderTargetArrayIndexOffset;
        mp = &mapped;
    }
    const char *why = nullptr;
    if (!gm::native::native_vertex_amp_validate_draw(static_cast<uint64_t>(count), mp, &why)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:
                             why ? why : "unsupported vertex amplification count or mapping"])];
        return;
    }
}

- (void)setViewport:(MTLViewport)viewport {
    if (_ended) return;
    gm::native::mtl::ViewportInput in{
        viewport.originX, viewport.originY, viewport.width, viewport.height,
        viewport.znear, viewport.zfar
    };
    gm_native_gfx_viewport_t vp;
    std::string err;
    const auto st = gm::native::mtl::validate_viewport(in, true, vp, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    _viewport = vp;
}

- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count {
    if (_ended || !viewports || count == 0) return;
    [self setViewport:viewports[0]];
}

- (void)setScissorRect:(MTLScissorRect)rect {
    if (_ended) return;
    gm_native_gfx_scissor_t sc;
    std::string err;
    const auto st = gm::native::mtl::validate_scissor_rect(
        rect.x, rect.y, rect.width, rect.height, _targetW, _targetH, sc, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    _scissor = sc;
}

- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count {
    if (_ended || !rects || count == 0) return;
    [self setScissorRect:rects[0]];
}

- (void)setCullMode:(MTLCullMode)cullMode {
    if (_ended) return;
    _raster.cull_mode = static_cast<gm_native_cull_mode_t>(cullMode);
}

- (void)setFrontFacingWinding:(MTLWinding)frontFacingWinding {
    if (_ended) return;
    _raster.front_face = static_cast<gm_native_winding_t>(frontFacingWinding);
}

- (void)setTriangleFillMode:(MTLTriangleFillMode)fillMode {
    if (_ended) return;
    _raster.fill_mode = static_cast<gm_native_fill_mode_t>(fillMode);
}

- (void)setDepthClipMode:(MTLDepthClipMode)depthClipMode {
    if (_ended) return;
    _raster.depth_clip_mode = static_cast<gm_native_depth_clip_mode_t>(depthClipMode);
}

- (void)setDepthStencilState:(nullable id)depthStencilState {
    if (_ended) return;
    if (!depthStencilState) {
        _depthStencil = default_depth_stencil_state();
        return;
    }
    if (![depthStencilState isKindOfClass:[GarnetNativeDepthStencilState class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setDepthStencilState requires GarnetNativeDepthStencilState")];
        return;
    }
    _depthStencil = [static_cast<GarnetNativeDepthStencilState *>(depthStencilState) gmState];
}

- (void)setStencilReferenceValue:(uint32_t)referenceValue {
    [self setStencilFrontReferenceValue:referenceValue backReferenceValue:referenceValue];
}

- (void)setStencilFrontReferenceValue:(uint32_t)frontReferenceValue
                   backReferenceValue:(uint32_t)backReferenceValue {
    if (_ended) return;
    _depthStencil.front_stencil.ref_value = static_cast<uint8_t>(frontReferenceValue & 0xFFu);
    _depthStencil.back_stencil.ref_value = static_cast<uint8_t>(backReferenceValue & 0xFFu);
}

- (void)setBlendColorRed:(float)red green:(float)green blue:(float)blue alpha:(float)alpha {
    if (_ended) return;
    _blendConst[0] = red;
    _blendConst[1] = green;
    _blendConst[2] = blue;
    _blendConst[3] = alpha;
    _hasBlendConst = true;
}

- (BOOL)gmValidStageBufferIndex:(NSUInteger)index {
    if (index < gm::native::mtl::kMaxBufferBindings) return YES;
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        5, @"render buffer binding index out of range")];
    return NO;
}

- (void)gmSetStageBuffer:(StageBindSlot *)table
                  buffer:(nullable id)buffer
                  offset:(NSUInteger)offset
                   index:(NSUInteger)index {
    if (_ended) return;
    if (buffer && ![buffer isKindOfClass:[GarnetNativeBuffer class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setBuffer requires GarnetNativeBuffer or nil")];
        return;
    }
    GarnetNativeBuffer *gbuf = static_cast<GarnetNativeBuffer *>(buffer);
    uint64_t effVA = 0ull;
    std::string err;
    if (![self gmValidStageBufferIndex:index]) return;
    const auto st = gm::native::mtl::validate_buffer_binding(
        static_cast<uint32_t>(index), gbuf == nil,
        gbuf ? [gbuf gmBaseGpuVA] : 0ull,
        gbuf ? static_cast<uint64_t>(gbuf.length) : 0ull,
        static_cast<uint64_t>(offset), effVA, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    table[index].buffer = gbuf;
    table[index].baseVA = gbuf ? [gbuf gmBaseGpuVA] : 0ull;
    table[index].effectiveVA = effVA;
    table[index].length = gbuf ? (static_cast<uint64_t>(gbuf.length) - offset) : 0ull;
    table[index].isTransient = false;
}

- (void)gmSetStageBytes:(StageBindSlot *)table
                  bytes:(const void *)bytes
                 length:(NSUInteger)length
                  index:(NSUInteger)index {
    if (_ended) return;
    std::string err;
    if (![self gmValidStageBufferIndex:index]) return;
    const auto st = gm::native::mtl::validate_set_bytes(
        static_cast<uint32_t>(index), bytes != nullptr, static_cast<uint64_t>(length), err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    uint64_t va = 0ull;
    NSError *allocErr = nil;
    if (![_cmdBuf gmAllocateTransientBytes:bytes length:length outGpuVA:va error:&allocErr]) {
        [_cmdBuf gmRecordEncodeError:allocErr ?: gm::native::mtl::make_native_objc_error(
            4, @"render setBytes transient alloc failed")];
        return;
    }
    table[index].buffer = nil;
    table[index].baseVA = va;
    table[index].effectiveVA = va;
    table[index].length = length;
    table[index].isTransient = true;
}

- (void)setVertexBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self gmSetStageBuffer:_vsBuffers buffer:buffer offset:offset index:index];
}
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_ended && [self gmValidStageBufferIndex:index] && _vsBuffers[index].buffer) {
        [self setVertexBuffer:_vsBuffers[index].buffer offset:offset atIndex:index];
    }
}
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    [self gmSetStageBytes:_vsBuffers bytes:bytes length:length index:index];
}
- (void)setVertexTexture:(nullable id)texture atIndex:(NSUInteger)index {
    if (_ended) return;
    if (index >= gm::native::mtl::kGfx12MaxTexBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setVertexTexture index exceeds 127")];
        return;
    }
    if (texture && ![texture isKindOfClass:[GarnetNativeTexture class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setVertexTexture requires GarnetNativeTexture or nil")];
        return;
    }
    _vsTextures[index] = static_cast<GarnetNativeTexture *>(texture);
}
- (void)setVertexSamplerState:(nullable id)sampler atIndex:(NSUInteger)index {
    if (_ended) return;
    if (index >= gm::native::mtl::kGfx12MaxSamplerBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setVertexSamplerState index exceeds 15")];
        return;
    }
    if (sampler && ![sampler isKindOfClass:[GarnetNativeSamplerState class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setVertexSamplerState requires GarnetNativeSamplerState or nil")];
        return;
    }
    _vsSamplers[index] = static_cast<GarnetNativeSamplerState *>(sampler);
}

- (void)setFragmentBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self gmSetStageBuffer:_fsBuffers buffer:buffer offset:offset index:index];
}
- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_ended && [self gmValidStageBufferIndex:index] && _fsBuffers[index].buffer) {
        [self setFragmentBuffer:_fsBuffers[index].buffer offset:offset atIndex:index];
    }
}
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    [self gmSetStageBytes:_fsBuffers bytes:bytes length:length index:index];
}
- (void)setFragmentTexture:(nullable id)texture atIndex:(NSUInteger)index {
    if (_ended) return;
    if (index >= gm::native::mtl::kGfx12MaxTexBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setFragmentTexture index exceeds 127")];
        return;
    }
    if (texture && ![texture isKindOfClass:[GarnetNativeTexture class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setFragmentTexture requires GarnetNativeTexture or nil")];
        return;
    }
    _fsTextures[index] = static_cast<GarnetNativeTexture *>(texture);
}
- (void)setFragmentSamplerState:(nullable id)sampler atIndex:(NSUInteger)index {
    if (_ended) return;
    if (index >= gm::native::mtl::kGfx12MaxSamplerBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setFragmentSamplerState index exceeds 15")];
        return;
    }
    if (sampler && ![sampler isKindOfClass:[GarnetNativeSamplerState class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setFragmentSamplerState requires GarnetNativeSamplerState or nil")];
        return;
    }
    _fsSamplers[index] = static_cast<GarnetNativeSamplerState *>(sampler);
}

- (void)gmSetStageVft:(StageBindSlot *)table
                table:(nullable id)vftObj
                index:(NSUInteger)index {
    if (_ended) return;
    if (![self gmValidStageBufferIndex:index]) return;
    if (vftObj != nil &&
        (![vftObj isKindOfClass:[GarnetNativeVisibleFunctionTable class]] ||
         [(GarnetNativeVisibleFunctionTable *)vftObj device] != _device)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid visible function table or device")];
        return;
    }
    auto *vft = static_cast<GarnetNativeVisibleFunctionTable *>(vftObj);
    uint64_t outVA = 0ull;
    uint64_t outLen = 0ull;
    if (!gm::native::vft::validate_vft_bind_slot(
            vft ? [vft gmBaseGpuVA] : 0ull,
            vft ? [vft gmByteSize] : 0ull,
            static_cast<uint32_t>(index),
            static_cast<uint32_t>(gm::native::mtl::kMaxBufferBindings),
            outVA,
            outLen)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid visible function table VA, size, or slot")];
        return;
    }
    auto &slot = table[index];
    slot.buffer = nil;
    slot.baseVA = outVA;
    slot.effectiveVA = outVA;
    slot.length = outLen;
    slot.isTransient = false;
    if (vft) {
        [_cmdBuf gmRetainInFlight:vft];
    }
}
- (void)setVertexVisibleFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)bufferIndex {
    [self gmSetStageVft:_vsBuffers table:table index:bufferIndex];
}
- (void)setVertexVisibleFunctionTables:(const id _Nullable __unsafe_unretained * _Nullable)tables
                       withBufferRange:(NSRange)range {
    if (_ended || !tables) return;
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setVertexVisibleFunctionTable:tables[i] atBufferIndex:(range.location + i)];
    }
}
- (void)setFragmentVisibleFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)bufferIndex {
    [self gmSetStageVft:_fsBuffers table:table index:bufferIndex];
}
- (void)setFragmentVisibleFunctionTables:(const id _Nullable __unsafe_unretained * _Nullable)tables
                         withBufferRange:(NSRange)range {
    if (_ended || !tables) return;
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentVisibleFunctionTable:tables[i] atBufferIndex:(range.location + i)];
    }
}

- (void)gmSetStageAccel:(StageBindSlot *)table
                  accel:(nullable id)accelerationStructure
                  index:(NSUInteger)index {
    if (_ended) return;
    if (![self gmValidStageBufferIndex:index]) return;
    if (accelerationStructure != nil &&
        (![accelerationStructure isKindOfClass:[GarnetNativeAccelerationStructure class]] ||
         [(GarnetNativeAccelerationStructure *)accelerationStructure device] != _device)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid acceleration structure or device")];
        return;
    }
    auto *as = static_cast<GarnetNativeAccelerationStructure *>(accelerationStructure);
    uint64_t outVA = 0ull;
    uint64_t outLen = 0ull;
    if (!gm::native::rt::native_rt_bind_accel_slot(
            as ? [as gmBaseGpuVA] : 0ull,
            as ? static_cast<uint64_t>(as.size) : 0ull,
            static_cast<uint32_t>(index),
            static_cast<uint32_t>(gm::native::mtl::kMaxBufferBindings),
            outVA,
            outLen)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid acceleration structure address, size, or slot")];
        return;
    }
    auto &slot = table[index];
    slot.buffer = nil;
    slot.baseVA = outVA;
    slot.effectiveVA = outVA;
    slot.length = outLen;
    slot.isTransient = false;
    if (as) {
        [_cmdBuf gmRetainInFlight:as];
    }
}
- (void)setVertexAccelerationStructure:(nullable id)accelerationStructure
                         atBufferIndex:(NSUInteger)bufferIndex {
    [self gmSetStageAccel:_vsBuffers accel:accelerationStructure index:bufferIndex];
}
- (void)setFragmentAccelerationStructure:(nullable id)accelerationStructure
                           atBufferIndex:(NSUInteger)bufferIndex {
    [self gmSetStageAccel:_fsBuffers accel:accelerationStructure index:bufferIndex];
}

- (void)useResource:(nullable id)resource usage:(MTLResourceUsage)usage {
    if (_ended) return;
    if (usage == 0u || (usage & ~(MTLResourceUsageRead | MTLResourceUsageWrite)) != 0u) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid useResource usage")];
        return;
    }
    if (!resource) return;
    bool ok = false;
    if ([resource isKindOfClass:[GarnetNativeBuffer class]]) {
        ok = [(GarnetNativeBuffer *)resource device] == _device;
    } else if ([resource isKindOfClass:[GarnetNativeTexture class]]) {
        ok = [(GarnetNativeTexture *)resource device] == _device;
    } else if ([resource isKindOfClass:[GarnetNativeSparseTexture class]]) {
        ok = [(GarnetNativeSparseTexture *)resource device] == _device;
    } else if ([resource isKindOfClass:[GarnetNativeAccelerationStructure class]]) {
        ok = [(GarnetNativeAccelerationStructure *)resource device] == _device;
    }
    if (!ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"useResource requires a compatible device resource")];
        return;
    }
    [_cmdBuf gmRetainInFlight:resource];
}
- (void)useResources:(const id _Nullable __unsafe_unretained * _Nullable)resources
               count:(NSUInteger)count
               usage:(MTLResourceUsage)usage {
    if (_ended) return;
    if (count > 0u && !resources) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"useResources NULL array")];
        return;
    }
    for (NSUInteger i = 0u; i < count; ++i) {
        [self useResource:resources[i] usage:usage];
    }
}

/* Object stage bindings for paired ACE+GFX task/mesh gang pipelines. */
- (void)setObjectBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self gmSetStageBuffer:_objBuffers buffer:buffer offset:offset index:index];
}
- (void)setObjectBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_ended && [self gmValidStageBufferIndex:index] && _objBuffers[index].buffer) {
        [self setObjectBuffer:_objBuffers[index].buffer offset:offset atIndex:index];
    }
}
- (void)setObjectBuffers:(const id _Nullable __unsafe_unretained * _Nullable)buffers
                 offsets:(const NSUInteger * _Nullable)offsets
               withRange:(NSRange)range {
    if (_ended || !buffers || !offsets) return;
    if (range.location > gm::native::mtl::kMaxBufferBindings ||
        range.length > gm::native::mtl::kMaxBufferBindings - range.location) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setObjectBuffers range out of bounds")];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setObjectBuffer:buffers[i] offset:offsets[i] atIndex:(range.location + i)];
    }
}
- (void)setObjectBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    [self gmSetStageBytes:_objBuffers bytes:bytes length:length index:index];
}
- (void)setObjectTexture:(nullable id)texture atIndex:(NSUInteger)index {
    if (_ended) return;
    if (index >= gm::native::mtl::kGfx12MaxTexBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setObjectTexture index exceeds 127")];
        return;
    }
    if (texture && ![texture isKindOfClass:[GarnetNativeTexture class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setObjectTexture requires GarnetNativeTexture or nil")];
        return;
    }
    _objTextures[index] = static_cast<GarnetNativeTexture *>(texture);
}
- (void)setObjectTextures:(const id _Nullable __unsafe_unretained * _Nullable)textures
                withRange:(NSRange)range {
    if (_ended || !textures) return;
    if (range.location > gm::native::mtl::kGfx12MaxTexBindings ||
        range.length > gm::native::mtl::kGfx12MaxTexBindings - range.location) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setObjectTextures range out of bounds")];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setObjectTexture:textures[i] atIndex:(range.location + i)];
    }
}
- (void)setObjectSamplerState:(nullable id)sampler atIndex:(NSUInteger)index {
    if (_ended) return;
    if (index >= gm::native::mtl::kGfx12MaxSamplerBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setObjectSamplerState index exceeds 15")];
        return;
    }
    if (sampler && ![sampler isKindOfClass:[GarnetNativeSamplerState class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setObjectSamplerState requires GarnetNativeSamplerState or nil")];
        return;
    }
    _objSamplers[index] = static_cast<GarnetNativeSamplerState *>(sampler);
}
- (void)setObjectSamplerStates:(const id _Nullable __unsafe_unretained * _Nullable)samplers
                     withRange:(NSRange)range {
    if (_ended || !samplers) return;
    if (range.location > gm::native::mtl::kGfx12MaxSamplerBindings ||
        range.length > gm::native::mtl::kGfx12MaxSamplerBindings - range.location) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setObjectSamplerStates range out of bounds")];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setObjectSamplerState:samplers[i] atIndex:(range.location + i)];
    }
}
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (_ended) return;
    if (![self gmValidStageBufferIndex:index]) return;
    /* shortcut: validates 32 KiB Metal limit; object shaders currently use compile-time fixed LDS. */
    uint32_t otherSum = 0u;
    for (NSUInteger i = 0; i < gm::native::mtl::kMaxBufferBindings; ++i) {
        if (i != index) otherSum += _objTgMemBytes[i];
    }
    std::string err;
    if (length > UINT32_MAX ||
        !gm::native::mesh::validate_object_tg_mem_length(
            otherSum, static_cast<uint32_t>(length), err)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, err.empty() ? @"object threadgroup memory exceeds 32 KiB"
                           : [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    _objTgMemBytes[index] = static_cast<uint32_t>(length);
}
- (void)setObjectVisibleFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)bufferIndex {
    (void)bufferIndex;
    if (_ended || !table) return;
    std::string err;
    (void)gm::native::mesh::validate_object_footnote10_binding(true, false, err);
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        5, [NSString stringWithUTF8String:err.c_str()])];
}
- (void)setObjectIntersectionFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)bufferIndex {
    (void)bufferIndex;
    if (_ended || !table) return;
    std::string err;
    (void)gm::native::mesh::validate_object_footnote10_binding(false, true, err);
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        5, [NSString stringWithUTF8String:err.c_str()])];
}
- (void)setObjectAccelerationStructure:(nullable id)as atBufferIndex:(NSUInteger)bufferIndex {
    (void)bufferIndex;
    if (_ended || !as) return;
    std::string err;
    (void)gm::native::mesh::validate_object_footnote10_binding(false, true, err);
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        5, [NSString stringWithUTF8String:err.c_str()])];
}

/* Mesh stage bindings share the GFX GS stage table slot (SPI_SHADER_USER_DATA_GS_0). */
- (void)setMeshBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self setVertexBuffer:buffer offset:offset atIndex:index];
}
- (void)setMeshBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self setVertexBufferOffset:offset atIndex:index];
}
- (void)setMeshBuffers:(const id _Nullable __unsafe_unretained * _Nullable)buffers
               offsets:(const NSUInteger * _Nullable)offsets
             withRange:(NSRange)range {
    if (_ended || !buffers || !offsets) return;
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setMeshBuffer:buffers[i] offset:offsets[i] atIndex:(range.location + i)];
    }
}
- (void)setMeshBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    [self setVertexBytes:bytes length:length atIndex:index];
}
- (void)setMeshTexture:(nullable id)texture atIndex:(NSUInteger)index {
    [self setVertexTexture:texture atIndex:index];
}
- (void)setMeshTextures:(const id _Nullable __unsafe_unretained * _Nullable)textures
              withRange:(NSRange)range {
    if (_ended || !textures) return;
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setMeshTexture:textures[i] atIndex:(range.location + i)];
    }
}
- (void)setMeshSamplerState:(nullable id)sampler atIndex:(NSUInteger)index {
    [self setVertexSamplerState:sampler atIndex:index];
}
- (void)setMeshSamplerStates:(const id _Nullable __unsafe_unretained * _Nullable)samplers
                   withRange:(NSRange)range {
    if (_ended || !samplers) return;
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setMeshSamplerState:samplers[i] atIndex:(range.location + i)];
    }
}
- (void)setMeshVisibleFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)bufferIndex {
    (void)bufferIndex;
    if (_ended || !table) return;
    std::string err;
    (void)gm::native::mesh::validate_mesh_footnote10_binding(true, false, err);
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        5, [NSString stringWithUTF8String:err.c_str()])];
}
- (void)setMeshIntersectionFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)bufferIndex {
    (void)bufferIndex;
    if (_ended || !table) return;
    std::string err;
    (void)gm::native::mesh::validate_mesh_footnote10_binding(false, true, err);
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        5, [NSString stringWithUTF8String:err.c_str()])];
}
- (void)setMeshAccelerationStructure:(nullable id)as atBufferIndex:(NSUInteger)bufferIndex {
    (void)bufferIndex;
    if (_ended || !as) return;
    std::string err;
    (void)gm::native::mesh::validate_mesh_footnote10_binding(false, true, err);
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        5, [NSString stringWithUTF8String:err.c_str()])];
}

- (void)drawMeshThreads:(MTLSize)threadsPerGrid
threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup {
    if (_ended) return;
    if (!_meshPipeline) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawMeshThreads requires a GarnetNativeMeshRenderPipelineState")];
        return;
    }
    const BOOL hasObj = [_meshPipeline gmHasObjectStage];
    const MTLSize tg = hasObj ? threadsPerObjectThreadgroup : threadsPerMeshThreadgroup;
    uint32_t groups[3] = {};
    if (threadsPerGrid.width > UINT32_MAX || threadsPerGrid.height > UINT32_MAX ||
        threadsPerGrid.depth > UINT32_MAX || tg.width > UINT32_MAX ||
        tg.height > UINT32_MAX || tg.depth > UINT32_MAX ||
        !gm::native::mesh::compute_mesh_threads_grid(
            static_cast<uint32_t>(threadsPerGrid.width),
            static_cast<uint32_t>(threadsPerGrid.height),
            static_cast<uint32_t>(threadsPerGrid.depth),
            static_cast<uint32_t>(tg.width),
            static_cast<uint32_t>(tg.height),
            static_cast<uint32_t>(tg.depth),
            groups)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawMeshThreads grid or threadgroup dimensions out of bounds")];
        return;
    }
    [self drawMeshThreadgroups:MTLSizeMake(groups[0], groups[1], groups[2])
   threadsPerObjectThreadgroup:threadsPerObjectThreadgroup
     threadsPerMeshThreadgroup:threadsPerMeshThreadgroup];
}

- (void)drawMeshThreadgroups:(MTLSize)threadgroupsPerGrid
 threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
   threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup {
    if (_ended) return;
    if (!_meshPipeline) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawMeshThreadgroups requires a GarnetNativeMeshRenderPipelineState")];
        return;
    }
    if (threadgroupsPerGrid.width == 0 || threadgroupsPerGrid.height == 0 || threadgroupsPerGrid.depth == 0) {
        return;
    }
    auto core = [_cmdBuf gmCore];
    if (!core || !core->gfxRunner) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            2, @"GFX runner unavailable for mesh draw")];
        return;
    }
    const BOOL hasObj = [_meshPipeline gmHasObjectStage];
    gm::native::MeshDispatchPlanRequest req{};
    req.has_object_stage = (hasObj == YES);
    if (hasObj) {
        req.object_threads[0] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerObjectThreadgroup.width, 1));
        req.object_threads[1] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerObjectThreadgroup.height, 1));
        req.object_threads[2] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerObjectThreadgroup.depth, 1));
        req.payload_bytes = [_meshPipeline gmPayloadMemoryLength];
    }
    req.mesh_threads[0] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerMeshThreadgroup.width, 1));
    req.mesh_threads[1] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerMeshThreadgroup.height, 1));
    req.mesh_threads[2] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerMeshThreadgroup.depth, 1));
    req.grid_dims[0] = static_cast<uint32_t>(threadgroupsPerGrid.width);
    req.grid_dims[1] = static_cast<uint32_t>(threadgroupsPerGrid.height);
    req.grid_dims[2] = static_cast<uint32_t>(threadgroupsPerGrid.depth);
    req.max_output_vertices = [_meshPipeline gmMaxOutputVertices];
    req.max_output_primitives = [_meshPipeline gmMaxOutputPrimitives];
    req.mesh_lds_bytes = [_meshPipeline gmMeshLdsBytes];
    req.topology = [_meshPipeline gmOutputTopology];
    req.mesh_wave32 = true;
    req.mesh_requires_scratch_ring = ([_meshPipeline gmNeedsScratchRing] == YES);

    gm::native::MeshDispatchPlan plan{};
    std::string perr;
    if (gm::native::plan_mesh_dispatch(&core->gfxRunner->gpu_profile(), req, plan, &perr) !=
        gm::native::MeshTessStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:perr.c_str()])];
        return;
    }
    RecordedDraw d;
    [self gmSnapshotDraw:d];
    d.call.kind = gm::native::NativeGfxDrawKind::MeshDirect;
    d.call.has_mesh_plan = true;
    d.call.mesh_plan = plan;
    if (hasObj) {
        d.call.has_task_shader = true;
        d.call.task_shader = [_meshPipeline gmTaskShaderState];
        d.call.task_grid_dims[0] = req.grid_dims[0];
        d.call.task_grid_dims[1] = req.grid_dims[1];
        d.call.task_grid_dims[2] = req.grid_dims[2];
    }
    if ([_meshPipeline gmHasPass1Pipeline]) {
        d.call.has_mesh_pass1_pipeline = true;
        d.call.mesh_pass1_pipeline = [_meshPipeline gmPass1GfxPipelineState];
    }
    _draws.push_back(std::move(d));
}

- (void)drawMeshThreadgroupsWithIndirectBuffer:(id)indirectBuffer
                          indirectBufferOffset:(NSUInteger)indirectBufferOffset
                   threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
                     threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup {
    if (_ended) return;
    if (!_meshPipeline) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawMeshThreadgroupsWithIndirectBuffer requires a GarnetNativeMeshRenderPipelineState")];
        return;
    }
    if (!indirectBuffer || ![indirectBuffer isKindOfClass:[GarnetNativeBuffer class]] ||
        [(GarnetNativeBuffer *)indirectBuffer device] != _device) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid indirect buffer for mesh draw")];
        return;
    }
    GarnetNativeBuffer *gbuf = static_cast<GarnetNativeBuffer *>(indirectBuffer);
    std::string verr;
    if (!gm::native::mesh::validate_mesh_indirect_draw_args(
            static_cast<uint64_t>(gbuf.length),
            static_cast<uint64_t>(indirectBufferOffset),
            verr)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:verr.c_str()])];
        return;
    }
    auto core = [_cmdBuf gmCore];
    if (!core || !core->gfxRunner) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            2, @"GFX runner unavailable for indirect mesh draw")];
        return;
    }
    const BOOL hasObj = [_meshPipeline gmHasObjectStage];
    gm::native::MeshDispatchPlanRequest req{};
    req.has_object_stage = (hasObj == YES);
    if (hasObj) {
        req.object_threads[0] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerObjectThreadgroup.width, 1));
        req.object_threads[1] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerObjectThreadgroup.height, 1));
        req.object_threads[2] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerObjectThreadgroup.depth, 1));
        req.payload_bytes = [_meshPipeline gmPayloadMemoryLength];
    }
    req.mesh_threads[0] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerMeshThreadgroup.width, 1));
    req.mesh_threads[1] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerMeshThreadgroup.height, 1));
    req.mesh_threads[2] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerMeshThreadgroup.depth, 1));
    req.grid_dims[0] = 1u; req.grid_dims[1] = 1u; req.grid_dims[2] = 1u;
    req.max_output_vertices = [_meshPipeline gmMaxOutputVertices];
    req.max_output_primitives = [_meshPipeline gmMaxOutputPrimitives];
    req.mesh_lds_bytes = [_meshPipeline gmMeshLdsBytes];
    req.topology = [_meshPipeline gmOutputTopology];
    req.mesh_wave32 = true;
    req.mesh_requires_scratch_ring = ([_meshPipeline gmNeedsScratchRing] == YES);

    gm::native::MeshDispatchPlan plan{};
    if (gm::native::plan_mesh_dispatch(&core->gfxRunner->gpu_profile(), req, plan, &verr) !=
        gm::native::MeshTessStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:verr.c_str()])];
        return;
    }
    uint64_t indVA = 0ull;
    uint32_t indDataOff = 0u;
    if (!gm::native::mesh::resolve_mesh_indirect_address(
            [gbuf gmBaseGpuVA], static_cast<uint64_t>(indirectBufferOffset), indVA, indDataOff)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"indirect mesh buffer address/offset overflow or misalignment")];
        return;
    }
    RecordedDraw d;
    [self gmSnapshotDraw:d];
    d.call.kind = gm::native::NativeGfxDrawKind::MeshIndirect;
    d.call.has_mesh_plan = true;
    d.call.mesh_plan = plan;
    d.call.mesh_indirect_desc = {};
    d.call.mesh_indirect_desc.indirect_buffer_va = indVA;
    d.call.mesh_indirect_desc.data_offset = indDataOff;
    d.call.mesh_indirect_desc.draw_count = 1u;
    d.call.mesh_indirect_desc.stride_bytes = gm::native::mesh::kMeshIndirectArgsMinBytes;
    /* Keep XYZ_DIM disabled so indirect dispatch never overwrites ac.num_work_groups (ud[4:5])
     * or ac.draw_id (ud[6]) in the GFX12 NGG mesh user-SGPR layout. */
    d.call.mesh_indirect_desc.xyz_dim_user_sgpr = 0u;
    d.call.mesh_indirect_desc.disable_xyz_dim = true;
    if (hasObj) {
        d.call.has_task_shader = true;
        d.call.task_shader = [_meshPipeline gmTaskShaderState];
        d.call.task_indirect_desc = {};
        d.call.task_indirect_desc.indirect_data_va = indVA;
        d.call.task_indirect_desc.draw_count = 1u;
        d.call.task_indirect_desc.stride_bytes = gm::native::mesh::kMeshIndirectArgsMinBytes;
        d.call.task_indirect_desc.ring_entry_user_sgpr = gm::native::mesh::kTaskUserSgprRingEntry;
        d.call.task_indirect_desc.draw_id_user_sgpr = gm::native::mesh::kTaskUserSgprDrawId;
        d.call.task_indirect_desc.draw_id_enable = true;
        d.call.task_indirect_desc.xyz_dim_enable = false;
    }
    d.retainedBuffers.push_back(gbuf);
    if ([_meshPipeline gmHasPass1Pipeline]) {
        d.call.has_mesh_pass1_pipeline = true;
        d.call.mesh_pass1_pipeline = [_meshPipeline gmPass1GfxPipelineState];
    }
    _draws.push_back(std::move(d));
}

- (void)gmSnapshotDraw:(RecordedDraw &)d {
    d.pipeline = _pipeline;
    d.meshPipeline = _meshPipeline;
    d.viewport = _viewport;
    d.hasViewport = true;
    d.scissor = _scissor;
    d.hasScissor = true;
    d.raster = _raster;
    if (_pipeline) {
        const auto &ps = [_pipeline gmGfxPipelineState];
        d.raster.linked_vs_out_cntl = ps.pa_cl_vs_out_cntl;
        d.raster.point_sprite_enable = ps.fs_uses_point_coord;
        d.raster.vs_writes_point_size = ps.vs_writes_point_size;
    } else if (_meshPipeline) {
        const auto &ps = [_meshPipeline gmGfxPipelineState];
        d.raster.linked_vs_out_cntl = ps.pa_cl_vs_out_cntl;
        d.raster.point_sprite_enable = false;
        d.raster.vs_writes_point_size = false;
    }
    d.hasRaster = true;
    d.depthStencil = _depthStencil;
    if (_meshPipeline) {
        d.depthStencil.ps_uses_discard = [_meshPipeline gmFsUsesDiscard] ? true : false;
        d.depthStencil.ps_exports_depth = [_meshPipeline gmFsWritesDepth] ? true : false;
        d.depthStencil.ps_exports_stencil = [_meshPipeline gmFsWritesStencil] ? true : false;
        d.depthStencil.alpha_to_coverage = [_meshPipeline gmAlphaToCoverage] ? true : false;
        d.depthStencil.alpha_to_one = [_meshPipeline gmAlphaToOne] ? true : false;
    } else {
        d.depthStencil.ps_uses_discard = [_pipeline gmFsUsesDiscard] ? true : false;
        d.depthStencil.ps_exports_depth = [_pipeline gmFsWritesDepth] ? true : false;
        d.depthStencil.ps_exports_stencil = [_pipeline gmFsWritesStencil] ? true : false;
        d.depthStencil.alpha_to_coverage = [_pipeline gmAlphaToCoverage] ? true : false;
        d.depthStencil.alpha_to_one = [_pipeline gmAlphaToOne] ? true : false;
    }
    d.hasDepthStencil = true;
    if (_hasBlendConst) {
        std::memcpy(d.blendConstants, _blendConst, sizeof(_blendConst));
        d.hasBlendConstants = true;
    }
    for (uint32_t i = 0u; i < gm::native::mtl::kMaxBufferBindings; ++i) {
        d.vsBufVAs[i] = _vsBuffers[i].effectiveVA;
        d.vsBufLens[i] = static_cast<uint32_t>(std::min<uint64_t>(_vsBuffers[i].length, UINT32_MAX));
        if (_vsBuffers[i].buffer) d.retainedBuffers.push_back(_vsBuffers[i].buffer);
        d.fsBufVAs[i] = _fsBuffers[i].effectiveVA;
        d.fsBufLens[i] = static_cast<uint32_t>(std::min<uint64_t>(_fsBuffers[i].length, UINT32_MAX));
        if (_fsBuffers[i].buffer) d.retainedBuffers.push_back(_fsBuffers[i].buffer);
        if (_meshPipeline && [_meshPipeline gmHasObjectStage]) {
            d.objBufVAs[i] = _objBuffers[i].effectiveVA;
            d.objBufLens[i] = static_cast<uint32_t>(std::min<uint64_t>(_objBuffers[i].length, UINT32_MAX));
            if (_objBuffers[i].buffer) d.retainedBuffers.push_back(_objBuffers[i].buffer);
        }
    }
    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxTexBindings; ++i) {
        if (_vsTextures[i]) d.vsTextures.emplace_back(i, _vsTextures[i]);
        if (_fsTextures[i]) d.fsTextures.emplace_back(i, _fsTextures[i]);
        if (_meshPipeline && [_meshPipeline gmHasObjectStage] && _objTextures[i]) {
            d.objTextures.emplace_back(i, _objTextures[i]);
        }
    }
    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxSamplerBindings; ++i) {
        if (_vsSamplers[i]) d.vsSamplers.emplace_back(i, _vsSamplers[i]);
        if (_fsSamplers[i]) d.fsSamplers.emplace_back(i, _fsSamplers[i]);
        if (_meshPipeline && [_meshPipeline gmHasObjectStage] && _objSamplers[i]) {
            d.objSamplers.emplace_back(i, _objSamplers[i]);
        }
    }
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount {
    [self drawPrimitives:primitiveType
             vertexStart:vertexStart
             vertexCount:vertexCount
           instanceCount:1
            baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount
         instanceCount:(NSUInteger)instanceCount {
    [self drawPrimitives:primitiveType
             vertexStart:vertexStart
             vertexCount:vertexCount
           instanceCount:instanceCount
            baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount
         instanceCount:(NSUInteger)instanceCount
          baseInstance:(NSUInteger)baseInstance {
    if (_ended) return;
    if (!_pipeline) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"drawPrimitives called without render pipeline state")];
        return;
    }
    uint32_t primGfx12 = 0u;
    std::string err;
    const auto st = gm::native::mtl::validate_draw_auto(
        static_cast<uint64_t>(primitiveType), vertexStart, vertexCount,
        instanceCount, baseInstance, primGfx12, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    if (vertexCount == 0 || instanceCount == 0) return;

    RecordedDraw d;
    d.call.kind = gm::native::NativeGfxDrawKind::Auto;
    d.call.prim_type = primGfx12;
    d.call.vertex_count = static_cast<uint32_t>(vertexCount);
    d.call.instance_count = static_cast<uint32_t>(instanceCount);
    d.call.base_vertex = static_cast<int32_t>(vertexStart);
    d.call.base_instance = static_cast<uint32_t>(baseInstance);
    [self gmSnapshotDraw:d];
    _draws.push_back(std::move(d));
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset {
    [self drawIndexedPrimitives:primitiveType
                     indexCount:indexCount
                      indexType:indexType
                    indexBuffer:indexBuffer
              indexBufferOffset:indexBufferOffset
                  instanceCount:1
                     baseVertex:0
                   baseInstance:0];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instanceCount {
    [self drawIndexedPrimitives:primitiveType
                     indexCount:indexCount
                      indexType:indexType
                    indexBuffer:indexBuffer
              indexBufferOffset:indexBufferOffset
                  instanceCount:instanceCount
                     baseVertex:0
                   baseInstance:0];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instanceCount
                   baseVertex:(NSInteger)baseVertex
                 baseInstance:(NSUInteger)baseInstance {
    if (_ended) return;
    if (!_pipeline) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"drawIndexedPrimitives called without render pipeline state")];
        return;
    }
    if (!indexBuffer || ![indexBuffer isKindOfClass:[GarnetNativeBuffer class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawIndexedPrimitives requires valid GarnetNativeBuffer indexBuffer")];
        return;
    }
    GarnetNativeBuffer *ib = static_cast<GarnetNativeBuffer *>(indexBuffer);
    uint32_t primGfx12 = 0u, idxGfx12 = 0u, maxIdx = 0u;
    uint64_t effIdxVA = 0ull;
    std::string err;
    const auto st = gm::native::mtl::validate_draw_indexed(
        static_cast<uint64_t>(primitiveType), indexCount, static_cast<uint64_t>(indexType),
        [ib gmBaseGpuVA], static_cast<uint64_t>(ib.length), indexBufferOffset, instanceCount,
        primGfx12, idxGfx12, effIdxVA, maxIdx, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    if (indexCount == 0 || instanceCount == 0) return;

    RecordedDraw d;
    d.call.kind = gm::native::NativeGfxDrawKind::Indexed;
    d.call.prim_type = primGfx12;
    d.call.index_count = static_cast<uint32_t>(indexCount);
    d.call.index_type = idxGfx12;
    d.call.index_va = effIdxVA;
    d.call.max_index_count = maxIdx;
    d.call.instance_count = static_cast<uint32_t>(instanceCount);
    d.call.base_vertex = static_cast<int32_t>(baseVertex);
    d.call.base_instance = static_cast<uint32_t>(baseInstance);
    d.retainedBuffers.push_back(ib);
    [self gmSnapshotDraw:d];
    _draws.push_back(std::move(d));
}

- (void)updateFence:(id)fence afterStages:(MTLRenderStages)stages {
    (void)stages;
    if (_ended) return;
    if (!fence || ![fence isKindOfClass:[GarnetNativeFence class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"updateFence requires a valid GarnetNativeFence")];
        return;
    }
    GarnetNativeFence *gf = static_cast<GarnetNativeFence *>(fence);
    const uint64_t gen = [gf gmReserveNextGeneration];
    _pendingUpdateFences.emplace_back(gf, gen);
}

- (void)waitForFence:(id)fence beforeStages:(MTLRenderStages)stages {
    (void)stages;
    if (_ended) return;
    if (!fence || ![fence isKindOfClass:[GarnetNativeFence class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"waitForFence requires a valid GarnetNativeFence")];
        return;
    }
    GarnetNativeFence *gf = static_cast<GarnetNativeFence *>(fence);
    const uint64_t gen = [gf gmPendingGeneration];
    if (gen > 0ull) {
        [_cmdBuf gmAppendWaitFence:gf generation:gen];
    }
}

- (void)executeCommandsInBuffer:(id)indirectCommandBuffer withRange:(NSRange)range {
    (void)range;
    if (_ended) return;
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        5, @"render encoder cannot execute a compute indirect command buffer (or render ICB unsupported)")];
}

- (void)executeCommandsInBuffer:(id)indirectCommandBuffer
                 indirectBuffer:(id)indirectBuffer
             indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    (void)indirectCommandBuffer;
    (void)indirectBuffer;
    (void)indirectBufferOffset;
    if (_ended) return;
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        5, @"render encoder cannot execute a compute indirect command buffer (or render ICB unsupported)")];
}

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;

    auto core = _core;
    auto colors = _colors;
    auto depthTex = _depthTex;
    auto depthLoad = _depthLoad;
    const double clearDepth = _clearDepth;
    auto stencilTex = _stencilTex;
    auto stencilLoad = _stencilLoad;
    const uint32_t clearStencil = _clearStencil;
    const uint32_t targetW = _targetW;
    const uint32_t targetH = _targetH;
    const uint32_t targetSamples = _targetSamples;
    auto draws = std::move(_draws);
    auto updateFences = std::move(_pendingUpdateFences);
    auto endSamples = std::move(_endSampleTimestamps);

    [_cmdBuf gmAppendExternalBatch:^NSError * _Nullable {
        /* 1. Determine GPU clears needed (tiled/MSAA color targets, depth, stencil)
         *    and run fast CPU clears for 1x linear color targets. */
        uint8_t gpuClearColorMask = 0u;
        std::array<GmColorAttachmentFormat, kGmGfx12MaxColorTargets> clearColorFmts = {};
        for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
            const auto &ct = colors[i];
            if (!ct.enabled || !ct.texture) continue;
            clearColorFmts[i] = static_cast<GmColorAttachmentFormat>(
                gm::native::mtl::mtl_format_to_color_attachment_fmt(
                    static_cast<uint32_t>(ct.texture.pixelFormat)));
            if (ct.loadAction == MTLLoadActionClear) {
                void *cpu = [ct.texture gmCpuPointer];
                if (cpu && [ct.texture gmIsLinear] && targetSamples == 1u) {
                    const auto &ll = [ct.texture gmLinearLayout];
                    if (ct.level >= ll.mips.size()) {
                        return gm::native::mtl::make_native_objc_error(5, @"color attachment mip level out of bounds");
                    }
                    uint8_t px[16] = {};
                    uint32_t bpe = 0u;
                    if (!gm::native::mtl::encode_clear_color_pixel(
                            static_cast<uint32_t>(ct.texture.pixelFormat),
                            ct.clearColor.red, ct.clearColor.green,
                            ct.clearColor.blue, ct.clearColor.alpha, px, bpe)) {
                        return gm::native::mtl::make_native_objc_error(
                            1, [NSString stringWithFormat:
                                    @"UNSUPPORTED: clear color pixel format encoding (MTLPixelFormat=%lu)",
                                    static_cast<unsigned long>(ct.texture.pixelFormat)]);
                    }
                    gm::native::mtl::clear_linear_surface_cpu(
                        cpu, ll.mips[ct.level], static_cast<uint32_t>(ct.slice),
                        ll.slice_stride_bytes, px, bpe);
                } else {
                    gpuClearColorMask |= static_cast<uint8_t>(1u << i);
                }
            }
        }
        __atomic_thread_fence(__ATOMIC_RELEASE);

        GarnetNativeTexture *effDepthTex = depthTex ? depthTex : stencilTex;
        const bool needGpuDepthClear = (depthTex != nil && depthLoad == MTLLoadActionClear);
        const bool needGpuStencilClear =
            (stencilTex != nil && stencilLoad == MTLLoadActionClear &&
             (effDepthTex.pixelFormat == MTLPixelFormatStencil8 ||
              effDepthTex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 ||
              effDepthTex.pixelFormat == MTLPixelFormatDepth24Unorm_Stencil8));
        bool anyResolve = false;
        for (const auto &ct : colors) {
            if (ct.enabled && ct.needsResolve && ct.texture && ct.resolveTexture) {
                anyResolve = true;
                break;
            }
        }

        if (draws.empty() && gpuClearColorMask == 0u && !needGpuDepthClear &&
            !needGpuStencilClear && !anyResolve) {
            for (const auto &ct : colors) {
                if (ct.enabled && ct.texture && [ct.texture gmHasIoSurface]) {
                    [ct.texture gmSyncToIoSurfaceWithError:nil];
                }
            }
            return nil;
        }

        /* Grab GFX12 family & chip_rev under runnerMutex before taking gfxMutex,
         * and initialize GFX12 HiZ surface (0xFFFF0000u) via SDMA7 when dirty. */
        enum radeon_family gfxFamily = CHIP_GFX1200;
        bool isChipRev0 = false;
        const bool envHizEnabled = gm_native_hiz_enabled();
        bool hizInitAllowed = false;
        {
            std::lock_guard<std::mutex> runLock(core->runnerMutex);
            if (core->runner && core->runner->radeon_info()) {
                const auto *ri = core->runner->radeon_info();
                gfxFamily = ri->family;
                isChipRev0 = (ri->gfx_level == GFX12 && ri->chip_rev == 0u);
            }
            hizInitAllowed = envHizEnabled && !isChipRev0 && effDepthTex != nil &&
                             [effDepthTex gmHasHiZ] &&
                             effDepthTex.pixelFormat != MTLPixelFormatStencil8;
            if (hizInitAllowed && [effDepthTex gmHiZNeedsInit]) {
                const auto &dsl = [effDepthTex gmSurfaceLayout];
                const uint64_t hizVA = [effDepthTex gmHiZGpuVA];
                if (core->runner && dsl.hiz_size > 0u && hizVA != 0ull) {
                    const auto fres = core->runner->run_sdma_const_fills(
                        {{hizVA, dsl.hiz_size, GM_NATIVE_GFX12_HIZ_INITIAL_VALUE}});
                    if (!fres.ok) {
                        return gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"GFX12 HiZ SDMA clear failed: %s",
                                                          fres.error.c_str()]);
                    }
                    [effDepthTex gmSetHiZValid:YES];
                }
            } else if (!hizInitAllowed && effDepthTex != nil &&
                       (needGpuDepthClear || !draws.empty())) {
                [effDepthTex gmInvalidateHiZ];
            }
        }

        /* 2. Ensure NativeGfxRunner is live. */
        std::lock_guard<std::mutex> gfxLock(core->gfxMutex);
        std::string err;
        if (!gm::native::mtl::ensure_gfx_runner(*core, err)) {
            return gm::native::mtl::make_native_objc_error(
                2, [NSString stringWithFormat:@"NativeGfxRunner init failed: %s", err.c_str()]);
        }

        auto buildColorTarget = [&](const RecordedColorTarget &ct, const gm_native_gfx_blend_state_t &blend) {
            gm_native_gfx_color_target_t rt = {};
            if (!ct.enabled || !ct.texture) return rt;
            const auto &sl = [ct.texture gmSurfaceLayout];
            rt.enabled = true;
            rt.gpu_va = [ct.texture gmBaseGpuVA];
            rt.format = gm::native::mtl::mtl_format_to_gfx_format(
                static_cast<uint32_t>(ct.texture.pixelFormat));
            rt.width = targetW;
            rt.height = targetH;
            rt.depth = 1u;
            rt.mip_level = static_cast<uint32_t>(ct.level);
            rt.max_mip = static_cast<uint32_t>(ct.texture.mipmapLevelCount > 0 ? ct.texture.mipmapLevelCount - 1 : 0);
            rt.slice_start = static_cast<uint32_t>(ct.slice);
            rt.slice_max = static_cast<uint32_t>(ct.slice);
            rt.sample_count = targetSamples;
            rt.swizzle_mode = sl.valid ? sl.swizzle_mode : ([ct.texture gmIsLinear] ? 0u : 3u);
            if ([ct.texture gmIsLinear]) {
                const auto &ll = [ct.texture gmLinearLayout];
                const auto &td = [ct.texture gmValidatedDesc];
                if (ct.level < ll.mips.size() && td.bpe > 0u &&
                    ll.mips[ct.level].pitch_bytes >= static_cast<uint64_t>(rt.width) * td.bpe) {
                    rt.linear_pitch_pixels = ll.mips[ct.level].pitch_bytes / td.bpe;
                }
            }
            rt.tile_swizzle = sl.valid ? sl.tile_swizzle : 0u;
            rt.dcc_enable = (![ct.texture gmIsLinear] && sl.valid && sl.gfx12_dcc_enabled);
            rt.has_dcc_max_compressed_block_size = rt.dcc_enable;
            rt.dcc_max_compressed_block_size = sl.dcc_max_compressed_block_size;
            rt.blend = blend;
            return rt;
        };

        auto buildDepthTarget = [&](GarnetNativeTexture *dt) {
            gm_native_gfx_depth_target_t zt = {};
            if (!dt) return zt;
            const auto dfmt = gm::native::mtl::mtl_format_to_gfx_format(
                static_cast<uint32_t>(dt.pixelFormat));
            if (dfmt == GM_NATIVE_FMT_INVALID) return zt;
            const auto &sl = [dt gmSurfaceLayout];
            zt.format = dfmt;
            if (dfmt == GM_NATIVE_FMT_STENCIL8) {
                zt.z_gpu_va = 0ull;
                zt.stencil_gpu_va = [dt gmBaseGpuVA];
            } else {
                zt.z_gpu_va = [dt gmBaseGpuVA];
                if (dfmt == GM_NATIVE_FMT_DEPTH32F_S8) {
                    zt.stencil_gpu_va = [dt gmBaseGpuVA] + sl.stencil_offset;
                }
            }
            zt.width = targetW;
            zt.height = targetH;
            zt.sample_count = targetSamples;
            zt.z_swizzle_mode = sl.valid ? sl.swizzle_mode : 3u;
            zt.s_swizzle_mode = (sl.valid && sl.has_stencil) ? sl.stencil_swizzle_mode : zt.z_swizzle_mode;
            const bool useHiZ = hizInitAllowed && sl.valid && sl.has_hiz &&
                                [dt gmHasHiZ] && ([dt gmHiZMetadataVA] != 0ull) &&
                                (dfmt != GM_NATIVE_FMT_STENCIL8);
            zt.hiz_enabled = useHiZ;
            if (useHiZ) {
                zt.hiz_gpu_va = [dt gmHiZGpuVA];
                zt.hiz_metadata_va = [dt gmHiZMetadataVA];
                zt.hiz_width_in_tiles = sl.hiz_width_in_tiles;
                zt.hiz_height_in_tiles = sl.hiz_height_in_tiles;
                zt.hiz_swizzle_mode = sl.hiz_swizzle_mode;
            }
            /* GFX12 HiZ is a separate surface from Z; keep inline Z/S compress disabled
             * so depth-sampling textures read clean uncompressed Z values directly. */
            zt.z_compress_disable = true;
            zt.s_compress_disable = true;
            return zt;
        };

        const uint64_t zeroPageVA = core->gfxRunner->zero_page_va();

        /* 2a. GPU meta clear for Private/tiled/MSAA color and/or depth attachments. */
        if (gpuClearColorMask != 0u || needGpuDepthClear) {
            const auto *clearMeta = get_clear_meta_pipeline(
                *core, gfxFamily, gpuClearColorMask, clearColorFmts, needGpuDepthClear, err);
            if (!clearMeta || !clearMeta->valid) {
                return gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"meta clear compile failed: %s", err.c_str()]);
            }

            float clearParams[36] = {}; /* 8 * float4 + float clear_depth + pad */
            for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
                if ((gpuClearColorMask & (1u << i)) == 0u) continue;
                clearParams[i * 4u + 0u] = static_cast<float>(colors[i].clearColor.red);
                clearParams[i * 4u + 1u] = static_cast<float>(colors[i].clearColor.green);
                clearParams[i * 4u + 2u] = static_cast<float>(colors[i].clearColor.blue);
                clearParams[i * 4u + 3u] = static_cast<float>(colors[i].clearColor.alpha);
            }
            clearParams[32u] = static_cast<float>(clearDepth);

            gm::native::NativeBo paramBo = {};
            if (!core->gfxRunner->alloc_buffer(256ull, gm::native::StorageMode::Shared, paramBo, err) ||
                !paramBo.cpu) {
                return gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"meta clear param alloc failed: %s", err.c_str()]);
            }
            std::memcpy(paramBo.cpu, clearParams, sizeof(clearParams));

            gm::native::NativeBo clearStBo = {};
            uint64_t clearStVA = zeroPageVA;
            if (clearMeta->fs_uses_stage_table) {
                if (!core->gfxRunner->alloc_buffer(kStageTableAllocBytes, gm::native::StorageMode::Shared, clearStBo, err) ||
                    !clearStBo.cpu) {
                    core->gfxRunner->free_buffer(paramBo);
                    return gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"meta clear stage table alloc failed: %s", err.c_str()]);
                }
                uint64_t bvas[gm::native::mtl::kMaxBufferBindings] = {};
                uint32_t blens[gm::native::mtl::kMaxBufferBindings] = {};
                bvas[0] = paramBo.gpu_va;
                blens[0] = sizeof(clearParams);
                populate_stage_table(static_cast<uint8_t *>(clearStBo.cpu), zeroPageVA,
                                     bvas, blens, {}, {});
                clearStVA = clearStBo.gpu_va;
            }

            gm::native::NativeGfxRenderPassSpec cspec;
            cspec.screen_scissor = {0u, 0u, targetW, targetH};
            cspec.initial_viewport = {0.0f, 0.0f, static_cast<float>(targetW), static_cast<float>(targetH), 0.0f, 1.0f, true};
            cspec.initial_scissor = {0u, 0u, targetW, targetH};
            cspec.initial_raster = gm_native_gfx_default_metal_raster_state();
            cspec.initial_depth_stencil = default_depth_stencil_state();
            cspec.initial_depth_stencil.depth_test_enable = needGpuDepthClear;
            cspec.initial_depth_stencil.depth_write_enable = needGpuDepthClear;
            cspec.initial_depth_stencil.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
            cspec.initial_depth_stencil.ps_exports_depth = needGpuDepthClear;
            cspec.initial_depth_stencil.early_z_enable = false;
            cspec.initial_pipeline = meta_to_gfx_pso(*clearMeta);
            cspec.emit_preamble = true;
            cspec.emit_host_end_barrier = true;

            cspec.color_targets.resize(gm::native::mtl::kGfx12MaxColorTargets);
            const gm_native_gfx_blend_state_t opaqueBlend = {false, 1, 0, 0, 1, 0, 0, 0xFu};
            for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
                if ((gpuClearColorMask & (1u << i)) != 0u) {
                    cspec.color_targets[i] = buildColorTarget(colors[i], opaqueBlend);
                }
            }
            if (needGpuDepthClear && effDepthTex) {
                cspec.has_depth_target = true;
                cspec.depth_target = buildDepthTarget(effDepthTex);
                cspec.depth_target.hiz_is_meta_op = cspec.depth_target.hiz_enabled;
            }

            gm::native::NativeGfxDrawCall cdraw;
            cdraw.kind = gm::native::NativeGfxDrawKind::Auto;
            cdraw.prim_type = GM_NATIVE_PRIM_TRILIST;
            cdraw.vertex_count = 3u;
            cdraw.instance_count = 1u;
            cdraw.gs_user_data = {static_cast<uint32_t>(zeroPageVA & 0xFFFFFFFFull),
                                  static_cast<uint32_t>(zeroPageVA >> 32), 0u, 0u, 0u, 0u, 0u, 0u};
            cdraw.ps_user_data = {static_cast<uint32_t>(clearStVA & 0xFFFFFFFFull),
                                  static_cast<uint32_t>(clearStVA >> 32), 0u, 0u};
            for (uint8_t k = 0u; k < clearMeta->fs_inline_count; ++k) {
                const uint64_t va = (clearMeta->fs_inline_slots[k] == 0u) ? paramBo.gpu_va : zeroPageVA;
                cdraw.ps_user_data.push_back(static_cast<uint32_t>(va & 0xFFFFFFFFull));
                cdraw.ps_user_data.push_back(static_cast<uint32_t>(va >> 32));
            }
            cspec.draws.push_back(std::move(cdraw));

            __atomic_thread_fence(__ATOMIC_RELEASE);
            const auto cres = core->gfxRunner->run_render_pass(cspec);
            core->gfxRunner->free_buffer(paramBo);
            if (clearStBo.gpu_va != 0ull) core->gfxRunner->free_buffer(clearStBo);
            if (!cres.ok) {
                return gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"GFX12 meta clear failed: %s", cres.error.c_str()]);
            }
        }

        /* 2b. GPU stencil clear via fullscreen triangle with PS_INVOKE_DIS and STENCIL_REPLACE. */
        if (needGpuStencilClear && effDepthTex) {
            GmGfxCompiledPipeline fsTri = gm_meta_compile_fullscreen_tri_vs(gfxFamily, false, {false, false, false});
            uint64_t vsClearVA = 0ull;
            if (!fsTri.ok || fsTri.vs.code.empty() ||
                !core->gfxRunner->upload_shader_isa(fsTri.vs.code.data(), fsTri.vs.code.size(), vsClearVA, err)) {
                return gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"stencil clear VS compile/upload failed: %s", err.c_str()]);
            }
            gm::native::mtl::Gfx12StageRsrcInput vsRin;
            vsRin.num_vgprs = std::max<uint32_t>(fsTri.vs.config.num_vgprs, 1u);
            vsRin.num_sgprs = fsTri.vs.config.num_sgprs;
            vsRin.num_user_sgprs = fsTri.vs.num_user_sgprs;
            vsRin.float_mode = fsTri.vs.config.float_mode;
            vsRin.wave_size = fsTri.vs.wave_size ? fsTri.vs.wave_size : 64u;
            vsRin.is_pixel_shader = false;
            vsRin.has_attr_ring = false;
            gm::native::mtl::Gfx12StageRsrcRegs vsRegs;
            gm::native::mtl::encode_gfx12_stage_rsrc(vsRin, vsRegs);

            gm::native::NativeGfxRenderPassSpec sspec;
            sspec.screen_scissor = {0u, 0u, targetW, targetH};
            sspec.initial_viewport = {0.0f, 0.0f, static_cast<float>(targetW), static_cast<float>(targetH), 0.0f, 1.0f, true};
            sspec.initial_scissor = {0u, 0u, targetW, targetH};
            sspec.initial_raster = gm_native_gfx_default_metal_raster_state();
            sspec.initial_depth_stencil = default_depth_stencil_state();
            sspec.initial_depth_stencil.depth_test_enable = false;
            sspec.initial_depth_stencil.depth_write_enable = false;
            sspec.initial_depth_stencil.stencil_enable = true;
            sspec.initial_depth_stencil.front_stencil = {
                GM_NATIVE_CMP_ALWAYS, GM_NATIVE_STENCIL_KEEP, GM_NATIVE_STENCIL_KEEP,
                GM_NATIVE_STENCIL_REPLACE, 0xFFu, 0xFFu, static_cast<uint8_t>(clearStencil & 0xFFu)};
            sspec.initial_depth_stencil.back_stencil = sspec.initial_depth_stencil.front_stencil;
            sspec.initial_pipeline.gs_code_va = vsClearVA;
            sspec.initial_pipeline.gs_rsrc1 = vsRegs.rsrc1;
            sspec.initial_pipeline.gs_rsrc2 = vsRegs.rsrc2;
            sspec.initial_pipeline.gs_rsrc3 = vsRegs.rsrc3;
            sspec.initial_pipeline.gs_rsrc4 = vsRegs.rsrc4;
            sspec.initial_pipeline.gs_wave32 = (vsRin.wave_size == 32u);
            sspec.initial_pipeline.ps_code_va = 0ull; /* depth/stencil-only */
            sspec.initial_pipeline.spi_shader_idx_format = 1u;
            sspec.initial_pipeline.spi_shader_pos_format = 4u;
            sspec.initial_pipeline.vgt_gs_instance_cnt = (1u << 2u);
            sspec.initial_pipeline.ge_cntl = (128u & 0x1FFu) | (256u << 9u);
            sspec.initial_pipeline.ge_ngg_subgrp_cntl = 1u;
            sspec.initial_pipeline.ge_max_output_per_subgroup = 256u;
            sspec.has_depth_target = true;
            sspec.depth_target = buildDepthTarget(effDepthTex);
            sspec.emit_preamble = true;
            sspec.emit_host_end_barrier = true;

            gm::native::NativeGfxDrawCall sdraw;
            sdraw.kind = gm::native::NativeGfxDrawKind::Auto;
            sdraw.prim_type = GM_NATIVE_PRIM_TRILIST;
            sdraw.vertex_count = 3u;
            sdraw.instance_count = 1u;
            sdraw.gs_user_data = {static_cast<uint32_t>(zeroPageVA & 0xFFFFFFFFull),
                                  static_cast<uint32_t>(zeroPageVA >> 32), 0u, 0u, 0u, 0u, 0u, 0u};
            sspec.draws.push_back(std::move(sdraw));

            const auto sres = core->gfxRunner->run_render_pass(sspec);
            if (!sres.ok) {
                return gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"GFX12 stencil clear failed: %s", sres.error.c_str()]);
            }
        }

        /* 3. Execute main draw pass (supports color+depth and depth-only draws). */
        if (!draws.empty()) {
            gm::native::NativeGfxRenderPassSpec spec;
            spec.screen_scissor = {0u, 0u, targetW, targetH};
            spec.initial_viewport = {0.0f, 0.0f, static_cast<float>(targetW), static_cast<float>(targetH), 0.0f, 1.0f, true};
            spec.initial_scissor = {0u, 0u, targetW, targetH};
            spec.initial_raster = gm_native_gfx_default_metal_raster_state();
            spec.initial_depth_stencil = default_depth_stencil_state();
            spec.emit_preamble = true;
            spec.emit_host_end_barrier = true;

            if (draws[0].meshPipeline) {
                spec.initial_pipeline = [draws[0].meshPipeline gmGfxPipelineState];
                spec.initial_baked_pso_pm4 = nullptr;
            } else {
                GarnetNativeRenderPipelineState *firstPso = draws[0].pipeline;
                spec.initial_pipeline = [firstPso gmGfxPipelineState];
                spec.initial_baked_pso_pm4 = &[firstPso gmBakedPipelinePm4];
            }

            spec.color_targets.resize(gm::native::mtl::kGfx12MaxColorTargets);
            bool anyEnabledColor = false;
            for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
                if (colors[i].enabled && colors[i].texture) {
                    const auto blend = draws[0].meshPipeline
                                           ? [draws[0].meshPipeline gmBlendForAttachment:i]
                                           : [draws[0].pipeline gmBlendForAttachment:i];
                    spec.color_targets[i] = buildColorTarget(colors[i], blend);
                    anyEnabledColor = true;
                }
            }
            if (effDepthTex) {
                const auto zt = buildDepthTarget(effDepthTex);
                if (zt.format != GM_NATIVE_FMT_INVALID) {
                    spec.has_depth_target = true;
                    spec.depth_target = zt;
                }
            }

            for (size_t di = 0; di < draws.size(); ++di) {
                const BOOL hasFrag = draws[di].meshPipeline
                                         ? [draws[di].meshPipeline gmHasFragmentStage]
                                         : [draws[di].pipeline gmHasFragmentStage];
                if (anyEnabledColor && !hasFrag) {
                    return gm::native::mtl::make_native_objc_error(
                        5, @"depth-only pipeline (nil fragmentFunction) cannot draw to enabled color attachments");
                }
                if (draws[di].pipeline) {
                    spec.required_scratch_bytes_per_wave = std::max(
                        spec.required_scratch_bytes_per_wave,
                        [draws[di].pipeline gmMaxScratchBytesPerWave]);
                } else if (draws[di].meshPipeline) {
                    spec.required_scratch_bytes_per_wave = std::max(
                        spec.required_scratch_bytes_per_wave,
                        [draws[di].meshPipeline gmMaxScratchBytesPerWave]);
                }
            }

            std::vector<gm::native::NativeBo> tempStageTables;
            auto cleanupTables = [&]() {
                for (auto &bo : tempStageTables) {
                    core->gfxRunner->free_buffer(bo);
                }
            };

            for (size_t di = 0; di < draws.size(); ++di) {
                const auto &rd = draws[di];

                gm::native::NativeGfxDrawCall call = rd.call;
                call.viewport = rd.viewport;
                call.has_viewport = rd.hasViewport;
                call.scissor = rd.scissor;
                call.has_scissor = rd.hasScissor;
                call.raster = rd.raster;
                call.has_raster = rd.hasRaster;
                call.depth_stencil = rd.depthStencil;
                call.has_depth_stencil = rd.hasDepthStencil;
                call.has_blend_constants = rd.hasBlendConstants;
                if (rd.hasBlendConstants) {
                    std::memcpy(call.blend_constants, rd.blendConstants, sizeof(rd.blendConstants));
                }
                if (di > 0) {
                    call.has_pipeline = true;
                    if (rd.meshPipeline) {
                        call.pipeline = [rd.meshPipeline gmGfxPipelineState];
                        call.baked_pso_pm4 = nullptr;
                    } else {
                        call.pipeline = [rd.pipeline gmGfxPipelineState];
                        call.baked_pso_pm4 = &[rd.pipeline gmBakedPipelinePm4];
                    }
                }

                /* Optional Object/Task stage user SGPRs (s[0:1] stage table, s[2:3] tier2 heap,
                 * s[4:5] task_ring_offsets = ring_offsets_bo + 16, s[6:7] num_work_groups VA,
                 * s[8] task_ring_entry HW-written, s[9] draw_id). */
                if (call.has_task_shader && rd.meshPipeline) {
                    if (!core->gfxRunner->ensure_task_rings(
                            [rd.meshPipeline gmPayloadMemoryLength], err)) {
                        cleanupTables();
                        return gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"task ring alloc failed: %s", err.c_str()]);
                    }
                    uint64_t objStVA = zeroPageVA;
                    if ([rd.meshPipeline gmObjectUsesStageTable]) {
                        gm::native::NativeBo oStBo = {};
                        if (!core->gfxRunner->alloc_buffer(kStageTableAllocBytes, gm::native::StorageMode::Shared, oStBo, err) ||
                            !oStBo.cpu) {
                            cleanupTables();
                            return gm::native::mtl::make_native_objc_error(
                                4, [NSString stringWithFormat:@"Object stage table alloc failed: %s", err.c_str()]);
                        }
                        populate_stage_table(static_cast<uint8_t *>(oStBo.cpu), zeroPageVA,
                                             rd.objBufVAs, rd.objBufLens, rd.objTextures, rd.objSamplers);
                        [rd.meshPipeline gmWriteObjectInlineSamplers:oStBo.cpu];
                        objStVA = oStBo.gpu_va;
                        tempStageTables.push_back(oStBo);
                    }
                    uint64_t nwgVA = zeroPageVA;
                    if (call.kind == gm::native::NativeGfxDrawKind::MeshDirect) {
                        gm::native::NativeBo nwgBo = {};
                        if (!core->gfxRunner->alloc_buffer(16ull, gm::native::StorageMode::Shared, nwgBo, err) ||
                            !nwgBo.cpu) {
                            cleanupTables();
                            return gm::native::mtl::make_native_objc_error(
                                4, [NSString stringWithFormat:@"Object num_work_groups alloc failed: %s", err.c_str()]);
                        }
                        const uint32_t dims[4] = {
                            call.task_grid_dims[0], call.task_grid_dims[1], call.task_grid_dims[2], 0u
                        };
                        std::memcpy(nwgBo.cpu, dims, sizeof(dims));
                        nwgVA = nwgBo.gpu_va;
                        tempStageTables.push_back(nwgBo);
                    } else if (call.kind == gm::native::NativeGfxDrawKind::MeshIndirect) {
                        nwgVA = call.task_indirect_desc.indirect_data_va;
                    }
                    const uint64_t taskRingOffVA = core->gfxRunner->task_ring_offsets_va();
                    call.task_user_data = {
                        static_cast<uint32_t>(objStVA & 0xFFFFFFFFull),
                        static_cast<uint32_t>(objStVA >> 32),
                        0u, 0u,
                        static_cast<uint32_t>(taskRingOffVA & 0xFFFFFFFFull),
                        static_cast<uint32_t>(taskRingOffVA >> 32),
                        static_cast<uint32_t>(nwgVA & 0xFFFFFFFFull),
                        static_cast<uint32_t>(nwgVA >> 32),
                        0u,
                        static_cast<uint32_t>(di),
                    };
                }

                /* VS or Mesh user SGPRs (at SPI_SHADER_USER_DATA_GS_0). */
                uint64_t vsStVA = zeroPageVA;
                const BOOL usesGsSt = rd.meshPipeline
                                          ? [rd.meshPipeline gmMeshUsesStageTable]
                                          : [rd.pipeline gmVsUsesStageTable];
                if (usesGsSt) {
                    gm::native::NativeBo stBo = {};
                    if (!core->gfxRunner->alloc_buffer(kStageTableAllocBytes, gm::native::StorageMode::Shared, stBo, err) ||
                        !stBo.cpu) {
                        cleanupTables();
                        return gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"VS/Mesh stage table alloc failed: %s", err.c_str()]);
                    }
                    populate_stage_table(static_cast<uint8_t *>(stBo.cpu), zeroPageVA,
                                         rd.vsBufVAs, rd.vsBufLens, rd.vsTextures, rd.vsSamplers);
                    if (rd.meshPipeline) {
                        [rd.meshPipeline gmWriteInlineSamplers:stBo.cpu fragment:NO];
                    } else if (rd.pipeline) {
                        [rd.pipeline gmWriteInlineSamplers:stBo.cpu fragment:NO];
                    }
                    vsStVA = stBo.gpu_va;
                    tempStageTables.push_back(stBo);
                }
                call.gs_user_start = 0u;
                if (rd.meshPipeline) {
                    /* Exact GFX12 NGG mesh ABI (gm_mesa_gfx_mesh_tess.cpp:346-364):
                     * ud[0:1] stage_table_va, ud[2:3] tier2_heap_va, ud[4:5] num_work_groups,
                     * ud[6] draw_id, ud[7] task_ring_entry, ud[8] ngg_state. */
                    call.gs_user_data = {
                        static_cast<uint32_t>(vsStVA & 0xFFFFFFFFull),
                        static_cast<uint32_t>(vsStVA >> 32),
                        0u, 0u,
                        0u, 0u,
                        static_cast<uint32_t>(di),
                        0u,
                        0u,
                    };
                } else {
                    call.gs_user_data.push_back(static_cast<uint32_t>(vsStVA & 0xFFFFFFFFull));
                    call.gs_user_data.push_back(static_cast<uint32_t>(vsStVA >> 32));
                    call.gs_user_data.push_back(0u);
                    call.gs_user_data.push_back(0u);
                    call.gs_user_data.push_back(static_cast<uint32_t>(call.base_vertex));
                    call.gs_user_data.push_back(call.base_instance);
                    call.gs_user_data.push_back(static_cast<uint32_t>(di));
                    call.gs_user_data.push_back(0u);
                    const uint8_t vsInCnt = [rd.pipeline gmVsInlineCount];
                    for (uint8_t k = 0; k < vsInCnt; ++k) {
                        const uint8_t slot = [rd.pipeline gmVsInlineSlot:k];
                        const uint64_t va = (slot < gm::native::mtl::kMaxBufferBindings && rd.vsBufVAs[slot])
                                                ? rd.vsBufVAs[slot]
                                                : zeroPageVA;
                        call.gs_user_data.push_back(static_cast<uint32_t>(va & 0xFFFFFFFFull));
                        call.gs_user_data.push_back(static_cast<uint32_t>(va >> 32));
                    }
                }

                /* FS user SGPRs (skip for depth-only draws with no PS). */
                const BOOL hasFs = rd.meshPipeline
                                       ? [rd.meshPipeline gmHasFragmentStage]
                                       : [rd.pipeline gmHasFragmentStage];
                if (hasFs) {
                    uint64_t fsStVA = zeroPageVA;
                    const BOOL fsUsesSt = rd.meshPipeline
                                              ? [rd.meshPipeline gmFsUsesStageTable]
                                              : [rd.pipeline gmFsUsesStageTable];
                    if (fsUsesSt) {
                        gm::native::NativeBo stBo = {};
                        if (!core->gfxRunner->alloc_buffer(kStageTableAllocBytes, gm::native::StorageMode::Shared, stBo, err) ||
                            !stBo.cpu) {
                            cleanupTables();
                            return gm::native::mtl::make_native_objc_error(
                                4, [NSString stringWithFormat:@"FS stage table alloc failed: %s", err.c_str()]);
                        }
                        populate_stage_table(static_cast<uint8_t *>(stBo.cpu), zeroPageVA,
                                             rd.fsBufVAs, rd.fsBufLens, rd.fsTextures, rd.fsSamplers);
                        if (rd.meshPipeline) {
                            [rd.meshPipeline gmWriteInlineSamplers:stBo.cpu fragment:YES];
                        } else if (rd.pipeline) {
                            [rd.pipeline gmWriteInlineSamplers:stBo.cpu fragment:YES];
                        }
                        fsStVA = stBo.gpu_va;
                        tempStageTables.push_back(stBo);
                    }
                    call.ps_user_start = 0u;
                    call.ps_user_data.push_back(static_cast<uint32_t>(fsStVA & 0xFFFFFFFFull));
                    call.ps_user_data.push_back(static_cast<uint32_t>(fsStVA >> 32));
                    call.ps_user_data.push_back(0u);
                    call.ps_user_data.push_back(0u);
                    const uint8_t fsInCnt = rd.meshPipeline
                                                ? [rd.meshPipeline gmFsInlineCount]
                                                : [rd.pipeline gmFsInlineCount];
                    for (uint8_t k = 0; k < fsInCnt; ++k) {
                        const uint8_t slot = rd.meshPipeline
                                                 ? [rd.meshPipeline gmFsInlineSlot:k]
                                                 : [rd.pipeline gmFsInlineSlot:k];
                        const uint64_t va = (slot < gm::native::mtl::kMaxBufferBindings && rd.fsBufVAs[slot])
                                                ? rd.fsBufVAs[slot]
                                                : zeroPageVA;
                        call.ps_user_data.push_back(static_cast<uint32_t>(va & 0xFFFFFFFFull));
                        call.ps_user_data.push_back(static_cast<uint32_t>(va >> 32));
                    }
                }

                spec.draws.push_back(std::move(call));
            }

            __atomic_thread_fence(__ATOMIC_RELEASE);
            const gm::native::NativeGfxSubmitResult res = core->gfxRunner->run_render_pass(spec);
            cleanupTables();
            if (!res.ok) {
                return gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"GFX12 render pass failed: %s", res.error.c_str()]);
            }
        }

        /* 4. Real MSAA resolve passes (2x/4x/8x -> 1x resolveTexture via GFX12 txf_ms meta shader). */
        if (anyResolve) {
            for (const auto &ct : colors) {
                if (!ct.enabled || !ct.needsResolve || !ct.texture || !ct.resolveTexture) continue;
                const auto cfmt = static_cast<GmColorAttachmentFormat>(
                    gm::native::mtl::mtl_format_to_color_attachment_fmt(
                        static_cast<uint32_t>(ct.resolveTexture.pixelFormat)));
                const auto *resMeta = get_resolve_meta_pipeline(
                    *core, gfxFamily, targetSamples, cfmt, err);
                if (!resMeta || !resMeta->valid) {
                    return gm::native::mtl::make_native_objc_error(
                        3, [NSString stringWithFormat:@"MSAA resolve compile failed: %s", err.c_str()]);
                }

                gm::native::NativeBo rStBo = {};
                if (!core->gfxRunner->alloc_buffer(kStageTableAllocBytes, gm::native::StorageMode::Shared, rStBo, err) ||
                    !rStBo.cpu) {
                    return gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"MSAA resolve stage table alloc failed: %s", err.c_str()]);
                }
                uint64_t bvas[gm::native::mtl::kMaxBufferBindings] = {};
                uint32_t blens[gm::native::mtl::kMaxBufferBindings] = {};
                populate_stage_table(static_cast<uint8_t *>(rStBo.cpu), zeroPageVA,
                                     bvas, blens, {{0u, ct.texture}}, {});

                const auto &rsl = [ct.resolveTexture gmSurfaceLayout];
                gm::native::NativeGfxRenderPassSpec rspec;
                rspec.screen_scissor = {0u, 0u, targetW, targetH};
                rspec.initial_viewport = {0.0f, 0.0f, static_cast<float>(targetW), static_cast<float>(targetH), 0.0f, 1.0f, true};
                rspec.initial_scissor = {0u, 0u, targetW, targetH};
                rspec.initial_raster = gm_native_gfx_default_metal_raster_state();
                rspec.initial_depth_stencil = default_depth_stencil_state();
                rspec.initial_pipeline = meta_to_gfx_pso(*resMeta);
                rspec.emit_preamble = true;
                rspec.emit_host_end_barrier = true;

                rspec.color_targets.resize(1);
                auto &rt = rspec.color_targets[0];
                rt.enabled = true;
                rt.gpu_va = [ct.resolveTexture gmBaseGpuVA];
                rt.format = gm::native::mtl::mtl_format_to_gfx_format(
                    static_cast<uint32_t>(ct.resolveTexture.pixelFormat));
                rt.width = targetW;
                rt.height = targetH;
                rt.depth = 1u;
                rt.mip_level = static_cast<uint32_t>(ct.resolveLevel);
                rt.max_mip = static_cast<uint32_t>(ct.resolveTexture.mipmapLevelCount > 0 ? ct.resolveTexture.mipmapLevelCount - 1 : 0);
                rt.slice_start = static_cast<uint32_t>(ct.resolveSlice);
                rt.slice_max = static_cast<uint32_t>(ct.resolveSlice);
                rt.sample_count = 1u;
                rt.swizzle_mode = rsl.valid ? rsl.swizzle_mode : ([ct.resolveTexture gmIsLinear] ? 0u : 3u);
                rt.tile_swizzle = rsl.valid ? rsl.tile_swizzle : 0u;
                rt.dcc_enable = (![ct.resolveTexture gmIsLinear] && rsl.valid && rsl.gfx12_dcc_enabled);
                rt.has_dcc_max_compressed_block_size = rt.dcc_enable;
                rt.dcc_max_compressed_block_size = rsl.dcc_max_compressed_block_size;
                rt.blend = {false, 1, 0, 0, 1, 0, 0, 0xFu};

                gm::native::NativeGfxDrawCall rdraw;
                rdraw.kind = gm::native::NativeGfxDrawKind::Auto;
                rdraw.prim_type = GM_NATIVE_PRIM_TRILIST;
                rdraw.vertex_count = 3u;
                rdraw.instance_count = 1u;
                rdraw.gs_user_data = {static_cast<uint32_t>(zeroPageVA & 0xFFFFFFFFull),
                                      static_cast<uint32_t>(zeroPageVA >> 32), 0u, 0u, 0u, 0u, 0u, 0u};
                rdraw.ps_user_data = {static_cast<uint32_t>(rStBo.gpu_va & 0xFFFFFFFFull),
                                      static_cast<uint32_t>(rStBo.gpu_va >> 32), 0u, 0u};
                rspec.draws.push_back(std::move(rdraw));

                __atomic_thread_fence(__ATOMIC_RELEASE);
                const auto rres = core->gfxRunner->run_render_pass(rspec);
                core->gfxRunner->free_buffer(rStBo);
                if (!rres.ok) {
                    return gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"GFX12 MSAA resolve failed: %s", rres.error.c_str()]);
                }
            }
        }

        /* 5. Sync IOSurface-backed render targets and resolve targets back to host. */
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        for (const auto &ct : colors) {
            if (ct.enabled && ct.texture && [ct.texture gmHasIoSurface]) {
                [ct.texture gmSyncToIoSurfaceWithError:nil];
            }
            if (ct.enabled && ct.needsResolve && ct.resolveTexture && [ct.resolveTexture gmHasIoSurface]) {
                [ct.resolveTexture gmSyncToIoSurfaceWithError:nil];
            }
        }
        return nil;
    }];

    for (const auto &s : endSamples) {
        [_cmdBuf gmAppendSampleTimestamp:s.sampleBuffer
                             sampleIndex:s.sampleIndex
                                dstGpuVA:s.dstGpuVA
                                   invL2:NO];
    }

    for (const auto &uf : updateFences) {
        [_cmdBuf gmAppendSignalFence:uf.first generation:uf.second];
    }

    [_cmdBuf gmEndActiveEncoder:self];
}

- (GarnetNativeTileEncoderState *)gmEnsureTileState {
    if (!_tileState) {
        _tileState = [[GarnetNativeTileEncoderState alloc] initWithCommandBuffer:_cmdBuf device:_device];
    }
    return _tileState;
}
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height {
    if (!_ended) [[self gmEnsureTileState] setImageblockWidth:width height:height];
}
- (void)setTileBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_ended) [[self gmEnsureTileState] setTileBuffer:buffer offset:offset atIndex:index];
}
- (void)setTileBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (!_ended) [[self gmEnsureTileState] setTileBytes:bytes length:length atIndex:index];
}
- (void)setTileTexture:(nullable id)texture atIndex:(NSUInteger)index {
    if (!_ended) [[self gmEnsureTileState] setTileTexture:texture atIndex:index];
}
- (void)setTileSamplerState:(nullable id)sampler atIndex:(NSUInteger)index {
    if (!_ended) [[self gmEnsureTileState] setTileSamplerState:sampler atIndex:index];
}
- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile {
    if (!_ended) [[self gmEnsureTileState] dispatchThreadsPerTile:threadsPerTile];
}
- (GarnetNativeCommandBuffer *)gmCommandBuffer { return _cmdBuf; }
- (BOOL)gmIsEnded { return _ended; }

@end
