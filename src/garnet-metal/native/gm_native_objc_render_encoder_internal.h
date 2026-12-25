/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_render_encoder_internal.h - Render encoder state shared by
 * the encoder and its categories.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RENDER_ENCODER_INTERNAL_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RENDER_ENCODER_INTERNAL_H

#import "gm_native_objc_render_internal.h"
#import "gm_native_objc_color_map.h"
#import "gm_native_objc_counters.h"
#import "gm_native_objc_mesh.h"
#import "gm_native_objc_objects_internal.h"
#import "gm_native_objc_sync.h"
#import "gm_native_objc_tile.h"

#include "gm_native_mtl_heap_sync_state.h"
#include "gm_native_render_arena.h"

#include <array>
#include <vector>

@class GarnetNativeIndirectCommandBuffer;

namespace gm::native::mtl {
struct RenderIcbExec;
}

namespace gm::native::render_detail {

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

/* Binds the targets in mask for [[color(n)]] inputs of the fragment stage: color n is the
 * attachment binding names, from layerOff layers past its slice. */
__attribute__((visibility("hidden")))
bool write_color_inputs(uint8_t *stageTable, uint32_t mask,
                        const std::array<RecordedColorTarget, gm::native::mtl::kGfx12MaxColorTargets> &colors,
                        uint32_t binding, uint32_t layerOff);

/* A depth or stencil resolve, or a y-inverted colour resolve, run as its own pass after this one. */
struct RecordedResolve {
    GarnetNativeTexture *texture = nil;
    NSUInteger level = 0;
    NSUInteger slice = 0;
    NSUInteger filter = 0; /* MTLMultisampleDepthResolveFilter / StencilResolveFilter */
    bool yInvert = false;
};

/* Turns MTLDrawPatchIndirectArguments into hardware draw arguments ahead of the pass. */
struct PatchPrepass {
    GarnetNativeBuffer *args = nil;
    NSUInteger argsOffset = 0;
    GarnetNativeBuffer *out = nil;
    uint32_t controlPoints = 0;
    uint32_t maxPatches = 0;
    uint32_t entryBytes = 0;
    uint32_t factorBytes = 0;
    uint32_t patchStride = 0;
    uint32_t instanceStride = 0;
    bool indexed = false;
};

struct RecordedDraw {
    std::shared_ptr<gm::native::mtl::RenderIcbExec> icb; /* ExecuteIcb draws */
    GarnetNativeRenderPipelineState *pipeline = nil;
    GarnetNativeMeshRenderPipelineState *meshPipeline = nil;
    GarnetNativeTileRenderPipelineState *tilePipeline = nil;
    GarnetNativeCounterSampleBuffer *sampleBuffer = nil;
    NSUInteger sampleIndex = 0u;
    uint32_t occlusionQueryIndex = 0u;
    gm::native::NativeGfxDrawCall call;
    gm_native_gfx_viewport_t viewport = {};
    gm_native_gfx_scissor_t scissor = {};
    gm_native_gfx_raster_state_t raster = {};
    gm_native_gfx_depth_stencil_state_t depthStencil = {};
    float blendConstants[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    bool hasBlendConstants = false;

    uint64_t vsBindVer = 0ull;
    uint64_t fsBindVer = 0ull;
    uint64_t objBindVer = 0ull;
    uint64_t vsBufVAs[gm::native::mtl::kMaxBufferBindings];
    uint32_t vsBufLens[gm::native::mtl::kMaxBufferBindings];
    uint32_t vsStrides[gm::native::mtl::kMaxBufferBindings]; /* dynamic vertex strides */
    uint64_t fsBufVAs[gm::native::mtl::kMaxBufferBindings];
    uint32_t fsBufLens[gm::native::mtl::kMaxBufferBindings];
    uint64_t objBufVAs[gm::native::mtl::kMaxBufferBindings];
    uint32_t objBufLens[gm::native::mtl::kMaxBufferBindings];
    gm::native::RenderSliceRange vsTextures;
    gm::native::RenderSliceRange fsTextures;
    gm::native::RenderSliceRange objTextures;
    gm::native::RenderSliceRange vsSamplers;
    gm::native::RenderSliceRange fsSamplers;
    gm::native::RenderSliceRange objSamplers;
    gm::native::RenderSliceRange retainedBuffers;
    uint32_t ampCount = 1u;
    uint32_t colorMap = gm::native::kColorMapIdentity; /* setColorAttachmentMap: */
    gm::native::mtl::VertexAmpViewMapping ampMappings[gm::native::mtl::kMaxVertexAmpCount];
    gm::native::RenderSliceRange extraViewports;
    gm::native::RenderSliceRange extraScissors;
};

struct RenderEncoderPools : gm::native::mtl::GarnetDeviceCore::RecycledRenderPoolsHolder {
    std::vector<RecordedDraw> draws;
    gm::native::FlatSlicePool<std::pair<uint32_t, GarnetNativeTexture *>> texPool;
    gm::native::FlatSlicePool<std::pair<uint32_t, GarnetNativeSamplerState *>> sampPool;
    gm::native::FlatSlicePool<GarnetNativeBuffer *> bufPool;
    gm::native::FlatSlicePool<gm_native_gfx_viewport_t> vpPool;
    gm::native::FlatSlicePool<gm_native_gfx_scissor_t> scPool;
    std::vector<gm::native::NativeGfxDrawCall> scratchMainDraws;
    gm::native::NativeGfxRenderPassSpec batchSpec;

