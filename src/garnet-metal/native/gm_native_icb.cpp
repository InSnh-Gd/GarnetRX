/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 */
#include "gm_native_icb.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace gm::native {

namespace {

bool add_u64(uint64_t a, uint64_t b, uint64_t &out) {
    if (a > std::numeric_limits<uint64_t>::max() - b)
        return false;
    out = a + b;
    return true;
}

bool mul_u64(uint64_t a, uint64_t b, uint64_t &out) {
    if (a == 0ull || b == 0ull) {
        out = 0ull;
        return true;
    }
    if (a > std::numeric_limits<uint64_t>::max() / b)
        return false;
    out = a * b;
    return true;
}

bool align_up_u64(uint64_t val, uint64_t align, uint64_t &out) {
    if (align == 0ull || (align & (align - 1ull)) != 0ull)
        return false;
    uint64_t sum = 0ull;
    if (!add_u64(val, align - 1ull, sum))
        return false;
    out = sum & ~(align - 1ull);
    return true;
}

uint64_t reconstruct_code_va_48(uint32_t pgm_lo, uint32_t pgm_hi) {
    uint64_t va = (static_cast<uint64_t>(pgm_lo) << 8u) |
                  (static_cast<uint64_t>(pgm_hi & 0xFFu) << 40u);
    if ((va & (1ull << 47u)) != 0ull)
        va |= 0xFFFF000000000000ull;
    return va;
}

uint32_t popcount_u32(uint32_t v) {
    uint32_t c = 0u;
    while (v != 0u) {
        v &= (v - 1u);
        ++c;
    }
    return c;
}

struct GpuSpan {
    uint64_t base = 0ull;
    uint64_t size = 0ull;
};

NativeIcbStatus validate_gpu_span(uint64_t va, uint64_t size, uint64_t align) {
    if (va == 0ull || size == 0ull)
        return NativeIcbStatus::InvalidArg;
    if (!gm_native_va_is_canonical_48(va))
        return NativeIcbStatus::NonCanonicalAddress;
    if (align > 1ull && (va & (align - 1ull)) != 0ull)
        return NativeIcbStatus::MisalignedAddress;
    uint64_t end = 0ull;
    if (!add_u64(va, size, end) || end == 0ull)
        return NativeIcbStatus::BudgetExceeded;
    const uint64_t last = end - 1ull;
    if (!gm_native_va_is_canonical_48(last) || ((va >> 47u) != (last >> 47u)))
        return NativeIcbStatus::NonCanonicalAddress;
    return NativeIcbStatus::Ok;
}

bool spans_overlap(const GpuSpan &a, const GpuSpan &b) {
    if (a.size == 0ull || b.size == 0ull)
        return false;
    const uint64_t a_end = a.base + a.size;
    const uint64_t b_end = b.base + b.size;
    return a.base < b_end && b.base < a_end;
}

uint32_t map_metal_prim_to_gfx12(uint32_t prim_type, bool &ok) {
    ok = true;
    switch (static_cast<NativeIcbPrimitiveType>(prim_type)) {
    case NativeIcbPrimitiveType::Point:         return GM_NATIVE_PRIM_POINTLIST;
    case NativeIcbPrimitiveType::Line:          return GM_NATIVE_PRIM_LINELIST;
    case NativeIcbPrimitiveType::LineStrip:     return GM_NATIVE_PRIM_LINESTRIP;
    case NativeIcbPrimitiveType::Triangle:      return GM_NATIVE_PRIM_TRILIST;
    case NativeIcbPrimitiveType::TriangleStrip: return GM_NATIVE_PRIM_TRISTRIP;
    }
    ok = false;
    return 0u;
}

uint32_t map_gfx12_outprim(uint32_t gfx12_prim) {
    if (gfx12_prim == GM_NATIVE_PRIM_POINTLIST)
        return GM_NATIVE_OUTPRIM_POINTLIST;
    if (gfx12_prim == GM_NATIVE_PRIM_LINELIST || gfx12_prim == GM_NATIVE_PRIM_LINESTRIP)
        return GM_NATIVE_OUTPRIM_LINESTRIP;
    return GM_NATIVE_OUTPRIM_TRISTRIP;
}

void emit_nop_dwords(std::vector<uint32_t> &dst, uint32_t count_dw, bool compute_ring) {
    if (count_dw == 0u)
        return;
    if (count_dw == 1u) {
        dst.push_back(GM_NATIVE_PM4_PKT3_NOP1);
        return;
    }
    const uint32_t hdr = compute_ring
                             ? gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_NOP, count_dw - 2u)
                             : gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_NOP, count_dw - 2u);
    dst.push_back(hdr);
    for (uint32_t i = 1u; i < count_dw; ++i)
        dst.push_back(0u);
}

void emit_compute_sh_seq(std::vector<uint32_t> &dst,
                         uint32_t byte_reg,
                         const uint32_t *vals,
                         uint32_t count) {
    dst.push_back(gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_SET_SH_REG, count));
    dst.push_back(gm_native_gfx12_sh_reg_off(byte_reg));
    for (uint32_t i = 0u; i < count; ++i)
        dst.push_back(vals[i]);
}

void emit_gfx_sh_seq(std::vector<uint32_t> &dst,
                     uint32_t byte_reg,
                     const uint32_t *vals,
                     uint32_t count) {
    dst.push_back(gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_SET_SH_REG, count));
    dst.push_back(gm_native_gfx12_sh_reg_off(byte_reg));
    for (uint32_t i = 0u; i < count; ++i)
        dst.push_back(vals[i]);
}

void emit_gfx_ucfg_one(std::vector<uint32_t> &dst, uint32_t byte_reg, uint32_t val) {
    dst.push_back(gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_SET_UCONFIG_REG, 1u));
    dst.push_back(gm_native_gfx12_ucfg_reg_off(byte_reg));
    dst.push_back(val);
}

void emit_gfx_ucfg_idx(std::vector<uint32_t> &dst, uint32_t byte_reg, uint32_t idx, uint32_t val) {
    dst.push_back(gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_SET_UCONFIG_REG_INDEX, 1u));
    dst.push_back(gm_native_gfx12_ucfg_reg_off(byte_reg) | (idx << 28u));
    dst.push_back(val);
}

void emit_compute_l0_barrier(std::vector<uint32_t> &dst) {
    dst.push_back(gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_EVENT_WRITE, 0u));
    dst.push_back(GM_NATIVE_EVENT_WORD_CS_PARTIAL_FLUSH);

    dst.push_back(gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_ACQUIRE_MEM, 6u));
    dst.push_back(0x00000000u);
    dst.push_back(0xFFFFFFFFu);
    dst.push_back(GM_NATIVE_MEC_COHER_SIZE_HI);
    dst.push_back(0x00000000u);
    dst.push_back(0x00000000u);
    dst.push_back(GM_NATIVE_ACQUIRE_POLL_INTERVAL);
    dst.push_back(GM_NATIVE_GCR_CNTL_L0_COHERENT);
}

void emit_gfx_vrs_wa_bop(std::vector<uint32_t> &dst) {
    dst.push_back(gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_RELEASE_MEM, 6u));
    dst.push_back(GM_NATIVE_EVENT_WORD(GM_NATIVE_EVENT_BOTTOM_OF_PIPE_TS, 5u));
    dst.push_back(0u);
    dst.push_back(0u);
    dst.push_back(0u);
    dst.push_back(0u);
    dst.push_back(0u);
    dst.push_back(0u);
}

void emit_ib_chain_tail(std::vector<uint32_t> &dst, uint64_t next_va, uint32_t next_len_dw) {
    /* Pad 4 dwords so total chain tail is kNativeIcbChainTailDwords (8 dw) and ends with INDIRECT_BUFFER. */
    for (uint32_t i = 0u; i < 4u; ++i)
        dst.push_back(GM_NATIVE_PM4_PKT3_NOP1);
    dst.push_back(gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_INDIRECT_BUFFER, 2u));
    dst.push_back(static_cast<uint32_t>(next_va & 0xFFFFFFFFull));
    dst.push_back(static_cast<uint32_t>(next_va >> 32u));
    dst.push_back((next_len_dw & GM_NATIVE_IB_CNTL_SIZE_MASK) |
                  GM_NATIVE_IB_CNTL_CHAIN |
                  GM_NATIVE_IB_CNTL_VALID);
}

bool pack_inline_user_sgprs(uint64_t stage_va,
                            uint64_t s2_s3_val,
                            uint32_t inline_mask,
                            uint32_t num_user_sgprs,
                            const uint64_t *slot_vas,
                            bool inherit_buffers,
                            const uint64_t *parent_vas,
                            size_t parent_count,
                            uint64_t zero_page_va,
                            uint32_t out_sgprs[GM_NATIVE_COMPUTE_MAX_USER_SGPRS]) {
    if (stage_va == 0ull || !gm_native_va_is_canonical_48(stage_va) || (stage_va & 15ull) != 0ull)
        return false;
    if (zero_page_va == 0ull || !gm_native_va_is_canonical_48(zero_page_va) || (zero_page_va & 15ull) != 0ull)
        return false;
    if (num_user_sgprs < 2u || num_user_sgprs > GM_NATIVE_COMPUTE_MAX_USER_SGPRS)
        return false;
    if ((inline_mask & (1u << 31u)) != 0u)
        return false;
    const uint32_t inline_cnt = popcount_u32(inline_mask);
    if (inline_cnt > GM_NATIVE_COMPUTE_MAX_INLINE_BUFFERS)
        return false;
    if (inline_cnt > 0u && (4u + inline_cnt * 2u) > num_user_sgprs)
        return false;

    std::memset(out_sgprs, 0, GM_NATIVE_COMPUTE_MAX_USER_SGPRS * sizeof(uint32_t));
    out_sgprs[0] = static_cast<uint32_t>(stage_va & 0xFFFFFFFFull);
    out_sgprs[1] = static_cast<uint32_t>(stage_va >> 32u);
    if (num_user_sgprs >= 4u) {
        out_sgprs[2] = static_cast<uint32_t>(s2_s3_val & 0xFFFFFFFFull);
        out_sgprs[3] = static_cast<uint32_t>(s2_s3_val >> 32u);
    }

    uint32_t sgpr = 4u;
    for (uint32_t b = 0u; b < kNativeIcbMaxBufferBindings; ++b) {
        if ((inline_mask & (1u << b)) == 0u)
            continue;
        uint64_t va = 0ull;
        if (inherit_buffers) {
            if (parent_vas && b < parent_count)
                va = parent_vas[b];
        } else if (slot_vas) {
            va = slot_vas[b];
        }
        if (va != 0ull) {
            if (!gm_native_va_is_canonical_48(va) || (va & 3ull) != 0ull)
                return false;
        } else {
            va = zero_page_va;
        }
        out_sgprs[sgpr++] = static_cast<uint32_t>(va & 0xFFFFFFFFull);
        out_sgprs[sgpr++] = static_cast<uint32_t>(va >> 32u);
    }
    return true;
}

