#ifndef GARNET_FX_DENOISED_H
#define GARNET_FX_DENOISED_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "garnet_fx_denoise_params.h"
#include "garnet_fx_provider.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    GARNET_FX_DENOISED_ROUTE_NONE = 0,
    GARNET_FX_DENOISED_ROUTE_APPLE = 1,
    GARNET_FX_DENOISED_ROUTE_PROVIDER = 2,
    GARNET_FX_DENOISED_ROUTE_BUILTIN_CASCADE = 3,
} garnet_fx_denoised_route_t;

static inline garnet_fx_denoised_route_t garnet_fx_denoised_select_route(
    int is_ws, const char *backend, bool provider_has_denoised, bool builtin_available) {
    if (is_ws) return GARNET_FX_DENOISED_ROUTE_NONE;
    if (!backend || !backend[0] || strcmp(backend, "auto") == 0 || strcmp(backend, "fsr4") == 0) {
        if (provider_has_denoised) return GARNET_FX_DENOISED_ROUTE_PROVIDER;
        return builtin_available ? GARNET_FX_DENOISED_ROUTE_BUILTIN_CASCADE : GARNET_FX_DENOISED_ROUTE_NONE;
    }
    if (strcmp(backend, "fsr3") == 0) {
        return builtin_available ? GARNET_FX_DENOISED_ROUTE_BUILTIN_CASCADE : GARNET_FX_DENOISED_ROUTE_NONE;
    }
    if (strcmp(backend, "apple") == 0) {
        return GARNET_FX_DENOISED_ROUTE_APPLE;
    }
    return GARNET_FX_DENOISED_ROUTE_NONE;
}

static inline bool garnet_fx_denoised_color_format_valid(VkFormat format) {
    switch (format) {
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_B8G8R8A8_SRGB:
        return true;
    default:
        return false;
    }
}

static inline bool garnet_fx_denoised_normal_format_valid(VkFormat format) {
    switch (format) {
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R32G32B32A32_SFLOAT:
    case VK_FORMAT_R8G8B8A8_SNORM:
    case VK_FORMAT_R16G16B16A16_SNORM:
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R16G16_SNORM:
        return true;
    default:
        return false;
    }
}

static inline bool garnet_fx_denoised_normal_format_is_unorm(VkFormat format) {
    return format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
}

static inline bool garnet_fx_denoised_scalar_format_valid(VkFormat format) {
    switch (format) {
    case VK_FORMAT_R8_UNORM:
    case VK_FORMAT_R16_UNORM:
    case VK_FORMAT_R16_SFLOAT:
    case VK_FORMAT_R32_SFLOAT:
        return true;
    default:
        return false;
    }
}

static inline bool garnet_fx_denoised_roughness_format_valid(VkFormat format) {
    return garnet_fx_denoised_scalar_format_valid(format) ||
           format == VK_FORMAT_R8G8B8A8_UNORM ||
           format == VK_FORMAT_R16G16B16A16_SFLOAT;
}

