// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/mes_v12_1.cpp) and adapted for Garnet IOKit kernel execution.

#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>

#include "amdgpu_mes.h"
#include "amdgpu_gmc.h"
#include "amdgpu_log.h"
#include "amdgpu_psp.h"
#include "amdgpu_rlc.h"
#include "amdgpu_smu.h"
#include "sq_trap_pure.h"

#define MES_LOG(fmt, ...) AMDGPU_LOG("mes", fmt, ##__VA_ARGS__)

namespace amdgpu {

namespace {

volatile uint32_t gMesFenceSeq    = 0u;
// Timeouts so far, and how many of them a completed MES restart has put behind us.
volatile uint32_t gMesTimeouts        = 0u;
volatile uint32_t gMesTimeoutsCleared = 0u;

// One innermost lock per MES pipe: callers arrive under different queue locks, but share one ring,
// one write pointer and one pair of fence slots.
IOLock *gMesPipeLock[kMaxMESPipes] {};

IOLock *mes_pipe_lock(uint32_t pipe) {
    IOLock *lock = __atomic_load_n(&gMesPipeLock[pipe], __ATOMIC_ACQUIRE);
    if (lock != nullptr) return lock;
    IOLock *fresh = IOLockAlloc();
    if (fresh == nullptr) return nullptr;
    if (__atomic_compare_exchange_n(&gMesPipeLock[pipe], &lock, fresh, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return fresh;
    }
    IOLockFree(fresh);
    return lock;
}

struct ScopedMesPipe {
    explicit ScopedMesPipe(uint32_t pipe) : lock(mes_pipe_lock(pipe)) { if (lock) IOLockLock(lock); }
    ~ScopedMesPipe() { if (lock) IOLockUnlock(lock); }
    ScopedMesPipe(const ScopedMesPipe &) = delete;
    ScopedMesPipe &operator=(const ScopedMesPipe &) = delete;
    IOLock *lock;
};

// GRBM_GFX_CNTL selects the queue for the whole chip, so its users after boot take turns.
volatile uint32_t gGrbmSelectBusy = 0u;
struct ScopedGrbmSelect {
    ScopedGrbmSelect() { while (__atomic_exchange_n(&gGrbmSelectBusy, 1u, __ATOMIC_ACQUIRE) != 0u) IOSleep(1); }
    ~ScopedGrbmSelect() { __atomic_store_n(&gGrbmSelectBusy, 0u, __ATOMIC_RELEASE); }
    ScopedGrbmSelect(const ScopedGrbmSelect &) = delete;
    ScopedGrbmSelect &operator=(const ScopedGrbmSelect &) = delete;
};

inline uint32_t mes_reg(const DeviceContext &dev, MESRegs::Register reg) {
    return SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, reg.baseIndex, reg.offset);
}

inline uint32_t order_base_2_u32(uint32_t x) {
    uint32_t r = 0;
    while ((1u << r) < x) ++r;
    return r;
}

bool mes_set_register_bases(const IPBaseTable &ip, MES_SetHwResources &pkt) {
    if (!ip.isResolved(IPBlock::GC) || !ip.isResolved(IPBlock::GC, 1) ||
        !ip.isResolved(IPBlock::MMHUB) || !ip.isResolved(IPBlock::OSSSYS)) {
        return false;
    }
    for (int i = 0; i < 5; ++i) {
        auto seg = [&](IPBlock blk) -> uint32_t {
            const uint32_t v = ip.getBase(blk, i);
            return (v == UINT32_MAX) ? 0u : v;
        };
        pkt.gc_base[i]     = seg(IPBlock::GC);
        pkt.mmhub_base[i]  = seg(IPBlock::MMHUB);
        pkt.osssys_base[i] = seg(IPBlock::OSSSYS);
    }
    return true;
}

kern_return_t mes_alloc_gart_block(DeviceContext &dev, GMCContext &gmc, uint64_t size,
                                   SysMem &outMem, uint64_t *outBus, void **outCpu) {
    *outBus = 0;
    if (outCpu) *outCpu = nullptr;
    kern_return_t r = sysmem_alloc(outMem, size, kASPageSize);
    if (r != kIOReturnSuccess) return r;
    uint64_t mc = 0;
    r = gmc_bind_existing(dev, gmc, outMem.bus, outMem.size, &mc);
    if (r != kIOReturnSuccess) {
        sysmem_free(outMem);
        return r;
    }
    memset(outMem.cpu, 0, static_cast<size_t>(outMem.size));
    sysmem_wmb();
    *outBus = mc;
    if (outCpu) *outCpu = outMem.cpu;
    return kIOReturnSuccess;
}

uint32_t mes_ring_write(MESInstance &inst, const uint32_t *src, uint32_t n_dw) {
    if (!inst.inited || !src || !inst.ring_cpu || !inst.wb_cpu || n_dw == 0u) return 0u;
    if (inst.ring_size_dwords == 0u || (inst.ring_size_dwords & (inst.ring_size_dwords - 1u)) != 0u) {
        return 0u;
    }
    if (n_dw > inst.ring_size_dwords) return 0u;

    auto *ring = static_cast<uint32_t *>(inst.ring_cpu);
    const uint32_t mask = inst.ring_size_dwords - 1u;
    for (uint32_t i = 0; i < n_dw; ++i) {
        ring[(inst.sw_wptr + i) & mask] = src[i];
    }
    inst.sw_wptr += n_dw;
    return n_dw;
}

kern_return_t mes_kick_doorbell(const DeviceContext &dev, MESInstance &inst) {
    if (!inst.inited || !inst.wb_cpu) return kIOReturnNotReady;
    if (dev.bar2 == nullptr) return kIOReturnNotReady;
    const uint64_t dbOff = static_cast<uint64_t>(inst.doorbell_index) * 4ull;
    if (dbOff > dev.bar2Size || 8ull > dev.bar2Size - dbOff) return kIOReturnBadArgument;

    const uint64_t wptr = inst.sw_wptr;
    *reinterpret_cast<volatile uint64_t *>(static_cast<uint8_t *>(inst.wb_cpu) + 0x40u) = wptr;
    sysmem_wmb();
    amdgpu_hdp_flush(dev);
    WDOORBELL64(dev, dbOff, wptr);
    (void)RDOORBELL32(dev, dbOff);
    return kIOReturnSuccess;
}

// Runs under the pipe lock, so it takes no GFXOFF reference: the caller already keeps GC awake.
void mes_log_queue_state(const DeviceContext &dev, const MESInstance &inst, uint32_t pipe,
                         bool teardownOwnsGfxOff) {
    if (teardownOwnsGfxOff) {
        if (!dev.gfxoffHwAwakeForTeardown()) {
            MES_LOG("pipe=%u queue state skipped (gc not teardown-awake)", pipe);
            return;
        }
    } else if (!dev.gfxoffAwakeForMmio()) {
        MES_LOG("pipe=%u queue state skipped (gc not awake)", pipe);
        return;
    }
    const ScopedGrbmSelect select;
    grbm_select(dev, 3u, pipe, 0u, 0u);
    const uint32_t active   = RREG32(dev, mes_reg(dev, MESRegs::CP_HQD_ACTIVE));
    const uint32_t rptr     = RREG32(dev, mes_reg(dev, MESRegs::CP_HQD_PQ_RPTR));
    const uint32_t wptrLo   = RREG32(dev, mes_reg(dev, MESRegs::CP_HQD_PQ_WPTR_LO));
    const uint32_t wptrHi   = RREG32(dev, mes_reg(dev, MESRegs::CP_HQD_PQ_WPTR_HI));
    const uint32_t doorbell = RREG32(dev, mes_reg(dev, MESRegs::CP_HQD_PQ_DOORBELL_CONTROL));
    const uint32_t cntl     = RREG32(dev, mes_reg(dev, MESRegs::CP_MES_CNTL));
    const uint32_t pc       = RREG32(dev, mes_reg(dev, MESRegs::CP_MES_INSTR_PNTR));
    grbm_select(dev, 0u, 0u, 0u, 0u);
    MES_LOG("pipe=%u active=%#x rptr=%#x wptr=%#x:%08x sw=%#llx db=%#x cntl=%#x pc=%#x",
            pipe, active, rptr, wptrHi, wptrLo, (unsigned long long)inst.sw_wptr, doorbell, cntl, pc);
}

} // namespace

namespace {

bool gfx_index_mutex(const DeviceContext &dev, bool request) {
    constexpr uint32_t kDriver = 4u << 1u; // CLIENTID of the driver
    const uint32_t reg  = mes_reg(dev, MESRegs::CP_GFX_INDEX_MUTEX);
    const uint32_t want = kDriver | (request ? 1u : 0u);
    const uint32_t held = kDriver | 1u;
    for (uint32_t i = 0u; i < 100000u; ++i) {
        WREG32(dev, reg, want);
        const uint32_t val = RREG32(dev, reg);
        if (request ? (val == want) : (val != held)) return true;
        IODelay(1);
    }
    return false;
}

UserHqdState read_user_hqd(const DeviceContext &dev, bool gfx, uint32_t pipe, uint32_t queue) {
    using namespace MESRegs;
    UserHqdState s {};
    grbm_select(dev, gfx ? 0u : 1u, pipe, queue, 0u);
    const uint32_t active = RREG32(dev, mes_reg(dev, gfx ? CP_GFX_HQD_ACTIVE : CP_HQD_ACTIVE));
    const uint32_t db     = RREG32(dev, mes_reg(dev, gfx ? CP_RB_DOORBELL_CONTROL : CP_HQD_PQ_DOORBELL_CONTROL));
    s.pipe     = pipe;
    s.queue    = queue;
    s.vmid     = RREG32(dev, mes_reg(dev, gfx ? CP_GFX_HQD_VMID : CP_HQD_VMID)) & 0xFu;
    s.rptr     = RREG32(dev, mes_reg(dev, gfx ? CP_GFX_HQD_RPTR : CP_HQD_PQ_RPTR));
    grbm_select(dev, 0u, 0u, 0u, 0u);
    // Both doorbell registers have the same layout.
    s.active   = active != 0xFFFFFFFFu && (active & 1u) != 0u &&
                 (db & CP_HQD_PQ_DOORBELL_CONTROL__DOORBELL_EN_MASK) != 0u;
    s.doorbell = REG_GET_FIELD(db, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_OFFSET);
    return s;
}

} // namespace

UserHqdState mes_mapped_gfx_hqd(const DeviceContext &dev) {
    if (!dev.ip.isResolved(IPBlock::GC, 0) || !dev.ip.isResolved(IPBlock::GC, 1)) return {};
    const ScopedGrbmSelect select;
    grbm_select(dev, 0u, 0u, 0u, 0u);
    const uint32_t st = RREG32(dev, mes_reg(dev, MESRegs::CP_GFX_HPD_STATUS0));
    const uint32_t q  = (st >> 5u) & 0x7u;
    if (st == 0xFFFFFFFFu || q == 0u) return {};
    return read_user_hqd(dev, /*gfx=*/true, 0u, q);
}

// Same steps as Linux mes_v12_0_reset_queue_mmio().
kern_return_t mes_reset_user_hqd(const DeviceContext &dev, uint32_t queueType, uint32_t doorbell) {
    const bool gfx = queueType == kMESQueueType_GFX;
    if (!gfx && queueType != kMESQueueType_COMPUTE) return kIOReturnNotFound;
    if (!dev.ip.isResolved(IPBlock::GC, 0) || !dev.ip.isResolved(IPBlock::GC, 1)) return kIOReturnNotFound;

    const ScopedGrbmSelect select;
    UserHqdState hqd {};
    for (uint32_t pipe = 0u; pipe < (gfx ? 1u : 2u) && !hqd.active; ++pipe) {
        for (uint32_t q = 1u; q < 8u && !hqd.active; ++q) { // queue 0 is the kernel's
            const UserHqdState s = read_user_hqd(dev, gfx, pipe, q);
            if (s.active && s.doorbell == doorbell) hqd = s;
        }
    }
    if (!hqd.active || hqd.vmid == 0u) return kIOReturnNotFound;

    if (!rlc_safe_mode(dev, true)) return kIOReturnTimeout;
    bool requested = false;
    bool stillMapped = true;
    uint32_t liveVmid = hqd.vmid;
    if (gfx) {
        if (gfx_index_mutex(dev, true)) {
            const uint32_t indexReg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::GRBM_GFX_INDEX,
                                                            GFXRegs::GRBM_GFX_INDEX);
            const uint32_t index = RREG32(dev, indexReg);
            grbm_select(dev, 0u, hqd.pipe, hqd.queue, 0u);
            const uint32_t curActive = RREG32(dev, mes_reg(dev, MESRegs::CP_GFX_HQD_ACTIVE));
            const uint32_t curDb     = RREG32(dev, mes_reg(dev, MESRegs::CP_RB_DOORBELL_CONTROL));
            liveVmid                 = RREG32(dev, mes_reg(dev, MESRegs::CP_GFX_HQD_VMID)) & 0xFu;
            const bool match = curActive != 0xFFFFFFFFu && (curActive & 1u) != 0u &&
                               (curDb & CP_HQD_PQ_DOORBELL_CONTROL__DOORBELL_EN_MASK) != 0u &&
                               REG_GET_FIELD(curDb, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_OFFSET) == doorbell &&
                               liveVmid != 0u;
            if (match) {
                WREG32(dev, indexReg, 1u << 31u); // every shader engine takes the write
                WREG32(dev, mes_reg(dev, MESRegs::CP_VMID_RESET), (1u << liveVmid) | (1u << (16u + hqd.queue)));
                WREG32(dev, indexReg, index);
                requested = true;
            } else {
                stillMapped = false;
            }
            grbm_select(dev, 0u, 0u, 0u, 0u);
            (void)gfx_index_mutex(dev, false);
        }
    } else {
        grbm_select(dev, 1u, hqd.pipe, hqd.queue, 0u);
        const uint32_t curActive = RREG32(dev, mes_reg(dev, MESRegs::CP_HQD_ACTIVE));
        const uint32_t curDb     = RREG32(dev, mes_reg(dev, MESRegs::CP_HQD_PQ_DOORBELL_CONTROL));
        liveVmid                 = RREG32(dev, mes_reg(dev, MESRegs::CP_HQD_VMID)) & 0xFu;
        const bool match = curActive != 0xFFFFFFFFu && (curActive & 1u) != 0u &&
                           (curDb & CP_HQD_PQ_DOORBELL_CONTROL__DOORBELL_EN_MASK) != 0u &&
                           REG_GET_FIELD(curDb, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_OFFSET) == doorbell &&
                           liveVmid != 0u;
        if (match) {
            WREG32(dev, mes_reg(dev, MESRegs::CP_HQD_DEQUEUE_REQUEST), 2u); // reset the waves
            WREG32(dev, mes_reg(dev, MESRegs::SPI_COMPUTE_QUEUE_RESET), 1u);
            requested = true;
        } else {
            stillMapped = false;
        }
    }
    if (!stillMapped) {
        grbm_select(dev, 0u, 0u, 0u, 0u);
        (void)rlc_safe_mode(dev, false);
        return kIOReturnNotFound;
    }
    if (gfx && requested) {
        grbm_select(dev, 0u, hqd.pipe, hqd.queue, 0u);
    }
    const uint32_t activeReg = mes_reg(dev, gfx ? MESRegs::CP_GFX_HQD_ACTIVE : MESRegs::CP_HQD_ACTIVE);
    bool gone = false;
    for (uint32_t i = 0u; requested && i < 100000u && !gone; ++i) {
        gone = (RREG32(dev, activeReg) & 1u) == 0u;
        if (!gone) IODelay(1);
    }
    grbm_select(dev, 0u, 0u, 0u, 0u);
    (void)rlc_safe_mode(dev, false);
    MES_LOG("%s queue %u.%u (vmid=%u rptr=%#x) reset by registers: %s", gfx ? "graphics" : "compute",
            hqd.pipe, hqd.queue, liveVmid, hqd.rptr, gone ? "gone" : requested ? "still active" : "no index mutex");
    return gone ? kIOReturnSuccess : kIOReturnTimeout;
}

