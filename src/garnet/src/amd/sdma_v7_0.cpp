// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/sdma_v7_0.cpp) and adapted for Garnet IOKit kernel execution.

#include <string.h>
#include <IOKit/IOLib.h>

#include "amdgpu_sdma.h"
#include "amdgpu_gmc.h"
#include "amdgpu_log.h"
#include "amdgpu_psp.h"
#include "amdgpu_smu.h"
#include "garnet_gfxoff_pure.h"
#include "nbif_v6_3_1.h"
#include "sdma_gcr.h"
#include "sdma_user_ring_pure.h"

#define SDMA_LOG(fmt, ...) AMDGPU_LOG("sdma", fmt, ##__VA_ARGS__)

namespace amdgpu {

namespace {

inline uint32_t order_base_2_u32(uint32_t x) {
    uint32_t r = 0;
    while ((1u << r) < x) ++r;
    return r;
}

inline bool sdma_doorbell_ready(const DeviceContext &dev, uint32_t doorbellIndex, uint64_t *outOff) {
    if ((doorbellIndex & 1u) != 0u) return false;
    const uint64_t off = sdma_doorbell_byte_offset(doorbellIndex);
    if (!rdna4gfxoff::sdma_use_bar2_doorbell_only(dev.bar2 != nullptr, off, dev.bar2Size)) {
        return false;
    }
    if (outOff) *outOff = off;
    return true;
}

uint32_t sdma_active_instance_count(const DeviceContext &dev) {
    if (dev.ip.isResolved(IPBlock::SDMA1)) return 2u;
    const IPVersion gc = dev.ip.getVersion(IPBlock::GC);
    // GC 12.0.1 (Navi 48) has 2 SDMA instances; GC 12.0.0 (Navi 44) has 1 instance.
    if (gc.major == 12u && gc.minor == 0u && gc.rev == 0u) return 1u;
    return kSDMAInstanceCount;
}

} // namespace

kern_return_t sdma_alloc_storage(DeviceContext &dev, SDMAInstance &inst, GMCContext &gmc) {
    if (inst.inited) return kIOReturnSuccess;
    if (!gmc.vram_alloc.is_inited()) return kIOReturnNotReady;

    VRAMAllocation ringAlloc{};
    if (!gmc.vram_alloc.alloc(kSDMARingDefaultBytes, kASPageSize, &ringAlloc)) {
        SDMA_LOG("SDMA%u: ring VRAM alloc failed", inst.instance);
        return kIOReturnNoMemory;
    }
    if (ringAlloc.gpu_va < gmc.vram_start ||
        !bar0_range_ok(dev, ringAlloc.gpu_va - gmc.vram_start, ringAlloc.size)) {
        gmc.vram_alloc.free(ringAlloc);
        return kIOReturnBadArgument;
    }

    SysMem wbMem{};
    kern_return_t r = sysmem_alloc(wbMem, kSDMAWBPageBytes, kASPageSize);
    if (r != kIOReturnSuccess) {
        gmc.vram_alloc.free(ringAlloc);
        return r;
    }
    uint64_t wbBus = 0;
    r = gmc_bind_existing(dev, gmc, wbMem.bus, wbMem.size, &wbBus);
    if (r != kIOReturnSuccess) {
        sysmem_free(wbMem);
        gmc.vram_alloc.free(ringAlloc);
        return r;
    }

    const uint64_t ringOff = ringAlloc.gpu_va - gmc.vram_start;
    bar0_memset_vram(dev, ringOff, 0u, ringAlloc.size);
    amdgpu_hdp_flush(dev);
    memset(wbMem.cpu, 0, kSDMAWBPageBytes);
    sysmem_wmb();

    inst.ring_vram            = ringAlloc;
    inst.wb_mem               = wbMem;
    inst.ring_gpu_va          = ringAlloc.gpu_va;
    inst.ring_vram_off        = ringOff;
    inst.ring_size_dwords     = kSDMARingDefaultBytes / 4u;
    inst.ring_ptr_mask        = inst.ring_size_dwords - 1u;
    inst.wb_bus               = wbBus;
    inst.wb_cpu               = wbMem.cpu;
    inst.rptr_gpu_addr        = wbBus + kSDMAWBRptrOffset;
    inst.wptr_poll_gpu_addr   = wbBus + kSDMAWBWptrOffset;
    inst.wptr                 = 0;
    inst.doorbell_index       = dev.doorbell.index.sdma_engine[inst.instance] << 1;
    inst.doorbell_test_passed = false;
    inst.unresolved_fence     = false;
    inst.inited               = true;
    return kIOReturnSuccess;
}

void sdma_release_storage(GMCContext &gmc, SDMAInstance &inst) {
    if (!inst.inited) return;
    // Fail-closed: never release DMA backing while the engine may still be running
    // or a previously kicked fence has not retired.
    if (inst.enabled || inst.unresolved_fence) return;

    if (inst.ring_gpu_va != 0u) {
        VRAMAllocation ringAlloc = inst.ring_vram;
        if (ringAlloc.size == 0u) {
            ringAlloc.gpu_va = inst.ring_gpu_va;
            ringAlloc.size   = inst.ring_size_dwords * 4u;
        }
        gmc.vram_alloc.free(ringAlloc);
    }
    sysmem_free(inst.wb_mem);
    inst = SDMAInstance{};
}

kern_return_t sdma_engine_halt(const DeviceContext &dev, uint32_t instance, bool halt) {
    if (!dev.ip.isResolved(IPBlock::GC) || !dev.ip.isResolved(IPBlock::GC, 1)) return kIOReturnNotReady;
    const uint32_t reg = sdma_reg_offset(dev, instance, sdma_regs(dev).MCU_CNTL);
    uint32_t v = RREG32(dev, reg);
    if (v == UINT32_MAX) return kIOReturnIOError;
    v = REG_SET_FIELD(v, SDMA0_SDMA_MCU_CNTL, HALT, halt ? 1u : 0u);
    v = REG_SET_FIELD(v, SDMA0_SDMA_MCU_CNTL, RESET, 0u);
    WREG32(dev, reg, v);
    return kIOReturnSuccess;
}

kern_return_t sdma_gfx_stop_instance(const DeviceContext &dev, uint32_t instance) {
    if (!dev.ip.isResolved(IPBlock::GC)) return kIOReturnNotReady;
    const uint32_t rbReg = sdma_reg_offset(dev, instance, sdma_regs(dev).QUEUE0_RB_CNTL);
    const uint32_t ibReg = sdma_reg_offset(dev, instance, sdma_regs(dev).QUEUE0_IB_CNTL);

    uint32_t rbCntl = RREG32(dev, rbReg);
    if (rbCntl == UINT32_MAX) return kIOReturnIOError;
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_ENABLE, 0);
    WREG32(dev, rbReg, rbCntl);

    uint32_t ibCntl = RREG32(dev, ibReg);
    if (ibCntl == UINT32_MAX) return kIOReturnIOError;
    ibCntl = REG_SET_FIELD(ibCntl, SDMA0_SDMA_QUEUE0_IB_CNTL, IB_ENABLE, 0);
    WREG32(dev, ibReg, ibCntl);
    return kIOReturnSuccess;
}

