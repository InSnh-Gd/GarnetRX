// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu MIT base)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/rlc_v12_0.cpp) with Garnet GFX12 CGCG/CGLS/MGCG/FGCG clock gating.

#include "amdgpu_rlc.h"

#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOReturn.h>
#include <kern/clock.h>

#include "amdgpu_gmc.h"
#include "amdgpu_log.h"
#include "amdgpu_smu.h"
#include "garnet_power_policy_pure.h"

namespace amdgpu {

namespace {

const uint32_t kGfx12_SECT_CONTEXT_def_1[34] = {};
const uint32_t kGfx12_SECT_CONTEXT_def_2[2]  = {};
const uint32_t kGfx12_SECT_CONTEXT_def_3[1]  = {};
const uint32_t kGfx12_SECT_CONTEXT_def_4[6]  = {};
const uint32_t kGfx12_SECT_CONTEXT_def_5[11] = {};
const uint32_t kGfx12_SECT_CONTEXT_def_6[8]  = {};

const CSExtentDef kGfx12_SECT_CONTEXT_defs[] = {
    { kGfx12_SECT_CONTEXT_def_1, 0x0000A03Eu, 34u },
    { kGfx12_SECT_CONTEXT_def_2, 0x0000A0CCu,  2u },
    { kGfx12_SECT_CONTEXT_def_3, 0x0000A0D8u,  1u },
    { kGfx12_SECT_CONTEXT_def_4, 0x0000A0DBu,  6u },
    { kGfx12_SECT_CONTEXT_def_5, 0x0000A2E5u, 11u },
    { kGfx12_SECT_CONTEXT_def_6, 0x0000A3C0u,  8u },
    { nullptr,                   0u,           0u },
};

const CSSectionDef kGfx12_cs_data[] = {
    { kGfx12_SECT_CONTEXT_defs, kCSSection_CONTEXT },
    { nullptr,                  kCSSection_NONE    },
};

uint64_t rlc_now_us() {
    uint64_t t = 0ull, ns = 0ull;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns / 1000ull;
}

uint32_t rlc_get_csb_size(const CSSectionDef *csData) {
    uint32_t count = 1u;
    for (const CSSectionDef *sect = csData; sect->section != nullptr; ++sect) {
        if (sect->id != kCSSection_CONTEXT) return 0u;
        for (const CSExtentDef *ext = sect->section; ext->extent != nullptr; ++ext) {
            count += 2u + ext->reg_count;
        }
    }
    return count;
}

void rlc_get_csb_buffer(const CSSectionDef *csData, uint32_t *buffer) {
    if (!csData || !buffer) return;
    uint32_t count = 1u;
    uint32_t clusters = 0u;
    for (const CSSectionDef *sect = csData; sect->section != nullptr; ++sect) {
        if (sect->id != kCSSection_CONTEXT) continue;
        for (const CSExtentDef *ext = sect->section; ext->extent != nullptr; ++ext) {
            clusters++;
            buffer[count++] = ext->reg_count;
            buffer[count++] = ext->reg_index;
            for (uint32_t i = 0u; i < ext->reg_count; ++i) {
                buffer[count++] = ext->extent[i];
            }
        }
    }
    buffer[0] = clusters;
}

} // namespace

kern_return_t
rlc_alloc_csb(GMCContext &gmc, RLCContext &rlc)
{
    if (rlc.inited && rlc.clear_state.gpu_va != 0ull) return kIOReturnSuccess;
    if (!gmc.vram_alloc.is_inited()) return kIOReturnNotReady;

    const uint32_t dwords = rlc_get_csb_size(kGfx12_cs_data);
    if (dwords == 0u) return kIOReturnInternalError;
    rlc.clear_state_dwords = dwords;

    const uint64_t bytes = ((static_cast<uint64_t>(dwords) * 4ull) + 4095ull) & ~4095ull;
    if (!gmc.vram_alloc.alloc(bytes, 4096u, &rlc.clear_state)) {
        RLC_LOG("CSB alloc failed (need %llu B, free=%llu B)",
                (unsigned long long)bytes, (unsigned long long)gmc.vram_alloc.bytes_free());
        return kIOReturnNoMemory;
    }
    if (rlc.clear_state.gpu_va < gmc.vram_start) {
        gmc.vram_alloc.free(rlc.clear_state);
        rlc.clear_state = {};
        return kIOReturnBadArgument;
    }
    rlc.csb_vram_byte_offset = rlc.clear_state.gpu_va - gmc.vram_start;
    rlc.inited = true;
    return kIOReturnSuccess;
}

kern_return_t
rlc_wait_for_autoload_complete(const DeviceContext &dev, RLCContext &rlc)
{
    if (!dev.ip.isResolved(IPBlock::GC, 0) || !dev.ip.isResolved(IPBlock::GC, 1)) {
        return kIOReturnNotReady;
    }
    if (pcie_link_lost(dev)) return kIOReturnNotAttached;

    const uint32_t cpStatReg   = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, 0, GCRegs::CP_STAT);
    const uint32_t bootloadReg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, 1, GCRegs::RLC_RLCS_BOOTLOAD_STATUS);

    constexpr uint64_t kBudgetUs = 10000000ull; // 10 s cold-boot bound
    const uint64_t t0 = rlc_now_us();
    uint32_t cpStat = 0xFFFFFFFFu;
    uint32_t bs     = 0u;
    uint64_t elapsed = 0ull;

    while (elapsed < kBudgetUs) {
        cpStat = RREG32(dev, cpStatReg);
        bs     = RREG32(dev, bootloadReg);
        if (pcie_check_mmio_val(dev, cpStatReg, cpStat) ||
            pcie_check_mmio_val(dev, bootloadReg, bs) ||
            cpStat == 0xFFFFFFFFu || bs == 0xFFFFFFFFu) {
            return kIOReturnNotAttached;
        }
        if (cpStat == 0u && (bs & kRLC_RLCS_BOOTLOAD_STATUS__BOOTLOAD_COMPLETE_MASK) != 0u) {
            rlc.bootload_complete = true;
            RLC_LOG("RLC autoload complete (cp_stat=%#x bootload=%#x after %llu us)",
                    cpStat, bs, (unsigned long long)(rlc_now_us() - t0));
            return kIOReturnSuccess;
        }
        IOSleep(1);
        elapsed = rlc_now_us() - t0;
    }

    RLC_LOG("RLC autoload timeout (cp_stat=%#x bootload=%#x)", cpStat, bs);
    return kIOReturnTimeout;
}