kern_return_t mes_trap_vmid_waves_until(const DeviceContext &dev, uint32_t vmid, uint32_t maxMs,
                                        bool (*doneFn)(void *), void *doneCtx,
                                        uint32_t *outPulses, bool callerHoldsGfxOff) {
    if (outPulses) *outPulses = 0u;
    const uint32_t trapCmd = garnet_sq_trap::sq_cmd_host_trap_vmid(vmid);
    if (trapCmd == 0u) return kIOReturnBadArgument;
    if (!dev.ip.isResolved(IPBlock::GC, 0) || !dev.ip.isResolved(IPBlock::GC, 1)) {
        return kIOReturnNotReady;
    }

    ScopedGfxOffGuard gfxGuard(dev, !callerHoldsGfxOff);
    if (!gfxGuard.ok()) return gfxGuard.status();
    if (callerHoldsGfxOff && !dev.gfxoffAwakeForMmio()) return kIOReturnNotReady;

    const uint32_t indexReg = SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::GRBM_GFX_INDEX, GFXRegs::GRBM_GFX_INDEX);
    const uint32_t sqCmdReg = SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::SQ_CMD, GFXRegs::SQ_CMD);
    const uint32_t limit = (maxMs == 0u) ? 1u : maxMs;

    uint32_t pulses = 0u;
    bool completed = false;
    for (uint32_t ms = 0u; ms < limit; ++ms) {
        if (doneFn && doneFn(doneCtx)) {
            completed = true;
            break;
        }
        if (pcie_link_lost(dev)) {
            if (outPulses) *outPulses = pulses;
            return kIOReturnNotAttached;
        }

        // Acquire ScopedGrbmSelect + rlc_safe_mode + gfx_index_mutex strictly per pulse
        // so no hardware mutex is ever held across IOSleep(1).
        bool sent = false;
        {
            const ScopedGrbmSelect select;
            if (!rlc_safe_mode(dev, true)) {
                if (outPulses) *outPulses = pulses;
                return kIOReturnTimeout;
            }
            if (gfx_index_mutex(dev, true)) {
                const uint32_t savedIndex = RREG32(dev, indexReg);
                WREG32(dev, indexReg, garnet_sq_trap::kGrbmGfxIndexBroadcastAll);
                WREG32(dev, sqCmdReg, trapCmd);
                WREG32(dev, indexReg, savedIndex);
                (void)gfx_index_mutex(dev, false);
                sent = true;
            }
            (void)rlc_safe_mode(dev, false);
        }
        if (!sent) {
            if (outPulses) *outPulses = pulses;
            return kIOReturnTimeout;
        }
        ++pulses;

        if (doneFn && doneFn(doneCtx)) {
            completed = true;
            break;
        }
        if (ms + 1u < limit) {
            IOSleep(1);
        }
    }
    if (outPulses) *outPulses = pulses;
    if (!doneFn) return kIOReturnSuccess;
    return completed ? kIOReturnSuccess : kIOReturnTimeout;
}

