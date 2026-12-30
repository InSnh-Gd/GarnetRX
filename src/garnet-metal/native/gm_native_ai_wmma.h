/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_ai_wmma.h - Zero-Vulkan, zero-m2v MLX & MPS dense WMMA dual-track
 * recognizer, policy gate, and native GFX12 PM4 dispatch planner over GMNIRB1.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_AI_WMMA_H
#define GARNET_METAL_NATIVE_GM_NATIVE_AI_WMMA_H

#include "gm_native_compute_pure.h"
#include "gm_native_nir_bundle.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace gm::native {

enum class NativeWmmaDtype : uint8_t {
    None    = 0u,
    Fp16    = 1u,
    Bf16    = 2u,
    Int8    = 3u,
    Uint8   = 4u,
    Fp8E4m3 = 5u,
    Fp8E5m2 = 6u,
    Fp32    = 7u,
};

struct NativeWmmaFcFlags {
    bool has_explicit_fcs = false;
    bool has_batch        = false; /* MLX FC(10) */
    bool use_out_source   = false; /* MLX FC(100) */
    bool do_axpby         = false; /* MLX FC(110) */
};

struct NativeAirBufferSlotSummary {
    uint32_t buffer_slot_mask = 0u; /* bit i => Metal [[buffer(i)]] bound */
    uint32_t texture_count    = 0u;
    uint32_t sampler_count    = 0u;
};

struct NativeWmmaKernelMatch {
    bool            eligible    = false;
    bool            is_mps      = false;
    bool            is_mps_gemm = false;
    NativeWmmaDtype dtype       = NativeWmmaDtype::None;
    bool            trans_a     = false;
    bool            trans_b     = false;
    bool            has_bias    = false;
    bool            apply_relu  = false;
    bool            output_fp32 = false;
    uint16_t        bm          = 64u;
    uint16_t        bn          = 64u;
    uint16_t        bk          = 32u;
};

/* Exact 72-byte MLX mlx::steel::GEMMParams layout at Metal [[buffer(4)]]. */
struct NativeMlxGemmParams {
    int32_t m;
    int32_t n;
    int32_t k;
    int32_t lda;
    int32_t ldb;
    int32_t ldd;
    int32_t tiles_n;
    int32_t tiles_m;
    int64_t batch_stride_a;
    int64_t batch_stride_b;
    int64_t batch_stride_d;
    int32_t swizzle_log;
    int32_t gemm_k_iterations_aligned;
    int32_t batch_ndim;
    int32_t _pad_tail;
};
static_assert(sizeof(NativeMlxGemmParams) == 72u, "MLX GEMMParams ABI size");

/* Exact 36-byte Apple MPSMatrixMultiplication parameter layout at Metal [[buffer(4)]].
 * Apple binds [[buffer(0)]] = rightMatrix (B), [[buffer(1)]] = leftMatrix (A),
 * [[buffer(2)]] = resultMatrix (C), [[buffer(3)]] = resultMatrix (D), [[buffer(4)]] = params. */
struct NativeMpsGemmParams {
    uint32_t result_cols; /* N */
    uint32_t result_rows; /* M */
    uint32_t inner_dim;   /* K */
    uint32_t ldb_bytes;   /* slot 0 (rightMatrix B) row stride in bytes */
    uint32_t lda_bytes;   /* slot 1 (leftMatrix A) row stride in bytes */
    uint32_t ldc_bytes;   /* slot 2 (resultMatrix C) row stride in bytes */
    uint32_t ldd_bytes;   /* slot 3 (resultMatrix D) row stride in bytes */
    float    alpha;
    float    beta;
};
static_assert(sizeof(NativeMpsGemmParams) == 36u, "MPSMatrixMultiplication params ABI size");

/* Exact 64-byte push/params block consumed by GMNIRB1 mlx_gemm_wmma / mps_conv2d_wmma. */
struct NativeWmmaPushParams {
    uint32_t m;
    uint32_t n;
    uint32_t k;
    uint32_t lda;
    uint32_t ldb;
    uint32_t ldd;
    uint32_t a_base_el;
    uint32_t b_base_el;
    uint32_t d_base_el;
    uint32_t batch_stride_a;
    uint32_t batch_stride_b;
    uint32_t batch_stride_d;
    uint32_t tiles_m;
    uint32_t tiles_n;
    uint32_t _pad0;
    uint32_t _pad1;
};
static_assert(sizeof(NativeWmmaPushParams) == 64u, "NativeWmmaPushParams ABI size");

struct NativeWmmaDispatchInput {
    const uint8_t *params_ptr = nullptr;
    size_t         params_len = 0u;
    uint32_t       orig_grid_x = 0u;
    uint32_t       orig_grid_y = 0u;
    uint32_t       orig_grid_z = 1u;
    uint64_t       a_va = 0u, a_off = 0u, a_len = 0u;
    uint64_t       b_va = 0u, b_off = 0u, b_len = 0u;
    uint64_t       d_va = 0u, d_off = 0u, d_len = 0u;
    bool           d_aliases_a_or_b = false;
    uint64_t       bias_va = 0u, bias_len = 0u;
};

