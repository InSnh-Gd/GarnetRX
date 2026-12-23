/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_mtl4_indirect.cpp - Host ASan+UBSan+LSan regression tests for
 * MTL4-002: indirect buffer bounds/alignment/overflow validation, Private GPU
 * argument-summary validation, threadgroups vs threads indirect expansion plan,
 * and CPU reference parity.
 */
#include "native/gm_native_mtl4.h"

#include <cstdint>
#include <cstdio>
#include <limits>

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

void test_indirect_args_validation() {
    constexpr uint64_t kVa = 0x100000ull;
    check(native_mtl4_validate_indirect_dispatch_args(kVa, 64u, 0u, 12u, 4u) ==
              Mtl4IndirectStatus::Ok,
          "valid 12B threadgroups indirect args");
    check(native_mtl4_validate_indirect_dispatch_args(kVa, 64u, 40u, 24u, 4u) ==
              Mtl4IndirectStatus::Ok,
          "valid 24B threads indirect args at exact tail");
    check(native_mtl4_validate_indirect_dispatch_args(0ull, 64u, 0u, 12u, 4u) ==
              Mtl4IndirectStatus::NullBuffer,
          "null VA rejected");
    check(native_mtl4_validate_indirect_dispatch_args(kVa, 64u, 2u, 12u, 4u) ==
              Mtl4IndirectStatus::MisalignedOffset,
          "unaligned offset rejected");
    check(native_mtl4_validate_indirect_dispatch_args(kVa + 2u, 64u, 0u, 12u, 4u) ==
              Mtl4IndirectStatus::MisalignedOffset,
          "unaligned base VA rejected");
    check(native_mtl4_validate_indirect_dispatch_args(kVa, 64u, 56u, 12u, 4u) ==
              Mtl4IndirectStatus::OutOfBounds,
          "OOB offset+12 rejected");
    check(native_mtl4_validate_indirect_dispatch_args(
              std::numeric_limits<uint64_t>::max() - 11u, 64u, 0u, 16u, 4u) ==
              Mtl4IndirectStatus::OutOfBounds,
          "VA wraparound rejected");
    check(native_mtl4_validate_indirect_dispatch_args(kVa, 64u, 0u, 12u, 3u) ==
              Mtl4IndirectStatus::InvalidArg,
          "non-power-of-two alignment rejected");
}

void test_arg_summary_validation() {
    NativeMtl4ArgSummaryParams params{};
    check(native_mtl4_validate_arg_summary(0x200000ull, 256u, 0x300000ull, 64u, 4u, 8u, 16u, params) ==
              Mtl4IndirectStatus::Ok,
          "valid arg_summary accepted");
    check(params.count == 4u && params.stride_dw == 8u, "arg_summary params populated");

    check(native_mtl4_validate_arg_summary(0x200000ull, 256u, 0x300000ull, 64u, 0u, 8u, 16u, params) ==
              Mtl4IndirectStatus::InvalidCount,
          "zero count rejected");
    check(native_mtl4_validate_arg_summary(0x200000ull, 256u, 0x300000ull, 64u, 17u, 8u, 16u, params) ==
              Mtl4IndirectStatus::InvalidCount,
          "count > max_count rejected");
    check(native_mtl4_validate_arg_summary(0x200000ull, 256u, 0x300000ull, 64u, 4u, 0u, 16u, params) ==
              Mtl4IndirectStatus::InvalidStride,
          "zero stride_dw rejected");
    check(native_mtl4_validate_arg_summary(0x200000ull, 120u, 0x300000ull, 64u, 4u, 8u, 16u, params) ==
              Mtl4IndirectStatus::OutOfBounds,
          "source buffer too small rejected");
    check(native_mtl4_validate_arg_summary(0x200000ull, 256u, 0x300000ull, 12u, 4u, 8u, 16u, params) ==
              Mtl4IndirectStatus::OutOfBounds,
          "destination buffer too small rejected");
    check(native_mtl4_validate_arg_summary(0x200000ull, 0xFFFFFFFFull, 0x300000ull, 0xFFFFFFFFull,
                                           0x40000000u, 8u, 0x80000000u, params) ==
              Mtl4IndirectStatus::OutOfBounds,
          "count * stride overflow rejected");
}

void test_indirect_dispatch_plan_and_ref() {
    NativeMtl4IndirectExpandPlan plan{};
    const uint32_t ov[3] = {64u, 1u, 1u};
    check(native_mtl4_plan_indirect_dispatch(0x400000ull, 64u, 16u, 0x500000ull, 16u, ov, true, plan) ==
              Mtl4IndirectStatus::Ok,
          "threads indirect plan valid");
    check(plan.bundle_entry_name == "mtl4_indirect_threads" &&
              plan.params.src_addr == 0x400010ull &&
              plan.params.dst_addr == 0x500000ull,
          "threads indirect plan addresses exact");
    check(native_mtl4_plan_indirect_dispatch(0x400000ull, 32u, 16u, 0x500000ull, 16u, ov, true, plan) ==
              Mtl4IndirectStatus::OutOfBounds,
          "threads indirect 24B OOB rejected");
    check(native_mtl4_plan_indirect_dispatch(0x400000ull, 64u, 16u, 0x500000ull, 8u, ov, true, plan) ==
              Mtl4IndirectStatus::OutOfBounds,
          "threads indirect dst < 12B rejected");
    check(native_mtl4_plan_indirect_dispatch(0x400000ull, 32u, 16u, 0ull, 0u, nullptr, false, plan) ==
              Mtl4IndirectStatus::Ok &&
              plan.params.src_addr == 0x400010ull,
          "threadgroups indirect 12B valid without dst expand buffer");

    NativeMtl4DispatchThreadsIndirectArgs args{};
    args.threads_per_grid[0] = 130u;
    args.threads_per_grid[1] = 1u;
    args.threads_per_grid[2] = 0u;
    args.threads_per_threadgroup[0] = 32u;
    args.threads_per_threadgroup[1] = 1u;
    args.threads_per_threadgroup[2] = 1u;
    const NativeGfx12DispatchIndirectCmd cmd = native_mtl4_eval_indirect_threads_ref(args, ov);
    check(cmd.groups_x == 3u && cmd.groups_y == 1u && cmd.groups_z == 0u,
          "indirect threads CPU oracle ceiling division with override");
}

} // namespace

int main() {
    test_indirect_args_validation();
    test_arg_summary_validation();
    test_indirect_dispatch_plan_and_ref();
    std::printf("test_native_m3_mtl4_indirect: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
