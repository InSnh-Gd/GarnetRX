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
#import "gm_native_objc_ift.h"
#import "gm_native_objc_mesh.h"
#import "gm_native_objc_objects_internal.h"
#import "gm_native_objc_rt.h"
#import "gm_native_objc_sparse.h"
#import "gm_native_objc_tess.h"
#import "gm_native_objc_sync.h"
#import "gm_native_objc_tile.h"
#import "gm_native_objc_vft.h"
#import "gm_native_objc_render_encoder_internal.h"
#import "gm_native_objc_icb_render.h"

#include "gm_mesa_gfx_bridge.h"
#include "gm_native_mem.h"
#include "gm_native_ngg_cull.h"
#include "gm_native_mtl_heap_sync_state.h"
#include "gm_native_render_arena.h"
#include "gm_native_rt_accel_pure.h"
#include "gm_native_rt_cm_pure.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <vector>

namespace {

using gm::native::render_detail::get_occlusion_resolve_kernel;
using gm::native::render_detail::status_code;
using gm::native::render_detail::texture_total_slices;
using gm::native::render_detail::RecordedDraw;
using gm::native::render_detail::StageBufferBindings;
using gm::native::render_detail::StageBufferSlots;
using gm::native::render_detail::kNoStageBuffers;

static NSError *resolve_occlusion(GarnetNativeCommandBuffer *cmd,
                                  gm::native::mtl::GarnetDeviceCore &core,
                                  const gm::native::mtl::OcclusionQueryScratch &occ,
                                  GarnetNativeBuffer *results) {
    std::vector<gm::native::mtl::OcclusionResolveBatch> batches;
    std::string err;
    if (!gm::native::mtl::plan_occlusion_resolve_batches(occ.queries, occ.rbCount, batches, err))
        return gm::native::mtl::make_native_objc_error(5, [NSString stringWithUTF8String:err.c_str()]);
    for (const auto &b : batches) {
        gm::native::mtl::ComputeDispatchItem item;
        {
            std::lock_guard<std::mutex> lock(core.runnerMutex);
            const auto *kernel = get_occlusion_resolve_kernel(core, occ.family, occ.rbCount, b.boolean_mode, err);
            if (!kernel) return gm::native::mtl::make_native_objc_error(3, [NSString stringWithUTF8String:err.c_str()]);
            item.prebuiltKernel = *kernel;
        }
        const uint32_t params[4] = {b.query_count, b.dst_base_qword, b.src_base_qword, 0u};
        uint64_t paramsVA = 0ull;
        NSError *error = nil;
        if (![cmd gmAllocateTransientBytes:params length:sizeof(params) outGpuVA:paramsVA error:&error])
            return error ?: gm::native::mtl::make_native_objc_error(4, @"occlusion resolve allocation failed");
        item.hasPrebuiltKernel = true;
        item.local[0] = 64u;
        item.groups[0] = (b.query_count + 63u) / 64u;
        item.bufferVAs = {occ.va, [results gmBaseGpuVA], paramsVA};
        item.bufferAccessFlags = {GM_NATIVE_HAZARD_ACCESS_READ, GM_NATIVE_HAZARD_ACCESS_WRITE,
                                  GM_NATIVE_HAZARD_ACCESS_READ};
        item.retainedBuffers = {results};
        [cmd gmAppendComputeDispatch:std::move(item)];
    }
    return nil;
}

static void resolve_occlusion_after_submit(
    GarnetNativeCommandBuffer *cmd,
    gm::native::mtl::GarnetDeviceCore &core,
    const gm::native::mtl::OcclusionQueryScratch &occ,
    GarnetNativeBuffer *results) {
    if (NSError *failure = resolve_occlusion(cmd, core, occ, results)) {
        [cmd gmRecordEncodeError:failure];
    }
}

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

@implementation GarnetNativeRenderCommandEncoder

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
    _rtArrayLen = static_cast<uint32_t>(rpd.renderTargetArrayLength);
    gm::native::mtl::RenderPassTargetCheck check;
    check.color_count = gm::native::mtl::kGfx12MaxColorTargets;
    check.area_w = static_cast<uint32_t>(std::min<NSUInteger>(rpd.renderTargetWidth, UINT32_MAX));
    check.area_h = static_cast<uint32_t>(std::min<NSUInteger>(rpd.renderTargetHeight, UINT32_MAX));
    check.default_samples = static_cast<uint32_t>(std::min<NSUInteger>(rpd.defaultRasterSampleCount, UINT32_MAX));
    _areaLimited = check.area_w != 0u || check.area_h != 0u;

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
            const SEL yInvert = NSSelectorFromString(@"yInvert"); /* Set by OpenGL */
            _colorResolveYInvert[i] = [ca respondsToSelector:yInvert] && ((BOOL (*)(id, SEL))objc_msgSend)(ca, yInvert);
            rvi.drawn = _colorResolveYInvert[i];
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
        _depthSlice = static_cast<uint32_t>(rpd.depthAttachment.slice);
        _depthLevel = static_cast<uint32_t>(rpd.depthAttachment.level);
        _depthLoad = rpd.depthAttachment.loadAction;
        _depthStore = rpd.depthAttachment.storeAction;
        _clearDepth = rpd.depthAttachment.clearDepth;
        check.has_depth = true;
        check.depth_w = static_cast<uint32_t>(std::max<NSUInteger>(1, dt.width >> _depthLevel));
        check.depth_h = static_cast<uint32_t>(std::max<NSUInteger>(1, dt.height >> _depthLevel));
        check.depth_samples = static_cast<uint32_t>(dt.sampleCount);
    }
    if (rpd.stencilAttachment.texture) {
        _stencilSlice = static_cast<uint32_t>(rpd.stencilAttachment.slice);
        _stencilLevel = static_cast<uint32_t>(rpd.stencilAttachment.level);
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
        if (!gm::native::render_detail::depth_stencil_share_layout(_depthTex, _depthLevel, stTex, _stencilLevel)) {
            if (error) *error = gm::native::mtl::make_native_objc_error(
                5, @"separate depth and stencil targets need the same size, level count, level and sample count");
            return nil;
        }
        _stencilTex = stTex;
        if (!check.has_depth) {
            check.has_depth = true;
            check.depth_w = static_cast<uint32_t>(std::max<NSUInteger>(1, stTex.width >> _stencilLevel));
            check.depth_h = static_cast<uint32_t>(std::max<NSUInteger>(1, stTex.height >> _stencilLevel));
            check.depth_samples = static_cast<uint32_t>(stTex.sampleCount);
        }
    }

    auto captureResolve = [&](MTLRenderPassAttachmentDescriptor *a, NSUInteger filter,
                              gm::native::render_detail::RecordedResolve &out) {
        if (!a.texture || !a.resolveTexture) return true;
        if (![a.resolveTexture isKindOfClass:GarnetNativeTexture.class]) return false;
        out.texture = static_cast<GarnetNativeTexture *>(a.resolveTexture);
        out.level = a.resolveLevel;
        out.slice = a.resolveSlice;
        out.filter = filter;
        return true;
    };
    if (!captureResolve(rpd.depthAttachment, rpd.depthAttachment.depthResolveFilter, _depthResolve) ||
        !captureResolve(rpd.stencilAttachment, rpd.stencilAttachment.stencilResolveFilter,
                        _stencilResolve)) {
        if (error) *error = gm::native::mtl::make_native_objc_error(
            5, @"resolveTexture must be a GarnetNativeTexture");
        return nil;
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

    if (!gm::native::render_detail::read_sample_positions(rpd, _targetSamples, _samplePositions)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithFormat:@"the render pass needs %u sample positions, each in [0, 1)",
                                              _targetSamples]);
        }
        return nil;
    }

    std::vector<gm::native::mtl::PassSampleRequest> startSamples;
    std::vector<gm::native::mtl::PassSampleRequest> endSamples;
    if (!gm::native::mtl::extract_pass_sample_attachments(
            rpd, device, startSamples, endSamples, error)) {
        return nil;
    }

    GarnetNativeBuffer *visBuf = nil;
    if (rpd.visibilityResultBuffer) {
        if (![rpd.visibilityResultBuffer isKindOfClass:[GarnetNativeBuffer class]] ||
            [(GarnetNativeBuffer *)rpd.visibilityResultBuffer device] != device) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"visibilityResultBuffer must be a same-device GarnetNativeBuffer");
            }
            return nil;
        }
        visBuf = static_cast<GarnetNativeBuffer *>(rpd.visibilityResultBuffer);
        [cmdBuf gmRetainInFlight:visBuf];
    }

    /* The app keeps a usable encoder; the command buffer fails and nothing of this pass is submitted. */
    bool readOnlyTarget = [visBuf gmIsReadOnly] || [_depthTex gmIsReadOnly] || [_stencilTex gmIsReadOnly];
    for (const auto &c : _colors)
        readOnlyTarget = readOnlyTarget || [c.texture gmIsReadOnly] || [c.resolveTexture gmIsReadOnly];
    if (readOnlyTarget)
        [cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"render pass writes read-only memory")];

    _cmdBuf = cmdBuf;
    _core = [cmdBuf gmCore];
    _device = device;
    _viewport = {0.0f, 0.0f, static_cast<float>(_targetW), static_cast<float>(_targetH), 0.0f, 1.0f, true};
    _viewports[0] = _viewport;
    _viewportCount = 1u;
    _scissor = {0u, 0u, _targetW, _targetH};
    _scissors[0] = _scissor;
    _scissorCount = 1u;
    _ampCount = 1u;
    std::memset(_ampMappings, 0, sizeof(_ampMappings));
    _vsRtSidecarOwner = -1;
    _fsRtSidecarOwner = -1;
    _objRtSidecarOwner = -1;
    _raster = gm_native_gfx_default_metal_raster_state();
    _depthStencil = default_depth_stencil_state();
    _hasBlendConst = false;
    _vsBindVer = 1ull;
    _fsBindVer = 1ull;
    _objBindVer = 1ull;
    if (_core) _pools = std::static_pointer_cast<RenderEncoderPools>(_core->take_recycled_render_pools());
    if (!_pools) {
        _pools = std::make_shared<RenderEncoderPools>();
    }
    _pools->clear_keep_capacity();
    _vsBuffers = _pools->vsBufSlots.slots;
    _fsBuffers = _pools->fsBufSlots.slots;
    _objBuffers = _pools->objBufSlots.slots;
    _startSampleTimestamps = std::move(startSamples);
    _endSampleTimestamps = std::move(endSamples);
    _visResultBuffer = visBuf;
    _occQueryActive = false;
    _occCurrentQueryIdx = 0u;
    _occCurrentEmittedBegin = false;
    _ended = NO;
    _cachedDepthBiasUnorm16 = (_depthTex && _depthTex.pixelFormat == MTLPixelFormatDepth16Unorm);
    if (rpd.tileWidth && rpd.tileHeight) [[self gmEnsureTileState] setImageblockWidth:rpd.tileWidth height:rpd.tileHeight];
    return self;
}

