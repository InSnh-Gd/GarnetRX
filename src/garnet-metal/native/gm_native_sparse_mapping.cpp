// SPDX-License-Identifier: MIT
#include "gm_native_sparse_mapping.h"
#include <cstdio>
#include "gm_native_compute_runner.h"

#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
#include "gm_mesa_aco_bridge.h"
#include "gm_native_mem.h"
#include "amd/common/ac_linux_drm.h"
#include "amd/common/darwin/ac_darwin_kext.h"
extern "C" struct acd_kext *ac_drm_darwin_kext(struct ac_drm_device *, uint32_t *);
#endif

namespace gm::native {
namespace {
constexpr uint64_t drm_prt = 0x10;
constexpr uint64_t drm_rw_nc = 0x26;
#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
static_assert(drm_prt == AMDGPU_VM_PAGE_PRT);
static_assert(drm_rw_nc == (AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE | AMDGPU_VM_MTYPE_NC));
static_assert(kAmdgpuVaOpMap == AMDGPU_VA_OP_MAP && kAmdgpuVaOpClear == AMDGPU_VA_OP_CLEAR &&
              kAmdgpuVaOpReplace == AMDGPU_VA_OP_REPLACE);
#endif
}

namespace {
#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
std::shared_ptr<ac_drm_device> open_sparse_device(NativeComputeRunner &runner, std::string &error) {
    // Mesa's Darwin device handles share a VM. Check that this handle actually
    // refers to the runner's session before issuing any GEM VA operations.
    ac_drm_device *raw = nullptr;
    uint32_t major = 0, minor = 0;
    (void)acd_kext_set_service_class(
        native_darwin_service_class(native_process_is_window_server()));
    if (ac_drm_device_initialize(-1, false, &major, &minor, &raw) || !raw) {
        error = "cannot open sparse VM backend";
        return {};
    }
    std::shared_ptr<ac_drm_device> dev(raw, ac_drm_device_deinitialize);
    if (!runner.timeline_backend().ctx || ac_drm_darwin_kext(raw, nullptr) != runner.timeline_backend().ctx ||
        !ac_drm_darwin_has_vm_prt(raw)) {
        error = "sparse VM session mismatch or missing PRT support";
        return {};
    }
    return dev;
}
#endif
} // namespace

SparsePages::Submit make_sparse_vm_submit(NativeComputeRunner &runner, std::shared_ptr<const NativeSparseVa> range,
                                          std::string &error) {
#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
    auto dev = open_sparse_device(runner, error);
    if (!dev) return {};
    return [dev, range](const NativeVmVaOp &op) {
        const uint64_t flags = op.vm_flags == kVmFlagPrt ? drm_prt : op.vm_flags ? drm_rw_nc : 0;
        return ac_drm_bo_va_op_raw(dev.get(), op.bo_handle, op.offset_in_bo, op.map_size, op.va_address, flags,
                                   op.operation);
    };
#else
    (void)runner; (void)range;
    error = "sparse mapping requires Darwin";
    return {};
#endif
}

bool NativeSparseMapping::init(NativeComputeRunner &runner, const SparseTextureDesc &desc,
                               std::shared_ptr<const NativeBuffer> heap, std::string &error) {
#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
    if (submit_ || !heap || !heap->bo_opaque || !heap->kms_handle) {
        error = "invalid sparse heap or active mapping";
        return false;
    }
    SparseTextureLayout layout;
    if (compute_sparse_texture_layout(desc, layout, &error) != SparsePrtStatus::Ok) return false;
    auto range = runner.reserve_sparse_va(layout.total_virtual_bytes, error);
    if (!range) return false;
    auto dev = open_sparse_device(runner, error);
    if (!dev) return false;
    return init_with_backend(desc, range->gpu_va, heap->kms_handle, heap->size,
        [dev, range, heap](const NativeVmVaOp &op) {
            return ac_drm_bo_va_op_raw(dev.get(), op.bo_handle, op.offset_in_bo, op.map_size,
                                       op.va_address, op.vm_flags, op.operation);
        }, error);
#else
    (void)runner; (void)desc; (void)heap;
    error = "sparse mapping requires Darwin";
    return false;
#endif
}

bool NativeSparseMapping::init_with_backend(const SparseTextureDesc &desc, uint64_t base, uint32_t handle,
                                           uint64_t bytes, Submit submit, std::string &error) {
    if (submit_ || !submit) {
        error = "invalid or already bound sparse backend";
        return false;
    }
    NativeVmVaOp initial;
    SparseVmHazardFlags hazard;
    if (table_.init(desc, base, handle, bytes, initial, hazard, &error) != SparsePrtStatus::Ok)
        return false;
    pages_.assign(initial.map_size / table_.layout().page_size_bytes, UINT32_MAX);
    submit_ = std::make_unique<Submit>(std::move(submit));
    ready_ = issue(initial, error);
    if (!ready_) {
        std::string cleanup;
        if (!close(cleanup)) error += "; " + cleanup;
    }
    return ready_;
}

NativeVmVaOp NativeSparseMapping::whole(uint32_t op) const {
    return {op, 0, table_.virtual_va_base(), 0, table_.layout().total_virtual_bytes,
            op == kAmdgpuVaOpMap ? kVmFlagPrt : 0};
}

bool NativeSparseMapping::issue(const NativeVmVaOp &op, std::string &error) {
    NativeVmVaOp wire = op;
    const uint64_t page = table_.layout().page_size_bytes;
    const uint64_t offset = op.va_address - table_.virtual_va_base();
    const uint64_t total = table_.layout().total_virtual_bytes;
    if (!op.map_size || offset > total || op.map_size > total - offset ||
        (offset | op.map_size | op.offset_in_bo) % page) {
        error = "invalid sparse VM span";
        return false;
    }
    if (op.operation == kAmdgpuVaOpReplace && op.bo_handle == table_.heap_bo_handle() &&
        op.vm_flags == (kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeNc) &&
        op.offset_in_bo <= table_.heap_size_bytes() &&
        op.map_size <= table_.heap_size_bytes() - op.offset_in_bo) {
        wire.vm_flags = drm_rw_nc;
    } else if (op.operation == kAmdgpuVaOpMap && !op.bo_handle && !op.offset_in_bo && op.vm_flags == kVmFlagPrt) {
        wire.vm_flags = drm_prt;
    } else if (op.operation != kAmdgpuVaOpClear || op.bo_handle || op.offset_in_bo || op.vm_flags) {
        error = "invalid sparse VM operation";
        return false;
    }
    const int rc = (*submit_)(wire);
    if (!rc) return true;
    error = "sparse VM op " + std::to_string(op.operation) + " failed: " + std::to_string(rc);
    return false;
}

bool NativeSparseMapping::apply(NativeSparsePageTableManager &&next, SparseBatchPlanResult &&plan,
                                std::string &error) {
    if (!plan.valid) {
        error = plan.error;
        return false;
    }
    for (const auto &op : plan.va_ops) {
        if (!issue(op, error)) {
            // Even a failed ioctl can have changed PTEs before a flush error.
            ready_ = false;
            std::string rollback;
            if (!recover(rollback)) error += "; rollback failed: " + rollback;
            return false;
        }
    }
    const uint64_t page = table_.layout().page_size_bytes;
    for (const auto &op : plan.va_ops) {
        const size_t start = (op.va_address - table_.virtual_va_base()) / page;
        for (size_t i = 0; i < op.map_size / page; ++i)
            pages_[start+i] = op.bo_handle ? uint32_t(op.offset_in_bo / page + i) : UINT32_MAX;
    }
    table_ = std::move(next);
    return true;
}

bool NativeSparseMapping::update(const SparseTileUpdateRequest *requests, size_t count, std::string &error) {
    if (!ready_) { error = "sparse mapping unavailable"; return false; }
    auto next = table_;
    // A whole mip tail is addressed as one region at first_mip_in_tail.
    // Keep mixed updates transactional, including explicit shared-heap offsets.
    if (count && !requests) { error = "missing sparse requests"; return false; }
    const auto &layout = table_.layout();
    SparseBatchPlanResult plan;
    plan.valid = true;
    for (size_t i = 0; i < count;) {
        const auto &r = requests[i];
        SparseBatchPlanResult part;
        if (layout.tail_pages_per_slice && r.mip_level == layout.first_mip_in_tail) {
            if (r.origin_x || r.origin_y || r.origin_z || r.width != 1 || r.height != 1 || r.depth != 1 ||
                (r.mode != SparseMapMode::Map && r.mode != SparseMapMode::Unmap) ||
                (r.mode == SparseMapMode::Unmap && r.use_explicit_heap_offset)) {
                error = "invalid whole-tail request";
                return false;
            }
            if (r.use_explicit_heap_offset && next.is_mip_tail_mapped(r.slice)) {
                error = "unmap the mip tail before assigning a new heap offset";
                return false;
            }
            part = r.mode == SparseMapMode::Map
                ? next.map_mip_tail(r.slice, r.use_explicit_heap_offset, r.explicit_heap_offset)
                : next.unmap_mip_tail(r.slice);
            ++i;
        } else {
            const size_t start = i++;
            while (i < count && requests[i].mip_level != layout.first_mip_in_tail) ++i;
            part = next.plan_and_apply_batch(requests + start, i - start);
        }
        if (!part.valid) { error = part.error; return false; }
        plan.va_ops.insert(plan.va_ops.end(), part.va_ops.begin(), part.va_ops.end());
    }
    return apply(std::move(next), std::move(plan), error);
}

bool NativeSparseMapping::update_tail(uint32_t slice, bool map, std::string &error) {
    if (!ready_) { error = "sparse mapping unavailable"; return false; }
    auto next = table_;
    auto plan = map ? next.map_mip_tail(slice) : next.unmap_mip_tail(slice);
    return apply(std::move(next), std::move(plan), error);
}

bool NativeSparseMapping::recover(std::string &error) {
    if (!submit_) { error = "no sparse reservation"; return false; }
    if (ready_) return true;
    if (!issue(whole(kAmdgpuVaOpClear), error) || !issue(whole(kAmdgpuVaOpMap), error)) return false;
    const uint64_t page = table_.layout().page_size_bytes;
    for (size_t i = 0; i < pages_.size();) {
        if (pages_[i] == UINT32_MAX) { ++i; continue; }
        const size_t start = i++;
        while (i < pages_.size() && pages_[i] == pages_[start] + (i-start)) ++i;
        if (!issue({kAmdgpuVaOpReplace, table_.heap_bo_handle(), table_.virtual_va_base() + start * page,
                    pages_[start] * page, (i-start) * page,
                    kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeNc}, error)) return false;
    }
    ready_ = true;
    return true;
}

bool NativeSparseMapping::close(std::string &error) {
    if (!submit_) return true;
    ready_ = false;
    if (!issue(whole(kAmdgpuVaOpClear), error)) return false;
    submit_.reset();
    pages_.clear();
    table_.reset();
    return true;
}

NativeSparseMapping::~NativeSparseMapping() {
    std::string error;
    // A failed final CLEAR must never return a still-mapped VA to the allocator.
    if (!close(error)) {
        std::fprintf(stderr, "Garnet: retaining sparse VM resources after %s\n", error.c_str());
        (void)submit_.release();
    }
}
} // namespace gm::native
