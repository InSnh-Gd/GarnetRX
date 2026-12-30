/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_mtl_apps_state.h - Pure C++ validation, specialization hashing,
 * NoCopy buffer policy, Metal 4 tensor/counter/GEMM planning, and MetalFX
 * FSR 3.1.6 validation helpers for the M5 Real-App Direct-Run Bridge.
 *
 * Intentionally free of Objective-C, Darwin, and Mesa headers so every
 * validation path is exhaustively unit-tested on Linux under ASan+UBSan.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_MTL_APPS_STATE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_MTL_APPS_STATE_H

#include "gm_native_ai_wmma.h"
#include "gm_native_mtl4.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gm::native { struct NativeMlxWmmaCompileDesc; }

namespace gm::native::mtl {

inline constexpr uint32_t kMaxFuncConstantDataBytes = 32u;
inline constexpr uint32_t kMaxFuncConstantsPerFn    = 1024u;
inline constexpr uint32_t kMaxMtl4CounterHeapCount  = 65536u;
inline constexpr uint32_t kMaxFxDimension           = 16384u;

/* Mirrors nm::air::NM_AIR_FC_* without including NativeMetal-AMD headers. */
enum class AirFcBaseType : uint32_t {
    Bool   = 1u,
    Int8   = 2u,
    UInt8  = 3u,
    Int16  = 4u,
    UInt16 = 5u,
    Int32  = 6u,
    UInt32 = 7u,
    Int64  = 8u,
    UInt64 = 9u,
    Half   = 10u,
    Float  = 11u,
    BFloat = 12u,
};

struct FuncConstValue {
    uint32_t index    = 0u;
    uint32_t air_type = 0u; /* (base & 0xFF) | ((comps & 0xFF) << 8) */
    uint32_t size     = 0u;
    uint8_t  data[kMaxFuncConstantDataBytes] = {};
};

struct AirFuncConstDecl {
    uint32_t    index    = 0u;
    std::string name;
    bool        required = false;
};

struct Mtl4TensorCreateInput {
    uint32_t        rank         = 0u;
    uint64_t        extents[kNativeMtl4TensorMaxRank] = {};
    uint64_t        elem_strides[kNativeMtl4TensorMaxRank] = {};
    bool            has_strides  = false;
    int64_t         mtl_data_type = 0; /* Apple MTLTensorDataType / MTLDataType */
    uint64_t        base_gpu_va  = 0ull;
    uint64_t        buffer_bytes = 0ull;
    uint64_t        offset_bytes = 0ull;
};

struct Mtl4CounterHeapSpec {
    uint64_t type  = 0ull; /* 0 = Invalid, 1 = Timestamp (Apple MTL4CounterHeapType) */
    uint64_t count = 0ull;
};

struct FxScalerConfig {
    uint32_t input_width   = 0u;
    uint32_t input_height  = 0u;
    uint32_t output_width  = 0u;
    uint32_t output_height = 0u;
    uint64_t color_fmt     = 0ull; /* Apple MTLPixelFormat */
    uint64_t depth_fmt     = 0ull;
    uint64_t motion_fmt    = 0ull;
    uint64_t output_fmt    = 0ull;
    bool     is_interpolator = false;
};

/* Map Apple MTLDataType (scalar & vec2/3/4 numeric values) -> NM_AIR_FC encoded type & byte size.
 * Returns false for unknown/unsupported types (structs, textures, pointers, matrices). */
bool mtl_data_type_to_air_fc(uint64_t mtl_data_type,
                             uint32_t &out_air_type,
                             uint32_t &out_byte_size);

/* Compute deterministic 64-bit hash over sorted function constant bindings. */
uint64_t compute_func_constants_hash(const std::vector<FuncConstValue> &fcs);

/* Filter out undeclared constants (per Metal spec, extra values not referenced by the
 * function are ignored), sort + deduplicate (last wins) by index, and validate every
 * required AIR function constant is supplied. Fails closed on missing required FC or oversized list. */
bool finalize_and_validate_func_constants(const std::vector<AirFuncConstDecl> &decls,
                                          std::vector<FuncConstValue> &inout_values,
                                          std::string &out_error);

/* Return true if index is declared by the AIR function's constant metadata. */
bool is_declared_func_constant_index(const std::vector<AirFuncConstDecl> &decls,
                                     uint32_t index);

/* Resolve a named function constant against AIR metadata declarations. */
bool resolve_named_func_constant_index(const std::vector<AirFuncConstDecl> &decls,
                                       const std::string &name,
                                       uint32_t &out_index);

/* Validate newBufferWithBytesNoCopy:length:options:deallocator: parameters. */
bool validate_nocopy_buffer_params(const void *pointer,
                                   uint64_t length,
                                   uint64_t max_device_bytes,
                                   std::string &out_error);

/* Map Apple MTLTensorDataType (matching Metal/MTLTensor.h) -> element bit width.
 * Returns 0 for unknown/unsupported data types (e.g. FP8 not in macOS 26 SDK). */
uint32_t mtl_tensor_data_type_bits(int64_t mtl_tensor_data_type);

struct Mtl4MatmulGrid {
    uint32_t tile_m = 0;
    uint32_t tile_n = 0;
    uint32_t simdgroups = 0;
    uint8_t dtype_tag = 0;
    bool output_fp32 = false;

