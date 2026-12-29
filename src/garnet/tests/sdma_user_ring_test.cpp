// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host ASan+UBSan regression suite for User-Space SDMA Transfer Rings & Cross-Queue Async DMA.

#include "sdma_user_ring.hpp"
#include "amdgpu_smu.h"
#include "nbif_v6_3_1.h"
#include "rdna4_vmid_pool.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace amdgpu;
using namespace amdgpu::sdma_user;

namespace amdgpu {
void rdna4_logf(const char *, ...) {}
void smu_idle_dpm_note_activity(bool, bool) {}
static uint32_t gGfxOffGuardEnterCount = 0u;
static uint32_t gGfxOffGuardExitCount  = 0u;
ScopedGfxOffGuard::ScopedGfxOffGuard(const DeviceContext &dev, bool active)
    : dev_(active ? &dev : nullptr), acquired_(active), status_(kIOReturnSuccess) {
    if (active) ++gGfxOffGuardEnterCount;
}
ScopedGfxOffGuard::~ScopedGfxOffGuard() {
    (void)dev_;
    if (acquired_) ++gGfxOffGuardExitCount;
}

static uint64_t gFakeSysmemBus = 0x200000000ull;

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
    if (gmc.inited && gmc.gart_pt_bus != 0ull && gmc.gart_size != 0ull) {
        const uint64_t off = gmc.gart_bump_offset;
        const uint64_t aligned = (size + kAMDGPUGPUPageSize - 1ull) & ~(kAMDGPUGPUPageSize - 1ull);
        if (off + aligned > gmc.gart_size) return kIOReturnNoSpace;
        const uint64_t pteOff = gmc.gart_pt_vram_offset + (off / kAMDGPUGPUPageSize) * 8ull;
        const uint64_t pte = (busAddr & ~0xFFFULL) | PTEFlags::SYSMEM_RW;
        WBAR0_64_WC(dev, pteOff, pte);
        gmc.gart_bump_offset += aligned;
        if (outGpuVa) *outGpuVa = gmc.gart_start + off;
        return kIOReturnSuccess;
    }
    if (outGpuVa) *outGpuVa = busAddr;
    return kIOReturnSuccess;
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

struct TestRig {
    static constexpr uint32_t kBar0Bytes = 2u * 1024u * 1024u;
    static constexpr uint32_t kBar2Bytes = 16u * 1024u;
    static constexpr uint32_t kFlushReg  = 0x0FE0u;

    std::vector<uint32_t> regs;
    std::vector<uint8_t> bar0;
    std::vector<uint8_t> bar2;
    DeviceContext dev {};
    GMCContext gmc {};
    SDMAContext sdma {};
    uint32_t fakeWb[kSDMAWBPageBytes / 4u] {};

    void setup(uint8_t gcMaj, uint8_t gcMin, uint8_t gcRev, uint32_t numEngines) {
        regs.assign(0x10000u, 0u);
        bar0.assign(kBar0Bytes, 0u);
        bar2.assign(kBar2Bytes, 0u);
        dev = DeviceContext{};
        sdma = SDMAContext{};

        dev.rmmio = regs.data();
        dev.rmmioSize = regs.size() * sizeof(uint32_t);
        dev.bar0 = bar0.data();
        dev.bar0Size = bar0.size();
        dev.bar2 = bar2.data();
        dev.bar2Size = bar2.size();
        dev.vramSizeBytes = kBar0Bytes;
        dev.vramLimit = kBar0Bytes;
        dev.vramMcBase = 0x8000000000ull;

        dev.ip.version[static_cast<int>(IPBlock::GC)] = { gcMaj, gcMin, gcRev };
        dev.ip.version[static_cast<int>(IPBlock::NBIO)] = { 6u, 3u, 1u };
        dev.ip.setBase(IPBlock::GC, 0, 0x1000u);
        dev.ip.setBase(IPBlock::GC, 1, 0x2000u);
        dev.ip.setBase(IPBlock::NBIO, 2, 0x100u);
        if (numEngines >= 2u) {
            dev.ip.setBase(IPBlock::SDMA1, 0, 0x1600u);
        }
        regs[0x100u + NBIORegs::BIF_BX0_REMAP_HDP_MEM_FLUSH_CNTL] = kFlushReg * 4u;

        // soc24 doorbell map matching amdgpu_doorbell.cpp.
        dev.doorbell.index.sdma_engine[0] = 0x100u;
        dev.doorbell.index.sdma_engine[1] = 0x10Au;
        dev.doorbell.index.sdma_doorbell_range = 20u;

        gmc.vram_start = dev.vramMcBase;
        gmc.vram_alloc.init(dev.vramMcBase, kBar0Bytes);

        for (uint32_t i = 0u; i < kSDMAInstanceCount; ++i) {
            sdma.instance_present[i] = (i < numEngines);
            sdma.instance[i].instance = i;
            sdma.instance[i].inited = (i < numEngines);
            sdma.instance[i].enabled = (i < numEngines);
            sdma.instance[i].wb_cpu = fakeWb;
            sdma.instance[i].doorbell_index = dev.doorbell.index.sdma_engine[i] << 1;
        }
    }

    uint32_t qreg(uint32_t instance, uint32_t queue, uint32_t reg) const {
        return sdma_reg_offset(dev, instance, reg + queue * kSDMA_QUEUE_STRIDE);
    }

    uint32_t ringDword(const SdmaSlotRuntime &rt, uint64_t dwIdx) const {
        const uint32_t slot = static_cast<uint32_t>(dwIdx & rt.ring_ptr_mask);
        uint32_t v = 0u;
        std::memcpy(&v, bar0.data() + rt.ring_vram_off + static_cast<uint64_t>(slot) * 4ull, 4u);
        return v;
    }

