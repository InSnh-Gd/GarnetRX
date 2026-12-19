/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 */
#include "gm_native_mtl_apps_state.h"
#include "gm_native_mtl_state.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <unordered_map>

namespace gm::native::mtl {

namespace {

constexpr uint32_t make_fc_type(AirFcBaseType base, uint32_t comps) {
    return (static_cast<uint32_t>(base) & 0xFFu) | ((comps & 0xFFu) << 8u);
}

/* FNV-1a 64-bit mixing helper (deterministic across platforms). */
inline uint64_t fnv1a_update(uint64_t h, const void *data, size_t len) {
    const auto *p = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(p[i]);
        h *= 1099511628211ull;
    }
    return h;
}

bool is_supported_fx_color_fmt(uint64_t fmt) {
    /* Apple MTLPixelFormat values:
     *   BGRA8Unorm=80, BGRA8Unorm_sRGB=81, RGBA8Unorm=70, RGBA8Unorm_sRGB=71,
     *   RGB10A2Unorm=90, RG11B10Float=92, RGBA16Float=115, RGBA32Float=125. */
    switch (fmt) {
    case 70ull: case 71ull:
    case 80ull: case 81ull:
    case 90ull: case 92ull:
    case 115ull: case 125ull:
        return true;
    default:
        return false;
    }
}

bool is_supported_fx_depth_fmt(uint64_t fmt) {
    /* R16Float=25, R32Float=55, Depth16Unorm=250, Depth32Float=252, Depth32Float_Stencil8=260. */
    switch (fmt) {
    case 25ull: case 55ull:
    case 250ull: case 252ull: case 260ull:
        return true;
    default:
        return false;
    }
}

bool is_supported_fx_motion_fmt(uint64_t fmt) {
    /* RG16Float=65, RG32Float=105, RGBA16Float=115. */
    switch (fmt) {
    case 65ull: case 105ull: case 115ull:
        return true;
    default:
        return false;
    }
}

} // namespace

