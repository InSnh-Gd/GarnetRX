// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// rebar_pure.h: Pure PCIe Resizable BAR (Cap 0x15) census, BAR0 aperture
// planning, pool sizing, console/cursor layout validation, and 64-bit CPU
// BAR0 boundary checks.

#pragma once

#include <stdint.h>

namespace rdna4rebar {

constexpr uint64_t kKiB = 1ull << 10;
constexpr uint64_t kMiB = 1ull << 20;
constexpr uint64_t kGiB = 1ull << 30;

constexpr uint64_t kMaxBar0Map       = 1ull * kGiB;       // Default BAR0 map cap without full-BAR opt-in
constexpr uint64_t kMaxBar0Full      = 32ull * kGiB;      // Full-BAR ceiling (ReBAR size code 15)
constexpr uint32_t kFullBarRebarCode = 15u;               // 1 MiB << 15 = 32 GiB
constexpr uint64_t kLimitAlign       = 64ull * kKiB;      // vramLimit alignment
constexpr uint64_t kLimitSlack       = 64ull * kMiB;      // Slack kept below VRAM - hiReserve for hi-pool
constexpr uint64_t kVisAllocOffset   = 0x01800000ull;     // 24 MiB above vramBase (matches kGMCVRAMAllocOffset)
constexpr uint64_t kCursorBytes      = 128ull * kKiB;     // Double-buffered (2x64 KiB) boot cursor guard after console
constexpr uint64_t kNoConsole        = ~0ull;             // Sentinel when boot console is not in BAR0
constexpr uint32_t kExtCapRebar      = 0x0015u;           // PCIe Extended Capability ID: Resizable BAR
constexpr uint32_t kMaxRebarEntries  = 6u;
constexpr uint32_t kMaxExtraAperturePoints = 16u;

enum PlanReason : uint32_t {
    kOk                = 0u,
    kLenZero           = 1u,
    kLenNotPow2        = 2u,
    kLenTooBig         = 3u,
    kAddrZero          = 4u,
    kAddrMismatch      = 5u,
    kAddrMisaligned    = 6u,
    kAddrWrap          = 7u,
    kNoRebarCap        = 8u,
    kRebarMismatch     = 9u,
    kVramTooSmall      = 10u,
    kMapCapZero        = 11u,
    kConsoleBeyond     = 12u,
    kFullBarNotAssigned = 13u,
    kBarOverlap        = 14u,
};

struct PlanIn {
    uint64_t ioLen          { 0ull };
    uint64_t ioAddr         { 0ull };
    uint64_t cfgAddr        { 0ull };
    bool     rebarPresent   { false };
    uint64_t rebarBytes     { 0ull };
    uint64_t vramBytes      { 0ull };
    uint64_t hiReserve      { 0ull };
    uint64_t consoleOff     { kNoConsole };
    uint64_t consoleLen     { 0ull };
    uint64_t mapCap         { kMaxBar0Map };
    bool     requireFullBar { false };
    bool     barOverlap     { false };
};

struct PlanOut {
    bool     ok        { false };
    uint32_t reason    { kOk };
    uint64_t mapLen    { 0ull };
    uint64_t vramLimit { 0ull };
};

struct Pools {
    uint64_t visBase { 0ull };
    uint64_t visSize { 0ull };
    bool     hi      { false };
    uint64_t hiBase  { 0ull };
    uint64_t hiSize  { 0ull };
};

struct RebarEntry {
    uint32_t barIdx  { 0u };
    uint32_t capReg  { 0u };
    uint32_t ctrlReg { 0u };
};

struct Census {
    bool       extReadable { false };
    bool       found       { false };
    uint32_t   capOff      { 0u };
    uint32_t   n           { 0u };
    RebarEntry e[kMaxRebarEntries] {};
};

struct LatchOut {
    bool     have     { false };
    bool     conflict { false };
    uint64_t base     { 0ull };
    uint64_t len      { 0ull };
};

constexpr bool is_pow2(uint64_t v) {
    return v != 0ull && (v & (v - 1ull)) == 0ull;
}

constexpr bool full_bar_enabled(bool argPresent, uint32_t argVal) {
    return !argPresent || argVal != 0u;
}

constexpr uint64_t map_cap_for(bool fullBar) {
    return fullBar ? kMaxBar0Full : kMaxBar0Map;
}

constexpr bool is_full_bar_aperture(uint64_t bar0Size, uint64_t vramLimit) {
    return bar0Size > kMaxBar0Map && vramLimit > kMaxBar0Map && vramLimit <= bar0Size;
}

constexpr bool ranges_overlap_64(uint64_t aBase, uint64_t aLen, uint64_t bBase, uint64_t bLen) {
    if (aLen == 0ull || bLen == 0ull) return false;
    const uint64_t aEnd = (aBase <= ~0ull - aLen) ? (aBase + aLen) : ~0ull;
    const uint64_t bEnd = (bBase <= ~0ull - bLen) ? (bBase + bLen) : ~0ull;
    return aBase < bEnd && bBase < aEnd;
}

constexpr bool bar_overlaps_any(uint64_t base, uint64_t len,
                                const uint64_t *otherBase, const uint64_t *otherLen, uint32_t count) {
    if (len == 0ull || otherBase == nullptr || otherLen == nullptr) return false;
    for (uint32_t i = 0u; i < count; ++i) {
        if (otherLen[i] == 0ull) continue;
        if (ranges_overlap_64(base, len, otherBase[i], otherLen[i])) return true;
    }
    return false;
}

constexpr uint64_t cfg_bar_addr(uint32_t lo, uint32_t hi) {
    const uint64_t lowAddr = static_cast<uint64_t>(lo & 0xFFFFFFF0u);
    const bool is64 = ((lo & 0x6u) == 0x4u);
    return is64 ? (lowAddr | (static_cast<uint64_t>(hi) << 32)) : lowAddr;
}

constexpr bool bar_addr_agree(uint64_t ioAddr, uint64_t cfgAddr) {
    return ioAddr != 0ull && ioAddr == cfgAddr;
}

constexpr uint64_t entry_bytes(uint32_t ctrlReg) {
    const uint32_t code = (ctrlReg >> 8) & 0x1Fu;
    return 1ull << (20u + code);
}

constexpr uint32_t entry_supported_mask(uint32_t capReg) {
    return capReg >> 4;
}

constexpr uint64_t entry_min_bytes(uint32_t supportedMask) {
    if (supportedMask == 0u) return 0ull;
    for (uint32_t code = 0u; code < 28u; ++code) {
        if ((supportedMask & (1u << code)) != 0u) return 1ull << (20u + code);
    }
    return 0ull;
}

template <class ReadFn>
inline Census census_read(ReadFn &&rd) {
    Census out {};
    const uint32_t d0 = rd(0u);
    const uint32_t firstExt = rd(0x100u);
    if (firstExt == 0xFFFFFFFFu || firstExt == d0) {
        out.extReadable = false;
        return out;
    }
    out.extReadable = true;
    uint32_t off = 0x100u;
    for (uint32_t step = 0u; step < 96u; ++step) {
        if (off < 0x100u || off > 0xFFCu || (off & 3u) != 0u) break;
        const uint32_t hdr = (step == 0u) ? firstExt : rd(off);
        if (hdr == 0u || hdr == 0xFFFFFFFFu) break;
        const uint32_t id   = hdr & 0xFFFFu;
        const uint32_t next = (hdr >> 20) & 0xFFCu;
        if (id == kExtCapRebar) {
            out.found  = true;
            out.capOff = off;
            const uint32_t ctrl0 = rd(off + 8u);
            uint32_t count = (ctrl0 >> 5) & 0x7u;
            if (count == 0u) count = 1u;
            if (count > kMaxRebarEntries) count = kMaxRebarEntries;
            out.n = count;
            for (uint32_t i = 0u; i < count; ++i) {
                const uint32_t eOff = off + 4u + i * 8u;
                const uint32_t cap  = rd(eOff);
                const uint32_t ctrl = (i == 0u) ? ctrl0 : rd(eOff + 4u);
                out.e[i].barIdx  = ctrl & 0x7u;
                out.e[i].capReg  = cap;
                out.e[i].ctrlReg = ctrl;
            }
            return out;
        }
        if (next == 0u || next == off) break;
        off = next;
    }
    return out;
}

constexpr int census_entry(const Census &c, uint32_t barIdx) {
    if (!c.found) return -1;
    for (uint32_t i = 0u; i < c.n && i < kMaxRebarEntries; ++i) {
        if (c.e[i].barIdx == barIdx) return static_cast<int>(i);
    }
    return -1;
}

constexpr PlanOut plan_bar0(const PlanIn &in) {
    PlanOut o {};
    if (in.mapCap == 0ull)                                  { o.reason = kMapCapZero; return o; }
    if (in.ioLen == 0ull)                                   { o.reason = kLenZero; return o; }
    if (!is_pow2(in.ioLen))                                 { o.reason = kLenNotPow2; return o; }
    if (in.ioLen > kMaxBar0Full)                            { o.reason = kLenTooBig; return o; }
    if (in.ioAddr == 0ull || in.cfgAddr == 0ull)            { o.reason = kAddrZero; return o; }
    if (in.ioAddr != in.cfgAddr)                            { o.reason = kAddrMismatch; return o; }
    if ((in.ioAddr & (in.ioLen - 1ull)) != 0ull)            { o.reason = kAddrMisaligned; return o; }
    if (in.ioAddr > ~0ull - in.ioLen)                       { o.reason = kAddrWrap; return o; }
    if (in.barOverlap)                                      { o.reason = kBarOverlap; return o; }
    if (in.ioLen > 256ull * kMiB && !in.rebarPresent)       { o.reason = kNoRebarCap; return o; }
    if (in.rebarPresent && in.rebarBytes != in.ioLen)       { o.reason = kRebarMismatch; return o; }
    if (in.requireFullBar && (in.ioLen <= kMaxBar0Map || in.ioLen < in.vramBytes)) {
        o.reason = kFullBarNotAssigned;
        return o;
    }
    if (in.hiReserve > ~0ull - kLimitSlack)                 { o.reason = kVramTooSmall; return o; }
    const uint64_t totalReserve = in.hiReserve + kLimitSlack;
    if (in.vramBytes <= totalReserve)                       { o.reason = kVramTooSmall; return o; }
    const uint64_t vramCap = (in.vramBytes - totalReserve) & ~(kLimitAlign - 1ull);
    if (vramCap == 0ull)                                    { o.reason = kVramTooSmall; return o; }

    const uint64_t mapLen = in.ioLen < in.mapCap ? in.ioLen : in.mapCap;
    const uint64_t limit  = mapLen < vramCap ? mapLen : vramCap;
    if (in.consoleOff != kNoConsole && in.consoleLen != 0ull) {
        if (in.consoleOff > limit || in.consoleLen > limit - in.consoleOff) {
            o.reason = kConsoleBeyond;
            return o;
        }
    }
    o.ok        = true;
    o.reason    = kOk;
    o.mapLen    = mapLen;
    o.vramLimit = limit;
    return o;
}

constexpr PlanOut plan_bar0_with_fallback(PlanIn &in,
                                          bool *fellBackOut = nullptr,
                                          uint32_t *fullRefusalOut = nullptr) {
    if (fellBackOut) *fellBackOut = false;
    if (fullRefusalOut) *fullRefusalOut = kOk;
    const PlanOut full = plan_bar0(in);
    if (full.ok || !in.requireFullBar) return full;
    if (fullRefusalOut) *fullRefusalOut = full.reason;
    if (full.reason != kFullBarNotAssigned) return full;
    in.requireFullBar = false;
    in.mapCap = kMaxBar0Map;
    if (fellBackOut) *fellBackOut = true;
    return plan_bar0(in);
}

constexpr uint64_t visible_size(uint64_t vramLimit, uint64_t bar0Size,
                                uint64_t realVramBytes, uint64_t fallback) {
    if (vramLimit != 0ull && vramLimit <= realVramBytes) return vramLimit;
    if (bar0Size != 0ull && bar0Size <= realVramBytes)   return bar0Size;
    return fallback;
}

constexpr Pools pool_sizes(uint64_t vramBase, uint64_t allocOff,
                           uint64_t vramLimit, uint64_t vramBytes, uint64_t hiReserve) {
    Pools p {};
    if (vramBase > ~0ull - allocOff) return p;
    const uint64_t visStart = vramBase + allocOff;
    p.visBase = visStart;
    if (vramLimit > visStart) p.visSize = vramLimit - visStart;
    if (vramBytes > hiReserve) {
        const uint64_t hiEnd = vramBytes - hiReserve;
        if (hiEnd > vramLimit) {
            p.hi     = true;
            p.hiBase = vramLimit;
            p.hiSize = hiEnd - vramLimit;
        }
    }
    return p;
}

constexpr LatchOut bar0_latch(uint64_t ioBase, uint64_t ioLen, uint64_t cfgBase, uint64_t cfgLen) {
    LatchOut o {};
    const bool hasIo  = (ioBase != 0ull && ioLen != 0ull);
    const bool hasCfg = (cfgBase != 0ull && cfgLen != 0ull);
    if (!hasIo && !hasCfg) {
        o.conflict = (cfgBase != 0ull && cfgLen == 0ull);
        return o;
    }
    if (hasIo && !hasCfg) {
        o.have     = true;
        o.conflict = (cfgBase != 0ull && cfgBase != ioBase);
        o.base     = ioBase;
        o.len      = ioLen;
        return o;
    }
    if (!hasIo && hasCfg) {
        o.have     = true;
        o.conflict = true;
        o.base     = cfgBase;
        o.len      = cfgLen;
        return o;
    }
    o.have     = true;
    o.conflict = (ioBase != cfgBase || ioLen != cfgLen);
    const uint64_t lo    = ioBase < cfgBase ? ioBase : cfgBase;
    const uint64_t ioEnd = (ioBase <= ~0ull - ioLen) ? (ioBase + ioLen) : ~0ull;
    const uint64_t cfEnd = (cfgBase <= ~0ull - cfgLen) ? (cfgBase + cfgLen) : ~0ull;
    const uint64_t hi    = ioEnd > cfEnd ? ioEnd : cfEnd;
    o.base = lo;
    o.len  = hi - lo;
    return o;
}

constexpr bool aperture_points(uint64_t vramBase, uint64_t vramLimit, uint64_t bar0Size, uint64_t out[3]) {
    if (vramLimit == 0ull || vramLimit > bar0Size || vramLimit < kLimitAlign) return false;
    const uint64_t top = vramLimit - kLimitAlign;
    if (vramBase >= top) return false;
    const uint64_t mid = (vramBase + (vramLimit - vramBase) / 2ull) & ~(kLimitAlign - 1ull);
    if (mid <= vramBase || mid >= top) return false;
    out[0] = vramBase;
    out[1] = mid;
    out[2] = top;
    return true;
}

constexpr uint32_t aperture_boundary_points(uint64_t vramBase, uint64_t vramLimit,
                                            uint64_t bar0Size, uint64_t vramBytes,
                                            uint64_t out[kMaxExtraAperturePoints]) {
    if (!is_full_bar_aperture(bar0Size, vramLimit)) return 0u;
    if (vramBytes != 0ull && vramLimit > vramBytes) return 0u;
    uint32_t n = 0u;
    for (uint64_t g = 4ull; g <= 28ull; g += 4ull) {
        const uint64_t boundary = g * kGiB;
        if (boundary + kLimitAlign > vramLimit) break;
        const uint64_t below = boundary - kLimitAlign;
        if (below > vramBase && n + 2u <= kMaxExtraAperturePoints) {
            out[n++] = below;
            out[n++] = boundary;
        }
    }
    return n;
}

constexpr bool layout_points_clear_console(uint64_t consoleOff, uint64_t consoleLen,
                                           const uint64_t *pts, uint32_t nPts) {
    if (consoleOff == kNoConsole || consoleLen == 0ull || pts == nullptr) return true;
    if (consoleLen > ~0ull - kCursorBytes || consoleOff > ~0ull - (consoleLen + kCursorBytes)) return false;
    const uint64_t cEnd = consoleOff + consoleLen + kCursorBytes;
    for (uint32_t i = 0u; i < nPts; ++i) {
        if (ranges_overlap_64(pts[i], kLimitAlign, consoleOff, cEnd - consoleOff)) return false;
    }
    return true;
}

constexpr bool layout_ok(uint64_t consoleOff, uint64_t consoleLen,
                         uint64_t vramBase, const uint64_t pts[3],
                         uint64_t visStart, uint64_t vramLimit) {
    if (consoleOff == kNoConsole || consoleLen == 0ull) return true;
    if (consoleLen > ~0ull - kCursorBytes || consoleOff > ~0ull - (consoleLen + kCursorBytes)) return false;
    const uint64_t cEnd = consoleOff + consoleLen + kCursorBytes;
    if (consoleOff + consoleLen > vramLimit) return false;
    // Console + cursor must not overlap [vramBase, vramBase + kVisAllocOffset) or [visStart, vramLimit).
    if (vramBase >= consoleOff && vramBase < cEnd) return false;
    if (vramBase < consoleOff && vramBase + kVisAllocOffset > consoleOff) return false;
    if (visStart < vramLimit && ranges_overlap_64(visStart, vramLimit - visStart, consoleOff, cEnd - consoleOff)) {
        return false;
    }
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (ranges_overlap_64(pts[i], kLimitAlign, consoleOff, cEnd - consoleOff)) return false;
    }
    return true;
}