    uint64_t readDoorbell64(uint32_t dbDword) const {
        uint64_t v = 0ull;
        std::memcpy(&v, bar2.data() + static_cast<uint64_t>(dbDword) * 4ull, 8u);
        return v;
    }
};

static void test_multi_sku_slot_gating() {
    // Pin exact GC 12.0.0 SDMA QUEUE1/2 MMIO offsets (0x58 dword stride across both instances).
    check(kSDMA_QUEUE_STRIDE == 0x58u, "SDMA v7.0 queue register stride is 0x58 dwords");
    check(kSDMARegOffsets_gc_12_0_0.QUEUE0_RB_CNTL + kSDMA_QUEUE_STRIDE == 0x00d8u &&
          kSDMARegOffsets_gc_12_0_0.QUEUE0_IB_CNTL + kSDMA_QUEUE_STRIDE == 0x00e1u &&
          kSDMARegOffsets_gc_12_0_0.QUEUE0_DOORBELL + kSDMA_QUEUE_STRIDE == 0x00e7u &&
          kSDMARegOffsets_gc_12_0_0.QUEUE0_DOORBELL_OFFSET + kSDMA_QUEUE_STRIDE == 0x00e9u &&
          kSDMARegOffsets_gc_12_0_0.QUEUE0_RB_WPTR_POLL_ADDR_LO + kSDMA_QUEUE_STRIDE == 0x00f0u &&
          kSDMARegOffsets_gc_12_0_0.QUEUE0_MINOR_PTR_UPDATE + kSDMA_QUEUE_STRIDE == 0x00f3u,
          "SDMA0 QUEUE1 offsets match gc_12_0_0_offset.h (0x00d8..0x00f3)");
    check(kSDMARegOffsets_gc_12_0_0.QUEUE0_RB_CNTL + 2u * kSDMA_QUEUE_STRIDE == 0x0130u &&
          kSDMARegOffsets_gc_12_0_0.QUEUE0_RB_CNTL + kSDMA1_REG_OFFSET + kSDMA_QUEUE_STRIDE == 0x06d8u &&
          kSDMARegOffsets_gc_12_0_0.QUEUE0_RB_CNTL + kSDMA1_REG_OFFSET + 2u * kSDMA_QUEUE_STRIDE == 0x0730u,
          "SDMA0 QUEUE2 and SDMA1 QUEUE1/2 offsets match gc_12_0_0_offset.h");

    check(garnet_sdma_engine_count_for_sku(0x0c0000u, false) == 1u,
          "Navi 44 (GC 12.0.0) reports 1 SDMA engine");
    check(garnet_sdma_engine_count_for_sku(0x0c0001u, true) == 2u,
          "Navi 48 (GC 12.0.1) reports 2 SDMA engines");
    check(garnet_sdma_engine_count_for_sku(0x0b0000u, false) == 0u,
          "Unknown GC without SDMA1 fails closed to 0 engines");

    check(garnet_sdma_max_user_slots(0x0c0000u, 1u) == 2u,
          "Navi 44 exposes 2 extra SDMA queues (SDMA0 Q1/Q2)");
    check(garnet_sdma_max_user_slots(0x0c0001u, 2u) == 4u,
          "Navi 48 exposes 4 extra SDMA queues (SDMA0/1 Q1/Q2)");
    check(garnet_sdma_max_user_slots(0x0c0001u, 0u) == 0u,
          "Zero present SDMA engines fails closed to 0 slots");

    // A session without a slot learns up front that its copies cannot run on SDMA.
    GarnetSdmaSlotPool full{};
    full.active_slots = 2u;
    full.slots[0].leased = true;
    full.slots[0].session_token = 0x11ull;
    full.slots[0].mode_flags = GARNET_SDMA_RING_F_KERNEL_ASYNC;
    check(garnet_sdma_pool_has_slot_for(&full, 0x22ull), "a free slot can still be leased");
    full.slots[1].unresolved_fence = true;
    check(garnet_sdma_pool_has_slot_for(&full, 0x11ull) && !garnet_sdma_pool_has_slot_for(&full, 0x22ull),
          "only the holder can submit once no slot is free");

    // Hardware manager Navi 44 (2 slots) vs Navi 48 (4 slots).
    TestRig rig44;
    rig44.setup(12u, 0u, 0u, 1u);
    SdmaUserRingManager mgr44;
    check(mgr44.init(rig44.dev, rig44.sdma) == kIOReturnSuccess, "Navi 44 manager init succeeds");
    check(mgr44.activeSlots() == 2u, "Navi 44 manager exposes exactly 2 slots");

    garnet_sdma_query_out q44{};
    check(mgr44.queryCaps(rig44.dev, &q44) == kIOReturnSuccess &&
          q44.sdma_instances == 1u && q44.num_queues == 2u && q44.sdma_ip_version == 0x070000u &&
          q44.flags == GARNET_SDMA_RING_F_KERNEL_ASYNC &&
          (q44.flags & GARNET_SDMA_RING_F_DIRECT_USER) == 0u,
          "Navi 44 queryCaps reports 1 engine, 2 queues, SDMA 7.0.0, KERNEL_ASYNC only (NO DIRECT_USER)");

    // NBIF 6.3.1 security invariant: DIRECT_USER (BAR2 mmap) MUST fail closed permanently.
    garnet_sdma_ring_alloc_in duBad{};
    duBad.abi = RDNA4N_ABI_VERSION;
    duBad.ring_size_bytes = 16384u;
    duBad.preferred_slot = GARNET_SDMA_SLOT_ANY;
    duBad.flags = GARNET_SDMA_RING_F_DIRECT_USER;
    duBad.ring_gpu_va = 0x40000000ull;
    duBad.wb_gpu_va = 0x40080000ull;
    garnet_sdma_ring_alloc_out duBadOut{};
    check(mgr44.allocUserRing(rig44.dev, rig44.gmc, 0x101ull, 2u, duBad, &duBadOut) == kSdmaKrNotPermitted,
          "DIRECT_USER ring allocation fails closed with kSdmaKrNotPermitted (BAR2 Page 0 protection)");

    garnet_sdma_ring_alloc_in ain{};
    ain.abi = RDNA4N_ABI_VERSION;
    ain.ring_size_bytes = 16384u;
    ain.preferred_slot = GARNET_SDMA_SLOT_ANY;
    ain.flags = GARNET_SDMA_RING_F_KERNEL_ASYNC;

    garnet_sdma_ring_alloc_out aout[3]{};
    check(mgr44.allocUserRing(rig44.dev, rig44.gmc, 0x101ull, 2u, ain, &aout[0]) == kIOReturnSuccess,
          "Navi 44 leases KERNEL_ASYNC slot 0 (SDMA0 Q1)");
    check(aout[0].slot_index == 0u && aout[0].sdma_instance == 0u && aout[0].sdma_queue == 1u &&
          aout[0].doorbell_dword_index == 0u && aout[0].doorbell_bar2_page_offset == 0ull &&
          aout[0].doorbell_page_in_offset == 0u && aout[0].vmid == 2u,
          "Navi 44 slot 0 metadata matches SDMA0 Q1 and zeroes exported BAR2 doorbell offsets");
    check(mgr44.allocUserRing(rig44.dev, rig44.gmc, 0x101ull, 2u, ain, &aout[1]) == kIOReturnSuccess,
          "Navi 44 leases KERNEL_ASYNC slot 1 (SDMA0 Q2)");
    check(aout[1].slot_index == 1u && aout[1].sdma_instance == 0u && aout[1].sdma_queue == 2u &&
          aout[1].doorbell_dword_index == 0u && aout[1].doorbell_bar2_page_offset == 0ull,
          "Navi 44 slot 1 metadata matches SDMA0 Q2 with zeroed BAR2 doorbell offsets");
    check(mgr44.allocUserRing(rig44.dev, rig44.gmc, 0x101ull, 2u, ain, &aout[2]) == kSdmaKrNoResources,
          "Navi 44 rejects 3rd lease with kSdmaKrNoResources");
    mgr44.shutdown(rig44.dev, rig44.gmc);

    TestRig rig48;
    rig48.setup(12u, 0u, 1u, 2u);
    SdmaUserRingManager mgr48;
    check(mgr48.init(rig48.dev, rig48.sdma) == kIOReturnSuccess, "Navi 48 manager init succeeds");
    check(mgr48.activeSlots() == 4u, "Navi 48 manager exposes 4 slots");

    garnet_sdma_query_out q48{};
    check(mgr48.queryCaps(rig48.dev, &q48) == kIOReturnSuccess &&
          q48.sdma_instances == 2u && q48.num_queues == 4u && q48.sdma_ip_version == 0x070001u &&
          q48.flags == GARNET_SDMA_RING_F_KERNEL_ASYNC,
          "Navi 48 queryCaps reports 2 engines, 4 queues, SDMA 7.0.1, KERNEL_ASYNC only");

    const uint32_t expectedInst[4] = { 0u, 0u, 1u, 1u };
    const uint32_t expectedQ[4] = { 1u, 2u, 1u, 2u };
    for (uint32_t s = 0u; s < 4u; ++s) {
        garnet_sdma_ring_alloc_out out{};
        check(mgr48.allocUserRing(rig48.dev, rig48.gmc, 0x200ull + s, s + 1u, ain, &out) == kIOReturnSuccess,
              "Navi 48 leases all 4 extra KERNEL_ASYNC slots");
        check(out.slot_index == s && out.sdma_instance == expectedInst[s] &&
              out.sdma_queue == expectedQ[s],
              "Navi 48 slot hardware mapping matches kSDMAExtSlots[]");
        check(out.doorbell_bar2_page_offset == 0ull &&
              out.doorbell_page_in_offset == 0u &&
              out.doorbell_dword_index == 0u &&
              out.wb_rptr_offset == GARNET_SDMA_WB_RPTR_OFFSET &&
              out.wb_wptr_offset == GARNET_SDMA_WB_WPTR_OFFSET &&
              out.wb_fence_offset == GARNET_SDMA_WB_FENCE_OFFSET &&
              out.wb_timestamp_offset == GARNET_SDMA_WB_TIMESTAMP_OFFSET,
              "Navi 48 KERNEL_ASYNC ring keeps BAR2 doorbell private and exports WB layout");
    }
    garnet_sdma_ring_alloc_out extra{};
    check(mgr48.allocUserRing(rig48.dev, rig48.gmc, 0x299ull, 5u, ain, &extra) == kSdmaKrNoResources,
          "Navi 48 rejects 5th lease");
    mgr48.shutdown(rig48.dev, rig48.gmc);
}

static void test_privilege_vmid_session_and_bounds() {
    TestRig rig;
    rig.setup(12u, 0u, 1u, 2u);
    SdmaUserRingManager mgr;
    check(mgr.init(rig.dev, rig.sdma) == kIOReturnSuccess, "init for privilege/bounds checks");

    garnet_sdma_ring_alloc_in in{};
    in.abi = RDNA4N_ABI_VERSION;
    in.ring_size_bytes = 32768u;
    in.preferred_slot = 0u;
    in.flags = GARNET_SDMA_RING_F_KERNEL_ASYNC;
    garnet_sdma_ring_alloc_out out{};

    // Mutually exclusive mode flags validation + permanent DIRECT_USER refusal.
    in.flags = 0u;
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 3u, in, &out) == kIOReturnBadArgument,
          "zero mode flags refused");
    in.flags = GARNET_SDMA_RING_F_DIRECT_USER;
    in.ring_gpu_va = 0x60000000ull;
    in.wb_gpu_va   = 0x60100000ull;
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 3u, in, &out) == kSdmaKrNotPermitted,
          "DIRECT_USER permanently refused with kSdmaKrNotPermitted");
    in.flags = GARNET_SDMA_RING_F_DIRECT_USER | GARNET_SDMA_RING_F_KERNEL_ASYNC;
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 3u, in, &out) == kSdmaKrNotPermitted,
          "combined DIRECT_USER | KERNEL_ASYNC flags refused");
    in.flags = GARNET_SDMA_RING_F_KERNEL_ASYNC;
    // KERNEL_ASYNC rejects caller-supplied user VAs (must be 0).
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 3u, in, &out) == kIOReturnBadArgument,
          "KERNEL_ASYNC rejects non-zero user ring_gpu_va/wb_gpu_va");
    in.ring_gpu_va = 0ull;
    in.wb_gpu_va   = 0ull;

    // VMID 0 and >15 must fail closed.
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 0u, in, &out) == kSdmaKrNotPrivileged,
          "VMID 0 is refused for user SDMA ring");
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 16u, in, &out) == kSdmaKrNotPrivileged,
          "VMID 16 is refused for user SDMA ring");

    // Non-power-of-2 and out-of-range ring sizes.
    in.ring_size_bytes = 24576u;
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 3u, in, &out) == kIOReturnBadArgument,
          "non-power-of-2 ring size refused");
    in.ring_size_bytes = 8192u;
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 3u, in, &out) == kIOReturnBadArgument,
          "sub-16 KiB ring size refused");
    in.ring_size_bytes = 512u * 1024u;
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 3u, in, &out) == kIOReturnBadArgument,
          ">256 KiB ring size refused");
    in.ring_size_bytes = 32768u;

    // Session token 0 refused.
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0ull, 3u, in, &out) == kSdmaKrNotPermitted,
          "zero session token refused");

    // Valid KERNEL_ASYNC lease on VMID 7: verify HW registers enforce RB_PRIV=1, RB_VMID=0,
    // IB_ENABLE=1, kernel-internal BAR2 doorbell 0x202, and zeroed userspace BAR2 export.
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0xA11CEull, 7u, in, &out) == kIOReturnSuccess,
          "valid VMID 7 KERNEL_ASYNC ring succeeds");
    const SDMARegOffsets &t = sdma_regs(rig.dev);
    const uint32_t rbCntl = rig.regs[rig.qreg(0u, 1u, t.QUEUE0_RB_CNTL)];
    const uint32_t ibCntl = rig.regs[rig.qreg(0u, 1u, t.QUEUE0_IB_CNTL)];
    const uint32_t dbReg  = rig.regs[rig.qreg(0u, 1u, t.QUEUE0_DOORBELL)];
    const uint32_t dbOff  = rig.regs[rig.qreg(0u, 1u, t.QUEUE0_DOORBELL_OFFSET)];
    check(REG_GET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_PRIV) == 1u &&
          REG_GET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_VMID) == 0u,
          "KERNEL_ASYNC SDMA queue enforces RB_PRIV=1, RB_VMID=0");
    check(out.doorbell_bar2_page_offset == 0ull && out.doorbell_page_in_offset == 0u &&
          out.doorbell_dword_index == 0u,
          "KERNEL_ASYNC lease never exports BAR2 doorbell offsets to userspace");
    check(rig.gmc.vram_alloc.bytes_used() >= 32768ull,
          "KERNEL_ASYNC lease allocates VMID-0 ring VRAM");
    check(REG_GET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_ENABLE) == 1u &&
          REG_GET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RPTR_WRITEBACK_ENABLE) == 1u &&
          REG_GET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, MCU_WPTR_POLL_ENABLE) == 1u,
          "SDMA queue enables RB, RPTR writeback, and MCU WPTR poll");
    check(REG_GET_FIELD(ibCntl, SDMA0_SDMA_QUEUE0_IB_CNTL, IB_ENABLE) == 1u,
          "SDMA queue sets IB_ENABLE=1");
    check(REG_GET_FIELD(dbReg, SDMA0_SDMA_QUEUE0_DOORBELL, ENABLE) == 1u &&
          REG_GET_FIELD(dbOff, SDMA0_SDMA_QUEUE0_DOORBELL_OFFSET, OFFSET) == 0x202u,
          "kernel-private SDMA queue programs BAR2 doorbell 0x202");

    // Foreign session cannot free slot 0.
    check(mgr.freeUserRing(rig.dev, rig.gmc, 0xB0Bull, 0u) == kSdmaKrNotPermitted,
          "foreign session cannot release another session's ring");
    check(mgr.poolState().slots[0].leased, "slot 0 remains leased after foreign free attempt");

    // Second session leases slot 1 as KERNEL_ASYNC on VMID 8; verify per-session WB snapshot isolation!
    garnet_sdma_ring_alloc_in kaIn{};
    kaIn.abi = RDNA4N_ABI_VERSION;
    kaIn.ring_size_bytes = 32768u;
    kaIn.preferred_slot = 1u;
    kaIn.flags = GARNET_SDMA_RING_F_KERNEL_ASYNC;
    garnet_sdma_ring_alloc_out outB{};
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0xB0Bull, 8u, kaIn, &outB) == kIOReturnSuccess,
          "session B leases KERNEL_ASYNC slot 1");
    rdna4n_cs_ib snapIb{};
    snapIb.va_start = 0x1000000ull;
    snapIb.ib_bytes = 32u;
    snapIb.ip_type = GARNET_HW_IP_SDMA;
    CrossQueueFenceMap snapMap{};
    garnet_sdma_submit_in subA{}, subB{};
    subA.abi = RDNA4N_ABI_VERSION; subA.slot_index = 0u; subA.num_ibs = 1u;
    subB.abi = RDNA4N_ABI_VERSION; subB.slot_index = 1u; subB.num_ibs = 1u;
    garnet_sdma_submit_out soutA{}, soutB{};
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0xA11CEull, 7u, subA, &snapIb, snapMap, &soutA) == kIOReturnSuccess &&
          mgr.submitAsyncIb(rig.dev, rig.gmc, 0xB0Bull, 8u, subB, &snapIb, snapMap, &soutB) == kIOReturnSuccess,
          "sessions A and B submit async IBs on their isolated SDMA slots");
    *reinterpret_cast<volatile uint64_t *>(
        static_cast<uint8_t *>(mgr.slotRuntime(0u).wb_cpu) + GARNET_SDMA_WB_RPTR_OFFSET) = 0x120ull;
    *reinterpret_cast<volatile uint32_t *>(
        static_cast<uint8_t *>(mgr.slotRuntime(0u).wb_cpu) + GARNET_SDMA_WB_FENCE_OFFSET) =
        static_cast<uint32_t>(garnet_seq_raw(soutA.seqno));
    *reinterpret_cast<volatile uint64_t *>(
        static_cast<uint8_t *>(mgr.slotRuntime(1u).wb_cpu) + GARNET_SDMA_WB_RPTR_OFFSET) = 0x240ull;
    *reinterpret_cast<volatile uint32_t *>(
        static_cast<uint8_t *>(mgr.slotRuntime(1u).wb_cpu) + GARNET_SDMA_WB_FENCE_OFFSET) =
        static_cast<uint32_t>(garnet_seq_raw(soutB.seqno));
    mgr.pollWbProgress();
    uint32_t maskA = 0u, maskB = 0u;
    uint64_t rptrA[4]{}, fenceA[4]{}, rptrB[4]{}, fenceB[4]{};
    mgr.snapshotSessionSlotsNoLock(0xA11CEull, &maskA, rptrA, fenceA);
    mgr.snapshotSessionSlotsNoLock(0xB0Bull, &maskB, rptrB, fenceB);
    check(maskA == 0x1u && rptrA[0] == 0x120ull && fenceA[0] == garnet_seq_raw(soutA.seqno) &&
          rptrA[1] == 0ull && fenceA[1] == 0ull,
          "session A seqno-page snapshot sees only slot 0 and zeroes foreign slot 1");
    check(maskB == 0x2u && rptrB[1] == 0x240ull && fenceB[1] == garnet_seq_raw(soutB.seqno) &&
          rptrB[0] == 0ull && fenceB[0] == 0ull,
          "session B seqno-page snapshot sees only slot 1 and zeroes foreign slot 0");
    mgr.releaseSession(rig.dev, rig.gmc, 0xA11CEull);
    check(!mgr.poolState().slots[0].leased && mgr.poolState().slots[1].leased,
          "per-session teardown releases only owning session's slots");
    check(rig.regs[rig.qreg(0u, 1u, t.QUEUE0_RB_CNTL)] == 0u &&
          rig.regs[rig.qreg(0u, 1u, t.QUEUE0_DOORBELL)] == 0u,
          "released slot disables RB_CNTL and DOORBELL in HW");

    // Out-of-range BAR2 doorbell rejected fail-closed.
    rig.dev.bar2Size = 0x800u; // Below 0x202 * 4 = 0x808
    check(!sdma_ext_doorbell_in_nbif_range(rig.dev, 0x202u),
          "doorbell beyond BAR2 size rejected");
    rig.dev.bar2Size = TestRig::kBar2Bytes;
    check(!sdma_ext_doorbell_in_nbif_range(rig.dev, 0x200u),
          "Queue 0 doorbell 0x200 rejected for ext-queue use");
    check(!sdma_ext_doorbell_in_nbif_range(rig.dev, 0x203u),
          "odd (non-64-bit) doorbell index rejected");
    check(!sdma_ext_doorbell_in_nbif_range(rig.dev, 0x300u),
          "doorbell outside NBIF SDMA window rejected");

    mgr.shutdown(rig.dev, rig.gmc);
}

