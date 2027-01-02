/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * MetalFX rules of the native backend: formats, validation, timing, clears, denoise
 * constants, and the bundle keys of the kernels that are not part of the FidelityFX SDK.
 */
#undef NDEBUG
#include "../../garnet-fx/garnet_fx_denoise_params.h"
#include "../native/gm_native_address_check.h"
#include "../native/gm_native_fsr3_layout.h"
#include "../native/gm_native_fx_pure.h"

#include <cassert>
#include <cstdio>
#include <limits>
#include <set>

using namespace gm::native;
using namespace gm::native::fx;

static EffectDesc base(EffectKind kind) {
    EffectDesc d;
    d.kind = kind;
    d.input_width = 960; d.input_height = 540;
    d.output_width = 1920; d.output_height = 1080;
    d.color = d.output = kRGBA16Float;
    d.depth = kDepth32Float;
    d.motion = kRG16Float;
    return d;
}

static void test_formats() {
    assert(color_format(kRGBA16Float).hdr && color_format(kRG11B10Float).hdr);
    assert(color_format(kBGR10A2Unorm).valid && !color_format(kBGR10A2Unorm).hdr);
    assert(color_format(kBGRA8Unorm_sRGB).srgb && color_format(kBGRA8Unorm_sRGB).storage == kBGRA8Unorm);
    assert(!color_format(kR8Uint).valid && !color_format(kInvalid).valid);
    assert(color_is_linear(kRGBA8Unorm_sRGB) && !color_is_linear(kRGBA8Unorm));
    assert(normal_format_is_unorm(kRGB10A2Unorm) && !normal_format_is_unorm(kRGBA8Snorm));
}

static void test_effects() {
    for (EffectKind kind : {EffectKind::TemporalScaler, EffectKind::FrameInterpolator, EffectKind::DenoisedScaler}) {
        assert(!validate_effect(base(kind), 16384u));
        for (uint64_t f : {kRGBA16Float, kRG11B10Float, kRGB10A2Unorm, kBGR10A2Unorm, kRGBA8Unorm, kBGRA8Unorm,
                           kRGBA8Unorm_sRGB, kBGRA8Unorm_sRGB}) {
            EffectDesc d = base(kind);
            d.color = d.output = f;
            assert(!validate_effect(d, 16384u));
        }
        EffectDesc d = base(kind);
        d.output = kR8Uint;
        assert(validate_effect(d, 16384u));
        d = base(kind); d.depth = kR8Uint;
        assert(validate_effect(d, 16384u));
        d = base(kind); d.output_width = 480;
        assert(validate_effect(d, 16384u));
        d = base(kind); d.output_width = 20000;
        assert(validate_effect(d, 16384u));
        d = base(kind); d.input_width = 0;
        assert(validate_effect(d, 16384u));
        d = base(kind); d.motion = kRG32Float;
        assert(!validate_effect(d, 16384u) == (kind == EffectKind::DenoisedScaler));
    }
    EffectDesc small = base(EffectKind::FrameInterpolator);
    small.input_width = small.input_height = small.output_width = small.output_height = 32;
    assert(validate_effect(small, 16384u));
    small.kind = EffectKind::TemporalScaler;
    assert(!validate_effect(small, 16384u));

    EffectDesc noisy = base(EffectKind::DenoisedScaler);
    noisy.normal = kR8Uint;
    assert(validate_effect(noisy, 16384u));
    noisy.normal = kRGBA16Snorm; noisy.roughness = kR8Unorm; noisy.hit_distance = kR16Float;
    noisy.reactive = kR16Unorm;
    assert(!validate_effect(noisy, 16384u));
    noisy.dynamic_input = true; noisy.min_scale = 2.0f; noisy.max_scale = 1.0f;
    assert(validate_effect(noisy, 16384u));
}

static void test_frames() {
    EffectDesc d = base(EffectKind::TemporalScaler);
    FrameParams f;
    f.render = d.input();
    assert(!validate_frame(d, f));
    f.render.width = 640;
    assert(validate_frame(d, f));
    d.dynamic_input = true;
    assert(!validate_frame(d, f));
    f.render.width = 961;
    assert(validate_frame(d, f));
    f.render.width = 960;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    for (float *value : {&f.jitter[1], &f.motion_scale[0], &f.delta_ms, &f.near_plane, &f.far_plane,
                         &f.vertical_fov, &f.pre_exposure}) {
        const float keep = *value;
        *value = nan;
        assert(validate_frame(d, f));
        *value = keep;
    }
    f.far_plane = f.near_plane;
    assert(validate_frame(d, f));

    assert(measured_delta_ms(0, 5, false) == 16.667f);
    assert(measured_delta_ms(1000000, 9000000, false) == 8.0f);
    assert(measured_delta_ms(1000000, 9000000, true) == 16.667f);
    assert(measured_delta_ms(1, 2, false) == 1.0f);
    assert(measured_delta_ms(1, 1000000000001ull, false) == 250.0f);
}

