/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_mtl_state.cpp - Pure C++ validation and state helpers for the
 * pure-native Objective-C++ GarnetMetal.bundle compute/buffer/library/blit shell.
 */
#include "gm_native_mtl_state.h"

#include <algorithm>
#include <cstdio>

namespace gm::native::mtl {

namespace {

inline constexpr uint64_t kStorageModeShift   = 4ull;
inline constexpr uint64_t kStorageModeMask    = 0xFull << kStorageModeShift;
inline constexpr uint64_t kCpuCacheModeMask   = 0xFull;
inline constexpr uint64_t kPageSizeBytes      = 4096ull;

inline uint64_t align_up_page(uint64_t n) {
    return (n + (kPageSizeBytes - 1ull)) & ~(kPageSizeBytes - 1ull);
}

MtlStatus validate_threadgroup_dims(uint64_t local_x,
                                    uint64_t local_y,
                                    uint64_t local_z,
                                    uint32_t max_total_threads,
                                    std::string &out_error) {
    if (local_x == 0ull || local_y == 0ull || local_z == 0ull) {
        out_error = "threadsPerThreadgroup dimensions must all be > 0";
        return MtlStatus::InvalidArgument;
    }
    const uint32_t limit = (max_total_threads > 0u && max_total_threads <= kMaxThreadsPerTG)
                               ? max_total_threads
                               : kMaxThreadsPerTG;
    if (local_x > kMaxThreadgroupAxis || local_y > kMaxThreadgroupAxis ||
        local_z > kMaxThreadgroupAxis) {
        out_error = "threadsPerThreadgroup axis exceeds GFX12 limit (1024)";
        return MtlStatus::InvalidArgument;
    }
    if (local_x > limit || local_y > limit || local_z > limit) {
        out_error = "threadsPerThreadgroup axis exceeds pipeline maxTotalThreadsPerThreadgroup";
        return MtlStatus::InvalidArgument;
    }
    const uint64_t xy = local_x * local_y;
    if (xy > limit || (xy > 0ull && local_z > limit / xy)) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "threadsPerThreadgroup (%llu x %llu x %llu) exceeds maxTotalThreadsPerThreadgroup (%u)",
                      static_cast<unsigned long long>(local_x),
                      static_cast<unsigned long long>(local_y),
                      static_cast<unsigned long long>(local_z),
                      limit);
        out_error = buf;
        return MtlStatus::InvalidArgument;
    }
    return MtlStatus::Ok;
}

} // namespace

LibraryContainerKind classify_library_data(const uint8_t *data, size_t size) {
    if (!data || size < 4u)
        return LibraryContainerKind::Invalid;

    if (data[0] == 'M' && data[1] == 'T' && data[2] == 'L' && data[3] == 'B')
        return LibraryContainerKind::Metallib;

    /* Universal FAT32 Mach-O / Metal container magic: big-endian 0xCAFEBABE. */
    if (data[0] == 0xCAu && data[1] == 0xFEu && data[2] == 0xBAu && data[3] == 0xBEu)
        return LibraryContainerKind::FatMetallib;

    /* LLVM bitcode wrapper magic: little-endian 0x0B17C0DE. */
    if (data[0] == 0xDEu && data[1] == 0xC0u && data[2] == 0x17u && data[3] == 0x0Bu)
        return LibraryContainerKind::LlvmWrapper;

    /* Raw LLVM bitstream magic: 'B', 'C', 0xC0, 0xDE. */
    if (data[0] == 0x42u && data[1] == 0x43u && data[2] == 0xC0u && data[3] == 0xDEu)
        return LibraryContainerKind::RawBitcode;

    return LibraryContainerKind::Invalid;
}

bool supports_gpu_family(int64_t mtl_gpu_family) {
    /*
     * Single shared capability evaluator driven by real subsystem readiness flags.
     * GARNET_NATIVE_CAP_OVERRIDE=1 (default OFF; ignored in WindowServer) is
     * strictly diagnostic-only for isolated real-app gap probing.
     */
    return eval_supports_gpu_family(mtl_gpu_family,
                                    default_native_capability_matrix(),
                                    std::getenv("GARNET_NATIVE_CAP_OVERRIDE"));
}

