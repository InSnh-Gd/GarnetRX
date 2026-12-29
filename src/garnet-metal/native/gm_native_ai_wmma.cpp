/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 */
#include "gm_native_ai_wmma.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string_view>
#include <unordered_set>

namespace gm::native {

namespace {

bool consume(std::string_view &text, std::string_view prefix) {
    if (text.substr(0, prefix.size()) != prefix)
        return false;
    text.remove_prefix(prefix.size());
    return true;
}

bool parse_u16_tag(const char **p, const char *tag, uint16_t min_v, uint16_t max_v, uint16_t &out) {
    const size_t tlen = std::strlen(tag);
    if (std::strncmp(*p, tag, tlen) != 0)
        return false;
    const char *s = *p + tlen;
    if (*s < '0' || *s > '9')
        return false;
    uint32_t v = 0u;
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + static_cast<uint32_t>(*s - '0');
        if (v > max_v)
            return false;
        ++s;
    }
    if (v < min_v)
        return false;
    *p = s;
    out = static_cast<uint16_t>(v);
    return true;
}

uint32_t dtype_input_bytes(NativeWmmaDtype dt) {
    switch (dt) {
    case NativeWmmaDtype::Int8:
    case NativeWmmaDtype::Uint8:
    case NativeWmmaDtype::Fp8E4m3:
    case NativeWmmaDtype::Fp8E5m2:
        return 1u;
    case NativeWmmaDtype::Fp16:
    case NativeWmmaDtype::Bf16:
        return 2u;
    case NativeWmmaDtype::Fp32:
        return 4u;
    default:
        return 0u;
    }
}

uint32_t dtype_output_bytes(NativeWmmaDtype dt, bool output_fp32) {
    if (output_fp32 || dt == NativeWmmaDtype::Int8 || dt == NativeWmmaDtype::Uint8 ||
        dt == NativeWmmaDtype::Fp32)
        return 4u;
    return (dt == NativeWmmaDtype::None) ? 0u : 2u;
}

bool mul_u64_checked(uint64_t a, uint64_t b, uint64_t &out) {
    if (a == 0ull || b == 0ull) {
        out = 0ull;
        return true;
    }
    if (a > std::numeric_limits<uint64_t>::max() / b)
        return false;
    out = a * b;
    return true;
}

bool add_u64_checked(uint64_t a, uint64_t b, uint64_t &out) {
    if (a > std::numeric_limits<uint64_t>::max() - b)
        return false;
    out = a + b;
    return true;
}

bool byte_ranges_overlap(uint64_t a_start,
                         uint64_t a_last,
                         uint64_t b_start,
                         uint64_t b_last) {
    return a_start <= b_last && b_start <= a_last;
}

bool validate_matrix_span(uint64_t va,
                          uint64_t off,
                          uint64_t len,
                          uint32_t elem_bytes,
                          uint64_t batch_cnt,
                          uint64_t batch_stride_el,
                          uint64_t mat_span_el,
                          uint64_t &out_eff_va,
                          uint64_t &out_last_va,
                          uint32_t &out_base_el) {
    if (va == 0ull || elem_bytes == 0u || va % elem_bytes || off % elem_bytes || off > len)
        return false;
    uint64_t batch_el = 0ull;
    if (batch_cnt > 1ull && !mul_u64_checked(batch_cnt - 1ull, batch_stride_el, batch_el))
        return false;
    uint64_t total_el = 0ull;
    if (!add_u64_checked(batch_el, mat_span_el, total_el))
        return false;
    // The shader scales element indices to byte offsets before extending to a GPU address.
    if (total_el == 0ull || total_el > std::numeric_limits<uint32_t>::max() / elem_bytes)
        return false;
    const uint64_t need_bytes = total_el * elem_bytes;
    if (need_bytes > len - off)
        return false;
    uint64_t eff_va = 0ull;
    if (!add_u64_checked(va, off, eff_va))
        return false;
    uint64_t last_va = 0ull;
    if (!add_u64_checked(eff_va, need_bytes - 1ull, last_va))
        return false;
    out_eff_va = eff_va;
    out_last_va = last_va;
    out_base_el = 0u;
    return true;
}

} // namespace

bool native_ai_wmma_enabled(bool is_windowserver, const char *env_val) {
    if (is_windowserver)
        return false; /* Permanently disabled in WindowServer */
    if (!env_val || !env_val[0])
        return true; /* Default ON */
    if (std::strcmp(env_val, "0") == 0 ||
        std::strcmp(env_val, "off") == 0 ||
        std::strcmp(env_val, "false") == 0 ||
        std::strcmp(env_val, "no") == 0) {
        return false;
    }
    return true;
}

bool native_ai_wmma_profile_supported(const gm_native_gpu_profile_t &profile,
                                      NativeWmmaDtype dtype) {
    /* All RDNA 4 (GFX1200 / GFX1201) SKUs support native Wave32 16x16x16 WMMA
     * across FP16, BF16, INT8, UINT8, FP8 E4M3, and FP8 E5M2. */
    if (!profile.is_gfx12 || profile.num_cu == 0u)
        return false;
    return dtype != NativeWmmaDtype::None;
}

