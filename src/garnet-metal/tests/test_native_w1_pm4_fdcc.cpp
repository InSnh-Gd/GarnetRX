/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_w1_pm4_fdcc.cpp - Offline ASan+UBSan regression suite for:
 *   1. GFX12 SET_*_REG_PAIRS (0xB8/0xBA/0xBE) + RESET_FILTER_CAM & zero 0xB9/0xBB/0xBD
 *   2. Per-encoder shadow register cache + dirty bitset + raw PM4 invalidation
 *   3. Pre-baked static PSO PM4 chunk bit-for-bit parity & multi-draw dword savings
 *   4. Mesa 27 CB_COLOR0_FDCC_CONTROL (0x28C70) alignment (1x/2x/4x/8x + dynamic block size)
 *   5. Kill-switches: GARNET_NATIVE_PM4_PAIRS=0, GARNET_NATIVE_PM4_SHADOW=0, GARNET_FDCC_MODE
 */
#include "native/gm_native_gfx_pure.h"
#include "native/gm_native_gfx_runner.h"
#include "native/gm_native_gfx_state.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static int g_tests_run = 0;

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            std::fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond);             \
            return 1;                                                                         \
        }                                                                                     \
    } while (0)

static bool scan_no_forbidden_gfx11_opcodes(const uint32_t *buf, uint32_t len_dw) {
    uint32_t i = 0u;
    while (i < len_dw) {
        const uint32_t hdr = buf[i];
        const uint32_t pkt_type = (hdr >> 30) & 0x3u;
        if (pkt_type == 2u) {
            ++i;
            continue;
        }
        if (pkt_type != 3u)
            return false;
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t count_m1 = (hdr >> 16) & 0x3FFFu;
        if (gm_native_pm4_op_is_forbidden_gfx11_packed(op))
            return false;
        if (op == GM_NATIVE_PM4_OP_NOP && count_m1 == 0x3FFFu) {
            ++i;
            continue;
        }
        if (gm_native_pm4_op_is_gfx12_pairs(op)) {
            if ((hdr & GM_NATIVE_PM4_RESET_FILTER_CAM) == 0u)
                return false;
        }
        const uint32_t payload_dw = count_m1 + 1u;
        if (i + 1u + payload_dw > len_dw)
            return false;
        i += 1u + payload_dw;
    }
    return true;
}

static bool scan_has_any_pairs_opcode(const uint32_t *buf, uint32_t len_dw) {
    uint32_t i = 0u;
    while (i < len_dw) {
        const uint32_t hdr = buf[i];
        const uint32_t pkt_type = (hdr >> 30) & 0x3u;
        if (pkt_type == 2u) {
            ++i;
            continue;
        }
        if (pkt_type != 3u)
            return false;
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t count_m1 = (hdr >> 16) & 0x3FFFu;
        if (op == GM_NATIVE_PM4_OP_NOP && count_m1 == 0x3FFFu) {
            ++i;
            continue;
        }
        if (gm_native_pm4_op_is_gfx12_pairs(op))
            return true;
        const uint32_t payload_dw = count_m1 + 1u;
        if (i + 1u + payload_dw > len_dw)
            return false;
        i += 1u + payload_dw;
    }
    return false;
}

static gm_native_gfx_pipeline_state_t make_sample_pso(uint64_t gs_va,
                                                      uint64_t ps_va,
                                                      uint32_t salt) {
    gm_native_gfx_pipeline_state_t p = {};
    p.gs_code_va = gs_va;
    p.gs_rsrc1 = 0x04000010u + salt;
    p.gs_rsrc2 = 0x00020010u + (salt << 1);
    p.gs_rsrc3 = 0xFFFFFDFDu;
    p.gs_rsrc4 = (127u << 16) | (1u << 11) | 0x3FFu;
    p.gs_wave32 = (salt & 1u) != 0u;

    p.ps_code_va = ps_va;
    if (ps_va != 0ull) {
        p.ps_rsrc1 = 0x04000008u + salt;
        p.ps_rsrc2 = 0x00000014u + salt;
        p.ps_rsrc3 = 0x0000FFFFu;
        p.ps_rsrc4 = (1u << 10) | 0x3FFu;
        p.ps_wave32 = true;
    }

    p.spi_gs_out_config_ps = 0x00000002u + (salt & 1u);
    p.spi_shader_idx_format = 1u;
    p.spi_shader_pos_format = 4u;
    p.spi_shader_z_format = 0u;
    p.spi_shader_col_format = ps_va ? 4u : 0u;
    p.spi_ps_input_ena = ps_va ? 0x00000003u : 0u;
    p.spi_ps_input_addr = ps_va ? 0x00000003u : 0u;
    p.spi_ps_in_control = 0x00000002u;
    p.num_ps_inputs = ps_va ? 2u : 0u;
    p.spi_ps_input_cntl[0] = 0x00000000u + (salt & 3u);
    p.spi_ps_input_cntl[1] = 0x00000001u + (salt & 3u);
    p.vgt_gs_instance_cnt = (1u << 2);
    p.vgt_primitiveid_en = (salt & 1u);
    p.ge_cntl = (128u & 0x1FFu) | (256u << 9);
    p.ge_ngg_subgrp_cntl = 1u;
    p.ge_max_output_per_subgroup = 256u;
    return p;
}

static bool oracle_regs_equal(const gm_native_gfx_ib_oracle_t &a,
                              const gm_native_gfx_ib_oracle_t &b) {
    if (a.reg_count != b.reg_count)
        return false;
    for (uint32_t i = 0u; i < a.reg_count; ++i) {
        if (!a.regs[i].valid)
            continue;
        uint32_t vb = 0u;
        if (!gm_native_oracle_get_reg(&b, a.regs[i].reg_addr, &vb))
            return false;
        if (vb != a.regs[i].value)
            return false;
    }
    return true;
}

