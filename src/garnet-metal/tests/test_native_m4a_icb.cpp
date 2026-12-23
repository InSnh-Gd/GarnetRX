/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m4a_icb.cpp - Host ASan+UBSan regression & 10,000-iteration fuzz
 * suite for pure-native GFX12 GPU Indirect Command Buffer (ICB) expansion across
 * all 6 RDNA 4 SKUs (tools/emu/rdna4/).
 */
#include "native/gm_native_icb.h"
#include "native/gm_native_compute_bindings.h"
#include "rdna4_emu_types.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

#define EXPECT(cond, msg)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));                 \
            ++g_fail;                                                                              \
            return;                                                                                \
        }                                                                                          \
    } while (0)

struct SplitMix64 {
    uint64_t state;
    explicit SplitMix64(uint64_t seed) : state(seed) {}

    uint64_t next_u64() {
        uint64_t z = (state += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27u)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31u);
    }

    uint32_t next_u32() { return static_cast<uint32_t>(next_u64()); }
    uint32_t range(uint32_t lo, uint32_t hi) {
        return lo + (next_u32() % (hi - lo + 1u));
    }
};

gm_native_gpu_profile_t profile_from_emu_sku(rdna4_sku_id_t sku_id) {
    const rdna4_sku_profile_t *sku = rdna4_get_sku_profile(sku_id);
    gm_native_gpu_profile_t prof = {};
    if (!sku)
        return prof;
    const uint32_t gc_ver = (static_cast<uint32_t>(sku->gc_major) << 16u) |
                            (static_cast<uint32_t>(sku->gc_minor) << 8u) |
                            static_cast<uint32_t>(sku->gc_rev);
    gm_native_gpu_profile_from_geometry(&prof, gc_ver, sku->num_se, sku->num_cu_total);
    return prof;
}

gm::native::NativeIcbComputePsoMirror make_valid_compute_pso(uint64_t code_va,
                                                             uint32_t wave_size = 32u,
                                                             uint32_t inline_mask = 0u,
                                                             uint32_t num_sgprs = 4u) {
    gm::native::NativeIcbComputePsoMirror p{};
    p.code_va = code_va;
    p.rsrc1 = 0x002C0041u;
    p.rsrc2 = 0x0000008Cu;
    p.rsrc3 = 0x00000000u;
    p.compute_resource_limits = 0u; /* Derive dynamically from SKU profile */
    p.wave_size = wave_size;
    p.num_user_sgprs = num_sgprs;
    p.inline_buffer_mask = inline_mask;
    p.max_lds_bytes = 32768u;
    p.default_threads[0] = 64u;
    p.default_threads[1] = 1u;
    p.default_threads[2] = 1u;
    p.flags = gm::native::NATIVE_ICB_PSO_FLAG_VALID;
    p.elf_e_flags = GM_NATIVE_EF_AMDGPU_MACH_GFX1201;
    return p;
}

/* Host memory behind the VAs a render execution entry points at. */
constexpr uint64_t kStateVA = 0x0000000280000000ull;
constexpr uint64_t kVsTemplateVA = 0x0000000281000000ull;
constexpr uint64_t kPsTemplateVA = 0x0000000282000000ull;
constexpr uint32_t kTemplateBytes = 640u;

const uint32_t *read_test_memory(uint64_t va, uint32_t dwords) {
    static std::vector<uint32_t> state, vs_tmpl, ps_tmpl;
    if (state.empty()) {
        /* 2-dword barrier prefix, then one context register write. */
        state = {gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_EVENT_WRITE, 0u),
                 GM_NATIVE_EVENT_PS_PARTIAL_FLUSH | (4u << 8u),
                 gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_SET_CONTEXT_REG, 1u), 0u, 0u};
        for (uint32_t i = 0u; i < kTemplateBytes / 4u; ++i) {
            vs_tmpl.push_back(0x11000000u + i);
            ps_tmpl.push_back(0x22000000u + i);
        }
    }
    const struct { uint64_t base; const std::vector<uint32_t> *mem; } blocks[] = {
        {kStateVA, &state}, {kVsTemplateVA, &vs_tmpl}, {kPsTemplateVA, &ps_tmpl}};
    for (const auto &b : blocks) {
        if (va >= b.base && va + dwords * 4ull <= b.base + b.mem->size() * 4ull)
            return b.mem->data() + (va - b.base) / 4ull;
    }
    return nullptr;
}

gm::native::NativeIcbRenderPsoMirror make_valid_render_pso(bool post_draw_bop = false,
                                                           uint32_t vs_inline = 0u,
                                                           uint32_t ps_inline = 0u,
                                                           bool has_ps = true) {
    using namespace gm::native;
    NativeIcbRenderPsoMirror p{};
    p.state_va = kStateVA;
    p.barrier_dw = 2u;
    p.state_dw = 3u;
    p.flags = NATIVE_ICB_RPSO_VALID | NATIVE_ICB_RPSO_VS_STAGE_TABLE |
              (has_ps ? (NATIVE_ICB_RPSO_HAS_PS | NATIVE_ICB_RPSO_PS_STAGE_TABLE) : 0u) |
              (post_draw_bop ? NATIVE_ICB_RPSO_POST_DRAW_BOP : 0u);
    p.vs_template_va = kVsTemplateVA;
    p.ps_template_va = has_ps ? kPsTemplateVA : 0ull;
    p.vs_template_bytes = kTemplateBytes;
    p.ps_template_bytes = has_ps ? kTemplateBytes : 0u;
    p.vs_ud_count = 8u + 2u * vs_inline;
    p.ps_ud_count = has_ps ? 4u + 2u * ps_inline : 0u;
    for (uint32_t i = 0u; i < vs_inline; ++i)
        p.vs_inline_slot[i] = static_cast<uint8_t>(i * 2u);
    for (uint32_t i = 0u; i < ps_inline; ++i)
        p.ps_inline_slot[i] = static_cast<uint8_t>(i + 1u);
    for (uint32_t i = 0u; i < 16u; ++i)
        p.vs_ud[i] = 0xA0000000u + i;
    for (uint32_t i = 0u; i < 14u; ++i)
        p.ps_ud[i] = 0xB0000000u + i;
    return p;
}

gm::native::NativeIcbExpandResult expand_draws(const gm_native_gpu_profile_t &prof,
                                               const gm::native::NativeIcbRangeParams &params,
                                               const std::vector<gm::native::NativeIcbDrawSlot> &slots,
                                               const std::vector<gm::native::NativeIcbRenderPsoMirror> &psos,
                                               const gm::native::NativeIcbIndirectRange *range = nullptr,
                                               std::vector<uint32_t> *stage_out = nullptr) {
    std::vector<uint32_t> stages;
    gm::native::NativeIcbExpandResult res{};
    (void)gm::native::native_icb_expand_draw_ref(prof, params, slots.data(), slots.size(),
                                                 psos.data(), psos.size(), range, read_test_memory,
                                                 stage_out ? *stage_out : stages, res);
    return res;
}

gm::native::NativeIcbExpandPlanRequest make_base_compute_req(uint32_t max_cmds,
                                                             uint32_t dir_len,
                                                             uint32_t pso_cnt) {
    gm::native::NativeIcbExpandPlanRequest r{};
    r.flags = gm::native::NATIVE_ICB_FLAG_NONE;
    r.direct_location = 0u;
    r.direct_length = dir_len;
    r.max_commands = max_cmds;
    r.max_commands_per_ib = gm::native::kNativeIcbDefaultMaxCmdsPerIb;
    r.pso_table_count = pso_cnt;
    r.allowed_cmd_mask = gm::native::NATIVE_ICB_CMD_MASK_COMPUTE;
    r.icb_slots_va = 0x0000000100000000ull;
    r.icb_slots_bytes = static_cast<uint64_t>(max_cmds) * sizeof(gm::native::NativeIcbComputeSlot);
    r.pso_table_va = 0x0000000110000000ull;
    r.pso_table_bytes = static_cast<uint64_t>(pso_cnt) * sizeof(gm::native::NativeIcbComputePsoMirror);
    r.out_ib_base_va = 0x0000000120000000ull;
    r.out_ib_budget_bytes = 8ull * 1024ull * 1024ull;
    r.out_stage_table_base_va = 0x0000000130000000ull;
    r.out_stage_table_bytes = static_cast<uint64_t>(max_cmds) * gm::native::kNativeIcbStageTableStrideBytes;
    r.zero_page_va = 0x0000000140000000ull;
    r.zero_page_bytes = 4096ull;
    return r;
}

gm::native::NativeIcbExpandPlanRequest make_base_draw_req(uint32_t max_cmds,
                                                          uint32_t dir_len,
                                                          uint32_t pso_cnt) {
    gm::native::NativeIcbExpandPlanRequest r{};
    r.flags = gm::native::NATIVE_ICB_FLAG_NONE;
    r.direct_location = 0u;
    r.direct_length = dir_len;
    r.max_commands = max_cmds;
    r.max_commands_per_ib = gm::native::kNativeIcbDefaultMaxCmdsPerIb;
    r.pso_table_count = pso_cnt;
    r.allowed_cmd_mask = gm::native::NATIVE_ICB_CMD_MASK_RENDER;
    r.icb_slots_va = 0x0000000200000000ull;
    r.icb_slots_bytes = static_cast<uint64_t>(max_cmds) * sizeof(gm::native::NativeIcbDrawSlot);
    r.pso_table_va = 0x0000000210000000ull;
    r.pso_table_bytes = static_cast<uint64_t>(pso_cnt) * sizeof(gm::native::NativeIcbRenderPsoMirror);
    r.out_ib_base_va = 0x0000000220000000ull;
    r.out_ib_budget_bytes = 128ull * 1024ull * 1024ull;
    r.out_stage_table_base_va = 0x0000000230000000ull;
    r.out_stage_table_bytes =
        static_cast<uint64_t>(max_cmds) * 2ull * 768u;
    r.draw_stage_stride_bytes = 768u;
    r.zero_page_va = 0x0000000240000000ull;
    r.zero_page_bytes = 4096ull;
    return r;
}

