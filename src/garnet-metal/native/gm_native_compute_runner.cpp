/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_compute_runner.cpp - Pure-native macOS GFX12 compute and blit
 * runtime over Mesa 27 ac_darwin_* (Garnet.kext MES 12.1 UMQ) and
 * NativeMetal-AMD (AIR -> NIR -> ACO).
 */
#include "gm_native_compute_runner.h"
#include "gm_native_dynlib_pure.h"
#include "gm_native_counter_pure.h"
#include "gm_native_hybrid_blit.h"
#include "gm_native_mem.h"
#include "gm_native_nir_bundle.h"
/* Lock exact Mesa preprocessor ABI macros before including any Mesa header. */
#include "gm_mesa_aco_bridge.h"
#include "gm_nir_meta_compute.h"
#include "gm_air_metadata.h"
#include "gm_air_to_nir.h"
#include "gm_native_air_link.h"
#include "gm_bitcode_reader.h"
#include "gm_mtlb_parser.h"
#include "amd/common/ac_linux_drm.h"
#include "amd/common/ac_shader_util.h"
#include "gm_native_gpu_profile.h"
#include "gm_native_gpu_wait.h"
#ifdef HAVE_AMDGPU_DARWIN
#include "amd/common/darwin/ac_darwin_drm.h"
#include "amd/common/darwin/ac_darwin_kext.h"
#include "gm_native_compute_sdma_helpers.h"
#ifndef GARNET_RUNNER_SHUTDOWN_STUBS_CORE_H
#include "compiler/glsl_types.h"
#include "compiler/nir/nir_builder.h"
#endif
#endif
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
namespace gm::native {
namespace {
[[maybe_unused]] constexpr uint64_t kCodeHeapBytes = kNativeComputeCodeHeapBytes; /* 32 MiB executable VRAM code heap */
[[maybe_unused]] constexpr uint32_t kIbRingSlots = kNativeComputeIbRingSlots;     /* 32 in-flight IB + stage-table slots */
[[maybe_unused]] constexpr uint64_t kIbSlotBytes = 128ull * 1024ull;            /* 128 KiB per compute/SDMA IB slot */
[[maybe_unused]] constexpr uint64_t kIbBytes = kIbSlotBytes * kIbRingSlots;     /* 1 MiB total GTT IB ring */
[[maybe_unused]] constexpr uint64_t kStageTableSlotStride = 512ull;             /* 448B table (grid/wg/local size) + pad */
[[maybe_unused]] constexpr uint32_t kMaxStageTableSlots = 256u;
[[maybe_unused]] constexpr uint64_t kStageTableSliceBytes = kStageTableSlotStride * kMaxStageTableSlots;
[[maybe_unused]] constexpr uint64_t kStageTableBytes = kStageTableSliceBytes * kIbRingSlots;
[[maybe_unused]] constexpr uint32_t kNumWorkgroupsOffsetInSlot = 416u;
[[maybe_unused]] constexpr uint64_t kAcdSeqRingUmq = 1ull << 59; /* Matches ac_darwin_umq.h ACD_SEQ_RING_UMQ */
[[maybe_unused]] constexpr uint64_t kShutdownDrainTimeoutNs = 2000000000ull;
#ifdef HAVE_AMDGPU_DARWIN
extern "C" struct acd_kext *ac_drm_darwin_kext(struct ac_drm_device *dev, uint32_t *abi_minor);
extern "C" uint64_t ac_drm_darwin_peek_retired_seqno(struct ac_drm_device *dev, uint32_t hw_ip_type);
#endif
inline uint64_t align_up(uint64_t v, uint64_t a) {
    return (v + a - 1ull) & ~(a - 1ull);
}
inline void cpu_store_fence() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_sfence();
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}
[[maybe_unused]] inline void cpu_full_fence() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_mfence();
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}
} // namespace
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
    NativeInFlightRing ib_ring{kIbRingSlots};
    SlotKind slot_kinds[kIbRingSlots] = {};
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
NativeComputeRunner::NativeComputeRunner() : impl_(new Impl()) {}

NativeComputeRunner::~NativeComputeRunner() {
    shutdown();
    delete impl_;
    impl_ = nullptr;
}

const struct radeon_info *NativeComputeRunner::radeon_info() const {
    return (initialized_ && impl_) ? &impl_->rad_info : nullptr;
}

bool NativeComputeRunner::device_has_gfx12_dcc() const {
#ifdef HAVE_AMDGPU_DARWIN
    if (!initialized_ || !impl_) {
        return false;
    }
    return compute_radeon_has_gfx12_dcc(
        impl_->rad_info.gfx_level == GFX12,
        impl_->rad_info.drm_minor,
        impl_->rad_info.gfx12_supports_dcc_write_compress_disable);
#else
    return false;
#endif
}

bool NativeComputeRunner::alloc_internal_bo(uint64_t size_bytes,
                                            uint32_t heap_domain,
                                            uint64_t vm_flags,
                                            uint64_t alignment,
                                            bool cpu_map,
                                            NativeBuffer &out_buf,
                                            std::string &out_error,
                                            uint64_t bo_create_flags) {
#ifndef HAVE_AMDGPU_DARWIN
    (void)size_bytes;
    (void)heap_domain;
    (void)vm_flags;
    (void)alignment;
    (void)cpu_map;
    (void)out_buf;
    (void)bo_create_flags;
    out_error = "ac_darwin_* runtime is only available on macOS builds";
    return false;
#else
    out_buf = {};
    const uint64_t aligned_align = std::max(alignment, kPageBytes);
    const uint64_t aligned_size = align_up(std::max(size_bytes, kPageBytes), kPageBytes);
    if (aligned_size > kMaxSingleAllocBytes && !cpu_map && heap_domain == AMDGPU_GEM_DOMAIN_VRAM) {
        LargeBuffer large;
        if (!alloc_large_buffer(impl_->drm_dev, aligned_size, aligned_align, vm_flags, large, out_error))
            return false;
        out_buf.gpu_va = large.gpu_va;
        out_buf.size = aligned_size;
        out_buf.is_vram = true;
        large_buffers_[large.gpu_va] = std::move(large);
        live_ranges_.add(out_buf.gpu_va, aligned_size);
        return true;
    }

    struct amdgpu_bo_alloc_request req = {};
    req.alloc_size = aligned_size;
    req.phys_alignment = aligned_align;
    req.preferred_heap = heap_domain;
    req.flags = bo_create_flags;
    if (cpu_map)
        req.flags |= AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED;

    ac_drm_bo bo = {};
    int r = ac_drm_bo_alloc(impl_->drm_dev, &req, &bo);
    if (r != 0) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "ac_drm_bo_alloc(size=%llu, heap=0x%x) failed: %d",
                      (unsigned long long)aligned_size, heap_domain, r);
        out_error = msg;
        return false;
    }

    uint32_t kms_handle = 0;
    r = ac_drm_bo_export(impl_->drm_dev, bo, amdgpu_bo_handle_type_kms, &kms_handle);
    if (r != 0 || kms_handle == 0) {
        ac_drm_bo_free(impl_->drm_dev, bo);
        out_error = "ac_drm_bo_export(kms) failed";
        return false;
    }

    uint64_t gpu_va = 0;
    amdgpu_va_handle va_handle = nullptr;
    r = ac_drm_va_range_alloc(impl_->drm_dev, amdgpu_gpu_va_range_general,
                              aligned_size, preferred_gpu_va_alignment(aligned_size, aligned_align), 0ull, &gpu_va, &va_handle, 0ull);
    if (r != 0 || gpu_va == 0ull) {
        ac_drm_bo_free(impl_->drm_dev, bo);
        out_error = "ac_drm_va_range_alloc failed";
        return false;
    }

    r = ac_drm_bo_va_op_raw(impl_->drm_dev, kms_handle, 0ull, aligned_size,
                            gpu_va, vm_flags, AMDGPU_VA_OP_MAP);
    if (r != 0) {
        ac_drm_va_range_free(va_handle);
        ac_drm_bo_free(impl_->drm_dev, bo);
        char msg[128];
        std::snprintf(msg, sizeof(msg), "ac_drm_bo_va_op_raw(MAP va=0x%llx) failed: %d",
                      (unsigned long long)gpu_va, r);
        out_error = msg;
        return false;
    }

    void *cpu = nullptr;
    if (cpu_map) {
        r = ac_drm_bo_cpu_map(impl_->drm_dev, bo, &cpu);
        if (r != 0 || !cpu) {
            ac_drm_bo_va_op_raw(impl_->drm_dev, kms_handle, 0ull, aligned_size,
                                gpu_va, 0ull, AMDGPU_VA_OP_UNMAP);
            ac_drm_va_range_free(va_handle);
            ac_drm_bo_free(impl_->drm_dev, bo);
            out_error = "ac_drm_bo_cpu_map failed";
            return false;
        }
    }

    out_buf.gpu_va = gpu_va;
    out_buf.size = aligned_size;
    out_buf.cpu = cpu;
    out_buf.kms_handle = kms_handle;
    out_buf.bo_opaque = bo.abo;
    out_buf.va_opaque = va_handle;
    out_buf.is_vram = (heap_domain == AMDGPU_GEM_DOMAIN_VRAM);
    out_buf.has_gfx12_dcc =
        out_buf.is_vram && !cpu_map &&
        ((req.flags & AMDGPU_GEM_CREATE_GFX12_DCC) != 0ull) &&
        ((req.flags & AMDGPU_GEM_CREATE_NO_CPU_ACCESS) != 0ull);
    live_ranges_.add(gpu_va, aligned_size);
    return true;
#endif
}

void NativeComputeRunner::free_internal_bo(NativeBuffer &buf) {
#ifdef HAVE_AMDGPU_DARWIN
    if (!impl_ || !impl_->drm_dev) {
        buf = {};
        return;
    }
    if (auto it = large_buffers_.find(buf.gpu_va); it != large_buffers_.end() && !buf.kms_handle) {
        live_ranges_.remove(buf.gpu_va);
        free_large_buffer(impl_->drm_dev, it->second);
        large_buffers_.erase(it);
        buf = {};
        return;
    }
    ac_drm_bo bo = {};
    bo.abo = static_cast<amdgpu_bo_handle>(buf.bo_opaque);
    if (buf.cpu && bo.abo && !buf.is_host_import) {
        ac_drm_bo_cpu_unmap(impl_->drm_dev, bo);
    }
    const uint64_t unmap_va = (buf.mapped_va != 0ull) ? buf.mapped_va : buf.gpu_va;
    const uint64_t unmap_size = (buf.mapped_size != 0ull) ? buf.mapped_size : buf.size;
    live_ranges_.remove(unmap_va);
    if (buf.kms_handle && unmap_va && unmap_size) {
        ac_drm_bo_va_op_raw(impl_->drm_dev, buf.kms_handle, 0ull, unmap_size,
                            unmap_va, 0ull, AMDGPU_VA_OP_UNMAP);
    }
    if (buf.va_opaque) {
        ac_drm_va_range_free(static_cast<amdgpu_va_handle>(buf.va_opaque));
    }
    if (bo.abo) {
        ac_drm_bo_free(impl_->drm_dev, bo);
    }
#endif
    buf = {};
}

bool NativeComputeRunner::init(std::string &out_error) {
#ifndef HAVE_AMDGPU_DARWIN
    out_error = "NativeComputeRunner::init requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (initialized_)
        return true;

    glsl_type_singleton_init_or_ref();
    impl_->glsl_types_held = true;

    impl_->drm_dev = nullptr;
    int r = ac_drm_device_initialize(-1, false, &impl_->drm_major, &impl_->drm_minor,
                                     &impl_->drm_dev);
    if (r != 0 || !impl_->drm_dev) {
        /* Mesa ac_linux_drm.c frees *dev without clearing *dev on failure; never keep or
         * pass the dangling pointer to ac_drm_device_deinitialize(). */
        impl_->drm_dev = nullptr;
        char msg[128];
        std::snprintf(msg, sizeof(msg), "ac_drm_device_initialize failed: %d", r);
        out_error = msg;
        shutdown();
        return false;
    }

    impl_->device_owner.reset(impl_->drm_dev, ac_drm_device_deinitialize);
    std::memset(&impl_->rad_info, 0, sizeof(impl_->rad_info));
    impl_->rad_info.drm_major = impl_->drm_major;
    impl_->rad_info.drm_minor = impl_->drm_minor;
    impl_->rad_info.is_virtio = false;
    if (!ac_query_gpu_info(-1, impl_->drm_dev, &impl_->rad_info, false, false)) {
        out_error = "ac_query_gpu_info failed";
        shutdown();
        return false;
    }
    if (impl_->rad_info.gfx_level != GFX12) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "expected GFX12 GPU, got gfx_level=%d",
                      (int)impl_->rad_info.gfx_level);
        out_error = msg;
        shutdown();
        return false;
    }

    impl_->nir_opts = {};
    ac_nir_set_options(&impl_->rad_info.compiler_info, false, &impl_->nir_opts);
    impl_->nir_opts.max_unroll_iterations = 32; impl_->nir_opts.max_unroll_iterations_aggressive = 128;
    impl_->nir_opts.lower_doubles_options = static_cast<nir_lower_doubles_options>(impl_->nir_opts.lower_doubles_options | nir_lower_drcp | nir_lower_dsqrt | nir_lower_drsq | nir_lower_ddiv);

    gpu_profile_ = gpu_profile_from_radeon_info(impl_->rad_info);
    marketing_name_ = impl_->rad_info.marketing_name;

    r = ac_drm_cs_ctx_create2(impl_->drm_dev, AMDGPU_CTX_PRIORITY_NORMAL, &impl_->ctx_id);
    if (r != 0) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "ac_drm_cs_ctx_create2 failed: %d", r);
        out_error = msg;
        shutdown();
        return false;
    }
    impl_->has_ctx = true;

    /* 1. Executable VRAM code heap (MTYPE_UC so CPU uploads are immediately coherent). */
    const uint64_t code_vm_flags =
        AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE |
        AMDGPU_VM_PAGE_EXECUTABLE | AMDGPU_VM_MTYPE_UC;
    if (!alloc_internal_bo(kCodeHeapBytes, AMDGPU_GEM_DOMAIN_VRAM, code_vm_flags,
                           kPageBytes, true, code_heap_bo_, out_error)) {
        shutdown();
        return false;
    }
    code_heap_cursor_ = 0;

    /* 2. Global zero-page BO bound to every unused Stage Binding Table slot (never 0x0 BDA). */
    const uint64_t zero_vm_flags =
        AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE | AMDGPU_VM_MTYPE_NC;
    if (!alloc_internal_bo(kPageBytes, AMDGPU_GEM_DOMAIN_GTT, zero_vm_flags,
                           kPageBytes, true, zero_page_bo_, out_error)) {
        shutdown();
        return false;
    }
    std::memset(zero_page_bo_.cpu, 0, static_cast<size_t>(zero_page_bo_.size));

    /* Border colors of samplers, uncached because the CPU adds entries between submissions. */
    if (!alloc_internal_bo(kBorderColorTableBytes, AMDGPU_GEM_DOMAIN_GTT,
                           AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_MTYPE_UC, kPageBytes, true,
                           border_color_bo_, out_error)) {
        shutdown();
        return false;
    }
    std::memset(border_color_bo_.cpu, 0, static_cast<size_t>(border_color_bo_.size));
    border_colors_ = std::make_shared<BorderColorTable>(border_color_bo_.cpu);

    /* 3. Compute IB BO (must have EXECUTABLE PTEs for GFX12 UTCL2 MEC fetch). */
    const uint64_t ib_vm_flags =
        AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE |
        AMDGPU_VM_PAGE_EXECUTABLE | AMDGPU_VM_MTYPE_UC;
    if (!alloc_internal_bo(kIbBytes, AMDGPU_GEM_DOMAIN_GTT, ib_vm_flags,
                           kPageBytes, true, ib_bo_, out_error)) {
        shutdown();
        return false;
    }

    /* 4. Per-dispatch Stage Binding Table ring BO (CPU-written, uncached for immediate visibility). */
    const uint64_t tbl_vm_flags =
        AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE | AMDGPU_VM_MTYPE_UC;
    if (!alloc_internal_bo(kStageTableBytes, AMDGPU_GEM_DOMAIN_GTT, tbl_vm_flags,
                           kPageBytes, true, stage_table_bo_, out_error)) {
        shutdown();
        return false;
    }

    cpu_full_fence();
    retired_scratch_bos_.clear();
    deferred_buffers_.clear();
    impl_->ib_ring.reset(kIbRingSlots);
    for (uint32_t i = 0u; i < kIbRingSlots; ++i) {
        impl_->slot_kinds[i] = Impl::SlotKind::Compute;
    }
    impl_->retired_compute.reset();
    impl_->retired_sdma.reset();
#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
    if (struct acd_kext *k = ac_drm_darwin_kext(impl_->drm_dev, nullptr)) {
        impl_->timeline_ops = make_darwin_timeline_backend(k);
        (void)impl_->tl_ro_page.attach(impl_->timeline_ops);
    }
#endif
    initialized_ = true;
    {
        NativeMemBackendOps pool_ops{};
        pool_ops.ctx = this;
        pool_ops.alloc_bo = [](void *ctx, uint64_t size_bytes, uint64_t alignment,
                               MemDomain domain, uint64_t vm_flags, bool cpu_map,
                               NativeBo *out_bo, std::string *out_err) -> bool {
            auto *self = static_cast<NativeComputeRunner *>(ctx);
            const uint32_t heap = (domain == MemDomain::Vram)
                                      ? AMDGPU_GEM_DOMAIN_VRAM : AMDGPU_GEM_DOMAIN_GTT;
            const uint64_t alloc_flags =
                (domain == MemDomain::Vram && !cpu_map) ? AMDGPU_GEM_CREATE_NO_CPU_ACCESS : 0ull;
            NativeBuffer nb{};
            std::string err;
            if (!self->alloc_internal_bo(size_bytes, heap, vm_flags, alignment, cpu_map,
                                         nb, err, alloc_flags)) {
                if (out_err) *out_err = err;
                return false;
            }
            *out_bo = {};
            out_bo->gpu_va = nb.gpu_va;
            out_bo->size = nb.size;
            out_bo->cpu = nb.cpu;
            out_bo->kms_handle = nb.kms_handle;
            out_bo->bo_opaque = nb.bo_opaque;
            out_bo->va_opaque = nb.va_opaque;
            out_bo->domain = domain;
            out_bo->vm_flags = vm_flags;
            out_bo->cpu_mapped = cpu_map;
            out_bo->zeroed = true;
            return true;
        };
        pool_ops.free_bo = [](void *ctx, NativeBo *bo) {
            auto *self = static_cast<NativeComputeRunner *>(ctx);
            NativeBuffer nb{};
            nb.gpu_va = bo->gpu_va;
            nb.size = bo->size;
            nb.cpu = bo->cpu;
            nb.kms_handle = bo->kms_handle;
            nb.bo_opaque = bo->bo_opaque;
            nb.va_opaque = bo->va_opaque;
            nb.is_vram = (bo->domain == MemDomain::Vram);
            nb.mapped_va = bo->gpu_va;
            nb.mapped_size = bo->size;
            self->free_internal_bo(nb);
            *bo = {};
        };
        pool_ops.zero_bo = [](void *ctx, NativeBo *bo) -> bool {
            if (!bo || bo->size == 0ull) return false;
            if (bo->cpu) {
                std::memset(bo->cpu, 0, static_cast<size_t>(bo->size));
                cpu_store_fence();
                return true;
            }
            if (bo->domain != MemDomain::Vram || bo->gpu_va == 0ull || (bo->size & 3ull) != 0ull)
                return false;
            auto *self = static_cast<NativeComputeRunner *>(ctx);
            NativeSdmaFillSpec fill{};
            fill.dst_va = bo->gpu_va;
            fill.byte_count = bo->size;
            fill.u32_value = 0u;
            /* Use Compute buffer_fill so desktop BO zeroing never consumes OS-wide SDMA slots. */
            const NativeSubmitResult sr = self->run_compute_const_fills({fill});
            return sr.ok;
        };
        impl_->recycle_pool = std::make_unique<PureVramRecyclePool>(
            pool_ops, kDefaultVramRecycleCap,
            default_gtt_recycle_cap(native_process_is_window_server()));
    }
    return true;
