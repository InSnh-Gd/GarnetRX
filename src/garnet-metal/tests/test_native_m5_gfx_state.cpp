/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m5_gfx_state.cpp - Host ASan+UBSan unit tests for pure-native
 * M5 texture / sampler / depth-stencil / render-pipeline / render-pass /
 * draw / blit / GFX12 RSRC encoding state helpers (gm_native_mtl_gfx_state).
 */
#include "native/gm_native_memory_caps_pure.h"
#include "native/gm_native_mtl_gfx_state.h"
#include "native/gm_native_surface.h"
#include "native/gm_native_tex_usage_pure.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace {

int g_tests_run = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                            \
        }                                                                        \
    } while (0)

using namespace gm::native::mtl;

int test_format_traits_and_mappings() {
    ++g_tests_run;
    const auto *bgra = lookup_mtl_format_traits(80u);
    CHECK(bgra != nullptr && bgra->bpe == 4u && !bgra->is_srgb && !bgra->is_compressed);
    CHECK(mtl_format_to_gfx_format(80u) == GM_NATIVE_FMT_BGRA8_UNORM);
    CHECK(mtl_format_to_color_attachment_fmt(80u) == 1u);
    CHECK(mtl_format_to_gfx_format(70u) == GM_NATIVE_FMT_RGBA8_UNORM);
    CHECK(mtl_format_to_color_attachment_fmt(70u) == 2u);
    CHECK(mtl_format_to_gfx_format(115u) == GM_NATIVE_FMT_RGBA16_FLOAT);
    CHECK(mtl_format_to_gfx_format(125u) == GM_NATIVE_FMT_RGBA32_FLOAT);
    CHECK(mtl_format_to_gfx_format(252u) == GM_NATIVE_FMT_DEPTH32_FLOAT);
    /* Every format a fragment shader can target also has a colour buffer encoding. */
    for (uint32_t f = 0u; f < 560u; ++f) {
        if (mtl_format_to_color_attachment_fmt(f) == 0u) continue;
        uint32_t info = 0u;
        CHECK(gm_native_gfx_encode_cb_color_info(mtl_format_to_gfx_format(f), false, &info));
    }
    CHECK(mtl_format_to_gfx_format(260u) == GM_NATIVE_FMT_DEPTH32F_S8);
    CHECK(lookup_mtl_format_traits(99999u) == nullptr);
    CHECK(mtl_formats_view_compatible(80u, 81u));
    CHECK(mtl_formats_view_compatible(70u, 71u));
    CHECK(!mtl_formats_view_compatible(80u, 115u));
    CHECK(!mtl_formats_view_compatible(80u, 99999u));
    CHECK(mtl_formats_view_compatible(130u, 131u));
    CHECK(!mtl_formats_view_compatible(130u, 134u));
    return 0;
}

int test_texture_desc_validation_all_types() {
    ++g_tests_run;
    ValidatedTexDesc out;
    std::string err;

    /* 1D */
    TexDescInput d1;
    d1.texture_type = static_cast<uint64_t>(MtlTextureType::Tex1D);
    d1.width = 256; d1.height = 1; d1.depth = 1; d1.mipmap_levels = 9;
    CHECK(validate_texture_desc(d1, 0, out, err) == MtlStatus::Ok);
    CHECK(out.effective_slices == 1u && out.prefer_linear);
    d1.height = 2;
    CHECK(validate_texture_desc(d1, 0, out, err) == MtlStatus::InvalidArgument);

    /* 2D Shared/Private/Managed/Memoryless */
    TexDescInput d2;
    d2.texture_type = static_cast<uint64_t>(MtlTextureType::Tex2D);
    d2.width = 128; d2.height = 64; d2.mipmap_levels = 8;
    d2.storage_mode = static_cast<uint64_t>(MtlStorageMode::Private);
    CHECK(validate_texture_desc(d2, 0, out, err) == MtlStatus::Ok);
    CHECK(!out.prefer_linear);
    d2.storage_mode = static_cast<uint64_t>(MtlStorageMode::Managed);
    CHECK(validate_texture_desc(d2, 0, out, err) == MtlStatus::Ok);
    CHECK(out.prefer_linear);
    d2.storage_mode = static_cast<uint64_t>(MtlStorageMode::Memoryless);
    CHECK(validate_texture_desc(d2, 0, out, err) == MtlStatus::Ok);
    CHECK(!out.prefer_linear && out.storage_mode == MtlStorageMode::Memoryless);
    /* IOSurface-backed textures cannot use Memoryless; CPU tiled transfer rejects Memoryless. */
    TexDescInput d2_ios = d2;
    d2_ios.mipmap_levels = 1;
    d2_ios.iosurface_backed = true;
    ValidatedTexDesc ios_out{};
    CHECK(validate_texture_desc(d2_ios, 0, ios_out, err) == MtlStatus::InvalidArgument);
    TexRegionInput treg{};
    treg.width = 16; treg.height = 16; treg.depth = 1; treg.bytes_per_row = 64;
    TiledCpuTransferPlan tplan{};
    CHECK(plan_tiled_texture_cpu_transfer(out, treg, true, false, false, tplan, err) ==
          MtlStatus::InvalidArgument);

    /* Excessive mip levels fail closed */
    d2.storage_mode = static_cast<uint64_t>(MtlStorageMode::Shared);
    d2.mipmap_levels = 9;
    CHECK(validate_texture_desc(d2, 0, out, err) == MtlStatus::InvalidArgument);

    /* Cube / CubeArray */
    TexDescInput dc;
    dc.texture_type = static_cast<uint64_t>(MtlTextureType::TexCube);
    dc.width = 64; dc.height = 64; dc.depth = 1; dc.array_length = 1;
    CHECK(validate_texture_desc(dc, 0, out, err) == MtlStatus::Ok);
    CHECK(out.effective_slices == 6u);
    dc.height = 32;
    CHECK(validate_texture_desc(dc, 0, out, err) == MtlStatus::InvalidArgument);

    dc.texture_type = static_cast<uint64_t>(MtlTextureType::TexCubeArray);
    dc.height = 64; dc.array_length = 3;
    CHECK(validate_texture_desc(dc, 0, out, err) == MtlStatus::Ok);
    CHECK(out.effective_slices == 18u);

    /* 3D */
    TexDescInput d3;
    d3.texture_type = static_cast<uint64_t>(MtlTextureType::Tex3D);
    d3.width = 16; d3.height = 16; d3.depth = 8; d3.mipmap_levels = 5;
    CHECK(validate_texture_desc(d3, 0, out, err) == MtlStatus::Ok);
    d3.depth = 4096;
    CHECK(validate_texture_desc(d3, 0, out, err) == MtlStatus::OutOfBounds);

    /* 2DArray + MSAA */
    TexDescInput da;
    da.texture_type = static_cast<uint64_t>(MtlTextureType::Tex2DArray);
    da.width = 32; da.height = 32; da.array_length = 4;
    CHECK(validate_texture_desc(da, 0, out, err) == MtlStatus::Ok);
    da.sample_count = 4;
    CHECK(validate_texture_desc(da, 0, out, err) == MtlStatus::InvalidArgument);
    da.texture_type = static_cast<uint64_t>(MtlTextureType::Tex2DMultisample);
    da.array_length = 1;
    CHECK(validate_texture_desc(da, 0, out, err) == MtlStatus::Ok);
    da.mipmap_levels = 2;
    CHECK(validate_texture_desc(da, 0, out, err) == MtlStatus::InvalidArgument);

    /* IOSurface constraints */
    TexDescInput dio;
    dio.texture_type = static_cast<uint64_t>(MtlTextureType::Tex2D);
    dio.width = 64; dio.height = 64; dio.iosurface_backed = true;
    CHECK(validate_texture_desc(dio, 0, out, err) == MtlStatus::Ok);
    dio.pixel_format = 130u; /* BC1 compressed */
    CHECK(validate_texture_desc(dio, 0, out, err) == MtlStatus::InvalidArgument);
    dio.pixel_format = 80u;
    dio.mipmap_levels = 2;
    CHECK(validate_texture_desc(dio, 0, out, err) == MtlStatus::InvalidArgument);

    /* Working-set limit check */
    TexDescInput dws;
    dws.width = 64; dws.height = 64;
    CHECK(validate_texture_desc(dws, 1024ull, out, err) == MtlStatus::OutOfBounds);
    return 0;
}