static void test_clears() {
    uint32_t raw[4];
    const float half[4] = {0.5f, 0.0f, 0.0f, 0.0f};
    assert(clear_texel(kR16Float, half, raw) && raw[0] == 0x3f000000u);
    float bits[4] = {};
    const uint32_t value = 0x7f7fffffu;
    std::memcpy(bits, &value, sizeof(value));
    assert(clear_texel(kR32Uint, bits, raw) && raw[0] == value);
    assert(!clear_texel(kR8Uint, half, raw));
    const float zero[4] = {};
    assert(clear_texel(kRG16Sint, zero, raw) && raw[0] == 0u);
}

static void test_denoise_constants() {
    const uint32_t render[2] = {640, 360}, none[2] = {0, 0}, history[2] = {960, 540};
    float perspective[16] = {};
    perspective[11] = -1.0f;
    garnet_fx_temporal_denoise_ubo_t t;
    garnet_fx_temporal_denoise_params(&t, render, none, history, 2.0f, 3.0f, 0.25f, NAN, 0.0f, perspective, nullptr,
                                      true, true, true, true, false);
    assert(t.prev_render_size[0] == 640 && t.history_extent[1] == 540 && t.motion_scale[1] == 3.0f);
    assert(t.jitter_offset[1] == 0.0f && t.pre_exposure == 1.0f && t.world_to_view[0] == 1.0f);
    assert(t.flags == (GARNET_FX_DENOISE_FLAG_RESET | GARNET_FX_DENOISE_FLAG_REVERSED_DEPTH |
                       GARNET_FX_DENOISE_FLAG_HAS_NORMAL | GARNET_FX_DENOISE_FLAG_NORMAL_UNORM |
                       GARNET_FX_DENOISE_FLAG_HAS_PERSPECTIVE));
    garnet_fx_spatial_denoise_ubo_t s;
    garnet_fx_spatial_denoise_params(&s, render, 2.0f, nullptr, false, true, false, false, true, true, false, true, false);
    assert(s.render_size[1] == 360 && s.pre_exposure == 2.0f);
    assert(s.flags == (GARNET_FX_SPATIAL_FLAG_HAS_DIFFUSE_ALBEDO | GARNET_FX_SPATIAL_FLAG_HAS_ROUGHNESS |
                       GARNET_FX_SPATIAL_FLAG_HAS_MASK));
}

static void test_kernel_keys() {
    std::set<std::string> names;
    std::set<uint64_t> keys;
    NativeFsr3Selection sel;
    for (uint32_t i = 0; i < kNativeFxKernelCount; ++i) {
        assert(native_fx_kernel_select(static_cast<NativeFxKernel>(i), sel));
        assert(sel.nir_entry_name.size() < 48u && sel.meta_entry_name.size() < 48u);
        assert(names.insert(sel.nir_entry_name).second && names.insert(sel.meta_entry_name).second);
        assert(keys.insert(sel.variant_key).second);
    }
    assert(!native_fx_kernel_select(static_cast<NativeFxKernel>(kNativeFxKernelCount), sel));

    /* A bundle without the kernels must fail the plan, not dispatch something else. */
    Gmnirb1Bundle empty;
    NativeFsr3DispatchPlan plan;
    const uint32_t groups[3] = {1, 1, 1};
    assert(!native_fx_plan_kernel(empty, NativeFxKernel::Clear, groups, plan) && !plan.nir_entry);
}

static void test_address_check() {
    NativeLiveRanges live;
    live.add(0x100000, 0x2000);  /* binding table */
    live.add(0x200000, 0x1000);  /* buffer */
    live.add(0x4000000000, 0x10000); /* image above 256 GiB, so the high address byte counts */
    assert(live.covers(0x200000, 0x1000) && live.covers(0x200ff0, 0x10));
    assert(!live.covers(0x200ff0, 0x11) && !live.covers(0x201000, 1) && !live.covers(0x1fffff, 1));
    assert(!live.covers(0x200000, UINT64_MAX) && !live.covers(0, 1) && !live.covers(0x200000, 0));

    uint8_t table[5632] = {};
    const uint64_t buffer = 0x200100;
    std::memcpy(table + 2 * sizeof(buffer), &buffer, sizeof(buffer));
    const uint32_t words[8] = {0x40000010u, 0xffffff00u};
    assert(native_image_descriptor_va(words) == 0x4000001000);
    assert(write_texture_descriptor(table, sizeof(table), 64, words));
    NativeAddressCheckInput in{"pass", table, 0x100000, sizeof(table), {{2, buffer, 0x100}},
                               {{64, 0x4000000000, 0x10000}}};
    assert(check_native_addresses(live, in).empty());

    const auto rejects = [&](const NativeAddressCheckInput &bad, const char *what) {
        const std::string error = check_native_addresses(live, bad);
        assert(error.rfind("pass: ", 0) == 0 && error.find(what) != std::string::npos);
    };
    auto bad = in;
    bad.table_va = 0x101000; /* the samplers on the second page would be unmapped */
    rejects(bad, "binding table");
    bad = in;
    bad.buffers[0].bytes = 0x1000;
    rejects(bad, "buffer 2");
    bad = in;
    bad.buffers.push_back({3, 0, 0}); /* declared by the kernel, never bound */
    rejects(bad, "buffer 3");
    bad = in;
    bad.images.push_back({65, 0x4000000000, 0x10000}); /* descriptor never written */
    rejects(bad, "image 65");
    live.remove(0x4000000000); /* freed before submission */
    rejects(in, "image 64");
}

