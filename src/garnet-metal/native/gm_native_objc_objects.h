/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_objects.h - Internal (hidden-visibility) Objective-C++ Metal
 * compute, buffer, library, function, pipeline, queue, command-buffer, compute
 * encoder, and blit encoder objects backed by NativeComputeRunner & NativeMetal-AMD.
 *
 * None of these classes are exported from GarnetMetal.bundle; only GarnetDevice
 * (gm_native_objc_shell.{h,mm}) carries default visibility.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_OBJECTS_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_OBJECTS_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "gm_native_ai_wmma.h"
#include "gm_native_cache.h"
#include "gm_native_compute_runner.h"
#include "gm_native_objc_resource_heap.h"
#include "gm_native_compute_bindings.h"
#include "gm_native_gfx_runner.h"
#include "gm_native_iosurface.h"
#include "gm_native_managed_lifecycle.h"
#include "gm_native_mem.h"
#include "gm_native_memory_caps_pure.h"
#include "gm_native_mtl_apps_state.h"
#include "gm_native_mtl_state.h"
#include "gm_native_render_arena.h"
#include "gm_native_surface.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace gm::native::mtl {
struct SparseResource;
}

NS_ASSUME_NONNULL_BEGIN

#define GM_NATIVE_METAL_ERROR_DOMAIN_INTERNAL @"org.garnet.metal.native"

@class GarnetNativeBuffer;
@class GarnetNativeTexture;

namespace gm::native {
class NativeIsaDiskCache;
class PrewarmPsoDiskCache;
class Nmairpk1Reader;
class NativePretranslatePool;
}

@class GarnetNativeRenderPipelineState;

namespace gm::native::mtl {

struct CachedMetaGfxPipeline {
    uint64_t vs_code_va = 0ull;
    uint32_t vs_rsrc1 = 0u, vs_rsrc2 = 0u, vs_rsrc3 = 0u, vs_rsrc4 = 0u;
    bool vs_wave32 = false;
    uint64_t ps_code_va = 0ull;
    uint32_t ps_rsrc1 = 0u, ps_rsrc2 = 0u, ps_rsrc3 = 0u, ps_rsrc4 = 0u;
    bool ps_wave32 = false;
    uint32_t spi_gs_out_config_ps = 0u;
    uint32_t spi_shader_pos_format = 4u;
    uint32_t spi_shader_z_format = 0u;
    uint32_t spi_shader_col_format = 0u;
    uint32_t db_shader_control = 0u;
    uint32_t spi_ps_input_ena = 0u;
    uint32_t spi_ps_input_addr = 0u;
    uint32_t spi_ps_in_control = 0u;
    uint32_t spi_ps_input_cntl[32] = {};
    uint32_t num_ps_inputs = 0u;
    uint32_t ge_cntl = 0u;
    bool fs_uses_stage_table = false;
    uint8_t fs_inline_count = 0u;
    uint8_t fs_inline_slots[5] = {};
    bool valid = false;
};

/* Pipelines that render ICB commands can name. An id is the index here; GPU
 * encoders see it through a 64-byte record whose dword 15 holds it. */
struct RenderIcbRegistry {
    std::mutex mutex; /* taken before runnerMutex */
    std::vector<__weak GarnetNativeRenderPipelineState *> pipelines;
    gm::native::NativeBuffer handles = {};
    gm::native::NativeCompiledKernel expander = {};
    bool expanderReady = false;
};

struct GarnetDeviceCore {
    // Weak entries avoid a cycle through the buffer's shared core.
    struct BufferEntry { __weak GarnetNativeBuffer *buffer; };
    // Per-device weak image IDs never extend the lifetime of a bound resource.
    std::mutex imageMutex;
    NSMapTable<NSNumber *, id> * _Nullable images = nil;
    /* Samplers have no useResource, so argument memory may name one whose object is gone. Equal
     * samplers share a slot, and a slot keeps its descriptor (and a stand-in object) for good. */
    std::map<std::array<uint32_t, 4>, uint64_t> samplerIds;
    NSMutableDictionary<NSNumber *, id> * _Nullable samplerObjects = nil;
    ResourceHeap resourceHeap;
    std::mutex bufferMutex;
    std::map<uint64_t, BufferEntry> buffers;
    std::unique_ptr<gm::native::NativeComputeRunner> runner;
    std::mutex runnerMutex;
    /* Image copy kernels by variant, built on first use; guarded by runnerMutex. */
    std::map<uint32_t, NativeCompiledKernel> imageCopyKernels;
    std::unique_ptr<gm::native::NativeGfxRunner> gfxRunner;
    std::mutex gfxMutex;
    std::unordered_map<uint64_t, CachedMetaGfxPipeline> metaClearCache;
    std::unordered_map<uint64_t, CachedMetaGfxPipeline> metaResolveCache;
    CachedMetaGfxPipeline metaStencilClearVs = {};
    /* Cached GFX12 occlusion-query resolve compute kernels (guarded by runnerMutex). */
    gm::native::NativeCompiledKernel metaOcclusionResolveCounting = {};
    gm::native::NativeCompiledKernel metaOcclusionResolveBoolean = {};
    bool metaOcclusionResolveCountingReady = false;
    bool metaOcclusionResolveBooleanReady = false;
    uint32_t metaOcclusionResolveRbCount = 0u;
    /* Cached GFX12 Private instanceDescriptorBuffer transpose kernel (guarded by runnerMutex). */
    gm::native::NativeCompiledKernel metaRtInstanceTranspose = {};
    bool metaRtInstanceTransposeReady = false;
    /* Cached GFX12 vectorized 16B/lane buffer copy/fill meta kernels (guarded by runnerMutex). */
    gm::native::NativeCompiledKernel metaBufferCopy = {};
    gm::native::NativeCompiledKernel metaBufferFill = {};
    bool metaBufferCopyReady = false;
    bool metaBufferFillReady = false;
    gm::native::NativeSurfaceContext surfaceCtx;
    bool surfaceCtxReady = false;
    gm::native::NativeIoAccelNegCache ioAccelNegCache;
    std::once_flag ioAccelVramCacheInitOnce;
    gm::native::NativeIoAccelVramCache ioAccelVramCache;
    gm::native::NativeHostImportCache hostImportCache;
    std::mutex ioAccelAnchorMutex;
    id _Nullable ioAccelAnchorDevice = nil;
    bool ioAccelAnchorTried = false;
    std::atomic<uint64_t> unsupportedCalls{0ull};
    std::atomic<uint64_t> nextDrawableID{1ull};
    gm::native::BarClassification barInfo = {};
    MemoryLimits memoryLimits;

