// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// SMU 14.0.2 / 14.0.3 OverDrive table layout and fan-curve codecs transcribed
// from Linux drivers/gpu/drm/amd/pm/swsmu/inc/pmfw_if/smu14_driver_if_v14_0.h
// and drivers/gpu/drm/amd/pm/swsmu/inc/smu_v14_0_2_pptable.h.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace amdgpu::smu14_od {

constexpr uint32_t kNumOdVfCurvePoints   = 6u; // PP_NUM_RTAVFS_PWL_ZONES (5) + 1
constexpr uint32_t kNumOdFanMaxPoints    = 6u; // NUM_OD_FAN_MAX_POINTS
constexpr uint32_t kNumOdFanCurvePoints  = 5u; // PMFW exposes indices 0..4 (NUM_OD_FAN_MAX_POINTS - 1)

// PP_OD_FEATURE_*_BIT (smu14_driver_if_v14_0.h)
constexpr uint32_t kOdFeatureGfxVfCurveBit   = 0u;
constexpr uint32_t kOdFeatureGfxVmaxBit      = 1u;
constexpr uint32_t kOdFeatureSocVmaxBit      = 2u;
constexpr uint32_t kOdFeaturePptBit          = 3u;
constexpr uint32_t kOdFeatureFanCurveBit     = 4u;
constexpr uint32_t kOdFeatureFanLegacyBit    = 5u;
constexpr uint32_t kOdFeatureFullCtrlBit     = 6u;
constexpr uint32_t kOdFeatureTdcBit          = 7u;
constexpr uint32_t kOdFeatureGfxclkBit       = 8u;
constexpr uint32_t kOdFeatureUclkBit         = 9u;
constexpr uint32_t kOdFeatureFclkBit         = 10u;
constexpr uint32_t kOdFeatureZeroFanBit      = 11u;
constexpr uint32_t kOdFeatureTemperatureBit  = 12u;
constexpr uint32_t kOdFeatureEdcBit          = 13u;
constexpr uint32_t kOdFeatureCount           = 14u;

constexpr uint32_t kOdFeatureGfxVfCurveMask  = 1u << kOdFeatureGfxVfCurveBit;
constexpr uint32_t kOdFeaturePptMask         = 1u << kOdFeaturePptBit;
constexpr uint32_t kOdFeatureFanCurveMask    = 1u << kOdFeatureFanCurveBit;
constexpr uint32_t kOdFeatureGfxclkMask      = 1u << kOdFeatureGfxclkBit;
constexpr uint32_t kOdFeatureZeroFanMask     = 1u << kOdFeatureZeroFanBit;
constexpr uint32_t kOdFanAllowedFeatureMask  = kOdFeatureFanCurveMask | kOdFeatureZeroFanMask;
constexpr uint32_t kOdManagedFeatureMask     = kOdFeatureFanCurveMask | kOdFeatureZeroFanMask | kOdFeaturePptMask;
constexpr uint32_t kOdManagedFeatureV2Mask   = kOdManagedFeatureMask | kOdFeatureGfxVfCurveMask | kOdFeatureGfxclkMask;

// GFX VF offset is strictly undervolt-only; never allow positive voltage offsets or drops below -120 mV.
constexpr int16_t  kOdVfUndervoltFloorMv     = -120;
constexpr int16_t  kOdVfUndervoltMaxMv       = 0;
constexpr int16_t  kOdGfxclkOffsetSanityMin  = -1000;
constexpr int16_t  kOdGfxclkOffsetSanityMax  = 1000;

// Bounded Zero-RPM hysteresis deadband (C) and thermal-override stop ceiling (C).
constexpr uint8_t  kZeroRpmHysteresisMaxC    = 25u;
constexpr uint8_t  kZeroRpmSafeStopMaxC      = 85u;

// Physical sanity bounds for PPTable PPT percentage offsets (guard against corrupt tables).
constexpr int16_t  kPptSanityMinPct          = -90;
constexpr int16_t  kPptSanityMaxPct          = 100;

// SMU IP identifiers matching amdgpu::SmuVersion (1 = SMU 14.0.2 Navi 44, 2 = SMU 14.0.3 Navi 48).
constexpr uint32_t kOdSmuVersionUnknown      = 0u;
constexpr uint32_t kOdSmuVersion14_0_2       = 1u;
constexpr uint32_t kOdSmuVersion14_0_3       = 2u;

// FanMode_e (smu14_driver_if_v14_0.h)
constexpr uint8_t kFanModeAuto         = 0u;
constexpr uint8_t kFanModeManualLinear = 1u;

// Table transfer status codes returned in MP1 C2PMSG_82 on TransferTableDram2Smu.
constexpr uint32_t kTableTransferOk      = 0x00u;
constexpr uint32_t kTableTransferFailed  = 0xFFu;
constexpr uint32_t kTableTransferPending = 0xABu;

// OverDriveTable_t (smu14_driver_if_v14_0.h)
struct OverDriveTable_t {
    uint32_t FeatureCtrlMask;

    int16_t  VoltageOffsetPerZoneBoundary[kNumOdVfCurvePoints];
    uint16_t VddGfxVmax;
    uint16_t VddSocVmax;

    uint8_t  IdlePwrSavingFeaturesCtrl;
    uint8_t  RuntimePwrSavingFeaturesCtrl;
    uint16_t Padding;

    int16_t  GfxclkFoffset;
    uint16_t Padding1;
    uint16_t UclkFmin;
    uint16_t UclkFmax;
    uint16_t FclkFmin;
    uint16_t FclkFmax;

    int16_t  Ppt;
    int16_t  Tdc;

    uint8_t  FanLinearPwmPoints[kNumOdFanMaxPoints];
    uint8_t  FanLinearTempPoints[kNumOdFanMaxPoints];
    uint16_t FanMinimumPwm;
    uint16_t AcousticTargetRpmThreshold;
    uint16_t AcousticLimitRpmThreshold;
    uint16_t FanTargetTemperature;
    uint8_t  FanZeroRpmEnable;
    uint8_t  FanZeroRpmStopTemp;
    uint8_t  FanMode;
    uint8_t  MaxOpTemp;

    uint8_t  AdvancedOdModeEnabled;
    uint8_t  Padding2[3];

    uint16_t GfxVoltageFullCtrlMode;
    uint16_t SocVoltageFullCtrlMode;
    uint16_t GfxclkFullCtrlMode;
    uint16_t UclkFullCtrlMode;
    uint16_t FclkFullCtrlMode;
    uint16_t Padding3;

    int16_t  GfxEdc;
    int16_t  GfxPccLimitControl;

    uint16_t GfxclkFmaxVmax;
    uint8_t  GfxclkFmaxVmaxTemperature;
    uint8_t  Padding4[1];

    uint32_t Spare[9];
    uint32_t MmHubPadding[8];
};

