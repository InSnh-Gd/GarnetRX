/*
 * test-host-memory.c - C11 behavioral tests for gm_memory_pool:
 * first-fit logical heap allocator (alloc/free/coalesce/maxAvailable/overflow),
 * slab sub-allocator (4 MiB VRAM / 1 MiB GTT / 256 KiB sub-max / 256 MiB recycle
 * cap / idle release / fence-gated retirement), NoCopy alignment & RO checks.
 */
#include "mock_vk_device.h"
#include "core/gm_memory_pool.h"
#include "core/gm_nocopy_bounds.h"

#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static void test_logical_heap_allocator(void) {
    gm_heap_alloc_t ha;
    gm_heap_alloc_init(&ha, 65536ull);

    uint64_t off1 = 0, id1 = 0, off2 = 0, id2 = 0, off3 = 0, id3 = 0;
    assert(gm_heap_alloc_ext(&ha, 4096u, 4096u, 256u, &off1, &id1));
    assert(off1 == 0u);
    assert(gm_heap_alloc_ext(&ha, 8192u, 8192u, 4096u, &off2, &id2));
    assert(off2 == 4096u);
    assert(gm_heap_alloc_ext(&ha, 4096u, 4096u, 256u, &off3, &id3));
    assert(off3 == 12288u);

    /* Free middle span and verify exact placement reuse and overlap rejection. */
    assert(gm_heap_alloc_free(&ha, id2));
    uint64_t id_at = 0;
    assert(!gm_heap_alloc_at(&ha, 2048u, 4096u, 4096u, 256u, &id_at)); /* Overlaps id1 */
    assert(gm_heap_alloc_at(&ha, 4096u, 4096u, 4096u, 4096u, &id_at));
    assert(gm_heap_alloc_max_avail(&ha, 4096u) == 65536u - 16384u);

    /* Overflow & invalid alignment rejection. */
    uint64_t sz = 0, al = 0;
    assert(!gm_heap_query_extent(UINT64_MAX - 8u, 4096u, 4096u, 0, 1u, &sz, &al));
    assert(!gm_heap_alloc_ext(&ha, 1024u, 1024u, 300u, &off1, &id1)); /* Non-pow2 align */

    gm_heap_alloc_destroy(&ha);
}