/* 1. Raw 0xB8/0xBA/0xBE emitters, RESET_FILTER_CAM, oracle validation & forbidden 0xB9/0xBB/0xBD. */
static int test_gfx12_pairs_encoding_and_oracle_guards() {
    ++g_tests_run;

    std::vector<uint32_t> buf(256u, 0u);
    gm_native_gfx_ib_chain_t chain;
    gm_native_gfx_ib_chain_init(&chain, 64u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x10000000ull,
                                           static_cast<uint32_t>(buf.size())));

    const gm_native_reg_pair_t ctx_pairs[3] = {
        {GM_NATIVE_R_02806C_DB_SHADER_CONTROL, 0x00000810u},
        {GM_NATIVE_R_02807C_DB_ALPHA_TO_MASK,  0x00000001u},
        {GM_NATIVE_R_028088_DB_STENCIL_REF,    0x0000AA55u},
    };
    const gm_native_reg_pair_t sh_pairs[2] = {
        {GM_NATIVE_R_00B018_SPI_SHADER_PGM_RSRC3_PS, 0x0000FFFFu},
        {GM_NATIVE_R_00B0C4_SPI_SHADER_GS_OUT_CONFIG_PS, 0x00000002u},
    };
    const gm_native_reg_pair_t ucfg_pairs[2] = {
        {GM_NATIVE_R_030928_GE_INDX_OFFSET, 7u},
        {GM_NATIVE_R_030968_VGT_INSTANCE_BASE_ID, 3u},
    };

    CHECK(gm_native_gfx_emit_set_ctx_reg_pairs(&chain, ctx_pairs, 3u));
    CHECK(gm_native_gfx_emit_set_sh_reg_pairs(&chain, sh_pairs, 2u));
    CHECK(gm_native_gfx_emit_set_ucfg_reg_pairs(&chain, ucfg_pairs, 2u));

    /* Reject consecutive equal offsets (Mesa 27 sid.h:264). */
    const gm_native_reg_pair_t dup_pairs[2] = {
        {GM_NATIVE_R_028088_DB_STENCIL_REF, 1u},
        {GM_NATIVE_R_028088_DB_STENCIL_REF, 2u},
    };
    CHECK(!gm_native_gfx_emit_set_ctx_reg_pairs(&chain, dup_pairs, 2u));

    /* Verify exact dwords: 3*(1+6) -> ctx=7 dw, sh=5 dw, ucfg=5 dw = 17 dw (vs 21 unpaired). */
    const uint32_t len = gm_native_gfx_ib_active(&chain)->len_dw;
    CHECK(len == 17u);
    CHECK(scan_no_forbidden_gfx11_opcodes(buf.data(), len));

    CHECK(((buf[0] >> 8) & 0xFFu) == GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS);
    CHECK((buf[0] & GM_NATIVE_PM4_RESET_FILTER_CAM) != 0u);
    CHECK(((buf[0] >> 16) & 0x3FFFu) == 5u);

    CHECK(((buf[7] >> 8) & 0xFFu) == GM_NATIVE_PM4_OP_SET_SH_REG_PAIRS);
    CHECK((buf[7] & GM_NATIVE_PM4_RESET_FILTER_CAM) != 0u);
    CHECK(((buf[7] >> 16) & 0x3FFFu) == 3u);

    CHECK(((buf[12] >> 8) & 0xFFu) == GM_NATIVE_PM4_OP_SET_UCONFIG_REG_PAIRS);
    CHECK((buf[12] & GM_NATIVE_PM4_RESET_FILTER_CAM) != 0u);
    CHECK(((buf[12] >> 16) & 0x3FFFu) == 3u);

    gm_native_gfx_ib_oracle_t oracle;
    CHECK(gm_native_oracle_parse_chain(&oracle, &chain));
    CHECK(oracle.ctx_pairs_pkts == 1u);
    CHECK(oracle.sh_pairs_pkts == 1u);
    CHECK(oracle.ucfg_pairs_pkts == 1u);
    CHECK(oracle.pairs_missing_reset_cam == 0u);
    CHECK(oracle.forbidden_gfx11_packed_pkts == 0u);

    uint32_t v = 0u;
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_02806C_DB_SHADER_CONTROL, &v) && v == 0x00000810u);
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028088_DB_STENCIL_REF, &v) && v == 0x0000AA55u);
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_00B0C4_SPI_SHADER_GS_OUT_CONFIG_PS, &v) && v == 0x00000002u);
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_030968_VGT_INSTANCE_BASE_ID, &v) && v == 3u);

    /* Oracle must reject forbidden GFX11 PACKED opcodes (0xB9, 0xBB, 0xBD). */
    for (uint32_t bad_op : {0xB9u, 0xBBu, 0xBDu}) {
        uint32_t bad_ib[4] = {
            gm_native_pm4_pkt3_pairs(bad_op, 2u), 1u, 0u, 0u
        };
        gm_native_gfx_ib_oracle_t bo;
        gm_native_oracle_init(&bo);
        CHECK(!gm_native_oracle_parse_chunk(&bo, bad_ib, 4u, nullptr, nullptr));
        CHECK(bo.forbidden_gfx11_packed_pkts == 1u);
    }

    /* Oracle must reject PAIRS missing RESET_FILTER_CAM. */
    uint32_t nocam_ib[5] = {
        gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS, 3u),
        gm_native_gfx12_ctx_reg_off(GM_NATIVE_R_02806C_DB_SHADER_CONTROL), 1u,
        gm_native_gfx12_ctx_reg_off(GM_NATIVE_R_028088_DB_STENCIL_REF), 2u,
    };
    gm_native_gfx_ib_oracle_t nc;
    gm_native_oracle_init(&nc);
    CHECK(!gm_native_oracle_parse_chunk(&nc, nocam_ib, 5u, nullptr, nullptr));
    CHECK(nc.pairs_missing_reset_cam == 1u);

    /* Oracle must reject consecutive equal offsets inside PAIRS. */
    uint32_t eqoff_ib[5] = {
        gm_native_pm4_pkt3_pairs(GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS, 3u),
        gm_native_gfx12_ctx_reg_off(GM_NATIVE_R_028088_DB_STENCIL_REF), 1u,
        gm_native_gfx12_ctx_reg_off(GM_NATIVE_R_028088_DB_STENCIL_REF), 2u,
    };
    gm_native_gfx_ib_oracle_t eo;
    gm_native_oracle_init(&eo);
    CHECK(!gm_native_oracle_parse_chunk(&eo, eqoff_ib, 5u, nullptr, nullptr));
    CHECK(eo.malformed_packets >= 1u);

    /* Oracle must reject odd payload length inside PAIRS. */
    uint32_t odd_ib[4] = {
        gm_native_pm4_pkt3_pairs(GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS, 2u),
        gm_native_gfx12_ctx_reg_off(GM_NATIVE_R_028088_DB_STENCIL_REF), 1u, 2u,
    };
    gm_native_gfx_ib_oracle_t od;
    gm_native_oracle_init(&od);
    CHECK(!gm_native_oracle_parse_chunk(&od, odd_ib, 4u, nullptr, nullptr));
    CHECK(od.malformed_packets >= 1u);

    /* Batch encoder deduplicates same addr (last write wins) and splits contiguous runs >= 2. */
    const gm_native_reg_pair_t mixed[6] = {
        {GM_NATIVE_R_02806C_DB_SHADER_CONTROL, 0x1111u},
        {GM_NATIVE_R_028070_DB_DEPTH_CONTROL,  0x2222u},
        {GM_NATIVE_R_028074_DB_STENCIL_CONTROL, 0x3333u}, /* contiguous run of 3 -> SET (5 dw) */
        {GM_NATIVE_R_028088_DB_STENCIL_REF,    0x4444u},
        {GM_NATIVE_R_028088_DB_STENCIL_REF,    0x5555u}, /* duplicate overrides -> 0x5555 */
        {GM_NATIVE_R_02807C_DB_ALPHA_TO_MASK,  0x6666u}, /* isolated pair with 0x28088 -> PAIRS (5 dw) */
    };
    uint32_t out_buf[32] = {};
    gm_native_pm4_batch_stats_t bstats = {};
    CHECK(gm_native_pm4_encode_reg_batch(
        out_buf, 32u,
        GM_NATIVE_PM4_OP_SET_CONTEXT_REG, GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS,
        GM_NATIVE_GFX12_CONTEXT_REG_BASE, gm_native_gfx12_is_ctx_reg,
        mixed, 6u, true, &bstats));
    CHECK(bstats.dwords_written == 10u);
    CHECK(bstats.pairs_pkts == 1u);
    CHECK(bstats.pairs_regs == 2u);
    CHECK(bstats.dwords_saved_vs_unpaired == 1u);
    CHECK(scan_no_forbidden_gfx11_opcodes(out_buf, bstats.dwords_written));

    gm_native_gfx_ib_oracle_t mo;
    gm_native_oracle_init(&mo);
    CHECK(gm_native_oracle_parse_chunk(&mo, out_buf, bstats.dwords_written, nullptr, nullptr));
    CHECK(gm_native_oracle_get_reg(&mo, GM_NATIVE_R_028088_DB_STENCIL_REF, &v) && v == 0x5555u);
    CHECK(gm_native_oracle_get_reg(&mo, GM_NATIVE_R_02807C_DB_ALPHA_TO_MASK, &v) && v == 0x6666u);
    CHECK(gm_native_oracle_get_reg(&mo, GM_NATIVE_R_028074_DB_STENCIL_CONTROL, &v) && v == 0x3333u);

    /* Kill-switch: GARNET_NATIVE_PM4_PAIRS=0 emits zero PAIRS opcodes. */
    setenv("GARNET_NATIVE_PM4_PAIRS", "0", 1);
    CHECK(!gm_native_pm4_pairs_enabled());
    std::vector<uint32_t> nopair_buf(512u, 0u);
    gm_native_gfx_ib_chain_t np_chain;
    gm_native_gfx_ib_chain_init(&np_chain, 64u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&np_chain, nopair_buf.data(), 0x10000000ull,
                                           static_cast<uint32_t>(nopair_buf.size())));
    gm_native_gfx_encoder_t np_enc;
    gm_native_gfx_encoder_init(&np_enc, &np_chain, nullptr, nullptr);
    CHECK(!np_enc.enable_pairs);
    const gm_native_gfx_pipeline_state_t pso = make_sample_pso(0x20000000ull, 0x20001000ull, 1u);
    CHECK(gm_native_gfx_encoder_set_pipeline(&np_enc, &pso));
    const uint32_t np_len = gm_native_gfx_ib_active(&np_chain)->len_dw;
    CHECK(!scan_has_any_pairs_opcode(nopair_buf.data(), np_len));
    CHECK(scan_no_forbidden_gfx11_opcodes(nopair_buf.data(), np_len));
    unsetenv("GARNET_NATIVE_PM4_PAIRS");
    CHECK(gm_native_pm4_pairs_enabled());

    return 0;
}

