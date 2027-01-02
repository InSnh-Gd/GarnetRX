// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu MIT base)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/gfx_v12_0.cpp) with Garnet Linux v6.17 GC 12.0.0/12.0.1 golden
// settings, NBIF 6.3.1 strap revision detection, and multi-SKU fallback geometry.

#include "amdgpu_gfx.h"

#include <string.h>
#include <IOKit/IOReturn.h>

#include "amdgpu_asic.h"
#include "amdgpu_field_defs.h"
#include "amdgpu_log.h"
#include "garnet_latch_pure.h"
#include "sq_trap_pure.h"

#ifdef KERNEL
#include <pexpert/pexpert.h>
#endif

namespace amdgpu {

namespace {

inline uint32_t gfx_hweight32(uint32_t v) {
    uint32_t c = 0u;
    while (v != 0u) {
        c += v & 1u;
        v >>= 1;
    }
    return c;
}

inline uint32_t gfx_create_bitmask(uint32_t width) {
    if (width == 0u) return 0u;
    if (width >= 32u) return 0xFFFFFFFFu;
    return (1u << width) - 1u;
}

inline bool gfx_reg_in_bar5(const DeviceContext &dev, uint32_t regDword) {
    if (!dev.rmmio) return false;
    return static_cast<uint64_t>(regDword) * 4ull + 4ull <= dev.rmmioSize;
}

void gfx_select_se_sh(const DeviceContext &dev, uint32_t seNum,
                      uint32_t shNum, uint32_t instance) {
    uint32_t data = 0u;
    if (instance == 0xFFFFFFFFu) {
        data |= GRBM_GFX_INDEX__INSTANCE_BROADCAST_WRITES_MASK;
    } else {
        data |= (instance << GRBM_GFX_INDEX__INSTANCE_INDEX__SHIFT) &
                GRBM_GFX_INDEX__INSTANCE_INDEX_MASK;
    }
    if (seNum == 0xFFFFFFFFu) {
        data |= GRBM_GFX_INDEX__SE_BROADCAST_WRITES_MASK;
    } else {
        data |= (seNum << GRBM_GFX_INDEX__SE_INDEX__SHIFT) &
                GRBM_GFX_INDEX__SE_INDEX_MASK;
    }
    if (shNum == 0xFFFFFFFFu) {
        data |= GRBM_GFX_INDEX__SA_BROADCAST_WRITES_MASK;
    } else {
        data |= (shNum << GRBM_GFX_INDEX__SA_INDEX__SHIFT) &
                GRBM_GFX_INDEX__SA_INDEX_MASK;
    }
    WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::GRBM_GFX_INDEX,
                                      GFXRegs::GRBM_GFX_INDEX), data);
}

void gfx_select_me_pipe_q(const DeviceContext &dev, uint32_t me,
                          uint32_t pipe, uint32_t queue, uint32_t vmid) {
    uint32_t v = 0u;
    v |= (pipe  << GRBM_GFX_CNTL__PIPEID__SHIFT)  & GRBM_GFX_CNTL__PIPEID_MASK;
    v |= (me    << GRBM_GFX_CNTL__MEID__SHIFT)    & GRBM_GFX_CNTL__MEID_MASK;
    v |= (vmid  << GRBM_GFX_CNTL__VMID__SHIFT)    & GRBM_GFX_CNTL__VMID_MASK;
    v |= (queue << GRBM_GFX_CNTL__QUEUEID__SHIFT) & GRBM_GFX_CNTL__QUEUEID_MASK;
    WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::GRBM_GFX_CNTL,
                                      GFXRegs::GRBM_GFX_CNTL), v);
}

uint32_t gfx_get_sa_active_bitmap(const DeviceContext &dev, const GFXConfig &cfg) {
    uint32_t data = RREG32(dev, SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::GRBM_CC_GC_SA_UNIT_DISABLE,
        GFXRegs::GRBM_CC_GC_SA_UNIT_DISABLE));
    data |= RREG32(dev, SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::GRBM_GC_USER_SA_UNIT_DISABLE,
        GFXRegs::GRBM_GC_USER_SA_UNIT_DISABLE));
    data = (data & GRBM_CC_GC_SA_UNIT_DISABLE__SA_DISABLE_MASK) >>
           GRBM_CC_GC_SA_UNIT_DISABLE__SA_DISABLE__SHIFT;
    return (~data) & gfx_create_bitmask(cfg.max_shader_engines * cfg.max_sh_per_se);
}