static void test_slab_suballoc_recycle_and_nocopy(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_bind_current(&mv);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, GM_POOL_RECYCLE_CAP_DEFAULT);

    int gtt_mt = gm_vk_find_mem_type(&dev.mem_props, UINT32_MAX,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                     VK_MEMORY_PROPERTY_HOST_CACHED_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    assert(gtt_mt >= 0);

    /* Sub-allocate <= 256 KiB from 1 MiB GTT slab; verify vram_alloc_total stays 0. */
    gm_mem_alloc_t a1, a2;
    assert(gm_memory_pool_alloc(&pool, (uint32_t)gtt_mt, 64ull << 10, 256u, true, true, true, &a1) == VK_SUCCESS);
    assert(gm_memory_pool_alloc(&pool, (uint32_t)gtt_mt, 64ull << 10, 256u, true, true, true, &a2) == VK_SUCCESS);
    assert(a1.pooled && a2.pooled && a1.mem == a2.mem && a1.offset != a2.offset);
    assert(atomic_load(&pool.vram_alloc_total) == 0u);

    gm_memory_pool_free(&pool, &a1, 1u);
    gm_memory_pool_free(&pool, &a2, 1u);

    /* Unmapped VRAM shares a slab up to 1 MiB; mapped memory of that size still gets its own block. */
    const int vram_mt = gm_vk_find_mem_type(&dev.mem_props, UINT32_MAX, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0u,
                                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    assert(vram_mt >= 0);
    gm_mem_alloc_t p1, p2, m1;
    assert(gm_memory_pool_alloc(&pool, (uint32_t)vram_mt, 1ull << 20, 256u, false, false, true, &p1) == VK_SUCCESS);
    assert(gm_memory_pool_alloc(&pool, (uint32_t)vram_mt, 1ull << 20, 256u, false, false, true, &p2) == VK_SUCCESS);
    assert(p1.pooled && p2.pooled && p1.mem == p2.mem);
    assert(p1.offset + p1.size <= p2.offset || p2.offset + p2.size <= p1.offset);
    assert(gm_memory_pool_alloc(&pool, (uint32_t)gtt_mt, 1ull << 20, 256u, true, true, true, &m1) == VK_SUCCESS);
    assert(!m1.pooled);
    gm_memory_pool_free(&pool, &p1, 1u);
    gm_memory_pool_free(&pool, &p2, 1u);
    gm_memory_pool_free(&pool, &m1, 1u);

    /* Idle release after serial completes and > 2.0 s passes frees empty slab cleanly. */
    gm_memory_pool_reap(&pool, 1u, mv.mock_clock_ns + GM_POOL_IDLE_RELEASE_NS + 1000ull);
    assert(mock_vk_live_count(&mv, 2u) == 0u);

    /* NoCopy alignment validation. */
    uint64_t aligned = 0u;
    assert(gm_nocopy_validate_import((const void *)(uintptr_t)0x10000u, 100u, 4096u, true, &aligned));
    assert(aligned == 4096u);
    assert(!gm_nocopy_validate_import((const void *)(uintptr_t)0x10004u, 100u, 4096u, false, &aligned));

    /* Purgeable state transitions (initial NonVolatile). */
    uint32_t ps = 0u;
    assert(gm_heap_set_purgeable(&ps, GM_PURGEABLE_VOLATILE) == GM_PURGEABLE_NON_VOLATILE);
    assert(gm_heap_set_purgeable(&ps, GM_PURGEABLE_KEEP_CURRENT) == GM_PURGEABLE_VOLATILE);

    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

typedef struct {
    const gm_vm_region_span_t *spans;
    size_t count;
} fake_vm_map_t;

static bool fake_vm_query(void *ctx, uint64_t query_addr, gm_vm_region_span_t *out_span) {
    const fake_vm_map_t *m = (const fake_vm_map_t *)ctx;
    for (size_t i = 0u; i < m->count; ++i) {
        const uint64_t s = m->spans[i].addr;
        const uint64_t e = s + m->spans[i].size;
        if (e > query_addr) {
            *out_span = m->spans[i];
            return true;
        }
    }
    return false;
}

static void test_nocopy_readable_extent_bounds(void) {
    /* 1. Plan decisions across full, partial, and unmapped extents. */
    gm_nocopy_bounds_t p_full_w = gm_nocopy_bounds_plan(8192u, 8192u, true);
    assert(p_full_w.fully_mapped && p_full_w.allow_host_import && !p_full_w.fail_closed);
    assert(p_full_w.copy_bytes == 8192u && p_full_w.zero_tail_bytes == 0u);

    gm_nocopy_bounds_t p_over_w = gm_nocopy_bounds_plan(8192u, 4096u, true);
    assert(!p_over_w.fully_mapped && !p_over_w.allow_host_import && p_over_w.fail_closed);
    assert(p_over_w.copy_bytes == 4096u && p_over_w.zero_tail_bytes == 4096u);

    gm_nocopy_bounds_t p_over_ro = gm_nocopy_bounds_plan(8192u, 4096u, false);
    assert(!p_over_ro.fully_mapped && !p_over_ro.allow_host_import && !p_over_ro.fail_closed);
    assert(p_over_ro.copy_bytes == 4096u && p_over_ro.zero_tail_bytes == 4096u);

    gm_nocopy_bounds_t p_unmapped_w = gm_nocopy_bounds_plan(4096u, 0u, true);
    assert(!p_unmapped_w.fully_mapped && !p_unmapped_w.allow_host_import && p_unmapped_w.fail_closed);
    gm_nocopy_bounds_t p_unmapped_ro = gm_nocopy_bounds_plan(4096u, 0u, false);
    assert(!p_unmapped_ro.fully_mapped && !p_unmapped_ro.allow_host_import && !p_unmapped_ro.fail_closed);
    assert(p_unmapped_ro.copy_bytes == 0u && p_unmapped_ro.zero_tail_bytes == 4096u);

    /* 2. Region walk across adjacent readable spans, PROT_NONE guard pages, and unmapped holes. */
    const gm_vm_region_span_t spans[] = {
        { 0x10000ull, 0x1000ull, true },
        { 0x11000ull, 0x1000ull, true },
        { 0x12000ull, 0x1000ull, false }, /* PROT_NONE guard page */
        { 0x14000ull, 0x1000ull, true },  /* separated by hole at 0x13000 */
    };
    fake_vm_map_t vm = { spans, sizeof(spans) / sizeof(spans[0]) };

    /* Full contiguous walk across two adjacent readable regions from mid-page offset. */
    assert(gm_vm_readable_extent_walk(0x10400ull, 0x1800ull, fake_vm_query, &vm) == 0x1800u);
    /* Over-length request hitting PROT_NONE guard stops at 0x12000 (0x1c00 bytes). */
    assert(gm_vm_readable_extent_walk(0x10400ull, 0x3000ull, fake_vm_query, &vm) == 0x1c00u);
    /* Starting at unmapped hole returns 0. */
    assert(gm_vm_readable_extent_walk(0x13000ull, 0x2000ull, fake_vm_query, &vm) == 0u);
    /* Starting at tail readable region stops at unmapped end. */
    assert(gm_vm_readable_extent_walk(0x14800ull, 0x2000ull, fake_vm_query, &vm) == 0x0800u);
    /* Overflow, zero length, and null query fail safely with 0. */
    assert(gm_vm_readable_extent_walk(UINT64_MAX - 16ull, 64u, fake_vm_query, &vm) == 0u);
    assert(gm_vm_readable_extent_walk(0x10000ull, 0u, fake_vm_query, &vm) == 0u);
    assert(gm_vm_readable_extent_walk(0x10000ull, 4096u, NULL, &vm) == 0u);

    /* 3. Live guard-page copy + zero-tail test: copying clamped extent never touches PROT_NONE tail. */
    const long pg_raw = sysconf(_SC_PAGESIZE);
    assert(pg_raw > 0);
    const size_t pg = (size_t)pg_raw;
    uint8_t *guarded = (uint8_t *)mmap(NULL, 2u * pg, PROT_READ | PROT_WRITE,
                                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(guarded != MAP_FAILED);
    memset(guarded, 0x5Au, pg);
    assert(mprotect(guarded + pg, pg, PROT_NONE) == 0);

    const gm_vm_region_span_t live_spans[] = {
        { (uint64_t)(uintptr_t)guarded, (uint64_t)pg, true },
        { (uint64_t)(uintptr_t)(guarded + pg), (uint64_t)pg, false },
    };
    fake_vm_map_t live_vm = { live_spans, 2u };
    const size_t req_len = 2u * pg;
    const size_t readable = gm_vm_readable_extent_walk((uint64_t)(uintptr_t)guarded, req_len,
                                                       fake_vm_query, &live_vm);
    assert(readable == pg);
    gm_nocopy_bounds_t ro_plan = gm_nocopy_bounds_plan(req_len, readable, false);
    assert(!ro_plan.allow_host_import && !ro_plan.fail_closed);
    assert(ro_plan.copy_bytes == pg && ro_plan.zero_tail_bytes == pg);

    uint8_t *dst = (uint8_t *)malloc(req_len);
    assert(dst != NULL);
    memset(dst, 0xCCu, req_len);
    memcpy(dst, guarded, ro_plan.copy_bytes);
    memset(dst + ro_plan.copy_bytes, 0, ro_plan.zero_tail_bytes);
    for (size_t i = 0u; i < pg; ++i) assert(dst[i] == 0x5Au);
    for (size_t i = pg; i < req_len; ++i) assert(dst[i] == 0x00u);

    free(dst);
    assert(munmap(guarded, 2u * pg) == 0);
}

typedef struct {
    uint32_t              level;
    gm_vm_recurse_entry_t entry;
} fake_submap_row_t;

typedef struct {
    const fake_submap_row_t *rows;
    size_t                   count;
    bool                     reset_depth_to_zero;
} fake_submap_vm_t;

/* Simulates XNU mach_vm_region_recurse: finds the first entry at *in_out_depth with
 * addr + size > *in_out_addr and overwrites *in_out_addr with entry.addr (submap_start
 * when is_submap is true). */
static bool fake_submap_step(void *ctx, uint64_t *in_out_addr,
                             uint32_t *in_out_depth,
                             gm_vm_recurse_entry_t *out_entry) {
    const fake_submap_vm_t *vm = (const fake_submap_vm_t *)ctx;
    const uint64_t q = *in_out_addr;
    const uint32_t d = *in_out_depth;
    for (size_t i = 0u; i < vm->count; ++i) {
        if (vm->rows[i].level != d) continue;
        const gm_vm_recurse_entry_t e = vm->rows[i].entry;
        if (e.size > 0u && e.addr + e.size > q) {
            *in_out_addr = e.addr;
            if (vm->reset_depth_to_zero) *in_out_depth = 0u;
            *out_entry = e;
            return true;
        }
    }
    return false;
}

static bool fake_submap_query_adapter(void *ctx, uint64_t query_addr,
                                      gm_vm_region_span_t *out_span) {
    gm_vm_recurse_entry_t leaf;
    if (!gm_vm_resolve_leaf_region(query_addr, 16u, fake_submap_step, ctx, &leaf)) {
        return false;
    }
    out_span->addr = leaf.addr;
    out_span->size = leaf.size;
    out_span->readable = leaf.readable;
    return true;
}

static void test_nocopy_submap_recursion_reset(void) {
    /* 1. 1-level dyld_shared_cache-style submap where depth=0 returns submap_start
     *    (0x7ff800000000) and depth=1 begins with a PROT_NONE guard region before
     *    the real R|X and R|W leaves covering query_addr. */
    const fake_submap_row_t rows[] = {
        /* depth 0: outer shared-cache submap + a 2-level nested submap */
        { 0u, { 0x7ff800000000ull, 0x40000000ull, false, false, true } },
        { 0u, { 0x7ff900000000ull, 0x10000000ull, false, false, true } },
        /* depth 1 inside 0x7ff800000000: PROT_NONE lead-in, R|X text/const, R|W data */
        { 1u, { 0x7ff800000000ull, 0x12f07000ull, false, false, false } },
        { 1u, { 0x7ff812f07000ull, 0x26bf4000ull, true,  false, false } },
        { 1u, { 0x7ff839afb000ull, 0x01000000ull, true,  true,  false } },
        /* depth 1 inside 0x7ff900000000: nested submap starting below target */
        { 1u, { 0x7ff900000000ull, 0x08000000ull, false, false, true } },
        /* depth 2 inside 0x7ff900000000: PROT_NONE lead-in + R|W leaf */
        { 2u, { 0x7ff900000000ull, 0x01000000ull, false, false, false } },
        { 2u, { 0x7ff901000000ull, 0x00200000ull, true,  true,  false } },
    };
    fake_submap_vm_t vm = { rows, sizeof(rows) / sizeof(rows[0]), false };

    /* 1a. Pointer mid-submap (exact dyld_shared_cache scenario): must reset cur=query_addr
     *     on depth++ so depth=1 finds 0x7ff812f07000..0x7ff839afb000 instead of 0x7ff800000000. */
    const uint64_t q_ro = 0x7ff81ffaf19full;
    gm_vm_recurse_entry_t leaf;
    assert(gm_vm_resolve_leaf_region(q_ro, 16u, fake_submap_step, &vm, &leaf));
    assert(leaf.addr == 0x7ff812f07000ull && leaf.size == 0x26bf4000ull);
    assert(leaf.readable && !leaf.writable && !leaf.is_submap);

    assert(gm_vm_readable_extent_walk(q_ro, 65536u, fake_submap_query_adapter, &vm) == 65536u);
    assert(gm_vm_range_is_readonly(q_ro, 65536u, 16u, fake_submap_step, &vm));

    /* 1b. Span crossing from R|X leaf into adjacent R|W leaf stays fully readable and RO. */
    const uint64_t q_cross = 0x7ff839afa000ull;
    assert(gm_vm_readable_extent_walk(q_cross, 0x2000u, fake_submap_query_adapter, &vm) == 0x2000u);
    assert(gm_vm_range_is_readonly(q_cross, 0x2000u, 16u, fake_submap_step, &vm));

    /* 1c. Writable leaf inside submap reports readable and NOT readonly. */
    const uint64_t q_rw = 0x7ff839afb100ull;
    assert(gm_vm_readable_extent_walk(q_rw, 4096u, fake_submap_query_adapter, &vm) == 4096u);
    assert(!gm_vm_range_is_readonly(q_rw, 4096u, 16u, fake_submap_step, &vm));

    /* 2. 2-level nested submap (depth 0 -> 1 -> 2) resolves leaf and extent cleanly. */
    const uint64_t q_nested = 0x7ff901050000ull;
    assert(gm_vm_resolve_leaf_region(q_nested, 16u, fake_submap_step, &vm, &leaf));
    assert(leaf.addr == 0x7ff901000000ull && leaf.size == 0x00200000ull && leaf.readable && leaf.writable);
    assert(gm_vm_readable_extent_walk(q_nested, 16384u, fake_submap_query_adapter, &vm) == 16384u);
    assert(!gm_vm_range_is_readonly(q_nested, 16384u, 16u, fake_submap_step, &vm));

    /* 3. Fail-closed cases: max_depth too shallow, unmapped gap, and hostile depth-resetting submap. */
    assert(!gm_vm_resolve_leaf_region(q_nested, 1u, fake_submap_step, &vm, &leaf));
    assert(!gm_vm_resolve_leaf_region(0x7ff850000000ull, 16u, fake_submap_step, &vm, &leaf));
    assert(gm_vm_readable_extent_walk(0x7ff800001000ull, 4096u, fake_submap_query_adapter, &vm) == 0u);

    fake_submap_vm_t loop_vm = { rows, 1u, true };
    assert(!gm_vm_resolve_leaf_region(q_ro, 4u, fake_submap_step, &loop_vm, &leaf));
}

int main(void) {
    test_logical_heap_allocator();
    test_slab_suballoc_recycle_and_nocopy();
    test_nocopy_readable_extent_bounds();
    test_nocopy_submap_recursion_reset();
    printf("PASS test-host-memory\n");
    return 0;
}