static void test_cross_queue_poll_regmem_wraparound_and_cycles() {
    // Verify 8-DW tail alignment NOP math for every starting phase 0..7.
    for (uint64_t w = 0ull; w < 8ull; ++w) {
        const uint32_t pad = garnet_sdma_ib_align_nops(w);
        check(pad < 8u && ((w + pad + GARNET_SDMA_PKT_INDIRECT_DW) & 7ull) == 0ull,
              "garnet_sdma_ib_align_nops aligns 6-DW INDIRECT tail to 8-DW boundary");
    }

    TestRig rig;
    rig.setup(12u, 0u, 1u, 2u);
    SdmaUserRingManager mgr;
    check(mgr.init(rig.dev, rig.sdma) == kIOReturnSuccess, "init for cross-queue async submit");

    CrossQueueFenceMap fmap{};
    fmap.fence_gpu_addr[GARNET_RING_KIND_GFX]     = 0xF0001080ull;
    fmap.fence_gpu_addr[GARNET_RING_KIND_COMPUTE] = 0xF0002080ull;
    fmap.fence_gpu_addr[GARNET_RING_KIND_VCN]     = 0xF0003080ull;
    fmap.fence_gpu_addr[GARNET_RING_KIND_SDMA]    = 0xF0004080ull;
    fmap.emitted_by_ring[GARNET_RING_KIND_GFX]     = 10ull;
    fmap.retired_by_ring[GARNET_RING_KIND_GFX]     = 5ull;
    fmap.emitted_by_ring[GARNET_RING_KIND_COMPUTE] = 20ull;
    fmap.retired_by_ring[GARNET_RING_KIND_COMPUTE] = 12ull;
    fmap.emitted_by_ring[GARNET_RING_KIND_VCN]     = 4ull;
    fmap.retired_by_ring[GARNET_RING_KIND_VCN]     = 4ull; // Already retired!
    fmap.user_fence_gpu_va                         = 0x30001000ull;

    rdna4n_cs_ib ib{};
    ib.va_start = 0x1000000ull;
    ib.ib_bytes = 64u; // 16 dwords
    ib.ip_type = GARNET_HW_IP_SDMA;

    garnet_sdma_submit_in req{};
    req.abi = RDNA4N_ABI_VERSION;
    req.ctx_id = 3u;
    req.slot_index = GARNET_SDMA_SLOT_ANY;
    req.num_ibs = 1u;
    req.num_waits = 3u;
    req.flags = GARNET_SDMA_SUBMIT_F_GCR_SYNC | GARNET_SDMA_SUBMIT_F_HAS_FENCE;
    req.wait_seqnos[0] = 9ull;                              // GFX seq 9 (pending > 5)
    req.wait_seqnos[1] = 18ull | RDNA4N_SEQ_RING_COMPUTE;   // Compute seq 18 (pending > 12)
    req.wait_seqnos[2] = 4ull | RDNA4N_SEQ_RING_VCN;        // VCN seq 4 (retired <= 4 -> skipped!)

    // Fail-closed: missing fence_gpu_addr for a pending dep must return kIOReturnNotReady
    // without writing ring dwords or kicking the doorbell.
    CrossQueueFenceMap missingAddrMap = fmap;
    missingAddrMap.fence_gpu_addr[GARNET_RING_KIND_GFX] = 0ull;
    garnet_sdma_submit_out sout{};
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, req, &ib, missingAddrMap, &sout) == kIOReturnNotReady,
          "pending dep with fence_gpu_addr == 0 fails closed with kIOReturnNotReady");
    check(mgr.poolState().slots[0].wptr_dw == 0ull && rig.readDoorbell64(0x202u) == 0ull,
          "missing fence_gpu_addr rejection leaves ring WPTR and doorbell untouched");

    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, req, &ib, fmap, &sout) == kIOReturnSuccess,
          "cross-queue async SDMA IB submit succeeds");
    check(sout.seqno == (GARNET_SEQ_RING_SDMA | 1ull),
          "emitted seqno is tagged with GARNET_SEQ_RING_SDMA (bit 60)");
    check((sout.flags & GARNET_SDMA_SUBMIT_OUT_GPU_WAIT) != 0u &&
          mgr.slotRuntime(sout.slot_index).last_poll_regmem_count == 2u,
          "emitted exactly 2 GPU-side SDMA_OP_POLL_REGMEM waits (skipped retired VCN dep)");

    // Inspect exact dwords staged into ring VRAM:
    //   [0..5]   POLL_REGMEM (GFX fence addr, ref=9)
    //   [6..11]  POLL_REGMEM (Compute fence addr, ref=18)
    //   [12..16] GCR_REQ (vmid=4) -> wptr=17
    //   [17]     1 alignment NOP so INDIRECT tail lands on 8-DW boundary (24)
    //   [18..23] INDIRECT (va=0x1000000, exact ib_dwords=16, vmid=4)
    //   [24..27] FENCE (user fence 0x30001000, val=1)
    //   [28..31] FENCE (kernel WB fence, val=1)
    //   [32..33] TRAP
    const SdmaSlotRuntime &rt = mgr.slotRuntime(sout.slot_index);
    const uint32_t expectPollHdr = GARNET_SDMA_OP_POLL_REGMEM | (5u << 28) | (1u << 31);
    const uint32_t expectInvDw  = 0x100u + NBIORegs::BIF_BX_PF0_HDP_MEM_COHERENCY_INVALIDATE_ONLY_CNTL;
    check(rig.ringDword(rt, 0) == expectPollHdr &&
          rig.ringDword(rt, 1) == 0xF0001080u &&
          rig.ringDword(rt, 2) == 0u &&
          rig.ringDword(rt, 3) == 9u &&
          rig.ringDword(rt, 4) == 0xFFFFFFFFu,
          "GFX->SDMA SDMA_OP_POLL_REGMEM packet matches GFX fence address and ref=9");
    check(rig.ringDword(rt, 6) == expectPollHdr &&
          rig.ringDword(rt, 7) == 0xF0002080u &&
          rig.ringDword(rt, 9) == 18u,
          "Compute->SDMA SDMA_OP_POLL_REGMEM packet matches Compute fence address and ref=18");
    check(rig.ringDword(rt, 12) == GARNET_SDMA_OP_GCR_REQ &&
          rig.ringDword(rt, 14) == 0xC1810000u &&
          rig.ringDword(rt, 15) == 0x00000001u &&
          rig.ringDword(rt, 16) == (4u << 24),
          "SDMA_OP_GCR_REQ emitted with GFX12 0x0001C181 and user VMID=4");
    check(rig.ringDword(rt, 17) == GARNET_SDMA_OP_NOP,
          "1 alignment NOP emitted before SDMA_OP_INDIRECT to align tail to 8-DW boundary (dw 24)");
    check(rig.ringDword(rt, 18) == (GARNET_SDMA_OP_INDIRECT | (4u << 16)) &&
          rig.ringDword(rt, 19) == 0x01000000u &&
          rig.ringDword(rt, 21) == 16u,
          "SDMA_OP_INDIRECT emitted with IB VA, exact ib_dwords=16, and VMID=4");
    check(rig.ringDword(rt, 24) == (GARNET_SDMA_OP_FENCE | (3u << 16)) &&
          rig.ringDword(rt, 25) == 0x30001000u &&
          rig.ringDword(rt, 27) == 1u,
          "user SDMA_OP_FENCE emitted before kernel seqno");
    check(rig.ringDword(rt, 28) == (GARNET_SDMA_OP_FENCE | (3u << 16)) &&
          rig.ringDword(rt, 31) == 1u,
          "kernel seqno SDMA_OP_FENCE emitted with value 1");
    check(rig.ringDword(rt, 32) == GARNET_SDMA_OP_TRAP &&
          rig.ringDword(rt, 33) == 3u,
          "SDMA_OP_TRAP emitted at batch tail");
    check(sout.wptr_bytes == 34ull * 4ull && rig.readDoorbell64(0x202u) == 34ull * 4ull,
          "BAR2 doorbell 0x202 kicked with exact 64-bit WPTR byte offset");

    // Verify MMIO amdgpu_hdp_invalidate() targets NBIF 6.3.1 0x00FA (and falls back cleanly).
    rig.regs[expectInvDw] = 0xDEADBEEFu;
    amdgpu_hdp_invalidate(rig.dev);
    check(rig.regs[expectInvDw] == 0u,
          "amdgpu_hdp_invalidate writes 0 to NBIF 6.3.1 BIF_BX_PF0_HDP_MEM_COHERENCY_INVALIDATE_ONLY_CNTL");
    {
        DeviceContext fallbackDev = rig.dev;
        fallbackDev.ip.setBase(IPBlock::NBIO, 2, 0xFFFFFFFFu);
        rig.regs[TestRig::kFlushReg] = 0xCAFEBABEu;
        amdgpu_hdp_invalidate(fallbackDev);
        check(rig.regs[TestRig::kFlushReg] == 0u,
              "amdgpu_hdp_invalidate falls back to cached HDP flush remap when NBIO seg2 unresolved");
    }

    // WaitSeq before fence retires reports busy; once WB fence updates to 1, waitSeq retires!
    bool busy = false;
    uint64_t retired = 0ull, emitted = 0ull;
    check(mgr.waitSeq(rig.dev, sout.seqno, 0u, &busy, &retired, &emitted) == kIOReturnSuccess &&
          busy && retired == GARNET_SEQ_RING_SDMA && emitted == (GARNET_SEQ_RING_SDMA | 1ull),
          "waitSeq reports busy while SDMA WB fence is still 0");
    *reinterpret_cast<volatile uint32_t *>(
        static_cast<uint8_t *>(rt.wb_cpu) + GARNET_SDMA_WB_FENCE_OFFSET) = 1u;
    check(mgr.waitSeq(rig.dev, sout.seqno, 0u, &busy, &retired, &emitted) == kIOReturnSuccess &&
          !busy && retired == (GARNET_SEQ_RING_SDMA | 1ull),
          "waitSeq retires once SDMA WB fence reaches seqno 1 (SDMA->GFX visibility)");

    // Multi-slot out-of-order retirement + cross-slot SDMA->SDMA POLL_REGMEM test.
    garnet_sdma_ring_alloc_in kaSlot1{};
    kaSlot1.abi = RDNA4N_ABI_VERSION;
    kaSlot1.ring_size_bytes = 16384u;
    kaSlot1.preferred_slot = 1u;
    kaSlot1.flags = GARNET_SDMA_RING_F_KERNEL_ASYNC;
    garnet_sdma_ring_alloc_out kaSlot1Out{};
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x555ull, 4u, kaSlot1, &kaSlot1Out) == kIOReturnSuccess &&
          kaSlot1Out.slot_index == 1u,
          "lease second KERNEL_ASYNC slot 1 for OOO multi-slot test");

    garnet_sdma_submit_in s0Req{};
    s0Req.abi = RDNA4N_ABI_VERSION;
    s0Req.ctx_id = 3u;
    s0Req.slot_index = 0u;
    s0Req.num_ibs = 1u;
    garnet_sdma_submit_out s0Out{};
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, s0Req, &ib, fmap, &s0Out) == kIOReturnSuccess &&
          s0Out.seqno == (GARNET_SEQ_RING_SDMA | 2ull),
          "Slot 0 submits SDMA seq #2 (remains in-flight)");

    // Slot 1 submits seq #3 waiting on Slot 0's seq #2 -> verifies GPU POLL_REGMEM targets Slot 0 WB fence!
    garnet_sdma_submit_in s1WaitReq{};
    s1WaitReq.abi = RDNA4N_ABI_VERSION;
    s1WaitReq.ctx_id = 3u;
    s1WaitReq.slot_index = 1u;
    s1WaitReq.num_ibs = 1u;
    s1WaitReq.num_waits = 1u;
    s1WaitReq.wait_seqnos[0] = GARNET_SEQ_RING_SDMA | 2ull;
    garnet_sdma_submit_out s1Out3{};
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, s1WaitReq, &ib, fmap, &s1Out3) == kIOReturnSuccess &&
          s1Out3.seqno == (GARNET_SEQ_RING_SDMA | 3ull),
          "Slot 1 submits SDMA seq #3 with cross-slot wait on Slot 0 seq #2");
    const SdmaSlotRuntime &rt1 = mgr.slotRuntime(1u);
    const uint64_t expectSlot0FenceAddr = rt.wb_bus + GARNET_SDMA_WB_FENCE_OFFSET;
    check((s1Out3.flags & GARNET_SDMA_SUBMIT_OUT_GPU_WAIT) != 0u &&
          rig.ringDword(rt1, 0) == expectPollHdr &&
          rig.ringDword(rt1, 1) == static_cast<uint32_t>(expectSlot0FenceAddr & 0xFFFFFFFFull) &&
          rig.ringDword(rt1, 2) == static_cast<uint32_t>(expectSlot0FenceAddr >> 32) &&
          rig.ringDword(rt1, 3) == 2u,
          "cross-slot SDMA->SDMA wait emits POLL_REGMEM targeting Slot 0's exact WB fence address");

    // Slot 1 submits independent seq #4, then retires Slot 1 to 4 while Slot 0 stays at 1!
    garnet_sdma_submit_in s1IndepReq{};
    s1IndepReq.abi = RDNA4N_ABI_VERSION;
    s1IndepReq.ctx_id = 3u;
    s1IndepReq.slot_index = 1u;
    s1IndepReq.num_ibs = 1u;
    garnet_sdma_submit_out s1Out4{};
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, s1IndepReq, &ib, fmap, &s1Out4) == kIOReturnSuccess &&
          s1Out4.seqno == (GARNET_SEQ_RING_SDMA | 4ull),
          "Slot 1 submits SDMA seq #4");
    *reinterpret_cast<volatile uint32_t *>(
        static_cast<uint8_t *>(rt1.wb_cpu) + GARNET_SDMA_WB_FENCE_OFFSET) = 4u;

    check(mgr.waitSeq(rig.dev, GARNET_SEQ_RING_SDMA | 2ull, 0u, &busy, &retired, &emitted) == kIOReturnSuccess &&
          busy && retired == (GARNET_SEQ_RING_SDMA | 1ull),
          "OOO Slot 1 retirement (#4) never falsely retires older in-flight Slot 0 seq #2");
    check(mgr.waitSeq(rig.dev, GARNET_SEQ_RING_SDMA | 4ull, 0u, &busy, &retired, &emitted) == kIOReturnSuccess &&
          !busy && retired == (GARNET_SEQ_RING_SDMA | 1ull),
          "waitSeq on completed Slot 1 seq #4 returns !busy while contiguous retired stays at #1");

    // Now retire Slot 0 to #2 -> contiguous global retired jumps all the way to #4!
    *reinterpret_cast<volatile uint32_t *>(
        static_cast<uint8_t *>(rt.wb_cpu) + GARNET_SDMA_WB_FENCE_OFFSET) = 2u;
    check(mgr.waitSeq(rig.dev, GARNET_SEQ_RING_SDMA | 2ull, 0u, &busy, &retired, &emitted) == kIOReturnSuccess &&
          !busy && retired == (GARNET_SEQ_RING_SDMA | 4ull),
          "retiring Slot 0 seq #2 advances contiguous global retired to #4");

    // Cycle / self-wait and malformed dependency rejections.
    garnet_sdma_submit_in badReq = req;
    badReq.num_waits = 1u;
    badReq.wait_seqnos[0] = GARNET_SEQ_RING_SDMA | 5ull; // Next unemitted SDMA seqno -> self-wait cycle!
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, badReq, &ib, fmap, &sout) == kIOReturnBadArgument,
          "self-wait on unemitted SDMA seqno (cycle) rejected");

    badReq.wait_seqnos[0] = 99ull; // Future unemitted GFX seqno (> 10)
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, badReq, &ib, fmap, &sout) == kIOReturnBadArgument,
          "wait on future unemitted GFX seqno rejected");

    badReq.wait_seqnos[0] = RDNA4N_SEQ_RING_COMPUTE | GARNET_SEQ_RING_SDMA | 1ull; // Multi-tag invalid
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, badReq, &ib, fmap, &sout) == kIOReturnBadArgument,
          "multi-ring tagged seqno rejected");

    badReq.wait_seqnos[0] = (1ull << 63) | 1ull; // Bit 63 invalid
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, badReq, &ib, fmap, &sout) == kIOReturnBadArgument,
          "bit-63 seqno rejected");

    badReq.num_waits = GARNET_SDMA_MAX_WAIT_DEPS + 1u;
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, badReq, &ib, fmap, &sout) == kIOReturnBadArgument,
          "wait dep count > 8 rejected");

    // WPTR wraparound & full-ring backpressure test (4096-dword ring).
    garnet_sdma_submit_in simpleReq{};
    simpleReq.abi = RDNA4N_ABI_VERSION;
    simpleReq.ctx_id = 3u;
    simpleReq.slot_index = 0u;
    simpleReq.num_ibs = 1u;
    uint32_t okSubmits = 0u;
    bool hitBackpressure = false;
    for (uint32_t iter = 0u; iter < 500u; ++iter) {
        const kern_return_t r = mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u,
                                                  simpleReq, &ib, fmap, &sout);
        if (r == kIOReturnNoSpace) {
            hitBackpressure = true;
            break;
        }
        if (r == kIOReturnSuccess) ++okSubmits;
    }
    check(hitBackpressure && okSubmits > 200u,
          "full-ring backpressure returns kIOReturnNoSpace before overwriting unread packets");

    // Advance RPTR and retire fence in writeback to trigger wraparound past 4096 dwords!
    const uint64_t prevWptrDw = mgr.poolState().slots[0].wptr_dw;
    *reinterpret_cast<volatile uint64_t *>(
        static_cast<uint8_t *>(rt.wb_cpu) + GARNET_SDMA_WB_RPTR_OFFSET) = prevWptrDw * 4ull;
    *reinterpret_cast<volatile uint32_t *>(
        static_cast<uint8_t *>(rt.wb_cpu) + GARNET_SDMA_WB_FENCE_OFFSET) =
        static_cast<uint32_t>(mgr.poolState().slots[0].emitted_seq);
    bool wrapOk = true;
    for (uint32_t k = 0u; k < 5u; ++k) {
        if (mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, simpleReq, &ib, fmap, &sout) != kIOReturnSuccess) {
            wrapOk = false;
            break;
        }
    }
    check(wrapOk,
          "advancing RPTR restores ring space and wraps WPTR past ring size cleanly");
    check(mgr.poolState().slots[0].wptr_dw > rt.ring_size_dwords,
          "WPTR wrapped past 4096 dwords monotonically");

    // Pure corrupt rptr > wptr check.
    check(garnet_sdma_ring_free_dwords(100ull, 200ull, 4096u, 32u) == 0u,
          "corrupt rptr > wptr fails closed with 0 free dwords");

    mgr.shutdown(rig.dev, rig.gmc);
}

