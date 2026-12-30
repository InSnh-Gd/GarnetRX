/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_objects_internal.h - Private (hidden-visibility) cross-TU
 * declarations shared solely among gm_native_objc_objects.mm,
 * gm_native_objc_command.mm, and gm_native_objc_encoders.mm.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_OBJECTS_INTERNAL_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_OBJECTS_INTERNAL_H

#import "gm_native_objc_objects.h"
#import "gm_native_objc_counters.h"
#include "gm_native_nmairpk1.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

NS_ASSUME_NONNULL_BEGIN

@class GarnetNativeTexture;

namespace gm::native::objc_detail {

struct ComputeIcbExecParams {
    uint64_t icb_va = 0ull;
    uint32_t max_commands = 0u;
    uint32_t allowed_mask = 0u;
    uint32_t flags = 0u;
    uint32_t parent_pso_id = 0u;
    uint32_t direct_location = 0u;
    uint32_t direct_length = 0u;
    uint64_t indirect_range_va = 0ull;
    std::vector<uint64_t> parent_vas;
    /* Stage table of each pipeline that reads textures or samplers, by ICB pipeline id. */
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> stage_templates;
    /* IOSurface textures in those tables, and whether a kernel may write them. */
    std::vector<std::pair<GarnetNativeTexture *, bool>> surfaces;
};

__attribute__((visibility("hidden")))
NSInteger status_to_err_code(gm::native::mtl::MtlStatus st);

__attribute__((visibility("hidden")))
NSError * _Nullable gmRunComputeIcbBlock(gm::native::mtl::GarnetDeviceCore &core,
                                         const ComputeIcbExecParams &p,
                                         uint64_t &out_seq);

} // namespace gm::native::objc_detail

