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

using gm::native::render_detail::get_clear_meta_pipeline;
using gm::native::render_detail::get_occlusion_resolve_kernel;
using gm::native::render_detail::get_resolve_meta_pipeline;
using gm::native::render_detail::get_stencil_clear_vs_pipeline;
using gm::native::render_detail::kStageTableAllocBytes;
using gm::native::render_detail::meta_to_gfx_pso;
using gm::native::render_detail::populate_stage_table;
using gm::native::render_detail::status_code;
using gm::native::render_detail::texture_total_slices;
using gm::native::render_detail::write_color_inputs;
using gm::native::render_detail::RecordedDraw;

struct RenderArenaAllocCtx {
    gm::native::mtl::GarnetDeviceCore *core = nullptr;
    gm::native::AsyncRenderArenaLease<gm::native::NativeBo> *lease = nullptr;
};

static bool render_arena_alloc_chunk(void *ctx,
                                     uint64_t min_bytes,
                                     uint64_t align,
                                     gm::native::RenderArenaChunk &out) {
    (void)align;
    auto *ac = static_cast<RenderArenaAllocCtx *>(ctx);
    if (!ac || !ac->core || !ac->core->gfxRunner || !ac->lease) {
        return false;
    }
    gm::native::NativeBo bo = {};
    std::string err;
    if (!ac->core->gfxRunner->alloc_buffer(min_bytes, gm::native::StorageMode::Shared, bo, err) ||
        !bo.cpu || bo.gpu_va == 0ull) {
        if (bo.gpu_va != 0ull) {
            ac->core->gfxRunner->free_buffer(bo);
        }
        return false;
    }
    ac->lease->bos.push_back(bo);
    out.cpu = bo.cpu;
    out.gpu_va = bo.gpu_va;
    out.capacity = bo.size;
    out.offset = 0ull;
    out.handle = ac->lease->bos.size() - 1u;
    return true;
}

/* Every render backend writes its own counter pair per query; dispatches add them up. */
struct OcclusionScratch {
    std::vector<gm::native::mtl::OcclusionQueryRecord> queries;
    enum radeon_family family = CHIP_GFX1200;
    uint32_t rbCount = 0u;
    uint64_t va = 0ull;
};

static NSError *begin_occlusion(GarnetNativeCommandBuffer *cmd, gm::native::mtl::GarnetDeviceCore &core,
                                std::vector<gm::native::mtl::OcclusionQueryRecord> queries,
                                std::shared_ptr<OcclusionScratch> &out) {
    auto occ = std::make_shared<OcclusionScratch>();
    {
        std::lock_guard<std::mutex> lock(core.runnerMutex);
        const auto *info = core.runner ? core.runner->radeon_info() : nullptr;
        if (!info) return gm::native::mtl::make_native_objc_error(2, @"compute runner unavailable for occlusion queries");
        occ->family = info->family;
        occ->rbCount = info->max_render_backends;
    }
    if (!occ->rbCount) occ->rbCount = occ->family == CHIP_GFX1201 ? 16u : 8u;
    const std::vector<uint8_t> zero(gm_native_occlusion_query_bytes(occ->rbCount) * queries.size());
    NSError *error = nil;
    if (zero.empty() || ![cmd gmAllocateTransientBytes:zero.data() length:zero.size() outGpuVA:occ->va error:&error])
        return error ?: gm::native::mtl::make_native_objc_error(4, @"occlusion query memory allocation failed");
    occ->queries = std::move(queries);
    out = std::move(occ);
    return nil;
}

static NSError *resolve_occlusion(GarnetNativeCommandBuffer *cmd, gm::native::mtl::GarnetDeviceCore &core,
                                  const OcclusionScratch &occ, GarnetNativeBuffer *results) {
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

/* The color block finds a level from the memory and level 0 size of the texture that owns it, so a
 * view is addressed through its root. */
static void set_color_target_surface(gm_native_gfx_color_target_t &rt, GarnetNativeTexture *tex, NSUInteger level) {
    GarnetNativeTexture *root = [tex gmRootTexture];
    rt.gpu_va = [root gmBaseGpuVA];
    rt.width = static_cast<uint32_t>(root.width);
    rt.height = static_cast<uint32_t>(root.height);
    rt.resource_type = root.textureType == MTLTextureType3D ? 2u : 1u;
    rt.depth = static_cast<uint32_t>(rt.resource_type == 2u ? root.depth : std::max(1u, texture_total_slices(root)));
    rt.mip_level = static_cast<uint32_t>([tex gmRootLevel] + level);
    rt.max_mip = static_cast<uint32_t>(root.mipmapLevelCount - 1);
}

static inline bool is_pseudo_draw_kind(gm::native::NativeGfxDrawKind kind) {
    return kind == gm::native::NativeGfxDrawKind::TimestampSample ||
           kind == gm::native::NativeGfxDrawKind::OcclusionBegin ||
           kind == gm::native::NativeGfxDrawKind::OcclusionEnd ||
           kind == gm::native::NativeGfxDrawKind::Barrier;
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

using gm::native::render_detail::IoSurfaceWrites;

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
            5, @"render pass writes a read-only no-copy buffer")];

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
    if (_core) {
        std::lock_guard<std::mutex> gfxLock(_core->gfxMutex);
        if (!_core->recycledRenderPools.empty()) {
            _pools = std::static_pointer_cast<RenderEncoderPools>(_core->recycledRenderPools.back());
            _core->recycledRenderPools.pop_back();
        }
    }
    if (!_pools) {
        _pools = std::make_shared<RenderEncoderPools>();
    }
    _pools->clear_keep_capacity();
    _startSampleTimestamps = std::move(startSamples);
    _endSampleTimestamps = std::move(endSamples);
    _visResultBuffer = visBuf;
    _occQueryActive = false;
    _occCurrentQueryIdx = 0u;
    _occCurrentEmittedBegin = false;
    _ended = NO;
    if (rpd.tileWidth && rpd.tileHeight) [[self gmEnsureTileState] setImageblockWidth:rpd.tileWidth height:rpd.tileHeight];
    return self;
}

- (void)dealloc {
    if (_pools && _core) {
        _pools->clear_keep_capacity();
        std::lock_guard<std::mutex> gfxLock(_core->gfxMutex);
        if (_core->recycledRenderPools.size() < gm::native::mtl::GarnetDeviceCore::kMaxRecycledRenderPools) {
            _core->recycledRenderPools.push_back(std::move(_pools));
        }
    }
}