uint32_t gfx_get_rb_active_bitmap(const DeviceContext &dev, const GFXConfig &cfg) {
    uint32_t data = RREG32(dev, SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::CC_RB_BACKEND_DISABLE,
        GFXRegs::CC_RB_BACKEND_DISABLE));
    data |= RREG32(dev, SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::GC_USER_RB_BACKEND_DISABLE,
        GFXRegs::GC_USER_RB_BACKEND_DISABLE));
    data = (data & CC_RB_BACKEND_DISABLE__BACKEND_DISABLE_MASK) >>
           CC_RB_BACKEND_DISABLE__BACKEND_DISABLE__SHIFT;
    return (~data) & gfx_create_bitmask(cfg.max_backends_per_se * cfg.max_shader_engines);
}

uint32_t gfx_get_wgp_active_bitmap_per_sh(const DeviceContext &dev, const GFXConfig &cfg) {
    uint32_t data = RREG32(dev, SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::CC_GC_SHADER_ARRAY_CONFIG,
        GFXRegs::CC_GC_SHADER_ARRAY_CONFIG));
    data |= RREG32(dev, SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::GC_USER_SHADER_ARRAY_CONFIG,
        GFXRegs::GC_USER_SHADER_ARRAY_CONFIG));
    data = (data & CC_GC_SHADER_ARRAY_CONFIG__INACTIVE_WGPS_MASK) >>
           CC_GC_SHADER_ARRAY_CONFIG__INACTIVE_WGPS__SHIFT;
    return (~data) & gfx_create_bitmask(cfg.max_cu_per_sh >> 1);
}

uint32_t gfx_get_cu_active_bitmap_per_sh(const DeviceContext &dev, const GFXConfig &cfg) {
    const uint32_t wgpBitmap = gfx_get_wgp_active_bitmap_per_sh(dev, cfg);
    uint32_t cuBitmap = 0u;
    for (uint32_t w = 0u; w < 16u; ++w) {
        if ((wgpBitmap & (1u << w)) != 0u) {
            cuBitmap |= (3u << (2u * w));
        }
    }
    return cuBitmap;
}

struct GoldenReg {
    int      baseIdx;
    uint32_t offset;
    uint32_t mask;
    uint32_t value;
};

// Linux v6.17 gfx_v12_0.c golden_settings_gc_12_0 + golden_settings_gc_12_0_rev0.
constexpr GoldenReg kGoldenCommon[] = {
    { GFXRegBaseIdx::DB_MEM_CONFIG,   GFXRegs::DB_MEM_CONFIG,   0x00008000u, 0x00008000u },
};

constexpr GoldenReg kGoldenRev0[] = {
    { GFXRegBaseIdx::DB_MEM_CONFIG,   GFXRegs::DB_MEM_CONFIG,   0x0000000Fu, 0x0000000Fu },
    { GFXRegBaseIdx::CB_HW_CONTROL_1, GFXRegs::CB_HW_CONTROL_1, 0x03000000u, 0x03000000u },
    { GFXRegBaseIdx::GL2C_CTRL5,      GFXRegs::GL2C_CTRL5,      0x00000070u, 0x00000020u },
};

// NBIF 6.3.1 RCC_DEV0_EPF0_STRAP0 (NBIO BASE_IDX 2, dword offset 0x001C),
// STRAP_ATI_REV_ID_DEV0_F0 in bits [27:24].
constexpr uint32_t kNbifStrap0Offset = 0x001Cu;
constexpr uint32_t kStrapRevShift    = 24u;
constexpr uint32_t kStrapRevMask     = 0x0Fu;