static void test_s3_quiesce_resume_and_hang_quarantine() {
    TestRig rig;
    rig.setup(12u, 0u, 1u, 2u);
    SdmaUserRingManager mgr;
    check(mgr.init(rig.dev, rig.sdma) == kIOReturnSuccess, "init for S3 + hang tests");

    garnet_sdma_ring_alloc_in in{};
    in.abi = RDNA4N_ABI_VERSION;
    in.ring_size_bytes = 16384u;
    in.preferred_slot = 0u;
    in.flags = GARNET_SDMA_RING_F_KERNEL_ASYNC;
    garnet_sdma_ring_alloc_out out{};
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x777ull, 5u, in, &out) == kIOReturnSuccess,
          "lease kernel-async slot 0 before S3");

    garnet_sdma_ring_alloc_in ka1In{};
    ka1In.abi = RDNA4N_ABI_VERSION;
    ka1In.ring_size_bytes = 16384u;
    ka1In.preferred_slot = 1u;
    ka1In.flags = GARNET_SDMA_RING_F_KERNEL_ASYNC;
    garnet_sdma_ring_alloc_out ka1Out{};
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x777ull, 6u, ka1In, &ka1Out) == kIOReturnSuccess,
          "lease kernel-async slot 1 before S3");

    // S3 Dekker quiesce & drain.
    check(mgr.s3QuiesceAndDrain(rig.dev, 50000u) == kIOReturnSuccess && mgr.isS3Quiesced(),
          "S3 quiesce & drain succeeds when RPTR == WPTR");
    const SDMARegOffsets &t = sdma_regs(rig.dev);
    check(rig.regs[rig.qreg(0u, 1u, t.QUEUE0_RB_CNTL)] == 0u &&
          rig.regs[rig.qreg(0u, 1u, t.QUEUE0_IB_CNTL)] == 0u &&
          rig.regs[rig.qreg(0u, 1u, t.QUEUE0_DOORBELL)] == 0u &&
          rig.regs[rig.qreg(0u, 2u, t.QUEUE0_RB_CNTL)] == 0u,
          "S3 quiesce clears RB_CNTL, IB_CNTL, and DOORBELL on all active slots");

    // Submissions and allocations refused while S3-quiesced.
    rdna4n_cs_ib ib{};
    ib.va_start = 0x2000000ull;
    ib.ib_bytes = 32u;
    ib.ip_type = GARNET_HW_IP_SDMA;
    garnet_sdma_submit_in sreq{};
    sreq.abi = RDNA4N_ABI_VERSION;
    sreq.slot_index = 0u;
    sreq.num_ibs = 1u;
    garnet_sdma_submit_out sout{};
    CrossQueueFenceMap fmap{};
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x777ull, 5u, sreq, &ib, fmap, &sout) == kIOReturnNotReady,
          "async submit refused while S3-quiesced");

    garnet_sdma_ring_alloc_out out2{};
    in.preferred_slot = 2u;
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x777ull, 5u, in, &out2) == kIOReturnNotReady,
          "ring alloc refused while S3-quiesced");

    // Rebinding session VMID during S3 resume (while quiesced) must update all slots of that session.
    mgr.rebindSessionVmid(0x777ull, 9u);
    check(mgr.poolState().slots[0].vmid == 9u && mgr.poolState().slots[1].vmid == 9u,
          "rebindSessionVmid updates session slot VMIDs while S3-quiesced");
    mgr.rebindSessionVmid(0x888ull, 11u);
    check(mgr.poolState().slots[0].vmid == 9u && mgr.poolState().slots[1].vmid == 9u,
          "rebindSessionVmid ignores unrelated session tokens");
    mgr.rebindSessionVmid(0x777ull, 5u);

    // S3 resume re-programs NBIF + ext-queue hardware (both KERNEL_ASYNC: RB_PRIV=1, RB_VMID=0, IB_ENABLE=1).
    check(mgr.s3ResumeReprogram(rig.dev) == kIOReturnSuccess && !mgr.isS3Quiesced(),
          "S3 resume re-programs active SDMA ext-queues and clears quiesce");
    const uint32_t resumedCntl0 = rig.regs[rig.qreg(0u, 1u, t.QUEUE0_RB_CNTL)];
    const uint32_t resumedCntl1 = rig.regs[rig.qreg(0u, 2u, t.QUEUE0_RB_CNTL)];
    check(REG_GET_FIELD(resumedCntl0, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_ENABLE) == 1u &&
          REG_GET_FIELD(resumedCntl0, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_PRIV) == 1u &&
          REG_GET_FIELD(resumedCntl0, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_VMID) == 0u &&
          REG_GET_FIELD(rig.regs[rig.qreg(0u, 1u, t.QUEUE0_IB_CNTL)],
                        SDMA0_SDMA_QUEUE0_IB_CNTL, IB_ENABLE) == 1u,
          "S3 resume restores KERNEL_ASYNC slot 0 with RB_ENABLE=1, RB_PRIV=1, RB_VMID=0, IB_ENABLE=1");
    check(REG_GET_FIELD(resumedCntl1, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_ENABLE) == 1u &&
          REG_GET_FIELD(resumedCntl1, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_PRIV) == 1u &&
          REG_GET_FIELD(resumedCntl1, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_VMID) == 0u &&
          REG_GET_FIELD(rig.regs[rig.qreg(0u, 2u, t.QUEUE0_IB_CNTL)],
                        SDMA0_SDMA_QUEUE0_IB_CNTL, IB_ENABLE) == 1u,
          "S3 resume restores KERNEL_ASYNC slot 1 with RB_ENABLE=1, RB_PRIV=1, RB_VMID=0, IB_ENABLE=1");
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x777ull, 5u, sreq, &ib, fmap, &sout) == kIOReturnSuccess,
          "async submit resumes cleanly after S3 resume");

    // GPU-hang quarantine: latches permanently, refuses alloc/submit/wait, retains DMA VRAM backing.
    const uint64_t vramUsedBeforeHang = rig.gmc.vram_alloc.bytes_used();
    mgr.quarantineOnHang(rig.dev);
    check(mgr.isQuarantined() && mgr.activeSlots() == 0u,
          "quarantineOnHang latches quarantined and hides active slots");
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x777ull, 5u, sreq, &ib, fmap, &sout) == kSdmaKrAborted,
          "quarantined manager rejects async submit with kSdmaKrAborted");
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x777ull, 5u, in, &out2) == kSdmaKrAborted,
          "quarantined manager rejects ring alloc with kSdmaKrAborted");
    bool busy = false;
    check(mgr.waitSeq(rig.dev, sout.seqno, 0u, &busy, nullptr, nullptr) == kSdmaKrAborted,
          "quarantined manager returns kSdmaKrAborted from waitSeq");
    check(mgr.s3ResumeReprogram(rig.dev) == kSdmaKrAborted,
          "quarantined manager refuses S3 resume re-arming");

    // Retain DMA backing on teardown when quarantined (prevent DMA-after-free).
    mgr.releaseSession(rig.dev, rig.gmc, 0x777ull);
    check(rig.gmc.vram_alloc.bytes_used() == vramUsedBeforeHang,
          "quarantined teardown retains ring VRAM allocation to prevent DMA-after-free");

    // Free test-allocated SysMem cleanly for ASan leak checker (only ring VRAM is retained in mock allocator).
    for (uint32_t i = 0u; i < GARNET_SDMA_MAX_SLOTS; ++i) {
        if (mgr.slotRuntime(i).wb_cpu != nullptr) {
            std::free(mgr.slotRuntime(i).wb_cpu);
        }
    }
    mgr.shutdown(rig.dev, rig.gmc);
}

