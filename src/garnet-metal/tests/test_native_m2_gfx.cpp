/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Host ASan+UBSan unit tests for Garnet's pure-native GFX12 3D graphics PM4
 * state machine, runtime SKU-derived GE Attribute/Pos/Prim rings, dirty-state
 * shadow elision, chained INDIRECT_BUFFER splitting, GFX12 HiZ/VRS workarounds,
 * Metal graphics semantics registers, and IB register-state oracle verification.
 */
#include "native/gm_native_gfx_pure.h"
#include "native/gm_native_gfx_runner.h"
#include "native/gm_native_gfx_state.h"
#include "native/gm_native_render_arena.h"
#include "native/gm_native_vft_pure.h"
#include "rdna4_emu_types.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace {

static int g_tests_run = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            return 1;                                                                    \
        }                                                                                \
    } while (0)

static gm_native_gfx_pipeline_state_t make_basic_pipeline(bool exports_vrs) {
    gm_native_gfx_pipeline_state_t p = {};
    p.gs_code_va = 0x0000000100100000ull;
    p.gs_rsrc1 = 0x002C0041u;
    p.gs_rsrc2 = 0x0000008Cu;
    p.gs_rsrc3 = 0xFFFFFFFFu;
    p.gs_rsrc4 = 0x00000000u;
    p.gs_wave32 = true;

    p.ps_code_va = 0x0000000100110000ull;
    p.ps_rsrc1 = 0x002C0040u;
    p.ps_rsrc2 = 0x00000084u;
    p.ps_rsrc3 = 0xFFFFFFFFu;
    p.ps_rsrc4 = 0x00000000u;
    p.ps_wave32 = true;

    p.spi_shader_pos_format = 4u;
    p.spi_shader_z_format = 0u;
    p.spi_shader_col_format = 0x04u;
    p.spi_ps_input_ena = 0x0002u;
    p.spi_ps_input_addr = 0x0002u;
    p.spi_ps_in_control = 0x0002u;
    p.spi_ps_input_cntl[0] = 0x00000000u;
    p.num_ps_inputs = 1u;
    p.ge_cntl = 128u | (256u << 9);
    p.ge_ngg_subgrp_cntl = 1u;
    p.ge_max_output_per_subgroup = 256u;
    p.has_vrs_export = exports_vrs;
    return p;
}

/* 1. Verify runtime SKU-derived GE Attribute/Pos/Prim rings and preamble across all 6 RDNA 4 SKUs. */
static int test_all_six_rdna4_skus_ge_rings_and_preamble() {
    ++g_tests_run;
    CHECK(RDNA4_SKU_COUNT == 6);

    std::vector<uint32_t> ib_buf(4096u, 0u);

    for (int i = 0; i < RDNA4_SKU_COUNT; ++i) {
        const rdna4_sku_profile_t *sku = rdna4_get_sku_profile(static_cast<rdna4_sku_id_t>(i));
        CHECK(sku != nullptr);

        const uint32_t gc_ver =
            (static_cast<uint32_t>(sku->gc_major) << 16) |
            (static_cast<uint32_t>(sku->gc_minor) << 8) |
            static_cast<uint32_t>(sku->gc_rev);

        gm_native_gpu_profile_t prof = {};
        CHECK(gm_native_gpu_profile_from_geometry(&prof, gc_ver, sku->num_se, sku->num_cu_total));
        CHECK(prof.is_gfx12);

        gm_native_gfx12_ge_ring_layout_t rings = {};
        CHECK(gm_native_gfx_derive_ge_rings(&prof, &rings));
        CHECK(rings.valid);
        CHECK(rings.num_se == sku->num_se);
        CHECK(rings.max_se == sku->num_se);
        CHECK((rings.attribute_ring_size_per_se % 65536u) == 0u);
        CHECK((rings.attribute_ring_size_per_se % 32u) == 0u);
        CHECK(rings.attribute_ring_total_bytes == rings.attribute_ring_size_per_se * rings.max_se);
        CHECK(rings.attribute_ring_total_bytes <= GM_NATIVE_GFX12_ATTR_RING_MAX_TOTAL_BYTES);
        CHECK((rings.pos_ring_size_per_se % 32u) == 0u);
        CHECK((rings.prim_ring_size_per_se % 32u) == 0u);
        CHECK((rings.pos_ring_offset % 65536u) == 0u);
        CHECK((rings.prim_ring_offset % 65536u) == 0u);
        CHECK(rings.total_ring_bytes ==
              rings.attribute_ring_total_bytes + rings.pos_ring_total_bytes + rings.prim_ring_total_bytes);

        if (sku->is_navi48) {
            CHECK(rings.max_se == 4u);
            CHECK(rings.attribute_ring_total_bytes == 4u * 1408u * 1024u);
        } else {
            CHECK(rings.max_se == 2u);
            CHECK(rings.attribute_ring_total_bytes == 2u * 1408u * 1024u);
        }

        /* Emit preamble + GFX scratch ring and verify every register with the IB oracle. */
        gm_native_gfx_ib_chain_t chain;
        gm_native_gfx_ib_chain_init(&chain, 512u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, ib_buf.data(), 0x0000000110000000ull,
                                               static_cast<uint32_t>(ib_buf.size())));

        gm_native_gfx12_preamble_config_t pre = {};
        pre.gpu_profile = prof;
        pre.attr_ring_va = 0x0000000200000000ull;
        pre.address32_hi = 0x00000002u;
        pre.border_color_va = 0x0000000204000000ull;
        pre.gfx_scratch_va = 0x0000000205000000ull;
        pre.gfx_scratch_bpw = 4096u;
        pre.max_render_backends = sku->num_se * 4u;
        pre.allow_big_page = true;
        pre.wa = gm_native_gfx12_default_wa_config(2680u);

        gm_native_gfx12_ge_ring_layout_t out_rings = {};
        CHECK(gm_native_gfx_emit_preamble(&chain, &pre, &out_rings));
        CHECK(out_rings.total_ring_bytes == rings.total_ring_bytes);
        CHECK(gm_native_gfx_ib_chain_finalize(&chain, false));

        gm_native_gfx_ib_oracle_t oracle;
        CHECK(gm_native_oracle_parse_chain(&oracle, &chain));
        CHECK(oracle.out_of_range_regs == 0u);
        CHECK(oracle.malformed_packets == 0u);

        uint32_t reg_val = 0u;
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_031118_SPI_ATTRIBUTE_RING_BASE, &reg_val));
        CHECK(reg_val == static_cast<uint32_t>(pre.attr_ring_va >> 16));

        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_03111C_SPI_ATTRIBUTE_RING_SIZE, &reg_val));
        CHECK((reg_val & 0xFFu) == ((rings.attribute_ring_size_per_se >> 16) - 1u));
        CHECK(((reg_val >> 16) & 1u) == 1u); /* BIG_PAGE */
        CHECK(((reg_val >> 17) & 3u) == 1u); /* L1_POLICY = 1 */

        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_0309A0_GE_POS_RING_BASE, &reg_val));
        CHECK(reg_val == static_cast<uint32_t>((pre.attr_ring_va + rings.pos_ring_offset) >> 16));

        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_0309A8_GE_PRIM_RING_BASE, &reg_val));
        CHECK(reg_val == static_cast<uint32_t>((pre.attr_ring_va + rings.prim_ring_offset) >> 16));

        uint32_t expected_tmpring = 0u;
        uint64_t expected_scratch_bytes = 0ull;
        CHECK(gm_native_derive_scratch_tmpring_size(&prof, prof.max_scratch_waves,
                                                    pre.gfx_scratch_bpw,
                                                    &expected_tmpring,
                                                    &expected_scratch_bytes));
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_0286E8_SPI_TMPRING_SIZE, &reg_val));
        CHECK(reg_val == expected_tmpring);

        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_0286EC_SPI_GFX_SCRATCH_BASE_LO, &reg_val));
        CHECK(reg_val == static_cast<uint32_t>((pre.gfx_scratch_va >> 8) & 0xFFFFFFFFu));

        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_0286F0_SPI_GFX_SCRATCH_BASE_HI, &reg_val));
        CHECK(reg_val == static_cast<uint32_t>((pre.gfx_scratch_va >> 40) & 0xFFu));

        /* Verify exact GFX12 preamble bitfields against Mesa gfx12.json. */
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_00B0C0_SPI_SHADER_REQ_CTRL_PS, &reg_val));
        CHECK(reg_val == 0x7u);
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_0286E4_SPI_BARYC_SSAA_CNTL, &reg_val));
        CHECK(reg_val == (1u << 2));
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028830_PA_SU_SMALL_PRIM_FILTER, &reg_val));
        CHECK(reg_val == 0x41u);
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028840_PA_STEREO_CNTL, &reg_val));
        CHECK(reg_val == 2u);
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028BBC_PA_SC_HISZ_CONTROL, &reg_val));
        CHECK(reg_val == 2u);
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028C44_PA_SC_BINNER_CNTL_0, &reg_val));
        CHECK(reg_val == GM_NATIVE_PA_SC_BINNER_CNTL_0_DISABLED);
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028C48_PA_SC_BINNER_CNTL_1, &reg_val));
        CHECK(reg_val == (254u | (511u << 16)));
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028C4C_PA_SC_BINNER_CNTL_2, &reg_val));
        CHECK(reg_val == (1u << 23));
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_031128_SPI_GRP_LAUNCH_GUARANTEE_EN, &reg_val));
        CHECK(reg_val == ((1u << 0) | (1u << 2) | (1u << 3) | (2u << 5) | (2u << 8) | (1u << 11) | (1u << 15)));
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_03112C_SPI_GRP_LAUNCH_GUARANTEE_CT, &reg_val));
        CHECK(reg_val == ((3u << 0) | (4u << 3) | (4u << 6) | (4u << 10) | (8u << 19)));

        /* Verify GFX12 MES-UMQ preamble emits PWS RELEASE_MEM first (no CONTEXT_CONTROL
         * or PKT3_CLEAR_STATE), initializes PA_SC_CLIPRECT_RULE=0xFFFF + guardband + VRS,
         * and PIXEL_PIPE_STAT_CONTROL matches Mesa sid.h shifts. */
        CHECK(ib_buf[0] == gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_RELEASE_MEM, 6u));
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_02820C_PA_SC_CLIPRECT_RULE, &reg_val));
        CHECK(reg_val == 0x0000FFFFu);
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028848_PA_CL_VRS_CNTL, &reg_val));
        CHECK(reg_val == 0x00008000u);
        bool found_pipe_stat = false;
        const uint64_t exp_rb_mask = (1ull << pre.max_render_backends) - 1ull;
        for (uint32_t dw_i = 0u; dw_i + 3u < chain.chunks[0].len_dw; ++dw_i) {
            if (ib_buf[dw_i] == gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_EVENT_WRITE, 2u) &&
                ib_buf[dw_i + 1u] == GM_NATIVE_EVENT_WORD(GM_NATIVE_EVENT_PIXEL_PIPE_STAT_CONTROL, 1u)) {
                CHECK(ib_buf[dw_i + 2u] == ((2u << 9) | (static_cast<uint32_t>(exp_rb_mask & 0x1FFFFFu) << 11)));
                CHECK(ib_buf[dw_i + 3u] == static_cast<uint32_t>(exp_rb_mask >> 21));
                found_pipe_stat = true;
                break;
            }
        }
        CHECK(found_pipe_stat);

        /* Verify GFX12 CB_COLOR0_INFO leaves LINEAR_GENERAL=0 and sets SIMPLE_FLOAT=1. */
        uint32_t linear_cb_info = 0u;
        CHECK(gm_native_gfx_encode_cb_color_info(GM_NATIVE_FMT_RGBA8_UNORM, true, &linear_cb_info));
        CHECK((linear_cb_info & GM_NATIVE_CB_INFO_LINEAR_GENERAL) == 0u);
        CHECK((linear_cb_info & GM_NATIVE_CB_INFO_SIMPLE_FLOAT) != 0u);

        /* Reject mismatched address32_hi fail-closed. */
        pre.address32_hi = 0x00000003u;
        gm_native_gfx_ib_chain_init(&chain, 512u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, ib_buf.data(), 0x0000000110000000ull,
                                               static_cast<uint32_t>(ib_buf.size())));
        CHECK(!gm_native_gfx_emit_preamble(&chain, &pre, nullptr));
    }
    return 0;
}

/* 2. Dirty-state shadow elision + chained INDIRECT_BUFFER TDR draw-cap splitting (1000 draws). */
static int test_dirty_state_elision_and_chained_ib_splitting() {
    ++g_tests_run;

    const uint32_t kDraws = 1000u;
    const uint32_t kMaxDrawsPerIb = 256u; /* 1000 / 256 => 4 chunks (3 chain hops) */

    std::vector<std::vector<uint32_t>> chunks(6u, std::vector<uint32_t>(4096u, 0u));
    gm_native_gfx_ib_chain_t chain;
    gm_native_gfx_ib_chain_init(&chain, kMaxDrawsPerIb);
    for (size_t i = 0; i < chunks.size(); ++i) {
        CHECK(gm_native_gfx_ib_chain_add_chunk(
            &chain, chunks[i].data(),
            0x0000000120000000ull + static_cast<uint64_t>(i) * 0x10000ull,
            static_cast<uint32_t>(chunks[i].size())));
    }

    gm_native_gfx_encoder_t enc;
    gm_native_gfx_encoder_init(&enc, &chain, nullptr, nullptr);

    const gm_native_gfx_viewport_t vp = {0.0f, 0.0f, 1920.0f, 1080.0f, 0.0f, 1.0f, true};
    const gm_native_gfx_scissor_t sc = {10u, 20u, 800u, 600u};
    const gm_native_gfx_raster_state_t rs = gm_native_gfx_default_metal_raster_state();
    const gm_native_gfx_pipeline_state_t pso = make_basic_pipeline(false);
    const uint32_t gs_user[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};

    for (uint32_t d = 0u; d < kDraws; ++d) {
        CHECK(gm_native_gfx_encoder_set_viewport(&enc, 0u, &vp));
        CHECK(gm_native_gfx_encoder_set_scissor(&enc, 0u, &sc));
        CHECK(gm_native_gfx_encoder_set_raster_state(&enc, &rs));
        CHECK(gm_native_gfx_encoder_set_pipeline(&enc, &pso));
        CHECK(gm_native_gfx_encoder_set_user_data_gs(&enc, 0u, gs_user, 4u));
        CHECK(gm_native_gfx_encoder_draw_auto(&enc, GM_NATIVE_PRIM_TRILIST, 3u, 1u, 0u, 0u, nullptr));
    }

    CHECK(gm_native_gfx_ib_chain_finalize(&chain, true));
    CHECK(chain.total_draws_emitted == kDraws);
    CHECK(chain.ib_splits == 3u);
    CHECK(chain.active_chunk == 3u);

    /* Verify massive dirty-state elision across Context, SH, Uconfig, PrimType, NumInstances. */
    CHECK(enc.ctx_reg_elisions > 20000u);
    CHECK(enc.sh_reg_elisions > 10000u);
    CHECK(enc.ucfg_reg_elisions > 2500u);
    CHECK(enc.prim_type_elisions == kDraws - 1u);
    CHECK(enc.num_instances_elisions == kDraws - 1u);

    /* Walk entire 4-chunk IB chain with the oracle: 0 redundant reg writes, exact chain links! */
    gm_native_gfx_ib_oracle_t oracle;
    CHECK(gm_native_oracle_parse_chain(&oracle, &chain));
    CHECK(oracle.chunks_walked == 4u);
    CHECK(oracle.indirect_chain_pkts == 3u);
    CHECK(oracle.draw_auto_count == kDraws);
    CHECK(oracle.redundant_reg_writes == 0u);
    CHECK(oracle.out_of_range_regs == 0u);
    CHECK(oracle.malformed_packets == 0u);
    CHECK(oracle.acquire_host_pkts == 1u);

    /* Also test dword-capacity-triggered splitting with tiny 48-dw chunks. */
    std::vector<std::vector<uint32_t>> tiny(12u, std::vector<uint32_t>(48u, 0u));
    gm_native_gfx_ib_chain_t tiny_chain;
    gm_native_gfx_ib_chain_init(&tiny_chain, 0u); /* No draw cap; force dword capacity split */
    for (size_t i = 0; i < tiny.size(); ++i) {
        CHECK(gm_native_gfx_ib_chain_add_chunk(
            &tiny_chain, tiny[i].data(),
            0x0000000130000000ull + static_cast<uint64_t>(i) * 0x1000ull,
            static_cast<uint32_t>(tiny[i].size())));
    }
    gm_native_gfx_encoder_t tenc;
    gm_native_gfx_encoder_init(&tenc, &tiny_chain, nullptr, nullptr);
    for (uint32_t d = 0u; d < 60u; ++d) {
        CHECK(gm_native_gfx_encoder_draw_auto(&tenc, GM_NATIVE_PRIM_TRILIST, 3u, 1u, d, 0u, nullptr));
    }
    CHECK(gm_native_gfx_ib_chain_finalize(&tiny_chain, false));
    CHECK(tiny_chain.ib_splits >= 4u);

    gm_native_gfx_ib_oracle_t tiny_oracle;
    CHECK(gm_native_oracle_parse_chain(&tiny_oracle, &tiny_chain));
    CHECK(tiny_oracle.draw_auto_count == 60u);
    CHECK(tiny_oracle.indirect_chain_pkts == tiny_chain.ib_splits);
    return 0;
}

static int test_draw_shadow_invalidation() {
    ++g_tests_run;
    uint32_t buf[512] = {};
    gm_native_gfx_ib_chain_t chain;
    gm_native_gfx_ib_chain_init(&chain, 0u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf, 0x0000000124000000ull, 512u));
    gm_native_gfx_encoder_t enc;
    gm_native_gfx_encoder_init(&enc, &chain, nullptr, nullptr);

    CHECK(gm_native_gfx_encoder_draw_indexed(&enc, GM_NATIVE_PRIM_TRILIST,
                                             GM_NATIVE_INDEX_TYPE_U16,
                                             0x0000000125000000ull, 3u, 3u, 1u,
                                             0, 0u, nullptr));
    CHECK(gm_native_gfx_encoder_draw_auto(&enc, GM_NATIVE_PRIM_TRILIST,
                                          3u, 1u, 0u, 0u, nullptr));
    CHECK(gm_native_gfx_encoder_draw_indexed(&enc, GM_NATIVE_PRIM_TRILIST,
                                             GM_NATIVE_INDEX_TYPE_U16,
                                             0x0000000125000000ull, 3u, 3u, 1u,
                                             0, 0u, nullptr));
    CHECK(enc.index_type_elisions == 0u);

    const uint32_t gs_base = GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 4u;
    const uint32_t inst_base = gs_base + 4u;
    const uint32_t values[2] = {0x12345678u, 0x9ABCDEF0u};
    CHECK(gm_native_gfx_encoder_set_user_data_gs(&enc, 1u, values, 2u));
    const uint32_t writes_before = enc.sh_reg_writes;
    CHECK(gm_native_gfx_encoder_draw_indirect(&enc, GM_NATIVE_PRIM_TRILIST,
                                              0x0000000126000000ull, gs_base,
                                              inst_base, nullptr));
    CHECK(gm_native_gfx_encoder_set_user_data_gs(&enc, 1u, values, 2u));
    CHECK(enc.sh_reg_writes == writes_before + 2u);
    return 0;
}

static int test_cb_to_tc_pws_barrier_packets() {
    ++g_tests_run;
    uint32_t buf[64] = {};
    gm_native_gfx_ib_chain_t chain;
    gm_native_gfx_ib_chain_init(&chain, 0u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf, 0x0000000127000000ull, 64u));
    CHECK(gm_native_gfx_emit_barrier(&chain, GM_NATIVE_BARRIER_L0_COHERENT, true, false, false));
    CHECK(chain.chunks[0].len_dw == 16u);
    CHECK(((buf[0] >> 8u) & 0xFFu) == GM_NATIVE_PM4_OP_RELEASE_MEM);
    CHECK((buf[1] & 0x3Fu) == GM_NATIVE_EVENT_FLUSH_AND_INV_CB_DATA_TS);
    CHECK((buf[1] & GM_NATIVE_RELEASE_MEM_PWS_ENABLE) != 0u);
    CHECK(((buf[8] >> 8u) & 0xFFu) == GM_NATIVE_PM4_OP_ACQUIRE_MEM);
    CHECK((buf[9] & GM_NATIVE_ACQUIRE_PWS_ENA2) != 0u);
    CHECK((buf[9] & GM_NATIVE_ACQUIRE_PWS_STAGE_CP_ME) == GM_NATIVE_ACQUIRE_PWS_STAGE_CP_ME);
    CHECK(buf[15] == GM_NATIVE_GCR_CNTL_L0_COHERENT);
    return 0;
}