bool cross_check_draw_chunks_with_gfx_oracle(const std::vector<gm::native::NativeIcbIbChunk> &chunks,
                                             uint32_t expected_auto,
                                             uint32_t expected_indexed,
                                             uint32_t expected_chains) {
    gm_native_gfx_ib_oracle_t oracle;
    gm_native_oracle_init(&oracle);
    for (size_t c = 0u; c < chunks.size(); ++c) {
        uint64_t next_va = 0ull;
        uint32_t next_dw = 0u;
        if (!gm_native_oracle_parse_chunk(&oracle, chunks[c].dwords.data(), chunks[c].len_dw,
                                          &next_va, &next_dw)) {
            return false;
        }
        if (c + 1u < chunks.size()) {
            if (next_va != chunks[c + 1u].gpu_va || next_dw != chunks[c + 1u].len_dw)
                return false;
        } else {
            if (next_va != 0ull)
                return false;
        }
    }
    return oracle.malformed_packets == 0u &&
           oracle.out_of_range_regs == 0u &&
           oracle.draw_auto_count == expected_auto &&
           oracle.draw_indexed_count == expected_indexed &&
           oracle.indirect_chain_pkts == expected_chains;
}

/* 1. Valid compute ICB slots (Direct TG, DispatchThreads, Wave32/Wave64, Barrier, Inherit). */
void test_valid_compute_icb_slots() {
    using namespace gm::native;

    gm_native_gpu_profile_t prof = profile_from_emu_sku(RDNA4_SKU_NAVI44_FULL_BAR);
    std::vector<NativeIcbComputePsoMirror> psos = {
        make_valid_compute_pso(0x0000000180000000ull, 32u, (1u << 0u) | (1u << 2u), 8u),
        make_valid_compute_pso(0x0000000180010000ull, 64u, 0u, 4u),
    };

    auto req = make_base_compute_req(8u, 5u, static_cast<uint32_t>(psos.size()));
    req.direct_location = 1u;
    NativeIcbExpandDispatchPlan plan{};
    EXPECT(native_icb_plan_compute_expand(prof, req, plan) == NativeIcbStatus::Ok, "plan compute");
    EXPECT(plan.bundle_entry_name == "icb_expand_compute", "compute entry name");
    EXPECT(plan.groups[0] == 1u && plan.threads[0] == 64u && plan.output_slot_count == 5u, "compute grid");

    std::vector<NativeIcbComputeSlot> slots(8u);
    /* Slot 1 (k=0): ConcurrentDispatch Wave32 with barrier + inline buffers */
    slots[1].kind = static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatch);
    slots[1].flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET | NATIVE_ICB_SLOT_FLAG_BARRIER;
    slots[1].pso_id = 0u;
    slots[1].grid_size[0] = 16u; slots[1].grid_size[1] = 4u; slots[1].grid_size[2] = 1u;
    slots[1].threadgroup_size[0] = 64u; slots[1].threadgroup_size[1] = 1u; slots[1].threadgroup_size[2] = 1u;
    slots[1].total_tg_mem_bytes = 4096u;
    slots[1].kernel_buffer_vas[0] = 0x0000000190000000ull;
    slots[1].kernel_buffer_vas[2] = 0x0000000190010000ull;

    /* Slot 2 (k=1): ConcurrentDispatchThreads Wave64 ceil-div */
    slots[2].kind = static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatchThreads);
    slots[2].flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
    slots[2].pso_id = 1u;
    slots[2].grid_size[0] = 1000u; slots[2].grid_size[1] = 33u; slots[2].grid_size[2] = 1u;
    slots[2].threadgroup_size[0] = 64u; slots[2].threadgroup_size[1] = 4u; slots[2].threadgroup_size[2] = 1u;

    /* Slot 3 (k=2): Empty */
    /* Slot 4 (k=3): Disabled */
    slots[4].kind = static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatch);
    slots[4].flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET | NATIVE_ICB_SLOT_FLAG_DISABLED;
    slots[4].pso_id = 0u;
    slots[4].grid_size[0] = 4u; slots[4].grid_size[1] = 1u; slots[4].grid_size[2] = 1u;
    slots[4].threadgroup_size[0] = 32u; slots[4].threadgroup_size[1] = 1u; slots[4].threadgroup_size[2] = 1u;

    /* Slot 5 (k=4): Zero grid => legal Metal no-op NOP */
    slots[5].kind = static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatch);
    slots[5].flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
    slots[5].pso_id = 0u;
    slots[5].grid_size[0] = 0u; slots[5].grid_size[1] = 1u; slots[5].grid_size[2] = 1u;
    slots[5].threadgroup_size[0] = 32u; slots[5].threadgroup_size[1] = 1u; slots[5].threadgroup_size[2] = 1u;

    NativeIcbExpandResult res{};
    EXPECT(native_icb_expand_compute_ref(prof, plan.params, slots.data(), slots.size(),
                                         psos.data(), psos.size(), nullptr, nullptr, 0u, res) ==
               NativeIcbStatus::Ok,
           "expand compute valid");
    EXPECT(res.active_cmds == 2u && res.nop_slots == 3u && res.rejected_slots == 0u, "compute counts");
    EXPECT(res.barriers_emitted == 1u && res.chunks.size() == 1u, "barrier + single chunk");

    NativeIcbPm4ValidationStats vstats{};
    EXPECT(native_icb_validate_pm4_chain(res.chunks, plan.params.out_ib_budget_bytes,
                                         psos.data(), psos.size(), &vstats) ==
               NativeIcbStatus::Ok,
           "validate compute PM4");
    EXPECT(vstats.dispatch_pkts == 2u && vstats.barrier_pkts == 2u, "dispatch + barrier packets");

    /* Verify exact ceil-div groups for k=1 (1000/64=16, 33/4=9, 1/1=1) and W64 initiator 0x0045. */
    const auto &dw = res.chunks[0].dwords;
    const size_t slot1_off = kNativeIcbComputeSlotPm4Dwords;
    bool found_w64_dispatch = false;
    for (size_t i = slot1_off; i + 4u < slot1_off + kNativeIcbComputeSlotPm4Dwords; ++i) {
        if (dw[i] == gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_DISPATCH_DIRECT, 3u)) {
            EXPECT(dw[i + 1u] == 16u && dw[i + 2u] == 9u && dw[i + 3u] == 1u, "ceil-div groups");
            EXPECT(dw[i + 4u] == GM_NATIVE_DISP_INITIATOR_W64, "W64 initiator without PARTIAL_TG_EN");
            found_w64_dispatch = true;
            break;
        }
    }
    EXPECT(found_w64_dispatch, "found W64 dispatch in slot k=1");

    /* Verify INHERIT_PIPELINE + INHERIT_BUFFERS + USE_INDIRECT_RANGE */
    auto ireq = make_base_compute_req(8u, 0u, static_cast<uint32_t>(psos.size()));
    ireq.flags = NATIVE_ICB_FLAG_INHERIT_PIPELINE | NATIVE_ICB_FLAG_INHERIT_BUFFERS |
                 NATIVE_ICB_FLAG_USE_INDIRECT_RANGE;
    ireq.parent_pso_id = 0u;
    ireq.parent_buffer_count = 3u;
    ireq.indirect_range_va = 0x0000000150000000ull;
    ireq.indirect_range_bytes = 64ull;
    NativeIcbExpandDispatchPlan iplan{};
    EXPECT(native_icb_plan_compute_expand(prof, ireq, iplan) == NativeIcbStatus::Ok, "plan indirect compute");

    NativeIcbIndirectRange ir{1u, 2u};
    const uint64_t parent_bufs[3] = {0x00000001A0000000ull, 0ull, 0x00000001A0020000ull};
    slots[1].flags = NATIVE_ICB_SLOT_FLAG_NONE; /* Pipeline inherited from parent_pso_id */
    slots[2].flags = NATIVE_ICB_SLOT_FLAG_NONE;
    NativeIcbExpandResult ires{};
    EXPECT(native_icb_expand_compute_ref(prof, iplan.params, slots.data(), slots.size(),
                                         psos.data(), psos.size(), &ir, parent_bufs, 3u, ires) ==
               NativeIcbStatus::Ok,
           "expand indirect inherit compute");
    EXPECT(ires.active_cmds == 2u && ires.nop_slots == 6u && ires.rejected_slots == 0u, "indirect range counts");
    EXPECT(native_icb_validate_pm4_chain(ires.chunks, iplan.params.out_ib_budget_bytes,
                                         psos.data(), psos.size(), nullptr) ==
               NativeIcbStatus::Ok,
           "validate indirect compute PM4");

    ++g_pass;
    std::printf("[PASS] test_valid_compute_icb_slots\n");
}

