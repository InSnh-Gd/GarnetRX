/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_vft_pure.h - Pure C++17 ABI, validation, remap-buffer encoding,
 * linked-function deduplication, and kill-switch policy for pure-native
 * MTLVisibleFunctionTable / MTLLinkedFunctions / MTLFunctionHandle.
 *
 * Matches NativeMetal-AMD GmAirLoweringOptions::rt_vft_use_remap_table GVFT v2 ABI:
 *   +0:  uint32_t entry_count      (functionCount, 0..65536)
 *   +4:  uint32_t magic            (0x54465647u "GVFT" LE)
 *   +8:  uint32_t buf_table_offset (0 = none; else 8B-aligned >= 16 + entry_count*4)
 *   +12: uint32_t buf_slot_count   (0..31 private buffer VA slots)
 *   +16 + slot*4: uint32_t target_id (0..targets-1, 0xFFFFFFFFu empty, 0xFFFFFFFEu opaque tri)
 *   buf_table_offset + i*8: uint64_t slot_va (0 = fallback to caller Stage Table slot i)
 * Zero Objective-C / zero Vulkan / zero SPIR-V.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_VFT_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_VFT_PURE_H

#include "gm_native_ws_policy.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace gm::native::vft {

inline constexpr uint32_t kGmNativeVftRemapMagic = 0x54465647u; /* "GVFT" LE */
inline constexpr uint32_t kGmNativeVftEmptySlot = 0xFFFFFFFFu;
inline constexpr uint32_t kGmNativeIftOpaqueTriSlot = 0xFFFFFFFEu;
inline constexpr uint32_t kGmNativeVftRemapHeaderBytes = 16u;
inline constexpr uint32_t kGmNativeVftBufTableOffOffset = 8u;
inline constexpr uint32_t kGmNativeVftBufSlotCountOffset = 12u;
inline constexpr uint32_t kGmNativeVftMaxFunctionCount = 65536u;
inline constexpr uint64_t kGmNativeVftBoAlignBytes = 256ull;
inline constexpr uint32_t kGmNativeVftMaxBufferSlots = 31u;

struct GvftLayout {
    uint32_t entry_count = 0u;
    uint32_t buf_table_offset = 0u;
    uint32_t buf_slot_count = 0u;
    uint64_t raw_bytes = 0ull;
    uint64_t alloc_bytes = 0ull;
};

inline bool plan_gvft_layout(uint64_t function_count,
                             uint32_t buf_slot_count,
                             GvftLayout &out,
                             std::string &out_error) {
    out = {};
    if (function_count > kGmNativeVftMaxFunctionCount) {
        out_error = "GVFT functionCount exceeds 65536";
        return false;
    }
    if (buf_slot_count > kGmNativeVftMaxBufferSlots) {
        out_error = "GVFT buf_slot_count exceeds 31";
        return false;
    }
    const uint64_t entries_end =
        static_cast<uint64_t>(kGmNativeVftRemapHeaderBytes) + function_count * 4ull;
    uint64_t raw = entries_end;
    uint32_t buf_off = 0u;
    if (buf_slot_count > 0u) {
        const uint64_t aligned_off = (entries_end + 7ull) & ~7ull;
        if (aligned_off > std::numeric_limits<uint32_t>::max()) {
            out_error = "GVFT buf_table_offset overflows uint32_t";
            return false;
        }
        buf_off = static_cast<uint32_t>(aligned_off);
        const uint64_t buf_bytes = static_cast<uint64_t>(buf_slot_count) * sizeof(uint64_t);
        if (buf_bytes > std::numeric_limits<uint64_t>::max() - aligned_off) {
            out_error = "GVFT buffer table size overflow";
            return false;
        }
        raw = aligned_off + buf_bytes;
    }
    if (raw > std::numeric_limits<uint64_t>::max() - (kGmNativeVftBoAlignBytes - 1ull)) {
        out_error = "GVFT allocation alignment overflow";
        return false;
    }
    out.entry_count = static_cast<uint32_t>(function_count);
    out.buf_table_offset = buf_off;
    out.buf_slot_count = buf_slot_count;
    out.raw_bytes = raw;
    out.alloc_bytes =
        (raw + (kGmNativeVftBoAlignBytes - 1ull)) & ~(kGmNativeVftBoAlignBytes - 1ull);
    return true;
}

/* Default-ON with =0 kill-switch (WindowServer always false). */
inline bool native_vft_enabled(const char *env_val) {
    return !(env_val && env_val[0] == '0' && env_val[1] == '\0');
}

/* Forced false in WindowServer; default-ON with GARNET_NATIVE_VFT=0 kill-switch. */
inline bool native_vft_ready(bool is_window_server, const char *env_val) {
    if (ws_refuses(is_window_server, WsFeature::VisibleFunctionTables)) {
        return false;
    }
    return native_vft_enabled(env_val);
}