- (void)dealloc {
    if (_pools && _core) {
        _pools->clear_keep_capacity();
        _core->recycle_render_pools(std::move(_pools));
    }
}

- (void)gmRefreshPipelineSnapshot {
    if (_pipeline) {
        _cachedPsoState = [_pipeline gmGfxPipelineState];
        _cachedPsoValid = true;
        _cachedPsoRasterDiscard = ![_pipeline gmRasterizationEnabled];
        _cachedPsoAlphaToCoverage = [_pipeline gmAlphaToCoverage] ? true : false;
        _cachedPsoAlphaToOne = [_pipeline gmAlphaToOne] ? true : false;
    } else if (_meshPipeline) {
        _cachedPsoState = [_meshPipeline gmGfxPipelineState];
        _cachedPsoValid = true;
        _cachedPsoRasterDiscard = false;
        _cachedPsoAlphaToCoverage = [_meshPipeline gmAlphaToCoverage] ? true : false;
        _cachedPsoAlphaToOne = [_meshPipeline gmAlphaToOne] ? true : false;
    } else {
        _cachedPsoValid = false;
        _cachedPsoRasterDiscard = false;
        _cachedPsoAlphaToCoverage = false;
        _cachedPsoAlphaToOne = false;
    }
}

- (void)gmUpdateStageBufMask:(StageBindSlot *)table index:(NSUInteger)index {
    const bool active = (table[index].effectiveVA != 0ull || table[index].buffer != nil);
    const uint32_t bit = 1u << static_cast<uint32_t>(index);
    const auto update = [&](uint32_t &mask, StageBufferSlots &stage) {
        if (active) mask |= bit;
        else mask &= ~bit;
        stage.touched |= bit;
    };
    if (table == _vsBuffers) update(_vsBufMask, _pools->vsBufSlots);
    else if (table == _fsBuffers) update(_fsBufMask, _pools->fsBufSlots);
    else if (table == _objBuffers) update(_objBufMask, _pools->objBufSlots);
}

- (void)setRenderPipelineState:(id)pipelineState {
    if (_ended) return;
    if ([pipelineState isKindOfClass:[GarnetNativeTileRenderPipelineState class]]) {
        _pipeline = nil;
        _meshPipeline = nil;
        [self gmRefreshPipelineSnapshot];
        [[self gmEnsureTileState] setTilePipelineState:static_cast<GarnetNativeTileRenderPipelineState *>(pipelineState)];
        return;
    }
    if ([pipelineState isKindOfClass:[GarnetNativeMeshRenderPipelineState class]]) {
        _pipeline = nil;
        if (_tileState) [_tileState setTilePipelineState:nil];
        _meshPipeline = static_cast<GarnetNativeMeshRenderPipelineState *>(pipelineState);
        [self gmRefreshPipelineSnapshot];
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
    [self gmRefreshPipelineSnapshot];
}

- (uint32_t)gmMaxAmplificationRtSlices {
    uint32_t minSlices = UINT32_MAX;
    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
        if (!_colors[i].enabled || !_colors[i].texture) continue;
        const uint32_t total = texture_total_slices(_colors[i].texture);
        const uint32_t base = static_cast<uint32_t>(_colors[i].slice);
        const uint32_t rem = (base < total) ? (total - base) : 0u;
        minSlices = std::min(minSlices, rem);
    }
    if (_depthTex) {
        const uint32_t total = texture_total_slices(_depthTex);
        const uint32_t rem = (_depthSlice < total) ? (total - _depthSlice) : 0u;
        minSlices = std::min(minSlices, rem);
    }
    if (_stencilTex && _stencilTex != _depthTex) {
        const uint32_t total = texture_total_slices(_stencilTex);
        const uint32_t rem = (_stencilSlice < total) ? (total - _stencilSlice) : 0u;
        minSlices = std::min(minSlices, rem);
    }
    return (minSlices == UINT32_MAX) ? 1u : minSlices;
}

- (BOOL)gmValidateAmpForCurrentDraw {
    return [self gmValidateAmpWithPipelineMax:_meshPipeline ? [_meshPipeline gmMaxVertexAmplificationCount]
                                              : _pipeline   ? [_pipeline gmMaxVertexAmplificationCount]
                                                            : 1u];
}