    /* Lazily allocated ICB PSO mirror table (64B per ICB-capable compute PSO) and
     * compiled Class A GPU ICB expander kernel. Guarded by runnerMutex. */
    gm::native::NativeBuffer icbPsoTableBO = {};
    uint32_t icbPsoCount = 0u;
    /* Bindings by ICB pipeline id, for the stage tables that hold texture and sampler
     * descriptors. Guarded by runnerMutex. */
    std::vector<std::shared_ptr<const gm::native::NativeKernelBindings>> icbPsoBindings;
    uint32_t icbMaxScratchBytesPerWave = 0u;
    gm::native::NativeCompiledKernel icbExpandKernel = {};
    bool icbExpandKernelReady = false;
    RenderIcbRegistry renderIcb;

    /* Base type for render-encoder flat pool recycling. */
    struct RecycledRenderPoolsHolder {
        virtual ~RecycledRenderPoolsHolder() = default;
    };

    /* Bounded FIFO chunked staging ring for small setBytes: slices (reclaimed after retire_seq). */
    std::mutex stagingMutex;
    std::vector<gm::native::NativeBuffer> stagingChunkBOs;
    gm::native::NativeChunkedStagingRing stagingRing;
    gm::native::StagingGenTracker stagingGenTracker;

    /* Render hot-path stage-table bump arena lease pool (under gfxMutex) and flat encoder pool recycling. */
    static constexpr size_t kMaxRecycledRenderPools = 512u; /* passes recorded and not submitted yet; a 5K frame has over 400 */
    gm::native::AsyncRenderArenaLeasePool<gm::native::NativeBo> renderArenaPool;
    /* Its own lock: encoders are created while the submit thread holds gfxMutex for a whole pass. */
    std::mutex recycledRenderPoolMutex;
    std::vector<std::shared_ptr<RecycledRenderPoolsHolder>> recycledRenderPools;
    void recycle_render_pools(std::shared_ptr<RecycledRenderPoolsHolder> pools) {
        std::lock_guard<std::mutex> lock(recycledRenderPoolMutex);
        if (!pools || recycledRenderPools.size() >= kMaxRecycledRenderPools) return;
        recycledRenderPools.push_back(std::move(pools));
    }
    std::shared_ptr<RecycledRenderPoolsHolder> take_recycled_render_pools() {
        std::lock_guard<std::mutex> lock(recycledRenderPoolMutex);
        if (recycledRenderPools.empty()) return nullptr;
        auto pools = std::move(recycledRenderPools.back());
        recycledRenderPools.pop_back();
        return pools;
    }