kern_return_t gfx_apply_golden_settings(const DeviceContext &dev) {
    const IPVersion gcVer = dev.ip.getVersion(IPBlock::GC);
    const bool isRdna4Gc = (gcVer.major == 12u && gcVer.minor == 0u &&
                            (gcVer.rev == 0u || gcVer.rev == 1u));
    if (!isRdna4Gc) {
        return kIOReturnSuccess;
    }

    // Preflight all mappings, IP bases, NBIO version, strap read, and live GC probe
    // before issuing a single register write.
    if (!dev.rmmio) return kIOReturnNotReady;
    if (!dev.ip.isResolved(IPBlock::GC, 0) || !dev.ip.isResolved(IPBlock::GC, 1)) {
        return kIOReturnNotReady;
    }
    if (!dev.ip.isResolved(IPBlock::NBIO, 2)) {
        return kIOReturnNotReady;
    }

    const IPVersion nbioVer = dev.ip.getVersion(IPBlock::NBIO);
    if (nbioVer.major != 6u || nbioVer.minor != 3u || nbioVer.rev != 1u) {
        return kIOReturnUnsupported;
    }

    for (const GoldenReg &g : kGoldenCommon) {
        const uint32_t reg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, g.baseIdx, g.offset);
        if (!gfx_reg_in_bar5(dev, reg)) return kIOReturnNotReady;
    }
    for (const GoldenReg &g : kGoldenRev0) {
        const uint32_t reg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, g.baseIdx, g.offset);
        if (!gfx_reg_in_bar5(dev, reg)) return kIOReturnNotReady;
    }

    const uint32_t probeReg = SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::GRBM_GFX_INDEX, GFXRegs::GRBM_GFX_INDEX);
    if (!gfx_reg_in_bar5(dev, probeReg)) return kIOReturnNotReady;
    if (RREG32(dev, probeReg) == 0xFFFFFFFFu) {
        return kIOReturnNoDevice;
    }

    const uint32_t nbioSeg2 = dev.ip.getBase(IPBlock::NBIO, 2);
    const uint32_t strapReg = nbioSeg2 + kNbifStrap0Offset;
    const uint32_t strap = gfx_reg_in_bar5(dev, strapReg)
        ? RREG32(dev, strapReg)
        : SMN_RREG32(dev, strapReg);
    if (strap == 0xFFFFFFFFu) {
        return kIOReturnNoDevice;
    }

    const uint32_t revId = (strap >> kStrapRevShift) & kStrapRevMask;
    auto writeSeq = [&](const GoldenReg *seq, size_t count) {
        for (size_t i = 0u; i < count; ++i) {
            const uint32_t reg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, seq[i].baseIdx, seq[i].offset);
            const uint32_t cur = RREG32(dev, reg);
            const uint32_t nxt = (cur & ~seq[i].mask) | (seq[i].value & seq[i].mask);
            WREG32(dev, reg, nxt);
        }
    };

    writeSeq(kGoldenCommon, sizeof(kGoldenCommon) / sizeof(kGoldenCommon[0]));
    if (revId == 0u) {
        writeSeq(kGoldenRev0, sizeof(kGoldenRev0) / sizeof(kGoldenRev0[0]));
    }
    return kIOReturnSuccess;
}

} // namespace

kern_return_t
gfx_gpu_early_init(const DeviceContext &dev, GFXConfig &cfg)
{
    GcGeometry geo {};
    if (dev.gc.valid && dev.gc.max_shader_engines > 0u && dev.gc.max_sh_per_se > 0u) {
        geo = dev.gc;
    } else if (const AsicInfo *asic = asic_current()) {
        geo = asic->fallbackGeometry;
    }

    if (!geo.valid || geo.max_shader_engines == 0u || geo.max_sh_per_se == 0u ||
        geo.max_backends_per_se == 0u || geo.max_cu_per_sh == 0u) {
        cfg = GFXConfig {};
        return kIOReturnNotReady;
    }

    cfg.max_shader_engines       = geo.max_shader_engines;
    cfg.max_sh_per_se            = geo.max_sh_per_se;
    cfg.max_backends_per_se      = geo.max_backends_per_se;
    cfg.max_cu_per_sh            = geo.max_cu_per_sh;
    cfg.max_hw_contexts          = 8u;
    cfg.wave_front_size          = 32u;
    cfg.max_waves_per_simd       = 16u;
    cfg.max_scratch_slots_per_cu = 32u;
    cfg.max_scratch_waves_per_cu = 64u;
    cfg.lds_size_bytes           = 65536u;
    return kIOReturnSuccess;
}