static inline bool garnet_fx_denoised_validate_desc(const garnet_fx_effect_desc_t *desc,
                                                    uint32_t max_dim,
                                                    bool builtin_cascade) {
    if (!desc || !max_dim) return false;
    if (!desc->input_extent.width || !desc->input_extent.height ||
        desc->input_extent.width > desc->output_extent.width ||
        desc->input_extent.height > desc->output_extent.height ||
        desc->output_extent.width > max_dim || desc->output_extent.height > max_dim)
        return false;
    if (!garnet_fx_denoised_color_format_valid(desc->color_format) ||
        !garnet_fx_denoised_color_format_valid(desc->output_format))
        return false;
    if (builtin_cascade && desc->output_format != VK_FORMAT_R16G16B16A16_SFLOAT)
        return false;
    if (desc->depth_format != VK_FORMAT_D32_SFLOAT && desc->depth_format != VK_FORMAT_R32_SFLOAT)
        return false;
    if (desc->motion_format != VK_FORMAT_R16G16_SFLOAT &&
        (builtin_cascade || desc->motion_format != VK_FORMAT_R32G32_SFLOAT))
        return false;
    if (desc->diffuse_albedo_format != VK_FORMAT_UNDEFINED &&
        !garnet_fx_denoised_color_format_valid(desc->diffuse_albedo_format))
        return false;
    if (desc->specular_albedo_format != VK_FORMAT_UNDEFINED &&
        !garnet_fx_denoised_color_format_valid(desc->specular_albedo_format))
        return false;
    if (desc->normal_format != VK_FORMAT_UNDEFINED &&
        !garnet_fx_denoised_normal_format_valid(desc->normal_format))
        return false;
    if (desc->roughness_format != VK_FORMAT_UNDEFINED &&
        !garnet_fx_denoised_roughness_format_valid(desc->roughness_format))
        return false;
    if (desc->specular_hit_distance_format != VK_FORMAT_UNDEFINED &&
        !garnet_fx_denoised_scalar_format_valid(desc->specular_hit_distance_format))
        return false;
    if (desc->denoise_strength_mask_format != VK_FORMAT_UNDEFINED &&
        !garnet_fx_denoised_scalar_format_valid(desc->denoise_strength_mask_format))
        return false;
    if (desc->transparency_overlay_format != VK_FORMAT_UNDEFINED &&
        !garnet_fx_denoised_color_format_valid(desc->transparency_overlay_format))
        return false;
    if (desc->reactive_mask_format != VK_FORMAT_UNDEFINED) {
        if (builtin_cascade ? desc->reactive_mask_format != VK_FORMAT_R8_UNORM
                            : !garnet_fx_denoised_scalar_format_valid(desc->reactive_mask_format))
            return false;
    }
    if (desc->effect_flags & GARNET_FX_EFFECT_DYNAMIC_RESOLUTION) {
        if (!isfinite(desc->min_input_scale) || !isfinite(desc->max_input_scale) ||
            desc->min_input_scale <= 0.0f || desc->min_input_scale > desc->max_input_scale)
            return false;
    }
    return true;
}

static inline void garnet_fx_denoised_fill_ubo(garnet_fx_temporal_denoise_ubo_t *ubo,
                                               VkExtent2D render_size,
                                               VkExtent2D prev_render_size,
                                               VkExtent2D history_extent,
                                               float motion_scale_x,
                                               float motion_scale_y,
                                               float jitter_x,
                                               float jitter_y,
                                               float pre_exposure,
                                               const float view_to_clip[16],
                                               const float world_to_view[16],
                                               bool reset,
                                               bool reversed_depth,
                                               bool has_normal,
                                               VkFormat normal_format,
                                               bool has_mask) {
    const uint32_t render[2] = {render_size.width, render_size.height};
    const uint32_t prev[2] = {prev_render_size.width, prev_render_size.height};
    const uint32_t history[2] = {history_extent.width, history_extent.height};
    garnet_fx_temporal_denoise_params(ubo, render, prev, history, motion_scale_x, motion_scale_y,
                                      jitter_x, jitter_y, pre_exposure, view_to_clip, world_to_view,
                                      reset, reversed_depth, has_normal,
                                      garnet_fx_denoised_normal_format_is_unorm(normal_format), has_mask);
}

/* Pure-C reference math matching garnet_temporal_denoise.comp for offline verification. */
static inline float garnet_fx_denoised_smoothstep(float e0, float e1, float x) {
    if (e1 <= e0) return x < e0 ? 0.0f : 1.0f;
    float t = (x - e0) / (e1 - e0);
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    return t * t * (3.0f - 2.0f * t);
}

static inline bool garnet_fx_denoised_is_sky(float d, bool reversed_depth) {
    return reversed_depth ? (d <= 1.0e-6f) : (d >= 1.0f - 1.0e-6f);
}

static inline float garnet_fx_denoised_linear_depth(float d, const float view_to_clip[16], bool has_perspective) {
    if (!has_perspective) return d;
    const float p22 = view_to_clip[10];
    const float p23 = view_to_clip[11];
    const float p32 = view_to_clip[14];
    const float p33 = view_to_clip[15];
    const float denom = d * p23 - p22;
    if (fabsf(denom) <= 1.0e-6f) return 1.0e6f;
    return (p32 - d * p33) / denom;
}

