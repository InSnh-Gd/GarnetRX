//
//  garnet_s3_lifecycle.cpp — PCIe ReBAR active wake restore, PFM64 verification,
//  companion Func 1 HDA audio PMCSR inspection, and opt-in Runtime PM controller.
//
#include "garnet_s3_lifecycle.hpp"
#include "amdgpu_log.h"
#include "amdgpu_smu.h"
#include "garnet_fan_control.hpp"
#include "garnet_submit_internal.hpp"
#include "garnet_vcn_device.h"
#include "native_s1c.h"
#include "rebar_pure.h"

#include <kern/clock.h>
#include <libkern/libkern.h>

#define S3_LOG(fmt, ...) AMDGPU_LOG("s3-pm", fmt, ##__VA_ARGS__)

namespace amdgpu {

static uint64_t s3_now_ns() {
    uint64_t t = 0u, ns = 0u;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

static bool pci_read_pcie_atomic_hop(IOPCIDevice *pci, PcieAtomicHop *outHop, uint8_t *outCapOff) {
    if (!pci || !outHop) return false;
    *outHop = PcieAtomicHop{};
    uint8_t off = 0u;
    const uint32_t cap = pci->findPCICapability(kIOPCIPCIExpressCapability, &off);
    if ((cap & 0xFFu) != kIOPCIPCIExpressCapability ||
        off < kPcieCapMinOffset || off > kPcieCapMaxOffsetV2 || (off & 3u) != 0u) {
        return false;
    }
    const uint16_t pcieCap = pci->configRead16(static_cast<UInt8>(off + kPcieCapRegFlags));
    const uint32_t devCap2 = pci->configRead32(static_cast<UInt8>(off + kPcieCapRegDevCap2));
    const uint16_t devCtl2 = pci->configRead16(static_cast<UInt8>(off + kPcieCapRegDevCtl2));
    outHop->hasPcieCap = true;
    outHop->pcieCap    = pcieCap;
    outHop->devCap2    = devCap2;
    outHop->devCtl2    = devCtl2;
    if (outCapOff) *outCapOff = off;
    return true;
}

bool s3_eval_pcie_atomic_chain(IOPCIDevice *pci, bool optIn,
                               PcieAtomicResult *outResult,
                               uint8_t *outCapOff,
                               uint16_t *outEndpointDevCtl2) {
    if (outResult) *outResult = PcieAtomicResult{};
    if (outCapOff) *outCapOff = 0u;
    if (outEndpointDevCtl2) *outEndpointDevCtl2 = 0u;
    if (!pci) return false;

    PcieAtomicHop hops[kPcieAtomicMaxHops] {};
    size_t nHops = 0u;
    uint8_t epCapOff = 0u;
    if (!pci_read_pcie_atomic_hop(pci, &hops[0], &epCapOff)) {
        const PcieAtomicResult r = garnet_pcie_eval_atomic_chain(hops, 0u, optIn);
        if (outResult) *outResult = r;
        return false;
    }
    if (outCapOff) *outCapOff = epCapOff;
    if (outEndpointDevCtl2) *outEndpointDevCtl2 = hops[0].devCtl2;
    nHops = 1u;

    // Walk upstream parent IOPCIDevices through PCIe switches up to the Root Port.
    IORegistryEntry *cur = pci->copyParentEntry(gIOServicePlane);
    for (uint32_t step = 0u; cur != nullptr && step < 32u && nHops < kPcieAtomicMaxHops; ++step) {
        if (auto *up = OSDynamicCast(IOPCIDevice, cur)) {
            PcieAtomicHop h {};
            if (pci_read_pcie_atomic_hop(up, &h, nullptr)) {
                hops[nHops++] = h;
                if (garnet_pcie_hop_v2_valid(h) &&
                    garnet_pcie_port_type(h.pcieCap) == kPciePortRootPort) {
                    break;
                }
            }
        }
        IORegistryEntry *next = cur->copyParentEntry(gIOServicePlane);
        cur->release();
        cur = next;
    }
    if (cur != nullptr) cur->release();

    const PcieAtomicResult res = garnet_pcie_eval_atomic_chain(hops, nHops, optIn);
    if (outResult) *outResult = res;
    return res.shouldEnableEndpoint;
}

static bool pci_find_pm_cap(IOPCIDevice *pci, uint8_t *outOff) {
    if (!pci || !outOff) return false;
    uint8_t off = 0u;
    const uint32_t cap = pci->findPCICapability(kIOPCIPowerManagementCapability, &off);
    if ((cap & 0xFFu) != kIOPCIPowerManagementCapability ||
        off < 0x40u || off > 0xF8u || (off & 3u) != 0u) {
        return false;
    }
    *outOff = off;
    return true;
}

bool s3_snapshot_pci(IOPCIDevice *pci, uint64_t bar0Len, garnets3::PciConfigSnapshot *out) {
    if (!pci || !out) return false;
    *out = garnets3::PciConfigSnapshot{};

    for (uint32_t i = 0; i < 6u; ++i) {
        out->bar[i] = pci->configRead32(static_cast<UInt8>(kIOPCIConfigBaseAddress0 + i * 4u));
    }
    out->command  = pci->configRead16(kIOPCIConfigCommand);
    out->bar0Addr = garnets3::decode_bar_addr(out->bar, 0u);
    out->bar0Len  = bar0Len;
    out->bar2Addr = garnets3::decode_bar_addr(out->bar, 2u);
    out->bar5Addr = garnets3::decode_bar_addr(out->bar, 5u);

    // Read PCIe Extended Capability 0x15 (Resizable BAR) for BAR0.
    const rdna4rebar::Census c = rdna4rebar::census_read(
        [pci](uint32_t off) -> uint32_t {
            return off >= 0x100u ? pci->extendedConfigRead32(off)
                                 : pci->configRead32(static_cast<UInt8>(off));
        });
    if (c.found) {
        const int idx = rdna4rebar::census_entry(c, 0u);
        if (idx >= 0) {
            out->rebarPresent  = true;
            out->rebarCapOff   = c.capOff;
            out->rebarEntryIdx = static_cast<uint32_t>(idx);
            out->rebarCtrl     = c.e[idx].ctrlReg;
        }
    }

    // Snapshot PCIe Cap 0x10 DEVCTL2 (offset +0x28) for ATOMIC_REQ restoration.
    uint8_t pcieOff = 0u;
    const uint32_t pcieCap = pci->findPCICapability(kIOPCIPCIExpressCapability, &pcieOff);
    if ((pcieCap & 0xFFu) == kIOPCIPCIExpressCapability &&
        pcieOff >= 0x40u && pcieOff <= 0xD4u && (pcieOff & 3u) == 0u) {
        const uint16_t flags = pci->configRead16(static_cast<UInt8>(pcieOff + 2u));
        if (flags != 0xFFFFu && (flags & 0x000Fu) >= 2u) {
            const uint16_t dc2 = pci->configRead16(static_cast<UInt8>(pcieOff + garnets3::kPcieDevCtl2Offset));
            if (dc2 != 0xFFFFu) {
                out->pcieCapOff   = pcieOff;
                out->devCtl2      = dc2;
                out->devCtl2Valid = true;
            }
        }
    }

    out->valid = (out->bar[0] != 0xFFFFFFFFu && out->command != 0xFFFFu && out->bar0Addr != 0ull);
    return out->valid;
}

bool s3_read_upstream_pfm64(IOPCIDevice *pci, garnets3::Pfm64Window *out) {
    if (!pci || !out) return false;
    *out = garnets3::Pfm64Window{ false, 0ull, 0ull };

    IORegistryEntry *cur = pci->copyParentEntry(gIOServicePlane);
    bool found = false;
    for (uint32_t step = 0; cur != nullptr && step < 16u; ++step) {
        if (auto *bridge = OSDynamicCast(IOPCIDevice, cur)) {
            const uint8_t hdr = bridge->configRead8(kIOPCIConfigHeaderType) & 0x7Fu;
            if (hdr == 1u) {
                const uint16_t b16 = bridge->configRead16(static_cast<UInt8>(garnets3::kPciBridgePfmBaseOff));
                const uint16_t l16 = bridge->configRead16(static_cast<UInt8>(garnets3::kPciBridgePfmLimitOff));
                const uint32_t bHi = bridge->configRead32(static_cast<UInt8>(garnets3::kPciBridgePfmBaseUpperOff));
                const uint32_t lHi = bridge->configRead32(static_cast<UInt8>(garnets3::kPciBridgePfmLimitUpperOff));
                *out = garnets3::decode_pfm64(b16, l16, bHi, lHi);
                found = true;
                break;
            }
        }
        IORegistryEntry *next = cur->copyParentEntry(gIOServicePlane);
        cur->release();
        cur = next;
    }
    if (cur != nullptr) cur->release();
    return found && out->valid;
}

bool s3_restore_and_verify_pci(IOPCIDevice *pci,
                               const garnets3::PciConfigSnapshot &saved,
                               garnets3::WakeVerifyResult *outResult,
                               bool *outRebarRestored) {
    if (outRebarRestored) *outRebarRestored = false;
    if (outResult) *outResult = garnets3::WakeVerifyResult::DeviceDead;
    if (!pci || !saved.valid) return false;

    const uint32_t id = pci->configRead32(kIOPCIConfigVendorID);
    const uint16_t curCmd = pci->configRead16(kIOPCIConfigCommand);
    if (id == 0xFFFFFFFFu || curCmd == 0xFFFFu) {
        S3_LOG("pci-wake: endpoint unresponsive (id=0x%08x cmd=0x%04x)", id, curCmd);
        return false;
    }

    // 1. Check whether PCIe Ext Cap 0x15 (ReBAR) size code drifted across S3/reset.
    bool rewriteBars = false;
    if (saved.rebarPresent && saved.rebarCapOff >= 0x100u) {
        const uint32_t ctrlOff = saved.rebarCapOff + 8u + 8u * saved.rebarEntryIdx;
        const uint32_t curCtrl = pci->extendedConfigRead32(ctrlOff);
        if (curCtrl != 0xFFFFFFFFu && garnets3::rebar_needs_restore(saved.rebarCtrl, curCtrl)) {
            const uint16_t cmdDisabled = static_cast<uint16_t>(
                curCmd & ~(garnets3::kPciCmdMemoryEnable | garnets3::kPciCmdBusMasterEnable));
            pci->configWrite16(kIOPCIConfigCommand, cmdDisabled);
            const uint32_t desiredCode = garnets3::rebar_ctrl_size_code(saved.rebarCtrl);
            const uint32_t patched = garnets3::rebar_ctrl_patch_size(curCtrl, desiredCode);
            pci->extendedConfigWrite32(ctrlOff, patched);
            for (uint32_t i = 0; i < 6u; ++i) {
                pci->configWrite32(static_cast<UInt8>(kIOPCIConfigBaseAddress0 + i * 4u), saved.bar[i]);
            }
            const uint16_t cmdEnabled = static_cast<uint16_t>(
                saved.command | garnets3::kPciCmdMemoryEnable | garnets3::kPciCmdBusMasterEnable);
            pci->configWrite16(kIOPCIConfigCommand, cmdEnabled);
            if (outRebarRestored) *outRebarRestored = true;
            S3_LOG("pci-wake: restored ReBAR CTRL@0x%x (0x%08x -> 0x%08x, code %u -> %u) + BAR0..5",
                   ctrlOff, curCtrl, patched,
                   garnets3::rebar_ctrl_size_code(curCtrl), desiredCode);
        }
    }

    // 2. Also restore BAR0..5 if any BAR dword drifted without ReBAR change.
    for (uint32_t i = 0; i < 6u; ++i) {
        const uint32_t curBar = pci->configRead32(static_cast<UInt8>(kIOPCIConfigBaseAddress0 + i * 4u));
        if (curBar != saved.bar[i]) {
            rewriteBars = true;
            break;
        }
    }
    if (rewriteBars) {
        const uint16_t cmdNow = pci->configRead16(kIOPCIConfigCommand);
        const uint16_t cmdDisabled = static_cast<uint16_t>(
            cmdNow & ~(garnets3::kPciCmdMemoryEnable | garnets3::kPciCmdBusMasterEnable));
        pci->configWrite16(kIOPCIConfigCommand, cmdDisabled);
        for (uint32_t i = 0; i < 6u; ++i) {
            pci->configWrite32(static_cast<UInt8>(kIOPCIConfigBaseAddress0 + i * 4u), saved.bar[i]);
        }
        const uint16_t cmdEnabled = static_cast<uint16_t>(
            saved.command | garnets3::kPciCmdMemoryEnable | garnets3::kPciCmdBusMasterEnable);
        pci->configWrite16(kIOPCIConfigCommand, cmdEnabled);
        S3_LOG("pci-wake: rewrote drifted BAR0..5 and re-enabled MSE|BME");
    } else if ((curCmd & (garnets3::kPciCmdMemoryEnable | garnets3::kPciCmdBusMasterEnable)) !=
               (garnets3::kPciCmdMemoryEnable | garnets3::kPciCmdBusMasterEnable)) {
        pci->configWrite16(kIOPCIConfigCommand,
                           static_cast<uint16_t>(curCmd | garnets3::kPciCmdMemoryEnable | garnets3::kPciCmdBusMasterEnable));
    }

    // 3. Actively restore DEVCTL2.ATOMIC_REQ ONLY if it was enabled before suspend AND
    //    the upstream PCIe switch / Root Port chain verifies AtomicOp routing & completion.
    if (saved.devCtl2Valid && (saved.devCtl2 & garnets3::kPcieDevCtl2AtomicReq) != 0u &&
        saved.pcieCapOff >= 0x40u && saved.pcieCapOff <= 0xD4u) {
        PcieAtomicResult atomicRes {};
        if (s3_eval_pcie_atomic_chain(pci, true, &atomicRes)) {
            const uint8_t dc2Off = static_cast<uint8_t>(saved.pcieCapOff + garnets3::kPcieDevCtl2Offset);
            const uint16_t curDc2 = pci->configRead16(dc2Off);
            if (curDc2 != 0xFFFFu && (curDc2 & garnets3::kPcieDevCtl2AtomicReq) == 0u) {
                pci->configWrite16(dc2Off, static_cast<uint16_t>(curDc2 | garnets3::kPcieDevCtl2AtomicReq));
            }
        } else {
            S3_LOG("pci-wake: skipping DEVCTL2.ATOMIC_REQ restore (%s, hop=%u)",
                   garnet_pcie_atomic_status_str(atomicRes), atomicRes.failingHop);
        }
    }

    // 4. Verify post-restore BAR0..5, ReBAR code, and upstream bridge PFM64 window.
    garnets3::PciConfigSnapshot after {};
    (void)s3_snapshot_pci(pci, saved.bar0Len, &after);
    garnets3::Pfm64Window pfm64 {};
    const bool hasPfm64 = s3_read_upstream_pfm64(pci, &pfm64);
    const garnets3::WakeVerifyResult res = garnets3::verify_wake_pci(saved, after, pfm64, hasPfm64);
    if (outResult) *outResult = res;
    if (garnets3::wake_result_fatal(res)) {
        S3_LOG("pci-wake: VERIFY FAILED (%s) savedBar0=%#llx afterBar0=%#llx bar0Len=%llu MiB pfm64=[%#llx..%#llx] valid=%u",
               garnets3::wake_verify_name(res),
               (unsigned long long)saved.bar0Addr, (unsigned long long)after.bar0Addr,
               (unsigned long long)(saved.bar0Len >> 20),
               (unsigned long long)pfm64.base, (unsigned long long)pfm64.limitInclusive,
               hasPfm64 ? 1u : 0u);
        return false;
    }
    if (res == garnets3::WakeVerifyResult::AtomicReqLost) {
        S3_LOG("pci-wake: non-fatal warning — DEVCTL2.ATOMIC_REQ did not stick after restore");
    }
    return true;
}

void s3_inspect_companion_audio(IOPCIDevice *gpuPci, bool *outPresent, bool *outInD3) {
    if (outPresent) *outPresent = false;
    if (outInD3) *outInD3 = true;
    if (!gpuPci) return;

    const UInt8 bus = gpuPci->getBusNumber();
    const UInt8 dev = gpuPci->getDeviceNumber();
    IORegistryEntry *parent = gpuPci->copyParentEntry(gIOServicePlane);
    if (!parent) return;

    OSIterator *it = parent->getChildIterator(gIOServicePlane);
    if (it != nullptr) {
        while (OSObject *obj = it->getNextObject()) {
            auto *sib = OSDynamicCast(IOPCIDevice, obj);
            if (!sib || sib == gpuPci) continue;
            if (sib->getBusNumber() != bus || sib->getDeviceNumber() != dev ||
                sib->getFunctionNumber() != 1u) {
                continue;
            }
            const uint16_t vid = sib->configRead16(kIOPCIConfigVendorID);
            const uint32_t classRev = sib->configRead32(kIOPCIConfigRevisionID);
            if (!garnets3::pci_func1_is_amd_audio(vid, classRev)) continue;

            if (outPresent) *outPresent = true;
            uint8_t pmOff = 0u;
            bool inD3 = false;
            if (pci_find_pm_cap(sib, &pmOff)) {
                const uint16_t pmcsr = sib->configRead16(static_cast<UInt8>(pmOff + garnets3::kPciPmcsrOffset));
                inD3 = (pmcsr != 0xFFFFu) && garnets3::pmcsr_is_d3(pmcsr);
            }
            if (outInD3) *outInD3 = inD3;
            break;
        }
        it->release();
    }
    parent->release();
}

// ============================================================================
//  Runtime PCIe D3hot + BAMACO (preferred) / BACO (fallback) (`garnet-runpm=1`)
// ============================================================================
static constexpr uint32_t kRunPmPollMs  = 2000u;
static constexpr uint64_t kRunPmIdleNs  = 5000ull * 1000000ull; // 5 s quiet window

void runpm_publish_status(RuntimePmController &ctl, const char *detail) {
    if (!ctl.owner) return;
    char buf[160];
    snprintf(buf, sizeof(buf), "%s:mode=%s,caps=0x%x,enters=%u,wakes=%u,audio=%u,audio_d3=%u",
             detail ? detail : "unknown",
             garnets3::runpm_mode_name(ctl.mode),
             ctl.platformCaps, ctl.enterCount, ctl.wakeCount,
             ctl.audioPresent ? 1u : 0u,
             ctl.audioInD3 ? 1u : 0u);
    ctl.owner->setProperty("Garnet,RunPmStatus", buf);
}

static bool pci_set_d_state(IOPCIDevice *pci, uint16_t dState) {
    uint8_t pmOff = 0u;
    if (!pci_find_pm_cap(pci, &pmOff)) return false;
    const uint8_t pmcsrOff = static_cast<uint8_t>(pmOff + garnets3::kPciPmcsrOffset);
    const uint16_t cur = pci->configRead16(pmcsrOff);
    if (cur == 0xFFFFu) return false;
    const uint16_t next = static_cast<uint16_t>((cur & ~0x0003u) | (dState & 0x0003u));
    pci->configWrite16(pmcsrOff, next);
    IOSleep(10); // PCIe spec: >= 10 ms D3hot <-> D0 recovery delay
    const uint16_t rb = pci->configRead16(pmcsrOff);
    return rb != 0xFFFFu && (rb & 0x0003u) == (dState & 0x0003u);
}

static IOReturn runpm_wake_locked(RuntimePmController &ctl, bool skipBacoExit = false) {
    if (!ctl.suspended) return kIOReturnSuccess;
    if (ctl.quarantined || !ctl.pci || !ctl.bringup || !ctl.bringup->dev) {
        return kIOReturnNotReady;
    }

    S3_LOG("runpm: waking GPU from %s (skipBacoExit=%u)",
           garnets3::runpm_mode_name(ctl.mode), skipBacoExit ? 1u : 0u);
    if (!pci_set_d_state(ctl.pci, 0u)) {
        ctl.quarantined = true;
        n1c_pm_quarantine();
        runpm_publish_status(ctl, "quarantined:d0-transition-failed");
        return kIOReturnIOError;
    }

    garnets3::WakeVerifyResult vres = garnets3::WakeVerifyResult::Ok;
    if (!s3_restore_and_verify_pci(ctl.pci, ctl.pciSnap, &vres)) {
        ctl.quarantined = true;
        n1c_pm_quarantine();
        runpm_publish_status(ctl, garnets3::wake_verify_name(vres));
        return kIOReturnIOError;
    }

    // Exit BACO/BAMACO via SMU before resuming IP blocks.
    if (!skipBacoExit) {
        ctl.bringup->dev->smuOnline = true;
        const kern_return_t bkr = smu_baco_exit(*ctl.bringup->dev, ctl.usedArmD3);
        if (bkr != kIOReturnSuccess) {
            S3_LOG("runpm: smu_baco_exit failed (%#x); falling back to full cold resume", bkr);
        }
    }

    const bool sosAlive = psp_is_sos_alive(*ctl.bringup->dev);
    if (!sosAlive && ctl.coldPspFn != nullptr) {
        (void)ctl.coldPspFn(ctl.coldPspCtx);
    }

    const kern_return_t rkr = bringup_hw_resume(*ctl.bringup, ctl.targetStage, /*skipPspStages=*/sosAlive);
    if (rkr != kIOReturnSuccess) {
        ctl.quarantined = true;
        n1c_pm_quarantine();
        n1c_s3_discard_evicted();
        runpm_publish_status(ctl, "quarantined:hw-resume-failed");
        return rkr;
    }

    if (ctl.mode == garnets3::RunPmMode::Baco) {
        uint64_t restoredBytes = 0ull;
        const IOReturn vrc = n1c_s3_restore_vram(*ctl.bringup, &restoredBytes);
        if (vrc != kIOReturnSuccess) {
            ctl.quarantined = true;
            n1c_pm_quarantine();
            runpm_publish_status(ctl, "quarantined:vram-restore-failed");
            return vrc;
        }
    }

    const IOReturn crc = n1c_s3_restore_contexts(*ctl.bringup);
    if (crc != kIOReturnSuccess) {
        ctl.quarantined = true;
        n1c_pm_quarantine();
        runpm_publish_status(ctl, "quarantined:ctx-restore-failed");
        return crc;
    }

    vcn5::resume(*ctl.bringup, /*hwReset=*/true);
    n1c_timeline_s3_resume();
    (void)n1c_sdma_user_s3_resume(*ctl.bringup);

    fan_on_power_event(garnet_fan::PowerEvent::ResumeReady);
    if (ctl.bringup->dev->smuOnline && !ctl.bringup->dev->graphicsPowerQuarantined()) {
        fan_init(nullptr, *ctl.bringup->dev, ctl.bringup->smu);
    }

    ctl.suspended = false;
    ctl.hysteresis.reset();
    ++ctl.wakeCount;
    n1c_pm_resume_open();
    runpm_publish_status(ctl, "active");
    S3_LOG("runpm: GPU awake (wake #%u)", ctl.wakeCount);
    return kIOReturnSuccess;
}

static IOReturn runpm_wake_trampoline(void *ctx) {
    if (!ctx) return kIOReturnNotReady;
    return runpm_ensure_awake(*static_cast<RuntimePmController *>(ctx));
}

static void runpm_try_enter_locked(RuntimePmController &ctl) {
    if (ctl.suspended || ctl.quarantined || !ctl.optIn || !ctl.bringup || !ctl.bringup->dev) return;

    bool audioPresent = false;
    bool audioInD3 = true;
    s3_inspect_companion_audio(ctl.pci, &audioPresent, &audioInD3);
    ctl.audioPresent = audioPresent;
    ctl.audioInD3 = audioInD3;

    uint32_t computeBusy = 0u;
    uint32_t vcnBusy = 0u;
    uint32_t otherBusy = 0u;
    n1c_pm_activity_snapshot(ctl.bringup, &computeBusy, &vcnBusy, &otherBusy);

    garnets3::RunPmGateInput in {};
    in.optInEnabled          = ctl.optIn;
    in.quarantined           = ctl.quarantined;
    in.s3InProgress          = __atomic_load_n(&ctl.s3Inhibited, __ATOMIC_ACQUIRE) != 0u;
    in.mode                  = ctl.mode;
    in.activeDisplayCount    = __atomic_load_n(&ctl.activeDisplays, __ATOMIC_ACQUIRE);
    in.liveUserBar0MmapCount = n1c_live_user_bar0_mmap_count();
    in.vcnActiveSubmits      = vcnBusy;
    in.computeInFlight       = computeBusy;
    in.inFlightSubmits       = otherBusy;
    in.audioFuncPresent      = audioPresent;
    in.audioFuncInD3         = audioInD3;

    const garnets3::RunPmGateReason reason = garnets3::evaluate_runpm_gate(in);
    if (reason != garnets3::RunPmGateReason::Allow) {
        ctl.hysteresis.reset();
        runpm_publish_status(ctl, garnets3::runpm_gate_name(reason));
        return;
    }

    const uint64_t nowNs = s3_now_ns();
    if (!ctl.hysteresis.ready(nowNs, true, kRunPmIdleNs)) {
        runpm_publish_status(ctl, garnets3::runpm_gate_name(garnets3::RunPmGateReason::IdleHysteresis));
        return;
    }

    // Close the user-client barrier and drain queues.
    const IOReturn brc = n1c_pm_begin_suspend(*ctl.bringup, 2000u, /*waitWhileBusy=*/false);
    if (brc != kIOReturnSuccess) {
        ctl.hysteresis.reset();
        return;
    }

    // Re-verify all four invariants + S3 inhibit after the barrier is closed so no
    // racing clientMemoryForType, display wake, S3 start, or Func 1 audio wake slips in.
    bool recheckAudioPresent = false;
    bool recheckAudioInD3 = true;
    s3_inspect_companion_audio(ctl.pci, &recheckAudioPresent, &recheckAudioInD3);
    ctl.audioPresent = recheckAudioPresent;
    ctl.audioInD3 = recheckAudioInD3;
    if (__atomic_load_n(&ctl.s3Inhibited, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&ctl.activeDisplays, __ATOMIC_ACQUIRE) != 0u ||
        n1c_live_user_bar0_mmap_count() != 0u ||
        (recheckAudioPresent && !recheckAudioInD3)) {
        n1c_pm_abort_suspend(*ctl.bringup);
        ctl.hysteresis.reset();
        return;
    }

    // Quiesce timelines, user SDMA rings, and VCN mirroring S3 suspend.
    n1c_timeline_s3_quiesce();
    const IOReturn sqrc = n1c_sdma_user_s3_quiesce(*ctl.bringup, 200000u);
    if (sqrc != kIOReturnSuccess) {
        n1c_timeline_s3_resume();
        (void)n1c_sdma_user_s3_resume(*ctl.bringup);
        n1c_pm_abort_suspend(*ctl.bringup);
        ctl.hysteresis.reset();
        return;
    }
    if (vcn5::quiesce(*ctl.bringup) != kIOReturnSuccess) {
        vcn5::resume(*ctl.bringup);
        n1c_timeline_s3_resume();
        (void)n1c_sdma_user_s3_resume(*ctl.bringup);
        n1c_pm_abort_suspend(*ctl.bringup);
        ctl.hysteresis.reset();
        return;
    }

    // BACO loses VRAM contents so it evicts via SDMA0; BAMACO retains VRAM self-refresh.
    if (ctl.mode == garnets3::RunPmMode::Baco) {
        uint64_t evictedBytes = 0ull;
        uint32_t evictedChunks = 0u;
        const IOReturn erc = n1c_s3_evict_vram(*ctl.bringup, &evictedBytes, &evictedChunks);
        if (erc != kIOReturnSuccess) {
            S3_LOG("runpm: BACO eviction refused (%#x) — staying awake", erc);
            vcn5::resume(*ctl.bringup);
            n1c_timeline_s3_resume();
            (void)n1c_sdma_user_s3_resume(*ctl.bringup);
            n1c_pm_abort_suspend(*ctl.bringup);
            ctl.hysteresis.reset();
            runpm_publish_status(ctl, "refused:evict-oom");
            return;
        }
    }

    (void)s3_snapshot_pci(ctl.pci, ctl.pciSnap.bar0Len, &ctl.pciSnap);
    fan_on_power_event(garnet_fan::PowerEvent::BacoEnter);
    const kern_return_t hkr = bringup_hw_suspend(*ctl.bringup, /*sendPrepareUnload=*/false);
    if (hkr != kIOReturnSuccess) {
        n1c_s3_discard_evicted();
        vcn5::resume(*ctl.bringup);
        n1c_timeline_s3_resume();
        (void)n1c_sdma_user_s3_resume(*ctl.bringup);
        n1c_pm_abort_suspend(*ctl.bringup);
        fan_on_power_event(garnet_fan::PowerEvent::ResumeReady);
        if (ctl.bringup->dev->smuOnline && !ctl.bringup->dev->graphicsPowerQuarantined()) {
            fan_init(nullptr, *ctl.bringup->dev, ctl.bringup->smu);
        }
        ctl.hysteresis.reset();
        return;
    }

    ctl.bringup->dev->smuOnline = true; // MP1 mailbox stays alive until EnterBaco/ArmD3
    const bool isBamaco = (ctl.mode == garnets3::RunPmMode::Bamaco);
    if (recheckAudioPresent) {
        (void)smu_baco_audio_d3_pme(*ctl.bringup->dev);
    }
    const kern_return_t bkr = smu_baco_enter(*ctl.bringup->dev, isBamaco, recheckAudioPresent);
    ctl.bringup->dev->smuOnline = false;
    if (bkr != kIOReturnSuccess) {
        S3_LOG("runpm: SMU %s entry failed (%#x) — resuming GPU",
               garnets3::runpm_mode_name(ctl.mode), bkr);
        // Commit barrier to Suspended first so runpm_wake_locked -> n1c_pm_resume_open()
        // transitions Suspended -> Open cleanly instead of leaving barrier stuck in Draining.
        n1c_pm_finish_suspend();
        ctl.suspended = true;
        ctl.usedArmD3 = recheckAudioPresent;
        (void)runpm_wake_locked(ctl, /*skipBacoExit=*/true);
        return;
    }

    if (!pci_set_d_state(ctl.pci, 3u)) {
        S3_LOG("runpm: PCIe D3hot transition failed — waking GPU cleanly");
        n1c_pm_finish_suspend();
        ctl.suspended = true;
        ctl.usedArmD3 = recheckAudioPresent;
        (void)runpm_wake_locked(ctl, /*skipBacoExit=*/false);
        return;
    }

    ctl.usedArmD3 = recheckAudioPresent;
    ctl.suspended = true;
    ++ctl.enterCount;
    n1c_pm_finish_suspend();
    runpm_publish_status(ctl, isBamaco ? "suspended-bamaco" : "suspended-baco");
    S3_LOG("runpm: entered D3hot + %s (enter #%u, audioFunc=%u)",
           garnets3::runpm_mode_name(ctl.mode), ctl.enterCount, recheckAudioPresent ? 1u : 0u);
}

static RuntimePmController *gActiveRunPm = nullptr;

static bool runpm_enter(RuntimePmController &ctl) {
    __atomic_fetch_add(&ctl.inFlight, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&ctl.stopping, __ATOMIC_SEQ_CST) != 0u ||
        __atomic_load_n(&ctl.lock, __ATOMIC_ACQUIRE) == nullptr) {
        __atomic_fetch_sub(&ctl.inFlight, 1u, __ATOMIC_ACQ_REL);
        return false;
    }
    return true;
}

static void runpm_leave(RuntimePmController &ctl) {
    __atomic_fetch_sub(&ctl.inFlight, 1u, __ATOMIC_ACQ_REL);
}

static void runpm_timer_dispatch(OSObject *, IOTimerEventSource *sender) {
    RuntimePmController *ctl = __atomic_load_n(&gActiveRunPm, __ATOMIC_ACQUIRE);
    if (!ctl || !runpm_enter(*ctl)) return;
    IOLockLock(ctl->lock);
    if (__atomic_load_n(&ctl->stopping, __ATOMIC_ACQUIRE) == 0u) {
        runpm_try_enter_locked(*ctl);
    }
    IOLockUnlock(ctl->lock);
    if (sender && __atomic_load_n(&ctl->stopping, __ATOMIC_ACQUIRE) == 0u) {
        (void)sender->setTimeoutMS(kRunPmPollMs);
    }
    runpm_leave(*ctl);
}

void runpm_start(RuntimePmController &ctl,
                 IOService *owner,
                 IOPCIDevice *pci,
                 BringupContext &bringup,
                 const garnets3::PciConfigSnapshot &snap,
                 BringupStage targetStage,
                 RuntimePmController::ColdPspFn coldPspFn,
                 void *coldPspCtx,
                 bool optInEnabled) {
    ctl.owner       = owner;
    ctl.pci         = pci;
    ctl.bringup     = &bringup;
    ctl.pciSnap     = snap;
    ctl.targetStage = targetStage;
    ctl.coldPspFn   = coldPspFn;
    ctl.coldPspCtx  = coldPspCtx;
    ctl.optIn       = optInEnabled;
    ctl.suspended   = false;
    ctl.quarantined = false;
    ctl.hysteresis.reset();
    __atomic_store_n(&ctl.s3Inhibited, 0u, __ATOMIC_RELEASE);

    if (!optInEnabled) {
        runpm_publish_status(ctl, "disabled");
        return;
    }

    if (!ctl.lock) ctl.lock = IOLockAlloc();
    if (!ctl.lock) {
        runpm_publish_status(ctl, "refused:no-lock");
        return;
    }

    uint32_t caps = 0u;
    if (bringup.dev != nullptr && bringup.smuOnline &&
        smu_read_platform_caps(*bringup.dev, &caps) == kIOReturnSuccess) {
        ctl.platformCaps = caps;
        ctl.mode = garnets3::select_runpm_mode(caps);
    } else {
        ctl.platformCaps = 0u;
        ctl.mode = garnets3::RunPmMode::None;
    }

    bool audioPresent = false, audioInD3 = true;
    s3_inspect_companion_audio(pci, &audioPresent, &audioInD3);
    ctl.audioPresent = audioPresent;
    ctl.audioInD3 = audioInD3;

    if (ctl.mode == garnets3::RunPmMode::None) {
        runpm_publish_status(ctl, "unsupported:no-baco-cap");
        S3_LOG("runpm: garnet-runpm=1 requested but SMU platform_caps=0x%x lacks BACO/MACO", caps);
        return;
    }

    ctl.workLoop = IOWorkLoop::workLoop();
    if (!ctl.workLoop) {
        runpm_publish_status(ctl, "refused:no-workloop");
        return;
    }
    ctl.timer = IOTimerEventSource::timerEventSource(ctl.workLoop, &runpm_timer_dispatch);
    if (!ctl.timer || ctl.workLoop->addEventSource(ctl.timer) != kIOReturnSuccess) {
        if (ctl.timer) { ctl.timer->release(); ctl.timer = nullptr; }
        ctl.workLoop->release(); ctl.workLoop = nullptr;
        runpm_publish_status(ctl, "refused:no-timer");
        return;
    }

    __atomic_store_n(&ctl.inFlight, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&ctl.stopping, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gActiveRunPm, &ctl, __ATOMIC_RELEASE);
    n1c_pm_set_runtime_wake(&runpm_wake_trampoline, &ctl);
    ctl.timer->enable();
    (void)ctl.timer->setTimeoutMS(kRunPmPollMs);
    runpm_publish_status(ctl, "armed");
    S3_LOG("runpm: armed (mode=%s platform_caps=0x%x audioFunc=%u audioD3=%u)",
           garnets3::runpm_mode_name(ctl.mode), ctl.platformCaps,
           audioPresent ? 1u : 0u, audioInD3 ? 1u : 0u);
}

IOReturn runpm_ensure_awake(RuntimePmController &ctl) {
    if (!ctl.optIn || !runpm_enter(ctl)) return kIOReturnSuccess;
    IOLockLock(ctl.lock);
    const IOReturn rc = runpm_wake_locked(ctl);
    ctl.hysteresis.reset();
    IOLockUnlock(ctl.lock);
    runpm_leave(ctl);
    return rc;
}

void runpm_set_s3_inhibit(RuntimePmController &ctl, bool inhibit) {
    __atomic_store_n(&ctl.s3Inhibited, inhibit ? 1u : 0u, __ATOMIC_RELEASE);
    if (!runpm_enter(ctl)) return;
    IOLockLock(ctl.lock);
    ctl.hysteresis.reset();
    IOLockUnlock(ctl.lock);
    runpm_leave(ctl);
}

void runpm_refresh_pci_snapshot(RuntimePmController &ctl, const garnets3::PciConfigSnapshot &snap) {
    if (!snap.valid) return;
    if (runpm_enter(ctl)) {
        IOLockLock(ctl.lock);
        ctl.pciSnap = snap;
        IOLockUnlock(ctl.lock);
        runpm_leave(ctl);
    } else {
        ctl.pciSnap = snap;
    }
}

void runpm_note_active_displays(RuntimePmController &ctl, uint32_t activeCount) {
    __atomic_store_n(&ctl.activeDisplays, activeCount, __ATOMIC_RELEASE);
    if (activeCount != 0u && ctl.optIn) {
        (void)runpm_ensure_awake(ctl);
    }
}

void runpm_stop(RuntimePmController &ctl) {
    __atomic_store_n(&ctl.stopping, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&gActiveRunPm, __ATOMIC_ACQUIRE) == &ctl) {
        __atomic_store_n(&gActiveRunPm, nullptr, __ATOMIC_RELEASE);
    }
    n1c_pm_set_runtime_wake(nullptr, nullptr);
    if (ctl.timer) {
        ctl.timer->cancelTimeout();
        ctl.timer->disable();
        if (ctl.workLoop) ctl.workLoop->removeEventSource(ctl.timer);
        ctl.timer->release();
        ctl.timer = nullptr;
    }
    if (ctl.workLoop) {
        ctl.workLoop->release();
        ctl.workLoop = nullptr;
    }
    while (__atomic_load_n(&ctl.inFlight, __ATOMIC_SEQ_CST) != 0u) {
        IOSleep(1);
    }
    IOLock *lk = __atomic_exchange_n(&ctl.lock, nullptr, __ATOMIC_ACQ_REL);
    if (lk) {
        IOLockLock(lk);
        if (ctl.suspended && !ctl.quarantined) {
            (void)runpm_wake_locked(ctl);
        }
        IOLockUnlock(lk);
        IOLockFree(lk);
    }
}

} // namespace amdgpu