/* 3. Verify all Metal Graphics Semantics registers via IB oracle. */
static int test_metal_graphics_semantics_registers() {
    ++g_tests_run;

    std::vector<uint32_t> buf(2048u, 0u);
    gm_native_gfx_ib_chain_t chain;
    gm_native_gfx_ib_chain_init(&chain, 512u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000140000000ull,
                                           static_cast<uint32_t>(buf.size())));

    gm_native_gfx_encoder_t enc;
    gm_native_gfx_encoder_init(&enc, &chain, nullptr, nullptr);

    /* Viewport with Metal Y-flip and [0,1] depth range [0.1, 0.9] */
    const gm_native_gfx_viewport_t vp = {100.0f, 50.0f, 640.0f, 480.0f, 0.1f, 0.9f, true};
    CHECK(gm_native_gfx_encoder_set_viewport(&enc, 0u, &vp));

    auto metal = gm_native_gfx_default_metal_raster_state();
    auto check_metal_draw = [&](uint32_t face_cull, uint32_t vs_out, bool sprite, bool clamp) {
        CHECK(gm_native_gfx_encoder_set_raster_state(&enc, &metal));
        gm_native_gfx_ib_oracle_t state;
        CHECK(gm_native_oracle_parse_chain(&state, &chain));
        uint32_t reg = 0u;
        CHECK(gm_native_oracle_get_reg(&state, GM_NATIVE_R_02881C_PA_SU_SC_MODE_CNTL, &reg));
        CHECK((reg & 7u) == face_cull);
        CHECK(gm_native_oracle_get_reg(&state, GM_NATIVE_R_028810_PA_CL_CLIP_CNTL, &reg));
        CHECK(reg == (clamp ? 0x0D080000u : 0x01080000u));
        CHECK(enc.shadow.ctx_val[(GM_NATIVE_R_028064_DB_VIEWPORT_CONTROL - 0x00028000u) >> 2] ==
              (clamp ? 0u : 1u));
        CHECK(gm_native_oracle_check_metal_invariants(&state).depth_clamp_enabled == clamp);
        CHECK(gm_native_oracle_get_reg(&state, GM_NATIVE_R_028818_PA_CL_VS_OUT_CNTL, &reg));
        CHECK(reg == vs_out);
        CHECK(gm_native_oracle_get_reg(&state, GM_NATIVE_R_028644_SPI_INTERP_CONTROL_0, &reg));
        CHECK(reg == (sprite ? 0x86Bu : 1u));
        return 0;
    };
    CHECK(check_metal_draw(GM_NATIVE_PA_SU_SC_FACE_CW, 0u, false, false) == 0);
    metal.front_face = GM_NATIVE_WINDING_CCW;
    metal.cull_mode = GM_NATIVE_CULL_BACK;
    metal.depth_clip_mode = GM_NATIVE_DEPTH_CLAMP;
        metal.linked_vs_out_cntl = 0x01210000u; /* VS point size, misc vector and side bus. */
    metal.point_sprite_enable = true;
    CHECK(check_metal_draw(GM_NATIVE_PA_SU_SC_CULL_BACK, 0x01210000u, true, true) == 0);
    metal.front_face = GM_NATIVE_WINDING_CW;
    metal.depth_clip_mode = GM_NATIVE_DEPTH_CLIP;
    metal.linked_vs_out_cntl = 0x00400001u; /* One user clip plane. */
    metal.point_sprite_enable = false;
    CHECK(check_metal_draw(GM_NATIVE_PA_SU_SC_FACE_CW | GM_NATIVE_PA_SU_SC_CULL_BACK,
                           0x00400001u, false, false) == 0);
    metal.cull_mode = GM_NATIVE_CULL_FRONT;
    metal.linked_vs_out_cntl = 0u;
    CHECK(check_metal_draw(GM_NATIVE_PA_SU_SC_FACE_CW | GM_NATIVE_PA_SU_SC_CULL_FRONT,
                           0u, false, false) == 0);
    metal.vs_writes_point_size = true;
    CHECK(check_metal_draw(GM_NATIVE_PA_SU_SC_FACE_CW | GM_NATIVE_PA_SU_SC_CULL_FRONT,
                           0x01210000u, false, false) == 0);
    metal.vs_writes_point_size = false;

    /* Scissor 0 (non-empty inclusive BR = max-1) & Scissor 1 (empty => TL=(1,1) BR=(0,0)) */
    const gm_native_gfx_scissor_t sc0 = {16u, 32u, 128u, 64u};
    const gm_native_gfx_scissor_t sc_empty = {50u, 50u, 0u, 100u};
    CHECK(gm_native_gfx_encoder_set_scissor(&enc, 0u, &sc0));
    CHECK(gm_native_gfx_encoder_set_scissor(&enc, 1u, &sc_empty));

    /* Raster state: CCW + Y-flip + Cull Back + Provoking Last + Depth Clamp + ClipDist[0,5] + PointSprite */
    gm_native_gfx_raster_state_t rs = gm_native_gfx_default_metal_raster_state();
    rs.front_face = GM_NATIVE_WINDING_CCW;
    rs.cull_mode = GM_NATIVE_CULL_BACK;
    rs.depth_clip_mode = GM_NATIVE_DEPTH_CLAMP;
    rs.provoking_vertex = GM_NATIVE_PROVOKING_LAST;
    rs.y_flip = true;
    rs.clip_distance_mask = (1u << 0) | (1u << 5);
    rs.point_sprite_enable = true;
    rs.vs_writes_point_size = true;
    rs.point_size_px = 8.0f;
    rs.point_size_min_px = 1.0f;
    rs.point_size_max_px = 64.0f;
    rs.line_width_px = 2.0f;
    rs.line_diamond_exit = true;
    CHECK(gm_native_gfx_encoder_set_raster_state(&enc, &rs));
    CHECK(gm_native_gfx_ib_chain_finalize(&chain, false));

    gm_native_gfx_ib_oracle_t oracle;
    CHECK(gm_native_oracle_parse_chain(&oracle, &chain));

    const auto inv = gm_native_oracle_check_metal_invariants(&oracle);
    CHECK(inv.passed);
    CHECK(inv.has_dx_clip_space_def);
    CHECK(inv.has_vte_3d);
    CHECK(inv.provoking_vertex_last);
    CHECK(inv.depth_clamp_enabled);
    CHECK(inv.clip_dist_mask == ((1u << 0) | (1u << 5)));

    uint32_t v = 0u;
    /* Check viewport Y-flip: YSCALE = -240.0f, YOFFSET = 50 + 240 = 290.0f, ZSCALE = 0.8f */
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028444_PA_CL_VPORT_YSCALE, &v));
    CHECK(v == gm_native_f32_to_u32(-240.0f));
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028448_PA_CL_VPORT_YOFFSET, &v));
    CHECK(v == gm_native_f32_to_u32(290.0f));
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_02844C_PA_CL_VPORT_ZSCALE, &v));
    CHECK(v == gm_native_f32_to_u32(0.9f - 0.1f));

    /* Check GFX12 inclusive scissor bounds */
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028250_PA_SC_VPORT_SCISSOR_0_TL, &v));
    CHECK(v == (100u | (50u << 16))); /* the scissor (16,32,128,64) cut to the viewport at (100,50) */
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028254_PA_SC_VPORT_SCISSOR_0_BR, &v));
    CHECK(v == ((16u + 128u - 1u) | ((32u + 64u - 1u) << 16)));

    /* Empty scissor encoding on GFX12: TL=(1,1), BR=(0,0) */
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028250_PA_SC_VPORT_SCISSOR_0_TL + 8u, &v));
    CHECK(v == (1u | (1u << 16)));
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028254_PA_SC_VPORT_SCISSOR_0_BR + 8u, &v));
    CHECK(v == 0u);

    /* A viewport is rewritten whole: with only the scales written, following draws got lost. */
    {
        const gm_native_gfx_viewport_t inner = {200.0f, 100.0f, 440.0f, 380.0f, 0.1f, 0.9f, true};
        const uint32_t at = chain.chunks[0].len_dw;
        CHECK(gm_native_gfx_encoder_set_viewport(&enc, 0u, &inner));
        CHECK(buf[at] == gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_SET_CONTEXT_REG, 8u));
        const uint32_t end = chain.chunks[0].len_dw;
        CHECK(gm_native_gfx_encoder_set_viewport(&enc, 0u, &inner));
        CHECK(chain.chunks[0].len_dw == end);
        /* 16384 pixels leave a guard band of (32767 - 8192) / 8192. */
        const gm_native_gfx_viewport_t big = {0.0f, 0.0f, 16384.0f, 16384.0f, 0.0f, 1.0f, true};
        CHECK(gm_native_gfx_encoder_set_viewport(&enc, 0u, &big));
        const uint32_t gb = enc.shadow.ctx_val[gm_native_gfx12_ctx_reg_off(GM_NATIVE_R_02842C_PA_CL_GB_VERT_CLIP_ADJ)];
        CHECK(gb == gm_native_f32_to_u32((32767.0f - 8192.0f) / 8192.0f));
        /* A negative height mirrors the image over the same area and the same guard band. */
        const gm_native_gfx_viewport_t flipped = {0.0f, 16384.0f, 16384.0f, -16384.0f, 0.0f, 1.0f, true};
        CHECK(gm_native_gfx_encoder_set_viewport(&enc, 0u, &flipped));
        const uint32_t *ctx = enc.shadow.ctx_val;
        CHECK(ctx[gm_native_gfx12_ctx_reg_off(GM_NATIVE_R_02842C_PA_CL_GB_VERT_CLIP_ADJ)] == gb);
        CHECK(ctx[gm_native_gfx12_ctx_reg_off(GM_NATIVE_R_028444_PA_CL_VPORT_YSCALE)] == gm_native_f32_to_u32(8192.0f));
        CHECK(ctx[gm_native_gfx12_ctx_reg_off(GM_NATIVE_R_028250_PA_SC_VPORT_SCISSOR_0_TL)] == (16u | (32u << 16)));
    }

    /* PA_SU_SC_MODE_CNTL: CCW + Y-flip => FACE_CW=1, CULL_BACK=1, PROVOKING_VTX_LAST=1, VTX_WINDOW_OFFSET_EN=0 */
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_02881C_PA_SU_SC_MODE_CNTL, &v));
    CHECK((v & GM_NATIVE_PA_SU_SC_FACE_CW) != 0u);
    CHECK((v & GM_NATIVE_PA_SU_SC_CULL_BACK) != 0u);
    CHECK((v & GM_NATIVE_PA_SU_SC_CULL_FRONT) == 0u);
    CHECK((v & GM_NATIVE_PA_SU_SC_PROVOKING_VTX_LAST) != 0u);
    CHECK((v & GM_NATIVE_PA_SU_SC_VTX_WINDOW_OFFSET_EN) == 0u);

    /* PA_CL_VS_OUT_CNTL: CCDIST0 (bit 0) & CCDIST1 (bit 5) & USE_VTX_POINT_SIZE */
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028818_PA_CL_VS_OUT_CNTL, &v));
    CHECK((v & GM_NATIVE_PA_CL_VS_OUT_CCDIST0_VEC_ENA) != 0u);
    CHECK((v & GM_NATIVE_PA_CL_VS_OUT_CCDIST1_VEC_ENA) != 0u);
    CHECK((v & GM_NATIVE_PA_CL_VS_OUT_USE_VTX_POINT_SIZE) != 0u);

    /* PA_SU_POINT_SIZE (8.0px => 64), PA_SU_POINT_MINMAX (1px=8, 64px=512) */
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028A00_PA_SU_POINT_SIZE, &v));
    CHECK(v == (64u | (64u << 16)));
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028A04_PA_SU_POINT_MINMAX, &v));
    CHECK(v == (8u | (512u << 16)));

    /* Metal [[point_coord]] top-left origin: PNT_SPRITE_ENA=1, PNT_SPRITE_TOP_1=0 */
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028644_SPI_INTERP_CONTROL_0, &v));
    CHECK((v & GM_NATIVE_SPI_INTERP_PNT_SPRITE_ENA) != 0u);
    CHECK((v & GM_NATIVE_SPI_INTERP_PNT_SPRITE_TOP_1) == 0u);

    /* PA_SC_LINE_CNTL diamond exit & PA_SC_MODE_CNTL_0 VPORT_SCISSOR_ENABLE | ALTERNATE_RBS_PER_TILE (0x22) */
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028BDC_PA_SC_LINE_CNTL, &v));
    CHECK((v & GM_NATIVE_PA_SC_LINE_DX10_DIAMOND_TEST_ENA) != 0u);
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028A48_PA_SC_MODE_CNTL_0, &v));
    CHECK(v == (GM_NATIVE_PA_SC_MODE0_VPORT_SCISSOR_EN | GM_NATIVE_PA_SC_MODE0_ALT_RBS_PER_TILE));

    return 0;
}

static int check_sample_shading_switches(gm_native_gfx_depth_target_t depth, bool baked) {
    std::vector<uint32_t> buf(4096u);
    for (uint32_t log_samples : {1u, 2u, 3u}) {
        gm_native_gfx_ib_chain_t chain;
        gm_native_gfx_ib_chain_init(&chain, 64u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x10000000ull,
                                               static_cast<uint32_t>(buf.size())));
        gm_native_gfx_encoder_t enc;
        gm_native_gfx_encoder_init(&enc, &chain, nullptr, nullptr);
        depth.sample_count = 1u << log_samples;
        CHECK(gm_native_gfx_encoder_set_depth_target(&enc, &depth));
        CHECK(gm_native_gfx_encoder_set_msaa_state(&enc, depth.sample_count));
        auto pso = make_basic_pipeline(false);
        pso.raster_samples = depth.sample_count;
        for (bool per_sample : {true, false, true}) {
            pso.sample_shading = per_sample;
            if (baked) {
                gm_native_gfx_pso_pm4_chunk_t chunk;
                CHECK(gm_native_gfx_bake_pipeline_pm4(&pso, nullptr, enc.enable_pairs, &chunk));
                CHECK(gm_native_gfx_encoder_bind_baked_pipeline(&enc, &pso, &chunk));
            } else {
                CHECK(gm_native_gfx_encoder_set_pipeline(&enc, &pso));
            }
            gm_native_gfx_ib_oracle_t state;
            CHECK(gm_native_oracle_parse_chain(&state, &chain));
            uint32_t reg = 0u;
            CHECK(gm_native_oracle_get_reg(&state, GM_NATIVE_R_028658_SPI_BARYC_CNTL, &reg));
            CHECK(reg == (per_sample ? 0x20000u : 0u));
            CHECK(gm_native_oracle_get_reg(&state, GM_NATIVE_R_028848_PA_CL_VRS_CNTL, &reg));
            CHECK(reg == (per_sample ? 0x8200u : 0x8000u));
            CHECK(gm_native_oracle_get_reg(&state, GM_NATIVE_R_028BE0_PA_SC_AA_CONFIG, &reg));
            CHECK((reg & 3u) == log_samples && ((reg >> 20) & 3u) == log_samples);
            CHECK(((reg >> 30) & 3u) == (per_sample ? log_samples : 0u));
            CHECK(gm_native_oracle_get_reg(&state, GM_NATIVE_R_028C5C_PA_SC_SAMPLE_PROPERTIES, &reg));
            CHECK(reg == (log_samples == 1u ? 4u : log_samples == 2u ? 6u : 7u));
            CHECK(gm_native_oracle_get_reg(&state, GM_NATIVE_R_028A4C_PA_SC_MODE_CNTL_1, &reg));
            CHECK(((reg >> 16) & 1u) == per_sample);
            CHECK(((reg >> 2) & 1u) == !enc.pass_has_hiz);
        }
        CHECK(gm_native_gfx_encoder_set_msaa_state(&enc, 1u));
        gm_native_gfx_ib_oracle_t reset;
        CHECK(gm_native_oracle_parse_chain(&reset, &chain));
        uint32_t properties = 0u;
        CHECK(gm_native_oracle_get_reg(&reset, GM_NATIVE_R_028C5C_PA_SC_SAMPLE_PROPERTIES, &properties));
        CHECK(properties == 0u);
    }
    return 0;
}

/* 4. Depth/Stencil + GFX12 HiZ WA (FULL and PARTIAL) + has_vrs_export_bug WA invariants. */
static int test_depth_stencil_and_gfx12_workarounds() {
    ++g_tests_run;

    std::vector<uint32_t> buf(2048u, 0u);
    gm_native_gfx_depth_target_t dt = {};
    dt.z_gpu_va = 0x0000000150000000ull;
    dt.stencil_gpu_va = 0x0000000151000000ull;
    dt.hiz_gpu_va = 0x0000000151800000ull;
    dt.hiz_metadata_va = 0x0000000151900000ull;
    dt.format = GM_NATIVE_FMT_DEPTH32F_S8;
    dt.width = 512u;
    dt.height = 512u;
    dt.sample_count = 1u;
    dt.hiz_width_in_tiles = 64u;
    dt.hiz_height_in_tiles = 64u;
    dt.z_swizzle_mode = 3u;
    dt.s_swizzle_mode = 3u;
    dt.hiz_swizzle_mode = 3u;
    dt.hiz_enabled = true;

    for (bool baked : {false, true}) {
        CHECK(check_sample_shading_switches(dt, baked) == 0);
        auto no_hiz = dt;
        no_hiz.hiz_enabled = false;
        CHECK(check_sample_shading_switches(no_hiz, baked) == 0);
    }

    gm_native_gfx_depth_stencil_state_t ds = {};
    ds.depth_test_enable = true;
    ds.depth_write_enable = true;
    ds.depth_compare_func = GM_NATIVE_CMP_LESS_EQUAL;
    ds.stencil_enable = true;
    ds.early_z_enable = true;
    ds.front_stencil = {GM_NATIVE_CMP_EQUAL, GM_NATIVE_STENCIL_KEEP, GM_NATIVE_STENCIL_ZERO,
                        GM_NATIVE_STENCIL_REPLACE, 0xF0u, 0x0Fu, 0x42u};
    ds.back_stencil = {GM_NATIVE_CMP_ALWAYS, GM_NATIVE_STENCIL_KEEP, GM_NATIVE_STENCIL_KEEP,
                       GM_NATIVE_STENCIL_INCR_SAT, 0xAAu, 0x55u, 0x7Fu};

    /* Case A: GFX12 HiZ FULL WA (default) -> disables HiZ when both depth + stencil active. */
    {
        gm_native_gfx_ib_chain_t chain;
        gm_native_gfx_ib_chain_init(&chain, 512u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000152000000ull,
                                               static_cast<uint32_t>(buf.size())));
        gm_native_gfx12_wa_config_t wa = gm_native_gfx12_default_wa_config(2680u);
        wa.hiz_wa = GM_NATIVE_GFX12_HIZ_WA_FULL;
        gm_native_gfx_encoder_t enc;
        gm_native_gfx_encoder_init(&enc, &chain, nullptr, &wa);

        CHECK(gm_native_gfx_encoder_set_depth_target(&enc, &dt));
        CHECK(gm_native_gfx_encoder_set_depth_stencil_state(&enc, &ds));
        CHECK(enc.hiz_wa_overrides == 1u);
        CHECK(gm_native_gfx_ib_chain_finalize(&chain, false));

        gm_native_gfx_ib_oracle_t oracle;
        CHECK(gm_native_oracle_parse_chain(&oracle, &chain));

        uint32_t v = 0u;
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028B94_PA_SC_HIZ_INFO, &v));
        CHECK((v & GM_NATIVE_PA_SC_HIZ_SURFACE_ENABLE) == 0u);
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028BC0_PA_SC_HISZ_RENDER_OVERRIDE, &v));
        CHECK(v == GM_NATIVE_PA_SC_HISZ_FORCE_HIZ_DISABLE);

        /* Verify Early-Z DEPTH_BEFORE_SHADER + stencil ref/masks */
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_02806C_DB_SHADER_CONTROL, &v));
        CHECK((v & GM_NATIVE_DB_SC_DEPTH_BEFORE_SHADER) != 0u);
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028088_DB_STENCIL_REF, &v));
        CHECK(v == (0x42u | (0x7Fu << 8)));
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028090_DB_STENCIL_READ_MASK, &v));
        CHECK(v == (0xF0u | (0xAAu << 8)));
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028094_DB_STENCIL_WRITE_MASK, &v));
        CHECK(v == (0x0Fu | (0x55u << 8)));
    }

    // A fragment stencil reference must reach DB even if early tests were requested.
    for (bool depth : {false, true}) {
        auto exports = ds;
        exports.ps_exports_stencil = true;
        exports.ps_exports_depth = depth;
        gm_native_gfx_ib_chain_t chain;
        gm_native_gfx_ib_chain_init(&chain, 512u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000152000000ull,
                                               static_cast<uint32_t>(buf.size())));
        auto wa = gm_native_gfx12_default_wa_config(2680u);
        wa.hiz_wa = GM_NATIVE_GFX12_HIZ_WA_FULL_REZ;
        gm_native_gfx_encoder_t enc;
        gm_native_gfx_encoder_init(&enc, &chain, nullptr, &wa);
        CHECK(gm_native_gfx_encoder_set_depth_target(&enc, &dt));
        CHECK(gm_native_gfx_encoder_set_depth_stencil_state(&enc, &exports));
        CHECK(enc.pass_late_z);
        CHECK(gm_native_gfx_ib_chain_finalize(&chain, false));
        gm_native_gfx_ib_oracle_t oracle;
        CHECK(gm_native_oracle_parse_chain(&oracle, &chain));
        uint32_t v = 0;
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_02806C_DB_SHADER_CONTROL, &v));
        CHECK((v & GM_NATIVE_DB_SC_STENCIL_TEST_VAL_EXPORT_EN) != 0u);
        CHECK(((v & GM_NATIVE_DB_SC_Z_EXPORT_EN) != 0u) == depth);
        CHECK((v & (GM_NATIVE_DB_SC_DEPTH_BEFORE_SHADER | GM_NATIVE_DB_SC_Z_ORDER(3u))) == 0u);
    }

    // A shader-written sample mask is ignored unless DB takes the export.
    for (bool writes_mask : {false, true}) {
        auto exports = ds;
        exports.ps_exports_sample_mask = writes_mask;
        gm_native_gfx_ib_chain_t chain;
        gm_native_gfx_ib_chain_init(&chain, 512u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000152000000ull,
                                               static_cast<uint32_t>(buf.size())));
        auto wa = gm_native_gfx12_default_wa_config(2680u);
        gm_native_gfx_encoder_t enc;
        gm_native_gfx_encoder_init(&enc, &chain, nullptr, &wa);
        CHECK(gm_native_gfx_encoder_set_depth_stencil_state(&enc, &exports));
        CHECK(gm_native_gfx_ib_chain_finalize(&chain, false));
        gm_native_gfx_ib_oracle_t oracle;
        CHECK(gm_native_oracle_parse_chain(&oracle, &chain));
        uint32_t v = 0;
        CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_02806C_DB_SHADER_CONTROL, &v));
        CHECK(((v & GM_NATIVE_DB_SC_MASK_EXPORT_EN) != 0u) == writes_mask);
    }

    /* Case B: GFX12 HiZ PARTIAL WA -> UPDATE_DB_SUMMARIZER_TIMEOUT(0xFFF) + BOP after draws. */
    {
        gm_native_gfx_ib_chain_t chain;
        gm_native_gfx_ib_chain_init(&chain, 512u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000153000000ull,
                                               static_cast<uint32_t>(buf.size())));
        gm_native_gpu_profile_t prof = {};
        CHECK(gm_native_gpu_profile_from_geometry(&prof, GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u));
        gm_native_gfx12_preamble_config_t pre = {};
        pre.gpu_profile = prof;
        pre.attr_ring_va = 0x0000000200000000ull;
        pre.address32_hi = 0x00000002u;
        pre.wa.hiz_wa = GM_NATIVE_GFX12_HIZ_WA_PARTIAL;
        pre.wa.has_vrs_export_bug = true;
        pre.wa.pfp_fw_version = 2680u;
        CHECK(gm_native_gfx_emit_preamble(&chain, &pre, nullptr));

        gm_native_gfx_encoder_t enc;
        gm_native_gfx_encoder_init(&enc, &chain, nullptr, &pre.wa);
        CHECK(gm_native_gfx_encoder_set_depth_target(&enc, &dt));
        CHECK(gm_native_gfx_encoder_set_depth_stencil_state(&enc, &ds));
        CHECK(gm_native_gfx_encoder_draw_auto(&enc, GM_NATIVE_PRIM_TRILIST, 3u, 1u, 0u, 0u, nullptr));
        CHECK(gm_native_gfx_encoder_draw_auto(&enc, GM_NATIVE_PRIM_TRILIST, 3u, 1u, 0u, 0u, nullptr));
        CHECK(gm_native_gfx_ib_chain_finalize(&chain, false));

        gm_native_gfx_ib_oracle_t oracle;
        CHECK(gm_native_oracle_parse_chain(&oracle, &chain));
        CHECK(oracle.db_summ_timeout_pkts == 1u);
        CHECK(oracle.wa_bop_pkts == 2u);
        CHECK(enc.wa_bop_emitted == 2u);
    }

    /* Case C: has_vrs_export_bug WA -> emits BOP even when HiZ is off if pipeline exports VRS. */
    {
        gm_native_gfx_ib_chain_t chain;
        gm_native_gfx_ib_chain_init(&chain, 512u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000154000000ull,
                                               static_cast<uint32_t>(buf.size())));
        gm_native_gfx12_wa_config_t wa = gm_native_gfx12_default_wa_config(2680u);
        wa.hiz_wa = GM_NATIVE_GFX12_HIZ_WA_FULL;
        gm_native_gfx_encoder_t enc;
        gm_native_gfx_encoder_init(&enc, &chain, nullptr, &wa);

        const auto vrs_pso = make_basic_pipeline(true);
        CHECK(gm_native_gfx_encoder_set_pipeline(&enc, &vrs_pso));
        CHECK(gm_native_gfx_encoder_draw_auto(&enc, GM_NATIVE_PRIM_TRILIST, 3u, 1u, 0u, 0u, nullptr));
        CHECK(gm_native_gfx_ib_chain_finalize(&chain, false));

        gm_native_gfx_ib_oracle_t oracle;
        CHECK(gm_native_oracle_parse_chain(&oracle, &chain));
        CHECK(oracle.wa_bop_pkts == 1u);
    }

    return 0;
}

