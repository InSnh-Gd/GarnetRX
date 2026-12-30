/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_mesh_gang.cpp - Offline ASan+UBSan regression tests for
 * pure-native Object+Mesh pipelines, ACE task rings, GFX12 TASKMESH ACE PM4
 * packets (0xA9/0xAA/0xAD), paired 0x4D emission, and gang submit semantics.
 */
#include "native/gm_native_gfx_runner.h"
#include "native/gm_native_mesh_gang_pure.h"
#include "native/gm_native_mesh_stage_a_pure.h"
#include "native/gm_native_mesh_tess.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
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

static void test_gate_and_descriptor_validation() {
    /* Default-ON with =0 kill-switch; WindowServer always false. */
    CHECK(native_mesh_object_enabled(nullptr), "object+mesh defaults ON");
    CHECK(native_mesh_object_enabled(""), "empty env keeps object+mesh ON");
    CHECK(!native_mesh_object_enabled("0"), "env=0 disables object+mesh");
    CHECK(native_mesh_object_enabled("1"), "GARNET_NATIVE_MESH_OBJECT=1 enables object+mesh");

    CHECK(native_mesh_object_ready(true, nullptr, nullptr), "object+mesh ready in WindowServer");
    CHECK(!native_mesh_object_ready(true, "1", "0"), "WindowServer honours =0");
    CHECK(!native_mesh_object_ready(false, "0", "1"),
          "GARNET_NATIVE_MESH=0 kill-switch must override object+mesh");
    CHECK(native_mesh_object_ready(false, nullptr, nullptr),
          "default env enables object+mesh on non-WS");
    CHECK(!native_mesh_object_ready(false, nullptr, "0"),
          "GARNET_NATIVE_MESH_OBJECT=0 disables object+mesh");
    CHECK(native_mesh_object_ready(false, "1", "1"),
          "non-WS with GARNET_NATIVE_MESH_OBJECT=1 enables object+mesh");

    MeshObjectPipelineDescInput d{};
    d.has_object_function = true;
    d.has_mesh_function = true;
    d.has_fragment_function = true;
    d.max_threads_per_object_tg = 64u;
    d.max_threads_per_mesh_tg = 64u;
    d.max_total_threadgroups_per_mesh_grid = 1024u;
    d.payload_memory_length = 256u;
    d.shader_payload_bytes = 128u;
    d.object_lds_bytes = 4096u;
    d.mesh_lds_bytes = 4096u;
    d.max_output_vertices = 128u;
    d.max_output_primitives = 512u;

    std::string err;
    CHECK(validate_mesh_object_pipeline_desc(d, err), "valid object+mesh desc accepted");

    /* privateFunctions explicitly permitted by Footnote 10. */
    d.footnote10_flags = kMeshFn10PrivateFunctions;
    CHECK(validate_mesh_object_pipeline_desc(d, err), "privateFunctions allowed");

    /* Disallowed Footnote 10 flags on object/mesh must fail closed. */
    const uint32_t bad_fn10[] = {
        kMeshFn10PublicFunctions,
        kMeshFn10BinaryFunctions,
        kMeshFn10Groups,
        kMeshFn10SupportAddBinFns,
        kMeshFn10VftMetadata,
        kMeshFn10Raytracing,
    };
    for (uint32_t f : bad_fn10) {
        MeshObjectPipelineDescInput bad = d;
        bad.footnote10_flags = f;
        CHECK(!validate_mesh_object_pipeline_desc(bad, err), "Footnote 10 rejection");
    }

    /* Payload validation: cap, alignment, shader size, nil-object rule. */
    {
        MeshObjectPipelineDescInput bad = d;
        bad.payload_memory_length = kMeshMaxPayloadBytes + 1u;
        CHECK(!validate_mesh_object_pipeline_desc(bad, err), "payload > 16384 rejected");

        bad = d;
        bad.payload_memory_length = 132u; /* not 16B aligned */
        CHECK(!validate_mesh_object_pipeline_desc(bad, err), "unaligned payload rejected");

        bad = d;
        bad.payload_memory_length = 64u;
        bad.shader_payload_bytes = 128u;
        CHECK(!validate_mesh_object_pipeline_desc(bad, err), "payload < shader requirement rejected");

        bad = d;
        bad.has_object_function = false;
        bad.payload_memory_length = 16u;
        CHECK(!validate_mesh_object_pipeline_desc(bad, err), "non-zero payload without object rejected");

        bad = d;
        bad.has_object_function = false;
        bad.payload_memory_length = 0u;
        bad.shader_payload_bytes = 0u;
        CHECK(validate_mesh_object_pipeline_desc(bad, err), "mesh-only with 0 payload accepted");
    }

    /* Threadgroup, grid, and LDS bounds. */
    {
        MeshObjectPipelineDescInput bad = d;
        bad.max_threads_per_object_tg = kMeshMaxThreadgroupThreads + 1u;
        CHECK(!validate_mesh_object_pipeline_desc(bad, err), "object TG > 1024 rejected");

        bad = d;
        bad.max_total_threadgroups_per_mesh_grid = kMeshMaxTotalThreadgroups + 1ull;
        CHECK(!validate_mesh_object_pipeline_desc(bad, err), "grid > 2^24 rejected");

        bad = d;
        bad.object_lds_bytes = GM_NATIVE_GFX12_MAX_LDS_BYTES + 1u;
        CHECK(!validate_mesh_object_pipeline_desc(bad, err), "object LDS > 64 KiB rejected");

        bad = d;
        bad.max_output_vertices = 257u;
        CHECK(!validate_mesh_object_pipeline_desc(bad, err), "mesh max_output_vertices > 256 rejected");
    }

    /* Object Footnote 10 binding guard & threadgroup memory limit. */
    CHECK(validate_object_footnote10_binding(false, false, err), "regular object binding allowed");
    CHECK(!validate_object_footnote10_binding(true, false, err), "object VFT rejected");
    CHECK(!validate_object_footnote10_binding(false, true, err), "object RT/AS rejected");
    CHECK(validate_object_tg_mem_length(32768u, 0u, err), "32 KiB object TG mem allowed");
    CHECK(!validate_object_tg_mem_length(32768u, 16u, err), "> 32 KiB object TG mem rejected");

    ++g_pass;
}

