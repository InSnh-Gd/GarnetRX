/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_xr10.cpp - Host ASan+UBSan unit tests for Apple XR10
 * (BGRA10_XR / BGRA10_XR_sRGB / BGR10_XR / BGR10_XR_sRGB) pixel encoding,
 * extended-sRGB transfer functions, 'w30r'/'w40a'/'w40m' vs 'l10r'/'R10k'/'RGhA'
 * IOSurface classification, GFX12 RGBA16Float backing state, and CPU transcoding.
 */
#include "native/gm_native_iosurface.h"
#include "native/gm_native_mtl_gfx_state.h"
#include "native/gm_native_xr10_pure.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace {

int g_tests_run = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                            \
        }                                                                        \
    } while (0)

using namespace gm::native;
using namespace gm::native::mtl;
using namespace gm::native::xr10;

int test_xr10_scalar_and_srgb_math() {
    ++g_tests_run;

    /* Exact XR10 anchor codepoints: 0 -> -384/510, 384 -> 0.0, 894 -> 1.0, 1022 -> 638/510, 1023 -> 639/510. */
    CHECK(std::fabs(xr10_code_to_double(0u) - (-384.0 / 510.0)) < 1e-12);
    CHECK(xr10_code_to_double(384u) == 0.0);
    CHECK(xr10_code_to_double(894u) == 1.0);
    CHECK(std::fabs(xr10_code_to_double(1022u) - (638.0 / 510.0)) < 1e-12);
    CHECK(std::fabs(xr10_code_to_double(1023u) - (639.0 / 510.0)) < 1e-12);

    /* Every 8-bit unorm value u8 in [0..255] maps cleanly to 2*u8 + 384 in [384..894]. */
    for (uint32_t u8 = 0u; u8 <= 255u; ++u8) {
        const uint32_t code = xr10_double_to_code(static_cast<double>(u8) / 255.0);
        CHECK(code == 384u + 2u * u8);
    }

    /* Exhaustive 1024-codepoint linear round-trip and monotonicity. */
    double prev_lin = -10.0;
    for (uint32_t c = 0u; c <= kXr10MaxCode; ++c) {
        const double v = xr10_code_to_double(c);
        CHECK(v > prev_lin);
        prev_lin = v;
        CHECK(xr10_double_to_code(v) == c);
    }

    /* NaN and out-of-range saturation. */
    const double qnan = std::numeric_limits<double>::quiet_NaN();
    const double pinf = std::numeric_limits<double>::infinity();
    CHECK(xr10_double_to_code(qnan) == kXr10ZeroCode);
    CHECK(xr10_double_to_code(-pinf) == 0u);
    CHECK(xr10_double_to_code(-2.0) == 0u);
    CHECK(xr10_double_to_code(+pinf) == kXr10MaxCode);
    CHECK(xr10_double_to_code(+5.0) == kXr10MaxCode);

    /* Alpha clamping: strictly [0.0, 1.0] -> [384..894]. */
    CHECK(xr10_alpha_to_code(qnan) == 384u);
    CHECK(xr10_alpha_to_code(-0.5) == 384u);
    CHECK(xr10_alpha_to_code(0.0) == 384u);
    CHECK(xr10_alpha_to_code(0.5) == 639u);
    CHECK(xr10_alpha_to_code(1.0) == 894u);
    CHECK(xr10_alpha_to_code(1.25) == 894u);
    CHECK(xr10_code_to_alpha(0u) == 0.0f);
    CHECK(xr10_code_to_alpha(384u) == 0.0f);
    CHECK(xr10_code_to_alpha(894u) == 1.0f);
    CHECK(xr10_code_to_alpha(1023u) == 1.0f);

    /* Extended sRGB signed reflection: eotf(-x) == -eotf(x) and oetf(-x) == -oetf(x). */
    const double min_srgb_lin = xr10_ext_srgb_eotf(kXr10MinVal);
    const double doc_max_srgb_lin = xr10_ext_srgb_eotf(kXr10DocMax);
    CHECK(std::fabs(min_srgb_lin - (-0.5271151)) < 1e-5);
    CHECK(std::fabs(doc_max_srgb_lin - 1.668942) < 1e-5);
    CHECK(xr10_ext_srgb_eotf(0.0) == 0.0);
    CHECK(xr10_ext_srgb_oetf(0.0) == 0.0);
    CHECK(std::fabs(xr10_ext_srgb_eotf(1.0) - 1.0) < 1e-12);
    CHECK(std::fabs(xr10_ext_srgb_oetf(1.0) - 1.0) < 1e-12);
    CHECK(xr10_ext_srgb_eotf(qnan) == 0.0);
    CHECK(xr10_ext_srgb_oetf(qnan) == 0.0);

    /* Exhaustive 1024-codepoint extended-sRGB EOTF -> OETF -> code round-trip. */
    double prev_srgb = -10.0;
    for (uint32_t c = 0u; c <= kXr10MaxCode; ++c) {
        const double enc = xr10_code_to_double(c);
        const double lin = xr10_ext_srgb_eotf(enc);
        CHECK(lin > prev_srgb);
        prev_srgb = lin;
        CHECK(std::fabs(xr10_ext_srgb_eotf(-enc) + lin) < 1e-12);
        const double reenc = xr10_ext_srgb_oetf(lin);
        CHECK(std::fabs(reenc - enc) < 1e-12);
        CHECK(xr10_double_to_code(reenc) == c);
    }
    return 0;
}