/* 2. Shadow bitset elision, pass boundary reset, raw PM4 invalidation & SHADOW=0 kill-switch. */
static int test_shadow_bitset_reset_and_raw_invalidation() {
    ++g_tests_run;

    std::vector<uint32_t> buf(2048u, 0u);
    gm_native_gfx_ib_chain_t chain;
    gm_native_gfx_ib_chain_init(&chain, 64u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x10000000ull,
                                           static_cast<uint32_t>(buf.size())));

    gm_native_gfx_encoder_t enc;
    gm_native_gfx_encoder_init(&enc, &chain, nullptr, nullptr);
    CHECK(enc.enable_pairs && enc.enable_shadow);

    const gm_native_gfx_pipeline_state_t pso = make_sample_pso(0x20000000ull, 0x20001000ull, 0u);
    CHECK(gm_native_gfx_encoder_set_pipeline(&enc, &pso));
    CHECK(gm_native_gfx_encoder_draw_auto(&enc, GM_NATIVE_PRIM_TRILIST, 3u, 1u, 10u, 20u, nullptr));
    const uint32_t len_after_draw1 = gm_native_gfx_ib_active(&chain)->len_dw;
    CHECK(enc.ucfg_pairs_pkts >= 1u); /* GE_INDX_OFFSET + VGT_INSTANCE_BASE_ID compressed via 0xBE */

    /* Repeat identical PSO + draw: zero extra register packets! */
    const uint32_t ctx_w1 = enc.ctx_reg_writes;
    const uint32_t sh_w1 = enc.sh_reg_writes;
    const uint32_t ucfg_w1 = enc.ucfg_reg_writes;
    CHECK(gm_native_gfx_encoder_set_pipeline(&enc, &pso));
    CHECK(gm_native_gfx_encoder_draw_auto(&enc, GM_NATIVE_PRIM_TRILIST, 3u, 1u, 10u, 20u, nullptr));
    const uint32_t len_after_draw2 = gm_native_gfx_ib_active(&chain)->len_dw;
    CHECK(enc.ctx_reg_writes == ctx_w1);
    CHECK(enc.sh_reg_writes == sh_w1);
    CHECK(enc.ucfg_reg_writes == ucfg_w1);
    CHECK(enc.ctx_reg_elisions > 0u);
    CHECK(enc.sh_reg_elisions > 0u);
    CHECK(enc.ucfg_reg_elisions > 0u);
    CHECK(enc.prim_type_elisions == 1u);
    CHECK(enc.num_instances_elisions == 1u);
    CHECK(len_after_draw2 - len_after_draw1 == 3u); /* Only DRAW_INDEX_AUTO (3 dw)! */

    /* Pass/IB boundary reset forces full re-emit. */
    gm_native_gfx_encoder_reset_shadow(&enc);
    CHECK(enc.shadow_reset_count == 1u);
    CHECK(gm_native_gfx_encoder_set_pipeline(&enc, &pso));
    CHECK(enc.ctx_reg_writes > ctx_w1);
    CHECK(enc.sh_reg_writes > sh_w1);

    /* Raw/external PM4 injection invalidates shadow cleanly. */
    const uint32_t ctx_w2 = enc.ctx_reg_writes;
    const uint32_t raw_nop[2] = {GM_NATIVE_PM4_PKT3_NOP1, GM_NATIVE_PM4_PKT3_NOP1};
    CHECK(gm_native_gfx_encoder_emit_raw_pm4(&enc, raw_nop, 2u));
    CHECK(enc.shadow_reset_count == 2u);
    CHECK(gm_native_gfx_encoder_set_pipeline(&enc, &pso));
    CHECK(enc.ctx_reg_writes > ctx_w2);

    const uint32_t total_len = gm_native_gfx_ib_active(&chain)->len_dw;
    CHECK(scan_no_forbidden_gfx11_opcodes(buf.data(), total_len));
    gm_native_gfx_ib_oracle_t oracle;
    CHECK(gm_native_oracle_parse_chain(&oracle, &chain));
    CHECK(oracle.forbidden_gfx11_packed_pkts == 0u);
    CHECK(oracle.pairs_missing_reset_cam == 0u);

    /* Kill-switch: GARNET_NATIVE_PM4_SHADOW=0 disables elision completely. */
    setenv("GARNET_NATIVE_PM4_SHADOW", "0", 1);
    CHECK(!gm_native_pm4_shadow_enabled());
    std::vector<uint32_t> nosh_buf(2048u, 0u);
    gm_native_gfx_ib_chain_t ns_chain;
    gm_native_gfx_ib_chain_init(&ns_chain, 64u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&ns_chain, nosh_buf.data(), 0x10000000ull,
                                           static_cast<uint32_t>(nosh_buf.size())));
    gm_native_gfx_encoder_t ns_enc;
    gm_native_gfx_encoder_init(&ns_enc, &ns_chain, nullptr, nullptr);
    CHECK(!ns_enc.enable_shadow);
    CHECK(gm_native_gfx_encoder_set_pipeline(&ns_enc, &pso));
    const uint32_t ns_len1 = gm_native_gfx_ib_active(&ns_chain)->len_dw;
    CHECK(gm_native_gfx_encoder_set_pipeline(&ns_enc, &pso));
    const uint32_t ns_len2 = gm_native_gfx_ib_active(&ns_chain)->len_dw;
    CHECK(ns_enc.ctx_reg_elisions == 0u && ns_enc.sh_reg_elisions == 0u);
    CHECK(ns_len2 == ns_len1 * 2u);
    unsetenv("GARNET_NATIVE_PM4_SHADOW");
    CHECK(gm_native_pm4_shadow_enabled());

    return 0;
}

