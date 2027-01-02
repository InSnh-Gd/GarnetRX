/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_tess.cpp - Host ASan+UBSan+LSan regression tests for GEO-002:
 * Decision 4 GARNET_NATIVE_TESS opt-in gate, tessellation descriptor checks,
 * factor scale NaN/Inf/negative rejection, factor buffer alignment/overflow,
 * drawPatches/drawIndexedPatches bounds, and GFX12 tess ring/reg encoding.
 */
#include "native/gm_native_gfx_runner.h"
#include "native/gm_native_mesh_tess.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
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
    check(native_tess_enabled(nullptr) || std::getenv("GARNET_NATIVE_TESS") != nullptr,
          "default env unset enables tessellation");
    check(native_tess_enabled(""), "empty env enables tessellation");
    check(!native_tess_enabled("0"), "env=0 disables tessellation");
    check(native_tess_enabled("1"), "exact env=1 enables tessellation");
    check(native_tess_ready(false, nullptr) || std::getenv("GARNET_NATIVE_TESS") != nullptr,
          "non-WS default ready");
    check(native_tess_ready(false, "1"), "non-WS with env=1 ready");
    check(!native_tess_ready(false, "0"), "non-WS with env=0 disabled");
    check(native_tess_ready(true, nullptr), "WindowServer is ready by default");
    check(!native_tess_ready(true, "0"), "WindowServer honours =0");
}

void test_descriptor_and_scale() {
    TessDescriptorValidationInput in{};
    std::string err;
    check(validate_tess_descriptor_params(in, &err) == MeshTessStatus::Ok,
          "default maxTessellationFactor=16 accepted");
    in.max_tess_factor = 0u;
    check(validate_tess_descriptor_params(in, &err) == MeshTessStatus::InvalidTessConfig,
          "maxTessellationFactor=0 rejected");
    in.max_tess_factor = 65u;
    check(validate_tess_descriptor_params(in, &err) == MeshTessStatus::InvalidTessConfig,
          "maxTessellationFactor=65 rejected");
    in.max_tess_factor = 64u;
    in.factor_format = 1u;
    check(validate_tess_descriptor_params(in, &err) == MeshTessStatus::InvalidTessConfig,
          "non-Half factor_format rejected");
    in.factor_format = 0u;
    in.cp_index_type = 3u;
    check(validate_tess_descriptor_params(in, &err) == MeshTessStatus::InvalidTessConfig,
          "invalid cp_index_type rejected");
    in.cp_index_type = 1u;
    in.step_function = 4u;
    check(validate_tess_descriptor_params(in, &err) == MeshTessStatus::InvalidTessConfig,
          "invalid step_function rejected");
    in.step_function = 1u;
    in.winding = 2u;
    check(validate_tess_descriptor_params(in, &err) == MeshTessStatus::InvalidTessConfig,
          "invalid winding rejected");
    in.winding = 1u;
    in.partition_mode = 4u;
    check(validate_tess_descriptor_params(in, &err) == MeshTessStatus::InvalidTessConfig,
          "invalid partition_mode rejected");
    in.partition_mode = 2u;
    in.input_control_points = 33u;
    check(validate_tess_descriptor_params(in, &err) == MeshTessStatus::InvalidTessConfig,
          "input_control_points=33 rejected");
    in.input_control_points = 32u;
    check(validate_tess_descriptor_params(in, &err) == MeshTessStatus::Ok,
          "valid boundary tess descriptor accepted");

    check(validate_tess_factor_scale(0.0f, &err) == MeshTessStatus::Ok, "scale 0.0 valid");
    check(validate_tess_factor_scale(1.0f, &err) == MeshTessStatus::Ok, "scale 1.0 valid");
    check(validate_tess_factor_scale(-0.5f, &err) == MeshTessStatus::InvalidTessConfig,
          "negative scale rejected");
    check(validate_tess_factor_scale(std::numeric_limits<float>::quiet_NaN(), &err) ==
              MeshTessStatus::InvalidTessConfig,
          "NaN scale rejected");
    check(validate_tess_factor_scale(std::numeric_limits<float>::infinity(), &err) ==
              MeshTessStatus::InvalidTessConfig,
          "Inf scale rejected");
}

