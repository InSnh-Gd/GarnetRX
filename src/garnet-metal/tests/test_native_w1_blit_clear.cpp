/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_w1_blit_clear.cpp - Offline ASan+UBSan unit tests for Wave 1
 * Track 3/4 Hybrid Blit/Clear Matrix, `buf_copy_plane4` shared push-constant
 * ABI & PM4 emission, DCC depth copy iron rule, and multi-SKU SDMA0/1 routing.
 */
#include "native/gm_native_hybrid_blit.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

using namespace gm::native::hybrid;

static constexpr uint64_t kTestSrcVa   = 0x0000000100100000ull;
static constexpr uint64_t kTestDstVa   = 0x0000000100200000ull;
static constexpr uint64_t kTestPushVa  = 0x0000000100300000ull;
static constexpr uint64_t kTestCodeVa  = 0x0000000100400000ull;

static ClearPassRequest make_fused_clear_req() {
    ClearPassRequest r{};
    r.has_color0 = true;
    r.color0_clear = true;
    r.color0_width = 1920u;
    r.color0_height = 1080u;
    r.color0_layers = 1u;
    r.color0_samples = 1u;
    r.color0_mtl_format = 80u; /* BGRA8Unorm */
    r.color0_gpu_va = kTestSrcVa;
    r.color0_has_dcc = true;
    r.color0_rgba[0] = 0.25f;
    r.color0_rgba[1] = 0.50f;
    r.color0_rgba[2] = 0.75f;
    r.color0_rgba[3] = 1.0f;

    r.has_depth = true;
    r.depth_clear = true;
    r.has_stencil = true;
    r.stencil_clear = true;
    r.ds_width = 1920u;
    r.ds_height = 1080u;
    r.ds_layers = 1u;
    r.ds_samples = 1u;
    r.ds_mtl_format = 260u; /* Depth32Float_Stencil8 */
    r.ds_gpu_va = kTestDstVa;
    r.ds_has_dcc = true;
    r.clear_depth = 0.0f;
    r.clear_stencil = 0x5Au;
    r.hybrid_env_override = "1";
    return r;
}

static TexCopyRouteRequest make_tiled_2d_copy_req() {
    TexCopyRouteRequest r{};
    r.src.gpu_va = kTestSrcVa;
    r.src.width = 512u;
    r.src.height = 512u;
    r.src.depth = 1u;
    r.src.array_layers = 1u;
    r.src.mip_level = 0u;
    r.src.array_slice = 0u;
    r.src.sample_count = 1u;
    r.src.mtl_pixel_format = 70u; /* RGBA8Unorm */
    r.src.bpp = 4u;
    r.src.block_dim = 1u;
    r.src.swizzle_mode = GM_NATIVE_SDMA7_SW_64KB_2D;
    r.src.is_linear = false;
    r.src.is_private = true;
    r.src.has_dcc = true;

    r.dst = r.src;
    r.dst.gpu_va = kTestDstVa;
    r.dst.mtl_pixel_format = 71u; /* RGBA8Unorm_sRGB: same 4B bpp, raw view valid */

    r.width = 256u;
    r.height = 256u;
    r.depth = 1u;
    r.slice_count = 1u;
    r.sdma_active_instance_count = 1u;
    r.hybrid_env_override = "1";
    r.sdma_dual_env_override = "1";
    return r;
}

static void test_fused_clear_and_split_edges() {
    /* 1. Matching Color0 + Depth + Stencil fuses into 1 pass, saving 1 flush. */
    ClearPassRequest req = make_fused_clear_req();
    ClearPlan plan = plan_clear(req);
    assert(plan.route == ClearRoute::FusedColor0DsSinglePass);
    assert(plan.fallback_reason == ClearFallbackReason::None);
    assert(plan.gfx_pass_count == 1u);
    assert(plan.cb_db_flushes_saved == 1u);
    assert(plan.clear_color0 && plan.clear_depth && plan.clear_stencil);
    assert(plan.ds_aspect_mask == 3u);
    assert(plan.forbids_cp_dma);

    FusedClearCommand cmd{};
    assert(build_fused_clear_cmd(req, cmd));
    assert(cmd.valid && cmd.single_pass_fused);
    assert(cmd.flush_count_after == 1u);
    assert(cmd.db_stencil_clear_val == 0x5Au);
    assert(cmd.forbids_cp_dma);
    assert(cmd.scissor_rect.width == 1920u && cmd.scissor_rect.height == 1080u);

    /* 2. Kill-switch GARNET_NATIVE_HYBRID_BLIT=0 splits into 2 passes. */
    ClearPassRequest off = req;
    off.hybrid_env_override = "0";
    plan = plan_clear(off);
    assert(plan.route == ClearRoute::SplitColor0AndDs);
    assert(plan.fallback_reason == ClearFallbackReason::DisabledByKillSwitch);
    assert(plan.gfx_pass_count == 2u);
    assert(plan.cb_db_flushes_saved == 0u);
    assert(plan.forbids_cp_dma);
    assert(!build_fused_clear_cmd(off, cmd));

    /* 3. Geometry mismatch splits. */
    ClearPassRequest geom = req;
    geom.ds_width = 1280u;
    plan = plan_clear(geom);
    assert(plan.route == ClearRoute::SplitColor0AndDs);
    assert(plan.fallback_reason == ClearFallbackReason::GeometryMismatch);

    /* 4. Layer count mismatch splits. */
    ClearPassRequest layers = req;
    layers.ds_layers = 2u;
    plan = plan_clear(layers);
    assert(plan.route == ClearRoute::SplitColor0AndDs);
    assert(plan.fallback_reason == ClearFallbackReason::LayerCountMismatch);

    /* 5. Sample count mismatch splits. */
    ClearPassRequest samples = req;
    samples.color0_samples = 4u;
    plan = plan_clear(samples);
    assert(plan.route == ClearRoute::SplitColor0AndDs);
    assert(plan.fallback_reason == ClearFallbackReason::SampleCountMismatch);

    /* 6. Clear rect mismatch splits; identical custom rects fuse. */
    ClearPassRequest rect_mis = req;
    rect_mis.color0_has_rect = true;
    rect_mis.color0_rect = {0u, 0u, 640u, 360u};
    rect_mis.ds_has_rect = true;
    rect_mis.ds_rect = {16u, 0u, 640u, 360u};
    plan = plan_clear(rect_mis);
    assert(plan.route == ClearRoute::SplitColor0AndDs);
    assert(plan.fallback_reason == ClearFallbackReason::ClearRectMismatch);

    ClearPassRequest rect_ok = rect_mis;
    rect_ok.ds_rect = rect_ok.color0_rect;
    plan = plan_clear(rect_ok);
    assert(plan.route == ClearRoute::FusedColor0DsSinglePass);
    assert(plan.color0_effective_rect.width == 640u);

    /* 7. Stencil-only clear on Depth32Float (no stencil aspect) fails closed. */
    ClearPassRequest bad_aspect = req;
    bad_aspect.depth_clear = false;
    bad_aspect.stencil_clear = true;
    bad_aspect.ds_mtl_format = 252u; /* Depth32Float */
    plan = plan_clear(bad_aspect);
    assert(plan.route == ClearRoute::Invalid);
    assert(plan.fallback_reason == ClearFallbackReason::DepthStencilAspectMissing);

    /* 8. Color0-only, DS-only, and NoOp routes. */
    ClearPassRequest c_only = req;
    c_only.depth_clear = false;
    c_only.stencil_clear = false;
    plan = plan_clear(c_only);
    assert(plan.route == ClearRoute::Color0Only && plan.gfx_pass_count == 1u);

    ClearPassRequest ds_only = req;
    ds_only.color0_clear = false;
    plan = plan_clear(ds_only);
    assert(plan.route == ClearRoute::DsOnly && plan.gfx_pass_count == 1u);

    ClearPassRequest noop = req;
    noop.color0_clear = false;
    noop.depth_clear = false;
    noop.stencil_clear = false;
    plan = plan_clear(noop);
    assert(plan.route == ClearRoute::NoOp && plan.gfx_pass_count == 0u);

    /* 9. Out-of-bounds rect and non-canonical VA fail closed. */
    ClearPassRequest oob = req;
    oob.color0_has_rect = true;
    oob.color0_rect = {1900u, 0u, 64u, 64u};
    plan = plan_clear(oob);
    assert(plan.route == ClearRoute::Invalid);
    assert(plan.fallback_reason == ClearFallbackReason::RectOutOfBounds);

    ClearPassRequest bad_va = req;
    bad_va.ds_gpu_va = 0x0001000000000000ull; /* Non-canonical 48-bit VA */
    plan = plan_clear(bad_va);
    assert(plan.route == ClearRoute::Invalid);
    assert(plan.fallback_reason == ClearFallbackReason::NonCanonicalVa);

    std::printf("[PASS] test_fused_clear_and_split_edges\n");
}