int test_packed_formats_and_fp16_bitexact_roundtrip() {
    ++g_tests_run;

    /* 1. Verify 32-bit BGR10_XR bit layout: B[9:0], G[19:10], R[29:20], pad[31:30]==0, alpha==1. */
    const uint32_t bgr_px = encode_bgr10_xr(1.0, 0.0, -384.0 / 510.0, false);
    CHECK((bgr_px & 0xC0000000u) == 0u);
    CHECK((bgr_px & 0x3FFu) == 0u);            /* B = -0.752941 */
    CHECK(((bgr_px >> 10) & 0x3FFu) == 384u);  /* G = 0.0 */
    CHECK(((bgr_px >> 20) & 0x3FFu) == 894u);  /* R = 1.0 */
    float rgba[4] = {};
    decode_bgr10_xr(bgr_px, false, rgba);
    CHECK(std::fabs(rgba[0] - 1.0f) < 1e-6f);
    CHECK(rgba[1] == 0.0f);
    CHECK(std::fabs(rgba[2] - static_cast<float>(-384.0 / 510.0)) < 1e-6f);
    CHECK(rgba[3] == 1.0f);

    /* 2. Verify 64-bit BGRA10_XR bit layout: 4 x uint16 LE with 10-bit payload in bits [15:6], low 6 == 0. */
    const uint64_t bgra_px = encode_bgra10_xr(639.0 / 510.0, -0.5, 0.25, 0.5, false);
    uint16_t lanes[4] = {};
    std::memcpy(lanes, &bgra_px, sizeof(lanes));
    for (uint16_t l : lanes) {
        CHECK((l & 0x3Fu) == 0u);
    }
    CHECK((lanes[0] >> 6) == xr10_double_to_code(0.25));          /* B */
    CHECK((lanes[1] >> 6) == xr10_double_to_code(-0.5));          /* G */
    CHECK((lanes[2] >> 6) == 1023u);                              /* R (EDR max) */
    CHECK((lanes[3] >> 6) == 639u);                               /* A = 0.5 */

    /* Alpha in BGRA10_XR_sRGB stays linear and clamped [0, 1]. */
    const uint64_t bgra_srgb_px = encode_bgra10_xr(-0.25, 0.5, 1.5, 1.5, true);
    decode_bgra10_xr(bgra_srgb_px, true, rgba);
    CHECK(std::fabs(rgba[0] - (-0.25f)) < 2e-3f);
    CHECK(std::fabs(rgba[1] - 0.5f) < 2e-3f);
    CHECK(std::fabs(rgba[2] - 1.5f) < 4e-3f);
    CHECK(rgba[3] == 1.0f);

    /* 3. Prove ALL 1024 XR10 codepoints round-trip bit-exactly through RGBA16Float GPU backing
     *    for all four formats (BGRA10_XR, BGRA10_XR_sRGB, BGR10_XR, BGR10_XR_sRGB), including
     *    all 4 BGR10_XR [31:30] spare-bit patterns {00, 01, 10, 11} via NaN-free finite FP16
     *    {0x0000, 0x3400, 0x3800, 0x3C00} = {0.0, 0.25, 0.5, 1.0}. */
    const uint16_t kWantTop2Bits[4] = {0x0000u, 0x3400u, 0x3800u, 0x3C00u};
    const float    kWantTop2Vals[4] = {0.0f, 0.25f, 0.5f, 1.0f};
    for (uint32_t t = 0u; t < 4u; ++t) {
        const uint16_t hbits = xr10_top2_to_fp16_bits(t);
        CHECK(hbits == kWantTop2Bits[t]);
        CHECK(xr10_fp16_bits_is_finite(hbits)); /* Zero NaN/Inf injection */
        CHECK(xr10_top2_to_fp16_alpha(t) == kWantTop2Vals[t]);
        CHECK(float_to_fp16_bits(kWantTop2Vals[t]) == hbits);
        CHECK(fp16_bits_to_float(hbits) == kWantTop2Vals[t]);
        CHECK(xr10_fp16_bits_to_top2(hbits) == t);
        CHECK(xr10_fp16_alpha_to_top2(static_cast<double>(kWantTop2Vals[t])) == t);
    }
    /* Threshold & NaN/out-of-range saturation for xr10_fp16_alpha_to_top2. */
    CHECK(xr10_fp16_alpha_to_top2(std::numeric_limits<double>::quiet_NaN()) == 0u);
    CHECK(xr10_fp16_alpha_to_top2(-1.0) == 0u);
    CHECK(xr10_fp16_alpha_to_top2(0.124) == 0u);
    CHECK(xr10_fp16_alpha_to_top2(0.125) == 1u);
    CHECK(xr10_fp16_alpha_to_top2(0.374) == 1u);
    CHECK(xr10_fp16_alpha_to_top2(0.375) == 2u);
    CHECK(xr10_fp16_alpha_to_top2(0.749) == 2u);
    CHECK(xr10_fp16_alpha_to_top2(0.75) == 3u);
    CHECK(xr10_fp16_alpha_to_top2(2.0) == 3u);

    const uint32_t kWidth = 1024u;
    std::vector<uint8_t> fp16_row(kWidth * 8u, 0u);

    for (uint32_t fmt : {kMtlFmtBGR10_XR, kMtlFmtBGR10_XR_sRGB}) {
        std::vector<uint32_t> src(kWidth), dst(kWidth, 0u);
        for (uint32_t i = 0u; i < kWidth; ++i) {
            const uint32_t r = i;
            const uint32_t g = 1023u - i;
            const uint32_t b = (i * 37u) & 0x3FFu;
            const uint32_t top2 = i & 3u; /* Exercise all {00, 01, 10, 11} */
            src[i] = b | (g << 10) | (r << 20) | (top2 << 30);
        }
        transcode_xr10_row_to_rgba16f(
            fmt, reinterpret_cast<const uint8_t *>(src.data()), fp16_row.data(), kWidth);
        /* Verify every GPU backing FP16 lane is finite (zero NaN bits!) and lane 3 matches exact top2 bits. */
        for (uint32_t i = 0u; i < kWidth; ++i) {
            uint16_t h[4] = {};
            std::memcpy(h, fp16_row.data() + static_cast<size_t>(i) * 8u, 8u);
            for (uint16_t lane : h) {
                CHECK(xr10_fp16_bits_is_finite(lane));
            }
            CHECK(h[3] == kWantTop2Bits[i & 3u]);
        }
        /* Simulate texture-to-texture GPU copy (raw 8-BPE R32G32_UINT copy of all 4 FP16 lanes):
         * non-11 spare bits {00, 01, 10} must survive verbatim! */
        std::vector<uint8_t> copied_fp16_row = fp16_row;
        transcode_rgba16f_row_to_xr10(
            fmt, copied_fp16_row.data(), reinterpret_cast<uint8_t *>(dst.data()), kWidth);
        for (uint32_t i = 0u; i < kWidth; ++i) {
            CHECK(dst[i] == src[i]);
        }
        /* Simulate render draw/clear overwriting FP16 alpha with 1.0 (0x3C00):
         * pack must emit [31:30] = 11 for every pixel while preserving RGB! */
        for (uint32_t i = 0u; i < kWidth; ++i) {
            const uint16_t one_fp16 = 0x3C00u;
            std::memcpy(copied_fp16_row.data() + static_cast<size_t>(i) * 8u + 6u, &one_fp16, 2u);
        }
        transcode_rgba16f_row_to_xr10(
            fmt, copied_fp16_row.data(), reinterpret_cast<uint8_t *>(dst.data()), kWidth);
        for (uint32_t i = 0u; i < kWidth; ++i) {
            CHECK((dst[i] >> 30) == 3u);
            CHECK((dst[i] & 0x3FFFFFFFu) == (src[i] & 0x3FFFFFFFu));
        }
    }

    for (uint32_t fmt : {kMtlFmtBGRA10_XR, kMtlFmtBGRA10_XR_sRGB}) {
        std::vector<uint64_t> src(kWidth), dst(kWidth, 0ull);
        for (uint32_t i = 0u; i < kWidth; ++i) {
            const uint64_t b = static_cast<uint64_t>(i << 6);
            const uint64_t g = static_cast<uint64_t>((1023u - i) << 6);
            const uint64_t r = static_cast<uint64_t>(((i * 19u) & 0x3FFu) << 6);
            /* Legal [0, 1] alpha codes span [384..894]. */
            const uint64_t a = static_cast<uint64_t>((384u + (i % 511u)) << 6);
            src[i] = b | (g << 16) | (r << 32) | (a << 48);
        }
        transcode_xr10_row_to_rgba16f(
            fmt, reinterpret_cast<const uint8_t *>(src.data()), fp16_row.data(), kWidth);
        transcode_rgba16f_row_to_xr10(
            fmt, fp16_row.data(), reinterpret_cast<uint8_t *>(dst.data()), kWidth);
        for (uint32_t i = 0u; i < kWidth; ++i) {
            CHECK(dst[i] == src[i]);
        }
    }
    return 0;
}

