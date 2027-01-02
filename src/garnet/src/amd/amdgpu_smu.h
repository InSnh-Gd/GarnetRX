// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu MIT base)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/amdgpu_smu.h) with Garnet SMU 14.0.2/14.0.3 multi-SKU IF ranges,
// metrics decoding, GFXOFF guard, idle-DPM governor, compute-power, and S3/BACO.

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "amdgpu_ip.h"
#include "amdgpu_regs.h"
#include "garnet_compute_power_pure.h"
#include "garnet_df_cstate_pure.h"
#include "garnet_gfxoff_pure.h"
#include "garnet_power_policy_pure.h"

namespace amdgpu {

// ---- SMU 14.0.2 / 14.0.3 versioning & verified driver_if_version ranges ----
enum class SmuVersion : uint8_t {
    Unknown = 0,
    V14_0_2 = 1,
    V14_0_3 = 2,
};

struct SmuDriverIfRange {
    SmuVersion version;
    uint32_t   min;
    uint32_t   max;
};

constexpr SmuDriverIfRange kSmuDriverIfRanges[] = {
    { SmuVersion::V14_0_2, 0x2Eu, 0x33u }, // Navi 44 (SMU 14.0.2)
    { SmuVersion::V14_0_3, 0x2Eu, 0x36u }, // Navi 48 (SMU 14.0.3)
};

constexpr SmuVersion smu_version_from_mp1(uint32_t major, uint32_t minor, uint32_t rev) {
    if (major == 14u && minor == 0u && rev == 2u) return SmuVersion::V14_0_2;
    if (major == 14u && minor == 0u && rev == 3u) return SmuVersion::V14_0_3;
    return SmuVersion::Unknown;
}

inline SmuVersion smu_version_from_device(const DeviceContext &dev) {
    const IPVersion v = dev.ip.getVersion(IPBlock::MP1);
    return smu_version_from_mp1(v.major, v.minor, v.rev);
}

constexpr bool smu_driver_if_verified(uint32_t ifVersion,
                                      SmuVersion smuVer = SmuVersion::V14_0_2) {
    for (const SmuDriverIfRange &r : kSmuDriverIfRanges) {
        if (r.version == smuVer) {
            return ifVersion >= r.min && ifVersion <= r.max;
        }
    }
    return false;
}

// ---- SMU 14.0.x metrics table layout (smu14_driver_if_v14_0.h) ----
namespace SMUClk {
    constexpr uint32_t GFXCLK   = 0;
    constexpr uint32_t SOCCLK   = 1;
    constexpr uint32_t UCLK     = 2;
    constexpr uint32_t FCLK     = 3;
    constexpr uint32_t DCLK_0   = 4;
    constexpr uint32_t VCLK_0   = 5;
    constexpr uint32_t DISPCLK  = 6;
    constexpr uint32_t DPPCLK   = 7;
    constexpr uint32_t DPREFCLK = 8;
    constexpr uint32_t DCFCLK   = 9;
    constexpr uint32_t DTBCLK   = 10;
    constexpr uint32_t COUNT    = 11;
}

namespace SMUTemp {
    constexpr uint32_t EDGE        = 0;
    constexpr uint32_t HOTSPOT     = 1;
    constexpr uint32_t HOTSPOT_GFX = 2;
    constexpr uint32_t HOTSPOT_SOC = 3;
    constexpr uint32_t MEM         = 4;
    constexpr uint32_t VR_GFX      = 5;
    constexpr uint32_t VR_SOC      = 6;
    constexpr uint32_t VR_MEM0     = 7;
    constexpr uint32_t VR_MEM1     = 8;
    constexpr uint32_t LIQUID0     = 9;
    constexpr uint32_t LIQUID1     = 10;
    constexpr uint32_t PLX         = 11;
    constexpr uint32_t COUNT       = 12;
}

namespace SMUSviPlane {
    constexpr uint32_t VDD_GFX   = 0;
    constexpr uint32_t VDD_SOC   = 1;
    constexpr uint32_t VDDCI_MEM = 2;
    constexpr uint32_t VDDIO_MEM = 3;
    constexpr uint32_t COUNT     = 4;
}

constexpr uint32_t kSMUSviPlaneCount  = SMUSviPlane::COUNT;
constexpr uint32_t kSMUThrottlerCount = 21u;
constexpr uint32_t kSMUD3HotSeqCount  = 4u;

namespace SMUTable {
    constexpr uint32_t PPTABLE                = 0;
    constexpr uint32_t COMBO_PPTABLE          = 1;
    constexpr uint32_t WATERMARKS             = 2;
    constexpr uint32_t AVFS_PSM_DEBUG         = 3;
    constexpr uint32_t PMSTATUSLOG            = 4;
    constexpr uint32_t SMU_METRICS            = 5;
    constexpr uint32_t DRIVER_SMU_CONFIG      = 6;
    constexpr uint32_t ACTIVITY_MONITOR_COEFF = 7;
    constexpr uint32_t OVERDRIVE              = 8;
    constexpr uint32_t I2C_COMMANDS           = 9;
    constexpr uint32_t DRIVER_INFO            = 10;
}

constexpr uint64_t kSMUDriverTableVRAMOffset = 0x0E00000ull; // +14 MiB inside our VRAM region
constexpr uint64_t kSMUDriverTableSize       = 0x10000ull;   // 64 KiB PMFW driver table

namespace SMUPowerState {
    constexpr uint32_t Auto    = 0u;
    constexpr uint32_t Low     = 1u;
    constexpr uint32_t Nominal = 2u;
    constexpr uint32_t Mid     = Nominal;
    constexpr uint32_t High    = 3u;
    constexpr uint32_t Peak    = 4u;
}

struct SmuMetrics {
    uint32_t CurrClock[SMUClk::COUNT];