int test_linear_layout_region_cpu_roundtrip() {
    ++g_tests_run;
    TexDescInput in;
    in.texture_type = static_cast<uint64_t>(MtlTextureType::Tex2DArray);
    in.pixel_format = 80u;
    in.width = 33; in.height = 17; in.mipmap_levels = 3; in.array_length = 2;
    ValidatedTexDesc desc;
    std::string err;
    CHECK(validate_texture_desc(in, 0, desc, err) == MtlStatus::Ok);

    LinearTexLayout layout;
    CHECK(compute_linear_texture_layout(desc, kGfx12LinearRowAlign, layout, err) == MtlStatus::Ok);
    CHECK(layout.mips.size() == 3u);
    CHECK((layout.mips[0].pitch_bytes % 256u) == 0u);
    CHECK(layout.mips[0].pitch_bytes >= 33u * 4u);
    CHECK(layout.mips[1].width == 16u && layout.mips[1].height == 8u);
    CHECK(layout.total_bytes >= layout.slice_stride_bytes * 2u);

    std::vector<uint8_t> backing(static_cast<size_t>(layout.total_bytes), 0xAAu);
    std::vector<uint8_t> src(10u * 5u * 4u), dst(10u * 5u * 4u, 0u);
    for (size_t i = 0; i < src.size(); ++i) {
        src[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
    }

    TexRegionInput reg;
    reg.origin_x = 3; reg.origin_y = 2; reg.origin_z = 0;
    reg.width = 10; reg.height = 5; reg.depth = 1;
    reg.mip_level = 1; reg.slice = 1;
    reg.bytes_per_row = 10u * 4u;
    ValidatedTexRegion vr;
    CHECK(validate_texture_region(desc, reg, false, vr, err) == MtlStatus::Ok);
    CHECK(copy_texture_region_cpu(backing.data(), layout, desc, vr, src.data(), true, err) == MtlStatus::Ok);
    CHECK(copy_texture_region_cpu(backing.data(), layout, desc, vr, dst.data(), false, err) == MtlStatus::Ok);
    CHECK(src == dst);

    /* Zero pitches default to tight row/image packing, including 3D regions. */
    reg.bytes_per_row = 0u;
    reg.bytes_per_image = 0u;
    CHECK(validate_texture_region(desc, reg, false, vr, err) == MtlStatus::Ok &&
          vr.src_row_stride == vr.row_copy_bytes &&
          vr.src_image_stride == vr.row_copy_bytes * vr.row_count);
    TexDescInput in3d;
    in3d.texture_type = static_cast<uint64_t>(MtlTextureType::Tex3D);
    in3d.width = 32u; in3d.height = 16u; in3d.depth = 8u; in3d.storage_mode = static_cast<uint64_t>(MtlStorageMode::Shared);
    ValidatedTexDesc desc3d;
    CHECK(validate_texture_desc(in3d, 0u, desc3d, err) == MtlStatus::Ok);
    TexRegionInput reg3d{};
    reg3d.width = 8u; reg3d.height = 4u; reg3d.depth = 3u;
    TiledCpuTransferPlan tiled3d{};
    CHECK(plan_tiled_texture_cpu_transfer(desc3d, reg3d, true, false, false, tiled3d, err) ==
          MtlStatus::Ok && tiled3d.region.depth == 3u &&
          tiled3d.bounce_bytes == static_cast<uint64_t>(tiled3d.bounce_row_pitch) *
                                  tiled3d.region.row_count * 3u);

    /* OOB region & short bytesPerRow rejected */
    reg.origin_x = 12;
    CHECK(validate_texture_region(desc, reg, false, vr, err) == MtlStatus::OutOfBounds);
    reg.origin_x = 0;
    reg.bytes_per_row = 16;
    CHECK(validate_texture_region(desc, reg, false, vr, err) == MtlStatus::InvalidArgument);
    return 0;
}

int test_texture_view_validation() {
    ++g_tests_run;
    TexDescInput in;
    in.texture_type = static_cast<uint64_t>(MtlTextureType::TexCube);
    in.pixel_format = 80u;
    in.width = 32; in.height = 32; in.mipmap_levels = 4;
    ValidatedTexDesc parent, view;
    std::string err;
    CHECK(validate_texture_desc(in, 0, parent, err) == MtlStatus::Ok);

    TexViewInput vi;
    vi.view_format = 81u; /* BGRA8_sRGB */
    vi.view_type = static_cast<uint64_t>(MtlTextureType::Tex2DArray);
    vi.level_start = 1; vi.level_count = 2;
    vi.slice_start = 2; vi.slice_count = 3;
    CHECK(validate_texture_view(parent, vi, view, err) == MtlStatus::Ok);
    CHECK(view.width == 16u && view.height == 16u && view.mipmap_levels == 2u && view.effective_slices == 3u);

    /* Incompatible format & OOB slice count fail */
    vi.view_format = 125u;
    CHECK(validate_texture_view(parent, vi, view, err) == MtlStatus::InvalidArgument);
    vi.view_format = 80u;
    vi.slice_start = 4; vi.slice_count = 3;
    CHECK(validate_texture_view(parent, vi, view, err) == MtlStatus::OutOfBounds);
    vi.view_type = static_cast<uint64_t>(MtlTextureType::TexCube);
    vi.slice_start = 0; vi.slice_count = 4;
    CHECK(validate_texture_view(parent, vi, view, err) == MtlStatus::InvalidArgument);
    return 0;
}

int test_sampler_and_depth_stencil_encoding() {
    ++g_tests_run;
    SamplerDescInput sd;
    std::string err;
    CHECK(validate_sampler_desc(sd, err) == MtlStatus::Ok);
    sd.max_anisotropy = 17;
    CHECK(validate_sampler_desc(sd, err) == MtlStatus::InvalidArgument);
    sd.max_anisotropy = 8;
    sd.lod_min_clamp = 5.0f; sd.lod_max_clamp = 2.0f;
    CHECK(validate_sampler_desc(sd, err) == MtlStatus::InvalidArgument);
    sd.lod_min_clamp = 0.0f; sd.lod_max_clamp = std::numeric_limits<float>::quiet_NaN();
    CHECK(validate_sampler_desc(sd, err) == MtlStatus::InvalidArgument);
    sd.lod_max_clamp = 10.0f;
    sd.normalized_coords = false; sd.mip_filter = 1;
    CHECK(validate_sampler_desc(sd, err) == MtlStatus::InvalidArgument);
    sd.mip_filter = 0; sd.s_address_mode = 2; /* Repeat invalid for unnormalized */
    CHECK(validate_sampler_desc(sd, err) == MtlStatus::InvalidArgument);
    sd.s_address_mode = 0;
    CHECK(validate_sampler_desc(sd, err) == MtlStatus::Ok);

    DepthStencilDescInput dsi;
    dsi.depth_compare_func = 1u; /* Less */
    dsi.depth_write_enable = true;
    dsi.has_front_stencil = true;
    dsi.front_stencil = {3u, 2u, 0u, 3u, 0xF0u, 0x0Fu};
    gm_native_gfx_depth_stencil_state_t ds;
    CHECK(encode_depth_stencil_state(dsi, ds, err) == MtlStatus::Ok);
    CHECK(ds.depth_test_enable && ds.depth_write_enable && ds.stencil_enable);
    CHECK(ds.front_stencil.fail_op == GM_NATIVE_STENCIL_REPLACE);
    CHECK(ds.front_stencil.pass_op == GM_NATIVE_STENCIL_INCR_SAT);
    CHECK(ds.front_stencil.read_mask == 0xF0u && ds.front_stencil.write_mask == 0x0Fu);
    dsi.depth_compare_func = 9u;
    CHECK(encode_depth_stencil_state(dsi, ds, err) == MtlStatus::InvalidArgument);
    return 0;
}

int test_memory_limits() {
    ++g_tests_run;
    using gm::native::memory_limits;
    const uint64_t vram = 16ull << 30, single = 4ull << 30;
    gm::native::PublishedMemoryCaps c{1ull, vram, 15ull << 30, 15ull << 30, 11ull << 30, single, 11ull << 30};
    auto app = memory_limits(c, vram, false), ws = memory_limits(c, vram, true);
    CHECK(app.dedicated == vram && app.working_set == 11ull << 30 && app.max_buffer == 11ull << 30);
    CHECK(ws.working_set == 15ull << 30);
    c.composite_max_buffer = 0ull; /* an older kernel driver */
    CHECK(memory_limits(c, vram, false).max_buffer == single);
    c.composite_max_buffer = 16ull << 30; /* more than the pool */
    CHECK(memory_limits(c, vram, false).max_buffer == single);
    c.version = 2ull;
    CHECK(memory_limits(c, vram, false).working_set == vram);
    c.version = 1ull; c.application_budget = 16ull << 30;
    CHECK(memory_limits(c, vram, false).working_set == vram);
    return 0;
}

int test_render_pipeline_pass_viewport_draw_and_rsrc() {
    ++g_tests_run;
    RenderPipelineDescInput rpd;
    rpd.has_vertex_function = true;
    rpd.vertex_function_type = static_cast<uint64_t>(MtlFunctionType::Vertex);
    rpd.has_fragment_function = true;
    rpd.fragment_function_type = static_cast<uint64_t>(MtlFunctionType::Fragment);
    rpd.color_count = 1;
    rpd.colors[0].pixel_format = 80u;
    rpd.colors[0].blend_enable = true;
    rpd.colors[0].src_rgb = static_cast<uint64_t>(MtlBlendFactor::SourceAlpha);
    rpd.colors[0].dst_rgb = static_cast<uint64_t>(MtlBlendFactor::OneMinusSourceAlpha);
    rpd.colors[0].write_mask = 0xFu;

    gm_native_gfx_blend_state_t blends[kGfx12MaxColorTargets];
    std::string err;
    CHECK(validate_render_pipeline_desc(rpd, blends, err) == MtlStatus::Ok);
    CHECK(blends[0].blend_enable && blends[0].src_rgb == 4u && blends[0].dst_rgb == 5u);

    rpd.has_vertex_function = false;
    CHECK(validate_render_pipeline_desc(rpd, blends, err) == MtlStatus::InvalidArgument);
    rpd.has_vertex_function = true;
    rpd.vertex_function_type = static_cast<uint64_t>(MtlFunctionType::Kernel);
    CHECK(validate_render_pipeline_desc(rpd, blends, err) == MtlStatus::InvalidArgument);

    CHECK(covered_samples(4u, ~0ull, 1.0f, true) == 0xFu);
    CHECK(covered_samples(4u, 0xAu, 1.0f, false) == 0xAu);
    CHECK(covered_samples(4u, ~0ull, 0.5f, false) == 0x3u);
    CHECK(covered_samples(4u, 0x5u, 0.5f, true) == 0x4u);
    CHECK(covered_samples(1u, ~0ull, NAN, false) == 0u);

    /* Viewport & scissor */
    gm_native_gfx_viewport_t vp;
    CHECK(validate_viewport({0, 0, 640, 480, 0.0, 1.0}, true, vp, err) == MtlStatus::Ok);
    CHECK(vp.y_flip && vp.width == 640.0f && vp.height == 480.0f);
    CHECK(validate_viewport({0, 0, 0, 480, 0.0, 1.0}, true, vp, err) == MtlStatus::Ok);
    CHECK(validate_viewport({0, 480, 640, -480, 0.0, 1.0}, true, vp, err) == MtlStatus::Ok);
    CHECK(validate_viewport({0, 0, 640, 480, 0.0, 1.5}, true, vp, err) == MtlStatus::InvalidArgument);
    gm_native_gfx_scissor_t sc = clamp_scissor_rect(10, 20, 100, 50, 640, 480);
    CHECK(sc.x == 10u && sc.y == 20u && sc.width == 100u && sc.height == 50u);
    sc = clamp_scissor_rect(600, 20, 100, 50, 640, 480);
    CHECK(sc.x == 600u && sc.width == 40u && sc.height == 50u);
    sc = clamp_scissor_rect(700, 20, ~0ull, 0, 640, 480);
    CHECK(sc.width == 0u && sc.height == 0u);

    /* Clear color encoding */
    uint8_t px[16] = {};
    uint32_t bpe = 0u;
    CHECK(encode_clear_color_pixel(80u, 1.0, 0.0, 0.5, 1.0, px, bpe) && bpe == 4u);
    uint32_t words[4];
    CHECK(clear_color_shader_words(13u, -42.0, 0, 0, 0, words) && words[0] == 0u);
    CHECK(clear_color_shader_words(14u, -200.0, 0, 0, 0, words) && static_cast<int32_t>(words[0]) == -128);
    CHECK(clear_color_shader_words(53u, 4294967295.0, 0, 0, 0, words) && words[0] == UINT32_MAX);
    CHECK(clear_color_shader_words(54u, 16777217.0, 0, 0, 0, words) && words[0] == 16777217u);
    CHECK(clear_color_shader_words(91u, 5000, 7, 8, 9, words) && words[0] == 1023u && words[1] == 7u && words[3] == 3u);
    CHECK(clear_color_shader_words(80u, 0.5, 0, 0, 1.0, words) && words[0] == 0x3f000000u && words[3] == 0x3f800000u);
    CHECK(px[0] == 128u && px[1] == 0u && px[2] == 255u && px[3] == 255u); /* BGRA */
    CHECK(encode_clear_color_pixel(70u, 1.0, 0.0, 0.5, 1.0, px, bpe) && bpe == 4u);
    CHECK(px[0] == 255u && px[1] == 0u && px[2] == 128u && px[3] == 255u); /* RGBA */
    CHECK(encode_clear_color_pixel(115u, 1.0, 2.0, 0.0, 1.0, px, bpe) && bpe == 8u);
    CHECK(encode_clear_color_pixel(125u, 0.25, 0.5, 0.75, 1.0, px, bpe) && bpe == 16u);

    /* Render pass target consistency */
    RenderPassTargetCheck rpc;
    rpc.color_count = 2;
    rpc.color_enabled[0] = true; rpc.color_w[0] = 64; rpc.color_h[0] = 64; rpc.color_samples[0] = 1;
    rpc.color_enabled[1] = true; rpc.color_w[1] = 64; rpc.color_h[1] = 64; rpc.color_samples[1] = 1;
    uint32_t tw = 0, th = 0, ts = 0;
    CHECK(validate_render_pass_targets(rpc, tw, th, ts, err) == MtlStatus::Ok);
    CHECK(tw == 64u && th == 64u && ts == 1u);
    rpc.color_w[1] = 32; /* the area all attachments have */
    CHECK(validate_render_pass_targets(rpc, tw, th, ts, err) == MtlStatus::Ok && tw == 32u && th == 64u);
    rpc.area_w = 16; rpc.area_h = 8;
    CHECK(validate_render_pass_targets(rpc, tw, th, ts, err) == MtlStatus::Ok && tw == 16u && th == 8u);
    rpc.area_w = 33;
    CHECK(validate_render_pass_targets(rpc, tw, th, ts, err) == MtlStatus::InvalidArgument);
    rpc.area_w = 0; rpc.color_samples[1] = 4;
    CHECK(validate_render_pass_targets(rpc, tw, th, ts, err) == MtlStatus::InvalidArgument);
    RenderPassTargetCheck bare;
    CHECK(validate_render_pass_targets(bare, tw, th, ts, err) == MtlStatus::InvalidArgument);
    bare.area_w = 100; bare.area_h = 50; bare.default_samples = 4;
    CHECK(validate_render_pass_targets(bare, tw, th, ts, err) == MtlStatus::Ok);
    CHECK(tw == 100u && th == 50u && ts == 4u);
    bare.default_samples = 3;
    CHECK(validate_render_pass_targets(bare, tw, th, ts, err) == MtlStatus::InvalidArgument);
    bare.default_samples = 1; bare.area_h = 20000;
    CHECK(validate_render_pass_targets(bare, tw, th, ts, err) == MtlStatus::InvalidArgument);

    /* Draw validation */
    uint32_t prim = 0, idxType = 0, maxIdx = 0;
    uint64_t effVA = 0;
    CHECK(validate_draw_auto(static_cast<uint64_t>(MtlPrimitiveType::Triangle), 0, 3, 1, 0, prim, err) == MtlStatus::Ok);
    CHECK(prim == GM_NATIVE_PRIM_TRILIST);
    CHECK(validate_draw_indexed(static_cast<uint64_t>(MtlPrimitiveType::Triangle), 6,
                                static_cast<uint64_t>(MtlIndexType::UInt16),
                                0x100000ull, 64, 0, 1, prim, idxType, effVA, maxIdx, err) == MtlStatus::Ok);
    CHECK(maxIdx == 32u && effVA == 0x100000ull);
    CHECK(validate_draw_indexed(static_cast<uint64_t>(MtlPrimitiveType::Triangle), 6,
                                static_cast<uint64_t>(MtlIndexType::UInt16),
                                0x100000ull, 64, 1, 1, prim, idxType, effVA, maxIdx, err) == MtlStatus::InvalidArgument);
    CHECK(validate_draw_indexed(static_cast<uint64_t>(MtlPrimitiveType::Triangle), 60,
                                static_cast<uint64_t>(MtlIndexType::UInt16),
                                0x100000ull, 64, 0, 1, prim, idxType, effVA, maxIdx, err) == MtlStatus::OutOfBounds);

    /* Exact GFX12 RSRC1/RSRC2/RSRC4 encoding against gfx12.json */
    Gfx12StageRsrcInput vsIn;
    vsIn.num_vgprs = 20u; vsIn.num_user_sgprs = 10u; vsIn.wave_size = 64u;
    vsIn.lds_bytes = 1024u; vsIn.is_pixel_shader = false; vsIn.has_attr_ring = true;
    vsIn.gs_vgpr_comp_cnt = 1u; vsIn.es_vgpr_comp_cnt = 1u;
    Gfx12StageRsrcRegs vsRegs;
    encode_gfx12_stage_rsrc(vsIn, vsRegs);
    CHECK((vsRegs.rsrc1 & 0x3Fu) == 4u);              /* 20/4 - 1 = 4 */
    CHECK((vsRegs.rsrc1 & (1u << 23u)) == 0u);        /* DISABLE_PERF must be 0 */
    CHECK((vsRegs.rsrc1 & (1u << 26u)) != 0u);        /* FWD_PROGRESS = bit 26 */
    CHECK((vsRegs.rsrc1 & (1u << 27u)) == 0u);        /* WGP_MODE must be 0 on NGG */
    CHECK(((vsRegs.rsrc1 >> 29u) & 0x3u) == 1u);      /* GS_VGPR_COMP_CNT = 1 */
    CHECK(((vsRegs.rsrc2 >> 1u) & 0x1Fu) == 10u);     /* USER_SGPR = 10 */
    CHECK(((vsRegs.rsrc2 >> 16u) & 0x3u) == 1u);      /* ES_VGPR_COMP_CNT = 1 */
    CHECK(((vsRegs.rsrc2 >> 19u) & 0xFFu) == 2u);     /* 1024B / 512B = 2 */
    CHECK(((vsRegs.rsrc4 >> 16u) & 0x7Fu) == 127u);   /* LATE_ALLOC_GS = 127 */

    Gfx12StageRsrcInput psIn;
    psIn.num_vgprs = 16u; psIn.num_user_sgprs = 4u; psIn.wave_size = 32u;
    psIn.is_pixel_shader = true; psIn.load_provoking_vtx = true;
    Gfx12StageRsrcRegs psRegs;
    encode_gfx12_stage_rsrc(psIn, psRegs);
    CHECK((psRegs.rsrc1 & 0x3Fu) == 1u);              /* 16/8 - 1 = 1 (wave32) */
    CHECK((psRegs.rsrc1 & (1u << 26u)) != 0u);        /* FWD_PROGRESS */
    CHECK((psRegs.rsrc1 & (1u << 27u)) != 0u);        /* LOAD_PROVOKING_VTX */
    CHECK(((psRegs.rsrc2 >> 1u) & 0x1Fu) == 4u);
    return 0;
}

int test_dual_source_mrt_contract() {
    ++g_tests_run;
    RenderPipelineDescInput rpd;
    rpd.has_vertex_function = true;
    rpd.vertex_function_type = static_cast<uint64_t>(MtlFunctionType::Vertex);
    rpd.has_fragment_function = true;
    rpd.fragment_function_type = static_cast<uint64_t>(MtlFunctionType::Fragment);
    rpd.color_count = 2u;
    rpd.colors[0].pixel_format = 80u;
    rpd.colors[0].blend_enable = true;
    rpd.colors[0].src_rgb = static_cast<uint64_t>(MtlBlendFactor::Source1Color);
    rpd.colors[0].dst_rgb = static_cast<uint64_t>(MtlBlendFactor::OneMinusSource1Color);
    rpd.colors[1].pixel_format = 70u;
    gm_native_gfx_blend_state_t blends[kGfx12MaxColorTargets];
    std::string err;
    CHECK(validate_render_pipeline_desc(rpd, blends, err) == MtlStatus::InvalidArgument);

    rpd.colors[1] = {};
    CHECK(validate_render_pipeline_desc(rpd, blends, err) == MtlStatus::Ok);
    rpd.colors[1].pixel_format = 70u;
    rpd.colors[0].src_rgb = static_cast<uint64_t>(MtlBlendFactor::One);
    rpd.colors[0].dst_rgb = static_cast<uint64_t>(MtlBlendFactor::Zero);
    rpd.colors[1].blend_enable = true;
    rpd.colors[1].src_rgb = static_cast<uint64_t>(MtlBlendFactor::Source1Alpha);
    CHECK(validate_render_pipeline_desc(rpd, blends, err) == MtlStatus::InvalidArgument);
    return 0;
}

int test_texture_blit_validation() {
    ++g_tests_run;
    TexDescInput in;
    in.width = 64; in.height = 64; in.pixel_format = 80u;
    ValidatedTexDesc texA, texB;
    std::string err;
    CHECK(validate_texture_desc(in, 0, texA, err) == MtlStatus::Ok);
    in.pixel_format = 70u; /* RGBA8 (same 4 BPP) */
    CHECK(validate_texture_desc(in, 0, texB, err) == MtlStatus::Ok);

    BufTexCopyValidation bt;
    CHECK(validate_buf_tex_copy(true, 64 * 64 * 4, 0, 64 * 4, 0,
                                texA, 0, 0, 0, 0, 0, 64, 64, 1, bt, err) == MtlStatus::Ok);
    CHECK(!bt.is_noop && bt.min_buf_bytes == 64ull * 64ull * 4ull);
    CHECK(validate_buf_tex_copy(true, 100, 0, 64 * 4, 0,
                                texA, 0, 0, 0, 0, 0, 64, 64, 1, bt, err) == MtlStatus::OutOfBounds);

    bool isNoop = false;
    CHECK(validate_tex_tex_copy(texA, 0, 0, 0, 0, 0, texB, 0, 0, 0, 0, 0, 32, 32, 1, isNoop, err) == MtlStatus::Ok);
    CHECK(!isNoop);
    CHECK(validate_tex_tex_copy(texA, 0, 0, 48, 0, 0, texB, 0, 0, 0, 0, 0, 32, 32, 1, isNoop, err) == MtlStatus::OutOfBounds);
    in.pixel_format = 115u; /* 8 BPP */
    ValidatedTexDesc texC;
    CHECK(validate_texture_desc(in, 0, texC, err) == MtlStatus::Ok);
    CHECK(validate_tex_tex_copy(texA, 0, 0, 0, 0, 0, texC, 0, 0, 0, 0, 0, 16, 16, 1, isNoop, err) == MtlStatus::InvalidArgument);
    ValidatedTexDesc msaa = texA;
    msaa.sample_count = 4u;
    CHECK(validate_tex_tex_copy(texA, 0, 0, 0, 0, 0, msaa, 0, 0, 0, 0, 0, 16, 16, 1, isNoop, err) == MtlStatus::InvalidArgument);
    return 0;
}

int test_vertex_format_table() {
    ++g_tests_run;
    uint64_t seen_gm_mask = 0u;
    uint32_t recognized = 0u;
    uint32_t lowered = 0u;
    for (uint32_t fmt = 1u; fmt <= 55u; ++fmt) {
        const auto *vt = lookup_mtl_vertex_format(fmt);
        if (fmt == 43u || fmt == 44u) {
            CHECK(vt == nullptr);
            CHECK(mtl_vertex_format_to_gm_vtx_fmt(fmt) == 0u);
            continue;
        }
        CHECK(vt != nullptr);
        CHECK(vt->mtl_format == fmt && vt->components >= 1u && vt->components <= 4u);
        CHECK(vt->byte_size >= 1u && vt->byte_size <= 16u && vt->name && vt->name[0] != '\0');
        CHECK(mtl_vertex_format_to_gm_vtx_fmt(fmt) == vt->gm_vtx_fmt);
        ++recognized;
        if (vt->gm_vtx_fmt != 0u) {
            CHECK(vt->gm_vtx_fmt <= 53u);
            CHECK((seen_gm_mask & (1ull << vt->gm_vtx_fmt)) == 0u); /* bijection */
            seen_gm_mask |= (1ull << vt->gm_vtx_fmt);
            ++lowered;
        }
    }
    CHECK(recognized == 53u);
    CHECK(lowered == 53u);
    CHECK(seen_gm_mask == ((1ull << 54u) - 2u));

    /* Spot-check key Metal vertex formats. */
    CHECK(mtl_vertex_format_to_gm_vtx_fmt(28u) == 1u);  /* Float */
    CHECK(mtl_vertex_format_to_gm_vtx_fmt(31u) == 4u);  /* Float4 */
    CHECK(mtl_vertex_format_to_gm_vtx_fmt(25u) == 5u);  /* Half2 */
    CHECK(mtl_vertex_format_to_gm_vtx_fmt(27u) == 6u);  /* Half4 */
    CHECK(mtl_vertex_format_to_gm_vtx_fmt(40u) == 28u); /* Int1010102Normalized */
    CHECK(mtl_vertex_format_to_gm_vtx_fmt(41u) == 27u); /* UInt1010102Normalized */
    CHECK(mtl_vertex_format_to_gm_vtx_fmt(42u) == 29u); /* UChar4Normalized_BGRA */
    CHECK(mtl_vertex_format_to_gm_vtx_fmt(26u) == 42u && lookup_mtl_vertex_format(26u)->byte_size == 6u); /* Half3 */
    CHECK(mtl_vertex_format_to_gm_vtx_fmt(53u) == 51u && lookup_mtl_vertex_format(53u)->byte_size == 2u); /* Half */
    CHECK(mtl_vertex_format_to_gm_vtx_fmt(54u) == 52u && lookup_mtl_vertex_format(54u)->is_packed);       /* FloatRG11B10 */
    CHECK(lookup_mtl_vertex_format(0u) == nullptr);
    CHECK(mtl_vertex_format_to_gm_vtx_fmt(55u) == 53u);
    CHECK(lookup_mtl_vertex_format(9999u) == nullptr);
    return 0;
}

int test_clear_color_all_formats_and_edges() {
    ++g_tests_run;
    uint8_t px[16] = {};
    uint32_t bpe = 0u;
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();

    /* All 46 non-compressed, non-depth/stencil color formats succeed with exact bpe. */
    const struct { uint32_t fmt; uint32_t bpe; } kColorFmts[] = {
        {1u, 1u}, {10u, 1u}, {11u, 1u}, {12u, 1u}, {13u, 1u}, {14u, 1u},
        {20u, 2u}, {22u, 2u}, {23u, 2u}, {24u, 2u}, {25u, 2u},
        {30u, 2u}, {31u, 2u}, {32u, 2u}, {33u, 2u}, {34u, 2u},
        {53u, 4u}, {54u, 4u}, {55u, 4u},
        {60u, 4u}, {62u, 4u}, {63u, 4u}, {64u, 4u}, {65u, 4u},
        {70u, 4u}, {71u, 4u}, {72u, 4u}, {73u, 4u}, {74u, 4u},
        {80u, 4u}, {81u, 4u}, {90u, 4u}, {91u, 4u}, {92u, 4u}, {93u, 4u}, {94u, 4u},
        {103u, 8u}, {104u, 8u}, {105u, 8u},
        {110u, 8u}, {112u, 8u}, {113u, 8u}, {114u, 8u}, {115u, 8u},
        {123u, 16u}, {124u, 16u}, {125u, 16u},
    };
    for (const auto &f : kColorFmts) {
        CHECK(encode_clear_color_pixel(f.fmt, 0.5, 0.25, 0.75, 1.0, px, bpe));
        CHECK(bpe == f.bpe);
    }

    /* A8Unorm uses alpha channel, not red. */
    CHECK(encode_clear_color_pixel(1u, 0.0, 0.0, 0.0, 0.5, px, bpe) && bpe == 1u && px[0] == 128u);

    /* sRGB applies linear->sRGB gamma on RGB while leaving alpha linear. */
    CHECK(encode_clear_color_pixel(71u, 0.5, 0.0, 1.0, 0.5, px, bpe) && bpe == 4u);
    CHECK(px[0] == 188u && px[1] == 0u && px[2] == 255u && px[3] == 128u);
    CHECK(encode_clear_color_pixel(81u, 0.5, 0.0, 1.0, 0.5, px, bpe) && bpe == 4u);
    CHECK(px[0] == 255u && px[1] == 0u && px[2] == 188u && px[3] == 128u);
    CHECK(encode_clear_color_pixel(11u, 0.001, 0.0, 0.0, 0.0, px, bpe) && px[0] == 3u); /* linear segment */

    /* SNorm & integer clamping + NaN handling. */
    CHECK(encode_clear_color_pixel(72u, -2.0, 0.0, 2.0, nan, px, bpe) && bpe == 4u);
    CHECK(static_cast<int8_t>(px[0]) == -127 && static_cast<int8_t>(px[1]) == 0 &&
          static_cast<int8_t>(px[2]) == 127 && static_cast<int8_t>(px[3]) == 0);
    CHECK(encode_clear_color_pixel(73u, -5.0, 42.0, 999.0, nan, px, bpe) && bpe == 4u);
    CHECK(px[0] == 0u && px[1] == 42u && px[2] == 255u && px[3] == 0u);
    CHECK(encode_clear_color_pixel(74u, -200.0, -7.0, 200.0, nan, px, bpe) && bpe == 4u);
    CHECK(static_cast<int8_t>(px[0]) == -128 && static_cast<int8_t>(px[1]) == -7 &&
          static_cast<int8_t>(px[2]) == 127 && static_cast<int8_t>(px[3]) == 0);

    /* 16-bit & 32-bit integer extremes. */
    uint16_t u16[4] = {};
    CHECK(encode_clear_color_pixel(110u, -1.0, 0.5, 1.0, nan, px, bpe) && bpe == 8u);
    std::memcpy(u16, px, 8u);
    CHECK(u16[0] == 0u && u16[1] == 32768u && u16[2] == 65535u && u16[3] == 0u);
    int16_t s16[2] = {};
    CHECK(encode_clear_color_pixel(64u, -40000.0, 40000.0, 0.0, 0.0, px, bpe) && bpe == 4u);
    std::memcpy(s16, px, 4u);
    CHECK(s16[0] == -32768 && s16[1] == 32767);
    uint32_t u32[2] = {};
    CHECK(encode_clear_color_pixel(103u, -1.0, 5000000000.0, 0.0, 0.0, px, bpe) && bpe == 8u);
    std::memcpy(u32, px, 8u);
    CHECK(u32[0] == 0u && u32[1] == UINT32_MAX);
    int32_t s32[2] = {};
    CHECK(encode_clear_color_pixel(104u, -3000000000.0, 3000000000.0, 0.0, 0.0, px, bpe) && bpe == 8u);
    std::memcpy(s32, px, 8u);
    CHECK(s32[0] == INT32_MIN && s32[1] == INT32_MAX);

    /* FP16 rounding carry on odd exponent (exp=1, mant=0x7FFFFF -> exp=2, mant=0). */
    const uint32_t oddExpBits = (113u << 23) | 0x007FFFFFu;
    float oddExpVal = 0.0f;
    std::memcpy(&oddExpVal, &oddExpBits, 4u);
    uint16_t h16 = 0u;
    CHECK(encode_clear_color_pixel(25u, oddExpVal, 0.0, 0.0, 0.0, px, bpe) && bpe == 2u);
    std::memcpy(&h16, px, 2u);
    CHECK(h16 == 0x0800u);

    /* Packed RGB10A2Unorm / BGR10A2Unorm / RGB10A2Uint. */
    uint32_t packed = 0u;
    CHECK(encode_clear_color_pixel(90u, 1.0, 0.0, 0.0, 1.0, px, bpe) && bpe == 4u);
    std::memcpy(&packed, px, 4u);
    CHECK(packed == (1023u | (3u << 30)));
    CHECK(encode_clear_color_pixel(94u, 1.0, 0.0, 0.0, 1.0, px, bpe) && bpe == 4u);
    std::memcpy(&packed, px, 4u);
    CHECK(packed == ((1023u << 20) | (3u << 30)));
    CHECK(encode_clear_color_pixel(91u, 1000.0, 500.0, 2000.0, 5.0, px, bpe) && bpe == 4u);
    std::memcpy(&packed, px, 4u);
    CHECK(packed == (1000u | (500u << 10) | (1023u << 20) | (3u << 30)));

    /* RG11B10Float: 1.0=(15<<6), 0.5=(14<<6), 2.0=(16<<5), plus neg/+Inf/NaN. */
    CHECK(encode_clear_color_pixel(92u, 1.0, 0.5, 2.0, 0.0, px, bpe) && bpe == 4u);
    std::memcpy(&packed, px, 4u);
    CHECK((packed & 0x7FFu) == (15u << 6));
    CHECK(((packed >> 11) & 0x7FFu) == (14u << 6));
    CHECK(((packed >> 22) & 0x3FFu) == (16u << 5));
    CHECK(encode_clear_color_pixel(92u, -1.0, inf, nan, 0.0, px, bpe) && bpe == 4u);
    std::memcpy(&packed, px, 4u);
    CHECK((packed & 0x7FFu) == 0u);
    CHECK(((packed >> 11) & 0x7FFu) == 0x7C0u);
    CHECK(((packed >> 22) & 0x3FFu) == 0x3F0u);

    /* RGB9E5Float: (1.0, 0.5, 0.0) -> exp=16, r=256, g=128, b=0; max=(65408, 0, 0). */
    CHECK(encode_clear_color_pixel(93u, 1.0, 0.5, 0.0, 0.0, px, bpe) && bpe == 4u);
    std::memcpy(&packed, px, 4u);
    CHECK(packed == (256u | (128u << 9) | (16u << 27)));
    CHECK(encode_clear_color_pixel(93u, 100000.0, -2.0, nan, 0.0, px, bpe) && bpe == 4u);
    std::memcpy(&packed, px, 4u);
    CHECK(packed == (511u | (31u << 27)));
    CHECK(encode_clear_color_pixel(93u, 0.0, -0.0, 0.0, 0.0, px, bpe) && bpe == 4u);
    std::memcpy(&packed, px, 4u);
    CHECK(packed == 0u);

    /* Non-renderable / compressed / depth-stencil / invalid / null fail closed. */
    const uint32_t kBadFmts[] = {0u, 130u, 131u, 134u, 140u, 142u, 150u, 152u, 250u, 252u, 253u, 255u, 260u, 261u, 99999u};
    for (uint32_t bad : kBadFmts) {
        CHECK(!encode_clear_color_pixel(bad, 0.0, 0.0, 0.0, 1.0, px, bpe));
        CHECK(bpe == 0u);
    }
    CHECK(!encode_clear_color_pixel(80u, 0.0, 0.0, 0.0, 1.0, nullptr, bpe));
    return 0;
}

static int test_gfx_extensions_dualsrc_mrt_and_viewport_bounds() {
    ++g_tests_run;
    /* 1. Exact BGRA8Unorm (80), RGB10A2Unorm (90), RGBA16Float (115) format traits. */
    const MtlFormatTraits *t80 = lookup_mtl_format_traits(80u);
    const MtlFormatTraits *t90 = lookup_mtl_format_traits(90u);
    const MtlFormatTraits *t115 = lookup_mtl_format_traits(115u);
    CHECK(t80 != nullptr && !t80->is_depth && !t80->is_stencil && !t80->is_compressed && t80->bpe == 4u);
    CHECK(t90 != nullptr && !t90->is_depth && !t90->is_stencil && !t90->is_compressed && t90->bpe == 4u);
    CHECK(t115 != nullptr && !t115->is_depth && !t115->is_stencil && !t115->is_compressed && t115->bpe == 8u);

    /* 2. Dual-source blend factors Source1Color..OneMinusSource1Alpha map distinctly. */
    uint8_t f0 = 0u, f1 = 0u, f2 = 0u, f3 = 0u;
    CHECK(mtl_blend_factor_to_native(static_cast<uint64_t>(MtlBlendFactor::Source1Color), f0));
    CHECK(mtl_blend_factor_to_native(static_cast<uint64_t>(MtlBlendFactor::OneMinusSource1Color), f1));
    CHECK(mtl_blend_factor_to_native(static_cast<uint64_t>(MtlBlendFactor::Source1Alpha), f2));
    CHECK(mtl_blend_factor_to_native(static_cast<uint64_t>(MtlBlendFactor::OneMinusSource1Alpha), f3));
    CHECK(f0 != f1 && f1 != f2 && f2 != f3);
    CHECK(!mtl_blend_factor_to_native(999u, f0));
    uint8_t op = 0u;
    CHECK(!mtl_blend_op_to_native(999u, op));

    /* 3. MRT1+ is rejected while MRT0 dual-source blending is active. */
    RenderPipelineDescInput rpd{};
    rpd.has_vertex_function = true;
    rpd.vertex_function_type = 1ull;   /* MTLFunctionTypeVertex */
    rpd.has_fragment_function = true;
    rpd.fragment_function_type = 2ull; /* MTLFunctionTypeFragment */
    rpd.color_count = kGfx12MaxColorTargets;
    for (uint32_t i = 0u; i < kGfx12MaxColorTargets; ++i) {
        rpd.colors[i].pixel_format = (i == 0u) ? 80u : ((i == 1u) ? 90u : 115u);
        rpd.colors[i].write_mask = 0xFu;
        rpd.colors[i].blend_enable = (i == 0u);
        rpd.colors[i].src_rgb = static_cast<uint64_t>(MtlBlendFactor::Source1Color);
        rpd.colors[i].dst_rgb = static_cast<uint64_t>(MtlBlendFactor::OneMinusSource1Color);
    }
    gm_native_gfx_blend_state_t blends[kGfx12MaxColorTargets] = {};
    std::string err;
    CHECK(validate_render_pipeline_desc(rpd, blends, err) == MtlStatus::InvalidArgument);
    for (uint32_t i = 1u; i < kGfx12MaxColorTargets; ++i)
        rpd.colors[i].pixel_format = 0u;
    CHECK(validate_render_pipeline_desc(rpd, blends, err) == MtlStatus::Ok);
    rpd.colors[7].pixel_format = 99999u;
    CHECK(validate_render_pipeline_desc(rpd, blends, err) != MtlStatus::Ok);

    /* 4. Viewport NaN/Inf bounds fail closed. */
    ViewportInput vp{};
    vp.width = 64.0; vp.height = 64.0; vp.znear = 0.0; vp.zfar = 1.0;
    gm_native_gfx_viewport_t out_vp{};
    CHECK(validate_viewport(vp, false, out_vp, err) == MtlStatus::Ok);
    vp.width = std::numeric_limits<double>::quiet_NaN();
    CHECK(validate_viewport(vp, false, out_vp, err) != MtlStatus::Ok);
    vp.width = std::numeric_limits<double>::infinity();
    CHECK(validate_viewport(vp, false, out_vp, err) != MtlStatus::Ok);
    return 0;
}

static int test_draw_indirect_validation() {
    ++g_tests_run;
    std::string err;
    uint32_t prim_gfx = 0u, idx_gfx = 0u, max_idx = 0u;
    uint64_t eff_ind = 0ull, eff_idx = 0ull;
    const uint64_t kIndVA = 0x0000000210000000ull;
    const uint64_t kIdxVA = 0x0000000220000000ull;

    /* Valid non-indexed indirect draw (16B aligned). */
    CHECK(validate_draw_indirect(static_cast<uint64_t>(MtlPrimitiveType::Triangle),
                                 kIndVA, 64ull, 16ull, prim_gfx, eff_ind, err) == MtlStatus::Ok);
    CHECK(eff_ind == kIndVA + 16ull);
    /* Exact end boundary (16B left). */
    CHECK(validate_draw_indirect(static_cast<uint64_t>(MtlPrimitiveType::Triangle),
                                 kIndVA, 32ull, 16ull, prim_gfx, eff_ind, err) == MtlStatus::Ok);
    /* Fail closed: unaligned offset, short buffer, zero VA, non-canonical VA, bad prim. */
    CHECK(validate_draw_indirect(static_cast<uint64_t>(MtlPrimitiveType::Triangle),
                                 kIndVA, 64ull, 2ull, prim_gfx, eff_ind, err) == MtlStatus::InvalidArgument);
    CHECK(validate_draw_indirect(static_cast<uint64_t>(MtlPrimitiveType::Triangle),
                                 kIndVA, 15ull, 0ull, prim_gfx, eff_ind, err) == MtlStatus::OutOfBounds);
    CHECK(validate_draw_indirect(static_cast<uint64_t>(MtlPrimitiveType::Triangle),
                                 kIndVA, 32ull, 20ull, prim_gfx, eff_ind, err) == MtlStatus::OutOfBounds);
    CHECK(validate_draw_indirect(static_cast<uint64_t>(MtlPrimitiveType::Triangle),
                                 0ull, 64ull, 0ull, prim_gfx, eff_ind, err) == MtlStatus::OutOfBounds);
    CHECK(validate_draw_indirect(static_cast<uint64_t>(MtlPrimitiveType::Triangle),
                                 (1ull << 50), 64ull, 0ull, prim_gfx, eff_ind, err) == MtlStatus::OutOfBounds);
    CHECK(validate_draw_indirect(99ull, kIndVA, 64ull, 0ull, prim_gfx, eff_ind, err) == MtlStatus::Unsupported);

    /* Valid indexed indirect draw (20B aligned + UInt16/UInt32). */
    CHECK(validate_draw_indexed_indirect(
              static_cast<uint64_t>(MtlPrimitiveType::Triangle),
              static_cast<uint64_t>(MtlIndexType::UInt16),
              kIdxVA, 128ull, 2ull, kIndVA, 64ull, 4ull,
              prim_gfx, idx_gfx, eff_idx, max_idx, eff_ind, err) == MtlStatus::Ok);
    CHECK(eff_idx == kIdxVA + 2ull);
    CHECK(max_idx == 63u);
    CHECK(eff_ind == kIndVA + 4ull);
    CHECK(validate_draw_indexed_indirect(
              static_cast<uint64_t>(MtlPrimitiveType::TriangleStrip),
              static_cast<uint64_t>(MtlIndexType::UInt32),
              kIdxVA, 64ull, 4ull, kIndVA, 24ull, 4ull,
              prim_gfx, idx_gfx, eff_idx, max_idx, eff_ind, err) == MtlStatus::Ok);
    CHECK(max_idx == 15u);

    /* Fail closed: 19B indirect buffer, misaligned index offset, empty index buffer, bad VA. */
    CHECK(validate_draw_indexed_indirect(
              static_cast<uint64_t>(MtlPrimitiveType::Triangle),
              static_cast<uint64_t>(MtlIndexType::UInt32),
              kIdxVA, 64ull, 0ull, kIndVA, 19ull, 0ull,
              prim_gfx, idx_gfx, eff_idx, max_idx, eff_ind, err) == MtlStatus::OutOfBounds);
    CHECK(validate_draw_indexed_indirect(
              static_cast<uint64_t>(MtlPrimitiveType::Triangle),
              static_cast<uint64_t>(MtlIndexType::UInt32),
              kIdxVA, 64ull, 2ull, kIndVA, 64ull, 0ull,
              prim_gfx, idx_gfx, eff_idx, max_idx, eff_ind, err) == MtlStatus::InvalidArgument);
    CHECK(validate_draw_indexed_indirect(
              static_cast<uint64_t>(MtlPrimitiveType::Triangle),
              static_cast<uint64_t>(MtlIndexType::UInt16),
              kIdxVA, 64ull, 64ull, kIndVA, 64ull, 0ull,
              prim_gfx, idx_gfx, eff_idx, max_idx, eff_ind, err) == MtlStatus::OutOfBounds);
    CHECK(validate_draw_indexed_indirect(
              static_cast<uint64_t>(MtlPrimitiveType::Triangle),
              static_cast<uint64_t>(MtlIndexType::UInt32),
              kIdxVA, 64ull, 0ull, kIndVA, 64ull, 2ull,
              prim_gfx, idx_gfx, eff_idx, max_idx, eff_ind, err) == MtlStatus::InvalidArgument);
    CHECK(validate_draw_indexed_indirect(
              static_cast<uint64_t>(MtlPrimitiveType::Triangle),
              static_cast<uint64_t>(MtlIndexType::UInt32),
              0ull, 64ull, 0ull, kIndVA, 64ull, 0ull,
              prim_gfx, idx_gfx, eff_idx, max_idx, eff_ind, err) == MtlStatus::OutOfBounds);
    CHECK(validate_draw_indexed_indirect(
              static_cast<uint64_t>(MtlPrimitiveType::Triangle),
              static_cast<uint64_t>(MtlIndexType::UInt32),
              kIdxVA, 64ull, 0ull, (1ull << 50), 64ull, 0ull,
              prim_gfx, idx_gfx, eff_idx, max_idx, eff_ind, err) == MtlStatus::OutOfBounds);
    return 0;
}

static int test_occlusion_query_validation_and_resolve_planner() {
    ++g_tests_run;
    std::string err;

    /* 1. validate_visibility_result_mode truth table. */
    CHECK(validate_visibility_result_mode(0ull, 0ull, false, 0ull, err) == MtlStatus::Ok);
    CHECK(validate_visibility_result_mode(0ull, 123ull, false, 0ull, err) == MtlStatus::Ok);
    CHECK(validate_visibility_result_mode(1ull, 0ull, true, 8ull, err) == MtlStatus::Ok);
    CHECK(validate_visibility_result_mode(2ull, 16ull, true, 24ull, err) == MtlStatus::Ok);
    /* Fail-closed cases: nil buffer, unaligned, out-of-bounds, overflow, invalid mode. */
    CHECK(validate_visibility_result_mode(1ull, 0ull, false, 64ull, err) == MtlStatus::InvalidArgument);
    CHECK(validate_visibility_result_mode(2ull, 4ull, true, 64ull, err) == MtlStatus::InvalidArgument);
    CHECK(validate_visibility_result_mode(1ull, 60ull, true, 64ull, err) == MtlStatus::InvalidArgument);
    CHECK(validate_visibility_result_mode(2ull, 64ull, true, 64ull, err) == MtlStatus::OutOfBounds);
    CHECK(validate_visibility_result_mode(1ull, UINT64_MAX - 7ull, true, UINT64_MAX, err) == MtlStatus::OutOfBounds);
    CHECK(validate_visibility_result_mode(1ull, UINT64_MAX - 8ull, true, UINT64_MAX - 2ull, err) == MtlStatus::InvalidArgument);
    CHECK(validate_visibility_result_mode(3ull, 0ull, true, 64ull, err) == MtlStatus::InvalidArgument);

    /* 2. plan_occlusion_resolve_batches: empty, rb_count bounds, unaligned, mixed coalescing. */
    std::vector<OcclusionResolveBatch> batches;
    CHECK(plan_occlusion_resolve_batches({}, 8u, batches, err) && batches.empty());
    CHECK(!plan_occlusion_resolve_batches({}, 0u, batches, err));
    CHECK(!plan_occlusion_resolve_batches({}, 33u, batches, err));

    std::vector<OcclusionQueryRecord> bad_align = {{false, 4ull, 0u}};
    CHECK(!plan_occlusion_resolve_batches(bad_align, 8u, batches, err));

    /* Contiguous Counting (0,1), switched Boolean (2,3), disjoint Counting (4 @ offset 64). */
    std::vector<OcclusionQueryRecord> mixed = {
        {false, 0ull,  0u},
        {false, 8ull,  1u},
        {true,  16ull, 2u},
        {true,  24ull, 3u},
        {false, 64ull, 4u},
    };
    /* GFX1200 (8 RB -> 16 qwords per query) */
    CHECK(plan_occlusion_resolve_batches(mixed, 8u, batches, err));
    CHECK(batches.size() == 3u);
    CHECK(!batches[0].boolean_mode && batches[0].query_count == 2u &&
          batches[0].dst_base_qword == 0u && batches[0].src_base_qword == 0u);
    CHECK(batches[1].boolean_mode && batches[1].query_count == 2u &&
          batches[1].dst_base_qword == 2u && batches[1].src_base_qword == 32u);
    CHECK(!batches[2].boolean_mode && batches[2].query_count == 1u &&
          batches[2].dst_base_qword == 8u && batches[2].src_base_qword == 64u);

    /* GFX1201 (16 RB -> 32 qwords per query) */
    CHECK(plan_occlusion_resolve_batches(mixed, 16u, batches, err));
    CHECK(batches.size() == 3u);
    CHECK(batches[1].src_base_qword == 64u);
    CHECK(batches[2].src_base_qword == 128u);
    return 0;
}

int test_vertex_amplification_gate_and_validation() {
    ++g_tests_run;
    /* On unless GARNET_NATIVE_VERTEX_AMP=0. */
    CHECK(native_vertex_amp_max_count(nullptr) == kMaxVertexAmpCount);
    CHECK(native_vertex_amp_max_count("0") == 1u);
    CHECK(native_vertex_amp_max_count("1") == kMaxVertexAmpCount);
    CHECK(kStageTableAmplificationIdOffset == 464u);

    std::string err;
    const VertexAmpViewMapping ok_maps[2] = {{0u, 0u}, {1u, 1u}};
    CHECK(validate_vertex_amplification(2u, 2u, ok_maps, 2u, 2u, err));
    CHECK(validate_vertex_amplification(2u, 4u, nullptr, 1u, 1u, err));
    CHECK(!validate_vertex_amplification(0u, 2u, nullptr, 1u, 1u, err));
    CHECK(!validate_vertex_amplification(3u, 2u, nullptr, 2u, 2u, err));
    CHECK(!validate_vertex_amplification(2u, kMaxVertexAmpCount + 1u, nullptr, 2u, 2u, err));
    const VertexAmpViewMapping bad_vp[2] = {{0u, 0u}, {2u, 0u}};
    CHECK(!validate_vertex_amplification(2u, 2u, bad_vp, 2u, 2u, err));
    const VertexAmpViewMapping bad_rt[2] = {{0u, 0u}, {0u, 2u}};
    CHECK(!validate_vertex_amplification(2u, 2u, bad_rt, 2u, 2u, err));
    /* Setter-order independence: valid against absolute ceiling before viewports/PSO bind,
     * but rejected at draw time when bound PSO max==1 (e.g., Mesh) or viewportCount==1. */
    CHECK(validate_vertex_amplification(2u, kMaxVertexAmpCount, ok_maps, kMaxRenderViewports, 2u, err));
    CHECK(!validate_vertex_amplification(2u, 1u, ok_maps, 2u, 2u, err));
    CHECK(!validate_vertex_amplification(2u, 2u, ok_maps, 1u, 2u, err));
    return 0;
}

} // namespace