bool native_ai_wmma_match_mlx(const std::string &func_name,
                              const NativeWmmaFcFlags &fc_flags,
                              const NativeAirBufferSlotSummary &slots,
                              NativeWmmaKernelMatch &out_match) {
    out_match = {};
    if (func_name.empty())
        return false;

    /* Reject fused epilogues or broadcast batching (must fall back to AIR->NIR->ACO). */
    if (fc_flags.has_explicit_fcs &&
        (fc_flags.has_batch || fc_flags.use_out_source || fc_flags.do_axpby)) {
        return false;
    }

    /* Exact MLX ABI v4 slot set: [[buffer(0)]] A, [[buffer(1)]] B, [[buffer(3)]] D, [[buffer(4)]] Params. */
    constexpr uint32_t kMlxExpectedSlotMask = (1u << 0u) | (1u << 1u) | (1u << 3u) | (1u << 4u);
    if (slots.buffer_slot_mask != kMlxExpectedSlotMask ||
        slots.texture_count != 0u || slots.sampler_count != 0u) {
        return false;
    }

    static constexpr const char kPrefix[] = "steel_gemm_fused_";
    if (func_name.rfind(kPrefix, 0) != 0)
        return false;

    const char *p = func_name.c_str() + std::strlen(kPrefix);
    bool trans_a = false, trans_b = false;
    if (std::strncmp(p, "nn_", 3) == 0) { trans_a = false; trans_b = false; }
    else if (std::strncmp(p, "nt_", 3) == 0) { trans_a = false; trans_b = true; }
    else if (std::strncmp(p, "tn_", 3) == 0) { trans_a = true; trans_b = false; }
    else if (std::strncmp(p, "tt_", 3) == 0) { trans_a = true; trans_b = true; }
    else return false;
    p += 3;

    NativeWmmaDtype dt = NativeWmmaDtype::None;
    if (std::strncmp(p, "float16_float16_", 16) == 0) {
        dt = NativeWmmaDtype::Fp16;
        p += 16;
    } else if (std::strncmp(p, "bfloat16_bfloat16_", 18) == 0) {
        dt = NativeWmmaDtype::Bf16;
        p += 18;
    } else {
        return false;
    }

    uint16_t bm = 0, bn = 0, bk = 0;
    if (!parse_u16_tag(&p, "bm", 16u, 256u, bm)) return false;
    if (!parse_u16_tag(&p, "_bn", 16u, 256u, bn)) return false;
    if (!parse_u16_tag(&p, "_bk", 8u, 128u, bk)) return false;
    if (*p) {
        uint16_t wm, wn;
        if (!parse_u16_tag(&p, "_wm", 1u, 16u, wm) || !parse_u16_tag(&p, "_wn", 1u, 16u, wn))
            return false;
    }
    // Newer MLX kernels can encode function constants in the symbol itself.
    std::string_view suffix = std::string_view(func_name).substr(p - func_name.c_str());
    if (!suffix.empty()) {
        if (!consume(suffix, "_has_batch_n_use_out_source_n_do_axpby_n"))
            return false;
        for (const char *axis : {"_align_M_", "_align_N_", "_align_K_"}) {
            if (!consume(suffix, axis) || !(consume(suffix, "t") || consume(suffix, "n")))
                return false;
        }
        if (!suffix.empty())
            return false;
    }

    out_match.eligible = true;
    out_match.is_mps = false;
    out_match.dtype = dt;
    out_match.trans_a = trans_a;
    out_match.trans_b = trans_b;
    out_match.bm = bm;
    out_match.bn = bn;
    out_match.bk = bk;
    return true;
}

bool native_ai_wmma_match_mps(const std::string &func_name,
                              const NativeAirBufferSlotSummary &slots,
                              NativeWmmaKernelMatch &out_match) {
    out_match = {};
    if (func_name.empty() || slots.texture_count != 0u || slots.sampler_count != 0u)
        return false;

    std::string_view name(func_name);
    if (!consume(name, "mps_conv2d_") && !consume(name, "MPSCNNConvolution_") &&
        !consume(name, "mps_gemm_") && !consume(name, "MPSMatrixMultiplication_"))
        return false;

    NativeWmmaDtype dt = NativeWmmaDtype::None;
    if (consume(name, "bf16") || consume(name, "bfloat16"))
        dt = NativeWmmaDtype::Bf16;
    else if (consume(name, "f16") || consume(name, "float16") || consume(name, "half"))
        dt = NativeWmmaDtype::Fp16;
    else
        return false;

    const bool has_bias = consume(name, "_bias");
    const bool apply_relu = consume(name, "_relu");
    const bool output_fp32 = consume(name, "_out_f32");
    if (!name.empty() || slots.buffer_slot_mask != (has_bias ? 0x1fu : 0x0fu))
        return false;

    out_match.eligible = true;
    out_match.is_mps = true;
    out_match.dtype = dt;
    out_match.has_bias = has_bias;
    out_match.apply_relu = apply_relu;
    out_match.output_fp32 = output_fp32;
    return true;
}

bool native_ai_wmma_match_mps_gemm(const std::string &func_name,
                                   const NativeAirBufferSlotSummary &slots,
                                   NativeWmmaKernelMatch &out_match) {
    out_match = {};
    constexpr uint32_t kMpsGemmReqMask = 0x1fu; /* slots 0..4 */
    if (func_name.empty() || slots.texture_count != 0u || slots.sampler_count != 0u ||
        (slots.buffer_slot_mask & kMpsGemmReqMask) != kMpsGemmReqMask) {
        return false;
    }

    std::string_view name(func_name);
    NativeWmmaDtype dt = NativeWmmaDtype::None;
    bool output_fp32 = false;
    if (consume(name, "f1632MatrixMultiply")) {
        dt = NativeWmmaDtype::Fp16;
        output_fp32 = true;
    } else if (consume(name, "f16MatrixMultiply")) {
        dt = NativeWmmaDtype::Fp16;
    } else if (consume(name, "bf16MatrixMultiply")) {
        dt = NativeWmmaDtype::Bf16;
    } else if (consume(name, "i8MatrixMultiply")) {
        dt = NativeWmmaDtype::Int8;
        output_fp32 = true;
    } else if (consume(name, "f32MatrixMultiply") || consume(name, "MatrixMultiply")) {
        dt = NativeWmmaDtype::Fp32;
        output_fp32 = true;
    } else {
        return false;
    }

    bool trans_a = false;
    bool trans_b = false;
    if (consume(name, "NN")) {
        trans_a = false; trans_b = false;
    } else if (consume(name, "NT")) {
        trans_a = false; trans_b = true;
    } else if (consume(name, "TN")) {
        trans_a = true; trans_b = false;
    } else if (consume(name, "TT")) {
        trans_a = true; trans_b = true;
    } else {
        return false;
    }

    if (!name.empty() && name != "_aligned" && name != "_unaligned")
        return false;

    out_match.eligible = true;
    out_match.is_mps = false;
    out_match.is_mps_gemm = true;
    out_match.dtype = dt;
    out_match.trans_a = trans_a;
    out_match.trans_b = trans_b;
    out_match.output_fp32 = output_fp32;
    return true;
}