static void test_fixed_gart_slot_reuse_and_dummy_unbind() {
    TestRig rig;
    rig.setup(12u, 0u, 1u, 2u);

    // Enable inited GART table with dummy page in BAR0 so SdmaUserRingManager reserves a fixed
    // 4 KiB GART slot once per SDMA slot, reuses it without leaking gart_bump_offset,
    // overwrites the PTE with dummy_page_bus on free, and invokes flush_vmid0().
    rig.gmc.inited = true;
    rig.gmc.gart_start = 0x10000000ull;
    rig.gmc.gart_size = 64u * kAMDGPUGPUPageSize;
    rig.gmc.gart_bump_offset = 4u * kAMDGPUGPUPageSize;
    rig.gmc.gart_pt_vram_offset = 0x180000ull; // inside 2 MiB bar0
    rig.gmc.gart_pt_bus = rig.dev.vramMcBase + rig.gmc.gart_pt_vram_offset;
    rig.gmc.dummy_page_bus = 0xDEADBEEF000ull;

    static uint32_t gFlushCount = 0u;
    gFlushCount = 0u;

    SdmaUserRingManager mgr;
    SdmaVramLockHooks hooks{};
    hooks.flush_vmid0 = [](void *) { ++gFlushCount; };
    mgr.setVramLockHooks(hooks);
    check(mgr.init(rig.dev, rig.sdma) == kIOReturnSuccess, "fixed-GART slot manager init succeeds");

    garnet_sdma_ring_alloc_in in{};
    in.abi = RDNA4N_ABI_VERSION;
    in.ring_size_bytes = 16384u;
    in.preferred_slot = 0u;
    in.flags = GARNET_SDMA_RING_F_KERNEL_ASYNC;

    uint64_t bumpAfterFirst = 0ull;
    uint64_t firstWbVa = 0ull;
    auto readPte = [&](uint64_t va) -> uint64_t {
        const uint64_t pteOff = rig.gmc.gart_pt_vram_offset +
                                ((va - rig.gmc.gart_start) / kAMDGPUGPUPageSize) * 8ull;
        uint64_t v = 0ull;
        std::memcpy(&v, rig.bar0.data() + pteOff, sizeof(v));
        return v;
    };

    for (uint32_t iter = 0u; iter < 5u; ++iter) {
        garnet_sdma_ring_alloc_out out{};
        check(mgr.allocUserRing(rig.dev, rig.gmc, 0x900ull + iter, 3u, in, &out) == kIOReturnSuccess,
              "KERNEL_ASYNC ring alloc succeeds across reuse cycles");
        if (iter == 0u) {
            bumpAfterFirst = rig.gmc.gart_bump_offset;
            firstWbVa = mgr.slotRuntime(0u).wb_bus;
            check(bumpAfterFirst == 5u * kAMDGPUGPUPageSize,
                  "first KERNEL_ASYNC alloc reserves one fixed 4 KiB GART slot");
        } else {
            check(rig.gmc.gart_bump_offset == bumpAfterFirst,
                  "repeated alloc/free cycles do not leak gart_bump_offset");
            check(mgr.slotRuntime(0u).wb_bus == firstWbVa,
                  "slot 0 reuses its fixed GART VA across alloc/free cycles");
        }
        constexpr uint64_t kPteAddrMask = 0x0000FFFFFFFFF000ULL;
        check((readPte(firstWbVa) & kPteAddrMask) == mgr.slotRuntime(0u).wb_mem.bus,
              "active KERNEL_ASYNC slot programs live WB bus address in GART PTE");

        const uint32_t flushesBeforeFree = gFlushCount;
        check(mgr.freeUserRing(rig.dev, rig.gmc, 0x900ull + iter, 0u) == kIOReturnSuccess,
              "KERNEL_ASYNC free succeeds");
        check((readPte(firstWbVa) & kPteAddrMask) == rig.gmc.dummy_page_bus,
              "freed KERNEL_ASYNC slot overwrites GART PTE with dummy_page_bus");
        check(gFlushCount == flushesBeforeFree + 1u,
              "freed KERNEL_ASYNC slot flushes VMID 0 TLB before freeing SysMem");
    }
    mgr.shutdown(rig.dev, rig.gmc);
}