    uint16_t AverageGfxclkFrequencyTarget;
    uint16_t AverageGfxclkFrequencyPreDs;
    uint16_t AverageGfxclkFrequencyPostDs;
    uint16_t AverageFclkFrequencyPreDs;
    uint16_t AverageFclkFrequencyPostDs;
    uint16_t AverageMemclkFrequencyPreDs;
    uint16_t AverageMemclkFrequencyPostDs;
    uint16_t AverageVclk0Frequency;
    uint16_t AverageDclk0Frequency;
    uint16_t AverageVclk1Frequency;
    uint16_t AverageDclk1Frequency;
    uint16_t AveragePCIeBusy;
    uint16_t dGPU_W_MAX;
    uint16_t padding;

    uint16_t MovingAverageGfxclkFrequencyTarget;
    uint16_t MovingAverageGfxclkFrequencyPreDs;
    uint16_t MovingAverageGfxclkFrequencyPostDs;
    uint16_t MovingAverageFclkFrequencyPreDs;
    uint16_t MovingAverageFclkFrequencyPostDs;
    uint16_t MovingAverageMemclkFrequencyPreDs;
    uint16_t MovingAverageMemclkFrequencyPostDs;
    uint16_t MovingAverageVclk0Frequency;
    uint16_t MovingAverageDclk0Frequency;
    uint16_t MovingAverageGfxActivity;
    uint16_t MovingAverageUclkActivity;
    uint16_t MovingAverageVcn0ActivityPercentage;
    uint16_t MovingAveragePCIeBusy;
    uint16_t MovingAverageUclkActivity_MAX;
    uint16_t MovingAverageSocketPower;
    uint16_t MovingAveragePadding;

    uint32_t MetricsCounter;

    uint16_t AvgVoltage[kSMUSviPlaneCount];
    uint16_t AvgCurrent[kSMUSviPlaneCount];

    uint16_t AverageGfxActivity;
    uint16_t AverageUclkActivity;
    uint16_t AverageVcn0ActivityPercentage;
    uint16_t Vcn1ActivityPercentage;

    uint32_t EnergyAccumulator;
    uint16_t AverageSocketPower;
    uint16_t AverageTotalBoardPower;

