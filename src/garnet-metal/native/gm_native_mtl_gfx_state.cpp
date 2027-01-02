/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_mtl_gfx_state.cpp - Pure C++17 validation, layout, region-copy,
 * sampler, depth/stencil, render-pipeline, render-pass, and blit helpers.
 */
#include "gm_native_mtl_gfx_state.h"
#include "gm_native_copy_pure.h"
#include "gm_native_xr10_pure.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace gm::native::mtl {

namespace {

/* Standard Apple MTLVertexFormat metadata (Metal/MTLVertexDescriptor.h).
 * Keep bridge IDs in sync with NmVertexFormat in gm_mesa_gfx_bridge.h. */
constexpr MtlVertexFormatTraits kVertexFormatTable[] = {
    {1u,  30u, 2, 2,  false, true,  false, false, false, false, "UChar2"},
    {2u,  31u, 3, 3,  false, true,  false, false, false, false, "UChar3"},
    {3u,  7u,  4, 4,  false, true,  false, false, false, false, "UChar4"},
    {4u,  32u, 2, 2,  false, true,  true,  false, false, false, "Char2"},
    {5u,  33u, 3, 3,  false, true,  true,  false, false, false, "Char3"},
    {6u,  9u,  4, 4,  false, true,  true,  false, false, false, "Char4"},
    {7u,  34u, 2, 2,  false, false, false, true,  false, false, "UChar2Normalized"},
    {8u,  35u, 3, 3,  false, false, false, true,  false, false, "UChar3Normalized"},
    {9u,  8u,  4, 4,  false, false, false, true,  false, false, "UChar4Normalized"},
    {10u, 36u, 2, 2,  false, false, true,  true,  false, false, "Char2Normalized"},
    {11u, 37u, 3, 3,  false, false, true,  true,  false, false, "Char3Normalized"},
    {12u, 10u, 4, 4,  false, false, true,  true,  false, false, "Char4Normalized"},
    {13u, 11u, 2, 4,  false, true,  false, false, false, false, "UShort2"},
    {14u, 38u, 3, 6,  false, true,  false, false, false, false, "UShort3"},
    {15u, 13u, 4, 8,  false, true,  false, false, false, false, "UShort4"},
    {16u, 15u, 2, 4,  false, true,  true,  false, false, false, "Short2"},
    {17u, 39u, 3, 6,  false, true,  true,  false, false, false, "Short3"},
    {18u, 17u, 4, 8,  false, true,  true,  false, false, false, "Short4"},
    {19u, 12u, 2, 4,  false, false, false, true,  false, false, "UShort2Normalized"},
    {20u, 40u, 3, 6,  false, false, false, true,  false, false, "UShort3Normalized"},
    {21u, 14u, 4, 8,  false, false, false, true,  false, false, "UShort4Normalized"},
    {22u, 16u, 2, 4,  false, false, true,  true,  false, false, "Short2Normalized"},
    {23u, 41u, 3, 6,  false, false, true,  true,  false, false, "Short3Normalized"},
    {24u, 18u, 4, 8,  false, false, true,  true,  false, false, "Short4Normalized"},
    {25u, 5u,  2, 4,  true,  false, true,  false, false, false, "Half2"},
    {26u, 42u, 3, 6,  true,  false, true,  false, false, false, "Half3"},
    {27u, 6u,  4, 8,  true,  false, true,  false, false, false, "Half4"},
    {28u, 1u,  1, 4,  true,  false, true,  false, false, false, "Float"},
    {29u, 2u,  2, 8,  true,  false, true,  false, false, false, "Float2"},
    {30u, 3u,  3, 12, true,  false, true,  false, false, false, "Float3"},
    {31u, 4u,  4, 16, true,  false, true,  false, false, false, "Float4"},
    {32u, 23u, 1, 4,  false, true,  true,  false, false, false, "Int"},
    {33u, 24u, 2, 8,  false, true,  true,  false, false, false, "Int2"},
    {34u, 25u, 3, 12, false, true,  true,  false, false, false, "Int3"},
    {35u, 26u, 4, 16, false, true,  true,  false, false, false, "Int4"},
    {36u, 19u, 1, 4,  false, true,  false, false, false, false, "UInt"},
    {37u, 20u, 2, 8,  false, true,  false, false, false, false, "UInt2"},
    {38u, 21u, 3, 12, false, true,  false, false, false, false, "UInt3"},
    {39u, 22u, 4, 16, false, true,  false, false, false, false, "UInt4"},
    {40u, 28u, 4, 4,  false, false, true,  true,  false, true,  "Int1010102Normalized"},
    {41u, 27u, 4, 4,  false, false, false, true,  false, true,  "UInt1010102Normalized"},
    {42u, 29u, 4, 4,  false, false, false, true,  true,  false, "UChar4Normalized_BGRA"},
    {45u, 43u, 1, 1,  false, true,  false, false, false, false, "UChar"},
    {46u, 44u, 1, 1,  false, true,  true,  false, false, false, "Char"},
    {47u, 45u, 1, 1,  false, false, false, true,  false, false, "UCharNormalized"},
    {48u, 46u, 1, 1,  false, false, true,  true,  false, false, "CharNormalized"},
    {49u, 47u, 1, 2,  false, true,  false, false, false, false, "UShort"},
    {50u, 48u, 1, 2,  false, true,  true,  false, false, false, "Short"},
    {51u, 49u, 1, 2,  false, false, false, true,  false, false, "UShortNormalized"},
    {52u, 50u, 1, 2,  false, false, true,  true,  false, false, "ShortNormalized"},
    {53u, 51u, 1, 2,  true,  false, true,  false, false, false, "Half"},
    {54u, 52u, 3, 4,  true,  false, false, false, false, true,  "FloatRG11B10"},
    {55u, 53u, 3, 4,  true,  false, false, false, false, true,  "FloatRGB9E5"},
};

/* Format compatibility classes for MTLTexture newTextureViewWithPixelFormat:. */
enum FmtClass : uint32_t {
    kFC_None = 0,
    kFC_8,
    kFC_16,
    kFC_32,
    kFC_64,
    kFC_128,
    kFC_RG11B10,
    kFC_RGB9E5,
    kFC_BC1,
    kFC_BC2,
    kFC_BC3,
    kFC_BC4,
    kFC_BC5,
    kFC_BC6H,
    kFC_BC7,
    kFC_D16,
    kFC_D32F,
    kFC_S8,
    kFC_D32F_S8,
};

constexpr MtlFormatTraits kFormatTable[] = {
    /* 8-bit */
    {1u,   1, 1, 1, 1, false, false, false, false, false, false, kFC_8},
    {10u,  1, 1, 1, 1, false, false, false, false, false, false, kFC_8},
    {11u,  1, 1, 1, 1, true,  false, false, false, false, false, kFC_8},
    {12u,  1, 1, 1, 1, false, false, false, false, false, false, kFC_8},
    {13u,  1, 1, 1, 1, false, false, false, false, true,  false, kFC_8},
    {14u,  1, 1, 1, 1, false, false, false, false, true,  false, kFC_8},
    /* 16-bit */
    {20u,  2, 1, 1, 1, false, false, false, false, false, false, kFC_16},
    {22u,  2, 1, 1, 1, false, false, false, false, false, false, kFC_16},
    {23u,  2, 1, 1, 1, false, false, false, false, true,  false, kFC_16},
    {24u,  2, 1, 1, 1, false, false, false, false, true,  false, kFC_16},
    {25u,  2, 1, 1, 1, false, false, false, false, false, true,  kFC_16},
    {30u,  2, 1, 1, 2, false, false, false, false, false, false, kFC_16},
    {31u,  2, 1, 1, 2, true,  false, false, false, false, false, kFC_16},
    {32u,  2, 1, 1, 2, false, false, false, false, false, false, kFC_16},
    {33u,  2, 1, 1, 2, false, false, false, false, true,  false, kFC_16},
    {34u,  2, 1, 1, 2, false, false, false, false, true,  false, kFC_16},
    /* 32-bit */
    {53u,  4, 1, 1, 1, false, false, false, false, true,  false, kFC_32},
    {54u,  4, 1, 1, 1, false, false, false, false, true,  false, kFC_32},
    {55u,  4, 1, 1, 1, false, false, false, false, false, true,  kFC_32},
    {60u,  4, 1, 1, 2, false, false, false, false, false, false, kFC_32},
    {62u,  4, 1, 1, 2, false, false, false, false, false, false, kFC_32},
    {63u,  4, 1, 1, 2, false, false, false, false, true,  false, kFC_32},
    {64u,  4, 1, 1, 2, false, false, false, false, true,  false, kFC_32},
    {65u,  4, 1, 1, 2, false, false, false, false, false, true,  kFC_32},
    {70u,  4, 1, 1, 4, false, false, false, false, false, false, kFC_32},
    {71u,  4, 1, 1, 4, true,  false, false, false, false, false, kFC_32},
    {72u,  4, 1, 1, 4, false, false, false, false, false, false, kFC_32},
    {73u,  4, 1, 1, 4, false, false, false, false, true,  false, kFC_32},
    {74u,  4, 1, 1, 4, false, false, false, false, true,  false, kFC_32},
    {80u,  4, 1, 1, 4, false, false, false, false, false, false, kFC_32},
    {81u,  4, 1, 1, 4, true,  false, false, false, false, false, kFC_32},
    {90u,  4, 1, 1, 4, false, false, false, false, false, false, kFC_32},
    {91u,  4, 1, 1, 4, false, false, false, false, true,  false, kFC_32},
    {92u,  4, 1, 1, 3, false, false, false, false, false, true,  kFC_RG11B10},
    {93u,  4, 1, 1, 3, false, false, false, false, false, true,  kFC_RGB9E5},
    {94u,  4, 1, 1, 4, false, false, false, false, false, false, kFC_32},
    /* 64-bit */
    {103u, 8, 1, 1, 2, false, false, false, false, true,  false, kFC_64},
    {104u, 8, 1, 1, 2, false, false, false, false, true,  false, kFC_64},
    {105u, 8, 1, 1, 2, false, false, false, false, false, true,  kFC_64},
    {110u, 8, 1, 1, 4, false, false, false, false, false, false, kFC_64},
    {112u, 8, 1, 1, 4, false, false, false, false, false, false, kFC_64},
    {113u, 8, 1, 1, 4, false, false, false, false, true,  false, kFC_64},
    {114u, 8, 1, 1, 4, false, false, false, false, true,  false, kFC_64},
    {115u, 8, 1, 1, 4, false, false, false, false, false, true,  kFC_64},
    /* 128-bit */
    {123u, 16, 1, 1, 4, false, false, false, false, true,  false, kFC_128},
    {124u, 16, 1, 1, 4, false, false, false, false, true,  false, kFC_128},
    {125u, 16, 1, 1, 4, false, false, false, false, false, true,  kFC_128},
    /* BC1-7 */
    {130u, 8,  4, 4, 4, false, true,  false, false, false, false, kFC_BC1},
    {131u, 8,  4, 4, 4, true,  true,  false, false, false, false, kFC_BC1},
    {132u, 16, 4, 4, 4, false, true,  false, false, false, false, kFC_BC2},
    {133u, 16, 4, 4, 4, true,  true,  false, false, false, false, kFC_BC2},
    {134u, 16, 4, 4, 4, false, true,  false, false, false, false, kFC_BC3},
    {135u, 16, 4, 4, 4, true,  true,  false, false, false, false, kFC_BC3},
    {140u, 8,  4, 4, 1, false, true,  false, false, false, false, kFC_BC4},
    {141u, 8,  4, 4, 1, false, true,  false, false, false, false, kFC_BC4},
    {142u, 16, 4, 4, 2, false, true,  false, false, false, false, kFC_BC5},
    {143u, 16, 4, 4, 2, false, true,  false, false, false, false, kFC_BC5},
    {150u, 16, 4, 4, 3, false, true,  false, false, false, true,  kFC_BC6H},
    {151u, 16, 4, 4, 3, false, true,  false, false, false, true,  kFC_BC6H},
    {152u, 16, 4, 4, 4, false, true,  false, false, false, false, kFC_BC7},
    {153u, 16, 4, 4, 4, true,  true,  false, false, false, false, kFC_BC7},
    /* Depth / Stencil */
    {250u, 2, 1, 1, 1, false, false, true,  false, false, false, kFC_D16},
    {252u, 4, 1, 1, 1, false, false, true,  false, false, true,  kFC_D32F},
    {253u, 1, 1, 1, 1, false, false, false, true,  true,  false, kFC_S8},
    {255u, 4, 1, 1, 2, false, false, true,  true,  false, true,  kFC_D32F_S8},
    {260u, 4, 1, 1, 2, false, false, true,  true,  false, true,  kFC_D32F_S8},
    {261u, 1, 1, 1, 1, false, false, false, true,  true,  false, kFC_D32F_S8},
    /* Apple Extended Range (XR10): backed on GFX12 by linear RGBA16Float (8 BPE).
     * kFC_None allows same-format views while refusing cross-sRGB bit reinterpretation. */
    {552u, 8, 1, 1, 4, false, false, false, false, false, true,  kFC_None},
    {553u, 8, 1, 1, 4, true,  false, false, false, false, true,  kFC_None},
    {554u, 8, 1, 1, 3, false, false, false, false, false, true,  kFC_None},
    {555u, 8, 1, 1, 3, true,  false, false, false, false, true,  kFC_None},
};

inline bool mul_u64_checked(uint64_t a, uint64_t b, uint64_t &out) {
    if (a == 0ull || b == 0ull) {
        out = 0ull;
        return true;
    }
    if (a > UINT64_MAX / b) {
        return false;
    }
    out = a * b;
    return true;
}

inline bool add_u64_checked(uint64_t a, uint64_t b, uint64_t &out) {
    if (a > UINT64_MAX - b) {
        return false;
    }
    out = a + b;
    return true;
}

inline uint32_t mip_dim(uint32_t base, uint32_t level) {
    if (level >= 32u) return 1u;
    const uint32_t v = base >> level;
    return v ? v : 1u;
}

inline uint64_t align_up_checked(uint64_t v, uint64_t align, bool &ok) {
    if (align <= 1ull) {
        ok = true;
        return v;
    }
    if ((align & (align - 1ull)) != 0ull || v > UINT64_MAX - (align - 1ull)) {
        ok = false;
        return 0ull;
    }
    ok = true;
    return (v + (align - 1ull)) & ~(align - 1ull);
}

inline bool is_valid_sample_count(uint64_t s) {
    return s == 1ull || s == 2ull || s == 4ull || s == 8ull;
}

inline bool mtl_stencil_op_to_native(uint64_t op, gm_native_stencil_op_t &out) {
    switch (static_cast<MtlStencilOp>(op)) {
    case MtlStencilOp::Keep:           out = GM_NATIVE_STENCIL_KEEP; return true;
    case MtlStencilOp::Zero:           out = GM_NATIVE_STENCIL_ZERO; return true;
    case MtlStencilOp::Replace:        out = GM_NATIVE_STENCIL_REPLACE; return true;
    case MtlStencilOp::IncrementClamp: out = GM_NATIVE_STENCIL_INCR_SAT; return true;
    case MtlStencilOp::DecrementClamp: out = GM_NATIVE_STENCIL_DECR_SAT; return true;
    case MtlStencilOp::Invert:         out = GM_NATIVE_STENCIL_INVERT; return true;
    case MtlStencilOp::IncrementWrap:  out = GM_NATIVE_STENCIL_INCR_WRAP; return true;
    case MtlStencilOp::DecrementWrap:  out = GM_NATIVE_STENCIL_DECR_WRAP; return true;
    default: return false;
    }
}

inline uint8_t unorm8(double v) {
    if (std::isnan(v) || v <= 0.0) return 0u;
    if (v >= 1.0) return 255u;
    return static_cast<uint8_t>(std::lround(v * 255.0));
}

inline uint8_t snorm8(double v) {
    if (std::isnan(v)) return 0u;
    if (v <= -1.0) return static_cast<uint8_t>(static_cast<int8_t>(-127));
    if (v >= 1.0) return static_cast<uint8_t>(static_cast<int8_t>(127));
    return static_cast<uint8_t>(static_cast<int8_t>(std::lround(v * 127.0)));
}

inline uint16_t unorm16(double v) {
    if (std::isnan(v) || v <= 0.0) return 0u;
    if (v >= 1.0) return 65535u;
    return static_cast<uint16_t>(std::lround(v * 65535.0));
}

inline uint16_t snorm16(double v) {
    if (std::isnan(v)) return 0u;
    if (v <= -1.0) return static_cast<uint16_t>(static_cast<int16_t>(-32767));
    if (v >= 1.0) return static_cast<uint16_t>(static_cast<int16_t>(32767));
    return static_cast<uint16_t>(static_cast<int16_t>(std::lround(v * 32767.0)));
}

inline uint32_t uint_clamp(double v, uint32_t max_val) {
    if (std::isnan(v) || v <= 0.0) return 0u;
    if (v >= static_cast<double>(max_val)) return max_val;
    return static_cast<uint32_t>(v);
}

inline int32_t sint_clamp(double v, int32_t min_val, int32_t max_val) {
    if (std::isnan(v)) return 0;
    if (v <= static_cast<double>(min_val)) return min_val;
    if (v >= static_cast<double>(max_val)) return max_val;
    return static_cast<int32_t>(v);
}

inline uint8_t linear_to_srgb8(double v) {
    if (std::isnan(v) || v <= 0.0) return 0u;
    if (v >= 1.0) return 255u;
    const double s = (v <= 0.0031308) ? (v * 12.92) : (1.055 * std::pow(v, 1.0 / 2.4) - 0.055);
    return unorm8(s);
}

inline uint16_t float_to_half_bits(float f) {
    uint32_t bits = 0u;
    std::memcpy(&bits, &f, 4u);
    const uint32_t sign = (bits >> 16) & 0x8000u;
    int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x007FFFFFu;
    if (exp <= 0) {
        if (exp < -10) return static_cast<uint16_t>(sign);
        mant |= 0x00800000u;
        const uint32_t shift = static_cast<uint32_t>(14 - exp);
        return static_cast<uint16_t>(sign | ((mant + (1u << (shift - 1u))) >> shift));
    }
    if (exp >= 31) {
        return static_cast<uint16_t>(sign | 0x7C00u | (mant ? 0x0200u : 0u));
    }
    /* Use addition so mantissa rounding carry propagates into exponent on odd exponents. */
    return static_cast<uint16_t>(sign | ((static_cast<uint32_t>(exp) << 10) + ((mant + 0x1000u) >> 13)));
}

/* Unsigned IEEE-style float (5-bit exponent, bias 15, mant_bits in {5, 6}) for RG11B10Float. */
inline uint32_t float_to_uf_bits(double v, uint32_t mant_bits) {
    const float f = static_cast<float>(v);
    if (std::isnan(f)) return (0x1Fu << mant_bits) | (1u << (mant_bits - 1u));
    if (f <= 0.0f) return 0u;
    if (std::isinf(f)) return 0x1Fu << mant_bits;

    uint32_t bits = 0u;
    std::memcpy(&bits, &f, 4u);
    const int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x007FFFFFu;
    const uint32_t round_shift = 23u - mant_bits;
    if (exp <= 0) {
        const uint32_t shift = static_cast<uint32_t>(1 - exp) + round_shift;
        if (shift > 24u) return 0u;
        mant |= 0x00800000u;
        if (shift == 24u) {
            return (mant & 0x007FFFFFu) ? 1u : 0u;
        }
        const uint32_t round_bias = (1u << (shift - 1u)) - 1u + ((mant >> shift) & 1u);
        return (mant + round_bias) >> shift;
    }
    if (exp >= 31) {
        return 0x1Fu << mant_bits;
    }
    const uint32_t round_bias = (1u << (round_shift - 1u)) - 1u + ((mant >> round_shift) & 1u);
    return (static_cast<uint32_t>(exp) << mant_bits) + ((mant + round_bias) >> round_shift);
}

inline uint32_t encode_rgb9e5_bits(double r, double g, double b) {
    constexpr int kN = 9;
    constexpr int kBias = 15;
    constexpr int kEMax = 31;
    constexpr double kMaxVal =
        static_cast<double>((1 << kN) - 1) / static_cast<double>(1 << kN) *
        static_cast<double>(1 << (kEMax - kBias)); /* 65408.0 */
    auto clamp_pos = [&](double v) {
        if (std::isnan(v) || v <= 0.0) return 0.0;
        return (v > kMaxVal) ? kMaxVal : v;
    };
    const double rc = clamp_pos(r);
    const double gc = clamp_pos(g);
    const double bc = clamp_pos(b);
    const double max_c = std::max(rc, std::max(gc, bc));
    if (max_c == 0.0) return 0u;

    int e = 0;
    (void)std::frexp(max_c, &e);
    int exp_shared = std::max(0, e + kBias);
    double denom = std::ldexp(1.0, exp_shared - kBias - kN);
    const int max_s = static_cast<int>(std::floor(max_c / denom + 0.5));
    if (max_s == (1 << kN)) {
        ++exp_shared;
        if (exp_shared > kEMax) exp_shared = kEMax;
        denom = std::ldexp(1.0, exp_shared - kBias - kN);
    }
    auto quant = [&](double v) -> uint32_t {
        const int q = static_cast<int>(std::floor(v / denom + 0.5));
        return static_cast<uint32_t>(std::max(0, std::min((1 << kN) - 1, q)));
    };
    const uint32_t rm = quant(rc);
    const uint32_t gm = quant(gc);
    const uint32_t bm = quant(bc);
    return rm | (gm << 9u) | (bm << 18u) | (static_cast<uint32_t>(exp_shared) << 27u);
}

inline uint32_t unorm10(double v) {
    if (std::isnan(v) || v <= 0.0) return 0u;
    if (v >= 1.0) return 1023u;
    return static_cast<uint32_t>(std::lround(v * 1023.0));
}

inline uint32_t unorm2(double v) {
    if (std::isnan(v) || v <= 0.0) return 0u;
    if (v >= 1.0) return 3u;
    return static_cast<uint32_t>(std::lround(v * 3.0));
}

inline bool is_valid_texture_view_type(MtlTextureType parent, MtlTextureType view) {
    if (parent == view) return true;
    switch (parent) {
    case MtlTextureType::Tex2D:
        return view == MtlTextureType::Tex2DArray;
    case MtlTextureType::Tex2DArray:
        return view == MtlTextureType::Tex2D || view == MtlTextureType::TexCube ||
               view == MtlTextureType::TexCubeArray;
    case MtlTextureType::TexCube:
        return view == MtlTextureType::Tex2D || view == MtlTextureType::Tex2DArray ||
               view == MtlTextureType::TexCubeArray;
    case MtlTextureType::TexCubeArray:
        return view == MtlTextureType::Tex2D || view == MtlTextureType::Tex2DArray ||
               view == MtlTextureType::TexCube;
    case MtlTextureType::Tex1D:
        return view == MtlTextureType::Tex1DArray;
    case MtlTextureType::Tex1DArray:
        return view == MtlTextureType::Tex1D;
    case MtlTextureType::Tex2DMultisample:
        return view == MtlTextureType::Tex2DMultisampleArray;
    case MtlTextureType::Tex2DMultisampleArray:
        return view == MtlTextureType::Tex2DMultisample;
    default:
        return false;
    }
}

} // namespace