static bool sdma_domain_reached(void *ctx, uint32_t domain, uint64_t seq) {
    return domain < rdna4vmid::kDomainSdma0 || static_cast<SdmaUserRingManager *>(ctx)->isSeqRetired(seq);
}

static void set_slot_fence(const SdmaUserRingManager &mgr, uint32_t slot, uint32_t seq) {
    std::memcpy(static_cast<uint8_t *>(mgr.slotRuntime(slot).wb_cpu) + GARNET_SDMA_WB_FENCE_OFFSET, &seq, sizeof(seq));
}

// A session has job 1 on slot 0 and job 2 on slot 1, and job 2 finishes first.
static void test_out_of_order_slots_keep_session_busy() {
    TestRig rig;
    rig.setup(12u, 0u, 1u, 2u);
    SdmaUserRingManager mgr;
    check(mgr.init(rig.dev, rig.sdma) == kIOReturnSuccess, "init for out-of-order test");
    rdna4vmid::Pool vmids;
    vmids.init(&sdma_domain_reached, &mgr, 0x7FFFu); // only VMID 15 usable
    rdna4vmid::Grant g {};
    check(vmids.grab(1u, 0x1000u, 1u, g) == rdna4vmid::Result::Ok && g.vmid == 15u, "session binds VMID 15");

    uint64_t last[GARNET_SDMA_MAX_SLOTS] {};
    for (uint32_t slot = 0u; slot < 2u; ++slot) {
        garnet_sdma_ring_alloc_in in{};
        in.abi = RDNA4N_ABI_VERSION;
        in.ring_size_bytes = 16384u;
        in.preferred_slot = slot;
        in.flags = GARNET_SDMA_RING_F_KERNEL_ASYNC;
        garnet_sdma_ring_alloc_out out{};
        check(mgr.allocUserRing(rig.dev, rig.gmc, 0x55ull, 15u, in, &out) == kIOReturnSuccess, "lease slot");
        rdna4n_cs_ib ib{};
        ib.va_start = 0x2000000ull;
        ib.ib_bytes = 32u;
        ib.ip_type = GARNET_HW_IP_SDMA;
        garnet_sdma_submit_in req{};
        req.abi = RDNA4N_ABI_VERSION;
        req.slot_index = slot;
        req.num_ibs = 1u;
        garnet_sdma_submit_out sout{};
        CrossQueueFenceMap fmap{};
        check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x55ull, 15u, req, &ib, fmap, &sout) == kIOReturnSuccess &&
                  sout.slot_index == slot, "submit on slot");
        last[slot] = garnet_seq_raw(sout.seqno);
        vmids.noteSubmit(15u, rdna4vmid::kDomainSdma0 + slot, last[slot]);
    }
    set_slot_fence(mgr, 1u, static_cast<uint32_t>(last[1]));

    bool busy = false;
    check(mgr.waitSlotSeqs(rig.dev, last, 0u, &busy) == kIOReturnSuccess && busy,
          "session wait does not pass while job 1 runs");
    check(last[0] == 1ull && last[1] == 0ull, "only the finished slot is cleared");
    check(vmids.grab(2u, 0x2000u, 1u, g) == rdna4vmid::Result::Busy, "VMID keeps its owner while job 1 runs");

    // A fault quarantines the VMID: the unfinished copy still holds it back.
    check(vmids.quarantine(1u, 15u) && !vmids.quarantineDrained(15u), "quarantined VMID waits for job 1");

    // The queue does not drain when the session closes. Job 1 must still count as running.
    const SDMARegOffsets &t = sdma_regs(rig.dev);
    rig.regs[rig.qreg(0u, 1u, t.QUEUE0_RB_WPTR)] = 0x40u;
    check(!mgr.releaseSession(rig.dev, rig.gmc, 0x55ull), "release reports the stuck queue");
    check(mgr.waitSlotSeqs(rig.dev, last, 0u, &busy) == kIOReturnSuccess && busy && !vmids.quarantineDrained(15u),
          "stopping an undrained queue does not finish its job");

    set_slot_fence(mgr, 0u, 1u);
    check(mgr.waitSlotSeqs(rig.dev, last, 0u, &busy) == kIOReturnSuccess && !busy, "wait passes once job 1 finishes");
    check(vmids.quarantineDrained(15u) && vmids.reclaimQuarantined(15u) &&
              vmids.grab(2u, 0x2000u, 1u, g) == rdna4vmid::Result::Ok && g.vmid == 15u,
          "VMID changes owner once job 1 finishes");

    std::free(mgr.slotRuntime(0u).wb_cpu); // kept by design, see the quarantine test
    mgr.shutdown(rig.dev, rig.gmc);
}

