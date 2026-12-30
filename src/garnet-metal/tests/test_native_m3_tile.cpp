/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_tile.cpp - Host ASan+UBSan+LSan regression tests for GEO-004:
 * Decision 4 GARNET_NATIVE_TILE opt-in gate, imageblock layout & 64 KiB LDS
 * budget enforcement, dispatchThreadsPerTile bounds checks, stage-table pack,
 * and strict PM4 emission/validation.
 */
#include "native/gm_native_gfx_runner.h"
#include "native/gm_native_tile.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace gm::native;

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char *msg) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::fprintf(stderr, "[FAIL] %s\n", msg);
    }
}

void test_decision4_gate() {
    check(native_tile_enabled(nullptr) || std::getenv("GARNET_NATIVE_TILE") != nullptr,
          "default env unset enables tile");
    check(native_tile_enabled(""), "empty env enables tile");
    check(!native_tile_enabled("0"), "env=0 disables tile");
    check(native_tile_enabled("1"), "exact env=1 enables tile");
    check(native_tile_ready(false, nullptr) || std::getenv("GARNET_NATIVE_TILE") != nullptr,
          "non-WS default ready");
    check(native_tile_ready(false, "1"), "non-WS with env=1 ready");
    check(!native_tile_ready(false, "0"), "non-WS with env=0 disabled");
    check(native_tile_ready(true, nullptr), "WindowServer is ready by default");
    check(!native_tile_ready(true, "0"), "WindowServer honours =0");
}

void test_imageblock_and_dispatch_validation() {
    TileImageblockLayout layout{};
    std::string err;
    check(plan_tile_imageblock_layout(16u, 16u, 1u, 16u, 0u, layout, &err) == TileStatus::Ok,
          "16x16x1 16B/sample fits in 64 KiB LDS");
    check(layout.tile_imageblock_bytes == 4096u && layout.total_lds_bytes == 4096u,
          "16x16x1 imageblock byte calculation exact");

    check(plan_tile_imageblock_layout(12u, 12u, 1u, 16u, 0u, layout, &err) ==
              TileStatus::InvalidTileSize,
          "non-standard 12x12 tile size rejected");
    check(plan_tile_imageblock_layout(16u, 16u, 3u, 16u, 0u, layout, &err) ==
              TileStatus::InvalidSampleCount,
          "invalid sample count 3 rejected");
    check(plan_tile_imageblock_layout(32u, 32u, 4u, 32u, 0u, layout, &err) ==
              TileStatus::LdsBudgetExceeded,
          "32x32x4 32B/sample > 64 KiB LDS rejected fail-closed");

    check(plan_tile_imageblock_layout(32u, 16u, 1u, 16u, 1024u, layout, &err) == TileStatus::Ok,
          "32x16x1 16B/sample + 1 KiB TG mem accepted");
    check(validate_tile_dispatch_threads(layout, 32u, 16u, 1u, &err) == TileStatus::Ok,
          "exact 32x16x1 dispatchThreadsPerTile accepted");
    check(validate_tile_dispatch_threads(layout, 0u, 16u, 1u, &err) ==
              TileStatus::ThreadgroupOutOfBounds,
          "zero width dispatchThreadsPerTile rejected");
    check(validate_tile_dispatch_threads(layout, 33u, 16u, 1u, &err) ==
              TileStatus::ThreadgroupOutOfBounds,
          "width > tile_width rejected");
    check(validate_tile_dispatch_threads(layout, 16u, 16u, 2u, &err) ==
              TileStatus::ThreadgroupOutOfBounds,
          "depth > 1 rejected");

    uint8_t stage[GM_NATIVE_STAGE_TABLE_TOTAL_BYTES] = {};
    check(pack_tile_stage_table_imageblock(stage, layout, &err) == TileStatus::Ok,
          "pack_tile_stage_table_imageblock succeeded");
}