/* 2. Valid render/draw ICB slots (Direct Draw + Indexed Draw U16/U32 + VRS WA + GFX Oracle). */
void test_valid_render_icb_slots() {
    using namespace gm::native;

    gm_native_gpu_profile_t prof = profile_from_emu_sku(RDNA4_SKU_NAVI48_16G_FULL_BAR);
    std::vector<NativeIcbRenderPsoMirror> psos = {
        make_valid_render_pso(false, 1u, 1u),
        make_valid_render_pso(true),
        make_valid_render_pso(false, 1u, 0u, false), /* no fragment function */
    };

    auto req = make_base_draw_req(6u, 6u, static_cast<uint32_t>(psos.size()));
    NativeIcbExpandDispatchPlan plan{};
    EXPECT(native_icb_plan_draw_expand(prof, req, plan) == NativeIcbStatus::Ok, "plan draw");
    EXPECT(plan.bundle_entry_name == "icb_expand_draw" && plan.is_draw, "draw entry name");

    std::vector<NativeIcbDrawSlot> slots(6u);
    /* Slot 0: Direct triangle draw */
    slots[0].kind = static_cast<uint32_t>(NativeIcbDrawKind::Draw);
    slots[0].primitive_type = static_cast<uint32_t>(NativeIcbPrimitiveType::Triangle);
    slots[0].flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
    slots[0].pso_id = 0u;
    slots[0].vertex_or_index_count = 36u;
    slots[0].instance_count = 4u;
    slots[0].first_vertex_or_index = 12u;
    slots[0].base_instance = 2u;
    slots[0].vertex_buffer_vas[0] = 0x0000000290000000ull;
    slots[0].fragment_buffer_vas[1] = 0x0000000290010000ull;

    /* Slot 1: Indexed U16 draw with VRS WA PSO */
    slots[1].kind = static_cast<uint32_t>(NativeIcbDrawKind::DrawIndexed);
    slots[1].primitive_type = static_cast<uint32_t>(NativeIcbPrimitiveType::TriangleStrip);
    slots[1].index_type = static_cast<uint32_t>(NativeIcbIndexType::UInt16);
    slots[1].flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
    slots[1].pso_id = 1u;
    slots[1].vertex_or_index_count = 120u;
    slots[1].instance_count = 1u;
    slots[1].first_vertex_or_index = 6u;
    slots[1].base_vertex = -3;
    slots[1].base_instance = 0u;
    slots[1].max_index_count = 256u;
    slots[1].index_buffer_va = 0x0000000291000002ull; /* 2B aligned valid for U16 */

    /* Slot 2: Indexed U32 draw */
    slots[2].kind = static_cast<uint32_t>(NativeIcbDrawKind::DrawIndexed);
    slots[2].primitive_type = static_cast<uint32_t>(NativeIcbPrimitiveType::LineStrip);
    slots[2].index_type = static_cast<uint32_t>(NativeIcbIndexType::UInt32);
    slots[2].flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
    slots[2].pso_id = 0u;
    slots[2].vertex_or_index_count = 64u;
    slots[2].instance_count = 2u;
    slots[2].first_vertex_or_index = 4u;
    slots[2].index_buffer_va = 0x0000000292000000ull;

    /* Slot 3: Empty; Slot 4: Disabled; Slot 5: Zero instance count */
    slots[4].kind = static_cast<uint32_t>(NativeIcbDrawKind::Draw);
    slots[4].flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET | NATIVE_ICB_SLOT_FLAG_DISABLED;
    slots[4].vertex_or_index_count = 3u;
    slots[4].instance_count = 1u;

    slots[5].kind = static_cast<uint32_t>(NativeIcbDrawKind::Draw);
    slots[5].flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
    slots[5].vertex_or_index_count = 3u;
    slots[5].instance_count = 0u;

    std::vector<uint32_t> stages;
    NativeIcbExpandResult res = expand_draws(prof, plan.params, slots, psos, nullptr, &stages);
    EXPECT(res.status == NativeIcbStatus::Ok, "expand draw valid");
    EXPECT(res.active_cmds == 3u && res.nop_slots == 3u, "draw counts");
    EXPECT(cross_check_draw_chunks_with_gfx_oracle(res.chunks, 1u, 2u, 0u),
           "cross-check draw IB with gm_native_oracle_parse_chunk");

    /* Slot 0: state block, then user data with stage table, bases and inline buffers. */
    const uint32_t *d = res.chunks[0].dwords.data();
    const uint64_t zero = plan.params.zero_page_va;
    const uint64_t table = plan.params.out_stage_table_base_va;
    EXPECT(d[0] == gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_SET_CONTEXT_REG, 1u),
           "no barrier: the prefix is skipped");
    EXPECT(d[3] == gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_SET_SH_REG, 10u), "10 GS user SGPRs");
    const uint32_t *gs = d + 5;
    EXPECT(gs[0] == static_cast<uint32_t>(table) && gs[1] == static_cast<uint32_t>(table >> 32u),
           "VS stage table");
    EXPECT(gs[2] == 0xA0000002u && gs[3] == 0xA0000003u && gs[6] == 0xA0000006u && gs[7] == 0xA0000007u,
           "heap, draw id and ngg state come from the prototype");
    EXPECT(gs[4] == 12u && gs[5] == 2u, "first vertex and base instance");
    EXPECT(gs[8] == 0x90000000u && gs[9] == 0x2u, "inline vertex buffer 0");
    const uint32_t *st = stages.data();
    EXPECT(st[0] == 0x90000000u && st[2] == static_cast<uint32_t>(zero), "VA table");
    EXPECT(st[128] == kNativeIcbBoundBufferLength && st[129] == 0u, "buffer lengths");
    EXPECT(st[100] == 0x11000000u + 100u, "template outside the patched ranges is kept");
    /* Slot 1: indexed, strip restart, base vertex from the command. */
    const uint32_t *d1 = d + kNativeIcbDrawSlotPm4Dwords;
    EXPECT(d1[5 + 4] == static_cast<uint32_t>(-3), "base vertex");

    /* The barrier prefix is copied only for slots that ask for it. */
    slots[0].flags |= NATIVE_ICB_SLOT_FLAG_BARRIER;
    res = expand_draws(prof, plan.params, slots, psos);
    EXPECT(res.barriers_emitted == 1u &&
               res.chunks[0].dwords[0] == gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_EVENT_WRITE, 0u),
           "barrier prefix");

    /* A depth-only pipeline writes no PS user data; inherited buffers keep the prototype. */
    slots[0].flags &= ~NATIVE_ICB_SLOT_FLAG_BARRIER;
    slots[0].pso_id = 2u;
    auto iparams = plan.params;
    iparams.flags |= NATIVE_ICB_FLAG_INHERIT_BUFFERS;
    res = expand_draws(prof, iparams, slots, psos, nullptr, &stages);
    d = res.chunks[0].dwords.data();
    EXPECT(d[5 + 8] == 0xA0000008u && d[5 + 9] == 0xA0000009u, "inherited inline VA");
    EXPECT(d[15] == gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_SET_UCONFIG_REG_INDEX, 1u),
           "primitive type follows GS user data when there is no PS");
    EXPECT(stages[0] == 0x11000000u, "inherited stage table is the template");

    /* Invalid entries, ids and states expand to NOPs. */
    slots[0].pso_id = 3u;
    EXPECT(expand_draws(prof, plan.params, slots, psos).active_cmds == 2u, "out-of-range id");
    slots[0].pso_id = 0u;
    psos[0].state_dw = kNativeIcbMaxStateDwords + 1u;
    EXPECT(expand_draws(prof, plan.params, slots, psos).active_cmds == 1u, "oversized state block");

    ++g_pass;
    std::printf("[PASS] test_valid_render_icb_slots\n");
}

/* 3. Empty/disabled slots emit strictly clean PM4 NOPs. */
void test_empty_and_disabled_slots_clean_nops() {
    using namespace gm::native;

    gm_native_gpu_profile_t prof = profile_from_emu_sku(RDNA4_SKU_NAVI44_SMALL_BAR);
    auto cpso = make_valid_compute_pso(0x0000000180000000ull);
    const std::vector<NativeIcbRenderPsoMirror> rpsos = {make_valid_render_pso()};

    auto creq = make_base_compute_req(4u, 4u, 1u);
    NativeIcbExpandDispatchPlan cplan{};
    EXPECT(native_icb_plan_compute_expand(prof, creq, cplan) == NativeIcbStatus::Ok, "plan empty compute");
    std::vector<NativeIcbComputeSlot> cslots(4u);
    cslots[1].kind = static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatch);
    cslots[1].flags = NATIVE_ICB_SLOT_FLAG_DISABLED | NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
    cslots[1].grid_size[0] = 8u; cslots[1].grid_size[1] = 1u; cslots[1].grid_size[2] = 1u;
    cslots[1].threadgroup_size[0] = 64u; cslots[1].threadgroup_size[1] = 1u; cslots[1].threadgroup_size[2] = 1u;

    NativeIcbExpandResult cres{};
    EXPECT(native_icb_expand_compute_ref(prof, cplan.params, cslots.data(), cslots.size(),
                                         &cpso, 1u, nullptr, nullptr, 0u, cres) == NativeIcbStatus::Ok,
           "expand all-empty compute");
    EXPECT(cres.active_cmds == 0u && cres.nop_slots == 4u && cres.rejected_slots == 0u, "all compute NOPs");
    NativeIcbPm4ValidationStats cstats{};
    EXPECT(native_icb_validate_pm4_chain(cres.chunks, cplan.params.out_ib_budget_bytes,
                                         &cpso, 1u, &cstats) == NativeIcbStatus::Ok,
           "validate empty compute PM4");
    EXPECT(cstats.dispatch_pkts == 0u && cstats.set_sh_pkts == 0u && cstats.nop_pkts == 4u,
           "strictly 4 multi-dw compute NOPs");

    auto dreq = make_base_draw_req(4u, 4u, 1u);
    NativeIcbExpandDispatchPlan dplan{};
    EXPECT(native_icb_plan_draw_expand(prof, dreq, dplan) == NativeIcbStatus::Ok, "plan empty draw");
    std::vector<NativeIcbDrawSlot> dslots(4u);
    dslots[2].kind = static_cast<uint32_t>(NativeIcbDrawKind::Draw);
    dslots[2].flags = NATIVE_ICB_SLOT_FLAG_DISABLED | NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
    dslots[2].vertex_or_index_count = 3u;
    dslots[2].instance_count = 1u;

    const NativeIcbExpandResult dres = expand_draws(prof, dplan.params, dslots, rpsos);
    EXPECT(dres.status == NativeIcbStatus::Ok, "expand all-empty draw");
    EXPECT(dres.active_cmds == 0u && dres.nop_slots == 4u, "all draw NOPs");
    EXPECT(cross_check_draw_chunks_with_gfx_oracle(dres.chunks, 0u, 0u, 0u), "oracle empty draw");

    /* Direct length == 0 produces clean is_noop plan and 0-chunk ref output. */
    auto zreq = make_base_compute_req(4u, 0u, 1u);
    NativeIcbExpandDispatchPlan zplan{};
    EXPECT(native_icb_plan_compute_expand(prof, zreq, zplan) == NativeIcbStatus::Ok, "plan zero length");
    EXPECT(zplan.is_noop && zplan.output_slot_count == 0u && zplan.groups[0] == 0u, "zero length noop");
    NativeIcbExpandResult zres{};
    EXPECT(native_icb_expand_compute_ref(prof, zplan.params, cslots.data(), cslots.size(),
                                         &cpso, 1u, nullptr, nullptr, 0u, zres) == NativeIcbStatus::Ok,
           "expand zero length");
    EXPECT(zres.chunks.empty() && zres.active_cmds == 0u, "zero chunks on zero length");

    ++g_pass;
    std::printf("[PASS] test_empty_and_disabled_slots_clean_nops\n");
}