    /* Active dual-copy MTLStorageModeManaged buffer count for O(1) skip when zero (always 0 in WS). */
    std::atomic<uint32_t> managedDualCopyCount{0u};
    gm::native::ManagedVramHysteresis managedVramHysteresis;
    /* Bounded LRU cache for imported cross-process IOSurface producer timeline syncobjs. */
    gm::native::ExternalFenceLruCache externalFenceCache{64u};
    /* Bounded in-memory compiled PSO payload LRU caches (active in all processes including WS). */
    gm::native::InMemPsoBlobCache inMemRenderPsoCache{512u};
    gm::native::InMemPsoBlobCache inMemComputePsoCache{256u};
    /* Cached Zero-SPIR-V MPS Conv2D proofs keyed by compute cache digest (guarded by runnerMutex). */
    std::map<gm::native::Sha256Digest, gm::native::NativeMpsConv2dProof> mpsConv2dProofCache;

    /* GRBA v3 persistent disk ISA cache (GARNET_NATIVE_DISK_CACHE=0 disables; WS always OFF). */
    std::mutex diskCacheMutex;
    std::unique_ptr<gm::native::NativeIsaDiskCache> diskCache;
    bool diskCacheInitDone = false;
    /* Read-only system GRBA v4 prewarm PSO cache tier (guarded by diskCacheMutex). */
    std::unique_ptr<gm::native::PrewarmPsoDiskCache> prewarmCache;
    bool prewarmCacheInitDone = false;

    /* Read-only pre-baked NMAIRPK1 system shader pack (zero writes; lazy silent fallback). */
    std::mutex shaderPackMutex;
    std::unique_ptr<gm::native::Nmairpk1Reader> shaderPack;
    bool shaderPackInitDone = false;

    /* Opt-in lazy-start background pretranslation pool (GARNET_NATIVE_PRETRANSLATE=1). */
    std::mutex pretranslateMutex;
    std::unique_ptr<gm::native::NativePretranslatePool> pretranslatePool;
    bool pretranslateInitDone = false;

    /* Device-wide multi-ring submission watermarks + deferred BO retirement queue
     * (guarded by runnerMutex) so dealloc never unmaps an in-flight BO. */
    std::atomic<uint64_t> lastSubmittedComputeSeq{0ull};
    std::atomic<uint64_t> lastSubmittedSdmaSeq{0ull};
    std::atomic<uint64_t> lastSubmittedGfxSeq{0ull};
    std::atomic<uint64_t> lastSubmittedGfxCompSeq{0ull};
    std::atomic<uint32_t> submitInFlight{0u};
    /* Inter-CB compute GL2 coherency epochs (synced generations guarded by runnerMutex). */
    std::atomic<uint64_t> gl2ExternalDirtyGen{1ull};
    std::atomic<uint64_t> gl2CpuWaitEpoch{1ull};
    uint64_t gl2SyncedExternalGen{0ull};
    uint64_t gl2SyncedCpuWaitEpoch{0ull};
    gm::native::MultiRingDeferredBoQueue<gm::native::NativeBuffer> deferredBoQueue;

    GarnetDeviceCore();
    ~GarnetDeviceCore();
};

struct NativeResProfileCounters {
    std::atomic<uint64_t> tex_vram_tiled{0ull}, tex_vram_linear{0ull}, tex_gtt{0ull}, tex_dcc{0ull};
    std::atomic<uint64_t> buf_vram{0ull}, buf_gtt{0ull};
    std::atomic<uint64_t> managed_sync_uploads{0ull}, managed_sync_readbacks{0ull}, tex_replace_sync_compute{0ull};
    std::atomic<uint64_t> managed_gpu_uploads{0ull}, managed_gpu_readbacks{0ull};
    std::atomic<uint64_t> managed_queue_gpu_waits{0ull}, managed_queue_cpu_waits{0ull};
    static NativeResProfileCounters &instance() {
        static NativeResProfileCounters *c = new NativeResProfileCounters();
        return *c;
    }
};

struct RenderPassSubmitCtx {
    bool allow_async_render = false;
    bool managed_needs_gl2_inv = false;
    uint32_t publish_syncobj_handle = 0u;
    uint64_t publish_fence_value = 0ull;
    std::vector<gm::native::NativeTimelineSubmitWait> timeline_waits;
    std::vector<gm::native::NativeTimelineSubmitSignal> timeline_signals;
    std::function<void(GarnetNativeTexture *, bool)> on_iosurface_use;
    std::function<void(uint64_t, uint64_t, std::vector<gm::native::NativeTimelineSubmitWait> &)> on_iosurface_fence;
};

struct RenderPassSubmitOut {
    gm::native::PendingGpuTicket ticket{};
    bool signal_committed = false;
    bool retirement_unconfirmed = false;
    bool has_unpublished_iosurface_write = false;
    std::vector<id> retained_objects;
    void (^post_retire_block)(BOOL confirmed) = nil;
};

/* Caller holds core.gfxMutex. Lazily initializes NativeGfxRunner on first render use. */
bool ensure_gfx_runner(GarnetDeviceCore &core, std::string &out_error);

/* Memory protection of this process's mapping of [ptr, ptr + length). */
bool probe_host_range_props(const void *ptr, uint64_t length, HostVmRangeProps &out_props,
                            std::string &out_error);

/* Retire or defer a NativeBuffer until all currently submitted Compute/SDMA/GFX rings
 * complete; runs any onRetire callbacks outside runnerMutex. */
void retire_or_defer_buffer(GarnetDeviceCore &core,
                            gm::native::NativeBuffer &bo,
                            std::function<void()> onRetire = {});
void reclaim_deferred_buffers(GarnetDeviceCore &core);

NSError *make_native_objc_error(NSInteger code, NSString *detail);

/* What the kernel driver publishes, or the installed size when it does not. */
MemoryLimits device_memory_limits(uint64_t vramBytes);

} // namespace gm::native::mtl