constexpr bool console_in_bar0(uint64_t bar0Phys, uint64_t bar0ValidLen,
                               uint64_t fbPhys, uint64_t fbLen, uint64_t *outOff) {
    if (outOff) *outOff = kNoConsole;
    if (bar0Phys == 0ull || bar0ValidLen == 0ull || fbLen == 0ull) return false;
    if (bar0Phys > ~0ull - bar0ValidLen) return false;
    if (fbPhys < bar0Phys) return false;
    const uint64_t off = fbPhys - bar0Phys;
    if (off > bar0ValidLen || fbLen > bar0ValidLen - off) return false;
    if (outOff) *outOff = off;
    return true;
}

constexpr bool vis_vram_range_ok(uint64_t mcAddr, uint64_t size,
                                 uint64_t vramStart, uint64_t vramLimit,
                                 uint64_t bar0Size, uint64_t vramBytes) {
    if (size == 0ull || mcAddr < vramStart) return false;
    const uint64_t off = mcAddr - vramStart;
    uint64_t ceil = bar0Size;
    if (vramLimit != 0ull && vramLimit < ceil) ceil = vramLimit;
    if (vramBytes != 0ull && vramBytes < ceil) ceil = vramBytes;
    if (ceil == 0ull) return false;
    return off <= ceil && size <= ceil - off;
}