struct NativeWmmaDispatchPlan {
    std::string          bundle_entry_name;
    NativeWmmaPushParams push = {};
    uint32_t             groups[3] = {0u, 0u, 0u};
    uint32_t             threads[3] = {128u, 1u, 1u};
    bool                 aligned_64x64x32 = false;
    bool                 tile_128x128 = false;
    uint64_t             a_effective_va = 0u;
    uint64_t             b_effective_va = 0u;
    uint64_t             d_effective_va = 0u;
    uint64_t             bias_effective_va = 0u;
};

/* Default ON outside WindowServer; kill-switch GARNET_MLX_WMMA=0; always OFF in WindowServer. */
bool native_ai_wmma_enabled(bool is_windowserver, const char *env_val);

/* Check whether the RDNA 4 GPU profile supports native GFX12 WMMA for `dtype`. */
bool native_ai_wmma_profile_supported(const gm_native_gpu_profile_t &profile,
                                      NativeWmmaDtype dtype);

/* Fail-closed recognition of MLX `steel_gemm_fused_{nn,nt,tn,tt}_{float16,bfloat16}_*`
 * directly from AIR kernel name + FC flags + AIR buffer binding summary (zero m2v/SPIR-V). */
bool native_ai_wmma_match_mlx(const std::string &func_name,
                              const NativeWmmaFcFlags &fc_flags,
                              const NativeAirBufferSlotSummary &slots,
                              NativeWmmaKernelMatch &out_match);

/* Fail-closed recognition of MPS Conv2D / GEMM FP16/BF16 kernels for native WMMA routing. */
bool native_ai_wmma_match_mps(const std::string &func_name,
                              const NativeAirBufferSlotSummary &slots,
                              NativeWmmaKernelMatch &out_match);

/* Fail-closed recognition of Apple MPSMatrixMultiplication kernels
 * (MatrixMultiply{NN,NT,TN,TT}, f16MatrixMultiply*, f1632MatrixMultiply*, bf16/i8*). */
bool native_ai_wmma_match_mps_gemm(const std::string &func_name,
                                   const NativeAirBufferSlotSummary &slots,
                                   NativeWmmaKernelMatch &out_match);

/* Canonical GMNIRB1 entry name for a WMMA GEMM / MPS Conv2D configuration. */
std::string native_ai_wmma_bundle_name(const NativeWmmaKernelMatch &match,
                                       bool aligned_64x64x32,
                                       bool tile_128x128 = false);

/* Fail-closed dispatch validation and planning for MLX/MPS native WMMA execution. */
bool native_ai_wmma_plan_dispatch(const NativeWmmaKernelMatch &match,
                                  const gm_native_gpu_profile_t &profile,
                                  const NativeWmmaDispatchInput &in,
                                  NativeWmmaDispatchPlan &out_plan);

/* Fail-closed dispatch validation and planning for Apple MPSMatrixMultiplication
 * (reads 36-byte NativeMpsGemmParams; requires alpha == 1.0 && beta == 0.0). */
bool native_ai_wmma_plan_mps_gemm_dispatch(const NativeWmmaKernelMatch &match,
                                           const gm_native_gpu_profile_t &profile,
                                           const NativeWmmaDispatchInput &in,
                                           NativeWmmaDispatchPlan &out_plan);

/* ---- Pure-NIR MPSGraph NHWC FP32 Conv2D WMMA (`AMDConvolution::ndArrayConvolution2DAMD_NHWC`) ---- */

enum class NativeMpsConv2dMode : uint8_t {
    Off       = 0u,
    Fp32Split = 1u, /* 3-term BF16 split (default ON outside WindowServer) */
    Bf16Fast  = 2u, /* 1-pass BF16 (GARNET_MPS_WMMA=2 / fast / bf16) */
};

enum class NativeMpsConv2dKind : uint8_t {
    Invalid    = 0u,
    Conv1x1    = 1u,
    KxKStride1 = 2u,
    KxKStrided = 3u,
};

enum class NativeMpsConv2dPath : uint8_t {
    Path1x1     = 0u,
    PathKxKIc16 = 1u,
    PathKxKGen  = 2u,
};

enum class NativeMpsConv2dEpilogue : uint8_t {
    None            = 0u,
    Bias            = 1u,
    BiasRelu        = 2u,
    BiasRelu6       = 3u,
    BiasResidual    = 4u,
    BiasReluRes     = 5u,
    BiasTanhSigmoid = 6u,
};