static inline float garnet_fx_denoised_compute_weight(const garnet_fx_temporal_denoise_ubo_t *ubo,
                                                      float px, float py,
                                                      float mv_x, float mv_y,
                                                      float cur_depth, float prev_depth,
                                                      const float cur_normal[3], const float prev_normal[3],
                                                      float denoise_mask) {
    if (!ubo || (ubo->flags & GARNET_FX_DENOISE_FLAG_RESET) != 0u) return 0.0f;
    const float prev_px = (px + 0.5f) + mv_x * ubo->motion_scale[0];
    const float prev_py = (py + 0.5f) + mv_y * ubo->motion_scale[1];
    if (!isfinite(prev_px) || !isfinite(prev_py) ||
        prev_px < 0.0f || prev_py < 0.0f ||
        prev_px >= (float)ubo->render_size[0] || prev_py >= (float)ubo->render_size[1])
        return 0.0f;

    const bool reversed = (ubo->flags & GARNET_FX_DENOISE_FLAG_REVERSED_DEPTH) != 0u;
    const bool persp = (ubo->flags & GARNET_FX_DENOISE_FLAG_HAS_PERSPECTIVE) != 0u;
    const bool has_normal = (ubo->flags & GARNET_FX_DENOISE_FLAG_HAS_NORMAL) != 0u;
    const bool has_mask = (ubo->flags & GARNET_FX_DENOISE_FLAG_HAS_MASK) != 0u;

    const bool cur_sky = garnet_fx_denoised_is_sky(cur_depth, reversed);
    const bool prev_sky = garnet_fx_denoised_is_sky(prev_depth, reversed);
    if (cur_sky != prev_sky) return 0.0f;

    float grazing = 1.0f;
    float normal_conf = 1.0f;
    if (has_normal && cur_normal && prev_normal) {
        float cl = sqrtf(cur_normal[0] * cur_normal[0] + cur_normal[1] * cur_normal[1] + cur_normal[2] * cur_normal[2]);
        float pl = sqrtf(prev_normal[0] * prev_normal[0] + prev_normal[1] * prev_normal[1] + prev_normal[2] * prev_normal[2]);
        if (cl > 1.0e-4f && pl > 1.0e-4f) {
            float cn[3] = {cur_normal[0] / cl, cur_normal[1] / cl, cur_normal[2] / cl};
            float pn[3] = {prev_normal[0] / pl, prev_normal[1] / pl, prev_normal[2] / pl};
            float ndot = cn[0] * pn[0] + cn[1] * pn[1] + cn[2] * pn[2];
            normal_conf = garnet_fx_denoised_smoothstep(ubo->normal_threshold - 0.15f, ubo->normal_threshold + 0.05f, ndot);
            /* Column-major 3x3 world_to_view * cn: view-space Z is row 2 */
            float vz = ubo->world_to_view[2] * cn[0] + ubo->world_to_view[6] * cn[1] + ubo->world_to_view[10] * cn[2];
            grazing = fabsf(vz);
            if (grazing < 0.15f) grazing = 0.15f;
            if (grazing > 1.0f) grazing = 1.0f;
        }
    }

    float depth_conf = 1.0f;
    if (!cur_sky) {
        const float zc = garnet_fx_denoised_linear_depth(cur_depth, ubo->view_to_clip, persp);
        const float zp = garnet_fx_denoised_linear_depth(prev_depth, ubo->view_to_clip, persp);
        const float azc = fabsf(zc), azp = fabsf(zp);
        float denom = azc > azp ? azc : azp;
        if (denom < 1.0e-4f) denom = 1.0e-4f;
        const float rel_err = fabsf(zc - zp) / denom;
        const float eff_thresh = ubo->depth_threshold / grazing;
        depth_conf = 1.0f - garnet_fx_denoised_smoothstep(eff_thresh * 0.5f, eff_thresh * 2.0f, rel_err);
    }

    float mask_scale = 1.0f;
    if (has_mask) {
        float opt_out = isfinite(denoise_mask) ? denoise_mask : 0.0f;
        if (opt_out < 0.0f) opt_out = 0.0f;
        if (opt_out > 1.0f) opt_out = 1.0f;
        mask_scale = 1.0f - opt_out;
    }

    return ubo->blend_alpha_max * depth_conf * normal_conf * mask_scale;
}

