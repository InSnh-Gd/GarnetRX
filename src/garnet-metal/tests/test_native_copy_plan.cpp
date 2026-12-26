// SPDX-License-Identifier: MIT
#include "../native/gm_native_copy_pure.h"

#include <cstdio>

using namespace gm::native::copy;

static int failures;
#define CHECK(x) do { if (!(x)) { ++failures; std::printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)

struct Spec { uint64_t src, dst, bytes; };

int main() {
    CHECK(blocks(5, 4) == 2 && blocks(4, 4) == 1 && blocks(1, 4) == 1 && blocks(7, 1) == 7);
    uint64_t bpr = 0, bpi = 0;
    CHECK(gm_native_blit_normalize_texture_pitches(7, 3, 2, 4, 1, &bpr, &bpi) &&
          bpr == 28 && bpi == 84);
    CHECK(block_compatible_formats(true, 16, 4, 4, false, 16, 1, 1));
    CHECK(!block_compatible_formats(true, 8, 4, 4, false, 16, 1, 1));
    CHECK(!block_copy_origin_aligned(2, 0, true, 4, 4));
    CHECK(block_copy_origin_aligned(4, 8, true, 4, 4));
    CHECK(gm_native_icb_ranges_overlap(2, 3, 4) && gm_native_icb_ranges_overlap(3, 2, 4));
    CHECK(!gm_native_icb_ranges_overlap(0, 4, 4));

    const MemRegion m = linear_region(0x10000, 256, 4096, 3, 2, 1, 8);
    CHECK(m.va == 0x10000 + 4096 + 2 * 256 + 24 && m.row_pitch == 256 && m.slice_pitch == 4096);

    CHECK(!needs_byte_access({0x1000, 64, 0}, 16, {2, 2, 1}));
    CHECK(!needs_byte_access({0x1004, 68, 0}, 16, {2, 2, 1}));
    CHECK(needs_byte_access({0x1001, 64, 0}, 4, {2, 1, 1}));
    CHECK(!needs_byte_access({0x1002, 64, 0}, 2, {2, 2, 1}));
    CHECK(needs_byte_access({0x1000, 6, 0}, 4, {1, 2, 1}));
    /* A pitch nobody steps over does not matter. */
    CHECK(!needs_byte_access({0x1000, 6, 7}, 4, {1, 1, 1}));
    CHECK(needs_byte_access({0x1000, 8, 7}, 4, {1, 1, 2}));

    gm_native_sdma7_linear_sw_op_t op;
    CHECK(sdma_window({0x1000, 256, 0}, {0x2000, 64, 0}, {16, 4, 1}, 4, op));
    CHECK(op.src_pitch_px == 64 && op.dst_pitch_px == 16 && op.width == 16 && op.height == 4);
    CHECK(!sdma_window({0x1000, 256, 0}, {0x2000, 64, 0}, {16, 4, 2}, 4, op));
    CHECK(!sdma_window({0x1002, 256, 0}, {0x2000, 64, 0}, {16, 4, 1}, 4, op));
    CHECK(!sdma_window({0x1000, 62, 0}, {0x2000, 64, 0}, {16, 4, 1}, 4, op));
    CHECK(!sdma_window({0x1000, 32, 0}, {0x2000, 64, 0}, {16, 4, 1}, 4, op));
    CHECK(!sdma_window({0x1000, 48, 0}, {0x2000, 48, 0}, {4, 4, 1}, 12, op));

    const auto rows = row_copies<Spec>({100, 40, 400}, {1000, 16, 80}, {3, 2, 2}, 4);
    CHECK(rows.size() == 4 && rows[0].src == 100 && rows[0].dst == 1000 && rows[0].bytes == 12);
    CHECK(rows[3].src == 540 && rows[3].dst == 1096);

    if (failures) return 1;
    std::printf("PASS native copy plan\n");
    return 0;
}
