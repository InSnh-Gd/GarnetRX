// SPDX-License-Identifier: MIT
#include "gm_native_sparse_pages.h"

#include <algorithm>
#include <cstdio>

namespace gm::native {
namespace {
constexpr uint32_t kBlockBytes = 65536u; /* the 64 KiB swizzle block sparse surfaces use */
constexpr uint32_t kUnused = UINT32_MAX;

struct Box { uint32_t w, h, d; };

/* Elements covered by one naturally aligned 4 KiB piece (2D) or 256 B piece. */
Box sample_step(uint32_t bpe, bool volume, bool tail) {
    const uint32_t n = bpe == 1 ? 0u : bpe == 2 ? 1u : bpe == 4 ? 2u : bpe == 8 ? 3u : 4u;
    if (volume) {
        static constexpr Box k3d[5] = {{8, 4, 8}, {4, 4, 8}, {4, 4, 4}, {4, 2, 4}, {2, 2, 4}};
        return k3d[n];
    }
    static constexpr Box k4k[5] = {{64, 64, 1}, {64, 32, 1}, {32, 32, 1}, {32, 16, 1}, {16, 16, 1}};
    static constexpr Box k256[5] = {{16, 16, 1}, {16, 8, 1}, {8, 8, 1}, {8, 4, 1}, {4, 4, 1}};
    return tail ? k256[n] : k4k[n];
}
} // namespace

bool SparseGeometry::tile(uint32_t level, uint32_t slice, uint32_t x, uint32_t y, uint32_t z,
                          uint32_t &out) const {
    if (slice >= slices || level >= levels.size()) return false;
    const uint32_t base = slice * tiles_per_slice();
    if (level >= first_tail) {
        if (level != first_tail || x || y || z || !tail_pages) return false;
        out = base + regular_tiles;
        return true;
    }
    const Level &l = levels[level];
    if (x >= l.tiles_x || y >= l.tiles_y || z >= l.tiles_z) return false;
    out = base + l.first_tile + (z * l.tiles_y + y) * l.tiles_x + x;
    return true;
}

bool build_sparse_buffer_geometry(uint64_t length, uint32_t page_bytes, SparseGeometry &out, std::string &error) {
    out = {};
    if (!length || (page_bytes != kSparsePageSize16KiB && page_bytes != kSparsePageSize64KiB) ||
        length > (uint64_t{1} << 40)) {
        error = "invalid sparse buffer length or page size";
        return false;
    }
    const uint64_t tiles = (length + page_bytes - 1) / page_bytes;
    if (tiles > kSparseMaxTrackedTiles) {
        error = "sparse buffer exceeds the tracked tile count";
        return false;
    }
    const uint32_t per = page_bytes / SparseGeometry::kVmPage;
    out.page_bytes = page_bytes;
    out.va_bytes = (tiles * page_bytes + kBlockBytes - 1) / kBlockBytes * kBlockBytes;
    out.regular_tiles = static_cast<uint32_t>(tiles);
    out.levels = {{out.regular_tiles, 1, 1, 0}};
    out.first_tail = 1;
    out.first.reserve(tiles + 1);
    out.pages.reserve(tiles * per);
    for (uint64_t t = 0; t <= tiles; ++t) out.first.push_back(static_cast<uint32_t>(t * per));
    for (uint64_t p = 0; p < tiles * per; ++p) out.pages.push_back(static_cast<uint32_t>(p));
    return true;
}

bool build_sparse_image_geometry(const SparseTextureLayout &layout, uint64_t surface_bytes,
                                 const SparseAddress &address, SparseGeometry &out, std::string &error) {
    out = {};
    if (!layout.valid || !surface_bytes || !address || layout.total_addressable_tiles > kSparseMaxTrackedTiles) {
        error = "invalid sparse image layout";
        return false;
    }
    const auto &d = layout.desc;
    const bool volume = d.texture_type == TextureType::Tex3D;
    const uint32_t per = layout.page_size_bytes / SparseGeometry::kVmPage;
    const uint32_t perBlock = kBlockBytes / SparseGeometry::kVmPage;
    out.page_bytes = layout.page_size_bytes;
    out.va_bytes = (surface_bytes + kBlockBytes - 1) / kBlockBytes * kBlockBytes;
    out.slices = d.array_length;
    out.first_tail = layout.first_mip_in_tail;
    for (uint32_t l = 0; l < d.mipmap_levels; ++l) {
        const auto &lv = layout.levels[l];
        out.levels.push_back({lv.tiles_x, lv.tiles_y, lv.tiles_z, out.regular_tiles});
        out.regular_tiles += lv.tile_count;
    }

    std::vector<uint32_t> owner(out.va_bytes / SparseGeometry::kVmPage, kUnused);
    const uint32_t tileW = layout.tile_width_px / layout.block_w, tileH = layout.tile_height_px / layout.block_h;
    const uint32_t tileD = volume ? layout.tile_depth_px : 1u;
    /* Wherever the sample bits sit in a block, a 256 B piece per sample reaches every page. */
    const bool msaa = d.sample_count > 1;
    std::vector<std::vector<uint32_t>> tiles;
    std::vector<uint32_t> blocks; /* the 64 KiB block of each regular tile */

    const auto sample = [&](uint32_t level, uint32_t slice, Box from, Box count, Box step, uint32_t id,
                            std::vector<uint32_t> &list) {
        for (uint32_t z = 0; z < count.d; z += step.d)
            for (uint32_t y = 0; y < count.h; y += step.h)
                for (uint32_t x = 0; x < count.w; x += step.w)
                for (uint32_t s = 0; s < d.sample_count; ++s) {
                    uint64_t offset = 0;
                    if (!address(level, from.w + x, from.h + y, volume ? from.d + z : slice, s, offset) ||
                        offset >= surface_bytes) {
                        error = "sparse surface address out of range";
                        return false;
                    }
                    const uint32_t page = static_cast<uint32_t>(offset / SparseGeometry::kVmPage);
                    if (owner[page] == id) continue;
                    if (owner[page] != kUnused) {
                        error = "two sparse tiles share a GPU page";
                        return false;
                    }
                    owner[page] = id;
                    list.push_back(page);
                }
        return true;
    };

    for (uint32_t slice = 0; slice < d.array_length; ++slice) {
        for (uint32_t level = 0; level < out.first_tail; ++level) {
            const auto &lv = layout.levels[level];
            const uint32_t w = (lv.mip_width + layout.block_w - 1) / layout.block_w;
            const uint32_t h = (lv.mip_height + layout.block_h - 1) / layout.block_h;
            const uint32_t depth = volume ? lv.mip_depth : 1u;
            for (uint32_t tz = 0; tz < lv.tiles_z; ++tz)
                for (uint32_t ty = 0; ty < lv.tiles_y; ++ty)
                    for (uint32_t tx = 0; tx < lv.tiles_x; ++tx) {
                        const Box from{tx * tileW, ty * tileH, tz * tileD};
                        const Box count{std::min(tileW, w - from.w), std::min(tileH, h - from.h),
                                        std::min(tileD, depth - from.d)};
                        std::vector<uint32_t> list;
                        const uint32_t id = static_cast<uint32_t>(tiles.size());
                        if (!sample(level, slice, from, count, sample_step(layout.bpe, volume, msaa), id, list))
                            return false;
                        std::sort(list.begin(), list.end());
                        if (list.empty() || list.size() > per || list.front() / perBlock != list.back() / perBlock) {
                            error = "sparse tile does not fit one swizzle block";
                            return false;
                        }
                        blocks.push_back(list.front() / perBlock);
                        tiles.push_back(std::move(list));
                    }
        }
        if (out.first_tail < d.mipmap_levels) {
            std::vector<uint32_t> list;
            const uint32_t id = static_cast<uint32_t>(tiles.size());
            for (uint32_t level = out.first_tail; level < d.mipmap_levels; ++level) {
                const auto &lv = layout.levels[level];
                const Box count{(lv.mip_width + layout.block_w - 1) / layout.block_w,
                                (lv.mip_height + layout.block_h - 1) / layout.block_h,
                                volume ? lv.mip_depth : 1u};
                if (!sample(level, slice, {0, 0, 0}, count, sample_step(layout.bpe, volume, true), id, list))
                    return false;
            }
            std::sort(list.begin(), list.end());
            blocks.push_back(kUnused);
            tiles.push_back(std::move(list));
        }
    }

    /* Partial tiles and tails are completed with padding pages that hold no texel, so
     * every tile occupies whole heap tiles. */
    size_t anywhere = 0;
    const auto take = [&](size_t from, size_t to, uint32_t id, std::vector<uint32_t> &list, size_t want) {
        for (size_t p = from; p < to && list.size() < want; ++p)
            if (owner[p] == kUnused) {
                owner[p] = id;
                list.push_back(static_cast<uint32_t>(p));
            }
    };
    for (uint32_t id = 0; id < tiles.size(); ++id) {
        auto &list = tiles[id];
        const bool tail = blocks[id] == kUnused;
        const size_t want = tail ? (list.size() + per - 1) / per * per : per;
        if (!tail)
            take(size_t{blocks[id]} * perBlock, std::min<size_t>(owner.size(), (size_t{blocks[id]} + 1) * perBlock),
                 id, list, want);
        while (list.size() < want && anywhere < owner.size()) {
            take(anywhere, anywhere + 1, id, list, want);
            ++anywhere;
        }
        if (list.size() != want) {
            error = "sparse surface lacks padding for a tile";
            return false;
        }
        std::sort(list.begin(), list.end());
        if (tail) {
            const uint32_t heapTiles = static_cast<uint32_t>(want / per);
            out.tail_pages = std::max(out.tail_pages, heapTiles);
        }
    }
    out.first.push_back(0);
    for (const auto &list : tiles) {
        out.pages.insert(out.pages.end(), list.begin(), list.end());
        out.first.push_back(static_cast<uint32_t>(out.pages.size()));
    }
    if (tiles.size() != out.tile_count()) {
        error = "sparse tile count mismatch";
        return false;
    }
    return true;
}

SparsePages::~SparsePages() {
    std::string error;
    /* A failed final CLEAR must not hand a mapped range back to the VA allocator. */
    if (!close(error)) {
        std::fprintf(stderr, "Garnet: retaining sparse VM resources after %s\n", error.c_str());
        static auto *leaked = new std::vector<Submit>();
        leaked->push_back(std::move(submit_));
    }
}

bool SparsePages::issue(uint32_t operation, uint32_t handle, uint64_t offset, uint64_t page, uint64_t count,
                        std::string &error) {
    constexpr uint64_t unit = SparseGeometry::kVmPage;
    const uint64_t total = geometry_.va_bytes / unit;
    if (!count || page > total || count > total - page || offset % unit) {
        error = "sparse VM span outside the resource";
        return false;
    }
    const uint64_t flags = handle ? kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeNc
                                  : operation == kAmdgpuVaOpClear ? 0 : kVmFlagPrt;
    const int rc = submit_({operation, handle, base_ + page * unit, offset, count * unit, flags});
    if (!rc) return true;
    error = "sparse VM operation " + std::to_string(operation) + " failed: " + std::to_string(rc);
    return false;
}

bool SparsePages::replace(uint64_t page, uint64_t count, const Page &first, std::string &error) {
    return issue(kAmdgpuVaOpReplace, first.handle, first.offset, page, count, error);
}

bool SparsePages::init(SparseGeometry geometry, uint64_t va_base, Submit submit, std::string &error) {
    if (submit_ || !submit || !va_base || va_base % kBlockBytes || !geometry.va_bytes ||
        geometry.first.size() != size_t{geometry.tile_count()} + 1) {
        error = "invalid sparse page table setup";
        return false;
    }
    geometry_ = std::move(geometry);
    base_ = va_base;
    submit_ = std::move(submit);
    bindings_.assign(geometry_.tile_count(), {});
    table_.assign(geometry_.va_bytes / SparseGeometry::kVmPage, {});
    if (issue(kAmdgpuVaOpMap, 0, 0, 0, table_.size(), error)) return true;
    submit_ = nullptr;
    return false;
}

bool SparsePages::apply(const std::vector<SparseChange> &changes, std::string &error) {
    if (!submit_) {
        error = "sparse page table is closed";
        return false;
    }
    for (const auto &change : changes)
        if (change.tile >= bindings_.size() || change.binding.offset % geometry_.page_bytes) {
            error = "invalid sparse tile or heap offset";
            return false;
        }
    std::vector<uint32_t> dirty;
    auto bindings = bindings_; /* keeps the old memory alive until the table no longer names it */
    for (const auto &change : changes) {
        if (!change.binding && !bindings_[change.tile]) continue;
        const uint32_t begin = geometry_.first[change.tile], end = geometry_.first[change.tile + 1];
        for (uint32_t i = begin; i < end; ++i) {
            const uint32_t page = geometry_.pages[i];
            table_[page] = change.binding
                ? Page{change.binding.handle,
                       change.binding.offset + uint64_t{i - begin} * SparseGeometry::kVmPage}
                : Page{};
            dirty.push_back(page);
        }
        bindings_[change.tile] = change.binding;
    }
    std::sort(dirty.begin(), dirty.end());
    const auto joins = [&](uint64_t a, uint64_t b) { /* b == a + 1 */
        return table_[a].handle == table_[b].handle &&
               (!table_[a].handle || table_[a].offset + SparseGeometry::kVmPage == table_[b].offset);
    };
    bool ok = true;
    uint64_t done = 0; /* pages below this are already written */
    for (size_t i = 0; ok && i < dirty.size(); ++i) {
        if (dirty[i] < done) continue;
        uint64_t from = dirty[i], to = from + 1;
        while (from > done && joins(from - 1, from)) --from;
        while (to < table_.size() && joins(to - 1, to)) ++to;
        ok = replace(from, to - from, table_[from], error);
        done = to;
    }
    if (ok) return true;
    /* The table may be half written: fall back to everything unmapped. */
    std::string reset;
    if (replace(0, table_.size(), {}, reset)) {
        table_.assign(table_.size(), {});
        bindings_.assign(bindings_.size(), {});
    } else {
        error += "; reset failed: " + reset;
        /* Unknown table contents: nothing that was ever bound may be reused. */
        static auto *leaked = new std::vector<std::vector<SparseBinding>>();
        leaked->push_back(std::move(bindings));
    }
    return false;
}

bool SparsePages::close(std::string &error) {
    if (!submit_) return true;
    if (!issue(kAmdgpuVaOpClear, 0, 0, 0, table_.size(), error)) return false;
    submit_ = nullptr;
    bindings_.clear();
    table_.clear();
    return true;
}

SparseBinding SparsePages::binding(uint32_t tile) const {
    return tile < bindings_.size() ? bindings_[tile] : SparseBinding{};
}

uint64_t SparsePages::mapped_bytes() const {
    uint64_t bytes = 0;
    for (uint32_t t = 0; t < bindings_.size(); ++t)
        if (bindings_[t]) bytes += uint64_t{geometry_.heap_tiles(t)} * geometry_.page_bytes;
    return bytes;
}

} // namespace gm::native