namespace gm::native::mtl {

/* Copy between the CPU-side and VRAM-side halves of a Managed buffer. */
enum class ManagedCopyKind : uint8_t { None = 0, Upload, Readback };

struct ComputeDispatchItem {
    GarnetNativeComputePipelineState *pipeline = nil;
    bool hasPrebuiltKernel = false;
    uint32_t rawUserSgprs = 0u; /* the prebuilt kernel takes rawUserData instead of a stage table */
    uint32_t rawUserData[6] = {};
    gm::native::NativeCompiledKernel prebuiltKernel;
    uint32_t local[3] = {1u, 1u, 1u};
    uint32_t groups[3] = {1u, 1u, 1u};
    uint32_t grid[3] = {0u, 0u, 0u};
    bool useDispatchThreads = false;
    bool isNonUniform = false;
    std::vector<uint64_t> bufferVAs;
    std::vector<uint32_t> bufferAccessFlags;
    std::vector<gm_native_bo_access_t> bufferRanges;
    std::vector<BindingRef> bindingRefs;
    std::vector<GarnetNativeBuffer *> retainedBuffers;
    uint64_t imageTableVA = 0;
    gm::native::NativeAddressCheckInput addressCheck;
    std::vector<GarnetNativeTexture *> textures;
    std::vector<uint8_t> textureWritten;
    std::vector<GarnetNativeTexture *> writtenTextures;
    uint32_t dynamicLdsBytes = 0u;
    bool barrierBefore = false;
    /* Non-zero indirectVA: the GPU reads the group counts, groups[] is unused. */
    uint64_t indirectVA = 0ull;
    /* Set for indirect dispatches routed through the compiler's 1D-folded
     * variant and GPU fold pre-pass. */
    bool foldIndirectGrid = false;
    uint64_t foldedIndirectArgsVA = 0ull;
    uint64_t indirectBoId = 0ull;
    uint64_t indirectOffset = 0ull;
    /* dispatchThreadsWithIndirectBuffer: sizes are read from here at submit. */
    GarnetNativeBuffer *indirectThreads = nil;
    /* setStageInRegionWithIndirectBuffer: the region is read from here at submit. */
    GarnetNativeBuffer *indirectRegion = nil;
    uint32_t threadLimit = 0u;
    uint8_t *imageTableCpu = nullptr;
    /* Compute imageblock, placed behind the other local memory. */
    uint32_t imageblockStride = 0u;
    uint32_t imageblockSize[2] = {0u, 0u}; /* 0 = the threadgroup size */
    uint32_t imageblockBase = 0u;
    ManagedCopyKind managedCopy = ManagedCopyKind::None;
    bool managedCopyLast = true;
    bool exactWriteRanges = false;
    GarnetNativeBuffer *managedBuf = nil;
};

/* Sizes the imageblock once the threadgroup size is known and describes it in the table. */
bool place_imageblock(ComputeDispatchItem &item, uint8_t *table);

/* The function a pipeline with this stage input compiles; `function` itself without attributes. */
GarnetNativeFunction *_Nullable function_with_stage_input(GarnetNativeFunction *function,
                                                          MTLStageInputOutputDescriptor *_Nullable descriptor,
                                                          NSError *_Nullable *_Nullable error);

/* Fills in the sizes of every indirect thread dispatch and drops the empty ones. */
NSError * _Nullable resolve_indirect_thread_dispatches(std::vector<ComputeDispatchItem> &dispatches);

struct BlitCopyItem {
    GarnetNativeBuffer *srcBuf = nil;
    GarnetNativeBuffer *dstBuf = nil;
    uint64_t srcVA = 0ull;
    uint64_t dstVA = 0ull;
    uint64_t size = 0ull;
    bool sparse = false;
    /* srcBuf and dstBuf are the same buffer; a readback gets its addresses at submit. */
    ManagedCopyKind managedCopy = ManagedCopyKind::None;
    bool managedCopyLast = true;
};

struct BlitFillItem {
    GarnetNativeBuffer *dstBuf = nil;
    uint64_t dstVA = 0ull;
    uint64_t size = 0ull;
    uint8_t value = 0u;
    bool sparse = false;
};

/* Caller holds core.diskCacheMutex. Shared lazy GRBA v3 writable cache init
 * (sandbox-safe _CS_DARWIN_USER_CACHE_DIR, GARNET_NATIVE_DISK_CACHE=0 disables; WS always OFF). */
__attribute__((visibility("hidden")))
gm::native::NativeIsaDiskCache * _Nullable ensure_disk_cache_locked(GarnetDeviceCore &core,
                                                                    bool isWs);

/* Shared read-only NMAIRPK1 system shader pack lookup (zero writes; silent miss
 * when absent, Seatbelt-denied, or identity-mismatched). */
__attribute__((visibility("hidden")))
bool lookup_shader_pack_entry(const std::shared_ptr<GarnetDeviceCore> &core,
                              const std::string &functionName,
                              const gm::native::Sha256Digest &variantKey,
                              gm::native::Nmairpk1Stage wantStage,
                              gm::native::Nmairpk1FunctionRecord &outRecord);

/* Read-only system GRBA v4 prewarm PSO cache fallback (consulted only after
 * per-app/user cache misses; disabled via GARNET_SKIP_SHADER_PREWARM=1). */
__attribute__((visibility("hidden")))
bool lookup_prewarm_pso_entry(const std::shared_ptr<GarnetDeviceCore> &core,
                              const gm::native::Sha256Digest &key,
                              gm::native::IsaCacheEntry &outEntry);

/* No-op unless GARNET_PSO_PREWARM_WRITE=1 (used by garnet-shader-prewarm). */
__attribute__((visibility("hidden")))
void store_prewarm_pso_entry(const std::shared_ptr<GarnetDeviceCore> &core,
                             const gm::native::IsaCacheEntry &entry);

} // namespace gm::native::mtl

/* -------------------------------------------------------------------------
 * Internal command-buffer recording bridge (hidden, cross-TU categories)
 * ------------------------------------------------------------------------- */

@interface GarnetNativeCommandBuffer (InternalRecording)
- (void)gmAppendBarrier;
- (void)gmAppendComputeDispatch:(gm::native::mtl::ComputeDispatchItem)item;
- (void)gmAppendBlitCopy:(gm::native::mtl::BlitCopyItem)item;
- (void)gmAppendBlitFill:(gm::native::mtl::BlitFillItem)item;
- (BOOL)gmIsEncoderActive:(id)encoder;
- (void)gmMarkRetirementUnconfirmed;
@end

