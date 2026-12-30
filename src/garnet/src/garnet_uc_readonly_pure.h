// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Selector and memory-mapping allowlist for the unprivileged read-only
// telemetry IOUserClient (RDNA4_UC_TYPE_TELEMETRY / 'GRTM').

#pragma once

#include <stdint.h>

#include "GarnetUserClientABI.h"

namespace garnet_uc_readonly {

constexpr uint32_t kAllowedSelectorCount = 10u;

// Only read-only telemetry/configuration query selectors are permitted on
// RDNA4_UC_TYPE_TELEMETRY. All register, VRAM, IB, log, config, and write
// selectors are rejected fail-closed with kIOReturnNotPrivileged.
constexpr bool selector_allowed(uint32_t selector) {
    switch (selector) {
    case kGarnetUcGetInfo:
    case kGarnetUcGetTelemetry:
    case kGarnetUcGetVramStats:
    case kGarnetUcGetDisplayInfo:
    case kGarnetUcGetComputeTelemetry:
    case kGarnetUcGetVcnStats:
    case kGarnetUcFanGet:
    case kGarnetUcHdrRefWhiteGet:
    case kGarnetUcOdV2Get:
    case kGarnetUcGetUmqSnapshot:
        return true;
    default:
        return false;
    }
}

constexpr bool client_memory_allowed(uint32_t /*type*/) {
    return false;
}

} // namespace garnet_uc_readonly
