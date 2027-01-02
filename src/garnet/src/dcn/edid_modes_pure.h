// edid_modes_pure.h — EDID / CTA-861 / DisplayID timing parser and bounded mode builder.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace rdna4edidmodes {

constexpr size_t BlockSize = 128u;
constexpr size_t MaxBlocks = 8u;
constexpr size_t MaxDisplayIdTimings = 32u;
constexpr size_t MaxModes = 64u;
constexpr uint32_t MaxModeWidth = 8192u;
constexpr uint32_t MaxModeHeight = 8192u;
constexpr uint64_t MaxPixelClockHz = 3000000000ULL;

enum Source : uint32_t {
    SourceEdid = 0u,
    SourceDisplayId = 1u,
    SourceConsoleFallback = 2u,
    SourceCtaVic = 3u,
    SourceStandardTiming = 4u,
    SourceCvtRb2 = 5u,
};

struct DetailedTiming {
    uint64_t pixelClockHz;
    uint32_t width;
    uint32_t height;
    uint32_t hBlank;
    uint32_t hSyncOffset;
    uint32_t hSyncWidth;
    uint32_t vBlank;
    uint32_t vSyncOffset;
    uint32_t vSyncWidth;
    bool hPositive;
    bool vPositive;
    bool interlaced;
    bool preferred;
    uint32_t source;

    uint64_t hTotal() const { return static_cast<uint64_t>(width) + hBlank; }
    uint64_t vTotal() const { return static_cast<uint64_t>(height) + vBlank; }

    uint32_t refreshMilliHz() const {
        const uint64_t denom = hTotal() * vTotal();
        if (!denom || !pixelClockHz) return 0u;
        const uint64_t q = pixelClockHz / denom;
        const uint64_t r = pixelClockHz % denom;
        return static_cast<uint32_t>(q * 1000ULL + ((r * 1000ULL + denom / 2ULL) / denom));
    }

    // 16.16 fixed-point refresh rate without __uint128 division (safe under -mkernel).
    uint32_t refresh1616() const {
        const uint64_t denom = hTotal() * vTotal();
        if (!denom || !pixelClockHz) return 0u;
        const uint64_t q = pixelClockHz / denom;
        const uint64_t r = pixelClockHz % denom;
        return static_cast<uint32_t>((q << 16) + (((r << 16) + denom / 2ULL) / denom));
    }
};

struct Limits {
    uint32_t minRefreshMilliHz;
    uint32_t maxRefreshMilliHz;
    uint32_t minHHz;
    uint32_t maxHHz;
    uint64_t maxPixelClockHz;
    bool valid;
};

struct Mode {
    uint32_t modeId;
    DetailedTiming timing;
};

struct ModeList {
    Mode modes[MaxModes];
    size_t count;
    Limits limits;
};

inline uint16_t readLe16(const uint8_t *p) {
    return static_cast<uint16_t>(static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8));
}

inline uint32_t readLe24(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16);
}

inline bool blockChecksumOk(const uint8_t *block) {
    if (!block) return false;
    uint32_t sum = 0u;
    for (size_t i = 0; i < BlockSize; ++i) sum += block[i];
    return (sum & 0xFFu) == 0u;
}

inline bool baseBlockValid(const uint8_t *base) {
    if (!base) return false;
    static constexpr uint8_t kHeader[8] = {0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u};
    for (size_t i = 0; i < 8u; ++i) {
        if (base[i] != kHeader[i]) return false;
    }
    return blockChecksumOk(base);
}

// EDID 1.4 physical screen dimensions in millimeters: prefer the first DTD's exact
// 12-bit mm size (bytes 12..14) when plausible, falling back to base-block cm (bytes 21..22).
inline bool edidPhysicalSizeMm(const uint8_t *edid, size_t len,
                               uint16_t *outWidthMm, uint16_t *outHeightMm) {
    if (outWidthMm) *outWidthMm = 0u;
    if (outHeightMm) *outHeightMm = 0u;
    if (!edid || len < BlockSize || !baseBlockValid(edid)) return false;

    for (size_t i = 0u; i < 4u; ++i) {
        const uint8_t *d = edid + 54u + i * 18u;
        if (d[0] == 0u && d[1] == 0u) continue;
        const uint32_t wMm = static_cast<uint32_t>(d[12]) | ((static_cast<uint32_t>(d[14] & 0xF0u)) << 4);
        const uint32_t hMm = static_cast<uint32_t>(d[13]) | ((static_cast<uint32_t>(d[14] & 0x0Fu)) << 8);
        if (wMm >= 100u && wMm <= 3000u && hMm >= 60u && hMm <= 2000u) {
            if (outWidthMm) *outWidthMm = static_cast<uint16_t>(wMm);
            if (outHeightMm) *outHeightMm = static_cast<uint16_t>(hMm);
            return true;
        }
    }

    if (edid[21] > 0u && edid[22] > 0u) {
        if (outWidthMm) *outWidthMm = static_cast<uint16_t>(static_cast<uint32_t>(edid[21]) * 10u);
        if (outHeightMm) *outHeightMm = static_cast<uint16_t>(static_cast<uint32_t>(edid[22]) * 10u);
        return true;
    }
    return false;
}

// Extract HDMI Forum EDID Extension Override Data Block (CTA-861-H ext tag 0x78) block count
// from Block 1 when present (first data block of CTA extension 1). Returns 0 if absent.
inline size_t hfEeodbExtCount(const uint8_t *block1) {
    if (!block1 || block1[0] != 0x02u || !blockChecksumOk(block1)) return 0u;
    const size_t dtdStart = block1[2];
    if (dtdStart < 7u || dtdStart > BlockSize - 1u) return 0u;
    const uint8_t hdr = block1[4];
    const uint8_t tag = static_cast<uint8_t>((hdr >> 5) & 0x07u);
    const size_t dbLen = static_cast<size_t>(hdr & 0x1Fu);
    if (tag == 7u && dbLen >= 2u && (4u + 1u + dbLen <= dtdStart) && block1[5] == 0x78u) {
        return static_cast<size_t>(block1[6]);
    }
    return 0u;
}

inline size_t edidExpectedBlockCount(const uint8_t *edid, size_t availableBytes) {
    if (!edid || availableBytes < BlockSize || !baseBlockValid(edid)) return 0u;
    size_t declaredExt = edid[126];
    if (availableBytes >= BlockSize * 2u) {
        const size_t eeodb = hfEeodbExtCount(edid + BlockSize);
        if (eeodb > declaredExt) declaredExt = eeodb;
    }
    if (declaredExt > MaxBlocks - 1u) declaredExt = MaxBlocks - 1u;
    return 1u + declaredExt;
}

enum MultiBlockReadStatus : uint32_t {
    MultiBlockOk = 0u,
    MultiBlockNack = 1u,
    MultiBlockError = 2u,
};

// Generic VESA E-DDC 1.3 + CTA-861-H HF-EEODB multi-block EDID reader (1..8 blocks / up to 1024 B).
// `readBlock(uint32_t blockIdx, uint8_t out128[128])` returns MultiBlockReadStatus:
//   - Block 0 & 1 read at segment 0 (offset 0x00 / 0x80).
//   - Block 1 is inspected for CTA-861-H HF-EEODB (ext tag 0x78) override block count.
//   - Blocks 2..7 read with segment pointer 0x30 (seg = blockIdx >> 1) and offset (blockIdx & 1) * 128.
//   - On segment-pointer NACK, transport error, bad checksum, or segment-wrap (Block 2+ repeating Block 0),
//     fails closed gracefully by retaining all validated preceding blocks (e.g. Blocks 0..1 = 256 B).
template <typename ReadBlockFn>
inline bool readEdidMultiBlock(uint8_t *outBuf, size_t maxBlocks, ReadBlockFn &&readBlock,
                               size_t *outLen, bool *outExtWrapped = nullptr,
                               bool *outSegNack = nullptr) {
    if (outLen) *outLen = 0u;
    if (outExtWrapped) *outExtWrapped = false;
    if (outSegNack) *outSegNack = false;
    if (!outBuf || maxBlocks == 0u) return false;
    if (maxBlocks > MaxBlocks) maxBlocks = MaxBlocks;

    uint8_t blk[BlockSize] {};
    if (readBlock(0u, blk) != MultiBlockOk || !baseBlockValid(blk)) {
        return false;
    }
    for (size_t i = 0u; i < BlockSize; ++i) outBuf[i] = blk[i];

    size_t totalBlocks = 1u;
    size_t declaredExt = outBuf[126];
    if (declaredExt > maxBlocks - 1u) declaredExt = maxBlocks - 1u;

    for (size_t b = 1u; b <= declaredExt; ++b) {
        const MultiBlockReadStatus st = readBlock(static_cast<uint32_t>(b), blk);
        if (st != MultiBlockOk) {
            if (b >= 2u && st == MultiBlockNack && outSegNack) {
                *outSegNack = true;
            }
            break;
        }
        if (!blockChecksumOk(blk)) {
            break;
        }
        // Detect sinks/cables that ignore segment pointer 0x30 and wrap around to Block 0.
        if (b >= 2u && baseBlockValid(blk)) {
            bool sameAsBase = true;
            for (size_t i = 0u; i < BlockSize; ++i) {
                if (blk[i] != outBuf[i]) {
                    sameAsBase = false;
                    break;
                }
            }
            if (sameAsBase) {
                if (outExtWrapped) *outExtWrapped = true;
                break;
            }
        }
        uint8_t *dst = outBuf + b * BlockSize;
        for (size_t i = 0u; i < BlockSize; ++i) dst[i] = blk[i];
        totalBlocks = b + 1u;
        if (b == 1u) {
            const size_t eeodb = hfEeodbExtCount(dst);
            if (eeodb > declaredExt) {
                declaredExt = (eeodb > maxBlocks - 1u) ? (maxBlocks - 1u) : eeodb;
            }
        }
    }

    const size_t usedBytes = totalBlocks * BlockSize;
    const size_t capBytes = maxBlocks * BlockSize;
    for (size_t i = usedBytes; i < capBytes; ++i) outBuf[i] = 0u;
    if (outLen) *outLen = usedBytes;
    return true;
}

