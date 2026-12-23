// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host tests for GFX12 / SDMA v7.0 COPY_TILED_SUB_WINDOW (14-dword) packet
// encoding and geometry/alignment validation (detile pageoff & tile pageon).

#include "amd/sdma_tiled_pure.h"

#include <cstdio>
#include <cstring>

namespace {

int gFailures = 0;

void check(bool cond, const char *what) {
    if (!cond) {
        std::printf("FAIL: %s\n", what);
        ++gFailures;
    }
}

void test_detile_pageoff_and_tile_pageon_packets() {
    using namespace amdgpu;
    SDMATiledSubWindowOp op {};
    op.tiled_mc              = 0x0000008012340000ULL; // 64 KiB aligned
    op.linear_mc             = 0x0000008400010000ULL; // GART strip VA
    op.tiled_x               = 0u;
    op.tiled_y               = 512u;
    op.tiled_width           = 3840u;
    op.tiled_height          = 2160u;
    op.linear_x              = 0u;
    op.linear_y              = 0u;
    op.linear_pitch_px       = 3840u;
    op.linear_slice_pitch_px = 3840u * 256u;
    op.copy_width            = 3840u;
    op.copy_height           = 256u;
    op.bpe                   = 4u;
    op.swizzle_mode          = kSDMA7Sw64k2d;
    op.detile                = true;
    op.dcc                   = false;

    uint32_t pkt[kSDMA7TiledSwDwords] {};
    check(build_sdma7_tiled_sub_window_pkt(op, pkt), "4K strip detile pageoff packet encodes");
    check(pkt[0] == (1u | (5u << 8) | (1u << 31)), "DW0: COPY + TILED_SUB_WINDOW + DETILE=1, DCC=0, CPV=0");
    check(pkt[1] == 0x12340000u && pkt[2] == 0x00000080u, "DW1/2: 64-bit tiled MC address");
    check(pkt[3] == (512u << 16), "DW3: tiled_x=0, tiled_y=512");
    check(pkt[4] == ((3840u - 1u) << 16), "DW4: tiled_z=0, tiled_width-1=3839");
    check(pkt[5] == (2160u - 1u), "DW5: tiled_height-1=2159, tiled_depth-1=0");
    check(pkt[6] == (2u | (3u << 3)), "DW6: element_size=2 (4BPP), swizzle=3 (SW_64KB_2D), mip=0");
    check(pkt[7] == 0x00010000u && pkt[8] == 0x00000084u, "DW7/8: 64-bit linear strip MC address");
    check(pkt[9] == 0u, "DW9: linear_x=0, linear_y=0");
    check(pkt[10] == ((3840u - 1u) << 16), "DW10: linear_z=0, linear_pitch_px-1=3839");
    check(pkt[11] == (3840u * 256u - 1u), "DW11: linear_slice_pitch_px-1");
    check(pkt[12] == ((3840u - 1u) | ((256u - 1u) << 16)), "DW12: copy_width-1 | copy_height-1");
    check(pkt[13] == ((1u << 20) | (1u << 28)), "DW13: depth-1=0, NT MALL policy for linear & tiled");

    // Tile pageon (detile=false) with 8-BPP FP16 (element_size=3)
    op.detile = false;
    op.bpe    = 8u;
    check(build_sdma7_tiled_sub_window_pkt(op, pkt), "8-BPP FP16 tile pageon packet encodes");
    check(pkt[0] == (1u | (5u << 8)), "DW0: DETILE=0 for tile pageon");
    check(pkt[6] == (3u | (3u << 3)), "DW6: element_size=3 (8BPP), swizzle=3");
}

void test_fail_closed_validation() {
    using namespace amdgpu;
    SDMATiledSubWindowOp base {};
    base.tiled_mc              = 0x0000008010000000ULL;
    base.linear_mc             = 0x0000008400000000ULL;
    base.tiled_width           = 1920u;
    base.tiled_height          = 1080u;
    base.linear_pitch_px       = 1920u;
    base.linear_slice_pitch_px = 1920u * 1080u;
    base.copy_width            = 1920u;
    base.copy_height           = 1080u;
    base.bpe                   = 4u;
    base.swizzle_mode          = kSDMA7Sw64k2d;
    base.detile                = true;

    uint32_t pkt[kSDMA7TiledSwDwords] {};
    check(build_sdma7_tiled_sub_window_pkt(base, pkt), "valid baseline encodes");

    // Unaligned tiled_mc (< 64 KiB alignment) must fail closed
    auto bad = base;
    bad.tiled_mc += 4096ULL;
    check(!build_sdma7_tiled_sub_window_pkt(bad, pkt), "reject non-64KiB-aligned tiled_mc");

    // DCC=true not permitted in 14-dw uncompressed builder
    bad = base;
    bad.dcc = true;
    check(!build_sdma7_tiled_sub_window_pkt(bad, pkt), "reject dcc=true in 14-dw builder");

    // Wrong swizzle mode
    bad = base;
    bad.swizzle_mode = 0u;
    check(!build_sdma7_tiled_sub_window_pkt(bad, pkt), "reject linear swizzle_mode");

    // Invalid BPE
    bad = base;
    bad.bpe = 3u;
    check(!build_sdma7_tiled_sub_window_pkt(bad, pkt), "reject non-power-of-two bpe");

    // Out-of-bounds Y strip
    bad = base;
    bad.tiled_y = 900u;
    bad.copy_height = 200u;
    check(!build_sdma7_tiled_sub_window_pkt(bad, pkt), "reject tiled_y + copy_height > tiled_height");

    // Undersized linear pitch
    bad = base;
    bad.linear_pitch_px = 1900u;
    check(!build_sdma7_tiled_sub_window_pkt(bad, pkt), "reject linear_pitch_px < copy_width");

    // Undersized slice pitch
    bad = base;
    bad.linear_slice_pitch_px = 1920u * 1079u;
    check(!build_sdma7_tiled_sub_window_pkt(bad, pkt), "reject undersized linear_slice_pitch_px");
}

void test_gfx12_inline_dcc_15dw_packets() {
    using namespace amdgpu;
    SDMATiledSubWindowOp op {};
    op.tiled_mc                 = 0x0000008420000000ULL; // VMID 0 GART DCC window (64 KiB aligned)
    op.linear_mc                = 0x0000008400010000ULL;
    op.tiled_x                  = 0u;
    op.tiled_y                  = 256u;
    op.tiled_width              = 3840u;
    op.tiled_height             = 2160u;
    op.linear_x                 = 0u;
    op.linear_y                 = 0u;
    op.linear_pitch_px          = 3840u;
    op.linear_slice_pitch_px    = 3840u * 256u;
    op.copy_width               = 3840u;
    op.copy_height              = 256u;
    op.bpe                      = 4u;
    op.swizzle_mode             = kSDMA7Sw64k2d;
    op.detile                   = true;
    op.dcc                      = true;
    op.dcc_max_compressed_block = kSDMA7DccMaxBlock256B;
    op.dcc_data_format          = kSDMA7ColorFmtInvalid;

    uint32_t pkt[kSDMA7TiledSwDccDwords] {};
    uint32_t nDw = 0u;

    // 1. Detile pageoff (VRAM DCC -> linear SysMem): 15 dwords, DW0 bit 19 (DCC)=1 + DETILE=1, DW14 READ_CM(2)
    check(build_sdma7_tiled_sub_window_pkt_ex(op, pkt, &nDw) && nDw == kSDMA7TiledSwDccDwords,
          "DCC detile pageoff encodes 15 dwords");
    check((pkt[0] & (1u << 19)) != 0u && (pkt[0] & (1u << 31)) != 0u,
          "DW0 sets DCC (bit 19) and DETILE (bit 31)");
    check(((pkt[14] >> kSDMA7DccWriteCmShift) & 0x3u) == 0u, "DW14 WRITE_CM=0 on detile read");
    check(((pkt[14] >> kSDMA7DccReadCmShift) & 0x3u) == kSDMA7DccReadCmDecompress,
          "DW14 READ_CM=2 (decompress if PTE.D) on detile pageoff");
    check(pkt[14] == (kSDMA7DccReadCmDecompress << kSDMA7DccReadCmShift),
          "DW14 encodes pure READ_CM(2) on detile read (write-side fields clear)");

    // 2. Tile pageon format-agnostic uncompressed DCC write: DW0 DETILE=0 + DCC=1, DW14 WRITE_CM(2), READ_CM(0)
    op.detile = false;
    op.dcc_data_format = kSDMA7ColorFmtInvalid;
    op.dcc_max_compressed_block = kSDMA7DccMaxBlock128B;
    check(build_sdma7_tiled_sub_window_pkt_ex(op, pkt, &nDw) && nDw == kSDMA7TiledSwDccDwords,
          "DCC tile pageon (uncompressed metadata) encodes 15 dwords");
    check((pkt[0] & (1u << 19)) != 0u && (pkt[0] & (1u << 31)) == 0u,
          "DW0 sets DCC=1 and DETILE=0 on pageon");
    check(((pkt[14] >> kSDMA7DccWriteCmShift) & 0x3u) == kSDMA7DccWriteCmUncompressed &&
          ((pkt[14] >> kSDMA7DccReadCmShift) & 0x3u) == 0u,
          "DW14 WRITE_CM=2 (write uncompressed if PTE.D) and READ_CM=0 on pageon");
    check(((pkt[14] >> kSDMA7DccMaxComShift) & 0x3u) == kSDMA7DccMaxBlock128B,
          "DW14 MAX_COMPRESSED=128B");

    // 3. Compressed pageon mode: DW14 WRITE_CM(1) + DATA_FORMAT + NUMBER_TYPE
    op.dcc_data_format = kSDMA7ColorFmt8888;
    op.dcc_number_type = kSDMA7NumTypeUnorm;
    check(build_sdma7_tiled_sub_window_pkt_ex(op, pkt, &nDw) && nDw == 15u,
          "DCC compressed pageon encodes 15 dwords");
    check(((pkt[14] >> kSDMA7DccWriteCmShift) & 0x3u) == kSDMA7DccWriteCmCompress &&
          (pkt[14] & kSDMA7DccDataFmtMask) == kSDMA7ColorFmt8888,
          "DW14 WRITE_CM=1 + DATA_FORMAT=10");

    // 4. Non-DCC via _ex returns 14 dwords with DW0 bit 19 clear
    op.dcc = false;
    check(build_sdma7_tiled_sub_window_pkt_ex(op, pkt, &nDw) && nDw == kSDMA7TiledSwDwords &&
          (pkt[0] & (1u << 19)) == 0u,
          "non-DCC via _ex emits 14 dwords with DCC bit clear");

    // 5. Reject invalid max_compressed_block (> 2) when dcc=true
    op.dcc = true;
    op.dcc_max_compressed_block = 3u;
    check(!build_sdma7_tiled_sub_window_pkt_ex(op, pkt, &nDw),
          "reject invalid DCC max_compressed_block=3");
}

void test_gfx12_linear_dcc_meta_config() {
    using namespace amdgpu;
    uint32_t meta = 0u;

    // 1. S3 evict (vramToSys=true): READ_CM=2, WRITE_CM=0, MAX_COM=256B, MAX_UCOM=1
    check(build_sdma7_linear_dcc_meta_config(/*vramToSys=*/true, kSDMA7DccMaxBlock256B, &meta),
          "linear DCC evict 256B encodes");
    check(((meta >> kSDMA7DccReadCmShift) & 0x3u) == kSDMA7DccReadCmDecompress &&
          ((meta >> kSDMA7DccWriteCmShift) & 0x3u) == 0u &&
          ((meta >> kSDMA7DccMaxComShift) & 0x3u) == kSDMA7DccMaxBlock256B &&
          ((meta >> kSDMA7DccMaxUcomShift) & 0x1u) == 1u,
          "linear DCC evict 256B sets READ_CM=2 | MAX_COM=2 | MAX_UCOM=1");

    // 2. S3 evict (vramToSys=true) with 128B displayable max compressed block
    check(build_sdma7_linear_dcc_meta_config(/*vramToSys=*/true, kSDMA7DccMaxBlock128B, &meta),
          "linear DCC evict 128B encodes");
    check(((meta >> kSDMA7DccReadCmShift) & 0x3u) == kSDMA7DccReadCmDecompress &&
          ((meta >> kSDMA7DccWriteCmShift) & 0x3u) == 0u &&
          ((meta >> kSDMA7DccMaxComShift) & 0x3u) == kSDMA7DccMaxBlock128B &&
          ((meta >> kSDMA7DccMaxUcomShift) & 0x1u) == 1u,
          "linear DCC evict 128B sets READ_CM=2 | MAX_COM=1 | MAX_UCOM=1");

    // 3. S3 restore (vramToSys=false): WRITE_CM=2 (uncompressed DCC tags), READ_CM=0
    check(build_sdma7_linear_dcc_meta_config(/*vramToSys=*/false, kSDMA7DccMaxBlock256B, &meta),
          "linear DCC restore 256B encodes");
    check(((meta >> kSDMA7DccWriteCmShift) & 0x3u) == kSDMA7DccWriteCmUncompressed &&
          ((meta >> kSDMA7DccReadCmShift) & 0x3u) == 0u &&
          ((meta >> kSDMA7DccMaxComShift) & 0x3u) == kSDMA7DccMaxBlock256B &&
          ((meta >> kSDMA7DccMaxUcomShift) & 0x1u) == 1u,
          "linear DCC restore 256B sets WRITE_CM=2 | MAX_COM=2 | MAX_UCOM=1");

    check(build_sdma7_linear_dcc_meta_config(/*vramToSys=*/false, kSDMA7DccMaxBlock128B, &meta),
          "linear DCC restore 128B encodes");
    check(((meta >> kSDMA7DccWriteCmShift) & 0x3u) == kSDMA7DccWriteCmUncompressed &&
          ((meta >> kSDMA7DccMaxComShift) & 0x3u) == kSDMA7DccMaxBlock128B,
          "linear DCC restore 128B sets WRITE_CM=2 | MAX_COM=1");

    // 4. 64B (0u) is valid; > 2u and null output fail closed
    check(build_sdma7_linear_dcc_meta_config(/*vramToSys=*/false, 0u, &meta) &&
          ((meta >> kSDMA7DccMaxComShift) & 0x3u) == 0u,
          "linear DCC 64B (0) encodes");
    check(!build_sdma7_linear_dcc_meta_config(/*vramToSys=*/true, 3u, &meta),
          "linear DCC rejects max_compressed_block=3");
    check(!build_sdma7_linear_dcc_meta_config(/*vramToSys=*/false, kSDMA7DccMaxBlock256B, nullptr),
          "linear DCC rejects null outMeta");
}

} // namespace

int main() {
    test_detile_pageoff_and_tile_pageon_packets();
    test_fail_closed_validation();
    test_gfx12_inline_dcc_15dw_packets();
    test_gfx12_linear_dcc_meta_config();
    if (gFailures != 0) {
        std::printf("sdma_tiled_test: %d FAILED\n", gFailures);
        return 1;
    }
    std::printf("sdma_tiled_test: PASS\n");
    return 0;
}