static void test_mesh_threads_grid_and_task_ring_layout() {
    uint32_t out[3] = {};
    CHECK(compute_mesh_threads_grid(33u, 1u, 1u, 32u, 1u, 1u, out) &&
              out[0] == 2u && out[1] == 1u && out[2] == 1u,
          "ceil_div(33, 32) == 2");
    CHECK(compute_mesh_threads_grid(64u, 32u, 5u, 32u, 16u, 4u, out) &&
              out[0] == 2u && out[1] == 2u && out[2] == 2u,
          "3D ceil_div exact and partial");
    CHECK(!compute_mesh_threads_grid(0u, 1u, 1u, 32u, 1u, 1u, out), "zero grid axis rejected");
    CHECK(!compute_mesh_threads_grid(32u, 1u, 1u, 0u, 1u, 1u, out), "zero tg axis rejected");
    CHECK(!compute_mesh_threads_grid(kMeshMaxGridDimAxis + 1u, 1u, 1u, 1u, 1u, 1u, out),
          "resulting group count > 65535 rejected");

    /* Exact ring_offsets_bo_ V# offsets matching gm_mesa_gfx_mesh_tess.cpp. */
    static_assert(kRingOffAttrDesc == 0u, "attr ring V# at +0");
    static_assert(kRingOffTaskDrawDesc == 16u, "task draw ring V# at +16");
    static_assert(kRingOffTaskPayloadDesc == 32u, "task payload ring V# at +32");
    static_assert(kRingOffMeshScratchDesc == 48u, "mesh scratch ring V# at +48");
    static_assert(kTaskUserSgprRingOffsets == 4u, "task s[4:5] = ring_offsets_bo + 16");
    static_assert(kTaskUserSgprRingEntry == 8u, "task s[8] = task_ring_entry");
    static_assert(kTaskNumUserSgprs == 10u, "task has 10 user SGPRs");
    static_assert(kMeshTaskRingEntryUserSgpr == 7u, "mesh ud[7] = task_ring_entry");

    /* Verify task control block matches Mesa radv_initialise_task_control_buffer. */
    uint32_t ctrl[9] = {};
    const uint64_t draw_va = 0x0000008012345600ull;
    CHECK(fill_task_control_block(ctrl, 1024u, draw_va), "valid 256B-aligned draw_va accepted");
    CHECK(ctrl[0] == 1024u && ctrl[1] == 0u, "write_ptr == {num_entries, 0}");
    CHECK(ctrl[2] == 1024u && ctrl[3] == 0u, "read_ptr == {num_entries, 0}");
    CHECK(ctrl[4] == 1024u && ctrl[5] == 0u, "dealloc_ptr == {num_entries, 0}");
    CHECK(ctrl[6] == 1024u, "num_entries");
    CHECK(ctrl[7] == 0x12345600u && ctrl[8] == 0x80u, "draw_ring_va lo/hi");

    CHECK(!fill_task_control_block(ctrl, 1024u, draw_va + 4u), "unaligned draw_va rejected");
    CHECK(!fill_task_control_block(ctrl, 1024u, 0ull), "null draw_va rejected");
    CHECK(!fill_task_control_block(ctrl, 0u, draw_va), "zero entries rejected");
    CHECK(!fill_task_control_block(ctrl, 1000u, draw_va), "non-pow2 entries rejected");

    ++g_pass;
}