struct OverDriveTableExternal_t {
    OverDriveTable_t OverDriveTable;
};

// OverDriveLimits_t (smu14_driver_if_v14_0.h)
struct OverDriveLimits_t {
    uint32_t FeatureCtrlMask;

    int16_t  VoltageOffsetPerZoneBoundary[kNumOdVfCurvePoints];
    uint16_t VddGfxVmax;
    uint16_t VddSocVmax;

    int16_t  GfxclkFoffset;
    uint16_t Padding;
    uint16_t UclkFmin;
    uint16_t UclkFmax;
    uint16_t FclkFmin;
    uint16_t FclkFmax;

    int16_t  Ppt;
    int16_t  Tdc;

    uint8_t  FanLinearPwmPoints[kNumOdFanMaxPoints];
    uint8_t  FanLinearTempPoints[kNumOdFanMaxPoints];
    uint16_t FanMinimumPwm;
    uint16_t AcousticTargetRpmThreshold;
    uint16_t AcousticLimitRpmThreshold;
    uint16_t FanTargetTemperature;
    uint8_t  FanZeroRpmEnable;
    uint8_t  MaxOpTemp;
    uint8_t  Padding1[2];

    uint16_t GfxVoltageFullCtrlMode;
    uint16_t SocVoltageFullCtrlMode;
    uint16_t GfxclkFullCtrlMode;
    uint16_t UclkFullCtrlMode;
    uint16_t FclkFullCtrlMode;
    int16_t  GfxEdc;
    int16_t  GfxPccLimitControl;
    int16_t  Padding2;

    uint32_t Spare[5];
};

static_assert(sizeof(OverDriveTable_t) == 156u, "OverDriveTable_t size must match smu14_driver_if_v14_0.h");
static_assert(sizeof(OverDriveTableExternal_t) == 156u, "OverDriveTableExternal_t size mismatch");
static_assert(sizeof(OverDriveLimits_t) == 96u, "OverDriveLimits_t size must match smu14_driver_if_v14_0.h");

static_assert(offsetof(OverDriveTable_t, FeatureCtrlMask) == 0u, "OverDriveTable_t.FeatureCtrlMask offset");
static_assert(offsetof(OverDriveTable_t, VoltageOffsetPerZoneBoundary) == 4u, "OverDriveTable_t.VoltageOffsetPerZoneBoundary offset");
static_assert(offsetof(OverDriveTable_t, GfxclkFoffset) == 24u, "OverDriveTable_t.GfxclkFoffset offset");
static_assert(offsetof(OverDriveTable_t, Ppt) == 36u, "OverDriveTable_t.Ppt offset");
static_assert(offsetof(OverDriveTable_t, FanLinearPwmPoints) == 40u, "OverDriveTable_t.FanLinearPwmPoints offset");
static_assert(offsetof(OverDriveTable_t, FanLinearTempPoints) == 46u, "OverDriveTable_t.FanLinearTempPoints offset");
static_assert(offsetof(OverDriveTable_t, FanMinimumPwm) == 52u, "OverDriveTable_t.FanMinimumPwm offset");
static_assert(offsetof(OverDriveTable_t, AcousticTargetRpmThreshold) == 54u, "OverDriveTable_t.AcousticTargetRpmThreshold offset");
static_assert(offsetof(OverDriveTable_t, AcousticLimitRpmThreshold) == 56u, "OverDriveTable_t.AcousticLimitRpmThreshold offset");
static_assert(offsetof(OverDriveTable_t, FanTargetTemperature) == 58u, "OverDriveTable_t.FanTargetTemperature offset");
static_assert(offsetof(OverDriveTable_t, FanZeroRpmEnable) == 60u, "OverDriveTable_t.FanZeroRpmEnable offset");
static_assert(offsetof(OverDriveTable_t, FanZeroRpmStopTemp) == 61u, "OverDriveTable_t.FanZeroRpmStopTemp offset");
static_assert(offsetof(OverDriveTable_t, FanMode) == 62u, "OverDriveTable_t.FanMode offset");
static_assert(offsetof(OverDriveTable_t, MaxOpTemp) == 63u, "OverDriveTable_t.MaxOpTemp offset");
static_assert(offsetof(OverDriveTable_t, MmHubPadding) == 124u, "OverDriveTable_t.MmHubPadding offset");

static_assert(offsetof(OverDriveLimits_t, FeatureCtrlMask) == 0u, "OverDriveLimits_t.FeatureCtrlMask offset");
static_assert(offsetof(OverDriveLimits_t, Ppt) == 32u, "OverDriveLimits_t.Ppt offset");
static_assert(offsetof(OverDriveLimits_t, FanLinearPwmPoints) == 36u, "OverDriveLimits_t.FanLinearPwmPoints offset");
static_assert(offsetof(OverDriveLimits_t, FanLinearTempPoints) == 42u, "OverDriveLimits_t.FanLinearTempPoints offset");
static_assert(offsetof(OverDriveLimits_t, FanMinimumPwm) == 48u, "OverDriveLimits_t.FanMinimumPwm offset");
static_assert(offsetof(OverDriveLimits_t, FanZeroRpmEnable) == 56u, "OverDriveLimits_t.FanZeroRpmEnable offset");
static_assert(offsetof(OverDriveLimits_t, MaxOpTemp) == 57u, "OverDriveLimits_t.MaxOpTemp offset");
static_assert(offsetof(OverDriveLimits_t, Spare) == 76u, "OverDriveLimits_t.Spare offset");

// COMBO_PPTABLE (struct smu_14_0_2_powerplay_table) fixed offsets verified against
// smu_v14_0_2_pptable.h + smu14_driver_if_v14_0.h:
//   smc_pptable (PPTable_t) = 1344
//   PPTable_t.SkuTable      = 28   -> absolute SkuTable offset = 1372, sizeof(SkuTable_t) = 3552
//   SkuTable_t.OverDriveLimitsBasicMin = 2720 -> absolute = 4092
//   SkuTable_t.OverDriveLimitsBasicMax = 2816 -> absolute = 4188
constexpr uint32_t kComboPptableHeaderBytes             = 36u;
constexpr uint32_t kComboPptablePmfwStartOffsetField    = 6u;
constexpr uint32_t kComboPptablePmfwSizeField           = 8u;
constexpr uint32_t kComboPptableSkuStartOffsetField     = 10u;
constexpr uint32_t kComboPptableSkuSizeField            = 12u;
constexpr uint32_t kComboPptableExpectedPmfwStart       = 1344u;
constexpr uint32_t kComboPptableExpectedPmfwSize        = 4468u;
constexpr uint32_t kComboPptableExpectedSkuStart        = 1372u;
constexpr uint32_t kComboPptableExpectedSkuSize         = 3552u;
constexpr uint32_t kSkuTableOdLimitsBasicMinOffset      = 2720u;
constexpr uint32_t kSkuTableOdLimitsBasicMaxOffset      = 2816u;
constexpr uint32_t kComboPptableOdLimitsBasicMinOffset  = kComboPptableExpectedSkuStart + kSkuTableOdLimitsBasicMinOffset;
constexpr uint32_t kComboPptableOdLimitsBasicMaxOffset  = kComboPptableExpectedSkuStart + kSkuTableOdLimitsBasicMaxOffset;