/* 3. Pre-baked static PSO PM4 bit-for-bit parity & multi-draw dword reduction benchmark. */
static int test_prebaked_pso_parity_and_multidraw_savings() {
    ++g_tests_run;

    const gm_native_gfx_pipeline_state_t pso_a = make_sample_pso(0x20000000ull, 0x20001000ull, 0u);
    const gm_native_gfx_pipeline_state_t pso_b = make_sample_pso(0x20002000ull, 0x20003000ull, 1u);
    const gm_native_gfx_pipeline_state_t pso_z = make_sample_pso(0x20004000ull, 0ull, 2u);

    /* Extra static PSO fields test (CB_SHADER_MASK, CB_BLEND*, DB_SHADER_CONTROL, PA_CL_VS_OUT_CNTL). */
    gm_native_gfx_pso_bake_extra_t extra = {};
    extra.has_cb_shader_mask = true;
    extra.cb_shader_mask = 0xFu;
    extra.has_cb_blend = true;
    extra.cb_blend_control[0] = GM_NATIVE_CB_BLEND_ENABLE |
                                GM_NATIVE_CB_BLEND_COLOR_SRC(GM_NATIVE_BLEND_SRC_ALPHA) |
                                GM_NATIVE_CB_BLEND_COLOR_DST(GM_NATIVE_BLEND_ONE_MINUS_SRC_ALPHA);
    extra.has_db_shader_control = true;
    extra.db_shader_control = GM_NATIVE_DB_SC_Z_ORDER(GM_NATIVE_DB_SC_Z_ORDER_EARLY_Z_THEN_LATE_Z) |
                              GM_NATIVE_DB_SC_DEPTH_BEFORE_SHADER;
    extra.has_pa_cl_vs_out_cntl = true;
    extra.pa_cl_vs_out_cntl = GM_NATIVE_PA_CL_VS_OUT_CLIP_DIST_MASK(0x3u) |
                              GM_NATIVE_PA_CL_VS_OUT_CCDIST0_VEC_ENA;

    gm_native_gfx_pso_pm4_chunk_t baked_a, baked_b, baked_z, baked_extra;
    CHECK(gm_native_gfx_bake_pipeline_pm4(&pso_a, nullptr, true, &baked_a));
    CHECK(gm_native_gfx_bake_pipeline_pm4(&pso_b, nullptr, true, &baked_b));
    CHECK(gm_native_gfx_bake_pipeline_pm4(&pso_z, nullptr, true, &baked_z));
    CHECK(gm_native_gfx_bake_pipeline_pm4(&pso_a, &extra, true, &baked_extra));
    CHECK(baked_a.pairs_pkts >= 1u);
    CHECK(baked_extra.pairs_pkts >= 1u);
    CHECK(scan_no_forbidden_gfx11_opcodes(baked_a.dwords, baked_a.len_dw));
    CHECK(scan_no_forbidden_gfx11_opcodes(baked_extra.dwords, baked_extra.len_dw));
    CHECK(!baked_z.has_ps);

    /* Bit-for-bit parity between reference set_pipeline and bind_baked_pipeline (color + depth-only). */
    for (int mode = 0; mode < 2; ++mode) {
        const gm_native_gfx_pipeline_state_t &ref_pso = (mode == 0) ? pso_a : pso_z;
        const gm_native_gfx_pso_pm4_chunk_t &ref_baked = (mode == 0) ? baked_a : baked_z;

        std::vector<uint32_t> ref_buf(512u, 0u), bak_buf(512u, 0u);
        gm_native_gfx_ib_chain_t rc, bc;
        gm_native_gfx_ib_chain_init(&rc, 64u);
        gm_native_gfx_ib_chain_init(&bc, 64u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&rc, ref_buf.data(), 0x10000000ull, 512u));
        CHECK(gm_native_gfx_ib_chain_add_chunk(&bc, bak_buf.data(), 0x10000000ull, 512u));

        gm_native_gfx_encoder_t re, be;
        gm_native_gfx_encoder_init(&re, &rc, nullptr, nullptr);
        gm_native_gfx_encoder_init(&be, &bc, nullptr, nullptr);
        re.enable_pairs = false;
        re.enable_shadow = false;
        be.enable_pairs = true;
        be.enable_shadow = true;

        CHECK(gm_native_gfx_encoder_set_pipeline(&re, &ref_pso));
        CHECK(gm_native_gfx_encoder_bind_baked_pipeline(&be, &ref_pso, &ref_baked));
        CHECK(be.pso_chunks_emitted == 1u);
        CHECK(be.pso_chunk_dwords == ref_baked.len_dw);
        CHECK(scan_no_forbidden_gfx11_opcodes(bak_buf.data(), gm_native_gfx_ib_active(&bc)->len_dw));

        gm_native_gfx_ib_oracle_t ro, bo;
        CHECK(gm_native_oracle_parse_chain(&ro, &rc));
        CHECK(gm_native_oracle_parse_chain(&bo, &bc));
        CHECK(oracle_regs_equal(ro, bo));
        CHECK(gm_native_gfx_ib_active(&bc)->len_dw < gm_native_gfx_ib_active(&rc)->len_dw);

        /* Re-binding same baked PSO must emit ZERO extra register dwords. */
        const uint32_t before = gm_native_gfx_ib_active(&bc)->len_dw;
        CHECK(gm_native_gfx_encoder_bind_baked_pipeline(&be, &ref_pso, &ref_baked));
        CHECK(gm_native_gfx_ib_active(&bc)->len_dw == before);
    }

    /* Verify extra static fields were encoded cleanly into baked_extra. */
    gm_native_gfx_ib_oracle_t xo;
    gm_native_oracle_init(&xo);
    CHECK(gm_native_oracle_parse_chunk(&xo, baked_extra.dwords, baked_extra.len_dw, nullptr, nullptr));
    uint32_t v = 0u;
    CHECK(gm_native_oracle_get_reg(&xo, GM_NATIVE_R_028854_CB_SHADER_MASK, &v) && v == 0xFu);
    CHECK(gm_native_oracle_get_reg(&xo, GM_NATIVE_R_028780_CB_BLEND0_CONTROL, &v) && v == extra.cb_blend_control[0]);
    CHECK(gm_native_oracle_get_reg(&xo, GM_NATIVE_R_02806C_DB_SHADER_CONTROL, &v) && v == extra.db_shader_control);
    CHECK(gm_native_oracle_get_reg(&xo, GM_NATIVE_R_028818_PA_CL_VS_OUT_CNTL, &v) && v == extra.pa_cl_vs_out_cntl);

    /* Multi-draw dword reduction measurement: 16 draws (8 repeated A + 8 alternating A/B). */
    auto run_multidraw = [&](bool use_pairs, bool use_shadow, bool use_baked) -> uint32_t {
        std::vector<uint32_t> mb(8192u, 0u);
        gm_native_gfx_ib_chain_t mc;
        gm_native_gfx_ib_chain_init(&mc, 128u);
        gm_native_gfx_ib_chain_add_chunk(&mc, mb.data(), 0x10000000ull, static_cast<uint32_t>(mb.size()));
        gm_native_gfx_encoder_t me;
        gm_native_gfx_encoder_init(&me, &mc, nullptr, nullptr);
        me.enable_pairs = use_pairs;
        me.enable_shadow = use_shadow;
        for (uint32_t d = 0u; d < 16u; ++d) {
            const bool pick_b = (d >= 8u) && ((d & 1u) != 0u);
            const gm_native_gfx_pipeline_state_t &p = pick_b ? pso_b : pso_a;
            const gm_native_gfx_pso_pm4_chunk_t &b = pick_b ? baked_b : baked_a;
            if (use_baked) {
                gm_native_gfx_encoder_bind_baked_pipeline(&me, &p, &b);
            } else {
                gm_native_gfx_encoder_set_pipeline(&me, &p);
            }
            gm_native_gfx_encoder_draw_auto(&me, GM_NATIVE_PRIM_TRILIST, 3u, 1u, d, d * 2u, nullptr);
        }
        const uint32_t len = gm_native_gfx_ib_active(&mc)->len_dw;
        if (!scan_no_forbidden_gfx11_opcodes(mb.data(), len))
            return 0u;
        return len;
    };

    const uint32_t dw_baseline = run_multidraw(false, false, false);
    const uint32_t dw_pairs_only = run_multidraw(true, false, false);
    const uint32_t dw_shadow_only = run_multidraw(false, true, false);
    const uint32_t dw_full = run_multidraw(true, true, true);
    CHECK(dw_baseline > 0u && dw_pairs_only > 0u && dw_shadow_only > 0u && dw_full > 0u);

    std::printf(
        "  PM4 multi-draw (16 draws: 8 repeated + 8 alternating PSOs):\n"
        "    baseline (pairs=0, shadow=0):         %u dw\n"
        "    pairs-only (pairs=1, shadow=0):       %u dw (%.1f%% saved)\n"
        "    shadow-only (pairs=0, shadow=1):      %u dw (%.1f%% saved)\n"
        "    full W1 (pairs=1, shadow=1, baked):   %u dw (%.1f%% saved)\n",
        dw_baseline,
        dw_pairs_only, 100.0 * (double)(dw_baseline - dw_pairs_only) / (double)dw_baseline,
        dw_shadow_only, 100.0 * (double)(dw_baseline - dw_shadow_only) / (double)dw_baseline,
        dw_full, 100.0 * (double)(dw_baseline - dw_full) / (double)dw_baseline);

    CHECK(dw_pairs_only < dw_baseline);
    CHECK(dw_shadow_only < dw_baseline);
    CHECK(dw_full < dw_shadow_only);
    CHECK(dw_full < dw_baseline / 2u); /* >50% reduction! */

    return 0;
}