- (BOOL)gmValidateAmpWithPipelineMax:(uint32_t)psoMax {
    const uint32_t devMax = gm::native::mtl::native_vertex_amp_max_count();
    const uint32_t effMax = std::min(devMax, psoMax);
    std::string why;
    if (!gm::native::mtl::validate_vertex_amplification(
            _ampCount, effMax, _ampMappings, _viewportCount,
            [self gmMaxAmplificationRtSlices], why)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:why.c_str()])];
        return NO;
    }
    return YES;
}

- (void)setVertexAmplificationCount:(NSUInteger)count
                       viewMappings:(const MTLVertexAmplificationViewMapping * _Nullable)viewMappings {
    if (_ended) return;
    static_assert(sizeof(MTLVertexAmplificationViewMapping) ==
                      sizeof(gm::native::mtl::VertexAmpViewMapping),
                  "MTLVertexAmplificationViewMapping layout must match VertexAmpViewMapping");
    const uint32_t devMax = gm::native::mtl::native_vertex_amp_max_count();
    gm::native::mtl::VertexAmpViewMapping tmp[gm::native::mtl::kMaxVertexAmpCount] = {};
    const gm::native::mtl::VertexAmpViewMapping *mp = nullptr;
    if (viewMappings && count > 0u && count <= gm::native::mtl::kMaxVertexAmpCount) {
        for (NSUInteger i = 0u; i < count; ++i) {
            tmp[i].viewport_array_index_offset = viewMappings[i].viewportArrayIndexOffset;
            tmp[i].render_target_array_index_offset = viewMappings[i].renderTargetArrayIndexOffset;
        }
        mp = tmp;
    }
    /* Validate device ceiling + absolute viewport/slice limits here so setter order
     * relative to setRenderPipelineState:/setViewports:count: does not matter; full
     * PSO + bound-viewport validation executes at every draw call. */
    std::string why;
    const uint32_t maxSlices = [self gmMaxAmplificationRtSlices];
    if (!gm::native::mtl::validate_vertex_amplification(
            static_cast<uint64_t>(count), devMax, mp,
            gm::native::mtl::kMaxRenderViewports, maxSlices, why)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:why.c_str()])];
        return;
    }
    _ampCount = static_cast<uint32_t>(count);
    std::memset(_ampMappings, 0, sizeof(_ampMappings));
    if (mp) {
        std::memcpy(_ampMappings, mp, _ampCount * sizeof(_ampMappings[0]));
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
    _viewports[0] = vp;
    _viewportCount = 1u;
}

- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count {
    if (_ended) return;
    if (!viewports || count == 0u) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setViewports:count: requires non-null viewports and count >= 1")];
        return;
    }
    if (count > gm::native::mtl::kMaxRenderViewports) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setViewports:count: exceeds max 16 viewports")];
        return;
    }
    for (NSUInteger i = 0u; i < count; ++i) {
        gm::native::mtl::ViewportInput in{
            viewports[i].originX, viewports[i].originY, viewports[i].width, viewports[i].height,
            viewports[i].znear, viewports[i].zfar
        };
        gm_native_gfx_viewport_t vp;
        std::string err;
        const auto st = gm::native::mtl::validate_viewport(in, true, vp, err);
        if (st != gm::native::mtl::MtlStatus::Ok) {
            [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                status_code(st), [NSString stringWithUTF8String:err.c_str()])];
            return;
        }
        _viewports[i] = vp;
    }
    _viewport = _viewports[0];
    _viewportCount = static_cast<uint32_t>(count);
}

- (void)setScissorRect:(MTLScissorRect)rect {
    if (_ended) return;
    _scissor = gm::native::mtl::clamp_scissor_rect(rect.x, rect.y, rect.width, rect.height, _targetW, _targetH);
    _scissors[0] = _scissor;
    _scissorCount = 1u;
}

- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count {
    if (_ended) return;
    if (!rects || count == 0u) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setScissorRects:count: requires non-null scissor rects and count >= 1")];
        return;
    }
    if (count > gm::native::mtl::kMaxRenderViewports) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setScissorRects:count: exceeds max 16 scissor rects")];
        return;
    }
    for (NSUInteger i = 0u; i < count; ++i) {
        _scissors[i] = gm::native::mtl::clamp_scissor_rect(
            rects[i].x, rects[i].y, rects[i].width, rects[i].height, _targetW, _targetH);
    }
    _scissor = _scissors[0];
    _scissorCount = static_cast<uint32_t>(count);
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
    if (depthStencilState && ![depthStencilState isKindOfClass:[GarnetNativeDepthStencilState class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setDepthStencilState requires GarnetNativeDepthStencilState")];
        return;
    }
    /* The reference values belong to the encoder, not to the state object. */
    const uint8_t front = _depthStencil.front_stencil.ref_value, back = _depthStencil.back_stencil.ref_value;
    _depthStencil = depthStencilState ? [static_cast<GarnetNativeDepthStencilState *>(depthStencilState) gmState]
                                      : default_depth_stencil_state();
    _depthStencil.front_stencil.ref_value = front;
    _depthStencil.back_stencil.ref_value = back;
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

- (int32_t *)gmRtSidecarOwnerForTable:(StageBindSlot *)table {
    if (table == _vsBuffers) return &_vsRtSidecarOwner;
    if (table == _fsBuffers) return &_fsRtSidecarOwner;
    if (table == _objBuffers) return &_objRtSidecarOwner;
    return nullptr;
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
    /* The caller holds the buffer; a retain here contends with the threads that retire passes. */
    __unsafe_unretained GarnetNativeBuffer *gbuf = static_cast<GarnetNativeBuffer *>(buffer);
    uint64_t effVA = 0ull;
    std::string err;
    if (![self gmValidStageBufferIndex:index]) return;
    int32_t *scOwner = [self gmRtSidecarOwnerForTable:table];
    if (index == gm::native::rt::kNativeRtSidecarSlot && scOwner && *scOwner >= 0) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"RT sidecar slot 30 is reserved by the bound acceleration structure")];
        return;
    }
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
    [self gmUpdateStageBufMask:table index:index];
    if (table == _vsBuffers) ++_vsBindVer;
    else if (table == _fsBuffers) ++_fsBindVer;
    else if (table == _objBuffers) ++_objBindVer;
}

- (void)gmSetStageBytes:(StageBindSlot *)table
                  bytes:(const void *)bytes
                 length:(NSUInteger)length
                  index:(NSUInteger)index {
    if (_ended) return;
    std::string err;
    if (![self gmValidStageBufferIndex:index]) return;
    int32_t *scOwner = [self gmRtSidecarOwnerForTable:table];
    if (index == gm::native::rt::kNativeRtSidecarSlot && scOwner && *scOwner >= 0) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"RT sidecar slot 30 is reserved by the bound acceleration structure")];
        return;
    }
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
    [self gmUpdateStageBufMask:table index:index];
    if (table == _vsBuffers) ++_vsBindVer;
    else if (table == _fsBuffers) ++_fsBindVer;
    else if (table == _objBuffers) ++_objBindVer;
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
    _pools->vsBound.set(static_cast<GarnetNativeTexture *>(texture), index);
    ++_vsBindVer;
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
    _pools->vsBound.set(static_cast<GarnetNativeSamplerState *>(sampler), index);
    ++_vsBindVer;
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
    _pools->fsBound.set(static_cast<GarnetNativeTexture *>(texture), index);
    ++_fsBindVer;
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
    _pools->fsBound.set(static_cast<GarnetNativeSamplerState *>(sampler), index);
    ++_fsBindVer;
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
    [self gmUpdateStageBufMask:table index:index];
    if (table == _vsBuffers) ++_vsBindVer;
    else if (table == _fsBuffers) ++_fsBindVer;
    else if (table == _objBuffers) ++_objBindVer;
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