/* 5. Color targets CB_COLOR0..7 (SW_64KB_2D + Inline DCC + formats + Dual-Source Blend + Alpha-to-Coverage). */
static int test_color_targets_dual_source_and_alpha_to_coverage() {
    ++g_tests_run;

    std::vector<uint32_t> buf(2048u, 0u);
    gm_native_gfx_ib_chain_t chain;
    gm_native_gfx_ib_chain_init(&chain, 512u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000160000000ull,
                                           static_cast<uint32_t>(buf.size())));
    gm_native_gfx_encoder_t enc;
    gm_native_gfx_encoder_init(&enc, &chain, nullptr, nullptr);

    /* Reject unaligned SW_64KB_2D color target VA fail-closed. */
    gm_native_gfx_color_target_t bad_rt = {};
    bad_rt.enabled = true;
    bad_rt.gpu_va = 0x0000000161000100ull; /* Not 64 KiB aligned */
    bad_rt.format = GM_NATIVE_FMT_BGRA8_UNORM;
    bad_rt.width = 256u;
    bad_rt.height = 256u;
    bad_rt.swizzle_mode = 3u;
    CHECK(!gm_native_gfx_encoder_set_color_targets(&enc, &bad_rt, 1u));

    /* Configure 4 MRTs: BGRA8 (dual-source blend), RGBA8, RGB10A2, RGBA16F with Inline DCC + SW_64KB_2D. */
    gm_native_gfx_color_target_t rts[4] = {};
    const gm_native_gfx_format_t fmts[4] = {
        GM_NATIVE_FMT_BGRA8_UNORM,
        GM_NATIVE_FMT_RGBA8_UNORM,
        GM_NATIVE_FMT_RGB10A2_UNORM,
        GM_NATIVE_FMT_RGBA16_FLOAT,
    };
    const uint8_t wmasks[4] = {0xFu, 0x7u, 0xBu, 0xFu};

    for (uint32_t i = 0u; i < 4u; ++i) {
        rts[i].enabled = true;
        rts[i].gpu_va = 0x0000000170000000ull + static_cast<uint64_t>(i) * 0x00100000ull;
        rts[i].format = fmts[i];
        rts[i].width = 256u;
        rts[i].height = 256u;
        rts[i].depth = 1u;
        rts[i].sample_count = 4u;
        rts[i].swizzle_mode = 3u; /* SW_64KB_2D */
        rts[i].dcc_enable = true;
        rts[i].blend.write_mask = wmasks[i];
    }
    rts[0].blend.blend_enable = true;
    rts[0].blend.src_rgb = GM_NATIVE_BLEND_ONE;
    rts[0].blend.dst_rgb = GM_NATIVE_BLEND_INV_SRC1_COLOR;
    rts[0].blend.op_rgb = GM_NATIVE_BLEND_OP_ADD;
    rts[0].blend.src_alpha = GM_NATIVE_BLEND_ONE;
    rts[0].blend.dst_alpha = GM_NATIVE_BLEND_INV_SRC1_ALPHA;
    rts[0].blend.op_alpha = GM_NATIVE_BLEND_OP_ADD;

    CHECK(!gm_native_gfx_encoder_set_color_targets(&enc, rts, 4u));
    gm_native_gfx_color_target_t nondual_rts[4];
    std::memcpy(nondual_rts, rts, sizeof(nondual_rts));
    nondual_rts[0].blend.src_rgb = GM_NATIVE_BLEND_ONE;
    nondual_rts[0].blend.dst_rgb = GM_NATIVE_BLEND_ZERO;
    nondual_rts[0].blend.src_alpha = GM_NATIVE_BLEND_ONE;
    nondual_rts[0].blend.dst_alpha = GM_NATIVE_BLEND_ZERO;
    CHECK(gm_native_gfx_encoder_set_color_targets(&enc, nondual_rts, 4u));
    CHECK(!enc.pass_dual_source_blend);

    /* Enable Alpha-to-Coverage */
    gm_native_gfx_depth_stencil_state_t ds = {};
    ds.alpha_to_coverage = true;
    CHECK(gm_native_gfx_encoder_set_depth_stencil_state(&enc, &ds));
    CHECK(gm_native_gfx_ib_chain_finalize(&chain, false));

    gm_native_gfx_ib_oracle_t oracle;
    CHECK(gm_native_oracle_parse_chain(&oracle, &chain));

    uint32_t v = 0u;
    /* MRT0: BGRA8 => COLOR_8_8_8_8 (10) + NUMBER_UNORM (0) + SWAP_ALT (1) */
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028EC0_CB_COLOR0_INFO, &v));
    CHECK((v & 0x1Fu) == GM_NATIVE_CB_FMT_8_8_8_8);
    CHECK(((v >> 11) & 3u) == GM_NATIVE_CB_SWAP_ALT);

    /* MRT1: RGBA8 => SWAP_STD (0) */
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028EC0_CB_COLOR0_INFO + 4u, &v));
    CHECK((v & 0x1Fu) == GM_NATIVE_CB_FMT_8_8_8_8);
    CHECK(((v >> 11) & 3u) == GM_NATIVE_CB_SWAP_STD);

    /* MRT2: RGB10A2 => COLOR_2_10_10_10 (9) */
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028EC0_CB_COLOR0_INFO + 8u, &v));
    CHECK((v & 0x1Fu) == GM_NATIVE_CB_FMT_2_10_10_10);

    /* Hardware invariant: SPI_SHADER_COL_FORMAT / CB_SHADER_MASK must strictly match
     * actual PS exports — never fabricate COL1_EXPORT_FORMAT when PS only exports MRT0
     * (would hang GFX12 CB), and preserve 0xFF when PS actually exports MRT0+MRT1 (0x44). */
    {
        std::vector<uint32_t> dsb_ib(512u, 0u);
        gm_native_gfx_ib_chain_t dsb_chain;
        gm_native_gfx_ib_chain_init(&dsb_chain, 64u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&dsb_chain, dsb_ib.data(), 0x20000000ull,
                                               static_cast<uint32_t>(dsb_ib.size())));
        gm_native_gfx_encoder_t dsb_enc;
        gm_native_gfx_encoder_init(&dsb_enc, &dsb_chain, nullptr, nullptr);

        /* Case A: PS exports MRT0 only (0x4) with dual-source blend -> must NOT fabricate COL1. */
        gm_native_gfx_pipeline_state_t dsb_mrt0 = {};
        dsb_mrt0.gs_code_va = 0x10000000ull;
        dsb_mrt0.ps_code_va = 0x10010000ull;
        dsb_mrt0.spi_shader_col_format = 4u;
        dsb_mrt0.uses_dual_source_blend = true;
        gm_native_gfx_pso_pm4_chunk_t collected0 = {};
        CHECK(gm_native_gfx_collect_pipeline_regs(&dsb_mrt0, nullptr, &collected0));
        CHECK((collected0.cb_shader_mask & 0xFFu) == 0x0Fu);
        CHECK(gm_native_gfx_ps_col_format(&dsb_mrt0) == 4u);

        /* Case B: PS exports MRT0+MRT1 (0x44) -> must preserve COL1 + OUTPUT1_ENABLE (0xFF). */
        gm_native_gfx_pipeline_state_t dsb_pso = {};
        dsb_pso.gs_code_va = 0x10000000ull;
        dsb_pso.ps_code_va = 0x10010000ull;
        dsb_pso.spi_shader_col_format = 0x44u;
        dsb_pso.uses_dual_source_blend = true;

        gm_native_gfx_pso_pm4_chunk_t collected = {};
        CHECK(gm_native_gfx_collect_pipeline_regs(&dsb_pso, nullptr, &collected));
        CHECK((collected.cb_shader_mask & 0xFFu) == 0xFFu);

        CHECK(gm_native_gfx_encoder_set_pipeline(&dsb_enc, &dsb_pso));
        CHECK((dsb_enc.pso_shader_mask & 0xFFu) == 0xFFu);

        gm_native_gfx_blend_state_t dsb_blends[GM_NATIVE_MAX_COLOR_TARGETS] = {};
        dsb_blends[0] = rts[0].blend;
        CHECK(gm_native_gfx_encoder_set_blend_states(&dsb_enc, dsb_blends, 1u));
        CHECK(gm_native_gfx_ib_chain_finalize(&dsb_chain, false));

        gm_native_gfx_ib_oracle_t dsb_oracle;
        CHECK(gm_native_oracle_parse_chain(&dsb_oracle, &dsb_chain));
        uint32_t col_fmt = 0u, smask = 0u;
        CHECK(gm_native_oracle_get_reg(&dsb_oracle, GM_NATIVE_R_028654_SPI_SHADER_COL_FORMAT, &col_fmt));
        CHECK(col_fmt == 0x44u);
        CHECK(gm_native_oracle_get_reg(&dsb_oracle, GM_NATIVE_R_028854_CB_SHADER_MASK, &smask));
        CHECK((smask & 0xFFu) == 0xFFu);
        uint32_t blend0 = 0u;
        CHECK(gm_native_oracle_get_reg(&dsb_oracle, GM_NATIVE_R_028780_CB_BLEND0_CONTROL, &blend0));
        CHECK(((blend0 >> 8u) & 0x1Fu) == GM_NATIVE_BLEND_INV_SRC1_COLOR);
    }

    /* MRT3: RGBA16F => COLOR_16_16_16_16 (12) + NUMBER_FLOAT (7) + SIMPLE_FLOAT */
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028EC0_CB_COLOR0_INFO + 12u, &v));
    CHECK((v & 0x1Fu) == GM_NATIVE_CB_FMT_16_16_16_16);
    CHECK(((v >> 8) & 7u) == GM_NATIVE_CB_NUM_FLOAT);
    CHECK((v & GM_NATIVE_CB_INFO_SIMPLE_FLOAT) != 0u);
    CHECK((v & GM_NATIVE_CB_INFO_ROUND_MODE) != 0u);

    /* Inline DCC enabled on MRT0 FDCC_CONTROL (Mesa 27 exact encoding for 4x MSAA) */
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028C70_CB_COLOR0_FDCC_CONTROL, &v));
    CHECK(((v >> 26) & 3u) == 0u); /* COMPRESSION_MODE=0 (Mesa 27 ac_descriptors.c:1551) */
    CHECK((v & GM_NATIVE_CB_FDCC_MAX_UCOM_256B) != 0u);
    CHECK((v & GM_NATIVE_CB_FDCC_EN_MAX_COMP_FRAG_OVRD) != 0u);
    CHECK(((v >> 29) & 3u) == 2u); /* MAX_COMP_FRAGS=2 for 4x MSAA */
    CHECK((v & GM_NATIVE_CB_FDCC_FRAG_COMPRESS_DIS) == 0u);

    /* Normal Blend on CB_BLEND0_CONTROL (DISABLE_ROP3 must stay 0) */
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028780_CB_BLEND0_CONTROL, &v));
    CHECK((v & GM_NATIVE_CB_BLEND_ENABLE) != 0u);
    CHECK((v & GM_NATIVE_CB_BLEND_DISABLE_ROP3) == 0u);
    CHECK(((v >> 8) & 0x1Fu) == GM_NATIVE_BLEND_ZERO);
    CHECK(((v >> 24) & 0x1Fu) == GM_NATIVE_BLEND_ZERO);
    /* Non-blended MRT1 must encode CB_BLEND1_CONTROL = 0 (DISABLE_ROP3 = 0 for CB_NORMAL ROP3_COPY). */
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028780_CB_BLEND0_CONTROL + 4u, &v));
    CHECK(v == 0u);
    /* Disabled depth/stencil must encode ZFUNC=ALWAYS, STENCILFUNC=ALWAYS, STENCILFUNC_BF=ALWAYS (0x00700770). */
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028070_DB_DEPTH_CONTROL, &v));
    CHECK(v == 0x00700770u);

    /* Target write mask matches wmasks[0..3] */
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028850_CB_TARGET_MASK, &v));
    CHECK(v == (0xFu | (0x7u << 4) | (0xBu << 8) | (0xFu << 12)));

    /* Alpha-to-Coverage enabled */
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_02807C_DB_ALPHA_TO_MASK, &v));
    CHECK((v & GM_NATIVE_DB_A2M_ENABLE) != 0u);
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_02806C_DB_SHADER_CONTROL, &v));
    CHECK((v & GM_NATIVE_DB_SC_ALPHA_TO_MASK_DIS) == 0u);

    /* Single MRT0 with Dual-Source Blend must still enable OUTPUT1 in CB_SHADER_MASK! */
    gm_native_gfx_ib_chain_init(&chain, 512u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000160000000ull,
                                           static_cast<uint32_t>(buf.size())));
    gm_native_gfx_encoder_init(&enc, &chain, nullptr, nullptr);
    CHECK(gm_native_gfx_encoder_set_color_targets(&enc, &rts[0], 1u));
    CHECK(gm_native_gfx_ib_chain_finalize(&chain, false));
    CHECK(gm_native_oracle_parse_chain(&oracle, &chain));
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028854_CB_SHADER_MASK, &v));
    CHECK((v & 0xFFu) == 0xFFu); /* OUTPUT0_ENABLE | OUTPUT1_ENABLE */
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028780_CB_BLEND0_CONTROL, &v));
    CHECK(((v >> 8u) & 0x1Fu) == GM_NATIVE_BLEND_INV_SRC1_COLOR);

    return 0;
}

static int test_compiler_db_shader_control_bits() {
    ++g_tests_run;
    uint32_t buf[256] = {};
    gm_native_gfx_ib_chain_t chain;
    gm_native_gfx_ib_chain_init(&chain, 0u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf, 0x0000000128000000ull, 256u));
    gm_native_gfx_encoder_t enc;
    gm_native_gfx_encoder_init(&enc, &chain, nullptr, nullptr);
    gm_native_gfx_depth_stencil_state_t ds = {};
    ds.db_shader_control = GM_NATIVE_DB_SC_Z_ORDER(GM_NATIVE_DB_SC_Z_ORDER_EARLY_Z_THEN_RE_Z) |
                           (2u << 13u);
    CHECK(gm_native_gfx_encoder_set_depth_stencil_state(&enc, &ds));
    CHECK(gm_native_gfx_ib_chain_finalize(&chain, false));
    gm_native_gfx_ib_oracle_t oracle;
    CHECK(gm_native_oracle_parse_chain(&oracle, &chain));
    uint32_t v = 0u;
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_02806C_DB_SHADER_CONTROL, &v));
    CHECK((v & GM_NATIVE_DB_SC_Z_ORDER(3u)) ==
          GM_NATIVE_DB_SC_Z_ORDER(GM_NATIVE_DB_SC_Z_ORDER_EARLY_Z_THEN_RE_Z));
    CHECK((v & (3u << 13u)) == (2u << 13u));
    return 0;
}

/* 6. Direct/Indexed/Indirect draws, hazard barriers (L0 vs Indirect vs Host), and Runner encode path. */
static int test_draw_packets_barriers_and_runner_linux_contract() {
    ++g_tests_run;

    std::vector<uint32_t> buf(4096u, 0u);
    gm_native_gfx_ib_chain_t chain;
    gm_native_gfx_ib_chain_init(&chain, 512u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000180000000ull,
                                           static_cast<uint32_t>(buf.size())));

    gm_native_gpu_profile_t prof = {};
    CHECK(gm_native_gpu_profile_from_geometry(&prof, GM_NATIVE_GC_12_0_1_NAVI48, 4u, 64u));

    gm_native_gfx12_preamble_config_t pre = {};
    pre.gpu_profile = prof;
    pre.attr_ring_va = 0x0000000200000000ull;
    pre.address32_hi = 0x00000002u;
    pre.border_color_va = 0x0000000201000000ull;
    pre.max_render_backends = 16u;
    pre.wa = gm_native_gfx12_default_wa_config(2680u);

    gm::native::NativeGfxRenderPassSpec spec;
    spec.screen_scissor = {0u, 0u, 1280u, 720u};
    spec.initial_viewport = {0.0f, 0.0f, 1280.0f, 720.0f, 0.0f, 1.0f, true};
    spec.initial_scissor = {0u, 0u, 1280u, 720u};
    spec.initial_raster = gm_native_gfx_default_metal_raster_state();
    spec.initial_pipeline = make_basic_pipeline(false);
    spec.validate_with_oracle = true;

    gm_native_gfx_color_target_t rt = {};
    rt.enabled = true;
    rt.gpu_va = 0x0000000210000000ull;
    rt.format = GM_NATIVE_FMT_BGRA8_UNORM;
    rt.width = 1280u;
    rt.height = 720u;
    rt.depth = 1u;
    rt.sample_count = 1u;
    rt.swizzle_mode = 3u;
    rt.dcc_enable = true;
    rt.blend.write_mask = 0xFu;
    spec.color_targets.push_back(rt);

    /* Draw 1: Auto (writes BO 100) */
    {
        gm::native::NativeGfxDrawCall d;
        d.kind = gm::native::NativeGfxDrawKind::Auto;
        d.prim_type = GM_NATIVE_PRIM_TRILIST;
        d.vertex_count = 3u;
        d.instance_count = 2u;
        d.accesses.push_back({100ull, 0ull, 4096ull, GM_NATIVE_HAZARD_ACCESS_WRITE});
        spec.draws.push_back(d);
    }
    /* Draw 2: Indexed (RAW on BO 100 => L0 coherent barrier 0x180, keeps L2 hot!) */
    {
        gm::native::NativeGfxDrawCall d;
        d.kind = gm::native::NativeGfxDrawKind::Indexed;
        d.prim_type = GM_NATIVE_PRIM_TRILIST;
        d.index_type = GM_NATIVE_INDEX_TYPE_U16;
        d.index_va = 0x0000000220000000ull;
        d.max_index_count = 6u;
        d.index_count = 6u;
        d.instance_count = 4u;
        d.accesses.push_back({100ull, 0ull, 4096ull, GM_NATIVE_HAZARD_ACCESS_READ});
        d.accesses.push_back({200ull, 0ull, 256ull, GM_NATIVE_HAZARD_ACCESS_WRITE});
        spec.draws.push_back(d);
    }
    /* Draw 3: Direct Indirect (CP reads BO 200 => Indirect barrier 0x18180 with GL2_WB!) */
    {
        gm::native::NativeGfxDrawCall d;
        d.kind = gm::native::NativeGfxDrawKind::Indirect;
        d.prim_type = GM_NATIVE_PRIM_TRILIST;
        d.indirect_va = 0x0000000221000000ull;
        d.is_indirect_hazard = true;
        d.accesses.push_back({200ull, 0ull, 256ull, GM_NATIVE_HAZARD_ACCESS_INDIRECT});
        spec.draws.push_back(d);
    }
    /* Draw 4: Indexed Indirect (independent BO 300 => hazard elided!) */
    {
        gm::native::NativeGfxDrawCall d;
        d.kind = gm::native::NativeGfxDrawKind::IndexedIndirect;
        d.prim_type = GM_NATIVE_PRIM_TRISTRIP;
        d.index_type = GM_NATIVE_INDEX_TYPE_U32;
        d.index_va = 0x0000000222000000ull;
        d.max_index_count = 128u;
        d.indirect_va = 0x0000000223000000ull;
        d.accesses.push_back({300ull, 0ull, 512ull, GM_NATIVE_HAZARD_ACCESS_READ});
        spec.draws.push_back(d);
    }

    gm::native::NativeGfxSubmitResult res;
    CHECK(gm::native::encode_gfx_render_pass(spec, &pre, chain, res));
    CHECK(res.ok);
    CHECK(res.draws_emitted == 4u);
    CHECK(res.oracle.draw_auto_count == 1u);
    CHECK(res.oracle.draw_indexed_count == 1u);
    CHECK(res.oracle.draw_indirect_count == 1u);
    CHECK(res.oracle.draw_index_indirect_count == 1u);
    CHECK(res.oracle.acquire_l0_pkts == 1u);
    CHECK(res.oracle.acquire_indirect_pkts == 1u);
    CHECK(res.oracle.acquire_host_pkts == 1u);
    CHECK(res.barriers_elided == 2u); /* Draw 1 (initial) and Draw 4 (independent BO 300) */
    CHECK(res.oracle.out_of_range_regs == 0u);
    CHECK(res.oracle.malformed_packets == 0u);

    uint32_t rv = 0u;
    CHECK(gm_native_oracle_get_reg(&res.oracle, GM_NATIVE_R_028184_PA_SC_SCREEN_SCISSOR_BR, &rv));
    CHECK(rv == (1280u | (720u << 16))); /* PA_SC_SCREEN_SCISSOR_BR is exclusive (x+w, y+h) */
    CHECK(gm_native_oracle_get_reg(&res.oracle, GM_NATIVE_R_028200_PA_SC_WINDOW_OFFSET, &rv));
    CHECK(rv == 0u);
    CHECK(gm_native_oracle_get_reg(&res.oracle, GM_NATIVE_R_028208_PA_SC_WINDOW_SCISSOR_BR, &rv));
    CHECK(rv == ((1280u - 1u) | ((720u - 1u) << 16)));
    CHECK(gm_native_oracle_get_reg(&res.oracle, GM_NATIVE_R_028064_DB_VIEWPORT_CONTROL, &rv));
    CHECK(rv == 1u);
    CHECK(gm_native_oracle_get_reg(&res.oracle, GM_NATIVE_R_028A98_VGT_SHADER_STAGES_EN, &rv));
    CHECK((rv & (1u << 5)) == 0u); /* GS_EN must stay 0 for pure NGG-VS */
    CHECK(gm_native_oracle_get_reg(&res.oracle, GM_NATIVE_R_028754_SX_PS_DOWNCONVERT, &rv));
    CHECK(rv == 5u); /* SX_RT_EXPORT_8_8_8_8 */
    CHECK(gm_native_oracle_get_reg(&res.oracle, GM_NATIVE_R_028780_CB_BLEND0_CONTROL, &rv));
    CHECK(rv == 0u);
    CHECK(gm_native_oracle_get_reg(&res.oracle, GM_NATIVE_R_028648_SPI_SHADER_IDX_FORMAT, &rv));
    CHECK(rv == 1u);
    CHECK(gm_native_oracle_get_reg(&res.oracle, GM_NATIVE_R_028B3C_VGT_GS_INSTANCE_CNT, &rv));
    CHECK(rv == (1u << 2));
    CHECK(gm_native_oracle_get_reg(&res.oracle, GM_NATIVE_R_030998_VGT_GS_OUT_PRIM_TYPE, &rv));
    CHECK(rv == GM_NATIVE_OUTPRIM_TRISTRIP);
    CHECK(gm_native_oracle_get_reg(&res.oracle, GM_NATIVE_R_028760_SX_MRT0_BLEND_OPT, &rv));
    CHECK(rv == GM_NATIVE_SX_MRT_BLEND_OPT_DISABLED);

    char summary[256];
    CHECK(gm_native_oracle_format_summary(&res.oracle, summary, sizeof(summary)) > 0u);

    /* Verify no external shader container magic words appear in emitted PM4 stream. */
    volatile uint32_t m_hi = 0x0723u;
    volatile uint32_t m_be_hi = 0x0302u;
    const uint32_t magic_le = (m_hi << 16) | 0x0203u;
    const uint32_t magic_be = (m_be_hi << 16) | 0x2307u;
    for (uint32_t c = 0u; c <= chain.active_chunk; ++c) {
        for (uint32_t w = 0u; w < chain.chunks[c].len_dw; ++w) {
            CHECK(chain.chunks[c].buf[w] != magic_le);
            CHECK(chain.chunks[c].buf[w] != magic_be);
        }
    }

    /* Non-Darwin host build must fail closed honestly (no fake-success stubs). */
#ifndef HAVE_AMDGPU_DARWIN
    gm::native::NativeGfxRunner runner;
    std::string err;
    CHECK(!runner.is_initialized());
    CHECK(!runner.init(0ull, err));
    CHECK(!err.empty());
    auto live_res = runner.run_render_pass(spec);
    CHECK(!live_res.ok);
    CHECK(!live_res.error.empty());
#endif
    return 0;
}