int test_iosurface_fourcc_classification() {
    ++g_tests_run;

    /* 'w30r' is Apple BGR10_XR (4 BPE), never PQ BGR10A2Unorm. */
    CHECK(classify_wide_gamut_iosurface(kFourccW30R, 4u) == WideGamutSurfaceKind::Xr10Packed32);
    CHECK(classify_wide_gamut_iosurface(kFourccW30R, 8u) == WideGamutSurfaceKind::Unknown);
    CHECK(classify_wide_gamut_iosurface(kFourccW40A, 8u) == WideGamutSurfaceKind::Xr10Packed64);
    CHECK(classify_wide_gamut_iosurface(kFourccW40M, 8u) == WideGamutSurfaceKind::Xr10Packed64);
    CHECK(classify_wide_gamut_iosurface(kFourccW40A, 4u) == WideGamutSurfaceKind::Unknown);

    /* Real PQ / standard 10-bit and FP16 HDR10 FourCCs stay cleanly distinct. */
    CHECK(classify_wide_gamut_iosurface(kFourccL10R, 4u) == WideGamutSurfaceKind::StandardUnorm10);
    CHECK(classify_wide_gamut_iosurface(kFourccAB30, 4u) == WideGamutSurfaceKind::StandardUnorm10);
    CHECK(classify_wide_gamut_iosurface(kFourccR10K, 4u) == WideGamutSurfaceKind::StandardUnorm10);
    CHECK(classify_wide_gamut_iosurface(kFourccRGhA, 8u) == WideGamutSurfaceKind::Float16);

    /* Compatibility & transcode matrix. */
    CHECK(xr10_iosurface_compatible(kMtlFmtBGR10_XR, kFourccW30R, 4u));
    CHECK(xr10_iosurface_requires_transcode(kMtlFmtBGR10_XR, kFourccW30R, 4u));
    CHECK(xr10_iosurface_compatible(kMtlFmtBGR10_XR_sRGB, kFourccW30R, 4u));
    CHECK(xr10_iosurface_requires_transcode(kMtlFmtBGR10_XR_sRGB, kFourccW30R, 4u));
    CHECK(!xr10_iosurface_compatible(kMtlFmtBGR10_XR, kFourccL10R, 4u));
    CHECK(!xr10_iosurface_compatible(kMtlFmtBGR10_XR, kFourccR10K, 4u));
    CHECK(!xr10_iosurface_compatible(kMtlFmtBGR10_XR, kFourccW30R, 8u));

    CHECK(xr10_iosurface_compatible(kMtlFmtBGRA10_XR, kFourccW40A, 8u));
    CHECK(xr10_iosurface_requires_transcode(kMtlFmtBGRA10_XR, kFourccW40A, 8u));
    CHECK(xr10_iosurface_compatible(kMtlFmtBGRA10_XR_sRGB, kFourccW40M, 8u));
    CHECK(xr10_iosurface_requires_transcode(kMtlFmtBGRA10_XR_sRGB, kFourccW40M, 8u));
    /* WindowServer linear FP16 convention: BGRA10_XR over 'RGhA' needs no XR10 transcode. */
    CHECK(xr10_iosurface_compatible(kMtlFmtBGRA10_XR, kFourccRGhA, 8u));
    CHECK(!xr10_iosurface_requires_transcode(kMtlFmtBGRA10_XR, kFourccRGhA, 8u));
    /* sRGB XR10 must never alias raw linear 'RGhA'. */
    CHECK(!xr10_iosurface_compatible(kMtlFmtBGRA10_XR_sRGB, kFourccRGhA, 8u));

    /* DCN scanout whitelist excludes XR10 ('w30r', 'w40a', 'w40m') while keeping 'l10r'/'AB30'/'RGhA'. */
    CHECK(!is_displayable_scanout_fourcc(kIosFourccW30R, 4u));
    CHECK(!is_displayable_scanout_fourcc(kIosFourccW40A, 8u));
    CHECK(!is_displayable_scanout_fourcc(kIosFourccW40M, 8u));
    CHECK(is_displayable_scanout_fourcc(kIosFourccL10R, 4u));
    CHECK(is_displayable_scanout_fourcc(kIosFourccAB30, 4u));
    CHECK(is_displayable_scanout_fourcc(kIosFourccRGhA, 8u));

    /* Pure-integer SDR present fallback for 'w30r'. */
    const uint32_t px_neg = 0u | (200u << 10) | (384u << 20);
    const uint32_t px_sdr = 384u | (639u << 10) | (894u << 20);
    const uint32_t px_edr = 1023u | (894u << 10) | (1023u << 20);
    CHECK(convert_w30r_pixel_to_bgra8(px_neg) == 0xFF000000u);
    CHECK(convert_w30r_pixel_to_bgra8(px_sdr) == 0xFFFF8000u);
    CHECK(convert_w30r_pixel_to_bgra8(px_edr) == 0xFFFFFFFFu);
    CHECK(convert_w30r_pixel_to_l10r(px_neg) == 0xC0000000u);
    CHECK(convert_w30r_pixel_to_l10r(px_sdr) == ((0x3u << 30) | (1023u << 20) | (512u << 10) | 0u));
    CHECK(convert_w30r_pixel_to_l10r(px_edr) == 0xFFFFFFFFu);
    return 0;
}