    uint16_t AvgTemperature[SMUTemp::COUNT];
    uint16_t AvgTemperatureFanIntake;

    uint8_t  PcieRate;
    uint8_t  PcieWidth;
    uint8_t  AvgFanPwm;
    uint8_t  Padding[1];
    uint16_t AvgFanRpm;

    uint8_t  ThrottlingPercentage[kSMUThrottlerCount];
    uint8_t  VmaxThrottlingPercentage;
    uint8_t  padding1[2];

    uint32_t D3HotEntryCountPerMode[kSMUD3HotSeqCount];
    uint32_t D3HotExitCountPerMode[kSMUD3HotSeqCount];
    uint32_t ArmMsgReceivedCountPerMode[kSMUD3HotSeqCount];

    uint16_t ApuSTAPMSmartShiftLimit;
    uint16_t ApuSTAPMLimit;
    uint16_t AvgApuSocketPower;
    uint16_t AverageUclkActivity_MAX;

    uint32_t PublicSerialNumberLower;
    uint32_t PublicSerialNumberUpper;
};
static_assert(sizeof(SmuMetrics) == 260, "SmuMetrics must match smu14_driver_if_v14_0.h");

struct SmuMetricsResult {
    uint32_t   if_version       = 0;
    bool       layout_verified  = false;
    bool       values_plausible = false;
    SmuMetrics metrics {};
};

constexpr uint32_t smu_effective_gfxclk_mhz(const SmuMetrics &m) {
    if (m.AverageGfxActivity <= 5u) {
        if (m.AverageGfxclkFrequencyPostDs != 0u) return m.AverageGfxclkFrequencyPostDs;
        if (m.AverageGfxclkFrequencyPreDs  != 0u) return m.AverageGfxclkFrequencyPreDs;
        return m.CurrClock[SMUClk::GFXCLK];
    }
    if (m.AverageGfxclkFrequencyPreDs  != 0u) return m.AverageGfxclkFrequencyPreDs;
    if (m.AverageGfxclkFrequencyPostDs != 0u) return m.AverageGfxclkFrequencyPostDs;
    return m.CurrClock[SMUClk::GFXCLK];
}

constexpr uint32_t smu_effective_dclk0_mhz(const SmuMetrics &m) {
    if (m.AverageDclk0Frequency != 0u) return m.AverageDclk0Frequency;
    if (m.MovingAverageDclk0Frequency != 0u) return m.MovingAverageDclk0Frequency;
    return m.CurrClock[SMUClk::DCLK_0];
}

constexpr uint32_t smu_effective_vclk0_mhz(const SmuMetrics &m) {
    if (m.AverageVclk0Frequency != 0u) return m.AverageVclk0Frequency;
    if (m.MovingAverageVclk0Frequency != 0u) return m.MovingAverageVclk0Frequency;
    return m.CurrClock[SMUClk::VCLK_0];
}

constexpr bool smu_metrics_plausible(const SmuMetrics &m) {
    const uint32_t gfx = smu_effective_gfxclk_mhz(m);
    if (gfx > 4500u) return false;
    if (m.CurrClock[SMUClk::UCLK] > 4000u) return false;
    if (m.AverageGfxActivity > 100u || m.AverageUclkActivity > 100u) return false;
    if (m.AverageSocketPower > 1000u || m.AverageTotalBoardPower > 1000u) return false;
    const uint16_t edge = m.AvgTemperature[SMUTemp::EDGE];
    const uint16_t hot  = m.AvgTemperature[SMUTemp::HOTSPOT];
    if (edge > 125u || hot > 125u) return false;
    if (edge > 0u && hot > 0u && hot < edge) return false;
    return true;
}

// ---- Shared recursive SMU mailbox lock (serializes PPSMC and DALSMC) ----
bool smu_lock_enter();
bool smu_lock_try_enter();
void smu_lock_exit();

struct SmuSeq {
    bool held = false;
    SmuSeq() : held(smu_lock_enter()) {}
    ~SmuSeq() { if (held) smu_lock_exit(); }
    SmuSeq(const SmuSeq &) = delete;
    SmuSeq &operator=(const SmuSeq &) = delete;
};

// ---- Power event & context structures ----
enum class GfxOffPowerEvent : uint8_t {
    WillSleep    = 0,
    WillNotSleep = 1,
    WillPowerOn  = 2,
    HasPoweredOn = 3,
    Shutdown     = 4,
};

using IdleDpmBusyFn = bool (*)(void *ctx);
using IdleDpmUmqFn  = rdna4pwr::UmqActivity (*)(); // user-queue work since the last call; no MMIO

struct ComputePowerSnapshot {
    uint32_t workloadApplied = 0;
    uint32_t mode            = 0;
    uint32_t active          = 0;
    uint32_t dsState         = 0;
};

struct SMUContext {
    bool     initialized      = false;
    bool     dpmEnabled       = false;
    uint32_t smuVersion       = 0;
    uint32_t driverIfVersion  = 0;
    uint64_t driverTableMc    = 0;