#endif
}

void NativeComputeRunner::shutdown() {
#ifdef HAVE_AMDGPU_DARWIN
    if (initialized_ && impl_) {
        std::string drain_err;
        (void)drain_queue_for_scratch(kShutdownDrainTimeoutNs, drain_err);
    }
#if defined(__APPLE__)
    if (impl_) {
        impl_->tl_ro_page.detach();
    }
#endif
    if (impl_) {
        impl_->timeline_ops = {};
        impl_->ib_ring.reset(kIbRingSlots);
        impl_->retired_compute.reset();
        impl_->retired_sdma.reset();
        impl_->meta_copy_kernel = {};
        impl_->meta_copy_ready = false;
        impl_->meta_fill_kernel = {};
        impl_->meta_fill_ready = false;
    }
    free_internal_bo(scratch_bo_);
    scratch_bytes_per_wave_ = 0;
    scratch_tmpring_size_ = 0;
    for (auto &retired : retired_scratch_bos_)
        free_internal_bo(retired.buf);
    retired_scratch_bos_.clear();
    for (auto &deferred : deferred_buffers_) {
        NativeBuffer b = deferred.buf;
        free_buffer(b);
    }
    deferred_buffers_.clear();
    if (impl_ && impl_->recycle_pool) {
        impl_->recycle_pool->flush_all();
        impl_->recycle_pool.reset();
    }

    free_internal_bo(stage_table_bo_);
    free_internal_bo(ib_bo_);
    if (border_colors_) border_colors_->detach();
    border_colors_.reset();
    free_internal_bo(border_color_bo_);
    free_internal_bo(zero_page_bo_);
    free_internal_bo(code_heap_bo_);
    code_heap_cursor_ = 0;

    if (impl_) {
        if (impl_->drm_dev && impl_->has_ctx) {
            ac_drm_cs_ctx_free(impl_->drm_dev, impl_->ctx_id);
        }
        impl_->has_ctx = false;
        impl_->ctx_id = 0;
        if (impl_->drm_dev) {
            impl_->drm_dev = nullptr;
            impl_->device_owner.reset();
        }
        if (impl_->glsl_types_held) {
            impl_->glsl_types_held = false;
            glsl_type_singleton_decref();
        }
    }
#endif
    gpu_profile_ = {};
    marketing_name_.clear();
    initialized_ = false;
}

std::shared_ptr<const NativeSparseVa>
NativeComputeRunner::reserve_sparse_va(uint64_t size, std::string &out_error) {
    constexpr uint64_t max_span = 1ull << 47;
    if (!initialized_ || !size || size >= max_span || size % kTiled64KAlignBytes) {
        out_error = "sparse VA requires an initialized runner and a 64 KiB aligned layout";
        return {};
    }
#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
    if (!ac_drm_darwin_has_vm_prt(impl_->drm_dev)) {
        out_error = "kernel does not advertise VM PRT";
        return {};
    }

    // The VA handle refers to Mesa's device-owned allocator even after runner shutdown.
    struct Reservation final : NativeSparseVa {
        std::shared_ptr<ac_drm_device> device;
        amdgpu_va_handle handle = nullptr;
        ~Reservation() {
            if (handle) ac_drm_va_range_free(handle);
        }
    };
    auto range = std::make_shared<Reservation>();
    range->device = impl_->device_owner;
    range->size = size;
    const int rc = ac_drm_va_range_alloc(impl_->drm_dev, amdgpu_gpu_va_range_general,
                                         size, kTiled64KAlignBytes, 0, &range->gpu_va,
                                         &range->handle, 0);
    if (rc != 0 || !range->handle) {
        out_error = "sparse VA allocation failed: " + std::to_string(rc);
        return {};
    }
    const uint64_t base = range->gpu_va;
    if (!base || base % kTiled64KAlignBytes || base > UINT64_MAX - size ||
        !is_canonical_gpu_va(base) || !is_canonical_gpu_va(base + size - 1)) {
        out_error = "invalid sparse VA range returned by Mesa";
        return {};
    }
    return range;
#else
    out_error = "sparse VA requires the Darwin runtime";
    return {};
#endif
}

bool NativeComputeRunner::alloc_buffer(uint64_t size_bytes,
                                       bool prefer_vram,
                                       NativeBuffer &out_buf,
                                       std::string &out_error,
                                       uint64_t owner_id,
                                       bool mtype_uc) {
    return alloc_buffer_aligned(size_bytes, prefer_vram, kPageBytes, out_buf, out_error, owner_id, mtype_uc);
}

bool NativeComputeRunner::alloc_buffer_aligned(uint64_t size_bytes,
                                               bool prefer_vram,
                                               uint64_t alignment,
                                               NativeBuffer &out_buf,
                                               std::string &out_error,
                                               uint64_t owner_id,
                                               bool mtype_uc) {
    out_buf = {};
    if (!initialized_) {
        out_error = "runner is not initialized";
        return false;
    }
    const uint64_t eff_align = std::max<uint64_t>(alignment, kPageBytes);
    if ((eff_align & (eff_align - 1ull)) != 0ull) {
        out_error = "buffer alignment must be a power of two";
        return false;
    }
    const uint64_t vm_flags =
        AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE |
        (mtype_uc ? AMDGPU_VM_MTYPE_UC : AMDGPU_VM_MTYPE_NC);
    if (!mtype_uc && impl_ && impl_->recycle_pool && size_bytes > 0ull && size_bytes <= kMaxRecycleBlockBytes) {
        NativeBo bo{};
        const MemDomain primary = prefer_vram ? MemDomain::Vram : MemDomain::Gtt;
        bool ok = impl_->recycle_pool->acquire(
            size_bytes, eff_align, primary, vm_flags, true, owner_id, false, bo, nullptr, out_error);
        if (!ok && prefer_vram) {
            ok = impl_->recycle_pool->acquire(
                size_bytes, eff_align, MemDomain::Gtt, vm_flags, true, owner_id, false, bo, nullptr, out_error);
        }
        if (!ok) return false;
        out_buf.gpu_va = bo.gpu_va;
        out_buf.mapped_va = bo.gpu_va;
        out_buf.mapped_size = bo.size;
        out_buf.size = bo.size;
        out_buf.cpu = bo.cpu;
        out_buf.kms_handle = bo.kms_handle;
        out_buf.bo_opaque = bo.bo_opaque;
        out_buf.va_opaque = bo.va_opaque;
        out_buf.is_vram = (bo.domain == MemDomain::Vram);
        out_buf.is_pool_eligible = true;
        live_ranges_.add(bo.gpu_va, bo.size);
        out_buf.owner_id = owner_id;
        out_buf.vm_flags = vm_flags;
        return true;
    }
    const uint32_t heap = prefer_vram ? AMDGPU_GEM_DOMAIN_VRAM : AMDGPU_GEM_DOMAIN_GTT;
    if (!alloc_internal_bo(size_bytes, heap, vm_flags, eff_align, true, out_buf, out_error)) {
        if (prefer_vram) {
            if (!alloc_internal_bo(size_bytes, AMDGPU_GEM_DOMAIN_GTT, vm_flags,
                                   eff_align, true, out_buf, out_error)) {
                return false;
            }
            return true;
        }
        return false;
    }
    return true;
}

bool NativeComputeRunner::alloc_exec_buffer(uint64_t size_bytes,
                                            bool prefer_vram,
                                            NativeBuffer &out_buf,
                                            std::string &out_error) {
    out_buf = {};
    if (!initialized_) {
        out_error = "runner is not initialized";
        return false;
    }
    const uint32_t heap = prefer_vram ? AMDGPU_GEM_DOMAIN_VRAM : AMDGPU_GEM_DOMAIN_GTT;
    const uint64_t vm_flags =
        AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE |
        AMDGPU_VM_PAGE_EXECUTABLE | AMDGPU_VM_MTYPE_UC;
    if (!alloc_internal_bo(size_bytes, heap, vm_flags, kPageBytes, true, out_buf, out_error)) {
        if (prefer_vram) {
            if (!alloc_internal_bo(size_bytes, AMDGPU_GEM_DOMAIN_GTT, vm_flags,
                                   kPageBytes, true, out_buf, out_error)) {
                return false;
            }
            out_buf.is_executable = true;
            return true;
        }
        return false;
    }
    out_buf.is_executable = true;
    return true;
}

bool NativeComputeRunner::alloc_private_buffer(uint64_t size_bytes,
                                               NativeBuffer &out_buf,
                                               std::string &out_error,
                                               uint64_t owner_id) {
    return alloc_private_buffer_aligned(size_bytes, kPageBytes, out_buf, out_error, false, owner_id);
}
bool NativeComputeRunner::alloc_private_buffer_aligned(uint64_t size_bytes,
                                                       uint64_t alignment,
                                                       NativeBuffer &out_buf,
                                                       std::string &out_error,
                                                       bool allow_dcc,
                                                       uint64_t owner_id) {
    out_buf = {};
    if (!initialized_) {
        out_error = "runner is not initialized";
        return false;
    }
    const uint64_t eff_align = std::max<uint64_t>(alignment, kPageBytes);
    if ((eff_align & (eff_align - 1ull)) != 0ull) {
        out_error = "private buffer alignment must be a power of two";
        return false;
    }
    const uint64_t vm_flags =
        AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE | AMDGPU_VM_MTYPE_NC;
    /* Reap safe cold-boot BOs and retry transient private-VRAM misses. */
    reclaim_retired_scratch_bos();
    reclaim_deferred_buffers();
    const PrivateTextureDccPlan dcc_plan = plan_private_texture_dcc_alloc(
        true, false, allow_dcc, device_has_gfx12_dcc(), false, size_bytes, eff_align);
    if (dcc_plan.allow_dcc) {
        const uint64_t dcc_flags = AMDGPU_GEM_CREATE_NO_CPU_ACCESS | AMDGPU_GEM_CREATE_GFX12_DCC;
        if (alloc_internal_bo(dcc_plan.alloc_size, AMDGPU_GEM_DOMAIN_VRAM, vm_flags,
                              dcc_plan.alignment, false, out_buf, out_error, dcc_flags)) {
            return true;
        }
        const std::string dcc_error = out_error;
        reclaim_retired_scratch_bos();
        reclaim_deferred_buffers();
        flush_recycle_pool();
        if (alloc_internal_bo(dcc_plan.alloc_size, AMDGPU_GEM_DOMAIN_VRAM, vm_flags,
                              dcc_plan.alignment, false, out_buf, out_error, dcc_flags)) {
            return true;
        }
        if (out_error.empty()) out_error = dcc_error;
    }
    if (impl_ && impl_->recycle_pool && size_bytes > 0ull && size_bytes <= kMaxRecycleBlockBytes) {
        NativeBo bo{};
        bool ok = impl_->recycle_pool->acquire(
            size_bytes, eff_align, MemDomain::Vram, vm_flags, false, owner_id, true, bo, nullptr, out_error);
        if (!ok) {
            const std::string pool_error = out_error;
            reclaim_retired_scratch_bos();
            reclaim_deferred_buffers();
            flush_recycle_pool();
            ok = impl_->recycle_pool->acquire(
                size_bytes, eff_align, MemDomain::Vram, vm_flags, false, owner_id, true, bo, nullptr, out_error);
            if (!ok) {
                if (out_error.empty()) out_error = pool_error;
                return false;
            }
        }
        out_buf.gpu_va = bo.gpu_va;
        out_buf.mapped_va = bo.gpu_va;
        out_buf.mapped_size = bo.size;
        out_buf.size = bo.size;
        out_buf.cpu = nullptr;
        out_buf.kms_handle = bo.kms_handle;
        out_buf.bo_opaque = bo.bo_opaque;
        out_buf.va_opaque = bo.va_opaque;
        out_buf.is_vram = (bo.domain == MemDomain::Vram);
        out_buf.is_pool_eligible = true;
        live_ranges_.add(bo.gpu_va, bo.size);
        out_buf.owner_id = owner_id;
        out_buf.vm_flags = vm_flags;
        return true;
    }
    /* Non-DCC or clean fallback: never set AMDGPU_GEM_CREATE_GFX12_DCC on non-DCC/GTT BOs. */
    return alloc_internal_bo(size_bytes, AMDGPU_GEM_DOMAIN_VRAM, vm_flags,
                             eff_align, false, out_buf, out_error,
                             AMDGPU_GEM_CREATE_NO_CPU_ACCESS);
}

RecyclePoolStats NativeComputeRunner::recycle_pool_stats() const {
    if (impl_ && impl_->recycle_pool) {
        return impl_->recycle_pool->stats();
    }
    return RecyclePoolStats{};
}

void NativeComputeRunner::flush_recycle_pool() {
    if (impl_ && impl_->recycle_pool) {
        impl_->recycle_pool->flush_all();
    }
}

bool NativeComputeRunner::import_host_buffer(void *user_ptr,
                                             uint64_t size_bytes,
                                             bool read_only,
                                             NativeBuffer &out_buf,
                                             std::string &out_error) {
    out_buf = {};
    if (!initialized_) {
        out_error = "runner is not initialized";
        return false;
    }
    HostImportSpanPlan span{};
    if (!plan_host_import_subpage_span(
            user_ptr, size_bytes, kPageBytes, kMaxHostImportSpanBytes, span, out_error)) {
        return false;
    }
#ifndef HAVE_AMDGPU_DARWIN
    (void)read_only;
    out_error = "import_host_buffer requires Darwin runtime with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (!ac_drm_darwin_has_userptr(impl_->drm_dev)) {
        out_error = "UNSUPPORTED: kernel does not advertise BoImportHost (has_userptr)";
        return false;
    }
    ac_drm_bo bo = {};
    void *const page_ptr = reinterpret_cast<void *>(static_cast<uintptr_t>(span.page_base));
    const int rc = ac_drm_create_bo_from_user_mem(impl_->drm_dev, page_ptr, span.page_span, &bo);
    if (rc != 0 || !bo.abo) {
        out_error = "ac_drm_create_bo_from_user_mem failed: " + std::to_string(rc);
        return false;
    }
    uint32_t kms_handle = 0u;
    if (ac_drm_bo_export(impl_->drm_dev, bo, amdgpu_bo_handle_type_kms, &kms_handle) != 0 ||
        kms_handle == 0u) {
        ac_drm_bo_free(impl_->drm_dev, bo);
        out_error = "ac_drm_bo_export(kms) failed for host_import BO";
        return false;
    }
    uint64_t base_gpu_va = 0ull;
    amdgpu_va_handle va_handle = nullptr;
    if (ac_drm_va_range_alloc(impl_->drm_dev, amdgpu_gpu_va_range_general,
                              span.page_span, preferred_gpu_va_alignment(span.page_span, kPageBytes), 0ull, &base_gpu_va, &va_handle, 0u) != 0 ||
        !va_handle || base_gpu_va == 0ull) {
        ac_drm_bo_free(impl_->drm_dev, bo);
        out_error = "ac_drm_va_range_alloc failed for host_import BO";
        return false;
    }
    const uint64_t abs_vm_flags = compute_host_import_vm_flags(kVmFlagMtypeNc, read_only);
    const uint64_t vm_flags =
        ((abs_vm_flags & kVmFlagReadable) ? AMDGPU_VM_PAGE_READABLE : 0ull) |
        ((abs_vm_flags & kVmFlagWriteable) ? AMDGPU_VM_PAGE_WRITEABLE : 0ull) |
        AMDGPU_VM_MTYPE_NC;
    if (ac_drm_bo_va_op_raw(impl_->drm_dev, kms_handle, 0ull, span.page_span,
                            base_gpu_va, vm_flags, AMDGPU_VA_OP_MAP) != 0) {
        ac_drm_va_range_free(va_handle);
        ac_drm_bo_free(impl_->drm_dev, bo);
        out_error = "ac_drm_bo_va_op_raw(MAP) failed for host_import BO";
        return false;
    }
    out_buf.gpu_va = base_gpu_va + span.page_offset;
    out_buf.mapped_va = base_gpu_va;
    out_buf.mapped_size = span.page_span;
    out_buf.size = span.page_span;
    out_buf.cpu = user_ptr;
    out_buf.kms_handle = kms_handle;
    out_buf.bo_opaque = bo.abo;
    out_buf.va_opaque = va_handle;
    out_buf.is_vram = false;
    out_buf.is_host_import = true;
    out_buf.is_read_only = read_only;
    live_ranges_.add(base_gpu_va, span.page_span);
    return true;
#endif
}

bool NativeComputeRunner::import_ioaccel_vram_buffer(uint32_t kms_handle,
                                                     uint64_t bo_size,
                                                     uint64_t alignment,
                                                     bool has_dcc,
                                                     NativeBuffer &out_buf,
                                                     std::string &out_error,
                                                     bool *out_handle_consumed) {
    out_buf = {};
    if (out_handle_consumed) {
        *out_handle_consumed = false;
    }
#ifndef HAVE_AMDGPU_DARWIN
    (void)kms_handle; (void)bo_size; (void)alignment; (void)has_dcc;
    out_error = "import_ioaccel_vram_buffer requires macOS Darwin DRM";
    return false;
#else
    if (!initialized_ || !impl_ || !impl_->drm_dev || kms_handle == 0u || bo_size == 0ull) {
        out_error = "invalid ioaccel_vram buffer import state or arguments";
        return false;
    }
    const uint64_t eff_size = align_up_u64(bo_size, kPageBytes);
    if (eff_size == 0ull) {
        out_error = "ioaccel_vram buffer size overflow";
        return false;
    }
    ac_drm_bo bo = {};
    const int rc = ac_drm_darwin_bo_import_handle(impl_->drm_dev, kms_handle, eff_size, &bo);
    if (rc == -EEXIST) {
        if (out_handle_consumed) {
            *out_handle_consumed = true;
        }
        out_error = "ac_drm_darwin_bo_import_handle failed: EEXIST";
        return false;
    }
    if (rc != 0 || !bo.abo) {
        out_error = "ac_drm_darwin_bo_import_handle failed";
        return false;
    }
    if (out_handle_consumed) {
        *out_handle_consumed = true;
    }
    const uint64_t eff_align = std::max<uint64_t>(alignment, kPageBytes);
    uint64_t gpu_va = 0ull;
    amdgpu_va_handle va_handle = nullptr;
    if (ac_drm_va_range_alloc(impl_->drm_dev, amdgpu_gpu_va_range_general, eff_size,
                              preferred_gpu_va_alignment(eff_size, eff_align), 0ull, &gpu_va, &va_handle, 0u) != 0) {
        ac_drm_bo_free(impl_->drm_dev, bo);
        out_error = "ac_drm_va_range_alloc failed for ioaccel_vram buffer";
        return false;
    }
    /* Always map GPU PTE writable (AMDGPU_VM_PAGE_WRITEABLE) per docs/INVARIANTS.md. */
    const uint64_t vm_flags =
        AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE | AMDGPU_VM_MTYPE_NC;
    if (ac_drm_bo_va_op_raw(impl_->drm_dev, kms_handle, 0ull, eff_size,
                            gpu_va, vm_flags, AMDGPU_VA_OP_MAP) != 0) {
        ac_drm_va_range_free(va_handle);
        ac_drm_bo_free(impl_->drm_dev, bo);
        out_error = "ac_drm_bo_va_op_raw(MAP) failed for ioaccel_vram buffer";
        return false;
    }
    out_buf.gpu_va = gpu_va;
    out_buf.mapped_va = gpu_va;
    out_buf.mapped_size = eff_size;
    out_buf.size = eff_size;
    out_buf.cpu = nullptr;
    out_buf.kms_handle = kms_handle;
    out_buf.bo_opaque = bo.abo;
    out_buf.va_opaque = va_handle;
    out_buf.is_vram = true;
    out_buf.is_ioaccel_vram = true;
    out_buf.has_gfx12_dcc = has_dcc;
    live_ranges_.add(gpu_va, eff_size);
    return true;
#endif
}

void NativeComputeRunner::free_kext_bo_handle(uint32_t kms_handle) {
#if !defined(__APPLE__) || !defined(HAVE_AMDGPU_DARWIN)
    (void)kms_handle;
#else
    if (kms_handle == 0u || !initialized_ || !impl_ || !impl_->drm_dev) {
        return;
    }
    if (struct acd_kext *k = ac_drm_darwin_kext(impl_->drm_dev, nullptr)) {
        (void)acd_kext_bo_free(k, kms_handle);
    }
#endif
}