/* 4. Mesa 27 CB_COLOR0_FDCC_CONTROL (0x28C70) exact bitfields (1x/2x/4x/8x MSAA + dynamic block + env). */
static int test_mesa27_fdcc_control_alignment() {
    ++g_tests_run;

    const uint32_t samples[4] = {1u, 2u, 4u, 8u};
    const uint32_t expect_frags[4] = {0u, 0u, 2u, 3u};
    const uint8_t  blk_sizes[3] = {
        GM_NATIVE_CB_FDCC_MAX_COM_64B,
        GM_NATIVE_CB_FDCC_MAX_COM_128B,
        GM_NATIVE_CB_FDCC_MAX_COM_256B,
    };

    for (size_t si = 0; si < 4; ++si) {
        for (size_t bi = 0; bi < 3; ++bi) {
            std::vector<uint32_t> buf(512u, 0u);
            gm_native_gfx_ib_chain_t chain;
            gm_native_gfx_ib_chain_init(&chain, 64u);
            CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x10000000ull, 512u));
            gm_native_gfx_encoder_t enc;
            gm_native_gfx_encoder_init(&enc, &chain, nullptr, nullptr);

            gm_native_gfx_color_target_t rt = {};
            rt.enabled = true;
            rt.gpu_va = 0x0000000170000000ull;
            rt.format = GM_NATIVE_FMT_BGRA8_UNORM;
            rt.width = 256u;
            rt.height = 256u;
            rt.depth = 1u;
            rt.sample_count = samples[si];
            rt.swizzle_mode = 3u; /* SW_64KB_2D */
            rt.dcc_enable = true;
            rt.has_dcc_max_compressed_block_size = true;
            rt.dcc_max_compressed_block_size = blk_sizes[bi];
            rt.blend.write_mask = 0xFu;

            CHECK(gm_native_gfx_encoder_set_color_targets(&enc, &rt, 1u));
            gm_native_gfx_ib_oracle_t oracle;
            CHECK(gm_native_oracle_parse_chain(&oracle, &chain));

            uint32_t fdcc = 0u;
            CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028C70_CB_COLOR0_FDCC_CONTROL, &fdcc));
            CHECK(((fdcc >> 26) & 3u) == 0u);                    /* COMPRESSION_MODE = 0 */
            CHECK((fdcc & GM_NATIVE_CB_FDCC_MAX_UCOM_256B) != 0u);/* MAX_UNCOMPRESSED_BLOCK_SIZE = 1 (256B) */
            CHECK(((fdcc >> 5) & 3u) == blk_sizes[bi]);           /* dynamic MAX_COMPRESSED_BLOCK_SIZE */
            CHECK((fdcc & GM_NATIVE_CB_FDCC_EN_MAX_COMP_FRAG_OVRD) != 0u);
            CHECK(((fdcc >> 29) & 3u) == expect_frags[si]);       /* 8x->3, 4x->2, 1x/2x->0 */
            CHECK((fdcc & GM_NATIVE_CB_FDCC_FRAG_COMPRESS_DIS) == 0u);
        }
    }

    /* Default fallback when has_dcc_max_compressed_block_size==false uses 128B (1). */
    const uint32_t def_fdcc = gm_native_gfx_encode_fdcc_control(
        true, false, 8u, GM_NATIVE_CB_FDCC_MAX_COM_128B, -1);
    CHECK(((def_fdcc >> 5) & 3u) == GM_NATIVE_CB_FDCC_MAX_COM_128B);
    CHECK(((def_fdcc >> 29) & 3u) == 3u);

    /* Linear surface or dcc_enable=false always disables fragment compression. */
    CHECK(gm_native_gfx_encode_fdcc_control(true, true, 4u, 1u, -1) == GM_NATIVE_CB_FDCC_FRAG_COMPRESS_DIS);
    CHECK(gm_native_gfx_encode_fdcc_control(false, false, 4u, 1u, -1) == GM_NATIVE_CB_FDCC_FRAG_COMPRESS_DIS);

    /* GARNET_FDCC_MODE kill-switch & triage overrides. */
    setenv("GARNET_FDCC_MODE", "0", 1);
    CHECK(gm_native_fdcc_mode_override() == 0);
    CHECK(gm_native_gfx_encode_fdcc_control(true, false, 4u, 2u, gm_native_fdcc_mode_override()) ==
          GM_NATIVE_CB_FDCC_FRAG_COMPRESS_DIS);

    setenv("GARNET_FDCC_MODE", "off", 1);
    CHECK(gm_native_fdcc_mode_override() == 0);

    setenv("GARNET_FDCC_MODE", "1", 1);
    CHECK(gm_native_fdcc_mode_override() == 1);
    const uint32_t leg = gm_native_gfx_encode_fdcc_control(true, false, 4u, 1u, gm_native_fdcc_mode_override());
    CHECK(((leg >> 26) & 3u) == 1u);
    CHECK((leg & GM_NATIVE_CB_FDCC_EN_MAX_COMP_FRAG_OVRD) == 0u);

    setenv("GARNET_FDCC_MODE", "2", 1);
    CHECK(gm_native_fdcc_mode_override() == 2);
    const uint32_t m2 = gm_native_gfx_encode_fdcc_control(true, false, 8u, 2u, gm_native_fdcc_mode_override());
    CHECK(((m2 >> 26) & 3u) == 2u);
    CHECK(((m2 >> 5) & 3u) == 2u);
    CHECK(((m2 >> 29) & 3u) == 3u);

    unsetenv("GARNET_FDCC_MODE");
    CHECK(gm_native_fdcc_mode_override() == -1);

    return 0;
}