static void test_raw_view_tiled_2d_and_fallbacks() {
    /* 1. Same-bpp (4B) Private tiled 2D RGBA8Unorm -> RGBA8Unorm_sRGB uses raw-view. */
    TexCopyRouteRequest req = make_tiled_2d_copy_req();
    TexCopyRoutePlan plan = plan_tex_copy_route(req);
    assert(plan.status == GM_NATIVE_BLIT_OK);
    assert(plan.route == BlitRouteKind::RawViewTiled2DCopy);
    assert(plan.reason == TexCopyRouteReason::RawViewSameBppTiled2D);
    assert(plan.raw_view_bpp == 4u);
    assert(plan.raw_view_mtl_format == 53u); /* R32Uint */
    assert(plan.avoids_staging_bounce);
    assert(plan.forbids_cp_dma);

    auto pair = req;
    pair.src.single_level_2d = pair.dst.single_level_2d = true;
    pair.src.has_dcc = pair.dst.has_dcc = false;
    pair.dst.mtl_pixel_format = pair.src.mtl_pixel_format;
    pair.dst.tile_swizzle = 3;
    pair.src_origin_x = 8;
    pair.dst_origin_y = 16;
    auto direct = plan_tex_copy_route(pair);
    assert(direct.route == BlitRouteKind::SdmaTiledToTiled && direct.tiled.valid());
    assert(direct.tiled.dwords == 15 && direct.tiled.data[0] == 0x601);
    assert(direct.tiled.data[3] == 8 && direct.tiled.data[9] == (16u << 16));
    assert(direct.tiled.data[7] == (static_cast<uint32_t>(kTestDstVa) | 0x300u));
    assert(direct.tiled.data[13] == 0x00ff00ffu);
    pair.dst_origin_y++;
    assert(!plan_tex_copy_route(pair).tiled.valid());
    pair.dst_origin_y--;
    pair.src.has_dcc = pair.dst.has_dcc = true;
    assert(!plan_tex_copy_route(pair).tiled.valid());
    pair.src.is_depth = true;
    assert(plan_tex_copy_route(pair).route == BlitRouteKind::DbFullscreenDepthDrawCopy);

    /* 2. Verify raw-view format mapping for all valid bpp values (1/2/4/8/16). */
    const uint32_t bpps[5] = {1u, 2u, 4u, 8u, 16u};
    const uint32_t fmts[5] = {13u, 23u, 53u, 103u, 123u};
    for (int i = 0; i < 5; ++i) {
        TexCopyRouteRequest r = req;
        r.src.bpp = bpps[i];
        r.dst.bpp = bpps[i];
        TexCopyRoutePlan p = plan_tex_copy_route(r);
        assert(p.route == BlitRouteKind::RawViewTiled2DCopy);
        assert(p.raw_view_mtl_format == fmts[i]);
    }

    /* 3. Incompatible bpp falls back to ComputeTexCopy. */
    TexCopyRouteRequest bpp_mis = req;
    bpp_mis.dst.bpp = 8u;
    plan = plan_tex_copy_route(bpp_mis);
    assert(plan.route == BlitRouteKind::ComputeTexCopy);
    assert(plan.reason == TexCopyRouteReason::BppMismatch);
    assert(plan.forbids_cp_dma);

    /* 4. Incompatible tile mode falls back to ComputeTexCopy. */
    TexCopyRouteRequest tile_mis = req;
    tile_mis.dst.swizzle_mode = 2u; /* Different swizzle mode */
    plan = plan_tex_copy_route(tile_mis);
    assert(plan.route == BlitRouteKind::ComputeTexCopy);
    assert(plan.reason == TexCopyRouteReason::TileModeMismatch);

    /* 5. Incompatible DCC state falls back to ComputeTexCopy. */
    TexCopyRouteRequest dcc_mis = req;
    dcc_mis.dst.has_dcc = false;
    plan = plan_tex_copy_route(dcc_mis);
    assert(plan.route == BlitRouteKind::ComputeTexCopy);
    assert(plan.reason == TexCopyRouteReason::DccCompatibilityMismatch);

    /* 6. Mip mismatch falls back to ComputeTexCopy. */
    TexCopyRouteRequest mip_mis = req;
    mip_mis.dst.mip_level = 1u;
    plan = plan_tex_copy_route(mip_mis);
    assert(plan.route == BlitRouteKind::ComputeTexCopy);
    assert(plan.reason == TexCopyRouteReason::MipLevelMismatch);

    /* 7. Block dim mismatch (compressed vs uncompressed same bpp=16) falls back. */
    TexCopyRouteRequest blk_mis = req;
    blk_mis.src.bpp = 16u;
    blk_mis.src.block_dim = 4u;
    blk_mis.dst.bpp = 16u;
    blk_mis.dst.block_dim = 1u;
    plan = plan_tex_copy_route(blk_mis);
    assert(plan.route == BlitRouteKind::ComputeTexCopy);
    assert(plan.reason == TexCopyRouteReason::BlockDimMismatch);

    /* 8. Kill-switch disables raw-view optimization cleanly to ComputeTexCopy. */
    TexCopyRouteRequest off = req;
    off.hybrid_env_override = "0";
    plan = plan_tex_copy_route(off);
    assert(plan.route == BlitRouteKind::ComputeTexCopy);
    assert(plan.reason == TexCopyRouteReason::DisabledByKillSwitch);

    std::printf("[PASS] test_raw_view_tiled_2d_and_fallbacks\n");
}

