// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/cp_v12_0.cpp) and adapted for Garnet IOKit kernel execution.

#include <string.h>
#include <IOKit/IOLib.h>

#include "amdgpu_cp.h"
#include "amdgpu_gmc.h"
#include "amdgpu_log.h"
#include "amdgpu_smu.h"
#include "amdgpu_ucode_psp.h"
#include "garnet_power_policy_pure.h"
#include "mes_umq_pure.h"
#include "../fw/fw_table.h"

#define CP_LOG(fmt, ...) AMDGPU_LOG("cp", fmt, ##__VA_ARGS__)

namespace amdgpu {

namespace {

inline uint32_t cp_reg(const DeviceContext &dev, CPRegs::Register r) {
    return SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, r.baseIndex, r.offset);
}

inline uint32_t order_base_2_u32(uint32_t x) {
    uint32_t r = 0;
    while ((1u << r) < x) ++r;
    return r;
}

kern_return_t cp_alloc_gart_buf(DeviceContext &dev, GMCContext &gmc, uint64_t size,
                                SysMem &mem, uint64_t *outBus, void **outCpu) {
    *outBus = 0;
    if (outCpu) *outCpu = nullptr;
    kern_return_t r = sysmem_alloc(mem, size, kASPageSize);
    if (r != kIOReturnSuccess) return r;
    uint64_t mc = 0;
    r = gmc_bind_existing(dev, gmc, mem.bus, mem.size, &mc);
    if (r != kIOReturnSuccess) {
        sysmem_free(mem);
        return r;
    }
    memset(mem.cpu, 0, static_cast<size_t>(mem.size));
    sysmem_wmb();
    *outBus = mc;
    if (outCpu) *outCpu = mem.cpu;
    return kIOReturnSuccess;
}

bool cp_poll_bits(const DeviceContext &dev, uint32_t reg, uint32_t mask, uint32_t want,
                  uint32_t timeoutUs) {
    if (pcie_link_lost(dev)) return false;
    uint32_t elapsed = 0;
    while (true) {
        const uint32_t v = RREG32(dev, reg);
        if (pcie_check_mmio_val(dev, reg, v)) return false;
        if ((v & mask) == want) return true;
        if (elapsed >= timeoutUs) return false;
        if (elapsed < 1000u) { IODelay(10); elapsed += 10u; }
        else                 { IOSleep(1);  elapsed += 1000u; }
    }
}

bool cp_base_is_zero(const DeviceContext &dev, uint32_t loReg, uint32_t hiReg) {
    return RREG32(dev, loReg) == 0u && RREG32(dev, hiReg) == 0u;
}

bool cp_program_ic_base(const DeviceContext &dev, const char *engine,
                        uint32_t loReg, uint32_t hiReg, uint32_t cntlReg,
                        uint32_t opReg, uint64_t addr) {
    if (!cp_base_is_zero(dev, loReg, hiReg)) return true;
    if (addr == 0ull) {
        CP_LOG("rs64_caches: %s IC base is 0 and no TMR address supplied", engine);
        return false;
    }
    WREG32(dev, loReg, static_cast<uint32_t>(addr & 0xFFFFFFFFull));
    WREG32(dev, hiReg, static_cast<uint32_t>(addr >> 32));

    uint32_t cntl = RREG32(dev, cntlReg);
    cntl = REG_SET_FIELD(cntl, CP_PFP_IC_BASE_CNTL, VMID, 0);
    cntl = REG_SET_FIELD(cntl, CP_PFP_IC_BASE_CNTL, CACHE_POLICY, 0);
    cntl = REG_SET_FIELD(cntl, CP_PFP_IC_BASE_CNTL, EXE_DISABLE, 0);
    WREG32(dev, cntlReg, cntl);

    if (!cp_poll_bits(dev, opReg,
                      CP_PFP_IC_OP_CNTL__INVALIDATE_CACHE_COMPLETE_MASK,
                      CP_PFP_IC_OP_CNTL__INVALIDATE_CACHE_COMPLETE_MASK, 50000u)) {
        CP_LOG("rs64_caches: %s IC invalidate timed out", engine);
        return false;
    }

    uint32_t op = RREG32(dev, opReg);
    op = REG_SET_FIELD(op, CP_PFP_IC_OP_CNTL, PRIME_ICACHE, 1);
    WREG32(dev, opReg, op);
    if (!cp_poll_bits(dev, opReg,
                      CP_PFP_IC_OP_CNTL__ICACHE_PRIMED_MASK,
                      CP_PFP_IC_OP_CNTL__ICACHE_PRIMED_MASK, 50000u)) {
        CP_LOG("rs64_caches: %s IC prime timed out", engine);
        return false;
    }
    return true;
}

bool cp_program_gfx_dc_base(const DeviceContext &dev, const char *engine,
                            uint32_t loReg, uint32_t hiReg, uint64_t addr) {
    grbm_select(dev, 0u, 0u, 0u, 0u);
    if (!cp_base_is_zero(dev, loReg, hiReg) || addr == 0ull) return true;

    for (uint32_t pipe = 0; pipe < 2u; ++pipe) {
        grbm_select(dev, 0u, pipe, 0u, 0u);
        WREG32(dev, loReg, static_cast<uint32_t>(addr & 0xFFFFFFFFull));
        WREG32(dev, hiReg, static_cast<uint32_t>(addr >> 32));
    }
    grbm_select(dev, 0u, 0u, 0u, 0u);

    const uint32_t cntlReg = cp_reg(dev, CPRegs::CP_GFX_RS64_DC_BASE_CNTL);
    uint32_t cntl = RREG32(dev, cntlReg);
    cntl = REG_SET_FIELD(cntl, CP_GFX_RS64_DC_BASE_CNTL, VMID, 0);
    cntl = REG_SET_FIELD(cntl, CP_GFX_RS64_DC_BASE_CNTL, CACHE_POLICY, 0);
    WREG32(dev, cntlReg, cntl);

    const uint32_t opReg = cp_reg(dev, CPRegs::CP_GFX_RS64_DC_OP_CNTL);
    uint32_t op = RREG32(dev, opReg);
    op = REG_SET_FIELD(op, CP_GFX_RS64_DC_OP_CNTL, INVALIDATE_DCACHE, 1);
    WREG32(dev, opReg, op);
    if (!cp_poll_bits(dev, opReg,
                      CP_GFX_RS64_DC_OP_CNTL__INVALIDATE_DCACHE_COMPLETE_MASK,
                      CP_GFX_RS64_DC_OP_CNTL__INVALIDATE_DCACHE_COMPLETE_MASK, 50000u)) {
        CP_LOG("rs64_caches: %s DC invalidate timed out", engine);
        return false;
    }
    return true;
}

kern_return_t cp_program_rs64_bases(const DeviceContext &dev, const CPContext &cp) {
    if (!dev.ip.isResolved(IPBlock::GC) || !dev.ip.isResolved(IPBlock::GC, 1)) return kIOReturnNotReady;

    bool ok = true;
    ok &= cp_program_ic_base(dev, "PFP",
                             cp_reg(dev, CPRegs::CP_PFP_IC_BASE_LO),
                             cp_reg(dev, CPRegs::CP_PFP_IC_BASE_HI),
                             cp_reg(dev, CPRegs::CP_PFP_IC_BASE_CNTL),
                             cp_reg(dev, CPRegs::CP_PFP_IC_OP_CNTL),
                             cp.tmr_pfp_ic);
    ok &= cp_program_gfx_dc_base(dev, "PFP",
                                 cp_reg(dev, CPRegs::CP_GFX_RS64_DC_BASE0_LO),
                                 cp_reg(dev, CPRegs::CP_GFX_RS64_DC_BASE0_HI),
                                 cp.tmr_pfp_dc);
    ok &= cp_program_ic_base(dev, "ME",
                             cp_reg(dev, CPRegs::CP_ME_IC_BASE_LO),
                             cp_reg(dev, CPRegs::CP_ME_IC_BASE_HI),
                             cp_reg(dev, CPRegs::CP_ME_IC_BASE_CNTL),
                             cp_reg(dev, CPRegs::CP_ME_IC_OP_CNTL),
                             cp.tmr_me_ic);
    ok &= cp_program_gfx_dc_base(dev, "ME",
                                 cp_reg(dev, CPRegs::CP_GFX_RS64_DC_BASE1_LO),
                                 cp_reg(dev, CPRegs::CP_GFX_RS64_DC_BASE1_HI),
                                 cp.tmr_me_dc);

    grbm_select(dev, 1u, 0u, 0u, 0u);
    const bool cpcZero = cp_base_is_zero(dev,
                                         cp_reg(dev, CPRegs::CP_CPC_IC_BASE_LO),
                                         cp_reg(dev, CPRegs::CP_CPC_IC_BASE_HI));
    grbm_select(dev, 0u, 0u, 0u, 0u);

    if (cpcZero && cp.tmr_mec_ic != 0ull) {
        const uint32_t icCntlReg = cp_reg(dev, CPRegs::CP_CPC_IC_BASE_CNTL);
        uint32_t icCntl = RREG32(dev, icCntlReg);
        icCntl = REG_SET_FIELD(icCntl, CP_CPC_IC_BASE_CNTL, VMID, 0);
        icCntl = REG_SET_FIELD(icCntl, CP_CPC_IC_BASE_CNTL, EXE_DISABLE, 0);
        icCntl = REG_SET_FIELD(icCntl, CP_CPC_IC_BASE_CNTL, CACHE_POLICY, 0);
        WREG32(dev, icCntlReg, icCntl);

        const uint32_t dcCntlReg = cp_reg(dev, CPRegs::CP_MEC_DC_BASE_CNTL);
        uint32_t dcCntl = RREG32(dev, dcCntlReg);
        dcCntl = REG_SET_FIELD(dcCntl, CP_MEC_DC_BASE_CNTL, VMID, 0);
        dcCntl = REG_SET_FIELD(dcCntl, CP_MEC_DC_BASE_CNTL, CACHE_POLICY, 0);
        WREG32(dev, dcCntlReg, dcCntl);

        const uint64_t stack[4] = { cp.tmr_mec_dc0, cp.tmr_mec_dc1, 0ull, 0ull };
        for (uint32_t pipe = 0; pipe < 4u; ++pipe) {
            grbm_select(dev, 1u, pipe, 0u, 0u);
            if (stack[pipe] != 0ull) {
                WREG32(dev, cp_reg(dev, CPRegs::CP_MEC_MDBASE_LO), static_cast<uint32_t>(stack[pipe] & 0xFFFFFFFFull));
                WREG32(dev, cp_reg(dev, CPRegs::CP_MEC_MDBASE_HI), static_cast<uint32_t>(stack[pipe] >> 32));
            }
            WREG32(dev, cp_reg(dev, CPRegs::CP_CPC_IC_BASE_LO), static_cast<uint32_t>(cp.tmr_mec_ic & 0xFFFFFFFFull));
            WREG32(dev, cp_reg(dev, CPRegs::CP_CPC_IC_BASE_HI), static_cast<uint32_t>(cp.tmr_mec_ic >> 32));
        }
        grbm_select(dev, 0u, 0u, 0u, 0u);

        const uint32_t dcOpReg = cp_reg(dev, CPRegs::CP_MEC_DC_OP_CNTL);
        uint32_t dcOp = RREG32(dev, dcOpReg);
        dcOp = REG_SET_FIELD(dcOp, CP_MEC_DC_OP_CNTL, INVALIDATE_DCACHE, 1);
        WREG32(dev, dcOpReg, dcOp);
        ok &= cp_poll_bits(dev, dcOpReg,
                           CP_MEC_DC_OP_CNTL__INVALIDATE_DCACHE_COMPLETE_MASK,
                           CP_MEC_DC_OP_CNTL__INVALIDATE_DCACHE_COMPLETE_MASK, 50000u);

        const uint32_t icOpReg = cp_reg(dev, CPRegs::CP_CPC_IC_OP_CNTL);
        uint32_t icOp = RREG32(dev, icOpReg);
        icOp = REG_SET_FIELD(icOp, CP_CPC_IC_OP_CNTL, INVALIDATE_CACHE, 1);
        WREG32(dev, icOpReg, icOp);
        ok &= cp_poll_bits(dev, icOpReg,
                           CP_CPC_IC_OP_CNTL__INVALIDATE_CACHE_COMPLETE_MASK,
                           CP_CPC_IC_OP_CNTL__INVALIDATE_CACHE_COMPLETE_MASK, 50000u);
    }

    return ok ? kIOReturnSuccess : kIOReturnIOError;
}

void cp_configure_rs64_pcs(const DeviceContext &dev, const CPContext &cp) {
    if (!dev.ip.isResolved(IPBlock::GC) || !dev.ip.isResolved(IPBlock::GC, 1)) return;
    const uint64_t entries[3] = { cp.uc_start_pfp, cp.uc_start_me, cp.uc_start_mec };
    const CPRegs::Register pcLo[3] = {
        CPRegs::CP_PFP_PRGRM_CNTR_START,
        CPRegs::CP_ME_PRGRM_CNTR_START,
        CPRegs::CP_MEC_RS64_PRGRM_CNTR_START,
    };
    const CPRegs::Register pcHi[3] = {
        CPRegs::CP_PFP_PRGRM_CNTR_START_HI,
        CPRegs::CP_ME_PRGRM_CNTR_START_HI,
        CPRegs::CP_MEC_RS64_PRGRM_CNTR_START_HI,
    };
    constexpr uint32_t resetMasks[3] = { 0x000c0000u, 0x00300000u, 0x000f0000u };

    for (uint32_t engine = 0; engine < 3u; ++engine) {
        if (entries[engine] == 0u) continue;
        const uint32_t lo = static_cast<uint32_t>(entries[engine] >> 2);
        const uint32_t hi = static_cast<uint32_t>(entries[engine] >> 34);
        const uint32_t pipes = (engine == 2u) ? 4u : 2u;
        for (uint32_t pipe = 0; pipe < pipes; ++pipe) {
            grbm_select(dev, (engine == 2u) ? 1u : 0u, pipe, 0u, 0u);
            WREG32(dev, cp_reg(dev, pcLo[engine]), lo);
            WREG32(dev, cp_reg(dev, pcHi[engine]), hi);
        }
        grbm_select(dev, 0u, 0u, 0u, 0u);
        const uint32_t ctrlReg = cp_reg(dev, (engine == 2u) ? CPRegs::CP_MEC_RS64_CNTL : CPRegs::CP_ME_CNTL);
        const uint32_t before = RREG32(dev, ctrlReg);
        if (before != UINT32_MAX) {
            WREG32(dev, ctrlReg, before | resetMasks[engine]);
            WREG32(dev, ctrlReg, before & ~resetMasks[engine]);
        }
    }
}

kern_return_t cp_program_legacy_rb0(const DeviceContext &dev, CPContext &cp) {
    if (cp.mqd_bus == 0ull) {
        CP_LOG("legacy_rb0: refusing to arm with MQD base 0");
        return kIOReturnNotReady;
    }
    kern_return_t r = cp_gfx_mqd_init(dev, cp);
    if (r != kIOReturnSuccess) return r;
    amdgpu_hdp_flush(dev);

    // Program the GFX MQD base and control (VMID 0, privileged) before
    // asserting CP_RB_ACTIVE so the legacy RB0 path never fetches from a zero
    // or stale MQD address.
    WREG32(dev, cp_reg(dev, CPRegs::CP_GFX_MQD_BASE_ADDR),
           static_cast<uint32_t>(cp.mqd_bus & 0xFFFFFFFFull));
    WREG32(dev, cp_reg(dev, CPRegs::CP_GFX_MQD_BASE_ADDR_HI),
           static_cast<uint32_t>(cp.mqd_bus >> 32));
    WREG32(dev, cp_reg(dev, CPRegs::CP_GFX_MQD_CONTROL),
           kRegCP_GFX_MQD_CONTROL_DEFAULT);

    const uint32_t bufsz = order_base_2_u32(cp.ring_size_dwords) - 1u;
    uint32_t rbCntl = 0;
    rbCntl = REG_SET_FIELD(rbCntl, CP_RB0_CNTL, RB_BUFSZ, bufsz);
    rbCntl = REG_SET_FIELD(rbCntl, CP_RB0_CNTL, RB_BLKSZ, bufsz > 2u ? bufsz - 2u : 0u);
    WREG32(dev, cp_reg(dev, CPRegs::CP_RB0_CNTL), rbCntl);
    WREG32(dev, cp_reg(dev, CPRegs::CP_RB_VMID), 0u);
    WREG32(dev, cp_reg(dev, CPRegs::CP_RB0_BASE),    static_cast<uint32_t>(cp.ring_bus >> 8));
    WREG32(dev, cp_reg(dev, CPRegs::CP_RB0_BASE_HI), static_cast<uint32_t>(cp.ring_bus >> 40));
    WREG32(dev, cp_reg(dev, CPRegs::CP_RB0_RPTR_ADDR),    static_cast<uint32_t>(cp.rptr_gpu_addr & 0xFFFFFFFCull));
    WREG32(dev, cp_reg(dev, CPRegs::CP_RB0_RPTR_ADDR_HI), static_cast<uint32_t>((cp.rptr_gpu_addr >> 32) & 0xFFFFu));
    WREG32(dev, cp_reg(dev, CPRegs::CP_RB_WPTR_POLL_ADDR_LO), static_cast<uint32_t>(cp.wptr_gpu_addr & 0xFFFFFFFCull));
    WREG32(dev, cp_reg(dev, CPRegs::CP_RB_WPTR_POLL_ADDR_HI), static_cast<uint32_t>((cp.wptr_gpu_addr >> 32) & 0xFFFFu));
    WREG32(dev, cp_reg(dev, CPRegs::CP_RB0_WPTR),    0u);
    WREG32(dev, cp_reg(dev, CPRegs::CP_RB0_WPTR_HI), 0u);
    uint32_t dbCtrl = 0;
    dbCtrl = REG_SET_FIELD(dbCtrl, CP_RB_DOORBELL_CONTROL, DOORBELL_OFFSET, cp.doorbell_index);
    dbCtrl = REG_SET_FIELD(dbCtrl, CP_RB_DOORBELL_CONTROL, DOORBELL_EN, 1);
    WREG32(dev, cp_reg(dev, CPRegs::CP_RB_DOORBELL_CONTROL), dbCtrl);
    WREG32(dev, cp_reg(dev, CPRegs::CP_RB_WPTR_DELAY), 0u);
    WREG32(dev, cp_reg(dev, CPRegs::CP_RB_ACTIVE), 1u);
    return kIOReturnSuccess;
}

} // namespace