- (void)gmSetStageIft:(StageBindSlot *)table
                table:(nullable id)iftObj
                index:(NSUInteger)index {
    if (_ended) return;
    if (![self gmValidStageBufferIndex:index]) return;
    if (iftObj != nil &&
        (![iftObj isKindOfClass:[GarnetNativeIntersectionFunctionTable class]] ||
         [(GarnetNativeIntersectionFunctionTable *)iftObj device] != _device)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid intersection function table or device")];
        return;
    }
    auto *ift = static_cast<GarnetNativeIntersectionFunctionTable *>(iftObj);
    uint64_t outVA = 0ull;
    uint64_t outLen = 0ull;
    if (!gm::native::vft::validate_vft_bind_slot(
            ift ? [ift gmBaseGpuVA] : 0ull,
            ift ? [ift gmByteSize] : 0ull,
            static_cast<uint32_t>(index),
            static_cast<uint32_t>(gm::native::mtl::kMaxBufferBindings),
            outVA,
            outLen)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid intersection function table VA, size, or slot")];
        return;
    }
    auto &slot = table[index];
    slot.buffer = nil;
    slot.baseVA = outVA;
    slot.effectiveVA = outVA;
    slot.length = outLen;
    slot.isTransient = false;
    [self gmUpdateStageBufMask:table index:index];
    if (table == _vsBuffers) ++_vsBindVer;
    else if (table == _fsBuffers) ++_fsBindVer;
    else if (table == _objBuffers) ++_objBindVer;
    if (ift) {
        [_cmdBuf gmRetainInFlight:ift];
    }
}
- (void)setVertexIntersectionFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)bufferIndex {
    [self gmSetStageIft:_vsBuffers table:table index:bufferIndex];
}
- (void)setVertexIntersectionFunctionTables:(const id _Nullable __unsafe_unretained * _Nullable)tables
                            withBufferRange:(NSRange)range {
    if (_ended || !tables) return;
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setVertexIntersectionFunctionTable:tables[i] atBufferIndex:(range.location + i)];
    }
}
- (void)setFragmentIntersectionFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)bufferIndex {
    [self gmSetStageIft:_fsBuffers table:table index:bufferIndex];
}
- (void)setFragmentIntersectionFunctionTables:(const id _Nullable __unsafe_unretained * _Nullable)tables
                              withBufferRange:(NSRange)range {
    if (_ended || !tables) return;
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentIntersectionFunctionTable:tables[i] atBufferIndex:(range.location + i)];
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
    [self gmUpdateStageBufMask:table index:index];
    constexpr uint32_t kScSlot = gm::native::rt::kNativeRtSidecarSlot;
    const uint64_t sidecarVA = as ? [as gmSidecarGpuVA] : 0ull;
    if (sidecarVA != 0ull && index == kScSlot) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"acceleration structure with sidecar cannot bind directly at slot 30")];
        return;
    }
    int32_t *scOwner = [self gmRtSidecarOwnerForTable:table];
    if (scOwner && *scOwner == static_cast<int32_t>(index) && sidecarVA == 0ull) {
        auto &sc = table[kScSlot];
        sc.buffer = nil;
        sc.baseVA = 0ull;
        sc.effectiveVA = 0ull;
        sc.length = 0ull;
        sc.isTransient = false;
        [self gmUpdateStageBufMask:table index:kScSlot];
        *scOwner = -1;
    } else if (sidecarVA != 0ull && scOwner) {
        if (*scOwner < 0 && table[kScSlot].effectiveVA != 0ull) {
            [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"RT sidecar slot 30 conflicts with existing buffer binding")];
            return;
        }
        if (*scOwner >= 0 && *scOwner != static_cast<int32_t>(index) &&
            table[kScSlot].effectiveVA != sidecarVA) {
            [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"RT sidecar slot 30 is already owned by another acceleration structure")];
            return;
        }
        auto &sc = table[kScSlot];
        sc.buffer = nil;
        sc.baseVA = sidecarVA;
        sc.effectiveVA = sidecarVA;
        sc.length = static_cast<uint64_t>([as gmSidecarSize]);
        sc.isTransient = false;
        [self gmUpdateStageBufMask:table index:kScSlot];
        *scOwner = static_cast<int32_t>(index);
    }
    if (table == _vsBuffers) ++_vsBindVer;
    else if (table == _fsBuffers) ++_fsBindVer;
    else if (table == _objBuffers) ++_objBindVer;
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
    } else if ([resource isKindOfClass:[GarnetNativeAccelerationStructure class]]) {
        ok = [(GarnetNativeAccelerationStructure *)resource device] == _device;
    }
    if (!ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"useResource requires a compatible device resource")];
        return;
    }
    if (_pools) {
        if ((usage & MTLResourceUsageWrite) != 0u) _pools->usesResourceWrites = true;
        if ([resource isKindOfClass:[GarnetNativeTexture class]]) _pools->usesUndeclaredTextures = true;
    }
    if ([resource isKindOfClass:[GarnetNativeBuffer class]] && _pools) {
        gm::native::render_detail::record_used_buffer(
            *_pools, (GarnetNativeBuffer *)resource, (usage & MTLResourceUsageWrite) != 0u);
    } else if ([resource isKindOfClass:[GarnetNativeTexture class]] && [(GarnetNativeTexture *)resource gmHasIoSurface]) {
        const bool isWrite = (usage & MTLResourceUsageWrite) != 0u;
        if (_pools) gm::native::render_detail::record_used_iosurface_texture(*_pools, (GarnetNativeTexture *)resource, isWrite);
        if (isWrite) [_cmdBuf gmMarkIoSurfaceWrite];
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
    _pools->objBound.set(static_cast<GarnetNativeTexture *>(texture), index);
    ++_objBindVer;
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
    _pools->objBound.set(static_cast<GarnetNativeSamplerState *>(sampler), index);
    ++_objBindVer;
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

/* The bound pipeline's variant for these draw sizes, with its dispatch plan; nil records the error. */
- (nullable GarnetNativeMeshRenderPipelineState *)gmPlanMeshDraw:(MTLSize)grid
                                                         objectThreads:(MTLSize)objectThreads
                                                           meshThreads:(MTLSize)meshThreads
                                                                  plan:(gm::native::MeshDispatchPlan &)plan {
    auto core = [_cmdBuf gmCore];
    if (!core || !core->gfxRunner) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            2, @"GFX runner unavailable for mesh draw")];
        return nil;
    }
    NSError *err = nil;
    GarnetNativeMeshRenderPipelineState *pso =
        [_meshPipeline gmPipelineForMeshThreads:meshThreads objectThreads:objectThreads
                         objectThreadgroupBytes:_objTgMemBytes error:&err];
    if (!pso) {
        [_cmdBuf gmRecordEncodeError:err];
        return nil;
    }
    const auto fill = [](uint32_t out[3], MTLSize size) {
        out[0] = static_cast<uint32_t>(std::max<NSUInteger>(size.width, 1));
        out[1] = static_cast<uint32_t>(std::max<NSUInteger>(size.height, 1));
        out[2] = static_cast<uint32_t>(std::max<NSUInteger>(size.depth, 1));
    };
    gm::native::MeshDispatchPlanRequest req{};
    req.has_object_stage = [pso gmHasObjectStage] == YES;
    if (req.has_object_stage) {
        fill(req.object_threads, objectThreads);
        req.payload_bytes = [pso gmPayloadMemoryLength];
    }
    fill(req.mesh_threads, meshThreads);
    fill(req.grid_dims, grid);
    req.max_output_vertices = [pso gmMaxOutputVertices];
    req.max_output_primitives = [pso gmMaxOutputPrimitives];
    req.mesh_lds_bytes = [pso gmMeshLdsBytes];
    req.topology = [pso gmOutputTopology];
    req.mesh_wave32 = true;
    req.mesh_requires_scratch_ring = [pso gmNeedsScratchRing] == YES;
    std::string perr;
    if (gm::native::plan_mesh_dispatch(&core->gfxRunner->gpu_profile(), req, plan, &perr) !=
        gm::native::MeshTessStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:perr.c_str()])];
        return nil;
    }
    return pso;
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
    if (![self gmValidateAmpForCurrentDraw]) return;
    if (threadgroupsPerGrid.width == 0 || threadgroupsPerGrid.height == 0 || threadgroupsPerGrid.depth == 0) {
        return;
    }
    gm::native::MeshDispatchPlan plan{};
    GarnetNativeMeshRenderPipelineState *pso = [self gmPlanMeshDraw:threadgroupsPerGrid
                                                      objectThreads:threadsPerObjectThreadgroup
                                                        meshThreads:threadsPerMeshThreadgroup
                                                               plan:plan];
    if (!pso) return;
    [self gmEnsureOcclusionBeginEmitted];
    _pools->draws.emplace_back();
    RecordedDraw &d = _pools->draws.back();
    d.retainedBuffers = _pools->bufPool.begin_slice();
    [self gmSnapshotDraw:d extraRetain:nil];
    d.meshPipeline = pso;
    d.call.kind = gm::native::NativeGfxDrawKind::MeshDirect;
    d.call.has_mesh_plan = true;
    d.call.special().mesh_plan = plan;
    if ([pso gmHasObjectStage]) {
        d.call.has_task_shader = true;
        d.call.special().task_shader = [pso gmTaskShaderState];
        d.call.special().task_grid_dims[0] = static_cast<uint32_t>(threadgroupsPerGrid.width);
        d.call.special().task_grid_dims[1] = static_cast<uint32_t>(threadgroupsPerGrid.height);
        d.call.special().task_grid_dims[2] = static_cast<uint32_t>(threadgroupsPerGrid.depth);
    }
    if ([pso gmHasPass1Pipeline]) {
        d.call.has_mesh_pass1_pipeline = true;
        d.call.special().mesh_pass1_pipeline = [pso gmPass1GfxPipelineState];
    }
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
    if (![self gmValidateAmpForCurrentDraw]) return;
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
    gm::native::MeshDispatchPlan plan{};
    GarnetNativeMeshRenderPipelineState *pso = [self gmPlanMeshDraw:MTLSizeMake(1, 1, 1)
                                                      objectThreads:threadsPerObjectThreadgroup
                                                        meshThreads:threadsPerMeshThreadgroup
                                                               plan:plan];
    if (!pso) return;
    uint64_t indVA = 0ull;
    uint32_t indDataOff = 0u;
    if (!gm::native::mesh::resolve_mesh_indirect_address(
            [gbuf gmBaseGpuVA], static_cast<uint64_t>(indirectBufferOffset), indVA, indDataOff)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"indirect mesh buffer address/offset overflow or misalignment")];
        return;
    }
    [self gmEnsureOcclusionBeginEmitted];
    _pools->draws.emplace_back();
    RecordedDraw &d = _pools->draws.back();
    d.retainedBuffers = _pools->bufPool.begin_slice();
    [self gmSnapshotDraw:d extraRetain:gbuf];
    d.meshPipeline = pso;
    d.call.kind = gm::native::NativeGfxDrawKind::MeshIndirect;
    d.call.has_mesh_plan = true;
    d.call.special().mesh_plan = plan;
    d.call.special().mesh_indirect_desc = {};
    d.call.special().mesh_indirect_desc.indirect_buffer_va = indVA;
    d.call.special().mesh_indirect_desc.data_offset = indDataOff;
    d.call.special().mesh_indirect_desc.draw_count = 1u;
    d.call.special().mesh_indirect_desc.stride_bytes = gm::native::mesh::kMeshIndirectArgsMinBytes;
    /* Keep XYZ_DIM disabled so indirect dispatch never overwrites ac.num_work_groups (ud[4:5])
     * or ac.draw_id (ud[6]) in the GFX12 NGG mesh user-SGPR layout. */
    d.call.special().mesh_indirect_desc.xyz_dim_user_sgpr = 0u;
    d.call.special().mesh_indirect_desc.disable_xyz_dim = true;
    if ([pso gmHasObjectStage]) {
        d.call.has_task_shader = true;
        d.call.special().task_shader = [pso gmTaskShaderState];
        d.call.special().task_indirect_desc = {};
        d.call.special().task_indirect_desc.indirect_data_va = indVA;
        d.call.special().task_indirect_desc.draw_count = 1u;
        d.call.special().task_indirect_desc.stride_bytes = gm::native::mesh::kMeshIndirectArgsMinBytes;
        d.call.special().task_indirect_desc.ring_entry_user_sgpr = gm::native::mesh::kTaskUserSgprRingEntry;
        d.call.special().task_indirect_desc.draw_id_user_sgpr = gm::native::mesh::kTaskUserSgprDrawId;
        d.call.special().task_indirect_desc.draw_id_enable = true;
        d.call.special().task_indirect_desc.xyz_dim_enable = false;
    }
    if ([pso gmHasPass1Pipeline]) {
        d.call.has_mesh_pass1_pipeline = true;
        d.call.special().mesh_pass1_pipeline = [pso gmPass1GfxPipelineState];
    }
}