bool mtl_data_type_to_air_fc(uint64_t mtl_data_type,
                             uint32_t &out_air_type,
                             uint32_t &out_byte_size) {
    out_air_type = 0u;
    out_byte_size = 0u;

    /* Exact numeric values from Apple <Metal/MTLArgument.h> MTLDataType enum.
     * Verified with static_assert in gm_native_objc_compiler.mm on macOS. */
    switch (mtl_data_type) {
    case 3ull:  out_air_type = make_fc_type(AirFcBaseType::Float, 1u);  out_byte_size = 4u;  return true;
    case 4ull:  out_air_type = make_fc_type(AirFcBaseType::Float, 2u);  out_byte_size = 8u;  return true;
    case 5ull:  out_air_type = make_fc_type(AirFcBaseType::Float, 3u);  out_byte_size = 12u; return true;
    case 6ull:  out_air_type = make_fc_type(AirFcBaseType::Float, 4u);  out_byte_size = 16u; return true;

    case 16ull: out_air_type = make_fc_type(AirFcBaseType::Half, 1u);   out_byte_size = 2u;  return true;
    case 17ull: out_air_type = make_fc_type(AirFcBaseType::Half, 2u);   out_byte_size = 4u;  return true;
    case 18ull: out_air_type = make_fc_type(AirFcBaseType::Half, 3u);   out_byte_size = 6u;  return true;
    case 19ull: out_air_type = make_fc_type(AirFcBaseType::Half, 4u);   out_byte_size = 8u;  return true;

    case 29ull: out_air_type = make_fc_type(AirFcBaseType::Int32, 1u);  out_byte_size = 4u;  return true;
    case 30ull: out_air_type = make_fc_type(AirFcBaseType::Int32, 2u);  out_byte_size = 8u;  return true;
    case 31ull: out_air_type = make_fc_type(AirFcBaseType::Int32, 3u);  out_byte_size = 12u; return true;
    case 32ull: out_air_type = make_fc_type(AirFcBaseType::Int32, 4u);  out_byte_size = 16u; return true;

    case 33ull: out_air_type = make_fc_type(AirFcBaseType::UInt32, 1u); out_byte_size = 4u;  return true;
    case 34ull: out_air_type = make_fc_type(AirFcBaseType::UInt32, 2u); out_byte_size = 8u;  return true;
    case 35ull: out_air_type = make_fc_type(AirFcBaseType::UInt32, 3u); out_byte_size = 12u; return true;
    case 36ull: out_air_type = make_fc_type(AirFcBaseType::UInt32, 4u); out_byte_size = 16u; return true;

    case 37ull: out_air_type = make_fc_type(AirFcBaseType::Int16, 1u);  out_byte_size = 2u;  return true;
    case 38ull: out_air_type = make_fc_type(AirFcBaseType::Int16, 2u);  out_byte_size = 4u;  return true;
    case 39ull: out_air_type = make_fc_type(AirFcBaseType::Int16, 3u);  out_byte_size = 6u;  return true;
    case 40ull: out_air_type = make_fc_type(AirFcBaseType::Int16, 4u);  out_byte_size = 8u;  return true;

    case 41ull: out_air_type = make_fc_type(AirFcBaseType::UInt16, 1u); out_byte_size = 2u;  return true;
    case 42ull: out_air_type = make_fc_type(AirFcBaseType::UInt16, 2u); out_byte_size = 4u;  return true;
    case 43ull: out_air_type = make_fc_type(AirFcBaseType::UInt16, 3u); out_byte_size = 6u;  return true;
    case 44ull: out_air_type = make_fc_type(AirFcBaseType::UInt16, 4u); out_byte_size = 8u;  return true;

    case 45ull: out_air_type = make_fc_type(AirFcBaseType::Int8, 1u);   out_byte_size = 1u;  return true;
    case 46ull: out_air_type = make_fc_type(AirFcBaseType::Int8, 2u);   out_byte_size = 2u;  return true;
    case 47ull: out_air_type = make_fc_type(AirFcBaseType::Int8, 3u);   out_byte_size = 3u;  return true;
    case 48ull: out_air_type = make_fc_type(AirFcBaseType::Int8, 4u);   out_byte_size = 4u;  return true;

    case 49ull: out_air_type = make_fc_type(AirFcBaseType::UInt8, 1u);  out_byte_size = 1u;  return true;
    case 50ull: out_air_type = make_fc_type(AirFcBaseType::UInt8, 2u);  out_byte_size = 2u;  return true;
    case 51ull: out_air_type = make_fc_type(AirFcBaseType::UInt8, 3u);  out_byte_size = 3u;  return true;
    case 52ull: out_air_type = make_fc_type(AirFcBaseType::UInt8, 4u);  out_byte_size = 4u;  return true;

    case 53ull: out_air_type = make_fc_type(AirFcBaseType::Bool, 1u);   out_byte_size = 1u;  return true;
    case 54ull: out_air_type = make_fc_type(AirFcBaseType::Bool, 2u);   out_byte_size = 2u;  return true;
    case 55ull: out_air_type = make_fc_type(AirFcBaseType::Bool, 3u);   out_byte_size = 3u;  return true;
    case 56ull: out_air_type = make_fc_type(AirFcBaseType::Bool, 4u);   out_byte_size = 4u;  return true;

    case 81ull: out_air_type = make_fc_type(AirFcBaseType::Int64, 1u);  out_byte_size = 8u;  return true;
    case 82ull: out_air_type = make_fc_type(AirFcBaseType::Int64, 2u);  out_byte_size = 16u; return true;
    case 83ull: out_air_type = make_fc_type(AirFcBaseType::Int64, 3u);  out_byte_size = 24u; return true;
    case 84ull: out_air_type = make_fc_type(AirFcBaseType::Int64, 4u);  out_byte_size = 32u; return true;

    case 85ull: out_air_type = make_fc_type(AirFcBaseType::UInt64, 1u); out_byte_size = 8u;  return true;
    case 86ull: out_air_type = make_fc_type(AirFcBaseType::UInt64, 2u); out_byte_size = 16u; return true;
    case 87ull: out_air_type = make_fc_type(AirFcBaseType::UInt64, 3u); out_byte_size = 24u; return true;
    case 88ull: out_air_type = make_fc_type(AirFcBaseType::UInt64, 4u); out_byte_size = 32u; return true;

    case 121ull: out_air_type = make_fc_type(AirFcBaseType::BFloat, 1u); out_byte_size = 2u; return true;
    case 122ull: out_air_type = make_fc_type(AirFcBaseType::BFloat, 2u); out_byte_size = 4u; return true;
    case 123ull: out_air_type = make_fc_type(AirFcBaseType::BFloat, 3u); out_byte_size = 6u; return true;
    case 124ull: out_air_type = make_fc_type(AirFcBaseType::BFloat, 4u); out_byte_size = 8u; return true;

    default:
        return false;
    }
}