/* 5. Full render-pass encode_gfx_render_pass integration check with oracle. */
static int test_render_pass_integration() {
    ++g_tests_run;

    std::vector<uint32_t> buf(4096u, 0u);
    gm_native_gfx_ib_chain_t chain;
    gm_native_gfx_ib_chain_init(&chain, 128u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000180000000ull,
                                           static_cast<uint32_t>(buf.size())));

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
    spec.initial_raster.front_face = GM_NATIVE_WINDING_CCW;
    spec.initial_raster.depth_clip_mode = GM_NATIVE_DEPTH_CLIP;
    spec.initial_raster.y_flip = true;
    spec.initial_pipeline = make_sample_pso(0x20000000ull, 0x20001000ull, 0u);
    /* Match real Metal PSOs (gm_native_mtl_gfx_state.cpp:1194): keep rsrc3=0 to preserve preamble CU_EN. */
    spec.initial_pipeline.gs_rsrc3 = 0u;
    spec.initial_pipeline.ps_rsrc3 = 0u;
    spec.validate_with_oracle = true;

    gm_native_gfx_color_target_t rt = {};
    rt.enabled = true;
    rt.gpu_va = 0x0000000190000000ull;
    rt.format = GM_NATIVE_FMT_BGRA8_UNORM;
    rt.width = 1280u;
    rt.height = 720u;
    rt.depth = 1u;
    rt.sample_count = 8u;
    rt.swizzle_mode = 3u;
    rt.dcc_enable = true;
    rt.has_dcc_max_compressed_block_size = true;
    rt.dcc_max_compressed_block_size = GM_NATIVE_CB_FDCC_MAX_COM_256B;
    rt.blend.write_mask = 0xFu;
    spec.color_targets.push_back(rt);

    for (uint32_t i = 0u; i < 4u; ++i) {
        gm::native::NativeGfxDrawCall dc;
        dc.kind = gm::native::NativeGfxDrawKind::Auto;
        dc.prim_type = GM_NATIVE_PRIM_TRILIST;
        dc.vertex_count = 3u;
        dc.instance_count = 1u;
        dc.base_vertex = static_cast<int32_t>(i * 3u);
        dc.base_instance = i;
        spec.draws.push_back(dc);
    }

    gm::native::NativeGfxSubmitResult res;
    CHECK(gm::native::encode_gfx_render_pass(spec, &pre, chain, res));
    CHECK(res.ok);
    CHECK(res.oracle.forbidden_gfx11_packed_pkts == 0u);
    CHECK(res.oracle.pairs_missing_reset_cam == 0u);
    CHECK(res.oracle.ctx_pairs_pkts >= 1u);
    CHECK(res.oracle.sh_pairs_pkts >= 1u);
    CHECK(res.oracle.ucfg_pairs_pkts >= 1u);
    CHECK(scan_no_forbidden_gfx11_opcodes(buf.data(), gm_native_gfx_ib_active(&chain)->len_dw));

    uint32_t fdcc = 0u;
    CHECK(gm_native_oracle_get_reg(&res.oracle, GM_NATIVE_R_028C70_CB_COLOR0_FDCC_CONTROL, &fdcc));
    CHECK(((fdcc >> 26) & 3u) == 0u);
    CHECK(((fdcc >> 5) & 3u) == GM_NATIVE_CB_FDCC_MAX_COM_256B);
    CHECK((fdcc & GM_NATIVE_CB_FDCC_EN_MAX_COMP_FRAG_OVRD) != 0u);
    CHECK(((fdcc >> 29) & 3u) == 3u); /* 8x MSAA */

    return 0;
}