static void test_sdma_timeline_packet_and_tracking() {
    uint32_t w[GARNET_SDMA_PKT_WRITE_DW] {};
    const uint64_t wb = 0x123456789ABCDEF0ull;
    const uint64_t val = 0x0000000700000005ull;
    check(garnet_sdma_pkt_write_linear_u64(w, wb, val) == GARNET_SDMA_PKT_WRITE_DW &&
          w[0] == GARNET_SDMA_OP_WRITE &&
          w[1] == 0x9ABCDEF0u && w[2] == 0x12345678u &&
          (w[3] & 0xFFFFFu) == 1u &&
          w[4] == 0x00000005u && w[5] == 0x00000007u,
          "SDMA_OP_WRITE linear encodes 2-dword lo/hi payload with DW3 count = count_dw - 1");
    check(garnet_sdma_pkt_write_linear_u64(w, 2ull, val) == 0u,
          "SDMA_OP_WRITE rejects unaligned destination address");
    check(garnet_sdma_pkt_write_linear_u64(w, wb, val) == GARNET_SDMA_PKT_WRITE_DW &&
          (w[3] & (0x7u << 26)) == (GARNET_SDMA_WRITE_CACHE_POLICY_UC << 26),
          "SDMA_OP_WRITE carries non-cached cache policy bits");

    TestRig rig;
    rig.setup(12u, 0u, 0u, 1u);
    SdmaUserRingManager mgr;
    check(mgr.init(rig.dev, rig.sdma) == kIOReturnSuccess, "Navi 44 init for timeline batch");
    garnet_sdma_ring_alloc_in alloc{};
    alloc.abi = RDNA4N_ABI_VERSION;
    alloc.ring_size_bytes = 16384u;
    alloc.preferred_slot = GARNET_SDMA_SLOT_ANY;
    alloc.flags = GARNET_SDMA_RING_F_KERNEL_ASYNC;
    garnet_sdma_ring_alloc_out aout{};
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x1234ull, 4u, alloc, &aout) == kIOReturnSuccess &&
          aout.slot_index == 0u,
          "lease Navi 44 slot 0 for timeline batch");

    GarnetSdmaTimelineBatch batch{};
    batch.active = true;
    batch.num_waits = 1u;
    batch.waits[0] = GarnetSdmaTimelineOp{ 0xABCDE000ull, 17ull };
    batch.num_signals = 1u;
    batch.signals[0] = GarnetSdmaTimelineOp{ 0xABCDE008ull, 0x0000000400000009ull };
    sdma_timeline_set_thread_batch(batch);

    rdna4n_cs_ib ib{};
    ib.va_start = 0x1000000ull;
    ib.ib_bytes = 64u;
    ib.ip_type = RDNA4N_HW_IP_SDMA;
    garnet_sdma_submit_in req{};
    req.abi = RDNA4N_ABI_VERSION;
    req.ctx_id = 3u;
    req.slot_index = GARNET_SDMA_SLOT_ANY;
    req.num_ibs = 1u;
    CrossQueueFenceMap fmap{};
    garnet_sdma_submit_out sout{};
    const kern_return_t rc =
        mgr.submitAsyncIb(rig.dev, rig.gmc, 0x1234ull, 4u, req, &ib, fmap, &sout);
    sdma_timeline_clear_thread_batch();
    check(rc == kIOReturnSuccess, "timeline-tagged SDMA batch submits");

    const SdmaSlotRuntime &rt = mgr.slotRuntime(sout.slot_index);
    check(rig.ringDword(rt, 0) == (GARNET_SDMA_OP_POLL_REGMEM | (5u << 28) | (1u << 31)) &&
          rig.ringDword(rt, 1) == 0xABCDE000u && rig.ringDword(rt, 3) == 17u,
          "timeline wait emits SDMA_OP_POLL_REGMEM on the timeline WB address");
    check(rig.ringDword(rt, 6) == GARNET_SDMA_OP_GCR_REQ &&
          rig.ringDword(rt, 24) == GARNET_SDMA_OP_GCR_REQ,
          "timeline batch emits GL2 GCR_REQ before user IBs and before timeline WRITE");
    // 6 DW poll + 5 DW pre-GCR + 7 alignment NOPs + 6 DW INDIRECT = 24, then post-GCR at 24..28,
    // WRITE at 29..34, kernel FENCE at 35..38, TRAP at 39..40.
    check(rig.ringDword(rt, 24) == GARNET_SDMA_OP_GCR_REQ &&
          rig.ringDword(rt, 29) == GARNET_SDMA_OP_WRITE &&
          rig.ringDword(rt, 32) == (1u | (GARNET_SDMA_WRITE_CACHE_POLICY_UC << 26)) &&
          rig.ringDword(rt, 33) == 9u && rig.ringDword(rt, 34) == 4u,
          "post-IB GCR_REQ and 64-bit SDMA_OP_WRITE land strictly after user IBs before FENCE");
    check(rig.ringDword(rt, 35) == (GARNET_SDMA_OP_FENCE | (3u << 16)) &&
          rig.ringDword(rt, 39) == GARNET_SDMA_OP_TRAP,
          "kernel FENCE and TRAP remain at batch tail after timeline signal");

    // Selector-42 style submissions with no timeline sideband still contain no GCR/WRITE.
    garnet_sdma_submit_out plain{};
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x1234ull, 4u, req, &ib, fmap, &plain) == kIOReturnSuccess &&
          rig.ringDword(rt, 41) == GARNET_SDMA_OP_NOP &&
          rig.ringDword(rt, 42) == (GARNET_SDMA_OP_INDIRECT | (4u << 16)),
          "plain SDMA submit remains unchanged and never emits timeline packets");
    mgr.shutdown(rig.dev, rig.gmc);
}