kern_return_t sdma_quiesce_for_teardown(const DeviceContext &dev, SDMAInstance &inst) {
    if (!inst.inited) return kIOReturnSuccess;
    if (inst.unresolved_fence) return kIOReturnTimeout;
    if (pcie_link_lost(dev)) return kIOReturnNotAttached;
    if (!dev.ip.isResolved(IPBlock::GC) || !dev.ip.isResolved(IPBlock::GC, 1)) return kIOReturnNotReady;
    if (!dev.gfxoffHwAwakeForTeardown()) return kIOReturnNotReady;

    const uint32_t statusReg = sdma_reg_offset(dev, inst.instance, sdma_regs(dev).STATUS_REG);
    const uint32_t preStatus = RREG32(dev, statusReg);
    if (pcie_check_mmio_val(dev, statusReg, preStatus)) return kIOReturnNotAttached;
    if (preStatus == UINT32_MAX) return kIOReturnIOError;

    const kern_return_t stopRc = sdma_gfx_stop_instance(dev, inst.instance);
    if (stopRc != kIOReturnSuccess) return stopRc;

    bool idle = false;
    for (uint32_t elapsed = 0; elapsed < 500000u; ) {
        const uint32_t st = RREG32(dev, statusReg);
        if (pcie_check_mmio_val(dev, statusReg, st)) return kIOReturnNotAttached;
        if (st == UINT32_MAX) return kIOReturnIOError;
        if ((st & 1u) != 0u) {
            idle = true;
            break;
        }
        if (elapsed < 2000u) { IODelay(20); elapsed += 20u; }
        else                 { IOSleep(1);  elapsed += 1000u; }
    }
    if (!idle) return kIOReturnTimeout;

    const kern_return_t haltRc = sdma_engine_halt(dev, inst.instance, true);
    if (haltRc != kIOReturnSuccess) return haltRc;
    inst.enabled = false;
    return kIOReturnSuccess;
}

kern_return_t sdma_gfx_resume_instance(const DeviceContext &dev, SDMAInstance &inst) {
    if (!inst.inited) return kIOReturnNotReady;
    if (!dev.ip.isResolved(IPBlock::GC) || !dev.ip.isResolved(IPBlock::GC, 1)) return kIOReturnNotReady;

    const uint32_t i = inst.instance;
    const SDMARegOffsets &t = sdma_regs(dev);
    auto reg = [&](uint32_t r) { return sdma_reg_offset(dev, i, r); };

    const uint32_t rbBufsz = order_base_2_u32(inst.ring_size_dwords);
    uint32_t rbCntl = RREG32(dev, reg(t.QUEUE0_RB_CNTL));
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_SIZE, rbBufsz);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_PRIV, 1);
    WREG32(dev, reg(t.QUEUE0_RB_CNTL), rbCntl);

    WREG32(dev, reg(t.QUEUE0_RB_RPTR),    0u);
    WREG32(dev, reg(t.QUEUE0_RB_RPTR_HI), 0u);
    WREG32(dev, reg(t.QUEUE0_RB_WPTR),    0u);
    WREG32(dev, reg(t.QUEUE0_RB_WPTR_HI), 0u);

    WREG32(dev, reg(t.QUEUE0_RB_WPTR_POLL_ADDR_LO), static_cast<uint32_t>(inst.wptr_poll_gpu_addr));
    WREG32(dev, reg(t.QUEUE0_RB_WPTR_POLL_ADDR_HI), static_cast<uint32_t>(inst.wptr_poll_gpu_addr >> 32));
    WREG32(dev, reg(t.QUEUE0_RB_RPTR_ADDR_HI), static_cast<uint32_t>(inst.rptr_gpu_addr >> 32));
    WREG32(dev, reg(t.QUEUE0_RB_RPTR_ADDR_LO), static_cast<uint32_t>(inst.rptr_gpu_addr & 0xFFFFFFFCull));

    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RPTR_WRITEBACK_ENABLE, 1);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, WPTR_POLL_ENABLE, 0);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, MCU_WPTR_POLL_ENABLE, 1);

    WREG32(dev, reg(t.QUEUE0_RB_BASE),    static_cast<uint32_t>(inst.ring_gpu_va >> 8));
    WREG32(dev, reg(t.QUEUE0_RB_BASE_HI), static_cast<uint32_t>(inst.ring_gpu_va >> 40));

    inst.wptr = 0;
    WREG32(dev, reg(t.QUEUE0_MINOR_PTR_UPDATE), 1u);
    WREG32(dev, reg(t.QUEUE0_RB_WPTR),    0u);
    WREG32(dev, reg(t.QUEUE0_RB_WPTR_HI), 0u);

    uint32_t db = RREG32(dev, reg(t.QUEUE0_DOORBELL));
    uint32_t dbOff = RREG32(dev, reg(t.QUEUE0_DOORBELL_OFFSET));
    db    = REG_SET_FIELD(db, SDMA0_SDMA_QUEUE0_DOORBELL, ENABLE, 1);
    dbOff = REG_SET_FIELD(dbOff, SDMA0_SDMA_QUEUE0_DOORBELL_OFFSET, OFFSET, inst.doorbell_index);
    WREG32(dev, reg(t.QUEUE0_DOORBELL), db);
    WREG32(dev, reg(t.QUEUE0_DOORBELL_OFFSET), dbOff);

    WREG32(dev, reg(t.QUEUE0_MINOR_PTR_UPDATE), 0u);

    WREG32(dev, reg(kSDMARegCntl), RREG32(dev, reg(kSDMARegCntl)) | kSDMACntlTrapEnable);
    {
        uint32_t wd = RREG32(dev, reg(t.WATCHDOG_CNTL));
        wd = REG_SET_FIELD(wd, SDMA0_SDMA_WATCHDOG_CNTL, QUEUE_HANG_COUNT, 1);
        WREG32(dev, reg(t.WATCHDOG_CNTL), wd);
    }
    {
        uint32_t utcl = RREG32(dev, reg(t.UTCL1_CNTL));
        utcl = REG_SET_FIELD(utcl, SDMA0_SDMA_UTCL1_CNTL, RESP_MODE, 3);
        utcl = REG_SET_FIELD(utcl, SDMA0_SDMA_UTCL1_CNTL, REDO_DELAY, 9);
        WREG32(dev, reg(t.UTCL1_CNTL), utcl);
    }
    {
        uint32_t page = RREG32(dev, reg(t.UTCL1_PAGE));
        page &= 0xFF0FFFu;
        WREG32(dev, reg(t.UTCL1_PAGE), page);
    }

    (void)sdma_engine_halt(dev, i, false);

    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_ENABLE, 1);
    WREG32(dev, reg(t.QUEUE0_RB_CNTL), rbCntl);

    uint32_t ibCntl = RREG32(dev, reg(t.QUEUE0_IB_CNTL));
    ibCntl = REG_SET_FIELD(ibCntl, SDMA0_SDMA_QUEUE0_IB_CNTL, IB_ENABLE, 1);
    WREG32(dev, reg(t.QUEUE0_IB_CNTL), ibCntl);

    inst.enabled = true;
    inst.unresolved_fence = false;
    inst.dma_unconfirmed  = false;
    return kIOReturnSuccess;
}

uint32_t sdma_ring_write(const DeviceContext &dev, SDMAInstance &inst,
                         const uint32_t *src, uint32_t dwords) {
    if (!inst.inited || !inst.enabled || inst.unresolved_fence || dev.graphicsPowerQuarantined()) {
        return 0u;
    }
    if (!sdma_doorbell_ready(dev, inst.doorbell_index, nullptr)) return 0u;
    if (!src || dwords == 0u || inst.ring_size_dwords == 0u ||
        (inst.ring_size_dwords & (inst.ring_size_dwords - 1u)) != 0u ||
        inst.ring_ptr_mask != inst.ring_size_dwords - 1u ||
        dwords > inst.ring_size_dwords ||
        inst.wptr > (UINT64_MAX >> 2) - dwords) {
        return 0u;
    }
    if (!bar0_range_ok(dev, inst.ring_vram_off, static_cast<uint64_t>(inst.ring_size_dwords) * 4ull)) {
        return 0u;
    }

    for (uint32_t i = 0; i < dwords; ++i) {
        const uint32_t slot = static_cast<uint32_t>(inst.wptr + i) & inst.ring_ptr_mask;
        WBAR0_32(dev, inst.ring_vram_off + static_cast<uint64_t>(slot) * 4ull, src[i]);
    }
    inst.wptr += dwords;
    return dwords;
}

