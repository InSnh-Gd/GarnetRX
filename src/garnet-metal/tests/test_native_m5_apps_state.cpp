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
#include "native/gm_native_airr_reflection.h"
#include "native/gm_native_mtl_state.h"
#include "native/gm_native_compute_runner.h"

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

    /* Named & indexed declaration lookup. */
    uint32_t idx = 0u;
    assert(is_declared_func_constant_index(decls, 7u));
    assert(is_declared_func_constant_index(decls, 10u));
    assert(!is_declared_func_constant_index(decls, 99u));
    assert(resolve_named_func_constant_index(decls, "kInc", idx) && idx == 7u);
    assert(!resolve_named_func_constant_index(decls, "ANGLEEmulateAlphaToCoverage", idx));
    assert(!resolve_named_func_constant_index(decls, "", idx));

    /* Undeclared extra indexed constants are silently ignored per Metal spec
     * (preserving identical specialization hash and still enforcing required decls). */
    FuncConstValue vExtra{};
    vExtra.index = 99u;
    vExtra.air_type = 1u;
    vExtra.size = 1u;
    vExtra.data[0] = 1u;
    std::vector<FuncConstValue> withExtra = {v1, vOpt, vExtra};
    assert(finalize_and_validate_func_constants(decls, withExtra, err));
    assert(withExtra.size() == 2u);
    assert(compute_func_constants_hash(withExtra) == h1);

    /* Shader declaring zero function constants ignores extra supplied constants. */
    std::vector<AirFuncConstDecl> noDecls;
    std::vector<FuncConstValue> extraOnly = {vExtra};
    assert(finalize_and_validate_func_constants(noDecls, extraOnly, err));
    assert(extraOnly.empty());

    /* Extra undeclared constants never satisfy a missing required constant. */
    std::vector<FuncConstValue> missingWithExtra = {vExtra};
    assert(!finalize_and_validate_func_constants(decls, missingWithExtra, err));

    /* Long C++-namespaced function constant name (>96 chars, up to 256 bytes). */
    const std::string longFcName =
        "metal::detail::render_pipeline::color_space::srgb_transfer_function::"
        "enable_extended_range_tone_mapping_with_display_p3_gamut_clip_v2_constant_flag";
    assert(longFcName.size() > 96u && longFcName.size() < 256u);
    std::vector<AirFuncConstDecl> longDecls = {{42u, longFcName, true}};
    assert(resolve_named_func_constant_index(longDecls, longFcName, idx) && idx == 42u);

    /* Oversized data size on a declared constant still fails closed. */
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