/* GPU linear placement: the smallest mip first, one pitch per level. */
static int test_hw_linear_mip_layout() {
    TexDescInput in;
    in.texture_type = static_cast<uint64_t>(MtlTextureType::Tex2D);
    in.pixel_format = 70u; /* RGBA8Unorm */
    in.width = 2; in.height = 2; in.mipmap_levels = 2;
    ValidatedTexDesc desc;
    std::string err;
    CHECK(validate_texture_desc(in, 0, desc, err) == MtlStatus::Ok);
    LinearTexLayout layout;
    CHECK(compute_linear_texture_layout(desc, kGfx12LinearRowAlign, layout, err) == MtlStatus::Ok);
    const uint64_t offsets[2] = {256u, 0u};
    const uint32_t pitches[2] = {64u, 32u};
    apply_hw_linear_layout(layout, desc, offsets, pitches, 768u);
    CHECK(layout.mips[0].byte_offset == 256u && layout.mips[0].pitch_bytes == 256u);
    CHECK(layout.mips[1].byte_offset == 0u && layout.mips[1].pitch_bytes == 128u);
    CHECK(layout.slice_stride_bytes == 768u && layout.total_bytes == 768u);
    return 0;
}

static int test_private_texture_dcc_policy() {
    ++g_tests_run;
    ValidatedTexDesc v{};
    v.storage_mode = MtlStorageMode::Private;
    v.prefer_linear = false;
    v.mipmap_levels = 1u;
    v.array_length = 1u;
    v.sample_count = 1u;
    v.usage = static_cast<uint64_t>(MtlTextureUsage::ShaderRead) |
              static_cast<uint64_t>(MtlTextureUsage::ShaderWrite) |
              static_cast<uint64_t>(MtlTextureUsage::RenderTarget);
    /* Standalone Private color/storage/MSAA textures allow Inline DCC by default. */
    CHECK(native_private_texture_dcc_allowed(v, nullptr));
    CHECK(native_private_texture_dcc_allowed(v, "0"));
    CHECK(!native_private_texture_dcc_allowed(v, "1")); /* GARNET_NATIVE_NO_DCC=1 kill-switch */
    v.sample_count = 4u;
    CHECK(native_private_texture_dcc_allowed(v, nullptr));
    v.sample_count = 1u;

    /* Depth/stencil, compressed, linear, Shared/Managed, PixelFormatView, mipmapped arrays fail closed. */
    ValidatedTexDesc d = v; d.is_depth = true; CHECK(!native_private_texture_dcc_allowed(d, nullptr));
    d = v; d.is_stencil = true; CHECK(!native_private_texture_dcc_allowed(d, nullptr));
    d = v; d.is_compressed = true; CHECK(!native_private_texture_dcc_allowed(d, nullptr));
    d = v; d.prefer_linear = true; CHECK(!native_private_texture_dcc_allowed(d, nullptr));
    d = v; d.storage_mode = MtlStorageMode::Shared; CHECK(!native_private_texture_dcc_allowed(d, nullptr));
    d = v; d.usage |= static_cast<uint64_t>(MtlTextureUsage::PixelFormatView);
    CHECK(native_private_texture_dcc_allowed(d, nullptr));
    d = v; d.mipmap_levels = 4u; d.array_length = 2u; CHECK(!native_private_texture_dcc_allowed(d, nullptr));
    d = v; d.mipmap_levels = 4u; d.array_length = 1u; CHECK(native_private_texture_dcc_allowed(d, nullptr));
    return 0;
}