static_assert(kComboPptableOdLimitsBasicMinOffset == 4092u, "COMBO_PPTABLE OverDriveLimitsBasicMin offset");
static_assert(kComboPptableOdLimitsBasicMaxOffset == 4188u, "COMBO_PPTABLE OverDriveLimitsBasicMax offset");
static_assert((kComboPptableOdLimitsBasicMinOffset & 3u) == 0u, "OverDriveLimitsBasicMin must be 4-byte aligned");
static_assert((kComboPptableOdLimitsBasicMaxOffset & 3u) == 0u, "OverDriveLimitsBasicMax must be 4-byte aligned");
static_assert(kComboPptableOdLimitsBasicMaxOffset - kComboPptableOdLimitsBasicMinOffset == sizeof(OverDriveLimits_t),
              "BasicMin and BasicMax must be contiguous");

// Driver IF versions verified to share the smu14_driver_if_v14_0.h PPTable/OD layout
// across SMU 14.0.2 (0x2E..0x33) and SMU 14.0.3 (0x2E..0x36).
constexpr uint32_t kOdVerifiedIfVersions[] = {
    0x2Eu, 0x2Fu, 0x30u, 0x31u, 0x32u, 0x33u, 0x34u, 0x35u, 0x36u,
};

constexpr bool od_if_version_verified(uint32_t ifVer) {
    for (uint32_t v : kOdVerifiedIfVersions) {
        if (v == ifVer) return true;
    }
    return false;
}

constexpr bool od_if_version_verified_for_smu(uint32_t ifVer, uint32_t smuVersionId) {
    if (smuVersionId == kOdSmuVersion14_0_2) {
        return ifVer >= 0x2Eu && ifVer <= 0x33u; // Navi 44 (SMU 14.0.2)
    }
    if (smuVersionId == kOdSmuVersion14_0_3) {
        return ifVer >= 0x2Eu && ifVer <= 0x36u; // Navi 48 (SMU 14.0.3)
    }
    return false;
}

// Returns byte offset of SkuTable.OverDriveLimitsBasicMin inside COMBO_PPTABLE,
// or 0 (fail-closed) if ifVer is outside the verified set.
constexpr uint32_t od_limits_offset_in_pptable(uint32_t ifVer, uint32_t *outMaxOffset = nullptr) {
    if (!od_if_version_verified(ifVer)) {
        if (outMaxOffset) *outMaxOffset = 0u;
        return 0u;
    }
    if (outMaxOffset) *outMaxOffset = kComboPptableOdLimitsBasicMaxOffset;
    return kComboPptableOdLimitsBasicMinOffset;
}

// SKU-aware COMBO_PPTABLE offset lookup enforcing distinct SMU 14.0.2 vs 14.0.3 IF ceilings.
constexpr uint32_t od_limits_offset_in_pptable_for_smu(uint32_t ifVer,
                                                       uint32_t smuVersionId,
                                                       uint32_t *outMaxOffset = nullptr) {
    if (!od_if_version_verified_for_smu(ifVer, smuVersionId)) {
        if (outMaxOffset) *outMaxOffset = 0u;
        return 0u;
    }
    if (outMaxOffset) *outMaxOffset = kComboPptableOdLimitsBasicMaxOffset;
    return kComboPptableOdLimitsBasicMinOffset;
}

constexpr uint16_t read_le16(const uint8_t *buf, uint32_t off) {
    return static_cast<uint16_t>(buf[off]) |
           static_cast<uint16_t>(static_cast<uint16_t>(buf[off + 1u]) << 8);
}

// Validates non-zero COMBO_PPTABLE header offsets against our compiled layout.
// Zero header fields are tolerated because some VBIOS builds leave them unset.
constexpr bool od_pptable_header_consistent(const uint8_t *hdr, uint32_t len,
                                            uint16_t *outPmfwOff = nullptr,
                                            uint16_t *outSkuOff = nullptr,
                                            uint16_t *outSkuSize = nullptr) {
    if (!hdr || len < kComboPptableHeaderBytes) return false;
    const uint16_t pmfwOff = read_le16(hdr, kComboPptablePmfwStartOffsetField);
    const uint16_t skuOff  = read_le16(hdr, kComboPptableSkuStartOffsetField);
    const uint16_t skuSize = read_le16(hdr, kComboPptableSkuSizeField);
    if (outPmfwOff) *outPmfwOff = pmfwOff;
    if (outSkuOff)  *outSkuOff  = skuOff;
    if (outSkuSize) *outSkuSize = skuSize;
    if (pmfwOff != 0u && pmfwOff != kComboPptableExpectedPmfwStart) return false;
    if (skuOff  != 0u && skuOff  != kComboPptableExpectedSkuStart)  return false;
    if (skuSize != 0u && skuSize != kComboPptableExpectedSkuSize)   return false;
    return true;
}

struct OdFanLimits {
    uint32_t featureMaskMin   = 0u;
    uint32_t featureMaskMax   = 0u;
    uint8_t  pwmMin           = 0u;
    uint8_t  pwmMax           = 0u;
    uint8_t  tempMin          = 0u;
    uint8_t  tempMax          = 0u;
    uint8_t  zeroRpmMin       = 0u;
    uint8_t  zeroRpmMax       = 0u;
    bool     fanCurveSupported = false;
    bool     zeroFanSupported  = false;
};

constexpr bool od_parse_fan_limits(const OverDriveLimits_t &minLim,
                                   const OverDriveLimits_t &maxLim,
                                   OdFanLimits *out) {
    if (!out) return false;
    *out = OdFanLimits {};
    out->featureMaskMin = minLim.FeatureCtrlMask;
    out->featureMaskMax = maxLim.FeatureCtrlMask;
    out->pwmMin         = minLim.FanLinearPwmPoints[0];
    out->pwmMax         = maxLim.FanLinearPwmPoints[0];
    out->tempMin        = minLim.FanLinearTempPoints[0];
    out->tempMax        = maxLim.FanLinearTempPoints[0];
    out->zeroRpmMin     = minLim.FanZeroRpmEnable;
    out->zeroRpmMax     = maxLim.FanZeroRpmEnable;

    if (minLim.FeatureCtrlMask == 0u || maxLim.FeatureCtrlMask == 0u) return false;
    const bool curveBit = (maxLim.FeatureCtrlMask & kOdFeatureFanCurveMask) != 0u;
    const bool zeroBit  = (maxLim.FeatureCtrlMask & kOdFeatureZeroFanMask) != 0u;

    const bool tempRangeOk = (out->tempMin != 0u || out->tempMax != 0u) &&
                             out->tempMin < out->tempMax && out->tempMax <= 125u;
    const bool pwmRangeOk  = (out->pwmMin != 0u || out->pwmMax != 0u) &&
                             out->pwmMin <= out->pwmMax && out->pwmMax <= 100u;

    out->fanCurveSupported = curveBit && tempRangeOk && pwmRangeOk;
    out->zeroFanSupported  = zeroBit && out->zeroRpmMax >= 1u;
    return out->fanCurveSupported;
}