const MtlVertexFormatTraits *lookup_mtl_vertex_format(uint32_t mtl_vertex_format) {
    for (const auto &t : kVertexFormatTable) {
        if (t.mtl_format == mtl_vertex_format) {
            return &t;
        }
    }
    return nullptr;
}

uint8_t mtl_vertex_format_to_gm_vtx_fmt(uint32_t mtl_vertex_format) {
    const MtlVertexFormatTraits *t = lookup_mtl_vertex_format(mtl_vertex_format);
    return t ? t->gm_vtx_fmt : 0u;
}

const MtlFormatTraits *lookup_mtl_format_traits(uint32_t mtl_pixel_format) {
    for (const auto &t : kFormatTable) {
        if (t.mtl_format == mtl_pixel_format) {
            return &t;
        }
    }
    return nullptr;
}

gm_native_gfx_format_t mtl_format_to_gfx_format(uint32_t mtl_pixel_format) {
    switch (mtl_pixel_format) {
    case 1u:   return GM_NATIVE_FMT_A8_UNORM;
    case 55u:  return GM_NATIVE_FMT_R32_FLOAT;
    case 70u:  return GM_NATIVE_FMT_RGBA8_UNORM;
    case 71u:  return GM_NATIVE_FMT_RGBA8_SRGB;
    case 80u:  return GM_NATIVE_FMT_BGRA8_UNORM;
    case 81u:  return GM_NATIVE_FMT_BGRA8_SRGB;
    case 90u:  return GM_NATIVE_FMT_RGB10A2_UNORM;
    case 94u:  return GM_NATIVE_FMT_BGR10A2_UNORM;
    case 115u: return GM_NATIVE_FMT_RGBA16_FLOAT;
    case 125u: return GM_NATIVE_FMT_RGBA32_FLOAT;
    case 250u: return GM_NATIVE_FMT_DEPTH16_UNORM;
    case 252u: return GM_NATIVE_FMT_DEPTH32_FLOAT;
    case 253u: return GM_NATIVE_FMT_STENCIL8;
    case 255u: return GM_NATIVE_FMT_DEPTH32F_S8; /* D24S8 backed by native GFX12 D32F_S8 */
    case 260u: return GM_NATIVE_FMT_DEPTH32F_S8;
    case 552u: return GM_NATIVE_FMT_BGRA10_XR;
    case 553u: return GM_NATIVE_FMT_BGRA10_XR_SRGB;
    case 554u: return GM_NATIVE_FMT_BGR10_XR;
    case 555u: return GM_NATIVE_FMT_BGR10_XR_SRGB;
    case 10u:
    case 11u:
    case 12u:
    case 13u:
    case 14u:
    case 20u:
    case 22u:
    case 23u:
    case 24u:
    case 25u:
    case 30u:
    case 31u:
    case 32u:
    case 33u:
    case 34u:
    case 53u:
    case 54u:
    case 60u:
    case 62u:
    case 63u:
    case 64u:
    case 65u:
    case 72u:
    case 73u:
    case 74u:
    case 91u:
    case 92u:
    case 93u:
    case 103u:
    case 104u:
    case 105u:
    case 110u:
    case 112u:
    case 113u:
    case 114u:
    case 123u:
    case 124u:
        return static_cast<gm_native_gfx_format_t>(mtl_pixel_format);
    default:   return GM_NATIVE_FMT_INVALID;
    }
}

uint8_t mtl_format_to_color_attachment_fmt(uint32_t mtl_pixel_format) {
    /* Values match GmColorAttachmentFormat in NativeMetal-AMD gm_mesa_gfx_bridge.h. */
    switch (mtl_pixel_format) {
    case 80u:
    case 81u:  return 1u;  /* GM_COLOR_FMT_BGRA8_UNORM */
    case 70u:
    case 71u:  return 2u;  /* GM_COLOR_FMT_RGBA8_UNORM */
    case 90u:
    case 94u:  return 3u;  /* GM_COLOR_FMT_RGB10A2_UNORM */
    case 115u:
    case 552u:
    case 553u:
    case 554u:
    case 555u: return 4u;  /* GM_COLOR_FMT_RGBA16_FLOAT */
    case 125u: return 5u;  /* GM_COLOR_FMT_RGBA32_FLOAT */
    case 55u:  return 6u;  /* GM_COLOR_FMT_R32_FLOAT */
    case 105u: return 7u;  /* GM_COLOR_FMT_RG32_FLOAT */
    case 73u:  return 8u;  /* GM_COLOR_FMT_RGBA8_UINT */
    case 74u:  return 9u;  /* GM_COLOR_FMT_RGBA8_SINT */
    case 113u: return 10u; /* GM_COLOR_FMT_RGBA16_UINT */
    case 114u: return 11u; /* GM_COLOR_FMT_RGBA16_SINT */
    case 123u: return 12u; /* GM_COLOR_FMT_RGBA32_UINT */
    case 124u: return 13u; /* GM_COLOR_FMT_RGBA32_SINT */
    case 1u:   return 14u; /* GM_COLOR_FMT_A8_UNORM */
    /* Other formats share the export layout of the class that carries their range. */
    case 10u: case 11u: case 12u: case 30u: case 31u: case 32u: case 72u:
        return 2u; /* 8-bit normalized */
    case 25u: case 65u: case 92u: case 93u:
        return 4u; /* half / packed float */
    case 20u: case 22u: case 60u: case 62u: case 110u: case 112u:
        return 5u; /* 16-bit normalized needs the 32-bit export for full precision */
    case 13u: case 33u:
        return 8u;
    case 14u: case 34u:
        return 9u;
    case 23u: case 63u:
        return 10u;
    case 24u: case 64u:
        return 11u;
    case 53u: case 91u: case 103u:
        return 12u;
    case 54u: case 104u:
        return 13u;
    default:   return 0u;  /* GM_COLOR_FMT_NONE */
    }
}

