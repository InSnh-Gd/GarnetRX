/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Shared by the compute and render ICB reference expanders.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_ICB_INTERNAL_H
#define GARNET_METAL_NATIVE_GM_NATIVE_ICB_INTERNAL_H

#include "gm_native_icb.h"

namespace gm::native {

void emit_nop_dwords(std::vector<uint32_t> &dst, uint32_t count_dw, bool compute_ring);
void emit_ib_chain_tail(std::vector<uint32_t> &dst, uint64_t next_va, uint32_t next_len_dw);
NativeIcbStatus setup_ref_chunks(const NativeIcbRangeParams &params,
                                 uint32_t slot_stride_dw,
                                 uint32_t &out_output_slots,
                                 uint32_t &out_cmds_per_ib,
                                 std::vector<NativeIcbIbChunk> &out_chunks,
                                 uint64_t &out_total_bytes);

} // namespace gm::native

#endif