int test_gfx_state_and_cpu_region_transcode() {
    ++g_tests_run;

    for (uint32_t fmt : {kMtlFmtBGRA10_XR, kMtlFmtBGRA10_XR_sRGB,
                         kMtlFmtBGR10_XR, kMtlFmtBGR10_XR_sRGB}) {
        const MtlFormatTraits *ft = lookup_mtl_format_traits(fmt);
        CHECK(ft != nullptr);
        CHECK(ft->bpe == 8u); /* Physical RGBA16Float GPU backing */
        CHECK(ft->is_float && !ft->is_integer && !ft->is_compressed && !ft->is_depth);
        CHECK(ft->is_srgb == is_xr10_srgb_format(fmt));
        CHECK(ft->channels == (is_xr10_has_alpha(fmt) ? 4u : 3u));

        const gm_native_gfx_format_t gfmt = mtl_format_to_gfx_format(fmt);
        CHECK(static_cast<uint32_t>(gfmt) == fmt);
        CHECK(mtl_format_to_color_attachment_fmt(fmt) == 4u); /* GM_COLOR_FMT_RGBA16_FLOAT */

        /* Verify CB_COLOR_INFO matches RGBA16Float with BLEND_CLAMP == 0 (no [0,1] clamping). */
        uint32_t cb_xr = 0u, cb_fp16 = 0u;
        CHECK(gm_native_gfx_encode_cb_color_info(gfmt, false, &cb_xr));
        CHECK(gm_native_gfx_encode_cb_color_info(GM_NATIVE_FMT_RGBA16_FLOAT, false, &cb_fp16));
        CHECK(cb_xr == cb_fp16);
        CHECK((cb_xr & GM_NATIVE_CB_INFO_BLEND_CLAMP) == 0u);

        /* Same-format view allowed; cross-sRGB or FP16 reinterpretation fails closed. */
        CHECK(mtl_formats_view_compatible(fmt, fmt));
        CHECK(!mtl_formats_view_compatible(fmt, kMtlFmtRGBA16Float));
    }
    CHECK(!mtl_formats_view_compatible(kMtlFmtBGRA10_XR, kMtlFmtBGRA10_XR_sRGB));
    CHECK(!mtl_formats_view_compatible(kMtlFmtBGR10_XR, kMtlFmtBGR10_XR_sRGB));
    CHECK(!mtl_formats_view_compatible(kMtlFmtBGRA10_XR, kMtlFmtBGR10_XR));

    /* Render pipeline validation for BGR10_XR[_sRGB] (D6 finite-FP16 [31:30] draw = 1.0 -> 11):
     *  - Unmasks alpha write (bit 3) whenever any RGB channel is written
     *  - Enables separate-alpha CB blend (ZERO * src_a + ONE * FORCE_DST_ALPHA_1 = 1.0 = 0x3C00)
     *  - Remaps destination-alpha RGB blend factors assuming dst_a == 1.0
     *  - Suppresses writes when no RGB channel is written (None or Alpha-only)
     *  - Leaves BGRA10_XR[_sRGB] untouched. */
    RenderPipelineDescInput rpi;
    rpi.has_vertex_function = true;
    rpi.vertex_function_type = static_cast<uint64_t>(MtlFunctionType::Vertex);
    rpi.has_fragment_function = true;
    rpi.fragment_function_type = static_cast<uint64_t>(MtlFunctionType::Fragment);
    rpi.color_count = 5u;
    /* RT0: BGR10_XR non-blended, writeMask = RGB only (0xE -> GFX 0x7 -> unmasked 0xF). */
    rpi.colors[0].pixel_format = kMtlFmtBGR10_XR;
    rpi.colors[0].blend_enable = false;
    rpi.colors[0].write_mask = 0xEu;
    /* RT1: BGR10_XR_sRGB blended with DST_ALPHA / ONE_MINUS_DST_ALPHA, writeMask = Red only (0x8 -> 0x9). */
    rpi.colors[1].pixel_format = kMtlFmtBGR10_XR_sRGB;
    rpi.colors[1].blend_enable = true;
    rpi.colors[1].src_rgb = static_cast<uint64_t>(MtlBlendFactor::DestinationAlpha);
    rpi.colors[1].dst_rgb = static_cast<uint64_t>(MtlBlendFactor::OneMinusDestinationAlpha);
    rpi.colors[1].op_rgb = static_cast<uint64_t>(MtlBlendOperation::Add);
    rpi.colors[1].src_alpha = static_cast<uint64_t>(MtlBlendFactor::SourceAlpha);
    rpi.colors[1].dst_alpha = static_cast<uint64_t>(MtlBlendFactor::Zero);
    rpi.colors[1].write_mask = 0x8u; /* R only */
    /* RT2: BGR10_XR writeMask = Alpha only (0x1) -> suppressed to 0x0 so [31:30] is not clobbered. */
    rpi.colors[2].pixel_format = kMtlFmtBGR10_XR;
    rpi.colors[2].write_mask = 0x1u;
    /* RT3: BGR10_XR writeMask = None (0x0) -> stays 0x0. */
    rpi.colors[3].pixel_format = kMtlFmtBGR10_XR;
    rpi.colors[3].write_mask = 0x0u;
    /* RT4: BGRA10_XR non-blended, writeMask = All -> stays non-blended, 0xF. */
    rpi.colors[4].pixel_format = kMtlFmtBGRA10_XR;
    rpi.colors[4].blend_enable = false;
    rpi.colors[4].write_mask = 0xFu;

    gm_native_gfx_blend_state_t blends[8] = {};
    std::string err;
    CHECK(validate_render_pipeline_desc(rpi, blends, err) == MtlStatus::Ok);
    /* RT0: pass-through RGB + ZERO/ONE/ADD alpha + unmasked bit 3. */
    CHECK(blends[0].write_mask == 0xFu);
    CHECK(blends[0].blend_enable);
    CHECK(blends[0].src_rgb == GM_NATIVE_BLEND_ONE && blends[0].dst_rgb == GM_NATIVE_BLEND_ZERO &&
          blends[0].op_rgb == GM_NATIVE_BLEND_OP_ADD);
    CHECK(blends[0].src_alpha == GM_NATIVE_BLEND_ZERO && blends[0].dst_alpha == GM_NATIVE_BLEND_ONE &&
          blends[0].op_alpha == GM_NATIVE_BLEND_OP_ADD);
    const uint32_t cb_blend0 = gm_native_gfx_encode_blend_control(&blends[0]);
    CHECK((cb_blend0 & GM_NATIVE_CB_BLEND_ENABLE) != 0u);
    CHECK((cb_blend0 & GM_NATIVE_CB_BLEND_SEPARATE_ALPHA) != 0u);
    /* RT1: DST_ALPHA->ONE, ONE_MINUS_DST_ALPHA->ZERO, alpha forced ZERO/ONE/ADD, R+A unmasked. */
    CHECK(blends[1].write_mask == 0x9u);
    CHECK(blends[1].blend_enable);
    CHECK(blends[1].src_rgb == GM_NATIVE_BLEND_ONE && blends[1].dst_rgb == GM_NATIVE_BLEND_ZERO);
    CHECK(blends[1].src_alpha == GM_NATIVE_BLEND_ZERO && blends[1].dst_alpha == GM_NATIVE_BLEND_ONE &&
          blends[1].op_alpha == GM_NATIVE_BLEND_OP_ADD);
    /* RT2 & RT3: no RGB channel -> 0x0. */
    CHECK(blends[2].write_mask == 0x0u);
    CHECK(blends[3].write_mask == 0x0u);
    /* RT4: BGRA10_XR unaffected. */
    CHECK(blends[4].write_mask == 0xFu);
    CHECK(!blends[4].blend_enable);

    /* Verify GFX12 CB_COLOR0_ATTRIB.FORCE_DST_ALPHA_1 is enabled automatically on BGR10_XR[_sRGB]
     * and stays off on BGRA10_XR[_sRGB]. */
    CHECK(gm_native_gfx_format_forces_dst_alpha_1(GM_NATIVE_FMT_BGR10_XR));
    CHECK(gm_native_gfx_format_forces_dst_alpha_1(GM_NATIVE_FMT_BGR10_XR_SRGB));
    CHECK(!gm_native_gfx_format_forces_dst_alpha_1(GM_NATIVE_FMT_BGRA10_XR));
    CHECK(!gm_native_gfx_format_forces_dst_alpha_1(GM_NATIVE_FMT_BGRA10_XR_SRGB));
    CHECK(!gm_native_gfx_format_forces_dst_alpha_1(GM_NATIVE_FMT_RGBA16_FLOAT));

    /* Verify PM4 emission sets bit 2 (FORCE_DST_ALPHA_1) in CB_COLOR0_ATTRIB for BGR10_XR,
     * unmasks alpha in CB_TARGET_MASK, and emits separate-alpha blend (ZERO/ONE/ADD). */
    {
        std::vector<uint32_t> ib_buf(512u, 0u);
        gm_native_gfx_ib_chain_t chain;
        gm_native_gfx_ib_chain_init(&chain, 64u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, ib_buf.data(), 0x10000000ull,
                                               static_cast<uint32_t>(ib_buf.size())));
        gm_native_gfx_encoder_t enc;
        gm_native_gfx_encoder_init(&enc, &chain, nullptr, nullptr);
        gm_native_gfx_color_target_t targets[2] = {};
        targets[0].enabled = true;
        targets[0].gpu_va = 0x20000000ull;
        targets[0].format = GM_NATIVE_FMT_BGR10_XR;
        targets[0].width = 64u;
        targets[0].height = 64u;
        targets[0].sample_count = 1u;
        targets[0].blend = blends[0];
        targets[1].enabled = true;
        targets[1].gpu_va = 0x20100000ull;
        targets[1].format = GM_NATIVE_FMT_BGRA10_XR;
        targets[1].width = 64u;
        targets[1].height = 64u;
        targets[1].sample_count = 1u;
        targets[1].blend = blends[4];
        CHECK(gm_native_gfx_encoder_set_color_targets(&enc, targets, 2u));

        gm_native_gfx_ib_oracle_t oracle;
        gm_native_oracle_init(&oracle);
        const uint32_t used_dw = gm_native_gfx_ib_active(&chain)->len_dw;
        CHECK(gm_native_oracle_parse_chunk(&oracle, ib_buf.data(), used_dw, nullptr, nullptr));

        uint32_t attrib0 = 0u, attrib1 = 0u, tmask = 0u, blend0 = 0u, blend1 = 0u;
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028C60_CB_COLOR0_BASE + 0x0Cu, &attrib0));
        CHECK((attrib0 & (1u << 2)) != 0u); /* FORCE_DST_ALPHA_1 = 1 on BGR10_XR */
        CHECK(gm_native_oracle_get_reg(
            &oracle, GM_NATIVE_R_028C60_CB_COLOR0_BASE + GM_NATIVE_CB_COLOR_BLOCK_STRIDE + 0x0Cu, &attrib1));
        CHECK((attrib1 & (1u << 2)) == 0u); /* FORCE_DST_ALPHA_1 = 0 on BGRA10_XR */
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028850_CB_TARGET_MASK, &tmask));
        CHECK((tmask & 0xFFu) == 0xFFu);    /* Both RT0 (BGR10_XR) and RT1 (BGRA10_XR) write all 4 lanes */
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028780_CB_BLEND0_CONTROL, &blend0));
        CHECK(blend0 == cb_blend0);
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028780_CB_BLEND0_CONTROL + 4u, &blend1));
        CHECK(blend1 == 0u);
    }

    /* Clear color encoding clamps to XR10 range and forces alpha=1 (0x3C00 -> [31:30]=11) on BGR10_XR. */
    uint8_t px[16] = {};
    uint32_t bpe = 0u;
    CHECK(encode_clear_color_pixel(kMtlFmtBGR10_XR, -2.0, 0.5, 2.0, 0.2, px, bpe) && bpe == 8u);
    uint16_t h[4] = {};
    std::memcpy(h, px, 8u);
    CHECK(std::fabs(fp16_bits_to_float(h[0]) - static_cast<float>(kXr10MinVal)) < 2e-3f);
    CHECK(std::fabs(fp16_bits_to_float(h[1]) - 0.5f) < 1e-3f);
    CHECK(std::fabs(fp16_bits_to_float(h[2]) - static_cast<float>(kXr10MaxVal)) < 2e-3f);
    CHECK(h[3] == 0x3C00u && fp16_bits_to_float(h[3]) == 1.0f && xr10_fp16_bits_to_top2(h[3]) == 3u);

    uint32_t cwords[4] = {};
    CHECK(clear_color_shader_words(kMtlFmtBGRA10_XR, -0.5, 0.25, 1.25, 1.5, cwords));
    float cf[4] = {};
    std::memcpy(cf, cwords, sizeof(cf));
    CHECK(std::fabs(cf[0] - (-0.5f)) < 1e-6f && std::fabs(cf[2] - 1.25f) < 1e-6f && cf[3] == 1.0f);

    /* End-to-end linear BGR10_XR CPU region upload/download uses 4-BPE caller stride and 8-BPE GPU BO. */
    TexDescInput tdi;
    tdi.pixel_format = kMtlFmtBGR10_XR_sRGB;
    tdi.width = 16u;
    tdi.height = 4u;
    tdi.storage_mode = static_cast<uint64_t>(MtlStorageMode::Shared);
    ValidatedTexDesc td;
    CHECK(validate_texture_desc(tdi, 0ull, td, err) == MtlStatus::Ok);
    CHECK(td.bpe == 8u); /* Physical RGBA16Float */

    LinearTexLayout layout;
    CHECK(compute_linear_texture_layout(td, kGfx12LinearRowAlign, layout, err) == MtlStatus::Ok);
    std::vector<uint8_t> gpu_mem(static_cast<size_t>(layout.total_bytes), 0u);

    std::vector<uint32_t> src_xr(16u * 4u, 0u);
    for (uint32_t i = 0u; i < 64u; ++i) {
        const uint32_t r = (i * 15u) & 0x3FFu;
        const uint32_t g = (384u + i * 7u) & 0x3FFu;
        const uint32_t b = (1023u - i * 11u) & 0x3FFu;
        const uint32_t top2 = i & 3u; /* Preserve all 4 [31:30] spare-bit values */
        src_xr[i] = b | (g << 10) | (r << 20) | (top2 << 30);
    }
    TexRegionInput reg;
    reg.width = 16u;
    reg.height = 4u;
    reg.depth = 1u;
    reg.bytes_per_row = 16u * 4u; /* Packed 4-BPE BGR10_XR caller stride! */
    ValidatedTexRegion vr;
    CHECK(validate_texture_region(td, reg, true, vr, err) == MtlStatus::Ok);
    CHECK(vr.row_copy_bytes == 64u);
    CHECK(copy_texture_region_cpu(gpu_mem.data(), layout, td, vr, src_xr.data(), true, err) == MtlStatus::Ok);

    std::vector<uint32_t> dst_xr(16u * 4u, 0u);
    CHECK(copy_texture_region_cpu(gpu_mem.data(), layout, td, vr, dst_xr.data(), false, err) == MtlStatus::Ok);
    for (uint32_t i = 0u; i < 64u; ++i) {
        CHECK(dst_xr[i] == src_xr[i]);
    }

    /* Tiled CPU transfer bounce buffer sizes for 8-BPE GPU rows even when caller passes 4-BPE BGR10_XR. */
    TiledCpuTransferPlan tplan;
    CHECK(plan_tiled_texture_cpu_transfer(td, reg, true, false, false, tplan, err) == MtlStatus::Ok);
    CHECK(tplan.region.row_copy_bytes == 64u);   /* Caller BGR10_XR row: 16 * 4 */
    CHECK(tplan.bounce_row_pitch == 256u);       /* Aligned physical RGBA16F row: align256(16 * 8) */
    return 0;
}