std::string native_ai_wmma_bundle_name(const NativeWmmaKernelMatch &match,
                                       bool aligned_64x64x32,
                                       bool tile_128x128) {
    if (match.is_mps) {
        std::string s = (match.dtype == NativeWmmaDtype::Bf16) ? "mps_conv2d_wmma_bf16"
                                                               : "mps_conv2d_wmma_f16";
        if (match.has_bias)
            s += "_bias";
        if (match.apply_relu)
            s += "_relu";
        if (match.output_fp32)
            s += "_f32";
        return s;
    }

    const char *dt_str = "f16";
    switch (match.dtype) {
    case NativeWmmaDtype::Fp16: dt_str = "f16"; break;
    case NativeWmmaDtype::Bf16: dt_str = "bf16"; break;
    case NativeWmmaDtype::Int8: dt_str = "i8"; break;
    case NativeWmmaDtype::Uint8: dt_str = "u8"; break;
    case NativeWmmaDtype::Fp8E4m3: dt_str = "fp8_e4m3"; break;
    case NativeWmmaDtype::Fp8E5m2: dt_str = "fp8_e5m2"; break;
    case NativeWmmaDtype::Fp32: dt_str = "fp32"; break;
    default: return {};
    }
    const char *lay = (!match.trans_a && !match.trans_b)   ? "nn"
                      : (!match.trans_a && match.trans_b)  ? "nt"
                      : (match.trans_a && !match.trans_b)  ? "tn"
                                                           : "tt";
    const bool allow_128 = aligned_64x64x32 && tile_128x128 &&
                           (match.dtype == NativeWmmaDtype::Fp32 || !match.trans_a);
    const char *suffix = allow_128 ? "_128x128"
                                   : (aligned_64x64x32 ? "_aligned" : "_general");
    if (match.dtype == NativeWmmaDtype::Fp32)
        return std::string("mps_sgemm_") + dt_str + "_" + lay + suffix;
    return std::string("mlx_gemm_") + dt_str + "_" + lay + suffix;
}

static inline bool gemm_128x128_occupancy_ok(uint32_t m, uint32_t n, uint32_t batch_cnt, uint32_t num_cu) {
    const uint64_t tiles = static_cast<uint64_t>(m / 128u) * static_cast<uint64_t>(n / 128u) *
                           static_cast<uint64_t>(batch_cnt ? batch_cnt : 1u);
    const uint64_t min_tiles = static_cast<uint64_t>(num_cu ? num_cu : 32u) * 2ull;
    return tiles >= min_tiles;
}

bool native_ai_wmma_plan_dispatch(const NativeWmmaKernelMatch &match,
                                  const gm_native_gpu_profile_t &profile,
                                  const NativeWmmaDispatchInput &in,
                                  NativeWmmaDispatchPlan &out_plan) {
    out_plan = {};
    if (!match.eligible || !native_ai_wmma_profile_supported(profile, match.dtype))
        return false;
    if (in.d_aliases_a_or_b || !in.params_ptr || in.params_len < sizeof(NativeMlxGemmParams))
        return false;

    NativeMlxGemmParams gp = {};
    std::memcpy(&gp, in.params_ptr, sizeof(gp));
    if (gp.m <= 0 || gp.n <= 0 || gp.k <= 0 || gp.lda <= 0 || gp.ldb <= 0 || gp.ldd <= 0)
        return false;
    if (gp.batch_stride_a < 0 || gp.batch_stride_b < 0 || gp.batch_stride_d < 0)
        return false;
    if (gp.batch_ndim < 0 || gp.batch_ndim > 1)
        return false;

    const uint32_t m = static_cast<uint32_t>(gp.m);
    const uint32_t n = static_cast<uint32_t>(gp.n);
    const uint32_t k = static_cast<uint32_t>(gp.k);
    const uint32_t lda = static_cast<uint32_t>(gp.lda);
    const uint32_t ldb = static_cast<uint32_t>(gp.ldb);
    const uint32_t ldd = static_cast<uint32_t>(gp.ldd);
    const uint32_t batch_cnt = (in.orig_grid_z == 0u) ? 1u : in.orig_grid_z;

    const uint64_t a_rows = match.trans_a ? k : m;
    const uint64_t a_cols = match.trans_a ? m : k;
    const uint64_t b_rows = match.trans_b ? n : k;
    const uint64_t b_cols = match.trans_b ? k : n;
    if (lda < a_cols || ldb < b_cols || ldd < n)
        return false;

    const uint32_t in_eb = dtype_input_bytes(match.dtype);
    const uint32_t out_eb = dtype_output_bytes(match.dtype, match.output_fp32);
    if (in_eb == 0u || out_eb == 0u)
        return false;

    uint64_t a_span = 0u, b_span = 0u, d_span = 0u;
    if (!mul_u64_checked(a_rows - 1ull, lda, a_span) || !add_u64_checked(a_span, a_cols, a_span))
        return false;
    if (!mul_u64_checked(b_rows - 1ull, ldb, b_span) || !add_u64_checked(b_span, b_cols, b_span))
        return false;
    if (!mul_u64_checked(static_cast<uint64_t>(m) - 1ull, ldd, d_span) ||
        !add_u64_checked(d_span, n, d_span))
        return false;
    /* Consecutive batched D slices must not overlap each other. */
    if (batch_cnt > 1u && static_cast<uint64_t>(gp.batch_stride_d) < d_span)
        return false;

    uint64_t a_last_va = 0ull, b_last_va = 0ull, d_last_va = 0ull;
    if (!validate_matrix_span(in.a_va, in.a_off, in.a_len, in_eb, batch_cnt,
                              static_cast<uint64_t>(gp.batch_stride_a), a_span,
                              out_plan.a_effective_va, a_last_va, out_plan.push.a_base_el)) {
        return false;
    }
    if (!validate_matrix_span(in.b_va, in.b_off, in.b_len, in_eb, batch_cnt,
                              static_cast<uint64_t>(gp.batch_stride_b), b_span,
                              out_plan.b_effective_va, b_last_va, out_plan.push.b_base_el)) {
        return false;
    }
    if (!validate_matrix_span(in.d_va, in.d_off, in.d_len, out_eb, batch_cnt,
                              static_cast<uint64_t>(gp.batch_stride_d), d_span,
                              out_plan.d_effective_va, d_last_va, out_plan.push.d_base_el)) {
        return false;
    }
    if (byte_ranges_overlap(out_plan.d_effective_va, d_last_va,
                            out_plan.a_effective_va, a_last_va) ||
        byte_ranges_overlap(out_plan.d_effective_va, d_last_va,
                            out_plan.b_effective_va, b_last_va)) {
        return false;
    }
    if (match.has_bias) {
        const uint64_t bias_need_bytes = static_cast<uint64_t>(n) * 4ull;
        uint64_t bias_last_va = 0ull;
        uint64_t bias_backing_last_va = 0ull;
        if (in.bias_va == 0ull || in.bias_va % 4u || in.bias_len < bias_need_bytes ||
            bias_need_bytes > std::numeric_limits<uint32_t>::max() ||
            !add_u64_checked(in.bias_va, bias_need_bytes - 1ull, bias_last_va) ||
            !add_u64_checked(in.bias_va, in.bias_len - 1ull, bias_backing_last_va)) {
            return false;
        }
        if (byte_ranges_overlap(out_plan.d_effective_va, d_last_va,
                                in.bias_va, bias_last_va)) {
            return false;
        }
        out_plan.bias_effective_va = in.bias_va;
    }

    const auto batch_aligned = [batch_cnt](uint64_t stride, uint32_t bytes) {
        return batch_cnt == 1u || (stride * bytes) % 16u == 0u;
    };
    const bool aligned = !match.is_mps && !match.trans_a &&
                         batch_aligned(gp.batch_stride_a, in_eb) && batch_aligned(gp.batch_stride_b, in_eb) &&
                         ((m & 63u) == 0u) && ((n & 63u) == 0u) && ((k & 31u) == 0u) &&
                         ((lda * in_eb) & 15u) == 0u && ((ldb * in_eb) & 15u) == 0u &&
                         ((out_plan.a_effective_va & 15ull) == 0ull) &&
                         ((out_plan.b_effective_va & 15ull) == 0ull);

    const uint32_t bk_128 = (in_eb == 1u) ? 64u : 32u;
    const bool use_128x128 = aligned && m >= 128u && n >= 128u &&
                             ((m & 127u) == 0u) && ((n & 127u) == 0u) &&
                             ((k & (bk_128 - 1u)) == 0u) &&
                             gemm_128x128_occupancy_ok(m, n, batch_cnt, profile.num_cu) &&
                             batch_aligned(gp.batch_stride_d, out_eb) && ((ldd * out_eb) & 15u) == 0u &&
                             ((out_plan.d_effective_va & 15ull) == 0ull);

    out_plan.aligned_64x64x32 = aligned;
    out_plan.tile_128x128 = use_128x128;
    out_plan.bundle_entry_name = native_ai_wmma_bundle_name(match, aligned, use_128x128);
    if (out_plan.bundle_entry_name.empty())
        return false;

    const uint32_t tile_dim = use_128x128 ? 128u : 64u;
    out_plan.push.m = m;
    out_plan.push.n = n;
    out_plan.push.k = k;
    out_plan.push.lda = lda;
    out_plan.push.ldb = ldb;
    out_plan.push.ldd = ldd;
    out_plan.push.batch_stride_a = static_cast<uint32_t>(gp.batch_stride_a);
    out_plan.push.batch_stride_b = static_cast<uint32_t>(gp.batch_stride_b);
    out_plan.push.batch_stride_d = static_cast<uint32_t>(gp.batch_stride_d);
    out_plan.push.tiles_m = (m + tile_dim - 1u) / tile_dim;
    out_plan.push.tiles_n = (n + tile_dim - 1u) / tile_dim;
    out_plan.groups[0] = out_plan.push.tiles_n;
    out_plan.groups[1] = out_plan.push.tiles_m;
    out_plan.groups[2] = batch_cnt;
    out_plan.threads[0] = use_128x128 ? 256u : 128u;
    out_plan.threads[1] = 1u;
    out_plan.threads[2] = 1u;
    return true;
}