kern_return_t sdma_kick_doorbell(const DeviceContext &dev, const SDMAInstance &inst) {
    if (!inst.inited || !inst.enabled || !inst.wb_cpu || inst.unresolved_fence ||
        dev.graphicsPowerQuarantined()) {
        return kIOReturnNotReady;
    }
    if (inst.wptr > (UINT64_MAX >> 2)) return kIOReturnBadArgument;

    uint64_t dbOff = 0;
    if (!sdma_doorbell_ready(dev, inst.doorbell_index, &dbOff)) {
        return kIOReturnNotReady;
    }

    const uint64_t wptrBytes = inst.wptr << 2;
    sdma_wb_write64(dev, inst, kSDMAWBWptrOffset, wptrBytes);
    amdgpu_hdp_flush(dev);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    WDOORBELL64(dev, dbOff, wptrBytes);
    smu_idle_dpm_note_activity(false, false);
    return kIOReturnSuccess;
}

kern_return_t sdma_q1_kick_doorbell_only(const DeviceContext &dev, const SDMAInstance &inst,
                                         uint64_t wptr_dwords, uint32_t doorbell_index) {
    if (!inst.inited || !inst.wb_cpu || dev.graphicsPowerQuarantined()) return kIOReturnNotReady;
    if (wptr_dwords > (UINT64_MAX >> 2)) return kIOReturnBadArgument;

    uint64_t dbOff = 0;
    if (!sdma_doorbell_ready(dev, doorbell_index, &dbOff)) return kIOReturnNotReady;

    const uint64_t wptrBytes = wptr_dwords << 2;
    sdma_wb_write64(dev, inst, kSDMAWBExtWptrOffset, wptrBytes);
    amdgpu_hdp_flush(dev);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    WDOORBELL64(dev, dbOff, wptrBytes);
    return kIOReturnSuccess;
}

bool sdma_doorbells_proven(const DeviceContext &dev, const SDMAContext &sdma) {
    if (dev.graphicsPowerQuarantined()) return false;
    bool anyPresent = false;
    for (uint32_t i = 0; i < kSDMAInstanceCount; ++i) {
        if (!sdma.instance_present[i]) continue;
        anyPresent = true;
        const SDMAInstance &inst = sdma.instance[i];
        if (!inst.inited || !inst.enabled || !inst.doorbell_test_passed || inst.unresolved_fence) {
            return false;
        }
        if (!sdma_doorbell_ready(dev, inst.doorbell_index, nullptr)) return false;
    }
    return anyPresent;
}

kern_return_t sdma_ring_test(const DeviceContext &dev, SDMAInstance &inst, uint64_t timeout_us) {
    if (!inst.inited || !inst.enabled || !inst.wb_cpu) return kIOReturnNotReady;

    sdma_wb_write32(dev, inst, kSDMAWBFenceOffset, 0u);
    const uint64_t fenceGpu = inst.wb_bus + kSDMAWBFenceOffset;
    constexpr uint32_t kFenceValue = 0xCAFEC0DEu;

    const uint32_t pkt[4] = {
        sdma_fence_header(),
        static_cast<uint32_t>(fenceGpu),
        static_cast<uint32_t>(fenceGpu >> 32),
        kFenceValue,
    };
    if (sdma_ring_write(dev, inst, pkt, 4u) != 4u) return kIOReturnNoSpace;
    const kern_return_t kr = sdma_kick_doorbell(dev, inst);
    if (kr != kIOReturnSuccess) return kr;

    uint64_t elapsed = 0;
    uint64_t nextLinkProbeUs = garnet_pcie::kSlowWaitProbeUs;
    while (true) {
        if (sdma_wb_read32(dev, inst, kSDMAWBFenceOffset) == kFenceValue) {
            inst.doorbell_test_passed = true;
            return kIOReturnSuccess;
        }
        if (pcie_link_lost(dev) ||
            (elapsed >= nextLinkProbeUs && pcie_poll_link_lost(dev))) {
            inst.doorbell_test_passed = false;
            inst.unresolved_fence     = true;
            inst.dma_unconfirmed      = true;
            return kIOReturnNotAttached;
        }
        if (elapsed >= nextLinkProbeUs) nextLinkProbeUs += garnet_pcie::kSlowWaitProbeUs;
        if (elapsed >= timeout_us) break;
        if (elapsed < 2000u) { IODelay(20); elapsed += 20u; }
        else                 { IOSleep(1);  elapsed += 1000u; }
    }
    inst.doorbell_test_passed = false;
    inst.unresolved_fence     = true;
    inst.dma_unconfirmed      = true;
    return kIOReturnTimeout;
}

kern_return_t sdma_copy_linear_batch(const DeviceContext &dev, SDMAInstance &inst,
                                     const SDMALinearCopyOp *ops, uint32_t count,
                                     uint64_t timeout_us) {
    if (!inst.inited || !inst.enabled || !inst.wb_cpu) return kIOReturnNotReady;
    if (!ops || count == 0u) return kIOReturnBadArgument;

    // Pre-validate every op before mutating ring contents or inst.wptr.
    for (uint32_t i = 0u; i < count; ++i) {
        if (ops[i].byte_count == 0u || ops[i].byte_count > kSDMACopyLinearMaxBytes) {
            return kIOReturnBadArgument;
        }
    }

    // Leave ample ring headroom: pre/post 5-dword GCR_REQ + 8-dword COPY_LINEAR * chunk + 4-dword FENCE.
    const uint32_t maxOpsPerKick = rdna4_sdma_linear_batch_max_ops(inst.ring_size_dwords);
    constexpr uint32_t kFenceValue = 0xDEC0FFEEu;

    uint32_t idx = 0u;
    while (idx < count) {
        uint32_t chunk = count - idx;
        if (chunk > maxOpsPerKick) chunk = maxOpsPerKick;

        sdma_wb_write32(dev, inst, kSDMAWBFenceOffset, 0u);
        const uint64_t fenceGpu = inst.wb_bus + kSDMAWBFenceOffset;
        const uint64_t savedWptr = inst.wptr;

        uint32_t gcrPkt[RDNA4_SDMA_GCR_REQ_DWORDS];
        const uint32_t gcrDwords = rdna4_sdma_gcr_req(gcrPkt);
        if (gcrDwords != RDNA4_SDMA_GCR_REQ_DWORDS ||
            sdma_ring_write(dev, inst, gcrPkt, gcrDwords) != gcrDwords) {
            inst.wptr = savedWptr;
            return kIOReturnNoSpace;
        }

        for (uint32_t i = 0u; i < chunk; ++i) {
            const SDMALinearCopyOp &op = ops[idx + i];
            const uint32_t pkt[8] = {
                SDMA_PKT_HEADER_OP(SDMA_OP_COPY) |
                    SDMA_PKT_HEADER_SUB_OP(SDMA_SUBOP_COPY_LINEAR) |
                    SDMA_PKT_HEADER_CPV(1),
                op.byte_count - 1u,
                0u,
                static_cast<uint32_t>(op.src_bus),
                static_cast<uint32_t>(op.src_bus >> 32),
                static_cast<uint32_t>(op.dst_bus),
                static_cast<uint32_t>(op.dst_bus >> 32),
                op.meta_config,
            };
            if (sdma_ring_write(dev, inst, pkt, 8u) != 8u) {
                inst.wptr = savedWptr;
                return kIOReturnNoSpace;
            }
        }
        if (sdma_ring_write(dev, inst, gcrPkt, gcrDwords) != gcrDwords) {
            inst.wptr = savedWptr;
            return kIOReturnNoSpace;
        }
        const uint32_t fencePkt[4] = {
            sdma_fence_header(),
            static_cast<uint32_t>(fenceGpu),
            static_cast<uint32_t>(fenceGpu >> 32),
            kFenceValue,
        };
        if (sdma_ring_write(dev, inst, fencePkt, 4u) != 4u) {
            inst.wptr = savedWptr;
            return kIOReturnNoSpace;
        }

        const kern_return_t kr = sdma_kick_doorbell(dev, inst);
        if (kr != kIOReturnSuccess) {
            inst.wptr = savedWptr;
            return kr;
        }

        uint64_t elapsed = 0;
        uint64_t nextLinkProbeUs = garnet_pcie::kSlowWaitProbeUs;
        bool retired = false;
        while (true) {
            if (sdma_wb_read32(dev, inst, kSDMAWBFenceOffset) == kFenceValue) {
                retired = true;
                break;
            }
            if (pcie_link_lost(dev) ||
                (elapsed >= nextLinkProbeUs && pcie_poll_link_lost(dev))) {
                inst.doorbell_test_passed = false;
                inst.unresolved_fence     = true;
                inst.dma_unconfirmed      = true;
                return kIOReturnNotAttached;
            }
            if (elapsed >= nextLinkProbeUs) nextLinkProbeUs += garnet_pcie::kSlowWaitProbeUs;
            if (elapsed >= timeout_us) break;
            if (elapsed < 2000u) { IODelay(20); elapsed += 20u; }
            else                 { IOSleep(1);  elapsed += 1000u; }
        }
        if (!retired) {
            inst.doorbell_test_passed = false;
            inst.unresolved_fence     = true;
            inst.dma_unconfirmed      = true;
            return kIOReturnTimeout;
        }
        idx += chunk;
    }
    amdgpu_hdp_invalidate(dev);
    return kIOReturnSuccess;
}

