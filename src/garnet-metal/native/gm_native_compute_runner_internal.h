/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_compute_runner_internal.h - Private NativeComputeRunner::Impl
 * layout and helpers shared between gm_native_compute_runner.cpp and
 * gm_native_compute_compile.cpp.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_RUNNER_INTERNAL_H
#define GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_RUNNER_INTERNAL_H

#include "gm_native_compute_runner.h"
#include "gm_native_mem.h"
#include "gm_mesa_aco_bridge.h"
#include "amd/common/ac_linux_drm.h"
#include "gm_native_gpu_wait.h"

namespace gm::native {

[[maybe_unused]] constexpr uint32_t kNativeRunnerIbRingSlots = kNativeComputeIbRingSlots;

static inline uint64_t align_up(uint64_t v, uint64_t a) {
    return (v + a - 1ull) & ~(a - 1ull);
}

static inline void cpu_store_fence() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_sfence();
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

struct NativeComputeRunner::Impl {
    ac_drm_device *drm_dev = nullptr;
    std::shared_ptr<ac_drm_device> device_owner;
    uint32_t drm_major = 0;
    uint32_t drm_minor = 0;
    uint32_t ctx_id = 0;
    bool has_ctx = false;
    bool glsl_types_held = false;
    struct radeon_info rad_info = {};
    nir_shader_compiler_options nir_opts = {};

    enum class SlotKind : uint8_t { Compute = 0, Sdma = 1 };
    NativeInFlightRing ib_ring{kNativeRunnerIbRingSlots};
    SlotKind slot_kinds[kNativeRunnerIbRingSlots] = {};
    DualTagRetiredSeq retired_compute;
    DualTagRetiredSeq retired_sdma;
    ComputeStageTableLru<16u> stage_table_lru;
    NativeTimelineBackendOps timeline_ops = {};
    std::unique_ptr<PureVramRecyclePool> recycle_pool;
    NativeCompiledKernel meta_copy_kernel;
    bool meta_copy_ready = false;
    NativeCompiledKernel meta_fill_kernel;
    bool meta_fill_ready = false;
    bool last_compute_used_umq = false;
#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
    NativeTimelineRoPage tl_ro_page;
#endif
};

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_RUNNER_INTERNAL_H */