std::shared_ptr<void> NativeComputeRunner::retain_kext_session() const {
#ifdef HAVE_AMDGPU_DARWIN
    if (!initialized_ || !impl_ || !impl_->drm_dev) return {};
    return impl_->device_owner;
#else
    return {};
#endif
}

bool NativeComputeRunner::call_kext_struct_detached(const std::shared_ptr<void> &session,
                                                    uint32_t selector, const void *in_buf,
                                                    size_t in_size, void *out_buf,
                                                    size_t *io_out_size, std::string &out_error) {
#if !defined(__APPLE__) || !defined(HAVE_AMDGPU_DARWIN)
    (void)session; (void)selector; (void)in_buf; (void)in_size; (void)out_buf; (void)io_out_size;
    out_error = "call_kext_struct requires macOS Darwin kext";
    return false;
#else
    auto *dev = static_cast<ac_drm_device *>(session.get());
    if (!dev) { out_error = "runner not initialized for kext call"; return false; }
    struct acd_kext *k = ac_drm_darwin_kext(dev, nullptr);
    if (!k) { out_error = "Darwin kext handle unavailable"; return false; }
    const int rc = acd_kext_call(k, selector, nullptr, 0u, in_buf, in_size,
                                 nullptr, nullptr, out_buf, io_out_size);
    if (rc != 0) {
        char msg[96];
        std::snprintf(msg, sizeof(msg), "acd_kext_call(sel=%u) failed: %d", selector, rc);
        out_error = msg;
        return false;
    }
    return true;
#endif
}

void NativeComputeRunner::free_buffer(NativeBuffer &buf) {
    if (buf.is_client_resource) {
        client_resource_bytes_ -= std::min(client_resource_bytes_, buf.size);
        buf.is_client_resource = false;
    }
    if (impl_ && impl_->recycle_pool && native_buffer_is_recycle_eligible(buf)) {
        NativeBo bo{};
        bo.gpu_va = buf.gpu_va;
        bo.size = buf.size;
        bo.cpu = buf.cpu;
        bo.kms_handle = buf.kms_handle;
        bo.bo_opaque = buf.bo_opaque;
        bo.va_opaque = buf.va_opaque;
        bo.domain = buf.is_vram ? MemDomain::Vram : MemDomain::Gtt;
        bo.vm_flags = buf.vm_flags;
        bo.owner_id = buf.owner_id;
        bo.cpu_mapped = (buf.cpu != nullptr);
        bo.zeroed = false;
        live_ranges_.remove(bo.gpu_va);
        impl_->recycle_pool->recycle(bo);
        buf = {};
        return;
    }
    free_internal_bo(buf);
}

void NativeComputeRunner::defer_free_buffer(NativeBuffer &buf, uint64_t retire_seq) {
    if (!impl_) {
        free_buffer(buf);
        return;
    }
    DeferredBuffer d;
    d.buf = buf;
    d.retire_seq = retire_seq;
    deferred_buffers_.push_back(d);
    buf = {};
}

bool NativeComputeRunner::upload_compiled_shader(const NativeShaderUploadDesc &desc,
                                                 NativeCompiledKernel &out_kernel,
                                                 std::string &out_error) {
    out_kernel = {};
#ifndef HAVE_AMDGPU_DARWIN
    (void)desc;
    out_error = "upload_compiled_shader requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (!initialized_ || !impl_) {
        out_error = "NativeComputeRunner not initialized";
        return false;
    }
    if (!desc.code || desc.code_dwords == 0u) {
        out_error = "empty shader code buffer";
        return false;
    }

    const size_t code_bytes = desc.code_dwords * sizeof(uint32_t);
    const uint64_t aligned_off = align_up(code_heap_cursor_, GM_NATIVE_GFX12_CODE_ALIGN_BYTES);
    const uint64_t needed_end = aligned_off + code_bytes + kCodeGuardBytes;
    if (needed_end > code_heap_bo_.size) {
        out_error = "VRAM code heap exhausted";
        return false;
    }

    auto *dst = static_cast<uint8_t *>(code_heap_bo_.cpu) + aligned_off;
    std::memcpy(dst, desc.code, code_bytes);
    auto *guard = reinterpret_cast<uint32_t *>(dst + code_bytes);
    for (uint32_t i = 0u; i < kCodeGuardBytes / 4u; ++i)
        guard[i] = GM_NATIVE_GFX12_ISA_S_CODE_END;
    cpu_store_fence();
    code_icache_dirty_ = true;

    code_heap_cursor_ = align_up(needed_end, GM_NATIVE_GFX12_CODE_ALIGN_BYTES);

    const uint32_t user_sgprs = desc.num_user_sgprs ? desc.num_user_sgprs : 4u;
    gm_native_shader_rsrc_input_t rsrc_in = {};
    rsrc_in.num_vgprs = std::max<uint32_t>(desc.num_vgprs, 1u);
    rsrc_in.num_shared_vgprs = desc.num_shared_vgprs;
    rsrc_in.float_mode = desc.float_mode;
    rsrc_in.wave_size = desc.wave_size ? desc.wave_size : 64u;
    rsrc_in.num_user_sgprs = user_sgprs;
    rsrc_in.lds_bytes = desc.lds_bytes;
    rsrc_in.scratch_bytes_per_wave = desc.scratch_bytes_per_wave;
    rsrc_in.exec_size_bytes = desc.exec_size_bytes ? desc.exec_size_bytes : static_cast<uint32_t>(code_bytes);
    rsrc_in.tidig_comp_cnt = 2u;
    rsrc_in.wgp_mode = desc.wgp_mode;
    rsrc_in.tgid_x_en = true;
    rsrc_in.tgid_y_en = true;
    rsrc_in.tgid_z_en = true;
    rsrc_in.tg_size_en = desc.uses_tg_size_sgpr;

    gm_native_shader_rsrc_regs_t regs = {};
    if (!gm_native_derive_shader_rsrc(&gpu_profile_, &rsrc_in, &regs)) {
        out_error = "gm_native_derive_shader_rsrc failed";
        return false;
    }

    out_kernel.name = desc.name;
    out_kernel.code_va = code_heap_bo_.gpu_va + aligned_off;
    out_kernel.code_size = static_cast<uint32_t>(code_bytes);
    out_kernel.wave_size = rsrc_in.wave_size;
    out_kernel.num_vgprs = rsrc_in.num_vgprs;
    out_kernel.num_sgprs = desc.num_sgprs;
    out_kernel.spilled_vgprs = desc.spilled_vgprs;
    out_kernel.spilled_sgprs = desc.spilled_sgprs;
    out_kernel.scratch_bytes_per_wave = desc.scratch_bytes_per_wave;
    out_kernel.lds_bytes = desc.lds_bytes;
    out_kernel.rsrc1 = regs.rsrc1;
    out_kernel.rsrc2 = regs.rsrc2;
    out_kernel.rsrc3 = regs.rsrc3;
    out_kernel.num_user_sgprs = user_sgprs;
    out_kernel.inline_buffer_mask = desc.inline_buffer_mask;
    out_kernel.uses_simdgroup_32 = desc.uses_simdgroup_32;
    out_kernel.uses_grid_tiles = desc.uses_grid_tiles;
    out_kernel.bindings = desc.bindings;
    out_kernel.is_partial_variant = false;
    out_kernel.disasm = desc.disasm;
    return true;
#endif
}

bool NativeComputeRunner::drain_queue_for_scratch(uint64_t timeout_ns,
                                                  std::string &out_error) {
#ifndef HAVE_AMDGPU_DARWIN
    (void)timeout_ns;
    out_error = "drain_queue_for_scratch requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (!initialized_ || !impl_) {
        out_error = "runner is not initialized";
        return false;
    }
    std::string wait_err;
    const bool drained = impl_->ib_ring.drain_all_slots(
        [this](uint32_t slot, uint64_t seq) {
            return (impl_->slot_kinds[slot] == Impl::SlotKind::Sdma)
                       ? is_sdma_seq_retired(seq)
                       : is_seq_retired(seq);
        },
        [this, &wait_err](uint32_t slot, uint64_t seq, uint64_t rem_ns) {
            return (impl_->slot_kinds[slot] == Impl::SlotKind::Sdma)
                       ? wait_sdma_seqno(seq, rem_ns, wait_err)
                       : wait_seqno(seq, rem_ns, wait_err);
        },
        timeout_ns);
    if (!drained) {
        out_error = wait_err.empty() ? "queue did not drain before scratch reallocation"
                                     : wait_err;
        return false;
    }
    return true;
#endif
}

void NativeComputeRunner::reclaim_retired_scratch_bos() {
#ifdef HAVE_AMDGPU_DARWIN
    if (!impl_ || retired_scratch_bos_.empty())
        return;
    for (auto it = retired_scratch_bos_.begin(); it != retired_scratch_bos_.end();) {
        if (it->retire_seq == 0ull || is_seq_retired(it->retire_seq)) {
            free_internal_bo(it->buf);
            it = retired_scratch_bos_.erase(it);
        } else {
            ++it;
        }
    }
#endif
}

void NativeComputeRunner::reclaim_deferred_buffers() {
#ifdef HAVE_AMDGPU_DARWIN
    if (!impl_ || deferred_buffers_.empty())
        return;
    for (auto it = deferred_buffers_.begin(); it != deferred_buffers_.end();) {
        if (it->retire_seq != 0ull && is_seq_retired(it->retire_seq)) {
            NativeBuffer b = it->buf;
            it = deferred_buffers_.erase(it);
            free_buffer(b);
        } else {
            ++it;
        }
    }
#endif
}

bool NativeComputeRunner::ensure_scratch_bo(uint32_t required_bytes_per_wave,
                                            uint64_t timeout_ns,
                                            std::string &out_error) {
    if (required_bytes_per_wave == 0u)
        return true;

    const uint32_t aligned_bpw =
        gm_native_align_scratch_bytes_per_wave(&gpu_profile_, required_bytes_per_wave);
    if (aligned_bpw == 0u) {
        out_error = "GFX12 scratch bytes per wave overflow or invalid granularity";
        return false;
    }
    if (scratch_bo_.gpu_va != 0ull && aligned_bpw <= scratch_bytes_per_wave_) {
        reclaim_retired_scratch_bos();
        reclaim_deferred_buffers();
        return true;
    }

    uint32_t tmpring = 0u;
    uint64_t total_bytes = 0ull;
    if (!gm_native_derive_scratch_tmpring_size(&gpu_profile_, gpu_profile_.max_scratch_waves,
                                               aligned_bpw, &tmpring, &total_bytes)) {
        out_error = "failed to derive GFX12 COMPUTE_TMPRING_SIZE";
        return false;
    }

    /* Cross-check our pure derivation directly against Mesa ac_get_scratch_tmpring_size(). */
    uint32_t mesa_tmpring = 0u;
    ac_get_scratch_tmpring_size(&impl_->rad_info, gpu_profile_.max_scratch_waves,
                                aligned_bpw, &mesa_tmpring);
    if (mesa_tmpring != tmpring) {
        char msg[160];
        std::snprintf(msg, sizeof(msg),
                      "scratch TMPRING parity mismatch: pure=0x%08x mesa=0x%08x",
                      tmpring, mesa_tmpring);
        out_error = msg;
        return false;
    }

    /* Replacing the scratch VA requires an idle queue; otherwise an in-flight IB
     * could still read or write the unmapped scratch BO. */
    if (!drain_queue_for_scratch(timeout_ns, out_error))
        return false;
    reclaim_retired_scratch_bos();
    reclaim_deferred_buffers();

    NativeBuffer new_scratch = {};
    const uint64_t vm_flags =
        AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE | AMDGPU_VM_MTYPE_NC;
    if (!alloc_internal_bo(total_bytes, AMDGPU_GEM_DOMAIN_VRAM, vm_flags,
                           kPageBytes, false, new_scratch, out_error)) {
        if (!alloc_internal_bo(total_bytes, AMDGPU_GEM_DOMAIN_GTT, vm_flags,
                               kPageBytes, false, new_scratch, out_error)) {
            return false;
        }
    }

    if (scratch_bo_.gpu_va != 0ull) {
        RetiredScratchBo retired;
        retired.buf = scratch_bo_;
        retired_scratch_bos_.push_back(retired);
    }
    scratch_bo_ = new_scratch;
    scratch_bytes_per_wave_ = aligned_bpw;
    scratch_tmpring_size_ = tmpring;
    return true;
}

bool NativeComputeRunner::compile_air_bitcode(const uint8_t *bc_data,
                                              size_t bc_size,
                                              const std::string &entry_name,
                                              const uint32_t local_size[3],
                                              NativeCompiledKernel &out_kernel,
                                              std::string &out_error) {
    return compile_air_bitcode_ex(bc_data, bc_size, entry_name, local_size, false,
                                  out_kernel, out_error);
}

bool NativeComputeRunner::compile_air_bitcode_ex(const uint8_t *bc_data,
                                                 size_t bc_size,
                                                 const std::string &entry_name,
                                                 const uint32_t local_size[3],
                                                 bool partial_threadgroups,
                                                 NativeCompiledKernel &out_kernel,
                                                 std::string &out_error) {
    return compile_air_bitcode_fc(bc_data, bc_size, entry_name, local_size,
                                  partial_threadgroups, {}, out_kernel, out_error);
}

#ifdef HAVE_AMDGPU_DARWIN
static std::shared_ptr<const NativeKernelBindings> kernel_bindings(const gm::air::GmAirReflectionMeta &meta,
                                                                   const gm_aco_compiled_shader &compiled) {
    auto out = std::make_shared<NativeKernelBindings>();
    for (const auto &b : meta.bindings) {
        if (b.desc_set != 0u) continue; /* argument buffer members live in the resource heap */
        if (b.kind == gm::air::GM_AIR_BIND_TEXTURE && b.desc_slot >= gm::air::kGmTexSlotBase &&
            b.desc_slot < gm::air::kGmSamplerSlotBase) {
            out->images.push_back({static_cast<uint8_t>(b.desc_slot - gm::air::kGmTexSlotBase),
                                   static_cast<uint8_t>(b.tex_dim),
                                   static_cast<uint8_t>(b.access ? b.access & 3u : 1u)});
        } else if (b.kind == gm::air::GM_AIR_BIND_SAMPLER && b.desc_slot >= gm::air::kGmSamplerSlotBase &&
                   b.desc_slot < gm::air::kGmInlineSamplerSlotBase) {
            out->sampler_mask |= 1u << (b.desc_slot - gm::air::kGmSamplerSlotBase);
        }
    }
    for (const auto &s : meta.inline_samplers)
        out->inline_samplers.push_back({s.desc_slot - gm::air::kGmInlineSamplerSlotBase,
                                        {s.raw_state[0], s.raw_state[1]}});
    out->threadgroup_offsets = meta.dynamic_threadgroup_table;
    out->stage_input = meta.uses_stage_input;
    out->logs = meta.uses_log; out->rt_uses_multi_level = meta.rt_uses_multi_level;
    out->imageblock_stride = meta.imageblock_stride;
    out->uses_heap = compiled.uses_tier2_heap;
    out->reads_pointers = compiled.reads_memory_pointers;
    out->writes_pointers = compiled.writes_memory_pointers;
    out->uses_buffer_lengths = compiled.uses_buffer_lengths; out->partition_oblivious = compiled.partition_oblivious;
    out->copy_buffer_masks_from(compiled, 0);
    return out;
}
#endif