kern_return_t cp_alloc_storage(DeviceContext &dev, GMCContext &gmc, CPContext &cp) {
    if (cp.inited) return kIOReturnSuccess;

    kern_return_t r = cp_alloc_gart_buf(dev, gmc, kCPRingDefaultBytes, cp.ring_mem, &cp.ring_bus, &cp.ring_cpu);
    if (r != kIOReturnSuccess) return r;
    r = cp_alloc_gart_buf(dev, gmc, kCPWBPageBytes, cp.wb_mem, &cp.wb_bus, &cp.wb_cpu);
    if (r != kIOReturnSuccess) {
        sysmem_free(cp.ring_mem);
        return r;
    }
    r = cp_alloc_gart_buf(dev, gmc, kGFX_MQDPageBytes, cp.mqd_mem, &cp.mqd_bus, &cp.mqd_cpu);
    if (r != kIOReturnSuccess) {
        sysmem_free(cp.wb_mem);
        sysmem_free(cp.ring_mem);
        return r;
    }

    auto *ring = static_cast<uint32_t *>(cp.ring_cpu);
    cp.ring_size_dwords = kCPRingDefaultBytes / 4u;
    cp.ring_ptr_mask    = cp.ring_size_dwords - 1u;
    for (uint32_t i = 0; i < cp.ring_size_dwords; ++i) ring[i] = cp_p3_nop1();
    sysmem_wmb();

    auto *wb = static_cast<uint8_t *>(cp.wb_cpu);
    cp.rptr_cpu       = reinterpret_cast<volatile uint32_t *>(wb + kCPWBOffsetRptr);
    cp.fence_cpu      = reinterpret_cast<volatile uint64_t *>(wb + kCPWBOffsetFence);
    cp.rptr_gpu_addr  = cp.wb_bus + kCPWBOffsetRptr;
    cp.wptr_gpu_addr  = cp.wb_bus + kCPWBOffsetWptr;
    cp.fence_gpu_addr = cp.wb_bus + kCPWBOffsetFence;
    cp.wptr           = 0;
    cp.fence_counter  = 0;
    cp.doorbell_index = dev.doorbell.index.gfx_ring0 << 1;
    cp.inited         = true;

    CP_LOG("storage: ring=%#llx (%u dw) wb=%#llx mqd=%#llx db=%#x",
           (unsigned long long)cp.ring_bus, cp.ring_size_dwords,
           (unsigned long long)cp.wb_bus, (unsigned long long)cp.mqd_bus,
           cp.doorbell_index);
    return kIOReturnSuccess;
}