kern_return_t sdma_copy_linear_test(const DeviceContext &dev, SDMAInstance &inst,
                                    uint64_t src_bus, uint64_t dst_bus,
                                    uint32_t byte_count, uint64_t timeout_us) {
    const SDMALinearCopyOp op { src_bus, dst_bus, byte_count };
    return sdma_copy_linear_batch(dev, inst, &op, 1u, timeout_us);
}

kern_return_t sdma_copy_tiled_sub_window(const DeviceContext &dev, SDMAInstance &inst,
                                         const SDMATiledSubWindowOp &op,
                                         uint64_t timeout_us) {
    if (!inst.inited || !inst.enabled || !inst.wb_cpu) return kIOReturnNotReady;

    uint32_t pkt[kSDMA7TiledSwDccDwords] {};
    uint32_t pktDwords = 0u;
    if (!build_sdma7_tiled_sub_window_pkt_ex(op, pkt, &pktDwords) || pktDwords == 0u) {
        return kIOReturnBadArgument;
    }

    constexpr uint32_t kFenceValue = 0xDEC0711Eu;
    sdma_wb_write32(dev, inst, kSDMAWBFenceOffset, 0u);
    const uint64_t fenceGpu = inst.wb_bus + kSDMAWBFenceOffset;
    const uint64_t savedWptr = inst.wptr;

    uint32_t gcrPkt[RDNA4_SDMA_GCR_REQ_DWORDS];
    const uint32_t gcrDwords = rdna4_sdma_gcr_req(gcrPkt);
    if (gcrDwords != RDNA4_SDMA_GCR_REQ_DWORDS ||
        sdma_ring_write(dev, inst, gcrPkt, gcrDwords) != gcrDwords) {
        inst.wptr = savedWptr;
        return kIOReturnNoSpace;
    }

    if (sdma_ring_write(dev, inst, pkt, pktDwords) != pktDwords) {
        inst.wptr = savedWptr;
        return kIOReturnNoSpace;
    }

    if (sdma_ring_write(dev, inst, gcrPkt, gcrDwords) != gcrDwords) {
        inst.wptr = savedWptr;
        return kIOReturnNoSpace;
    }

    const uint32_t fencePkt[4] = {
        sdma_fence_header(),
        static_cast<uint32_t>(fenceGpu),
        static_cast<uint32_t>(fenceGpu >> 32),
        kFenceValue,
    };
    if (sdma_ring_write(dev, inst, fencePkt, 4u) != 4u) {
        inst.wptr = savedWptr;
        return kIOReturnNoSpace;
    }

    const kern_return_t kr = sdma_kick_doorbell(dev, inst);
    if (kr != kIOReturnSuccess) {
        inst.wptr = savedWptr;
        return kr;
    }

    uint64_t elapsed = 0ull;
    uint64_t nextLinkProbeUs = garnet_pcie::kSlowWaitProbeUs;
    bool retired = false;
    while (true) {
        if (sdma_wb_read32(dev, inst, kSDMAWBFenceOffset) == kFenceValue) {
            retired = true;
            break;
        }
        if (pcie_link_lost(dev) ||
            (elapsed >= nextLinkProbeUs && pcie_poll_link_lost(dev))) {
            inst.doorbell_test_passed = false;
            inst.unresolved_fence     = true;
            inst.dma_unconfirmed      = true;
            return kIOReturnNotAttached;
        }
        if (elapsed >= nextLinkProbeUs) nextLinkProbeUs += garnet_pcie::kSlowWaitProbeUs;
        if (elapsed >= timeout_us) break;
        if (elapsed < 2000u) { IODelay(20); elapsed += 20u; }
        else                 { IOSleep(1);  elapsed += 1000u; }
    }
    if (!retired) {
        inst.doorbell_test_passed = false;
        inst.unresolved_fence     = true;
        inst.dma_unconfirmed      = true;
        return kIOReturnTimeout;
    }
    amdgpu_hdp_invalidate(dev);
    return kIOReturnSuccess;
}

kern_return_t sdma_vram_copy_test(DeviceContext &dev, GMCContext &gmc, SDMAInstance &inst,
                                  SDMACopyResult *out) {
    if (out) *out = SDMACopyResult{};
    if (!inst.inited || !inst.enabled || !gmc.vram_alloc.is_inited()) return kIOReturnNotReady;

    constexpr uint32_t kTestBytes = 4096u;
    VRAMAllocation src{}, dst{};
    if (!gmc.vram_alloc.alloc(kTestBytes, kASPageSize, &src)) return kIOReturnNoMemory;
    if (!gmc.vram_alloc.alloc(kTestBytes, kASPageSize, &dst)) {
        gmc.vram_alloc.free(src);
        return kIOReturnNoMemory;
    }

    const uint64_t srcOff = src.gpu_va - gmc.vram_start;
    const uint64_t dstOff = dst.gpu_va - gmc.vram_start;
    for (uint32_t i = 0; i < kTestBytes / 4u; ++i) {
        WBAR0_32(dev, srcOff + static_cast<uint64_t>(i) * 4ull, 0x5A3C0000u ^ i);
        WBAR0_32(dev, dstOff + static_cast<uint64_t>(i) * 4ull, 0xDEADBEEFu);
    }
    amdgpu_hdp_flush(dev);

    const kern_return_t kr = sdma_copy_linear_test(dev, inst, src.gpu_va, dst.gpu_va, kTestBytes, 500000u);
    uint32_t bad = 0;
    if (kr == kIOReturnSuccess) {
        amdgpu_hdp_invalidate(dev);
        for (uint32_t i = 0; i < kTestBytes / 4u; ++i) {
            if (RBAR0_32(dev, dstOff + static_cast<uint64_t>(i) * 4ull) != (0x5A3C0000u ^ i)) {
                ++bad;
            }
        }
    } else {
        bad = kTestBytes / 4u;
    }

    gmc.vram_alloc.free(dst);
    gmc.vram_alloc.free(src);
    if (out) {
        out->ran        = true;
        out->bytes      = kTestBytes;
        out->mismatched = bad;
    }
    if (kr != kIOReturnSuccess) return kr;
    return (bad == 0u) ? kIOReturnSuccess : kIOReturnIOError;
}

