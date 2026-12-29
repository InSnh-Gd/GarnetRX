// SPDX-License-Identifier: MIT
#pragma once

#include "gm_native_compute_descriptors.h"
#include "gm_native_compute_pure.h"
#include "gm_native_mtl4.h"

namespace gm::native::mtl {

inline bool binding_range(size_t first, size_t count, size_t limit) {
    return first <= limit && count <= limit - first;
}

// AIR argument order can differ from the Metal buffer index. A local MPP
// wrapper consumes a data address, while direct tensor access reads a descriptor.
struct ComputeTensorBindings {
    static constexpr uint32_t kInt4 = 0x40, kUint4 = 0x41; // the compiler's packed element types
    uint32_t mask = 0;
    uint32_t descriptorMask = 0;
    struct Layout {
        uint8_t rank;
        uint8_t type;
        uint8_t bytes;
    } layouts[kNativeMtl4MaxBindings] = {};

    bool add(uint32_t index, uint32_t rank, uint32_t type, uint32_t bytes, bool descriptor) {
        if (index >= kNativeMtl4MaxBindings || (mask & (1u << index)) ||
            !rank || rank > kNativeMtl4TensorMaxRank || !type || type > UINT8_MAX)
            return false;
        // Two packed 4-bit elements share a byte; only the descriptor tells where a row starts.
        const bool packed = type == kInt4 || type == kUint4;
        if (packed ? (bytes || !descriptor) : (bytes != 1 && bytes != 2 && bytes != 4)) return false;
        layouts[index] = {uint8_t(rank), uint8_t(type), uint8_t(bytes)};
        mask |= 1u << index;
        if (descriptor) descriptorMask |= 1u << index;
        return true;
    }

    bool matches(uint32_t index, int64_t type, const NativeTensorGpuDescriptor &desc) const {
        return index < kNativeMtl4MaxBindings && (mask & (1u << index)) && desc.address &&
               layouts[index].type == type && layouts[index].rank == desc.rank &&
               layouts[index].bytes == desc.element_bytes;
    }
};

struct ComputeResources {
    ComputeTensorBindings tensors;
    uint32_t bufferReadOnlyMask = 0;
    uint32_t bufferWriteMask = 0; /* slots declared writable, even when bufferReadOnlyMask is unknown */
    uint32_t dynamicStrideMask = 0; /* stage input buffers whose stride is bound with them */
    bool hasImages = false;
    bool unsupported = false;
    bool hasInlineSamplers = false;
    bool hasArgumentBuffer = false;

    /* ICB compute stage-table slots publish only 448 bytes per 512-byte stride
     * (buffer VAs + grid/workgroup/local-size). Argument buffers work: their
     * members come from memory and the resource heap. Directly bound descriptor
     * classes beyond that budget are rejected at ICB mirror registration. */
    bool icbStageTableSupported() const {
        return !unsupported && tensors.mask == 0u;
    }
};

/* Return the exact buffer slot bitmask used by a compute kernel, or fail closed
 * (out_filter_active = false, mask = 0xFFFFFFFFu) when argument buffers, resource
 * heaps, raw pointers, stage-in, or missing bindings could alias arbitrary slots. */
inline uint32_t compute_active_buffer_slot_mask(const ComputeResources &resources,
                                                bool uses_heap,
                                                bool reads_pointers,
                                                bool writes_pointers,
                                                bool stage_input,
                                                bool has_bindings,
                                                bool &out_filter_active) {
    if (!has_bindings || resources.hasArgumentBuffer || resources.unsupported ||
        uses_heap || reads_pointers || writes_pointers || stage_input) {
        out_filter_active = false;
        return 0xFFFFFFFFu;
    }
    out_filter_active = true;
    return resources.bufferReadOnlyMask | resources.bufferWriteMask |
           resources.tensors.mask | resources.dynamicStrideMask;
}

// The runner's compact slots only contain buffer VAs and dispatch dimensions.
// Image kernels use a separate immutable table, including the inline sampler area.
struct ComputeImageTable {
    struct UninitTag {};
    static constexpr size_t numGroupsOffset = 416;
    static constexpr size_t localSizeOffset = 432;
    static constexpr size_t logOffset = 472;
    static constexpr size_t lengthOffset = 512;
    static constexpr size_t stageInRegionOffset = 640; /* origin[3], size[3] */
    static constexpr size_t stageInStrideOffset = 664; /* one uint per buffer */
    static constexpr size_t fullSizeBytes =
        kNativeComputeSampDescBase + 2 * kNativeComputeSampDescLimit * kNativeComputeSampDescStride;
    uint8_t bytes[fullSizeBytes];

    ComputeImageTable() { std::memset(bytes, 0, sizeof(bytes)); }
    explicit ComputeImageTable(UninitTag) {}

    /* Compact 256B-aligned table prefix when no samplers/address-checks are needed. */
    static size_t compactSizeBytes(uint32_t max_tex_slot,
                                   bool has_images,
                                   bool has_samplers,
                                   bool has_inline_samplers,
                                   bool require_full) {
        if (require_full || has_samplers || has_inline_samplers)
            return fullSizeBytes;
        const size_t end = has_images
            ? (kNativeComputeTexDescBase + (size_t(max_tex_slot) + 1u) * kNativeComputeTexDescStride)
            : kNativeComputeTexDescBase;
        const size_t aligned = (end + 255u) & ~size_t(255u);
        return aligned < fullSizeBytes ? aligned : fullSizeBytes;
    }

    bool init(const uint64_t *buffers, uint32_t count, uint64_t zeroPage,
              const uint32_t local[3], const uint32_t groups[3], const uint32_t grid[3]) {
        uint32_t extent[3];
        for (size_t i = 0; i < 3; ++i) {
            const uint64_t n = grid[i] ? grid[i] : uint64_t(local[i]) * groups[i];
            if (!n || n > UINT32_MAX) return false;
            extent[i] = static_cast<uint32_t>(n);
        }
        if (!gm_native_build_stage_table(bytes, buffers, count, zeroPage, extent)) return false;
        std::memcpy(bytes + numGroupsOffset, groups, 3 * sizeof(uint32_t));
        std::memcpy(bytes + localSizeOffset, local, 3 * sizeof(uint32_t));
        return true;
    }

    void setLength(size_t index, uint64_t length) {
        const uint32_t size = length > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(length);
        std::memcpy(bytes + lengthOffset + index * sizeof(size), &size, sizeof(size));
    }
};

} // namespace gm::native::mtl