void test_factor_buffer_and_draw_patches() {
    std::string err;
    check(validate_tess_factor_buffer_binding(0x100000ull, 256u, 16u, 16u, &err) ==
              MeshTessStatus::Ok,
          "valid aligned tess factor buffer accepted");
    check(validate_tess_factor_buffer_binding(0ull, 256u, 0u, 0u, &err) ==
              MeshTessStatus::InvalidArg,
          "null tess factor buffer VA rejected");
    check(validate_tess_factor_buffer_binding(0x100000ull, 256u, 260u, 0u, &err) ==
              MeshTessStatus::InvalidArg,
          "tess factor offset > length rejected");
    check(validate_tess_factor_buffer_binding(0x100000ull, 256u, 2u, 0u, &err) ==
              MeshTessStatus::MisalignedAddress,
          "unaligned tess factor offset rejected");
    check(validate_tess_factor_buffer_binding(0x100000ull, 256u, 0u, 6u, &err) ==
              MeshTessStatus::MisalignedAddress,
          "unaligned tess factor instanceStride rejected");
    check(validate_tess_factor_buffer_binding(UINT64_MAX - 7ull, 64u, 8u, 0u, &err) ==
              MeshTessStatus::InvalidArg,
          "tess factor VA+offset overflow rejected");

    TessDrawPatchesValidationInput d{};
    d.control_points_per_patch = 4u;
    d.patch_start = 0u;
    d.patch_count = 4u;
    d.instance_count = 2u;
    d.base_instance = 0u;
    d.has_patch_index_buffer = true;
    d.patch_index_va = 0x200000ull;
    d.patch_index_len = 64u;
    d.patch_index_offset = 0u;
    check(validate_draw_patches_args(d, &err) == MeshTessStatus::Ok, "valid drawPatches accepted");

    d.control_points_per_patch = 0u;
    check(validate_draw_patches_args(d, &err) == MeshTessStatus::InvalidTessConfig,
          "0 control points rejected");
    d.control_points_per_patch = 33u;
    check(validate_draw_patches_args(d, &err) == MeshTessStatus::InvalidTessConfig,
          "33 control points rejected");
    d.control_points_per_patch = 4u;

    d.patch_start = 0x100000001ull;
    check(validate_draw_patches_args(d, &err) == MeshTessStatus::InvalidArg,
          "64-bit patchStart > UINT32_MAX rejected");
    d.patch_start = 0u;

    d.patch_index_len = 12u;
    check(validate_draw_patches_args(d, &err) == MeshTessStatus::InvalidArg,
          "patchIndexBuffer too small rejected");
    d.patch_index_len = 64u;

    d.indexed_control_points = true;
    d.cp_index_va = 0x300000ull;
    d.cp_index_len = 32u;
    d.cp_index_offset = 0u;
    d.cp_index_stride = 2u;
    check(validate_draw_patches_args(d, &err) == MeshTessStatus::Ok,
          "valid drawIndexedPatches accepted");
    d.cp_index_offset = 1u;
    check(validate_draw_patches_args(d, &err) == MeshTessStatus::MisalignedAddress,
          "misaligned cp_index_offset rejected");
    d.cp_index_offset = 0u;
    d.has_patch_index_buffer = false;
    d.cp_index_len = 16u;
    check(validate_draw_patches_args(d, &err) == MeshTessStatus::InvalidArg,
          "controlPointIndexBuffer too small for direct patch range rejected");
    d.has_patch_index_buffer = true;
    d.cp_index_len = 6u;
    check(validate_draw_patches_args(d, &err) == MeshTessStatus::InvalidArg,
          "controlPointIndexBuffer smaller than one patch rejected with patchIndexBuffer");
}