inline size_t readExtensions(const uint8_t *edid, size_t bytes, size_t *outBlockIndices = nullptr) {
    if (!edid || bytes < BlockSize || !baseBlockValid(edid)) return 0u;
    if (outBlockIndices) outBlockIndices[0] = 0u;
    size_t validCount = 1u;
    const size_t availableExt = (bytes / BlockSize) - 1u;
    size_t declaredExt = edid[126];
    if (availableExt >= 1u) {
        const size_t eeodb = hfEeodbExtCount(edid + BlockSize);
        if (eeodb > declaredExt) declaredExt = eeodb;
    }
    if (declaredExt > availableExt) declaredExt = availableExt;
    if (declaredExt > MaxBlocks - 1u) declaredExt = MaxBlocks - 1u;
    for (size_t i = 1u; i <= declaredExt; ++i) {
        const uint8_t *ext = edid + i * BlockSize;
        if (!blockChecksumOk(ext)) continue;
        if (outBlockIndices) outBlockIndices[validCount] = i;
        ++validCount;
    }
    return validCount;
}

// EDID 1.4 byte 20 (Video Input Definition): bit 7 = digital, bits [6:4] = color bit depth
// (1->6, 2->8, 3->10, 4->12, 5->14, 6->16; analog / undefined / reserved -> 8 bpc).
// For digital sinks that omit byte 20 depth (EDID 1.3 / many HDMI displays) or advertise higher
// Deep Color in CTA-861 HDMI 1.4 VSDB (OUI 0x000C03 byte 6 DC_30bit/DC_36bit/DC_48bit),
// take the maximum supported RGB deep-color depth.
inline uint8_t edidMaxBpc(const uint8_t *edid, size_t len) {
    if (!edid || len < BlockSize || !baseBlockValid(edid)) return 8u;
    const uint8_t input = edid[20];
    if ((input & 0x80u) == 0u) return 8u;
    uint8_t baseBpc = 8u;
    switch ((input >> 4) & 0x07u) {
        case 1u: baseBpc = 6u; break;
        case 2u: baseBpc = 8u; break;
        case 3u: baseBpc = 10u; break;
        case 4u: baseBpc = 12u; break;
        case 5u: baseBpc = 14u; break;
        case 6u: baseBpc = 16u; break;
        default: baseBpc = 8u; break;
    }
    uint8_t hdmiVsdbBpc = 0u;
    size_t blockIndices[MaxBlocks] {};
    const size_t validBlocks = readExtensions(edid, len, blockIndices);
    for (size_t b = 1u; b < validBlocks; ++b) {
        const uint8_t *ext = edid + blockIndices[b] * BlockSize;
        if (ext[0] != 0x02u) continue;
        const size_t dtdStart = ext[2];
        if (dtdStart <= 4u || dtdStart > BlockSize - 1u) continue;
        size_t pos = 4u;
        while (pos < dtdStart) {
            const uint8_t hdr = ext[pos];
            const uint8_t tag = static_cast<uint8_t>((hdr >> 5) & 0x07u);
            const size_t dbLen = static_cast<size_t>(hdr & 0x1Fu);
            if (pos + 1u + dbLen > dtdStart) break;
            if (tag == 3u && dbLen >= 6u && readLe24(ext + pos + 1u) == 0x000C03u) {
                const uint8_t dcFlags = ext[pos + 6u];
                uint8_t dcBpc = 0u;
                if ((dcFlags & 0x40u) != 0u) dcBpc = 16u;      // DC_48bit
                else if ((dcFlags & 0x20u) != 0u) dcBpc = 12u; // DC_36bit
                else if ((dcFlags & 0x10u) != 0u) dcBpc = 10u; // DC_30bit
                if (dcBpc > hdmiVsdbBpc) hdmiVsdbBpc = dcBpc;
            }
            pos += 1u + dbLen;
        }
    }
    return (hdmiVsdbBpc > baseBpc) ? hdmiVsdbBpc : baseBpc;
}

inline bool parseDtd(const uint8_t *d, bool preferred, DetailedTiming &out) {
    if (!d) return false;
    const uint16_t pclk10k = readLe16(d);
    if (pclk10k == 0u) return false;
    const uint32_t width = static_cast<uint32_t>(d[2]) | ((static_cast<uint32_t>(d[4] & 0xF0u)) << 4);
    const uint32_t hBlank = static_cast<uint32_t>(d[3]) | ((static_cast<uint32_t>(d[4] & 0x0Fu)) << 8);
    const uint32_t height = static_cast<uint32_t>(d[5]) | ((static_cast<uint32_t>(d[7] & 0xF0u)) << 4);
    const uint32_t vBlank = static_cast<uint32_t>(d[6]) | ((static_cast<uint32_t>(d[7] & 0x0Fu)) << 8);
    const uint32_t hSyncOff = static_cast<uint32_t>(d[8]) | ((static_cast<uint32_t>(d[11] & 0xC0u)) << 2);
    const uint32_t hSyncW = static_cast<uint32_t>(d[9]) | ((static_cast<uint32_t>(d[11] & 0x30u)) << 4);
    const uint32_t vSyncOff = static_cast<uint32_t>(d[10] >> 4) | ((static_cast<uint32_t>(d[11] & 0x0Cu)) << 2);
    const uint32_t vSyncW = static_cast<uint32_t>(d[10] & 0x0Fu) | ((static_cast<uint32_t>(d[11] & 0x03u)) << 4);
    if (!width || !height || !hBlank || !vBlank) return false;
    if (hSyncW == 0u || vSyncW == 0u ||
        hSyncOff + hSyncW > hBlank || vSyncOff + vSyncW > vBlank) {
        return false;
    }

    memset(&out, 0, sizeof(out));
    out.pixelClockHz = static_cast<uint64_t>(pclk10k) * 10000ULL;
    out.width = width;
    out.height = height;
    out.hBlank = hBlank;
    out.hSyncOffset = hSyncOff;
    out.hSyncWidth = hSyncW;
    out.vBlank = vBlank;
    out.vSyncOffset = vSyncOff;
    out.vSyncWidth = vSyncW;
    // EDID 1.4 byte 17 bits 4..3 == 0b11 for digital separate sync; bit 2 = VSync+, bit 1 = HSync+.
    const bool digitalSep = (d[17] & 0x18u) == 0x18u;
    out.vPositive = digitalSep ? ((d[17] & 0x04u) != 0u) : true;
    out.hPositive = digitalSep ? ((d[17] & 0x02u) != 0u) : true;
    out.interlaced = (d[17] & 0x80u) != 0u;
    out.preferred = preferred;
    out.source = SourceEdid;
    return true;
}

inline size_t parseBaseBlock(const uint8_t *base, DetailedTiming *out, size_t maxOut, Limits *outLimits = nullptr) {
    if (outLimits) *outLimits = {};
    if (!baseBlockValid(base)) return 0u;
    size_t count = 0u;
    for (size_t i = 0u; i < 4u; ++i) {
        const uint8_t *d = base + 54u + i * 18u;
        if (d[0] == 0u && d[1] == 0u && d[2] == 0u && d[3] == 0xFDu && (d[4] & 0xF0u) == 0u) {
            if (outLimits) {
                uint32_t minV = d[5];
                uint32_t maxV = d[6];
                uint32_t minH = d[7];
                uint32_t maxH = d[8];
                if (d[4] & 0x01u) minV += 255u;
                if (d[4] & 0x02u) maxV += 255u;
                if (d[4] & 0x04u) minH += 255u;
                if (d[4] & 0x08u) maxH += 255u;
                if (minV > 0u && maxV >= minV) {
                    // 0xFD with d[8]==0xFF and no +255 kHz offset bits is an 8-bit saturation
                    // sentinel on high-refresh displays (regardless of d[7] minH); defer H ceiling.
                    const bool maxHSaturated = ((d[4] & 0x0Cu) == 0u) && d[8] == 0xFFu;
                    const bool minHSaturated = maxHSaturated && d[7] == 0xFFu;
                    outLimits->minRefreshMilliHz = minV * 1000u;
                    outLimits->maxRefreshMilliHz = maxV * 1000u;
                    outLimits->minHHz = minHSaturated ? 0u : (minH * 1000u);
                    outLimits->maxHHz = maxHSaturated ? 0u : (maxH * 1000u);
                    outLimits->maxPixelClockHz = static_cast<uint64_t>(d[9]) * 10000000ULL;
                    outLimits->valid = true;
                }
            }
            continue;
        }
        DetailedTiming t{};
        if (out && count < maxOut && parseDtd(d, i == 0u, t)) {
            out[count++] = t;
        }
    }
    return count;
}