static int test_host_texture_prefer_tiled_and_dcc_policy() {
    ++g_tests_run;
    ValidatedTexDesc v{};
    v.texture_type = MtlTextureType::Tex2D;
    v.storage_mode = MtlStorageMode::Shared;
    v.width = 256u;
    v.height = 256u;
    v.depth = 1u;
    v.mipmap_levels = 1u;
    v.array_length = 1u;
    v.effective_slices = 1u;
    v.sample_count = 1u;
    v.usage = static_cast<uint64_t>(MtlTextureUsage::ShaderRead) |
              static_cast<uint64_t>(MtlTextureUsage::ShaderWrite);

    /* Standalone 2D/2DArray/Cube/CubeArray/3D Shared/Managed >= 64px prefer tiled. */
    CHECK(native_host_texture_prefer_tiled(v, false, false, false, false, nullptr));
    CHECK(native_host_texture_prefer_tiled(v, false, false, false, false, "0"));
    CHECK(!native_host_texture_prefer_tiled(v, false, false, false, false, "1")); /* kill-switch */

    ValidatedTexDesc m = v;
    m.storage_mode = MtlStorageMode::Managed;
    CHECK(native_host_texture_prefer_tiled(m, false, false, false, false, nullptr));

    /* Wide/tall >= 16 with >= 8 on the other axis stays tiled; tiny < 16 or < 8 stays linear. */
    ValidatedTexDesc wide = v; wide.width = 16u; wide.height = 8u;
    CHECK(native_host_texture_prefer_tiled(wide, false, false, false, false, nullptr));
    ValidatedTexDesc tall = v; tall.width = 8u; tall.height = 16u;
    CHECK(native_host_texture_prefer_tiled(tall, false, false, false, false, nullptr));
    ValidatedTexDesc tiny = v; tiny.width = 12u; tiny.height = 12u;
    CHECK(!native_host_texture_prefer_tiled(tiny, false, false, false, false, nullptr));
    ValidatedTexDesc thin = v; thin.width = 256u; thin.height = 4u;
    CHECK(!native_host_texture_prefer_tiled(thin, false, false, false, false, nullptr));

    /* Supported types vs 1D / 1DArray / Tex3D / TexBuffer. */
    for (MtlTextureType t : {MtlTextureType::Tex2D, MtlTextureType::Tex2DArray,
                             MtlTextureType::TexCube, MtlTextureType::TexCubeArray}) {
        ValidatedTexDesc tv = v; tv.texture_type = t;
        CHECK(native_host_texture_prefer_tiled(tv, false, false, false, false, nullptr));
    }
    for (MtlTextureType t : {MtlTextureType::Tex1D, MtlTextureType::Tex1DArray,
                             MtlTextureType::Tex3D, MtlTextureType::TexBuffer}) {
        ValidatedTexDesc tv = v; tv.texture_type = t;
        CHECK(!native_host_texture_prefer_tiled(tv, false, false, false, false, nullptr));
    }

    /* IOSurface, buffer-backed, heap-backed, WindowServer, Private, depth/stencil, compressed, MSAA -> false. */
    CHECK(!native_host_texture_prefer_tiled(v, true, false, false, false, nullptr));
    CHECK(!native_host_texture_prefer_tiled(v, false, true, false, false, nullptr));
    CHECK(!native_host_texture_prefer_tiled(v, false, false, true, false, nullptr));
    CHECK(!native_host_texture_prefer_tiled(v, false, false, false, true, nullptr));
    ValidatedTexDesc d = v; d.storage_mode = MtlStorageMode::Private;
    CHECK(!native_host_texture_prefer_tiled(d, false, false, false, false, nullptr));
    d = v; d.is_depth = true;
    CHECK(!native_host_texture_prefer_tiled(d, false, false, false, false, nullptr));
    d = v; d.is_stencil = true;
    CHECK(!native_host_texture_prefer_tiled(d, false, false, false, false, nullptr));
    d = v; d.is_compressed = true;
    CHECK(!native_host_texture_prefer_tiled(d, false, false, false, false, nullptr));
    d = v; d.sample_count = 4u;
    CHECK(!native_host_texture_prefer_tiled(d, false, false, false, false, nullptr));

    /* Tiled DCC eligibility for Private, Shared, and Managed standalone tiled textures. */
    ValidatedTexDesc dcc = v;
    dcc.prefer_linear = false;
    CHECK(native_tiled_texture_dcc_allowed(dcc, nullptr));
    CHECK(!native_tiled_texture_dcc_allowed(dcc, "1"));
    dcc.storage_mode = MtlStorageMode::Managed;
    CHECK(native_tiled_texture_dcc_allowed(dcc, nullptr));
    dcc.storage_mode = MtlStorageMode::Private;
    CHECK(native_tiled_texture_dcc_allowed(dcc, nullptr));
    dcc.storage_mode = MtlStorageMode::Memoryless;
    CHECK(!native_tiled_texture_dcc_allowed(dcc, nullptr));
    dcc = v; dcc.prefer_linear = true;
    CHECK(!native_tiled_texture_dcc_allowed(dcc, nullptr));
    dcc = v; dcc.prefer_linear = false; dcc.usage |= static_cast<uint64_t>(MtlTextureUsage::PixelFormatView);
    CHECK(native_tiled_texture_dcc_allowed(dcc, nullptr));
    dcc = v; dcc.prefer_linear = false; dcc.mipmap_levels = 4u; dcc.effective_slices = 6u;
    CHECK(!native_tiled_texture_dcc_allowed(dcc, nullptr));
    dcc = v; dcc.prefer_linear = false; dcc.mipmap_levels = 4u; dcc.effective_slices = 1u;
    CHECK(native_tiled_texture_dcc_allowed(dcc, nullptr));
    return 0;
}

