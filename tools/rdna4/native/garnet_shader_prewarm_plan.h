/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * garnet_shader_prewarm_plan.h - Linux-testable shader precompilation corpus,
 * category selection, bounded time/memory watchdog, and skip/deferral policy
 * shared by garnet-shader-prewarm.m and host unit tests.
 */
#ifndef GARNET_SHADER_PREWARM_PLAN_H
#define GARNET_SHADER_PREWARM_PLAN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum GarnetPrewarmCategory {
    GARNET_PREWARM_CAT_INTERNAL_META      = (1u << 0),
    GARNET_PREWARM_CAT_UI_2D              = (1u << 1),
    GARNET_PREWARM_CAT_COMPUTE_PRIMITIVES = (1u << 2),
    GARNET_PREWARM_CAT_ALL =
        GARNET_PREWARM_CAT_INTERNAL_META |
        GARNET_PREWARM_CAT_UI_2D |
        GARNET_PREWARM_CAT_COMPUTE_PRIMITIVES,
} GarnetPrewarmCategory;

typedef enum GarnetPrewarmKind {
    GARNET_PREWARM_KIND_COMPUTE = 0,
    GARNET_PREWARM_KIND_RENDER  = 1,
} GarnetPrewarmKind;

typedef enum GarnetPrewarmPixelFormat {
    GARNET_PREWARM_PF_NONE         = 0,
    GARNET_PREWARM_PF_BGRA8_UNORM  = 1,
    GARNET_PREWARM_PF_BGRA8_SRGB   = 2,
    GARNET_PREWARM_PF_RGBA16_FLOAT = 3,
    GARNET_PREWARM_PF_RGB10A2      = 4,
} GarnetPrewarmPixelFormat;

typedef enum GarnetPrewarmBlendMode {
    GARNET_PREWARM_BLEND_NONE   = 0,
    GARNET_PREWARM_BLEND_ALPHA  = 1,
    GARNET_PREWARM_BLEND_PREMUL = 2,
} GarnetPrewarmBlendMode;

typedef enum GarnetPrewarmStopReason {
    GARNET_PREWARM_STOP_NONE      = 0,
    GARNET_PREWARM_STOP_WALL_TIME = 1,
    GARNET_PREWARM_STOP_MEMORY    = 2,
} GarnetPrewarmStopReason;

typedef enum GarnetPrewarmDecision {
    GARNET_PREWARM_DECISION_RUN             = 0,
    GARNET_PREWARM_DECISION_SKIP_ENV        = 1,
    GARNET_PREWARM_DECISION_DEFER_NO_DRIVER = 2,
    GARNET_PREWARM_DECISION_DEFER_NO_METAL  = 3,
} GarnetPrewarmDecision;

typedef struct GarnetPrewarmItem {
    const char              *id;
    uint32_t                 category;
    GarnetPrewarmKind        kind;
    const char              *vertex_fn;
    const char              *fragment_fn;
    const char              *compute_fn;
    GarnetPrewarmPixelFormat pixel_format;
    GarnetPrewarmBlendMode   blend_mode;
    uint32_t                 estimated_cost_ms;
    const char              *msl_source;
} GarnetPrewarmItem;

typedef struct GarnetPrewarmBudget {
    uint64_t max_wall_time_ms;
    uint64_t max_memory_bytes;
    uint32_t max_pipelines; /* 0 = no explicit pipeline count cap */
    uint32_t category_mask;
} GarnetPrewarmBudget;

static const uint64_t kGarnetPrewarmDefaultWallTimeMs  = 45000ull;
static const uint64_t kGarnetPrewarmMinWallTimeMs      = 1000ull;
static const uint64_t kGarnetPrewarmMaxWallTimeMs      = 600000ull;
static const uint64_t kGarnetPrewarmDefaultMemoryBytes = 512ull * 1024ull * 1024ull;
static const uint64_t kGarnetPrewarmMinMemoryBytes     = 64ull * 1024ull * 1024ull;
static const uint64_t kGarnetPrewarmMaxMemoryBytes     = 4096ull * 1024ull * 1024ull;