int test_gpu_xr10_pack_unpack_gating() {
    ++g_tests_run;

    /* Format enum mapping must match NativeMetal-AMD 16c5026 gm_nir_meta_compute.h exactly. */
    CHECK(static_cast<uint8_t>(mtl_format_to_xr10_meta_format(kMtlFmtBGRA10_XR)) == 0u);
    CHECK(static_cast<uint8_t>(mtl_format_to_xr10_meta_format(kMtlFmtBGRA10_XR_sRGB)) == 1u);
    CHECK(static_cast<uint8_t>(mtl_format_to_xr10_meta_format(kMtlFmtBGR10_XR)) == 2u);
    CHECK(static_cast<uint8_t>(mtl_format_to_xr10_meta_format(kMtlFmtBGR10_XR_sRGB)) == 3u);
    CHECK(mtl_format_to_xr10_meta_format(kMtlFmtRGBA16Float) == Xr10MetaFormat::Invalid);
    CHECK(static_cast<uint8_t>(Xr10MetaDir::UnpackToRgba16f) == 0u);
    CHECK(static_cast<uint8_t>(Xr10MetaDir::PackFromRgba16f) == 1u);

    /* Kill-switch: default ON, GARNET_NATIVE_GPU_XR10=0 disables. */
    CHECK(xr10_gpu_copy_enabled_env(nullptr));
    CHECK(xr10_gpu_copy_enabled_env("1"));
    CHECK(xr10_gpu_copy_enabled_env(""));
    CHECK(!xr10_gpu_copy_enabled_env("0"));

    /* Buffer <-> texture GPU XR10 copy eligibility (linear & tiled, 2D & 3D, alignment & MSAA). */
    const uint64_t kBufVA = 0x10000000ull;
    const uint64_t kTexVA = 0x20000000ull;
    CHECK(xr10_buf_tex_copy_gpu_eligible(
        kMtlFmtBGR10_XR, 1u, 128u, 64u, 1u, kBufVA, 512u, 32768u, false, 0ull, 0u, 0u, true));
    CHECK(xr10_buf_tex_copy_gpu_eligible(
        kMtlFmtBGRA10_XR_sRGB, 1u, 64u, 64u, 4u, kBufVA, 512u, 32768u, true, kTexVA, 512u, 32768u, true));
    /* Kill-switch disables buffer<->texture GPU XR10 copy (fail-closed). */
    CHECK(!xr10_buf_tex_copy_gpu_eligible(
        kMtlFmtBGR10_XR, 1u, 128u, 64u, 1u, kBufVA, 512u, 32768u, false, 0ull, 0u, 0u, false));
    /* MSAA rejected. */
    CHECK(!xr10_buf_tex_copy_gpu_eligible(
        kMtlFmtBGR10_XR, 4u, 128u, 64u, 1u, kBufVA, 512u, 32768u, false, 0ull, 0u, 0u, true));
    /* Non-XR10 rejected. */
    CHECK(!xr10_buf_tex_copy_gpu_eligible(
        kMtlFmtRGBA16Float, 1u, 128u, 64u, 1u, kBufVA, 512u, 32768u, false, 0ull, 0u, 0u, true));
    /* Unaligned buffer VA / row pitch / slice pitch rejected (align_mul = 4). */
    CHECK(!xr10_buf_tex_copy_gpu_eligible(
        kMtlFmtBGR10_XR, 1u, 128u, 64u, 1u, kBufVA + 2ull, 512u, 32768u, false, 0ull, 0u, 0u, true));
    CHECK(!xr10_buf_tex_copy_gpu_eligible(
        kMtlFmtBGR10_XR, 1u, 128u, 64u, 1u, kBufVA, 514u, 32768u, false, 0ull, 0u, 0u, true));
    CHECK(!xr10_buf_tex_copy_gpu_eligible(
        kMtlFmtBGR10_XR, 1u, 128u, 64u, 2u, kBufVA, 512u, 32770u, false, 0ull, 0u, 0u, true));
    /* Linear texture with unaligned VA/pitch rejected. */
    CHECK(!xr10_buf_tex_copy_gpu_eligible(
        kMtlFmtBGR10_XR, 1u, 128u, 64u, 1u, kBufVA, 512u, 32768u, true, kTexVA + 2ull, 1024u, 65536u, true));

    /* MTLBuffer-backed & IOSurface XR10 sync routing policy:
     * - Small CPU-mapped surfaces (< 4096 pixels) stay on CPU transcode fallback.
     * - Large CPU-mapped surfaces (>= 4096 pixels) offload to GPU Compute UMQ.
     * - Non-CPU (Private) buffers ALWAYS use GPU path even when small (1x1).
     * - Non-GPU-mapped or kill-switched surfaces stay on CPU (or fail closed if non-CPU). */
    CHECK(!xr10_sync_should_use_gpu(
        kMtlFmtBGR10_XR, 32u, 32u, 1u, /*has_cpu=*/true, /*gpu_mapped=*/true,
        kBufVA, 128u, 4096u, kTexVA, 256u, 8192u, true));
    CHECK(xr10_sync_should_use_gpu(
        kMtlFmtBGR10_XR, 64u, 64u, 1u, /*has_cpu=*/true, /*gpu_mapped=*/true,
        kBufVA, 256u, 16384u, kTexVA, 512u, 32768u, true));
    CHECK(xr10_sync_should_use_gpu(
        kMtlFmtBGR10_XR, 1u, 1u, 1u, /*has_cpu=*/false, /*gpu_mapped=*/true,
        kBufVA, 4u, 4u, kTexVA, 256u, 256u, true));
    CHECK(!xr10_sync_should_use_gpu(
        kMtlFmtBGR10_XR, 64u, 64u, 1u, /*has_cpu=*/true, /*gpu_mapped=*/false,
        0ull, 256u, 16384u, kTexVA, 512u, 32768u, true));
    CHECK(!xr10_sync_should_use_gpu(
        kMtlFmtBGR10_XR, 64u, 64u, 1u, /*has_cpu=*/false, /*gpu_mapped=*/true,
        kBufVA, 256u, 16384u, kTexVA, 512u, 32768u, false));

    /* validate_buf_tex_copy accepts logical 4-BPE packed stride for BGR10_XR and 8-BPE for BGRA10_XR. */
    TexDescInput tdi;
    tdi.pixel_format = kMtlFmtBGR10_XR;
    tdi.width = 64u;
    tdi.height = 32u;
    tdi.storage_mode = static_cast<uint64_t>(MtlStorageMode::Private);
    ValidatedTexDesc td;
    std::string err;
    CHECK(validate_texture_desc(tdi, 0ull, td, err) == MtlStatus::Ok);
    BufTexCopyValidation v;
    /* 64 * 4 = 256 bytes/row * 32 = 8192 bytes total packed BGR10_XR. */
    CHECK(validate_buf_tex_copy(true, 8192ull, 0ull, 256ull, 8192ull, td, 0u, 0u,
                                0u, 0u, 0u, 64u, 32u, 1u, v, err) == MtlStatus::Ok);
    CHECK(v.row_bytes == 256ull && v.min_buf_bytes == 8192ull);
    /* Too-small buffer (8188 bytes) rejected out-of-bounds. */
    CHECK(validate_buf_tex_copy(true, 8188ull, 0ull, 256ull, 8192ull, td, 0u, 0u,
                                0u, 0u, 0u, 64u, 32u, 1u, v, err) == MtlStatus::OutOfBounds);
    return 0;
}

} // namespace

int main() {
    if (test_xr10_scalar_and_srgb_math() != 0) return 1;
    if (test_packed_formats_and_fp16_bitexact_roundtrip() != 0) return 1;
    if (test_iosurface_fourcc_classification() != 0) return 1;
    if (test_gfx_state_and_cpu_region_transcode() != 0) return 1;
    if (test_gpu_xr10_pack_unpack_gating() != 0) return 1;
    std::printf("PASS: test_native_m3_xr10 (%d tests)\n", g_tests_run);
    return 0;
}