bool NativeComputeRunner::compile_air_bitcode_fc(
    const uint8_t *bc_data,
    size_t bc_size,
    const std::string &entry_name,
    const uint32_t local_size[3],
    bool partial_threadgroups,
    const std::vector<NativeFuncConstBinding> &func_constants,
    NativeCompiledKernel &out_kernel,
    std::string &out_error,
    bool dynamic_workgroup_size,
    NativeShaderUploadDesc *out_upload_desc,
    std::vector<uint32_t> *out_code_dwords,
    const std::vector<std::string> *linked_function_names,
    const std::vector<NativeExternalLinkedTarget> *external_linked_targets,
    bool enable_rt_sidecar,
    const std::unordered_map<std::string, std::vector<std::string>> *linked_function_groups,
    bool fold_indirect_grid,
    bool build_partial_variant) {
    out_kernel = {};
    if (!initialized_) {
        out_error = "runner is not initialized";
        return false;
    }
    if (!bc_data || bc_size == 0) {
        out_error = "empty AIR bitcode buffer";
        return false;
    }

    const uint8_t *raw_bc = nullptr;
    size_t raw_bc_size = 0;
    if (!gm::air::unwrap_bitcode(bc_data, bc_size, raw_bc, raw_bc_size, out_error)) {
        return false;
    }

    auto mod = std::make_shared<gm::air::AirModule>();
    if (!gm::air::parse_air_bitcode(raw_bc, raw_bc_size, *mod, out_error)) {
        return false;
    }
    if (!gm::air::parse_air_metadata(*mod, out_error)) {
        return false;
    }

    const gm::air::AirEntryPointMeta *entry = nullptr;
    for (const auto &ep : mod->entries) {
        if (ep.func_name == entry_name ||
            gm::air::extract_itanium_base_name(ep.func_name) == entry_name) {
            entry = &ep;
            break;
        }
    }
    if (!entry && mod->entries.size() == 1 && entry_name.empty()) {
        entry = &mod->entries[0];
    }
    if (!entry) {
        out_error = "AIR entry point not found: " + entry_name;
        return false;
    }

    gm::air::GmAirCompilerOptions comp_opts;
    comp_opts.nir_options = &impl_->nir_opts;
    comp_opts.max_shared_memory_bytes = GM_NATIVE_GFX12_MAX_LDS_BYTES;
    comp_opts.default_wave_size = 64u;
    comp_opts.simdgroup_wave_size = 32u;

    gm::air::GmAirLoweringOptions low_opts;
    low_opts.partial_threadgroups = partial_threadgroups;
    low_opts.dynamic_workgroup_size = dynamic_workgroup_size;
    /* Pure-native Stage Binding Table has no Tier-1 argbuf descriptor slots (256+);
     * treat struct-of-pointer arguments as Tier-2 64-bit GPU VA loads (BDA). */
    low_opts.tier2_argbuf = true;
    if (!dynamic_workgroup_size && local_size &&
        local_size[0] > 0 && local_size[1] > 0 && local_size[2] > 0) {
        low_opts.local_size_override[0] = local_size[0];
        low_opts.local_size_override[1] = local_size[1];
        low_opts.local_size_override[2] = local_size[2];
    }
    low_opts.func_constants = lowering_constants(func_constants);
    low_opts.stage_input = stage_input_from_constants(func_constants);
    /* Pure-native always uses the GVFT remap BO ABI for IFT (including 0-slot empty tables). */
    low_opts.rt_ift_use_remap_table = true;
    low_opts.rt_allow_multi_level = true;
    low_opts.rt_max_instancing_levels = 4u;
    if (enable_rt_sidecar) {
        low_opts.rt_enable_sidecar_curves_motion = true;
        low_opts.rt_sidecar_slot = rt::kNativeRtSidecarSlot;
    }
    if (!link_air_functions(mod, linked_function_names, external_linked_targets, linked_function_groups,
                            low_opts, out_error))
        return false;

    gm::air::GmAirNirOutput nir_out = gm::air::lower_air_to_nir(comp_opts, *mod, *entry, low_opts);
    if (nir_out.status != gm::air::GM_AIR_OK || !nir_out.nir) {
        out_error = "lower_air_to_nir failed: " + nir_out.error_detail;
        return false;
    }
    nir_shader *nir = nir_out.nir;
    if (nir_out.meta.rt_mlas_levels > 4u) {
        ralloc_free(nir);
        out_error = "RT multi-level instancing depth exceeds GFX12 limit (4)";
        return false;
    }
    /* Leave private-array unrolling, scratch lowering, and idiv strength-reduction to
     * gm_mesa_compile_compute_nir_gfx12 so specialized register tiles avoid scratch spills. */

    gm_aco_compute_compile_options aco_opts;
    aco_opts.family = impl_->rad_info.family;
    aco_opts.requires_simdgroup_32 = nir_out.meta.requires_simdgroup_32;
    aco_opts.gfx12_cs_divergent_wave32 = true;
    aco_opts.gfx12_cs_private_stack_opt = true;
    aco_opts.max_workgroup_size = nir_out.meta.max_total_threads_per_threadgroup;
    aco_opts.partial_threadgroups = partial_threadgroups;
    aco_opts.dynamic_workgroup_size = dynamic_workgroup_size;
    aco_opts.fold_indirect_grid = fold_indirect_grid;
    aco_opts.enable_inline_buffer_sgprs = true;
    aco_opts.rt_opts.allow_multi_level = nir_out.meta.rt_uses_multi_level;
    aco_opts.rt_opts.max_mlas_levels = nir_out.meta.rt_uses_multi_level ? nir_out.meta.rt_mlas_levels : 1u;
    aco_opts.record_asm = false;
    aco_opts.record_ir = false;
    gm_aco_compiled_shader compiled = gm_mesa_compile_compute_nir_gfx12(nir, &impl_->rad_info, aco_opts);
    ralloc_free(nir);
    if (!compiled.ok) {
        out_error = "gm_mesa_compile_compute_nir_gfx12 failed: " + compiled.error;
        return false;
    }
    if (!gm_native_validate_compiled_wg_size(partial_threadgroups, dynamic_workgroup_size,
                                             compiled.uses_grid_tiles, local_size,
                                             compiled.lowered_workgroup_size)) {
        out_error = "partial_threadgroups lowered workgroup_size disagrees with uses_grid_tiles";
        return false;
    }
    /* Upload ISA into VRAM executable code heap with 256B alignment + 64B s_code_end guard. */
    const size_t code_bytes = compiled.code.size() * sizeof(uint32_t);
    const uint64_t aligned_off = align_up(code_heap_cursor_, GM_NATIVE_GFX12_CODE_ALIGN_BYTES);
    const uint64_t needed_end = aligned_off + code_bytes + kCodeGuardBytes;
    if (needed_end > code_heap_bo_.size) { out_error = "VRAM code heap exhausted"; return false; }
    auto *dst = static_cast<uint8_t *>(code_heap_bo_.cpu) + aligned_off;
    std::memcpy(dst, compiled.code.data(), code_bytes);
    auto *guard = reinterpret_cast<uint32_t *>(dst + code_bytes);
    for (uint32_t i = 0u; i < kCodeGuardBytes / 4u; ++i) guard[i] = GM_NATIVE_GFX12_ISA_S_CODE_END;
    cpu_store_fence();
    code_heap_cursor_ = align_up(needed_end, GM_NATIVE_GFX12_CODE_ALIGN_BYTES);

    const uint32_t user_sgprs = compiled.num_user_sgprs ? compiled.num_user_sgprs : 4u;
    gm_native_shader_rsrc_input_t rsrc_in = {};
    rsrc_in.num_vgprs = std::max<uint32_t>(compiled.config.num_vgprs, 1u);
    rsrc_in.num_shared_vgprs = compiled.config.num_shared_vgprs;
    rsrc_in.float_mode = compiled.config.float_mode;
    rsrc_in.wave_size = compiled.wave_size;
    rsrc_in.num_user_sgprs = user_sgprs;
    rsrc_in.lds_bytes = compiled.config.lds_size;
    rsrc_in.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    rsrc_in.exec_size_bytes = compiled.exec_size;
    const uint32_t tgid_xyz_mask = compiled.tgid_xyz_mask | (compiled.folded_indirect_grid ? 1u : 0u);
    rsrc_in.tidig_comp_cnt = compiled.tidig_comp_cnt;
    rsrc_in.wgp_mode = compiled.config.wgp_mode;
    rsrc_in.tgid_x_en = (tgid_xyz_mask & 0x1u) != 0u;
    rsrc_in.tgid_y_en = (tgid_xyz_mask & 0x2u) != 0u;
    rsrc_in.tgid_z_en = (tgid_xyz_mask & 0x4u) != 0u;
    rsrc_in.tg_size_en = compiled.uses_tg_size_sgpr;

    gm_native_shader_rsrc_regs_t regs = {};
    if (!gm_native_derive_shader_rsrc(&gpu_profile_, &rsrc_in, &regs)) {
        out_error = "gm_native_derive_shader_rsrc failed";
        return false;
    }

    out_kernel.name = entry_name.empty() ? entry->func_name : entry_name;
    out_kernel.code_va = code_heap_bo_.gpu_va + aligned_off;
    out_kernel.code_size = static_cast<uint32_t>(code_bytes);
    out_kernel.wave_size = compiled.wave_size;
    out_kernel.num_vgprs = rsrc_in.num_vgprs;
    out_kernel.num_sgprs = compiled.config.num_sgprs;
    out_kernel.spilled_vgprs = compiled.config.spilled_vgprs;
    out_kernel.spilled_sgprs = compiled.config.spilled_sgprs;
    out_kernel.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    out_kernel.lds_bytes = compiled.config.lds_size;
    out_kernel.rsrc1 = regs.rsrc1;
    out_kernel.rsrc2 = regs.rsrc2;
    out_kernel.rsrc3 = regs.rsrc3;
    out_kernel.num_user_sgprs = user_sgprs;
    out_kernel.inline_buffer_mask = compiled.inline_buffer_mask;
    out_kernel.uses_simdgroup_32 = nir_out.meta.requires_simdgroup_32;
    out_kernel.uses_grid_tiles = compiled.uses_grid_tiles;
    out_kernel.is_partial_variant = partial_threadgroups;
    out_kernel.folded_indirect_grid = compiled.folded_indirect_grid;
    out_kernel.bindings = kernel_bindings(nir_out.meta, compiled);
    if (nir_out.meta.mps_conv2d.eligible) {
        const auto &p = nir_out.meta.mps_conv2d;
        out_kernel.mps_conv2d = {p.eligible, p.conv_kind, p.epilogue, p.has_buf23, p.uses_2d_tiles, p.reads_fastdiv_hw, p.reads_in_dims, p.tile_n_shift, p.src_slot, p.wt_slot, p.out_slot, p.bias_slot, p.res_slot, p.buf23_min_bytes};
    }
    out_kernel.disasm = std::move(compiled.disasm);
    if (build_partial_variant && local_size && !partial_threadgroups && !fold_indirect_grid &&
        !gm_native_partial_tg_env_enabled(nullptr)) {
        auto partial = std::make_shared<NativeCompiledKernel>(); std::string partial_error;
        if (!compile_air_bitcode_fc(bc_data, bc_size, entry_name, local_size, true, func_constants,
                                    *partial, partial_error, dynamic_workgroup_size, nullptr, nullptr,
                                    linked_function_names, external_linked_targets, enable_rt_sidecar,
                                    linked_function_groups, false, false)) {
            out_error = "software partial workgroup variant failed: " + partial_error; return false;
        }
        out_kernel.software_partial_variant = std::move(partial);
    }
    if (out_upload_desc) {
        NativeShaderUploadDesc up{};
        up.name = out_kernel.name;
        up.exec_size_bytes = compiled.exec_size;
        up.wave_size = compiled.wave_size;
        up.num_vgprs = rsrc_in.num_vgprs;
        up.num_sgprs = compiled.config.num_sgprs;
        up.num_shared_vgprs = compiled.config.num_shared_vgprs;
        up.spilled_vgprs = compiled.config.spilled_vgprs;
        up.spilled_sgprs = compiled.config.spilled_sgprs;
        up.float_mode = compiled.config.float_mode;
        up.lds_bytes = compiled.config.lds_size;
        up.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
        up.wgp_mode = compiled.config.wgp_mode;
        up.num_user_sgprs = user_sgprs;
        up.inline_buffer_mask = compiled.inline_buffer_mask;
        up.uses_tg_size_sgpr = compiled.uses_tg_size_sgpr;
        up.uses_simdgroup_32 = nir_out.meta.requires_simdgroup_32;
        up.uses_grid_tiles = compiled.uses_grid_tiles;
        up.bindings = out_kernel.bindings;
        *out_upload_desc = std::move(up);
    }
    if (out_code_dwords) {
        *out_code_dwords = compiled.code;
    }
    return true;
}

bool NativeComputeRunner::compile_metallib(const uint8_t *mtlb_data,
                                           size_t mtlb_size,
                                           const std::string &entry_name,
                                           const uint32_t local_size[3],
                                           NativeCompiledKernel &out_kernel,
                                           std::string &out_error) {
    gm::air::MtlbArchive archive;
    if (!gm::air::parse_mtlb(mtlb_data, mtlb_size, true, archive, out_error)) {
        return false;
    }
    const gm::air::MtlbFunctionEntry *fn = archive.find_function(entry_name);
    if (!fn) {
        for (const auto &cand : archive.functions) {
            if (gm::air::extract_itanium_base_name(cand.name) == entry_name) {
                fn = &cand;
                break;
            }
        }
    }
    if (!fn || !fn->has_bitcode || !fn->bitcode_ptr || fn->bitcode_size == 0) {
        out_error = "metallib function missing bitcode: " + entry_name;
        return false;
    }
    return compile_air_bitcode(fn->bitcode_ptr, fn->bitcode_size, entry_name,
                               local_size, out_kernel, out_error);
}

bool NativeComputeRunner::compile_mlx_gemm_wmma_kernel(const NativeMlxWmmaCompileDesc &desc,
                                                       NativeCompiledKernel &out_kernel,
                                                       std::string &out_error) {
    out_kernel = {};
#ifndef HAVE_AMDGPU_DARWIN
    (void)desc;
    out_error = "compile_mlx_gemm_wmma_kernel requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (!initialized_ || !impl_) {
        out_error = "NativeComputeRunner not initialized";
        return false;
    }
    nir_shader *nir = nullptr;
    bool need_wave32 = true;
    if (desc.is_mps_conv2d) {
        gm_mps_nhwc_conv2d_wmma_key ckey{desc.mps_split_bf16, desc.mps_conv_path, desc.mps_epilogue};
        nir = gm_meta_build_mps_nhwc_conv2d_wmma_nir(&impl_->nir_opts, ckey);
    } else {
        if (desc.dtype_tag > static_cast<uint8_t>(GM_WMMA_DTYPE_FP32)) { out_error = "invalid MLX WMMA dtype tag"; return false; }
        gm_mlx_wmma_nir_key key{static_cast<gm_wmma_gemm_dtype>(desc.dtype_tag), desc.trans_a, desc.trans_b, desc.aligned_64x64x32, desc.tile_128x128, desc.output_fp32, desc.has_bias, desc.apply_relu, desc.accum_fp16};
        need_wave32 = (key.dtype != GM_WMMA_DTYPE_FP32);
        nir = gm_meta_build_mlx_gemm_wmma_nir(&impl_->nir_opts, key);
    }
    if (!nir) { out_error = "WMMA NIR meta builder returned null"; return false; }

    gm_aco_compute_compile_options aco_opts;
    aco_opts.family = impl_->rad_info.family;
    aco_opts.requires_simdgroup_32 = need_wave32;
    aco_opts.gfx12_cs_divergent_wave32 = false;
    aco_opts.gfx12_cs_private_stack_opt = true;
    aco_opts.partial_threadgroups = false;
    aco_opts.enable_inline_buffer_sgprs = true;
    aco_opts.record_asm = false;
    aco_opts.record_ir = false;

    gm_aco_compiled_shader compiled =
        gm_mesa_compile_compute_nir_gfx12(nir, &impl_->rad_info, aco_opts);
    ralloc_free(nir);

    if (!compiled.ok) {
        out_error = "MLX WMMA ACO compile failed: " + compiled.error;
        return false;
    }

    NativeShaderUploadDesc up{};
    up.name = desc.name.empty() ? "mlx_gemm_wmma" : desc.name;
    up.code = compiled.code.data();
    up.code_dwords = compiled.code.size();
    up.exec_size_bytes = compiled.exec_size;
    up.wave_size = compiled.wave_size;
    up.num_vgprs = std::max<uint32_t>(compiled.config.num_vgprs, 1u);
    up.num_sgprs = compiled.config.num_sgprs;
    up.num_shared_vgprs = compiled.config.num_shared_vgprs;
    up.spilled_vgprs = compiled.config.spilled_vgprs;
    up.spilled_sgprs = compiled.config.spilled_sgprs;
    up.float_mode = compiled.config.float_mode;
    up.lds_bytes = compiled.config.lds_size;
    up.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    up.wgp_mode = compiled.config.wgp_mode;
    up.num_user_sgprs = compiled.num_user_sgprs ? compiled.num_user_sgprs : 4u;
    up.inline_buffer_mask = compiled.inline_buffer_mask;
    up.uses_tg_size_sgpr = compiled.uses_tg_size_sgpr;
    up.uses_simdgroup_32 = need_wave32;
    up.uses_grid_tiles = compiled.uses_grid_tiles;
    up.disasm = std::move(compiled.disasm);
    return upload_compiled_shader(up, out_kernel, out_error);
#endif
}

bool NativeComputeRunner::compile_serialized_nir(const uint8_t *nir_bytes,
                                                 size_t nir_size,
                                                 const std::string &name,
                                                 bool require_wave32,
                                                 NativeCompiledKernel &out_kernel,
                                                 std::string &out_error) {
    out_kernel = {};
#ifndef HAVE_AMDGPU_DARWIN
    (void)nir_bytes; (void)nir_size; (void)name; (void)require_wave32;
    out_error = "compile_serialized_nir requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (!initialized_ || !impl_) {
        out_error = "NativeComputeRunner not initialized";
        return false;
    }
    if (!nir_bytes || nir_size == 0u) {
        out_error = "empty serialized NIR payload";
        return false;
    }

    nir_shader *nir = gm_mesa_deserialize_nir(nir_bytes, nir_size, &impl_->nir_opts, out_error);
    if (!nir)
        return false;

    gm_aco_compute_compile_options aco_opts;
    aco_opts.family = impl_->rad_info.family;
    aco_opts.requires_simdgroup_32 = require_wave32 || nir->info.cs.has_cooperative_matrix;
    aco_opts.gfx12_cs_divergent_wave32 = false;
    aco_opts.gfx12_cs_private_stack_opt = true;
    aco_opts.partial_threadgroups = false;
    aco_opts.enable_inline_buffer_sgprs = true;
    aco_opts.record_asm = false;
    aco_opts.record_ir = false;

    gm_aco_compiled_shader compiled =
        gm_mesa_compile_compute_nir_gfx12(nir, &impl_->rad_info, aco_opts);
    ralloc_free(nir);

    if (!compiled.ok) {
        out_error = "gm_mesa_compile_compute_nir_gfx12 failed: " + compiled.error;
        return false;
    }

    const size_t code_bytes = compiled.code.size() * sizeof(uint32_t);
    const uint64_t aligned_off = align_up(code_heap_cursor_, GM_NATIVE_GFX12_CODE_ALIGN_BYTES);
    const uint64_t needed_end = aligned_off + code_bytes + kCodeGuardBytes;
    if (needed_end > code_heap_bo_.size) {
        out_error = "VRAM code heap exhausted";
        return false;
    }

    auto *dst = static_cast<uint8_t *>(code_heap_bo_.cpu) + aligned_off;
    std::memcpy(dst, compiled.code.data(), code_bytes);
    auto *guard = reinterpret_cast<uint32_t *>(dst + code_bytes);
    for (uint32_t i = 0u; i < kCodeGuardBytes / 4u; ++i)
        guard[i] = GM_NATIVE_GFX12_ISA_S_CODE_END;
    cpu_store_fence();
    code_icache_dirty_ = true;

    code_heap_cursor_ = align_up(needed_end, GM_NATIVE_GFX12_CODE_ALIGN_BYTES);

    const uint32_t user_sgprs = compiled.num_user_sgprs ? compiled.num_user_sgprs : 4u;
    gm_native_shader_rsrc_input_t rsrc_in = {};
    rsrc_in.num_vgprs = std::max<uint32_t>(compiled.config.num_vgprs, 1u);
    rsrc_in.num_shared_vgprs = compiled.config.num_shared_vgprs;
    rsrc_in.float_mode = compiled.config.float_mode;
    rsrc_in.wave_size = compiled.wave_size;
    rsrc_in.num_user_sgprs = user_sgprs;
    rsrc_in.lds_bytes = compiled.config.lds_size;
    rsrc_in.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    rsrc_in.exec_size_bytes = compiled.exec_size;
    rsrc_in.tidig_comp_cnt = 2u;
    rsrc_in.wgp_mode = compiled.config.wgp_mode;
    rsrc_in.tgid_x_en = true;
    rsrc_in.tgid_y_en = true;
    rsrc_in.tgid_z_en = true;
    rsrc_in.tg_size_en = compiled.uses_tg_size_sgpr;

    gm_native_shader_rsrc_regs_t regs = {};
    if (!gm_native_derive_shader_rsrc(&gpu_profile_, &rsrc_in, &regs)) {
        out_error = "gm_native_derive_shader_rsrc failed";
        return false;
    }

    out_kernel.name = name;
    out_kernel.code_va = code_heap_bo_.gpu_va + aligned_off;
    out_kernel.code_size = static_cast<uint32_t>(code_bytes);
    out_kernel.wave_size = compiled.wave_size;
    out_kernel.num_vgprs = rsrc_in.num_vgprs;
    out_kernel.num_sgprs = compiled.config.num_sgprs;
    out_kernel.spilled_vgprs = compiled.config.spilled_vgprs;
    out_kernel.spilled_sgprs = compiled.config.spilled_sgprs;
    out_kernel.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    out_kernel.lds_bytes = compiled.config.lds_size;
    out_kernel.rsrc1 = regs.rsrc1;
    out_kernel.rsrc2 = regs.rsrc2;
    out_kernel.rsrc3 = regs.rsrc3;
    out_kernel.num_user_sgprs = user_sgprs;
    out_kernel.inline_buffer_mask = compiled.inline_buffer_mask;
    out_kernel.uses_simdgroup_32 = aco_opts.requires_simdgroup_32;
    out_kernel.uses_grid_tiles = compiled.uses_grid_tiles;
    out_kernel.is_partial_variant = false;
    out_kernel.disasm = std::move(compiled.disasm);
    return true;
#endif
}

bool NativeComputeRunner::compile_fsr3_nir(const uint8_t *nir_bytes,
                                           size_t nir_size,
                                           const std::string &name,
                                           uint32_t required_subgroup_size,
                                           NativeCompiledKernel &out_kernel,
                                           std::string &out_error) {
    out_kernel = {};
#ifndef HAVE_AMDGPU_DARWIN
    (void)nir_bytes; (void)nir_size; (void)name; (void)required_subgroup_size;
    out_error = "compile_fsr3_nir requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (!initialized_ || !impl_) {
        out_error = "NativeComputeRunner not initialized";
        return false;
    }
    if (!nir_bytes || nir_size == 0u) {
        out_error = "empty serialized FSR3 NIR payload";
        return false;
    }

    nir_shader *nir = gm_mesa_deserialize_nir(nir_bytes, nir_size, &impl_->nir_opts, out_error);
    if (!nir)
        return false;

    gm_fsr3_stage_table_map st_map{};
    if (!gm_mesa_lower_fsr3_nir_for_gfx12(nir, st_map, &out_error)) {
        ralloc_free(nir);
        return false;
    }

    gm_aco_compute_compile_options aco_opts;
    aco_opts.family = impl_->rad_info.family;
    aco_opts.requires_simdgroup_32 = (required_subgroup_size == 32u);
    aco_opts.gfx12_cs_divergent_wave32 = false;
    aco_opts.gfx12_cs_private_stack_opt = true;
    aco_opts.partial_threadgroups = false;
    aco_opts.enable_inline_buffer_sgprs = false;
    aco_opts.record_asm = false;
    aco_opts.record_ir = false;

    gm_aco_compiled_shader compiled =
        gm_mesa_compile_compute_nir_gfx12(nir, &impl_->rad_info, aco_opts);
    ralloc_free(nir);

    if (!compiled.ok) {
        out_error = "FSR3 ACO compile failed: " + compiled.error;
        return false;
    }

    NativeShaderUploadDesc up{};
    up.name = name;
    up.code = compiled.code.data();
    up.code_dwords = compiled.code.size();
    up.exec_size_bytes = compiled.exec_size;
    up.wave_size = compiled.wave_size;
    up.num_vgprs = std::max<uint32_t>(compiled.config.num_vgprs, 1u);
    up.num_sgprs = compiled.config.num_sgprs;
    up.num_shared_vgprs = compiled.config.num_shared_vgprs;
    up.spilled_vgprs = compiled.config.spilled_vgprs;
    up.spilled_sgprs = compiled.config.spilled_sgprs;
    up.float_mode = compiled.config.float_mode;
    up.lds_bytes = compiled.config.lds_size;
    up.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    up.wgp_mode = compiled.config.wgp_mode;
    up.num_user_sgprs = compiled.num_user_sgprs ? compiled.num_user_sgprs : 4u;
    up.inline_buffer_mask = compiled.inline_buffer_mask;
    up.uses_tg_size_sgpr = compiled.uses_tg_size_sgpr;
    up.uses_simdgroup_32 = aco_opts.requires_simdgroup_32;
    up.uses_grid_tiles = compiled.uses_grid_tiles;
    return upload_compiled_shader(up, out_kernel, out_error);