MtlFunctionType map_mtlb_function_type(uint8_t mtlb_type) {
    switch (mtlb_type) {
    case 0u: return MtlFunctionType::Vertex;
    case 1u: return MtlFunctionType::Fragment;
    case 2u: return MtlFunctionType::Kernel;
    case 4u: return MtlFunctionType::Visible;
    case 6u: return MtlFunctionType::Intersection;
    case 7u: return MtlFunctionType::Mesh;
    case 8u: return MtlFunctionType::Object;
    default: return static_cast<MtlFunctionType>(0ull);
    }
}

MtlStatus validate_buffer_alloc(uint64_t length,
                                uint64_t resource_options,
                                uint64_t max_device_bytes,
                                bool is_full_bar,
                                BufferAllocDecision &out,
                                std::string &out_error) {
    out = {};
    if (length == 0ull) {
        out_error = "buffer length must be > 0";
        return MtlStatus::InvalidArgument;
    }
    if (max_device_bytes > 0ull && length > max_device_bytes) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "buffer length (%llu) exceeds device working set (%llu)",
                      static_cast<unsigned long long>(length),
                      static_cast<unsigned long long>(max_device_bytes));
        out_error = buf;
        return MtlStatus::OutOfBounds;
    }
    if (length > UINT64_MAX - (kPageSizeBytes - 1ull)) {
        out_error = "buffer length overflows page alignment";
        return MtlStatus::InvalidArgument;
    }

    const uint64_t raw_storage = (resource_options & kStorageModeMask) >> kStorageModeShift;
    if (raw_storage > static_cast<uint64_t>(MtlStorageMode::Memoryless)) {
        out_error = "invalid MTLStorageMode value in resourceOptions";
        return MtlStatus::InvalidArgument;
    }
    const auto storage = static_cast<MtlStorageMode>(raw_storage);
    if (storage == MtlStorageMode::Memoryless) {
        out_error = "MTLStorageModeMemoryless is not supported for buffers";
        return MtlStatus::Unsupported;
    }

    const uint64_t raw_cache = resource_options & kCpuCacheModeMask;
    if (raw_cache > static_cast<uint64_t>(MtlCpuCacheMode::WriteCombined)) {
        out_error = "invalid MTLCPUCacheMode value in resourceOptions";
        return MtlStatus::InvalidArgument;
    }

    out.storage_mode = storage;
    out.cache_mode = static_cast<MtlCpuCacheMode>(raw_cache);
    out.is_private = (storage == MtlStorageMode::Private);
    /* Issue #21: Shared(DefaultCache) always uses HOST_CACHED GTT to eliminate WC BAR0
     * CPU readback cliffs; Shared(WriteCombined) and Managed use Full-BAR VRAM when available. */
    if (out.is_private) {
        out.prefer_vram = true;
    } else if (storage == MtlStorageMode::Shared &&
               out.cache_mode == MtlCpuCacheMode::DefaultCache) {
        out.prefer_vram = false;
    } else {
        out.prefer_vram = is_full_bar;
    }
    return MtlStatus::Ok;
}

MtlStatus validate_buffer_binding(uint32_t index,
                                  bool is_nil_buffer,
                                  uint64_t buf_base_va,
                                  uint64_t buf_length,
                                  uint64_t offset,
                                  uint64_t &out_effective_va,
                                  std::string &out_error) {
    out_effective_va = 0ull;
    if (index >= kMaxBufferBindings) {
        char buf[96];
        std::snprintf(buf, sizeof(buf),
                      "buffer binding index %u exceeds max (%u)", index, kMaxBufferBindings);
        out_error = buf;
        return MtlStatus::OutOfBounds;
    }
    if (is_nil_buffer) {
        if (offset != 0ull) {
            out_error = "non-zero offset with nil buffer binding";
            return MtlStatus::InvalidArgument;
        }
        return MtlStatus::Ok;
    }
    if (buf_base_va == 0ull || buf_length == 0ull) {
        out_error = "buffer has invalid backing VA or zero length";
        return MtlStatus::InvalidArgument;
    }
    if (offset >= buf_length) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "buffer offset (%llu) is out of bounds for buffer length (%llu)",
                      static_cast<unsigned long long>(offset),
                      static_cast<unsigned long long>(buf_length));
        out_error = buf;
        return MtlStatus::OutOfBounds;
    }
    uint64_t start_va = 0ull;
    if (!gm_native_blit_va_range_valid(buf_base_va, offset, buf_length - offset, &start_va)) {
        out_error = "buffer VA + offset overflows or is not canonical 48-bit";
        return MtlStatus::OutOfBounds;
    }
    out_effective_va = start_va;
    return MtlStatus::Ok;
}