@class GarnetDevice;

@class GarnetNativeFunction;
@class GarnetNativeLibrary;
@class GarnetNativeComputePipelineState;
@class GarnetNativeCommandQueue;
@class GarnetNativeCommandBuffer;
@class GarnetNativeComputeCommandEncoder;
@class GarnetNativeBlitCommandEncoder;
@class GarnetNativeHeap;
@class GarnetNativeEvent;
@class GarnetNativeFence;
@class GarnetNativeTexture;

namespace gm::native::ba {
struct ArchiveComputePayload;
}

__attribute__((visibility("hidden")))
@interface GarnetNativeBuffer : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly) NSUInteger length;
@property (nonatomic, readonly, nullable) void *contents;
@property (nonatomic, readonly) uint64_t gpuAddress;
@property (nonatomic, readonly) MTLStorageMode storageMode;
@property (nonatomic, readonly) MTLCPUCacheMode cpuCacheMode;
@property (nonatomic, readonly) MTLResourceOptions resourceOptions;
@property (nonatomic, readonly, nullable) id heap;
@property (nonatomic, readonly) NSUInteger heapOffset;
@property (nonatomic, readonly) NSUInteger allocatedSize;
@property (nonatomic, copy, nullable) NSString *label;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                               length:(NSUInteger)length
                                bytes:(nullable const void *)bytes
                              options:(MTLResourceOptions)options
                                error:(NSError * _Nullable * _Nullable)error;

- (nullable instancetype)initSparseWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                                     device:(GarnetDevice *)device
                                     length:(NSUInteger)length
                                    options:(MTLResourceOptions)options
                                   pageSize:(NSInteger)pageSize;
- (std::shared_ptr<gm::native::mtl::SparseResource>)gmSparse;

- (nullable instancetype)initWithHeap:(GarnetNativeHeap *)heap
                                 core:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                                   bo:(const gm::native::NativeBuffer &)subBO
                               offset:(NSUInteger)offset
                               length:(NSUInteger)length
                              options:(MTLResourceOptions)options
                           heapHandle:(uint64_t)heapHandle
                                error:(NSError * _Nullable * _Nullable)error;

- (void)makeAliasable;
- (BOOL)isAliasable;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                          bytesNoCopy:(void *)pointer
                               length:(NSUInteger)length
                              options:(MTLResourceOptions)options
                          deallocator:(void (^ _Nullable)(void *pointer, NSUInteger length))deallocator
                                error:(NSError * _Nullable * _Nullable)error;
- (void)didModifyRange:(NSRange)range;
- (uint64_t)gmBaseGpuVA;
- (BOOL)gmIsPrivate;
- (BOOL)gmIsReadOnly;
- (void)gmPinManagedBda:(gm::native::BdaPinSite)site;
- (BOOL)gmIsManagedDualCopy;
- (BOOL)gmIsManagedVramResident;
- (BOOL)gmSyncManagedUploadIfNeeded:(NSError * _Nullable * _Nullable)error;
- (BOOL)gmConsumeManagedNeedsGl2Inv;
- (void)gmMarkManagedGpuWritten;
/* A shader may write this Shared buffer. */
- (void)gmMarkSharedGpuWritten;
/* The CPU address for the driver itself. It can change until the program has called -contents. */
- (nullable const void *)gmCpuAddress;
- (void)gmRecordManagedGpuDirtyOffset:(uint64_t)offset length:(uint64_t)length;
- (BOOL)gmSyncManagedReadbackIfNeeded:(NSError * _Nullable * _Nullable)error;
- (BOOL)gmTryMigrateSharedForReadbackFromNonShared:(BOOL)srcIsNonShared
                                         dstOffset:(uint64_t)dstOffset
                                          copySize:(uint64_t)copySize;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeFunction : NSObject

