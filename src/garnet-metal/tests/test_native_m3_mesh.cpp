/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_mesh.cpp - Offline ASan+UBSan regression tests for pure-native
 * mesh-only rendering (vertex <= 256 cap alignment, 2-pass primitive split
 * subpass state + pass1 shader switch, Footnote 10 rules, indirect-draw
 * alignment/bounds validation, object-stage rejection, and kill-switch policy).
 */
#include "native/gm_native_gfx_runner.h"
#include "native/gm_native_mesh_stage_a_pure.h"
#include "native/gm_native_mesh_tess.h"

#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
            ++g_fail;                                                              \
            return;                                                                \
        }                                                                          \
    } while (0)

using namespace gm::native;
using namespace gm::native::mesh;

static gm_native_gpu_profile_t make_gfx12_profile() {
    gm_native_gpu_profile_t p{};
    p.is_gfx12 = true;
    p.gc_version = GM_NATIVE_GC_12_0_0_NAVI44;
    p.num_se = 2u;
    p.max_se = 2u;
    p.max_sa_per_se = 2u;
    p.max_good_cu_per_sa = 8u;
    p.max_good_cu_per_se = 16u;
    p.num_cu = 32u;
    p.max_scratch_waves = 256u;
    p.scratch_wavesize_granularity_shift = 8u;
    return p;
}

static void test_mesh_policy_and_object_reject() {
    CHECK(native_mesh_enabled(nullptr), "default env enables mesh");
    CHECK(native_mesh_enabled(""), "empty env enables mesh");
    CHECK(native_mesh_enabled("1"), "env=1 enables mesh");
    CHECK(!native_mesh_enabled("0"), "GARNET_NATIVE_MESH=0 disables mesh");

    CHECK(!native_mesh_ready(false, nullptr, false),
          "mesh_tess_ready needs a working render path");
    CHECK(native_mesh_ready(true, nullptr, true), "mesh_tess_ready in WindowServer");
    CHECK(!native_mesh_ready(true, "0", true), "WindowServer honours =0");
    CHECK(!native_mesh_ready(false, "0", true),
          "GARNET_NATIVE_MESH=0 forces ready=false");
    CHECK(native_mesh_ready(false, nullptr, true),
          "ready=true when non-WS, enabled, and live verified");

    std::string err;
    MeshStageADescInput d{};
    d.has_mesh_function = true;
    d.has_fragment_function = true;
    d.max_threads_per_mesh_tg = 64u;
    d.max_output_vertices = 256u;
    d.max_output_primitives = 512u;
    CHECK(validate_mesh_stage_a_pipeline_desc(d, err), "valid mesh-only desc accepted");

    MeshStageADescInput with_obj = d;
    with_obj.has_object_function = true;
    CHECK(!validate_mesh_stage_a_pipeline_desc(with_obj, err),
          "objectFunction != nil must fail closed on mesh-only path");

    MeshStageADescInput no_mesh = d;
    no_mesh.has_mesh_function = false;
    CHECK(!validate_mesh_stage_a_pipeline_desc(no_mesh, err),
          "missing meshFunction must fail closed");

    MeshStageADescInput big_tg = d;
    big_tg.max_threads_per_mesh_tg = 257u;
    CHECK(!validate_mesh_stage_a_pipeline_desc(big_tg, err),
          "max_threads_per_mesh_tg > 256 must fail closed");

    MeshStageADescInput big_verts = d;
    big_verts.max_output_vertices = 257u;
    CHECK(!validate_mesh_stage_a_pipeline_desc(big_verts, err),
          "max_output_vertices > 256 must fail closed");
    ++g_pass;
}