static int test_indirect_sgpr_timestamps_and_ift_contracts() {
    g_tests_run++;

    /* 1. Render timestamp emitter fail-closed checks (null, misaligned, non-canonical, overflow). */
    std::vector<uint32_t> tiny_buf(64u, 0xCAFEBABEu);
    gm_native_gfx_ib_chain_t tiny_chain;
    gm_native_gfx_ib_chain_init(&tiny_chain, 64u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&tiny_chain, tiny_buf.data(), 0x0000000200000000ull,
                                           static_cast<uint32_t>(tiny_buf.size())));
    tiny_chain.chunks[0].len_dw = 58u; /* Only 6 dw free: 8-dw RELEASE_MEM must fail without write. */
    CHECK(!gm_native_gfx_emit_timestamp_sample(&tiny_chain, 0ull, false, false));
    CHECK(!gm_native_gfx_emit_timestamp_sample(&tiny_chain, 0x0000000240000004ull, false, false));
    CHECK(!gm_native_gfx_emit_timestamp_sample(&tiny_chain, (1ull << 50), false, false));
    CHECK(!gm_native_gfx_emit_timestamp_sample(&tiny_chain, 0x0000000240000000ull, false, false));
    CHECK(tiny_chain.chunks[0].len_dw == 58u);
    CHECK(tiny_buf[58] == 0xCAFEBABEu);

    /* 2. Full render pass: pass-start TS, untracked Indirect (GS_4/GS_5 + 0x18180),
     *    mid-pass TS (withBarrier), untracked IndexedIndirect (GS_4/GS_5 + 0x18180),
     *    and pass-end TS (withBarrier). */
    std::vector<uint32_t> ib_buf(8192u, 0u);
    gm_native_gfx_ib_chain_t chain;
    gm_native_gfx_ib_chain_init(&chain, 512u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, ib_buf.data(), 0x0000000201000000ull,
                                           static_cast<uint32_t>(ib_buf.size())));

    gm_native_gpu_profile_t prof = {};
    CHECK(gm_native_gpu_profile_from_geometry(&prof, GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u));
    gm_native_gfx12_preamble_config_t pre = {};
    pre.gpu_profile = prof;
    pre.attr_ring_va = 0x0000000100000000ull;
    pre.address32_hi = 0x00000001u;
    pre.border_color_va = 0x0000000110010000ull;
    pre.max_render_backends = 8u;
    pre.wa = gm_native_gfx12_default_wa_config(2680u);

    const uint64_t kTsStartVA = 0x0000000240000000ull;
    const uint64_t kTsMidVA   = 0x0000000240000008ull;
    const uint64_t kTsEndVA   = 0x0000000240000010ull;
    const uint32_t kGs4Reg = GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 4u * 4u;
    const uint32_t kGs5Reg = GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 5u * 4u;

    gm::native::NativeGfxRenderPassSpec spec;
    spec.screen_scissor = {0u, 0u, 256u, 256u};
    spec.initial_viewport = {0.0f, 0.0f, 256.0f, 256.0f, 0.0f, 1.0f, true};
    spec.initial_scissor = {0u, 0u, 256u, 256u};
    spec.initial_raster = gm_native_gfx_default_metal_raster_state();
    spec.initial_depth_stencil.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
    spec.initial_depth_stencil.early_z_enable = true;
    spec.initial_pipeline = make_basic_pipeline(false);
    gm_native_gfx_color_target_t rt = {};
    rt.enabled = true;
    rt.gpu_va = 0x0000000210000000ull;
    rt.format = GM_NATIVE_FMT_RGBA8_UNORM;
    rt.width = 256u; rt.height = 256u; rt.depth = 1u; rt.sample_count = 1u; rt.swizzle_mode = 3u;
    rt.blend.write_mask = 0xFu;
    spec.color_targets.push_back(rt);
    spec.validate_with_oracle = true;
    spec.start_timestamps.push_back({kTsStartVA, false, false});
    spec.end_timestamps.push_back({kTsEndVA, true, false});

    {
        gm::native::NativeGfxDrawCall d;
        d.kind = gm::native::NativeGfxDrawKind::Indirect;
        d.prim_type = GM_NATIVE_PRIM_TRILIST;
        d.indirect_va = 0x0000000221000000ull;
        d.base_vtx_sh_reg = kGs4Reg;
        d.base_inst_sh_reg = kGs5Reg;
        d.is_indirect_hazard = true;
        spec.draws.push_back(d);
    }
    {
        gm::native::NativeGfxDrawCall ts;
        ts.kind = gm::native::NativeGfxDrawKind::TimestampSample;
        ts.timestamp = {kTsMidVA, true, false};
        spec.draws.push_back(ts);
    }
    {
        gm::native::NativeGfxDrawCall d;
        d.kind = gm::native::NativeGfxDrawKind::IndexedIndirect;
        d.prim_type = GM_NATIVE_PRIM_TRILIST;
        d.index_type = GM_NATIVE_INDEX_TYPE_U32;
        d.index_va = 0x0000000222000000ull;
        d.max_index_count = 64u;
        d.indirect_va = 0x0000000223000000ull;
        d.base_vtx_sh_reg = kGs4Reg;
        d.base_inst_sh_reg = kGs5Reg;
        d.is_indirect_hazard = true;
        spec.draws.push_back(d);
    }

    gm::native::NativeGfxSubmitResult res;
    CHECK(gm::native::encode_gfx_render_pass(spec, &pre, chain, res));
    CHECK(res.ok);
    CHECK(res.oracle.malformed_packets == 0u);
    CHECK(res.oracle.out_of_range_regs == 0u);
    CHECK(res.oracle.draw_indirect_count == 1u);
    CHECK(res.oracle.draw_index_indirect_count == 1u);
    CHECK(res.oracle.acquire_indirect_pkts == 2u); /* Both untracked indirect draws emit 0x18180 */
    CHECK(res.oracle.ts_release_mem_pkts == 3u);
    CHECK(res.oracle.wa_bop_pkts == 0u);           /* Timestamps must not inflate wa_bop_pkts */
    CHECK(res.oracle.last_ts_release_mem_va == kTsEndVA);
    CHECK((res.oracle.last_ts_release_mem_dw1 & 0x3Fu) == GM_NATIVE_EVENT_BOTTOM_OF_PIPE_TS);
    CHECK(((res.oracle.last_ts_release_mem_dw1 >> 8) & 0xFu) == 5u);
    CHECK((res.oracle.last_ts_release_mem_dw1 & (1u << 21)) != 0u); /* GL2_WB */
    CHECK((res.oracle.last_ts_release_mem_dw1 & (1u << 22)) != 0u); /* SEQ_FORWARD */
    CHECK(((res.oracle.last_ts_release_mem_dw1 >> 25) & 3u) == 3u); /* CACHE_POLICY_BYPASS */
    CHECK(((res.oracle.last_ts_release_mem_dw2 >> 29) & 7u) == 3u); /* DATA_SEL = 64-bit clock */
    CHECK(((res.oracle.last_ts_release_mem_dw2 >> 24) & 3u) == 3u); /* SEND_DATA_AFTER_WR_CONFIRM */
    CHECK(((res.oracle.last_ts_release_mem_dw2 >> 16) & 3u) == 0u); /* DST_SEL = memory */

    /* Walk raw PM4 to verify chronological order, flush events, and GS_4/GS_5 offsets. */
    std::vector<uint64_t> ts_vas;
    std::vector<uint32_t> order; /* 1=ts, 2=ind, 3=idx_ind */
    uint32_t ind_vtx_off = 0u, ind_inst_off = 0u;
    uint32_t idx_vtx_off = 0u, idx_inst_off = 0u;
    uint32_t ps_flushes_before_mid = 0u, cs_flushes_before_mid = 0u;
    uint32_t ps_flushes_before_end = 0u, cs_flushes_before_end = 0u;
    uint32_t cur_ps_flush = 0u, cur_cs_flush = 0u;
    for (uint32_t i = 0u; i < chain.chunks[0].len_dw;) {
        const uint32_t hdr = ib_buf[i];
        CHECK((hdr >> 30) == 3u);
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t payload = ((hdr >> 16) & 0x3FFFu) + 1u;
        const uint32_t *p = &ib_buf[i + 1u];
        if (op == GM_NATIVE_PM4_OP_EVENT_WRITE && payload >= 1u) {
            const uint32_t ev = p[0] & 0x3Fu;
            if (ev == GM_NATIVE_EVENT_PS_PARTIAL_FLUSH) cur_ps_flush++;
            if (ev == GM_NATIVE_EVENT_CS_PARTIAL_FLUSH) cur_cs_flush++;
        } else if (op == GM_NATIVE_PM4_OP_RELEASE_MEM && payload >= 4u &&
                   (p[0] & 0x3Fu) == GM_NATIVE_EVENT_BOTTOM_OF_PIPE_TS &&
                   ((p[1] >> 29) & 7u) == 3u) {
            const uint64_t va = (uint64_t)(p[2] & 0xFFFFFFF8u) | ((uint64_t)p[3] << 32);
            ts_vas.push_back(va);
            order.push_back(1u);
            if (va == kTsMidVA) {
                ps_flushes_before_mid = cur_ps_flush;
                cs_flushes_before_mid = cur_cs_flush;
            } else if (va == kTsEndVA) {
                ps_flushes_before_end = cur_ps_flush;
                cs_flushes_before_end = cur_cs_flush;
            }
        } else if (op == GM_NATIVE_PM4_OP_DRAW_INDIRECT && payload >= 4u) {
            ind_vtx_off = p[1];
            ind_inst_off = p[2];
            order.push_back(2u);
        } else if (op == GM_NATIVE_PM4_OP_DRAW_INDEX_INDIRECT && payload >= 4u) {
            idx_vtx_off = p[1];
            idx_inst_off = p[2];
            order.push_back(3u);
        }
        i += 1u + payload;
    }
    const uint32_t exp_vtx_off = gm_native_gfx12_sh_reg_off(kGs4Reg);
    const uint32_t exp_inst_off = gm_native_gfx12_sh_reg_off(kGs5Reg);
    CHECK(ind_vtx_off == exp_vtx_off && ind_inst_off == exp_inst_off);
    CHECK(idx_vtx_off == exp_vtx_off && idx_inst_off == exp_inst_off);
    CHECK(ts_vas.size() == 3u && ts_vas[0] == kTsStartVA && ts_vas[1] == kTsMidVA && ts_vas[2] == kTsEndVA);
    CHECK(order.size() == 5u && order[0] == 1u && order[1] == 2u && order[2] == 1u && order[3] == 3u && order[4] == 1u);
    CHECK(ps_flushes_before_mid >= 1u && cs_flushes_before_mid >= 1u);
    CHECK(ps_flushes_before_end > ps_flushes_before_mid && cs_flushes_before_end > cs_flushes_before_mid);

    /* 3. Empty render pass with only start/end timestamps emits 2 valid RELEASE_MEM packets. */
    gm_native_gfx_ib_chain_init(&chain, 512u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, ib_buf.data(), 0x0000000201000000ull,
                                           static_cast<uint32_t>(ib_buf.size())));
    gm::native::NativeGfxRenderPassSpec empty_spec;
    empty_spec.validate_with_oracle = true;
    empty_spec.start_timestamps.push_back({kTsStartVA, false, false});
    empty_spec.end_timestamps.push_back({kTsEndVA, true, false});
    gm::native::NativeGfxSubmitResult empty_res;
    CHECK(gm::native::encode_gfx_render_pass(empty_spec, &pre, chain, empty_res));
    CHECK(empty_res.ok && empty_res.oracle.ts_release_mem_pkts == 2u);
    CHECK(empty_res.oracle.malformed_packets == 0u);

    /* 3b. endOfVertexSampleIndex emits VS_PARTIAL_FLUSH strictly before its timestamp
     *     (and NOT PS_PARTIAL_FLUSH), while endOfFragmentSampleIndex emits PS_PARTIAL_FLUSH
     *     (and NOT VS_PARTIAL_FLUSH). Also verify fail-closed 10-dw IB reserve for VS flush. */
    {
        std::vector<uint32_t> vs_tiny_buf(64u, 0xDEADBEEFu);
        gm_native_gfx_ib_chain_t vs_tiny_chain;
        gm_native_gfx_ib_chain_init(&vs_tiny_chain, 64u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&vs_tiny_chain, vs_tiny_buf.data(),
                                               0x0000000200000000ull,
                                               static_cast<uint32_t>(vs_tiny_buf.size())));
        vs_tiny_chain.chunks[0].len_dw = 55u; /* 9 dw free: 10-dw VS_PARTIAL_FLUSH + RELEASE_MEM must fail. */
        CHECK(!gm_native_gfx_emit_timestamp_sample_ex(&vs_tiny_chain, 0x0000000240000000ull,
                                                      false, false, true));
        CHECK(vs_tiny_chain.chunks[0].len_dw == 55u);
        CHECK(vs_tiny_buf[55] == 0xDEADBEEFu);

        const uint64_t kTsEndVertexVA = 0x0000000240000018ull;
        const uint64_t kTsEndFragVA   = 0x0000000240000020ull;
        gm_native_gfx_ib_chain_init(&chain, 512u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, ib_buf.data(), 0x0000000201000000ull,
                                               static_cast<uint32_t>(ib_buf.size())));
        gm::native::NativeGfxRenderPassSpec stage_spec;
        stage_spec.validate_with_oracle = true;
        stage_spec.start_timestamps.push_back({kTsStartVA, false, false, false});
        stage_spec.end_timestamps.push_back({kTsEndVertexVA, false, false, true});
        stage_spec.end_timestamps.push_back({kTsEndFragVA, true, false, false});
        gm::native::NativeGfxSubmitResult stage_res;
        CHECK(gm::native::encode_gfx_render_pass(stage_spec, &pre, chain, stage_res));
        CHECK(stage_res.ok && stage_res.oracle.ts_release_mem_pkts == 3u);
        CHECK(stage_res.oracle.malformed_packets == 0u);

        uint32_t vs_flushes = 0u, ps_flushes = 0u;
        uint32_t vs_before_start = 99u, ps_before_start = 99u;
        uint32_t vs_before_end_vtx = 99u, ps_before_end_vtx = 99u;
        uint32_t vs_before_end_frag = 99u, ps_before_end_frag = 99u;
        for (uint32_t i = 0u; i < chain.chunks[0].len_dw;) {
            const uint32_t hdr = ib_buf[i];
            CHECK((hdr >> 30) == 3u);
            const uint32_t op = (hdr >> 8) & 0xFFu;
            const uint32_t payload = ((hdr >> 16) & 0x3FFFu) + 1u;
            const uint32_t *p = &ib_buf[i + 1u];
            if (op == GM_NATIVE_PM4_OP_EVENT_WRITE && payload >= 1u) {
                const uint32_t ev = p[0] & 0x3Fu;
                if (ev == GM_NATIVE_EVENT_VS_PARTIAL_FLUSH) {
                    CHECK(((p[0] >> 8) & 0xFu) == 4u);
                    vs_flushes++;
                }
                if (ev == GM_NATIVE_EVENT_PS_PARTIAL_FLUSH) ps_flushes++;
            } else if (op == GM_NATIVE_PM4_OP_RELEASE_MEM && payload >= 4u &&
                       (p[0] & 0x3Fu) == GM_NATIVE_EVENT_BOTTOM_OF_PIPE_TS &&
                       ((p[1] >> 29) & 7u) == 3u) {
                const uint64_t va = (uint64_t)(p[2] & 0xFFFFFFF8u) | ((uint64_t)p[3] << 32);
                if (va == kTsStartVA) {
                    vs_before_start = vs_flushes;
                    ps_before_start = ps_flushes;
                } else if (va == kTsEndVertexVA) {
                    vs_before_end_vtx = vs_flushes;
                    ps_before_end_vtx = ps_flushes;
                } else if (va == kTsEndFragVA) {
                    vs_before_end_frag = vs_flushes;
                    ps_before_end_frag = ps_flushes;
                }
            }
            i += 1u + payload;
        }
        CHECK(vs_before_start == 0u && ps_before_start == 0u);
        CHECK(vs_before_end_vtx == 1u && ps_before_end_vtx == 0u);
        CHECK(vs_before_end_frag == 1u && ps_before_end_frag == 1u);
    }

    /* 4. VS/FS IFT bind validation and StageTableReuseCache invalidation on bind version bump. */
    uint64_t out_va = 0ull, out_len = 0ull;
    CHECK(gm::native::vft::validate_vft_bind_slot(0x0000000250000000ull, 64ull, 3u, 31u, out_va, out_len));
    CHECK(out_va == 0x0000000250000000ull && out_len == 64ull);
    CHECK(gm::native::vft::validate_vft_bind_slot(0ull, 0ull, 3u, 31u, out_va, out_len));
    CHECK(out_va == 0ull && out_len == 0ull);
    CHECK(!gm::native::vft::validate_vft_bind_slot(0x0000000250000000ull, 0ull, 3u, 31u, out_va, out_len));
    CHECK(!gm::native::vft::validate_vft_bind_slot(0x0000000250000004ull, 64ull, 3u, 31u, out_va, out_len));
    CHECK(!gm::native::vft::validate_vft_bind_slot(0x0000000250000000ull, 64ull, 31u, 31u, out_va, out_len));
    CHECK(!gm::native::vft::validate_vft_bind_slot((1ull << 50), 64ull, 3u, 31u, out_va, out_len));

    gm::native::StageTableReuseCache cache;
    uint64_t bind_ver = 1ull;
    cache.record(0xABCDull, bind_ver, 0x0000000260000000ull);
    CHECK(cache.can_reuse(0xABCDull, bind_ver));
    ++bind_ver; /* Simulates setVertex/FragmentIntersectionFunctionTable bumping _vsBindVer/_fsBindVer. */
    CHECK(!cache.can_reuse(0xABCDull, bind_ver));
    cache.record(0xABCDull, bind_ver, 0x0000000260002000ull);
    CHECK(cache.can_reuse(0xABCDull, bind_ver));
    return 0;
}

static int test_occlusion_zpass_done_multi_sku() {
    g_tests_run++;

    /* 1. Per-RB scratch sizing + fail-closed emitter checks. */
    CHECK(gm_native_occlusion_query_bytes(8u) == 128ull);
    CHECK(gm_native_occlusion_query_bytes(16u) == 256ull);
    CHECK(gm_native_occlusion_query_bytes(0u) == 0ull);
    CHECK(gm_native_occlusion_query_bytes(33u) == 0ull);

    std::vector<uint32_t> tiny_buf(64u, 0xDEADBEEFu);
    gm_native_gfx_ib_chain_t tiny_chain;
    gm_native_gfx_ib_chain_init(&tiny_chain, 64u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&tiny_chain, tiny_buf.data(), 0x0000000200000000ull,
                                           static_cast<uint32_t>(tiny_buf.size())));
    tiny_chain.chunks[0].len_dw = 62u; /* Only 2 dw free: 4-dw EVENT_WRITE must fail without write. */
    CHECK(!gm_native_gfx_emit_zpass_done(&tiny_chain, 0ull));
    CHECK(!gm_native_gfx_emit_zpass_done(&tiny_chain, 0x0000000240000004ull));
    CHECK(!gm_native_gfx_emit_zpass_done(&tiny_chain, (1ull << 50)));
    CHECK(!gm_native_gfx_emit_zpass_done(&tiny_chain, 0x0000000240000000ull));
    CHECK(tiny_chain.chunks[0].len_dw == 62u);
    CHECK(tiny_buf[62] == 0xDEADBEEFu);

    /* 2. Paired DB_COUNT_CONTROL + PIXEL_PIPE_STAT_DUMP begin/end across GFX1200 (8 RB) & GFX1201 (16 RB). */
    const struct {
        uint32_t chip;
        uint32_t num_se;
        uint32_t rb_count;
    } kSkus[] = {
        {GM_NATIVE_GC_12_0_0_NAVI44, 2u, 8u},
        {GM_NATIVE_GC_12_0_1_NAVI48, 4u, 16u},
    };
    for (const auto &sku : kSkus) {
        std::vector<uint32_t> ib_buf(8192u, 0u);
        gm_native_gfx_ib_chain_t chain;
        gm_native_gfx_ib_chain_init(&chain, 512u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, ib_buf.data(), 0x0000000201000000ull,
                                               static_cast<uint32_t>(ib_buf.size())));
        gm_native_gpu_profile_t prof = {};
        CHECK(gm_native_gpu_profile_from_geometry(&prof, sku.chip, sku.num_se, sku.num_se * 16u));
        gm_native_gfx12_preamble_config_t pre = {};
        pre.gpu_profile = prof;
        pre.attr_ring_va = 0x0000000100000000ull;
        pre.address32_hi = 0x00000001u;
        pre.border_color_va = 0x0000000110010000ull;
        pre.max_render_backends = sku.rb_count;
        pre.wa = gm_native_gfx12_default_wa_config(2680u);

        const uint64_t q0_va = 0x0000000245000000ull;
        const uint64_t q1_va = q0_va + gm_native_occlusion_query_bytes(sku.rb_count);

        gm::native::NativeGfxRenderPassSpec spec;
        spec.screen_scissor = {0u, 0u, 128u, 128u};
        spec.initial_viewport = {0.0f, 0.0f, 128.0f, 128.0f, 0.0f, 1.0f, true};
        spec.initial_scissor = {0u, 0u, 128u, 128u};
        spec.initial_raster = gm_native_gfx_default_metal_raster_state();
        spec.initial_depth_stencil.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
        spec.initial_depth_stencil.early_z_enable = true;
        spec.initial_pipeline = make_basic_pipeline(false);
        spec.validate_with_oracle = true;
        gm_native_gfx_color_target_t rt = {};
        rt.enabled = true;
        rt.gpu_va = 0x0000000210000000ull;
        rt.format = GM_NATIVE_FMT_RGBA8_UNORM;
        rt.width = 128u; rt.height = 128u; rt.depth = 1u; rt.sample_count = 1u; rt.swizzle_mode = 3u;
        rt.blend.write_mask = 0xFu;
        spec.color_targets.push_back(rt);

        auto add_occ = [&](gm::native::NativeGfxDrawKind k, uint64_t va) {
            gm::native::NativeGfxDrawCall c;
            c.kind = k;
            c.occlusion_va = va;
            spec.draws.push_back(c);
        };
        auto add_tri = [&]() {
            gm::native::NativeGfxDrawCall d;
            d.kind = gm::native::NativeGfxDrawKind::Auto;
            d.prim_type = GM_NATIVE_PRIM_TRILIST;
            d.vertex_count = 3u;
            d.instance_count = 1u;
            spec.draws.push_back(d);
        };
        add_occ(gm::native::NativeGfxDrawKind::OcclusionBegin, q0_va);
        add_tri();
        add_occ(gm::native::NativeGfxDrawKind::OcclusionEnd, q0_va);
        add_occ(gm::native::NativeGfxDrawKind::OcclusionBegin, q1_va);
        add_tri();
        add_occ(gm::native::NativeGfxDrawKind::OcclusionEnd, q1_va);

        gm::native::NativeGfxSubmitResult res;
        CHECK(gm::native::encode_gfx_render_pass(spec, &pre, chain, res));
        CHECK(res.ok && res.oracle.malformed_packets == 0u && res.oracle.out_of_range_regs == 0u);
        CHECK(res.oracle.zpass_done_pkts == 4u);
        CHECK(res.oracle.last_zpass_va == q1_va + 8ull);
        CHECK(res.oracle.db_count_control == 0u); /* Restored off after final OcclusionEnd */
        CHECK(res.oracle.acquire_host_pkts == 1u);

        /* Walk raw PM4 to verify exact begin/end VA pairs and DB_COUNT_CONTROL transitions. */
        std::vector<uint64_t> zvas;
        std::vector<uint32_t> dcc_vals;
        for (uint32_t i = 0u; i < chain.chunks[0].len_dw;) {
            const uint32_t hdr = ib_buf[i];
            const uint32_t op = (hdr >> 8) & 0xFFu;
            const uint32_t payload = ((hdr >> 16) & 0x3FFFu) + 1u;
            const uint32_t *p = &ib_buf[i + 1u];
            if (op == GM_NATIVE_PM4_OP_EVENT_WRITE && payload == 3u &&
                (p[0] & 0x3Fu) == GM_NATIVE_EVENT_PIXEL_PIPE_STAT_DUMP &&
                ((p[0] >> 8) & 0xFu) == 1u) {
                zvas.push_back((uint64_t)p[1] | ((uint64_t)p[2] << 32));
            } else if (op == GM_NATIVE_PM4_OP_SET_CONTEXT_REG && payload == 2u) {
                const uint32_t reg_addr = GM_NATIVE_GFX12_CONTEXT_REG_BASE + (p[0] << 2);
                if (reg_addr == GM_NATIVE_R_028060_DB_COUNT_CONTROL) {
                    dcc_vals.push_back(p[1]);
                }
            } else if (op == GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS && payload >= 2u && (payload & 1u) == 0u) {
                for (uint32_t k = 0u; k < payload; k += 2u) {
                    const uint32_t reg_addr = GM_NATIVE_GFX12_CONTEXT_REG_BASE + (p[k] << 2);
                    if (reg_addr == GM_NATIVE_R_028060_DB_COUNT_CONTROL) {
                        dcc_vals.push_back(p[k + 1u]);
                    }
                }
            }
            i += 1u + payload;
        }
        CHECK(zvas.size() == 4u &&
              zvas[0] == q0_va && zvas[1] == q0_va + 8ull &&
              zvas[2] == q1_va && zvas[3] == q1_va + 8ull);
        CHECK(dcc_vals.size() == 5u && /* preamble 0, q0 ON, q0 0, q1 ON, q1 0 */
              dcc_vals[0] == 0u &&
              dcc_vals[1] == GM_NATIVE_DB_COUNT_CONTROL_GFX12_OCCLUSION_ON &&
              dcc_vals[2] == 0u &&
              dcc_vals[3] == GM_NATIVE_DB_COUNT_CONTROL_GFX12_OCCLUSION_ON &&
              dcc_vals[4] == 0u);
    }
    return 0;
}