void test_tile_pm4_plan_emit_validate() {
    gm_native_gpu_profile_t prof{};
    check(gm_native_gpu_profile_from_geometry(&prof, 0x0C0000u, 2u, 32u),
          "gm_native_gpu_profile_from_geometry OK");
    TilePipelineDescriptor desc{};
    desc.tile_width = 16u;
    desc.tile_height = 16u;
    desc.raster_sample_count = 1u;
    desc.imageblock_bytes_per_sample = 16u;
    desc.code_va = 0x80000100ull;
    desc.wave_size = 32u;

    TilePipelinePlan plan{};
    std::string err;
    check(plan_tile_pipeline(&prof, desc, plan, &err) == TileStatus::Ok, "plan_tile_pipeline OK");

    uint32_t ib_buf[256] = {};
    gm_native_compute_ib_t ib{};
    gm_native_ib_init(&ib, ib_buf, 256u);
    gm_native_hazard_tracker_t hazard{};
    gm_native_hazard_init(&hazard, true);
    gm_native_compute_encoder_t enc{};
    check(gm_native_encoder_init(&enc, &ib, &hazard), "gm_native_encoder_init OK");
    TileDispatchRequest req{};
    req.fb_width = 64u;
    req.fb_height = 64u;
    req.fb_layers = 1u;
    req.threads_per_tile[0] = 16u;
    req.threads_per_tile[1] = 16u;
    req.threads_per_tile[2] = 1u;
    req.require_imageblock_barrier = true;

    TileDispatchResult res{};
    check(emit_tile_dispatch_pm4(&enc, plan, req, res, &err) == TileStatus::Ok,
          "emit_tile_dispatch_pm4 OK");
    check(res.tile_groups[0] == 4u && res.tile_groups[1] == 4u && res.tile_groups[2] == 1u,
          "64x64 / 16x16 = 4x4x1 tile groups");
    const TilePm4ValidationResult val = validate_tile_dispatch_pm4(ib_buf, ib.len_dw);
    check(val.valid && val.dispatch_direct_pkts == 1u,
          "emitted tile PM4 stream passes strict validator");

    req.partial_tg_requested = true;
    check(emit_tile_dispatch_pm4(&enc, plan, req, res, &err) == TileStatus::PartialTgForbidden,
          "PARTIAL_TG forbidden on tile dispatch");
}

