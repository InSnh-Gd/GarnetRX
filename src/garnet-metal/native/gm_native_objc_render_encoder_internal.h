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

#include "gm_native_mrt_selfread_pure.h"
#include "gm_native_mtl_heap_sync_state.h"
#include "gm_native_render_arena.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_set>
#include <vector>

@class GarnetNativeIndirectCommandBuffer;

namespace gm::native::mtl {
struct RenderIcbExec;
struct OcclusionQueryScratch {
    std::vector<OcclusionQueryRecord> queries;
    enum radeon_family family = CHIP_GFX1200;
    uint32_t rbCount = 0u;
    uint64_t va = 0ull;
};
} // namespace gm::native::mtl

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
inline bool render_pass_resolve_is_active(const RecordedResolve &resolve,
                                          MTLStoreAction storeAction) {
    return resolve.texture != nil &&
           (storeAction == MTLStoreActionMultisampleResolve ||
            storeAction == MTLStoreActionStoreAndMultisampleResolve);
}

struct RenderPassResolveSource {
    uint32_t target = 0u;
    uint32_t layer = 0u;
    GarnetNativeTexture *view = nil;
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

/* The buffers one shader stage sees. Draws without a new binding in between share one record. */
struct StageBufferBindings {
    uint64_t vas[gm::native::mtl::kMaxBufferBindings] = {};
    uint32_t lens[gm::native::mtl::kMaxBufferBindings] = {};
    uint32_t strides[gm::native::mtl::kMaxBufferBindings] = {}; /* dynamic vertex strides */
};
inline constexpr StageBufferBindings kNoStageBuffers{};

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
    const StageBufferBindings *vsBufs = &kNoStageBuffers; /* in RenderEncoderPools::stageBufs */
    const StageBufferBindings *fsBufs = &kNoStageBuffers;
    const StageBufferBindings *objBufs = &kNoStageBuffers;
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

/* Textures and samplers one shader stage has bound. An encoder uses few of the slots, so the
 * masks say which ones to copy and to release. */
struct StageObjectSlots {
    GarnetNativeTexture *textures[gm::native::mtl::kGfx12MaxTexBindings] = {};
    GarnetNativeSamplerState *samplers[gm::native::mtl::kGfx12MaxSamplerBindings] = {};
    uint64_t texMask[2] = {};
    uint16_t sampMask = 0u;
    static_assert(gm::native::mtl::kGfx12MaxTexBindings == 128u && gm::native::mtl::kGfx12MaxSamplerBindings == 16u);

    void set(GarnetNativeTexture *texture, NSUInteger index) {
        textures[index] = texture;
        const uint64_t bit = 1ull << (index & 63u);
        texMask[index >> 6] = texture ? (texMask[index >> 6] | bit) : (texMask[index >> 6] & ~bit);
    }
    void set(GarnetNativeSamplerState *sampler, NSUInteger index) {
        samplers[index] = sampler;
        const uint32_t bit = 1u << index;
        sampMask = static_cast<uint16_t>(sampler ? (sampMask | bit) : (sampMask & ~bit));
    }
    void clear() {
        for (uint32_t w = 0u; w < 2u; ++w)
            for (; texMask[w] != 0ull; texMask[w] &= texMask[w] - 1ull)
                textures[w * 64u + static_cast<uint32_t>(__builtin_ctzll(texMask[w]))] = nil;
        for (; sampMask != 0u; sampMask = static_cast<uint16_t>(sampMask & (sampMask - 1u)))
            samplers[__builtin_ctz(sampMask)] = nil;
    }
};

/* What one stage of the open encoder has bound, and the record its last draw used. */
struct StageBufferSlots {
    StageBindSlot slots[gm::native::mtl::kMaxBufferBindings];
    uint32_t touched = 0u; /* slots that may hold something */
    uint64_t recordedVer = 0ull;
    const StageBufferBindings *recorded = nullptr;