int test_vertex_amp_and_msaa_sample_locations() {
    ++g_tests_run;

    /* 1. StageTableReuseCache distinguishes amp_id=0 vs amp_id=1. */
    gm::native::StageTableReuseCache st_cache;
    st_cache.record(0x100ull, 7ull, 0x0000000200001000ull, 0u);
    CHECK(st_cache.can_reuse(0x100ull, 7ull, 0u));
    CHECK(!st_cache.can_reuse(0x100ull, 7ull, 1u));
    st_cache.record(0x100ull, 7ull, 0x0000000200002000ull, 1u);
    CHECK(st_cache.can_reuse(0x100ull, 7ull, 1u));
    CHECK(!st_cache.can_reuse(0x100ull, 7ull, 0u));

    /* 4. Per-draw renderTargetArrayIndexOffset PM4 (CB_COLOR0_VIEW + DB_DEPTH_VIEW) & restore. */
    {
        std::vector<uint32_t> ib_buf(8192u, 0u);
        gm_native_gfx_ib_chain_t chain;
        gm_native_gfx_ib_chain_init(&chain, 64u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, ib_buf.data(), 0x0000000201000000ull,
                                               static_cast<uint32_t>(ib_buf.size())));
        gm::native::NativeGfxRenderPassSpec spec;
        spec.emit_preamble = false;
        spec.emit_host_end_barrier = false;
        spec.screen_scissor = {0u, 0u, 64u, 64u};
        spec.initial_viewport = {0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f, true};
        spec.initial_scissor = {0u, 0u, 64u, 64u};
        spec.initial_raster = gm_native_gfx_default_metal_raster_state();
        spec.initial_depth_stencil.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
        spec.initial_depth_stencil.early_z_enable = true;
        spec.initial_pipeline = make_basic_pipeline(false);

        gm_native_gfx_color_target_t rt = {};
        rt.enabled = true;
        rt.gpu_va = 0x0000000210000000ull;
        rt.format = GM_NATIVE_FMT_RGBA8_UNORM;
        rt.width = 64u; rt.height = 64u; rt.depth = 1u; rt.sample_count = 1u; rt.swizzle_mode = 3u;
        rt.slice_start = 0u; rt.slice_max = 3u;
        rt.blend.write_mask = 0xFu;
        spec.color_targets.push_back(rt);

        spec.has_depth_target = true;
        spec.depth_target.z_gpu_va = 0x0000000220000000ull;
        spec.depth_target.format = GM_NATIVE_FMT_DEPTH32F_S8;
        spec.depth_target.stencil_gpu_va = 0x0000000221000000ull;
        spec.depth_target.s_swizzle_mode = 3u;
        spec.depth_target.width = 64u; spec.depth_target.height = 64u;
        spec.depth_target.sample_count = 1u; spec.depth_target.z_swizzle_mode = 3u;
        spec.depth_target.slice_start = 0u; spec.depth_target.slice_max = 3u;

        gm::native::NativeGfxDrawCall d0{};
        d0.kind = gm::native::NativeGfxDrawKind::Auto;
        d0.prim_type = GM_NATIVE_PRIM_TRILIST;
        d0.vertex_count = 3u; d0.instance_count = 1u;
        gm::native::NativeGfxDrawCall d1 = d0;
        d1.has_rt_slice_offset = true; d1.rt_slice_offset = 2u;
        gm::native::NativeGfxDrawCall d2 = d0; /* restores slice_offset back to 0 */
        spec.draws = {d0, d1, d2};

        gm::native::NativeGfxSubmitResult res;
        CHECK(gm::native::encode_gfx_render_pass(spec, nullptr, chain, res));
        std::vector<uint32_t> cb_views, db_views;
        for (uint32_t i = 0u; i < chain.chunks[0].len_dw; ) {
            const uint32_t hdr = ib_buf[i];
            if ((hdr >> 30) != 3u) break;
            const uint32_t op = (hdr >> 8) & 0xFFu;
            const uint32_t cnt = ((hdr >> 16) & 0x3FFFu) + 1u;
            if (op == GM_NATIVE_PM4_OP_SET_CONTEXT_REG && cnt >= 2u) {
                const uint32_t base_off = ib_buf[i + 1u];
                for (uint32_t j = 0u; j + 1u < cnt; ++j) {
                    const uint32_t addr = GM_NATIVE_GFX12_CONTEXT_REG_BASE + ((base_off + j) << 2u);
                    if (addr == GM_NATIVE_R_CB_COLOR0_VIEW) cb_views.push_back(ib_buf[i + 2u + j]);
                    if (addr == GM_NATIVE_R_028004_DB_DEPTH_VIEW) db_views.push_back(ib_buf[i + 2u + j]);
                }
            }
            i += 1u + cnt;
        }
        CHECK(cb_views.size() >= 3u && db_views.size() >= 3u);
        CHECK((cb_views[0] & 0x3FFFu) == 0u && (cb_views[1] & 0x3FFFu) == 2u &&
              (cb_views[2] & 0x3FFFu) == 0u);
        CHECK((db_views[0] & 0x3FFFu) == 0u && (db_views[1] & 0x3FFFu) == 2u &&
              (db_views[2] & 0x3FFFu) == 0u);

        /* Out-of-bounds renderTargetArrayIndexOffset fails closed. */
        gm::native::NativeGfxRenderPassSpec bad_spec = spec;
        bad_spec.draws[1].rt_slice_offset = 4u;
        gm_native_gfx_ib_chain_init(&chain, 64u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, ib_buf.data(), 0x0000000201000000ull,
                                               static_cast<uint32_t>(ib_buf.size())));
        CHECK(!gm::native::encode_gfx_render_pass(bad_spec, nullptr, chain, res));
    }

    /* 5. MSAA 1x/2x/4x/8x PA_SC_CENTROID_PRIORITY_0/1 & PA_SC_AA_SAMPLE_LOCS_X0Y0_* bit-exact check. */
    struct SamplePos { float x; float y; };
    static const SamplePos kPos2x[2] = {{0.25f, 0.25f}, {-0.25f, -0.25f}};
    static const SamplePos kPos4x[4] = {
        {-0.125f, -0.375f}, {0.375f, -0.125f}, {-0.375f, 0.125f}, {0.125f, 0.375f},
    };
    static const SamplePos kPos8x[8] = {
        {0.0625f, -0.1875f}, {-0.0625f, 0.1875f}, {0.3125f, 0.0625f}, {-0.1875f, -0.3125f},
        {-0.3125f, 0.3125f}, {-0.4375f, -0.0625f}, {0.1875f, 0.4375f}, {0.4375f, -0.4375f},
    };
    auto decode_s4 = [](uint32_t w, uint32_t shift) -> float {
        int32_t v = static_cast<int32_t>((w >> shift) & 0xFu);
        if (v >= 8) v -= 16;
        return static_cast<float>(v) / 16.0f;
    };
    const struct { uint32_t sc; uint64_t exp_centroid; const SamplePos *exp; } kMsaaCases[4] = {
        {1u, 0x0000000000000000ull, nullptr},
        {2u, 0x1010101010101010ull, kPos2x},
        {4u, 0x3210321032103210ull, kPos4x},
        {8u, 0x7654321076543210ull, kPos8x},
    };
    for (const auto &mc : kMsaaCases) {
        std::vector<uint32_t> ib_buf(256u, 0u);
        gm_native_gfx_ib_chain_t chain;
        gm_native_gfx_ib_chain_init(&chain, 64u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, ib_buf.data(), 0x0000000201000000ull,
                                               static_cast<uint32_t>(ib_buf.size())));
        gm_native_gfx_encoder_t enc;
        gm_native_gfx_encoder_init(&enc, &chain, nullptr, nullptr);
        CHECK(gm_native_gfx_encoder_set_msaa_state(&enc, mc.sc));
        uint32_t locs[2] = {0u, 0u};
        uint32_t cent[2] = {0u, 0u};
        bool got0 = false, got1 = false, got_c0 = false, got_c1 = false;
        auto record_reg = [&](uint32_t addr, uint32_t val) {
            if (addr == GM_NATIVE_R_028BF8_PA_SC_AA_SAMPLE_LOCS_X0Y0_0) {
                locs[0] = val; got0 = true;
            } else if (addr == GM_NATIVE_R_028BF8_PA_SC_AA_SAMPLE_LOCS_X0Y0_0 + 4u) {
                locs[1] = val; got1 = true;
            } else if (addr == GM_NATIVE_R_028BF0_PA_SC_CENTROID_PRIORITY_0) {
                cent[0] = val; got_c0 = true;
            } else if (addr == GM_NATIVE_R_028BF0_PA_SC_CENTROID_PRIORITY_0 + 4u) {
                cent[1] = val; got_c1 = true;
            }
        };
        for (uint32_t i = 0u; i < chain.chunks[0].len_dw; ) {
            const uint32_t hdr = ib_buf[i];
            if ((hdr >> 30) != 3u) break;
            const uint32_t op = (hdr >> 8) & 0xFFu;
            const uint32_t cnt = ((hdr >> 16) & 0x3FFFu) + 1u;
            if (op == GM_NATIVE_PM4_OP_SET_CONTEXT_REG && cnt >= 2u) {
                const uint32_t base_off = ib_buf[i + 1u];
                for (uint32_t j = 0u; j + 1u < cnt; ++j) {
                    record_reg(GM_NATIVE_GFX12_CONTEXT_REG_BASE + ((base_off + j) << 2u),
                               ib_buf[i + 2u + j]);
                }
            } else if (op == GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS && (cnt & 1u) == 0u) {
                for (uint32_t j = 0u; j < cnt; j += 2u) {
                    record_reg(GM_NATIVE_GFX12_CONTEXT_REG_BASE + (ib_buf[i + 1u + j] << 2u),
                               ib_buf[i + 2u + j]);
                }
            }
            i += 1u + cnt;
        }
        CHECK(got_c0 && got_c1);
        CHECK((static_cast<uint64_t>(cent[0]) | (static_cast<uint64_t>(cent[1]) << 32)) ==
              mc.exp_centroid);
        CHECK(got0 && (mc.sc != 8u || got1));
        if (mc.exp) {
            for (uint32_t si = 0u; si < mc.sc; ++si) {
                const uint32_t w = locs[si / 4u];
                const uint32_t sh = (si % 4u) * 8u;
                CHECK(decode_s4(w, sh) == mc.exp[si].x);
                CHECK(decode_s4(w, sh + 4u) == mc.exp[si].y);
            }
        }
    }
    return 0;
}

struct RegCapture {
    std::vector<uint32_t> buf = std::vector<uint32_t>(512u, 0u);
    gm_native_gfx_ib_chain_t chain{};
    gm_native_gfx_encoder_t enc{};
    gm_native_gfx_ib_oracle_t oracle{};
    RegCapture() {
        gm_native_gfx_ib_chain_init(&chain, 512u);
        gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000152000000ull,
                                         static_cast<uint32_t>(buf.size()));
        gm_native_gfx_encoder_init(&enc, &chain, nullptr, nullptr);
    }
    bool parse() {
        return gm_native_gfx_ib_chain_finalize(&chain, false) && gm_native_oracle_parse_chain(&oracle, &chain);
    }
    uint32_t reg(uint32_t addr) const {
        uint32_t v = 0xDEADBEEFu;
        return gm_native_oracle_get_reg(&oracle, addr, &v) ? v : 0xDEADBEEFu;
    }
};

static int test_programmed_sample_positions(void) {
    ++g_tests_run;
    gm_native_gfx_sample_positions_t p;
    const float ok4[8] = {0.0f, 0.0f, 0.9375f, 0.0f, 0.5f, 0.5625f, 0.0f, 0.9375f};
    CHECK(gm_native_gfx_sample_positions_init(&p, nullptr, 0u, 4u) && p.count == 0u);
    CHECK(!gm_native_gfx_sample_positions_init(&p, ok4, 4u, 2u));
    CHECK(!gm_native_gfx_sample_positions_init(&p, ok4, 3u, 3u));
    const float edge[2] = {1.0f, 0.5f}, below[2] = {0.5f, -0.01f}, nan[2] = {NAN, 0.5f};
    CHECK(!gm_native_gfx_sample_positions_init(&p, edge, 1u, 1u));
    CHECK(!gm_native_gfx_sample_positions_init(&p, below, 1u, 1u));
    CHECK(!gm_native_gfx_sample_positions_init(&p, nan, 1u, 1u));

    CHECK(gm_native_gfx_sample_positions_init(&p, ok4, 4u, 4u));
    RegCapture four;
    CHECK(gm_native_gfx_encoder_set_msaa_state_ex(&four.enc, 4u, &p));
    CHECK(four.parse());
    /* (-8,-8) (7,-8) (0,1) (-8,7), one byte per sample with x in the low half. */
    const uint32_t locs = 0x78108788u;
    for (uint32_t px = 0u; px < 4u; ++px)
        CHECK(four.reg(GM_NATIVE_R_028BF8_PA_SC_AA_SAMPLE_LOCS_X0Y0_0 + px * 0x10u) == locs);
    /* Sample 2 is closest to the center; 1 and 3 tie and keep their order. */
    CHECK(four.reg(GM_NATIVE_R_028BF0_PA_SC_CENTROID_PRIORITY_0) == 0x03120312u);
    CHECK(four.reg(GM_NATIVE_R_028C5C_PA_SC_SAMPLE_PROPERTIES) == 8u);

    /* One sample moves away from the center only while the multisample rasterizer runs. */
    const float ok1[2] = {0.25f, 0.75f};
    CHECK(gm_native_gfx_sample_positions_init(&p, ok1, 1u, 1u));
    RegCapture one;
    CHECK(gm_native_gfx_encoder_set_msaa_state_ex(&one.enc, 1u, &p));
    CHECK(one.enc.pass_msaa_enable);
    CHECK(one.parse());
    CHECK((one.reg(GM_NATIVE_R_028BF8_PA_SC_AA_SAMPLE_LOCS_X0Y0_0) & 0xFFu) == 0x4Cu);
    CHECK((one.reg(GM_NATIVE_R_028A48_PA_SC_MODE_CNTL_0) & 1u) == 1u);
    /* The standard positions the shader sees are the ones the registers hold. */
    for (uint32_t n = 1u; n <= 8u; n *= 2u) {
        CHECK(gm_native_gfx_sample_positions_init(&p, gm_native_gfx_default_sample_positions(n)[0], n, n));
        RegCapture a, b;
        CHECK(gm_native_gfx_encoder_set_msaa_state_ex(&a.enc, n, &p) && a.parse());
        CHECK(gm_native_gfx_encoder_set_msaa_state(&b.enc, n) && b.parse());
        for (uint32_t r = 0u; r < (n == 8u ? 2u : 1u); ++r)
            CHECK(a.reg(GM_NATIVE_R_028BF8_PA_SC_AA_SAMPLE_LOCS_X0Y0_0 + r * 4u) ==
                  b.reg(GM_NATIVE_R_028BF8_PA_SC_AA_SAMPLE_LOCS_X0Y0_0 + r * 4u));
        CHECK(a.reg(GM_NATIVE_R_028C5C_PA_SC_SAMPLE_PROPERTIES) == b.reg(GM_NATIVE_R_028C5C_PA_SC_SAMPLE_PROPERTIES));
    }
    return 0;
}

static int test_depth_bounds_and_pool_append(void) {
    ++g_tests_run;
    gm_native_gfx_depth_stencil_state_t ds = {};
    ds.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
    RegCapture off, on;
    CHECK(gm_native_gfx_encoder_set_depth_stencil_state(&off.enc, &ds) && off.parse());
    ds.depth_bounds_enable = true;
    ds.depth_bounds_min = 0.25f;
    ds.depth_bounds_max = 0.5f;
    CHECK(gm_native_gfx_encoder_set_depth_stencil_state(&on.enc, &ds) && on.parse());
    CHECK((on.reg(0x28070u) ^ off.reg(0x28070u)) == 1u << 3);
    CHECK(on.reg(0x28050u) == 0x3E800000u && on.reg(0x28054u) == 0x3F000000u);
    gm_native_gfx_depth_stencil_state_t other = ds;
    other.depth_bounds_max = 0.75f;
    CHECK(gm::native::depth_stencil_equal(ds, ds) && !gm::native::depth_stencil_equal(ds, other));

    /* DB_SHADER_CONTROL is part of depth-state identity: changing only the
     * compiler handoff bits must dirty the depth state for the next draw. */
    gm_native_gfx_depth_stencil_state_t db_a = {};
    db_a.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
    db_a.db_shader_control = GM_NATIVE_DB_SC_Z_ORDER(GM_NATIVE_DB_SC_Z_ORDER_EARLY_Z_THEN_LATE_Z);
    gm_native_gfx_depth_stencil_state_t db_b = db_a;
    db_b.db_shader_control = GM_NATIVE_DB_SC_Z_ORDER(GM_NATIVE_DB_SC_Z_ORDER_LATE_Z);
    gm::native::RenderDirtyStateTracker tracker;
    gm_native_gfx_viewport_t vp = {};
    gm_native_gfx_scissor_t sc = {};
    gm_native_gfx_raster_state_t rs = {};
    gm_native_gfx_blend_state_t blends[GM_NATIVE_MAX_COLOR_TARGETS] = {};
    const float blend_const[4] = {};
    (void)tracker.diff_draw(1u, vp, sc, rs, db_a, false, blend_const, 0u, blends);
    const uint32_t dirty = tracker.diff_draw(1u, vp, sc, rs, db_b,
                                             false, blend_const, 0u, blends);
    CHECK((dirty & gm::native::kRenderDirtyDepthStencil) != 0u);

    gm::native::FlatSlicePool<int> a, b;
    auto ra = a.begin_slice(), rb = b.begin_slice();
    a.push(1, ra);
    a.push(2, ra);
    b.push(3, rb);
    rb.offset += a.append(b);
    CHECK(a.size() == 3u && a.slice_data(ra)[1] == 2 && a.slice_count(rb) == 1u && a.slice_data(rb)[0] == 3);
    return 0;
}

static int test_pixel_shader_side_effects(void) {
    ++g_tests_run;
    auto control = [](const gm_native_gfx_pipeline_state_t &pso) {
        gm_native_gfx_depth_stencil_state_t ds = {};
        ds.depth_test_enable = true;
        ds.early_z_enable = true;
        gm_native_gfx_ds_from_pipeline(&ds, &pso);
        RegCapture c;
        if (!gm_native_gfx_encoder_set_depth_stencil_state(&c.enc, &ds) || !c.parse()) return 0u;
        return c.reg(GM_NATIVE_R_02806C_DB_SHADER_CONTROL);
    };
    const uint32_t order = GM_NATIVE_DB_SC_Z_ORDER(3u);
    const uint32_t exec = GM_NATIVE_DB_SC_EXEC_ON_HIER_FAIL | GM_NATIVE_DB_SC_EXEC_ON_NOOP;
    auto pso = make_basic_pipeline(false);
    pso.raster_samples = 4u;
    uint32_t v = control(pso);
    CHECK((v & exec) == 0u && (v & GM_NATIVE_DB_SC_DEPTH_BEFORE_SHADER) != 0u);

    pso.ps_writes_memory = true;
    v = control(pso);
    CHECK((v & exec) == exec && (v & (order | GM_NATIVE_DB_SC_DEPTH_BEFORE_SHADER)) == 0u);
    pso.ps_early_fragment_tests = true;
    v = control(pso);
    CHECK((v & order) != 0u && (v & GM_NATIVE_DB_SC_DEPTH_BEFORE_SHADER) != 0u);

    pso.ps_ordered = true;
    v = control(pso);
    CHECK((v & 0x1E010000u) == 0x02010000u);
    pso.ps_ordered_per_sample = true;
    CHECK((control(pso) & 0x1E010000u) == 0x0A010000u);

    /* The cache stores the same facts. */
    gm_native_gfx_pipeline_state_t restored = {};
    gm_native_gfx_unpack_ps_flags(&restored, gm_native_gfx_pack_ps_flags(&pso));
    CHECK(gm_native_gfx_pack_ps_flags(&restored) == gm_native_gfx_pack_ps_flags(&pso));
    CHECK(restored.ps_writes_memory && restored.ps_ordered && !restored.ps_uses_discard);

    /* Without attachments the ordered shader still announces its empty export. */
    std::memset(&pso.spi_shader_col_format, 0, sizeof(pso.spi_shader_col_format));
    pso.spi_shader_z_format = 0u;
    RegCapture c;
    CHECK(gm_native_gfx_encoder_set_pipeline(&c.enc, &pso) && c.parse());
    CHECK(c.reg(GM_NATIVE_R_028654_SPI_SHADER_COL_FORMAT) == 1u);
    CHECK(c.reg(GM_NATIVE_R_028854_CB_SHADER_MASK) == 0u);
    pso.ps_ordered = false;
    RegCapture plain;
    CHECK(gm_native_gfx_encoder_set_pipeline(&plain.enc, &pso) && plain.parse());
    CHECK(plain.reg(GM_NATIVE_R_028654_SPI_SHADER_COL_FORMAT) == 0u);
    return 0;
}

static int test_guard_band_of_wide_primitives(void) {
    ++g_tests_run;
    gm_native_gfx_viewport_t vp = {0.0f, 0.0f, 512.0f, 256.0f, 0.0f, 1.0f, true};
    auto as_float = [](uint32_t u) { float f; std::memcpy(&f, &u, 4u); return f; };
    RegCapture c;
    CHECK(gm_native_gfx_encoder_set_viewport(&c.enc, 0u, &vp));
    CHECK(gm_native_gfx_encoder_set_prim_extent(&c.enc, 1024.0f));
    CHECK(c.parse());
    const uint32_t gb = GM_NATIVE_R_02842C_PA_CL_GB_VERT_CLIP_ADJ;
    CHECK(as_float(c.reg(gb + 4u)) == 1.0f + 1024.0f / 256.0f);
    CHECK(as_float(c.reg(gb + 12u)) == 1.0f + 1024.0f / 512.0f);
    CHECK(gm_native_gfx_encoder_set_prim_extent(&c.enc, 0.0f));
    RegCapture tri;
    CHECK(gm_native_gfx_encoder_set_viewport(&tri.enc, 0u, &vp) && tri.parse());
    CHECK(as_float(tri.reg(gb + 4u)) == 1.0f && as_float(tri.reg(gb + 12u)) == 1.0f);
    return 0;
}

} // namespace

/* An indirect command buffer's expander runs inside the render IB: it drains itself and
 * makes the PFP wait before the packet that executes its output can be fetched. */
