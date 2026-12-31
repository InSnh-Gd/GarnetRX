// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// SMCGarnetGPU.kext: VirtualSMC plugin exposing multi-GPU Garnet thermal,
// power, voltage, and conflict-free fan telemetry through standard Apple SMC keys.

#include <Headers/kern_api.hpp>
#include <Headers/kern_util.hpp>
#include <Headers/kern_version.hpp>
#include <Headers/plugin_start.hpp>
#include <VirtualSMCSDK/kern_vsmcapi.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>

#include "amd/garnet_boot_watchdog_pure.h"
#include "smc_fan_bridge.hpp"

OSDefineMetaClassAndStructors(SMCGarnetGPU, IOService)

bool ADDPR(debugEnabled) = false;
uint32_t ADDPR(debugPrintDelay) = 0;

namespace {

bool                   gPluginAllowed = false;
bool                   gGarnetDisabled = false;
garnet_smc::FanBootArg gFanBootArg = garnet_smc::FanBootArg::Auto;
uint32_t               gForcedGpuCount = 0u; // 0 = auto-detect from PCI / GarnetDriver

static const char *kBootArgOff[] = {
    "-garnet-smcoff",
};

static const char *kBootArgDebug[] = {
    "-garnet-smcdbg",
};

static const char *kBootArgBeta[] = {
    "-garnet-smcbeta",
};

// Known VirtualSMC plugins that override VirtualSMC's core FNum key.
// VirtualSMCKeystore::loadPlugin panics ("attempt to override twice") if two
// plugins override FNum, so SMCGarnetGPU checks both OSMetaClass and IORegistry
// before submitting FNum/F* keys.
static const char *const kCompetingFanPluginClasses[] = {
    "SMCSuperIO",
    "SMCDellSensors",
    "YogaSMC",
    "AsusSMC",
};

void parse_garnet_smc_boot_args() {
    uint32_t garnetVal = 1u;
    if (PE_parse_boot_argn("garnet", &garnetVal, sizeof(garnetVal)) && garnetVal == 0u) {
        gGarnetDisabled = true;
    } else {
        gGarnetDisabled = false;
    }

    uint32_t fansVal = 0u;
    if (PE_parse_boot_argn("garnet-smc-fans", &fansVal, sizeof(fansVal))) {
        gFanBootArg = (fansVal == 0u) ? garnet_smc::FanBootArg::ForceOff
                                      : garnet_smc::FanBootArg::RequestOn;
    } else {
        gFanBootArg = garnet_smc::FanBootArg::Auto;
    }

    uint32_t gpusVal = 0u;
    if (PE_parse_boot_argn("garnet-smc-gpus", &gpusVal, sizeof(gpusVal)) && gpusVal > 0u) {
        gForcedGpuCount = (gpusVal > garnet_smc::kSmcMaxGpus) ? garnet_smc::kSmcMaxGpus : gpusVal;
    } else {
        gForcedGpuCount = 0u;
    }
}

uint16_t read_pci_u16_prop(IORegistryEntry *entry, const char *propName) {
    if (!entry) return 0u;
    OSObject *obj = entry->copyProperty(propName);
    if (!obj) return 0u;
    uint16_t val = 0u;
    if (OSData *data = OSDynamicCast(OSData, obj)) {
        if (data->getLength() >= 2u) {
            const auto *bytes = static_cast<const uint8_t *>(data->getBytesNoCopy());
            val = static_cast<uint16_t>(bytes[0] | (static_cast<uint16_t>(bytes[1]) << 8u));
        }
    }
    obj->release();
    return val;
}

uint8_t detect_supported_gpu_count(uint32_t minBoundCount) {
    if (gForcedGpuCount > 0u) {
        return garnet_smc::smc_clamp_gpu_count(gForcedGpuCount);
    }

    uint32_t pciCount = 0u;
    if (OSDictionary *pciMatch = IOService::serviceMatching("IOPCIDevice")) {
        if (OSIterator *iter = IOService::getMatchingServices(pciMatch)) {
            while (IOService *svc = OSDynamicCast(IOService, iter->getNextObject())) {
                const uint16_t vid = read_pci_u16_prop(svc, "vendor-id");
                const uint16_t did = read_pci_u16_prop(svc, "device-id");
                if (garnet_smc::smc_is_supported_gpu_pci(vid, did)) {
                    ++pciCount;
                }
            }
            iter->release();
        }
        pciMatch->release();
    }

    const uint32_t best = (pciCount > minBoundCount) ? pciCount : minBoundCount;
    return garnet_smc::smc_clamp_gpu_count(best);
}

const char *detect_competing_fan_plugin() {
    for (size_t i = 0u; i < arrsize(kCompetingFanPluginClasses); ++i) {
        const char *cls = kCompetingFanPluginClasses[i];
        if (const OSSymbol *sym = OSSymbol::withCStringNoCopy(cls)) {
            const bool present = (OSMetaClass::getMetaClassWithName(sym) != nullptr);
            sym->release();
            if (present) {
                return cls;
            }
        }
        if (OSDictionary *match = IOService::serviceMatching(cls)) {
            IOService *svc = IOService::copyMatchingService(match);
            match->release();
            if (svc) {
                svc->release();
                return cls;
            }
        }
    }
    return nullptr;
}

bool is_garnet_watchdog_parked(uint32_t boundCount) {
    uint32_t wdArg = 1u;
    const bool wdBypass =
        PE_parse_boot_argn("garnet-watchdog", &wdArg, sizeof(wdArg)) && wdArg == 0u;
    if (wdBypass) return false;
    if (boundCount > 0u) return false;
    if (OSDictionary *drvMatch = IOService::serviceMatching("GarnetDriver")) {
        IOService *drv = IOService::copyMatchingService(drvMatch);
        drvMatch->release();
        if (drv) {
            drv->release();
            return false;
        }
    }
    OSDictionary *nvMatch = IOService::serviceMatching("IODTNVRAM");
    if (!nvMatch) return false;
    IOService *nvram = IOService::waitForMatchingService(nvMatch, 0);
    nvMatch->release();
    if (!nvram) return false;
    OSObject *prop = nvram->copyProperty(GARNET_WATCHDOG_NVRAM_KEY);
    nvram->release();
    if (!prop) return false;
    uint32_t count = 0u;
    if (OSData *data = OSDynamicCast(OSData, prop)) {
        count = garnet_watchdog_parse_count(
            static_cast<const uint8_t *>(data->getBytesNoCopy()), data->getLength());
    } else if (OSString *str = OSDynamicCast(OSString, prop)) {
        count = garnet_watchdog_parse_count(
            reinterpret_cast<const uint8_t *>(str->getCStringNoCopy()), str->getLength());
    }
    prop->release();
    return garnet_watchdog_decide(true, wdBypass, count).decision == kWatchdogPark;
}

SMC_KEY_TYPE wire_to_smc_type(garnet_smc::SmcWireType t) {
    switch (t) {
    case garnet_smc::SmcWireType::Sp78:   return SmcKeyTypeSp78;
    case garnet_smc::SmcWireType::Flt:    return SmcKeyTypeFloat;
    case garnet_smc::SmcWireType::Fpe2:   return SmcKeyTypeFpe2;
    case garnet_smc::SmcWireType::Uint8:  return SmcKeyTypeUint8;
    case garnet_smc::SmcWireType::Uint16: return SmcKeyTypeUint16;
    case garnet_smc::SmcWireType::Fds:    return SmcKeyTypeFds;
    }
    return SmcKeyTypeUint8;
}

class GarnetReadOnlyValue : public VirtualSMCValue {
public:
    GarnetReadOnlyValue(const SMCGarnetGPU *owner,
                        uint8_t gpuIndex,
                        garnet_smc::SmcKeyKind kind)
        : owner_(owner), gpuIndex_(gpuIndex), kind_(kind) {}

protected:
    SMC_RESULT readAccess() override {
        garnet_smc::smc_eval_key_read_multi(owner_->multiBinding(),
                                            owner_->gpuCount(),
                                            gpuIndex_,
                                            kind_,
                                            data, size);
        return SmcSuccess;
    }

private:
    const SMCGarnetGPU    *owner_;
    uint8_t                gpuIndex_;
    garnet_smc::SmcKeyKind kind_;
};

void garnet_smc_plugin_start() {
    parse_garnet_smc_boot_args();
    gPluginAllowed = true;
}

} // namespace

