// SPDX-License-Identifier: MIT
#pragma once

#import "gm_native_objc_heap.h"
#include "gm_native_sparse_pages.h"

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace gm::native {
struct NativeSparseVa;
struct NativeSurfaceLayout;
}

namespace gm::native::mtl {

/* One sparse texture (all its views) or sparse buffer: a VA reservation and its page table. */
struct SparseResource {
    std::shared_ptr<GarnetDeviceCore> core;
    std::mutex mutex;
    std::shared_ptr<const NativeSparseVa> va; /* outlives `pages` */
    SparsePages pages;
    SparseTextureLayout layout; /* textures only */

    uint32_t page_bytes() const { return pages.geometry().page_bytes; }
    uint32_t first_tail() const { return pages.geometry().first_tail; }
    uint64_t tail_bytes() const { return uint64_t{pages.geometry().tail_pages} * page_bytes(); }
    uint64_t mapped_bytes();
};

/* Page slots of an MTLHeapTypeSparse heap. Several tiles may name one slot. */
struct SparseHeapPool {
    std::mutex mutex;
    std::vector<uint32_t> refs;
};

/* MTLSparsePageSize (or a sparse heap page size in bytes) to bytes; 0 when unsupported. */
uint32_t sparse_page_bytes(NSInteger pageSize);

std::shared_ptr<SparseResource> make_sparse_texture(std::shared_ptr<GarnetDeviceCore> core,
                                                    const NativeTextureDesc &desc, uint32_t slices,
                                                    uint32_t pageBytes, NativeSurfaceLayout &surface,
                                                    std::string &error);
std::shared_ptr<SparseResource> make_sparse_buffer(std::shared_ptr<GarnetDeviceCore> core, uint64_t length,
                                                   uint32_t pageBytes, std::string &error);

struct SparseTileRequest {
    uint32_t tile = 0;
    bool map = false;
    bool explicit_offset = false; /* placement: the caller names the heap tiles */
    uint64_t heap_tile = 0;
};
/* Region in tiles; `heapTile` advances over the tiles when `heapTile` is non-null. */
bool append_sparse_region(const SparseResource &, MTLRegion region, NSUInteger level, NSUInteger slice, bool map,
                          uint64_t *_Nullable heapTile, std::vector<SparseTileRequest> &out);
bool append_sparse_range(const SparseResource &, NSRange tiles, bool map, uint64_t *_Nullable heapTile,
                         std::vector<SparseTileRequest> &out);
/* The caller has retired the GPU work that must see the old mapping. */
NSError *_Nullable update_sparse_tiles(SparseResource &, GarnetNativeHeap *_Nullable heap,
                                       const std::vector<SparseTileRequest> &requests);
/* Gives each destination tile the memory (or lack of it) of the source tile beside it. */
NSError *_Nullable copy_sparse_tiles(SparseResource &source, const std::vector<SparseTileRequest> &from,
                                     SparseResource &destination, const std::vector<SparseTileRequest> &to);
/* Blocks until everything `queue` has submitted is done. */
NSError *_Nullable wait_queue_idle(GarnetDeviceCore &, GarnetNativeCommandQueue *queue);

} // namespace gm::native::mtl