static int test_icb_expander_is_ordered_in_the_render_ib() {
    std::vector<uint32_t> words(1024u, 0u);
    gm_native_gfx_ib_chain_t chain;
    gm_native_gfx_ib_chain_init(&chain, 256u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, words.data(), 0x0000000120000000ull, 1024u));
    gm_native_compute_dispatch_t dispatch = {};
    dispatch.code_va = 0x0000000180000000ull;
    dispatch.wave_size = 64u;
    dispatch.num_user_sgprs = 4u;
    for (uint32_t i = 0u; i < 3u; ++i) dispatch.threads[i] = dispatch.groups[i] = 1u;
    CHECK(gm_native_gfx_emit_icb_expander(&chain, &dispatch));

    const uint32_t len = gm_native_gfx_ib_active(&chain)->len_dw;
    uint32_t drains_before = 0u, drains_after = 0u, dispatches = 0u, pfp_gcr = 0u;
    for (uint32_t at = 0u; at < len;) {
        CHECK((words[at] >> 30) == 3u);
        const uint32_t op = (words[at] >> 8) & 0xFFu;
        if (op == GM_NATIVE_PM4_OP_DISPATCH_DIRECT) ++dispatches;
        if (op == GM_NATIVE_PM4_OP_EVENT_WRITE && (words[at + 1u] & 0x3Fu) == GM_NATIVE_EVENT_CS_PARTIAL_FLUSH)
            ++(dispatches ? drains_after : drains_before);
        if (op == GM_NATIVE_PM4_OP_ACQUIRE_MEM && dispatches &&
            words[at + 1u] == GM_NATIVE_ACQUIRE_ENGINE_PFP)
            pfp_gcr = words[at + 7u];
        at += ((words[at] >> 16) & 0x3FFFu) + 2u;
    }
    CHECK(dispatches == 1u);
    CHECK(drains_before == 1u && drains_after == 1u);
    CHECK((pfp_gcr & GM_NATIVE_GCR_GL2_WB) != 0u);
    return 0;
}

static int test_radv_gfx12_sx_hisz_db_override_parity() {
    ++g_tests_run;
    /* 1. SX_PS_DOWNCONVERT / SX_BLEND_OPT_EPSILON / SX_BLEND_OPT_CONTROL:
     * sRGB formats must never set blend-opt epsilon; UNORM/10-bit/16-bit/R32/A8 match Mesa ac_formats.c. */
    uint32_t dc = 0u, eps = 0u, opt = 0u;
    gm_native_gfx_sx_mrt_params(GM_NATIVE_FMT_RGBA8_UNORM, &dc, &eps, &opt);
    CHECK(dc == 5u && eps == 6u && opt == 0u);
    gm_native_gfx_sx_mrt_params(GM_NATIVE_FMT_BGRA8_SRGB, &dc, &eps, &opt);
    CHECK(dc == 5u && eps == 0u && opt == 0u);
    gm_native_gfx_sx_mrt_params(GM_NATIVE_FMT_RGBA8_SRGB, &dc, &eps, &opt);
    CHECK(dc == 5u && eps == 0u && opt == 0u);
    gm_native_gfx_sx_mrt_params(GM_NATIVE_FMT_A8_UNORM, &dc, &eps, &opt);
    CHECK(dc == 5u && eps == 6u && opt == 1u);
    /* RGB10A2/BGR10A2: compiler exports SPI_SHADER_32_ABGR (not FP16/INT16), so SX must stay NO_CONVERSION (0). */
    gm_native_gfx_sx_mrt_params(GM_NATIVE_FMT_RGB10A2_UNORM, &dc, &eps, &opt);
    CHECK(dc == 0u && eps == 0u && opt == 0u);
    gm_native_gfx_sx_mrt_params(GM_NATIVE_FMT_BGR10A2_UNORM, &dc, &eps, &opt);
    CHECK(dc == 0u && eps == 0u && opt == 0u);
    gm_native_gfx_sx_mrt_params(GM_NATIVE_FMT_RGBA16_FLOAT, &dc, &eps, &opt);
    CHECK(dc == 0u && eps == 0u && opt == 0u);
    gm_native_gfx_sx_mrt_params(GM_NATIVE_FMT_R32_FLOAT, &dc, &eps, &opt);
    CHECK(dc == 1u && eps == 0u && opt == 2u);
    gm_native_gfx_sx_mrt_params(static_cast<gm_native_gfx_format_t>(65u) /* RG16Float */, &dc, &eps, &opt);
    CHECK(dc == 9u && eps == 0u && opt == 2u);
    gm_native_gfx_sx_mrt_params(static_cast<gm_native_gfx_format_t>(92u) /* RG11B10Float */, &dc, &eps, &opt);
    CHECK(dc == 3u && eps == 0u && opt == 2u);
    gm_native_gfx_sx_mrt_params(static_cast<gm_native_gfx_format_t>(93u) /* RGB9E5Float */, &dc, &eps, &opt);
    CHECK(dc == 11u && eps == 0u && opt == 2u);

    /* 2. PA_SC_HISZ_CONTROL mirrors DB_SHADER_CONTROL.CONSERVATIVE_Z_EXPORT (bits 13:14 -> 3:4). */
    CHECK(gm_native_gfx_pa_sc_hisz_control(0u) == GM_NATIVE_PA_SC_HISZ_CONTROL_MIN_ROUND);
    CHECK(gm_native_gfx_pa_sc_hisz_control(1u << 13u) == (GM_NATIVE_PA_SC_HISZ_CONTROL_MIN_ROUND | (1u << 3u)));
    CHECK(gm_native_gfx_pa_sc_hisz_control(2u << 13u) == (GM_NATIVE_PA_SC_HISZ_CONTROL_MIN_ROUND | (2u << 3u)));

    /* 3. DB_RENDER_OVERRIDE.FORCE_STENCIL_VALID only fires on MSAA stencil with pass != depth_fail. */
    gm_native_gfx_depth_stencil_state_t ds = {};
    ds.stencil_enable = true;
    ds.front_stencil.pass_op = GM_NATIVE_STENCIL_REPLACE;
    ds.front_stencil.depth_fail_op = GM_NATIVE_STENCIL_KEEP;
    CHECK(gm_native_gfx_db_render_override(false, &ds) == GM_NATIVE_DB_RENDER_OVERRIDE_FORCE_STENCIL_READ);
    CHECK(gm_native_gfx_db_render_override(true, &ds) ==
          (GM_NATIVE_DB_RENDER_OVERRIDE_FORCE_STENCIL_READ | GM_NATIVE_DB_RENDER_OVERRIDE_FORCE_STENCIL_VALID));
    ds.front_stencil.depth_fail_op = GM_NATIVE_STENCIL_REPLACE;
    CHECK(gm_native_gfx_db_render_override(true, &ds) == GM_NATIVE_DB_RENDER_OVERRIDE_FORCE_STENCIL_READ);

    /* 4. set_color_targets must NEVER overwrite RGBA16Float/RGBA32Float/BGR10A2 MRT0 with SX_RT_EXPORT_32_R (1);
     *    only depth-only passes (!any_enabled) use the SX_RT_EXPORT_32_R fallback. */
    auto check_sx_downconvert = [](const gm_native_gfx_color_target_t *rts, uint32_t cnt,
                                   uint32_t expect_dc, uint32_t expect_eps) -> bool {
        uint32_t ib[256] = {};
        gm_native_gfx_ib_chain_t chain;
        gm_native_gfx_ib_chain_init(&chain, 0u);
        if (!gm_native_gfx_ib_chain_add_chunk(&chain, ib, 0x100000000ull, 256u))
            return false;
        gm_native_gfx_encoder_t enc;
        gm_native_gfx_encoder_init(&enc, &chain, nullptr, nullptr);
        if (!gm_native_gfx_encoder_set_color_targets(&enc, rts, cnt))
            return false;
        if (!gm_native_gfx_ib_chain_finalize(&chain, false))
            return false;
        gm_native_gfx_ib_oracle_t oracle;
        if (!gm_native_oracle_parse_chain(&oracle, &chain))
            return false;
        uint32_t got_dc = 0xDEADBEEFu, got_eps = 0xDEADBEEFu;
        return gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028754_SX_PS_DOWNCONVERT, &got_dc) &&
               gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028758_SX_BLEND_OPT_EPSILON, &got_eps) &&
               got_dc == expect_dc && got_eps == expect_eps;
    };
    gm_native_gfx_color_target_t rt16f = {};
    rt16f.enabled = true;
    rt16f.format = GM_NATIVE_FMT_RGBA16_FLOAT;
    rt16f.gpu_va = 0x100000ull;
    rt16f.width = 64u; rt16f.height = 64u; rt16f.depth = 1u; rt16f.sample_count = 1u;
    CHECK(check_sx_downconvert(&rt16f, 1u, 0u, 0u));

    gm_native_gfx_color_target_t rt32f = rt16f;
    rt32f.format = GM_NATIVE_FMT_RGBA32_FLOAT;
    CHECK(check_sx_downconvert(&rt32f, 1u, 0u, 0u));

    gm_native_gfx_color_target_t rt10 = rt16f;
    rt10.format = GM_NATIVE_FMT_BGR10A2_UNORM;
    CHECK(check_sx_downconvert(&rt10, 1u, 0u, 0u));

    CHECK(check_sx_downconvert(nullptr, 0u, 1u, 0u)); /* depth-only fallback */
    return 0;
}

static int test_smart_gfx12_pass_barriers_and_scopes(void) {
    using namespace gm::native;
    ++g_tests_run;

    /* 1. Default-ON smart pass end barrier mode (always GL2_WB for SDMA/UAV safety) + =0 kill-switch. */
    CHECK(select_pass_end_barrier_mode(nullptr) == NativeGfxEndBarrierMode::HostScanoutWrite);
    CHECK(select_pass_end_barrier_mode("") == NativeGfxEndBarrierMode::HostScanoutWrite);
    CHECK(select_pass_end_barrier_mode("1") == NativeGfxEndBarrierMode::HostScanoutWrite);
    CHECK(select_pass_end_barrier_mode("0") == NativeGfxEndBarrierMode::LegacyHostVisible);

    gm_native_gfx_color_target_t ct = {};
    ct.enabled = true;
    ct.gpu_va = 0x10000000ull;
    ct.format = GM_NATIVE_FMT_BGRA8_UNORM;
    ct.width = 256u;
    ct.height = 256u;
    ct.depth = 1u;
    ct.sample_count = 1u;
    ct.swizzle_mode = 0u;
    ct.blend.write_mask = 0xFu;

    auto make_base_spec = [&](bool with_depth) {
        NativeGfxRenderPassSpec spec;
        spec.screen_scissor = {0u, 0u, 256u, 256u};
        spec.initial_viewport = {0.0f, 0.0f, 256.0f, 256.0f, 0.0f, 1.0f, true};
        spec.initial_scissor = {0u, 0u, 256u, 256u};
        spec.initial_raster = gm_native_gfx_default_metal_raster_state();
        spec.initial_depth_stencil.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
        spec.initial_pipeline = make_basic_pipeline(false);
        spec.color_targets.push_back(ct);
        spec.has_depth_target = with_depth;
        if (with_depth) {
            spec.depth_target.z_gpu_va = 0x11000000ull;
            spec.depth_target.stencil_gpu_va = 0x11100000ull;
            spec.depth_target.format = GM_NATIVE_FMT_DEPTH32F_S8;
            spec.depth_target.width = 256u;
            spec.depth_target.height = 256u;
            spec.depth_target.sample_count = 1u;
            spec.depth_target.z_swizzle_mode = 3u;
            spec.depth_target.s_swizzle_mode = 3u;
        }
        spec.emit_preamble = false;
        spec.emit_host_end_barrier = true;
        spec.validate_with_oracle = true;
        NativeGfxDrawCall dc;
        dc.kind = NativeGfxDrawKind::Auto;
        dc.prim_type = GM_NATIVE_PRIM_TRILIST;
        dc.vertex_count = 3u;
        dc.instance_count = 1u;
        spec.draws.push_back(dc);
        return spec;
    };

    auto run_spec = [&](const NativeGfxRenderPassSpec &spec, NativeGfxSubmitResult &res) {
        std::vector<uint32_t> ib(4096u, 0u);
        gm_native_gfx_ib_chain_t chain = {};
        gm_native_gfx_ib_chain_init(&chain, 2048u);
        gm_native_gfx_ib_chain_add_chunk(&chain, ib.data(), 0x20000000ull,
                                         static_cast<uint32_t>(ib.size()));
        return encode_gfx_render_pass(spec, nullptr, chain, res) && res.ok;
    };

    /* 2. HostScanoutWrite color-only pass: GL2_WB (0x18180 ME), active CB only, no DB/VGT/HOST rinse. */
    {
        NativeGfxRenderPassSpec spec = make_base_spec(false);
        spec.end_barrier_mode = NativeGfxEndBarrierMode::HostScanoutWrite;
        NativeGfxSubmitResult res;
        CHECK(run_spec(spec, res));
        CHECK(res.oracle.acquire_gl2_wb_pkts == 1u);
        CHECK(res.oracle.acquire_l0_pkts == 0u);
        CHECK(res.oracle.acquire_host_pkts == 0u);
        CHECK(res.oracle.cb_flush_events == 1u);
        CHECK(res.oracle.db_flush_events == 0u);
        CHECK(res.oracle.vgt_flush_events == 0u);
    }

    /* 3. HostScanoutWrite color+depth pass: GL2_WB (0x18180 ME), active CB+DB, no GL2_INV/VGT. */
    {
        NativeGfxRenderPassSpec spec = make_base_spec(true);
        spec.end_barrier_mode = NativeGfxEndBarrierMode::HostScanoutWrite;
        NativeGfxSubmitResult res;
        CHECK(run_spec(spec, res));
        CHECK(res.oracle.acquire_gl2_wb_pkts == 1u);
        CHECK(res.oracle.acquire_indirect_pkts == 0u);
        CHECK(res.oracle.acquire_host_pkts == 0u);
        CHECK(res.oracle.cb_flush_events == 1u);
        CHECK(res.oracle.db_flush_events == 1u);
        CHECK(res.oracle.vgt_flush_events == 0u);
    }

    /* 4. LegacyHostVisible (GARNET_SMART_PASS_BARRIER=0 fallback): HOST_VISIBLE (0x1C1C1) CB+DB. */
    {
        NativeGfxRenderPassSpec spec = make_base_spec(false);
        spec.end_barrier_mode = NativeGfxEndBarrierMode::LegacyHostVisible;
        NativeGfxSubmitResult res;
        CHECK(run_spec(spec, res));
        CHECK(res.oracle.acquire_host_pkts == 1u);
        CHECK(res.oracle.cb_flush_events == 1u);
        CHECK(res.oracle.db_flush_events == 1u);
        CHECK(res.oracle.vgt_flush_events == 0u);
    }

    /* 5. Pre-pass PAGEON_DONE invalidation uses clean GL2_INV|L0_INV (0x14180), not HOST_VISIBLE. */
    {
        NativeGfxRenderPassSpec spec = make_base_spec(false);
        spec.emit_pre_pass_gl2_inv = true;
        spec.emit_host_end_barrier = false;
        NativeGfxSubmitResult res;
        CHECK(run_spec(spec, res));
        CHECK(res.oracle.acquire_gl2_inv_pkts == 1u);
        CHECK(res.oracle.acquire_host_pkts == 0u);
    }

    /* 6. Targeted colorFetch CB-only barrier (no DB, no VGT, no PFP) & Buffers-only barrier. */
    {
        NativeGfxRenderPassSpec spec = make_base_spec(true);
        spec.emit_host_end_barrier = false;
        NativeGfxDrawCall cbOnly;
        cbOnly.kind = NativeGfxDrawKind::Barrier;
        cbOnly.barrier_flush_cb = true;
        cbOnly.barrier_flush_db = false;
        cbOnly.barrier_sync_pfp = false;
        NativeGfxDrawCall bufOnly;
        bufOnly.kind = NativeGfxDrawKind::Barrier;
        bufOnly.barrier_flush_cb = false;
        bufOnly.barrier_flush_db = false;
        bufOnly.barrier_sync_pfp = true;
        spec.draws.push_back(cbOnly);
        spec.draws.push_back(bufOnly);
        NativeGfxSubmitResult res;
        CHECK(run_spec(spec, res));
        CHECK(res.oracle.acquire_l0_pkts == 2u);
        CHECK(res.oracle.release_mem_pkts == 1u);
        CHECK(res.oracle.cb_flush_events == 0u);
        CHECK(res.oracle.db_flush_events == 0u);
        CHECK(res.oracle.acquire_pfp_pkts == 1u);
        CHECK(res.oracle.vgt_flush_events == 0u);
    }

    /* 7. Inter-subpass barrier flushes only active prior attachments (color-only skips DB). */
    {
        NativeGfxRenderPassSpec spec = make_base_spec(false);
        spec.emit_host_end_barrier = false;
        NativeGfxSubpassSpec sp0;
        sp0.screen_scissor = spec.screen_scissor;
        sp0.initial_viewport = spec.initial_viewport;
        sp0.initial_scissor = spec.initial_scissor;
        sp0.initial_raster = spec.initial_raster;
        sp0.initial_depth_stencil = spec.initial_depth_stencil;
        sp0.initial_pipeline = spec.initial_pipeline;
        sp0.color_targets = spec.color_targets;
        sp0.has_depth_target = false;
        sp0.draws = spec.draws;
        NativeGfxSubpassSpec sp1 = sp0;
        sp1.color_targets[0].slice_max = 1u; /* identical targets need no barrier */
        spec.draws.clear();
        spec.subpasses.push_back(sp0);
        spec.subpasses.push_back(sp1);
        NativeGfxSubmitResult res;
        CHECK(run_spec(spec, res));
        CHECK(res.oracle.acquire_l0_pkts == 1u);
        CHECK(res.oracle.release_mem_pkts == 1u);
        CHECK(res.oracle.cb_flush_events == 0u);
        CHECK(res.oracle.db_flush_events == 0u);
        CHECK(res.oracle.vgt_flush_events == 0u);
    }

    /* 8. Depth-less pass still emits PA_CL_VPORT_ZSCALE/ZOFFSET, and rasterizer_discard
     * sets PA_CL_CLIP_CNTL.DX_RASTERIZATION_KILL cleanly on attachmentless passes. */
    {
        NativeGfxRenderPassSpec spec = make_base_spec(false);
        spec.color_targets.clear();
        spec.initial_viewport = {0.0f, 0.0f, 64.0f, 64.0f, 0.25f, 0.75f, true};
        spec.initial_raster.rasterizer_discard = true;
        spec.emit_host_end_barrier = false;
        NativeGfxSubmitResult res;
        CHECK(run_spec(spec, res));
        uint32_t zscale = 0u, zoffset = 0u, clip_cntl = 0u;
        CHECK(gm_native_oracle_get_reg(&res.oracle, GM_NATIVE_R_02844C_PA_CL_VPORT_ZSCALE, &zscale));
        CHECK(gm_native_oracle_get_reg(&res.oracle, GM_NATIVE_R_028450_PA_CL_VPORT_ZOFFSET, &zoffset));
        CHECK(gm_native_oracle_get_reg(&res.oracle, GM_NATIVE_R_028810_PA_CL_CLIP_CNTL, &clip_cntl));
        CHECK(zscale == gm_native_f32_to_u32(0.5f));
        CHECK(zoffset == gm_native_f32_to_u32(0.25f));
        CHECK((clip_cntl & GM_NATIVE_PA_CL_CLIP_DX_RAST_KILL) != 0u);
    }
    return 0;
}

/* Value of a context register at each DRAW_INDEX_AUTO of an IB chunk. */
static std::vector<uint32_t> ctx_reg_at_draws(const gm_native_gfx_ib_chunk_t &chunk, uint32_t reg) {
    std::vector<uint32_t> out;
    gm_native_gfx_ib_oracle_t oracle;
    gm_native_oracle_init(&oracle);
    for (uint32_t at = 0u; at < chunk.len_dw;) {
        const uint32_t hdr = chunk.buf[at];
        const bool one_dw = (hdr >> 30) != 3u ||
                            (((hdr >> 8) & 0xFFu) == GM_NATIVE_PM4_OP_NOP && ((hdr >> 16) & 0x3FFFu) == 0x3FFFu);
        const uint32_t len = one_dw ? 1u : 2u + ((hdr >> 16) & 0x3FFFu);
        if (!gm_native_oracle_parse_chunk(&oracle, chunk.buf + at, len, nullptr, nullptr))
            return {};
        if (!one_dw && ((hdr >> 8) & 0xFFu) == GM_NATIVE_PM4_OP_DRAW_INDEX_AUTO) {
            uint32_t v = 0xDEADBEEFu;
            (void)gm_native_oracle_get_reg(&oracle, reg, &v);
            out.push_back(v);
        }
        at += len;
    }
    return out;
}

/* PA_SC_BINNER_CNTL_0 words assembled from the gfx12.json fields and the sizes radv computes. */
constexpr uint32_t kBinOff     = 0x19FC0123u;
constexpr uint32_t kBin128x128 = 0x19FC0120u;
constexpr uint32_t kBin256x128 = 0x19FC0130u;
constexpr uint32_t kBin256x256 = 0x19FC01B0u;
constexpr uint32_t kBin512x256 = 0x19FC01C0u;
constexpr uint32_t kBin512x512 = 0x19FC0240u;

static int test_primitive_binning_register_values(void) {
    ++g_tests_run;
    CHECK(GM_NATIVE_PA_SC_BINNER_CNTL_0_DISABLED == kBinOff);

    /* 8 render backends with 16 L2 slices, 16 with 32, and 16 with 24. */
    struct Chip { uint32_t rb, tcc; };
    const Chip chips[] = {{8u, 16u}, {16u, 32u}, {16u, 24u}};
    struct Case {
        uint32_t targets, fmt, samples, iter;
        int depth; /* -1 no attachment, else bit 0 depth test, bit 1 stencil test */
        uint32_t ds_samples;
        uint32_t want_small, want_large;
    };
    const Case cases[] = {
        {0u, 0u, 1u, 1u, -1, 1u, kBin512x256, kBin512x512},
        {1u, GM_NATIVE_CB_FMT_8_8_8_8, 1u, 1u, -1, 1u, kBin256x128, kBin256x256},
        {1u, GM_NATIVE_CB_FMT_16_16_16_16, 1u, 1u, -1, 1u, kBin128x128, kBin256x128},
        {1u, GM_NATIVE_CB_FMT_32_32_32_32, 1u, 1u, -1, 1u, kBin128x128, kBin128x128},
        {8u, GM_NATIVE_CB_FMT_32_32_32_32, 1u, 1u, -1, 1u, kBin128x128, kBin128x128},
        {1u, GM_NATIVE_CB_FMT_8_8_8_8, 4u, 1u, -1, 1u, kBin128x128, kBin256x128},
        {1u, GM_NATIVE_CB_FMT_8_8_8_8, 4u, 4u, -1, 1u, kBin128x128, kBin128x128},
        {1u, GM_NATIVE_CB_FMT_8_8_8_8, 1u, 1u, 0, 1u, kBin256x128, kBin256x256},
        {1u, GM_NATIVE_CB_FMT_8_8_8_8, 1u, 1u, 1, 1u, kBin128x128, kBin256x128},
        {0u, 0u, 1u, 1u, 3, 1u, kBin128x128, kBin256x128},
        {0u, 0u, 1u, 1u, 3, 4u, kBin128x128, kBin128x128},
    };
    for (const Chip &chip : chips) {
        for (const Case &c : cases) {
            gm_native_gfx_binning_state_t s = {};
            s.render_backends = chip.rb;
            s.tcc_blocks = chip.tcc;
            s.has_ps = true;
            s.ps_iter_samples = c.iter;
            s.db_shader_control = GM_NATIVE_DB_SC_ALPHA_TO_MASK_DIS;
            for (uint32_t i = 0u; i < c.targets; ++i) {
                s.color_bytes[i] = gm_native_cb_format_bytes(c.fmt);
                s.color_samples[i] = static_cast<uint8_t>(c.samples);
                s.color_write_mask |= 0xFu << (4u * i);
            }
            s.has_ds_target = s.has_depth_plane = s.has_stencil_plane = c.depth >= 0;
            s.depth_test = c.depth > 0 && (c.depth & 1) != 0;
            s.stencil_test = c.depth > 0 && (c.depth & 2) != 0;
            s.ds_samples = c.ds_samples;
            CHECK(gm_native_gfx_binning_cntl_0(&s) == (chip.rb == 8u ? c.want_small : c.want_large));
            s.color_write_mask = 0u; /* attachments that no draw writes do not count */
            if (c.depth < 0)
                CHECK(gm_native_gfx_binning_cntl_0(&s) == (chip.rb == 8u ? kBin512x256 : kBin512x512));
        }
    }

    /* Off exactly for a shader that can drop samples an early test could have rejected. */
    gm_native_gfx_binning_state_t s = {};
    s.render_backends = 8u;
    s.tcc_blocks = 16u;
    s.has_ps = true;
    s.ps_iter_samples = 1u;
    const uint32_t a2m_off = GM_NATIVE_DB_SC_ALPHA_TO_MASK_DIS;
    struct Kill { uint32_t sc; bool off; };
    const Kill kills[] = {
        {a2m_off, false},
        {a2m_off | GM_NATIVE_DB_SC_KILL_EN, true},
        {a2m_off | GM_NATIVE_DB_SC_MASK_EXPORT_EN, true},
        {0u, true}, /* alpha to coverage */
        {a2m_off | GM_NATIVE_DB_SC_KILL_EN | GM_NATIVE_DB_SC_Z_EXPORT_EN, false},
        {a2m_off | GM_NATIVE_DB_SC_KILL_EN | GM_NATIVE_DB_SC_Z_EXPORT_EN | GM_NATIVE_DB_SC_DEPTH_BEFORE_SHADER, true},
        {a2m_off | GM_NATIVE_DB_SC_KILL_EN | GM_NATIVE_DB_SC_Z_EXPORT_EN | GM_NATIVE_DB_SC_CONSERVATIVE_Z_EXPORT(1u), true},
        {a2m_off | GM_NATIVE_DB_SC_Z_EXPORT_EN | GM_NATIVE_DB_SC_CONSERVATIVE_Z_EXPORT(2u), false},
    };
    for (const Kill &k : kills) {
        s.has_ps = true;
        s.db_shader_control = k.sc;
        CHECK((gm_native_gfx_binning_cntl_0(&s) == kBinOff) == k.off);
        s.has_ps = false; /* depth-only draws always bin */
        CHECK(gm_native_gfx_binning_cntl_0(&s) == kBin512x256);
    }
    return 0;
}