bool mtl_formats_view_compatible(uint32_t parent_fmt, uint32_t view_fmt) {
    if (parent_fmt == view_fmt) return true;
    const MtlFormatTraits *p = lookup_mtl_format_traits(parent_fmt);
    const MtlFormatTraits *v = lookup_mtl_format_traits(view_fmt);
    if (!p || !v) return false;
    return p->base_class_id != 0u && p->base_class_id == v->base_class_id;
}

uint32_t tex_max_mip_levels(uint32_t w, uint32_t h, uint32_t d) {
    uint32_t m = std::max(w, std::max(h, d));
    if (m == 0u) return 1u;
    uint32_t levels = 1u;
    while (m > 1u) {
        m >>= 1u;
        ++levels;
    }
    return levels;
}

MtlStatus validate_texture_desc(const TexDescInput &in,
                                uint64_t max_device_bytes,
                                ValidatedTexDesc &out,
                                std::string &out_error) {
    out = {};
    const MtlFormatTraits *ft = lookup_mtl_format_traits(in.pixel_format);
    if (!ft) {
        out_error = "unsupported MTLPixelFormat";
        return MtlStatus::Unsupported;
    }
    if (in.texture_type > static_cast<uint64_t>(MtlTextureType::TexBuffer)) {
        out_error = "unsupported MTLTextureType";
        return MtlStatus::Unsupported;
    }
    const auto ttype = static_cast<MtlTextureType>(in.texture_type);

    if (in.storage_mode > static_cast<uint64_t>(MtlStorageMode::Memoryless)) {
        out_error = "invalid MTLStorageMode";
        return MtlStatus::InvalidArgument;
    }
    const auto storage = static_cast<MtlStorageMode>(in.storage_mode);
    if (in.iosurface_backed && storage == MtlStorageMode::Memoryless) {
        out_error = "IOSurface-backed texture cannot use MTLStorageModeMemoryless";
        return MtlStatus::InvalidArgument;
    }
    if (in.cpu_cache > static_cast<uint64_t>(MtlCpuCacheMode::WriteCombined)) {
        out_error = "invalid MTLCPUCacheMode";
        return MtlStatus::InvalidArgument;
    }
    if (in.width == 0ull || in.height == 0ull || in.depth == 0ull ||
        in.mipmap_levels == 0ull || in.array_length == 0ull) {
        out_error = "texture dimensions, mipmapLevelCount, and arrayLength must be > 0";
        return MtlStatus::InvalidArgument;
    }
    if (!is_valid_sample_count(in.sample_count)) {
        out_error = "sampleCount must be 1, 2, 4, or 8";
        return MtlStatus::InvalidArgument;
    }

    const bool is_msaa = (ttype == MtlTextureType::Tex2DMultisample ||
                          ttype == MtlTextureType::Tex2DMultisampleArray);
    if (!is_msaa && in.sample_count != 1ull) {
        out_error = "sampleCount > 1 requires a multisample texture type";
        return MtlStatus::InvalidArgument;
    }
    if (is_msaa && in.mipmap_levels != 1ull) {
        out_error = "multisample textures must have mipmapLevelCount == 1";
        return MtlStatus::InvalidArgument;
    }

    uint64_t max_w = kGfx12MaxTexDim1D2D;
    uint64_t max_h = kGfx12MaxTexDim1D2D;
    uint64_t max_d = 1ull;
    uint64_t eff_slices = in.array_length;

    switch (ttype) {
    case MtlTextureType::Tex1D:
        if (in.height != 1ull || in.depth != 1ull || in.array_length != 1ull) {
            out_error = "1D texture requires height=1, depth=1, arrayLength=1";
            return MtlStatus::InvalidArgument;
        }
        max_h = 1ull;
        break;
    case MtlTextureType::Tex1DArray:
        if (in.height != 1ull || in.depth != 1ull) {
            out_error = "1DArray texture requires height=1, depth=1";
            return MtlStatus::InvalidArgument;
        }
        max_h = 1ull;
        if (in.array_length > kGfx12MaxTexArrayLayers) {
            out_error = "1DArray arrayLength exceeds GFX12 limit (2048)";
            return MtlStatus::OutOfBounds;
        }
        break;
    case MtlTextureType::Tex2D:
    case MtlTextureType::Tex2DMultisample:
        if (in.depth != 1ull || in.array_length != 1ull) {
            out_error = "2D texture requires depth=1, arrayLength=1";
            return MtlStatus::InvalidArgument;
        }
        break;
    case MtlTextureType::Tex2DArray:
    case MtlTextureType::Tex2DMultisampleArray:
        if (in.depth != 1ull) {
            out_error = "2DArray texture requires depth=1";
            return MtlStatus::InvalidArgument;
        }
        if (in.array_length > kGfx12MaxTexArrayLayers) {
            out_error = "2DArray arrayLength exceeds GFX12 limit (2048)";
            return MtlStatus::OutOfBounds;
        }
        break;
    case MtlTextureType::TexCube:
        if (in.width != in.height || in.depth != 1ull || in.array_length != 1ull) {
            out_error = "Cube texture requires width==height, depth=1, arrayLength=1";
            return MtlStatus::InvalidArgument;
        }
        eff_slices = 6ull;
        break;
    case MtlTextureType::TexCubeArray:
        if (in.width != in.height || in.depth != 1ull) {
            out_error = "CubeArray texture requires width==height, depth=1";
            return MtlStatus::InvalidArgument;
        }
        if (in.array_length > kGfx12MaxTexArrayLayers / 6ull) {
            out_error = "CubeArray slice count exceeds GFX12 limit (2048)";
            return MtlStatus::OutOfBounds;
        }
        eff_slices = in.array_length * 6ull;
        break;
    case MtlTextureType::Tex3D:
        if (in.array_length != 1ull) {
            out_error = "3D texture requires arrayLength=1";
            return MtlStatus::InvalidArgument;
        }
        max_w = kGfx12MaxTexDim3D;
        max_h = kGfx12MaxTexDim3D;
        max_d = kGfx12MaxTexDim3D;
        break;
    case MtlTextureType::TexBuffer:
        if (in.height != 1ull || in.depth != 1ull || in.array_length != 1ull || in.mipmap_levels != 1ull ||
            ft->is_compressed || ft->is_depth || ft->is_stencil) {
            out_error = "texture buffer requires one row, one mip level and a plain color format";
            return MtlStatus::InvalidArgument;
        }
        max_w = kMaxTextureBufferTexels;
        max_h = 1ull;
        break;
    default:
        out_error = "unsupported MTLTextureType";
        return MtlStatus::Unsupported;
    }

    if (in.width > max_w || in.height > max_h || in.depth > max_d) {
        out_error = "texture dimensions exceed GFX12 hardware extent limits";
        return MtlStatus::OutOfBounds;
    }

    const uint32_t max_mips = tex_max_mip_levels(static_cast<uint32_t>(in.width),
                                                 static_cast<uint32_t>(in.height),
                                                 static_cast<uint32_t>(in.depth));
    if (in.mipmap_levels > max_mips) {
        char buf[128];
        std::snprintf(buf, sizeof(buf),
                      "mipmapLevelCount (%llu) exceeds maximum (%u) for texture dimensions",
                      static_cast<unsigned long long>(in.mipmap_levels), max_mips);
        out_error = buf;
        return MtlStatus::InvalidArgument;
    }

    if (in.iosurface_backed &&
        (ttype != MtlTextureType::Tex2D || in.mipmap_levels != 1ull ||
         in.sample_count != 1ull || in.depth != 1ull || ft->is_compressed)) {
        out_error = "IOSurface-backed texture requires uncompressed 2D single-mip single-sample descriptor";
        return MtlStatus::InvalidArgument;
    }

    out.texture_type = ttype;
    out.pixel_format = in.pixel_format;
    out.width = static_cast<uint32_t>(in.width);
    out.height = static_cast<uint32_t>(in.height);
    out.depth = static_cast<uint32_t>(in.depth);
    out.mipmap_levels = static_cast<uint32_t>(in.mipmap_levels);
    out.array_length = static_cast<uint32_t>(in.array_length);
    out.effective_slices = static_cast<uint32_t>(eff_slices);
    out.sample_count = static_cast<uint32_t>(in.sample_count);
    out.storage_mode = storage;
    out.cpu_cache = static_cast<MtlCpuCacheMode>(in.cpu_cache);
    out.usage = in.usage;
    out.bpe = ft->bpe;
    out.blk_w = ft->blk_w;
    out.blk_h = ft->blk_h;
    out.is_depth = ft->is_depth;
    out.is_stencil = ft->is_stencil;
    out.is_compressed = ft->is_compressed;
    out.prefer_linear = in.iosurface_backed ||
                        ttype == MtlTextureType::TexBuffer ||
                        storage == MtlStorageMode::Shared ||
                        storage == MtlStorageMode::Managed;

    /* Overflow & working-set sanity check against minimum packed size. */
    LinearTexLayout check_layout;
    std::string lerr;
    const MtlStatus lst = compute_linear_texture_layout(out, 1u, check_layout, lerr);
    if (lst != MtlStatus::Ok) {
        out_error = lerr;
        return lst;
    }
    if (max_device_bytes > 0ull && check_layout.total_bytes > max_device_bytes) {
        out_error = "texture allocation exceeds device recommended working set";
        return MtlStatus::OutOfBounds;
    }
    return MtlStatus::Ok;
}

void apply_hw_linear_layout(LinearTexLayout &layout,
                            const ValidatedTexDesc &desc,
                            const uint64_t *level_offsets,
                            const uint32_t *level_pitches,
                            uint64_t slice_size) {
    for (size_t lvl = 0u; lvl < layout.mips.size(); ++lvl) {
        LinearMipLevelLayout &ml = layout.mips[lvl];
        const uint32_t rows = (ml.height + desc.blk_h - 1u) / desc.blk_h;
        ml.byte_offset = level_offsets[lvl];
        ml.pitch_bytes = level_pitches[lvl] * desc.bpe;
        /* Depth slices of a 3D level are a whole surface slice apart. */
        ml.slice_bytes = desc.depth > 1u ? slice_size : static_cast<uint64_t>(ml.pitch_bytes) * rows;
        ml.total_bytes = ml.slice_bytes * ml.depth;
    }
    layout.slice_stride_bytes = slice_size;
    layout.total_bytes = slice_size * (desc.depth > 1u ? desc.depth : desc.effective_slices);
}

MtlStatus compute_linear_texture_layout(const ValidatedTexDesc &desc,
                                        uint32_t row_align_bytes,
                                        LinearTexLayout &out,
                                        std::string &out_error) {
    out = {};
    if (desc.bpe == 0u || desc.blk_w == 0u || desc.blk_h == 0u ||
        desc.mipmap_levels == 0u || desc.effective_slices == 0u) {
        out_error = "invalid texture descriptor for layout calculation";
        return MtlStatus::InvalidArgument;
    }
    const uint32_t align = row_align_bytes ? row_align_bytes : 1u;
    if ((align & (align - 1u)) != 0u) {
        out_error = "row_align_bytes must be a power of two";
        return MtlStatus::InvalidArgument;
    }

    out.mips.reserve(desc.mipmap_levels);
    out.effective_slices = desc.effective_slices;
    uint64_t slice_cursor = 0ull;

    for (uint32_t lvl = 0u; lvl < desc.mipmap_levels; ++lvl) {
        LinearMipLevelLayout ml;
        ml.width = mip_dim(desc.width, lvl);
        ml.height = mip_dim(desc.height, lvl);
        ml.depth = mip_dim(desc.depth, lvl);

        const uint64_t row_blocks = (static_cast<uint64_t>(ml.width) + desc.blk_w - 1u) / desc.blk_w;
        const uint64_t col_blocks = (static_cast<uint64_t>(ml.height) + desc.blk_h - 1u) / desc.blk_h;
        uint64_t min_pitch = 0ull;
        if (!mul_u64_checked(row_blocks, desc.bpe, min_pitch)) {
            out_error = "texture row byte size overflow";
            return MtlStatus::OutOfBounds;
        }
        bool ok = false;
        const uint64_t aligned_pitch = align_up_checked(min_pitch, align, ok);
        if (!ok || aligned_pitch > UINT32_MAX) {
            out_error = "texture aligned pitch overflow";
            return MtlStatus::OutOfBounds;
        }
        ml.pitch_bytes = static_cast<uint32_t>(aligned_pitch);

        uint64_t slice_bytes = 0ull;
        uint64_t lvl_bytes = 0ull;
        if (!mul_u64_checked(aligned_pitch, col_blocks, slice_bytes) ||
            !mul_u64_checked(slice_bytes, ml.depth, lvl_bytes) ||
            !mul_u64_checked(lvl_bytes, desc.sample_count ? desc.sample_count : 1u, lvl_bytes)) {
            out_error = "texture mip level byte size overflow";
            return MtlStatus::OutOfBounds;
        }
        ml.slice_bytes = slice_bytes;
        ml.total_bytes = lvl_bytes;
        ml.byte_offset = slice_cursor;
        if (!add_u64_checked(slice_cursor, lvl_bytes, slice_cursor)) {
            out_error = "texture slice byte size overflow";
            return MtlStatus::OutOfBounds;
        }
        out.mips.push_back(ml);
    }

    bool ok = false;
    out.slice_stride_bytes = align_up_checked(slice_cursor, 64ull, ok);
    if (!ok || !mul_u64_checked(out.slice_stride_bytes, desc.effective_slices, out.total_bytes)) {
        out_error = "texture total byte size overflow";
        return MtlStatus::OutOfBounds;
    }
    return MtlStatus::Ok;
}