kern_return_t mes_trap_vmid_waves(const DeviceContext &dev, uint32_t vmid,
                                  uint32_t pulses, bool callerHoldsGfxOff) {
    return mes_trap_vmid_waves_until(dev, vmid, pulses, nullptr, nullptr, nullptr, callerHoldsGfxOff);
}

bool mes_timeout_seen() {
    return __atomic_load_n(&gMesTimeouts, __ATOMIC_SEQ_CST) !=
           __atomic_load_n(&gMesTimeoutsCleared, __ATOMIC_SEQ_CST);
}

kern_return_t mes_alloc_storage(DeviceContext &dev, MESInstance &inst, GMCContext &gmc, MESPipe pipe) {
    if (inst.inited) return kIOReturnSuccess;
    const uint32_t p = static_cast<uint32_t>(pipe);
    if (p >= kMaxMESPipes) return kIOReturnBadArgument;

    kern_return_t r = mes_alloc_gart_block(dev, gmc, kMES_EOP_SIZE, inst.eop_mem, &inst.eop_bus, &inst.eop_cpu);
    if (r != kIOReturnSuccess) return r;
    r = mes_alloc_gart_block(dev, gmc, kMES_MQD_SIZE, inst.mqd_mem, &inst.mqd_bus, &inst.mqd_cpu);
    if (r != kIOReturnSuccess) return r;
    r = mes_alloc_gart_block(dev, gmc, kMES_RING_SIZE, inst.ring_mem, &inst.ring_bus, &inst.ring_cpu);
    if (r != kIOReturnSuccess) return r;
    r = mes_alloc_gart_block(dev, gmc, kMES_CMD_BUF_SIZE, inst.cmd_mem, &inst.cmd_bus, &inst.cmd_cpu);
    if (r != kIOReturnSuccess) return r;
    r = mes_alloc_gart_block(dev, gmc, kASPageSize, inst.wb_mem, &inst.wb_bus, &inst.wb_cpu);
    if (r != kIOReturnSuccess) return r;

    inst.ring_rptr_gpu_addr = inst.wb_bus + 0x00u;
    inst.ring_wptr_gpu_addr = inst.wb_bus + 0x40u;
    inst.ring_size_dwords   = kMES_RING_SIZE / 4u;
    const uint32_t qslot    = (pipe == MESPipe::Sched) ? dev.doorbell.index.mes_ring0
                                                       : dev.doorbell.index.mes_ring1;
    inst.doorbell_index     = qslot << 1;
    inst.sw_wptr            = 0;
    inst.inited             = true;

    MES_LOG("pipe %u storage: eop=%#llx mqd=%#llx ring=%#llx wb=%#llx db=%#x",
            p, (unsigned long long)inst.eop_bus, (unsigned long long)inst.mqd_bus,
            (unsigned long long)inst.ring_bus, (unsigned long long)inst.wb_bus,
            inst.doorbell_index);
    return kIOReturnSuccess;
}

void mes_release_storage(GMCContext &gmc, MESContext &mes) {
    for (uint32_t p = 0; p < kMaxMESPipes; ++p) {
        MESInstance &inst = mes.pipe[p];
        if (inst.resource_1_vram.size != 0u) {
            gmc.vram_alloc.free(inst.resource_1_vram);
            inst.resource_1_vram = {};
        }
        sysmem_free(inst.status_fence_mem);
        sysmem_free(inst.sch_ctx_mem);
        sysmem_free(inst.wb_mem);
        sysmem_free(inst.cmd_mem);
        sysmem_free(inst.ring_mem);
        sysmem_free(inst.mqd_mem);
        sysmem_free(inst.eop_mem);
        inst = {};
    }
    mes.sched_ucode_loaded = false;
    mes.kiq_ucode_loaded   = false;
    mes.uni_mes_active     = false;
    mes.sched_version      = 0u;
    mes.kiq_version        = 0u;
}

kern_return_t mes_set_uc_start_addr(MESContext &mes, MESPipe pipe, uint64_t addr) {
    const uint32_t p = static_cast<uint32_t>(pipe);
    if (p >= kMaxMESPipes || addr == 0u || (addr & 3u) != 0u) return kIOReturnBadArgument;
    mes.pipe[p].uc_start_addr = addr;
    if (pipe == MESPipe::Sched) mes.sched_ucode_loaded = true;
    if (pipe == MESPipe::KIQ)   mes.kiq_ucode_loaded   = true;
    MES_LOG("pipe %u uc_start_addr=%#llx", p, (unsigned long long)addr);
    return kIOReturnSuccess;
}