namespace detail {

struct CtaVicRow {
    uint8_t vic;
    uint16_t w, h, hb, hso, hsw, vb, vso, vsw;
    uint32_t clkKhz;
};

// Standard progressive CTA-861-H VICs (16:9, 21:9, DCI 4K; positive H/V sync).
static constexpr CtaVicRow kCtaVics[] = {
    {   4u, 1280u,  720u,  370u,  110u, 40u,  30u, 5u, 5u,   74250u }, // 720p60
    {  19u, 1280u,  720u,  700u,  440u, 40u,  30u, 5u, 5u,   74250u }, // 720p50
    {  41u, 1280u,  720u,  700u,  440u, 40u,  30u, 5u, 5u,  148500u }, // 720p100
    {  47u, 1280u,  720u,  370u,  110u, 40u,  30u, 5u, 5u,  148500u }, // 720p120
    {  16u, 1920u, 1080u,  280u,   88u, 44u,  45u, 4u, 5u,  148500u }, // 1080p60
    {  31u, 1920u, 1080u,  720u,  528u, 44u,  45u, 4u, 5u,  148500u }, // 1080p50
    {  32u, 1920u, 1080u,  830u,  638u, 44u,  45u, 4u, 5u,   74250u }, // 1080p24
    {  33u, 1920u, 1080u,  720u,  528u, 44u,  45u, 4u, 5u,   74250u }, // 1080p25
    {  34u, 1920u, 1080u,  280u,   88u, 44u,  45u, 4u, 5u,   74250u }, // 1080p30
    {  63u, 1920u, 1080u,  280u,   88u, 44u,  45u, 4u, 5u,  297000u }, // 1080p120
    {  64u, 1920u, 1080u,  720u,  528u, 44u,  45u, 4u, 5u,  297000u }, // 1080p100
    {  89u, 2560u, 1080u,  740u,  548u, 44u,  45u, 4u, 5u,  185625u }, // 2560x1080p50
    {  90u, 2560u, 1080u,  440u,  248u, 44u,  20u, 4u, 5u,  198000u }, // 2560x1080p60
    {  91u, 2560u, 1080u,  410u,  218u, 44u, 170u, 4u, 5u,  371250u }, // 2560x1080p100
    {  92u, 2560u, 1080u,  740u,  548u, 44u, 170u, 4u, 5u,  495000u }, // 2560x1080p120
    {  93u, 3840u, 2160u, 1660u, 1276u, 88u,  90u, 8u, 10u, 297000u }, // 2160p24
    {  94u, 3840u, 2160u, 1440u, 1056u, 88u,  90u, 8u, 10u, 297000u }, // 2160p25
    {  95u, 3840u, 2160u,  560u,  176u, 88u,  90u, 8u, 10u, 297000u }, // 2160p30
    {  96u, 3840u, 2160u, 1440u, 1056u, 88u,  90u, 8u, 10u, 594000u }, // 2160p50
    {  97u, 3840u, 2160u,  560u,  176u, 88u,  90u, 8u, 10u, 594000u }, // 2160p60
    {  98u, 4096u, 2160u, 1404u, 1020u, 88u,  90u, 8u, 10u, 297000u }, // DCI 4Kp24
    {  99u, 4096u, 2160u, 1184u,  968u, 88u,  90u, 8u, 10u, 297000u }, // DCI 4Kp25
    { 100u, 4096u, 2160u,  304u,   88u, 88u,  90u, 8u, 10u, 297000u }, // DCI 4Kp30
    { 101u, 4096u, 2160u, 1184u,  968u, 88u,  90u, 8u, 10u, 594000u }, // DCI 4Kp50
    { 102u, 4096u, 2160u,  304u,   88u, 88u,  90u, 8u, 10u, 594000u }, // DCI 4Kp60
    { 114u, 3840u, 2160u, 1660u, 1276u, 88u,  90u, 8u, 10u, 594000u }, // 2160p48
    { 117u, 3840u, 2160u, 1440u, 1056u, 88u,  90u, 8u, 10u,1188000u }, // 2160p100
    { 118u, 3840u, 2160u,  560u,  176u, 88u,  90u, 8u, 10u,1188000u }, // 2160p120
    { 125u, 5120u, 2160u, 1480u, 1096u, 88u,  90u, 8u, 10u, 742500u }, // 5120x2160p50
    { 126u, 5120u, 2160u,  380u,  164u, 88u,  90u, 8u, 10u, 742500u }, // 5120x2160p60
    { 127u, 5120u, 2160u, 1480u, 1096u, 88u,  90u, 8u, 10u,1485000u }, // 5120x2160p100
    { 193u, 5120u, 2160u,  380u,  164u, 88u,  90u, 8u, 10u,1485000u }, // 5120x2160p120
    { 194u, 7680u, 4320u, 3320u, 2552u,176u, 180u,16u, 20u,1188000u }, // 4320p24
    { 195u, 7680u, 4320u, 3120u, 2352u,176u,  80u,16u, 20u,1188000u }, // 4320p25
    { 196u, 7680u, 4320u, 1320u,  552u,176u,  80u,16u, 20u,1188000u }, // 4320p30
    { 198u, 7680u, 4320u, 3120u, 2352u,176u,  80u,16u, 20u,2376000u }, // 4320p50
    { 199u, 7680u, 4320u, 1320u,  552u,176u,  80u,16u, 20u,2376000u }, // 4320p60
    { 218u, 4096u, 2160u, 1184u,  800u, 88u,  90u, 8u, 10u,1188000u }, // DCI 4Kp100
    { 219u, 4096u, 2160u,  304u,   88u, 88u,  90u, 8u, 10u,1188000u }, // DCI 4Kp120
};

} // namespace detail

inline bool ctaVicTiming(uint8_t vic, DetailedTiming &out) {
    for (size_t i = 0u; i < sizeof(detail::kCtaVics) / sizeof(detail::kCtaVics[0]); ++i) {
        const detail::CtaVicRow &r = detail::kCtaVics[i];
        if (r.vic != vic) continue;
        memset(&out, 0, sizeof(out));
        out.pixelClockHz = static_cast<uint64_t>(r.clkKhz) * 1000ULL;
        out.width = r.w;
        out.height = r.h;
        out.hBlank = r.hb;
        out.hSyncOffset = r.hso;
        out.hSyncWidth = r.hsw;
        out.vBlank = r.vb;
        out.vSyncOffset = r.vso;
        out.vSyncWidth = r.vsw;
        out.hPositive = true;
        out.vPositive = true;
        out.interlaced = false;
        out.preferred = false;
        out.source = SourceCtaVic;
        return true;
    }
    return false;
}

// Match a progressive DetailedTiming to a known CTA-861 VIC (returns 0 if no match).
// Tolerates 1000/1001 NTSC fractional clocks (e.g. 59.94 Hz vs 60.00 Hz) while requiring
// exact active + blanking geometry so distinct VICs (e.g. 96 vs 97) never collide.
inline uint8_t matchCtaVic(const DetailedTiming &t) {
    if (t.interlaced || t.pixelClockHz == 0ULL) return 0u;
    const uint32_t rMilli = t.refreshMilliHz();
    if (rMilli == 0u) return 0u;
    for (size_t i = 0u; i < sizeof(detail::kCtaVics) / sizeof(detail::kCtaVics[0]); ++i) {
        const detail::CtaVicRow &r = detail::kCtaVics[i];
        if (t.width != r.w || t.height != r.h || t.hBlank != r.hb || t.vBlank != r.vb) {
            continue;
        }
        const uint64_t denom =
            (static_cast<uint64_t>(r.w) + r.hb) * (static_cast<uint64_t>(r.h) + r.vb);
        if (denom == 0ULL) continue;
        const uint64_t clkHz = static_cast<uint64_t>(r.clkKhz) * 1000ULL;
        const uint32_t rowMilli = static_cast<uint32_t>((clkHz * 1000ULL + denom / 2ULL) / denom);
        const uint32_t diff = (rMilli >= rowMilli) ? (rMilli - rowMilli) : (rowMilli - rMilli);
        if (diff <= 1500u) {
            return r.vic;
        }
    }
    return 0u;
}

struct CtaColorCaps {
    bool bt2020rgb;   // CTA-861 Colorimetry DB (ext 0x05) byte 2 bit 7 (BT.2020 RGB)
    uint8_t eotfMask; // CTA-861 HDR Static Metadata DB (ext 0x06) byte 2[5:0] (bit 2 = ST.2084 PQ)
    uint8_t smdMask;  // CTA-861 HDR Static Metadata DB (ext 0x06) byte 3 (bit 0 = Type 1)
    uint8_t maxLum;   // Desired Content Max Luminance code (0 if omitted)
    uint8_t maxFall;  // Desired Content Max Frame-Average Luminance code (0 if omitted)
    uint8_t minLum;   // Desired Content Min Luminance code (0 if omitted)
};

// Parse CTA-861 extended data blocks 0x05 (Colorimetry) and 0x06 (HDR Static Metadata)
// across all valid CTA extension blocks in an EDID blob.
inline void parseCtaColorCaps(const uint8_t *edid, size_t len, CtaColorCaps *out) {
    if (!out) return;
    *out = CtaColorCaps{};
    if (!edid || len < BlockSize * 2u || !baseBlockValid(edid)) return;
    size_t blockIndices[MaxBlocks]{};
    const size_t validBlocks = readExtensions(edid, len, blockIndices);
    for (size_t b = 1u; b < validBlocks; ++b) {
        const uint8_t *ext = edid + blockIndices[b] * BlockSize;
        if (ext[0] != 0x02u) continue;
        const size_t dtdStart = ext[2];
        if (dtdStart <= 4u || dtdStart > BlockSize - 1u) continue;
        size_t pos = 4u;
        while (pos < dtdStart) {
            const uint8_t hdr = ext[pos];
            const uint8_t tag = (hdr >> 5) & 0x07u;
            const size_t dbLen = hdr & 0x1Fu;
            if (pos + 1u + dbLen > dtdStart) break;
            if (tag == 7u && dbLen >= 1u) {
                const uint8_t extTag = ext[pos + 1u];
                if (extTag == 0x05u && dbLen >= 3u) {
                    if ((ext[pos + 2u] & 0x80u) != 0u) out->bt2020rgb = true;
                } else if (extTag == 0x06u && dbLen >= 3u) {
                    out->eotfMask |= static_cast<uint8_t>(ext[pos + 2u] & 0x3Fu);
                    out->smdMask |= ext[pos + 3u];
                    if (dbLen >= 4u) out->maxLum = ext[pos + 4u];
                    if (dbLen >= 5u) out->maxFall = ext[pos + 5u];
                    if (dbLen >= 6u) out->minLum = ext[pos + 6u];
                }
            }
            pos += 1u + dbLen;
        }
    }
}