    void clear() {
        for (; touched != 0u; touched &= touched - 1u) slots[__builtin_ctz(touched)] = {};
        recordedVer = 0ull;
        recorded = nullptr;
    }
};

struct RenderEncoderPools : gm::native::mtl::GarnetDeviceCore::RecycledRenderPoolsHolder {
    gm::native::DrawList<RecordedDraw> draws;
    gm::native::FlatSlicePool<std::pair<uint32_t, GarnetNativeTexture *>> texPool;
    gm::native::FlatSlicePool<std::pair<uint32_t, GarnetNativeSamplerState *>> sampPool;
    gm::native::FlatSlicePool<GarnetNativeBuffer *> bufPool;
    gm::native::FlatSlicePool<gm_native_gfx_viewport_t> vpPool;
    gm::native::FlatSlicePool<gm_native_gfx_scissor_t> scPool;
    gm::native::DrawList<gm::native::NativeGfxDrawCall> scratchMainDraws;
    gm::native::NativeGfxRenderPassSpec batchSpec;

    RenderEncoderPools() {
        texPool.reserve(2048u);
        sampPool.reserve(2048u);
        bufPool.reserve(4096u);
        vpPool.reserve(64u);
        scPool.reserve(64u);
        batchSpec.subpasses.reserve(8u);
        usedIoSurfaceTextures.reserve(16u);
        usedBuffers.reserve(16u);
    }

    StageObjectSlots vsBound, fsBound, objBound;
    StageBufferSlots vsBufSlots, fsBufSlots, objBufSlots;
    gm::native::StablePool<StageBufferBindings> stageBufs;
    std::vector<std::pair<GarnetNativeTexture *, bool>> usedIoSurfaceTextures;
    std::vector<std::pair<GarnetNativeBuffer *, bool>> usedBuffers;
    bool usesUndeclaredTextures = false; /* useHeap:, or useResource: of a plain texture */
    bool usesResourceWrites = false;     /* useResource: with write access */