NativeIcbStatus plan_expand_common(const gm_native_gpu_profile_t &profile,
                                   const NativeIcbExpandPlanRequest &req,
                                   bool is_draw,
                                   NativeIcbExpandDispatchPlan &out_plan) {
    out_plan = {};
    if (!native_icb_validate_gpu_profile(profile))
        return NativeIcbStatus::UnsupportedGpu;

    const uint32_t valid_cmd_mask = is_draw ? NATIVE_ICB_CMD_MASK_RENDER : NATIVE_ICB_CMD_MASK_COMPUTE;
    if (req.allowed_cmd_mask == 0u || (req.allowed_cmd_mask & ~valid_cmd_mask) != 0u)
        return NativeIcbStatus::InvalidArg;

    if (req.max_commands == 0u || req.max_commands > kNativeIcbMaxCommands)
        return NativeIcbStatus::RangeOutOfBounds;
    if (req.max_commands_per_ib == 0u || req.max_commands_per_ib > kNativeIcbMaxCommands)
        return NativeIcbStatus::InvalidArg;
    if (req.pso_table_count == 0u || req.pso_table_count > kNativeIcbMaxPsoCount)
        return NativeIcbStatus::InvalidArg;
    if (req.parent_buffer_count > kNativeIcbMaxBufferBindings)
        return NativeIcbStatus::InvalidArg;

    const bool inherit_pipe = (req.flags & NATIVE_ICB_FLAG_INHERIT_PIPELINE) != 0u;
    const bool use_indirect = (req.flags & NATIVE_ICB_FLAG_USE_INDIRECT_RANGE) != 0u;
    if (inherit_pipe && req.parent_pso_id >= req.pso_table_count)
        return NativeIcbStatus::PsoIdOutOfBounds;

    if (!use_indirect) {
        if (req.direct_location > req.max_commands ||
            req.direct_length > req.max_commands - req.direct_location) {
            return NativeIcbStatus::RangeOutOfBounds;
        }
    }

    const uint32_t slot_stride_dw = is_draw ? kNativeIcbDrawSlotPm4Dwords : kNativeIcbComputeSlotPm4Dwords;
    const uint64_t slot_bytes = is_draw ? sizeof(NativeIcbDrawSlot) : sizeof(NativeIcbComputeSlot);
    const uint64_t pso_bytes = is_draw ? sizeof(NativeIcbRenderPsoMirror) : sizeof(NativeIcbComputePsoMirror);

    uint64_t need_slots_bytes = 0ull;
    uint64_t need_pso_bytes = 0ull;
    if (!mul_u64(req.max_commands, slot_bytes, need_slots_bytes) || req.icb_slots_bytes < need_slots_bytes)
        return NativeIcbStatus::BudgetExceeded;
    if (!mul_u64(req.pso_table_count, pso_bytes, need_pso_bytes) || req.pso_table_bytes < need_pso_bytes)
        return NativeIcbStatus::BudgetExceeded;

    NativeIcbStatus st = validate_gpu_span(req.icb_slots_va, req.icb_slots_bytes, 64ull);
    if (st != NativeIcbStatus::Ok)
        return st;
    st = validate_gpu_span(req.pso_table_va, req.pso_table_bytes, 16ull);
    if (st != NativeIcbStatus::Ok)
        return st;
    st = validate_gpu_span(req.zero_page_va, req.zero_page_bytes, 64ull);
    if (st != NativeIcbStatus::Ok)
        return st;

    if (use_indirect) {
        if (req.indirect_range_bytes < sizeof(NativeIcbIndirectRange))
            return NativeIcbStatus::BudgetExceeded;
        st = validate_gpu_span(req.indirect_range_va, req.indirect_range_bytes, 4ull);
        if (st != NativeIcbStatus::Ok)
            return st;
    }

    const uint32_t output_slots = use_indirect ? req.max_commands : req.direct_length;
    out_plan.bundle_entry_name = is_draw ? kNativeIcbBundleEntryDraw : kNativeIcbBundleEntryCompute;
    out_plan.is_draw = is_draw;
    out_plan.threads[0] = kNativeIcbExpandWorkgroupX;
    out_plan.threads[1] = 1u;
    out_plan.threads[2] = 1u;

    if (output_slots == 0u) {
        out_plan.is_noop = true;
        out_plan.output_slot_count = 0u;
        out_plan.groups[0] = 0u;
        out_plan.groups[1] = 0u;
        out_plan.groups[2] = 0u;
        out_plan.params.magic = kNativeIcbMagic;
        out_plan.params.flags = req.flags;
        out_plan.params.direct_location = req.direct_location;
        out_plan.params.direct_length = 0u;
        out_plan.params.max_commands = req.max_commands;
        out_plan.params.max_commands_per_ib = req.max_commands_per_ib;
        out_plan.params.pso_table_count = req.pso_table_count;
        out_plan.params.parent_pso_id = req.parent_pso_id;
        out_plan.params.slot_pm4_stride_dw = slot_stride_dw;
        out_plan.params.allowed_cmd_mask = req.allowed_cmd_mask;
        out_plan.params.icb_slots_va = req.icb_slots_va;
        out_plan.params.pso_table_va = req.pso_table_va;
        out_plan.params.zero_page_va = req.zero_page_va;
        out_plan.params.gc_version = profile.gc_version;
        out_plan.params.num_se = profile.num_se;
        out_plan.params.num_cu = profile.num_cu;
        return NativeIcbStatus::Ok;
    }

    const uint32_t max_slots_hw_ib =
        (kNativeIcbMaxIbDwords - kNativeIcbChainTailDwords) / slot_stride_dw;
    uint32_t cmds_per_ib = std::min(req.max_commands_per_ib, max_slots_hw_ib);

    uint32_t chunk_cap_dw = 0u;
    if (req.ib_chunk_cap_dw != 0u) {
        if (req.ib_chunk_cap_dw > kNativeIcbMaxIbDwords ||
            (req.ib_chunk_cap_dw & 7u) != 0u ||
            req.ib_chunk_cap_dw < slot_stride_dw) {
            return NativeIcbStatus::InvalidArg;
        }
        const uint64_t total_slot_dw =
            static_cast<uint64_t>(output_slots) * static_cast<uint64_t>(slot_stride_dw);
        const bool fits_single_chunk =
            (output_slots <= cmds_per_ib) && (total_slot_dw <= req.ib_chunk_cap_dw);
        if (!fits_single_chunk) {
            if (req.ib_chunk_cap_dw < slot_stride_dw + kNativeIcbChainTailDwords)
                return NativeIcbStatus::InvalidArg;
            const uint32_t max_slots_cap =
                (req.ib_chunk_cap_dw - kNativeIcbChainTailDwords) / slot_stride_dw;
            cmds_per_ib = std::min(cmds_per_ib, max_slots_cap);
        }
        chunk_cap_dw = req.ib_chunk_cap_dw;
    }
    if (cmds_per_ib == 0u)
        return NativeIcbStatus::BudgetExceeded;

    const uint32_t chunk_count = (output_slots + cmds_per_ib - 1u) / cmds_per_ib;
    if (chunk_count == 0u || chunk_count > kNativeIcbMaxIbChunks)
        return NativeIcbStatus::IbChainOverflow;

    const uint32_t max_slots_in_chunk = std::min(output_slots, cmds_per_ib);
    const uint32_t min_chunk_dw = max_slots_in_chunk * slot_stride_dw +
                                  ((chunk_count > 1u) ? kNativeIcbChainTailDwords : 0u);
    if (chunk_cap_dw == 0u)
        chunk_cap_dw = min_chunk_dw;
    if (chunk_cap_dw > kNativeIcbMaxIbDwords)
        return NativeIcbStatus::BudgetExceeded;

    uint64_t chunk_stride_bytes = 0ull;
    if (!align_up_u64(static_cast<uint64_t>(chunk_cap_dw) * 4ull,
                      kNativeIcbIbChunkAlignBytes, chunk_stride_bytes)) {
        return NativeIcbStatus::BudgetExceeded;
    }

    uint64_t total_ib_bytes = 0ull;
    if (!mul_u64(chunk_count, chunk_stride_bytes, total_ib_bytes))
        return NativeIcbStatus::BudgetExceeded;
    if (total_ib_bytes > kNativeIcbMaxTotalIbBytes || total_ib_bytes > req.out_ib_budget_bytes)
        return NativeIcbStatus::BudgetExceeded;

    st = validate_gpu_span(req.out_ib_base_va, req.out_ib_budget_bytes, kNativeIcbIbChunkAlignBytes);
    if (st != NativeIcbStatus::Ok)
        return st;

    const uint64_t stage_tables_per_slot = is_draw ? 2ull : 1ull;
    if (req.out_stage_table_base_va != 0ull) {
        uint64_t need_stage_bytes = 0ull;
        if (!mul_u64(output_slots, stage_tables_per_slot * kNativeIcbStageTableStrideBytes, need_stage_bytes) ||
            req.out_stage_table_bytes < need_stage_bytes) {
            return NativeIcbStatus::BudgetExceeded;
        }
        st = validate_gpu_span(req.out_stage_table_base_va, req.out_stage_table_bytes, 64ull);
        if (st != NativeIcbStatus::Ok)
            return st;
    }

    /* Fail closed if any output buffer aliases any input buffer or another output buffer. */
    const GpuSpan out_ib_span{req.out_ib_base_va, req.out_ib_budget_bytes};
    const GpuSpan out_stage_span{req.out_stage_table_base_va,
                                 req.out_stage_table_base_va ? req.out_stage_table_bytes : 0ull};
    const GpuSpan read_spans[4] = {
        {req.icb_slots_va, req.icb_slots_bytes},
        {req.pso_table_va, req.pso_table_bytes},
        {req.indirect_range_va, use_indirect ? req.indirect_range_bytes : 0ull},
        {req.zero_page_va, req.zero_page_bytes},
    };
    if (spans_overlap(out_ib_span, out_stage_span))
        return NativeIcbStatus::BufferOverlap;
    for (const auto &rs : read_spans) {
        if (spans_overlap(out_ib_span, rs) || spans_overlap(out_stage_span, rs))
            return NativeIcbStatus::BufferOverlap;
    }

    out_plan.output_slot_count = output_slots;
    out_plan.commands_per_ib = cmds_per_ib;
    out_plan.ib_chunk_count = chunk_count;
    out_plan.ib_chunk_stride_bytes = chunk_stride_bytes;
    out_plan.required_ib_bytes = total_ib_bytes;
    out_plan.groups[0] = (output_slots + kNativeIcbExpandWorkgroupX - 1u) / kNativeIcbExpandWorkgroupX;
    out_plan.groups[1] = 1u;
    out_plan.groups[2] = 1u;

    NativeIcbRangeParams &p = out_plan.params;
    p.magic = kNativeIcbMagic;
    p.flags = req.flags;
    p.direct_location = req.direct_location;
    p.direct_length = req.direct_length;
    p.max_commands = req.max_commands;
    p.max_commands_per_ib = cmds_per_ib;
    p.pso_table_count = req.pso_table_count;
    p.parent_pso_id = req.parent_pso_id;
    p.slot_pm4_stride_dw = slot_stride_dw;
    p.ib_chunk_count = chunk_count;
    p.ib_chunk_cap_dw = chunk_cap_dw;
    p.allowed_cmd_mask = req.allowed_cmd_mask;
    p.icb_slots_va = req.icb_slots_va;
    p.pso_table_va = req.pso_table_va;
    p.indirect_range_va = use_indirect ? req.indirect_range_va : 0ull;
    p.out_ib_base_va = req.out_ib_base_va;
    p.out_ib_budget_bytes = req.out_ib_budget_bytes;
    p.out_stage_table_base_va = req.out_stage_table_base_va;
    p.zero_page_va = req.zero_page_va;
    p.parent_buffer_count = req.parent_buffer_count;
    p.gc_version = profile.gc_version;
    p.num_se = profile.num_se;
    p.num_cu = profile.num_cu;
    return NativeIcbStatus::Ok;
}