kern_return_t
rlc_setup_csb_buffer(const DeviceContext &dev, GMCContext &gmc, RLCContext &rlc)
{
    (void)gmc;
    if (!rlc.inited || rlc.clear_state.gpu_va == 0ull || !dev.ip.isResolved(IPBlock::GC, 1)) {
        return kIOReturnNotReady;
    }

    if (!rlc.csb_populated) {
        /* Keep staging buffer well below macOS 4 KiB kernel stack probe (___chkstk_darwin). */
        constexpr uint32_t kMaxCsbDwords = 256u;
        if (rlc.clear_state_dwords > kMaxCsbDwords) return kIOReturnNoMemory;
        uint32_t cpu[kMaxCsbDwords];
        memset(cpu, 0, sizeof(cpu));
        rlc_get_csb_buffer(kGfx12_cs_data, cpu);
        const uint64_t csbBytes = static_cast<uint64_t>(rlc.clear_state_dwords) * 4ull;
        if (!bar0_range_ok(dev, rlc.csb_vram_byte_offset, csbBytes)) {
            return kIOReturnBadArgument;
        }
        bar0_memcpy_to_vram(dev, rlc.csb_vram_byte_offset, cpu, csbBytes);
        amdgpu_hdp_flush(dev);
        rlc.csb_populated = true;
    }

    const uint64_t va = rlc.clear_state.gpu_va;
    WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, 1, GCRegs::RLC_CSIB_ADDR_HI),
           static_cast<uint32_t>(va >> 32));
    WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, 1, GCRegs::RLC_CSIB_ADDR_LO),
           static_cast<uint32_t>(va & 0xFFFFFFFCULL));
    WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, 1, GCRegs::RLC_CSIB_LENGTH),
           rlc.clear_state_dwords);
    rlc.csib_programmed = true;
    return kIOReturnSuccess;
}

kern_return_t
rlc_enable_srm(const DeviceContext &dev, RLCContext &rlc)
{
    if (!dev.ip.isResolved(IPBlock::GC, 1)) return kIOReturnNotReady;
    const uint32_t reg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, 1, GCRegs::RLC_SRM_CNTL);
    uint32_t tmp = RREG32(dev, reg);
    tmp |= RLC_SRM_CNTL__AUTO_INCR_ADDR_MASK | RLC_SRM_CNTL__SRM_ENABLE_MASK;
    WREG32(dev, reg, tmp);
    rlc.srm_enabled = true;
    return kIOReturnSuccess;
}