void cp_release_storage(CPContext &cp) {
    sysmem_free(cp.mqd_mem);
    sysmem_free(cp.wb_mem);
    sysmem_free(cp.ring_mem);
    cp = {};
}

uint32_t cp_ring_write(CPContext &cp, const uint32_t *src, uint32_t dwords) {
    if (!cp.inited || !cp.ring_cpu || !src || dwords == 0u) return 0u;
    if (dwords > cp.ring_size_dwords / 2u) return 0u;
    auto *ring = static_cast<uint32_t *>(cp.ring_cpu);
    for (uint32_t i = 0; i < dwords; ++i) {
        ring[cp.wptr & cp.ring_ptr_mask] = src[i];
        ++cp.wptr;
    }
    return dwords;
}

uint32_t cp_emit_eop_fence(CPContext &cp) {
    if (!cp.inited || cp.fence_counter == UINT32_MAX) return 0u;
    uint32_t pkt[10];
    const uint32_t fence = ++cp.fence_counter;
    const uint32_t n = pm4_build_fence(pkt, cp.fence_gpu_addr, fence,
                                       /*write64=*/true, /*interrupt=*/true);
    if (cp_ring_write(cp, pkt, n) != n) return 0u;
    return fence;
}

kern_return_t cp_kick_doorbell(const DeviceContext &dev, CPContext &cp) {
    if (!cp.inited || !cp.wb_cpu) return kIOReturnNotReady;
    if (dev.bar2 == nullptr) return kIOReturnNotReady;
    const uint64_t dbOff = static_cast<uint64_t>(cp.doorbell_index) * kCPDoorbellStride;
    if (dbOff > dev.bar2Size || 8ull > dev.bar2Size - dbOff) return kIOReturnBadArgument;

    // Pad to 8-dword fetch alignment for GFX12 command processor.
    auto *ring = static_cast<uint32_t *>(cp.ring_cpu);
    while ((cp.wptr & 7ull) != 0ull) {
        ring[cp.wptr & cp.ring_ptr_mask] = cp_p3_nop1();
        ++cp.wptr;
    }

    const uint64_t wptr64 = cp.wptr;
    *reinterpret_cast<volatile uint64_t *>(static_cast<uint8_t *>(cp.wb_cpu) + kCPWBOffsetWptr) = wptr64;
    sysmem_wmb();
    amdgpu_hdp_flush(dev);
    WDOORBELL64(dev, dbOff, wptr64);
    (void)RDOORBELL32(dev, dbOff);
    return kIOReturnSuccess;
}