template <typename Fn>
inline void forEachCtaVic(const uint8_t *ext, Fn &&fn) {
    if (!ext || ext[0] != 0x02u || !blockChecksumOk(ext)) return;
    const size_t dtdStart = ext[2];
    if (dtdStart <= 4u || dtdStart > BlockSize - 1u) return;
    size_t pos = 4u;
    while (pos < dtdStart) {
        const uint8_t hdr = ext[pos];
        const uint8_t tag = (hdr >> 5) & 0x07u;
        const size_t len = hdr & 0x1Fu;
        if (pos + 1u + len > dtdStart) break;
        if (tag == 2u) { // CTA-861 Video Data Block
            for (size_t i = 0u; i < len; ++i) {
                const uint8_t svd = ext[pos + 1u + i];
                // Short Video Descriptor: 1..64 use bit 7 as native flag; 65..127 and 129..192 use full byte.
                const uint8_t vic = (svd >= 129u && svd <= 192u) ? (svd & 0x7Fu) : svd;
                DetailedTiming t{};
                if (ctaVicTiming(vic, t)) {
                    if (!fn(t)) return;
                }
            }
        }
        pos += 1u + len;
    }
}

// Iterate CTA-861 YCbCr 4:2:0 Video Data Block (extended tag 0x0E) VICs.
template <typename Fn>
inline void forEachCtaY420Vic(const uint8_t *ext, Fn &&fn) {
    if (!ext || ext[0] != 0x02u || !blockChecksumOk(ext)) return;
    const size_t dtdStart = ext[2];
    if (dtdStart <= 4u || dtdStart > BlockSize - 1u) return;
    size_t pos = 4u;
    while (pos < dtdStart) {
        const uint8_t hdr = ext[pos];
        const uint8_t tag = (hdr >> 5) & 0x07u;
        const size_t len = hdr & 0x1Fu;
        if (pos + 1u + len > dtdStart) break;
        if (tag == 7u && len >= 2u && ext[pos + 1u] == 0x0Eu) { // Y420VDB
            for (size_t i = 1u; i < len; ++i) {
                const uint8_t svd = ext[pos + 1u + i];
                const uint8_t vic = (svd >= 129u && svd <= 192u) ? (svd & 0x7Fu) : svd;
                DetailedTiming t{};
                if (ctaVicTiming(vic, t)) {
                    if (!fn(t)) return;
                }
            }
        }
        pos += 1u + len;
    }
}

inline size_t parseCtaVics(const uint8_t *ext, DetailedTiming *out, size_t maxOut) {
    if (!out || maxOut == 0u) return 0u;
    size_t count = 0u;
    forEachCtaVic(ext, [&](const DetailedTiming &t) -> bool {
        if (count >= maxOut) return false;
        out[count++] = t;
        return count < maxOut;
    });
    return count;
}

inline DetailedTiming makeCvtRbTiming(uint32_t width, uint32_t height, uint32_t refreshHz,
                                      bool rb1, uint32_t extraHBlankPx = 0u, uint32_t extraVbiUs = 0u,
                                      uint32_t maxHHz = 0u, uint64_t maxClockHz = 0ULL) {
    DetailedTiming t{};
    if (!width || !height || !refreshHz) return t;
    // VESA CVT-RB1 (HBlank=160, HFront=48, HSync=32) vs CVT-RB2/RB3 (HBlank=80+extra, HFront=8, HSync=32).
    const uint32_t hBlank = (rb1 ? 160u : 80u) + extraHBlankPx;
    const uint32_t hSyncOff = rb1 ? 48u : 8u;
    const uint32_t hSyncW = 32u;
    const uint32_t hTotal = width + hBlank;
    // RB1 fixes the front porch and codes the aspect ratio in the sync width. RB2 fixes the sync
    // width and back porch, and the front porch takes the rest of the blanking.
    constexpr uint32_t kRb2VBackPorch = 6u;
    uint32_t vFront = rb1 ? 3u : 1u;
    uint32_t vSync = 10u; // RB1, no listed aspect ratio
    if (!rb1) vSync = 8u;
    else if (width * 3u == height * 4u) vSync = 4u;  // 4:3
    else if (width * 9u == height * 16u) vSync = 5u; // 16:9
    else if (width * 10u == height * 16u) vSync = 6u;// 16:10
    else if (width * 4u == height * 5u || width * 9u == height * 15u) vSync = 7u; // 5:4 / 15:9
    const uint64_t r = refreshHz;
    const uint64_t vbiUs = 460ULL + static_cast<uint64_t>(extraVbiUs);
    const uint64_t frameNs = 1000000000ULL;
    const uint64_t denom = (frameNs > vbiUs * 1000ULL * r) ? (frameNs - vbiUs * 1000ULL * r) : 1ULL;
    uint32_t vBlank = static_cast<uint32_t>(
        (vbiUs * 1000ULL * static_cast<uint64_t>(height) * r + denom - 1ULL) / denom);
    if (vBlank < vFront + vSync + 6u) vBlank = vFront + vSync + 6u;

    uint64_t vTotalLimit = 0ULL;
    if (maxHHz > 0u) {
        const uint64_t hLim = static_cast<uint64_t>(maxHHz) / r;
        if (hLim > height) vTotalLimit = hLim;
    }
    if (maxClockHz > 0ULL) {
        const uint64_t cLim = maxClockHz / (static_cast<uint64_t>(hTotal) * r);
        if (cLim > height && (vTotalLimit == 0ULL || cLim < vTotalLimit)) {
            vTotalLimit = cLim;
        }
    }
    if (vTotalLimit > 0ULL && static_cast<uint64_t>(height) + vBlank > vTotalLimit) {
        const uint64_t compactVb = vTotalLimit - height;
        if (compactVb >= 32ULL) {
            vBlank = static_cast<uint32_t>(compactVb);
        }
    }
    if (!rb1) vFront = vBlank - vSync - kRb2VBackPorch;
    const uint64_t vTotal = static_cast<uint64_t>(height) + vBlank;
    t.width = width;
    t.height = height;
    t.hBlank = hBlank;
    t.hSyncOffset = hSyncOff;
    t.hSyncWidth = hSyncW;
    t.vBlank = vBlank;
    t.vSyncOffset = vFront;
    t.vSyncWidth = vSync;
    t.pixelClockHz = static_cast<uint64_t>(hTotal) * vTotal * r;
    t.hPositive = true;
    t.vPositive = false;
    t.interlaced = false;
    t.preferred = false;
    t.source = SourceCvtRb2;
    return t;
}

inline DetailedTiming makeCvtRb2Timing(uint32_t width, uint32_t height, uint32_t refreshHz,
                                       uint32_t maxHHz = 0u, uint64_t maxClockHz = 0ULL) {
    return makeCvtRbTiming(width, height, refreshHz, /*rb1=*/false, 0u, 0u, maxHHz, maxClockHz);
}

inline bool dmtTiming(uint16_t dmtId, DetailedTiming &out) {
    struct DmtRow {
        uint16_t id;
        uint16_t w, h, hb, hso, hsw, vb, vso, vsw;
        uint32_t clkKhz;
        uint8_t pol; // bit0=hPos, bit1=vPos
    };
    static constexpr DmtRow kDmts[] = {
        { 0x04u,  640u,  480u, 160u,  16u,  96u,  45u, 10u, 2u,  25175u, 0u }, // 640x480@60
        { 0x09u,  800u,  600u, 256u,  40u, 128u,  28u,  1u, 4u,  40000u, 3u }, // 800x600@60
        { 0x10u, 1024u,  768u, 320u,  24u, 136u,  38u,  3u, 6u,  65000u, 0u }, // 1024x768@60
        { 0x23u, 1280u, 1024u, 408u,  48u, 112u,  42u,  1u, 3u, 108000u, 3u }, // 1280x1024@60
        { 0x39u, 1680u, 1050u, 160u,  48u,  32u,  30u,  3u, 6u, 119000u, 1u }, // 1680x1050@60 RB
        { 0x3au, 1680u, 1050u, 560u, 104u, 176u,  39u,  3u, 6u, 146250u, 2u }, // 1680x1050@60
        { 0x44u, 1920u, 1200u, 160u,  48u,  32u,  35u,  3u, 6u, 154000u, 1u }, // 1920x1200@60 RB
        { 0x45u, 1920u, 1200u, 672u, 136u, 200u,  45u,  3u, 6u, 193250u, 2u }, // 1920x1200@60
        { 0x52u, 1920u, 1080u, 280u,  88u,  44u,  45u,  4u, 5u, 148500u, 3u }, // 1920x1080@60
        { 0x53u, 1600u,  900u, 200u,  24u,  80u, 100u,  1u, 3u, 108000u, 3u }, // 1600x900@60
        { 0x55u, 1280u,  720u, 370u, 110u,  40u,  30u,  5u, 5u,  74250u, 3u }, // 1280x720@60
        { 0x56u, 1366u,  768u, 134u,  14u,  56u,  32u,  1u, 3u,  72000u, 3u }, // 1366x768@60
        { 0x4cu, 2560u, 1600u, 160u,  48u,  32u,  46u,  3u, 6u, 268500u, 1u }, // 2560x1600@60 RB
        { 0x4du, 2560u, 1600u, 944u, 192u, 280u,  58u,  3u, 6u, 348500u, 2u }, // 2560x1600@60
        { 0x57u, 4096u, 2160u,  80u,   8u,  32u,  62u, 48u, 8u, 556744u, 1u }, // 4096x2160@60 RB2
        { 0x58u, 4096u, 2160u,  80u,   8u,  32u,  62u, 48u, 8u, 556188u, 1u }, // 4096x2160@59.94 RB2
    };
    for (size_t i = 0u; i < sizeof(kDmts) / sizeof(kDmts[0]); ++i) {
        if (kDmts[i].id != dmtId) continue;
        memset(&out, 0, sizeof(out));
        out.pixelClockHz = static_cast<uint64_t>(kDmts[i].clkKhz) * 1000ULL;
        out.width = kDmts[i].w;
        out.height = kDmts[i].h;
        out.hBlank = kDmts[i].hb;
        out.hSyncOffset = kDmts[i].hso;
        out.hSyncWidth = kDmts[i].hsw;
        out.vBlank = kDmts[i].vb;
        out.vSyncOffset = kDmts[i].vso;
        out.vSyncWidth = kDmts[i].vsw;
        out.hPositive = (kDmts[i].pol & 1u) != 0u;
        out.vPositive = (kDmts[i].pol & 2u) != 0u;
        out.interlaced = false;
        out.preferred = false;
        out.source = SourceDisplayId;
        return true;
    }
    return false;
}