/* 4. Fail-closed checks: OOB PSO IDs, misaligned/non-canonical VAs, overlaps, and budget caps. */
void test_fail_closed_security_boundaries() {
    using namespace gm::native;

    gm_native_gpu_profile_t prof = profile_from_emu_sku(RDNA4_SKU_NAVI44_FULL_BAR);
    auto cpso = make_valid_compute_pso(0x0000000180000000ull, 32u, (1u << 0u), 6u);
    const std::vector<NativeIcbRenderPsoMirror> rpsos = {make_valid_render_pso()};

    /* A. Host PSO mirror validation failures */
    auto bad_cpso = cpso;
    bad_cpso.code_va = 0x0000000180000080ull; /* Not 256B aligned */
    EXPECT(native_icb_validate_compute_pso_mirror(prof, bad_cpso) == NativeIcbStatus::MisalignedAddress,
           "reject unaligned compute code_va");
    bad_cpso = cpso;
    bad_cpso.code_va = 0x0001800000000000ull; /* Non-canonical 48-bit */
    EXPECT(native_icb_validate_compute_pso_mirror(prof, bad_cpso) == NativeIcbStatus::NonCanonicalAddress,
           "reject non-canonical compute code_va");
    bad_cpso = cpso;
    bad_cpso.elf_e_flags = 0x3Fu; /* Non-GFX12 mach */
    EXPECT(native_icb_validate_compute_pso_mirror(prof, bad_cpso) == NativeIcbStatus::InvalidPsoMirror,
           "reject non-GFX12 elf mach");

    /* B. Planner fail-closed checks */
    NativeIcbExpandDispatchPlan plan{};
    auto req = make_base_compute_req(16u, 16u, 2u);

    auto r_bad_align = req;
    r_bad_align.out_ib_base_va += 4u; /* Not 256B aligned */
    EXPECT(native_icb_plan_compute_expand(prof, r_bad_align, plan) == NativeIcbStatus::MisalignedAddress,
           "reject misaligned out_ib_base_va");

    auto r_noncanon = req;
    r_noncanon.icb_slots_va = 0x0002000000000000ull;
    EXPECT(native_icb_plan_compute_expand(prof, r_noncanon, plan) == NativeIcbStatus::NonCanonicalAddress,
           "reject non-canonical icb_slots_va");

    auto r_overlap = req;
    r_overlap.out_ib_base_va = req.icb_slots_va;
    EXPECT(native_icb_plan_compute_expand(prof, r_overlap, plan) == NativeIcbStatus::BufferOverlap,
           "reject out_ib overlapping icb_slots");

    auto r_budget = req;
    r_budget.out_ib_budget_bytes = 256ull; /* Too small for 16 * 56 * 4 = 3584 bytes */
    EXPECT(native_icb_plan_compute_expand(prof, r_budget, plan) == NativeIcbStatus::BudgetExceeded,
           "reject tiny IB budget");

    auto r_max_cmd = req;
    r_max_cmd.max_commands = kNativeIcbMaxCommands + 1u;
    EXPECT(native_icb_plan_compute_expand(prof, r_max_cmd, plan) == NativeIcbStatus::RangeOutOfBounds,
           "reject max_commands > hard cap");

    auto r_parent_pso = req;
    r_parent_pso.flags = NATIVE_ICB_FLAG_INHERIT_PIPELINE;
    r_parent_pso.parent_pso_id = 2u; /* Out of bounds for pso_table_count=2 */
    EXPECT(native_icb_plan_compute_expand(prof, r_parent_pso, plan) == NativeIcbStatus::PsoIdOutOfBounds,
           "reject parent_pso_id >= pso_table_count");

    auto r_mixed = req;
    r_mixed.allowed_cmd_mask = NATIVE_ICB_CMD_BIT_DRAW | NATIVE_ICB_CMD_BIT_CONCURRENT_DISPATCH;
    EXPECT(native_icb_plan_compute_expand(prof, r_mixed, plan) == NativeIcbStatus::InvalidArg,
           "reject mixed render+compute mask");

    auto r_chain_ovf = make_base_compute_req(1000u, 1000u, 1u);
    r_chain_ovf.max_commands_per_ib = 1u; /* 1000 > kNativeIcbMaxIbChunks (64) */
    EXPECT(native_icb_plan_compute_expand(prof, r_chain_ovf, plan) == NativeIcbStatus::IbChainOverflow,
           "reject chunk count > kNativeIcbMaxIbChunks");

    /* C. Untrusted GPU slots: OOB PSO ID + misaligned buffer VA + misaligned index VA */
    EXPECT(native_icb_plan_compute_expand(prof, req, plan) == NativeIcbStatus::Ok, "valid compute plan");
    std::vector<NativeIcbComputeSlot> cslots(16u);
    /* Slot 0: OOB PSO ID */
    cslots[0].kind = static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatch);
    cslots[0].flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
    cslots[0].pso_id = 999u;
    cslots[0].grid_size[0] = 4u; cslots[0].grid_size[1] = 1u; cslots[0].grid_size[2] = 1u;
    cslots[0].threadgroup_size[0] = 32u; cslots[0].threadgroup_size[1] = 1u; cslots[0].threadgroup_size[2] = 1u;

    /* Slot 1: Misaligned kernel buffer VA */
    cslots[1] = cslots[0];
    cslots[1].pso_id = 0u;
    cslots[1].kernel_buffer_vas[0] = 0x0000000190000001ull;

    /* Slot 2: Excess threadgroup size > 1024 */
    cslots[2] = cslots[0];
    cslots[2].pso_id = 0u;
    cslots[2].threadgroup_size[0] = 1025u;

    /* Slot 3: Valid slot */
    cslots[3] = cslots[0];
    cslots[3].pso_id = 0u;
    cslots[3].kernel_buffer_vas[0] = 0x0000000190000000ull;

    NativeIcbComputePsoMirror cpsos[2] = {cpso, cpso};
    NativeIcbExpandResult cres{};
    EXPECT(native_icb_expand_compute_ref(prof, plan.params, cslots.data(), cslots.size(),
                                         cpsos, 2u, nullptr, nullptr, 0u, cres) == NativeIcbStatus::Ok,
           "GPU-mode fail-closed substitutes NOPs");
    EXPECT(cres.active_cmds == 1u && cres.rejected_slots == 3u &&
               cres.oob_pso_slots == 1u && cres.invalid_va_slots == 1u &&
               cres.invalid_field_slots == 1u,
           "exact fail-closed rejection telemetry");
    EXPECT(native_icb_validate_pm4_chain(cres.chunks, plan.params.out_ib_budget_bytes,
                                         cpsos, 2u, nullptr) == NativeIcbStatus::Ok,
           "PM4 remains 100% valid after NOP substitution");

    /* Strict mode returns PsoIdOutOfBounds while still producing a valid NOP-filled IB. */
    auto strict_params = plan.params;
    strict_params.flags |= NATIVE_ICB_FLAG_STRICT_FAIL_CLOSED;
    NativeIcbExpandResult strict_res{};
    EXPECT(native_icb_expand_compute_ref(prof, strict_params, cslots.data(), cslots.size(),
                                         cpsos, 2u, nullptr, nullptr, 0u, strict_res) ==
               NativeIcbStatus::PsoIdOutOfBounds,
           "strict fail-closed returns PsoIdOutOfBounds");
    EXPECT(native_icb_validate_pm4_chain(strict_res.chunks, strict_params.out_ib_budget_bytes,
                                         cpsos, 2u, nullptr) == NativeIcbStatus::Ok,
           "strict error IB still contains valid NOP PM4");

    /* Draw slot with misaligned U32 index buffer VA (2B aligned instead of 4B) fails closed. */
    auto dreq = make_base_draw_req(4u, 4u, 1u);
    NativeIcbExpandDispatchPlan dplan{};
    EXPECT(native_icb_plan_draw_expand(prof, dreq, dplan) == NativeIcbStatus::Ok, "plan draw");
    std::vector<NativeIcbDrawSlot> dslots(4u);
    dslots[0].kind = static_cast<uint32_t>(NativeIcbDrawKind::DrawIndexed);
    dslots[0].primitive_type = static_cast<uint32_t>(NativeIcbPrimitiveType::Triangle);
    dslots[0].index_type = static_cast<uint32_t>(NativeIcbIndexType::UInt32);
    dslots[0].flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
    dslots[0].pso_id = 0u;
    dslots[0].vertex_or_index_count = 12u;
    dslots[0].instance_count = 1u;
    dslots[0].index_buffer_va = 0x0000000290000002ull; /* Misaligned for U32! */

    const NativeIcbExpandResult dres = expand_draws(prof, dplan.params, dslots, rpsos);
    EXPECT(dres.status == NativeIcbStatus::Ok && dres.active_cmds == 0u, "misaligned index VA is a NOP");
    EXPECT(cross_check_draw_chunks_with_gfx_oracle(dres.chunks, 0u, 0u, 0u), "oracle draw NOPs");

    ++g_pass;
    std::printf("[PASS] test_fail_closed_security_boundaries\n");
}

