/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_compute_descriptors.h - Pure-native compute Stage Table writers
 * for GFX12 texture (SQ_IMG_RSRC, 8 DW) and sampler (SQ_IMG_SAMP, 4 DW)
 * descriptors at fixed table offsets.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_DESCRIPTORS_H
#define GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_DESCRIPTORS_H

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace gm::native {

inline constexpr size_t kNativeComputeTexDescBase = 1024u;
inline constexpr size_t kNativeComputeTexDescStride = 32u;
inline constexpr size_t kNativeComputeTexDescLimit = 128u;
inline constexpr size_t kNativeComputeTexDescBytes = 8u * sizeof(uint32_t);

inline constexpr size_t kNativeComputeSampDescBase = 5120u;
inline constexpr size_t kNativeComputeSampDescStride = 16u;
inline constexpr size_t kNativeComputeSampDescLimit = 16u;
inline constexpr size_t kNativeComputeSampDescBytes = 4u * sizeof(uint32_t);

inline bool write_texture_descriptor(uint8_t *table, size_t bytes, size_t index,
                                     const uint32_t *words) {
    if (table == nullptr || words == nullptr) return false;
    if (index >= kNativeComputeTexDescLimit) return false;
    const size_t offset = kNativeComputeTexDescBase + index * kNativeComputeTexDescStride;
    if (bytes < offset || bytes - offset < kNativeComputeTexDescBytes) return false;
    std::memcpy(table + offset, words, kNativeComputeTexDescBytes);
    return true;
}

inline bool write_sampler_descriptor(uint8_t *table, size_t bytes, size_t index,
                                     const uint32_t *words) {
    if (table == nullptr || words == nullptr) return false;
    if (index >= kNativeComputeSampDescLimit) return false;
    const size_t offset = kNativeComputeSampDescBase + index * kNativeComputeSampDescStride;
    if (bytes < offset || bytes - offset < kNativeComputeSampDescBytes) return false;
    std::memcpy(table + offset, words, kNativeComputeSampDescBytes);
    return true;
}

} // namespace gm::native

#endif