@property (nonatomic, assign) gm::native::mtl::Mtl4MatmulGrid gmMatmulGrid;
@property (nonatomic, assign) gm::native::mtl::ComputeResources gmComputeResources;
@property (atomic, strong, nullable) NSData *reflectionData; /* AIRR; also a private getter clients call */
/* The metallib the function was loaded from, for services Metal.framework provides per library. */
@property (atomic, strong, nullable) NSData *gmLibraryData;

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly, copy) NSString *name;
@property (nonatomic, readonly) MTLFunctionType functionType;
@property (nonatomic, readonly) MTLPatchType patchType;
@property (nonatomic, readonly) NSInteger patchControlPointCount;
@property (nonatomic, copy, nullable) NSString *label;

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device
                        name:(NSString *)name
                   entryName:(NSString *)entryName
                functionType:(MTLFunctionType)functionType
                 bitcodeData:(NSData *)bitcodeData
                 reqdWGSize0:(uint32_t)wg0
                 reqdWGSize1:(uint32_t)wg1
                 reqdWGSize2:(uint32_t)wg2
        maxTotalThreadsPerTG:(uint32_t)maxTG
          requiresSimdgroup32:(BOOL)reqSimd32;

/* How a specialized function was made, for the system compiler; nil for a plain one. */
@property (nonatomic, strong, nullable) MTLFunctionDescriptor *gmSpecialization;
/* Changes the name an application sees; the entry point keeps its own. */
- (void)gmSetSpecializedName:(NSString *)name;
- (NSData *)gmBitcodeData;
- (NSString *)gmEntryName;
- (void)gmCopyReqdWGSize:(uint32_t *)outWG;
- (uint32_t)gmMaxTotalThreadsPerTG;
- (BOOL)gmRequiresSimdgroup32;
- (void)gmSetPatchType:(MTLPatchType)patchType controlPointCount:(NSInteger)cpCount;
- (void)gmSetFuncConstants:(const std::vector<gm::native::NativeFuncConstBinding> &)fcs
                      hash:(uint64_t)fcHash;
- (const std::vector<gm::native::NativeFuncConstBinding> &)gmFuncConstants;
- (uint64_t)gmFuncConstantsHash;
- (std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)gmCore;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeLibrary : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly, copy) NSArray<NSString *> *functionNames;
@property (nonatomic, copy, nullable) NSString *label;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                                 data:(NSData *)data
                                error:(NSError * _Nullable * _Nullable)error;

- (nullable id)newFunctionWithName:(NSString *)functionName;
- (NSData *)gmBitcodeData;
- (NSInteger)gmLibraryType;
- (nullable NSString *)gmInstallName;
- (void)gmSetLibraryType:(NSInteger)type;
- (void)gmSetInstallName:(nullable NSString *)installName;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeComputePipelineState : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly, nullable, copy) NSString *label;
@property (nonatomic, readonly) NSUInteger maxTotalThreadsPerThreadgroup;
@property (nonatomic, readonly) NSUInteger threadExecutionWidth;
@property (nonatomic, readonly) NSUInteger staticThreadgroupMemoryLength;
@property (nonatomic, readonly) BOOL supportIndirectCommandBuffers;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                             function:(GarnetNativeFunction *)function
                                error:(NSError * _Nullable * _Nullable)error;
- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                             function:(GarnetNativeFunction *)function
        supportIndirectCommandBuffers:(BOOL)supportIcb
                                error:(NSError * _Nullable * _Nullable)error;
- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                             function:(GarnetNativeFunction *)function
        supportIndirectCommandBuffers:(BOOL)supportIcb
                       archivePayload:(const gm::native::ba::ArchiveComputePayload &)payload
                                error:(NSError * _Nullable * _Nullable)error;
- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                             function:(GarnetNativeFunction *)function
                      linkedFunctions:(nullable NSArray<id> *)linkedFunctions
        supportIndirectCommandBuffers:(BOOL)supportIcb
                                error:(NSError * _Nullable * _Nullable)error;
- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                             function:(GarnetNativeFunction *)function
                      linkedFunctions:(nullable NSArray<id> *)linkedFunctions
                linkedFunctionGroups:(const std::unordered_map<std::string, std::vector<std::string>> * _Nullable)linkedGroups
              externalLinkedTargets:(const std::vector<gm::native::NativeExternalLinkedTarget> * _Nullable)externalTargets
        supportIndirectCommandBuffers:(BOOL)supportIcb
                                error:(NSError * _Nullable * _Nullable)error;
- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                             function:(GarnetNativeFunction *)function
                      linkedFunctions:(nullable NSArray<id> *)linkedFunctions
              externalLinkedTargets:(const std::vector<gm::native::NativeExternalLinkedTarget> * _Nullable)externalTargets
        supportIndirectCommandBuffers:(BOOL)supportIcb
                                error:(NSError * _Nullable * _Nullable)error;