#endif
}

#if defined(HAVE_AMDGPU_DARWIN) && !defined(GARNET_RUNNER_SHUTDOWN_STUBS_CORE_H)
namespace {

bool bvh8_lower_push_constants_to_s2_s3(nir_shader *nir, struct ac_arg push_va_arg) {
    bool progress = false;
    nir_foreach_function_impl (impl, nir) {
        nir_builder b = nir_builder_create(impl);
        bool fn_progress = false;
        nir_foreach_block (block, impl) {
            nir_foreach_instr_safe (instr, block) {
                if (instr->type != nir_instr_type_intrinsic)
                    continue;
                nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
                if (intrin->intrinsic != nir_intrinsic_load_push_constant)
                    continue;
                b.cursor = nir_before_instr(instr);
                nir_def *base_va = nir_pack_64_2x32(
                    &b, nir_load_scalar_arg_amd(&b, 2u, .base = push_va_arg.arg_index));
                nir_def *off32 = nir_iadd_imm(&b, intrin->src[0].ssa, nir_intrinsic_base(intrin));
                nir_def *addr = nir_iadd(&b, base_va, nir_u2u64(&b, off32));
                nir_def *val = nir_load_global(&b, intrin->def.num_components,
                                               intrin->def.bit_size, addr, .align_mul = 4);
                nir_def_rewrite_uses(&intrin->def, val);
                nir_instr_remove(instr);
                fn_progress = true;
            }
        }
        if (fn_progress) {
            nir_progress(true, impl, nir_metadata_control_flow);
            progress = true;
        }
    }
    return progress;
}

bool bvh8_lower_shader_clock_zero(nir_shader *nir) {
    bool progress = false;
    nir_foreach_function_impl (impl, nir) {
        nir_builder b = nir_builder_create(impl);
        bool fn_progress = false;
        nir_foreach_block (block, impl) {
            nir_foreach_instr_safe (instr, block) {
                if (instr->type != nir_instr_type_intrinsic)
                    continue;
                nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
                if (intrin->intrinsic != nir_intrinsic_shader_clock)
                    continue;
                b.cursor = nir_before_instr(instr);
                nir_def *z = nir_imm_zero(&b, intrin->def.num_components, intrin->def.bit_size);
                nir_def_rewrite_uses(&intrin->def, z);
                nir_instr_remove(instr);
                fn_progress = true;
            }
        }
        if (fn_progress) {
            nir_progress(true, impl, nir_metadata_control_flow);
            progress = true;
        }
    }
    return progress;
}

} // namespace
#endif

bool NativeComputeRunner::compile_bvh8_nir(const uint8_t *nir_bytes,
                                           size_t nir_size,
                                           const std::string &name,
                                           uint32_t entry_flags,
                                           NativeCompiledKernel &out_kernel,
                                           std::string &out_error) {
    out_kernel = {};
#if !defined(HAVE_AMDGPU_DARWIN) || defined(GARNET_RUNNER_SHUTDOWN_STUBS_CORE_H)
    (void)nir_bytes; (void)nir_size; (void)name; (void)entry_flags;
    out_error = "compile_bvh8_nir requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (!initialized_ || !impl_) {
        out_error = "NativeComputeRunner not initialized";
        return false;
    }
    if (!nir_bytes || nir_size == 0u) {
        out_error = "empty serialized BVH8 NIR payload";
        return false;
    }

    nir_shader *nir = gm_mesa_deserialize_nir(nir_bytes, nir_size, &impl_->nir_opts, out_error);
    if (!nir)
        return false;

    gm_gfx12_compute_args gargs = {};
    if (!gm_mesa_build_gfx12_compute_args(nir, &impl_->rad_info, false, &gargs)) {
        ralloc_free(nir);
        out_error = "gm_mesa_build_gfx12_compute_args failed for " + name;
        return false;
    }

    NIR_PASS(_, nir, bvh8_lower_push_constants_to_s2_s3, gargs.tier2_heap_va);
    NIR_PASS(_, nir, bvh8_lower_shader_clock_zero);
    gm_mesa_lower_stage_table_descriptors_ex(nir, &gargs, 0u);
    NIR_PASS(_, nir, nir_lower_vars_to_explicit_types, nir_var_mem_shared,
             glsl_get_natural_size_align_bytes);
    NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_global, nir_address_format_64bit_global);
    NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_shared, nir_address_format_32bit_offset);
    NIR_PASS(_, nir, nir_split_struct_vars,
             static_cast<nir_variable_mode>(nir_var_function_temp | nir_var_shader_temp));
    NIR_PASS(_, nir, nir_lower_var_copies);
    NIR_PASS(_, nir, nir_lower_vars_to_ssa);
    NIR_PASS(_, nir, nir_opt_dce);

    const bool require_w64 = (entry_flags & GMNIRB1_FLAG_REQUIRE_WAVE64) != 0u;
    /* Internal BVH8 passes execute with unaligned COMPUTE_NUM_THREAD_X < 64; preserve partial HW EXEC. */
    nir->info.internal = true;
    if (require_w64) {
        nir->info.min_subgroup_size = 64u;
        nir->info.max_subgroup_size = 64u;
        nir->info.api_subgroup_size = 64u;
    }

    gm_aco_compute_compile_options copts{};
    copts.family = impl_->rad_info.family;
    copts.requires_simdgroup_32 = false;
    copts.gfx12_cs_divergent_wave32 = false;
    copts.gfx12_cs_private_stack_opt = true;
    copts.enable_inline_buffer_sgprs = false;
    copts.record_asm = false;
    copts.record_ir = false;

    gm_aco_compiled_shader compiled =
        gm_mesa_compile_compute_nir(nir, &impl_->rad_info, &gargs.ac, copts);
    ralloc_free(nir);
    if (!compiled.ok) {
        out_error = "BVH8 ACO compile failed for " + name + ": " + compiled.error;
        return false;
    }
    if (require_w64 && compiled.wave_size != 64u) {
        out_error = "expected Wave64 for BVH8 pass " + name;
        return false;
    }

    NativeShaderUploadDesc up{};
    up.name = name;
    up.code = compiled.code.data();
    up.code_dwords = compiled.code.size();
    up.exec_size_bytes = compiled.exec_size;
    up.wave_size = compiled.wave_size;
    up.num_vgprs = std::max<uint32_t>(compiled.config.num_vgprs, 1u);
    up.num_sgprs = compiled.config.num_sgprs;
    up.num_shared_vgprs = compiled.config.num_shared_vgprs;
    up.spilled_vgprs = compiled.config.spilled_vgprs;
    up.spilled_sgprs = compiled.config.spilled_sgprs;
    up.float_mode = compiled.config.float_mode;
    up.lds_bytes = compiled.config.lds_size;
    up.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    up.wgp_mode = compiled.config.wgp_mode;
    up.num_user_sgprs = gargs.num_user_sgprs ? gargs.num_user_sgprs : 4u;
    up.inline_buffer_mask = 0u;
    up.uses_tg_size_sgpr = compiled.uses_tg_size_sgpr;
    up.uses_simdgroup_32 = false;
    up.uses_grid_tiles = compiled.uses_grid_tiles;
    return upload_compiled_shader(up, out_kernel, out_error);
#endif
}

bool NativeComputeRunner::wait_seqno(uint64_t seqno, uint64_t timeout_ns, std::string &out_error) {
#ifndef HAVE_AMDGPU_DARWIN
    (void)seqno;
    (void)timeout_ns;
    out_error = "wait_seqno requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (!initialized_ || !impl_ || !impl_->drm_dev) {
        out_error = "runner is not initialized";
        return false;
    }
    if (seqno == 0ull || is_seq_retired(seqno)) {
        return true;
    }
    bool busy = false;
    const int r = darwin_wait_seqno_progressing(impl_->drm_dev, seqno, timeout_ns, &busy);
    if (r != 0 || busy) {
        char msg[160];
        std::snprintf(msg, sizeof(msg),
                      "ac_drm_darwin_wait_seqno(seq=0x%llx) failed: r=%d busy=%d",
                      (unsigned long long)seqno, r, busy ? 1 : 0);
        out_error = msg;
        return false;
    }
    impl_->retired_compute.advance(seqno);
    cpu_full_fence();
    return true;
#endif
}

bool NativeComputeRunner::wait_sdma_seqno(uint64_t seqno, uint64_t timeout_ns, std::string &out_error) {
#ifndef HAVE_AMDGPU_DARWIN
    (void)seqno;
    (void)timeout_ns;
    out_error = "wait_sdma_seqno requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (!initialized_ || !impl_ || !impl_->drm_dev) {
        out_error = "runner is not initialized";
        return false;
    }
    if (seqno == 0ull || is_sdma_seq_retired(seqno)) {
        return true;
    }
    uint32_t expired = 0u;
    const int r = ac_drm_cs_query_fence_status(impl_->drm_dev, impl_->ctx_id, AMDGPU_HW_IP_DMA,
                                               0u, 0u, seqno, timeout_ns, 0ull, &expired);
    if (r != 0 || !expired) {
        char msg[160];
        std::snprintf(msg, sizeof(msg),
                      "SDMA ac_drm_cs_query_fence_status(seq=0x%llx) failed: r=%d expired=%u",
                      (unsigned long long)seqno, r, expired);
        out_error = msg;
        return false;
    }
    impl_->retired_sdma.advance(seqno);
    cpu_full_fence();
    return true;
#endif
}

bool NativeComputeRunner::is_seq_retired(uint64_t seqno) const {
    if (seqno == 0ull) return true;
#ifdef HAVE_AMDGPU_DARWIN
    if (!impl_) return false;
    const uint64_t peek = (initialized_ && impl_->drm_dev)
                              ? ac_drm_darwin_peek_retired_seqno(impl_->drm_dev, AMDGPU_HW_IP_COMPUTE)
                              : 0ull;
    return impl_->retired_compute.is_retired(seqno, peek);
#else
    return false;
#endif
}

bool NativeComputeRunner::is_sdma_seq_retired(uint64_t seqno) const {
    if (seqno == 0ull) return true;
#ifdef HAVE_AMDGPU_DARWIN
    if (!impl_) return false;
    const uint64_t peek = (initialized_ && impl_->drm_dev)
                              ? ac_drm_darwin_peek_retired_seqno(impl_->drm_dev, AMDGPU_HW_IP_DMA)
                              : 0ull;
    return impl_->retired_sdma.is_retired(seqno, peek);
#else
    return false;
#endif
}

bool NativeComputeRunner::has_sdma_timeline() const {
#ifdef HAVE_AMDGPU_DARWIN
    if (!initialized_ || !impl_ || !impl_->drm_dev) return false;
    return ac_drm_darwin_has_sdma_timeline(impl_->drm_dev);
#else
    return false;
#endif
}

uint64_t NativeComputeRunner::completed_seq() const {
#ifdef HAVE_AMDGPU_DARWIN
    if (!impl_) return 0ull;
    const uint64_t peek = (initialized_ && impl_->drm_dev)
                              ? ac_drm_darwin_peek_retired_seqno(impl_->drm_dev, AMDGPU_HW_IP_COMPUTE)
                              : 0ull;
    return impl_->retired_compute.latest_for_peek(peek);
#else
    return 0ull;
#endif
}

uint64_t NativeComputeRunner::completed_sdma_seq() const {
#ifdef HAVE_AMDGPU_DARWIN
    if (!impl_) return 0ull;
    const uint64_t peek = (initialized_ && impl_->drm_dev)
                              ? ac_drm_darwin_peek_retired_seqno(impl_->drm_dev, AMDGPU_HW_IP_DMA)
                              : 0ull;
    return impl_->retired_sdma.latest_for_peek(peek);
#else
    return 0ull;
#endif
}

bool NativeComputeRunner::has_timeline_ro_page() const {
#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
    return impl_ && impl_->tl_ro_page.is_attached();
#else
    return false;
#endif
}

const NativeTimelineRoPage *NativeComputeRunner::timeline_ro_page() const {
#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
    return (impl_ && impl_->tl_ro_page.is_attached()) ? &impl_->tl_ro_page : nullptr;
#else
    return nullptr;
#endif
}

const NativeTimelineBackendOps &NativeComputeRunner::timeline_backend() const {
    static const NativeTimelineBackendOps kEmpty{};
    return impl_ ? impl_->timeline_ops : kEmpty;
}

uint32_t NativeComputeRunner::in_flight_slots() const {
    return impl_ ? impl_->ib_ring.in_flight_count() : 0u;
}

uint32_t NativeComputeRunner::ib_ring_capacity() const {
    return impl_ ? impl_->ib_ring.capacity() : 0u;
}

bool NativeComputeRunner::query_timestamp_caps(uint32_t &out_valid_bits,
                                               double &out_period_ns) const {
    out_valid_bits = 0u;
    out_period_ns = 0.0;
#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
    if (!initialized_ || !impl_ || !impl_->drm_dev) {
        return false;
    }
    struct acd_kext *k = ac_drm_darwin_kext(impl_->drm_dev, nullptr);
    const bool has_ts = (k != nullptr) && acd_kext_has_timestamp(k);
    const NativeCounterCaps caps =
        native_counter_caps_from_clock(has_ts, impl_->rad_info.clock_crystal_freq, 64u);
    if (!caps.supported) {
        return false;
    }
    out_valid_bits = caps.valid_bits;
    out_period_ns = caps.period_ns;
    return true;
#else
    return false;
#endif
}

bool NativeComputeRunner::sample_gpu_timestamp(uint64_t &out_gpu_ticks,
                                               std::string &out_error) const {
    out_gpu_ticks = 0ull;
#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
    if (!initialized_ || !impl_ || !impl_->drm_dev) {
        out_error = "runner is not initialized";
        return false;
    }
    struct acd_kext *k = ac_drm_darwin_kext(impl_->drm_dev, nullptr);
    if (!k || !acd_kext_has_timestamp(k)) {
        out_error = "kernel GPU timestamp capability unavailable";
        return false;
    }
    uint64_t ticks = 0ull;
    const int r = acd_kext_query_timestamp(k, &ticks);
    if (r != 0 || ticks == 0ull) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "acd_kext_query_timestamp failed: r=%d", r);
        out_error = msg;
        return false;
    }
    out_gpu_ticks = ticks;
    return true;
#else
    out_error = "sample_gpu_timestamp requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#endif
}

NativeSubmitResult NativeComputeRunner::submit_timestamp_write_async(uint64_t dst_gpu_va,
                                                                     bool inv_l2,
                                                                     uint64_t timeout_ns,
                                                                     uint64_t &out_seq) {
    out_seq = 0ull;
    NativeSubmitResult res;
#ifndef HAVE_AMDGPU_DARWIN
    (void)dst_gpu_va;
    (void)inv_l2;
    (void)timeout_ns;
    res.error = "submit_timestamp_write_async requires macOS build with HAVE_AMDGPU_DARWIN";
    return res;
#else
    if (!initialized_) {
        res.error = "runner is not initialized";
        return res;
    }
    if (dst_gpu_va == 0ull || (dst_gpu_va & 7ull) != 0ull ||
        !gm_native_va_is_canonical_48(dst_gpu_va)) {
        res.error = "timestamp destination GPU VA must be non-zero, 8B-aligned, canonical 48-bit";
        return res;
    }
    reclaim_retired_scratch_bos();
    reclaim_deferred_buffers();

    uint32_t ring_slot = 0u;
    if (!acquire_ib_ring_slot(false, timeout_ns, ring_slot)) {
        res.error = "compute IB ring exhausted for timestamp write";
        return res;
    }
    struct TsSlotGuard {
        NativeInFlightRing *ring = nullptr;
        uint32_t slot = 0u;
        bool active = true;
        ~TsSlotGuard() { if (active && ring) ring->abort(slot); }
    } slot_guard{&impl_->ib_ring, ring_slot, true};
    impl_->slot_kinds[ring_slot] = Impl::SlotKind::Compute;
    const uint64_t ib_slot_off = static_cast<uint64_t>(ring_slot) * kIbSlotBytes;
    auto *ib_slot_cpu = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(ib_bo_.cpu) + ib_slot_off);
    const uint64_t ib_slot_va = ib_bo_.gpu_va + ib_slot_off;

    gm_native_compute_ib_t ib;
    if (!gm_native_ib_init(&ib, ib_slot_cpu,
                           static_cast<uint32_t>(kIbSlotBytes / sizeof(uint32_t))) ||
        !gm_native_ib_emit_release_mem_timestamp(&ib, dst_gpu_va, inv_l2, true) ||
        !gm_native_ib_finalize(&ib)) {
        res.error = "failed to build timestamp RELEASE_MEM IB";
        return res;
    }

    cpu_full_fence();

    struct rdna4n_cs_ib cs_ib = {};
    cs_ib.va_start = ib_slot_va;
    cs_ib.ib_bytes = ib.len_dw * static_cast<uint32_t>(sizeof(uint32_t));
    cs_ib.ip_type = AMDGPU_HW_IP_COMPUTE;

    struct acd_cs_plan plan = {};
    plan.ctx_id = impl_->ctx_id;
    plan.ibs = &cs_ib;
    plan.n_ibs = 1u;
    plan.ring_mask = (1u << ACD_RING_COMPUTE);

    struct rdna4n_cs_timeline_out submit_out = {};
    const int r = ac_drm_darwin_submit_pm4_timeline(impl_->drm_dev, &plan,
                                                    nullptr, 0u, nullptr, 0u,
                                                    timeout_ns, &submit_out);
    if (r != 0) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "timestamp RELEASE_MEM submit failed: %d", r);
        res.error = msg;
        return res;
    }

    impl_->ib_ring.commit(ring_slot, submit_out.seqno);
    slot_guard.active = false;
    out_seq = submit_out.seqno;
    res.ok = true;
    res.used_umq = (submit_out.seqno & kAcdSeqRingUmq) != 0ull;
    impl_->last_compute_used_umq = res.used_umq;
    res.seqno = submit_out.seqno;
    res.ib_ring_slot = ring_slot;
    res.ib_dwords = ib.len_dw;
    res.host_barriers = ib.host_barriers_emitted;
    return res;
#endif
}

#include "gm_native_compute_dispatch_helpers.h"

NativeSubmitResult NativeComputeRunner::run_dispatches(
    const std::vector<NativeDispatchSpec> &dispatches,
    uint64_t timeout_ns) {
    NativeSubmitOptions opts;
    opts.timeout_ns = timeout_ns;
    return run_dispatches_ex(dispatches, opts);
}

NativeSubmitResult NativeComputeRunner::run_dispatches_ex(
    const std::vector<NativeDispatchSpec> &dispatches,
    const NativeSubmitOptions &opts) {
    NativeSubmitOptions sync_opts = opts;
    sync_opts.force_sync_wait = true;
    uint64_t seq = 0ull;
    return run_dispatches_async(dispatches, sync_opts, seq);
}