static void test_mtl4_wmma_layout() {
    auto matrix = [](uint32_t rows, uint32_t cols, uint32_t pitch, int type, uint64_t base = 0x100000) {
        Mtl4TensorCreateInput in{};
        in.rank = 2;
        in.extents[0] = cols;
        in.extents[1] = rows;
        in.has_strides = true;
        in.elem_strides[0] = 1;
        in.elem_strides[1] = pitch;
        in.mtl_data_type = type;
        in.base_gpu_va = base;
        in.offset_bytes = 16;
        in.buffer_bytes = 1 << 20;
        NativeTensorGpuDescriptor d{};
        uint64_t offset;
        std::string err;
        assert(validate_mtl4_tensor_create(in, d, offset, err));
        return d;
    };
    NativeMlxWmmaCompileDesc spec{};
    spec.output_fp32 = true;
    spec.tile_128x128 = true;
    spec.aligned_64x64x32 = true;
    auto a = matrix(128, 96, 104, 16);
    auto b = matrix(96, 256, 272, 16);
    auto c = matrix(128, 256, 260, 3, 0x300000);
    NativeWmmaPushParams push{};
    uint32_t threads;
    auto plan = [&] { return plan_mtl4_wmma(spec, a, b, c, 16, 16, 3, push, threads); };
    assert(plan() && threads == 256 && push.tiles_m == 1 && push.tiles_n == 2);
    assert(push.m == 128 && push.n == 256 && push.k == 96);
    assert(push.lda == 104 && push.ldb == 272 && push.ldd == 260);
    const Mtl4MatmulGrid mpp{16, 16, 1, 0, true};
    assert(mpp.matches(push, threads, 16, 8, 32));
    assert(!mpp.matches(push, threads, 16, 7, 32));
    assert(!mpp.matches(push, threads, 2, 1, 256));
    assert(Mtl4MatmulGrid{}.matches(push, threads, 2, 1, 256));
    const auto saved = c.address;
    c.address = b.address + 4096;
    assert(!plan());
    c.address = saved + 4;
    assert(!plan());
    c.address = saved;
    assert(!plan_mtl4_wmma(spec, a, b, c, 16, 121, 3, push, threads));
    spec.trans_a = true;
    assert(!plan());
    a = matrix(96, 128, 128, 16);
    assert(plan() && threads == 128 && push.tiles_m == 2 && push.tiles_n == 4);
    spec.trans_b = true;
    a = matrix(95, 128, 128, 16);
    b = matrix(256, 95, 96, 16);
    assert(!plan());
    spec.aligned_64x64x32 = false;
    assert(plan() && push.k == 95);
    c = matrix(128, 255, 260, 3, 0x300000);
    assert(!plan());
    /* Descriptor creation rejects overlapping row strides; the planner also
     * rejects a manually constructed overlapping descriptor. */
    c = matrix(128, 256, 256, 3, 0x300000);
    c.byte_strides[0] = 255u * 4u;
    assert(!plan());
    c = matrix(128, 256, 256, 3, 0x300000);
    c.byte_strides[1] *= 2;
    assert(!plan());

    for (uint8_t tag = 0; tag < 4; ++tag) {
        constexpr int types[] = {16, 121, 45, 49};
        const int type = types[tag], out = tag < 2 ? 3 : 29;
        spec = {};
        spec.dtype_tag = tag;
        spec.output_fp32 = tag < 2;
        a = matrix(67, 31, 32, type);
        b = matrix(31, 131, 144, type);
        c = matrix(67, 131, 144, out, 0x300000);
        assert(plan_mtl4_wmma(spec, a, b, c, type, type, out, push, threads));
        assert(push.tiles_m == 2 && push.tiles_n == 3 && push.k == 31 && threads == 128);
        const Mtl4MatmulGrid rect{128, 64, 4, tag, spec.output_fp32};
        assert(rect.matches(push, threads, 3, 1, 128));
        assert(!rect.matches(push, threads, 3, 1, 256));
        if (tag < 2) {
            spec.output_fp32 = false;
            c = matrix(67, 131, 144, type, 0x300000);
            assert(plan_mtl4_wmma(spec, a, b, c, type, type, type, push, threads));
        }
    }
}