constexpr bool cpu_map_vram_ok(uint64_t mcAddr, uint64_t size,
                               uint64_t vramStart, uint64_t vramBase, uint64_t allocOff,
                               uint64_t vramLimit, uint64_t bar0Size, uint64_t bar0Phys,
                               uint64_t vramBytes, uint64_t *outPhys) {
    if (outPhys) *outPhys = 0ull;
    if (size == 0ull || bar0Phys == 0ull || mcAddr < vramStart) return false;
    if (vramBase > ~0ull - allocOff) return false;
    const uint64_t visFloor = vramBase + allocOff;
    const uint64_t off = mcAddr - vramStart;
    if (off < visFloor) return false;
    if (!vis_vram_range_ok(mcAddr, size, vramStart, vramLimit, bar0Size, vramBytes)) return false;
    if (bar0Phys > ~0ull - off || (bar0Phys + off) > ~0ull - size) return false;
    if (outPhys) *outPhys = bar0Phys + off;
    return true;
}

// ---- OpenCore ReBAR BAR0 relocation HUBP console fallback ------------------
constexpr uint32_t kHubpMaxInstances      = 4u;
constexpr uint32_t kSeg2HubpReq0PriAddrLo = 0x060au; // HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS
constexpr uint32_t kSeg2HubpReq0PriAddrHi = 0x060bu; // HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH
constexpr uint32_t kSeg2HubpReqStride     = 0x00dcu; // DCN 4.01 per-HUBP register stride (dwords)

