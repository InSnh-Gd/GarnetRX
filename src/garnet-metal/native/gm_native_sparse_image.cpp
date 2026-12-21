// SPDX-License-Identifier: MIT
#include "gm_native_sparse_image.h"
#include "gm_native_compute_runner.h"
#if __has_include("garnet_mesa_abi_flags.h")
#include "garnet_mesa_abi_flags.h"
#endif
#include "amd/common/ac_surface.h"
#include <algorithm>

#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
#include "gm_mesa_aco_bridge.h"
#include "amd/common/ac_linux_drm.h"
extern "C" struct acd_kext *ac_drm_darwin_kext(struct ac_drm_device *, uint32_t *);
#endif

namespace gm::native {
namespace {
constexpr uint64_t vm_page = 4096;
constexpr uint32_t block = 32; // One GPUVM page in a GFX12 2D RGBA8 surface.
}

bool NativeSparseImage::init(const NativeSurfaceContext &ctx, const SparseTextureDesc &desc, std::string &error) {
    SparseTextureLayout layout;
    if (compute_sparse_texture_layout(desc, layout, &error) != SparsePrtStatus::Ok) return false;
    NativeTextureDesc td;
    td.texture_type = desc.texture_type;
    td.pixel_format = desc.pixel_format;
    td.width = desc.width;
    td.height = desc.height;
    td.depth = desc.depth;
    td.array_length = desc.array_length;
    td.mipmap_levels = desc.mipmap_levels;
    td.sample_count = desc.sample_count;
    td.sparse = true;
    td.allow_dcc = false;
    td.storage_write = true;
    if (!ctx.compute_layout(td, surface, error)) return false;
    if (surface.swizzle_mode != layout.swizzle_mode || surface.gfx12_dcc_enabled ||
        surface.total_size < layout.slice_virtual_bytes || surface.total_size % vm_page) {
        error = "incompatible sparse surface layout";
        return false;
    }
    // Mesa randomizes GFX12 color tile order per layout, and SQ_IMG_RSRC carries
    // that pipe/bank XOR in the base address. Sparse page mappings and CPU texel
    // offsets use AdderLib's unrotated layout, so sparse images stay unswizzled.
    surface.tile_swizzle = 0;
    surface.radeon_surface_mut()->tile_swizzle = 0;

    std::vector<uint32_t> pages(layout.slice_virtual_bytes / vm_page, UINT32_MAX);
    std::vector<bool> used(surface.total_size / vm_page);
    const uint32_t per_tile = layout.page_size_bytes / vm_page;
    size_t tail = layout.tail_offset_in_slice / vm_page;
    for (uint32_t level = 0; level < desc.mipmap_levels; ++level) {
        const auto &lv = layout.levels[level];
        for (uint32_t y = 0; y < lv.mip_height; y += block) {
            for (uint32_t x = 0; x < lv.mip_width; x += block) {
                uint64_t addr;
                if (!ctx.sparse_texel_offset(surface, level, x, y, addr)) {
                    error = "invalid sparse image address";
                    return false;
                }
                const uint32_t target = addr / vm_page;
                size_t slot;
                if (lv.in_mip_tail) {
                    // Small mips share VM pages. Each page needs exactly one binding.
                    if (used[target]) continue;
                    slot = tail++;
                } else {
                    const auto tile = lv.first_tile_index + uint64_t(y / layout.tile_height_px) * lv.tiles_x +
                                      x / layout.tile_width_px;
                    slot = tile * per_tile + target % per_tile;
                }
                if (slot >= pages.size() || pages[slot] != UINT32_MAX || used[target]) {
                    error = "sparse tile cannot be represented by the heap page layout";
                    return false;
                }
                pages[slot] = target;
                used[target] = true;
            }
        }
    }
    // Complete partial tiles with unused image padding. Raw page transfers can
    // then cover every physical byte without touching an unrelated texel.
    size_t unused = 0;
    for (auto &p : pages) {
        if (p != UINT32_MAX) continue;
        while (unused < used.size() && used[unused]) ++unused;
        if (unused == used.size()) {
            error = "insufficient padding for sparse page";
            return false;
        }
        p = unused++;
    }
    vm_pages_ = std::move(pages);
    return true;
}

bool NativeSparseImage::spans(uint64_t offset, uint64_t bytes, const Visitor &visit) const {
    const uint64_t total = vm_pages_.size() * vm_page;
    if (!bytes || !visit || (offset | bytes) % vm_page || offset > total || bytes > total - offset)
        return false;
    const size_t first = offset / vm_page;
    const size_t end = first + bytes / vm_page;
    for (size_t i = first; i < end;) {
        const size_t start = i++;
        while (i < end && vm_pages_[i] == vm_pages_[i - 1] + 1) ++i;
        if (!visit((start - first) * vm_page, vm_pages_[start] * vm_page, (i - start) * vm_page))
            return false;
    }
    return true;
}

#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
bool init_sparse_image_mapping(NativeSparseMapping &mapping, NativeComputeRunner &runner,
                               const SparseTextureDesc &desc, std::shared_ptr<const NativeSparseImage> image,
                               std::shared_ptr<const NativeBuffer> heap, std::string &error) {
    if (!heap || !heap->bo_opaque || !heap->kms_handle || !image || !image->surface.valid) {
        error = "invalid sparse image backing";
        return false;
    }
    SparseTextureLayout layout;
    if (compute_sparse_texture_layout(desc, layout, &error) != SparsePrtStatus::Ok) return false;
    auto range = runner.reserve_sparse_va(image->virtual_bytes(), error);
    if (!range) return false;
    ac_drm_device *raw = nullptr;
    uint32_t major = 0, minor = 0;
    if (ac_drm_device_initialize(-1, false, &major, &minor, &raw) || !raw) {
        error = "cannot open sparse image VM";
        return false;
    }
    std::shared_ptr<ac_drm_device> dev(raw, ac_drm_device_deinitialize);
    if (!runner.timeline_backend().ctx || ac_drm_darwin_kext(raw, nullptr) != runner.timeline_backend().ctx ||
        !ac_drm_darwin_has_vm_prt(raw)) {
        error = "sparse image VM session mismatch or missing PRT support";
        return false;
    }
    return mapping.init_with_backend(desc, range->gpu_va, heap->kms_handle, heap->size,
        [dev, range, heap, image, logical = layout.total_virtual_bytes](const NativeVmVaOp &op) {
            // The planner owns rollback. Whole-range PRT setup and CLEAR must
            // cover the entire surface, including pitch and mip padding.
            if (!op.bo_handle && op.va_address == range->gpu_va && op.map_size == logical)
                return ac_drm_bo_va_op_raw(dev.get(), 0, 0, image->virtual_bytes(), range->gpu_va,
                                           op.vm_flags, op.operation);
            int rc = 0;
            const bool ok = image->spans(op.va_address - range->gpu_va, op.map_size,
                [&](uint64_t relative, uint64_t image_offset, uint64_t bytes) {
                    rc = ac_drm_bo_va_op_raw(dev.get(), op.bo_handle,
                        op.bo_handle ? op.offset_in_bo + relative : 0, bytes,
                        range->gpu_va + image_offset, op.vm_flags, op.operation);
                    return rc == 0;
                });
            return ok ? 0 : (rc ? rc : -1);
        }, error);
}
#endif
} // namespace gm::native