static void test_mtl4_tensor_slice_and_strides() {
    /* Multi-dimensional tight default layout (native axis order: outermost first). */
    {
        const uint64_t ext[4] = {2u, 3u, 4u, 5u};
        NativeTensorGpuDescriptor d{};
        uint64_t span = 0u;
        assert(native_mtl4_tensor_layout(4u, ext, nullptr, 16u, d, span));
        assert(span == 2u * 3u * 4u * 5u * 2u);
        assert(d.rank == 4u && d.element_bytes == 2u);
        assert(d.byte_strides[0] == 120u && d.byte_strides[1] == 40u &&
               d.byte_strides[2] == 10u && d.byte_strides[3] == 2u);
    }

    /* Metal-order explicit non-contiguous 3D view with padded pitches. */
    {
        Mtl4TensorCreateInput in{};
        in.rank = 3u;
        in.extents[0] = 4u; in.extents[1] = 3u; in.extents[2] = 2u;
        in.has_strides = true;
        in.elem_strides[0] = 1u; in.elem_strides[1] = 8u; in.elem_strides[2] = 40u;
        in.mtl_data_type = 16; /* Float16 */
        in.base_gpu_va = 0x200000ull;
        in.buffer_bytes = 4096u;
        NativeTensorGpuDescriptor d{};
        uint64_t span = 0u;
        std::string err;
        assert(validate_mtl4_tensor_create(in, d, span, err));
        assert(d.rank == 3u && d.extents[0] == 2u && d.extents[1] == 3u && d.extents[2] == 4u);
        assert(d.byte_strides[0] == 80u && d.byte_strides[1] == 16u && d.byte_strides[2] == 2u);
        uint64_t layout_span = 0u;
        assert(mtl4_tensor_layout(in, d, layout_span, err) && layout_span == 120u);
    }

    /* Innermost stride must stay contiguous; outer strides must not overlap. */
    {
        Mtl4TensorCreateInput in{};
        in.rank = 2u;
        in.extents[0] = 4u; in.extents[1] = 4u;
        in.has_strides = true;
        in.elem_strides[0] = 2u; in.elem_strides[1] = 8u;
        in.mtl_data_type = 16;
        in.base_gpu_va = 0x200000ull;
        in.buffer_bytes = 4096u;
        NativeTensorGpuDescriptor d{};
        uint64_t span = 0u;
        std::string err;
        assert(!mtl4_tensor_layout(in, d, span, err));
        assert(!validate_mtl4_tensor_create(in, d, span, err));

        in.elem_strides[0] = 1u; in.elem_strides[1] = 2u; /* row stride bytes 4 < 8 */
        assert(!mtl4_tensor_layout(in, d, span, err));
        assert(!validate_mtl4_tensor_create(in, d, span, err));
    }

    /* Multi-dimensional packed Int4 layout (two elements per byte on innermost axis). */
    {
        Mtl4TensorCreateInput in{};
        in.rank = 3u;
        in.extents[0] = 8u; in.extents[1] = 4u; in.extents[2] = 2u;
        in.has_strides = true;
        in.elem_strides[0] = 1u; in.elem_strides[1] = 8u; in.elem_strides[2] = 32u;
        in.mtl_data_type = 143; /* Int4 */
        in.base_gpu_va = 0x300000ull;
        in.buffer_bytes = 4096u;
        NativeTensorGpuDescriptor d{};
        uint64_t span = 0u;
        std::string err;
        assert(validate_mtl4_tensor_create(in, d, span, err));
        assert(d.element_bytes == 0u && d.extents[0] == 2u && d.extents[1] == 4u && d.extents[2] == 8u);
        assert(d.byte_strides[0] == 16u && d.byte_strides[1] == 4u && d.byte_strides[2] == 0u);
        assert(mtl4_tensor_layout(in, d, span, err) && span == 32u);
        in.elem_strides[1] = 7u;
        assert(!mtl4_tensor_layout(in, d, span, err));
    }

    /* Local slice: padded row pitches, non-zero byte offset, K tail, and OOB rejection. */
    {
        const uint64_t extA[2] = {67u, 95u}, strA[2] = {128u, 1u};
        const uint64_t extB[2] = {95u, 131u}, strB[2] = {160u, 1u};
        const uint64_t extC[2] = {67u, 131u}, strC[2] = {144u, 1u};
        NativeTensorGpuDescriptor a{}, b{}, c{};
        uint64_t span = 0u;
        assert(native_mtl4_tensor_layout(2u, extA, strA, 16u, a, span) &&
               native_mtl4_bind_tensor(a, span, 0x400000ull + 4096u, 1ull << 20));
        assert(native_mtl4_tensor_layout(2u, extB, strB, 16u, b, span) &&
               native_mtl4_bind_tensor(b, span, 0x600000ull + 2048u, 1ull << 20));
        assert(native_mtl4_tensor_layout(2u, extC, strC, 32u, c, span) &&
               native_mtl4_bind_tensor(c, span, 0x800000ull + 1024u, 1ull << 20));

        NativeMlxWmmaCompileDesc spec{};
        spec.output_fp32 = true;
        NativeWmmaPushParams push{};
        uint32_t threads = 0u;
        assert(plan_mtl4_wmma(spec, a, b, c, 16, 16, 3, push, threads));
        assert(push.m == 67u && push.n == 131u && push.k == 95u);
        assert(push.lda == 128u && push.ldb == 160u && push.ldd == 144u);
        assert(push.tiles_m == 2u && push.tiles_n == 3u && threads == 128u);

        /* Descriptor with invalid address / overlapping output slice is rejected. */
        NativeTensorGpuDescriptor unbound = a;
        unbound.address = 0u;
        assert(!plan_mtl4_wmma(spec, unbound, b, c, 16, 16, 3, push, threads));
        NativeTensorGpuDescriptor overlap = c;
        overlap.extents[1] = 95u;
        overlap.byte_strides[0] = 128u * 4u;
        overlap.element_bytes = 4u;
        overlap.address = a.address + 64u;
        assert(!plan_mtl4_wmma(spec, a, b, overlap, 16, 16, 3, push, threads));

        /* Slice span must fit the remaining backing bytes exactly. */
        const uint64_t extV[2] = {16u, 16u}, strV[2] = {24u, 1u};
        uint64_t view_span = 0u;
        uint64_t exact_span = 0u;
        NativeTensorGpuDescriptor view{};
        assert(native_mtl4_tensor_layout(2u, extV, strV, 16u, view, view_span));
        assert(native_mtl4_bind_tensor(view, view_span, 0x900000ull + 64u, view_span) &&
               view.address == 0x900000ull + 64u);
        exact_span = view_span;
        assert(!native_mtl4_bind_tensor(view, exact_span, 0x900000ull + 64u, exact_span - 1u));
        assert(!native_mtl4_bind_tensor(view, exact_span, 0x900000ull + 65u, exact_span + 64u));
    }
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
    in.extents[0] = 32u;
    in.extents[1] = 64u;
    in.has_strides = true;
    in.elem_strides[0] = 1u;
    in.elem_strides[1] = 32u;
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

    assert(desc.extents[0] == 64 && desc.extents[1] == 32);
    assert(desc.byte_strides[1] == 2);
    in.has_strides = false;
    assert(validate_mtl4_tensor_create(in, desc, effOff, err));
    assert(desc.byte_strides[0] == 64 && desc.byte_strides[1] == 2);

    in.has_strides = true;
    in.offset_bytes = 16;
    in.elem_strides[1] = 40;
    in.buffer_bytes = 16 + (63 * 40 + 32) * 2;
    assert(validate_mtl4_tensor_create(in, desc, effOff, err));
    assert(desc.address == 0x100010 && effOff == 16);
    assert(desc.byte_strides[0] == 80 && desc.byte_strides[1] == 2);
    uint64_t span;
    assert(mtl4_tensor_layout(in, desc, span, err) && span == in.buffer_bytes - 16);
    --in.buffer_bytes;
    assert(!validate_mtl4_tensor_create(in, desc, effOff, err));

    in.buffer_bytes = 8192;
    in.base_gpu_va = UINT64_MAX - 31;
    assert(!validate_mtl4_tensor_create(in, desc, effOff, err));
    in.base_gpu_va = 0x100000;
    in.elem_strides[1] = UINT64_MAX;
    assert(!mtl4_tensor_layout(in, desc, span, err));
    in.elem_strides[1] = 32;
    in.offset_bytes = 0;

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

    assert(!mtl_tensor_data_type_bits(136) && !mtl_tensor_data_type_bits(137));
    assert(mtl_tensor_data_type_bits(143) == 4 && mtl_tensor_data_type_bits(144) == 4);
    in.mtl_data_type = 143;
    assert(mtl4_tensor_layout(in, desc, span, err) && span == 1024);
    in.elem_strides[0] = 2;
    assert(!mtl4_tensor_layout(in, desc, span, err));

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
    const uint64_t macro1 = hash_msl_source_key("#define USE_FAST 1\nkernel void a(){}", 0x30001ull, true);
    const uint64_t macro2 = hash_msl_source_key("#define USE_FAST 0\nkernel void a(){}", 0x30001ull, true);
    assert(k1 != 0ull && k1 == k2 && k1 != k3 && k1 != k4);
    assert(macro1 != macro2);
}