/* 0 keeps the compiled limit. */
- (void)gmLimitTotalThreads:(NSUInteger)limit;
/* The limits of the descriptor, and the descriptor itself if the pipeline accepts more binary functions. */
- (void)gmApplyDescriptor:(MTLComputePipelineDescriptor *)descriptor;
- (nullable id)functionHandleWithFunction:(id)function;
- (nullable id)functionHandleWithName:(NSString *)name;
- (nullable id)newVisibleFunctionTableWithDescriptor:(id)descriptor;
- (nullable id)newIntersectionFunctionTableWithDescriptor:(id)descriptor;
/* Lazily register this PSO in the device ICB mirror table; returns its GPU VA
 * (0 if the PSO was not created with supportIndirectCommandBuffers=YES). */
- (uint64_t)gmEnsureIcbMirrorGpuVA;
/* The same mirror for the runtime's own indirect dispatches, whatever the pipeline
 * descriptor said; 0 if the expander cannot drive the kernel. */
- (uint64_t)gmEnsureDispatchMirrorGpuVA;
- (uint32_t)gmIcbPsoId;
- (const uint32_t *)gmDefaultThreadgroupSize; /* the size compiled with the pipeline */

- (BOOL)gmGetKernelForLocalSize:(const uint32_t *)localSize
                        partial:(BOOL)partial
                      outKernel:(gm::native::NativeCompiledKernel &)outKernel
                          error:(NSError * _Nullable * _Nullable)error;
- (BOOL)gmGetKernelForLocalSize:(const uint32_t *)localSize
                        partial:(BOOL)partial
              foldedIndirectGrid:(BOOL)folded
                       outKernel:(gm::native::NativeCompiledKernel &)outKernel
                           error:(NSError * _Nullable * _Nullable)error;
- (BOOL)gmGetMlxWmmaKernelWithDesc:(const gm::native::NativeMlxWmmaCompileDesc &)desc
                         outKernel:(gm::native::NativeCompiledKernel &)outKernel
                             error:(NSError * _Nullable * _Nullable)error;
- (GarnetNativeFunction *)gmFunction;
- (const std::shared_ptr<const gm::native::NativeKernelBindings> &)gmBindings;
- (BOOL)gmMatchesMlxWmma:(gm::native::NativeWmmaKernelMatch &)outMatch;
- (BOOL)gmGetMpsConv2dProof:(gm::native::NativeMpsConv2dProof &)outProof;
/* Dispatches of these pipelines have all their addresses checked before submission. */
- (BOOL)gmChecksAddresses;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeCommandQueue : NSObject {
@package
    /* Queue SPI state; see gm_native_objc_command_spi.mm. */
    dispatch_queue_t _completionQueue;
    dispatch_queue_t _submissionQueue;
    NSUInteger _gpuPriority;
    NSUInteger _bgPriority;
    BOOL _skipRender;
    BOOL _profilingEnabled;
    BOOL _openGLQueue;
    id _Nullable _logState;
}

@property (nonatomic, readonly, nullable, strong) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device
        maxCommandBufferCount:(NSUInteger)maxCount;

- (nullable id)commandBuffer;
- (nullable id)commandBufferWithUnretainedReferences;
- (dispatch_queue_t)gmExecQueue;
- (dispatch_queue_t)gmRetireQueue;
- (void)gmMarkRetireQueue;
- (BOOL)gmIsOnRetireQueue;
- (uint64_t)gmLastComputeSeq;
- (void)gmSetLastComputeSeq:(uint64_t)seq;
- (void)gmSetLastComputeSeq:(uint64_t)seq tlVal:(uint64_t)tlVal;
- (uint64_t)gmLastSdmaSeq;
- (void)gmSetLastSdmaSeq:(uint64_t)seq;
- (void)gmSetLastSdmaSeq:(uint64_t)seq tlVal:(uint64_t)tlVal;
- (uint64_t)gmLastGfxSeq;
- (uint64_t)gmLastGfxCompSeq;
- (void)gmSetLastGfxSeq:(uint64_t)seq compSeq:(uint64_t)compSeq tlVal:(uint64_t)tlVal;
- (gm::native::QueueEngineState)gmEngineStateSnapshot;
- (void)gmClearWaitedEngines:(const gm::native::CrossEngineOrderPlan &)plan;
- (nullable gm::native::NativeTimelineEvent *)gmEnsureQueueTimeline:(const gm::native::NativeTimelineBackendOps &)ops
                                                             roPage:(const gm::native::NativeTimelineRoPage * _Nullable)roPage;
- (uint64_t)gmAllocQueueTimelineVal;
/* For work of other queues, which can outlive this one. */
- (std::shared_ptr<gm::native::NativeTimelineEvent>)gmQueueTimeline;
- (uint64_t)gmNextQueueTimelineVal;
- (BOOL)gmTryHoldCommandBuffer:(GarnetNativeCommandBuffer *)cb
                         input:(const gm::native::CommitAndHoldInput &)input;