inline size_t parseCtaBlock(const uint8_t *ext, DetailedTiming *out, size_t maxOut) {
    if (!ext || !out || maxOut == 0u || ext[0] != 0x02u || !blockChecksumOk(ext)) return 0u;
    const size_t dtdStart = ext[2];
    if (dtdStart < 4u || dtdStart >= BlockSize - 1u) return 0u;
    size_t count = 0u;
    for (size_t pos = dtdStart; pos + 18u <= BlockSize - 1u && count < maxOut; pos += 18u) {
        if (ext[pos] == 0u && ext[pos + 1u] == 0u) break;
        DetailedTiming t{};
        if (parseDtd(ext + pos, false, t)) {
            out[count++] = t;
        }
    }
    return count;
}

template <typename Fn>
inline size_t forEachDisplayIdTiming(const uint8_t *ext, Fn &&fn,
                                     size_t maxOut = MaxDisplayIdTimings) {
    if (!ext || maxOut == 0u || ext[0] != 0x70u || !blockChecksumOk(ext)) return 0u;
    const uint8_t version = ext[1];
    const bool isV2 = (version >= 0x20u);
    if (!isV2 && (version < 0x10u || version > 0x13u)) return 0u;
    const size_t payloadBytes = ext[2];
    const size_t end = 5u + payloadBytes;
    if (end >= BlockSize - 1u) return 0u;

    uint32_t innerSum = 0u;
    for (size_t i = 1u; i <= end; ++i) innerSum += ext[i];
    if ((innerSum & 0xFFu) != 0u) return 0u;

    const size_t cap = (maxOut < MaxDisplayIdTimings) ? maxOut : MaxDisplayIdTimings;
    size_t count = 0u;
    bool keepGoing = true;
    size_t pos = 5u;

    auto emitTiming = [&](const DetailedTiming &t) {
        if (keepGoing && count < cap && t.pixelClockHz > 0ULL && t.width > 0u && t.height > 0u &&
            t.hBlank > 0u && t.vBlank > 0u && t.hSyncWidth > 0u && t.vSyncWidth > 0u &&
            t.hSyncOffset + t.hSyncWidth <= t.hBlank && t.vSyncOffset + t.vSyncWidth <= t.vBlank) {
            ++count;
            if (!fn(t)) keepGoing = false;
        }
    };

    while (pos < end && count < cap && keepGoing) {
        if (end - pos < 3u) break;
        const uint8_t tag = ext[pos];
        const uint8_t rev = ext[pos + 1u];
        const size_t bytes = ext[pos + 2u];
        if (tag == 0u && bytes == 0u) break; // DisplayID zero-padding to end of section
        if (bytes > end - pos - 3u) break;
        const size_t body = pos + 3u;

        // Type I (v1.x tag 0x03) and Type VII (v2.x tag 0x22): 20-byte detailed timings.
        if ((!isV2 && tag == 0x03u) || (isV2 && tag == 0x22u)) {
            if (bytes >= 20u && (bytes % 20u) == 0u) {
                const uint64_t clockMultHz = isV2 ? 1000ULL : 10000ULL;
                for (size_t off = 0u; off < bytes && count < cap; off += 20u) {
                    const uint8_t *e = ext + body + off;
                    const uint8_t options = e[3];
                    // Reject interlaced (bit 4), stereo-only (bits[6:5]==01), or reserved (11);
                    // keep mono (00) and mono+stereo (10) progressive timings.
                    const uint8_t stereo = static_cast<uint8_t>(options & 0x60u);
                    if ((options & 0x10u) != 0u || stereo == 0x20u || stereo == 0x60u) continue;
                    const uint64_t pclkUnits = static_cast<uint64_t>(readLe24(e)) + 1ULL;
                    const uint32_t width = static_cast<uint32_t>(readLe16(e + 4)) + 1u;
                    const uint32_t hBlank = static_cast<uint32_t>(readLe16(e + 6)) + 1u;
                    const uint16_t hOffPol = readLe16(e + 8);
                    const uint32_t hSyncOff = static_cast<uint32_t>(hOffPol & 0x7FFFu) + 1u;
                    const uint32_t hSyncW = static_cast<uint32_t>(readLe16(e + 10)) + 1u;
                    const uint32_t height = static_cast<uint32_t>(readLe16(e + 12)) + 1u;
                    const uint32_t vBlank = static_cast<uint32_t>(readLe16(e + 14)) + 1u;
                    const uint16_t vOffPol = readLe16(e + 16);
                    const uint32_t vSyncOff = static_cast<uint32_t>(vOffPol & 0x7FFFu) + 1u;
                    const uint32_t vSyncW = static_cast<uint32_t>(readLe16(e + 18)) + 1u;
                    if (width > 0xFFFFu || hBlank > 0xFFFFu || hSyncOff > 0xFFFFu || hSyncW > 0xFFFFu ||
                        height > 0xFFFFu || vBlank > 0xFFFFu || vSyncOff > 0xFFFFu || vSyncW > 0xFFFFu ||
                        width + hBlank > 0xFFFFu || height + vBlank > 0xFFFFu) {
                        continue;
                    }
                    DetailedTiming t{};
                    t.pixelClockHz = pclkUnits * clockMultHz;
                    t.width = width;
                    t.height = height;
                    t.hBlank = hBlank;
                    t.hSyncOffset = hSyncOff;
                    t.hSyncWidth = hSyncW;
                    t.vBlank = vBlank;
                    t.vSyncOffset = vSyncOff;
                    t.vSyncWidth = vSyncW;
                    t.hPositive = (hOffPol & 0x8000u) != 0u;
                    t.vPositive = (vOffPol & 0x8000u) != 0u;
                    t.interlaced = false;
                    t.preferred = (options & 0x80u) != 0u;
                    t.source = SourceDisplayId;
                    emitTiming(t);
                }
            }
        } else if (isV2 && (tag == 0x24u || tag == 0x2Au)) {
            // DisplayID 2.0 Type IX (0x24, 6 B/entry) & Type X (0x2A, 6 + rev bits 6:4, at most 8)
            // formula timings.
            const size_t entrySize = (tag == 0x2Au) ? (6u + static_cast<size_t>((rev >> 4) & 0x07u)) : 6u;
            if (entrySize <= 8u && bytes >= entrySize && (bytes % entrySize) == 0u) {
                for (size_t off = 0u; off < bytes && count < cap; off += entrySize) {
                    const uint8_t *e = ext + body + off;
                    const uint8_t opt = e[0];
                    const uint8_t stereo = static_cast<uint8_t>(opt & 0x60u);
                    if (stereo == 0x20u || stereo == 0x60u) continue;
                    const uint8_t formula = static_cast<uint8_t>(opt & 0x07u);
                    const bool rb3 = tag == 0x2Au && formula == 3u;
                    // With CVT-RB3, bit 4 selects a 160 px base blank instead of 1000/1001.
                    const bool fractional = !rb3 && (opt & 0x10u) != 0u;
                    const uint32_t width = static_cast<uint32_t>(readLe16(e + 1)) + 1u;
                    const uint32_t height = static_cast<uint32_t>(readLe16(e + 3)) + 1u;
                    uint32_t refreshHz = static_cast<uint32_t>(e[5]) + 1u;
                    if (entrySize >= 7u) refreshHz += static_cast<uint32_t>(e[6] & 0x03u) << 8;
                    if (width < 320u || width > MaxModeWidth || height < 200u || height > MaxModeHeight) continue;
                    // The 300 us minimum-vblank variant is not synthesized.
                    if (rb3 && entrySize >= 8u && (e[7] & 0x01u) != 0u) continue;
                    uint32_t extraHBlankPx = 0u;
                    uint32_t extraVbiUs = 0u;
                    if (rb3 && entrySize >= 7u) {
                        const uint32_t delta = (e[6] >> 2) & 0x07u;
                        if ((opt & 0x10u) == 0u) extraHBlankPx = delta * 8u;
                        else extraHBlankPx = 80u + ((delta <= 5u) ? delta * 8u : 0u) -
                                             ((delta > 5u) ? (delta - 5u) * 8u : 0u);
                        extraVbiUs = static_cast<uint32_t>((e[6] >> 5) & 0x07u) * 35u;
                    } else if (rb3 && (opt & 0x10u) != 0u) {
                        extraHBlankPx = 80u;
                    }
                    DetailedTiming t = makeCvtRbTiming(width, height, refreshHz,
                                                       /*rb1=*/(formula == 1u),
                                                       extraHBlankPx, extraVbiUs);
                    if (fractional && t.pixelClockHz > 0ULL) {
                        t.pixelClockHz = (t.pixelClockHz * 1000ULL + 500ULL) / 1001ULL;
                    }
                    t.source = SourceDisplayId;
                    emitTiming(t);
                }
            }
        } else if (isV2 && tag == 0x23u) {
            // DisplayID 2.0 Type VIII (0x23): Enumerated timing codes (DMT / CTA VIC).
            const uint8_t codeType = static_cast<uint8_t>((rev >> 6) & 0x03u);
            const size_t entrySize = ((rev & 0x07u) >= 1u) ? 2u : 1u;
            if (bytes >= entrySize && (bytes % entrySize) == 0u) {
                for (size_t off = 0u; off < bytes && count < cap; off += entrySize) {
                    const uint16_t code = (entrySize == 2u) ? readLe16(ext + body + off)
                                                            : static_cast<uint16_t>(ext[body + off]);
                    DetailedTiming t{};
                    bool ok = false;
                    if (codeType == 1u && code <= 0xFFu) {
                        ok = ctaVicTiming(static_cast<uint8_t>(code), t);
                    } else if (codeType == 0u) {
                        ok = dmtTiming(code, t);
                    }
                    if (ok) {
                        t.source = SourceDisplayId;
                        emitTiming(t);
                    }
                }
            }
        } else if (!isV2 && tag == 0x04u) {
            // DisplayID 1.x Type II (0x04): 11-byte detailed timing descriptor.
            if (bytes >= 11u && (bytes % 11u) == 0u) {
                for (size_t off = 0u; off < bytes && count < cap; off += 11u) {
                    const uint8_t *e = ext + body + off;
                    const uint8_t opt = e[3];
                    const uint8_t stereo = static_cast<uint8_t>(opt & 0x60u);
                    if ((opt & 0x10u) != 0u || stereo == 0x20u || stereo == 0x60u) continue;
                    const uint16_t hWord = readLe16(e + 4);
                    DetailedTiming t{};
                    t.pixelClockHz = (static_cast<uint64_t>(readLe24(e)) + 1ULL) * 10000ULL;
                    t.width = ((static_cast<uint32_t>(hWord & 0x1FFu)) + 1u) * 8u;
                    t.hBlank = ((static_cast<uint32_t>((hWord >> 9) & 0x7Fu)) + 1u) * 8u;
                    t.hSyncOffset = (static_cast<uint32_t>((e[6] >> 4) & 0x0Fu) + 1u) * 8u;
                    t.hSyncWidth = (static_cast<uint32_t>(e[6] & 0x0Fu) + 1u) * 8u;
                    t.height = static_cast<uint32_t>(readLe16(e + 7) & 0x0FFFu) + 1u;
                    t.vBlank = static_cast<uint32_t>(e[9]) + 1u;
                    t.vSyncOffset = static_cast<uint32_t>((e[10] >> 4) & 0x0Fu) + 1u;
                    t.vSyncWidth = static_cast<uint32_t>(e[10] & 0x0Fu) + 1u;
                    t.hPositive = (opt & 0x08u) != 0u;
                    t.vPositive = (opt & 0x04u) != 0u;
                    t.interlaced = false;
                    t.preferred = (opt & 0x80u) != 0u;
                    t.source = SourceDisplayId;
                    emitTiming(t);
                }
            }
        } else if (!isV2 && tag == 0x05u) {
            // DisplayID 1.x Type III (0x05): 3-byte short CVT timing descriptor.
            if (bytes >= 3u && (bytes % 3u) == 0u) {
                static constexpr uint32_t kNum[8] = { 1u, 4u, 3u, 9u, 9u, 10u, 27u, 135u };
                static constexpr uint32_t kDen[8] = { 1u, 5u, 4u, 15u, 16u, 16u, 64u, 256u };
                for (size_t off = 0u; off < bytes && count < cap; off += 3u) {
                    const uint8_t *e = ext + body + off;
                    if ((e[2] & 0x80u) != 0u) continue; // interlaced
                    const uint8_t aspect = static_cast<uint8_t>(e[0] & 0x0Fu);
                    if (aspect >= 8u) continue;
                    const uint8_t formula = static_cast<uint8_t>((e[0] >> 4) & 0x07u);
                    const uint32_t width = (static_cast<uint32_t>(e[1]) + 1u) * 8u;
                    const uint32_t height = ((width * kNum[aspect]) / kDen[aspect]) & ~1u;
                    const uint32_t refreshHz = static_cast<uint32_t>(e[2] & 0x7Fu) + 1u;
                    if (width < 320u || height < 200u) continue;
                    DetailedTiming t = makeCvtRbTiming(width, height, refreshHz, /*rb1=*/(formula == 1u));
                    t.preferred = (e[0] & 0x80u) != 0u;
                    t.source = SourceDisplayId;
                    emitTiming(t);
                }
            }
        } else if (!isV2 && tag == 0x11u) {
            // DisplayID 1.x Type V (0x11): 7-byte short CVT-RB2 timing descriptor.
            if (bytes >= 7u && (bytes % 7u) == 0u) {
                for (size_t off = 0u; off < bytes && count < cap; off += 7u) {
                    const uint8_t *e = ext + body + off;
                    const uint8_t opt = e[0];
                    const uint8_t stereo = static_cast<uint8_t>(opt & 0x60u);
                    if (stereo == 0x20u || stereo == 0x60u) continue;
                    const bool fractional = (opt & 0x10u) != 0u;
                    // e[1] is reserved.
                    const uint32_t width = static_cast<uint32_t>(readLe16(e + 2)) + 1u;
                    const uint32_t height = static_cast<uint32_t>(readLe16(e + 4)) + 1u;
                    const uint32_t refreshHz = static_cast<uint32_t>(e[6]) + 1u;
                    if (width < 320u || width > MaxModeWidth || height < 200u || height > MaxModeHeight) continue;
                    DetailedTiming t = makeCvtRbTiming(width, height, refreshHz, /*rb1=*/false);
                    if (fractional && t.pixelClockHz > 0ULL) {
                        t.pixelClockHz = (t.pixelClockHz * 1000ULL + 500ULL) / 1001ULL;
                    }
                    t.preferred = (opt & 0x80u) != 0u;
                    t.source = SourceDisplayId;
                    emitTiming(t);
                }
            }
        } else if (!isV2 && tag == 0x13u) {
            // DisplayID 1.x Type VI (0x13): 14-byte detailed timing (1 kHz pixel clock), 17 bytes
            // when bit 6 of the third byte announces an image size.
            size_t off = 0u;
            while (off + 14u <= bytes && count < cap) {
                const uint8_t *e = ext + body + off;
                const size_t step = (e[2] & 0x40u) != 0u ? 17u : 14u;
                if (off + step > bytes) break;
                const uint8_t stereo = static_cast<uint8_t>(e[13] & 0x60u);
                if ((e[13] & 0x80u) == 0u && stereo != 0x20u && stereo != 0x60u) { // progressive 2D
                    DetailedTiming t{};
                    t.pixelClockHz = (static_cast<uint64_t>(readLe24(e) & 0x3FFFFFu) + 1ULL) * 1000ULL;
                    t.width = static_cast<uint32_t>(readLe16(e + 3) & 0x3FFFu) + 1u;
                    t.height = static_cast<uint32_t>(readLe16(e + 5) & 0x3FFFu) + 1u;
                    t.hBlank = (static_cast<uint32_t>(e[7]) | (static_cast<uint32_t>(e[9] & 0x0Fu) << 8)) + 1u;
                    t.hSyncOffset = (static_cast<uint32_t>(e[8]) | (static_cast<uint32_t>(e[9] & 0xF0u) << 4)) + 1u;
                    t.hSyncWidth = static_cast<uint32_t>(e[10]) + 1u;
                    t.vBlank = static_cast<uint32_t>(e[11]) + 1u;
                    t.vSyncOffset = static_cast<uint32_t>(e[12]) + 1u;
                    t.vSyncWidth = static_cast<uint32_t>(e[13] & 0x0Fu) + 1u;
                    t.hPositive = (e[4] & 0x80u) != 0u;
                    t.vPositive = (e[6] & 0x80u) != 0u;
                    t.interlaced = false;
                    t.preferred = (e[2] & 0x80u) != 0u;
                    t.source = SourceDisplayId;
                    emitTiming(t);
                }
                off += step;
            }
        }
        pos = body + bytes;
    }
    return count;
}

