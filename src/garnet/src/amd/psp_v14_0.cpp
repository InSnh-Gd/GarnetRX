// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Copyright (c) 2026 Geramy Loveless (upstream lemonade-sdk/mac-amdgpu,
//     dext/amdgpu/psp_v14_0.cpp @ 99f17badeb85d1596ed0487993d09d05fa812fa5).
// Copyright (c) Advanced Micro Devices, Inc. (Linux psp_v14_0.c / amdgpu_psp.c).
//
// PSP v14.0.2 (Navi 44) and v14.0.3 (Navi 48) bootloader, GPCOM ring, TOC/TMR,
// ASD, RL, DMUB, and per-IP firmware loading adapted to Garnet x86_64 IOKit.

#include "amdgpu_psp.h"
#include "amdgpu_asic.h"
#include "amdgpu_gmc.h"
#include "amdgpu_log.h"
#include "amdgpu_ucode_psp.h"

#include <string.h>
#include <IOKit/IOLocks.h>

namespace amdgpu {

namespace {

constexpr uint64_t kFwPriRelOff   = 0x00000000ull; // [0, 1 MiB)
constexpr uint64_t kRingRelOff    = 0x00100000ull; // 1 MiB
constexpr uint64_t kCmdBufRelOff  = 0x00104000ull; // 1 MiB + 16 KiB
constexpr uint64_t kFenceRelOff   = 0x00108000ull; // 1 MiB + 32 KiB
constexpr uint64_t kTMRRelOff     = 0x00200000ull; // 2 MiB (non-v14 fallback)
constexpr uint64_t kFwBufRelOff   = 0x01000000ull; // 16 MiB (8 MiB staging arena)
constexpr uint64_t kFwBufCapacity = 0x00800000ull; // 8 MiB

constexpr uint32_t kPSPGfxCmdRespSize = 1024u;
constexpr uint32_t kPSPCmdBufSize     = 16384u;
constexpr uint32_t kPSPFenceBufSize   = 16384u;
constexpr uint32_t kPSPTMRDefaultSize = 4u * 1024u * 1024u;

struct PSPGfxRBFrame {
    uint32_t cmd_buf_addr_lo;
    uint32_t cmd_buf_addr_hi;
    uint32_t cmd_buf_size;
    uint32_t fence_addr_lo;
    uint32_t fence_addr_hi;
    uint32_t fence_value;
    uint32_t sid_lo;
    uint32_t sid_hi;
    uint8_t  vmid;
    uint8_t  frame_type;
    uint8_t  reserved1[2];
    uint32_t reserved2[7];
} __attribute__((packed));
static_assert(sizeof(PSPGfxRBFrame) == 64, "PSPGfxRBFrame must be 64 bytes");

struct PSPGfxCmdRespHeader {
    uint32_t buf_size;
    uint32_t buf_version;
    uint32_t cmd_id;
    uint32_t resp_buf_addr_lo;
    uint32_t resp_buf_addr_hi;
    uint32_t resp_offset;
    uint32_t resp_buf_size;
} __attribute__((packed));
static_assert(sizeof(PSPGfxCmdRespHeader) == 28, "PSPGfxCmdRespHeader must be 28 bytes");

struct PSPGfxCmdSetupTmr {
    uint32_t buf_phy_addr_lo;
    uint32_t buf_phy_addr_hi;
    uint32_t buf_size;
    uint32_t tmr_flags;
    uint32_t system_phy_addr_lo;
    uint32_t system_phy_addr_hi;
} __attribute__((packed));
static_assert(sizeof(PSPGfxCmdSetupTmr) == 24, "PSPGfxCmdSetupTmr must be 24 bytes");

struct PSPGfxCmdLoadIpFw {
    uint32_t fw_phy_addr_lo;
    uint32_t fw_phy_addr_hi;
    uint32_t fw_size;
    uint32_t fw_type;
} __attribute__((packed));
static_assert(sizeof(PSPGfxCmdLoadIpFw) == 16, "PSPGfxCmdLoadIpFw must be 16 bytes");

uint64_t psp_read_vram_start(const DeviceContext &dev) {
    if (dev.vramMcBase != 0ull) return dev.vramMcBase;
    if (!dev.ip.isResolved(IPBlock::MMHUB)) return 0ull;
    const uint32_t mmhub_base = dev.ip.get(IPBlock::MMHUB);
    const uint32_t raw = RREG32(dev, mmhub_base + MMHUBRegs::MMMC_VM_FB_LOCATION_BASE);
    if (raw == 0xFFFFFFFFu) return 0ull;
    return (static_cast<uint64_t>(raw & MMHUBRegs::kFBBaseMask)) << MMHUBRegs::kFBBaseShift;
}

void set_sub_bin(PSPContext::PSPSubBin &dst,
                 const uint8_t *base, uint32_t offset_bytes,
                 uint32_t size_bytes, uint32_t fw_version) {
    dst.start_addr = (size_bytes > 0u) ? (base + offset_bytes) : nullptr;
    dst.size_bytes = size_bytes;
    dst.fw_version = fw_version;
}

IOLock *gPspLock = nullptr;

IOLock *psp_lock() {
    IOLock *lock = __atomic_load_n(&gPspLock, __ATOMIC_ACQUIRE);
    if (lock != nullptr) return lock;
    IOLock *fresh = IOLockAlloc();
    if (fresh == nullptr) return nullptr;
    if (__atomic_compare_exchange_n(&gPspLock, &lock, fresh, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return fresh;
    }
    IOLockFree(fresh);
    return lock;
}

// All PSP commands share one ring, one command and response buffer, one fence and one staging
// buffer. A command owns them from staging its payload until its response has been read, so the
// functions below that need that take the guard as proof. Nothing else is locked underneath.
struct PspGuard {
    PspGuard() : lock(psp_lock()) { if (lock) IOLockLock(lock); }
    ~PspGuard() { if (lock) IOLockUnlock(lock); }
    PspGuard(const PspGuard &) = delete;
    PspGuard &operator=(const PspGuard &) = delete;
    IOLock *const lock;
};

kern_return_t load_toc_subbin_locked(const PspGuard &guard, DeviceContext &dev, PSPContext &psp,
                                     const uint8_t *subBin, uint32_t subSize,
                                     uint32_t *outTmrSize, uint32_t *outRespStatus);
kern_return_t ta_unload_all_locked(const PspGuard &guard, DeviceContext &dev, PSPContext &psp);

} // anonymous namespace

kern_return_t psp_init(DeviceContext &dev, PSPContext &psp) {
    if (psp.fwPriSize != 0ull) return kIOReturnSuccess;
    if (!dev.ip.isResolved(IPBlock::MP0) || !dev.ip.isResolved(IPBlock::MMHUB)) {
        PSP_LOG("psp_init: MP0 or MMHUB IP base unresolved");
        return kIOReturnNotReady;
    }

    const uint64_t vram_start = psp_read_vram_start(dev);
    if (vram_start == 0ull) {
        PSP_LOG("psp_init: vram_start read back as 0");
        return kIOReturnNotReady;
    }

    const uint64_t baseOff = dev.vramBase;
    if (!bar0_range_ok(dev, baseOff + kFwPriRelOff, kPSPFwPriBufSize) ||
        !bar0_range_ok(dev, baseOff + kFwBufRelOff, kFwBufCapacity)) {
        PSP_LOG("psp_init: BAR0 window too small for PSP arena (base=%#llx bound=%#llx)",
                static_cast<unsigned long long>(baseOff),
                static_cast<unsigned long long>(bar0_cpu_bound(dev)));
        return kIOReturnNoSpace;
    }

    psp.fwPriVramOff = baseOff + kFwPriRelOff;
    psp.fwPriBusAddr = vram_start + psp.fwPriVramOff;
    psp.fwPriCPUAddr = nullptr;
    psp.fwPriSize    = kPSPFwPriBufSize;
    psp.sosAlive     = false;

    psp.fwBufVRAMOffset    = baseOff + kFwBufRelOff;
    psp.fwBufBaseMC        = vram_start + psp.fwBufVRAMOffset;
    psp.fwBufSize          = kFwBufCapacity;
    psp.fwBufBumpOffset    = 0;
    psp.fwBufSysmemCPU     = nullptr;
    psp.fwBufSysmemBusAddr = 0;
    memset(psp.tmr_fw_addr_by_type, 0, sizeof(psp.tmr_fw_addr_by_type));

    PSP_LOG("psp_init: fw_pri=%#llx (off %#llx) fw_buf=%#llx (%llu MiB)",
            static_cast<unsigned long long>(psp.fwPriBusAddr),
            static_cast<unsigned long long>(psp.fwPriVramOff),
            static_cast<unsigned long long>(psp.fwBufBaseMC),
            static_cast<unsigned long long>(psp.fwBufSize >> 20));
    return kIOReturnSuccess;
}

kern_return_t psp_read_runtime_db(DeviceContext &dev, PSPContext &psp,
                                  uint64_t vram_size_bytes) {
    if (psp.runtimeDbRead) return kIOReturnSuccess;

    constexpr uint64_t kRuntimeDbOffset  = 0x100000ull;
    constexpr uint16_t kRuntimeDbCookie  = 0x0ED5u;
    constexpr uint32_t kMaxEntryCount    = 0x40u;
    constexpr uint32_t kEntryBootConfig  = 0x5u;
    constexpr uint32_t kEntryPptableErr  = 0x6u;

    if (vram_size_bytes <= kRuntimeDbOffset) return kIOReturnNotReady;

    const uint64_t db_pos = vram_size_bytes - kRuntimeDbOffset;
    const uint32_t hdr_dw = RVRAM32_via_mm(dev, db_pos);
    const uint16_t cookie  = static_cast<uint16_t>(hdr_dw & 0xFFFFu);
    const uint16_t version = static_cast<uint16_t>(hdr_dw >> 16);

    psp.runtimeDbCookie  = cookie;
    psp.runtimeDbVersion = version;
    psp.runtimeDbRead    = true;

    if (cookie != kRuntimeDbCookie) {
        return kIOReturnSuccess;
    }

    const uint64_t dir_pos = db_pos + 4ull;
    const uint32_t dir_dw  = RVRAM32_via_mm(dev, dir_pos);
    const uint16_t count   = static_cast<uint16_t>(dir_dw & 0xFFFFu);
    if (count >= kMaxEntryCount) return kIOReturnInvalid;

    const uint64_t list_pos = dir_pos + 4ull;
    for (uint16_t i = 0; i < count; ++i) {
        const uint64_t e_pos   = list_pos + static_cast<uint64_t>(i) * 8ull;
        const uint32_t e_type  = RVRAM32_via_mm(dev, e_pos);
        const uint32_t e_offsz = RVRAM32_via_mm(dev, e_pos + 4ull);
        const uint16_t e_off   = static_cast<uint16_t>(e_offsz & 0xFFFFu);
        const uint16_t e_sz    = static_cast<uint16_t>(e_offsz >> 16);

        if (e_type == kEntryBootConfig && e_sz >= 4u) {
            psp.bootCfgBitmask = RVRAM32_via_mm(dev, db_pos + e_off);
        } else if (e_type == kEntryPptableErr && e_sz >= 4u) {
            psp.scpmStatus  = RVRAM32_via_mm(dev, db_pos + e_off);
            psp.scpmEnabled = (psp.scpmStatus != 0u);
        }
    }

    PSP_LOG("runtime_db: ver=%#x entries=%u boot_cfg=%#x scpm=%u",
            version, count, psp.bootCfgBitmask, psp.scpmStatus);
    return kIOReturnSuccess;
}

void psp_release(PSPContext &psp) {
    if (psp.fwBufSysmem.valid()) {
        sysmem_free(psp.fwBufSysmem);
    }
    bzero(&psp, sizeof(psp));
}

bool psp_is_sos_alive(const DeviceContext &dev) {
    if (!dev.ip.isResolved(IPBlock::MP0)) return false;
    const uint32_t sol = RREG32(dev, SOC15_REG_OFFSET(dev, IPBlock::MP0, MP0Regs::C2PMSG_81));
    return sol != 0u && sol != 0xFFFFFFFFu;
}

kern_return_t psp_adopt_sos_alive(DeviceContext &dev, PSPContext &psp) {
    if (!dev.ip.isResolved(IPBlock::MP0)) return kIOReturnNotReady;
    const uint32_t sol = RREG32(dev, SOC15_REG_OFFSET(dev, IPBlock::MP0, MP0Regs::C2PMSG_81));
    if (sol == 0u || sol == 0xFFFFFFFFu) {
        PSP_LOG("adopt_sos: SOS not alive (C2PMSG_81=%#010x)", sol);
        return kIOReturnNotReady;
    }
    psp.sosAlive = true;
    if (psp.sos.fw_version != 0u) {
        psp.sosFwVersion = psp.sos.fw_version;
    }
    PSP_LOG("adopt_sos: adopted running SOS (C2PMSG_81=%#010x ver=%#x)",
            sol, psp.sosFwVersion);
    return kIOReturnSuccess;
}

bool psp_wait_for_bootloader(const DeviceContext &dev) {
    if (!dev.ip.isResolved(IPBlock::MP0)) return false;
    const uint32_t reg = SOC15_REG_OFFSET(dev, IPBlock::MP0, MP0Regs::C2PMSG_35);
    uint32_t v = 0;
    const bool ok = poll_reg_adaptive(dev, reg, kPSPBootloaderReadyBit, kPSPBootloaderReadyBit,
                                      10ull * 1000000ull, &v);
    if (!ok) {
        PSP_LOG("bootloader wait timeout: C2PMSG_35=%#010x", v);
    }
    return ok;
}

kern_return_t psp_load_sos(DeviceContext &dev, PSPContext &psp) {
    if (psp.fwPriSize == 0ull) return kIOReturnNotReady;
    if (psp.sosFirmware == nullptr || psp.sosFirmwareSize == 0ull) return kIOReturnBadArgument;
    if (psp.sosFirmwareSize > psp.fwPriSize) return kIOReturnNoSpace;
    if (!dev.ip.isResolved(IPBlock::MP0)) return kIOReturnNotReady;

    if (psp_is_sos_alive(dev)) {
        psp.sosAlive = true;
        return kIOReturnSuccess;
    }
    if (!psp_wait_for_bootloader(dev)) return kIOReturnTimeout;

    bar0_memset_vram(dev, psp.fwPriVramOff, 0u, psp.fwPriSize);
    bar0_memcpy_to_vram(dev, psp.fwPriVramOff, psp.sosFirmware, psp.sosFirmwareSize);
    amdgpu_hdp_flush(dev);

    const uint32_t regAddr = SOC15_REG_OFFSET(dev, IPBlock::MP0, MP0Regs::C2PMSG_36);
    const uint32_t regCmd  = SOC15_REG_OFFSET(dev, IPBlock::MP0, MP0Regs::C2PMSG_35);
    const uint32_t regSOL  = SOC15_REG_OFFSET(dev, IPBlock::MP0, MP0Regs::C2PMSG_81);

    const uint32_t solBefore = RREG32(dev, regSOL);
    WREG32(dev, regAddr, static_cast<uint32_t>(psp.fwPriBusAddr >> 20));
    WREG32(dev, regCmd, PSP_BL__LOAD_SOSDRV);
    IOSleep(20);

    constexpr uint64_t kBudgetUs = 5ull * 1000000ull;
    uint64_t elapsed = 0;
    uint32_t v = solBefore;
    while (elapsed < kBudgetUs) {
        v = RREG32(dev, regSOL);
        if (v == 0xFFFFFFFFu) return kIOReturnNotAttached;
        if (v != solBefore && v != 0u) {
            psp.sosAlive = true;
            if (psp.sos.fw_version != 0u) psp.sosFwVersion = psp.sos.fw_version;
            PSP_LOG("SOS alive: C2PMSG_81=%#010x (%llu us)", v,
                    static_cast<unsigned long long>(elapsed));
            return kIOReturnSuccess;
        }
        elapsed += adaptive_wait_step_us(elapsed);
    }

    PSP_LOG("SOS load timeout: C2PMSG_81=%#010x", v);
    return kIOReturnTimeout;
}

kern_return_t psp_bootloader_load_component(DeviceContext &dev, PSPContext &psp,
                                            const uint8_t *bin, uint64_t binSize,
                                            uint32_t bl_cmd) {
    if (psp.fwPriSize == 0ull) return kIOReturnNotReady;
    if (bin == nullptr || binSize == 0ull || binSize > psp.fwPriSize) return kIOReturnBadArgument;
    if (!dev.ip.isResolved(IPBlock::MP0)) return kIOReturnNotReady;

    if (psp_is_sos_alive(dev)) return kIOReturnSuccess;
    if (!psp_wait_for_bootloader(dev)) return kIOReturnTimeout;

    bar0_memset_vram(dev, psp.fwPriVramOff, 0u, psp.fwPriSize);
    bar0_memcpy_to_vram(dev, psp.fwPriVramOff, bin, binSize);
    amdgpu_hdp_flush(dev);

    const uint32_t regAddr = SOC15_REG_OFFSET(dev, IPBlock::MP0, MP0Regs::C2PMSG_36);
    const uint32_t regCmd  = SOC15_REG_OFFSET(dev, IPBlock::MP0, MP0Regs::C2PMSG_35);
    WREG32(dev, regAddr, static_cast<uint32_t>(psp.fwPriBusAddr >> 20));
    WREG32(dev, regCmd, bl_cmd);

    if (!psp_wait_for_bootloader(dev)) {
        PSP_LOG("load_component(%#x): post-load wait timeout", bl_cmd);
        return kIOReturnTimeout;
    }
    return kIOReturnSuccess;
}

kern_return_t psp_ring_create(DeviceContext &dev, PSPContext &psp) {
    const PspGuard guard;
    if (!guard.lock) return kIOReturnNoMemory;
    if (psp.ringCreated) return kIOReturnSuccess;
    if (!psp.sosAlive) return kIOReturnNotReady;
    if (!dev.ip.isResolved(IPBlock::MP0)) return kIOReturnNotReady;

    const uint64_t vram_start = psp_read_vram_start(dev);
    if (vram_start == 0ull) return kIOReturnNotReady;

    const uint64_t baseOff = dev.vramBase;
    if (!bar0_range_ok(dev, baseOff + kRingRelOff, kPSPKMRingBufSize) ||
        !bar0_range_ok(dev, baseOff + kCmdBufRelOff, kPSPCmdBufSize) ||
        !bar0_range_ok(dev, baseOff + kFenceRelOff, kPSPFenceBufSize)) {
        return kIOReturnNoSpace;
    }

    psp.ringVramOff = baseOff + kRingRelOff;
    psp.ringBusAddr = vram_start + psp.ringVramOff;
    psp.ringCPUAddr = nullptr;
    psp.ringSize    = kPSPKMRingSize;
    bar0_memset_vram(dev, psp.ringVramOff, 0u, kPSPKMRingBufSize);

    const uint32_t reg64 = SOC15_REG_OFFSET(dev, IPBlock::MP0, MP0Regs::C2PMSG_64);
    const uint32_t reg69 = SOC15_REG_OFFSET(dev, IPBlock::MP0, MP0Regs::C2PMSG_69);
    const uint32_t reg70 = SOC15_REG_OFFSET(dev, IPBlock::MP0, MP0Regs::C2PMSG_70);
    const uint32_t reg71 = SOC15_REG_OFFSET(dev, IPBlock::MP0, MP0Regs::C2PMSG_71);

    uint32_t v = 0;
    if (!poll_reg_adaptive(dev, reg64, kPSPMboxRespMask, kPSPMboxRespFlag, 5ull * 1000000ull, &v)) {
        PSP_LOG("ring_create: SOS not ready C2PMSG_64=%#010x", v);
        return kIOReturnTimeout;
    }

    WREG32(dev, reg69, static_cast<uint32_t>(psp.ringBusAddr & 0xFFFFFFFFu));
    WREG32(dev, reg70, static_cast<uint32_t>(psp.ringBusAddr >> 32));
    WREG32(dev, reg71, static_cast<uint32_t>(psp.ringSize));
    WREG32(dev, reg64, kPSPRingTypeKM << 16);
    IOSleep(20);

    const kern_return_t pr = poll_psp_response(dev, reg64, kPSPMboxRespMask, kPSPMboxRespFlag,
                                               5ull * 1000000ull, &v);
    if (pr != kIOReturnSuccess) {
        PSP_LOG("ring_create: failed kr=%#x C2PMSG_64=%#010x", static_cast<unsigned>(pr), v);
        return pr;
    }

    psp.cmdVramOff   = baseOff + kCmdBufRelOff;
    psp.cmdBusAddr   = vram_start + psp.cmdVramOff;
    psp.cmdCPUAddr   = nullptr;
    psp.fenceVramOff = baseOff + kFenceRelOff;
    psp.fenceBusAddr = vram_start + psp.fenceVramOff;
    psp.fenceCPUAddr = nullptr;
    psp.fenceCounter = 0;
    bar0_memset_vram(dev, psp.cmdVramOff, 0u, kPSPCmdBufSize);
    bar0_memset_vram(dev, psp.fenceVramOff, 0u, kPSPFenceBufSize);

    psp.ringCreated = true;
    PSP_LOG("ring_create: ok mc=%#llx cmd=%#llx fence=%#llx",
            static_cast<unsigned long long>(psp.ringBusAddr),
            static_cast<unsigned long long>(psp.cmdBusAddr),
            static_cast<unsigned long long>(psp.fenceBusAddr));
    return kIOReturnSuccess;
}

kern_return_t psp_ring_destroy(DeviceContext &dev, PSPContext &psp) {
    const PspGuard guard;
    if (!guard.lock) return kIOReturnNoMemory;
    if (!psp.ringCreated) {
        psp.taSessions.invalidate_all_after_reset();
        return kIOReturnSuccess;
    }
    if (!dev.ip.isResolved(IPBlock::MP0)) {
        psp.taSessions.invalidate_all_after_reset();
        psp.ringCreated = false;
        return kIOReturnNotReady;
    }

    // Unload active TAs (HDCP before DTM) before destroying the PSP ring for S3/reset.
    if (psp.taSessions.has_active_sessions()) {
        (void)ta_unload_all_locked(guard, dev, psp);
    }

    const uint32_t reg64 = SOC15_REG_OFFSET(dev, IPBlock::MP0, MP0Regs::C2PMSG_64);
    WREG32(dev, reg64, PSPCtrlCmd::DESTROY_RINGS);
    IOSleep(20);

    uint32_t v = 0;
    const kern_return_t pr = poll_psp_response(dev, reg64, kPSPMboxRespMask, kPSPMboxRespFlag,
                                               2ull * 1000000ull, &v);
    psp.taSessions.invalidate_all_after_reset();
    psp.ringCreated  = false;
    psp.fenceCounter = 0;
    if (pr != kIOReturnSuccess) {
        PSP_LOG("ring_destroy: failed kr=%#x C2PMSG_64=%#010x", static_cast<unsigned>(pr), v);
        return pr;
    }
    PSP_LOG("ring_destroy: ok");
    return kIOReturnSuccess;
}

static kern_return_t psp_ring_cmd_submit(const PspGuard &, DeviceContext &dev, PSPContext &psp,
                                         const void *cmd, uint32_t cmdSize,
                                         uint32_t *outRespStatus) {
    if (!psp.ringCreated) return kIOReturnNotReady;
    if (cmd == nullptr || cmdSize != kPSPGfxCmdRespSize) return kIOReturnBadArgument;
    if (!dev.ip.isResolved(IPBlock::MP0)) return kIOReturnNotReady;

    const uint32_t ringSizeBytes = static_cast<uint32_t>(psp.ringSize);
    const uint32_t ringSizeDw    = ringSizeBytes / 4u;
    const uint32_t frameSizeDw   = sizeof(PSPGfxRBFrame) / 4u;
    const uint32_t regWptr       = SOC15_REG_OFFSET(dev, IPBlock::MP0, MP0Regs::C2PMSG_67);

    uint32_t wptr_dw = RREG32(dev, regWptr);
    if (wptr_dw == 0xFFFFFFFFu) return kIOReturnNotAttached;

    const uint32_t frame_slot = ((wptr_dw % ringSizeDw) == 0u) ? 0u : (wptr_dw / frameSizeDw);
    const uint32_t max_slot   = ringSizeBytes / sizeof(PSPGfxRBFrame);
    if (frame_slot >= max_slot) {
        PSP_LOG("ring_cmd_submit: wptr %u out of range", wptr_dw);
        return kIOReturnInternalError;
    }

    const uint64_t frameVRAMOff = psp.ringVramOff + static_cast<uint64_t>(frame_slot) * sizeof(PSPGfxRBFrame);

    bar0_memcpy_to_vram(dev, psp.cmdVramOff, cmd, cmdSize);

    const uint32_t fence_index = ++psp.fenceCounter;
    WBAR0_32(dev, psp.fenceVramOff, 0u);

    PSPGfxRBFrame frame {};
    frame.cmd_buf_addr_hi = static_cast<uint32_t>(psp.cmdBusAddr >> 32);
    frame.cmd_buf_addr_lo = static_cast<uint32_t>(psp.cmdBusAddr & 0xFFFFFFFFu);
    frame.fence_addr_hi   = static_cast<uint32_t>(psp.fenceBusAddr >> 32);
    frame.fence_addr_lo   = static_cast<uint32_t>(psp.fenceBusAddr & 0xFFFFFFFFu);
    frame.fence_value     = fence_index;
    bar0_memcpy_to_vram(dev, frameVRAMOff, &frame, sizeof(frame));
    amdgpu_hdp_flush(dev);

    wptr_dw = (wptr_dw + frameSizeDw) % ringSizeDw;
    WREG32(dev, regWptr, wptr_dw);

    constexpr uint64_t kBudgetUs = 2ull * 1000000ull;
    uint64_t elapsed = 0;
    uint32_t observed = 0;
    while (true) {
        observed = RBAR0_32(dev, psp.fenceVramOff);
        if (observed == 0xFFFFFFFFu) return kIOReturnNotAttached;
        if (observed == fence_index) break;
        if (elapsed >= kBudgetUs) {
            psp.ringUnconfirmed = true;
            PSP_LOG("ring_cmd_submit: fence timeout (want %u got %u)", fence_index, observed);
            return kIOReturnTimeout;
        }
        elapsed += adaptive_wait_step_us(elapsed);
    }

    constexpr uint32_t kRespStatusOffset = 864u;
    const uint32_t resp_status = RBAR0_32(dev, psp.cmdVramOff + kRespStatusOffset);
    if (outRespStatus) *outRespStatus = resp_status;
    if (resp_status != 0u) {
        PSP_LOG("ring_cmd_submit: PSP error status=%#x", resp_status);
        return kIOReturnError;
    }
    return kIOReturnSuccess;
}

kern_return_t psp_setup_tmr(DeviceContext &dev, PSPContext &psp) {
    const PspGuard guard;
    if (!guard.lock) return kIOReturnNoMemory;
    if (psp.tmrSetUp) return kIOReturnSuccess;
    if (!psp.ringCreated) return kIOReturnNotReady;

    const IPVersion pspVer = dev.ip.getVersion(IPBlock::MP0);
    if (pspVer.major == 14u || pspVer.major == 0u) {
        psp.tmrBusAddr = 0;
        psp.tmrCPUAddr = nullptr;
        psp.tmrSize    = 0;

        if (psp.toc.start_addr != nullptr && psp.toc.size_bytes > 0ull) {
            uint32_t tmr_size = 0;
            uint32_t toc_resp = 0;
            const kern_return_t tr = load_toc_subbin_locked(
                guard, dev, psp, psp.toc.start_addr,
                static_cast<uint32_t>(psp.toc.size_bytes),
                &tmr_size, &toc_resp);
            if (tr != kIOReturnSuccess) {
                PSP_LOG("setup_tmr: LOAD_TOC failed kr=%#x resp=%#x",
                        static_cast<unsigned>(tr), toc_resp);
                return tr;
            }
        }
        psp.tmrSetUp = true;
        return kIOReturnSuccess;
    }

    const uint64_t vram_start = psp_read_vram_start(dev);
    if (vram_start == 0ull) return kIOReturnNotReady;

    psp.tmrBusAddr = vram_start + dev.vramBase + kTMRRelOff;
    psp.tmrCPUAddr = nullptr;
    psp.tmrSize    = kPSPTMRDefaultSize;

    uint8_t cmd_buf[kPSPGfxCmdRespSize];
    memset(cmd_buf, 0, sizeof(cmd_buf));
    auto *hdr = reinterpret_cast<PSPGfxCmdRespHeader *>(cmd_buf);
    hdr->cmd_id = PSPGfxCmd::SETUP_TMR;

    auto *tmr = reinterpret_cast<PSPGfxCmdSetupTmr *>(cmd_buf + sizeof(PSPGfxCmdRespHeader));
    tmr->buf_phy_addr_lo    = static_cast<uint32_t>(psp.tmrBusAddr & 0xFFFFFFFFu);
    tmr->buf_phy_addr_hi    = static_cast<uint32_t>(psp.tmrBusAddr >> 32);
    tmr->buf_size           = static_cast<uint32_t>(psp.tmrSize);
    tmr->tmr_flags          = 0x2u;
    tmr->system_phy_addr_lo = tmr->buf_phy_addr_lo;
    tmr->system_phy_addr_hi = tmr->buf_phy_addr_hi;

    uint32_t resp = 0;
    const kern_return_t ret = psp_ring_cmd_submit(guard, dev, psp, cmd_buf, kPSPGfxCmdRespSize, &resp);
    if (ret != kIOReturnSuccess) return ret;
    psp.tmrSetUp = true;
    return kIOReturnSuccess;
}

static kern_return_t load_ip_fw_locked(const PspGuard &guard, DeviceContext &dev, PSPContext &psp,
                                       uint64_t fwBusAddr, uint32_t fwSize,
                                       uint32_t fwType) {
    if (!psp.tmrSetUp) return kIOReturnNotReady;
    if (fwBusAddr == 0ull || fwSize == 0u) return kIOReturnBadArgument;
    if ((fwBusAddr & 0x3ull) != 0ull) return kIOReturnNotAligned;

    uint8_t cmd_buf[kPSPGfxCmdRespSize];
    memset(cmd_buf, 0, sizeof(cmd_buf));
    auto *hdr = reinterpret_cast<PSPGfxCmdRespHeader *>(cmd_buf);
    hdr->cmd_id = PSPGfxCmd::LOAD_IP_FW;

    auto *load = reinterpret_cast<PSPGfxCmdLoadIpFw *>(cmd_buf + sizeof(PSPGfxCmdRespHeader));
    load->fw_phy_addr_lo = static_cast<uint32_t>(fwBusAddr & 0xFFFFFFFFu);
    load->fw_phy_addr_hi = static_cast<uint32_t>(fwBusAddr >> 32);
    load->fw_size        = fwSize;
    load->fw_type        = fwType;

    uint32_t resp = 0;
    const kern_return_t ret = psp_ring_cmd_submit(guard, dev, psp, cmd_buf, kPSPGfxCmdRespSize, &resp);
    if (ret != kIOReturnSuccess) {
        PSP_LOG("LOAD_IP_FW(type=%u size=%u) failed kr=%#x resp=%#x",
                fwType, fwSize, static_cast<unsigned>(ret), resp);
        return ret;
    }

    // Record TMR placement address returned in psp_gfx_resp.fw_addr_{lo,hi} (+8/+12 after +864).
    if (fwType < 128u) {
        const uint32_t lo = RBAR0_32(dev, psp.cmdVramOff + 864u + 8u);
        const uint32_t hi = RBAR0_32(dev, psp.cmdVramOff + 864u + 12u);
        psp.tmr_fw_addr_by_type[fwType] = (static_cast<uint64_t>(hi) << 32) | lo;
    }
    return kIOReturnSuccess;
}

kern_return_t psp_load_ip_fw(DeviceContext &dev, PSPContext &psp,
                             uint64_t fwBusAddr, uint32_t fwSize,
                             uint32_t fwType) {
    const PspGuard guard;
    if (!guard.lock) return kIOReturnNoMemory;
    return load_ip_fw_locked(guard, dev, psp, fwBusAddr, fwSize, fwType);
}

kern_return_t psp_query_fw_reservation(DeviceContext &dev, PSPContext &psp) {
    const PspGuard guard;
    if (!guard.lock) return kIOReturnNoMemory;
    if (!psp.ringCreated) return kIOReturnNotReady;

    // Gate FB_FW_RESERV queries on per-ASIC SOS version threshold from amdgpu_asic.h.
    if (const AsicInfo *asic = asic_current()) {
        if (psp.sosFwVersion != 0u && asic->pspFwReservMinSos != 0u &&
            psp.sosFwVersion < asic->pspFwReservMinSos) {
            return kIOReturnSuccess;
        }
    }

    auto submit_one = [&](uint32_t cmd_id, const char *name) -> kern_return_t {
        uint8_t cmd_buf[kPSPGfxCmdRespSize];
        memset(cmd_buf, 0, sizeof(cmd_buf));
        auto *hdr = reinterpret_cast<PSPGfxCmdRespHeader *>(cmd_buf);
        hdr->cmd_id = cmd_id;

        uint32_t resp = 0;
        const kern_return_t r = psp_ring_cmd_submit(guard, dev, psp, cmd_buf, kPSPGfxCmdRespSize, &resp);
        if (r == kIOReturnSuccess) return kIOReturnSuccess;
        if (r == kIOReturnError && (resp & 0xFFFFu) == 0x100u) return kIOReturnSuccess;
        PSP_LOG("query_fw_reservation(%s) failed kr=%#x resp=%#x",
                name, static_cast<unsigned>(r), resp);
        return r;
    };

    kern_return_t r = submit_one(PSPGfxCmd::FB_FW_RESERV_ADDR, "FB_FW_RESERV_ADDR");
    if (r != kIOReturnSuccess) return r;
    return submit_one(PSPGfxCmd::FB_FW_RESERV_EXT_ADDR, "FB_FW_RESERV_EXT_ADDR");
}

namespace {

kern_return_t load_toc_subbin_locked(const PspGuard &guard, DeviceContext &dev, PSPContext &psp,
                                     const uint8_t *subBin, uint32_t subSize,
                                     uint32_t *outTmrSize, uint32_t *outRespStatus) {
    if (!psp.ringCreated) return kIOReturnNotReady;
    if (subBin == nullptr || subSize == 0u) return kIOReturnBadArgument;
    if (subSize > psp.fwPriSize) return kIOReturnNoSpace;

    bar0_memset_vram(dev, psp.fwPriVramOff, 0u, psp.fwPriSize);
    bar0_memcpy_to_vram(dev, psp.fwPriVramOff, subBin, subSize);
    amdgpu_hdp_flush(dev);

    uint8_t cmd_buf[kPSPGfxCmdRespSize];
    memset(cmd_buf, 0, sizeof(cmd_buf));
    auto *hdr = reinterpret_cast<PSPGfxCmdRespHeader *>(cmd_buf);
    hdr->cmd_id = PSPGfxCmd::LOAD_TOC;

    auto *toc = reinterpret_cast<uint32_t *>(cmd_buf + sizeof(PSPGfxCmdRespHeader));
    toc[0] = static_cast<uint32_t>(psp.fwPriBusAddr & 0xFFFFFFFFu);
    toc[1] = static_cast<uint32_t>(psp.fwPriBusAddr >> 32);
    toc[2] = subSize;

    uint32_t resp = 0;
    const kern_return_t r = psp_ring_cmd_submit(guard, dev, psp, cmd_buf, kPSPGfxCmdRespSize, &resp);
    if (outRespStatus) *outRespStatus = resp;
    if (r != kIOReturnSuccess) return r;

    const uint32_t tmr_size = RBAR0_32(dev, psp.cmdVramOff + 864u + 16u);
    if (outTmrSize) *outTmrSize = tmr_size;
    return kIOReturnSuccess;
}

} // anonymous namespace

kern_return_t psp_load_toc_subbin(DeviceContext &dev, PSPContext &psp,
                                  const uint8_t *subBin, uint32_t subSize,
                                  uint32_t *outTmrSize, uint32_t *outRespStatus) {
    const PspGuard guard;
    if (!guard.lock) return kIOReturnNoMemory;
    return load_toc_subbin_locked(guard, dev, psp, subBin, subSize, outTmrSize, outRespStatus);
}

kern_return_t psp_rlc_autoload_start(DeviceContext &dev, PSPContext &psp) {
    const PspGuard guard;
    if (!guard.lock) return kIOReturnNoMemory;
    if (!psp.ringCreated) return kIOReturnNotReady;
    uint8_t cmd_buf[kPSPGfxCmdRespSize];
    memset(cmd_buf, 0, sizeof(cmd_buf));
    auto *hdr = reinterpret_cast<PSPGfxCmdRespHeader *>(cmd_buf);
    hdr->cmd_id = PSPGfxCmd::AUTOLOAD_RLC;

    uint32_t resp = 0;
    const kern_return_t r = psp_ring_cmd_submit(guard, dev, psp, cmd_buf, kPSPGfxCmdRespSize, &resp);
    if (r != kIOReturnSuccess) {
        PSP_LOG("rlc_autoload_start failed kr=%#x resp=%#x", static_cast<unsigned>(r), resp);
    }
    return r;
}

kern_return_t psp_rl_load(DeviceContext &dev, PSPContext &psp) {
    const PspGuard guard;
    if (!guard.lock) return kIOReturnNoMemory;
    if (!psp.ringCreated) return kIOReturnNotReady;
    if (psp.rl.start_addr == nullptr || psp.rl.size_bytes == 0ull) return kIOReturnSuccess;
    if (psp.fwPriSize == 0ull) return kIOReturnNotReady;
    if (psp.rl.size_bytes > psp.fwPriSize) return kIOReturnNoSpace;

    bar0_memset_vram(dev, psp.fwPriVramOff, 0u, psp.fwPriSize);
    bar0_memcpy_to_vram(dev, psp.fwPriVramOff, psp.rl.start_addr, psp.rl.size_bytes);
    amdgpu_hdp_flush(dev);

    return load_ip_fw_locked(guard, dev, psp, psp.fwPriBusAddr,
                             static_cast<uint32_t>(psp.rl.size_bytes),
                             PSPGfxFwType::REG_LIST);
}

kern_return_t psp_fw_buf_stage(DeviceContext &dev, PSPContext &psp,
                               const void *bytes, uint32_t size,
                               uint64_t *outMcAddr) {
    if (!bytes || size == 0u || !outMcAddr) return kIOReturnBadArgument;
    if (psp.fwBufSize == 0ull || psp.fwBufBaseMC == 0ull) return kIOReturnNotReady;

    constexpr uint64_t kAlign = 0x1000ull;
    const uint64_t slotOff = (psp.fwBufBumpOffset + kAlign - 1ull) & ~(kAlign - 1ull);
    const uint64_t slotSz  = (static_cast<uint64_t>(size) + kAlign - 1ull) & ~(kAlign - 1ull);
    if (slotOff > psp.fwBufSize || slotSz > psp.fwBufSize - slotOff) {
        return kIOReturnNoSpace;
    }

    if (psp.fwBufSysmemCPU != nullptr) {
        memcpy(static_cast<uint8_t *>(psp.fwBufSysmemCPU) + slotOff, bytes, size);
        sysmem_wmb();
    } else {
        if (!bar0_range_ok(dev, psp.fwBufVRAMOffset + slotOff, size)) return kIOReturnNoSpace;
        bar0_memcpy_to_vram(dev, psp.fwBufVRAMOffset + slotOff, bytes, size);
        amdgpu_hdp_flush(dev);
    }

    psp.fwBufBumpOffset = slotOff + slotSz;
    *outMcAddr = psp.fwBufBaseMC + slotOff;
    return kIOReturnSuccess;
}

kern_return_t psp_asd_initialize(DeviceContext &dev, PSPContext &psp) {
    const PspGuard guard;
    if (!guard.lock) return kIOReturnNoMemory;
    if (psp.asd.loaded) return kIOReturnSuccess;
    if (!psp.sosAlive || !psp.ringCreated || !psp.tmrSetUp || psp.fwPriSize == 0ull) {
        return kIOReturnNotReady;
    }

    // Extract and stage signed ASD TA from the TA container into fwPriVramOff whenever
    // available (fwPriVramOff is shared across firmware loads, so always re-copy fresh bytes).
    if (psp.ta_fw_blob != nullptr && psp.ta_fw_blob_size > 0ull) {
        psp_ta::TaBinarySlice asdSlice {};
        const psp_ta::TaStatus st = psp_ta::extract_ta_binary(
            psp.ta_fw_blob, static_cast<size_t>(psp.ta_fw_blob_size),
            psp_ta::TaFwType::Asd, asdSlice);
        if (st == psp_ta::TaStatus::Ok && asdSlice.size > 0u) {
            if (asdSlice.size > psp.fwPriSize) return kIOReturnNoSpace;
            uint64_t zeroLen = (static_cast<uint64_t>(asdSlice.size) + (psp_ta::kTaBufAlignBytes - 1ull)) &
                               ~(psp_ta::kTaBufAlignBytes - 1ull);
            if (zeroLen > psp.fwPriSize) zeroLen = psp.fwPriSize;
            if (!bar0_range_ok(dev, psp.fwPriVramOff, zeroLen)) return kIOReturnNoSpace;
            bar0_memset_vram(dev, psp.fwPriVramOff, 0u, zeroLen);
            bar0_memcpy_to_vram(dev, psp.fwPriVramOff, asdSlice.data, asdSlice.size);
            amdgpu_hdp_flush(dev);
            psp.asd.parsed         = true;
            psp.asd.size_bytes     = asdSlice.size;
            psp.asd.fw_version     = asdSlice.fw_version;
            psp.asd.ucode_mc_addr  = psp.fwPriBusAddr;
            psp.asd.ucode_vram_off = psp.fwPriVramOff;
        }
    }

    if (!psp.asd.parsed || psp.asd.size_bytes == 0u) return kIOReturnSuccess;

    uint8_t cmd_buf[kPSPGfxCmdRespSize];
    memset(cmd_buf, 0, sizeof(cmd_buf));
    auto *hdr = reinterpret_cast<PSPGfxCmdRespHeader *>(cmd_buf);
    hdr->cmd_id = PSPGfxCmd::LOAD_ASD;

    auto *words = reinterpret_cast<uint32_t *>(cmd_buf + sizeof(PSPGfxCmdRespHeader));
    words[0] = static_cast<uint32_t>(psp.asd.ucode_mc_addr & 0xFFFFFFFFu);
    words[1] = static_cast<uint32_t>(psp.asd.ucode_mc_addr >> 32);
    words[2] = psp.asd.size_bytes;

    uint32_t resp = 0;
    const kern_return_t r = psp_ring_cmd_submit(guard, dev, psp, cmd_buf, kPSPGfxCmdRespSize, &resp);
    psp.asd.resp_status = resp;
    if (r != kIOReturnSuccess) {
        PSP_LOG("asd_init: ring submit failed kr=%#x resp=%#x",
                static_cast<unsigned>(r), resp);
        return r;
    }
    if (resp != 0u) {
        PSP_LOG("asd_init: PSP rejected LOAD_ASD resp=%#x", resp);
        return kIOReturnIOError;
    }

    psp.asd.session_id = RBAR0_32(dev, psp.cmdVramOff + psp_ta::kPspGfxRespSessionOff);
    psp.asd.loaded     = true;
    PSP_LOG("asd_init: loaded sid=%#x ver=%#x size=%u",
            psp.asd.session_id, psp.asd.fw_version, psp.asd.size_bytes);
    return kIOReturnSuccess;
}

kern_return_t psp_parse_sos_microcode(PSPContext &psp,
                                      const uint8_t *fw_data, uint64_t fw_size) {
    psp.sos = psp.sys = psp.kdb = psp.toc = psp.spl = psp.rl =
        psp.soc_drv = psp.intf_drv = psp.dbg_drv = psp.ras_drv =
        psp.ipkeymgr_drv = psp.spdm_drv = psp.sys_drv_aux =
        psp.sos_aux = PSPContext::PSPSubBin {};

    if (fw_data == nullptr || fw_size < sizeof(common_firmware_header)) return kIOReturnBadArgument;

    common_firmware_header hdr {};
    memcpy(&hdr, fw_data, sizeof(hdr));
    const uint32_t ucode_off = hdr.ucode_array_offset_bytes;
    if (ucode_off > fw_size) return kIOReturnBadArgument;
    const uint64_t payload_bytes = fw_size - ucode_off;
    if (hdr.size_bytes != fw_size || hdr.ucode_size_bytes > payload_bytes) {
        return kIOReturnBadArgument;
    }

    const uint8_t *ucode_base = fw_data + ucode_off;
    psp.sos_fw_blob      = fw_data;
    psp.sos_fw_blob_size = fw_size;

    if (hdr.header_version_major == 1u) {
        uint64_t header_bytes = 0;
        switch (hdr.header_version_minor) {
        case 0u: header_bytes = sizeof(psp_firmware_header_v1_0); break;
        case 1u: header_bytes = sizeof(psp_firmware_header_v1_1); break;
        case 2u: header_bytes = sizeof(psp_firmware_header_v1_2); break;
        case 3u: header_bytes = sizeof(psp_firmware_header_v1_3); break;
        default: return kIOReturnUnsupported;
        }
        if (header_bytes > fw_size || header_bytes > ucode_off) return kIOReturnBadArgument;

        const uint64_t desc_count = (header_bytes - sizeof(common_firmware_header)) / sizeof(psp_fw_legacy_bin_desc);
        const uint8_t *desc_ptr   = fw_data + sizeof(common_firmware_header);
        for (uint64_t i = 0; i < desc_count; ++i) {
            psp_fw_legacy_bin_desc d {};
            memcpy(&d, desc_ptr + i * sizeof(d), sizeof(d));
            if (d.offset_bytes > payload_bytes || d.size_bytes > payload_bytes - d.offset_bytes) {
                return kIOReturnBadArgument;
            }
        }
        psp_firmware_header_v1_0 h10 {};
        memcpy(&h10, fw_data, sizeof(h10));
        set_sub_bin(psp.sys, ucode_base, 0u, h10.sos.offset_bytes, hdr.ucode_version);
        set_sub_bin(psp.sos, ucode_base, h10.sos.offset_bytes, h10.sos.size_bytes, h10.sos.fw_version);
        psp.sosFwVersion = psp.sos.fw_version;
        if (hdr.header_version_minor >= 1u) {
            psp_firmware_header_v1_1 h11 {};
            memcpy(&h11, fw_data, sizeof(h11));
            set_sub_bin(psp.toc, ucode_base, h11.toc.offset_bytes, h11.toc.size_bytes, h11.toc.fw_version);
            set_sub_bin(psp.kdb, ucode_base, h11.kdb.offset_bytes, h11.kdb.size_bytes, h11.kdb.fw_version);
        }
        if (hdr.header_version_minor == 2u) {
            psp_firmware_header_v1_2 h12 {};
            memcpy(&h12, fw_data, sizeof(h12));
            set_sub_bin(psp.kdb, ucode_base, h12.kdb.offset_bytes, h12.kdb.size_bytes, h12.kdb.fw_version);
        }
        if (hdr.header_version_minor == 3u) {
            psp_firmware_header_v1_3 h13 {};
            memcpy(&h13, fw_data, sizeof(h13));
            set_sub_bin(psp.spl, ucode_base, h13.spl.offset_bytes, h13.spl.size_bytes, h13.spl.fw_version);
            set_sub_bin(psp.rl, ucode_base, h13.rl.offset_bytes, h13.rl.size_bytes, h13.rl.fw_version);
            set_sub_bin(psp.sys_drv_aux, ucode_base, h13.sys_drv_aux.offset_bytes, h13.sys_drv_aux.size_bytes, h13.sys_drv_aux.fw_version);
            set_sub_bin(psp.sos_aux, ucode_base, h13.sos_aux.offset_bytes, h13.sos_aux.size_bytes, h13.sos_aux.fw_version);
        }
        return kIOReturnSuccess;
    }

    if (hdr.header_version_major == 2u) {
        if (hdr.header_version_minor > 1u) return kIOReturnUnsupported;
        const uint64_t header_bytes = (hdr.header_version_minor == 0u)
                                          ? sizeof(psp_firmware_header_v2_0)
                                          : sizeof(psp_firmware_header_v2_1);
        if (header_bytes > fw_size || header_bytes > ucode_off) return kIOReturnBadArgument;

        uint32_t count = 0;
        memcpy(&count, fw_data + sizeof(common_firmware_header), sizeof(count));
        if (count > 64u) return kIOReturnBadArgument;
        if (count > (ucode_off - header_bytes) / sizeof(psp_fw_bin_desc)) return kIOReturnBadArgument;

        const uint8_t *desc_ptr = fw_data + header_bytes;
        for (uint32_t i = 0; i < count; ++i) {
            psp_fw_bin_desc d {};
            memcpy(&d, desc_ptr + i * sizeof(d), sizeof(d));
            if (d.offset_bytes > payload_bytes || d.size_bytes > payload_bytes - d.offset_bytes) {
                return kIOReturnBadArgument;
            }
            switch (d.fw_type) {
            case PSP_FW_TYPE_PSP_SOS:          set_sub_bin(psp.sos, ucode_base, d.offset_bytes, d.size_bytes, d.fw_version); break;
            case PSP_FW_TYPE_PSP_SYS_DRV:      set_sub_bin(psp.sys, ucode_base, d.offset_bytes, d.size_bytes, d.fw_version); break;
            case PSP_FW_TYPE_PSP_KDB:          set_sub_bin(psp.kdb, ucode_base, d.offset_bytes, d.size_bytes, d.fw_version); break;
            case PSP_FW_TYPE_PSP_TOC:          set_sub_bin(psp.toc, ucode_base, d.offset_bytes, d.size_bytes, d.fw_version); break;
            case PSP_FW_TYPE_PSP_SPL:          set_sub_bin(psp.spl, ucode_base, d.offset_bytes, d.size_bytes, d.fw_version); break;
            case PSP_FW_TYPE_PSP_RL:           set_sub_bin(psp.rl, ucode_base, d.offset_bytes, d.size_bytes, d.fw_version); break;
            case PSP_FW_TYPE_PSP_SOC_DRV:      set_sub_bin(psp.soc_drv, ucode_base, d.offset_bytes, d.size_bytes, d.fw_version); break;
            case PSP_FW_TYPE_PSP_INTF_DRV:     set_sub_bin(psp.intf_drv, ucode_base, d.offset_bytes, d.size_bytes, d.fw_version); break;
            case PSP_FW_TYPE_PSP_DBG_DRV:      set_sub_bin(psp.dbg_drv, ucode_base, d.offset_bytes, d.size_bytes, d.fw_version); break;
            case PSP_FW_TYPE_PSP_RAS_DRV:      set_sub_bin(psp.ras_drv, ucode_base, d.offset_bytes, d.size_bytes, d.fw_version); break;
            case PSP_FW_TYPE_PSP_IPKEYMGR_DRV: set_sub_bin(psp.ipkeymgr_drv, ucode_base, d.offset_bytes, d.size_bytes, d.fw_version); break;
            case PSP_FW_TYPE_PSP_SPDM_DRV:     set_sub_bin(psp.spdm_drv, ucode_base, d.offset_bytes, d.size_bytes, d.fw_version); break;
            default: break;
            }
        }
        psp.sosFwVersion = psp.sos.fw_version;
        return kIOReturnSuccess;
    }

    return kIOReturnUnsupported;
}

kern_return_t psp_load_sos_package(DeviceContext &dev, PSPContext &psp) {
    if (psp_is_sos_alive(dev)) {
        psp.sosAlive = true;
        return kIOReturnSuccess;
    }

    struct Step {
        const char *name;
        const PSPContext::PSPSubBin *bin;
        uint32_t bl_cmd;
    } steps[] = {
        { "KDB",      &psp.kdb,          PSP_BL__LOAD_KEY_DATABASE  },
        { "SPL",      &psp.spl,          PSP_BL__LOAD_TOS_SPL_TABLE },
        { "SYS_DRV",  &psp.sys,          PSP_BL__LOAD_SYSDRV        },
        { "SOC_DRV",  &psp.soc_drv,      PSP_BL__LOAD_SOCDRV        },
        { "INTF_DRV", &psp.intf_drv,     PSP_BL__LOAD_INTFDRV       },
        { "HAD_DRV",  &psp.dbg_drv,      PSP_BL__LOAD_HADDRV        },
        { "RAS_DRV",  &psp.ras_drv,      PSP_BL__LOAD_RASDRV        },
        { "IPKEYMGR", &psp.ipkeymgr_drv, PSP_BL__LOAD_IPKEYMGRDRV   },
    };
    for (const Step &s : steps) {
        if (!s.bin->start_addr || s.bin->size_bytes == 0ull) continue;
        const kern_return_t r = psp_bootloader_load_component(
            dev, psp, s.bin->start_addr, s.bin->size_bytes, s.bl_cmd);
        if (r != kIOReturnSuccess) return r;
    }

    if (!psp.sos.start_addr || psp.sos.size_bytes == 0ull) return kIOReturnBadArgument;
    psp.sosFirmware     = psp.sos.start_addr;
    psp.sosFirmwareSize = psp.sos.size_bytes;
    const kern_return_t r = psp_load_sos(dev, psp);
    psp.sosFirmware     = nullptr;
    psp.sosFirmwareSize = 0;
    return r;
}

kern_return_t psp_load_dmub_fw(DeviceContext &dev, PSPContext &psp,
                               const FirmwareLoader &loader) {
    uint64_t bus = 0;
    uint32_t sz  = 0;
    const kern_return_t r = loader.get_payload(PSPGfxFwType::DMUB, bus, sz);
    if (r != kIOReturnSuccess) return r;
    return psp_load_ip_fw(dev, psp, bus, sz, PSPGfxFwType::DMUB);
}

kern_return_t psp_load_non_psp_fw(DeviceContext &dev, PSPContext &psp,
                                  const FirmwareLoader &loader) {
    uint64_t fwBusAddr = 0;
    uint32_t fwSize    = 0;
    kern_return_t r    = kIOReturnSuccess;

    // 1. SMU PMFW
    r = loader.get_payload(PSPGfxFwType::SMU, fwBusAddr, fwSize);
    if (r != kIOReturnSuccess) return r;
    r = psp_load_ip_fw(dev, psp, fwBusAddr, fwSize, PSPGfxFwType::SMU);
    if (r != kIOReturnSuccess) return r;

    // 2. IMU (IRAM + DRAM)
    const uint32_t imuTypes[] = { PSPGfxFwType::IMU_I, PSPGfxFwType::IMU_D };
    for (uint32_t t : imuTypes) {
        r = loader.get_payload(t, fwBusAddr, fwSize);
        if (r == kIOReturnUnsupported) continue;
        if (r != kIOReturnSuccess) return r;
        r = psp_load_ip_fw(dev, psp, fwBusAddr, fwSize, t);
        if (r != kIOReturnSuccess) return r;
    }

    // 3. CP RS64 (PFP, ME, MEC + per-pipe stacks)
    const uint32_t cpTypes[] = {
        PSPGfxFwType::RS64_PFP,    PSPGfxFwType::RS64_PFP_P0, PSPGfxFwType::RS64_PFP_P1,
        PSPGfxFwType::RS64_ME,     PSPGfxFwType::RS64_ME_P0,  PSPGfxFwType::RS64_ME_P1,
        PSPGfxFwType::RS64_MEC,    PSPGfxFwType::RS64_MEC_P0, PSPGfxFwType::RS64_MEC_P1,
        PSPGfxFwType::RS64_MEC_P2, PSPGfxFwType::RS64_MEC_P3,
    };
    for (uint32_t t : cpTypes) {
        r = loader.get_payload(t, fwBusAddr, fwSize);
        if (r == kIOReturnUnsupported) continue;
        if (r != kIOReturnSuccess) return r;
        r = psp_load_ip_fw(dev, psp, fwBusAddr, fwSize, t);
        if (r != kIOReturnSuccess) return r;
    }

    // 4. SDMA RS64 TH0
    r = loader.get_payload(PSPGfxFwType::SDMA_UCODE_TH0, fwBusAddr, fwSize);
    if (r != kIOReturnUnsupported) {
        if (r != kIOReturnSuccess) return r;
        r = psp_load_ip_fw(dev, psp, fwBusAddr, fwSize, PSPGfxFwType::SDMA_UCODE_TH0);
        if (r != kIOReturnSuccess) return r;
    }

    // 5. Uni-MES (SCHED + KIQ pipes)
    const uint32_t mesTypes[] = {
        PSPGfxFwType::CP_MES,     PSPGfxFwType::CP_MES_DATA,
        PSPGfxFwType::CP_MES_KIQ, PSPGfxFwType::MES_KIQ_STACK,
    };
    for (uint32_t t : mesTypes) {
        r = loader.get_payload(t, fwBusAddr, fwSize);
        if (r == kIOReturnUnsupported) continue;
        if (r != kIOReturnSuccess) return r;
        r = psp_load_ip_fw(dev, psp, fwBusAddr, fwSize, t);
        if (r != kIOReturnSuccess) return r;
    }

    // 6. RLC sub-bins with RLC_G last, immediately triggering AUTOLOAD_RLC.
    const uint32_t rlcTypes[] = {
        PSPGfxFwType::GLOBAL_TAP_DELAYS,
        PSPGfxFwType::SE0_TAP_DELAYS,
        PSPGfxFwType::SE1_TAP_DELAYS,
        PSPGfxFwType::SE2_TAP_DELAYS,
        PSPGfxFwType::SE3_TAP_DELAYS,
        PSPGfxFwType::RLC_RESTORE_LIST_SRM_CNTL,
        PSPGfxFwType::RLC_RESTORE_LIST_GPM_MEM,
        PSPGfxFwType::RLC_RESTORE_LIST_SRM_MEM,
        PSPGfxFwType::RLC_IRAM,
        PSPGfxFwType::RLC_DRAM_BOOT,
        PSPGfxFwType::RLC_P,
        PSPGfxFwType::RLC_V,
        PSPGfxFwType::RLC_G,
    };
    for (uint32_t t : rlcTypes) {
        r = loader.get_payload(t, fwBusAddr, fwSize);
        if (r == kIOReturnUnsupported) continue;
        if (r != kIOReturnSuccess) return r;
        r = psp_load_ip_fw(dev, psp, fwBusAddr, fwSize, t);
        if (r != kIOReturnSuccess) return r;

        if (t == PSPGfxFwType::RLC_G) {
            r = psp_rlc_autoload_start(dev, psp);
            if (r != kIOReturnSuccess) return r;
        }
    }

    psp.firmwareLoadComplete = true;
    PSP_LOG("load_non_psp_fw: complete");
    return kIOReturnSuccess;
}

namespace {

kern_return_t ta_status_to_kr(psp_ta::TaStatus st) {
    switch (st) {
    case psp_ta::TaStatus::Ok:                 return kIOReturnSuccess;
    case psp_ta::TaStatus::NotFound:           return kIOReturnNotFound;
    case psp_ta::TaStatus::AlreadyLoaded:      return kIOReturnBusy;
    case psp_ta::TaStatus::NotLoaded:          return kIOReturnNotReady;
    case psp_ta::TaStatus::KillSwitchDisabled: return kIOReturnNotPermitted;
    case psp_ta::TaStatus::MisalignedAddress:  return kIOReturnNotAligned;
    case psp_ta::TaStatus::UnsupportedVersion: return kIOReturnUnsupported;
    case psp_ta::TaStatus::PspError:           return kIOReturnError;
    default:                                   return kIOReturnBadArgument;
    }
}

bool ta_blocked_by_hdcp_killswitch(const PSPContext &psp, psp_ta::TaFwType fwType) {
    return psp.hdcpDisabledByKillSwitch &&
           (fwType == psp_ta::TaFwType::Hdcp || fwType == psp_ta::TaFwType::Dtm);
}

} // anonymous namespace

void psp_ta_set_hdcp_policy(PSPContext &psp, bool argPresent, uint32_t argValue) {
    psp.hdcpDisabledByKillSwitch = !psp_ta::hdcp_policy_enabled(argPresent, argValue);
}

kern_return_t psp_ta_load(DeviceContext &dev, PSPContext &psp,
                          psp_ta::TaFwType fwType,
                          const uint8_t *taContainer, uint64_t taContainerSize,
                          uint64_t shmemBusAddr, uint32_t shmemSize,
                          uint32_t *outSessionId, uint32_t *outRespStatus) {
    if (outSessionId) *outSessionId = psp_ta::kInvalidTaSessionId;
    if (outRespStatus) *outRespStatus = 0u;
    const PspGuard guard;
    if (!guard.lock) return kIOReturnNoMemory;

    if (!psp.sosAlive || !psp.ringCreated || !psp.tmrSetUp || psp.fwPriSize == 0ull) {
        return kIOReturnNotReady;
    }
    if (!psp_ta::is_known_ta_type(fwType)) {
        return kIOReturnBadArgument;
    }
    if (ta_blocked_by_hdcp_killswitch(psp, fwType)) {
        PSP_LOG("ta_load(type=%u): blocked by garnet-hdcp=0 kill-switch",
                static_cast<unsigned>(fwType));
        return kIOReturnNotPermitted;
    }
    if (!psp.taSessions.can_load(fwType)) {
        return kIOReturnBusy;
    }

    const uint8_t *blobPtr = taContainer;
    uint64_t blobSize      = taContainerSize;
    if (blobPtr == nullptr && blobSize == 0ull) {
        blobPtr  = psp.ta_fw_blob;
        blobSize = psp.ta_fw_blob_size;
    }
    if (blobPtr == nullptr || blobSize == 0ull) {
        PSP_LOG("ta_load(type=%u): TA firmware container absent",
                static_cast<unsigned>(fwType));
        return kIOReturnNotFound;
    }

    psp_ta::TaBinarySlice slice {};
    const psp_ta::TaStatus parseSt = psp_ta::extract_ta_binary(
        blobPtr, static_cast<size_t>(blobSize), fwType, slice);
    if (parseSt != psp_ta::TaStatus::Ok) {
        PSP_LOG("ta_load(type=%u): TA validation failed (st=%u)",
                static_cast<unsigned>(fwType), static_cast<unsigned>(parseSt));
        return ta_status_to_kr(parseSt);
    }

    const psp_ta::TaStatus shmSt = psp_ta::validate_shmem_for_ta(fwType, shmemBusAddr, shmemSize);
    if (shmSt != psp_ta::TaStatus::Ok) {
        return ta_status_to_kr(shmSt);
    }
    if (slice.size > psp.fwPriSize) {
        return kIOReturnNoSpace;
    }

    uint64_t zeroLen = (static_cast<uint64_t>(slice.size) + (psp_ta::kTaBufAlignBytes - 1ull)) &
                       ~static_cast<uint64_t>(psp_ta::kTaBufAlignBytes - 1ull);
    if (zeroLen > psp.fwPriSize) zeroLen = psp.fwPriSize;
    if (!bar0_range_ok(dev, psp.fwPriVramOff, zeroLen)) {
        return kIOReturnNoSpace;
    }

    psp_ta::PspGfxCmdResp cmd {};
    const psp_ta::TaStatus buildSt = psp_ta::build_load_ta_cmd(
        psp.fwPriBusAddr, slice.size, shmemBusAddr, shmemSize, cmd);
    if (buildSt != psp_ta::TaStatus::Ok) {
        return ta_status_to_kr(buildSt);
    }

    bar0_memset_vram(dev, psp.fwPriVramOff, 0u, zeroLen);
    bar0_memcpy_to_vram(dev, psp.fwPriVramOff, slice.data, slice.size);
    amdgpu_hdp_flush(dev);

    uint32_t resp = 0u;
    const kern_return_t r = psp_ring_cmd_submit(guard, dev, psp, &cmd, sizeof(cmd), &resp);
    if (outRespStatus) *outRespStatus = resp;
    if (r != kIOReturnSuccess) {
        PSP_LOG("ta_load(type=%u): ring submit failed kr=%#x resp=%#x",
                static_cast<unsigned>(fwType), static_cast<unsigned>(r), resp);
        return r;
    }

    const uint32_t sessionId = RBAR0_32(dev, psp.cmdVramOff + psp_ta::kPspGfxRespSessionOff);
    const psp_ta::TaStatus respSt = psp_ta::validate_load_response(resp, sessionId);
    if (respSt != psp_ta::TaStatus::Ok) {
        PSP_LOG("ta_load(type=%u): invalid PSP load response resp=%#x sid=%#x",
                static_cast<unsigned>(fwType), resp, sessionId);
        return ta_status_to_kr(respSt);
    }

    const psp_ta::TaStatus recSt = psp.taSessions.record_loaded(
        fwType, sessionId, slice.fw_version, shmemBusAddr, shmemSize);
    if (recSt != psp_ta::TaStatus::Ok) {
        return ta_status_to_kr(recSt);
    }
    if (outSessionId) *outSessionId = sessionId;

    PSP_LOG("ta_load(type=%u): loaded sid=%#x ver=%#x size=%u",
            static_cast<unsigned>(fwType), sessionId, slice.fw_version, slice.size);
    return kIOReturnSuccess;
}

kern_return_t psp_ta_invoke(DeviceContext &dev, PSPContext &psp,
                            psp_ta::TaFwType fwType, uint32_t taCmdId,
                            const psp_ta::PspGfxBufDesc *extraDescs,
                            uint32_t numExtraDescs,
                            uint32_t *outRespStatus) {
    if (outRespStatus) *outRespStatus = 0u;
    const PspGuard guard;
    if (!guard.lock) return kIOReturnNoMemory;

    if (!psp.sosAlive || !psp.ringCreated || !psp.tmrSetUp) {
        return kIOReturnNotReady;
    }
    if (ta_blocked_by_hdcp_killswitch(psp, fwType)) {
        return kIOReturnNotPermitted;
    }

    const psp_ta::TaSessionSlot *slot = psp.taSessions.get(fwType);
    if (!slot || !slot->is_loaded()) {
        return kIOReturnNotReady;
    }

    psp_ta::PspGfxCmdResp cmd {};
    const psp_ta::TaStatus buildSt = psp_ta::build_invoke_ta_cmd(
        slot->session_id, taCmdId, extraDescs, numExtraDescs, cmd);
    if (buildSt != psp_ta::TaStatus::Ok) {
        return ta_status_to_kr(buildSt);
    }

    amdgpu_hdp_flush(dev);

    uint32_t resp = 0u;
    const kern_return_t r = psp_ring_cmd_submit(guard, dev, psp, &cmd, sizeof(cmd), &resp);
    if (outRespStatus) *outRespStatus = resp;
    const uint32_t recordedStatus = (r == kIOReturnSuccess) ? 0u : ((resp != 0u) ? resp : 0xFFFFFFFFu);
    psp.taSessions.record_invoke_result(fwType, recordedStatus);

    if (r != kIOReturnSuccess) {
        PSP_LOG("ta_invoke(type=%u cmd=%#x sid=%#x): failed kr=%#x resp=%#x",
                static_cast<unsigned>(fwType), taCmdId, slot->session_id,
                static_cast<unsigned>(r), resp);
        return r;
    }

    amdgpu_hdp_invalidate(dev);
    return kIOReturnSuccess;
}

namespace {

kern_return_t ta_unload_locked(const PspGuard &guard, DeviceContext &dev, PSPContext &psp,
                               psp_ta::TaFwType fwType,
                               uint32_t *outRespStatus) {
    if (outRespStatus) *outRespStatus = 0u;

    const psp_ta::TaSessionSlot *slot = psp.taSessions.get(fwType);
    if (!slot) return kIOReturnBadArgument;
    if (!slot->is_loaded()) return kIOReturnSuccess;

    const uint32_t sid = slot->session_id;
    if (!psp.sosAlive || !psp.ringCreated) {
        psp.taSessions.mark_unloaded(fwType, 0xFFFFFFFFu);
        return kIOReturnNotReady;
    }

    psp_ta::PspGfxCmdResp cmd {};
    const psp_ta::TaStatus buildSt = psp_ta::build_unload_ta_cmd(sid, cmd);
    if (buildSt != psp_ta::TaStatus::Ok) {
        psp.taSessions.mark_unloaded(fwType, 0xFFFFFFFFu);
        return ta_status_to_kr(buildSt);
    }

    uint32_t resp = 0u;
    const kern_return_t r = psp_ring_cmd_submit(guard, dev, psp, &cmd, sizeof(cmd), &resp);
    if (outRespStatus) *outRespStatus = resp;

    // Always clear session ownership so unloaded or failed session IDs cannot leak.
    psp.taSessions.mark_unloaded(fwType, resp);
    if (r != kIOReturnSuccess) {
        PSP_LOG("ta_unload(type=%u sid=%#x): failed kr=%#x resp=%#x",
                static_cast<unsigned>(fwType), sid, static_cast<unsigned>(r), resp);
        return r;
    }

    PSP_LOG("ta_unload(type=%u sid=%#x): ok", static_cast<unsigned>(fwType), sid);
    return kIOReturnSuccess;
}

kern_return_t ta_unload_all_locked(const PspGuard &guard, DeviceContext &dev, PSPContext &psp) {
    psp_ta::TaFwType order[psp_ta::kMaxTaSlots] {};
    const uint32_t count = psp.taSessions.build_unload_order(order);
    kern_return_t firstErr = kIOReturnSuccess;
    for (uint32_t i = 0u; i < count; ++i) {
        const kern_return_t r = ta_unload_locked(guard, dev, psp, order[i], nullptr);
        if (r != kIOReturnSuccess && firstErr == kIOReturnSuccess) {
            firstErr = r;
        }
    }
    return firstErr;
}

} // anonymous namespace

kern_return_t psp_ta_unload(DeviceContext &dev, PSPContext &psp,
                            psp_ta::TaFwType fwType,
                            uint32_t *outRespStatus) {
    const PspGuard guard;
    if (!guard.lock) return kIOReturnNoMemory;
    return ta_unload_locked(guard, dev, psp, fwType, outRespStatus);
}

kern_return_t psp_ta_unload_all(DeviceContext &dev, PSPContext &psp) {
    const PspGuard guard;
    if (!guard.lock) return kIOReturnNoMemory;
    return ta_unload_all_locked(guard, dev, psp);
}

} // namespace amdgpu
