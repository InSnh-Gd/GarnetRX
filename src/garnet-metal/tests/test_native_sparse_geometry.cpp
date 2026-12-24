// SPDX-License-Identifier: MIT
// Every texel of every sparse surface shape against the real address library: it must lie in
// a page of its own tile, and every page table entry must follow from the tile bindings.
#include "native/gm_native_surface.h"
#include "native_sparse_vm_model.h"

#include <algorithm>
#include <cstdio>

using namespace gm::native;

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %d %s %s\n", __LINE__, #x, err.c_str()); return false; } } while (0)

struct Format { PixelFormat format; uint32_t bpe, block; };

static bool check(const NativeSurfaceContext &ctx, TextureType type, Format f, uint32_t width, uint32_t height,
                  uint32_t depth, uint32_t layers, uint32_t levels, SparsePageSize size, uint32_t samples = 1) {
    std::string err;
    const bool volume = type == TextureType::Tex3D;
    const bool cube = type == TextureType::TexCube || type == TextureType::TexCubeArray;
    SparseTextureDesc sd;
    sd.texture_type = type;
    sd.pixel_format = f.format;
    sd.page_size = size;
    sd.width = width;
    sd.height = height;
    sd.depth = depth;
    sd.mipmap_levels = levels;
    sd.array_length = layers * (cube ? 6u : 1u);
    sd.sample_count = samples;
    SparseTextureLayout layout;
    CHECK(compute_sparse_texture_layout(sd, layout, &err) == SparsePrtStatus::Ok);
    NativeTextureDesc td;
    td.texture_type = type;
    td.pixel_format = f.format;
    td.width = width;
    td.height = height;
    td.depth = depth;
    td.array_length = layers;
    td.mipmap_levels = levels;
    td.sample_count = samples;
    td.sparse = true;
    td.allow_dcc = false;
    NativeSurfaceLayout surface;
    CHECK(ctx.compute_layout(td, surface, err));
    CHECK(!surface.gfx12_dcc_enabled && !surface.tile_swizzle && !surface.has_hiz && surface.alignment <= 65536);
    const SparseAddress address = [&](uint32_t l, uint32_t x, uint32_t y, uint32_t z, uint32_t s, uint64_t &off) {
        return ctx.sparse_texel_offset(surface, l, x, y, off, z, s);
    };
    SparseGeometry g;
    CHECK(build_sparse_image_geometry(layout, surface.total_size, address, g, err));

    std::vector<uint32_t> owner(g.va_bytes / 4096u, UINT32_MAX);
    for (uint32_t t = 0; t < g.tile_count(); ++t) {
        CHECK(g.heap_tiles(t) >= 1 && (g.first[t + 1] - g.first[t]) % (g.page_bytes / 4096u) == 0);
        for (uint32_t i = g.first[t]; i < g.first[t + 1]; ++i) {
            CHECK(g.pages[i] < owner.size() && owner[g.pages[i]] == UINT32_MAX);
            owner[g.pages[i]] = t;
        }
    }
    for (uint32_t l = 0; l < levels; ++l) {
        const uint32_t w = (std::max(1u, width >> l) + f.block - 1) / f.block;
        const uint32_t h = (std::max(1u, height >> l) + f.block - 1) / f.block;
        const uint32_t planes = volume ? std::max(1u, depth >> l) : sd.array_length;
        for (uint32_t z = 0; z < planes; ++z)
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x)
                for (uint32_t s = 0; s < samples; ++s) {
                    uint64_t off = 0;
                    CHECK(address(l, x, y, z, s, off) && off + f.bpe <= g.va_bytes);
                    uint32_t tile = 0;
                    const bool tail = l >= g.first_tail;
                    CHECK(g.tile(tail ? g.first_tail : l, volume ? 0 : z,
                                 tail ? 0 : x * f.block / layout.tile_width_px,
                                 tail ? 0 : y * f.block / layout.tile_height_px,
                                 tail || !volume ? 0 : z / layout.tile_depth_px, tile));
                    CHECK(owner[off / 4096u] == tile && owner[(off + f.bpe - 1) / 4096u] == tile);
                }
    }

    constexpr uint64_t kBase = 0x200000000000ull;
    VmModel vm(kBase, g.va_bytes);
    SparsePages table;
    CHECK(table.init(g, kBase, [&](const NativeVmVaOp &op) { return vm.apply(op); }, err));
    CHECK(vm_matches(vm, table));
    std::vector<SparseChange> map, half;
    uint64_t next = 0;
    for (uint32_t t = 0; t < g.tile_count(); ++t) {
        map.push_back({t, {3, next, {}}});
        next += uint64_t{g.heap_tiles(t)} * g.page_bytes;
        if (t & 1) half.push_back({t, {}});
    }
    CHECK(table.apply(map, err) && vm_matches(vm, table) && table.mapped_bytes() == next);
    CHECK(table.apply(half, err) && vm_matches(vm, table));
    for (auto &c : half) c.binding = {4, uint64_t{c.tile} * g.page_bytes, {}};
    CHECK(table.apply(half, err) && vm_matches(vm, table));
    CHECK(!vm.clears);
    CHECK(table.close(err));
    return true;
}