static inline void garnet_fx_denoised_variance_clamp(const float samples_rgb[9][3],
                                                     const float history_rgb[3],
                                                     float gamma,
                                                     float out_rgb[3]) {
    float sum[3] = {0.0f, 0.0f, 0.0f};
    float sum_sq[3] = {0.0f, 0.0f, 0.0f};
    for (int i = 0; i < 9; ++i) {
        for (int c = 0; c < 3; ++c) {
            float s = samples_rgb[i][c];
            if (s < 0.0f) s = 0.0f;
            if (s > 65504.0f) s = 65504.0f;
            sum[c] += s;
            sum_sq[c] += s * s;
        }
    }
    for (int c = 0; c < 3; ++c) {
        const float mu = sum[c] / 9.0f;
        float var = (sum_sq[c] / 9.0f) - mu * mu;
        if (var < 0.0f) var = 0.0f;
        const float sigma = sqrtf(var) * gamma;
        float lo = mu - sigma;
        if (lo < 0.0f) lo = 0.0f;
        const float hi = mu + sigma;
        float h = history_rgb[c];
        if (h < 0.0f) h = 0.0f;
        if (h > 65504.0f) h = 65504.0f;
        if (h < lo) h = lo;
        if (h > hi) h = hi;
        out_rgb[c] = h;
    }
}

static inline void garnet_fx_spatial_denoise_fill_ubo(garnet_fx_spatial_denoise_ubo_t *ubo,
                                                      VkExtent2D render_size,
                                                      float pre_exposure,
                                                      const float view_to_clip[16],
                                                      bool reversed_depth,
                                                      bool has_diffuse_albedo,
                                                      bool has_specular_albedo,
                                                      bool has_normal,
                                                      VkFormat normal_format,
                                                      bool has_roughness,
                                                      bool has_hit_dist,
                                                      bool has_mask,
                                                      bool has_transparency) {
    const uint32_t render[2] = {render_size.width, render_size.height};
    garnet_fx_spatial_denoise_params(ubo, render, pre_exposure, view_to_clip, reversed_depth,
                                     has_diffuse_albedo, has_specular_albedo, has_normal,
                                     garnet_fx_denoised_normal_format_is_unorm(normal_format),
                                     has_roughness, has_hit_dist, has_mask, has_transparency);
}

/* Pure-C reference math matching garnet_spatial_denoise.comp for offline ASan/UBSan oracle tests. */
static inline void garnet_fx_spatial_effective_albedo(const float diffuse[3], bool has_diffuse,
                                                      const float specular[3], bool has_specular,
                                                      float eps, float out[3]) {
    if (!has_diffuse && !has_specular) {
        out[0] = out[1] = out[2] = 1.0f;
        return;
    }
    for (int c = 0; c < 3; ++c) {
        float a = 0.0f;
        if (has_diffuse && diffuse) {
            float d = isfinite(diffuse[c]) ? diffuse[c] : 0.0f;
            if (d < 0.0f) d = 0.0f;
            if (d > 65504.0f) d = 65504.0f;
            a += d;
        }
        if (has_specular && specular) {
            float s = isfinite(specular[c]) ? specular[c] : 0.0f;
            if (s < 0.0f) s = 0.0f;
            if (s > 65504.0f) s = 65504.0f;
            a += s;
        }
        out[c] = a > eps ? a : eps;
    }
}

static inline void garnet_fx_spatial_demodulate(const float color[3], const float albedo[3], float out[3]) {
    for (int c = 0; c < 3; ++c) {
        float v = (color && isfinite(color[c])) ? color[c] : 0.0f;
        if (v < 0.0f) v = 0.0f;
        if (v > 65504.0f) v = 65504.0f;
        float a = (albedo && albedo[c] > 1.0e-6f) ? albedo[c] : 1.0f;
        out[c] = v / a;
    }
}

static inline void garnet_fx_spatial_remodulate(const float demod[3], const float albedo[3], float out[3]) {
    for (int c = 0; c < 3; ++c) {
        float v = demod[c] * albedo[c];
        if (!isfinite(v) || v < 0.0f) v = 0.0f;
        if (v > 65504.0f) v = 65504.0f;
        out[c] = v;
    }
}

static inline float garnet_fx_spatial_luma(const float rgb[3]) {
    return rgb[0] * 0.2126f + rgb[1] * 0.7152f + rgb[2] * 0.0722f;
}

