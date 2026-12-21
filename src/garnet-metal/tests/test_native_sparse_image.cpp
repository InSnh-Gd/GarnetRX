// SPDX-License-Identifier: MIT
#include "native/gm_native_sparse_image.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace gm::native;

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %d %s %s\n", __LINE__, #x, err.c_str()); return 1; } } while (0)

static uint64_t align_up(uint64_t value, uint64_t alignment) {
    return (value + alignment - 1u) & ~(alignment - 1u);
}

static uint8_t heap_page_tag(uint64_t heap_page) {
    return static_cast<uint8_t>((heap_page * 131u + 17u) & 0xFFu);
}

// Validate one live sparse image: spans covers its contiguous heap allocation
// in order, every VA page maps back to that allocation, and CPU texel offsets
// read the physical page holding the matching tile.
static bool check_live_image(const NativeSurfaceContext &ctx, const NativeSparseImage &image,
                             const SparseTextureLayout &layout, uint64_t heap_base_page,
                             const std::vector<uint8_t> &heap, std::vector<uint64_t> &owner,
                             std::string &err) {
#define REQUIRE(x) do { if (!(x)) { err = #x; return false; } } while (0)
    const uint64_t page = layout.page_size_bytes;
    const uint64_t logical = layout.slice_virtual_bytes;
    const uint64_t per_page = page / 4096u;
    const uint64_t logical_pages = logical / 4096u;
    owner.assign(image.virtual_bytes() / 4096u, UINT64_MAX);
    uint64_t cursor = 0;
    REQUIRE(image.spans(0, logical, [&](uint64_t off, uint64_t address, uint64_t bytes) {
        if (off != cursor || !bytes || ((address | bytes) & 4095u) ||
            address + bytes > image.virtual_bytes())
            return false;
        for (uint64_t i = 0; i < bytes; i += 4096u) {
            uint64_t &entry = owner[(address + i) / 4096u];
            if (entry != UINT64_MAX) return false;
            entry = heap_base_page + (off + i) / 4096u;
        }
        cursor += bytes;
        return true;
    }));
    REQUIRE(cursor == logical);

    unsigned calls = 0;
    auto stop = [&](uint64_t, uint64_t, uint64_t) { ++calls; return false; };
    REQUIRE(!image.spans(1, page, stop));
    REQUIRE(!image.spans(logical, page, stop));
    REQUIRE(!image.spans(0, UINT64_MAX, stop));
    REQUIRE(calls == 0);
    REQUIRE(!image.spans(0, page, stop) && calls == 1);

    for (uint64_t va_page = 0; va_page < owner.size(); ++va_page) {
        if (owner[va_page] == UINT64_MAX) continue;
        REQUIRE(owner[va_page] >= heap_base_page && owner[va_page] < heap_base_page + logical_pages);
        REQUIRE(heap[owner[va_page] * 4096u] == heap_page_tag(owner[va_page]));
    }

    const uint64_t tail_page_base = heap_base_page + layout.tiles_per_slice * per_page;
    const uint64_t heap_end = heap_base_page + logical_pages;
    for (unsigned m = 0; m < layout.desc.mipmap_levels; ++m) {
        const auto &lv = layout.levels[m];
        for (unsigned y = 0; y < lv.mip_height; y += 5u) {
            for (unsigned x = 0; x < lv.mip_width; x += 5u) {
                uint64_t offset = 0;
                REQUIRE(ctx.sparse_texel_offset(image.surface, m, x, y, offset));
                REQUIRE(offset < image.virtual_bytes());
                const uint64_t heap_page = owner[offset / 4096u];
                REQUIRE(heap_page != UINT64_MAX);
                if (lv.in_mip_tail) {
                    REQUIRE(heap_page >= tail_page_base && heap_page < heap_end);
                } else {
                    const uint64_t tile = lv.first_tile_index +
                        uint64_t(y / layout.tile_height_px) * lv.tiles_x + x / layout.tile_width_px;
                    REQUIRE(heap_page >= heap_base_page + tile * per_page &&
                            heap_page < heap_base_page + (tile + 1u) * per_page);
                }
                REQUIRE(heap[heap_page * 4096u + (offset & 4095u)] == heap_page_tag(heap_page));
            }
        }
    }
    return true;
#undef REQUIRE
}

