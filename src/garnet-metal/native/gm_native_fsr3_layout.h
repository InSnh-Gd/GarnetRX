/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_fsr3_layout.h - Pure-native, zero-Vulkan, zero-SPIR-V FSR 3.1.6
 * binding metadata codec and GFX12 PM4 dispatch planner over GMNIRB1 bundles.
 *
 * Replaces runtime SPIR-V reflection (garnet_fsr3_reflect.c) on the pure-native
 * cutting-edge track: build-time baking stores serialized NIR (ClassB_Fx) and
 * GMFL1 binding metadata (ClassB_FxMeta) in one SHA-256-verified GMNIRB1 file.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_FSR3_LAYOUT_H
#define GARNET_METAL_NATIVE_GM_NATIVE_FSR3_LAYOUT_H

#include "gm_native_nir_bundle.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gm::native {

inline constexpr uint32_t kNativeFsr3MaxBindings = 64u;
inline constexpr uint32_t kNativeFsr3BindingNameMax = 96u;
inline constexpr uint32_t kNativeFsr3MaxGroupsPerDim = 65535u;

enum class NativeFsr3Effect : uint32_t {
    Upscaler      = 0u,
    OpticalFlow   = 1u,
    Interpolation = 2u,
};

enum class NativeFsr3DescKind : uint8_t {
    Unknown       = 0u,
    UniformBuffer = 1u,
    Sampler       = 2u,
    SampledImage  = 3u,
    StorageImage  = 4u,
    StorageBuffer = 5u,
};

enum class NativeFsr3ImageFormat : uint8_t {
    Undefined  = 0u,
    Rgba32f    = 1u,
    Rgba16f    = 2u,
    R32f       = 3u,
    Rgba8Unorm = 4u,
    Rg16f      = 5u,
    R16f       = 6u,
    Rg8Unorm   = 7u,
    R8Unorm    = 8u,
    Rg16Sint   = 9u,
    R32Uint    = 10u,
    R8Uint     = 11u,
};

struct NativeFsr3Binding {
    uint32_t              slot = 0u;
    NativeFsr3DescKind    kind = NativeFsr3DescKind::Unknown;
    NativeFsr3ImageFormat storage_format = NativeFsr3ImageFormat::Undefined;
    uint32_t              constant_bytes = 0u;
    char                  name[kNativeFsr3BindingNameMax] = {};
};

struct NativeFsr3Layout {
    uint32_t          local_size[3] = {0u, 0u, 0u};
    uint32_t          required_subgroup_size = 0u; /* 0 (default), 32, or 64 */
    uint32_t          binding_count = 0u;
    NativeFsr3Binding bindings[kNativeFsr3MaxBindings] = {};
};

struct NativeFsr3Selection {
    std::string nir_entry_name;  /* "fsr3:{u,o,i}:<pass>:<hex_opts>" (< 48B TOC limit) */
    std::string meta_entry_name; /* "fsr3m:{u,o,i}:<pass>:<hex_opts>" (< 48B TOC limit) */
    uint64_t    variant_key = 0u;
    uint32_t    required_subgroup_size = 0u;
};

struct NativeFsr3DispatchPlan {
    std::string            nir_entry_name;
    uint64_t               variant_key = 0u;
    uint32_t               groups[3] = {0u, 0u, 0u};
    uint32_t               required_subgroup_size = 0u;
    const Gmnirb1EntryView *nir_entry = nullptr;
    NativeFsr3Layout       layout = {};
};

/* Deterministically map (effect, pass, options) -> canonical GMNIRB1 entry keys.
 * Enforces exact FSR 3.1.6 pass/option bounds (fail-closed on unknown passes/bits). */
bool native_fsr3_select(NativeFsr3Effect effect,
                        uint32_t pass,
                        uint32_t options,
                        NativeFsr3Selection &out_sel);

/* Kernels that belong to MetalFX but not to the FidelityFX SDK. They use the same
 * binding banks and live in the same bundle. */
enum class NativeFxKernel : uint32_t {
    FrameUi         = 0u, /* t0 UI, u64 frame (read and written) */
    SpatialDenoise  = 1u, /* cb128, t0..t8, u64 */
    TemporalDenoise = 2u, /* cb128, t0..t6, linear sampler 193, u64 colour, u65 geometry */
    Clear           = 3u, /* cb128 raw texel, u64 */
    Convert         = 4u, /* cb128 NativeFxConvertParams, t0, u64 */
};
inline constexpr uint32_t kNativeFxKernelCount = 5u;

struct NativeFxConvertParams {
    uint32_t encode_srgb = 0u;
    uint32_t reserved[3] = {};
};

bool native_fx_kernel_select(NativeFxKernel kernel, NativeFsr3Selection &out_sel);

/* Encode/decode NativeFsr3Layout to/from compact little-endian GMFL1 payload
 * (zero SPIR-V magic, deterministic byte layout, strict bounds validation). */
bool native_fsr3_encode_layout(const NativeFsr3Layout &layout, std::vector<uint8_t> &out_bytes);
bool native_fsr3_decode_layout(const uint8_t *data, size_t size, NativeFsr3Layout &out_layout);

/* Plan a zero-SPIR-V, zero-Vulkan FSR 3.1.6 GFX12 compute pass from a verified GMNIRB1 bundle.
 * `optical_search_wave` (0/32/64) overrides subgroup size for OpticalFlow search pass 4. */
bool native_fsr3_plan_dispatch(const Gmnirb1Bundle &bundle,
                               NativeFsr3Effect effect,
                               uint32_t pass,
                               uint32_t options,
                               const uint32_t groups[3],
                               uint32_t optical_search_wave,
                               NativeFsr3DispatchPlan &out_plan);

/* Same checks as native_fsr3_plan_dispatch for one NativeFxKernel. */
bool native_fx_plan_kernel(const Gmnirb1Bundle &bundle,
                           NativeFxKernel kernel,
                           const uint32_t groups[3],
                           NativeFsr3DispatchPlan &out_plan);

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_FSR3_LAYOUT_H */