MtlStatus validate_texture_region(const ValidatedTexDesc &desc,
                                  const TexRegionInput &reg,
                                  bool allow_zero_bytes_per_row_for_1d,
                                  ValidatedTexRegion &out,
                                  std::string &out_error) {
    out = {};
    if (reg.mip_level >= desc.mipmap_levels) {
        out_error = "mipmapLevel out of bounds";
        return MtlStatus::OutOfBounds;
    }
    if (reg.slice >= desc.effective_slices) {
        out_error = "slice out of bounds";
        return MtlStatus::OutOfBounds;
    }
    if (reg.width == 0ull || reg.height == 0ull || reg.depth == 0ull) {
        out_error = "texture region width, height, and depth must be > 0";
        return MtlStatus::InvalidArgument;
    }
    const uint32_t mw = mip_dim(desc.width, static_cast<uint32_t>(reg.mip_level));
    const uint32_t mh = mip_dim(desc.height, static_cast<uint32_t>(reg.mip_level));
    const uint32_t md = mip_dim(desc.depth, static_cast<uint32_t>(reg.mip_level));
    if (reg.origin_x > mw || reg.width > mw - reg.origin_x ||
        reg.origin_y > mh || reg.height > mh - reg.origin_y ||
        reg.origin_z > md || reg.depth > md - reg.origin_z) {
        out_error = "texture region exceeds mip level bounds";
        return MtlStatus::OutOfBounds;
    }

    if (desc.is_compressed &&
        ((reg.origin_x % desc.blk_w) != 0ull || (reg.origin_y % desc.blk_h) != 0ull)) {
        out_error = "compressed texture region origin must be block-aligned";
        return MtlStatus::InvalidArgument;
    }

    const uint64_t row_blocks = (reg.width + desc.blk_w - 1u) / desc.blk_w;
    const uint64_t row_count = (reg.height + desc.blk_h - 1u) / desc.blk_h;
    const uint32_t caller_bpe = xr10::is_xr10_mtl_format(desc.pixel_format)
                                    ? xr10::xr10_logical_bpe(desc.pixel_format)
                                    : desc.bpe;
    uint64_t min_row_bytes = 0ull;
    if (!mul_u64_checked(row_blocks, caller_bpe, min_row_bytes)) {
        out_error = "region row byte count overflow";
        return MtlStatus::OutOfBounds;
    }

    /* Metal treats a zero stride as tightly packed for every texture class.  The
     * old 1D-only exception made valid 2D/3D replaceRegion:/getBytes: calls fail. */
    (void)allow_zero_bytes_per_row_for_1d;
    uint64_t src_row_stride = reg.bytes_per_row ? reg.bytes_per_row : min_row_bytes;
    if (src_row_stride < min_row_bytes) {
        out_error = "bytesPerRow smaller than packed region row bytes";
        return MtlStatus::InvalidArgument;
    }

    uint64_t tight_img_bytes = min_row_bytes;
    if (row_count > 1ull) {
        uint64_t prev_rows = 0ull;
        if (!mul_u64_checked(row_count - 1ull, src_row_stride, prev_rows) ||
            !add_u64_checked(prev_rows, min_row_bytes, tight_img_bytes)) {
            out_error = "region image byte count overflow";
            return MtlStatus::OutOfBounds;
        }
    }

    uint64_t src_img_stride = reg.bytes_per_image ? reg.bytes_per_image : tight_img_bytes;
    if (reg.depth > 1ull) {
        if (src_img_stride < tight_img_bytes) {
            out_error = "bytesPerImage smaller than required 3D region slice bytes";
            return MtlStatus::InvalidArgument;
        }
    } else if (src_img_stride == 0ull) {
        src_img_stride = tight_img_bytes;
    }

    uint64_t min_caller = tight_img_bytes;
    if (reg.depth > 1ull) {
        uint64_t prev_imgs = 0ull;
        if (!mul_u64_checked(reg.depth - 1ull, src_img_stride, prev_imgs) ||
            !add_u64_checked(prev_imgs, tight_img_bytes, min_caller)) {
            out_error = "region total byte count overflow";
            return MtlStatus::OutOfBounds;
        }
    }

    out.mip_level = static_cast<uint32_t>(reg.mip_level);
    out.slice = static_cast<uint32_t>(reg.slice);
    out.origin_x = static_cast<uint32_t>(reg.origin_x);
    out.origin_y = static_cast<uint32_t>(reg.origin_y);
    out.origin_z = static_cast<uint32_t>(reg.origin_z);
    out.width = static_cast<uint32_t>(reg.width);
    out.height = static_cast<uint32_t>(reg.height);
    out.depth = static_cast<uint32_t>(reg.depth);
    out.row_copy_bytes = min_row_bytes;
    out.row_count = row_count;
    out.src_row_stride = src_row_stride;
    out.src_image_stride = src_img_stride;
    out.min_caller_bytes = min_caller;
    return MtlStatus::Ok;
}

MtlStatus plan_tiled_texture_cpu_transfer(const ValidatedTexDesc &desc,
                                          const TexRegionInput &reg,
                                          bool is_upload,
                                          bool has_dcc,
                                          bool is_linear,
                                          TiledCpuTransferPlan &out,
                                          std::string &out_error) {
    out = {};
    if (desc.storage_mode == MtlStorageMode::Private ||
        desc.storage_mode == MtlStorageMode::Memoryless) {
        out_error = "tiled CPU transfer is invalid on Private/Memoryless texture";
        return MtlStatus::InvalidArgument;
    }
    if (is_linear) {
        out_error = "plan_tiled_texture_cpu_transfer requires non-linear tiled layout";
        return MtlStatus::InvalidArgument;
    }
    const MtlStatus vst = validate_texture_region(desc, reg, true, out.region, out_error);
    if (vst != MtlStatus::Ok) {
        return vst;
    }
    if (out.region.row_copy_bytes == 0ull || out.region.row_count == 0ull) {
        out_error = "tiled CPU transfer requires non-empty region";
        return MtlStatus::InvalidArgument;
    }
    const uint64_t row_blocks = (out.region.width + desc.blk_w - 1u) / desc.blk_w;
    uint64_t gpu_row_bytes = 0ull;
    if (!mul_u64_checked(row_blocks, desc.bpe, gpu_row_bytes) || gpu_row_bytes == 0ull) {
        out_error = "tiled CPU transfer GPU row byte overflow";
        return MtlStatus::OutOfBounds;
    }
    const uint64_t aligned_pitch =
        (gpu_row_bytes + 255ull) & ~255ull;
    if (aligned_pitch == 0ull || aligned_pitch > 0xFFFFFFFFull) {
        out_error = "tiled CPU transfer bounce pitch overflow";
        return MtlStatus::OutOfBounds;
    }
    uint64_t bounce_bytes = 0ull;
    uint64_t bounce_slice_bytes = 0ull;
    if (!mul_u64_checked(aligned_pitch, out.region.row_count, bounce_slice_bytes) ||
        !mul_u64_checked(bounce_slice_bytes, out.region.depth, bounce_bytes) || bounce_bytes == 0ull) {
        out_error = "tiled CPU transfer bounce size overflow";
        return MtlStatus::OutOfBounds;
    }
    out.bounce_row_pitch = static_cast<uint32_t>(aligned_pitch);
    out.bounce_bytes = bounce_bytes;
    /* Any CPU upload into a depth/stencil texture invalidates HiZ metadata (docs/INVARIANTS.md). */
    out.invalidates_hiz = is_upload && (desc.is_depth || desc.is_stencil);
    const bool bpe_pot = (desc.bpe >= 1u && desc.bpe <= 16u && (desc.bpe & (desc.bpe - 1u)) == 0u);
    if (!has_dcc && desc.sample_count == 1u && !desc.is_compressed && bpe_pot &&
        desc.texture_type == MtlTextureType::Tex2D) {
        out.route = TiledCpuTransferRoute::Sdma7Tiled;
    } else {
        out.route = TiledCpuTransferRoute::ComputeMetaCopy;
    }
    return MtlStatus::Ok;
}

MtlStatus copy_texture_region_cpu(void *tex_base,
                                  const LinearTexLayout &layout,
                                  const ValidatedTexDesc &desc,
                                  const ValidatedTexRegion &reg,
                                  void *caller_ptr,
                                  bool upload_to_texture,
                                  std::string &out_error) {
    if (!tex_base || !caller_ptr) {
        out_error = "null pointer in CPU texture region copy";
        return MtlStatus::InvalidArgument;
    }
    if (reg.mip_level >= layout.mips.size() || reg.slice >= layout.effective_slices) {
        out_error = "texture region mip or slice outside layout";
        return MtlStatus::OutOfBounds;
    }
    const auto &ml = layout.mips[reg.mip_level];
    const uint64_t x_blk = reg.origin_x / desc.blk_w;
    const uint64_t y_blk = reg.origin_y / desc.blk_h;
    const uint64_t slice_base = static_cast<uint64_t>(reg.slice) * layout.slice_stride_bytes + ml.byte_offset;

    auto *tex_bytes = static_cast<uint8_t *>(tex_base);
    auto *ext_bytes = static_cast<uint8_t *>(caller_ptr);
    const bool is_xr10 = xr10::is_xr10_mtl_format(desc.pixel_format);
    const uint64_t tex_row_bytes =
        ((static_cast<uint64_t>(reg.width) + desc.blk_w - 1u) / desc.blk_w) * desc.bpe;

    for (uint32_t z = 0u; z < reg.depth; ++z) {
        const uint64_t tex_z_off = slice_base + static_cast<uint64_t>(reg.origin_z + z) * ml.slice_bytes;
        const uint64_t ext_z_off = static_cast<uint64_t>(z) * reg.src_image_stride;
        for (uint64_t r = 0ull; r < reg.row_count; ++r) {
            const uint64_t tex_row_off =
                tex_z_off + (y_blk + r) * ml.pitch_bytes + x_blk * desc.bpe;
            const uint64_t ext_row_off = ext_z_off + r * reg.src_row_stride;
            if (tex_row_off + tex_row_bytes > layout.total_bytes) {
                out_error = "computed texture row write exceeds allocation bounds";
                return MtlStatus::OutOfBounds;
            }
            if (is_xr10) {
                if (upload_to_texture) {
                    xr10::transcode_xr10_row_to_rgba16f(
                        desc.pixel_format, ext_bytes + ext_row_off,
                        tex_bytes + tex_row_off, reg.width);
                } else {
                    xr10::transcode_rgba16f_row_to_xr10(
                        desc.pixel_format, tex_bytes + tex_row_off,
                        ext_bytes + ext_row_off, reg.width);
                }
            } else if (upload_to_texture) {
                std::memcpy(tex_bytes + tex_row_off, ext_bytes + ext_row_off,
                            static_cast<size_t>(reg.row_copy_bytes));
            } else {
                std::memcpy(ext_bytes + ext_row_off, tex_bytes + tex_row_off,
                            static_cast<size_t>(reg.row_copy_bytes));
            }
        }
    }
    return MtlStatus::Ok;
}

MtlStatus validate_texture_view(const ValidatedTexDesc &parent,
                                const TexViewInput &in,
                                ValidatedTexDesc &out_view,
                                std::string &out_error) {
    out_view = {};
    if (!mtl_formats_view_compatible(parent.pixel_format, in.view_format)) {
        out_error = "incompatible pixel format for texture view";
        return MtlStatus::InvalidArgument;
    }
    if (in.view_type > static_cast<uint64_t>(MtlTextureType::Tex2DMultisampleArray)) {
        out_error = "unsupported MTLTextureType for texture view";
        return MtlStatus::Unsupported;
    }
    const auto vtype = static_cast<MtlTextureType>(in.view_type);
    if (!is_valid_texture_view_type(parent.texture_type, vtype)) {
        out_error = "incompatible textureType for texture view";
        return MtlStatus::InvalidArgument;
    }
    if (in.level_count == 0ull || in.level_start >= parent.mipmap_levels ||
        in.level_count > parent.mipmap_levels - in.level_start) {
        out_error = "texture view level range out of bounds";
        return MtlStatus::OutOfBounds;
    }
    if (in.slice_count == 0ull || in.slice_start >= parent.effective_slices ||
        in.slice_count > parent.effective_slices - in.slice_start) {
        out_error = "texture view slice range out of bounds";
        return MtlStatus::OutOfBounds;
    }
    if (vtype == MtlTextureType::TexCube && in.slice_count != 6ull) {
        out_error = "Cube texture view requires exactly 6 slices";
        return MtlStatus::InvalidArgument;
    }
    if (vtype == MtlTextureType::TexCubeArray && (in.slice_count % 6ull) != 0ull) {
        out_error = "CubeArray texture view requires slice count multiple of 6";
        return MtlStatus::InvalidArgument;
    }
    if ((vtype == MtlTextureType::Tex1D || vtype == MtlTextureType::Tex2D ||
         vtype == MtlTextureType::Tex2DMultisample || vtype == MtlTextureType::Tex3D) &&
        in.slice_count != 1ull) {
        out_error = "non-array texture view requires slice count == 1";
        return MtlStatus::InvalidArgument;
    }

    const MtlFormatTraits *ft = lookup_mtl_format_traits(in.view_format);
    if (!ft) {
        out_error = "unsupported view pixel format";
        return MtlStatus::Unsupported;
    }

    out_view = parent;
    out_view.texture_type = vtype;
    out_view.pixel_format = in.view_format;
    out_view.width = mip_dim(parent.width, static_cast<uint32_t>(in.level_start));
    out_view.height = mip_dim(parent.height, static_cast<uint32_t>(in.level_start));
    out_view.depth = mip_dim(parent.depth, static_cast<uint32_t>(in.level_start));
    out_view.mipmap_levels = static_cast<uint32_t>(in.level_count);
    out_view.effective_slices = static_cast<uint32_t>(in.slice_count);
    out_view.array_length = (vtype == MtlTextureType::TexCube || vtype == MtlTextureType::TexCubeArray)
                                ? static_cast<uint32_t>(in.slice_count / 6ull)
                                : static_cast<uint32_t>(in.slice_count);
    out_view.is_depth = ft->is_depth;
    out_view.is_stencil = ft->is_stencil;
    return MtlStatus::Ok;
}

MtlStatus validate_sampler_desc(const SamplerDescInput &in, std::string &out_error) {
    if (in.s_address_mode > 5u || in.t_address_mode > 5u || in.r_address_mode > 5u) {
        out_error = "invalid MTLSamplerAddressMode";
        return MtlStatus::InvalidArgument;
    }
    if (in.min_filter > 1u || in.mag_filter > 1u || in.mip_filter > 2u) {
        out_error = "invalid MTLSampler filter enum";
        return MtlStatus::InvalidArgument;
    }
    if (in.max_anisotropy == 0ull || in.max_anisotropy > kGfx12MaxAnisotropy) {
        out_error = "maxAnisotropy must be in [1, 16]";
        return MtlStatus::InvalidArgument;
    }
    if (std::isnan(in.lod_min_clamp) || std::isnan(in.lod_max_clamp) ||
        in.lod_min_clamp > in.lod_max_clamp) {
        out_error = "invalid sampler LOD clamp range";
        return MtlStatus::InvalidArgument;
    }
    if (in.compare_function > 7u) {
        out_error = "invalid sampler compareFunction";
        return MtlStatus::InvalidArgument;
    }
    if (std::isnan(in.lod_bias) || in.reduction_mode > 2u) {
        out_error = "invalid sampler lodBias or reductionMode";
        return MtlStatus::InvalidArgument;
    }
    if (in.border_color > 2u) {
        out_error = "invalid sampler borderColor";
        return MtlStatus::InvalidArgument;
    }
    if (!in.normalized_coords) {
        if (in.mip_filter != 0u) {
            out_error = "unnormalized sampler coordinates forbid mip filtering";
            return MtlStatus::InvalidArgument;
        }
        auto valid_unnorm_addr = [](uint32_t m) { return m == 0u || m == 4u || m == 5u; }; /* the clamp modes */
        if (!valid_unnorm_addr(in.s_address_mode) || !valid_unnorm_addr(in.t_address_mode) ||
            !valid_unnorm_addr(in.r_address_mode)) {
            out_error = "unnormalized sampler coordinates require a clamp address mode";
            return MtlStatus::InvalidArgument;
        }
    }
    return MtlStatus::Ok;
}

