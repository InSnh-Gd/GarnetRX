// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host ASan+UBSan regression tests for S5 shutdown / warm-restart hardening
// when GPU HUNG (n1c_hung / kAdHung) is latched vs. healthy shutdown/reboot.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <fstream>
#include <sstream>
#include <string>

#include "garnet_s5_shutdown_pure.h"
#include "amdgpu_cp.h"

static int gFails = 0;

static void check(bool ok, const char *msg) {
    if (!ok) {
        fprintf(stderr, "FAIL: %s\n", msg);
        ++gFails;
    }
}

static void check_u32(const char *msg, uint32_t got, uint32_t want) {
    if (got != want) {
        fprintf(stderr, "FAIL: %s (got=%u want=%u)\n", msg, got, want);
        ++gFails;
    }
}

static std::string read_file(const char *path) {
    std::ifstream in(path);
    if (!in) {
        fprintf(stderr, "FAIL: unable to open %s\n", path);
        ++gFails;
        return {};
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static void test_boot_arg_and_fault_helpers() {
    using namespace garnet_s5;

    // Default-ON with explicit =0 triage kill-switch.
    check(s5_hung_reset_opt_in(false, 0u), "default ON when boot-arg absent");
    check(s5_hung_reset_opt_in(true, 1u), "ON when garnet-s5-hung-reset=1");
    check(s5_hung_reset_opt_in(true, 2u), "ON for non-zero value");
    check(!s5_hung_reset_opt_in(true, 0u), "OFF when garnet-s5-hung-reset=0");

    // Pre-existing fault includes latched GPU HUNG.
    check(!s5_pre_existing_power_fault(false, false, false), "healthy is not faulted");
    check(s5_pre_existing_power_fault(true, false, false), "gfxoff quarantine is faulted");
    check(s5_pre_existing_power_fault(false, true, false), "wakeUnverified is faulted");
    check(s5_pre_existing_power_fault(false, false, true), "gpuHung is faulted");

    // bringup_hw_suspend policy: fail closed for stop()/S3, skip waits for S5.
    check(!bringup_hw_suspend_fail_closed(false, false), "healthy stop does not fail closed");
    check(bringup_hw_suspend_fail_closed(true, false), "hung stop/S3 fails closed");
    check(!bringup_hw_suspend_fail_closed(true, true), "hung S5 bestEffort continues");
    check(!bringup_hw_suspend_skip_waits(false, true), "healthy S5 keeps normal waits");
    check(!bringup_hw_suspend_skip_waits(true, false), "hung stop/S3 does not skip waits");
    check(bringup_hw_suspend_skip_waits(true, true), "hung S5 bestEffort skips waits");
}

static void test_healthy_plans() {
    using namespace garnet_s5;

    S5ShutdownInput in {};
    in.powerOff              = false;
    in.gpuHung               = false;
    in.mmioAccessible        = true;
    in.pcieLinkLost          = false;
    in.mp1Resolved           = true;
    in.preExistingPowerFault = false;
    in.hasBringupDev         = true;
    in.hungResetEnabled      = true;

    const S5ShutdownPlan restart = plan_s5_shutdown(in);
    check_u32("healthy restart mode", (uint32_t)restart.teardownMode, (uint32_t)S5TeardownMode::Healthy);
    check(restart.runEarlyUnclampGfxclk, "healthy restart unclamps GFXCLK");
    check(restart.runVcnWaitFence && !restart.vcnForceRecoveringStop, "healthy restart drains VCN");
    check(restart.runFbHdrExit, "healthy restart runs HDR exit");
    check(restart.runN1cDrainWait && restart.forceN1cQuarantine, "healthy restart drains & quarantines n1c");
    check(!restart.skipHdcpTaUnload, "healthy restart unloads HDCP TAs");
    check(restart.sendPrepareMp1ForUnload, "healthy restart sends PrepareMp1ForUnload");
    check(!restart.issueMode1Reset, "healthy restart does NOT issue Mode-1 reset");
    check(!restart.restorePciAfterMode1 && !restart.waitEarlyReadyAfterMode1, "healthy restart skips post-Mode1");
    check(!restart.pciEnterD3hot, "healthy restart keeps D0");
    check_u32("healthy SDMA poll budget", restart.maxSdmaPollMs, kHealthySdmaPollMs);
    check_u32("healthy MES wait budget", restart.maxMesWaitUs, kHealthyMesWaitUs);
    check_u32("healthy CP halt poll budget", restart.maxCpHaltPollMs, kHealthyCpHaltPollMs);
    check_u32("healthy PSP destroy budget", restart.maxPspDestroyWaitMs, kHealthyPspDestroyWaitMs);
    check_u32("healthy mode1 sleep", restart.mode1SleepMs, 0u);

    in.powerOff = true;
    const S5ShutdownPlan pwrOff = plan_s5_shutdown(in);
    check(pwrOff.pciEnterD3hot, "healthy power-off enters D3hot");
    check(!pwrOff.issueMode1Reset, "healthy power-off does NOT issue Mode-1 reset");

    in.preExistingPowerFault = true;
    const S5ShutdownPlan preFault = plan_s5_shutdown(in);
    check_u32("pre-fault mode stays Healthy", (uint32_t)preFault.teardownMode, (uint32_t)S5TeardownMode::Healthy);
    check(!preFault.runEarlyUnclampGfxclk, "pre-fault skips GFXCLK unclamp");
    check(!preFault.sendPrepareMp1ForUnload, "pre-fault skips PrepareMp1ForUnload");
    check(!preFault.issueMode1Reset, "non-hung pre-fault does not issue Mode-1 reset");
}

static void test_hung_plans() {
    using namespace garnet_s5;

    S5ShutdownInput in {};
    in.powerOff              = false;
    in.gpuHung               = true;
    in.mmioAccessible        = true;
    in.pcieLinkLost          = false;
    in.mp1Resolved           = true;
    in.preExistingPowerFault = true;
    in.hasBringupDev         = true;
    in.hungResetEnabled      = true;

    // 1. Live HUNG warm restart -> fast halt + bounded Mode-1 reset + PCI restore + early-ready + D0.
    const S5ShutdownPlan hungRestart = plan_s5_shutdown(in);
    check_u32("hung restart mode", (uint32_t)hungRestart.teardownMode, (uint32_t)S5TeardownMode::HungFastHalt);
    check(!hungRestart.runEarlyUnclampGfxclk, "hung restart skips GFXCLK unclamp");
    check(!hungRestart.runVcnWaitFence && hungRestart.vcnForceRecoveringStop, "hung restart forces VCN recovering stop");
    check(!hungRestart.runFbHdrExit, "hung restart skips FB HDR exit");
    check(!hungRestart.runN1cDrainWait && hungRestart.forceN1cQuarantine, "hung restart skips n1c drain, forces quarantine");
    check(hungRestart.skipHdcpTaUnload, "hung restart skips HDCP TA unload");
    check(!hungRestart.sendPrepareMp1ForUnload, "hung restart skips PrepareMp1ForUnload");
    check(hungRestart.issueMode1Reset, "hung restart issues Mode-1 reset");
    check(hungRestart.restorePciAfterMode1, "hung restart restores PCI/ReBAR after Mode-1");
    check(hungRestart.waitEarlyReadyAfterMode1, "hung restart waits early-ready after Mode-1");
    check(!hungRestart.pciEnterD3hot, "hung restart keeps D0");
    check_u32("hung SDMA poll = 0", hungRestart.maxSdmaPollMs, 0u);
    check_u32("hung MES wait = 0", hungRestart.maxMesWaitUs, 0u);
    check_u32("hung CP halt poll = 0", hungRestart.maxCpHaltPollMs, 0u);
    check_u32("hung PSP destroy wait = 0", hungRestart.maxPspDestroyWaitMs, 0u);
    check_u32("hung mode1 sleep bounded", hungRestart.mode1SleepMs, kMode1ResetSleepMs);
    check_u32("hung early ready bounded", hungRestart.earlyReadyTimeoutMs, kMode1EarlyReadyMs);

    // 2. Kill-switch garnet-s5-hung-reset=0 disables Mode-1 reset while preserving fast halts.
    in.hungResetEnabled = false;
    const S5ShutdownPlan killSwitch = plan_s5_shutdown(in);
    check_u32("kill-switch mode stays HungFastHalt", (uint32_t)killSwitch.teardownMode, (uint32_t)S5TeardownMode::HungFastHalt);
    check(!killSwitch.issueMode1Reset, "kill-switch skips Mode-1 reset");
    check(!killSwitch.restorePciAfterMode1 && !killSwitch.waitEarlyReadyAfterMode1, "kill-switch skips post-Mode1");
    check(!killSwitch.sendPrepareMp1ForUnload && killSwitch.skipHdcpTaUnload, "kill-switch keeps safe skips");
    check_u32("kill-switch keeps 0 ms SDMA wait", killSwitch.maxSdmaPollMs, 0u);
    check_u32("kill-switch keeps 0 ms mode1 sleep", killSwitch.mode1SleepMs, 0u);

    // 3. HUNG cold power-off enters D3hot without Mode-1 reset.
    in.hungResetEnabled = true;
    in.powerOff = true;
    const S5ShutdownPlan hungOff = plan_s5_shutdown(in);
    check(hungOff.pciEnterD3hot, "hung power-off enters D3hot");
    check(!hungOff.issueMode1Reset, "hung power-off skips Mode-1 reset");
    check_u32("hung power-off mode", (uint32_t)hungOff.teardownMode, (uint32_t)S5TeardownMode::HungFastHalt);

    // 4. Unresolved MP1 BASE_IDX 1 fails closed (no Mode-1 reset).
    in.powerOff = false;
    in.mp1Resolved = false;
    const S5ShutdownPlan noMp1 = plan_s5_shutdown(in);
    check(!noMp1.issueMode1Reset, "unresolved MP1 skips Mode-1 reset");
    check_u32("unresolved MP1 mode1 sleep = 0", noMp1.mode1SleepMs, 0u);
}

static void test_no_mmio_and_linkloss() {
    using namespace garnet_s5;

    S5ShutdownInput in {};
    in.powerOff         = false;
    in.gpuHung          = true;
    in.mmioAccessible   = false;
    in.pcieLinkLost     = false;
    in.mp1Resolved      = true;
    in.hasBringupDev    = true;
    in.hungResetEnabled = true;

    const S5ShutdownPlan noMmio = plan_s5_shutdown(in);
    check_u32("no-mmio mode", (uint32_t)noMmio.teardownMode, (uint32_t)S5TeardownMode::NoMmio);
    check(!noMmio.issueMode1Reset && !noMmio.sendPrepareMp1ForUnload && !noMmio.runFbHdrExit, "no-mmio skips all HW ops");
    check(noMmio.forceN1cQuarantine, "no-mmio still quarantines n1c clients");
    check(noMmio.skipHdcpTaUnload, "no-mmio skips HDCP TA unload");

    in.mmioAccessible = true;
    in.pcieLinkLost = true;
    const S5ShutdownPlan deadLink = plan_s5_shutdown(in);
    check_u32("link-loss mode", (uint32_t)deadLink.teardownMode, (uint32_t)S5TeardownMode::NoMmio);
    check(!deadLink.issueMode1Reset, "link-loss skips Mode-1 reset");
    check(deadLink.forceN1cQuarantine, "link-loss still quarantines n1c clients");
}

static void test_prepare_unload_gate_and_legacy_rb() {
    using namespace garnet_s5;

    check(s5_should_send_prepare_mp1_for_unload(true, true, true, false, false),
          "PrepareMp1ForUnload sent when GC teardown ran and SMU healthy");
    check(!s5_should_send_prepare_mp1_for_unload(true, false, true, false, false),
          "PrepareMp1ForUnload skipped when GC teardown did not run");
    check(!s5_should_send_prepare_mp1_for_unload(false, true, true, false, false),
          "PrepareMp1ForUnload skipped when not requested");
    check(!s5_should_send_prepare_mp1_for_unload(true, true, false, false, false),
          "PrepareMp1ForUnload skipped when SMU offline");
    check(!s5_should_send_prepare_mp1_for_unload(true, true, true, true, false),
          "PrepareMp1ForUnload skipped when SMU faulted");
    check(!s5_should_send_prepare_mp1_for_unload(true, true, true, false, true),
          "PrepareMp1ForUnload skipped when GPU hung");

    check_u32("CP_GFX_MQD_BASE_ADDR offset",
              amdgpu::CPRegs::CP_GFX_MQD_BASE_ADDR.offset, 0x1E7Eu);
    check_u32("CP_GFX_MQD_BASE_ADDR_HI offset",
              amdgpu::CPRegs::CP_GFX_MQD_BASE_ADDR_HI.offset, 0x1E7Fu);
    check_u32("CP_GFX_MQD_CONTROL offset",
              amdgpu::CPRegs::CP_GFX_MQD_CONTROL.offset, 0x1E9Au);
    check_u32("CP_GFX_MQD_CONTROL default",
              amdgpu::kRegCP_GFX_MQD_CONTROL_DEFAULT, 0x100u);

    check(!gfxoff_legacy_path_blocked(false, false),
          "GFXOFF allowed when legacy RB0 and MES fallback are inactive");
    check(gfxoff_legacy_path_blocked(true, false),
          "GFXOFF blocked when legacy RB0 path is active");
    check(gfxoff_legacy_path_blocked(false, true),
          "GFXOFF blocked when MES fallback is active");
    check(gfxoff_legacy_path_blocked(true, true),
          "GFXOFF blocked when legacy RB0 and MES fallback are both active");
}

static void test_order_validator() {
    using namespace garnet_s5;

    // Healthy order (skips Mode1Reset -> PciRestore -> EarlyReady).
    S5OrderValidator v;
    v.begin(/*expectMode1Reset=*/false);
    check(v.record(S5Stage::EarlyQuiesce), "healthy EarlyQuiesce");
    check(v.record(S5Stage::PrimaryFb), "healthy PrimaryFb");
    check(v.record(S5Stage::PeerFence), "healthy PeerFence");
    check(v.record(S5Stage::ClientQuarantine), "healthy ClientQuarantine");
    check(v.record(S5Stage::IrqTeardown), "healthy IrqTeardown");
    check(v.record(S5Stage::HwSuspend), "healthy HwSuspend");
    check(v.record(S5Stage::PciS5Quiesce), "healthy PciS5Quiesce");
    check(v.complete(), "healthy sequence complete");

    // HUNG warm-restart order (includes Mode1Reset -> PciRestore -> EarlyReady -> PciS5Quiesce).
    v.begin(/*expectMode1Reset=*/true);
    check(v.record(S5Stage::EarlyQuiesce), "hung EarlyQuiesce");
    check(v.record(S5Stage::PrimaryFb), "hung PrimaryFb");
    check(v.record(S5Stage::PeerFence), "hung PeerFence");
    check(v.record(S5Stage::ClientQuarantine), "hung ClientQuarantine");
    check(v.record(S5Stage::IrqTeardown), "hung IrqTeardown");
    check(v.record(S5Stage::HwSuspend), "hung HwSuspend");
    check(v.record(S5Stage::Mode1Reset), "hung Mode1Reset");
    check(v.record(S5Stage::PciRestore), "hung PciRestore");
    check(v.record(S5Stage::EarlyReady), "hung EarlyReady");
    check(v.record(S5Stage::PciS5Quiesce), "hung PciS5Quiesce");
    check(v.complete(), "hung sequence complete");

    // Skipping Mode1Reset when expected must fail.
    v.begin(/*expectMode1Reset=*/true);
    (void)v.record(S5Stage::EarlyQuiesce);
    (void)v.record(S5Stage::PrimaryFb);
    (void)v.record(S5Stage::PeerFence);
    (void)v.record(S5Stage::ClientQuarantine);
    (void)v.record(S5Stage::IrqTeardown);
    (void)v.record(S5Stage::HwSuspend);
    check(!v.record(S5Stage::PciS5Quiesce), "skipping Mode1Reset rejected");
    check(!v.complete(), "incomplete rejected");

    // Issuing Mode1Reset when NOT expected must fail.
    v.begin(/*expectMode1Reset=*/false);
    (void)v.record(S5Stage::EarlyQuiesce);
    (void)v.record(S5Stage::PrimaryFb);
    (void)v.record(S5Stage::PeerFence);
    (void)v.record(S5Stage::ClientQuarantine);
    (void)v.record(S5Stage::IrqTeardown);
    (void)v.record(S5Stage::HwSuspend);
    check(!v.record(S5Stage::Mode1Reset), "unexpected Mode1Reset rejected");
    check(!v.complete(), "violated rejected");

    // Calling PciS5Quiesce before PciRestore/EarlyReady must fail.
    v.begin(/*expectMode1Reset=*/true);
    (void)v.record(S5Stage::EarlyQuiesce);
    (void)v.record(S5Stage::PrimaryFb);
    (void)v.record(S5Stage::PeerFence);
    (void)v.record(S5Stage::ClientQuarantine);
    (void)v.record(S5Stage::IrqTeardown);
    (void)v.record(S5Stage::HwSuspend);
    (void)v.record(S5Stage::Mode1Reset);
    check(!v.record(S5Stage::PciS5Quiesce), "PciS5Quiesce before PciRestore rejected");
}

static void test_source_wiring_contracts() {
    const std::string pm   = read_file("../src/GarnetDriverPmS3.cpp");
    const std::string init = read_file("../src/amd/amdgpu_init.cpp");
    const std::string smu  = read_file("../src/amd/smu_v14_0.cpp");
    const std::string cp   = read_file("../src/amd/cp_v12_0.cpp");
    const std::string vcn  = read_file("../src/amd/garnet_vcn_device.cpp");
    const std::string fb   = read_file("../src/GarnetPrimaryFbFams2Pm.cpp");
    const std::string hdcp = read_file("../src/dcn/dcn41_hdcp_hw.cpp");
    const std::string vm   = read_file("../src/amd/garnet_session_vm.cpp");

    check(pm.find("garnet-s5-hung-reset") != std::string::npos &&
          pm.find("garnet_s5::plan_s5_shutdown") != std::string::npos &&
          pm.find("garnet_s5::s5_pre_existing_power_fault") != std::string::npos &&
          pm.find("amdgpu::smu_mode1_reset(devCtx)") != std::string::npos &&
          pm.find("amdgpu::s3_restore_and_verify_pci(") != std::string::npos &&
          pm.find("amdgpu::cold_post_wait_early_ready(") != std::string::npos &&
          pm.find("onShutdown(s5Plan.skipHdcpTaUnload)") != std::string::npos,
          "GarnetDriverPmS3.cpp wires S5 hung reset plan, post-Mode1 restore, and HDCP skip");

    const size_t posM1 = pm.find("amdgpu::smu_mode1_reset(devCtx)");
    const size_t posRestore = pm.find("amdgpu::s3_restore_and_verify_pci(", posM1);
    const size_t posReady = pm.find("amdgpu::cold_post_wait_early_ready(", posRestore);
    const size_t posPci = pm.find("amdgpu::pci_s5_quiesce_device(", posReady);
    check(posM1 != std::string::npos && posRestore > posM1 &&
          posReady > posRestore && posPci > posReady,
          "GarnetDriverPmS3.cpp orders Mode-1 -> PCI restore -> early-ready -> pci_s5_quiesce_device");

    check(init.find("garnet_s5::bringup_hw_suspend_fail_closed") != std::string::npos &&
          init.find("garnet_s5::bringup_hw_suspend_skip_waits") != std::string::npos &&
          init.find("/*waitIdle=*/false") != std::string::npos &&
          init.find("/*forceRecovering=*/skipWaits") != std::string::npos,
          "amdgpu_init.cpp fails closed on hung non-bestEffort and skips waits on hung S5");
    check(init.find("s5_should_send_prepare_mp1_for_unload") != std::string::npos &&
          init.find("skipping smu_prepare_mp1_for_unload because GC teardown did not run") !=
              std::string::npos &&
          init.find("gfxoff_legacy_path_blocked(ctx.cpLegacyRb, ctx.mesFailed)") !=
              std::string::npos,
          "amdgpu_init.cpp gates PrepareMp1ForUnload on GC teardown and blocks GFXOFF on legacy paths");

    const size_t posMqdInit = cp.find("cp_gfx_mqd_init(dev, cp)");
    const size_t posMqdBase = cp.find("CPRegs::CP_GFX_MQD_BASE_ADDR");
    const size_t posRbActive = cp.find("CPRegs::CP_RB_ACTIVE");
    check(cp.find("if (cp.mqd_bus == 0ull)") != std::string::npos &&
          cp.find("refusing to arm with MQD base 0") != std::string::npos &&
          posMqdInit != std::string::npos && posMqdBase > posMqdInit &&
          posRbActive > posMqdBase,
          "cp_v12_0.cpp refuses zero MQD base and programs MQD before CP_RB_ACTIVE");

    check(smu.find("if (pcie_link_lost(dev))") != std::string::npos,
          "smu_mode1_reset guards PCIe link loss");
    check(cp.find("if (!enable && !waitIdle)") != std::string::npos,
          "cp_enable supports immediate halt without CP_STAT spin");
    check(vcn.find("forceRecovering || n1c_hung()") != std::string::npos,
          "vcn5::quiesce skips wait_fence and forces recovering stop when hung");
    check(fb.find("!runtimeHung && rdna4dcn::bind(drv)") != std::string::npos,
          "PrimaryFB onSystemShutdown skips HDR10 exit MMIO when runtimeHung");
    check(hdcp.find("if (!skipTaUnload)") != std::string::npos,
          "HDCP onShutdown skips PSP TA unload and retains shmem when hung");
    check(vm.find("if (n1c_hung())") != std::string::npos,
          "n1c_pm_begin_suspend aborts before VCN quiesce when hung");
}

int main() {
    test_boot_arg_and_fault_helpers();
    test_healthy_plans();
    test_hung_plans();
    test_no_mmio_and_linkloss();
    test_prepare_unload_gate_and_legacy_rb();
    test_order_validator();
    test_source_wiring_contracts();
    if (gFails != 0) {
        fprintf(stderr, "garnet_s5_shutdown_test: %d failure(s)\n", gFails);
        return 1;
    }
    printf("garnet_s5_shutdown_test: PASS\n");
    return 0;
}
