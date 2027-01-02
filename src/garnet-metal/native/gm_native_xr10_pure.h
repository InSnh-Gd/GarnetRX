/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_xr10_pure.h - Apple XR10 (BGRA10_XR / BGR10_XR linear and sRGB)
 * pixel encoding, extended-sRGB signed-reflection transfer functions,
 * NaN-free finite-FP16 [31:30] spare-bit preservation, IOSurface FourCC
 * classification ('w30r'/'w40a'/'w40m' vs 'l10r'/'R10k'/'RGhA'), linear
 * RGBA16Float GPU-backing row transcoders, and Compute UMQ GPU pack/unpack
 * eligibility/ABI helpers (matching NativeMetal-AMD gm_nir_meta_blit).
 *
 * GFX12 hardware (SQ_IMG_RSRC / CB_COLOR_INFO) and DCN 4.01 HUBP have no native
 * (u - 384) / 510 fixed-point format. Garnet backs XR10 textures on GPU with
 * linear RGBA16Float (8 BPE), whose 10-bit significand round-trips all 1024
 * XR10 codepoints bit-exactly while preserving negative extended-gamut and >1.0
 * EDR values across sampling, filtering, and blending.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_XR10_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_XR10_PURE_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace gm::native::xr10 {

/* Apple MTLPixelFormat numeric values for Extended Range 10-bit formats. */
inline constexpr uint32_t kMtlFmtBGRA10_XR      = 552u;
inline constexpr uint32_t kMtlFmtBGRA10_XR_sRGB = 553u;
inline constexpr uint32_t kMtlFmtBGR10_XR       = 554u;
inline constexpr uint32_t kMtlFmtBGR10_XR_sRGB  = 555u;
inline constexpr uint32_t kMtlFmtRGBA16Float    = 115u;

/* CoreVideo / IOSurface FourCCs (big-endian OSType numeric values). */
inline constexpr uint32_t kFourccL10R = 0x6C313072u; /* 'l10r' ARGB2101010 LE Unorm / PQ wire */
inline constexpr uint32_t kFourccW30R = 0x77333072u; /* 'w30r' 30RGBLEPackedWideGamut (BGR10_XR) */
inline constexpr uint32_t kFourccW40A = 0x77343061u; /* 'w40a' 40ARGBLEWideGamut (BGRA10_XR) */
inline constexpr uint32_t kFourccW40M = 0x7734306Du; /* 'w40m' 40ARGBLEWideGamutPremultiplied */
inline constexpr uint32_t kFourccAB30 = 0x41423330u; /* 'AB30' ABGR2101010 Unorm */
inline constexpr uint32_t kFourccR10K = 0x5231306Bu; /* 'R10k' RGB10A2 Unorm */
inline constexpr uint32_t kFourccRGhA = 0x52476841u; /* 'RGhA' 64RGBAHalf (RGBA16Float) */

/* Apple XR10 fixed-point constants: float = (code - 384) / 510. */
inline constexpr uint32_t kXr10Mask     = 0x3FFu;
inline constexpr uint32_t kXr10MaxCode  = 1023u;
inline constexpr uint32_t kXr10ZeroCode = 384u;
inline constexpr uint32_t kXr10OneCode  = 894u; /* 384 + 510 */
inline constexpr double   kXr10Bias     = 384.0;
inline constexpr double   kXr10Scale    = 510.0;
inline constexpr double   kXr10MinVal   = -384.0 / 510.0; /* -0.7529411765 */
inline constexpr double   kXr10MaxVal   =  639.0 / 510.0; /* +1.2529411765 (code 1023) */
inline constexpr double   kXr10DocMax   =  638.0 / 510.0; /* +1.2509803922 (code 1022) */

/* ---- Format & FourCC Predicates ---- */

constexpr bool is_xr10_mtl_format(uint32_t mtl_fmt) {
    return mtl_fmt == kMtlFmtBGRA10_XR || mtl_fmt == kMtlFmtBGRA10_XR_sRGB ||
           mtl_fmt == kMtlFmtBGR10_XR || mtl_fmt == kMtlFmtBGR10_XR_sRGB;
}

constexpr bool is_xr10_srgb_format(uint32_t mtl_fmt) {
    return mtl_fmt == kMtlFmtBGRA10_XR_sRGB || mtl_fmt == kMtlFmtBGR10_XR_sRGB;
}

constexpr bool is_xr10_has_alpha(uint32_t mtl_fmt) {
    return mtl_fmt == kMtlFmtBGRA10_XR || mtl_fmt == kMtlFmtBGRA10_XR_sRGB;
}

/* Packed external API/IOSurface bytes per pixel (4 for BGR10_XR*, 8 for BGRA10_XR*). */
constexpr uint32_t xr10_logical_bpe(uint32_t mtl_fmt) {
    if (mtl_fmt == kMtlFmtBGRA10_XR || mtl_fmt == kMtlFmtBGRA10_XR_sRGB) return 8u;
    if (mtl_fmt == kMtlFmtBGR10_XR || mtl_fmt == kMtlFmtBGR10_XR_sRGB) return 4u;
    return 0u;
}

/* Physical GFX12 GPU backing bytes per pixel (8 BPE RGBA16Float for all XR10 formats). */
constexpr uint32_t xr10_physical_bpe(uint32_t mtl_fmt) {
    return is_xr10_mtl_format(mtl_fmt) ? 8u : 0u;
}

constexpr bool is_xr10_fourcc(uint32_t fourcc) {
    return fourcc == kFourccW30R || fourcc == kFourccW40A || fourcc == kFourccW40M;
}

enum class WideGamutSurfaceKind : uint8_t {
    Unknown         = 0u,
    StandardUnorm10 = 1u, /* 'l10r' / 'AB30' / 'R10k' ([0,1] Unorm or wire PQ) */
    Xr10Packed32    = 2u, /* 'w30r' (BGR10_XR 32-bit packed) */
    Xr10Packed64    = 3u, /* 'w40a' / 'w40m' (BGRA10_XR 64-bit 4x16 shifted) */
    Float16         = 4u, /* 'RGhA' (RGBA16Float 64-bit IEEE-754 binary16) */
};

constexpr WideGamutSurfaceKind classify_wide_gamut_iosurface(uint32_t fourcc, uint32_t bpe) {
    if ((fourcc == kFourccL10R || fourcc == kFourccAB30 || fourcc == kFourccR10K) && bpe == 4u)
        return WideGamutSurfaceKind::StandardUnorm10;
    if (fourcc == kFourccW30R && bpe == 4u)
        return WideGamutSurfaceKind::Xr10Packed32;
    if ((fourcc == kFourccW40A || fourcc == kFourccW40M) && bpe == 8u)
        return WideGamutSurfaceKind::Xr10Packed64;
    if (fourcc == kFourccRGhA && bpe == 8u)
        return WideGamutSurfaceKind::Float16;
    return WideGamutSurfaceKind::Unknown;
}

constexpr uint32_t xr10_default_fourcc(uint32_t mtl_fmt) {
    if (mtl_fmt == kMtlFmtBGRA10_XR || mtl_fmt == kMtlFmtBGRA10_XR_sRGB) return kFourccW40A;
    if (mtl_fmt == kMtlFmtBGR10_XR || mtl_fmt == kMtlFmtBGR10_XR_sRGB) return kFourccW30R;
    return 0u;
}

/* Validate IOSurface (fourcc, bpe) compatibility with an XR10 Metal pixel format.
 * Allows native XR10 FourCCs ('w30r' 4B / 'w40a','w40m' 8B), untyped (fourcc==0)
 * with matching logical BPE, and WindowServer's private linear FP16 convention
 * (BGRA10_XR over 'RGhA' 8B). Rejects mismatched BPE or non-XR10 10-bit FourCCs. */
constexpr bool xr10_iosurface_compatible(uint32_t mtl_fmt, uint32_t fourcc, uint32_t bpe) {
    if (!is_xr10_mtl_format(mtl_fmt)) return false;
    const uint32_t want_bpe = xr10_logical_bpe(mtl_fmt);
    if (bpe != want_bpe) return false;
    if (fourcc == 0u) return true;
    if (mtl_fmt == kMtlFmtBGR10_XR || mtl_fmt == kMtlFmtBGR10_XR_sRGB)
        return fourcc == kFourccW30R;
    if (mtl_fmt == kMtlFmtBGRA10_XR)
        return fourcc == kFourccW40A || fourcc == kFourccW40M || fourcc == kFourccRGhA;
    return fourcc == kFourccW40A || fourcc == kFourccW40M;
}

/* True when the IOSurface memory holds packed XR10 fixed-point bits requiring
 * XR10 <-> linear RGBA16Float transcoding at sync boundaries. False for linear
 * BGRA10_XR aliasing an FP16 'RGhA' surface where memory is already binary16. */
constexpr bool xr10_iosurface_requires_transcode(uint32_t mtl_fmt, uint32_t fourcc, uint32_t bpe) {
    if (!xr10_iosurface_compatible(mtl_fmt, fourcc, bpe)) return false;
    if (mtl_fmt == kMtlFmtBGRA10_XR && fourcc == kFourccRGhA && bpe == 8u) return false;
    return true;
}

/* ---- Scalar XR10 & Extended-sRGB Transfer Functions ---- */

constexpr double xr10_code_to_double(uint32_t code) {
    return (static_cast<double>(code & kXr10Mask) - kXr10Bias) / kXr10Scale;
}

constexpr float xr10_code_to_float(uint32_t code) {
    return static_cast<float>(xr10_code_to_double(code));
}

inline uint32_t xr10_double_to_code(double v) {
    if (std::isnan(v)) return kXr10ZeroCode;
    const double scaled = v * kXr10Scale + kXr10Bias;
    if (scaled <= 0.0) return 0u;
    if (scaled >= static_cast<double>(kXr10MaxCode)) return kXr10MaxCode;
    return static_cast<uint32_t>(std::llround(scaled));
}

inline uint32_t xr10_float_to_code(float v) {
    return xr10_double_to_code(static_cast<double>(v));
}

/* Metal specifies BGRA10_XR alpha is always linear and clamped to [0.0, 1.0]. */
inline uint32_t xr10_alpha_to_code(double a) {
    if (std::isnan(a) || a <= 0.0) return kXr10ZeroCode;
    if (a >= 1.0) return kXr10OneCode;
    return static_cast<uint32_t>(std::llround(a * kXr10Scale + kXr10Bias));
}

constexpr float xr10_code_to_alpha(uint32_t code) {
    const uint32_t c = code & kXr10Mask;
    if (c <= kXr10ZeroCode) return 0.0f;
    if (c >= kXr10OneCode) return 1.0f;
    return static_cast<float>((static_cast<double>(c) - kXr10Bias) / kXr10Scale);
}

/* Signed-reflection extended sRGB EOTF (encoded -> linear): sign(s) * sRGB_EOTF(|s|). */
inline double xr10_ext_srgb_eotf(double s) {
    if (std::isnan(s) || s == 0.0) return 0.0;
    const double a = std::fabs(s);
    const double lin = (a <= 0.04045) ? (a / 12.92) : std::pow((a + 0.055) / 1.055, 2.4);
    return (s < 0.0) ? -lin : lin;
}

/* Signed-reflection extended sRGB OETF (linear -> encoded): sign(l) * sRGB_OETF(|l|). */
inline double xr10_ext_srgb_oetf(double l) {
    if (std::isnan(l) || l == 0.0) return 0.0;
    const double a = std::fabs(l);
    const double enc = (a <= 0.0031308) ? (a * 12.92) : (1.055 * std::pow(a, 1.0 / 2.4) - 0.055);
    return (l < 0.0) ? -enc : enc;
}

/* Clamp a linear clear/input channel to the representable linear range of the XR10 format. */
inline double xr10_clamp_linear_channel(double v, bool is_srgb) {
    if (std::isnan(v)) return 0.0;
    const double lo = is_srgb ? xr10_ext_srgb_eotf(kXr10MinVal) : kXr10MinVal;
    const double hi = is_srgb ? xr10_ext_srgb_eotf(kXr10MaxVal) : kXr10MaxVal;
    if (v <= lo) return lo;
    if (v >= hi) return hi;
    return v;
}

/* ---- NaN-Free Finite FP16 [31:30] Spare-Bit Preservation (BGR10_XR*) ---- */

/* Exact IEEE-754 binary16 bit patterns for BGR10_XR bits [31:30] = {00, 01, 10, 11}:
 * {0.0, 0.25, 0.5, 1.0} = {0x0000, 0x3400, 0x3800, 0x3C00}.
 * All four values are finite normal/zero FP16 (zero NaN injection), matching Apple M5
 * render/clear alpha = 1.0 -> [31:30] = 11 and NativeMetal-AMD gm_nir_meta_blit. */
inline constexpr uint16_t kXr10Top2Fp16Bits[4] = {0x0000u, 0x3400u, 0x3800u, 0x3C00u};
inline constexpr float    kXr10Top2Fp16Vals[4] = {0.0f, 0.25f, 0.5f, 1.0f};

constexpr bool xr10_fp16_bits_is_finite(uint16_t h) {
    return (h & 0x7C00u) != 0x7C00u;
}

constexpr uint16_t xr10_top2_to_fp16_bits(uint32_t top2) {
    return kXr10Top2Fp16Bits[top2 & 3u];
}

constexpr float xr10_top2_to_fp16_alpha(uint32_t top2) {
    return kXr10Top2Fp16Vals[top2 & 3u];
}

/* Thresholds {0.125, 0.375, 0.75} match NativeMetal-AMD xr10_fp16_alpha_to_top2_nir. */
inline uint32_t xr10_fp16_alpha_to_top2(double a) {
    if (std::isnan(a)) return 0u;
    if (a < 0.125) return 0u;
    if (a < 0.375) return 1u;
    if (a < 0.75) return 2u;
    return 3u;
}

/* ---- Packed Pixel Encode / Decode ---- */

/* 32-bit BGR10_XR / BGR10_XR_sRGB / 'w30r': B[9:0] G[19:10] R[29:20] top2[31:30]. */
inline uint32_t encode_bgr10_xr(double r, double g, double b, bool is_srgb, uint32_t top2 = 0u) {
    const double re = is_srgb ? xr10_ext_srgb_oetf(r) : r;
    const double ge = is_srgb ? xr10_ext_srgb_oetf(g) : g;
    const double be = is_srgb ? xr10_ext_srgb_oetf(b) : b;
    const uint32_t rc = xr10_double_to_code(re);
    const uint32_t gc = xr10_double_to_code(ge);
    const uint32_t bc = xr10_double_to_code(be);
    return bc | (gc << 10) | (rc << 20) | ((top2 & 3u) << 30);
}

/* Semantic BGR10_XR decode (shader-visible alpha is always 1.0 via SQ_IMG_RSRC {X,Y,Z,1}). */
inline void decode_bgr10_xr(uint32_t px, bool is_srgb, float out_rgba[4]) {
    const double b = xr10_code_to_double(px & kXr10Mask);
    const double g = xr10_code_to_double((px >> 10) & kXr10Mask);
    const double r = xr10_code_to_double((px >> 20) & kXr10Mask);
    out_rgba[0] = static_cast<float>(is_srgb ? xr10_ext_srgb_eotf(r) : r);
    out_rgba[1] = static_cast<float>(is_srgb ? xr10_ext_srgb_eotf(g) : g);
    out_rgba[2] = static_cast<float>(is_srgb ? xr10_ext_srgb_eotf(b) : b);
    out_rgba[3] = 1.0f;
}

/* RGBA16Float GPU-backing BGR10_XR decode preserving bits [31:30] in finite FP16 alpha. */
inline void decode_bgr10_xr_backing(uint32_t px, bool is_srgb, float out_rgba[4]) {
    decode_bgr10_xr(px, is_srgb, out_rgba);
    out_rgba[3] = xr10_top2_to_fp16_alpha((px >> 30) & 3u);
}

/* 64-bit BGRA10_XR / BGRA10_XR_sRGB / 'w40a': 4 x uint16 LE [B<<6, G<<6, R<<6, A<<6]. */
inline uint64_t encode_bgra10_xr(double r, double g, double b, double a, bool is_srgb) {
    const double re = is_srgb ? xr10_ext_srgb_oetf(r) : r;
    const double ge = is_srgb ? xr10_ext_srgb_oetf(g) : g;
    const double be = is_srgb ? xr10_ext_srgb_oetf(b) : b;
    const uint64_t b16 = static_cast<uint64_t>(xr10_double_to_code(be) << 6);
    const uint64_t g16 = static_cast<uint64_t>(xr10_double_to_code(ge) << 6);
    const uint64_t r16 = static_cast<uint64_t>(xr10_double_to_code(re) << 6);
    const uint64_t a16 = static_cast<uint64_t>(xr10_alpha_to_code(a) << 6);
    return b16 | (g16 << 16) | (r16 << 32) | (a16 << 48);
}

inline void decode_bgra10_xr(uint64_t px, bool is_srgb, float out_rgba[4]) {
    const uint32_t bc = static_cast<uint32_t>((px >> 6) & kXr10Mask);
    const uint32_t gc = static_cast<uint32_t>((px >> 22) & kXr10Mask);
    const uint32_t rc = static_cast<uint32_t>((px >> 38) & kXr10Mask);
    const uint32_t ac = static_cast<uint32_t>((px >> 54) & kXr10Mask);
    const double b = xr10_code_to_double(bc);
    const double g = xr10_code_to_double(gc);
    const double r = xr10_code_to_double(rc);
    out_rgba[0] = static_cast<float>(is_srgb ? xr10_ext_srgb_eotf(r) : r);
    out_rgba[1] = static_cast<float>(is_srgb ? xr10_ext_srgb_eotf(g) : g);
    out_rgba[2] = static_cast<float>(is_srgb ? xr10_ext_srgb_eotf(b) : b);
    out_rgba[3] = xr10_code_to_alpha(ac);
}

/* ---- IEEE-754 binary16 (FP16) Exact Conversion ---- */

inline uint16_t float_to_fp16_bits(float f) {
    uint32_t bits = 0u;
    std::memcpy(&bits, &f, 4u);
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x007FFFFFu;
    if (exp <= 0) {
        if (exp < -10) return static_cast<uint16_t>(sign);
        mant |= 0x00800000u;
        const uint32_t shift = static_cast<uint32_t>(14 - exp);
        const uint32_t round_bit = 1u << (shift - 1u);
        const uint32_t sticky = (mant & (round_bit - 1u)) != 0u ? 1u : 0u;
        const uint32_t lsb = (mant >> shift) & 1u;
        const uint32_t rounded = (mant >> shift) + (((mant & round_bit) && (sticky || lsb)) ? 1u : 0u);
        return static_cast<uint16_t>(sign | rounded);
    }
    if (exp >= 31) {
        if (((bits >> 23) & 0xFFu) == 0xFFu && mant != 0u)
            return static_cast<uint16_t>(sign | 0x7E00u | (mant >> 13));
        return static_cast<uint16_t>(sign | 0x7C00u);
    }
    /* Round-to-nearest-even into 10-bit significand; carry into exponent on mantissa overflow. */
    const uint32_t round_bias = 0x0FFFu + ((mant >> 13) & 1u);
    return static_cast<uint16_t>(sign | ((static_cast<uint32_t>(exp) << 10) + ((mant + round_bias) >> 13)));
}

inline float fp16_bits_to_float(uint16_t h) {
    const uint32_t sign = (static_cast<uint32_t>(h) & 0x8000u) << 16;
    const uint32_t exp = (static_cast<uint32_t>(h) >> 10) & 0x1Fu;
    const uint32_t mant = static_cast<uint32_t>(h) & 0x03FFu;
    uint32_t bits = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            int32_t e = -14;
            uint32_t m = mant;
            while ((m & 0x0400u) == 0u) {
                m <<= 1;
                --e;
            }
            m &= 0x03FFu;
            bits = sign | (static_cast<uint32_t>(e + 127) << 23) | (m << 13);
        }
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float f = 0.0f;
    std::memcpy(&f, &bits, 4u);
    return f;
}