static void test_dcc_depth_iron_rule_never_cp_dma() {
    /* Exhaustive combinations: src/dst depth/stencil + DCC + kill-switch + prefer_cp_dma. */
    const bool bools[2] = {false, true};
    for (bool src_ds : bools) {
        for (bool dst_ds : bools) {
            if (!src_ds && !dst_ds)
                continue;
            for (bool src_dcc : bools) {
                for (bool dst_dcc : bools) {
                    if (!src_dcc && !dst_dcc)
                        continue;
                    for (bool prefer_cp : bools) {
                        const char *envs[2] = {"1", "0"};
                        for (const char *env : envs) {
                            TexCopyRouteRequest r = make_tiled_2d_copy_req();
                            r.src.is_depth = src_ds;
                            r.src.is_stencil = src_ds;
                            r.dst.is_depth = dst_ds;
                            r.dst.is_stencil = dst_ds;
                            r.src.has_dcc = src_dcc;
                            r.dst.has_dcc = dst_dcc;
                            /* Even if caller pretends surface is linear + prefers CP DMA: */
                            r.src.is_linear = !src_dcc;
                            r.dst.is_linear = !dst_dcc;
                            r.src.swizzle_mode = src_dcc ? GM_NATIVE_SDMA7_SW_64KB_2D : 0u;
                            r.dst.swizzle_mode = dst_dcc ? GM_NATIVE_SDMA7_SW_64KB_2D : 0u;
                            r.prefer_cp_dma_for_linear = prefer_cp;
                            r.hybrid_env_override = env;

                            TexCopyRoutePlan p = plan_tex_copy_route(r);
                            assert(p.status == GM_NATIVE_BLIT_OK);
                            assert(p.route == BlitRouteKind::DbFullscreenDepthDrawCopy);
                            assert(p.route != BlitRouteKind::CpDmaLinearCopy);
                            assert(p.reason == TexCopyRouteReason::DccDepthIronRule);
                            assert(p.forbids_cp_dma);
                            assert(p.avoids_staging_bounce);
                        }
                    }
                }
            }
        }
    }

    for (bool linear : bools) {
        for (bool dcc : bools) {
            auto r = make_tiled_2d_copy_req();
            r.src.is_linear = r.dst.is_linear = linear;
            r.src.swizzle_mode = r.dst.swizzle_mode = linear ? 0u : GM_NATIVE_SDMA7_SW_64KB_2D;
            r.src.has_dcc = r.dst.has_dcc = dcc;
            r.src.single_level_2d = r.dst.single_level_2d = true;
            r.prefer_cp_dma_for_linear = true;
            for (uint32_t fmt : {250u, 252u, 253u, 255u, 260u, 261u}) {
                for (unsigned mask : {1u, 2u, 3u}) {
                    r.src.mtl_pixel_format = (mask & 1u) ? fmt : 70u;
                    r.dst.mtl_pixel_format = (mask & 2u) ? fmt : 70u;
                    const auto plan = plan_tex_copy_route(r);
                    assert(plan.route == BlitRouteKind::DbFullscreenDepthDrawCopy);
                    assert(plan.forbids_cp_dma && !plan.tiled.valid());
                    assert(tex_copy_forbids_cp_dma(r.src, r.dst));
                }
            }
            for (uint32_t bad : {0u, 21u, 251u, 262u, UINT32_MAX}) {
                for (unsigned mask : {1u, 2u, 3u}) {
                    r.src.mtl_pixel_format = (mask & 1u) ? bad : 70u;
                    r.dst.mtl_pixel_format = (mask & 2u) ? bad : 70u;
                    const auto plan = plan_tex_copy_route(r);
                    assert(plan.route == BlitRouteKind::Invalid && plan.status != GM_NATIVE_BLIT_OK);
                    assert(plan.forbids_cp_dma && !plan.tiled.valid());
                }
            }
        }
    }

    /* Also confirm defense-in-depth on pitched buffer copy router. */
    PitchedBufCopyRouteRequest br{};
    br.copy.src_gpu_va = kTestSrcVa;
    br.copy.src_len = 4096u;
    br.copy.dst_gpu_va = kTestDstVa;
    br.copy.dst_len = 4096u;
    br.copy.row_bytes = 64u;
    br.copy.row_count = 4u;
    br.involves_dcc_depth = true;
    PitchedBufCopyRoutePlan bp = plan_pitched_buf_copy_route(br);
    assert(bp.route == BufCopyRouteKind::Invalid);
    assert(bp.forbids_cp_dma);

    std::printf("[PASS] test_dcc_depth_iron_rule_never_cp_dma\n");
}