- (void)gmSnapshotDraw:(RecordedDraw &)d extraRetain:(nullable GarnetNativeBuffer *)extraBuf {
    d.pipeline = _pipeline;
    d.meshPipeline = _meshPipeline;
    d.viewport = _viewport;
    d.scissor = _scissor;
    d.raster = _raster;
    if (_cachedPsoValid) {
        if (_pipeline) {
            d.raster.linked_vs_out_cntl = _cachedPsoState.pa_cl_vs_out_cntl;
            d.raster.point_sprite_enable = _cachedPsoState.fs_uses_point_coord;
            d.raster.vs_writes_point_size = _cachedPsoState.vs_writes_point_size;
            d.raster.rasterizer_discard = _cachedPsoRasterDiscard;
        } else if (_meshPipeline) {
            d.raster.linked_vs_out_cntl = _cachedPsoState.pa_cl_vs_out_cntl;
            d.raster.point_sprite_enable = false;
            d.raster.vs_writes_point_size = false;
        }
    }
    d.raster.depth_bias_unorm16 = _cachedDepthBiasUnorm16;
    if (d.call.kind == gm::native::NativeGfxDrawKind::Indexed ||
        d.call.kind == gm::native::NativeGfxDrawKind::IndexedIndirect) {
        const bool strip = d.call.prim_type == GM_NATIVE_PRIM_LINESTRIP ||
                           d.call.prim_type == GM_NATIVE_PRIM_TRISTRIP;
        d.call.prim_restart = _restartOverride ? _restartEnabled : strip;
        d.call.prim_restart_index = _restartIndexOverride
            ? _restartIndex
            : ((d.call.index_type == GM_NATIVE_INDEX_TYPE_U16) ? 0xFFFFu : 0xFFFFFFFFu);
    }
    d.depthStencil = _depthStencil;
    if (_cachedPsoValid) { /* an indirect command buffer may bring its own */
        gm_native_gfx_ds_from_pipeline(&d.depthStencil, &_cachedPsoState);
        d.depthStencil.alpha_to_coverage = _cachedPsoAlphaToCoverage;
        d.depthStencil.alpha_to_one = _cachedPsoAlphaToOne;
    }
    d.depthStencil.depth_bounds_enable = _depthBoundsOn;
    d.depthStencil.depth_bounds_min = _depthBounds[0];
    d.depthStencil.depth_bounds_max = _depthBounds[1];
    if (_hasBlendConst) {
        std::memcpy(d.blendConstants, _blendConst, sizeof(_blendConst));
        d.hasBlendConstants = true;
    }
    d.ampCount = _ampCount ? _ampCount : 1u;
    d.colorMap = gm::native::kColorMapIdentity ^ _colorMapDelta;
    if (d.ampCount > 1u) {
        std::memcpy(d.ampMappings, _ampMappings, d.ampCount * sizeof(_ampMappings[0]));
    }
    if (d.ampCount > 1u || _viewportCount > 1u || _scissorCount > 1u) {
        d.extraViewports = _pools->vpPool.begin_slice();
        for (uint32_t vi = 0u; vi < _viewportCount; ++vi) {
            _pools->vpPool.push(_viewports[vi], d.extraViewports);
        }
        d.extraScissors = _pools->scPool.begin_slice();
        for (uint32_t si = 0u; si < _scissorCount; ++si) {
            _pools->scPool.push(_scissors[si], d.extraScissors);
        }
    }
    d.vsBindVer = _vsBindVer;
    d.fsBindVer = _fsBindVer;
    d.objBindVer = _objBindVer;
    const BOOL hasObj = (_meshPipeline && [_meshPipeline gmHasObjectStage]);
    if (extraBuf) {
        _pools->bufPool.push(extraBuf, d.retainedBuffers);
    }
    const auto recordBuffers = [&](StageBufferSlots &stage, uint32_t mask, uint32_t strideMask,
                                   uint64_t version) -> const StageBufferBindings * {
        for (uint32_t m = mask; m != 0u; m &= m - 1u) {
            const StageBindSlot &slot = stage.slots[__builtin_ctz(m)];
            if (slot.buffer) _pools->bufPool.push(slot.buffer, d.retainedBuffers);
        }
        if ((mask | strideMask) == 0u) return &kNoStageBuffers;
        if (stage.recorded && stage.recordedVer == version) return stage.recorded;
        StageBufferBindings &record = _pools->stageBufs.next();
        for (uint32_t m = mask; m != 0u; m &= m - 1u) {
            const uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
            record.vas[i] = stage.slots[i].effectiveVA;
            record.lens[i] = static_cast<uint32_t>(std::min<uint64_t>(stage.slots[i].length, UINT32_MAX));
        }
        for (uint32_t m = strideMask; m != 0u; m &= m - 1u) {
            const uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
            record.strides[i] = _vsStrides[i];
        }
        stage.recordedVer = version;
        stage.recorded = &record;
        return &record;
    };
    d.vsBufs = recordBuffers(_pools->vsBufSlots, _vsBufMask, _vsStrideMask, _vsBindVer);
    d.fsBufs = recordBuffers(_pools->fsBufSlots, _fsBufMask, 0u, _fsBindVer);
    if (hasObj) d.objBufs = recordBuffers(_pools->objBufSlots, _objBufMask, 0u, _objBindVer);
    auto copyTexMask = [&](const uint64_t mask[2],
                           GarnetNativeTexture * __strong const *arr,
                           gm::native::RenderSliceRange &dst) {
        dst = _pools->texPool.begin_slice();
        for (uint32_t w = 0u; w < 2u; ++w) {
            for (uint64_t m = mask[w]; m != 0ull; m &= m - 1ull) {
                const uint32_t i = (w << 6u) | static_cast<uint32_t>(__builtin_ctzll(m));
                if (arr[i]) _pools->texPool.push(std::make_pair(i, arr[i]), dst);
            }
        }
    };
    copyTexMask(_pools->vsBound.texMask, _pools->vsBound.textures, d.vsTextures);
    copyTexMask(_pools->fsBound.texMask, _pools->fsBound.textures, d.fsTextures);
    d.objTextures = _pools->texPool.begin_slice();
    if (hasObj) {
        copyTexMask(_pools->objBound.texMask, _pools->objBound.textures, d.objTextures);
    }
    auto copySampMask = [&](uint16_t mask,
                            GarnetNativeSamplerState * __strong const *arr,
                            gm::native::RenderSliceRange &dst) {
        dst = _pools->sampPool.begin_slice();
        for (uint32_t m = mask; m != 0u; m &= m - 1u) {
            const uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
            if (arr[i]) _pools->sampPool.push(std::make_pair(i, arr[i]), dst);
        }
    };
    copySampMask(_pools->vsBound.sampMask, _pools->vsBound.samplers, d.vsSamplers);
    copySampMask(_pools->fsBound.sampMask, _pools->fsBound.samplers, d.fsSamplers);
    d.objSamplers = _pools->sampPool.begin_slice();
    if (hasObj) {
        copySampMask(_pools->objBound.sampMask, _pools->objBound.samplers, d.objSamplers);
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
    if (![self gmValidateAmpForCurrentDraw]) return;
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

    [self gmEnsureOcclusionBeginEmitted];
    _pools->draws.emplace_back();
    RecordedDraw &d = _pools->draws.back();
    d.retainedBuffers = _pools->bufPool.begin_slice();
    d.call.kind = gm::native::NativeGfxDrawKind::Auto;
    d.call.prim_type = primGfx12;
    d.call.vertex_count = static_cast<uint32_t>(vertexCount);
    d.call.instance_count = static_cast<uint32_t>(instanceCount);
    d.call.base_vertex = static_cast<int32_t>(vertexStart);
    d.call.base_instance = static_cast<uint32_t>(baseInstance);
    [self gmSnapshotDraw:d extraRetain:nil];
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
    if (![self gmValidateAmpForCurrentDraw]) return;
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

    [self gmEnsureOcclusionBeginEmitted];
    _pools->draws.emplace_back();
    RecordedDraw &d = _pools->draws.back();
    d.retainedBuffers = _pools->bufPool.begin_slice();
    d.call.kind = gm::native::NativeGfxDrawKind::Indexed;
    d.call.prim_type = primGfx12;
    d.call.index_count = static_cast<uint32_t>(indexCount);
    d.call.index_type = idxGfx12;
    d.call.index_va = effIdxVA;
    d.call.max_index_count = maxIdx;
    d.call.instance_count = static_cast<uint32_t>(instanceCount);
    d.call.base_vertex = static_cast<int32_t>(baseVertex);
    d.call.base_instance = static_cast<uint32_t>(baseInstance);
    [self gmSnapshotDraw:d extraRetain:ib];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
        indirectBuffer:(id)indirectBuffer
  indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (_ended) return;
    if (!_pipeline) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"drawPrimitives:indirectBuffer: called without render pipeline state")];
        return;
    }
    if (![self gmValidateAmpForCurrentDraw]) return;
    if (!indirectBuffer || ![indirectBuffer isKindOfClass:[GarnetNativeBuffer class]] ||
        [(GarnetNativeBuffer *)indirectBuffer device] != _device) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawPrimitives:indirectBuffer: requires a valid same-device GarnetNativeBuffer")];
        return;
    }
    GarnetNativeBuffer *indBuf = static_cast<GarnetNativeBuffer *>(indirectBuffer);
    uint32_t primGfx12 = 0u;
    uint64_t effIndirectVA = 0ull;
    std::string err;
    const auto st = gm::native::mtl::validate_draw_indirect(
        static_cast<uint64_t>(primitiveType),
        [indBuf gmBaseGpuVA], static_cast<uint64_t>(indBuf.length),
        static_cast<uint64_t>(indirectBufferOffset),
        primGfx12, effIndirectVA, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }

    [self gmEnsureOcclusionBeginEmitted];
    _pools->draws.emplace_back();
    RecordedDraw &d = _pools->draws.back();
    d.retainedBuffers = _pools->bufPool.begin_slice();
    d.call.kind = gm::native::NativeGfxDrawKind::Indirect;
    d.call.prim_type = primGfx12;
    d.call.indirect_va = effIndirectVA;
    d.call.base_vtx_sh_reg = GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 4u * 4u;
    d.call.base_inst_sh_reg = GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 5u * 4u;
    d.call.is_indirect_hazard = true;
    [self gmSnapshotDraw:d extraRetain:indBuf];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
               indirectBuffer:(id)indirectBuffer
         indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (_ended) return;
    if (!_pipeline) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"drawIndexedPrimitives:indirectBuffer: called without render pipeline state")];
        return;
    }
    if (![self gmValidateAmpForCurrentDraw]) return;
    if (!indexBuffer || ![indexBuffer isKindOfClass:[GarnetNativeBuffer class]] ||
        [(GarnetNativeBuffer *)indexBuffer device] != _device) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawIndexedPrimitives:indirectBuffer: requires a valid same-device indexBuffer")];
        return;
    }
    if (!indirectBuffer || ![indirectBuffer isKindOfClass:[GarnetNativeBuffer class]] ||
        [(GarnetNativeBuffer *)indirectBuffer device] != _device) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawIndexedPrimitives:indirectBuffer: requires a valid same-device indirectBuffer")];
        return;
    }
    GarnetNativeBuffer *idxBuf = static_cast<GarnetNativeBuffer *>(indexBuffer);
    GarnetNativeBuffer *indBuf = static_cast<GarnetNativeBuffer *>(indirectBuffer);
    uint32_t primGfx12 = 0u, idxGfx12 = 0u, maxIdx = 0u;
    uint64_t effIdxVA = 0ull, effIndirectVA = 0ull;
    std::string err;
    const auto st = gm::native::mtl::validate_draw_indexed_indirect(
        static_cast<uint64_t>(primitiveType), static_cast<uint64_t>(indexType),
        [idxBuf gmBaseGpuVA], static_cast<uint64_t>(idxBuf.length),
        static_cast<uint64_t>(indexBufferOffset),
        [indBuf gmBaseGpuVA], static_cast<uint64_t>(indBuf.length),
        static_cast<uint64_t>(indirectBufferOffset),
        primGfx12, idxGfx12, effIdxVA, maxIdx, effIndirectVA, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }

    [self gmEnsureOcclusionBeginEmitted];
    _pools->draws.emplace_back();
    RecordedDraw &d = _pools->draws.back();
    d.retainedBuffers = _pools->bufPool.begin_slice();
    d.call.kind = gm::native::NativeGfxDrawKind::IndexedIndirect;
    d.call.prim_type = primGfx12;
    d.call.index_type = idxGfx12;
    d.call.index_va = effIdxVA;
    d.call.max_index_count = maxIdx;
    d.call.indirect_va = effIndirectVA;
    d.call.base_vtx_sh_reg = GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 4u * 4u;
    d.call.base_inst_sh_reg = GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 5u * 4u;
    d.call.is_indirect_hazard = true;
    [self gmSnapshotDraw:d extraRetain:indBuf];
    _pools->bufPool.push(idxBuf, d.retainedBuffers);
}

