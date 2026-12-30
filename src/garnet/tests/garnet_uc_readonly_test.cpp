// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host tests for the unprivileged read-only telemetry IOUserClient allowlist.

#include <stdio.h>

#include "../src/GarnetUserClientABI.h"
#include "../src/garnet_uc_readonly_pure.h"

namespace {

int gChecks = 0;
int gFails  = 0;

void check(bool cond, const char *msg) {
    ++gChecks;
    if (!cond) {
        ++gFails;
        fprintf(stderr, "FAIL: %s\n", msg);
    }
}

bool expected_readonly(uint32_t sel) {
    return sel == kGarnetUcGetInfo ||
           sel == kGarnetUcGetTelemetry ||
           sel == kGarnetUcGetVramStats ||
           sel == kGarnetUcGetDisplayInfo ||
           sel == kGarnetUcGetComputeTelemetry ||
           sel == kGarnetUcGetVcnStats ||
           sel == kGarnetUcFanGet ||
           sel == kGarnetUcHdrRefWhiteGet ||
           sel == kGarnetUcOdV2Get ||
           sel == kGarnetUcGetUmqSnapshot;
}

} // namespace

int main() {
    uint32_t allowedCount = 0u;
    for (uint32_t sel = 0u; sel < kGarnetUcSelectorCount + 16u; ++sel) {
        const bool got = garnet_uc_readonly::selector_allowed(sel);
        const bool exp = expected_readonly(sel);
        if (got) ++allowedCount;
        check(got == exp, "selector allowlist matches exact 10-selector read-only set");
    }
    check(allowedCount == garnet_uc_readonly::kAllowedSelectorCount && allowedCount == 10u,
          "exact 10 read-only selectors allowed");
    check(garnet_uc_readonly::selector_allowed(kGarnetUcGetUmqSnapshot), "GetUmqSnapshot allowed");
    check(!garnet_uc_readonly::selector_allowed(kGarnetUcSelectorCount), "selector 31 refused fail-closed");
    check(!garnet_uc_readonly::selector_allowed(kGarnetUcSelectorCount + 1u), "selector 32 refused fail-closed");

    // Explicitly verify dangerous / privileged selectors are refused.
    check(!garnet_uc_readonly::selector_allowed(kGarnetUcReadReg), "ReadReg refused");
    check(!garnet_uc_readonly::selector_allowed(kGarnetUcWriteReg), "WriteReg refused");
    check(!garnet_uc_readonly::selector_allowed(kGarnetUcAllocVRAM), "AllocVRAM refused");
    check(!garnet_uc_readonly::selector_allowed(kGarnetUcFreeVRAM), "FreeVRAM refused");
    check(!garnet_uc_readonly::selector_allowed(kGarnetUcReadVRAM), "ReadVRAM refused");
    check(!garnet_uc_readonly::selector_allowed(kGarnetUcWriteVRAM), "WriteVRAM refused");
    check(!garnet_uc_readonly::selector_allowed(kGarnetUcSubmitIB), "SubmitIB refused");
    check(!garnet_uc_readonly::selector_allowed(kGarnetUcSelfTest), "SelfTest refused");
    check(!garnet_uc_readonly::selector_allowed(kGarnetUcGetLog), "GetLog refused");
    check(!garnet_uc_readonly::selector_allowed(kGarnetUcReadConfig), "ReadConfig refused");
    check(!garnet_uc_readonly::selector_allowed(kGarnetUcReadDcnReg), "ReadDcnReg refused");
    check(!garnet_uc_readonly::selector_allowed(kGarnetUcAccelExperiment), "AccelExperiment refused");
    check(!garnet_uc_readonly::selector_allowed(kGarnetUcComputeProfile), "ComputeProfile refused");
    check(!garnet_uc_readonly::selector_allowed(kGarnetUcFanSet), "FanSet refused");
    check(!garnet_uc_readonly::selector_allowed(kGarnetUcOdSet), "OdSet refused");
    check(!garnet_uc_readonly::selector_allowed(kGarnetUcHdrRefWhiteSet), "HdrRefWhiteSet refused");
    check(!garnet_uc_readonly::selector_allowed(kGarnetUcOdV2Set), "OdV2Set refused");

    // Verify clientMemoryForType is unconditionally refused on read-only clients.
    check(!garnet_uc_readonly::client_memory_allowed(0x46425343u), "FBSC memory mapping refused");
    check(!garnet_uc_readonly::client_memory_allowed(0x46425652u), "FBVR memory mapping refused");
    check(!garnet_uc_readonly::client_memory_allowed(0u), "type 0 memory mapping refused");

    printf("garnet_uc_readonly_test: %d checks, %d failed\n", gChecks, gFails);
    return gFails ? 1 : 0;
}