    void clear_keep_capacity() {
        draws.clear();
        vsBound.clear();
        fsBound.clear();
        objBound.clear();
        vsBufSlots.clear();
        fsBufSlots.clear();
        objBufSlots.clear();
        stageBufs.clear();
        texPool.clear();
        sampPool.clear();
        bufPool.clear();
        vpPool.clear();
        scPool.clear();
        scratchMainDraws.clear();
        usedIoSurfaceTextures.clear();
        usedBuffers.clear();
        usesUndeclaredTextures = usesResourceWrites = false;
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

namespace gm::native::render_detail {

using RenderPassArenaLease =
    gm::native::AsyncRenderArenaLease<gm::native::NativeBo>;

struct RenderPassCoalesceBlock;

/* Coalescing eligibility and dependency data for one recorded pass. */
struct RenderPassCoalesceMeta {
    bool hasTaskDraws = false;
    bool hasPatchPrepasses = false;
    bool hasSeparateResolves = false; /* depth, stencil, integer-format or y-inverted resolves */
    bool hasMidPassFences = false;
    bool hasFenceBoundary = false;    /* mid-pass / boundary fence wait or update */
    bool hasPerPassTimestamps = false;
    bool hasOcclusionQueries = false;
    bool hasSparseIcb = false;
    bool hasShaderWrites = false;     /* memory writes no attachment hazard covers */
    bool hasSelfReadSnapshots = false; /* MRT self-read compute copy splits this pass */
    bool writesIoAccelVram = false;
    uint32_t drawCount = 0u;
    uint32_t subpassCountEstimate = 1u;
    std::vector<GarnetNativeTexture *> writtenTextures;
    std::vector<GarnetNativeTexture *> readTextures;
    std::vector<uint64_t> writtenIoSurfaceKeys;
    std::vector<uint64_t> readIoSurfaceKeys;

    bool can_coalesce() const;
    bool has_io_surface_read(uint64_t aliasKey) const;
    bool has_io_surface_write(uint64_t aliasKey) const;
    std::vector<gm::native::RenderPassHazardRef> writeRefs, readRefs;
    bool must_split_before(const RenderPassCoalesceMeta &next) const {
        return gm::native::render_passes_need_split(writeRefs, readRefs, next.writeRefs, next.readRefs);
    }
};

/* Per-device bounded pool state for transient MRT self-read snapshot textures.
 * Owned by GarnetDevice (via ObjC associated object) and referenced weakly by
 * leases so pooled textures never create a reference cycle with GarnetDeviceCore. */
struct MrtSnapshotPoolState {
    std::mutex mutex;
    gm::native::MrtSnapshotPool<GarnetNativeTexture *> pool;
};

struct LeasedMrtSnapshot {
    gm::native::MrtSnapshotPoolKey key{};
    uint64_t bytes = 0ull;
    GarnetNativeTexture *texture = nil;
};

struct MrtSnapshotLease {
    std::weak_ptr<MrtSnapshotPoolState> poolState;
    std::vector<LeasedMrtSnapshot> snapshots;

    void return_to_pool(bool confirmed,
                        std::vector<GarnetNativeTexture *> *outDropped = nullptr) {
        std::vector<GarnetNativeTexture *> localDropped;
        std::vector<GarnetNativeTexture *> &dropped = outDropped ? *outDropped : localDropped;
        if (auto ps = poolState.lock()) {
            std::lock_guard<std::mutex> lock(ps->mutex);
            for (auto &item : snapshots) {
                if (!item.texture) continue;
                ps->pool.release(item.key, item.bytes, item.texture, confirmed, dropped);
                item.texture = nil;
            }
        } else {
            for (auto &item : snapshots) {
                if (!item.texture) continue;
                dropped.push_back(item.texture);
                item.texture = nil;
            }
        }
        snapshots.clear();
    }
};

/* Per-draw stage-table texture override redirecting an aliased read-only binding
 * to a pooled MRT snapshot (without mutating RecordedDraw's texture slices). */
struct DrawSnapshotOverride {
    uint32_t drawIndex = 0u;
    gm::native::MrtStage stage = gm::native::MrtStage::Fragment;
    uint32_t texSlot = 0u;
    GarnetNativeTexture *snapshot = nil;
};

/* Encoder state needed after the Objective-C encoder has ended. */
struct RenderPassEncoderSnapshot {
    __unsafe_unretained GarnetNativeCommandBuffer *cmdBuf = nil;
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> core;
    std::shared_ptr<RenderEncoderPools> pools;
    uint32_t drawBegin = 0u;
    uint32_t drawEnd = UINT32_MAX; /* UINT32_MAX => pools->draws.size() */
    bool ownsPoolsForRecycle = true;
    bool hasSelfReadSnapshots = false;
    std::vector<DrawSnapshotOverride> snapshotOverrides;
    std::shared_ptr<MrtSnapshotLease> snapshotLease;
    uint64_t logVA = 0ull;
    uint32_t targetW = 0u;
    uint32_t targetH = 0u;
    uint32_t targetSamples = 0u;
    uint32_t rtArrayLen = 0u;
    uint32_t resolveLayers = 1u;
    gm_native_gfx_sample_positions_t samplePositions{};
    bool areaLimited = false;
    std::array<RecordedColorTarget, gm::native::mtl::kGfx12MaxColorTargets> colors{};
    GarnetNativeTexture *depthTex = nil;
    uint32_t depthSlice = 0u;
    uint32_t depthLevel = 0u;
    uint32_t stencilLevel = 0u;
    MTLLoadAction depthLoad = MTLLoadActionDontCare;
    MTLStoreAction depthStore = MTLStoreActionDontCare;
    double clearDepth = 0.0;
    GarnetNativeTexture *stencilTex = nil;
    uint32_t stencilSlice = 0u;
    MTLLoadAction stencilLoad = MTLLoadActionDontCare;
    MTLStoreAction stencilStore = MTLStoreActionDontCare;
    uint32_t clearStencil = 0u;
    std::vector<gm::native::mtl::PassSampleRequest> startSamples;
    std::vector<gm::native::mtl::PassSampleRequest> endSamples;
    std::vector<gm::native::mtl::OcclusionQueryRecord> occQueries;
    std::vector<RenderPassResolveSource> resolveSources;
    std::array<bool, gm::native::mtl::kGfx12MaxColorTargets> colorResolveYInvert{};
    RecordedResolve depthResolve;
    RecordedResolve stencilResolve;
};

enum class RenderPassSyncState : uint8_t {
    None = 0u,
    Preparing = 1u,
    Ready = 2u,
    Failed = 3u,
};

struct RenderPassCoalesceGroup;

/* Deferred capability retained by the command buffer after the encoder ends.
 * Preparation synchronizes the pass outside gfxMutex; appending adds its
 * subpasses to a caller-owned batch under gfxMutex. */
struct RenderPassPrepareBlock {
    RenderPassCoalesceMeta meta;
    std::shared_ptr<RenderPassEncoderSnapshot> encoder;
    std::shared_ptr<gm::native::mtl::OcclusionQueryScratch> occlusion;
};

struct RenderPassRetireState {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> core;
    std::vector<std::shared_ptr<RenderPassArenaLease>> leases;
    std::vector<GarnetNativeTexture *> ioSurfaceWrites;
    std::vector<GarnetNativeTexture *> repitchedWrites;
    std::vector<std::shared_ptr<MrtSnapshotLease>> mrtSnapshots;
};

struct RenderPassCoalesceBlock {
    std::shared_ptr<const RenderPassPrepareBlock> capability; /* shared with the command buffer */
    RenderPassCoalesceGroup *group = nullptr;
    std::shared_ptr<RenderPassEncoderSnapshot> encoder;
    uint32_t blockId = 0u;
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> core;
    std::shared_ptr<RenderEncoderPools> pools;
    gm::native::mtl::RenderPassSubmitCtx submitCtx;
    std::vector<gm::native::NativeTimelineSubmitWait> ioSurfaceWaits;
    std::shared_ptr<RenderPassArenaLease> lease;
    std::shared_ptr<gm::native::mtl::OcclusionQueryScratch> occlusion;
    std::vector<gm::native::mtl::PassSampleRequest> allSamples;
    std::vector<GarnetNativeTexture *> ioSurfaceWrites;
    std::vector<GarnetNativeTexture *> ioSurfaceFullOverwrites;
    std::vector<GarnetNativeTexture *> repitchedWrites;
    std::vector<id> retainedObjects;
    std::vector<RenderPassResolveSource> resolveSources;
    std::array<GmColorAttachmentFormat, gm::native::mtl::kGfx12MaxColorTargets> clearColorFmts = {};
    uint32_t gpuClearColorMask = 0u;
    enum radeon_family gfxFamily = CHIP_GFX1200;
    uint32_t firstDrawIdx = 0u;
    uint32_t maxAmpLayerOff = 0u;
    uint32_t mainSubpassIndex = UINT32_MAX;
    bool ioWritesAdopted = false;
    bool needGpuDepthClear = false;
    bool needGpuStencilClear = false;
    bool hizInitAllowed = false;
    bool hasRealDraw = false;
    bool anyAmpLayerOffset = false;
    bool ioAccelNeedsGl2Inv = false;
    bool empty = false;
    bool prepared = false;
    bool subpassesAppended = false;
    RenderPassSyncState syncState = RenderPassSyncState::None;
};

/* Stack-inline pointer dedup set (0 heap allocs for <= InlineCap distinct pointers;
 * spills to an unordered_set beyond InlineCap to stay O(1) on large passes). */
template <size_t InlineCap = 16u>
struct InlinePtrDedupSet {
    const void *inlineItems[InlineCap] = {};
    size_t inlineCount = 0u;
    std::unordered_set<const void *> overflow;

    bool contains(const void *ptr) const {
        if (!overflow.empty()) return overflow.find(ptr) != overflow.end();
        for (size_t i = 0u; i < inlineCount; ++i) {
            if (inlineItems[i] == ptr) return true;
        }
        return false;
    }

    bool insert(const void *ptr) {
        if (!overflow.empty()) return overflow.insert(ptr).second;
        for (size_t i = 0u; i < inlineCount; ++i) {
            if (inlineItems[i] == ptr) return false;
        }
        if (inlineCount < InlineCap) {
            inlineItems[inlineCount++] = ptr;
            return true;
        }
        overflow.reserve(InlineCap * 2u);
        for (size_t i = 0u; i < inlineCount; ++i) overflow.insert(inlineItems[i]);
        return overflow.insert(ptr).second;
    }

    void clear() {
        inlineCount = 0u;
        overflow.clear();
    }
};

struct RenderPassCoalesceGroup {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> core;
    std::shared_ptr<RenderPassRetireState> retire;
    gm::native::mtl::RenderPassSubmitCtx sharedCtx;
    gm::native::mtl::RenderPassSubmitOut submitOut;
    std::vector<std::unique_ptr<RenderPassCoalesceBlock>> blocks;
    std::vector<std::shared_ptr<RenderEncoderPools>> pools;
    std::vector<gm::native::NativeTimelineSubmitWait> ioSurfaceWaits;
    std::vector<GarnetNativeTexture *> ioSurfaceWrites;
    std::vector<GarnetNativeTexture *> ioSurfaceFullOverwrites;
    std::vector<GarnetNativeTexture *> repitchedWrites;
    std::vector<GarnetNativeTexture *> deferredSnapshotDrops;
    InlinePtrDedupSet<16u> syncedReadOnlyIoAccelRoots;
    std::atomic<bool> ioAccelNeedsGl2Inv{false};
    bool hasTaskDraws = false;
    bool writesIoAccelVram = false;
    bool retired = false;
    uint32_t requiredScratchBytesPerWave = 0u;
    uint32_t requiredTaskScratchBytesPerWave = 0u;
    uint64_t logVA = 0ull;

    /* Registers one prepared capability; the returned block is used by both helpers. */
    RenderPassCoalesceBlock &add_block(std::shared_ptr<const RenderPassPrepareBlock> prepareBlock);
    RenderPassCoalesceBlock *find_block(uint32_t blockId);
    bool has_io_surface_write(GarnetNativeTexture *texture) const;
    bool has_repitched_write(GarnetNativeTexture *texture) const;
    bool has_any_block_io_write_or_alias(GarnetNativeTexture *texture) const;
    bool can_skip_readonly_ioaccel_sync(GarnetNativeTexture *texture) const;
    void note_synced_readonly_ioaccel_root(GarnetNativeTexture *texture);
    void adopt_io_surface_writes(RenderPassCoalesceBlock &block);
    void publish_io_surface_writes(bool confirmed);
    void abandon_io_surface_writes();
    /* Drops group state after group.submitOut has been copied. */
    void clear();
};

/* Preparation: run without holding core.gfxMutex. Performs IOSurface synchronization,
 * Managed uploads, fence waits, and clear setup. On error, call render_coalesce_abandon. */
NSError * _Nullable render_coalesce_prepare_block(RenderPassCoalesceGroup &group,
                                                  RenderPassCoalesceBlock &block);
/* Appending: caller holds core.gfxMutex. Appends clear, stencil, main-draw and
 * MSAA-resolve subpasses to batchSpec. On error, call render_coalesce_abandon_locked. */
NSError * _Nullable render_coalesce_append_block(RenderPassCoalesceGroup &group,
                                                 RenderPassCoalesceBlock &block,
                                                 gm::native::NativeGfxRenderPassSpec &batchSpec);
/* Submission: caller holds core.gfxMutex. Copies retained objects and
 * post_retire_block into group.submitOut, recycles encoder pools, and consumes
 * batchSpec and all prepared blocks. */
NSError * _Nullable render_coalesce_submit_group(RenderPassCoalesceGroup &group,
                                                 gm::native::NativeGfxRenderPassSpec &batchSpec);
/* Single-pass convenience path using the same prepare/append/submit helpers. */
NSError * _Nullable render_coalesce_run_single(const std::shared_ptr<const RenderPassPrepareBlock> &prepareBlock,
                                               const gm::native::mtl::RenderPassSubmitCtx &submitCtx,
                                               gm::native::mtl::RenderPassSubmitOut &submitOut);
/* Releases every lease, pending IOSurface write and cached encoder pool. */
void render_coalesce_abandon(RenderPassCoalesceGroup &group,
                             gm::native::NativeGfxRenderPassSpec *batchSpec = nullptr);
/* Same cleanup when the caller already holds gfxMutex. */
void render_coalesce_abandon_locked(RenderPassCoalesceGroup &group,
                                    gm::native::NativeGfxRenderPassSpec *batchSpec = nullptr);

NSError * _Nullable begin_render_occlusion(
    GarnetNativeCommandBuffer * _Nonnull cmd,
    gm::native::mtl::GarnetDeviceCore &core,
    std::vector<gm::native::mtl::OcclusionQueryRecord> queries,
    std::shared_ptr<gm::native::mtl::OcclusionQueryScratch> &out);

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

    StageBindSlot *_vsBuffers; /* the slots in _pools; gone when the encoder ends */
    StageBindSlot *_fsBuffers;
    StageBindSlot *_objBuffers;
    uint32_t _objTgMemBytes[gm::native::mtl::kMaxBufferBindings];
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
    uint32_t _vsBufMask;
    uint32_t _fsBufMask;
    uint32_t _objBufMask;
    uint32_t _vsStrideMask;
    gm_native_gfx_pipeline_state_t _cachedPsoState;
    bool _cachedPsoValid;
    bool _cachedPsoRasterDiscard;
    bool _cachedPsoAlphaToCoverage;
    bool _cachedPsoAlphaToOne;
    bool _cachedDepthBiasUnorm16;
}
- (void)gmRefreshPipelineSnapshot;
- (void)gmUpdateStageBufMask:(gm::native::render_detail::StageBindSlot *)table index:(NSUInteger)index;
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

@interface GarnetNativeRenderCommandEncoder (Subpass)
/* Captures the recorded pass as a deferred prepare/append capability. */
- (std::shared_ptr<gm::native::render_detail::RenderPassPrepareBlock>)gmRenderPassPrepareBlock;
/* Analyzes MRT self-read aliases and encodes split [GFX] -> [Compute copy] -> [GFX]
 * batches onto _cmdBuf when needed. Returns YES if the encoder handled submission via
 * self-read snapshot splitting, or NO to use the normal single-pass path. */
- (BOOL)gmEncodeSelfReadSnapshotSplitPassWithOcclusion:
    (std::shared_ptr<gm::native::mtl::OcclusionQueryScratch>)occState
                                     hasPatchPrepasses:(BOOL)hasPatchPrepasses
                                          hasSparseIcb:(BOOL)hasSparseIcb
                                 outHasSeparateResolves:(BOOL *)outHasSeparateResolves
                                      outResolveLayers:(uint32_t *)outResolveLayers;
@end

namespace gm::native::render_detail {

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

inline void record_used_buffer(
    RenderEncoderPools &pools,
    GarnetNativeBuffer *buf,
    bool isWrite) {
    if (!buf) return;
    for (auto &entry : pools.usedBuffers) {
        if (entry.first == buf) {
            entry.second = entry.second || isWrite;
            return;
        }
    }
    pools.usedBuffers.emplace_back(buf, isWrite);
}

/* Shared surfaces a render pass writes. Any not published when the pass gives up are released. */
struct IoSurfaceWrites {
    std::vector<GarnetNativeTexture *> textures;
    std::vector<GarnetNativeTexture *> repitchedShadows;
    void begin(GarnetNativeTexture *tex,
               bool overwrite,
               std::vector<gm::native::NativeTimelineSubmitWait> *extraWaits = nullptr,
               const std::function<void(uint64_t, uint64_t, std::vector<gm::native::NativeTimelineSubmitWait> &)> *onFence = nullptr) {
        if ([tex gmHasIoSurface]) {
            uint64_t ftok = 0ull, fval = 0ull;
            [tex gmBeginIoSurfaceUse:YES overwrite:overwrite outFenceToken:&ftok outFenceValue:&fval];
            if (ftok != 0ull && fval != 0ull && extraWaits && onFence && *onFence) {
                (*onFence)(ftok, fval, *extraWaits);
            }
            textures.push_back(tex);
        }
        if ([tex gmIsRepitchedShadow]) {
            [tex gmBeginRepitchWrite:overwrite];
            repitchedShadows.push_back(tex);
        }
    }
    void publish() {
        for (GarnetNativeTexture *tex : textures) [tex gmSyncToIoSurfaceWithError:nil];
        for (GarnetNativeTexture *tex : repitchedShadows) [tex gmSyncToParentBuffer];
        textures.clear();
        repitchedShadows.clear();
    }
    ~IoSurfaceWrites() {
        for (GarnetNativeTexture *tex : textures) [tex gmAbandonIoSurfaceWrite];
        for (GarnetNativeTexture *tex : repitchedShadows) [tex gmAbandonRepitchWrite];
    }
};

inline bool pass_writes_ioaccel_vram(
    const std::array<RecordedColorTarget, gm::native::mtl::kGfx12MaxColorTargets> &colors,
    const RenderEncoderPools *pools) {
    for (const auto &ct : colors) {
        if (!ct.enabled) continue;
        if (ct.texture && [ct.texture gmIsIoAccelVram]) return true;
        if (ct.needsResolve && ct.resolveTexture && [ct.resolveTexture gmIsIoAccelVram]) return true;
    }
    if (pools) {
        for (const auto &u : pools->usedIoSurfaceTextures) {
            if (u.second && u.first && [u.first gmIsIoAccelVram]) return true;
        }
    }
    return false;
}

inline void publish_ioaccel_writes_at_submit(
    const std::vector<GarnetNativeTexture *> &allIoSyncTextures,
    uint32_t syncobjHandle,
    uint64_t fenceValue,
    bool submitSucceededWithSignal,
    std::vector<GarnetNativeTexture *> &outRetireIoSyncTextures,
    bool &outHasUnpublishedWrite) {
    outRetireIoSyncTextures.clear();
    outHasUnpublishedWrite = false;
    for (GarnetNativeTexture *tex : allIoSyncTextures) {
        if (!tex) continue;
        if (submitSucceededWithSignal && syncobjHandle != 0u && fenceValue != 0ull &&
            [tex gmIsIoAccelVram] &&
            [tex gmPublishIoAccelWriteWithSyncobj:syncobjHandle fenceValue:fenceValue error:nil]) {
            continue;
        }
        outRetireIoSyncTextures.push_back(tex);
        outHasUnpublishedWrite = true;
    }
}

template <typename WriteBeginFn>
inline void sync_sampled_render_surfaces(
    const RenderEncoderPools &pools,
    const gm::native::mtl::RenderPassSubmitCtx &submitCtx,
    bool &ioAccelNeedsGl2Inv,
    std::vector<gm::native::NativeTimelineSubmitWait> &extraWaits,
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
            uint64_t ftok = 0ull, fval = 0ull;
            [utex gmBeginIoSurfaceUse:NO overwrite:NO outFenceToken:&ftok outFenceValue:&fval];
            if (ftok != 0ull && fval != 0ull && submitCtx.on_iosurface_fence) {
                submitCtx.on_iosurface_fence(ftok, fval, extraWaits);
            }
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
                uint64_t ftok = 0ull, fval = 0ull;
                [stex gmBeginIoSurfaceUse:NO overwrite:NO outFenceToken:&ftok outFenceValue:&fval];
                if (ftok != 0ull && fval != 0ull && submitCtx.on_iosurface_fence) {
                    submitCtx.on_iosurface_fence(ftok, fval, extraWaits);
                }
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

/* Calls fn(buffer, may_write) for every buffer this render pass uses. Stops at the first error. */
template <typename Fn>
inline NSError * _Nullable for_each_render_managed_buffer(
    const RenderEncoderPools &pools,
    const std::array<RecordedColorTarget, gm::native::mtl::kGfx12MaxColorTargets> &colors,
    GarnetNativeTexture * _Nullable depthTex,
    GarnetNativeTexture * _Nullable stencilTex,
    Fn &&syncBuf,
    uint32_t drawBegin = 0u,
    uint32_t drawEnd = UINT32_MAX) {
    auto syncTexParent = [&](GarnetNativeTexture *tex, bool mayWrite) -> NSError * {
        if (!tex) return nil;
        GarnetNativeTexture *root = [tex gmRootTexture] ?: tex;
        id parent = root.buffer;
        if (parent && [parent isKindOfClass:[GarnetNativeBuffer class]]) {
            return syncBuf(static_cast<GarnetNativeBuffer *>(parent), mayWrite);
        }
        return nil;
    };
    for (const auto &ub : pools.usedBuffers) {
        if (NSError *e = syncBuf(ub.first, ub.second)) return e;
    }
    for (const auto &ct : colors) {
        if (!ct.enabled) continue;
        if (NSError *e = syncTexParent(ct.texture, true)) return e;
        if (ct.needsResolve) {
            if (NSError *e = syncTexParent(ct.resolveTexture, true)) return e;
        }
    }
    if (NSError *e = syncTexParent(depthTex, true)) return e;
    if (NSError *e = syncTexParent(stencilTex, true)) return e;
    const size_t totalDraws = pools.draws.size();
    const size_t beginIdx = std::min<size_t>(drawBegin, totalDraws);
    const size_t endIdx = std::min<size_t>(drawEnd, totalDraws);
    for (size_t di = beginIdx; di < endIdx; ++di) {
        const auto &rd = pools.draws[di];
        const uint32_t bc = pools.bufPool.slice_count(rd.retainedBuffers);
        const auto *bp = pools.bufPool.slice_data(rd.retainedBuffers);
        const bool leadReadOnly = (rd.call.kind == gm::native::NativeGfxDrawKind::Indexed ||
                                   rd.call.kind == gm::native::NativeGfxDrawKind::Indirect ||
                                   rd.call.kind == gm::native::NativeGfxDrawKind::IndexedIndirect ||
                                   rd.call.kind == gm::native::NativeGfxDrawKind::MeshIndirect);
        const bool tailReadOnly = (rd.call.kind == gm::native::NativeGfxDrawKind::IndexedIndirect);
        for (uint32_t i = 0u; i < bc; ++i) {
            const bool isRoExtra = (leadReadOnly && i == 0u) || (tailReadOnly && i + 1u == bc);
            if (NSError *e = syncBuf(bp[i], !isRoExtra)) return e;
        }
        auto syncTexSlice = [&](gm::native::RenderSliceRange rng) -> NSError * {
            const uint32_t tc = pools.texPool.slice_count(rng);
            const auto *tp = pools.texPool.slice_data(rng);
            for (uint32_t ti = 0u; ti < tc; ++ti) {
                if (NSError *e = syncTexParent(tp[ti].second, false)) return e;
            }
            return nil;
        };
        if (NSError *e = syncTexSlice(rd.vsTextures)) return e;
        if (NSError *e = syncTexSlice(rd.fsTextures)) return e;
        if (NSError *e = syncTexSlice(rd.objTextures)) return e;
    }
    return nil;
}

/* Upload all Managed dual-copy buffers referenced by this RenderPass strictly after
 * didModifyRange: and before GFX submission, propagating GL2_INV to batchSpec. */
inline NSError * _Nullable sync_render_managed_buffers(
    const RenderEncoderPools &pools,
    const std::array<RecordedColorTarget, gm::native::mtl::kGfx12MaxColorTargets> &colors,
    GarnetNativeTexture *depthTex,
    GarnetNativeTexture *stencilTex,
    bool &ioAccelNeedsGl2Inv,
    uint32_t drawBegin = 0u,
    uint32_t drawEnd = UINT32_MAX) {
    return for_each_render_managed_buffer(
        pools, colors, depthTex, stencilTex, [&](GarnetNativeBuffer *buf, bool mayWrite) {
            return gm::native::mtl::sync_managed_dual_copy_buf(buf, mayWrite, true, ioAccelNeedsGl2Inv);
        },
        drawBegin, drawEnd);
}

} /* namespace gm::native::render_detail */

#endif