uint64_t compute_func_constants_hash(const std::vector<FuncConstValue> &fcs) {
    if (fcs.empty())
        return 0ull;
    std::vector<FuncConstValue> sorted = fcs;
    std::sort(sorted.begin(), sorted.end(), [](const FuncConstValue &a, const FuncConstValue &b) {
        return a.index < b.index;
    });
    uint64_t h = 14695981039346656037ull;
    for (const auto &fc : sorted) {
        h = fnv1a_update(h, &fc.index, sizeof(fc.index));
        h = fnv1a_update(h, &fc.air_type, sizeof(fc.air_type));
        const uint32_t sz = std::min<uint32_t>(fc.size, kMaxFuncConstantDataBytes);
        h = fnv1a_update(h, &sz, sizeof(sz));
        h = fnv1a_update(h, fc.data, sz);
    }
    return h ? h : 1ull;
}

bool finalize_and_validate_func_constants(const std::vector<AirFuncConstDecl> &decls,
                                          std::vector<FuncConstValue> &inout_values,
                                          std::string &out_error) {
    if (inout_values.size() > kMaxFuncConstantsPerFn) {
        out_error = "function constant count exceeds limit";
        return false;
    }

    std::unordered_map<uint32_t, FuncConstValue> by_index;
    for (auto &v : inout_values) {
        if (v.size == 0u || v.size > kMaxFuncConstantDataBytes) {
            out_error = "function constant byte size out of bounds";
            return false;
        }
        /* Zero trailing bytes for deterministic hashing. */
        if (v.size < kMaxFuncConstantDataBytes) {
            std::memset(v.data + v.size, 0, kMaxFuncConstantDataBytes - v.size);
        }
        by_index[v.index] = v;
    }

    for (const auto &d : decls) {
        if (d.required && by_index.find(d.index) == by_index.end()) {
            out_error = "missing required function constant at index " +
                        std::to_string(d.index) +
                        (d.name.empty() ? std::string{} : (" (" + d.name + ")"));
            return false;
        }
    }

    inout_values.clear();
    inout_values.reserve(by_index.size());
    for (const auto &kv : by_index) {
        inout_values.push_back(kv.second);
    }
    std::sort(inout_values.begin(), inout_values.end(),
              [](const FuncConstValue &a, const FuncConstValue &b) { return a.index < b.index; });
    return true;
}

bool resolve_named_func_constant_index(const std::vector<AirFuncConstDecl> &decls,
                                       const std::string &name,
                                       uint32_t &out_index) {
    if (name.empty())
        return false;
    for (const auto &d : decls) {
        if (d.name == name) {
            out_index = d.index;
            return true;
        }
    }
    return false;
}

