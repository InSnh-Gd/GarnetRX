/* Denoise constant blocks shared by the Vulkan and native MetalFX backends. */
#ifndef GARNET_FX_DENOISE_PARAMS_H
#define GARNET_FX_DENOISE_PARAMS_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    GARNET_FX_DENOISE_FLAG_RESET           = 1u << 0,
    GARNET_FX_DENOISE_FLAG_REVERSED_DEPTH  = 1u << 1,
    GARNET_FX_DENOISE_FLAG_HAS_NORMAL      = 1u << 2,
    GARNET_FX_DENOISE_FLAG_NORMAL_UNORM    = 1u << 3,
    GARNET_FX_DENOISE_FLAG_HAS_MASK        = 1u << 4,
    GARNET_FX_DENOISE_FLAG_HAS_PERSPECTIVE = 1u << 5,
};

typedef enum {
    GARNET_FX_DENOISE_QUALITY_TEMPORAL = 0,
    GARNET_FX_DENOISE_QUALITY_SPATIAL  = 1,
} garnet_fx_denoise_quality_t;

static inline garnet_fx_denoise_quality_t garnet_fx_denoised_parse_quality(const char *env) {
    if (env && strcmp(env, "spatial") == 0) return GARNET_FX_DENOISE_QUALITY_SPATIAL;
    return GARNET_FX_DENOISE_QUALITY_TEMPORAL;
}

enum {
    GARNET_FX_SPATIAL_FLAG_REVERSED_DEPTH      = 1u << 0,
    GARNET_FX_SPATIAL_FLAG_HAS_DIFFUSE_ALBEDO  = 1u << 1,
    GARNET_FX_SPATIAL_FLAG_HAS_SPECULAR_ALBEDO = 1u << 2,
    GARNET_FX_SPATIAL_FLAG_HAS_NORMAL          = 1u << 3,
    GARNET_FX_SPATIAL_FLAG_NORMAL_UNORM        = 1u << 4,
    GARNET_FX_SPATIAL_FLAG_HAS_ROUGHNESS       = 1u << 5,
    GARNET_FX_SPATIAL_FLAG_HAS_HIT_DIST        = 1u << 6,
    GARNET_FX_SPATIAL_FLAG_HAS_MASK            = 1u << 7,
    GARNET_FX_SPATIAL_FLAG_HAS_TRANSPARENCY    = 1u << 8,
    GARNET_FX_SPATIAL_FLAG_HAS_PERSPECTIVE     = 1u << 9,
};

typedef struct {
    uint32_t render_size[2];
    uint32_t flags;
    float pre_exposure;
    float depth_sigma;
    float normal_power;
    float luma_sigma;
    float roughness_sigma;
    float albedo_epsilon;
    float pad[3];
    float view_to_clip[16];
} garnet_fx_spatial_denoise_ubo_t;

typedef struct {
    uint32_t render_size[2];
    uint32_t prev_render_size[2];
    uint32_t history_extent[2];
    uint32_t flags;
    float pre_exposure;
    float motion_scale[2];
    float jitter_offset[2];
    float blend_alpha_max;
    float variance_gamma;
    float depth_threshold;
    float normal_threshold;
    float view_to_clip[16];
    float world_to_view[16];
} garnet_fx_temporal_denoise_ubo_t;

static inline bool garnet_fx_denoised_matrix_is_perspective(const float view_to_clip[16]) {
    if (!view_to_clip) return false;
    for (int i = 0; i < 16; ++i) {
        if (!isfinite(view_to_clip[i])) return false;
    }
    return fabsf(view_to_clip[11]) > 1.0e-5f;
}