static void test_ace_pm4_packets_and_validator() {
    uint32_t buf[128] = {};
    uint32_t len = 0u;
    std::string err;

    const uint64_t ctrl_va = 0x0000008000010000ull;
    CHECK(emit_task_state_init_pm4(buf, 128u, len, ctrl_va, true, err), "emit 0xA9 ACE");
    CHECK(len == 3u, "0xA9 is 3 dwords");
    CHECK(buf[0] == ((3u << 30) | (1u << 16) | (0xA9u << 8) | (1u << 1)),
          "0xA9 header has count=1, op=0xA9, SHADER_TYPE=1");
    CHECK(buf[1] == 0x00010000u && buf[2] == 0x80u, "0xA9 ctrlbuf VA lo/hi");

    TaskDirectAceDesc ddesc{};
    ddesc.x = 4u;
    ddesc.y = 2u;
    ddesc.z = 1u;
    ddesc.wave32 = true;
    ddesc.ring_entry_user_sgpr = kTaskUserSgprRingEntry;
    CHECK(emit_dispatch_taskmesh_direct_ace_pm4(buf, 128u, len, ddesc, err), "emit 0xAA");
    CHECK(len == 9u, "0xA9 + 0xAA is 9 dwords");
    CHECK(buf[3] == ((3u << 30) | (4u << 16) | (0xAAu << 8) | (1u << 1)),
          "0xAA header has count=4, op=0xAA, SHADER_TYPE=1");
    CHECK(buf[4] == 4u && buf[5] == 2u && buf[6] == 1u, "0xAA grid x,y,z");
    CHECK((buf[7] & kComputeDispatchInitComputeShaderEn) != 0u &&
              (buf[7] & kComputeDispatchInitCsW32En) != 0u &&
              (buf[7] & kComputeDispatchInitDisableDispPremptEn) != 0u,
          "0xAA dispatch_initiator sets CS_EN | CS_W32_EN | DISABLE_DISP_PREMPT_EN");
    CHECK(buf[8] == 0x248u, "0xAA ring_entry_reg == COMPUTE_USER_DATA_8 SH offset (0x248)");

    TaskIndirectMultiAceDesc idesc{};
    idesc.indirect_data_va = 0x0000008000020000ull;
    idesc.draw_count = 1u;
    idesc.stride_bytes = 12u;
    idesc.ring_entry_user_sgpr = kTaskUserSgprRingEntry;
    idesc.draw_id_user_sgpr = kTaskUserSgprDrawId;
    idesc.draw_id_enable = true;
    idesc.wave32 = true;
    CHECK(emit_dispatch_taskmesh_indirect_multi_ace_pm4(buf, 128u, len, idesc, err), "emit 0xAD");
    CHECK(len == 20u, "0xA9 + 0xAA + 0xAD is 20 dwords");
    CHECK(buf[9] == ((3u << 30) | (9u << 16) | (0xADu << 8) | (1u << 1)),
          "0xAD header has count=9, op=0xAD, SHADER_TYPE=1");
    CHECK(buf[12] == 0x248u, "0xAD S_AD2_RING_ENTRY_REG == 0x248");
    CHECK((buf[13] & (1u << 3)) == 0u, "0xAD keeps XYZ_DIM_ENABLE=0");
    CHECK((buf[13] & (1u << 2)) != 0u && ((buf[13] >> 16) & 0xFFFFu) == 0x249u,
          "0xAD enables draw_id at COMPUTE_USER_DATA_9 (0x249)");
    CHECK(buf[15] == 1u && buf[18] == 12u, "0xAD draw_count=1 stride=12");

    const auto vres = validate_taskmesh_ace_pm4(buf, len);
    CHECK(vres.valid && vres.task_state_init_pkts == 1u &&
              vres.direct_ace_pkts == 1u && vres.indirect_multi_ace_pkts == 1u,
          "ACE PM4 validator accepts well-formed stream");

    /* Negative tests: misaligned VA, zero grid, bad SHATTER/SHADER_TYPE, reserved bits. */
    uint32_t bad_len = 0u;
    CHECK(!emit_task_state_init_pm4(buf, 128u, bad_len, ctrl_va + 4u, true, err),
          "unaligned 0xA9 VA rejected");
    TaskDirectAceDesc bad_d = ddesc;
    bad_d.x = 0u;
    CHECK(!emit_dispatch_taskmesh_direct_ace_pm4(buf, 128u, bad_len, bad_d, err),
          "zero x in 0xAA rejected");
    TaskIndirectMultiAceDesc bad_i = idesc;
    bad_i.indirect_data_va += 2ull;
    CHECK(!emit_dispatch_taskmesh_indirect_multi_ace_pm4(buf, 128u, bad_len, bad_i, err),
          "misaligned indirect VA in 0xAD rejected");
    bad_i = idesc;
    bad_i.xyz_dim_enable = true;
    CHECK(!emit_dispatch_taskmesh_indirect_multi_ace_pm4(buf, 128u, bad_len, bad_i, err),
          "XYZ_DIM_ENABLE=1 must fail closed");

    /* Validator rejects wrong SHADER_TYPE on ACE stream. */
    uint32_t bad_pkt[3] = {
        (3u << 30) | (1u << 16) | (0xA9u << 8), /* SHADER_TYPE=0 on ACE */
        0x00010000u, 0x80u
    };
    CHECK(!validate_taskmesh_ace_pm4(bad_pkt, 3u).valid,
          "validator rejects SHADER_TYPE=0 on ACE stream");

    ++g_pass;
}