static inline float garnet_fx_spatial_edge_weight(const garnet_fx_spatial_denoise_ubo_t *ubo,
                                                  int dx, int dy,
                                                  float c_depth, float t_depth,
                                                  const float c_normal[3], const float t_normal[3],
                                                  float c_luma, float t_luma,
                                                  float c_rough, float t_rough,
                                                  float c_hit, float t_hit) {
    if (!ubo) return 0.0f;
    const bool reversed = (ubo->flags & GARNET_FX_SPATIAL_FLAG_REVERSED_DEPTH) != 0u;
    const bool persp = (ubo->flags & GARNET_FX_SPATIAL_FLAG_HAS_PERSPECTIVE) != 0u;
    if (garnet_fx_denoised_is_sky(c_depth, reversed) || garnet_fx_denoised_is_sky(t_depth, reversed))
        return 0.0f;

    float w = 1.0f;
    const float cz = garnet_fx_denoised_linear_depth(c_depth, ubo->view_to_clip, persp);
    const float tz = garnet_fx_denoised_linear_depth(t_depth, ubo->view_to_clip, persp);
    float zden = fabsf(cz) > fabsf(tz) ? fabsf(cz) : fabsf(tz);
    if (zden < 1.0e-4f) zden = 1.0e-4f;
    const float rel_z = fabsf(cz - tz) / zden;
    const float dsig = ubo->depth_sigma > 1.0e-4f ? ubo->depth_sigma : 1.0e-4f;
    w *= expf(-rel_z / dsig);

    if ((ubo->flags & GARNET_FX_SPATIAL_FLAG_HAS_NORMAL) != 0u && c_normal && t_normal) {
        const float cl = sqrtf(c_normal[0] * c_normal[0] + c_normal[1] * c_normal[1] + c_normal[2] * c_normal[2]);
        const float tl = sqrtf(t_normal[0] * t_normal[0] + t_normal[1] * t_normal[1] + t_normal[2] * t_normal[2]);
        if (cl > 1.0e-4f && tl > 1.0e-4f) {
            float ndot = (c_normal[0] * t_normal[0] + c_normal[1] * t_normal[1] + c_normal[2] * t_normal[2]) / (cl * tl);
            if (ndot < 0.0f) ndot = 0.0f;
            w *= powf(ndot, ubo->normal_power);
        }
    }

    if ((ubo->flags & GARNET_FX_SPATIAL_FLAG_HAS_ROUGHNESS) != 0u) {
        const float rsig = ubo->roughness_sigma > 1.0e-3f ? ubo->roughness_sigma : 1.0e-3f;
        w *= expf(-fabsf(c_rough - t_rough) / rsig);
    }

    if ((ubo->flags & GARNET_FX_SPATIAL_FLAG_HAS_HIT_DIST) != 0u) {
        const float ch = c_hit > 0.0f ? c_hit : 0.0f;
        const float th = t_hit > 0.0f ? t_hit : 0.0f;
        float hscale = ch > th ? ch : th;
        if (hscale < 0.25f) hscale = 0.25f;
        w *= expf(-fabsf(ch - th) / hscale);
        const float r2 = (float)(dx * dx + dy * dy);
        if (ch < 0.5f && r2 > 0.0f) {
            float t = ch * 2.0f;
            if (t > 1.0f) t = 1.0f;
            const float contact_tighten = 0.35f + (1.0f - 0.35f) * t;
            w *= expf(-r2 * (1.0f - contact_tighten));
        }
    }

    float lbase = c_luma > 0.05f ? c_luma : 0.05f;
    float lsig = ubo->luma_sigma * lbase;
    if (lsig < 1.0e-4f) lsig = 1.0e-4f;
    w *= expf(-fabsf(c_luma - t_luma) / lsig);
    return w;
}

static inline float garnet_fx_spatial_effective_strength(const garnet_fx_spatial_denoise_ubo_t *ubo,
                                                       float denoise_mask,
                                                       float overlay_alpha) {
    if (!ubo) return 0.0f;
    float m = 0.0f;
    if ((ubo->flags & GARNET_FX_SPATIAL_FLAG_HAS_MASK) != 0u && isfinite(denoise_mask)) {
        m = denoise_mask < 0.0f ? 0.0f : (denoise_mask > 1.0f ? 1.0f : denoise_mask);
    }
    float oa = 0.0f;
    if ((ubo->flags & GARNET_FX_SPATIAL_FLAG_HAS_TRANSPARENCY) != 0u && isfinite(overlay_alpha)) {
        oa = overlay_alpha < 0.0f ? 0.0f : (overlay_alpha > 1.0f ? 1.0f : overlay_alpha);
    }
    return (1.0f - m) * (1.0f - oa);
}

#ifdef __cplusplus
}
#endif

#endif
