// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu MIT base)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/amdgpu_rlc.h) with Garnet GFX12 clock-gating helper.

#pragma once

#include <stdint.h>

#include "amdgpu_ip.h"
#include "amdgpu_regs.h"
#include "amdgpu_vram.h"
#include "garnet_power_policy_pure.h"

namespace amdgpu {

struct GMCContext;

// GC v12.0 RLC register offsets (gc_12_0_0_offset.h).
namespace GCRegs {
    constexpr uint32_t CP_STAT                  = 0x0F40u; // GC BASE_IDX 0
    constexpr uint32_t RLC_SAFE_MODE            = 0x0980u; // GC BASE_IDX 1
    constexpr uint32_t RLC_CSIB_ADDR_LO         = 0x0987u; // GC BASE_IDX 1
    constexpr uint32_t RLC_CSIB_ADDR_HI         = 0x0988u; // GC BASE_IDX 1
    constexpr uint32_t RLC_CSIB_LENGTH          = 0x0989u; // GC BASE_IDX 1
    constexpr uint32_t RLC_CGTT_MGCG_OVERRIDE   = 0x4C48u; // GC BASE_IDX 1
    constexpr uint32_t RLC_CGCG_CGLS_CTRL       = 0x4C49u; // GC BASE_IDX 1
    constexpr uint32_t RLC_SRM_CNTL             = 0x4C80u; // GC BASE_IDX 1
    constexpr uint32_t RLC_CGCG_CGLS_CTRL_3D    = 0x4CC5u; // GC BASE_IDX 1
    constexpr uint32_t RLC_RLCS_BOOTLOAD_STATUS = 0x4E7Cu; // GC BASE_IDX 1
}

constexpr uint32_t kRLC_RLCS_BOOTLOAD_STATUS__BOOTLOAD_COMPLETE_MASK = 0x80000000u;
constexpr uint32_t RLC_SRM_CNTL__SRM_ENABLE_MASK                     = 0x00000001u;
constexpr uint32_t RLC_SRM_CNTL__AUTO_INCR_ADDR_MASK                 = 0x00000002u;

enum CSSectionId : uint32_t {
    kCSSection_NONE    = 0u,
    kCSSection_CONTEXT = 1u,
};

struct CSExtentDef {
    const uint32_t *extent;
    uint32_t        reg_index;
    uint32_t        reg_count;
};

struct CSSectionDef {
    const CSExtentDef *section;
    CSSectionId        id;
};

struct RLCContext {
    bool           inited               = false;
    bool           microcode_loaded     = false;
    bool           bootload_complete    = false;
    bool           csb_populated        = false;
    bool           csib_programmed      = false;
    bool           srm_enabled          = false;
    VRAMAllocation clear_state {};
    uint64_t       csb_vram_byte_offset = 0;
    uint32_t       clear_state_dwords   = 0;
};

static inline bool rlc_safe_mode(const DeviceContext &dev, bool enter) {
    const uint32_t reg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, 1, GCRegs::RLC_SAFE_MODE);
    WREG32(dev, reg, enter ? rdna4pwr::kRlcSafeModeEnterVal : rdna4pwr::kRlcSafeModeExitVal);
    if (!enter) return true;
    uint32_t val = 0u;
    return poll_reg_adaptive(dev, reg, rdna4pwr::kRlcSafeModeCmdMask, 0u, 100000u, &val);
}

kern_return_t rlc_alloc_csb(GMCContext &gmc, RLCContext &rlc);
kern_return_t rlc_wait_for_autoload_complete(const DeviceContext &dev, RLCContext &rlc);
kern_return_t rlc_setup_csb_buffer(const DeviceContext &dev, GMCContext &gmc, RLCContext &rlc);
kern_return_t rlc_enable_srm(const DeviceContext &dev, RLCContext &rlc);
kern_return_t rlc_init_full(const DeviceContext &dev, GMCContext &gmc, RLCContext &rlc);
kern_return_t rlc_set_clock_gating(const DeviceContext &dev, bool enable, bool includeSdma1 = true,
                                   bool callerOwnsGfxOff = false);

} // namespace amdgpu