static void test_plane4_abi_dispatch_and_emit() {
    static_assert(sizeof(gm_native_buf_copy_plane4_push_t) == 64u, "64B push ABI");
    static_assert(offsetof(gm_native_buf_copy_plane4_push_t, src_va) == 0u, "src_va");
    static_assert(offsetof(gm_native_buf_copy_plane4_push_t, dst_va) == 8u, "dst_va");
    static_assert(offsetof(gm_native_buf_copy_plane4_push_t, row_dwords) == 16u, "row_dwords");
    static_assert(offsetof(gm_native_buf_copy_plane4_push_t, row_count) == 20u, "row_count");
    static_assert(offsetof(gm_native_buf_copy_plane4_push_t, src_row_pitch_dwords) == 24u, "src_pitch");
    static_assert(offsetof(gm_native_buf_copy_plane4_push_t, dst_row_pitch_dwords) == 28u, "dst_pitch");
    static_assert(offsetof(gm_native_buf_copy_plane4_push_t, src_slice_pitch_dwords) == 32u, "src_slice");
    static_assert(offsetof(gm_native_buf_copy_plane4_push_t, dst_slice_pitch_dwords) == 36u, "dst_slice");
    static_assert(offsetof(gm_native_buf_copy_plane4_push_t, slice_count) == 40u, "slice_count");
    static_assert(offsetof(gm_native_buf_copy_plane4_push_t, flags) == 44u, "flags");
    static_assert(offsetof(gm_native_buf_copy_plane4_push_t, reserved) == 48u, "reserved");

    /* Narrow pitched 4B-aligned transfer (132B row, 140B src pitch, 256B dst pitch, 3 slices). */
    PitchedBufCopyRouteRequest req{};
    req.copy.src_bo_id = 1u;
    req.copy.src_gpu_va = kTestSrcVa + 4ull; /* 4B-aligned, non-16B */
    req.copy.src_offset = 0ull;
    req.copy.src_len = 16384ull;
    req.copy.src_row_pitch_bytes = 140ull;
    req.copy.src_slice_pitch_bytes = 2048ull;
    req.copy.dst_bo_id = 2u;
    req.copy.dst_gpu_va = kTestDstVa + 8ull; /* 4B-aligned, non-16B */
    req.copy.dst_offset = 0ull;
    req.copy.dst_len = 16384ull;
    req.copy.dst_row_pitch_bytes = 256ull;
    req.copy.dst_slice_pitch_bytes = 4096ull;
    req.copy.row_bytes = 132ull; /* 33 dwords -> ceil_div(33, 64) = 1 group X */
    req.copy.row_count = 8u;
    req.copy.slice_count = 3u;
    req.copy.temporal_nt = true;
    req.hybrid_env_override = "1";

    PitchedBufCopyRoutePlan plan = plan_pitched_buf_copy_route(req);
    assert(plan.status == GM_NATIVE_BLIT_OK);
    assert(plan.route == BufCopyRouteKind::Plane4Compute);
    assert(plan.forbids_cp_dma);
    assert(plan.plane4_plan.dispatch_groups[0] == 1u);
    assert(plan.plane4_plan.dispatch_groups[1] == 8u);
    assert(plan.plane4_plan.dispatch_groups[2] == 3u);
    assert(plan.plane4_plan.push.src_va == kTestSrcVa + 4ull);
    assert(plan.plane4_plan.push.dst_va == kTestDstVa + 8ull);
    assert(plan.plane4_plan.push.row_dwords == 33u);
    assert(plan.plane4_plan.push.row_count == 8u);
    assert(plan.plane4_plan.push.src_row_pitch_dwords == 35u);
    assert(plan.plane4_plan.push.dst_row_pitch_dwords == 64u);
    assert(plan.plane4_plan.push.src_slice_pitch_dwords == 512u);
    assert(plan.plane4_plan.push.dst_slice_pitch_dwords == 1024u);
    assert(plan.plane4_plan.push.slice_count == 3u);
    assert((plan.plane4_plan.push.flags & GM_NATIVE_PLANE4_FLAG_NON_OVERLAP_VERIFIED) != 0u);
    assert((plan.plane4_plan.push.flags & GM_NATIVE_PLANE4_FLAG_TEMPORAL_NT) != 0u);
    assert((plan.plane4_plan.push.flags & GM_NATIVE_PLANE4_FLAG_HAS_3D_SLICES) != 0u);
    for (uint32_t pad : plan.plane4_plan.push.reserved) {
        assert(pad == 0u);
    }

    /* Emit PM4 dispatch into a compute encoder and verify non-empty packet stream. */
    uint32_t ib_words[256] = {};
    gm_native_compute_ib_t ib{};
    assert(gm_native_ib_init(&ib, ib_words, 256u));
    gm_native_hazard_tracker_t hazard{};
    gm_native_hazard_init(&hazard, true);
    gm_native_compute_encoder_t enc{};
    assert(gm_native_encoder_init(&enc, &ib, &hazard));

    gm_native_blit_kernel_desc_t k{};
    k.code_va = kTestCodeVa;
    k.rsrc1 = 0x00000004u;
    k.rsrc2 = 0x00000008u;
    k.wave_size = 32u;
    k.threads[0] = GM_NATIVE_BLIT_PLANE4_WG_X;
    k.threads[1] = GM_NATIVE_BLIT_PLANE4_WG_Y;
    k.threads[2] = GM_NATIVE_BLIT_PLANE4_WG_Z;
    k.num_user_sgprs = 4u;

    gm_native_buf_copy_plane4_push_t emitted_push{};
    gm_native_buf_copy_plane4_plan_t emitted_plan{};
    const gm_native_blit_status_t st = gm_native_blit_emit_buf_copy_plane4(
        &enc, &k, &req.copy, kTestPushVa, &emitted_push, &emitted_plan);
    assert(st == GM_NATIVE_BLIT_OK);
    assert(ib.len_dw > 0u && !ib.overflowed && ib.dispatches_emitted == 1u);
    assert(std::memcmp(&emitted_push, &plan.plane4_plan.push, sizeof(emitted_push)) == 0);

    /* Unaligned (2B) pitched copy falls back cleanly to ComputeByte. */
    PitchedBufCopyRouteRequest unaligned = req;
    unaligned.copy.row_bytes = 130ull;
    plan = plan_pitched_buf_copy_route(unaligned);
    assert(plan.status == GM_NATIVE_BLIT_ERR_UNALIGNED);
    assert(plan.route == BufCopyRouteKind::ComputeByte);

    /* Overlap is rejected fail-closed. */
    PitchedBufCopyRouteRequest overlap = req;
    overlap.copy.dst_gpu_va = overlap.copy.src_gpu_va + 16ull;
    plan = plan_pitched_buf_copy_route(overlap);
    assert(plan.status == GM_NATIVE_BLIT_ERR_OVERLAP);
    assert(plan.route == BufCopyRouteKind::Invalid);

    /* Wide tightly contiguous copy routes through SDMA linear on active SKU engine. */
    PitchedBufCopyRouteRequest contig{};
    contig.copy.src_gpu_va = kTestSrcVa;
    contig.copy.src_len = 65536ull;
    contig.copy.dst_gpu_va = kTestDstVa;
    contig.copy.dst_len = 65536ull;
    contig.copy.row_bytes = 65536ull;
    contig.copy.row_count = 1u;
    contig.copy.slice_count = 1u;
    contig.sdma_active_instance_count = 1u;
    plan = plan_pitched_buf_copy_route(contig);
    assert(plan.status == GM_NATIVE_BLIT_OK);
    assert(plan.route == BufCopyRouteKind::SdmaLinear);
    assert(plan.sdma_engine == GM_NATIVE_SDMA_ENGINE_0);
    assert(!plan.forbids_cp_dma);

    std::printf("[PASS] test_plane4_abi_dispatch_and_emit\n");
}