- (void)gmFlushHeldCommandBuffers;
/* -enqueue reserves a place; -commit then runs the buffers in the order of their places. */
- (uint64_t)gmReserveEnqueueTicket;
- (void)gmDropEnqueueTicket:(uint64_t)ticket;
- (void)gmCommitInOrder:(GarnetNativeCommandBuffer *)cb ticket:(uint64_t)ticket;
- (void)gmFlushAndEnqueueImmediate:(nullable GarnetNativeCommandBuffer *)cb;
- (void)gmFlushHeldIfContains:(uint64_t)cbId;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeCommandBuffer : NSObject {
@package
    /* Host-clock seconds, as CACurrentMediaTime(). */
    std::atomic<double> _kernelStartTime;
    std::atomic<double> _kernelEndTime;
    std::atomic<double> _gpuStartTime;
    std::atomic<double> _gpuEndTime;
    BOOL _unretainedReferences;
    uint64_t _logVA; /* where os_log of this command buffer goes; 0 = nowhere */
    NSUInteger _errorOptions;
    NSUInteger _protectionOptions;
}

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
/* Metal keeps the queue alive for as long as any of its command buffers is. */
@property (nonatomic, readonly, nullable, strong) GarnetNativeCommandQueue *commandQueue;
@property (nonatomic, readonly) MTLCommandBufferStatus status;
@property (nonatomic, readonly, nullable) NSError *error;
@property (nonatomic, copy, nullable) NSString *label;

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device
                       queue:(GarnetNativeCommandQueue *)queue;

- (nullable id)computeCommandEncoder;
- (nullable id)computeCommandEncoderWithDescriptor:(id)descriptor;
- (nullable id)blitCommandEncoder;
- (nullable id)blitCommandEncoderWithDescriptor:(id)descriptor;
- (nullable id)renderCommandEncoderWithDescriptor:(id)descriptor;
- (nullable id)accelerationStructureCommandEncoder;
- (void)presentDrawable:(id)drawable;
- (void)presentDrawable:(id)drawable atTime:(CFTimeInterval)presentationTime;
- (void)encodeSignalEvent:(id)event value:(uint64_t)value;
- (void)encodeWaitForEvent:(id)event value:(uint64_t)value;
- (void)enqueue;
- (void)commit;
- (void)commitAndHold;
- (void)gmMarkIoSurfaceWrite;
- (BOOL)gmHasStagedIoSurfaceWrite;
- (void)gmRunCompletionHandlers;
- (void)encodeWaitForEvent:(id)event value:(uint64_t)value timeout:(uint32_t)timeoutMS;
- (void)presentDrawable:(id)drawable afterMinimumDuration:(CFTimeInterval)duration;
- (void)waitUntilScheduled;
- (void)waitUntilCompleted;
- (void)addScheduledHandler:(void (^)(id commandBuffer))block;
- (void)addCompletedHandler:(void (^)(id commandBuffer))block;

/* Internal hooks for modular render/texture/drawable encoders (hidden). */
- (std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)gmCore;
- (void)gmRecordEncodeError:(NSError *)error;
- (void)gmRetainInFlight:(id)obj;
- (void)gmMarkPendingBuildAS:(id)as;
- (BOOL)gmHasPendingBuildAS:(id)as;
/* Before commit: order, events and completion then follow `queue`. */
- (void)gmMoveToQueue:(GarnetNativeCommandQueue *)queue;
- (BOOL)gmRetainResidencySnapshot:(NSArray *)snapshot;
- (void)gmAppendExternalBatch:(NSError * _Nullable (^)(void))block;
/* An encodeWaitForEvent: is already part of this command buffer. */
- (BOOL)gmHasEncodedWaits;
/* Set by the calls that commit and then wait for the submission. */
@property (nonatomic) BOOL gmCallerWaitsForSubmit;
/* Nonzero when such a call returned early; see SubmitLagTracker. */
@property (nonatomic) uint64_t gmLagTicket;
- (BOOL)gmSubmitMayLag;
- (BOOL)commitAndWaitUntilSubmitted;
- (void)gmAppendRenderPassBatch:(NSError * _Nullable (^)(const gm::native::mtl::RenderPassSubmitCtx &,
                                                           gm::native::mtl::RenderPassSubmitOut &))block
                   hasTaskDraws:(BOOL)hasTaskDraws;
- (void)gmAppendRenderPassBatch:(NSError * _Nullable (^)(const gm::native::mtl::RenderPassSubmitCtx &,
                                                           gm::native::mtl::RenderPassSubmitOut &))block
                   hasTaskDraws:(BOOL)hasTaskDraws
              writesIoAccelVram:(BOOL)writesIoAccelVram;
- (void)gmAppendAsyncWorkBatch:(NSError * _Nullable (^)(gm::native::mtl::RenderPassSubmitOut &))block;
/* Work the block submits to the compute ring without waiting; `surfaces` are the
 * textures it reads or writes (true), prepared and retired as for a dispatch. */