static void test_mesh_footnote10_and_indirect_bounds() {
    std::string err;
    MeshStageADescInput d{};
    d.has_mesh_function = true;
    d.has_fragment_function = true;
    d.max_threads_per_mesh_tg = 32u;
    d.max_output_vertices = 3u;
    d.max_output_primitives = 1u;

    /* privateFunctions explicitly permitted by Footnote 10. */
    d.footnote10_flags = kMeshFn10PrivateFunctions;
    CHECK(validate_mesh_stage_a_pipeline_desc(d, err),
          "Footnote 10 must allow privateFunctions");

    const uint32_t bad_flags[] = {
        kMeshFn10PublicFunctions,
        kMeshFn10BinaryFunctions,
        kMeshFn10Groups,
        kMeshFn10SupportAddBinFns,
        kMeshFn10VftMetadata,
        kMeshFn10Raytracing,
    };
    for (uint32_t f : bad_flags) {
        d.footnote10_flags = f;
        CHECK(!validate_mesh_stage_a_pipeline_desc(d, err),
              "Footnote 10 must reject disallowed fn-ptr/VFT/RT flags");
    }

    CHECK(validate_mesh_footnote10_binding(false, false, err),
          "regular buffer/texture binding allowed");
    CHECK(!validate_mesh_footnote10_binding(true, false, err),
          "setMeshVisibleFunctionTable must fail closed");
    CHECK(!validate_mesh_footnote10_binding(false, true, err),
          "setMeshIntersectionFunctionTable/AS must fail closed");

    /* Indirect draw bounds & 4B alignment. */
    CHECK(validate_mesh_indirect_draw_args(32ull, 0ull, err), "aligned offset=0 fits");
    CHECK(validate_mesh_indirect_draw_args(32ull, 20ull, err), "aligned offset=20 leaves 12B");
    CHECK(!validate_mesh_indirect_draw_args(32ull, 22ull, err), "misaligned offset rejected");
    CHECK(!validate_mesh_indirect_draw_args(32ull, 24ull, err), "remaining < 12B rejected");
    CHECK(!validate_mesh_indirect_draw_args(8ull, 0ull, err), "buffer < 12B rejected");
    CHECK(!validate_mesh_indirect_draw_args(std::numeric_limits<uint64_t>::max(),
                                            std::numeric_limits<uint64_t>::max() - 4ull, err),
          "offset + 12 overflow rejected");

    /* 64-bit indirect offset folds cleanly into indirect_buffer_va without truncation. */
    uint64_t resolvedVA = 0ull;
    uint32_t dataOff = 0xFFFFFFFFu;
    CHECK(resolve_mesh_indirect_address(0x0000001000000000ull, 0x0000000100000010ull,
                                        resolvedVA, dataOff) &&
              resolvedVA == 0x0000001100000010ull && dataOff == 0u,
          "indirect offset > 4 GiB folds into 64-bit VA cleanly");
    CHECK(!resolve_mesh_indirect_address(0x0000001000000000ull, 2ull, resolvedVA, dataOff),
          "misaligned indirect offset rejected");
    CHECK(!resolve_mesh_indirect_address(std::numeric_limits<uint64_t>::max(), 4ull,
                                         resolvedVA, dataOff),
          "indirect VA + offset overflow rejected");

    /* Split mesh total primitive count uses pass-1 NIR prim count, never pass-0. */
    CHECK(compute_split_mesh_total_prims(1u, 128u, 0u) == 128u, "non-split uses pass0 prims");
    CHECK(compute_split_mesh_total_prims(2u, 256u, 44u) == 300u,
          "2-pass split 256+44 must total 300 (not 512)");
    CHECK(compute_split_mesh_total_prims(2u, 256u, 256u) == 512u,
          "2-pass split 256+256 totals 512");
    CHECK(compute_split_mesh_total_prims(2u, 256u, 0u) == 0u,
          "2-pass split with empty pass1 fails closed");
    ++g_pass;
}