static void test_multi_sku_sdma_routing() {
    /* Verify GC version -> SKU active SDMA count mapping. */
    assert(gm_native_sdma_instance_count_for_gc(GM_NATIVE_GC_12_0_0_NAVI44) == 1u);
    assert(gm_native_sdma_instance_count_for_gc(GM_NATIVE_GC_12_0_1_NAVI48) == 2u);
    assert(gm_native_sdma_instance_count_for_gc(0u) == 1u); /* Fail-closed */
    assert(gm_native_sdma_instance_count_for_gc(0xDEADBEEFu) == 1u); /* Fail-closed */

    /* Navi 44 (count=1) strictly emits SDMA0 even when GARNET_NATIVE_SDMA_DUAL=1. */
    SdmaEngineRouter navi44 = SdmaEngineRouter::for_gc_version(GM_NATIVE_GC_12_0_0_NAVI44, "1");
    assert(navi44.active_instance_count() == 1u);
    assert(navi44.effective_instance_count() == 1u);
    for (int i = 0; i < 32; ++i) {
        assert(navi44.select_engine(4096ull) == GM_NATIVE_SDMA_ENGINE_0);
    }
    assert(navi44.engine_ops(0u) == 32u);
    assert(navi44.engine_ops(1u) == 0u);

    /* Reported sdma_active_instance_count overrides GC-version fallback in both directions. */
    SdmaEngineRouter navi44_dual = SdmaEngineRouter::for_gc_version(
        GM_NATIVE_GC_12_0_0_NAVI44, "1", 2u);
    assert(navi44_dual.active_instance_count() == 2u);
    assert(navi44_dual.effective_instance_count() == 2u);
    assert(navi44_dual.select_engine(4096ull) == GM_NATIVE_SDMA_ENGINE_0);
    assert(navi44_dual.select_engine(4096ull) == GM_NATIVE_SDMA_ENGINE_1);

    SdmaEngineRouter navi48_single = SdmaEngineRouter::for_gc_version(
        GM_NATIVE_GC_12_0_1_NAVI48, "1", 1u);
    assert(navi48_single.active_instance_count() == 1u);
    assert(navi48_single.effective_instance_count() == 1u);
    assert(navi48_single.select_engine(4096ull) == GM_NATIVE_SDMA_ENGINE_0);
    assert(navi48_single.select_engine(4096ull) == GM_NATIVE_SDMA_ENGINE_0);

    SdmaEngineRouter unknown_dual = SdmaEngineRouter::for_gc_version(0u, "1", 2u);
    assert(unknown_dual.active_instance_count() == 2u);
    assert(unknown_dual.effective_instance_count() == 2u);

    /* Unknown / 0 reported count fails closed to SDMA0. */
    SdmaEngineRouter zero_sku(0u, "1");
    assert(zero_sku.effective_instance_count() == 1u);
    assert(zero_sku.select_engine(1024ull) == GM_NATIVE_SDMA_ENGINE_0);

    /* Navi 48 (count=2) round-robins equal transfers across SDMA0 and SDMA1. */
    SdmaEngineRouter navi48 = SdmaEngineRouter::for_gc_version(GM_NATIVE_GC_12_0_1_NAVI48, "1");
    assert(navi48.active_instance_count() == 2u);
    assert(navi48.effective_instance_count() == 2u);
    assert(navi48.dual_enabled());
    for (int i = 0; i < 16; ++i) {
        const uint32_t eng = navi48.select_engine(4096ull);
        assert(eng == static_cast<uint32_t>(i & 1));
    }
    assert(navi48.engine_ops(0u) == 8u && navi48.engine_ops(1u) == 8u);
    assert(navi48.engine_bytes(0u) == 32768ull && navi48.engine_bytes(1u) == 32768ull);

    /* Load balancing: a heavy copy on SDMA0 pushes subsequent small copies to SDMA1. */
    navi48.reset();
    assert(navi48.select_engine(1048576ull) == GM_NATIVE_SDMA_ENGINE_0);
    assert(navi48.select_engine(4096ull) == GM_NATIVE_SDMA_ENGINE_1);
    assert(navi48.select_engine(4096ull) == GM_NATIVE_SDMA_ENGINE_1);
    navi48.complete_bytes(0u, 1048576ull);
    assert(navi48.select_engine(4096ull) == GM_NATIVE_SDMA_ENGINE_0);

    /* Kill-switch GARNET_NATIVE_SDMA_DUAL=0 forces Navi 48 back to SDMA0 only. */
    SdmaEngineRouter navi48_off = SdmaEngineRouter::for_gc_version(GM_NATIVE_GC_12_0_1_NAVI48, "0");
    assert(navi48_off.active_instance_count() == 2u);
    assert(navi48_off.effective_instance_count() == 1u);
    assert(!navi48_off.dual_enabled());
    for (int i = 0; i < 16; ++i) {
        assert(navi48_off.select_engine(4096ull) == GM_NATIVE_SDMA_ENGINE_0);
    }
    assert(navi48_off.engine_ops(1u) == 0u);

    /* Confirm linear texture copy router also obeys Navi 44 vs Navi 48 SDMA routing. */
    TexCopyRouteRequest lin{};
    lin.src.gpu_va = kTestSrcVa;
    lin.src.width = 64u;
    lin.src.height = 64u;
    lin.src.depth = 1u;
    lin.src.array_layers = 1u;
    lin.src.mtl_pixel_format = 70u;
    lin.src.bpp = 4u;
    lin.src.block_dim = 1u;
    lin.src.is_linear = true;
    lin.src.swizzle_mode = 0u;
    lin.dst = lin.src;
    lin.dst.gpu_va = kTestDstVa;
    lin.width = 64u;
    lin.height = 64u;
    lin.depth = 1u;
    lin.slice_count = 1u;
    lin.sdma_router = &navi48;
    lin.hybrid_env_override = "1";
    navi48.reset();
    TexCopyRoutePlan p0 = plan_tex_copy_route(lin);
    TexCopyRoutePlan p1 = plan_tex_copy_route(lin);
    assert(p0.route == BlitRouteKind::SdmaLinearCopy && p0.sdma_engine == 0u);
    assert(p1.route == BlitRouteKind::SdmaLinearCopy && p1.sdma_engine == 1u);

    std::printf("[PASS] test_multi_sku_sdma_routing\n");
}