- (void)gmAppendComputeWorkBatch:(NSError * _Nullable (^)(gm::native::mtl::RenderPassSubmitOut &))block
                        surfaces:(const std::vector<std::pair<GarnetNativeTexture *, bool>> &)surfaces;
- (void)gmAppendSignalFence:(id)fence generation:(uint64_t)gen;
- (void)gmAppendWaitFence:(id)fence generation:(uint64_t)gen;
- (void)gmAppendSampleTimestamp:(id)sampleBuffer
                    sampleIndex:(NSUInteger)sampleIndex
                       dstGpuVA:(uint64_t)dstGpuVA
                          invL2:(BOOL)invL2;
- (void)gmAppendPendingDrawable:(id)drawable atTime:(CFTimeInterval)presentationTime;
- (void)gmSetHoldId:(uint64_t)cbId;
- (void)gmDispatchCommitted;
- (void)gmEnqueueOnExecQueue:(dispatch_queue_t)execQueue;
- (BOOL)gmAllocateTransientBytes:(const void *)bytes
                          length:(uint64_t)length
                        outGpuVA:(uint64_t &)outVA
                           error:(NSError * _Nullable * _Nullable)error;
- (BOOL)gmAllocateTransientBytes:(const void *)bytes
                          length:(uint64_t)length
                        outGpuVA:(uint64_t &)outVA
                       outCpuPtr:(const void * _Nullable * _Nullable)outCpuPtr
                           error:(NSError * _Nullable * _Nullable)error;
- (void)gmEndActiveEncoder:(id)encoder;
- (void)gmAppendPrebuiltKernelDispatch:(const gm::native::NativeCompiledKernel &)kernel
                                 local:(const uint32_t *)local
                                groups:(const uint32_t *)groups
                             bufferVAs:(const std::vector<uint64_t> &)bufferVAs
                           bindingRefs:(const std::vector<gm::native::mtl::BindingRef> &)refs
                       retainedBuffers:(const std::vector<GarnetNativeBuffer *> &)retained
                              usedWmma:(BOOL)usedWmma;
- (uint32_t)gmWmmaDispatchCount;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeComputeCommandEncoder : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;

- (void)setComputePipelineState:(id)pipelineState;
- (void)setTexture:(nullable id)texture atIndex:(NSUInteger)index;
- (void)setTextures:(const id _Nullable __unsafe_unretained * _Nullable)textures withRange:(NSRange)range;
- (void)setSamplerState:(nullable id)sampler atIndex:(NSUInteger)index;
- (void)setSamplerStates:(const id _Nullable __unsafe_unretained * _Nullable)samplers withRange:(NSRange)range;
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope;
- (void)setBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setAccelerationStructure:(nullable id)accelerationStructure
                   atBufferIndex:(NSUInteger)bufferIndex;
- (void)setVisibleFunctionTable:(nullable id)visibleFunctionTable
                  atBufferIndex:(NSUInteger)bufferIndex;
- (void)setVisibleFunctionTables:(const id _Nullable __unsafe_unretained * _Nullable)visibleFunctionTables
                 withBufferRange:(NSRange)range;
- (void)setIntersectionFunctionTable:(nullable id)intersectionFunctionTable
                       atBufferIndex:(NSUInteger)bufferIndex;
- (void)setIntersectionFunctionTables:(const id _Nullable __unsafe_unretained * _Nullable)intersectionFunctionTables
                      withBufferRange:(NSRange)range;
- (BOOL)gmBindTensor:(const gm::native::NativeTensorGpuDescriptor &)desc
            dataType:(NSInteger)type
             atIndex:(NSUInteger)index;
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)dispatchThreadgroups:(MTLSize)threadgroupsPerGrid
       threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup;
- (void)dispatchThreads:(MTLSize)threadsPerGrid
  threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup;
- (void)sampleCountersInBuffer:(id)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier;
- (void)updateFence:(id)fence;
- (void)waitForFence:(id)fence;
- (void)endEncoding;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeBlitCommandEncoder : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;

- (void)copyFromBuffer:(id)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
              toBuffer:(id)destinationBuffer
     destinationOffset:(NSUInteger)destinationOffset
                  size:(NSUInteger)size;
- (void)copyFromBuffer:(id)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
            sourceSize:(MTLSize)sourceSize
             toTexture:(id)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin;
- (void)copyFromTexture:(id)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
               toBuffer:(id)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
 destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
destinationBytesPerImage:(NSUInteger)destinationBytesPerImage;
- (void)copyFromTexture:(id)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
              toTexture:(id)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin;
- (void)fillBuffer:(id)buffer range:(NSRange)range value:(uint8_t)value;
- (void)sampleCountersInBuffer:(id)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier;
- (void)updateFence:(id)fence;
- (void)waitForFence:(id)fence;
- (void)endEncoding;

@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_OBJECTS_H */
