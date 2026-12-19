/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m5_apps_state.cpp - Offline ASan+UBSan unit tests for
 * gm_native_mtl_apps_state.{h,cpp} (Function Constants validation & hashing,
 * NoCopy buffer policy, Metal 4 tensor/counter validation, MetalFX FSR 3.1.6
 * config & grid math, MLX WMMA enum mapping, honest family audit, MSL cache key).
 */
#include "native/gm_native_mtl_apps_state.h"
#include "native/gm_native_mtl_state.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace gm::native;
using namespace gm::native::mtl;

static void test_mtl_data_type_mapping() {
    uint32_t air = 0u, sz = 0u;
    assert(mtl_data_type_to_air_fc(3ull, air, sz) && sz == 4u);   /* float */
    assert(mtl_data_type_to_air_fc(6ull, air, sz) && sz == 16u);  /* float4 */
    assert(mtl_data_type_to_air_fc(16ull, air, sz) && sz == 2u);  /* half */
    assert(mtl_data_type_to_air_fc(29ull, air, sz) && sz == 4u);  /* int */
    assert(mtl_data_type_to_air_fc(33ull, air, sz) && sz == 4u);  /* uint */
    assert(mtl_data_type_to_air_fc(53ull, air, sz) && sz == 1u);  /* bool */
    assert(mtl_data_type_to_air_fc(81ull, air, sz) && sz == 8u);  /* long */
    assert(mtl_data_type_to_air_fc(88ull, air, sz) && sz == 32u); /* ulong4 */
    assert(mtl_data_type_to_air_fc(121ull, air, sz) && sz == 2u); /* bfloat */

    /* Unknown / unsupported types fail closed. */
    assert(!mtl_data_type_to_air_fc(0ull, air, sz));
    assert(!mtl_data_type_to_air_fc(1ull, air, sz));   /* struct */
    assert(!mtl_data_type_to_air_fc(58ull, air, sz));  /* texture */
    assert(!mtl_data_type_to_air_fc(9999ull, air, sz));
}

static void test_func_constants_validation_and_hashing() {
    std::vector<AirFuncConstDecl> decls = {
        {7u, "kInc", true},
        {10u, "kHasBatch", false},
    };
    std::string err;

    /* Missing required FC index 7 must fail closed. */
    std::vector<FuncConstValue> missing;
    assert(!finalize_and_validate_func_constants(decls, missing, err));
    assert(!err.empty());

    /* Supplying required FC index 7 succeeds and deduplicates deterministically. */
    FuncConstValue v1{};
    v1.index = 7u;
    v1.air_type = 7u;
    v1.size = 4u;
    const uint32_t three = 3u;
    std::memcpy(v1.data, &three, 4u);

    FuncConstValue v2 = v1;
    const uint32_t seven = 7u;
    std::memcpy(v2.data, &seven, 4u);

    std::vector<FuncConstValue> dup = {v1, v2};
    assert(finalize_and_validate_func_constants(decls, dup, err));
    assert(dup.size() == 1u);
    uint32_t got = 0u;
    std::memcpy(&got, dup[0].data, 4u);
    assert(got == 7u);

    /* Hashing is order-independent and distinguishes distinct values. */
    FuncConstValue vOpt{};
    vOpt.index = 10u;
    vOpt.air_type = 1u;
    vOpt.size = 1u;
    vOpt.data[0] = 1u;

    const uint64_t h1 = compute_func_constants_hash({v1, vOpt});
    const uint64_t h2 = compute_func_constants_hash({vOpt, v1});
    const uint64_t h3 = compute_func_constants_hash({v2, vOpt});
    assert(h1 != 0ull && h1 == h2 && h1 != h3);
    assert(compute_func_constants_hash({}) == 0ull);

    /* Named constant resolution. */
    uint32_t idx = 0u;
    assert(resolve_named_func_constant_index(decls, "kInc", idx) && idx == 7u);
    assert(!resolve_named_func_constant_index(decls, "kUnknown", idx));
    assert(!resolve_named_func_constant_index(decls, "", idx));

    /* Oversized data size rejected fail-closed. */
    FuncConstValue bad = v1;
    bad.size = kMaxFuncConstantDataBytes + 1u;
    std::vector<FuncConstValue> badVec = {bad};
    assert(!finalize_and_validate_func_constants(decls, badVec, err));
}