static inline const GarnetPrewarmItem *garnet_prewarm_corpus(size_t *out_count) {
    static const GarnetPrewarmItem kCorpus[] = {
        /* ---- Internal meta / blit / copy / fill / resolve / FSR3 / BVH8 ---- */
        {
            "meta_buffer_copy",
            GARNET_PREWARM_CAT_INTERNAL_META,
            GARNET_PREWARM_KIND_COMPUTE,
            NULL, NULL, "meta_buffer_copy",
            GARNET_PREWARM_PF_NONE, GARNET_PREWARM_BLEND_NONE, 15u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "kernel void meta_buffer_copy(device const uint4 *src [[buffer(0)]],\n"
            "                             device uint4 *dst [[buffer(1)]],\n"
            "                             constant uint &count [[buffer(2)]],\n"
            "                             uint gid [[thread_position_in_grid]]) {\n"
            "    if (gid < count) dst[gid] = src[gid];\n"
            "}\n"
        },
        {
            "meta_buffer_fill",
            GARNET_PREWARM_CAT_INTERNAL_META,
            GARNET_PREWARM_KIND_COMPUTE,
            NULL, NULL, "meta_buffer_fill",
            GARNET_PREWARM_PF_NONE, GARNET_PREWARM_BLEND_NONE, 12u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "kernel void meta_buffer_fill(device uint *dst [[buffer(0)]],\n"
            "                             constant uint2 &params [[buffer(1)]],\n"
            "                             uint gid [[thread_position_in_grid]]) {\n"
            "    if (gid < params.x) dst[gid] = params.y;\n"
            "}\n"
        },
        {
            "meta_tex2d_blit",
            GARNET_PREWARM_CAT_INTERNAL_META,
            GARNET_PREWARM_KIND_COMPUTE,
            NULL, NULL, "meta_tex2d_blit",
            GARNET_PREWARM_PF_NONE, GARNET_PREWARM_BLEND_NONE, 20u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "kernel void meta_tex2d_blit(texture2d<float, access::read> src [[texture(0)]],\n"
            "                            texture2d<float, access::write> dst [[texture(1)]],\n"
            "                            uint2 gid [[thread_position_in_grid]]) {\n"
            "    if (gid.x < dst.get_width() && gid.y < dst.get_height()) {\n"
            "        dst.write(src.read(gid), gid);\n"
            "    }\n"
            "}\n"
        },
        {
            "meta_msaa_resolve",
            GARNET_PREWARM_CAT_INTERNAL_META,
            GARNET_PREWARM_KIND_COMPUTE,
            NULL, NULL, "meta_msaa_resolve",
            GARNET_PREWARM_PF_NONE, GARNET_PREWARM_BLEND_NONE, 25u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "kernel void meta_msaa_resolve(texture2d_ms<float, access::read> src [[texture(0)]],\n"
            "                              texture2d<float, access::write> dst [[texture(1)]],\n"
            "                              uint2 gid [[thread_position_in_grid]]) {\n"
            "    if (gid.x >= dst.get_width() || gid.y >= dst.get_height()) return;\n"
            "    uint n = src.get_num_samples();\n"
            "    float4 acc = float4(0.0);\n"
            "    for (uint s = 0; s < n; ++s) acc += src.read(gid, s);\n"
            "    dst.write(acc / float(max(n, 1u)), gid);\n"
            "}\n"
        },
        {
            "meta_fsr3_rcas",
            GARNET_PREWARM_CAT_INTERNAL_META,
            GARNET_PREWARM_KIND_COMPUTE,
            NULL, NULL, "meta_fsr3_rcas",
            GARNET_PREWARM_PF_NONE, GARNET_PREWARM_BLEND_NONE, 35u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "kernel void meta_fsr3_rcas(texture2d<float, access::read> src [[texture(0)]],\n"
            "                           texture2d<float, access::write> dst [[texture(1)]],\n"
            "                           constant float &sharpness [[buffer(0)]],\n"
            "                           uint2 gid [[thread_position_in_grid]]) {\n"
            "    uint w = dst.get_width(), h = dst.get_height();\n"
            "    if (gid.x >= w || gid.y >= h) return;\n"
            "    float3 e = src.read(gid).rgb;\n"
            "    float3 b = src.read(uint2(gid.x, gid.y > 0 ? gid.y - 1 : 0)).rgb;\n"
            "    float3 d = src.read(uint2(gid.x > 0 ? gid.x - 1 : 0, gid.y)).rgb;\n"
            "    float3 f = src.read(uint2(min(gid.x + 1, w - 1), gid.y)).rgb;\n"
            "    float3 h0 = src.read(uint2(gid.x, min(gid.y + 1, h - 1))).rgb;\n"
            "    float3 mn = min(min(b, d), min(f, min(h0, e)));\n"
            "    float3 mx = max(max(b, d), max(f, max(h0, e)));\n"
            "    float3 amp = clamp(min(mn, 1.0 - mx) / max(mx, 1e-4), 0.0, 1.0);\n"
            "    float wgt = -0.1875 * sharpness * sqrt(max(amp.g, 0.0));\n"
            "    float3 outc = clamp((e + wgt * (b + d + f + h0)) / (1.0 + 4.0 * wgt), 0.0, 1.0);\n"
            "    dst.write(float4(outc, 1.0), gid);\n"
            "}\n"
        },
        {
            "meta_fsr3_easu",
            GARNET_PREWARM_CAT_INTERNAL_META,
            GARNET_PREWARM_KIND_COMPUTE,
            NULL, NULL, "meta_fsr3_easu",
            GARNET_PREWARM_PF_NONE, GARNET_PREWARM_BLEND_NONE, 40u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "kernel void meta_fsr3_easu(texture2d<float, access::sample> src [[texture(0)]],\n"
            "                           texture2d<float, access::write> dst [[texture(1)]],\n"
            "                           constant float4 &scaleBias [[buffer(0)]],\n"
            "                           uint2 gid [[thread_position_in_grid]]) {\n"
            "    uint w = dst.get_width(), h = dst.get_height();\n"
            "    if (gid.x >= w || gid.y >= h) return;\n"
            "    constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
            "    float2 uv = (float2(gid) + 0.5) * scaleBias.xy + scaleBias.zw;\n"
            "    float2 dx = float2(scaleBias.x, 0.0), dy = float2(0.0, scaleBias.y);\n"
            "    float4 c = src.sample(s, uv);\n"
            "    float4 n = src.sample(s, uv - dy) + src.sample(s, uv + dy);\n"
            "    float4 m = src.sample(s, uv - dx) + src.sample(s, uv + dx);\n"
            "    dst.write(clamp(0.6 * c + 0.1 * (n + m), 0.0, 1.0), gid);\n"
            "}\n"
        },
        {
            "meta_bvh8_aabb_refit",
            GARNET_PREWARM_CAT_INTERNAL_META,
            GARNET_PREWARM_KIND_COMPUTE,
            NULL, NULL, "meta_bvh8_aabb_refit",
            GARNET_PREWARM_PF_NONE, GARNET_PREWARM_BLEND_NONE, 30u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "struct Aabb { float4 lo; float4 hi; };\n"
            "kernel void meta_bvh8_aabb_refit(device const Aabb *children [[buffer(0)]],\n"
            "                                 device Aabb *parents [[buffer(1)]],\n"
            "                                 constant uint &nodeCount [[buffer(2)]],\n"
            "                                 uint gid [[thread_position_in_grid]]) {\n"
            "    if (gid >= nodeCount) return;\n"
            "    Aabb acc = children[gid * 8u];\n"
            "    for (uint i = 1u; i < 8u; ++i) {\n"
            "        Aabb c = children[gid * 8u + i];\n"
            "        acc.lo = min(acc.lo, c.lo);\n"
            "        acc.hi = max(acc.hi, c.hi);\n"
            "    }\n"
            "    parents[gid] = acc;\n"
            "}\n"
        },
        {
            "meta_bvh8_ray_intersect",
            GARNET_PREWARM_CAT_INTERNAL_META,
            GARNET_PREWARM_KIND_COMPUTE,
            NULL, NULL, "meta_bvh8_ray_intersect",
            GARNET_PREWARM_PF_NONE, GARNET_PREWARM_BLEND_NONE, 45u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "struct Ray { float3 orig; float tmin; float3 invDir; float tmax; };\n"
            "struct Box { float3 lo; float pad0; float3 hi; float pad1; };\n"
            "kernel void meta_bvh8_ray_intersect(device const Ray *rays [[buffer(0)]],\n"
            "                                    device const Box *boxes [[buffer(1)]],\n"
            "                                    device uint *hits [[buffer(2)]],\n"
            "                                    constant uint &count [[buffer(3)]],\n"
            "                                    uint gid [[thread_position_in_grid]]) {\n"
            "    if (gid >= count) return;\n"
            "    Ray r = rays[gid];\n"
            "    uint mask = 0u;\n"
            "    for (uint i = 0u; i < 8u; ++i) {\n"
            "        Box b = boxes[i];\n"
            "        float3 t0 = (b.lo - r.orig) * r.invDir;\n"
            "        float3 t1 = (b.hi - r.orig) * r.invDir;\n"
            "        float3 lo = min(t0, t1), hi = max(t0, t1);\n"
            "        float tn = max(r.tmin, max(lo.x, max(lo.y, lo.z)));\n"
            "        float tf = min(r.tmax, min(hi.x, min(hi.y, hi.z)));\n"
            "        if (tf >= tn) mask |= (1u << i);\n"
            "    }\n"
            "    hits[gid] = mask;\n"
            "}\n"
        },

        /* ---- Common 2D / UI / CoreAnimation / sRGB / HDR10 render pipelines ---- */
        {
            "ui_solid_quad_bgra8",
            GARNET_PREWARM_CAT_UI_2D,
            GARNET_PREWARM_KIND_RENDER,
            "vs_quad", "fs_solid", NULL,
            GARNET_PREWARM_PF_BGRA8_UNORM, GARNET_PREWARM_BLEND_NONE, 20u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "struct VOut { float4 pos [[position]]; float2 uv; };\n"
            "vertex VOut vs_quad(uint vid [[vertex_id]]) {\n"
            "    float2 p = float2((vid & 1u) ? 1.0 : -1.0, (vid & 2u) ? 1.0 : -1.0);\n"
            "    VOut o; o.pos = float4(p, 0.0, 1.0); o.uv = p * 0.5 + 0.5; return o;\n"
            "}\n"
            "fragment float4 fs_solid(VOut in [[stage_in]], constant float4 &color [[buffer(0)]]) {\n"
            "    return color;\n"
            "}\n"
        },
        {
            "ui_textured_quad_alpha_bgra8",
            GARNET_PREWARM_CAT_UI_2D,
            GARNET_PREWARM_KIND_RENDER,
            "vs_quad", "fs_tex", NULL,
            GARNET_PREWARM_PF_BGRA8_UNORM, GARNET_PREWARM_BLEND_ALPHA, 25u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "struct VOut { float4 pos [[position]]; float2 uv; };\n"
            "vertex VOut vs_quad(uint vid [[vertex_id]]) {\n"
            "    float2 p = float2((vid & 1u) ? 1.0 : -1.0, (vid & 2u) ? 1.0 : -1.0);\n"
            "    VOut o; o.pos = float4(p, 0.0, 1.0); o.uv = p * 0.5 + 0.5; return o;\n"
            "}\n"
            "fragment float4 fs_tex(VOut in [[stage_in]], texture2d<float> t [[texture(0)]],\n"
            "                       sampler s [[sampler(0)]], constant float &opacity [[buffer(0)]]) {\n"
            "    float4 c = t.sample(s, in.uv);\n"
            "    return float4(c.rgb, c.a * opacity);\n"
            "}\n"
        },
        {
            "ui_textured_quad_premul_srgb",
            GARNET_PREWARM_CAT_UI_2D,
            GARNET_PREWARM_KIND_RENDER,
            "vs_quad", "fs_tex_premul", NULL,
            GARNET_PREWARM_PF_BGRA8_SRGB, GARNET_PREWARM_BLEND_PREMUL, 25u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "struct VOut { float4 pos [[position]]; float2 uv; };\n"
            "vertex VOut vs_quad(uint vid [[vertex_id]]) {\n"
            "    float2 p = float2((vid & 1u) ? 1.0 : -1.0, (vid & 2u) ? 1.0 : -1.0);\n"
            "    VOut o; o.pos = float4(p, 0.0, 1.0); o.uv = p * 0.5 + 0.5; return o;\n"
            "}\n"
            "fragment float4 fs_tex_premul(VOut in [[stage_in]], texture2d<float> t [[texture(0)]],\n"
            "                              sampler s [[sampler(0)]], constant float4 &tint [[buffer(0)]]) {\n"
            "    return t.sample(s, in.uv) * tint;\n"
            "}\n"
        },
        {
            "ui_hdr10_pq_tonemap_rgb10a2",
            GARNET_PREWARM_CAT_UI_2D,
            GARNET_PREWARM_KIND_RENDER,
            "vs_quad", "fs_pq_tonemap", NULL,
            GARNET_PREWARM_PF_RGB10A2, GARNET_PREWARM_BLEND_NONE, 35u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "struct VOut { float4 pos [[position]]; float2 uv; };\n"
            "vertex VOut vs_quad(uint vid [[vertex_id]]) {\n"
            "    float2 p = float2((vid & 1u) ? 1.0 : -1.0, (vid & 2u) ? 1.0 : -1.0);\n"
            "    VOut o; o.pos = float4(p, 0.0, 1.0); o.uv = p * 0.5 + 0.5; return o;\n"
            "}\n"
            "fragment float4 fs_pq_tonemap(VOut in [[stage_in]], texture2d<float> t [[texture(0)]],\n"
            "                              sampler s [[sampler(0)]], constant float &refWhite [[buffer(0)]]) {\n"
            "    float3 lin = max(t.sample(s, in.uv).rgb * refWhite / 10000.0, 0.0);\n"
            "    float3 p = pow(lin, float3(0.1593017578125));\n"
            "    float3 pq = pow((0.8359375 + 18.8515625 * p) / (1.0 + 18.6875 * p), float3(78.84375));\n"
            "    return float4(clamp(pq, 0.0, 1.0), 1.0);\n"
            "}\n"
        },
        {
            "ui_hdr_scrgb_quad_rgba16f",
            GARNET_PREWARM_CAT_UI_2D,
            GARNET_PREWARM_KIND_RENDER,
            "vs_quad", "fs_edr_quad", NULL,
            GARNET_PREWARM_PF_RGBA16_FLOAT, GARNET_PREWARM_BLEND_PREMUL, 25u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "struct VOut { float4 pos [[position]]; float2 uv; };\n"
            "vertex VOut vs_quad(uint vid [[vertex_id]]) {\n"
            "    float2 p = float2((vid & 1u) ? 1.0 : -1.0, (vid & 2u) ? 1.0 : -1.0);\n"
            "    VOut o; o.pos = float4(p, 0.0, 1.0); o.uv = p * 0.5 + 0.5; return o;\n"
            "}\n"
            "fragment float4 fs_edr_quad(VOut in [[stage_in]], texture2d<float> t [[texture(0)]],\n"
            "                            sampler s [[sampler(0)]], constant float &headroom [[buffer(0)]]) {\n"
            "    float4 c = t.sample(s, in.uv);\n"
            "    return float4(c.rgb * headroom, c.a);\n"
            "}\n"
        },
        {
            "ui_gaussian_blur_rgba16f",
            GARNET_PREWARM_CAT_UI_2D,
            GARNET_PREWARM_KIND_RENDER,
            "vs_quad", "fs_blur9", NULL,
            GARNET_PREWARM_PF_RGBA16_FLOAT, GARNET_PREWARM_BLEND_NONE, 35u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "struct VOut { float4 pos [[position]]; float2 uv; };\n"
            "vertex VOut vs_quad(uint vid [[vertex_id]]) {\n"
            "    float2 p = float2((vid & 1u) ? 1.0 : -1.0, (vid & 2u) ? 1.0 : -1.0);\n"
            "    VOut o; o.pos = float4(p, 0.0, 1.0); o.uv = p * 0.5 + 0.5; return o;\n"
            "}\n"
            "fragment float4 fs_blur9(VOut in [[stage_in]], texture2d<float> t [[texture(0)]],\n"
            "                         sampler s [[sampler(0)]], constant float2 &stepUv [[buffer(0)]]) {\n"
            "    const float w[5] = {0.227027, 0.1945946, 0.1216216, 0.054054, 0.016216};\n"
            "    float4 acc = t.sample(s, in.uv) * w[0];\n"
            "    for (int i = 1; i < 5; ++i) {\n"
            "        float2 d = stepUv * float(i);\n"
            "        acc += (t.sample(s, in.uv + d) + t.sample(s, in.uv - d)) * w[i];\n"
            "    }\n"
            "    return acc;\n"
            "}\n"
        },
        {
            "ui_color_matrix_bgra8",
            GARNET_PREWARM_CAT_UI_2D,
            GARNET_PREWARM_KIND_RENDER,
            "vs_quad", "fs_color_matrix", NULL,
            GARNET_PREWARM_PF_BGRA8_UNORM, GARNET_PREWARM_BLEND_ALPHA, 25u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "struct VOut { float4 pos [[position]]; float2 uv; };\n"
            "struct ColorMat { float4x4 m; float4 bias; };\n"
            "vertex VOut vs_quad(uint vid [[vertex_id]]) {\n"
            "    float2 p = float2((vid & 1u) ? 1.0 : -1.0, (vid & 2u) ? 1.0 : -1.0);\n"
            "    VOut o; o.pos = float4(p, 0.0, 1.0); o.uv = p * 0.5 + 0.5; return o;\n"
            "}\n"
            "fragment float4 fs_color_matrix(VOut in [[stage_in]], texture2d<float> t [[texture(0)]],\n"
            "                                sampler s [[sampler(0)]], constant ColorMat &cm [[buffer(0)]]) {\n"
            "    return clamp(cm.m * t.sample(s, in.uv) + cm.bias, 0.0, 1.0);\n"
            "}\n"
        },
        {
            "ui_rounded_rect_sdf_bgra8",
            GARNET_PREWARM_CAT_UI_2D,
            GARNET_PREWARM_KIND_RENDER,
            "vs_quad", "fs_rrect", NULL,
            GARNET_PREWARM_PF_BGRA8_UNORM, GARNET_PREWARM_BLEND_PREMUL, 25u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "struct VOut { float4 pos [[position]]; float2 uv; };\n"
            "struct RRect { float2 halfSize; float radius; float pad; float4 color; };\n"
            "vertex VOut vs_quad(uint vid [[vertex_id]]) {\n"
            "    float2 p = float2((vid & 1u) ? 1.0 : -1.0, (vid & 2u) ? 1.0 : -1.0);\n"
            "    VOut o; o.pos = float4(p, 0.0, 1.0); o.uv = p * 0.5 + 0.5; return o;\n"
            "}\n"
            "fragment float4 fs_rrect(VOut in [[stage_in]], constant RRect &rr [[buffer(0)]]) {\n"
            "    float2 p = (in.uv - 0.5) * 2.0 * rr.halfSize;\n"
            "    float2 q = abs(p) - rr.halfSize + rr.radius;\n"
            "    float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - rr.radius;\n"
            "    float a = clamp(0.5 - d, 0.0, 1.0) * rr.color.a;\n"
            "    return float4(rr.color.rgb * a, a);\n"
            "}\n"
        },

        /* ---- Common compute primitives ---- */
        {
            "compute_prefix_sum_scan",
            GARNET_PREWARM_CAT_COMPUTE_PRIMITIVES,
            GARNET_PREWARM_KIND_COMPUTE,
            NULL, NULL, "compute_prefix_sum_scan",
            GARNET_PREWARM_PF_NONE, GARNET_PREWARM_BLEND_NONE, 30u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "kernel void compute_prefix_sum_scan(device const uint *inBuf [[buffer(0)]],\n"
            "                                    device uint *outBuf [[buffer(1)]],\n"
            "                                    uint tid [[thread_index_in_threadgroup]],\n"
            "                                    uint gid [[thread_position_in_grid]]) {\n"
            "    threadgroup uint scratch[256];\n"
            "    scratch[tid] = inBuf[gid];\n"
            "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
            "    for (uint off = 1u; off < 256u; off <<= 1u) {\n"
            "        uint v = (tid >= off) ? scratch[tid - off] : 0u;\n"
            "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
            "        scratch[tid] += v;\n"
            "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
            "    }\n"
            "    outBuf[gid] = scratch[tid];\n"
            "}\n"
        },
        {
            "compute_block_reduce_f32",
            GARNET_PREWARM_CAT_COMPUTE_PRIMITIVES,
            GARNET_PREWARM_KIND_COMPUTE,
            NULL, NULL, "compute_block_reduce_f32",
            GARNET_PREWARM_PF_NONE, GARNET_PREWARM_BLEND_NONE, 25u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "kernel void compute_block_reduce_f32(device const float *inBuf [[buffer(0)]],\n"
            "                                     device float *outBuf [[buffer(1)]],\n"
            "                                     uint tid [[thread_index_in_threadgroup]],\n"
            "                                     uint tgid [[threadgroup_position_in_grid]],\n"
            "                                     uint gid [[thread_position_in_grid]]) {\n"
            "    threadgroup float smem[256];\n"
            "    smem[tid] = inBuf[gid];\n"
            "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
            "    for (uint s = 128u; s > 0u; s >>= 1u) {\n"
            "        if (tid < s) smem[tid] += smem[tid + s];\n"
            "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
            "    }\n"
            "    if (tid == 0u) outBuf[tgid] = smem[0];\n"
            "}\n"
        },
        {
            "compute_radix_histogram",
            GARNET_PREWARM_CAT_COMPUTE_PRIMITIVES,
            GARNET_PREWARM_KIND_COMPUTE,
            NULL, NULL, "compute_radix_histogram",
            GARNET_PREWARM_PF_NONE, GARNET_PREWARM_BLEND_NONE, 25u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "kernel void compute_radix_histogram(device const uint *keys [[buffer(0)]],\n"
            "                                    device atomic_uint *hist [[buffer(1)]],\n"
            "                                    constant uint &count [[buffer(2)]],\n"
            "                                    uint gid [[thread_position_in_grid]]) {\n"
            "    if (gid < count) {\n"
            "        atomic_fetch_add_explicit(&hist[keys[gid] & 255u], 1u, memory_order_relaxed);\n"
            "    }\n"
            "}\n"
        },
        {
            "compute_gemm_tile_f32",
            GARNET_PREWARM_CAT_COMPUTE_PRIMITIVES,
            GARNET_PREWARM_KIND_COMPUTE,
            NULL, NULL, "compute_gemm_tile_f32",
            GARNET_PREWARM_PF_NONE, GARNET_PREWARM_BLEND_NONE, 40u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "kernel void compute_gemm_tile_f32(device const float *A [[buffer(0)]],\n"
            "                                  device const float *B [[buffer(1)]],\n"
            "                                  device float *C [[buffer(2)]],\n"
            "                                  constant uint &N [[buffer(3)]],\n"
            "                                  uint2 lid [[thread_position_in_threadgroup]],\n"
            "                                  uint2 gid [[thread_position_in_grid]]) {\n"
            "    threadgroup float As[16][16];\n"
            "    threadgroup float Bs[16][16];\n"
            "    float acc = 0.0;\n"
            "    for (uint t = 0u; t < N; t += 16u) {\n"
            "        As[lid.y][lid.x] = (gid.y < N && (t + lid.x) < N) ? A[gid.y * N + t + lid.x] : 0.0;\n"
            "        Bs[lid.y][lid.x] = ((t + lid.y) < N && gid.x < N) ? B[(t + lid.y) * N + gid.x] : 0.0;\n"
            "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
            "        for (uint k = 0u; k < 16u; ++k) acc = fma(As[lid.y][k], Bs[k][lid.x], acc);\n"
            "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
            "    }\n"
            "    if (gid.y < N && gid.x < N) C[gid.y * N + gid.x] = acc;\n"
            "}\n"
        },
        {
            "compute_sep_conv2d_f32",
            GARNET_PREWARM_CAT_COMPUTE_PRIMITIVES,
            GARNET_PREWARM_KIND_COMPUTE,
            NULL, NULL, "compute_sep_conv2d_f32",
            GARNET_PREWARM_PF_NONE, GARNET_PREWARM_BLEND_NONE, 30u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "kernel void compute_sep_conv2d_f32(texture2d<float, access::read> src [[texture(0)]],\n"
            "                                   texture2d<float, access::write> dst [[texture(1)]],\n"
            "                                   constant float4 &weights [[buffer(0)]],\n"
            "                                   uint2 gid [[thread_position_in_grid]]) {\n"
            "    uint w = dst.get_width(), h = dst.get_height();\n"
            "    if (gid.x >= w || gid.y >= h) return;\n"
            "    float4 acc = src.read(gid) * weights.x;\n"
            "    acc += (src.read(uint2(gid.x > 0 ? gid.x - 1 : 0, gid.y)) +\n"
            "            src.read(uint2(min(gid.x + 1, w - 1), gid.y))) * weights.y;\n"
            "    acc += (src.read(uint2(gid.x > 1 ? gid.x - 2 : 0, gid.y)) +\n"
            "            src.read(uint2(min(gid.x + 2, w - 1), gid.y))) * weights.z;\n"
            "    dst.write(acc, gid);\n"
            "}\n"
        },
        {
            "compute_matrix_transpose",
            GARNET_PREWARM_CAT_COMPUTE_PRIMITIVES,
            GARNET_PREWARM_KIND_COMPUTE,
            NULL, NULL, "compute_matrix_transpose",
            GARNET_PREWARM_PF_NONE, GARNET_PREWARM_BLEND_NONE, 20u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "kernel void compute_matrix_transpose(device const float *inM [[buffer(0)]],\n"
            "                                     device float *outM [[buffer(1)]],\n"
            "                                     constant uint2 &dims [[buffer(2)]],\n"
            "                                     uint2 lid [[thread_position_in_threadgroup]],\n"
            "                                     uint2 tgid [[threadgroup_position_in_grid]]) {\n"
            "    threadgroup float tile[16][17];\n"
            "    uint x = tgid.x * 16u + lid.x, y = tgid.y * 16u + lid.y;\n"
            "    if (x < dims.x && y < dims.y) tile[lid.y][lid.x] = inM[y * dims.x + x];\n"
            "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
            "    uint ox = tgid.y * 16u + lid.x, oy = tgid.x * 16u + lid.y;\n"
            "    if (ox < dims.y && oy < dims.x) outM[oy * dims.y + ox] = tile[lid.x][lid.y];\n"
            "}\n"
        },
        {
            "compute_mipmap_downsample",
            GARNET_PREWARM_CAT_COMPUTE_PRIMITIVES,
            GARNET_PREWARM_KIND_COMPUTE,
            NULL, NULL, "compute_mipmap_downsample",
            GARNET_PREWARM_PF_NONE, GARNET_PREWARM_BLEND_NONE, 20u,
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "kernel void compute_mipmap_downsample(texture2d<float, access::read> src [[texture(0)]],\n"
            "                                      texture2d<float, access::write> dst [[texture(1)]],\n"
            "                                      uint2 gid [[thread_position_in_grid]]) {\n"
            "    if (gid.x >= dst.get_width() || gid.y >= dst.get_height()) return;\n"
            "    uint2 p = gid * 2u;\n"
            "    float4 c = 0.25 * (src.read(p) + src.read(p + uint2(1, 0)) +\n"
            "                       src.read(p + uint2(0, 1)) + src.read(p + uint2(1, 1)));\n"
            "    dst.write(c, gid);\n"
            "}\n"
        },
    };
    if (out_count) {
        *out_count = sizeof(kCorpus) / sizeof(kCorpus[0]);
    }
    return kCorpus;
}