static void test_buf_tex_blit_routing_and_dcc_depth() {
    gm_native_blit_buf_tex_req_t rq{};
    rq.dir = GM_NATIVE_BLIT_BUF_TO_TEX;
    rq.buf_bo_id = 1u;
    rq.buf_gpu_va = kTestSrcVa;
    rq.buf_offset = 0ull;
    rq.buf_len = 512u * 512u * 4u;
    rq.bytes_per_row = 256u * 4u;
    rq.bytes_per_image = 0ull;
    rq.tex_bo_id = 2u;
    rq.tex_gpu_va = kTestDstVa; /* 64 KiB aligned */
    rq.tex_width = 512u;
    rq.tex_height = 512u;
    rq.tex_depth = 1u;
    rq.tex_array_layers = 1u;
    rq.mip_level = 0u;
    rq.array_slice = 0u;
    rq.width = 256u;
    rq.height = 256u;
    rq.depth = 1u;
    rq.bpp = 4u;
    rq.block_dim = 1u;
    rq.tex_is_linear = false;
    rq.tex_has_dcc = false;
    rq.tile_swizzle = 5u;
    rq.tex_swizzle_mode = GM_NATIVE_SDMA7_SW_64KB_2D;

    /* 1. Uncompressed Private SW_64KB_2D buf->tex builds a 14-DW SDMA7 packet. */
    SdmaEngineRouter router(2u, "1");
    BufTexBlitRoutePlan p = plan_buf_tex_blit_route(rq, false, false, 2u, "1", "1", &router);
    assert(p.status == GM_NATIVE_BLIT_OK);
    assert(p.route == BufTexBlitRouteKind::SdmaTiledSubWindow);
    assert(p.tiled.valid() && p.tiled.dwords == GM_NATIVE_SDMA7_TILED_SW_DWORDS);
    assert((p.tiled.data[0] & (1u << 31)) == 0u); /* detile == 0 */
    assert(p.sdma_engine == GM_NATIVE_SDMA_ENGINE_0);
    assert(p.tiled.data[1] == (static_cast<uint32_t>(rq.tex_gpu_va) | (5u << 8)));
    auto bad = p;
    bad.tiled.data[0] |= 1u << 19;
    assert(!bad.tiled.valid());
    bad = p;
    --bad.tiled.dwords;
    assert(!bad.tiled.valid());
    auto layered = rq;
    layered.tex_array_layers = 2;
    assert(!plan_buf_tex_blit_route(layered, false, false, 1u).tiled.valid());
    auto volume = rq;
    volume.tex_depth = 2;
    volume.origin_z = 1;
    assert(!plan_buf_tex_blit_route(volume, false, false, 1u).tiled.valid());
    assert(p.forbids_cp_dma);

    /* 2. tex->buf detile alternates onto SDMA1 when 2 engines are reported. */
    gm_native_blit_buf_tex_req_t det = rq;
    det.dir = GM_NATIVE_BLIT_TEX_TO_BUF;
    p = plan_buf_tex_blit_route(det, false, false, 2u, "1", "1", &router);
    assert(p.status == GM_NATIVE_BLIT_OK);
    assert(p.route == BufTexBlitRouteKind::SdmaTiledSubWindow);
    assert(p.tiled.valid() && p.tiled.dwords == GM_NATIVE_SDMA7_TILED_SW_DWORDS);
    assert((p.tiled.data[0] & (1u << 31)) != 0u); /* detile == 1 */
    assert(p.sdma_engine == GM_NATIVE_SDMA_ENGINE_1);
    assert(p.tiled.valid());
    assert(plan_buf_tex_blit_route(det, false, false, 1u, "1").tiled.valid());
    assert(p.forbids_cp_dma);

    /* 3. Linear non-DCC color routes through SdmaLinearCopy. */
    gm_native_blit_buf_tex_req_t lin = rq;
    lin.tex_is_linear = true;
    lin.tex_swizzle_mode = 0u;
    p = plan_buf_tex_blit_route(lin, false, false, 1u, "1", "1", nullptr);
    assert(p.status == GM_NATIVE_BLIT_OK);
    assert(p.route == BufTexBlitRouteKind::SdmaLinearCopy);
    assert(!p.forbids_cp_dma);

    /* 4. DCC depth/stencil MUST route to DbFullscreenDepthDrawCopy even if kill-switch=0 or linear. */
    for (int is_lin = 0; is_lin < 2; ++is_lin) {
        for (int is_dcc = 0; is_dcc < 2; ++is_dcc) {
            gm_native_blit_buf_tex_req_t ds = rq;
            ds.tex_is_linear = (is_lin != 0);
            ds.tex_swizzle_mode = ds.tex_is_linear ? 0u : GM_NATIVE_SDMA7_SW_64KB_2D;
            ds.tex_has_dcc = (is_dcc != 0);
            for (auto dir : {GM_NATIVE_BLIT_BUF_TO_TEX, GM_NATIVE_BLIT_TEX_TO_BUF}) {
                ds.dir = dir;
                for (unsigned aspects : {1u, 2u, 3u}) {
                    for (const char *env : {"0", "1"}) {
                        p = plan_buf_tex_blit_route(ds, aspects & 1u, aspects & 2u, 2u, env, "1", &router);
                        assert(p.route == BufTexBlitRouteKind::DbFullscreenDepthDrawCopy);
                        assert(!p.tiled.valid() && !p.buf_tex_plan.sdma_tiled_eligible);
                        assert(p.forbids_cp_dma);
                    }
                }
            }
        }
    }

    /* 5. DCC color surface must never route to un-flagged (PTE.DCC=0) SDMA. */
    gm_native_blit_buf_tex_req_t dcc_col = rq;
    dcc_col.tex_has_dcc = true;
    p = plan_buf_tex_blit_route(dcc_col, false, false, 2u, "1", "1", &router);
    assert(p.route == BufTexBlitRouteKind::ComputeBufTex);
    assert(!p.tiled.valid() && p.forbids_cp_dma);

    /* 6. 3D slice / mip > 0 / compressed / misaligned VA / kill-switch fall back to ComputeBufTex. */
    gm_native_blit_buf_tex_req_t t3d = rq;
    t3d.tex_depth = 4u; t3d.depth = 2u;
    t3d.buf_len = 512u * 512u * 4u * 2u;
    p = plan_buf_tex_blit_route(t3d, false, false, 1u, "1", "1", nullptr);
    assert(p.route == BufTexBlitRouteKind::ComputeBufTex && !p.tiled.valid());

    gm_native_blit_buf_tex_req_t mip1 = rq;
    mip1.mip_level = 1u;
    p = plan_buf_tex_blit_route(mip1, false, false, 1u, "1", "1", nullptr);
    assert(p.route == BufTexBlitRouteKind::ComputeBufTex && !p.tiled.valid());

    gm_native_blit_buf_tex_req_t bc = rq;
    bc.bpp = 16u; bc.block_dim = 4u;
    bc.bytes_per_row = (256u / 4u) * 16u;
    p = plan_buf_tex_blit_route(bc, false, false, 1u, "1", "1", nullptr);
    assert(p.route == BufTexBlitRouteKind::ComputeBufTex && !p.tiled.valid());

    gm_native_blit_buf_tex_req_t unalign_tex = rq;
    unalign_tex.tex_gpu_va = kTestDstVa + 4096ull; /* Not 64 KiB aligned */
    p = plan_buf_tex_blit_route(unalign_tex, false, false, 1u, "1", "1", nullptr);
    assert(p.route == BufTexBlitRouteKind::ComputeBufTex && !p.tiled.valid());

    p = plan_buf_tex_blit_route(rq, false, false, 1u, "0", "1", nullptr);
    assert(p.route == BufTexBlitRouteKind::ComputeBufTex && !p.tiled.valid());

    /* 7. Out-of-bounds buffer fails closed as Invalid. */
    gm_native_blit_buf_tex_req_t oob = rq;
    oob.buf_len = 64u;
    p = plan_buf_tex_blit_route(oob, false, false, 1u, "1", "1", nullptr);
    assert(p.route == BufTexBlitRouteKind::Invalid && p.forbids_cp_dma);

    std::printf("[PASS] test_buf_tex_blit_routing_and_dcc_depth\n");
}