inline bool validate_vft_descriptor(uint64_t function_count,
                                    uint64_t &out_alloc_bytes,
                                    std::string &out_error) {
    out_alloc_bytes = 0ull;
    GvftLayout layout{};
    if (!plan_gvft_layout(function_count, 0u, layout, out_error)) {
        return false;
    }
    out_alloc_bytes = layout.alloc_bytes;
    return true;
}

inline bool init_gvft_remap_buffer_v2(uint8_t *buf,
                                      size_t buf_len,
                                      const GvftLayout &layout,
                                      std::string &out_error) {
    if (!buf) {
        out_error = "null GVFT remap buffer";
        return false;
    }
    if (layout.entry_count > kGmNativeVftMaxFunctionCount ||
        layout.buf_slot_count > kGmNativeVftMaxBufferSlots) {
        out_error = "GVFT layout counts out of bounds";
        return false;
    }
    const uint64_t entries_end =
        static_cast<uint64_t>(kGmNativeVftRemapHeaderBytes) +
        static_cast<uint64_t>(layout.entry_count) * 4ull;
    uint64_t need = entries_end;
    if (layout.buf_slot_count > 0u) {
        if (layout.buf_table_offset < entries_end || (layout.buf_table_offset & 7u) != 0u) {
            out_error = "GVFT buf_table_offset misaligned or overlaps remap table";
            return false;
        }
        const uint64_t buf_bytes =
            static_cast<uint64_t>(layout.buf_slot_count) * sizeof(uint64_t);
        if (buf_bytes > std::numeric_limits<uint64_t>::max() - layout.buf_table_offset) {
            out_error = "GVFT buffer table span overflow";
            return false;
        }
        need = static_cast<uint64_t>(layout.buf_table_offset) + buf_bytes;
    } else if (layout.buf_table_offset != 0u) {
        out_error = "GVFT buf_table_offset must be 0 when buf_slot_count is 0";
        return false;
    }
    if (static_cast<uint64_t>(buf_len) < need) {
        out_error = "GVFT remap buffer smaller than header + tables";
        return false;
    }
    const uint32_t magic = kGmNativeVftRemapMagic;
    std::memcpy(buf + 0u, &layout.entry_count, sizeof(layout.entry_count));
    std::memcpy(buf + 4u, &magic, sizeof(magic));
    std::memcpy(buf + kGmNativeVftBufTableOffOffset, &layout.buf_table_offset,
                sizeof(layout.buf_table_offset));
    std::memcpy(buf + kGmNativeVftBufSlotCountOffset, &layout.buf_slot_count,
                sizeof(layout.buf_slot_count));
    for (uint32_t i = 0u; i < layout.entry_count; ++i) {
        const uint32_t empty = kGmNativeVftEmptySlot;
        std::memcpy(buf + kGmNativeVftRemapHeaderBytes + static_cast<size_t>(i) * 4u,
                    &empty, sizeof(empty));
    }
    if (layout.buf_slot_count > 0u) {
        std::memset(buf + layout.buf_table_offset, 0,
                    static_cast<size_t>(layout.buf_slot_count) * sizeof(uint64_t));
    }
    return true;
}

inline bool init_vft_remap_buffer(uint8_t *buf,
                                  size_t buf_len,
                                  uint32_t function_count,
                                  std::string &out_error) {
    GvftLayout layout{};
    if (!plan_gvft_layout(function_count, 0u, layout, out_error)) {
        return false;
    }
    return init_gvft_remap_buffer_v2(buf, buf_len, layout, out_error);
}

inline bool validate_gvft_buffer_bind(uint64_t buf_va,
                                      uint64_t buf_len,
                                      uint64_t offset,
                                      uint32_t slot,
                                      uint32_t max_slots,
                                      uint64_t &out_va,
                                      std::string &out_error) {
    out_va = 0ull;
    if (slot >= max_slots || slot >= kGmNativeVftMaxBufferSlots) {
        out_error = "GVFT buffer slot index out of bounds";
        return false;
    }
    if (buf_va == 0ull) {
        return true;
    }
    if (offset > buf_len) {
        out_error = "GVFT buffer offset exceeds buffer length";
        return false;
    }
    if (offset > std::numeric_limits<uint64_t>::max() - buf_va) {
        out_error = "GVFT buffer effective VA overflow";
        return false;
    }
    const uint64_t eff = buf_va + offset;
    const uint64_t hi = eff >> 47u;
    if (hi != 0ull && hi != 0x1FFFFull) {
        out_error = "GVFT buffer effective VA non-canonical";
        return false;
    }
    out_va = eff;
    return true;
}

