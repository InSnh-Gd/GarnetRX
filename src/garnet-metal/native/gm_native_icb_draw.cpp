/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_icb_draw.cpp - CPU reference of the render ICB expander.
 *
 * Each slot owns a fixed PM4 window. A valid draw is the pipeline's baked state
 * block followed by the per-command user data and draw packets; everything else
 * expands to NOPs, so nothing a shader writes into a slot can fault the GPU.
 */
#include "gm_native_icb_internal.h"

#include <cstring>

namespace gm::native {

namespace {

constexpr uint32_t kRestartDisableAuto = 1u << 2;

struct Window {
    std::vector<uint32_t> &dw;
    void push(uint32_t v) { dw.push_back(v); }
    void va(uint64_t v) {
        dw.push_back(static_cast<uint32_t>(v));
        dw.push_back(static_cast<uint32_t>(v >> 32u));
    }
    void reg(uint32_t op, uint32_t offset, uint32_t value) {
        push(gm_native_pm4_pkt3_gfx(op, 1u));
        push(offset);
        push(value);
    }
    void ucfg(uint32_t byte_reg, uint32_t value) {
        reg(GM_NATIVE_PM4_OP_SET_UCONFIG_REG, gm_native_gfx12_ucfg_reg_off(byte_reg), value);
    }
    void ucfg_idx(uint32_t byte_reg, uint32_t idx, uint32_t value) {
        reg(GM_NATIVE_PM4_OP_SET_UCONFIG_REG_INDEX,
            gm_native_gfx12_ucfg_reg_off(byte_reg) | (idx << 28u), value);
    }
};

/* Why a slot expands to NOPs; Skip is an empty or zero-sized command, not an error. */
enum class SlotVerdict { Draw, Skip, BadField, BadPipeline, BadAddress };

SlotVerdict classify_draw_slot(const NativeIcbRangeParams &params, const NativeIcbDrawSlot &s,
                               uint32_t &pso_id) {
    if (s.kind == static_cast<uint32_t>(NativeIcbDrawKind::Empty) ||
        (s.flags & NATIVE_ICB_SLOT_FLAG_DISABLED) != 0u)
        return SlotVerdict::Skip;
    const bool indexed = s.kind == static_cast<uint32_t>(NativeIcbDrawKind::DrawIndexed);
    if ((!indexed && s.kind != static_cast<uint32_t>(NativeIcbDrawKind::Draw)) ||
        (s.flags & NATIVE_ICB_SLOT_FLAG_INVALID) != 0u)
        return SlotVerdict::BadField;
    const uint32_t bit = indexed ? NATIVE_ICB_CMD_BIT_DRAW_INDEXED : NATIVE_ICB_CMD_BIT_DRAW;
    if ((params.allowed_cmd_mask & bit) == 0u)
        return SlotVerdict::BadField;
    if (s.vertex_or_index_count == 0u || s.instance_count == 0u)
        return SlotVerdict::Skip;
    if (s.primitive_type > 4u)
        return SlotVerdict::BadField;
    const bool inherit = (params.flags & NATIVE_ICB_FLAG_INHERIT_PIPELINE) != 0u;
    pso_id = inherit ? params.parent_pso_id : s.pso_id;
    if ((!inherit && (s.flags & NATIVE_ICB_SLOT_FLAG_PIPELINE_SET) == 0u) ||
        pso_id >= params.pso_table_count)
        return SlotVerdict::BadPipeline;
    if (indexed) {
        if (s.index_type > 1u)
            return SlotVerdict::BadField;
        const uint32_t mask = s.index_type == 1u ? 3u : 1u;
        if (s.index_buffer_va == 0ull || (static_cast<uint32_t>(s.index_buffer_va) & mask) != 0u)
            return SlotVerdict::BadAddress;
    }
    return SlotVerdict::Draw;
}

} // namespace

NativeIcbStatus native_icb_expand_draw_ref(const gm_native_gpu_profile_t &profile,
                                           const NativeIcbRangeParams &params,
                                           const NativeIcbDrawSlot *slots,
                                           size_t slot_count,
                                           const NativeIcbRenderPsoMirror *pso_table,
                                           size_t pso_count,
                                           const NativeIcbIndirectRange *indirect_range,
                                           const NativeIcbReadFn &read,
                                           std::vector<uint32_t> &stage_tables,
                                           NativeIcbExpandResult &out_result) {
    out_result = {};
    auto fail = [&](NativeIcbStatus st) {
        out_result.status = st;
        return st;
    };
    if (!native_icb_validate_gpu_profile(profile))
        return fail(NativeIcbStatus::UnsupportedGpu);
    if (params.allowed_cmd_mask == 0u || (params.allowed_cmd_mask & ~NATIVE_ICB_CMD_MASK_RENDER) != 0u)
        return fail(NativeIcbStatus::InvalidArg);
    if (!pso_table || !read || params.pso_table_count == 0u || params.pso_table_count > pso_count)
        return fail(NativeIcbStatus::InvalidPsoMirror);
    const bool inherit_bufs = (params.flags & NATIVE_ICB_FLAG_INHERIT_BUFFERS) != 0u;
    const bool use_indirect = (params.flags & NATIVE_ICB_FLAG_USE_INDIRECT_RANGE) != 0u;
    if (use_indirect && !indirect_range)
        return fail(NativeIcbStatus::InvalidArg);

    uint32_t output_slots = 0u;
    uint32_t cmds_per_ib = 0u;
    const NativeIcbStatus st = setup_ref_chunks(params, kNativeIcbDrawSlotPm4Dwords, output_slots,
                                                cmds_per_ib, out_result.chunks,
                                                out_result.total_ib_bytes);
    if (st != NativeIcbStatus::Ok || output_slots == 0u)
        return fail(st);
    if (!slots && slot_count > 0u)
        return fail(NativeIcbStatus::InvalidArg);

    const uint32_t stage_stride_dw = params.draw_stage_stride_bytes / 4u;
    stage_tables.assign(static_cast<size_t>(output_slots) * 2u * stage_stride_dw, 0u);
    const uint32_t range_loc = use_indirect ? indirect_range->location : params.direct_location;
    const uint32_t range_len = use_indirect ? indirect_range->length : params.direct_length;
    out_result.total_slots = output_slots;

    for (uint32_t c = 0u; c < out_result.chunks.size(); ++c) {
        NativeIcbIbChunk &chunk = out_result.chunks[c];
        for (uint32_t local = 0u; local < chunk.slots_in_chunk; ++local) {
            const uint32_t k = c * cmds_per_ib + local;
            const size_t start = chunk.dwords.size();
            Window w{chunk.dwords};
            bool emitted = false;
            const bool in_range = k < range_len && range_loc <= params.max_commands &&
                                  k < params.max_commands - range_loc &&
                                  range_loc + k < slot_count;
            const NativeIcbDrawSlot *s = in_range ? &slots[range_loc + k] : nullptr;
            uint32_t pso_id = 0u;
            const SlotVerdict verdict =
                s ? classify_draw_slot(params, *s, pso_id) : SlotVerdict::Skip;
            if (verdict == SlotVerdict::Draw) {
                const NativeIcbRenderPsoMirror &p = pso_table[pso_id];
                const bool mirror_ok =
                    (p.flags & NATIVE_ICB_RPSO_VALID) != 0u && p.state_va != 0ull &&
                    (p.state_va & 3ull) == 0ull && p.state_dw <= kNativeIcbMaxStateDwords &&
                    p.barrier_dw <= 32u && p.state_dw + p.barrier_dw <= kNativeIcbMaxStateDwords &&
                    p.vs_ud_count <= 16u && p.ps_ud_count <= 14u;
                if (mirror_ok) {
                    const bool barrier = (s->flags & NATIVE_ICB_SLOT_FLAG_BARRIER) != 0u;
                    const uint32_t first = barrier ? 0u : p.barrier_dw;
                    const uint32_t count = p.barrier_dw + p.state_dw - first;
                    const uint32_t *state = count ? read(p.state_va + first * 4ull, count) : nullptr;
                    if (count && !state)
                        return fail(NativeIcbStatus::InvalidPsoMirror);
                    for (uint32_t i = 0u; i < count; ++i)
                        w.push(state[i]);
                    if (barrier)
                        out_result.barriers_emitted++;

                    const bool indexed =
                        s->kind == static_cast<uint32_t>(NativeIcbDrawKind::DrawIndexed);
                    /* Stage binding tables: the CPU template plus this command's buffers. */
                    auto stage_table = [&](uint32_t which, uint32_t flag, uint64_t tmpl_va,
                                           uint32_t tmpl_bytes,
                                           const uint64_t *vas) -> uint64_t {
                        if ((p.flags & flag) == 0u || params.out_stage_table_base_va == 0ull ||
                            tmpl_bytes > params.draw_stage_stride_bytes)
                            return params.zero_page_va;
                        const size_t at = (static_cast<size_t>(k) * 2u + which) * stage_stride_dw;
                        const uint32_t *tmpl = read(tmpl_va, tmpl_bytes / 4u);
                        if (tmpl)
                            std::memcpy(&stage_tables[at], tmpl, tmpl_bytes);
                        if (!inherit_bufs) {
                            for (uint32_t i = 0u; i < kNativeIcbMaxBufferBindings; ++i) {
                                const uint64_t va = vas[i] ? vas[i] : params.zero_page_va;
                                stage_tables[at + i * 2u] = static_cast<uint32_t>(va);
                                stage_tables[at + i * 2u + 1u] = static_cast<uint32_t>(va >> 32u);
                                stage_tables[at + kNativeIcbDrawStageLenOffset / 4u + i] =
                                    vas[i] ? kNativeIcbBoundBufferLength : 0u;
                            }
                        }
                        return params.out_stage_table_base_va + at * 4ull;
                    };
                    auto user_data = [&](uint32_t byte_reg, const uint32_t *proto, uint32_t n,
                                         uint32_t flag, uint64_t stage_va, bool vertex) {
                        if (n == 0u)
                            return;
                        w.push(gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_SET_SH_REG, n));
                        w.push(gm_native_gfx12_sh_reg_off(byte_reg));
                        const uint32_t inline_base = vertex ? 8u : 4u;
                        const uint64_t *vas =
                            vertex ? s->vertex_buffer_vas : s->fragment_buffer_vas;
                        const uint8_t *map = vertex ? p.vs_inline_slot : p.ps_inline_slot;
                        for (uint32_t i = 0u; i < n; ++i) {
                            uint32_t v = proto[i];
                            if (i < 2u && (p.flags & flag) != 0u)
                                v = static_cast<uint32_t>(stage_va >> (32u * i));
                            if (vertex && i == 4u)
                                v = indexed ? static_cast<uint32_t>(s->base_vertex)
                                            : s->first_vertex_or_index;
                            if (vertex && i == 5u)
                                v = s->base_instance;
                            if (!inherit_bufs && i >= inline_base) {
                                const uint32_t b = map[(i - inline_base) / 2u];
                                uint64_t va = b < kNativeIcbMaxBufferBindings ? vas[b] : 0ull;
                                if (!va)
                                    va = params.zero_page_va;
                                v = static_cast<uint32_t>(va >> (32u * ((i - inline_base) & 1u)));
                            }
                            w.push(v);
                        }
                    };
                    const uint64_t vs_st =
                        stage_table(0u, NATIVE_ICB_RPSO_VS_STAGE_TABLE, p.vs_template_va,
                                    p.vs_template_bytes, s->vertex_buffer_vas);
                    const uint64_t ps_st =
                        stage_table(1u, NATIVE_ICB_RPSO_PS_STAGE_TABLE, p.ps_template_va,
                                    p.ps_template_bytes, s->fragment_buffer_vas);
                    user_data(GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0, p.vs_ud, p.vs_ud_count,
                              NATIVE_ICB_RPSO_VS_STAGE_TABLE, vs_st, true);
                    user_data(GM_NATIVE_R_00B030_SPI_SHADER_USER_DATA_PS_0, p.ps_ud, p.ps_ud_count,
                              NATIVE_ICB_RPSO_PS_STAGE_TABLE, ps_st, false);

                    const uint32_t prim = s->primitive_type;
                    w.ucfg_idx(GM_NATIVE_R_030908_VGT_PRIMITIVE_TYPE, GM_NATIVE_UCFG_IDX_PRIM_TYPE,
                               prim == 4u ? GM_NATIVE_PRIM_TRISTRIP : prim + 1u);
                    w.ucfg(GM_NATIVE_R_030998_VGT_GS_OUT_PRIM_TYPE,
                           prim == 0u ? GM_NATIVE_OUTPRIM_POINTLIST
                                      : (prim <= 2u ? GM_NATIVE_OUTPRIM_LINESTRIP
                                                    : GM_NATIVE_OUTPRIM_TRISTRIP));
                    if (indexed) {
                        bool restart = prim == 2u || prim == 4u;
                        if ((p.flags & NATIVE_ICB_RPSO_RESTART_FORCE_OFF) != 0u)
                            restart = false;
                        if ((p.flags & NATIVE_ICB_RPSO_RESTART_FORCE_ON) != 0u)
                            restart = true;
                        w.ucfg(GM_NATIVE_R_03092C_GE_MULTI_PRIM_IB_RESET_EN,
                               (restart ? 1u : 0u) | kRestartDisableAuto);
                        if (restart)
                            w.reg(GM_NATIVE_PM4_OP_SET_CONTEXT_REG,
                                  gm_native_gfx12_ctx_reg_off(
                                      GM_NATIVE_R_02840C_VGT_MULTI_PRIM_IB_RESET_IDX),
                                  p.restart_index);
                    }
                    w.push(gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_NUM_INSTANCES, 0u));
                    w.push(s->instance_count);
                    /* The vertex shader adds both bases from its user data. */
                    w.ucfg(GM_NATIVE_R_030928_GE_INDX_OFFSET, 0u);
                    w.ucfg(GM_NATIVE_R_030968_VGT_INSTANCE_BASE_ID, 0u);
                    if (indexed) {
                        const uint32_t shift = s->index_type == 1u ? 2u : 1u;
                        const uint64_t ib =
                            s->index_buffer_va +
                            (static_cast<uint64_t>(s->first_vertex_or_index) << shift);
                        w.ucfg_idx(GM_NATIVE_R_03090C_VGT_INDEX_TYPE, GM_NATIVE_UCFG_IDX_INDEX_TYPE,
                                   s->index_type);
                        w.push(gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_DRAW_INDEX_2, 4u));
                        w.push(s->max_index_count ? s->max_index_count : s->vertex_or_index_count);
                        w.va(ib);
                        w.push(s->vertex_or_index_count);
                        w.push(GM_NATIVE_DI_SRC_SEL_DMA);
                    } else {
                        w.push(gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_DRAW_INDEX_AUTO, 1u));
                        w.push(s->vertex_or_index_count);
                        w.push(GM_NATIVE_DI_SRC_SEL_AUTO_INDEX);
                    }
                    if ((p.flags & NATIVE_ICB_RPSO_POST_DRAW_BOP) != 0u) {
                        w.push(gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_RELEASE_MEM, 6u));
                        w.push(GM_NATIVE_EVENT_WORD(GM_NATIVE_EVENT_BOTTOM_OF_PIPE_TS, 5u));
                        for (uint32_t i = 0u; i < 6u; ++i)
                            w.push(0u);
                    }
                    emitted = true;
                }
            }
            const uint32_t used = static_cast<uint32_t>(chunk.dwords.size() - start);
            if (used > kNativeIcbDrawSlotPm4Dwords)
                return fail(NativeIcbStatus::BudgetExceeded);
            emit_nop_dwords(chunk.dwords, kNativeIcbDrawSlotPm4Dwords - used, false);
            if (emitted) {
                chunk.active_cmds++;
                out_result.active_cmds++;
            } else {
                chunk.nop_slots++;
                out_result.nop_slots++;
                if (verdict != SlotVerdict::Skip)
                    out_result.rejected_slots++;
                out_result.invalid_field_slots += verdict == SlotVerdict::BadField;
                out_result.invalid_va_slots += verdict == SlotVerdict::BadAddress;
                /* Draw with an unusable execution entry is a pipeline fault too. */
                out_result.oob_pso_slots +=
                    verdict == SlotVerdict::BadPipeline || verdict == SlotVerdict::Draw;
            }
        }
        if (chunk.chained_to_next) {
            const NativeIcbIbChunk &next = out_result.chunks[c + 1u];
            emit_ib_chain_tail(chunk.dwords, next.gpu_va, next.len_dw);
            out_result.chain_hops++;
        }
    }
    return fail(NativeIcbStatus::Ok);
}

} // namespace gm::native
