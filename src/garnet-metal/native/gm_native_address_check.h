/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_address_check.h - Checks that every address a dispatch hands to the GPU
 * lies inside memory that is mapped and owned at submit time.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_ADDRESS_CHECK_H
#define GARNET_METAL_NATIVE_GM_NATIVE_ADDRESS_CHECK_H

#include "gm_native_compute_descriptors.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace gm::native {

/* Mapped GPU ranges that have an owner. Memory cached for reuse is mapped but has no
 * owner, so it is not listed and a stale reference to it is caught. */
class NativeLiveRanges {
public:
    void add(uint64_t va, uint64_t bytes) {
        if (!va || !bytes) return;
        std::lock_guard<std::mutex> lock(mu_);
        ranges_[va] = bytes;
    }
    void remove(uint64_t va) {
        std::lock_guard<std::mutex> lock(mu_);
        ranges_.erase(va);
    }
    bool covers(uint64_t va, uint64_t bytes) const {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = ranges_.upper_bound(va);
        if (!va || !bytes || it == ranges_.begin()) return false;
        --it;
        const uint64_t offset = va - it->first;
        return offset < it->second && bytes <= it->second - offset;
    }

private:
    mutable std::mutex mu_;
    std::map<uint64_t, uint64_t> ranges_;
};

struct NativeCheckedImage {
    uint32_t slot = 0u;
    uint64_t va = 0ull;
    uint64_t bytes = 0ull;
};

struct NativeCheckedBuffer {
    uint32_t slot = 0u;
    uint64_t va = 0ull;
    uint64_t bytes = 0ull;
};

struct NativeAddressCheckInput {
    std::string label; /* empty: the dispatch is not checked */
    const uint8_t *table = nullptr;
    uint64_t table_va = 0ull;
    uint64_t table_bytes = 0ull;
    std::vector<NativeCheckedBuffer> buffers;
    std::vector<NativeCheckedImage> images;
};

/* Base address of a GFX12 image descriptor: bits 39:0 hold VA[47:8]. */
inline uint64_t native_image_descriptor_va(const uint32_t words[8]) {
    return ((uint64_t(words[1] & 0xffu) << 32) | words[0]) << 8;
}

/* Returns an empty string when every address is valid. */
inline std::string check_native_addresses(const NativeLiveRanges &live, const NativeAddressCheckInput &in) {
    const auto fail = [&](const char *what, uint32_t slot, uint64_t va, uint64_t bytes) {
        char text[160];
        std::snprintf(text, sizeof(text), ": %s %u at 0x%llx (%llu bytes) is not in live GPU memory", what, slot,
                      static_cast<unsigned long long>(va), static_cast<unsigned long long>(bytes));
        return in.label + text;
    };
    if (!in.table || in.table_bytes < kNativeComputeSampDescBase || !live.covers(in.table_va, in.table_bytes))
        return fail("binding table", 0u, in.table_va, in.table_bytes);
    for (const auto &buffer : in.buffers) {
        uint64_t bound = 0ull;
        if (buffer.slot >= 31u) return fail("buffer", buffer.slot, buffer.va, buffer.bytes);
        std::memcpy(&bound, in.table + buffer.slot * sizeof(bound), sizeof(bound));
        if (bound != buffer.va || !live.covers(bound, buffer.bytes))
            return fail("buffer", buffer.slot, bound, buffer.bytes);
    }
    for (const auto &image : in.images) {
        uint32_t words[8];
        if (image.slot >= kNativeComputeTexDescLimit) return fail("image", image.slot, image.va, image.bytes);
        std::memcpy(words, in.table + kNativeComputeTexDescBase + image.slot * kNativeComputeTexDescStride,
                    sizeof(words));
        const uint64_t base = native_image_descriptor_va(words);
        if (base < image.va || base - image.va >= image.bytes || !live.covers(image.va, image.bytes))
            return fail("image", image.slot, base, image.bytes);
    }
    return {};
}

} // namespace gm::native

#endif
