/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_mtl4.h - Pure-native Metal 4 runtime helpers (1-16D tensor GPU
 * descriptors, command allocator linear ring, argument table, and Class A
 * zero-SPIR-V mtl4_indirect_threads / arg_summary dispatch planners).
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_MTL4_H
#define GARNET_METAL_NATIVE_GM_NATIVE_MTL4_H

#include "gm_native_compute_pure.h"
#include "gm_native_nir_bundle.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gm::native {

inline constexpr uint32_t kNativeMtl4TensorMaxRank = 16u;
inline constexpr uint32_t kNativeMtl4MaxBindings   = 31u;

/* Binary-identical 272-byte ABI to src/garnet-metal/garnet_tensor_pure.h::rdna4_tensor_gpu_descriptor
 * and NativeMetal-AMD air.tensor.* / air.tensor_ops.matmul2d lowering. */
struct NativeTensorGpuDescriptor {
    uint64_t address = 0u;
    uint64_t extents[kNativeMtl4TensorMaxRank] = {};
    uint64_t byte_strides[kNativeMtl4TensorMaxRank] = {};
    uint32_t rank = 0u;
    uint32_t element_bytes = 0u;
};
static_assert(sizeof(NativeTensorGpuDescriptor) == 272u, "NativeTensorGpuDescriptor ABI size");
static_assert(offsetof(NativeTensorGpuDescriptor, byte_strides) == 136u, "byte_strides offset");
static_assert(offsetof(NativeTensorGpuDescriptor, rank) == 264u, "rank offset");
static_assert(offsetof(NativeTensorGpuDescriptor, element_bytes) == 268u, "element_bytes offset");

/* Exact 32-byte params block for GMNIRB1 Class A "mtl4_indirect_threads" shader
 * (replaces garnet_mtl4_indirect_spv.h with zero SPIR-V). */
struct NativeMtl4IndirectThreadsParams {
    uint64_t src_addr = 0u;          /* GPU VA of 24B MTLDispatchThreadsIndirectArguments */
    uint64_t dst_addr = 0u;          /* GPU VA of 12B GFX12 DISPATCH_INDIRECT command */
    uint32_t local_override[3] = {}; /* Non-zero overrides threadsPerThreadgroup[0..2] */
    uint32_t _pad = 0u;
};
static_assert(sizeof(NativeMtl4IndirectThreadsParams) == 32u, "NativeMtl4IndirectThreadsParams size");

/* Exact 24-byte Apple Metal 4 MTLDispatchThreadsIndirectArguments layout. */
struct NativeMtl4DispatchThreadsIndirectArgs {
    uint32_t threads_per_grid[3] = {};
    uint32_t threads_per_threadgroup[3] = {};
};
static_assert(sizeof(NativeMtl4DispatchThreadsIndirectArgs) == 24u, "MTLDispatchThreadsIndirectArguments size");

/* Exact 12-byte GFX12 DISPATCH_INDIRECT command written by mtl4_indirect_threads. */
struct NativeGfx12DispatchIndirectCmd {
    uint32_t groups_x = 0u;
    uint32_t groups_y = 0u;
    uint32_t groups_z = 0u;
};
static_assert(sizeof(NativeGfx12DispatchIndirectCmd) == 12u, "NativeGfx12DispatchIndirectCmd size");

/* Exact 8-byte params block for GMNIRB1 Class A "arg_summary" shader. */
struct NativeMtl4ArgSummaryParams {
    uint32_t count = 0u;
    uint32_t stride_dw = 0u;
};
static_assert(sizeof(NativeMtl4ArgSummaryParams) == 8u, "NativeMtl4ArgSummaryParams size");

bool native_mtl4_tensor_layout(uint32_t rank,
                               const uint64_t *extents,
                               const uint64_t *elem_strides,
                               uint32_t element_bits,
                               NativeTensorGpuDescriptor &out_desc,
                               uint64_t &out_span);

bool native_mtl4_bind_tensor(NativeTensorGpuDescriptor &desc, uint64_t span,
                             uint64_t base_gpu_va, uint64_t buffer_bytes);

/* Build a row-major or explicit-stride 1-16D NativeTensorGpuDescriptor (fail-closed). */
bool native_mtl4_build_tensor_descriptor(uint32_t rank,
                                         const uint64_t *extents,
                                         const uint64_t *elem_strides, /* nullptr => tightly packed */
                                         uint32_t element_bits,        /* 4, 8, 16, or 32 */
                                         uint64_t base_gpu_va,
                                         uint64_t buffer_bytes,
                                         NativeTensorGpuDescriptor &out_desc);