static void test_nocopy_buffer_validation() {
    uint8_t dummy[4096] = {};
    std::string err;
    assert(validate_nocopy_buffer_params(dummy, sizeof(dummy), 1024ull * 1024ull, err));
    assert(!validate_nocopy_buffer_params(nullptr, 4096ull, 1024ull * 1024ull, err));
    assert(!validate_nocopy_buffer_params(dummy, 0ull, 1024ull * 1024ull, err));
    assert(!validate_nocopy_buffer_params(dummy, 2ull * 1024ull * 1024ull, 1024ull * 1024ull, err));
}

static void test_mtl4_tensor_and_counter_heap() {
    assert(mtl_tensor_data_type_bits(16) == 16u);  /* Float16 */
    assert(mtl_tensor_data_type_bits(121) == 16u); /* BFloat16 */
    assert(mtl_tensor_data_type_bits(3) == 32u);   /* Float32 */
    assert(mtl_tensor_data_type_bits(45) == 8u);   /* Int8 */
    assert(mtl_tensor_data_type_bits(49) == 8u);   /* UInt8 */
    assert(mtl_tensor_data_type_bits(0) == 0u);

    Mtl4TensorCreateInput in{};
    in.rank = 2u;
    in.extents[0] = 64u;
    in.extents[1] = 32u;
    in.has_strides = true;
    in.elem_strides[0] = 32u;
    in.elem_strides[1] = 1u;
    in.mtl_data_type = 16; /* Float16 */
    in.base_gpu_va = 0x100000ull;
    in.buffer_bytes = 64u * 32u * 2u;
    in.offset_bytes = 0ull;

    NativeTensorGpuDescriptor desc{};
    uint64_t effOff = 999ull;
    std::string err;
    assert(validate_mtl4_tensor_create(in, desc, effOff, err));
    assert(effOff == 0ull);
    assert(desc.rank == 2u);
    assert(desc.element_bytes == 2u);
    assert(desc.address == 0x100000ull);
    assert(desc.byte_strides[0] == 64ull);

    /* Insufficient backing buffer fails closed. */
    in.buffer_bytes = 128u;
    assert(!validate_mtl4_tensor_create(in, desc, effOff, err));

    /* Invalid offset fails closed. */
    in.buffer_bytes = 64u * 32u * 2u;
    in.offset_bytes = in.buffer_bytes;
    assert(!validate_mtl4_tensor_create(in, desc, effOff, err));

    /* Unsupported FP8 dataType fails closed. */
    in.offset_bytes = 0ull;
    in.mtl_data_type = 999;
    assert(!validate_mtl4_tensor_create(in, desc, effOff, err));

    /* Counter heap validation (Apple MTL4CounterHeapType: 0 = Invalid, 1 = Timestamp). */
    uint64_t heapBytes = 0ull;
    assert(validate_mtl4_counter_heap({1ull, 64ull}, heapBytes, err) && heapBytes == 512ull);
    assert(!validate_mtl4_counter_heap({1ull, 0ull}, heapBytes, err));
    assert(!validate_mtl4_counter_heap({1ull, kMaxMtl4CounterHeapCount + 1u}, heapBytes, err));
    assert(!validate_mtl4_counter_heap({0ull, 16ull}, heapBytes, err)); /* Invalid type rejected */
    assert(!validate_mtl4_counter_heap({2ull, 16ull}, heapBytes, err)); /* Unknown type rejected */
}