NativeIcbStatus setup_ref_chunks(const NativeIcbRangeParams &params,
                                 uint32_t slot_stride_dw,
                                 uint32_t &out_output_slots,
                                 uint32_t &out_cmds_per_ib,
                                 std::vector<NativeIcbIbChunk> &out_chunks,
                                 uint64_t &out_total_bytes) {
    out_chunks.clear();
    out_total_bytes = 0ull;

    if (params.magic != kNativeIcbMagic)
        return NativeIcbStatus::InvalidArg;
    if (params.max_commands == 0u || params.max_commands > kNativeIcbMaxCommands)
        return NativeIcbStatus::RangeOutOfBounds;
    if (params.max_commands_per_ib == 0u || params.max_commands_per_ib > kNativeIcbMaxCommands)
        return NativeIcbStatus::InvalidArg;
    if (params.slot_pm4_stride_dw != 0u && params.slot_pm4_stride_dw != slot_stride_dw)
        return NativeIcbStatus::InvalidArg;

    const bool use_indirect = (params.flags & NATIVE_ICB_FLAG_USE_INDIRECT_RANGE) != 0u;
    if (!use_indirect) {
        if (params.direct_location > params.max_commands ||
            params.direct_length > params.max_commands - params.direct_location) {
            return NativeIcbStatus::RangeOutOfBounds;
        }
    }

    out_output_slots = use_indirect ? params.max_commands : params.direct_length;
    if (out_output_slots == 0u) {
        out_cmds_per_ib = 0u;
        return NativeIcbStatus::Ok;
    }

    const uint32_t max_slots_hw_ib =
        (kNativeIcbMaxIbDwords - kNativeIcbChainTailDwords) / slot_stride_dw;
    uint32_t cmds_per_ib = std::min(params.max_commands_per_ib, max_slots_hw_ib);
    uint32_t chunk_cap_dw = params.ib_chunk_cap_dw;
    if (chunk_cap_dw != 0u) {
        if (chunk_cap_dw > kNativeIcbMaxIbDwords ||
            (chunk_cap_dw & 7u) != 0u ||
            chunk_cap_dw < slot_stride_dw) {
            return NativeIcbStatus::InvalidArg;
        }
        const uint64_t total_slot_dw =
            static_cast<uint64_t>(out_output_slots) * static_cast<uint64_t>(slot_stride_dw);
        const bool fits_single_chunk =
            (out_output_slots <= cmds_per_ib) && (total_slot_dw <= chunk_cap_dw);
        if (!fits_single_chunk) {
            if (chunk_cap_dw < slot_stride_dw + kNativeIcbChainTailDwords)
                return NativeIcbStatus::InvalidArg;
            cmds_per_ib =
                std::min(cmds_per_ib, (chunk_cap_dw - kNativeIcbChainTailDwords) / slot_stride_dw);
        }
    }
    if (cmds_per_ib == 0u)
        return NativeIcbStatus::BudgetExceeded;

    const uint32_t chunk_count = (out_output_slots + cmds_per_ib - 1u) / cmds_per_ib;
    if (chunk_count == 0u || chunk_count > kNativeIcbMaxIbChunks)
        return NativeIcbStatus::IbChainOverflow;
    if (params.ib_chunk_count != 0u && params.ib_chunk_count < chunk_count)
        return NativeIcbStatus::IbChainOverflow;

    const uint32_t max_slots_in_chunk = std::min(out_output_slots, cmds_per_ib);
    const uint32_t min_chunk_dw = max_slots_in_chunk * slot_stride_dw +
                                  ((chunk_count > 1u) ? kNativeIcbChainTailDwords : 0u);
    if (chunk_cap_dw == 0u)
        chunk_cap_dw = min_chunk_dw;
    if (chunk_cap_dw > kNativeIcbMaxIbDwords)
        return NativeIcbStatus::BudgetExceeded;

    uint64_t chunk_stride_bytes = 0ull;
    if (!align_up_u64(static_cast<uint64_t>(chunk_cap_dw) * 4ull,
                      kNativeIcbIbChunkAlignBytes, chunk_stride_bytes)) {
        return NativeIcbStatus::BudgetExceeded;
    }

    uint64_t total_ib_bytes = 0ull;
    if (!mul_u64(chunk_count, chunk_stride_bytes, total_ib_bytes))
        return NativeIcbStatus::BudgetExceeded;
    if (total_ib_bytes > kNativeIcbMaxTotalIbBytes ||
        params.out_ib_budget_bytes == 0ull ||
        total_ib_bytes > params.out_ib_budget_bytes) {
        return NativeIcbStatus::BudgetExceeded;
    }

    NativeIcbStatus st = validate_gpu_span(params.out_ib_base_va, params.out_ib_budget_bytes,
                                           kNativeIcbIbChunkAlignBytes);
    if (st != NativeIcbStatus::Ok)
        return st;
    st = validate_gpu_span(params.zero_page_va, 64ull, 64ull);
    if (st != NativeIcbStatus::Ok)
        return st;
    if (params.out_stage_table_base_va != 0ull) {
        const uint64_t per_slot_stage = (slot_stride_dw == kNativeIcbDrawSlotPm4Dwords)
                                            ? (2ull * kNativeIcbStageTableStrideBytes)
                                            : static_cast<uint64_t>(kNativeIcbStageTableStrideBytes);
        uint64_t stage_span = 0ull;
        if (!mul_u64(out_output_slots, per_slot_stage, stage_span))
            return NativeIcbStatus::BudgetExceeded;
        st = validate_gpu_span(params.out_stage_table_base_va, stage_span, 64ull);
        if (st != NativeIcbStatus::Ok)
            return st;
    }

    out_chunks.resize(chunk_count);
    for (uint32_t c = 0u; c < chunk_count; ++c) {
        const uint32_t first_slot = c * cmds_per_ib;
        const uint32_t slots_c = std::min(cmds_per_ib, out_output_slots - first_slot);
        const bool has_next = (c + 1u < chunk_count);
        const uint32_t len_dw = slots_c * slot_stride_dw + (has_next ? kNativeIcbChainTailDwords : 0u);
        if (len_dw > chunk_cap_dw || len_dw > kNativeIcbMaxIbDwords || (len_dw & 7u) != 0u)
            return NativeIcbStatus::BudgetExceeded;

        auto &ch = out_chunks[c];
        ch.gpu_va = params.out_ib_base_va + static_cast<uint64_t>(c) * chunk_stride_bytes;
        ch.cap_dw = chunk_cap_dw;
        ch.len_dw = len_dw;
        ch.slots_in_chunk = slots_c;
        ch.chained_to_next = has_next;
        ch.dwords.reserve(len_dw);
    }

    out_cmds_per_ib = cmds_per_ib;
    out_total_bytes = total_ib_bytes;
    return NativeIcbStatus::Ok;
}

} // namespace

const char *native_icb_status_name(NativeIcbStatus status) {
    switch (status) {
    case NativeIcbStatus::Ok:                  return "Ok";
    case NativeIcbStatus::InvalidArg:          return "InvalidArg";
    case NativeIcbStatus::UnsupportedGpu:      return "UnsupportedGpu";
    case NativeIcbStatus::RangeOutOfBounds:    return "RangeOutOfBounds";
    case NativeIcbStatus::BudgetExceeded:      return "BudgetExceeded";
    case NativeIcbStatus::MisalignedAddress:   return "MisalignedAddress";
    case NativeIcbStatus::NonCanonicalAddress: return "NonCanonicalAddress";
    case NativeIcbStatus::BufferOverlap:       return "BufferOverlap";
    case NativeIcbStatus::InvalidPsoMirror:    return "InvalidPsoMirror";
    case NativeIcbStatus::PsoIdOutOfBounds:    return "PsoIdOutOfBounds";
    case NativeIcbStatus::InvalidSlot:         return "InvalidSlot";
    case NativeIcbStatus::IbChainOverflow:     return "IbChainOverflow";
    case NativeIcbStatus::MalformedPm4:        return "MalformedPm4";
    case NativeIcbStatus::ForbiddenSpirvMagic: return "ForbiddenSpirvMagic";
    }
    return "Unknown";
}

NativeIcbStatus native_icb_validate_descriptor(uint32_t command_types,
                                               uint32_t max_kernel_bind_count,
                                               uint64_t max_command_count,
                                               uint32_t storage_mode,
                                               NativeIcbDescriptorInfo *out_info) {
    if (out_info) *out_info = {};
    if (command_types == 0u || (command_types & ~(NATIVE_ICB_CMD_MASK_RENDER |
                                                  NATIVE_ICB_CMD_MASK_COMPUTE)) != 0u)
        return NativeIcbStatus::InvalidArg;
    const bool is_render = (command_types & NATIVE_ICB_CMD_MASK_RENDER) != 0u;
    const bool is_compute = (command_types & NATIVE_ICB_CMD_MASK_COMPUTE) != 0u;
    if (is_render == is_compute)
        return NativeIcbStatus::InvalidArg;
    if (max_kernel_bind_count > kNativeIcbMaxBufferBindings)
        return NativeIcbStatus::InvalidArg;
    if (max_command_count == 0ull || max_command_count > kNativeIcbMaxCommands)
        return NativeIcbStatus::InvalidArg;
    if (storage_mode > 3u)
        return NativeIcbStatus::InvalidArg;
    if (out_info) {
        out_info->is_render = is_render;
        out_info->is_compute = is_compute;
        out_info->allowed_cmd_mask = is_render ? NATIVE_ICB_CMD_MASK_RENDER
                                               : NATIVE_ICB_CMD_MASK_COMPUTE;
        out_info->command_slot_bytes = is_render ? static_cast<uint32_t>(sizeof(NativeIcbDrawSlot))
                                                 : static_cast<uint32_t>(sizeof(NativeIcbComputeSlot));
    }
    return NativeIcbStatus::Ok;
}

NativeIcbStatus native_icb_validate_cpu_compute_slot(const NativeIcbComputeSlot &slot,
                                                     uint32_t max_kernel_bind_count,
                                                     uint32_t max_lds_bytes,
                                                     uint32_t *out_reason_code) {
    if (out_reason_code) *out_reason_code = 0u;
    if ((slot.flags & NATIVE_ICB_SLOT_FLAG_INVALID) != 0u) {
        if (out_reason_code) *out_reason_code = 1u;
        return NativeIcbStatus::InvalidSlot;
    }
    if (slot.kind == static_cast<uint32_t>(NativeIcbComputeKind::Empty) ||
        (slot.flags & NATIVE_ICB_SLOT_FLAG_DISABLED) != 0u)
        return NativeIcbStatus::Ok;
    if (slot.kind != static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatch) &&
        slot.kind != static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatchThreads)) {
        if (out_reason_code) *out_reason_code = 2u;
        return NativeIcbStatus::InvalidSlot;
    }
    if (slot.grid_size[0] == 0u || slot.grid_size[1] == 0u || slot.grid_size[2] == 0u)
        return NativeIcbStatus::Ok; /* Legal Metal no-op dispatch. */
    if (slot.threadgroup_size[0] == 0u || slot.threadgroup_size[1] == 0u ||
        slot.threadgroup_size[2] == 0u) {
        if (out_reason_code) *out_reason_code = 3u;
        return NativeIcbStatus::InvalidSlot;
    }
    if (slot.threadgroup_size[0] > 1024u || slot.threadgroup_size[1] > 1024u ||
        slot.threadgroup_size[2] > 1024u) {
        if (out_reason_code) *out_reason_code = 4u;
        return NativeIcbStatus::InvalidSlot;
    }
    const uint64_t tg_prod = static_cast<uint64_t>(slot.threadgroup_size[0]) *
                             static_cast<uint64_t>(slot.threadgroup_size[1]) *
                             static_cast<uint64_t>(slot.threadgroup_size[2]);
    if (tg_prod > 1024ull) {
        if (out_reason_code) *out_reason_code = 4u;
        return NativeIcbStatus::InvalidSlot;
    }
    if (slot.kind == static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatch)) {
        for (int d = 0; d < 3; ++d) {
            if (static_cast<uint64_t>(slot.grid_size[d]) *
                    static_cast<uint64_t>(slot.threadgroup_size[d]) >
                std::numeric_limits<uint32_t>::max()) {
                if (out_reason_code) *out_reason_code = 4u;
                return NativeIcbStatus::InvalidSlot;
            }
        }
    }
    if ((slot.total_tg_mem_bytes & 15u) != 0u) {
        if (out_reason_code) *out_reason_code = 5u;
        return NativeIcbStatus::InvalidSlot;
    }
    if (slot.total_tg_mem_bytes > GM_NATIVE_GFX12_MAX_LDS_BYTES ||
        slot.total_tg_mem_bytes > max_lds_bytes) {
        if (out_reason_code) *out_reason_code = 6u;
        return NativeIcbStatus::InvalidSlot;
    }
    const uint32_t bind_limit = std::min<uint32_t>(max_kernel_bind_count,
                                                   kNativeIcbMaxBufferBindings);
    const uint32_t allowed_mask = (bind_limit == 0u)
                                      ? 0u
                                      : (bind_limit >= 32u ? 0xFFFFFFFFu : ((1u << bind_limit) - 1u));
    if ((slot.kernel_bind_mask & ~allowed_mask) != 0u) {
        if (out_reason_code) *out_reason_code = 7u;
        return NativeIcbStatus::InvalidSlot;
    }
    return NativeIcbStatus::Ok;
}