static void test_paired_ace_and_gfx_encoding() {
    const gm_native_gpu_profile_t prof = make_gfx12_profile();
    MeshDispatchPlanRequest preq{};
    preq.has_object_stage = true;
    preq.object_threads[0] = 32u; preq.object_threads[1] = 1u; preq.object_threads[2] = 1u;
    preq.mesh_threads[0] = 32u; preq.mesh_threads[1] = 1u; preq.mesh_threads[2] = 1u;
    preq.grid_dims[0] = 3u; preq.grid_dims[1] = 1u; preq.grid_dims[2] = 1u;
    preq.payload_bytes = 256u;
    preq.max_output_vertices = 128u;
    preq.max_output_primitives = 512u; /* Triggers 2-pass split! */
    preq.topology = MeshOutputTopology::Triangle;
    preq.mesh_wave32 = true;

    MeshDispatchPlan plan{};
    std::string err;
    CHECK(plan_mesh_dispatch(&prof, preq, plan, &err) == MeshTessStatus::Ok, "plan 2-pass task+mesh");
    CHECK(plan.uses_task_stage && plan.split_factor == 2u, "2-pass split with task stage");

    NativeGfxRenderPassSpec spec{};
    spec.screen_scissor = {0u, 0u, 64u, 64u};
    spec.initial_viewport = {0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f, true};
    spec.initial_scissor = {0u, 0u, 64u, 64u};
    spec.initial_raster = gm_native_gfx_default_metal_raster_state();
    spec.initial_pipeline.gs_code_va = 0x0000008001000000ull;
    spec.initial_pipeline.gs_rsrc1 = 0x10u;
    spec.initial_pipeline.gs_rsrc2 = 0x20u;
    spec.initial_pipeline.gs_wave32 = true;
    spec.emit_preamble = false;
    spec.emit_host_end_barrier = false;

    NativeGfxDrawCall draw{};
    draw.kind = NativeGfxDrawKind::MeshDirect;
    draw.has_mesh_plan = true;
    draw.special().mesh_plan = plan;
    draw.has_mesh_pass1_pipeline = true;
    draw.special().mesh_pass1_pipeline = spec.initial_pipeline;
    draw.special().mesh_pass1_pipeline.gs_code_va = 0x0000008001010000ull;
    draw.has_task_shader = true;
    draw.special().task_shader.code_va = 0x0000008001020000ull;
    draw.special().task_shader.rsrc1 = 0x30u;
    draw.special().task_shader.rsrc2 = 0x40u;
    draw.special().task_shader.threads_x = 32u;
    draw.special().task_shader.threads_y = 1u;
    draw.special().task_shader.threads_z = 1u;
    draw.special().task_shader.wave32 = true;
    draw.special().task_grid_dims[0] = 3u;
    draw.special().task_grid_dims[1] = 1u;
    draw.special().task_grid_dims[2] = 1u;
    draw.special().task_user_data = {0x1111u, 0x80u, 0u, 0u, 0x2222u, 0x80u, 0x3333u, 0x80u, 0u, 0u};
    spec.draws.push_back(draw);

    const uint64_t ctrl_va = 0x0000008002000000ull;
    std::vector<uint32_t> ace_ib(1024u, 0u);
    uint32_t ace_len = 0u;
    CHECK(encode_ace_task_pass(spec, ctrl_va, ace_ib.data(),
                               static_cast<uint32_t>(ace_ib.size()), ace_len, err),
          "encode_ace_task_pass succeeds");
    const auto ace_v = validate_taskmesh_ace_pm4(ace_ib.data(), ace_len);
    CHECK(ace_v.valid && ace_v.task_state_init_pkts == 1u && ace_v.direct_ace_pkts == 2u,
          "ACE IB emits 1x 0xA9 + 2x 0xAA (paired for 2-pass split)");

    std::vector<uint32_t> gfx_ib(4096u, 0u);
    gm_native_gfx_ib_chain_t chain{};
    gm_native_gfx_ib_chain_init(&chain, 16u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, gfx_ib.data(), 0x0000008003000000ull,
                                           static_cast<uint32_t>(gfx_ib.size())),
          "attach GFX IB chunk");
    NativeGfxSubmitResult gres{};
    CHECK(encode_gfx_render_pass(spec, nullptr, chain, gres, ctrl_va),
          "encode_gfx_render_pass succeeds for task+mesh");

    /* Confirm GFX IB contains 1x 0xA9 (SHADER_TYPE=0) and 2x 0x4D (paired 1:1 with ACE). */
    uint32_t gfx_init_count = 0u;
    uint32_t gfx_taskmesh_count = 0u;
    uint32_t i = 0u;
    while (i < chain.chunks[0].len_dw) {
        const uint32_t hdr = gfx_ib[i];
        const uint32_t type = hdr >> 30;
        if (type != 3u) break;
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = ((hdr >> 16) & 0x3FFFu) + 1u;
        if (op == kPm4OpDispatchTaskStateInit) {
            CHECK((hdr & (1u << 1)) == 0u, "GFX 0xA9 must use SHADER_TYPE=0");
            ++gfx_init_count;
        } else if (op == kPm4OpDispatchTaskmeshGfx) {
            const uint32_t ring_off = (gfx_ib[i + 1u] >> 16) & 0xFFFFu;
            CHECK(ring_off == gm_native_gfx12_sh_reg_off(
                                  GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 7u * 4u),
                  "GFX 0x4D ring_entry_user_sgpr == 7");
            CHECK((gfx_ib[i + 2u] & kMeshTaskXyzDimEn) == 0u,
                  "GFX 0x4D disables XYZ_DIM");
            ++gfx_taskmesh_count;
        }
        i += 1u + cnt;
    }
    CHECK(gfx_init_count == 1u && gfx_taskmesh_count == 2u,
          "GFX IB emits 1x 0xA9 + 2x 0x4D paired with ACE");

    /* Verify ACE task shader scratch > 0 fails closed honestly. */
    NativeGfxRenderPassSpec scratch_spec = spec;
    scratch_spec.draws[0].special().task_shader.scratch_bytes_per_wave = 256u;
    uint32_t scratch_len = 0u;
    CHECK(!encode_ace_task_pass(scratch_spec, ctrl_va, ace_ib.data(),
                                static_cast<uint32_t>(ace_ib.size()), scratch_len, err),
          "ACE task shader with non-zero scratch must fail closed");

    /* Verify COMPUTE_PGM_RSRC3 (0x228) is emitted even when rsrc3 == 0 (no stale carryover). */
    NativeGfxRenderPassSpec zero_rsrc3_spec = spec;
    zero_rsrc3_spec.draws[0].special().task_shader.rsrc3 = 0u;
    uint32_t r3_len = 0u;
    CHECK(encode_ace_task_pass(zero_rsrc3_spec, ctrl_va, ace_ib.data(),
                               static_cast<uint32_t>(ace_ib.size()), r3_len, err),
          "encode_ace_task_pass succeeds with rsrc3==0");
    bool saw_rsrc3_zero = false;
    const uint32_t rsrc3_off = gm_native_gfx12_sh_reg_off(GM_NATIVE_R_00B8A0_COMPUTE_PGM_RSRC3);
    for (uint32_t k = 0u; k < r3_len; ) {
        const uint32_t hdr = ace_ib[k];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = ((hdr >> 16) & 0x3FFFu) + 1u;
        if (op == GM_NATIVE_PM4_OP_SET_SH_REG && ace_ib[k + 1u] == rsrc3_off && ace_ib[k + 2u] == 0u) {
            saw_rsrc3_zero = true;
            break;
        }
        k += 1u + cnt;
    }
    CHECK(saw_rsrc3_zero, "COMPUTE_PGM_RSRC3 must be written even when 0");

    ++g_pass;
}