bool validate_nocopy_buffer_params(const void *pointer,
                                   uint64_t length,
                                   uint64_t max_device_bytes,
                                   std::string &out_error) {
    if (!pointer) {
        out_error = "newBufferWithBytesNoCopy pointer is null";
        return false;
    }
    if (length == 0ull) {
        out_error = "newBufferWithBytesNoCopy length must be > 0";
        return false;
    }
    if (max_device_bytes > 0ull && length > max_device_bytes) {
        out_error = "newBufferWithBytesNoCopy length exceeds device working set";
        return false;
    }
    return true;
}

uint32_t mtl_tensor_data_type_bits(int64_t mtl_tensor_data_type) {
    /* Apple <Metal/MTLTensor.h> MTLTensorDataType shares numeric values with MTLDataType
     * (verified via static_assert in gm_native_objc_mtl4.mm on macOS 26+). */
    switch (mtl_tensor_data_type) {
    case 3:   /* MTLTensorDataTypeFloat32 */
    case 29:  /* MTLTensorDataTypeInt32 */
    case 33:  /* MTLTensorDataTypeUInt32 */
        return 32u;
    case 16:  /* MTLTensorDataTypeFloat16 */
    case 37:  /* MTLTensorDataTypeInt16 */
    case 41:  /* MTLTensorDataTypeUInt16 */
    case 121: /* MTLTensorDataTypeBFloat16 */
        return 16u;
    case 45:  /* MTLTensorDataTypeInt8 */
    case 49:  /* MTLTensorDataTypeUInt8 */
        return 8u;
    case 136: /* MTLTensorDataTypeInt4 (SDK check in .mm) */
    case 137: /* MTLTensorDataTypeUInt4 */
        return 4u;
    default:
        return 0u;
    }
}

bool validate_mtl4_tensor_create(const Mtl4TensorCreateInput &in,
                                 NativeTensorGpuDescriptor &out_desc,
                                 uint64_t &out_effective_offset,
                                 std::string &out_error) {
    out_desc = {};
    out_effective_offset = 0ull;

    const uint32_t elem_bits = mtl_tensor_data_type_bits(in.mtl_data_type);
    if (elem_bits == 0u) {
        out_error = "unsupported MTLTensorDataType";
        return false;
    }
    if (in.rank == 0u || in.rank > kNativeMtl4TensorMaxRank) {
        out_error = "tensor rank must be in [1, 16]";
        return false;
    }
    if (in.base_gpu_va == 0ull) {
        out_error = "tensor backing buffer GPU VA is zero";
        return false;
    }
    if (in.offset_bytes >= in.buffer_bytes) {
        out_error = "tensor offset exceeds backing buffer length";
        return false;
    }
    const uint64_t remaining = in.buffer_bytes - in.offset_bytes;
    if (in.base_gpu_va > std::numeric_limits<uint64_t>::max() - in.offset_bytes) {
        out_error = "tensor base VA + offset overflow";
        return false;
    }
    const uint64_t eff_va = in.base_gpu_va + in.offset_bytes;
    const uint64_t *strides_ptr = in.has_strides ? in.elem_strides : nullptr;
    if (!native_mtl4_build_tensor_descriptor(
            in.rank, in.extents, strides_ptr, elem_bits, eff_va, remaining, out_desc)) {
        out_error = "tensor descriptor dimensions, alignment, or strides exceed backing buffer";
        return false;
    }
    out_effective_offset = in.offset_bytes;
    return true;
}

bool validate_mtl4_counter_heap(const Mtl4CounterHeapSpec &spec,
                                uint64_t &out_byte_size,
                                std::string &out_error) {
    out_byte_size = 0ull;
    /* Apple MTL4CounterHeapType: 0 = Invalid, 1 = Timestamp. */
    if (spec.type != 1ull) {
        out_error = "unsupported MTL4CounterHeapType (only Timestamp=1 supported)";
        return false;
    }
    if (spec.count == 0ull || spec.count > kMaxMtl4CounterHeapCount) {
        out_error = "counter heap count must be in [1, 65536]";
        return false;
    }
    /* Each resolved timestamp entry is 8 bytes (uint64_t). */
    out_byte_size = spec.count * sizeof(uint64_t);
    return true;
}