int main() {
    const Format formats[] = {
        {PixelFormat::R8Unorm, 1, 1},     {PixelFormat::RG8Unorm, 2, 1},      {PixelFormat::RGBA8Unorm, 4, 1},
        {PixelFormat::RG32Float, 8, 1},   {PixelFormat::RGBA32Float, 16, 1},  {PixelFormat::BC1_RGBA, 8, 4},
        {PixelFormat::BC7_RGBAUnorm, 16, 4}, {PixelFormat::Depth32Float, 4, 1}, {PixelFormat::Depth16Unorm, 2, 1},
        {PixelFormat::Stencil8, 1, 1}};
    unsigned passed = 0, failed = 0;
    for (bool large : {false, true}) {
        std::string err;
        NativeSurfaceContext ctx;
        if (!ctx.init_for_gfx12_sku(large, large ? 4 : 2, large ? 64 : 32, 16ull << 30, 16ull << 30, err)) return 1;
        for (auto size : {SparsePageSize::Size16KiB, SparsePageSize::Size64KiB}) {
            for (const auto &f : formats) {
                const bool depthFormat = f.format == PixelFormat::Depth32Float || f.format == PixelFormat::Depth16Unorm;
                struct Shape { TextureType type; uint32_t w, h, d, layers, levels; const char *name; };
                const Shape shapes[] = {
                    {TextureType::Tex2D, 512, 512, 1, 1, 10, "2d"},
                    {TextureType::Tex2D, 700, 390, 1, 1, 1, "2d-npot"},
                    {TextureType::Tex2D, 1030, 517, 1, 1, 6, "2d-npot-mips"},
                    {TextureType::Tex2D, 8, 8, 1, 1, 4, "2d-small"},
                    {TextureType::Tex2DArray, 300, 200, 1, 3, 9, "array"},
                    {TextureType::TexCube, 256, 256, 1, 1, 9, "cube"},
                    {TextureType::TexCubeArray, 128, 128, 1, 2, 8, "cube-array"},
                    {TextureType::Tex3D, 128, 96, 40, 1, 8, "3d"},
                };
                /* Multisample textures have one level. */
                for (uint32_t samples : {2u, 4u, 8u}) {
                    if (f.block > 1) break;
                    for (auto type : {TextureType::Tex2DMultisample, TextureType::Tex2DMultisampleArray}) {
                        const uint32_t layers = type == TextureType::Tex2DMultisample ? 1 : 3;
                        for (uint32_t w : {700u, 8u}) {
                            if (check(ctx, type, f, w, w / 2 + 4, 1, layers, 1, size, samples)) {
                                ++passed;
                            } else {
                                ++failed;
                                std::fprintf(stderr, "  in msaa %u samples %u format %u page %u gfx%u\n", w, samples,
                                             unsigned(f.format), unsigned(size), large ? 1201 : 1200);
                            }
                        }
                    }
                }
                for (const auto &s : shapes) {
                    /* Block-compressed and depth formats have no 3D sparse layout. */
                    if (s.type == TextureType::Tex3D && (f.block > 1 || depthFormat || f.format == PixelFormat::Stencil8))
                        continue;
                    if (check(ctx, s.type, f, s.w, s.h, s.d, s.layers, s.levels, size)) {
                        ++passed;
                    } else {
                        ++failed;
                        std::fprintf(stderr, "  in %s format %u page %u gfx%u\n", s.name, unsigned(f.format),
                                     unsigned(size), large ? 1201 : 1200);
                    }
                }
            }
        }
    }
    std::printf("native sparse geometry: %u passed, %u failed\n", passed, failed);
    return failed != 0;
}