bool native_icb_validate_gpu_profile(const gm_native_gpu_profile_t &profile) {
    if (!profile.is_gfx12 || profile.num_se == 0u || profile.num_cu == 0u)
        return false;
    return profile.gc_version == GM_NATIVE_GC_12_0_0_NAVI44 ||
           profile.gc_version == GM_NATIVE_GC_12_0_1_NAVI48;
}

NativeIcbStatus native_icb_validate_compute_pso_mirror(const gm_native_gpu_profile_t &profile,
                                                       const NativeIcbComputePsoMirror &pso) {
    if (!native_icb_validate_gpu_profile(profile))
        return NativeIcbStatus::UnsupportedGpu;
    if ((pso.flags & NATIVE_ICB_PSO_FLAG_VALID) == 0u)
        return NativeIcbStatus::InvalidPsoMirror;
    if (pso.code_va == 0ull || !gm_native_va_is_canonical_48(pso.code_va))
        return NativeIcbStatus::NonCanonicalAddress;
    if ((pso.code_va & (GM_NATIVE_GFX12_CODE_ALIGN_BYTES - 1ull)) != 0ull)
        return NativeIcbStatus::MisalignedAddress;
    if (pso.wave_size != 32u && pso.wave_size != 64u)
        return NativeIcbStatus::InvalidPsoMirror;
    if (pso.num_user_sgprs < 2u || pso.num_user_sgprs > GM_NATIVE_COMPUTE_MAX_USER_SGPRS)
        return NativeIcbStatus::InvalidPsoMirror;
    if ((pso.inline_buffer_mask & (1u << 31u)) != 0u)
        return NativeIcbStatus::InvalidPsoMirror;
    const uint32_t inline_cnt = popcount_u32(pso.inline_buffer_mask);
    if (inline_cnt > GM_NATIVE_COMPUTE_MAX_INLINE_BUFFERS)
        return NativeIcbStatus::InvalidPsoMirror;
    if (inline_cnt > 0u && (4u + inline_cnt * 2u) > pso.num_user_sgprs)
        return NativeIcbStatus::InvalidPsoMirror;
    if (pso.max_lds_bytes > GM_NATIVE_GFX12_MAX_LDS_BYTES || (pso.max_lds_bytes & 15u) != 0u)
        return NativeIcbStatus::InvalidPsoMirror;
    const uint32_t static_lds_blocks = (pso.rsrc2 >> 15u) & 0x1FFu;
    if (static_lds_blocks > GM_NATIVE_GFX12_MAX_LDS_BLOCKS ||
        static_cast<uint64_t>(static_lds_blocks) * 512ull + pso.max_lds_bytes >
            GM_NATIVE_GFX12_MAX_LDS_BYTES)
        return NativeIcbStatus::InvalidPsoMirror;
    if (!gm_native_gfx12_elf_mach_valid(profile.is_gfx12, pso.elf_e_flags))
        return NativeIcbStatus::InvalidPsoMirror;
    if (pso.default_threads[0] == 0u || pso.default_threads[1] == 0u || pso.default_threads[2] == 0u)
        return NativeIcbStatus::InvalidPsoMirror;
    const uint64_t def_tg = static_cast<uint64_t>(pso.default_threads[0]) *
                            static_cast<uint64_t>(pso.default_threads[1]) *
                            static_cast<uint64_t>(pso.default_threads[2]);
    if (def_tg > 1024ull)
        return NativeIcbStatus::InvalidPsoMirror;
    return NativeIcbStatus::Ok;
}

NativeIcbStatus native_icb_validate_render_pso_mirror(const gm_native_gpu_profile_t &profile,
                                                      const NativeIcbRenderPsoMirror &pso) {
    if (!native_icb_validate_gpu_profile(profile))
        return NativeIcbStatus::UnsupportedGpu;
    if ((pso.flags & NATIVE_ICB_PSO_FLAG_VALID) == 0u)
        return NativeIcbStatus::InvalidPsoMirror;
    if (pso.gs_code_va == 0ull || !gm_native_va_is_canonical_48(pso.gs_code_va) ||
        pso.ps_code_va == 0ull || !gm_native_va_is_canonical_48(pso.ps_code_va)) {
        return NativeIcbStatus::NonCanonicalAddress;
    }
    if ((pso.gs_code_va & (GM_NATIVE_GFX12_CODE_ALIGN_BYTES - 1ull)) != 0ull ||
        (pso.ps_code_va & (GM_NATIVE_GFX12_CODE_ALIGN_BYTES - 1ull)) != 0ull) {
        return NativeIcbStatus::MisalignedAddress;
    }
    if (pso.address32_hi != 0u) {
        if (static_cast<uint32_t>(pso.gs_code_va >> 32u) != pso.address32_hi ||
            static_cast<uint32_t>(pso.ps_code_va >> 32u) != pso.address32_hi) {
            return NativeIcbStatus::InvalidPsoMirror;
        }
    }
    if (pso.gs_num_user_sgprs < 2u || pso.gs_num_user_sgprs > GM_NATIVE_COMPUTE_MAX_USER_SGPRS ||
        pso.ps_num_user_sgprs < 2u || pso.ps_num_user_sgprs > GM_NATIVE_COMPUTE_MAX_USER_SGPRS) {
        return NativeIcbStatus::InvalidPsoMirror;
    }
    if ((pso.gs_inline_buffer_mask & (1u << 31u)) != 0u ||
        (pso.ps_inline_buffer_mask & (1u << 31u)) != 0u) {
        return NativeIcbStatus::InvalidPsoMirror;
    }
    const uint32_t gs_inline = popcount_u32(pso.gs_inline_buffer_mask);
    const uint32_t ps_inline = popcount_u32(pso.ps_inline_buffer_mask);
    if (gs_inline > GM_NATIVE_COMPUTE_MAX_INLINE_BUFFERS ||
        ps_inline > GM_NATIVE_COMPUTE_MAX_INLINE_BUFFERS) {
        return NativeIcbStatus::InvalidPsoMirror;
    }
    if ((gs_inline > 0u && 4u + gs_inline * 2u > pso.gs_num_user_sgprs) ||
        (ps_inline > 0u && 4u + ps_inline * 2u > pso.ps_num_user_sgprs)) {
        return NativeIcbStatus::InvalidPsoMirror;
    }
    if (!gm_native_gfx12_elf_mach_valid(profile.is_gfx12, pso.elf_e_flags))
        return NativeIcbStatus::InvalidPsoMirror;
    return NativeIcbStatus::Ok;
}

NativeIcbStatus native_icb_plan_compute_expand(const gm_native_gpu_profile_t &profile,
                                               const NativeIcbExpandPlanRequest &req,
                                               NativeIcbExpandDispatchPlan &out_plan) {
    return plan_expand_common(profile, req, false, out_plan);
}

NativeIcbStatus native_icb_plan_draw_expand(const gm_native_gpu_profile_t &profile,
                                            const NativeIcbExpandPlanRequest &req,
                                            NativeIcbExpandDispatchPlan &out_plan) {
    return plan_expand_common(profile, req, true, out_plan);
}

NativeIcbStatus native_icb_verify_bundle_entry(const Gmnirb1Bundle &bundle,
                                               const NativeIcbExpandDispatchPlan &plan) {
    if (!bundle.is_loaded() || plan.bundle_entry_name.empty())
        return NativeIcbStatus::InvalidArg;
    const Gmnirb1EntryView *entry = bundle.find(plan.bundle_entry_name);
    if (!entry)
        return NativeIcbStatus::InvalidArg;
    if (entry->kind != Gmnirb1ShaderKind::ClassA_Mtl4)
        return NativeIcbStatus::InvalidArg;
    if (entry->workgroup_size[0] != plan.threads[0] ||
        entry->workgroup_size[1] != plan.threads[1] ||
        entry->workgroup_size[2] != plan.threads[2]) {
        return NativeIcbStatus::InvalidArg;
    }
    if (!entry->nir_data || entry->nir_size == 0u)
        return NativeIcbStatus::InvalidArg;
    if (gmnirb1_contains_spirv_magic(entry->nir_data, entry->nir_size))
        return NativeIcbStatus::ForbiddenSpirvMagic;
    return NativeIcbStatus::Ok;
}