struct OdFanCurve {
    uint8_t tempC[kNumOdFanCurvePoints]  = {};
    uint8_t pwmPct[kNumOdFanCurvePoints] = {};
};

struct OdFanDecode {
    uint32_t featureCtrlMask = 0u;
    uint8_t  fanMode         = 0u;
    uint8_t  zeroRpmEnable   = 0u;
    uint8_t  zeroRpmStopTemp = 0u;
    uint8_t  tempC[kNumOdFanMaxPoints]  = {};
    uint8_t  pwmPct[kNumOdFanMaxPoints] = {};
};

constexpr void od_decode_fan(const OverDriveTable_t &tbl, OdFanDecode *out) {
    if (!out) return;
    out->featureCtrlMask = tbl.FeatureCtrlMask;
    out->fanMode         = tbl.FanMode;
    out->zeroRpmEnable   = tbl.FanZeroRpmEnable;
    out->zeroRpmStopTemp = tbl.FanZeroRpmStopTemp;
    for (uint32_t i = 0u; i < kNumOdFanMaxPoints; ++i) {
        out->tempC[i]  = tbl.FanLinearTempPoints[i];
        out->pwmPct[i] = tbl.FanLinearPwmPoints[i];
    }
}

// Encodes a manual linear fan curve over baseline. FeatureCtrlMask is set
// explicitly to only FAN_CURVE (and ZERO_FAN when supported) so no unrelated
// clock/voltage/power OD bits can ever leak from baseline.
constexpr void od_encode_fan_manual(const OverDriveTable_t &baseline,
                                    const OdFanCurve &curve,
                                    bool zeroFanSupported,
                                    OverDriveTable_t *out) {
    if (!out) return;
    *out = baseline;
    for (uint32_t i = 0u; i < kNumOdFanCurvePoints; ++i) {
        out->FanLinearTempPoints[i] = curve.tempC[i];
        out->FanLinearPwmPoints[i]  = curve.pwmPct[i];
    }
    out->FanMode = kFanModeManualLinear;
    if (zeroFanSupported) {
        out->FanZeroRpmEnable = 0u;
    }
    out->FeatureCtrlMask = kOdFeatureFanCurveMask |
                           (zeroFanSupported ? kOdFeatureZeroFanMask : 0u);
}

// Encodes 0% request as firmware AUTO + FanZeroRpmEnable=1 (stop temperature stays
// firmware-gated by FanZeroRpmStopTemp from baseline).
constexpr void od_encode_fan_zero_rpm_auto(const OverDriveTable_t &baseline,
                                           bool zeroFanSupported,
                                           OverDriveTable_t *out) {
    if (!out) return;
    *out = baseline;
    for (uint32_t i = 0u; i < kNumOdFanMaxPoints; ++i) {
        out->FanLinearTempPoints[i] = baseline.FanLinearTempPoints[i];
        out->FanLinearPwmPoints[i]  = baseline.FanLinearPwmPoints[i];
    }
    out->FanMode = kFanModeAuto;
    if (zeroFanSupported) {
        out->FanZeroRpmEnable   = 1u;
        out->FanZeroRpmStopTemp = baseline.FanZeroRpmStopTemp;
    }
    out->FeatureCtrlMask = kOdFeatureFanCurveMask |
                           (zeroFanSupported ? kOdFeatureZeroFanMask : 0u);
}

// Encodes full restore to firmware AUTO using baseline curve and zero-RPM fields.
constexpr void od_encode_fan_restore_auto(const OverDriveTable_t &baseline,
                                          bool zeroFanSupported,
                                          OverDriveTable_t *out) {
    if (!out) return;
    *out = baseline;
    for (uint32_t i = 0u; i < kNumOdFanMaxPoints; ++i) {
        out->FanLinearTempPoints[i] = baseline.FanLinearTempPoints[i];
        out->FanLinearPwmPoints[i]  = baseline.FanLinearPwmPoints[i];
    }
    out->FanMode            = kFanModeAuto;
    out->FanZeroRpmEnable   = baseline.FanZeroRpmEnable;
    out->FanZeroRpmStopTemp = baseline.FanZeroRpmStopTemp;
    out->FeatureCtrlMask    = kOdFeatureFanCurveMask |
                              (zeroFanSupported ? kOdFeatureZeroFanMask : 0u);
}

constexpr bool od_verify_readback_manual(const OverDriveTable_t &expected,
                                         const OverDriveTable_t &actual) {
    if (actual.FanMode != kFanModeManualLinear) return false;
    for (uint32_t i = 0u; i < kNumOdFanCurvePoints; ++i) {
        if (actual.FanLinearTempPoints[i] != expected.FanLinearTempPoints[i]) return false;
        if (actual.FanLinearPwmPoints[i]  != expected.FanLinearPwmPoints[i])  return false;
    }
    return true;
}

constexpr bool od_verify_readback_auto(const OverDriveTable_t &actual) {
    return actual.FanMode == kFanModeAuto;
}

constexpr const char *od_fail_name(uint32_t code) {
    switch (code) {
    case 0u:  return "OD_NO_ERROR";
    case 1u:  return "OD_REQUEST_ADVANCED_NOT_SUPPORTED";
    case 2u:  return "OD_UNSUPPORTED_FEATURE";
    case 3u:  return "OD_INVALID_FEATURE_COMBO_ERROR";
    case 8u:  return "OD_FAN_MIN_PWM_ERROR";
    case 9u:  return "OD_FAN_ACOUSTIC_TARGET_ERROR";
    case 10u: return "OD_FAN_ACOUSTIC_LIMIT_ERROR";
    case 11u: return "OD_FAN_TARGET_TEMP_ERROR";
    case 12u: return "OD_FAN_ZERO_RPM_STOP_TEMP_ERROR";
    case 13u: return "OD_FAN_CURVE_PWM_ERROR";
    case 14u: return "OD_FAN_CURVE_TEMP_ERROR";
    default:  return "OD_OTHER_ERROR";
    }
}