PluginConfiguration ADDPR(config) {
    xStringify(PRODUCT_NAME),
    parseModuleVersion(xStringify(MODULE_VERSION)),
    LiluAPI::AllowNormal | LiluAPI::AllowInstallerRecovery | LiluAPI::AllowSafeMode,
    kBootArgOff,
    arrsize(kBootArgOff),
    kBootArgDebug,
    arrsize(kBootArgDebug),
    kBootArgBeta,
    arrsize(kBootArgBeta),
    KernelVersion::BigSur,
    KernelVersion::Tahoe,
    garnet_smc_plugin_start,
};

IOService *SMCGarnetGPU::probe(IOService *provider, SInt32 *score) {
    if (!gPluginAllowed) {
        return nullptr;
    }
    return IOService::probe(provider, score);
}

void SMCGarnetGPU::setupKeys() {
    const uint32_t boundMask = multiBinding_.bound_mask();
    uint32_t minSlots = 1u;
    for (uint32_t i = 0u; i < garnet_smc::kSmcMaxGpus; ++i) {
        if (boundMask & (1u << i)) minSlots = i + 1u;
    }
    gpuCount_ = detect_supported_gpu_count(minSlots);

    const char *conflictOwner = detect_competing_fan_plugin();
    const garnet_smc::FanModeResult fanPolicy =
        garnet_smc::smc_decide_fan_policy(gFanBootArg, conflictOwner != nullptr);
    fansActive_ = (fanPolicy == garnet_smc::FanModeResult::Enabled);

    setProperty("Garnet,SMCGpuCount", static_cast<uint64_t>(gpuCount_), 32u);
    setProperty("Garnet,SMCFansEnabled", fansActive_ ? 1ULL : 0ULL, 32u);
    setProperty("Garnet,SMCFanMode", garnet_smc::smc_fan_mode_name(fanPolicy));
    if (conflictOwner) {
        setProperty("Garnet,SMCFanConflictOwner", conflictOwner);
    }

    if (fansActive_) {
        for (uint8_t g = 0u; g < gpuCount_; ++g) {
            fanDebounceCtx_[g].owner = this;
            fanDebounceCtx_[g].gpuIndex = g;
            if (!fanDebounceCalls_[g]) {
                fanDebounceCalls_[g] = thread_call_allocate(fanDebounceEntry, &fanDebounceCtx_[g]);
            }
        }
    }

    garnet_smc::SmcKeyDesc descs[garnet_smc::kSmcMaxKeyCount]{};
    const size_t count = garnet_smc::smc_collect_keys_multi(
        gpuCount_, fansActive_, false, descs, garnet_smc::kSmcMaxKeyCount);

    static const SMC_DATA zeroBuf[16] = {};

    for (size_t i = 0u; i < count; ++i) {
        const auto &d = descs[i];
        VirtualSMCValue *val = nullptr;
        if (d.kind == garnet_smc::SmcKeyKind::FanNum) {
            val = VirtualSMCAPI::valueWithUint8(
                gpuCount_, nullptr, SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ);
        } else if (d.kind == garnet_smc::SmcKeyKind::FanId) {
            SMC_DATA fidBuf[16] = {};
            garnet_smc::smc_fill_fan_id(d.gpu_index, gpuCount_, fidBuf);
            val = VirtualSMCAPI::valueWithData(
                fidBuf, sizeof(fidBuf), SmcKeyTypeFds, nullptr,
                SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ);
        } else if (d.kind == garnet_smc::SmcKeyKind::FanTarget) {
            val = garnet_smc_make_fan_target_value(this, d.gpu_index);
        } else if (d.kind == garnet_smc::SmcKeyKind::FanMode) {
            val = garnet_smc_make_fan_mode_value(this, d.gpu_index);
        } else if (d.kind == garnet_smc::SmcKeyKind::FanForceMask) {
            val = garnet_smc_make_fan_force_mask_value(this);
        } else {
            val = VirtualSMCAPI::valueWithData(
                zeroBuf, d.size, wire_to_smc_type(d.wire_type),
                new GarnetReadOnlyValue(this, d.gpu_index, d.kind),
                SMC_KEY_ATTRIBUTE_READ);
        }
        if (val) {
            VirtualSMCAPI::addKey(d.key, vsmcPlugin.data, val);
        }
    }

    qsort(const_cast<VirtualSMCKeyValue *>(vsmcPlugin.data.data()),
          vsmcPlugin.data.size(),
          sizeof(VirtualSMCKeyValue),
          VirtualSMCKeyValue::compare);
}