kern_return_t mes_enable(const DeviceContext &dev, MESContext &mes, bool enable,
                         bool teardownOwnsGfxOff) {
    if (!dev.ip.isResolved(IPBlock::GC) || !dev.ip.isResolved(IPBlock::GC, 1)) {
        MES_LOG("enable: GC IP base unresolved");
        return kIOReturnNotReady;
    }
    ScopedGfxOffGuard gfxGuard(dev, !teardownOwnsGfxOff);
    if (!gfxGuard.ok()) return gfxGuard.status();
    if (teardownOwnsGfxOff && !dev.gfxoffHwAwakeForTeardown()) return kIOReturnNotReady;

    const uint32_t cntlReg = mes_reg(dev, MESRegs::CP_MES_CNTL);
    if (!enable) {
        uint32_t v = RREG32(dev, cntlReg);
        v = REG_SET_FIELD(v, CP_MES_CNTL, MES_PIPE0_ACTIVE, 0);
        v = REG_SET_FIELD(v, CP_MES_CNTL, MES_PIPE1_ACTIVE, 0);
        v = REG_SET_FIELD(v, CP_MES_CNTL, MES_INVALIDATE_ICACHE, 1);
        v = REG_SET_FIELD(v, CP_MES_CNTL, MES_PIPE0_RESET, 1);
        v = REG_SET_FIELD(v, CP_MES_CNTL, MES_PIPE1_RESET, 1);
        v = REG_SET_FIELD(v, CP_MES_CNTL, MES_HALT, 1);
        WREG32(dev, cntlReg, v);
        (void)RREG32(dev, cntlReg);
        mes.pipe[0].enabled = false;
        mes.pipe[1].enabled = false;
        return kIOReturnSuccess;
    }

    for (uint32_t p = 0; p < kMaxMESPipes; ++p) {
        if (!mes.pipe[p].inited || mes.pipe[p].uc_start_addr == 0u) return kIOReturnNotReady;
    }

    const uint32_t pcReg         = mes_reg(dev, MESRegs::CP_MES_INSTR_PNTR);
    const uint32_t mscratchLoReg = mes_reg(dev, MESRegs::CP_MES_MSCRATCH_LO);
    const uint32_t mscratchHiReg = mes_reg(dev, MESRegs::CP_MES_MSCRATCH_HI);
    for (uint32_t attempt = 0u; attempt < kMES_EnableMaxAttempts; ++attempt) {
        const kern_return_t hkr = mes_enable(dev, mes, false);
        if (hkr != kIOReturnSuccess) return hkr;

        for (uint32_t pipe = 0; pipe < kMaxMESPipes; ++pipe) {
            grbm_select(dev, 3u, pipe, 0u, 0u);
            WREG32(dev, mscratchLoReg, 0u);
            WREG32(dev, mscratchHiReg, 0u);
            uint32_t v = RREG32(dev, cntlReg);
            if (pipe == 0u) v = REG_SET_FIELD(v, CP_MES_CNTL, MES_PIPE0_RESET, 1);
            else            v = REG_SET_FIELD(v, CP_MES_CNTL, MES_PIPE1_RESET, 1);
            WREG32(dev, cntlReg, v);

            const uint64_t addr = mes.pipe[pipe].uc_start_addr >> 2;
            WREG32(dev, mes_reg(dev, MESRegs::CP_MES_PRGRM_CNTR_START), static_cast<uint32_t>(addr));
            WREG32(dev, mes_reg(dev, MESRegs::CP_MES_PRGRM_CNTR_START_HI), static_cast<uint32_t>(addr >> 32));

            v = REG_SET_FIELD(0u, CP_MES_CNTL, MES_PIPE0_ACTIVE, 1);
            if (pipe != 0u) v = REG_SET_FIELD(v, CP_MES_CNTL, MES_PIPE1_ACTIVE, 1);
            WREG32(dev, cntlReg, v);
        }
        grbm_select(dev, 0u, 0u, 0u, 0u);
        IODelay(500);

        uint32_t pc[kMaxMESPipes] = {0u, 0u};
        bool running = false;
        for (uint32_t poll = 0u; poll < 20u; ++poll) {
            for (uint32_t pipe = 0u; pipe < kMaxMESPipes; ++pipe) {
                grbm_select(dev, 3u, pipe, 0u, 0u);
                pc[pipe] = RREG32(dev, pcReg);
            }
            grbm_select(dev, 0u, 0u, 0u, 0u);
            if (mes_instr_pntr_running(pc[0]) && mes_instr_pntr_running(pc[1])) {
                running = true;
                break;
            }
            if (pcie_check_mmio_val(dev, pcReg, pc[0]) || pcie_check_mmio_val(dev, pcReg, pc[1])) {
                return kIOReturnNotAttached;
            }
            if (pc[0] == 0xFFFFFFFFu || pc[1] == 0xFFFFFFFFu) break;
            IODelay(50);
        }
        if (running) {
            mes.pipe[0].enabled = true;
            mes.pipe[1].enabled = true;
            MES_LOG("enable: SCHED (pc=%#x) and KIQ (pc=%#x) active (attempt %u/%u)",
                    pc[0], pc[1], attempt + 1u, kMES_EnableMaxAttempts);
            return kIOReturnSuccess;
        }
        MES_LOG("enable: attempt %u/%u stalled (sched_pc=%#x kiq_pc=%#x)",
                attempt + 1u, kMES_EnableMaxAttempts, pc[0], pc[1]);
    }

    (void)mes_enable(dev, mes, false);
    return kIOReturnTimeout;
}

kern_return_t mes_kiq_setting(const DeviceContext &dev, uint32_t me, uint32_t pipe, uint32_t queue) {
    if (!dev.ip.isResolved(IPBlock::GC) || !dev.ip.isResolved(IPBlock::GC, 1)) return kIOReturnNotReady;
    ScopedGfxOffGuard gfxGuard(dev);
    if (!gfxGuard.ok()) return gfxGuard.status();
    const uint32_t reg = mes_reg(dev, MESRegs::RLC_CP_SCHEDULERS);
    uint32_t tmp = RREG32(dev, reg);
    tmp &= 0xffffff00u;
    tmp |= ((me & 0x7u) << 5) | ((pipe & 0x3u) << 3) | (queue & 0x7u);
    WREG32(dev, reg, tmp | 0x80u);
    return kIOReturnSuccess;
}

kern_return_t mes_enable_unmapped_doorbell_handling(const DeviceContext &dev, bool enable) {
    if (!dev.ip.isResolved(IPBlock::GC) || !dev.ip.isResolved(IPBlock::GC, 1)) return kIOReturnNotReady;
    ScopedGfxOffGuard gfxGuard(dev);
    if (!gfxGuard.ok()) return gfxGuard.status();
    const uint32_t reg = mes_reg(dev, MESRegs::CP_UNMAPPED_DOORBELL);
    uint32_t data = RREG32(dev, reg);
    data &= ~CP_UNMAPPED_DOORBELL__PROC_LSB_MASK;
    // Match Garnet's 4 KiB (1-page) per-session BAR2 doorbell stride so adjacent sessions do not alias.
    data |= 0xcu << CP_UNMAPPED_DOORBELL__PROC_LSB__SHIFT;
    if (enable) data |= (1u << CP_UNMAPPED_DOORBELL__ENABLE__SHIFT);
    else        data &= ~(1u << CP_UNMAPPED_DOORBELL__ENABLE__SHIFT);
    WREG32(dev, reg, data);
    return kIOReturnSuccess;
}

kern_return_t mes_read_sched_version(const DeviceContext &dev, MESContext &mes, MESPipe pipe) {
    const uint32_t p = static_cast<uint32_t>(pipe);
    if (p >= kMaxMESPipes) return kIOReturnBadArgument;
    if (!dev.ip.isResolved(IPBlock::GC) || !dev.ip.isResolved(IPBlock::GC, 1)) return kIOReturnNotReady;
    ScopedGfxOffGuard gfxGuard(dev);
    if (!gfxGuard.ok()) return gfxGuard.status();

    grbm_select(dev, 3u, p, 0u, 0u);
    const uint32_t v = RREG32(dev, mes_reg(dev, MESRegs::CP_MES_GP3_LO));
    grbm_select(dev, 0u, 0u, 0u, 0u);

    if (pipe == MESPipe::Sched) mes.sched_version = v;
    else                        mes.kiq_version   = v;
    MES_LOG("pipe %u version=%#x (masked=%#x)", p, v, v & kMES_VERSION_MASK);
    return kIOReturnSuccess;
}