constexpr uint32_t hubp_pri_addr_lo_off(uint32_t hubpIdx) {
    return kSeg2HubpReq0PriAddrLo + hubpIdx * kSeg2HubpReqStride;
}

constexpr uint32_t hubp_pri_addr_hi_off(uint32_t hubpIdx) {
    return kSeg2HubpReq0PriAddrHi + hubpIdx * kSeg2HubpReqStride;
}

struct HubpConsoleFallback {
    bool     found       { false };
    uint32_t hubpIndex   { 0u };
    uint64_t mcAddr      { 0ull };
    uint64_t vramOffset  { 0ull };
    uint64_t consolePhys { 0ull };
};

// When OpenCore ResizeAppleGpuBars relocates PCIe BAR0 after UEFI GOP sets
// PE_state.video.v_baseAddr, PE_Video points at the stale pre-relocation BAR0
// address. Recover the live console offset inside the relocated BAR0 by reading
// MC_VM_FB_LOCATION_BASE and scanning all active DCN 4.01 HUBP instances.
constexpr HubpConsoleFallback rebar_hubp_console_fallback(
    uint64_t bar0Phys, uint64_t bar0Size, uint64_t consoleLen,
    uint32_t fbLocationBaseRaw,
    const uint64_t *hubpMcAddrs, uint32_t hubpCount) {
    HubpConsoleFallback out {};
    if (bar0Phys == 0ull || bar0Size < 4096ull || consoleLen == 0ull ||
        consoleLen > bar0Size || !hubpMcAddrs || hubpCount == 0u) {
        return out;
    }
    if (fbLocationBaseRaw == 0xFFFFFFFFu) return out;
    const uint64_t fbBase = static_cast<uint64_t>(fbLocationBaseRaw & 0xFFFFFFu) << 24;
    const uint32_t limit = (hubpCount <= kHubpMaxInstances) ? hubpCount : kHubpMaxInstances;
    for (uint32_t i = 0u; i < limit; ++i) {
        const uint64_t mc = hubpMcAddrs[i];
        if (mc == 0ull || mc == ~0ull || (mc & 0xFFFFFFFFull) == 0xFFFFFFFFull) continue;
        if ((mc & 255ull) != 0ull) continue;
        if (mc < fbBase) continue;
        const uint64_t off = mc - fbBase;
        if (off > bar0Size || consoleLen > bar0Size - off) continue;
        if (bar0Phys > ~0ull - off || (bar0Phys + off) > ~0ull - consoleLen) continue;
        out.found       = true;
        out.hubpIndex   = i;
        out.mcAddr      = mc;
        out.vramOffset  = off;
        out.consolePhys = bar0Phys + off;
        return out;
    }
    return out;
}

} // namespace rdna4rebar