static int test_primitive_binning_in_render_pass(void) {
    using namespace gm::native;
    ++g_tests_run;

    gm_native_gfx12_preamble_config_t pre = {};
    CHECK(gm_native_gpu_profile_from_geometry(&pre.gpu_profile, GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u));
    pre.attr_ring_va = 0x0000000200000000ull;
    pre.address32_hi = 0x00000002u;
    pre.border_color_va = 0x0000000201000000ull;
    pre.max_render_backends = 8u;
    pre.num_tcc_blocks = 16u;
    pre.wa = gm_native_gfx12_default_wa_config(2680u);

    gm_native_gfx_color_target_t ct = {};
    ct.enabled = true;
    ct.gpu_va = 0x10000000ull;
    ct.format = GM_NATIVE_FMT_BGRA8_UNORM;
    ct.width = ct.height = 256u;
    ct.depth = ct.sample_count = 1u;
    ct.blend.write_mask = 0xFu;

    NativeGfxRenderPassSpec spec;
    spec.screen_scissor = {0u, 0u, 256u, 256u};
    spec.initial_viewport = {0.0f, 0.0f, 256.0f, 256.0f, 0.0f, 1.0f, true};
    spec.initial_scissor = {0u, 0u, 256u, 256u};
    spec.initial_raster = gm_native_gfx_default_metal_raster_state();
    spec.initial_depth_stencil.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
    spec.initial_pipeline = make_basic_pipeline(false);
    spec.color_targets.push_back(ct);
    spec.validate_with_oracle = true;

    NativeGfxDrawCall draw;
    draw.kind = NativeGfxDrawKind::Auto;
    draw.prim_type = GM_NATIVE_PRIM_TRILIST;
    draw.vertex_count = 3u;
    draw.instance_count = 1u;

    NativeGfxDrawCall discards = draw;
    discards.has_depth_stencil = true;
    discards.depth_stencil = spec.initial_depth_stencil;
    discards.depth_stencil.ps_uses_discard = true;
    NativeGfxDrawCall opaque = draw;
    opaque.has_depth_stencil = true;
    opaque.depth_stencil = spec.initial_depth_stencil;
    NativeGfxDrawCall masked = draw; /* writes no color: a bigger bin fits */
    masked.has_color_blends = true;
    masked.color_blends[0].write_mask = 0u;
    NativeGfxDrawCall wide;
    wide.kind = NativeGfxDrawKind::ColorTargets;
    auto wide_targets = std::make_shared<std::vector<gm_native_gfx_color_target_t>>(1u, ct);
    (*wide_targets)[0].format = GM_NATIVE_FMT_RGBA16_FLOAT;
    wide.color_targets = wide_targets;
    spec.draws = {draw, draw, discards, opaque, draw, masked, wide, draw};

    std::vector<uint32_t> ib;
    auto encode = [&](NativeGfxSubmitResult &res, std::vector<uint32_t> &at_draws) {
        std::vector<uint32_t> buf(8192u, 0u);
        gm_native_gfx_ib_chain_t chain = {};
        gm_native_gfx_ib_chain_init(&chain, 2048u);
        if (!gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x20000000ull,
                                              static_cast<uint32_t>(buf.size())) ||
            !encode_gfx_render_pass(spec, &pre, chain, res) || !res.ok || chain.active_chunk != 0u)
            return false;
        at_draws = ctx_reg_at_draws(chain.chunks[0], GM_NATIVE_R_028C44_PA_SC_BINNER_CNTL_0);
        ib.assign(buf.begin(), buf.begin() + chain.chunks[0].len_dw);
        return res.oracle.malformed_packets == 0u && res.oracle.out_of_range_regs == 0u;
    };
    auto writes = [](const NativeGfxSubmitResult &res) {
        for (uint32_t i = 0u; i < res.oracle.reg_count; ++i)
            if (res.oracle.regs[i].reg_addr == GM_NATIVE_R_028C44_PA_SC_BINNER_CNTL_0)
                return res.oracle.regs[i].write_count;
        return 0u;
    };

    unsetenv("GARNET_NATIVE_HW_BINNING");
    NativeGfxSubmitResult res;
    std::vector<uint32_t> seen;
    CHECK(encode(res, seen));
    const std::vector<uint32_t> want = {kBin256x128, kBin256x128, kBinOff, kBin256x128,
                                        kBin256x128, kBin512x256, kBin128x128};
    CHECK(seen == want);
    CHECK(writes(res) == 1u + 5u); /* the preamble, then only when the value changes */

    /* The kill switch and a chip of unknown cache geometry leave the preamble's value alone. */
    setenv("GARNET_NATIVE_HW_BINNING", "0", 1);
    CHECK(encode(res, seen));
    unsetenv("GARNET_NATIVE_HW_BINNING");
    CHECK(seen == std::vector<uint32_t>(7u, kBinOff));
    CHECK(writes(res) == 1u);
    const std::vector<uint32_t> killed = ib;
    pre.num_tcc_blocks = 0u;
    CHECK(encode(res, seen));
    CHECK(ib == killed);
    pre.num_tcc_blocks = 16u;

    /* Depth attachment, sample shading and a pipeline without a pixel shader reach the register. */
    pre.max_render_backends = 16u;
    pre.num_tcc_blocks = 32u;
    spec.has_depth_target = true;
    spec.depth_target.z_gpu_va = 0x11000000ull;
    spec.depth_target.format = GM_NATIVE_FMT_DEPTH32_FLOAT;
    spec.depth_target.width = spec.depth_target.height = 256u;
    spec.depth_target.sample_count = 1u;
    spec.depth_target.z_swizzle_mode = 3u;
    NativeGfxDrawCall tests_depth = opaque;
    tests_depth.depth_stencil.depth_test_enable = true;
    NativeGfxDrawCall tests_absent_stencil = opaque;
    tests_absent_stencil.depth_stencil.stencil_enable = true;
    spec.draws = {draw, tests_depth, tests_absent_stencil};
    CHECK(encode(res, seen));
    CHECK((seen == std::vector<uint32_t>{kBin256x256, kBin256x128, kBin256x256}));

    spec.has_depth_target = false;
    spec.color_targets[0].sample_count = 4u;
    spec.initial_pipeline.raster_samples = 4u;
    NativeGfxDrawCall per_sample = draw;
    per_sample.has_pipeline = true;
    per_sample.pipeline = spec.initial_pipeline;
    per_sample.pipeline.sample_shading = true;
    NativeGfxDrawCall no_ps = discards;
    no_ps.has_pipeline = true;
    no_ps.pipeline = spec.initial_pipeline;
    no_ps.pipeline.ps_code_va = 0ull;
    spec.draws = {draw, per_sample, no_ps};
    CHECK(encode(res, seen));
    CHECK((seen == std::vector<uint32_t>{kBin256x128, kBin128x128, kBin256x128}));
    return 0;
}

static int test_render_pass_coalesce_break_decisions(void) {
    ++g_tests_run;

    const gm_native_render_coalesce_caps_t defaultCaps =
        gm_native_render_coalesce_default_caps(true);
    CHECK(defaultCaps.enabled);
    CHECK(defaultCaps.max_subpasses == GM_NATIVE_COALESCE_MAX_SUBPASSES);
    CHECK(defaultCaps.max_subpasses == 16u);
    CHECK(defaultCaps.max_draws == GM_NATIVE_COALESCE_MAX_DRAWS);
    CHECK(defaultCaps.max_draws == 1024u);
    CHECK(defaultCaps.max_ib_dwords == GM_NATIVE_COALESCE_MAX_IB_DWORDS);
    CHECK(defaultCaps.max_ib_dwords > 0u);

    /* GARNET_NO_RENDER_COALESCE=1 kill-switch. */
    CHECK(gm_native_render_coalesce_env_disabled("1"));
    CHECK(!gm_native_render_coalesce_env_disabled(nullptr));
    CHECK(!gm_native_render_coalesce_env_disabled(""));
    CHECK(!gm_native_render_coalesce_env_disabled("0"));
    CHECK(!gm_native_render_coalesce_env_disabled("10"));

    gm_native_render_coalesce_pass_info_t pass = {};
    pass.is_render_pass = true;
    pass.eligible = true;
    pass.subpass_count_estimate = 1u;
    pass.draw_count = 4u;

    gm_native_render_coalesce_group_state_t group = {};
    gm_native_render_coalesce_reset(&group);
    CHECK(!group.open && group.pass_count == 0u);

    /* Consecutive compatible passes coalesce. */
    CHECK(gm_native_render_coalesce_decide(&group, &pass, &defaultCaps) ==
          GM_NATIVE_RENDER_COALESCE_START);
    gm_native_render_coalesce_accept(&group, &pass);
    CHECK(group.open && group.pass_count == 1u && group.subpass_count == 1u &&
          group.draw_count == 4u);
    const uint32_t onePassIb = gm_native_render_coalesce_pass_ib_dwords(1u, 4u);
    CHECK(onePassIb > 0u);
    CHECK(group.ib_dwords == onePassIb);
    CHECK(gm_native_render_coalesce_decide(&group, &pass, &defaultCaps) ==
          GM_NATIVE_RENDER_COALESCE_APPEND);
    gm_native_render_coalesce_accept(&group, &pass);
    CHECK(group.pass_count == 2u && group.subpass_count == 2u &&
          group.draw_count == 8u && group.ib_dwords == 2u * onePassIb);

    /* Non-render batch breaks the group (and leaves state untouched). */
    gm_native_render_coalesce_pass_info_t next = pass;
    next.is_render_pass = false;
    const gm_native_render_coalesce_group_state_t snapshot = group;
    CHECK(gm_native_render_coalesce_decide(&group, &next, &defaultCaps) ==
          GM_NATIVE_RENDER_COALESCE_BREAK_NON_RENDER);
    CHECK(std::memcmp(&snapshot, &group, sizeof(group)) == 0);

    /* Mid-pass fence / barrier breaks coalescing. */
    next = pass;
    next.has_mid_pass_fences = true;
    CHECK(gm_native_render_coalesce_decide(&group, &next, &defaultCaps) ==
          GM_NATIVE_RENDER_COALESCE_BREAK_MID_PASS_FENCE);

    /* Boundary fence wait/update breaks coalescing. */
    next = pass;
    next.has_fence_boundary = true;
    CHECK(gm_native_render_coalesce_decide(&group, &next, &defaultCaps) ==
          GM_NATIVE_RENDER_COALESCE_BREAK_FENCE_BOUNDARY);

    /* Ineligible pass breaks coalescing. */
    next = pass;
    next.eligible = false;
    CHECK(gm_native_render_coalesce_decide(&group, &next, &defaultCaps) ==
          GM_NATIVE_RENDER_COALESCE_BREAK_INELIGIBLE);

    /* Different-wrapper IOSurface alias hazard breaks coalescing. */
    next = pass;
    next.cross_wrapper_alias_hazard = true;
    CHECK(gm_native_render_coalesce_decide(&group, &next, &defaultCaps) ==
          GM_NATIVE_RENDER_COALESCE_BREAK_ALIAS_HAZARD);

    /* Same-resource RAW/WAW/WAR boundaries must retain a normal command-buffer
     * boundary. Core Animation text/backdrop passes can target one IOSurface
     * while their load/store state changes; folding them loses that ordering. */
    next = pass;
    next.resource_hazard = true;
    CHECK(gm_native_render_coalesce_decide(&group, &next, &defaultCaps) ==
          GM_NATIVE_RENDER_COALESCE_BREAK_ALIAS_HAZARD);

    /* Subpass cap breaks only when the next pass would exceed 16 subpasses. */
    gm_native_render_coalesce_reset(&group);
    gm_native_render_coalesce_pass_info_t wide = pass;
    wide.subpass_count_estimate = 15u;
    gm_native_render_coalesce_accept(&group, &wide);
    gm_native_render_coalesce_pass_info_t twoSub = pass;
    twoSub.subpass_count_estimate = 2u;
    CHECK(gm_native_render_coalesce_decide(&group, &twoSub, &defaultCaps) ==
          GM_NATIVE_RENDER_COALESCE_BREAK_CAP_SUBPASSES);
    twoSub.subpass_count_estimate = 1u;
    CHECK(gm_native_render_coalesce_decide(&group, &twoSub, &defaultCaps) ==
          GM_NATIVE_RENDER_COALESCE_APPEND);

    /* Draw cap breaks cleanly before exceeding 1024 draws. */
    gm_native_render_coalesce_caps_t drawCaps = defaultCaps;
    drawCaps.max_ib_dwords = 10000000u; /* isolate the draw cap */
    gm_native_render_coalesce_reset(&group);
    gm_native_render_coalesce_pass_info_t drawPass = pass;
    drawPass.draw_count = 500u;
    gm_native_render_coalesce_accept(&group, &drawPass);
    gm_native_render_coalesce_pass_info_t drawNext = drawPass;
    drawNext.draw_count = 525u;
    CHECK(gm_native_render_coalesce_decide(&group, &drawNext, &drawCaps) ==
          GM_NATIVE_RENDER_COALESCE_BREAK_CAP_DRAWS);
    drawNext.draw_count = 524u;
    CHECK(gm_native_render_coalesce_decide(&group, &drawNext, &drawCaps) ==
          GM_NATIVE_RENDER_COALESCE_APPEND);

    /* IB dword budget breaks cleanly before the coalesced IB can overflow. */
    gm_native_render_coalesce_caps_t ibCaps = defaultCaps;
    ibCaps.max_ib_dwords = 2u * onePassIb + 16u;
    gm_native_render_coalesce_reset(&group);
    gm_native_render_coalesce_accept(&group, &pass);
    gm_native_render_coalesce_accept(&group, &pass);
    CHECK(group.ib_dwords == 2u * onePassIb);
    CHECK(gm_native_render_coalesce_decide(&group, &pass, &ibCaps) ==
          GM_NATIVE_RENDER_COALESCE_BREAK_CAP_IB_DWORDS);
    ibCaps.max_ib_dwords = 3u * onePassIb;
    CHECK(gm_native_render_coalesce_decide(&group, &pass, &ibCaps) ==
          GM_NATIVE_RENDER_COALESCE_APPEND);

    /* Kill-switch disables coalescing entirely. */
    const gm_native_render_coalesce_caps_t offCaps =
        gm_native_render_coalesce_default_caps(false);
    CHECK(!offCaps.enabled);
    CHECK(gm_native_render_coalesce_decide(&group, &pass, &offCaps) ==
          GM_NATIVE_RENDER_COALESCE_DISABLED);
    CHECK(gm_native_render_coalesce_decide(&group, nullptr, &offCaps) ==
          GM_NATIVE_RENDER_COALESCE_DISABLED);
    return 0;
}

static int test_multisubpass_coalesced_pws_barriers(void) {
    using namespace gm::native;
    ++g_tests_run;

    const rdna4_sku_profile_t *sku =
        rdna4_get_sku_profile(static_cast<rdna4_sku_id_t>(0));
    CHECK(sku != nullptr);
    gm_native_gpu_profile_t prof = {};
    const uint32_t gc_ver =
        (static_cast<uint32_t>(sku->gc_major) << 16) |
        (static_cast<uint32_t>(sku->gc_minor) << 8) |
        static_cast<uint32_t>(sku->gc_rev);
    CHECK(gm_native_gpu_profile_from_geometry(&prof, gc_ver, sku->num_se, sku->num_cu_total));

    gm_native_gfx12_preamble_config_t pre = {};
    pre.gpu_profile = prof;
    pre.attr_ring_va = 0x0000000200000000ull;
    pre.address32_hi = 0x00000002u;
    pre.border_color_va = 0x0000000204000000ull;
    pre.gfx_scratch_bpw = 0u;
    pre.max_render_backends = sku->num_se * 4u;
    pre.allow_big_page = true;
    pre.wa = gm_native_gfx12_default_wa_config(2680u);

    auto make_subpass = [&](uint64_t color_va, uint64_t z_va) {
        NativeGfxSubpassSpec sp;
        sp.screen_scissor = {0u, 0u, 256u, 256u};
        sp.initial_viewport = {0.0f, 0.0f, 256.0f, 256.0f, 0.0f, 1.0f, true};
        sp.initial_scissor = {0u, 0u, 256u, 256u};
        sp.initial_raster = gm_native_gfx_default_metal_raster_state();
        sp.initial_depth_stencil.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
        sp.initial_pipeline = make_basic_pipeline(false);
        if (color_va != 0ull) {
            gm_native_gfx_color_target_t ct = {};
            ct.enabled = true;
            ct.gpu_va = color_va;
            ct.format = GM_NATIVE_FMT_BGRA8_UNORM;
            ct.width = 256u;
            ct.height = 256u;
            ct.depth = 1u;
            ct.sample_count = 1u;
            ct.swizzle_mode = 0u;
            ct.blend.write_mask = 0xFu;
            sp.color_targets.push_back(ct);
        }
        if (z_va != 0ull) {
            sp.has_depth_target = true;
            sp.depth_target.z_gpu_va = z_va;
            sp.depth_target.stencil_gpu_va = 0ull;
            sp.depth_target.format = GM_NATIVE_FMT_DEPTH32_FLOAT;
            sp.depth_target.width = 256u;
            sp.depth_target.height = 256u;
            sp.depth_target.sample_count = 1u;
            sp.depth_target.z_swizzle_mode = 3u;
            sp.depth_target.s_swizzle_mode = 3u;
            sp.depth_target.max_mip = 0u;
        }
        NativeGfxDrawCall dc;
        dc.kind = NativeGfxDrawKind::Auto;
        dc.prim_type = GM_NATIVE_PRIM_TRILIST;
        dc.vertex_count = 3u;
        dc.instance_count = 1u;
        sp.draws.push_back(dc);
        return sp;
    };

    auto run_spec = [&](NativeGfxRenderPassSpec &spec, NativeGfxSubmitResult &res) {
        spec.emit_preamble = true;
        spec.emit_host_end_barrier = true;
        spec.end_barrier_mode = NativeGfxEndBarrierMode::HostScanoutWrite;
        spec.validate_with_oracle = true;
        std::vector<uint32_t> ib(32768u, 0u);
        gm_native_gfx_ib_chain_t chain = {};
        gm_native_gfx_ib_chain_init(&chain, 512u);
        gm_native_gfx_ib_chain_add_chunk(&chain, ib.data(), 0x20000000ull,
                                         static_cast<uint32_t>(ib.size()));
        return encode_gfx_render_pass(spec, &pre, chain, res) && res.ok;
    };

    /* Disjoint color attachments: one preamble, one EOP, zero inter-subpass barriers. */
    {
        NativeGfxRenderPassSpec spec;
        spec.subpasses.push_back(make_subpass(0x10000000ull, 0ull));
        spec.subpasses.push_back(make_subpass(0x20000000ull, 0ull));
        NativeGfxSubmitResult res;
        CHECK(run_spec(spec, res));
        CHECK(res.oracle.out_of_range_regs == 0u);
        CHECK(res.oracle.malformed_packets == 0u);
        CHECK(res.oracle.pws_bop_ts_pkts == 1u);          /* one preamble */
        CHECK(res.oracle.acquire_gl2_wb_pkts == 1u);      /* one pass-end EOP */
        CHECK(res.oracle.acquire_l0_pkts == 0u);          /* no inter-subpass PWS barrier */
        CHECK(res.oracle.pws_cb_data_ts_pkts == 0u);
        CHECK(res.oracle.pws_db_data_ts_pkts == 0u);
        CHECK(res.oracle.pws_cache_flush_ts_pkts == 0u);
    }

    auto l0_barriers = [&](std::initializer_list<NativeGfxSubpassSpec> list) {
        NativeGfxRenderPassSpec spec;
        spec.subpasses = list;
        NativeGfxSubmitResult res;
        return run_spec(spec, res) ? static_cast<int>(res.oracle.acquire_l0_pkts) : -1;
    };
    auto pass = [&](uint64_t write, uint64_t read) {
        NativeGfxSubpassSpec sp = make_subpass(write, 0ull);
        if (read != 0ull) sp.hazard_read_keys.push_back(read);
        return sp;
    };
    const uint64_t A = 0x10000000ull, B = 0x20000000ull, C = 0x30000000ull;
    /* The color block orders draws on identical targets, like a clear in front of its pass. */
    CHECK(l0_barriers({pass(A, 0), pass(A, 0)}) == 0);
    /* The same memory with another slice or format is not covered by that. */
    {
        NativeGfxSubpassSpec slice = pass(A, 0);
        slice.color_targets[0].slice_max = 1u;
        CHECK(l0_barriers({pass(A, 0), slice}) == 1);
    }
    /* Blur chain A -> B -> A -> B: one barrier per step, none left over. */
    CHECK(l0_barriers({pass(A, 0), pass(B, A), pass(A, B), pass(B, A)}) == 3);
    /* Write after read only: A must not be overwritten while the pass before still samples it. */
    CHECK(l0_barriers({pass(B, A), pass(A, C)}) == 1);
    /* One barrier settles all earlier writes. */
    CHECK(l0_barriers({pass(A, 0), pass(B, 0), pass(C, A), pass(C, B)}) == 1);
    /* Reads through an argument buffer may hit any earlier target. */
    {
        NativeGfxSubpassSpec undeclared = pass(B, 0);
        undeclared.reads_undeclared = true;
        CHECK(l0_barriers({pass(A, 0), undeclared}) == 1);
        CHECK(l0_barriers({undeclared, pass(A, 0)}) == 1);
    }

    /* Color WAW through another mip: one PWS CB_DATA_TS barrier, preamble/EOP still single. */
    {
        NativeGfxRenderPassSpec spec;
        spec.subpasses.push_back(make_subpass(0x10000000ull, 0ull));
        spec.subpasses.push_back(make_subpass(0x10000000ull, 0ull));
        spec.subpasses[0].color_targets[0].slice_max = 1u;
        NativeGfxSubmitResult res;
        CHECK(run_spec(spec, res));
        CHECK(res.oracle.pws_bop_ts_pkts == 1u);
        CHECK(res.oracle.acquire_gl2_wb_pkts == 1u);
        CHECK(res.oracle.acquire_l0_pkts == 1u);
        CHECK(res.oracle.pws_cb_data_ts_pkts == 1u);
        CHECK(res.oracle.pws_db_data_ts_pkts == 0u);
        CHECK(res.oracle.pws_cache_flush_ts_pkts == 0u);
    }

    /* Disjoint color VAs but a shared alias read key: RAW hazard emits one CB PWS barrier. */
    {
        NativeGfxRenderPassSpec spec;
        NativeGfxSubpassSpec sp0 = make_subpass(0x10000000ull, 0ull);
        sp0.hazard_write_keys.push_back(0x0000CAFEBABE1234ull);
        NativeGfxSubpassSpec sp1 = make_subpass(0x20000000ull, 0ull);
        sp1.hazard_read_keys.push_back(0x0000CAFEBABE1234ull);
        spec.subpasses.push_back(sp0);
        spec.subpasses.push_back(sp1);
        NativeGfxSubmitResult res;
        CHECK(run_spec(spec, res));
        CHECK(res.oracle.pws_bop_ts_pkts == 1u);
        CHECK(res.oracle.acquire_gl2_wb_pkts == 1u);
        CHECK(res.oracle.acquire_l0_pkts == 1u);
        CHECK(res.oracle.pws_cb_data_ts_pkts == 1u);
        CHECK(res.oracle.pws_db_data_ts_pkts == 0u);
        CHECK(res.oracle.pws_cache_flush_ts_pkts == 0u);
    }

    /* Disjoint color VAs but a RAW read of an attachment written earlier: CB PWS barrier. */
    {
        NativeGfxRenderPassSpec spec;
        NativeGfxSubpassSpec sp0 = make_subpass(0x10000000ull, 0ull);
        NativeGfxSubpassSpec sp1 = make_subpass(0x20000000ull, 0ull);
        sp1.hazard_read_keys.push_back(0x10000000ull);
        spec.subpasses.push_back(sp0);
        spec.subpasses.push_back(sp1);
        NativeGfxSubmitResult res;
        CHECK(run_spec(spec, res));
        CHECK(res.oracle.pws_bop_ts_pkts == 1u);
        CHECK(res.oracle.acquire_gl2_wb_pkts == 1u);
        CHECK(res.oracle.acquire_l0_pkts == 1u);
        CHECK(res.oracle.pws_cb_data_ts_pkts == 1u);
        CHECK(res.oracle.pws_db_data_ts_pkts == 0u);
        CHECK(res.oracle.pws_cache_flush_ts_pkts == 0u);
    }

    /* Disjoint color VAs but shared depth target: DB hazard emits one DB_DATA_TS barrier. */
    {
        NativeGfxRenderPassSpec spec;
        spec.subpasses.push_back(make_subpass(0x10000000ull, 0x30000000ull));
        spec.subpasses.push_back(make_subpass(0x20000000ull, 0x30000000ull));
        NativeGfxSubmitResult res;
        CHECK(run_spec(spec, res));
        CHECK(res.oracle.pws_bop_ts_pkts == 1u);
        CHECK(res.oracle.acquire_gl2_wb_pkts == 1u);
        CHECK(res.oracle.acquire_l0_pkts == 1u);
        CHECK(res.oracle.pws_cb_data_ts_pkts == 0u);
        CHECK(res.oracle.pws_db_data_ts_pkts == 1u);
        CHECK(res.oracle.pws_cache_flush_ts_pkts == 0u);
    }

    /* Color+depth WAW in one subpass boundary: combined CB+DB flush keeps the
     * PS_PARTIAL_FLUSH + DB/CB event sequence ahead of one L0 ACQUIRE_MEM. */
    {
        NativeGfxRenderPassSpec spec;
        spec.subpasses.push_back(make_subpass(0x10000000ull, 0x30000000ull));
        spec.subpasses.push_back(make_subpass(0x10000000ull, 0x30000000ull));
        spec.subpasses[1].color_targets[0].slice_max = 1u;
        NativeGfxSubmitResult res;
        CHECK(run_spec(spec, res));
        CHECK(res.oracle.pws_bop_ts_pkts == 1u);
        CHECK(res.oracle.acquire_gl2_wb_pkts == 1u);
        CHECK(res.oracle.acquire_l0_pkts == 1u);
        CHECK(res.oracle.pws_cb_data_ts_pkts == 0u);
        CHECK(res.oracle.pws_db_data_ts_pkts == 0u);
        CHECK(res.oracle.pws_cache_flush_ts_pkts == 0u);
        CHECK(res.oracle.cb_flush_events == 2u); /* subpass barrier + pass-end barrier */
        CHECK(res.oracle.db_flush_events == 2u);
    }
    return 0;
}

