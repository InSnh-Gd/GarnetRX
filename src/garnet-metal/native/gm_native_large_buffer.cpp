/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_large_buffer.cpp - see the header.
 */
#include "gm_native_large_buffer.h"
#include "gm_native_mem.h"

#ifdef HAVE_AMDGPU_DARWIN
#if __has_include("garnet_mesa_abi_flags.h")
#include "garnet_mesa_abi_flags.h"
#endif
#include "amd/common/ac_linux_drm.h"
#include "amd/common/darwin/ac_darwin_drm.h"
#endif

#include <algorithm>

namespace gm::native {

#ifdef HAVE_AMDGPU_DARWIN

namespace {

constexpr uint64_t kPage = 4096ull;
/* The size the Vulkan driver uses. Smaller pieces also fit into fragmented memory. */
constexpr uint64_t kPieceBytes = 256ull << 20;

bool alloc_piece(ac_drm_device *dev, uint64_t size, uint64_t alignment, LargeBuffer::Piece &out) {
    struct amdgpu_bo_alloc_request req = {};
    req.alloc_size = size;
    req.phys_alignment = alignment;
    req.preferred_heap = AMDGPU_GEM_DOMAIN_VRAM;
    req.flags = AMDGPU_GEM_CREATE_NO_CPU_ACCESS;
    ac_drm_bo bo = {};
    if (ac_drm_bo_alloc(dev, &req, &bo) != 0) return false;
    uint32_t kms = 0u;
    if (ac_drm_bo_export(dev, bo, amdgpu_bo_handle_type_kms, &kms) != 0 || kms == 0u) {
        ac_drm_bo_free(dev, bo);
        return false;
    }
    out.bo = bo.abo;
    out.kms_handle = kms;
    out.size = size;
    return true;
}

void free_piece_memory(ac_drm_device *dev, const LargeBuffer::Piece &p) {
    ac_drm_bo bo = {};
    bo.abo = static_cast<amdgpu_bo_handle>(p.bo);
    ac_drm_bo_free(dev, bo);
}

} // namespace

bool alloc_large_buffer(ac_drm_device *dev, uint64_t size, uint64_t alignment, uint64_t vm_flags,
                        LargeBuffer &out, std::string &out_error) {
    out = {};
    alignment = std::max(alignment, kPage);
    if (!dev || size == 0ull || size > UINT64_MAX - kPage || (alignment & (alignment - 1ull)) != 0ull ||
        alignment > kPieceBytes) {
        out_error = "invalid large buffer size or alignment";
        return false;
    }
    size = (size + kPage - 1ull) & ~(kPage - 1ull);
    amdgpu_va_handle va = nullptr;
    if (ac_drm_va_range_alloc(dev, amdgpu_gpu_va_range_general, size,
                              preferred_gpu_va_alignment(size, alignment), 0ull, &out.gpu_va, &va, 0ull) != 0 ||
        out.gpu_va == 0ull) {
        out = {};
        out_error = "no address range for a large buffer";
        return false;
    }
    out.va_handle = va;
    uint64_t limit = kPieceBytes;
    for (uint64_t offset = 0ull; offset < size;) {
        LargeBuffer::Piece p;
        uint64_t bytes = std::min(limit, size - offset);
        while (!alloc_piece(dev, bytes, alignment, p)) {
            if (bytes <= alignment) {
                free_large_buffer(dev, out);
                out_error = "not enough video memory for a large buffer";
                return false;
            }
            bytes = std::max<uint64_t>(alignment, (bytes / 2ull) & ~(alignment - 1ull));
        }
        limit = std::min(limit, bytes);
        p.offset = offset;
        if (ac_drm_bo_va_op_raw(dev, p.kms_handle, 0ull, p.size, out.gpu_va + offset, vm_flags,
                                AMDGPU_VA_OP_MAP) != 0) {
            free_piece_memory(dev, p);
            free_large_buffer(dev, out);
            out_error = "mapping a large buffer failed";
            return false;
        }
        out.pieces.push_back(p);
        offset += p.size;
    }
    return true;
}

void free_large_buffer(ac_drm_device *dev, LargeBuffer &buf) {
    for (const auto &p : buf.pieces) {
        ac_drm_bo_va_op_raw(dev, p.kms_handle, 0ull, p.size, buf.gpu_va + p.offset, 0ull, AMDGPU_VA_OP_UNMAP);
        free_piece_memory(dev, p);
    }
    if (buf.va_handle) ac_drm_va_range_free(static_cast<amdgpu_va_handle>(buf.va_handle));
    buf = {};
}

#else

bool alloc_large_buffer(ac_drm_device *, uint64_t, uint64_t, uint64_t, LargeBuffer &out, std::string &out_error) {
    out = {};
    out_error = "large buffers need the macOS runtime";
    return false;
}
void free_large_buffer(ac_drm_device *, LargeBuffer &buf) { buf = {}; }

#endif

} // namespace gm::native