bool native_ai_wmma_plan_mps_gemm_dispatch(const NativeWmmaKernelMatch &match,
                                           const gm_native_gpu_profile_t &profile,
                                           const NativeWmmaDispatchInput &in,
                                           NativeWmmaDispatchPlan &out_plan) {
    out_plan = {};
    if (!match.eligible || !match.is_mps_gemm ||
        !native_ai_wmma_profile_supported(profile, match.dtype)) {
        return false;
    }
    if (in.d_aliases_a_or_b || !in.params_ptr || in.params_len < sizeof(NativeMpsGemmParams))
        return false;
    if (in.orig_grid_z > 1u)
        return false;

    NativeMpsGemmParams mp = {};
    std::memcpy(&mp, in.params_ptr, sizeof(mp));
    /* Only intercept pure D = A * B; fall back to Apple AIR for alpha != 1 or beta != 0. */
    if (mp.alpha != 1.0f || mp.beta != 0.0f)
        return false;
    const uint32_t m = mp.result_rows;
    const uint32_t n = mp.result_cols;
    const uint32_t k = mp.inner_dim;
    if (m < 16u || n < 16u || k < 16u || m > 65536u || n > 65536u || k > 65536u)
        return false;

    const uint32_t in_eb = dtype_input_bytes(match.dtype);
    const uint32_t out_eb = dtype_output_bytes(match.dtype, match.output_fp32);
    if (in_eb == 0u || out_eb == 0u)
        return false;
    if ((mp.lda_bytes % in_eb) != 0u || (mp.ldb_bytes % in_eb) != 0u ||
        (mp.ldd_bytes % out_eb) != 0u) {
        return false;
    }
    const uint32_t lda = mp.lda_bytes / in_eb;
    const uint32_t ldb = mp.ldb_bytes / in_eb;
    const uint32_t ldd = mp.ldd_bytes / out_eb;
    const uint64_t a_rows = match.trans_a ? k : m;
    const uint64_t a_cols = match.trans_a ? m : k;
    const uint64_t b_rows = match.trans_b ? n : k;
    const uint64_t b_cols = match.trans_b ? k : n;
    if (lda < a_cols || ldb < b_cols || ldd < n)
        return false;

    uint64_t a_span = 0ull, b_span = 0ull, d_span = 0ull;
    if (!mul_u64_checked(a_rows - 1ull, lda, a_span) || !add_u64_checked(a_span, a_cols, a_span))
        return false;
    if (!mul_u64_checked(b_rows - 1ull, ldb, b_span) || !add_u64_checked(b_span, b_cols, b_span))
        return false;
    if (!mul_u64_checked(static_cast<uint64_t>(m) - 1ull, ldd, d_span) ||
        !add_u64_checked(d_span, n, d_span))
        return false;

    uint64_t a_last_va = 0ull, b_last_va = 0ull, d_last_va = 0ull;
    if (!validate_matrix_span(in.a_va, in.a_off, in.a_len, in_eb, 1ull, 0ull, a_span,
                              out_plan.a_effective_va, a_last_va, out_plan.push.a_base_el)) {
        return false;
    }
    if (!validate_matrix_span(in.b_va, in.b_off, in.b_len, in_eb, 1ull, 0ull, b_span,
                              out_plan.b_effective_va, b_last_va, out_plan.push.b_base_el)) {
        return false;
    }
    if (!validate_matrix_span(in.d_va, in.d_off, in.d_len, out_eb, 1ull, 0ull, d_span,
                              out_plan.d_effective_va, d_last_va, out_plan.push.d_base_el)) {
        return false;
    }
    if (byte_ranges_overlap(out_plan.d_effective_va, d_last_va,
                            out_plan.a_effective_va, a_last_va) ||
        byte_ranges_overlap(out_plan.d_effective_va, d_last_va,
                            out_plan.b_effective_va, b_last_va)) {
        return false;
    }

    bool aligned = false;
    bool use_128x128 = false;
    uint32_t threads_x = 128u;
    if (match.dtype == NativeWmmaDtype::Fp32) {
        const bool fast_128 = (m >= 128u) && (n >= 128u) && ((m & 127u) == 0u) &&
                              ((n & 127u) == 0u) && ((k & 7u) == 0u) &&
                              gemm_128x128_occupancy_ok(m, n, 1u, profile.num_cu) &&
                              ((mp.lda_bytes & 15u) == 0u) && ((mp.ldb_bytes & 15u) == 0u) &&
                              ((mp.ldd_bytes & 15u) == 0u) &&
                              ((out_plan.a_effective_va & 15ull) == 0ull) &&
                              ((out_plan.b_effective_va & 15ull) == 0ull) &&
                              ((out_plan.d_effective_va & 15ull) == 0ull);
        aligned = fast_128;
        use_128x128 = fast_128;
        threads_x = 256u;
    } else {
        aligned = !match.trans_a && ((m & 63u) == 0u) && ((n & 63u) == 0u) && ((k & 31u) == 0u) &&
                  ((mp.lda_bytes & 15u) == 0u) && ((mp.ldb_bytes & 15u) == 0u) &&
                  ((out_plan.a_effective_va & 15ull) == 0ull) &&
                  ((out_plan.b_effective_va & 15ull) == 0ull);
        const uint32_t bk_128 = (in_eb == 1u) ? 64u : 32u;
        use_128x128 = aligned && m >= 128u && n >= 128u &&
                      ((m & 127u) == 0u) && ((n & 127u) == 0u) && ((k & (bk_128 - 1u)) == 0u) &&
                      gemm_128x128_occupancy_ok(m, n, 1u, profile.num_cu) &&
                      ((mp.ldd_bytes & 15u) == 0u) && ((out_plan.d_effective_va & 15ull) == 0ull);
        threads_x = use_128x128 ? 256u : 128u;
    }

    out_plan.aligned_64x64x32 = aligned;
    out_plan.tile_128x128 = use_128x128;
    out_plan.bundle_entry_name = native_ai_wmma_bundle_name(match, aligned, use_128x128);
    if (out_plan.bundle_entry_name.empty())
        return false;

    const uint32_t tile_dim = use_128x128 ? 128u : 64u;
    out_plan.push.m = m;
    out_plan.push.n = n;
    out_plan.push.k = k;
    out_plan.push.lda = lda;
    out_plan.push.ldb = ldb;
    out_plan.push.ldd = ldd;
    out_plan.push.tiles_m = (m + tile_dim - 1u) / tile_dim;
    out_plan.push.tiles_n = (n + tile_dim - 1u) / tile_dim;
    out_plan.groups[0] = out_plan.push.tiles_n;
    out_plan.groups[1] = out_plan.push.tiles_m;
    out_plan.groups[2] = 1u;
    out_plan.threads[0] = threads_x;
    out_plan.threads[1] = 1u;
    out_plan.threads[2] = 1u;
    return true;
}