MtlStatus encode_depth_stencil_state(const DepthStencilDescInput &in,
                                     gm_native_gfx_depth_stencil_state_t &out_ds,
                                     std::string &out_error) {
    out_ds = {};
    if (in.depth_compare_func > 7ull) {
        out_error = "invalid depthCompareFunction";
        return MtlStatus::InvalidArgument;
    }
    out_ds.depth_compare_func = static_cast<gm_native_compare_func_t>(in.depth_compare_func);
    out_ds.depth_write_enable = in.depth_write_enable;
    out_ds.depth_test_enable = (in.depth_compare_func != 7ull) || in.depth_write_enable;
    out_ds.early_z_enable = true;

    auto encode_face = [&](const StencilDescInput &s, gm_native_gfx_stencil_face_t &f) -> bool {
        if (s.compare_func > 7ull) {
            out_error = "invalid stencil compareFunction";
            return false;
        }
        f.compare_func = static_cast<gm_native_compare_func_t>(s.compare_func);
        if (!mtl_stencil_op_to_native(s.fail_op, f.fail_op) ||
            !mtl_stencil_op_to_native(s.depth_fail_op, f.depth_fail_op) ||
            !mtl_stencil_op_to_native(s.pass_op, f.pass_op)) {
            out_error = "invalid MTLStencilOperation";
            return false;
        }
        f.read_mask = static_cast<uint8_t>(s.read_mask & 0xFFu);
        f.write_mask = static_cast<uint8_t>(s.write_mask & 0xFFu);
        f.ref_value = 0u;
        return true;
    };

    auto is_stencil_face_active = [](const StencilDescInput &s) -> bool {
        return (s.compare_func != 7ull /* Always */) ||
               (s.fail_op != 0ull /* Keep */) ||
               (s.depth_fail_op != 0ull /* Keep */) ||
               (s.pass_op != 0ull /* Keep */);
    };
    out_ds.stencil_enable = (in.has_front_stencil && is_stencil_face_active(in.front_stencil)) ||
                            (in.has_back_stencil && is_stencil_face_active(in.back_stencil));
    if (in.has_front_stencil) {
        if (!encode_face(in.front_stencil, out_ds.front_stencil)) {
            return MtlStatus::InvalidArgument;
        }
    } else {
        out_ds.front_stencil = {GM_NATIVE_CMP_ALWAYS, GM_NATIVE_STENCIL_KEEP,
                                GM_NATIVE_STENCIL_KEEP, GM_NATIVE_STENCIL_KEEP, 0xFFu, 0xFFu, 0u};
    }
    if (in.has_back_stencil) {
        if (!encode_face(in.back_stencil, out_ds.back_stencil)) {
            return MtlStatus::InvalidArgument;
        }
    } else {
        out_ds.back_stencil = out_ds.front_stencil;
    }
    return MtlStatus::Ok;
}

bool mtl_blend_factor_to_native(uint64_t mtl_factor, uint8_t &out_factor) {
    /* Values match GFX12 CB_BLEND*_CONTROL factor encoding in gm_native_gfx_state.h. */
    switch (static_cast<MtlBlendFactor>(mtl_factor)) {
    case MtlBlendFactor::Zero:                     out_factor = 0u; return true;
    case MtlBlendFactor::One:                      out_factor = 1u; return true;
    case MtlBlendFactor::SourceColor:              out_factor = 2u; return true;
    case MtlBlendFactor::OneMinusSourceColor:      out_factor = 3u; return true;
    case MtlBlendFactor::SourceAlpha:              out_factor = 4u; return true;
    case MtlBlendFactor::OneMinusSourceAlpha:      out_factor = 5u; return true;
    case MtlBlendFactor::DestinationAlpha:         out_factor = 6u; return true;
    case MtlBlendFactor::OneMinusDestinationAlpha: out_factor = 7u; return true;
    case MtlBlendFactor::DestinationColor:         out_factor = 8u; return true;
    case MtlBlendFactor::OneMinusDestinationColor: out_factor = 9u; return true;
    case MtlBlendFactor::SourceAlphaSaturated:     out_factor = 10u; return true;
    case MtlBlendFactor::BlendColor:               out_factor = 11u; return true;
    case MtlBlendFactor::OneMinusBlendColor:       out_factor = 12u; return true;
    case MtlBlendFactor::Source1Color:             out_factor = 13u; return true;
    case MtlBlendFactor::OneMinusSource1Color:     out_factor = 14u; return true;
    case MtlBlendFactor::Source1Alpha:             out_factor = 15u; return true;
    case MtlBlendFactor::OneMinusSource1Alpha:     out_factor = 16u; return true;
    case MtlBlendFactor::BlendAlpha:               out_factor = 17u; return true;
    case MtlBlendFactor::OneMinusBlendAlpha:       out_factor = 18u; return true;
    default: return false;
    }
}

bool mtl_blend_op_to_native(uint64_t mtl_op, uint8_t &out_op) {
    switch (static_cast<MtlBlendOperation>(mtl_op)) {
    case MtlBlendOperation::Add:             out_op = 0u; return true;
    case MtlBlendOperation::Subtract:        out_op = 1u; return true;
    case MtlBlendOperation::Min:             out_op = 2u; return true;
    case MtlBlendOperation::Max:             out_op = 3u; return true;
    case MtlBlendOperation::ReverseSubtract: out_op = 4u; return true;
    default: return false;
    }
}

bool mtl_primitive_type_to_gfx12(uint64_t mtl_prim, uint32_t &out_prim, uint32_t &out_verts_per_prim) {
    switch (static_cast<MtlPrimitiveType>(mtl_prim)) {
    case MtlPrimitiveType::Point:
        out_prim = GM_NATIVE_PRIM_POINTLIST;
        out_verts_per_prim = 1u;
        return true;
    case MtlPrimitiveType::Line:
        out_prim = GM_NATIVE_PRIM_LINELIST;
        out_verts_per_prim = 2u;
        return true;
    case MtlPrimitiveType::LineStrip:
        out_prim = GM_NATIVE_PRIM_LINESTRIP;
        out_verts_per_prim = 2u;
        return true;
    case MtlPrimitiveType::Triangle:
        out_prim = GM_NATIVE_PRIM_TRILIST;
        out_verts_per_prim = 3u;
        return true;
    case MtlPrimitiveType::TriangleStrip:
        out_prim = GM_NATIVE_PRIM_TRISTRIP;
        out_verts_per_prim = 3u;
        return true;
    default:
        return false;
    }
}

bool mtl_index_type_to_gfx12(uint64_t mtl_idx, uint32_t &out_idx_type, uint32_t &out_bytes_per_idx) {
    switch (static_cast<MtlIndexType>(mtl_idx)) {
    case MtlIndexType::UInt16:
        out_idx_type = GM_NATIVE_INDEX_TYPE_U16;
        out_bytes_per_idx = 2u;
        return true;
    case MtlIndexType::UInt32:
        out_idx_type = GM_NATIVE_INDEX_TYPE_U32;
        out_bytes_per_idx = 4u;
        return true;
    default:
        return false;
    }
}

MtlStatus validate_render_pipeline_desc(const RenderPipelineDescInput &in,
                                        gm_native_gfx_blend_state_t out_blends[kGfx12MaxColorTargets],
                                        std::string &out_error) {
    for (uint32_t i = 0u; i < kGfx12MaxColorTargets; ++i) {
        out_blends[i] = {};
        out_blends[i].write_mask = 0xFu;
    }
    if (!in.has_vertex_function) {
        out_error = "render pipeline requires a vertexFunction";
        return MtlStatus::InvalidArgument;
    }
    if (in.vertex_function_type != static_cast<uint64_t>(MtlFunctionType::Vertex)) {
        out_error = "vertexFunction must have MTLFunctionTypeVertex";
        return MtlStatus::InvalidArgument;
    }
    if (in.has_fragment_function &&
        in.fragment_function_type != static_cast<uint64_t>(MtlFunctionType::Fragment)) {
        out_error = "fragmentFunction must have MTLFunctionTypeFragment";
        return MtlStatus::InvalidArgument;
    }
    if (!is_valid_sample_count(in.sample_count)) {
        out_error = "render pipeline sampleCount must be 1, 2, 4, or 8";
        return MtlStatus::InvalidArgument;
    }
    if (in.color_count > kGfx12MaxColorTargets) {
        out_error = "render pipeline exceeds 8 color attachments";
        return MtlStatus::InvalidArgument;
    }

    if (in.depth_format != 0u && mtl_format_to_gfx_format(in.depth_format) == GM_NATIVE_FMT_INVALID) {
        out_error = "unsupported depthAttachmentPixelFormat";
        return MtlStatus::Unsupported;
    }
    if (in.stencil_format != 0u && mtl_format_to_gfx_format(in.stencil_format) == GM_NATIVE_FMT_INVALID) {
        out_error = "unsupported stencilAttachmentPixelFormat";
        return MtlStatus::Unsupported;
    }

    for (uint32_t i = 0u; i < in.color_count; ++i) {
        const auto &c = in.colors[i];
        if (c.pixel_format == 0u) continue;
        if (mtl_format_to_gfx_format(c.pixel_format) == GM_NATIVE_FMT_INVALID ||
            mtl_format_to_color_attachment_fmt(c.pixel_format) == 0u) {
            out_error = "unsupported color attachment pixel format for GFX12 render pipeline";
            return MtlStatus::Unsupported;
        }
        auto &b = out_blends[i];
        b.blend_enable = c.blend_enable;
        /* Metal MTLColorWriteMask is R=bit3, G=bit2, B=bit1, A=bit0;
         * GFX12 CB_TARGET_MASK is R=bit0, G=bit1, B=bit2, A=bit3. */
        const uint8_t mw = static_cast<uint8_t>(c.write_mask & 0xFu);
        b.write_mask = static_cast<uint8_t>(
            ((mw & 0x8u) ? 0x1u : 0u) | ((mw & 0x4u) ? 0x2u : 0u) |
            ((mw & 0x2u) ? 0x4u : 0u) | ((mw & 0x1u) ? 0x8u : 0u));
        if (!mtl_blend_factor_to_native(c.src_rgb, b.src_rgb) ||
            !mtl_blend_factor_to_native(c.dst_rgb, b.dst_rgb) ||
            !mtl_blend_factor_to_native(c.src_alpha, b.src_alpha) ||
            !mtl_blend_factor_to_native(c.dst_alpha, b.dst_alpha) ||
            !mtl_blend_op_to_native(c.op_rgb, b.op_rgb) ||
            !mtl_blend_op_to_native(c.op_alpha, b.op_alpha)) {
            out_error = "invalid blend factor or blend operation";
            return MtlStatus::InvalidArgument;
        }
        const bool has_src1_factor =
            gm_native_gfx_blend_factor_is_dual_source(b.src_rgb) ||
            gm_native_gfx_blend_factor_is_dual_source(b.dst_rgb) ||
            gm_native_gfx_blend_factor_is_dual_source(b.src_alpha) ||
            gm_native_gfx_blend_factor_is_dual_source(b.dst_alpha);
        if (i > 0u && has_src1_factor) {
            out_error = "SRC1 blend factors are only valid on color attachment 0";
            return MtlStatus::InvalidArgument;
        }
        /* BGR10_XR[_sRGB] carries bits [31:30] in the RGBA16Float backing alpha lane as
         * finite FP16 {0.0, 0.25, 0.5, 1.0}. Render draws must overwrite [31:30] with 11
         * (alpha = 1.0 = 0x3C00, matching Apple M5):
         *  - When any RGB channel is written, unmask bit 3 and enable separate-alpha CB
         *    blending (ZERO * src_a + ONE * FORCE_DST_ALPHA_1 = 1.0) so every drawn pixel
         *    stores 0x3C00 regardless of the fragment shader's alpha export.
         *  - When blending is enabled on RGB, remap destination-alpha factors assuming
         *    dst_a == 1.0 so prior spare bits never leak into RGB blending.
         *  - When no RGB channel is written, suppress alpha-only writes so spare bits stay intact. */
        const bool is_bgr10_xr =
            xr10::is_xr10_mtl_format(c.pixel_format) && !xr10::is_xr10_has_alpha(c.pixel_format);
        if (is_bgr10_xr) {
            if ((b.write_mask & 0x7u) != 0u) {
                b.write_mask |= 0x8u;
                if (!b.blend_enable) {
                    b.blend_enable = true;
                    b.src_rgb = GM_NATIVE_BLEND_ONE;
                    b.dst_rgb = GM_NATIVE_BLEND_ZERO;
                    b.op_rgb = GM_NATIVE_BLEND_OP_ADD;
                } else {
                    auto sanitize_no_alpha_dst = [](uint8_t f) -> uint8_t {
                        if (f == GM_NATIVE_BLEND_DST_ALPHA) return GM_NATIVE_BLEND_ONE;
                        if (f == GM_NATIVE_BLEND_ONE_MINUS_DST_ALPHA) return GM_NATIVE_BLEND_ZERO;
                        if (f == GM_NATIVE_BLEND_SRC_ALPHA_SATURATE) return GM_NATIVE_BLEND_ZERO;
                        return f;
                    };
                    b.src_rgb = sanitize_no_alpha_dst(b.src_rgb);
                    b.dst_rgb = sanitize_no_alpha_dst(b.dst_rgb);
                }
                b.src_alpha = GM_NATIVE_BLEND_ZERO;
                b.dst_alpha = GM_NATIVE_BLEND_ONE;
                b.op_alpha = GM_NATIVE_BLEND_OP_ADD;
            } else {
                b.write_mask = 0u;
            }
        }
    }
    if (gm_native_gfx_blend_is_dual_source(&out_blends[0])) {
        for (uint32_t i = 1u; i < in.color_count; ++i) {
            if (in.colors[i].pixel_format != 0u) {
                out_error = "dual-source blending on color attachment 0 forbids MRT1+";
                return MtlStatus::InvalidArgument;
            }
        }
    }
    return MtlStatus::Ok;
}