static void test_m5_defaults() {
    assert(kSupportedInputContentMaxScale == 3.0f);
    assert(kDefaultDepthReversed);
    assert(kDefaultTemporalReset);
    assert(kDefaultPreExposure == 1.0f);

    /* Non-dynamic input: min/max scale default to outputWidth / inputWidth. */
    EffectDesc d = base(EffectKind::TemporalScaler);
    assert(!d.dynamic_input);
    apply_default_content_scales(d);
    assert(d.min_scale == 2.0f && d.max_scale == 2.0f);

    EffectDesc d3 = base(EffectKind::TemporalScaler);
    d3.input_width = 1280; d3.input_height = 720;
    d3.output_width = 3840; d3.output_height = 2160;
    apply_default_content_scales(d3);
    assert(d3.min_scale == 3.0f && d3.max_scale == 3.0f);

    /* Dynamic input: preserve explicit descriptor min/max scale. */
    EffectDesc dyn = base(EffectKind::TemporalScaler);
    dyn.dynamic_input = true;
    dyn.min_scale = 1.25f;
    dyn.max_scale = 2.75f;
    apply_default_content_scales(dyn);
    assert(dyn.min_scale == 1.25f && dyn.max_scale == 2.75f);

    /* Default motion vector scale is (-inputWidth, -inputHeight), reset = true, preExposure = 1.0f. */
    float mv[2] = {};
    default_motion_scale(d, mv);
    assert(mv[0] == -960.0f && mv[1] == -540.0f);

    const FrameParams fp = default_frame_params(d);
    assert(fp.render.width == 960u && fp.render.height == 540u);
    assert(fp.motion_scale[0] == -960.0f && fp.motion_scale[1] == -540.0f);
    assert(fp.pre_exposure == 1.0f);
    assert(fp.reset);
    assert(!validate_frame(d, fp));
}

static void test_pre_exposure_math() {
    /* Manual exposure with preExposure != 1.0f divides effective exposure by preExposure. */
    assert(needs_pre_exposure_pass(false, 0.5f));
    assert(needs_pre_exposure_pass(false, 2.0f));
    /* e == 0.0f (or nil exposureTexture) -> 1.0f / preExposure. */
    assert(effective_pre_exposed_value(false, 0.0f, 0.5f) == 2.0f);
    assert(effective_pre_exposed_value(false, 0.0f, 4.0f) == 0.25f);
    /* Non-zero e -> e / preExposure. */
    assert(effective_pre_exposed_value(false, 2.0f, 0.5f) == 4.0f);
    assert(effective_pre_exposed_value(false, 2.0f, 2.0f) == 1.0f);

    /* Zero extra work when auto_exposure is enabled or preExposure == 1.0f. */
    assert(!needs_pre_exposure_pass(true, 0.5f));
    assert(effective_pre_exposed_value(true, 2.0f, 0.5f) == 2.0f);
    assert(!needs_pre_exposure_pass(false, 1.0f));
    assert(effective_pre_exposed_value(false, 2.0f, 1.0f) == 2.0f);
    assert(effective_pre_exposed_value(false, 0.0f, 1.0f) == 0.0f);

    /* Guard against zero, negative, NaN, and infinite preExposure. */
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    for (float bad : {0.0f, -0.5f, -1.0f, nan, inf, -inf}) {
        assert(!needs_pre_exposure_pass(false, bad));
        assert(effective_pre_exposed_value(false, 2.0f, bad) == 2.0f);
    }
}

int main() {
    test_address_check();
    test_formats();
    test_effects();
    test_frames();
    test_m5_defaults();
    test_pre_exposure_math();
    test_clears();
    test_denoise_constants();
    test_kernel_keys();
    std::puts("native fx rules: PASS");
    return 0;
}