namespace {

uint32_t read_u32_le(const uint8_t *p, size_t off) {
    uint32_t v = 0u;
    std::memcpy(&v, p + off, sizeof(v));
    return v;
}

int32_t read_i32_le(const uint8_t *p, size_t off) {
    int32_t v = 0;
    std::memcpy(&v, p + off, sizeof(v));
    return v;
}

bool mps_strides_injective(uint32_t d0, uint32_t s0,
                           uint32_t d1, uint32_t s1,
                           uint32_t d2, uint32_t s2) {
    uint32_t dims[3] = {}, strides[3] = {};
    uint32_t n = 0u;
    const uint32_t in_d[3] = {d0, d1, d2};
    const uint32_t in_s[3] = {s0, s1, s2};
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (in_d[i] <= 1u) continue;
        if (in_s[i] == 0u) return false;
        dims[n] = in_d[i];
        strides[n] = in_s[i];
        ++n;
    }
    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t j = i + 1u; j < n; ++j) {
            if (strides[j] < strides[i]) {
                const uint32_t td = dims[i]; dims[i] = dims[j]; dims[j] = td;
                const uint32_t ts = strides[i]; strides[i] = strides[j]; strides[j] = ts;
            }
        }
    }
    uint64_t max_prev = 0ull;
    for (uint32_t i = 0u; i < n; ++i) {
        if (static_cast<uint64_t>(strides[i]) <= max_prev) return false;
        uint64_t span = 0ull;
        if (!mul_u64_checked(static_cast<uint64_t>(dims[i] - 1u), strides[i], span) ||
            !add_u64_checked(max_prev, span, max_prev)) {
            return false;
        }
    }
    return true;
}

bool validate_f32_span(uint64_t va,
                       uint64_t off,
                       uint64_t len,
                       uint64_t req_elems,
                       uint64_t &out_eff_va,
                       uint64_t &out_last_va,
                       uint32_t &out_base_el) {
    return validate_matrix_span(va, off, len, 4u, 1ull, 0ull, req_elems,
                                out_eff_va, out_last_va, out_base_el);
}

} // namespace

bool native_ai_wmma_is_mps_conv2d_name(const std::string &func_name) {
    if (func_name == "AMDConvolution::ndArrayConvolution2DAMD_NHWC" ||
        func_name == "ndArrayConvolution2DAMD_NHWC") {
        return true;
    }
    if (func_name.size() >= 4u && func_name[0] == '_' && func_name[1] == 'Z') {
        return func_name.find("28ndArrayConvolution2DAMD_NHWC") != std::string::npos;
    }
    return false;
}