NativeIcbStatus native_icb_expand_compute_ref(const gm_native_gpu_profile_t &profile,
                                              const NativeIcbRangeParams &params,
                                              const NativeIcbComputeSlot *slots,
                                              size_t slot_count,
                                              const NativeIcbComputePsoMirror *pso_table,
                                              size_t pso_count,
                                              const NativeIcbIndirectRange *indirect_range,
                                              const uint64_t *parent_buffer_vas,
                                              size_t parent_buffer_count,
                                              NativeIcbExpandResult &out_result) {
    out_result = {};
    if (!native_icb_validate_gpu_profile(profile)) {
        out_result.status = NativeIcbStatus::UnsupportedGpu;
        return out_result.status;
    }
    if (params.allowed_cmd_mask == 0u ||
        (params.allowed_cmd_mask & ~NATIVE_ICB_CMD_MASK_COMPUTE) != 0u) {
        out_result.status = NativeIcbStatus::InvalidArg;
        return out_result.status;
    }
    if (!pso_table || pso_count == 0u || pso_count > kNativeIcbMaxPsoCount ||
        params.pso_table_count == 0u || params.pso_table_count > pso_count) {
        out_result.status = NativeIcbStatus::InvalidPsoMirror;
        return out_result.status;
    }
    if (parent_buffer_count > kNativeIcbMaxBufferBindings) {
        out_result.status = NativeIcbStatus::InvalidArg;
        return out_result.status;
    }

    const bool inherit_pipe = (params.flags & NATIVE_ICB_FLAG_INHERIT_PIPELINE) != 0u;
    const bool inherit_bufs = (params.flags & NATIVE_ICB_FLAG_INHERIT_BUFFERS) != 0u;
    const bool use_indirect = (params.flags & NATIVE_ICB_FLAG_USE_INDIRECT_RANGE) != 0u;
    const bool strict_fc    = (params.flags & NATIVE_ICB_FLAG_STRICT_FAIL_CLOSED) != 0u;

    if (use_indirect && !indirect_range) {
        out_result.status = NativeIcbStatus::InvalidArg;
        return out_result.status;
    }
    if (inherit_pipe && params.parent_pso_id >= params.pso_table_count) {
        out_result.status = NativeIcbStatus::PsoIdOutOfBounds;
        return out_result.status;
    }

    uint32_t output_slots = 0u;
    uint32_t cmds_per_ib = 0u;
    NativeIcbStatus st = setup_ref_chunks(params, kNativeIcbComputeSlotPm4Dwords,
                                          output_slots, cmds_per_ib,
                                          out_result.chunks, out_result.total_ib_bytes);
    if (st != NativeIcbStatus::Ok) {
        out_result.status = st;
        return st;
    }
    if (output_slots == 0u) {
        out_result.status = NativeIcbStatus::Ok;
        return NativeIcbStatus::Ok;
    }
    if (!slots && slot_count > 0u) {
        out_result.status = NativeIcbStatus::InvalidArg;
        return out_result.status;
    }

    const uint32_t range_loc = use_indirect ? indirect_range->location : params.direct_location;
    const uint32_t range_len = use_indirect ? indirect_range->length   : params.direct_length;
    NativeIcbStatus first_strict_err = NativeIcbStatus::Ok;

    out_result.total_slots = output_slots;

    for (uint32_t c = 0u; c < out_result.chunks.size(); ++c) {
        auto &chunk = out_result.chunks[c];
        const uint32_t chunk_first_k = c * cmds_per_ib;

        for (uint32_t local_i = 0u; local_i < chunk.slots_in_chunk; ++local_i) {
            const uint32_t k = chunk_first_k + local_i;
            const size_t slot_start_dw = chunk.dwords.size();

            auto emit_slot_nop = [&](bool count_as_nop_only) {
                emit_nop_dwords(chunk.dwords, kNativeIcbComputeSlotPm4Dwords, true);
                chunk.nop_slots++;
                out_result.nop_slots++;
                if (!count_as_nop_only)
                    out_result.rejected_slots++;
            };

            /* Dynamic range & backing-buffer bounds check (overflow-safe). */
            if (k >= range_len || range_loc > params.max_commands ||
                k >= params.max_commands - range_loc) {
                emit_slot_nop(true);
                continue;
            }
            const uint32_t src_idx = range_loc + k;
            if (!slots || src_idx >= slot_count) {
                emit_slot_nop(true);
                continue;
            }

            const NativeIcbComputeSlot &s = slots[src_idx];
            if (s.kind == static_cast<uint32_t>(NativeIcbComputeKind::Empty) ||
                (s.flags & NATIVE_ICB_SLOT_FLAG_DISABLED) != 0u) {
                emit_slot_nop(true);
                continue;
            }

            if ((s.flags & NATIVE_ICB_SLOT_FLAG_INVALID) != 0u) {
                out_result.invalid_field_slots++;
                if (first_strict_err == NativeIcbStatus::Ok)
                    first_strict_err = NativeIcbStatus::InvalidSlot;
                emit_slot_nop(false);
                continue;
            }

            uint32_t cmd_bit = 0u;
            if (s.kind == static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatch)) {
                cmd_bit = NATIVE_ICB_CMD_BIT_CONCURRENT_DISPATCH;
            } else if (s.kind == static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatchThreads)) {
                cmd_bit = NATIVE_ICB_CMD_BIT_CONCURRENT_DISPATCH_THREADS;
            } else {
                out_result.invalid_field_slots++;
                if (first_strict_err == NativeIcbStatus::Ok)
                    first_strict_err = NativeIcbStatus::InvalidSlot;
                emit_slot_nop(false);
                continue;
            }

            if ((params.allowed_cmd_mask & cmd_bit) == 0u) {
                out_result.invalid_field_slots++;
                if (first_strict_err == NativeIcbStatus::Ok)
                    first_strict_err = NativeIcbStatus::InvalidSlot;
                emit_slot_nop(false);
                continue;
            }

            /* Zero grid dimension is a legal Metal no-op dispatch -> clean NOP. */
            if (s.grid_size[0] == 0u || s.grid_size[1] == 0u || s.grid_size[2] == 0u) {
                emit_slot_nop(true);
                continue;
            }

            /* Fail-closed PSO lookup against host-validated mirror table. */
            if (!inherit_pipe && (s.flags & NATIVE_ICB_SLOT_FLAG_PIPELINE_SET) == 0u) {
                out_result.oob_pso_slots++;
                if (first_strict_err == NativeIcbStatus::Ok)
                    first_strict_err = NativeIcbStatus::PsoIdOutOfBounds;
                emit_slot_nop(false);
                continue;
            }
            const uint32_t effective_pso_id = inherit_pipe ? params.parent_pso_id : s.pso_id;
            if (effective_pso_id >= params.pso_table_count) {
                out_result.oob_pso_slots++;
                if (first_strict_err == NativeIcbStatus::Ok)
                    first_strict_err = NativeIcbStatus::PsoIdOutOfBounds;
                emit_slot_nop(false);
                continue;
            }

            const NativeIcbComputePsoMirror &pso = pso_table[effective_pso_id];
            const NativeIcbStatus pso_st = native_icb_validate_compute_pso_mirror(profile, pso);
            if (pso_st != NativeIcbStatus::Ok) {
                out_result.oob_pso_slots++;
                if (first_strict_err == NativeIcbStatus::Ok)
                    first_strict_err = pso_st;
                emit_slot_nop(false);
                continue;
            }

            /* Validate threadgroup size & LDS budget (bytes + 128-block ceiling). */
            const uint32_t tx = s.threadgroup_size[0];
            const uint32_t ty = s.threadgroup_size[1];
            const uint32_t tz = s.threadgroup_size[2];
            const uint32_t static_lds_blocks = (pso.rsrc2 >> 15u) & 0x1FFu;
            const uint32_t dyn_lds_blocks = (s.total_tg_mem_bytes + 511u) / 512u;
            bool grid_overflow = false;
            if (s.kind == static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatch)) {
                const uint32_t tg[3] = {tx, ty, tz};
                for (int d = 0; d < 3; ++d) {
                    if (static_cast<uint64_t>(s.grid_size[d]) *
                            static_cast<uint64_t>(tg[d]) >
                        std::numeric_limits<uint32_t>::max())
                        grid_overflow = true;
                }
            }
            if (tx == 0u || ty == 0u || tz == 0u ||
                tx > 1024u || ty > 1024u || tz > 1024u ||
                static_cast<uint64_t>(tx) * static_cast<uint64_t>(ty) * static_cast<uint64_t>(tz) > 1024ull ||
                grid_overflow || static_lds_blocks > GM_NATIVE_GFX12_MAX_LDS_BLOCKS ||
                dyn_lds_blocks > GM_NATIVE_GFX12_MAX_LDS_BLOCKS ||
                static_lds_blocks + dyn_lds_blocks > GM_NATIVE_GFX12_MAX_LDS_BLOCKS ||
                (s.total_tg_mem_bytes & 15u) != 0u ||
                s.total_tg_mem_bytes > pso.max_lds_bytes ||
                s.total_tg_mem_bytes > GM_NATIVE_GFX12_MAX_LDS_BYTES) {
                out_result.invalid_field_slots++;
                if (first_strict_err == NativeIcbStatus::Ok)
                    first_strict_err = NativeIcbStatus::InvalidSlot;
                emit_slot_nop(false);
                continue;
            }

            uint32_t groups[3] = {0u, 0u, 0u};
            if (s.kind == static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatch)) {
                groups[0] = s.grid_size[0];
                groups[1] = s.grid_size[1];
                groups[2] = s.grid_size[2];
            } else {
                const uint32_t tg[3] = {tx, ty, tz};
                for (int d = 0; d < 3; ++d) {
                    const uint64_t num = static_cast<uint64_t>(s.grid_size[d]) +
                                         static_cast<uint64_t>(tg[d]) - 1ull;
                    const uint64_t q = num / static_cast<uint64_t>(tg[d]);
                    if (q == 0ull || q > std::numeric_limits<uint32_t>::max()) {
                        groups[0] = 0u;
                        break;
                    }
                    groups[d] = static_cast<uint32_t>(q);
                }
                if (groups[0] == 0u || groups[1] == 0u || groups[2] == 0u) {
                    out_result.invalid_field_slots++;
                    if (first_strict_err == NativeIcbStatus::Ok)
                        first_strict_err = NativeIcbStatus::InvalidSlot;
                    emit_slot_nop(false);
                    continue;
                }
            }

            /* Resolve Stage Binding Table VA & pack inline User SGPRs fail-closed. */
            uint64_t stage_va = s.stage_table_va;
            if (stage_va == 0ull) {
                if (params.out_stage_table_base_va != 0ull) {
                    uint64_t off = 0ull;
                    if (!mul_u64(k, kNativeIcbStageTableStrideBytes, off) ||
                        !add_u64(params.out_stage_table_base_va, off, stage_va)) {
                        out_result.invalid_va_slots++;
                        if (first_strict_err == NativeIcbStatus::Ok)
                            first_strict_err = NativeIcbStatus::NonCanonicalAddress;
                        emit_slot_nop(false);
                        continue;
                    }
                } else {
                    stage_va = params.zero_page_va;
                }
            }

            uint32_t user_sgprs[GM_NATIVE_COMPUTE_MAX_USER_SGPRS] = {};
            if (!pack_inline_user_sgprs(stage_va, s.s2_s3_value, pso.inline_buffer_mask,
                                        pso.num_user_sgprs, s.kernel_buffer_vas,
                                        inherit_bufs, parent_buffer_vas, parent_buffer_count,
                                        params.zero_page_va, user_sgprs)) {
                out_result.invalid_va_slots++;
                if (first_strict_err == NativeIcbStatus::Ok)
                    first_strict_err = NativeIcbStatus::MisalignedAddress;
                emit_slot_nop(false);
                continue;
            }

            /* Emit GFX12 compute PM4 sequence into this slot's fixed 56-dw window. */
            if ((s.flags & NATIVE_ICB_SLOT_FLAG_BARRIER) != 0u) {
                emit_compute_l0_barrier(chunk.dwords);
                out_result.barriers_emitted++;
            }

            const uint32_t pgm[2] = {
                static_cast<uint32_t>((pso.code_va >> 8u) & 0xFFFFFFFFull),
                static_cast<uint32_t>((pso.code_va >> 40u) & 0xFFull),
            };
            uint32_t rsrc2_eff = pso.rsrc2;
            {
                const uint32_t mirror_lds_blocks = (pso.rsrc2 >> 15u) & 0x1FFu;
                const uint32_t dyn_lds_blocks = (s.total_tg_mem_bytes + 511u) / 512u;
                const uint32_t total_lds_blocks = mirror_lds_blocks + dyn_lds_blocks;
                rsrc2_eff = (pso.rsrc2 & ~(0x1FFu << 15u)) | (total_lds_blocks << 15u);
            }
            const uint32_t r12[2] = {pso.rsrc1, rsrc2_eff};
            const uint32_t tg_total = tx * ty * tz;
            const uint32_t waves_per_wg = (tg_total + pso.wave_size - 1u) / pso.wave_size;
            const uint32_t limits = (pso.compute_resource_limits != 0u)
                                        ? pso.compute_resource_limits
                                        : gm_native_derive_compute_resource_limits(&profile, waves_per_wg, 0u);
            const uint32_t num_threads[3] = {tx, ty, tz};

            emit_compute_sh_seq(chunk.dwords, GM_NATIVE_R_00B830_COMPUTE_PGM_LO, pgm, 2u);
            emit_compute_sh_seq(chunk.dwords, GM_NATIVE_R_00B848_COMPUTE_PGM_RSRC1, r12, 2u);
            emit_compute_sh_seq(chunk.dwords, GM_NATIVE_R_00B8A0_COMPUTE_PGM_RSRC3, &pso.rsrc3, 1u);
            emit_compute_sh_seq(chunk.dwords, GM_NATIVE_R_00B854_COMPUTE_RESOURCE_LIMITS, &limits, 1u);
            emit_compute_sh_seq(chunk.dwords, GM_NATIVE_R_00B81C_COMPUTE_NUM_THREAD_X, num_threads, 3u);
            emit_compute_sh_seq(chunk.dwords, GM_NATIVE_R_00B900_COMPUTE_USER_DATA_0,
                                user_sgprs, pso.num_user_sgprs);

            const uint32_t initiator =
                (pso.wave_size == 32u) ? GM_NATIVE_DISP_INITIATOR_W32 : GM_NATIVE_DISP_INITIATOR_W64;
            chunk.dwords.push_back(gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_DISPATCH_DIRECT, 3u));
            chunk.dwords.push_back(groups[0]);
            chunk.dwords.push_back(groups[1]);
            chunk.dwords.push_back(groups[2]);
            chunk.dwords.push_back(initiator);

            const size_t emitted = chunk.dwords.size() - slot_start_dw;
            if (emitted > kNativeIcbComputeSlotPm4Dwords) {
                out_result.status = NativeIcbStatus::BudgetExceeded;
                return out_result.status;
            }
            emit_nop_dwords(chunk.dwords,
                            kNativeIcbComputeSlotPm4Dwords - static_cast<uint32_t>(emitted), true);

            chunk.active_cmds++;
            out_result.active_cmds++;
        }

        if (chunk.chained_to_next) {
            const auto &next_chunk = out_result.chunks[c + 1u];
            emit_ib_chain_tail(chunk.dwords, next_chunk.gpu_va, next_chunk.len_dw);
            out_result.chain_hops++;
        }
    }

    out_result.status = (strict_fc && first_strict_err != NativeIcbStatus::Ok)
                            ? first_strict_err
                            : NativeIcbStatus::Ok;
    return out_result.status;
}