static inline void garnet_fx_temporal_denoise_params(garnet_fx_temporal_denoise_ubo_t *ubo,
                                                     const uint32_t render_size[2],
                                                     const uint32_t prev_render_size[2],
                                                     const uint32_t history_extent[2],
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
                                                     bool normal_unorm,
                                                     bool has_mask) {
    static const float identity[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };
    memset(ubo, 0, sizeof(*ubo));
    ubo->render_size[0] = render_size[0];
    ubo->render_size[1] = render_size[1];
    ubo->prev_render_size[0] = prev_render_size[0] ? prev_render_size[0] : render_size[0];
    ubo->prev_render_size[1] = prev_render_size[1] ? prev_render_size[1] : render_size[1];
    ubo->history_extent[0] = history_extent[0];
    ubo->history_extent[1] = history_extent[1];
    ubo->pre_exposure = (isfinite(pre_exposure) && pre_exposure > 0.0f) ? pre_exposure : 1.0f;
    ubo->motion_scale[0] = isfinite(motion_scale_x) ? motion_scale_x : 1.0f;
    ubo->motion_scale[1] = isfinite(motion_scale_y) ? motion_scale_y : 1.0f;
    ubo->jitter_offset[0] = isfinite(jitter_x) ? jitter_x : 0.0f;
    ubo->jitter_offset[1] = isfinite(jitter_y) ? jitter_y : 0.0f;
    ubo->blend_alpha_max = 0.80f;
    ubo->variance_gamma = 1.25f;
    ubo->depth_threshold = 0.05f;
    ubo->normal_threshold = 0.85f;

    bool v2c_valid = view_to_clip != NULL;
    for (int i = 0; v2c_valid && i < 16; ++i) v2c_valid = isfinite(view_to_clip[i]);
    bool w2v_valid = world_to_view != NULL;
    for (int i = 0; w2v_valid && i < 16; ++i) w2v_valid = isfinite(world_to_view[i]);
    memcpy(ubo->view_to_clip, v2c_valid ? view_to_clip : identity, sizeof(ubo->view_to_clip));
    memcpy(ubo->world_to_view, w2v_valid ? world_to_view : identity, sizeof(ubo->world_to_view));

    uint32_t flags = 0u;
    if (reset) flags |= GARNET_FX_DENOISE_FLAG_RESET;
    if (reversed_depth) flags |= GARNET_FX_DENOISE_FLAG_REVERSED_DEPTH;
    if (has_normal) {
        flags |= GARNET_FX_DENOISE_FLAG_HAS_NORMAL;
        if (normal_unorm)
            flags |= GARNET_FX_DENOISE_FLAG_NORMAL_UNORM;
    }
    if (has_mask) flags |= GARNET_FX_DENOISE_FLAG_HAS_MASK;
    if (garnet_fx_denoised_matrix_is_perspective(ubo->view_to_clip))
        flags |= GARNET_FX_DENOISE_FLAG_HAS_PERSPECTIVE;
    ubo->flags = flags;
}

static inline void garnet_fx_spatial_denoise_params(garnet_fx_spatial_denoise_ubo_t *ubo,
                                                    const uint32_t render_size[2],
                                                    float pre_exposure,
                                                    const float view_to_clip[16],
                                                    bool reversed_depth,
                                                    bool has_diffuse_albedo,
                                                    bool has_specular_albedo,
                                                    bool has_normal,
                                                    bool normal_unorm,
                                                    bool has_roughness,
                                                    bool has_hit_dist,
                                                    bool has_mask,
                                                    bool has_transparency) {
    static const float identity[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };
    memset(ubo, 0, sizeof(*ubo));
    ubo->render_size[0] = render_size[0];
    ubo->render_size[1] = render_size[1];
    ubo->pre_exposure = (isfinite(pre_exposure) && pre_exposure > 0.0f) ? pre_exposure : 1.0f;
    ubo->depth_sigma = 0.05f;
    ubo->normal_power = 32.0f;
    ubo->luma_sigma = 0.75f;
    ubo->roughness_sigma = 0.15f;
    ubo->albedo_epsilon = 0.005f;

    bool v2c_valid = view_to_clip != NULL;
    for (int i = 0; v2c_valid && i < 16; ++i) v2c_valid = isfinite(view_to_clip[i]);
    memcpy(ubo->view_to_clip, v2c_valid ? view_to_clip : identity, sizeof(ubo->view_to_clip));

    uint32_t flags = 0u;
    if (reversed_depth) flags |= GARNET_FX_SPATIAL_FLAG_REVERSED_DEPTH;
    if (has_diffuse_albedo) flags |= GARNET_FX_SPATIAL_FLAG_HAS_DIFFUSE_ALBEDO;
    if (has_specular_albedo) flags |= GARNET_FX_SPATIAL_FLAG_HAS_SPECULAR_ALBEDO;
    if (has_normal) {
        flags |= GARNET_FX_SPATIAL_FLAG_HAS_NORMAL;
        if (normal_unorm)
            flags |= GARNET_FX_SPATIAL_FLAG_NORMAL_UNORM;
    }
    if (has_roughness) flags |= GARNET_FX_SPATIAL_FLAG_HAS_ROUGHNESS;
    if (has_hit_dist) flags |= GARNET_FX_SPATIAL_FLAG_HAS_HIT_DIST;
    if (has_mask) flags |= GARNET_FX_SPATIAL_FLAG_HAS_MASK;
    if (has_transparency) flags |= GARNET_FX_SPATIAL_FLAG_HAS_TRANSPARENCY;
    if (garnet_fx_denoised_matrix_is_perspective(ubo->view_to_clip))
        flags |= GARNET_FX_SPATIAL_FLAG_HAS_PERSPECTIVE;
    ubo->flags = flags;
}

#ifdef __cplusplus
}
#endif

#endif