int test_orphan_vertex_layout_acceptance() {
    ++g_tests_run;
    std::string err;
    /* Render pipeline descriptor with no stage_in attributes remains valid. */
    RenderPipelineDescInput rpd{};
    rpd.has_vertex_function = true;
    rpd.vertex_function_type = static_cast<uint64_t>(MtlFunctionType::Vertex);
    rpd.has_fragment_function = true;
    rpd.fragment_function_type = static_cast<uint64_t>(MtlFunctionType::Fragment);
    rpd.color_count = 1u;
    rpd.colors[0].pixel_format = 80u; /* BGRA8Unorm */
    gm_native_gfx_blend_state_t blends[kGfx12MaxColorTargets] = {};
    CHECK(validate_render_pipeline_desc(rpd, blends, err) == MtlStatus::Ok);
    return 0;
}

namespace {
struct ShaderFacts {
    bool fs_uses_discard = false, fs_writes_depth = false, fs_writes_stencil = false;
    bool fs_writes_sample_mask = false, fs_writes_memory = false, fs_early_z = false;
    bool fs_ordered = false, fs_ordered_per_sample = false, geom_writes_memory = false;
};
} // namespace

/* A pass whose shaders store to memory in any stage must not share a submission. */
static int test_pipeline_writes_memory() {
    for (int fs = 0; fs < 2; ++fs) {
        for (int geom = 0; geom < 2; ++geom) {
            ShaderFacts facts;
            facts.fs_writes_memory = fs != 0;
            facts.geom_writes_memory = geom != 0;
            gm_native_gfx_pipeline_state_t pso = {};
            set_shader_flags(pso, facts);
            CHECK(gm_native_gfx_pipeline_writes_memory(&pso) == (fs != 0 || geom != 0));
            CHECK(pso.ps_writes_memory == (fs != 0)); /* only the pixel shader changes the depth order */
        }
    }
    return 0;
}