MtlStatus validate_set_bytes(uint32_t index,
                             bool has_non_null_ptr,
                             uint64_t length,
                             std::string &out_error) {
    if (index >= kMaxBufferBindings) {
        char buf[96];
        std::snprintf(buf, sizeof(buf),
                      "setBytes binding index %u exceeds max (%u)", index, kMaxBufferBindings);
        out_error = buf;
        return MtlStatus::OutOfBounds;
    }
    if (!has_non_null_ptr) {
        out_error = "setBytes pointer must be non-null";
        return MtlStatus::InvalidArgument;
    }
    if (length == 0ull || length > kMaxSetBytesLength) {
        char buf[128];
        std::snprintf(buf, sizeof(buf),
                      "setBytes length (%llu) must be in [1, %u]",
                      static_cast<unsigned long long>(length), kMaxSetBytesLength);
        out_error = buf;
        return MtlStatus::InvalidArgument;
    }
    return MtlStatus::Ok;
}

MtlStatus validate_did_modify_range(uint64_t buf_length,
                                    MtlStorageMode storage_mode,
                                    uint64_t location,
                                    uint64_t length,
                                    std::string &out_error) {
    if (storage_mode == MtlStorageMode::Private) {
        out_error = "didModifyRange is invalid on MTLStorageModePrivate buffer";
        return MtlStatus::InvalidArgument;
    }
    if (location > buf_length || length > buf_length - location) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "didModifyRange [%llu, +%llu) exceeds buffer length %llu",
                      static_cast<unsigned long long>(location),
                      static_cast<unsigned long long>(length),
                      static_cast<unsigned long long>(buf_length));
        out_error = buf;
        return MtlStatus::OutOfBounds;
    }
    return MtlStatus::Ok;
}

MtlStatus validate_blit_synchronize_resource(bool resource_non_null,
                                             bool same_device,
                                             MtlStorageMode storage_mode,
                                             bool &out_needs_host_sync,
                                             std::string &out_error) {
    out_needs_host_sync = false;
    if (!resource_non_null) {
        out_error = "synchronizeResource requires a non-nil resource";
        return MtlStatus::InvalidArgument;
    }
    if (!same_device) {
        out_error = "synchronizeResource resource belongs to a different device";
        return MtlStatus::InvalidArgument;
    }
    out_needs_host_sync = (storage_mode == MtlStorageMode::Managed);
    return MtlStatus::Ok;
}

MtlStatus validate_blit_synchronize_texture(bool texture_non_null,
                                            bool same_device,
                                            MtlStorageMode storage_mode,
                                            uint64_t slice,
                                            uint64_t effective_slices,
                                            uint64_t level,
                                            uint64_t mipmap_levels,
                                            bool &out_needs_host_sync,
                                            std::string &out_error) {
    out_needs_host_sync = false;
    if (!texture_non_null) {
        out_error = "synchronizeTexture requires a non-nil texture";
        return MtlStatus::InvalidArgument;
    }
    if (!same_device) {
        out_error = "synchronizeTexture texture belongs to a different device";
        return MtlStatus::InvalidArgument;
    }
    if (slice >= effective_slices) {
        out_error = "synchronizeTexture slice out of bounds";
        return MtlStatus::OutOfBounds;
    }
    if (level >= mipmap_levels) {
        out_error = "synchronizeTexture mipmap level out of bounds";
        return MtlStatus::OutOfBounds;
    }
    out_needs_host_sync = (storage_mode == MtlStorageMode::Managed);
    return MtlStatus::Ok;
}

MtlStatus validate_dispatch_threadgroups(uint64_t groups_x,
                                         uint64_t groups_y,
                                         uint64_t groups_z,
                                         uint64_t local_x,
                                         uint64_t local_y,
                                         uint64_t local_z,
                                         uint32_t max_total_threads,
                                         std::string &out_error) {
    const MtlStatus st = validate_threadgroup_dims(local_x, local_y, local_z,
                                                   max_total_threads, out_error);
    if (st != MtlStatus::Ok)
        return st;
    if (groups_x == 0ull || groups_y == 0ull || groups_z == 0ull) {
        out_error = "threadgroupsPerGrid dimensions must all be > 0";
        return MtlStatus::InvalidArgument;
    }
    if (groups_x > 0xFFFFFFFFull || groups_y > 0xFFFFFFFFull || groups_z > 0xFFFFFFFFull) {
        out_error = "threadgroupsPerGrid dimension exceeds 32-bit range";
        return MtlStatus::InvalidArgument;
    }
    return MtlStatus::Ok;
}