static void test_multimip_dcc_tex2d_compute_route_and_rejects() {
    /* Exact geometry from test-metal3-io-queue.m: 16x16 2-mip RGBA8Uint Private DCC Tex2D. */
    gm_native_blit_buf_tex_req_t mip0{};
    mip0.dir = GM_NATIVE_BLIT_BUF_TO_TEX;
    mip0.buf_bo_id = 1u;
    mip0.buf_gpu_va = kTestSrcVa;
    mip0.buf_offset = 4096u;
    mip0.buf_len = 16384u;
    mip0.bytes_per_row = 48u;
    mip0.bytes_per_image = 48u * 8u;
    mip0.tex_bo_id = 2u;
    mip0.tex_gpu_va = kTestDstVa;
    mip0.tex_width = 16u;
    mip0.tex_height = 16u;
    mip0.tex_depth = 1u;
    mip0.tex_array_layers = 1u;
    mip0.mip_level = 0u;
    mip0.array_slice = 0u;
    mip0.origin_x = 4u;
    mip0.origin_y = 4u;
    mip0.width = 8u;
    mip0.height = 8u;
    mip0.depth = 1u;
    mip0.bpp = 4u;
    mip0.block_dim = 1u;
    mip0.tex_is_linear = false;
    mip0.tex_has_dcc = true;

    for (gm_native_blit_tex_dir_t dir : {GM_NATIVE_BLIT_BUF_TO_TEX, GM_NATIVE_BLIT_TEX_TO_BUF}) {
        gm_native_blit_buf_tex_req_t q0 = mip0;
        q0.dir = dir;
        BufTexBlitRoutePlan p0 = plan_buf_tex_blit_route(q0, false, false, 1u, "1", "1", nullptr);
        assert(p0.route == BufTexBlitRouteKind::ComputeBufTex);
        assert(p0.forbids_cp_dma && !p0.tiled.valid());
        assert(p0.buf_tex_plan.buf_start_va == kTestSrcVa + 4096u);
        assert(p0.buf_tex_plan.row_stride_bytes == 48u);
        assert(raw_view_format_for_bpp(4u) == 53u /* R32Uint */);

        gm_native_blit_buf_tex_req_t q1 = mip0;
        q1.dir = dir;
        q1.buf_offset = 0u;
        q1.bytes_per_row = 32u;
        q1.bytes_per_image = 32u * 8u;
        q1.mip_level = 1u;
        q1.origin_x = 0u;
        q1.origin_y = 0u;
        BufTexBlitRoutePlan p1 = plan_buf_tex_blit_route(q1, false, false, 1u, "1", "1", nullptr);
        assert(p1.route == BufTexBlitRouteKind::ComputeBufTex);
        assert(p1.forbids_cp_dma && !p1.tiled.valid());
        assert(p1.buf_tex_plan.buf_start_va == kTestSrcVa);
        assert(p1.buf_tex_plan.row_stride_bytes == 32u);

        /* Overflowing mip 1 extent (9 > 16>>1) must fail closed as Invalid. */
        gm_native_blit_buf_tex_req_t q_oob = q1;
        q_oob.width = 9u;
        BufTexBlitRoutePlan p_oob = plan_buf_tex_blit_route(q_oob, false, false, 1u, "1", "1", nullptr);
        assert(p_oob.route == BufTexBlitRouteKind::Invalid && p_oob.forbids_cp_dma);
    }

    /* Multi-level DCC Tex2D->Tex2D copy stays on ComputeTexCopy / RawViewTiled2DCopy. */
    TexCopyRouteRequest t2t = make_tiled_2d_copy_req();
    t2t.src.width = 16u; t2t.src.height = 16u;
    t2t.src.single_level_2d = false;
    t2t.src.mip_level = 1u;
    t2t.dst = t2t.src;
    t2t.dst.gpu_va = kTestDstVa;
    t2t.width = 8u; t2t.height = 8u;
    TexCopyRoutePlan pt = plan_tex_copy_route(t2t);
    assert((pt.route == BlitRouteKind::ComputeTexCopy || pt.route == BlitRouteKind::RawViewTiled2DCopy) &&
           pt.forbids_cp_dma && !pt.tiled.valid());

    std::printf("[PASS] test_multimip_dcc_tex2d_compute_route_and_rejects\n");
}

static void test_subresource_oob_bpp_msaa_and_dcc_cross_layer_matrix() {
    /* 1. Mip level out of range rejected fail-closed. */
    TexCopyRouteRequest r = make_tiled_2d_copy_req();
    r.src.mip_level = 32u;
    TexCopyRoutePlan p = plan_tex_copy_route(r);
    assert(p.route == BlitRouteKind::Invalid && p.forbids_cp_dma);

    /* 2. Array slice out of range rejected fail-closed. */
    r = make_tiled_2d_copy_req();
    r.src.array_layers = 4u;
    r.src.array_slice = 4u;
    p = plan_tex_copy_route(r);
    assert(p.route == BlitRouteKind::Invalid && p.forbids_cp_dma);

    /* 3. 3D depth Z origin + depth OOB rejected fail-closed. */
    r = make_tiled_2d_copy_req();
    r.src.depth = 8u;
    r.dst.depth = 8u;
    r.src_origin_z = 6u;
    r.depth = 4u;
    p = plan_tex_copy_route(r);
    assert(p.route == BlitRouteKind::Invalid && p.forbids_cp_dma);

    /* 4. src.bpp != dst.bpp routes off tiled raw-view fast path & forbids CP DMA. */
    r = make_tiled_2d_copy_req();
    r.src.bpp = 4u;
    r.dst.bpp = 8u;
    p = plan_tex_copy_route(r);
    assert(p.route == BlitRouteKind::ComputeTexCopy &&
           p.reason == TexCopyRouteReason::BppMismatch &&
           p.forbids_cp_dma);

    /* 5. MSAA sample-count mismatch routes off tiled raw-view fast path & forbids CP DMA. */
    r = make_tiled_2d_copy_req();
    r.src.sample_count = 4u;
    r.dst.sample_count = 1u;
    p = plan_tex_copy_route(r);
    assert(p.route == BlitRouteKind::ComputeTexCopy &&
           p.reason == TexCopyRouteReason::SampleCountMismatch &&
           p.forbids_cp_dma);

    /* 6. Cross-layer DCC array copy strictly forbids CP DMA. */
    r = make_tiled_2d_copy_req();
    r.src.has_dcc = true;
    r.dst.has_dcc = true;
    r.src.array_layers = 4u;
    r.dst.array_layers = 4u;
    r.src.array_slice = 1u;
    r.dst.array_slice = 2u;
    r.slice_count = 2u;
    p = plan_tex_copy_route(r);
    assert(p.forbids_cp_dma && p.route != BlitRouteKind::CpDmaLinearCopy);

    /* Multi-subresource same-texture overlap guard (overflow-safe). */
    assert(gm_native_blit_subresource_ranges_overlap(0u, 1u, 3u, 0u, 0u, 4u));
    assert(gm_native_blit_subresource_ranges_overlap(2u, 0u, 3u, 1u, 2u, 2u));
    assert(!gm_native_blit_subresource_ranges_overlap(0u, 3u, 2u, 0u, 0u, 4u));
    assert(!gm_native_blit_subresource_ranges_overlap(0u, 1u, 3u, 0u, 2u, 2u));
    assert(!gm_native_blit_subresource_ranges_overlap(0u, 0u, 0u, 0u, 0u, 4u));
    assert(!gm_native_blit_subresource_ranges_overlap(0u, 0u, 4u, 0u, 0u, 0u));
    assert(gm_native_blit_subresource_ranges_overlap(UINT64_MAX - 1u, UINT64_MAX - 1u, 4u, 0u, 0u, 1u));

    std::printf("[PASS] test_subresource_oob_bpp_msaa_and_dcc_cross_layer_matrix\n");
}