static void test_mesh_vertex_cap_and_two_pass_subpass_emit() {
    gm_native_gpu_profile_t prof = make_gfx12_profile();
    MeshDispatchPlanRequest req{};
    req.has_object_stage = false;
    req.mesh_threads[0] = 64u; req.mesh_threads[1] = 1u; req.mesh_threads[2] = 1u;
    req.grid_dims[0] = 2u; req.grid_dims[1] = 1u; req.grid_dims[2] = 1u;
    req.max_output_vertices = 257u;
    req.max_output_primitives = 512u;
    req.topology = MeshOutputTopology::Triangle;

    MeshDispatchPlan plan{};
    CHECK(plan_mesh_dispatch(&prof, req, plan) == MeshTessStatus::VertexCountOverflow,
          "plan_mesh_dispatch must reject max_output_vertices > 256 (compiler parity)");

    /* Valid 2-pass primitive split: 400 prims / 256 verts -> pass0=256, pass1=144. */
    req.max_output_vertices = 256u;
    req.max_output_primitives = 400u;
    CHECK(plan_mesh_dispatch(&prof, req, plan) == MeshTessStatus::Ok,
          "400 prims / 256 verts plan must succeed");
    CHECK(plan.split_factor == 2u && plan.uses_ngg_split_emulation,
          "400 prims activates 2-pass split");

    /* Confirm multi-pass emit_dispatch_mesh_direct_pm4 emits distinct subpass exp_alloc writes. */
    std::vector<uint32_t> ib(512u, 0u);
    gm_native_gfx_ib_chain_t chain{};
    gm_native_gfx_ib_chain_init(&chain, 64u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, ib.data(), 0x0000000100000000ull,
                                           static_cast<uint32_t>(ib.size())),
          "add chunk");
    CHECK(emit_mesh_state_pm4(&chain, plan) == MeshTessStatus::Ok, "emit mesh state");
    CHECK(emit_dispatch_mesh_direct_pm4(&chain, plan) == MeshTessStatus::Ok,
          "emit split mesh direct");

    const uint32_t exp_reg_off = gm_native_gfx12_sh_reg_off(kRegSpiShaderGsMeshletExpAlloc);
    std::vector<uint32_t> exp_vals;
    uint32_t direct_draws = 0u;
    uint32_t i = 0u;
    const uint32_t len = chain.chunks[0].len_dw;
    while (i < len) {
        const uint32_t hdr = ib[i];
        const uint32_t op = (hdr >> 8u) & 0xFFu;
        const uint32_t cnt = ((hdr >> 16u) & 0x3FFFu) + 1u;
        CHECK(i + 1u + cnt <= len, "PM4 packet in bounds");
        if (op == GM_NATIVE_PM4_OP_SET_SH_REG && cnt >= 2u && (ib[i + 1u] & 0xFFFFu) == exp_reg_off) {
            exp_vals.push_back(ib[i + 2u]);
        }
        if (op == kPm4OpDispatchMeshDirect) {
            ++direct_draws;
        }
        i += 1u + cnt;
    }
    CHECK(direct_draws == 2u, "2-pass split must emit 2 DISPATCH_MESH_DIRECT packets");
    CHECK(exp_vals.size() >= 2u &&
              exp_vals[exp_vals.size() - 2u] == (256u | (256u << 9u)) &&
              exp_vals[exp_vals.size() - 1u] == (256u | (144u << 9u)),
          "2-pass split must emit distinct pass0 (256) and pass1 (144) exp_alloc before each draw");
    ++g_pass;
}