/* Structural proof captured from AIR/NIR lowering (mirrors NmAirMpsConv2dProof). */
struct NativeMpsConv2dProof {
    uint8_t  eligible         = 0u;
    uint8_t  conv_kind        = 0u; /* NativeMpsConv2dKind */
    uint8_t  epilogue         = 0u; /* NativeMpsConv2dEpilogue 0..6 */
    uint8_t  has_buf23        = 0u;
    uint8_t  uses_2d_tiles    = 0u;
    uint8_t  reads_fastdiv_hw = 0u;
    uint8_t  reads_in_dims    = 0u;
    uint8_t  tile_n_shift     = 0u;
    int8_t   src_slot         = -1;
    int8_t   wt_slot          = -1;
    int8_t   out_slot         = -1;
    int8_t   bias_slot        = -1;
    int8_t   res_slot         = -1;
    uint32_t buf23_min_bytes  = 0u;
};

/* Exact 128-byte push/params block consumed by gm_meta_build_mps_nhwc_conv2d_wmma_nir. */
struct NativeMpsConv2dPushParams {
    uint32_t ic;
    uint32_t oc;
    uint32_t src_stride_x;
    uint32_t wt_stride_ic;
    uint32_t in_w;
    uint32_t in_h;
    uint32_t out_w;
    uint32_t out_h;
    uint32_t kw;
    uint32_t kh;
    uint32_t wt_stride_k;
    uint32_t stride_x;
    uint32_t stride_y;
    int32_t  pad_off_x;
    int32_t  pad_off_y;
    uint32_t flags;
    uint32_t src_base_el;
    uint32_t wt_base_el;
    uint32_t out_base_el;
    uint32_t bias_base_el;
    uint32_t res_base_el;
    uint32_t bias_stride_c;
    uint32_t out_stride_c;
    uint32_t out_stride_x;
    uint32_t out_stride_y;
    uint32_t res_stride_c;
    uint32_t res_stride_x;
    uint32_t res_stride_y;
    uint32_t k_total;
    uint32_t m_total;
    uint32_t _pad0;
    uint32_t _pad1;
};
static_assert(sizeof(NativeMpsConv2dPushParams) == 128u, "NativeMpsConv2dPushParams ABI size");

struct NativeMpsConv2dDispatchInput {
    const uint8_t *buf26       = nullptr;
    size_t         buf26_len   = 0u;
    const uint8_t *buf23       = nullptr;
    size_t         buf23_len   = 0u;
    uint32_t       orig_grid_y = 0u;
    uint32_t       orig_grid_z = 0u;
    uint64_t       src_va = 0u,  src_off = 0u,  src_len = 0u;
    uint64_t       wt_va = 0u,   wt_off = 0u,   wt_len = 0u;
    uint64_t       out_va = 0u,  out_off = 0u,  out_len = 0u;
    uint64_t       bias_va = 0u, bias_off = 0u, bias_len = 0u;
    uint64_t       res_va = 0u,  res_off = 0u,  res_len = 0u;
    bool           out_read_only = false;
    bool           allow_small   = false;
};

struct NativeMpsConv2dDispatchPlan {
    std::string               variant_name;
    NativeMpsConv2dPushParams push = {};
    uint32_t                  groups[3]  = {0u, 0u, 0u};
    uint32_t                  threads[3] = {128u, 1u, 1u};
    bool                      split_bf16 = true;
    uint32_t                  conv_path  = 0u;
    uint32_t                  epilogue   = 0u;
    uint64_t                  src_effective_va  = 0u;
    uint64_t                  wt_effective_va   = 0u;
    uint64_t                  out_effective_va  = 0u;
    uint64_t                  bias_effective_va = 0u;
    uint64_t                  res_effective_va  = 0u;
};

/* Returns true iff `func_name` matches `AMDConvolution::ndArrayConvolution2DAMD_NHWC`
 * (raw or Itanium-mangled). */
bool native_ai_wmma_is_mps_conv2d_name(const std::string &func_name);

/* Policy for MPSGraph FP32 NHWC Conv2D WMMA:
 *  - Default ON (3-term BF16 split) outside WindowServer; always OFF in WindowServer.
 *  - `GARNET_MPS_WMMA=0` disables; `GARNET_MPS_WMMA=2`/`fast`/`bf16` selects 1-pass BF16.
 *  - `GARNET_MPS_FP32_MODE=exact` disables split FP32 Conv2D back to exact original FP32 shader. */
NativeMpsConv2dMode native_ai_wmma_mps_conv2d_mode(bool is_windowserver,
                                                   const char *mps_wmma_env,
                                                   const char *fp32_mode_env);

/* Fail-closed runtime parameter validation, VA bounds/aliasing checks, and 128B PC + grid planner. */
bool native_ai_wmma_plan_mps_conv2d_dispatch(const NativeMpsConv2dProof &proof,
                                             NativeMpsConv2dMode mode,
                                             const gm_native_gpu_profile_t &profile,
                                             const NativeMpsConv2dDispatchInput &in,
                                             NativeMpsConv2dDispatchPlan &out_plan);

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_AI_WMMA_H */