uint32_t covered_samples(uint32_t sample_count, uint64_t mask, float coverage, bool invert_coverage) {
    const uint32_t all = (1u << std::min(sample_count, 16u)) - 1u;
    const float share = coverage > 0.0f ? std::min(coverage, 1.0f) : 0.0f; /* NaN counts as 0 */
    if (share < 1.0f) {
        const uint32_t n = static_cast<uint32_t>(share * static_cast<float>(sample_count) + 0.5f);
        const uint32_t kept = (1u << n) - 1u;
        mask &= invert_coverage ? ~kept : kept;
    }
    return static_cast<uint32_t>(mask) & all;
}

MtlStatus validate_viewport(const ViewportInput &in,
                            bool y_flip,
                            gm_native_gfx_viewport_t &out_vp,
                            std::string &out_error) {
    out_vp = {};
    if (!std::isfinite(in.origin_x) || !std::isfinite(in.origin_y) ||
        !std::isfinite(in.width) || !std::isfinite(in.height) ||
        !std::isfinite(in.znear) || !std::isfinite(in.zfar)) {
        out_error = "viewport contains NaN or Inf";
        return MtlStatus::InvalidArgument;
    }
    /* An empty viewport draws nothing, and OpenGL mirrors the image with a negative size. */
    if (in.znear < 0.0 || in.znear > 1.0 || in.zfar < 0.0 || in.zfar > 1.0) {
        out_error = "viewport znear and zfar must be in [0, 1]";
        return MtlStatus::InvalidArgument;
    }
    out_vp.origin_x = static_cast<float>(in.origin_x);
    out_vp.origin_y = static_cast<float>(in.origin_y);
    out_vp.width = static_cast<float>(in.width);
    out_vp.height = static_cast<float>(in.height);
    out_vp.znear = static_cast<float>(in.znear);
    out_vp.zfar = static_cast<float>(in.zfar);
    out_vp.y_flip = y_flip;
    return MtlStatus::Ok;
}

gm_native_gfx_scissor_t clamp_scissor_rect(uint64_t x, uint64_t y, uint64_t w, uint64_t h,
                                           uint32_t target_w, uint32_t target_h) {
    x = std::min<uint64_t>(x, target_w);
    y = std::min<uint64_t>(y, target_h);
    gm_native_gfx_scissor_t sc = {};
    sc.x = static_cast<uint32_t>(x);
    sc.y = static_cast<uint32_t>(y);
    sc.width = static_cast<uint32_t>(std::min<uint64_t>(w, target_w - x));
    sc.height = static_cast<uint32_t>(std::min<uint64_t>(h, target_h - y));
    return sc;
}

bool encode_clear_color_pixel(uint32_t mtl_pixel_format,
                              double r, double g, double b, double a,
                              uint8_t out_bytes[16],
                              uint32_t &out_bpe) {
    if (!out_bytes) {
        out_bpe = 0u;
        return false;
    }
    std::memset(out_bytes, 0, 16u);
    out_bpe = 0u;

    auto write_u16 = [&](const uint16_t *v, uint32_t count) {
        std::memcpy(out_bytes, v, static_cast<size_t>(count) * sizeof(uint16_t));
        out_bpe = count * 2u;
        return true;
    };
    auto write_u32 = [&](const uint32_t *v, uint32_t count) {
        std::memcpy(out_bytes, v, static_cast<size_t>(count) * sizeof(uint32_t));
        out_bpe = count * 4u;
        return true;
    };
    auto write_i32 = [&](const int32_t *v, uint32_t count) {
        std::memcpy(out_bytes, v, static_cast<size_t>(count) * sizeof(int32_t));
        out_bpe = count * 4u;
        return true;
    };
    auto write_f32 = [&](const float *v, uint32_t count) {
        std::memcpy(out_bytes, v, static_cast<size_t>(count) * sizeof(float));
        out_bpe = count * 4u;
        return true;
    };

    switch (mtl_pixel_format) {
    /* 8-bit */
    case 1u:  /* A8Unorm */
        out_bytes[0] = unorm8(a);
        out_bpe = 1u;
        return true;
    case 10u: /* R8Unorm */
        out_bytes[0] = unorm8(r);
        out_bpe = 1u;
        return true;
    case 11u: /* R8Unorm_sRGB */
        out_bytes[0] = linear_to_srgb8(r);
        out_bpe = 1u;
        return true;
    case 12u: /* R8Snorm */
        out_bytes[0] = snorm8(r);
        out_bpe = 1u;
        return true;
    case 13u: /* R8Uint */
        out_bytes[0] = static_cast<uint8_t>(uint_clamp(r, 255u));
        out_bpe = 1u;
        return true;
    case 14u: /* R8Sint */
        out_bytes[0] = static_cast<uint8_t>(static_cast<int8_t>(sint_clamp(r, -128, 127)));
        out_bpe = 1u;
        return true;

    /* 16-bit */
    case 20u: { const uint16_t v = unorm16(r); return write_u16(&v, 1u); } /* R16Unorm */
    case 22u: { const uint16_t v = snorm16(r); return write_u16(&v, 1u); } /* R16Snorm */
    case 23u: { const uint16_t v = static_cast<uint16_t>(uint_clamp(r, 65535u)); return write_u16(&v, 1u); } /* R16Uint */
    case 24u: { const uint16_t v = static_cast<uint16_t>(static_cast<int16_t>(sint_clamp(r, -32768, 32767))); return write_u16(&v, 1u); } /* R16Sint */
    case 25u: { const uint16_t v = float_to_half_bits(static_cast<float>(r)); return write_u16(&v, 1u); } /* R16Float */
    case 30u: /* RG8Unorm */
        out_bytes[0] = unorm8(r);
        out_bytes[1] = unorm8(g);
        out_bpe = 2u;
        return true;
    case 31u: /* RG8Unorm_sRGB */
        out_bytes[0] = linear_to_srgb8(r);
        out_bytes[1] = linear_to_srgb8(g);
        out_bpe = 2u;
        return true;
    case 32u: /* RG8Snorm */
        out_bytes[0] = snorm8(r);
        out_bytes[1] = snorm8(g);
        out_bpe = 2u;
        return true;
    case 33u: /* RG8Uint */
        out_bytes[0] = static_cast<uint8_t>(uint_clamp(r, 255u));
        out_bytes[1] = static_cast<uint8_t>(uint_clamp(g, 255u));
        out_bpe = 2u;
        return true;
    case 34u: /* RG8Sint */
        out_bytes[0] = static_cast<uint8_t>(static_cast<int8_t>(sint_clamp(r, -128, 127)));
        out_bytes[1] = static_cast<uint8_t>(static_cast<int8_t>(sint_clamp(g, -128, 127)));
        out_bpe = 2u;
        return true;

    /* 32-bit */
    case 53u: { const uint32_t v = uint_clamp(r, UINT32_MAX); return write_u32(&v, 1u); } /* R32Uint */
    case 54u: { const int32_t v = sint_clamp(r, INT32_MIN, INT32_MAX); return write_i32(&v, 1u); } /* R32Sint */
    case 55u: { const float v = static_cast<float>(r); return write_f32(&v, 1u); } /* R32Float */
    case 60u: { const uint16_t v[2] = {unorm16(r), unorm16(g)}; return write_u16(v, 2u); } /* RG16Unorm */
    case 62u: { const uint16_t v[2] = {snorm16(r), snorm16(g)}; return write_u16(v, 2u); } /* RG16Snorm */
    case 63u: { const uint16_t v[2] = {static_cast<uint16_t>(uint_clamp(r, 65535u)), static_cast<uint16_t>(uint_clamp(g, 65535u))}; return write_u16(v, 2u); } /* RG16Uint */
    case 64u: { const uint16_t v[2] = {static_cast<uint16_t>(static_cast<int16_t>(sint_clamp(r, -32768, 32767))), static_cast<uint16_t>(static_cast<int16_t>(sint_clamp(g, -32768, 32767)))}; return write_u16(v, 2u); } /* RG16Sint */
    case 65u: { const uint16_t v[2] = {float_to_half_bits(static_cast<float>(r)), float_to_half_bits(static_cast<float>(g))}; return write_u16(v, 2u); } /* RG16Float */
    case 70u: /* RGBA8Unorm */
        out_bytes[0] = unorm8(r);
        out_bytes[1] = unorm8(g);
        out_bytes[2] = unorm8(b);
        out_bytes[3] = unorm8(a);
        out_bpe = 4u;
        return true;
    case 71u: /* RGBA8Unorm_sRGB */
        out_bytes[0] = linear_to_srgb8(r);
        out_bytes[1] = linear_to_srgb8(g);
        out_bytes[2] = linear_to_srgb8(b);
        out_bytes[3] = unorm8(a);
        out_bpe = 4u;
        return true;
    case 72u: /* RGBA8Snorm */
        out_bytes[0] = snorm8(r);
        out_bytes[1] = snorm8(g);
        out_bytes[2] = snorm8(b);
        out_bytes[3] = snorm8(a);
        out_bpe = 4u;
        return true;
    case 73u: /* RGBA8Uint */
        out_bytes[0] = static_cast<uint8_t>(uint_clamp(r, 255u));
        out_bytes[1] = static_cast<uint8_t>(uint_clamp(g, 255u));
        out_bytes[2] = static_cast<uint8_t>(uint_clamp(b, 255u));
        out_bytes[3] = static_cast<uint8_t>(uint_clamp(a, 255u));
        out_bpe = 4u;
        return true;
    case 74u: /* RGBA8Sint */
        out_bytes[0] = static_cast<uint8_t>(static_cast<int8_t>(sint_clamp(r, -128, 127)));
        out_bytes[1] = static_cast<uint8_t>(static_cast<int8_t>(sint_clamp(g, -128, 127)));
        out_bytes[2] = static_cast<uint8_t>(static_cast<int8_t>(sint_clamp(b, -128, 127)));
        out_bytes[3] = static_cast<uint8_t>(static_cast<int8_t>(sint_clamp(a, -128, 127)));
        out_bpe = 4u;
        return true;
    case 80u: /* BGRA8Unorm */
        out_bytes[0] = unorm8(b);
        out_bytes[1] = unorm8(g);
        out_bytes[2] = unorm8(r);
        out_bytes[3] = unorm8(a);
        out_bpe = 4u;
        return true;
    case 81u: /* BGRA8Unorm_sRGB */
        out_bytes[0] = linear_to_srgb8(b);
        out_bytes[1] = linear_to_srgb8(g);
        out_bytes[2] = linear_to_srgb8(r);
        out_bytes[3] = unorm8(a);
        out_bpe = 4u;
        return true;
    case 90u: { /* RGB10A2Unorm */
        const uint32_t p = unorm10(r) | (unorm10(g) << 10) | (unorm10(b) << 20) | (unorm2(a) << 30);
        return write_u32(&p, 1u);
    }
    case 91u: { /* RGB10A2Uint */
        const uint32_t p = uint_clamp(r, 1023u) | (uint_clamp(g, 1023u) << 10) |
                           (uint_clamp(b, 1023u) << 20) | (uint_clamp(a, 3u) << 30);
        return write_u32(&p, 1u);
    }
    case 92u: { /* RG11B10Float */
        const uint32_t p = float_to_uf_bits(r, 6u) |
                           (float_to_uf_bits(g, 6u) << 11) |
                           (float_to_uf_bits(b, 5u) << 22);
        return write_u32(&p, 1u);
    }
    case 93u: { /* RGB9E5Float */
        const uint32_t p = encode_rgb9e5_bits(r, g, b);
        return write_u32(&p, 1u);
    }
    case 94u: { /* BGR10A2Unorm */
        const uint32_t p = unorm10(b) | (unorm10(g) << 10) | (unorm10(r) << 20) | (unorm2(a) << 30);
        return write_u32(&p, 1u);
    }

    /* 64-bit */
    case 103u: { const uint32_t v[2] = {uint_clamp(r, UINT32_MAX), uint_clamp(g, UINT32_MAX)}; return write_u32(v, 2u); } /* RG32Uint */
    case 104u: { const int32_t v[2] = {sint_clamp(r, INT32_MIN, INT32_MAX), sint_clamp(g, INT32_MIN, INT32_MAX)}; return write_i32(v, 2u); } /* RG32Sint */
    case 105u: { const float v[2] = {static_cast<float>(r), static_cast<float>(g)}; return write_f32(v, 2u); } /* RG32Float */
    case 110u: { const uint16_t v[4] = {unorm16(r), unorm16(g), unorm16(b), unorm16(a)}; return write_u16(v, 4u); } /* RGBA16Unorm */
    case 112u: { const uint16_t v[4] = {snorm16(r), snorm16(g), snorm16(b), snorm16(a)}; return write_u16(v, 4u); } /* RGBA16Snorm */
    case 113u: {
        const uint16_t v[4] = {
            static_cast<uint16_t>(uint_clamp(r, 65535u)), static_cast<uint16_t>(uint_clamp(g, 65535u)),
            static_cast<uint16_t>(uint_clamp(b, 65535u)), static_cast<uint16_t>(uint_clamp(a, 65535u)),
        };
        return write_u16(v, 4u); /* RGBA16Uint */
    }
    case 114u: {
        const uint16_t v[4] = {
            static_cast<uint16_t>(static_cast<int16_t>(sint_clamp(r, -32768, 32767))),
            static_cast<uint16_t>(static_cast<int16_t>(sint_clamp(g, -32768, 32767))),
            static_cast<uint16_t>(static_cast<int16_t>(sint_clamp(b, -32768, 32767))),
            static_cast<uint16_t>(static_cast<int16_t>(sint_clamp(a, -32768, 32767))),
        };
        return write_u16(v, 4u); /* RGBA16Sint */
    }
    case 115u: { /* RGBA16Float */
        const uint16_t h[4] = {
            float_to_half_bits(static_cast<float>(r)),
            float_to_half_bits(static_cast<float>(g)),
            float_to_half_bits(static_cast<float>(b)),
            float_to_half_bits(static_cast<float>(a)),
        };
        return write_u16(h, 4u);
    }

    /* 128-bit */
    case 123u: { const uint32_t v[4] = {uint_clamp(r, UINT32_MAX), uint_clamp(g, UINT32_MAX), uint_clamp(b, UINT32_MAX), uint_clamp(a, UINT32_MAX)}; return write_u32(v, 4u); } /* RGBA32Uint */
    case 124u: { const int32_t v[4] = {sint_clamp(r, INT32_MIN, INT32_MAX), sint_clamp(g, INT32_MIN, INT32_MAX), sint_clamp(b, INT32_MIN, INT32_MAX), sint_clamp(a, INT32_MIN, INT32_MAX)}; return write_i32(v, 4u); } /* RGBA32Sint */
    case 125u: { /* RGBA32Float */
        const float f[4] = {
            static_cast<float>(r), static_cast<float>(g),
            static_cast<float>(b), static_cast<float>(a),
        };
        return write_f32(f, 4u);
    }
    case 552u: /* BGRA10_XR */
    case 553u: /* BGRA10_XR_sRGB */
    case 554u: /* BGR10_XR */
    case 555u: { /* BGR10_XR_sRGB */
        const bool is_srgb = xr10::is_xr10_srgb_format(mtl_pixel_format);
        const bool has_alpha = xr10::is_xr10_has_alpha(mtl_pixel_format);
        const double rc = xr10::xr10_clamp_linear_channel(r, is_srgb);
        const double gc = xr10::xr10_clamp_linear_channel(g, is_srgb);
        const double bc = xr10::xr10_clamp_linear_channel(b, is_srgb);
        const double ac = has_alpha
            ? (std::isnan(a) ? 0.0 : std::clamp(a, 0.0, 1.0))
            : 1.0;
        const uint16_t h[4] = {
            xr10::float_to_fp16_bits(static_cast<float>(rc)),
            xr10::float_to_fp16_bits(static_cast<float>(gc)),
            xr10::float_to_fp16_bits(static_cast<float>(bc)),
            xr10::float_to_fp16_bits(static_cast<float>(ac)),
        };
        return write_u16(h, 4u);
    }
    default:
        /* Compressed (BC1-7), depth/stencil, invalid, and unknown formats fail closed. */
        return false;
    }
}