/* 5. IB-chain splitting when command count exceeds per-IB limit (Compute + Render). */
void test_ib_chain_splitting() {
    using namespace gm::native;

    gm_native_gpu_profile_t prof = profile_from_emu_sku(RDNA4_SKU_NAVI48_32G_FULL_BAR);
    auto cpso = make_valid_compute_pso(0x0000000180000000ull);
    const std::vector<NativeIcbRenderPsoMirror> rpsos = {make_valid_render_pso()};

    /* Compute: 700 commands / 128 per IB => 6 chunks, 5 INDIRECT_BUFFER chain hops */
    const uint32_t kCompCmds = 700u;
    auto creq = make_base_compute_req(kCompCmds, kCompCmds, 1u);
    creq.max_commands_per_ib = 128u;
    NativeIcbExpandDispatchPlan cplan{};
    EXPECT(native_icb_plan_compute_expand(prof, creq, cplan) == NativeIcbStatus::Ok, "plan compute chain");
    EXPECT(cplan.ib_chunk_count == 6u && cplan.commands_per_ib == 128u, "compute 6 chunks");

    std::vector<NativeIcbComputeSlot> cslots(kCompCmds);
    for (uint32_t i = 0u; i < kCompCmds; ++i) {
        cslots[i].kind = static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatch);
        cslots[i].flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
        cslots[i].pso_id = 0u;
        cslots[i].grid_size[0] = (i % 16u) + 1u;
        cslots[i].grid_size[1] = 1u;
        cslots[i].grid_size[2] = 1u;
        cslots[i].threadgroup_size[0] = 64u;
        cslots[i].threadgroup_size[1] = 1u;
        cslots[i].threadgroup_size[2] = 1u;
    }

    NativeIcbExpandResult cres{};
    EXPECT(native_icb_expand_compute_ref(prof, cplan.params, cslots.data(), cslots.size(),
                                         &cpso, 1u, nullptr, nullptr, 0u, cres) == NativeIcbStatus::Ok,
           "expand compute chain");
    EXPECT(cres.chunks.size() == 6u && cres.chain_hops == 5u && cres.active_cmds == kCompCmds,
           "compute chain stats");
    NativeIcbPm4ValidationStats cstats{};
    EXPECT(native_icb_validate_pm4_chain(cres.chunks, cplan.params.out_ib_budget_bytes,
                                         &cpso, 1u, &cstats) == NativeIcbStatus::Ok,
           "validate compute chain PM4");
    EXPECT(cstats.chunks_validated == 6u && cstats.chain_pkts == 5u && cstats.dispatch_pkts == kCompCmds,
           "compute chain validator stats");
    /* GFX-class INDIRECT_BUFFER (bit1=0) is the correct compute IB chain tail. */
    const uint32_t gfx_ib_hdr = gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_INDIRECT_BUFFER, 2u);
    EXPECT(gfx_ib_hdr == 0xC0023F00u, "gfx-class INDIRECT_BUFFER header");
    for (size_t c = 0u; c + 1u < cres.chunks.size(); ++c) {
        const auto &cdw = cres.chunks[c].dwords;
        EXPECT(cdw.size() >= 4u && cdw[cdw.size() - 4u] == gfx_ib_hdr,
               "compute chain tail uses gfx-class INDIRECT_BUFFER");
    }

    /* Draw: 600 commands / 100 per IB => 6 chunks, 5 INDIRECT_BUFFER chain hops */
    const uint32_t kDrawCmds = 600u;
    auto dreq = make_base_draw_req(kDrawCmds, kDrawCmds, 1u);
    dreq.max_commands_per_ib = 100u;
    NativeIcbExpandDispatchPlan dplan{};
    EXPECT(native_icb_plan_draw_expand(prof, dreq, dplan) == NativeIcbStatus::Ok, "plan draw chain");
    EXPECT(dplan.ib_chunk_count == 6u && dplan.commands_per_ib == 100u, "draw 6 chunks");

    std::vector<NativeIcbDrawSlot> dslots(kDrawCmds);
    for (uint32_t i = 0u; i < kDrawCmds; ++i) {
        dslots[i].kind = static_cast<uint32_t>(NativeIcbDrawKind::Draw);
        dslots[i].primitive_type = static_cast<uint32_t>(NativeIcbPrimitiveType::Triangle);
        dslots[i].flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
        dslots[i].pso_id = 0u;
        dslots[i].vertex_or_index_count = 3u * ((i % 8u) + 1u);
        dslots[i].instance_count = 1u;
    }

    const NativeIcbExpandResult dres = expand_draws(prof, dplan.params, dslots, rpsos);
    EXPECT(dres.status == NativeIcbStatus::Ok, "expand draw chain");
    EXPECT(dres.chunks.size() == 6u && dres.chain_hops == 5u && dres.active_cmds == kDrawCmds,
           "draw chain stats");
    EXPECT(cross_check_draw_chunks_with_gfx_oracle(dres.chunks, kDrawCmds, 0u, 5u),
           "cross-check 6-chunk draw IB chain with GFX oracle");

    ++g_pass;
    std::printf("[PASS] test_ib_chain_splitting\n");
}

/* 6b. Ref expander COMPUTE_PGM_RSRC2 LDS_SIZE parity with GPU expander (tgmem blocks). */
void test_compute_ref_expander_lds_size_parity() {
    using namespace gm::native;

    gm_native_gpu_profile_t prof = profile_from_emu_sku(RDNA4_SKU_NAVI44_FULL_BAR);
    struct Case {
        uint32_t in_rsrc2;
        uint32_t tg_bytes;
        uint32_t expect_rsrc2;
        uint32_t max_lds;
    };
    const Case cases[] = {
        {0x0000008Cu, 0u, 0x0000008Cu, 32768u},
        {0x0000008Cu, 128u, (1u << 15) | 0x0000008Cu, 32768u},
        {(3u << 15) | 0x0000008Cu, 1024u, (5u << 15) | 0x0000008Cu, 32768u},
        {(1u << 15) | 0x0000008Cu, 65024u, (128u << 15) | 0x0000008Cu, 65024u},
    };
    for (const auto &c : cases) {
        std::vector<NativeIcbComputePsoMirror> psos(1u);
        psos[0] = make_valid_compute_pso(0x0000000180000000ull, 64u, 0u, 4u);
        psos[0].rsrc2 = c.in_rsrc2;
        psos[0].max_lds_bytes = c.max_lds;
        auto req = make_base_compute_req(1u, 1u, 1u);
        NativeIcbExpandDispatchPlan plan{};
        EXPECT(native_icb_plan_compute_expand(prof, req, plan) == NativeIcbStatus::Ok,
               "plan LDS parity");
        std::vector<NativeIcbComputeSlot> slots(1u);
        slots[0].kind = static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatch);
        slots[0].flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
        slots[0].pso_id = 0u;
        slots[0].grid_size[0] = 2u; slots[0].grid_size[1] = 1u; slots[0].grid_size[2] = 1u;
        slots[0].threadgroup_size[0] = 32u; slots[0].threadgroup_size[1] = 1u;
        slots[0].threadgroup_size[2] = 1u;
        slots[0].total_tg_mem_bytes = c.tg_bytes;
        NativeIcbExpandResult res{};
        EXPECT(native_icb_expand_compute_ref(prof, plan.params, slots.data(), slots.size(),
                                             psos.data(), psos.size(), nullptr, nullptr, 0u, res) ==
                   NativeIcbStatus::Ok,
               "expand LDS parity");
        EXPECT(native_icb_validate_pm4_chain(res.chunks, plan.params.out_ib_budget_bytes,
                                             psos.data(), psos.size(), nullptr) ==
                   NativeIcbStatus::Ok,
               "validate LDS parity PM4");
        const uint32_t rsrc1_hdr = gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_SET_SH_REG, 2u);
        const uint32_t rsrc1_off = gm_native_gfx12_sh_reg_off(GM_NATIVE_R_00B848_COMPUTE_PGM_RSRC1);
        bool found = false;
        for (const auto &chunk : res.chunks) {
            const auto &dw = chunk.dwords;
            for (size_t i = 0u; i + 3u < dw.size(); ++i) {
                if (dw[i] == rsrc1_hdr && dw[i + 1u] == rsrc1_off) {
                    EXPECT(dw[i + 2u] == psos[0].rsrc1, "rsrc1 preserved");
                    EXPECT(dw[i + 3u] == c.expect_rsrc2, "rsrc2 LDS_SIZE patched from tgmem");
                    found = true;
                    break;
                }
            }
            if (found)
                break;
        }
        EXPECT(found, "found COMPUTE_PGM_RSRC1/2 packet");
    }
    /* Static LDS blocks >128 and static+dynamic budget overflow fail closed. */
    auto bad_pso = make_valid_compute_pso(0x0000000180000000ull, 64u, 0u, 4u);
    bad_pso.rsrc2 = (511u << 15) | 0x0000008Cu;
    EXPECT(native_icb_validate_compute_pso_mirror(prof, bad_pso) ==
               NativeIcbStatus::InvalidPsoMirror,
           "511-block static LDS mirror rejected");
    bad_pso = make_valid_compute_pso(0x0000000180000000ull, 64u, 0u, 4u);
    bad_pso.rsrc2 = (1u << 15) | 0x0000008Cu;
    bad_pso.max_lds_bytes = 65536u;
    EXPECT(native_icb_validate_compute_pso_mirror(prof, bad_pso) ==
               NativeIcbStatus::InvalidPsoMirror,
           "static+max dynamic LDS mirror over 64KiB rejected");

    ++g_pass;
    std::printf("[PASS] test_compute_ref_expander_lds_size_parity\n");
}