inline bool write_gvft_buffer_slot(uint8_t *buf,
                                   size_t buf_len,
                                   uint32_t slot,
                                   uint64_t eff_va,
                                   std::string &out_error) {
    if (!buf || buf_len < kGmNativeVftRemapHeaderBytes) {
        out_error = "GVFT buffer too small for header";
        return false;
    }
    uint32_t entry_count = 0u, magic = 0u, buf_off = 0u, buf_cnt = 0u;
    std::memcpy(&entry_count, buf + 0u, 4u);
    std::memcpy(&magic, buf + 4u, 4u);
    std::memcpy(&buf_off, buf + kGmNativeVftBufTableOffOffset, 4u);
    std::memcpy(&buf_cnt, buf + kGmNativeVftBufSlotCountOffset, 4u);
    if (magic != kGmNativeVftRemapMagic) {
        out_error = "GVFT magic mismatch";
        return false;
    }
    if (entry_count > kGmNativeVftMaxFunctionCount ||
        buf_off == 0u || (buf_off & 7u) != 0u ||
        buf_cnt == 0u || buf_cnt > kGmNativeVftMaxBufferSlots) {
        out_error = "GVFT private buffer table absent or malformed";
        return false;
    }
    const uint64_t entries_end =
        static_cast<uint64_t>(kGmNativeVftRemapHeaderBytes) +
        static_cast<uint64_t>(entry_count) * 4ull;
    if (static_cast<uint64_t>(buf_off) < entries_end || slot >= buf_cnt) {
        out_error = "GVFT private buffer slot out of bounds or overlapping";
        return false;
    }
    const uint64_t slot_off =
        static_cast<uint64_t>(buf_off) + static_cast<uint64_t>(slot) * sizeof(uint64_t);
    if (slot_off > static_cast<uint64_t>(buf_len) ||
        sizeof(uint64_t) > static_cast<uint64_t>(buf_len) - slot_off) {
        out_error = "GVFT private buffer slot write exceeds buffer length";
        return false;
    }
    std::memcpy(buf + slot_off, &eff_va, sizeof(eff_va));
    return true;
}

inline uint64_t read_gvft_buffer_slot_sim(const uint8_t *buf, size_t buf_len, uint32_t slot) {
    if (!buf || buf_len < kGmNativeVftRemapHeaderBytes) {
        return 0ull;
    }
    uint32_t entry_count = 0u, magic = 0u, buf_off = 0u, buf_cnt = 0u;
    std::memcpy(&entry_count, buf + 0u, 4u);
    std::memcpy(&magic, buf + 4u, 4u);
    std::memcpy(&buf_off, buf + kGmNativeVftBufTableOffOffset, 4u);
    std::memcpy(&buf_cnt, buf + kGmNativeVftBufSlotCountOffset, 4u);
    if (magic != kGmNativeVftRemapMagic || entry_count > kGmNativeVftMaxFunctionCount ||
        buf_off == 0u || (buf_off & 7u) != 0u || buf_cnt == 0u ||
        buf_cnt > kGmNativeVftMaxBufferSlots || slot >= buf_cnt) {
        return 0ull;
    }
    const uint64_t entries_end =
        static_cast<uint64_t>(kGmNativeVftRemapHeaderBytes) +
        static_cast<uint64_t>(entry_count) * 4ull;
    if (static_cast<uint64_t>(buf_off) < entries_end) {
        return 0ull;
    }
    const uint64_t slot_off =
        static_cast<uint64_t>(buf_off) + static_cast<uint64_t>(slot) * sizeof(uint64_t);
    if (slot_off > static_cast<uint64_t>(buf_len) ||
        sizeof(uint64_t) > static_cast<uint64_t>(buf_len) - slot_off) {
        return 0ull;
    }
    uint64_t va = 0ull;
    std::memcpy(&va, buf + slot_off, sizeof(va));
    return va;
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

inline bool collect_linked_function_groups(
    const std::vector<std::string> &public_fns,
    const std::vector<std::string> &private_fns,
    const std::unordered_map<std::string, std::vector<std::string>> &groups,
    std::vector<std::string> &out_names,
    std::unordered_map<std::string, std::vector<std::string>> &out_groups,
    std::string &out_error) {
    out_names.clear();
    out_groups.clear();
    std::unordered_set<std::string> seen;
    auto push_name = [&](const std::string &name) -> bool {
        if (name.empty() || name.find('\0') != std::string::npos) {
            out_error = "empty or invalid linked function name";
            out_names.clear();
            out_groups.clear();
            return false;
        }
        if (seen.insert(name).second) {
            out_names.push_back(name);
        }
        return true;
    };
    for (const auto &n : public_fns) {
        if (!push_name(n)) return false;
    }
    for (const auto &n : private_fns) {
        if (!push_name(n)) return false;
    }
    std::vector<std::string> keys;
    keys.reserve(groups.size());
    for (const auto &kv : groups) {
        keys.push_back(kv.first);
    }
    std::sort(keys.begin(), keys.end());
    for (const auto &gname : keys) {
        if (gname.empty() || gname.find('\0') != std::string::npos) {
            out_error = "empty or invalid linkedFunctions group name";
            out_names.clear();
            out_groups.clear();
            return false;
        }
        const auto &members = groups.at(gname);
        if (members.empty()) {
            continue;
        }
        std::unordered_set<std::string> gseen;
        auto &dst = out_groups[gname];
        dst.reserve(members.size());
        for (const auto &m : members) {
            if (!push_name(m)) return false;
            if (gseen.insert(m).second) {
                dst.push_back(m);
            }
        }
    }
    return true;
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