static inline void garnet_prewarm_default_budget(GarnetPrewarmBudget *out) {
    if (!out) return;
    out->max_wall_time_ms = kGarnetPrewarmDefaultWallTimeMs;
    out->max_memory_bytes = kGarnetPrewarmDefaultMemoryBytes;
    out->max_pipelines = 0u;
    out->category_mask = GARNET_PREWARM_CAT_ALL;
}

static inline void garnet_prewarm_clamp_budget(const GarnetPrewarmBudget *in,
                                               GarnetPrewarmBudget *out) {
    if (!out) return;
    GarnetPrewarmBudget b;
    if (in) {
        b = *in;
    } else {
        garnet_prewarm_default_budget(&b);
    }
    if (b.max_wall_time_ms < kGarnetPrewarmMinWallTimeMs)
        b.max_wall_time_ms = kGarnetPrewarmMinWallTimeMs;
    if (b.max_wall_time_ms > kGarnetPrewarmMaxWallTimeMs)
        b.max_wall_time_ms = kGarnetPrewarmMaxWallTimeMs;
    if (b.max_memory_bytes < kGarnetPrewarmMinMemoryBytes)
        b.max_memory_bytes = kGarnetPrewarmMinMemoryBytes;
    if (b.max_memory_bytes > kGarnetPrewarmMaxMemoryBytes)
        b.max_memory_bytes = kGarnetPrewarmMaxMemoryBytes;
    b.category_mask &= GARNET_PREWARM_CAT_ALL;
    if (b.category_mask == 0u)
        b.category_mask = GARNET_PREWARM_CAT_ALL;
    *out = b;
}