@interface GarnetNativeComputeCommandEncoder (InternalInit)
- (instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                               device:(GarnetDevice *)device;
- (void)gmSetEndSampleTimestamps:(std::vector<gm::native::mtl::PassSampleRequest>)endSamples;
- (void)gmSetDispatchType:(MTLDispatchType)type;
- (void)gmDispatchThreadsFromArguments:(GarnetNativeBuffer *)arguments offset:(NSUInteger)offset;
- (nullable GarnetNativeBuffer *)gmIndirectArgs:(nullable id)buffer offset:(NSUInteger)offset length:(NSUInteger)length;
- (void)gmExecuteComputeIcb:(id)icb
             indirectBuffer:(nullable id)indirectBuffer
             indirectOffset:(NSUInteger)offset
                      range:(NSRange)range
                 isIndirect:(BOOL)isIndirect;
@end

@interface GarnetNativeCommandBuffer (ResidencyForwarding)
- (void)useResidencySets:(const id _Nonnull __unsafe_unretained * _Nullable)sets count:(NSUInteger)count;
@end

@interface GarnetNativeBlitCommandEncoder (InternalInit)
- (nullable GarnetNativeCommandBuffer *)gmLiveCommandBuffer;
- (instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                               device:(GarnetDevice *)device;
- (void)gmSetEndSampleTimestamps:(std::vector<gm::native::mtl::PassSampleRequest>)endSamples;
@end

/* MTLTensorSlice without requiring the macOS 26 SDK. */
typedef struct {
    __unsafe_unretained id _Nullable origin;
    __unsafe_unretained id _Nullable dimensions;
} GmTensorSlice;

@interface GarnetNativeBlitCommandEncoder (GarnetNativeFill)
- (void)fillBuffer:(id)buffer range:(NSRange)range pattern4:(uint32_t)pattern;
- (void)fillTexture:(id)texture level:(NSUInteger)level slice:(NSUInteger)slice region:(MTLRegion)region
              bytes:(const void *)bytes length:(NSUInteger)length;
- (void)fillTexture:(id)texture level:(NSUInteger)level slice:(NSUInteger)slice region:(MTLRegion)region
              color:(MTLClearColor)color;
- (void)fillTexture:(id)texture level:(NSUInteger)level slice:(NSUInteger)slice region:(MTLRegion)region
              color:(MTLClearColor)color pixelFormat:(MTLPixelFormat)format;
- (void)copyFromTensor:(id)sourceTensor sourceOrigin:(id)sourceOrigin sourceDimensions:(id)sourceDimensions
              toTensor:(id)destinationTensor destinationOrigin:(id)destinationOrigin
 destinationDimensions:(id)destinationDimensions;
- (void)copyFromTensor:(id)sourceTensor sourceSlice:(GmTensorSlice)sourceSlice
              toTensor:(id)destinationTensor destinationSlice:(GmTensorSlice)destinationSlice;
@end

namespace gm::native::mtl {
struct ManagedUploadGpuWait {
    std::shared_ptr<NativeTimelineEvent> timeline;
    uint64_t value = 0ull;
    bool takeOver = false; /* newer ranges are dirty: upload them behind the wait */
};
} // namespace gm::native::mtl

@interface GarnetNativeBuffer (ManagedCopies)
/* Moves the pending uploads into copies that `owner` submits. NO when there are none, or when they
 * are small enough for the CPU to write into VRAM directly. `foreign` tells whether another queue's
 * upload is outstanding, `shared` whether several queues use the buffer. */
- (BOOL)gmTakeManagedUploadForOwner:(const void * _Nullable)owner
                             copies:(std::vector<gm::native::mtl::BlitCopyItem> *)copies
                            foreign:(BOOL *)foreign
                             shared:(bool *)shared;
/* `timelineValue` on `timeline` covers the copies, or is 0 when they did not signal it. */
- (void)gmPublishManagedUploadWithComputeSeq:(uint64_t)computeSeq
                                     sdmaSeq:(uint64_t)sdmaSeq
                                    timeline:(const std::shared_ptr<gm::native::NativeTimelineEvent> &)timeline
                               timelineValue:(uint64_t)timelineValue;
- (void)gmAbandonManagedUpload;
/* Orders `owner` behind uploads another queue has submitted: hands out a timeline wait for the next
 * submission, or waits here when there was no signal. `repeated`: that queue has taken ranges without submitting
 * them yet, and they are dirty again so that this queue copies them itself. */
- (BOOL)gmOrderManagedUploadForOwner:(const void * _Nullable)owner
                            repeated:(BOOL *)repeated
                             gpuWait:(gm::native::mtl::ManagedUploadGpuWait * _Nullable)gpuWait
                           timeoutNS:(uint64_t)timeoutNS
                               error:(NSError * _Nullable * _Nullable)error;
/* Atomically takes 1..N coalesced dirty-range readback copies back to the CPU side. NO when nothing was written.
 * `keepRecords`: another queue that syncs before these copies run still has to copy the ranges itself. */
- (BOOL)gmTakeManagedReadbackInto:(std::vector<gm::native::mtl::BlitCopyItem> *)outCopies
                        forceFull:(BOOL)forceFull
                      keepRecords:(BOOL)keepRecords
                      extraRanges:(const gm::native::NativeManagedBufferState::DirtyRange * _Nullable)extraRanges
                       extraCount:(uint32_t)extraCount
                        outRanges:(gm::native::NativeManagedBufferState::DirtyRange *)outRanges
                         outCount:(uint32_t *)outCount;
- (void)gmRestoreManagedReadbackRanges:(const gm::native::NativeManagedBufferState::DirtyRange *)ranges
                                 count:(uint32_t)count;
@end

NS_ASSUME_NONNULL_END

namespace gm::native::mtl {

inline NSError * _Nullable sync_managed_dual_copy_buf(
    GarnetNativeBuffer * _Nullable mbuf,
    bool markGpuWritten,
    bool consumeGl2Inv,
    bool &outNeedsGl2Inv) {
    if (!mbuf || ![mbuf gmIsManagedDualCopy]) return nil;
    NSError *upErr = nil;
    if (![mbuf gmSyncManagedUploadIfNeeded:&upErr]) {
        return upErr ?: make_native_objc_error(4, @"Managed dual-copy SDMA upload failed");
    }
    if (consumeGl2Inv && [mbuf gmConsumeManagedNeedsGl2Inv]) {
        outNeedsGl2Inv = true;
    }
    if (markGpuWritten && ![mbuf gmIsReadOnly]) {
        [mbuf gmMarkManagedGpuWritten];
    }
    return nil;
}

inline void attach_external_iosurface_fence_wait(
    GarnetDeviceCore * _Nullable core,
    const gm::native::NativeTimelineBackendOps &tlOps,
    const gm::native::NativeTimelineRoPage * _Nullable tlRoPage,
    bool hasKernelTimelineDag,
    uint64_t timeoutNS,
    uint64_t token,
    uint64_t fenceVal,
    bool allowGpuWait,
    std::vector<std::shared_ptr<gm::native::NativeTimelineEvent>> &importedPool,
    std::vector<gm::native::NativeTimelineSubmitWait> &outWaits) {
    if (token == 0ull || fenceVal == 0ull || !tlOps.import_token) return;
    std::shared_ptr<gm::native::NativeTimelineEvent> extEv =
        core ? core->externalFenceCache.find(token) : std::shared_ptr<gm::native::NativeTimelineEvent>{};
    if (!extEv) {
        extEv = std::make_shared<gm::native::NativeTimelineEvent>();
        std::string ierr;
        if (!extEv->import_shared(tlOps, token, ierr)) return;
        extEv->set_ro_page(tlRoPage);
        if (core) core->externalFenceCache.put(token, extEv);
    }
    if (extEv->is_satisfied(fenceVal)) return;
    if (allowGpuWait && hasKernelTimelineDag && outWaits.size() < gm::native::kTimelineMaxDeps) {
        importedPool.push_back(extEv);
        outWaits.push_back({extEv.get(), fenceVal, 0u});
        return;
    }
    (void)extEv->wait(fenceVal, timeoutNS, nullptr);
}

} // namespace gm::native::mtl

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_OBJECTS_INTERNAL_H */