kern_return_t
gfx_get_gb_addr_config(const DeviceContext &dev, GFXConfig &cfg)
{
    if (!dev.ip.isResolved(IPBlock::GC, 0)) return kIOReturnNotReady;

    const uint32_t gb = RREG32(dev, SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::GB_ADDR_CONFIG, GFXRegs::GB_ADDR_CONFIG));
    if (gb == 0u || gb == 0xFFFFFFFFu) {
        GFX_LOG("get_gb_addr_config: GB_ADDR_CONFIG=%#x", gb);
        return kIOReturnNotReady;
    }

    cfg.gb_addr_config_raw   = gb;
    cfg.num_pipes            = 1u << ((gb & GB_ADDR_CONFIG__NUM_PIPES_MASK) >>
                                      GB_ADDR_CONFIG__NUM_PIPES__SHIFT);
    cfg.num_shader_engines   = 1u << ((gb & GB_ADDR_CONFIG__NUM_SHADER_ENGINES_MASK) >>
                                      GB_ADDR_CONFIG__NUM_SHADER_ENGINES__SHIFT);
    cfg.num_rb_per_se        = 1u << ((gb & GB_ADDR_CONFIG__NUM_RB_PER_SE_MASK) >>
                                      GB_ADDR_CONFIG__NUM_RB_PER_SE__SHIFT);
    cfg.num_pkrs             = 1u << ((gb & GB_ADDR_CONFIG__NUM_PKRS_MASK) >>
                                      GB_ADDR_CONFIG__NUM_PKRS__SHIFT);
    cfg.pipe_interleave_size = 1u << (8u + ((gb & GB_ADDR_CONFIG__PIPE_INTERLEAVE_SIZE_MASK) >>
                                            GB_ADDR_CONFIG__PIPE_INTERLEAVE_SIZE__SHIFT));
    cfg.max_compressed_frags = 1u << ((gb & GB_ADDR_CONFIG__MAX_COMPRESSED_FRAGS_MASK) >>
                                      GB_ADDR_CONFIG__MAX_COMPRESSED_FRAGS__SHIFT);

    GFX_LOG("gb_addr_config=%#010x pipes=%u se_enc=%u rb_per_se=%u pkrs=%u interleave=%u",
            gb, cfg.num_pipes, cfg.num_shader_engines,
            cfg.num_rb_per_se, cfg.num_pkrs, cfg.pipe_interleave_size);
    return kIOReturnSuccess;
}