static int test_unknown_texture_usage_expansion() {
    ++g_tests_run;
    constexpr uint64_t kRead  = static_cast<uint64_t>(MtlTextureUsage::ShaderRead);
    constexpr uint64_t kWrite = static_cast<uint64_t>(MtlTextureUsage::ShaderWrite);
    constexpr uint64_t kRT    = static_cast<uint64_t>(MtlTextureUsage::RenderTarget);
    constexpr uint64_t kPFV   = static_cast<uint64_t>(MtlTextureUsage::PixelFormatView);

    auto expand = [](uint32_t fmt, MtlTextureType type, uint32_t samples,
                     uint64_t raw_usage, bool is_swizzled) -> uint64_t {
        TexDescInput in{};
        in.texture_type = static_cast<uint64_t>(type);
        in.pixel_format = fmt;
        in.width = 64u;
        in.height = (type == MtlTextureType::Tex1D || type == MtlTextureType::Tex1DArray ||
                     type == MtlTextureType::TexBuffer) ? 1u : 64u;
        in.depth = 1u;
        in.sample_count = samples;
        in.storage_mode = static_cast<uint64_t>(
            (samples > 1u || fmt >= 250u) ? MtlStorageMode::Private : MtlStorageMode::Shared);
        in.usage = raw_usage;
        ValidatedTexDesc out{};
        std::string err;
        if (validate_texture_desc(in, 0ull, out, err) != MtlStatus::Ok) {
            return UINT64_MAX;
        }
        /* Internal ValidatedTexDesc::usage MUST remain unmutated (0 sentinel preserved). */
        if (out.usage != raw_usage) return UINT64_MAX;
        return effective_public_texture_usage(out, lookup_mtl_format_traits(out.pixel_format), is_swizzled);
    };

    /* Standard 2D renderable uncompressed color (RGBA8Unorm = 70). */
    CHECK(expand(70u, MtlTextureType::Tex2D, 1u, 0ull, false) == (kRead | kWrite | kRT | kPFV));
    /* Explicit non-zero usage is returned verbatim without expansion. */
    CHECK(expand(70u, MtlTextureType::Tex2D, 1u, kRead, false) == kRead);
    CHECK(expand(70u, MtlTextureType::Tex2D, 1u, kRT, false) == kRT);
    /* sRGB color (BGRA8Unorm_sRGB = 81): no ShaderWrite, yes RenderTarget + PixelFormatView. */
    CHECK(expand(81u, MtlTextureType::Tex2D, 1u, 0ull, false) == (kRead | kRT | kPFV));
    /* Compressed BC7 (152): ShaderRead + PixelFormatView only (no ShaderWrite, no RenderTarget). */
    CHECK(expand(152u, MtlTextureType::Tex2D, 1u, 0ull, false) == (kRead | kPFV));
    /* Depth (Depth32Float = 252) & DepthStencil (Depth32Float_Stencil8 = 260): no ShaderWrite. */
    CHECK(expand(252u, MtlTextureType::Tex2D, 1u, 0ull, false) == (kRead | kRT | kPFV));
    CHECK(expand(260u, MtlTextureType::Tex2D, 1u, 0ull, false) == (kRead | kRT | kPFV));
    /* MSAA color (4x): no ShaderWrite, yes RenderTarget + PixelFormatView. */
    CHECK(expand(70u, MtlTextureType::Tex2DMultisample, 4u, 0ull, false) == (kRead | kRT | kPFV));
    /* 1D color: ShaderWrite yes, RenderTarget no. */
    CHECK(expand(70u, MtlTextureType::Tex1D, 1u, 0ull, false) == (kRead | kWrite | kPFV));
    /* TextureBuffer: ShaderRead | ShaderWrite only (no RenderTarget, no PixelFormatView). */
    CHECK(expand(70u, MtlTextureType::TexBuffer, 1u, 0ull, false) == (kRead | kWrite));
    /* Sample-only formats: RGB9E5Float (93) and A8Unorm (1) exclude ShaderWrite & RenderTarget. */
    CHECK(expand(93u, MtlTextureType::Tex2D, 1u, 0ull, false) == (kRead | kPFV));
    CHECK(expand(1u, MtlTextureType::Tex2D, 1u, 0ull, false) == (kRead | kPFV));
    /* XR10 (552 linear, 553 sRGB): kFC_None -> no PixelFormatView. */
    CHECK(expand(552u, MtlTextureType::Tex2D, 1u, 0ull, false) == (kRead | kWrite | kRT));
    CHECK(expand(553u, MtlTextureType::Tex2D, 1u, 0ull, false) == (kRead | kRT));
    /* Swizzled view of usage==0 parent strips ShaderWrite | RenderTarget without mutating _desc.usage. */
    CHECK(expand(70u, MtlTextureType::Tex2D, 1u, 0ull, true) == (kRead | kPFV));
    /* Stencil-sampling view (X32_Stencil8 = 261) of Depth32Float_Stencil8 parent with usage==0. */
    {
        TexDescInput pin{};
        pin.texture_type = static_cast<uint64_t>(MtlTextureType::Tex2D);
        pin.pixel_format = 260u;
        pin.width = 64u; pin.height = 64u;
        pin.storage_mode = static_cast<uint64_t>(MtlStorageMode::Private);
        pin.usage = 0ull;
        ValidatedTexDesc parent{}, view{};
        std::string err;
        CHECK(validate_texture_desc(pin, 0ull, parent, err) == MtlStatus::Ok);
        TexViewInput vi{};
        vi.view_format = 261u;
        vi.view_type = static_cast<uint64_t>(MtlTextureType::Tex2D);
        vi.level_start = 0u; vi.level_count = 1u;
        vi.slice_start = 0u; vi.slice_count = 1u;
        CHECK(validate_texture_view(parent, vi, view, err) == MtlStatus::Ok);
        CHECK(view.usage == 0ull);
        CHECK(effective_public_texture_usage(view, lookup_mtl_format_traits(view.pixel_format), false) ==
              (kRead | kPFV));
    }
    return 0;
}