kern_return_t sdma_vram_copy_sweep(DeviceContext &dev, GMCContext &gmc, SDMAInstance &inst) {
    static const uint32_t kSizes[] = { 4u, 64u, 4096u, 65536u };
    if (!inst.inited || !inst.enabled || !gmc.vram_alloc.is_inited()) return kIOReturnNotReady;

    VRAMAllocation src{}, dst{};
    if (!gmc.vram_alloc.alloc(65536u, kASPageSize, &src)) return kIOReturnNoMemory;
    if (!gmc.vram_alloc.alloc(65536u, kASPageSize, &dst)) {
        gmc.vram_alloc.free(src);
        return kIOReturnNoMemory;
    }

    const uint64_t srcOff = src.gpu_va - gmc.vram_start;
    const uint64_t dstOff = dst.gpu_va - gmc.vram_start;
    kern_return_t rc = kIOReturnSuccess;
    for (uint32_t sz : kSizes) {
        const uint32_t seed = 0xA5000000u | sz;
        for (uint32_t i = 0; i < sz / 4u; ++i) {
            WBAR0_32(dev, srcOff + static_cast<uint64_t>(i) * 4ull, seed ^ i);
            WBAR0_32(dev, dstOff + static_cast<uint64_t>(i) * 4ull, ~seed);
        }
        amdgpu_hdp_flush(dev);
        rc = sdma_copy_linear_test(dev, inst, src.gpu_va, dst.gpu_va, sz, 500000u);
        if (rc != kIOReturnSuccess) break;
        amdgpu_hdp_invalidate(dev);
        for (uint32_t i = 0; i < sz / 4u; ++i) {
            if (RBAR0_32(dev, dstOff + static_cast<uint64_t>(i) * 4ull) != (seed ^ i)) {
                rc = kIOReturnIOError;
                break;
            }
        }
        if (rc != kIOReturnSuccess) break;
    }

    gmc.vram_alloc.free(dst);
    gmc.vram_alloc.free(src);
    return rc;
}

namespace {

kern_return_t sdma_ext_queue_test_slot(DeviceContext &dev, GMCContext &gmc,
                                       SDMAInstance &baseInst, uint32_t queueIdx,
                                       uint32_t dbDword, SDMAQ1TestResult *out) {
    if (out) *out = SDMAQ1TestResult{};
    if (!baseInst.inited || !baseInst.enabled || !baseInst.wb_cpu ||
        !gmc.vram_alloc.is_inited() || queueIdx == 0u || queueIdx > 7u) {
        return kIOReturnNotReady;
    }
    if (!dev.ip.isResolved(IPBlock::GC) || !dev.ip.isResolved(IPBlock::GC, 1)) {
        return kIOReturnNotReady;
    }
    if (!sdma_doorbell_ready(dev, dbDword, nullptr)) return kIOReturnNotReady;

    VRAMAllocation ringAlloc{};
    if (!gmc.vram_alloc.alloc(kSDMARingDefaultBytes, 4096u, &ringAlloc)) return kIOReturnNoMemory;
    if (ringAlloc.gpu_va < gmc.vram_start ||
        !bar0_range_ok(dev, ringAlloc.gpu_va - gmc.vram_start, kSDMARingDefaultBytes)) {
        gmc.vram_alloc.free(ringAlloc);
        return kIOReturnBadArgument;
    }

    const uint64_t ringOff   = ringAlloc.gpu_va - gmc.vram_start;
    const uint32_t ringDw    = kSDMARingDefaultBytes / 4u;
    const uint32_t ringMask  = ringDw - 1u;
    const uint32_t instIdx   = baseInst.instance;
    const uint32_t qStride   = queueIdx * kSDMA_QUEUE_STRIDE;
    const SDMARegOffsets &t  = sdma_regs(dev);
    auto qreg = [&](uint32_t r) { return sdma_reg_offset(dev, instIdx, r + qStride); };

    bar0_memset_vram(dev, ringOff, 0u, kSDMARingDefaultBytes);
    amdgpu_hdp_flush(dev);

    const uint64_t wptrGpu  = baseInst.wb_bus + kSDMAWBExtWptrOffset;
    const uint64_t fenceGpu = baseInst.wb_bus + kSDMAWBExtFenceOffset;

    WREG32(dev, qreg(t.QUEUE0_RB_CNTL), 0u);
    WREG32(dev, qreg(t.QUEUE0_IB_CNTL), 0u);
    WREG32(dev, qreg(t.QUEUE0_RB_RPTR), 0u);
    WREG32(dev, qreg(t.QUEUE0_RB_RPTR_HI), 0u);
    WREG32(dev, qreg(t.QUEUE0_RB_WPTR), 0u);
    WREG32(dev, qreg(t.QUEUE0_RB_WPTR_HI), 0u);
    WREG32(dev, qreg(t.QUEUE0_RB_WPTR_POLL_ADDR_LO), static_cast<uint32_t>(wptrGpu));
    WREG32(dev, qreg(t.QUEUE0_RB_WPTR_POLL_ADDR_HI), static_cast<uint32_t>(wptrGpu >> 32));
    WREG32(dev, qreg(t.QUEUE0_RB_BASE),    static_cast<uint32_t>(ringAlloc.gpu_va >> 8));
    WREG32(dev, qreg(t.QUEUE0_RB_BASE_HI), static_cast<uint32_t>(ringAlloc.gpu_va >> 40));

    uint32_t db = 0u;
    db = REG_SET_FIELD(db, SDMA0_SDMA_QUEUE0_DOORBELL, ENABLE, 1);
    uint32_t dbOff = 0u;
    dbOff = REG_SET_FIELD(dbOff, SDMA0_SDMA_QUEUE0_DOORBELL_OFFSET, OFFSET, dbDword);
    WREG32(dev, qreg(t.QUEUE0_MINOR_PTR_UPDATE), 1u);
    WREG32(dev, qreg(t.QUEUE0_DOORBELL), db);
    WREG32(dev, qreg(t.QUEUE0_DOORBELL_OFFSET), dbOff);
    WREG32(dev, qreg(t.QUEUE0_MINOR_PTR_UPDATE), 0u);

    uint32_t rbCntl = 0u;
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_SIZE, order_base_2_u32(ringDw));
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_PRIV, 1);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, MCU_WPTR_POLL_ENABLE, 1);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_ENABLE, 1);
    WREG32(dev, qreg(t.QUEUE0_RB_CNTL), rbCntl);

    auto submit_and_wait = [&](uint64_t &wptrDw, uint32_t fenceVal, bool viaDoorbell,
                               uint64_t *elapsedOut, uint32_t *lastOut) -> bool {
        sdma_wb_write32(dev, baseInst, kSDMAWBExtFenceOffset, 0u);
        const uint32_t pkt[4] = {
            sdma_fence_header(),
            static_cast<uint32_t>(fenceGpu),
            static_cast<uint32_t>(fenceGpu >> 32),
            fenceVal,
        };
        for (uint32_t k = 0; k < 4u; ++k) {
            const uint32_t slot = static_cast<uint32_t>(wptrDw & ringMask);
            WBAR0_32(dev, ringOff + static_cast<uint64_t>(slot) * 4ull, pkt[k]);
            ++wptrDw;
        }
        amdgpu_hdp_flush(dev);
        const uint64_t wptrBytes = wptrDw * 4ull;
        if (viaDoorbell) {
            sdma_wb_write32(dev, baseInst, kSDMAWBExtWptrOffset, static_cast<uint32_t>(wptrBytes));
            sdma_wb_write32(dev, baseInst, kSDMAWBExtWptrOffset + 4u, static_cast<uint32_t>(wptrBytes >> 32));
            WDOORBELL64(dev, sdma_doorbell_byte_offset(dbDword), wptrBytes);
        } else {
            WREG32(dev, qreg(t.QUEUE0_RB_WPTR), static_cast<uint32_t>(wptrBytes));
            WREG32(dev, qreg(t.QUEUE0_RB_WPTR_HI), static_cast<uint32_t>(wptrBytes >> 32));
        }

        uint64_t elapsed = 0;
        uint32_t obs = 0;
        while (elapsed < 200000u) {
            obs = sdma_wb_read32(dev, baseInst, kSDMAWBExtFenceOffset);
            if (obs == fenceVal) {
                if (elapsedOut) *elapsedOut = elapsed;
                if (lastOut) *lastOut = obs;
                return true;
            }
            if (elapsed < 2000u) { IODelay(20); elapsed += 20u; }
            else                 { IOSleep(1);  elapsed += 1000u; }
        }
        if (elapsedOut) *elapsedOut = elapsed;
        if (lastOut) *lastOut = obs;
        return false;
    };

    uint64_t wptrDw = 0;
    uint64_t dbUs = 0, mmioUs = 0;
    uint32_t lastFence = 0;
    const bool dbOk = submit_and_wait(wptrDw, 0x5D3A0001u, /*viaDoorbell=*/true, &dbUs, &lastFence);
    bool mmioOk = false;
    if (dbOk) {
        mmioOk = submit_and_wait(wptrDw, 0x5D3A0002u, /*viaDoorbell=*/false, &mmioUs, &lastFence);
    }

    const uint32_t finalCntl = RREG32(dev, qreg(t.QUEUE0_RB_CNTL));
    const uint32_t finalRptr = RREG32(dev, qreg(t.QUEUE0_RB_RPTR));
    const uint32_t finalWptr = RREG32(dev, qreg(t.QUEUE0_RB_WPTR));

    WREG32(dev, qreg(t.QUEUE0_RB_CNTL), 0u);
    WREG32(dev, qreg(t.QUEUE0_DOORBELL), 0u);

    // Retain ring backing if an ext-queue fence timed out to avoid DMA-after-free.
    if (dbOk && mmioOk) {
        gmc.vram_alloc.free(ringAlloc);
    }

    if (out) {
        out->ran            = true;
        out->doorbell_ok    = dbOk;
        out->mmio_ok        = mmioOk;
        out->doorbell_us    = dbUs;
        out->mmio_us        = mmioUs;
        out->ring_gpu_va    = ringAlloc.gpu_va;
        out->ring_dwords    = ringDw;
        out->doorbell_index = dbDword;
        out->rb_cntl        = finalCntl;
        out->rb_rptr        = finalRptr;
        out->rb_wptr        = finalWptr;
        out->fence_gpu      = fenceGpu;
        out->fence_last     = lastFence;
    }
    return (dbOk && mmioOk) ? kIOReturnSuccess : kIOReturnTimeout;
}

} // namespace

