// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Behavioral ASan+UBSan regression suite covering:
//   1. Per-session 4 KiB read-only WB seqno page isolation & BAR2 mmap refusal
//   2. 64-bit monotonic timeline syncobj slab, bounded-DAG GPU wait vs per-session
//      software dependency queue (HoL-DoS isolation), Mach notification coalescing,
//      and concurrent clientClose() waiter drain safety
//   3. Dynamic VRAM pressure watermarks with hysteresis across 8/12/16/32 GB SKUs

#include "GarnetNativeABI.h"
#include "amd/cp_pm4_gfx12.h"
#include "amd/garnet_boot_default_pure.h"
#include "amd/garnet_submit_pure.h"
#include "amd/garnet_vcn_queue_pure.h"
#include "amd/mes_umq.hpp"
#include "amd/session_seqno_page_pure.h"
#include "amd/sq_trap_pure.h"
#include "amd/timeline_syncobj.hpp"
#include "amd/vram_pressure_pure.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace amdgpu;
using namespace amdgpu::timeline;
using namespace amdgpu::mes_umq;

int gDalShimLockCount = 0;
int gDalShimLockAllocFail = 0;
extern "C" void dalshim_sleep(unsigned ms) { (void)ms; }

namespace amdgpu {
void rdna4_logf(const char *, ...) {}

static uint64_t gFakeSysmemBus = 0x300000000ull;

kern_return_t sysmem_alloc(SysMem &out, size_t size, size_t align) {
    (void)align;
    void *p = std::calloc(1, size);
    if (!p) return kIOReturnNoMemory;
    out.cpu = p;
    out.bus = gFakeSysmemBus;
    out.size = size;
    gFakeSysmemBus += (size + 0xFFFull) & ~0xFFFull;
    return kIOReturnSuccess;
}

void sysmem_free(SysMem &m) {
    if (m.cpu) {
        std::free(m.cpu);
        m.cpu = nullptr;
    }
    m.bus = 0;
    m.size = 0;
}

kern_return_t gmc_bind_existing(DeviceContext &dev, GMCContext &gmc, uint64_t busAddr,
                                size_t size, uint64_t *outGpuVa) {
    (void)dev;
    if (gmc.inited && gmc.gart_size != 0ull) {
        const uint64_t off = gmc.gart_bump_offset;
        const uint64_t aligned = (size + kAMDGPUGPUPageSize - 1ull) & ~(kAMDGPUGPUPageSize - 1ull);
        if (off + aligned > gmc.gart_size) return kIOReturnNoSpace;
        gmc.gart_bump_offset += aligned;
        if (outGpuVa) *outGpuVa = gmc.gart_start + off;
        return kIOReturnSuccess;
    }
    if (outGpuVa) *outGpuVa = busAddr;
    return kIOReturnSuccess;
}

kern_return_t gmc_hdp_flush(const DeviceContext &) { return kIOReturnSuccess; }

kern_return_t mes_add_hw_queue(const DeviceContext &, MESContext &, const MESAddQueueInput &, bool) {
    return kIOReturnUnsupported;
}

kern_return_t mes_submit_pkt(const DeviceContext &, MESContext &, MESPipe,
                             const uint32_t *, uint32_t, uint64_t, bool, bool, const MesStuckQueue *) {
    return kIOReturnUnsupported;
}

static UserHqdState gMappedHqd {};
UserHqdState mes_mapped_gfx_hqd(const DeviceContext &) { return gMappedHqd; }
kern_return_t mes_reset_user_hqd(const DeviceContext &, uint32_t, uint32_t) { return kIOReturnUnsupported; }

kern_return_t mes_remove_hw_queue_flags(const DeviceContext &, MESContext &,
                                        uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, bool, bool) {
    return kIOReturnUnsupported;
}
} // namespace amdgpu

static int gChecks = 0;
static int gFailures = 0;

static void check(bool cond, const char *desc) {
    ++gChecks;
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", desc);
        ++gFailures;
    }
}

// ---- 1. RO WB Seqno Page Isolation & Explicit BAR2 Doorbell Refusal --------
static void test_ro_seqno_page_and_bar2_refusal() {
    static_assert(RDNA4N_ABI_VERSION == 2u, "ABI version must be 2");
    static_assert(sizeof(rdna4n_info) == 224u, "rdna4n_info must be 224 bytes");
    static_assert(sizeof(rdna4n_session_seqno_page) == 4096u, "seqno page must be 4096 bytes");
    static_assert((RDNA4N_CAP_SEQNO_RO_PAGE | RDNA4N_CAP_TIMELINE_SYNCOBJ |
                   RDNA4N_CAP_IOSURF_MULTI_CONS | RDNA4N_CAP_VRAM_PRESSURE) == (0xFu << 17),
                  "new ABI 2.0 capability bits occupy bits 17..20");

    // Memory map handle routing must explicitly refuse BAR2 doorbell space and any reserved 0x8xxxxxxx handle.
    check(garnet_mem_map_classify(RDNA4N_MEM_SEQNO_RO_PAGE, RDNA4N_MAX_BOS) == GARNET_MEM_ACTION_MAP_SEQNO,
          "RDNA4N_MEM_SEQNO_RO_PAGE routes to MAP_SEQNO");
    check(garnet_mem_map_classify(RDNA4N_MEM_TIMELINE_RO_PAGE, RDNA4N_MAX_BOS) == GARNET_MEM_ACTION_MAP_TIMELINE_RO,
          "RDNA4N_MEM_TIMELINE_RO_PAGE (0x80000004) routes to MAP_TIMELINE_RO");
    check(garnet_mem_map_classify(RDNA4N_MEM_BAR2_DOORBELL_DENY, RDNA4N_MAX_BOS) == GARNET_MEM_ACTION_REFUSE_BAR2,
          "RDNA4N_MEM_BAR2_DOORBELL_DENY explicitly routes to REFUSE_BAR2");
    check(garnet_mem_map_classify(0x80000000u, RDNA4N_MAX_BOS) == GARNET_MEM_ACTION_REFUSE_BAR2 &&
          garnet_mem_map_classify(0x80000005u, RDNA4N_MAX_BOS) == GARNET_MEM_ACTION_REFUSE_BAR2 &&
          garnet_mem_map_classify(0x8FFFFFFFu, RDNA4N_MAX_BOS) == GARNET_MEM_ACTION_REFUSE_BAR2,
          "all 0x8xxxxxxx handles other than SEQNO/UMQ/TIMELINE_RO fail closed as REFUSE_BAR2");
    check(garnet_mem_map_classify(1u, RDNA4N_MAX_BOS) == GARNET_MEM_ACTION_MAP_BO &&
          garnet_mem_map_classify(RDNA4N_MAX_BOS - 1u, RDNA4N_MAX_BOS) == GARNET_MEM_ACTION_MAP_BO,
          "valid BO handles route to MAP_BO");
    check(garnet_mem_map_classify(0u, RDNA4N_MAX_BOS) == GARNET_MEM_ACTION_BAD_ARG &&
          garnet_mem_map_classify(RDNA4N_MAX_BOS, RDNA4N_MAX_BOS) == GARNET_MEM_ACTION_BAD_ARG,
          "zero and out-of-range handles route to BAD_ARG");

    // Mapping options always force kIOMapReadOnly and strip caller cache mode overrides.
    constexpr uint32_t kRoBit = 0x00000001u;
    constexpr uint32_t kCacheMask = 0x00000700u;
    check(garnet_seqno_page_map_options(0x00000500u, kRoBit, kCacheMask) == kRoBit,
          "seqno page map options force read-only and strip cache bits");

    // Two isolated per-session 4 KiB pages: session A must never see session B's higher traffic or SDMA slots.
    rdna4n_session_seqno_page pageA{};
    rdna4n_session_seqno_page pageB{};
    garnet_seqno_page_init(&pageA, 11u);
    garnet_seqno_page_init(&pageB, 22u);
    check(pageA.magic == RDNA4N_SEQNO_PAGE_MAGIC && pageA.version == RDNA4N_SEQNO_PAGE_VERSION &&
          pageA.session_id == 11u, "session A page initialized cleanly");

    GarnetSessionSeqnoSnapshot snapA{};
    snapA.session_id = 11u;
    snapA.global_gfx_retired = 500ull;
    snapA.session_gfx_emitted = 120ull; // Session A only emitted up to 120; must clamp to 120!
    snapA.global_compute_retired = 40ull;
    snapA.session_compute_emitted = 80ull; // Still in-flight -> retired stays 40
    snapA.global_sdma_retired = 900ull;
    snapA.session_sdma_emitted = 30ull;
    snapA.global_vcn_retired = 7ull;
    snapA.session_vcn_emitted = 7ull;
    snapA.owned_sdma_slot_mask = (1u << 0); // Owns only slot 0
    snapA.sdma_slot_rptr[0] = 0x400ull;
    snapA.sdma_slot_fence[0] = 30ull;
    snapA.sdma_slot_rptr[1] = 0x9999ull; // Foreign slot 1 data must be scrubbed!
    snapA.sdma_slot_fence[1] = 888ull;
    snapA.now_ns = 123456789ull;
    garnet_seqno_page_publish(&pageA, &snapA);

    check(pageA.gfx_retired == 120ull && pageA.gfx_emitted == 120ull,
          "session A GFX retired clamped to its own emitted watermark");
    check(pageA.compute_retired == 40ull && pageA.compute_emitted == 80ull,
          "session A Compute retired reflects real in-flight progress");
    check(pageA.sdma_retired == 30ull && pageA.vcn_retired == 7ull,
          "session A SDMA/VCN retired clamped cleanly");
    check(pageA.sdma_slot_rptr[0] == 0x400ull && pageA.sdma_slot_fence[0] == 30ull &&
          pageA.sdma_slot_rptr[1] == 0ull && pageA.sdma_slot_fence[1] == 0ull,
          "session A sees only owned SDMA slot 0 and zeroed foreign slots");
    check(pageA.update_epoch == 1ull && pageA.last_irq_ns == 123456789ull,
          "session A epoch and timestamp updated");

    // Cross-session mismatch publish is ignored (cannot overwrite pageB with snapA).
    garnet_seqno_page_publish(&pageB, &snapA);
    check(pageB.update_epoch == 0ull && pageB.gfx_retired == 0ull,
          "mismatched session_id snapshot refused without mutating target page");

    // Shadow state is published strictly on opted-in WS pages and never regresses to older gen.
    check((pageA.flags & RDNA4N_SEQNO_PAGE_F_SHADOW_STATE) == 0u && pageA.shadow_state == 0ull,
          "non-WS seqno page keeps shadow_state isolated at zero");
    GarnetSessionSeqnoSnapshot snapWs{};
    snapWs.session_id = 22u;
    snapWs.publish_shadow_state = true;
    snapWs.shadow_state = garnet_seqno_page_pack_shadow_state(5ull, 3u);
    garnet_seqno_page_publish(&pageB, &snapWs);
    check((pageB.flags & RDNA4N_SEQNO_PAGE_F_SHADOW_STATE) != 0u &&
          (pageB.shadow_state >> 16) == 5ull && (pageB.shadow_state & 0xFFFFu) == 3u,
          "WS seqno page publishes packed shadow generation and active count");
    garnet_seqno_page_publish_shadow_state(&pageB, garnet_seqno_page_pack_shadow_state(4ull, 0u));
    check((pageB.shadow_state >> 16) == 5ull && (pageB.shadow_state & 0xFFFFu) == 3u,
          "stale lower-generation shadow_state cannot overwrite newer WS snapshot");
    garnet_seqno_page_publish_shadow_state(&pageB, garnet_seqno_page_pack_shadow_state(6ull, 0u));
    check((pageB.shadow_state >> 16) == 6ull && (pageB.shadow_state & 0xFFFFu) == 0u,
          "higher-generation shadow_state advances monotonically");
}

// ---- 2. Timeline Syncobj, HoL-DoS SW Queue, Mach Coalescing & Drain --------
struct DispatchedJob {
    uint64_t session_token;
    uint32_t ctx_id;
    uint32_t num_ibs;
    uint32_t num_gpu_waits;
    uint32_t num_gpu_sigs;
    GpuTimelineOp waits[RDNA4N_TIMELINE_MAX_DEPS];
    GpuTimelineOp sigs[RDNA4N_TIMELINE_MAX_DEPS];
};

struct MachDelivery {
    uint64_t portKey;
    kern_return_t status;
    uint64_t value;
    uint32_t handleOrObjId;
};

struct TimelineTestHarness {
    static constexpr uint32_t kNbioSeg2Base = 0x100u;
    static constexpr uint32_t kHdpInvReg =
        kNbioSeg2Base + NBIORegs::BIF_BX_PF0_HDP_MEM_COHERENCY_INVALIDATE_ONLY_CNTL;

    std::vector<uint32_t> regs;
    DeviceContext dev{};
    GMCContext gmc{};
    TimelineSyncobjManager mgr{};
    uint64_t fakeNowNs{ 1000000000ull };
    uint64_t nextSeq{ 1ull };
    std::mutex mu;
    std::vector<DispatchedJob> jobs;
    std::vector<MachDelivery> deliveries;
    std::atomic<uint32_t> releasedRefs{ 0u };
    bool autoCompleteGpuSignals{ false };

    // Optional concurrency barrier for testing drainSession() while a Mach delivery is in-flight.
    std::atomic<bool> blockOnNextDeliver{ false };
    std::atomic<bool> enteredDeliver{ false };
    std::atomic<bool> allowDeliverExit{ false };

    // Optional concurrency barrier for testing concurrent submitTimeline() while dispatchFn_ is in-flight.
    std::atomic<bool> blockOnNextDispatch{ false };
    std::atomic<bool> enteredDispatch{ false };
    std::atomic<bool> allowDispatchExit{ false };
    std::atomic<kern_return_t> blockedDispatchResult{ kIOReturnSuccess };

    void setup() {
        regs.assign(0x2000u, 0xDEADBEEFu);
        dev.rmmio = regs.data();
        dev.rmmioSize = regs.size() * sizeof(uint32_t);
        dev.ip.setBase(IPBlock::NBIO, 2, kNbioSeg2Base);
        gmc.inited = true;
        gmc.gart_start = 0x10000000ull;
        gmc.gart_size = 64u * kAMDGPUGPUPageSize;
        gmc.gart_bump_offset = 4u * kAMDGPUGPUPageSize;
        check(mgr.init(dev, gmc, &TimelineTestHarness::dispatchCb, this) == kIOReturnSuccess,
              "TimelineSyncobjManager init succeeds");
        mgr.setClockHook([](void *ctx) -> uint64_t {
            return static_cast<TimelineTestHarness *>(ctx)->fakeNowNs;
        }, this);
        mgr.setAsyncHooks(&TimelineTestHarness::deliverCb, &TimelineTestHarness::releaseCb, this);
    }

    void teardown() {
        mgr.shutdown(dev, gmc);
    }