bool validate_fx_scaler_config(const FxScalerConfig &cfg, std::string &out_error) {
    if (cfg.input_width == 0u || cfg.input_height == 0u ||
        cfg.output_width == 0u || cfg.output_height == 0u) {
        out_error = "MetalFX dimensions must be > 0";
        return false;
    }
    if (cfg.input_width > kMaxFxDimension || cfg.input_height > kMaxFxDimension ||
        cfg.output_width > kMaxFxDimension || cfg.output_height > kMaxFxDimension) {
        out_error = "MetalFX dimensions exceed 16384";
        return false;
    }
    if (cfg.output_width < cfg.input_width || cfg.output_height < cfg.input_height) {
        out_error = "MetalFX output dimensions must be >= input dimensions";
        return false;
    }
    if (!is_supported_fx_color_fmt(cfg.color_fmt) || !is_supported_fx_color_fmt(cfg.output_fmt)) {
        out_error = "unsupported MetalFX color/output pixel format";
        return false;
    }
    if (!is_supported_fx_depth_fmt(cfg.depth_fmt)) {
        out_error = "unsupported MetalFX depth pixel format";
        return false;
    }
    if (!is_supported_fx_motion_fmt(cfg.motion_fmt)) {
        out_error = "unsupported MetalFX motion vector pixel format";
        return false;
    }
    return true;
}

bool compute_fx_groups_2d(uint32_t width,
                          uint32_t height,
                          uint32_t tile_x,
                          uint32_t tile_y,
                          uint32_t out_groups[3]) {
    if (!out_groups || width == 0u || height == 0u || tile_x == 0u || tile_y == 0u)
        return false;
    if (width > kMaxFxDimension || height > kMaxFxDimension)
        return false;
    out_groups[0] = (width + tile_x - 1u) / tile_x;
    out_groups[1] = (height + tile_y - 1u) / tile_y;
    out_groups[2] = 1u;
    return true;
}

uint8_t wmma_dtype_to_meta_enum(NativeWmmaDtype dtype) {
    switch (dtype) {
    case NativeWmmaDtype::Fp16:    return 0u;
    case NativeWmmaDtype::Bf16:    return 1u;
    case NativeWmmaDtype::Int8:    return 2u;
    case NativeWmmaDtype::Uint8:   return 3u;
    case NativeWmmaDtype::Fp8E4m3: return 4u;
    case NativeWmmaDtype::Fp8E5m2: return 5u;
    default:                       return 0xFFu;
    }
}

bool supports_gpu_family_m5_apps(int64_t mtl_gpu_family) {
    /*
     * Single shared capability evaluator (no drift against supports_gpu_family()).
     * GARNET_NATIVE_CAP_OVERRIDE=1 (default OFF; ignored in WindowServer) is
     * strictly diagnostic-only for isolated real-app gap probing.
     */
    return eval_supports_gpu_family(mtl_gpu_family,
                                    default_native_capability_matrix(),
                                    std::getenv("GARNET_NATIVE_CAP_OVERRIDE"));
}

uint64_t hash_msl_source_key(const std::string &source,
                             uint64_t language_version,
                             bool fast_math_enabled) {
    uint64_t h = 14695981039346656037ull;
    h = fnv1a_update(h, source.data(), source.size());
    h = fnv1a_update(h, &language_version, sizeof(language_version));
    const uint8_t fm = fast_math_enabled ? 1u : 0u;
    h = fnv1a_update(h, &fm, sizeof(fm));
    return h ? h : 1ull;
}

} // namespace gm::native::mtl