enum class OdValidationError : uint32_t {
    Ok                         = 0u,
    Unsupported                = 1u,
    BadPointCount              = 2u,
    TempOutOfRange             = 3u,
    TempNotMonotonic           = 4u,
    PwmOutOfRange              = 5u,
    PwmNotMonotonic            = 6u,
    ZeroRpmUnsupported         = 7u,
    ZeroRpmStopTempOutOfRange  = 8u,
    ZeroRpmHysteresisOutOfRange = 9u,
    ZeroRpmStopAboveStart      = 10u,
    PptUnsupported             = 11u,
    PptOutOfRange              = 12u,
    AdminRequired              = 13u,
};

constexpr const char *od_validation_error_name(OdValidationError err) {
    switch (err) {
    case OdValidationError::Ok:                          return "ok";
    case OdValidationError::Unsupported:                 return "unsupported";
    case OdValidationError::BadPointCount:               return "bad-point-count";
    case OdValidationError::TempOutOfRange:              return "temp-out-of-range";
    case OdValidationError::TempNotMonotonic:            return "temp-not-monotonic";
    case OdValidationError::PwmOutOfRange:               return "pwm-out-of-range";
    case OdValidationError::PwmNotMonotonic:             return "pwm-not-monotonic";
    case OdValidationError::ZeroRpmUnsupported:          return "zero-rpm-unsupported";
    case OdValidationError::ZeroRpmStopTempOutOfRange:   return "zero-rpm-stop-temp-out-of-range";
    case OdValidationError::ZeroRpmHysteresisOutOfRange: return "zero-rpm-hysteresis-out-of-range";
    case OdValidationError::ZeroRpmStopAboveStart:       return "zero-rpm-stop-above-start";
    case OdValidationError::PptUnsupported:              return "ppt-unsupported";
    case OdValidationError::PptOutOfRange:               return "ppt-out-of-range";
    case OdValidationError::AdminRequired:               return "admin-required";
    default:                                             return "unknown";
    }
}

struct OdPptLimits {
    uint32_t featureMaskMin = 0u;
    uint32_t featureMaskMax = 0u;
    int16_t  pptMinPct      = 0;
    int16_t  pptMaxPct      = 0;
    bool     pptSupported   = false;
};

// Parses dynamic per-SKU PPT signed percentage bounds from COMBO_PPTABLE
// OverDriveLimitsBasicMin/Max.Ppt. Fails closed if the feature bit is absent,
// the range is locked (min == max), stock 0% lies outside [min, max], or the
// values fall outside physically plausible percentage sanity bounds.
constexpr bool od_parse_ppt_limits(const OverDriveLimits_t &minLim,
                                   const OverDriveLimits_t &maxLim,
                                   OdPptLimits *out) {
    if (!out) return false;
    *out = OdPptLimits {};
    out->featureMaskMin = minLim.FeatureCtrlMask;
    out->featureMaskMax = maxLim.FeatureCtrlMask;
    out->pptMinPct      = minLim.Ppt;
    out->pptMaxPct      = maxLim.Ppt;

    if (minLim.FeatureCtrlMask == 0u || maxLim.FeatureCtrlMask == 0u) return false;
    if ((maxLim.FeatureCtrlMask & kOdFeaturePptMask) == 0u) return false;
    if (minLim.Ppt < kPptSanityMinPct || maxLim.Ppt > kPptSanityMaxPct) return false;
    if (minLim.Ppt >= maxLim.Ppt) return false;
    if (minLim.Ppt > 0 || maxLim.Ppt < 0) return false;

    out->pptSupported = true;
    return true;
}

constexpr bool od_ppt_in_range(const OdPptLimits &limits, int16_t offsetPct) {
    return limits.pptSupported && offsetPct >= limits.pptMinPct && offsetPct <= limits.pptMaxPct;
}

constexpr int16_t od_clamp_ppt_pct(const OdPptLimits &limits, int16_t offsetPct) {
    if (!limits.pptSupported) return 0;
    if (offsetPct < limits.pptMinPct) return limits.pptMinPct;
    if (offsetPct > limits.pptMaxPct) return limits.pptMaxPct;
    return offsetPct;
}

// Converts a requested power limit in Watts into a signed PPT % offset using
// a hardware-reported stock PPT wattage. Fails closed when stockPptW == 0 or
// the resulting offset falls outside the SKU's live [pptMinPct, pptMaxPct].
constexpr bool od_ppt_watts_to_pct(uint32_t targetW,
                                   uint32_t stockPptW,
                                   const OdPptLimits &limits,
                                   int16_t *outPct) {
    if (!outPct) return false;
    *outPct = 0;
    if (!limits.pptSupported || stockPptW == 0u || targetW == 0u) return false;

    const int64_t diff = static_cast<int64_t>(targetW) - static_cast<int64_t>(stockPptW);
    const int64_t scaled = diff * 100ll;
    const int64_t half = static_cast<int64_t>(stockPptW) / 2ll;
    const int64_t rounded = (scaled >= 0ll)
        ? ((scaled + half) / static_cast<int64_t>(stockPptW))
        : ((scaled - half) / static_cast<int64_t>(stockPptW));

    if (rounded < static_cast<int64_t>(limits.pptMinPct) ||
        rounded > static_cast<int64_t>(limits.pptMaxPct)) {
        return false;
    }
    *outPct = static_cast<int16_t>(rounded);
    return true;
}

// Converts a signed PPT % offset into Watts when a live stock PPT wattage is known.
// Returns 0 when stockPptW is unknown (0) or offset would underflow below 1 W.
constexpr uint32_t od_ppt_pct_to_watts(int16_t offsetPct, uint32_t stockPptW) {
    if (stockPptW == 0u) return 0u;
    const int64_t factor = 100ll + static_cast<int64_t>(offsetPct);
    if (factor <= 0ll) return 0u;
    const int64_t watts = (static_cast<int64_t>(stockPptW) * factor + 50ll) / 100ll;
    return (watts > 0ll) ? static_cast<uint32_t>(watts) : 0u;
}

// Strict validation for a user-supplied 5-point fan curve against live hardware limits.
// Enforces exact point count (5), strictly increasing temperatures within [tempMin, tempMax],
// and monotonically non-decreasing PWM within [pwmMin, pwmMax].
constexpr OdValidationError od_validate_fan_curve(const OdFanLimits &limits,
                                                  const OdFanCurve &curve,
                                                  uint32_t pointCount = kNumOdFanCurvePoints) {
    if (!limits.fanCurveSupported) return OdValidationError::Unsupported;
    if (pointCount != kNumOdFanCurvePoints) return OdValidationError::BadPointCount;

    for (uint32_t i = 0u; i < kNumOdFanCurvePoints; ++i) {
        if (curve.tempC[i] < limits.tempMin || curve.tempC[i] > limits.tempMax) {
            return OdValidationError::TempOutOfRange;
        }
        if (curve.pwmPct[i] < limits.pwmMin || curve.pwmPct[i] > limits.pwmMax) {
            return OdValidationError::PwmOutOfRange;
        }
        if (i > 0u) {
            if (curve.tempC[i] <= curve.tempC[i - 1u]) {
                return OdValidationError::TempNotMonotonic;
            }
            if (curve.pwmPct[i] < curve.pwmPct[i - 1u]) {
                return OdValidationError::PwmNotMonotonic;
            }
        }
    }
    return OdValidationError::Ok;
}