kern_return_t
gfx_setup_rb(const DeviceContext &dev, GFXConfig &cfg)
{
    if (!dev.ip.isResolved(IPBlock::GC, 0) || !dev.ip.isResolved(IPBlock::GC, 1)) {
        return kIOReturnNotReady;
    }
    if (cfg.max_shader_engines == 0u || cfg.max_sh_per_se == 0u || cfg.max_backends_per_se == 0u) {
        return kIOReturnNotReady;
    }

    gfx_select_se_sh(dev, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
    const uint32_t activeSa       = gfx_get_sa_active_bitmap(dev, cfg);
    const uint32_t globalActiveRb = gfx_get_rb_active_bitmap(dev, cfg);

    const uint32_t maxSa          = cfg.max_shader_engines * cfg.max_sh_per_se;
    const uint32_t rbWidthPerSa   = cfg.max_backends_per_se / cfg.max_sh_per_se;
    const uint32_t rbMaskPerSa    = gfx_create_bitmask(rbWidthPerSa);

    uint32_t activeRb = 0u;
    for (uint32_t i = 0u; i < maxSa; ++i) {
        if ((activeSa & (1u << i)) != 0u) {
            activeRb |= (rbMaskPerSa << (i * rbWidthPerSa));
        }
    }
    activeRb &= globalActiveRb;

    cfg.active_rb_bitmap = activeRb;
    cfg.num_rbs          = gfx_hweight32(activeRb);
    return kIOReturnSuccess;
}

kern_return_t
gfx_get_cu_info(const DeviceContext &dev, GFXConfig &cfg)
{
    if (!dev.ip.isResolved(IPBlock::GC, 0) || !dev.ip.isResolved(IPBlock::GC, 1)) {
        return kIOReturnNotReady;
    }

    cfg.num_active_cus = 0u;
    memset(cfg.active_cu_bitmap, 0, sizeof(cfg.active_cu_bitmap));

    gfx_select_se_sh(dev, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
    const uint32_t activeSa = gfx_get_sa_active_bitmap(dev, cfg);
    for (uint32_t se = 0u; se < cfg.max_shader_engines; ++se) {
        for (uint32_t sh = 0u; sh < cfg.max_sh_per_se; ++sh) {
            const uint32_t saIdx = se * cfg.max_sh_per_se + sh;
            if (((activeSa >> saIdx) & 1u) == 0u) continue;

            gfx_select_se_sh(dev, se, sh, 0xFFFFFFFFu);
            const uint32_t bitmap = gfx_get_cu_active_bitmap_per_sh(dev, cfg);
            if (se < 4u && sh < 2u) {
                cfg.active_cu_bitmap[se][sh] = bitmap;
            }
            for (uint32_t k = 0u; k < cfg.max_cu_per_sh; ++k) {
                if ((bitmap & (1u << k)) != 0u) cfg.num_active_cus++;
            }
        }
    }

    gfx_select_se_sh(dev, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
    return kIOReturnSuccess;
}

bool
gfx_sq_trap_boot_enabled()
{
#ifdef KERNEL
    static uint32_t sLatch = rdna4latch::kLatchUnset;
    uint32_t v = __atomic_load_n(&sLatch, __ATOMIC_ACQUIRE);
    if (v == rdna4latch::kLatchUnset) {
        uint32_t arg = 1u;
        const bool present = PE_parse_boot_argn("garnet-sq-trap", &arg, sizeof(arg));
        v = garnet_sq_trap::sq_trap_boot_enabled(present, arg)
                ? rdna4latch::kLatchOn
                : rdna4latch::kLatchOff;
        __atomic_store_n(&sLatch, v, __ATOMIC_RELEASE);
    }
    return v == rdna4latch::kLatchOn;
#else
    return true;
#endif
}

kern_return_t
gfx_program_sq_trap_vmids(const DeviceContext &dev, bool enabled, uint64_t tbaVa)
{
    if (!dev.ip.isResolved(IPBlock::GC, 0) || !dev.ip.isResolved(IPBlock::GC, 1)) {
        return kIOReturnNotReady;
    }
    if (enabled && (tbaVa == 0ull || (tbaVa & 0xFFull) != 0ull)) {
        return kIOReturnBadArgument;
    }

    const uint32_t tbaLoReg = SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::SQ_SHADER_TBA_LO, GFXRegs::SQ_SHADER_TBA_LO);
    const uint32_t tbaHiReg = SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::SQ_SHADER_TBA_HI, GFXRegs::SQ_SHADER_TBA_HI);
    const uint32_t spiReg = SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::SPI_GDBG_PER_VMID_CNTL, GFXRegs::SPI_GDBG_PER_VMID_CNTL);

    const uint32_t lo  = enabled ? garnet_sq_trap::sq_shader_tba_lo(tbaVa) : 0u;
    const uint32_t hi  = enabled ? garnet_sq_trap::sq_shader_tba_hi(tbaVa, true) : 0u;
    const uint32_t spi = enabled ? SPI_GDBG_PER_VMID_CNTL__TRAP_EN_MASK : 0u;

    // Program SQ_SHADER_TBA_LO/HI and SPI_GDBG_PER_VMID_CNTL.TRAP_EN across all
    // non-kernel VMIDs 1..15 (MES UMQ 1..7, WindowServer 8, pooled clients 9..15).
    // Kernel VMID 0 is never touched.
    for (uint32_t vmid = 1u; vmid < 16u; ++vmid) {
        gfx_select_me_pipe_q(dev, 0u, 0u, 0u, vmid);
        WREG32(dev, tbaLoReg, lo);
        WREG32(dev, tbaHiReg, hi);
        WREG32(dev, spiReg,   spi);
    }
    gfx_select_me_pipe_q(dev, 0u, 0u, 0u, 0u);
    GFX_LOG("sq_trap_vmids: VMIDs 1..15 en=%u TBA_LO=%#010x TBA_HI=%#010x SPI=%#x",
            enabled ? 1u : 0u, lo, hi, spi);
    return kIOReturnSuccess;
}

