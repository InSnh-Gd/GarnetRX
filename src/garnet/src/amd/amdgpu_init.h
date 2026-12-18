// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/amdgpu_init.h) and adapted for Garnet IOKit kernel bringup,
// non-destructive S3/RunPM hardware suspend/resume, and fail-closed teardown.

#pragma once

#include <stdint.h>

#include "amdgpu_cp.h"
#include "amdgpu_discovery.h"
#include "amdgpu_doorbell.h"
#include "amdgpu_gart.h"
#include "amdgpu_gfx.h"
#include "amdgpu_gmc.h"
#include "amdgpu_ih.h"
#include "amdgpu_imu.h"
#include "amdgpu_mes.h"
#include "amdgpu_psp.h"
#include "amdgpu_rlc.h"
#include "amdgpu_sdma.h"
#include "amdgpu_smu.h"
#include "compute_test.h"
#include "fw_loader.h"
#include "garnet_vcn_device.h"
#include "../../v030/garnet_ip_dispatch_pure.h"

namespace amdgpu {

enum class BringupStage : uint32_t {
    None            = 0,
    IPDiscovery     = 1,
    IHInit          = 2,
    GMCInit         = 3,
    PSPInit         = 4,
    PSPLoadSOS      = 5,
    PSPRingCreate   = 6,
    TMRSetup        = 7,
    PSPFwLoad       = 8,
    SMUInit         = 9,
    IMUInit         = 10,
    RLCInit         = 11,
    CPInit          = 12,
    MESInit         = 13,
    GFXInit         = 14,
    SDMAInit        = 15,
    PM4Test         = 16,
    ComputeDispatch = 17,
    Max             = ComputeDispatch,
};

struct PDB0SelfTest {
    bool     ran          = false;
    bool     alias_ok     = false;
    bool     identity_ok  = false;
    bool     gart_ok      = false;
    bool     reverted     = false;
    uint32_t regs[7]      = {};
    uint64_t alias_addr   = 0;
    uint32_t alias_bad    = 0;
    uint32_t identity_bad = 0;
    uint32_t gart_bad     = 0;
};

struct VMFragTestResult {
    bool     ran              = false;
    bool     sub_ok           = false;
    bool     inverted         = false;
    bool     leaf_ok          = false;
    uint32_t sub_bad          = 0;
    uint32_t leaf_bad         = 0;
    uint32_t ctx1_cntl        = 0;
    uint32_t fault_lo         = 0;
    uint32_t fault_walker     = 0;
    bool     nv_ran           = false;
    bool     nv_ok            = false;
    uint32_t nv_base_lo       = 0;
    uint32_t nv_bad           = 0;
    uint32_t nv_fault_lo      = 0;
    uint32_t nv_fault_addr_lo = 0;
    uint64_t table_mc         = 0;
    uint64_t data_mc          = 0;
    uint64_t va_start         = 0;
    uint64_t sub_va           = 0;
    uint64_t leaf_va          = 0;
};

struct BringupContext {
    DeviceContext  *dev              = nullptr;
    PSPContext      psp {};
    SMUContext      smu {};
    GMCContext      gmc {};
    GARTContext     gart {};
    IHContext       ih {};
    IMUContext      imu {};
    RLCContext      rlc {};
    CPContext       cp {};
    ComputeQueue    kcq {};
    MESContext      mes {};
    SDMAContext     sdma {};
    GFXConfig       gfx {};
    FwLoaderState   fw {};
    vcn5::Device    vcn {};

    BringupStage    reached          = BringupStage::None;
    BringupStage    failedAt         = BringupStage::None;
    kern_return_t   lastResult       = kIOReturnSuccess;

    garnet::v030::ResolvedIpOps v030IpOps {};
    bool                        v030IpDispatchActive = false;

    bool            adoptProvisioned     = false;
    bool            smuFullSetup         = false;
    bool            smuOnline            = false;
    bool            mesNonFatal          = false;
    bool            mesFailed            = false;
    bool            cpLegacyRb           = false;
    bool            idleClamp            = false;
    bool            idleDpmEnabled       = true;
    bool            wantKcq              = true;
    bool            wantInterrupts       = false;
    bool            hsaAbi               = false;
    bool            doorbellLegacy       = false;
    bool            doorbellPathReady    = false;
    bool            gfxhubReady          = false;
    bool            gfxOffSleepObserved  = false;
    bool            gfxOffBootDisallowed = false;
    bool            gfxOffAllowed        = false;
    bool            hwSuspended          = false;
    const char     *gfxOffStatus         = "off";
    uint32_t        smuVersion           = 0;

    uint8_t        *s3SavedGartPt        = nullptr;
    uint64_t        s3SavedGartPtSize    = 0;

    bool            kgqMapped            = false;
    bool            cpRingTestPassed     = false;
    bool            kcqMapped            = false;
    bool            kcqTestPassed        = false;
    bool            cpEopPassed          = false;
    bool            cpWriteDataPassed    = false;
    bool            sdmaCopyPassed       = false;
    bool            computePassed        = false;

    SDMACopyResult     sdmaCopy {};
    ComputeTestResult  computeResult {};
    PDB0SelfTest       pdb0Test {};

    bool               sdmaQ1TestWant    = false;
    bool               sdmaQnTestWant    = false;
    bool               srbmTestWant      = false;
    bool               vmfragTestWant    = false;
    bool               vmfragNoValidWant = false;
    SDMAQ1TestResult   sdmaQ1Test {};
    SDMASRBMTestResult srbmTest {};
    VMFragTestResult   vmfragTest {};
};

const char   *stage_name(BringupStage s);
kern_return_t bringup_ip_discovery(BringupContext &ctx);
kern_return_t bringup_to(BringupContext &ctx, BringupStage target);
kern_return_t bringup_teardown(BringupContext &ctx);

// Non-destructive S3 / Runtime PM / S5 hardware suspend & resume (preserves DMA/VRAM arenas).
void          bringup_s3_free_saved_gart(BringupContext &ctx);
kern_return_t bringup_hw_suspend(BringupContext &ctx, bool sendPrepareUnload,
                                 bool saveGartPt = true, bool bestEffort = false,
                                 bool smuFaulted = false, bool gpuHung = false);
kern_return_t bringup_hw_resume(BringupContext &ctx, BringupStage target, bool skipPspStages);

// Compute telemetry counters exposed by garnet_ring_submit.cpp for GarnetUserClient.
void n1c_compute_telemetry_counts(uint64_t *kcqSubmits, uint64_t *gfxSubmits,
                                  uint64_t *kcqEmitted, uint64_t *kcqRetired);

} // namespace amdgpu