// Clamps a 5-point fan curve into live SKU bounds while preserving strict temperature
// monotonicity and non-decreasing PWM monotonicity.
constexpr OdFanCurve od_clamp_fan_curve(const OdFanLimits &limits, const OdFanCurve &in) {
    OdFanCurve out = in;
    const uint8_t tMin = limits.tempMin;
    const uint8_t tMax = (limits.tempMax >= tMin) ? limits.tempMax : tMin;
    const uint8_t pMin = limits.pwmMin;
    const uint8_t pMax = (limits.pwmMax >= pMin && limits.pwmMax <= 100u) ? limits.pwmMax : 100u;

    for (uint32_t i = 0u; i < kNumOdFanCurvePoints; ++i) {
        uint8_t t = out.tempC[i];
        if (t < tMin) t = tMin;
        if (t > tMax) t = tMax;
        out.tempC[i] = t;

        uint8_t p = out.pwmPct[i];
        if (p < pMin) p = pMin;
        if (p > pMax) p = pMax;
        out.pwmPct[i] = p;
    }

    for (uint32_t i = 1u; i < kNumOdFanCurvePoints; ++i) {
        if (out.tempC[i] <= out.tempC[i - 1u]) {
            const uint32_t nextT = static_cast<uint32_t>(out.tempC[i - 1u]) + 1u;
            out.tempC[i] = (nextT <= tMax) ? static_cast<uint8_t>(nextT) : tMax;
        }
    }
    for (uint32_t i = kNumOdFanCurvePoints - 1u; i > 0u; --i) {
        if (out.tempC[i - 1u] >= out.tempC[i]) {
            out.tempC[i - 1u] = (out.tempC[i] > tMin) ? static_cast<uint8_t>(out.tempC[i] - 1u) : tMin;
        }
    }
    for (uint32_t i = 1u; i < kNumOdFanCurvePoints; ++i) {
        if (out.pwmPct[i] < out.pwmPct[i - 1u]) {
            out.pwmPct[i] = out.pwmPct[i - 1u];
        }
    }
    return out;
}

// Piecewise-linear integer interpolation over a validated 5-point fan curve.
// Clamps to curve.pwmPct[0] below tempC[0] and curve.pwmPct[4] above tempC[4].
constexpr uint8_t od_curve_interpolate_pwm(const OdFanCurve &curve, int32_t tempC) {
    if (tempC <= static_cast<int32_t>(curve.tempC[0])) {
        return curve.pwmPct[0];
    }
    if (tempC >= static_cast<int32_t>(curve.tempC[kNumOdFanCurvePoints - 1u])) {
        return curve.pwmPct[kNumOdFanCurvePoints - 1u];
    }
    for (uint32_t i = 1u; i < kNumOdFanCurvePoints; ++i) {
        const int32_t t0 = static_cast<int32_t>(curve.tempC[i - 1u]);
        const int32_t t1 = static_cast<int32_t>(curve.tempC[i]);
        if (tempC <= t1) {
            if (t1 <= t0) return curve.pwmPct[i];
            const int32_t p0 = static_cast<int32_t>(curve.pwmPct[i - 1u]);
            const int32_t p1 = static_cast<int32_t>(curve.pwmPct[i]);
            const int32_t dt = t1 - t0;
            const int32_t num = (tempC - t0) * (p1 - p0);
            const int32_t rounded = (num >= 0) ? ((num + dt / 2) / dt) : ((num - dt / 2) / dt);
            int32_t pwm = p0 + rounded;
            if (pwm < 0) pwm = 0;
            if (pwm > 100) pwm = 100;
            return static_cast<uint8_t>(pwm);
        }
    }
    return curve.pwmPct[kNumOdFanCurvePoints - 1u];
}

struct OdZeroRpmConfig {
    bool    enable      = false;
    uint8_t stopTempC   = 0u; // 0 = derive from startTemp - hysteresis or keep baseline
    uint8_t hysteresisC = 0u; // deadband between stop temp and spin-up start temp (0..25 C)
};

// Validates Zero-RPM enable, stop temperature, and hysteresis deadband against live
// hardware limits and (when active) the 5-point curve's start temperature.
constexpr OdValidationError od_validate_zero_rpm(const OdFanLimits &limits,
                                                 uint8_t baselineStopTempC,
                                                 const OdZeroRpmConfig &cfg,
                                                 bool hasCustomCurve,
                                                 const OdFanCurve &customCurve,
                                                 uint8_t *outResolvedStopTempC) {
    if (outResolvedStopTempC) *outResolvedStopTempC = baselineStopTempC;
    if (cfg.hysteresisC > kZeroRpmHysteresisMaxC) {
        return OdValidationError::ZeroRpmHysteresisOutOfRange;
    }

    const uint8_t safeStopCeiling =
        (limits.tempMax < kZeroRpmSafeStopMaxC) ? limits.tempMax : kZeroRpmSafeStopMaxC;

    if (!cfg.enable) {
        if (cfg.stopTempC != 0u) {
            if (!limits.fanCurveSupported ||
                cfg.stopTempC < limits.tempMin ||
                cfg.stopTempC > safeStopCeiling) {
                return OdValidationError::ZeroRpmStopTempOutOfRange;
            }
            if (outResolvedStopTempC) *outResolvedStopTempC = cfg.stopTempC;
        }
        return OdValidationError::Ok;
    }

    if (!limits.zeroFanSupported || !limits.fanCurveSupported) {
        return OdValidationError::ZeroRpmUnsupported;
    }

    uint8_t resolved = 0u;
    if (cfg.stopTempC != 0u) {
        if (cfg.stopTempC < limits.tempMin || cfg.stopTempC > safeStopCeiling) {
            return OdValidationError::ZeroRpmStopTempOutOfRange;
        }
        const uint32_t startNeeded = static_cast<uint32_t>(cfg.stopTempC) + cfg.hysteresisC;
        if (hasCustomCurve) {
            if (startNeeded > customCurve.tempC[0]) {
                return OdValidationError::ZeroRpmStopAboveStart;
            }
        } else if (startNeeded > limits.tempMax) {
            return OdValidationError::ZeroRpmStopTempOutOfRange;
        }
        resolved = cfg.stopTempC;
    } else if (hasCustomCurve) {
        if (cfg.hysteresisC > 0u) {
            if (customCurve.tempC[0] < cfg.hysteresisC) {
                return OdValidationError::ZeroRpmStopTempOutOfRange;
            }
            const uint8_t derived = static_cast<uint8_t>(customCurve.tempC[0] - cfg.hysteresisC);
            if (derived < limits.tempMin || derived > safeStopCeiling) {
                return OdValidationError::ZeroRpmStopTempOutOfRange;
            }
            resolved = derived;
        } else {
            if (baselineStopTempC < limits.tempMin || baselineStopTempC > safeStopCeiling) {
                return OdValidationError::ZeroRpmStopTempOutOfRange;
            }
            if (baselineStopTempC > customCurve.tempC[0]) {
                return OdValidationError::ZeroRpmStopAboveStart;
            }
            resolved = baselineStopTempC;
        }
    } else {
        if (baselineStopTempC < limits.tempMin || baselineStopTempC > safeStopCeiling) {
            return OdValidationError::ZeroRpmStopTempOutOfRange;
        }
        if (static_cast<uint32_t>(baselineStopTempC) + cfg.hysteresisC > limits.tempMax) {
            return OdValidationError::ZeroRpmStopTempOutOfRange;
        }
        resolved = baselineStopTempC;
    }

    if (outResolvedStopTempC) *outResolvedStopTempC = resolved;
    return OdValidationError::Ok;
}

