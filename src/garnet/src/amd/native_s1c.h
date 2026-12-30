// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// native_s1c.h: Public kernel interface of the Garnet native GPU submission,
// session/VM, VRAM/GTT/host-import allocator, hang-recovery, and app-policy
// engine.

#pragma once

#include <stdint.h>
#include <IOKit/IOReturn.h>
#include <IOKit/IOTypes.h>
#include <mach/mach_types.h>

#include "../GarnetNativeABI.h"
#include "../GarnetUserClientABI.h"
#include "../garnet_version.h"
#include "amdgpu_vram.h"

class IOMemoryDescriptor;
class IOUserClient;

namespace amdgpu {

struct BringupContext;
struct IHEntry;
struct SDMALinearCopyOp;
struct SDMATiledSubWindowOp;

constexpr uint32_t kN1cKextBuild = GARNET_KEXT_BUILD;

// Legacy diagnostic user-client refusal sites.
constexpr uint32_t kN1cSiteAllocVRAM = 0u;
constexpr uint32_t kN1cSiteFreeVRAM  = 1u;
constexpr uint32_t kN1cSiteWriteVRAM = 2u;
constexpr uint32_t kN1cSiteSelfTest  = 3u;

struct N1cRef {
    uint32_t slot     { 0u };
    uint32_t id       { 0u };
    uint32_t gpuIndex { 0u };
};

// ---- Engine lifecycle & global latches -------------------------------------
void n1c_latch_pci_bars(const uint64_t *bases, const uint64_t *sizes, uint32_t count);
void n1c_latch_bar0_conflict(bool conflict);
void n1c_set_host_dram_top(uint64_t dramTop);
bool n1c_refuse_legacy(uint32_t site);
bool n1c_hung();
bool n1c_is_open();
bool n1c_ws_is_open();
bool n1c_rings_busy();
bool n1c_rings_busy_for_gfxoff();
bool n1c_multi_latched_on();
bool n1c_g1_latched_on();
bool n1c_apps_enabled();
void n1c_shutdown();

// ---- Session open / close / role marking -----------------------------------
IOReturn n1c_open(BringupContext &ctx, bool ws, N1cRef *out);
void     n1c_close(const N1cRef &ref, const char *how);
void     n1c_unmap_for_close(const N1cRef &ref, IOUserClient *uc);
IOReturn n1c_mark_app(const N1cRef &ref, uint64_t key);
bool     n1c_app_denied_lockfree(const char *comm);
bool     n1c_app_allowed(const char *comm, bool *struckOut, bool *deniedOut, bool *strictOut);
void     n1c_video_strike(uint64_t appKey);

// ---- Native user-client selectors (ABI 1.x) --------------------------------
IOReturn n1c_hello(const N1cRef &ref, uint64_t clientAbi, uint64_t clientFlags, uint64_t out[4]);
IOReturn n1c_query_info(const N1cRef &ref, rdna4n_info *out, uint64_t *chipInfo = nullptr);
IOReturn n1c_read_regs(const N1cRef &ref, uint64_t off, uint64_t count, uint64_t instance, uint32_t *out);
IOReturn n1c_bo_create(const N1cRef &ref, const rdna4n_gem_create_in *in, uint64_t out[4]);
IOReturn n1c_bo_free(const N1cRef &ref, uint64_t handle);
IOReturn n1c_gem_va(const N1cRef &ref, const rdna4n_gem_va *in);
IOReturn n1c_ctx(const N1cRef &ref, const rdna4n_ctx *in, rdna4n_ctx *out);
IOReturn n1c_submit(const N1cRef &ref, const void *inBuf, uint32_t inBytes, uint64_t *seqOut);
IOReturn n1c_wait(const N1cRef &ref, uint64_t targetSeq, uint64_t timeoutNs, uint64_t out[3]);
IOReturn n1c_memory_for_handle(const N1cRef &ref, uint32_t handle, IOOptionBits *options, IOMemoryDescriptor **memory);

// Host import, buffer copy/fill, video info, GPU timestamp.
IOReturn n1c_bo_import_host(const N1cRef &ref, task_t task, uint64_t hostVa,
                            uint64_t size, uint64_t flags, uint64_t gpuVa, uint64_t out[4]);
IOReturn n1c_buffer_op(const N1cRef &ref, const rdna4n_buffer_op *in, bool fill, uint64_t *seqOut);
IOReturn n1c_query_video(const N1cRef &ref, rdna4n_video_info *out);
IOReturn n1c_query_timestamp(const N1cRef &ref, uint64_t *ticksOut);

// 64-bit timeline syncobj & software dependency queue selectors (ABI 2.0).
IOReturn n1c_timeline_create(const N1cRef &ref, uint32_t ownerUid,
                             const rdna4n_timeline_create_in *in,
                             rdna4n_timeline_create_out *out);
IOReturn n1c_timeline_destroy(const N1cRef &ref, uint32_t handle);
IOReturn n1c_timeline_query(const N1cRef &ref, uint32_t handle, uint64_t out[2]);
IOReturn n1c_timeline_signal(const N1cRef &ref, uint32_t handle, uint64_t value, uint64_t *outNewValue);
IOReturn n1c_timeline_wait(const N1cRef &ref, const rdna4n_timeline_wait_in *in,
                           rdna4n_timeline_wait_out *out);
IOReturn n1c_timeline_wait_async(const N1cRef &ref, uint32_t handle, uint64_t targetValue,
                                 uint64_t flags, uint64_t portKey, uint64_t callbackAddr,
                                 uint64_t refcon, const uint64_t asyncRef[8],
                                 bool *outAlreadySignaled);
IOReturn n1c_timeline_export(const N1cRef &ref, uint32_t handle, uint64_t *outToken);
IOReturn n1c_timeline_import(const N1cRef &ref, uint32_t callerUid, bool isAdmin,
                             uint64_t exportToken, uint64_t out[2]);
IOReturn n1c_submit_timeline(const N1cRef &ref, const void *inBuf, uint32_t inBytes,
                             rdna4n_cs_timeline_out *out);
void     n1c_timeline_drain_for_close(const N1cRef &ref);

// MES 12.1 UMQ per-session exclusive BAR2 doorbell page (pageIdx >= 1) selectors (ABI 2.0).
IOReturn n1c_umq_create(const N1cRef &ref, const rdna4n_umq_create_in *in,
                        rdna4n_umq_create_out *out);
IOReturn n1c_umq_destroy(const N1cRef &ref, uint32_t queueId);
IOReturn n1c_umq_snapshot(uint32_t startIndex, RDNA4UmqSnapshot *out);

// ---- Exclusive VRAM pool & SDMA0 helpers (used by VCN, vramstat, bartest) --
bool     n1c_vram_alloc_excl(BringupContext &ctx, uint64_t bytes, uint64_t align, VRAMAllocation *out);
bool     n1c_vram_alloc_at_excl(BringupContext &ctx, uint64_t mcAddr, uint64_t bytes, VRAMAllocation *out);
void     n1c_vram_free_excl(BringupContext &ctx, const VRAMAllocation &a);
void     n1c_vram_free_bytes_excl(BringupContext &ctx, uint64_t *visFree, uint64_t *hiFree);
void     n1c_sdma_lock();
void     n1c_sdma_unlock();
IOReturn n1c_sdma_copy_locked(BringupContext &ctx, uint64_t srcMc, uint64_t dstMc,
                              uint32_t bytes, uint64_t timeoutUs);
IOReturn n1c_sdma_copy_batch_locked(BringupContext &ctx, const SDMALinearCopyOp *ops,
                                    uint32_t count, uint64_t timeoutUs);
IOReturn n1c_sdma_copy_tiled_locked(BringupContext &ctx, const SDMATiledSubWindowOp &op,
                                    uint64_t timeoutUs);

// ---- Diagnostic verbs (G1/G2/G4/G5 + app selector stats) -------------------
IOReturn n1c_g1_verb(uint32_t action, uint64_t arg, BringupContext &ctx, uint64_t *o);
// Pages: 0 reset counters, 1 ring progress, 2 jobs dropped by resets, and from
// kResetImpactSlotPage on the same per session slot.
constexpr uint64_t kResetImpactSlotPage = 0x100ull;
IOReturn n1c_g2_stat(uint64_t page, uint64_t *o);
IOReturn n1c_app_verb(uint64_t arg, uint64_t *o);
IOReturn n1c_app_deny_verb(uint64_t arg, uint64_t *o);
void     n1c_note_app_sel_alias(uint32_t rawSel);
void     n1c_app_sel_stats(bool reset, uint64_t *outExtra, uint32_t outCount);

// ---- IRQ wakeup, EOP notification & UTCL2 single-VMID fault quarantine -----
bool     n1c_irq_wait_enabled(const BringupContext *ctx);
uint64_t n1c_irq_epoch();
void     n1c_irq_notify();
void     n1c_irq_relax(bool irqOn, uint64_t elapsedNs, uint64_t remainingNs, uint64_t epoch);
void     n1c_handle_utcl2_fault(const IHEntry &entry);
uint32_t n1c_reclaim_quarantined_vmids();

// ---- Per-session GPU time accounting & compute telemetry -------------------
void     n1c_note_session_submit(uint32_t slot, uint32_t sessId, uint64_t nowNs);
void     n1c_credit_session_gpu_time(uint32_t slot, uint32_t sessId, uint64_t deltaNs);
void     n1c_compute_telemetry_counts(uint64_t *kcqSubmits, uint64_t *gfxSubmits,
                                      uint64_t *kcqEmitted, uint64_t *kcqRetired);
void     n1c_compute_telemetry_detail(uint64_t *kcqWaits, uint64_t *kcqTimeouts,
                                      uint64_t *kcqRecoveries, uint64_t *kcqRecoveryFails,
                                      uint64_t *gfxEmitted, uint64_t *gfxRetired);

// ---- S3 / Runtime-PM lifecycle hooks (called by garnet_s3_lifecycle.cpp) ---
// waitWhileBusy lets queued jobs finish as long as the rings make progress. Runtime power
// management passes false: a busy GPU is not idle. The two-argument form passes true.
IOReturn n1c_pm_begin_suspend(BringupContext &ctx, uint32_t drainTimeoutMs, bool waitWhileBusy);
using N1cPmWakeFn = IOReturn (*)(void *ctx);
void     n1c_pm_set_runtime_wake(N1cPmWakeFn fn, void *ctx);
void     n1c_pm_activity_snapshot(const BringupContext *ctx, uint32_t *computeBusy, uint32_t *vcnBusy, uint32_t *otherBusy);
uint32_t n1c_live_user_bar0_mmap_count();
IOReturn n1c_pm_begin_suspend(BringupContext &ctx, uint32_t drainTimeoutMs);
IOReturn n1c_pm_force_suspend(BringupContext &ctx, uint32_t drainTimeoutMs);
void     n1c_release_lost_queues(BringupContext &ctx);
void     n1c_complete_lost_work();
void     n1c_pm_abort_suspend(BringupContext &ctx);
void     n1c_pm_finish_suspend();
void     n1c_pm_resume_open();
void     n1c_pm_quarantine();
void     n1c_poison_all_sessions();
IOReturn n1c_s3_evict_vram(BringupContext &ctx, uint64_t *outBytes, uint32_t *outChunks,
                           bool pageTablesOnly = false);
IOReturn n1c_s3_restore_vram(BringupContext &ctx, uint64_t *outBytes);
void     n1c_s3_discard_evicted();
IOReturn n1c_s3_restore_contexts(BringupContext &ctx);
IOReturn n1c_s3_verify_kgq_after_umq();

} // namespace amdgpu
