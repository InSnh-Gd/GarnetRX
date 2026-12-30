// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetUserClient.cpp: Diagnostic & control user client (selectors 0..30,
// per-client VRAM allocation table, legacy refusal when native VM is armed,
// and strictly read-only 'FBSC'/'FBVR' diagnostic memory mappings).

#include "GarnetUserClient.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <string.h>

#include "GarnetDriver.hpp"
#include "garnet_version.h"
#include "amd/amdgpu_init.h"
#include "amd/amdgpu_smu.h"
#include "amd/garnet_fan_control.hpp"
#include "amd/garnet_vcn_device.h"
#include "amd/native_s1c.h"
#include "amd/rdna4_log.h"
#include "dcn/dcn.hpp"
#include "dcn/dcn41_hazard_pure.h"
#include "dcn/dcn_hdr_refwhite.hpp"
#include "dcn41_allow.h"
#include "garnet_uc_readonly_pure.h"

#define super IOUserClient

namespace {
constexpr uint32_t kMemFBScanout = 0x46425343u; // 'FBSC'
constexpr uint32_t kMemFBVram    = 0x46425652u; // 'FBVR'
} // namespace

OSDefineMetaClassAndStructors(GarnetUserClient, IOUserClient)

GarnetUserClient *GarnetUserClient::withDriver(GarnetDriver *driver, task_t task, bool readOnly) {
    if (!driver || !task) return nullptr;
    if (!readOnly &&
        IOUserClient::clientHasPrivilege(task, kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
        return nullptr;
    }
    GarnetUserClient *uc = OSTypeAlloc(GarnetUserClient);
    if (!uc) return nullptr;
    if (!uc->initWithTask(task, nullptr, 0u, nullptr)) {
        uc->release();
        return nullptr;
    }
    driver->retain();
    uc->fDriver   = driver;
    uc->fTask     = task;
    uc->fReadOnly = readOnly;
    uc->fLock     = IOLockAlloc();
    if (!uc->fLock) {
        uc->release();
        return nullptr;
    }
    return uc;
}

bool GarnetUserClient::start(IOService *provider) {
    if (!super::start(provider)) return false;
    if (!fDriver) {
        GarnetDriver *drv = OSDynamicCast(GarnetDriver, provider);
        if (drv) {
            drv->retain();
            fDriver = drv;
        }
    }
    return fDriver != nullptr;
}

void GarnetUserClient::releaseAllAllocs() {
    if (!fLock || !fDriver) return;
    IOLockLock(fLock);
    auto *ctx = fDriver->bringupContext();
    for (uint32_t i = 0u; i < kMaxAllocs; ++i) {
        if (fAllocs[i].used) {
            if (ctx) amdgpu::n1c_vram_free_excl(*ctx, fAllocs[i].a);
            fAllocs[i].used = false;
            fAllocs[i].a = amdgpu::VRAMAllocation{};
        }
    }
    IOLockUnlock(fLock);
}

IOReturn GarnetUserClient::clientClose(void) {
    amdgpu::fan_on_client_close(reinterpret_cast<uint64_t>(this));
    releaseAllAllocs();
    terminate();
    return kIOReturnSuccess;
}

IOReturn GarnetUserClient::clientDied(void) {
    return clientClose();
}

void GarnetUserClient::stop(IOService *provider) {
    amdgpu::fan_on_client_close(reinterpret_cast<uint64_t>(this));
    releaseAllAllocs();
    super::stop(provider);
}

void GarnetUserClient::free(void) {
    if (fLock) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
    if (fDriver) {
        fDriver->release();
        fDriver = nullptr;
    }
    super::free();
}

IOReturn GarnetUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                          IOExternalMethodDispatch *, OSObject *, void *) {
    if (!args || !fDriver || !fLock) return kIOReturnBadArgument;
    if (fReadOnly && !garnet_uc_readonly::selector_allowed(selector)) {
        return kIOReturnNotPrivileged;
    }
    if (args->structureInputDescriptor != nullptr || args->structureOutputDescriptor != nullptr) {
        return kIOReturnBadArgument;
    }
    if ((args->scalarInputCount > 0u && args->scalarInput == nullptr) ||
        (args->scalarOutputCount > 0u && args->scalarOutput == nullptr) ||
        (args->structureInputSize > 0u && args->structureInput == nullptr) ||
        (args->structureOutputSize > 0u && args->structureOutput == nullptr)) {
        return kIOReturnBadArgument;
    }
    auto *ctx = fDriver->bringupContext();
    auto *dev = fDriver->deviceContext();
    if (!ctx || !dev) return kIOReturnNotReady;

    switch (selector) {
    case kRDNA4SelGetInfo: {
        if (args->scalarOutputCount < 6u) return kIOReturnBadArgument;
        fDriver->publishInterruptCounters();
        fDriver->publishGfxOffProperties();
        args->scalarOutput[0] = RDNA4_UC_ABI_VERSION;
        args->scalarOutput[1] = GARNET_KEXT_BUILD;
        args->scalarOutput[2] = static_cast<uint64_t>(fDriver->vramMB) << 20;
        args->scalarOutput[3] = fDriver->bar0Limit;
        args->scalarOutput[4] = static_cast<uint64_t>(ctx->reached);
        args->scalarOutput[5] = amdgpu::n1c_hung() ? 1ull : 0ull;
        return kIOReturnSuccess;
    }

    case kRDNA4SelAllocVRAM: {
        if (amdgpu::n1c_refuse_legacy(amdgpu::kN1cSiteAllocVRAM)) return kIOReturnNotPermitted;
        if (args->scalarInputCount < 2u || args->scalarOutputCount < 2u) return kIOReturnBadArgument;
        const uint64_t size = args->scalarInput[0];
        const uint64_t align = args->scalarInput[1] ? args->scalarInput[1] : 4096ull;
        IOLockLock(fLock);
        uint32_t slot = kMaxAllocs;
        for (uint32_t i = 0u; i < kMaxAllocs; ++i) {
            if (!fAllocs[i].used) { slot = i; break; }
        }
        if (slot >= kMaxAllocs) { IOLockUnlock(fLock); return kIOReturnNoResources; }
        amdgpu::VRAMAllocation a {};
        if (!amdgpu::n1c_vram_alloc_excl(*ctx, size, align, &a)) {
            IOLockUnlock(fLock);
            return kIOReturnNoMemory;
        }
        fAllocs[slot].used = true;
        fAllocs[slot].a = a;
        IOLockUnlock(fLock);
        args->scalarOutput[0] = slot + 1u;
        args->scalarOutput[1] = a.gpu_va;
        return kIOReturnSuccess;
    }

    case kRDNA4SelFreeVRAM: {
        if (amdgpu::n1c_refuse_legacy(amdgpu::kN1cSiteFreeVRAM)) return kIOReturnNotPermitted;
        if (args->scalarInputCount < 1u) return kIOReturnBadArgument;
        const uint64_t h = args->scalarInput[0];
        if (h == 0ull || h > kMaxAllocs) return kIOReturnBadArgument;
        IOLockLock(fLock);
        if (!fAllocs[h - 1u].used) { IOLockUnlock(fLock); return kIOReturnNotFound; }
        amdgpu::n1c_vram_free_excl(*ctx, fAllocs[h - 1u].a);
        fAllocs[h - 1u].used = false;
        fAllocs[h - 1u].a = amdgpu::VRAMAllocation{};
        IOLockUnlock(fLock);
        return kIOReturnSuccess;
    }

    case kRDNA4SelWriteVRAM:
        if (amdgpu::n1c_refuse_legacy(amdgpu::kN1cSiteWriteVRAM)) return kIOReturnNotPermitted;
        return kIOReturnUnsupported;

    case kRDNA4SelReadVRAM: {
        if (args->scalarInputCount < 1u || !args->structureOutput ||
            args->structureOutputSize == 0u || args->structureOutputSize > RDNA4_UC_MAX_XFER ||
            (args->structureOutputSize & 3u) != 0u) {
            return kIOReturnBadArgument;
        }
        const uint64_t off = args->scalarInput[0];
        if ((off & 3ull) != 0ull) return kIOReturnBadArgument;
        amdgpu::ScopedGfxOffGuard gfxOffGuard(*dev);
        if (!gfxOffGuard.ok()) return gfxOffGuard.status();
        const bool ok = fDriver->vramReadMM(off, static_cast<uint32_t *>(args->structureOutput),
                                            static_cast<uint32_t>(args->structureOutputSize >> 2));
        return ok ? kIOReturnSuccess : kIOReturnIOError;
    }

    case kRDNA4SelReadReg: {
        if (args->scalarInputCount < 1u || args->scalarOutputCount < 1u) return kIOReturnBadArgument;
        const uint64_t reg = args->scalarInput[0];
        const uint32_t bar5Dwords = static_cast<uint32_t>(fDriver->bar5Size >> 2);
        if (reg > 0xFFFFFFFFull || bar5Dwords == 0u || reg >= bar5Dwords) {
            return kIOReturnBadArgument;
        }
        const uint32_t reg32 = static_cast<uint32_t>(reg);
        if (reg32 == rdna4dcn_hazard::kAbsOdmMemPwrCtrl2 ||
            (dev->ip.isResolved(amdgpu::IPBlock::DMU, 2) &&
             reg32 == dev->ip.getBase(amdgpu::IPBlock::DMU, 2) + rdna4dcn_hazard::kSeg2OdmMemPwrCtrl2) ||
            dcn41_allow_classify(reg32, bar5Dwords, nullptr, nullptr) == DCN41_ALLOW_INDIRECT) {
            return kIOReturnNotPermitted;
        }
        amdgpu::ScopedGfxOffGuard gfxOffGuard(*dev);
        if (!gfxOffGuard.ok()) return gfxOffGuard.status();
        args->scalarOutput[0] = fDriver->mmioRead32(reg32);
        return kIOReturnSuccess;
    }

    case kRDNA4SelGetLog: {
        if (!args->structureOutput || args->structureOutputSize == 0u) return kIOReturnBadArgument;
        uint32_t cap = static_cast<uint32_t>(args->structureOutputSize);
        if (cap > RDNA4_UC_MAX_XFER) cap = RDNA4_UC_MAX_XFER;
        const bool consume = (args->scalarInputCount >= 1u && args->scalarInput[0] != 0ull);
        uint32_t got = 0u;
        uint64_t aux0 = 0ull, dropped = 0ull;
        if (consume) {
            got = amdgpu::rdna4_log_consume(args->structureOutput, cap, &aux0, &dropped);
        } else {
            const uint32_t off = (args->scalarInputCount >= 2u) ? static_cast<uint32_t>(args->scalarInput[1]) : 0u;
            got = amdgpu::rdna4_log_read(off, args->structureOutput, cap, &aux0, &dropped);
        }
        if (args->scalarOutputCount >= 1u) args->scalarOutput[0] = got;
        if (args->scalarOutputCount >= 2u) args->scalarOutput[1] = aux0;
        if (args->scalarOutputCount >= 3u) args->scalarOutput[2] = dropped;
        args->structureOutputSize = got;
        return kIOReturnSuccess;
    }

    case kRDNA4SelReadConfig: {
        if (args->scalarInputCount < 1u || args->scalarOutputCount < 1u) return kIOReturnBadArgument;
        const uint64_t off = args->scalarInput[0];
        if ((off & 3ull) != 0ull || off >= 4096ull) return kIOReturnBadArgument;
        IOPCIDevice *pci = fDriver->pci();
        if (!pci) return kIOReturnNotReady;
        const uint32_t off32 = static_cast<uint32_t>(off);
        args->scalarOutput[0] = (off32 >= 0x100u)
                                    ? pci->extendedConfigRead32(off32)
                                    : pci->configRead32(static_cast<UInt8>(off32));
        return kIOReturnSuccess;
    }

    case kRDNA4SelGetState: {
        if (args->scalarOutputCount < 6u) return kIOReturnBadArgument;
        fDriver->publishInterruptCounters();
        fDriver->publishGfxOffProperties();
        uint64_t flags = 0ull;
        if (dev->smuOnline)                       flags |= (1ull << 0);
        if (ctx->kgqMapped)                       flags |= (1ull << 1);
        if (ctx->kcqMapped)                       flags |= (1ull << 2);
        if (fDriver->interruptsArmed())           flags |= (1ull << 3);
        if (amdgpu::n1c_hung())                   flags |= (1ull << 4);
        if (fDriver->s3SuspendedOrQuarantined())  flags |= (1ull << 5);
        if (fDriver->hasVerifiedBar0())           flags |= (1ull << 6);
        if (ctx->gfxOffAllowed)                   flags |= (1ull << 7);
        args->scalarOutput[0] = static_cast<uint64_t>(ctx->reached);
        args->scalarOutput[1] = static_cast<uint64_t>(ctx->failedAt);
        args->scalarOutput[2] = static_cast<uint64_t>(static_cast<uint32_t>(ctx->lastResult));
        args->scalarOutput[3] = flags;
        args->scalarOutput[4] = static_cast<uint64_t>(ctx->smuVersion);
        args->scalarOutput[5] = static_cast<uint64_t>(fDriver->gpuInstanceIndex());
        return kIOReturnSuccess;
    }

    case kRDNA4SelAccelExperiment: {
        if (args->scalarInputCount < 2u || args->scalarOutputCount == 0u) return kIOReturnBadArgument;
        return fDriver->accelExperiment(static_cast<uint32_t>(args->scalarInput[0]),
                                        args->scalarInput[1],
                                        args->scalarOutput,
                                        args->scalarOutputCount);
    }

    case kRDNA4SelReadDcnReg: {
        if (args->scalarInputCount < 1u || args->scalarOutputCount < 1u) return kIOReturnBadArgument;
        const uint64_t reg = args->scalarInput[0];
        const uint32_t bar5Dwords = static_cast<uint32_t>(fDriver->bar5Size >> 2);
        if (reg > 0xFFFFFFFFull || bar5Dwords == 0u || reg >= bar5Dwords) {
            return kIOReturnBadArgument;
        }
        // Fail closed against indirect SMN windows and known Navi 44 bus-freeze registers.
        if (dcn41_allow_classify(static_cast<uint32_t>(reg), bar5Dwords, nullptr, nullptr) !=
            DCN41_ALLOW_OK) {
            return kIOReturnNotPermitted;
        }
        amdgpu::ScopedGfxOffGuard gfxOffGuard(*dev);
        if (!gfxOffGuard.ok()) return gfxOffGuard.status();
        args->scalarOutput[0] = fDriver->mmioRead32(static_cast<uint32_t>(reg));
        return kIOReturnSuccess;
    }

    case kRDNA4SelGetBootSnapshot: {
        if (args->scalarOutputCount < 6u) return kIOReturnBadArgument;
        uint64_t conOff = 0ull, conLen = 0ull;
        uint32_t conW = fDriver->bootFbWidth;
        uint32_t conH = fDriver->bootFbHeight;
        uint32_t conRow = fDriver->bootFbRowBytes;
        (void)fDriver->consoleGeometry(&conOff, &conLen, &conW, &conH, &conRow);
        args->scalarOutput[0] = fDriver->bootFbPhys;
        args->scalarOutput[1] = (conLen != 0ull) ? conLen : fDriver->bootFbSize;
        args->scalarOutput[2] = (static_cast<uint64_t>(conW) << 32) | static_cast<uint64_t>(conH);
        args->scalarOutput[3] = (static_cast<uint64_t>(conRow) << 32) | static_cast<uint64_t>(fDriver->bootFbDepth);
        args->scalarOutput[4] = fDriver->bar0Phys;
        args->scalarOutput[5] = fDriver->bar0Limit;
        if (args->scalarOutputCount >= 7u) args->scalarOutput[6] = fDriver->bar0Size;
        if (args->scalarOutputCount >= 8u) args->scalarOutput[7] = static_cast<uint64_t>(ctx->reached);
        return kIOReturnSuccess;
    }

    case kRDNA4SelGetTelemetry: {
        if (!args->structureOutput || args->structureOutputSize < sizeof(RDNA4Metrics)) {
            return kIOReturnBadArgument;
        }
        amdgpu::SmuMetricsResult res {};
        kern_return_t r = kIOReturnNoResources;
        {
            amdgpu::SmuSeq smuSeq;
            if (!smuSeq.held) return kIOReturnNoResources;
            r = amdgpu::smu_read_metrics(*dev, &res);
        }
        if (r != kIOReturnSuccess) return r;
        amdgpu::smu_log_metrics(res);
        if (res.if_version != 0u) {
            fDriver->setProperty("SMU,DriverIfVersion", static_cast<uint64_t>(res.if_version), 32);
            fDriver->setProperty("SMU,MetricsLayoutVerified", res.layout_verified);
            fDriver->setProperty("SMU,MetricsValuesPlausible", res.values_plausible);
        }
        const amdgpu::SmuMetrics &m = res.metrics;
        RDNA4Metrics out {};
        out.gfxclk_mhz       = amdgpu::smu_effective_gfxclk_mhz(m);
        out.socclk_mhz       = m.CurrClock[amdgpu::SMUClk::SOCCLK];
        out.uclk_mhz         = m.CurrClock[amdgpu::SMUClk::UCLK];
        out.fclk_mhz         = m.CurrClock[amdgpu::SMUClk::FCLK];
        out.temp_edge_c      = m.AvgTemperature[amdgpu::SMUTemp::EDGE];
        out.temp_hotspot_c   = m.AvgTemperature[amdgpu::SMUTemp::HOTSPOT];
        out.temp_mem_c       = m.AvgTemperature[amdgpu::SMUTemp::MEM];
        out.socket_power_w   = m.AverageSocketPower;
        out.board_power_w    = m.AverageTotalBoardPower;
        out.gfx_activity_pct = m.AverageGfxActivity;
        out.mem_activity_pct = m.AverageUclkActivity;
        out.fan_rpm          = m.AvgFanRpm;
        out.fan_pwm_pct      = m.AvgFanPwm;
        out.pcie_gen         = m.PcieRate;
        out.pcie_width       = m.PcieWidth;
        out.metrics_counter  = m.MetricsCounter;
        out.if_version       = res.if_version;
        out.layout_verified  = res.layout_verified ? 1u : 0u;
        out.values_plausible = res.values_plausible ? 1u : 0u;
        memcpy(args->structureOutput, &out, sizeof(out));
        args->structureOutputSize = sizeof(out);
        return kIOReturnSuccess;
    }

    case kRDNA4SelGetVramStats: {
        if (args->scalarOutputCount < RDNA4_VRAM_STATS_SCALARS) return kIOReturnBadArgument;
        if (!ctx->gmc.vram_alloc.is_inited()) return kIOReturnNotReady;
        uint64_t visFree = 0ull, hiFree = 0ull;
        amdgpu::n1c_vram_free_bytes_excl(*ctx, &visFree, &hiFree);
        args->scalarOutput[0] = ctx->gmc.real_vram_size;
        args->scalarOutput[1] = ctx->gmc.visible_vram_size;
        args->scalarOutput[2] = ctx->gmc.vram_alloc.size();
        args->scalarOutput[3] = visFree;
        args->scalarOutput[4] = ctx->gmc.vram_alloc_hi.size();
        args->scalarOutput[5] = hiFree;
        if (args->scalarOutputCount >= 7u) args->scalarOutput[6] = fDriver->bar0Limit;
        if (args->scalarOutputCount >= 8u) {
            args->scalarOutput[7] = (static_cast<uint64_t>(fDriver->rebarMask) << 32) |
                                    ((static_cast<uint64_t>(fDriver->rebarCurMB) & 0xFFFFFFull) << 8) |
                                    (fDriver->rebarFound ? 1ull : 0ull);
        }
        return kIOReturnSuccess;
    }

    case kRDNA4SelGetDisplayInfo: {
        if (args->scalarOutputCount < 6u) return kIOReturnBadArgument;
        rdna4peer::Snapshot snap {};
        const bool hasSnap = fDriver->snapshotDisplayState(&snap);
        uint32_t hAct = 0u, vAct = 0u, hTot = 0u, vTot = 0u;
        uint64_t pclkHz = 0ull;
        uint32_t lr = 1u;
        {
            amdgpu::ScopedGfxOffGuard gfxOffGuard(*dev);
            if (!gfxOffGuard.ok()) return gfxOffGuard.status();
            lr = rdna4dcn::liveRaster(&hAct, &vAct, &hTot, &vTot,
                                      nullptr, nullptr, nullptr, nullptr, &pclkHz);
        }
        if (lr != 0u) {
            (void)fDriver->consoleGeometry(nullptr, nullptr, &hAct, &vAct, nullptr);
        }
        uint64_t flags = 0ull;
        if (rdna4dcn::dcn_dal_dmub_active())    flags |= (1ull << 1);
        if (rdna4dcn::dcn_dal_dmub_faulted())   flags |= (1ull << 2);
        if (fDriver->displayPeerActive())       flags |= (1ull << 3);
        if (lr == 0u)                           flags |= (1ull << 4);
        if (hasSnap)                            flags |= (1ull << 5);
        args->scalarOutput[0] = hasSnap ? static_cast<uint64_t>(snap.state) : 0ull;
        args->scalarOutput[1] = (static_cast<uint64_t>(hAct) << 32) | static_cast<uint64_t>(vAct);
        args->scalarOutput[2] = (static_cast<uint64_t>(hTot) << 32) | static_cast<uint64_t>(vTot);
        args->scalarOutput[3] = pclkHz;
        args->scalarOutput[4] = 0ull;
        args->scalarOutput[5] = flags;
        return kIOReturnSuccess;
    }

    case kRDNA4SelGetComputeTelemetry: {
        if (!args->structureOutput || args->structureOutputSize < sizeof(RDNA4ComputeTelemetry)) {
            return kIOReturnBadArgument;
        }
        const uint64_t inFlags = (args->scalarInputCount >= 1u) ? args->scalarInput[0] : 0ull;
        if ((inFlags & ~static_cast<uint64_t>(kRDNA4TelemetryFlagPmfw)) != 0ull) {
            return kIOReturnBadArgument;
        }
        RDNA4ComputeTelemetry t {};
        t.abi_version = RDNA4_UC_ABI_VERSION;
        t.flags       = ctx->kcq.mapped ? 1u : 0u;
        amdgpu::n1c_compute_telemetry_counts(&t.kcq_submits, &t.gfx_submits,
                                             &t.kcq_emitted, &t.kcq_retired);
        amdgpu::n1c_compute_telemetry_detail(&t.kcq_waits, &t.kcq_timeouts,
                                             &t.kcq_recoveries, &t.kcq_recovery_fails,
                                             &t.gfx_emitted, &t.gfx_retired);
        t.vcn_submits = __atomic_load_n(&ctx->vcn.userEmitted, __ATOMIC_ACQUIRE);

        if ((inFlags & kRDNA4TelemetryFlagPmfw) != 0ull && dev->smuOnline) {
            amdgpu::SmuMetricsResult res {};
            amdgpu::SmuSeq smuSeq;
            if (smuSeq.held && amdgpu::smu_read_metrics(*dev, &res) == kIOReturnSuccess) {
                const amdgpu::SmuMetrics &m = res.metrics;
                uint32_t tmask = 0u;
                for (uint32_t i = 0u; i < amdgpu::kSMUThrottlerCount; ++i) {
                    if (m.ThrottlingPercentage[i] != 0u) tmask |= (1u << i);
                }
                t.flags |= kRDNA4TelemetryFlagPmfwValid;
                t.reserved[0] =
                    (static_cast<uint64_t>(amdgpu::smu_effective_gfxclk_mhz(m)) & 0xFFFFull) |
                    ((static_cast<uint64_t>(m.CurrClock[amdgpu::SMUClk::UCLK]) & 0xFFFFull) << 16) |
                    ((static_cast<uint64_t>(m.CurrClock[amdgpu::SMUClk::FCLK]) & 0xFFFFull) << 32) |
                    ((static_cast<uint64_t>(m.CurrClock[amdgpu::SMUClk::SOCCLK]) & 0xFFFFull) << 48);
                t.reserved[1] =
                    (static_cast<uint64_t>(m.AverageSocketPower) & 0xFFFFull) |
                    ((static_cast<uint64_t>(m.AverageTotalBoardPower) & 0xFFFFull) << 16) |
                    ((static_cast<uint64_t>(m.AvgTemperature[amdgpu::SMUTemp::HOTSPOT]) & 0xFFFFull) << 32) |
                    ((static_cast<uint64_t>(m.AvgTemperature[amdgpu::SMUTemp::MEM]) & 0xFFFFull) << 48);
                t.reserved[2] =
                    (static_cast<uint64_t>(m.AverageGfxActivity) & 0xFFFFull) |
                    ((static_cast<uint64_t>(m.AverageUclkActivity) & 0xFFFFull) << 16) |
                    (static_cast<uint64_t>(tmask) << 32);
            }
        }

        uint64_t ticks = 0ull, ns = 0ull;
        clock_get_uptime(&ticks);
        absolutetime_to_nanoseconds(ticks, &ns);
        t.reserved[3] = ns;

        memcpy(args->structureOutput, &t, sizeof(t));
        args->structureOutputSize = sizeof(t);
        return kIOReturnSuccess;
    }

    case kRDNA4SelGetS3Stats: {
        if (args->scalarOutputCount < 4u) return kIOReturnBadArgument;
        uint64_t flags = 0ull;
        if (fDriver->s3OptInEnabled())           flags |= (1ull << 0);
        if (fDriver->s3SuspendedOrQuarantined()) flags |= (1ull << 1);
        if (ctx->hwSuspended)                    flags |= (1ull << 2);
        if (ctx->gfxOffSleepObserved)            flags |= (1ull << 3);
        if (ctx->gfxOffAllowed)                  flags |= (1ull << 4);
        if (amdgpu::smu_idle_dpm_is_low())       flags |= (1ull << 5);
        if (ctx->idleDpmEnabled)                 flags |= (1ull << 6);
        if (ctx->idleClamp)                      flags |= (1ull << 7);
        args->scalarOutput[0] = flags;
        args->scalarOutput[1] = static_cast<uint64_t>(
            __atomic_load_n(&ctx->smu.idleDpm.boostCount, __ATOMIC_RELAXED));
        args->scalarOutput[2] = static_cast<uint64_t>(
            __atomic_load_n(&ctx->smu.idleDpm.idleDropCount, __ATOMIC_RELAXED));
        args->scalarOutput[3] = ctx->s3SavedGartPtSize;
        return kIOReturnSuccess;
    }

    case kRDNA4SelGetVcnStats: {
        if (args->scalarOutputCount < 6u) return kIOReturnBadArgument;
        uint64_t flags = 0ull;
        if (ctx->vcn.instances[0].ringEnabled) flags |= (1ull << 0);
        if (ctx->vcn.instances[0].dpgEnabled)  flags |= (1ull << 1);
        if (ctx->vcn.instances[1].ringEnabled) flags |= (1ull << 2);
        if (ctx->vcn.instances[1].dpgEnabled)  flags |= (1ull << 3);
        if (ctx->vcn.suspended)                flags |= (1ull << 4);
        if (amdgpu::vcn5::vt_enabled())        flags |= (1ull << 5);
        if (amdgpu::vcn5::jpeg_submit_mask(*ctx) != 0u) flags |= (1ull << 6);
        args->scalarOutput[0] = static_cast<uint64_t>(amdgpu::vcn5::submit_mask(*ctx));
        args->scalarOutput[1] = __atomic_load_n(&ctx->vcn.userEmitted, __ATOMIC_ACQUIRE);
        args->scalarOutput[2] = __atomic_load_n(&ctx->vcn.userRetired, __ATOMIC_ACQUIRE);
        args->scalarOutput[3] = static_cast<uint64_t>(ctx->vcn.probeStatus);
        args->scalarOutput[4] = flags;
        args->scalarOutput[5] = ctx->vcn.workloadSetCount;
        if (args->scalarOutputCount >= 7u) args->scalarOutput[6] = ctx->vcn.workloadErrCount;
        if (args->scalarOutputCount >= 8u) args->scalarOutput[7] = ctx->vcn.cntlRepairCount;
        return kIOReturnSuccess;
    }

    case kRDNA4SelComputeProfile: {
        if (args->scalarInputCount < 1u) return kIOReturnBadArgument;
        const uint64_t modeRaw = args->scalarInput[0];
        if (modeRaw > static_cast<uint64_t>(rdna4cpw::Mode::ForceOff)) {
            return kIOReturnBadArgument;
        }
        uint32_t applied = 0u;
        const IOReturn kr = amdgpu::compute_power_set_mode(
            *dev, static_cast<rdna4cpw::Mode>(modeRaw), &applied);
        if (args->scalarOutputCount >= 1u) args->scalarOutput[0] = applied;
        return kr;
    }

    case kRDNA4SelFanGet: {
        if (!args->structureOutput || args->structureOutputSize < sizeof(RDNA4FanState)) {
            return kIOReturnBadArgument;
        }
        RDNA4FanState st {};
        const IOReturn kr = amdgpu::fan_get_state(&st);
        if (kr != kIOReturnSuccess) return kr;
        memcpy(args->structureOutput, &st, sizeof(st));
        args->structureOutputSize = sizeof(st);
        return kIOReturnSuccess;
    }

    case kRDNA4SelFanSet: {
        if (!fTask || IOUserClient::clientHasPrivilege(fTask, kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
            return kIOReturnNotPrivileged;
        }
        if (!args->structureInput || args->structureInputSize < sizeof(RDNA4FanRequest)) {
            return kIOReturnBadArgument;
        }
        RDNA4FanRequest req {};
        memcpy(&req, args->structureInput, sizeof(req));
        const uint32_t src = ((req.flags & RDNA4_FAN_FLAG_SOURCE_APP) != 0u)
            ? GARNET_FAN_SRC_APP
            : GARNET_FAN_SRC_CLI;
        const IOReturn kr = amdgpu::fan_set_request(
            req, src, reinterpret_cast<uint64_t>(this));
        if (kr == kIOReturnSuccess && args->structureOutput &&
            args->structureOutputSize >= sizeof(RDNA4FanState)) {
            RDNA4FanState st {};
            if (amdgpu::fan_get_state(&st) == kIOReturnSuccess) {
                memcpy(args->structureOutput, &st, sizeof(st));
                args->structureOutputSize = sizeof(st);
            }
        }
        return kr;
    }

    case kRDNA4SelOdGet: {
        if (!args->structureOutput || args->structureOutputSize < sizeof(RDNA4OdState)) {
            return kIOReturnBadArgument;
        }
        RDNA4OdState st {};
        const IOReturn kr = amdgpu::od_get_state(&st);
        if (kr != kIOReturnSuccess) return kr;
        memcpy(args->structureOutput, &st, sizeof(st));
        args->structureOutputSize = sizeof(st);
        return kIOReturnSuccess;
    }

    case kRDNA4SelOdSet: {
        const bool isAdmin = (fTask != nullptr &&
                              IOUserClient::clientHasPrivilege(fTask, kIOClientPrivilegeAdministrator) == kIOReturnSuccess);
        if (!isAdmin) {
            return kIOReturnNotPrivileged;
        }
        if (!args->structureInput || args->structureInputSize < sizeof(RDNA4OdRequest)) {
            return kIOReturnBadArgument;
        }
        RDNA4OdRequest req {};
        memcpy(&req, args->structureInput, sizeof(req));
        const uint32_t src = ((req.flags & RDNA4_OD_FLAG_SOURCE_APP) != 0u)
            ? GARNET_FAN_SRC_APP
            : GARNET_FAN_SRC_CLI;
        const IOReturn kr = amdgpu::od_set_request(
            req, src, isAdmin, reinterpret_cast<uint64_t>(this));
        if (kr == kIOReturnSuccess && args->structureOutput &&
            args->structureOutputSize >= sizeof(RDNA4OdState)) {
            RDNA4OdState st {};
            if (amdgpu::od_get_state(&st) == kIOReturnSuccess) {
                memcpy(args->structureOutput, &st, sizeof(st));
                args->structureOutputSize = sizeof(st);
            }
        }
        return kr;
    }

    case kRDNA4SelOdV2Get: {
        if (!args->structureOutput || args->structureOutputSize < sizeof(RDNA4OdStateV2)) {
            return kIOReturnBadArgument;
        }
        RDNA4OdStateV2 st {};
        const IOReturn kr = amdgpu::od_v2_get_state(&st);
        if (kr != kIOReturnSuccess) return kr;
        memcpy(args->structureOutput, &st, sizeof(st));
        args->structureOutputSize = sizeof(st);
        return kIOReturnSuccess;
    }

    case kRDNA4SelOdV2Set: {
        const bool isAdmin = (fTask != nullptr &&
                              IOUserClient::clientHasPrivilege(fTask, kIOClientPrivilegeAdministrator) == kIOReturnSuccess);
        if (!isAdmin) {
            return kIOReturnNotPrivileged;
        }
        if (!args->structureInput || args->structureInputSize < sizeof(RDNA4OdRequestV2)) {
            return kIOReturnBadArgument;
        }
        RDNA4OdRequestV2 req {};
        memcpy(&req, args->structureInput, sizeof(req));
        const uint32_t src = ((req.base.flags & RDNA4_OD_FLAG_SOURCE_APP) != 0u)
            ? GARNET_FAN_SRC_APP
            : GARNET_FAN_SRC_CLI;
        const IOReturn kr = amdgpu::od_v2_set_request(
            req, src, isAdmin, reinterpret_cast<uint64_t>(this));
        if (args->structureOutput && args->structureOutputSize >= sizeof(RDNA4OdStateV2)) {
            RDNA4OdStateV2 st {};
            if (amdgpu::od_v2_get_state(&st) == kIOReturnSuccess) {
                memcpy(args->structureOutput, &st, sizeof(st));
                args->structureOutputSize = sizeof(st);
            }
        }
        return kr;
    }

    case kRDNA4SelHdrRefWhiteGet: {
        if (!args->structureOutput || args->structureOutputSize < sizeof(RDNA4HdrRefWhiteState)) {
            return kIOReturnBadArgument;
        }
        RDNA4HdrRefWhiteState st {};
        const IOReturn kr = rdna4dcn::hdrRefWhiteGetUcState(&st);
        if (kr != kIOReturnSuccess) return kr;
        memcpy(args->structureOutput, &st, sizeof(st));
        args->structureOutputSize = sizeof(st);
        return kIOReturnSuccess;
    }

    case kRDNA4SelHdrRefWhiteSet: {
        if (!fTask ||
            IOUserClient::clientHasPrivilege(fTask, kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
            return kIOReturnNotPrivileged;
        }
        if (!args->structureInput || args->structureInputSize < sizeof(RDNA4HdrRefWhiteRequest)) {
            return kIOReturnBadArgument;
        }
        RDNA4HdrRefWhiteRequest req {};
        memcpy(&req, args->structureInput, sizeof(req));
        RDNA4HdrRefWhiteState st {};
        const IOReturn kr = rdna4dcn::hdrRefWhiteSetUcRequest(fDriver, req, &st);
        if (kr == kIOReturnSuccess && args->structureOutput &&
            args->structureOutputSize >= sizeof(RDNA4HdrRefWhiteState)) {
            memcpy(args->structureOutput, &st, sizeof(st));
            args->structureOutputSize = sizeof(st);
        }
        return kr;
    }

    case kRDNA4SelGetUmqSnapshot: {
        if (!args->structureOutput || args->structureOutputSize < sizeof(RDNA4UmqSnapshot)) {
            return kIOReturnBadArgument;
        }
        uint32_t startIndex = 0u;
        if (args->scalarInputCount >= 1u) {
            if (args->scalarInput[0] > 0xFFFFFFFFull) {
                return kIOReturnBadArgument;
            }
            startIndex = static_cast<uint32_t>(args->scalarInput[0]);
        }
        auto *snap = static_cast<RDNA4UmqSnapshot *>(IOMalloc(sizeof(RDNA4UmqSnapshot)));
        if (!snap) return kIOReturnNoMemory;
        const IOReturn kr = amdgpu::n1c_umq_snapshot(startIndex, snap);
        if (kr == kIOReturnSuccess) {
            memcpy(args->structureOutput, snap, sizeof(*snap));
            args->structureOutputSize = sizeof(*snap);
        }
        IOFree(snap, sizeof(RDNA4UmqSnapshot));
        return kr;
    }

    case kRDNA4SelSubmitIB:
    case kRDNA4SelSelfTest:
        if (amdgpu::n1c_refuse_legacy(amdgpu::kN1cSiteSelfTest)) return kIOReturnNotPermitted;
        return kIOReturnUnsupported;

    default:
        return kIOReturnUnsupported;
    }
}

IOReturn GarnetUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                               IOMemoryDescriptor **memory) {
    if (fReadOnly && !garnet_uc_readonly::client_memory_allowed(type)) {
        return kIOReturnNotPrivileged;
    }
    if (!memory || !fDriver) return kIOReturnBadArgument;
    *memory = nullptr;
    if (type != kMemFBScanout && type != kMemFBVram) return kIOReturnUnsupported;
    if (!options) return kIOReturnNotPermitted;
    *options |= kIOMapReadOnly;

    // Both legacy types expose only the bounded scanout surface, never raw full BAR0.
    if (fDriver->bar0Phys == 0ull || fDriver->bar0Limit == 0ull) return kIOReturnNotReady;
    uint64_t off = 0ull, len = 0ull;
    if (!fDriver->consoleGeometry(&off, &len, nullptr, nullptr, nullptr) ||
        len == 0ull || off > fDriver->bar0Limit || len > fDriver->bar0Limit - off) {
        return kIOReturnNotReady;
    }
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(fDriver->bar0Phys + off),
        static_cast<IOByteCount>(len), kIODirectionIn);
    if (!md) return kIOReturnNoMemory;
    *memory = md;
    return kIOReturnSuccess;
}
