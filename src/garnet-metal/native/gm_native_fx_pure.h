/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_fx_pure.h - Platform-neutral MetalFX rules of the native backend:
 * which pixel formats an effect takes, descriptor and per-frame validation,
 * frame timing, and texture clear values. Offline-testable.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_FX_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_FX_PURE_H

#include <cmath>
#include <cstdint>
#include <cstring>

namespace gm::native::fx {

/* Numeric MTLPixelFormat values; the Mac build checks them against the SDK. */
enum PixelFormat : uint64_t {
    kInvalid = 0u,
    kR8Unorm = 10u,
    kR8Uint = 13u,
    kR16Unorm = 20u,
    kR16Snorm = 22u,
    kR16Float = 25u,
    kRG8Unorm = 30u,
    kR32Uint = 53u,
    kR32Float = 55u,
    kRG16Snorm = 62u,
    kRG16Sint = 64u,
    kRG16Float = 65u,
    kRGBA8Unorm = 70u,
    kRGBA8Unorm_sRGB = 71u,
    kRGBA8Snorm = 72u,
    kBGRA8Unorm = 80u,
    kBGRA8Unorm_sRGB = 81u,
    kRGB10A2Unorm = 90u,
    kRG11B10Float = 92u,
    kBGR10A2Unorm = 94u,
    kRG32Float = 105u,
    kRGBA16Snorm = 112u,
    kRGBA16Float = 115u,
    kRGBA32Float = 125u,
    kDepth32Float = 252u,
};

struct ColorFormat {
    bool valid = false;
    bool hdr = false;
    bool srgb = false;
    uint64_t storage = kInvalid; /* format a compute shader can write */
};

inline ColorFormat color_format(uint64_t format) {
    switch (format) {
    case kRGBA16Float:
    case kRG11B10Float:
        return {true, true, false, format};
    case kRGB10A2Unorm:
    case kBGR10A2Unorm:
    case kRGBA8Unorm:
    case kBGRA8Unorm:
        return {true, false, false, format};
    case kRGBA8Unorm_sRGB:
        return {true, false, true, kRGBA8Unorm};
    case kBGRA8Unorm_sRGB:
        return {true, false, true, kBGRA8Unorm};
    default:
        return {};
    }
}

/* Shaders see linear values from float and sRGB textures, encoded values from plain UNORM. */
inline bool color_is_linear(uint64_t format) {
    const ColorFormat info = color_format(format);
    return info.hdr || info.srgb;
}

inline bool normal_format_valid(uint64_t format) {
    switch (format) {
    case kRGBA16Float:
    case kRGBA32Float:
    case kRGBA8Snorm:
    case kRGBA16Snorm:
    case kRGBA8Unorm:
    case kRGB10A2Unorm:
    case kRG11B10Float:
    case kRG16Float:
    case kRG16Snorm:
        return true;
    default:
        return false;
    }
}

inline bool normal_format_is_unorm(uint64_t format) {
    return format == kRGBA8Unorm || format == kRGB10A2Unorm;
}

inline bool scalar_format_valid(uint64_t format) {
    return format == kR8Unorm || format == kR16Unorm || format == kR16Float || format == kR32Float;
}

inline bool roughness_format_valid(uint64_t format) {
    return scalar_format_valid(format) || format == kRGBA8Unorm || format == kRGBA16Float;
}

inline bool depth_format_valid(uint64_t format) {
    return format == kDepth32Float || format == kR32Float;
}

struct Size {
    uint32_t width = 0u;
    uint32_t height = 0u;
};

inline bool contains(Size max, Size size) {
    return size.width && size.height && size.width <= max.width && size.height <= max.height;
}

enum class EffectKind : uint8_t { TemporalScaler, FrameInterpolator, DenoisedScaler };

/* Optional inputs stay kInvalid when the descriptor does not enable them. */
struct EffectDesc {
    EffectKind kind = EffectKind::TemporalScaler;
    uint64_t input_width = 0u, input_height = 0u;
    uint64_t output_width = 0u, output_height = 0u;
    uint64_t color = kInvalid, output = kInvalid, depth = kInvalid, motion = kInvalid;
    uint64_t ui = kInvalid;
    uint64_t reactive = kInvalid;
    uint64_t diffuse = kInvalid, specular = kInvalid, normal = kInvalid, roughness = kInvalid;
    uint64_t hit_distance = kInvalid, denoise_mask = kInvalid, overlay = kInvalid;
    bool auto_exposure = false;
    bool dynamic_input = false;
    float min_scale = 1.0f, max_scale = 1.0f;