static void test_ai004_ai005_int4_transpose_and_grid_fallback() {
    /* 1. INT4/UINT4 (143/144) map to 4 bits; legacy/bogus tags 136/137 rejected. */
    assert(mtl_tensor_data_type_bits(143) == 4u);
    assert(mtl_tensor_data_type_bits(144) == 4u);
    assert(mtl_tensor_data_type_bits(136) == 0u);
    assert(mtl_tensor_data_type_bits(137) == 0u);

    /* 2. Packed 4-bit tensor requires even innermost extent. */
    NativeTensorGpuDescriptor t4{};
    uint64_t span = 0u;
    const uint64_t odd_ext[2] = {4u, 7u};
    const uint64_t even_ext[2] = {4u, 8u};
    assert(!native_mtl4_tensor_layout(2u, odd_ext, nullptr, 4u, t4, span));
    assert(native_mtl4_tensor_layout(2u, even_ext, nullptr, 4u, t4, span) && span == 16u);

    /* 3. Full NN/NT/TN/TT matrix on FP16/BF16 with FP16/BF16 vs FP32 output precision. */
    auto mk2d = [](uint64_t r, uint64_t c, uint32_t eb, uint64_t addr) {
        NativeTensorGpuDescriptor d{};
        d.address = addr;
        d.rank = 2u;
        d.element_bytes = eb;
        d.extents[0] = r; d.extents[1] = c;
        d.byte_strides[1] = eb; d.byte_strides[0] = c * eb;
        return d;
    };
    for (int ta = 0; ta <= 1; ++ta) {
        for (int tb = 0; tb <= 1; ++tb) {
            for (int fp32 = 0; fp32 <= 1; ++fp32) {
                NativeMlxWmmaCompileDesc desc{};
                desc.dtype_tag = 0u; /* Float16 */
                desc.trans_a = (ta != 0);
                desc.trans_b = (tb != 0);
                desc.output_fp32 = (fp32 != 0);
                desc.aligned_64x64x32 = true;
                desc.tile_128x128 = false;
                const uint64_t m = 64u, n = 64u, k = 64u;
                const auto a = mk2d(ta ? k : m, ta ? m : k, 2u, 0x100000ull);
                const auto b = mk2d(tb ? n : k, tb ? k : n, 2u, 0x200000ull);
                const int64_t ctype = fp32 ? 3 : 16;
                const uint32_t ceb = fp32 ? 4u : 2u;
                const auto c = mk2d(m, n, ceb, 0x300000ull);
                NativeWmmaPushParams push{};
                uint32_t threads = 0u;
                assert(plan_mtl4_wmma(desc, a, b, c, 16, 16, ctype, push, threads));
                /* Wrong output precision must fail closed. */
                const auto bad_c = mk2d(m, n, fp32 ? 2u : 4u, 0x300000ull);
                assert(!plan_mtl4_wmma(desc, a, b, bad_c, 16, 16, fp32 ? 16 : 3, push, threads));
            }
        }
    }

    /* 4. Reject partial/mismatched MPP grid retiling (safe specialization fallback). */
    Mtl4MatmulGrid grid{};
    grid.tile_m = 64u; grid.tile_n = 64u; grid.simdgroups = 4u;
    NativeWmmaPushParams p{};
    p.m = 128u; p.n = 128u; p.tiles_m = 2u; p.tiles_n = 2u;
    assert(grid.matches(p, 128u, 2u, 2u, 128u));
    assert(!grid.matches(p, 128u, 1u, 2u, 128u));
    assert(!grid.matches(p, 128u, 2u, 2u, 64u));
}

