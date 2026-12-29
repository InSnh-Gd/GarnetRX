// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetDriverPmS3.cpp: IOKit power management, S3 sleep/wake interest
// coordination, direct-PCI framebuffer PM ordering, DPMS UCLK unpin coordination,
// and opt-in Runtime PM (D3hot + BAMACO/BACO) delegating to garnet_s3_lifecycle.cpp.

#include "GarnetDriver.hpp"
#include "regs.hpp"

#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <pexpert/pexpert.h>

#include "GarnetBootSequencer.hpp"
#include "GarnetPrimaryFramebuffer.hpp"
#include "amd/amdgpu_log.h"
#include "amd/cold_post.h"
#include "amd/garnet_fan_control.hpp"
#include "amd/garnet_s5_shutdown_pure.h"
#include "amd/garnet_submit_internal.hpp"
#include "amd/garnet_telemetry.hpp"
#include "amd/garnet_vcn_device.h"
#include "amd/native_s1c.h"
#include "amd/smu_dal.h"
#include "dcn/dcn.hpp"
#include "dcn/dcn41_hdcp_hw.hpp"

namespace {

static IOPMPowerState gGarnetPowerStatesS3Off[2] = {
    // State 0: Running (kIOPMPreventSystemSleep preserved when garnet-s3=0 disables S3)
    { kIOPMPowerStateVersion1, kIOPMPreventSystemSleep, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    // State 1: Full Power (Running, preventing system sleep while garnet-s3=0 is active)
    { kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable | kIOPMPreventSystemSleep, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

static IOPMPowerState gGarnetPowerStatesS3On[2] = {
    // State 0: Off / Suspended (default ON unless garnet-s3=0)
    { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    // State 1: Full Power (Running)
    { kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

} // namespace

void GarnetDriver::initPowerManagement() {
    if (pmInited) {
        // Second pass after runStages(): refresh PCI snapshot and arm optional Runtime PM
        // once bringup.reached and bringup.smuOnline are populated.
        if (!runPm.owner) {
            (void)amdgpu::s3_snapshot_pci(pciDevice, bar0Size, &s3PciSnap);
            const bool priActive = __atomic_load_n(&primaryActive, __ATOMIC_ACQUIRE);
            const bool secLit = rdna4dcn::autoSecondaryScanoutLit();
            __atomic_store_n(&runPm.activeDisplays,
                             garnets3::gpu_active_display_count(priActive, secLit),
                             __ATOMIC_RELEASE);
            amdgpu::runpm_start(runPm, this, pciDevice, bringup, s3PciSnap,
                                bringup.reached, &GarnetDriver::coldPspReinitTrampoline, this, runpmOptIn);
        }
        return;
    }

    uint32_t s3Arg = 1u, runpmArg = 0u, sysSleepArg = 1u;
    const bool s3Present       = PE_parse_boot_argn("garnet-s3", &s3Arg, sizeof(s3Arg));
    const bool runpmPresent    = PE_parse_boot_argn("garnet-runpm", &runpmArg, sizeof(runpmArg));
    const bool sysSleepPresent = PE_parse_boot_argn("garnet-syssleep", &sysSleepArg, sizeof(sysSleepArg));
    s3OptIn    = garnets3::s3_opt_in(s3Present, s3Arg);
    runpmOptIn = garnets3::runpm_opt_in(runpmPresent, runpmArg);

    s3Machine.configure(s3OptIn);
    (void)amdgpu::s3_snapshot_pci(pciDevice, bar0Size, &s3PciSnap);

    PMinit();
    if (pciDevice) pciDevice->joinPMtree(this);
    registerPowerDriver(this, s3OptIn ? gGarnetPowerStatesS3On : gGarnetPowerStatesS3Off, 2);
    changePowerStateTo(1ul);
    curPowerState = 1ul;
    pmInited = true;

    if (!sysSleepPresent || sysSleepArg != 0u) {
        sleepNotifier = registerPrioritySleepWakeInterest(
            &GarnetDriver::s3SleepInterestTrampoline, this, nullptr);
    }
    // Sleep-interest registration (not S3 opt-in) gates GFXOFF safe sleep/shutdown observation.
    bringup.gfxOffSleepObserved = (sleepNotifier != nullptr);

    setProperty("Garnet,S3OptIn", s3OptIn);
    setProperty("Garnet,S3State", garnet_s3::s3_state_name(s3Machine.state));
    setProperty("Garnet,S3Status", s3OptIn ? "enabled" : "disabled");
}

bool GarnetDriver::registerFramebufferPowerChild(IOService *fb) {
    if (!fb || !pmInited || !s3OptIn) return false;
    return addPowerChild(fb) == kIOReturnSuccess;
}

void GarnetDriver::teardownPowerManagement() {
    amdgpu::runpm_stop(runPm);
    if (sleepNotifier) {
        sleepNotifier->remove();
        sleepNotifier = nullptr;
    }
    if (pmInited) {
        PMstop();
        pmInited = false;
    }
}

bool GarnetDriver::s3SuspendedOrQuarantined() const {
    return s3Machine.is_quarantined() ||
           s3Machine.state == garnet_s3::S3State::Suspending ||
           s3Machine.state == garnet_s3::S3State::Evicted ||
           s3Machine.state == garnet_s3::S3State::Suspended ||
           __atomic_load_n(&runPm.suspended, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&runPm.quarantined, __ATOMIC_ACQUIRE);
}

IOReturn GarnetDriver::ensureAwakeForDisplay() {
    if (s3Machine.is_quarantined() || __atomic_load_n(&runPm.quarantined, __ATOMIC_ACQUIRE)) {
        return kIOReturnAborted;
    }
    const bool wasSuspended = __atomic_load_n(&runPm.suspended, __ATOMIC_ACQUIRE);
    const uint32_t wakesBefore = __atomic_load_n(&runPm.wakeCount, __ATOMIC_ACQUIRE);
    const IOReturn rc = amdgpu::runpm_ensure_awake(runPm);
    if (__atomic_load_n(&runPm.quarantined, __ATOMIC_ACQUIRE)) {
        return kIOReturnAborted;
    }
    const uint32_t wakesAfter = __atomic_load_n(&runPm.wakeCount, __ATOMIC_ACQUIRE);
    if (garnets3::runpm_wake_needs_display_reset(wasSuspended, wakesBefore, wakesAfter,
                                                 rc == kIOReturnSuccess)) {
        amdgpu::smu_dal_reset_pipe_display_clocks();
        rdna4dcn::s3ResetHwIrqCache(this);
    }
    return rc;
}

void GarnetDriver::notePrimaryDisplayActive(bool active) {
    __atomic_store_n(&primaryActive, active, __ATOMIC_RELEASE);
    const bool secondaryLit = rdna4dcn::autoSecondaryScanoutLit();
    const uint32_t activeCount = garnets3::gpu_active_display_count(active, secondaryLit);
    const bool wasSuspended = __atomic_load_n(&runPm.suspended, __ATOMIC_ACQUIRE);
    const uint32_t wakesBefore = __atomic_load_n(&runPm.wakeCount, __ATOMIC_ACQUIRE);
    amdgpu::runpm_note_active_displays(runPm, activeCount);
    if (activeCount != 0u && !__atomic_load_n(&runPm.quarantined, __ATOMIC_ACQUIRE)) {
        const uint32_t wakesAfter = __atomic_load_n(&runPm.wakeCount, __ATOMIC_ACQUIRE);
        if (garnets3::runpm_wake_needs_display_reset(wasSuspended, wakesBefore, wakesAfter,
                                                     !__atomic_load_n(&runPm.suspended, __ATOMIC_ACQUIRE))) {
            amdgpu::smu_dal_reset_pipe_display_clocks();
            rdna4dcn::s3ResetHwIrqCache(this);
        }
    }
}

IOReturn GarnetDriver::powerStateWillChangeTo(IOPMPowerFlags, unsigned long stateNumber, IOService *) {
    if (stateNumber == 0ul && !s3OptIn) {
        return kIOPMAckImplied;
    }
    return kIOPMAckImplied;
}

IOReturn GarnetDriver::setPowerState(unsigned long powerStateOrdinal, IOService *) {
    if (!pmLock) return kIOPMAckImplied;
    IOLockLock(pmLock);
    const unsigned long prev = curPowerState;
    curPowerState = powerStateOrdinal;
    const bool alreadySuspended = (s3Machine.state == garnet_s3::S3State::Suspended);
    IOLockUnlock(pmLock);

    if (s3OptIn && prev != powerStateOrdinal) {
        if (powerStateOrdinal == 0ul) {
            if (!alreadySuspended) {
                RDNA4LOG("s3: setPowerState(0) — quiescing display and suspending GPU");
                amdgpu::runpm_set_s3_inhibit(runPm, true);
                const IOReturn runpmWakeRc = amdgpu::runpm_ensure_awake(runPm);
                if (runpmWakeRc != kIOReturnSuccess ||
                    __atomic_load_n(&runPm.quarantined, __ATOMIC_ACQUIRE)) {
                    RDNA4LOG("s3: setPowerState(0) aborted — RunPM wake failed (0x%x); quarantining",
                             static_cast<unsigned>(runpmWakeRc));
                    IOLockLock(pmLock);
                    s3Machine.quarantine(garnet_s3::QuarantineReason::HwResumeFailed);
                    amdgpu::n1c_pm_quarantine();
                    setProperty("Garnet,S3State", garnet_s3::s3_state_name(s3Machine.state));
                    setProperty("Garnet,S3Status", "quarantined-runpm-wake");
                    IOLockUnlock(pmLock);
                    return kIOPMAckImplied;
                }
                // Tear down secondary OTG + DET before blocking system transitions.
                rdna4dcn::autoSecondarySuspendForS3(this);
                garnet_primary_fb_block_system_transitions(true);
                garnet_primary_fb_drain_system_transitions();
                garnet_primary_fb_disarm_fams2_for_sleep(this);
                garnet_primary_fb_notify_sleep(this, true);
                garnet::dcn::sharedDisplayHdcpController().onS3Suspend();
                rdna4dcn::dmubHandoffSuspend();
                IOLockLock(pmLock);
                (void)s3Machine.on_fb_power_off();
                IOLockUnlock(pmLock);
                const IOReturn rc = performS3Suspend();
                if (rc != kIOReturnSuccess && !s3SuspendedOrQuarantined()) {
                    // Unwind display, secondary, DMUB, transition block, and RunPM inhibit so a
                    // refused suspend (e.g. low-RAM eviction OOM) never strands a black display.
                    IOLockLock(pmLock);
                    (void)amdgpu::gfx_off_power_event(devCtx, bringup.smu, amdgpu::GfxOffPowerEvent::WillNotSleep);
                    (void)s3Machine.on_fb_power_on();
                    if (telemThmBaseDw != 0u && mmioBase != nullptr && !devCtx.graphicsPowerQuarantined()) {
                        __atomic_store_n(&telemReady, 1u, __ATOMIC_RELEASE);
                    }
                    amdgpu::telemetry_v2_arm(!devCtx.graphicsPowerQuarantined());
                    IOLockUnlock(pmLock);
                    garnet::dcn::sharedDisplayHdcpController().onS3Resume();
                    rdna4dcn::dmubHandoffPrepareS3Resume();
                    rdna4dcn::handoffDalDmub(this);
                    garnet_primary_fb_resume_system_transitions();
                    garnet_primary_fb_notify_wake(this);
                    rdna4dcn::autoSecondaryResumeFromS3(this);
                    amdgpu::runpm_set_s3_inhibit(runPm, false);
                }
            }
        } else {
            RDNA4LOG("s3: setPowerState(1) — resuming GPU");
            (void)performS3Resume();
        }
    }
    return kIOPMAckImplied;
}

IOReturn GarnetDriver::s3SleepInterestTrampoline(void *target, void *, UInt32 messageType,
                                                 IOService *, void *messageArgument, vm_size_t) {
    GarnetDriver *self = static_cast<GarnetDriver *>(target);
    const IOReturn rc = self ? self->handleSystemSleepMessage(messageType) : kIOReturnSuccess;
    // registerPrioritySleepWakeInterest delivers IOPowerStateChangeNotification* in
    // messageArgument. Because handleSystemSleepMessage completes synchronously
    // (leaving notify->returnValue == 0), XNU treats return as synchronous completion:
    // never call acknowledgeSleepWakeNotification on WillPowerOff/WillRestart, and
    // always pass notify->powerRef (never &notify) when vetoing CanSystemSleep.
    if (messageType == kIOMessageCanSystemSleep && rc != kIOReturnSuccess && messageArgument) {
        auto *notify = static_cast<IOPowerStateChangeNotification *>(messageArgument);
        if (notify->powerRef) {
            (void)vetoSleepWakeNotification(notify->powerRef);
        }
    }
    return rc;
}

bool GarnetDriver::mmioAccessibleForShutdown() const {
    return amdgpu::pci_mmio_accessible(pciDevice) && !s3SuspendedOrQuarantined();
}

void GarnetDriver::quiesceForEarlyShutdown() {
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&earlyShutdownDone, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        for (uint32_t i = 0u; i < 2000u; ++i) {
            if (__atomic_load_n(&earlyShutdownDone, __ATOMIC_ACQUIRE) == 2u) break;
            IOSleep(1);
        }
        return;
    }

    // Release any in-flight BootSequencer adjustBusy(+1) immediately so early
    // shutdown/reboot can never stall IOKitWaitQuiet or generate a shutdownStall.
    // Pass forSystemShutdown=true so we do not trigger a primary FB modeset or
    // wipe secondary slot state before autoSecondaryPrepareShutdown() turns off
    // secondary OTG/DET hardware cleanly.
    garnet_boot_cancel(this, /*forSystemShutdown=*/true);

    // Inhibit and wake Runtime PM FIRST, then stop its poll timer permanently so
    // runpm_timer_dispatch can never enter D3hot or arm BacoAudioD3PME/ArmD3 during S5.
    amdgpu::runpm_set_s3_inhibit(runPm, true);
    const IOReturn wakeRc = amdgpu::runpm_ensure_awake(runPm);
    amdgpu::runpm_stop(runPm);

    quiesceThermalTelemetry();
    amdgpu::telemetry_v2_arm(false);
    amdgpu::fan_on_power_event(garnet_fan::PowerEvent::S5Shutdown);

    const bool mmioOk = (wakeRc == kIOReturnSuccess) && mmioAccessibleForShutdown();
    const bool gpuHung = amdgpu::n1c_hung();
    // Stop secondary auto-worker (bounded), tear down secondary OTG/DET if MMIO is live,
    // and fence secondary nubs without calling synchronous terminate() inside IOPMrootDomain.
    rdna4dcn::autoSecondaryPrepareShutdown(this, mmioOk);
    garnet_primary_fb_block_system_transitions(true);
    if (mmioOk) {
        garnet_primary_fb_disarm_fams2_for_sleep(this);
        rdna4dcn::dmubHandoffShutdown();
    }

    if (pmLock) IOLockLock(pmLock);
    amdgpu::smu_idle_dpm_stop(/*unclampGfxclk=*/false);
    if (mmioOk) {
        // Capture pre-existing SMU/wake/GPU-HUNG fault BEFORE Shutdown marks gfxoffPowerQuarantined.
        s5PreExistingPowerFault = garnet_s5::s5_pre_existing_power_fault(
            devCtx.graphicsPowerQuarantined(), bringup.smu.wakeUnverified, gpuHung);
        if (devCtx.smuOnline && !s5PreExistingPowerFault) {
            const kern_return_t pr = amdgpu::smu_teardown_unclamp_gfxclk(devCtx, bringup.smu);
            RDNA4LOG("shutdown: GFXCLK unclamp %s (0x%x)",
                     pr == kIOReturnSuccess ? "applied" : "FAILED", (unsigned)pr);
        }
        (void)amdgpu::vcn5::quiesce(bringup, /*forceRecovering=*/gpuHung);
        (void)amdgpu::gfx_off_power_event(devCtx, bringup.smu, amdgpu::GfxOffPowerEvent::Shutdown);
    } else {
        s5PreExistingPowerFault = true;
        __atomic_store_n(&devCtx.gfxoffPowerQuarantined, true, __ATOMIC_RELEASE);
    }
    if (pmLock) IOLockUnlock(pmLock);
    garnet_primary_fb_drain_system_transitions();
    __atomic_store_n(&earlyShutdownDone, 2u, __ATOMIC_RELEASE);
}

void GarnetDriver::systemWillShutdown(IOOptionBits specifier) {
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&s5Quiesced, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        IOService::systemWillShutdown(specifier);
        return;
    }

    const bool powerOff = (specifier == kIOMessageSystemWillPowerOff);
    RDNA4LOG("s5: systemWillShutdown specifier=0x%x (%s)",
             (unsigned)specifier, powerOff ? "power-off" : "restart");

    // 1. Run early shutdown quiesce (or wait if already running) to wake & stop RunPM.
    quiesceForEarlyShutdown();

    // 2. Quiesce primary framebuffer (3-state atomic waits until any parallel PMHaltWorker
    //    finishes FB teardown and sets fStopping=1 before GarnetDriver touches hardware),
    //    and ensure secondary nubs are permanently fenced.
    garnet_primary_fb_on_shutdown(this, specifier);
    rdna4dcn::autoSecondaryPrepareShutdown(this, false);

    // 3. Fence all subsequent display-peer leases and driver callbacks before D3hot.
    isStopping = true;
    publishDisplayPeer(rdna4peer::kStateStopping);

    uint32_t hungResetArg = 1u;
    const bool hungResetPresent =
        PE_parse_boot_argn("garnet-s5-hung-reset", &hungResetArg, sizeof(hungResetArg));
    const bool hungResetOptIn = garnet_s5::s5_hung_reset_opt_in(hungResetPresent, hungResetArg);
    const bool gpuHung = amdgpu::n1c_hung();
    const bool mmioOk = mmioAccessibleForShutdown();
    const bool linkLost = amdgpu::pcie_link_lost(devCtx);

    garnet_s5::S5ShutdownInput s5In {};
    s5In.powerOff              = powerOff;
    s5In.gpuHung               = gpuHung;
    s5In.mmioAccessible        = mmioOk;
    s5In.pcieLinkLost          = linkLost;
    s5In.mp1Resolved           = devCtx.ip.isResolved(amdgpu::IPBlock::MP1, 1);
    s5In.preExistingPowerFault = s5PreExistingPowerFault;
    s5In.hasBringupDev         = (bringup.dev != nullptr);
    s5In.hungResetEnabled      = hungResetOptIn;
    const garnet_s5::S5ShutdownPlan s5Plan = garnet_s5::plan_s5_shutdown(s5In);

    RDNA4LOG("s5: plan mode=%s hung=%u mmio=%u linkLost=%u mp1=%u preFault=%u mode1=%u",
             garnet_s5::teardown_mode_name(s5Plan.teardownMode),
             gpuHung ? 1u : 0u, mmioOk ? 1u : 0u, linkLost ? 1u : 0u,
             s5In.mp1Resolved ? 1u : 0u, s5PreExistingPowerFault ? 1u : 0u,
             s5Plan.issueMode1Reset ? 1u : 0u);

    // 4. Fence n1c user clients with a short bounded drain (skipped when HUNG),
    //    then ALWAYS quarantine permanently so no concurrent submission races teardown.
    if (s5Plan.runN1cDrainWait && bringup.dev != nullptr) {
        const IOReturn fenceRc = amdgpu::n1c_pm_begin_suspend(bringup, 500u, /*waitWhileBusy=*/false);
        if (fenceRc != kIOReturnSuccess) {
            RDNA4LOG("s5: n1c drain returned 0x%x — quarantining clients", (unsigned)fenceRc);
        }
    }
    if (s5Plan.forceN1cQuarantine) {
        amdgpu::n1c_pm_quarantine();
    }

    // 5. Disable DCN VBL and all 4 HPD interrupt sources, then disarm and drain host MSI.
    if (mmioOk && !linkLost) {
        rdna4dcn::primaryHpdShutdown();
        rdna4dcn::primaryVblShutdown();
    }
    teardownInterrupts();

    // 5b. Tear down all active HDCP sessions and unload PSP HDCP/DTM TAs cleanly
    //     while the GPCOM ring is still live, before bringup_hw_suspend() tears down PSP.
    //     On a HUNG GPU, skip PSP GPCOM TA unload commands and retain shmem before Mode-1 reset.
    garnet::dcn::sharedDisplayHdcpController().onShutdown(s5Plan.skipHdcpTaUnload);

    // 6. Best-effort hardware quiesce: halt VCN/SDMA/MES/CP/MEC/IH/PSP and notify MP1
    //    (PPSMC::PrepareMp1ForUnload = 0x2E on healthy shutdown only) without IOMalloc GART backup.
    if (s5Plan.teardownMode != garnet_s5::S5TeardownMode::NoMmio && bringup.dev != nullptr) {
        if (pmLock) IOLockLock(pmLock);
        const kern_return_t hkr = amdgpu::bringup_hw_suspend(
            bringup, /*sendPrepareUnload=*/s5Plan.sendPrepareMp1ForUnload, /*saveGartPt=*/false,
            /*bestEffort=*/true, /*smuFaulted=*/s5PreExistingPowerFault, /*gpuHung=*/gpuHung);
        if (hkr != kIOReturnSuccess) {
            RDNA4LOG("s5: bringup_hw_suspend returned 0x%x (continuing to Mode-1/PCIe quiesce)",
                     (unsigned)hkr);
        }
        if (pmLock) IOLockUnlock(pmLock);
    } else {
        if (pmLock) IOLockLock(pmLock);
        devCtx.smuOnline          = false;
        bringup.smuOnline         = false;
        bringup.smu.shutdownSeen  = true;
        bringup.smu.wakeUnverified = true;
        (void)amdgpu::gfx_off_teardown(devCtx, bringup.smu);
        if (pmLock) IOLockUnlock(pmLock);
        RDNA4LOG("s5: MMIO inaccessible (D3hot/MSE=0/link-loss/quarantined) — skipping hardware quiesce");
    }

    // 6b. On warm restart with GPU HUNG latched, issue a bounded Mode-1 reset via MP1
    //     DebugSMC::Mode1Reset so wedged GC/MES/MMHUB/DCN/PSP state never survives into
    //     EFI GOP and next-boot macOS initialization (empty Apple progress bar stall).
    if (s5Plan.issueMode1Reset) {
        if (amdgpu::pci_mmio_accessible(pciDevice)) {
            (void)amdgpu::s3_snapshot_pci(pciDevice, bar0Size, &s3PciSnap);
        }
        if (pmLock) IOLockLock(pmLock);
        RDNA4LOG("s5: GPU HUNG latched on warm restart — issuing bounded Mode-1 reset");
        const kern_return_t m1Kr = amdgpu::smu_mode1_reset(devCtx);
        rdna4_sdmadcc_reset();
        if (m1Kr == kIOReturnSuccess) {
            if (s5Plan.restorePciAfterMode1) {
                garnets3::WakeVerifyResult postM1Res = garnets3::WakeVerifyResult::Ok;
                if (!amdgpu::s3_restore_and_verify_pci(pciDevice, s3PciSnap, &postM1Res)) {
                    RDNA4LOG("s5: post-Mode1 PCI/ReBAR restore warn (%s)",
                             garnets3::wake_verify_name(postM1Res));
                }
            }
            if (s5Plan.waitEarlyReadyAfterMode1 && mmioBase != nullptr) {
                uint32_t memOff = rdna4::regs::kRccConfigMemsize * 4u;
                uint32_t discMemOff = 0u;
                if (disc.isValid() &&
                    disc.regByteOffset(IpDiscovery::HwNbif, 0u, 0u,
                                       rdna4::regs::kRccConfigMemsize, discMemOff)) {
                    memOff = discMemOff;
                }
                amdgpu::ColdPostKernelHw cpHw {};
                cpHw.rmmio          = mmioBase;
                cpHw.rmmioSize      = bar5Size;
                cpHw.mmLock         = gMmIndexWindowLock;
                cpHw.pci            = pciDevice;
                cpHw.memsizeByteOff = memOff;
                const auto ready = amdgpu::cold_post_wait_early_ready(
                    cpHw, s5Plan.earlyReadyTimeoutMs, /*pollIntervalMs=*/20u);
                RDNA4LOG("s5: post-Mode1 early-ready=%u elapsed=%u ms",
                         ready.ready ? 1u : 0u, ready.elapsedMs);
            }
        } else {
            RDNA4LOG("s5: Mode-1 reset failed (0x%x) — continuing to PCIe quiesce",
                     (unsigned)m1Kr);
        }
        if (pmLock) IOLockUnlock(pmLock);
    } else if (gpuHung && !powerOff && !hungResetOptIn) {
        RDNA4LOG("s5: garnet-s5-hung-reset=0 — skipping Mode-1 reset on HUNG warm restart");
    }

    // 7. Quiesce PCIe Func 0: BME=0, INTX_DIS=1, PMCSR.PME_En=0, RW1C PMCSR.PME_Status=1,
    //    D3hot on power-off or keep D0 on warm restart.
    (void)amdgpu::pci_s5_quiesce_device(pciDevice, s5Plan.pciEnterD3hot);

    IOService::systemWillShutdown(specifier);
}

IOReturn GarnetDriver::handleSystemSleepMessage(UInt32 messageType) {
    if (messageType == kIOMessageSystemWillPowerOff ||
        messageType == kIOMessageSystemWillRestart) {
        quiesceForEarlyShutdown();
        return kIOReturnSuccess;
    }

    if (!s3OptIn) {
        if (messageType == kIOMessageSystemWillSleep) {
            quiesceThermalTelemetry();
            amdgpu::telemetry_v2_arm(false);
            amdgpu::fan_on_power_event(garnet_fan::PowerEvent::S3Suspend);
            rdna4dcn::autoSecondarySuspendForS3(this);
            garnet_primary_fb_block_system_transitions(true);
            garnet_primary_fb_disarm_fams2_for_sleep(this);
            garnet::dcn::sharedDisplayHdcpController().onS3Suspend();
            rdna4dcn::dmubHandoffSuspend();
            if (pmLock) IOLockLock(pmLock);
            (void)amdgpu::vcn5::quiesce(bringup);
            (void)amdgpu::gfx_off_power_event(devCtx, bringup.smu, amdgpu::GfxOffPowerEvent::WillSleep);
            if (pmLock) IOLockUnlock(pmLock);
            garnet_primary_fb_drain_system_transitions();
            garnet_primary_fb_notify_sleep(this, true);
        } else if (messageType == kIOMessageSystemWillNotSleep) {
            if (pmLock) IOLockLock(pmLock);
            const kern_return_t pr = amdgpu::gfx_off_power_event(devCtx, bringup.smu, amdgpu::GfxOffPowerEvent::WillNotSleep);
            if (pr == kIOReturnSuccess) {
                amdgpu::vcn5::resume(bringup);
                if (telemThmBaseDw != 0u && mmioBase != nullptr && !devCtx.graphicsPowerQuarantined()) {
                    __atomic_store_n(&telemReady, 1u, __ATOMIC_RELEASE);
                }
                amdgpu::telemetry_v2_arm(!devCtx.graphicsPowerQuarantined());
                amdgpu::telemetry_v2_sync_vram(&bringup);
                amdgpu::fan_on_power_event(garnet_fan::PowerEvent::ResumeReady);
                if (devCtx.smuOnline && !devCtx.graphicsPowerQuarantined()) {
                    amdgpu::fan_init(this, devCtx, bringup.smu);
                }
            }
            if (pmLock) IOLockUnlock(pmLock);
            garnet::dcn::sharedDisplayHdcpController().onS3Resume();
            garnet_primary_fb_resume_system_transitions();
            rdna4dcn::dmubHandoffPrepareS3Resume();
            rdna4dcn::handoffDalDmub(this);
            garnet_primary_fb_notify_sleep(this, false);
            rdna4dcn::autoSecondaryResumeFromS3(this);
        } else if (messageType == kIOMessageSystemWillPowerOn) {
            if (pmLock) IOLockLock(pmLock);
            (void)amdgpu::gfx_off_power_event(devCtx, bringup.smu, amdgpu::GfxOffPowerEvent::WillPowerOn);
            if (pmLock) IOLockUnlock(pmLock);
        } else if (messageType == kIOMessageSystemHasPoweredOn) {
            if (pmLock) IOLockLock(pmLock);
            (void)amdgpu::gfx_off_power_event(devCtx, bringup.smu, amdgpu::GfxOffPowerEvent::HasPoweredOn);
            bool smuWakeOk = false;
            if (amdgpu::smu_display_wake_pin_allowed(bringup.smu)) {
                smuWakeOk = (amdgpu::smu_repin_uclk_after_wake(devCtx, bringup.smu, bringup.smuVersion) == kIOReturnSuccess);
            }
            if (!smuWakeOk && devCtx.smuOnline) {
                amdgpu::SmuSeq smuSeq;
                if (smuSeq.held) {
                    smuWakeOk = (amdgpu::smu_test_message(devCtx) == kIOReturnSuccess);
                }
            }
            if (smuWakeOk) {
                amdgpu::SmuSeq smuSeq;
                if (smuSeq.held) {
                    __atomic_store_n(&devCtx.gfxoffPowerQuarantined, false, __ATOMIC_RELEASE);
                    bringup.smu.sleepPending   = false;
                    bringup.smu.wakeUnverified = false;
                    amdgpu::gfxoff_sync_dev_state_locked(devCtx, bringup.smu);
                }
            }
            amdgpu::vcn5::resume(bringup);
            if (telemThmBaseDw != 0u && mmioBase != nullptr && !devCtx.graphicsPowerQuarantined()) {
                __atomic_store_n(&telemReady, 1u, __ATOMIC_RELEASE);
            }
            amdgpu::telemetry_v2_arm(!devCtx.graphicsPowerQuarantined());
            amdgpu::telemetry_v2_sync_vram(&bringup);
            if (smuWakeOk) {
                amdgpu::fan_on_power_event(garnet_fan::PowerEvent::ResumeReady);
                if (devCtx.smuOnline && !devCtx.graphicsPowerQuarantined()) {
                    amdgpu::fan_init(this, devCtx, bringup.smu);
                }
            }
            if (pmLock) IOLockUnlock(pmLock);
            garnet::dcn::sharedDisplayHdcpController().onS3Resume();
            garnet_primary_fb_resume_system_transitions();
            rdna4dcn::dmubHandoffPrepareS3Resume();
            rdna4dcn::handoffDalDmub(this);
            garnet_primary_fb_notify_wake(this);
            rdna4dcn::autoSecondaryResumeFromS3(this);
        }
        return kIOReturnSuccess;
    }

    if (messageType == kIOMessageCanSystemSleep) {
        bool quarantined = false;
        if (pmLock) IOLockLock(pmLock);
        quarantined = s3Machine.is_quarantined() ||
                      __atomic_load_n(&runPm.quarantined, __ATOMIC_ACQUIRE);
        if (pmLock) IOLockUnlock(pmLock);
        if (quarantined) {
            setProperty("Garnet,S3Status", "vetoed-quarantined");
            return kIOReturnAborted;
        }
        extern uint64_t max_mem;
        uint64_t visFree = 0ull, hiFree = 0ull;
        (void)amdgpu::n1c_vram_free_bytes_excl(bringup, &visFree, &hiFree);
        const uint64_t visTotal = bringup.gmc.vram_alloc.size();
        const uint64_t hiTotal  = bringup.gmc.vram_alloc_hi.size();
        const uint64_t visUsed  = (visTotal > visFree) ? (visTotal - visFree) : 0ull;
        const uint64_t hiUsed   = (hiTotal > hiFree) ? (hiTotal - hiFree) : 0ull;
        const uint64_t liveVram = visUsed + hiUsed;
        const garnets3::EvictionBudget bud = garnets3::check_eviction_budget(liveVram, max_mem);
        if (!bud.ok) {
            RDNA4LOG("s3: vetoing sleep — eviction OOM budget (liveVRAM=%llu MiB, hostBudget=%llu MiB)",
                     (unsigned long long)(liveVram >> 20), (unsigned long long)(bud.maxAllowedBytes >> 20));
            setProperty("Garnet,S3Status", "refused-oom-budget");
            return kIOReturnNoMemory;
        }
        return kIOReturnSuccess;
    }
    if (messageType == kIOMessageSystemWillSleep) {
        // Defer display quiesce and GPU suspend to setPowerState(0), which XNU invokes
        // after IOGraphicsFamily and power child GarnetPrimaryFramebuffer power down.
        // Suspending inside WillSleep kills the GPU before IOGraphicsFamily handles
        // WillSleep and triggers a 90 s IOGraphicsFamily ack timeout.
        amdgpu::runpm_set_s3_inhibit(runPm, true);
        (void)amdgpu::runpm_ensure_awake(runPm);
        RDNA4LOG("s3: kIOMessageSystemWillSleep — RunPM inhibited, deferring suspend to setPowerState(0)");
        return kIOReturnSuccess;
    }
    if (messageType == kIOMessageSystemWillNotSleep) {
        garnet_s3::WillNotSleepAction act = garnet_s3::WillNotSleepAction::ResumeTransitionsOnly;
        if (pmLock) IOLockLock(pmLock);
        act = garnet_s3::decide_will_not_sleep_action(s3Machine.state, s3Machine.fbPoweredOff);
        if (act == garnet_s3::WillNotSleepAction::FullS3Resume) {
            if (pmLock) IOLockUnlock(pmLock);
            RDNA4LOG("s3: kIOMessageSystemWillNotSleep received while Suspended — running performS3Resume()");
            const IOReturn rrc = performS3Resume();
            amdgpu::runpm_set_s3_inhibit(runPm, false);
            return rrc;
        }
        if (act == garnet_s3::WillNotSleepAction::QuarantinedNoOp) {
            if (pmLock) IOLockUnlock(pmLock);
            amdgpu::runpm_set_s3_inhibit(runPm, false);
            return kIOReturnAborted;
        }
        (void)amdgpu::gfx_off_power_event(devCtx, bringup.smu, amdgpu::GfxOffPowerEvent::WillNotSleep);
        if (act == garnet_s3::WillNotSleepAction::UnwindEarlySuspend) {
            amdgpu::n1c_s3_discard_evicted();
            amdgpu::n1c_timeline_s3_resume();
            (void)amdgpu::n1c_sdma_user_s3_resume(bringup);
            amdgpu::n1c_pm_abort_suspend(bringup);
            (void)s3Machine.abort_suspend_early();
            (void)s3Machine.on_fb_power_on();
            if (telemThmBaseDw != 0u && mmioBase != nullptr && !devCtx.graphicsPowerQuarantined()) {
                __atomic_store_n(&telemReady, 1u, __ATOMIC_RELEASE);
            }
            amdgpu::telemetry_v2_arm(!devCtx.graphicsPowerQuarantined());
            amdgpu::fan_on_power_event(garnet_fan::PowerEvent::ResumeReady);
            if (devCtx.smuOnline && !devCtx.graphicsPowerQuarantined()) {
                amdgpu::fan_init(this, devCtx, bringup.smu);
            }
        } else if (act == garnet_s3::WillNotSleepAction::UnwindFbOnly) {
            (void)s3Machine.on_fb_power_on();
            if (telemThmBaseDw != 0u && mmioBase != nullptr && !devCtx.graphicsPowerQuarantined()) {
                __atomic_store_n(&telemReady, 1u, __ATOMIC_RELEASE);
            }
            amdgpu::telemetry_v2_arm(!devCtx.graphicsPowerQuarantined());
            amdgpu::fan_on_power_event(garnet_fan::PowerEvent::ResumeReady);
            if (devCtx.smuOnline && !devCtx.graphicsPowerQuarantined()) {
                amdgpu::fan_init(this, devCtx, bringup.smu);
            }
        }
        if (pmLock) IOLockUnlock(pmLock);
        if (act == garnet_s3::WillNotSleepAction::UnwindEarlySuspend ||
            act == garnet_s3::WillNotSleepAction::UnwindFbOnly) {
            garnet::dcn::sharedDisplayHdcpController().onS3Resume();
            garnet_primary_fb_resume_system_transitions();
            rdna4dcn::dmubHandoffPrepareS3Resume();
            rdna4dcn::handoffDalDmub(this);
            garnet_primary_fb_notify_wake(this);
            rdna4dcn::autoSecondaryResumeFromS3(this);
        } else {
            garnet_primary_fb_resume_system_transitions();
        }
        amdgpu::runpm_set_s3_inhibit(runPm, false);
        return kIOReturnSuccess;
    }
    if (messageType == kIOMessageSystemWillPowerOn) {
        if (pmLock) IOLockLock(pmLock);
        const bool runPmSusp = __atomic_load_n(&runPm.suspended, __ATOMIC_ACQUIRE);
        const bool gfxQuar   = devCtx.graphicsPowerQuarantined();
        bool pspSampled = false;
        uint32_t pspSample = 0u;
        uint32_t c2p81Off = 0u;
        if (s3OptIn && s3Machine.state == garnet_s3::S3State::Running &&
            !gfxQuar && !bringup.smu.sleepPending && !runPmSusp &&
            bringup.psp.sosAlive &&
            disc.regByteOffset(IpDiscovery::HwMp0, 0u, 0u, rdna4::regs::kMp0C2pMsg81, c2p81Off)) {
            pspSample  = mmioRead32(c2p81Off >> 2);
            pspSampled = true;
        }
        const garnet_s3::WillPowerOnAction act = garnet_s3::decide_will_power_on_action(
            s3Machine.state, s3OptIn, gfxQuar, bringup.smu.sleepPending,
            runPmSusp, bringup.psp.sosAlive, pspSampled, pspSample);
        if (act == garnet_s3::WillPowerOnAction::QuarantineUntilVerified) {
            (void)amdgpu::gfx_off_power_event(devCtx, bringup.smu, amdgpu::GfxOffPowerEvent::WillPowerOn);
        }
        if (pmLock) IOLockUnlock(pmLock);
        return kIOReturnSuccess;
    }
    if (messageType == kIOMessageSystemHasPoweredOn) {
        const IOReturn rc = performS3Resume();
        amdgpu::runpm_set_s3_inhibit(runPm, false);
        return rc;
    }
    return kIOReturnSuccess;
}

IOReturn GarnetDriver::performS3Suspend() {
    if (!pmLock) return kIOReturnNotReady;
    IOLockLock(pmLock);
    if (s3Machine.state == garnet_s3::S3State::Suspended) {
        IOLockUnlock(pmLock);
        return kIOReturnSuccess;
    }
    if (s3Machine.begin_suspend() != garnet_s3::TransitionError::Ok) {
        IOLockUnlock(pmLock);
        return kIOReturnNotReady;
    }

    auto restoreTelemetryOnAbort = [&]() {
        if (telemThmBaseDw != 0u && mmioBase != nullptr) {
            __atomic_store_n(&telemReady, 1u, __ATOMIC_RELEASE);
        }
        amdgpu::telemetry_v2_arm(true);
        amdgpu::fan_on_power_event(garnet_fan::PowerEvent::ResumeReady);
        if (devCtx.smuOnline && !devCtx.graphicsPowerQuarantined()) {
            amdgpu::fan_init(this, devCtx, bringup.smu);
        }
    };

    quiesceThermalTelemetry();
    amdgpu::telemetry_v2_arm(false);
    amdgpu::fan_on_power_event(garnet_fan::PowerEvent::S3Suspend);

    uint32_t lossyArg = 1u;
    const bool lossyPresent = PE_parse_boot_argn("garnet-s3-lossy", &lossyArg, sizeof(lossyArg));
    const bool lossyAllowed = garnet_s3::s3_lossy_enabled(lossyPresent, lossyArg);
    bool forced = false; // running work was given up, so skip all waits for it

    auto loseContent = [&](const char *step, IOReturn why) {
        RDNA4LOG("s3: %s failed (0x%x) — suspending without saving user VRAM", step, static_cast<unsigned>(why));
        (void)s3Machine.mark_content_lost();
        amdgpu::n1c_poison_all_sessions();
    };
    // The page tables could not be saved or a submitter is stuck: nothing can be restored.
    auto failClosed = [&](const char *step, IOReturn why) {
        RDNA4LOG("s3: %s failed (0x%x) — quarantining before sleep", step, static_cast<unsigned>(why));
        if (irqSource) irqSource->disable();
        __atomic_store_n(&devCtx.gfxoffPowerQuarantined, true, __ATOMIC_RELEASE);
        s3Machine.quarantine(garnet_s3::QuarantineReason::SuspendFailed);
        amdgpu::n1c_poison_all_sessions();
        amdgpu::n1c_pm_quarantine();
        amdgpu::n1c_s3_discard_evicted();
        setProperty("Garnet,S3State", garnet_s3::s3_state_name(s3Machine.state));
        setProperty("Garnet,S3Status", "quarantined-suspend");
        IOLockUnlock(pmLock);
        return why;
    };

    const IOReturn brc = amdgpu::n1c_pm_begin_suspend(bringup, 3000u);
    if (brc != kIOReturnSuccess) {
        if (!lossyAllowed) {
            (void)s3Machine.refuse_suspend_oom();
            restoreTelemetryOnAbort();
            IOLockUnlock(pmLock);
            return brc;
        }
        loseContent("queue drain", brc);
        forced = true;
        const IOReturn frc = amdgpu::n1c_pm_force_suspend(bringup, 2000u);
        if (frc != kIOReturnSuccess) return failClosed("forced queue drain", frc);
    }

    amdgpu::n1c_timeline_s3_quiesce();
    const IOReturn sqrc = amdgpu::n1c_sdma_user_s3_quiesce(bringup, 200000u);
    if (sqrc != kIOReturnSuccess) {
        if (!lossyAllowed) {
            amdgpu::n1c_timeline_s3_resume();
            (void)amdgpu::n1c_sdma_user_s3_resume(bringup);
            amdgpu::n1c_pm_abort_suspend(bringup);
            (void)s3Machine.refuse_suspend_oom();
            restoreTelemetryOnAbort();
            IOLockUnlock(pmLock);
            return sqrc;
        }
        loseContent("user SDMA quiesce", sqrc);
        forced = true;
    }

    // Evict all cached persistent IOVA mappings and reset multi-slot VMID 0 GART
    // slots BEFORE VRAM eviction so zero stale IOVAs survive S3 suspend/resume.
    amdgpu::ioaccel_res::s3_evict_iova_cache();

    uint64_t evBytes = 0ull;
    uint32_t evChunks = 0u;
    if (!s3Machine.contentLost) {
        const IOReturn erc = amdgpu::n1c_s3_evict_vram(bringup, &evBytes, &evChunks);
        if (erc != kIOReturnSuccess) {
            if (!lossyAllowed) {
                amdgpu::n1c_timeline_s3_resume();
                (void)amdgpu::n1c_sdma_user_s3_resume(bringup);
                amdgpu::n1c_pm_abort_suspend(bringup);
                (void)s3Machine.refuse_suspend_oom();
                restoreTelemetryOnAbort();
                IOLockUnlock(pmLock);
                return erc;
            }
            loseContent("VRAM eviction", erc);
        }
    }
    if (s3Machine.contentLost) {
        // Page tables are a few MiB. Without them the wake would run on random mappings.
        const IOReturn prc = amdgpu::n1c_hung()
            ? kIOReturnAborted
            : amdgpu::n1c_s3_evict_vram(bringup, &evBytes, &evChunks, /*pageTablesOnly=*/true);
        if (prc != kIOReturnSuccess) return failClosed("page table eviction", prc);
    }
    (void)s3Machine.mark_evicted();

    (void)amdgpu::s3_snapshot_pci(pciDevice, bar0Size, &s3PciSnap);
    if (irqSource) irqSource->disable();
    s3SavedStage = bringup.reached;
    const bool preSmuFault = devCtx.graphicsPowerQuarantined() || bringup.smu.wakeUnverified;
    (void)amdgpu::gfx_off_power_event(devCtx, bringup.smu, amdgpu::GfxOffPowerEvent::WillSleep);
    const kern_return_t hkr = amdgpu::bringup_hw_suspend(
        bringup, /*sendPrepareUnload=*/true, /*saveGartPt=*/true,
        /*bestEffort=*/forced, /*smuFaulted=*/preSmuFault, /*gpuHung=*/forced);
    if (hkr != kIOReturnSuccess) {
        RDNA4LOG("s3: bringup_hw_suspend returned 0x%x", hkr);
    }
    // The wake would enable VMID 0 on whatever VRAM holds then.
    if (lossyAllowed && bringup.gmc.gart_pt_bus != 0ull && bringup.s3SavedGartPt == nullptr) {
        return failClosed("GART page table save", hkr != kIOReturnSuccess ? hkr : kIOReturnNoMemory);
    }

    amdgpu::n1c_pm_finish_suspend();
    (void)s3Machine.finish_suspend();
    setProperty("Garnet,S3State", garnet_s3::s3_state_name(s3Machine.state));
    IOLockUnlock(pmLock);
    RDNA4LOG("s3: suspend complete (evicted %llu MiB in %u chunks)",
             (unsigned long long)(evBytes >> 20), evChunks);
    return kIOReturnSuccess;
}

IOReturn GarnetDriver::performS3Resume() {
    if (!pmLock) return kIOReturnNotReady;
    IOLockLock(pmLock);
    if (s3Machine.state != garnet_s3::S3State::Suspended) {
        IOReturn rc = kIOReturnSuccess;
        const bool runPmSusp = __atomic_load_n(&runPm.suspended, __ATOMIC_ACQUIRE);
        bool pspSampled = false;
        uint32_t sample = 0u;
        uint32_t c2p81Off = 0u;
        if (s3OptIn && s3Machine.state == garnet_s3::S3State::Running && bringup.psp.sosAlive &&
            !runPmSusp &&
            disc.regByteOffset(IpDiscovery::HwMp0, 0u, 0u, rdna4::regs::kMp0C2pMsg81, c2p81Off)) {
            sample = mmioRead32(c2p81Off >> 2);
            for (uint32_t i = 1u; sample == 0xFFFFFFFFu && i < garnet_s3::kPspSampleTries; ++i) {
                IOSleep(garnet_s3::kPspSampleGapMs);
                sample = mmioRead32(c2p81Off >> 2);
            }
            pspSampled = true;
        }
        const garnet_s3::RunningWakeAction act = garnet_s3::decide_running_wake_action(
            s3Machine.state, s3OptIn, runPmSusp, bringup.psp.sosAlive, pspSampled, sample,
            devCtx.graphicsPowerQuarantined(), bringup.smu.wakeUnverified, bringup.smu.sleepPending);
        if (act == garnet_s3::RunningWakeAction::QuarantinePowerLost) {
            // Nothing was saved before power went away. The VMID 0 page table now holds random
            // entries, so a cold re-init could send GPU DMA to any host page: fail closed.
            RDNA4LOG("s3: GPU lost power without a completed suspend (psp=0x%08x) — quarantining", sample);
            if (irqSource) irqSource->disable();
            __atomic_store_n(&devCtx.gfxoffPowerQuarantined, true, __ATOMIC_RELEASE);
            s3Machine.quarantine(garnet_s3::QuarantineReason::PowerLostWhileRunning);
            amdgpu::n1c_poison_all_sessions();
            amdgpu::n1c_pm_quarantine();
            amdgpu::n1c_s3_discard_evicted();
            setProperty("Garnet,S3State", garnet_s3::s3_state_name(s3Machine.state));
            setProperty("Garnet,S3Status", "quarantined-power-lost");
            rc = kIOReturnAborted;
        } else if (act == garnet_s3::RunningWakeAction::VerifySmuAndClear) {
            {
                amdgpu::SmuSeq smuSeq;
                if (smuSeq.held) {
                    bringup.smu.displayWakeDev   = &devCtx;
                    bringup.smu.displayWakePhase = 2u;
                }
            }
            (void)amdgpu::gfx_off_power_event(devCtx, bringup.smu, amdgpu::GfxOffPowerEvent::HasPoweredOn);
            bool smuWakeOk = false;
            if (amdgpu::smu_display_wake_pin_allowed(bringup.smu)) {
                smuWakeOk = (amdgpu::smu_repin_uclk_after_wake(devCtx, bringup.smu, bringup.smuVersion) == kIOReturnSuccess);
            }
            if (!smuWakeOk && devCtx.smuOnline) {
                amdgpu::SmuSeq smuSeq;
                if (smuSeq.held) {
                    smuWakeOk = (amdgpu::smu_test_message(devCtx) == kIOReturnSuccess);
                }
            }
            if (smuWakeOk) {
                amdgpu::SmuSeq smuSeq;
                if (smuSeq.held) {
                    __atomic_store_n(&devCtx.gfxoffPowerQuarantined, false, __ATOMIC_RELEASE);
                    bringup.smu.sleepPending   = false;
                    bringup.smu.wakeUnverified = false;
                    amdgpu::gfxoff_sync_dev_state_locked(devCtx, bringup.smu);
                }
                if (telemThmBaseDw != 0u && mmioBase != nullptr && !devCtx.graphicsPowerQuarantined()) {
                    __atomic_store_n(&telemReady, 1u, __ATOMIC_RELEASE);
                }
                amdgpu::telemetry_v2_arm(!devCtx.graphicsPowerQuarantined());
                amdgpu::fan_on_power_event(garnet_fan::PowerEvent::ResumeReady);
                if (devCtx.smuOnline && !devCtx.graphicsPowerQuarantined()) {
                    amdgpu::fan_init(this, devCtx, bringup.smu);
                }
                publishGfxOffProperties();
                RDNA4LOG("s3: cleared transient GFXOFF wake quarantine on live Running GPU (psp=0x%08x)", sample);
            } else {
                RDNA4LOG("s3: live Running wake SMU verification failed — keeping GFXOFF quarantine");
            }
        }
        IOLockUnlock(pmLock);
        return rc;
    }

    // Restore and verify PCI MSE/BME/BAR0..5/ReBAR BEFORE touching any BAR5 MMIO register.
    garnets3::WakeVerifyResult vres = garnets3::WakeVerifyResult::Ok;
    if (!amdgpu::s3_restore_and_verify_pci(pciDevice, s3PciSnap, &vres)) {
        s3Machine.quarantine(garnet_s3::QuarantineReason::RebarRestoreFailed);
        amdgpu::n1c_pm_quarantine();
        amdgpu::n1c_s3_discard_evicted();
        setProperty("Garnet,S3State", garnet_s3::s3_state_name(s3Machine.state));
        IOLockUnlock(pmLock);
        return kIOReturnIOError;
    }

    // Detect aborted S3 (live ticking PSP C2PMSG_81 via MP0 IP discovery offset).
    uint32_t s1 = 0u, s2 = 0u;
    uint32_t c2p81ByteOff = 0u;
    if (disc.regByteOffset(IpDiscovery::HwMp0, 0u, 0u, rdna4::regs::kMp0C2pMsg81, c2p81ByteOff)) {
        s1 = mmioRead32(c2p81ByteOff >> 2);
        s2 = s1;
        if (s1 != 0u && s1 != 0xFFFFFFFFu) {
            IOSleep(100);
            s2 = mmioRead32(c2p81ByteOff >> 2);
        }
    }
    const bool abortedS3 = garnets3::need_mode1_reset_on_resume(s1, s2);
    const bool contentLost = s3Machine.contentLost;
    (void)s3Machine.begin_wake(abortedS3);
    (void)s3Machine.mark_rebar_checked();

    configurePatWcIfRequested();
    const bool pspOk = coldReinitAfterS3(abortedS3);
    if (pspOk && irqSource) irqSource->enable();
    const amdgpu::BringupStage resumeTarget =
        (s3SavedStage != amdgpu::BringupStage::None) ? s3SavedStage : bringup.reached;
    const kern_return_t rkr = pspOk
        ? amdgpu::bringup_hw_resume(bringup, resumeTarget, /*skipPspStages=*/false)
        : kIOReturnIOError;
    if (rkr != kIOReturnSuccess) {
        if (irqSource) irqSource->disable();
        devCtx.gfxoffPowerQuarantined = true;
        s3Machine.quarantine(garnet_s3::QuarantineReason::HwResumeFailed);
        amdgpu::n1c_pm_quarantine();
        amdgpu::n1c_s3_discard_evicted();
        setProperty("Garnet,S3State", garnet_s3::s3_state_name(s3Machine.state));
        setProperty("Garnet,S3Status", "quarantined-hw-resume");
        IOLockUnlock(pmLock);
        return rkr;
    }

    {
        uint32_t hdcpArg = 1u;
        const bool hdcpPresent = PE_parse_boot_argn("garnet-hdcp", &hdcpArg, sizeof(hdcpArg));
        amdgpu::psp_ta_set_hdcp_policy(bringup.psp, hdcpPresent, hdcpArg);
    }

    // Verify live SMU responsiveness and resolve GFXOFF wake state BEFORE SDMA7 VRAM
    // restore, context restore, VCN FW reload, and UMQ/SDMA-user re-arming, then hold
    // ScopedGfxOffGuard across the entire restore block so GC never power-gates mid-restore.
    {
        amdgpu::SmuSeq smuSeq;
        if (smuSeq.held) {
            bringup.smu.displayWakeDev   = &devCtx;
            bringup.smu.displayWakePhase = 2u;
        }
    }
    (void)amdgpu::gfx_off_power_event(devCtx, bringup.smu, amdgpu::GfxOffPowerEvent::HasPoweredOn);
    bool smuWakeOk = false;
    if (amdgpu::smu_display_wake_pin_allowed(bringup.smu)) {
        smuWakeOk = (amdgpu::smu_repin_uclk_after_wake(devCtx, bringup.smu, bringup.smuVersion) == kIOReturnSuccess);
    }
    if (!smuWakeOk && devCtx.smuOnline) {
        amdgpu::SmuSeq smuSeq;
        if (smuSeq.held) {
            smuWakeOk = (amdgpu::smu_test_message(devCtx) == kIOReturnSuccess);
        }
    }
    if (smuWakeOk) {
        amdgpu::SmuSeq smuSeq;
        if (smuSeq.held) {
            __atomic_store_n(&devCtx.gfxoffPowerQuarantined, false, __ATOMIC_RELEASE);
            bringup.smu.sleepPending   = false;
            bringup.smu.wakeUnverified = false;
            amdgpu::gfxoff_sync_dev_state_locked(devCtx, bringup.smu);
            (void)amdgpu::smu_df_cstate_reapply_after_s3_resume(devCtx);
        }
    }

    uint64_t restoredBytes = 0ull;
    {
        amdgpu::ScopedGfxOffGuard resumeGfxGuard(devCtx);
        const IOReturn vrc = amdgpu::n1c_s3_restore_vram(bringup, &restoredBytes);
        if (vrc != kIOReturnSuccess) {
            devCtx.gfxoffPowerQuarantined = true;
            s3Machine.quarantine(garnet_s3::QuarantineReason::VramRestoreFailed);
            amdgpu::n1c_pm_quarantine();
            setProperty("Garnet,S3State", garnet_s3::s3_state_name(s3Machine.state));
            setProperty("Garnet,S3Status", "quarantined-vram-restore");
            IOLockUnlock(pmLock);
            return vrc;
        }

        const IOReturn crc = amdgpu::n1c_s3_restore_contexts(bringup);
        if (crc != kIOReturnSuccess) {
            devCtx.gfxoffPowerQuarantined = true;
            s3Machine.quarantine(garnet_s3::QuarantineReason::HwResumeFailed);
            amdgpu::n1c_pm_quarantine();
            setProperty("Garnet,S3State", garnet_s3::s3_state_name(s3Machine.state));
            setProperty("Garnet,S3Status", "quarantined-ctx-restore");
            IOLockUnlock(pmLock);
            return crc;
        }

        amdgpu::vcn5::resume(bringup, /*hwReset=*/true);
        if (contentLost) amdgpu::n1c_release_lost_queues(bringup);
        (void)amdgpu::n1c_sdma_user_s3_resume(bringup);
        (void)s3Machine.mark_restored();
        (void)s3Machine.finish_wake();
        (void)s3Machine.on_fb_power_on();
        if (telemThmBaseDw != 0u && mmioBase != nullptr && !devCtx.graphicsPowerQuarantined()) {
            __atomic_store_n(&telemReady, 1u, __ATOMIC_RELEASE);
        }
        amdgpu::telemetry_v2_arm(!devCtx.graphicsPowerQuarantined());
        if (smuWakeOk) {
            amdgpu::fan_on_power_event(garnet_fan::PowerEvent::ResumeReady);
            if (devCtx.smuOnline && !devCtx.graphicsPowerQuarantined()) {
                amdgpu::fan_init(this, devCtx, bringup.smu);
            }
        }
        amdgpu::runpm_refresh_pci_snapshot(runPm, s3PciSnap);
        publishGfxOffProperties();
        setProperty("Garnet,S3State", garnet_s3::s3_state_name(s3Machine.state));
        setProperty("Garnet,S3Status", contentLost ? "content-lost" : "ok");
        IOLockUnlock(pmLock);

        // Bring up cold DCN primary & secondary displays BEFORE resuming UMQs and opening
        // the userspace submission barrier so 4K@160Hz cold-bringup runs free of GPU/UMQ
        // memory-fabric contention while keeping GFXOFF disallowed contiguously across
        // VRAM restore, DCN cold-bringup, UMQ resume, KGQ EOP verification, and barrier open.
        amdgpu::smu_dal_reset_pipe_display_clocks();
        rdna4dcn::s3ResetHwIrqCache(this);
        garnet::dcn::sharedDisplayHdcpController().onS3Resume();
        garnet_primary_fb_resume_system_transitions();
        rdna4dcn::dmubHandoffPrepareS3Resume();
        rdna4dcn::handoffDalDmub(this);
        garnet_primary_fb_notify_wake(this);
        rdna4dcn::autoSecondaryResumeFromS3(this);

        amdgpu::n1c_timeline_s3_resume();
        const IOReturn kgqKr = amdgpu::n1c_s3_verify_kgq_after_umq();
        if (kgqKr != kIOReturnSuccess) {
            if (contentLost) amdgpu::n1c_complete_lost_work();
            IOLockLock(pmLock);
            devCtx.gfxoffPowerQuarantined = true;
            s3Machine.quarantine(garnet_s3::QuarantineReason::HwResumeFailed);
            amdgpu::n1c_pm_quarantine();
            setProperty("Garnet,S3State", garnet_s3::s3_state_name(s3Machine.state));
            setProperty("Garnet,S3Status", "quarantined-post-umq-kgq");
            IOLockUnlock(pmLock);
            RDNA4LOG("s3: post-umq KGQ EOP verification failed (%#x) — quarantined", kgqKr);
            return kgqKr;
        }
        if (contentLost) amdgpu::n1c_complete_lost_work();
        amdgpu::n1c_pm_resume_open();
    }
    RDNA4LOG("s3: resume complete (restored %llu MiB, aborted=%u)",
             (unsigned long long)(restoredBytes >> 20), abortedS3 ? 1u : 0u);
    return kIOReturnSuccess;
}