kern_return_t mes_queue_init(const DeviceContext &dev, MESContext &mes, MESPipe pipe) {
    const uint32_t p = static_cast<uint32_t>(pipe);
    if (p >= kMaxMESPipes) return kIOReturnBadArgument;
    MESInstance &inst = mes.pipe[p];
    if (!inst.inited || !inst.enabled || !inst.mqd_cpu) return kIOReturnNotReady;
    if (!dev.ip.isResolved(IPBlock::GC) || !dev.ip.isResolved(IPBlock::GC, 1)) return kIOReturnNotReady;

    inst.sw_wptr = 0ull;
    if (inst.wb_cpu) {
        memset(inst.wb_cpu, 0, kASPageSize);
    }

    const uint64_t mqdAddr = inst.mqd_bus;
    const uint32_t mqdLo   = static_cast<uint32_t>(mqdAddr) & 0xfffffffcu;
    const uint32_t mqdHi   = static_cast<uint32_t>(mqdAddr >> 32);

    const uint64_t hqdAddr = inst.ring_bus >> 8;
    const uint32_t pqLo    = static_cast<uint32_t>(hqdAddr);
    const uint32_t pqHi    = static_cast<uint32_t>(hqdAddr >> 32);

    const uint64_t rptrAddr = inst.ring_rptr_gpu_addr;
    const uint32_t rptrLo   = static_cast<uint32_t>(rptrAddr) & 0xfffffffcu;
    const uint32_t rptrHi   = static_cast<uint32_t>(rptrAddr >> 32) & 0xffffu;

    const uint64_t wptrAddr = inst.ring_wptr_gpu_addr;
    const uint32_t wptrLo   = static_cast<uint32_t>(wptrAddr) & 0xfffffff8u;
    const uint32_t wptrHi   = static_cast<uint32_t>(wptrAddr >> 32) & 0xffffu;

    uint32_t pqCtrl = kCP_HQD_PQ_CONTROL_DEFAULT;
    pqCtrl = REG_SET_FIELD(pqCtrl, CP_HQD_PQ_CONTROL, QUEUE_SIZE,
                           order_base_2_u32(inst.ring_size_dwords) - 1u);
    pqCtrl = REG_SET_FIELD(pqCtrl, CP_HQD_PQ_CONTROL, RPTR_BLOCK_SIZE,
                           order_base_2_u32(4096u / 4u) - 1u);
    pqCtrl = REG_SET_FIELD(pqCtrl, CP_HQD_PQ_CONTROL, UNORD_DISPATCH, 1);
    pqCtrl = REG_SET_FIELD(pqCtrl, CP_HQD_PQ_CONTROL, TUNNEL_DISPATCH, 0);
    pqCtrl = REG_SET_FIELD(pqCtrl, CP_HQD_PQ_CONTROL, PRIV_STATE, 1);
    pqCtrl = REG_SET_FIELD(pqCtrl, CP_HQD_PQ_CONTROL, KMD_QUEUE, 1);
    pqCtrl = REG_SET_FIELD(pqCtrl, CP_HQD_PQ_CONTROL, NO_UPDATE_RPTR, 1);

    uint32_t dbCtrl = 0;
    dbCtrl = REG_SET_FIELD(dbCtrl, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_OFFSET, inst.doorbell_index);
    dbCtrl = REG_SET_FIELD(dbCtrl, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_EN, 1);

    uint32_t persist = kCP_HQD_PERSISTENT_STATE_DEFAULT;
    persist = REG_SET_FIELD(persist, CP_HQD_PERSISTENT_STATE, PRELOAD_SIZE, 0x55);

    uint32_t mqdCtrl = kCP_MQD_CONTROL_DEFAULT;
    mqdCtrl = REG_SET_FIELD(mqdCtrl, CP_MQD_CONTROL, VMID, 0);

    const uint64_t eopAddr = inst.eop_bus >> 8;
    const uint32_t eopLo   = static_cast<uint32_t>(eopAddr);
    const uint32_t eopHi   = static_cast<uint32_t>(eopAddr >> 32);
    uint32_t eopCtrl = kCP_HQD_EOP_CONTROL_DEFAULT;
    eopCtrl = (eopCtrl & ~0x3fu) | ((order_base_2_u32(kMES_EOP_SIZE / 4u) - 1u) & 0x3fu);

    auto *mqd = static_cast<uint32_t *>(inst.mqd_cpu);
    memset(mqd, 0, kMES_MQD_SIZE);
    mqd[ComputeMqdOff::header]                         = 0xC0310800u;
    mqd[ComputeMqdOff::compute_pipelinestat_enable]    = 1u;
    mqd[ComputeMqdOff::compute_static_thread_mgmt_se0] = 0xffffffffu;
    mqd[ComputeMqdOff::compute_static_thread_mgmt_se1] = 0xffffffffu;
    mqd[ComputeMqdOff::compute_static_thread_mgmt_se2] = 0xffffffffu;
    mqd[ComputeMqdOff::compute_static_thread_mgmt_se3] = 0xffffffffu;
    mqd[ComputeMqdOff::compute_misc_reserved]          = 7u;
    mqd[ComputeMqdOff::cp_hqd_ib_control]              = 0x00300000u;
    mqd[ComputeMqdOff::cp_hqd_iq_timer]                = 0u;
    mqd[ComputeMqdOff::cp_hqd_quantum]                 = 0u;
    mqd[ComputeMqdOff::cp_mqd_base_addr_lo]            = mqdLo;
    mqd[ComputeMqdOff::cp_mqd_base_addr_hi]            = mqdHi;
    mqd[ComputeMqdOff::cp_hqd_active]                  = 1u;
    mqd[ComputeMqdOff::cp_hqd_vmid]                    = 0u;
    mqd[ComputeMqdOff::cp_hqd_persistent_state]        = persist;
    mqd[ComputeMqdOff::cp_hqd_pq_base_lo]              = pqLo;
    mqd[ComputeMqdOff::cp_hqd_pq_base_hi]              = pqHi;
    mqd[ComputeMqdOff::cp_hqd_pq_rptr_report_addr_lo]  = rptrLo;
    mqd[ComputeMqdOff::cp_hqd_pq_rptr_report_addr_hi]  = rptrHi;
    mqd[ComputeMqdOff::cp_hqd_pq_wptr_poll_addr_lo]    = wptrLo;
    mqd[ComputeMqdOff::cp_hqd_pq_wptr_poll_addr_hi]    = wptrHi;
    mqd[ComputeMqdOff::cp_hqd_pq_doorbell_control]     = dbCtrl;
    mqd[ComputeMqdOff::cp_hqd_pq_control]              = pqCtrl;
    mqd[ComputeMqdOff::cp_mqd_control]                 = mqdCtrl;
    mqd[ComputeMqdOff::cp_hqd_eop_base_addr_lo]        = eopLo;
    mqd[ComputeMqdOff::cp_hqd_eop_base_addr_hi]        = eopHi;
    mqd[ComputeMqdOff::cp_hqd_eop_control]             = eopCtrl;
    mqd[ComputeMqdOff::cp_hqd_pq_wptr_lo]              = 0u;
    mqd[ComputeMqdOff::cp_hqd_pq_wptr_hi]              = 0u;
    mqd[ComputeMqdOff::reserved_184]                   = 1u << 15;
    sysmem_wmb();
    amdgpu_hdp_flush(dev);

    // On uni-MES, KIQ maps the SCHED pipe from its uploaded MQD using ADD_QUEUE(SCHQ).
    if (pipe == MESPipe::Sched && mes.uni_mes_active && mes.pipe[1].inited && mes.pipe[1].enabled) {
        MES_AddQueue pkt{};
        pkt.header.u32All  = mes_api_header(kMES_API_TYPE_SCHEDULER, MESSchOp::ADD_QUEUE,
                                            kMES_API_FRAME_DWORDS);
        pkt.pipe_id        = p;
        pkt.queue_id       = 0u;
        pkt.doorbell_offset = inst.doorbell_index;
        pkt.mqd_addr       = inst.mqd_bus;
        pkt.wptr_addr      = inst.ring_wptr_gpu_addr;
        pkt.queue_type     = kMESQueueType_SCHQ;
        pkt.flags          = kAddQueueFlag_map_legacy_kq;
        return mes_submit_pkt(dev, mes, MESPipe::KIQ,
                              reinterpret_cast<const uint32_t *>(&pkt),
                              offsetof(MES_AddQueue, api_status) / 4u,
                              2000000u);
    }

    ScopedGfxOffGuard gfxGuard(dev);
    if (!gfxGuard.ok()) return gfxGuard.status();

    grbm_select(dev, 3u, p, 0u, 0u);
    auto reg = [&](MESRegs::Register r) { return mes_reg(dev, r); };

    {
        uint32_t v = RREG32(dev, reg(MESRegs::CP_HQD_PQ_DOORBELL_CONTROL));
        v = REG_SET_FIELD(v, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_EN, 0);
        WREG32(dev, reg(MESRegs::CP_HQD_PQ_DOORBELL_CONTROL), v);
    }
    {
        uint32_t v = RREG32(dev, reg(MESRegs::CP_HQD_VMID));
        v = REG_SET_FIELD(v, CP_HQD_VMID, VMID, 0);
        WREG32(dev, reg(MESRegs::CP_HQD_VMID), v);
    }
    WREG32(dev, reg(MESRegs::CP_MQD_BASE_ADDR),            mqdLo);
    WREG32(dev, reg(MESRegs::CP_MQD_BASE_ADDR_HI),         mqdHi);
    WREG32(dev, reg(MESRegs::CP_MQD_CONTROL),              0u);
    WREG32(dev, reg(MESRegs::CP_HQD_PQ_BASE),              pqLo);
    WREG32(dev, reg(MESRegs::CP_HQD_PQ_BASE_HI),           pqHi);
    WREG32(dev, reg(MESRegs::CP_HQD_PQ_RPTR_REPORT_ADDR),  rptrLo);
    WREG32(dev, reg(MESRegs::CP_HQD_PQ_RPTR_REPORT_ADDR_HI), rptrHi);
    WREG32(dev, reg(MESRegs::CP_HQD_PQ_CONTROL),           pqCtrl);
    WREG32(dev, reg(MESRegs::CP_HQD_PQ_WPTR_POLL_ADDR),    wptrLo);
    WREG32(dev, reg(MESRegs::CP_HQD_PQ_WPTR_POLL_ADDR_HI), wptrHi);
    WREG32(dev, reg(MESRegs::CP_HQD_PQ_DOORBELL_CONTROL),  dbCtrl);
    WREG32(dev, reg(MESRegs::CP_HQD_PERSISTENT_STATE),     persist);
    WREG32(dev, reg(MESRegs::CP_HQD_ACTIVE),               1u);
    grbm_select(dev, 0u, 0u, 0u, 0u);

    MES_LOG("queue_init: pipe=%u ring=%#llx (%u dw) db=%#x",
            p, (unsigned long long)inst.ring_bus, inst.ring_size_dwords, inst.doorbell_index);
    return kIOReturnSuccess;
}