static void test_fx_scaler_and_groups() {
    FxScalerConfig cfg{};
    cfg.input_width = 960u;
    cfg.input_height = 540u;
    cfg.output_width = 1920u;
    cfg.output_height = 1080u;
    cfg.color_fmt = 115ull;  /* RGBA16Float */
    cfg.depth_fmt = 55ull;   /* R32Float */
    cfg.motion_fmt = 65ull;  /* RG16Float */
    cfg.output_fmt = 115ull; /* RGBA16Float */
    std::string err;
    assert(validate_fx_scaler_config(cfg, err));

    /* Downscaling rejected fail-closed. */
    FxScalerConfig down = cfg;
    down.output_width = 640u;
    assert(!validate_fx_scaler_config(down, err));

    /* Unsupported pixel format rejected fail-closed. */
    FxScalerConfig badFmt = cfg;
    badFmt.color_fmt = 1ull;
    assert(!validate_fx_scaler_config(badFmt, err));

    /* Zero/huge dims rejected fail-closed. */
    FxScalerConfig zeroDim = cfg;
    zeroDim.input_width = 0u;
    assert(!validate_fx_scaler_config(zeroDim, err));

    uint32_t g[3] = {};
    assert(compute_fx_groups_2d(1920u, 1080u, 8u, 8u, g));
    assert(g[0] == 240u && g[1] == 135u && g[2] == 1u);
    assert(compute_fx_groups_2d(17u, 19u, 8u, 8u, g));
    assert(g[0] == 3u && g[1] == 3u && g[2] == 1u);
    assert(!compute_fx_groups_2d(0u, 16u, 8u, 8u, g));
}

static void test_wmma_enum_family_and_msl_key() {
    assert(wmma_dtype_to_meta_enum(NativeWmmaDtype::Fp16) == 0u);
    assert(wmma_dtype_to_meta_enum(NativeWmmaDtype::Bf16) == 1u);
    assert(wmma_dtype_to_meta_enum(NativeWmmaDtype::Int8) == 2u);
    assert(wmma_dtype_to_meta_enum(NativeWmmaDtype::Uint8) == 3u);
    assert(wmma_dtype_to_meta_enum(NativeWmmaDtype::Fp8E4m3) == 4u);
    assert(wmma_dtype_to_meta_enum(NativeWmmaDtype::Fp8E5m2) == 5u);
    assert(wmma_dtype_to_meta_enum(NativeWmmaDtype::None) == 0xFFu);

    /* Honest capability query: single shared helper parity (no drift). */
    const int64_t kFamilies[] = {
        1001, 1006, 1009, 1010, 2001, 2002, 3001, 3003, 4001, 4002, 5001, 5002, 9999,
    };
    const NativeCapabilityMatrix defCaps = default_native_capability_matrix();
    for (int64_t fam : kFamilies) {
        assert(!supports_gpu_family_m5_apps(fam));
        assert(supports_gpu_family_m5_apps(fam) == eval_supports_gpu_family(fam, defCaps, nullptr));
    }

    const uint64_t k1 = hash_msl_source_key("kernel void a(){}", 0x30001ull, true);
    const uint64_t k2 = hash_msl_source_key("kernel void a(){}", 0x30001ull, true);
    const uint64_t k3 = hash_msl_source_key("kernel void a(){}", 0x30001ull, false);
    const uint64_t k4 = hash_msl_source_key("kernel void b(){}", 0x30001ull, true);
    assert(k1 != 0ull && k1 == k2 && k1 != k3 && k1 != k4);
}

int main() {
    test_mtl_data_type_mapping();
    test_func_constants_validation_and_hashing();
    test_nocopy_buffer_validation();
    test_mtl4_tensor_and_counter_heap();
    test_fx_scaler_and_groups();
    test_wmma_enum_family_and_msl_key();
    std::printf("test_native_m5_apps_state: ALL 6 TEST SUITES PASS\n");
    return 0;
}