/* 6. All 6 RDNA 4 SKUs from tools/emu/rdna4/ + harvested CU geometries + GMNIRB1 bundle check. */
void test_all_six_rdna4_skus_and_gmnirb1_entries() {
    using namespace gm::native;

    EXPECT(RDNA4_SKU_COUNT == 6, "emulator exposes 6 RDNA 4 SKUs");

    /* Build a Class A GMNIRB1 bundle containing icb_expand_compute + icb_expand_draw */
    const uint64_t kAbi = gmnirb1_compute_wire_abi_hash("mesa-gfx12-icb");
    Gmnirb1Builder builder(kAbi, "mesa-gfx12-icb");
    Gmnirb1EntryInput ce{};
    ce.name = kNativeIcbBundleEntryCompute;
    ce.kind = Gmnirb1ShaderKind::ClassA_Mtl4;
    ce.variant_key = 1u;
    ce.workgroup_size[0] = kNativeIcbExpandWorkgroupX;
    ce.workgroup_size[1] = 1u;
    ce.workgroup_size[2] = 1u;
    ce.num_ssbos = 4u;
    ce.nir_bytes = {0x4E, 0x49, 0x52, 0x01, 0x11, 0x22, 0x33, 0x44};
    EXPECT(builder.add_entry(ce) == Gmnirb1Status::Ok, "add icb_expand_compute");

    Gmnirb1EntryInput de = ce;
    de.name = kNativeIcbBundleEntryDraw;
    de.variant_key = 2u;
    de.nir_bytes = {0x4E, 0x49, 0x52, 0x01, 0x55, 0x66, 0x77, 0x88};
    EXPECT(builder.add_entry(de) == Gmnirb1Status::Ok, "add icb_expand_draw");

    std::vector<uint8_t> bundle_bytes;
    EXPECT(builder.finalize(bundle_bytes) == Gmnirb1Status::Ok, "finalize GMNIRB1");
    EXPECT(!gmnirb1_contains_spirv_magic(bundle_bytes.data(), bundle_bytes.size()), "zero SPIR-V in bundle");

    Gmnirb1Bundle bundle;
    EXPECT(bundle.load_from_bytes(bundle_bytes, kAbi) == Gmnirb1Status::Ok, "load GMNIRB1");

    auto cpso = make_valid_compute_pso(0x0000000180000000ull, 32u, 0u, 4u);
    const std::vector<NativeIcbRenderPsoMirror> rpsos = {make_valid_render_pso()};

    for (int i = 0; i < RDNA4_SKU_COUNT; ++i) {
        const auto sku_id = static_cast<rdna4_sku_id_t>(i);
        const rdna4_sku_profile_t *sku = rdna4_get_sku_profile(sku_id);
        EXPECT(sku != nullptr, "sku profile non-null");
        gm_native_gpu_profile_t prof = profile_from_emu_sku(sku_id);
        EXPECT(native_icb_validate_gpu_profile(prof), sku->name);

        /* Test ELF mach acceptance for both GFX1200 (Navi 44) and GFX1201 (Navi 48) */
        cpso.elf_e_flags = sku->is_navi48 ? GM_NATIVE_EF_AMDGPU_MACH_GFX1201
                                          : GM_NATIVE_EF_AMDGPU_MACH_GFX1200;

        auto creq = make_base_compute_req(32u, 16u, 1u);
        creq.max_commands_per_ib = 8u;
        NativeIcbExpandDispatchPlan cplan{};
        EXPECT(native_icb_plan_compute_expand(prof, creq, cplan) == NativeIcbStatus::Ok, sku->name);
        EXPECT(native_icb_verify_bundle_entry(bundle, cplan) == NativeIcbStatus::Ok, "verify compute bundle entry");
        EXPECT(cplan.params.gc_version == prof.gc_version &&
                   cplan.params.num_se == sku->num_se &&
                   cplan.params.num_cu == sku->num_cu_total,
               "SKU geometry captured in params");

        std::vector<NativeIcbComputeSlot> cslots(32u);
        for (uint32_t k = 0u; k < 16u; ++k) {
            cslots[k].kind = static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatch);
            cslots[k].flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
            cslots[k].pso_id = 0u;
            cslots[k].grid_size[0] = 4u; cslots[k].grid_size[1] = 1u; cslots[k].grid_size[2] = 1u;
            cslots[k].threadgroup_size[0] = 32u; cslots[k].threadgroup_size[1] = 1u; cslots[k].threadgroup_size[2] = 1u;
        }
        NativeIcbExpandResult cres{};
        EXPECT(native_icb_expand_compute_ref(prof, cplan.params, cslots.data(), cslots.size(),
                                             &cpso, 1u, nullptr, nullptr, 0u, cres) == NativeIcbStatus::Ok,
               "expand compute across SKU");
        EXPECT(cres.chunks.size() == 2u && cres.active_cmds == 16u, "2 chunks on SKU");
        EXPECT(native_icb_validate_pm4_chain(cres.chunks, cplan.params.out_ib_budget_bytes,
                                             &cpso, 1u, nullptr) == NativeIcbStatus::Ok,
               "validate compute PM4 across SKU");

        auto dreq = make_base_draw_req(24u, 12u, 1u);
        dreq.max_commands_per_ib = 6u;
        NativeIcbExpandDispatchPlan dplan{};
        EXPECT(native_icb_plan_draw_expand(prof, dreq, dplan) == NativeIcbStatus::Ok, sku->name);
        EXPECT(native_icb_verify_bundle_entry(bundle, dplan) == NativeIcbStatus::Ok, "verify draw bundle entry");

        std::vector<NativeIcbDrawSlot> dslots(24u);
        for (uint32_t k = 0u; k < 12u; ++k) {
            dslots[k].kind = static_cast<uint32_t>(NativeIcbDrawKind::Draw);
            dslots[k].primitive_type = static_cast<uint32_t>(NativeIcbPrimitiveType::Triangle);
            dslots[k].flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
            dslots[k].pso_id = 0u;
            dslots[k].vertex_or_index_count = 3u;
            dslots[k].instance_count = 1u;
        }
        const NativeIcbExpandResult dres = expand_draws(prof, dplan.params, dslots, rpsos);
        EXPECT(dres.status == NativeIcbStatus::Ok, "expand draw across SKU");
        EXPECT(dres.chunks.size() == 2u && dres.active_cmds == 12u, "2 draw chunks on SKU");
        EXPECT(cross_check_draw_chunks_with_gfx_oracle(dres.chunks, 12u, 0u, 1u),
               "oracle check across SKU");
    }

    /* Verify dynamic COMPUTE_RESOURCE_LIMITS FORCE_SIMD_DIST on harvested 28-CU Navi 44 (14 CU/SE % 4 != 0). */
    gm_native_gpu_profile_t prof_28cu = {};
    EXPECT(gm_native_gpu_profile_from_geometry(&prof_28cu, GM_NATIVE_GC_12_0_0_NAVI44, 2u, 28u), "28 CU prof");
    const uint32_t lim_28cu = gm_native_derive_compute_resource_limits(&prof_28cu, 1u, 0u);
    EXPECT((lim_28cu & (1u << 23u)) != 0u, "28-CU Navi 44 sets FORCE_SIMD_DIST for 1-wave WG");

    ++g_pass;
    std::printf("[PASS] test_all_six_rdna4_skus_and_gmnirb1_entries\n");
}

/* 6c. Host tgmem aggregate validation fails closed (no silent min clamp). */
void test_tgmem_set_validation() {
    using namespace gm::native;
    uint32_t lens[12] = {};
    uint32_t total = 0u;
    EXPECT(gm_native_validate_tgmem_set(lens, 0u, 128u, &total) && total == 128u,
           "single tgmem slot accepted");
    lens[0] = 128u;
    EXPECT(gm_native_validate_tgmem_set(lens, 1u, 256u, &total) && total == 384u,
           "aggregate sums multiple slots");
    EXPECT(gm_native_validate_tgmem_set(lens, 0u, 32768u, &total) && total == 32768u,
           "replace slot recomputes aggregate");
    lens[0] = 32768u;
    EXPECT(gm_native_validate_tgmem_set(lens, 1u, 32768u, &total) && total == 65536u,
           "exact LDS ceiling accepted");
    lens[0] = 65536u;
    EXPECT(!gm_native_validate_tgmem_set(lens, 1u, 16u, &total),
           "aggregate over 64KiB rejected");
    EXPECT(!gm_native_validate_tgmem_set(lens, 12u, 16u, &total),
           "index >= 12 rejected");
    EXPECT(!gm_native_validate_tgmem_set(lens, 0u, 12u, &total),
           "misaligned length rejected");
    EXPECT(!gm_native_validate_tgmem_set(lens, 0u, 65552u, &total),
           "oversize length rejected");
    lens[0] = 128u;
    EXPECT(gm_native_validate_tgmem_set(lens, 0u, 0u, &total) && total == 0u,
           "zero clear accepted");
    uint32_t zero[12] = {};
    EXPECT(gm_native_lds_budget_fits(65536ull, 0ull), "128 static blocks accepted");
    EXPECT(!gm_native_lds_budget_fits(65536ull, 16ull), "128+1 blocks rejected");
    EXPECT(!gm_native_lds_budget_fits(513ull, 64513ull),
           "block-rounded 129-block sum rejected despite <=64KiB bytes");
    EXPECT(gm_native_validate_tgmem_set_static(zero, 0u, 64512u, 513ull, &total) &&
               total == 64512u,
           "block-rounded 128-block sum accepted");
    EXPECT(!gm_native_validate_tgmem_set_static(zero, 0u, 64513u, 513ull, &total),
           "static+dynamic 129-block sum rejected");
    ++g_pass;
    std::printf("[PASS] test_tgmem_set_validation\n");
}