MtlStatus validate_dispatch_threads(uint64_t grid_x,
                                    uint64_t grid_y,
                                    uint64_t grid_z,
                                    uint64_t local_x,
                                    uint64_t local_y,
                                    uint64_t local_z,
                                    uint32_t max_total_threads,
                                    bool &out_is_non_uniform,
                                    std::string &out_error) {
    out_is_non_uniform = false;
    const MtlStatus st = validate_threadgroup_dims(local_x, local_y, local_z,
                                                   max_total_threads, out_error);
    if (st != MtlStatus::Ok)
        return st;
    if (grid_x == 0ull || grid_y == 0ull || grid_z == 0ull) {
        out_error = "threadsPerGrid dimensions must all be > 0";
        return MtlStatus::InvalidArgument;
    }
    if (grid_x > 0xFFFFFFFFull || grid_y > 0xFFFFFFFFull || grid_z > 0xFFFFFFFFull) {
        out_error = "threadsPerGrid dimension exceeds 32-bit range";
        return MtlStatus::InvalidArgument;
    }
    out_is_non_uniform = ((grid_x % local_x) != 0ull) ||
                         ((grid_y % local_y) != 0ull) ||
                         ((grid_z % local_z) != 0ull);
    return MtlStatus::Ok;
}

MtlStatus validate_buf_copy(uint64_t src_va,
                            uint64_t src_length,
                            uint64_t src_offset,
                            uint64_t dst_va,
                            uint64_t dst_length,
                            uint64_t dst_offset,
                            uint64_t size,
                            BufferCopyValidation &out,
                            std::string &out_error,
                            bool dst_read_only) {
    out = {};
    if (src_offset > src_length || dst_offset > dst_length) {
        out_error = "copyFromBuffer offset exceeds buffer length";
        return MtlStatus::OutOfBounds;
    }
    if (size == 0ull) {
        out.is_noop = true;
        return MtlStatus::Ok;
    }

    gm_native_blit_buf_copy_req_t req = {};
    req.src_gpu_va = src_va;
    req.src_offset = src_offset;
    req.src_len = src_length;
    req.dst_gpu_va = dst_va;
    req.dst_offset = dst_offset;
    req.dst_len = dst_length;
    req.size = size;
    req.dst_read_only = dst_read_only;

    gm_native_blit_buf_copy_plan_t plan = {};
    const gm_native_blit_status_t st = gm_native_blit_plan_buf_copy(&req, &plan);
    switch (st) {
    case GM_NATIVE_BLIT_OK:
        out.src_va = plan.src_start_va;
        out.dst_va = plan.dst_start_va;
        out.size = size;
        return MtlStatus::Ok;
    case GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS:
        out_error = "copyFromBuffer range exceeds source or destination buffer bounds";
        return MtlStatus::OutOfBounds;
    case GM_NATIVE_BLIT_ERR_BAD_VA:
        out_error = "copyFromBuffer VA is invalid or non-canonical";
        return MtlStatus::InvalidArgument;
    case GM_NATIVE_BLIT_ERR_OVERLAP:
        out_error = "copyFromBuffer source and destination ranges overlap";
        return MtlStatus::Overlap;
    case GM_NATIVE_BLIT_ERR_READ_ONLY:
        out_error = "copyFromBuffer destination is a read-only no-copy buffer";
        return MtlStatus::InvalidArgument;
    default:
        out_error = "copyFromBuffer invalid arguments";
        return MtlStatus::InvalidArgument;
    }
}