// Stateful hysteresis evaluator for Zero-RPM spin-up/spin-down transitions.
// When fanStopped is true, fan remains at 0% until tempC >= stopTempC + hysteresisC.
// When spinning, fan continues following the 5-point curve until tempC <= stopTempC.
struct ZeroRpmHysteresisTracker {
    bool fanStopped = false;

    constexpr uint8_t evaluate(int32_t tempC,
                               const OdFanCurve &curve,
                               bool zeroRpmEnable,
                               uint8_t stopTempC,
                               uint8_t hysteresisC) {
        if (!zeroRpmEnable) {
            fanStopped = false;
            return od_curve_interpolate_pwm(curve, tempC);
        }
        const int32_t stopT = static_cast<int32_t>(stopTempC);
        const int32_t startT = stopT + static_cast<int32_t>(hysteresisC > 0u ? hysteresisC : 1u);
        if (fanStopped) {
            if (tempC >= startT) {
                fanStopped = false;
                return od_curve_interpolate_pwm(curve, tempC);
            }
            return 0u;
        }
        if (tempC <= stopT) {
            fanStopped = true;
            return 0u;
        }
        return od_curve_interpolate_pwm(curve, tempC);
    }
};

struct OdV2Limits {
    bool    vfSupported           = false;
    int16_t vfMinMv               = 0;     // max(boardMin, -120), always <= 0
    int16_t vfMaxMv               = 0;     // always 0 (undervolt only)
    bool    gfxclkOffsetSupported = false;
    int16_t gfxclkOffsetMinMhz    = 0;
    int16_t gfxclkOffsetMaxMhz    = 0;
};

constexpr bool od_parse_v2_limits(const OverDriveLimits_t &minLim,
                                  const OverDriveLimits_t &maxLim,
                                  OdV2Limits *out) {
    if (!out) return false;
    *out = OdV2Limits {};

    if ((maxLim.FeatureCtrlMask & kOdFeatureGfxVfCurveMask) != 0u) {
        // Use the tightest (least negative) lower bound across all 6 VF zones.
        int16_t tightestMin = minLim.VoltageOffsetPerZoneBoundary[0];
        for (uint32_t i = 1u; i < kNumOdVfCurvePoints; ++i) {
            if (minLim.VoltageOffsetPerZoneBoundary[i] > tightestMin) {
                tightestMin = minLim.VoltageOffsetPerZoneBoundary[i];
            }
        }
        if (tightestMin < 0) {
            out->vfMinMv = (tightestMin < kOdVfUndervoltFloorMv) ? kOdVfUndervoltFloorMv : tightestMin;
            out->vfMaxMv = kOdVfUndervoltMaxMv;
            out->vfSupported = true;
        }
    }

    if ((maxLim.FeatureCtrlMask & kOdFeatureGfxclkMask) != 0u) {
        const int16_t lo = minLim.GfxclkFoffset;
        const int16_t hi = maxLim.GfxclkFoffset;
        if (lo <= hi && (lo != 0 || hi != 0) &&
            lo >= kOdGfxclkOffsetSanityMin && hi <= kOdGfxclkOffsetSanityMax) {
            out->gfxclkOffsetMinMhz = lo;
            out->gfxclkOffsetMaxMhz = hi;
            out->gfxclkOffsetSupported = true;
        }
    }

    return out->vfSupported || out->gfxclkOffsetSupported;
}

constexpr int16_t od_clamp_vf_offset(const OdV2Limits &limits, int16_t mv) {
    if (!limits.vfSupported) return 0;
    if (mv > kOdVfUndervoltMaxMv) return kOdVfUndervoltMaxMv;
    if (mv < limits.vfMinMv) return limits.vfMinMv;
    return mv;
}

constexpr bool od_vf_offsets_valid(const OdV2Limits &limits,
                                   const int16_t offsets[kNumOdVfCurvePoints]) {
    if (!limits.vfSupported || !offsets) return false;
    for (uint32_t i = 0u; i < kNumOdVfCurvePoints; ++i) {
        if (offsets[i] > kOdVfUndervoltMaxMv) return false; // reject any overvolt
        if (offsets[i] < limits.vfMinMv) return false;      // reject below max(boardMin, -120)
    }
    return true;
}

constexpr bool od_gfxclk_offset_valid(const OdV2Limits &limits, int16_t offsetMhz) {
    if (!limits.gfxclkOffsetSupported) return false;
    return offsetMhz >= limits.gfxclkOffsetMinMhz && offsetMhz <= limits.gfxclkOffsetMaxMhz;
}

constexpr int16_t od_clamp_gfxclk_offset(const OdV2Limits &limits, int16_t offsetMhz) {
    if (!limits.gfxclkOffsetSupported) return 0;
    if (offsetMhz < limits.gfxclkOffsetMinMhz) return limits.gfxclkOffsetMinMhz;
    if (offsetMhz > limits.gfxclkOffsetMaxMhz) return limits.gfxclkOffsetMaxMhz;
    return offsetMhz;
}