void test_ring_layout_and_encoded_regs() {
    gm_native_gpu_profile_t prof{};
    check(gm_native_gpu_profile_from_geometry(&prof, 0x0C0000u, 2u, 32u),
          "gpu profile from geometry OK");
    MeshTessRingLayoutRequest rreq{};
    MeshTessRingLayout rings{};
    std::string err;
    check(derive_mesh_tess_ring_layout(&prof, rreq, rings, &err) == MeshTessStatus::Ok,
          "derive_mesh_tess_ring_layout OK");
    check(rings.tess_factor_total_bytes > 0u && rings.tess_offchip_total_bytes > 0u,
          "tess factor and offchip ring sizes non-zero");

    TessPipelineConfig cfg{};
    cfg.domain = TessDomain::Tri;
    cfg.partition_mode = TessPartitionMode::Integer;
    cfg.output_winding = TessOutputWinding::TriangleCcw;
    cfg.input_control_points = 3u;
    cfg.output_control_points = 3u;
    cfg.min_tess_factor = 1.0f;
    cfg.max_tess_factor = 16.0f;
    TessEncodedRegs regs{};
    check(encode_tess_pipeline_regs(&prof, cfg, regs, &err) == MeshTessStatus::Ok,
          "encode_tess_pipeline_regs OK");
    check(regs.valid && regs.patches_per_tg > 0u, "encoded tess registers valid");
    check(((rings.vgt_hs_offchip_param_reg >> 10u) & 0x3u) == 1u,
          "GFX12 VGT_HS_OFFCHIP_PARAM GRANULARITY at [11:10] == 1 (X_4K_DWORDS = 16 KiB)");
    check(rings.vgt_tess_distribution_reg ==
              (128u | (128u << 8u) | (128u << 16u) | (24u << 24u) | (6u << 29u)),
          "GFX12 VGT_TESS_DISTRIBUTION bitfields");
    check(((regs.vgt_tf_param >> 15u) & 0x3u) == 3u &&
              ((regs.vgt_tf_param >> 17u) & 0x3u) == kVgtTfDistModeTrapezoids,
          "GFX12 VGT_TF_PARAM NUM_DS_WAVES_PER_SIMD[16:15]=3 and DIST_MODE[18:17]=3 (TRAPEZOIDS)");
    check(((regs.vgt_ls_hs_config >> 8u) & 0x3Fu) == 0u &&
              ((regs.vgt_ls_hs_config >> 14u) & 0x3Fu) == 3u &&
              regs.input_control_points == 3u,
          "GFX12 VGT_LS_HS_CONFIG clears reserved [13:8] and tracks input_control_points");
}