kern_return_t cp_wait_fence(const CPContext &cp, uint32_t fence, uint64_t timeout_us,
                            uint64_t *outObserved, uint64_t *outElapsedUs) {
    if (outObserved)  *outObserved  = 0;
    if (outElapsedUs) *outElapsedUs = 0;
    if (!cp.inited || !cp.fence_cpu) return kIOReturnNotReady;

    uint64_t elapsed = 0;
    while (true) {
        sysmem_rmb();
        const uint64_t obs = *cp.fence_cpu;
        if (outObserved)  *outObserved  = obs;
        if (outElapsedUs) *outElapsedUs = elapsed;
        if (static_cast<uint32_t>(obs & 0xFFFFFFFFull) >= fence) {
            return kIOReturnSuccess;
        }
        if (elapsed >= timeout_us) break;
        if (elapsed < 2000u) {
            IODelay(20);
            elapsed += 20u;
        } else {
            IOSleep(1);
            elapsed += 1000u;
        }
    }
    return kIOReturnTimeout;
}

kern_return_t cp_submit_ib(const DeviceContext &dev, CPContext &cp,
                           uint64_t gpu_va, uint32_t len_dw, uint32_t vmid,
                           uint32_t *outFence) {
    if (outFence) *outFence = 0;
    if (!cp.inited || len_dw == 0u || len_dw > 0xFFFFFu || vmid > 15u || (gpu_va & 3ull) != 0u) {
        return kIOReturnBadArgument;
    }

    const uint32_t ibPkt[7] = {
        cp_p3(kP3_CONTEXT_CONTROL, 1u),
        0x80000000u,
        0u,
        pm4_header(kPM4OpIndirectBuffer, 2u),
        static_cast<uint32_t>(gpu_va & 0xFFFFFFFCull),
        static_cast<uint32_t>(gpu_va >> 32),
        (len_dw & 0xFFFFFu) | ((vmid & 0xFu) << 24),
    };
    if (cp_ring_write(cp, ibPkt, 7u) != 7u) return kIOReturnNoSpace;

    const uint32_t fence = cp_emit_eop_fence(cp);
    if (fence == 0u) return kIOReturnNoSpace;

    amdgpu_hdp_flush(dev);
    const kern_return_t r = cp_kick_doorbell(dev, cp);
    if (r != kIOReturnSuccess) return r;
    if (outFence) *outFence = fence;
    return kIOReturnSuccess;
}

kern_return_t cp_submit_eop_test(const DeviceContext &dev, CPContext &cp,
                                 uint64_t timeout_us, uint32_t *outFence) {
    if (outFence) *outFence = 0;
    if (!cp.inited) return kIOReturnNotReady;

    const uint32_t fence = cp_emit_eop_fence(cp);
    if (fence == 0u) return kIOReturnInternalError;
    const kern_return_t kr = cp_kick_doorbell(dev, cp);
    if (kr != kIOReturnSuccess) return kr;

    uint64_t obs = 0, el = 0;
    const kern_return_t wr = cp_wait_fence(cp, fence, timeout_us, &obs, &el);
    if (wr == kIOReturnSuccess) {
        if (outFence) *outFence = fence;
        cp.fetch_proven = true;
    }
    return wr;
}

kern_return_t cp_submit_write_data_test(DeviceContext &dev, GMCContext &gmc,
                                        CPContext &cp, uint64_t timeout_us) {
    if (!cp.inited || !gmc.vram_alloc.is_inited()) return kIOReturnNotReady;
    VRAMAllocation slot{};
    if (!gmc.vram_alloc.alloc(4096u, 4096u, &slot)) return kIOReturnNoMemory;

    const uint64_t off = slot.gpu_va - gmc.vram_start;
    constexpr uint32_t kPoison = 0xCAFEBABEu;
    constexpr uint32_t kMagic  = 0xD00DF00Du;
    bar0_memcpy_to_vram(dev, off, &kPoison, sizeof(kPoison));
    amdgpu_hdp_flush(dev);

    uint32_t pkt[5];
    pkt[0] = pm4_header(kPM4OpWriteData, 3u);
    pkt[1] = pm4_write_data_control(kPM4WriteDataEngineME, kPM4WriteDataDstSelMemory, true);
    pkt[2] = static_cast<uint32_t>(slot.gpu_va & 0xFFFFFFFFull);
    pkt[3] = static_cast<uint32_t>(slot.gpu_va >> 32);
    pkt[4] = kMagic;

    if (cp_ring_write(cp, pkt, 5u) != 5u) {
        gmc.vram_alloc.free(slot);
        return kIOReturnNoSpace;
    }
    uint32_t fence = 0;
    const kern_return_t r = cp_submit_eop_test(dev, cp, timeout_us, &fence);
    if (r == kIOReturnSuccess) {
        amdgpu_hdp_invalidate(dev);
    }
    const uint32_t got = RBAR0_32(dev, off);
    gmc.vram_alloc.free(slot);
    if (r != kIOReturnSuccess) return r;
    return (got == kMagic) ? kIOReturnSuccess : kIOReturnIOError;
}

kern_return_t cp_ring_test(const DeviceContext &dev, CPContext &cp, uint64_t timeout_us,
                           bool callerHoldsGfxOff) {
    if (!cp.inited || !dev.ip.isResolved(IPBlock::GC) || !dev.ip.isResolved(IPBlock::GC, 1)) {
        return kIOReturnNotReady;
    }
    ScopedGfxOffGuard gfxGuard(dev, !callerHoldsGfxOff);
    if (!gfxGuard.ok()) return gfxGuard.status();
    if (callerHoldsGfxOff && !dev.gfxoffAwakeForMmio()) return kIOReturnNotReady;
    const uint32_t scratch = cp_reg(dev, CPRegs::SCRATCH_REG0);
    if (scratch < kPM4UconfigStart || scratch >= kPM4UconfigEnd) return kIOReturnBadArgument;

    constexpr uint32_t kPoison = 0xCAFEDEADu;
    constexpr uint32_t kExpect = 0xDEADBEEFu;
    WREG32(dev, scratch, kPoison);
    if (RREG32(dev, scratch) != kPoison) return kIOReturnIOError;

    const uint32_t pkt[3] = {
        pm4_header(kPM4OpSetUconfigReg, 1u),
        scratch - kPM4UconfigStart,
        kExpect,
    };
    if (cp_ring_write(cp, pkt, 3u) != 3u) return kIOReturnNoSpace;
    const kern_return_t kr = cp_kick_doorbell(dev, cp);
    if (kr != kIOReturnSuccess) return kr;

    uint64_t elapsed = 0;
    while (true) {
        const uint32_t v = RREG32(dev, scratch);
        if (pcie_check_mmio_val(dev, scratch, v)) return kIOReturnNotAttached;
        if (v == kExpect) {
            cp.fetch_proven = true;
            return kIOReturnSuccess;
        }
        if (elapsed >= timeout_us) break;
        if (elapsed < 2000u) { IODelay(20); elapsed += 20u; }
        else                 { IOSleep(1);  elapsed += 1000u; }
    }
    return kIOReturnTimeout;
}