NativeSubmitResult NativeComputeRunner::run_dispatches_async(
    const std::vector<NativeDispatchSpec> &dispatches,
    const NativeSubmitOptions &opts,
    uint64_t &out_seq) {
    out_seq = 0ull;
    NativeSubmitResult res;
#ifndef HAVE_AMDGPU_DARWIN
    (void)dispatches;
    (void)opts;
    res.error = "run_dispatches_async requires macOS build with HAVE_AMDGPU_DARWIN";
    return res;
#else
    if (!initialized_) {
        res.error = "runner is not initialized";
        return res;
    }
    if (dispatches.empty() && opts.timestamp_writes.empty()) {
        res.error = "empty dispatch list";
        return res;
    }
    for (const auto &tw : opts.timestamp_writes) {
        if (tw.dispatch_index > dispatches.size() ||
            tw.dst_gpu_va == 0ull || (tw.dst_gpu_va & 7ull) != 0ull ||
            !gm_native_va_is_canonical_48(tw.dst_gpu_va)) {
            res.error = "invalid timestamp_write marker in dispatch options";
            return res;
        }
    }
    reclaim_retired_scratch_bos();
    reclaim_deferred_buffers();

    uint32_t max_scratch = 0u;
    for (const auto &d : dispatches) {
        if (!d.kernel || d.kernel->code_va == 0ull) {
            res.error = "dispatch references invalid compiled kernel";
            return res;
        }
        max_scratch = std::max(max_scratch, d.kernel->scratch_bytes_per_wave);
        if (d.partial_kernel && d.partial_kernel->code_va != 0ull) {
            max_scratch = std::max(max_scratch, d.partial_kernel->scratch_bytes_per_wave);
        }
        if (d.kernel->software_partial_variant) {
            max_scratch = std::max(max_scratch,
                                   d.kernel->software_partial_variant->scratch_bytes_per_wave);
        }
    }

    if (max_scratch > 0u) {
        if (!ensure_scratch_bo(max_scratch, opts.timeout_ns, res.error)) {
            return res;
        }
    }
    for (const auto &d : dispatches) {
        if (d.address_check.label.empty()) continue;
        res.error = check_native_addresses(live_ranges_, d.address_check);
        if (res.error.empty() && !live_ranges_.covers(d.kernel->code_va, d.kernel->code_size))
            res.error = d.address_check.label + ": shader code is not in live GPU memory";
        if (res.error.empty() && d.kernel->scratch_bytes_per_wave != 0u &&
            !live_ranges_.covers(scratch_bo_.gpu_va, uint64_t(gpu_profile_.max_scratch_waves) *
                                                         scratch_bytes_per_wave_))
            res.error = d.address_check.label + ": scratch is not in live GPU memory";
        if (!res.error.empty()) return res;
    }

    uint32_t ring_slot = 0u;
    if (!acquire_ib_ring_slot(false, opts.timeout_ns, ring_slot)) {
        res.error = "compute IB ring exhausted (backpressure timeout)";
        return res;
    }
    struct SlotGuard {
        NativeInFlightRing *ring = nullptr;
        uint32_t slot = 0u;
        bool active = true;
        ~SlotGuard() { if (active && ring) ring->abort(slot); }
    } slot_guard{&impl_->ib_ring, ring_slot, true};
    impl_->slot_kinds[ring_slot] = Impl::SlotKind::Compute;
    const uint64_t ib_slot_off = static_cast<uint64_t>(ring_slot) * kIbSlotBytes;
    const uint64_t st_slot_off = static_cast<uint64_t>(ring_slot) * kStageTableSliceBytes;
    auto *ib_slot_cpu = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(ib_bo_.cpu) + ib_slot_off);
    const uint64_t ib_slot_va = ib_bo_.gpu_va + ib_slot_off;
    auto *st_slice_cpu = static_cast<uint8_t *>(stage_table_bo_.cpu) + st_slot_off;
    const uint64_t st_slice_va = stage_table_bo_.gpu_va + st_slot_off;

    const bool hazard_enabled = (opts.hazard_track_override >= 0)
                                    ? (opts.hazard_track_override != 0)
                                    : gm_native_hazard_env_enabled(nullptr);
    const bool partial_tg_enabled = (opts.partial_tg_override >= 0)
                                        ? (opts.partial_tg_override != 0)
                                        : gm_native_partial_tg_env_enabled(nullptr);

    gm_native_compute_ib_t ib;
    if (!gm_native_ib_init(&ib, ib_slot_cpu,
                           static_cast<uint32_t>(kIbSlotBytes / sizeof(uint32_t)))) {
        impl_->ib_ring.abort(ring_slot);
        res.error = "gm_native_ib_init failed";
        return res;
    }

    if (!gm_native_ib_emit_barrier(
            &ib, gm_native_ib_start_barrier_kind(code_icache_dirty_, opts.skip_start_barrier))) {
        impl_->ib_ring.abort(ring_slot);
        res.error = "IB start visibility barrier failed";
        return res;
    }
    code_icache_dirty_ = false;

    const uint64_t active_scratch_va = (max_scratch > 0u) ? scratch_bo_.gpu_va : 0ull;
    const uint32_t active_tmpring = (max_scratch > 0u) ? scratch_tmpring_size_ : 0u;
    if (!gm_native_ib_emit_preamble(&ib, active_scratch_va, active_tmpring) ||
        !gm_native_ib_emit_border_colors(&ib, border_color_bo_.gpu_va)) {
        impl_->ib_ring.abort(ring_slot);
        res.error = "gm_native_ib_emit_preamble failed";
        return res;
    }

    gm_native_hazard_tracker_t hazard;
    gm_native_hazard_init(&hazard, hazard_enabled);

    gm_native_compute_encoder_t enc;
    if (!gm_native_encoder_init(&enc, &ib, &hazard)) {
        res.error = "gm_native_encoder_init failed";
        return res;
    }

    uint64_t next_stage_table_offset = 0ull;
    impl_->stage_table_lru.reset();

    for (size_t idx = 0; idx < dispatches.size(); ++idx) {
        const NativeDispatchSpec &spec = dispatches[idx];
        const bool concurrent = spec.concurrent ||
                                (spec.buffer_access_flags.size() > GM_NATIVE_STAGE_TABLE_MAX_BUFFERS &&
                                 spec.buffer_access_flags[GM_NATIVE_STAGE_TABLE_MAX_BUFFERS] ==
                                     kNativeConcurrentDispatchMarker);
        enc.suppress_auto_hazards = concurrent;
        for (const auto &tw : opts.timestamp_writes) {
            if (tw.dispatch_index == idx) {
                if (!gm_native_ib_emit_release_mem_timestamp(&ib, tw.dst_gpu_va, tw.inv_l2, tw.wb_l2)) {
                    res.error = "gm_native_ib_emit_release_mem_timestamp failed";
                    return res;
                }
            }
        }

        if (spec.barrier_before && idx > 0u) {
            const gm_native_barrier_kind_t bkind =
                spec.is_indirect ? GM_NATIVE_BARRIER_INDIRECT : GM_NATIVE_BARRIER_L0_COHERENT;
            if (!gm_native_ib_emit_barrier(&ib, bkind)) {
                res.error = "explicit compute barrier failed";
                return res;
            }
            gm_native_hazard_on_barrier(&hazard, spec.is_indirect ? GM_NATIVE_HAZARD_INDIRECT
                                                                  : GM_NATIVE_HAZARD_L0_COHERENT);
        }

        /* Build range-accurate hazard access list (buffers + bound textures) for this dispatch. */
        gm_native_bo_access_t h_accesses[kNativeMaxHazardAccesses];
        uint32_t h_count = 0u;
        if (!spec.buffer_ranges.empty()) {
            for (size_t b = 0; b < spec.buffer_ranges.size() && h_count < kNativeMaxHazardAccesses; ++b) {
                const gm_native_bo_access_t &r = spec.buffer_ranges[b];
                if (r.bo_id == 0ull)
                    continue;
                h_accesses[h_count++] = r;
            }
        } else {
            for (size_t b = 0; b < spec.buffer_vas.size() && h_count < kNativeMaxHazardAccesses; ++b) {
                if (spec.buffer_vas[b] == 0ull)
                    continue;
                uint32_t flags = (b < spec.buffer_access_flags.size())
                                     ? spec.buffer_access_flags[b]
                                     : (GM_NATIVE_HAZARD_ACCESS_READ | GM_NATIVE_HAZARD_ACCESS_WRITE);
                h_accesses[h_count].bo_id = spec.buffer_vas[b];
                h_accesses[h_count].offset = 0ull;
                h_accesses[h_count].size = 0ull;
                h_accesses[h_count].flags = flags;
                ++h_count;
            }
        }
        const gm_native_hazard_op_t h_op = {
            h_accesses, h_count,
            spec.kernel->bindings && spec.kernel->bindings->reads_pointers,
            spec.kernel->bindings && spec.kernel->bindings->writes_pointers,
            spec.is_indirect, false,
        };

        /* Plan dispatch regions (single direct/indirect or dispatchThreads partial/decomposed). */
        gm_native_dispatch_threads_plan_t dt_plan = {};
        const NativeCompiledKernel *active_k = spec.kernel;
        if (spec.is_indirect && spec.fold_indirect_grid) {
            if (!spec.folded_kernel || !spec.folded_kernel->folded_indirect_grid ||
                spec.folded_indirect_args_va == 0ull) {
                res.error = "indirect-grid fold pre-pass unavailable; refusing unsafe 3D launch";
                return res;
            }
            active_k = spec.folded_kernel;
        }
        if (spec.use_dispatch_threads) {
            const uint32_t want_threads[3] = {
                spec.dispatch_threads[0] ? spec.dispatch_threads[0] : spec.threads[0] * spec.groups[0],
                spec.dispatch_threads[1] ? spec.dispatch_threads[1] : spec.threads[1] * spec.groups[1],
                spec.dispatch_threads[2] ? spec.dispatch_threads[2] : spec.threads[2] * spec.groups[2],
            };
            const NativeCompiledKernel *partial_k = spec.partial_kernel
                ? spec.partial_kernel : spec.kernel->software_partial_variant.get();
            const bool grid_tiles = spec.uses_grid_tiles || (partial_k && partial_k->uses_grid_tiles);
            const bool has_partial_kernel = partial_k && partial_k->code_va != 0ull;
            if (!gm_native_runner_plan_dispatch_threads(want_threads, spec.threads,
                                                        grid_tiles, partial_tg_enabled,
                                                        has_partial_kernel, &dt_plan)) {
                res.error = "gm_native_plan_dispatch_threads failed";
                return res;
            }
            if (dt_plan.uses_partial_variant && has_partial_kernel) {
                active_k = partial_k;
            }
        } else {
            dt_plan.mode = GM_NATIVE_DT_UNIFORM;
            dt_plan.decomp.count = 1u;
            for (uint32_t a = 0u; a < 3u; ++a) {
                dt_plan.decomp.regions[0].origin[a] = 0u;
                dt_plan.decomp.regions[0].groups[a] = spec.groups[a];
                dt_plan.decomp.regions[0].local[a] = spec.threads[a];
                /* Zero makes threads_per_grid follow the GPU-read group counts. */
                dt_plan.grid_dims[a] = spec.is_indirect    ? 0u
                                       : spec.grid_size[a] ? spec.grid_size[a]
                                                           : (spec.threads[a] * spec.groups[a]);
            }
        }

        const NativeCompiledKernel &k = *active_k;
        if (spec.is_indirect && dt_plan.decomp.count > 1u) {
            res.error = "indirect dispatch cannot use decomposed regions";
            return res;
        }

        for (uint32_t reg_i = 0u; reg_i < dt_plan.decomp.count; ++reg_i) {
            const gm_native_grid_region_t &reg = dt_plan.decomp.regions[reg_i];
            NativeRegionDispatch region_dispatch;
            if (!gm_native_plan_region_dispatch(reg, spec.threads, region_dispatch)) {
                res.error = "invalid decomposed dispatch region";
                return res;
            }
            if (spec.is_indirect && region_dispatch.has_start) {
                res.error = "indirect dispatch cannot apply a decomposed region origin";
                return res;
            }
            uint64_t slot_va = 0ull;
            uint64_t num_wg_va = 0ull;

            if (spec.use_raw_user_data) {
                /* Direct user SGPR ABI (meta compute shaders): no stage table needed. */
            } else if (spec.custom_stage_table_va != 0ull) {
                slot_va = spec.custom_stage_table_va;
                num_wg_va = slot_va + kNumWorkgroupsOffsetInSlot;
            } else if (!spec.is_indirect &&
                       !(spec.kernel->bindings && spec.kernel->bindings->uses_buffer_lengths) &&
                       impl_->stage_table_lru.lookup(
                           spec.buffer_vas.empty() ? nullptr : spec.buffer_vas.data(),
                           static_cast<uint32_t>(spec.buffer_vas.size()),
                           dt_plan.grid_dims, reg.groups, reg.local, slot_va, num_wg_va)) {
                res.stage_table_reuses++;
            } else {
                const bool needs_full_table = k.bindings && k.bindings->uses_buffer_lengths;
                const uint64_t table_bytes = needs_full_table
                                                 ? GM_NATIVE_STAGE_TABLE_ALLOC_BYTES
                                                 : kStageTableSlotStride;
                if (next_stage_table_offset > kStageTableSliceBytes - table_bytes) {
                    impl_->ib_ring.abort(ring_slot);
                    res.error = "stage binding table ring capacity exceeded";
                    return res;
                }
                auto *slot_cpu = st_slice_cpu + next_stage_table_offset;
                slot_va = st_slice_va + next_stage_table_offset;
                if (needs_full_table)
                    std::memset(slot_cpu, 0, static_cast<size_t>(table_bytes));
                if (!gm_native_build_stage_table(
                        slot_cpu,
                        spec.buffer_vas.empty() ? nullptr : spec.buffer_vas.data(),
                        static_cast<uint32_t>(spec.buffer_vas.size()),
                        zero_page_bo_.gpu_va,
                        dt_plan.grid_dims)) {
                    impl_->ib_ring.abort(ring_slot);
                    res.error = "gm_native_build_stage_table failed";
                    return res;
                }
                if (needs_full_table) {
                    for (uint32_t slot = 0u; slot < GM_NATIVE_STAGE_TABLE_MAX_BUFFERS; ++slot) {
                        uint32_t length = 0u;
                        if (slot < spec.buffer_lengths.size())
                            length = spec.buffer_lengths[slot];
                        else if (slot < spec.buffer_vas.size() && spec.buffer_vas[slot] != 0ull)
                            length = UINT32_MAX;
                        std::memcpy(slot_cpu + GM_NATIVE_STAGE_TABLE_BUFFER_LENGTH_BASE + slot * 4u,
                                    &length, sizeof(length));
                    }
                }
                std::memcpy(slot_cpu + kNumWorkgroupsOffsetInSlot, reg.groups, sizeof(reg.groups));
                std::memcpy(slot_cpu + GM_NATIVE_STAGE_TABLE_LOCAL_SIZE_BASE, reg.local, sizeof(reg.local));
                num_wg_va = slot_va + kNumWorkgroupsOffsetInSlot;
                next_stage_table_offset += table_bytes;
                /* An indirect slot receives GPU-written counts and cannot be shared. */
                if (!spec.is_indirect)
                    impl_->stage_table_lru.insert(spec.buffer_vas.empty() ? nullptr : spec.buffer_vas.data(),
                        static_cast<uint32_t>(spec.buffer_vas.size()), dt_plan.grid_dims,
                        reg.groups, reg.local, slot_va, num_wg_va);
            }

            const uint32_t tg_threads = reg.local[0] * reg.local[1] * reg.local[2];
            const uint32_t waves_per_wg = (tg_threads + k.wave_size - 1u) / k.wave_size;
            const uint32_t pure_limits =
                gm_native_derive_compute_resource_limits(&gpu_profile_, waves_per_wg, 0u);
#ifndef NDEBUG
            const uint32_t mesa_limits =
                ac_get_compute_resource_limits(&impl_->rad_info, waves_per_wg, 0u);
            if (pure_limits != mesa_limits) {
                char msg[160];
                std::snprintf(msg, sizeof(msg),
                              "COMPUTE_RESOURCE_LIMITS parity mismatch: pure=0x%08x mesa=0x%08x",
                              pure_limits, mesa_limits);
                res.error = msg;
                return res;
            }
#endif

            gm_native_compute_dispatch_t d = {};
            d.code_va = k.code_va;
            d.rsrc1 = k.rsrc1;
            d.rsrc2 = k.rsrc2;
            const uint32_t static_lds_blocks = (d.rsrc2 >> 15) & 0x1FFu;
            const uint32_t dyn_lds_blocks = gm_native_gfx12_lds_blocks(spec.dynamic_lds_bytes);
            if (spec.dynamic_lds_bytes > GM_NATIVE_GFX12_MAX_LDS_BYTES ||
                static_lds_blocks > GM_NATIVE_GFX12_MAX_LDS_BLOCKS ||
                dyn_lds_blocks > GM_NATIVE_GFX12_MAX_LDS_BLOCKS ||
                static_lds_blocks + dyn_lds_blocks > GM_NATIVE_GFX12_MAX_LDS_BLOCKS) {
                res.error = "combined static+dynamic LDS exceeds GFX12 64 KiB/128-block limit";
                return res;
            }
            if (spec.dynamic_lds_bytes > 0u) {
                const uint32_t total_blocks = static_lds_blocks + dyn_lds_blocks;
                d.rsrc2 = (d.rsrc2 & ~(0x1FFu << 15)) | ((total_blocks & 0x1FFu) << 15);
            }
            d.rsrc3 = k.rsrc3;
            d.compute_resource_limits = pure_limits;
            d.wave_size = k.wave_size;
            d.threads[0] = reg.local[0];
            d.threads[1] = reg.local[1];
            d.threads[2] = reg.local[2];
            d.groups[0] = reg.groups[0];
            d.groups[1] = reg.groups[1];
            d.groups[2] = reg.groups[2];
            d.partial_tg_requested = false;
            d.ordered = spec.ordered;
            d.indirect_num_wg_va = spec.is_indirect ? num_wg_va : 0ull;

            if (spec.use_raw_user_data) {
                if (spec.raw_num_user_sgprs == 0u || spec.raw_num_user_sgprs > 16u) {
                    res.error = "invalid raw_num_user_sgprs";
                    return res;
                }
                std::memcpy(d.user_data, spec.raw_user_data,
                            spec.raw_num_user_sgprs * sizeof(uint32_t));
                d.num_user_sgprs = spec.raw_num_user_sgprs;
            } else {
                const uint64_t s2_s3 = spec.tier2_heap_va ? spec.tier2_heap_va : num_wg_va;
                uint32_t packed_sgprs = 0u;
                if (!gm_native_pack_inline_user_sgprs(
                        slot_va, s2_s3, k.inline_buffer_mask,
                        spec.buffer_vas.empty() ? nullptr : spec.buffer_vas.data(),
                        static_cast<uint32_t>(spec.buffer_vas.size()),
                        zero_page_bo_.gpu_va, d.user_data, &packed_sgprs)) {
                    res.error = "gm_native_pack_inline_user_sgprs failed";
                    return res;
                }
                d.num_user_sgprs = std::max(k.num_user_sgprs, packed_sgprs);
            }

            const gm_native_hazard_op_t *reg_hazard = (!concurrent && reg_i == 0u) ? &h_op : nullptr;
            if (spec.is_indirect) {
                if (!gm_native_encoder_emit_dispatch_indirect(
                        &enc, &d, spec.indirect_args_va,
                        spec.indirect_args_bo_id, spec.indirect_args_offset, reg_hazard,
                        spec.fold_indirect_grid ? spec.folded_indirect_args_va : 0ull)) {
                    res.error = "gm_native_encoder_emit_dispatch_indirect failed";
                    return res;
                }
            } else {
                const gm_native_hazard_op_t *slice_hazard =
                    (!concurrent && reg_i == 0u) ? &h_op : nullptr;
                if (!gm_native_runner_emit_direct_slices(&enc, &d, region_dispatch, slice_hazard)) {
                    res.error = "gm_native_encoder_emit_dispatch failed";
                    return res;
                }
            }
        }
    }

    for (const auto &tw : opts.timestamp_writes) {
        if (tw.dispatch_index == dispatches.size()) {
            if (!gm_native_ib_emit_release_mem_timestamp(&ib, tw.dst_gpu_va, tw.inv_l2, tw.wb_l2)) {
                res.error = "gm_native_ib_emit_release_mem_timestamp (end) failed";
                return res;
            }
        }
    }

    static const char *const kForceIbEndBarrier = std::getenv("GARNET_NATIVE_IB_END_BARRIER");
    const bool has_tl_deps = !opts.waits.empty() || !opts.signals.empty();
    const bool skip_ib_end = gm_native_umq_skip_ib_end_barrier(impl_->last_compute_used_umq, has_tl_deps, kForceIbEndBarrier);
    const bool can_skip_end_wb = opts.skip_end_host_barrier && !has_tl_deps;
    if (!(skip_ib_end ? gm_native_ib_pad_only(&ib)
                      : gm_native_ib_finalize_ex(&ib, can_skip_end_wb ? GM_NATIVE_BARRIER_L0_COHERENT : GM_NATIVE_BARRIER_GL2_WB))) {
        res.error = "gm_native_ib_finalize_ex failed";
        return res;
    }

    cpu_full_fence();

    struct rdna4n_cs_ib cs_ib = {};
    cs_ib.va_start = ib_slot_va;
    cs_ib.ib_bytes = ib.len_dw * static_cast<uint32_t>(sizeof(uint32_t));
    cs_ib.ip_type = AMDGPU_HW_IP_COMPUTE;
    cs_ib.flags = 0u;

    struct acd_cs_plan plan = {};
    plan.ctx_id = impl_->ctx_id;
    plan.ibs = &cs_ib;
    plan.n_ibs = 1u;
    plan.ring_mask = (1u << ACD_RING_COMPUTE);

    struct rdna4n_timeline_dep wire_waits[RDNA4N_TIMELINE_MAX_DEPS] = {};
    struct rdna4n_timeline_dep wire_sigs[RDNA4N_TIMELINE_MAX_DEPS] = {};
    uint32_t n_wire_waits = 0u, n_wire_sigs = 0u;
    if (!opts.waits.empty() || !opts.signals.empty()) {
        std::vector<NativeTimelineDep> pw, ps;
        uint32_t elided = 0u;
        std::string tl_err;
        if (!prepare_timeline_deps(opts.waits, opts.signals, pw, ps, &elided, tl_err)) {
            impl_->ib_ring.abort(ring_slot);
            res.error = tl_err;
            return res;
        }
        n_wire_waits = static_cast<uint32_t>(pw.size());
        n_wire_sigs = static_cast<uint32_t>(ps.size());
        for (uint32_t i = 0u; i < n_wire_waits; ++i) {
            wire_waits[i].handle = pw[i].handle; wire_waits[i].flags = pw[i].flags; wire_waits[i].value = pw[i].value;
        }
        for (uint32_t i = 0u; i < n_wire_sigs; ++i) {
            wire_sigs[i].handle = ps[i].handle; wire_sigs[i].flags = ps[i].flags; wire_sigs[i].value = ps[i].value;
        }
    }

    struct rdna4n_cs_timeline_out submit_out = {};
    int r = ac_drm_darwin_submit_pm4_timeline(
        impl_->drm_dev, &plan,
        n_wire_waits ? wire_waits : nullptr, n_wire_waits,
        n_wire_sigs ? wire_sigs : nullptr, n_wire_sigs,
        opts.timeout_ns, &submit_out);
    if (r != 0) {
        impl_->ib_ring.abort(ring_slot);
        char msg[128];
        std::snprintf(msg, sizeof(msg), "ac_drm_darwin_submit_pm4_timeline failed: %d", r);
        res.error = msg;
        return res;
    }

    if (submit_out.seqno == 0ull) {
        slot_guard.active = false;
        out_seq = 0ull;
        return finish_deferred_submit(ring_slot, opts.signals, opts.timeout_ns, false);
    }
    impl_->ib_ring.commit(ring_slot, submit_out.seqno);
    slot_guard.active = false;
    out_seq = submit_out.seqno;
    for (const auto &s : opts.signals) if (s.event) s.event->note_scheduled(s.value);

    const bool do_sync_wait =
        !opts.force_async_submit && (opts.force_sync_wait || native_sync_submit_enabled());
    if (do_sync_wait) {
        if (!wait_seqno(submit_out.seqno, opts.timeout_ns, res.error)) {
            /* The IB may still be executing after a timeout/device-loss report.
             * Never return its slot to the allocator. */
            impl_->ib_ring.quarantine(ring_slot);
            res.retirement_unconfirmed = true;
            return res;
        }
        reclaim_ib_ring_slots();
    }

    res.ok = true;
    res.used_umq = (submit_out.seqno & kAcdSeqRingUmq) != 0ull;
    impl_->last_compute_used_umq = res.used_umq;
    res.is_sdma = false;
    res.seqno = submit_out.seqno;
    res.ib_ring_slot = ring_slot;
    res.ib_dwords = ib.len_dw;
    res.dispatches_emitted = ib.dispatches_emitted;
    res.l0_barriers = ib.l0_barriers_emitted;
    res.indirect_barriers = ib.indirect_barriers_emitted;
    res.host_barriers = ib.host_barriers_emitted;
    res.barriers_elided = static_cast<uint32_t>(hazard.barriers_elided);
    res.set_sh_elisions = enc.set_sh_elisions;
    res.user_sgpr_elisions = enc.user_sgpr_elisions;
    res.scratch_tmpring_size = active_tmpring;
    res.scratch_va = active_scratch_va;
    return res;