NativeIcbStatus native_icb_expand_draw_ref(const gm_native_gpu_profile_t &profile,
                                           const NativeIcbRangeParams &params,
                                           const NativeIcbDrawSlot *slots,
                                           size_t slot_count,
                                           const NativeIcbRenderPsoMirror *pso_table,
                                           size_t pso_count,
                                           const NativeIcbIndirectRange *indirect_range,
                                           const uint64_t *parent_vertex_vas,
                                           size_t parent_vertex_count,
                                           const uint64_t *parent_fragment_vas,
                                           size_t parent_fragment_count,
                                           NativeIcbExpandResult &out_result) {
    out_result = {};
    if (!native_icb_validate_gpu_profile(profile)) {
        out_result.status = NativeIcbStatus::UnsupportedGpu;
        return out_result.status;
    }
    if (params.allowed_cmd_mask == 0u ||
        (params.allowed_cmd_mask & ~NATIVE_ICB_CMD_MASK_RENDER) != 0u) {
        out_result.status = NativeIcbStatus::InvalidArg;
        return out_result.status;
    }
    if (!pso_table || pso_count == 0u || pso_count > kNativeIcbMaxPsoCount ||
        params.pso_table_count == 0u || params.pso_table_count > pso_count) {
        out_result.status = NativeIcbStatus::InvalidPsoMirror;
        return out_result.status;
    }
    if (parent_vertex_count > kNativeIcbMaxBufferBindings ||
        parent_fragment_count > kNativeIcbMaxBufferBindings) {
        out_result.status = NativeIcbStatus::InvalidArg;
        return out_result.status;
    }

    const bool inherit_pipe = (params.flags & NATIVE_ICB_FLAG_INHERIT_PIPELINE) != 0u;
    const bool inherit_bufs = (params.flags & NATIVE_ICB_FLAG_INHERIT_BUFFERS) != 0u;
    const bool use_indirect = (params.flags & NATIVE_ICB_FLAG_USE_INDIRECT_RANGE) != 0u;
    const bool strict_fc    = (params.flags & NATIVE_ICB_FLAG_STRICT_FAIL_CLOSED) != 0u;

    if (use_indirect && !indirect_range) {
        out_result.status = NativeIcbStatus::InvalidArg;
        return out_result.status;
    }
    if (inherit_pipe && params.parent_pso_id >= params.pso_table_count) {
        out_result.status = NativeIcbStatus::PsoIdOutOfBounds;
        return out_result.status;
    }

    uint32_t output_slots = 0u;
    uint32_t cmds_per_ib = 0u;
    NativeIcbStatus st = setup_ref_chunks(params, kNativeIcbDrawSlotPm4Dwords,
                                          output_slots, cmds_per_ib,
                                          out_result.chunks, out_result.total_ib_bytes);
    if (st != NativeIcbStatus::Ok) {
        out_result.status = st;
        return st;
    }
    if (output_slots == 0u) {
        out_result.status = NativeIcbStatus::Ok;
        return NativeIcbStatus::Ok;
    }
    if (!slots && slot_count > 0u) {
        out_result.status = NativeIcbStatus::InvalidArg;
        return out_result.status;
    }

    const uint32_t range_loc = use_indirect ? indirect_range->location : params.direct_location;
    const uint32_t range_len = use_indirect ? indirect_range->length   : params.direct_length;
    NativeIcbStatus first_strict_err = NativeIcbStatus::Ok;

    out_result.total_slots = output_slots;

    for (uint32_t c = 0u; c < out_result.chunks.size(); ++c) {
        auto &chunk = out_result.chunks[c];
        const uint32_t chunk_first_k = c * cmds_per_ib;

        for (uint32_t local_i = 0u; local_i < chunk.slots_in_chunk; ++local_i) {
            const uint32_t k = chunk_first_k + local_i;
            const size_t slot_start_dw = chunk.dwords.size();

            auto emit_slot_nop = [&](bool count_as_nop_only) {
                emit_nop_dwords(chunk.dwords, kNativeIcbDrawSlotPm4Dwords, false);
                chunk.nop_slots++;
                out_result.nop_slots++;
                if (!count_as_nop_only)
                    out_result.rejected_slots++;
            };

            if (k >= range_len || range_loc > params.max_commands ||
                k >= params.max_commands - range_loc) {
                emit_slot_nop(true);
                continue;
            }
            const uint32_t src_idx = range_loc + k;
            if (!slots || src_idx >= slot_count) {
                emit_slot_nop(true);
                continue;
            }

            const NativeIcbDrawSlot &s = slots[src_idx];
            if (s.kind == static_cast<uint32_t>(NativeIcbDrawKind::Empty) ||
                (s.flags & NATIVE_ICB_SLOT_FLAG_DISABLED) != 0u) {
                emit_slot_nop(true);
                continue;
            }

            if ((s.flags & NATIVE_ICB_SLOT_FLAG_INVALID) != 0u) {
                out_result.invalid_field_slots++;
                if (first_strict_err == NativeIcbStatus::Ok)
                    first_strict_err = NativeIcbStatus::InvalidSlot;
                emit_slot_nop(false);
                continue;
            }

            const bool is_direct = (s.kind == static_cast<uint32_t>(NativeIcbDrawKind::Draw));
            const bool is_indexed = (s.kind == static_cast<uint32_t>(NativeIcbDrawKind::DrawIndexed));
            if (!is_direct && !is_indexed) {
                out_result.invalid_field_slots++;
                if (first_strict_err == NativeIcbStatus::Ok)
                    first_strict_err = NativeIcbStatus::InvalidSlot;
                emit_slot_nop(false);
                continue;
            }
            const uint32_t cmd_bit = is_indexed ? NATIVE_ICB_CMD_BIT_DRAW_INDEXED : NATIVE_ICB_CMD_BIT_DRAW;
            if ((params.allowed_cmd_mask & cmd_bit) == 0u) {
                out_result.invalid_field_slots++;
                if (first_strict_err == NativeIcbStatus::Ok)
                    first_strict_err = NativeIcbStatus::InvalidSlot;
                emit_slot_nop(false);
                continue;
            }

            /* Zero vertex/index count or zero instance count is a legal Metal no-op draw. */
            if (s.vertex_or_index_count == 0u || s.instance_count == 0u) {
                emit_slot_nop(true);
                continue;
            }

            bool prim_ok = false;
            const uint32_t gfx12_prim = map_metal_prim_to_gfx12(s.primitive_type, prim_ok);
            if (!prim_ok) {
                out_result.invalid_field_slots++;
                if (first_strict_err == NativeIcbStatus::Ok)
                    first_strict_err = NativeIcbStatus::InvalidSlot;
                emit_slot_nop(false);
                continue;
            }

            /* Fail-closed PSO lookup against host-validated render mirror table. */
            if (!inherit_pipe && (s.flags & NATIVE_ICB_SLOT_FLAG_PIPELINE_SET) == 0u) {
                out_result.oob_pso_slots++;
                if (first_strict_err == NativeIcbStatus::Ok)
                    first_strict_err = NativeIcbStatus::PsoIdOutOfBounds;
                emit_slot_nop(false);
                continue;
            }
            const uint32_t effective_pso_id = inherit_pipe ? params.parent_pso_id : s.pso_id;
            if (effective_pso_id >= params.pso_table_count) {
                out_result.oob_pso_slots++;
                if (first_strict_err == NativeIcbStatus::Ok)
                    first_strict_err = NativeIcbStatus::PsoIdOutOfBounds;
                emit_slot_nop(false);
                continue;
            }

            const NativeIcbRenderPsoMirror &pso = pso_table[effective_pso_id];
            const NativeIcbStatus pso_st = native_icb_validate_render_pso_mirror(profile, pso);
            if (pso_st != NativeIcbStatus::Ok) {
                out_result.oob_pso_slots++;
                if (first_strict_err == NativeIcbStatus::Ok)
                    first_strict_err = pso_st;
                emit_slot_nop(false);
                continue;
            }

            /* Validate index buffer VA & alignment for indexed draws. */
            uint32_t gfx12_idx_type = GM_NATIVE_INDEX_TYPE_U16;
            uint64_t effective_index_va = 0ull;
            if (is_indexed) {
                uint64_t elem_bytes = 0ull;
                if (s.index_type == static_cast<uint32_t>(NativeIcbIndexType::UInt16)) {
                    gfx12_idx_type = GM_NATIVE_INDEX_TYPE_U16;
                    elem_bytes = 2ull;
                } else if (s.index_type == static_cast<uint32_t>(NativeIcbIndexType::UInt32)) {
                    gfx12_idx_type = GM_NATIVE_INDEX_TYPE_U32;
                    elem_bytes = 4ull;
                } else {
                    out_result.invalid_field_slots++;
                    if (first_strict_err == NativeIcbStatus::Ok)
                        first_strict_err = NativeIcbStatus::InvalidSlot;
                    emit_slot_nop(false);
                    continue;
                }
                if (s.index_buffer_va == 0ull || !gm_native_va_is_canonical_48(s.index_buffer_va) ||
                    (s.index_buffer_va & (elem_bytes - 1ull)) != 0ull) {
                    out_result.invalid_va_slots++;
                    if (first_strict_err == NativeIcbStatus::Ok)
                        first_strict_err = NativeIcbStatus::MisalignedAddress;
                    emit_slot_nop(false);
                    continue;
                }
                uint64_t idx_off = 0ull;
                uint64_t draw_bytes = 0ull;
                if (!mul_u64(s.first_vertex_or_index, elem_bytes, idx_off) ||
                    !add_u64(s.index_buffer_va, idx_off, effective_index_va) ||
                    !mul_u64(s.vertex_or_index_count, elem_bytes, draw_bytes) ||
                    validate_gpu_span(effective_index_va, draw_bytes, elem_bytes) != NativeIcbStatus::Ok) {
                    out_result.invalid_va_slots++;
                    if (first_strict_err == NativeIcbStatus::Ok)
                        first_strict_err = NativeIcbStatus::NonCanonicalAddress;
                    emit_slot_nop(false);
                    continue;
                }
            }

            /* Resolve GS (VS) & PS Stage Binding Table VAs and pack inline User SGPRs. */
            uint64_t vs_stage_va = s.vs_stage_table_va;
            uint64_t ps_stage_va = s.ps_stage_table_va;
            if (vs_stage_va == 0ull) {
                if (params.out_stage_table_base_va != 0ull) {
                    uint64_t off = 0ull;
                    if (!mul_u64(k, 2ull * kNativeIcbStageTableStrideBytes, off) ||
                        !add_u64(params.out_stage_table_base_va, off, vs_stage_va)) {
                        out_result.invalid_va_slots++;
                        if (first_strict_err == NativeIcbStatus::Ok)
                            first_strict_err = NativeIcbStatus::NonCanonicalAddress;
                        emit_slot_nop(false);
                        continue;
                    }
                } else {
                    vs_stage_va = params.zero_page_va;
                }
            }
            if (ps_stage_va == 0ull) {
                if (params.out_stage_table_base_va != 0ull) {
                    uint64_t off = 0ull;
                    if (!mul_u64(k, 2ull * kNativeIcbStageTableStrideBytes, off) ||
                        !add_u64(off, kNativeIcbStageTableStrideBytes, off) ||
                        !add_u64(params.out_stage_table_base_va, off, ps_stage_va)) {
                        out_result.invalid_va_slots++;
                        if (first_strict_err == NativeIcbStatus::Ok)
                            first_strict_err = NativeIcbStatus::NonCanonicalAddress;
                        emit_slot_nop(false);
                        continue;
                    }
                } else {
                    ps_stage_va = params.zero_page_va;
                }
            }

            uint32_t gs_user[GM_NATIVE_COMPUTE_MAX_USER_SGPRS] = {};
            uint32_t ps_user[GM_NATIVE_COMPUTE_MAX_USER_SGPRS] = {};
            if (!pack_inline_user_sgprs(vs_stage_va, 0ull, pso.gs_inline_buffer_mask,
                                        pso.gs_num_user_sgprs, s.vertex_buffer_vas,
                                        inherit_bufs, parent_vertex_vas, parent_vertex_count,
                                        params.zero_page_va, gs_user) ||
                !pack_inline_user_sgprs(ps_stage_va, 0ull, pso.ps_inline_buffer_mask,
                                        pso.ps_num_user_sgprs, s.fragment_buffer_vas,
                                        inherit_bufs, parent_fragment_vas, parent_fragment_count,
                                        params.zero_page_va, ps_user)) {
                out_result.invalid_va_slots++;
                if (first_strict_err == NativeIcbStatus::Ok)
                    first_strict_err = NativeIcbStatus::MisalignedAddress;
                emit_slot_nop(false);
                continue;
            }

            /* Emit GFX12 graphics SH + UCONFIG + DRAW PM4 packets into this slot's 96-dw window. */
            const uint32_t gs_pgm_lo = static_cast<uint32_t>((pso.gs_code_va >> 8u) & 0xFFFFFFFFull);
            const uint32_t gs_pgm_hi = static_cast<uint32_t>((pso.gs_code_va >> 40u) & 0xFFull);
            const uint32_t gs_rsrc3 = pso.gs_rsrc3 ? pso.gs_rsrc3 : 0xFFFFFDFDu;
            const uint32_t gs_rsrc4 = pso.gs_rsrc4 ? pso.gs_rsrc4 : ((127u << 16u) | (1u << 11u) | 0x3FFu);
            const uint32_t gs_blk[4] = {gs_rsrc4, gs_pgm_lo, pso.gs_rsrc1, pso.gs_rsrc2};

            emit_gfx_sh_seq(chunk.dwords, GM_NATIVE_R_00B218_SPI_SHADER_PGM_HI_ES, &gs_pgm_hi, 1u);
            emit_gfx_sh_seq(chunk.dwords, GM_NATIVE_R_00B21C_SPI_SHADER_PGM_RSRC3_GS, &gs_rsrc3, 1u);
            emit_gfx_sh_seq(chunk.dwords, GM_NATIVE_R_00B220_SPI_SHADER_PGM_RSRC4_GS, gs_blk, 4u);

            const uint32_t ps_pgm_lo = static_cast<uint32_t>((pso.ps_code_va >> 8u) & 0xFFFFFFFFull);
            const uint32_t ps_pgm_hi = static_cast<uint32_t>((pso.ps_code_va >> 40u) & 0xFFull);
            const uint32_t ps_rsrc3 = pso.ps_rsrc3 ? pso.ps_rsrc3 : 0x0000FFFFu;
            const uint32_t ps_rsrc4 = pso.ps_rsrc4 ? pso.ps_rsrc4 : ((1u << 10u) | 0x3FFu);
            const uint32_t ps_blk[5] = {ps_rsrc4, ps_pgm_lo, ps_pgm_hi, pso.ps_rsrc1, pso.ps_rsrc2};

            emit_gfx_sh_seq(chunk.dwords, GM_NATIVE_R_00B018_SPI_SHADER_PGM_RSRC3_PS, &ps_rsrc3, 1u);
            emit_gfx_sh_seq(chunk.dwords, GM_NATIVE_R_00B01C_SPI_SHADER_PGM_RSRC4_PS, ps_blk, 5u);
            emit_gfx_sh_seq(chunk.dwords, GM_NATIVE_R_00B0C4_SPI_SHADER_GS_OUT_CONFIG_PS,
                            &pso.spi_gs_out_config_ps, 1u);

            emit_gfx_sh_seq(chunk.dwords, GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0,
                            gs_user, pso.gs_num_user_sgprs);
            emit_gfx_sh_seq(chunk.dwords, GM_NATIVE_R_00B030_SPI_SHADER_USER_DATA_PS_0,
                            ps_user, pso.ps_num_user_sgprs);

            emit_gfx_ucfg_idx(chunk.dwords, GM_NATIVE_R_030908_VGT_PRIMITIVE_TYPE,
                              GM_NATIVE_UCFG_IDX_PRIM_TYPE, gfx12_prim);
            emit_gfx_ucfg_one(chunk.dwords, GM_NATIVE_R_030998_VGT_GS_OUT_PRIM_TYPE,
                              map_gfx12_outprim(gfx12_prim));

            chunk.dwords.push_back(gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_NUM_INSTANCES, 0u));
            chunk.dwords.push_back(s.instance_count);

            const uint32_t vtx_offset = is_indexed
                                            ? static_cast<uint32_t>(s.base_vertex)
                                            : s.first_vertex_or_index;
            emit_gfx_ucfg_one(chunk.dwords, GM_NATIVE_R_030928_GE_INDX_OFFSET, vtx_offset);
            emit_gfx_ucfg_one(chunk.dwords, GM_NATIVE_R_030968_VGT_INSTANCE_BASE_ID, s.base_instance);

            if (is_indexed) {
                emit_gfx_ucfg_idx(chunk.dwords, GM_NATIVE_R_03090C_VGT_INDEX_TYPE,
                                  GM_NATIVE_UCFG_IDX_INDEX_TYPE, gfx12_idx_type);
                const uint32_t max_idx = s.max_index_count ? s.max_index_count : s.vertex_or_index_count;
                chunk.dwords.push_back(gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_DRAW_INDEX_2, 4u));
                chunk.dwords.push_back(max_idx);
                chunk.dwords.push_back(static_cast<uint32_t>(effective_index_va & 0xFFFFFFFFull));
                chunk.dwords.push_back(static_cast<uint32_t>(effective_index_va >> 32u));
                chunk.dwords.push_back(s.vertex_or_index_count);
                chunk.dwords.push_back(GM_NATIVE_DI_SRC_SEL_DMA);
            } else {
                chunk.dwords.push_back(gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_DRAW_INDEX_AUTO, 1u));
                chunk.dwords.push_back(s.vertex_or_index_count);
                chunk.dwords.push_back(GM_NATIVE_DI_SRC_SEL_AUTO_INDEX);
            }

            if ((pso.flags & NATIVE_ICB_PSO_FLAG_HAS_VRS_EXPORT) != 0u)
                emit_gfx_vrs_wa_bop(chunk.dwords);

            const size_t emitted = chunk.dwords.size() - slot_start_dw;
            if (emitted > kNativeIcbDrawSlotPm4Dwords) {
                out_result.status = NativeIcbStatus::BudgetExceeded;
                return out_result.status;
            }
            emit_nop_dwords(chunk.dwords,
                            kNativeIcbDrawSlotPm4Dwords - static_cast<uint32_t>(emitted), false);

            chunk.active_cmds++;
            out_result.active_cmds++;
        }

        if (chunk.chained_to_next) {
            const auto &next_chunk = out_result.chunks[c + 1u];
            emit_ib_chain_tail(chunk.dwords, next_chunk.gpu_va, next_chunk.len_dw);
            out_result.chain_hops++;
        }
    }

    out_result.status = (strict_fc && first_strict_err != NativeIcbStatus::Ok)
                            ? first_strict_err
                            : NativeIcbStatus::Ok;
    return out_result.status;
}