kern_return_t cp_enable(const DeviceContext &dev, bool enable, bool mesActive, bool waitIdle) {
    if (!dev.ip.isResolved(IPBlock::GC) || !dev.ip.isResolved(IPBlock::GC, 1)) return kIOReturnNotReady;
    if (!dev.gfxoffHwAwakeForTeardown()) return kIOReturnNotReady;
    if (pcie_link_lost(dev)) return kIOReturnNotAttached;
    const uint32_t reg = cp_reg(dev, CPRegs::CP_ME_CNTL);
    uint32_t tmp = RREG32(dev, reg);
    if (pcie_check_mmio_val(dev, reg, tmp) || tmp == UINT32_MAX) return kIOReturnNotAttached;
    tmp = REG_SET_FIELD(tmp, CP_ME_CNTL, ME_HALT,  enable ? 0 : 1);
    tmp = REG_SET_FIELD(tmp, CP_ME_CNTL, PFP_HALT, enable ? 0 : 1);
    WREG32(dev, reg, tmp);

    if (!enable && !waitIdle) {
        (void)RREG32(dev, reg);
        return kIOReturnSuccess;
    }

    const uint32_t statReg = cp_reg(dev, CPRegs::CP_STAT);
    for (uint32_t elapsed = 0; elapsed < 1000000u; ) {
        const uint32_t st = RREG32(dev, statReg);
        if (pcie_check_mmio_val(dev, statReg, st) || st == UINT32_MAX) return kIOReturnNotAttached;
        if (rdna4pwr::cp_stat_is_idle(st, mesActive)) return kIOReturnSuccess;
        if (elapsed < 2000u) { IODelay(20); elapsed += 20u; }
        else                 { IOSleep(1);  elapsed += 1000u; }
    }
    return kIOReturnTimeout;
}

kern_return_t cp_compute_enable(const DeviceContext &dev, bool enable) {
    if (!dev.ip.isResolved(IPBlock::GC) || !dev.ip.isResolved(IPBlock::GC, 1)) return kIOReturnNotReady;
    if (!dev.gfxoffHwAwakeForTeardown()) return kIOReturnNotReady;
    if (pcie_link_lost(dev)) return kIOReturnNotAttached;
    const uint32_t reg = cp_reg(dev, CPRegs::CP_MEC_RS64_CNTL);
    uint32_t data = RREG32(dev, reg);
    if (pcie_check_mmio_val(dev, reg, data) || data == UINT32_MAX) return kIOReturnNotAttached;
    data = REG_SET_FIELD(data, CP_MEC_RS64_CNTL, MEC_INVALIDATE_ICACHE, enable ? 0 : 1);
    data = REG_SET_FIELD(data, CP_MEC_RS64_CNTL, MEC_PIPE0_RESET,       enable ? 0 : 1);
    data = REG_SET_FIELD(data, CP_MEC_RS64_CNTL, MEC_PIPE1_RESET,       enable ? 0 : 1);
    data = REG_SET_FIELD(data, CP_MEC_RS64_CNTL, MEC_PIPE2_RESET,       enable ? 0 : 1);
    data = REG_SET_FIELD(data, CP_MEC_RS64_CNTL, MEC_PIPE3_RESET,       enable ? 0 : 1);
    data = REG_SET_FIELD(data, CP_MEC_RS64_CNTL, MEC_PIPE0_ACTIVE,      enable ? 1 : 0);
    data = REG_SET_FIELD(data, CP_MEC_RS64_CNTL, MEC_PIPE1_ACTIVE,      enable ? 1 : 0);
    data = REG_SET_FIELD(data, CP_MEC_RS64_CNTL, MEC_PIPE2_ACTIVE,      enable ? 1 : 0);
    data = REG_SET_FIELD(data, CP_MEC_RS64_CNTL, MEC_PIPE3_ACTIVE,      enable ? 1 : 0);
    data = REG_SET_FIELD(data, CP_MEC_RS64_CNTL, MEC_HALT,              enable ? 0 : 1);
    WREG32(dev, reg, data);
    IODelay(50);
    return kIOReturnSuccess;
}

kern_return_t cp_set_doorbell_range(const DeviceContext &dev, const CPContext &cp,
                                    uint32_t mec_first_doorbell, uint32_t mec_last_doorbell) {
    if (!dev.ip.isResolved(IPBlock::GC)) return kIOReturnNotReady;
    // Keep GFX and MEC ranges strictly disjoint on BAR2 Page 0 (matching Linux gfx_v12_0.c);
    // overlapping ranges latch CP_CPF_STATUS / GRBM_STATUS busy at 100%, while active MES
    // Page >= 1 UMQ HQDs match exact 26-bit DOORBELL_OFFSET directly via NBIF S2A wildcard.
    const uint32_t gfxLow  = (dev.doorbell.index.gfx_ring0
                                  ? ((dev.doorbell.index.gfx_ring0 * 2u) << 2)
                                  : (cp.doorbell_index << 2)) & GARNET_UMQ_CP_DOORBELL_REG_MASK;
    const uint32_t gfxHigh = ((dev.doorbell.index.gfx_userqueue_end * 2u) << 2) &
                             GARNET_UMQ_CP_DOORBELL_REG_MASK;
    const uint32_t mecLow  = ((mec_first_doorbell * 2u) << 2) & GARNET_UMQ_CP_DOORBELL_REG_MASK;
    const uint32_t mecHigh = ((mec_last_doorbell * 2u) << 2) & GARNET_UMQ_CP_DOORBELL_REG_MASK;

    WREG32(dev, cp_reg(dev, CPRegs::CP_RB_DOORBELL_RANGE_LOWER), gfxLow);
    WREG32(dev, cp_reg(dev, CPRegs::CP_RB_DOORBELL_RANGE_UPPER), gfxHigh);
    WREG32(dev, cp_reg(dev, CPRegs::CP_MEC_DOORBELL_RANGE_LOWER), mecLow);
    WREG32(dev, cp_reg(dev, CPRegs::CP_MEC_DOORBELL_RANGE_UPPER), mecHigh);
    return kIOReturnSuccess;
}

void cp_set_eop_interrupt(const DeviceContext &dev, bool enable) {
    if (!dev.ip.isResolved(IPBlock::GC)) return;
    if (!dev.gfxoffHwAwakeForTeardown()) return;
    const uint32_t reg = cp_reg(dev, CPRegs::CP_INT_CNTL_RING0);
    uint32_t v = RREG32(dev, reg);
    constexpr uint32_t kRing0Bits =
        CP_INT_CNTL_RING0__TIME_STAMP_INT_ENABLE_MASK |
        CP_INT_CNTL_RING0__GENERIC0_INT_ENABLE_MASK |
        CP_INT_CNTL_RING0__OPCODE_ERROR_INT_ENABLE_MASK |
        CP_INT_CNTL_RING0__PRIV_REG_INT_ENABLE_MASK |
        CP_INT_CNTL_RING0__PRIV_INSTR_INT_ENABLE_MASK;
    if (enable) v |= kRing0Bits;
    else        v &= ~kRing0Bits;
    WREG32(dev, reg, v);

    const uint32_t mecReg = cp_reg(dev, CPRegs::CP_ME1_PIPE0_INT_CNTL);
    uint32_t mv = RREG32(dev, mecReg);
    constexpr uint32_t kMecBits =
        CP_ME1_PIPE0_INT_CNTL__TIME_STAMP_INT_ENABLE_MASK |
        CP_ME1_PIPE0_INT_CNTL__GENERIC0_INT_ENABLE_MASK;
    if (enable) mv |= kMecBits;
    else        mv &= ~kMecBits;
    WREG32(dev, mecReg, mv);
}