static int test_surface(bool large, SparsePageSize size, uint32_t width, uint32_t height, unsigned levels) {
    std::string err;
    NativeSurfaceContext ctx;
    CHECK(ctx.init_for_gfx12_sku(large, large ? 4 : 2, large ? 64 : 32, 16ull << 30, 16ull << 30, err));
    SparseTextureDesc td;
    td.width = width;
    td.height = height;
    td.mipmap_levels = levels;
    td.page_size = size;
    SparseTextureLayout layout;
    CHECK(compute_sparse_texture_layout(td, layout, &err) == SparsePrtStatus::Ok);
    NativeSparseImage other;
    CHECK(other.init(ctx, td, err));
    NativeSparseImage image;
    CHECK(image.init(ctx, td, err));
    const uint64_t page = layout.page_size_bytes;
    const uint64_t logical = layout.slice_virtual_bytes;
    CHECK(!other.surface.gfx12_dcc_enabled && other.surface.tile_swizzle == 0);
    CHECK(!image.surface.gfx12_dcc_enabled && image.surface.tile_swizzle == 0);

    // Both live textures allocate disjoint contiguous ranges from one heap.
    const uint64_t logical_pages = logical / 4096u;
    std::vector<uint8_t> heap(2u * logical_pages * 4096u);
    for (uint64_t p = 0; p < 2u * logical_pages; ++p)
        std::fill_n(heap.begin() + p * 4096u, 4096u, heap_page_tag(p));
    std::vector<uint64_t> owner_other, owner_image;
    CHECK(check_live_image(ctx, other, layout, 0u, heap, owner_other, err));
    CHECK(check_live_image(ctx, image, layout, logical_pages, heap, owner_image, err));
    CHECK(owner_other.size() == owner_image.size());
    for (size_t i = 0; i < owner_other.size(); ++i) {
        const bool a_set = owner_other[i] != UINT64_MAX;
        const bool b_set = owner_image[i] != UINT64_MAX;
        CHECK(a_set == b_set);
        if (a_set)
            CHECK(owner_other[i] == owner_image[i] - logical_pages);
    }

    // SQ_IMG_RSRC carries tile_swizzle in the low base-address byte for GFX10+.
    // Both sparse images must produce the same zero-XOR descriptor at the same VA.
    NativeTextureViewDesc view;
    view.allow_dcc = false;
    const uint64_t align = std::max<uint64_t>(image.surface.alignment, 65536ull);
    const uint64_t base0 = align_up(0x0000001000000000ull, align);
    const uint64_t base1 = align_up(base0 + align_up(image.virtual_bytes(), align), align);
    uint32_t desc_other0[8] = {}, desc_image0[8] = {};
    uint32_t desc_other1[8] = {}, desc_image1[8] = {};
    CHECK(ctx.build_image_descriptor(other.surface, base0, view, desc_other0, err));
    CHECK(ctx.build_image_descriptor(image.surface, base0, view, desc_image0, err));
    CHECK(ctx.build_image_descriptor(other.surface, base1, view, desc_other1, err));
    CHECK(ctx.build_image_descriptor(image.surface, base1, view, desc_image1, err));
    CHECK(std::memcmp(desc_other0, desc_image0, sizeof(desc_other0)) == 0);
    CHECK(std::memcmp(desc_other1, desc_image1, sizeof(desc_other1)) == 0);
    CHECK((desc_other0[0] & 0xFFu) == 0u && (desc_image0[0] & 0xFFu) == 0u);
    CHECK((desc_other1[0] & 0xFFu) == 0u && (desc_image1[0] & 0xFFu) == 0u);
    CHECK(static_cast<uint32_t>(desc_other1[0] - desc_other0[0]) ==
          static_cast<uint32_t>((base1 - base0) >> 8));

    printf("PASS sparse address gfx%u %ux%u levels=%u page=%llu logical=%llu VM=%llu\n",
           large ? 1201 : 1200, width, height, levels, (unsigned long long)page,
           (unsigned long long)logical, (unsigned long long)image.virtual_bytes());
    return 0;
}

int main() {
    for (bool large : {false,true}) {
        for (auto size : {SparsePageSize::Size16KiB, SparsePageSize::Size64KiB}) {
            if (test_surface(large,size,512,512,5) || test_surface(large,size,256,256,5) ||
                test_surface(large,size,513,389,1) || test_surface(large,size,512,512,10) ||
                test_surface(large,size,17,9,4)) return 1;
        }
    }
    return 0;
}