// CoreDisplay reads DisplayID type I (tag 0x03) detailed timings only and skips type VII (tag 0x22).
// A mode that macOS does not install from the EDID never gets a variable refresh rate variant.
// The two descriptors differ in the pixel clock unit (10 kHz and 1 kHz), so rewrite the type VII
// data blocks in place, label the section 1.3, keep all other data blocks, and fix both checksums.
// Returns false and leaves the block alone when there is nothing to rewrite.
inline bool rewriteDisplayId2TimingsForCoreDisplay(uint8_t *ext) {
    if (!ext || ext[0] != 0x70u || (ext[1] >> 4) != 2u || !blockChecksumOk(ext)) return false;
    const size_t end = 5u + static_cast<size_t>(ext[2]);
    if (end >= BlockSize - 1u) return false;
    uint32_t sum = 0u;
    for (size_t i = 1u; i <= end; ++i) sum += ext[i];
    if ((sum & 0xFFu) != 0u) return false;

    bool changed = false;
    for (size_t pos = 5u; end - pos >= 3u;) {
        const uint8_t tag = ext[pos];
        const size_t bytes = ext[pos + 2u];
        if ((tag == 0u && bytes == 0u) || bytes > end - pos - 3u) break;
        // Revision bits 6:4 announce longer descriptors, which type I does not have.
        const uint8_t rev = ext[pos + 1u];
        if (tag == 0x22u && (rev & 0x70u) == 0u && bytes >= 20u && (bytes % 20u) == 0u) {
            // Type VII rev 2+ uses byte 3 bit 7 for YCbCr 4:2:0, whereas Type I uses it for Preferred.
            const bool clear420Bit = (rev & 0x07u) >= 2u;
            for (size_t off = 0u; off < bytes; off += 20u) {
                uint8_t *e = ext + pos + 3u + off;
                const uint32_t units = (readLe24(e) + 1u + 5u) / 10u;
                const uint32_t stored = (units != 0u) ? units - 1u : 0u;
                e[0] = static_cast<uint8_t>(stored);
                e[1] = static_cast<uint8_t>(stored >> 8);
                e[2] = static_cast<uint8_t>(stored >> 16);
                if (clear420Bit) e[3] &= static_cast<uint8_t>(~0x80u);
            }
            ext[pos] = 0x03u;
            ext[pos + 1u] = 0x01u;
            changed = true;
        }
        pos += 3u + bytes;
    }
    if (!changed) return false;

    ext[1] = 0x13u;
    ext[3] = 0u; // 1.x product type: extension section
    sum = 0u;
    for (size_t i = 1u; i < end; ++i) sum += ext[i];
    ext[end] = static_cast<uint8_t>(0u - sum);
    sum = 0u;
    for (size_t i = 0u; i < BlockSize - 1u; ++i) sum += ext[i];
    ext[BlockSize - 1u] = static_cast<uint8_t>(0u - sum);
    return true;
}