kern_return_t cp_gfx_mqd_init(const DeviceContext &dev, CPContext &cp) {
    if (!cp.inited || !cp.mqd_cpu || cp.mqd_bus == 0u || cp.ring_bus == 0u) return kIOReturnNotReady;

    const uint32_t log2Dw = order_base_2_u32(cp.ring_size_dwords);
    const uint32_t bufsz  = log2Dw > 0u ? (log2Dw - 1u) : 0u;

    auto *w = static_cast<uint32_t *>(cp.mqd_cpu);
    memset(w, 0, kGFX_MQDPageBytes);
    w[GfxMqdOff::cp_mqd_base_addr]        = static_cast<uint32_t>(cp.mqd_bus & 0xFFFFFFFFull);
    w[GfxMqdOff::cp_mqd_base_addr_hi]     = static_cast<uint32_t>(cp.mqd_bus >> 32);
    w[GfxMqdOff::cp_gfx_mqd_control]      = 0x100u;
    w[GfxMqdOff::cp_gfx_hqd_quantum]      = 0xa01u;
    w[GfxMqdOff::cp_gfx_hqd_base]         = static_cast<uint32_t>(cp.ring_bus >> 8);
    w[GfxMqdOff::cp_gfx_hqd_base_hi]      = static_cast<uint32_t>(cp.ring_bus >> 40);
    w[GfxMqdOff::cp_gfx_hqd_rptr_addr]    = static_cast<uint32_t>(cp.rptr_gpu_addr & 0xFFFFFFFCull);
    w[GfxMqdOff::cp_gfx_hqd_rptr_addr_hi] = static_cast<uint32_t>((cp.rptr_gpu_addr >> 32) & 0xFFFFu);
    w[GfxMqdOff::cp_rb_wptr_poll_addr_lo] = static_cast<uint32_t>(cp.wptr_gpu_addr & 0xFFFFFFFCull);
    w[GfxMqdOff::cp_rb_wptr_poll_addr_hi] = static_cast<uint32_t>((cp.wptr_gpu_addr >> 32) & 0xFFFFu);
    // Include KMD_QUEUE (bit 29) for kernel GFX ring MQD per GFX12 MES spec.
    w[GfxMqdOff::cp_gfx_hqd_cntl]         = 0x20F00000u | bufsz | ((bufsz > 2u ? bufsz - 2u : 0u) << 8);
    w[GfxMqdOff::cp_rb_doorbell_control]  = 0x40000000u | (cp.doorbell_index << 2);
    w[GfxMqdOff::cp_gfx_hqd_active]       = 1u;
    sysmem_wmb();
    amdgpu_hdp_flush(dev);
    return kIOReturnSuccess;
}

kern_return_t cp_map_gfx_kgq_mes(const DeviceContext &dev, CPContext &cp, MESContext &mes,
                                 bool callerHoldsGfxOff) {
    if (!cp.inited || cp.mqd_bus == 0u) return kIOReturnNotReady;
    if (!mes.pipe[0].inited || !mes.pipe[0].enabled) return kIOReturnNotReady;

    MESAddQueueInput in{};
    in.mqd_addr        = cp.mqd_bus;
    in.wptr_addr       = cp.wptr_gpu_addr;
    in.doorbell_offset = cp.doorbell_index;
    in.queue_type      = kMESQueueType_GFX;
    in.pipe_id         = 0u;
    in.queue_id        = 0u;
    in.flags           = kAddQueueFlag_map_legacy_kq;

    const kern_return_t r = mes_add_hw_queue(dev, mes, in, callerHoldsGfxOff);
    if (r != kIOReturnSuccess) return r;

    if (dev.ip.isResolved(IPBlock::GC)) {
        ScopedGfxOffGuard gfxGuard(dev, !callerHoldsGfxOff);
        if (!gfxGuard.ok()) return gfxGuard.status();
        if (callerHoldsGfxOff && !dev.gfxoffAwakeForMmio()) return kIOReturnNotReady;
        WREG32(dev, cp_reg(dev, CPRegs::CP_MAX_CONTEXT), 7u);
        WREG32(dev, cp_reg(dev, CPRegs::CP_DEVICE_ID), 1u);
    }
    cp.kgq_mapped = true;
    return kIOReturnSuccess;
}

uint64_t cp_rs64_start_pc(FwId id) {
    const FwBlob *blob = fw_get(id);
    if (!blob || !blob->data || blob->size < sizeof(gfx_firmware_header_v2_0)) {
        return 0ull;
    }
    gfx_firmware_header_v2_0 hdr{};
    memcpy(&hdr, blob->data, sizeof(hdr));
    if (hdr.header.header_version_major != 2u) return 0ull;
    const uint64_t addr =
        (static_cast<uint64_t>(hdr.ucode_start_addr_hi) << 32) |
        static_cast<uint64_t>(hdr.ucode_start_addr_lo);
    return ((addr & 3ull) == 0ull) ? addr : 0ull;
}

kern_return_t cp_init_full(DeviceContext &dev, GMCContext &gmc, CPContext &cp, bool legacyRb) {
    kern_return_t r = cp_alloc_storage(dev, gmc, cp);
    if (r != kIOReturnSuccess) return r;
    if (!dev.ip.isResolved(IPBlock::GC) || !dev.ip.isResolved(IPBlock::GC, 1)) return kIOReturnNotReady;

    if (cp.uc_start_pfp == 0ull) cp.uc_start_pfp = cp_rs64_start_pc(FwId::GC_PFP);
    if (cp.uc_start_me  == 0ull) cp.uc_start_me  = cp_rs64_start_pc(FwId::GC_ME);
    if (cp.uc_start_mec == 0ull) cp.uc_start_mec = cp_rs64_start_pc(FwId::GC_MEC);
    if (cp.uc_start_pfp == 0ull || cp.uc_start_me == 0ull || cp.uc_start_mec == 0ull) {
        CP_LOG("init_full: missing RS64 start PC (pfp=%#llx me=%#llx mec=%#llx) — refusing unhalt",
               (unsigned long long)cp.uc_start_pfp,
               (unsigned long long)cp.uc_start_me,
               (unsigned long long)cp.uc_start_mec);
        return kIOReturnNotReady;
    }

    r = cp_enable(dev, false);
    if (r != kIOReturnSuccess) return r;
    r = cp_compute_enable(dev, false);
    if (r != kIOReturnSuccess) return r;

    r = cp_program_rs64_bases(dev, cp);
    if (r != kIOReturnSuccess) return r;
    cp_configure_rs64_pcs(dev, cp);

    r = cp_set_doorbell_range(dev, cp,
                              dev.doorbell.index.kiq,
                              dev.doorbell.index.userqueue_end);
    if (r != kIOReturnSuccess) return r;

    cp.legacy_rb = legacyRb;
    if (legacyRb) {
        r = cp_program_legacy_rb0(dev, cp);
        if (r != kIOReturnSuccess) return r;
    } else {
        r = cp_gfx_mqd_init(dev, cp);
        if (r != kIOReturnSuccess) return r;
    }

    r = cp_compute_enable(dev, true);
    if (r != kIOReturnSuccess) return r;
    r = cp_enable(dev, true);
    if (r != kIOReturnSuccess) return r;

    return kIOReturnSuccess;
}

// =========================================================================
// Kernel Compute Queue (KCQ) — MEC pipe/queue mapped through MES
// =========================================================================