- (void)sampleCountersInBuffer:(id)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    if (_ended) {
        return;
    }
    if (!sampleBuffer || ![sampleBuffer isKindOfClass:[GarnetNativeCounterSampleBuffer class]] ||
        static_cast<GarnetNativeCounterSampleBuffer *>(sampleBuffer).device != _device) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"render sampleCountersInBuffer requires a valid same-device GarnetNativeCounterSampleBuffer")];
        return;
    }
    GarnetNativeCounterSampleBuffer *csb =
        static_cast<GarnetNativeCounterSampleBuffer *>(sampleBuffer);
    uint64_t dstVA = 0ull;
    NSError *err = nil;
    if (![csb gmValidateSampleIndex:sampleIndex outGpuVA:dstVA error:&err]) {
        [_cmdBuf gmRecordEncodeError:err ?: gm::native::mtl::make_native_objc_error(
            5, @"render sampleCountersInBuffer sampleIndex out of bounds")];
        return;
    }
    _pools->draws.emplace_back();
    RecordedDraw &d = _pools->draws.back();
    d.sampleBuffer = csb;
    d.sampleIndex = sampleIndex;
    d.call.kind = gm::native::NativeGfxDrawKind::TimestampSample;
    d.call.timestamp.dst_gpu_va = dstVA;
    d.call.timestamp.with_barrier = (barrier == YES);
    d.call.timestamp.inv_l2 = false;
    [_cmdBuf gmRetainInFlight:csb];
}