static void test_gfx_runner_mesh_direct_pass1_shader_switch() {
    gm_native_gpu_profile_t prof = make_gfx12_profile();
    MeshDispatchPlanRequest req{};
    req.mesh_threads[0] = 64u; req.mesh_threads[1] = 1u; req.mesh_threads[2] = 1u;
    req.grid_dims[0] = 1u; req.grid_dims[1] = 1u; req.grid_dims[2] = 1u;
    req.max_output_vertices = 128u;
    req.max_output_primitives = 300u; /* split_factor = 2 (256 + 44) */
    req.topology = MeshOutputTopology::Triangle;

    MeshDispatchPlan plan{};
    CHECK(plan_mesh_dispatch(&prof, req, plan) == MeshTessStatus::Ok, "mesh plan ok");
    CHECK(plan.split_factor == 2u, "300 prims => split_factor=2");

    NativeGfxRenderPassSpec spec{};
    spec.screen_scissor = {0, 0, 64, 64};
    spec.initial_viewport = {0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f, true};
    spec.initial_scissor = {0, 0, 64, 64};
    spec.initial_pipeline.gs_code_va = 0x0000000200010000ull;
    spec.initial_pipeline.gs_rsrc1 = 0x10u;
    spec.initial_pipeline.gs_rsrc2 = 0x20u;
    spec.initial_pipeline.gs_wave32 = true;
    spec.initial_pipeline.ps_code_va = 0x0000000200020000ull;
    spec.initial_pipeline.ps_rsrc1 = 0x10u;
    spec.initial_pipeline.ps_rsrc2 = 0x20u;
    spec.initial_pipeline.ps_wave32 = true;
    spec.emit_preamble = false;

    gm_native_gfx_color_target_t ct{};
    ct.enabled = true;
    ct.gpu_va = 0x0000000200100000ull;
    ct.width = 64u;
    ct.height = 64u;
    ct.linear_pitch_pixels = 64u;
    ct.sample_count = 1u;
    ct.format = GM_NATIVE_FMT_RGBA8_UNORM;
    spec.color_targets.push_back(ct);

    NativeGfxDrawCall draw{};
    draw.kind = NativeGfxDrawKind::MeshDirect;
    draw.has_mesh_plan = true;
    draw.special().mesh_plan = plan;
    draw.has_mesh_pass1_pipeline = true;
    draw.special().mesh_pass1_pipeline = spec.initial_pipeline;
    draw.special().mesh_pass1_pipeline.gs_code_va = 0x0000000200030000ull;
    spec.draws.push_back(draw);

    std::vector<uint32_t> ib(2048u, 0u);
    gm_native_gfx_ib_chain_t chain{};
    gm_native_gfx_ib_chain_init(&chain, 64u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, ib.data(), 0x0000000100000000ull,
                                           static_cast<uint32_t>(ib.size())),
          "add chunk");

    NativeGfxSubmitResult res{};
    CHECK(encode_gfx_render_pass(spec, nullptr, chain, res),
          "encode_gfx_render_pass must handle NativeGfxDrawKind::MeshDirect");

    const uint32_t pgm_lo_off = gm_native_gfx12_sh_reg_off(GM_NATIVE_R_00B224_SPI_SHADER_PGM_LO_ES);
    const uint32_t stages_off = gm_native_gfx12_ctx_reg_off(GM_NATIVE_R_028A98_VGT_SHADER_STAGES_EN);
    bool saw_pass1_va = false;
    uint32_t last_stages_en = 0u;
    uint32_t draws_seen = 0u;
    const uint32_t len = chain.chunks[0].len_dw;
    for (uint32_t i = 0u; i < len;) {
        const uint32_t hdr = ib[i];
        if (hdr == 0xFFFF1000u) {
            ++i;
            continue;
        }
        const uint32_t op = (hdr >> 8u) & 0xFFu;
        const uint32_t cnt = ((hdr >> 16u) & 0x3FFFu) + 1u;
        CHECK(i + 1u + cnt <= len, "PM4 bounds");
        if (op == GM_NATIVE_PM4_OP_SET_SH_REG && cnt >= 2u && (ib[i + 1u] & 0xFFFFu) == pgm_lo_off) {
            if (ib[i + 2u] == static_cast<uint32_t>(0x0000000200030000ull >> 8u)) {
                saw_pass1_va = true;
            }
        }
        if (op == GM_NATIVE_PM4_OP_SET_CONTEXT_REG && cnt >= 2u && (ib[i + 1u] & 0xFFFFu) == stages_off) {
            last_stages_en = ib[i + 2u];
        }
        if (op == kPm4OpDispatchMeshDirect) {
            ++draws_seen;
        }
        i += 1u + cnt;
    }
    CHECK(draws_seen == 2u, "MeshDirect split must emit 2 draws");
    CHECK(saw_pass1_va, "pass 1 must switch SPI_SHADER_PGM_LO_ES to pass1 shader VA");
    CHECK((last_stages_en & kVgtStagesGsFastLaunch) != 0u,
          "VGT_SHADER_STAGES_EN must keep GS_FAST_LAUNCH set across pass 0 & pass 1");
    ++g_pass;
}

int main() {
    test_mesh_policy_and_object_reject();
    test_mesh_footnote10_and_indirect_bounds();
    test_mesh_vertex_cap_and_two_pass_subpass_emit();
    test_gfx_runner_mesh_direct_pass1_shader_switch();
    std::printf("test_native_m3_mesh: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