kern_return_t cp_compute_queue_alloc(DeviceContext &dev, GMCContext &gmc,
                                     ComputeQueue &cq, uint32_t pipe, uint32_t queue) {
    if (cq.inited) return kIOReturnSuccess;
    if (pipe >= 2u || queue >= 4u) return kIOReturnBadArgument;

    kern_return_t r = cp_alloc_gart_buf(dev, gmc, kCPRingDefaultBytes, cq.ring_mem, &cq.ring_bus, &cq.ring_cpu);
    if (r != kIOReturnSuccess) return r;
    r = cp_alloc_gart_buf(dev, gmc, kCPWBPageBytes, cq.wb_mem, &cq.wb_bus, &cq.wb_cpu);
    if (r != kIOReturnSuccess) {
        sysmem_free(cq.ring_mem);
        return r;
    }
    r = cp_alloc_gart_buf(dev, gmc, kKCQ_EopBytes, cq.eop_mem, &cq.eop_bus, nullptr);
    if (r != kIOReturnSuccess) {
        sysmem_free(cq.wb_mem);
        sysmem_free(cq.ring_mem);
        return r;
    }
    r = cp_alloc_gart_buf(dev, gmc, kGFX_MQDPageBytes, cq.mqd_mem, &cq.mqd_bus, &cq.mqd_cpu);
    if (r != kIOReturnSuccess) {
        sysmem_free(cq.eop_mem);
        sysmem_free(cq.wb_mem);
        sysmem_free(cq.ring_mem);
        return r;
    }

    // Prefer visible BAR0 VRAM for the hardware MQD; fall back to GART when unavailable.
    cq.mqd_vram     = VRAMAllocation{};
    cq.mqd_vram_off = 0u;
    cq.mqd_mc       = cq.mqd_bus;
    if (gmc.vram_alloc.is_inited()) {
        VRAMAllocation va{};
        if (gmc.vram_alloc.alloc(kGFX_MQDPageBytes, kGFX_MQDPageBytes, &va)) {
            if (va.gpu_va >= gmc.vram_start) {
                const uint64_t off = va.gpu_va - gmc.vram_start;
                if (bar0_range_ok(dev, off, kGFX_MQDPageBytes)) {
                    cq.mqd_vram     = va;
                    cq.mqd_vram_off = off;
                    cq.mqd_mc       = va.gpu_va;
                } else {
                    gmc.vram_alloc.free(va);
                }
            } else {
                gmc.vram_alloc.free(va);
            }
        }
    }
    if (cq.mqd_vram.size == 0u) {
        CP_LOG("kcq mqd: GART (VRAM unavailable)");
    }

    auto *ring = static_cast<uint32_t *>(cq.ring_cpu);
    cq.ring_size_dwords = kCPRingDefaultBytes / 4u;
    cq.ring_ptr_mask    = cq.ring_size_dwords - 1u;
    for (uint32_t i = 0; i < cq.ring_size_dwords; ++i) ring[i] = cp_p3_nop1();
    sysmem_wmb();

    auto *wb = static_cast<uint8_t *>(cq.wb_cpu);
    cq.pipe           = pipe;
    cq.queue          = queue;
    cq.rptr_cpu       = reinterpret_cast<volatile uint32_t *>(wb + kCPWBOffsetRptr);
    cq.fence_cpu      = reinterpret_cast<volatile uint64_t *>(wb + kCPWBOffsetFence);
    cq.rptr_gpu_addr  = cq.wb_bus + kCPWBOffsetRptr;
    cq.wptr_gpu_addr  = cq.wb_bus + kCPWBOffsetWptr;
    cq.fence_gpu_addr = cq.wb_bus + kCPWBOffsetFence;
    const uint32_t baseSlot = dev.doorbell.index.mec_ring0 ? dev.doorbell.index.mec_ring0 : 0x03u;
    cq.doorbell_index = (baseSlot + pipe * 4u + queue) << 1;
    cq.wptr           = 0;
    cq.fence_counter  = 0;
    cq.inited         = true;
    cq.mapped         = false;
    return kIOReturnSuccess;
}

void cp_compute_queue_release(GMCContext &gmc, ComputeQueue &cq) {
    if (cq.mqd_vram.size != 0u) {
        gmc.vram_alloc.free(cq.mqd_vram);
        cq.mqd_vram = VRAMAllocation{};
    }
    sysmem_free(cq.mqd_mem);
    sysmem_free(cq.eop_mem);
    sysmem_free(cq.wb_mem);
    sysmem_free(cq.ring_mem);
    cq = ComputeQueue{};
}