kern_return_t mes_submit_pkt(const DeviceContext &dev, MESContext &mes, MESPipe pipe,
                             const uint32_t *pkt, uint32_t api_status_off_dw,
                             uint64_t timeout_us, bool callerHoldsGfxOff,
                             bool teardownOwnsGfxOff, const MesStuckQueue *stuck) {
    const uint32_t p = static_cast<uint32_t>(pipe);
    if (p >= kMaxMESPipes) return kIOReturnBadArgument;
    MESInstance &inst = mes.pipe[p];
    if (!inst.inited || !inst.enabled || !inst.wb_cpu || !inst.ring_cpu) return kIOReturnNotReady;
    if (pkt == nullptr || api_status_off_dw > kMES_API_FRAME_DWORDS - 4u) return kIOReturnBadArgument;

    ScopedGfxOffGuard gfxGuard(dev, !callerHoldsGfxOff && !teardownOwnsGfxOff);
    if (!gfxGuard.ok()) return gfxGuard.status();
    if (teardownOwnsGfxOff) {
        if (!dev.gfxoffHwAwakeForTeardown()) return kIOReturnNotReady;
    } else if (callerHoldsGfxOff && !dev.gfxoffAwakeForMmio()) {
        return kIOReturnNotReady;
    }

    const ScopedMesPipe pipeGuard(p);
    if (!pipeGuard.lock) return kIOReturnNoMemory;

    auto *wbBytes    = static_cast<uint8_t *>(inst.wb_cpu);
    auto *apiSlot    = reinterpret_cast<volatile uint64_t *>(wbBytes + 0xC0u);
    auto *querySlot  = reinterpret_cast<volatile uint64_t *>(wbBytes + 0xD0u);
    *apiSlot   = 0ull;
    *querySlot = 0ull;
    sysmem_wmb();

    uint32_t fence_seq = 0u;
    do { fence_seq = __atomic_add_fetch(&gMesFenceSeq, 1u, __ATOMIC_SEQ_CST) & 0x7FFFFFFFu; } while (fence_seq == 0u);
    const uint64_t fence_value = fence_seq;

    uint32_t frame[kMES_API_FRAME_DWORDS];
    memcpy(frame, pkt, sizeof(frame));
    auto *st = reinterpret_cast<MES_API_Status *>(frame + api_status_off_dw);
    st->fence_addr  = inst.wb_bus + 0xC0u;
    st->fence_value = fence_value;

    if (mes_ring_write(inst, frame, kMES_API_FRAME_DWORDS) != kMES_API_FRAME_DWORDS) {
        return kIOReturnNoSpace;
    }

    MES_QuerySchedStatus q{};
    q.header.u32All = mes_api_header(kMES_API_TYPE_SCHEDULER, MESSchOp::QUERY_SCHEDULER_STATUS,
                                     kMES_API_FRAME_DWORDS);
    auto *qst = &q.api_status;
    qst->fence_addr  = inst.wb_bus + 0xD0u;
    qst->fence_value = fence_value;

    if (mes_ring_write(inst, reinterpret_cast<const uint32_t *>(&q), kMES_API_FRAME_DWORDS) !=
        kMES_API_FRAME_DWORDS) {
        return kIOReturnNoSpace;
    }

    const kern_return_t kr = mes_kick_doorbell(dev, inst);
    if (kr != kIOReturnSuccess) return kr;

    uint64_t elapsed_us = 0u;
    uint64_t nextLinkProbeUs = garnet_pcie::kSlowWaitProbeUs;
    while (true) {
        sysmem_rmb();
        const uint64_t v = *querySlot;
        if ((v & 0xFFFFFFFFull) == fence_value) {
            sysmem_rmb();
            const uint64_t apiVal = *apiSlot;
            if ((apiVal & 0xFFFFFFFFull) == fence_value) {
                return kIOReturnSuccess;
            }
            MES_LOG("submit_pkt: pipe %u API failed (op=%u api=%#llx want=%#llx)",
                    p, (frame[0] >> 4) & 0xFFu, (unsigned long long)apiVal, (unsigned long long)fence_value);
            return kIOReturnError;
        }
        if (pcie_link_lost(dev)) return kIOReturnNotAttached;
        if (elapsed_us >= nextLinkProbeUs) {
            if (pcie_poll_link_lost(dev)) return kIOReturnNotAttached;
            nextLinkProbeUs += garnet_pcie::kSlowWaitProbeUs;
        }
        if (stuck != nullptr && elapsed_us >= kMesStuckQueueUs) {
            (void)mes_reset_user_hqd(dev, stuck->queue_type, stuck->doorbell);
            stuck = nullptr;
        }
        if (elapsed_us >= timeout_us) break;
        if (elapsed_us < 2000u) {
            IODelay(20);
            elapsed_us += 20u;
        } else {
            IOSleep(1);
            elapsed_us += 1000u;
        }
    }

    __atomic_add_fetch(&gMesTimeouts, 1u, __ATOMIC_SEQ_CST);
    MES_LOG("submit_pkt: pipe %u timeout after %llu us (api=%#llx query=%#llx want=%#llx)",
            p, (unsigned long long)elapsed_us,
            (unsigned long long)*apiSlot, (unsigned long long)*querySlot,
            (unsigned long long)fence_value);
    mes_log_queue_state(dev, inst, p, teardownOwnsGfxOff);
    return kIOReturnTimeout;
}

kern_return_t mes_query_sched_status(const DeviceContext &dev, MESContext &mes, MESPipe pipe) {
    MES_QuerySchedStatus pkt{};
    pkt.header.u32All = mes_api_header(kMES_API_TYPE_SCHEDULER, MESSchOp::QUERY_SCHEDULER_STATUS,
                                       kMES_API_FRAME_DWORDS);
    return mes_submit_pkt(dev, mes, pipe,
                          reinterpret_cast<const uint32_t *>(&pkt),
                          offsetof(MES_QuerySchedStatus, api_status) / 4u,
                          2000000u);
}

kern_return_t mes_set_hw_resources(DeviceContext &dev, MESContext &mes, GMCContext &gmc,
                                   const MESSetHwResourcesInput &in, MESPipe pipe) {
    const uint32_t p = static_cast<uint32_t>(pipe);
    if (p >= kMaxMESPipes) return kIOReturnBadArgument;
    MESInstance &inst = mes.pipe[p];
    if (!inst.inited || !inst.enabled) return kIOReturnNotReady;

    MES_SetHwResources pkt{};
    if (!mes_set_register_bases(dev.ip, pkt)) {
        MES_LOG("set_hw_resources: required GC/MMHUB/OSSSYS register bases unresolved");
        return kIOReturnNotReady;
    }

    if (inst.sch_ctx_bus == 0u) {
        const kern_return_t r = mes_alloc_gart_block(
            dev, gmc, kMES_SchCtxBytes, inst.sch_ctx_mem, &inst.sch_ctx_bus, nullptr);
        if (r != kIOReturnSuccess) return r;
    }
    if (inst.status_fence_bus == 0u) {
        const kern_return_t r = mes_alloc_gart_block(
            dev, gmc, kMES_StatusFenceBytes, inst.status_fence_mem, &inst.status_fence_bus, nullptr);
        if (r != kIOReturnSuccess) return r;
    }

    pkt.header.u32All = mes_api_header(kMES_API_TYPE_SCHEDULER, MESSchOp::SET_HW_RSRC,
                                       kMES_API_FRAME_DWORDS);
    if (pipe == MESPipe::Sched) {
        pkt.vmid_mask_mmhub  = in.vmid_mask_mmhub;
        pkt.vmid_mask_gfxhub = in.vmid_mask_gfxhub;
        pkt.gds_size         = 0u;
        pkt.paging_vmid      = 0u;
        for (int i = 0; i < 8; ++i) pkt.compute_hqd_mask[i]     = in.compute_hqd_mask[i];
        for (int i = 0; i < 2; ++i) pkt.gfx_hqd_mask[i]         = in.gfx_hqd_mask[i];
        for (int i = 0; i < 2; ++i) pkt.sdma_hqd_mask[i]        = in.sdma_hqd_mask[i];
        for (int i = 0; i < 5; ++i) pkt.aggregated_doorbells[i] = in.aggregated_doorbells[i];
    }

    pkt.g_sch_ctx_gpu_mc_ptr          = inst.sch_ctx_bus;
    pkt.query_status_fence_gpu_mc_ptr = inst.status_fence_bus;
    pkt.flags = kSetHwRsrcFlag_disable_reset
              | kSetHwRsrcFlag_disable_mes_log
              | kSetHwRsrcFlag_use_different_vmid_compute
              | kSetHwRsrcFlag_enable_reg_active_poll
              | kSetHwRsrcFlag_enable_level_process_quantum_check
              | kSetHwRsrcFlag_unmapped_doorbell_handling_BASIC_PLUS;
    pkt.oversubscription_timer = (pipe == MESPipe::Sched)
        ? mes_oversubscription_timer(mes.sched_version)
        : mes_oversubscription_timer(mes.kiq_version);

    return mes_submit_pkt(dev, mes, pipe,
                          reinterpret_cast<const uint32_t *>(&pkt),
                          offsetof(MES_SetHwResources, api_status) / 4u,
                          2000000u);
}