    RenderEncoderPools() {
        draws.reserve(1024u);
        texPool.reserve(2048u);
        sampPool.reserve(2048u);
        bufPool.reserve(4096u);
        vpPool.reserve(64u);
        scPool.reserve(64u);
        scratchMainDraws.reserve(1024u);
        batchSpec.subpasses.reserve(8u);
        usedIoSurfaceTextures.reserve(16u);
    }

    std::vector<std::pair<GarnetNativeTexture *, bool>> usedIoSurfaceTextures;

    void clear_keep_capacity() {
        draws.clear();
        texPool.clear();
        sampPool.clear();
        bufPool.clear();
        vpPool.clear();
        scPool.clear();
        scratchMainDraws.clear();
        usedIoSurfaceTextures.clear();
        for (auto &sp : batchSpec.subpasses) {
            sp.draws.clear();
            sp.color_targets.clear();
        }
        batchSpec.subpasses.clear();
        batchSpec.color_targets.clear();
        batchSpec.draws.clear();
        batchSpec.start_timestamps.clear();
        batchSpec.end_timestamps.clear();
        batchSpec.waits.clear();
        batchSpec.signals.clear();
    }
};

} // namespace gm::native::render_detail

using gm::native::render_detail::RecordedColorTarget;
using gm::native::render_detail::RenderEncoderPools;
using gm::native::render_detail::StageBindSlot;

@interface GarnetNativeRenderCommandEncoder () {
@public

    GarnetNativeCommandBuffer *_cmdBuf;
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    uint32_t _targetW;
    uint32_t _targetH;
    uint32_t _targetSamples;
    BOOL _areaLimited; /* The descriptor chose a render area smaller than, or without, attachments. */
    gm_native_gfx_sample_positions_t _samplePositions;
    uint32_t _rtArrayLen;
    std::array<RecordedColorTarget, gm::native::mtl::kGfx12MaxColorTargets> _colors;
    GarnetNativeTexture *_depthTex;
    uint32_t _depthSlice;
    uint32_t _depthLevel;
    uint32_t _stencilLevel;
    MTLLoadAction _depthLoad;
    MTLStoreAction _depthStore;
    double _clearDepth;
    GarnetNativeTexture *_stencilTex;
    uint32_t _stencilSlice;
    MTLLoadAction _stencilLoad;
    MTLStoreAction _stencilStore;
    uint32_t _clearStencil;
    std::vector<std::pair<GarnetNativeFence *, uint64_t>> _pendingUpdateFences;

    GarnetNativeRenderPipelineState *_pipeline;
    GarnetNativeMeshRenderPipelineState *_meshPipeline;
    GarnetNativeTileEncoderState *_tileState;
    gm_native_gfx_viewport_t _viewport;
    gm_native_gfx_viewport_t _viewports[gm::native::mtl::kMaxRenderViewports];
    uint32_t _viewportCount;
    gm_native_gfx_scissor_t _scissor;
    gm_native_gfx_scissor_t _scissors[gm::native::mtl::kMaxRenderViewports];
    uint32_t _scissorCount;
    uint32_t _ampCount;
    uint32_t _colorMapDelta; /* the map XOR the identity map */
    gm::native::mtl::VertexAmpViewMapping _ampMappings[gm::native::mtl::kMaxVertexAmpCount];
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
    uint64_t _vsBindVer;
    uint64_t _fsBindVer;
    uint64_t _objBindVer;
    int32_t _vsRtSidecarOwner;
    int32_t _fsRtSidecarOwner;
    int32_t _objRtSidecarOwner;