static void test_airr_flatbuffer_signature_decoder() {
    /* Minimal synthetic AIRR FlatBuffer exercising:
     * pointer (0x1015) -> struct (0x101c) -> member (0x101b) -> array (0x1018) of float2,
     * texture2d<half, write> (0x2004), sampler (0x2012), and omitted void return (61). */
    std::vector<uint8_t> fb;
    auto pad4 = [&]() { while (fb.size() & 3u) fb.push_back(0u); };
    auto pushU16 = [&](uint16_t v) { fb.push_back(v & 0xFFu); fb.push_back((v >> 8) & 0xFFu); };
    auto pushU32 = [&](uint32_t v) {
        fb.push_back(v & 0xFFu); fb.push_back((v >> 8) & 0xFFu);
        fb.push_back((v >> 16) & 0xFFu); fb.push_back((v >> 24) & 0xFFu);
    };
    auto writeU32At = [&](size_t pos, uint32_t v) {
        fb[pos] = v & 0xFFu; fb[pos + 1] = (v >> 8) & 0xFFu;
        fb[pos + 2] = (v >> 16) & 0xFFu; fb[pos + 3] = (v >> 24) & 0xFFu;
    };
    auto addStr = [&](const std::string &s) -> size_t {
        pad4();
        const size_t pos = fb.size();
        pushU32(static_cast<uint32_t>(s.size()));
        for (char c : s) fb.push_back(static_cast<uint8_t>(c));
        fb.push_back(0u);
        pad4();
        return pos;
    };
    auto addU32Vec = [&](const std::vector<uint32_t> &vals) -> size_t {
        pad4();
        const size_t pos = fb.size();
        pushU32(static_cast<uint32_t>(vals.size()));
        for (uint32_t v : vals) pushU32(v);
        return pos;
    };
    auto addTable = [&](const std::vector<std::pair<uint32_t, uint32_t>> &fields,
                        const std::vector<uint32_t> &ref_fields,
                        std::vector<size_t> &out_ref_slots) -> size_t {
        pad4();
        uint32_t max_fi = 0u;
        for (auto [fi, _] : fields) max_fi = std::max(max_fi, fi + 1u);
        for (uint32_t fi : ref_fields) max_fi = std::max(max_fi, fi + 1u);
        const size_t vt = fb.size();
        const uint16_t vlen = static_cast<uint16_t>(4u + 2u * max_fi);
        const uint16_t tlen = static_cast<uint16_t>(4u + 4u * (fields.size() + ref_fields.size()));
        pushU16(vlen);
        pushU16(tlen);
        std::vector<uint16_t> offs(max_fi, 0u);
        uint16_t cur = 4u;
        for (auto [fi, _] : fields) { offs[fi] = cur; cur = static_cast<uint16_t>(cur + 4u); }
        for (uint32_t fi : ref_fields) { offs[fi] = cur; cur = static_cast<uint16_t>(cur + 4u); }
        for (uint16_t o : offs) pushU16(o);
        pad4();
        const size_t tbl = fb.size();
        pushU32(static_cast<uint32_t>(tbl - vt));
        for (auto [_, v] : fields) pushU32(v);
        out_ref_slots.clear();
        for (size_t i = 0u; i < ref_fields.size(); ++i) {
            out_ref_slots.push_back(fb.size());
            pushU32(0u);
        }
        return tbl;
    };
    auto patchRef = [&](size_t slot, size_t target) {
        assert(target > slot);
        writeU32At(slot, static_cast<uint32_t>(target - slot));
    };

    /* Header: root offset + "AIRR" magic. */
    pushU32(0u);
    fb.push_back('A'); fb.push_back('I'); fb.push_back('R'); fb.push_back('R');
    pad4();

    /* Place root first, then vectors, then node tables, then subtables, then leaves so
     * every FlatBuffer uoffset_t strictly points forward (target > slot). */
    std::vector<size_t> rootSlots;
    const size_t rootPos = addTable({}, {1u, 6u}, rootSlots);
    writeU32At(0u, static_cast<uint32_t>(rootPos));

    const uint16_t nodeTypes[13] = {
        0x100e, 0x100d, 0x1011, 0x1018, 0x101b, 0x101c, 0x1015,
        0x2004, 0x2012, 0x0002, 0x0002, 0x0002, 0x0004,
    };
    pad4();
    const size_t nodesVecPos = fb.size();
    patchRef(rootSlots[0], nodesVecPos);
    pushU32(13u);
    std::vector<size_t> nodeVecSlots;
    for (size_t i = 0u; i < 13u; ++i) {
        nodeVecSlots.push_back(fb.size());
        pushU32(0u);
    }
    const size_t visVecPos = addU32Vec({12u});
    patchRef(rootSlots[1], visVecPos);

    std::vector<size_t> subSlots(13u, 0u);
    for (size_t i = 0u; i < 13u; ++i) {
        std::vector<size_t> s;
        const size_t nt = addTable({{0u, nodeTypes[i]}}, {1u}, s);
        patchRef(nodeVecSlots[i], nt);
        subSlots[i] = s[0];
    }

    std::vector<size_t> unused, s4, s5, s9, s10, s11, s12, sSig;
    patchRef(subSlots[0], addTable({}, {}, unused));
    patchRef(subSlots[1], addTable({}, {}, unused));
    patchRef(subSlots[2], addTable({{0u, 8u}, {1u, 8u}, {3u, 0u}, {4u, 2u}}, {}, unused));
    patchRef(subSlots[3], addTable({{0u, 32u}, {1u, 8u}, {3u, 2u}, {4u, 4u}}, {}, unused));
    patchRef(subSlots[4], addTable({{0u, 0u}, {2u, 3u}}, {3u}, s4));
    patchRef(subSlots[5], addTable({{0u, 32u}, {1u, 8u}}, {3u, 4u}, s5));
    patchRef(subSlots[6], addTable({{3u, 5u}}, {}, unused));
    patchRef(subSlots[7], addTable({{3u, 1u}, {4u, 2u}}, {}, unused));
    patchRef(subSlots[8], addTable({}, {}, unused));
    patchRef(subSlots[9], addTable({{0u, 6u}}, {1u}, s9));
    patchRef(subSlots[10], addTable({{0u, 7u}}, {1u}, s10));
    patchRef(subSlots[11], addTable({{0u, 8u}}, {1u}, s11));
    patchRef(subSlots[12], addTable({}, {0u, 1u}, s12));

    const size_t sigPos = addTable({}, {1u}, sSig); /* field 0 omitted -> void (61) */
    patchRef(s12[1], sigPos);

    patchRef(s4[0], addStr("eyes"));
    patchRef(s5[0], addStr("Params"));
    patchRef(s5[1], addU32Vec({4u}));
    patchRef(s9[0], addStr("params"));
    patchRef(s10[0], addStr("dst"));
    patchRef(s11[0], addStr("smp"));
    patchRef(s12[0], addStr("ci_void_fn"));
    patchRef(sSig[0], addU32Vec({9u, 10u, 11u}));

    AirrFunctionSignature parsed{};
    assert(parse_airr_function_signature(fb.data(), fb.size(), "ci_void_fn", parsed));
    assert(parsed.return_type && parsed.return_type->kind == AirrTypeDesc::Kind::Void &&
           parsed.return_type->data_type == kAirrMtlDataTypeVoid);
    assert(parsed.params.size() == 3u);
    assert(parsed.params[0].name == "params" && parsed.params[0].binding_type == kAirrBindTypePointer);
    assert(parsed.params[0].type && parsed.params[0].type->size == 32u && parsed.params[0].type->align == 8u);
    assert(parsed.params[0].type->elem_type && parsed.params[0].type->elem_type->struct_name == "Params");
    assert(parsed.params[0].type->elem_type->members.size() == 1u);
    const auto &eyes = parsed.params[0].type->elem_type->members[0];
    assert(eyes.name == "eyes" && eyes.type && eyes.type->kind == AirrTypeDesc::Kind::Array &&
           eyes.type->array_length == 4u && eyes.type->array_stride == 8u &&
           eyes.type->elem_type && eyes.type->elem_type->data_type == kAirrMtlDataTypeFloat + 1u);
    assert(parsed.params[1].name == "dst" && parsed.params[1].binding_type == kAirrBindTypeTexture &&
           parsed.params[1].access == 2u && parsed.params[1].type->tex_type == 2u &&
           parsed.params[1].type->tex_data_type == kAirrMtlDataTypeHalf);
    assert(parsed.params[2].name == "smp" && parsed.params[2].binding_type == kAirrBindTypeSampler);

    /* Corrupt/truncated buffers fail closed cleanly. */
    AirrFunctionSignature bad{};
    assert(!parse_airr_function_signature(fb.data(), 8u, "ci_void_fn", bad));
    assert(!parse_airr_function_signature(fb.data(), fb.size(), "nonexistent", bad));
}

int main() {
    test_mtl_data_type_mapping();
    test_func_constants_validation_and_hashing();
    test_nocopy_buffer_validation();
    test_mtl4_wmma_layout();
    test_mtl4_tensor_slice_and_strides();
    test_mtl4_tensor_and_counter_heap();
    test_fx_scaler_and_groups();
    test_wmma_enum_family_and_msl_key();
    test_ai004_ai005_int4_transpose_and_grid_fallback();
    test_airr_flatbuffer_signature_decoder();
    std::printf("test_native_m5_apps_state: ALL 8 TEST SUITES PASS\n");
    return 0;
}