kern_return_t sdma_q1_self_test(DeviceContext &dev, GMCContext &gmc, SDMAInstance &inst,
                                SDMAQ1TestResult *out) {
    return sdma_ext_queue_test_slot(dev, gmc, inst, kSDMAExtSlots[0].queue,
                                    kSDMAExtSlots[0].doorbell_dword, out);
}

kern_return_t sdma_qn_self_test(DeviceContext &dev, GMCContext &gmc, SDMAContext &sdma) {
    kern_return_t firstErr = kIOReturnSuccess;
    for (uint32_t s = 0; s < kSDMAExtSlotCount; ++s) {
        const SDMAExtSlot &slot = kSDMAExtSlots[s];
        if (slot.instance >= kSDMAInstanceCount || !sdma.instance_present[slot.instance]) continue;
        SDMAInstance &inst = sdma.instance[slot.instance];
        if (!inst.inited || !inst.enabled) continue;
        SDMAQ1TestResult res{};
        const kern_return_t kr =
            sdma_ext_queue_test_slot(dev, gmc, inst, slot.queue, slot.doorbell_dword, &res);
        SDMA_LOG("ext-queue SDMA%u Q%u db=%#x: db=%u(%llu us) mmio=%u(%llu us) rc=%#x",
                 slot.instance, slot.queue, slot.doorbell_dword,
                 res.doorbell_ok ? 1u : 0u, (unsigned long long)res.doorbell_us,
                 res.mmio_ok ? 1u : 0u, (unsigned long long)res.mmio_us, kr);
        if (kr != kIOReturnSuccess && firstErr == kIOReturnSuccess) firstErr = kr;
    }
    return firstErr;
}

kern_return_t sdma_srbm_self_test(DeviceContext &dev, GMCContext &gmc, SDMAInstance &inst,
                                  SDMASRBMTestResult *out) {
    (void)gmc;
    if (out) *out = SDMASRBMTestResult{};
    if (!inst.inited || !inst.enabled || !inst.wb_cpu) return kIOReturnNotReady;
    if (!dev.ip.isResolved(IPBlock::GC, 1)) return kIOReturnNotReady;

    // Exercise SDMA_OP_SRBM_WRITE against GC SCRATCH_REG0 (save and restore original value).
    const uint32_t scratchReg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, 1, 0x2040u);
    const uint32_t savedVal   = RREG32(dev, scratchReg);
    if (savedVal == UINT32_MAX) return kIOReturnIOError;

    constexpr uint32_t kTestVal   = 0x5D3A52B4u;
    constexpr uint32_t kFenceVal  = 0x52B4F001u;
    const uint64_t     fenceGpu   = inst.wb_bus + kSDMAWBFenceOffset;

    if (out) {
        out->ran            = true;
        out->scratch.reg_dw = scratchReg;
        out->scratch.before = savedVal;
        out->scratch.value  = kTestVal;
        out->scratch.mmio_ok = true;
    }

    sdma_wb_write32(dev, inst, kSDMAWBFenceOffset, 0u);
    const uint32_t pkt[7] = {
        SDMA_PKT_HEADER_OP(SDMA_OP_SRBM_WRITE) | (0xFu << 28),
        scratchReg,
        kTestVal,
        sdma_fence_header(),
        static_cast<uint32_t>(fenceGpu),
        static_cast<uint32_t>(fenceGpu >> 32),
        kFenceVal,
    };
    if (sdma_ring_write(dev, inst, pkt, 7u) != 7u) return kIOReturnNoSpace;
    const kern_return_t kickKr = sdma_kick_doorbell(dev, inst);
    if (kickKr != kIOReturnSuccess) return kickKr;

    bool fenced = false;
    for (uint64_t elapsed = 0; elapsed < 200000u; ) {
        if (sdma_wb_read32(dev, inst, kSDMAWBFenceOffset) == kFenceVal) {
            fenced = true;
            break;
        }
        if (elapsed < 2000u) { IODelay(20); elapsed += 20u; }
        else                 { IOSleep(1);  elapsed += 1000u; }
    }

    const uint32_t afterVal = RREG32(dev, scratchReg);
    WREG32(dev, scratchReg, savedVal);

    const bool landed = fenced && (afterVal == kTestVal);
    if (out) {
        out->scratch.fenced[0]   = fenced;
        out->scratch.landed[0]   = landed;
        out->scratch.readback[0] = afterVal;
    }
    if (!fenced) {
        inst.doorbell_test_passed = false;
        inst.unresolved_fence     = true;
        inst.dma_unconfirmed      = true;
        return kIOReturnTimeout;
    }
    return landed ? kIOReturnSuccess : kIOReturnIOError;
}

