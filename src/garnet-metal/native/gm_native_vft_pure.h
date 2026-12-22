/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_vft_pure.h - Pure C++17 ABI, validation, remap-buffer encoding,
 * linked-function deduplication, and kill-switch policy for pure-native
 * MTLVisibleFunctionTable / MTLLinkedFunctions / MTLFunctionHandle.
 *
 * Matches NativeMetal-AMD GmAirLoweringOptions::rt_vft_use_remap_table ABI:
 *   +0: uint32_t count   (functionCount, 0..65536)
 *   +4: uint32_t magic   (0x54465647u "GVFT" LE)
 *   +8 + slot*4: uint32_t target_id (0..targets-1, or 0xFFFFFFFFu empty)
 * Zero Objective-C / zero Vulkan / zero SPIR-V.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_VFT_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_VFT_PURE_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_set>
#include <vector>

namespace gm::native::vft {

inline constexpr uint32_t kGmNativeVftRemapMagic = 0x54465647u; /* "GVFT" LE */
inline constexpr uint32_t kGmNativeVftEmptySlot = 0xFFFFFFFFu;
inline constexpr uint32_t kGmNativeIftOpaqueTriSlot = 0xFFFFFFFEu;
inline constexpr uint32_t kGmNativeVftRemapHeaderBytes = 8u;
inline constexpr uint32_t kGmNativeVftMaxFunctionCount = 65536u;
inline constexpr uint64_t kGmNativeVftBoAlignBytes = 256ull;
inline constexpr uint32_t kGmNativeVftMaxBufferSlots = 31u;

/* Default-OFF until live RX 9060 XT verification passes: enable with GARNET_NATIVE_VFT=1. */
inline bool native_vft_enabled(const char *env_val) {
    return env_val && env_val[0] == '1' && env_val[1] == '\0';
}

/* Forced false in WindowServer; requires explicit GARNET_NATIVE_VFT=1 until live-verified. */
inline bool native_vft_ready(bool is_window_server, const char *env_val) {
    if (is_window_server) {
        return false;
    }
    return native_vft_enabled(env_val);
}

inline bool validate_vft_descriptor(uint64_t function_count,
                                    uint64_t &out_alloc_bytes,
                                    std::string &out_error) {
    out_alloc_bytes = 0ull;
    if (function_count > kGmNativeVftMaxFunctionCount) {
        out_error = "MTLVisibleFunctionTable functionCount exceeds 65536";
        return false;
    }
    const uint64_t raw =
        static_cast<uint64_t>(kGmNativeVftRemapHeaderBytes) + function_count * 4ull;
    const uint64_t aligned =
        (raw + (kGmNativeVftBoAlignBytes - 1ull)) & ~(kGmNativeVftBoAlignBytes - 1ull);
    out_alloc_bytes = aligned;
    return true;
}

inline bool init_vft_remap_buffer(uint8_t *buf,
                                  size_t buf_len,
                                  uint32_t function_count,
                                  std::string &out_error) {
    if (!buf) {
        out_error = "null VFT remap buffer";
        return false;
    }
    if (function_count > kGmNativeVftMaxFunctionCount) {
        out_error = "VFT functionCount exceeds 65536";
        return false;
    }
    const size_t need =
        static_cast<size_t>(kGmNativeVftRemapHeaderBytes) + static_cast<size_t>(function_count) * 4u;
    if (buf_len < need) {
        out_error = "VFT remap buffer smaller than header + slots";
        return false;
    }
    const uint32_t magic = kGmNativeVftRemapMagic;
    std::memcpy(buf + 0u, &function_count, sizeof(function_count));
    std::memcpy(buf + 4u, &magic, sizeof(magic));
    for (uint32_t i = 0u; i < function_count; ++i) {
        const uint32_t empty = kGmNativeVftEmptySlot;
        std::memcpy(buf + kGmNativeVftRemapHeaderBytes + static_cast<size_t>(i) * 4u,
                    &empty, sizeof(empty));
    }
    return true;
}

inline bool write_vft_remap_slot(uint8_t *buf,
                                 size_t buf_len,
                                 uint32_t function_count,
                                 uint32_t slot,
                                 uint32_t target_id,
                                 uint32_t target_count,
                                 std::string &out_error) {
    if (!buf) {
        out_error = "null VFT remap buffer";
        return false;
    }
    if (slot >= function_count) {
        out_error = "VFT slot index out of bounds";
        return false;
    }
    if (target_id != kGmNativeVftEmptySlot && target_id >= target_count) {
        out_error = "VFT target_id out of range for linked function table";
        return false;
    }
    const size_t off =
        static_cast<size_t>(kGmNativeVftRemapHeaderBytes) + static_cast<size_t>(slot) * 4u;
    if (buf_len < off + 4u) {
        out_error = "VFT remap buffer too small for slot write";
        return false;
    }
    std::memcpy(buf + off, &target_id, sizeof(target_id));
    return true;
}

/* Write an IFT remap slot: allows 0..target_count-1, kGmNativeVftEmptySlot (0xFFFFFFFFu),
 * or kGmNativeIftOpaqueTriSlot (0xFFFFFFFEu). */
inline bool write_ift_remap_slot(uint8_t *buf,
                                 size_t buf_len,
                                 uint32_t function_count,
                                 uint32_t slot,
                                 uint32_t target_id,
                                 uint32_t target_count,
                                 std::string &out_error) {
    if (!buf) {
        out_error = "null IFT remap buffer";
        return false;
    }
    if (slot >= function_count) {
        out_error = "IFT slot index out of bounds";
        return false;
    }
    if (target_id != kGmNativeVftEmptySlot &&
        target_id != kGmNativeIftOpaqueTriSlot &&
        target_id >= target_count) {
        out_error = "IFT target_id out of range for linked function table";
        return false;
    }
    const size_t off =
        static_cast<size_t>(kGmNativeVftRemapHeaderBytes) + static_cast<size_t>(slot) * 4u;
    if (buf_len < off + 4u) {
        out_error = "IFT remap buffer too small for slot write";
        return false;
    }
    std::memcpy(buf + off, &target_id, sizeof(target_id));
    return true;
}

inline uint32_t vft_lookup_slot_sim(const uint8_t *buf, size_t buf_len, uint32_t slot) {
    if (!buf || buf_len < kGmNativeVftRemapHeaderBytes) {
        return kGmNativeVftEmptySlot;
    }
    uint32_t count = 0u;
    uint32_t magic = 0u;
    std::memcpy(&count, buf + 0u, sizeof(count));
    std::memcpy(&magic, buf + 4u, sizeof(magic));
    if (magic != kGmNativeVftRemapMagic || slot >= count) {
        return kGmNativeVftEmptySlot;
    }
    const size_t off =
        static_cast<size_t>(kGmNativeVftRemapHeaderBytes) + static_cast<size_t>(slot) * 4u;
    if (buf_len < off + 4u) {
        return kGmNativeVftEmptySlot;
    }
    uint32_t target_id = kGmNativeVftEmptySlot;
    std::memcpy(&target_id, buf + off, sizeof(target_id));
    return target_id;
}

inline bool collect_linked_function_names(const std::vector<std::string> &public_fns,
                                          const std::vector<std::string> &private_fns,
                                          std::vector<std::string> &out_names,
                                          std::string &out_error) {
    out_names.clear();
    std::unordered_set<std::string> seen;
    auto push_all = [&](const std::vector<std::string> &src) -> bool {
        for (const auto &name : src) {
            if (name.empty()) {
                out_error = "empty linked function name";
                out_names.clear();
                return false;
            }
            if (seen.insert(name).second) {
                out_names.push_back(name);
            }
        }
        return true;
    };
    return push_all(public_fns) && push_all(private_fns);
}

inline bool validate_vft_bind_slot(uint64_t vft_va,
                                   uint64_t vft_bytes,
                                   uint32_t slot,
                                   uint32_t max_slots,
                                   uint64_t &out_va,
                                   uint64_t &out_len) {
    out_va = 0ull;
    out_len = 0ull;
    if (slot >= max_slots) {
        return false;
    }
    if (vft_va == 0ull && vft_bytes == 0ull) {
        return true;
    }
    if (vft_va == 0ull || vft_bytes < kGmNativeVftRemapHeaderBytes) {
        return false;
    }
    if ((vft_va & (kGmNativeVftBoAlignBytes - 1ull)) != 0ull) {
        return false;
    }
    const uint64_t hi = vft_va >> 47u;
    if (hi != 0ull && hi != 0x1FFFFull) {
        return false;
    }
    if (vft_va > std::numeric_limits<uint64_t>::max() - vft_bytes) {
        return false;
    }
    out_va = vft_va;
    out_len = vft_bytes;
    return true;
}

inline bool validate_vft_handle_ownership(const void *handle_owner, const void *table_owner) {
    return handle_owner != nullptr && handle_owner == table_owner;
}

} // namespace gm::native::vft

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_VFT_PURE_H */