kern_return_t mes_set_hw_resources_1(DeviceContext &dev, MESContext &mes, GMCContext &gmc, MESPipe pipe) {
    const uint32_t p = static_cast<uint32_t>(pipe);
    if (p >= kMaxMESPipes) return kIOReturnBadArgument;
    MESInstance &inst = mes.pipe[p];
    if (!inst.inited || !inst.enabled) return kIOReturnNotReady;
    if (!dev.ip.isResolved(IPBlock::GC) || !dev.ip.isResolved(IPBlock::GC, 1)) return kIOReturnNotReady;

    if (inst.resource_1_bus == 0u) {
        if (!gmc.vram_alloc.is_inited()) return kIOReturnNotReady;
        if (!gmc.vram_alloc.alloc(kMES_Resource1Bytes, kASPageSize, &inst.resource_1_vram)) {
            return kIOReturnNoMemory;
        }
        const uint64_t off = inst.resource_1_vram.gpu_va - gmc.vram_start;
        bar0_memset_vram(dev, off, 0u, kMES_Resource1Bytes);
        amdgpu_hdp_flush(dev);
        inst.resource_1_bus = inst.resource_1_vram.gpu_va;
    }

    MES_SetHwResources1 pkt{};
    pkt.header.u32All = mes_api_header(kMES_API_TYPE_SCHEDULER, MESSchOp::SET_HW_RSRC_1,
                                       kMES_API_FRAME_DWORDS);
    pkt.mes_kiq_unmap_timeout        = 0xau;
    pkt.cleaner_shader_fence_mc_addr = inst.resource_1_bus;

    return mes_submit_pkt(dev, mes, pipe,
                          reinterpret_cast<const uint32_t *>(&pkt),
                          offsetof(MES_SetHwResources1, api_status) / 4u,
                          2000000u);
}

kern_return_t mes_init_aggregated_doorbell(const DeviceContext &dev, const uint32_t doorbells[5]) {
    if (!dev.ip.isResolved(IPBlock::GC) || !dev.ip.isResolved(IPBlock::GC, 1)) return kIOReturnNotReady;
    ScopedGfxOffGuard gfxGuard(dev);
    if (!gfxGuard.ok()) return gfxGuard.status();
    auto reg = [&](MESRegs::Register r) { return mes_reg(dev, r); };

    const MESRegs::Register ctrlRegs[5] = {
        MESRegs::CP_MES_DOORBELL_CONTROL1,
        MESRegs::CP_MES_DOORBELL_CONTROL2,
        MESRegs::CP_MES_DOORBELL_CONTROL3,
        MESRegs::CP_MES_DOORBELL_CONTROL4,
        MESRegs::CP_MES_DOORBELL_CONTROL5,
    };
    const uint32_t clearMask =
        CP_MES_DOORBELL_CONTROL1__DOORBELL_OFFSET_MASK
      | CP_MES_DOORBELL_CONTROL1__DOORBELL_EN_MASK
      | CP_MES_DOORBELL_CONTROL1__DOORBELL_HIT_MASK;

    for (int i = 0; i < 5; ++i) {
        uint32_t v = RREG32(dev, reg(ctrlRegs[i]));
        v &= ~clearMask;
        v = REG_SET_FIELD(v, CP_MES_DOORBELL_CONTROL1, DOORBELL_OFFSET, doorbells[i]);
        v = REG_SET_FIELD(v, CP_MES_DOORBELL_CONTROL1, DOORBELL_EN, 1);
        WREG32(dev, reg(ctrlRegs[i]), v);
    }

    const uint32_t gfxCtrl = (1u << CP_HQD_GFX_CONTROL__DB_UPDATED_MSG_EN__SHIFT);
    WREG32(dev, reg(MESRegs::CP_HQD_GFX_CONTROL), gfxCtrl);
    return kIOReturnSuccess;
}

kern_return_t mes_add_hw_queue(const DeviceContext &dev, MESContext &mes, const MESAddQueueInput &in,
                               bool callerHoldsGfxOff) {
    if (!mes.pipe[0].inited || !mes.pipe[0].enabled) return kIOReturnNotReady;
    if (!dev.ip.isResolved(IPBlock::GC) || !dev.ip.isResolved(IPBlock::GC, 1)) return kIOReturnNotReady;

    MES_AddQueue pkt{};
    pkt.header.u32All = mes_api_header(kMES_API_TYPE_SCHEDULER, MESSchOp::ADD_QUEUE,
                                       kMES_API_FRAME_DWORDS);
    pkt.process_id                 = in.process_id;
    pkt.page_table_base_addr       = in.page_table_base_addr;
    pkt.process_va_start           = in.process_va_start;
    pkt.process_va_end             = in.process_va_end;
    pkt.process_quantum            = in.process_quantum;
    pkt.process_context_addr       = in.process_context_addr;
    pkt.gang_quantum               = in.gang_quantum;
    pkt.gang_context_addr          = in.gang_context_addr;
    pkt.inprocess_gang_priority    = in.inprocess_gang_priority;
    pkt.gang_global_priority_level = in.gang_global_priority_level;
    pkt.doorbell_offset            = in.doorbell_offset;
    pkt.mqd_addr                   = in.mqd_addr;
    pkt.wptr_addr                  = in.wptr_addr;
    pkt.queue_type                 = in.queue_type;
    pkt.pipe_id                    = in.pipe_id;
    pkt.queue_id                   = in.queue_id;
    pkt.trap_handler_addr          = in.trap_en ? in.trap_handler_addr : 0ull;
    pkt.vm_context_cntl            = in.vm_context_cntl;
    pkt.flags                      = in.flags | (in.trap_en ? kAddQueueFlag_trap_en : 0u);

    return mes_submit_pkt(dev, mes, MESPipe::Sched,
                          reinterpret_cast<const uint32_t *>(&pkt),
                          offsetof(MES_AddQueue, api_status) / 4u,
                          2000000u, callerHoldsGfxOff);
}

kern_return_t mes_remove_hw_queue_flags(const DeviceContext &dev, MESContext &mes,
                                        uint32_t queue_type, uint32_t pipe_id,
                                        uint32_t queue_id, uint32_t doorbell_offset,
                                        uint32_t flags, bool callerHoldsGfxOff,
                                        bool teardownOwnsGfxOff) {
    if (!mes.pipe[0].inited || !mes.pipe[0].enabled) return kIOReturnNotReady;

    MES_RemoveQueue pkt{};
    pkt.header.u32All   = mes_api_header(kMES_API_TYPE_SCHEDULER, MESSchOp::REMOVE_QUEUE,
                                         kMES_API_FRAME_DWORDS);
    pkt.doorbell_offset = doorbell_offset;
    pkt.flags           = flags;
    pkt.pipe_id         = pipe_id;
    pkt.queue_id        = queue_id;
    pkt.queue_type      = queue_type;

    return mes_submit_pkt(dev, mes, MESPipe::Sched,
                          reinterpret_cast<const uint32_t *>(&pkt),
                          offsetof(MES_RemoveQueue, api_status) / 4u,
                          1000000u, callerHoldsGfxOff, teardownOwnsGfxOff);
}

kern_return_t mes_remove_hw_queue(const DeviceContext &dev, MESContext &mes,
                                  uint32_t queue_type, uint32_t pipe_id,
                                  uint32_t queue_id, uint32_t doorbell_offset,
                                  bool teardownOwnsGfxOff) {
    return mes_remove_hw_queue_flags(dev, mes, queue_type, pipe_id, queue_id, doorbell_offset,
                                     kRemoveQueueFlag_unmap_legacy_queue,
                                     /*callerHoldsGfxOff=*/false, teardownOwnsGfxOff);
}

kern_return_t mes_reset_legacy_gfx_queue(const DeviceContext &dev, MESContext &mes,
                                         uint32_t pipe_id, uint32_t queue_id, uint32_t vmid,
                                         uint64_t mqd_mc_addr, uint32_t doorbell_offset,
                                         uint64_t wptr_addr, bool callerHoldsGfxOff) {
    if (!mes.pipe[0].inited || !mes.pipe[0].enabled) return kIOReturnNotReady;

    MES_ResetQueue pkt{};
    pkt.header.u32All = mes_api_header(kMES_API_TYPE_SCHEDULER,
                                       MESSchOp::RESET,
                                       kMES_API_FRAME_DWORDS);
    pkt.flags              = kResetFlag_reset_legacy_gfx;
    pkt.queue_type         = kMESQueueType_GFX;
    pkt.pipe_id_lp         = pipe_id;
    pkt.queue_id_lp        = queue_id;
    pkt.vmid_id_lp         = vmid;
    pkt.mqd_mc_addr_lp     = mqd_mc_addr;
    pkt.doorbell_offset_lp = doorbell_offset;
    pkt.wptr_addr_lp       = wptr_addr;

    return mes_submit_pkt(dev, mes, MESPipe::Sched,
                          reinterpret_cast<const uint32_t *>(&pkt),
                          offsetof(MES_ResetQueue, api_status) / 4u,
                          /*timeout_us=*/2000000, callerHoldsGfxOff);
}