bool sdma_ext_doorbell_in_nbif_range(const DeviceContext &dev, uint32_t doorbell_dword) {
    if (!sdma_doorbell_ready(dev, doorbell_dword, nullptr)) return false;
    const DoorbellIndex &idx = dev.doorbell.index;
    const uint32_t winStart = sdma_nbif_doorbell_range_offset(idx);
    const uint32_t winSize  = sdma_nbif_doorbell_range_size(idx);
    if (winSize < 2u || doorbell_dword < winStart || (doorbell_dword - winStart) + 2u > winSize) {
        return false;
    }
    for (uint32_t i = 0u; i < kSDMAInstanceCount; ++i) {
        if (doorbell_dword == (idx.sdma_engine[i] << 1)) return false;
    }
    return true;
}

kern_return_t sdma_ext_queue_program(const DeviceContext &dev, uint32_t instance,
                                     uint32_t queue_idx, const SDMAExtQueueConfig &cfg,
                                     bool callerHoldsGfxOff) {
    if (dev.graphicsPowerQuarantined()) return kIOReturnNotReady;
    if (!dev.ip.isResolved(IPBlock::GC)) return kIOReturnNotReady;
    if (instance >= sdma_active_instance_count(dev) || queue_idx == 0u || queue_idx > 2u) {
        return kIOReturnBadArgument;
    }
    if (!cfg.privileged) {
        if (cfg.vmid == 0u || cfg.vmid > 15u) return kIOReturnBadArgument;
    } else if (cfg.vmid > 15u) {
        return kIOReturnBadArgument;
    }
    if (cfg.ring_size_dwords < 4096u || cfg.ring_size_dwords > 65536u ||
        (cfg.ring_size_dwords & (cfg.ring_size_dwords - 1u)) != 0u) {
        return kIOReturnBadArgument;
    }
    if (cfg.ring_gpu_va == 0ull || (cfg.ring_gpu_va & 0xFFull) != 0ull) {
        return kIOReturnBadArgument;
    }
    if (cfg.rptr_gpu_addr == 0ull || (cfg.rptr_gpu_addr & 7ull) != 0ull ||
        cfg.wptr_poll_gpu_addr == 0ull || (cfg.wptr_poll_gpu_addr & 7ull) != 0ull) {
        return kIOReturnBadArgument;
    }
    if (!sdma_ext_doorbell_in_nbif_range(dev, cfg.doorbell_dword)) {
        return kIOReturnNotReady;
    }

    // Wake GC/SDMA out of GFXOFF before programming runtime QUEUE1/2 MMIO registers.
    // Callers holding an inner queue lock pass callerHoldsGfxOff=true with an outer guard.
    ScopedGfxOffGuard gfxGuard(dev, !callerHoldsGfxOff);
    if (!gfxGuard.ok()) return gfxGuard.status();
    if (callerHoldsGfxOff && !dev.gfxoffAwakeForMmio()) return kIOReturnNotReady;

    const uint32_t qStride  = queue_idx * kSDMA_QUEUE_STRIDE;
    const SDMARegOffsets &t = sdma_regs(dev);
    auto qreg = [&](uint32_t r) { return sdma_reg_offset(dev, instance, r + qStride); };

    if (RREG32(dev, qreg(t.QUEUE0_RB_CNTL)) == UINT32_MAX) return kIOReturnIOError;

    WREG32(dev, qreg(t.QUEUE0_RB_CNTL), 0u);
    WREG32(dev, qreg(t.QUEUE0_IB_CNTL), 0u);
    WREG32(dev, qreg(t.QUEUE0_DOORBELL), 0u);
    WREG32(dev, qreg(t.QUEUE0_RB_RPTR), 0u);
    WREG32(dev, qreg(t.QUEUE0_RB_RPTR_HI), 0u);
    WREG32(dev, qreg(t.QUEUE0_RB_WPTR), 0u);
    WREG32(dev, qreg(t.QUEUE0_RB_WPTR_HI), 0u);

    WREG32(dev, qreg(t.QUEUE0_RB_WPTR_POLL_ADDR_LO), static_cast<uint32_t>(cfg.wptr_poll_gpu_addr));
    WREG32(dev, qreg(t.QUEUE0_RB_WPTR_POLL_ADDR_HI), static_cast<uint32_t>(cfg.wptr_poll_gpu_addr >> 32));
    WREG32(dev, qreg(t.QUEUE0_RB_RPTR_ADDR_HI), static_cast<uint32_t>(cfg.rptr_gpu_addr >> 32));
    WREG32(dev, qreg(t.QUEUE0_RB_RPTR_ADDR_LO), static_cast<uint32_t>(cfg.rptr_gpu_addr & 0xFFFFFFFCull));

    WREG32(dev, qreg(t.QUEUE0_RB_BASE),    static_cast<uint32_t>(cfg.ring_gpu_va >> 8));
    WREG32(dev, qreg(t.QUEUE0_RB_BASE_HI), static_cast<uint32_t>(cfg.ring_gpu_va >> 40));

    uint32_t db = 0u;
    db = REG_SET_FIELD(db, SDMA0_SDMA_QUEUE0_DOORBELL, ENABLE, 1);
    uint32_t dbOff = 0u;
    dbOff = REG_SET_FIELD(dbOff, SDMA0_SDMA_QUEUE0_DOORBELL_OFFSET, OFFSET, cfg.doorbell_dword);
    WREG32(dev, qreg(t.QUEUE0_MINOR_PTR_UPDATE), 1u);
    WREG32(dev, qreg(t.QUEUE0_RB_WPTR), 0u);
    WREG32(dev, qreg(t.QUEUE0_RB_WPTR_HI), 0u);
    WREG32(dev, qreg(t.QUEUE0_DOORBELL), db);
    WREG32(dev, qreg(t.QUEUE0_DOORBELL_OFFSET), dbOff);
    WREG32(dev, qreg(t.QUEUE0_MINOR_PTR_UPDATE), 0u);

    uint32_t rbCntl = 0u;
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_SIZE, order_base_2_u32(cfg.ring_size_dwords));
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_PRIV, cfg.privileged ? 1u : 0u);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_VMID, cfg.vmid);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RPTR_WRITEBACK_ENABLE, 1u);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, WPTR_POLL_ENABLE, 0u);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, MCU_WPTR_POLL_ENABLE, 1u);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_ENABLE, 1u);
    WREG32(dev, qreg(t.QUEUE0_RB_CNTL), rbCntl);

    uint32_t ibCntl = 0u;
    ibCntl = REG_SET_FIELD(ibCntl, SDMA0_SDMA_QUEUE0_IB_CNTL, IB_ENABLE, cfg.enable_ib ? 1u : 0u);
    WREG32(dev, qreg(t.QUEUE0_IB_CNTL), ibCntl);
    (void)RREG32(dev, qreg(t.QUEUE0_IB_CNTL)); // Flush posted MMIO before releasing GFXOFF
    return kIOReturnSuccess;
}