- (void)gmEnsureOcclusionBeginEmitted {
    if (!_occQueryActive || _occCurrentEmittedBegin || !_pools) {
        return;
    }
    _pools->draws.emplace_back();
    RecordedDraw &q = _pools->draws.back();
    q.occlusionQueryIndex = _occCurrentQueryIdx;
    q.call.kind = gm::native::NativeGfxDrawKind::OcclusionBegin;
    _occCurrentEmittedBegin = true;
}

- (void)gmCloseActiveOcclusionQuery {
    if (!_occQueryActive) {
        return;
    }
    if (_occCurrentEmittedBegin && _pools) {
        _pools->draws.emplace_back();
        RecordedDraw &q = _pools->draws.back();
        q.occlusionQueryIndex = _occCurrentQueryIdx;
        q.call.kind = gm::native::NativeGfxDrawKind::OcclusionEnd;
    }
    _occQueryActive = false;
    _occCurrentEmittedBegin = false;
}

- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset {
    if (_ended) {
        return;
    }
    std::string verr;
    const auto st = gm::native::mtl::validate_visibility_result_mode(
        static_cast<uint64_t>(mode),
        static_cast<uint64_t>(offset),
        _visResultBuffer != nil,
        _visResultBuffer ? static_cast<uint64_t>(_visResultBuffer.length) : 0ull,
        verr);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:verr.c_str()])];
        return;
    }
    if (_occQueryActive && mode != MTLVisibilityResultModeDisabled &&
        _occCurrentQueryIdx < _occQueries.size()) {
        const auto &cur = _occQueries[_occCurrentQueryIdx];
        if (cur.boolean_mode == (mode == MTLVisibilityResultModeBoolean) &&
            cur.dst_offset_bytes == static_cast<uint64_t>(offset)) {
            return;
        }
    }
    [self gmCloseActiveOcclusionQuery];
    if (mode == MTLVisibilityResultModeDisabled) {
        return;
    }
    const uint32_t qidx = static_cast<uint32_t>(_occQueries.size());
    gm::native::mtl::OcclusionQueryRecord rec;
    rec.boolean_mode = (mode == MTLVisibilityResultModeBoolean);
    rec.dst_offset_bytes = static_cast<uint64_t>(offset);
    rec.src_query_index = qidx;
    _occQueries.push_back(rec);
    _occQueryActive = true;
    _occCurrentQueryIdx = qidx;
    _occCurrentEmittedBegin = false;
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