inline size_t parseDisplayIdBlock(const uint8_t *ext, DetailedTiming *out, size_t maxOut) {
    if (!out || maxOut == 0u) return 0u;
    size_t count = 0u;
    (void)forEachDisplayIdTiming(
        ext,
        [&](const DetailedTiming &t) -> bool {
            out[count++] = t;
            return count < maxOut;
        },
        maxOut);
    return count;
}

inline bool surfaceFitsFramebuffer(uint32_t width, uint32_t height, uint32_t fbWidth,
                                   uint32_t fbHeight, uint32_t rowBytes) {
    if (!width || !height || !fbWidth || !fbHeight || !rowBytes) return false;
    if (width > fbWidth || height > fbHeight) return false;
    return static_cast<uint64_t>(width) * 4ULL <= static_cast<uint64_t>(rowBytes);
}

inline uint64_t linearPlaneBytes(uint32_t width, uint32_t height, uint32_t consoleWidth,
                                 uint32_t consoleHeight, uint32_t consoleRowBytes) {
    if (!width || !height || width > MaxModeWidth || height > MaxModeHeight) return 0ULL;
    const uint64_t minRow = static_cast<uint64_t>(width) * 4ULL;
    const uint64_t row = (width == consoleWidth && height == consoleHeight &&
                          static_cast<uint64_t>(consoleRowBytes) >= minRow)
                             ? static_cast<uint64_t>(consoleRowBytes)
                             : ((minRow + 255ULL) & ~255ULL);
    return row * static_cast<uint64_t>(height);
}

inline bool surfaceFitsAperture(uint32_t width, uint32_t height, uint64_t apertureBytes,
                                uint32_t consoleWidth, uint32_t consoleHeight,
                                uint32_t consoleRowBytes) {
    const uint64_t planeBytes = linearPlaneBytes(width, height, consoleWidth, consoleHeight, consoleRowBytes);
    return planeBytes != 0ULL && planeBytes <= apertureBytes;
}

inline DetailedTiming makeConsoleTiming(uint32_t width, uint32_t height, uint32_t refreshHz = 60u) {
    DetailedTiming t{};
    t.width = width ? width : 1920u;
    t.height = height ? height : 1080u;
    t.hBlank = 280u;
    t.hSyncOffset = 88u;
    t.hSyncWidth = 44u;
    t.vBlank = 45u;
    t.vSyncOffset = 4u;
    t.vSyncWidth = 5u;
    t.pixelClockHz = (static_cast<uint64_t>(t.width) + t.hBlank) *
                     (static_cast<uint64_t>(t.height) + t.vBlank) *
                     static_cast<uint64_t>(refreshHz ? refreshHz : 60u);
    t.hPositive = true;
    t.vPositive = true;
    t.interlaced = false;
    t.preferred = true;
    t.source = SourceConsoleFallback;
    return t;
}

inline bool timingDuplicate(const ModeList &list, const DetailedTiming &t) {
    const uint32_t r = t.refreshMilliHz();
    for (size_t i = 0; i < list.count; ++i) {
        const DetailedTiming &e = list.modes[i].timing;
        if (e.width == t.width && e.height == t.height &&
            e.refreshMilliHz() == r && e.interlaced == t.interlaced) {
            return true;
        }
    }
    return false;
}

inline bool hasNearRefresh(const ModeList &list, uint32_t width, uint32_t height, uint32_t targetHz) {
    const uint32_t targetMilliHz = targetHz * 1000u;
    for (size_t i = 0; i < list.count; ++i) {
        const DetailedTiming &e = list.modes[i].timing;
        if (e.width != width || e.height != height || e.interlaced) continue;
        const uint32_t r = e.refreshMilliHz();
        const uint32_t diff = (r >= targetMilliHz) ? (r - targetMilliHz) : (targetMilliHz - r);
        if (diff <= 1500u) return true;
    }
    return false;
}

inline void appendTimingIfBounded(ModeList &list, const DetailedTiming &t, uint32_t fbWidth,
                                  uint32_t fbHeight, uint32_t rowBytes,
                                  uint64_t maxClockHz = MaxPixelClockHz,
                                  bool sameSizeOnly = false,
                                  bool capToFramebuffer = true,
                                  uint64_t maxApertureBytes = 0ULL) {
    if (list.count >= MaxModes) return;
    const uint64_t cap = (maxClockHz > 0ULL && maxClockHz < MaxPixelClockHz) ? maxClockHz : MaxPixelClockHz;
    if (!t.pixelClockHz || t.pixelClockHz > cap) return;
    if (maxApertureBytes > 0ULL) {
        if (!surfaceFitsAperture(t.width, t.height, maxApertureBytes, fbWidth, fbHeight, rowBytes)) return;
    } else if (capToFramebuffer) {
        if (!surfaceFitsFramebuffer(t.width, t.height, fbWidth, fbHeight, rowBytes)) return;
    } else {
        if (!t.width || !t.height || t.width > MaxModeWidth || t.height > MaxModeHeight) return;
    }
    if (sameSizeOnly && (t.width != fbWidth || t.height != fbHeight)) return;
    if (t.interlaced) return;
    const uint32_t mhz = t.refreshMilliHz();
    if (!mhz) return;
    if (t.source != SourceEdid && t.source != SourceCtaVic && t.source != SourceDisplayId &&
        list.limits.valid && list.limits.minRefreshMilliHz > 0u &&
        list.limits.maxRefreshMilliHz >= list.limits.minRefreshMilliHz) {
        if (mhz < list.limits.minRefreshMilliHz || mhz > list.limits.maxRefreshMilliHz) return;
    }
    if (timingDuplicate(list, t)) return;
    Mode &m = list.modes[list.count];
    m.modeId = static_cast<uint32_t>(list.count + 1u);
    m.timing = t;
    ++list.count;
}

// Swap two 18-byte DTD descriptors in EDID Base Block 0 (slots 0..3).
// Because byte addition mod 256 is commutative, the swap is strictly checksum-invariant
// (byte 127 does not change and baseBlockValid() stays true).
inline bool swapBaseDtdsChecksumInvariant(uint8_t *baseBlock, size_t slotA, size_t slotB) {
    if (!baseBlock || slotA >= 4u || slotB >= 4u || !baseBlockValid(baseBlock)) return false;
    if (slotA == slotB) return true;
    uint8_t *dA = baseBlock + 54u + slotA * 18u;
    uint8_t *dB = baseBlock + 54u + slotB * 18u;
    if ((dA[0] == 0u && dA[1] == 0u) || (dB[0] == 0u && dB[1] == 0u)) return false;
    for (size_t i = 0u; i < 18u; ++i) {
        const uint8_t tmp = dA[i];
        dA[i] = dB[i];
        dB[i] = tmp;
    }
    return blockChecksumOk(baseBlock);
}

// Promote the largest (or equal-area higher-refresh) DTD in Base Block 0 slots 1..3
// into slot 0 using a checksum-invariant swap so macOS sees the native timing first.
inline bool promotePreferredBaseDtdChecksumInvariant(uint8_t *edid, size_t edidBytes) {
    if (!edid || edidBytes < BlockSize || !baseBlockValid(edid)) return false;
    DetailedTiming slot0 {};
    if (!parseDtd(edid + 54u, true, slot0)) return false;
    uint64_t bestArea = static_cast<uint64_t>(slot0.width) * static_cast<uint64_t>(slot0.height);
    uint32_t bestHz = slot0.refreshMilliHz();
    size_t bestSlot = 0u;
    for (size_t s = 1u; s < 4u; ++s) {
        DetailedTiming cand {};
        if (!parseDtd(edid + 54u + s * 18u, false, cand) || cand.interlaced) continue;
        const uint64_t area = static_cast<uint64_t>(cand.width) * static_cast<uint64_t>(cand.height);
        const uint32_t hz = cand.refreshMilliHz();
        if (area > bestArea || (area == bestArea && hz > bestHz)) {
            bestArea = area;
            bestHz = hz;
            bestSlot = s;
        }
    }
    if (bestSlot == 0u) return false;
    return swapBaseDtdsChecksumInvariant(edid, 0u, bestSlot);
}

// When a monitor's native timing exceeds EDID 1.4's 12-bit base-DTD width ceiling (4095 px,
// e.g. 5120x1440 super-ultrawide or 5K/6K/8K) and lives in a DisplayID extension block,
// promote that preferred DisplayID mode to modes[0] ahead of the lower-resolution base DTD.
inline bool promotePreferredDisplayIdMode(ModeList &list) {
    if (list.count < 2u) return false;
    const DetailedTiming &cur0 = list.modes[0].timing;
    const uint64_t cur0Area = static_cast<uint64_t>(cur0.width) * static_cast<uint64_t>(cur0.height);
    size_t bestIdx = 0u;
    uint64_t bestArea = cur0Area;
    uint32_t bestHz = cur0.refreshMilliHz();
    bool bestPreferred = cur0.preferred;
    for (size_t i = 1u; i < list.count; ++i) {
        const DetailedTiming &t = list.modes[i].timing;
        if (t.source != SourceDisplayId || t.interlaced) continue;
        if (!t.preferred && t.width <= 4095u) continue;
        const uint64_t area = static_cast<uint64_t>(t.width) * static_cast<uint64_t>(t.height);
        const uint32_t hz = t.refreshMilliHz();
        const bool beatsBase = (area > bestArea) ||
                               (area == bestArea && t.preferred && !bestPreferred) ||
                               (area == bestArea && t.preferred == bestPreferred && hz > bestHz && t.width > 4095u);
        if (beatsBase) {
            bestIdx = i;
            bestArea = area;
            bestHz = hz;
            bestPreferred = t.preferred;
        }
    }
    if (bestIdx == 0u) return false;
    Mode promoted = list.modes[bestIdx];
    promoted.timing.preferred = true;
    for (size_t i = bestIdx; i > 0u; --i) {
        list.modes[i] = list.modes[i - 1u];
    }
    if (list.modes[1].timing.source == SourceEdid) {
        list.modes[1].timing.preferred = false;
    }
    list.modes[0] = promoted;
    for (size_t i = 0u; i < list.count; ++i) {
        list.modes[i].modeId = static_cast<uint32_t>(i + 1u);
    }
    return true;
}