    static kern_return_t dispatchCb(void *ctx, const TimelineHardwareSubmit &job, uint64_t *outSeqno) {
        auto *h = static_cast<TimelineTestHarness *>(ctx);
        const bool wasBlocked = h->blockOnNextDispatch.exchange(false, std::memory_order_acq_rel);
        if (wasBlocked) {
            h->enteredDispatch.store(true, std::memory_order_release);
            while (!h->allowDispatchExit.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            const kern_return_t forcedRc = h->blockedDispatchResult.load(std::memory_order_acquire);
            if (forcedRc != kIOReturnSuccess) {
                return forcedRc;
            }
        }
        DispatchedJob rec{};
        rec.session_token = job.session_token;
        rec.ctx_id = job.ctx_id;
        rec.num_ibs = job.num_ibs;
        rec.num_gpu_waits = job.num_gpu_waits;
        rec.num_gpu_sigs = job.num_gpu_sigs;
        for (uint32_t i = 0u; i < job.num_gpu_waits; ++i) rec.waits[i] = job.gpu_waits[i];
        for (uint32_t i = 0u; i < job.num_gpu_sigs; ++i) rec.sigs[i] = job.gpu_signals[i];
        uint64_t seq = 0ull;
        {
            std::lock_guard<std::mutex> lk(h->mu);
            seq = h->nextSeq++;
            h->jobs.push_back(rec);
        }
        if (job.num_ibs > 0u && job.ibs[0].ip_type == RDNA4N_HW_IP_COMPUTE) {
            seq |= RDNA4N_SEQ_RING_COMPUTE;
        }
        if (outSeqno) *outSeqno = seq;
        return kIOReturnSuccess;
    }

    static void deliverCb(void *ctx, const uint64_t asyncRef[8], kern_return_t status,
                          uint64_t val, uint32_t handleOrObjId) {
        auto *h = static_cast<TimelineTestHarness *>(ctx);
        if (h->blockOnNextDeliver.exchange(false, std::memory_order_acq_rel)) {
            h->enteredDeliver.store(true, std::memory_order_release);
            while (!h->allowDeliverExit.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
        }
        {
            std::lock_guard<std::mutex> lk(h->mu);
            h->deliveries.push_back(MachDelivery{ asyncRef[0], status, val, handleOrObjId });
        }
    }

    static void releaseCb(void *ctx, const uint64_t asyncRef[8]) {
        (void)asyncRef;
        auto *h = static_cast<TimelineTestHarness *>(ctx);
        h->releasedRefs.fetch_add(1u, std::memory_order_acq_rel);
    }

    std::vector<uint8_t> buildSubmitPayload(uint32_t ctxId,
                                            const std::vector<rdna4n_timeline_dep> &waits,
                                            const std::vector<rdna4n_timeline_dep> &sigs,
                                            uint32_t numIbs = 1u,
                                            uint32_t ipType = RDNA4N_HW_IP_GFX) {
        rdna4n_cs_timeline_in hdr{};
        hdr.abi = RDNA4N_ABI_VERSION;
        hdr.ctx_id = ctxId;
        hdr.num_ibs = numIbs;
        hdr.num_waits = static_cast<uint32_t>(waits.size());
        hdr.num_signals = static_cast<uint32_t>(sigs.size());
        const size_t total = sizeof(hdr) +
                             (waits.size() + sigs.size()) * sizeof(rdna4n_timeline_dep) +
                             numIbs * sizeof(rdna4n_cs_ib);
        std::vector<uint8_t> buf(total, 0u);
        std::memcpy(buf.data(), &hdr, sizeof(hdr));
        size_t off = sizeof(hdr);
        for (const auto &w : waits) {
            std::memcpy(buf.data() + off, &w, sizeof(w));
            off += sizeof(w);
        }
        for (const auto &s : sigs) {
            std::memcpy(buf.data() + off, &s, sizeof(s));
            off += sizeof(s);
        }
        for (uint32_t i = 0u; i < numIbs; ++i) {
            rdna4n_cs_ib ib{};
            ib.va_start = 0x10000000ull + i * 0x1000ull;
            ib.ib_bytes = 64u;
            ib.ip_type = ipType;
            std::memcpy(buf.data() + off, &ib, sizeof(ib));
            off += sizeof(ib);
        }
        return buf;
    }
};

static void test_timeline_monotonic_export_hol_dos_and_pm4() {
    // Verify PM4 64-bit WAIT_REG_MEM64 (opcode 0x93) and RELEASE_MEM builders directly.
    uint32_t waitPkt[GARNET_PM4_WAIT_REG_MEM64_DW]{};
    check(kP3_WAIT_REG_MEM64 == 0x93u &&
          garnet_pm4_wait_reg_mem64(waitPkt, 0x123456789ABCDEF0ull, 0x0000000200000042ull) == GARNET_PM4_WAIT_REG_MEM64_DW &&
          waitPkt[0] == ((3u << 30) | (7u << 16) | (0x93u << 8)) &&
          waitPkt[1] == (5u | (1u << 4)) &&
          waitPkt[2] == 0x9ABCDEF0u && waitPkt[3] == 0x12345678u &&
          waitPkt[4] == 0x00000042u && waitPkt[5] == 0x00000002u &&
          waitPkt[6] == 0xFFFFFFFFu && waitPkt[7] == 0xFFFFFFFFu && waitPkt[8] == 0x0000000Au,
          "PM4 WAIT_REG_MEM64 (0x93) encodes 64-bit GEQ memory poll accurately");

    uint32_t relPkt[GARNET_PM4_RELEASE_MEM64_DW]{};
    const uint32_t expectDw1 = 0x14u | (5u << 8) | (1u << 21) | (1u << 22) | (3u << 25);
    check(garnet_pm4_release_mem64(relPkt, 0x123456789ABCDEF0ull, 0x0000000300000099ull, true) == GARNET_PM4_RELEASE_MEM64_DW &&
          relPkt[0] == ((3u << 30) | (6u << 16) | (0x49u << 8)) &&
          relPkt[1] == expectDw1 &&
          relPkt[3] == 0x9ABCDEF0u && relPkt[4] == 0x12345678u &&
          relPkt[5] == 0x00000099u && relPkt[6] == 0x00000003u,
          "PM4 RELEASE_MEM encodes 64-bit EOP WB write + GL2_WB + interrupt accurately");

    uint32_t acqComp[GARNET_PM4_ACQUIRE_SYNC_COMPUTE_DW]{};
    uint32_t acqGfx[GARNET_PM4_ACQUIRE_SYNC_GFX_DW]{};
    check(garnet_pm4_acquire_mem_sync(acqComp, GARNET_PM4_ACQUIRE_SYNC_COMPUTE_DW, true) == GARNET_PM4_ACQUIRE_SYNC_COMPUTE_DW &&
          acqComp[0] == 0xC0065800u && acqComp[3] == 0x000000FFu &&
          acqComp[7] == GARNET_PM4_GFX12_GCR_CNTL && acqComp[7] == 0x0001C181u &&
          (acqComp[7] & ((1u << 9) | (1u << 5) | (1u << 4))) == 0u &&
          garnet_pm4_acquire_mem_sync(acqGfx, GARNET_PM4_ACQUIRE_SYNC_GFX_DW, false) == GARNET_PM4_ACQUIRE_SYNC_GFX_DW &&
          acqGfx[0] == 0xC0065800u && acqGfx[3] == 0x00FFFFFFu && acqGfx[7] == 0x0001C181u &&
          acqGfx[8] == 0xC0004200u && acqGfx[9] == 0u,
          "PM4 ACQUIRE_MEM encodes GFX12-clean GCR_CNTL 0x0001C181 (no GL1/GLM bits) on MEC and appends PFP_SYNC_ME on KGQ");

    uint32_t csFlush[GARNET_PM4_CS_PARTIAL_FLUSH_DW]{};
    check(garnet_pm4_cs_partial_flush(nullptr) == 0u &&
          garnet_pm4_cs_partial_flush(csFlush) == GARNET_PM4_CS_PARTIAL_FLUSH_DW &&
          csFlush[0] == 0xC0004600u && csFlush[1] == 0x00000407u,
          "PM4 EVENT_WRITE(CS_PARTIAL_FLUSH) encodes {0xC0004600, 0x00000407}");

    check(garnet_kcq_can_use_onchip_pipe_sync(10ull, 9ull, 42u, 42u, 3u, 3u, 0u, 0u) &&
          !garnet_kcq_can_use_onchip_pipe_sync(9ull, 9ull, 42u, 42u, 3u, 3u, 0u, 0u) &&
          !garnet_kcq_can_use_onchip_pipe_sync(10ull, 9ull, 42u, 42u, 3u, 3u, 1u, 0u) &&
          !garnet_kcq_can_use_onchip_pipe_sync(10ull, 9ull, 42u, 42u, 3u, 3u, 0u, 1u) &&
          !garnet_kcq_can_use_onchip_pipe_sync(10ull, 9ull, 0u, 0u, 3u, 3u, 0u, 0u) &&
          !garnet_kcq_can_use_onchip_pipe_sync(10ull, 9ull, 42u, 42u, 0u, 0u, 0u, 0u) &&
          !garnet_kcq_can_use_onchip_pipe_sync(10ull, 9ull, 42u, 43u, 3u, 3u, 0u, 0u) &&
          !garnet_kcq_can_use_onchip_pipe_sync(10ull, 9ull, 42u, 42u, 3u, 4u, 0u, 0u),
          "KCQ on-chip CS_PARTIAL_FLUSH allowed ONLY for consecutive same-session same-VMID nWaits==0 prevNSigs==0 submits");

    uint32_t pipeSync[GARNET_PM4_WAIT_REG_MEM64_DW]{};
    check(garnet_kcq_emit_pipeline_sync(pipeSync, GARNET_PM4_WAIT_REG_MEM64_DW, 0x00001234567890C8ull,
                                        9ull, 9ull, 42u, 42u, 3u, 3u, 0u, 0u) == 0u &&
          garnet_kcq_emit_pipeline_sync(pipeSync, GARNET_PM4_CS_PARTIAL_FLUSH_DW, 0x00001234567890C8ull,
                                        10ull, 9ull, 42u, 42u, 3u, 3u, 0u, 0u) == GARNET_PM4_CS_PARTIAL_FLUSH_DW &&
          pipeSync[0] == 0xC0004600u && pipeSync[1] == 0x00000407u &&
          garnet_kcq_emit_pipeline_sync(pipeSync, GARNET_PM4_WAIT_REG_MEM64_DW - 1u, 0x00001234567890C8ull,
                                        10ull, 9ull, 42u, 43u, 3u, 3u, 0u, 0u) == 0u &&
          garnet_kcq_emit_pipeline_sync(pipeSync, GARNET_PM4_WAIT_REG_MEM64_DW, 0x00001234567890C8ull,
                                        10ull, 9ull, 42u, 42u, 3u, 3u, 0u, 1u) == GARNET_PM4_WAIT_REG_MEM64_DW &&
          pipeSync[0] == ((3u << 30) | (7u << 16) | (0x93u << 8)) &&
          pipeSync[1] == ((1u << 4) | 5u) &&
          pipeSync[2] == 0x567890C8u && pipeSync[3] == 0x00001234u &&
          pipeSync[4] == 10u && pipeSync[5] == 0u,
          "KCQ pipeline sync emits on-chip CS_PARTIAL_FLUSH for pipelined bursts and WAIT_REG_MEM64 on signal/session/VMID boundaries");

    uint32_t kgqPipe[GARNET_PM4_WAIT_REG_MEM64_DW]{};
    check(garnet_kgq_emit_pipeline_sync(kgqPipe, GARNET_PM4_WAIT_REG_MEM64_DW, 0x00001234567890C8ull,
                                        9ull, 9ull) == 0u &&
          garnet_kgq_emit_pipeline_sync(kgqPipe, GARNET_PM4_WAIT_REG_MEM64_DW - 1u, 0x00001234567890C8ull,
                                        10ull, 9ull) == 0u &&
          garnet_kgq_emit_pipeline_sync(kgqPipe, GARNET_PM4_WAIT_REG_MEM64_DW, 0x00001234567890C8ull,
                                        10ull, 9ull) == GARNET_PM4_WAIT_REG_MEM64_DW &&
          kgqPipe[0] == ((3u << 30) | (7u << 16) | (0x93u << 8)) &&
          kgqPipe[2] == 0x567890C8u && kgqPipe[3] == 0x00001234u &&
          kgqPipe[4] == 10u && kgqPipe[5] == 0u,
          "KGQ pipeline sync skips WAIT_REG_MEM64 when idle and emits 9-DW WAIT_REG_MEM64 when prevEmitted > retired");

    uint32_t kernIdle[GARNET_KGQ_KERNEL_SUBMIT_MAX_DW]{};
    uint32_t kernBusy[GARNET_KGQ_KERNEL_SUBMIT_MAX_DW]{};
    const uint32_t nIdle = garnet_kgq_build_kernel_submit(
        kernIdle, GARNET_KGQ_KERNEL_SUBMIT_MAX_DW,
        0x0000000100020000ull, 64u, 3u, 0x00001234567890C8ull, 9ull, 9ull, 10ull);
    const uint32_t nBusy = garnet_kgq_build_kernel_submit(
        kernBusy, GARNET_KGQ_KERNEL_SUBMIT_MAX_DW,
        0x0000000100020000ull, 64u, 3u, 0x00001234567890C8ull, 10ull, 9ull, 11ull);
    check(nIdle == 25u &&
          kernIdle[0] == ((3u << 30) | (1u << 16) | (0x28u << 8)) &&
          kernIdle[3] == 0xC0065800u && kernIdle[10] == GARNET_PM4_GFX12_GCR_CNTL &&
          kernIdle[11] == 0xC0004200u &&
          kernIdle[13] == ((3u << 30) | (2u << 16) | (0x3Fu << 8)) &&
          kernIdle[16] == ((64u >> 2) | (3u << 24)) &&
          kernIdle[17] == ((3u << 30) | (6u << 16) | (0x49u << 8)) &&
          nBusy == 34u &&
          kernBusy[3] == ((3u << 30) | (7u << 16) | (0x93u << 8)) &&
          kernBusy[7] == 10u &&
          kernBusy[12] == 0xC0065800u && kernBusy[19] == GARNET_PM4_GFX12_GCR_CNTL &&
          kernBusy[22] == ((3u << 30) | (2u << 16) | (0x3Fu << 8)) &&
          kernBusy[26] == ((3u << 30) | (6u << 16) | (0x49u << 8)) &&
          garnet_kgq_build_kernel_submit(kernBusy, 33u, 0x0000000100020000ull, 64u, 3u,
                                         0x00001234567890C8ull, 10ull, 9ull, 11ull) == 0u &&
          garnet_kgq_build_kernel_submit(kernBusy, 34u, 0x0000000100020000ull, 64u, 0u,
                                         0x00001234567890C8ull, 10ull, 9ull, 11ull) == 0u,
          "KGQ kernel submit emits ACQUIRE_MEM+PFP_SYNC_ME (25 DW idle, 34 DW with WAIT_REG_MEM64 when busy) and rejects short buffers/VMID 0");

    // Verify lock-free host-CPU HDP 7.0 invalidation deduplication tracker.
    {
        rdna4native::s1c::HdpInvTracker trk{};
        check(!trk.needs_invalidate(rdna4native::s1c::kHdpRingGfx, 0ull) &&
              !trk.needs_invalidate(rdna4native::s1c::kHdpRingCount, 5ull) &&
              !trk.needs_invalidate_any(0ull, 0ull, 0ull, 0ull),
              "HdpInvTracker ignores zero retired seqnos and out-of-range ring indices");
        check(trk.needs_invalidate(rdna4native::s1c::kHdpRingKcq, 7ull) &&
              trk.needs_invalidate_any(0ull, 7ull, 0ull, 0ull),
              "HdpInvTracker requests invalidation for newly retired KCQ seqno");
        trk.mark_invalidated(rdna4native::s1c::kHdpRingKcq, 7ull);
        check(!trk.needs_invalidate(rdna4native::s1c::kHdpRingKcq, 7ull) &&
              !trk.needs_invalidate(rdna4native::s1c::kHdpRingKcq, 5ull) &&
              trk.needs_invalidate(rdna4native::s1c::kHdpRingKcq, 8ull),
              "HdpInvTracker deduplicates covered seqnos and triggers again on newer completions");
        trk.mark_invalidated_all(3ull, 9ull, 4ull, 2ull);
        check(!trk.needs_invalidate_any(3ull, 9ull, 4ull, 2ull) &&
              trk.needs_invalidate_any(3ull, 9ull, 5ull, 2ull),
              "HdpInvTracker batch mark covers all four rings atomically");
        trk.reset();
        check(trk.needs_invalidate(rdna4native::s1c::kHdpRingGfx, 1ull),
              "HdpInvTracker reset clears all watermarks");
    }

    TimelineTestHarness h;
    h.setup();

    constexpr uint64_t kSessA = 0x1001ull;
    constexpr uint64_t kSessB = 0x2002ull;
    constexpr uint64_t kSessForeign = 0x3003ull;

    // 1. Create timeline + monotonicity + HW WB visibility (first created object occupies WB slot 0).
    rdna4n_timeline_create_in cin{};
    cin.initial_value = 10ull;
    rdna4n_timeline_create_out coutA{};
    check(h.mgr.create(kSessA, 501u, cin, &coutA) == kIOReturnSuccess &&
          coutA.handle == 1u && coutA.value == 10ull,
          "session A creates timeline with initial value 10");

    uint64_t curVal = 0ull, curFlags = 0ull;
    h.regs[TimelineTestHarness::kHdpInvReg] = 0xDEADBEEFu;
    check(h.mgr.query(kSessA, coutA.handle, &curVal, &curFlags) == kIOReturnSuccess &&
          curVal == 10ull && curFlags == 0ull &&
          h.regs[TimelineTestHarness::kHdpInvReg] == 0xDEADBEEFu,
          "unchanged query returns initial value 10 without spurious HDP MMIO");

    // Monotonicity: regression refused; equal value is idempotent; higher value advances.
    uint64_t newVal = 0ull;
    check(h.mgr.signalCpu(kSessA, coutA.handle, 9ull, &newVal) == kIOReturnBadArgument,
          "CPU signal regression (9 < 10) refused");
    check(h.mgr.signalCpu(kSessA, coutA.handle, 10ull, &newVal) == kIOReturnSuccess && newVal == 10ull,
          "CPU signal equal value (10 == 10) is idempotent");
    check(h.mgr.signalCpu(kSessA, coutA.handle, 20ull, &newVal) == kIOReturnSuccess && newVal == 20ull,
          "CPU signal advance (20 > 10) succeeds");

    // Simulate GPU WB advancement to 35 on slot 0 -> query observes 35, triggers CPU HDP invalidate once,
    // and rejects subsequent CPU signal <= 35.
    *h.mgr.wbCpuPtrOfSlot(0u) = 35ull;
    h.regs[TimelineTestHarness::kHdpInvReg] = 0xCAFEBABEu;
    check(h.mgr.query(kSessA, coutA.handle, &curVal, &curFlags) == kIOReturnSuccess &&
          curVal == 35ull && h.regs[TimelineTestHarness::kHdpInvReg] == 0u,
          "query synchronizes 64-bit GPU WB slot advancement to 35 and invalidates HDP 0x00FA");
    h.regs[TimelineTestHarness::kHdpInvReg] = 0x12345678u;
    check(h.mgr.query(kSessA, coutA.handle, &curVal, &curFlags) == kIOReturnSuccess &&
          curVal == 35ull && h.regs[TimelineTestHarness::kHdpInvReg] == 0x12345678u,
          "repeated query on already-observed GPU WB value emits zero HDP MMIO");
    check(h.mgr.signalCpu(kSessA, coutA.handle, 30ull, &newVal) == kIOReturnBadArgument,
          "CPU signal below GPU WB value (30 < 35) refused");

    // 2. Export / import authorization: same-UID allowed, foreign non-admin UID refused, admin allowed.
    uint64_t token = 0ull;
    check(h.mgr.exportHandle(kSessA, coutA.handle, &token) == kIOReturnSuccess && token != 0ull,
          "session A exports timeline token");
    uint32_t importedH = 0u;
    uint64_t importedV = 0ull;
    check(h.mgr.importHandle(kSessForeign, 502u, false, token, &importedH, &importedV) == kTlKrNotPermitted,
          "foreign UID non-admin import refused with NotPermitted");
    check(h.mgr.importHandle(kSessB, 501u, false, token ^ 1ull, &importedH, &importedV) == kIOReturnNotFound,
          "forged export token refused with NotFound");
    check(h.mgr.importHandle(kSessB, 501u, false, token, &importedH, &importedV) == kIOReturnSuccess &&
          importedH != 0u && importedV == 35ull,
          "same-UID session B imports timeline and sees value 35");
    constexpr uint64_t kSessWs = 0x8800ull;
    uint32_t wsImportedH = 0u;
    uint64_t wsImportedV = 0ull;
    check(h.mgr.importHandle(kSessWs, 88u, true, token, &wsImportedH, &wsImportedV) == kIOReturnSuccess &&
          wsImportedH != 0u && wsImportedV == 35ull,
          "WindowServer bringup session (uid 88, isWsOrAdmin=true) imports cross-UID producer timeline");

    // 3. HoL-DoS Prevention: Session A submits waiting on unsignaled future CPU value (100).
    //    MUST NOT emit GPU WAIT_REG_MEM64 onto shared ring; MUST defer in SW queue!
    //    Meanwhile Session B submits an independent job -> MUST dispatch immediately to HW!
    rdna4n_timeline_create_out coutSigA{};
    check(h.mgr.create(kSessA, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &coutSigA) == kIOReturnSuccess,
          "session A creates output signal timeline (WB slot 1)");
    auto bufDeferred = h.buildSubmitPayload(
        1u,
        { rdna4n_timeline_dep{ coutA.handle, 0u, 100ull } },
        { rdna4n_timeline_dep{ coutSigA.handle, 0u, 1ull } });
    rdna4n_cs_timeline_out outDef{};
    check(h.mgr.submitTimeline(kSessA, bufDeferred.data(), static_cast<uint32_t>(bufDeferred.size()), &outDef) == kIOReturnSuccess,
          "future-CPU-wait submit accepted into per-session SW dependency queue");
    check((outDef.flags & RDNA4N_CS_TL_OUT_DEFERRED) != 0u &&
          (outDef.flags & RDNA4N_CS_TL_OUT_GPU_WAIT) == 0u &&
          outDef.seqno == 0ull && outDef.deferred_id != 0u,
          "unsignaled future wait is SW-deferred (never emits raw GPU WAIT_REG_MEM)");
    check(h.jobs.empty(), "zero hardware submits emitted while future CPU dependency is unresolved");

    // Session B (e.g., WindowServer) submits concurrently with zero waits -> dispatches immediately!
    auto bufWs = h.buildSubmitPayload(2u, {}, {});
    rdna4n_cs_timeline_out outWs{};
    check(h.mgr.submitTimeline(kSessB, bufWs.data(), static_cast<uint32_t>(bufWs.size()), &outWs) == kIOReturnSuccess,
          "independent session B submit succeeds while session A is deferred");
    check((outWs.flags & RDNA4N_CS_TL_OUT_DEFERRED) == 0u && outWs.seqno == 1ull && h.jobs.size() == 1u,
          "session B dispatches directly to hardware with zero HoL blocking from session A");

    // Signal coutA from CPU to 100 -> onProgress() promotes session A's deferred job to hardware!
    check(h.mgr.signalCpu(kSessA, coutA.handle, 100ull, &newVal) == kIOReturnSuccess && newVal == 100ull,
          "CPU signal reaches 100 and triggers SW queue promotion");
    check(h.jobs.size() == 2u && h.jobs[1].session_token == kSessA &&
          h.jobs[1].num_gpu_waits == 0u && h.jobs[1].num_gpu_sigs == 1u &&
          h.jobs[1].sigs[0].wb_gpu_addr == h.mgr.wbGpuAddrOfSlot(1u) &&
          h.jobs[1].sigs[0].value == 1ull,
          "promoted job dispatches cleanly with GPU RELEASE_MEM signal and 0 redundant GPU waits");

    // 4. Bounded-DAG GPU wait: Session B waits on Session A's ALREADY IN-FLIGHT GPU signal (coutSigA -> 1)!
    uint64_t sigToken = 0ull;
    check(h.mgr.exportHandle(kSessA, coutSigA.handle, &sigToken) == kIOReturnSuccess, "export sig timeline");
    uint32_t bSigH = 0u;
    check(h.mgr.importHandle(kSessB, 501u, false, sigToken, &bSigH, &importedV) == kIOReturnSuccess,
          "session B imports sig timeline");

    rdna4n_timeline_create_out coutChain{};
    check(h.mgr.create(kSessB, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &coutChain) == kIOReturnSuccess,
          "session B creates chain timeline");
    auto bufGpuWait = h.buildSubmitPayload(
        3u,
        { rdna4n_timeline_dep{ bSigH, 0u, 1ull } },
        { rdna4n_timeline_dep{ coutChain.handle, 0u, 1ull } });
    rdna4n_cs_timeline_out outGw{};
    check(h.mgr.submitTimeline(kSessB, bufGpuWait.data(), static_cast<uint32_t>(bufGpuWait.size()), &outGw) == kIOReturnSuccess,
          "in-flight GPU signal consumer submits cleanly");
    check((outGw.flags & RDNA4N_CS_TL_OUT_GPU_WAIT) != 0u &&
          (outGw.flags & RDNA4N_CS_TL_OUT_DEFERRED) == 0u &&
          h.jobs.size() == 3u && h.jobs[2].num_gpu_waits == 1u &&
          h.jobs[2].waits[0].wb_gpu_addr == h.mgr.wbGpuAddrOfSlot(1u) &&
          h.jobs[2].waits[0].value == 1ull,
          "already-submitted GPU signal emits bounded-DAG GPU WAIT_REG_MEM64 directly");

    // The graphics ring drains every earlier graphics submission, so a chain inside it never defers.
    uint32_t prevH = coutChain.handle;
    const auto chainLink = [&](uint32_t ipType, bool &deferred) {
        rdna4n_timeline_create_out nextOut{};
        check(h.mgr.create(kSessB, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &nextOut) == kIOReturnSuccess,
              "create DAG chain link");
        auto buf = h.buildSubmitPayload(
            3u,
            { rdna4n_timeline_dep{ prevH, 0u, 1ull } },
            { rdna4n_timeline_dep{ nextOut.handle, 0u, 1ull } }, 1u, ipType);
        rdna4n_cs_timeline_out out{};
        check(h.mgr.submitTimeline(kSessB, buf.data(), static_cast<uint32_t>(buf.size()), &out) == kIOReturnSuccess,
              "DAG chain submit accepted");
        deferred = (out.flags & RDNA4N_CS_TL_OUT_DEFERRED) != 0u;
        prevH = nextOut.handle;
    };
    bool deferred = false;
    for (uint32_t link = 0u; link < 3u * GARNET_TIMELINE_MAX_GPU_DAG_DEPTH && !deferred; ++link)
        chainLink(RDNA4N_HW_IP_GFX, deferred);
    check(!deferred, "a graphics-only chain keeps waiting on the GPU at any length");

    // Hops between rings can hold a shared ring: past the depth limit they must defer.
    bool hitDagCapDefer = false;
    uint32_t hops = 0u;
    while (hops < GARNET_TIMELINE_MAX_GPU_DAG_DEPTH + 2u && !hitDagCapDefer) {
        chainLink((hops & 1u) != 0u ? RDNA4N_HW_IP_GFX : RDNA4N_HW_IP_COMPUTE, hitDagCapDefer);
        ++hops;
    }
    check(hitDagCapDefer && hops > 2u,
          "DAG depth exceeding max bound safely falls back to SW deferred queue");

    // 5. SW queue deadline expiry poisons dependent timeline cleanly without wedging queue.
    rdna4n_timeline_create_out coutWaitExp{}, coutSigExp{};
    check(h.mgr.create(kSessA, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &coutWaitExp) == kIOReturnSuccess &&
          h.mgr.create(kSessA, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &coutSigExp) == kIOReturnSuccess,
          "create timelines for SW expiry check");
    auto bufExp = h.buildSubmitPayload(
        4u,
        { rdna4n_timeline_dep{ coutWaitExp.handle, 0u, 999ull } },
        { rdna4n_timeline_dep{ coutSigExp.handle, 0u, 1ull } });
    rdna4n_cs_timeline_out outExp{};
    check(h.mgr.submitTimeline(kSessA, bufExp.data(), static_cast<uint32_t>(bufExp.size()), &outExp) == kIOReturnSuccess &&
          (outExp.flags & RDNA4N_CS_TL_OUT_DEFERRED) != 0u,
          "unresolvable wait queued in SW queue");
    h.fakeNowNs += GARNET_TIMELINE_DEFAULT_TIMEOUT_NS + 1000000ull;
    h.mgr.onProgress();
    check(h.mgr.query(kSessA, coutSigExp.handle, &curVal, &curFlags) == kIOReturnSuccess &&
          (curFlags & RDNA4N_TIMELINE_STATE_POISONED) != 0u,
          "expired SW deferred job poisons output timeline cleanly");

    // 6. Monotonic max() signal semantics on submitTimeline: concurrent/out-of-order signal below
    //    signaled_value or pending_gpu_value succeeds as a no-op without emitting backward WB writes.
    rdna4n_timeline_create_out coutMono{};
    check(h.mgr.create(kSessA, 501u, rdna4n_timeline_create_in{ 10ull, 0u, 0u }, &coutMono) == kIOReturnSuccess,
          "create timeline for monotonic submitTimeline signal check");
    auto bufStaleSig = h.buildSubmitPayload(
        5u, {}, { rdna4n_timeline_dep{ coutMono.handle, 0u, 5ull } });
    rdna4n_cs_timeline_out outStale{};
    check(h.mgr.submitTimeline(kSessA, bufStaleSig.data(), static_cast<uint32_t>(bufStaleSig.size()), &outStale) == kIOReturnSuccess &&
          (outStale.flags & RDNA4N_CS_TL_OUT_GPU_SIGNAL) == 0u &&
          h.jobs.back().num_gpu_sigs == 0u,
          "submitTimeline with signal < signaled_value succeeds without backward GPU WB write");
    auto bufHiSig = h.buildSubmitPayload(
        6u, {}, { rdna4n_timeline_dep{ coutMono.handle, 0u, 20ull } });
    rdna4n_cs_timeline_out outHi{};
    check(h.mgr.submitTimeline(kSessA, bufHiSig.data(), static_cast<uint32_t>(bufHiSig.size()), &outHi) == kIOReturnSuccess &&
          (outHi.flags & RDNA4N_CS_TL_OUT_GPU_SIGNAL) != 0u &&
          h.jobs.back().num_gpu_sigs == 1u &&
          h.jobs.back().sigs[0].value == 20ull,
          "submitTimeline with signal > signaled_value emits forward GPU WB write");
    auto bufMidSig = h.buildSubmitPayload(
        7u, {}, { rdna4n_timeline_dep{ coutMono.handle, 0u, 15ull } });
    rdna4n_cs_timeline_out outMid{};
    check(h.mgr.submitTimeline(kSessA, bufMidSig.data(), static_cast<uint32_t>(bufMidSig.size()), &outMid) == kIOReturnSuccess &&
          (outMid.flags & RDNA4N_CS_TL_OUT_GPU_SIGNAL) == 0u &&
          h.jobs.back().num_gpu_sigs == 0u,
          "submitTimeline with signal <= pending_gpu_value succeeds without backward GPU WB write");

    // 7. Concurrent submitTimeline(10) + submitTimeline(5) while dispatchFn_ is in-flight:
    //    (a) When 10 succeeds, concurrent 5 waits for 10's dispatch and skips RELEASE_MEM64(5).
    //    (b) When 10 fails dispatchFn_, concurrent 5 wakes and emits RELEASE_MEM64(5) cleanly.
    {
        rdna4n_timeline_create_out coutConcOk{};
        check(h.mgr.create(kSessA, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &coutConcOk) == kIOReturnSuccess,
              "create timeline for concurrent 10+5 dispatch ordering test");
        const size_t baseJobs = h.jobs.size();
        auto buf10 = h.buildSubmitPayload(8u, {}, { rdna4n_timeline_dep{ coutConcOk.handle, 0u, 10ull } });
        auto buf5  = h.buildSubmitPayload(9u, {}, { rdna4n_timeline_dep{ coutConcOk.handle, 0u, 5ull } });

        h.enteredDispatch.store(false, std::memory_order_release);
        h.allowDispatchExit.store(false, std::memory_order_release);
        h.blockedDispatchResult.store(kIOReturnSuccess, std::memory_order_release);
        h.blockOnNextDispatch.store(true, std::memory_order_release);

        kern_return_t rc10 = kIOReturnError, rc5 = kIOReturnError;
        rdna4n_cs_timeline_out out10{}, out5{};
        std::thread t10([&]() {
            rc10 = h.mgr.submitTimeline(kSessA, buf10.data(), static_cast<uint32_t>(buf10.size()), &out10);
        });
        while (!h.enteredDispatch.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        std::atomic<bool> t5Done{ false };
        std::thread t5([&]() {
            rc5 = h.mgr.submitTimeline(kSessA, buf5.data(), static_cast<uint32_t>(buf5.size()), &out5);
            t5Done.store(true, std::memory_order_release);
        });
        // Give t5 time to hit lock_ and observe sigDispatchInFlight_; it must NOT dispatch yet.
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const bool t5BlockedWhileInFlight = !t5Done.load(std::memory_order_acquire);
        h.allowDispatchExit.store(true, std::memory_order_release);
        t10.join();
        t5.join();
        check(t5BlockedWhileInFlight && rc10 == kIOReturnSuccess && rc5 == kIOReturnSuccess &&
                  (out10.flags & RDNA4N_CS_TL_OUT_GPU_SIGNAL) != 0u &&
                  (out5.flags & RDNA4N_CS_TL_OUT_GPU_SIGNAL) == 0u &&
                  h.jobs.size() == baseJobs + 2u &&
                  h.jobs[baseJobs].num_gpu_sigs == 1u && h.jobs[baseJobs].sigs[0].value == 10ull &&
                  h.jobs[baseJobs + 1u].num_gpu_sigs == 0u,
              "concurrent submitTimeline(10) + submitTimeline(5) serializes dispatch and suppresses backward RELEASE_MEM64(5)");

        // (b) Failed dispatch of 10 must roll back reservation so concurrent 5 still emits RELEASE_MEM64(5).
        rdna4n_timeline_create_out coutConcFail{};
        check(h.mgr.create(kSessA, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &coutConcFail) == kIOReturnSuccess,
              "create timeline for concurrent failed-dispatch rollback test");
        const size_t baseFailJobs = h.jobs.size();
        auto bufFail10 = h.buildSubmitPayload(10u, {}, { rdna4n_timeline_dep{ coutConcFail.handle, 0u, 10ull } });
        auto bufOk5    = h.buildSubmitPayload(11u, {}, { rdna4n_timeline_dep{ coutConcFail.handle, 0u, 5ull } });

        h.enteredDispatch.store(false, std::memory_order_release);
        h.allowDispatchExit.store(false, std::memory_order_release);
        h.blockedDispatchResult.store(kIOReturnNoSpace, std::memory_order_release);
        h.blockOnNextDispatch.store(true, std::memory_order_release);

        kern_return_t rcFail10 = kIOReturnSuccess, rcOk5 = kIOReturnError;
        rdna4n_cs_timeline_out outFail10{}, outOk5{};
        std::thread tFail10([&]() {
            rcFail10 = h.mgr.submitTimeline(kSessA, bufFail10.data(), static_cast<uint32_t>(bufFail10.size()), &outFail10);
        });
        while (!h.enteredDispatch.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        std::thread tOk5([&]() {
            rcOk5 = h.mgr.submitTimeline(kSessA, bufOk5.data(), static_cast<uint32_t>(bufOk5.size()), &outOk5);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        h.allowDispatchExit.store(true, std::memory_order_release);
        tFail10.join();
        tOk5.join();
        check(rcFail10 == kIOReturnNoSpace && rcOk5 == kIOReturnSuccess &&
                  (outOk5.flags & RDNA4N_CS_TL_OUT_GPU_SIGNAL) != 0u &&
                  h.jobs.size() == baseFailJobs + 1u &&
                  h.jobs[baseFailJobs].num_gpu_sigs == 1u && h.jobs[baseFailJobs].sigs[0].value == 5ull,
              "failed concurrent submitTimeline(10) releases reservation so submitTimeline(5) emits RELEASE_MEM64(5)");
    }

    // 8. No progress notification ever comes: the thread waiting for a queued job's signal moves the queue on.
    //    A new submit made while that job is being dispatched keeps its place behind it, even if the
    //    dispatch must be retried.
    {
        rdna4n_timeline_create_out dep{}, first{}, second{};
        check(h.mgr.create(kSessA, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &dep) == kIOReturnSuccess &&
              h.mgr.create(kSessA, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &first) == kIOReturnSuccess &&
              h.mgr.create(kSessA, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &second) == kIOReturnSuccess,
              "create timelines for the missed wake-up test");
        const size_t base = h.jobs.size();
        auto buf1 = h.buildSubmitPayload(21u, { rdna4n_timeline_dep{ dep.handle, 0u, 1ull } },
                                         { rdna4n_timeline_dep{ first.handle, 0u, 1ull } });
        auto buf2 = h.buildSubmitPayload(22u, {}, { rdna4n_timeline_dep{ second.handle, 0u, 1ull } });
        rdna4n_cs_timeline_out out1{}, out2{};
        check(h.mgr.submitTimeline(kSessA, buf1.data(), static_cast<uint32_t>(buf1.size()), &out1) == kIOReturnSuccess &&
              (out1.flags & RDNA4N_CS_TL_OUT_DEFERRED) != 0u, "job with an unmet wait is queued");

        h.enteredDispatch.store(false, std::memory_order_release);
        h.allowDispatchExit.store(false, std::memory_order_release);
        h.blockedDispatchResult.store(kIOReturnNoSpace, std::memory_order_release);
        h.blockOnNextDispatch.store(true, std::memory_order_release);
        // The GPU reaches the value. Nothing tells the manager.
        for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_GLOBAL; ++i) {
            uint64_t v = 0ull, f = 0ull;
            volatile uint64_t *wb = h.mgr.wbCpuPtrOfSlot(i);
            if (*wb != 0ull) continue;
            *wb = 1ull;
            if (h.mgr.query(kSessA, dep.handle, &v, &f) == kIOReturnSuccess && v == 1ull) break;
            *wb = 0ull;
        }

        rdna4n_timeline_wait_in win{};
        win.handle = second.handle;
        win.target_value = 1ull;
        win.timeout_ns = 1000000000ull;
        rdna4n_timeline_wait_out wout{};
        std::thread waiter([&]() { (void)h.mgr.waitSync(kSessA, win, &wout); });
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!h.enteredDispatch.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < until) {
            std::this_thread::yield();
        }
        const bool pumped = h.enteredDispatch.load(std::memory_order_acquire);
        const kern_return_t rc2 =
            h.mgr.submitTimeline(kSessA, buf2.data(), static_cast<uint32_t>(buf2.size()), &out2);
        h.allowDispatchExit.store(true, std::memory_order_release);
        size_t done = 0u;
        while (done < base + 2u && std::chrono::steady_clock::now() < until) {
            std::this_thread::yield();
            std::lock_guard<std::mutex> lk(h.mu);
            done = h.jobs.size();
        }
        h.fakeNowNs += 2000000000ull; // ends the wait
        waiter.join();
        h.blockOnNextDispatch.store(false, std::memory_order_release);
        check(pumped, "waiting for a queued job dispatches it without a progress notification");
        check(rc2 == kIOReturnSuccess && (out2.flags & RDNA4N_CS_TL_OUT_DEFERRED) != 0u,
              "a submit made during that dispatch queues behind it");
        check(h.jobs.size() == base + 2u && h.jobs[base].ctx_id == 21u && h.jobs[base + 1u].ctx_id == 22u,
              "a retried dispatch loses no job and keeps the order");
    }

    h.teardown();
}

static void test_mach_coalescing_and_concurrent_client_close_drain() {
    TimelineTestHarness h;
    h.setup();

    constexpr uint64_t kSess = 0x4004ull;
    rdna4n_timeline_create_out tl{};
    check(h.mgr.create(kSess, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &tl) == kIOReturnSuccess,
          "create timeline for Mach coalescing test");

    // 1. Register 10 duplicate async waits on the same (session, timeline, port, cb, refcon):
    //    MUST coalesce into 1 armed waiter with earliest target (target=50) and release 9 duplicate refs!
    uint64_t ref[8]{ 0xAA01ull, 0x1000ull, 0x2000ull, 0, 0, 0, 0, 0 };
    bool already = false;
    for (uint32_t i = 0u; i < 10u; ++i) {
        const uint64_t target = 100ull - i * 5ull; // 100, 95, ..., 55 (min is 55)
        check(h.mgr.registerAsyncWait(kSess, tl.handle, target, 0ull,
                                      0xAA01ull, 0x1000ull, 0x2000ull, ref, &already) == kIOReturnSuccess &&
              !already,
              "registerAsyncWait succeeds");
    }
    const TimelineDiagStats stCoalesce = h.mgr.diagStats();
    check(stCoalesce.active_waiters == 1u &&
          stCoalesce.total_waiters_coalesced == 9ull &&
          h.releasedRefs.load() == 9u,
          "10 duplicate waits coalesce to 1 armed waiter and release 9 duplicate Mach refs");

    // Signaling 50 (< min target 55) does not fire yet; signaling 55 fires exactly 1 Mach delivery!
    uint64_t nv = 0ull;
    check(h.mgr.signalCpu(kSess, tl.handle, 50ull, &nv) == kIOReturnSuccess, "signal 50");
    check(h.deliveries.empty(), "coalesced waiter stays armed below earliest target 55");
    check(h.mgr.signalCpu(kSess, tl.handle, 55ull, &nv) == kIOReturnSuccess, "signal 55");
    check(h.deliveries.size() == 1u && h.deliveries[0].status == kIOReturnSuccess &&
          h.deliveries[0].value == 55ull && h.releasedRefs.load() == 10u,
          "coalesced waiter delivers once at earliest target 55 and releases final ref");

    // 2. Concurrent clientClose() drain while a Mach delivery callback is IN-FLIGHT on another thread!
    //    Register 2 waiters on distinct ports: waiter 1 triggers on signal(80) and blocks inside deliverCb;
    //    waiter 2 stays armed at target=200. drainSession() MUST wait for waiter 1's delivery to finish
    //    AND tombstone/release waiter 2 before returning (zero UAF).
    uint64_t ref1[8]{ 0xBB01ull, 0x1000ull, 0x2001ull, 0, 0, 0, 0, 0 };
    uint64_t ref2[8]{ 0xBB02ull, 0x1000ull, 0x2002ull, 0, 0, 0, 0, 0 };
    check(h.mgr.registerAsyncWait(kSess, tl.handle, 80ull, 0ull, 0xBB01ull, 0x1000ull, 0x2001ull, ref1, &already) == kIOReturnSuccess &&
          h.mgr.registerAsyncWait(kSess, tl.handle, 200ull, 0ull, 0xBB02ull, 0x1000ull, 0x2002ull, ref2, &already) == kIOReturnSuccess,
          "register two waiters for concurrent drain test");

    h.blockOnNextDeliver.store(true, std::memory_order_release);
    std::thread sigThread([&]() {
        uint64_t outv = 0ull;
        (void)h.mgr.signalCpu(kSess, tl.handle, 80ull, &outv);
    });
    while (!h.enteredDeliver.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }

    std::atomic<bool> drainDone{ false };
    std::thread drainThread([&]() {
        h.mgr.drainSession(kSess);
        drainDone.store(true, std::memory_order_release);
    });

    // Give drainThread a moment to reach the in-flight barrier; it MUST NOT return while deliverCb is active.
    for (int spin = 0; spin < 2000; ++spin) std::this_thread::yield();
    check(!drainDone.load(std::memory_order_acquire),
          "drainSession blocks until in-flight Mach delivery callback finishes");

    // Release deliverCb -> both threads finish cleanly and waiter 2 is tombstoned/released.
    h.allowDeliverExit.store(true, std::memory_order_release);
    sigThread.join();
    drainThread.join();

    const TimelineDiagStats stAfter = h.mgr.diagStats();
    check(drainDone.load() && stAfter.active_waiters == 0u &&
          stAfter.in_flight_deliveries == 0u && stAfter.active_objs == 0u &&
          h.releasedRefs.load() == 12u,
          "drainSession completed with 0 lingering waiters, 0 in-flight deliveries, 0 leaked refs, 0 leaked handles");

    h.teardown();
}

// ---- 3. Dynamic VRAM Pressure Watermarks + Hysteresis (8/12/16/32 GB SKUs) -
static void test_vram_pressure_watermarks_all_skus() {
    constexpr uint64_t GiB = 1ull << 30;
    constexpr uint64_t MiB = 1ull << 20;

    // Test Full-BAR 8 GB, 12 GB, 16 GB, and 32 GB SKUs.
    const uint64_t skus[] = { 8ull * GiB, 12ull * GiB, 16ull * GiB, 32ull * GiB };
    for (uint64_t cap : skus) {
        const uint64_t appCap = (cap * 3ull) / 4ull; // Default app budget is 75% of total VRAM
        // 50% used -> Normal
        auto e = garnet_vram_pressure_eval(RDNA4N_VRAM_PRESSURE_NORMAL, cap, cap / 2ull, 0ull, 0ull, cap, false);
        check(e.level == RDNA4N_VRAM_PRESSURE_NORMAL && e.util_permille == 500u && e.budget_bytes == appCap,
              "50% used across 8/12/16/32 GB SKU stays Normal with default 75% app budget");

        // 78% used from Normal -> still Normal (below 80% warn enter, and >= warn_min_free_bytes)
        const uint64_t free78 = (cap * 22ull) / 100ull;
        e = garnet_vram_pressure_eval(RDNA4N_VRAM_PRESSURE_NORMAL, cap, free78, 0ull, 0ull, cap, false);
        check(e.level == RDNA4N_VRAM_PRESSURE_NORMAL, "78% used from Normal does not prematurely enter Warn");

        // 82% used from Normal -> enters Warn, app budget steps down to 7/8 of appCap
        const uint64_t free82 = (cap * 18ull) / 100ull;
        e = garnet_vram_pressure_eval(RDNA4N_VRAM_PRESSURE_NORMAL, cap, free82, 0ull, 0ull, cap, false);
        check(e.level == RDNA4N_VRAM_PRESSURE_WARN && e.budget_bytes == (appCap * 7ull) / 8ull,
              "82% used enters Warn and steps app budget down by 1/8");

        // Hysteresis check: dropping from Warn back to 78% used MUST stay in Warn (no oscillation)!
        e = garnet_vram_pressure_eval(RDNA4N_VRAM_PRESSURE_WARN, cap, free78, 0ull, 0ull, cap, false);
        check(e.level == RDNA4N_VRAM_PRESSURE_WARN,
              "Warn hysteresis holds at 78% used (no thrashing across 80% threshold)");

        // Dropping well below 75% (e.g. 60% used) cleanly exits Warn -> Normal
        const uint64_t free60 = (cap * 40ull) / 100ull;
        e = garnet_vram_pressure_eval(RDNA4N_VRAM_PRESSURE_WARN, cap, free60, 0ull, 0ull, cap, false);
        check(e.level == RDNA4N_VRAM_PRESSURE_NORMAL, "60% used cleanly exits Warn back to Normal");

        // 94% used -> enters Critical; app budget steps down to 3/4 of appCap, WS keeps 100% cap!
        const uint64_t free94 = (cap * 6ull) / 100ull;
        e = garnet_vram_pressure_eval(RDNA4N_VRAM_PRESSURE_WARN, cap, free94, 0ull, 0ull, cap, false);
        check(e.level == RDNA4N_VRAM_PRESSURE_CRITICAL && e.budget_bytes == (appCap * 3ull) / 4ull,
              "94% used enters Critical and steps app budget down by 1/4");
        auto eWs = garnet_vram_pressure_eval(RDNA4N_VRAM_PRESSURE_WARN, cap, free94, 0ull, 0ull, cap, true);
        check(eWs.level == RDNA4N_VRAM_PRESSURE_CRITICAL && eWs.budget_bytes == cap,
              "WindowServer retains full budget under Critical pressure");

        // Critical hysteresis: freeing to 89% used stays Critical!
        const uint64_t free89 = (cap * 11ull) / 100ull;
        e = garnet_vram_pressure_eval(RDNA4N_VRAM_PRESSURE_CRITICAL, cap, free89, 0ull, 0ull, cap, false);
        check(e.level == RDNA4N_VRAM_PRESSURE_CRITICAL,
              "Critical hysteresis holds at 89% used (no oscillation across 92% threshold)");

        // Freeing to 82% used transitions Critical -> Warn cleanly
        e = garnet_vram_pressure_eval(RDNA4N_VRAM_PRESSURE_CRITICAL, cap, free82, 0ull, 0ull, cap, false);
        check(e.level == RDNA4N_VRAM_PRESSURE_WARN,
              "82% used exits Critical down to Warn");
    }

    // Small-BAR SKU (256 MiB visible + 15.75 GiB hi): abundant hi-pool free, but scarce visible pool
    // must trigger Warn (<64 MiB free) and Critical (<32 MiB free) independently!
    const uint64_t visTot = 256ull * MiB;
    const uint64_t hiTot  = 15ull * GiB + 768ull * MiB;
    auto sbOk = garnet_vram_pressure_eval(RDNA4N_VRAM_PRESSURE_NORMAL, visTot, 128ull * MiB, hiTot, 12ull * GiB, 14ull * GiB, false);
    check(sbOk.level == RDNA4N_VRAM_PRESSURE_NORMAL, "Small-BAR with 128 MiB visible free is Normal");
    auto sbWarn = garnet_vram_pressure_eval(RDNA4N_VRAM_PRESSURE_NORMAL, visTot, 48ull * MiB, hiTot, 12ull * GiB, 14ull * GiB, false);
    check(sbWarn.level == RDNA4N_VRAM_PRESSURE_WARN, "Small-BAR with 48 MiB visible free enters Warn");
    auto sbCrit = garnet_vram_pressure_eval(RDNA4N_VRAM_PRESSURE_WARN, visTot, 20ull * MiB, hiTot, 12ull * GiB, 14ull * GiB, false);
    check(sbCrit.level == RDNA4N_VRAM_PRESSURE_CRITICAL, "Small-BAR with 20 MiB visible free enters Critical");
    // Visible hysteresis: recovering to 40 MiB (< 32 + 16 = 48 MiB crit exit) holds Critical.
    auto sbHold = garnet_vram_pressure_eval(RDNA4N_VRAM_PRESSURE_CRITICAL, visTot, 40ull * MiB, hiTot, 12ull * GiB, 14ull * GiB, false);
    check(sbHold.level == RDNA4N_VRAM_PRESSURE_CRITICAL, "Small-BAR visible aperture hysteresis holds Critical at 40 MiB");
}

// ---- 5. Audit Regression Tests: Retiring WB Slot Non-Reuse & Async Non-Reentrancy
static void test_timeline_retiring_wb_slot_and_async_non_reentrancy() {
    TimelineTestHarness h;
    h.setup();

    constexpr uint64_t kSessA = 0x5101ull;
    constexpr uint64_t kSessB = 0x5102ull;

    // 1. Session A creates timeline (WB slot 0) and submits a job with GPU RELEASE_MEM -> value 77.
    rdna4n_timeline_create_out tlA{};
    check(h.mgr.create(kSessA, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &tlA) == kIOReturnSuccess,
          "session A creates timeline for retiring-slot test");
    const uint64_t wbAddrA = h.mgr.wbGpuAddrOfSlot(0u);
    auto bufA = h.buildSubmitPayload(1u, {}, { rdna4n_timeline_dep{ tlA.handle, 0u, 77ull } });
    rdna4n_cs_timeline_out outA{};
    check(h.mgr.submitTimeline(kSessA, bufA.data(), static_cast<uint32_t>(bufA.size()), &outA) == kIOReturnSuccess &&
          h.jobs.size() == 1u && h.jobs[0].sigs[0].wb_gpu_addr == wbAddrA,
          "session A dispatches in-flight GPU signal targeting WB slot 0");

    // 2. Session A destroys handle (or closes) BEFORE GPU RELEASE_MEM lands -> slot 0 MUST stay retiring!
    check(h.mgr.destroy(kSessA, tlA.handle) == kIOReturnSuccess,
          "session A destroys timeline while GPU RELEASE_MEM is still in flight");

    // 3. Session B immediately creates a new timeline -> MUST NOT receive slot 0!
    rdna4n_timeline_create_out tlB{};
    check(h.mgr.create(kSessB, 502u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &tlB) == kIOReturnSuccess,
          "session B creates timeline while slot 0 is retiring");
    // Submit a signal on Session B's timeline to inspect its WB GPU address.
    auto bufB = h.buildSubmitPayload(2u, {}, { rdna4n_timeline_dep{ tlB.handle, 0u, 1ull } });
    rdna4n_cs_timeline_out outB{};
    check(h.mgr.submitTimeline(kSessB, bufB.data(), static_cast<uint32_t>(bufB.size()), &outB) == kIOReturnSuccess &&
          h.jobs.size() == 2u && h.jobs[1].sigs[0].wb_gpu_addr != wbAddrA,
          "session B gets a distinct WB slot (zero cross-session WB corruption while slot 0 retires)");

    // 4. Late GPU RELEASE_MEM lands on slot 0 (value 77) -> Session B's timeline MUST stay at 0!
    *h.mgr.wbCpuPtrOfSlot(0u) = 77ull;
    h.mgr.onProgress();
    uint64_t qvB = 999ull, qfB = 0ull;
    check(h.mgr.query(kSessB, tlB.handle, &qvB, &qfB) == kIOReturnSuccess && qvB == 0ull,
          "late GPU write to retired slot 0 cannot corrupt Session B's timeline value");

    // 5. Slot 0 is now reaped and safely reusable for a subsequent timeline.
    rdna4n_timeline_create_out tlC{};
    check(h.mgr.create(kSessB, 502u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &tlC) == kIOReturnSuccess,
          "reaped slot 0 is cleanly recycled after GPU completion");
    auto bufC = h.buildSubmitPayload(3u, {}, { rdna4n_timeline_dep{ tlC.handle, 0u, 5ull } });
    rdna4n_cs_timeline_out outC{};
    check(h.mgr.submitTimeline(kSessB, bufC.data(), static_cast<uint32_t>(bufC.size()), &outC) == kIOReturnSuccess &&
          h.jobs.size() == 3u && h.jobs[2].sigs[0].wb_gpu_addr == wbAddrA,
          "recycled slot 0 is re-allocated only after GPU WB reached pending_gpu_value");

    // 6. Async progress notification NEVER synchronously re-enters dispatchFn_ (eliminates ring-lock self-deadlock).
    rdna4n_timeline_create_out tlWait{}, tlSig{};
    check(h.mgr.create(kSessA, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &tlWait) == kIOReturnSuccess &&
          h.mgr.create(kSessA, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &tlSig) == kIOReturnSuccess,
          "create timelines for async non-reentrancy check");
    auto bufDef = h.buildSubmitPayload(
        4u,
        { rdna4n_timeline_dep{ tlWait.handle, 0u, 10ull } },
        { rdna4n_timeline_dep{ tlSig.handle, 0u, 1ull } });
    rdna4n_cs_timeline_out outDef{};
    check(h.mgr.submitTimeline(kSessA, bufDef.data(), static_cast<uint32_t>(bufDef.size()), &outDef) == kIOReturnSuccess &&
          (outDef.flags & RDNA4N_CS_TL_OUT_DEFERRED) != 0u,
          "deferred job queued waiting on tlWait=10");
    const size_t jobsBefore = h.jobs.size();
    // Simulate GPU writing 10 into tlWait's WB slot (slot 2), then firing notifyProgressAsync() as n1c_irq_notify does.
    *h.mgr.wbCpuPtrOfSlot(2u) = 10ull;
    h.mgr.notifyProgressAsync();
    check(h.jobs.size() == jobsBefore,
          "notifyProgressAsync() never synchronously invokes dispatchFn_ under caller lock");
    h.mgr.onProgress();
    check(h.jobs.size() == jobsBefore + 1u,
          "async progress worker subsequently promotes deferred job cleanly");

    h.teardown();
}

static void test_sdma_timeline_deferral_mask_and_retry() {
    check(garnet_timeline_seq_raw(RDNA4N_SEQ_RING_SDMA | 0x1234ull) == 0x1234ull,
          "timeline seq raw mask clears the SDMA ring tag");
    GarnetTimelineObj obj {};
    obj.occupied = true;
    obj.pending_gpu_value = 20ull;
    obj.signaled_value = 10ull;
    obj.dag_depth = 1u;
    check(garnet_timeline_classify_sdma_wait(&obj, 20ull, true) == GARNET_TL_WAIT_GPU_BOUNDED,
          "SDMA wait <= 32-bit pending GPU value stays hardware-bounded");
    check(garnet_timeline_classify_sdma_wait(&obj, 0x100000000ull, true) == GARNET_TL_WAIT_DEFER_SW,
          "SDMA wait target > 0xFFFFFFFF defers to software queue");
    obj.pending_gpu_value = 0x100000001ull;
    check(garnet_timeline_classify_sdma_wait(&obj, 20ull, true) == GARNET_TL_WAIT_DEFER_SW,
          "SDMA wait defers when pending GPU value exceeds 32-bit range");
    obj.signaled_value = 20ull;
    obj.pending_gpu_value = 20ull;
    obj.dag_depth = 0u;
    check(garnet_timeline_classify_sdma_wait(&obj, 20ull, true) == GARNET_TL_WAIT_SATISFIED,
          "satisfied SDMA wait emits nothing");

    GarnetTimelineObj deep {};
    deep.occupied = true;
    deep.pending_gpu_value = 20ull;
    deep.dag_depth = GARNET_TIMELINE_MAX_GPU_DAG_DEPTH;
    deep.inflight_rings = 1u << 0u;
    check(garnet_timeline_classify_wait(&deep, 20ull, true, 0u) == GARNET_TL_WAIT_GPU_BOUNDED &&
          garnet_timeline_wait_depth(&deep, 0u) == GARNET_TIMELINE_MAX_GPU_DAG_DEPTH - 1u,
          "graphics wait on a graphics-only signal ignores the depth limit and adds no hop");
    check(garnet_timeline_classify_wait(&deep, 20ull, true, 1u) == GARNET_TL_WAIT_DEFER_SW,
          "compute wait on the same signal keeps the depth limit");
    check(garnet_timeline_classify_wait(&deep, 21ull, true, 0u) == GARNET_TL_WAIT_DEFER_SW,
          "a value nobody submitted still defers");
    deep.inflight_rings |= 1u << 2u;
    check(garnet_timeline_classify_wait(&deep, 20ull, true, 0u) == GARNET_TL_WAIT_DEFER_SW,
          "a signal another ring may still produce keeps the depth limit");

    TimelineTestHarness h;
    h.setup();
    constexpr uint64_t kSess = 0x6001ull;
    rdna4n_timeline_create_out waitTl{}, sigTl{};
    check(h.mgr.create(kSess, 501u, rdna4n_timeline_create_in{ 20ull, 0u, 0u }, &waitTl) == kIOReturnSuccess &&
          h.mgr.create(kSess, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &sigTl) == kIOReturnSuccess,
          "create timelines for SDMA deferral test");

    auto highWait = h.buildSubmitPayload(
        1u,
        { rdna4n_timeline_dep{ waitTl.handle, 0u, 0x100000000ull } },
        {},
        1u);
    auto *wHdr = reinterpret_cast<rdna4n_cs_timeline_in *>(highWait.data());
    auto *wIb = reinterpret_cast<rdna4n_cs_ib *>(
        highWait.data() + sizeof(rdna4n_cs_timeline_in) +
        wHdr->num_waits * sizeof(rdna4n_timeline_dep));
    wIb->ip_type = RDNA4N_HW_IP_SDMA;
    wIb->va_start = 0x10000020ull;
    rdna4n_cs_timeline_out out{};
    check(h.mgr.submitTimeline(kSess, highWait.data(), static_cast<uint32_t>(highWait.size()), &out) == kIOReturnSuccess &&
          (out.flags & RDNA4N_CS_TL_OUT_DEFERRED) != 0u && h.jobs.empty(),
          "SDMA wait > 0xFFFFFFFF routes through SW queue instead of 32-bit POLL_REGMEM");
    h.mgr.drainSession(kSess);

    // Simulate an in-flight GPU signal, then a low-32-bit SDMA wait on it.
    rdna4n_timeline_create_out srcTl{};
    check(h.mgr.create(kSess, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &srcTl) == kIOReturnSuccess,
          "create SDMA wait source timeline");
    auto sigPayload = h.buildSubmitPayload(2u, {}, { rdna4n_timeline_dep{ srcTl.handle, 0u, 10ull } });
    rdna4n_cs_timeline_out sigOut{};
    check(h.mgr.submitTimeline(kSess, sigPayload.data(), static_cast<uint32_t>(sigPayload.size()), &sigOut) == kIOReturnSuccess,
          "dispatch first GPU signal to establish pending_gpu_value");
    auto sdmaWait = h.buildSubmitPayload(
        2u,
        { rdna4n_timeline_dep{ srcTl.handle, 0u, 10ull } },
        {},
        1u);
    auto *sHdr = reinterpret_cast<rdna4n_cs_timeline_in *>(sdmaWait.data());
    auto *sIb = reinterpret_cast<rdna4n_cs_ib *>(
        sdmaWait.data() + sizeof(rdna4n_cs_timeline_in) +
        sHdr->num_waits * sizeof(rdna4n_timeline_dep));
    sIb->ip_type = RDNA4N_HW_IP_SDMA;
    sIb->va_start = 0x10000020ull;
    rdna4n_cs_timeline_out waitOut{};
    check(h.mgr.submitTimeline(kSess, sdmaWait.data(), static_cast<uint32_t>(sdmaWait.size()), &waitOut) == kIOReturnSuccess &&
          (waitOut.flags & RDNA4N_CS_TL_OUT_GPU_WAIT) != 0u &&
          h.jobs.back().num_gpu_waits == 1u && h.jobs.back().waits[0].value == 10ull,
          "SDMA wait within 32-bit range emits GPU wait");

    // Deferred retry must roll back reservations and preserve (not poison) the signal timeline.
    rdna4n_timeline_create_out defWait{}, defSig{};
    check(h.mgr.create(kSess, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &defWait) == kIOReturnSuccess &&
          h.mgr.create(kSess, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &defSig) == kIOReturnSuccess,
          "create timelines for retryable dispatch test");
    auto defPayload = h.buildSubmitPayload(
        3u,
        { rdna4n_timeline_dep{ defWait.handle, 0u, 5ull } },
        { rdna4n_timeline_dep{ defSig.handle, 0u, 9ull } });
    rdna4n_cs_timeline_out defOut{};
    check(h.mgr.submitTimeline(kSess, defPayload.data(), static_cast<uint32_t>(defPayload.size()), &defOut) == kIOReturnSuccess &&
          (defOut.flags & RDNA4N_CS_TL_OUT_DEFERRED) != 0u,
          "future wait queues for retryable dispatch test");
    h.blockOnNextDispatch.store(true, std::memory_order_release);
    h.enteredDispatch.store(false, std::memory_order_release);
    h.allowDispatchExit.store(false, std::memory_order_release);
    h.blockedDispatchResult.store(kIOReturnNoResources, std::memory_order_release);
    std::thread worker([&]() {
        check(h.mgr.signalCpu(kSess, defWait.handle, 5ull, nullptr) == kIOReturnSuccess,
              "signal wakes deferred retryable SDMA job");
    });
    while (!h.enteredDispatch.load(std::memory_order_acquire)) std::this_thread::yield();
    h.allowDispatchExit.store(true, std::memory_order_release);
    worker.join();
    uint64_t qv = 0ull, qf = 0ull;
    check(h.mgr.query(kSess, defSig.handle, &qv, &qf) == kIOReturnSuccess &&
          (qf & RDNA4N_TIMELINE_STATE_POISONED) == 0u,
          "kIOReturnNoResources rolls back reservations without poisoning signal timeline");
    h.mgr.onProgress();
    check(h.jobs.back().num_gpu_sigs == 1u && h.jobs.back().sigs[0].value == 9ull,
          "deferred SDMA job can retry cleanly after kIOReturnNoResources");

    h.teardown();
}

// ---- 6. MES 12.1 UMQ Multi-Queue, Exclusive BAR2 Pages, GART wptr, Idle-DPM --
struct FakeUmqResetCall {
    uint32_t queueType;
    uint32_t doorbellOffset;
    uint64_t gangContextAddr;
};

struct FakeUmqRemoveCall {
    uint32_t queueType;
    uint32_t pipeId;
    uint32_t queueId;
    uint32_t doorbellOffset;
    uint64_t gangContextAddr;
    uint32_t flags;
};

struct FakeUmqHw {
    std::mutex mtx;
    uint32_t addCalls            { 0u };
    uint32_t resetCalls          { 0u };
    uint32_t removeCalls         { 0u };
    uint32_t unguardedMesCalls   { 0u };
    uint32_t gfxOffDisallowCalls { 0u };
    uint32_t gfxOffAllowCalls    { 0u };
    uint32_t gfxOffUnderflows    { 0u };
    int32_t  gfxOffDisallowDepth { 0 };
    kern_return_t nextAddRc    { kIOReturnSuccess };
    kern_return_t nextResetRc  { kIOReturnSuccess };
    kern_return_t nextRemoveRc { kIOReturnSuccess };
    kern_return_t nextGfxOffRc { kIOReturnSuccess };
    uint32_t failRemoveAfter   { 0xFFFFFFFFu };
    void (*onAddHook)(void *)  { nullptr };
    void *onAddHookCtx         { nullptr };
    std::vector<MESAddQueueInput>  adds;
    std::vector<FakeUmqResetCall>  resets;
    std::vector<FakeUmqRemoveCall> removes;

    static kern_return_t addQueue(void *ctx, const MESAddQueueInput &in) {
        auto *self = static_cast<FakeUmqHw *>(ctx);
        void (*hook)(void *) = nullptr;
        void *hookCtx = nullptr;
        kern_return_t rc = kIOReturnSuccess;
        {
            std::lock_guard<std::mutex> lk(self->mtx);
            if (self->gfxOffDisallowDepth <= 0) self->unguardedMesCalls++;
            self->addCalls++;
            self->adds.push_back(in);
            hook = self->onAddHook;
            hookCtx = self->onAddHookCtx;
            rc = self->nextAddRc;
        }
        if (hook) hook(hookCtx);
        return rc;
    }
    static kern_return_t resetQueue(void *ctx, uint32_t queueType, uint32_t doorbellOffset,
                                    uint64_t gangContextAddr) {
        auto *self = static_cast<FakeUmqHw *>(ctx);
        std::lock_guard<std::mutex> lk(self->mtx);
        if (self->gfxOffDisallowDepth <= 0) self->unguardedMesCalls++;
        self->resetCalls++;
        self->resets.push_back(FakeUmqResetCall{ queueType, doorbellOffset, gangContextAddr });
        return self->nextResetRc;
    }
    static kern_return_t removeQueue(void *ctx, uint32_t queueType, uint32_t pipeId,
                                     uint32_t queueId, uint32_t doorbellOffset,
                                     uint64_t gangContextAddr, uint32_t flags) {
        auto *self = static_cast<FakeUmqHw *>(ctx);
        std::lock_guard<std::mutex> lk(self->mtx);
        if (self->gfxOffDisallowDepth <= 0) self->unguardedMesCalls++;
        self->removeCalls++;
        self->removes.push_back(
            FakeUmqRemoveCall{ queueType, pipeId, queueId, doorbellOffset, gangContextAddr, flags });
        if (self->failRemoveAfter != 0xFFFFFFFFu) {
            if (self->failRemoveAfter == 0u) return kIOReturnTimeout;
            self->failRemoveAfter--;
        }
        // No user queue is a legacy queue or on the firmware's hung list, so it refuses every flag.
        if (flags != 0u) return kIOReturnError;
        return self->nextRemoveRc;
    }
    static kern_return_t gfxOffCtrl(void *ctx, bool allow) {
        auto *self = static_cast<FakeUmqHw *>(ctx);
        std::lock_guard<std::mutex> lk(self->mtx);
        if (!allow && self->nextGfxOffRc != kIOReturnSuccess) {
            return self->nextGfxOffRc;
        }
        if (allow) {
            self->gfxOffAllowCalls++;
            self->gfxOffDisallowDepth--;
            if (self->gfxOffDisallowDepth < 0) self->gfxOffUnderflows++;
        } else {
            self->gfxOffDisallowCalls++;
            self->gfxOffDisallowDepth++;
        }
        return kIOReturnSuccess;
    }
};

struct FakeUmqGart {
    static constexpr uint64_t kBaseMc = 0x0000001000000000ull;
    std::mutex mtx;
    std::unordered_map<uint64_t, uint64_t> mapped;
    uint32_t mapCalls   { 0u };
    uint32_t unmapCalls { 0u };
    uint32_t failMapAfter { 0xFFFFFFFFu };

    static kern_return_t mapPage(void *ctx, uint64_t gartPageMc, uint64_t physPage) {
        auto *self = static_cast<FakeUmqGart *>(ctx);
        std::lock_guard<std::mutex> lk(self->mtx);
        self->mapCalls++;
        if (self->failMapAfter != 0xFFFFFFFFu) {
            if (self->failMapAfter == 0u) return kIOReturnNoSpace;
            self->failMapAfter--;
        }
        if (gartPageMc < kBaseMc || gartPageMc >= kBaseMc + MesUmqManager::kTotalGartBytes ||
            (gartPageMc & 0xFFFull) != 0ull || (physPage & 0xFFFull) != 0ull || physPage == 0ull) {
            return kIOReturnBadArgument;
        }
        self->mapped[gartPageMc] = physPage;
        return kIOReturnSuccess;
    }

    static void unmapPage(void *ctx, uint64_t gartPageMc) {
        auto *self = static_cast<FakeUmqGart *>(ctx);
        std::lock_guard<std::mutex> lk(self->mtx);
        self->unmapCalls++;
        self->mapped.erase(gartPageMc);
    }
};

static void test_mes_umq_exclusive_doorbell_pages() {
    // 1. Pure security guards, multi-queue doorbell offsets, and default-ON boot-arg policy.
    check(garnetboot::on_unless_zero(false, 1u) && garnetboot::on_unless_zero(true, 1u) &&
          !garnetboot::on_unless_zero(true, 0u),
          "garnet-mes-umq defaults ON when absent or nonzero, and honors explicit =0 kill-switch");
    check(!garnet_umq_bar2_subrange_safe(0ull, 4096ull, 2ull << 20),
          "UMQ BAR2 Page 0 (0x0000..0x0FFF) strictly forbidden");
    check(!garnet_umq_bar2_subrange_safe(0x0FFCu, 4096ull, 2ull << 20),
          "UMQ BAR2 sub-page overlap with Page 0 strictly forbidden");
    check(!garnet_umq_bar2_subrange_safe(0x1000ull, 8192ull, 2ull << 20),
          "UMQ BAR2 multi-page mapping (> 4 KiB) strictly forbidden");
    check(garnet_umq_bar2_subrange_safe(0x1000ull, 4096ull, 2ull << 20),
          "UMQ BAR2 Page 1 (0x1000, 4 KiB) accepted");
    check(!garnet_umq_bar2_subrange_safe(0x1000ull, 4096ull, 0x1000ull),
          "UMQ BAR2 beyond bar2Size strictly rejected");
    check(garnet_mem_map_classify(RDNA4N_MEM_UMQ_DOORBELL_PAGE, RDNA4N_MAX_BOS) == GARNET_MEM_ACTION_MAP_UMQ_DB,
          "memory type RDNA4N_MEM_UMQ_DOORBELL_PAGE routes to UMQ doorbell handler");
    check(garnet_mem_map_classify(RDNA4N_MEM_BAR2_DOORBELL_DENY, RDNA4N_MAX_BOS) == GARNET_MEM_ACTION_REFUSE_BAR2,
          "legacy BAR2 Page 0 deny selector remains fail-closed");

    {
        uint32_t p0 = 0u, in0 = 0u, dw0 = 0u, p1 = 0u, in1 = 0u, dw1 = 0u;
        uint64_t b0 = 0ull, b1 = 0ull;
        check(garnet_umq_doorbell_for_queue(0u, 0u, RDNA4N_UMQ_TYPE_GFX, 2ull << 20, &p0, &b0, &in0, &dw0) &&
              garnet_umq_doorbell_for_queue(0u, 1u, RDNA4N_UMQ_TYPE_COMPUTE, 2ull << 20, &p1, &b1, &in1, &dw1) &&
              p0 == 1u && p1 == 1u && b0 == 0x1000ull && b1 == 0x1000ull &&
              in0 == GARNET_UMQ_GFX_DB_PAGE_BASE && in0 >= 0x458u && in0 <= 0x7F8u &&
              in1 == 64u && in1 <= 0x450u &&
              dw0 == 0x520u && dw1 == 0x410u &&
              !garnet_umq_doorbell_for_queue(0u, 2u, RDNA4N_UMQ_TYPE_GFX, 2ull << 20, &p0, &b0, &in0, &dw0) &&
              !garnet_umq_doorbell_for_queue(0u, 0u, 99u, 2ull << 20, &p0, &b0, &in0, &dw0),
              "session slot 0 dual queues share BAR2 Page 1 in disjoint GFX (0x480) and Compute (0x040) CP ranges");
    }

    // Wraparound-safe pure ring-busy checks (zero GC MMIO).
    {
        bool moved = false;
        check(!garnet_umq_ring_busy(0u, 0ull, 65536u, 0ull, &moved) && !moved,
              "idle UMQ (rptr==wptr==last) reports not busy");
        check(garnet_umq_ring_busy(0u, 32ull, 65536u, 0ull, &moved) && moved,
              "in-flight UMQ (rptr=0, wptr=32) reports busy and moved");
        check(garnet_umq_ring_busy(32u, 32ull, 65536u, 0ull, &moved) && moved,
              "completed-between-polls UMQ reports busy once on wptr movement");
        check(!garnet_umq_ring_busy(32u, 32ull, 65536u, 32ull, &moved) && !moved,
              "settled UMQ (rptr=32, wptr=32, last=32) reports idle");
        // Wraparound across 64 KiB ring (16384 dwords): rptr wraps to 0 while monotonic wptr == 16384.
        check(!garnet_umq_ring_busy(0u, 16384ull, 65536u, 16384ull, &moved) && !moved,
              "wrapped 64-bit wptr matching 32-bit rptr modulo ring dwords reports idle");
        check(!garnet_umq_ring_busy(16380u, 16384ull, 65536u, 16384ull, &moved) && !moved,
              "sub-block remainder (< 8 dwords) without wptr motion does not permanently wedge busy");
        check(garnet_umq_ring_busy(16376u, 16384ull, 65536u, 16384ull, &moved) && !moved,
              "full unconsumed writeback block (>= 8 dwords) across wrap boundary keeps UMQ busy");
        check(garnet_umq_ring_pending(2u, 24ull, 65536u) && !garnet_umq_ring_pending(24u, 24ull, 65536u) &&
              !garnet_umq_ring_pending(0u, 16384ull, 65536u) && garnet_umq_ring_pending(16376u, 16384ull, 65536u),
              "UMQ is pending only while the GPU has not consumed the ring");
    }

    // 2. Full MesUmqManager multi-queue lifecycle with mock MES ops, VMID-0 GART hooks, and VRAMAllocator.
    std::vector<uint8_t> fakeBar0(16u << 20, 0u);
    DeviceContext dev{};
    dev.bar0 = fakeBar0.data();
    dev.bar0Size = fakeBar0.size();
    dev.vramLimit = fakeBar0.size();
    dev.bar2Size = 2ull << 20;

    GMCContext gmc{};
    gmc.vram_start = 0x8000000000ull;
    gmc.vram_alloc.init(gmc.vram_start + 0x100000ull, 8ull << 20);
    const uint64_t initialFreeVram = gmc.vram_alloc.bytes_free();
    MESContext mes{};

    FakeUmqHw hw{};
    MesUmqHwOps ops{};
    ops.ctx         = &hw;
    ops.addQueue    = &FakeUmqHw::addQueue;
    ops.resetQueue  = &FakeUmqHw::resetQueue;
    ops.removeQueue = &FakeUmqHw::removeQueue;
    ops.gfxOffCtrl  = &FakeUmqHw::gfxOffCtrl;

    FakeUmqGart gart{};
    MesUmqGartHooks gartHooks{};
    gartHooks.ctx       = &gart;
    gartHooks.mapPage   = &FakeUmqGart::mapPage;
    gartHooks.unmapPage = &FakeUmqGart::unmapPage;
    gartHooks.baseMc    = FakeUmqGart::kBaseMc;

    // Missing GART hooks must refuse init fail-closed!
    {
        MesUmqManager noGartMgr;
        noGartMgr.setHwOps(ops);
        check(noGartMgr.init(dev, mes) == kIOReturnNotReady && !noGartMgr.isReady(),
              "MesUmqManager refuses init fail-closed without VMID-0 GART hooks");
    }

    MesUmqManager mgr;
    mgr.setHwOps(ops);
    mgr.setGartHooks(gartHooks);
    check(mgr.init(dev, mes) == kIOReturnSuccess && mgr.isReady(),
          "MesUmqManager initializes cleanly with 2 MiB BAR2 and VMID-0 GART window");

    // Session without an active UMQ cannot map BAR2 doorbell page!
    uint64_t dbOff = 0ull, dbLen = 0ull;
    check(mgr.lookupSessionDoorbellPage(0x9001ull, &dbOff, &dbLen) != kIOReturnSuccess,
          "session without active UMQ denied BAR2 doorbell mapping");

    // Simulated pinned GTT sysmem control pages for queues (rptr @ +0, wptr @ +64 or separate offsets).
    volatile uint32_t rptr0a = 0u, rptr0b = 0u, rptr1a = 0u;
    volatile uint64_t wptr0a = 0ull, wptr0b = 0ull, wptr1a = 0ull;
    auto makeCtrl = [](uint64_t physPage, uint32_t rOff, uint32_t wOff,
                       const volatile uint32_t *rCpu, const volatile uint64_t *wCpu) {
        UmqControlBacking c{};
        c.rptrPhysPage = physPage;
        c.rptrPageOff  = rOff;
        c.wptrPhysPage = physPage;
        c.wptrPageOff  = wOff;
        c.rptrCpu      = rCpu;
        c.wptrCpu      = wCpu;
        return c;
    };
    const UmqControlBacking ctrl0a = makeCtrl(0x41000000ull, 0u, 64u, &rptr0a, &wptr0a);
    const UmqControlBacking ctrl0b = makeCtrl(0x41001000ull, 0u, 64u, &rptr0b, &wptr0b);
    const UmqControlBacking ctrl1a = makeCtrl(0x42000000ull, 0u, 128u, &rptr1a, &wptr1a);

    // Session 0 (slot 0) creates Queue 0 (GFX) -> exclusive BAR2 Page 1, in_page_off=0, dword 0x400.
    rdna4n_umq_create_in in0a{};
    in0a.abi              = GARNET_NATIVE_ABI_VERSION;
    in0a.queue_type       = RDNA4N_UMQ_TYPE_GFX;
    in0a.ring_size_bytes  = 65536u;
    in0a.ring_gpu_va      = 0x20000000ull;
    in0a.rptr_gpu_va      = 0x20020000ull;
    in0a.wptr_gpu_va      = 0x20020040ull;
    in0a.eop_gpu_va       = 0x20040000ull;
    rdna4n_umq_create_out out0a{};

    // Stale ABI version and malformed control backing rejected fail-closed.
    {
        rdna4n_umq_create_in staleIn = in0a;
        staleIn.abi = GARNET_NATIVE_ABI_VERSION - 1u;
        check(mgr.createQueue(dev, gmc, mes, 0u, 0x9001ull, 1001u, 0x111100000ull, staleIn, ctrl0a, &out0a) == kIOReturnUnsupported,
              "UMQ rejects stale ABI version fail-closed");

        UmqControlBacking badCtrl = ctrl0a;
        badCtrl.wptrPhysPage = 0x41000004ull; // misaligned phys page
        check(mgr.createQueue(dev, gmc, mes, 0u, 0x9001ull, 1001u, 0x111100000ull, in0a, badCtrl, &out0a) == kIOReturnBadArgument,
              "UMQ rejects misaligned wptr physical page fail-closed");

        badCtrl = ctrl0a;
        badCtrl.wptrPageOff = 4u; // not 8B-aligned
        check(mgr.createQueue(dev, gmc, mes, 0u, 0x9001ull, 1001u, 0x111100000ull, in0a, badCtrl, &out0a) == kIOReturnBadArgument,
              "UMQ rejects non-8B-aligned wptr page offset fail-closed");

        badCtrl = ctrl0a;
        badCtrl.wptrCpu = nullptr;
        check(mgr.createQueue(dev, gmc, mes, 0u, 0x9001ull, 1001u, 0x111100000ull, in0a, badCtrl, &out0a) == kIOReturnBadArgument,
              "UMQ rejects null CPU control pointer fail-closed");
    }

    // GART mapPage failure rolls back slot, procCtx, MQD VRAM, and partial GART mapping cleanly.
    {
        gart.failMapAfter = 1u; // wptr page succeeds, rptr page fails -> wptr page must be unmapped!
        rdna4n_umq_create_out failOut{};
        check(mgr.createQueue(dev, gmc, mes, 0u, 0x9001ull, 1001u, 0x111100000ull, in0a, ctrl0a, &failOut) == kIOReturnNoSpace &&
              mgr.activeCount() == 0u &&
              gart.mapped.empty() &&
              gmc.vram_alloc.bytes_free() == initialFreeVram,
              "partial VMID-0 GART map failure rolls back GART slot, procCtx, and MQD VRAM cleanly");
        gart.failMapAfter = 0xFFFFFFFFu;
    }

    check(mgr.createQueue(dev, gmc, mes, 0u, 0x9001ull, 1001u, 0x111100000ull, in0a, ctrl0a, &out0a) == kIOReturnSuccess,
          "session 0 creates GFX MES UMQ (subslot 0)");
    check(hw.gfxOffDisallowDepth == 0 && hw.unguardedMesCalls == 0u &&
          hw.gfxOffDisallowCalls == 1u && hw.gfxOffAllowCalls == 1u && mgr.activeCount() == 1u,
          "GFX UMQ scopes GFXOFF guard around MES_ADD_QUEUE and releases depth back to 0 while mapped");
    check(out0a.queue_id != 0u &&
          out0a.doorbell_page_index == 1u &&
          out0a.doorbell_bar2_byte_offset == 0x1000ull &&
          out0a.doorbell_in_page_offset == GARNET_UMQ_GFX_DB_PAGE_BASE &&
          out0a.doorbell_dword_offset == 0x520u &&
          out0a.map_handle == RDNA4N_MEM_UMQ_DOORBELL_PAGE,
          "session 0 GFX queue receives Page 1 inside CP_RB range (0x1000, in_page_off=0x480, dword 0x520)");
    const uint64_t expectedWptrGart0a = FakeUmqGart::kBaseMc + 0ull + ctrl0a.wptrPageOff;
    check(hw.addCalls == 1u &&
          hw.adds[0].queue_type == kMESQueueType_GFX &&
          hw.adds[0].wptr_addr == expectedWptrGart0a &&
          hw.adds[0].wptr_addr != in0a.wptr_gpu_va &&
          hw.adds[0].doorbell_offset == 0x520u &&
          hw.adds[0].page_table_base_addr == (0x111100000ull | PTEFlags::VALID) &&
          hw.adds[0].flags == 0u &&
          hw.adds[0].process_va_start == 0ull &&
          hw.adds[0].process_va_end == GARNET_UMQ_PROCESS_VA_END_PFN &&
          hw.adds[0].process_quantum == GARNET_UMQ_PROCESS_QUANTUM_US &&
          hw.adds[0].gang_quantum == GARNET_UMQ_GANG_QUANTUM_US &&
          hw.adds[0].gang_quantum <= 1000ull && // an idle queue must not hold its slot for long
          hw.adds[0].vm_context_cntl == GARNET_UMQ_VM_CONTEXT_CNTL &&
          gart.mapped.size() == 2u &&
          gart.mapped[FakeUmqGart::kBaseMc] == ctrl0a.wptrPhysPage &&
          gart.mapped[FakeUmqGart::kBaseMc + 4096ull] == ctrl0a.rptrPhysPage,
          "MES_ADD_QUEUE receives VMID-0 GART wptr_addr (never user-VMID VA) and exact Page 1 metadata");

    // Verify real non-zero GFX12 GFX MQD written into VRAM backing with shadow_base forced to 0
    // and user-VMID rptr/wptr VAs preserved in MQD fields.
    {
        const uint64_t mqdOff = hw.adds[0].mqd_addr - gmc.vram_start;
        uint32_t mqd[1024]{};
        std::memcpy(mqd, fakeBar0.data() + mqdOff, sizeof(mqd));
        check(mqd[0] == 0u && mqd[1] == 0u &&
              mqd[128] == static_cast<uint32_t>(hw.adds[0].mqd_addr & 0xFFFFFFFFull) &&
              mqd[130] == 1u &&
              mqd[136] == static_cast<uint32_t>(in0a.ring_gpu_va >> 8) &&
              mqd[139] == static_cast<uint32_t>(in0a.rptr_gpu_va & 0xFFFFFFFCull) &&
              mqd[141] == static_cast<uint32_t>(in0a.wptr_gpu_va & 0xFFFFFFFCull) &&
              mqd[143] == (0x40000000u | (0x520u << 2)) &&
              (mqd[145] & 0x00008000u) != 0u && /* CP_GFX_HQD_CNTL.RB_NON_PRIV = 1 */
              ((mqd[145] >> 8) & 0x3Fu) == GARNET_UMQ_RPTR_BLOCK_SHIFT &&
              mqd[162] == 0x100u,
              "GFX UMQ populates unprivileged GFX12 GFX MQD (RB_NON_PRIV=1, 8-dw rptr block, shadow_base=0) in VRAM");

        uint32_t directMqd[1024]{};
        garnet_umq_build_gfx12_gfx_mqd(directMqd, hw.adds[0].mqd_addr, in0a.ring_gpu_va,
                                       in0a.ring_size_bytes, in0a.rptr_gpu_va, in0a.wptr_gpu_va,
                                       0x0000123456789000ull, 0x520u);
        check(directMqd[0] == 0u && directMqd[1] == 0u,
              "GFX UMQ forces shadow_base_lo=0 and shadow_base_hi=0 even for 64-bit non-zero csa_va");
    }

    // Session 0 (SAME session!) creates Queue 1 (Compute) -> shares BAR2 Page 1 at offset 64 (dword 0x410)
    // AND shares the EXACT SAME process_context_addr while getting a distinct gang_context_addr & MQD!
    rdna4n_umq_create_in in0b{};
    in0b.abi              = GARNET_NATIVE_ABI_VERSION;
    in0b.queue_type       = RDNA4N_UMQ_TYPE_COMPUTE;
    in0b.ring_size_bytes  = 65536u;
    in0b.ring_gpu_va      = 0x21000000ull;
    in0b.rptr_gpu_va      = 0x21020000ull;
    in0b.wptr_gpu_va      = 0x21020040ull;
    in0b.eop_gpu_va       = 0x21040000ull;
    rdna4n_umq_create_out out0b{};
    check(mgr.createQueue(dev, gmc, mes, 0u, 0x9001ull, 1001u, 0x111100000ull, in0b, ctrl0b, &out0b) == kIOReturnSuccess,
          "session 0 creates second (Compute) MES UMQ in the same session");
    check(out0b.queue_id != 0u && out0b.queue_id != out0a.queue_id &&
          out0b.doorbell_page_index == 1u &&
          out0b.doorbell_bar2_byte_offset == 0x1000ull &&
          out0b.doorbell_in_page_offset == 64u &&
          out0b.doorbell_dword_offset == 0x410u &&
          out0b.map_handle == RDNA4N_MEM_UMQ_DOORBELL_PAGE,
          "session 0 second queue shares BAR2 Page 1 at offset 64 (dword 0x410)");
    const uint64_t expectedWptrGart0b = FakeUmqGart::kBaseMc + (2ull * 4096ull) + ctrl0b.wptrPageOff;
    check(hw.addCalls == 2u &&
          hw.adds[1].queue_type == kMESQueueType_COMPUTE &&
          hw.adds[1].doorbell_offset == 0x410u &&
          hw.adds[1].wptr_addr == expectedWptrGart0b &&
          hw.adds[1].process_context_addr == hw.adds[0].process_context_addr &&
          hw.adds[1].gang_context_addr != hw.adds[0].gang_context_addr &&
          hw.adds[1].mqd_addr != hw.adds[0].mqd_addr &&
          gart.mapped.size() == 4u,
          "dual queues in session 0 share one process_context_addr with distinct gang_ctx, MQD, and GART slots");
    check(mgr.lookupSessionDoorbellPage(0x9001ull, &dbOff, &dbLen) == kIOReturnSuccess &&
          dbOff == 0x1000ull && dbLen == 4096ull,
          "session 0 BAR2 lookup returns strictly [0x1000, +4096) for multi-queue session");

    // 3rd UMQ on Session 0 MUST fail closed with BUSY without leaking VRAM or GART!
    {
        const uint64_t freeBefore3rd = gmc.vram_alloc.bytes_free();
        rdna4n_umq_create_out out0c{};
        check(mgr.createQueue(dev, gmc, mes, 0u, 0x9001ull, 1001u, 0x111100000ull, in0a, ctrl0a, &out0c) == kUmqKrBusy &&
              mgr.activeCount() == 2u &&
              gmc.vram_alloc.bytes_free() == freeBefore3rd &&
              gart.mapped.size() == 4u,
              "3rd UMQ in same session rejected with BUSY and zero VRAM/GART leak");
    }

    // Verify zero-MMIO anyQueueBusy() for IdleDpmGovernor across both queues in Session 0!
    check(!mgr.anyQueueBusy(),
          "anyQueueBusy returns false when active UMQs are idle (rptr==wptr==0), enabling GFXCLK Low");
    wptr0b = 32ull; // Compute queue 1 submits 32 dwords while GFX queue 0 stays idle
    check(mgr.anyQueueBusy(),
          "anyQueueBusy returns true when any active UMQ has unconsumed dwords (rptr=0, wptr=32)");
    rptr0b = 32u; // GPU retires all 32 dwords; wptr hasn't changed since last poll
    check(!mgr.anyQueueBusy(),
          "anyQueueBusy returns false immediately once rptr catches up to wptr");
    // Completed-between-polls case: wptr and rptr both advance to 64 before next poll.
    wptr0a = 64ull;
    rptr0a = 64u;
    check(mgr.anyQueueBusy(/*consumeProgress=*/false),
          "anyQueueBusy(consumeProgress=false) peeks wptr movement without consuming it");
    check(mgr.anyQueueBusy(/*consumeProgress=*/true),
          "anyQueueBusy(consumeProgress=true) still sees movement after non-consuming peek");
    check(!mgr.anyQueueBusy(),
          "anyQueueBusy returns false on subsequent poll when wptr stops advancing");
    // Wraparound test on 64 KiB ring (16384 dwords): rptr wraps to 0, wptr monotonic 16384.
    wptr0a = 16384ull;
    rptr0a = 0u;
    check(mgr.anyQueueBusy(),
          "anyQueueBusy observes wptr advance to wrap boundary");
    check(!mgr.anyQueueBusy(),
          "anyQueueBusy returns false after wrap boundary settles (does not stick busy)");

    // Verify anyComputeQueueBusy() tracks COMPUTE UMQs independently of anyQueueBusy() and ignores GFX UMQs.
    check(mgr.anyComputeQueueBusy(),
          "anyComputeQueueBusy still sees prior Compute UMQ progress after anyQueueBusy consumed its watermark");
    check(!mgr.anyComputeQueueBusy(),
          "anyComputeQueueBusy returns false once Compute UMQ is idle and observed");
    wptr0a = 16384ull + 64ull; // Unconsumed GFX UMQ dwords + advancing GFX wptr
    check(!mgr.anyComputeQueueBusy(),
          "anyComputeQueueBusy ignores busy GFX UMQ (rptr=0, wptr=+64)");
    check(mgr.anyQueueBusy(),
          "anyQueueBusy still observes busy GFX UMQ");
    rptr0a = 64u;
    check(!mgr.anyQueueBusy(),
          "GFX UMQ settles after rptr catches up");
    wptr0b = 64ull;
    rptr0b = 64u;
    check(mgr.anyQueueBusy(),
          "anyQueueBusy observes completed Compute UMQ burst");
    check(mgr.anyComputeQueueBusy(/*consumeProgress=*/false),
          "anyComputeQueueBusy(false) peeks Compute UMQ progress independently of anyQueueBusy");
    check(mgr.anyComputeQueueBusy(/*consumeProgress=*/true),
          "anyComputeQueueBusy(true) consumes Compute UMQ progress");
    check(!mgr.anyComputeQueueBusy(),
          "anyComputeQueueBusy settles to false once Compute UMQ stops advancing");

    // anyGfxQueueBusy() sees GFX queues only, so compute progress is never reported as GFX.
    wptr0b = 128ull;
    rptr0b = 128u;
    check(!mgr.anyGfxQueueBusy(), "anyGfxQueueBusy ignores Compute UMQ progress");
    wptr0a += 8ull;
    rptr0a += 8u;
    check(mgr.anyGfxQueueBusy(), "anyGfxQueueBusy observes a completed GFX UMQ burst");
    check(!mgr.anyGfxQueueBusy(), "anyGfxQueueBusy settles once the burst was seen");
    check(mgr.anyComputeQueueBusy() && !mgr.anyComputeQueueBusy(),
          "anyComputeQueueBusy still sees the Compute UMQ progress once");
    check(mgr.anyQueueBusy() && !mgr.anyQueueBusy(), "anyQueueBusy settles after both queues moved");

    // Verify anyQueueBusyForGfxOff() tracks UMQ wptr independently of anyQueueBusy() and anyComputeQueueBusy()
    // so 250 ms IdleDPM polls never steal wptr movement from the 1000 ms GFXOFF idle check!
    check(mgr.anyQueueBusyForGfxOff(/*consumeProgress=*/false),
          "anyQueueBusyForGfxOff(false) still sees prior GFX/Compute UMQ movement after anyQueueBusy consumed its watermark");
    check(mgr.anyQueueBusyForGfxOff(/*consumeProgress=*/true),
          "anyQueueBusyForGfxOff(true) observes movement and advances its own watermark");
    check(!mgr.anyQueueBusyForGfxOff(),
          "anyQueueBusyForGfxOff settles to false once UMQs stop advancing (allowing GFXOFF entry)");
    wptr0a = 16384ull + 128ull;
    rptr0a = 128u;
    check(mgr.anyQueueBusy(),
          "IdleDPM anyQueueBusy consumes quick completed GFX UMQ burst");
    check(!mgr.anyQueueBusy(),
          "IdleDPM anyQueueBusy settles immediately after consuming burst");
    check(mgr.anyQueueBusyForGfxOff(/*consumeProgress=*/true),
          "GFXOFF anyQueueBusyForGfxOff STILL observes quick UMQ burst even after IdleDPM consumed its watermark");
    check(!mgr.anyQueueBusyForGfxOff(),
          "GFXOFF anyQueueBusyForGfxOff returns false on next quiet check");

    // Session 1 (slot 1) creates a Compute UMQ -> gets exclusive Page 2 (0x2000, offset 0, dword 0x800),
    // distinct process_context_addr from Session 0!
    {
        rdna4n_umq_create_in noEop = in0b;
        noEop.eop_gpu_va = 0ull;
        rdna4n_umq_create_out tmpOut{};
        check(mgr.createQueue(dev, gmc, mes, 1u, 0x9002ull, 1002u, 0x222200000ull, noEop, ctrl1a, &tmpOut) == kIOReturnBadArgument,
              "Compute UMQ requires non-zero 4 KiB-aligned eop_gpu_va");
    }
    rdna4n_umq_create_in in1 = in0b;
    rdna4n_umq_create_out out1{};
    check(mgr.createQueue(dev, gmc, mes, 1u, 0x9002ull, 1002u, 0x222200000ull, in1, ctrl1a, &out1) == kIOReturnSuccess,
          "session 1 creates Compute MES UMQ");
    check(out1.doorbell_page_index == 2u &&
          out1.doorbell_bar2_byte_offset == 0x2000ull &&
          out1.doorbell_in_page_offset == 0u &&
          out1.doorbell_dword_offset == 0x800u &&
          out1.doorbell_bar2_byte_offset != out0a.doorbell_bar2_byte_offset,
          "session 1 receives non-overlapping exclusive BAR2 Page 2 (0x2000, offset 0, dword 0x800)");
    check(hw.addCalls == 3u &&
          hw.adds[2].queue_type == kMESQueueType_COMPUTE &&
          hw.adds[2].doorbell_offset == 0x800u &&
          hw.adds[2].process_context_addr != hw.adds[0].process_context_addr &&
          hw.adds[2].wptr_addr == (FakeUmqGart::kBaseMc + (4ull * 4096ull) + ctrl1a.wptrPageOff) &&
          hw.adds[2].vm_context_cntl == GARNET_UMQ_VM_CONTEXT_CNTL &&
          gart.mapped.size() == 6u,
          "session 1 gets isolated process_context_addr, BAR2 Page 2, and VMID-0 GART slot");
    // Verify real GFX12 unprivileged Compute MQD (PRIV_STATE=0, KMD_QUEUE=0, non-zero EOP/ring/doorbell)!
    {
        const uint64_t mqdOff = hw.adds[2].mqd_addr - gmc.vram_start;
        uint32_t mqd[1024]{};
        std::memcpy(mqd, fakeBar0.data() + mqdOff, sizeof(mqd));
        check(mqd[0] == 0xC0310800u &&
              mqd[130] == 0u &&
              mqd[135] == 0x00000111u &&
              mqd[136] == static_cast<uint32_t>(in1.ring_gpu_va >> 8) &&
              mqd[139] == static_cast<uint32_t>(in1.rptr_gpu_va & 0xFFFFFFFCull) &&
              mqd[141] == static_cast<uint32_t>(in1.wptr_gpu_va & 0xFFFFFFF8ull) &&
              mqd[143] == (0x40000000u | (0x800u << 2)) &&
              (mqd[145] & (3u << 30)) == 0u && /* PRIV_STATE=0, KMD_QUEUE=0 */
              ((mqd[145] >> 8) & 0x3Fu) == GARNET_UMQ_RPTR_BLOCK_SHIFT &&
              mqd[165] == static_cast<uint32_t>(in1.eop_gpu_va >> 8) &&
              mqd[167] != 0u && mqd[184] == (1u << 15),
              "Compute UMQ populates unprivileged GFX12 Compute MQD with 8-dw rptr block and ring/rptr/wptr/eop/doorbell");
    }

    // Multi-queue BO/VA pin-array protection: destroying queue 0 leaves queue 1's pins protecting its VAs!
    {
        GarnetUmqVaPinSet pinArr[GARNET_UMQ_MAX_QUEUES_PER_SESSION]{};
        check(!garnet_umq_pin_array_any_active(pinArr, GARNET_UMQ_MAX_QUEUES_PER_SESSION),
              "empty pin array reports inactive");
        pinArr[0].active = true;
        pinArr[0].queue_id = out0a.queue_id;
        pinArr[0].count = 3u;
        pinArr[0].bo_handles[0] = 1u; pinArr[0].va_starts[0] = in0a.ring_gpu_va; pinArr[0].va_sizes[0] = in0a.ring_size_bytes;
        pinArr[0].bo_handles[1] = 2u; pinArr[0].va_starts[1] = in0a.rptr_gpu_va; pinArr[0].va_sizes[1] = 8ull;
        pinArr[0].bo_handles[2] = 2u; pinArr[0].va_starts[2] = in0a.wptr_gpu_va; pinArr[0].va_sizes[2] = 8ull;
        pinArr[1].active = true;
        pinArr[1].queue_id = out0b.queue_id;
        pinArr[1].count = 4u;
        pinArr[1].bo_handles[0] = 3u; pinArr[1].va_starts[0] = in0b.ring_gpu_va; pinArr[1].va_sizes[0] = in0b.ring_size_bytes;
        pinArr[1].bo_handles[1] = 2u; pinArr[1].va_starts[1] = in0b.rptr_gpu_va; pinArr[1].va_sizes[1] = 8ull;
        pinArr[1].bo_handles[2] = 2u; pinArr[1].va_starts[2] = in0b.wptr_gpu_va; pinArr[1].va_sizes[2] = 8ull;
        pinArr[1].bo_handles[3] = 4u; pinArr[1].va_starts[3] = in0b.eop_gpu_va;  pinArr[1].va_sizes[3] = 4096ull;
        check(garnet_umq_pin_array_any_active(pinArr, GARNET_UMQ_MAX_QUEUES_PER_SESSION) &&
              garnet_umq_pin_array_overlaps_range(pinArr, GARNET_UMQ_MAX_QUEUES_PER_SESSION, in0a.ring_gpu_va + 4096ull, 4096ull) &&
              garnet_umq_pin_array_overlaps_range(pinArr, GARNET_UMQ_MAX_QUEUES_PER_SESSION, in0b.eop_gpu_va, 4096ull) &&
              !garnet_umq_pin_array_overlaps_range(pinArr, GARNET_UMQ_MAX_QUEUES_PER_SESSION, 0x30000000ull, 65536ull),
              "multi-queue pin array protects ring/rptr/wptr/eop across all active queues");
        pinArr[0] = GarnetUmqVaPinSet{};
        check(garnet_umq_pin_array_any_active(pinArr, GARNET_UMQ_MAX_QUEUES_PER_SESSION) &&
              !garnet_umq_pin_array_overlaps_range(pinArr, GARNET_UMQ_MAX_QUEUES_PER_SESSION, in0a.ring_gpu_va, 4096ull) &&
              garnet_umq_pin_array_overlaps_range(pinArr, GARNET_UMQ_MAX_QUEUES_PER_SESSION, in0b.ring_gpu_va, 4096ull),
              "releasing queue 0 pin slot preserves queue 1 pin protection");
    }

    // Cross-session destroy MUST fail!
    check(mgr.destroyQueue(dev, gmc, mes, 0x9002ull, out0a.queue_id) == kIOReturnNotFound,
          "session 1 cannot destroy session 0's UMQ");

    // Destroying Queue 0 of Session 0 keeps shared procCtx alive, keeps Page 1 lookup valid,
    // unmaps ONLY Queue 0's GART pages, and passes exact gang_context_addr to MES_REMOVE_QUEUE!
    const uint64_t kUnitVram = VRAMBumpAllocator::kMinAlign;
    const uint64_t expectedGang0a = hw.adds[0].gang_context_addr;
    const uint64_t freeBeforeDestroy0a = gmc.vram_alloc.bytes_free();
    check(mgr.destroyQueue(dev, gmc, mes, 0x9001ull, out0a.queue_id) == kIOReturnSuccess &&
          mgr.activeCount() == 2u &&
          hw.removes.back().doorbellOffset == 0x520u &&
          hw.removes.back().gangContextAddr == expectedGang0a &&
          gart.mapped.size() == 4u &&
          gart.mapped.count(FakeUmqGart::kBaseMc) == 0u &&
          (gmc.vram_alloc.bytes_free() - freeBeforeDestroy0a) == kUnitVram &&
          mgr.lookupSessionDoorbellPage(0x9001ull, &dbOff, &dbLen) == kIOReturnSuccess &&
          dbOff == 0x1000ull,
          "destroying 1st of 2 session queues frees 1 VRAM chunk (MQD+gang), unmaps its GART pages, and retains shared procCtx + BAR2 page");

    // Re-creating Queue 0 (GFX) in Session 0 reuses freed subslot 0 (in_page_off=0x480, dword 0x520) and same procCtx!
    check(mgr.createQueue(dev, gmc, mes, 0u, 0x9001ull, 1001u, 0x111100000ull, in0a, ctrl0a, &out0a) == kIOReturnSuccess &&
          out0a.doorbell_in_page_offset == GARNET_UMQ_GFX_DB_PAGE_BASE &&
          out0a.doorbell_dword_offset == 0x520u &&
          hw.adds.back().process_context_addr == hw.adds[1].process_context_addr &&
          gart.mapped.size() == 6u,
          "re-creating UMQ in session 0 reuses freed subslot 0 and existing shared process_context_addr");

    // Bad ring size / kernel-half VA rejected fail-closed.
    {
        rdna4n_umq_create_in badIn = in0a;
        badIn.ring_size_bytes = 12345u;
        rdna4n_umq_create_out badOut{};
        check(mgr.createQueue(dev, gmc, mes, 2u, 0x9003ull, 1003u, 0x333300000ull, badIn, ctrl0a, &badOut) == kIOReturnBadArgument,
              "UMQ rejects non-power-of-two ring size");
        badIn = in0a;
        badIn.ring_gpu_va = 0xFFFF800000000000ull;
        check(mgr.createQueue(dev, gmc, mes, 2u, 0x9003ull, 1003u, 0x333300000ull, badIn, ctrl0a, &badOut) == kIOReturnBadArgument,
              "UMQ rejects non-canonical kernel-half ring VA");
    }

    // S3 quiesce & resume across 3 active queues (2 in Session 0 + 1 in Session 1):
    // advance queue 0a's quiescent host wptr/rptr before S3 so s3Resume must sync MQD rptr/wptr
    // instead of resetting to 0 (which would re-execute stale ring commands [0..wptr) on resume).
    wptr0a = 0x100000240ull;
    rptr0a = static_cast<uint32_t>(wptr0a & ((in0a.ring_size_bytes >> 2) - 1u));
    wptr1a = 0x200000180ull;
    rptr1a = static_cast<uint32_t>(wptr1a & ((in1.ring_size_bytes >> 2) - 1u));
    const uint32_t addsBeforeS3 = hw.addCalls;
    const uint32_t remsBeforeS3 = hw.removeCalls;
    mgr.s3Quiesce(dev, mes);
    check(hw.removeCalls == remsBeforeS3 + 3u &&
          hw.gfxOffDisallowDepth == 0 && hw.unguardedMesCalls == 0u &&
          !mgr.anyQueueBusy() && !mgr.anyQueueBusyForGfxOff() &&
          mgr.lookupSessionDoorbellPage(0x9001ull, &dbOff, &dbLen) != kIOReturnSuccess,
          "s3Quiesce guards MES_REMOVE_QUEUE, unmaps all 3 active UMQs, leaves GFXOFF depth=0, and blocks BAR2 lookup");
    std::memset(fakeBar0.data(), 0, fakeBar0.size());
    gart.mapped.clear(); // Simulate GART wipe across S3
    mgr.s3Resume(dev, gmc, mes);
    check(hw.addCalls == addsBeforeS3 + 3u &&
          hw.gfxOffDisallowDepth == 0 && hw.unguardedMesCalls == 0u &&
          gart.mapped.size() == 6u &&
          mgr.lookupSessionDoorbellPage(0x9001ull, &dbOff, &dbLen) == kIOReturnSuccess &&
          mgr.lookupSessionDoorbellPage(0x9002ull, &dbOff, &dbLen) == kIOReturnSuccess,
          "s3Resume remaps VMID-0 GART pages, guards MES_ADD_QUEUE, leaves GFXOFF depth=0 while mapped, and restores BAR2 lookup");
    {
        const uint64_t mqdOff = hw.adds[addsBeforeS3].mqd_addr - gmc.vram_start;
        uint32_t mqdActive = 0u, mqdRptr = 0u, mqdOffset = 0u, mqdCsmd = 0u, mqdWptrLo = 0u, mqdWptrHi = 0u;
        std::memcpy(&mqdActive, fakeBar0.data() + mqdOff + 130u * 4u, sizeof(mqdActive));
        std::memcpy(&mqdRptr,   fakeBar0.data() + mqdOff + 138u * 4u, sizeof(mqdRptr));
        std::memcpy(&mqdOffset, fakeBar0.data() + mqdOff + 144u * 4u, sizeof(mqdOffset));
        std::memcpy(&mqdCsmd,   fakeBar0.data() + mqdOff + 148u * 4u, sizeof(mqdCsmd));
        std::memcpy(&mqdWptrLo, fakeBar0.data() + mqdOff + 149u * 4u, sizeof(mqdWptrLo));
        std::memcpy(&mqdWptrHi, fakeBar0.data() + mqdOff + 150u * 4u, sizeof(mqdWptrHi));
        const uint64_t mqdWptr = (static_cast<uint64_t>(mqdWptrHi) << 32) | mqdWptrLo;
        check(mqdActive == 1u && mqdRptr == 0u && mqdOffset == rptr0a && mqdCsmd == rptr0a && mqdWptr == wptr0a,
              "s3Resume repopulates wiped GFX MQD VRAM and syncs offset/csmd_rptr/wptr (rptr=0) to quiescent pre-S3 host wptr");

        uint32_t mqdPage[1024]{};
        std::memcpy(mqdPage, fakeBar0.data() + mqdOff, sizeof(mqdPage));
        check(garnet_umq_saved_mqd_valid(mqdPage, hw.adds[addsBeforeS3].mqd_addr) &&
              !garnet_umq_saved_mqd_valid(mqdPage, hw.adds[addsBeforeS3].mqd_addr + 0x1000ull),
              "garnet_umq_saved_mqd_valid verifies MQD base address match");

        // Hardware-saved GFX MQD across D3cold may carry active=0 and stale pre-S3 VMID in dw[131]:
        // garnet_umq_sanitize_saved_mqd must reset vmid=0 and active=1 (GFX) / active=0 (Compute)
        // while preserving saved ring/rptr/wptr/offset/csmd_rptr/doorbell fields.
        uint32_t gfxSaved[1024]{};
        std::memcpy(gfxSaved, mqdPage, sizeof(gfxSaved));
        gfxSaved[130] = 0u;  // stale inactive written back by MES_REMOVE_QUEUE
        gfxSaved[131] = 7u;  // stale pre-S3 VMID
        garnet_umq_sanitize_saved_mqd(gfxSaved, RDNA4N_UMQ_TYPE_GFX);
        check(gfxSaved[130] == 1u && gfxSaved[131] == 0u &&
              gfxSaved[128] == mqdPage[128] && gfxSaved[129] == mqdPage[129] &&
              gfxSaved[143] == mqdPage[143] && gfxSaved[144] == rptr0a &&
              gfxSaved[148] == rptr0a && gfxSaved[149] == mqdWptrLo && gfxSaved[150] == mqdWptrHi,
              "garnet_umq_sanitize_saved_mqd restores GFX active=1, clears stale vmid=0, and preserves ptrs/doorbell");

        uint32_t compSaved[1024]{};
        std::memcpy(compSaved, fakeBar0.data() + (hw.adds[addsBeforeS3 + 2u].mqd_addr - gmc.vram_start), sizeof(compSaved));
        compSaved[130] = 1u;  // stale active
        compSaved[131] = 5u;  // stale pre-S3 VMID
        garnet_umq_sanitize_saved_mqd(compSaved, RDNA4N_UMQ_TYPE_COMPUTE);
        check(compSaved[130] == 0u && compSaved[131] == 0u &&
              compSaved[138] == rptr1a,
              "garnet_umq_sanitize_saved_mqd clears Compute active=0 and stale vmid=0 while preserving pq_rptr");

        check(!garnet_umq_s3_needs_doorbell(wptr0a, wptr0a, rptr0a, in0a.ring_size_bytes) &&
              garnet_umq_s3_needs_doorbell(wptr0a + 8ull, wptr0a, rptr0a, in0a.ring_size_bytes) &&
              garnet_umq_s3_needs_doorbell(wptr0a, wptr0a, (rptr0a - 8u) & ((in0a.ring_size_bytes >> 2) - 1u), in0a.ring_size_bytes),
              "garnet_umq_s3_needs_doorbell rings when wptr advanced or unconsumed ring dwords remain");

        const uint64_t cmqdOff = hw.adds[addsBeforeS3 + 2u].mqd_addr - gmc.vram_start;
        uint32_t cRptr = 0u, cWptrLo = 0u, cWptrHi = 0u;
        std::memcpy(&cRptr,   fakeBar0.data() + cmqdOff + 138u * 4u, sizeof(cRptr));
        std::memcpy(&cWptrLo, fakeBar0.data() + cmqdOff + 182u * 4u, sizeof(cWptrLo));
        std::memcpy(&cWptrHi, fakeBar0.data() + cmqdOff + 183u * 4u, sizeof(cWptrHi));
        const uint64_t cWptr = (static_cast<uint64_t>(cWptrHi) << 32) | cWptrLo;
        check(cRptr == rptr1a && cWptr == wptr1a,
              "s3Resume repopulates wiped Compute MQD VRAM and syncs pq_rptr/pq_wptr to quiescent pre-S3 host wptr");
    }

    // A refused re-add on resume releases ALL slots, GART mappings, MQD+gang, and shared procCtx back to initialFreeVram!
    mgr.s3Quiesce(dev, mes);
    hw.nextAddRc = kIOReturnError;
    mgr.s3Resume(dev, gmc, mes);
    hw.nextAddRc = kIOReturnSuccess;
    check(mgr.activeCount() == 0u && hw.gfxOffDisallowDepth == 0 &&
          gart.mapped.empty() &&
          gmc.vram_alloc.bytes_free() == initialFreeVram,
          "refused s3Resume releases stale UMQ slots, GART mappings, GFXOFF holds, and all VRAM (including shared procCtx)");

    // Failed GFXOFF disallow refuses UMQ creation fail-closed without calling MES_ADD_QUEUE or leaking GART/VRAM.
    {
        const uint32_t addsBeforeFail = hw.addCalls;
        hw.nextGfxOffRc = kIOReturnNotReady;
        rdna4n_umq_create_out gfxFailOut{};
        check(mgr.createQueue(dev, gmc, mes, 0u, 0x9001ull, 1001u, 0x111100000ull, in0a, ctrl0a, &gfxFailOut) == kIOReturnNotReady &&
              hw.addCalls == addsBeforeFail &&
              hw.gfxOffDisallowDepth == 0 &&
              mgr.activeCount() == 0u &&
              gart.mapped.empty() &&
              gmc.vram_alloc.bytes_free() == initialFreeVram,
              "UMQ creation fails closed if GFXOFF cannot be disallowed");
        hw.nextGfxOffRc = kIOReturnSuccess;
    }

    // Re-create 2 queues in Session 0 (clean close) and 2 queues in Session 1 (partial MES_REMOVE_QUEUE failure!).
    rdna4n_umq_create_out out1b{};
    check(mgr.createQueue(dev, gmc, mes, 0u, 0x9001ull, 1001u, 0x111100000ull, in0a, ctrl0a, &out0a) == kIOReturnSuccess &&
          mgr.createQueue(dev, gmc, mes, 0u, 0x9001ull, 1001u, 0x111100000ull, in0b, ctrl0b, &out0b) == kIOReturnSuccess &&
          mgr.createQueue(dev, gmc, mes, 1u, 0x9002ull, 1002u, 0x222200000ull, in0a, ctrl1a, &out1) == kIOReturnSuccess &&
          mgr.createQueue(dev, gmc, mes, 1u, 0x9002ull, 1002u, 0x222200000ull, in1, ctrl1a, &out1b) == kIOReturnSuccess &&
          hw.gfxOffDisallowDepth == 0 && hw.unguardedMesCalls == 0u &&
          mgr.activeCount() == 4u && gart.mapped.size() == 8u,
          "two dual-queue sessions create cleanly with GFXOFF depth=0 and zero unguarded MES calls");

    // Clean releaseSession on dual-queue Session 0 removes BOTH queues, frees both MQD+gang AND shared procCtx (3 VRAM chunks total)!
    const uint64_t freeBeforeClose0 = gmc.vram_alloc.bytes_free();
    const uint32_t remsBeforeClose0 = hw.removeCalls;
    check(mgr.releaseSession(dev, gmc, mes, 0x9001ull) == true,
          "clean multi-queue releaseSession returns true (no mustLeak)");
    check(hw.gfxOffDisallowDepth == 0 && hw.unguardedMesCalls == 0u && mgr.activeCount() == 2u &&
          hw.removeCalls == remsBeforeClose0 + 2u &&
          gart.mapped.size() == 4u &&
          (gmc.vram_alloc.bytes_free() - freeBeforeClose0) == (3ull * kUnitVram),
          "clean multi-queue releaseSession removes both queues under scoped GFXOFF guard, unmaps 4 GART pages, and frees 2xMQD+gang + shared procCtx");
    check(mgr.lookupSessionDoorbellPage(0x9001ull, &dbOff, &dbLen) != kIOReturnSuccess &&
          mgr.lookupSessionDoorbellPage(0x9002ull, &dbOff, &dbLen) == kIOReturnSuccess &&
          dbOff == 0x2000ull,
          "session 0 BAR2 mapping revoked while session 1 remains completely unaffected");

    // Partial-failure releaseSession on dual-queue Session 1: 1st remove succeeds, 2nd fails ->
    // returns false (mustLeak=true), frees 1st queue's MQD+gang, and RETAINS 2nd queue's MQD+gang + shared procCtx + 2 GART pages!
    const uint64_t freeBeforePartialLeak = gmc.vram_alloc.bytes_free();
    hw.failRemoveAfter = 1u;
    check(mgr.releaseSession(dev, gmc, mes, 0x9002ull) == false &&
          mgr.activeCount() == 0u &&
          hw.gfxOffDisallowDepth == 0 &&
          (gmc.vram_alloc.bytes_free() - freeBeforePartialLeak) == kUnitVram &&
          gart.mapped.size() == 2u,
          "partial MES_REMOVE_QUEUE failure returns false (mustLeak=true) and retains failed queue MQD, GART, and shared procCtx");
    hw.failRemoveAfter = 0xFFFFFFFFu;

    // Failed explicit destroyQueue() MUST poison session so subsequent releaseSession() STILL returns false (mustLeak=true),
    // AND permanently tombstone leaked slots/BAR2 pages (slots 1 and 2) while keeping unaffected slots usable!
    {
        rdna4n_umq_create_out leakOut{};
        check(mgr.createQueue(dev, gmc, mes, 2u, 0x9003ull, 1003u, 0x333300000ull, in0a, ctrl0a, &leakOut) == kIOReturnSuccess &&
              mgr.hasQueue(0x9003ull, leakOut.queue_id) &&
              !mgr.sessionHasLeakedQueue(0x9003ull),
              "session 2 creates UMQ and hasQueue=true / sessionHasLeakedQueue=false");
        const uint64_t freeBeforeFailDestroy = gmc.vram_alloc.bytes_free();
        hw.nextRemoveRc = kIOReturnTimeout;
        check(mgr.destroyQueue(dev, gmc, mes, 0x9003ull, leakOut.queue_id) == kIOReturnTimeout &&
              !mgr.hasQueue(0x9003ull, leakOut.queue_id) &&
              mgr.sessionHasLeakedQueue(0x9003ull) &&
              gmc.vram_alloc.bytes_free() == freeBeforeFailDestroy,
              "failed destroyQueue retains MQD+gang and procCtx VRAM and marks sessionHasLeakedQueue=true");
        hw.nextRemoveRc = kIOReturnSuccess;
        check(mgr.releaseSession(dev, gmc, mes, 0x9003ull) == false &&
              !mgr.sessionHasLeakedQueue(0x9003ull),
              "releaseSession after failed destroyQueue still returns false so n1c_close sets mustLeak=true");
        check(mgr.releaseSession(dev, gmc, mes, 0x9003ull) == true,
              "leaked session token clears cleanly after releaseSession consumes it");

        // Permanently tombstoned slots (slot 1 from partial releaseSession leak; slot 2 from failed destroyQueue)
        // MUST refuse reuse by BOTH the old session and any brand-new session reusing those slots!
        const size_t gartBeforeTombstoneRetry = gart.mapped.size();
        rdna4n_umq_create_out tombOut{};
        check(mgr.createQueue(dev, gmc, mes, 1u, 0x9002ull, 1002u, 0x222200000ull, in0a, ctrl1a, &tombOut) == kUmqKrAborted &&
              mgr.createQueue(dev, gmc, mes, 1u, 0x9099ull, 1099u, 0x999900000ull, in0a, ctrl1a, &tombOut) == kUmqKrAborted &&
              mgr.createQueue(dev, gmc, mes, 2u, 0x9098ull, 1098u, 0x888800000ull, in0a, ctrl0a, &tombOut) == kUmqKrAborted &&
              gart.mapped.size() == gartBeforeTombstoneRetry,
              "tombstoned slots 1 and 2 permanently refuse reuse (preserving leaked GART PTEs and BAR2 pages)");
        check(mgr.sessionSlotTombstoned(1u) && mgr.sessionSlotTombstoned(2u) &&
              !mgr.sessionSlotTombstoned(3u) && !mgr.sessionSlotTombstoned(GARNET_UMQ_MAX_SESSIONS),
              "the session allocator can see which slots lost their user queue");
    }

    // Per-session 16-bit PASID helper + PASID lookup + async fault-isolation preserveLeakRecord semantics.
    {
        const uint16_t pZeroGen = garnet_umq_session_pasid(0u, 0u);
        const uint16_t pBigIdA  = garnet_umq_session_pasid(5u, 70001u);
        const uint16_t pBigIdB  = garnet_umq_session_pasid(6u, 70001u);
        const uint16_t pSlot64  = garnet_umq_session_pasid(64u, 70001u);
        const uint16_t pSlot255 = garnet_umq_session_pasid(255u, 70001u);
        check(pZeroGen != 0u && pBigIdA != 0u && pBigIdB != 0u && pBigIdA != pBigIdB &&
              pSlot64 != pSlot255 && pSlot255 != pBigIdA &&
              garnet_umq_pasid_slot(pBigIdA) == 5u && garnet_umq_pasid_slot(pBigIdB) == 6u &&
              garnet_umq_pasid_slot(pSlot64) == 64u && garnet_umq_pasid_slot(pSlot255) == 255u,
              "garnet_umq_session_pasid produces unique non-zero 16-bit PASIDs across all 256 session slots");

        // Slot 255 (highest of 256 sessions) maps BAR2 Page 256 (0x100000) cleanly on 2 MiB BAR2
        // and resolves via findSessionByPasid both while active and after clean eviction.
        rdna4n_umq_create_out highOut{};
        const uint16_t pasid255 = garnet_umq_session_pasid(255u, 2550u);
        uint32_t hiSlot = 0xFFFFFFFFu;
        uint64_t hiTok  = 0ull;
        bool hiEvicted  = false;
        check(mgr.createQueue(dev, gmc, mes, 255u, 0x9255ull, pasid255, 0x255000000ull, in0a, ctrl0a, &highOut) == kIOReturnSuccess &&
              highOut.doorbell_page_index == 256u &&
              highOut.doorbell_bar2_byte_offset == 0x100000ull &&
              mgr.findSessionByPasid(pasid255, &hiSlot, &hiTok, &hiEvicted) &&
              hiSlot == 255u && hiTok == 0x9255ull && !hiEvicted &&
              mgr.releaseSession(dev, gmc, mes, 0x9255ull) == true &&
              mgr.findSessionByPasid(pasid255, &hiSlot, &hiTok, &hiEvicted) &&
              hiSlot == 255u && hiEvicted,
              "UMQ supports slot 255 (256th session) BAR2 Page 256 and PASID resolution");

        // Clean async fault eviction on slot 5: evictedPasid_ absorbs stale IH burst packets and clears on slot reuse.
        rdna4n_umq_create_out cleanOut{};
        const uint16_t pasid5 = garnet_umq_session_pasid(5u, 55u);
        check(mgr.createQueue(dev, gmc, mes, 5u, 0x9005ull, pasid5, 0x555500000ull, in0a, ctrl0a, &cleanOut) == kIOReturnSuccess &&
              hw.adds.back().process_id == pasid5,
              "UMQ records 16-bit session PASID on MES_ADD_QUEUE");

        uint32_t foundSlot = 0xFFFFFFFFu;
        uint64_t foundTok  = 0ull;
        bool evicted = true;
        check(mgr.findSessionByPasid(pasid5, &foundSlot, &foundTok, &evicted) &&
              foundSlot == 5u && foundTok == 0x9005ull && !evicted &&
              !mgr.findSessionByPasid(0u, &foundSlot, &foundTok, &evicted),
              "findSessionByPasid resolves active UMQ owner and rejects PASID 0");

        // Clean async fault eviction with resetBeforeRemove=true: calls MES_RESET_QUEUE first,
        // then an ordinary MES_REMOVE_QUEUE on any firmware. remove_after_reset is only for a queue on the
        // firmware's own hung list; for any other the firmware refuses it and then faults at address 0.
        mes.sched_version = kMES_RemoveAfterResetMinVersion;
        const uint32_t resetsBefore = hw.resetCalls;
        check(mgr.releaseSession(dev, gmc, mes, 0x9005ull, /*forceLeak=*/false,
                                 /*preserveLeakRecord=*/true, /*resetBeforeRemove=*/true) == true &&
              !mgr.sessionHasLeakedQueue(0x9005ull) &&
              hw.resetCalls == resetsBefore + 1u &&
              !hw.removes.empty() && hw.removes.back().flags == 0u,
              "clean async fault eviction resets UMQ before an ordinary remove and leaves no leak record");
        mes.sched_version = 0u;
        check(mgr.findSessionByPasid(pasid5, &foundSlot, &foundTok, &evicted) &&
              foundSlot == 5u && evicted,
              "findSessionByPasid identifies stale IH burst packets for already-evicted PASID");

        // Reusing slot 5 with a new dual-queue session clears evictedPasid_ for old pasid5.
        // Destroying 1st of 2 queues keeps pasid5New active; destroying last queue arms evictedPasid_.
        rdna4n_umq_create_out cleanOutB{};
        const uint16_t pasid5New = garnet_umq_session_pasid(5u, 56u);
        check(mgr.createQueue(dev, gmc, mes, 5u, 0x9056ull, pasid5New, 0x555600000ull, in0a, ctrl0a, &cleanOut) == kIOReturnSuccess &&
              mgr.createQueue(dev, gmc, mes, 5u, 0x9056ull, pasid5New, 0x555600000ull, in0b, ctrl0b, &cleanOutB) == kIOReturnSuccess &&
              !mgr.findSessionByPasid(pasid5, &foundSlot, &foundTok, &evicted) &&
              mgr.findSessionByPasid(pasid5New, &foundSlot, &foundTok, &evicted) &&
              foundSlot == 5u && foundTok == 0x9056ull && !evicted,
              "new dual-queue session on slot 5 clears prior evictedPasid_ and binds new PASID");
        check(mgr.destroyQueue(dev, gmc, mes, 0x9056ull, cleanOut.queue_id) == kIOReturnSuccess &&
              mgr.findSessionByPasid(pasid5New, &foundSlot, &foundTok, &evicted) &&
              foundSlot == 5u && foundTok == 0x9056ull && !evicted,
              "destroying 1st of 2 queues keeps PASID active (not marked evicted)");
        check(mgr.destroyQueue(dev, gmc, mes, 0x9056ull, cleanOutB.queue_id) == kIOReturnSuccess &&
              mgr.findSessionByPasid(pasid5New, &foundSlot, &foundTok, &evicted) &&
              foundSlot == 5u && evicted,
              "destroying last queue of session arms evictedPasid_ to absorb draining IH faults");

        // Normal n1c_close releaseSession (preserveLeakRecord=false) ALSO arms evictedPasid_ on clean removal.
        const uint16_t pasid5Close = garnet_umq_session_pasid(5u, 57u);
        check(mgr.createQueue(dev, gmc, mes, 5u, 0x9057ull, pasid5Close, 0x555700000ull, in0a, ctrl0a, &cleanOut) == kIOReturnSuccess &&
              mgr.releaseSession(dev, gmc, mes, 0x9057ull) == true &&
              mgr.findSessionByPasid(pasid5Close, &foundSlot, &foundTok, &evicted) &&
              foundSlot == 5u && evicted,
              "clean n1c_close releaseSession arms evictedPasid_ to absorb draining IH faults");

        // Failed async fault eviction on slot 6: preserveLeakRecord=true retains leakedSessionToken_ for n1c_close()
        // and MUST NOT arm evictedPasid_ because MES_REMOVE_QUEUE failed (queue still mapped in hardware).
        rdna4n_umq_create_out leakIsoOut{};
        const uint16_t pasid6 = garnet_umq_session_pasid(6u, 66u);
        check(mgr.createQueue(dev, gmc, mes, 6u, 0x9006ull, pasid6, 0x666600000ull, in0a, ctrl0a, &leakIsoOut) == kIOReturnSuccess,
              "slot 6 UMQ creates cleanly for failed eviction test");
        hw.nextRemoveRc = kIOReturnTimeout;
        check(mgr.releaseSession(dev, gmc, mes, 0x9006ull, /*forceLeak=*/false, /*preserveLeakRecord=*/true) == false &&
              mgr.sessionHasLeakedQueue(0x9006ull),
              "failed async fault eviction with preserveLeakRecord=true retains leak record for n1c_close");
        hw.nextRemoveRc = kIOReturnSuccess;
        check(!mgr.findSessionByPasid(pasid6, &foundSlot, &foundTok, &evicted),
              "failed MES_REMOVE_QUEUE does NOT arm evictedPasid_ (fail-closed on un-removed queue)");
        check(mgr.releaseSession(dev, gmc, mes, 0x9006ull) == false &&
              !mgr.sessionHasLeakedQueue(0x9006ull),
              "subsequent n1c_close releaseSession still observes mustLeak=true and clears leak record");

        // Failed MES_RESET_QUEUE during resetBeforeRemove=true on slot 7 MUST fail closed:
        // skip MES_REMOVE_QUEUE, retain leak record for n1c_close, and NOT arm evictedPasid_.
        rdna4n_umq_create_out resetFailOut{};
        const uint16_t pasid7 = garnet_umq_session_pasid(7u, 77u);
        check(mgr.createQueue(dev, gmc, mes, 7u, 0x9007ull, pasid7, 0x777700000ull, in0a, ctrl0a, &resetFailOut) == kIOReturnSuccess,
              "slot 7 UMQ creates cleanly for reset-timeout eviction test");
        const uint32_t remBeforeResetFail = hw.removeCalls;
        hw.nextResetRc = kIOReturnTimeout;
        check(mgr.releaseSession(dev, gmc, mes, 0x9007ull, /*forceLeak=*/false,
                                 /*preserveLeakRecord=*/true, /*resetBeforeRemove=*/true) == false &&
              hw.removeCalls == remBeforeResetFail &&
              mgr.sessionHasLeakedQueue(0x9007ull) &&
              !mgr.findSessionByPasid(pasid7, &foundSlot, &foundTok, &evicted),
              "failed MES_RESET_QUEUE skips remove, preserves leak record, and does not arm evictedPasid_");
        hw.nextResetRc = kIOReturnSuccess;

        // Drain-timeout fallback on normal releaseSession (resetBeforeRemove=false):
        // stuck ring (rptr=0, wptr=64) triggers MES_RESET_QUEUE + MES_REMOVE_QUEUE
        // and recovers cleanly without leaking the slot.
        uint32_t stuckRptr = 0u;
        uint64_t stuckWptr = 64ull;
        UmqControlBacking stuckCtrl = ctrl0a;
        stuckCtrl.rptrCpu = &stuckRptr;
        stuckCtrl.wptrCpu = &stuckWptr;
        rdna4n_umq_create_out stuckOut{};
        const uint16_t pasid8 = garnet_umq_session_pasid(8u, 88u);
        mes.sched_version = kMES_RemoveAfterResetMinVersion;
        const uint32_t resetsBeforeStuck = hw.resetCalls;
        check(mgr.createQueue(dev, gmc, mes, 8u, 0x9008ull, pasid8, 0x888800000ull, in0a, stuckCtrl, &stuckOut) == kIOReturnSuccess &&
              mgr.releaseSession(dev, gmc, mes, 0x9008ull, /*forceLeak=*/false,
                                 /*preserveLeakRecord=*/false, /*resetBeforeRemove=*/false) == true &&
              hw.resetCalls == resetsBeforeStuck + 1u &&
              !hw.removes.empty() && hw.removes.back().flags == 0u &&
              !mgr.sessionHasLeakedQueue(0x9008ull),
              "undrained UMQ falls back to MES_RESET_QUEUE + MES_REMOVE_QUEUE and recovers cleanly");

        // One ordinary remove follows a reset, also a refused one: the firmware refuses to reset a queue
        // that is not hung. A queue refused there too stays leaked, as does one after a timeout.
        struct { kern_return_t reset; kern_return_t remove; bool clean; uint32_t removes; }
        const refusals[] = {
            { kIOReturnError,   kIOReturnSuccess, true,  1u },
            { kIOReturnSuccess, kIOReturnSuccess, true,  1u },
            { kIOReturnSuccess, kIOReturnError,   false, 1u },
            { kIOReturnError,   kIOReturnTimeout, false, 1u },
            { kIOReturnSuccess, kIOReturnTimeout, false, 1u },
            { kIOReturnTimeout, kIOReturnSuccess, false, 0u },
        };
        for (const bool faulted : { false, true }) {
            uint32_t slot = faulted ? 30u : 20u;
            for (const auto &r : refusals) {
                const uint64_t tok = 0xA000ull + slot;
                check(mgr.createQueue(dev, gmc, mes, slot, tok, garnet_umq_session_pasid(slot, 1u),
                                      0x1000000000ull + slot * 0x10000000ull, in0a, stuckCtrl, &stuckOut) ==
                          kIOReturnSuccess, "queue for refused-teardown case creates cleanly");
                hw.nextResetRc  = r.reset;
                hw.nextRemoveRc = r.remove;
                const uint32_t removesBefore = hw.removeCalls;
                const bool clean = mgr.releaseSession(dev, gmc, mes, tok, /*forceLeak=*/false,
                                                      /*preserveLeakRecord=*/true, faulted);
                check(clean == r.clean && mgr.sessionHasLeakedQueue(tok) == !r.clean &&
                          hw.removeCalls == removesBefore + r.removes &&
                          (!r.clean || hw.removes.back().flags == 0u),
                      "one ordinary remove follows a reset or its refusal, none follows a timeout");
                hw.nextResetRc = hw.nextRemoveRc = kIOReturnSuccess;
                if (!r.clean) (void)mgr.releaseSession(dev, gmc, mes, tok);
                ++slot;
            }
        }
        mes.sched_version = 0u;
        check(mgr.releaseSession(dev, gmc, mes, 0x9007ull) == false &&
              !mgr.sessionHasLeakedQueue(0x9007ull),
              "n1c_close releaseSession after failed MES_RESET_QUEUE observes mustLeak=true and clears leak record");
    }

    // Unaffected slot 3 & slot 4 remain usable AND survive concurrent s3Resume vs createQueue & releaseSession!
    {
        rdna4n_umq_create_out out3{};
        check(mgr.createQueue(dev, gmc, mes, 3u, 0x9004ull, 1004u, 0x444400000ull, in0a, ctrl0a, &out3) == kIOReturnSuccess &&
              out3.doorbell_page_index == 4u &&
              mgr.hasQueue(0x9004ull, out3.queue_id),
              "unaffected slot 3 remains fully usable after tombstoning slots 1 and 2");

        // Pause s3Resume inside callAddQueue while concurrent threads invoke createQueue(slot 4)
        // and releaseSession(slot 3): opLock_ must serialize both without corrupting s3Resume,
        // and table_.s3_quiesced must stay true throughout the resume loop!
        mgr.s3Quiesce(dev, mes);
        struct ResumeBarrier {
            std::mutex mtx;
            std::condition_variable cv;
            bool inAdd { false };
            bool go    { false };
            bool readyDuringAdd { true };
            bool dbLookupOkDuringAdd { true };
            MesUmqManager *mgr { nullptr };
        } barrier;
        barrier.mgr = &mgr;

        hw.onAddHookCtx = &barrier;
        hw.onAddHook = [](void *ctx) {
            auto *b = static_cast<ResumeBarrier *>(ctx);
            uint64_t off = 0ull, len = 0ull;
            b->readyDuringAdd = b->mgr->isReady();
            b->dbLookupOkDuringAdd =
                (b->mgr->lookupSessionDoorbellPage(0x9004ull, &off, &len) == kIOReturnSuccess);
            {
                std::lock_guard<std::mutex> lk(b->mtx);
                b->inAdd = true;
            }
            b->cv.notify_all();
            std::unique_lock<std::mutex> lk(b->mtx);
            b->cv.wait(lk, [&]() { return b->go; });
        };

        std::thread resumeThr([&]() { mgr.s3Resume(dev, gmc, mes); });
        {
            std::unique_lock<std::mutex> lk(barrier.mtx);
            barrier.cv.wait(lk, [&]() { return barrier.inAdd; });
        }

        // Launch concurrent createQueue (slot 4) and releaseSession (slot 3) while s3Resume is blocked mid-loop!
        std::atomic<bool> createFinishedDuringResume { false };
        std::atomic<bool> releaseFinishedDuringResume { false };
        kern_return_t createRc = kIOReturnError;
        rdna4n_umq_create_out out4{};
        bool rel3Clean = false;

        std::thread createThr([&]() {
            createRc = mgr.createQueue(dev, gmc, mes, 4u, 0x9005ull, 1005u, 0x555500000ull, in0b, ctrl0b, &out4);
            std::lock_guard<std::mutex> lk(barrier.mtx);
            if (!barrier.go) createFinishedDuringResume.store(true);
        });
        std::thread releaseThr([&]() {
            rel3Clean = mgr.releaseSession(dev, gmc, mes, 0x9004ull);
            std::lock_guard<std::mutex> lk(barrier.mtx);
            if (!barrier.go) releaseFinishedDuringResume.store(true);
        });

        // Give the concurrent threads a brief moment to contend on opLock_, then clear hook & release resume.
        for (int spin = 0; spin < 200; ++spin) std::this_thread::yield();
        {
            std::lock_guard<std::mutex> lk(hw.mtx);
            hw.onAddHook = nullptr;
            hw.onAddHookCtx = nullptr;
        }
        {
            std::lock_guard<std::mutex> lk(barrier.mtx);
            barrier.go = true;
        }
        barrier.cv.notify_all();

        resumeThr.join();
        createThr.join();
        releaseThr.join();

        check(!barrier.readyDuringAdd && !barrier.dbLookupOkDuringAdd,
              "s3Resume keeps s3_quiesced=true throughout resume loop (isReady and BAR2 lookup stay blocked)");
        check(!createFinishedDuringResume.load() && !releaseFinishedDuringResume.load(),
              "concurrent createQueue and releaseSession wait cleanly until s3Resume completes");
        check(createRc == kIOReturnSuccess && mgr.hasQueue(0x9005ull, out4.queue_id) &&
              rel3Clean && !mgr.hasQueue(0x9004ull, out3.queue_id),
              "post-s3Resume createQueue(slot 4) succeeds and releaseSession(slot 3) cleanly unmaps resumed queue");
        check(mgr.destroyQueue(dev, gmc, mes, 0x9005ull, out4.queue_id) == kIOReturnSuccess &&
              !mgr.hasQueue(0x9005ull, out4.queue_id) &&
              mgr.activeCount() == 0u,
              "slot 4 queue destroys cleanly leaving activeCount=0");

        // Failed GFXOFF wake during destroyQueue MUST fail closed without sending an unguarded
        // MES_REMOVE_QUEUE/MES_RESET_QUEUE, retain DMA & tombstone slot 9, and avoid underflow.
        rdna4n_umq_create_out gfxDestroyFailOut{};
        check(mgr.createQueue(dev, gmc, mes, 9u, 0x9009ull, 1009u, 0x999900000ull, in0a, ctrl0a, &gfxDestroyFailOut) == kIOReturnSuccess,
              "slot 9 UMQ creates cleanly for destroyQueue GFXOFF fail-closed test");
        const uint32_t remsBeforeGfxFail = hw.removeCalls;
        const uint32_t resetsBeforeGfxFail = hw.resetCalls;
        hw.nextGfxOffRc = kIOReturnNotReady;
        check(mgr.destroyQueue(dev, gmc, mes, 0x9009ull, gfxDestroyFailOut.queue_id) == kIOReturnNotReady &&
              hw.removeCalls == remsBeforeGfxFail &&
              hw.resetCalls == resetsBeforeGfxFail &&
              mgr.sessionHasLeakedQueue(0x9009ull) &&
              hw.gfxOffDisallowDepth == 0 &&
              hw.unguardedMesCalls == 0u &&
              hw.gfxOffUnderflows == 0u,
              "destroyQueue fails closed if GFXOFF wake fails (zero unguarded MES RPCs, DMA retained/tombstoned)");
        hw.nextGfxOffRc = kIOReturnSuccess;
        check(mgr.releaseSession(dev, gmc, mes, 0x9009ull) == false &&
              !mgr.sessionHasLeakedQueue(0x9009ull),
              "releaseSession observes mustLeak=true after GFXOFF-blocked destroyQueue");
    }

    mgr.shutdown(dev, gmc, mes);
    check(hw.unguardedMesCalls == 0u &&
          hw.gfxOffUnderflows == 0u &&
          hw.gfxOffDisallowDepth == 0 &&
          hw.gfxOffDisallowCalls == hw.gfxOffAllowCalls &&
          hw.gfxOffDisallowCalls > 0u,
          "every MES UMQ control-plane RPC ran under balanced scoped GFXOFF guard with zero leaks or underflows");
    gmc.vram_alloc.destroy();
}

// ---- 7. Multi-Concurrent VCN 5.0 Unified Ring Queue, Bounds & Quarantine ----
static void test_vcn5_multi_concurrent_queue_and_quarantine() {
    // 1. Strict IB and RB_CMD / MSG_BUF bounds checks.
    check(garnet_vcn_validate_user_ib(0x100000ull, 64u), "valid canonical 4B-aligned VCN IB accepted");
    check(!garnet_vcn_validate_user_ib(0ull, 64u), "NULL VCN IB VA rejected");
    check(!garnet_vcn_validate_user_ib(0x100002ull, 64u), "misaligned VCN IB VA rejected");
    check(!garnet_vcn_validate_user_ib(0x100000ull, 2u), "undersized VCN IB (<4 dw) rejected");
    check(!garnet_vcn_validate_user_ib(0x100000ull, GARNET_VCN_MAX_IB_DWORDS + 1u), "oversized VCN IB rejected");
    check(!garnet_vcn_validate_user_ib(0xFFFF800000000000ull, 64u), "kernel-half VCN IB VA rejected");

    uint32_t validRbCmd[8] = { 16u, 0x00000001u, 0u, 0u, 16u, 0x00000002u, 0u, 0u };
    check(garnet_vcn_validate_rb_cmd_buf(validRbCmd, 8u), "well-formed RB_CMD/MSG_BUF framing accepted");
    uint32_t badLenRbCmd[8] = { 40u, 0x00000001u, 0u, 0u, 16u, 0x00000002u, 0u, 0u };
    check(!garnet_vcn_validate_rb_cmd_buf(badLenRbCmd, 8u), "out-of-bounds RB_CMD packet length rejected");
    uint32_t badAlignRbCmd[8] = { 10u, 0x00000001u, 0u, 0u, 16u, 0x00000002u, 0u, 0u };
    check(!garnet_vcn_validate_rb_cmd_buf(badAlignRbCmd, 8u), "unaligned RB_CMD packet size rejected");
    uint32_t badTypeRbCmd[8] = { 16u, 0xFFFFFFFFu, 0u, 0u, 16u, 0x00000002u, 0u, 0u };
    check(!garnet_vcn_validate_rb_cmd_buf(badTypeRbCmd, 8u), "invalid sentinel RB_CMD packet type rejected");

    // 2. Multi-concurrent 32-slot queue across 2 VCN instances & 2 sessions (16 per-owner limit).
    GarnetVcnJobQueue q{};
    garnet_vcn_queue_init(&q);
    constexpr uintptr_t kOwnerA = 0xAA01u;
    constexpr uintptr_t kOwnerB = 0xBB02u;
    constexpr uintptr_t kOwnerC = 0xCC03u;

    uint64_t faultA = 0ull, faultB = 0ull;
    uint64_t hwSeq[2] = { 0ull, 0ull };
    std::vector<uint64_t> seqsA, seqsB;

    // Enqueue 16 jobs for Owner A and 16 jobs for Owner B (32 total = full global cap), load-balanced across VCN0/VCN1.
    for (uint32_t i = 0u; i < 16u; ++i) {
        const uint32_t instA = garnet_vcn_queue_pick_instance(&q, 3u);
        GarnetVcnJobSlot jA{};
        jA.instance_idx    = instA;
        jA.vmid            = 8u;
        jA.hw_seq          = ++hwSeq[instA];
        jA.owner           = kOwnerA;
        jA.deadline_uptime = 1000ull + i * 10ull;
        jA.fault_ptr       = &faultA;
        uint64_t uSeqA = 0ull;
        check(garnet_vcn_queue_enqueue(&q, &jA, &uSeqA), "owner A enqueues concurrent VCN job");
        seqsA.push_back(uSeqA);

        const uint32_t instB = garnet_vcn_queue_pick_instance(&q, 3u);
        GarnetVcnJobSlot jB{};
        jB.instance_idx    = instB;
        jB.vmid            = 9u;
        jB.hw_seq          = ++hwSeq[instB];
        jB.owner           = kOwnerB;
        jB.deadline_uptime = 5000ull + i * 10ull;
        jB.fault_ptr       = &faultB;
        uint64_t uSeqB = 0ull;
        check(garnet_vcn_queue_enqueue(&q, &jB, &uSeqB), "owner B enqueues concurrent VCN job");
        seqsB.push_back(uSeqB);
    }
    check(q.active_count == 32u && q.inst_inflight[0] == 16u && q.inst_inflight[1] == 16u,
          "32 concurrent VCN jobs balanced evenly 16/16 across VCN0 and VCN1");
    check(!garnet_vcn_queue_can_submit(&q, kOwnerA) && !garnet_vcn_queue_can_submit(&q, kOwnerC),
          "global 32-slot cap backpressures cleanly");

    // 3. OOO completion across VCN0/VCN1: retire VCN1 completely while VCN0 is still running!
    GarnetVcnJobSlot retBuf[32]{};
    const uint32_t retVcn1 = garnet_vcn_queue_retire_instance(&q, 1u, hwSeq[1], retBuf, 32u);
    check(retVcn1 == 16u && q.inst_inflight[1] == 0u && q.inst_inflight[0] == 16u,
          "VCN1 retires all 16 jobs while VCN0 keeps 16 in flight");
    // Every VCN1 job (all Owner B jobs landed on VCN1 due to alternating pick) reports seq_done == true,
    // while Owner A's VCN0 jobs stay pending and contiguous user_retired does NOT skip seq 1!
    check(garnet_vcn_queue_seq_done(&q, seqsB[0]) && !garnet_vcn_queue_seq_done(&q, seqsA[0]) &&
          q.user_retired == 0ull,
          "OOO VCN1 completion marks VCN1 seqs done without falsely advancing contiguous user_retired past VCN0");

    // 4. Owner B submits 1 new job onto VCN1, then Owner A times out on VCN0 ->
    //    quarantines ONLY Owner A, drains VCN0, leaves Owner B on VCN1 completely untouched,
    //    and allows healthy Owner C to submit immediately!
    GarnetVcnJobSlot jB2{};
    jB2.instance_idx    = 1u;
    jB2.vmid            = 9u;
    jB2.hw_seq          = ++hwSeq[1];
    jB2.owner           = kOwnerB;
    jB2.deadline_uptime = 9000ull;
    jB2.fault_ptr       = &faultB;
    uint64_t seqB2 = 0ull;
    check(garnet_vcn_queue_enqueue(&q, &jB2, &seqB2), "owner B enqueues healthy job on VCN1");

    const uint32_t expSlot = garnet_vcn_queue_find_expired(&q, 1500ull);
    check(expSlot != GARNET_VCN_SLOT_NONE && q.slots[expSlot].owner == kOwnerA && q.slots[expSlot].instance_idx == 0u,
          "find_expired identifies oldest timed-out job on VCN0 (owner A)");

    GarnetVcnJobSlot drained[32]{};
    const uint32_t drainedN = garnet_vcn_queue_drain_instance_on_reset(&q, 0u, kOwnerA, drained, 32u);
    check(drainedN == 16u && q.inst_inflight[0] == 0u && q.inst_inflight[1] == 1u,
          "resetting VCN0 drains all 16 VCN0 jobs while preserving healthy Owner B job on VCN1");
    check(garnet_vcn_queue_is_owner_quarantined(&q, kOwnerA) &&
          !garnet_vcn_queue_is_owner_quarantined(&q, kOwnerB) &&
          !garnet_vcn_queue_is_owner_quarantined(&q, kOwnerC),
          "only offending Owner A is quarantined; healthy Owners B and C remain unquarantined");
    check(!garnet_vcn_queue_can_submit(&q, kOwnerA) && garnet_vcn_queue_can_submit(&q, kOwnerC),
          "quarantined Owner A blocked while healthy Owner C can submit immediately");

    // Retire Owner B's VCN1 job cleanly -> queue reaches 0 active and user_retired == user_emitted.
    const uint32_t retB2 = garnet_vcn_queue_retire_instance(&q, 1u, hwSeq[1], retBuf, 32u);
    check(retB2 == 1u && q.active_count == 0u && q.user_retired == q.user_emitted,
          "healthy Owner B VCN1 job completes cleanly after sibling VCN0 timeout reset");
    garnet_vcn_queue_clear_owner_quarantine(&q, kOwnerA);
    check(!garnet_vcn_queue_is_owner_quarantined(&q, kOwnerA),
          "owner quarantine clears cleanly on session release");
}

void test_timeline_ring_reset_completion() {
    TimelineTestHarness h;
    h.setup();

    constexpr uint64_t kSessWs = 0x5001ull;
    rdna4n_timeline_create_out gfxTl{}, kcqTl{};
    check(h.mgr.create(kSessWs, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &gfxTl) == kIOReturnSuccess &&
          h.mgr.create(kSessWs, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &kcqTl) == kIOReturnSuccess,
          "create GFX and KCQ timelines for ring-reset completion test");

    auto gfxPayload = h.buildSubmitPayload(1u, {}, { rdna4n_timeline_dep{ gfxTl.handle, 0u, 7ull } });
    auto kcqPayload = h.buildSubmitPayload(1u, {}, { rdna4n_timeline_dep{ kcqTl.handle, 0u, 9ull } });
    // Mark the second payload's IB as RDNA4N_HW_IP_COMPUTE so it targets ringKind=1 (KCQ).
    auto *kcqHdr = reinterpret_cast<rdna4n_cs_timeline_in *>(kcqPayload.data());
    auto *kcqIb  = reinterpret_cast<rdna4n_cs_ib *>(
        kcqPayload.data() + sizeof(rdna4n_cs_timeline_in) +
        (kcqHdr->num_waits + kcqHdr->num_signals) * sizeof(rdna4n_timeline_dep));
    kcqIb->ip_type = RDNA4N_HW_IP_COMPUTE;

    rdna4n_cs_timeline_out outGfx{}, outKcq{};
    check(h.mgr.submitTimeline(kSessWs, gfxPayload.data(), static_cast<uint32_t>(gfxPayload.size()), &outGfx) == kIOReturnSuccess &&
          h.mgr.submitTimeline(kSessWs, kcqPayload.data(), static_cast<uint32_t>(kcqPayload.size()), &outKcq) == kIOReturnSuccess,
          "submit in-flight GFX and KCQ timeline signals");

    uint64_t ref[8]{ 0xCC01ull, 0x1000ull, 0x3001ull, 0, 0, 0, 0, 0 };
    bool already = false;
    check(h.mgr.registerAsyncWait(kSessWs, gfxTl.handle, 7ull, 0ull, 0xCC01ull, 0x1000ull, 0x3001ull, ref, &already) == kIOReturnSuccess &&
          !already,
          "arm async waiter on in-flight GFX timeline signal");

    // Simulate g2_recover wiping GFX ring up to outGfx.seqno: GFX timeline completes and wakes waiter,
    // while unrelated KCQ timeline remains pending until kcq_recover runs.
    h.mgr.completeOnRingReset(/*ringKind=*/0u, outGfx.seqno);
    uint64_t gv = 0ull, gf = 0ull, kv = 0ull, kf = 0ull;
    check(h.mgr.query(kSessWs, gfxTl.handle, &gv, &gf) == kIOReturnSuccess && gv == 7ull &&
          h.deliveries.size() == 1u && h.deliveries[0].value == 7ull,
          "GFX ring reset advances wiped GFX timeline WB slot and wakes waiter");
    check(h.mgr.query(kSessWs, kcqTl.handle, &kv, &kf) == kIOReturnSuccess && kv == 0ull,
          "GFX ring reset does not prematurely complete KCQ timeline");

    check(rdna4native::s1c::seq_is_compute(outKcq.seqno),
          "KCQ dispatch returns a ring-tagged seqno");
    h.mgr.completeOnRingReset(/*ringKind=*/1u, rdna4native::s1c::seq_raw(outKcq.seqno));
    check(h.mgr.query(kSessWs, kcqTl.handle, &kv, &kf) == kIOReturnSuccess && kv == 9ull,
          "tagged KCQ seqno completes against a raw ring-reset seqno");

    h.teardown();
}

void test_timeline_issue18_orphan_refcount_and_producer_admission() {
    TimelineTestHarness h;
    h.setup();

    auto steadyNowNs = [](void *) -> uint64_t {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
    };
    h.mgr.setClockHook(steadyNowNs, nullptr);

    // 1. Same-session import refcounting: destroying a re-imported alias (e.g. g_shadowFences LRU
    //    eviction of WindowServer's own queue timeline) MUST NOT destroy the live owner handle,
    //    while drainSession() force-releases the slot cleanly on client close.
    {
        constexpr uint64_t kSessWs = 0x7101ull;
        rdna4n_timeline_create_out ownTl{};
        check(h.mgr.create(kSessWs, 88u, rdna4n_timeline_create_in{ 1ull, 0u, 0u }, &ownTl) == kIOReturnSuccess,
              "issue18: create WS queue timeline");
        uint64_t tok = 0ull;
        check(h.mgr.resolveFenceToken(kSessWs, ownTl.handle, &tok) == kIOReturnSuccess && tok != 0ull,
              "issue18: resolveFenceToken exports WS timeline");
        uint32_t aliasH = 0u;
        uint64_t aliasV = 0ull;
        check(h.mgr.importHandle(kSessWs, 88u, true, tok, &aliasH, &aliasV) == kIOReturnSuccess &&
              aliasH == ownTl.handle && aliasV == 1ull,
              "issue18: same-session re-import returns existing handle with incremented refcount");
        check(h.mgr.destroy(kSessWs, aliasH) == kIOReturnSuccess,
              "issue18: destroying re-imported alias drops only one handle_refcnt");
        uint64_t qv = 0ull, qf = 0ull;
        check(h.mgr.query(kSessWs, ownTl.handle, &qv, &qf) == kIOReturnSuccess && qv == 1ull,
              "issue18: live owner timeline handle survives alias eviction");
        check(h.mgr.signalCpu(kSessWs, ownTl.handle, 3ull, &qv) == kIOReturnSuccess && qv == 3ull,
              "issue18: live owner timeline remains signalable after alias eviction");

        // Re-import again (handle_refcnt=2) and verify drainSession() reaps the slot completely.
        check(h.mgr.importHandle(kSessWs, 88u, true, tok, &aliasH, &aliasV) == kIOReturnSuccess,
              "issue18: second same-session re-import succeeds");
        h.mgr.drainSession(kSessWs);
        check(h.mgr.diagStats().active_objs == 0u,
              "issue18: drainSession force-releases multi-refcounted same-session handle");
    }

    // 2. drainSession() cancelling a swQueue_ deferred submit MUST poison its signal timeline
    //    and immediately wake both blocking waitSync() and armed async waiters with kTlKrAborted.
    {
        constexpr uint64_t kSessProd = 0x7201ull;
        constexpr uint64_t kSessWs   = 0x7202ull;
        rdna4n_timeline_create_out waitTl{}, sigTl{};
        check(h.mgr.create(kSessProd, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &waitTl) == kIOReturnSuccess &&
              h.mgr.create(kSessProd, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &sigTl) == kIOReturnSuccess,
              "issue18: create producer wait and signal timelines");
        uint64_t sigTok = 0ull;
        check(h.mgr.exportHandle(kSessProd, sigTl.handle, &sigTok) == kIOReturnSuccess && sigTok != 0ull,
              "issue18: export producer signal timeline");
        uint32_t wsH = 0u;
        uint64_t wsV = 0ull;
        check(h.mgr.importHandle(kSessWs, 88u, true, sigTok, &wsH, &wsV) == kIOReturnSuccess,
              "issue18: WS imports producer signal timeline");

        auto deferPayload = h.buildSubmitPayload(
            1u,
            { rdna4n_timeline_dep{ waitTl.handle, 0u, 99ull } },
            { rdna4n_timeline_dep{ sigTl.handle, 0u, 5ull } });
        rdna4n_cs_timeline_out deferOut{};
        check(h.mgr.submitTimeline(kSessProd, deferPayload.data(),
                                   static_cast<uint32_t>(deferPayload.size()), &deferOut) == kIOReturnSuccess &&
              (deferOut.flags & RDNA4N_CS_TL_OUT_DEFERRED) != 0u,
              "issue18: producer future-wait submit defers to swQueue_");

        h.deliveries.clear();
        uint64_t asyncRef[8]{ 0xD101ull, 0x2000ull, 0x4001ull, 0, 0, 0, 0, 0 };
        bool already = false;
        check(h.mgr.registerAsyncWait(kSessWs, wsH, 5ull, 0ull, 0xD101ull, 0x2000ull, 0x4001ull,
                                      asyncRef, &already) == kIOReturnSuccess && !already,
              "issue18: WS arms async waiter on deferred producer signal");

        std::atomic<kern_return_t> waitKr{ kIOReturnSuccess };
        rdna4n_timeline_wait_out wout{};
        std::thread waiter([&]() {
            rdna4n_timeline_wait_in win{};
            win.handle = wsH;
            win.target_value = 5ull;
            win.timeout_ns = 300000000ull; // 300 ms
            waitKr.store(h.mgr.waitSync(kSessWs, win, &wout), std::memory_order_release);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        h.mgr.drainSession(kSessProd);
        waiter.join();

        check(waitKr.load(std::memory_order_acquire) == kTlKrAborted &&
              wout.status == GARNET_TIMELINE_ERR_ABORTED,
              "issue18: drainSession poisons cancelled swQueue_ signals and aborts blocking WS waitSync");
        check(h.deliveries.size() == 1u && h.deliveries[0].status == kTlKrAborted,
              "issue18: drainSession delivers kTlKrAborted to WS async waiter on cancelled swQueue_ signal");
        check(h.mgr.inspectProducerFence(sigTok, 5ull, 50000000ull) == GARNET_TL_PROD_DROP,
              "issue18: inspectProducerFence immediately drops poisoned timeline");
        h.mgr.drainSession(kSessWs);
    }

    // 3. Orphaned producer_bound timeline: in-flight GPU work (<= pending_gpu) stays resolvable,
    //    while unsubmitted values (> pending_gpu) abort immediately across waitSync / async /
    //    inspectProducerFence. Generic non-producer_bound shared events remain unaffected.
    {
        constexpr uint64_t kSessProd = 0x7301ull;
        constexpr uint64_t kSessWs   = 0x7302ull;
        rdna4n_timeline_create_out prodTl{};
        check(h.mgr.create(kSessProd, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &prodTl) == kIOReturnSuccess,
              "issue18: create producer_bound timeline");
        uint64_t tok = 0ull;
        check(h.mgr.resolveFenceToken(kSessProd, prodTl.handle, &tok) == kIOReturnSuccess && tok != 0ull,
              "issue18: resolveFenceToken marks timeline producer_bound");

        auto gpuPayload = h.buildSubmitPayload(1u, {}, { rdna4n_timeline_dep{ prodTl.handle, 0u, 10ull } });
        rdna4n_cs_timeline_out gpuOut{};
        check(h.mgr.submitTimeline(kSessProd, gpuPayload.data(),
                                   static_cast<uint32_t>(gpuPayload.size()), &gpuOut) == kIOReturnSuccess,
              "issue18: dispatch producer GPU signal val=10 onto ring");

        uint32_t wsH = 0u;
        uint64_t wsV = 0ull;
        check(h.mgr.importHandle(kSessWs, 88u, true, tok, &wsH, &wsV) == kIOReturnSuccess,
              "issue18: WS imports producer_bound timeline");

        // Producer exits right after submitting val=10 (and hypothetically publishing unsubmitted val=11).
        h.mgr.drainSession(kSessProd);

        rdna4n_timeline_wait_in w11{};
        w11.handle = wsH;
        w11.target_value = 11ull;
        w11.timeout_ns = 100000000ull;
        rdna4n_timeline_wait_out out11{};
        check(h.mgr.waitSync(kSessWs, w11, &out11) == kTlKrAborted &&
              out11.status == GARNET_TIMELINE_ERR_ABORTED,
              "issue18: orphaned producer_bound waitSync on unsubmitted val=11 aborts immediately");

        uint64_t asyncRef[8]{ 0xD201ull, 0x2000ull, 0x4002ull, 0, 0, 0, 0, 0 };
        bool already = false;
        check(h.mgr.registerAsyncWait(kSessWs, wsH, 11ull, 0ull, 0xD201ull, 0x2000ull, 0x4002ull,
                                      asyncRef, &already) == kTlKrAborted,
              "issue18: orphaned producer_bound registerAsyncWait on unsubmitted val=11 aborts immediately");
        check(h.mgr.inspectProducerFence(tok, 11ull, 50000000ull) == GARNET_TL_PROD_DROP,
              "issue18: inspectProducerFence drops orphaned unsubmitted val=11");
        check(h.mgr.inspectProducerFence(tok, 10ull, 0ull) == GARNET_TL_PROD_GPU_PENDING,
              "issue18: inspectProducerFence preserves in-flight GPU signal val=10 after producer exit");

        // Simulate GPU RELEASE_MEM64 retiring val=10 on the WB slot.
        const uint64_t wbAddr = h.jobs.back().sigs[0].wb_gpu_addr;
        const uint32_t objIdx = static_cast<uint32_t>((wbAddr - h.mgr.wbGpuAddrOfSlot(0u)) / GARNET_TIMELINE_WB_SLOT_STRIDE);
        *h.mgr.wbCpuPtrOfSlot(objIdx) = 10ull;
        h.mgr.onProgress();

        rdna4n_timeline_wait_in w10{};
        w10.handle = wsH;
        w10.target_value = 10ull;
        w10.timeout_ns = 10000000ull;
        rdna4n_timeline_wait_out out10{};
        check(h.mgr.waitSync(kSessWs, w10, &out10) == kIOReturnSuccess && out10.satisfied == 1u,
              "issue18: in-flight GPU val=10 still retires cleanly after producer exit");
        check(h.mgr.inspectProducerFence(tok, 10ull, 0ull) == GARNET_TL_PROD_SIGNALED,
              "issue18: inspectProducerFence reports SIGNALED once WB advances to 10");
        h.mgr.drainSession(kSessWs);

        // Non-producer_bound generic shared timeline (MTLSharedEvent) remains signalable after creator closes.
        constexpr uint64_t kSessA = 0x7311ull;
        constexpr uint64_t kSessB = 0x7312ull;
        rdna4n_timeline_create_out evTl{};
        check(h.mgr.create(kSessA, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &evTl) == kIOReturnSuccess,
              "issue18: create generic shared timeline");
        uint64_t evTok = 0ull;
        check(h.mgr.exportHandle(kSessA, evTl.handle, &evTok) == kIOReturnSuccess,
              "issue18: export generic shared timeline");
        uint32_t bH = 0u;
        uint64_t bV = 0ull;
        check(h.mgr.importHandle(kSessB, 501u, false, evTok, &bH, &bV) == kIOReturnSuccess,
              "issue18: peer imports generic shared timeline");
        h.mgr.drainSession(kSessA);
        h.deliveries.clear();
        uint64_t evRef[8]{ 0xD202ull, 0x2000ull, 0x4003ull, 0, 0, 0, 0, 0 };
        check(h.mgr.registerAsyncWait(kSessB, bH, 5ull, 0ull, 0xD202ull, 0x2000ull, 0x4003ull,
                                      evRef, &already) == kIOReturnSuccess && !already,
              "issue18: generic non-producer_bound shared timeline stays armable after creator closes");
        uint64_t newEvV = 0ull;
        check(h.mgr.signalCpu(kSessB, bH, 5ull, &newEvV) == kIOReturnSuccess && newEvV == 5ull &&
              h.deliveries.size() == 1u && h.deliveries[0].status == kIOReturnSuccess,
              "issue18: peer can still signal generic shared timeline after creator closes");
        h.mgr.drainSession(kSessB);
    }

    // 4. inspectProducerFence live-unsubmitted bounded wait + wakeup when concurrent submit hits kernel.
    {
        constexpr uint64_t kSessLive = 0x7401ull;
        rdna4n_timeline_create_out liveTl{};
        check(h.mgr.create(kSessLive, 501u, rdna4n_timeline_create_in{ 0ull, 0u, 0u }, &liveTl) == kIOReturnSuccess,
              "issue18: create live producer timeline");
        uint64_t tok = 0ull;
        check(h.mgr.resolveFenceToken(kSessLive, liveTl.handle, &tok) == kIOReturnSuccess && tok != 0ull,
              "issue18: export live producer timeline");

        check(h.mgr.inspectProducerFence(tok, 4ull, 0ull) == GARNET_TL_PROD_DROP,
              "issue18: zero-wait inspectProducerFence drops unsubmitted live producer");
        check(h.mgr.inspectProducerFence(tok, 4ull, 10000000ull) == GARNET_TL_PROD_DROP,
              "issue18: bounded-wait inspectProducerFence drops stalled unsubmitted live producer");

        std::atomic<uint32_t> inspected{ GARNET_TL_PROD_DROP };
        std::thread inspector([&]() {
            inspected.store(h.mgr.inspectProducerFence(tok, 4ull, 300000000ull), std::memory_order_release);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        auto subPayload = h.buildSubmitPayload(1u, {}, { rdna4n_timeline_dep{ liveTl.handle, 0u, 4ull } });
        rdna4n_cs_timeline_out subOut{};
        check(h.mgr.submitTimeline(kSessLive, subPayload.data(),
                                   static_cast<uint32_t>(subPayload.size()), &subOut) == kIOReturnSuccess,
              "issue18: concurrent producer submit dispatches val=4 to ring");
        inspector.join();
        check(inspected.load(std::memory_order_acquire) == GARNET_TL_PROD_GPU_PENDING,
              "issue18: inspectProducerFence wakes on concurrent submitTimeline and returns GPU_PENDING");
        h.mgr.drainSession(kSessLive);
    }

    h.teardown();
}

// ---- 10. Read-Only Shared Timeline Counter Page (0x80000004) ----------------
static void test_timeline_ro_counter_page() {
    static_assert(RDNA4N_MEM_TIMELINE_RO_PAGE == 0x80000004u, "TIMELINE_RO handle must be 0x80000004");
    static_assert(GARNET_MEM_TIMELINE_RO_PAGE == 0x80000004u, "GARNET alias must match");
    static_assert(RDNA4N_MEM_BAR2_DOORBELL_DENY == 0x80000002u, "BAR2 deny handle must stay 0x80000002");
    static_assert(RDNA4N_TIMELINE_RO_MAGIC == 0x4752544Cu, "GRTL magic");
    static_assert(RDNA4N_TIMELINE_RO_VERSION == 1u, "version 1");
    static_assert(RDNA4N_TIMELINE_RO_MAX_SLOTS == 252u, "252 slots per 4 KiB page");
    static_assert(sizeof(rdna4n_timeline_ro_slot_t) == 16u, "16 B per slot");
    static_assert(sizeof(rdna4n_timeline_ro_page_t) == 4096u, "exact 4 KiB page");

    // 1. Pure page helpers: init, bind, monotonic update, unbind, ABA generation detection.
    {
        rdna4n_timeline_ro_page_t page {};
        garnet_timeline_ro_page_init(&page);
        check(page.magic == RDNA4N_TIMELINE_RO_MAGIC &&
              page.version == RDNA4N_TIMELINE_RO_VERSION &&
              page.slot_count == RDNA4N_TIMELINE_RO_MAX_SLOTS,
              "timeline RO page header initialized cleanly");

        uint64_t val = 0ull;
        uint32_t gen = 0u;
        check(!garnet_timeline_ro_slot_read(&page, 0u, 1u, &val, &gen),
              "unbound slot fails closed");
        check(garnet_timeline_ro_slot_bind(&page, 0u, 1u, 1u, 10ull),
              "bind slot 0 handle 1 gen 1 val 10");
        check(garnet_timeline_ro_slot_read(&page, 0u, 1u, &val, &gen) && val == 10ull && gen == 1u,
              "read bound slot returns initial value and generation");
        check(!garnet_timeline_ro_slot_read(&page, 0u, 2u, &val, &gen),
              "mismatched handle rejected");

        // Monotonic update never decreases value.
        garnet_timeline_ro_slot_update_monotonic(&page, 0u, 5ull);
        check(garnet_timeline_ro_slot_read(&page, 0u, 1u, &val, &gen) && val == 10ull,
              "monotonic update ignores stale smaller value");
        garnet_timeline_ro_slot_update_monotonic(&page, 0u, 42ull);
        check(garnet_timeline_ro_slot_read(&page, 0u, 1u, &val, &gen) && val == 42ull,
              "monotonic update advances slot value");

        // Destroy unbinds handle_gen -> 0; reuse bumps generation cleanly (ABA detection).
        garnet_timeline_ro_slot_unbind(&page, 0u);
        check(page.slots[0].handle_gen == 0ull &&
              !garnet_timeline_ro_slot_read(&page, 0u, 1u, &val, &gen),
              "unbind clears handle_gen to 0 and rejects reads");
        check(garnet_timeline_ro_slot_bind(&page, 0u, 1u, 2u, 0ull),
              "rebind slot 0 with bumped generation 2");
        uint32_t gen2 = 0u;
        check(garnet_timeline_ro_slot_read(&page, 0u, 1u, &val, &gen2) &&
              val == 0ull && gen2 == 2u && gen2 != gen,
              "reused slot resets initial value and exposes bumped generation for ABA detection");
    }

    // 2. Full TimelineSyncobjManager integration: create/signal/GPU-WB/export-import/destroy/ABA/poison/drain.
    TimelineTestHarness h{};
    h.setup();

    constexpr uint64_t kSessA = 0x9101ull;
    constexpr uint64_t kSessB = 0x9202ull;
    auto pageA = std::make_unique<rdna4n_timeline_ro_page_t>();
    auto pageB = std::make_unique<rdna4n_timeline_ro_page_t>();
    garnet_timeline_ro_page_init(pageA.get());
    garnet_timeline_ro_page_init(pageB.get());
    h.mgr.attachSessionRoPage(kSessA, pageA.get());
    h.mgr.attachSessionRoPage(kSessB, pageB.get());

    // Create handle 1 in Session A (slot 0 == handle - 1).
    rdna4n_timeline_create_out c1 {};
    check(h.mgr.create(kSessA, 501u, rdna4n_timeline_create_in{ 10ull, RDNA4N_TIMELINE_CREATE_F_SHARED, 0u }, &c1) == kIOReturnSuccess &&
          c1.handle == 1u,
          "RO integration: create handle 1 with initial value 10");
    uint64_t roVal = 0ull;
    uint32_t roGen1 = 0u;
    check(garnet_timeline_ro_slot_read(pageA.get(), c1.handle - 1u, c1.handle, &roVal, &roGen1) &&
          roVal == 10ull && roGen1 == 1u,
          "RO integration: handle 1 bound at slot 0 with initial value 10 and gen 1");

    // Host CPU signal advances Session A RO page monotonically.
    uint64_t newVal = 0ull;
    check(h.mgr.signalCpu(kSessA, c1.handle, 25ull, &newVal) == kIOReturnSuccess && newVal == 25ull,
          "RO integration: signalCpu advances to 25");
    check(garnet_timeline_ro_slot_read(pageA.get(), c1.handle - 1u, c1.handle, &roVal, nullptr) &&
          roVal == 25ull,
          "RO integration: RO page reflects CPU signal 25");

    // GPU RELEASE_MEM writeback + onProgress advances RO page.
    *h.mgr.wbCpuPtrOfSlot(0u) = 40ull;
    h.mgr.onProgress();
    check(garnet_timeline_ro_slot_read(pageA.get(), c1.handle - 1u, c1.handle, &roVal, nullptr) &&
          roVal == 40ull,
          "RO integration: RO page reflects GPU WB completion 40");

    // Export from Session A & import into Session B: both RO pages track updates, isolated per session.
    uint64_t expTok = 0ull;
    uint32_t bHandle = 0u;
    uint64_t bInitVal = 0ull;
    check(h.mgr.exportHandle(kSessA, c1.handle, &expTok) == kIOReturnSuccess &&
          h.mgr.importHandle(kSessB, 501u, false, expTok, &bHandle, &bInitVal) == kIOReturnSuccess &&
          bHandle == 2u && bInitVal == 40ull,
          "RO integration: export/import into Session B gets handle 2 at value 40");
    check(garnet_timeline_ro_slot_read(pageB.get(), bHandle - 1u, bHandle, &roVal, nullptr) &&
          roVal == 40ull &&
          !garnet_timeline_ro_slot_read(pageB.get(), c1.handle - 1u, c1.handle, &roVal, nullptr),
          "RO integration: Session B binds its own handle 2 and cannot read Session A handle 1");

    check(h.mgr.signalCpu(kSessA, c1.handle, 55ull, &newVal) == kIOReturnSuccess,
          "RO integration: Session A signals shared timeline to 55");
    uint64_t valA = 0ull, valB = 0ull;
    check(garnet_timeline_ro_slot_read(pageA.get(), c1.handle - 1u, c1.handle, &valA, nullptr) &&
          garnet_timeline_ro_slot_read(pageB.get(), bHandle - 1u, bHandle, &valB, nullptr) &&
          valA == 55ull && valB == 55ull,
          "RO integration: shared signal updates both Session A and Session B RO pages");

    // Destroy Session A handle -> handle_gen == 0 immediately; Session B handle remains live.
    check(h.mgr.destroy(kSessA, c1.handle) == kIOReturnSuccess, "RO integration: destroy Session A handle 1");
    check(pageA->slots[c1.handle - 1u].handle_gen == 0ull &&
          !garnet_timeline_ro_slot_read(pageA.get(), c1.handle - 1u, c1.handle, &valA, nullptr) &&
          garnet_timeline_ro_slot_read(pageB.get(), bHandle - 1u, bHandle, &valB, nullptr) &&
          valB == 55ull,
          "RO integration: destroy zeroes Session A handle_gen while preserving Session B");

    // Handles beyond 252: reuse slot 0 with bumped generation (ABA-safe) AND sel 48 query remains intact.
    rdna4n_timeline_create_out lastOut {};
    for (uint32_t i = 0u; i < 251u; ++i) {
        rdna4n_timeline_create_out tmp {};
        check(h.mgr.create(kSessA, 501u, rdna4n_timeline_create_in{ i + 1ull, 0u, 0u }, &tmp) == kIOReturnSuccess,
              "RO integration: churn create");
        if (i == 250u) {
            lastOut = tmp;
        } else {
            check(h.mgr.destroy(kSessA, tmp.handle) == kIOReturnSuccess, "RO integration: churn destroy");
        }
    }
    check(lastOut.handle == 253u, "RO integration: handle reached 253 (> 252)");
    uint64_t qVal = 0ull, qFlags = 0ull;
    check(h.mgr.query(kSessA, lastOut.handle, &qVal, &qFlags) == kIOReturnSuccess && qVal == 251ull,
          "RO integration: sel 48 query works intact for handle > 252");
    uint32_t roGen253 = 0u;
    check(garnet_timeline_ro_slot_read(pageA.get(), (lastOut.handle - 1u) % RDNA4N_TIMELINE_RO_MAX_SLOTS,
                                       lastOut.handle, &roVal, &roGen253) &&
          roVal == 251ull && roGen253 > roGen1,
          "RO integration: handle 253 reuses slot 0 with strictly bumped ABA generation");

    // Quarantine / poison unbinds RO slots fail-closed so readers fall back to sel 48.
    void *quarantinedWb = const_cast<uint64_t *>(h.mgr.wbCpuPtrOfSlot(0u));
    h.mgr.quarantineOnHang();
    check(pageA->slots[0].handle_gen == 0ull &&
          pageB->slots[bHandle - 1u].handle_gen == 0ull,
          "RO integration: quarantineOnHang unbinds RO slots fail-closed");
    check(h.mgr.query(kSessA, lastOut.handle, &qVal, &qFlags) == kIOReturnSuccess &&
          (qFlags & RDNA4N_TIMELINE_STATE_POISONED) != 0ull,
          "RO integration: sel 48 query reports POISONED after quarantine");

    // Drain session detaches RO page before caller frees it (ASan UAF check).
    h.mgr.drainSession(kSessA);
    h.mgr.drainSession(kSessB);
    pageA.reset();
    pageB.reset();
    h.teardown();
    // shutdown() intentionally retains wbMem_ when quarantined_ to avoid GPU DMA UAF.
    std::free(quarantinedWb);
}

// An unanswered MES request may still execute, so nothing it names may be reused or freed.
static void test_mes_umq_unconfirmed_add_retains_backing() {
    std::vector<uint8_t> fakeBar0(16u << 20, 0u);
    DeviceContext dev{};
    dev.bar0 = fakeBar0.data();
    dev.bar0Size = fakeBar0.size();
    dev.vramLimit = fakeBar0.size();
    dev.bar2Size = 2ull << 20;
    GMCContext gmc{};
    gmc.vram_start = 0x8000000000ull;
    gmc.vram_alloc.init(gmc.vram_start + 0x100000ull, 8ull << 20);
    MESContext mes{};
    FakeUmqHw hw{};
    MesUmqHwOps ops{};
    ops.ctx         = &hw;
    ops.addQueue    = &FakeUmqHw::addQueue;
    ops.resetQueue  = &FakeUmqHw::resetQueue;
    ops.removeQueue = &FakeUmqHw::removeQueue;
    ops.gfxOffCtrl  = &FakeUmqHw::gfxOffCtrl;
    FakeUmqGart gart{};
    MesUmqGartHooks hooks{};
    hooks.ctx       = &gart;
    hooks.mapPage   = &FakeUmqGart::mapPage;
    hooks.unmapPage = &FakeUmqGart::unmapPage;
    hooks.baseMc    = FakeUmqGart::kBaseMc;
    MesUmqManager mgr;
    mgr.setHwOps(ops);
    mgr.setGartHooks(hooks);
    check(mgr.init(dev, mes) == kIOReturnSuccess, "manager for unconfirmed requests initializes");

    volatile uint32_t rptr = 0u;
    volatile uint64_t wptr = 0ull;
    UmqControlBacking ctrl{};
    ctrl.rptrPhysPage = ctrl.wptrPhysPage = 0x41000000ull;
    ctrl.wptrPageOff = 64u;
    ctrl.rptrCpu = &rptr;
    ctrl.wptrCpu = &wptr;
    rdna4n_umq_create_in in{};
    in.abi             = GARNET_NATIVE_ABI_VERSION;
    in.queue_type      = RDNA4N_UMQ_TYPE_GFX;
    in.ring_size_bytes = 65536u;
    in.ring_gpu_va     = 0x20000000ull;
    in.rptr_gpu_va     = 0x20020000ull;
    in.wptr_gpu_va     = 0x20020040ull;
    in.eop_gpu_va      = 0x20040000ull;
    rdna4n_umq_create_out out{};
    const uint64_t kUnit = VRAMBumpAllocator::kMinAlign;
    auto create = [&](uint32_t slot, uint64_t token) {
        return mgr.createQueue(dev, gmc, mes, slot, token, 1001u + slot, 0x111100000ull, in, ctrl, &out);
    };

    // Creation: the firmware refuses, then it does not answer.
    uint64_t freeVram = gmc.vram_alloc.bytes_free();
    hw.nextAddRc = kIOReturnError;
    check(create(0u, 0xA001ull) == kIOReturnError && gmc.vram_alloc.bytes_free() == freeVram &&
          gart.mapped.empty() && !mgr.sessionHasLeakedQueue(0xA001ull),
          "a refused ADD_QUEUE frees everything");
    hw.nextAddRc = kIOReturnTimeout;
    check(create(0u, 0xA001ull) == kIOReturnTimeout && mgr.activeCount() == 0u &&
          freeVram - gmc.vram_alloc.bytes_free() == 2ull * kUnit && gart.mapped.size() == 2u &&
          mgr.sessionHasLeakedQueue(0xA001ull) && hw.gfxOffDisallowDepth == 0,
          "an unanswered ADD_QUEUE keeps MQD, contexts and GART pages and marks the session");
    hw.nextAddRc = kIOReturnSuccess;
    check(create(0u, 0xA002ull) == kUmqKrAborted, "the slot of an unanswered ADD_QUEUE is not reused");
    check(!mgr.releaseSession(dev, gmc, mes, 0xA001ull), "closing that session keeps its memory");

    // Wake: the queue was removed cleanly, but putting it back is not answered.
    check(create(1u, 0xA003ull) == kIOReturnSuccess, "queue for the wake timeout");
    freeVram = gmc.vram_alloc.bytes_free();
    size_t gartPages = gart.mapped.size();
    mgr.s3Quiesce(dev, mes);
    hw.nextAddRc = kIOReturnTimeout;
    mgr.s3Resume(dev, gmc, mes);
    hw.nextAddRc = kIOReturnSuccess;
    check(mgr.activeCount() == 0u && gmc.vram_alloc.bytes_free() == freeVram &&
          gart.mapped.size() == gartPages && mgr.sessionHasLeakedQueue(0xA003ull) &&
          hw.gfxOffDisallowDepth == 0,
          "an unanswered re-add on resume keeps the queue memory and marks the session");
    check(create(1u, 0xA004ull) == kUmqKrAborted, "the slot of an unanswered re-add is not reused");
    check(!mgr.releaseSession(dev, gmc, mes, 0xA003ull), "closing the resumed session keeps its memory");

    // Wake: the removal before sleep was never confirmed and the firmware refuses the re-add.
    check(create(2u, 0xA005ull) == kIOReturnSuccess, "queue for the unconfirmed removal");
    freeVram = gmc.vram_alloc.bytes_free();
    gartPages = gart.mapped.size();
    hw.nextRemoveRc = hw.nextResetRc = kIOReturnTimeout;
    mgr.s3Quiesce(dev, mes);
    hw.nextRemoveRc = hw.nextResetRc = kIOReturnSuccess;
    hw.nextAddRc = kIOReturnError;
    mgr.s3Resume(dev, gmc, mes);
    hw.nextAddRc = kIOReturnSuccess;
    check(gmc.vram_alloc.bytes_free() == freeVram && gart.mapped.size() == gartPages &&
          mgr.sessionHasLeakedQueue(0xA005ull),
          "a queue whose removal was never confirmed is not freed when the re-add fails");

    // GFXOFF refused: the request never reached the firmware, so nothing is kept.
    freeVram = gmc.vram_alloc.bytes_free();
    hw.nextGfxOffRc = kIOReturnTimeout;
    check(create(3u, 0xA006ull) == kIOReturnTimeout && gmc.vram_alloc.bytes_free() == freeVram &&
          !mgr.sessionHasLeakedQueue(0xA006ull),
          "a request that was never submitted keeps nothing");
    hw.nextGfxOffRc = kIOReturnSuccess;
    mgr.shutdown(dev, gmc, mes);
}

void test_mes_umq_names_stuck_session() {
    DeviceContext dev{};
    dev.bar2Size = 2ull * 1024ull * 1024ull;
    GMCContext gmc{};
    gmc.vram_start = 0x8000000000ull;
    gmc.vram_alloc.init(gmc.vram_start, 64ull * 1024ull * 1024ull);
    MESContext mes{};

    FakeUmqHw hw;
    FakeUmqGart gart;
    MesUmqHwOps ops{};
    ops.ctx         = &hw;
    ops.addQueue    = &FakeUmqHw::addQueue;
    ops.resetQueue  = &FakeUmqHw::resetQueue;
    ops.removeQueue = &FakeUmqHw::removeQueue;
    ops.gfxOffCtrl  = &FakeUmqHw::gfxOffCtrl;
    MesUmqGartHooks gartHooks{};
    gartHooks.ctx       = &gart;
    gartHooks.mapPage   = &FakeUmqGart::mapPage;
    gartHooks.unmapPage = &FakeUmqGart::unmapPage;
    gartHooks.baseMc    = FakeUmqGart::kBaseMc;
    MesUmqManager mgr;
    mgr.setHwOps(ops);
    mgr.setGartHooks(gartHooks);
    check(mgr.init(dev, mes) == kIOReturnSuccess, "hung queue manager initializes");

    volatile uint32_t rptr = 0u;
    volatile uint64_t wptr = 0ull;
    const auto create = [&](uint32_t slot, uint64_t token, uint32_t type) {
        UmqControlBacking c{};
        c.rptrPhysPage = c.wptrPhysPage = 0x42000000ull;
        c.wptrPageOff  = 64u;
        c.rptrCpu      = &rptr;
        c.wptrCpu      = &wptr;
        rdna4n_umq_create_in in{};
        in.abi             = GARNET_NATIVE_ABI_VERSION;
        in.queue_type      = type;
        in.ring_size_bytes = 65536u;
        in.ring_gpu_va     = 0x20000000ull;
        in.rptr_gpu_va     = 0x20020000ull;
        in.wptr_gpu_va     = 0x20020040ull;
        in.eop_gpu_va      = 0x20040000ull;
        rdna4n_umq_create_out out{};
        return mgr.createQueue(dev, gmc, mes, slot, token, 100u + slot, 0x100000000ull, in, c, &out);
    };
    check(create(0u, 0xC001ull, RDNA4N_UMQ_TYPE_GFX) == kIOReturnSuccess &&
          create(0u, 0xC001ull, RDNA4N_UMQ_TYPE_COMPUTE) == kIOReturnSuccess &&
          create(1u, 0xC002ull, RDNA4N_UMQ_TYPE_GFX) == kIOReturnSuccess, "two sessions own three queues");
    const auto doorbell = [&](uint64_t token, uint32_t type) {
        for (const auto &e : mgr.tableState().slots) {
            if (e.active && e.session_token == token && e.queue_type == type) return e.doorbell_dword_offset;
        }
        return 0u;
    };
    const auto engineOn = [](uint32_t db) { gMappedHqd = { true, 0u, 3u, db, 4u, 0x30u }; };
    check(mgr.findStuckGfxSession(dev, 0u) == 0ull, "the kernel's own queue on the engine names nobody");
    engineOn(doorbell(0xC002ull, RDNA4N_UMQ_TYPE_GFX));
    check(mgr.findStuckGfxSession(dev, 0u) == 0xC002ull, "the owner of the queue on the engine is named");
    engineOn(doorbell(0xC001ull, RDNA4N_UMQ_TYPE_COMPUTE));
    check(mgr.findStuckGfxSession(dev, 0u) == 0ull, "a doorbell of another queue type is not matched");
    engineOn(doorbell(0xC001ull, RDNA4N_UMQ_TYPE_GFX));
    check(mgr.findStuckGfxSession(dev, 0u) == 0xC001ull &&
          mgr.releaseSession(dev, gmc, mes, 0xC001ull, false, true, true) &&
          mgr.activeCount() == 1u && mgr.findStuckGfxSession(dev, 0u) == 0ull,
          "an evicted session is not named again and the other one keeps its queue");
    gMappedHqd = {};
    mgr.shutdown(dev, gmc, mes);
}

void test_mes_umq_snapshot_pagination_and_zombies() {
    DeviceContext dev{};
    dev.bar2Size = 2ull * 1024ull * 1024ull;
    GMCContext gmc{};
    gmc.vram_start = 0x8000000000ull;
    gmc.vram_alloc.init(gmc.vram_start, 64ull * 1024ull * 1024ull);
    MESContext mes{};

    struct SnapHw {
        kern_return_t nextAddRc    = kIOReturnSuccess;
        kern_return_t nextRemoveRc = kIOReturnSuccess;
        kern_return_t nextResetRc  = kIOReturnSuccess;
    } hw{};
    MesUmqHwOps ops{};
    ops.ctx = &hw;
    ops.addQueue = [](void *c, const MESAddQueueInput &) -> kern_return_t {
        return static_cast<SnapHw *>(c)->nextAddRc;
    };
    ops.resetQueue = [](void *c, uint32_t, uint32_t, uint64_t) -> kern_return_t {
        return static_cast<SnapHw *>(c)->nextResetRc;
    };
    ops.removeQueue = [](void *c, uint32_t, uint32_t, uint32_t, uint32_t, uint64_t, uint32_t) -> kern_return_t {
        return static_cast<SnapHw *>(c)->nextRemoveRc;
    };

    constexpr uint64_t kSnapGartBaseMc = 0x0000000000400000ull;
    struct SnapGart {
        static kern_return_t mapPage(void *, uint64_t, uint64_t) { return kIOReturnSuccess; }
        static void unmapPage(void *, uint64_t) {}
    } gart{};
    MesUmqGartHooks gartHooks{};
    gartHooks.ctx       = &gart;
    gartHooks.mapPage   = &SnapGart::mapPage;
    gartHooks.unmapPage = &SnapGart::unmapPage;
    gartHooks.baseMc    = kSnapGartBaseMc;

    // 1. Active GFX + Compute queues, live rptr/wptr/watermarks, tombstoned & unmapUnconfirmed slots.
    MesUmqManager mgr;
    mgr.setHwOps(ops);
    mgr.setGartHooks(gartHooks);
    check(mgr.init(dev, mes) == kIOReturnSuccess, "snapshot manager initializes");

    volatile uint32_t rptr0 = 0x10u, rptr1 = 0x20u, rptr2 = 0x0u;
    volatile uint64_t wptr0 = 0x30ull, wptr1 = 0x40ull, wptr2 = 0x0ull;
    auto makeCtrl = [](volatile uint32_t *r, volatile uint64_t *w) {
        UmqControlBacking c{};
        c.rptrPhysPage = c.wptrPhysPage = 0x42000000ull;
        c.wptrPageOff  = 64u;
        c.rptrCpu      = r;
        c.wptrCpu      = w;
        return c;
    };
    auto makeIn = [](uint32_t qType) {
        rdna4n_umq_create_in in{};
        in.abi             = GARNET_NATIVE_ABI_VERSION;
        in.queue_type      = qType;
        in.ring_size_bytes = 65536u;
        in.ring_gpu_va     = 0x20000000ull;
        in.rptr_gpu_va     = 0x20020000ull;
        in.wptr_gpu_va     = 0x20020040ull;
        in.eop_gpu_va      = 0x20040000ull;
        return in;
    };

    rdna4n_umq_create_out out0{}, out1{}, out2{};
    check(mgr.createQueue(dev, gmc, mes, 0u, 0xB001ull, 100u, 0x100000000ull,
                          makeIn(RDNA4N_UMQ_TYPE_GFX), makeCtrl(&rptr0, &wptr0), &out0) == kIOReturnSuccess,
          "snapshot creates GFX queue on session 0");
    check(mgr.createQueue(dev, gmc, mes, 0u, 0xB001ull, 100u, 0x100000000ull,
                          makeIn(RDNA4N_UMQ_TYPE_COMPUTE), makeCtrl(&rptr1, &wptr1), &out1) == kIOReturnSuccess,
          "snapshot creates Compute queue on session 0");
    check(mgr.createQueue(dev, gmc, mes, 1u, 0xB002ull, 101u, 0x100001000ull,
                          makeIn(RDNA4N_UMQ_TYPE_GFX), makeCtrl(&rptr2, &wptr2), &out2) == kIOReturnSuccess,
          "snapshot creates GFX queue on session 1");

    // Advance watermarks via busy observers, then move wptr further without consuming.
    (void)mgr.anyQueueBusy(/*consumeProgress=*/true);
    (void)mgr.anyComputeQueueBusy(/*consumeProgress=*/true);
    wptr0 = 0x38ull;
    wptr1 = 0x58ull;

    RDNA4UmqSnapshot snap{};
    mgr.snapshotQueues(0u, &snap);
    check(snap.abi_version == RDNA4_UMQ_SNAPSHOT_ABI_VERSION &&
          snap.flags == RDNA4_UMQ_SNAP_FLAG_READY &&
          snap.gang_quantum_us == GARNET_UMQ_GANG_QUANTUM_US &&
          snap.next_start_index == RDNA4_UMQ_SNAPSHOT_END &&
          snap.entry_count == 3u &&
          snap.total_active == 3u &&
          snap.total_compute_mapped == 1u &&
          snap.total_gfx_mapped == 2u &&
          snap.total_tombstoned == 0u &&
          snap.total_unmap_unconfirmed == 0u,
          "snapshot reports active compute+gfx totals and ready flag");
    check(snap.entries[0].slot_index == 0u && snap.entries[0].session_slot == 0u &&
          snap.entries[0].queue_id == out0.queue_id &&
          snap.entries[0].queue_type == RDNA4N_UMQ_TYPE_GFX &&
          snap.entries[0].pid == -1 &&
          snap.entries[0].rptr == 0x10ull && snap.entries[0].wptr == 0x38ull &&
          snap.entries[0].last_observed_wptr == 0x30ull &&
          (snap.entries[0].flags & (RDNA4_UMQ_QFLAG_ACTIVE | RDNA4_UMQ_QFLAG_HW_MAPPED | RDNA4_UMQ_QFLAG_GART_MAPPED)) ==
              (RDNA4_UMQ_QFLAG_ACTIVE | RDNA4_UMQ_QFLAG_HW_MAPPED | RDNA4_UMQ_QFLAG_GART_MAPPED),
          "snapshot entry 0 reports live GFX rptr/wptr/lastObservedWptr and flags");
    check(snap.entries[1].slot_index == 1u && snap.entries[1].session_slot == 0u &&
          snap.entries[1].queue_id == out1.queue_id &&
          snap.entries[1].queue_type == RDNA4N_UMQ_TYPE_COMPUTE &&
          snap.entries[1].rptr == 0x20ull && snap.entries[1].wptr == 0x58ull &&
          snap.entries[1].last_observed_wptr == 0x40ull &&
          snap.entries[1].last_observed_compute_wptr == 0x40ull,
          "snapshot entry 1 reports live Compute rptr/wptr and compute watermark");

    // Tombstone session 2 via unanswered ADD_QUEUE, and mark active queues unmapUnconfirmed via S3 quiesce timeout.
    hw.nextAddRc = kIOReturnTimeout;
    rdna4n_umq_create_out outTomb{};
    check(mgr.createQueue(dev, gmc, mes, 2u, 0xB003ull, 102u, 0x100002000ull,
                          makeIn(RDNA4N_UMQ_TYPE_COMPUTE), makeCtrl(&rptr2, &wptr2), &outTomb) == kIOReturnTimeout,
          "unanswered ADD_QUEUE tombstones session 2 slot");
    hw.nextAddRc    = kIOReturnSuccess;
    hw.nextRemoveRc = hw.nextResetRc = kIOReturnTimeout;
    mgr.s3Quiesce(dev, mes);
    hw.nextRemoveRc = hw.nextResetRc = kIOReturnSuccess;

    mgr.snapshotQueues(0u, &snap);
    check((snap.flags & RDNA4_UMQ_SNAP_FLAG_S3_QUIESCED) != 0u &&
          (snap.flags & RDNA4_UMQ_SNAP_FLAG_READY) == 0u &&
          snap.total_active == 3u &&
          snap.total_tombstoned == 1u &&
          snap.total_unmap_unconfirmed == 3u &&
          snap.entry_count == 4u,
          "snapshot surfaces tombstoned inactive slot and S3 unmap-unconfirmed queues");
    check(snap.entries[0].slot_index == 0u &&
          (snap.entries[0].flags & (RDNA4_UMQ_QFLAG_ACTIVE | RDNA4_UMQ_QFLAG_UNMAP_UNCONFIRMED | RDNA4_UMQ_QFLAG_S3_QUIESCED)) ==
              (RDNA4_UMQ_QFLAG_ACTIVE | RDNA4_UMQ_QFLAG_UNMAP_UNCONFIRMED | RDNA4_UMQ_QFLAG_S3_QUIESCED) &&
          (snap.entries[0].flags & RDNA4_UMQ_QFLAG_HW_MAPPED) == 0u,
          "snapshot marks quiesced unconfirmed queue flags accurately");
    check(snap.entries[3].slot_index == 4u && snap.entries[3].session_slot == 2u &&
          (snap.entries[3].flags & RDNA4_UMQ_QFLAG_TOMBSTONED) != 0u &&
          (snap.entries[3].flags & RDNA4_UMQ_QFLAG_ACTIVE) == 0u &&
          snap.entries[3].pid == -1,
          "snapshot exposes tombstoned zombie slot even after slot release");

    mgr.quarantineOnHang();
    mgr.snapshotQueues(0u, &snap);
    check((snap.flags & RDNA4_UMQ_SNAP_FLAG_QUARANTINED) != 0u,
          "snapshot reports quarantine flag after hang");
    mgr.shutdown(dev, gmc, mes);

    // 2. Pagination across > RDNA4_UMQ_SNAPSHOT_MAX_ENTRIES (64 queues across 32 sessions).
    MesUmqManager pageMgr;
    pageMgr.setHwOps(ops);
    pageMgr.setGartHooks(gartHooks);
    check(pageMgr.init(dev, mes) == kIOReturnSuccess, "pagination manager initializes");
    for (uint32_t s = 0u; s < 32u; ++s) {
        rdna4n_umq_create_out oA{}, oB{};
        const uint64_t tok = 0xC000ull + s;
        check(pageMgr.createQueue(dev, gmc, mes, s, tok, 200u + s, 0x200000000ull + (uint64_t)s * 0x1000ull,
                                  makeIn(RDNA4N_UMQ_TYPE_GFX), makeCtrl(&rptr0, &wptr0), &oA) == kIOReturnSuccess &&
              pageMgr.createQueue(dev, gmc, mes, s, tok, 200u + s, 0x200000000ull + (uint64_t)s * 0x1000ull,
                                  makeIn(RDNA4N_UMQ_TYPE_COMPUTE), makeCtrl(&rptr1, &wptr1), &oB) == kIOReturnSuccess,
              "pagination creates 2 queues for session");
    }

    RDNA4UmqSnapshot page0{}, page1{}, pageEmpty{};
    pageMgr.snapshotQueues(0u, &page0);
    check(page0.entry_count == RDNA4_UMQ_SNAPSHOT_MAX_ENTRIES &&
          page0.total_active == 64u &&
          page0.total_gfx_mapped == 32u &&
          page0.total_compute_mapped == 32u &&
          page0.next_start_index == RDNA4_UMQ_SNAPSHOT_MAX_ENTRIES &&
          page0.entries[0].slot_index == 0u &&
          page0.entries[59].slot_index == 59u,
          "page 0 returns 60 entries and next_start_index=60 with full global totals");

    pageMgr.snapshotQueues(page0.next_start_index, &page1);
    check(page1.start_index == RDNA4_UMQ_SNAPSHOT_MAX_ENTRIES &&
          page1.entry_count == 4u &&
          page1.total_active == 64u &&
          page1.next_start_index == RDNA4_UMQ_SNAPSHOT_END &&
          page1.entries[0].slot_index == 60u &&
          page1.entries[3].slot_index == 63u,
          "page 1 returns remaining 4 entries and END sentinel");

    pageMgr.snapshotQueues(GARNET_UMQ_MAX_QUEUES, &pageEmpty);
    check(pageEmpty.entry_count == 0u &&
          pageEmpty.next_start_index == RDNA4_UMQ_SNAPSHOT_END &&
          pageEmpty.total_active == 64u,
          "out-of-range startIndex returns 0 entries with END sentinel and intact totals");

    pageMgr.shutdown(dev, gmc, mes);
}

// ---------------------------------------------------------------------------
// A.2 — Hybrid GFX12 SQ Shader Trap Handler, 2-Page TBA/TMA VA Reservation,
//        MES ADD_QUEUE trap_en/TBA wiring, and Decision 8 WS Exemption
// ---------------------------------------------------------------------------
static void test_sq_trap_va_reservation_words_mes_and_ws_exemption() {
    using namespace garnet_sq_trap;
    using namespace rdna4native::s1c;
    using namespace amdgpu;
    using namespace amdgpu::mes_umq;

    // 1. 2-page reserved GPU VA geometry (Page 0 RO+X TBA @ 0x3E000, Page 1 TMA @ 0x3F000).
    check(kSqTrapTbaVa == 0x3E000ull &&
          kSqTrapTmaVa == 0x3F000ull &&
          kSqTrapReservePages == 2u &&
          kSqTrapReserveBytes == 8192ull &&
          kSqTrapTbaVa == GARNET_UMQ_SQ_TRAP_TBA_VA &&
          kSqTrapTmaVa == GARNET_UMQ_SQ_TRAP_TMA_VA &&
          kSqTrapReserveEnd == kVaFirst,
          "2-page TBA/TMA VA reservation matches across sq_trap_pure, mes_umq_pure, and kVaFirst");

    // Collision rejection on Page 0 (TBA), Page 1 (TMA), spanning ranges, and wraparound.
    check(sq_trap_va_overlaps_reserved(kSqTrapTbaVa, kSqTrapPageBytes) &&
          sq_trap_va_overlaps_reserved(kSqTrapTmaVa, kSqTrapPageBytes) &&
          sq_trap_va_overlaps_reserved(kSqTrapTbaVa - 4096ull, 8192ull) &&
          sq_trap_va_overlaps_reserved(kSqTrapTmaVa, 8192ull) &&
          sq_trap_va_overlaps_reserved(0xFFFFFFFFFFFFF000ull, 8192ull) &&
          !sq_trap_va_overlaps_reserved(kVaFirst, kSqTrapPageBytes) &&
          !sq_trap_va_overlaps_reserved(0x2000ull, 0x38000ull),
          "sq_trap_va_overlaps_reserved catches TBA, TMA, partial overlaps, and wraparound");

    // Userspace VA_OP_MAP/UNMAP/CLEAR/REPLACE MUST fail closed on TBA/TMA pages.
    for (uint32_t op = RDNA4N_VA_OP_MAP; op <= RDNA4N_VA_OP_REPLACE; ++op) {
        const uint32_t handle = (op == RDNA4N_VA_OP_CLEAR) ? 0u : 1u;
        const uint32_t flags  = (op == RDNA4N_VA_OP_CLEAR) ? 0u
                                                           : (RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_EXECUTABLE);
        check(gemva_check(op, handle, 0u, flags, kSqTrapTbaVa, 0ull, 4096ull, 0ull, 0u, 0u, 0ull).rc == kBadArg,
              "gemva_check rejects userspace op targeting reserved TBA Page 0");
        check(gemva_check(op, handle, 0u, flags, kSqTrapTmaVa, 0ull, 4096ull, 0ull, 0u, 0u, 0ull).rc == kBadArg,
              "gemva_check rejects userspace op targeting reserved TMA Page 1");
        check(gemva_check(op, handle, 0u, flags, kSqTrapTbaVa, 0ull, 8192ull, 0ull, 0u, 0u, 0ull).rc == kBadArg,
              "gemva_check rejects userspace op spanning TBA+TMA");
        check(gemva_check(op, handle, 0u, flags, kVaFirst, 0ull, 4096ull, 0ull, 0u, 0u, 0ull).rc == kOk,
              "gemva_check allows userspace op cleanly at kVaFirst (0x40000)");
    }

    // UMQ VA validator rejects TBA/TMA and anything below GARNET_UMQ_USER_VA_MIN.
    check(!garnet_umq_va_ok(kSqTrapTbaVa, GARNET_UMQ_PAGE_BYTES, GARNET_UMQ_PAGE_BYTES) &&
          !garnet_umq_va_ok(kSqTrapTmaVa, GARNET_UMQ_PAGE_BYTES, GARNET_UMQ_PAGE_BYTES) &&
          !garnet_umq_va_ok(0x3D000ull, GARNET_UMQ_PAGE_BYTES, 16384ull) &&
          garnet_umq_va_ok(GARNET_UMQ_USER_VA_MIN, GARNET_UMQ_PAGE_BYTES, GARNET_UMQ_PAGE_BYTES),
          "garnet_umq_va_ok rejects reserved TBA/TMA pages and allows user VAs >= 0x40000");

    // 2. GFX12 first-level trap handler machine words (llvm-mc -mcpu=gfx1201 verified).
    check(kSqTrapHandlerWordCount == 22u &&
          kSqTrapHandlerWords[0]  == 0xb8f8f804u && // s_getreg_b32 ttmp12, HW_REG_WAVE_STATE_PRIV
          kSqTrapHandlerWords[1]  == 0xb8eff811u && // s_getreg_b32 ttmp3,  HW_REG_WAVE_EXCP_FLAG_PRIV
          kSqTrapHandlerWords[2]  == 0x8b6eff6fu && // s_and_b32 ttmp2, ttmp3, 0xc0
          kSqTrapHandlerWords[3]  == 0x000000c0u && // ILLEGAL_INST | HOST_TRAP
          kSqTrapHandlerWords[8]  == 0xb96e0111u && // clear MEM_VIOL bit 4
          kSqTrapHandlerWords[15] == 0xbe804a6cu && // s_rfe_b64 [ttmp0, ttmp1]
          kSqTrapHandlerWords[16] == 0xb8eef802u && // s_getreg_b32 ttmp2, HW_REG_WAVE_STATUS
          kSqTrapHandlerWords[17] == 0xbf0c9b6eu && // s_bitcmp0_b32 ttmp2, 27 (MUST_EXPORT)
          kSqTrapHandlerWords[19] == 0xf8000800u && // exp mrt0 off, off, off, off done
          kSqTrapHandlerWords[21] == 0xbfb00000u,   // s_endpgm
          "GFX12 trap handler encodes exact verified machine words");

    uint32_t trapPage[kSqTrapPageDwords] {};
    sq_trap_fill_page(trapPage);
    bool padOk = true;
    for (uint32_t i = 0u; i < kSqTrapPageDwords; ++i) {
        const uint32_t want = (i < kSqTrapHandlerWordCount) ? kSqTrapHandlerWords[i] : kSqTrapEndpgmWord;
        if (trapPage[i] != want) { padOk = false; break; }
    }
    check(padOk, "sq_trap_fill_page copies 22 words and pads remaining 4 KiB with s_endpgm");

    // 3. Register encoders, boot-arg kill-switch, and Decision 8 WS exemption.
    check(sq_shader_tba_lo(kSqTrapTbaVa) == 0x000003E0u &&
          sq_shader_tba_hi(kSqTrapTbaVa, true) == 0x80000000u &&
          sq_shader_tba_hi(kSqTrapTbaVa, false) == 0x00000000u &&
          sq_shader_tba_hi(0x00007F000003E000ull, true) == 0x8000007Fu,
          "SQ_SHADER_TBA_LO/HI encoders shift by 8/40 and set TRAP_EN bit 31");
    check(sq_cmd_host_trap_vmid(0u) == 0u &&
          sq_cmd_host_trap_vmid(16u) == 0u &&
          sq_cmd_host_trap_vmid(9u) == (5u | (1u << 4) | (1u << 7) | (1u << 8) | (9u << 28)) &&
          kGrbmGfxIndexBroadcastAll == (7u << 29),
          "SQ_CMD encoder rejects VMID 0/16 and encodes CMD=5 MODE=1 CHECK_VMID=1 VMID<<28");
    check(sq_trap_boot_enabled(false, 0u) &&
          sq_trap_boot_enabled(true, 1u) &&
          !sq_trap_boot_enabled(true, 0u),
          "garnet-sq-trap defaults ON and honors =0 kill-switch");

    // Decision 8: WindowServer (ownerIsWs / VMID 8) strictly exempt from aborted-fence reporting.
    check(!sq_trap_should_report_aborted_fence(true, true, 8u) &&
          !sq_trap_should_report_aborted_fence(true, false, 8u) &&
          !sq_trap_should_report_aborted_fence(true, true, 10u) &&
          !sq_trap_should_report_aborted_fence(true, false, 0u) &&
          !sq_trap_should_report_aborted_fence(false, false, 10u) &&
          sq_trap_should_report_aborted_fence(true, false, 10u) &&
          sq_trap_should_report_aborted_fence(true, false, 2u),
          "Decision 8: aborted-fence timeout strictly exempts WindowServer/VMID 8 and VMID 0");
    uint64_t abortedSeq = 42ull;
    check(!sq_trap_consume_aborted_fence(&abortedSeq, 42ull, /*isWs=*/true) && abortedSeq == 42ull,
          "WS waiter never consumes or reports aborted-fence timeout");
    check(!sq_trap_consume_aborted_fence(&abortedSeq, 41ull, /*isWs=*/false) && abortedSeq == 42ull,
          "older fence before abortedSeq does not trigger false timeout");
    check(sq_trap_consume_aborted_fence(&abortedSeq, 42ull, /*isWs=*/false) && abortedSeq == 0ull,
          "guilty non-WS client consumes aborted-fence timeout once");
    check(!sq_trap_consume_aborted_fence(&abortedSeq, 43ull, /*isWs=*/false),
          "subsequent non-WS waits succeed cleanly after one-shot consumption");

    // 4. MesUmqManager populates MESAddQueueInput.trap_en & trap_handler_addr (default ON vs =0).
    std::vector<uint8_t> fakeBar0(16u * 1024u * 1024u, 0u);
    DeviceContext dev{};
    dev.bar0     = fakeBar0.data();
    dev.bar0Size = fakeBar0.size();
    dev.bar2Size = 1024ull * 1024ull;
    GMCContext gmc{};
    gmc.vram_start = 0x8000000000ull;
    gmc.vram_alloc.init(gmc.vram_start, fakeBar0.size());
    MESContext mes{};

    FakeUmqHw hw{};
    FakeUmqGart gart{};
    MesUmqHwOps ops{};
    ops.addQueue = [](void *c, const MESAddQueueInput &a) -> kern_return_t {
        auto *h = static_cast<FakeUmqHw *>(c);
        h->adds.push_back(a);
        return kIOReturnSuccess;
    };
    ops.resetQueue = [](void *, uint32_t, uint32_t, uint64_t) -> kern_return_t {
        return kIOReturnSuccess;
    };
    ops.removeQueue = [](void *, uint32_t, uint32_t, uint32_t, uint32_t, uint64_t, uint32_t) -> kern_return_t {
        return kIOReturnSuccess;
    };
    ops.gfxOffCtrl = [](void *, bool) -> kern_return_t { return kIOReturnSuccess; };
    ops.ctx         = &hw;
    MesUmqGartHooks gartHooks{};
    gartHooks.mapPage = [](void *c, uint64_t mc, uint64_t pa) -> kern_return_t {
        static_cast<FakeUmqGart *>(c)->mapped[mc] = pa;
        return kIOReturnSuccess;
    };
    gartHooks.unmapPage = [](void *c, uint64_t mc) {
        static_cast<FakeUmqGart *>(c)->mapped.erase(mc);
    };
    gartHooks.ctx       = &gart;
    gartHooks.baseMc    = FakeUmqGart::kBaseMc;

    uint32_t rptr = 0u;
    uint64_t wptr = 0ull;
    UmqControlBacking ctrl{ 0x50000000ull, 0u, 0x50001000ull, 0u, &rptr, &wptr };
    rdna4n_umq_create_in in{};
    in.abi             = GARNET_NATIVE_ABI_VERSION;
    in.queue_type      = RDNA4N_UMQ_TYPE_GFX;
    in.ring_size_bytes = 65536u;
    in.ring_gpu_va     = 0x20000000ull;
    in.rptr_gpu_va     = 0x20020000ull;
    in.wptr_gpu_va     = 0x20020040ull;

    // Default ON: MES_ADD_QUEUE receives trap_en=true and trap_handler_addr=0x3E000.
    {
        MesUmqManager mgr;
        mgr.setHwOps(ops);
        mgr.setGartHooks(gartHooks);
        check(mgr.init(dev, mes) == kIOReturnSuccess, "UMQ manager default-ON initializes");
        rdna4n_umq_create_out out{};
        check(mgr.createQueue(dev, gmc, mes, 0u, 0xD001ull, 501u, 0x300000000ull, in, ctrl, &out) == kIOReturnSuccess &&
              hw.adds.size() == 1u &&
              hw.adds[0].trap_en &&
              hw.adds[0].trap_handler_addr == kSqTrapTbaVa,
              "UMQ MES_ADD_QUEUE sets trap_en=true and trap_handler_addr=0x3E000 by default");
        mgr.shutdown(dev, gmc, mes);
    }

    // garnet-sq-trap=0 kill-switch: MES_ADD_QUEUE receives trap_en=false and trap_handler_addr=0.
    hw.adds.clear();
    {
        MesUmqManager mgr;
        mgr.setHwOps(ops);
        mgr.setGartHooks(gartHooks);
        mgr.setSqTrapConfig(false, 0ull);
        check(mgr.init(dev, mes) == kIOReturnSuccess, "UMQ manager trap-off initializes");
        rdna4n_umq_create_out out{};
        check(mgr.createQueue(dev, gmc, mes, 0u, 0xD002ull, 502u, 0x300000000ull, in, ctrl, &out) == kIOReturnSuccess &&
              hw.adds.size() == 1u &&
              !hw.adds[0].trap_en &&
              hw.adds[0].trap_handler_addr == 0ull,
              "UMQ MES_ADD_QUEUE clears trap_en and trap_handler_addr when garnet-sq-trap=0");
        mgr.shutdown(dev, gmc, mes);
    }
}

int main() {
    test_mes_umq_unconfirmed_add_retains_backing();
    test_mes_umq_names_stuck_session();
    test_mes_umq_snapshot_pagination_and_zombies();
    test_sq_trap_va_reservation_words_mes_and_ws_exemption();
    test_ro_seqno_page_and_bar2_refusal();
    test_timeline_monotonic_export_hol_dos_and_pm4();
    test_mach_coalescing_and_concurrent_client_close_drain();
    test_timeline_ring_reset_completion();
    test_timeline_issue18_orphan_refcount_and_producer_admission();
    test_vram_pressure_watermarks_all_skus();
    test_timeline_retiring_wb_slot_and_async_non_reentrancy();
    test_sdma_timeline_deferral_mask_and_retry();
    test_mes_umq_exclusive_doorbell_pages();
    test_vcn5_multi_concurrent_queue_and_quarantine();
    test_timeline_ro_counter_page();

    std::printf("kernel_tiers_test: %d/%d checks passed\n", gChecks - gFailures, gChecks);
    return gFailures ? 1 : 0;
}