- (void)endEncoding {
    if (_ended) return;
    [self gmCloseActiveOcclusionQuery];
    _ended = YES;
    if (_parallelChild) return;

    std::shared_ptr<gm::native::mtl::OcclusionQueryScratch> occState;
    GarnetNativeBuffer *visibility = _visResultBuffer;
    const bool hadOccQueries = !_occQueries.empty();
    if (hadOccQueries && visibility && _core) {
        if (NSError *failure = gm::native::render_detail::begin_render_occlusion(
                _cmdBuf, *_core, std::move(_occQueries), occState)) {
            [_cmdBuf gmRecordEncodeError:failure];
        }
    }
    _occQueries.clear();

    const bool hasPatchPrepasses = !_patchPrepasses.empty();
    bool hasSparseIcb = false;
    if (_pools) {
        const bool cbWaits = [_cmdBuf gmHasEncodedWaits];
        hasSparseIcb = std::any_of(
            _pools->draws.begin(), _pools->draws.end(),
            [cbWaits](const auto &rd) {
                return rd.icb && [rd.icb->icb gmIsSparse] &&
                       (cbWaits || [rd.icb->icb gmMayBeGpuWritten]);
            });
    }

    BOOL splitHasSeparateResolves = NO;
    uint32_t splitResolveLayers = 1u;
    if ([self gmEncodeSelfReadSnapshotSplitPassWithOcclusion:occState
                                           hasPatchPrepasses:(hasPatchPrepasses ? YES : NO)
                                                hasSparseIcb:(hasSparseIcb ? YES : NO)
                                      outHasSeparateResolves:&splitHasSeparateResolves
                                            outResolveLayers:&splitResolveLayers]) {
        if (occState && visibility && _core) {
            resolve_occlusion_after_submit(_cmdBuf, *_core, *occState, visibility);
        }
        for (const auto &uf : _pendingUpdateFences) {
            [_cmdBuf gmAppendSignalFence:uf.first generation:uf.second];
        }
        _pendingUpdateFences.clear();
        [_cmdBuf gmEndActiveEncoder:self];
        if (splitHasSeparateResolves && splitResolveLayers > 0u) {
            [self gmEncodeSeparateResolves:std::max(1u, splitResolveLayers)];
        }
        return;
    }

    auto prepareBlock = [self gmRenderPassPrepareBlock];
    if (occState) {
        prepareBlock->occlusion = occState;
        prepareBlock->meta.hasOcclusionQueries = true;
    } else if (hadOccQueries) {
        prepareBlock->meta.hasOcclusionQueries = true;
    }
    hasSparseIcb = prepareBlock->meta.hasSparseIcb;
    if (hasPatchPrepasses) {
        [self gmEncodePatchPrepasses];
        const bool cbWaits = [_cmdBuf gmHasEncodedWaits];
        hasSparseIcb =
            prepareBlock->encoder && prepareBlock->encoder->pools &&
            std::any_of(prepareBlock->encoder->pools->draws.begin(),
                        prepareBlock->encoder->pools->draws.end(),
                        [cbWaits](const auto &rd) {
                            return rd.icb && [rd.icb->icb gmIsSparse] &&
                                   (cbWaits || [rd.icb->icb gmMayBeGpuWritten]);
                        });
        prepareBlock->meta.hasSparseIcb = hasSparseIcb;
    }
    /* The pass expands indirect commands on the GPU, in front of the draws, so queue order
     * covers them. Sparse buffers are the exception: their commands are copied on the CPU
     * while the pass is encoded, which needs the GPU work that writes them finished. */
    if (hasSparseIcb) {
        [_cmdBuf gmAppendExternalBatch:^NSError * _Nullable { return nil; }];
    }

    [_cmdBuf gmAppendRenderPassBatch:^NSError * _Nullable (
                 const gm::native::mtl::RenderPassSubmitCtx &submitCtx,
                 gm::native::mtl::RenderPassSubmitOut &submitOut) {
        return gm::native::render_detail::render_coalesce_run_single(
            prepareBlock, submitCtx, submitOut);
    } hasTaskDraws:(prepareBlock->meta.hasTaskDraws ? YES : NO)
       writesIoAccelVram:(prepareBlock->meta.writesIoAccelVram ? YES : NO)];

    if (occState && visibility && _core) {
        resolve_occlusion_after_submit(_cmdBuf, *_core, *occState, visibility);
    }

    for (const auto &uf : _pendingUpdateFences) {
        [_cmdBuf gmAppendSignalFence:uf.first generation:uf.second];
    }
    _pendingUpdateFences.clear();
    [_cmdBuf gmEndActiveEncoder:self];

    const bool hasSeparateResolves = prepareBlock->meta.hasSeparateResolves;
    const uint32_t layers = prepareBlock->encoder ? prepareBlock->encoder->resolveLayers : 1u;
    if (hasSeparateResolves && layers > 0u) {
        [self gmEncodeSeparateResolves:std::max(1u, layers)];
    }
}

- (nullable GarnetNativeRenderPipelineState *)gmActiveRenderPipeline {
    return _pipeline;
}
- (void)gmRecordTessDraw:(const gm::native::NativeGfxDrawCall &)call
         retainedBuffers:(NSArray<GarnetNativeBuffer *> *)retainedBuffers {
    if (_ended || !_pipeline || !_pools) return;
    if (![self gmValidateAmpForCurrentDraw]) return;
    [self gmEnsureOcclusionBeginEmitted];
    _pools->draws.emplace_back();
    RecordedDraw &d = _pools->draws.back();
    d.retainedBuffers = _pools->bufPool.begin_slice();
    d.call = call;
    [self gmSnapshotDraw:d extraRetain:nil];
    for (GarnetNativeBuffer *nb in retainedBuffers) {
        _pools->bufPool.push(nb, d.retainedBuffers);
    }
}
- (void)gmRecordTileDispatch:(const gm::native::TilePipelinePlan &)plan
                         req:(const gm::native::TileDispatchRequest &)req
                      bufVAs:(const uint64_t *)bufVAs
                     bufLens:(const uint32_t *)bufLens
             retainedBuffers:(NSArray<GarnetNativeBuffer *> *)retainedBuffers
                    textures:(const std::vector<std::pair<uint32_t, GarnetNativeTexture *>> &)textures
                    samplers:(const std::vector<std::pair<uint32_t, GarnetNativeSamplerState *>> &)samplers
            retainedPipeline:(GarnetNativeTileRenderPipelineState *)retainedPipeline {
    if (_ended || !_pools) return;
    const uint32_t psoSamples = [retainedPipeline gmSampleCount];
    if (_targetSamples > 0u && psoSamples != _targetSamples) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithFormat:
                    @"tile pipeline rasterSampleCount (%u) does not match render pass sample count (%u)",
                    psoSamples, _targetSamples])];
        return;
    }
    _pools->draws.emplace_back();
    RecordedDraw &d = _pools->draws.back();
    d.tilePipeline = retainedPipeline;
    d.retainedBuffers = _pools->bufPool.begin_slice();
    d.call.kind = gm::native::NativeGfxDrawKind::TileDispatch;
    d.call.has_tile_dispatch = true;
    d.call.special().tile_plan = plan;
    d.call.special().tile_req = req;
    if (bufVAs && bufLens) {
        StageBufferBindings &record = _pools->stageBufs.next();
        std::memcpy(record.vas, bufVAs, sizeof(record.vas));
        std::memcpy(record.lens, bufLens, sizeof(record.lens));
        d.vsBufs = &record;
    }
    for (GarnetNativeBuffer *nb in retainedBuffers) {
        _pools->bufPool.push(nb, d.retainedBuffers);
    }
    d.vsTextures = _pools->texPool.begin_slice();
    for (const auto &kv : textures) {
        _pools->texPool.push(kv, d.vsTextures);
    }
    d.vsSamplers = _pools->sampPool.begin_slice();
    for (const auto &kv : samplers) {
        _pools->sampPool.push(kv, d.vsSamplers);
    }
}
- (GarnetNativeCommandBuffer *)gmCommandBuffer { return _cmdBuf; }
- (BOOL)gmIsEnded { return _ended; }

@end