kern_return_t
gfx_init_compute_vmid(const DeviceContext &dev)
{
    if (!dev.ip.isResolved(IPBlock::GC, 0) || !dev.ip.isResolved(IPBlock::GC, 1)) {
        return kIOReturnNotReady;
    }

    // RDNA 4 default per-VMID apertures (SHARED=0x1, PRIVATE=0x2) so FLAT_*
    // addresses in low GPU VA space [0x0000_xxxx_xxxx] do not alias LDS/scratch.
    constexpr uint32_t kDefaultSHMemBases =
        (0x1u << SH_MEM_BASES__SHARED_BASE__SHIFT) |
        (0x2u << SH_MEM_BASES__PRIVATE_BASE__SHIFT);

    const uint32_t shCfgReg  = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::SH_MEM_CONFIG, GFXRegs::SH_MEM_CONFIG);
    const uint32_t shBaseReg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::SH_MEM_BASES,  GFXRegs::SH_MEM_BASES);

    for (uint32_t vmid = 8u; vmid < 16u; ++vmid) {
        gfx_select_me_pipe_q(dev, 0u, 0u, 0u, vmid);
        WREG32(dev, shCfgReg,  kDefaultSHMemConfig);
        WREG32(dev, shBaseReg, kDefaultSHMemBases);
    }
    gfx_select_me_pipe_q(dev, 0u, 0u, 0u, 0u);
    GFX_LOG("init_compute_vmid: VMIDs 8..15 SH_MEM_CONFIG@%#x=%#010x SH_MEM_BASES@%#x=%#010x",
            shCfgReg, kDefaultSHMemConfig, shBaseReg, kDefaultSHMemBases);

    return gfx_program_sq_trap_vmids(dev, gfx_sq_trap_boot_enabled(), garnet_sq_trap::kSqTrapTbaVa);
}

kern_return_t
gfx_constants_init(const DeviceContext &dev, GFXConfig &cfg)
{
    kern_return_t r = gfx_gpu_early_init(dev, cfg);
    if (r != kIOReturnSuccess) return r;

    r = gfx_apply_golden_settings(dev);
    if (r != kIOReturnSuccess) return r;

    const uint32_t grbmCntlReg = SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::GRBM_CNTL, GFXRegs::GRBM_CNTL);
    uint32_t grbm = RREG32(dev, grbmCntlReg);
    grbm = (grbm & ~kGRBM_CNTL_READ_TIMEOUT_MASK) | kGRBM_CNTL_READ_TIMEOUT_VALUE;
    WREG32(dev, grbmCntlReg, grbm);

    r = gfx_get_gb_addr_config(dev, cfg);
    if (r != kIOReturnSuccess) return r;

    r = gfx_setup_rb(dev, cfg);
    if (r != kIOReturnSuccess) return r;

    r = gfx_get_cu_info(dev, cfg);
    if (r != kIOReturnSuccess) return r;

    constexpr uint32_t kDefaultSHMemBases =
        (0x1u << SH_MEM_BASES__SHARED_BASE__SHIFT) |
        (0x2u << SH_MEM_BASES__PRIVATE_BASE__SHIFT);
    const uint32_t shCfgReg  = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::SH_MEM_CONFIG, GFXRegs::SH_MEM_CONFIG);
    const uint32_t shBaseReg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::SH_MEM_BASES,  GFXRegs::SH_MEM_BASES);
    for (uint32_t vmid = 0u; vmid < 8u; ++vmid) {
        gfx_select_me_pipe_q(dev, 0u, 0u, 0u, vmid);
        WREG32(dev, shCfgReg, kDefaultSHMemConfig);
        if (vmid != 0u) {
            WREG32(dev, shBaseReg, kDefaultSHMemBases);
        }
    }
    gfx_select_me_pipe_q(dev, 0u, 0u, 0u, 0u);
    GFX_LOG("constants_init: VMIDs 0..7 SH_MEM_CONFIG@%#x=%#010x, VMIDs 1..7 SH_MEM_BASES@%#x=%#010x",
            shCfgReg, kDefaultSHMemConfig, shBaseReg, kDefaultSHMemBases);

    r = gfx_init_compute_vmid(dev);
    if (r != kIOReturnSuccess) return r;

    cfg.inited = true;
    return kIOReturnSuccess;
}

kern_return_t
gfx_constants_init(const DeviceContext &dev)
{
    static GFXConfig sCfg {};
    return gfx_constants_init(dev, sCfg);
}

} // namespace amdgpu