- (void)setRenderPipelineState:(id)pipelineState {
    if (_ended) return;
    if ([pipelineState isKindOfClass:[GarnetNativeTileRenderPipelineState class]]) {
        _pipeline = nil;
        _meshPipeline = nil;
        [[self gmEnsureTileState] setTilePipelineState:static_cast<GarnetNativeTileRenderPipelineState *>(pipelineState)];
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
    GarnetNativeBuffer *gbuf = static_cast<GarnetNativeBuffer *>(buffer);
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
    _vsTextures[index] = static_cast<GarnetNativeTexture *>(texture);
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
    _vsSamplers[index] = static_cast<GarnetNativeSamplerState *>(sampler);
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
    _fsTextures[index] = static_cast<GarnetNativeTexture *>(texture);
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
    _fsSamplers[index] = static_cast<GarnetNativeSamplerState *>(sampler);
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
    _objTextures[index] = static_cast<GarnetNativeTexture *>(texture);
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
    _objSamplers[index] = static_cast<GarnetNativeSamplerState *>(sampler);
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
    d.call.mesh_plan = plan;
    if ([pso gmHasObjectStage]) {
        d.call.has_task_shader = true;
        d.call.task_shader = [pso gmTaskShaderState];
        d.call.task_grid_dims[0] = static_cast<uint32_t>(threadgroupsPerGrid.width);
        d.call.task_grid_dims[1] = static_cast<uint32_t>(threadgroupsPerGrid.height);
        d.call.task_grid_dims[2] = static_cast<uint32_t>(threadgroupsPerGrid.depth);
    }
    if ([pso gmHasPass1Pipeline]) {
        d.call.has_mesh_pass1_pipeline = true;
        d.call.mesh_pass1_pipeline = [pso gmPass1GfxPipelineState];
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
    if ([pso gmHasObjectStage]) {
        d.call.has_task_shader = true;
        d.call.task_shader = [pso gmTaskShaderState];
        d.call.task_indirect_desc = {};
        d.call.task_indirect_desc.indirect_data_va = indVA;
        d.call.task_indirect_desc.draw_count = 1u;
        d.call.task_indirect_desc.stride_bytes = gm::native::mesh::kMeshIndirectArgsMinBytes;
        d.call.task_indirect_desc.ring_entry_user_sgpr = gm::native::mesh::kTaskUserSgprRingEntry;
        d.call.task_indirect_desc.draw_id_user_sgpr = gm::native::mesh::kTaskUserSgprDrawId;
        d.call.task_indirect_desc.draw_id_enable = true;
        d.call.task_indirect_desc.xyz_dim_enable = false;
    }
    if ([pso gmHasPass1Pipeline]) {
        d.call.has_mesh_pass1_pipeline = true;
        d.call.mesh_pass1_pipeline = [pso gmPass1GfxPipelineState];
    }
}

- (void)gmSnapshotDraw:(RecordedDraw &)d extraRetain:(nullable GarnetNativeBuffer *)extraBuf {
    d.pipeline = _pipeline;
    d.meshPipeline = _meshPipeline;
    d.viewport = _viewport;
    d.scissor = _scissor;
    d.raster = _raster;
    if (_pipeline) {
        const auto &ps = [_pipeline gmGfxPipelineState];
        d.raster.linked_vs_out_cntl = ps.pa_cl_vs_out_cntl;
        d.raster.point_sprite_enable = ps.fs_uses_point_coord;
        d.raster.vs_writes_point_size = ps.vs_writes_point_size;
        d.raster.rasterizer_discard = ![_pipeline gmRasterizationEnabled];
    } else if (_meshPipeline) {
        const auto &ps = [_meshPipeline gmGfxPipelineState];
        d.raster.linked_vs_out_cntl = ps.pa_cl_vs_out_cntl;
        d.raster.point_sprite_enable = false;
        d.raster.vs_writes_point_size = false;
    }
    d.raster.depth_bias_unorm16 = _depthTex && _depthTex.pixelFormat == MTLPixelFormatDepth16Unorm;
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
    if (_meshPipeline) {
        gm_native_gfx_ds_from_pipeline(&d.depthStencil, &[_meshPipeline gmGfxPipelineState]);
        d.depthStencil.alpha_to_coverage = [_meshPipeline gmAlphaToCoverage] ? true : false;
        d.depthStencil.alpha_to_one = [_meshPipeline gmAlphaToOne] ? true : false;
    } else if (_pipeline) { /* an indirect command buffer may bring its own */
        gm_native_gfx_ds_from_pipeline(&d.depthStencil, &[_pipeline gmGfxPipelineState]);
        d.depthStencil.alpha_to_coverage = [_pipeline gmAlphaToCoverage] ? true : false;
        d.depthStencil.alpha_to_one = [_pipeline gmAlphaToOne] ? true : false;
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
    for (uint32_t i = 0u; i < gm::native::mtl::kMaxBufferBindings; ++i) {
        d.vsBufVAs[i] = _vsBuffers[i].effectiveVA;
        d.vsBufLens[i] = static_cast<uint32_t>(std::min<uint64_t>(_vsBuffers[i].length, UINT32_MAX));
        if (_vsBuffers[i].buffer) _pools->bufPool.push(_vsBuffers[i].buffer, d.retainedBuffers);
        d.vsStrides[i] = _vsStrides[i];
        d.fsBufVAs[i] = _fsBuffers[i].effectiveVA;
        d.fsBufLens[i] = static_cast<uint32_t>(std::min<uint64_t>(_fsBuffers[i].length, UINT32_MAX));
        if (_fsBuffers[i].buffer) _pools->bufPool.push(_fsBuffers[i].buffer, d.retainedBuffers);
        if (hasObj) {
            d.objBufVAs[i] = _objBuffers[i].effectiveVA;
            d.objBufLens[i] = static_cast<uint32_t>(std::min<uint64_t>(_objBuffers[i].length, UINT32_MAX));
            if (_objBuffers[i].buffer) _pools->bufPool.push(_objBuffers[i].buffer, d.retainedBuffers);
        }
    }
    d.vsTextures = _pools->texPool.begin_slice();
    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxTexBindings; ++i) {
        if (_vsTextures[i]) _pools->texPool.push(std::make_pair(i, _vsTextures[i]), d.vsTextures);
    }
    d.fsTextures = _pools->texPool.begin_slice();
    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxTexBindings; ++i) {
        if (_fsTextures[i]) _pools->texPool.push(std::make_pair(i, _fsTextures[i]), d.fsTextures);
    }
    d.objTextures = _pools->texPool.begin_slice();
    if (hasObj) {
        for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxTexBindings; ++i) {
            if (_objTextures[i]) _pools->texPool.push(std::make_pair(i, _objTextures[i]), d.objTextures);
        }
    }
    d.vsSamplers = _pools->sampPool.begin_slice();
    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxSamplerBindings; ++i) {
        if (_vsSamplers[i]) _pools->sampPool.push(std::make_pair(i, _vsSamplers[i]), d.vsSamplers);
    }
    d.fsSamplers = _pools->sampPool.begin_slice();
    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxSamplerBindings; ++i) {
        if (_fsSamplers[i]) _pools->sampPool.push(std::make_pair(i, _fsSamplers[i]), d.fsSamplers);
    }
    d.objSamplers = _pools->sampPool.begin_slice();
    if (hasObj) {
        for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxSamplerBindings; ++i) {
            if (_objSamplers[i]) _pools->sampPool.push(std::make_pair(i, _objSamplers[i]), d.objSamplers);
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

    auto core = _core;
    auto colors = _colors;
    auto depthTex = _depthTex;
    const uint32_t depthSlice = _depthSlice;
    const uint32_t depthLevel = _depthLevel;
    const uint32_t stencilLevel = _stencilLevel;
    auto depthLoad = _depthLoad;
    const double clearDepth = _clearDepth;
    auto stencilTex = _stencilTex;
    const uint32_t stencilSlice = _stencilSlice;
    auto stencilLoad = _stencilLoad;
    const uint32_t clearStencil = _clearStencil;
    const uint32_t targetW = _targetW;
    const bool areaLimited = _areaLimited == YES;
    const uint32_t targetH = _targetH;
    const uint32_t targetSamples = _targetSamples;
    const gm_native_gfx_sample_positions_t samplePositions = _samplePositions;
    const uint32_t rtArrayLen = _rtArrayLen;
    auto pools = std::move(_pools);
    auto updateFences = std::move(_pendingUpdateFences);
    const bool writesIoAccelVram = gm::native::render_detail::pass_writes_ioaccel_vram(colors, pools.get());
    for (const auto &ct : colors) {
        if (ct.enabled && ([ct.texture gmHasIoSurface] || [ct.resolveTexture gmHasIoSurface])) {
            [_cmdBuf gmMarkIoSurfaceWrite];
            break;
        }
    }
    auto startSamples = std::move(_startSampleTimestamps);
    auto endSamples = std::move(_endSampleTimestamps);
    std::shared_ptr<OcclusionScratch> occState;
    GarnetNativeBuffer *visibility = _visResultBuffer;
    if (!_occQueries.empty() && visibility && core) {
        if (NSError *failure = begin_occlusion(_cmdBuf, *core, std::move(_occQueries), occState))
            [_cmdBuf gmRecordEncodeError:failure];
    }
    _occQueries.clear();

    /* Layered and amplified passes resolve every layer they can write, one view per layer. */
    uint32_t layers = std::max(1u, rtArrayLen);
    if (pools) {
        for (const auto &rd : pools->draws) {
            for (uint32_t ai = 0u; rd.ampCount > 1u && ai < rd.ampCount; ++ai)
                layers = std::max(layers, rd.ampMappings[ai].render_target_array_index_offset + 1u);
        }
    }
    struct ResolveSource {
        uint32_t target;
        uint32_t layer;
        GarnetNativeTexture *view;
    };
    std::vector<ResolveSource> resolveSources;
    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
        const auto &ct = colors[i];
        if (!ct.enabled || !ct.needsResolve || !ct.texture || !ct.resolveTexture ||
            [self gmDrawsColorResolve:i])
            continue;
        const uint32_t dstSlices = texture_total_slices(ct.resolveTexture);
        for (uint32_t layer = 0u; layer < layers; ++layer) {
            GarnetNativeTexture *view = ct.texture;
            if (layers > 1u || ct.slice != 0u || ct.texture.textureType == MTLTextureType2DMultisampleArray) {
                view = (GarnetNativeTexture *)[(id<MTLTexture>)ct.texture
                    newTextureViewWithPixelFormat:ct.texture.pixelFormat
                                      textureType:MTLTextureType2DMultisample
                                           levels:NSMakeRange(0, 1)
                                           slices:NSMakeRange(ct.slice + layer, 1)];
            }
            if (!view || ct.resolveSlice + layer >= dstSlices) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, @"MSAA resolve layer is outside the source or resolve texture")];
                break;
            }
            [_cmdBuf gmRetainInFlight:view];
            resolveSources.push_back({i, layer, view});
        }
    }

    bool hasTaskDraws = false;
    if (pools) {
        for (const auto &rd : pools->draws) {
            if (rd.call.has_task_shader) {
                hasTaskDraws = true;
                break;
            }
        }
    }

    [self gmEncodePatchPrepasses];
    /* The pass expands indirect commands on the GPU, in front of the draws, so queue order
     * covers them. Sparse buffers are the exception: their commands are copied on the CPU
     * while the pass is encoded, which needs the GPU work that writes them finished. */
    const bool cbWaits = [_cmdBuf gmHasEncodedWaits];
    if (pools && std::any_of(pools->draws.begin(), pools->draws.end(), [cbWaits](const auto &rd) {
            return rd.icb != nullptr && [rd.icb->icb gmIsSparse] &&
                   (cbWaits || [rd.icb->icb gmMayBeGpuWritten]);
        })) {
        [_cmdBuf gmAppendExternalBatch:^NSError * _Nullable { return nil; }];
    }
    const uint64_t logVA = _cmdBuf->_logVA;
    [_cmdBuf gmAppendRenderPassBatch:^NSError * _Nullable (
                 const gm::native::mtl::RenderPassSubmitCtx &submitCtx,
                 gm::native::mtl::RenderPassSubmitOut &submitOut) {
        struct PoolsReturnGuard {
            std::shared_ptr<gm::native::mtl::GarnetDeviceCore> core;
            std::shared_ptr<RenderEncoderPools> pools;
            size_t mainSubpassIndex = SIZE_MAX;
            ~PoolsReturnGuard() {
                if (!pools) return;
                if (mainSubpassIndex < pools->batchSpec.subpasses.size()) {
                    pools->scratchMainDraws.swap(
                        pools->batchSpec.subpasses[mainSubpassIndex].draws);
                }
                pools->clear_keep_capacity();
                if (core) {
                    /* Always lock gfxMutex unconditionally: any inner gfxLock
                     * destructed before this guard, so direct unlocked writes
                     * here would race with concurrent encoders. */
                    std::lock_guard<std::mutex> gLock(core->gfxMutex);
                    if (core->recycledRenderPools.size() < gm::native::mtl::GarnetDeviceCore::kMaxRecycledRenderPools) {
                        core->recycledRenderPools.push_back(std::move(pools));
                    }
                }
            }
        } poolsGuard{core, pools, SIZE_MAX};
        if (!pools) {
            return gm::native::mtl::make_native_objc_error(2, @"render encoder pools missing");
        }
        const auto &draws = pools->draws;

        /* A clear of part of a target must keep the rest. */
        auto clearsWhole = [&](const RecordedColorTarget &ct) {
            return gm::native::render_clear_overwrites_whole(
                areaLimited, ct.loadAction == MTLLoadActionClear,
                std::max<NSUInteger>(1, ct.texture.width >> ct.level),
                std::max<NSUInteger>(1, ct.texture.height >> ct.level),
                targetW, targetH);
        };
        IoSurfaceWrites surfaceWrites;
        std::vector<gm::native::NativeTimelineSubmitWait> extraIoSurfaceWaits;
        for (const auto &ct : colors) {
            if (!ct.enabled) continue;
            if (submitCtx.on_iosurface_use && [ct.texture gmHasIoSurface]) submitCtx.on_iosurface_use(ct.texture, true);
            surfaceWrites.begin(ct.texture, clearsWhole(ct), &extraIoSurfaceWaits, &submitCtx.on_iosurface_fence);
            if (ct.needsResolve) {
                if (submitCtx.on_iosurface_use && [ct.resolveTexture gmHasIoSurface])
                    submitCtx.on_iosurface_use(ct.resolveTexture, true);
                surfaceWrites.begin(ct.resolveTexture, !areaLimited, &extraIoSurfaceWaits, &submitCtx.on_iosurface_fence);
            }
        }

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
                if (clearsWhole(ct) && gm::native::native_render_allow_cpu_linear_clear(
                        submitCtx.allow_async_render,
                        submitCtx.timeline_waits.size(),
                        cpu != nullptr,
                        [ct.texture gmIsLinear] != NO,
                        targetSamples)) {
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
             (stencilTex.pixelFormat == MTLPixelFormatStencil8 ||
              stencilTex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 ||
              stencilTex.pixelFormat == MTLPixelFormatDepth24Unorm_Stencil8));
        const bool anyResolve = !resolveSources.empty();

        std::vector<gm::native::mtl::PassSampleRequest> allSamples;
        allSamples.reserve(startSamples.size() + endSamples.size() + 4u);
        for (const auto &s : startSamples) allSamples.push_back(s);
        size_t firstDrawIdx = draws.size();
        bool hasRealDraw = false;
        for (size_t di = 0; di < draws.size(); ++di) {
            if (draws[di].call.kind == gm::native::NativeGfxDrawKind::TimestampSample) {
                if (draws[di].sampleBuffer) {
                    allSamples.push_back({draws[di].sampleBuffer, draws[di].sampleIndex,
                                          draws[di].call.timestamp.dst_gpu_va});
                }
            } else if (draws[di].call.kind == gm::native::NativeGfxDrawKind::TileDispatch) {
                hasRealDraw = true;
            } else if (!is_pseudo_draw_kind(draws[di].call.kind)) {
                if (firstDrawIdx == draws.size() && !draws[di].icb) {
                    firstDrawIdx = di;
                }
                hasRealDraw = true;
            }
        }
        for (const auto &s : endSamples) allSamples.push_back(s);

        if (!hasRealDraw && gpuClearColorMask == 0u && !needGpuDepthClear &&
            !needGpuStencilClear && !anyResolve && allSamples.empty() && !occState) {
            /* Never silently drop pending timeline waits on an empty render pass. */
            for (const auto &kw : submitCtx.timeline_waits) {
                if (!kw.event) continue;
                const auto ws = kw.event->wait(kw.value, 10000000000ull, nullptr);
                if (ws != gm::native::TimelineWaitStatus::Satisfied) {
                    return gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"empty render pass timeline wait failed (%u)",
                                                      static_cast<unsigned>(ws)]);
                }
            }
            surfaceWrites.publish();
            return nil;
        }

        /* Prepare counter sample slots outside gfxMutex so waiting on prior compute or
         * GFX retirement tickets cannot deadlock with concurrent encoders. */
        for (const auto &s : allSamples) {
            if (!s.sampleBuffer) continue;
            NSError *prepErr = nil;
            if (![s.sampleBuffer gmPrepareSlotForSample:s.sampleIndex
                                              timeoutNS:10000000000ull
                                                  error:&prepErr]) {
                return prepErr ?: gm::native::mtl::make_native_objc_error(
                    4, @"failed to prepare render timestamp slot");
            }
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
            const bool skipGfxSubmit =
                !hasRealDraw && gpuClearColorMask == 0u && !needGpuDepthClear &&
                !needGpuStencilClear && !anyResolve && allSamples.empty();
            if (!skipGfxSubmit) {
                hizInitAllowed = envHizEnabled && !isChipRev0 && effDepthTex != nil &&
                                 [effDepthTex gmHasHiZ] &&
                                 effDepthTex.pixelFormat != MTLPixelFormatStencil8;
                if (hizInitAllowed && [effDepthTex gmHiZNeedsInit]) {
                    const auto &dsl = [effDepthTex gmSurfaceLayout];
                    const uint64_t hizVA = [effDepthTex gmHiZGpuVA];
                    if (core->runner && dsl.hiz_size > 0u && hizVA != 0ull) {
                        const auto fres = core->runner->run_compute_const_fills(
                            {{hizVA, dsl.hiz_size, GM_NATIVE_GFX12_HIZ_INITIAL_VALUE}});
                        if (!fres.ok) {
                            return gm::native::mtl::make_native_objc_error(
                                4, [NSString stringWithFormat:@"GFX12 HiZ init clear failed: %s",
                                                              fres.error.c_str()]);
                        }
                        [effDepthTex gmSetHiZValid:YES];
                    }
                } else if (!hizInitAllowed && effDepthTex != nil &&
                           (needGpuDepthClear || hasRealDraw)) {
                    [effDepthTex gmInvalidateHiZ];
                }
            }
        }
        if (!hasRealDraw && gpuClearColorMask == 0u && !needGpuDepthClear &&
            !needGpuStencilClear && !anyResolve && allSamples.empty()) {
            for (const auto &kw : submitCtx.timeline_waits) {
                if (!kw.event) continue;
                const auto ws = kw.event->wait(kw.value, 10000000000ull, nullptr);
                if (ws != gm::native::TimelineWaitStatus::Satisfied) {
                    return gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"empty render pass timeline wait failed (%u)",
                                                      static_cast<unsigned>(ws)]);
                }
            }
            for (const auto &kw : extraIoSurfaceWaits) {
                if (kw.event) (void)kw.event->wait(kw.value, 10000000000ull, nullptr);
            }
            surfaceWrites.publish();
            return nil;
        }

        /* Bring sampled shared surfaces and Managed dual-copy buffers up to date outside gfxMutex
         * and collect GL2_INV propagation before encoding the GFX IB. */
        bool ioAccelNeedsGl2Inv = submitCtx.managed_needs_gl2_inv;
        for (const auto &ct : colors) {
            if (ct.enabled && [ct.texture gmConsumeIoAccelNeedsGl2Inv]) ioAccelNeedsGl2Inv = true;
            if (ct.enabled && ct.needsResolve && [ct.resolveTexture gmConsumeIoAccelNeedsGl2Inv])
                ioAccelNeedsGl2Inv = true;
        }
        gm::native::render_detail::sync_sampled_render_surfaces(*pools, submitCtx, ioAccelNeedsGl2Inv,
            extraIoSurfaceWaits,
            [&](GarnetNativeTexture *wt) {
                const bool dup = std::any_of(surfaceWrites.textures.begin(), surfaceWrites.textures.end(),
                    [wt](GarnetNativeTexture *t) { return ([t gmRootTexture] ?: t) == wt; });
                if (!dup) surfaceWrites.begin(wt, false, &extraIoSurfaceWaits, &submitCtx.on_iosurface_fence);
            });
        if (core->managedDualCopyCount.load(std::memory_order_relaxed) > 0u) {
            if (NSError *merr = gm::native::render_detail::sync_render_managed_buffers(
                    *pools, colors, depthTex, stencilTex, ioAccelNeedsGl2Inv)) return merr;
        }

        /* 2. Ensure NativeGfxRunner is live and acquire an isolated RenderStageArena lease. */
        std::lock_guard<std::mutex> gfxLock(core->gfxMutex);
        std::string err;
        if (!gm::native::mtl::ensure_gfx_runner(*core, err)) {
            return gm::native::mtl::make_native_objc_error(
                2, [NSString stringWithFormat:@"NativeGfxRunner init failed: %s", err.c_str()]);
        }

        auto lease = core->renderArenaPool.acquire();
        struct LeaseReturnGuard {
            std::shared_ptr<gm::native::mtl::GarnetDeviceCore> core;
            std::shared_ptr<gm::native::AsyncRenderArenaLease<gm::native::NativeBo>> lease;
            bool transferred = false;
            ~LeaseReturnGuard() {
                if (!transferred && core && lease) {
                    /* Runs while gfxLock is still held (declared after gfxLock). */
                    core->renderArenaPool.release(lease, true, [&](gm::native::NativeBo &bo) {
                        if (core->gfxRunner) core->gfxRunner->free_buffer(bo);
                    });
                }
            }
        } leaseGuard{core, lease, false};
        RenderArenaAllocCtx allocCtx{core.get(), lease.get()};
        const gm::native::RenderArenaOps arenaOps{&allocCtx, render_arena_alloc_chunk, nullptr};

        bool anyAmpLayerOffset = (rtArrayLen > 1u);
        uint32_t maxAmpLayerOff = (rtArrayLen > 1u) ? (rtArrayLen - 1u) : 0u;
        for (const auto &rd : draws) {
            if (rd.ampCount > 1u) {
                for (uint32_t ai = 0u; ai < rd.ampCount; ++ai) {
                    const uint32_t lo = rd.ampMappings[ai].render_target_array_index_offset;
                    if (lo != 0u) {
                        anyAmpLayerOffset = true;
                        maxAmpLayerOff = std::max(maxAmpLayerOff, lo);
                    }
                }
            }
        }
        auto buildColorTarget = [&](const RecordedColorTarget &ct, const gm_native_gfx_blend_state_t &blend) {
            gm_native_gfx_color_target_t rt = {};
            if (!ct.enabled || !ct.texture) return rt;
            const auto &sl = [ct.texture gmSurfaceLayout];
            rt.enabled = true;
            rt.format = gm::native::mtl::mtl_format_to_gfx_format(
                static_cast<uint32_t>(ct.texture.pixelFormat));
            const uint32_t totalSlices = texture_total_slices(ct.texture);
            set_color_target_surface(rt, ct.texture, ct.level);
            GarnetNativeTexture *root = [ct.texture gmRootTexture];
            rt.slice_start = static_cast<uint32_t>(ct.slice);
            const uint32_t maxValidSlice = (totalSlices > 0u) ? (totalSlices - 1u) : 0u;
            rt.slice_max = anyAmpLayerOffset
                               ? std::min(maxValidSlice,
                                          std::max(static_cast<uint32_t>(ct.slice) + maxAmpLayerOff,
                                                   maxValidSlice))
                               : static_cast<uint32_t>(ct.slice);
            rt.slice_start += static_cast<uint32_t>([ct.texture gmRootSlice]);
            rt.slice_max += static_cast<uint32_t>([ct.texture gmRootSlice]);
            rt.sample_count = targetSamples;
            rt.swizzle_mode = sl.valid ? sl.swizzle_mode : ([ct.texture gmIsLinear] ? 0u : 3u);
            if ([ct.texture gmIsLinear]) {
                const auto &ll = [root gmLinearLayout];
                const auto &td = [root gmValidatedDesc];
                if (td.mipmap_levels == 1u && !ll.mips.empty() && td.bpe > 0u &&
                    ll.mips[0].pitch_bytes >= static_cast<uint64_t>(rt.width) * td.bpe) {
                    rt.linear_pitch_pixels = ll.mips[0].pitch_bytes / td.bpe;
                }
            }
            rt.tile_swizzle = sl.valid ? sl.tile_swizzle : 0u;
            rt.dcc_enable = (![ct.texture gmIsLinear] && sl.valid && sl.gfx12_dcc_enabled);
            rt.has_dcc_max_compressed_block_size = rt.dcc_enable;
            rt.dcc_max_compressed_block_size = sl.dcc_max_compressed_block_size;
            rt.blend = blend;
            return rt;
        };

        auto buildDepthTarget = [&]() {
            return gm::native::render_detail::build_depth_target(
                {depthTex, depthLevel, depthSlice, stencilTex, stencilLevel, stencilSlice, targetSamples,
                 anyAmpLayerOffset, hizInitAllowed});
        };

        const uint64_t zeroPageVA = core->gfxRunner->zero_page_va();
        auto &batchSpec = pools->batchSpec;
        static const gm::native::NativeGfxEndBarrierMode kEndBarrierMode =
            gm::native::select_pass_end_barrier_mode(std::getenv("GARNET_SMART_PASS_BARRIER"));
        batchSpec.emit_preamble = true;
        batchSpec.emit_pre_pass_gl2_inv = ioAccelNeedsGl2Inv;
        batchSpec.emit_host_end_barrier = true;
        batchSpec.end_barrier_mode = kEndBarrierMode;
        batchSpec.enable_hazard_tracking = true;
        batchSpec.required_scratch_bytes_per_wave = 0u;
        batchSpec.required_task_scratch_bytes_per_wave = 0u;
        batchSpec.subpasses.clear();
        batchSpec.start_timestamps.clear();
        batchSpec.end_timestamps.clear();
        batchSpec.waits.clear();
        batchSpec.signals.clear();
        for (const auto &s : startSamples) {
            batchSpec.start_timestamps.push_back({s.dstGpuVA, false, false});
        }
        if (!hasRealDraw) {
            for (const auto &rd : draws) {
                if (rd.call.kind == gm::native::NativeGfxDrawKind::TimestampSample) {
                    batchSpec.end_timestamps.push_back(rd.call.timestamp);
                }
            }
        }
        for (const auto &s : endSamples) {
            batchSpec.end_timestamps.push_back({s.dstGpuVA, true, false});
        }

        /* 2a. Subpass: GPU meta clear for Private/tiled/MSAA color and/or depth attachments. */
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
                uint32_t words[4] = {};
                const MTLClearColor &cc = colors[i].clearColor;
                if (!gm::native::mtl::clear_color_shader_words(static_cast<uint32_t>(colors[i].texture.pixelFormat),
                                                               cc.red, cc.green, cc.blue, cc.alpha, words))
                    return gm::native::mtl::make_native_objc_error(1, @"clear color cannot be encoded for this format");
                std::memcpy(&clearParams[i * 4u], words, sizeof(words));
            }
            clearParams[32u] = static_cast<float>(clearDepth);

            void *paramCpu = nullptr;
            uint64_t paramVA = 0ull;
            if (!lease->arena.alloc(256ull, 256ull, arenaOps, paramCpu, paramVA)) {
                return gm::native::mtl::make_native_objc_error(4, @"meta clear param arena alloc failed");
            }
            std::memcpy(paramCpu, clearParams, sizeof(clearParams));

            uint64_t clearStVA = zeroPageVA;
            if (clearMeta->fs_uses_stage_table) {
                void *clearStCpu = nullptr;
                if (!lease->arena.alloc(kStageTableAllocBytes, 256ull, arenaOps, clearStCpu, clearStVA)) {
                    return gm::native::mtl::make_native_objc_error(4, @"meta clear stage table arena alloc failed");
                }
                uint64_t bvas[gm::native::mtl::kMaxBufferBindings] = {};
                uint32_t blens[gm::native::mtl::kMaxBufferBindings] = {};
                bvas[0] = paramVA;
                blens[0] = sizeof(clearParams);
                populate_stage_table(static_cast<uint8_t *>(clearStCpu), zeroPageVA, 0ull,
                                     bvas, blens, nullptr, 0u, nullptr, 0u);
            }

            gm::native::NativeGfxSubpassSpec csp;
            csp.screen_scissor = {0u, 0u, targetW, targetH};
            csp.initial_viewport = {0.0f, 0.0f, static_cast<float>(targetW), static_cast<float>(targetH), 0.0f, 1.0f, true};
            csp.initial_scissor = {0u, 0u, targetW, targetH};
            csp.initial_raster = gm_native_gfx_default_metal_raster_state();
            csp.initial_depth_stencil = default_depth_stencil_state();
            csp.initial_depth_stencil.depth_test_enable = needGpuDepthClear;
            csp.initial_depth_stencil.depth_write_enable = needGpuDepthClear;
            csp.initial_depth_stencil.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
            csp.initial_depth_stencil.ps_exports_depth = needGpuDepthClear;
            csp.initial_depth_stencil.early_z_enable = false;
            csp.initial_pipeline = meta_to_gfx_pso(*clearMeta, targetSamples);

            csp.color_targets.resize(gm::native::mtl::kGfx12MaxColorTargets);
            const gm_native_gfx_blend_state_t opaqueBlend = {false, 1, 0, 0, 1, 0, 0, 0xFu};
            for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
                if ((gpuClearColorMask & (1u << i)) != 0u) {
                    csp.color_targets[i] = buildColorTarget(colors[i], opaqueBlend);
                }
            }
            if (needGpuDepthClear && effDepthTex) {
                csp.has_depth_target = true;
                csp.depth_target = buildDepthTarget();
                csp.hiz_is_meta_op = csp.depth_target.hiz_enabled;
            }

            for (uint32_t clearOff = 0u; clearOff <= maxAmpLayerOff; ++clearOff) {
                gm::native::NativeGfxDrawCall cdraw;
                cdraw.kind = gm::native::NativeGfxDrawKind::Auto;
                cdraw.prim_type = GM_NATIVE_PRIM_TRILIST;
                cdraw.vertex_count = 3u;
                cdraw.instance_count = 1u;
                cdraw.has_rt_slice_offset = (clearOff != 0u);
                cdraw.rt_slice_offset = clearOff;
                cdraw.gs_user_data = {static_cast<uint32_t>(zeroPageVA & 0xFFFFFFFFull),
                                      static_cast<uint32_t>(zeroPageVA >> 32), 0u, 0u, 0u, 0u, 0u, 0u};
                cdraw.ps_user_data = {static_cast<uint32_t>(clearStVA & 0xFFFFFFFFull),
                                      static_cast<uint32_t>(clearStVA >> 32), 0u, 0u};
                for (uint8_t k = 0u; k < clearMeta->fs_inline_count; ++k) {
                    const uint64_t va = (clearMeta->fs_inline_slots[k] == 0u) ? paramVA : zeroPageVA;
                    cdraw.ps_user_data.push_back(static_cast<uint32_t>(va & 0xFFFFFFFFull));
                    cdraw.ps_user_data.push_back(static_cast<uint32_t>(va >> 32));
                }
                csp.draws.push_back(std::move(cdraw));
            }
            batchSpec.subpasses.push_back(std::move(csp));
        }

        /* 2b. Subpass: GPU stencil clear via cached fullscreen triangle VS. */
        if (needGpuStencilClear && effDepthTex) {
            const auto *stencilVs = get_stencil_clear_vs_pipeline(*core, gfxFamily, err);
            if (!stencilVs || !stencilVs->valid) {
                return gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"stencil clear VS compile/upload failed: %s", err.c_str()]);
            }

            gm::native::NativeGfxSubpassSpec ssp;
            ssp.screen_scissor = {0u, 0u, targetW, targetH};
            ssp.initial_viewport = {0.0f, 0.0f, static_cast<float>(targetW), static_cast<float>(targetH), 0.0f, 1.0f, true};
            ssp.initial_scissor = {0u, 0u, targetW, targetH};
            ssp.initial_raster = gm_native_gfx_default_metal_raster_state();
            ssp.initial_depth_stencil = default_depth_stencil_state();
            ssp.initial_depth_stencil.depth_test_enable = false;
            ssp.initial_depth_stencil.depth_write_enable = false;
            ssp.initial_depth_stencil.stencil_enable = true;
            ssp.initial_depth_stencil.front_stencil = {
                GM_NATIVE_CMP_ALWAYS, GM_NATIVE_STENCIL_KEEP, GM_NATIVE_STENCIL_KEEP,
                GM_NATIVE_STENCIL_REPLACE, 0xFFu, 0xFFu, static_cast<uint8_t>(clearStencil & 0xFFu)};
            ssp.initial_depth_stencil.back_stencil = ssp.initial_depth_stencil.front_stencil;
            ssp.initial_pipeline = meta_to_gfx_pso(*stencilVs, targetSamples);
            ssp.has_depth_target = true;
            ssp.depth_target = buildDepthTarget();
            ssp.hiz_is_meta_op = false;

            for (uint32_t clearOff = 0u; clearOff <= maxAmpLayerOff; ++clearOff) {
                gm::native::NativeGfxDrawCall sdraw;
                sdraw.kind = gm::native::NativeGfxDrawKind::Auto;
                sdraw.prim_type = GM_NATIVE_PRIM_TRILIST;
                sdraw.vertex_count = 3u;
                sdraw.instance_count = 1u;
                sdraw.has_rt_slice_offset = (clearOff != 0u);
                sdraw.rt_slice_offset = clearOff;
                sdraw.gs_user_data = {static_cast<uint32_t>(zeroPageVA & 0xFFFFFFFFull),
                                      static_cast<uint32_t>(zeroPageVA >> 32), 0u, 0u, 0u, 0u, 0u, 0u};
                ssp.draws.push_back(std::move(sdraw));
            }
            batchSpec.subpasses.push_back(std::move(ssp));
        }

        /* 3. Subpass: Main draws with dirty-bit state short-circuit and stage-table caching. */
        if (hasRealDraw) {
            const bool hasGfxDraw = (firstDrawIdx < draws.size());
            const RecordedDraw &firstDraw = hasGfxDraw ? draws[firstDrawIdx] : draws[0];
            gm::native::NativeGfxSubpassSpec msp;
            const uint64_t heapVal = core->resourceHeap.user_value(zeroPageVA);
            msp.screen_scissor = {0u, 0u, targetW, targetH};
            msp.initial_viewport = hasGfxDraw
                ? firstDraw.viewport
                : gm_native_gfx_viewport_t{0.0f, 0.0f, static_cast<float>(targetW), static_cast<float>(targetH), 0.0f, 1.0f, true};
            msp.initial_scissor = hasGfxDraw
                ? firstDraw.scissor
                : gm_native_gfx_scissor_t{0u, 0u, targetW, targetH};
            msp.initial_raster = hasGfxDraw
                ? firstDraw.raster
                : gm_native_gfx_default_metal_raster_state();
            msp.initial_depth_stencil = hasGfxDraw
                ? firstDraw.depthStencil
                : default_depth_stencil_state();
            msp.hiz_is_meta_op = false;
            msp.sample_positions = samplePositions;
            msp.bare_sample_count = targetSamples;

            if (hasGfxDraw && firstDraw.meshPipeline) {
                msp.initial_pipeline = [firstDraw.meshPipeline gmGfxPipelineState];
                msp.initial_baked_pso_pm4 = nullptr;
            } else if (hasGfxDraw && firstDraw.pipeline) {
                GarnetNativeRenderPipelineState *firstPso = firstDraw.pipeline;
                msp.initial_pipeline = [firstPso gmGfxPipelineState];
                msp.initial_baked_pso_pm4 = &[firstPso gmBakedPipelinePm4];
            }

            msp.color_targets.resize(gm::native::mtl::kGfx12MaxColorTargets);
            gm::native::mtl::GfxColorTargetList passColorTargets = {};
            uint32_t colorEnableMask = 0u;
            gm_native_gfx_blend_state_t initBlends[gm::native::mtl::kGfx12MaxColorTargets] = {};
            for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
                if (colors[i].enabled && colors[i].texture) {
                    gm_native_gfx_blend_state_t blend = {false, 1, 0, 0, 1, 0, 0, 0xFu};
                    if (hasGfxDraw && firstDraw.meshPipeline) {
                        blend = [firstDraw.meshPipeline gmBlendForAttachment:i];
                    } else if (hasGfxDraw && firstDraw.pipeline) {
                        blend = [firstDraw.pipeline gmBlendForAttachment:i];
                    }
                    msp.color_targets[i] = buildColorTarget(colors[i], blend);
                    passColorTargets[i] = msp.color_targets[i];
                    initBlends[i] = blend;
                    colorEnableMask |= (1u << i);
                }
            }
            if (effDepthTex) {
                const auto zt = buildDepthTarget();
                if (zt.format != GM_NATIVE_FMT_INVALID) {
                    msp.has_depth_target = true;
                    msp.depth_target = zt;
                }
            }

            for (size_t di = 0; di < draws.size(); ++di) {
                if (is_pseudo_draw_kind(draws[di].call.kind) ||
                    draws[di].call.kind == gm::native::NativeGfxDrawKind::TileDispatch) {
                    continue;
                }
                if (draws[di].pipeline) {
                    batchSpec.required_scratch_bytes_per_wave = std::max(
                        batchSpec.required_scratch_bytes_per_wave,
                        [draws[di].pipeline gmMaxScratchBytesPerWave]);
                } else if (draws[di].meshPipeline) {
                    batchSpec.required_scratch_bytes_per_wave = std::max(
                        batchSpec.required_scratch_bytes_per_wave,
                        [draws[di].meshPipeline gmMaxScratchBytesPerWave]);
                    if (draws[di].call.has_task_shader) {
                        batchSpec.required_task_scratch_bytes_per_wave = std::max(
                            batchSpec.required_task_scratch_bytes_per_wave,
                            draws[di].call.task_shader.scratch_bytes_per_wave);
                    }
                }
            }

            /* Buffers the expanded commands read, alive until the pass completes. */
            NSMutableArray *icbBuffers = [NSMutableArray array];
            submitOut.retained_objects.push_back(icbBuffers);
            if (std::any_of(draws.begin(), draws.end(), [](const auto &rd) { return rd.icb != nullptr; })) {
                batchSpec.required_scratch_bytes_per_wave =
                    std::max(batchSpec.required_scratch_bytes_per_wave,
                             gm::native::mtl::render_icb_max_scratch(*core));
            }

            auto pipeKeyFor = [](const RecordedDraw &rd) -> uint64_t {
                return rd.meshPipeline
                           ? reinterpret_cast<uint64_t>((__bridge const void *)rd.meshPipeline)
                           : reinterpret_cast<uint64_t>((__bridge const void *)rd.pipeline);
            };

            gm::native::RenderDirtyStateTracker dirtyTracker;
            if (hasGfxDraw) {
                dirtyTracker.seed_initial(
                    pipeKeyFor(firstDraw),
                    msp.initial_viewport, msp.initial_scissor,
                    msp.initial_raster, msp.initial_depth_stencil,
                    colorEnableMask, initBlends);
            } else {
                dirtyTracker.reset();
            }

            gm::native::StageTableReuseCache objStCache;
            gm::native::StageTableReuseCache vsStCache;
            gm::native::StageTableReuseCache fsStCache;

            uint32_t curBinding = gm::native::kColorMapIdentity; /* the attachment in each color slot */
            uint32_t writtenColorSlots = 0u; /* physical RT slots written since last CB flush */

            pools->scratchMainDraws.clear();
            for (size_t di = 0; di < draws.size(); ++di) {
                const auto &rd = draws[di];
                if (rd.call.kind == gm::native::NativeGfxDrawKind::TimestampSample ||
                    rd.call.kind == gm::native::NativeGfxDrawKind::Barrier) {
                    if (rd.call.kind == gm::native::NativeGfxDrawKind::Barrier && rd.call.barrier_flush_cb)
                        writtenColorSlots = 0u;
                    pools->scratchMainDraws.push_back(rd.call);
                    continue;
                }
                if (rd.call.kind == gm::native::NativeGfxDrawKind::OcclusionBegin ||
                    rd.call.kind == gm::native::NativeGfxDrawKind::OcclusionEnd) {
                    if (!occState || occState->va == 0ull || occState->rbCount == 0u) {
                        return gm::native::mtl::make_native_objc_error(
                            4, @"occlusion query scratch buffer missing during render encode");
                    }
                    gm::native::NativeGfxDrawCall qcall = rd.call;
                    qcall.occlusion_va = occState->va +
                                         static_cast<uint64_t>(rd.occlusionQueryIndex) *
                                             gm_native_occlusion_query_bytes(occState->rbCount);
                    pools->scratchMainDraws.push_back(std::move(qcall));
                    continue;
                }
                if (rd.call.kind == gm::native::NativeGfxDrawKind::TileDispatch) {
                    void *tStCpu = nullptr;
                    uint64_t tStVA = 0ull;
                    if (!lease->arena.alloc(kStageTableAllocBytes, 256ull, arenaOps, tStCpu, tStVA)) {
                        return gm::native::mtl::make_native_objc_error(
                            4, @"tile stage table arena alloc failed");
                    }
                    populate_stage_table(
                        static_cast<uint8_t *>(tStCpu), zeroPageVA, logVA,
                        rd.vsBufVAs, rd.vsBufLens,
                        pools->texPool.slice_data(rd.vsTextures),
                        pools->texPool.slice_count(rd.vsTextures),
                        pools->sampPool.slice_data(rd.vsSamplers),
                        pools->sampPool.slice_count(rd.vsSamplers));
                    if (rd.tilePipeline) {
                        NSError *sampErr = nil;
                        if (![rd.tilePipeline gmWriteInlineSamplers:tStCpu core:*core error:&sampErr]) {
                            return sampErr ?: gm::native::mtl::make_native_objc_error(
                                4, @"tile inline sampler pack failed");
                        }
                    }
                    gm::native::NativeGfxDrawCall tcall = rd.call;
                    std::string terr;
                    if (gm::native::pack_tile_stage_table_imageblock(
                            static_cast<uint8_t *>(tStCpu), tcall.tile_plan.imageblock, &terr) !=
                        gm::native::TileStatus::Ok) {
                        return gm::native::mtl::make_native_objc_error(
                            5, [NSString stringWithFormat:@"tile stage-table pack failed: %s",
                                                          terr.c_str()]);
                    }
                    tcall.tile_req.fb_width = targetW;
                    tcall.tile_req.fb_height = targetH;
                    tcall.tile_req.fb_layers = 1u;
                    const uint32_t tw = tcall.tile_plan.imageblock.tile_width ? tcall.tile_plan.imageblock.tile_width : 16u;
                    const uint32_t th = tcall.tile_plan.imageblock.tile_height ? tcall.tile_plan.imageblock.tile_height : 16u;
                    const uint32_t gx = (targetW + tw - 1u) / tw;
                    const uint32_t gy = (targetH + th - 1u) / th;
                    const uint32_t gz = 1u;
                    const uint32_t tx = tcall.tile_req.threads_per_tile[0] ? tcall.tile_req.threads_per_tile[0] : 1u;
                    const uint32_t ty = tcall.tile_req.threads_per_tile[1] ? tcall.tile_req.threads_per_tile[1] : 1u;
                    const uint32_t tz = tcall.tile_req.threads_per_tile[2] ? tcall.tile_req.threads_per_tile[2] : 1u;
                    const uint32_t gridSize[4] = {gx * tx, gy * ty, gz * tz, 0u};
                    const uint32_t numWg[4]    = {gx, gy, gz, 0u};
                    const uint32_t localSz[4]  = {tx, ty, tz, 0u};
                    auto *tStBytes = static_cast<uint8_t *>(tStCpu);
                    std::memcpy(tStBytes + GM_NATIVE_STAGE_TABLE_GRID_SIZE_BASE, gridSize, sizeof(gridSize));
                    std::memcpy(tStBytes + GM_NATIVE_STAGE_TABLE_NUM_WORKGROUPS_BASE, numWg, sizeof(numWg));
                    std::memcpy(tStBytes + GM_NATIVE_STAGE_TABLE_LOCAL_SIZE_BASE, localSz, sizeof(localSz));
                    uint32_t packedTileSgprs = 0u;
                    const auto tileBindings = [[rd.tilePipeline gmComputePipeline] gmBindings];
                    const uint32_t numTileBufs = std::min<uint32_t>(
                        static_cast<uint32_t>(gm::native::mtl::kMaxBufferBindings),
                        GM_NATIVE_STAGE_TABLE_MAX_BUFFERS);
                    if (!gm_native_pack_inline_user_sgprs(
                            tStVA,
                            tileBindings && tileBindings->uses_heap
                                ? heapVal : tStVA + GM_NATIVE_STAGE_TABLE_NUM_WORKGROUPS_BASE,
                            tcall.tile_plan.inline_buffer_mask, rd.vsBufVAs, numTileBufs,
                            zeroPageVA, tcall.tile_req.user_data, &packedTileSgprs)) {
                        return gm::native::mtl::make_native_objc_error(
                            5, @"tile inline user SGPR packing failed");
                    }
                    tcall.tile_req.num_user_sgprs =
                        std::max(tcall.tile_plan.num_user_sgprs, packedTileSgprs);
                    pools->scratchMainDraws.push_back(std::move(tcall));
                    dirtyTracker.reset();
                    continue;
                }
                /* A pipeline that inherits the color attachment map writes its logical colors to
                 * the attachments the map names, so the color slots are bound per draw. Embedded-
                 * pipeline ICBs bind per-pipeline color targets inside each command's state block. */
                const bool embeddedIcb = rd.icb && ![rd.icb->icb gmInheritPipelineState];
                uint32_t declaredColors = 0u;
                if (rd.colorMap != gm::native::kColorMapIdentity && !embeddedIcb) {
                    declaredColors = gm::native::render_detail::pipeline_color_map_declared(
                        rd.meshPipeline ? (id)rd.meshPipeline : (id)rd.pipeline);
                }
                uint32_t binding = gm::native::kColorMapIdentity;
                uint32_t conflict = 0u;
                if (!gm::native::color_map_binding(rd.colorMap, declaredColors, colorEnableMask, binding, conflict)) {
                    return gm::native::mtl::make_native_objc_error(
                        5, [NSString stringWithFormat:@"the color attachment map gives logical attachment %u "
                                                      "an attachment another output already writes", conflict]);
                }
                const uint32_t drawMask = gm::native::color_binding_mask(binding, colorEnableMask);
                if (binding != curBinding) {
                    auto targets = std::make_shared<std::vector<gm_native_gfx_color_target_t>>(
                        gm::native::mtl::kGfx12MaxColorTargets);
                    for (uint32_t slot = 0u; slot < gm::native::mtl::kGfx12MaxColorTargets; ++slot) {
                        if (((drawMask >> slot) & 1u) == 0u) continue;
                        const gm_native_gfx_blend_state_t blend =
                            rd.meshPipeline ? [rd.meshPipeline gmBlendForAttachment:slot]
                                            : [rd.pipeline gmBlendForAttachment:slot];
                        (*targets)[slot] = buildColorTarget(colors[gm::native::color_map_get(binding, slot)], blend);
                    }
                    gm::native::NativeGfxDrawCall retarget;
                    retarget.kind = gm::native::NativeGfxDrawKind::ColorTargets;
                    retarget.color_targets = std::move(targets);
                    pools->scratchMainDraws.push_back(std::move(retarget));
                    curBinding = binding;
                    writtenColorSlots = 0u;
                    dirtyTracker.reset();
                    fsStCache.reset();
                }
                /* An indirect command buffer may bring its own pipeline. */
                uint32_t colorFetch = rd.meshPipeline ? [rd.meshPipeline gmGfxPipelineState].ps_color_fetch_mask
                                      : rd.pipeline   ? [rd.pipeline gmGfxPipelineState].ps_color_fetch_mask : 0u;
                if (rd.icb && ![rd.icb->icb gmInheritPipelineState])
                    colorFetch = gm::native::mtl::render_icb_color_fetch_mask(*core);
                if (colorFetch != 0u) {
                    const uint32_t fetchPhys = gm::native::render_detail::color_fetch_phys_mask(colorFetch, binding);
                    if ((writtenColorSlots & fetchPhys) != 0u) {
                        /* Flush CB only (no DB, no VGT, no PFP) when a prior draw wrote a fetched target. */
                        gm::native::NativeGfxDrawCall flush;
                        flush.kind = gm::native::NativeGfxDrawKind::Barrier;
                        flush.barrier_flush_cb = true;
                        flush.barrier_flush_db = false;
                        flush.barrier_sync_pfp = false;
                        pools->scratchMainDraws.push_back(std::move(flush));
                        writtenColorSlots &= ~fetchPhys;
                    }
                }
                const uint32_t ampLoop = (rd.ampCount > 1u) ? rd.ampCount : 1u;
                const auto *vpSlice = pools->vpPool.slice_data(rd.extraViewports);
                const uint32_t vpCount = pools->vpPool.slice_count(rd.extraViewports);
                const auto *scSlice = pools->scPool.slice_data(rd.extraScissors);
                const uint32_t scCount = pools->scPool.slice_count(rd.extraScissors);
                /* The viewport, scissor and layer of one amplification view. */
                uint32_t layerOff = 0u, ampVpOff = 0u;
                auto selectView = [&](uint32_t ampId, gm::native::NativeGfxDrawCall &call,
                                      gm_native_gfx_viewport_t &effVp,
                                      gm_native_gfx_scissor_t &effSc) -> NSError * {
                    layerOff = 0u;
                    ampVpOff = 0u;
                    if (ampLoop > 1u) {
                        const uint32_t vpOff = rd.ampMappings[ampId].viewport_array_index_offset;
                        layerOff = rd.ampMappings[ampId].render_target_array_index_offset;
                        if (vpOff >= vpCount) {
                            return gm::native::mtl::make_native_objc_error(
                                5, @"vertex amplification viewportArrayIndexOffset out of bounds");
                        }
                        effVp = vpSlice[vpOff];
                        ampVpOff = vpOff;
                        if (scCount > 1u) {
                            if (vpOff >= scCount) {
                                return gm::native::mtl::make_native_objc_error(
                                    5, @"vertex amplification scissor index out of bounds");
                            }
                            effSc = scSlice[vpOff];
                        }
                        call.has_rt_slice_offset = (layerOff != 0u);
                        call.rt_slice_offset = layerOff;
                    }
                    return nil;
                };

                if (rd.icb) {
                    /* The expanded commands run once per view with that view's state. */
                    for (uint32_t ampId = 0u; ampId < ampLoop; ++ampId) {
                        gm::native::NativeGfxDrawCall icall = rd.call;
                        gm_native_gfx_viewport_t effVp = rd.viewport;
                        gm_native_gfx_scissor_t effSc = rd.scissor;
                        if (NSError *viewError = selectView(ampId, icall, effVp, effSc)) return viewError;
                        icall.viewport = effVp;
                        icall.has_viewport = true;
                        icall.scissor = effSc;
                        icall.has_scissor = true;
                        for (uint32_t vi = 1u; ampLoop > 1u && ampVpOff + vi < std::max(vpCount, scCount); ++vi) {
                            const uint32_t at = ampVpOff + vi;
                            icall.more_viewports.push_back(at < vpCount ? vpSlice[at] : effVp);
                            icall.more_scissors.push_back(at < scCount ? scSlice[at] : effSc);
                        }
                        icall.has_blend_constants = rd.hasBlendConstants;
                        std::memcpy(icall.blend_constants, rd.blendConstants, sizeof(rd.blendConstants));
                        gm::native::mtl::bind_render_icb_prepare(core, rd, drawMask, colorEnableMask,
                                                                 rd.colorMap, passColorTargets,
                                                                 heapVal, zeroPageVA, ampId, colors,
                                                                 binding, layerOff, icbBuffers, icall);
                        pools->scratchMainDraws.push_back(std::move(icall));
                    }
                    if (embeddedIcb && rd.colorMap != gm::native::kColorMapIdentity) {
                        /* Embedded pipelines may have rebound color slots; force the next draw to rebind. */
                        curBinding = 0xEEEEEEEEu;
                        fsStCache.reset();
                    }
                    dirtyTracker.reset();
                    continue;
                }

                const uint64_t pipeKey = pipeKeyFor(rd);
                gm_native_gfx_blend_state_t curBlends[gm::native::mtl::kGfx12MaxColorTargets] = {};
                if (drawMask != 0u) {
                    for (uint32_t bi = 0u; bi < gm::native::mtl::kGfx12MaxColorTargets; ++bi) {
                        if ((drawMask & (1u << bi)) != 0u) {
                            curBlends[bi] = rd.meshPipeline
                                                ? [rd.meshPipeline gmBlendForAttachment:bi]
                                                : [rd.pipeline gmBlendForAttachment:bi];
                        }
                    }
                }

                for (uint32_t ampId = 0u; ampId < ampLoop; ++ampId) {
                    gm::native::NativeGfxDrawCall call = rd.call;
                    gm_native_gfx_viewport_t effVp = rd.viewport;
                    gm_native_gfx_scissor_t effSc = rd.scissor;
                    if (NSError *viewError = selectView(ampId, call, effVp, effSc)) return viewError;

                    const uint32_t dirty = dirtyTracker.diff_draw(
                        pipeKey, effVp, effSc, rd.raster, rd.depthStencil,
                        rd.hasBlendConstants, rd.blendConstants,
                        drawMask, curBlends);

                    call.viewport = effVp;
                    call.has_viewport = (dirty & gm::native::kRenderDirtyViewport) != 0u;
                    call.scissor = effSc;
                    call.has_scissor = (dirty & gm::native::kRenderDirtyScissor) != 0u;
                    /* A viewport index the shader writes counts from the view's offset. */
                    for (uint32_t vi = 1u; ampVpOff + vi < std::max(vpCount, scCount); ++vi) {
                        const uint32_t at = ampVpOff + vi;
                        call.more_viewports.push_back(at < vpCount ? vpSlice[at] : effVp);
                        call.more_scissors.push_back(at < scCount ? scSlice[at] : effSc);
                    }
                    call.raster = rd.raster;
                    call.has_raster = (dirty & gm::native::kRenderDirtyRaster) != 0u;
                    call.depth_stencil = rd.depthStencil;
                    call.has_depth_stencil = (dirty & gm::native::kRenderDirtyDepthStencil) != 0u;
                    call.has_blend_constants = (dirty & gm::native::kRenderDirtyBlendConst) != 0u;
                    if (call.has_blend_constants) {
                        std::memcpy(call.blend_constants, rd.blendConstants, sizeof(rd.blendConstants));
                    }
                    if ((dirty & gm::native::kRenderDirtyPipeline) != 0u) {
                        call.has_pipeline = true;
                        if (rd.meshPipeline) {
                            call.pipeline = [rd.meshPipeline gmGfxPipelineState];
                            call.baked_pso_pm4 = nullptr;
                        } else {
                            call.pipeline = [rd.pipeline gmGfxPipelineState];
                            call.baked_pso_pm4 = &[rd.pipeline gmBakedPipelinePm4];
                        }
                    }
                    if ((dirty & gm::native::kRenderDirtyColorBlends) != 0u) {
                        call.has_color_blends = true;
                        std::memcpy(call.color_blends, curBlends, sizeof(curBlends));
                    }

                    /* Optional Object/Task stage user SGPRs. */
                    if (call.has_task_shader && rd.meshPipeline) {
                        if (!core->gfxRunner->ensure_task_rings(
                                [rd.meshPipeline gmPayloadMemoryLength], err)) {
                            return gm::native::mtl::make_native_objc_error(
                                4, [NSString stringWithFormat:@"task ring alloc failed: %s", err.c_str()]);
                        }
                        uint64_t objStVA = zeroPageVA;
                        if ([rd.meshPipeline gmObjectUsesStageTable]) {
                            if (objStCache.can_reuse(pipeKey, rd.objBindVer, ampId)) {
                                objStVA = objStCache.stage_table_va;
                            } else {
                                void *oStCpu = nullptr;
                                if (!lease->arena.alloc(kStageTableAllocBytes, 256ull, arenaOps, oStCpu, objStVA)) {
                                    return gm::native::mtl::make_native_objc_error(4, @"Object stage table arena alloc failed");
                                }
                                populate_stage_table(
                                    static_cast<uint8_t *>(oStCpu), zeroPageVA, logVA,
                                    rd.objBufVAs, rd.objBufLens,
                                    pools->texPool.slice_data(rd.objTextures),
                                    pools->texPool.slice_count(rd.objTextures),
                                    pools->sampPool.slice_data(rd.objSamplers),
                                    pools->sampPool.slice_count(rd.objSamplers));
                                [rd.meshPipeline gmWriteObjectInlineSamplers:oStCpu];
                                objStCache.record(pipeKey, rd.objBindVer, objStVA, ampId);
                            }
                        }
                        uint64_t nwgVA = zeroPageVA;
                        if (call.kind == gm::native::NativeGfxDrawKind::MeshDirect) {
                            void *nwgCpu = nullptr;
                            if (!lease->arena.alloc(16ull, 16ull, arenaOps, nwgCpu, nwgVA)) {
                                return gm::native::mtl::make_native_objc_error(4, @"Object num_work_groups arena alloc failed");
                            }
                            const uint32_t dims[4] = {
                                call.task_grid_dims[0], call.task_grid_dims[1], call.task_grid_dims[2], 0u
                            };
                            std::memcpy(nwgCpu, dims, sizeof(dims));
                        } else if (call.kind == gm::native::NativeGfxDrawKind::MeshIndirect) {
                            nwgVA = call.task_indirect_desc.indirect_data_va;
                        }
                        const uint64_t taskRingOffVA = core->gfxRunner->task_ring_offsets_va();
                        call.task_user_data = {
                            static_cast<uint32_t>(objStVA & 0xFFFFFFFFull),
                            static_cast<uint32_t>(objStVA >> 32),
                            static_cast<uint32_t>(heapVal & 0xFFFFFFFFull),
                            static_cast<uint32_t>(heapVal >> 32),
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
                    /* A culling vertex shader reads the draw's raster and viewport state. */
                    gm::air::GmNggCullState cullState{};
                    if (!rd.meshPipeline && rd.pipeline && [rd.pipeline gmGfxPipelineState].ngg_culling) {
                        cullState = gm::native::ngg_cull_state_for_draw(
                            rd.raster, effVp, vpSlice, vpCount, targetSamples, samplePositions.count != 0u);
                    }
                    if (usesGsSt || ampLoop > 1u) {
                        if (vsStCache.can_reuse(pipeKey, rd.vsBindVer, ampId,
                                                gm::native::ngg_cull_reuse_key(cullState))) {
                            vsStVA = vsStCache.stage_table_va;
                        } else {
                            void *stCpu = nullptr;
                            if (!lease->arena.alloc(kStageTableAllocBytes, 256ull, arenaOps, stCpu, vsStVA)) {
                                return gm::native::mtl::make_native_objc_error(4, @"VS/Mesh stage table arena alloc failed");
                            }
                            populate_stage_table(
                                static_cast<uint8_t *>(stCpu), zeroPageVA, logVA,
                                rd.vsBufVAs, rd.vsBufLens,
                                pools->texPool.slice_data(rd.vsTextures),
                                pools->texPool.slice_count(rd.vsTextures),
                                pools->sampPool.slice_data(rd.vsSamplers),
                                pools->sampPool.slice_count(rd.vsSamplers));
                            std::memcpy(static_cast<uint8_t *>(stCpu) +
                                            gm::native::render_detail::kStVtxStrideBase,
                                        rd.vsStrides, sizeof(rd.vsStrides));
                            if (ampLoop > 1u) {
                                std::memcpy(
                                    static_cast<uint8_t *>(stCpu) +
                                        gm::native::mtl::kStageTableAmplificationIdOffset,
                                    &ampId, sizeof(ampId));
                            }
                            gm::native::write_stage_cull_state(static_cast<uint8_t *>(stCpu), cullState);
                            if (rd.meshPipeline) {
                                [rd.meshPipeline gmWriteInlineSamplers:stCpu fragment:NO];
                            } else if (rd.pipeline) {
                                [rd.pipeline gmWriteInlineSamplers:stCpu fragment:NO];
                            }
                            vsStCache.record(pipeKey, rd.vsBindVer, vsStVA, ampId,
                                             gm::native::ngg_cull_reuse_key(cullState));
                        }
                    }
                    call.gs_user_start = 0u;
                    if (rd.meshPipeline) {
                        uint64_t meshNwgVA = zeroPageVA;
                        if (!call.has_task_shader) {
                            if (call.kind == gm::native::NativeGfxDrawKind::MeshDirect) {
                                void *mNwgCpu = nullptr;
                                if (!lease->arena.alloc(16ull, 16ull, arenaOps, mNwgCpu, meshNwgVA)) {
                                    return gm::native::mtl::make_native_objc_error(
                                        4, @"Mesh num_work_groups arena alloc failed");
                                }
                                const uint32_t mDims[4] = {
                                    call.mesh_plan.effective_grid_dims[0],
                                    call.mesh_plan.effective_grid_dims[1],
                                    call.mesh_plan.effective_grid_dims[2],
                                    0u,
                                };
                                std::memcpy(mNwgCpu, mDims, sizeof(mDims));
                            } else if (call.kind == gm::native::NativeGfxDrawKind::MeshIndirect &&
                                       call.mesh_indirect_desc.indirect_buffer_va != 0ull) {
                                meshNwgVA = call.mesh_indirect_desc.indirect_buffer_va +
                                            call.mesh_indirect_desc.data_offset;
                            }
                        }
                        call.gs_user_data = {
                            static_cast<uint32_t>(vsStVA & 0xFFFFFFFFull),
                            static_cast<uint32_t>(vsStVA >> 32),
                            static_cast<uint32_t>(heapVal & 0xFFFFFFFFull),
                            static_cast<uint32_t>(heapVal >> 32),
                            static_cast<uint32_t>(meshNwgVA & 0xFFFFFFFFull),
                            static_cast<uint32_t>(meshNwgVA >> 32),
                            static_cast<uint32_t>(di),
                            0u, 0u,
                        };
                    } else if (call.kind == gm::native::NativeGfxDrawKind::TessPatches ||
                               call.kind == gm::native::NativeGfxDrawKind::TessIndexedPatches) {
                        if (!core->gfxRunner->ensure_tess_rings(err)) {
                            return gm::native::mtl::make_native_objc_error(
                                4, [NSString stringWithFormat:@"tess ring alloc failed: %s", err.c_str()]);
                        }
                        const uint64_t hsRingOffVA = core->gfxRunner->tess_hs_ring_offsets_va();
                        uint32_t scaleBits = 0u;
                        std::memcpy(&scaleBits, &call.tess_factor_scale, sizeof(scaleBits));
                        call.hs_ring_offsets_va = hsRingOffVA;
                        gm::native::mtl::TessPipelineMeta tessMeta{};
                        void *fetchCpu = nullptr;
                        uint64_t fetchVA = 0ull;
                        if (!gm::native::mtl::get_tess_pipeline_meta(rd.pipeline, tessMeta) ||
                            !lease->arena.alloc(kGmTessFetchTableBytes, 256ull, arenaOps, fetchCpu, fetchVA)) {
                            return gm::native::mtl::make_native_objc_error(4, @"tess fetch table arena alloc failed");
                        }
                        gm::native::mtl::write_tess_fetch_table(
                            tessMeta, fetchCpu,
                            call.kind == gm::native::NativeGfxDrawKind::TessIndexedPatches ? call.index_va : 0ull,
                            rd.vsBufVAs, rd.vsBufLens, rd.vsStrides);
                        /* HS_0..14 ABI matching GmTessCtrlUserSgprLayout; indirect draws let
                         * the CP overwrite HS_11/12 with its base vertex and instance. */
                        call.hs_user_data = {
                            static_cast<uint32_t>(hsRingOffVA & 0xFFFFFFFFull),
                            static_cast<uint32_t>(hsRingOffVA >> 32),
                            static_cast<uint32_t>(call.tess_factor_va & 0xFFFFFFFFull),
                            static_cast<uint32_t>(call.tess_factor_va >> 32),
                            static_cast<uint32_t>(call.tess_patch_index_va & 0xFFFFFFFFull),
                            static_cast<uint32_t>(call.tess_patch_index_va >> 32),
                            call.tess_factor_stride,
                            scaleBits,
                            call.tess_offchip_layout,
                            call.tess_patch_start,
                            call.tess_factor_patch_stride,
                            0u,
                            call.base_instance,
                            static_cast<uint32_t>(fetchVA & 0xFFFFFFFFull),
                            static_cast<uint32_t>(fetchVA >> 32),
                        };
                        /* Match NMA gm_mesa_compile_tess_eval_gfx12 GS_0..5 ABI:
                         * GS_0..1 = stage_table_va, GS_2..3 = tier2_heap_va,
                         * GS_4 = ac.tcs_offchip_layout, GS_5 = ngg_state. */
                        call.gs_user_data = {
                            static_cast<uint32_t>(vsStVA & 0xFFFFFFFFull),
                            static_cast<uint32_t>(vsStVA >> 32),
                            static_cast<uint32_t>(heapVal & 0xFFFFFFFFull),
                            static_cast<uint32_t>(heapVal >> 32),
                            call.tess_offchip_layout,
                            0u,
                        };
                    } else {
                        call.gs_user_data.push_back(static_cast<uint32_t>(vsStVA & 0xFFFFFFFFull));
                        call.gs_user_data.push_back(static_cast<uint32_t>(vsStVA >> 32));
                        call.gs_user_data.push_back(static_cast<uint32_t>(heapVal & 0xFFFFFFFFull));
                        call.gs_user_data.push_back(static_cast<uint32_t>(heapVal >> 32));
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
                            const uint32_t fsAmpId = ampLoop > 1u ? ampId : 0u; /* [[amplification_id]] */
                            const gm::native::StageTableState fsState = {
                                colorFetch, colorFetch ? binding : gm::native::kColorMapIdentity,
                                colorFetch ? layerOff : 0u, 0u, 0u};
                            if (fsStCache.can_reuse(pipeKey, rd.fsBindVer, fsAmpId, fsState)) {
                                fsStVA = fsStCache.stage_table_va;
                            } else {
                                void *stCpu = nullptr;
                                if (!lease->arena.alloc(kStageTableAllocBytes, 256ull, arenaOps, stCpu, fsStVA)) {
                                    return gm::native::mtl::make_native_objc_error(4, @"FS stage table arena alloc failed");
                                }
                                populate_stage_table(
                                    static_cast<uint8_t *>(stCpu), zeroPageVA, logVA,
                                    rd.fsBufVAs, rd.fsBufLens,
                                    pools->texPool.slice_data(rd.fsTextures),
                                    pools->texPool.slice_count(rd.fsTextures),
                                    pools->sampPool.slice_data(rd.fsSamplers),
                                    pools->sampPool.slice_count(rd.fsSamplers));
                                gm::native::render_detail::write_stage_sample_positions(
                                    static_cast<uint8_t *>(stCpu), samplePositions, targetSamples);
                                std::memcpy(static_cast<uint8_t *>(stCpu) +
                                                gm::native::mtl::kStageTableAmplificationIdOffset,
                                            &fsAmpId, sizeof(fsAmpId));
                                if (!write_color_inputs(static_cast<uint8_t *>(stCpu), colorFetch, colors, binding,
                                                        layerOff)) {
                                    return gm::native::mtl::make_native_objc_error(
                                        5, @"a color target cannot be read by the fragment function");
                                }
                                if (rd.meshPipeline) {
                                    [rd.meshPipeline gmWriteInlineSamplers:stCpu fragment:YES];
                                } else if (rd.pipeline) {
                                    [rd.pipeline gmWriteInlineSamplers:stCpu fragment:YES];
                                }
                                fsStCache.record(pipeKey, rd.fsBindVer, fsStVA, fsAmpId, fsState);
                            }
                        }
                        call.ps_user_start = 0u;
                        call.ps_user_data.push_back(static_cast<uint32_t>(fsStVA & 0xFFFFFFFFull));
                        call.ps_user_data.push_back(static_cast<uint32_t>(fsStVA >> 32));
                        call.ps_user_data.push_back(static_cast<uint32_t>(heapVal & 0xFFFFFFFFull));
                        call.ps_user_data.push_back(static_cast<uint32_t>(heapVal >> 32));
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

                    const bool resetDirtyAfterSpecial =
                        (call.kind == gm::native::NativeGfxDrawKind::MeshDirect ||
                         call.kind == gm::native::NativeGfxDrawKind::MeshIndirect ||
                         call.kind == gm::native::NativeGfxDrawKind::TessPatches ||
                         call.kind == gm::native::NativeGfxDrawKind::TessIndexedPatches);
                    pools->scratchMainDraws.push_back(std::move(call));
                    writtenColorSlots |= (rd.icb ? colorEnableMask : gm::native::render_detail::color_fetch_phys_mask(drawMask, binding));
                    if (resetDirtyAfterSpecial) {
                        /* Mesh/tess draws reset backend shadow state (and 2-pass splits
                         * swap pass-1 shader regs), so invalidate upper dirty cache
                         * so the next draw re-emits even an identical pipeline. */
                        dirtyTracker.reset();
                    }
                }
            }
            msp.draws.swap(pools->scratchMainDraws);
            poolsGuard.mainSubpassIndex = batchSpec.subpasses.size();
            batchSpec.subpasses.push_back(std::move(msp));
        }

        /* 4. Subpass(es): Real MSAA resolve passes (2x/4x/8x -> 1x resolveTexture via GFX12 txf_ms). */
        if (anyResolve) {
            for (const auto &src : resolveSources) {
                const auto &ct = colors[src.target];
                const auto cfmt = static_cast<GmColorAttachmentFormat>(
                    gm::native::mtl::mtl_format_to_color_attachment_fmt(
                        static_cast<uint32_t>(ct.resolveTexture.pixelFormat)));
                const auto *resMeta = get_resolve_meta_pipeline(
                    *core, gfxFamily, targetSamples, cfmt, err);
                if (!resMeta || !resMeta->valid) {
                    return gm::native::mtl::make_native_objc_error(
                        3, [NSString stringWithFormat:@"MSAA resolve compile failed: %s", err.c_str()]);
                }

                void *rStCpu = nullptr;
                uint64_t rStVA = 0ull;
                if (!lease->arena.alloc(kStageTableAllocBytes, 256ull, arenaOps, rStCpu, rStVA)) {
                    return gm::native::mtl::make_native_objc_error(4, @"MSAA resolve stage table arena alloc failed");
                }
                uint64_t bvas[gm::native::mtl::kMaxBufferBindings] = {};
                uint32_t blens[gm::native::mtl::kMaxBufferBindings] = {};
                const std::pair<uint32_t, GarnetNativeTexture *> rTexPair{0u, src.view};
                populate_stage_table(static_cast<uint8_t *>(rStCpu), zeroPageVA, 0ull,
                                     bvas, blens, &rTexPair, 1u, nullptr, 0u);

                const auto &rsl = [ct.resolveTexture gmSurfaceLayout];
                gm::native::NativeGfxSubpassSpec rsp;
                rsp.screen_scissor = {0u, 0u, targetW, targetH};
                rsp.initial_viewport = {0.0f, 0.0f, static_cast<float>(targetW), static_cast<float>(targetH), 0.0f, 1.0f, true};
                rsp.initial_scissor = {0u, 0u, targetW, targetH};
                rsp.initial_raster = gm_native_gfx_default_metal_raster_state();
                rsp.initial_depth_stencil = default_depth_stencil_state();
                rsp.initial_pipeline = meta_to_gfx_pso(*resMeta, 1u);
                rsp.has_depth_target = false;
                rsp.hiz_is_meta_op = false;
                rsp.emit_pre_barrier_cb_db_to_tc = true;

                rsp.color_targets.resize(1);
                auto &rt = rsp.color_targets[0];
                rt.enabled = true;
                rt.format = gm::native::mtl::mtl_format_to_gfx_format(
                    static_cast<uint32_t>(ct.resolveTexture.pixelFormat));
                set_color_target_surface(rt, ct.resolveTexture, ct.resolveLevel);
                rt.slice_start = rt.slice_max = static_cast<uint32_t>(
                    [ct.resolveTexture gmRootSlice] + ct.resolveSlice) + src.layer;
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
                rdraw.ps_user_data = {static_cast<uint32_t>(rStVA & 0xFFFFFFFFull),
                                      static_cast<uint32_t>(rStVA >> 32), 0u, 0u};
                rsp.draws.push_back(std::move(rdraw));
                batchSpec.subpasses.push_back(std::move(rsp));
            }
        }

        if (!batchSpec.subpasses.empty() || !batchSpec.start_timestamps.empty() ||
            !batchSpec.end_timestamps.empty()) {
            batchSpec.waits = submitCtx.timeline_waits;
            for (const auto &ew : extraIoSurfaceWaits) {
                if (submitCtx.allow_async_render && batchSpec.waits.size() < gm::native::kTimelineMaxDeps) {
                    batchSpec.waits.push_back(ew);
                } else if (ew.event) {
                    (void)ew.event->wait(ew.value, 10000000000ull, nullptr);
                }
            }
            batchSpec.signals = submitCtx.timeline_signals;
            gm::native::flush_write_combined_store_fence();

            if (submitCtx.allow_async_render) {
                uint64_t gfxSeq = 0ull;
                const gm::native::NativeGfxSubmitResult res =
                    core->gfxRunner->submit_async(batchSpec, gfxSeq);
                if (gfxSeq != 0ull || res.comp_seqno != 0ull || res.retirement_unconfirmed) {
                    if (gfxSeq != 0ull || res.comp_seqno != 0ull) {
                        submitOut.ticket = {gm::native::PendingGpuEngine::Gfx, gfxSeq, res.comp_seqno};
                    }
                    submitOut.retirement_unconfirmed = res.retirement_unconfirmed;
                    submitOut.signal_committed = (res.ok && !batchSpec.signals.empty());
                    std::vector<GarnetNativeTexture *> ioSyncTextures;
                    gm::native::render_detail::publish_ioaccel_writes_at_submit(
                        surfaceWrites.textures,
                        submitCtx.publish_syncobj_handle,
                        submitCtx.publish_fence_value,
                        submitOut.signal_committed,
                        ioSyncTextures,
                        submitOut.has_unpublished_iosurface_write);
                    const std::vector<GarnetNativeTexture *> repitchedSyncTextures = surfaceWrites.repitchedShadows;
                    for (const auto &s : allSamples) {
                        if (s.sampleBuffer) {
                            submitOut.retained_objects.push_back(s.sampleBuffer);
                            if (res.ok && gfxSeq != 0ull) {
                                [s.sampleBuffer gmMarkSlotSampled:s.sampleIndex
                                                     gfxRetireSeq:gfxSeq];
                            }
                        }
                    }

                    /* Retain every ObjC resource referenced by this in-flight render pass
                     * until gmFinishWithError: confirms GPU retirement. */
                    for (const auto &ct : colors) {
                        if (!ct.enabled) continue;
                        if (ct.texture) {
                            submitOut.retained_objects.push_back(ct.texture);
                        }
                        if (ct.needsResolve && ct.resolveTexture) {
                            submitOut.retained_objects.push_back(ct.resolveTexture);
                        }
                    }
                    if (depthTex) submitOut.retained_objects.push_back(depthTex);
                    if (stencilTex) submitOut.retained_objects.push_back(stencilTex);
                    for (const auto &rd : draws) {
                        if (rd.pipeline) submitOut.retained_objects.push_back(rd.pipeline);
                        if (rd.meshPipeline) submitOut.retained_objects.push_back(rd.meshPipeline);
                        if (rd.tilePipeline) submitOut.retained_objects.push_back(rd.tilePipeline);
                        const uint32_t bc = pools->bufPool.slice_count(rd.retainedBuffers);
                        const auto *bp = pools->bufPool.slice_data(rd.retainedBuffers);
                        for (uint32_t i = 0u; i < bc; ++i) {
                            if (bp[i]) submitOut.retained_objects.push_back(bp[i]);
                        }
                        auto retainTexSlice = [&](gm::native::RenderSliceRange rng) {
                            const uint32_t tc = pools->texPool.slice_count(rng);
                            const auto *tp = pools->texPool.slice_data(rng);
                            for (uint32_t i = 0u; i < tc; ++i) {
                                if (tp[i].second) submitOut.retained_objects.push_back(tp[i].second);
                            }
                        };
                        retainTexSlice(rd.vsTextures);
                        retainTexSlice(rd.fsTextures);
                        retainTexSlice(rd.objTextures);
                        auto retainSampSlice = [&](gm::native::RenderSliceRange rng) {
                            const uint32_t sc = pools->sampPool.slice_count(rng);
                            const auto *sp = pools->sampPool.slice_data(rng);
                            for (uint32_t i = 0u; i < sc; ++i) {
                                if (sp[i].second) submitOut.retained_objects.push_back(sp[i].second);
                            }
                        };
                        retainSampSlice(rd.vsSamplers);
                        retainSampSlice(rd.fsSamplers);
                        retainSampSlice(rd.objSamplers);
                    }

                    /* Transfer arena lease lifetime to post_retire_block: recycled ONLY after
                     * gmWaitTickets: confirms retirement; quarantined forever on unconfirmed. */
                    leaseGuard.transferred = true;
                    auto asyncCore = core;
                    __block auto asyncLease = lease;
                    submitOut.post_retire_block = [^(BOOL confirmed) {
                        if (confirmed) {
                            __atomic_thread_fence(__ATOMIC_ACQUIRE);
                            for (GarnetNativeTexture *tex : ioSyncTextures) {
                                [tex gmSyncToIoSurfaceWithError:nil];
                            }
                            for (GarnetNativeTexture *tex : repitchedSyncTextures) {
                                [tex gmSyncToParentBuffer];
                            }
                        } else {
                            for (GarnetNativeTexture *tex : ioSyncTextures) [tex gmAbandonIoSurfaceWrite];
                            for (GarnetNativeTexture *tex : repitchedSyncTextures) [tex gmAbandonRepitchWrite];
                        }
                        std::lock_guard<std::mutex> gLock(asyncCore->gfxMutex);
                        asyncCore->renderArenaPool.release(asyncLease, confirmed != NO,
                            [&](gm::native::NativeBo &bo) {
                                if (asyncCore->gfxRunner) asyncCore->gfxRunner->free_buffer(bo);
                            });
                    } copy];
                }
                if (!res.ok) {
                    return gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"GFX12 async batched render pass failed: %s", res.error.c_str()]);
                }
                if (gfxSeq != 0ull || res.comp_seqno != 0ull || res.retirement_unconfirmed) {
                    surfaceWrites.textures.clear(); /* the retire block publishes them */
                    surfaceWrites.repitchedShadows.clear();
                    return nil;
                }
                /* Confirmed deferred submit (res.ok && seqno==0): fall through to mark
                 * samples and sync IOSurface targets back to host now. */
            } else {
                const gm::native::NativeGfxSubmitResult res = core->gfxRunner->run_render_pass(batchSpec);
                if (!res.ok) {
                    return gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"GFX12 batched render pass failed: %s", res.error.c_str()]);
                }
            }
            for (const auto &s : allSamples) {
                if (s.sampleBuffer) {
                    [s.sampleBuffer gmMarkSlotSampled:s.sampleIndex gfxRetireSeq:0ull];
                }
            }
            submitOut.signal_committed = !batchSpec.signals.empty();
        }

        /* 5. Sync IOSurface-backed render targets and resolve targets back to host (sync path). */
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        surfaceWrites.publish();
        return nil;
    } hasTaskDraws:(hasTaskDraws ? YES : NO) writesIoAccelVram:(writesIoAccelVram ? YES : NO)];

    if (occState) {
        if (NSError *failure = resolve_occlusion(_cmdBuf, *core, *occState, visibility))
            [_cmdBuf gmRecordEncodeError:failure];
    }

    for (const auto &uf : updateFences) {
        [_cmdBuf gmAppendSignalFence:uf.first generation:uf.second];
    }

    [_cmdBuf gmEndActiveEncoder:self];
    [self gmEncodeSeparateResolves:layers];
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
    d.call.tile_plan = plan;
    d.call.tile_req = req;
    if (bufVAs && bufLens) {
        std::memcpy(d.vsBufVAs, bufVAs, sizeof(d.vsBufVAs));
        std::memcpy(d.vsBufLens, bufLens, sizeof(d.vsBufLens));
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