uint64_t gTestNowNs = 0ull;

// Two slots serve every process on Navi 44: a session that stays open must not keep one for good.
void test_idle_slot_moves_between_sessions() {
    TestRig rig;
    rig.setup(12u, 0u, 0u, 1u);
    SdmaUserRingManager mgr;
    check(mgr.init(rig.dev, rig.sdma) == kIOReturnSuccess, "manager init for idle slot transfer");
    gTestNowNs = 1000000000ull;
    mgr.setClockForTest([] { return gTestNowNs; });

    rdna4n_cs_ib ib{};
    ib.va_start = 0x1000000ull;
    ib.ib_bytes = 64u;
    ib.ip_type = GARNET_HW_IP_SDMA;
    CrossQueueFenceMap fmap{};
    garnet_sdma_submit_in req{};
    req.abi = RDNA4N_ABI_VERSION;
    req.slot_index = GARNET_SDMA_SLOT_ANY;
    req.num_ibs = 1u;
    garnet_sdma_submit_out a{}, b{}, c{}, d{};
    auto submit = [&](uint64_t token, uint32_t vmid, const garnet_sdma_submit_in &in, garnet_sdma_submit_out &out) {
        return mgr.submitAsyncIb(rig.dev, rig.gmc, token, vmid, in, &ib, fmap, &out);
    };
    auto finish = [&](const garnet_sdma_submit_out &out) {
        *reinterpret_cast<volatile uint32_t *>(
            static_cast<uint8_t *>(mgr.slotRuntime(out.slot_index).wb_cpu) + GARNET_SDMA_WB_FENCE_OFFSET) =
            static_cast<uint32_t>(garnet_seq_raw(out.seqno));
    };

    check(submit(0xAull, 4u, req, a) == kIOReturnSuccess && submit(0xBull, 5u, req, b) == kIOReturnSuccess &&
          a.slot_index != b.slot_index, "two sessions take both slots");
    gTestNowNs += 10000000ull;
    check(submit(0xCull, 6u, req, c) == kIOReturnNoResources && mgr.hasSlotFor(0xCull),
          "a busy slot stays with its session, and a queued job may wait for it");
    finish(b);
    gTestNowNs += 1ull;
    check(submit(0xCull, 6u, req, c) == kIOReturnSuccess && c.slot_index == b.slot_index,
          "a third session gets the idle slot");
    check(mgr.poolState().slots[c.slot_index].session_token == 0xCull &&
          mgr.poolState().slots[c.slot_index].vmid == 6u && c.seqno > b.seqno,
          "the slot belongs to the third session");
    bool busy = true;
    uint64_t retired = 0ull, emitted = 0ull;
    check(mgr.waitSeq(rig.dev, b.seqno, 0u, &busy, &retired, &emitted) == kIOReturnSuccess && !busy,
          "the finished job of the previous session still counts as finished");
    check(mgr.waitSeq(rig.dev, c.seqno, 0u, &busy, &retired, &emitted) == kIOReturnSuccess && busy,
          "the new job on the moved slot is pending");

    // Closing the previous owner leaves the slot and its running job alone.
    check(mgr.releaseSession(rig.dev, rig.gmc, 0xBull) && mgr.poolState().slots[c.slot_index].hw_armed,
          "closing the previous session leaves the moved slot running");

    // B submits the next part of a split submission and names the slot it no longer has.
    finish(a);
    garnet_sdma_submit_in part = req;
    part.slot_index = b.slot_index;
    check(submit(0xBull, 5u, part, d) == kIOReturnSuccess && d.slot_index == a.slot_index,
          "a stale slot number is served from another idle slot");

    // Just finished is not idle yet: the next part of a split submission may follow.
    finish(c);
    finish(d);
    gTestNowNs += 999999ull;
    check(submit(0xAull, 4u, req, a) == kIOReturnNoResources, "a slot used within the last millisecond does not move");
    gTestNowNs += 1ull;
    check(submit(0xAull, 4u, req, a) == kIOReturnSuccess, "it moves after one millisecond");
    mgr.shutdown(rig.dev, rig.gmc);

    // A slot from an explicit ring allocation belongs to its session until it is freed.
    SdmaUserRingManager fixedMgr;
    check(fixedMgr.init(rig.dev, rig.sdma) == kIOReturnSuccess, "manager init for explicit rings");
    fixedMgr.setClockForTest([] { return gTestNowNs; });
    garnet_sdma_ring_alloc_in alloc{};
    alloc.abi = RDNA4N_ABI_VERSION;
    alloc.ring_size_bytes = 16384u;
    alloc.preferred_slot = GARNET_SDMA_SLOT_ANY;
    alloc.flags = GARNET_SDMA_RING_F_KERNEL_ASYNC;
    garnet_sdma_ring_alloc_out ring{};
    check(fixedMgr.allocUserRing(rig.dev, rig.gmc, 0xAull, 4u, alloc, &ring) == kIOReturnSuccess &&
          fixedMgr.allocUserRing(rig.dev, rig.gmc, 0xBull, 5u, alloc, &ring) == kIOReturnSuccess,
          "two explicit rings");
    gTestNowNs += 1000000000ull;
    check(!fixedMgr.hasSlotFor(0xCull) &&
          fixedMgr.submitAsyncIb(rig.dev, rig.gmc, 0xCull, 6u, req, &ib, fmap, &c) == kIOReturnNoResources,
          "explicit rings do not move");
    garnet_sdma_submit_in foreign = req;
    foreign.slot_index = ring.slot_index;
    check(fixedMgr.submitAsyncIb(rig.dev, rig.gmc, 0xCull, 6u, foreign, &ib, fmap, &c) == kSdmaKrNotPermitted,
          "another session cannot submit to an explicit ring");
    fixedMgr.shutdown(rig.dev, rig.gmc);
}

int main() {
    test_multi_sku_slot_gating();
    test_privilege_vmid_session_and_bounds();
    test_cross_queue_poll_regmem_wraparound_and_cycles();
    test_s3_quiesce_resume_and_hang_quarantine();
    test_sdma_timeline_packet_and_tracking();
    test_fixed_gart_slot_reuse_and_dummy_unbind();
    test_out_of_order_slots_keep_session_busy();
    test_idle_slot_moves_between_sessions();
    check(gGfxOffGuardEnterCount > 0u && gGfxOffGuardEnterCount == gGfxOffGuardExitCount,
          "sdma_ext_queue_program/quiesce symmetrically acquire and release ScopedGfxOffGuard");

    std::printf("sdma_user_ring_test: %d/%d checks passed\n", gChecks - gFailures, gChecks);
    return gFailures ? 1 : 0;
}