    rdna4gfxoff::GuardState   gfxoff {};
    rdna4pwr::IdleDpmGovernor idleDpm {};

    bool                  sleepPending     = false;
    bool                  wakeUnverified   = false;
    bool                  shutdownSeen     = false;
    uint8_t               displayWakePhase = 0;
    const DeviceContext  *displayWakeDev   = nullptr;
};

// ---- Core PPSMC mailbox & bringup (smu_v14_0.cpp) ----
kern_return_t smu_send_msg_with_param(const DeviceContext &dev, uint32_t msg,
                                      uint32_t param, uint32_t *readArg = nullptr);
kern_return_t smu_send_msg(const DeviceContext &dev, uint32_t msg);
kern_return_t smu_test_message(const DeviceContext &dev, uint32_t *echo = nullptr);
kern_return_t smu_get_version(const DeviceContext &dev, uint32_t *version);
kern_return_t smu_get_driver_if_version(const DeviceContext &dev, uint32_t *version);
uint64_t      smu_driver_table_mc(const DeviceContext &dev);
void          smu_set_driver_table(const DeviceContext &dev, uint64_t mcAddr, void *cpuVirt, size_t size);

kern_return_t smu_smc_hw_setup(const DeviceContext &dev, uint64_t driverTableMc);
kern_return_t smu_teardown_unclamp_gfxclk(const DeviceContext &dev, SMUContext &smu);

kern_return_t smu_set_uclk_hard_min(const DeviceContext &dev, uint32_t mhz);
kern_return_t smu_pin_uclk_top(const DeviceContext &dev, uint32_t *outMhz = nullptr);
inline bool   smu_uclk_is_unpinned(const DeviceContext &dev) {
    return __atomic_load_n(&dev.smuUclkUnpinned, __ATOMIC_ACQUIRE);
}
bool          smu_display_wake_pin_allowed(const SMUContext &smu);
kern_return_t smu_repin_uclk_after_wake(const DeviceContext &dev, SMUContext &smu,
                                        uint32_t expectedSmuVersion);

kern_return_t smu_hw_init(DeviceContext &dev, SMUContext &smu, uint64_t driverTableMc = 0);

// ---- S3 / Mode-1 Reset / Runtime PM BACO-BAMACO (smu_v14_0.cpp) ----
kern_return_t smu_prepare_mp1_for_unload(const DeviceContext &dev);
kern_return_t smu_mode1_reset(const DeviceContext &dev);
kern_return_t smu_read_platform_caps(const DeviceContext &dev, uint32_t *outCaps);
kern_return_t smu_baco_audio_d3_pme(const DeviceContext &dev);
kern_return_t smu_baco_enter(const DeviceContext &dev, bool isBamaco, bool useArmD3);
kern_return_t smu_baco_exit(const DeviceContext &dev, bool usedArmD3);

// ---- Power state, DPM queries, metrics, GFXOFF, idle-DPM (smu_v14_0_power.cpp) ----
bool          smu_query_dpm_max_mhz(const DeviceContext &dev, uint32_t clk, uint32_t *outMhz);
kern_return_t smu_set_power_state(const DeviceContext &dev, uint32_t state);
kern_return_t smu_set_soft_freq_range(const DeviceContext &dev, uint32_t clk,
                                      uint32_t minMhz, uint32_t maxMhz);
kern_return_t smu_set_workload_mask(const DeviceContext &dev, uint32_t mask);
kern_return_t smu_set_external_client_df_cstate_allow(const DeviceContext &dev, bool allow);
kern_return_t smu_df_cstate_acquire(const DeviceContext &dev);
kern_return_t smu_df_cstate_release(const DeviceContext &dev);
kern_return_t smu_df_cstate_set_client(const DeviceContext *dev, rdna4dfcstate::Client client, bool hold);
kern_return_t smu_df_cstate_reapply_after_s3_resume(const DeviceContext &dev);
void          smu_df_cstate_on_hw_reset();
bool          smu_df_cstate_allowed_now();
bool          garnet_unplug_diag_enabled();

class ScopedDfCstateGuard {
public:
    explicit ScopedDfCstateGuard(const DeviceContext *dev, bool active = true);
    ~ScopedDfCstateGuard();
    ScopedDfCstateGuard(const ScopedDfCstateGuard &) = delete;
    ScopedDfCstateGuard &operator=(const ScopedDfCstateGuard &) = delete;
    bool          acquired() const { return acquired_; }
    kern_return_t status() const { return status_; }

private:
    const DeviceContext *dev_      = nullptr;
    bool                 acquired_ = false;
    kern_return_t        status_   = kIOReturnSuccess;
};
kern_return_t smu_read_metrics(const DeviceContext &dev, SmuMetricsResult *out);
void          smu_log_metrics(const SmuMetricsResult &res);

// GFXOFF refcounted guard, slow-AllowGfxOff circuit breaker telemetry, and power-event lifecycle.
struct GfxOffTelemetry {
    bool        hwEnabled        = false;
    bool        hwDisallowed     = true;
    bool        faulted          = false;
    bool        lateDisabled     = false;
    bool        pendingAllow     = false;
    uint32_t    disallowCount    = 0;
    uint32_t    disallowOps      = 0;
    uint32_t    allowOps         = 0;
    uint32_t    idleTimerArms    = 0;
    uint32_t    idleTimerCancels = 0;
    uint32_t    underflowCount   = 0;
    uint32_t    faultCount       = 0;
    uint32_t    lateAllowCount   = 0;
    uint64_t    maxAllowUs       = 0;
    const char *disabledReason   = "none";
};
using GfxOffTelemetryFn = void (*)(void *ctx, const GfxOffTelemetry &snap);
using GfxOffBusyFn      = bool (*)(void *ctx);
using GfxOffPreAllowFn  = bool (*)(void *ctx);

kern_return_t gfx_off_boot_init(const DeviceContext &dev, SMUContext &smu,
                                bool bootArgPresent, uint32_t bootArgValue,
                                bool *outArmed = nullptr, bool allowArm = true);
kern_return_t gfx_off_ctrl(const DeviceContext &dev, SMUContext &smu, bool allow);
kern_return_t gfx_off_try_disallow_nonblocking(const DeviceContext &dev, SMUContext &smu);
kern_return_t gfx_off_teardown(const DeviceContext &dev, SMUContext &smu);
kern_return_t gfx_off_power_event(DeviceContext &dev, SMUContext &smu, GfxOffPowerEvent ev);
void          gfx_off_s3_reset(DeviceContext &dev, SMUContext &smu);
void          gfxoff_sync_dev_state_locked(const DeviceContext &dev, const SMUContext &smu);
kern_return_t gfx_off_idle_timer_tick(const DeviceContext &dev, SMUContext &smu,
                                      uint64_t nowNs, uint32_t *rearmMsOut = nullptr);
void          gfx_off_set_telemetry_cb(GfxOffTelemetryFn fn, void *ctx);
void          gfx_off_set_transition_cb(GfxOffTelemetryFn fn, void *ctx);
void          gfx_off_set_activity_hooks(GfxOffBusyFn busyFn, void *busyCtx,
                                         GfxOffPreAllowFn preAllowFn, void *preAllowCtx);
bool          gfx_off_telemetry_snapshot(const SMUContext &smu, GfxOffTelemetry *out);
SMUContext   *gfx_off_active_context();

class ScopedGfxOffGuard {
public:
    explicit ScopedGfxOffGuard(const DeviceContext &dev, bool active = true);
    ~ScopedGfxOffGuard();
    ScopedGfxOffGuard(const ScopedGfxOffGuard &) = delete;
    ScopedGfxOffGuard &operator=(const ScopedGfxOffGuard &) = delete;
    bool          ok() const { return status_ == kIOReturnSuccess; }
    bool          fastPath() const { return fastAcquired_; }
    kern_return_t status() const { return status_; }

private:
    const DeviceContext *dev_          = nullptr;
    bool                 acquired_     = false;
    bool                 fastAcquired_ = false;
    kern_return_t        status_       = kIOReturnSuccess;
};

// Activity-driven SMU idle-DPM governor.
void smu_idle_dpm_start(DeviceContext &dev, SMUContext &smu,
                        bool dpmEnabled, bool idleClamp,
                        IdleDpmBusyFn hwBusyFn, void *hwBusyCtx,
                        IdleDpmBusyFn kcqBusyFn = nullptr, void *kcqBusyCtx = nullptr,
                        IdleDpmUmqFn umqFn = nullptr);
void smu_idle_dpm_stop(bool unclampGfxclk = true);
void smu_idle_dpm_note_activity(bool canBlock, bool heavy = false);
void smu_idle_dpm_note_activity(bool canBlock, bool heavy, bool wsSession);
bool smu_idle_dpm_is_low();
uint32_t smu_idle_dpm_cached_gfx_activity_pct();
void smu_idle_dpm_kick_async(bool immediate);
void smu_idle_dpm_arm_poll();
bool smu_query_dpm_min_mhz(const DeviceContext &dev, uint32_t clk, uint32_t *outMhz);
kern_return_t smu_set_user_soft_gfxclk_range(const DeviceContext &dev,
                                             uint16_t minMhz, uint16_t maxMhz);
void smu_get_user_soft_gfxclk_range(uint16_t *outMinMhz, uint16_t *outMaxMhz);

// Async compute-power workload manager (implemented in garnet_compute_power.cpp).
void          compute_power_init(DeviceContext &dev, SMUContext &smu,
                                 IdleDpmBusyFn kcqBusyFn, void *kcqBusyCtx,
                                 rdna4cpw::Mode initialMode = rdna4cpw::Mode::Auto);
void          compute_power_note_kcq_submit(bool directCompute);
void          compute_power_tick(uint64_t nowNs,
                                 uint32_t gfxActivityPct = rdna4cpw::kGfxActivityUnknownPct,
                                 bool knownComputeBusy = false);
kern_return_t compute_power_send_video_mask(const DeviceContext &dev, uint32_t mask);
kern_return_t compute_power_set_mode(const DeviceContext &dev, rdna4cpw::Mode mode,
                                     uint32_t *outApplied = nullptr);
void          compute_power_on_resume();
void          compute_power_stop(bool detach);
bool          compute_power_needs_immediate_tick();
bool          compute_power_needs_poll();
kern_return_t compute_power_set_busy_boost(const DeviceContext &dev, bool enabled);
bool          compute_power_busy_boost_enabled();
bool          compute_power_busy_boost_active();

// Internal pending-reply and metrics-cache helpers shared with smu_v14_0_power.cpp.
kern_return_t smu_drain_pending_reply_locked(const DeviceContext &dev);
void         *smu_driver_table_cpu(const DeviceContext &dev, size_t *outSize);
inline void   smu_invalidate_metrics_cache(const DeviceContext &dev) {
    __atomic_store_n(&dev.smuMetricsIfVersion, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&dev.smuDriverDramAddrMc, 0ull, __ATOMIC_RELEASE);
}

} // namespace amdgpu
