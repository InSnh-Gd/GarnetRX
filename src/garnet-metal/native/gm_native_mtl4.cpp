/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 */
#include "gm_native_mtl4.h"

#include <limits>

namespace gm::native {

namespace {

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

bool add_u64(uint64_t a, uint64_t b, uint64_t &out) {
    if (a > std::numeric_limits<uint64_t>::max() - b)
        return false;
    out = a + b;
    return true;
}

} // namespace

bool native_mtl4_build_tensor_descriptor(uint32_t rank,
                                         const uint64_t *extents,
                                         const uint64_t *elem_strides,
                                         uint32_t element_bits,
                                         uint64_t base_gpu_va,
                                         uint64_t buffer_bytes,
                                         NativeTensorGpuDescriptor &out_desc) {
    uint64_t span;
    return native_mtl4_tensor_layout(rank, extents, elem_strides, element_bits, out_desc, span) &&
           native_mtl4_bind_tensor(out_desc, span, base_gpu_va, buffer_bytes);
}

bool native_mtl4_bind_tensor(NativeTensorGpuDescriptor &desc, uint64_t span,
                             uint64_t base_gpu_va, uint64_t buffer_bytes) {
    if (!base_gpu_va || !span || (desc.element_bytes && base_gpu_va % desc.element_bytes) ||
        span > buffer_bytes || base_gpu_va > UINT64_MAX - (span - 1u))
        return false;
    desc.address = base_gpu_va;
    return true;
}

bool native_mtl4_tensor_layout(uint32_t rank,
                               const uint64_t *extents,
                               const uint64_t *elem_strides,
                               uint32_t element_bits,
                               NativeTensorGpuDescriptor &out_desc,
                               uint64_t &out_span) {
    out_span = 0;
    out_desc = {};
    if (rank == 0u || rank > kNativeMtl4TensorMaxRank || !extents)
        return false;
    if (element_bits != 4u && element_bits != 8u && element_bits != 16u && element_bits != 32u)
        return false;

    const uint32_t elem_bytes = (element_bits == 4u) ? 0u : (element_bits / 8u);
    out_desc.rank = rank;
    out_desc.element_bytes = elem_bytes;

    /* Row-major default strides when elem_strides == nullptr:
     *   dim (rank - 1) is innermost contiguous (stride = elem_bytes),
     *   dim 0 is outermost row stride.
     * Matches air.tensor.read / air.tensor_ops.matmul2d [M, K] row-major ABI.
     * Explicit strides keep the innermost axis contiguous and must not overlap
     * the tightly packed inner slab of the next outer axis. */
    if (elem_strides && elem_strides[rank - 1u] != 1ull)
        return false;
    uint64_t total_span = 0ull;
    if (element_bits == 4u) {
        if ((extents[rank - 1u] & 1ull) != 0ull)
            return false;
        uint64_t running = extents[rank - 1u] / 2ull;
        if (running == 0ull)
            return false;
        out_desc.extents[rank - 1u] = extents[rank - 1u];
        out_desc.byte_strides[rank - 1u] = 0u;
        total_span = running;
        for (int d = static_cast<int>(rank) - 2; d >= 0; --d) {
            if (extents[d] == 0ull)
                return false;
            uint64_t bs = running;
            if (elem_strides) {
                if (elem_strides[d] == 0ull || (elem_strides[d] & 1ull) != 0ull)
                    return false;
                bs = elem_strides[d] / 2ull;
                if (bs < running)
                    return false;
            }
            uint64_t step = 0ull;
            if (!mul_u64(extents[d] - 1ull, bs, step) || !add_u64(total_span, step, total_span))
                return false;
            out_desc.extents[d] = extents[d];
            out_desc.byte_strides[d] = bs;
            if (!mul_u64(extents[d], bs, running))
                return false;
        }
    } else {
        uint64_t running = elem_bytes;
        total_span = elem_bytes;
        for (int d = static_cast<int>(rank) - 1; d >= 0; --d) {
            if (extents[d] == 0ull)
                return false;
            uint64_t bs = running;
            if (elem_strides) {
                if (elem_strides[d] == 0ull || !mul_u64(elem_strides[d], elem_bytes, bs))
                    return false;
            }
            if (bs < running)
                return false;
            uint64_t step = 0ull;
            if (!mul_u64(extents[d] - 1ull, bs, step) || !add_u64(total_span, step, total_span))
                return false;
            out_desc.extents[d] = extents[d];
            out_desc.byte_strides[d] = bs;
            if (!mul_u64(extents[d], bs, running))
                return false;
        }
    }

    out_span = total_span;
    return true;
}

bool NativeMtl4CommandAllocator::init(uint64_t base_gpu_va, uint64_t capacity_bytes) {
    if (base_gpu_va == 0ull || capacity_bytes == 0ull || (base_gpu_va & 15ull) != 0ull)
        return false;
    base_gpu_va_ = base_gpu_va;
    capacity_bytes_ = capacity_bytes;
    cursor_ = 0u;
    return true;
}

void NativeMtl4CommandAllocator::reset() {
    cursor_ = 0u;
}

bool NativeMtl4CommandAllocator::allocate(uint64_t bytes,
                                          uint64_t alignment,
                                          uint64_t &out_gpu_va,
                                          uint64_t &out_offset) {
    if (base_gpu_va_ == 0ull || bytes == 0ull)
        return false;
    if (alignment == 0u || (alignment & (alignment - 1ull)) != 0ull)
        return false;
    const uint64_t aligned = (cursor_ + (alignment - 1ull)) & ~(alignment - 1ull);
    if (aligned < cursor_ || aligned > capacity_bytes_ || bytes > capacity_bytes_ - aligned)
        return false;
    out_offset = aligned;
    out_gpu_va = base_gpu_va_ + aligned;
    cursor_ = aligned + bytes;
    return true;
}

NativeMtl4ArgumentTable::NativeMtl4ArgumentTable() {
    reset();
}

void NativeMtl4ArgumentTable::reset() {
    for (uint32_t i = 0; i < kNativeMtl4MaxBindings; ++i)
        addrs_[i] = 0u;
    bound_mask_ = 0u;
}

bool NativeMtl4ArgumentTable::set_address(uint32_t index, uint64_t gpu_va) {
    if (index >= kNativeMtl4MaxBindings)
        return false;
    addrs_[index] = gpu_va;
    if (gpu_va != 0u)
        bound_mask_ |= (1u << index);
    else
        bound_mask_ &= ~(1u << index);
    return true;
}

uint64_t NativeMtl4ArgumentTable::address_at(uint32_t index) const {
    if (index >= kNativeMtl4MaxBindings)
        return 0u;
    return addrs_[index];
}

std::vector<uint64_t> NativeMtl4ArgumentTable::export_buffer_vas(uint32_t count) const {
    if (count > kNativeMtl4MaxBindings)
        count = kNativeMtl4MaxBindings;
    std::vector<uint64_t> out(count, 0u);
    for (uint32_t i = 0; i < count; ++i)
        out[i] = addrs_[i];
    return out;
}

const char *native_mtl4_indirect_status_name(Mtl4IndirectStatus status) {
    switch (status) {
    case Mtl4IndirectStatus::Ok:               return "ok";
    case Mtl4IndirectStatus::InvalidArg:       return "invalid_arg";
    case Mtl4IndirectStatus::NullBuffer:       return "null_buffer";
    case Mtl4IndirectStatus::MisalignedOffset: return "misaligned_offset";
    case Mtl4IndirectStatus::OutOfBounds:      return "out_of_bounds";
    case Mtl4IndirectStatus::InvalidCount:     return "invalid_count";
    case Mtl4IndirectStatus::InvalidStride:    return "invalid_stride";
    case Mtl4IndirectStatus::UnsupportedMode:  return "unsupported_mode";
    }
    return "unknown";
}

Mtl4IndirectStatus native_mtl4_validate_indirect_dispatch_args(uint64_t buf_gpu_va,
                                                               uint64_t buf_length,
                                                               uint64_t offset,
                                                               uint64_t arg_bytes,
                                                               uint64_t alignment) {
    if (buf_gpu_va == 0ull)
        return Mtl4IndirectStatus::NullBuffer;
    if (buf_length == 0ull || arg_bytes == 0ull)
        return Mtl4IndirectStatus::InvalidArg;
    if (alignment == 0ull || (alignment & (alignment - 1ull)) != 0ull)
        return Mtl4IndirectStatus::InvalidArg;
    if (offset > buf_length || arg_bytes > buf_length - offset)
        return Mtl4IndirectStatus::OutOfBounds;
    if (buf_gpu_va > std::numeric_limits<uint64_t>::max() - offset)
        return Mtl4IndirectStatus::OutOfBounds;
    const uint64_t eff = buf_gpu_va + offset;
    if ((offset & (alignment - 1ull)) != 0ull || (eff & (alignment - 1ull)) != 0ull)
        return Mtl4IndirectStatus::MisalignedOffset;
    if (eff > std::numeric_limits<uint64_t>::max() - (arg_bytes - 1ull))
        return Mtl4IndirectStatus::OutOfBounds;
    return Mtl4IndirectStatus::Ok;
}

Mtl4IndirectStatus native_mtl4_validate_arg_summary(uint64_t src_gpu_va,
                                                    uint64_t src_length,
                                                    uint64_t dst_gpu_va,
                                                    uint64_t dst_length,
                                                    uint32_t count,
                                                    uint32_t stride_dw,
                                                    uint32_t max_count,
                                                    NativeMtl4ArgSummaryParams &out_params) {
    out_params = {};
    if (count == 0u || max_count == 0u || count > max_count)
        return Mtl4IndirectStatus::InvalidCount;
    if (stride_dw == 0u)
        return Mtl4IndirectStatus::InvalidStride;
    uint64_t stride_bytes = 0ull;
    uint64_t src_need = 0ull;
    uint64_t dst_need = 0ull;
    if (!mul_u64(stride_dw, 4ull, stride_bytes) ||
        !mul_u64(count, stride_bytes, src_need) ||
        !mul_u64(count, 4ull, dst_need)) {
        return Mtl4IndirectStatus::OutOfBounds;
    }
    const Mtl4IndirectStatus s_st =
        native_mtl4_validate_indirect_dispatch_args(src_gpu_va, src_length, 0ull, src_need, 4ull);
    if (s_st != Mtl4IndirectStatus::Ok)
        return s_st;
    const Mtl4IndirectStatus d_st =
        native_mtl4_validate_indirect_dispatch_args(dst_gpu_va, dst_length, 0ull, dst_need, 4ull);
    if (d_st != Mtl4IndirectStatus::Ok)
        return d_st;
    out_params.count = count;
    out_params.stride_dw = stride_dw;
    return Mtl4IndirectStatus::Ok;
}

Mtl4IndirectStatus native_mtl4_plan_indirect_dispatch(uint64_t src_gpu_va,
                                                      uint64_t src_length,
                                                      uint64_t offset,
                                                      uint64_t dst_cmd_va,
                                                      uint64_t dst_cmd_length,
                                                      const uint32_t local_override[3],
                                                      bool is_threads_indirect,
                                                      NativeMtl4IndirectExpandPlan &out_plan) {
    out_plan = {};
    const uint64_t src_need = is_threads_indirect
                                  ? sizeof(NativeMtl4DispatchThreadsIndirectArgs)
                                  : sizeof(NativeGfx12DispatchIndirectCmd);
    const Mtl4IndirectStatus s_st =
        native_mtl4_validate_indirect_dispatch_args(src_gpu_va, src_length, offset, src_need, 4ull);
    if (s_st != Mtl4IndirectStatus::Ok)
        return s_st;
    const uint64_t eff_src = src_gpu_va + offset;
    if (!is_threads_indirect) {
        out_plan.bundle_entry_name.clear();
        out_plan.params.src_addr = eff_src;
        out_plan.params.dst_addr = eff_src;
        return Mtl4IndirectStatus::Ok;
    }
    const Mtl4IndirectStatus d_st = native_mtl4_validate_indirect_dispatch_args(
        dst_cmd_va, dst_cmd_length, 0ull, sizeof(NativeGfx12DispatchIndirectCmd), 4ull);
    if (d_st != Mtl4IndirectStatus::Ok)
        return d_st;
    if (!native_mtl4_plan_indirect_threads_expand(eff_src, dst_cmd_va, local_override, out_plan))
        return Mtl4IndirectStatus::InvalidArg;
    return Mtl4IndirectStatus::Ok;
}

bool native_mtl4_plan_indirect_threads_expand(uint64_t src_args_va,
                                              uint64_t dst_cmd_va,
                                              const uint32_t local_override[3],
                                              NativeMtl4IndirectExpandPlan &out_plan) {
    out_plan = {};
    if (src_args_va == 0ull || dst_cmd_va == 0ull ||
        (src_args_va & 3ull) != 0ull || (dst_cmd_va & 3ull) != 0ull) {
        return false;
    }
    out_plan.bundle_entry_name = "mtl4_indirect_threads";
    out_plan.params.src_addr = src_args_va;
    out_plan.params.dst_addr = dst_cmd_va;
    if (local_override) {
        out_plan.params.local_override[0] = local_override[0];
        out_plan.params.local_override[1] = local_override[1];
        out_plan.params.local_override[2] = local_override[2];
    }
    out_plan.threads[0] = 1u;
    out_plan.threads[1] = 1u;
    out_plan.threads[2] = 1u;
    out_plan.groups[0] = 1u;
    out_plan.groups[1] = 1u;
    out_plan.groups[2] = 1u;
    return true;
}

NativeGfx12DispatchIndirectCmd native_mtl4_eval_indirect_threads_ref(
    const NativeMtl4DispatchThreadsIndirectArgs &src,
    const uint32_t local_override[3]) {
    NativeGfx12DispatchIndirectCmd out = {};
    uint32_t *dst_arr[3] = {&out.groups_x, &out.groups_y, &out.groups_z};
    for (int i = 0; i < 3; ++i) {
        const uint32_t g = src.threads_per_grid[i];
        const uint32_t ov = local_override ? local_override[i] : 0u;
        const uint32_t l = (ov != 0u) ? ov : src.threads_per_threadgroup[i];
        if (g == 0u || l == 0u) {
            *dst_arr[i] = 0u;
        } else {
            const uint64_t num = static_cast<uint64_t>(g) + static_cast<uint64_t>(l) - 1ull;
            *dst_arr[i] = static_cast<uint32_t>(num / l);
        }
    }
    return out;
}

} // namespace gm::native