    std::shared_ptr<RenderEncoderPools> _pools;
    std::vector<gm::native::mtl::PassSampleRequest> _startSampleTimestamps;
    std::vector<gm::native::mtl::PassSampleRequest> _endSampleTimestamps;
    GarnetNativeBuffer *_visResultBuffer;
    std::vector<gm::native::mtl::OcclusionQueryRecord> _occQueries;
    bool _occQueryActive;
    uint32_t _occCurrentQueryIdx;
    bool _occCurrentEmittedBegin;
    BOOL _ended;
    uint32_t _vsStrides[gm::native::mtl::kMaxBufferBindings];
    bool _restartOverride;
    bool _restartEnabled;
    bool _restartIndexOverride;
    uint32_t _restartIndex;
    gm::native::render_detail::RecordedResolve _depthResolve;
    gm::native::render_detail::RecordedResolve _stencilResolve;
    std::vector<gm::native::render_detail::PatchPrepass> _patchPrepasses;
    bool _colorResolveYInvert[gm::native::mtl::kGfx12MaxColorTargets];
    bool _depthBoundsOn;
    float _depthBounds[2];
    bool _parallelChild; /* The parallel encoder takes the recorded draws; ending submits nothing. */
}
- (void)setObjectSamplerState:(nullable id)sampler atIndex:(NSUInteger)index;
- (void)setObjectVisibleFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)index;
- (void)setObjectIntersectionFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)index;
- (void)setMeshSamplerState:(nullable id)sampler atIndex:(NSUInteger)index;
- (void)setMeshVisibleFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)index;
- (void)setMeshIntersectionFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)index;
- (GarnetNativeTileEncoderState *)gmEnsureTileState;
- (void)setTileBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setTileTexture:(nullable id)texture atIndex:(NSUInteger)index;
- (void)setTileSamplerState:(nullable id)sampler atIndex:(NSUInteger)index;
- (BOOL)gmValidStageBufferIndex:(NSUInteger)index;
- (uint32_t)gmMaxAmplificationRtSlices;
- (BOOL)gmValidateAmpForCurrentDraw;
- (BOOL)gmValidateAmpWithPipelineMax:(uint32_t)psoMax;
- (void)gmEnsureOcclusionBeginEmitted;
- (void)gmSnapshotDraw:(gm::native::render_detail::RecordedDraw &)d
           extraRetain:(nullable GarnetNativeBuffer *)extraBuf;
@end

@interface GarnetNativeRenderCommandEncoder (Resolve)
/* Checks a resolve destination against its multisample source; records an error on mismatch. */
- (BOOL)gmValidResolveTarget:(GarnetNativeTexture *)target level:(NSUInteger)level
                       slice:(NSUInteger)slice source:(GarnetNativeTexture *)source;
/* Encodes the depth, stencil and y-inverted colour resolves once the main pass is recorded. */
- (void)gmEncodeSeparateResolves:(uint32_t)layers;
/* The fixed-function resolve cannot mirror, convert or copy a single sample. */
- (BOOL)gmDrawsColorResolve:(uint32_t)index;
@end

@interface GarnetNativeRenderCommandEncoder (Parallel)
/* An encoder over the same targets as self whose draws are later taken over by self. */
- (nullable GarnetNativeRenderCommandEncoder *)gmNewParallelChild:(MTLRenderPassDescriptor *)descriptor
                                                            error:(NSError * _Nullable * _Nullable)error;
/* Appends everything the ended child recorded, after what self holds. */
- (void)gmAdoptDrawsOf:(GarnetNativeRenderCommandEncoder *)child;
@end

@interface GarnetNativeRenderCommandEncoder (IndirectCommands)
/* rangeVA non-zero takes the execution range from GPU memory. */
- (void)gmExecuteRenderIcb:(nullable id)icb
                  location:(NSUInteger)location
                    length:(NSUInteger)length
                   rangeVA:(uint64_t)rangeVA
               rangeBuffer:(nullable GarnetNativeBuffer *)rangeBuffer;