void test_gfx_ib_tess_patches_multi_sku_and_fail_closed() {
    gm_native_gpu_profile_t prof1200{}, prof1201{};
    check(gm_native_gpu_profile_from_geometry(&prof1200, 0x0C0000u, 2u, 32u),
          "GFX1200 profile OK");
    check(gm_native_gpu_profile_from_geometry(&prof1201, 0x0C0001u, 4u, 64u),
          "GFX1201 profile OK");

    MeshTessRingLayoutRequest rreq{};
    MeshTessRingLayout rings1200{}, rings1201{};
    std::string err;
    check(derive_mesh_tess_ring_layout(&prof1200, rreq, rings1200, &err) == MeshTessStatus::Ok,
          "GFX1200 tess ring layout OK");
    check(derive_mesh_tess_ring_layout(&prof1201, rreq, rings1201, &err) == MeshTessStatus::Ok,
          "GFX1201 tess ring layout OK");
    check(rings1201.tess_factor_total_bytes >= rings1200.tess_factor_total_bytes,
          "GFX1201 (4 SE) TF ring bytes >= GFX1200 (2 SE)");

    TessPipelineConfig cfg{};
    cfg.domain = TessDomain::Tri;
    cfg.partition_mode = TessPartitionMode::Integer;
    cfg.output_winding = TessOutputWinding::TriangleCcw;
    cfg.input_control_points = 3u;
    cfg.output_control_points = 3u;
    cfg.min_tess_factor = 1.0f;
    cfg.max_tess_factor = 16.0f;
    TessEncodedRegs regs{};
    check(encode_tess_pipeline_regs(&prof1200, cfg, regs, &err) == MeshTessStatus::Ok,
          "encode_tess_pipeline_regs for GFX IB OK");

    gm_native_gfx_pipeline_state_t pso{};
    pso.gs_code_va = 0x50000100ull;
    pso.ps_code_va = 0x50000200ull;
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

    NativeGfxDrawCall dt{};
    dt.kind = NativeGfxDrawKind::TessPatches;
    dt.prim_type = GM_NATIVE_PRIM_PATCH;
    dt.instance_count = 1u;
    dt.has_tess_config = true;
    dt.special().tess_regs = regs;
    dt.special().hs_code_va = 0x51000100ull;
    dt.special().hs_rsrc1 = 0x00000040u;
    dt.special().hs_rsrc2 = 0x00000010u;
    dt.special().hs_rsrc3 = 0xFFFFFFFFu;
    dt.special().hs_rsrc4 = (1u << 10) | 0x3FFu;
    dt.special().hs_ring_offsets_va = 0x40000000ull;
    dt.special().hs_user_data = {0x30000000u, 0u, 0u, 0x3F800000u};
    dt.special().tess_cp_count = 3u;
    dt.special().tess_patch_start = 0u;
    dt.special().tess_patch_count = 4u;
    dt.special().tess_factor_va = 0x30000000ull;
    spec.draws.push_back(dt);

    NativeGfxDrawCall dti = dt;
    dti.kind = NativeGfxDrawKind::TessIndexedPatches;
    dti.index_type = GM_NATIVE_INDEX_TYPE_U16;
    dti.index_va = 0x31000000ull;
    dti.index_count = 12u;
    dti.max_index_count = 12u;
    spec.draws.push_back(dti);

    NativeGfxDrawCall dpost{};
    dpost.kind = NativeGfxDrawKind::Auto;
    dpost.prim_type = GM_NATIVE_PRIM_TRILIST;
    dpost.vertex_count = 3u;
    dpost.instance_count = 1u;
    dpost.has_pipeline = true;
    dpost.pipeline = pso;
    spec.draws.push_back(dpost);

    std::vector<uint32_t> buf(4096u, 0u);
    gm_native_gfx_ib_chain_t chain{};
    gm_native_gfx_ib_chain_init(&chain, 64u);
    check(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x20000000ull, 4096u),
          "IB chunk added for tess pass");
    NativeGfxSubmitResult res{};
    constexpr uint64_t kTessRingVA = 0x60000000ull;
    check(encode_gfx_render_pass(spec, nullptr, chain, res, 0ull, nullptr, kTessRingVA, &rings1200),
          "encode_gfx_render_pass succeeds with TessPatches + TessIndexedPatches + post draw");

    const uint32_t len = chain.chunks[0].len_dw;
    bool saw_ring_setup = false;
    bool saw_ring_base_hi = false;
    bool saw_hs_ring = false;
    bool saw_hs_pgm_hi_ls = false;
    bool saw_hs_pgm_lo = false;
    bool saw_hs_user = false;
    bool saw_ls_hs_cfg = false;
    bool saw_tf_param = false;
    bool saw_draw_auto = false;
    bool saw_draw_idx = false;
    int last_tess_draw = -1;
    int post_gs_pgm = -1;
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
        if (op == GM_NATIVE_PM4_OP_SET_UCONFIG_REG && cnt >= 2u) {
            const uint32_t uaddr = 0x30000u + (buf[i + 1u] & 0xFFFFu) * 4u;
            if (cnt >= 4u && uaddr == kRegVgtTfRingSize) saw_ring_setup = true;
            if (uaddr == kRegVgtTfMemoryBaseHi) saw_ring_base_hi = true;
        } else if (op == GM_NATIVE_PM4_OP_SET_CONTEXT_REG && cnt >= 2u) {
            const uint32_t caddr = 0x28000u + (buf[i + 1u] & 0xFFFFu) * 4u;
            if (caddr == kRegVgtLsHsConfig) saw_ls_hs_cfg = true;
            if (caddr == kRegVgtTfParam) saw_tf_param = true;
        } else if (op == GM_NATIVE_PM4_OP_DRAW_INDEX_AUTO) {
            saw_draw_auto = true;
            if (!saw_draw_idx) last_tess_draw = static_cast<int>(i);
        } else if (op == GM_NATIVE_PM4_OP_DRAW_INDEX_2) {
            saw_draw_idx = true;
            last_tess_draw = static_cast<int>(i);
        } else if (op == GM_NATIVE_PM4_OP_SET_SH_REG && cnt >= 2u) {
            const uint32_t base_off = buf[i + 1u] & 0xFFFFu;
            for (uint32_t k = 1u; k < cnt; ++k) {
                const uint32_t saddr = GM_NATIVE_GFX12_SH_REG_BASE + ((base_off + (k - 1u)) << 2);
                if (saddr == GM_NATIVE_R_00B410_SPI_SHADER_PGM_LO_HS) saw_hs_ring = true;
                if (saddr == GM_NATIVE_R_00B418_SPI_SHADER_PGM_HI_LS) saw_hs_pgm_hi_ls = true;
                if (saddr == GM_NATIVE_R_00B424_SPI_SHADER_PGM_LO_LS) saw_hs_pgm_lo = true;
                if (saddr == GM_NATIVE_R_00B430_SPI_SHADER_USER_DATA_HS_0) saw_hs_user = true;
                if (saddr == GM_NATIVE_R_00B224_SPI_SHADER_PGM_LO_ES &&
                    saw_draw_idx && last_tess_draw >= 0 && static_cast<int>(i) > last_tess_draw) {
                    post_gs_pgm = static_cast<int>(i);
                }
            }
        } else if (op == GM_NATIVE_PM4_OP_SET_SH_REG_PAIRS && cnt >= 2u) {
            for (uint32_t p = 0u; p + 1u < cnt; p += 2u) {
                const uint32_t saddr = GM_NATIVE_GFX12_SH_REG_BASE + ((buf[i + 1u + p] & 0xFFFFu) << 2);
                if (saddr == GM_NATIVE_R_00B224_SPI_SHADER_PGM_LO_ES &&
                    saw_draw_idx && last_tess_draw >= 0 && static_cast<int>(i) > last_tess_draw) {
                    post_gs_pgm = static_cast<int>(i);
                }
            }
        }
        i += 1u + cnt;
    }
    check(saw_ring_setup && saw_ring_base_hi,
          "GFX12 VGT_TF_RING_SIZE/HS_OFFCHIP_PARAM/TF_MEMORY_BASE (0x30938..0x30940) + BASE_HI (0x3099C) emitted");
    check(saw_hs_ring && saw_hs_pgm_hi_ls && saw_hs_pgm_lo && saw_hs_user,
          "GFX12 merged LS+HS PGM_LO_HS, PGM_HI_LS, PGM_LO_LS (PC), and USER_DATA_HS_0 emitted");
    check(saw_ls_hs_cfg && saw_tf_param, "VGT_LS_HS_CONFIG and VGT_TF_PARAM emitted");
    check(saw_draw_auto && saw_draw_idx, "both TessPatches and TessIndexedPatches emitted");
    check(post_gs_pgm > last_tess_draw,
          "shadow reset forces post-tess draw to re-emit GS PGM address");

    /* Fail-closed checks */
    auto check_bad = [&](const NativeGfxDrawCall &bad_draw, uint64_t rva, const MeshTessRingLayout *rl,
                         const char *label) {
        NativeGfxRenderPassSpec bspec = spec;
        bspec.draws = {bad_draw};
        std::vector<uint32_t> bbuf(1024u, 0u);
        gm_native_gfx_ib_chain_t bchain{};
        gm_native_gfx_ib_chain_init(&bchain, 16u);
        gm_native_gfx_ib_chain_add_chunk(&bchain, bbuf.data(), 0x20000000ull, 1024u);
        NativeGfxSubmitResult bres{};
        check(!encode_gfx_render_pass(bspec, nullptr, bchain, bres, 0ull, nullptr, rva, rl), label);
    };
    check_bad(dt, 0ull, &rings1200, "missing tess_ring_va fails closed");
    check_bad(dt, 0x60000010ull, &rings1200, "misaligned tess_ring_va fails closed");
    check_bad(dt, 0x00FF000060000000ull, &rings1200, "non-canonical tess_ring_va fails closed");
    check_bad(dt, kTessRingVA, nullptr, "null tess_rings layout fails closed");

    NativeGfxDrawCall bad = dt;
    bad.special().hs_code_va = 0ull;
    check_bad(bad, kTessRingVA, &rings1200, "null hs_code_va fails closed (never HS_EN=1 at VA 0)");
    bad = dt;
    bad.special().hs_code_va = 0x51000104ull;
    check_bad(bad, kTessRingVA, &rings1200, "misaligned hs_code_va fails closed");
    bad = dt;
    bad.special().hs_code_va = 0x00FF000051000100ull;
    check_bad(bad, kTessRingVA, &rings1200, "non-canonical hs_code_va fails closed");
    bad = dt;
    bad.special().tess_factor_va = 0ull;
    check_bad(bad, kTessRingVA, &rings1200, "null tessFactorBuffer VA fails closed");
    bad = dt;
    bad.special().tess_factor_va = 0x30000002ull;
    check_bad(bad, kTessRingVA, &rings1200, "misaligned tessFactorBuffer VA fails closed");
    bad = dt;
    bad.special().tess_factor_va = 0x00FF000030000000ull;
    check_bad(bad, kTessRingVA, &rings1200, "non-canonical tessFactorBuffer VA fails closed");
    bad = dt;
    bad.special().tess_patch_start = 0x7FFFFFFFu;
    bad.special().tess_cp_count = 3u;
    check_bad(bad, kTessRingVA, &rings1200, "tess patch_start * cp_count overflow fails closed");
    bad = dti;
    bad.index_type = GM_NATIVE_INDEX_TYPE_U32;
    bad.index_va = 0x31000002ull;
    check_bad(bad, kTessRingVA, &rings1200, "misaligned U32 control point index VA fails closed");
}

