// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// Non-blocking VirtualSMC fan write handlers (F{i}Tg, F{i}Md, FS! ).
// VirtualSMC invokes update/writeAccess under IOSimpleLock; writes only stage
// atomic per-GPU state and schedule a 100 ms thread_call_enter_delayed flush.

#include <kern/clock.h>
#include <VirtualSMCSDK/kern_vsmcapi.hpp>

#include "smc_fan_bridge.hpp"

namespace {

uint64_t current_time_ns() {
    uint64_t now = 0;
    clock_get_uptime(&now);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(now, &ns);
    return ns;
}

class GarnetFanTargetValue : public VirtualSMCValue {
public:
    GarnetFanTargetValue(SMCGarnetGPU *owner, uint8_t gpuIndex)
        : owner_(owner), gpuIndex_(gpuIndex) {}

protected:
    SMC_RESULT readAccess() override {
        garnet_smc::smc_eval_key_read_multi(owner_->multiBinding(),
                                            owner_->gpuCount(),
                                            gpuIndex_,
                                            garnet_smc::SmcKeyKind::FanTarget,
                                            data, size);
        return SmcSuccess;
    }

    SMC_RESULT update(const SMC_DATA *src) override {
        SMC_RESULT r = VirtualSMCValue::update(src);
        if (r != SmcSuccess) return r;
        uint16_t rpm = garnet_smc::smc_decode_fpe2(src);
        owner_->fanDebounce(gpuIndex_).stage_target_rpm(rpm, current_time_ns());
        owner_->scheduleFanDebounce(gpuIndex_);
        return SmcSuccess;
    }

private:
    SMCGarnetGPU *owner_;
    uint8_t       gpuIndex_;
};

class GarnetFanModeValue : public VirtualSMCValue {
public:
    GarnetFanModeValue(SMCGarnetGPU *owner, uint8_t gpuIndex)
        : owner_(owner), gpuIndex_(gpuIndex) {}

protected:
    SMC_RESULT readAccess() override {
        garnet_smc::smc_eval_key_read_multi(owner_->multiBinding(),
                                            owner_->gpuCount(),
                                            gpuIndex_,
                                            garnet_smc::SmcKeyKind::FanMode,
                                            data, size);
        return SmcSuccess;
    }

    SMC_RESULT update(const SMC_DATA *src) override {
        SMC_RESULT r = VirtualSMCValue::update(src);
        if (r != SmcSuccess) return r;
        owner_->fanDebounce(gpuIndex_).stage_mode(src[0], current_time_ns());
        owner_->scheduleFanDebounce(gpuIndex_);
        return SmcSuccess;
    }

private:
    SMCGarnetGPU *owner_;
    uint8_t       gpuIndex_;
};

class GarnetFanForceMaskValue : public VirtualSMCValue {
public:
    explicit GarnetFanForceMaskValue(SMCGarnetGPU *owner) : owner_(owner) {}

protected:
    SMC_RESULT readAccess() override {
        garnet_smc::smc_eval_key_read_multi(owner_->multiBinding(),
                                            owner_->gpuCount(),
                                            0u,
                                            garnet_smc::SmcKeyKind::FanForceMask,
                                            data, size);
        return SmcSuccess;
    }

    SMC_RESULT update(const SMC_DATA *src) override {
        SMC_RESULT r = VirtualSMCValue::update(src);
        if (r != SmcSuccess) return r;
        const uint16_t mask = garnet_smc::smc_decode_ui16_be(src);
        const uint64_t now = current_time_ns();
        const uint8_t n = owner_->gpuCount();
        for (uint8_t g = 0u; g < n; ++g) {
            owner_->fanDebounce(g).stage_force_mask_for_gpu(mask, g, now);
            owner_->scheduleFanDebounce(g);
        }
        return SmcSuccess;
    }

private:
    SMCGarnetGPU *owner_;
};

} // namespace

void SMCGarnetGPU::scheduleFanDebounce(uint8_t gpuIndex) {
    if (gpuIndex >= garnet_smc::kSmcMaxGpus || !fanDebounceCalls_[gpuIndex]) return;
    uint64_t deadline = 0;
    clock_interval_to_deadline(100u, kMillisecondScale, &deadline);
    // Counted before it is queued, so stop() also waits for a callback that has not begun yet.
    __atomic_fetch_add(&fanDebouncePending_[gpuIndex], 1u, __ATOMIC_SEQ_CST);
    if (thread_call_enter_delayed(fanDebounceCalls_[gpuIndex], deadline)) {
        // It was already queued and only moved to the new deadline.
        __atomic_fetch_sub(&fanDebouncePending_[gpuIndex], 1u, __ATOMIC_SEQ_CST);
    }
}

void SMCGarnetGPU::flushFanDebounce(uint8_t gpuIndex) {
    if (gpuIndex >= garnet_smc::kSmcMaxGpus) return;
    fanDebounce_[gpuIndex].flush(multiBinding_.slot(gpuIndex), current_time_ns(), true);
}

void SMCGarnetGPU::fanDebounceEntry(thread_call_param_t param0,
                                    thread_call_param_t) {
    auto *ctx = static_cast<FanDebounceCtx *>(param0);
    if (ctx && ctx->owner) {
        SMCGarnetGPU *owner = ctx->owner;
        const uint8_t gpuIndex = ctx->gpuIndex;
        owner->flushFanDebounce(gpuIndex);
        __atomic_fetch_sub(&owner->fanDebouncePending_[gpuIndex], 1u, __ATOMIC_SEQ_CST);
    }
}

VirtualSMCValue *garnet_smc_make_fan_target_value(SMCGarnetGPU *owner, uint8_t gpuIndex) {
    static const SMC_DATA zero2[2] = {0, 0};
    return VirtualSMCAPI::valueWithData(
        zero2, sizeof(zero2), SmcKeyTypeFpe2,
        new GarnetFanTargetValue(owner, gpuIndex),
        SMC_KEY_ATTRIBUTE_WRITE | SMC_KEY_ATTRIBUTE_READ);
}

VirtualSMCValue *garnet_smc_make_fan_mode_value(SMCGarnetGPU *owner, uint8_t gpuIndex) {
    return VirtualSMCAPI::valueWithUint8(
        0u, new GarnetFanModeValue(owner, gpuIndex),
        SMC_KEY_ATTRIBUTE_WRITE | SMC_KEY_ATTRIBUTE_READ);
}

VirtualSMCValue *garnet_smc_make_fan_force_mask_value(SMCGarnetGPU *owner) {
    return VirtualSMCAPI::valueWithUint16(
        0u, new GarnetFanForceMaskValue(owner),
        SMC_KEY_ATTRIBUTE_WRITE | SMC_KEY_ATTRIBUTE_READ);
}