inline size_t build(const uint8_t *edid, size_t edidBytes, uint32_t fbWidth, uint32_t fbHeight,
                    uint32_t rowBytes, ModeList &out, uint64_t maxClockHz = MaxPixelClockHz,
                    bool sameSizeOnly = false, bool synthesizeRefreshSteps = false,
                    bool capToFramebuffer = true, uint64_t maxApertureBytes = 0ULL) {
    memset(&out, 0, sizeof(out));
    size_t blockIndices[MaxBlocks]{};
    const size_t validBlocks = readExtensions(edid, edidBytes, blockIndices);

    if (validBlocks > 0u) {
        DetailedTiming scratchTimings[6]{};
        const size_t baseCount = parseBaseBlock(edid, scratchTimings, 4u, &out.limits);
        for (size_t i = 0u; i < baseCount; ++i) {
            appendTimingIfBounded(out, scratchTimings[i], fbWidth, fbHeight, rowBytes,
                                  maxClockHz, sameSizeOnly, capToFramebuffer, maxApertureBytes);
        }
        for (size_t b = 1u; b < validBlocks; ++b) {
            const uint8_t *ext = edid + blockIndices[b] * BlockSize;
            if (ext[0] == 0x70u) {
                (void)forEachDisplayIdTiming(ext, [&](const DetailedTiming &dt) -> bool {
                    appendTimingIfBounded(out, dt, fbWidth, fbHeight, rowBytes,
                                          maxClockHz, sameSizeOnly, capToFramebuffer, maxApertureBytes);
                    return out.count < MaxModes;
                });
            } else if (ext[0] == 0x02u) {
                const size_t n = parseCtaBlock(ext, scratchTimings, 6u);
                for (size_t i = 0u; i < n; ++i) {
                    appendTimingIfBounded(out, scratchTimings[i], fbWidth, fbHeight, rowBytes,
                                          maxClockHz, sameSizeOnly, capToFramebuffer, maxApertureBytes);
                }
                forEachCtaVic(ext, [&](const DetailedTiming &vt) -> bool {
                    appendTimingIfBounded(out, vt, fbWidth, fbHeight, rowBytes,
                                          maxClockHz, sameSizeOnly, capToFramebuffer, maxApertureBytes);
                    return out.count < MaxModes;
                });
                forEachCtaY420Vic(ext, [&](const DetailedTiming &vt) -> bool {
                    appendTimingIfBounded(out, vt, fbWidth, fbHeight, rowBytes,
                                          maxClockHz, sameSizeOnly, capToFramebuffer, maxApertureBytes);
                    return out.count < MaxModes;
                });
            }
        }
        (void)promotePreferredDisplayIdMode(out);
    }

    if (surfaceFitsFramebuffer(fbWidth, fbHeight, fbWidth, fbHeight, rowBytes)) {
        bool haveConsoleSize = false;
        for (size_t i = 0u; i < out.count; ++i) {
            if (out.modes[i].timing.width == fbWidth && out.modes[i].timing.height == fbHeight) {
                haveConsoleSize = true;
                break;
            }
        }
        if (!haveConsoleSize && out.count < MaxModes) {
            Mode &m = out.modes[out.count];
            m.modeId = static_cast<uint32_t>(out.count + 1u);
            m.timing = makeConsoleTiming(fbWidth, fbHeight);
            ++out.count;
        }
        // Fill standard high-refresh tiers within monitor range limits (or DisplayID/CTA >60Hz
        // advertised ceiling when Base Block 0 omits 0xFD) and hardware clock budget without
        // duplicating any factory EDID / CTA / DisplayID timing.
        uint32_t maxParsedRefreshMilliHz = 0u;
        uint64_t maxParsedClockHz = 0ULL;
        uint64_t maxParsedHHz = 0ULL;
        for (size_t i = 0u; i < out.count; ++i) {
            const DetailedTiming &mt = out.modes[i].timing;
            if (mt.source == SourceConsoleFallback) continue;
            const uint32_t mhz = mt.refreshMilliHz();
            if (mhz > maxParsedRefreshMilliHz) maxParsedRefreshMilliHz = mhz;
            if (mt.pixelClockHz > maxParsedClockHz) maxParsedClockHz = mt.pixelClockHz;
            if (mt.hTotal() > 0ULL) {
                const uint64_t hHz = mt.pixelClockHz / mt.hTotal();
                if (hHz > maxParsedHHz) maxParsedHHz = hHz;
            }
        }
        uint32_t synthMaxMilliHz = out.limits.valid ? out.limits.maxRefreshMilliHz : 0u;
        if (maxParsedRefreshMilliHz > synthMaxMilliHz) synthMaxMilliHz = maxParsedRefreshMilliHz;
        const uint32_t synthMinMilliHz = out.limits.valid ? out.limits.minRefreshMilliHz : 48000u;

        if (synthesizeRefreshSteps && synthMaxMilliHz > 60000u) {
            const uint64_t linkCap = (maxClockHz > 0ULL && maxClockHz < MaxPixelClockHz)
                                         ? maxClockHz
                                         : MaxPixelClockHz;
            uint64_t effCap = linkCap;
            // Honor 0xFD maxPixelClockHz only when it is not a legacy <=600 MHz placeholder
            // contradicted by DisplayID/CTA timings or DP/DSC/UHBR link budget.
            if (out.limits.valid && out.limits.maxPixelClockHz > 600000000ULL &&
                out.limits.maxPixelClockHz < effCap &&
                maxParsedClockHz <= out.limits.maxPixelClockHz) {
                effCap = out.limits.maxPixelClockHz;
            }
            uint32_t effMaxHHz = out.limits.valid ? out.limits.maxHHz : 0u;
            if (effMaxHHz > 0u && maxParsedHHz > effMaxHHz) {
                effMaxHHz = 0u;
            }
            uint32_t synthW = fbWidth;
            uint32_t synthH = fbHeight;
            if ((!capToFramebuffer || maxApertureBytes > 0ULL) && !sameSizeOnly && validBlocks > 0u &&
                out.count > 0u && out.modes[0].timing.preferred) {
                synthW = out.modes[0].timing.width;
                synthH = out.modes[0].timing.height;
            }
            const uint32_t maxHz = synthMaxMilliHz / 1000u;
            const uint32_t minHz = synthMinMilliHz / 1000u;
            const uint32_t steps[] = {
                50u, 60u, 75u, 90u, 100u, 120u, 144u, 160u, 165u, 180u, 200u, 240u, 300u, 360u, 480u, maxHz
            };
            for (size_t i = 0u; i < sizeof(steps) / sizeof(steps[0]); ++i) {
                const uint32_t hz = steps[i];
                if (hz < minHz || hz > maxHz) continue;
                if (hasNearRefresh(out, synthW, synthH, hz)) continue;
                const DetailedTiming cvt = makeCvtRb2Timing(synthW, synthH, hz, effMaxHHz, effCap);
                if (cvt.pixelClockHz == 0ULL || cvt.pixelClockHz > effCap) continue;
                if (effMaxHHz > 0u && cvt.vTotal() * static_cast<uint64_t>(hz) > effMaxHHz) {
                    continue;
                }
                // Temporarily allow synthesized refresh up to synthMaxMilliHz when DisplayID/CTA
                // exceeds a stale Block 0 0xFD ceiling.
                const uint32_t savedMaxR = out.limits.maxRefreshMilliHz;
                if (out.limits.valid && synthMaxMilliHz > out.limits.maxRefreshMilliHz) {
                    out.limits.maxRefreshMilliHz = synthMaxMilliHz;
                }
                appendTimingIfBounded(out, cvt, fbWidth, fbHeight, rowBytes,
                                      effCap, sameSizeOnly, capToFramebuffer, maxApertureBytes);
                if (out.limits.valid) out.limits.maxRefreshMilliHz = savedMaxR;
            }
        }
    }
    return out.count;
}

inline const Mode *findById(const ModeList &list, uint32_t modeId) {
    for (size_t i = 0u; i < list.count; ++i) {
        if (list.modes[i].modeId == modeId) return &list.modes[i];
    }
    return nullptr;
}

inline const Mode *preferredAtSize(const ModeList &list, uint32_t width, uint32_t height) {
    const Mode *best = nullptr;
    uint32_t bestRefresh = 0u;
    bool bestPref = false;
    for (size_t i = 0u; i < list.count; ++i) {
        const Mode &m = list.modes[i];
        if (m.timing.width != width || m.timing.height != height) continue;
        const uint32_t r = m.timing.refreshMilliHz();
        if (!best || r > bestRefresh || (r == bestRefresh && m.timing.preferred && !bestPref)) {
            best = &m;
            bestRefresh = r;
            bestPref = m.timing.preferred;
        }
    }
    return best;
}

inline bool measuredRateMatches(uint32_t targetMilliHz, uint32_t measuredMilliHz) {
    if (!targetMilliHz || !measuredMilliHz) return false;
    const uint32_t diff = (targetMilliHz >= measuredMilliHz)
                              ? (targetMilliHz - measuredMilliHz)
                              : (measuredMilliHz - targetMilliHz);
    return static_cast<uint64_t>(diff) * 100ULL <= static_cast<uint64_t>(targetMilliHz) * 2ULL;
}

} // namespace rdna4edidmodes