NativeIcbStatus native_icb_validate_pm4_chain(const std::vector<NativeIcbIbChunk> &chunks,
                                              bool is_draw,
                                              uint64_t max_budget_bytes,
                                              const NativeIcbComputePsoMirror *compute_psos,
                                              size_t compute_pso_count,
                                              const NativeIcbRenderPsoMirror *render_psos,
                                              size_t render_pso_count,
                                              NativeIcbPm4ValidationStats *out_stats) {
    NativeIcbPm4ValidationStats stats = {};
    if (chunks.empty() || chunks.size() > kNativeIcbMaxIbChunks)
        return NativeIcbStatus::InvalidArg;

    uint64_t total_bytes = 0ull;
    uint32_t last_cs_pgm_lo = 0u, last_cs_pgm_hi = 0u;
    bool have_cs_pgm = false;
    uint32_t last_gs_pgm_lo = 0u, last_gs_pgm_hi = 0u;
    uint32_t last_ps_pgm_lo = 0u, last_ps_pgm_hi = 0u;
    bool have_gs_pgm_lo = false, have_gs_pgm_hi = false;
    bool have_ps_pgm = false;

    for (size_t c = 0u; c < chunks.size(); ++c) {
        const auto &ch = chunks[c];
        if (ch.gpu_va == 0ull || !gm_native_va_is_canonical_48(ch.gpu_va) || (ch.gpu_va & 31ull) != 0ull)
            return NativeIcbStatus::MisalignedAddress;
        if (ch.len_dw < 8u || (ch.len_dw & 7u) != 0u || ch.len_dw > ch.cap_dw ||
            ch.len_dw > kNativeIcbMaxIbDwords || ch.dwords.size() != ch.len_dw) {
            return NativeIcbStatus::MalformedPm4;
        }
        uint64_t chunk_bytes = static_cast<uint64_t>(ch.len_dw) * 4ull;
        if (!add_u64(total_bytes, chunk_bytes, total_bytes))
            return NativeIcbStatus::BudgetExceeded;
        if (max_budget_bytes > 0ull && total_bytes > max_budget_bytes)
            return NativeIcbStatus::BudgetExceeded;

        if (gmnirb1_contains_spirv_magic(reinterpret_cast<const uint8_t *>(ch.dwords.data()),
                                         ch.dwords.size() * sizeof(uint32_t))) {
            return NativeIcbStatus::ForbiddenSpirvMagic;
        }

        const bool expect_chain = (c + 1u < chunks.size());
        bool saw_chain = false;
        size_t i = 0u;
        while (i < ch.dwords.size()) {
            const uint32_t hdr = ch.dwords[i];
            const uint32_t pkt_type = (hdr >> 30u) & 0x3u;
            if (pkt_type != GM_NATIVE_PM4_TYPE3)
                return NativeIcbStatus::MalformedPm4;

            const uint32_t op = (hdr >> 8u) & 0xFFu;
            const uint32_t count_m1 = (hdr >> 16u) & 0x3FFFu;
            const bool is_compute_pkt = (hdr & GM_NATIVE_PM4_SHADER_TYPE_COMPUTE) != 0u;

            if (op == GM_NATIVE_PM4_OP_NOP && count_m1 == 0x3FFFu) {
                if (hdr != GM_NATIVE_PM4_PKT3_NOP1)
                    return NativeIcbStatus::MalformedPm4;
                stats.packets_validated++;
                stats.nop_pkts++;
                ++i;
                continue;
            }

            const size_t payload_dw = static_cast<size_t>(count_m1) + 1u;
            if (i + 1u + payload_dw > ch.dwords.size())
                return NativeIcbStatus::MalformedPm4;
            const uint32_t *p = &ch.dwords[i + 1u];
            stats.packets_validated++;

            if (op == GM_NATIVE_PM4_OP_NOP) {
                if (is_draw && is_compute_pkt)
                    return NativeIcbStatus::MalformedPm4;
                stats.nop_pkts++;
            } else if (op == GM_NATIVE_PM4_OP_INDIRECT_BUFFER) {
                if (!expect_chain || saw_chain || is_compute_pkt || payload_dw != 3u)
                    return NativeIcbStatus::MalformedPm4;
                if (i + 4u != ch.dwords.size())
                    return NativeIcbStatus::MalformedPm4;
                const uint64_t next_va =
                    static_cast<uint64_t>(p[0]) | (static_cast<uint64_t>(p[1]) << 32u);
                const uint32_t cntl = p[2];
                const auto &nxt = chunks[c + 1u];
                if (next_va != nxt.gpu_va)
                    return NativeIcbStatus::MalformedPm4;
                if ((cntl & GM_NATIVE_IB_CNTL_VALID) == 0u || (cntl & GM_NATIVE_IB_CNTL_CHAIN) == 0u)
                    return NativeIcbStatus::MalformedPm4;
                if ((cntl & GM_NATIVE_IB_CNTL_SIZE_MASK) != nxt.len_dw)
                    return NativeIcbStatus::MalformedPm4;
                saw_chain = true;
                stats.chain_pkts++;
            } else if (!is_draw) {
                if (!is_compute_pkt)
                    return NativeIcbStatus::MalformedPm4;
                switch (op) {
                case GM_NATIVE_PM4_OP_SET_SH_REG: {
                    if (payload_dw < 2u)
                        return NativeIcbStatus::MalformedPm4;
                    const uint32_t base_off = p[0] & 0xFFFFu;
                    for (size_t k = 1u; k < payload_dw; ++k) {
                        const uint32_t addr =
                            GM_NATIVE_GFX12_SH_REG_BASE + ((base_off + static_cast<uint32_t>(k - 1u)) << 2u);
                        if (addr < 0x0000B800u || addr >= GM_NATIVE_GFX12_SH_REG_END)
                            return NativeIcbStatus::MalformedPm4;
                        if (addr == GM_NATIVE_R_00B830_COMPUTE_PGM_LO) {
                            last_cs_pgm_lo = p[k];
                        } else if (addr == GM_NATIVE_R_00B834_COMPUTE_PGM_HI) {
                            last_cs_pgm_hi = p[k];
                            have_cs_pgm = true;
                        }
                    }
                    stats.set_sh_pkts++;
                    break;
                }
                case GM_NATIVE_PM4_OP_DISPATCH_DIRECT: {
                    if (payload_dw != 4u || !have_cs_pgm)
                        return NativeIcbStatus::MalformedPm4;
                    if (p[0] == 0u || p[1] == 0u || p[2] == 0u)
                        return NativeIcbStatus::MalformedPm4;
                    if ((p[3] & GM_NATIVE_DISP_PARTIAL_TG_EN) != 0u)
                        return NativeIcbStatus::MalformedPm4;
                    if (p[3] != GM_NATIVE_DISP_INITIATOR_W32 && p[3] != GM_NATIVE_DISP_INITIATOR_W64)
                        return NativeIcbStatus::MalformedPm4;
                    const uint64_t code_va = reconstruct_code_va_48(last_cs_pgm_lo, last_cs_pgm_hi);
                    if (code_va == 0ull || !gm_native_va_is_canonical_48(code_va))
                        return NativeIcbStatus::NonCanonicalAddress;
                    if (compute_psos != nullptr) {
                        bool matched = false;
                        for (size_t j = 0u; j < compute_pso_count; ++j) {
                            if ((compute_psos[j].flags & NATIVE_ICB_PSO_FLAG_VALID) != 0u &&
                                compute_psos[j].code_va == code_va) {
                                matched = true;
                                break;
                            }
                        }
                        if (!matched)
                            return NativeIcbStatus::PsoIdOutOfBounds;
                    }
                    stats.dispatch_pkts++;
                    break;
                }
                case GM_NATIVE_PM4_OP_EVENT_WRITE:
                    if (payload_dw != 1u || p[0] != GM_NATIVE_EVENT_WORD_CS_PARTIAL_FLUSH)
                        return NativeIcbStatus::MalformedPm4;
                    stats.barrier_pkts++;
                    break;
                case GM_NATIVE_PM4_OP_ACQUIRE_MEM:
                    if (payload_dw != 7u || p[6] != GM_NATIVE_GCR_CNTL_L0_COHERENT)
                        return NativeIcbStatus::MalformedPm4;
                    stats.barrier_pkts++;
                    break;
                default:
                    return NativeIcbStatus::MalformedPm4;
                }
            } else {
                if (is_compute_pkt)
                    return NativeIcbStatus::MalformedPm4;
                switch (op) {
                case GM_NATIVE_PM4_OP_SET_SH_REG: {
                    if (payload_dw < 2u)
                        return NativeIcbStatus::MalformedPm4;
                    const uint32_t base_off = p[0] & 0xFFFFu;
                    for (size_t k = 1u; k < payload_dw; ++k) {
                        const uint32_t addr =
                            GM_NATIVE_GFX12_SH_REG_BASE + ((base_off + static_cast<uint32_t>(k - 1u)) << 2u);
                        if (!gm_native_gfx12_is_sh_reg(addr))
                            return NativeIcbStatus::MalformedPm4;
                        if (addr == GM_NATIVE_R_00B224_SPI_SHADER_PGM_LO_ES) {
                            last_gs_pgm_lo = p[k];
                            have_gs_pgm_lo = true;
                        } else if (addr == GM_NATIVE_R_00B218_SPI_SHADER_PGM_HI_ES) {
                            last_gs_pgm_hi = p[k];
                            have_gs_pgm_hi = true;
                        } else if (addr == GM_NATIVE_R_00B020_SPI_SHADER_PGM_LO_PS) {
                            last_ps_pgm_lo = p[k];
                        } else if (addr == GM_NATIVE_R_00B024_SPI_SHADER_PGM_HI_PS) {
                            last_ps_pgm_hi = p[k];
                            have_ps_pgm = true;
                        }
                    }
                    stats.set_sh_pkts++;
                    break;
                }
                case GM_NATIVE_PM4_OP_SET_UCONFIG_REG:
                case GM_NATIVE_PM4_OP_SET_UCONFIG_REG_INDEX: {
                    if (payload_dw < 2u)
                        return NativeIcbStatus::MalformedPm4;
                    const uint32_t base_off = p[0] & 0xFFFFu;
                    for (size_t k = 1u; k < payload_dw; ++k) {
                        const uint32_t addr =
                            GM_NATIVE_GFX12_UCONFIG_REG_BASE + ((base_off + static_cast<uint32_t>(k - 1u)) << 2u);
                        if (!gm_native_gfx12_is_ucfg_reg(addr))
                            return NativeIcbStatus::MalformedPm4;
                    }
                    stats.set_ucfg_pkts++;
                    break;
                }
                case GM_NATIVE_PM4_OP_NUM_INSTANCES:
                    if (payload_dw != 1u || p[0] == 0u)
                        return NativeIcbStatus::MalformedPm4;
                    break;
                case GM_NATIVE_PM4_OP_DRAW_INDEX_AUTO:
                case GM_NATIVE_PM4_OP_DRAW_INDEX_2: {
                    if (!have_gs_pgm_lo || !have_gs_pgm_hi || !have_ps_pgm)
                        return NativeIcbStatus::MalformedPm4;
                    const uint64_t gs_va = reconstruct_code_va_48(last_gs_pgm_lo, last_gs_pgm_hi);
                    const uint64_t ps_va = reconstruct_code_va_48(last_ps_pgm_lo, last_ps_pgm_hi);
                    if (gs_va == 0ull || !gm_native_va_is_canonical_48(gs_va) ||
                        ps_va == 0ull || !gm_native_va_is_canonical_48(ps_va)) {
                        return NativeIcbStatus::NonCanonicalAddress;
                    }
                    if (render_psos != nullptr) {
                        bool matched = false;
                        for (size_t j = 0u; j < render_pso_count; ++j) {
                            if ((render_psos[j].flags & NATIVE_ICB_PSO_FLAG_VALID) != 0u &&
                                render_psos[j].gs_code_va == gs_va &&
                                render_psos[j].ps_code_va == ps_va) {
                                matched = true;
                                break;
                            }
                        }
                        if (!matched)
                            return NativeIcbStatus::PsoIdOutOfBounds;
                    }
                    if (op == GM_NATIVE_PM4_OP_DRAW_INDEX_AUTO) {
                        if (payload_dw != 2u || p[0] == 0u || p[1] != GM_NATIVE_DI_SRC_SEL_AUTO_INDEX)
                            return NativeIcbStatus::MalformedPm4;
                        stats.draw_auto_pkts++;
                    } else {
                        if (payload_dw != 5u || p[0] == 0u || p[3] == 0u || p[4] != GM_NATIVE_DI_SRC_SEL_DMA)
                            return NativeIcbStatus::MalformedPm4;
                        const uint64_t idx_va =
                            static_cast<uint64_t>(p[1]) | (static_cast<uint64_t>(p[2]) << 32u);
                        if (idx_va == 0ull || !gm_native_va_is_canonical_48(idx_va))
                            return NativeIcbStatus::NonCanonicalAddress;
                        stats.draw_indexed_pkts++;
                    }
                    break;
                }
                case GM_NATIVE_PM4_OP_RELEASE_MEM:
                    if (payload_dw != 7u || (p[0] & 0x3Fu) != GM_NATIVE_EVENT_BOTTOM_OF_PIPE_TS)
                        return NativeIcbStatus::MalformedPm4;
                    stats.barrier_pkts++;
                    break;
                default:
                    return NativeIcbStatus::MalformedPm4;
                }
            }

            i += 1u + payload_dw;
        }

        if (expect_chain != saw_chain)
            return NativeIcbStatus::MalformedPm4;
        stats.chunks_validated++;
    }

    if (out_stats)
        *out_stats = stats;
    return NativeIcbStatus::Ok;
}

} // namespace gm::native
