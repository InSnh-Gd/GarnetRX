// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Layout, ABI, PPTable offset, and fan-curve codec tests for smu14_od_pure.h,
// GarnetSmcOps.h, and GarnetUserClientABI.h.

#include "amd/smu14_od_pure.h"
#include "GarnetSmcOps.h"
#include "GarnetUserClientABI.h"

#include <cstdio>
#include <cstdint>
#include <cstring>

// Compile-time ABI pins for GarnetSmcOps.h and GarnetUserClientABI.h.
static_assert(GARNET_SMC_OPS_MAGIC == 0x434D5347u, "GarnetSmcOps magic must be 'GSMC'");
static_assert(GARNET_SMC_OPS_VERSION == 1u, "GarnetSmcOps version must be 1");
static_assert(GARNET_SMC_OPS_VERSION_V2 == 2u, "GarnetSmcOps V2 version must be 2");
static_assert(sizeof(GarnetFanState) == 48u, "GarnetFanState must be 48 B");
static_assert(sizeof(GarnetSmcOpsV1) == 48u, "GarnetSmcOpsV1 must be 48 B on LP64");
static_assert(sizeof(GarnetSmcOpsV2) == 56u, "GarnetSmcOpsV2 must be 56 B on LP64");
static_assert(sizeof(GarnetTelemetryV3) == 80u, "GarnetTelemetryV3 must stay 80 B");
static_assert(RDNA4_UC_ABI_VERSION == 8u, "UserClient ABI version must be 8");
static_assert(kGarnetUcFanGet == 22u && kRDNA4SelFanGet == 22u, "FanGet selector must be 22");
static_assert(kGarnetUcFanSet == 23u && kRDNA4SelFanSet == 23u, "FanSet selector must be 23");
static_assert(kGarnetUcOdGet == 24u && kRDNA4SelOdGet == 24u, "OdGet selector must be 24");
static_assert(kGarnetUcOdSet == 25u && kRDNA4SelOdSet == 25u, "OdSet selector must be 25");
static_assert(kGarnetUcHdrRefWhiteGet == 26u && kRDNA4SelHdrRefWhiteGet == 26u, "HdrRefWhiteGet selector must be 26");
static_assert(kGarnetUcHdrRefWhiteSet == 27u && kRDNA4SelHdrRefWhiteSet == 27u, "HdrRefWhiteSet selector must be 27");
static_assert(kGarnetUcOdV2Get == 28u && kRDNA4SelOdV2Get == 28u, "OdV2Get selector must be 28");
static_assert(kGarnetUcOdV2Set == 29u && kRDNA4SelOdV2Set == 29u, "OdV2Set selector must be 29");
static_assert(kGarnetUcGetUmqSnapshot == 30u && kRDNA4SelGetUmqSnapshot == 30u, "GetUmqSnapshot selector must be 30");
static_assert(kGarnetUcSelectorCount == 31u && kRDNA4SelCount == 31u, "Selector count must be 31");
static_assert(sizeof(RDNA4FanState) == 64u, "RDNA4FanState must be 64 B");
static_assert(sizeof(RDNA4FanRequest) == 16u, "RDNA4FanRequest must be 16 B");
static_assert(sizeof(RDNA4OdRequest) == 48u, "RDNA4OdRequest must be 48 B");
static_assert(sizeof(RDNA4OdState) == 128u, "RDNA4OdState must be 128 B");
static_assert(sizeof(RDNA4OdRequestV2) == 96u, "RDNA4OdRequestV2 must be 96 B");
static_assert(sizeof(RDNA4OdStateV2) == 256u, "RDNA4OdStateV2 must be 256 B");
static_assert(offsetof(RDNA4OdRequestV2, v2_flags) == 48u, "RDNA4OdRequestV2 keeps the V1 request as its prefix");
static_assert(offsetof(RDNA4OdRequestV2, vf_offset_mv) == 52u, "RDNA4OdRequestV2.vf_offset_mv offset");
static_assert(offsetof(RDNA4OdRequestV2, soft_min_mhz) == 66u, "RDNA4OdRequestV2.soft_min_mhz offset");
static_assert(offsetof(RDNA4OdRequestV2, busy_boost) == 70u, "RDNA4OdRequestV2.busy_boost offset");
static_assert(offsetof(RDNA4OdStateV2, v2_caps) == 128u, "RDNA4OdStateV2 keeps the V1 state as its prefix");
static_assert(offsetof(RDNA4OdStateV2, vf_offset_mv) == 136u, "RDNA4OdStateV2.vf_offset_mv offset");
static_assert(offsetof(RDNA4OdStateV2, rollback_state) == 168u, "RDNA4OdStateV2.rollback_state offset");
static_assert(sizeof(RDNA4HdrRefWhiteRequest) == 16u, "RDNA4HdrRefWhiteRequest must be 16 B");
static_assert(sizeof(RDNA4HdrRefWhiteHeadState) == 40u, "RDNA4HdrRefWhiteHeadState must be 40 B");
static_assert(sizeof(RDNA4HdrRefWhiteState) == 176u, "RDNA4HdrRefWhiteState must be 176 B");
static_assert(offsetof(RDNA4OdRequest, curve_temp_c) == 16u, "RDNA4OdRequest.curve_temp_c offset");
static_assert(offsetof(RDNA4OdRequest, curve_pwm_pct) == 24u, "RDNA4OdRequest.curve_pwm_pct offset");
static_assert(offsetof(RDNA4OdRequest, zero_rpm_enable) == 32u, "RDNA4OdRequest.zero_rpm_enable offset");
static_assert(offsetof(RDNA4OdRequest, ppt_offset_pct) == 36u, "RDNA4OdRequest.ppt_offset_pct offset");
static_assert(offsetof(RDNA4OdState, curve_temp_c) == 56u, "RDNA4OdState.curve_temp_c offset");
static_assert(offsetof(RDNA4OdState, curve_pwm_pct) == 64u, "RDNA4OdState.curve_pwm_pct offset");
static_assert(offsetof(RDNA4OdState, limit_pwm_min) == 72u, "RDNA4OdState.limit_pwm_min offset");
static_assert(offsetof(RDNA4OdState, zero_rpm_enable) == 76u, "RDNA4OdState.zero_rpm_enable offset");
static_assert(offsetof(RDNA4OdState, ppt_offset_pct) == 80u, "RDNA4OdState.ppt_offset_pct offset");
static_assert(offsetof(RDNA4OdState, ppt_active) == 88u, "RDNA4OdState.ppt_active offset");
static_assert(offsetof(RDNA4OdState, smu_driver_if_version) == 96u, "RDNA4OdState.smu_driver_if_version offset");
static_assert(offsetof(RDNA4OdState, smu_version_id) == 100u, "RDNA4OdState.smu_version_id offset");

