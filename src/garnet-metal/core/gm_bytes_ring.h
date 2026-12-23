/*
 * gm_bytes_ring.h - Per-command-buffer linear staging ring sub-allocator backed by
 * pooled HOST_VISIBLE | HOST_COHERENT Vulkan slab chunks.
 *
 * Eliminates per-draw vkCreateBuffer / vkAllocateMemory overhead for Metal
 * setVertexBytes:, setFragmentBytes:, and setBytes: calls with 256-byte offset
 * alignment, automatic chunk growth on overflow, and GPU-serial chunk retirement.
 */
#ifndef GARNET_METAL_CORE_GM_BYTES_RING_H
#define GARNET_METAL_CORE_GM_BYTES_RING_H

#include "gm_memory_pool.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GM_BYTES_RING_ALIGN               256u
#define GM_BYTES_RING_INLINE_MAX          4096u
#define GM_BYTES_RING_DEFAULT_CHUNK_BYTES (64ull * 1024ull)
#define GM_BYTES_RING_MAX_CHUNK_BYTES     (1024ull * 1024ull)
#define GM_BYTES_RING_DEFAULT_POOL_CAP    (16ull * 1024ull * 1024ull)
#define GM_BYTES_RING_INLINE_CHUNKS       4u

typedef void (*gm_bytes_chunk_tag_dtor_fn)(void *user_tag);

/* Pooled HOST_VISIBLE | HOST_COHERENT backing chunk shared across CBs by serial. */
typedef struct gm_bytes_chunk {
    VkBuffer                   vk_buf;
    gm_mem_alloc_t             mem;
    VkDeviceAddress            gpu_va;
    void                      *mapped;
    uint64_t                   size;
    uint64_t                   retire_serial;
    uint32_t                   chunk_id;
    void                      *user_tag;
    gm_bytes_chunk_tag_dtor_fn tag_dtor;
    struct gm_bytes_chunk     *next;
} gm_bytes_chunk_t;

/* Device-wide pool of reusable staging chunks (Lock Rank 4 -> calls Rank 5 pool_mu). */
typedef struct {
    gm_vk_device_t    *vkd;
    gm_memory_pool_t  *mem_pool;
    gm_mutex_t         mu; /* Rank 4 */
    uint64_t           default_chunk_bytes;
    uint64_t           max_cached_bytes;
    uint64_t           cached_bytes;
    uint32_t           next_chunk_id;
    gm_bytes_chunk_t  *free_list;
    gm_bytes_chunk_t  *retired_list;
    _Atomic uint64_t   chunks_created;
    _Atomic uint64_t   chunks_recycled;
    _Atomic uint64_t   chunks_destroyed;
    _Atomic uint64_t   bar0_flushes;
    bool               initialized;
} gm_bytes_pool_t;

/* Sub-allocated 256-byte-aligned slice inside an active chunk. */
typedef struct {
    gm_bytes_chunk_t *chunk;
    VkBuffer          vk_buf;
    VkDeviceAddress   gpu_va;
    uint64_t          offset;
    uint64_t          size;
    uint64_t          aligned_size;
    void             *mapped;
} gm_bytes_slice_t;

/* Per-command-buffer bump allocator owning 0..N leased chunks until CB retirement. */
typedef struct {
    gm_bytes_pool_t   *pool;
    gm_bytes_chunk_t  *cur_chunk;
    uint64_t           cur_offset;
    uint64_t           next_chunk_bytes;
    gm_bytes_chunk_t  *inline_chunks[GM_BYTES_RING_INLINE_CHUNKS];
    gm_bytes_chunk_t **heap_chunks;
    uint32_t           chunk_count;
    uint32_t           heap_cap;
    uint64_t           bytes_allocated;
    uint64_t           alloc_count;
    uint64_t           overflow_fallbacks;
    bool               bar0_dirty;
    void              *bar0_last_ptr;
    uint64_t           bar0_flush_count;
} gm_bytes_ring_t;

/* Device pool lifecycle. */
int  gm_bytes_pool_init(gm_bytes_pool_t *pool, gm_vk_device_t *vkd, gm_memory_pool_t *mem_pool,
                        uint64_t default_chunk_bytes, uint64_t max_cached_bytes);
void gm_bytes_pool_destroy(gm_bytes_pool_t *pool);

/* Reclaim retired chunks whose retire_serial <= completed_serial back into free_list. */
uint32_t gm_bytes_pool_reap(gm_bytes_pool_t *pool, uint64_t completed_serial);

/* Per-CB ring lifecycle. */
void gm_bytes_ring_init(gm_bytes_ring_t *ring, gm_bytes_pool_t *pool);

/* Sub-allocate and copy `len` bytes into the CB's linear staging ring (256-byte aligned).
 * Returns false (fail-closed) if len == 0, len > GM_BYTES_RING_INLINE_MAX, or chunk
 * allocation fails so the caller can fall back to a standalone buffer. */
bool gm_bytes_ring_alloc(gm_bytes_ring_t *ring,
                         const void *bytes,
                         uint64_t len,
                         uint64_t completed_serial,
                         gm_bytes_slice_t *out_slice);

/* Execute one unified sfence + 4-byte PCIe BAR0 readback drain if this ring wrote to
 * a device-local BAR0 OOM-spill chunk since the last flush. Returns true if flushed. */
bool gm_bytes_ring_flush_bar0_if_dirty(gm_bytes_ring_t *ring);

/* Return all chunks leased by this CB to the device pool stamped with `retire_serial`. */
void gm_bytes_ring_retire(gm_bytes_ring_t *ring, uint64_t retire_serial);

/* Reap completed chunks and destroy all idle chunks in free_list (for GTT OOM pressure). */
uint32_t gm_bytes_pool_drain_idle(gm_bytes_pool_t *pool, uint64_t completed_serial);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_BYTES_RING_H */