static void test_gang_submit_semantics_and_cleanup() {
    struct MockState {
        int submit_rc = 0;
        uint64_t ret_gfx = 0x101ull;
        uint64_t ret_comp = 0x201ull;
        int submit_calls = 0;
        std::vector<uint64_t> waited;
    } st;

    auto submit_fn = [&](uint64_t &out_gfx, uint64_t &out_comp) -> int {
        ++st.submit_calls;
        out_gfx = st.ret_gfx;
        out_comp = st.ret_comp;
        return st.submit_rc;
    };
    auto wait_fn = [&](uint64_t seq, uint64_t) -> bool {
        st.waited.push_back(seq);
        return true;
    };

    /* 1. Happy path: both seqnos returned and waited on retire. */
    MeshGangSubmitResult res{};
    std::string err;
    CHECK(run_mesh_gang_submit(submit_fn, wait_fn, true, 1000ull, res, err),
          "gang submit happy path");
    CHECK(res.gfx_seqno == 0x101ull && res.comp_seqno == 0x201ull, "both seqnos exposed");
    CHECK(st.waited.size() == 2u && st.waited[0] == 0x101ull && st.waited[1] == 0x201ull,
          "both gfx and comp seqnos waited before recycle");

    /* 2. Partial failure (gfx failed AFTER comp launched): comp_seqno MUST still be drained! */
    st.waited.clear();
    st.submit_rc = -5;
    st.ret_gfx = 0ull;
    st.ret_comp = 0x202ull;
    CHECK(!run_mesh_gang_submit(submit_fn, wait_fn, false, 1000ull, res, err),
          "failed gang submit returns false");
    CHECK(res.comp_seqno == 0x202ull, "comp_seqno preserved on gfx failure");
    CHECK(st.waited.size() == 1u && st.waited[0] == 0x202ull,
          "launched comp_seqno drained even on async gfx failure");

    /* 3. Compute launch failure (both 0): nothing waited. */
    st.waited.clear();
    st.submit_rc = -22;
    st.ret_gfx = 0ull;
    st.ret_comp = 0ull;
    CHECK(!run_mesh_gang_submit(submit_fn, wait_fn, true, 1000ull, res, err),
          "compute failure fails closed");
    CHECK(st.waited.empty(), "no wait when neither ring launched");

    /* 4. gfx wait failure during retire MUST still wait/drain comp_seqno (no short-circuit). */
    st.waited.clear();
    st.submit_rc = 0;
    st.ret_gfx = 0x301ull;
    st.ret_comp = 0x401ull;
    auto failing_gfx_wait = [&](uint64_t seq, uint64_t) -> bool {
        st.waited.push_back(seq);
        return seq != 0x301ull;
    };
    CHECK(!run_mesh_gang_submit(submit_fn, failing_gfx_wait, true, 1000ull, res, err),
          "gfx wait failure returns false");
    CHECK(st.waited.size() == 2u && st.waited[0] == 0x301ull && st.waited[1] == 0x401ull,
          "comp_seqno still drained when gfx wait fails");
    CHECK(!res.gfx_drained && res.comp_drained,
          "gfx_drained/comp_drained honestly reflect unconfirmed gfx seqno");

    /* 5. Partial launch with failing comp drain sets comp_drained=false so caller pins slot. */
    st.waited.clear();
    st.submit_rc = -5;
    st.ret_gfx = 0ull;
    st.ret_comp = 0x502ull;
    auto failing_all_wait = [&](uint64_t seq, uint64_t) -> bool {
        st.waited.push_back(seq);
        return false;
    };
    CHECK(!run_mesh_gang_submit(submit_fn, failing_all_wait, false, 1000ull, res, err),
          "partial failure with unconfirmed comp drain returns false");
    CHECK(res.comp_seqno == 0x502ull && !res.comp_drained && res.gfx_drained,
          "unconfirmed comp drain leaves comp_drained=false for slot pinning");

    ++g_pass;
}