NativeMpsConv2dMode native_ai_wmma_mps_conv2d_mode(bool is_windowserver,
                                                   const char *mps_wmma_env,
                                                   const char *fp32_mode_env) {
    if (is_windowserver)
        return NativeMpsConv2dMode::Off;
    if (fp32_mode_env &&
        (std::strcmp(fp32_mode_env, "exact") == 0 ||
         std::strcmp(fp32_mode_env, "ieee") == 0 ||
         std::strcmp(fp32_mode_env, "strict") == 0)) {
        return NativeMpsConv2dMode::Off;
    }
    if (!mps_wmma_env || !mps_wmma_env[0])
        return NativeMpsConv2dMode::Fp32Split; /* Default ON outside WindowServer */
    if (std::strcmp(mps_wmma_env, "0") == 0 ||
        std::strcmp(mps_wmma_env, "off") == 0 ||
        std::strcmp(mps_wmma_env, "false") == 0 ||
        std::strcmp(mps_wmma_env, "no") == 0) {
        return NativeMpsConv2dMode::Off;
    }
    if (std::strcmp(mps_wmma_env, "2") == 0 ||
        std::strcmp(mps_wmma_env, "fast") == 0 ||
        std::strcmp(mps_wmma_env, "bf16") == 0) {
        return NativeMpsConv2dMode::Bf16Fast;
    }
    if (std::strcmp(mps_wmma_env, "1") == 0 ||
        std::strcmp(mps_wmma_env, "split") == 0 ||
        std::strcmp(mps_wmma_env, "fp32") == 0 ||
        std::strcmp(mps_wmma_env, "on") == 0 ||
        std::strcmp(mps_wmma_env, "true") == 0) {
        return NativeMpsConv2dMode::Fp32Split;
    }
    return NativeMpsConv2dMode::Off;
}