kern_return_t cp_compute_mqd_init(const DeviceContext &dev, ComputeQueue &cq) {
    if (!cq.inited || !cq.mqd_cpu || cq.mqd_mc == 0u || cq.ring_bus == 0u) return kIOReturnNotReady;

    const uint64_t mqdAddr  = cq.mqd_mc;
    const uint32_t mqdLo    = static_cast<uint32_t>(mqdAddr) & 0xfffffffcu;
    const uint32_t mqdHi    = static_cast<uint32_t>(mqdAddr >> 32);
    const uint64_t hqdAddr  = cq.ring_bus >> 8;
    const uint32_t pqLo     = static_cast<uint32_t>(hqdAddr);
    const uint32_t pqHi     = static_cast<uint32_t>(hqdAddr >> 32);
    const uint32_t rptrLo   = static_cast<uint32_t>(cq.rptr_gpu_addr) & 0xfffffffcu;
    const uint32_t rptrHi   = static_cast<uint32_t>(cq.rptr_gpu_addr >> 32) & 0xffffu;
    const uint32_t wptrLo   = static_cast<uint32_t>(cq.wptr_gpu_addr) & 0xfffffff8u;
    const uint32_t wptrHi   = static_cast<uint32_t>(cq.wptr_gpu_addr >> 32) & 0xffffu;

    uint32_t pqCtrl = kCP_HQD_PQ_CONTROL_DEFAULT;
    pqCtrl = REG_SET_FIELD(pqCtrl, CP_HQD_PQ_CONTROL, QUEUE_SIZE,
                           order_base_2_u32(cq.ring_size_dwords) - 1u);
    pqCtrl = REG_SET_FIELD(pqCtrl, CP_HQD_PQ_CONTROL, RPTR_BLOCK_SIZE,
                           order_base_2_u32(4096u / 4u) - 1u);
    pqCtrl = REG_SET_FIELD(pqCtrl, CP_HQD_PQ_CONTROL, UNORD_DISPATCH, 1);
    pqCtrl = REG_SET_FIELD(pqCtrl, CP_HQD_PQ_CONTROL, TUNNEL_DISPATCH, 0);
    pqCtrl = REG_SET_FIELD(pqCtrl, CP_HQD_PQ_CONTROL, PRIV_STATE, 1);
    pqCtrl = REG_SET_FIELD(pqCtrl, CP_HQD_PQ_CONTROL, KMD_QUEUE, 1);
    pqCtrl = REG_SET_FIELD(pqCtrl, CP_HQD_PQ_CONTROL, NO_UPDATE_RPTR, 0);

    uint32_t dbCtrl = 0;
    dbCtrl = REG_SET_FIELD(dbCtrl, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_OFFSET, cq.doorbell_index);
    dbCtrl = REG_SET_FIELD(dbCtrl, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_EN, 1);

    uint32_t persist = kCP_HQD_PERSISTENT_STATE_DEFAULT;
    persist = REG_SET_FIELD(persist, CP_HQD_PERSISTENT_STATE, PRELOAD_SIZE, 0x55);

    uint32_t mqdCtrl = kCP_MQD_CONTROL_DEFAULT;
    mqdCtrl = REG_SET_FIELD(mqdCtrl, CP_MQD_CONTROL, VMID, 0);

    const uint64_t eopAddr = cq.eop_bus >> 8;
    uint32_t eopCtrl = kCP_HQD_EOP_CONTROL_DEFAULT;
    eopCtrl = (eopCtrl & ~0x3fu) | ((order_base_2_u32(kKCQ_EopBytes / 4u) - 1u) & 0x3fu);

    auto *mqd = static_cast<uint32_t *>(cq.mqd_cpu);
    memset(mqd, 0, kGFX_MQDPageBytes);
    mqd[ComputeMqdOff::header]                         = 0xC0310800u;
    mqd[ComputeMqdOff::compute_pipelinestat_enable]    = 1u;
    mqd[ComputeMqdOff::compute_static_thread_mgmt_se0] = 0xffffffffu;
    mqd[ComputeMqdOff::compute_static_thread_mgmt_se1] = 0xffffffffu;
    mqd[ComputeMqdOff::compute_static_thread_mgmt_se2] = 0xffffffffu;
    mqd[ComputeMqdOff::compute_static_thread_mgmt_se3] = 0xffffffffu;
    mqd[ComputeMqdOff::compute_misc_reserved]          = 7u;
    mqd[ComputeMqdOff::cp_hqd_ib_control]              = 0x00300000u;
    mqd[ComputeMqdOff::cp_mqd_base_addr_lo]            = mqdLo;
    mqd[ComputeMqdOff::cp_mqd_base_addr_hi]            = mqdHi;
    // MES activates mapped compute queues via ADD_QUEUE; MQD leaves cp_hqd_active cleared.
    mqd[ComputeMqdOff::cp_hqd_active]                  = 0u;
    mqd[ComputeMqdOff::cp_hqd_vmid]                    = 0u;
    mqd[ComputeMqdOff::cp_hqd_persistent_state]        = persist;
    // QUANTUM_EN=1 (bit 0) | QUANTUM_SCALE=1 (bit 4) | QUANTUM_DURATION=1 (bit 8).
    mqd[ComputeMqdOff::cp_hqd_quantum]                 = 0x00000111u;
    mqd[ComputeMqdOff::cp_hqd_pq_base_lo]              = pqLo;
    mqd[ComputeMqdOff::cp_hqd_pq_base_hi]              = pqHi;
    mqd[ComputeMqdOff::cp_hqd_pq_rptr_report_addr_lo]  = rptrLo;
    mqd[ComputeMqdOff::cp_hqd_pq_rptr_report_addr_hi]  = rptrHi;
    mqd[ComputeMqdOff::cp_hqd_pq_wptr_poll_addr_lo]    = wptrLo;
    mqd[ComputeMqdOff::cp_hqd_pq_wptr_poll_addr_hi]    = wptrHi;
    mqd[ComputeMqdOff::cp_hqd_pq_doorbell_control]     = dbCtrl;
    mqd[ComputeMqdOff::cp_hqd_pq_control]              = pqCtrl;
    mqd[ComputeMqdOff::cp_mqd_control]                 = mqdCtrl;
    mqd[ComputeMqdOff::cp_hqd_eop_base_addr_lo]        = static_cast<uint32_t>(eopAddr);
    mqd[ComputeMqdOff::cp_hqd_eop_base_addr_hi]        = static_cast<uint32_t>(eopAddr >> 32);
    mqd[ComputeMqdOff::cp_hqd_eop_control]             = eopCtrl;
    mqd[ComputeMqdOff::cp_hqd_pq_wptr_lo]              = 0u;
    mqd[ComputeMqdOff::cp_hqd_pq_wptr_hi]              = 0u;
    mqd[ComputeMqdOff::reserved_184]                   = 1u << 15;
    sysmem_wmb();
    amdgpu_hdp_flush(dev);
    return kIOReturnSuccess;
}

kern_return_t cp_compute_mqd_publish(const DeviceContext &dev, const ComputeQueue &cq) {
    if (!cq.inited || !cq.mqd_cpu) return kIOReturnNotReady;
    if (cq.mqd_vram.size == 0u) return kIOReturnSuccess;
    if (!bar0_range_ok(dev, cq.mqd_vram_off, kGFX_MQDPageBytes)) return kIOReturnBadArgument;
    bar0_memcpy_to_vram(dev, cq.mqd_vram_off, cq.mqd_cpu, kGFX_MQDPageBytes);
    amdgpu_hdp_flush(dev);
    return kIOReturnSuccess;
}

kern_return_t cp_compute_queue_map_mes(const DeviceContext &dev, ComputeQueue &cq, MESContext &mes,
                                       bool callerHoldsGfxOff) {
    if (!cq.inited || cq.mqd_mc == 0u) return kIOReturnNotReady;
    if (!mes.pipe[0].inited || !mes.pipe[0].enabled) return kIOReturnNotReady;

    MESAddQueueInput in{};
    in.mqd_addr        = cq.mqd_mc;
    in.wptr_addr       = cq.wptr_gpu_addr;
    in.doorbell_offset = cq.doorbell_index;
    in.queue_type      = kMESQueueType_COMPUTE;
    in.pipe_id         = cq.pipe;
    in.queue_id        = cq.queue;
    in.flags           = kAddQueueFlag_map_legacy_kq;

    const kern_return_t r = mes_add_hw_queue(dev, mes, in, callerHoldsGfxOff);
    if (r == kIOReturnSuccess) cq.mapped = true;
    return r;
}

kern_return_t cp_compute_queue_test(const DeviceContext &dev, ComputeQueue &cq, uint64_t timeout_us) {
    if (!cq.inited || !cq.mapped || !cq.ring_cpu || !cq.wb_cpu || !cq.fence_cpu) return kIOReturnNotReady;
    if (dev.bar2 == nullptr) return kIOReturnNotReady;
    const uint64_t dbOff = static_cast<uint64_t>(cq.doorbell_index) * kCPDoorbellStride;
    if (dbOff > dev.bar2Size || 8ull > dev.bar2Size - dbOff) return kIOReturnBadArgument;

    uint32_t pkt[10];
    const uint32_t fence = ++cq.fence_counter;
    const uint32_t n = pm4_build_fence(pkt, cq.fence_gpu_addr, fence,
                                       /*write64=*/true, /*interrupt=*/false);
    auto *ring = static_cast<uint32_t *>(cq.ring_cpu);
    for (uint32_t i = 0; i < n; ++i) {
        ring[cq.wptr & cq.ring_ptr_mask] = pkt[i];
        ++cq.wptr;
    }
    while ((cq.wptr & 7ull) != 0ull) {
        ring[cq.wptr & cq.ring_ptr_mask] = cp_p3_nop1();
        ++cq.wptr;
    }
    const uint64_t wptr64 = cq.wptr;
    *reinterpret_cast<volatile uint64_t *>(static_cast<uint8_t *>(cq.wb_cpu) + kCPWBOffsetWptr) = wptr64;
    sysmem_wmb();
    amdgpu_hdp_flush(dev);
    WDOORBELL64(dev, dbOff, wptr64);
    (void)RDOORBELL32(dev, dbOff);

    uint64_t elapsed = 0;
    while (true) {
        sysmem_rmb();
        if (static_cast<uint32_t>(*cq.fence_cpu & 0xFFFFFFFFull) >= fence) {
            return kIOReturnSuccess;
        }
        if (elapsed >= timeout_us) break;
        if (elapsed < 2000u) { IODelay(20); elapsed += 20u; }
        else                 { IOSleep(1);  elapsed += 1000u; }
    }
    return kIOReturnTimeout;
}

} // namespace amdgpu