inline uint32_t xr10_fp16_bits_to_top2(uint16_t h) {
    return xr10_fp16_alpha_to_top2(static_cast<double>(fp16_bits_to_float(h)));
}

/* ---- Row Transcoders: Packed XR10 <-> Linear RGBA16Float (8 BPE GPU Backing) ---- */

inline void transcode_xr10_row_to_rgba16f(uint32_t mtl_fmt,
                                          const uint8_t *src_xr10,
                                          uint8_t *dst_rgba16f,
                                          uint32_t width) {
    if (!src_xr10 || !dst_rgba16f || !is_xr10_mtl_format(mtl_fmt)) return;
    const bool is_srgb = is_xr10_srgb_format(mtl_fmt);
    const bool has_alpha = is_xr10_has_alpha(mtl_fmt);
    for (uint32_t x = 0u; x < width; ++x) {
        float rgba[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        uint16_t alpha_bits = 0x3C00u;
        if (has_alpha) {
            uint64_t px = 0ull;
            std::memcpy(&px, src_xr10 + static_cast<size_t>(x) * 8u, 8u);
            decode_bgra10_xr(px, is_srgb, rgba);
            alpha_bits = float_to_fp16_bits(rgba[3]);
        } else {
            uint32_t px = 0u;
            std::memcpy(&px, src_xr10 + static_cast<size_t>(x) * 4u, 4u);
            decode_bgr10_xr_backing(px, is_srgb, rgba);
            alpha_bits = xr10_top2_to_fp16_bits((px >> 30) & 3u);
        }
        const uint16_t h[4] = {
            float_to_fp16_bits(rgba[0]),
            float_to_fp16_bits(rgba[1]),
            float_to_fp16_bits(rgba[2]),
            alpha_bits,
        };
        std::memcpy(dst_rgba16f + static_cast<size_t>(x) * 8u, h, 8u);
    }
}

inline void transcode_rgba16f_row_to_xr10(uint32_t mtl_fmt,
                                          const uint8_t *src_rgba16f,
                                          uint8_t *dst_xr10,
                                          uint32_t width) {
    if (!src_rgba16f || !dst_xr10 || !is_xr10_mtl_format(mtl_fmt)) return;
    const bool is_srgb = is_xr10_srgb_format(mtl_fmt);
    const bool has_alpha = is_xr10_has_alpha(mtl_fmt);
    for (uint32_t x = 0u; x < width; ++x) {
        uint16_t h[4] = {};
        std::memcpy(h, src_rgba16f + static_cast<size_t>(x) * 8u, 8u);
        const double r = static_cast<double>(fp16_bits_to_float(h[0]));
        const double g = static_cast<double>(fp16_bits_to_float(h[1]));
        const double b = static_cast<double>(fp16_bits_to_float(h[2]));
        if (has_alpha) {
            const double a = static_cast<double>(fp16_bits_to_float(h[3]));
            const uint64_t px = encode_bgra10_xr(r, g, b, a, is_srgb);
            std::memcpy(dst_xr10 + static_cast<size_t>(x) * 8u, &px, 8u);
        } else {
            const uint32_t top2 = xr10_fp16_bits_to_top2(h[3]);
            const uint32_t px = encode_bgr10_xr(r, g, b, is_srgb, top2);
            std::memcpy(dst_xr10 + static_cast<size_t>(x) * 4u, &px, 4u);
        }
    }
}

/* ---- Inline Compute UMQ GPU XR10 Pack/Unpack ABI & Routing Policy ---- */

/* Exact numeric values matching NativeMetal-AMD gm_nir_meta_compute.h (commit 16c5026). */
enum class Xr10MetaFormat : uint8_t {
    BGRA10      = 0u, /* 64-bit 'w40a' linear */
    BGRA10_sRGB = 1u, /* 64-bit 'w40a' signed-reflection extended sRGB */
    BGR10       = 2u, /* 32-bit 'w30r' linear + finite-FP16 [31:30] */
    BGR10_sRGB  = 3u, /* 32-bit 'w30r' signed-reflection extended sRGB + finite-FP16 [31:30] */
    Invalid     = 0xFFu,
};

enum class Xr10MetaDir : uint8_t {
    UnpackToRgba16f = 0u, /* packed XR10 -> linear RGBA16Float */
    PackFromRgba16f = 1u, /* linear RGBA16Float -> packed XR10 */
};

constexpr Xr10MetaFormat mtl_format_to_xr10_meta_format(uint32_t mtl_fmt) {
    switch (mtl_fmt) {
    case kMtlFmtBGRA10_XR:      return Xr10MetaFormat::BGRA10;
    case kMtlFmtBGRA10_XR_sRGB: return Xr10MetaFormat::BGRA10_sRGB;
    case kMtlFmtBGR10_XR:       return Xr10MetaFormat::BGR10;
    case kMtlFmtBGR10_XR_sRGB:  return Xr10MetaFormat::BGR10_sRGB;
    default:                    return Xr10MetaFormat::Invalid;
    }
}

/* Minimum pixel count for offloading CPU-visible XR10 syncs (MTLBuffer shadow / IOSurface)
 * onto Compute UMQ; smaller regions stay on the zero-submission CPU transcoder. */
inline constexpr uint64_t kXr10GpuTranscodeMinPixels = 4096ull; /* 64x64 */

/* Explicit kill-switch: GARNET_NATIVE_GPU_XR10=0 disables GPU XR10 pack/unpack (default ON). */
inline bool xr10_gpu_copy_enabled_env(const char *env) {
    return !(env && env[0] == '0' && env[1] == '\0');
}

inline bool xr10_gpu_copy_enabled() {
    static const bool cached = xr10_gpu_copy_enabled_env(std::getenv("GARNET_NATIVE_GPU_XR10"));
    return cached;
}

/* Validate 3D extent against gm_meta_xr10_copy dispatch limits. */
constexpr bool xr10_extent_gpu_valid(uint32_t width, uint32_t height, uint32_t depth) {
    return width != 0u && height != 0u && depth != 0u &&
           width <= UINT16_MAX && height <= UINT16_MAX && depth <= UINT16_MAX;
}

/* gm_nir_meta_build_xr10_copy issues 32-bit/64-bit global loads/stores with align_mul = 4
 * and 32-bit row pitch in gm_meta_image_copy_params. */
constexpr bool xr10_mem_region_gpu_aligned(uint64_t va,
                                           uint64_t row_pitch,
                                           uint64_t slice_pitch,
                                           uint32_t height,
                                           uint32_t depth) {
    if (va == 0ull || (va & 3ull) != 0ull || row_pitch > UINT32_MAX) return false;
    if (height > 1u && (row_pitch == 0ull || (row_pitch & 3ull) != 0ull)) return false;
    if (depth > 1u && (slice_pitch == 0ull || (slice_pitch & 3ull) != 0ull)) return false;
    return true;
}

/* Gate inline Compute UMQ GPU XR10 pack/unpack for copyFromBuffer:toTexture: /
 * copyFromTexture:toBuffer:. Returns false (fail-closed) if disabled, MSAA, or misaligned. */
inline bool xr10_buf_tex_copy_gpu_eligible(uint32_t mtl_fmt,
                                           uint32_t sample_count,
                                           uint32_t width,
                                           uint32_t height,
                                           uint32_t depth,
                                           uint64_t buf_va,
                                           uint64_t buf_row_pitch,
                                           uint64_t buf_slice_pitch,
                                           bool tex_is_linear,
                                           uint64_t tex_va,
                                           uint64_t tex_row_pitch,
                                           uint64_t tex_slice_pitch,
                                           bool gpu_xr10_enabled = true) {
    if (!gpu_xr10_enabled || !is_xr10_mtl_format(mtl_fmt) || sample_count != 1u) return false;
    if (!xr10_extent_gpu_valid(width, height, depth)) return false;
    if (!xr10_mem_region_gpu_aligned(buf_va, buf_row_pitch, buf_slice_pitch, height, depth))
        return false;
    if (tex_is_linear &&
        !xr10_mem_region_gpu_aligned(tex_va, tex_row_pitch, tex_slice_pitch, height, depth))
        return false;
    return true;
}

/* Routing policy for MTLBuffer-backed XR10 shadow syncs and GPU-mapped XR10 IOSurface syncs:
 * - Non-CPU-mapped (Private) buffers MUST take the GPU path whenever eligible (fail-closed on err).
 * - CPU-mapped buffers / IOSurfaces take the GPU path at >= kXr10GpuTranscodeMinPixels, keeping
 *   CPU transcode as fallback for small or unaligned host buffers. */
inline bool xr10_sync_should_use_gpu(uint32_t mtl_fmt,
                                     uint32_t width,
                                     uint32_t height,
                                     uint32_t depth,
                                     bool has_cpu_mapping,
                                     bool gpu_mapped,
                                     uint64_t packed_va,
                                     uint64_t packed_row_pitch,
                                     uint64_t packed_slice_pitch,
                                     uint64_t fp16_va,
                                     uint64_t fp16_row_pitch,
                                     uint64_t fp16_slice_pitch,
                                     bool gpu_xr10_enabled = true) {
    if (!gpu_xr10_enabled || !gpu_mapped || !is_xr10_mtl_format(mtl_fmt)) return false;
    if (!xr10_extent_gpu_valid(width, height, depth)) return false;
    if (!xr10_mem_region_gpu_aligned(packed_va, packed_row_pitch, packed_slice_pitch, height, depth) ||
        !xr10_mem_region_gpu_aligned(fp16_va, fp16_row_pitch, fp16_slice_pitch, height, depth))
        return false;
    if (!has_cpu_mapping) return true;
    const uint64_t pixels =
        static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * static_cast<uint64_t>(depth);
    return pixels >= kXr10GpuTranscodeMinPixels;
}

/* ---- Pure-Integer SDR Present Conversion Helpers (matching kernel native_disp_pure.h) ---- */

constexpr uint32_t xr10_code_to_unorm8(uint32_t code) {
    const uint32_t c = code & kXr10Mask;
    if (c <= kXr10ZeroCode) return 0u;
    if (c >= kXr10OneCode) return 255u;
    return (c - kXr10ZeroCode + 1u) >> 1;
}

constexpr uint32_t xr10_code_to_unorm10(uint32_t code) {
    const uint32_t c = code & kXr10Mask;
    if (c <= kXr10ZeroCode) return 0u;
    if (c >= kXr10OneCode) return 1023u;
    return ((c - kXr10ZeroCode) * 1023u + 255u) / 510u;
}

constexpr uint32_t convert_w30r_pixel_to_bgra8(uint32_t px) {
    const uint32_t b8 = xr10_code_to_unorm8(px);
    const uint32_t g8 = xr10_code_to_unorm8(px >> 10);
    const uint32_t r8 = xr10_code_to_unorm8(px >> 20);
    return (0xFFu << 24) | (r8 << 16) | (g8 << 8) | b8;
}

constexpr uint32_t convert_w30r_pixel_to_l10r(uint32_t px) {
    const uint32_t b10 = xr10_code_to_unorm10(px);
    const uint32_t g10 = xr10_code_to_unorm10(px >> 10);
    const uint32_t r10 = xr10_code_to_unorm10(px >> 20);
    return (0x3u << 30) | (r10 << 20) | (g10 << 10) | b10;
}

} // namespace gm::native::xr10

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_XR10_PURE_H */