namespace {

unsigned gRun  = 0u;
unsigned gFail = 0u;

void expect(bool cond, const char *what) {
    ++gRun;
    if (!cond) {
        ++gFail;
        std::printf("FAIL: %s\n", what);
    }
}

void expect_u(const char *what, uint64_t got, uint64_t want) {
    ++gRun;
    if (got != want) {
        ++gFail;
        std::printf("FAIL: %s: got %llu want %llu\n",
                    what, static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
    }
}

void test_pptable_offsets_and_header() {
    using namespace amdgpu::smu14_od;

    // Verified SMU 14.0.2 / 14.0.3 IF versions return exact BasicMin/BasicMax offsets.
    for (uint32_t ver = 0x2Eu; ver <= 0x36u; ++ver) {
        uint32_t maxOff = 0u;
        const uint32_t minOff = od_limits_offset_in_pptable(ver, &maxOff);
        expect_u("verified ifVer BasicMin offset", minOff, 4092u);
        expect_u("verified ifVer BasicMax offset", maxOff, 4188u);
    }

    // Unknown versions strictly fail closed (offset 0).
    const uint32_t badVers[] = { 0x00u, 0x01u, 0x2Du, 0x37u, 0x40u, 0xFFu, 0xFFFFFFFFu };
    for (uint32_t ver : badVers) {
        uint32_t maxOff = 999u;
        const uint32_t minOff = od_limits_offset_in_pptable(ver, &maxOff);
        expect_u("unknown ifVer BasicMin returns 0", minOff, 0u);
        expect_u("unknown ifVer BasicMax returns 0", maxOff, 0u);
    }

    // Header consistency accepts exact upstream offsets and tolerates zeroed fields.
    uint8_t hdr[kComboPptableHeaderBytes] {};
    expect(od_pptable_header_consistent(hdr, sizeof(hdr)), "zeroed header accepted");

    auto writeLe16 = [&](uint32_t off, uint16_t v) {
        hdr[off]     = static_cast<uint8_t>(v & 0xFFu);
        hdr[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    };
    writeLe16(kComboPptablePmfwStartOffsetField, kComboPptableExpectedPmfwStart);
    writeLe16(kComboPptableSkuStartOffsetField, kComboPptableExpectedSkuStart);
    writeLe16(kComboPptableSkuSizeField, kComboPptableExpectedSkuSize);
    uint16_t pOff = 0u, sOff = 0u, sSz = 0u;
    expect(od_pptable_header_consistent(hdr, sizeof(hdr), &pOff, &sOff, &sSz),
           "matching COMBO_PPTABLE header accepted");
    expect_u("parsed pmfw start offset", pOff, 1344u);
    expect_u("parsed sku start offset", sOff, 1372u);
    expect_u("parsed sku size", sSz, 3552u);

    writeLe16(kComboPptableSkuStartOffsetField, 1400u);
    expect(!od_pptable_header_consistent(hdr, sizeof(hdr)),
           "shifted sku start offset fails closed");

    writeLe16(kComboPptableSkuStartOffsetField, kComboPptableExpectedSkuStart);
    writeLe16(kComboPptableSkuSizeField, 3600u);
    expect(!od_pptable_header_consistent(hdr, sizeof(hdr)),
           "changed sku size fails closed");

    expect(!od_pptable_header_consistent(hdr, 8u), "truncated header fails closed");
}

void test_limits_parsing() {
    using namespace amdgpu::smu14_od;

    OverDriveLimits_t minLim {};
    OverDriveLimits_t maxLim {};
    OdFanLimits out {};

    expect(!od_parse_fan_limits(minLim, maxLim, &out), "zero masks fail closed");

    minLim.FeatureCtrlMask = 1u;
    maxLim.FeatureCtrlMask = kOdFeatureFanCurveMask | kOdFeatureZeroFanMask;
    minLim.FanLinearPwmPoints[0]  = 25u;
    maxLim.FanLinearPwmPoints[0]  = 100u;
    minLim.FanLinearTempPoints[0] = 30u;
    maxLim.FanLinearTempPoints[0] = 100u;
    minLim.FanZeroRpmEnable       = 0u;
    maxLim.FanZeroRpmEnable       = 1u;

    expect(od_parse_fan_limits(minLim, maxLim, &out), "valid fan limits parse");
    expect(out.fanCurveSupported && out.zeroFanSupported, "both fan curve and zero fan supported");
    expect_u("pwmMin", out.pwmMin, 25u);
    expect_u("pwmMax", out.pwmMax, 100u);
    expect_u("tempMin", out.tempMin, 30u);
    expect_u("tempMax", out.tempMax, 100u);

    // Zero temp range disables fan curve support even if feature bit is set.
    OverDriveLimits_t badMin = minLim, badMax = maxLim;
    badMin.FanLinearTempPoints[0] = 0u;
    badMax.FanLinearTempPoints[0] = 0u;
    expect(!od_parse_fan_limits(badMin, badMax, &out), "zero temp range fails closed");

    // PWM > 100 fails closed.
    badMin = minLim;
    badMax = maxLim;
    badMax.FanLinearPwmPoints[0] = 105u;
    expect(!od_parse_fan_limits(badMin, badMax, &out), "pwmMax > 100 fails closed");
}

void test_encode_decode_and_explicit_mask() {
    using namespace amdgpu::smu14_od;

    OverDriveTable_t base {};
    // Populate unrelated OD bits and non-fan fields in baseline to prove they never leak or mutate.
    base.FeatureCtrlMask = 0x3FFFu;
    base.GfxclkFoffset   = -50;
    base.UclkFmin        = 900u;
    base.UclkFmax        = 1250u;
    base.Ppt             = 5;
    base.VddGfxVmax      = 1120u;
    for (uint32_t i = 0u; i < kNumOdFanMaxPoints; ++i) {
        base.FanLinearTempPoints[i] = static_cast<uint8_t>(35u + i * 10u);
        base.FanLinearPwmPoints[i]  = static_cast<uint8_t>(20u + i * 15u);
    }
    base.FanZeroRpmEnable   = 1u;
    base.FanZeroRpmStopTemp = 55u;
    base.FanMode            = kFanModeAuto;
    base.MmHubPadding[7]    = 0xDEADBEEFu;

    OdFanCurve curve {};
    const uint8_t wantT[kNumOdFanCurvePoints] = { 40u, 60u, 75u, 85u, 95u };
    const uint8_t wantP[kNumOdFanCurvePoints] = { 50u, 50u, 50u, 80u, 100u };
    for (uint32_t i = 0u; i < kNumOdFanCurvePoints; ++i) {
        curve.tempC[i]  = wantT[i];
        curve.pwmPct[i] = wantP[i];
    }

    // 1. Manual curve encode with zero-fan supported.
    OverDriveTable_t enc {};
    od_encode_fan_manual(base, curve, /*zeroFanSupported=*/true, &enc);
    expect_u("manual mask contains ONLY FAN_CURVE|ZERO_FAN",
             enc.FeatureCtrlMask, kOdFeatureFanCurveMask | kOdFeatureZeroFanMask);
    expect((enc.FeatureCtrlMask & ~kOdFanAllowedFeatureMask) == 0u,
           "no clock/voltage/power OD bits set in manual mask");
    expect_u("manual FanMode", enc.FanMode, kFanModeManualLinear);
    expect_u("manual disables zero RPM", enc.FanZeroRpmEnable, 0u);
    expect_u("manual preserves stop temp", enc.FanZeroRpmStopTemp, 55u);
    expect(enc.GfxclkFoffset == -50 && enc.UclkFmax == 1250u && enc.Ppt == 5 &&
           enc.VddGfxVmax == 1120u && enc.MmHubPadding[7] == 0xDEADBEEFu,
           "non-fan baseline fields preserved verbatim");
    expect_u("point[5] preserved from baseline", enc.FanLinearTempPoints[5], base.FanLinearTempPoints[5]);

    OdFanDecode dec {};
    od_decode_fan(enc, &dec);
    expect_u("decode mask roundtrip", dec.featureCtrlMask, enc.FeatureCtrlMask);
    expect_u("decode mode roundtrip", dec.fanMode, kFanModeManualLinear);
    for (uint32_t i = 0u; i < kNumOdFanCurvePoints; ++i) {
        expect_u("decode temp point", dec.tempC[i], wantT[i]);
        expect_u("decode pwm point", dec.pwmPct[i], wantP[i]);
    }
    expect(od_verify_readback_manual(enc, enc), "exact manual readback verifies");

    OverDriveTable_t badRb = enc;
    badRb.FanLinearPwmPoints[2] = 30u;
    expect(!od_verify_readback_manual(enc, badRb), "mismatched pwm readback fails");
    badRb = enc;
    badRb.FanMode = kFanModeAuto;
    expect(!od_verify_readback_manual(enc, badRb), "auto mode readback fails manual verify");

    // 2. Manual encode without zero-fan support emits ONLY FAN_CURVE bit.
    od_encode_fan_manual(base, curve, /*zeroFanSupported=*/false, &enc);
    expect_u("manual mask without zeroFan contains ONLY FAN_CURVE",
             enc.FeatureCtrlMask, kOdFeatureFanCurveMask);

    // 3. 0% zero-RPM auto encode sets AUTO + FanZeroRpmEnable=1 and restores baseline curve.
    OverDriveTable_t zeroEnc {};
    od_encode_fan_zero_rpm_auto(base, /*zeroFanSupported=*/true, &zeroEnc);
    expect_u("zero-rpm mask", zeroEnc.FeatureCtrlMask,
             kOdFeatureFanCurveMask | kOdFeatureZeroFanMask);
    expect_u("zero-rpm FanMode is AUTO", zeroEnc.FanMode, kFanModeAuto);
    expect_u("zero-rpm FanZeroRpmEnable is 1", zeroEnc.FanZeroRpmEnable, 1u);
    expect_u("zero-rpm preserves stop temp", zeroEnc.FanZeroRpmStopTemp, 55u);
    expect(std::memcmp(zeroEnc.FanLinearPwmPoints, base.FanLinearPwmPoints, kNumOdFanMaxPoints) == 0,
           "zero-rpm restores baseline pwm points");
    expect(od_verify_readback_auto(zeroEnc), "zero-rpm readback verifies as AUTO");

    // 4. Restore AUTO uses baseline zero-RPM enable and curve with explicit mask.
    base.FanZeroRpmEnable = 0u;
    OverDriveTable_t restEnc {};
    od_encode_fan_restore_auto(base, /*zeroFanSupported=*/true, &restEnc);
    expect_u("restore mask explicit", restEnc.FeatureCtrlMask,
             kOdFeatureFanCurveMask | kOdFeatureZeroFanMask);
    expect_u("restore FanMode is AUTO", restEnc.FanMode, kFanModeAuto);
    expect_u("restore preserves baseline zeroRpmEnable=0", restEnc.FanZeroRpmEnable, 0u);
    expect(od_verify_readback_auto(restEnc), "restore readback verifies");
    restEnc.FanMode = kFanModeManualLinear;
    expect(!od_verify_readback_auto(restEnc), "restore readback rejects non-AUTO");
}

} // namespace

int main() {
    test_pptable_offsets_and_header();
    test_limits_parsing();
    test_encode_decode_and_explicit_mask();
    std::printf("smu14_od_layout_test: %u checks, %u failed\n", gRun, gFail);
    return gFail ? 1 : 0;
}