/* 7. Deterministic 10,000-iteration adversarial random fuzz test (5,000 compute + 5,000 draw). */
void test_deterministic_10000_iteration_fuzz() {
    using namespace gm::native;

    constexpr uint32_t kTotalIters = 10000u;
    SplitMix64 rng(0x52444E4134494342ull);

    uint64_t total_active_comp = 0ull;
    uint64_t total_active_draw = 0ull;
    uint64_t total_nops = 0ull;
    uint64_t total_rejected = 0ull;
    uint64_t total_oob_pso = 0ull;
    uint64_t total_invalid_va = 0ull;
    uint64_t total_invalid_fields = 0ull;
    uint64_t total_barriers = 0ull;
    uint64_t total_chain_hops = 0ull;

    for (uint32_t iter = 0u; iter < kTotalIters; ++iter) {
        const bool is_draw = (iter & 1u) != 0u;
        const auto sku_id = static_cast<rdna4_sku_id_t>(rng.range(0u, RDNA4_SKU_COUNT - 1u));
        const gm_native_gpu_profile_t prof = profile_from_emu_sku(sku_id);

        const uint32_t max_cmds = rng.range(8u, 48u);
        const uint32_t cmds_per_ib = rng.range(1u, 16u);
        const uint32_t pso_cnt = rng.range(1u, 6u);
        const bool use_indirect = (rng.next_u32() & 1u) != 0u;
        const bool inherit_pipe = (rng.next_u32() % 5u) == 0u;
        const bool inherit_bufs = (rng.next_u32() % 4u) == 0u;

        uint32_t flags = NATIVE_ICB_FLAG_NONE;
        if (use_indirect) flags |= NATIVE_ICB_FLAG_USE_INDIRECT_RANGE;
        if (inherit_pipe) flags |= NATIVE_ICB_FLAG_INHERIT_PIPELINE;
        if (inherit_bufs) flags |= NATIVE_ICB_FLAG_INHERIT_BUFFERS;

        const uint32_t dir_loc = use_indirect ? 0u : rng.range(0u, max_cmds / 2u);
        const uint32_t dir_len = use_indirect ? 0u : rng.range(0u, max_cmds - dir_loc);

        NativeIcbIndirectRange ind_range{};
        if (use_indirect) {
            /* Mix normal, empty, and overflow-attempt indirect ranges */
            const uint32_t rmode = rng.next_u32() % 6u;
            if (rmode == 0u) {
                ind_range.location = 0xFFFFFFF0u;
                ind_range.length = 0xFFFFFFFFu;
            } else if (rmode == 1u) {
                ind_range.location = max_cmds + rng.range(0u, 10u);
                ind_range.length = rng.range(0u, 32u);
            } else {
                ind_range.location = rng.range(0u, max_cmds);
                ind_range.length = rng.range(0u, max_cmds + 8u);
            }
        }

        auto make_fuzz_va = [&](uint64_t align_mask) -> uint64_t {
            const uint32_t kind = rng.next_u32() % 20u;
            if (kind == 0u || kind == 1u) return 0ull; /* unbound */
            if (kind == 2u) return (0x0000000300000000ull + (rng.next_u32() & 0xFFFFFu)) | 1ull; /* misaligned */
            if (kind == 3u) return 0x0001800000000000ull; /* non-canonical */
            uint64_t base = (kind == 4u || kind == 5u) ? 0xFFFF900000000000ull : 0x0000000300000000ull;
            return (base + (static_cast<uint64_t>(rng.next_u32() & 0x0FFFFFFFu))) & ~align_mask;
        };

        if (!is_draw) {
            std::vector<NativeIcbComputePsoMirror> psos(pso_cnt);
            for (uint32_t p = 0u; p < pso_cnt; ++p) {
                const uint32_t wsize = (rng.next_u32() & 1u) ? 32u : 64u;
                const uint32_t in_mask = (rng.next_u32() % 3u == 0u) ? ((1u << 0u) | (1u << 3u)) : 0u;
                const uint32_t nsgpr = in_mask ? 8u : 4u;
                const uint64_t cva = ((p == 0u || (rng.next_u32() % 6u) != 0u)
                                          ? (0x0000000180000000ull + static_cast<uint64_t>(p) * 0x10000ull)
                                          : (0x0000000180000000ull + 0x40ull)); /* Occasionally invalid mirror */
                psos[p] = make_valid_compute_pso(cva, wsize, in_mask, nsgpr);
                if (p > 0u && (rng.next_u32() % 8u) == 0u)
                    psos[p].flags = 0u; /* Mark mirror entry invalid */
            }

            auto req = make_base_compute_req(max_cmds, dir_len, pso_cnt);
            req.flags = flags;
            req.direct_location = dir_loc;
            req.max_commands_per_ib = cmds_per_ib;
            req.parent_pso_id = 0u;
            req.indirect_range_va = 0x0000000150000000ull;
            req.indirect_range_bytes = 64ull;
            req.parent_buffer_count = 4u;

            NativeIcbExpandDispatchPlan plan{};
            const NativeIcbStatus pst = native_icb_plan_compute_expand(prof, req, plan);
            EXPECT(pst == NativeIcbStatus::Ok, "fuzz compute plan");
            EXPECT(!gmnirb1_contains_spirv_magic(reinterpret_cast<const uint8_t *>(&plan.params),
                                                 sizeof(plan.params)),
                   "fuzz compute params zero SPIR-V");

            std::vector<NativeIcbComputeSlot> slots(max_cmds);
            for (uint32_t s = 0u; s < max_cmds; ++s) {
                auto &sl = slots[s];
                sl.kind = rng.range(0u, 3u); /* 3 is invalid */
                sl.flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
                if ((rng.next_u32() % 9u) == 0u) sl.flags |= NATIVE_ICB_SLOT_FLAG_BARRIER;
                if ((rng.next_u32() % 11u) == 0u) sl.flags |= NATIVE_ICB_SLOT_FLAG_DISABLED;
                if ((rng.next_u32() % 13u) == 0u) sl.flags |= NATIVE_ICB_SLOT_FLAG_INVALID;
                if ((rng.next_u32() % 17u) == 0u) sl.flags &= ~NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
                sl.pso_id = (rng.next_u32() % 5u == 0u) ? (pso_cnt + rng.range(0u, 100u))
                                                        : rng.range(0u, pso_cnt - 1u);
                sl.grid_size[0] = (rng.next_u32() % 10u == 0u) ? 0u : rng.range(1u, 512u);
                sl.grid_size[1] = rng.range(1u, 16u);
                sl.grid_size[2] = rng.range(1u, 4u);
                sl.threadgroup_size[0] = (rng.next_u32() % 12u == 0u) ? 0u
                                         : (rng.next_u32() % 12u == 1u) ? 2048u
                                                                        : rng.range(1u, 64u);
                sl.threadgroup_size[1] = rng.range(1u, 4u);
                sl.threadgroup_size[2] = 1u;
                sl.total_tg_mem_bytes = (rng.next_u32() % 10u == 0u) ? 70000u : (rng.range(0u, 8u) * 256u);
                sl.stage_table_va = (rng.next_u32() % 3u == 0u) ? make_fuzz_va(15ull) : 0ull;
                sl.s2_s3_value = static_cast<uint64_t>(rng.next_u32() & 0x00FFFFFFu);
                sl.kernel_buffer_vas[0] = make_fuzz_va(3ull);
                sl.kernel_buffer_vas[3] = make_fuzz_va(3ull);
            }

            const uint64_t parent_bufs[4] = {
                0x00000001A0000000ull, 0ull, 0ull, 0x00000001A0030000ull,
            };
            NativeIcbExpandResult res{};
            const NativeIcbStatus est = native_icb_expand_compute_ref(
                prof, plan.params, slots.data(), slots.size(),
                psos.data(), psos.size(), use_indirect ? &ind_range : nullptr,
                parent_bufs, 4u, res);
            EXPECT(est == NativeIcbStatus::Ok, "fuzz compute expand ok");
            EXPECT(res.total_ib_bytes <= plan.params.out_ib_budget_bytes, "fuzz compute within budget");

            if (!res.chunks.empty()) {
                NativeIcbPm4ValidationStats vstats{};
                const NativeIcbStatus vst = native_icb_validate_pm4_chain(
                    res.chunks, plan.params.out_ib_budget_bytes,
                    psos.data(), psos.size(), &vstats);
                EXPECT(vst == NativeIcbStatus::Ok, "fuzz compute PM4 valid & zero SPIR-V");
                EXPECT(vstats.dispatch_pkts == res.active_cmds, "fuzz compute dispatch parity");
                EXPECT(vstats.chain_pkts == res.chain_hops, "fuzz compute chain parity");
            } else {
                EXPECT(plan.is_noop && res.active_cmds == 0u, "fuzz compute empty only when noop");
            }

            total_active_comp += res.active_cmds;
            total_nops += res.nop_slots;
            total_rejected += res.rejected_slots;
            total_oob_pso += res.oob_pso_slots;
            total_invalid_va += res.invalid_va_slots;
            total_invalid_fields += res.invalid_field_slots;
            total_barriers += res.barriers_emitted;
            total_chain_hops += res.chain_hops;
        } else {
            std::vector<NativeIcbRenderPsoMirror> psos(pso_cnt);
            for (uint32_t p = 0u; p < pso_cnt; ++p) {
                psos[p] = make_valid_render_pso((rng.next_u32() % 4u) == 0u, rng.range(0u, 4u),
                                                rng.range(0u, 5u), (rng.next_u32() % 5u) != 0u);
                if (p > 0u && (rng.next_u32() % 8u) == 0u)
                    psos[p].flags = 0u;
            }

            auto req = make_base_draw_req(max_cmds, dir_len, pso_cnt);
            req.flags = flags;
            req.direct_location = dir_loc;
            req.max_commands_per_ib = cmds_per_ib;
            req.parent_pso_id = 0u;
            req.indirect_range_va = 0x0000000250000000ull;
            req.indirect_range_bytes = 64ull;
            req.parent_buffer_count = 4u;

            NativeIcbExpandDispatchPlan plan{};
            const NativeIcbStatus pst = native_icb_plan_draw_expand(prof, req, plan);
            EXPECT(pst == NativeIcbStatus::Ok, "fuzz draw plan");
            EXPECT(!gmnirb1_contains_spirv_magic(reinterpret_cast<const uint8_t *>(&plan.params),
                                                 sizeof(plan.params)),
                   "fuzz draw params zero SPIR-V");

            std::vector<NativeIcbDrawSlot> slots(max_cmds);
            for (uint32_t s = 0u; s < max_cmds; ++s) {
                auto &sl = slots[s];
                sl.kind = rng.range(0u, 3u); /* 3 is invalid */
                sl.primitive_type = rng.range(0u, 5u); /* 5 is invalid */
                sl.index_type = rng.range(0u, 2u);     /* 2 is invalid */
                sl.flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
                if ((rng.next_u32() % 11u) == 0u) sl.flags |= NATIVE_ICB_SLOT_FLAG_DISABLED;
                if ((rng.next_u32() % 13u) == 0u) sl.flags |= NATIVE_ICB_SLOT_FLAG_INVALID;
                if ((rng.next_u32() % 17u) == 0u) sl.flags &= ~NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
                sl.pso_id = (rng.next_u32() % 5u == 0u) ? (pso_cnt + rng.range(0u, 100u))
                                                        : rng.range(0u, pso_cnt - 1u);
                sl.vertex_or_index_count = (rng.next_u32() % 10u == 0u) ? 0u : rng.range(1u, 1024u);
                sl.instance_count = (rng.next_u32() % 10u == 0u) ? 0u : rng.range(1u, 8u);
                sl.first_vertex_or_index = (rng.next_u32() % 12u == 0u) ? 0xFFFFFF00u : rng.range(0u, 64u);
                sl.base_vertex = static_cast<int32_t>(rng.range(0u, 64u)) - 32;
                sl.base_instance = rng.range(0u, 16u);
                sl.max_index_count = rng.range(0u, 2048u);
                sl.index_buffer_va = make_fuzz_va(3ull);
                sl.vs_stage_table_va = (rng.next_u32() % 3u == 0u) ? make_fuzz_va(15ull) : 0ull;
                sl.ps_stage_table_va = (rng.next_u32() % 3u == 0u) ? make_fuzz_va(15ull) : 0ull;
                sl.vertex_buffer_vas[0] = make_fuzz_va(3ull);
                sl.fragment_buffer_vas[1] = make_fuzz_va(3ull);
            }

            const NativeIcbExpandResult res = expand_draws(prof, plan.params, slots, psos,
                                                           use_indirect ? &ind_range : nullptr);
            EXPECT(res.status == NativeIcbStatus::Ok, "fuzz draw expand ok");
            EXPECT(res.total_ib_bytes <= plan.params.out_ib_budget_bytes, "fuzz draw within budget");

            if (!res.chunks.empty()) {
                uint32_t autos = 0u, indexed = 0u;
                for (const auto &ch : res.chunks) {
                    for (uint32_t w : ch.dwords) {
                        autos += w == gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_DRAW_INDEX_AUTO, 1u);
                        indexed += w == gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_DRAW_INDEX_2, 4u);
                    }
                }
                EXPECT(autos + indexed == res.active_cmds, "fuzz draw count parity");
                EXPECT(cross_check_draw_chunks_with_gfx_oracle(
                           res.chunks, autos, indexed, res.chain_hops),
                       "fuzz draw GFX oracle parity");
            } else {
                EXPECT(plan.is_noop && res.active_cmds == 0u, "fuzz draw empty only when noop");
            }

            total_active_draw += res.active_cmds;
            total_nops += res.nop_slots;
            total_rejected += res.rejected_slots;
            total_oob_pso += res.oob_pso_slots;
            total_invalid_va += res.invalid_va_slots;
            total_invalid_fields += res.invalid_field_slots;
            total_chain_hops += res.chain_hops;
        }
    }

    EXPECT(total_active_comp > 5000ull && total_active_draw > 5000ull, "fuzz exercised active compute+draw");
    EXPECT(total_nops > 10000ull && total_rejected > 10000ull, "fuzz exercised NOP + rejected slots");
    EXPECT(total_oob_pso > 1000ull && total_invalid_va > 1000ull && total_invalid_fields > 1000ull,
           "fuzz exercised all rejection classes");
    EXPECT(total_barriers > 500ull && total_chain_hops > 5000ull,
           "fuzz exercised barriers + multi-hop IB chains");

    ++g_pass;
    std::printf(
        "[PASS] test_deterministic_10000_iteration_fuzz (iters=%u active_cs=%llu active_draw=%llu "
        "nops=%llu rejected=%llu oob_pso=%llu bad_va=%llu bad_field=%llu barriers=%llu chains=%llu)\n",
        kTotalIters,
        static_cast<unsigned long long>(total_active_comp),
        static_cast<unsigned long long>(total_active_draw),
        static_cast<unsigned long long>(total_nops),
        static_cast<unsigned long long>(total_rejected),
        static_cast<unsigned long long>(total_oob_pso),
        static_cast<unsigned long long>(total_invalid_va),
        static_cast<unsigned long long>(total_invalid_fields),
        static_cast<unsigned long long>(total_barriers),
        static_cast<unsigned long long>(total_chain_hops));
}