static void test_fast_compute_blit_threshold_overlap_and_parallel_partition() {
    /* 1. 64 KiB threshold & GARNET_NATIVE_COMPUTE_BLIT=0 kill-switch. */
    assert(!gm_native_compute_blit_disabled_env_val(nullptr));
    assert(!gm_native_compute_blit_disabled_env_val(""));
    assert(!gm_native_compute_blit_disabled_env_val("1"));
    assert(!gm_native_compute_blit_disabled_env_val("true"));
    assert(gm_native_compute_blit_disabled_env_val("0"));
    assert(gm_native_compute_blit_disabled_env_val("false"));
    assert(gm_native_compute_blit_disabled_env_val("off"));
    assert(gm_native_compute_blit_disabled_env_val("no"));

    unsetenv("GARNET_NATIVE_COMPUTE_BLIT");
    assert(!gm_native_compute_blit_disabled_env());
    setenv("GARNET_NATIVE_COMPUTE_BLIT", "0", 1);
    assert(gm_native_compute_blit_disabled_env());
    unsetenv("GARNET_NATIVE_COMPUTE_BLIT");

    assert(!gm_native_compute_blit_preferred(0ull, false));
    assert(!gm_native_compute_blit_preferred(65535ull, false));
    assert(gm_native_compute_blit_preferred(65536ull, false));
    assert(gm_native_compute_blit_preferred(4ull * 1024ull * 1024ull, false));
    assert(!gm_native_compute_blit_preferred(65536ull, true));
    assert(!gm_native_compute_blit_preferred(4ull * 1024ull * 1024ull, true));

    /* 2. Self-overlap guard and unaligned >= 64 KiB eligibility. */
    const uint64_t kA = 0x0000000100000000ull;
    const uint64_t kB = 0x0000000101000000ull;
    const uint64_t k64K = 65536ull;
    assert(gm_native_blit_copy_self_overlaps(kA, kA, k64K));
    assert(gm_native_blit_copy_self_overlaps(kA, kA + 4096ull, k64K));   /* forward overlap */
    assert(gm_native_blit_copy_self_overlaps(kA + 4096ull, kA, k64K));   /* backward overlap */
    assert(!gm_native_blit_copy_self_overlaps(kA, kA + k64K, k64K));     /* adjacent */
    assert(!gm_native_blit_copy_self_overlaps(kA + k64K, kA, k64K));     /* adjacent */
    assert(!gm_native_blit_copy_self_overlaps(kA, kB, k64K));

    assert(gm_native_blit_copy_compute_eligible(kA, kB, k64K, false));
    assert(gm_native_blit_copy_compute_eligible(kA + 3ull, kB + 5ull, k64K + 7ull, false));
    assert(!gm_native_blit_copy_compute_eligible(kA, kB, k64K - 1ull, false));
    assert(!gm_native_blit_copy_compute_eligible(kA, kB, k64K, true));
    assert(!gm_native_blit_copy_compute_eligible(kA, kA + 1024ull, k64K, false));
    assert(!gm_native_blit_copy_compute_eligible(kA + 1024ull, kA, k64K, false));

    assert(gm_native_blit_fill_compute_eligible(kB, k64K, false));
    assert(gm_native_blit_fill_compute_eligible(kB + 1ull, k64K + 3ull, false));
    assert(!gm_native_blit_fill_compute_eligible(kB, k64K - 1ull, false));
    assert(!gm_native_blit_fill_compute_eligible(kB, k64K, true));
    assert(!gm_native_blit_fill_compute_eligible(0ull, k64K, false));

    /* 3. Overflow-safe 4-arg range overlap and parallel barrier partitioning. */
    assert(gm_native_blit_va_ranges_overlap(UINT64_MAX - 8ull, 16ull, 0x1000ull, 64ull));
    assert(!gm_native_blit_va_ranges_overlap(kA, 0ull, kA, k64K));

    /* Disjoint copies + fills + shared-source RAR copies all run in 1 concurrent group. */
    const gm_native_blit_op_span_t parallel_ops[4] = {
        {kA,        kB,              k64K, true},
        {kA,        kB + k64K,       k64K, true}, /* RAR on kA, disjoint dst */
        {0ull,      kB + 2u * k64K,  k64K, false},
        {kA + k64K, kB + 3u * k64K,  k64K, true},
    };
    bool barriers[4] = {true, true, true, true};
    assert(gm_native_blit_plan_parallel_barriers(parallel_ops, 4u, barriers) == 1u);
    assert(!barriers[0] && !barriers[1] && !barriers[2] && !barriers[3]);

    /* RAW (op2 reads op0.dst), followed by disjoint op3 -> 2 groups: {0,1}, {2,3}. */
    const gm_native_blit_op_span_t raw_ops[4] = {
        {kA,             kB,             k64K, true},
        {0ull,           kB + k64K,      k64K, false},
        {kB + 4096ull,   kB + 2u * k64K, k64K, true},  /* RAW with op0 */
        {0ull,           kB + 3u * k64K, k64K, false}, /* disjoint from op2 */
    };
    assert(gm_native_blit_plan_parallel_barriers(raw_ops, 4u, barriers) == 2u);
    assert(!barriers[0] && !barriers[1] && barriers[2] && !barriers[3]);

    /* WAW and WAR both force barriers. */
    const gm_native_blit_op_span_t waw_war_ops[3] = {
        {kA,   kB,             k64K, true},
        {0ull, kB + k64K - 1u, k64K, false}, /* WAW with op0 */
        {0ull, kA,             k64K, false}, /* disjoint from op1 (op0 already drained by barrier at 1) */
    };
    assert(gm_native_blit_plan_parallel_barriers(waw_war_ops, 3u, barriers) == 2u);
    assert(!barriers[0] && barriers[1] && !barriers[2]);

    const gm_native_blit_op_span_t war_ops[2] = {
        {kA,   kB, k64K, true},
        {0ull, kA, k64K, false}, /* WAR with op0 */
    };
    assert(gm_native_blit_plan_parallel_barriers(war_ops, 2u, barriers) == 2u);
    assert(!barriers[0] && barriers[1]);

    assert(gm_native_blit_plan_parallel_barriers(nullptr, 0u, barriers) == 0u);

    std::printf("[PASS] test_fast_compute_blit_threshold_overlap_and_parallel_partition\n");
}

int main() {
    test_fused_clear_and_split_edges();
    test_raw_view_tiled_2d_and_fallbacks();
    test_dcc_depth_iron_rule_never_cp_dma();
    test_plane4_abi_dispatch_and_emit();
    test_multi_sku_sdma_routing();
    test_buf_tex_blit_routing_and_dcc_depth();
    test_multimip_dcc_tex2d_compute_route_and_rejects();
    test_subresource_oob_bpp_msaa_and_dcc_cross_layer_matrix();
    test_fast_compute_blit_threshold_overlap_and_parallel_partition();
    std::printf("test_native_w1_blit_clear: ALL 9 TEST SUITES PASS\n");
    return 0;
}
