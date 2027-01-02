// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// native_metal_pure.h: Pure IOAccelConfig population/validation, vhook
// dispatch/rate-limiting, buffer-cap scaling, AppleGVA publication policy,
// and GarnetMetalOps ABI 8 link verdicts.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "../GarnetMetalOps.h"

namespace garnetmetal {

constexpr uint32_t kOk          = 0u;
constexpr uint32_t kBadArg      = 0xe00002c2u;
constexpr uint32_t kUnsupported = 0xe00002c7u;
constexpr uint32_t kNotReady    = 0xe00002d8u;

constexpr uint32_t kReadyNo  = 0u;
constexpr uint32_t kReadyYes = 1u;

constexpr uint32_t kOpsFlags = GARNET_METAL_F_SOFTWARE_ONLY;
constexpr uint32_t kOpsCaps  = GARNET_CAP_VHOOK |
                               GARNET_CAP_NATIVE_OPEN |
                               GARNET_CAP_PRE_REGISTER |
                               GARNET_CAP_TELEMETRY |
                               GARNET_CAP_TELEMETRY_V2 |
                               GARNET_CAP_TELEMETRY_V3 |
                               GARNET_CAP_IOACCEL_RES |
                               GARNET_CAP_ACCEL_LIFECYCLE;

constexpr uint64_t kKernelMin = 0xFFFFFF8000000000ull;

constexpr uint32_t ready_at_publish(bool stickyNo, bool hungNow) {
    return (stickyNo || hungNow) ? kReadyNo : kReadyYes;
}

constexpr bool ready_sticky_after(bool wasSticky, bool hungEvent) {
    return wasSticky || hungEvent;
}

constexpr uint32_t native_open_verdict(bool typeOk, bool devLive, bool isAccel, bool linkLive) {
    if (!typeOk)  return kUnsupported;
    if (!devLive) return kNotReady;
    if (!isAccel) return kBadArg;
    if (!linkLive) return kNotReady;
    return kOk;
}

// ---- IOAccelConfig layout & atomic population ------------------------------
constexpr uint32_t kCfgBytes  = 0x90u;
constexpr uint32_t kOffName   = 0x00u;
constexpr uint32_t kOffF0       = 0x08u;
constexpr uint32_t kOffF2       = 0x14u;
constexpr uint32_t kOffVramRam  = 0x20u;
constexpr uint32_t kOffF4       = 0x28u;
constexpr uint32_t kOffLim30    = 0x30u;
constexpr uint32_t kOffLim32    = 0x32u;
constexpr uint32_t kOffPipeUC   = 0x47u;
constexpr uint32_t kOffLim4c    = 0x4cu;
constexpr uint32_t kOffLim50      = 0x50u;
constexpr uint32_t kOffLim54      = 0x54u;
// IOAccelConfig +0x88 is peer_group_id (copied into MTLIOAccelDevice._peerGroupID);
// +0x20 (kOffVramRam) already populates both _videoRam and _textureRam.
constexpr uint32_t kOffPeerGroupId = 0x88u;

enum CfgCheck : uint32_t {
    kCfgOk      = 0u,
    kCfgNoName  = 1u,
    kCfgPipeUC  = 2u,
    kCfgLimit30 = 3u,
    kCfgLimit32 = 4u,
    kCfgLimit4c = 5u,
    kCfgLimit50 = 6u,
    kCfgLimit54 = 7u,
};

struct CfgStore {
    uint32_t off;
    uint8_t  width;   // 0 = 8-byte name pointer, else 1/2/4/8-byte immediate
    uint64_t value;
};

constexpr uint32_t kDefaultIoAccelAlignMask = 255u;         // 256-byte row alignment mask (+0x50)
constexpr uint32_t kMinIoAccelAlignMask     = 63u;          // 64-byte minimum row alignment mask
constexpr uint32_t kMaxIoAccelAlignMask     = 255u;         // 256-byte maximum row alignment mask
constexpr uint32_t kDefaultIoAccelMaxBpr    = 0x7fffffffu;  // max bytesPerRow (+0x54)

constexpr bool ioaccel_align_mask_valid(uint32_t mask) {
    // Valid power-of-two-minus-one masks in [63, 255]: 63 (64B), 127 (128B), 255 (256B).
    return mask >= kMinIoAccelAlignMask &&
           mask <= kMaxIoAccelAlignMask &&
           ((mask & (mask + 1u)) == 0u);
}

constexpr uint32_t resolve_ioaccel_align_mask(bool present, uint32_t argVal) {
    return (present && ioaccel_align_mask_valid(argVal)) ? argVal : kDefaultIoAccelAlignMask;
}

// 14 stores matching IOAccelConfig requirements (headless: +0x47 = 0).
// Indices [1] (+0x08) and [6] (+0x28) are static_assert'd in native_disp_pure.h;
// always append new stores at the end to preserve those indices.
constexpr CfgStore kCfgStores[14] = {
    { 0x00u, 0u, 0ull                       },
    { 0x08u, 4u, 0x00480000ull              },
    { 0x64u, 4u, 0x00000002ull              },
    { 0x0cu, 8u, 0x0000000000000007ull      },
    { 0x14u, 8u, 0x0000002000000000ull      },
    { 0x20u, 8u, 0x0000000040000000ull      },
    { 0x28u, 8u, 0x0000100000000008ull      },
    { 0x30u, 4u, 0x40004000ull              },
    { 0x47u, 1u, 0x00ull                    },
    { 0x68u, 8u, 0x000000010000000aull      },
    { 0x88u, 8u, 0x0000000000000000ull      },
    { 0x5cu, 4u, 0x00000004ull              },
    { 0x50u, 4u, kDefaultIoAccelAlignMask   },
    { 0x54u, 4u, kDefaultIoAccelMaxBpr      },
};

inline void st_le(uint8_t *buf, uint32_t off, uint8_t width, uint64_t val) {
    for (uint8_t i = 0u; i < width; ++i) {
        buf[off + i] = static_cast<uint8_t>((val >> (i * 8u)) & 0xFFu);
    }
}

inline uint64_t ld_le(const uint8_t *buf, uint8_t width) {
    uint64_t v = 0ull;
    for (uint8_t i = 0u; i < width; ++i) {
        v |= static_cast<uint64_t>(buf[i]) << (i * 8u);
    }
    return v;
}

inline void config_fill(uint8_t *buf, uint64_t namePtr) {
    for (const CfgStore &s : kCfgStores) {
        if (s.width == 0u) st_le(buf, s.off, 8u, namePtr);
        else               st_le(buf, s.off, s.width, s.value);
    }
}

inline uint32_t config_check(const uint8_t *buf) {
    if (ld_le(buf + kOffName, 8u) == 0ull)   return kCfgNoName;
    if (buf[kOffPipeUC] != 0u)               return kCfgPipeUC;
    if (ld_le(buf + kOffLim30, 2u) == 0ull)  return kCfgLimit30;
    if (ld_le(buf + kOffLim32, 2u) == 0ull)  return kCfgLimit32;
    if (ld_le(buf + kOffLim4c, 4u) == 0ull)  return kCfgLimit4c;
    if (ld_le(buf + kOffLim50, 4u) == 0ull)  return kCfgLimit50;
    if (ld_le(buf + kOffLim54, 4u) == 0ull)  return kCfgLimit54;
    return kCfgOk;
}

inline int config_populate(uint8_t *cfg, uint32_t bytes, uint64_t namePtr,
                           uint64_t vramBytes = 0ull,
                           uint32_t alignMask = kDefaultIoAccelAlignMask) {
    if (cfg == nullptr || bytes != kCfgBytes || namePtr == 0ull) return 1;
    uint8_t work[kCfgBytes];
    for (uint32_t i = 0u; i < kCfgBytes; ++i) work[i] = cfg[i];
    config_fill(work, namePtr);
    if (vramBytes != 0ull) {
        st_le(work, kOffVramRam, 8u, vramBytes);
    }
    st_le(work, kOffLim50, 4u, resolve_ioaccel_align_mask(true, alignMask));
    const uint32_t chk = config_check(work);
    if (chk != kCfgOk) return (int)(10u + chk);
    for (uint32_t i = 0u; i < kCfgBytes; ++i) cfg[i] = work[i];
    return 0;
}

// ---- Stamp page, task window, factory mask ---------------------------------
constexpr uint32_t kStampBytes          = 0x1000u;
constexpr uint64_t kStampPhysMask       = 0xFFFFFFFFFF000ull; // 4 KiB aligned, below 2^52
constexpr uint64_t kTaskVaSize          = 0x400000000ull;     // 16 GiB task VA window
// Reserve low kernel window [0x0000..0x3FFFF] across WS VMID 8 and pooled VMIDs 9..15:
// null guard (0x0000), buffer-op IB (0x1000), VCN5 staging (0x2000..0x39FFF), and the
// 2 fixed SQ-trap pages (Page 0 RO+X TBA @ 0x3E000, Page 1 reserved TMA @ 0x3F000).
constexpr uint64_t kTaskSqTrapTbaVa     = 0x3E000ull;
constexpr uint64_t kTaskSqTrapTmaVa     = 0x3F000ull;
constexpr uint32_t kTaskSqTrapPages     = 2u;
constexpr uint64_t kTaskVaReserve       = 0x40000ull;         // [0x0000..0x3FFFF] reserved (incl. TBA/TMA)

constexpr bool stamp_page_ok(uint64_t phys, uint64_t segLen, uint64_t descLen) {
    return phys != 0ull &&
           (phys & 0xFFFull) == 0ull &&
           (phys & ~kStampPhysMask) == 0ull &&
           segLen >= kStampBytes &&
           descLen >= kStampBytes;
}

inline int task_window(uint32_t kind, uint64_t *size, uint64_t *reserve) {
    if (kind > 1u || size == nullptr || reserve == nullptr) return -1;
    *size    = kTaskVaSize;
    *reserve = kTaskVaReserve;
    return 0;
}

constexpr uint32_t factory_mask(bool present, uint32_t val) {
    return present ? (val & 0x7Fu) : 0u;
}

// ---- Vhook rate limiter & safe out-parameter handler -----------------------
constexpr uint32_t kVhookLogFirst = 4u;
constexpr uint32_t kVhookLogEvery = 4096u;
constexpr uint32_t kVhookBuckets  = 64u;

enum VhLogKind : uint32_t {
    kVhLogNone  = 0u,
    kVhLogFull  = 1u,
    kVhLogCount = 2u,
};

struct VhookCounts {
    uint32_t key[kVhookBuckets];
    uint32_t cnt[kVhookBuckets];
    uint32_t overflow;
};

inline uint32_t vhook_count(VhookCounts &t, uint32_t cls, uint32_t slot) {
    const uint32_t k = ((cls & 0xFFFFu) << 16) | (slot & 0xFFFFu) | 0x80000000u;
    for (uint32_t i = 0u; i < kVhookBuckets; ++i) {
        if (t.key[i] == k) return ++t.cnt[i];
        if (t.key[i] == 0u) {
            t.key[i] = k;
            t.cnt[i] = 1u;
            return 1u;
        }
    }
    return ++t.overflow;
}

constexpr uint32_t vhook_log_kind(uint32_t n) {
    if (n >= 1u && n <= kVhookLogFirst) return kVhLogFull;
    if (n > kVhookLogFirst && (n % kVhookLogEvery) == 0u) return kVhLogCount;
    return kVhLogNone;
}

inline bool vhook_ptr_ok(uint64_t ptr, uint64_t align, uint64_t kmin) {
    return ptr != 0ull && ptr >= kmin && (ptr & (align - 1ull)) == 0ull;
}

inline int vhook_handle(uint32_t mask, uint32_t cls, uint32_t slot,
                        const uint64_t *args, uint32_t nargs,
                        uint64_t *ret, uint64_t kmin) {
    if ((nargs != 0u && args == nullptr) || ret == nullptr) return 0;
    if (cls == GARNET_VC_VIDMEMORY && (mask & GARNET_FACT_VIDMEMORY) != 0u) {
        if (slot == 43u && nargs == 2u) {
            if (!vhook_ptr_ok(args[1], 8u, kmin)) return 0;
            *reinterpret_cast<uint64_t *>(static_cast<uintptr_t>(args[1])) = 0ull;
            *ret = 0ull;
            return 1;
        }
        if (slot == 61u && nargs == 0u) {
            *ret = 1ull;
            return 1;
        }
        return 0;
    }
    if (cls == GARNET_VC_RESOURCE && (mask & GARNET_FACT_RESOURCE) != 0u) {
        if ((slot == 60u || slot == 61u) && nargs == 3u) {
            if (!vhook_ptr_ok(args[2], 4u, kmin)) return 0;
            *reinterpret_cast<uint32_t *>(static_cast<uintptr_t>(args[2])) = 0u;
            *ret = 0ull;
            return 1;
        }
        if (slot == 62u && nargs == 2u) {
            if (!vhook_ptr_ok(args[0], 8u, kmin) || !vhook_ptr_ok(args[1], 8u, kmin)) return 0;
            if (args[0] == args[1]) return 0;
            *reinterpret_cast<uint64_t *>(static_cast<uintptr_t>(args[0])) = 0ull;
            *reinterpret_cast<uint64_t *>(static_cast<uintptr_t>(args[1])) = 0ull;
            *ret = 0ull;
            return 1;
        }
        return 0;
    }
    return 0;
}

// ---- VRAM-derived Metal buffer caps ----------------------------------------
constexpr uint64_t kMaxSingleBuffer = 4ull << 30;

constexpr uint64_t max_buffer_bytes(uint64_t poolBytes) {
    return poolBytes < kMaxSingleBuffer ? poolBytes : kMaxSingleBuffer;
}

constexpr uint64_t composite_max_buffer_bytes(uint64_t poolBytes, uint64_t budgetBytes) {
    const uint64_t single = max_buffer_bytes(poolBytes);
    const uint64_t clampedBudget = budgetBytes <= poolBytes ? budgetBytes : poolBytes;
    return clampedBudget > single ? clampedBudget : single;
}

// ---- AppleGVA IORegistry publication policy --------------------------------
constexpr uint32_t kGvaRendererId         = 0x01020000u;
constexpr uint32_t kGvaRendererSubId      = 3u;
constexpr uint32_t kGvaHevcDecodeProfiles[3] = { 1u, 2u, 3u }; // Main, Main10, MainStillPicture
constexpr uint32_t kGvaHevcEncodeProfiles[2] = { 1u, 2u };     // Main, Main10
constexpr uint32_t kGvaHevcMaxDecodeLevel = 186u;              // Level 6.2
constexpr uint32_t kGvaHevcMaxEncodeLevel = 183u;              // Level 6.1
constexpr uint32_t kGvaEncodeQualityRating = 50u;
constexpr uint32_t kGvaEncodeVtRating      = 350u;

constexpr bool gva_boot_enabled(bool present, uint32_t val) {
    return !present || val != 0u;
}

constexpr bool gva_publish_enabled(bool bootOn, uint32_t vcnSubmitMask, bool vtEnabled, bool hung) {
    return bootOn && vcnSubmitMask != 0u && vtEnabled && !hung;
}

} // namespace garnetmetal
