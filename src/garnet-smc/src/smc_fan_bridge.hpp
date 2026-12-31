// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// Internal header shared between smc_garnet_gpu.cpp and smc_fan_bridge.cpp.

#ifndef GARNET_SMC_FAN_BRIDGE_HPP
#define GARNET_SMC_FAN_BRIDGE_HPP

#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/thread_call.h>
#include <VirtualSMCSDK/kern_vsmcapi.hpp>

#include "smc_keys_pure.h"

class SMCGarnetGPU : public IOService {
    OSDeclareDefaultStructors(SMCGarnetGPU)

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;

    garnet_smc::GarnetSmcMultiBinding &multiBinding() { return multiBinding_; }
    const garnet_smc::GarnetSmcMultiBinding &multiBinding() const { return multiBinding_; }
    garnet_smc::GarnetSmcFanDebounce &fanDebounce(uint8_t gpuIndex) {
        return fanDebounce_[gpuIndex < garnet_smc::kSmcMaxGpus ? gpuIndex : 0u];
    }
    uint8_t gpuCount() const { return gpuCount_; }

    void scheduleFanDebounce(uint8_t gpuIndex);
    void flushFanDebounce(uint8_t gpuIndex);

private:
    struct FanDebounceCtx {
        SMCGarnetGPU *owner{nullptr};
        uint8_t       gpuIndex{0u};
    };

    void setupKeys();
    void ensureVsmcRegistered();
    void onGarnetDriverMatched(IOService *driver);
    void onGarnetDriverTerminated(IOService *driver);

    static bool vsmcNotificationHandler(void *sensors, void *refCon,
                                        IOService *vsmc, IONotifier *notifier);
    static bool driverPublishHandler(void *target, void *refCon,
                                     IOService *newService, IONotifier *notifier);
    static bool driverTerminateHandler(void *target, void *refCon,
                                       IOService *service, IONotifier *notifier);
    static void fanDebounceEntry(thread_call_param_t param0,
                                 thread_call_param_t param1);

    VirtualSMCAPI::Plugin vsmcPlugin {
        xStringify(PRODUCT_NAME),
        parseModuleVersion(xStringify(MODULE_VERSION)),
        VirtualSMCAPI::Version,
    };

    garnet_smc::GarnetSmcMultiBinding multiBinding_{};
    garnet_smc::GarnetSmcFanDebounce  fanDebounce_[garnet_smc::kSmcMaxGpus]{};
    FanDebounceCtx                    fanDebounceCtx_[garnet_smc::kSmcMaxGpus]{};

    IOLock       *bindLock_{nullptr};
    IONotifier   *vsmcNotifier_{nullptr};
    IONotifier   *publishNotifier_{nullptr};
    IONotifier   *terminateNotifier_{nullptr};
    thread_call_t fanDebounceCalls_[garnet_smc::kSmcMaxGpus]{};
    uint32_t      fanDebouncePending_[garnet_smc::kSmcMaxGpus]{};
    uint8_t       gpuCount_{1u};
    bool          fansActive_{false};
    uint32_t      vsmcRegistered_{0u};
    uint32_t      keysSubmitted_{0u};
};

// Non-blocking VirtualSMCValue subclasses implemented in smc_fan_bridge.cpp.
VirtualSMCValue *garnet_smc_make_fan_target_value(SMCGarnetGPU *owner, uint8_t gpuIndex);
VirtualSMCValue *garnet_smc_make_fan_mode_value(SMCGarnetGPU *owner, uint8_t gpuIndex);
VirtualSMCValue *garnet_smc_make_fan_force_mask_value(SMCGarnetGPU *owner);

#endif // GARNET_SMC_FAN_BRIDGE_HPP