static inline bool garnet_prewarm_parse_category(const char *name, uint32_t *out_mask) {
    if (!name || !out_mask) return false;
    if (strcmp(name, "all") == 0) {
        *out_mask = GARNET_PREWARM_CAT_ALL;
        return true;
    }
    if (strcmp(name, "meta") == 0) {
        *out_mask = GARNET_PREWARM_CAT_INTERNAL_META;
        return true;
    }
    if (strcmp(name, "ui") == 0) {
        *out_mask = GARNET_PREWARM_CAT_UI_2D;
        return true;
    }
    if (strcmp(name, "compute") == 0) {
        *out_mask = GARNET_PREWARM_CAT_COMPUTE_PRIMITIVES;
        return true;
    }
    return false;
}

static inline size_t garnet_prewarm_select_indices(const GarnetPrewarmBudget *budget,
                                                   size_t *out_indices,
                                                   size_t max_indices) {
    GarnetPrewarmBudget b;
    garnet_prewarm_clamp_budget(budget, &b);
    size_t total = 0u;
    const GarnetPrewarmItem *corpus = garnet_prewarm_corpus(&total);
    size_t selected = 0u;
    for (size_t i = 0u; i < total; ++i) {
        if ((corpus[i].category & b.category_mask) == 0u)
            continue;
        if (b.max_pipelines > 0u && selected >= b.max_pipelines)
            break;
        if (out_indices && selected < max_indices)
            out_indices[selected] = i;
        ++selected;
    }
    return selected;
}

static inline GarnetPrewarmStopReason garnet_prewarm_watchdog_should_stop(
    uint64_t elapsed_ms,
    uint64_t rss_bytes,
    const GarnetPrewarmBudget *budget) {
    GarnetPrewarmBudget b;
    garnet_prewarm_clamp_budget(budget, &b);
    if (elapsed_ms >= b.max_wall_time_ms)
        return GARNET_PREWARM_STOP_WALL_TIME;
    if (rss_bytes >= b.max_memory_bytes)
        return GARNET_PREWARM_STOP_MEMORY;
    return GARNET_PREWARM_STOP_NONE;
}

static inline GarnetPrewarmDecision garnet_prewarm_decide(const char *skip_env,
                                                          bool garnet_driver_active,
                                                          bool metal_device_available) {
    if (skip_env && skip_env[0] == '1' && skip_env[1] == '\0')
        return GARNET_PREWARM_DECISION_SKIP_ENV;
    if (!garnet_driver_active)
        return GARNET_PREWARM_DECISION_DEFER_NO_DRIVER;
    if (!metal_device_available)
        return GARNET_PREWARM_DECISION_DEFER_NO_METAL;
    return GARNET_PREWARM_DECISION_RUN;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_SHADER_PREWARM_PLAN_H */
