// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Kernel SMU 14.0.2/14.0.3 OverDrive fan controller. All OVERDRIVE table
// read-modify-write-readback sequences execute inside a single SmuSeq hold
// sharing kSMUDriverTableVRAMOffset with metrics reads, without ScopedGfxOffGuard.

#include "garnet_fan_control.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "amdgpu_init.h"
#include "amdgpu_ip.h"
#include "amdgpu_log.h"
#include "amdgpu_regs.h"
#include "amdgpu_smu.h"
#include "garnet_od_rollback_pure.h"
#include "garnet_power_policy_pure.h"
#include "garnet_telemetry.hpp"
#include "native_s1c.h"

#define FAN_LOG(fmt, ...) AMDGPU_LOG("fan", fmt, ##__VA_ARGS__)

namespace amdgpu {

namespace {

using namespace smu14_od;
using namespace garnet_fan;

constexpr uint32_t kWatchdogPeriodMs = 1000u;

IOLock        *gFanLock              { nullptr };
IOService     *gFanOwner             { nullptr };
DeviceContext *gFanDev               { nullptr };
SMUContext    *gFanSmu               { nullptr };

FanArbiter       gArbiter            {};
OverDriveTable_t gBaselineOd         {};
FanStateSeqlock  gFanSeqlock         {};

thread_call_t     gFanWatchdogCall     { nullptr };
thread_call_t     gFanAsyncReqCall     { nullptr };
thread_call_t     gOdResetRollbackCall { nullptr };
volatile uint32_t gFanStopping         { 0u };
volatile uint32_t gFanWatchdogArmed    { 0u };
volatile uint32_t gFanWatchdogInFlight { 0u };
volatile uint32_t gFanAsyncInFlight    { 0u };
volatile uint32_t gOdResetInFlight     { 0u };
volatile uint64_t gFanPendingSmcReq    { 0ull };

// OD V2 state protected by gFanLock.
OdV2Limits                  gV2Limits           {};
uint16_t                    gDpmMinMhz          { 0u };
uint16_t                    gDpmMaxMhz          { 0u };
bool                        gVfActive           { false };
int16_t                     gVfOffsetMv[kNumOdVfCurvePoints] = {};
bool                        gGfxclkOffsetActive { false };
int16_t                     gGfxclkOffsetMhz    { 0 };
uint16_t                    gSoftMinMhz         { 0u };
uint16_t                    gSoftMaxMhz         { 0u };
bool                        gBusyBoostEnabled   { true };
bool                        gRollbackBooted     { false };
garnet_od_rb::RollbackState gRollback           {};

IOService *od_open_nvram_service() {
    OSDictionary *match = IOService::serviceMatching("IODTNVRAM");
    if (!match) return nullptr;
    IOService *nvram = IOService::waitForMatchingService(match, 0);
    match->release();
    return nvram;
}

garnet_od_rb::PersistedMarker od_nvram_read_marker() {
    garnet_od_rb::PersistedMarker m {};
    IOService *nvram = od_open_nvram_service();
    if (!nvram) return m;
    OSObject *prop = nvram->copyProperty(garnet_od_rb::kOdNvramKey);
    nvram->release();
    if (!prop) return m;
    if (OSData *data = OSDynamicCast(OSData, prop)) {
        (void)garnet_od_rb::parse_marker(
            static_cast<const uint8_t *>(data->getBytesNoCopy()), data->getLength(), &m);
    } else if (OSString *str = OSDynamicCast(OSString, prop)) {
        (void)garnet_od_rb::parse_marker(
            reinterpret_cast<const uint8_t *>(str->getCStringNoCopy()), str->getLength(), &m);
    }
    prop->release();
    return m;
}

void od_nvram_write_marker(const garnet_od_rb::PersistedMarker &m) {
    char buf[24] {};
    const size_t len = garnet_od_rb::format_marker(m, buf, sizeof(buf));
    if (len == 0u) return;
    IOService *nvram = od_open_nvram_service();
    if (!nvram) return;
    if (OSData *data = OSData::withBytes(buf, static_cast<unsigned int>(len))) {
        if (nvram->setProperty(garnet_od_rb::kOdNvramKey, data)) {
            (void)nvram->setProperty("IONVRAM-SYNCNOW-PROPERTY", garnet_od_rb::kOdNvramKey);
        }
        data->release();
    }
    nvram->release();
}

void attach_active_v2_to_composite(OdCompositeDesired *desired,
                                   bool forceVfResetMask = false,
                                   bool forceGfxclkResetMask = false) {
    if (!desired) return;
    if (gVfActive && gV2Limits.vfSupported) {
        desired->vfActive      = true;
        desired->includeVfMask = true;
        for (uint32_t i = 0u; i < kNumOdVfCurvePoints; ++i) {
            desired->vfOffsetMv[i] = gVfOffsetMv[i];
        }
    } else if (forceVfResetMask && gV2Limits.vfSupported) {
        desired->vfActive      = false;
        desired->includeVfMask = true;
    }
    if (gGfxclkOffsetActive && gV2Limits.gfxclkOffsetSupported) {
        desired->gfxclkOffsetActive = true;
        desired->includeGfxclkMask  = true;
        desired->gfxclkOffsetMhz    = gGfxclkOffsetMhz;
    } else if (forceGfxclkResetMask && gV2Limits.gfxclkOffsetSupported) {
        desired->gfxclkOffsetActive = false;
        desired->includeGfxclkMask  = true;
    }
}

bool any_non_stock_v2_active_locked() {
    return gVfActive || gGfxclkOffsetActive || gSoftMinMhz != 0u || gSoftMaxMhz != 0u;
}

struct PublishedFanSnapshot {
    bool       valid                  = false;
    uint32_t   mode                   = 0u;
    uint32_t   source                 = 0u;
    uint32_t   pct                    = 0u;
    uint32_t   appliedMinPct          = 0u;
    bool       overrideOn             = false;
    bool       allowed                = false;
    bool       pptAllowed             = false;
    bool       customCurve            = false;
    uint32_t   limitMinPct            = 0u;
    uint32_t   limitMaxPct            = 0u;
    uint32_t   tempMinC               = 0u;
    uint32_t   tempMaxC               = 0u;
    uint32_t   rpmEstMax              = 0u;
    bool       zeroRpmSupported       = false;
    bool       zeroRpmEnable          = false;
    uint8_t    zeroRpmStopTempC       = 0u;
    uint8_t    zeroRpmHysteresisC     = 0u;
    uint8_t    baselineZeroStopTempC  = 0u;
    bool       pptSupported           = false;
    bool       pptActive              = false;
    int16_t    pptOffsetPct           = 0;
    int16_t    pptMinPct              = 0;
    int16_t    pptMaxPct              = 0;
    int16_t    pptBaselinePct         = 0;
    uint32_t   s3ReapplyCount         = 0u;
    uint32_t   reason                 = 0u;
    OdFanCurve shownCurve             {};
};

PublishedFanSnapshot gLastPublished {};

uint32_t smu_ver_to_od_id(SmuVersion v) {
    switch (v) {
    case SmuVersion::V14_0_2: return kOdSmuVersion14_0_2;
    case SmuVersion::V14_0_3: return kOdSmuVersion14_0_3;
    default:                  return kOdSmuVersionUnknown;
    }
}

void format_u8_csv5(const uint8_t vals[kNumOdFanCurvePoints], char *buf, size_t cap) {
    (void)snprintf(buf, cap, "%u,%u,%u,%u,%u",
                   vals[0], vals[1], vals[2], vals[3], vals[4]);
}

uint64_t fan_now_ns() {
    uint64_t t = 0ull, ns = 0ull;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

bool ensure_fan_lock() {
    if (__atomic_load_n(&gFanLock, __ATOMIC_ACQUIRE) != nullptr) return true;
    IOLock *l = IOLockAlloc();
    if (!l) return false;
    if (!OSCompareAndSwapPtr(nullptr, l, &gFanLock)) {
        IOLockFree(l);
    }
    return __atomic_load_n(&gFanLock, __ATOMIC_ACQUIRE) != nullptr;
}

bool can_write_smu_now(const DeviceContext *dev, const SMUContext *smu) {
    if (!dev || !smu) return false;
    return fan_can_write_smu(dev->smuOnline,
                             smu->sleepPending,
                             smu->wakeUnverified,
                             dev->graphicsPowerQuarantined(),
                             n1c_hung(),
                             gArbiter.suspended);
}

void sync_seqlock_locked() {
    const GarnetFanState s = gArbiter.to_smc_state();
    fan_seqlock_write(gFanSeqlock, s);
}

void publish_registry_locked(bool force = false) {
    IOService *owner = __atomic_load_n(&gFanOwner, __ATOMIC_ACQUIRE);
    if (!owner) return;

    PublishedFanSnapshot cur;
    memset(&cur, 0, sizeof(cur));
    cur.valid                 = true;
    cur.mode                  = static_cast<uint32_t>(gArbiter.mode);
    cur.source                = gArbiter.source;
    cur.pct                   = gArbiter.userPct;
    cur.appliedMinPct         = gArbiter.appliedMinPct;
    cur.overrideOn            = (gArbiter.mode == FanMode::Override);
    cur.allowed               = gArbiter.fan_writes_allowed();
    cur.pptAllowed            = gArbiter.ppt_writes_allowed();
    cur.customCurve           = gArbiter.customCurveActive;
    cur.limitMinPct           = gArbiter.limits.pwmMin;
    cur.limitMaxPct           = gArbiter.limits.pwmMax;
    cur.tempMinC              = gArbiter.limits.tempMin;
    cur.tempMaxC              = gArbiter.limits.tempMax;
    cur.rpmEstMax             = gArbiter.rpmEstMax;
    cur.zeroRpmSupported      = gArbiter.limits.zeroFanSupported;
    cur.zeroRpmEnable         = gArbiter.zeroRpmEnable;
    cur.zeroRpmStopTempC      = gArbiter.zeroRpmStopTempC;
    cur.zeroRpmHysteresisC    = gArbiter.zeroRpmHysteresisC;
    cur.baselineZeroStopTempC = gArbiter.baselineZeroRpmStopTempC;
    cur.pptSupported          = gArbiter.pptLimits.pptSupported;
    cur.pptActive             = gArbiter.pptActive;
    cur.pptOffsetPct          = gArbiter.pptOffsetPct;
    cur.pptMinPct             = gArbiter.pptLimits.pptMinPct;
    cur.pptMaxPct             = gArbiter.pptLimits.pptMaxPct;
    cur.pptBaselinePct        = gArbiter.baselinePptPct;
    cur.s3ReapplyCount        = gArbiter.s3ReapplyCount;
    cur.reason                = static_cast<uint32_t>(gArbiter.reason);
    cur.shownCurve            = (gArbiter.mode == FanMode::Manual || gArbiter.mode == FanMode::Override)
        ? gArbiter.activeCurve
        : gArbiter.baselineCurve;

    if (!force && gLastPublished.valid &&
        memcmp(&gLastPublished, &cur, sizeof(cur)) == 0) {
        return;
    }

    auto setU32 = [](OSDictionary *d, const char *k, uint32_t v) {
        if (OSNumber *n = OSNumber::withNumber(v, 32u)) {
            d->setObject(k, n);
            n->release();
        }
    };
    auto setS32 = [](OSDictionary *d, const char *k, int32_t v) {
        if (OSNumber *n = OSNumber::withNumber(static_cast<uint32_t>(v), 32u)) {
            d->setObject(k, n);
            n->release();
        }
    };
    auto setStr = [](OSDictionary *d, const char *k, const char *v) {
        if (OSString *s = OSString::withCString(v)) {
            d->setObject(k, s);
            s->release();
        }
    };

    if (OSDictionary *dict = OSDictionary::withCapacity(16u)) {
        setStr(dict, "mode", fan_mode_name(gArbiter.mode));
        setStr(dict, "source", fan_source_name(cur.source));
        setU32(dict, "pct", cur.pct);
        setU32(dict, "appliedMinPct", cur.appliedMinPct);
        dict->setObject("override", cur.overrideOn ? kOSBooleanTrue : kOSBooleanFalse);
        dict->setObject("allowed", cur.allowed ? kOSBooleanTrue : kOSBooleanFalse);
        dict->setObject("customCurve", cur.customCurve ? kOSBooleanTrue : kOSBooleanFalse);
        setU32(dict, "limitMinPct", cur.limitMinPct);
        setU32(dict, "limitMaxPct", cur.limitMaxPct);
        setU32(dict, "tempMinC", cur.tempMinC);
        setU32(dict, "tempMaxC", cur.tempMaxC);
        setU32(dict, "rpmEstMax", cur.rpmEstMax);
        dict->setObject("zeroRpmEnable", cur.zeroRpmEnable ? kOSBooleanTrue : kOSBooleanFalse);
        setU32(dict, "zeroRpmStopTempC", cur.zeroRpmStopTempC);
        setU32(dict, "zeroRpmHysteresisC", cur.zeroRpmHysteresisC);
        setStr(dict, "reason", fan_reason_name(gArbiter.reason));

        owner->setProperty("Garnet,Fan", dict);
        dict->release();
    }

    if (OSDictionary *odDict = OSDictionary::withCapacity(24u)) {
        char tempCsv[32] = {};
        char pwmCsv[32]  = {};
        format_u8_csv5(cur.shownCurve.tempC, tempCsv, sizeof(tempCsv));
        format_u8_csv5(cur.shownCurve.pwmPct, pwmCsv, sizeof(pwmCsv));

        odDict->setObject("allowed", cur.allowed ? kOSBooleanTrue : kOSBooleanFalse);
        odDict->setObject("pptAllowed", cur.pptAllowed ? kOSBooleanTrue : kOSBooleanFalse);
        odDict->setObject("fanCurveSupported", gArbiter.limits.fanCurveSupported ? kOSBooleanTrue : kOSBooleanFalse);
        odDict->setObject("zeroRpmSupported", cur.zeroRpmSupported ? kOSBooleanTrue : kOSBooleanFalse);
        odDict->setObject("pptSupported", cur.pptSupported ? kOSBooleanTrue : kOSBooleanFalse);
        setStr(odDict, "fanMode", fan_mode_name(gArbiter.mode));
        odDict->setObject("customCurve", cur.customCurve ? kOSBooleanTrue : kOSBooleanFalse);
        setStr(odDict, "curveTempC", tempCsv);
        setStr(odDict, "curvePwmPct", pwmCsv);
        setU32(odDict, "pwmMinPct", cur.limitMinPct);
        setU32(odDict, "pwmMaxPct", cur.limitMaxPct);
        setU32(odDict, "tempMinC", cur.tempMinC);
        setU32(odDict, "tempMaxC", cur.tempMaxC);
        odDict->setObject("zeroRpmEnable", cur.zeroRpmEnable ? kOSBooleanTrue : kOSBooleanFalse);
        setU32(odDict, "zeroRpmStopTempC", cur.zeroRpmStopTempC);
        setU32(odDict, "zeroRpmHysteresisC", cur.zeroRpmHysteresisC);
        setU32(odDict, "baselineZeroRpmStopTempC", cur.baselineZeroStopTempC);
        odDict->setObject("pptActive", cur.pptActive ? kOSBooleanTrue : kOSBooleanFalse);
        setS32(odDict, "pptOffsetPct", cur.pptOffsetPct);
        setS32(odDict, "pptMinPct", cur.pptMinPct);
        setS32(odDict, "pptMaxPct", cur.pptMaxPct);
        setS32(odDict, "pptBaselinePct", cur.pptBaselinePct);
        setU32(odDict, "s3ReapplyCount", cur.s3ReapplyCount);
        setStr(odDict, "reason", fan_reason_name(gArbiter.reason));

        owner->setProperty("Garnet,OverDrive", odDict);
        odDict->release();
    }

    gLastPublished = cur;
}

void arm_or_cancel_watchdog_locked() {
    thread_call_t call = __atomic_load_n(&gFanWatchdogCall, __ATOMIC_ACQUIRE);
    if (!call) return;

    const bool stopping = __atomic_load_n(&gFanStopping, __ATOMIC_SEQ_CST) != 0u;
    if (!stopping && gArbiter.watchdog_should_arm()) {
        if (__atomic_exchange_n(&gFanWatchdogArmed, 1u, __ATOMIC_ACQ_REL) == 0u) {
            uint64_t deadline = 0ull;
            clock_interval_to_deadline(kWatchdogPeriodMs, kMillisecondScale, &deadline);
            (void)thread_call_enter_delayed(call, deadline);
        }
    } else {
        if (__atomic_exchange_n(&gFanWatchdogArmed, 0u, __ATOMIC_ACQ_REL) != 0u) {
            (void)thread_call_cancel(call);
        }
    }
}

void rearm_watchdog_from_cb_locked() {
    thread_call_t call = __atomic_load_n(&gFanWatchdogCall, __ATOMIC_ACQUIRE);
    const bool stopping = __atomic_load_n(&gFanStopping, __ATOMIC_SEQ_CST) != 0u;
    if (call && !stopping && gArbiter.watchdog_should_arm()) {
        __atomic_store_n(&gFanWatchdogArmed, 1u, __ATOMIC_RELEASE);
        uint64_t deadline = 0ull;
        clock_interval_to_deadline(kWatchdogPeriodMs, kMillisecondScale, &deadline);
        (void)thread_call_enter_delayed(call, deadline);
    } else {
        __atomic_store_n(&gFanWatchdogArmed, 0u, __ATOMIC_RELEASE);
    }
}

// ---- SMU driver-table helpers (caller MUST hold SmuSeq) ----

kern_return_t ensure_dram_addr_smu_locked(const DeviceContext &dev, uint64_t *outMc,
                                          bool forceProgram = false) {
    const uint64_t mc = smu_driver_table_mc(dev);
    if (mc == 0ull) return kIOReturnNotReady;
    if (outMc) *outMc = mc;

    const bool cached = !forceProgram &&
                        (__atomic_load_n(&dev.smuDriverDramAddrMc, __ATOMIC_ACQUIRE) == mc);
    if (cached) return kIOReturnSuccess;

    const kern_return_t hiKr = smu_send_msg_with_param(
        dev, PPSMC::SetDriverDramAddrHigh, static_cast<uint32_t>(mc >> 32), nullptr);
    if (hiKr != kIOReturnSuccess) return hiKr;
    const kern_return_t loKr = smu_send_msg_with_param(
        dev, PPSMC::SetDriverDramAddrLow, static_cast<uint32_t>(mc & 0xFFFFFFFFull), nullptr);
    if (loKr != kIOReturnSuccess) return loKr;

    __atomic_store_n(&dev.smuDriverDramAddrMc, mc, __ATOMIC_RELEASE);
    return kIOReturnSuccess;
}

kern_return_t transfer_table_smu2dram_locked(const DeviceContext &dev, uint32_t tableId,
                                             uint64_t *outMc) {
    uint64_t mc = 0ull;
    const bool wasCached = (__atomic_load_n(&dev.smuDriverDramAddrMc, __ATOMIC_ACQUIRE) != 0ull);
    kern_return_t kr = ensure_dram_addr_smu_locked(dev, &mc, /*forceProgram=*/false);
    if (kr != kIOReturnSuccess) return kr;

    kr = smu_send_msg_with_param(dev, PPSMC::TransferTableSmu2Dram, tableId, nullptr);
    if (kr != kIOReturnSuccess && wasCached) {
        __atomic_store_n(&dev.smuDriverDramAddrMc, 0ull, __ATOMIC_RELEASE);
        kr = ensure_dram_addr_smu_locked(dev, &mc, /*forceProgram=*/true);
        if (kr != kIOReturnSuccess) return kr;
        kr = smu_send_msg_with_param(dev, PPSMC::TransferTableSmu2Dram, tableId, nullptr);
    }
    if (kr != kIOReturnSuccess) {
        __atomic_store_n(&dev.smuDriverDramAddrMc, 0ull, __ATOMIC_RELEASE);
        return kr;
    }
    if (outMc) *outMc = mc;
    return kIOReturnSuccess;
}

bool read_driver_table_bytes_locked(const DeviceContext &dev, uint64_t mc,
                                    uint32_t byteOffset, void *dst, uint32_t byteLen) {
    if ((byteOffset & 3u) != 0u || (byteLen & 3u) != 0u) return false;
    if (static_cast<uint64_t>(byteOffset) + byteLen > kSMUDriverTableSize) return false;

    const uint64_t slotOff = dev.vramBase + kSMUDriverTableVRAMOffset;
    const bool useVramSlot = (dev.vramMcBase != 0ull && dev.vramLimit != 0ull &&
                              slotOff + kSMUDriverTableSize <= dev.vramLimit &&
                              mc == dev.vramMC(slotOff));
    if (useVramSlot) {
        auto *out32 = static_cast<uint32_t *>(dst);
        const uint32_t count = byteLen >> 2;
        for (uint32_t i = 0u; i < count; ++i) {
            out32[i] = RVRAM32_via_mm(dev, slotOff + static_cast<uint64_t>(byteOffset) +
                                           static_cast<uint64_t>(i) * 4ull);
        }
        return true;
    }
    size_t tblSize = 0u;
    void *cpu = smu_driver_table_cpu(dev, &tblSize);
    if (!cpu || tblSize < static_cast<size_t>(byteOffset) + byteLen) return false;
    memcpy(dst, static_cast<const uint8_t *>(cpu) + byteOffset, byteLen);
    return true;
}

bool write_driver_table_bytes_locked(const DeviceContext &dev, uint64_t mc,
                                     uint32_t byteOffset, const void *src, uint32_t byteLen) {
    if ((byteOffset & 3u) != 0u || (byteLen & 3u) != 0u) return false;
    if (static_cast<uint64_t>(byteOffset) + byteLen > kSMUDriverTableSize) return false;

    const uint64_t slotOff = dev.vramBase + kSMUDriverTableVRAMOffset;
    const bool useVramSlot = (dev.vramMcBase != 0ull && dev.vramLimit != 0ull &&
                              slotOff + kSMUDriverTableSize <= dev.vramLimit &&
                              mc == dev.vramMC(slotOff));
    if (useVramSlot) {
        const auto *in32 = static_cast<const uint32_t *>(src);
        const uint32_t count = byteLen >> 2;
        for (uint32_t i = 0u; i < count; ++i) {
            WVRAM32_via_mm(dev, slotOff + static_cast<uint64_t>(byteOffset) +
                                static_cast<uint64_t>(i) * 4ull,
                           in32[i]);
        }
        return true;
    }
    size_t tblSize = 0u;
    void *cpu = smu_driver_table_cpu(dev, &tblSize);
    if (!cpu || tblSize < static_cast<size_t>(byteOffset) + byteLen) return false;
    memcpy(static_cast<uint8_t *>(cpu) + byteOffset, src, byteLen);
    return true;
}

// Single-attempt OVERDRIVE upload + readback verification inside caller's SmuSeq.
bool upload_and_verify_od_composite_smu_locked(const DeviceContext &dev,
                                               uint64_t mc,
                                               const OverDriveTable_t &target,
                                               bool checkFanCurve,
                                               bool checkZeroRpm,
                                               bool checkPpt,
                                               bool checkVf,
                                               bool checkGfxclkOffset,
                                               uint32_t *outReadArg) {
    if (outReadArg) *outReadArg = 0u;
    if (!write_driver_table_bytes_locked(dev, mc, 0u, &target, sizeof(target))) {
        return false;
    }

    uint32_t readArg = 0u;
    const kern_return_t upKr = smu_send_msg_with_param(
        dev, PPSMC::TransferTableDram2Smu, SMUTable::OVERDRIVE, &readArg);
    if (outReadArg) *outReadArg = readArg;
    if (upKr != kIOReturnSuccess) {
        const uint32_t errCode = ((readArg & 0xFFu) == kTableTransferFailed) ? (readArg >> 16) : 0u;
        FAN_LOG("od upload failed kr=0x%x readArg=0x%08x (%s)",
                (unsigned)upKr, readArg, od_fail_name(errCode));
        return false;
    }

    uint64_t rbMc = mc;
    if (transfer_table_smu2dram_locked(dev, SMUTable::OVERDRIVE, &rbMc) != kIOReturnSuccess) {
        FAN_LOG("od readback transfer failed");
        return false;
    }
    OverDriveTable_t actual {};
    if (!read_driver_table_bytes_locked(dev, rbMc, 0u, &actual, sizeof(actual))) {
        FAN_LOG("od readback VRAM read failed");
        return false;
    }

    const bool match = od_verify_readback_composite(
        target, actual, checkFanCurve, checkZeroRpm, checkPpt, checkVf, checkGfxclkOffset);
    if (!match) {
        FAN_LOG("od readback mismatch (wantMode=%u actualMode=%u mask=0x%x pwm=%u,%u,%u,%u,%u zero=%u/%u ppt=%d/%d vf0=%d/%d clkOff=%d/%d)",
                target.FanMode, actual.FanMode, actual.FeatureCtrlMask,
                actual.FanLinearPwmPoints[0], actual.FanLinearPwmPoints[1],
                actual.FanLinearPwmPoints[2], actual.FanLinearPwmPoints[3],
                actual.FanLinearPwmPoints[4],
                actual.FanZeroRpmEnable, actual.FanZeroRpmStopTemp,
                (int)target.Ppt, (int)actual.Ppt,
                (int)target.VoltageOffsetPerZoneBoundary[0], (int)actual.VoltageOffsetPerZoneBoundary[0],
                (int)target.GfxclkFoffset, (int)actual.GfxclkFoffset);
    }
    return match;
}

// Executes composite OVERDRIVE RMW + readback atomically under one SmuSeq hold.
IOReturn execute_od_composite_locked(const OdCompositeDesired &desired, bool *outReadbackOk) {
    if (outReadbackOk) *outReadbackOk = true;

    DeviceContext *dev = __atomic_load_n(&gFanDev, __ATOMIC_ACQUIRE);
    SMUContext    *smu = __atomic_load_n(&gFanSmu, __ATOMIC_ACQUIRE);
    if (!can_write_smu_now(dev, smu)) {
        return kIOReturnNotReady;
    }

    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;
    if (!can_write_smu_now(dev, smu)) return kIOReturnNotReady;

    // 1-2. Program/reuse DRAM slot and read live OVERDRIVE table before write.
    uint64_t mc = 0ull;
    const kern_return_t rKr = transfer_table_smu2dram_locked(*dev, SMUTable::OVERDRIVE, &mc);
    if (rKr != kIOReturnSuccess) {
        FAN_LOG("od pre-read transfer failed kr=0x%x", (unsigned)rKr);
        if (outReadbackOk) *outReadbackOk = false;
        return rKr;
    }
    OverDriveTable_t current {};
    if (!read_driver_table_bytes_locked(*dev, mc, 0u, &current, sizeof(current))) {
        if (outReadbackOk) *outReadbackOk = false;
        return kIOReturnIOError;
    }

    // 3. Encode target strictly from baseline with explicit managed feature mask.
    OverDriveTable_t target {};
    if (!od_encode_composite(gBaselineOd, gArbiter.limits, gArbiter.pptLimits, desired, &target, &gV2Limits)) {
        if (outReadbackOk) *outReadbackOk = false;
        return kIOReturnUnsupported;
    }

    const bool checkFanCurve     = (target.FeatureCtrlMask & kOdFeatureFanCurveMask) != 0u;
    const bool checkZeroRpm      = (target.FeatureCtrlMask & kOdFeatureZeroFanMask) != 0u;
    const bool checkPpt          = (target.FeatureCtrlMask & kOdFeaturePptMask) != 0u;
    const bool checkVf           = (target.FeatureCtrlMask & kOdFeatureGfxVfCurveMask) != 0u;
    const bool checkGfxclkOffset = (target.FeatureCtrlMask & kOdFeatureGfxclkMask) != 0u;

    // 4-6. Upload + readback verify; restore stock baseline on failure.
    uint32_t readArg = 0u;
    const bool ok = upload_and_verify_od_composite_smu_locked(
        *dev, mc, target, checkFanCurve, checkZeroRpm, checkPpt, checkVf, checkGfxclkOffset, &readArg);
    if (!ok) {
        if (desired.fanManualCurve || desired.zeroRpmOverride || desired.pptActive ||
            desired.vfActive || desired.gfxclkOffsetActive) {
            OdCompositeDesired stock {};
            stock.includePptMask    = gArbiter.pptLimits.pptSupported && checkPpt;
            stock.includeVfMask     = gV2Limits.vfSupported && checkVf;
            stock.includeGfxclkMask = gV2Limits.gfxclkOffsetSupported && checkGfxclkOffset;
            OverDriveTable_t fallback {};
            if (od_encode_composite(gBaselineOd, gArbiter.limits, gArbiter.pptLimits, stock, &fallback, &gV2Limits)) {
                (void)upload_and_verify_od_composite_smu_locked(
                    *dev, mc, fallback,
                    (fallback.FeatureCtrlMask & kOdFeatureFanCurveMask) != 0u,
                    (fallback.FeatureCtrlMask & kOdFeatureZeroFanMask) != 0u,
                    (fallback.FeatureCtrlMask & kOdFeaturePptMask) != 0u,
                    (fallback.FeatureCtrlMask & kOdFeatureGfxVfCurveMask) != 0u,
                    (fallback.FeatureCtrlMask & kOdFeatureGfxclkMask) != 0u,
                    nullptr);
            }
        }
        if (outReadbackOk) *outReadbackOk = false;
        return kIOReturnIOError;
    }

    return kIOReturnSuccess;
}

static_assert(kFanWriteOk == kIOReturnSuccess && kFanWriteNoResources == kIOReturnNoResources &&
              kFanWriteIoError == kIOReturnIOError && kFanWriteBusy == kIOReturnBusy &&
              kFanWriteNotReady == kIOReturnNotReady, "IOKit return codes");

IOReturn commit_od_locked(const FanArbiter &before, const OdCompositeDesired &desired) {
    OdCompositeDesired full = desired;
    if ((!full.includeVfMask && !full.vfActive && gVfActive) ||
        (!full.includeGfxclkMask && !full.gfxclkOffsetActive && gGfxclkOffsetActive)) {
        attach_active_v2_to_composite(&full, false, false);
    }
    return fan_commit_write(gArbiter, before, [&full](bool *readbackOk) {
        return execute_od_composite_locked(full, readbackOk);
    });
}

// Returns a closed client's leased settings to stock. If the SMU is busy the watchdog tries again.
void release_lease_locked(uint64_t ownerId, bool canWrite) {
    const FanArbiter before = gArbiter;
    FanAction action = FanAction::None;
    bool resetPpt = false;
    gArbiter.on_client_close(ownerId, canWrite, &action, &resetPpt);
    if (action == FanAction::None) return;
    if (fan_write_busy(commit_od_locked(before, gArbiter.build_composite_desired(resetPpt)))) {
        gArbiter.pendingReleaseOwner = ownerId;
    }
}

IOReturn validation_error_to_ioreturn(OdValidationError err) {
    switch (err) {
    case OdValidationError::Ok:
        return kIOReturnSuccess;
    case OdValidationError::AdminRequired:
        return kIOReturnNotPrivileged;
    case OdValidationError::Unsupported:
    case OdValidationError::ZeroRpmUnsupported:
    case OdValidationError::PptUnsupported:
        return kIOReturnUnsupported;
    default:
        return kIOReturnBadArgument;
    }
}

void fan_watchdog_cb(thread_call_param_t, thread_call_param_t) {
    __atomic_fetch_add(&gFanWatchdogInFlight, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gFanWatchdogArmed, 0u, __ATOMIC_RELEASE);

    if (__atomic_load_n(&gFanStopping, __ATOMIC_SEQ_CST) == 0u) {
        // Trigger demand-driven telemetry refresh outside gFanLock / SmuSeq.
        GarnetTelemetryV2 v2 {};
        GarnetTelemetryV3 v3 {};
        const int32_t v2Rc = telemetry_v2_read(&v2);
        (void)telemetry_v3_read(&v3);

        // SMU metrics populate CORE_CLOCK/FAN_PCT in addition to TEMP; THM fallback never does.
        const bool smuSampleFresh =
            (v2Rc == static_cast<int32_t>(kIOReturnSuccess)) &&
            ((v2.valid_mask & GARNET_TELEM2_TEMP) != 0u) &&
            ((v2.valid_mask & (GARNET_TELEM2_CORE_CLOCK | GARNET_TELEM2_FAN_PCT)) != 0u);

        const bool edgeV = (v2.valid_mask & GARNET_TELEM2_TEMP) != 0u;
        const bool hotV  = (v3.valid_mask & GARNET_TELEM3_HOTSPOT_TEMP) != 0u;
        const bool vramV = (v3.valid_mask & GARNET_TELEM3_VRAM_TEMP) != 0u;
        const uint64_t nowNs = fan_now_ns();

        if (IOLock *lk = __atomic_load_n(&gFanLock, __ATOMIC_ACQUIRE)) {
            IOLockLock(lk);
            if (__atomic_load_n(&gFanStopping, __ATOMIC_SEQ_CST) == 0u) {
                if ((v2.valid_mask & GARNET_TELEM2_FAN_RPM) != 0u) {
                    const uint32_t pwm = (v2.valid_mask & GARNET_TELEM2_FAN_PCT) ? v2.fan_pct : 0u;
                    gArbiter.note_observed_rpm(v2.fan_rpm, pwm);
                }

                DeviceContext *dev = __atomic_load_n(&gFanDev, __ATOMIC_ACQUIRE);
                SMUContext    *smu = __atomic_load_n(&gFanSmu, __ATOMIC_ACQUIRE);
                const bool canWrite = can_write_smu_now(dev, smu);

                if (n1c_hung()) {
                    gArbiter.on_power_event(PowerEvent::Hung);
                } else {
                    if (canWrite && gArbiter.pendingReleaseOwner != 0ull) {
                        release_lease_locked(gArbiter.pendingReleaseOwner, canWrite);
                    }
                    const FanArbiter before = gArbiter;
                    FanAction action = FanAction::None;
                    OdFanCurve curve {};
                    gArbiter.on_watchdog_tick(nowNs, smuSampleFresh,
                                              edgeV, v2.temp_c,
                                              hotV, v3.hotspot_temp_c,
                                              vramV, v3.vram_temp_c,
                                              canWrite, &action, &curve);
                    if (action != FanAction::None) {
                        // If the SMU is busy the next tick reaches the same decision again.
                        (void)commit_od_locked(before, gArbiter.build_composite_desired());
                    }
                }
                sync_seqlock_locked();
                publish_registry_locked();
                rearm_watchdog_from_cb_locked();
            }
            IOLockUnlock(lk);
        }
    }

    __atomic_fetch_sub(&gFanWatchdogInFlight, 1u, __ATOMIC_RELEASE);
}

void fan_async_req_cb(thread_call_param_t, thread_call_param_t) {
    __atomic_fetch_add(&gFanAsyncInFlight, 1u, __ATOMIC_SEQ_CST);
    for (;;) {
        if (__atomic_load_n(&gFanStopping, __ATOMIC_SEQ_CST) != 0u) break;
        const uint64_t packed = __atomic_exchange_n(&gFanPendingSmcReq, 0ull, __ATOMIC_ACQ_REL);
        if (packed == 0ull) break;

        RDNA4FanRequest req {};
        req.version = RDNA4_FAN_ABI_VERSION;
        req.mode    = static_cast<uint32_t>((packed >> 16) & 0xFFFFull);
        req.pct     = static_cast<uint32_t>(packed & 0xFFFFull);
        req.flags   = 0u;
        const uint32_t src = static_cast<uint32_t>((packed >> 32) & 0xFFFFull);
        (void)fan_set_request(req, src, /*ownerId=*/0ull);
    }
    __atomic_fetch_sub(&gFanAsyncInFlight, 1u, __ATOMIC_RELEASE);
}

// Runs asynchronously outside Rank 1..4 locks when a GPU hang or reset occurs:
// reverts non-stock OD V2 settings to stock and persists TRIPPED rollback state.
void od_reset_rollback_cb(thread_call_param_t, thread_call_param_t) {
    __atomic_fetch_add(&gOdResetInFlight, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&gFanStopping, __ATOMIC_SEQ_CST) == 0u) {
        if (IOLock *lk = __atomic_load_n(&gFanLock, __ATOMIC_ACQUIRE)) {
            garnet_od_rb::PersistedMarker markerToWrite {};
            bool writeNvram = false;
            DeviceContext *devToReset = nullptr;
            IOLockLock(lk);
            const bool tripped = gRollback.on_gpu_reset(&writeNvram);
            if (tripped || any_non_stock_v2_active_locked()) {
                const bool hadVf  = gVfActive;
                const bool hadClk = gGfxclkOffsetActive;
                gVfActive           = false;
                gGfxclkOffsetActive = false;
                gGfxclkOffsetMhz    = 0;
                gSoftMinMhz         = 0u;
                gSoftMaxMhz         = 0u;
                for (uint32_t i = 0u; i < kNumOdVfCurvePoints; ++i) gVfOffsetMv[i] = 0;
                devToReset = __atomic_load_n(&gFanDev, __ATOMIC_ACQUIRE);
                if (gArbiter.baselineValid && (hadVf || hadClk)) {
                    OdCompositeDesired stock = gArbiter.build_composite_desired();
                    attach_active_v2_to_composite(&stock, hadVf, hadClk);
                    bool rbOk = true;
                    (void)execute_od_composite_locked(stock, &rbOk);
                }
                FAN_LOG("od-v2: GPU reset triggered automatic stock rollback");
            }
            if (writeNvram) {
                markerToWrite = gRollback.desired_marker();
                gRollback.note_nvram_committed(markerToWrite);
            }
            IOLockUnlock(lk);
            if (devToReset) {
                (void)smu_set_user_soft_gfxclk_range(*devToReset, 0u, 0u);
            }
            if (writeNvram) {
                od_nvram_write_marker(markerToWrite);
            }
        }
    }
    __atomic_fetch_sub(&gOdResetInFlight, 1u, __ATOMIC_RELEASE);
}

} // namespace

void fan_init(IOService *owner, DeviceContext &dev, SMUContext &smu) {
    if (!ensure_fan_lock()) return;

    uint32_t fanctlArg = 1u;
    const bool fanctlPresent = PE_parse_boot_argn("garnet-fanctl", &fanctlArg, sizeof(fanctlArg));
    const bool bootEnabled = fanctl_boot_enabled(fanctlPresent, fanctlArg);

    uint32_t odArg = 1u;
    const bool odPresent = PE_parse_boot_argn("garnet-od", &odArg, sizeof(odArg));
    const bool odKillSwitch = !garnet_od_rb::od_v2_boot_enabled(odPresent, odArg);

    garnet_od_rb::PersistedMarker bootDiskMarker {};
    bool doBootNvramInit = false;
    {
        IOLock *lk0 = __atomic_load_n(&gFanLock, __ATOMIC_ACQUIRE);
        IOLockLock(lk0);
        doBootNvramInit = !gRollbackBooted;
        IOLockUnlock(lk0);
    }
    if (doBootNvramInit) {
        bootDiskMarker = od_nvram_read_marker();
    }

    IOLock *lk = __atomic_load_n(&gFanLock, __ATOMIC_ACQUIRE);
    IOLockLock(lk);

    garnet_od_rb::PersistedMarker bootNvramOut {};
    bool bootWriteNvram = false;
    if (!gRollbackBooted) {
        gRollbackBooted = true;
        gRollback.on_boot(odKillSwitch, bootDiskMarker, &bootWriteNvram);
        if (bootWriteNvram) {
            bootNvramOut = gRollback.desired_marker();
            gRollback.note_nvram_committed(bootNvramOut);
        }
        if (odKillSwitch) {
            FAN_LOG("od-v2: disabled via garnet-od=0 kill-switch");
        } else if (gRollback.state == RDNA4_OD_ROLLBACK_TRIPPED) {
            FAN_LOG("od-v2: rollback TRIPPED on boot (reason=%u unclean=%u)",
                    gRollback.reason, gRollback.uncleanBootCount);
        }
    }

    __atomic_store_n(&gFanStopping, 0u, __ATOMIC_RELEASE);
    if (owner != nullptr) {
        __atomic_store_n(&gFanOwner, owner, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&gFanDev, &dev, __ATOMIC_RELEASE);
    __atomic_store_n(&gFanSmu, &smu, __ATOMIC_RELEASE);

    if (__atomic_load_n(&gFanWatchdogCall, __ATOMIC_ACQUIRE) == nullptr) {
        thread_call_t c = thread_call_allocate(&fan_watchdog_cb, nullptr);
        __atomic_store_n(&gFanWatchdogCall, c, __ATOMIC_RELEASE);
    }
    if (__atomic_load_n(&gFanAsyncReqCall, __ATOMIC_ACQUIRE) == nullptr) {
        thread_call_t c = thread_call_allocate(&fan_async_req_cb, nullptr);
        __atomic_store_n(&gFanAsyncReqCall, c, __ATOMIC_RELEASE);
    }
    if (__atomic_load_n(&gOdResetRollbackCall, __ATOMIC_ACQUIRE) == nullptr) {
        thread_call_t c = thread_call_allocate(&od_reset_rollback_cb, nullptr);
        __atomic_store_n(&gOdResetRollbackCall, c, __ATOMIC_RELEASE);
    }

    OdFanLimits limits {};
    OdPptLimits pptLimits {};
    OdV2Limits  v2Limits  {};
    OverDriveTable_t base {};
    uint32_t ifVer = 0u;
    const uint32_t smuVerId = smu_ver_to_od_id(smu_version_from_device(dev));
    bool hwOk = false;
    FanReason failReason = FanReason::SmuOffline;

    if (!bootEnabled) {
        failReason = FanReason::DisabledBootArg;
        FAN_LOG("init: disabled via garnet-fanctl=0");
    } else if (!dev.smuOnline || smu.sleepPending || smu.wakeUnverified ||
               dev.graphicsPowerQuarantined() || n1c_hung()) {
        failReason = n1c_hung() ? FanReason::Hung : FanReason::SmuOffline;
    } else {
        SmuSeq seq;
        if (!seq.held) {
            failReason = FanReason::SmuOffline;
        } else {
            ifVer = dev.smuDriverIfVersion;
            if (ifVer == 0u) {
                (void)smu_get_driver_if_version(dev, &ifVer);
            }
            uint32_t maxOff = 0u;
            const uint32_t minOff = od_limits_offset_in_pptable_for_smu(ifVer, smuVerId, &maxOff);
            if (minOff == 0u) {
                failReason = FanReason::UnverifiedIfVersion;
                FAN_LOG("init: fail-closed unverified driver_if_version=0x%x smuVer=%u", ifVer, smuVerId);
            } else {
                uint64_t mc = 0ull;
                const kern_return_t ppKr = transfer_table_smu2dram_locked(dev, SMUTable::COMBO_PPTABLE, &mc);
                if (ppKr != kIOReturnSuccess) {
                    failReason = FanReason::PptableReadFailed;
                    FAN_LOG("init: COMBO_PPTABLE transfer failed kr=0x%x", (unsigned)ppKr);
                } else {
                    uint8_t hdr[kComboPptableHeaderBytes] = {};
                    OverDriveLimits_t minLim {};
                    OverDriveLimits_t maxLim {};
                    const bool hdrOk = read_driver_table_bytes_locked(dev, mc, 0u, hdr, sizeof(hdr));
                    uint16_t pmfwOff = 0u, skuOff = 0u, skuSize = 0u;
                    if (!hdrOk || !od_pptable_header_consistent(hdr, sizeof(hdr), &pmfwOff, &skuOff, &skuSize)) {
                        failReason = FanReason::PptableLayoutMismatch;
                        FAN_LOG("init: COMBO_PPTABLE layout mismatch if=0x%x pmfwOff=%u skuOff=%u skuSize=%u",
                                ifVer, pmfwOff, skuOff, skuSize);
                    } else if (!read_driver_table_bytes_locked(dev, mc, minOff, &minLim, sizeof(minLim)) ||
                               !read_driver_table_bytes_locked(dev, mc, maxOff, &maxLim, sizeof(maxLim))) {
                        failReason = FanReason::PptableReadFailed;
                        FAN_LOG("init: failed reading OverDriveLimitsBasicMin/Max");
                    } else {
                        const bool fanOk = od_parse_fan_limits(minLim, maxLim, &limits);
                        const bool pptOk = od_parse_ppt_limits(minLim, maxLim, &pptLimits);
                        (void)od_parse_v2_limits(minLim, maxLim, &v2Limits);
                        if (!fanOk && !pptOk && !v2Limits.vfSupported && !v2Limits.gfxclkOffsetSupported) {
                            failReason = FanReason::OdUnsupported;
                            FAN_LOG("init: OD fan+ppt unsupported maskMin=0x%x maskMax=0x%x pwm=%u..%u temp=%u..%u ppt=%d..%d",
                                    minLim.FeatureCtrlMask, maxLim.FeatureCtrlMask,
                                    limits.pwmMin, limits.pwmMax, limits.tempMin, limits.tempMax,
                                    (int)pptLimits.pptMinPct, (int)pptLimits.pptMaxPct);
                        } else {
                            uint64_t odMc = 0ull;
                            const kern_return_t odKr = transfer_table_smu2dram_locked(dev, SMUTable::OVERDRIVE, &odMc);
                            if (odKr != kIOReturnSuccess ||
                                !read_driver_table_bytes_locked(dev, odMc, 0u, &base, sizeof(base))) {
                                failReason = FanReason::OdReadFailed;
                                FAN_LOG("init: OVERDRIVE baseline read failed kr=0x%x", (unsigned)odKr);
                            } else {
                                gBaselineOd = base;
                                gV2Limits   = v2Limits;
                                hwOk = true;
                                FAN_LOG("init: OK smu=%u if=0x%x skuOff=%u skuSz=%u mask=0x%x pwm=%u..%u%% temp=%u..%uC "
                                        "zeroFan=%u ppt=%u(%d..%d%%) baseMode=%u baseMask=0x%x zeroEn=%u stopT=%u basePpt=%d",
                                        smuVerId, ifVer, skuOff, skuSize, maxLim.FeatureCtrlMask,
                                        limits.pwmMin, limits.pwmMax, limits.tempMin, limits.tempMax,
                                        limits.zeroFanSupported ? 1u : 0u,
                                        pptLimits.pptSupported ? 1u : 0u,
                                        (int)pptLimits.pptMinPct, (int)pptLimits.pptMaxPct,
                                        base.FanMode, base.FeatureCtrlMask,
                                        base.FanZeroRpmEnable, base.FanZeroRpmStopTemp, (int)base.Ppt);
                            }
                        }
                    }
                }
            }
        }
    }

    gArbiter.reset_init_od(bootEnabled, hwOk, failReason, limits, pptLimits, base, ifVer, smuVerId);

    // Safe S3-resume re-apply for persistent non-lease custom OD profiles.
    if (hwOk && bootEnabled) {
        OdCompositeDesired reapply {};
        const bool canWrite = can_write_smu_now(&dev, &smu);
        const FanArbiter before = gArbiter;
        if (gArbiter.plan_s3_reapply(fan_now_ns(), canWrite, &reapply)) {
            const IOReturn kr = commit_od_locked(before, reapply);
            FAN_LOG("s3-resume: reapply kr=0x%x customCurve=%u zeroEn=%u stopT=%u pptActive=%u ppt=%d%%",
                    (unsigned)kr,
                    gArbiter.customCurveActive ? 1u : 0u,
                    gArbiter.zeroRpmEnable ? 1u : 0u,
                    gArbiter.zeroRpmStopTempC,
                    gArbiter.pptActive ? 1u : 0u,
                    (int)gArbiter.pptOffsetPct);
        }
    }

    arm_or_cancel_watchdog_locked();
    sync_seqlock_locked();
    publish_registry_locked(/*force=*/true);
    IOLockUnlock(lk);

    // Query live GFXCLK DPM floor/ceiling outside gFanLock / SmuSeq.
    uint32_t dpmMin = 0u, dpmMax = 0u;
    if (smu_query_dpm_min_mhz(dev, PPCLK::GFXCLK, &dpmMin) &&
        smu_query_dpm_max_mhz(dev, PPCLK::GFXCLK, &dpmMax) &&
        dpmMin <= dpmMax) {
        IOLockLock(lk);
        gDpmMinMhz = static_cast<uint16_t>(dpmMin);
        gDpmMaxMhz = static_cast<uint16_t>(dpmMax);
        IOLockUnlock(lk);
    }
    if (bootWriteNvram) {
        od_nvram_write_marker(bootNvramOut);
    }
}

void fan_on_power_event(PowerEvent ev) {
    IOLock *lk = __atomic_load_n(&gFanLock, __ATOMIC_ACQUIRE);
    if (!lk) {
        gArbiter.on_power_event(ev);
        return;
    }
    bool scheduleRollback = false;
    bool writeShutdownNvram = false;
    garnet_od_rb::PersistedMarker shutdownMarker {};
    IOLockLock(lk);
    gArbiter.on_power_event(ev);
    if (ev == PowerEvent::Hung && (gRollback.state == RDNA4_OD_ROLLBACK_ARMED || any_non_stock_v2_active_locked())) {
        scheduleRollback = true;
    } else if (ev == PowerEvent::S5Shutdown) {
        gRollback.on_clean_shutdown(&writeShutdownNvram);
        if (writeShutdownNvram) {
            shutdownMarker = gRollback.desired_marker();
            gRollback.note_nvram_committed(shutdownMarker);
        }
    }
    arm_or_cancel_watchdog_locked();
    sync_seqlock_locked();
    publish_registry_locked();
    IOLockUnlock(lk);

    if (scheduleRollback && __atomic_load_n(&gFanStopping, __ATOMIC_SEQ_CST) == 0u) {
        if (thread_call_t c = __atomic_load_n(&gOdResetRollbackCall, __ATOMIC_ACQUIRE)) {
            (void)thread_call_enter(c);
        }
    }
    if (writeShutdownNvram) {
        od_nvram_write_marker(shutdownMarker);
    }
}

void fan_restore_auto() {
    IOLock *lk = __atomic_load_n(&gFanLock, __ATOMIC_ACQUIRE);
    if (!lk) return;

    DeviceContext *dev = nullptr;
    bool writeNvram = false;
    garnet_od_rb::PersistedMarker shutdownMarker {};
    IOLockLock(lk);
    dev = __atomic_load_n(&gFanDev, __ATOMIC_ACQUIRE);
    const bool needRestore = (gArbiter.mode != FanMode::Auto || gArbiter.zeroRpmOverride ||
                              gArbiter.pptActive || gVfActive || gGfxclkOffsetActive);
    const bool hadPpt = gArbiter.pptActive && gArbiter.pptLimits.pptSupported;
    const bool hadVf  = gVfActive && gV2Limits.vfSupported;
    const bool hadClk = gGfxclkOffsetActive && gV2Limits.gfxclkOffsetSupported;
    if (needRestore && gArbiter.baselineValid) {
        OdCompositeDesired stock {};
        stock.includePptMask    = hadPpt;
        stock.includeVfMask     = hadVf;
        stock.includeGfxclkMask = hadClk;
        bool rbOk = true;
        const IOReturn kr = execute_od_composite_locked(stock, &rbOk);
        FAN_LOG("stop: restore stock AUTO/PPT/ODv2 kr=0x%x readback=%u", (unsigned)kr, rbOk ? 1u : 0u);
    }
    gVfActive           = false;
    gGfxclkOffsetActive = false;
    gGfxclkOffsetMhz    = 0;
    gSoftMinMhz         = 0u;
    gSoftMaxMhz         = 0u;
    for (uint32_t i = 0u; i < kNumOdVfCurvePoints; ++i) gVfOffsetMv[i] = 0;
    gRollback.on_clean_shutdown(&writeNvram);
    if (writeNvram) {
        shutdownMarker = gRollback.desired_marker();
        gRollback.note_nvram_committed(shutdownMarker);
    }
    gArbiter.mode               = FanMode::Auto;
    gArbiter.userPct            = 0u;
    gArbiter.appliedMinPct      = 0u;
    gArbiter.customCurveActive  = false;
    gArbiter.activeCurve        = gArbiter.baselineCurve;
    gArbiter.zeroRpmOverride    = false;
    gArbiter.zeroRpmEnable      = (gArbiter.baselineZeroRpmEnable != 0u);
    gArbiter.zeroRpmStopTempC   = gArbiter.baselineZeroRpmStopTempC;
    gArbiter.zeroRpmHysteresisC = 0u;
    gArbiter.pptActive          = false;
    gArbiter.pptOffsetPct       = gArbiter.baselinePptPct;
    gArbiter.hasLease           = false;
    gArbiter.leaseIncludesPpt   = false;
    gArbiter.leaseOwnerId       = 0ull;
    gArbiter.overrideThermal    = false;
    gArbiter.overrideStale      = false;
    gArbiter.savedS3Profile     = S3RestoreProfile {};
    arm_or_cancel_watchdog_locked();
    sync_seqlock_locked();
    publish_registry_locked();
    IOLockUnlock(lk);

    if (dev) {
        (void)smu_set_user_soft_gfxclk_range(*dev, 0u, 0u);
    }
    if (writeNvram) {
        od_nvram_write_marker(shutdownMarker);
    }
}

void fan_teardown() {
    __atomic_store_n(&gFanStopping, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gFanPendingSmcReq, 0ull, __ATOMIC_RELEASE);

    thread_call_t rb = __atomic_exchange_n(&gOdResetRollbackCall, static_cast<thread_call_t>(nullptr), __ATOMIC_ACQ_REL);
    if (rb) {
        // thread_call_cancel_wait is private to Apple kexts; an AuxKC that imports it does not link.
        (void)thread_call_cancel(rb);
        for (uint32_t ms = 0u; ms < 2000u; ++ms) {
            if (__atomic_load_n(&gOdResetInFlight, __ATOMIC_SEQ_CST) == 0u) break;
            IOSleep(1);
        }
        (void)thread_call_free(rb);
    }

    thread_call_t wd = __atomic_exchange_n(&gFanWatchdogCall, static_cast<thread_call_t>(nullptr), __ATOMIC_ACQ_REL);
    if (wd) {
        __atomic_store_n(&gFanWatchdogArmed, 0u, __ATOMIC_RELEASE);
        (void)thread_call_cancel(wd);
        for (uint32_t ms = 0u; ms < 2000u; ++ms) {
            if (__atomic_load_n(&gFanWatchdogInFlight, __ATOMIC_SEQ_CST) == 0u) break;
            IOSleep(1);
        }
        (void)thread_call_free(wd);
    }

    thread_call_t rq = __atomic_exchange_n(&gFanAsyncReqCall, static_cast<thread_call_t>(nullptr), __ATOMIC_ACQ_REL);
    if (rq) {
        (void)thread_call_cancel(rq);
        for (uint32_t ms = 0u; ms < 2000u; ++ms) {
            if (__atomic_load_n(&gFanAsyncInFlight, __ATOMIC_SEQ_CST) == 0u) break;
            IOSleep(1);
        }
        (void)thread_call_free(rq);
    }

    if (IOLock *lk = __atomic_load_n(&gFanLock, __ATOMIC_ACQUIRE)) {
        IOLockLock(lk);
        __atomic_store_n(&gFanOwner, static_cast<IOService *>(nullptr), __ATOMIC_RELEASE);
        __atomic_store_n(&gFanDev, static_cast<DeviceContext *>(nullptr), __ATOMIC_RELEASE);
        __atomic_store_n(&gFanSmu, static_cast<SMUContext *>(nullptr), __ATOMIC_RELEASE);
        memset(&gLastPublished, 0, sizeof(gLastPublished));
        GarnetFanState empty {};
        fan_seqlock_write(gFanSeqlock, empty);
        IOLockUnlock(lk);
    }
}

IOReturn fan_get_state(RDNA4FanState *out) {
    if (!out) return kIOReturnBadArgument;
    *out = RDNA4FanState {};

    GarnetTelemetryV2 v2 {};
    (void)telemetry_v2_read(&v2);
    const uint32_t liveRpm = (v2.valid_mask & GARNET_TELEM2_FAN_RPM) ? v2.fan_rpm : 0u;
    const uint32_t livePwm = (v2.valid_mask & GARNET_TELEM2_FAN_PCT) ? v2.fan_pct : 0u;

    IOLock *lk = __atomic_load_n(&gFanLock, __ATOMIC_ACQUIRE);
    if (!lk) {
        out->version = RDNA4_FAN_ABI_VERSION;
        out->reason  = static_cast<uint32_t>(FanReason::SmuOffline);
        return kIOReturnSuccess;
    }

    IOLockLock(lk);
    if ((v2.valid_mask & GARNET_TELEM2_FAN_RPM) != 0u) {
        gArbiter.note_observed_rpm(liveRpm, livePwm);
        sync_seqlock_locked();
    }
    *out = gArbiter.to_uc_state(liveRpm, livePwm);
    IOLockUnlock(lk);
    return kIOReturnSuccess;
}

IOReturn fan_set_request(const RDNA4FanRequest &req, uint32_t source, uint64_t ownerId) {
    if (req.version != RDNA4_FAN_ABI_VERSION &&
        req.version != 7u &&
        req.version != RDNA4_UC_ABI_VERSION) {
        return kIOReturnBadArgument;
    }
    if (req.mode != RDNA4_FAN_MODE_AUTO && req.mode != RDNA4_FAN_MODE_MANUAL) {
        return kIOReturnBadArgument;
    }
    if (req.pct > 100u) return kIOReturnBadArgument;
    if ((req.flags & ~(RDNA4_FAN_FLAG_LEASE | RDNA4_FAN_FLAG_SOURCE_APP)) != 0u) {
        return kIOReturnBadArgument;
    }

    IOLock *lk = __atomic_load_n(&gFanLock, __ATOMIC_ACQUIRE);
    if (!lk || __atomic_load_n(&gFanStopping, __ATOMIC_SEQ_CST) != 0u) {
        return kIOReturnNotReady;
    }

    const uint64_t nowNs = fan_now_ns();
    const bool lease = (req.flags & RDNA4_FAN_FLAG_LEASE) != 0u;

    IOLockLock(lk);
    DeviceContext *dev = __atomic_load_n(&gFanDev, __ATOMIC_ACQUIRE);
    SMUContext    *smu = __atomic_load_n(&gFanSmu, __ATOMIC_ACQUIRE);
    const bool canWrite = can_write_smu_now(dev, smu);

    const FanArbiter before = gArbiter;
    FanAction action = FanAction::None;
    OdFanCurve curve {};
    const bool accepted = gArbiter.request_set(req.mode, req.pct, source, lease, ownerId,
                                               nowNs, canWrite, &action, &curve);
    if (!accepted) {
        const IOReturn rc = (!gArbiter.bootEnabled || !gArbiter.allowed)
            ? kIOReturnNotPermitted
            : kIOReturnNotReady;
        IOLockUnlock(lk);
        return rc;
    }

    IOReturn kr = kIOReturnSuccess;
    if (action != FanAction::None) {
        kr = commit_od_locked(before, gArbiter.build_composite_desired());
    }

    arm_or_cancel_watchdog_locked();
    sync_seqlock_locked();
    publish_registry_locked();
    IOLockUnlock(lk);
    return kr;
}

IOReturn od_get_state(RDNA4OdState *out) {
    if (!out) return kIOReturnBadArgument;
    *out = RDNA4OdState {};

    GarnetTelemetryV2 v2 {};
    GarnetTelemetryV3 v3 {};
    (void)telemetry_v2_read(&v2);
    (void)telemetry_v3_read(&v3);
    const uint32_t liveRpm = (v2.valid_mask & GARNET_TELEM2_FAN_RPM) ? v2.fan_rpm : 0u;
    const uint32_t livePwm = (v2.valid_mask & GARNET_TELEM2_FAN_PCT) ? v2.fan_pct : 0u;
    const uint32_t boardW  = (v2.valid_mask & GARNET_TELEM2_TOTAL_POWER) ? v2.total_power_w : 0u;
    const uint32_t socketW = (v3.valid_mask & GARNET_TELEM3_SOCKET_POWER) ? v3.socket_power_w : 0u;

    IOLock *lk = __atomic_load_n(&gFanLock, __ATOMIC_ACQUIRE);
    if (!lk) {
        out->version = RDNA4_OD_ABI_VERSION;
        out->reason  = static_cast<uint32_t>(FanReason::SmuOffline);
        return kIOReturnSuccess;
    }

    IOLockLock(lk);
    if ((v2.valid_mask & GARNET_TELEM2_FAN_RPM) != 0u) {
        gArbiter.note_observed_rpm(liveRpm, livePwm);
        sync_seqlock_locked();
    }
    *out = gArbiter.to_od_state(liveRpm, livePwm, socketW, boardW);
    IOLockUnlock(lk);
    return kIOReturnSuccess;
}

IOReturn od_set_request(const RDNA4OdRequest &req, uint32_t source,
                        bool hasAdminPrivilege, uint64_t ownerId) {
    if (!od_check_admin_privilege(hasAdminPrivilege)) {
        return kIOReturnNotPrivileged;
    }

    IOLock *lk = __atomic_load_n(&gFanLock, __ATOMIC_ACQUIRE);
    if (!lk || __atomic_load_n(&gFanStopping, __ATOMIC_SEQ_CST) != 0u) {
        return kIOReturnNotReady;
    }

    const uint64_t nowNs = fan_now_ns();

    IOLockLock(lk);
    DeviceContext *dev = __atomic_load_n(&gFanDev, __ATOMIC_ACQUIRE);
    SMUContext    *smu = __atomic_load_n(&gFanSmu, __ATOMIC_ACQUIRE);
    const bool canWrite = can_write_smu_now(dev, smu);

    const FanArbiter before = gArbiter;
    bool needsWrite = false;
    OdCompositeDesired desired {};
    OdValidationError valErr = OdValidationError::Ok;
    const bool accepted = gArbiter.request_od_set(
        req, source, hasAdminPrivilege, ownerId, nowNs, canWrite,
        &needsWrite, &desired, &valErr);
    if (!accepted) {
        IOReturn rc = validation_error_to_ioreturn(valErr);
        if (valErr == OdValidationError::Unsupported) {
            if (!gArbiter.bootEnabled || !gArbiter.allowed) {
                rc = kIOReturnNotPermitted;
            } else if (!canWrite || gArbiter.suspended || !gArbiter.baselineValid) {
                rc = kIOReturnNotReady;
            }
        }
        IOLockUnlock(lk);
        return rc;
    }

    IOReturn kr = kIOReturnSuccess;
    if (needsWrite) {
        kr = commit_od_locked(before, desired);
    }

    arm_or_cancel_watchdog_locked();
    sync_seqlock_locked();
    publish_registry_locked();
    IOLockUnlock(lk);
    return kr;
}

void fan_on_client_close(uint64_t ownerId) {
    if (ownerId == 0ull) return;
    IOLock *lk = __atomic_load_n(&gFanLock, __ATOMIC_ACQUIRE);
    if (!lk || __atomic_load_n(&gFanStopping, __ATOMIC_SEQ_CST) != 0u) return;

    IOLockLock(lk);
    DeviceContext *dev = __atomic_load_n(&gFanDev, __ATOMIC_ACQUIRE);
    SMUContext    *smu = __atomic_load_n(&gFanSmu, __ATOMIC_ACQUIRE);
    release_lease_locked(ownerId, can_write_smu_now(dev, smu));
    arm_or_cancel_watchdog_locked();
    sync_seqlock_locked();
    publish_registry_locked();
    IOLockUnlock(lk);
}

int32_t fan_smc_read_state(GarnetFanState *out) {
    if (!out) return static_cast<int32_t>(kIOReturnBadArgument);
    *out = GarnetFanState {};
    if (!fan_seqlock_read(gFanSeqlock, out) || out->valid == 0u) {
        return static_cast<int32_t>(kIOReturnNotReady);
    }
    return static_cast<int32_t>(kIOReturnSuccess);
}

int32_t fan_smc_request_async(uint32_t mode, uint32_t pct, uint32_t source) {
    if ((mode != GARNET_FAN_MODE_AUTO && mode != GARNET_FAN_MODE_MANUAL) || pct > 100u) {
        return static_cast<int32_t>(kIOReturnBadArgument);
    }
    if (__atomic_load_n(&gFanStopping, __ATOMIC_SEQ_CST) != 0u) {
        return static_cast<int32_t>(kIOReturnNotReady);
    }
    thread_call_t call = __atomic_load_n(&gFanAsyncReqCall, __ATOMIC_ACQUIRE);
    if (!call) return static_cast<int32_t>(kIOReturnNotReady);

    const uint64_t packed =
        (1ull << 63) |
        (static_cast<uint64_t>(source & 0xFFFFu) << 32) |
        (static_cast<uint64_t>(mode & 0xFFFFu) << 16) |
        static_cast<uint64_t>(pct & 0xFFFFu);
    __atomic_store_n(&gFanPendingSmcReq, packed, __ATOMIC_RELEASE);
    (void)thread_call_enter(call);
    return static_cast<int32_t>(kIOReturnSuccess);
}

IOReturn od_v2_get_state(RDNA4OdStateV2 *out) {
    if (!out) return kIOReturnBadArgument;
    *out = RDNA4OdStateV2 {};

    const IOReturn baseKr = od_get_state(&out->base);
    if (baseKr != kIOReturnSuccess) return baseKr;
    out->base.version = RDNA4_OD_V2_ABI_VERSION;

    IOLock *lk = __atomic_load_n(&gFanLock, __ATOMIC_ACQUIRE);
    if (!lk) {
        out->rollback_state = RDNA4_OD_ROLLBACK_NONE;
        return kIOReturnSuccess;
    }

    IOLockLock(lk);
    if (gV2Limits.vfSupported) out->v2_caps |= RDNA4_OD_CAP_GFX_UNDERVOLT;
    if (gV2Limits.gfxclkOffsetSupported) out->v2_caps |= RDNA4_OD_CAP_GFXCLK_OFFSET;
    if (gDpmMinMhz != 0u && gDpmMaxMhz != 0u) out->v2_caps |= RDNA4_OD_CAP_SOFT_GFXCLK;
    out->v2_caps |= RDNA4_OD_CAP_BUSY_BOOST;
    out->base.caps_mask |= out->v2_caps;

    if (gVfActive) out->v2_flags_active |= RDNA4_OD_V2_FLAG_HAS_VF_OFFSET;
    if (gGfxclkOffsetActive) out->v2_flags_active |= RDNA4_OD_V2_FLAG_HAS_GFXCLK_OFFSET;
    if (gSoftMinMhz != 0u || gSoftMaxMhz != 0u) out->v2_flags_active |= RDNA4_OD_V2_FLAG_HAS_SOFT_GFXCLK;
    if (gBusyBoostEnabled) out->v2_flags_active |= RDNA4_OD_V2_FLAG_HAS_BUSY_BOOST;

    for (uint32_t i = 0u; i < RDNA4_OD_VF_ZONES; ++i) {
        out->vf_offset_mv[i] = gVfActive ? gVfOffsetMv[i] : 0;
    }
    out->vf_offset_min_mv        = gV2Limits.vfMinMv;
    out->vf_offset_max_mv        = gV2Limits.vfMaxMv;
    out->gfxclk_foffset_mhz      = gGfxclkOffsetActive ? gGfxclkOffsetMhz : 0;
    out->gfxclk_foffset_min_mhz  = gV2Limits.gfxclkOffsetMinMhz;
    out->gfxclk_foffset_max_mhz  = gV2Limits.gfxclkOffsetMaxMhz;
    out->soft_min_mhz            = gSoftMinMhz;
    out->soft_max_mhz            = gSoftMaxMhz;
    out->dpm_min_mhz             = gDpmMinMhz;
    out->dpm_max_mhz             = gDpmMaxMhz;
    out->busy_boost_enabled      = gBusyBoostEnabled ? 1u : 0u;
    out->busy_boost_active       = compute_power_busy_boost_active() ? 1u : 0u;
    out->rollback_state          = gRollback.state;
    out->rollback_reason         = gRollback.reason;
    out->unclean_boot_count      = gRollback.uncleanBootCount;
    out->kill_switch             = gRollback.killSwitch ? 1u : 0u;
    IOLockUnlock(lk);
    return kIOReturnSuccess;
}

IOReturn od_v2_set_request(const RDNA4OdRequestV2 &req, uint32_t source,
                           bool hasAdminPrivilege, uint64_t ownerId) {
    if (!od_check_admin_privilege(hasAdminPrivilege)) {
        return kIOReturnNotPrivileged;
    }
    if (req.base.version != RDNA4_OD_V2_ABI_VERSION &&
        req.base.version != RDNA4_UC_ABI_VERSION) {
        return kIOReturnBadArgument;
    }
    if ((req.v2_flags & ~RDNA4_OD_V2_FLAG_VALID_MASK) != 0u || req.reserved0 != 0u) {
        return kIOReturnBadArgument;
    }
    for (uint32_t i = 0u; i < 6u; ++i) {
        if (req.reserved[i] != 0u) return kIOReturnBadArgument;
    }
    if (req.base.op > RDNA4_OD_OP_SET_V2) return kIOReturnBadArgument;
    if ((req.v2_flags & RDNA4_OD_V2_FLAG_HAS_BUSY_BOOST) != 0u && req.busy_boost > 1u) {
        return kIOReturnBadArgument;
    }

    IOLock *lk = __atomic_load_n(&gFanLock, __ATOMIC_ACQUIRE);
    if (!lk || __atomic_load_n(&gFanStopping, __ATOMIC_SEQ_CST) != 0u) {
        return kIOReturnNotReady;
    }

    const bool isResetStock = (req.base.op == RDNA4_OD_OP_RESET_STOCK);
    const bool isPersisted  = (req.v2_flags & RDNA4_OD_V2_FLAG_PERSISTED) != 0u;
    const bool isAck        = (req.v2_flags & RDNA4_OD_V2_FLAG_ACK_ROLLBACK) != 0u;
    const bool hasVf        = (req.v2_flags & RDNA4_OD_V2_FLAG_HAS_VF_OFFSET) != 0u;
    const bool hasClkOff    = (req.v2_flags & RDNA4_OD_V2_FLAG_HAS_GFXCLK_OFFSET) != 0u;
    const bool hasSoftClk   = (req.v2_flags & RDNA4_OD_V2_FLAG_HAS_SOFT_GFXCLK) != 0u;
    const bool hasBoost     = (req.v2_flags & RDNA4_OD_V2_FLAG_HAS_BUSY_BOOST) != 0u;

    IOLockLock(lk);
    DeviceContext *dev = __atomic_load_n(&gFanDev, __ATOMIC_ACQUIRE);
    SMUContext    *smu = __atomic_load_n(&gFanSmu, __ATOMIC_ACQUIRE);
    const bool canWrite = can_write_smu_now(dev, smu);

    if (!gRollback.can_apply(isPersisted, isAck, isResetStock)) {
        IOLockUnlock(lk);
        return kIOReturnNotPermitted;
    }

    if (hasVf && !od_vf_offsets_valid(gV2Limits, req.vf_offset_mv)) {
        IOLockUnlock(lk);
        return gV2Limits.vfSupported ? kIOReturnBadArgument : kIOReturnUnsupported;
    }
    if (hasClkOff && !od_gfxclk_offset_valid(gV2Limits, req.gfxclk_foffset_mhz)) {
        IOLockUnlock(lk);
        return gV2Limits.gfxclkOffsetSupported ? kIOReturnBadArgument : kIOReturnUnsupported;
    }
    if (hasSoftClk && !rdna4pwr::validate_soft_gfxclk_range(
                          req.soft_min_mhz, req.soft_max_mhz, gDpmMinMhz, gDpmMaxMhz)) {
        IOLockUnlock(lk);
        return (gDpmMinMhz != 0u && gDpmMaxMhz != 0u) ? kIOReturnBadArgument : kIOReturnUnsupported;
    }

    // Apply V1 base fields if requested (fan curve, Zero-RPM, PPT%, or full stock reset).
    const bool hasBaseWork = isResetStock ||
                             (req.base.op != RDNA4_OD_OP_SET_V2) ||
                             ((req.base.flags & (RDNA4_OD_FLAG_HAS_FAN_CURVE | RDNA4_OD_FLAG_FAN_AUTO |
                                                 RDNA4_OD_FLAG_HAS_ZERO_RPM | RDNA4_OD_FLAG_HAS_PPT |
                                                 RDNA4_OD_FLAG_PPT_RESET_STOCK)) != 0u);
    const FanArbiter beforeArb = gArbiter;
    bool needOdTableWrite = false;
    OdCompositeDesired desired = gArbiter.build_composite_desired();
    if (hasBaseWork) {
        RDNA4OdRequest v1Req = req.base;
        v1Req.version = RDNA4_OD_ABI_VERSION;
        if (v1Req.op == RDNA4_OD_OP_SET_V2) v1Req.op = RDNA4_OD_OP_SET_ALL;
        OdValidationError valErr = OdValidationError::Ok;
        const bool ok = gArbiter.request_od_set(
            v1Req, source, hasAdminPrivilege, ownerId, fan_now_ns(), canWrite,
            &needOdTableWrite, &desired, &valErr);
        if (!ok) {
            const IOReturn rc = validation_error_to_ioreturn(valErr);
            IOLockUnlock(lk);
            return rc;
        }
    }

    // Snapshot previous V2 state for rollback on SMU write failure.
    const bool prevVfActive = gVfActive;
    int16_t prevVf[kNumOdVfCurvePoints] = {};
    for (uint32_t i = 0u; i < kNumOdVfCurvePoints; ++i) prevVf[i] = gVfOffsetMv[i];
    const bool prevClkActive = gGfxclkOffsetActive;
    const int16_t prevClkOff = gGfxclkOffsetMhz;
    const uint16_t prevSoftMin = gSoftMinMhz;
    const uint16_t prevSoftMax = gSoftMaxMhz;
    const bool prevBoost = gBusyBoostEnabled;

    bool forceVfReset = false;
    bool forceClkReset = false;
    if (isResetStock) {
        forceVfReset  = prevVfActive;
        forceClkReset = prevClkActive;
        gVfActive = false;
        for (uint32_t i = 0u; i < kNumOdVfCurvePoints; ++i) gVfOffsetMv[i] = 0;
        gGfxclkOffsetActive = false;
        gGfxclkOffsetMhz = 0;
        gSoftMinMhz = 0u;
        gSoftMaxMhz = 0u;
        gBusyBoostEnabled = true;
        if (forceVfReset || forceClkReset) needOdTableWrite = true;
    } else {
        if (hasVf) {
            bool nonZero = false;
            for (uint32_t i = 0u; i < kNumOdVfCurvePoints; ++i) {
                gVfOffsetMv[i] = req.vf_offset_mv[i];
                if (req.vf_offset_mv[i] != 0) nonZero = true;
            }
            gVfActive = nonZero;
            forceVfReset = !nonZero && prevVfActive;
            needOdTableWrite = true;
        }
        if (hasClkOff) {
            gGfxclkOffsetMhz = req.gfxclk_foffset_mhz;
            gGfxclkOffsetActive = (req.gfxclk_foffset_mhz != 0);
            forceClkReset = !gGfxclkOffsetActive && prevClkActive;
            needOdTableWrite = true;
        }
        if (hasSoftClk) {
            gSoftMinMhz = req.soft_min_mhz;
            gSoftMaxMhz = req.soft_max_mhz;
        }
        if (hasBoost) {
            gBusyBoostEnabled = (req.busy_boost != 0u);
        }
    }

    attach_active_v2_to_composite(&desired, forceVfReset, forceClkReset);

    IOReturn kr = kIOReturnSuccess;
    if (needOdTableWrite) {
        if (!canWrite || !gArbiter.baselineValid) {
            kr = kIOReturnNotReady;
        } else {
            kr = commit_od_locked(beforeArb, desired);
        }
    }

    if (kr != kIOReturnSuccess) {
        gArbiter = beforeArb;
        gVfActive = prevVfActive;
        for (uint32_t i = 0u; i < kNumOdVfCurvePoints; ++i) gVfOffsetMv[i] = prevVf[i];
        gGfxclkOffsetActive = prevClkActive;
        gGfxclkOffsetMhz = prevClkOff;
        gSoftMinMhz = prevSoftMin;
        gSoftMaxMhz = prevSoftMax;
        gBusyBoostEnabled = prevBoost;
        IOLockUnlock(lk);
        return kr;
    }

    const uint16_t applySoftMin = gSoftMinMhz;
    const uint16_t applySoftMax = gSoftMaxMhz;
    const bool applySoftNow = isResetStock || hasSoftClk;
    const bool applyBoostNow = isResetStock || hasBoost;
    const bool applyBoostVal = gBusyBoostEnabled;

    bool writeNvram = false;
    gRollback.on_apply(any_non_stock_v2_active_locked(), isAck, &writeNvram);
    garnet_od_rb::PersistedMarker nvramOut {};
    if (writeNvram) {
        nvramOut = gRollback.desired_marker();
        gRollback.note_nvram_committed(nvramOut);
    }

    arm_or_cancel_watchdog_locked();
    sync_seqlock_locked();
    publish_registry_locked();
    IOLockUnlock(lk);

    if (applySoftNow && dev) {
        const kern_return_t sKr = smu_set_user_soft_gfxclk_range(*dev, applySoftMin, applySoftMax);
        if (sKr != kIOReturnSuccess && kr == kIOReturnSuccess) kr = sKr;
    }
    if (applyBoostNow && dev) {
        (void)compute_power_set_busy_boost(*dev, applyBoostVal);
    }
    if (writeNvram) {
        od_nvram_write_marker(nvramOut);
    }
    return kr;
}

} // namespace amdgpu