bool clear_color_shader_words(uint32_t mtl_pixel_format, double r, double g, double b, double a, uint32_t out[4]) {
    const MtlFormatTraits *t = lookup_mtl_format_traits(mtl_pixel_format);
    if (xr10::is_xr10_mtl_format(mtl_pixel_format)) {
        const bool is_srgb = xr10::is_xr10_srgb_format(mtl_pixel_format);
        const bool has_alpha = xr10::is_xr10_has_alpha(mtl_pixel_format);
        const float v[4] = {
            static_cast<float>(xr10::xr10_clamp_linear_channel(r, is_srgb)),
            static_cast<float>(xr10::xr10_clamp_linear_channel(g, is_srgb)),
            static_cast<float>(xr10::xr10_clamp_linear_channel(b, is_srgb)),
            has_alpha ? static_cast<float>(std::isnan(a) ? 0.0 : std::clamp(a, 0.0, 1.0)) : 1.0f,
        };
        std::memcpy(out, v, sizeof(v));
        return true;
    }
    if (!t || !t->is_integer) {
        const float v[4] = {static_cast<float>(r), static_cast<float>(g), static_cast<float>(b), static_cast<float>(a)};
        std::memcpy(out, v, sizeof(v));
        return true;
    }
    uint8_t px[16] = {};
    uint32_t bpe = 0u;
    if (!encode_clear_color_pixel(mtl_pixel_format, r, g, b, a, px, bpe) || !t->channels) return false;
    std::memset(out, 0, 4u * sizeof(uint32_t));
    if (mtl_pixel_format == 91u) { /* RGB10A2Uint */
        uint32_t v = 0u;
        std::memcpy(&v, px, 4u);
        for (uint32_t c = 0u; c < 4u; ++c) out[c] = (v >> (c * 10u)) & (c == 3u ? 3u : 1023u);
        return true;
    }
    const uint32_t bytes = bpe / t->channels;
    const bool is_signed = mtl_pixel_format % 10u == 4u; /* 14, 24, ... 124; the Uint twins end in 3 */
    for (uint32_t c = 0u; c < t->channels && c < 4u; ++c) {
        std::memcpy(&out[c], px + c * bytes, bytes);
        const uint32_t shift = 32u - bytes * 8u;
        if (is_signed && shift) out[c] = static_cast<uint32_t>(static_cast<int32_t>(out[c] << shift) >> shift);
    }
    return true;
}

bool clear_linear_surface_cpu(void *tex_base,
                              const LinearMipLevelLayout &mip,
                              uint32_t slice_index,
                              uint64_t slice_stride_bytes,
                              const uint8_t *pixel_bytes,
                              uint32_t bpe) {
    if (!tex_base || !pixel_bytes || bpe == 0u || bpe > 16u) {
        return false;
    }
    auto *base = static_cast<uint8_t *>(tex_base) +
                 static_cast<uint64_t>(slice_index) * slice_stride_bytes + mip.byte_offset;
    for (uint32_t y = 0u; y < mip.height; ++y) {
        uint8_t *row = base + static_cast<uint64_t>(y) * mip.pitch_bytes;
        for (uint32_t x = 0u; x < mip.width; ++x) {
            std::memcpy(row + static_cast<uint64_t>(x) * bpe, pixel_bytes, bpe);
        }
    }
    return true;
}

void encode_gfx12_stage_rsrc(const Gfx12StageRsrcInput &in, Gfx12StageRsrcRegs &out) {
    out = {};
    const bool wave32 = (in.wave_size == 32u);
    const uint32_t vgpr_gran = wave32 ? 8u : 4u;
    const uint32_t vgprs_aligned = std::max<uint32_t>(
        vgpr_gran, ((in.num_vgprs + vgpr_gran - 1u) / vgpr_gran) * vgpr_gran);
    const uint32_t vgprs_field = (vgprs_aligned / vgpr_gran) - 1u;

    /* Exact GFX12 silicon fields verified against Mesa gfx12.json:
     *   RSRC1_{GS,PS}: [5:0]=VGPRS, [19:12]=FLOAT_MODE, [26]=FWD_PROGRESS
     *                  (bit 23 is DISABLE_PERF, NOT MEM_ORDERED on GFX12!).
     *   RSRC1_GS: [30:29]=GS_VGPR_COMP_CNT, [27]=WGP_MODE (must be 0 on GFX12 NGG).
     *   RSRC1_PS: [27]=LOAD_PROVOKING_VTX.
     *   RSRC2_GS: [0]=SCRATCH_EN, [5:1]=USER_SGPR, [17:16]=ES_VGPR_COMP_CNT,
     *             [26:19]=LDS_SIZE (512B gran on GFX12), [27]=USER_SGPR_MSB.
     *   RSRC2_PS: [0]=SCRATCH_EN, [5:1]=USER_SGPR, [27]=USER_SGPR_MSB.
     */
    out.rsrc1 = (vgprs_field & 0x3Fu) |
                ((in.float_mode & 0xFFu) << 12u) |
                (1u << 26u); /* FWD_PROGRESS */
    const uint32_t user_sgpr_lo = in.num_user_sgprs & 0x1Fu;
    const uint32_t user_sgpr_msb = (in.num_user_sgprs >> 5u) & 0x1u;
    if (in.is_pixel_shader) {
        if (in.load_provoking_vtx) {
            out.rsrc1 |= (1u << 27u); /* LOAD_PROVOKING_VTX */
        }
        out.rsrc2 = (in.scratch_bytes_per_wave > 0u ? 1u : 0u) |
                    (user_sgpr_lo << 1u) |
                    (user_sgpr_msb << 27u);
        out.rsrc3 = 0u; /* Preserve CU_EN from preamble unless overridden */
        out.rsrc4 = (1u << 10u) | 0x3FFu; /* LDS_GROUP_SIZE=1, WAVE_LIMIT=0x3FF */
    } else {
        out.rsrc1 |= ((in.gs_vgpr_comp_cnt & 0x3u) << 29u);
        const uint32_t lds_blocks = (in.lds_bytes + 511u) / 512u;
        out.rsrc2 = (in.scratch_bytes_per_wave > 0u ? 1u : 0u) |
                    (user_sgpr_lo << 1u) |
                    ((in.es_vgpr_comp_cnt & 0x3u) << 16u) |
                    ((lds_blocks & 0xFFu) << 19u) |
                    (user_sgpr_msb << 27u);
        out.rsrc3 = 0u;
        out.rsrc4 = (in.has_attr_ring ? (127u << 16u) : 0u) | (1u << 11u) | 0x3FFu;
    }
}

MtlStatus validate_render_pass_targets(const RenderPassTargetCheck &in,
                                       uint32_t &out_width,
                                       uint32_t &out_height,
                                       uint32_t &out_samples,
                                       std::string &out_error) {
    out_width = 0u;
    out_height = 0u;
    out_samples = 1u;
    if (in.color_count > kGfx12MaxColorTargets) {
        out_error = "render pass exceeds 8 color attachments";
        return MtlStatus::InvalidArgument;
    }
    bool have_dims = false;
    auto check_dim = [&](uint32_t w, uint32_t h, uint32_t s) -> bool {
        if (w == 0u || h == 0u || !is_valid_sample_count(s)) {
            out_error = "render pass attachment has invalid dimensions or sample count";
            return false;
        }
        if (!have_dims) {
            out_width = w;
            out_height = h;
            out_samples = s;
            have_dims = true;
        } else if (s != out_samples) {
            out_error = "render pass attachments have mismatched sample counts";
            return false;
        }
        /* The pass covers the part all attachments have. */
        out_width = std::min(out_width, w);
        out_height = std::min(out_height, h);
        return true;
    };

    for (uint32_t i = 0u; i < in.color_count; ++i) {
        if (!in.color_enabled[i]) continue;
        if (in.color_load_action[i] > 2ull) {
            out_error = "invalid color attachment loadAction";
            return MtlStatus::InvalidArgument;
        }
        if (in.color_store_action[i] > 5ull) {
            out_error = "invalid color attachment storeAction";
            return MtlStatus::InvalidArgument;
        }
        if (!check_dim(in.color_w[i], in.color_h[i], in.color_samples[i])) {
            return MtlStatus::InvalidArgument;
        }
    }
    if (in.has_depth) {
        if (!check_dim(in.depth_w, in.depth_h, in.depth_samples)) {
            return MtlStatus::InvalidArgument;
        }
    }
    if (!have_dims) {
        /* Without attachments the descriptor gives the area, for shaders that only write memory. */
        out_samples = std::max(in.default_samples, 1u);
        if (in.area_w == 0u || in.area_h == 0u || in.area_w > kGfx12MaxRenderArea ||
            in.area_h > kGfx12MaxRenderArea || !is_valid_sample_count(out_samples)) {
            out_error = "render pass without attachments needs a valid renderTargetWidth, renderTargetHeight "
                        "and defaultRasterSampleCount";
            return MtlStatus::InvalidArgument;
        }
        out_width = in.area_w;
        out_height = in.area_h;
        return MtlStatus::Ok;
    }
    if (in.area_w > out_width || in.area_h > out_height) {
        out_error = "renderTargetWidth or renderTargetHeight exceeds an attachment";
        return MtlStatus::InvalidArgument;
    }
    out_width = in.area_w ? in.area_w : out_width;
    out_height = in.area_h ? in.area_h : out_height;
    return MtlStatus::Ok;
}

MtlStatus validate_draw_auto(uint64_t prim_type,
                             uint64_t vertex_start,
                             uint64_t vertex_count,
                             uint64_t instance_count,
                             uint64_t base_instance,
                             uint32_t &out_prim_gfx12,
                             std::string &out_error) {
    uint32_t vpp = 1u;
    if (!mtl_primitive_type_to_gfx12(prim_type, out_prim_gfx12, vpp)) {
        out_error = "unsupported MTLPrimitiveType";
        return MtlStatus::Unsupported;
    }
    if (vertex_start > UINT32_MAX || vertex_count > UINT32_MAX ||
        instance_count > UINT32_MAX || base_instance > UINT32_MAX) {
        out_error = "draw parameter overflows 32-bit hardware packet field";
        return MtlStatus::OutOfBounds;
    }
    return MtlStatus::Ok;
}

MtlStatus validate_draw_indexed(uint64_t prim_type,
                                uint64_t index_count,
                                uint64_t index_type,
                                uint64_t index_buf_va,
                                uint64_t index_buf_len,
                                uint64_t index_buf_offset,
                                uint64_t instance_count,
                                uint32_t &out_prim_gfx12,
                                uint32_t &out_idx_type_gfx12,
                                uint64_t &out_eff_index_va,
                                uint32_t &out_max_indices,
                                std::string &out_error) {
    uint32_t vpp = 1u;
    if (!mtl_primitive_type_to_gfx12(prim_type, out_prim_gfx12, vpp)) {
        out_error = "unsupported MTLPrimitiveType";
        return MtlStatus::Unsupported;
    }
    uint32_t bpi = 0u;
    if (!mtl_index_type_to_gfx12(index_type, out_idx_type_gfx12, bpi)) {
        out_error = "unsupported MTLIndexType";
        return MtlStatus::Unsupported;
    }
    if ((index_buf_offset % bpi) != 0ull) {
        out_error = "indexBufferOffset must be aligned to index element size";
        return MtlStatus::InvalidArgument;
    }
    uint64_t req_bytes = 0ull;
    if (!mul_u64_checked(index_count, bpi, req_bytes)) {
        out_error = "index buffer byte range overflow";
        return MtlStatus::OutOfBounds;
    }
    if (index_buf_va == 0ull || index_buf_offset > index_buf_len ||
        req_bytes > index_buf_len - index_buf_offset) {
        out_error = "indexed draw exceeds indexBuffer bounds";
        return MtlStatus::OutOfBounds;
    }
    if (!gm_native_blit_va_range_valid(index_buf_va, index_buf_offset,
                                       std::max<uint64_t>(req_bytes, bpi), &out_eff_index_va)) {
        out_error = "indexBuffer VA + offset overflows or is not canonical 48-bit";
        return MtlStatus::OutOfBounds;
    }
    if (index_count > UINT32_MAX || instance_count > UINT32_MAX) {
        out_error = "indexed draw parameter overflows 32-bit hardware packet field";
        return MtlStatus::OutOfBounds;
    }
    const uint64_t avail_indices = (index_buf_len - index_buf_offset) / bpi;
    out_max_indices = static_cast<uint32_t>(std::min<uint64_t>(avail_indices, UINT32_MAX));
    return MtlStatus::Ok;
}