void test_descriptor_and_cpu_slot_validation() {
    using namespace gm::native;
    NativeIcbDescriptorInfo info{};
    EXPECT(native_icb_validate_descriptor(
               NATIVE_ICB_CMD_BIT_CONCURRENT_DISPATCH | NATIVE_ICB_CMD_BIT_CONCURRENT_DISPATCH_THREADS,
               4u, 6ull, 0u, &info) == NativeIcbStatus::Ok,
           "valid compute descriptor");
    EXPECT(info.is_compute && !info.is_render &&
               info.allowed_cmd_mask == NATIVE_ICB_CMD_MASK_COMPUTE &&
               info.command_slot_bytes == sizeof(NativeIcbComputeSlot),
           "compute descriptor info");
    EXPECT(native_icb_validate_descriptor(NATIVE_ICB_CMD_BIT_DRAW, 0u, 2ull, 2u, &info) ==
               NativeIcbStatus::Ok,
           "valid render private descriptor");
    EXPECT(info.is_render && !info.is_compute &&
               info.command_slot_bytes == sizeof(NativeIcbDrawSlot),
           "render descriptor info");
    EXPECT(native_icb_validate_descriptor(
               NATIVE_ICB_CMD_BIT_DRAW | NATIVE_ICB_CMD_BIT_CONCURRENT_DISPATCH, 0u, 4ull, 0u,
               nullptr) == NativeIcbStatus::InvalidArg,
           "mixed render+compute descriptor refused");
    EXPECT(native_icb_validate_descriptor(NATIVE_ICB_CMD_BIT_CONCURRENT_DISPATCH, 32u, 4ull, 0u,
                                          nullptr) == NativeIcbStatus::InvalidArg,
           "maxKernelBufferBindCount=32 refused");
    EXPECT(native_icb_validate_descriptor(NATIVE_ICB_CMD_BIT_CONCURRENT_DISPATCH, 4u, 0ull, 0u,
                                          nullptr) == NativeIcbStatus::InvalidArg,
           "zero maxCommandCount refused");
    EXPECT(native_icb_validate_descriptor(NATIVE_ICB_CMD_BIT_CONCURRENT_DISPATCH, 4u, 4ull, 9u,
                                          nullptr) == NativeIcbStatus::InvalidArg,
           "invalid storage mode refused");

    NativeIcbComputeSlot slot{};
    uint32_t reason = 0u;
    EXPECT(native_icb_validate_cpu_compute_slot(slot, 4u, 65536u, &reason) == NativeIcbStatus::Ok,
           "empty compute slot valid");
    slot.kind = static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatchThreads);
    slot.flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET | NATIVE_ICB_SLOT_FLAG_BARRIER;
    slot.grid_size[0] = 45u; slot.grid_size[1] = 1u; slot.grid_size[2] = 1u;
    slot.threadgroup_size[0] = 32u; slot.threadgroup_size[1] = 1u; slot.threadgroup_size[2] = 1u;
    slot.kernel_bind_mask = 0x3u;
    EXPECT(native_icb_validate_cpu_compute_slot(slot, 4u, 65536u, &reason) == NativeIcbStatus::Ok,
           "valid CPU compute slot");
    slot.total_tg_mem_bytes = 12u;
    EXPECT(native_icb_validate_cpu_compute_slot(slot, 4u, 65536u, &reason) ==
                   NativeIcbStatus::InvalidSlot && reason == 5u,
           "unaligned threadgroup memory rejected");
    slot.total_tg_mem_bytes = 128u;
    slot.flags |= NATIVE_ICB_SLOT_FLAG_INVALID;
    EXPECT(native_icb_validate_cpu_compute_slot(slot, 4u, 65536u, &reason) ==
                   NativeIcbStatus::InvalidSlot && reason == 1u,
           "invalid slot flag rejected");
    slot.flags &= ~NATIVE_ICB_SLOT_FLAG_INVALID;
    slot.kernel_bind_mask = (1u << 5u);
    EXPECT(native_icb_validate_cpu_compute_slot(slot, 4u, 65536u, &reason) ==
                   NativeIcbStatus::InvalidSlot && reason == 7u,
           "binding beyond maxKernelBufferBindCount rejected");
    slot.kernel_bind_mask = 0x3u;
    slot.threadgroup_size[0] = 1025u;
    EXPECT(native_icb_validate_cpu_compute_slot(slot, 4u, 65536u, &reason) ==
                   NativeIcbStatus::InvalidSlot && reason == 4u,
           "threadgroup product > 1024 rejected");
    /* Wrapping regression: 32-bit tx*ty*tz would be 0, but 64-bit validation rejects. */
    slot.threadgroup_size[0] = 65536u;
    slot.threadgroup_size[1] = 65536u;
    slot.threadgroup_size[2] = 1u;
    EXPECT(native_icb_validate_cpu_compute_slot(slot, 4u, 65536u, &reason) ==
                   NativeIcbStatus::InvalidSlot && reason == 4u,
           "wrapping threadgroup product rejected");
    /* 64-bit product wrap: 0x80000000*0x80000000*4 == 2^64 == 0; per-axis check rejects. */
    slot.threadgroup_size[0] = 0x80000000u;
    slot.threadgroup_size[1] = 0x80000000u;
    slot.threadgroup_size[2] = 4u;
    EXPECT(native_icb_validate_cpu_compute_slot(slot, 4u, 65536u, &reason) ==
                   NativeIcbStatus::InvalidSlot && reason == 4u,
           "64-bit wrapping threadgroup product rejected");
    slot.threadgroup_size[0] = 1024u;
    slot.threadgroup_size[1] = 1u;
    slot.threadgroup_size[2] = 1u;
    EXPECT(native_icb_validate_cpu_compute_slot(slot, 4u, 65536u, &reason) ==
                   NativeIcbStatus::Ok,
           "max 1024 threadgroup accepted");
    /* Kind-1 grid*tg axis overflow must be rejected; kind-2 grid is thread count. */
    slot.kind = static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatch);
    slot.grid_size[0] = UINT32_MAX;
    slot.grid_size[1] = 1u;
    slot.grid_size[2] = 1u;
    slot.threadgroup_size[0] = 2u;
    EXPECT(native_icb_validate_cpu_compute_slot(slot, 4u, 65536u, &reason) ==
                   NativeIcbStatus::InvalidSlot && reason == 4u,
           "grid*threadgroup axis overflow rejected");
    slot.threadgroup_size[0] = 1u;
    EXPECT(native_icb_validate_cpu_compute_slot(slot, 4u, 65536u, &reason) ==
                   NativeIcbStatus::Ok,
           "max grid with tg=1 accepted");
    slot.kind = static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatchThreads);
    slot.threadgroup_size[0] = 1024u;
    EXPECT(native_icb_validate_cpu_compute_slot(slot, 4u, 65536u, &reason) ==
                   NativeIcbStatus::Ok,
           "threads dispatch max grid with 1024 tg accepted");

    /* ICB stage-table descriptor budget gate: only buffer VAs + metadata (448B). */
    {
        gm::native::mtl::ComputeResources cr;
        EXPECT(cr.icbStageTableSupported(), "plain buffer resources supported by ICB");
        cr.hasImages = true;
        EXPECT(!cr.icbStageTableSupported(), "ICB rejects image resources");
        cr.hasImages = false;
        cr.hasInlineSamplers = true;
        EXPECT(!cr.icbStageTableSupported(), "ICB rejects inline samplers");
        cr.hasInlineSamplers = false;
        cr.tensors.mask = 1u;
        EXPECT(!cr.icbStageTableSupported(), "ICB rejects tensor descriptors");
        cr.tensors.mask = 0u;
        cr.hasArgumentBuffer = true;
        EXPECT(!cr.icbStageTableSupported(), "ICB rejects argument buffers");
        cr.hasArgumentBuffer = false;
        cr.unsupported = true;
        EXPECT(!cr.icbStageTableSupported(), "ICB rejects unsupported resources");
    }
    ++g_pass;
    std::printf("[PASS] test_descriptor_and_cpu_slot_validation\n");
}

} // namespace

int main() {
    test_valid_compute_icb_slots();
    test_valid_render_icb_slots();
    test_empty_and_disabled_slots_clean_nops();
    test_fail_closed_security_boundaries();
    test_ib_chain_splitting();
    test_all_six_rdna4_skus_and_gmnirb1_entries();
    test_compute_ref_expander_lds_size_parity();
    test_tgmem_set_validation();
    test_descriptor_and_cpu_slot_validation();
    test_deterministic_10000_iteration_fuzz();
    std::printf("Summary: %d passed, %d failed\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