    bool matches(const NativeWmmaPushParams &push, uint32_t kernel_threads,
                 uint64_t groups_x, uint64_t groups_y, uint64_t local_x) const;
};

bool plan_mtl4_wmma(const NativeMlxWmmaCompileDesc &kernel,
                    const NativeTensorGpuDescriptor &a, const NativeTensorGpuDescriptor &b,
                    const NativeTensorGpuDescriptor &c, int64_t type_a, int64_t type_b,
                    int64_t type_c, NativeWmmaPushParams &push, uint32_t &threads);

bool mtl4_tensor_layout(const Mtl4TensorCreateInput &in,
                        NativeTensorGpuDescriptor &out_desc,
                        uint64_t &out_span,
                        std::string &out_error);

/* Validate & construct a 272-byte NativeTensorGpuDescriptor from Metal 4 descriptor fields. */
bool validate_mtl4_tensor_create(const Mtl4TensorCreateInput &in,
                                 NativeTensorGpuDescriptor &out_desc,
                                 uint64_t &out_effective_offset,
                                 std::string &out_error);

/* Validate Metal 4 counter heap creation (supports timestamp heaps; fails closed on invalid). */
bool validate_mtl4_counter_heap(const Mtl4CounterHeapSpec &spec,
                                uint64_t &out_byte_size,
                                std::string &out_error);

/* Validate MetalFX TemporalScaler / FrameInterpolator descriptor dimensions & formats. */
bool validate_fx_scaler_config(const FxScalerConfig &cfg, std::string &out_error);

/* Validate FSR 3.1.6 dispatch grid dims (div_up with bounds). */
bool compute_fx_groups_2d(uint32_t width,
                          uint32_t height,
                          uint32_t tile_x,
                          uint32_t tile_y,
                          uint32_t out_groups[3]);

/* Map NativeWmmaDtype -> canonical integer tag matching gm_wmma_gemm_dtype (0..5), or 0xFF. */
uint8_t wmma_dtype_to_meta_enum(NativeWmmaDtype dtype);

/* Honest capability query for M5 Real-App bridge: delegates to the single shared
 * eval_supports_gpu_family() helper in gm_native_mtl_state.h so supportsFamily:,
 * supportsMetal3, and supportsMac2 never drift (Apple* always false; Metal4 always
 * false in WindowServer; GARNET_NATIVE_CAP_OVERRIDE=1 is diagnostic-only). */
bool supports_gpu_family_m5_apps(int64_t mtl_gpu_family);

/* Build a compact deterministic string key for MSL source caching. */
uint64_t hash_msl_source_key(const std::string &source,
                             uint64_t language_version,
                             bool fast_math_enabled);

} // namespace gm::native::mtl

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_MTL_APPS_STATE_H */