void SMCGarnetGPU::ensureVsmcRegistered() {
    if (__atomic_exchange_n(&vsmcRegistered_, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return;
    }
    vsmcNotifier_ = VirtualSMCAPI::registerHandler(vsmcNotificationHandler, this);
    if (!vsmcNotifier_) {
        __atomic_store_n(&vsmcRegistered_, 0u, __ATOMIC_RELEASE);
        SYSLOG("gsmc", "VirtualSMCAPI::registerHandler failed");
    }
}

bool SMCGarnetGPU::start(IOService *provider) {
    if (!gPluginAllowed) {
        return false;
    }
    if (!IOService::start(provider)) {
        SYSLOG("gsmc", "failed to start parent IOService");
        return false;
    }

    bindLock_ = IOLockAlloc();
    if (!bindLock_) {
        SYSLOG("gsmc", "failed to allocate bindLock");
        return false;
    }

    setProperty("VersionInfo", kextVersion);
    setProperty("Garnet,SMCBound", 0ULL, 32u);
    setProperty("Garnet,SMCBoundMask", 0ULL, 32u);
    setProperty("Garnet,SMCGpuCount", 0ULL, 32u);
    setProperty("Garnet,SMCFansEnabled", 0ULL, 32u);
    setProperty("Garnet,SMCFanMode", "pending");

    if (!garnet_smc::smc_should_submit_plugin(gGarnetDisabled)) {
        setProperty("Garnet,SMCFanMode", "disabled");
        SYSLOG("gsmc", "garnet=0 active; skipping VirtualSMC plugin registration");
        return true;
    }
    if (is_garnet_watchdog_parked(0u)) {
        setProperty("Garnet,SMCParked", 1ULL, 32u);
        setProperty("Garnet,SMCFanMode", "parked");
        SYSLOG("gsmc", "boot watchdog parked; skipping VirtualSMC GPU sensor registration");
        return true;
    }

    // Defer VirtualSMC SubmitPlugin until GarnetDriver matches (after PCI enumeration
    // and competing fan kexts have loaded) so multi-GPU counts and SMCSuperIO conflict
    // detection are exact and no dead ghost keys are registered when Garnet is absent.
    OSDictionary *matchPublish = IOService::serviceMatching("GarnetDriver");
    if (matchPublish) {
        publishNotifier_ = IOService::addMatchingNotification(
            gIOPublishNotification, matchPublish,
            driverPublishHandler, this, nullptr, 0);
        matchPublish->release();
    }

    OSDictionary *matchTerm = IOService::serviceMatching("GarnetDriver");
    if (matchTerm) {
        terminateNotifier_ = IOService::addMatchingNotification(
            gIOTerminatedNotification, matchTerm,
            driverTerminateHandler, this, nullptr, 0);
        matchTerm->release();
    }

    registerService();
    return true;
}

void SMCGarnetGPU::stop(IOService *provider) {
    if (vsmcNotifier_) {
        vsmcNotifier_->remove();
        vsmcNotifier_ = nullptr;
    }
    if (publishNotifier_) {
        publishNotifier_->remove();
        publishNotifier_ = nullptr;
    }
    if (terminateNotifier_) {
        terminateNotifier_->remove();
        terminateNotifier_ = nullptr;
    }
    for (uint8_t g = 0u; g < garnet_smc::kSmcMaxGpus; ++g) {
        if (fanDebounceCalls_[g]) {
            // thread_call_cancel_wait is private to Apple kexts; drain with the public KPI.
            if (thread_call_cancel(fanDebounceCalls_[g])) {
                __atomic_fetch_sub(&fanDebouncePending_[g], 1u, __ATOMIC_SEQ_CST);
            }
            for (uint32_t ms = 0u; ms < 2000u; ++ms) {
                if (__atomic_load_n(&fanDebouncePending_[g], __ATOMIC_SEQ_CST) == 0u) break;
                IOSleep(1);
            }
            thread_call_free(fanDebounceCalls_[g]);
            fanDebounceCalls_[g] = nullptr;
        }
    }
    if (bindLock_) IOLockLock(bindLock_);
    multiBinding_.unbind_all();
    if (bindLock_) {
        IOLockUnlock(bindLock_);
        IOLockFree(bindLock_);
        bindLock_ = nullptr;
    }
    setProperty("Garnet,SMCBound", 0ULL, 32u);
    setProperty("Garnet,SMCBoundMask", 0ULL, 32u);
    IOService::stop(provider);
}

void SMCGarnetGPU::onGarnetDriverMatched(IOService *driver) {
    if (!driver) return;
    const GarnetSmcOpsV1 *ops = nullptr;
    IOReturn ret = driver->callPlatformFunction(
        GARNET_SMC_FN_SYMBOL, false, &ops, nullptr, nullptr, nullptr);
    if (ret != kIOReturnSuccess || !ops) {
        DBGLOG("gsmc", "GarnetDriver platform ops unavailable (%X)", ret);
        return;
    }

    uint32_t slot = garnet_smc::kInvalidSlot;
    uint32_t boundCount = 0u;
    uint32_t boundMask = 0u;
    bool bound = false;

    if (bindLock_) IOLockLock(bindLock_);
    bound = multiBinding_.bind_driver(ops, driver, &slot);
    if (bound) {
        boundCount = multiBinding_.bound_count();
        boundMask = multiBinding_.bound_mask();
    }
    if (bindLock_) IOLockUnlock(bindLock_);

    if (!bound) {
        SYSLOG("gsmc", "GarnetSmcOps validation/slot-bind failed");
        return;
    }

    setProperty("Garnet,SMCBound", static_cast<uint64_t>(boundCount), 32u);
    setProperty("Garnet,SMCBoundMask", static_cast<uint64_t>(boundMask), 32u);
    DBGLOG("gsmc", "bound GarnetDriver to GPU slot %u (bound=%u mask=0x%x)",
           slot, boundCount, boundMask);

    ensureVsmcRegistered();
}

void SMCGarnetGPU::onGarnetDriverTerminated(IOService *driver) {
    if (!driver) return;
    uint32_t slot = garnet_smc::kInvalidSlot;
    uint32_t boundCount = 0u;
    uint32_t boundMask = 0u;
    bool unbound = false;

    if (bindLock_) IOLockLock(bindLock_);
    unbound = multiBinding_.unbind_driver(driver, &slot);
    if (unbound) {
        boundCount = multiBinding_.bound_count();
        boundMask = multiBinding_.bound_mask();
    }
    if (bindLock_) IOLockUnlock(bindLock_);

    if (!unbound) return;
    setProperty("Garnet,SMCBound", static_cast<uint64_t>(boundCount), 32u);
    setProperty("Garnet,SMCBoundMask", static_cast<uint64_t>(boundMask), 32u);
    DBGLOG("gsmc", "unbound GarnetDriver from GPU slot %u (bound=%u mask=0x%x)",
           slot, boundCount, boundMask);
}

bool SMCGarnetGPU::vsmcNotificationHandler(void *sensors, void *,
                                           IOService *vsmc, IONotifier *) {
    auto *self = static_cast<SMCGarnetGPU *>(sensors);
    if (!self || !vsmc) return false;
    if (!garnet_smc::smc_should_submit_plugin(gGarnetDisabled) ||
        is_garnet_watchdog_parked(self->multiBinding_.bound_count())) {
        return false;
    }
    if (__atomic_exchange_n(&self->keysSubmitted_, 1u, __ATOMIC_ACQ_REL) == 0u) {
        self->setupKeys();
    }
    auto ret = vsmc->callPlatformFunction(
        VirtualSMCAPI::SubmitPlugin, true, self, &self->vsmcPlugin,
        nullptr, nullptr);
    if (ret == kIOReturnSuccess) {
        DBGLOG("gsmc", "submitted plugin to VirtualSMC (gpus=%u fans=%u)",
               self->gpuCount_, self->fansActive_ ? 1u : 0u);
        return true;
    }
    if (ret != kIOReturnUnsupported) {
        SYSLOG("gsmc", "VirtualSMC plugin submission failed (%X)", ret);
    }
    return false;
}

bool SMCGarnetGPU::driverPublishHandler(void *target, void *,
                                        IOService *newService, IONotifier *) {
    auto *self = static_cast<SMCGarnetGPU *>(target);
    if (self && newService) {
        self->onGarnetDriverMatched(newService);
    }
    return true;
}

bool SMCGarnetGPU::driverTerminateHandler(void *target, void *,
                                          IOService *service, IONotifier *) {
    auto *self = static_cast<SMCGarnetGPU *>(target);
    if (self && service) {
        self->onGarnetDriverTerminated(service);
    }
    return true;
}

extern "C" kern_return_t smc_garnet_gpu_kmod_start(kmod_info_t *, void *) {
    lilu_get_boot_args("liludelay", &ADDPR(debugPrintDelay),
                       sizeof(ADDPR(debugPrintDelay)));

    auto error = lilu.requestAccess();
    if (error == LiluAPI::Error::NoError) {
        error = lilu.shouldLoad(
            ADDPR(config).product, ADDPR(config).version, ADDPR(config).runmode,
            ADDPR(config).disableArg, ADDPR(config).disableArgNum,
            ADDPR(config).debugArg, ADDPR(config).debugArgNum,
            ADDPR(config).betaArg, ADDPR(config).betaArgNum,
            ADDPR(config).minKernel, ADDPR(config).maxKernel,
            ADDPR(debugEnabled));
        if (error == LiluAPI::Error::NoError) {
            ADDPR(config).pluginStart();
        } else {
            SYSLOG("gsmc", "Lilu refused plugin load (%d)", static_cast<int>(error));
        }
        // Always release Lilu's global access lock; leaking it deadlocks every subsequent Lilu plugin at early boot.
        lilu.releaseAccess();
    } else {
        SYSLOG("gsmc", "Lilu requestAccess failed (%d)", static_cast<int>(error));
    }

    if (checkKernelArgument("-vsmcdbg") || checkKernelArgument("-liludbgall")) {
        ADDPR(debugEnabled) = true;
    }
    return KERN_SUCCESS;
}

extern "C" kern_return_t smc_garnet_gpu_kmod_stop(kmod_info_t *, void *) {
    return gPluginAllowed ? KERN_FAILURE : KERN_SUCCESS;
}