void test_gfx_ib_tile_dispatch_and_shadow_reset() {
    gm_native_gpu_profile_t prof{};
    check(gm_native_gpu_profile_from_geometry(&prof, 0x0C0000u, 2u, 32u),
          "gfx tile profile init OK");
    TilePipelineDescriptor tdesc{};
    tdesc.tile_width = 16u;
    tdesc.tile_height = 16u;
    tdesc.raster_sample_count = 1u;
    tdesc.imageblock_bytes_per_sample = 16u;
    tdesc.code_va = 0x80000100ull;
    tdesc.wave_size = 32u;
    TilePipelinePlan tplan{};
    std::string err;
    check(plan_tile_pipeline(&prof, tdesc, tplan, &err) == TileStatus::Ok,
          "gfx tile plan OK");

    gm_native_gfx_pipeline_state_t pso{};
    pso.gs_code_va = 0x40000100ull;
    pso.ps_code_va = 0x40000200ull;
    pso.gs_wave32 = true;
    pso.ps_wave32 = true;
    pso.spi_shader_pos_format = 4u;
    pso.spi_shader_col_format = 0x9u;
    pso.spi_ps_input_ena = 0x2u;
    pso.spi_ps_input_addr = 0x2u;
    pso.ge_cntl = 128u | (256u << 9u);
    pso.ge_ngg_subgrp_cntl = 1u;
    pso.ge_max_output_per_subgroup = 256u;

    NativeGfxRenderPassSpec spec{};
    spec.emit_preamble = false;
    spec.emit_host_end_barrier = false;
    spec.screen_scissor = {0u, 0u, 64u, 64u};
    spec.initial_viewport = {0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f, true};
    spec.initial_scissor = {0u, 0u, 64u, 64u};
    spec.initial_raster = gm_native_gfx_default_metal_raster_state();
    spec.initial_pipeline = pso;

    NativeGfxDrawCall d0{};
    d0.kind = NativeGfxDrawKind::Auto;
    d0.prim_type = GM_NATIVE_PRIM_TRILIST;
    d0.vertex_count = 3u;
    d0.instance_count = 1u;
    spec.draws.push_back(d0);

    NativeGfxDrawCall dt{};
    dt.kind = NativeGfxDrawKind::TileDispatch;
    dt.has_tile_dispatch = true;
    dt.special().tile_plan = tplan;
    dt.special().tile_req.fb_width = 64u;
    dt.special().tile_req.fb_height = 64u;
    dt.special().tile_req.fb_layers = 1u;
    dt.special().tile_req.threads_per_tile[0] = 16u;
    dt.special().tile_req.threads_per_tile[1] = 16u;
    dt.special().tile_req.threads_per_tile[2] = 1u;
    dt.special().tile_req.num_user_sgprs = 2u;
    dt.special().tile_req.user_data[0] = 0x00001000u;
    dt.special().tile_req.user_data[1] = 0x00000004u;
    dt.special().tile_req.require_imageblock_barrier = true;
    spec.draws.push_back(dt);

    NativeGfxDrawCall d1 = d0;
    d1.has_pipeline = true;
    d1.pipeline = pso;
    spec.draws.push_back(d1);

    std::vector<uint32_t> buf(4096u, 0u);
    gm_native_gfx_ib_chain_t chain{};
    gm_native_gfx_ib_chain_init(&chain, 64u);
    check(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x20000000ull, 4096u),
          "IB chunk added for tile pass");
    NativeGfxSubmitResult res{};
    check(encode_gfx_render_pass(spec, nullptr, chain, res),
          "encode_gfx_render_pass succeeds with TileDispatch between draws");

    const uint32_t len = chain.chunks[0].len_dw;
    int idx_cb_flush = -1;
    int idx_dispatch = -1;
    int idx_cs_flush = -1;
    int first_auto = -1;
    int second_auto = -1;
    int first_gs_pgm = -1;
    int second_gs_pgm_after_tile = -1;
    uint32_t i = 0u;
    while (i < len) {
        const uint32_t hdr = buf[i];
        const uint32_t type = (hdr >> 30u) & 3u;
        if (type != 3u) {
            ++i;
            continue;
        }
        const uint32_t op = (hdr >> 8u) & 0xFFu;
        const uint32_t cnt = ((hdr >> 16u) & 0x3FFFu) + 1u;
        if (i + 1u + cnt > len) break;
        if (op == GM_NATIVE_PM4_OP_EVENT_WRITE && cnt >= 1u) {
            const uint32_t ev = buf[i + 1u] & 0x3Fu;
            if (ev == GM_NATIVE_EVENT_CACHE_FLUSH_AND_INV && idx_cb_flush < 0)
                idx_cb_flush = static_cast<int>(i);
            if (ev == GM_NATIVE_EVENT_CS_PARTIAL_FLUSH && idx_dispatch >= 0 && idx_cs_flush < 0)
                idx_cs_flush = static_cast<int>(i);
        } else if (op == GM_NATIVE_PM4_OP_DISPATCH_DIRECT) {
            idx_dispatch = static_cast<int>(i);
        } else if (op == GM_NATIVE_PM4_OP_DRAW_INDEX_AUTO) {
            if (first_auto < 0) first_auto = static_cast<int>(i);
            else second_auto = static_cast<int>(i);
        } else if (op == GM_NATIVE_PM4_OP_SET_SH_REG && cnt >= 2u) {
            const uint32_t base_off = buf[i + 1u] & 0xFFFFu;
            for (uint32_t k = 1u; k < cnt; ++k) {
                const uint32_t reg_addr = GM_NATIVE_GFX12_SH_REG_BASE + ((base_off + (k - 1u)) << 2);
                if (reg_addr == GM_NATIVE_R_00B224_SPI_SHADER_PGM_LO_ES) {
                    if (first_gs_pgm < 0) first_gs_pgm = static_cast<int>(i);
                    else if (idx_dispatch >= 0 && second_gs_pgm_after_tile < 0)
                        second_gs_pgm_after_tile = static_cast<int>(i);
                }
            }
        } else if (op == GM_NATIVE_PM4_OP_SET_SH_REG_PAIRS && cnt >= 2u) {
            for (uint32_t p = 0u; p + 1u < cnt; p += 2u) {
                const uint32_t reg_addr = GM_NATIVE_GFX12_SH_REG_BASE + ((buf[i + 1u + p] & 0xFFFFu) << 2);
                if (reg_addr == GM_NATIVE_R_00B224_SPI_SHADER_PGM_LO_ES) {
                    if (first_gs_pgm < 0) first_gs_pgm = static_cast<int>(i);
                    else if (idx_dispatch >= 0 && second_gs_pgm_after_tile < 0)
                        second_gs_pgm_after_tile = static_cast<int>(i);
                }
            }
        }
        i += 1u + cnt;
    }
    check(first_auto >= 0 && idx_cb_flush > first_auto,
          "CB_CACHE_FLUSH_AND_INV emitted after first draw and before TileDispatch");
    check(idx_dispatch > idx_cb_flush,
          "DISPATCH_DIRECT emitted after pre-tile CB flush");
    check(idx_cs_flush > idx_dispatch,
          "CS_PARTIAL_FLUSH emitted after TileDispatch");
    check(second_auto > idx_cs_flush,
          "subsequent draw emitted after post-tile CS flush");
    check(second_gs_pgm_after_tile > idx_dispatch,
          "shadow reset forces subsequent draw to re-emit GS PGM address");

    /* Fail-closed checks: invalid/unaligned/non-canonical code VA */
    auto check_bad = [&](const NativeGfxDrawCall &bad_tile, const char *label) {
        NativeGfxRenderPassSpec bspec = spec;
        bspec.draws = {bad_tile};
        std::vector<uint32_t> bbuf(1024u, 0u);
        gm_native_gfx_ib_chain_t bchain{};
        gm_native_gfx_ib_chain_init(&bchain, 16u);
        gm_native_gfx_ib_chain_add_chunk(&bchain, bbuf.data(), 0x20000000ull, 1024u);
        NativeGfxSubmitResult bres{};
        check(!encode_gfx_render_pass(bspec, nullptr, bchain, bres), label);
    };
    NativeGfxDrawCall bad = dt;
    bad.special().tile_plan.valid = false;
    check_bad(bad, "TileDispatch with invalid TilePipelinePlan fails closed");
    bad = dt;
    bad.special().tile_plan.code_va = 0x80000104ull;
    check_bad(bad, "TileDispatch with unaligned code_va fails closed");
    bad = dt;
    bad.special().tile_plan.code_va = 0x00FF000080000100ull;
    check_bad(bad, "TileDispatch with non-canonical code_va fails closed");
    bad = dt;
    bad.special().tile_req.partial_tg_requested = true;
    check_bad(bad, "TileDispatch with partial_tg_requested fails closed");

    /* Compute-on-GFX scratch setup & fail-closed checks */
    TilePipelineDescriptor sdesc = tdesc;
    sdesc.scratch_bytes_per_wave = 1024u;
    TilePipelinePlan splan{};
    check(plan_tile_pipeline(&prof, sdesc, splan, &err) == TileStatus::Ok &&
              splan.scratch_bytes_per_wave == 1024u,
          "tile plan carries scratch_bytes_per_wave");
    NativeGfxDrawCall sdt = dt;
    sdt.special().tile_plan = splan;
    {
        NativeGfxRenderPassSpec sspec = spec;
        sspec.draws = {sdt};
        std::vector<uint32_t> sbuf(1024u, 0u);
        gm_native_gfx_ib_chain_t schain{};
        gm_native_gfx_ib_chain_init(&schain, 16u);
        gm_native_gfx_ib_chain_add_chunk(&schain, sbuf.data(), 0x20000000ull, 1024u);
        NativeGfxSubmitResult sres{};
        check(!encode_gfx_render_pass(sspec, nullptr, schain, sres, 0ull, nullptr, 0ull, nullptr, 0ull, 0u),
              "spilling TileDispatch without scratch VA/tmpring fails closed");

        gm_native_gfx_ib_chain_t schain2{};
        gm_native_gfx_ib_chain_init(&schain2, 16u);
        std::vector<uint32_t> sbuf2(1024u, 0u);
        gm_native_gfx_ib_chain_add_chunk(&schain2, sbuf2.data(), 0x20000000ull, 1024u);
        uint32_t tmpring = 0u;
        uint64_t total_sc = 0ull;
        const uint32_t aligned_bpw = gm_native_align_scratch_bytes_per_wave(&prof, 1024u);
        check(gm_native_derive_scratch_tmpring_size(&prof, prof.max_scratch_waves, aligned_bpw,
                                                    &tmpring, &total_sc) && tmpring != 0u,
              "derived tile scratch tmpring non-zero");
        NativeGfxSubmitResult sres2{};
        check(encode_gfx_render_pass(sspec, nullptr, schain2, sres2, 0ull, nullptr, 0ull, nullptr,
                                     0x70000000ull, tmpring),
              "spilling TileDispatch with valid scratch VA/tmpring succeeds");
        bool saw_sbase = false;
        bool saw_tmpring = false;
        uint32_t si = 0u;
        const uint32_t slen = schain2.chunks[0].len_dw;
        while (si < slen) {
            const uint32_t hdr = sbuf2[si];
            if (((hdr >> 30u) & 3u) != 3u) { ++si; continue; }
            const uint32_t op = (hdr >> 8u) & 0xFFu;
            const uint32_t cnt = ((hdr >> 16u) & 0x3FFFu) + 1u;
            if (si + 1u + cnt > slen) break;
            if (op == GM_NATIVE_PM4_OP_SET_SH_REG && cnt >= 2u) {
                const uint32_t base_off = sbuf2[si + 1u] & 0xFFFFu;
                for (uint32_t k = 1u; k < cnt; ++k) {
                    const uint32_t addr = GM_NATIVE_GFX12_SH_REG_BASE + ((base_off + (k - 1u)) << 2);
                    if (addr == GM_NATIVE_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO) saw_sbase = true;
                    if (addr == GM_NATIVE_R_00B860_COMPUTE_TMPRING_SIZE) saw_tmpring = true;
                }
            }
            si += 1u + cnt;
        }
        check(saw_sbase && saw_tmpring,
              "spilling TileDispatch emits COMPUTE_DISPATCH_SCRATCH_BASE and COMPUTE_TMPRING_SIZE");
    }

    /* IB chunk-tail protection: near-full chunk 0 chains to chunk 1 without clobbering 4-DW tail */
    {
        NativeGfxRenderPassSpec mspec = spec;
        mspec.draws = {dt};
        std::vector<uint32_t> c0(160u, 0u);
        std::vector<uint32_t> c1(512u, 0u);
        gm_native_gfx_ib_chain_t mchain{};
        gm_native_gfx_ib_chain_init(&mchain, 16u);
        check(gm_native_gfx_ib_chain_add_chunk(&mchain, c0.data(), 0x21000000ull, 160u) &&
                  gm_native_gfx_ib_chain_add_chunk(&mchain, c1.data(), 0x21001000ull, 512u),
              "two IB chunks attached for tile split test");
        c0[100u] = 0u;
        mchain.chunks[0].len_dw = 100u; /* Only 56 usable dwords left (< kMaxTileDispatchDwords=128) */
        NativeGfxSubmitResult mres{};
        check(encode_gfx_render_pass(mspec, nullptr, mchain, mres),
              "TileDispatch chains cleanly to second IB chunk instead of clobbering tail");
        check(mchain.chunks[0].chained_to_next && mchain.active_chunk == 1u,
              "chunk 0 chained to chunk 1 cleanly");
    }
}

} // namespace

int main() {
    test_decision4_gate();
    test_imageblock_and_dispatch_validation();
    test_tile_pm4_plan_emit_validate();
    test_gfx_ib_tile_dispatch_and_shadow_reset();
    std::printf("test_native_m3_tile: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