kern_return_t
rlc_init_full(const DeviceContext &dev, GMCContext &gmc, RLCContext &rlc)
{
    if (!rlc.microcode_loaded) {
        RLC_LOG("init_full: RLC microcode not staged — refusing register writes");
        return kIOReturnNotReady;
    }

    kern_return_t r = rlc.bootload_complete
        ? kIOReturnSuccess
        : rlc_wait_for_autoload_complete(dev, rlc);
    if (r != kIOReturnSuccess) return r;

    r = rlc_alloc_csb(gmc, rlc);
    if (r != kIOReturnSuccess) return r;

    r = rlc_setup_csb_buffer(dev, gmc, rlc);
    if (r != kIOReturnSuccess) return r;

    return rlc_enable_srm(dev, rlc);
}

kern_return_t
rlc_set_clock_gating(const DeviceContext &dev, bool enable, bool includeSdma1,
                     bool callerOwnsGfxOff)
{
    if (!dev.ip.isResolved(IPBlock::GC, 0) || !dev.ip.isResolved(IPBlock::GC, 1)) {
        return kIOReturnNotReady;
    }

    ScopedGfxOffGuard gfxGuard(dev, !callerOwnsGfxOff);
    if (!gfxGuard.ok()) return gfxGuard.status();
    if (callerOwnsGfxOff && !dev.gfxoffHwAwakeForTeardown()) return kIOReturnNotReady;

    if (!rlc_safe_mode(dev, true)) {
        RLC_LOG("clock_gating: failed to enter RLC safe mode");
        return kIOReturnTimeout;
    }

    const uint32_t cgttReg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, 1, GCRegs::RLC_CGTT_MGCG_OVERRIDE);
    const uint32_t cgcgReg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, 1, GCRegs::RLC_CGCG_CGLS_CTRL);
    const uint32_t cgcg3d  = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, 1, GCRegs::RLC_CGCG_CGLS_CTRL_3D);
    const uint32_t pollReg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, 0, 0x0F62u); // CP_RB_WPTR_POLL_CNTL
    const uint32_t intReg  = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, 0, 0x1DE9u); // CP_INT_CNTL
    const uint32_t intR0   = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, 0, 0x1E0Au); // CP_INT_CNTL_RING0
    // SDMA0/1_RLC_CGCG_CTRL live in GC BASE_IDX 0 (gc_12_0_0_offset.h).
    const uint32_t sdma0Reg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, 0, 0x0055u);
    const uint32_t sdma1Reg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, 0, 0x0655u);

    auto write_if_changed = [&](uint32_t reg, uint32_t next, uint32_t prev) {
        if (next != prev) WREG32(dev, reg, next);
    };

    const uint32_t preMgcg   = RREG32(dev, cgttReg);
    const uint32_t preCgcg   = RREG32(dev, cgcgReg);
    const uint32_t preCgcg3d = RREG32(dev, cgcg3d);
    write_if_changed(cgttReg, rdna4pwr::gfx12_cgtt_mgcg_override(preMgcg, enable), preMgcg);
    write_if_changed(cgcgReg, rdna4pwr::gfx12_cgcg_cgls_ctrl(preCgcg, enable), preCgcg);
    write_if_changed(cgcg3d,  rdna4pwr::gfx12_cgcg_cgls_ctrl(preCgcg3d, enable), preCgcg3d);

    // Match Linux gfx_v12_0.c: CP_RB_WPTR_POLL_CNTL, CP_INT_CNTL, and SDMA*_RLC_CGCG_CTRL
    // are programmed on enable only (never cleared on disable).
    if (enable) {
        const uint32_t prePoll = RREG32(dev, pollReg);
        write_if_changed(pollReg, rdna4pwr::gfx12_cp_rb_wptr_poll_cntl(prePoll), prePoll);

        const uint32_t preInt = RREG32(dev, intReg);
        write_if_changed(intReg, rdna4pwr::gfx12_cp_int_cntl_idle(preInt, true), preInt);

        const uint32_t preSdma0 = RREG32(dev, sdma0Reg);
        write_if_changed(sdma0Reg, rdna4pwr::gfx12_sdma_rlc_cgcg_ctrl(preSdma0, true), preSdma0);
        if (includeSdma1) {
            const uint32_t preSdma1 = RREG32(dev, sdma1Reg);
            write_if_changed(sdma1Reg, rdna4pwr::gfx12_sdma_rlc_cgcg_ctrl(preSdma1, true), preSdma1);
        }
    }

    const uint32_t preR0 = RREG32(dev, intR0);
    write_if_changed(intR0, rdna4pwr::gfx12_cp_int_cntl_idle(preR0, enable), preR0);

    (void)rlc_safe_mode(dev, false);
    RLC_LOG("clock_gating: %s (sdma1=%u)", enable ? "enabled" : "disabled", includeSdma1 ? 1u : 0u);
    return kIOReturnSuccess;
}

} // namespace amdgpu