int test_gfx12_bc_swizzle_and_sampler_lod_sanitization() {
    ++g_tests_run;
    using namespace gm::native;

    /* Verify all 6 GFX12 SQ_IMG_RSRC_WORD3.BC_SWIZZLE encodings (Mesa ac_formats.c / af6c5c7d2b). */
    const uint8_t sw_rgba[4] = {0u, 1u, 2u, 3u}; /* X,Y,Z,W */
    const uint8_t sw_rabg[4] = {0u, 3u, 1u, 2u}; /* X,W,Y,Z */
    const uint8_t sw_abgr[4] = {3u, 2u, 1u, 0u}; /* W,Z,Y,X */
    const uint8_t sw_argb[4] = {1u, 2u, 3u, 0u}; /* Y,Z,W,X (ARGB8Unorm opaque black border) */
    const uint8_t sw_a8[4]   = {4u, 4u, 4u, 0u}; /* 0,0,0,X (A8Unorm) */
    const uint8_t sw_bgra[4] = {2u, 1u, 0u, 3u}; /* Z,Y,X,W (BGRA8Unorm / BGR10A2Unorm) */
    const uint8_t sw_grab[4] = {1u, 0u, 3u, 2u}; /* Y,X,W,Z */
    const uint8_t sw_r8[4]   = {0u, 4u, 4u, 5u}; /* X,0,0,1 */

    CHECK(compute_gfx12_bc_swizzle(sw_rgba) == kGfx12BcSwizzleXyzw);
    CHECK(compute_gfx12_bc_swizzle(sw_rabg) == kGfx12BcSwizzleXwyz);
    CHECK(compute_gfx12_bc_swizzle(sw_abgr) == kGfx12BcSwizzleWzyx);
    CHECK(compute_gfx12_bc_swizzle(sw_argb) == kGfx12BcSwizzleWxyz);
    CHECK(compute_gfx12_bc_swizzle(sw_a8)   == kGfx12BcSwizzleWxyz);
    CHECK(compute_gfx12_bc_swizzle(sw_bgra) == kGfx12BcSwizzleZyxw);
    CHECK(compute_gfx12_bc_swizzle(sw_grab) == kGfx12BcSwizzleYxwz);
    CHECK(compute_gfx12_bc_swizzle(sw_r8)   == kGfx12BcSwizzleXwyz);
    CHECK(compute_gfx12_bc_swizzle(sw_a8, true) == kGfx12BcSwizzleXyzw); /* S8 stencil stays XYZW */

    /* Verify sampler LOD sanitization clamps extremes, handles NaN/Inf/-128, and preserves valid values. */
    NativeSamplerDesc sd{};
    sd.mip_filter = SamplerMipFilter::Linear;
    sd.normalized_coords = true;
    sd.lod_min_clamp = 1.5f;
    sd.lod_max_clamp = 12.25f;
    sd.lod_bias = -2.5f;
    Gfx12SamplerLodClamps cl = sanitize_gfx12_sampler_lod(sd);
    CHECK(cl.min_lod == 1.5f && cl.max_lod == 12.25f && cl.lod_bias == -2.5f);

    /* Negative/unclamped -128 and FLT_MAX clamp cleanly to GFX12 [0..17] and [-32..31]. */
    sd.lod_min_clamp = kMetalZeroDerivUnclampedLod;
    sd.lod_max_clamp = std::numeric_limits<float>::max();
    sd.lod_bias = kMetalZeroDerivUnclampedLod;
    cl = sanitize_gfx12_sampler_lod(sd);
    CHECK(cl.min_lod == 0.0f && cl.max_lod == 17.0f && cl.lod_bias == -32.0f);

    /* NaN inputs sanitize cleanly without propagating NaN into Mesa fixed-point packing. */
    sd.lod_min_clamp = std::numeric_limits<float>::quiet_NaN();
    sd.lod_max_clamp = std::numeric_limits<float>::quiet_NaN();
    sd.lod_bias = std::numeric_limits<float>::quiet_NaN();
    cl = sanitize_gfx12_sampler_lod(sd);
    CHECK(cl.min_lod == 0.0f && cl.max_lod == 17.0f && cl.lod_bias == 0.0f);

    /* min > max enforces max >= min; NotMipmapped / unnormalized forces min=max=0. */
    sd.lod_min_clamp = 9.0f;
    sd.lod_max_clamp = 3.0f;
    sd.lod_bias = 100.0f;
    cl = sanitize_gfx12_sampler_lod(sd);
    CHECK(cl.min_lod == 9.0f && cl.max_lod == 9.0f && cl.lod_bias == 31.0f);

    sd.mip_filter = SamplerMipFilter::NotMipmapped;
    cl = sanitize_gfx12_sampler_lod(sd);
    CHECK(cl.min_lod == 0.0f && cl.max_lod == 0.0f && cl.lod_bias == 31.0f);

    sd.mip_filter = SamplerMipFilter::Linear;
    sd.normalized_coords = false;
    cl = sanitize_gfx12_sampler_lod(sd);
    CHECK(cl.min_lod == 0.0f && cl.max_lod == 0.0f);
    return 0;
}