struct OdCompositeDesired {
    bool       fanManualCurve        = false; // true = manual 5-point curve; false = firmware AUTO
    OdFanCurve curve                 {};
    bool       zeroRpmOverride       = false; // true = apply zeroRpmEnable/zeroRpmStopTemp; false = baseline
    bool       zeroRpmEnable         = false;
    uint8_t    zeroRpmStopTemp       = 0u;
    bool       pptActive             = false; // true = apply pptOffsetPct; false = baseline.Ppt
    bool       includePptMask        = false; // set kOdFeaturePptMask (for active PPT or explicit PPT stock reset)
    int16_t    pptOffsetPct          = 0;
    bool       vfActive              = false; // true = apply vfOffsetMv[0..5] (undervolt only)
    bool       includeVfMask         = false; // set kOdFeatureGfxVfCurveMask (active or stock reset)
    int16_t    vfOffsetMv[kNumOdVfCurvePoints] = {};
    bool       gfxclkOffsetActive    = false; // true = apply gfxclkOffsetMhz
    bool       includeGfxclkMask     = false; // set kOdFeatureGfxclkMask (active or stock reset)
    int16_t    gfxclkOffsetMhz       = 0;
};

// Encodes an atomic OverDriveTable_t combining fan curve, Zero-RPM stop temp,
// PPT%, GFX VF undervolt, and GfxclkFoffset over baseline. FeatureCtrlMask is
// restricted to kOdManagedFeatureV2Mask (UclkFmax and Vmax bits are never set).
constexpr bool od_encode_composite(const OverDriveTable_t &baseline,
                                   const OdFanLimits &fanLimits,
                                   const OdPptLimits &pptLimits,
                                   const OdCompositeDesired &desired,
                                   OverDriveTable_t *out,
                                   const OdV2Limits *v2Limits = nullptr) {
    if (!out) return false;
    *out = baseline;
    uint32_t mask = 0u;

    if (fanLimits.fanCurveSupported) {
        mask |= kOdFeatureFanCurveMask;
        if (desired.fanManualCurve) {
            for (uint32_t i = 0u; i < kNumOdFanCurvePoints; ++i) {
                out->FanLinearTempPoints[i] = desired.curve.tempC[i];
                out->FanLinearPwmPoints[i]  = desired.curve.pwmPct[i];
            }
            out->FanMode = kFanModeManualLinear;
        } else {
            for (uint32_t i = 0u; i < kNumOdFanMaxPoints; ++i) {
                out->FanLinearTempPoints[i] = baseline.FanLinearTempPoints[i];
                out->FanLinearPwmPoints[i]  = baseline.FanLinearPwmPoints[i];
            }
            out->FanMode = kFanModeAuto;
        }
    } else if (desired.fanManualCurve) {
        return false;
    }

    if (fanLimits.zeroFanSupported) {
        mask |= kOdFeatureZeroFanMask;
        if (desired.zeroRpmOverride) {
            out->FanZeroRpmEnable   = desired.zeroRpmEnable ? 1u : 0u;
            out->FanZeroRpmStopTemp = desired.zeroRpmStopTemp;
        } else {
            out->FanZeroRpmEnable   = baseline.FanZeroRpmEnable;
            out->FanZeroRpmStopTemp = baseline.FanZeroRpmStopTemp;
        }
    } else if (desired.zeroRpmOverride && desired.zeroRpmEnable) {
        return false;
    }

    if (desired.pptActive || desired.includePptMask) {
        if (!pptLimits.pptSupported) return false;
        const int16_t targetPpt = desired.pptActive ? desired.pptOffsetPct : baseline.Ppt;
        if (desired.pptActive && !od_ppt_in_range(pptLimits, targetPpt)) return false;
        out->Ppt = targetPpt;
        mask |= kOdFeaturePptMask;
    } else {
        out->Ppt = baseline.Ppt;
    }

    if (desired.vfActive || desired.includeVfMask) {
        if (!v2Limits || !v2Limits->vfSupported) return false;
        if (desired.vfActive) {
            if (!od_vf_offsets_valid(*v2Limits, desired.vfOffsetMv)) return false;
            for (uint32_t i = 0u; i < kNumOdVfCurvePoints; ++i) {
                out->VoltageOffsetPerZoneBoundary[i] = desired.vfOffsetMv[i];
            }
        } else {
            for (uint32_t i = 0u; i < kNumOdVfCurvePoints; ++i) {
                out->VoltageOffsetPerZoneBoundary[i] = baseline.VoltageOffsetPerZoneBoundary[i];
            }
        }
        mask |= kOdFeatureGfxVfCurveMask;
    } else {
        for (uint32_t i = 0u; i < kNumOdVfCurvePoints; ++i) {
            out->VoltageOffsetPerZoneBoundary[i] = baseline.VoltageOffsetPerZoneBoundary[i];
        }
    }

    if (desired.gfxclkOffsetActive || desired.includeGfxclkMask) {
        if (!v2Limits || !v2Limits->gfxclkOffsetSupported) return false;
        const int16_t targetOff = desired.gfxclkOffsetActive
            ? desired.gfxclkOffsetMhz
            : baseline.GfxclkFoffset;
        if (desired.gfxclkOffsetActive && !od_gfxclk_offset_valid(*v2Limits, targetOff)) {
            return false;
        }
        out->GfxclkFoffset = targetOff;
        mask |= kOdFeatureGfxclkMask;
    } else {
        out->GfxclkFoffset = baseline.GfxclkFoffset;
    }

    if (mask == 0u) return false;
    out->FeatureCtrlMask = mask & kOdManagedFeatureV2Mask;
    return true;
}

constexpr bool od_verify_readback_composite(const OverDriveTable_t &expected,
                                            const OverDriveTable_t &actual,
                                            bool checkFanCurve,
                                            bool checkZeroRpm,
                                            bool checkPpt,
                                            bool checkVf = false,
                                            bool checkGfxclkOffset = false) {
    if (checkFanCurve) {
        if (actual.FanMode != expected.FanMode) return false;
        if (expected.FanMode == kFanModeManualLinear) {
            for (uint32_t i = 0u; i < kNumOdFanCurvePoints; ++i) {
                if (actual.FanLinearTempPoints[i] != expected.FanLinearTempPoints[i]) return false;
                if (actual.FanLinearPwmPoints[i]  != expected.FanLinearPwmPoints[i])  return false;
            }
        }
    }
    if (checkZeroRpm) {
        if (actual.FanZeroRpmEnable != expected.FanZeroRpmEnable) return false;
        if (expected.FanZeroRpmEnable != 0u &&
            actual.FanZeroRpmStopTemp != expected.FanZeroRpmStopTemp) {
            return false;
        }
    }
    if (checkPpt) {
        if (actual.Ppt != expected.Ppt) return false;
    }
    if (checkVf) {
        for (uint32_t i = 0u; i < kNumOdVfCurvePoints; ++i) {
            if (actual.VoltageOffsetPerZoneBoundary[i] != expected.VoltageOffsetPerZoneBoundary[i]) {
                return false;
            }
        }
    }
    if (checkGfxclkOffset) {
        if (actual.GfxclkFoffset != expected.GfxclkFoffset) return false;
    }
    return true;
}

} // namespace amdgpu::smu14_od
