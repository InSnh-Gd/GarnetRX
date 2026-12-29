// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/amdgpu_init.cpp) and adapted for Garnet IOKit kernel bringup,
// Stage-3C power sequencing, non-destructive S3/RunPM suspend-resume, and
// fail-closed teardown.

#include <string.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>

#include "../fw/fw_table.h"
#include "amdgpu_init.h"
#include "amdgpu_ip_dispatch.hpp"
#include "amdgpu_log.h"
#include "amdgpu_ucode_extract.h"
#include "amdgpu_ucode_psp.h"
#include "cp_pm4_gfx12.h"
#include "garnet_power_policy_pure.h"
#include "garnet_s5_shutdown_pure.h"
#include "mes_kern_gfx.hpp"
#include "nbif_v6_3_1.h"

#define INIT_LOG(fmt, ...) AMDGPU_LOG("init", fmt, ##__VA_ARGS__)

void rdna4_sdmadcc_default(void);
void rdna4_sdmadcc_reset(void);

namespace amdgpu {

bool n1c_rings_busy();
bool n1c_rings_busy_for_gfxoff();
bool n1c_kcq_busy();
rdna4pwr::UmqActivity n1c_umq_activity();

static bool idle_dpm_hw_busy(void *) {
    return n1c_rings_busy();
}

static bool gfxoff_hw_busy(void *) {
    return n1c_rings_busy_for_gfxoff();
}

static bool idle_dpm_kcq_busy(void *) {
    return n1c_kcq_busy();
}

static bool gfxoff_pre_allow_cb(void *ctx) {
    auto *b = static_cast<BringupContext *>(ctx);
    return !b || mes_kern_gfx_unmap_idle_for_gfxoff(*b);
}

const char *stage_name(BringupStage s) {
    switch (s) {
    case BringupStage::None:            return "None";
    case BringupStage::IPDiscovery:     return "IPDiscovery";
    case BringupStage::IHInit:          return "IHInit";
    case BringupStage::GMCInit:         return "GMCInit";
    case BringupStage::PSPInit:         return "PSPInit";
    case BringupStage::PSPLoadSOS:      return "PSPLoadSOS";
    case BringupStage::PSPRingCreate:   return "PSPRingCreate";
    case BringupStage::TMRSetup:        return "TMRSetup";
    case BringupStage::PSPFwLoad:       return "PSPFwLoad";
    case BringupStage::SMUInit:         return "SMUInit";
    case BringupStage::IMUInit:         return "IMUInit";
    case BringupStage::RLCInit:         return "RLCInit";
    case BringupStage::CPInit:          return "CPInit";
    case BringupStage::MESInit:         return "MESInit";
    case BringupStage::GFXInit:         return "GFXInit";
    case BringupStage::SDMAInit:        return "SDMAInit";
    case BringupStage::PM4Test:         return "PM4Test";
    case BringupStage::ComputeDispatch: return "ComputeDispatch";
    }
    return "?";
}

static uint64_t parse_gfx_v2_start_pc(FwId id) {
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

static uint64_t parse_mes_v1_start_pc(FwId id) {
    const FwBlob *blob = fw_get(id);
    if (!blob || !blob->data || blob->size < sizeof(mes_firmware_header_v1_0)) {
        return 0ull;
    }
    mes_firmware_header_v1_0 hdr{};
    memcpy(&hdr, blob->data, sizeof(hdr));
    if (hdr.header.header_version_major != 1u) return 0ull;
    const uint64_t addr =
        (static_cast<uint64_t>(hdr.mes_uc_start_addr_hi) << 32) |
        static_cast<uint64_t>(hdr.mes_uc_start_addr_lo);
    return ((addr & 3ull) == 0ull) ? addr : 0ull;
}

static kern_return_t ensure_gfxhub_gart(BringupContext &ctx) {
    if (ctx.gfxhubReady) return kIOReturnSuccess;
    DeviceContext &dev = *ctx.dev;
    kern_return_t r = gmc_gfxhub_gart_enable(dev, ctx.gmc);
    if (r != kIOReturnSuccess) return r;
    gmc_hdp_flush(dev);
    r = gmc_flush_gpu_tlb(dev, ctx.gmc, ctx.gmc.gfxhub, 0u, 0u);
    if (r != kIOReturnSuccess) return r;
    r = gart_init(dev, ctx.gmc, ctx.gart);
    if (r != kIOReturnSuccess) {
        INIT_LOG("gfxhub: gart_init failed (%#x)", r);
        return r;
    }
    ctx.gfxhubReady = true;
    INIT_LOG("gfxhub: GART live (pt=%#llx)", (unsigned long long)ctx.gmc.gart_pt_bus);
    return kIOReturnSuccess;
}

static void populate_uc_start_addrs(BringupContext &ctx) {
    // Parse CP RS64 entry PCs from gfx_firmware_header_v2_0.
    ctx.cp.uc_start_pfp = parse_gfx_v2_start_pc(FwId::GC_PFP);
    ctx.cp.uc_start_me  = parse_gfx_v2_start_pc(FwId::GC_ME);
    ctx.cp.uc_start_mec = parse_gfx_v2_start_pc(FwId::GC_MEC);

    // Parse MES entry PCs from mes_firmware_header_v1_0 (uni-MES shared by Sched + KIQ).
    const uint64_t uniPc = parse_mes_v1_start_pc(FwId::GC_UNI_MES);
    if (uniPc != 0ull) {
        (void)mes_set_uc_start_addr(ctx.mes, MESPipe::Sched, uniPc);
        (void)mes_set_uc_start_addr(ctx.mes, MESPipe::KIQ, uniPc);
    } else {
        const uint64_t schedPc = parse_mes_v1_start_pc(FwId::GC_MES);
        const uint64_t kiqPc   = parse_mes_v1_start_pc(FwId::GC_MES1);
        if (schedPc != 0ull) (void)mes_set_uc_start_addr(ctx.mes, MESPipe::Sched, schedPc);
        if (kiqPc != 0ull)   (void)mes_set_uc_start_addr(ctx.mes, MESPipe::KIQ, kiqPc);
    }
}

static kern_return_t init_nbif_doorbells(BringupContext &ctx) {
    DeviceContext &dev = *ctx.dev;
    const kern_return_t dr = doorbell_init(dev, dev.doorbell);
    if (dr != kIOReturnSuccess) return dr;

    const kern_return_t nr = nbif_v6_3_1_doorbell_path_init(dev, dev.bar2Phys);
    if (nr != kIOReturnSuccess) {
        INIT_LOG("init_nbif_doorbells: doorbell_path_init returned %#x", nr);
    }
    const uint32_t sdmaOff  = sdma_nbif_doorbell_range_offset(dev.doorbell.index);
    const uint32_t sdmaSize = sdma_nbif_doorbell_range_size(dev.doorbell.index);
    (void)nbif_v6_3_1_sdma_doorbell_range(dev, 0, true,
                                          static_cast<int>(sdmaOff),
                                          static_cast<int>(sdmaSize));
    ctx.doorbellPathReady = (nr == kIOReturnSuccess);
    return kIOReturnSuccess;
}

static rdna4pwr::LadderPowerPlan compute_power_plan(const BringupContext &ctx,
                                                    bool ladderOk) {
    uint32_t cgVal = 1u;
    const bool cgPresent = PE_parse_boot_argn("garnet-gfx-cg", &cgVal, sizeof(cgVal));
    const bool cgAllowed = rdna4pwr::gfx_cg_enabled(cgPresent, cgVal);
    const bool rlcReady  = ctx.rlc.inited && ctx.rlc.bootload_complete;
    const bool sdma1Ready = ctx.dev && ctx.dev->ip.isResolved(IPBlock::SDMA1) &&
                            ctx.sdma.instance_present[1] && ctx.sdma.instance[1].enabled;
    return rdna4pwr::ladder_exit_power_plan(
        ladderOk,
        ctx.smuOnline && ctx.smuFullSetup,
        rlcReady,
        sdma1Ready,
        cgAllowed,
        ctx.idleClamp,
        ctx.idleDpmEnabled);
}

static void apply_cg_and_gfxoff(BringupContext &ctx,
                                const rdna4pwr::LadderPowerPlan &plan) {
    if (!ctx.dev || !ctx.smuOnline || !ctx.smuFullSetup) return;
    DeviceContext &dev = *ctx.dev;
    if (dev.graphicsPowerQuarantined()) {
        ctx.gfxOffAllowed = false;
        ctx.gfxOffStatus  = "quarantined";
        return;
    }

    // Never enable GFX12 CGCG/CGLS unless DisallowGfxOff succeeded at SMUInit;
    // otherwise PMFW autonomous GFXOFF can power-gate GC behind live MMIO.
    if (plan.enableCg) {
        if (ctx.gfxOffBootDisallowed) {
            (void)rlc_set_clock_gating(dev, true, plan.cgIncludeSdma1);
        } else {
            INIT_LOG("power: skipping GFX12 CG because boot DisallowGfxOff did not succeed");
        }
    }

    uint32_t goArg = 1u;
    const bool goPresent = PE_parse_boot_argn("garnet-gfxoff", &goArg, sizeof(goArg));
    const bool goEnabled = rdna4pwr::gfxoff_opt_in(goPresent, goArg);
    const bool gfxoffLegacyBlocked =
        garnet_s5::gfxoff_legacy_path_blocked(ctx.cpLegacyRb, ctx.mesFailed);
    const bool goSafe    = plan.allowGfxOff && ctx.gfxOffBootDisallowed &&
                           ctx.gfxOffSleepObserved && ctx.doorbellPathReady &&
                           sdma_doorbells_proven(dev, ctx.sdma) &&
                           !gfxoffLegacyBlocked &&
                           !dev.graphicsPowerQuarantined();
    if (gfxoffLegacyBlocked) {
        INIT_LOG("power: GFXOFF forbidden on legacy path (cpLegacyRb=%u mesFailed=%u)",
                 ctx.cpLegacyRb ? 1u : 0u, ctx.mesFailed ? 1u : 0u);
    }

    bool armed = false;
    gfx_off_set_activity_hooks(&gfxoff_hw_busy, nullptr, &gfxoff_pre_allow_cb, &ctx);
    (void)gfx_off_boot_init(dev, ctx.smu, goPresent, goArg, &armed, /*allowArm=*/goSafe);
    ctx.gfxOffAllowed = armed;
    if (armed) {
        ctx.gfxOffStatus = "armed";
    } else if (ctx.smu.gfxoff.late_disabled) {
        ctx.gfxOffStatus = "disabled-late-allow";
    } else if (!goEnabled) {
        ctx.gfxOffStatus = "disabled";
    } else if (!goSafe) {
        ctx.gfxOffStatus = "blocked";
    } else {
        ctx.gfxOffStatus = "off";
    }
}

kern_return_t bringup_ip_discovery(BringupContext &ctx) {
    if (!ctx.dev) return kIOReturnBadArgument;
    if (!(ctx.dev->ip.isResolved(IPBlock::MP0) && ctx.dev->ip.isResolved(IPBlock::GC))) {
        return kIOReturnNotReady;
    }
    if (ctx.v030IpDispatchActive) {
        const kern_return_t dr = ip_dispatch_run_early_init(ctx);
        if (dr != kIOReturnSuccess) return dr;
    }
    (void)init_nbif_doorbells(ctx);
    return kIOReturnSuccess;
}

static kern_return_t run_stage(BringupContext &ctx, BringupStage s) {
    if (!ctx.dev) return kIOReturnBadArgument;
    DeviceContext &dev = *ctx.dev;
    INIT_LOG("running stage %u (%s)", static_cast<unsigned>(s), stage_name(s));

    switch (s) {
    case BringupStage::None:
        return kIOReturnSuccess;

    case BringupStage::IPDiscovery:
        return bringup_ip_discovery(ctx);

    case BringupStage::IHInit: {
        (void)init_nbif_doorbells(ctx);
        ctx.ih.enable_cpu_intr = ctx.wantInterrupts;
        return ih_init_full(dev, ctx.ih);
    }

    case BringupStage::GMCInit: {
        if (ctx.v030IpDispatchActive) {
            if (const auto *ops = ctx.v030IpOps.get(garnet::v030::IpBlockKind::kGmc)) {
                return static_cast<kern_return_t>(ops->hwInit(&ctx, 0u));
            }
            return kIOReturnUnsupported;
        }
        return gmc_init(dev, ctx.gmc);
    }

    case BringupStage::PSPInit: {
        if (ctx.adoptProvisioned) {
            ctx.mes.sched_ucode_loaded = true;
            ctx.sdma.microcode_loaded  = true;
            return kIOReturnSuccess;
        }
        const kern_return_t r = psp_init(dev, ctx.psp);
        if (r != kIOReturnSuccess) return r;
        (void)psp_read_runtime_db(dev, ctx.psp, ctx.gmc.real_vram_size);
        return kIOReturnSuccess;
    }

    case BringupStage::PSPLoadSOS: {
        if (ctx.adoptProvisioned) return kIOReturnSuccess;
        // Parse the embedded SOS container so TOC/RL sub-bins and sosFirmware are populated
        // (required by TMRSetup's LOAD_TOC, psp_rl_load, and fallback psp_load_sos).
        const FwBlob *sos = fw_get(FwId::PSP_SOS);
        if (!sos || !sos->data || sos->size == 0u) {
            INIT_LOG("PSPLoadSOS: embedded SOS container missing");
            return kIOReturnNotFound;
        }
        const kern_return_t pr = psp_parse_sos_microcode(ctx.psp, sos->data, sos->size);
        if (pr != kIOReturnSuccess) {
            INIT_LOG("PSPLoadSOS: SOS container parse failed (%#x)", pr);
            return pr;
        }
        if (psp_is_sos_alive(dev)) {
            return psp_adopt_sos_alive(dev, ctx.psp);
        }
        return psp_load_sos_package(dev, ctx.psp);
    }

    case BringupStage::PSPRingCreate: {
        if (ctx.adoptProvisioned) return kIOReturnSuccess;
        const kern_return_t r = psp_ring_create(dev, ctx.psp);
        if (r != kIOReturnSuccess) return r;
        return psp_query_fw_reservation(dev, ctx.psp);
    }

    case BringupStage::TMRSetup: {
        if (ctx.adoptProvisioned) return kIOReturnSuccess;
        kern_return_t r = psp_setup_tmr(dev, ctx.psp);
        if (r != kIOReturnSuccess) return r;
        // Linux psp_hw_start order: tmr_load -> rl_load (REG_LIST) -> asd_initialize.
        r = psp_rl_load(dev, ctx.psp);
        if (r != kIOReturnSuccess) {
            INIT_LOG("TMRSetup: psp_rl_load failed (%#x)", r);
            return r;
        }
        const kern_return_t ar = psp_asd_initialize(dev, ctx.psp);
        if (ar != kIOReturnSuccess) {
            INIT_LOG("TMRSetup: psp_asd_initialize %#x (non-fatal)", ar);
        }
        return kIOReturnSuccess;
    }

    case BringupStage::PSPFwLoad: {
        if (ctx.adoptProvisioned) return kIOReturnSuccess;
        kern_return_t r = fw_loader_prepare(dev, ctx.psp, ctx.fw);
        if (r != kIOReturnSuccess) return r;
        const kern_return_t ar = psp_asd_initialize(dev, ctx.psp);
        if (ar != kIOReturnSuccess) {
            INIT_LOG("PSPFwLoad: psp_asd_initialize %#x (non-fatal)", ar);
        }
        const FirmwareLoader loader = fw_loader_make(ctx.fw);
        r = psp_load_non_psp_fw(dev, ctx.psp, loader);
        if (r != kIOReturnSuccess) return r;
        ctx.imu.microcode_loaded  = ctx.fw.imuPresent;
        ctx.rlc.microcode_loaded  = ctx.fw.rlcPresent;
        ctx.sdma.microcode_loaded = ctx.fw.sdmaPresent;
        populate_uc_start_addrs(ctx);
        return kIOReturnSuccess;
    }

    case BringupStage::SMUInit: {
        uint32_t echo = 0;
        kern_return_t r = smu_test_message(dev, &echo);
        if (r != kIOReturnSuccess) return r;

        uint32_t ver = 0;
        if (smu_get_version(dev, &ver) == kIOReturnSuccess) {
            ctx.smuVersion = ver;
        }
        ctx.smuOnline = true;
        dev.smuOnline = true;
        ctx.gfxOffBootDisallowed = false;
        ctx.gfxOffAllowed        = false;

        if (ctx.smuFullSetup) {
            r = smu_hw_init(dev, ctx.smu, smu_driver_table_mc(dev));
            if (r != kIOReturnSuccess) return r;

            // EnableAllSmuFeatures leaves FEATURE_GFXOFF_BIT active; explicitly
            // disallow GFXOFF before RLC/CP/MES/GFX/SDMA bringup to prevent
            // autonomous GC power-gating mid-MMIO.
            const kern_return_t dr = smu_send_msg(dev, PPSMC::DisallowGfxOff);
            ctx.gfxOffBootDisallowed = (dr == kIOReturnSuccess);
            if (!ctx.gfxOffBootDisallowed) {
                INIT_LOG("SMUInit: DisallowGfxOff failed (%#x) — CG & GFXOFF will stay blocked", dr);
            }
        }
        return kIOReturnSuccess;
    }

    case BringupStage::IMUInit:
        return imu_init_full(dev, ctx.imu);

    case BringupStage::RLCInit: {
        kern_return_t r = rlc_wait_for_autoload_complete(dev, ctx.rlc);
        if (r != kIOReturnSuccess) return r;
        return rlc_init_full(dev, ctx.gmc, ctx.rlc);
    }

    case BringupStage::CPInit: {
        ctx.cp.tmr_pfp_ic  = ctx.psp.tmr_fw_addr_by_type[PSPGfxFwType::RS64_PFP];
        ctx.cp.tmr_pfp_dc  = ctx.psp.tmr_fw_addr_by_type[PSPGfxFwType::RS64_PFP_P0];
        ctx.cp.tmr_me_ic   = ctx.psp.tmr_fw_addr_by_type[PSPGfxFwType::RS64_ME];
        ctx.cp.tmr_me_dc   = ctx.psp.tmr_fw_addr_by_type[PSPGfxFwType::RS64_ME_P0];
        ctx.cp.tmr_mec_ic  = ctx.psp.tmr_fw_addr_by_type[PSPGfxFwType::RS64_MEC];
        ctx.cp.tmr_mec_dc0 = ctx.psp.tmr_fw_addr_by_type[PSPGfxFwType::RS64_MEC_P0];
        ctx.cp.tmr_mec_dc1 = ctx.psp.tmr_fw_addr_by_type[PSPGfxFwType::RS64_MEC_P1];
        (void)doorbell_init(dev, dev.doorbell);
        kern_return_t r = cp_init_full(dev, ctx.gmc, ctx.cp, ctx.cpLegacyRb);
        if (r != kIOReturnSuccess) return r;
        r = ensure_gfxhub_gart(ctx);
        if (r != kIOReturnSuccess) return r;
        if (ctx.wantInterrupts) cp_set_eop_interrupt(dev, true);
        gmc_log_vm_faults(dev, ctx.gmc);
        return kIOReturnSuccess;
    }

    case BringupStage::MESInit: {
        const kern_return_t gr = ensure_gfxhub_gart(ctx);
        if (gr != kIOReturnSuccess) return gr;
        kern_return_t r = kIOReturnUnsupported;
        if (ctx.v030IpDispatchActive) {
            if (const auto *ops = ctx.v030IpOps.get(garnet::v030::IpBlockKind::kMes)) {
                r = static_cast<kern_return_t>(ops->hwInit(&ctx, 0u));
            }
        } else {
            r = mes_init_full(dev, ctx.psp, ctx.gmc, ctx.mes);
        }
        if (r != kIOReturnSuccess) {
            ctx.mesFailed = true;
            if (ctx.mesNonFatal) {
                INIT_LOG("MESInit failed (%#x) — continuing (garnet-mes-nonfatal=1)", r);
                return kIOReturnSuccess;
            }
            return r;
        }
        return kIOReturnSuccess;
    }

    case BringupStage::GFXInit: {
        const kern_return_t gr = ensure_gfxhub_gart(ctx);
        if (gr != kIOReturnSuccess) return gr;
        if (ctx.v030IpDispatchActive) {
            if (const auto *ops = ctx.v030IpOps.get(garnet::v030::IpBlockKind::kGfx)) {
                return static_cast<kern_return_t>(ops->hwInit(&ctx, 0u));
            }
            return kIOReturnUnsupported;
        }
        return gfx_constants_init(dev, ctx.gfx);
    }

    case BringupStage::SDMAInit: {
        const kern_return_t gr = ensure_gfxhub_gart(ctx);
        if (gr != kIOReturnSuccess) return gr;
        kern_return_t r = kIOReturnUnsupported;
        if (ctx.v030IpDispatchActive) {
            if (const auto *ops = ctx.v030IpOps.get(garnet::v030::IpBlockKind::kSdma)) {
                r = static_cast<kern_return_t>(ops->hwInit(&ctx, 0u));
            }
        } else {
            r = sdma_init_full(dev, ctx.psp, ctx.gmc, ctx.sdma);
        }
        if (r != kIOReturnSuccess) return r;
        rdna4_sdmadcc_reset();
        rdna4_sdmadcc_default();
        const kern_return_t cr = sdma_vram_copy_test(dev, ctx.gmc, ctx.sdma.instance[0], &ctx.sdmaCopy);
        ctx.sdmaCopyPassed = (cr == kIOReturnSuccess);
        if (cr != kIOReturnSuccess) return cr;
        const kern_return_t sw = sdma_vram_copy_sweep(dev, ctx.gmc, ctx.sdma.instance[0]);
        if (sw != kIOReturnSuccess) {
            INIT_LOG("SDMAInit: sweep returned %#x (dma_unconfirmed=%u)",
                     sw, ctx.sdma.instance[0].dma_unconfirmed ? 1u : 0u);
            if (ctx.sdma.instance[0].dma_unconfirmed) return sw;
        }
        if (ctx.sdmaQ1TestWant) (void)sdma_q1_self_test(dev, ctx.gmc, ctx.sdma.instance[0], &ctx.sdmaQ1Test);
        if (ctx.sdmaQnTestWant) (void)sdma_qn_self_test(dev, ctx.gmc, ctx.sdma);
        if (ctx.srbmTestWant)   (void)sdma_srbm_self_test(dev, ctx.gmc, ctx.sdma.instance[0], &ctx.srbmTest);
        return kIOReturnSuccess;
    }

    case BringupStage::PM4Test: {
        if (!ctx.cpLegacyRb && !ctx.mesFailed) {
            kern_return_t r = cp_gfx_mqd_init(dev, ctx.cp);
            if (r != kIOReturnSuccess) return r;
            r = cp_map_gfx_kgq_mes(dev, ctx.cp, ctx.mes);
            if (r != kIOReturnSuccess) return r;
            ctx.kgqMapped = true;
        }

        ctx.cpRingTestPassed = (cp_ring_test(dev, ctx.cp, 1000000u) == kIOReturnSuccess);
        uint32_t eopFence = 0;
        ctx.cpEopPassed = (cp_submit_eop_test(dev, ctx.cp, 1000000u, &eopFence) == kIOReturnSuccess);
        ctx.cpWriteDataPassed = (cp_submit_write_data_test(dev, ctx.gmc, ctx.cp, 1000000u) == kIOReturnSuccess);

        if (ctx.wantKcq && !ctx.mesFailed) {
            kern_return_t kr = cp_compute_queue_alloc(dev, ctx.gmc, ctx.kcq, 0u, 0u);
            if (kr == kIOReturnSuccess) kr = cp_compute_mqd_init(dev, ctx.kcq);
            if (kr == kIOReturnSuccess) kr = cp_compute_mqd_publish(dev, ctx.kcq);
            if (kr == kIOReturnSuccess) kr = cp_compute_queue_map_mes(dev, ctx.kcq, ctx.mes);
            if (kr == kIOReturnSuccess) {
                ctx.kcqMapped = true;
                ctx.kcqTestPassed = (cp_compute_queue_test(dev, ctx.kcq, 1000000u) == kIOReturnSuccess);
            }
        }

        if (!ctx.cpEopPassed || !ctx.cpWriteDataPassed) return kIOReturnTimeout;
        return kIOReturnSuccess;
    }

    case BringupStage::ComputeDispatch: {
        const kern_return_t r = compute_dispatch_test(dev, ctx.gmc, ctx.cp, &ctx.computeResult, ctx.hsaAbi);
        ctx.computePassed = (r == kIOReturnSuccess);
        return r;
    }
    }
    return kIOReturnUnsupported;
}

kern_return_t bringup_to(BringupContext &ctx, BringupStage target) {
    if (static_cast<uint32_t>(target) > static_cast<uint32_t>(BringupStage::Max)) {
        target = BringupStage::Max;
    }
    kern_return_t finalRet = kIOReturnSuccess;
    for (uint32_t s = static_cast<uint32_t>(ctx.reached) + 1u;
         s <= static_cast<uint32_t>(target);
         ++s) {
        const BringupStage st = static_cast<BringupStage>(s);
        const kern_return_t ret = run_stage(ctx, st);
        ctx.lastResult = ret;
        if (ret != kIOReturnSuccess) {
            ctx.failedAt = st;
            finalRet = ret;
            INIT_LOG("stage %s failed: %#x", stage_name(st), ret);
            break;
        }
        ctx.reached = st;
    }

    // Apply post-ladder power policy (CG, Low clamp or idle DPM, opt-in GFXOFF).
    if (ctx.dev && ctx.smuOnline && ctx.smuFullSetup) {
        DeviceContext &dev = *ctx.dev;
        const bool ladderOk = (finalRet == kIOReturnSuccess);
        const rdna4pwr::LadderPowerPlan plan = compute_power_plan(ctx, ladderOk);
        apply_cg_and_gfxoff(ctx, plan);
        if (!dev.graphicsPowerQuarantined()) {
            if (plan.forceLowClamp) {
                const kern_return_t lowKr = smu_set_power_state(dev, SMUPowerState::Low);
                if (lowKr != kIOReturnSuccess) {
                    INIT_LOG("power: smu_set_power_state(Low) failed (%#x)", lowKr);
                }
                if (ladderOk) {
                    smu_idle_dpm_start(dev, ctx.smu, /*dpmEnabled=*/false, /*idleClamp=*/true,
                                       &idle_dpm_hw_busy, nullptr, &idle_dpm_kcq_busy, nullptr);
                }
            } else if (plan.startIdleDpm) {
                smu_idle_dpm_start(dev, ctx.smu, /*dpmEnabled=*/true, /*idleClamp=*/false,
                                   &idle_dpm_hw_busy, nullptr, &idle_dpm_kcq_busy, nullptr,
                                   &n1c_umq_activity);
            } else {
                // Always run compute_power_init() even when idle DPM governor is disabled.
                smu_idle_dpm_start(dev, ctx.smu, /*dpmEnabled=*/false, /*idleClamp=*/false,
                                   &idle_dpm_hw_busy, nullptr, &idle_dpm_kcq_busy, nullptr);
            }
        }
    }

    if (finalRet == kIOReturnSuccess) {
        INIT_LOG("reached stage %s", stage_name(ctx.reached));
    }
    return finalRet;
}

void bringup_s3_free_saved_gart(BringupContext &ctx) {
    if (ctx.s3SavedGartPt != nullptr && ctx.s3SavedGartPtSize > 0ull) {
        IOFree(ctx.s3SavedGartPt, static_cast<vm_size_t>(ctx.s3SavedGartPtSize));
    }
    ctx.s3SavedGartPt     = nullptr;
    ctx.s3SavedGartPtSize = 0ull;
}

static kern_return_t s3_save_gart_pt(const DeviceContext &dev, BringupContext &ctx) {
    bringup_s3_free_saved_gart(ctx);
    const uint64_t ptSize = ctx.gmc.gart_pt_size;
    const uint64_t ptOff  = ctx.gmc.gart_pt_vram_offset;
    if (ptSize == 0ull || (ptSize & 7ull) != 0ull || !bar0_range_ok(dev, ptOff, ptSize)) {
        return kIOReturnSuccess;
    }
    auto *buf = static_cast<uint8_t *>(IOMalloc(static_cast<vm_size_t>(ptSize)));
    if (!buf) {
        INIT_LOG("s3_save_gart_pt: IOMalloc(%llu) failed", (unsigned long long)ptSize);
        return kIOReturnNoMemory;
    }
    auto *dst = reinterpret_cast<uint64_t *>(buf);
    const uint64_t count = ptSize / 8ull;
    for (uint64_t i = 0; i < count; ++i) {
        dst[i] = RBAR0_64(dev, ptOff + i * 8ull);
    }
    ctx.s3SavedGartPt     = buf;
    ctx.s3SavedGartPtSize = ptSize;
    INIT_LOG("s3: saved %llu KiB GART PT (%llu PTEs)",
             (unsigned long long)(ptSize >> 10), (unsigned long long)count);
    return kIOReturnSuccess;
}

static kern_return_t s3_restore_gart_pt(const DeviceContext &dev, BringupContext &ctx) {
    if (!ctx.s3SavedGartPt || ctx.s3SavedGartPtSize == 0ull) {
        return kIOReturnSuccess;
    }
    const uint64_t ptOff  = ctx.gmc.gart_pt_vram_offset;
    const uint64_t ptSize = ctx.s3SavedGartPtSize;
    if (ptSize > ctx.gmc.gart_pt_size || !bar0_range_ok(dev, ptOff, ptSize)) {
        INIT_LOG("s3_restore_gart_pt: VRAM bounds mismatch (saved=%llu cur=%llu)",
                 (unsigned long long)ptSize, (unsigned long long)ctx.gmc.gart_pt_size);
        return kIOReturnBadArgument;
    }
    const auto *src = reinterpret_cast<const uint64_t *>(ctx.s3SavedGartPt);
    const uint64_t count = ptSize / 8ull;
    for (uint64_t i = 0; i < count; ++i) {
        WBAR0_64_WC(dev, ptOff + i * 8ull, src[i]);
    }
    if (ctx.gmc.mem_scratch_bus != 0ull &&
        bar0_range_ok(dev, ctx.gmc.mem_scratch_vram_offset, kGMCScratchBytes)) {
        bar0_memset_vram(dev, ctx.gmc.mem_scratch_vram_offset, 0u, kGMCScratchBytes);
    }
    storeFence();
    (void)gmc_hdp_flush(dev);
    INIT_LOG("s3: restored %llu KiB GART PT (%llu PTEs)",
             (unsigned long long)(ptSize >> 10), (unsigned long long)count);
    bringup_s3_free_saved_gart(ctx);
    return kIOReturnSuccess;
}

kern_return_t bringup_hw_suspend(BringupContext &ctx, bool sendPrepareUnload,
                                 bool saveGartPt, bool bestEffort,
                                 bool smuFaulted, bool gpuHung) {
    if (!ctx.dev) return kIOReturnNotReady;
    if (ctx.hwSuspended) return kIOReturnSuccess;
    if (garnet_s5::bringup_hw_suspend_fail_closed(gpuHung, bestEffort)) {
        INIT_LOG("hw_suspend: GPU HUNG latched with bestEffort=false — failing closed");
        return kIOReturnAborted;
    }
    const bool skipWaits = garnet_s5::bringup_hw_suspend_skip_waits(gpuHung, bestEffort);
    DeviceContext &dev = *ctx.dev;

    // 1. Stop idle DPM, unclamp GFXCLK, and tear down GFXOFF (including its workloop timer).
    //    Do NOT gate on dev.graphicsPowerQuarantined(): WillSleep/Shutdown power events set
    //    that flag right before hw_suspend to fence user submits while MP1 is still live.
    smu_idle_dpm_stop(/*unclampGfxclk=*/!smuFaulted && !gpuHung);
    if (dev.smuOnline && !smuFaulted && !gpuHung) {
        (void)smu_teardown_unclamp_gfxclk(dev, ctx.smu);
    }
    const kern_return_t goTeardownKr = gfx_off_teardown(dev, ctx.smu);
    ctx.gfxOffAllowed = false;

    // 2. Quiesce VCN before tearing down MMHUB/GC/SMU.
    const kern_return_t vkr = vcn5::quiesce(ctx, /*forceRecovering=*/skipWaits);
    if (vkr != kIOReturnSuccess) {
        INIT_LOG("hw_suspend: vcn5::quiesce failed (%#x)%s", vkr,
                 bestEffort ? " (continuing best-effort)" : "");
        if (!bestEffort) return vkr;
    }

    // 3-6. Gate all GC-domain MMIO teardown (RLC CG, SDMA, MES, CP) fail-closed on
    //      verified awake GC after gfx_off_teardown(), while using teardownOwnsGfxOff=true
    //      so WillSleep/Shutdown runtime quarantine does not block MES unmap/halt.
    const bool gcAwakeForTeardown = rdna4gfxoff::gc_teardown_mmio_allowed(
        smuFaulted && !skipWaits, goTeardownKr == kIOReturnSuccess, dev.gfxoffHwAwakeForTeardown());
    if (!gcAwakeForTeardown) {
        INIT_LOG("hw_suspend: skipping GC MMIO teardown (smuFaulted=%u goTd=%#x awake=%u hung=%u)%s",
                 smuFaulted ? 1u : 0u, static_cast<unsigned>(goTeardownKr),
                 dev.gfxoffHwAwakeForTeardown() ? 1u : 0u, gpuHung ? 1u : 0u,
                 bestEffort ? " (continuing best-effort)" : "");
        if (!bestEffort) return kIOReturnNotReady;
    } else if (skipWaits) {
        // Hung GPU best-effort S5 fast-halt: skip all blocking SDMA/MES/KIQ/CP idle waits
        // and perform immediate register halts only before warm-restart Mode-1 reset.
        INIT_LOG("hw_suspend: GPU HUNG latched — running immediate best-effort halts without ring waits");
        for (uint32_t i = 0; i < kSDMAInstanceCount; ++i) {
            if (!ctx.sdma.instance[i].inited) continue;
            (void)sdma_gfx_stop_instance(dev, ctx.sdma.instance[i].instance);
            (void)sdma_engine_halt(dev, ctx.sdma.instance[i].instance, true);
            ctx.sdma.instance[i].enabled = false;
        }
        ctx.kcqMapped  = false;
        ctx.kcq.mapped = false;
        ctx.kgqMapped  = false;
        ctx.cp.kgq_mapped = false;
        if (ctx.mes.pipe[0].enabled || ctx.mes.pipe[1].enabled) {
            (void)mes_enable(dev, ctx.mes, false, /*teardownOwnsGfxOff=*/true);
        }
        if (ctx.cp.inited) {
            cp_set_eop_interrupt(dev, false);
            const bool mesStillActive = ctx.mes.pipe[0].enabled || ctx.mes.pipe[1].enabled;
            (void)cp_enable(dev, false, mesStillActive, /*waitIdle=*/false);
            (void)cp_compute_enable(dev, false);
        }
    } else {
        // 3. Disable GFX12 clock gating before halting SDMA/CP/MES.
        if (ctx.rlc.inited) {
            (void)rlc_set_clock_gating(dev, false, dev.ip.isResolved(IPBlock::SDMA1),
                                       /*callerOwnsGfxOff=*/true);
        }

        // 4. Quiesce SDMA instances (preserve VRAM/GART backing; continue-on-error in S5 best-effort mode).
        for (uint32_t i = 0; i < kSDMAInstanceCount; ++i) {
            if (!ctx.sdma.instance[i].inited) continue;
            const kern_return_t qr = sdma_quiesce_for_teardown(dev, ctx.sdma.instance[i]);
            if (qr != kIOReturnSuccess) {
                INIT_LOG("hw_suspend: SDMA%u quiesce failed (%#x)%s", i, qr,
                         bestEffort ? " (continuing best-effort)" : "");
                if (!bestEffort) return qr;
            }
        }

        // 5. Unmap kernel compute/graphics queues and uni-MES scheduler queue cleanly.
        if (ctx.kcqMapped && ctx.mes.pipe[0].enabled) {
            (void)mes_remove_hw_queue(dev, ctx.mes, kMESQueueType_COMPUTE,
                                      ctx.kcq.pipe, ctx.kcq.queue, ctx.kcq.doorbell_index,
                                      /*teardownOwnsGfxOff=*/true);
            ctx.kcqMapped  = false;
            ctx.kcq.mapped = false;
        }
        if (ctx.kgqMapped && ctx.mes.pipe[0].enabled) {
            (void)mes_remove_hw_queue(dev, ctx.mes, kMESQueueType_GFX, 0u, 0u, ctx.cp.doorbell_index,
                                      /*teardownOwnsGfxOff=*/true);
            ctx.kgqMapped     = false;
            ctx.cp.kgq_mapped = false;
        }
        if (ctx.mes.pipe[0].enabled && ctx.mes.pipe[1].enabled) {
            (void)mes_unmap_sched_queue(dev, ctx.mes, /*teardownOwnsGfxOff=*/true);
        }

        // 6. Halt MES before halting CP/MEC: an active MES microcontroller holds CP_STAT
        //    bit 31 (0x80000000) high, which otherwise stalls cp_enable(dev, false) for its
        //    full 1.0 s timeout on every S3/S5 teardown.
        if (ctx.mes.pipe[0].enabled || ctx.mes.pipe[1].enabled) {
            (void)mes_enable(dev, ctx.mes, false, /*teardownOwnsGfxOff=*/true);
        }
        if (ctx.cp.inited) {
            cp_set_eop_interrupt(dev, false);
            const bool mesStillActive = ctx.mes.pipe[0].enabled || ctx.mes.pipe[1].enabled;
            (void)cp_enable(dev, false, mesStillActive);
            (void)cp_compute_enable(dev, false);
        }
    }
    if (ctx.ih.inited) {
        ih_fini(dev, ctx.ih);
    }
    if (ctx.psp.ringCreated) {
        if (skipWaits) {
            ctx.psp.taSessions.invalidate_all_after_reset();
            ctx.psp.ringCreated  = false;
            ctx.psp.fenceCounter = 0u;
        } else {
            (void)psp_ta_unload_all(dev, ctx.psp);
            (void)psp_ring_destroy(dev, ctx.psp);
        }
    }

    // 7. Save VRAM-resident GART page table to host RAM across S3 power-off (skipped on S5).
    if (saveGartPt) {
        const kern_return_t saveKr = s3_save_gart_pt(dev, ctx);
        if (saveKr != kIOReturnSuccess && !bestEffort) {
            return saveKr;
        }
    }

    // 8. Notify MP1 before S3/S5 entry only when GC teardown ran and SMU is online
    //    and healthy; skipped on Runtime PM BACO, pre-existing SMU/GPU-HUNG faults,
    //    or when GC MMIO teardown was skipped (gcAwakeForTeardown == false).
    const bool sendPrepare = garnet_s5::s5_should_send_prepare_mp1_for_unload(
        sendPrepareUnload, gcAwakeForTeardown, dev.smuOnline, smuFaulted, gpuHung);
    if (sendPrepare) {
        const kern_return_t sr = smu_prepare_mp1_for_unload(dev);
        if (sr != kIOReturnSuccess) {
            INIT_LOG("hw_suspend: smu_prepare_mp1_for_unload failed (%#x)%s", sr,
                     bestEffort ? " (continuing best-effort)" : "");
            if (!bestEffort) return sr;
        }
    } else if (sendPrepareUnload && !gcAwakeForTeardown) {
        INIT_LOG("hw_suspend: skipping smu_prepare_mp1_for_unload because GC teardown did not run");
    }

    // 9. Reset hardware-liveness flags while preserving CPU/VRAM arenas.
    ctx.smuOnline                = false;
    dev.smuOnline                = false;
    ctx.doorbellPathReady        = false;
    ctx.gfxhubReady              = false;
    ctx.gmc.mmhub.gart_enabled   = false;
    ctx.gmc.gfxhub.gart_enabled  = false;
    ctx.psp.sosAlive             = false;
    ctx.psp.tmrSetUp             = false;
    ctx.psp.ringCreated          = false;
    ctx.psp.fenceCounter         = 0u;
    ctx.psp.taSessions.invalidate_all_after_reset();
    ctx.psp.asd.loaded           = false;
    ctx.psp.asd.session_id       = psp_ta::kInvalidTaSessionId;
    ctx.rlc.bootload_complete    = false;
    ctx.rlc.csb_populated        = false;
    ctx.rlc.csib_programmed      = false;
    ctx.rlc.srm_enabled          = false;
    ctx.mes.sched_ucode_loaded   = false;
    ctx.mes.kiq_ucode_loaded     = false;
    ctx.sdma.microcode_loaded    = false;
    ctx.gfxOffBootDisallowed     = false;
    ctx.gfxOffAllowed            = false;
    ctx.hwSuspended              = true;
    ctx.reached                  = BringupStage::None;
    return kIOReturnSuccess;
}

static void reset_ring_pointers_for_resume(BringupContext &ctx) {
    ctx.ih.rptr = 0u;
    if (ctx.ih.ring_mem.cpu && ctx.ih.ring_mem.size > 0ull) {
        memset(ctx.ih.ring_mem.cpu, 0, static_cast<size_t>(ctx.ih.ring_mem.size));
    }
    if (ctx.ih.wptr_shadow_cpu) {
        __atomic_store_n(ctx.ih.wptr_shadow_cpu, 0u, __ATOMIC_RELEASE);
    }
    bool flushedVram = false;
    for (uint32_t i = 0; i < kSDMAInstanceCount; ++i) {
        ctx.sdma.instance[i].wptr                 = 0ull;
        ctx.sdma.instance[i].enabled              = false;
        ctx.sdma.instance[i].doorbell_test_passed = false;
        ctx.sdma.instance[i].unresolved_fence     = false;
        ctx.sdma.instance[i].dma_unconfirmed      = false;
        if (ctx.sdma.instance[i].wb_cpu) {
            memset(ctx.sdma.instance[i].wb_cpu, 0, kSDMAWBPageBytes);
        }
        if (ctx.dev && ctx.sdma.instance[i].ring_vram.size != 0ull &&
            bar0_range_ok(*ctx.dev, ctx.sdma.instance[i].ring_vram_off, ctx.sdma.instance[i].ring_vram.size)) {
            bar0_memset_vram(*ctx.dev, ctx.sdma.instance[i].ring_vram_off, 0u,
                             ctx.sdma.instance[i].ring_vram.size);
            flushedVram = true;
        }
    }
    ctx.cp.wptr          = 0ull;
    ctx.cp.fence_counter = 0u;
    ctx.cp.kgq_mapped    = false;
    if (ctx.cp.ring_cpu && ctx.cp.ring_size_dwords > 0u) {
        auto *rp = static_cast<uint32_t *>(ctx.cp.ring_cpu);
        for (uint32_t i = 0u; i < ctx.cp.ring_size_dwords; ++i) rp[i] = cp_p3_nop1();
    }
    if (ctx.cp.wb_cpu)   memset(ctx.cp.wb_cpu, 0, kCPWBPageBytes);
    if (ctx.cp.rptr_cpu) *ctx.cp.rptr_cpu = 0u;

    ctx.kcq.wptr          = 0ull;
    ctx.kcq.fence_counter = 0u;
    ctx.kcq.mapped        = false;
    if (ctx.kcq.ring_cpu && ctx.kcq.ring_size_dwords > 0u) {
        auto *rp = static_cast<uint32_t *>(ctx.kcq.ring_cpu);
        for (uint32_t i = 0u; i < ctx.kcq.ring_size_dwords; ++i) rp[i] = cp_p3_nop1();
    }
    if (ctx.kcq.wb_cpu)      memset(ctx.kcq.wb_cpu, 0, kCPWBPageBytes);
    if (ctx.kcq.eop_mem.cpu && ctx.kcq.eop_mem.size > 0ull) {
        memset(ctx.kcq.eop_mem.cpu, 0, static_cast<size_t>(ctx.kcq.eop_mem.size));
    }
    if (ctx.kcq.rptr_cpu) *ctx.kcq.rptr_cpu = 0u;

    for (uint32_t p = 0; p < kMaxMESPipes; ++p) {
        MESInstance &mp = ctx.mes.pipe[p];
        mp.sw_wptr = 0ull;
        mp.enabled = false;
        if (mp.wb_cpu) memset(mp.wb_cpu, 0, kASPageSize);
        if (mp.ring_mem.cpu && mp.ring_mem.size > 0ull) {
            memset(mp.ring_mem.cpu, 0, static_cast<size_t>(mp.ring_mem.size));
        }
        if (mp.eop_mem.cpu && mp.eop_mem.size > 0ull) {
            memset(mp.eop_mem.cpu, 0, static_cast<size_t>(mp.eop_mem.size));
        }
        if (mp.cmd_mem.cpu && mp.cmd_mem.size > 0ull) {
            memset(mp.cmd_mem.cpu, 0, static_cast<size_t>(mp.cmd_mem.size));
        }
        if (mp.sch_ctx_mem.cpu && mp.sch_ctx_mem.size > 0ull) {
            memset(mp.sch_ctx_mem.cpu, 0, static_cast<size_t>(mp.sch_ctx_mem.size));
        }
        if (mp.status_fence_mem.cpu && mp.status_fence_mem.size > 0ull) {
            memset(mp.status_fence_mem.cpu, 0, static_cast<size_t>(mp.status_fence_mem.size));
        }
        if (ctx.dev && mp.resource_1_vram.size != 0ull &&
            mp.resource_1_vram.gpu_va >= ctx.gmc.vram_start) {
            const uint64_t r1Off = mp.resource_1_vram.gpu_va - ctx.gmc.vram_start;
            if (bar0_range_ok(*ctx.dev, r1Off, mp.resource_1_vram.size)) {
                bar0_memset_vram(*ctx.dev, r1Off, 0u, mp.resource_1_vram.size);
                flushedVram = true;
            }
        }
    }
    sysmem_wmb();
    if (flushedVram && ctx.dev) {
        storeFence();
        (void)gmc_hdp_flush(*ctx.dev);
    }
    ctx.rlc.csb_populated   = false;
    ctx.rlc.csib_programmed = false;
    ctx.psp.fenceCounter    = 0u;
    ctx.psp.ringCreated     = false;
    ctx.psp.ringUnconfirmed = false;
    ctx.psp.taSessions.invalidate_all_after_reset();
    ctx.psp.asd.loaded           = false;
    ctx.psp.asd.session_id       = psp_ta::kInvalidTaSessionId;
    ctx.kgqMapped           = false;
    ctx.kcqMapped           = false;
}

kern_return_t bringup_hw_resume(BringupContext &ctx, BringupStage target, bool skipPspStages) {
    if (!ctx.dev) return kIOReturnNotReady;
    DeviceContext &dev = *ctx.dev;

    if (!pcie_link_probe_alive(dev)) {
        INIT_LOG("hw_resume: PCIe link-loss re-probe failed; refusing resume");
        return kIOReturnNotAttached;
    }

    gfx_off_s3_reset(dev, ctx.smu);
    reset_ring_pointers_for_resume(ctx);
    (void)init_nbif_doorbells(ctx);
    if (garnet_s5::gfxoff_legacy_path_blocked(ctx.cpLegacyRb, ctx.mesFailed)) {
        ctx.gfxOffAllowed = false;
        INIT_LOG("hw_resume: GFXOFF forbidden on legacy path (cpLegacyRb=%u mesFailed=%u)",
                 ctx.cpLegacyRb ? 1u : 0u, ctx.mesFailed ? 1u : 0u);
    }

    // 1. Re-enable IH ring over preserved SysMem.
    if (ctx.ih.inited) {
        ctx.ih.enable_cpu_intr = ctx.wantInterrupts;
        (void)ih_toggle(dev, ctx.ih, false);
        kern_return_t r = ih_enable_ring(dev, ctx.ih);
        if (r != kIOReturnSuccess) return r;
        (void)ih_program_msi_storm(dev, ctx.ih);
        r = ih_toggle(dev, ctx.ih, true);
        if (r != kIOReturnSuccess) return r;
    }

    // 2. Restore saved GART PTEs into VRAM BEFORE re-enabling MMHUB GART.
    if (ctx.gmc.gart_pt_bus != 0ull) {
        kern_return_t r = s3_restore_gart_pt(dev, ctx);
        if (r != kIOReturnSuccess) return r;
        r = gmc_mmhub_gart_enable(dev, ctx.gmc);
        if (r != kIOReturnSuccess) return r;
        (void)gmc_set_fault_enable_default(dev, ctx.gmc.mmhub, true);
        (void)gmc_hdp_flush(dev);
        r = gmc_flush_gpu_tlb(dev, ctx.gmc, ctx.gmc.mmhub, 0u, 0u);
        if (r != kIOReturnSuccess) return r;
    }

    // 3. Reload PSP SOS/TMR/IP firmware when SOS did not survive sleep/BACO.
    if (!skipPspStages && static_cast<uint32_t>(target) >= static_cast<uint32_t>(BringupStage::PSPFwLoad)) {
        if (ctx.psp.sos.start_addr == nullptr) {
            const FwBlob *sos = fw_get(FwId::PSP_SOS);
            if (!sos || !sos->data || sos->size == 0u) {
                INIT_LOG("hw_resume: embedded SOS container missing");
                return kIOReturnNotFound;
            }
            const kern_return_t pr = psp_parse_sos_microcode(ctx.psp, sos->data, sos->size);
            if (pr != kIOReturnSuccess) {
                INIT_LOG("hw_resume: SOS container parse failed (%#x)", pr);
                return pr;
            }
        }
        kern_return_t r = psp_is_sos_alive(dev)
            ? psp_adopt_sos_alive(dev, ctx.psp)
            : psp_load_sos_package(dev, ctx.psp);
        if (r != kIOReturnSuccess) return r;
        r = psp_ring_create(dev, ctx.psp);
        if (r != kIOReturnSuccess) return r;
        (void)psp_query_fw_reservation(dev, ctx.psp);
        r = psp_setup_tmr(dev, ctx.psp);
        if (r != kIOReturnSuccess) return r;
        r = psp_rl_load(dev, ctx.psp);
        if (r != kIOReturnSuccess) {
            INIT_LOG("hw_resume: psp_rl_load failed (%#x)", r);
            return r;
        }
        const kern_return_t ar = psp_asd_initialize(dev, ctx.psp);
        if (ar != kIOReturnSuccess) {
            INIT_LOG("hw_resume: psp_asd_initialize %#x (non-fatal)", ar);
        }
        r = fw_loader_prepare(dev, ctx.psp, ctx.fw);
        if (r != kIOReturnSuccess) return r;
        const kern_return_t asdResume = psp_asd_initialize(dev, ctx.psp);
        if (asdResume != kIOReturnSuccess) {
            INIT_LOG("hw_resume: post-fw_loader psp_asd_initialize %#x (non-fatal)", asdResume);
        }
        const FirmwareLoader loader = fw_loader_make(ctx.fw);
        r = psp_load_non_psp_fw(dev, ctx.psp, loader);
        if (r != kIOReturnSuccess) return r;
        ctx.imu.microcode_loaded  = ctx.fw.imuPresent;
        ctx.rlc.microcode_loaded  = ctx.fw.rlcPresent;
        ctx.sdma.microcode_loaded = ctx.fw.sdmaPresent;
    } else {
        ctx.imu.microcode_loaded  = ctx.fw.imuPresent;
        ctx.rlc.microcode_loaded  = ctx.fw.rlcPresent;
        ctx.sdma.microcode_loaded = ctx.fw.sdmaPresent;
    }
    populate_uc_start_addrs(ctx);

    // 4. Re-run SMU, IMU, RLC, CP+GFXHUB, MES, GFX, SDMA, and queue remapping.
    if (static_cast<uint32_t>(target) >= static_cast<uint32_t>(BringupStage::SMUInit)) {
        const kern_return_t r = run_stage(ctx, BringupStage::SMUInit);
        if (r != kIOReturnSuccess) return r;
    }
    if (!skipPspStages && static_cast<uint32_t>(target) >= static_cast<uint32_t>(BringupStage::IMUInit)) {
        const kern_return_t r = run_stage(ctx, BringupStage::IMUInit);
        if (r != kIOReturnSuccess) return r;
    }
    if (static_cast<uint32_t>(target) >= static_cast<uint32_t>(BringupStage::RLCInit)) {
        const kern_return_t r = run_stage(ctx, BringupStage::RLCInit);
        if (r != kIOReturnSuccess) return r;
    }
    if (static_cast<uint32_t>(target) >= static_cast<uint32_t>(BringupStage::CPInit)) {
        ctx.gfxhubReady = false;
        const kern_return_t r = run_stage(ctx, BringupStage::CPInit);
        if (r != kIOReturnSuccess) return r;
        (void)gmc_set_fault_enable_default(dev, ctx.gmc.gfxhub, true);
    }
    if (static_cast<uint32_t>(target) >= static_cast<uint32_t>(BringupStage::MESInit)) {
        const kern_return_t r = run_stage(ctx, BringupStage::MESInit);
        if (r != kIOReturnSuccess) return r;
    }
    if (static_cast<uint32_t>(target) >= static_cast<uint32_t>(BringupStage::GFXInit)) {
        const kern_return_t r = run_stage(ctx, BringupStage::GFXInit);
        if (r != kIOReturnSuccess) return r;
    }
    if (static_cast<uint32_t>(target) >= static_cast<uint32_t>(BringupStage::SDMAInit)) {
        const kern_return_t gr = ensure_gfxhub_gart(ctx);
        if (gr != kIOReturnSuccess) return gr;
        const kern_return_t r = sdma_init_full(dev, ctx.psp, ctx.gmc, ctx.sdma);
        if (r != kIOReturnSuccess) return r;
        rdna4_sdmadcc_reset();
        rdna4_sdmadcc_default();
    }
    if (static_cast<uint32_t>(target) >= static_cast<uint32_t>(BringupStage::PM4Test)) {
        if (!ctx.cpLegacyRb && !ctx.mesFailed) {
            kern_return_t r = cp_gfx_mqd_init(dev, ctx.cp);
            if (r == kIOReturnSuccess) r = cp_map_gfx_kgq_mes(dev, ctx.cp, ctx.mes);
            if (r != kIOReturnSuccess) return r;
            ctx.kgqMapped = true;
        }
        const kern_return_t rt = cp_ring_test(dev, ctx.cp, 1000000u);
        ctx.cpRingTestPassed = (rt == kIOReturnSuccess);
        if (rt != kIOReturnSuccess) {
            INIT_LOG("hw_resume: cp_ring_test failed (%#x)", rt);
            return rt;
        }
        uint32_t eopFence = 0u;
        const kern_return_t et = cp_submit_eop_test(dev, ctx.cp, 1000000u, &eopFence);
        ctx.cpEopPassed = (et == kIOReturnSuccess);
        if (et != kIOReturnSuccess) {
            INIT_LOG("hw_resume: cp_submit_eop_test failed (%#x)", et);
            return et;
        }
        if (ctx.gmc.vram_alloc.is_inited() && ctx.gmc.vram_alloc.bytes_free() >= 16384ull) {
            const kern_return_t wt = cp_submit_write_data_test(dev, ctx.gmc, ctx.cp, 1000000u);
            ctx.cpWriteDataPassed = (wt == kIOReturnSuccess);
            if (wt != kIOReturnSuccess) {
                INIT_LOG("hw_resume: cp_submit_write_data_test failed (%#x)", wt);
                return wt;
            }
        }
        if (static_cast<uint32_t>(target) >= static_cast<uint32_t>(BringupStage::ComputeDispatch) &&
            ctx.gmc.vram_alloc.is_inited() && ctx.gmc.vram_alloc.bytes_free() >= 65536ull) {
            const kern_return_t ct = compute_dispatch_test(dev, ctx.gmc, ctx.cp, &ctx.computeResult, ctx.hsaAbi);
            ctx.computePassed = (ct == kIOReturnSuccess);
            if (ct != kIOReturnSuccess) {
                INIT_LOG("hw_resume: pre-CG compute_dispatch_test (IB+EOP) failed (%#x)", ct);
                return ct;
            }
        }
        if (ctx.kcq.inited && !ctx.mesFailed) {
            kern_return_t r = cp_compute_mqd_init(dev, ctx.kcq);
            if (r == kIOReturnSuccess) r = cp_compute_mqd_publish(dev, ctx.kcq);
            if (r == kIOReturnSuccess) r = cp_compute_queue_map_mes(dev, ctx.kcq, ctx.mes);
            if (r != kIOReturnSuccess) return r;
            ctx.kcqMapped = true;
            const kern_return_t kt = cp_compute_queue_test(dev, ctx.kcq, 1000000u);
            ctx.kcqTestPassed = (kt == kIOReturnSuccess);
            if (kt != kIOReturnSuccess) {
                INIT_LOG("hw_resume: cp_compute_queue_test failed (%#x)", kt);
                return kt;
            }
        }
        INIT_LOG("hw_resume: pre-CG KGQ (ring+eop+wd+ib) & KCQ verify OK (wptr=%#llx)",
                 (unsigned long long)ctx.cp.wptr);
    }

    // 5. Re-apply post-ladder power policy after all engines are verified live.
    if (ctx.smuOnline && ctx.smuFullSetup) {
        const rdna4pwr::LadderPowerPlan plan = compute_power_plan(ctx, /*ladderOk=*/true);
        apply_cg_and_gfxoff(ctx, plan);
        if (!dev.graphicsPowerQuarantined()) {
            if (plan.forceLowClamp) {
                const kern_return_t lowKr = smu_set_power_state(dev, SMUPowerState::Low);
                if (lowKr != kIOReturnSuccess) {
                    INIT_LOG("hw_resume: smu_set_power_state(Low) failed (%#x)", lowKr);
                }
                smu_idle_dpm_start(dev, ctx.smu, /*dpmEnabled=*/false, /*idleClamp=*/true,
                                   &idle_dpm_hw_busy, nullptr, &idle_dpm_kcq_busy, nullptr);
            } else if (plan.startIdleDpm) {
                smu_idle_dpm_start(dev, ctx.smu, /*dpmEnabled=*/true, /*idleClamp=*/false,
                                   &idle_dpm_hw_busy, nullptr, &idle_dpm_kcq_busy, nullptr,
                                   &n1c_umq_activity);
            } else {
                // Always run compute_power_init() even when idle DPM governor is disabled.
                smu_idle_dpm_start(dev, ctx.smu, /*dpmEnabled=*/false, /*idleClamp=*/false,
                                   &idle_dpm_hw_busy, nullptr, &idle_dpm_kcq_busy, nullptr);
            }
        }
        // Verify KGQ EOP + IB still retires cleanly AFTER RLC clock gating is enabled.
        if (static_cast<uint32_t>(target) >= static_cast<uint32_t>(BringupStage::PM4Test) &&
            plan.enableCg && ctx.gfxOffBootDisallowed && !dev.graphicsPowerQuarantined()) {
            uint32_t postCgFence = 0u;
            const kern_return_t pet = cp_submit_eop_test(dev, ctx.cp, 1000000u, &postCgFence);
            if (pet != kIOReturnSuccess) {
                INIT_LOG("hw_resume: post-CG cp_submit_eop_test FAILED (%#x)", pet);
                return pet;
            }
            if (static_cast<uint32_t>(target) >= static_cast<uint32_t>(BringupStage::ComputeDispatch) &&
                ctx.gmc.vram_alloc.is_inited() && ctx.gmc.vram_alloc.bytes_free() >= 65536ull) {
                const kern_return_t pct = compute_dispatch_test(dev, ctx.gmc, ctx.cp, &ctx.computeResult, ctx.hsaAbi);
                if (pct != kIOReturnSuccess) {
                    INIT_LOG("hw_resume: post-CG compute_dispatch_test (IB+EOP) FAILED (%#x)", pct);
                    return pct;
                }
            }
            INIT_LOG("hw_resume: post-CG KGQ (eop+ib) verify OK (wptr=%#llx)",
                     (unsigned long long)ctx.cp.wptr);
        }
    }

    ctx.hwSuspended = false;
    ctx.reached     = target;
    return kIOReturnSuccess;
}

kern_return_t bringup_teardown(BringupContext &ctx) {
    if (!ctx.dev) return kIOReturnSuccess;

    // 1. Quiesce live hardware first; fail closed if any engine refuses to stop.
    const kern_return_t suspendRc = bringup_hw_suspend(ctx, /*sendPrepareUnload=*/false);
    if (suspendRc != kIOReturnSuccess) {
        INIT_LOG("teardown: hw_suspend failed (%#x) — retaining DMA allocations", suspendRc);
        return suspendRc;
    }

    // 2. Release CPU & VRAM allocations in reverse dependency order.
    bringup_s3_free_saved_gart(ctx);
    for (uint32_t i = 0; i < kSDMAInstanceCount; ++i) {
        sdma_release_storage(ctx.gmc, ctx.sdma.instance[i]);
    }
    cp_compute_queue_release(ctx.gmc, ctx.kcq);
    cp_release_storage(ctx.cp);
    mes_release_storage(ctx.gmc, ctx.mes);
    ih_release(ctx.ih);
    psp_release(ctx.psp);
    ctx.gart = GARTContext{};
    gmc_release_resources(ctx.gmc);

    ctx.hwSuspended = false;
    ctx.reached     = BringupStage::None;
    return kIOReturnSuccess;
}

} // namespace amdgpu
