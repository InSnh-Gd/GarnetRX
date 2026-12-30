// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Kernel SMU 14.0.2/14.0.3 OverDrive fan controller, 1 s failsafe watchdog,
// IORegistry publisher, and lockless SMC bridge entry points.

#pragma once

#include <stdint.h>
#include <IOKit/IOReturn.h>

#include "../GarnetSmcOps.h"
#include "../GarnetUserClientABI.h"
#include "garnet_fan_control_pure.h"

class IOService;

namespace amdgpu {

struct DeviceContext;
struct SMUContext;

// Reads COMBO_PPTABLE OverDrive limits and current OVERDRIVE baseline under SmuSeq.
// Passing owner == nullptr preserves the previously bound GarnetDriver service.
void fan_init(IOService *owner, DeviceContext &dev, SMUContext &smu);

// Software-only power/hang transition handler (zero SMU writes).
void fan_on_power_event(garnet_fan::PowerEvent ev);

// Restores firmware AUTO before SMU teardown in GarnetDriver::stop.
void fan_restore_auto();

// Drains and frees watchdog/async thread calls and clears controller state.
void fan_teardown();

// UserClient selectors 22..25 and lease teardown on clientClose.
IOReturn fan_get_state(RDNA4FanState *out);
IOReturn fan_set_request(const RDNA4FanRequest &req, uint32_t source, uint64_t ownerId);
IOReturn od_get_state(RDNA4OdState *out);
IOReturn od_set_request(const RDNA4OdRequest &req, uint32_t source,
                        bool hasAdminPrivilege, uint64_t ownerId);
void     fan_on_client_close(uint64_t ownerId);

// UserClient selectors 28..29. The V2 state reports the V1 fields unchanged in base;
// a rejected set still lets the caller read back why (validation_error, rollback_*).
IOReturn od_v2_get_state(RDNA4OdStateV2 *out);
IOReturn od_v2_set_request(const RDNA4OdRequestV2 &req, uint32_t source,
                           bool hasAdminPrivilege, uint64_t ownerId);

// Strictly non-blocking SMC vtable entry points (seqlock read + async enqueue).
int32_t  fan_smc_read_state(GarnetFanState *out);
int32_t  fan_smc_request_async(uint32_t mode, uint32_t pct, uint32_t source);

} // namespace amdgpu