- (void)gmReplayIcb:(GarnetNativeIndirectCommandBuffer *)icb range:(NSRange)range;
@end

@interface GarnetNativeRenderCommandEncoder (PatchPrepass)
/* Encodes the queued compute prepasses; the render pass itself is appended afterwards. */
- (void)gmEncodePatchPrepasses;
@end

namespace gm::native::render_detail {

/* Stack-inline pointer dedup set (0 heap allocs for <= 16 distinct sampled surfaces per pass).
 * Stores raw const void * so SmallInlineVec's trivially-copyable static_assert holds under -fobjc-arc. */
template <size_t InlineCap = 16u>
struct InlinePtrDedupSet {
    gm::native::SmallInlineVec<const void *, InlineCap> items;
    bool insert(const void *ptr) {
        for (size_t i = 0u; i < items.size(); ++i) {
            if (items[i] == ptr) return false;
        }
        items.push_back(ptr);
        return true;
    }
};

/* Map logical [[color(n)]] fetch mask through color attachment binding to physical RT slots. */
inline uint32_t color_fetch_phys_mask(uint32_t colorFetch, uint32_t binding) {
    uint32_t physMask = 0u;
    for (uint32_t s = 0u; s < gm::native::mtl::kGfx12MaxColorTargets; ++s) {
        if ((colorFetch & (1u << s)) != 0u) {
            const uint32_t phys = gm::native::color_map_get(binding, s);
            if (phys < gm::native::mtl::kGfx12MaxColorTargets) physMask |= (1u << phys);
        }
    }
    return physMask;
}

inline void record_used_iosurface_texture(
    RenderEncoderPools &pools,
    GarnetNativeTexture *tex,
    bool isWrite) {
    if (!tex || ![tex gmHasIoSurface]) return;
    GarnetNativeTexture *root = [tex gmRootTexture] ?: tex;
    for (auto &entry : pools.usedIoSurfaceTextures) {
        if (entry.first == root) {
            entry.second = entry.second || isWrite;
            return;
        }
    }
    pools.usedIoSurfaceTextures.emplace_back(root, isWrite);
}

template <typename WriteBeginFn>
inline void sync_sampled_render_surfaces(
    const RenderEncoderPools &pools,
    const gm::native::mtl::RenderPassSubmitCtx &submitCtx,
    bool &ioAccelNeedsGl2Inv,
    WriteBeginFn &&onWrite) {
    InlinePtrDedupSet<16u> syncedRoots;
    for (const auto &u : pools.usedIoSurfaceTextures) {
        GarnetNativeTexture *utex = u.first;
        if (!utex || ![utex gmHasIoSurface]) continue;
        const bool isWrite = u.second;
        GarnetNativeTexture *root = [utex gmRootTexture] ?: utex;
        if (!syncedRoots.insert((__bridge const void *)root)) continue;
        if (submitCtx.on_iosurface_use) submitCtx.on_iosurface_use(utex, isWrite);
        if (isWrite) {
            onWrite(root);
        } else {
            [utex gmBeginIoSurfaceUse:NO overwrite:NO];
        }
        if ([root gmConsumeIoAccelNeedsGl2Inv]) ioAccelNeedsGl2Inv = true;
    }
    auto syncSlice = [&](gm::native::RenderSliceRange rng) {
        const uint32_t tc = pools.texPool.slice_count(rng);
        const auto *tp = pools.texPool.slice_data(rng);
        for (uint32_t ti = 0u; ti < tc; ++ti) {
            GarnetNativeTexture *stex = tp[ti].second;
            if (!stex) continue;
            GarnetNativeTexture *root = [stex gmRootTexture] ?: stex;
            if (!syncedRoots.insert((__bridge const void *)root)) continue;
            if ([stex gmHasIoSurface]) {
                if (submitCtx.on_iosurface_use) submitCtx.on_iosurface_use(stex, false);
                [stex gmBeginIoSurfaceUse:NO overwrite:NO];
                if ([stex gmConsumeIoAccelNeedsGl2Inv]) ioAccelNeedsGl2Inv = true;
            }
            if ([stex gmIsRepitchedShadow]) [stex gmSyncFromParentBuffer];
        }
    };
    for (const auto &rd : pools.draws) {
        syncSlice(rd.vsTextures);
        syncSlice(rd.fsTextures);
        syncSlice(rd.objTextures);
    }
}

} /* namespace gm::native::render_detail */

#endif