/* Linear GPU-VA bump allocator backing Metal 4 MTL4CommandAllocator transient data. */
class NativeMtl4CommandAllocator {
public:
    NativeMtl4CommandAllocator() = default;
    bool init(uint64_t base_gpu_va, uint64_t capacity_bytes);
    void reset();
    bool allocate(uint64_t bytes, uint64_t alignment, uint64_t &out_gpu_va, uint64_t &out_offset);

    uint64_t base_gpu_va() const { return base_gpu_va_; }
    uint64_t capacity_bytes() const { return capacity_bytes_; }
    uint64_t used_bytes() const { return cursor_; }

private:
    uint64_t base_gpu_va_ = 0u;
    uint64_t capacity_bytes_ = 0u;
    uint64_t cursor_ = 0u;
};

/* Metal 4 argument table holding direct buffer/tensor GPU VAs for slots 0..30. */
class NativeMtl4ArgumentTable {
public:
    NativeMtl4ArgumentTable();
    void reset();
    bool set_address(uint32_t index, uint64_t gpu_va);
    uint64_t address_at(uint32_t index) const;
    uint32_t bound_mask() const { return bound_mask_; }
    std::vector<uint64_t> export_buffer_vas(uint32_t count) const;

private:
    uint64_t addrs_[kNativeMtl4MaxBindings] = {};
    uint32_t bound_mask_ = 0u;
};

/* Plan a 1-thread Class A mtl4_indirect_threads expansion dispatch (zero SPIR-V). */
struct NativeMtl4IndirectExpandPlan {
    std::string                     bundle_entry_name = "mtl4_indirect_threads";
    NativeMtl4IndirectThreadsParams params = {};
    uint32_t                        threads[3] = {1u, 1u, 1u};
    uint32_t                        groups[3] = {1u, 1u, 1u};
};

enum class Mtl4IndirectStatus : uint8_t {
    Ok               = 0u,
    InvalidArg       = 1u,
    NullBuffer       = 2u,
    MisalignedOffset = 3u,
    OutOfBounds      = 4u,
    InvalidCount     = 5u,
    InvalidStride    = 6u,
    UnsupportedMode  = 7u,
};

const char *native_mtl4_indirect_status_name(Mtl4IndirectStatus status);

/* Validate indirect buffer GPU VA, offset alignment, and overflow-safe bounds. */
Mtl4IndirectStatus native_mtl4_validate_indirect_dispatch_args(uint64_t buf_gpu_va,
                                                               uint64_t buf_length,
                                                               uint64_t offset,
                                                               uint64_t arg_bytes,
                                                               uint64_t alignment = 4u);

/* Validate Private GPU-written argument-summary buffer counts, stride, and bounds. */
Mtl4IndirectStatus native_mtl4_validate_arg_summary(uint64_t src_gpu_va,
                                                    uint64_t src_length,
                                                    uint64_t dst_gpu_va,
                                                    uint64_t dst_length,
                                                    uint32_t count,
                                                    uint32_t stride_dw,
                                                    uint32_t max_count,
                                                    NativeMtl4ArgSummaryParams &out_params);

/* Full bounds-checked planner for Metal 4 indirect threadgroups (12B) or threads (24B). */
Mtl4IndirectStatus native_mtl4_plan_indirect_dispatch(uint64_t src_gpu_va,
                                                      uint64_t src_length,
                                                      uint64_t offset,
                                                      uint64_t dst_cmd_va,
                                                      uint64_t dst_cmd_length,
                                                      const uint32_t local_override[3],
                                                      bool is_threads_indirect,
                                                      NativeMtl4IndirectExpandPlan &out_plan);

bool native_mtl4_plan_indirect_threads_expand(uint64_t src_args_va,
                                              uint64_t dst_cmd_va,
                                              const uint32_t local_override[3],
                                              NativeMtl4IndirectExpandPlan &out_plan);

/* CPU reference evaluation of mtl4_indirect_threads for unit & silicon parity checks. */
NativeGfx12DispatchIndirectCmd native_mtl4_eval_indirect_threads_ref(
    const NativeMtl4DispatchThreadsIndirectArgs &src,
    const uint32_t local_override[3]);

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_MTL4_H */