MtlStatus validate_draw_indirect(uint64_t prim_type,
                                 uint64_t indirect_buf_va,
                                 uint64_t indirect_buf_len,
                                 uint64_t indirect_buf_offset,
                                 uint32_t &out_prim_gfx12,
                                 uint64_t &out_eff_indirect_va,
                                 std::string &out_error) {
    out_eff_indirect_va = 0ull;
    uint32_t vpp = 1u;
    if (!mtl_primitive_type_to_gfx12(prim_type, out_prim_gfx12, vpp)) {
        out_error = "unsupported MTLPrimitiveType";
        return MtlStatus::Unsupported;
    }
    if ((indirect_buf_offset & 3ull) != 0ull) {
        out_error = "indirectBufferOffset must be 4-byte aligned";
        return MtlStatus::InvalidArgument;
    }
    if (indirect_buf_va == 0ull || indirect_buf_offset > indirect_buf_len ||
        kMtlDrawPrimitivesIndirectArgsBytes > indirect_buf_len - indirect_buf_offset) {
        out_error = "indirect draw exceeds indirectBuffer bounds (requires 16 bytes)";
        return MtlStatus::OutOfBounds;
    }
    if (!gm_native_blit_va_range_valid(indirect_buf_va, indirect_buf_offset,
                                       kMtlDrawPrimitivesIndirectArgsBytes,
                                       &out_eff_indirect_va) ||
        (out_eff_indirect_va & 3ull) != 0ull) {
        out_error = "indirectBuffer VA + offset overflows, is misaligned, or is not canonical 48-bit";
        return MtlStatus::OutOfBounds;
    }
    return MtlStatus::Ok;
}

MtlStatus validate_draw_indexed_indirect(uint64_t prim_type,
                                         uint64_t index_type,
                                         uint64_t index_buf_va,
                                         uint64_t index_buf_len,
                                         uint64_t index_buf_offset,
                                         uint64_t indirect_buf_va,
                                         uint64_t indirect_buf_len,
                                         uint64_t indirect_buf_offset,
                                         uint32_t &out_prim_gfx12,
                                         uint32_t &out_idx_type_gfx12,
                                         uint64_t &out_eff_index_va,
                                         uint32_t &out_max_indices,
                                         uint64_t &out_eff_indirect_va,
                                         std::string &out_error) {
    out_eff_index_va = 0ull;
    out_max_indices = 0u;
    out_eff_indirect_va = 0ull;
    uint32_t vpp = 1u;
    if (!mtl_primitive_type_to_gfx12(prim_type, out_prim_gfx12, vpp)) {
        out_error = "unsupported MTLPrimitiveType";
        return MtlStatus::Unsupported;
    }
    uint32_t bpi = 0u;
    if (!mtl_index_type_to_gfx12(index_type, out_idx_type_gfx12, bpi)) {
        out_error = "unsupported MTLIndexType";
        return MtlStatus::Unsupported;
    }
    if ((index_buf_offset % bpi) != 0ull) {
        out_error = "indexBufferOffset must be aligned to index element size";
        return MtlStatus::InvalidArgument;
    }
    if (index_buf_va == 0ull || index_buf_offset > index_buf_len ||
        index_buf_len - index_buf_offset < bpi) {
        out_error = "indexed indirect draw exceeds indexBuffer bounds";
        return MtlStatus::OutOfBounds;
    }
    const uint64_t avail_bytes = index_buf_len - index_buf_offset;
    if (!gm_native_blit_va_range_valid(index_buf_va, index_buf_offset, avail_bytes,
                                       &out_eff_index_va) ||
        (out_eff_index_va & (static_cast<uint64_t>(bpi) - 1ull)) != 0ull) {
        out_error = "indexBuffer VA + offset overflows, is misaligned, or is not canonical 48-bit";
        return MtlStatus::OutOfBounds;
    }
    if ((indirect_buf_offset & 3ull) != 0ull) {
        out_error = "indirectBufferOffset must be 4-byte aligned";
        return MtlStatus::InvalidArgument;
    }
    if (indirect_buf_va == 0ull || indirect_buf_offset > indirect_buf_len ||
        kMtlDrawIndexedPrimitivesIndirectArgsBytes > indirect_buf_len - indirect_buf_offset) {
        out_error = "indexed indirect draw exceeds indirectBuffer bounds (requires 20 bytes)";
        return MtlStatus::OutOfBounds;
    }
    if (!gm_native_blit_va_range_valid(indirect_buf_va, indirect_buf_offset,
                                       kMtlDrawIndexedPrimitivesIndirectArgsBytes,
                                       &out_eff_indirect_va) ||
        (out_eff_indirect_va & 3ull) != 0ull) {
        out_error = "indirectBuffer VA + offset overflows, is misaligned, or is not canonical 48-bit";
        return MtlStatus::OutOfBounds;
    }
    const uint64_t avail_indices = avail_bytes / bpi;
    out_max_indices = static_cast<uint32_t>(std::min<uint64_t>(avail_indices, UINT32_MAX));
    return MtlStatus::Ok;
}

MtlStatus validate_visibility_result_mode(uint64_t mode,
                                          uint64_t offset,
                                          bool has_vis_buf,
                                          uint64_t vis_buf_len,
                                          std::string &out_error) {
    if (mode == 0ull /* MTLVisibilityResultModeDisabled */) {
        return MtlStatus::Ok;
    }
    if (mode != 1ull /* Boolean */ && mode != 2ull /* Counting */) {
        out_error = "invalid MTLVisibilityResultMode";
        return MtlStatus::InvalidArgument;
    }
    if (!has_vis_buf) {
        out_error = "visibilityResultMode enabled without a render pass visibilityResultBuffer";
        return MtlStatus::InvalidArgument;
    }
    if ((offset & 7ull) != 0ull) {
        out_error = "visibility result offset must be 8-byte aligned";
        return MtlStatus::InvalidArgument;
    }
    if (offset > vis_buf_len || (vis_buf_len - offset) < 8ull) {
        out_error = "visibility result offset exceeds visibilityResultBuffer bounds";
        return MtlStatus::OutOfBounds;
    }
    return MtlStatus::Ok;
}

bool plan_occlusion_resolve_batches(const std::vector<OcclusionQueryRecord> &queries,
                                    uint32_t rb_count,
                                    std::vector<OcclusionResolveBatch> &out_batches,
                                    std::string &out_error) {
    out_batches.clear();
    if (rb_count == 0u || rb_count > 32u) {
        out_error = "occlusion resolve rb_count must be in [1, 32]";
        return false;
    }
    if (queries.empty()) {
        return true;
    }
    const uint64_t qwords_per_query = static_cast<uint64_t>(rb_count) * 2ull;
    for (size_t i = 0; i < queries.size(); ++i) {
        const auto &q = queries[i];
        if ((q.dst_offset_bytes & 7ull) != 0ull) {
            out_error = "occlusion query destination offset must be 8-byte aligned";
            return false;
        }
        const uint64_t dst_qw = q.dst_offset_bytes >> 3u;
        if (dst_qw > UINT32_MAX) {
            out_error = "occlusion query destination qword overflows 32-bit UBO field";
            return false;
        }
        const uint64_t src_qw = static_cast<uint64_t>(q.src_query_index) * qwords_per_query;
        if (src_qw > UINT32_MAX) {
            out_error = "occlusion query source qword overflows 32-bit UBO field";
            return false;
        }
        if (!out_batches.empty()) {
            auto &cur = out_batches.back();
            const uint64_t exp_dst = static_cast<uint64_t>(cur.dst_base_qword) + cur.query_count;
            const uint64_t exp_src = static_cast<uint64_t>(cur.src_base_qword) +
                                     static_cast<uint64_t>(cur.query_count) * qwords_per_query;
            if (cur.boolean_mode == q.boolean_mode &&
                dst_qw == exp_dst && src_qw == exp_src &&
                cur.query_count < UINT32_MAX) {
                cur.query_count++;
                continue;
            }
        }
        OcclusionResolveBatch b;
        b.boolean_mode = q.boolean_mode;
        b.query_count = 1u;
        b.dst_base_qword = static_cast<uint32_t>(dst_qw);
        b.src_base_qword = static_cast<uint32_t>(src_qw);
        out_batches.push_back(b);
    }
    return true;
}

MtlStatus validate_buf_tex_copy(bool buf_to_tex,
                                uint64_t buf_len,
                                uint64_t buf_offset,
                                uint64_t bytes_per_row,
                                uint64_t bytes_per_image,
                                const ValidatedTexDesc &tex,
                                uint64_t slice,
                                uint64_t mip_level,
                                uint64_t origin_x,
                                uint64_t origin_y,
                                uint64_t origin_z,
                                uint64_t width,
                                uint64_t height,
                                uint64_t depth,
                                BufTexCopyValidation &out,
                                std::string &out_error) {
    (void)buf_to_tex;
    out = {};
    if (width == 0ull || height == 0ull || depth == 0ull) {
        out.is_noop = true;
        return MtlStatus::Ok;
    }
    TexRegionInput reg;
    reg.origin_x = origin_x;
    reg.origin_y = origin_y;
    reg.origin_z = origin_z;
    reg.width = width;
    reg.height = height;
    reg.depth = depth;
    reg.mip_level = mip_level;
    reg.slice = slice;
    reg.bytes_per_row = bytes_per_row;
    reg.bytes_per_image = bytes_per_image;
    ValidatedTexRegion vr;
    const MtlStatus st = validate_texture_region(tex, reg, false, vr, out_error);
    if (st != MtlStatus::Ok) {
        return st;
    }
    if (buf_offset > buf_len || vr.min_caller_bytes > buf_len - buf_offset) {
        out_error = "buffer<->texture copy exceeds buffer bounds";
        return MtlStatus::OutOfBounds;
    }
    out.buf_start_offset = buf_offset;
    out.row_bytes = vr.row_copy_bytes;
    out.row_count = vr.row_count;
    out.buf_row_stride = vr.src_row_stride;
    out.buf_img_stride = vr.src_image_stride;
    out.min_buf_bytes = vr.min_caller_bytes;
    return MtlStatus::Ok;
}

MtlStatus validate_tex_tex_copy(const ValidatedTexDesc &src,
                                uint64_t src_slice, uint64_t src_level,
                                uint64_t src_ox, uint64_t src_oy, uint64_t src_oz,
                                const ValidatedTexDesc &dst,
                                uint64_t dst_slice, uint64_t dst_level,
                                uint64_t dst_ox, uint64_t dst_oy, uint64_t dst_oz,
                                uint64_t width, uint64_t height, uint64_t depth,
                                bool &out_is_noop,
                                std::string &out_error) {
    out_is_noop = false;
    if (width == 0ull || height == 0ull || depth == 0ull) {
        out_is_noop = true;
        return MtlStatus::Ok;
    }
    const bool block_compatible = gm::native::copy::block_compatible_formats(
        src.is_compressed, src.bpe, src.blk_w, src.blk_h,
        dst.is_compressed, dst.bpe, dst.blk_w, dst.blk_h);
    if ((src.bpe != dst.bpe || src.blk_w != dst.blk_w || src.blk_h != dst.blk_h) &&
        !block_compatible) {
        out_error = "texture-to-texture copy requires matching texel/block byte size";
        return MtlStatus::InvalidArgument;
    }
    if (src.sample_count != dst.sample_count) {
        out_error = "texture-to-texture copy requires equal sample counts";
        return MtlStatus::InvalidArgument;
    }
    if (src_level >= src.mipmap_levels || dst_level >= dst.mipmap_levels ||
        src_slice >= src.effective_slices || dst_slice >= dst.effective_slices) {
        out_error = "texture-to-texture copy mip or slice out of bounds";
        return MtlStatus::OutOfBounds;
    }
    if (block_compatible &&
        (!gm::native::copy::block_copy_origin_aligned(static_cast<uint32_t>(src_ox), static_cast<uint32_t>(src_oy),
                                                      src.is_compressed, src.blk_w, src.blk_h) ||
         !gm::native::copy::block_copy_origin_aligned(static_cast<uint32_t>(dst_ox), static_cast<uint32_t>(dst_oy),
                                                      dst.is_compressed, dst.blk_w, dst.blk_h))) {
        out_error = "compressed texture copy origin must be block-aligned";
        return MtlStatus::InvalidArgument;
    }
    const uint32_t sw = mip_dim(src.width, static_cast<uint32_t>(src_level));
    const uint32_t sh = mip_dim(src.height, static_cast<uint32_t>(src_level));
    const uint32_t sd = mip_dim(src.depth, static_cast<uint32_t>(src_level));
    const uint32_t dw = mip_dim(dst.width, static_cast<uint32_t>(dst_level));
    const uint32_t dh = mip_dim(dst.height, static_cast<uint32_t>(dst_level));
    const uint32_t dd = mip_dim(dst.depth, static_cast<uint32_t>(dst_level));

    if (src_ox > sw || width > sw - src_ox || src_oy > sh || height > sh - src_oy ||
        src_oz > sd || depth > sd - src_oz ||
        dst_ox > dw || width > dw - dst_ox || dst_oy > dh || height > dh - dst_oy ||
        dst_oz > dd || depth > dd - dst_oz) {
        out_error = "texture-to-texture copy region exceeds mip bounds";
        return MtlStatus::OutOfBounds;
    }
    return MtlStatus::Ok;
}

uint32_t native_vertex_amp_max_count(const char *env_override) {
    if (env_override) {
        if (env_override[0] == '0' && env_override[1] == '\0') {
            return 1u;
        }
        return kMaxVertexAmpCount;
    }
    static const uint32_t cached = []() -> uint32_t {
        const char *val = std::getenv("GARNET_NATIVE_VERTEX_AMP");
        return (val && val[0] == '0' && val[1] == '\0') ? 1u : kMaxVertexAmpCount;
    }();
    return cached;
}

bool validate_vertex_amplification(uint64_t count,
                                   uint32_t max_pso_count,
                                   const VertexAmpViewMapping *view_mappings,
                                   uint32_t num_viewports,
                                   uint32_t max_rt_slices,
                                   std::string &out_error) {
    if (max_pso_count == 0u || max_pso_count > kMaxVertexAmpCount) {
        out_error = "maxVertexAmplificationCount exceeds supported limit";
        return false;
    }
    if (count == 0ull || count > max_pso_count) {
        out_error = "vertex amplification count must be in [1..pipeline.maxVertexAmplificationCount]";
        return false;
    }
    if (view_mappings) {
        for (uint64_t i = 0ull; i < count; ++i) {
            const uint32_t vp_off = view_mappings[i].viewport_array_index_offset;
            const uint32_t rt_off = view_mappings[i].render_target_array_index_offset;
            if (num_viewports == 0u || vp_off >= num_viewports || vp_off >= kMaxRenderViewports) {
                out_error = "vertex amplification viewportArrayIndexOffset out of bounds";
                return false;
            }
            if (max_rt_slices == 0u || rt_off >= max_rt_slices) {
                out_error = "vertex amplification renderTargetArrayIndexOffset out of bounds";
                return false;
            }
        }
    }
    return true;
}

} // namespace gm::native::mtl
