/*
 * test-core-bytes-ring.c - Linux ASan+UBSan behavioral test suite for
 * core/gm_bytes_ring.{h,c}: 256-byte alignment, multi-chunk exponential growth,
 * GPU-serial retirement and reuse with zero extra VkBuffer allocations,
 * large-payload (> 4096 B) fail-closed fallback, tag_dtor cleanup, OOM handling,
 * and zero Vulkan handle leaks.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mock_vk_device.h"
#include "core/gm_bytes_ring.h"

static _Atomic uint32_t g_tag_dtor_calls = 0u;

static void test_tag_dtor(void *tag) {
    assert(tag != NULL);
    free(tag);
    atomic_fetch_add(&g_tag_dtor_calls, 1u);
}

static void test_alignment_growth_and_serial_reuse(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    gm_memory_pool_t mpool;
    gm_memory_pool_init(&mpool, &dev, 32ull << 20);

    gm_bytes_pool_t bpool;
    assert(gm_bytes_pool_init(&bpool, &dev, &mpool,
                              GM_BYTES_RING_DEFAULT_CHUNK_BYTES,
                              GM_BYTES_RING_DEFAULT_POOL_CAP) == 0);

    /* 1. CB #1: test 256-byte alignment across odd/edge sizes + exact payload copy. */
    gm_bytes_ring_t ring1;
    gm_bytes_ring_init(&ring1, &bpool);

    const uint64_t sizes[] = { 1u, 16u, 255u, 256u, 257u, 512u, 1023u, 4096u };
    uint8_t src[4096];
    uint64_t prev_end = 0ull;
    VkBuffer first_buf = VK_NULL_HANDLE;
    gm_bytes_chunk_t *first_chunk = NULL;

    for (size_t i = 0u; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        memset(src, (int)(0x30u + i), (size_t)sizes[i]);
        gm_bytes_slice_t sl;
        assert(gm_bytes_ring_alloc(&ring1, src, sizes[i], 0ull, &sl));
        assert(sl.vk_buf != VK_NULL_HANDLE);
        assert(sl.mapped != NULL);
        assert((sl.offset & (GM_BYTES_RING_ALIGN - 1u)) == 0ull);
        assert(sl.size == sizes[i]);
        assert(sl.aligned_size >= sizes[i]);
        assert((sl.aligned_size & (GM_BYTES_RING_ALIGN - 1u)) == 0ull);
        assert(memcmp(sl.mapped, src, (size_t)sizes[i]) == 0);
        if (first_buf == VK_NULL_HANDLE) {
            first_buf = sl.vk_buf;
            first_chunk = sl.chunk;
            first_chunk->user_tag = malloc(16u);
            assert(first_chunk->user_tag != NULL);
            first_chunk->tag_dtor = test_tag_dtor;
        } else {
            assert(sl.vk_buf == first_buf);
            assert(sl.offset == prev_end);
        }
        prev_end = sl.offset + sl.aligned_size;
    }
    assert(ring1.chunk_count == 1u);
    assert(atomic_load(&bpool.chunks_created) == 1ull);

    /* 2. Fail-closed fallback on length == 0, length > 4096, and null bytes. */
    gm_bytes_slice_t bad;
    assert(!gm_bytes_ring_alloc(&ring1, src, 0ull, 0ull, &bad));
    assert(!gm_bytes_ring_alloc(&ring1, NULL, 64ull, 0ull, &bad));
    uint8_t big[4097];
    memset(big, 0x77, sizeof(big));
    assert(!gm_bytes_ring_alloc(&ring1, big, sizeof(big), 0ull, &bad));
    assert(ring1.overflow_fallbacks >= 1ull);

    /* 3. Multi-chunk exponential overflow growth (64 KiB -> 128 KiB -> 256 KiB). */
    for (uint32_t i = 0u; i < 64u; ++i) {
        memset(src, (int)(i & 0xFFu), 4096u);
        gm_bytes_slice_t sl;
        assert(gm_bytes_ring_alloc(&ring1, src, 4096u, 0ull, &sl));
        assert((sl.offset & (GM_BYTES_RING_ALIGN - 1u)) == 0ull);
        assert(memcmp(sl.mapped, src, 4096u) == 0);
    }
    assert(ring1.chunk_count >= 3u);
    uint64_t created_after_cb1 = atomic_load(&bpool.chunks_created);
    assert(created_after_cb1 >= 3ull);

    /* 4. Retire CB #1 at GPU serial 10. Serial 9 MUST NOT reclaim chunks yet. */
    gm_bytes_ring_retire(&ring1, 10ull);
    assert(gm_bytes_pool_reap(&bpool, 9ull) == 0u);

    /* CB #2 at completed_serial == 9 must allocate a fresh chunk rather than reuse in-flight chunks. */
    gm_bytes_ring_t ring2;
    gm_bytes_ring_init(&ring2, &bpool);
    gm_bytes_slice_t s2;
    memset(src, 0x5Au, 256u);
    assert(gm_bytes_ring_alloc(&ring2, src, 256u, 9ull, &s2));
    assert(atomic_load(&bpool.chunks_created) == created_after_cb1 + 1ull);
    assert(atomic_load(&bpool.chunks_recycled) == 0ull);
    gm_bytes_ring_retire(&ring2, 11ull);

    /* 5. Once completed_serial reaches 11, CB #3 reuses pooled chunks with ZERO new vkCreateBuffer calls! */
    uint64_t created_before_cb3 = atomic_load(&bpool.chunks_created);
    gm_bytes_ring_t ring3;
    gm_bytes_ring_init(&ring3, &bpool);
    for (uint32_t i = 0u; i < 100u; ++i) {
        memset(src, (int)(0xA0u + (i & 0x1Fu)), 256u);
        gm_bytes_slice_t s3;
        assert(gm_bytes_ring_alloc(&ring3, src, 256u, 11ull, &s3));
        assert((s3.offset & (GM_BYTES_RING_ALIGN - 1u)) == 0ull);
        assert(memcmp(s3.mapped, src, 256u) == 0);
    }
    assert(atomic_load(&bpool.chunks_created) == created_before_cb3);
    assert(atomic_load(&bpool.chunks_recycled) >= 1ull);
    gm_bytes_ring_retire(&ring3, 12ull);

    /* 6. Tear down pool -> tag_dtor runs, zero Vulkan handle leaks. */
    atomic_store(&g_tag_dtor_calls, 0u);
    gm_bytes_pool_destroy(&bpool);
    assert(atomic_load(&g_tag_dtor_calls) == 1u);
    gm_memory_pool_destroy(&mpool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static VKAPI_ATTR VkResult VKAPI_CALL always_oom_alloc_mem(
    VkDevice d, const VkMemoryAllocateInfo *ai,
    const VkAllocationCallbacks *ac, VkDeviceMemory *out) {
    (void)d; (void)ai; (void)ac; (void)out;
    return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

static void test_oom_fallback_no_leaks(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t mpool;
    gm_memory_pool_init(&mpool, &dev, 8ull << 20);
    gm_bytes_pool_t bpool;
    assert(gm_bytes_pool_init(&bpool, &dev, &mpool, 64ull * 1024ull, 4ull << 20) == 0);

    dev.vk.allocate_memory = always_oom_alloc_mem;
    gm_bytes_ring_t ring;
    gm_bytes_ring_init(&ring, &bpool);
    uint8_t buf[128] = { 0x42 };
    gm_bytes_slice_t sl;
    assert(!gm_bytes_ring_alloc(&ring, buf, sizeof(buf), 0ull, &sl));
    assert(ring.overflow_fallbacks == 1ull);
    gm_bytes_ring_retire(&ring, 1ull);

    gm_bytes_pool_destroy(&bpool);
    gm_memory_pool_destroy(&mpool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_over_cap_retire_defers_vk_destroy_until_reap(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t mpool;
    gm_memory_pool_init(&mpool, &dev, 8ull << 20);

    /* Tight 64 KiB pool cap: multi-chunk CB exceeds cap when retired. */
    gm_bytes_pool_t bpool;
    assert(gm_bytes_pool_init(&bpool, &dev, &mpool, 64ull * 1024ull, 64ull * 1024ull) == 0);

    gm_bytes_ring_t ring;
    gm_bytes_ring_init(&ring, &bpool);
    uint8_t payload[4096];
    memset(payload, 0xCC, sizeof(payload));
    for (uint32_t i = 0u; i < 64u; ++i) {
        gm_bytes_slice_t sl;
        assert(gm_bytes_ring_alloc(&ring, payload, sizeof(payload), 0ull, &sl));
    }
    assert(ring.chunk_count >= 3u);
    uint32_t bufs_before_retire = mock_vk_live_count(&mv, 1u);
    assert(bufs_before_retire >= 3u);

    /* Retire at GPU serial 50 (in-flight): MUST NOT destroy any VkBuffer synchronously! */
    gm_bytes_ring_retire(&ring, 50ull);
    assert(atomic_load(&bpool.chunks_destroyed) == 0ull);
    assert(mock_vk_live_count(&mv, 1u) == bufs_before_retire);

    /* Reap at serial 49 (still in-flight): still 0 destroyed. */
    assert(gm_bytes_pool_reap(&bpool, 49ull) == 0u);
    assert(atomic_load(&bpool.chunks_destroyed) == 0ull);
    assert(mock_vk_live_count(&mv, 1u) == bufs_before_retire);

    /* Reap at serial 50 (GPU completed): excess chunks trimmed and VkBuffers destroyed now. */
    assert(gm_bytes_pool_reap(&bpool, 50ull) >= 3u);
    assert(atomic_load(&bpool.chunks_destroyed) >= 2ull);
    assert(bpool.cached_bytes <= bpool.max_cached_bytes);
    assert(mock_vk_live_count(&mv, 1u) < bufs_before_retire);

    gm_bytes_pool_destroy(&bpool);
    gm_memory_pool_destroy(&mpool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

typedef struct {
    gm_memory_pool_t *pool;
    uint64_t          pending_serial;
    bool              gpu_done;
    uint32_t          poll_calls;
} mock_azero_poll_ctx_t;

static void mock_azero_poll_cb(void *ctx) {
    mock_azero_poll_ctx_t *az = (mock_azero_poll_ctx_t *)ctx;
    /* Must never run while caller holds any ranked gm_mutex_t. */
    assert(gm_lock_tls()->depth == 0u);
    az->poll_calls++;
    if (az->gpu_done && az->pending_serial != 0ull) {
        uint64_t ser = az->pending_serial;
        az->pending_serial = 0ull;
        gm_memory_pool_complete_serial(az->pool, ser);
    }
}

static void test_async_zero_serial_poll_unsticks_bytes_ring_and_retired(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    gm_memory_pool_t mpool;
    gm_memory_pool_init(&mpool, &dev, 8ull << 20);
    gm_bytes_pool_t bpool;
    assert(gm_bytes_pool_init(&bpool, &dev, &mpool, 64ull * 1024ull, 4ull << 20) == 0);

    mock_azero_poll_ctx_t az = { .pool = &mpool };
    gm_memory_pool_set_poll_extra(&mpool, mock_azero_poll_cb, &az);

    /* Simulate a reused Private buffer queuing an async-zero serial that pins min_active_serial. */
    az.pending_serial = gm_memory_pool_next_serial(&mpool);
    assert(az.pending_serial == 1ull);

    /* Enqueue a deferred buffer retirement behind serial 2 (a subsequent Shared/bytes-ring CB). */
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4096u };
    VkBuffer deferred_buf = VK_NULL_HANDLE;
    assert(vk.create_buffer(dev.dev, &bci, NULL, &deferred_buf) == VK_SUCCESS);
    uint64_t cb1_ser = gm_memory_pool_next_serial(&mpool);
    assert(cb1_ser == 2ull);
    gm_memory_pool_defer_buffer(&mpool, deferred_buf, VK_NULL_HANDLE, 4096ull, 0u, false, cb1_ser);

    /* CB #1 uses bytes_ring and finishes before async-zero completes -> completed_serial stays 0. */
    gm_bytes_ring_t ring;
    gm_bytes_ring_init(&ring, &bpool);
    uint8_t payload[256];
    memset(payload, 0x7Au, sizeof(payload));
    gm_bytes_slice_t sl;
    assert(gm_bytes_ring_alloc(&ring, payload, sizeof(payload),
                               atomic_load(&mpool.completed_serial), &sl));
    gm_bytes_ring_retire(&ring, cb1_ser);
    gm_memory_pool_complete_serial(&mpool, cb1_ser);
    assert(atomic_load(&mpool.completed_serial) == 0ull);
    assert(mpool.nretired == 1u);

    /* Verify poll_extra_fn is suppressed when caller holds a ranked lock (no lock-order inversion). */
    az.gpu_done = true;
    uint32_t polls_before_locked = az.poll_calls;
    gm_mutex_lock(&dev.queue_mu);
    gm_memory_pool_reap(&mpool, 0ull, mv.mock_clock_ns);
    gm_mutex_unlock(&dev.queue_mu);
    assert(az.poll_calls == polls_before_locked);
    assert(atomic_load(&mpool.completed_serial) == 0ull);

    /* Run steady-state Shared + bytes_ring CBs with zero further Private allocs:
     * poll_extra_fn unsticks completed_serial immediately so chunks reuse and retired[] drains. */
    uint64_t created_after_warmup = 0ull;
    for (uint32_t iter = 0u; iter < 32u; ++iter) {
        uint64_t ser = gm_memory_pool_next_serial(&mpool);
        uint64_t done = atomic_load(&mpool.completed_serial);
        gm_bytes_ring_t r_iter;
        gm_bytes_ring_init(&r_iter, &bpool);
        assert(gm_bytes_ring_alloc(&r_iter, payload, sizeof(payload), done, &sl));
        gm_bytes_ring_retire(&r_iter, ser);
        gm_memory_pool_complete_serial(&mpool, ser);
        gm_memory_pool_reap(&mpool, 0ull, mv.mock_clock_ns);
        if (iter == 1u) {
            created_after_warmup = atomic_load(&bpool.chunks_created);
            assert(atomic_load(&mpool.completed_serial) >= ser);
            assert(mpool.nretired == 0u);
        }
    }
    assert(az.pending_serial == 0ull);
    assert(atomic_load(&mpool.completed_serial) == atomic_load(&mpool.submitted_serial));
    assert(atomic_load(&bpool.chunks_created) == created_after_warmup);
    assert(atomic_load(&bpool.chunks_recycled) >= 30ull);
    assert(mpool.nretired == 0u);

    /* gm_bytes_pool_drain_idle destroys completed free chunks while keeping zero leaks. */
    gm_bytes_pool_drain_idle(&bpool, atomic_load(&mpool.completed_serial));
    assert(bpool.free_list == NULL && bpool.cached_bytes == 0ull);

    gm_bytes_pool_destroy(&bpool);
    gm_memory_pool_destroy(&mpool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static PFN_vkAllocateMemory g_saved_alloc_mem = NULL;
static const VkPhysicalDeviceMemoryProperties *g_gtt_oom_mem_props = NULL;

static VKAPI_ATTR VkResult VKAPI_CALL gtt_only_oom_alloc_mem(
    VkDevice d, const VkMemoryAllocateInfo *ai,
    const VkAllocationCallbacks *ac, VkDeviceMemory *out) {
    if (ai && g_gtt_oom_mem_props &&
        ai->memoryTypeIndex < g_gtt_oom_mem_props->memoryTypeCount &&
        (g_gtt_oom_mem_props->memoryTypes[ai->memoryTypeIndex].propertyFlags &
         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) == 0u) {
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return g_saved_alloc_mem(d, ai, ac, out);
}

static void test_bar0_oom_spill_not_retained_and_gtt_recycle_cap(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.bar.full_bar);

    /* Separate GTT recycle cap defaults to 128 MiB when VRAM recycle cap is larger. */
    gm_memory_pool_t mpool;
    gm_memory_pool_init(&mpool, &dev, 256ull << 20);
    assert(mpool.recycle_cap_bytes == (256ull << 20));
    assert(mpool.gtt_recycle_cap_bytes == (128ull << 20));
    assert(GM_POOL_GTT_RECYCLE_CAP_DEFAULT == (128ull << 20));

    gm_bytes_pool_t bpool;
    assert(gm_bytes_pool_init(&bpool, &dev, &mpool, 64ull * 1024ull, 4ull << 20) == 0);

    /* Force GTT OOM while keeping Full-BAR DEVICE_LOCAL|HOST_VISIBLE available. */
    g_saved_alloc_mem = dev.vk.allocate_memory;
    g_gtt_oom_mem_props = &dev.mem_props;
    dev.vk.allocate_memory = gtt_only_oom_alloc_mem;

    uint8_t payload[256];
    memset(payload, 0x5Cu, sizeof(payload));
    gm_bytes_slice_t sl;
    uint64_t hic_before = atomic_load(&dev.hic_host_write_gen);

    /* 1. Idle return (retire_serial == 0): 100 writes to BAR0 spill chunk trigger 0 per-write
     *    PCIe drains and exactly 1 unified drain at flush/submit; chunk destroys immediately. */
    gm_bytes_ring_t ring_idle;
    gm_bytes_ring_init(&ring_idle, &bpool);
    void *last_bar0_ptr = NULL;
    for (uint32_t i = 0u; i < 100u; ++i) {
        payload[0] = (uint8_t)i;
        assert(gm_bytes_ring_alloc(&ring_idle, payload, sizeof(payload), 0ull, &sl));
        assert(sl.chunk != NULL && sl.chunk->mem.is_device_local);
        assert(memcmp(sl.mapped, payload, sizeof(payload)) == 0);
        last_bar0_ptr = sl.mapped;
    }
    assert(ring_idle.bar0_dirty);
    assert(ring_idle.bar0_last_ptr == last_bar0_ptr);
    assert(ring_idle.bar0_flush_count == 0ull);
    assert(atomic_load(&bpool.bar0_flushes) == 0ull);
    assert(atomic_load(&dev.hic_host_write_gen) == hic_before + 1ull);

    /* Unified submit-boundary drain executes exactly once; repeat flush is a no-op. */
    assert(gm_bytes_ring_flush_bar0_if_dirty(&ring_idle));
    assert(!ring_idle.bar0_dirty && ring_idle.bar0_last_ptr == NULL);
    assert(ring_idle.bar0_flush_count == 1ull);
    assert(atomic_load(&bpool.bar0_flushes) == 1ull);
    assert(atomic_load(&dev.hic_host_write_gen) == hic_before + 2ull);
    assert(!gm_bytes_ring_flush_bar0_if_dirty(&ring_idle));
    assert(ring_idle.bar0_flush_count == 1ull);
    assert(atomic_load(&bpool.bar0_flushes) == 1ull);

    /* Sub-4-byte BAR0 write (len == 1) still executes aligned 4-byte readback safely under ASan. */
    uint8_t tiny = 0xA5u;
    assert(gm_bytes_ring_alloc(&ring_idle, &tiny, 1ull, 0ull, &sl));
    assert(ring_idle.bar0_dirty && ring_idle.bar0_last_ptr == sl.mapped);
    assert(gm_bytes_ring_flush_bar0_if_dirty(&ring_idle));
    assert(!ring_idle.bar0_dirty && ring_idle.bar0_flush_count == 2ull);
    assert(atomic_load(&bpool.bar0_flushes) == 2ull);

    gm_bytes_ring_retire(&ring_idle, 0ull);
    assert(bpool.free_list == NULL && bpool.retired_list == NULL && bpool.cached_bytes == 0ull);

    /* 2. In-flight return (retire_serial > 0): stays on retired_list until GPU finishes,
     *    then reap destroys it rather than moving it into free_list. */
    gm_bytes_ring_t ring_gpu;
    gm_bytes_ring_init(&ring_gpu, &bpool);
    assert(gm_bytes_ring_alloc(&ring_gpu, payload, sizeof(payload), 0ull, &sl));
    assert(sl.chunk != NULL && sl.chunk->mem.is_device_local);
    assert(gm_bytes_ring_flush_bar0_if_dirty(&ring_gpu));
    assert(atomic_load(&bpool.bar0_flushes) == 3ull);
    gm_bytes_ring_retire(&ring_gpu, 5ull);
    assert(bpool.retired_list != NULL && bpool.free_list == NULL && bpool.cached_bytes > 0ull);
    assert(gm_bytes_pool_reap(&bpool, 4ull) == 0u);
    assert(bpool.retired_list != NULL);
    assert(gm_bytes_pool_reap(&bpool, 5ull) == 1u);
    assert(bpool.retired_list == NULL && bpool.free_list == NULL && bpool.cached_bytes == 0ull);

    /* 3. Once GTT pressure clears, subsequent CBs immediately allocate HOST_CACHED GTT again
     *    and never trigger BAR0 dirty state or PCIe drains. */
    dev.vk.allocate_memory = g_saved_alloc_mem;
    g_gtt_oom_mem_props = NULL;
    uint64_t hic_gtt = atomic_load(&dev.hic_host_write_gen);
    uint64_t flushes_gtt = atomic_load(&bpool.bar0_flushes);
    gm_bytes_ring_t ring_gtt;
    gm_bytes_ring_init(&ring_gtt, &bpool);
    assert(gm_bytes_ring_alloc(&ring_gtt, payload, sizeof(payload), 5ull, &sl));
    assert(sl.chunk != NULL && !sl.chunk->mem.is_device_local);
    assert(!ring_gtt.bar0_dirty && !gm_bytes_ring_flush_bar0_if_dirty(&ring_gtt));
    assert(atomic_load(&dev.hic_host_write_gen) == hic_gtt);
    assert(atomic_load(&bpool.bar0_flushes) == flushes_gtt);
    gm_bytes_ring_retire(&ring_gtt, 0ull);
    assert(bpool.free_list != NULL && bpool.cached_bytes > 0ull);

    gm_bytes_pool_destroy(&bpool);
    gm_memory_pool_destroy(&mpool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

int main(void) {
    test_alignment_growth_and_serial_reuse();
    test_oom_fallback_no_leaks();
    test_over_cap_retire_defers_vk_destroy_until_reap();
    test_async_zero_serial_poll_unsticks_bytes_ring_and_retired();
    test_bar0_oom_spill_not_retained_and_gtt_recycle_cap();
    printf("PASS test-core-bytes-ring\n");
    return 0;
}