static int test_store_action_writeback_decisions(void) {
    ++g_tests_run;
    CHECK(!gm_native_store_action_writes_back(GM_NATIVE_STORE_ACTION_DONTCARE));
    CHECK(!gm_native_store_action_resolves(GM_NATIVE_STORE_ACTION_DONTCARE));
    CHECK(gm_native_store_action_writes_back(GM_NATIVE_STORE_ACTION_STORE));
    CHECK(!gm_native_store_action_resolves(GM_NATIVE_STORE_ACTION_STORE));
    CHECK(gm_native_store_action_writes_back(GM_NATIVE_STORE_ACTION_MULTISAMPLE_RESOLVE));
    CHECK(gm_native_store_action_resolves(GM_NATIVE_STORE_ACTION_MULTISAMPLE_RESOLVE));
    CHECK(gm_native_store_action_writes_back(
        GM_NATIVE_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE));
    CHECK(gm_native_store_action_resolves(
        GM_NATIVE_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE));
    CHECK(!gm_native_store_action_writes_back(GM_NATIVE_STORE_ACTION_UNKNOWN));
    CHECK(!gm_native_store_action_resolves(GM_NATIVE_STORE_ACTION_UNKNOWN));
    return 0;
}

static int test_gfxoff_vport_prime_packet_and_env(void) {
    ++g_tests_run;

    /* 1. Kill-switch env helper: default-ON, GARNET_NATIVE_NO_VPORT_PRIME=1 disables. */
    CHECK(gm_native_gfx_vport_prime_enabled_env(nullptr));
    CHECK(gm_native_gfx_vport_prime_enabled_env(""));
    CHECK(gm_native_gfx_vport_prime_enabled_env("0"));
    CHECK(!gm_native_gfx_vport_prime_enabled_env("1"));

    /* 2. Direct packet check: exact SET_CONTEXT_REG header, 0x2843C base, 128 payload dwords. */
    std::vector<uint32_t> buf(512u, 0u);
    gm_native_gfx_ib_chain_t chain;
    gm_native_gfx_ib_chain_init(&chain, 512u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000190000000ull,
                                           static_cast<uint32_t>(buf.size())));
    gm_native_gfx_encoder_t enc;
    gm_native_gfx_encoder_init(&enc, &chain, nullptr, nullptr);

    CHECK(gm_native_gfx_emit_vport_prime(&enc));
    CHECK(chain.chunks[0].len_dw == GM_NATIVE_GFX_VPORT_PRIME_PKT_DWORDS);
    CHECK(GM_NATIVE_GFX_VPORT_PRIME_PKT_DWORDS == 130u);

    const uint32_t expected_hdr =
        gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_SET_CONTEXT_REG, 128u);
    const uint32_t expected_off =
        gm_native_gfx12_ctx_reg_off(GM_NATIVE_R_02843C_PA_CL_VPORT_XSCALE);
    CHECK(buf[0] == expected_hdr);
    CHECK(buf[1] == expected_off);

    const uint32_t f_one = 0x3F800000u;
    const uint32_t f_zero = 0x00000000u;
    for (uint32_t i = 0u; i < 16u; ++i) {
        const uint32_t off = 2u + i * 8u;
        CHECK(buf[off + 0u] == f_one);  /* XSCALE  = 1.0f */
        CHECK(buf[off + 1u] == f_zero); /* XOFFSET = 0.0f */
        CHECK(buf[off + 2u] == f_one);  /* YSCALE  = 1.0f */
        CHECK(buf[off + 3u] == f_zero); /* YOFFSET = 0.0f */
        CHECK(buf[off + 4u] == f_one);  /* ZSCALE  = 1.0f */
        CHECK(buf[off + 5u] == f_zero); /* ZOFFSET = 0.0f */
        CHECK(buf[off + 6u] == f_zero); /* ZMIN    = 0.0f */
        CHECK(buf[off + 7u] == f_one);  /* ZMAX    = 1.0f */
    }

    /* Setting viewport 0 afterwards must override slot 0 while keeping slot 15 primed. */
    gm_native_gfx_viewport_t vp0 = {0.0f, 0.0f, 640.0f, 480.0f, 0.0f, 1.0f, true};
    CHECK(gm_native_gfx_encoder_set_viewport(&enc, 0u, &vp0));
    CHECK(gm_native_gfx_ib_chain_finalize(&chain, false));

    gm_native_gfx_ib_oracle_t oracle;
    CHECK(gm_native_oracle_parse_chain(&oracle, &chain));
    uint32_t v = 0u;
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_02843C_PA_CL_VPORT_XSCALE, &v));
    CHECK(v == gm_native_f32_to_u32(320.0f));
    CHECK(gm_native_oracle_get_reg(
        &oracle, GM_NATIVE_R_02843C_PA_CL_VPORT_XSCALE + 15u * GM_NATIVE_PA_CL_VPORT_STRIDE, &v));
    CHECK(v == f_one);

    /* 3. encode_gfx_render_pass preamble integration + GARNET_NATIVE_NO_VPORT_PRIME=1 toggle. */
    gm_native_gpu_profile_t prof = {};
    CHECK(gm_native_gpu_profile_from_geometry(&prof, GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u));
    gm_native_gfx12_preamble_config_t pre = {};
    pre.gpu_profile = prof;
    pre.attr_ring_va = 0x0000000200000000ull;
    pre.address32_hi = 0x00000002u;
    pre.border_color_va = 0x0000000201000000ull;
    pre.max_render_backends = 8u;
    pre.wa = gm_native_gfx12_default_wa_config(2680u);

    gm::native::NativeGfxRenderPassSpec spec;
    spec.screen_scissor = {0u, 0u, 1280u, 720u};
    spec.initial_viewport = {0.0f, 0.0f, 1280.0f, 720.0f, 0.0f, 1.0f, true};
    spec.initial_scissor = {0u, 0u, 1280u, 720u};
    spec.initial_raster = gm_native_gfx_default_metal_raster_state();
    spec.initial_pipeline = make_basic_pipeline(false);
    spec.emit_preamble = true;
    spec.validate_with_oracle = true;

    unsetenv("GARNET_NATIVE_NO_VPORT_PRIME");
    std::vector<uint32_t> ib_on(4096u, 0u);
    gm_native_gfx_ib_chain_t chain_on;
    gm_native_gfx_ib_chain_init(&chain_on, 512u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain_on, ib_on.data(), 0x0000000191000000ull,
                                           static_cast<uint32_t>(ib_on.size())));
    gm::native::NativeGfxSubmitResult res_on;
    CHECK(gm::native::encode_gfx_render_pass(spec, &pre, chain_on, res_on));
    CHECK(res_on.ok);
    uint32_t vp15_val = 0u;
    CHECK(gm_native_oracle_get_reg(
        &res_on.oracle,
        GM_NATIVE_R_02843C_PA_CL_VPORT_XSCALE + 15u * GM_NATIVE_PA_CL_VPORT_STRIDE,
        &vp15_val));
    CHECK(vp15_val == f_one);

    setenv("GARNET_NATIVE_NO_VPORT_PRIME", "1", 1);
    std::vector<uint32_t> ib_off(4096u, 0u);
    gm_native_gfx_ib_chain_t chain_off;
    gm_native_gfx_ib_chain_init(&chain_off, 512u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain_off, ib_off.data(), 0x0000000192000000ull,
                                           static_cast<uint32_t>(ib_off.size())));
    gm::native::NativeGfxSubmitResult res_off;
    CHECK(gm::native::encode_gfx_render_pass(spec, &pre, chain_off, res_off));
    unsetenv("GARNET_NATIVE_NO_VPORT_PRIME");
    CHECK(res_off.ok);
    CHECK(!gm_native_oracle_get_reg(
        &res_off.oracle,
        GM_NATIVE_R_02843C_PA_CL_VPORT_XSCALE + 15u * GM_NATIVE_PA_CL_VPORT_STRIDE,
        &vp15_val));
    CHECK(res_on.total_ib_dwords >= res_off.total_ib_dwords + 128u);

    return 0;
}

static int test_cb_rounding_and_sx_mrt_8bit_10bit_parity() {
    ++g_tests_run;

    /* All 8/10-bit normalized and sRGB color targets must encode CB_COLOR_INFO.ROUND_MODE = 0
     * (ROUND_BY_HALF = round-to-nearest), never ROUND_TRUNCATE. */
    const gm_native_gfx_format_t norm_fmts[] = {
        GM_NATIVE_FMT_A8_UNORM,
        static_cast<gm_native_gfx_format_t>(10u), /* R8Unorm */
        static_cast<gm_native_gfx_format_t>(11u), /* R8Unorm_sRGB */
        static_cast<gm_native_gfx_format_t>(12u), /* R8Snorm */
        static_cast<gm_native_gfx_format_t>(30u), /* RG8Unorm */
        static_cast<gm_native_gfx_format_t>(31u), /* RG8Unorm_sRGB */
        static_cast<gm_native_gfx_format_t>(32u), /* RG8Snorm */
        GM_NATIVE_FMT_RGBA8_UNORM,
        GM_NATIVE_FMT_RGBA8_SRGB,
        static_cast<gm_native_gfx_format_t>(72u), /* RGBA8Snorm */
        GM_NATIVE_FMT_BGRA8_UNORM,
        GM_NATIVE_FMT_BGRA8_SRGB,
        GM_NATIVE_FMT_RGB10A2_UNORM,
        GM_NATIVE_FMT_BGR10A2_UNORM,
    };
    for (gm_native_gfx_format_t f : norm_fmts) {
        uint32_t info = 0u;
        CHECK(gm_native_gfx_encode_cb_color_info(f, false, &info));
        CHECK((info & GM_NATIVE_CB_INFO_ROUND_TRUNCATE) == GM_NATIVE_CB_INFO_ROUND_BY_HALF);
        CHECK((info & GM_NATIVE_CB_INFO_BLEND_CLAMP) != 0u);
    }

    /* Float, XR10 (RGBA16F-backed), and integer targets must set ROUND_TRUNCATE (bit 18). */
    const gm_native_gfx_format_t trunc_fmts[] = {
        GM_NATIVE_FMT_RGBA16_FLOAT,
        GM_NATIVE_FMT_R32_FLOAT,
        GM_NATIVE_FMT_RGBA32_FLOAT,
        GM_NATIVE_FMT_BGRA10_XR,
        GM_NATIVE_FMT_BGR10_XR,
        static_cast<gm_native_gfx_format_t>(73u), /* RGBA8Uint */
        static_cast<gm_native_gfx_format_t>(91u), /* RGB10A2Uint */
    };
    for (gm_native_gfx_format_t f : trunc_fmts) {
        uint32_t info = 0u;
        CHECK(gm_native_gfx_encode_cb_color_info(f, false, &info));
        CHECK((info & GM_NATIVE_CB_INFO_ROUND_TRUNCATE) != 0u);
    }

    /* FP16 RNE export classification: 8-bit normalized/sRGB yes; FP16 / 10-bit FP32 export no. */
    CHECK(gm_native_gfx_format_needs_fp16_rne_export(GM_NATIVE_FMT_RGBA8_UNORM));
    CHECK(gm_native_gfx_format_needs_fp16_rne_export(GM_NATIVE_FMT_BGRA8_UNORM));
    CHECK(gm_native_gfx_format_needs_fp16_rne_export(GM_NATIVE_FMT_BGRA8_SRGB));
    CHECK(gm_native_gfx_format_needs_fp16_rne_export(GM_NATIVE_FMT_A8_UNORM));
    CHECK(gm_native_gfx_format_needs_fp16_rne_export(static_cast<gm_native_gfx_format_t>(72u)));
    CHECK(!gm_native_gfx_format_needs_fp16_rne_export(GM_NATIVE_FMT_RGBA16_FLOAT));
    CHECK(!gm_native_gfx_format_needs_fp16_rne_export(GM_NATIVE_FMT_BGRA10_XR));
    CHECK(!gm_native_gfx_format_needs_fp16_rne_export(GM_NATIVE_FMT_RGB10A2_UNORM));
    CHECK(!gm_native_gfx_format_needs_fp16_rne_export(GM_NATIVE_FMT_BGR10A2_UNORM));

    /* SX_PS_DOWNCONVERT / SX_BLEND_OPT_EPSILON parity for 8-bit sRGB and SNORM targets. */
    uint32_t dc = 0u, eps = 0u, opt = 0u;
    gm_native_gfx_sx_mrt_params(static_cast<gm_native_gfx_format_t>(11u), &dc, &eps, &opt);
    CHECK(dc == 5u && eps == 0u && opt == 2u); /* R8Unorm_sRGB */
    gm_native_gfx_sx_mrt_params(static_cast<gm_native_gfx_format_t>(31u), &dc, &eps, &opt);
    CHECK(dc == 5u && eps == 0u && opt == 2u); /* RG8Unorm_sRGB */
    gm_native_gfx_sx_mrt_params(static_cast<gm_native_gfx_format_t>(12u), &dc, &eps, &opt);
    CHECK(dc == 5u && eps == 6u && opt == 2u); /* R8Snorm */
    gm_native_gfx_sx_mrt_params(static_cast<gm_native_gfx_format_t>(72u), &dc, &eps, &opt);
    CHECK(dc == 5u && eps == 6u && opt == 0u); /* RGBA8Snorm */
    gm_native_gfx_sx_mrt_params(GM_NATIVE_FMT_RGB10A2_UNORM, &dc, &eps, &opt);
    CHECK(dc == 0u && eps == 0u && opt == 0u); /* 32_ABGR full FP32 export */
    return 0;
}

static int test_single_draw_flat_viewport_and_rt_index_regs() {
    ++g_tests_run;

    std::vector<uint32_t> buf(512u, 0u);
    gm_native_gfx_ib_chain_t chain;
    gm_native_gfx_ib_chain_init(&chain, 512u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000170000000ull,
                                           static_cast<uint32_t>(buf.size())));
    gm_native_gfx_encoder_t enc;
    gm_native_gfx_encoder_init(&enc, &chain, nullptr, nullptr);

    /* Overlapping viewports in a single draw require PA_CL_CLIP_CNTL.VTE_VPORT_PROVOKE_DISABLE == 0
     * and PA_CL_VS_OUT_CNTL.{USE_VTX_VP_INDX, USE_VTX_RT_INDX, MISC_VEC_ENA, MISC_SIDE_BUS_ENA}. */
    gm_native_gfx_viewport_t vp0 = {0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f, true};
    gm_native_gfx_viewport_t vp1 = {32.0f, 32.0f, 64.0f, 64.0f, 0.0f, 1.0f, true};
    CHECK(gm_native_gfx_encoder_set_viewport(&enc, 0u, &vp0));
    CHECK(gm_native_gfx_encoder_set_viewport(&enc, 1u, &vp1));

    gm_native_gfx_raster_state_t rs = gm_native_gfx_default_metal_raster_state();
    rs.vs_writes_viewport_index = true;
    rs.vs_writes_rt_index = true;
    CHECK(gm_native_gfx_encoder_set_raster_state(&enc, &rs));
    CHECK(gm_native_gfx_ib_chain_finalize(&chain, false));

    gm_native_gfx_ib_oracle_t oracle;
    CHECK(gm_native_oracle_parse_chain(&oracle, &chain));

    uint32_t clip_cntl = 0u, vs_out = 0u;
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028810_PA_CL_CLIP_CNTL, &clip_cntl));
    CHECK((clip_cntl & GM_NATIVE_PA_CL_CLIP_VTE_VPORT_PROVOKE_DISABLE) == 0u);

    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028818_PA_CL_VS_OUT_CNTL, &vs_out));
    CHECK((vs_out & GM_NATIVE_PA_CL_VS_OUT_USE_VTX_VP_INDX) != 0u);
    CHECK((vs_out & GM_NATIVE_PA_CL_VS_OUT_USE_VTX_RT_INDX) != 0u);
    CHECK((vs_out & GM_NATIVE_PA_CL_VS_OUT_MISC_VEC_ENA) != 0u);
    CHECK((vs_out & GM_NATIVE_PA_CL_VS_OUT_MISC_SIDE_BUS_ENA) != 0u);

    /* Flat SPI_PS_INPUT_CNTL encoding for vertex vs per-primitive mesh outputs. */
    const uint32_t flat_vtx = gm_native_gfx_encode_ps_input_cntl_flat(3u, 0u, false);
    CHECK((flat_vtx & 0x3Fu) == 3u);
    CHECK((flat_vtx & GM_NATIVE_SPI_PS_INPUT_FLAT_SHADE) != 0u);
    CHECK((flat_vtx & GM_NATIVE_SPI_PS_INPUT_PRIM_ATTR) == 0u);

    const uint32_t flat_prim = gm_native_gfx_encode_ps_input_cntl_flat(5u, 1u, true);
    CHECK((flat_prim & 0x3Fu) == 5u);
    CHECK(((flat_prim >> 8u) & 0x3u) == 1u);
    CHECK((flat_prim & GM_NATIVE_SPI_PS_INPUT_FLAT_SHADE) == 0u);
    CHECK((flat_prim & GM_NATIVE_SPI_PS_INPUT_PRIM_ATTR) != 0u);
    return 0;
}

int main() {
    if (test_icb_expander_is_ordered_in_the_render_ib() != 0)
        return 1;
    if (test_radv_gfx12_sx_hisz_db_override_parity() != 0)
        return 1;
    if (test_smart_gfx12_pass_barriers_and_scopes() != 0)
        return 1;
    if (test_all_six_rdna4_skus_ge_rings_and_preamble() != 0)
        return 1;
    if (test_dirty_state_elision_and_chained_ib_splitting() != 0)
        return 1;
    if (test_draw_shadow_invalidation() != 0)
        return 1;
    if (test_cb_to_tc_pws_barrier_packets() != 0)
        return 1;
    if (test_metal_graphics_semantics_registers() != 0)
        return 1;
    if (test_depth_stencil_and_gfx12_workarounds() != 0)
        return 1;
    if (test_color_targets_dual_source_and_alpha_to_coverage() != 0)
        return 1;
    if (test_compiler_db_shader_control_bits() != 0)
        return 1;
    if (test_draw_packets_barriers_and_runner_linux_contract() != 0)
        return 1;
    if (test_indirect_sgpr_timestamps_and_ift_contracts() != 0)
        return 1;
    if (test_occlusion_zpass_done_multi_sku() != 0)
        return 1;
    if (test_vertex_amp_and_msaa_sample_locations() != 0)
        return 1;
    if (test_programmed_sample_positions() != 0)
        return 1;
    if (test_depth_bounds_and_pool_append() != 0)
        return 1;
    if (test_pixel_shader_side_effects() != 0)
        return 1;
    if (test_guard_band_of_wide_primitives() != 0)
        return 1;
    if (test_primitive_binning_register_values() != 0)
        return 1;
    if (test_primitive_binning_in_render_pass() != 0)
        return 1;
    if (test_render_pass_coalesce_break_decisions() != 0)
        return 1;
    if (test_multisubpass_coalesced_pws_barriers() != 0)
        return 1;
    if (test_store_action_writeback_decisions() != 0)
        return 1;
    if (test_gfxoff_vport_prime_packet_and_env() != 0)
        return 1;
    if (test_cb_rounding_and_sx_mrt_8bit_10bit_parity() != 0)
        return 1;
    if (test_single_draw_flat_viewport_and_rt_index_regs() != 0)
        return 1;

    std::printf("PASS: test_native_m2_gfx (%d suites passed across all 6 RDNA 4 SKUs)\n",
                g_tests_run);
    return 0;
}