static int test_linear_cb_attrib2_pitch_pixels() {
    ++g_tests_run;

    std::vector<uint32_t> buf(512u, 0u);
    gm_native_gfx_ib_chain_t chain;
    gm_native_gfx_ib_chain_init(&chain, 64u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x10000000ull,
                                           static_cast<uint32_t>(buf.size())));
    gm_native_gfx_encoder_t enc;
    gm_native_gfx_encoder_init(&enc, &chain, nullptr, nullptr);

    /* Linear 16x16 R32Float with 256B row alignment => 64-pixel CB pitch. */
    gm_native_gfx_color_target_t lin = {};
    lin.enabled = true;
    lin.gpu_va = 0x40000000ull;
    lin.format = GM_NATIVE_FMT_R32_FLOAT;
    lin.width = 16u;
    lin.height = 16u;
    lin.linear_pitch_pixels = 64u;
    lin.depth = 1u;
    lin.sample_count = 1u;
    lin.swizzle_mode = 0u;
    lin.blend.write_mask = 0xFu;

    CHECK(gm_native_gfx_encoder_set_color_targets(&enc, &lin, 1u));
    gm_native_gfx_ib_oracle_t oracle;
    CHECK(gm_native_oracle_parse_chain(&oracle, &chain));
    uint32_t attrib2 = 0u;
    CHECK(gm_native_oracle_get_reg(&oracle, GM_NATIVE_R_028C78_CB_COLOR0_ATTRIB2, &attrib2));
    CHECK((attrib2 & 0xFFFFu) == 15u);
    CHECK(((attrib2 >> 16) & 0xFFFFu) == 63u);

    /* Tiled targets must keep MIP0_WIDTH = width - 1 even if linear_pitch_pixels is set. */
    gm_native_gfx_ib_chain_t tchain;
    std::vector<uint32_t> tbuf(512u, 0u);
    gm_native_gfx_ib_chain_init(&tchain, 64u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&tchain, tbuf.data(), 0x10000000ull,
                                           static_cast<uint32_t>(tbuf.size())));
    gm_native_gfx_encoder_t tenc;
    gm_native_gfx_encoder_init(&tenc, &tchain, nullptr, nullptr);
    gm_native_gfx_color_target_t tiled = lin;
    tiled.swizzle_mode = 3u;
    CHECK(gm_native_gfx_encoder_set_color_targets(&tenc, &tiled, 1u));
    gm_native_gfx_ib_oracle_t toracle;
    CHECK(gm_native_oracle_parse_chain(&toracle, &tchain));
    uint32_t tattrib2 = 0u;
    CHECK(gm_native_oracle_get_reg(&toracle, GM_NATIVE_R_028C78_CB_COLOR0_ATTRIB2, &tattrib2));
    CHECK(((tattrib2 >> 16) & 0xFFFFu) == 15u);

    return 0;
}

int main() {
    if (test_gfx12_pairs_encoding_and_oracle_guards() != 0) return 1;
    if (test_shadow_bitset_reset_and_raw_invalidation() != 0) return 1;
    if (test_prebaked_pso_parity_and_multidraw_savings() != 0) return 1;
    if (test_mesa27_fdcc_control_alignment() != 0) return 1;
    if (test_render_pass_integration() != 0) return 1;
    if (test_linear_cb_attrib2_pitch_pixels() != 0) return 1;
    std::printf("PASS: test_native_w1_pm4_fdcc (%d/6 suites passed)\n", g_tests_run);
    return 0;
}
