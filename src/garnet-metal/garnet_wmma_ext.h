/*
 * garnet_wmma_ext.h - Portable Metal Shading Language (MSL) helper header for
 * dense FP8 (E4M3 / E5M2) matrix multiplication on RDNA 4 (GFX12).
 *
 * Uses only standard MTLBuffer bindings and a complete pure-MSL scalar fallback
 * body so Apple MTLCompiler and AIR validation succeed unmodified. On GFX12
 * with RDNA4X_V4_FEAT_SHADER_FLOAT8 (bit 33), libgarnet_m2vrt recognizes the
 * entry signatures below and emits native Tier::BDirect FP8 cooperative-matrix
 * WMMA SPIR-V; without that capability bit, execution falls back safely to the
 * portable scalar implementation.
 */
#ifndef GARNET_WMMA_EXT_H
#define GARNET_WMMA_EXT_H

#ifndef __METAL_VERSION__
#include <stdint.h>
#endif

/* Parameter block bound at buffer(3) for garnet_fp8_gemm_{e4m3,e5m2}[_{nn,nt,tn,tt}]. */
typedef struct GarnetFp8GemmParams {
    uint32_t m;
    uint32_t n;
    uint32_t k;
    uint32_t lda;
    uint32_t ldb;
    uint32_t ldc;
    uint32_t flags; /* bit0 = transA, bit1 = transB, bit2 = accum (C += A*B) */
} GarnetFp8GemmParams;

#define GARNET_FP8_FLAG_TRANS_A (1u << 0)
#define GARNET_FP8_FLAG_TRANS_B (1u << 1)
#define GARNET_FP8_FLAG_ACCUM   (1u << 2)

#if defined(__METAL_VERSION__)
#include <metal_stdlib>
using namespace metal;

inline float garnet_fp8_e4m3_to_f32(uint8_t bits) {
    uint32_t sign = (uint32_t)(bits >> 7) << 31;
    uint32_t exp  = (bits >> 3) & 0xFu;
    uint32_t mant = bits & 0x7u;
    if (exp == 0u) {
        if (mant == 0u) return as_type<float>(sign);
        float v = (float)mant * (1.0f / 512.0f);
        return (sign != 0u) ? -v : v;
    }
    if (exp == 15u && mant == 7u) return NAN;
    uint32_t f32_exp  = (exp + (127u - 7u)) << 23;
    uint32_t f32_mant = mant << 20;
    return as_type<float>(sign | f32_exp | f32_mant);
}

inline float garnet_fp8_e5m2_to_f32(uint8_t bits) {
    uint32_t sign = (uint32_t)(bits >> 7) << 31;
    uint32_t exp  = (bits >> 2) & 0x1Fu;
    uint32_t mant = bits & 0x3u;
    if (exp == 0u) {
        if (mant == 0u) return as_type<float>(sign);
        float v = (float)mant * (1.0f / 65536.0f);
        return (sign != 0u) ? -v : v;
    }
    if (exp == 31u) {
        return as_type<float>(sign | 0x7F800000u | (mant << 21));
    }
    uint32_t f32_exp  = (exp + (127u - 15u)) << 23;
    uint32_t f32_mant = mant << 21;
    return as_type<float>(sign | f32_exp | f32_mant);
}

/* Portable scalar fallback bodies; libgarnet_m2vrt matches entry prefix
 * `garnet_fp8_gemm_e4m3` / `garnet_fp8_gemm_e5m2` (optional _nn/_nt/_tn/_tt)
 * and emits native GFX12 Tier::BDirect FP8 WMMA when FEAT_SHADER_FLOAT8 is set. */
inline void garnet_fp8_gemm_scalar_impl(
    device const uchar *A,
    device const uchar *B,
    device float *C,
    constant GarnetFp8GemmParams &p,
    uint2 gid,
    bool is_e5m2,
    bool trans_a,
    bool trans_b) {
    uint32_t col = gid.x;
    uint32_t row = gid.y;
    if (row >= p.m || col >= p.n) return;
    bool ta = trans_a || ((p.flags & GARNET_FP8_FLAG_TRANS_A) != 0u);
    bool tb = trans_b || ((p.flags & GARNET_FP8_FLAG_TRANS_B) != 0u);
    float acc = ((p.flags & GARNET_FP8_FLAG_ACCUM) != 0u) ? C[row * p.ldc + col] : 0.0f;
    for (uint32_t kk = 0u; kk < p.k; ++kk) {
        uint8_t av = ta ? A[kk * p.lda + row] : A[row * p.lda + kk];
        uint8_t bv = tb ? B[col * p.ldb + kk] : B[kk * p.ldb + col];
        float fa = is_e5m2 ? garnet_fp8_e5m2_to_f32(av) : garnet_fp8_e4m3_to_f32(av);
        float fb = is_e5m2 ? garnet_fp8_e5m2_to_f32(bv) : garnet_fp8_e4m3_to_f32(bv);
        acc = fma(fa, fb, acc);
    }
    C[row * p.ldc + col] = acc;
}

#define GARNET_DECLARE_FP8_GEMM_KERNEL(NAME, IS_E5M2, TA, TB) \
kernel void NAME(                                             \
    device const uchar *A           [[buffer(0)]],            \
    device const uchar *B           [[buffer(1)]],            \
    device float       *C           [[buffer(2)]],            \
    constant GarnetFp8GemmParams &p [[buffer(3)]],            \
    uint2 gid                       [[thread_position_in_grid]]) { \
    garnet_fp8_gemm_scalar_impl(A, B, C, p, gid, (IS_E5M2), (TA), (TB)); \
}

#endif /* __METAL_VERSION__ */

#endif /* GARNET_WMMA_EXT_H */