    Size input() const { return {uint32_t(input_width), uint32_t(input_height)}; }
    Size display() const { return {uint32_t(output_width), uint32_t(output_height)}; }
};

/* Optical flow needs at least one 64-pixel search block. */
inline constexpr uint32_t kMinInterpolationExtent = 64u;

/* Apple M5 MetalFX temporal scaler defaults & capability limits. */
inline constexpr float kSupportedInputContentMaxScale = 3.0f;
inline constexpr bool kDefaultDepthReversed = true;
inline constexpr bool kDefaultTemporalReset = true;
inline constexpr float kDefaultPreExposure = 1.0f;

inline void apply_default_content_scales(EffectDesc &d) {
    if (!d.dynamic_input) {
        const float scale = d.input_width ? (float(d.output_width) / float(d.input_width)) : 1.0f;
        d.min_scale = scale;
        d.max_scale = scale;
    }
}

inline void default_motion_scale(const EffectDesc &d, float out[2]) {
    out[0] = -float(d.input_width);
    out[1] = -float(d.input_height);
}

/* Returns nullptr when the effect can be created, else the reason. */
inline const char *validate_effect(const EffectDesc &d, uint32_t max_dimension) {
    if (!d.input_width || !d.input_height || d.input_width > d.output_width || d.input_height > d.output_height ||
        d.output_width > max_dimension || d.output_height > max_dimension)
        return "the output size must cover the input size and fit a 2D texture";
    if (!color_format(d.color).valid || !color_format(d.output).valid)
        return "unsupported color or output pixel format";
    if (!depth_format_valid(d.depth))
        return "unsupported depth pixel format";
    const bool denoised = d.kind == EffectKind::DenoisedScaler;
    if (d.motion != kRG16Float && !(denoised && d.motion == kRG32Float))
        return "unsupported motion pixel format";
    if (d.reactive != kInvalid && !(denoised ? scalar_format_valid(d.reactive) : d.reactive == kR8Unorm))
        return "unsupported reactive mask pixel format";
    if (d.kind == EffectKind::FrameInterpolator) {
        if (d.output_width < kMinInterpolationExtent || d.output_height < kMinInterpolationExtent)
            return "frame interpolation needs an output of at least 64x64";
        if (d.ui != kInvalid && !color_format(d.ui).valid)
            return "unsupported UI pixel format";
    }
    if (denoised) {
        if ((d.diffuse != kInvalid && !color_format(d.diffuse).valid) ||
            (d.specular != kInvalid && !color_format(d.specular).valid) ||
            (d.normal != kInvalid && !normal_format_valid(d.normal)) ||
            (d.roughness != kInvalid && !roughness_format_valid(d.roughness)) ||
            (d.hit_distance != kInvalid && !scalar_format_valid(d.hit_distance)) ||
            (d.denoise_mask != kInvalid && !scalar_format_valid(d.denoise_mask)) ||
            (d.overlay != kInvalid && !color_format(d.overlay).valid))
            return "unsupported denoiser input pixel format";
        if (d.dynamic_input && (!std::isfinite(d.min_scale) || !std::isfinite(d.max_scale) ||
                                d.min_scale <= 0.0f || d.min_scale > d.max_scale))
            return "invalid input content scale range";
    }
    return nullptr;
}

struct FrameParams {
    Size render;
    float jitter[2] = {};
    float motion_scale[2] = {-1.0f, -1.0f};
    float delta_ms = 16.667f;
    float near_plane = 0.1f;
    float far_plane = 1000.0f;
    float vertical_fov = 1.0f; /* radians */
    float pre_exposure = kDefaultPreExposure;
    float view_to_clip[16] = {};
    float world_to_view[16] = {};
    bool reset = kDefaultTemporalReset;
    bool ui_composited = false;
};

inline FrameParams default_frame_params(const EffectDesc &d) {
    FrameParams f;
    f.render = d.input();
    default_motion_scale(d, f.motion_scale);
    f.pre_exposure = kDefaultPreExposure;
    f.reset = kDefaultTemporalReset;
    return f;
}

inline bool needs_pre_exposure_pass(bool auto_exposure, float pre_exposure) {
    return !auto_exposure && std::isfinite(pre_exposure) && pre_exposure > 0.0f && pre_exposure != 1.0f;
}

/* Effective 1x1 exposure value fed to FSR 3.1 when manual exposure is combined with preExposure.
 * A nil exposureTexture is treated as e = 0.0f (1.0f / preExposure). */
inline float effective_pre_exposed_value(bool auto_exposure, float exposure, float pre_exposure) {
    if (!needs_pre_exposure_pass(auto_exposure, pre_exposure))
        return exposure;
    const float base = (exposure == 0.0f) ? 1.0f : exposure;
    return base / pre_exposure;
}

inline const char *validate_frame(const EffectDesc &d, const FrameParams &f) {
    if (!contains(d.input(), f.render) ||
        (!d.dynamic_input && (f.render.width != d.input_width || f.render.height != d.input_height)))
        return "input content size is outside the input textures";
    if (!std::isfinite(f.jitter[0]) || !std::isfinite(f.jitter[1]) ||
        !std::isfinite(f.motion_scale[0]) || !std::isfinite(f.motion_scale[1]))
        return "jitter offset and motion scale must be finite";
    if (!std::isfinite(f.delta_ms) || f.delta_ms <= 0.0f)
        return "delta time must be positive";
    if (!std::isfinite(f.near_plane) || !std::isfinite(f.far_plane) || f.near_plane <= 0.0f ||
        f.far_plane <= f.near_plane)
        return "the far plane must lie beyond a positive near plane";
    if (!(f.vertical_fov > 0.0f && f.vertical_fov < 3.141593f))
        return "field of view must be between 0 and 180 degrees";
    if (!std::isfinite(f.pre_exposure) || f.pre_exposure <= 0.0f)
        return "pre-exposure must be positive";
    return nullptr;
}

/* MetalFX scalers have no delta time property, so it is measured between encodes. */
inline float measured_delta_ms(uint64_t previous_ns, uint64_t now_ns, bool reset) {
    if (reset || !previous_ns || now_ns <= previous_ns)
        return 16.667f;
    const float ms = float(double(now_ns - previous_ns) / 1.0e6);
    return ms < 1.0f ? 1.0f : (ms > 250.0f ? 250.0f : ms);
}

/* Raw texel for the clear kernel. FidelityFX passes integer bits in the float array for
 * R32Uint only; other integer images can only be cleared to zero. */
inline bool clear_texel(uint64_t format, const float color[4], uint32_t out[4]) {
    if (format == kR8Uint || format == kRG16Sint) {
        for (int i = 0; i < 4; ++i)
            if (color[i] != 0.0f)
                return false;
        std::memset(out, 0, 4u * sizeof(uint32_t));
        return true;
    }
    std::memcpy(out, color, 4u * sizeof(uint32_t));
    return true;
}

} // namespace gm::native::fx

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_FX_PURE_H */