void test_fractional_odd_max_clamp_and_fp16_scale() {
    /* FractionalOdd stops at largest odd integer <= maxTessellationFactor (Apple M5 / 7a4d45b9cc). */
    check(effective_max_tess_factor(TessPartitionMode::FractionalOdd, 64.0f) == 63.0f,
          "FractionalOdd max=64 clamps to 63");
    check(effective_max_tess_factor(TessPartitionMode::FractionalOdd, 16.0f) == 15.0f,
          "FractionalOdd max=16 clamps to 15");
    check(effective_max_tess_factor(TessPartitionMode::FractionalOdd, 2.0f) == 1.0f,
          "FractionalOdd max=2 clamps to 1");
    check(effective_max_tess_factor(TessPartitionMode::FractionalOdd, 63.0f) == 63.0f,
          "FractionalOdd odd max=63 preserved");
    check(effective_max_tess_factor(TessPartitionMode::FractionalOdd, 1.0f) == 1.0f,
          "FractionalOdd max=1 stays 1");
    check(effective_max_tess_factor(TessPartitionMode::Integer, 64.0f) == 64.0f,
          "Integer max=64 unchanged");
    check(effective_max_tess_factor(TessPartitionMode::Pow2, 64.0f) == 64.0f,
          "Pow2 max=64 unchanged");
    check(effective_max_tess_factor(TessPartitionMode::FractionalEven, 64.0f) == 64.0f,
          "FractionalEven max=64 unchanged");

    /* Verify encode_tess_pipeline_regs emits VGT_HOS_MAX_TESS_LEVEL = 63.0f for FractionalOdd. */
    gm_native_gpu_profile_t prof{};
    check(gm_native_gpu_profile_from_geometry(&prof, 0x0C0000u, 2u, 32u), "GFX1200 profile OK");
    TessPipelineConfig cfg{};
    cfg.domain = TessDomain::Quad;
    cfg.partition_mode = TessPartitionMode::FractionalOdd;
    cfg.output_winding = TessOutputWinding::TriangleCcw;
    cfg.input_control_points = 4u;
    cfg.output_control_points = 4u;
    cfg.min_tess_factor = 1.0f;
    cfg.max_tess_factor = 64.0f;
    TessEncodedRegs regs{};
    std::string err;
    check(encode_tess_pipeline_regs(&prof, cfg, regs, &err) == MeshTessStatus::Ok,
          "FractionalOdd encode_tess_pipeline_regs OK");
    check(regs.vgt_hos_max_tess_level == gm_native_f32_to_u32(63.0f),
          "VGT_HOS_MAX_TESS_LEVEL clamps 64 -> 63 for FractionalOdd");
    check(regs.vgt_hos_min_tess_level == gm_native_f32_to_u32(1.0f),
          "VGT_HOS_MIN_TESS_LEVEL remains 1.0");

    /* min==64 with FractionalOdd clamps min down to effective max 63 so min <= max in hardware. */
    cfg.min_tess_factor = 64.0f;
    check(encode_tess_pipeline_regs(&prof, cfg, regs, &err) == MeshTessStatus::Ok,
          "FractionalOdd min=max=64 encodes OK");
    check(regs.vgt_hos_min_tess_level == gm_native_f32_to_u32(63.0f) &&
              regs.vgt_hos_max_tess_level == gm_native_f32_to_u32(63.0f),
          "FractionalOdd min=64 clamped to 63");

    /* FractionalEven keeps full 64.0f in VGT_HOS_MAX_TESS_LEVEL. */
    cfg.partition_mode = TessPartitionMode::FractionalEven;
    cfg.min_tess_factor = 1.0f;
    check(encode_tess_pipeline_regs(&prof, cfg, regs, &err) == MeshTessStatus::Ok,
          "FractionalEven encode_tess_pipeline_regs OK");
    check(regs.vgt_hos_max_tess_level == gm_native_f32_to_u32(64.0f),
          "VGT_HOS_MAX_TESS_LEVEL preserves 64 for FractionalEven");

    /* IEEE-754 binary16 round-to-nearest-even quantization for tessellationFactorScale. */
    check(gm_native_f32_to_u32(quantize_tess_factor_scale_fp16(0.0f)) == 0x00000000u,
          "fp16 scale 0.0 exact");
    check(gm_native_f32_to_u32(quantize_tess_factor_scale_fp16(1.0f)) == 0x3F800000u,
          "fp16 scale 1.0 exact");
    check(gm_native_f32_to_u32(quantize_tess_factor_scale_fp16(0.1f)) == 0x3DCCC000u,
          "fp16 scale 0.1 rounds to 0x2E66 (0.0999755859375)");
    check(gm_native_f32_to_u32(quantize_tess_factor_scale_fp16(1.37f)) == 0x3FAF6000u,
          "fp16 scale 1.37 rounds to 0x3D7B (1.3701171875)");
    check(gm_native_f32_to_u32(quantize_tess_factor_scale_fp16(65504.0f)) == 0x477FE000u,
          "fp16 scale max finite 65504 preserved");
    check(gm_native_f32_to_u32(quantize_tess_factor_scale_fp16(65519.0f)) == 0x477FE000u,
          "fp16 scale 65519 rounds to 65504");
    check(std::isinf(quantize_tess_factor_scale_fp16(65520.0f)) &&
              quantize_tess_factor_scale_fp16(65520.0f) > 0.0f,
          "fp16 scale 65520 overflows to +inf");
    check(gm_native_f32_to_u32(quantize_tess_factor_scale_fp16(std::ldexp(1.0f, -24))) == 0x33800000u,
          "fp16 smallest subnormal 2^-24 preserved");
    check(gm_native_f32_to_u32(quantize_tess_factor_scale_fp16(std::ldexp(1.0f, -25))) == 0x00000000u,
          "fp16 half-subnormal 2^-25 tie-to-even rounds to 0");
    check(gm_native_f32_to_u32(quantize_tess_factor_scale_fp16(std::ldexp(1.0f, -14))) == 0x38800000u,
          "fp16 smallest normal 2^-14 preserved");

    float q = -1.0f;
    check(validate_and_quantize_tess_factor_scale(1.37f, q, &err) == MeshTessStatus::Ok &&
              gm_native_f32_to_u32(q) == 0x3FAF6000u,
          "validate_and_quantize_tess_factor_scale(1.37) succeeds with fp16 value");
    check(validate_and_quantize_tess_factor_scale(-0.1f, q, &err) == MeshTessStatus::InvalidTessConfig,
          "validate_and_quantize_tess_factor_scale rejects negative");
    check(validate_and_quantize_tess_factor_scale(std::numeric_limits<float>::quiet_NaN(), q, &err) ==
              MeshTessStatus::InvalidTessConfig,
          "validate_and_quantize_tess_factor_scale rejects NaN");
}

} // namespace

int main() {
    test_decision4_gate();
    test_descriptor_and_scale();
    test_factor_buffer_and_draw_patches();
    test_ring_layout_and_encoded_regs();
    test_fractional_odd_max_clamp_and_fp16_scale();
    test_gfx_ib_tess_patches_multi_sku_and_fail_closed();
    std::printf("test_native_m3_tess: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