static gm_native_gpu_profile_t make_gfx12_sku_profile(uint32_t gc_version,
                                                      uint32_t num_se,
                                                      uint32_t max_scratch_waves) {
    gm_native_gpu_profile_t p = make_gfx12_profile();
    p.gc_version = gc_version;
    p.num_se = num_se;
    p.max_se = num_se;
    p.num_cu = num_se * p.max_good_cu_per_se;
    p.max_scratch_waves = max_scratch_waves;
    return p;
}

static void test_ace_task_scratch_and_acquire_mem() {
    std::string err;
    const gm_native_gpu_profile_t base_prof = make_gfx12_profile();
    MeshDispatchPlanRequest preq{};
    preq.has_object_stage = true;
    preq.object_threads[0] = 32u; preq.object_threads[1] = 1u; preq.object_threads[2] = 1u;
    preq.payload_bytes = 64u;
    preq.mesh_threads[0] = 32u; preq.mesh_threads[1] = 1u; preq.mesh_threads[2] = 1u;
    preq.grid_dims[0] = 2u; preq.grid_dims[1] = 1u; preq.grid_dims[2] = 1u;
    preq.max_output_vertices = 3u;
    preq.max_output_primitives = 1u;
    preq.topology = MeshOutputTopology::Triangle;
    preq.mesh_wave32 = true;
    MeshDispatchPlan plan{};
    CHECK(plan_mesh_dispatch(&base_prof, preq, plan, &err) == MeshTessStatus::Ok &&
              plan.uses_task_stage && plan.split_factor == 1u,
          "plan single-pass task+mesh for ACE scratch test");

    NativeGfxRenderPassSpec spec{};
    spec.screen_scissor = {0u, 0u, 64u, 64u};
    spec.initial_viewport = {0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f, true};
    spec.initial_scissor = {0u, 0u, 64u, 64u};
    spec.initial_raster = gm_native_gfx_default_metal_raster_state();
    spec.initial_pipeline.gs_code_va = 0x0000008001000000ull;
    spec.initial_pipeline.gs_rsrc1 = 0x10u;
    spec.initial_pipeline.gs_rsrc2 = 0x20u;
    spec.initial_pipeline.gs_wave32 = true;

    NativeGfxDrawCall draw{};
    draw.kind = NativeGfxDrawKind::MeshDirect;
    draw.has_mesh_plan = true;
    draw.special().mesh_plan = plan;
    draw.has_task_shader = true;
    draw.special().task_shader.code_va = 0x0000008001020000ull;
    draw.special().task_shader.rsrc1 = 0x30u;
    draw.special().task_shader.rsrc2 = 0x40u;
    draw.special().task_shader.threads_x = 32u;
    draw.special().task_shader.threads_y = 1u;
    draw.special().task_shader.threads_z = 1u;
    draw.special().task_shader.wave32 = true;
    draw.special().task_grid_dims[0] = 2u;
    draw.special().task_grid_dims[1] = 1u;
    draw.special().task_grid_dims[2] = 1u;
    spec.draws.push_back(draw);

    const uint64_t ctrl_va = 0x0000008002000000ull;
    const uint64_t scratch_va = 0x0000008004000000ull;
    std::vector<uint32_t> ace_ib(1024u, 0u);

    const uint32_t off_lo = gm_native_gfx12_sh_reg_off(GM_NATIVE_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO);
    const uint32_t off_hi = gm_native_gfx12_sh_reg_off(GM_NATIVE_R_00B844_COMPUTE_DISPATCH_SCRATCH_BASE_HI);
    const uint32_t off_tmp = gm_native_gfx12_sh_reg_off(GM_NATIVE_R_00B860_COMPUTE_TMPRING_SIZE);

    auto scan_scratch_regs = [&](uint32_t len, uint32_t &lo_cnt, uint32_t &hi_cnt, uint32_t &tmp_cnt,
                                 uint32_t &lo_val, uint32_t &hi_val, uint32_t &tmp_val) {
        lo_cnt = hi_cnt = tmp_cnt = 0u;
        lo_val = hi_val = tmp_val = 0u;
        for (uint32_t k = 0u; k < len; ) {
            const uint32_t hdr = ace_ib[k];
            const uint32_t op = (hdr >> 8u) & 0xFFu;
            const uint32_t cnt = ((hdr >> 16u) & 0x3FFFu) + 1u;
            if (op == GM_NATIVE_PM4_OP_SET_SH_REG && cnt >= 2u) {
                const uint32_t base_off = ace_ib[k + 1u];
                for (uint32_t j = 0u; j + 1u < cnt; ++j) {
                    const uint32_t r = base_off + j;
                    if (r == off_lo) { ++lo_cnt; lo_val = ace_ib[k + 2u + j]; }
                    else if (r == off_hi) { ++hi_cnt; hi_val = ace_ib[k + 2u + j]; }
                    else if (r == off_tmp) { ++tmp_cnt; tmp_val = ace_ib[k + 2u + j]; }
                }
            }
            k += 1u + cnt;
        }
    };

    /* 1. scratch_bytes_per_wave == 0 emits ZERO scratch register writes. */
    uint32_t len0 = 0u;
    CHECK(encode_ace_task_pass(spec, ctrl_va, ace_ib.data(),
                               static_cast<uint32_t>(ace_ib.size()), len0, err,
                               scratch_va, 0x1234u),
          "zero-scratch task draw succeeds");
    uint32_t lo_c = 0u, hi_c = 0u, tmp_c = 0u, lo_v = 0u, hi_v = 0u, tmp_v = 0u;
    scan_scratch_regs(len0, lo_c, hi_c, tmp_c, lo_v, hi_v, tmp_v);
    CHECK(lo_c == 0u && hi_c == 0u && tmp_c == 0u,
          "zero-scratch task draw emits zero COMPUTE_TMPRING/SCRATCH_BASE writes");

    /* 2. Multi-SKU (GFX1200 Navi44 & GFX1201 Navi48) scratch emission & dedup. */
    const gm_native_gpu_profile_t skus[2] = {
        make_gfx12_sku_profile(GM_NATIVE_GC_12_0_0_NAVI44, 2u, 1024u),
        make_gfx12_sku_profile(GM_NATIVE_GC_12_0_1_NAVI48, 4u, 2048u),
    };
    for (const auto &prof : skus) {
        const uint32_t aligned_bpw = gm_native_align_scratch_bytes_per_wave(&prof, 512u);
        uint32_t expected_tmpring = 0u;
        uint64_t total_bytes = 0ull;
        CHECK(gm_native_derive_scratch_tmpring_size(&prof, prof.max_scratch_waves,
                                                    aligned_bpw, &expected_tmpring,
                                                    &total_bytes) &&
                  expected_tmpring != 0u,
              "derive multi-SKU task COMPUTE_TMPRING_SIZE");

        NativeGfxRenderPassSpec sp = spec;
        sp.draws[0].special().task_shader.scratch_bytes_per_wave = 512u;
        sp.draws.push_back(sp.draws[0]); /* Second spilling draw must not re-emit scratch regs */
        uint32_t len_s = 0u;
        CHECK(encode_ace_task_pass(sp, ctrl_va, ace_ib.data(),
                                   static_cast<uint32_t>(ace_ib.size()), len_s, err,
                                   scratch_va, expected_tmpring),
              "encode_ace_task_pass emits ACE scratch for multi-SKU profile");
        CHECK(validate_taskmesh_ace_pm4(ace_ib.data(), len_s).valid,
              "ACE IB with scratch passes validator");
        scan_scratch_regs(len_s, lo_c, hi_c, tmp_c, lo_v, hi_v, tmp_v);
        CHECK(lo_c == 1u && hi_c == 1u && tmp_c == 1u &&
                  lo_v == static_cast<uint32_t>(scratch_va >> 8) &&
                  hi_v == static_cast<uint32_t>((scratch_va >> 40) & 0xFFu) &&
                  tmp_v == expected_tmpring,
              "ACE IB emits exact COMPUTE_DISPATCH_SCRATCH_BASE_LO/HI + COMPUTE_TMPRING_SIZE once");
    }

    /* 3. Missing, unaligned, non-canonical scratch VA and zero tmpring fail closed. */
    NativeGfxRenderPassSpec fail_sp = spec;
    fail_sp.draws[0].special().task_shader.scratch_bytes_per_wave = 256u;
    uint32_t bad_len = 0u;
    CHECK(!encode_ace_task_pass(fail_sp, ctrl_va, ace_ib.data(),
                                static_cast<uint32_t>(ace_ib.size()), bad_len, err,
                                0ull, 0x1001u),
          "missing task scratch VA fails closed");
    CHECK(!encode_ace_task_pass(fail_sp, ctrl_va, ace_ib.data(),
                                static_cast<uint32_t>(ace_ib.size()), bad_len, err,
                                scratch_va + 0x40ull, 0x1001u),
          "unaligned task scratch VA fails closed");
    CHECK(!encode_ace_task_pass(fail_sp, ctrl_va, ace_ib.data(),
                                static_cast<uint32_t>(ace_ib.size()), bad_len, err,
                                0x0001008004000000ull, 0x1001u),
          "non-canonical task scratch VA fails closed");
    CHECK(!encode_ace_task_pass(fail_sp, ctrl_va, ace_ib.data(),
                                static_cast<uint32_t>(ace_ib.size()), bad_len, err,
                                scratch_va, 0u),
          "zero task TMPRING_SIZE fails closed");

    /* 4. ACE/Compute ACQUIRE_MEM keeps ENGINE=ME (0), distinct from GFX ACQUIRE_MEM_ME bit. */
    uint32_t comp_words[64] = {};
    gm_native_compute_ib_t cib{};
    gm_native_ib_init(&cib, comp_words, 64u);
    CHECK(gm_native_ib_emit_barrier(&cib, GM_NATIVE_BARRIER_L0_COHERENT),
          "emit ACE/compute ACQUIRE_MEM barrier");
    bool saw_acquire = false;
    for (uint32_t k = 0u; k < cib.len_dw; ) {
        const uint32_t hdr = comp_words[k];
        const uint32_t op = (hdr >> 8u) & 0xFFu;
        const uint32_t cnt = ((hdr >> 16u) & 0x3FFFu) + 1u;
        if (op == GM_NATIVE_PM4_OP_ACQUIRE_MEM) {
            CHECK((hdr & GM_NATIVE_PM4_SHADER_TYPE_COMPUTE) != 0u,
                  "ACE/compute ACQUIRE_MEM sets SHADER_TYPE=1");
            CHECK(comp_words[k + 1u] == 0x00000000u,
                  "ACE/compute ACQUIRE_MEM keeps ENGINE=ME (0)");
            saw_acquire = true;
        }
        k += 1u + cnt;
    }
    CHECK(saw_acquire, "saw ACE/compute ACQUIRE_MEM packet");

    ++g_pass;
}

int main() {
    test_gate_and_descriptor_validation();
    test_mesh_threads_grid_and_task_ring_layout();
    test_ace_pm4_packets_and_validator();
    test_paired_ace_and_gfx_encoding();
    test_ace_task_scratch_and_acquire_mem();
    test_gang_submit_semantics_and_cleanup();
    std::printf("test_native_m3_mesh_gang: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
