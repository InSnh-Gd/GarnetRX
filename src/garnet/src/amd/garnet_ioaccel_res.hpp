// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Kernel IOAccelResource2 / GarnetVidMemory shared VRAM registry, runtime
// offset prober wiring, GART-staged SDMA pageon/pageoff, and 'GRNT' ABI 2.2
// selectors 59 (IOACCEL_RES_IMPORT) and 60 (IOACCEL_RES_SYNC_STATE).

#pragma once

#include <stdint.h>
#include <IOKit/IOReturn.h>
#include <mach/mach_types.h>

#include "../GarnetNativeABI.h"
#include "amdgpu_sdma.h"
#include "garnet_ioaccel_res_pure.h"
#include "native_s1c.h"

namespace amdgpu {
namespace ioaccel_res {

using garnet_ioaccel::GarnetPidAllocEntry;
using garnet_ioaccel::GarnetDriverAllocSummary;

using S3PushRangeFn = bool (*)(void *ctx, uint64_t mc, uint64_t size, bool hi,
                               bool dcc, uint8_t dccMaxBlock);

// True when default-ON (unless garnet-ioaccel-res=0), GPU not hung, and offset prober is kValid.
bool is_enabled();

// True when RDNA4N_CAP_IOACCEL_RES should be advertised in GET_INFO (kUnprobed/kProbing/kValid,
// false when garnet-ioaccel-res=0, GPU hung, or prober failed closed).
bool is_cap_advertised();

// True once GarnetOffsetProber has latched kValid across all core pointer checks.
bool is_prober_valid();
bool note_display_source(void *res, void *surface, uint32_t dispIdx, void *md);

void shutdown();

// vhook dispatch for GARNET_VC_RESOURCE (18, 40, 46, 47, 55, 57, 62) and
// GARNET_VC_VIDMEMORY (18, 43, 61, 62). Returns 1 if handled, 0 for legacy fallback.
int handle_vhook(uint32_t cls, uint32_t slot, void *self,
                 const uint64_t *args, uint32_t nargs, uint64_t *ret);

// mm_hook dispatch for GARNET_MM_{COMMIT,RELEASE,UPDATE,FREE} (0..3).
int handle_mm_hook(uint32_t op, void *obj);

// 'GRNT' ABI 2.2 selectors 59 and 60.
IOReturn handle_import(const N1cRef &ref, task_t callerTask,
                       const rdna4n_ioaccel_res_import_in *in,
                       rdna4n_ioaccel_res_import_out *out);

IOReturn handle_sync_state(const N1cRef &ref, task_t callerTask,
                           const rdna4n_ioaccel_res_sync_in *in,
                           rdna4n_ioaccel_res_sync_out *out);

// WindowServer-only protected video IOSurface GPU-VM import (selector 62).
// Strictly gated on UID 88 + proc_name == "WindowServer" + callerTask == fTask;
// maps IOMemoryDescriptor (via IOSubMemoryDescriptor::withSubRange) into GPU VM ONLY
// with zero CPU VA exposure.
IOReturn handle_protected_iosurface_import(const N1cRef &ref, task_t callerTask,
                                           const rdna4n_protected_iosurf_import_in *in,
                                           rdna4n_protected_iosurf_import_out *out);

// Called outside s->lock (Rank 1) via detached_sys_release() when a Session BO
// aliasing a GarnetSharedVramBo is freed (only pass leak=true in OOM fallback).
void release_shared_bo(void *sharedBoPtr, bool leak);

// Lock-safe snapshot of a GarnetSharedVramBo backing an IOAccelResource2* / IOSurface*
// for DisplayPipe zero-copy scanout. When lookup_scanout_bo_for_res() returns true,
// out->bo_token carries a +1 refcount that the caller must release via release_scanout_bo().
struct ScanoutBoSnap {
    void    *bo_token     { nullptr };
    uint64_t gpu_mc       { 0ull };
    uint64_t size         { 0ull };
    uint32_t vram_pitch   { 0u };
    uint32_t width        { 0u };
    uint32_t height       { 0u };
    uint32_t surf_bpr     { 0u };
    uint32_t iosurface_id { 0u };
    bool     vis          { false };
    bool     vram_valid     { false };
    bool     gpu_dirty      { false };
    bool     seed_known     { false };
    uint32_t live_seed      { 0u };
    uint32_t synced_seed    { 0u };
    uint64_t write_gen      { 0ull };
    bool     producer_ready { false };
    uint8_t  swizzle_mode   { 0u }; // 0 = SW_LINEAR, 3 = SW_64KB_2D
    bool     dcc            { false };
    uint8_t  dcc_max_block  { 2u }; // 0 = 64B, 1 = 128B, 2 = 256B
};

bool lookup_scanout_bo_for_res(void *resPtr, void *surfPtr, ScanoutBoSnap *out);
bool prepare_scanout_bo_for_res(void *resPtr, void *surfPtr,
                                bool *outDidPageon = nullptr,
                                bool *outProducerBusy = nullptr);
bool pageoff_scanout_bo_for_fallback(void *resPtr, void *surfPtr, void *mdPtr);
void retain_scanout_bo(void *boToken);
void release_scanout_bo(void *boToken, bool leak);

// Called by n1c_s3_evict_vram() during quiesced S3 suspend (after MES UMQs and
// rings have stopped): discards Volatile/Empty purgeable shared BOs without
// queueing SDMA copy ranges and registers every NonVolatile live GarnetSharedVramBo once.
bool s3_collect_vram_ranges(S3PushRangeFn fn, void *ctx,
                            uint64_t *outDiscardedBytes = nullptr,
                            uint32_t *outDiscardedBos = nullptr);

// Singular IOAccelResource2::setPurgeable kernel entry point (kPurgeNonVolatile=0,
// kPurgeVolatile=1, kPurgeEmpty=2, kPurgeKeepCurrent=3). Returns kIOReturnNotFound
// for resources not backed by a GarnetSharedVramBo, kIOReturnBusy when Empty is
// requested while UMQ-mapped or scanout-pinned, or kIOReturnSuccess.
IOReturn ioaccel_res_set_purgeable(void *resSelf, uint32_t requestedState,
                                   uint32_t *outOldState);

// Aggregates live per-PID and driver-private VRAM/GTT totals across active sessions,
// driver PT/deferred/recycle pools, and gLiveSharedBos (excluding purged BOs, with
// zero double-counting of aliased sharedVramBo handles).
IOReturn ioaccel_res_describe_allocations(
    GarnetPidAllocEntry *outEntries,
    uint32_t maxEntries,
    uint32_t *outCount,
    uint64_t *outDriverVramBytes,
    uint64_t *outDriverGttBytes,
    GarnetDriverAllocSummary *outSummary = nullptr);

// Internal collector implemented in garnet_ioaccel_res.cpp for ioaccel_res_describe_allocations().
void collect_shared_allocations(garnet_ioaccel::DriverAllocAccumulator *acc);

// Called on S3 suspend (before VRAM eviction) and driver teardown to evict all
// cached persistent IOVA mappings and reset multi-slot VMID 0 GART state so zero
// stale IOVAs survive S3.
void s3_evict_iova_cache();

// Diagnostic A/B readback microbenchmark (GarnetDriverDiag action 118: dmabench).
// Executes `iters` real VRAM->sysmem readbacks of `sizeBytes` through the
// production multi-slot VMID 0 GART + bounded LRU persistent IOVA + SDMA0 path.
IOReturn run_dma_bench(BringupContext &ctx, uint32_t iters, uint32_t sizeBytes,
                       uint64_t out[8]);

// Same-task retired VRAM recycle pool lifecycle hooks (VRAM pressure, session close, shutdown).
// flush_recycle_pool_pressure_locked() MUST be called with gVramPoolLock held.
void flush_recycle_pool_pressure_locked(uint64_t *outWaitGfx, uint64_t *outWaitKcq);
void flush_recycle_pool_pid(int32_t pid);
void flush_recycle_pool_all();

} // namespace ioaccel_res

using ioaccel_res::GarnetPidAllocEntry;
using ioaccel_res::GarnetDriverAllocSummary;
using ioaccel_res::ioaccel_res_set_purgeable;
using ioaccel_res::ioaccel_res_describe_allocations;

} // namespace amdgpu