bool native_ai_wmma_plan_mps_conv2d_dispatch(const NativeMpsConv2dProof &proof,
                                             NativeMpsConv2dMode mode,
                                             const gm_native_gpu_profile_t &profile,
                                             const NativeMpsConv2dDispatchInput &in,
                                             NativeMpsConv2dDispatchPlan &out_plan) {
    out_plan = {};
    if (!proof.eligible || mode == NativeMpsConv2dMode::Off ||
        !native_ai_wmma_profile_supported(profile, NativeWmmaDtype::Bf16)) {
        return false;
    }
    if (proof.conv_kind < 1u || proof.conv_kind > 3u || proof.epilogue > 6u)
        return false;
    if (in.out_read_only || !in.buf26 || in.buf26_len < 176u)
        return false;
    if (proof.has_buf23 && (!in.buf23 || in.buf23_len < proof.buf23_min_bytes))
        return false;
    if (in.orig_grid_y == 0u || in.orig_grid_z == 0u)
        return false;
    if (proof.src_slot != 29 || proof.wt_slot != 28 || proof.out_slot < 0)
        return false;

    const uint32_t ic           = read_u32_le(in.buf26, 0u);
    const uint32_t oc           = read_u32_le(in.buf26, 4u);
    const uint32_t src_stride_x = read_u32_le(in.buf26, 8u);
    const uint32_t dst_stride_x = read_u32_le(in.buf26, 12u);
    const uint32_t wt_stride_ic = read_u32_le(in.buf26, 16u);
    const uint32_t out_w        = read_u32_le(in.buf26, 32u);
    const uint32_t out_h        = read_u32_le(in.buf26, 36u);

    if (ic == 0u || ic > 16384u || oc == 0u || oc > 16384u) return false;
    if (out_w == 0u || out_w > 16384u || out_h == 0u || out_h > 16384u) return false;
    if (src_stride_x < ic || wt_stride_ic < oc) return false;

    if (proof.tile_n_shift >= 2u && proof.tile_n_shift <= 7u) {
        const uint32_t tile_n = 1u << proof.tile_n_shift;
        if (((oc + tile_n - 1u) / tile_n) != in.orig_grid_y) return false;
    }

    /* Enforce batch size N == 1 via buf26 fastdiv_tiles (+144 / +160). */
    const uint32_t tiles_0 = read_u32_le(in.buf26, 144u);
    if (tiles_0 == 0u) return false;
    if (proof.uses_2d_tiles) {
        const uint32_t tiles_1 = read_u32_le(in.buf26, 160u);
        if (tiles_1 != 1u || in.orig_grid_z > tiles_0) return false;
    } else {
        if (in.orig_grid_z > tiles_0) return false;
    }

    const uint64_t m_total64 = static_cast<uint64_t>(out_w) * static_cast<uint64_t>(out_h);
    if (m_total64 == 0ull || m_total64 > 16777216ull) return false;
    const uint32_t m_total = static_cast<uint32_t>(m_total64);

    uint32_t in_w = out_w, in_h = out_h, kw = 1u, kh = 1u, wt_stride_k = 0u;
    uint32_t stride_x = 1u, stride_y = 1u;
    int32_t  pad_off_x = 0, pad_off_y = 0;

    if (proof.conv_kind == static_cast<uint8_t>(NativeMpsConv2dKind::Conv1x1)) {
        if (proof.reads_fastdiv_hw && read_u32_le(in.buf26, 96u) != m_total) return false;
        if (proof.reads_in_dims) {
            if (read_u32_le(in.buf26, 24u) != out_w || read_u32_le(in.buf26, 28u) != out_h)
                return false;
        }
    } else {
        in_w        = read_u32_le(in.buf26, 24u);
        in_h        = read_u32_le(in.buf26, 28u);
        kw          = read_u32_le(in.buf26, 40u);
        kh          = read_u32_le(in.buf26, 44u);
        wt_stride_k = read_u32_le(in.buf26, 48u);
        pad_off_x   = read_i32_le(in.buf26, 64u);
        pad_off_y   = read_i32_le(in.buf26, 68u);
        if (in_w == 0u || in_w > 16384u || in_h == 0u || in_h > 16384u) return false;
        if (kw == 0u || kw > 15u || kh == 0u || kh > 15u) return false;
        if (pad_off_x < -64 || pad_off_x > 64 || pad_off_y < -64 || pad_off_y > 64) return false;
        if (proof.conv_kind == static_cast<uint8_t>(NativeMpsConv2dKind::KxKStrided)) {
            stride_x = read_u32_le(in.buf26, 52u);
            stride_y = stride_x;
            if (stride_x == 0u || stride_x > 8u) return false;
        }
        if (static_cast<uint64_t>(kw) * static_cast<uint64_t>(kh) > 1ull &&
            static_cast<uint64_t>(wt_stride_k) < static_cast<uint64_t>(ic) * static_cast<uint64_t>(wt_stride_ic)) {
            return false;
        }
    }

    const uint64_t k_total64 = static_cast<uint64_t>(kh) * static_cast<uint64_t>(kw) * static_cast<uint64_t>(ic);
    if (k_total64 == 0ull || k_total64 > 65536ull) return false;
    const uint32_t k_total = static_cast<uint32_t>(k_total64);
    const bool split_bf16 = (mode == NativeMpsConv2dMode::Fp32Split);
    const uint64_t macs = static_cast<uint64_t>(m_total) * static_cast<uint64_t>(oc) * static_cast<uint64_t>(k_total);

    auto log_plan_once = [&](const char *status, const char *reason, uint32_t cpath) {
        static const bool kLog = []() {
            const char *e = std::getenv("GARNET_MPS_WMMA_LOG");
            return e && e[0] != '\0' && e[0] != '0';
        }();
        if (!kLog) return;
        static std::mutex sMu;
        static std::unordered_set<uint64_t> sSeen;
        uint64_t key = (static_cast<uint64_t>(m_total) * 1315423911ull) ^
                       (static_cast<uint64_t>(oc) << 17u) ^
                       (static_cast<uint64_t>(ic) << 33u) ^
                       (static_cast<uint64_t>(kh) << 49u) ^
                       (static_cast<uint64_t>(kw) << 53u) ^
                       (static_cast<uint64_t>(proof.epilogue) << 57u) ^
                       (static_cast<uint64_t>(split_bf16 ? 1u : 0u) << 61u) ^
                       (static_cast<uint64_t>(status[0]) << 62u);
        std::lock_guard<std::mutex> lk(sMu);
        if (sSeen.size() < 256u && sSeen.insert(key).second) {
            std::fprintf(stderr,
                         "garnet-mps-conv2d-plan: %s reason=%s split=%u p=%u e=%u "
                         "m=%u oc=%u ic=%u k=%ux%u ktot=%u macs=%llu\n",
                         status, reason, split_bf16 ? 1u : 0u, cpath,
                         static_cast<unsigned>(proof.epilogue), m_total, oc, ic, kh, kw,
                         k_total, static_cast<unsigned long long>(macs));
        }
    };

    /* Production profitability floor: skip small/low-MAC layers where 64x64 WMMA tiles
     * and LDS staging/barriers cannot amortize over the native FP32 shader. */
    if (!in.allow_small) {
        if (split_bf16) {
            const uint64_t min_macs = (k_total < 32u) ? 4194304ull : 1048576ull;
            if (m_total < 64u || oc < 16u || k_total < 16u || macs < min_macs) {
                log_plan_once("SKIP", "below_split_floor", 9u);
                return false;
            }
        } else {
            if (m_total < 32u || oc < 16u || k_total < 16u || macs < 524288ull) {
                log_plan_once("SKIP", "below_bf16_floor", 9u);
                return false;
            }
        }
    }

    uint32_t bias_stride_c = 0u;
    uint32_t out_stride_c = 1u, out_stride_x = 0u, out_stride_y = 0u;
    uint32_t res_stride_c = 0u, res_stride_x = 0u, res_stride_y = 0u;

    if (!proof.has_buf23) {
        if (dst_stride_x < oc) return false;
        out_stride_c = 1u;
        out_stride_x = dst_stride_x;
        const uint64_t sy64 = static_cast<uint64_t>(out_w) * static_cast<uint64_t>(dst_stride_x);
        if (sy64 > std::numeric_limits<uint32_t>::max()) return false;
        out_stride_y = static_cast<uint32_t>(sy64);
    } else if (proof.epilogue == static_cast<uint8_t>(NativeMpsConv2dEpilogue::BiasResidual)) {
        bias_stride_c = read_u32_le(in.buf23, 192u);
        res_stride_c  = read_u32_le(in.buf23, 272u);
        res_stride_x  = read_u32_le(in.buf23, 276u);
        res_stride_y  = read_u32_le(in.buf23, 280u);
        out_stride_c  = read_u32_le(in.buf23, 352u);
        out_stride_x  = read_u32_le(in.buf23, 356u);
        out_stride_y  = read_u32_le(in.buf23, 360u);
    } else if (proof.epilogue == static_cast<uint8_t>(NativeMpsConv2dEpilogue::BiasReluRes)) {
        res_stride_c  = read_u32_le(in.buf23, 32u);
        res_stride_x  = read_u32_le(in.buf23, 36u);
        res_stride_y  = read_u32_le(in.buf23, 40u);
        bias_stride_c = read_u32_le(in.buf23, 192u);
        out_stride_c  = read_u32_le(in.buf23, 272u);
        out_stride_x  = read_u32_le(in.buf23, 276u);
        out_stride_y  = read_u32_le(in.buf23, 280u);
    } else {
        bias_stride_c = read_u32_le(in.buf23, 192u);
        out_stride_c  = read_u32_le(in.buf23, 272u);
        out_stride_x  = read_u32_le(in.buf23, 276u);
        out_stride_y  = read_u32_le(in.buf23, 280u);
    }

    if (!mps_strides_injective(oc, out_stride_c, out_w, out_stride_x, out_h, out_stride_y))
        return false;

    uint64_t src_elems = 0ull, wt_elems = 0ull, out_elems = 0ull;
    {
        uint64_t t1 = 0ull, t2 = 0ull;
        if (!mul_u64_checked(static_cast<uint64_t>(in_h) * static_cast<uint64_t>(in_w) - 1ull, src_stride_x, t1) ||
            !add_u64_checked(t1, ic, src_elems)) return false;
        if (!mul_u64_checked(static_cast<uint64_t>(kh) * static_cast<uint64_t>(kw) - 1ull, wt_stride_k, t1) ||
            !mul_u64_checked(static_cast<uint64_t>(ic - 1u), wt_stride_ic, t2) ||
            !add_u64_checked(t1, t2, t1) || !add_u64_checked(t1, oc, wt_elems)) return false;
        uint64_t o1 = 0ull, o2 = 0ull, o3 = 0ull;
        if (!mul_u64_checked(static_cast<uint64_t>(oc - 1u), out_stride_c, o1) ||
            !mul_u64_checked(static_cast<uint64_t>(out_w - 1u), out_stride_x, o2) ||
            !mul_u64_checked(static_cast<uint64_t>(out_h - 1u), out_stride_y, o3) ||
            !add_u64_checked(o1, o2, o1) || !add_u64_checked(o1, o3, o1) ||
            !add_u64_checked(o1, 1ull, out_elems)) return false;
    }

    uint64_t src_last = 0ull, wt_last = 0ull, out_last = 0ull;
    if (!validate_f32_span(in.src_va, in.src_off, in.src_len, src_elems,
                           out_plan.src_effective_va, src_last, out_plan.push.src_base_el)) return false;
    if (!validate_f32_span(in.wt_va, in.wt_off, in.wt_len, wt_elems,
                           out_plan.wt_effective_va, wt_last, out_plan.push.wt_base_el)) return false;
    if (!validate_f32_span(in.out_va, in.out_off, in.out_len, out_elems,
                           out_plan.out_effective_va, out_last, out_plan.push.out_base_el)) return false;

    if (byte_ranges_overlap(out_plan.out_effective_va, out_last, out_plan.src_effective_va, src_last) ||
        byte_ranges_overlap(out_plan.out_effective_va, out_last, out_plan.wt_effective_va, wt_last)) {
        return false;
    }

    if (proof.bias_slot >= 0) {
        uint64_t bias_elems = 0ull;
        if (!mul_u64_checked(static_cast<uint64_t>(oc - 1u), bias_stride_c, bias_elems) ||
            !add_u64_checked(bias_elems, 1ull, bias_elems)) return false;
        uint64_t bias_last = 0ull;
        if (!validate_f32_span(in.bias_va, in.bias_off, in.bias_len, bias_elems,
                               out_plan.bias_effective_va, bias_last, out_plan.push.bias_base_el)) return false;
        if (byte_ranges_overlap(out_plan.out_effective_va, out_last, out_plan.bias_effective_va, bias_last))
            return false;
    }
    if (proof.res_slot >= 0) {
        uint64_t r1 = 0ull, r2 = 0ull, r3 = 0ull, res_elems = 0ull;
        if (!mul_u64_checked(static_cast<uint64_t>(oc - 1u), res_stride_c, r1) ||
            !mul_u64_checked(static_cast<uint64_t>(out_w - 1u), res_stride_x, r2) ||
            !mul_u64_checked(static_cast<uint64_t>(out_h - 1u), res_stride_y, r3) ||
            !add_u64_checked(r1, r2, r1) || !add_u64_checked(r1, r3, r1) ||
            !add_u64_checked(r1, 1ull, res_elems)) return false;
        uint64_t res_last = 0ull;
        if (!validate_f32_span(in.res_va, in.res_off, in.res_len, res_elems,
                               out_plan.res_effective_va, res_last, out_plan.push.res_base_el)) return false;
        if (byte_ranges_overlap(out_plan.out_effective_va, out_last, out_plan.res_effective_va, res_last)) {
            if (out_plan.out_effective_va != out_plan.res_effective_va ||
                out_stride_c != res_stride_c ||
                out_stride_x != res_stride_x ||
                out_stride_y != res_stride_y) {
                return false;
            }
        }
    }

    uint32_t conv_path = static_cast<uint32_t>(NativeMpsConv2dPath::PathKxKGen);
    if (proof.conv_kind == static_cast<uint8_t>(NativeMpsConv2dKind::Conv1x1)) {
        conv_path = static_cast<uint32_t>(NativeMpsConv2dPath::Path1x1);
    } else if ((ic & 15u) == 0u) {
        conv_path = static_cast<uint32_t>(NativeMpsConv2dPath::PathKxKIc16);
    }
    log_plan_once("HIT", "ok", conv_path);

    out_plan.push.ic            = ic;
    out_plan.push.oc            = oc;
    out_plan.push.src_stride_x  = src_stride_x;
    out_plan.push.wt_stride_ic  = wt_stride_ic;
    out_plan.push.in_w          = in_w;
    out_plan.push.in_h          = in_h;
    out_plan.push.out_w         = out_w;
    out_plan.push.out_h         = out_h;
    out_plan.push.kw            = kw;
    out_plan.push.kh            = kh;
    out_plan.push.wt_stride_k   = wt_stride_k;
    out_plan.push.stride_x      = stride_x;
    out_plan.push.stride_y      = stride_y;
    out_plan.push.pad_off_x     = pad_off_x;
    out_plan.push.pad_off_y     = pad_off_y;
    out_plan.push.flags         = (proof.conv_kind == 1u ? 1u : 0u) |
                                  (split_bf16 ? 2u : 0u) |
                                  (static_cast<uint32_t>(proof.epilogue) << 4u);
    out_plan.push.bias_stride_c = bias_stride_c;
    out_plan.push.out_stride_c  = out_stride_c;
    out_plan.push.out_stride_x  = out_stride_x;
    out_plan.push.out_stride_y  = out_stride_y;
    out_plan.push.res_stride_c  = res_stride_c;
    out_plan.push.res_stride_x  = res_stride_x;
    out_plan.push.res_stride_y  = res_stride_y;
    out_plan.push.k_total       = k_total;
    out_plan.push.m_total       = m_total;

    out_plan.groups[0]    = (m_total + 63u) / 64u;
    out_plan.groups[1]    = (oc + 63u) / 64u;
    out_plan.groups[2]    = 1u;
    out_plan.threads[0]   = 128u;
    out_plan.threads[1]   = 1u;
    out_plan.threads[2]   = 1u;
    out_plan.split_bf16   = split_bf16;
    out_plan.conv_path    = conv_path;
    out_plan.epilogue     = proof.epilogue;
    out_plan.variant_name = std::string("mps_nhwc_conv2d_") +
                            (split_bf16 ? "split_p" : "bf16_p") +
                            std::to_string(conv_path) + "_e" +
                            std::to_string(static_cast<unsigned>(proof.epilogue));
    return true;
}

} // namespace gm::native
