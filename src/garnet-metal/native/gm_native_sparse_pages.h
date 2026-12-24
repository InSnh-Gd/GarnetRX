// SPDX-License-Identifier: MIT
#pragma once

#include "gm_native_sparse_prt.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace gm::native {

/* Which 4 KiB GPU pages of a resource's VA range make up each sparse tile. */
struct SparseGeometry {
    static constexpr uint32_t kVmPage = 4096u;
    struct Level { uint32_t tiles_x = 0, tiles_y = 0, tiles_z = 0, first_tile = 0; };

    uint32_t page_bytes = 0;    /* sparse tile size */
    uint64_t va_bytes = 0;      /* whole reservation, 64 KiB aligned */
    uint32_t slices = 1;        /* array layers, cube faces included */
    uint32_t first_tail = 0;    /* level count when there is no mip tail */
    uint32_t tail_pages = 0;    /* heap tiles taken by one slice's mip tail */
    uint32_t regular_tiles = 0; /* per slice, outside the tail */
    std::vector<Level> levels;
    std::vector<uint32_t> first; /* per tile: start in `pages`, plus one end entry */
    std::vector<uint32_t> pages; /* 4 KiB page numbers relative to the VA base */

    uint32_t tiles_per_slice() const { return regular_tiles + (tail_pages ? 1u : 0u); }
    uint32_t tile_count() const { return slices * tiles_per_slice(); }
    uint32_t heap_tiles(uint32_t tile) const {
        return (first[tile + 1] - first[tile]) * kVmPage / page_bytes;
    }
    /* A level in the tail is addressed as the single tile (0,0,0). */
    bool tile(uint32_t level, uint32_t slice, uint32_t x, uint32_t y, uint32_t z, uint32_t &out) const;
};

/* Byte offset of an element; `z` is the depth plane of a 3D level or the array layer. */
using SparseAddress = std::function<bool(uint32_t level, uint32_t x, uint32_t y, uint32_t z, uint32_t sample,
                                         uint64_t &offset)>;

bool build_sparse_image_geometry(const SparseTextureLayout &layout, uint64_t surface_bytes,
                                 const SparseAddress &address, SparseGeometry &out, std::string &error);
bool build_sparse_buffer_geometry(uint64_t length, uint32_t page_bytes, SparseGeometry &out, std::string &error);

/* Physical memory behind one tile. `keep` owns whatever the pages came from. */
struct SparseBinding {
    uint32_t handle = 0;
    uint64_t offset = 0;
    std::shared_ptr<void> keep;
    explicit operator bool() const { return handle != 0; }
};

struct SparseChange {
    uint32_t tile = 0;
    SparseBinding binding; /* empty: unmap */
};

/* The page table of one sparse resource. The whole range is PRT from init to close, so an
 * unmapped tile reads zero and drops writes. Every change is a single REPLACE per run, so no
 * page is ever without a mapping, and each run is widened to its neighbours to keep the
 * kernel's mapping count at the number of physically contiguous pieces. */
class SparsePages {
public:
    using Submit = std::function<int(const NativeVmVaOp &)>; /* kmsro flags: kVmFlag* */

    ~SparsePages();
    bool init(SparseGeometry geometry, uint64_t va_base, Submit submit, std::string &error);
    bool apply(const std::vector<SparseChange> &changes, std::string &error);
    bool close(std::string &error);

    const SparseGeometry &geometry() const { return geometry_; }
    uint64_t va_base() const { return base_; }
    SparseBinding binding(uint32_t tile) const;
    uint64_t mapped_bytes() const;

private:
    struct Page {
        uint32_t handle = 0; /* 0: PRT */
        uint64_t offset = 0;
    };
    bool replace(uint64_t page, uint64_t count, const Page &first, std::string &error);
    bool issue(uint32_t operation, uint32_t handle, uint64_t offset, uint64_t page, uint64_t count,
               std::string &error);
    SparseGeometry geometry_;
    uint64_t base_ = 0;
    Submit submit_;
    std::vector<SparseBinding> bindings_;
    std::vector<Page> table_;
};

} // namespace gm::native