kern_return_t sdma_ext_queue_quiesce(const DeviceContext &dev, uint32_t instance,
                                     uint32_t queue_idx, uint64_t timeout_us,
                                     bool callerHoldsGfxOff) {
    if (!dev.ip.isResolved(IPBlock::GC)) return kIOReturnNotReady;
    if (instance >= sdma_active_instance_count(dev) || queue_idx == 0u || queue_idx > 2u) {
        return kIOReturnBadArgument;
    }

    ScopedGfxOffGuard gfxGuard(dev, !callerHoldsGfxOff);
    if (!gfxGuard.ok()) return gfxGuard.status();
    if (callerHoldsGfxOff && !dev.gfxoffAwakeForMmio()) return kIOReturnNotReady;

    const uint32_t qStride  = queue_idx * kSDMA_QUEUE_STRIDE;
    const SDMARegOffsets &t = sdma_regs(dev);
    auto qreg = [&](uint32_t r) { return sdma_reg_offset(dev, instance, r + qStride); };

    const uint32_t rbCtlPre = RREG32(dev, qreg(t.QUEUE0_RB_CNTL));
    if (pcie_check_mmio_val(dev, qreg(t.QUEUE0_RB_CNTL), rbCtlPre)) return kIOReturnNotAttached;
    if (rbCtlPre == UINT32_MAX) return kIOReturnIOError;

    // Stop accepting new doorbell writes before draining pending packets.
    WREG32(dev, qreg(t.QUEUE0_DOORBELL), 0u);

    bool drained = false;
    uint64_t elapsed = 0;
    uint32_t rptrLo = 0u, rptrHi = 0u, wptrLo = 0u, wptrHi = 0u;
    while (true) {
        rptrLo = RREG32(dev, qreg(t.QUEUE0_RB_RPTR));
        rptrHi = RREG32(dev, qreg(t.QUEUE0_RB_RPTR_HI));
        wptrLo = RREG32(dev, qreg(t.QUEUE0_RB_WPTR));
        wptrHi = RREG32(dev, qreg(t.QUEUE0_RB_WPTR_HI));
        if (pcie_check_mmio_val(dev, qreg(t.QUEUE0_RB_RPTR), rptrLo) ||
            pcie_check_mmio_val(dev, qreg(t.QUEUE0_RB_WPTR), wptrLo)) {
            return kIOReturnNotAttached;
        }
        if (rptrLo == UINT32_MAX || wptrLo == UINT32_MAX) return kIOReturnIOError;
        if (rptrLo == wptrLo && rptrHi == wptrHi) {
            drained = true;
            break;
        }
        if (elapsed >= timeout_us) break;
        if (elapsed < 2000u) { IODelay(20); elapsed += 20u; }
        else                 { IOSleep(1);  elapsed += 1000u; }
    }

    if (!drained) {
        SDMA_LOG("SDMA%u Q%u quiesce timeout: status=%#010x rb_cntl=%#010x ib_cntl=%#010x db_off=%#010x rptr=%#x:%#x wptr=%#x:%#x",
                 instance, queue_idx,
                 RREG32(dev, sdma_reg_offset(dev, instance, t.STATUS_REG)),
                 RREG32(dev, qreg(t.QUEUE0_RB_CNTL)),
                 RREG32(dev, qreg(t.QUEUE0_IB_CNTL)),
                 RREG32(dev, qreg(t.QUEUE0_DOORBELL_OFFSET)),
                 rptrHi, rptrLo, wptrHi, wptrLo);
    }

    WREG32(dev, qreg(t.QUEUE0_IB_CNTL), 0u);
    WREG32(dev, qreg(t.QUEUE0_RB_CNTL), 0u);
    (void)RREG32(dev, qreg(t.QUEUE0_RB_CNTL)); // Flush posted MMIO before releasing GFXOFF
    return drained ? kIOReturnSuccess : kIOReturnTimeout;
}

kern_return_t sdma_ext_queue_kick_doorbell(const DeviceContext &dev, uint32_t doorbell_dword,
                                           uint64_t wptr_bytes) {
    if (dev.graphicsPowerQuarantined()) return kIOReturnNotReady;
    uint64_t dbOff = 0;
    if (!sdma_doorbell_ready(dev, doorbell_dword, &dbOff) ||
        !sdma_ext_doorbell_in_nbif_range(dev, doorbell_dword)) {
        return kIOReturnNotReady;
    }
    amdgpu_hdp_flush(dev);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    WDOORBELL64(dev, dbOff, wptr_bytes);
    smu_idle_dpm_note_activity(false, false);
    return kIOReturnSuccess;
}

void sdma_log_status(const DeviceContext &dev, uint32_t instance) {
    if (!dev.ip.isResolved(IPBlock::GC)) return;
    ScopedGfxOffGuard gfxGuard(dev);
    if (!gfxGuard.ok()) return;
    const SDMARegOffsets &t = sdma_regs(dev);
    const uint32_t status = RREG32(dev, sdma_reg_offset(dev, instance, t.STATUS_REG));
    const uint32_t rptr   = RREG32(dev, sdma_reg_offset(dev, instance, t.QUEUE0_RB_RPTR));
    const uint32_t wptr   = RREG32(dev, sdma_reg_offset(dev, instance, t.QUEUE0_RB_WPTR));
    const uint32_t cntl   = RREG32(dev, sdma_reg_offset(dev, instance, t.QUEUE0_RB_CNTL));
    SDMA_LOG("SDMA%u: status=%#010x rb_cntl=%#010x rptr=%#x wptr=%#x idle=%u",
             instance, status, cntl, rptr, wptr, status & 1u);
}

kern_return_t sdma_init_full(DeviceContext &dev, PSPContext &psp, GMCContext &gmc, SDMAContext &sdma) {
    (void)psp;
    if (!dev.ip.isResolved(IPBlock::GC) || !dev.ip.isResolved(IPBlock::GC, 1)) {
        SDMA_LOG("init_full: GC IP base unresolved");
        return kIOReturnNotReady;
    }

    const uint32_t count = sdma_active_instance_count(dev);
    for (uint32_t i = 0; i < kSDMAInstanceCount; ++i) {
        sdma.instance_present[i] = (i < count);
    }

    const uint32_t rangeOff  = sdma_nbif_doorbell_range_offset(dev.doorbell.index);
    const uint32_t rangeSize = sdma_nbif_doorbell_range_size(dev.doorbell.index);
    (void)nbif_v6_3_1_sdma_doorbell_range(dev, 0, true, static_cast<int>(rangeOff), static_cast<int>(rangeSize));

    for (uint32_t i = 0; i < count; ++i) {
        (void)sdma_gfx_stop_instance(dev, i);
        (void)sdma_engine_halt(dev, i, false);
        sdma.instance[i].instance = i;
        const kern_return_t ar = sdma_alloc_storage(dev, sdma.instance[i], gmc);
        if (ar != kIOReturnSuccess) return ar;
    }

    if (!sdma.microcode_loaded) {
        SDMA_LOG("init_full: microcode not loaded yet");
        return kIOReturnNotReady;
    }

    for (uint32_t i = 0; i < count; ++i) {
        const kern_return_t rr = sdma_gfx_resume_instance(dev, sdma.instance[i]);
        if (rr != kIOReturnSuccess) {
            sdma_log_status(dev, i);
            return rr;
        }
        const kern_return_t tr = sdma_ring_test(dev, sdma.instance[i], 200000u);
        if (tr != kIOReturnSuccess) {
            sdma_log_status(dev, i);
            return tr;
        }
    }

    return kIOReturnSuccess;
}

} // namespace amdgpu