int main() {
    int rc = 0;
    rc |= test_unknown_texture_usage_expansion();
    rc |= test_pipeline_writes_memory();
    rc |= test_hw_linear_mip_layout();
    rc |= test_private_texture_dcc_policy();
    rc |= test_host_texture_prefer_tiled_and_dcc_policy();
    rc |= test_format_traits_and_mappings();
    rc |= test_texture_desc_validation_all_types();
    rc |= test_linear_layout_region_cpu_roundtrip();
    rc |= test_texture_view_validation();
    rc |= test_sampler_and_depth_stencil_encoding();
    rc |= test_memory_limits();
    rc |= test_render_pipeline_pass_viewport_draw_and_rsrc();
    rc |= test_dual_source_mrt_contract();
    rc |= test_texture_blit_validation();
    rc |= test_vertex_format_table();
    rc |= test_clear_color_all_formats_and_edges();
    rc |= test_gfx_extensions_dualsrc_mrt_and_viewport_bounds();
    rc |= test_draw_indirect_validation();
    rc |= test_occlusion_query_validation_and_resolve_planner();
    rc |= test_vertex_amplification_gate_and_validation();
    rc |= test_orphan_vertex_layout_acceptance();
    rc |= test_gfx12_bc_swizzle_and_sampler_lod_sanitization();
    if (rc == 0) {
        std::printf("test_native_m5_gfx_state: PASS (%d tests)\n", g_tests_run);
    }
    return rc;
}
