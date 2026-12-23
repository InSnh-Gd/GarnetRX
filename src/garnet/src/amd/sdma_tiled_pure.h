// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Pure GFX12 / SDMA v7.0 COPY_TILED_SUB_WINDOW (14-dword) packet builder
// and geometry validator for SW_64KB_2D detile pageoff and tile pageon.

#pragma once

#include <stdint.h>

namespace amdgpu {

constexpr uint32_t kSDMA7TiledMaxExtentPx = 16384u;
constexpr uint32_t kSDMA7MallPolicyNT     = 1u; // Non-Temporal MALL policy for transient copies
constexpr uint32_t kSDMA7TiledSwDwords    = 14u;
constexpr uint32_t kSDMA7TiledSwDccDwords = 15u; // +1 DW14 GFX12 DCC metadata config
constexpr uint32_t kSDMA7Sw64k2d          = 3u;  // ADDR3_SW_64KB_2D
constexpr uint64_t kSDMA7Tiled64kAlign    = 65536ull;

// GFX12 / SDMA v7.0 DW14 Inline DCC metadata config bitfields (Mesa sid.h / ac_cmdbuf_sdma.c).
constexpr uint32_t kSDMA7DccDataFmtMask   = 0x3Fu;
constexpr uint32_t kSDMA7DccNumTypeShift  = 9u;
constexpr uint32_t kSDMA7DccReadCmShift   = 16u; // 0=bypass, 2=decompress reads if PTE.D
constexpr uint32_t kSDMA7DccWriteCmShift  = 18u; // 0=bypass, 1=write compressed if PTE.D, 2=write uncompressed if PTE.D
constexpr uint32_t kSDMA7DccMaxComShift   = 24u; // 0=64B, 1=128B, 2=256B
constexpr uint32_t kSDMA7DccMaxUcomShift  = 26u; // 1=256B max uncompressed block size

constexpr uint32_t kSDMA7DccReadCmDecompress    = 2u;
constexpr uint32_t kSDMA7DccWriteCmCompress     = 1u;
constexpr uint32_t kSDMA7DccWriteCmUncompressed = 2u;
constexpr uint8_t  kSDMA7DccMaxBlock128B        = 1u;
constexpr uint8_t  kSDMA7DccMaxBlock256B        = 2u;

// Standard GFX12 CB color formats / number types for SDMA7 compressed writes.
constexpr uint8_t  kSDMA7ColorFmtInvalid   = 0u;
constexpr uint8_t  kSDMA7ColorFmt2101010   = 8u;
constexpr uint8_t  kSDMA7ColorFmt8888      = 10u;
constexpr uint8_t  kSDMA7ColorFmt16161616  = 12u;
constexpr uint8_t  kSDMA7NumTypeUnorm      = 0u;
constexpr uint8_t  kSDMA7NumTypeFloat      = 7u;

struct SDMATiledSubWindowOp {
    uint64_t tiled_mc                 = 0ull; // 64 KiB-aligned base of tiled VRAM (or PTE.D=1 GART VA when dcc=true)
    uint64_t linear_mc                = 0ull; // Linear GART/VRAM strip base address
    uint32_t tiled_x                  = 0u;   // Sub-window X origin in pixels
    uint32_t tiled_y                  = 0u;   // Sub-window Y origin in pixels
    uint32_t tiled_width              = 0u;   // Logical tiled surface width in pixels
    uint32_t tiled_height             = 0u;   // Logical tiled surface height in pixels
    uint32_t linear_x                 = 0u;   // Linear strip X origin in pixels
    uint32_t linear_y                 = 0u;   // Linear strip Y origin in pixels
    uint32_t linear_pitch_px          = 0u;   // Linear row pitch in pixels
    uint32_t linear_slice_pitch_px    = 0u;   // Linear slice pitch in pixels (>= linear_pitch_px * copy_height)
    uint32_t copy_width               = 0u;   // Sub-window width in pixels
    uint32_t copy_height              = 0u;   // Sub-window height in pixels
    uint8_t  bpe                      = 4u;   // Bytes per element: 1, 2, 4, 8, or 16
    uint8_t  swizzle_mode             = kSDMA7Sw64k2d;
    bool     detile                   = true; // true = tiled -> linear (pageoff), false = linear -> tiled (pageon)
    bool     dcc                      = false;
    uint8_t  dcc_max_compressed_block = kSDMA7DccMaxBlock256B; // 1 = 128B, 2 = 256B
    uint8_t  dcc_data_format          = kSDMA7ColorFmtInvalid; // 0 = uncompressed DCC write (WRITE_CM=2) on pageon
    uint8_t  dcc_number_type          = kSDMA7NumTypeUnorm;
};

inline bool sdma7_bpe_to_element_size(uint8_t bpe, uint32_t *outLog2) {
    if (!outLog2) return false;
    switch (bpe) {
    case 1u:  *outLog2 = 0u; return true;
    case 2u:  *outLog2 = 1u; return true;
    case 4u:  *outLog2 = 2u; return true;
    case 8u:  *outLog2 = 3u; return true;
    case 16u: *outLog2 = 4u; return true;
    default:  return false;
    }
}

// Encodes DW14 metadata config for GFX12 SDMA v7.0 Inline DCC COPY_TILED_SUB_WINDOW.
// - detile=true (pageoff: compressed tiled -> linear): READ_CM(2) decompresses reads when PTE.D=1.
// - detile=false (pageon: linear -> compressed tiled):
//     * dcc_data_format != 0: WRITE_CM(1) writes compressed blocks with DATA_FORMAT/NUM_TYPE/MAX_COM/MAX_UCOM(1).
//     * dcc_data_format == 0: WRITE_CM(2) writes format-agnostic uncompressed DCC-tagged blocks (PTE.D=1 safe).
inline bool build_sdma7_dcc_meta_config(const SDMATiledSubWindowOp &op, uint32_t *outMeta) {
    if (!outMeta) return false;
    if (op.detile) {
        *outMeta = (kSDMA7DccReadCmDecompress << kSDMA7DccReadCmShift);
        return true;
    }
    if (op.dcc_max_compressed_block != kSDMA7DccMaxBlock128B &&
        op.dcc_max_compressed_block != kSDMA7DccMaxBlock256B) {
        return false;
    }
    if (op.dcc_data_format != kSDMA7ColorFmtInvalid) {
        if (op.dcc_data_format > kSDMA7DccDataFmtMask || op.dcc_number_type > 7u) {
            return false;
        }
        *outMeta = (static_cast<uint32_t>(op.dcc_data_format) & kSDMA7DccDataFmtMask) |
                   ((static_cast<uint32_t>(op.dcc_number_type) & 0x7u) << kSDMA7DccNumTypeShift) |
                   (kSDMA7DccWriteCmCompress << kSDMA7DccWriteCmShift) |
                   ((static_cast<uint32_t>(op.dcc_max_compressed_block) & 0x3u) << kSDMA7DccMaxComShift) |
                   (1u << kSDMA7DccMaxUcomShift);
        return true;
    }
    *outMeta = (kSDMA7DccWriteCmUncompressed << kSDMA7DccWriteCmShift) |
               ((static_cast<uint32_t>(op.dcc_max_compressed_block) & 0x3u) << kSDMA7DccMaxComShift) |
               (1u << kSDMA7DccMaxUcomShift);
    return true;
}

// Encodes DW7 metadata config for GFX12 SDMA v7.0 COPY_LINEAR over a PTE.D=1 GART window.
// - vramToSys=true  (S3 evict):   READ_CM(2) decompresses Inline DCC reads into linear SysMem.
// - vramToSys=false (S3 restore): WRITE_CM(2) writes format-agnostic uncompressed DCC-tagged blocks.
// Rejects dccMaxBlock > 2 (0=64B, 1=128B, 2=256B) fail-closed.
inline bool build_sdma7_linear_dcc_meta_config(bool vramToSys, uint8_t dccMaxBlock,
                                               uint32_t *outMeta) {
    if (!outMeta || dccMaxBlock > kSDMA7DccMaxBlock256B) return false;
    const uint32_t cmField = vramToSys
        ? (kSDMA7DccReadCmDecompress << kSDMA7DccReadCmShift)
        : (kSDMA7DccWriteCmUncompressed << kSDMA7DccWriteCmShift);
    *outMeta = cmField |
               ((static_cast<uint32_t>(dccMaxBlock) & 0x3u) << kSDMA7DccMaxComShift) |
               (1u << kSDMA7DccMaxUcomShift);
    return true;
}

// Encodes a 14-dword (uncompressed) or 15-dword (GFX12 Inline DCC) SDMA v7.0 COPY_TILED_SUB_WINDOW packet.
// Bit layout matches Mesa ac_emit_sdma_copy_tiled_sub_window for SDMA_7_0.
inline bool build_sdma7_tiled_sub_window_pkt_ex(const SDMATiledSubWindowOp &op,
                                                uint32_t outPkt[kSDMA7TiledSwDccDwords],
                                                uint32_t *outDwords) {
    if (!outPkt || !outDwords) return false;
    *outDwords = 0u;
    if (op.swizzle_mode != kSDMA7Sw64k2d) return false;

    uint32_t elSize = 0u;
    if (!sdma7_bpe_to_element_size(op.bpe, &elSize)) return false;

    if (op.tiled_mc == 0ull || op.linear_mc == 0ull) return false;
    if ((op.tiled_mc & (kSDMA7Tiled64kAlign - 1ull)) != 0ull) return false;
    if ((op.linear_mc & 3ull) != 0ull) return false;

    if (op.tiled_width == 0u || op.tiled_height == 0u ||
        op.tiled_width > kSDMA7TiledMaxExtentPx || op.tiled_height > kSDMA7TiledMaxExtentPx) {
        return false;
    }
    if (op.copy_width == 0u || op.copy_height == 0u ||
        op.copy_width > kSDMA7TiledMaxExtentPx || op.copy_height > kSDMA7TiledMaxExtentPx) {
        return false;
    }
    if (op.tiled_x >= op.tiled_width || op.tiled_y >= op.tiled_height ||
        op.copy_width > op.tiled_width - op.tiled_x ||
        op.copy_height > op.tiled_height - op.tiled_y) {
        return false;
    }

    const uint32_t pitchAlign = (op.bpe < 4u) ? (4u / op.bpe) : 1u;
    if (op.linear_pitch_px == 0u || op.linear_pitch_px > 65536u ||
        (op.linear_pitch_px % pitchAlign) != 0u) {
        return false;
    }
    if (op.linear_x >= op.linear_pitch_px || op.copy_width > op.linear_pitch_px - op.linear_x) {
        return false;
    }
    const uint64_t minSlicePx = static_cast<uint64_t>(op.linear_pitch_px) *
                                static_cast<uint64_t>(op.linear_y + op.copy_height);
    if (op.linear_slice_pitch_px == 0u || op.linear_slice_pitch_px > (1u << 28) ||
        static_cast<uint64_t>(op.linear_slice_pitch_px) < minSlicePx) {
        return false;
    }

    uint32_t metaCfg = 0u;
    if (op.dcc && !build_sdma7_dcc_meta_config(op, &metaCfg)) {
        return false;
    }

    // DW0: OP=COPY(1), SUB_OP=COPY_TILED_SUB_WINDOW(5), DCC[19], DETILE[31], CPV=0 on SDMA 7.0
    outPkt[0] = (1u & 0xFFu) | ((5u & 0xFFu) << 8) |
                (op.dcc ? (1u << 19) : 0u) |
                (op.detile ? (1u << 31) : 0u);
    outPkt[1] = static_cast<uint32_t>(op.tiled_mc & 0xFFFFFFFFull);
    outPkt[2] = static_cast<uint32_t>(op.tiled_mc >> 32);
    outPkt[3] = (op.tiled_x & 0x3FFFu) | ((op.tiled_y & 0x3FFFu) << 16);
    // DW4: tiled_z=0 | (tiled_width - 1) << 16
    outPkt[4] = ((op.tiled_width - 1u) & 0x3FFFu) << 16;
    // DW5: (tiled_height - 1) | (tiled_depth - 1 = 0) << 16
    outPkt[5] = (op.tiled_height - 1u) & 0x3FFFu;
    // DW6: element_size[2:0] | swizzle_mode[7:3] | (mip_max - 1 = 0)[19:16] | mip_id(0)[27:24]
    outPkt[6] = (elSize & 0x7u) | ((static_cast<uint32_t>(op.swizzle_mode) & 0x1Fu) << 3);
    outPkt[7] = static_cast<uint32_t>(op.linear_mc & 0xFFFFFFFFull);
    outPkt[8] = static_cast<uint32_t>(op.linear_mc >> 32);
    outPkt[9] = (op.linear_x & 0x3FFFu) | ((op.linear_y & 0x3FFFu) << 16);
    // DW10: linear_z=0 | (linear_pitch_px - 1) << 16
    outPkt[10] = ((op.linear_pitch_px - 1u) & 0xFFFFu) << 16;
    // DW11: linear_slice_pitch_px - 1
    outPkt[11] = (op.linear_slice_pitch_px - 1u) & 0x0FFFFFFFu;
    // DW12: (copy_width - 1) | (copy_height - 1) << 16
    outPkt[12] = ((op.copy_width - 1u) & 0x3FFFu) | (((op.copy_height - 1u) & 0x3FFFu) << 16);
    // DW13: (depth - 1 = 0) | LINEAR_MALL_POLICY[21:20]=NT | TILED_MALL_POLICY[29:28]=NT
    outPkt[13] = ((kSDMA7MallPolicyNT & 0x3u) << 20) | ((kSDMA7MallPolicyNT & 0x3u) << 28);
    if (op.dcc) {
        outPkt[14] = metaCfg;
        *outDwords = kSDMA7TiledSwDccDwords;
    } else {
        *outDwords = kSDMA7TiledSwDwords;
    }
    return true;
}

// 14-dword uncompressed compatibility wrapper (rejects op.dcc == true to prevent buffer overflow).
inline bool build_sdma7_tiled_sub_window_pkt(const SDMATiledSubWindowOp &op,
                                             uint32_t outPkt[kSDMA7TiledSwDwords]) {
    if (!outPkt || op.dcc) return false;
    uint32_t tmp[kSDMA7TiledSwDccDwords] {};
    uint32_t nDw = 0u;
    if (!build_sdma7_tiled_sub_window_pkt_ex(op, tmp, &nDw) || nDw != kSDMA7TiledSwDwords) {
        return false;
    }
    for (uint32_t i = 0u; i < kSDMA7TiledSwDwords; ++i) outPkt[i] = tmp[i];
    return true;
}

} // namespace amdgpu