MtlStatus validate_buf_fill(uint64_t dst_va,
                            uint64_t dst_length,
                            uint64_t dst_offset,
                            uint64_t size,
                            BufferFillValidation &out,
                            std::string &out_error,
                            bool dst_read_only) {
    out = {};
    if (dst_offset > dst_length) {
        out_error = "fillBuffer range location exceeds buffer length";
        return MtlStatus::OutOfBounds;
    }
    if (size == 0ull) {
        out.is_noop = true;
        return MtlStatus::Ok;
    }

    gm_native_blit_buf_fill_req_t req = {};
    req.dst_gpu_va = dst_va;
    req.dst_offset = dst_offset;
    req.dst_len = dst_length;
    req.size = size;
    req.value = 0u;
    req.dst_read_only = dst_read_only;

    gm_native_blit_buf_fill_plan_t plan = {};
    const gm_native_blit_status_t st = gm_native_blit_plan_buf_fill(&req, &plan);
    switch (st) {
    case GM_NATIVE_BLIT_OK:
        out.dst_va = plan.dst_start_va;
        out.size = size;
        return MtlStatus::Ok;
    case GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS:
        out_error = "fillBuffer range exceeds destination buffer bounds";
        return MtlStatus::OutOfBounds;
    case GM_NATIVE_BLIT_ERR_BAD_VA:
        out_error = "fillBuffer destination VA is invalid or non-canonical";
        return MtlStatus::InvalidArgument;
    case GM_NATIVE_BLIT_ERR_READ_ONLY:
        out_error = "fillBuffer destination is a read-only no-copy buffer";
        return MtlStatus::InvalidArgument;
    default:
        out_error = "fillBuffer invalid arguments";
        return MtlStatus::InvalidArgument;
    }
}

uint64_t choose_fill_pattern_bytes(uint64_t fill_size) {
    if (fill_size == 0ull)
        return 0ull;
    const uint64_t capped = std::min<uint64_t>(fill_size, kFillMaxPatternBytes);
    const uint64_t aligned = align_up_page(std::max<uint64_t>(capped, kFillMinPatternBytes));
    return std::min<uint64_t>(aligned, kFillMaxPatternBytes);
}

MtlStatus plan_fill_chunks(uint64_t dst_va,
                           uint64_t pattern_va,
                           uint64_t total_bytes,
                           uint64_t pattern_bytes,
                           std::vector<SdmaCopyChunk> &out_chunks,
                           std::string &out_error) {
    out_chunks.clear();
    if (total_bytes == 0ull)
        return MtlStatus::Ok;
    if (pattern_bytes == 0ull || pattern_va == 0ull || dst_va == 0ull) {
        out_error = "plan_fill_chunks invalid buffer address or pattern size";
        return MtlStatus::InvalidArgument;
    }

    const uint64_t max_chunk = std::min<uint64_t>(pattern_bytes, GM_NATIVE_SDMA7_COPY_LINEAR_MAX_BYTES);
    uint64_t dst_end = 0ull;
    if (!gm_native_blit_va_range_valid(dst_va, 0ull, total_bytes, &dst_end)) {
        out_error = "plan_fill_chunks destination VA range invalid";
        return MtlStatus::OutOfBounds;
    }
    if (!gm_native_blit_va_range_valid(pattern_va, 0ull, max_chunk, nullptr)) {
        out_error = "plan_fill_chunks pattern VA range invalid";
        return MtlStatus::OutOfBounds;
    }
    if (gm_native_blit_va_ranges_overlap(pattern_va, std::min(total_bytes, max_chunk),
                                         dst_va, total_bytes)) {
        out_error = "plan_fill_chunks pattern and destination ranges overlap";
        return MtlStatus::Overlap;
    }

    uint64_t remaining = total_bytes;
    uint64_t cur_dst = dst_va;
    while (remaining > 0ull) {
        const uint64_t chunk = std::min<uint64_t>(remaining, max_chunk);
        out_chunks.push_back(SdmaCopyChunk{pattern_va, cur_dst, chunk});
        cur_dst += chunk;
        remaining -= chunk;
    }
    return MtlStatus::Ok;
}

bool batch_has_same_bo_diff_offset(const std::vector<std::vector<BindingRef>> &prior_dispatches,
                                   const std::vector<BindingRef> &cur_bindings) {
    for (const auto &cur : cur_bindings) {
        if (cur.bo_id == 0ull)
            continue;
        for (const auto &prev : prior_dispatches) {
            for (const auto &p : prev) {
                if (p.bo_id == cur.bo_id && p.offset != cur.offset)
                    return true;
            }
        }
    }
    return false;
}

void choose_default_local_size(const uint32_t reqd_wg[3], uint32_t out_local[3]) {
    if (reqd_wg && reqd_wg[0] > 0u && reqd_wg[1] > 0u && reqd_wg[2] > 0u) {
        out_local[0] = reqd_wg[0];
        out_local[1] = reqd_wg[1];
        out_local[2] = reqd_wg[2];
        return;
    }
    out_local[0] = 64u;
    out_local[1] = 1u;
    out_local[2] = 1u;
}

} // namespace gm::native::mtl