#endif
}

NativeSubmitResult NativeComputeRunner::run_sdma_copies(
    const std::vector<NativeSdmaCopySpec> &copies,
    uint64_t timeout_ns) {
    return submit_sdma_copies(copies, nullptr, timeout_ns, nullptr);
}

NativeSubmitResult NativeComputeRunner::run_sdma_tiled_sub_window(
    const hybrid::TiledSdmaPacket &plan, uint64_t timeout_ns) {
    return submit_sdma_copies({}, &plan, timeout_ns, nullptr, nullptr);
}

NativeSubmitResult NativeComputeRunner::run_sdma_tiled_sub_window_async(
    const hybrid::TiledSdmaPacket &plan, uint64_t timeout_ns, uint64_t &out_seq) {
    out_seq = 0ull;
    return submit_sdma_copies({}, &plan, timeout_ns, &out_seq, nullptr);
}

NativeSubmitResult NativeComputeRunner::run_sdma_linear_sub_window_async(
    const hybrid::LinearSdmaPacket &plan, uint64_t timeout_ns, uint64_t &out_seq) {
    out_seq = 0ull;
    return submit_sdma_copies({}, nullptr, timeout_ns, &out_seq, &plan);
}

NativeSubmitResult NativeComputeRunner::run_sdma_copies_async(
    const std::vector<NativeSdmaCopySpec> &copies,
    uint64_t timeout_ns,
    uint64_t &out_seq,
    const std::vector<NativeTimelineSubmitWait> &waits,
    const std::vector<NativeTimelineSubmitSignal> &signals) {
    out_seq = 0ull;
    return submit_sdma_copies(copies, nullptr, timeout_ns, &out_seq, nullptr, waits, signals);
}

/* The kernel holds a job whose dependency chain is too deep for the GPU and returns no seqno. Only the
 * job's own signals can then tell when its IB slot is free again. */
NativeSubmitResult NativeComputeRunner::finish_deferred_submit(
    uint32_t ring_slot, const std::vector<NativeTimelineSubmitSignal> &signals, uint64_t timeout_ns, bool sdma) {
    NativeSubmitResult res;
    res.is_sdma = sdma;
#ifdef HAVE_AMDGPU_DARWIN
    if (!timeline_signals_reached(signals, timeout_ns)) {
        impl_->ib_ring.quarantine(ring_slot); /* may still run */
        res.retirement_unconfirmed = true;
        res.error = "deferred submit did not confirm completion";
        return res;
    }
    impl_->ib_ring.abort(ring_slot);
    if (sdma) sdma_write_gen_.fetch_add(1ull, std::memory_order_release);
    res.ok = res.completed = true;
#endif
    return res;
}

NativeSubmitResult NativeComputeRunner::submit_sdma_copies(
    const std::vector<NativeSdmaCopySpec> &copies,
    const hybrid::TiledSdmaPacket *tiled,
    uint64_t timeout_ns, uint64_t *async_seq,
    const hybrid::LinearSdmaPacket *linear,
    const std::vector<NativeTimelineSubmitWait> &waits,
    const std::vector<NativeTimelineSubmitSignal> &signals) {
    NativeSubmitResult res;
#ifndef HAVE_AMDGPU_DARWIN
    (void)copies;
    (void)tiled;
    (void)linear;
    (void)waits;
    (void)signals;
    (void)async_seq;
    (void)timeout_ns;
    res.error = "SDMA copy requires macOS build with HAVE_AMDGPU_DARWIN";
    return res;
#else
    if (!initialized_) {
        res.error = "runner is not initialized";
        return res;
    }
    if (tiled && !tiled->valid()) {
        res.error = "invalid SDMA0 tiled copy plan";
        return res;
    }
    if (linear && !linear->valid()) {
        res.error = "invalid SDMA0 linear sub-window copy plan";
        return res;
    }
    if (!tiled && !linear && copies.empty()) {
        res.error = "empty SDMA copy list";
        return res;
    }

    uint32_t ring_slot = 0u;
    if (!acquire_ib_ring_slot(true, timeout_ns, ring_slot)) {
        res.error = "SDMA IB ring exhausted (backpressure timeout)";
        return res;
    }
    impl_->slot_kinds[ring_slot] = Impl::SlotKind::Sdma;
    const uint64_t ib_slot_off = static_cast<uint64_t>(ring_slot) * kIbSlotBytes;
    auto *ib_buf = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(ib_bo_.cpu) + ib_slot_off);
    const uint64_t ib_slot_va = ib_bo_.gpu_va + ib_slot_off;
    const uint32_t cap_dw = static_cast<uint32_t>(kIbSlotBytes / sizeof(uint32_t));
    uint32_t len_dw = 0u;

    if (tiled) {
        static_assert(GM_NATIVE_SDMA7_T2T_DWORDS + GM_NATIVE_SDMA7_GCR_REQ_DWORDS + 7u <= cap_dw);
        len_dw = tiled->dwords;
        std::memcpy(ib_buf, tiled->data, len_dw * sizeof(uint32_t));
    } else if (linear) {
        static_assert(GM_NATIVE_SDMA7_LINEAR_SW_DWORDS + GM_NATIVE_SDMA7_GCR_REQ_DWORDS + 7u <= cap_dw);
        len_dw = linear->dwords;
        std::memcpy(ib_buf, linear->data, len_dw * sizeof(uint32_t));
    }
    for (const auto &c : copies) {
        if (len_dw + GM_NATIVE_SDMA7_COPY_LINEAR_DWORDS + GM_NATIVE_SDMA7_GCR_REQ_DWORDS + 8u > cap_dw) {
            impl_->ib_ring.abort(ring_slot);
            res.error = "SDMA IB overflow";
            return res;
        }
        if (!gm_native_sdma7_build_copy_linear(&ib_buf[len_dw], c.src_va, c.dst_va, c.byte_count, false)) {
            impl_->ib_ring.abort(ring_slot);
            res.error = "gm_native_sdma7_build_copy_linear rejected request";
            return res;
        }
        len_dw += GM_NATIVE_SDMA7_COPY_LINEAR_DWORDS;
    }
    len_dw += gm_native_sdma7_build_gcr_req(&ib_buf[len_dw]);
    while ((len_dw & 7u) != 0u) {
        ib_buf[len_dw++] = GM_NATIVE_SDMA7_OP_NOP;
    }

    cpu_full_fence();

    struct drm_amdgpu_cs_chunk_ib ib_data = {};
    ib_data.va_start = ib_slot_va;
    ib_data.ib_bytes = len_dw * static_cast<uint32_t>(sizeof(uint32_t));
    ib_data.ip_type = AMDGPU_HW_IP_DMA;
    ib_data.ip_instance = 0u;
    ib_data.ring = 0u;
    ib_data.flags = 0u;

    struct drm_amdgpu_cs_chunk chunk = {};
    chunk.chunk_id = AMDGPU_CHUNK_ID_IB;
    chunk.length_dw = sizeof(ib_data) / sizeof(uint32_t);
    chunk.chunk_data = reinterpret_cast<uint64_t>(&ib_data);

    uint64_t seqno = 0ull;
    int r = 0;
    std::string tl_err;
    if (!waits.empty() || !signals.empty()) {
        r = gm_native_sdma_submit_ib_timeline(impl_->drm_dev, impl_->ctx_id, ib_slot_va, len_dw,
                                              waits, signals, timeout_ns, seqno, tl_err);
    } else {
        r = ac_drm_cs_submit_raw2(impl_->drm_dev, impl_->ctx_id, 0u, 1u, &chunk, &seqno);
    }
    if (r != 0) {
        res.sdma_errno = r;
        impl_->ib_ring.abort(ring_slot);
        if (!tiled && !linear && gm_native_sdma_errno_should_fallback_compute(r)) {
            NativeSubmitResult fb = run_compute_buffer_copies(copies, timeout_ns, async_seq, waits, signals);
            if (!fb.ok) fb.sdma_errno = r;
            return fb;
        }
        if (!tl_err.empty()) {
            res.error = tl_err;
        } else {
            char msg[128];
            std::snprintf(msg, sizeof(msg), "SDMA ac_drm_cs_submit_raw2 failed: %d", r);
            res.error = msg;
        }
        return res;
    }
    if (!gm_native_sdma_seqno_commit_safe(seqno)) return finish_deferred_submit(ring_slot, signals, timeout_ns, true);
    impl_->ib_ring.commit(ring_slot, seqno);
    for (const auto &s : signals) if (s.event) s.event->note_scheduled(s.value);
    if (async_seq) *async_seq = seqno;

    if (!async_seq || native_sync_submit_enabled()) {
        if (!wait_sdma_seqno(seqno, timeout_ns, res.error)) {
            impl_->ib_ring.quarantine(ring_slot);
            res.retirement_unconfirmed = true;
            return res;
        }
        reclaim_ib_ring_slots();
    }

    res.ok = true;
    res.used_umq = false;
    res.is_sdma = true;
    sdma_write_gen_.fetch_add(1ull, std::memory_order_release);
    res.seqno = seqno;
    res.ib_ring_slot = ring_slot;
    res.ib_dwords = len_dw;
    res.dispatches_emitted = (tiled || linear) ? 1u : static_cast<uint32_t>(copies.size());
    return res;
#endif
}

NativeSubmitResult NativeComputeRunner::run_sdma_const_fills(
    const std::vector<NativeSdmaFillSpec> &fills,
    uint64_t timeout_ns) {
    return submit_sdma_const_fills(fills, timeout_ns, nullptr);
}

NativeSubmitResult NativeComputeRunner::run_sdma_const_fills_async(
    const std::vector<NativeSdmaFillSpec> &fills,
    uint64_t timeout_ns,
    uint64_t &out_seq,
    const std::vector<NativeTimelineSubmitWait> &waits,
    const std::vector<NativeTimelineSubmitSignal> &signals) {
    out_seq = 0ull;
    return submit_sdma_const_fills(fills, timeout_ns, &out_seq, waits, signals);
}

NativeSubmitResult NativeComputeRunner::submit_sdma_const_fills(
    const std::vector<NativeSdmaFillSpec> &fills,
    uint64_t timeout_ns,
    uint64_t *async_seq,
    const std::vector<NativeTimelineSubmitWait> &waits,
    const std::vector<NativeTimelineSubmitSignal> &signals) {
    NativeSubmitResult res;
#ifndef HAVE_AMDGPU_DARWIN
    (void)fills;
    (void)waits;
    (void)signals;
    (void)timeout_ns;
    (void)async_seq;
    res.error = "run_sdma_const_fills requires macOS build with HAVE_AMDGPU_DARWIN";
    return res;
#else
    if (!initialized_) {
        res.error = "runner is not initialized";
        return res;
    }
    if (fills.empty()) {
        res.error = "empty SDMA const fill list";
        return res;
    }

    uint32_t ring_slot = 0u;
    if (!acquire_ib_ring_slot(true, timeout_ns, ring_slot)) {
        res.error = "SDMA IB ring exhausted (backpressure timeout)";
        return res;
    }
    impl_->slot_kinds[ring_slot] = Impl::SlotKind::Sdma;
    const uint64_t ib_slot_off = static_cast<uint64_t>(ring_slot) * kIbSlotBytes;
    auto *ib_buf = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(ib_bo_.cpu) + ib_slot_off);
    const uint64_t ib_slot_va = ib_bo_.gpu_va + ib_slot_off;
    const uint32_t cap_dw = static_cast<uint32_t>(kIbSlotBytes / sizeof(uint32_t));
    uint32_t len_dw = 0u;

    /* Emit GFX12 SDMA v7.0 CONSTANT_FILL packets (5 DW each) + trailing GCR_REQ. */
    for (const auto &f : fills) {
        if (len_dw + GM_NATIVE_SDMA7_CONST_FILL_DWORDS + GM_NATIVE_SDMA7_GCR_REQ_DWORDS + 8u > cap_dw) {
            impl_->ib_ring.abort(ring_slot);
            res.error = "SDMA IB overflow";
            return res;
        }
        if (!gm_native_sdma7_build_const_fill(&ib_buf[len_dw], f.dst_va, f.byte_count, f.u32_value)) {
            impl_->ib_ring.abort(ring_slot);
            res.error = "gm_native_sdma7_build_const_fill rejected request";
            return res;
        }
        len_dw += GM_NATIVE_SDMA7_CONST_FILL_DWORDS;
    }
    len_dw += gm_native_sdma7_build_gcr_req(&ib_buf[len_dw]);
    while ((len_dw & 7u) != 0u) {
        ib_buf[len_dw++] = GM_NATIVE_SDMA7_OP_NOP;
    }

    cpu_full_fence();

    struct drm_amdgpu_cs_chunk_ib ib_data = {};
    ib_data.va_start = ib_slot_va;
    ib_data.ib_bytes = len_dw * static_cast<uint32_t>(sizeof(uint32_t));
    ib_data.ip_type = AMDGPU_HW_IP_DMA;
    ib_data.ip_instance = 0u;
    ib_data.ring = 0u;
    ib_data.flags = 0u;

    struct drm_amdgpu_cs_chunk chunk = {};
    chunk.chunk_id = AMDGPU_CHUNK_ID_IB;
    chunk.length_dw = sizeof(ib_data) / sizeof(uint32_t);
    chunk.chunk_data = reinterpret_cast<uint64_t>(&ib_data);

    uint64_t seqno = 0ull;
    int r = 0;
    std::string tl_err;
    if (!waits.empty() || !signals.empty()) {
        r = gm_native_sdma_submit_ib_timeline(impl_->drm_dev, impl_->ctx_id, ib_slot_va, len_dw,
                                              waits, signals, timeout_ns, seqno, tl_err);
    } else {
        r = ac_drm_cs_submit_raw2(impl_->drm_dev, impl_->ctx_id, 0u, 1u, &chunk, &seqno);
    }
    if (r != 0) {
        res.sdma_errno = r;
        impl_->ib_ring.abort(ring_slot);
        if (gm_native_sdma_errno_should_fallback_compute(r)) {
            NativeSubmitResult fb = run_compute_buffer_fills(fills, timeout_ns, async_seq, waits, signals);
            if (!fb.ok) fb.sdma_errno = r;
            return fb;
        }
        if (!tl_err.empty()) {
            res.error = tl_err;
        } else {
            char msg[128];
            std::snprintf(msg, sizeof(msg), "SDMA const fill ac_drm_cs_submit_raw2 failed: %d", r);
            res.error = msg;
        }
        return res;
    }
    if (!gm_native_sdma_seqno_commit_safe(seqno)) return finish_deferred_submit(ring_slot, signals, timeout_ns, true);
    impl_->ib_ring.commit(ring_slot, seqno);
    for (const auto &s : signals) if (s.event) s.event->note_scheduled(s.value);
    if (async_seq) {
        *async_seq = seqno;
    }
    if (!async_seq || native_sync_submit_enabled()) {
        if (!wait_sdma_seqno(seqno, timeout_ns, res.error)) {
            impl_->ib_ring.quarantine(ring_slot);
            res.retirement_unconfirmed = true;
            return res;
        }
        reclaim_ib_ring_slots();
    }

    res.ok = true;
    res.used_umq = false;
    res.is_sdma = true;
    sdma_write_gen_.fetch_add(1ull, std::memory_order_release);
    res.seqno = seqno;
    res.ib_ring_slot = ring_slot;
    res.ib_dwords = len_dw;
    res.dispatches_emitted = static_cast<uint32_t>(fills.size());
    return res;