kern_return_t mes_reset_legacy_compute_queue(const DeviceContext &dev, MESContext &mes,
                                             uint32_t pipe_id, uint32_t queue_id,
                                             uint32_t doorbell_offset,
                                             bool callerHoldsGfxOff) {
    if (!mes.pipe[0].inited || !mes.pipe[0].enabled) return kIOReturnNotReady;

    MES_ResetQueue pkt{};
    mes_build_reset_legacy_compute_queue_pkt(pkt, doorbell_offset);

    const kern_return_t r = mes_submit_pkt(dev, mes, MESPipe::Sched,
                                           reinterpret_cast<const uint32_t *>(&pkt),
                                           offsetof(MES_ResetQueue, api_status) / 4u,
                                           /*timeout_us=*/2000000, callerHoldsGfxOff);
    if (r != kIOReturnSuccess) return r;

    const uint32_t unmapFlags = mes_remove_after_reset_flags(true, mes.sched_version);
    return mes_remove_hw_queue_flags(dev, mes, kMESQueueType_COMPUTE, pipe_id, queue_id,
                                     doorbell_offset, unmapFlags, callerHoldsGfxOff);
}

kern_return_t mes_unmap_sched_queue(const DeviceContext &dev, MESContext &mes,
                                    bool teardownOwnsGfxOff) {
    if (!mes.uni_mes_active || !mes.pipe[0].inited || !mes.pipe[0].enabled ||
        !mes.pipe[1].inited || !mes.pipe[1].enabled) {
        return kIOReturnSuccess;
    }
    MES_RemoveQueue pkt{};
    pkt.header.u32All  = mes_api_header(kMES_API_TYPE_SCHEDULER, MESSchOp::REMOVE_QUEUE,
                                        kMES_API_FRAME_DWORDS);
    pkt.doorbell_offset = mes.pipe[0].doorbell_index;
    pkt.queue_type      = kMESQueueType_SCHQ;
    pkt.pipe_id         = 0u;
    pkt.queue_id        = 0u;
    // Match Linux mes_v12_0_kiq_hw_fini -> mes_v12_0_unmap_legacy_queue (unmap_legacy_queue=1).
    pkt.flags           = kRemoveQueueFlag_unmap_legacy_queue;

    return mes_submit_pkt(dev, mes, MESPipe::KIQ,
                          reinterpret_cast<const uint32_t *>(&pkt),
                          offsetof(MES_RemoveQueue, api_status) / 4u,
                          /*timeout_us=*/2000000, /*callerHoldsGfxOff=*/false,
                          teardownOwnsGfxOff);
}

kern_return_t mes_init_full(DeviceContext &dev, PSPContext &psp,
                            GMCContext &gmc, MESContext &mes) {
    (void)psp;

    if (!dev.ip.isResolved(IPBlock::GC) || !dev.ip.isResolved(IPBlock::GC, 1)) {
        MES_LOG("init_full: GC IP base unresolved");
        return kIOReturnNotReady;
    }
    if (!kEnableUniMES || !mes.sched_ucode_loaded || !mes.kiq_ucode_loaded) {
        return kIOReturnNotReady;
    }

    const uint32_t timeoutsBefore = __atomic_load_n(&gMesTimeouts, __ATOMIC_SEQ_CST);
    for (uint32_t p = 0; p < kMaxMESPipes; ++p) {
        const kern_return_t ar = mes_alloc_storage(dev, mes.pipe[p], gmc, static_cast<MESPipe>(p));
        if (ar != kIOReturnSuccess) return ar;
    }
    mes.uni_mes_active = true;

    kern_return_t r = mes_kiq_setting(dev, 3u, 1u, 0u);
    if (r != kIOReturnSuccess) return r;
    r = mes_enable(dev, mes, true);
    if (r != kIOReturnSuccess) return r;

    r = mes_queue_init(dev, mes, MESPipe::KIQ);
    if (r != kIOReturnSuccess) { (void)mes_enable(dev, mes, false); return r; }
    r = mes_read_sched_version(dev, mes, MESPipe::KIQ);
    if (r != kIOReturnSuccess) { (void)mes_enable(dev, mes, false); return r; }

    // Configure KIQ resources before mapping SCHED via KIQ ADD_QUEUE(SCHQ).
    MESSetHwResourcesInput kiqIn{};
    r = mes_set_hw_resources(dev, mes, gmc, kiqIn, MESPipe::KIQ);
    if (r != kIOReturnSuccess) {
        MES_LOG("init_full: KIQ set_hw_resources failed (%#x)", r);
        (void)mes_enable(dev, mes, false);
        return r;
    }
    if ((mes.kiq_version & kMES_VERSION_MASK) >= kMES_HwResources1MinSchedVersion) {
        const kern_return_t kr1 = mes_set_hw_resources_1(dev, mes, gmc, MESPipe::KIQ);
        if (kr1 != kIOReturnSuccess) {
            MES_LOG("init_full: KIQ set_hw_resources_1 failed (%#x) — continuing", kr1);
        }
    }

    r = mes_enable_unmapped_doorbell_handling(dev, true);
    if (r != kIOReturnSuccess) { (void)mes_enable(dev, mes, false); return r; }
    r = mes_queue_init(dev, mes, MESPipe::Sched);
    if (r != kIOReturnSuccess) { (void)mes_enable(dev, mes, false); return r; }
    r = mes_read_sched_version(dev, mes, MESPipe::Sched);
    if (r != kIOReturnSuccess) {
        (void)mes_unmap_sched_queue(dev, mes);
        (void)mes_enable(dev, mes, false);
        return r;
    }

    uint32_t doorbells[kMES_PriorityLevels];
    for (uint32_t i = 0; i < kMES_PriorityLevels; ++i) {
        doorbells[i] = (dev.doorbell.index.mes_aggregated[i] != 0u)
                           ? dev.doorbell.index.mes_aggregated[i]
                           : (kMES_AggregatedDoorbellsBase + i * 2u);
    }

    MESSetHwResourcesInput in{};
    in.vmid_mask_mmhub  = 0xFE;
    in.vmid_mask_gfxhub = 0xFE;
    // GC 12.0.0 and 12.0.1 expose two MEC pipes with four queues each.
    // Reserve queue 0 per pipe (pipe 0 queue 0 hosts KCQ), matching Linux amdgpu_mes_get_hqd_mask(2, 4, 1).
    for (uint32_t i = 0; i < 8u; ++i) in.compute_hqd_mask[i] = (i < 2u) ? 0xEu : 0u;
    in.gfx_hqd_mask[0]  = 0xFE;
    in.gfx_hqd_mask[1]  = 0x00;
    in.sdma_hqd_mask[0] = 0x0F;
    in.sdma_hqd_mask[1] = 0x0F;
    for (uint32_t i = 0; i < kMES_PriorityLevels; ++i) {
        in.aggregated_doorbells[i] = doorbells[i];
    }

    r = mes_set_hw_resources(dev, mes, gmc, in, MESPipe::Sched);
    if (r != kIOReturnSuccess) {
        MES_LOG("init_full: set_hw_resources failed (%#x)", r);
        (void)mes_unmap_sched_queue(dev, mes);
        (void)mes_enable(dev, mes, false);
        return r;
    }

    if ((mes.sched_version & kMES_VERSION_MASK) >= kMES_HwResources1MinSchedVersion) {
        r = mes_set_hw_resources_1(dev, mes, gmc, MESPipe::Sched);
        if (r != kIOReturnSuccess) {
            MES_LOG("init_full: set_hw_resources_1 failed (%#x)", r);
            return r;
        }
    }

    r = mes_init_aggregated_doorbell(dev, doorbells);
    if (r != kIOReturnSuccess) return r;

    r = mes_query_sched_status(dev, mes, MESPipe::Sched);
    if (r != kIOReturnSuccess) {
        MES_LOG("init_full: query_sched_status failed (%#x)", r);
        return r;
    }
    // The firmware was restarted and answers again. A timeout during this init still counts.
    __atomic_store_n(&gMesTimeoutsCleared, timeoutsBefore, __ATOMIC_SEQ_CST);
    return kIOReturnSuccess;
}

} // namespace amdgpu