#endif
}

bool NativeComputeRunner::acquire_ib_ring_slot(bool for_sdma, uint64_t timeout_ns, uint32_t &out_slot) {
#ifndef HAVE_AMDGPU_DARWIN
    (void)for_sdma; (void)timeout_ns; (void)out_slot;
    return false;
#else
    (void)for_sdma;
    auto is_done = [this](uint32_t slot, uint64_t seq) {
        return (impl_->slot_kinds[slot] == Impl::SlotKind::Sdma)
                   ? is_sdma_seq_retired(seq)
                   : is_seq_retired(seq);
    };
    auto wait_one = [this](uint32_t slot, uint64_t seq, uint64_t rem_ns) {
        std::string werr;
        return (impl_->slot_kinds[slot] == Impl::SlotKind::Sdma)
                   ? wait_sdma_seqno(seq, rem_ns, werr)
                   : wait_seqno(seq, rem_ns, werr);
    };
    return impl_->ib_ring.acquire_with_backpressure_slots(is_done, wait_one, timeout_ns, out_slot);
#endif
}

void NativeComputeRunner::reclaim_ib_ring_slots() {
#ifdef HAVE_AMDGPU_DARWIN
    auto is_done = [this](uint32_t slot, uint64_t seq) {
        return (impl_->slot_kinds[slot] == Impl::SlotKind::Sdma)
                   ? is_sdma_seq_retired(seq)
                   : is_seq_retired(seq);
    };
    (void)impl_->ib_ring.reclaim_slots(is_done);
#endif
}

NativeSubmitResult NativeComputeRunner::run_compute_const_fills(
    const std::vector<NativeSdmaFillSpec> &fills,
    uint64_t timeout_ns) {
    return run_compute_buffer_fills(fills, timeout_ns, nullptr);
}

const NativeCompiledKernel *NativeComputeRunner::ensure_internal_meta_copy(std::string &out_error) {
    if (!impl_) { out_error = "runner unavailable"; return nullptr; }
    if (impl_->meta_copy_ready) return &impl_->meta_copy_kernel;
    if (!compile_meta_buffer_copy(impl_->meta_copy_kernel, out_error)) return nullptr;
    impl_->meta_copy_ready = true;
    return &impl_->meta_copy_kernel;
}

const NativeCompiledKernel *NativeComputeRunner::ensure_internal_meta_fill(std::string &out_error) {
    if (!impl_) { out_error = "runner unavailable"; return nullptr; }
    if (impl_->meta_fill_ready) return &impl_->meta_fill_kernel;
    if (!compile_meta_buffer_fill(impl_->meta_fill_kernel, out_error)) return nullptr;
    impl_->meta_fill_ready = true;
    return &impl_->meta_fill_kernel;
}

NativeSubmitResult NativeComputeRunner::run_compute_buffer_copies(
    const std::vector<NativeSdmaCopySpec> &copies, uint64_t timeout_ns, uint64_t *async_seq,
    const std::vector<NativeTimelineSubmitWait> &waits,
    const std::vector<NativeTimelineSubmitSignal> &signals) {
    NativeSubmitResult res;
    if (!initialized_) { res.error = "runner is not initialized"; return res; }
    if (copies.empty()) { res.error = "empty compute copy list"; return res; }
    const NativeCompiledKernel *k = ensure_internal_meta_copy(res.error);
    if (!k) return res;
    std::vector<NativeDispatchSpec> specs;
    specs.reserve(copies.size());
    for (const auto &c : copies) {
        if (c.byte_count == 0ull) continue;
        NativeDispatchSpec sp{};
        sp.kernel = k;
        sp.threads[0] = 64u;
        sp.groups[0] = gm_native_compute_blit_groups_x(c.byte_count);
        sp.use_raw_user_data = true;
        sp.raw_num_user_sgprs = 6u;
        gm_native_compute_blit_pack_copy_sgprs(c.src_va, c.dst_va, c.byte_count, sp.raw_user_data);
        specs.push_back(sp);
    }
    if (specs.empty()) { res.ok = true; res.completed = true; return res; }
    NativeSubmitOptions opts{};
    opts.timeout_ns = timeout_ns;
    opts.force_sync_wait = (async_seq == nullptr);
    opts.waits = waits;
    opts.signals = signals;
    uint64_t cseq = 0ull;
    res = run_dispatches_async(specs, opts, cseq);
    res.is_sdma = false;
    if (res.ok && async_seq) *async_seq = cseq;
    return res;
}

NativeSubmitResult NativeComputeRunner::run_compute_buffer_fills(
    const std::vector<NativeSdmaFillSpec> &fills, uint64_t timeout_ns, uint64_t *async_seq,
    const std::vector<NativeTimelineSubmitWait> &waits,
    const std::vector<NativeTimelineSubmitSignal> &signals) {
    NativeSubmitResult res;
    if (!initialized_) { res.error = "runner is not initialized"; return res; }
    if (fills.empty()) { res.error = "empty compute fill list"; return res; }
    const NativeCompiledKernel *k = ensure_internal_meta_fill(res.error);
    if (!k) return res;
    std::vector<NativeDispatchSpec> specs;
    specs.reserve(fills.size());
    for (const auto &f : fills) {
        if (f.byte_count == 0ull) continue;
        NativeDispatchSpec sp{};
        sp.kernel = k;
        sp.threads[0] = 64u;
        sp.groups[0] = gm_native_compute_blit_groups_x(f.byte_count);
        sp.use_raw_user_data = true;
        sp.raw_num_user_sgprs = 5u;
        gm_native_compute_blit_pack_fill_u32_sgprs(f.dst_va, f.byte_count, f.u32_value, sp.raw_user_data);
        specs.push_back(sp);
    }
    if (specs.empty()) { res.ok = true; res.completed = true; return res; }
    NativeSubmitOptions opts{};
    opts.timeout_ns = timeout_ns;
    opts.force_sync_wait = (async_seq == nullptr);
    opts.waits = waits;
    opts.signals = signals;
    uint64_t cseq = 0ull;
    res = run_dispatches_async(specs, opts, cseq);
    res.is_sdma = false;
    if (res.ok && async_seq) *async_seq = cseq;
    return res;
}

bool NativeComputeRunner::compile_meta_buffer_copy(NativeCompiledKernel &out_kernel,
                                                   std::string &out_error) {
    out_kernel = {};
    if (!initialized_) { out_error = "runner is not initialized"; return false; }
    gm_meta_compile_options mopts;
    mopts.record_asm = false;
    mopts.record_ir = false;
    gm_aco_compiled_shader compiled = gm_meta_compile_buffer_copy(impl_->rad_info.family, mopts);
    if (!compiled.ok || compiled.code.empty()) {
        out_error = "gm_meta_compile_buffer_copy failed: " + compiled.error;
        return false;
    }
    NativeShaderUploadDesc udesc;
    udesc.name = "gm_meta_buffer_copy";
    udesc.code = compiled.code.data();
    udesc.code_dwords = compiled.code.size();
    udesc.exec_size_bytes = compiled.exec_size;
    udesc.wave_size = compiled.wave_size ? compiled.wave_size : 64u;
    udesc.num_vgprs = std::max<uint32_t>(compiled.config.num_vgprs, 1u);
    udesc.num_sgprs = compiled.config.num_sgprs;
    udesc.num_shared_vgprs = compiled.config.num_shared_vgprs;
    udesc.float_mode = compiled.config.float_mode;
    udesc.lds_bytes = compiled.config.lds_size;
    udesc.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    udesc.wgp_mode = compiled.config.wgp_mode;
    udesc.num_user_sgprs = 6u;
    if (!upload_compiled_shader(udesc, out_kernel, out_error)) return false;
    out_kernel.disasm = std::move(compiled.disasm);
    return true;
}

bool NativeComputeRunner::compile_meta_buffer_fill(NativeCompiledKernel &out_kernel,
                                                   std::string &out_error) {
    out_kernel = {};
    if (!initialized_) { out_error = "runner is not initialized"; return false; }
    gm_meta_compile_options mopts;
    mopts.record_asm = false;
    mopts.record_ir = false;
    gm_aco_compiled_shader compiled = gm_meta_compile_buffer_fill(impl_->rad_info.family, mopts);
    if (!compiled.ok || compiled.code.empty()) {
        out_error = "gm_meta_compile_buffer_fill failed: " + compiled.error;
        return false;
    }
    NativeShaderUploadDesc udesc;
    udesc.name = "gm_meta_buffer_fill";
    udesc.code = compiled.code.data();
    udesc.code_dwords = compiled.code.size();
    udesc.exec_size_bytes = compiled.exec_size;
    udesc.wave_size = compiled.wave_size ? compiled.wave_size : 64u;
    udesc.num_vgprs = std::max<uint32_t>(compiled.config.num_vgprs, 1u);
    udesc.num_sgprs = compiled.config.num_sgprs;
    udesc.num_shared_vgprs = compiled.config.num_shared_vgprs;
    udesc.float_mode = compiled.config.float_mode;
    udesc.lds_bytes = compiled.config.lds_size;
    udesc.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    udesc.wgp_mode = compiled.config.wgp_mode;
    udesc.num_user_sgprs = 5u;
    return upload_compiled_shader(udesc, out_kernel, out_error);
}

bool NativeComputeRunner::compile_meta_icb_expand(bool draw, NativeCompiledKernel &out_kernel,
                                                  std::string &out_error) {
    out_kernel = {};
    if (!initialized_) { out_error = "runner is not initialized"; return false; }
    gm_meta_compile_options mopts;
    mopts.record_asm = false;
    mopts.record_ir = false;
    gm_aco_compiled_shader compiled =
        draw ? gm_meta_compile_icb_expand_draw(impl_->rad_info.family, mopts)
             : gm_meta_compile_icb_expand_compute(impl_->rad_info.family, mopts);
    if (!compiled.ok || compiled.code.empty()) {
        out_error = "ICB expander compile failed: " + compiled.error;
        return false;
    }
    NativeShaderUploadDesc udesc;
    udesc.name = draw ? "gm_meta_icb_expand_draw" : "gm_meta_icb_expand_compute";
    udesc.code = compiled.code.data();
    udesc.code_dwords = compiled.code.size();
    udesc.exec_size_bytes = compiled.exec_size;
    udesc.wave_size = compiled.wave_size ? compiled.wave_size : 64u;
    udesc.num_vgprs = std::max<uint32_t>(compiled.config.num_vgprs, 1u);
    udesc.num_sgprs = compiled.config.num_sgprs;
    udesc.num_shared_vgprs = compiled.config.num_shared_vgprs;
    udesc.spilled_vgprs = compiled.config.spilled_vgprs;
    udesc.spilled_sgprs = compiled.config.spilled_sgprs;
    udesc.float_mode = compiled.config.float_mode;
    udesc.lds_bytes = compiled.config.lds_size;
    udesc.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    udesc.wgp_mode = compiled.config.wgp_mode;
    udesc.num_user_sgprs = compiled.num_user_sgprs ? compiled.num_user_sgprs : 4u;
    udesc.inline_buffer_mask = compiled.inline_buffer_mask;
    udesc.uses_tg_size_sgpr = compiled.uses_tg_size_sgpr;
    udesc.uses_grid_tiles = compiled.uses_grid_tiles;
    if (!upload_compiled_shader(udesc, out_kernel, out_error)) return false;
    out_kernel.disasm = std::move(compiled.disasm);
    return true;
}

NativeSubmitResult NativeComputeRunner::run_meta_buffer_copies(
    const NativeCompiledKernel &k,
    const std::vector<NativeSdmaCopySpec> &copies,
    const NativeSubmitOptions &opts) {
    return submit_meta_copies(k, copies, nullptr, opts);
}

NativeSubmitResult NativeComputeRunner::run_meta_image_copy(const NativeCompiledKernel &kernel,
                                                             const ImageCopy &copy) {
    return submit_meta_copies(kernel, {}, &copy, {});
}

NativeSubmitResult NativeComputeRunner::submit_meta_copies(
    const NativeCompiledKernel &k, const std::vector<NativeSdmaCopySpec> &copies,
    const ImageCopy *image, const NativeSubmitOptions &opts) {
    NativeSubmitResult res;
#ifndef HAVE_AMDGPU_DARWIN
    (void)k; (void)copies; (void)image; (void)opts;
    res.error = "meta copies require HAVE_AMDGPU_DARWIN";
    return res;
#else
    if (!initialized_ || k.code_va == 0ull || (!image && copies.empty()) ||
        (image && (!image->groups[0] || !image->groups[1] || !image->groups[2] || k.num_user_sgprs != 2))) {
        res.error = "invalid meta copy request";
        return res;
    }

    uint32_t ring_slot = 0u;
    if (!acquire_ib_ring_slot(false, opts.timeout_ns, ring_slot)) {
        res.error = "compute IB ring exhausted for meta buffer copy";
        return res;
    }
    struct MetaSlotGuard {
        NativeInFlightRing *ring = nullptr;
        uint32_t slot = 0u;
        bool active = true;
        ~MetaSlotGuard() { if (active && ring) ring->abort(slot); }
    } slot_guard{&impl_->ib_ring, ring_slot, true};
    impl_->slot_kinds[ring_slot] = Impl::SlotKind::Compute;
    const uint64_t ib_slot_off = static_cast<uint64_t>(ring_slot) * kIbSlotBytes;
    auto *ib_slot_cpu = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(ib_bo_.cpu) + ib_slot_off);
    const uint64_t ib_slot_va = ib_bo_.gpu_va + ib_slot_off;

    gm_native_compute_ib_t ib;
    if (!gm_native_ib_init(&ib, ib_slot_cpu,
                           static_cast<uint32_t>(kIbSlotBytes / sizeof(uint32_t)))) {
        res.error = "gm_native_ib_init failed";
        return res;
    }
    if (!gm_native_ib_emit_barrier(
            &ib, gm_native_ib_start_barrier_kind(code_icache_dirty_, opts.skip_start_barrier))) {
        res.error = "IB start barrier failed";
        return res;
    }
    code_icache_dirty_ = false;
    if (!gm_native_ib_emit_preamble(&ib, 0ull, 0u) ||
        !gm_native_ib_emit_border_colors(&ib, border_color_bo_.gpu_va)) {
        res.error = "IB preamble failed";
        return res;
    }

    const bool hazard_enabled = (opts.hazard_track_override >= 0)
                                    ? (opts.hazard_track_override != 0)
                                    : gm_native_hazard_env_enabled(nullptr);
    gm_native_hazard_tracker_t hazard;
    gm_native_hazard_init(&hazard, hazard_enabled);

    gm_native_compute_encoder_t enc;
    gm_native_encoder_init(&enc, &ib, &hazard);

    const uint32_t limits = gm_native_derive_compute_resource_limits(&gpu_profile_, 1u, 0u);
    gm_native_compute_dispatch_t base = {};
    base.code_va = k.code_va;
    base.rsrc1 = k.rsrc1;
    base.rsrc2 = k.rsrc2;
    base.rsrc3 = k.rsrc3;
    base.compute_resource_limits = limits;
    base.wave_size = k.wave_size;
    if (image) {
        /* Retire the descriptor pair with the same ring slot as the dispatch. */
        const uint64_t offset = static_cast<uint64_t>(ring_slot) * kStageTableSliceBytes;
        const uint64_t va = stage_table_bo_.gpu_va + offset;
        static_assert(sizeof(image->table) <= kStageTableSliceBytes, "image copy table");
        std::memcpy(static_cast<uint8_t *>(stage_table_bo_.cpu) + offset, image->table, sizeof(image->table));
        auto d = base;
        d.threads[0] = d.threads[1] = 8;
        d.threads[2] = 1;
        for (unsigned i = 0; i < 3; ++i) d.groups[i] = image->groups[i];
        d.user_data[0] = static_cast<uint32_t>(va);
        d.user_data[1] = static_cast<uint32_t>(va >> 32);
        d.num_user_sgprs = k.num_user_sgprs;
        const gm_native_hazard_op_t op = {nullptr, 0u, true, true, false, false};
        if (!gm_native_encoder_emit_dispatch(&enc, &d, &op)) {
            res.error = "meta image copy emit failed";
            return res;
        }
    }
    for (const auto &c : copies) {
        const gm_native_bo_access_t acc[2] = {
            {c.src_va, 0ull, c.byte_count, GM_NATIVE_HAZARD_ACCESS_READ},
            {c.dst_va, 0ull, c.byte_count, GM_NATIVE_HAZARD_ACCESS_WRITE},
        };
        const gm_native_hazard_op_t h_op = {acc, 2u, false, false, false, false};

        auto d = base;
        d.threads[0] = 64u; d.threads[1] = 1u; d.threads[2] = 1u;
        d.groups[0] = static_cast<uint32_t>((c.byte_count + 1023ull) / 1024ull);
        d.groups[1] = 1u; d.groups[2] = 1u;
        d.user_data[0] = static_cast<uint32_t>(c.src_va & 0xFFFFFFFFull);
        d.user_data[1] = static_cast<uint32_t>(c.src_va >> 32);
        d.user_data[2] = static_cast<uint32_t>(c.dst_va & 0xFFFFFFFFull);
        d.user_data[3] = static_cast<uint32_t>(c.dst_va >> 32);
        d.user_data[4] = static_cast<uint32_t>(c.byte_count & 0xFFFFFFFFull);
        d.user_data[5] = static_cast<uint32_t>(c.byte_count >> 32);
        d.num_user_sgprs = 6u;

        if (!gm_native_encoder_emit_dispatch(&enc, &d, &h_op)) {
            res.error = "meta buffer copy emit failed";
            return res;
        }
    }

    static const char *const kForceIbEndBarrier = std::getenv("GARNET_NATIVE_IB_END_BARRIER");
    const bool has_tl_deps = !opts.waits.empty() || !opts.signals.empty();
    const bool skip_ib_end = gm_native_umq_skip_ib_end_barrier(impl_->last_compute_used_umq, has_tl_deps, kForceIbEndBarrier);
    const bool can_skip_end_wb = opts.skip_end_host_barrier && !has_tl_deps;
    if (!(skip_ib_end ? gm_native_ib_pad_only(&ib)
                      : gm_native_ib_finalize_ex(&ib, can_skip_end_wb ? GM_NATIVE_BARRIER_L0_COHERENT : GM_NATIVE_BARRIER_GL2_WB))) {
        res.error = "gm_native_ib_finalize_ex failed";
        return res;
    }

    cpu_full_fence();

    struct rdna4n_cs_ib cs_ib = {};
    cs_ib.va_start = ib_slot_va;
    cs_ib.ib_bytes = ib.len_dw * static_cast<uint32_t>(sizeof(uint32_t));
    cs_ib.ip_type = AMDGPU_HW_IP_COMPUTE;

    struct acd_cs_plan plan = {};
    plan.ctx_id = impl_->ctx_id;
    plan.ibs = &cs_ib;
    plan.n_ibs = 1u;
    plan.ring_mask = (1u << ACD_RING_COMPUTE);

    struct rdna4n_cs_timeline_out submit_out = {};
    int r = ac_drm_darwin_submit_pm4_timeline(impl_->drm_dev, &plan,
                                              nullptr, 0u, nullptr, 0u,
                                              opts.timeout_ns, &submit_out);
    if (r != 0) {
        res.error = "meta copy submit failed";
        return res;
    }
    impl_->ib_ring.commit(ring_slot, submit_out.seqno);
    slot_guard.active = false;
    if (!wait_seqno(submit_out.seqno, opts.timeout_ns, res.error)) {
        return res;
    }
    reclaim_ib_ring_slots();

    res.ok = true;
    res.used_umq = (submit_out.seqno & kAcdSeqRingUmq) != 0ull;
    impl_->last_compute_used_umq = res.used_umq;
    res.seqno = submit_out.seqno;
    res.ib_dwords = ib.len_dw;
    res.dispatches_emitted = ib.dispatches_emitted;
    res.l0_barriers = ib.l0_barriers_emitted;
    res.set_sh_elisions = enc.set_sh_elisions;
    res.user_sgpr_elisions = enc.user_sgpr_elisions;
    return res;
#endif
}
} // namespace gm::native
