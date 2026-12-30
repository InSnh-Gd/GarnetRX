/*
 * test-core-memory-managed.c - Linux ASan+UBSan Mock-VkDevice suite for
 * core/gm_memory_pool.c + core/gm_managed_lifecycle.c:
 * dedicated vram_alloc_total isolation, 8/16 GiB headroom caps, internal vs 6-site
 * external BDA pinning, monotonic backing_gen, immutable contents & full-usage GTT
 * shadow across promote->demote->repromote, 3 adaptive promotion triggers, 85%/70%
 * hysteresis demotion (Pass 1 clean, Pass 2 dirty sync, cooldown, OOM emergency),
 * kill-switches, and MTLHeapTypeAutomatic Private VRAM vs Shared/Managed GTT routing.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mock_vk_device.h"
#include "core/gm_command_sched.h"
#include "core/gm_managed_lifecycle.h"

static int g_sync_copy_calls = 0;
static VkResult mock_sync_copy(void *ctx, gm_managed_buf_t *buf) {
    (void)ctx;
    assert(buf && buf->managed_dual && buf->vram_dirty_for_host);
    g_sync_copy_calls++;
    return VK_SUCCESS;
}

static void test_vram_counter_isolation_and_heap_placement(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 64ull << 20);

    /* Private automatic heap routes strictly to DEVICE_LOCAL VRAM. */
    gm_heap_placement_t priv = gm_heap_plan_placement(&dev, GM_STORAGE_PRIVATE, GM_HEAP_AUTOMATIC, 100000ull);
    assert(priv.valid && priv.use_device_local_vram && priv.use_single_slab && !priv.host_visible);
    assert((priv.rounded_size % GM_HEAP_SIZE_QUANTUM) == 0ull);

    /* Shared & Managed automatic heaps route strictly to cached GTT (NOT DEVICE_LOCAL WC VRAM). */
    gm_heap_placement_t sh = gm_heap_plan_placement(&dev, GM_STORAGE_SHARED, GM_HEAP_AUTOMATIC, 100000ull);
    assert(sh.valid && !sh.use_device_local_vram && sh.host_visible);
    gm_heap_placement_t mg = gm_heap_plan_placement(&dev, GM_STORAGE_MANAGED, GM_HEAP_AUTOMATIC, 100000ull);
    assert(mg.valid && !mg.use_device_local_vram && mg.host_visible);

    /* Memoryless rejected; placement/automatic offset rules enforced. */
    assert(!gm_heap_plan_placement(&dev, GM_STORAGE_MEMORYLESS, GM_HEAP_AUTOMATIC, 65536ull).valid);
    assert(gm_heap_validate_subresource(GM_HEAP_PLACEMENT, GM_STORAGE_PRIVATE, GM_STORAGE_PRIVATE, true, false));
    assert(!gm_heap_validate_subresource(GM_HEAP_PLACEMENT, GM_STORAGE_PRIVATE, GM_STORAGE_PRIVATE, false, false));
    assert(!gm_heap_validate_subresource(GM_HEAP_AUTOMATIC, GM_STORAGE_PRIVATE, GM_STORAGE_PRIVATE, true, false));
    assert(!gm_heap_validate_subresource(GM_HEAP_AUTOMATIC, GM_STORAGE_PRIVATE, GM_STORAGE_SHARED, false, false));

    /* Allocate GTT (type 2): MUST NOT increment vram_alloc_total. */
    gm_mem_alloc_t gtt_a;
    assert(gm_memory_pool_alloc(&pool, 2u, 1ull << 20, 256u, true, true, false, &gtt_a) == VK_SUCCESS);
    assert(!gtt_a.is_device_local);
    assert(atomic_load(&pool.vram_alloc_total) == 0ull);

    /* Allocate VRAM (type 0): MUST increment vram_alloc_total. */
    gm_mem_alloc_t vram_a;
    assert(gm_memory_pool_alloc(&pool, 0u, 2ull << 20, 256u, false, false, false, &vram_a) == VK_SUCCESS);
    assert(vram_a.is_device_local);
    assert(atomic_load(&pool.vram_alloc_total) == (2ull << 20));

    gm_memory_pool_free(&pool, &gtt_a, 0ull);
    gm_memory_pool_free(&pool, &vram_a, 0ull);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_managed_adaptive_promotion_bda_and_hysteresis(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_set_env(&mv, "GARNET_MANAGED_ADAPTIVE", "1");
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 64ull << 20);

    /* Working set = 8 GiB -> usable = 6 GiB -> 85% high = 5.1 GiB, 70% low = 4.2 GiB. */
    const uint64_t ws8 = 8ull << 30;
    assert(gm_managed_usable_vram(ws8) == (6ull << 30));
    assert(gm_managed_high_watermark(ws8) > gm_managed_low_watermark(ws8));

    gm_managed_mgr_t mgr;
    gm_managed_mgr_init(&mgr, &dev, &pool, ws8);

    /* Trigger 1: clean zero-DMA buffer promotes on GPU touch #1; contents pointer stays immutable. */
    gm_managed_buf_t b1;
    assert(gm_managed_buf_create(&mgr, 256ull << 10, false, NULL, &b1) == VK_SUCCESS);
    void *orig_contents = b1.contents;
    assert(orig_contents != NULL && !b1.managed_dual && atomic_load(&b1.backing_gen) == 1u);

    /* Internal VA lookup NEVER pins bda_pinned. */
    VkDeviceAddress va_before = gm_managed_internal_va(&b1);
    assert(va_before != 0ull && !atomic_load(&b1.bda_pinned));

    assert(gm_managed_on_pre_encode_touch(&mgr, &b1, false, false, mv.mock_clock_ns) == GM_PROMOTE_CLEAN_ZERO_DMA);
    assert(b1.managed_dual && b1.contents == orig_contents && atomic_load(&b1.backing_gen) == 2u);

    /* Trigger 2: host-dirty buffer stays in GTT on touch #1, promotes on touch #2. */
    gm_managed_buf_t b2;
    uint8_t init_bytes[128];
    memset(init_bytes, 0x5A, sizeof(init_bytes));
    assert(gm_managed_buf_create(&mgr, 128ull << 10, true, NULL, &b2) == VK_SUCCESS);
    assert(!b2.managed_dual);
    assert(gm_managed_on_pre_encode_touch(&mgr, &b2, false, false, mv.mock_clock_ns) == GM_PROMOTE_NONE);
    assert(!b2.managed_dual);
    assert(gm_managed_on_pre_encode_touch(&mgr, &b2, false, false, mv.mock_clock_ns) == GM_PROMOTE_MULTI_OR_WRITE);
    assert(b2.managed_dual && atomic_load(&b2.backing_gen) == 2u);

    /* Trigger 3: over-buffer optimal texture wrap promotes immediately on pass 1. */
    gm_managed_buf_t b3;
    assert(gm_managed_buf_create(&mgr, 128ull << 10, true, NULL, &b3) == VK_SUCCESS);
    assert(gm_managed_on_pre_encode_touch(&mgr, &b3, false, true, mv.mock_clock_ns) == GM_PROMOTE_OPTIMAL_TEX_WRAP);
    assert(b3.managed_dual);

    /* External BDA pinning across all 6 sites prevents future demotion. */
    gm_managed_buf_t b_pin;
    assert(gm_managed_buf_create(&mgr, 128ull << 10, false, NULL, &b_pin) == VK_SUCCESS);
    VkDeviceAddress pinned_va = gm_managed_pin_bda(&mgr, &b_pin, GM_BDA_PIN_GPU_ADDRESS);
    assert(pinned_va != 0ull && atomic_load(&b_pin.bda_pinned) && b_pin.managed_dual);
    assert(gm_managed_demote_to_gtt(&mgr, &b_pin, 0ull, mv.mock_clock_ns, mock_sync_copy, NULL) == VK_ERROR_NOT_PERMITTED_KHR);

    /* Pre-encode boundary: forbid promotion/demotion while in_encode_segment == true. */
    b1.in_encode_segment = true;
    assert(gm_managed_demote_to_gtt(&mgr, &b1, 0ull, mv.mock_clock_ns, mock_sync_copy, NULL) == VK_ERROR_NOT_PERMITTED_KHR);
    b1.in_encode_segment = false;

    /* 85%/70% Hysteresis sweep: push vram_alloc_total above 85% high watermark.
     * Drain b2's initial promotion upload first (simulating the GPU pass that uploaded & wrote b2);
     * buffers with unflushed host dirty ranges MUST NOT be demoted (prevents overwriting host writes). */
    assert(b2.dirty.count > 0u);
    assert(gm_managed_demote_to_gtt(&mgr, &b2, 0ull, mv.mock_clock_ns, mock_sync_copy, NULL) == VK_ERROR_NOT_PERMITTED_KHR);
    garnet_managed_range_t drained[4];
    assert(gm_managed_drain_buf_dirty(&mgr, &b2, drained, 4u) > 0u);
    b2.vram_dirty_for_host = true; /* Pass 2 dirty sync candidate */
    atomic_store(&b3.last_use_serial, 99ull); /* In-flight: MUST be skipped when completed=10 */
    uint64_t high_wm = gm_managed_high_watermark(ws8);
    gm_memory_pool_account_vram(&pool, (int64_t)high_wm);

    /* Advance clock by 2.5 s so b1 (clean) and b2 (dirty) exceed 2.0 s idle threshold. */
    mv.mock_clock_ns += UINT64_C(2500000000);
    g_sync_copy_calls = 0;
    uint32_t dem = gm_managed_sweep_demote(&mgr, 10ull, mv.mock_clock_ns, false, mock_sync_copy, NULL);
    assert(dem >= 2u);
    assert(!b1.managed_dual && b1.contents == orig_contents && atomic_load(&b1.backing_gen) == 3u);
    assert(!b2.managed_dual && g_sync_copy_calls == 1);
    assert(b3.managed_dual);    /* Skipped: in-flight */
    assert(b_pin.managed_dual); /* Skipped: BDA pinned */

    /* Anti-thrash cooldown: immediate re-promotion within 1.0 s rejected. */
    gm_memory_pool_account_vram(&pool, -(int64_t)high_wm);
    assert(gm_managed_promote_vram(&mgr, &b1, mv.mock_clock_ns + UINT64_C(500000000)) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
    mv.mock_clock_ns += UINT64_C(1500000000);
    assert(gm_managed_promote_vram(&mgr, &b1, mv.mock_clock_ns) == VK_SUCCESS);
    assert(b1.managed_dual && b1.contents == orig_contents && atomic_load(&b1.backing_gen) == 4u);

    gm_managed_buf_destroy(&mgr, &b1, 0ull);
    gm_managed_buf_destroy(&mgr, &b2, 0ull);
    gm_managed_buf_destroy(&mgr, &b3, 0ull);
    gm_managed_buf_destroy(&mgr, &b_pin, 0ull);
    gm_managed_mgr_destroy(&mgr);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_managed_background_clean_only_sweep(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 64ull << 20);
    gm_managed_mgr_t mgr;
    gm_managed_mgr_init(&mgr, &dev, &pool, 8ull << 30);

    gm_managed_buf_t b_clean, b_dirty;
    assert(gm_managed_buf_create(&mgr, 256ull << 10, false, NULL, &b_clean) == VK_SUCCESS);
    assert(gm_managed_buf_create(&mgr, 256ull << 10, false, NULL, &b_dirty) == VK_SUCCESS);
    assert(gm_managed_promote_vram(&mgr, &b_clean, mv.mock_clock_ns) == VK_SUCCESS);
    assert(gm_managed_promote_vram(&mgr, &b_dirty, mv.mock_clock_ns) == VK_SUCCESS);
    b_dirty.vram_dirty_for_host = true;

    /* Below high watermark and non-emergency: no-op. */
    mv.mock_clock_ns += UINT64_C(300000000);
    assert(gm_managed_sweep_demote(&mgr, 10ull, mv.mock_clock_ns, false, NULL, NULL) == 0u);
    assert(b_clean.managed_dual && b_dirty.managed_dual);

    /* Emergency / CRITICAL pressure with NULL sync_fn: demotes clean >=250ms idle buffer only. */
    assert(gm_managed_sweep_demote(&mgr, 10ull, mv.mock_clock_ns, true, NULL, NULL) == 1u);
    assert(!b_clean.managed_dual && b_clean.active_buf == b_clean.shadow_buf);
    assert(b_dirty.managed_dual);

    gm_managed_buf_destroy(&mgr, &b_clean, 0ull);
    gm_managed_buf_destroy(&mgr, &b_dirty, 0ull);
    gm_managed_mgr_destroy(&mgr);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_managed_killswitches(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_set_env(&mv, "GARNET_MANAGED_DUALCOPY", "0");
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 64ull << 20);
    gm_managed_mgr_t mgr;
    gm_managed_mgr_init(&mgr, &dev, &pool, 8ull << 30);
    assert(!mgr.dualcopy_enabled);

    /* 256 KiB Managed buffer suballocates from a GTT slab and reuses the same slab on free. */
    gm_managed_buf_t b;
    assert(gm_managed_buf_create(&mgr, 256ull << 10, false, NULL, &b) == VK_SUCCESS);
    assert(gm_managed_on_pre_encode_touch(&mgr, &b, true, true, mv.mock_clock_ns) == GM_PROMOTE_NONE);
    assert(!b.managed_dual && b.shadow_mem.pooled);
    VkDeviceMemory first_slab_mem = b.shadow_mem.mem;
    gm_managed_buf_destroy(&mgr, &b, 0ull);

    gm_managed_buf_t b2;
    assert(gm_managed_buf_create(&mgr, 256ull << 10, false, NULL, &b2) == VK_SUCCESS);
    assert(b2.shadow_mem.pooled && b2.shadow_mem.mem == first_slab_mem && b2.contents != NULL);
    gm_managed_buf_destroy(&mgr, &b2, 0ull);

    /* 512 KiB Managed buffer (> 256 KiB slab cap) uses standalone GTT memory and recycles cleanly. */
    gm_managed_buf_t b3;
    assert(gm_managed_buf_create(&mgr, 512ull << 10, false, NULL, &b3) == VK_SUCCESS);
    assert(!b3.shadow_mem.pooled);
    VkDeviceMemory first_shadow_mem = b3.shadow_mem.mem;
    gm_managed_buf_destroy(&mgr, &b3, 0ull);
    assert(pool.nrecycled == 1u);

    gm_managed_buf_t b4;
    assert(gm_managed_buf_create(&mgr, 512ull << 10, false, NULL, &b4) == VK_SUCCESS);
    assert(b4.shadow_mem.mem == first_shadow_mem && b4.contents != NULL);
    gm_managed_buf_destroy(&mgr, &b4, 0ull);
    gm_managed_mgr_destroy(&mgr);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_shared_vram_large_buffer_and_oom_fallback(void) {
    /* Validates P1 fix: on Full-BAR with GARNET_SHARED_VRAM=1, >64 MiB Shared buffers
     * (e.g. 131 MiB lm_head) try DEVICE_LOCAL|HOST_VISIBLE BAR0 VRAM first and fall back
     * to cached GTT only on VK_ERROR_OUT_OF_DEVICE_MEMORY; default (0) and Small-BAR stay GTT. */
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mv.vram_heap_bytes = 16ull << 30;
    mv.bar0_bytes = 16ull << 30;
    mock_vk_set_env(&mv, "GARNET_SHARED_VRAM", "1");
    mock_vk_bind_current(&mv);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.bar.full_bar && dev.bar.shared_vram_opt_in);

    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 64ull << 20);

    const uint64_t lm_head_bytes = 131ull << 20; /* > 64 MiB */

    /* Default force_shared_vram=false keeps host-import GTT. */
    gm_shared_buf_plan_t def_plan = gm_buffer_plan_shared_placement(
        &dev, 0ull, false, GM_STORAGE_SHARED, lm_head_bytes, false);
    assert(def_plan.strategy == GM_BUF_PLACE_HOST_IMPORT_GTT);

    /* Opt-in GARNET_SHARED_VRAM=1 on Full-BAR plans BAR0 VRAM first. */
    gm_shared_buf_plan_t opt_plan = gm_buffer_plan_shared_placement(
        &dev, 0ull, false, GM_STORAGE_SHARED, lm_head_bytes, true);
    assert(opt_plan.strategy == GM_BUF_PLACE_VRAM_HOST_FIRST && opt_plan.allow_oom_fallback);

    /* Scaled single-buffer cap: on 16 GiB VRAM cap is 8 GiB (so 5 GiB fits, 9 GiB falls back);
     * on 32 GiB R9700 cap is 16 GiB (so 12 GiB fits, 17 GiB falls back). */
    gm_shared_buf_plan_t mid_plan = gm_buffer_plan_shared_placement(
        &dev, 0ull, false, GM_STORAGE_SHARED, (5ull << 30), true);
    assert(mid_plan.strategy == GM_BUF_PLACE_VRAM_HOST_FIRST);
    gm_shared_buf_plan_t huge_plan = gm_buffer_plan_shared_placement(
        &dev, 0ull, false, GM_STORAGE_SHARED, (9ull << 30), true);
    assert(huge_plan.strategy == GM_BUF_PLACE_HOST_IMPORT_GTT);

    /* 32 GiB R9700: 12 GiB tensor fits in Full-BAR Shared VRAM; 17 GiB falls back to GTT. */
    dev.bar.vram_bytes = 32ull << 30;
    dev.bar.bar0_bytes = 32ull << 30;
    gm_shared_buf_plan_t r9700_ok = gm_buffer_plan_shared_placement(
        &dev, 0ull, false, GM_STORAGE_SHARED, (12ull << 30), true);
    assert(r9700_ok.strategy == GM_BUF_PLACE_VRAM_HOST_FIRST);
    gm_shared_buf_plan_t r9700_over = gm_buffer_plan_shared_placement(
        &dev, 0ull, false, GM_STORAGE_SHARED, (17ull << 30), true);
    assert(r9700_over.strategy == GM_BUF_PLACE_HOST_IMPORT_GTT);
    dev.bar.vram_bytes = 16ull << 30;
    dev.bar.bar0_bytes = 16ull << 30;

    /* Live allocation succeeds in DEVICE_LOCAL BAR0 VRAM. */
    gm_mem_alloc_t a1;
    bool fell_back = false;
    assert(gm_memory_pool_alloc_shared_buffer(&pool, false, GM_STORAGE_SHARED,
                                              lm_head_bytes, 4096ull, true,
                                              &a1, &fell_back) == VK_SUCCESS);
    assert(a1.is_device_local && !fell_back);
    gm_memory_pool_free(&pool, &a1, 0ull);

    /* Inject OOM on first allocateMemory -> gracefully falls back to cached GTT. */
    mv.inject_oom_countdown = 1;
    gm_mem_alloc_t a2;
    assert(gm_memory_pool_alloc_shared_buffer(&pool, false, GM_STORAGE_SHARED,
                                              lm_head_bytes, 4096ull, true,
                                              &a2, &fell_back) == VK_SUCCESS);
    assert(!a2.is_device_local && fell_back);
    gm_memory_pool_free(&pool, &a2, 0ull);

    /* Bidirectional OOM spill: GTT primary (<1.5 MiB) spills to BAR0 VRAM when GTT returns OOM. */
    mv.inject_oom_countdown = 1;
    gm_mem_alloc_t a_spill;
    fell_back = false;
    assert(gm_memory_pool_alloc_shared_buffer_mode(&pool, UINT32_MAX, true, GM_STORAGE_SHARED,
                                                   (1ull << 20), 4096ull, GM_SHARED_VRAM_AUTO,
                                                   false, &a_spill, &fell_back) == VK_SUCCESS);
    assert(a_spill.is_device_local && fell_back);
    gm_memory_pool_free(&pool, &a_spill, 0ull);

    /* Tiered auto mode on Full-BAR: <1.5 MiB stays GTT, >=1.5 MiB (incl. 2 MiB & in_heap) prefers BAR0 VRAM. */
    gm_shared_buf_plan_t small_auto = gm_buffer_plan_shared_placement_mode(
        &dev, 0ull, UINT32_MAX, false, GM_STORAGE_SHARED, (1ull << 20), GM_SHARED_VRAM_AUTO);
    assert(small_auto.strategy == GM_BUF_PLACE_POOL_GTT && small_auto.allow_oom_fallback &&
           small_auto.vram_host_mem_type >= 0);
    gm_shared_buf_plan_t two_mib_auto = gm_buffer_plan_shared_placement_mode(
        &dev, 0ull, UINT32_MAX, false, GM_STORAGE_SHARED, (2ull << 20), GM_SHARED_VRAM_AUTO);
    assert(two_mib_auto.strategy == GM_BUF_PLACE_VRAM_HOST_FIRST && two_mib_auto.allow_oom_fallback);
    gm_shared_buf_plan_t large_heap_auto = gm_buffer_plan_shared_placement_mode(
        &dev, 0ull, UINT32_MAX, true, GM_STORAGE_SHARED, (485ull << 20), GM_SHARED_VRAM_AUTO);
    assert(large_heap_auto.strategy == GM_BUF_PLACE_VRAM_HOST_FIRST && large_heap_auto.allow_oom_fallback);

    /* Hard GARNET_SHARED_VRAM=0 kill-switch (FORCE_OFF): zero BAR0 spill on both buffers and heaps. */
    gm_shared_buf_plan_t off_plan = gm_buffer_plan_shared_placement_mode(
        &dev, 0ull, UINT32_MAX, false, GM_STORAGE_SHARED, (2ull << 20), GM_SHARED_VRAM_FORCE_OFF);
    assert(off_plan.strategy == GM_BUF_PLACE_POOL_GTT && !off_plan.allow_oom_fallback &&
           off_plan.vram_host_mem_type < 0);
    dev.bar.shared_vram_mode = GM_SHARED_VRAM_FORCE_OFF;
    gm_heap_placement_t hp_off = gm_heap_plan_placement(&dev, GM_STORAGE_SHARED, GM_HEAP_AUTOMATIC, 64ull << 20);
    assert(hp_off.valid && !hp_off.use_device_local_vram && hp_off.fallback_mem_type < 0);

    /* Large Shared MTLHeap prefers BAR0 VRAM in auto mode with GTT fallback, bounded by 90% budget & single_cap. */
    dev.bar.shared_vram_mode = GM_SHARED_VRAM_AUTO;
    gm_heap_placement_t hp_large = gm_heap_plan_placement(&dev, GM_STORAGE_SHARED, GM_HEAP_AUTOMATIC, 64ull << 20);
    assert(hp_large.valid && hp_large.use_device_local_vram && hp_large.fallback_mem_type >= 0);
    gm_heap_placement_t hp_small = gm_heap_plan_placement(&dev, GM_STORAGE_SHARED, GM_HEAP_AUTOMATIC, 1ull << 20);
    assert(hp_small.valid && !hp_small.use_device_local_vram && hp_small.fallback_mem_type >= 0);
    gm_heap_placement_t hp_2m = gm_heap_plan_placement(&dev, GM_STORAGE_SHARED, GM_HEAP_AUTOMATIC, 2ull << 20);
    assert(hp_2m.valid && hp_2m.use_device_local_vram && hp_2m.fallback_mem_type >= 0);
    /* Over 90% VRAM budget (16 GiB * 0.9 = 14.4 GiB): neither primary nor fallback targets BAR0 VRAM. */
    gm_heap_placement_t hp_over_budget = gm_heap_plan_placement_budgeted(
        &dev, (14ull << 30) + (512ull << 20), GM_STORAGE_SHARED, GM_HEAP_AUTOMATIC, 64ull << 20);
    assert(hp_over_budget.valid && !hp_over_budget.use_device_local_vram && hp_over_budget.fallback_mem_type < 0);
    /* Over single_cap (8 GiB on 16 GiB VRAM): stays GTT with no BAR0 fallback. */
    gm_heap_placement_t hp_over_cap = gm_heap_plan_placement_budgeted(
        &dev, 0ull, GM_STORAGE_SHARED, GM_HEAP_AUTOMATIC, 9ull << 30);
    assert(hp_over_cap.valid && !hp_over_cap.use_device_local_vram && hp_over_cap.fallback_mem_type < 0);

    dev.is_ws = true;
    gm_shared_buf_plan_t ws_auto = gm_buffer_plan_shared_placement_mode(
        &dev, 0ull, UINT32_MAX, false, GM_STORAGE_SHARED, (485ull << 20), GM_SHARED_VRAM_AUTO);
    assert(ws_auto.strategy == GM_BUF_PLACE_HOST_IMPORT_GTT && !ws_auto.allow_oom_fallback);
    gm_heap_placement_t hp_ws = gm_heap_plan_placement(&dev, GM_STORAGE_SHARED, GM_HEAP_AUTOMATIC, 64ull << 20);
    assert(hp_ws.valid && !hp_ws.use_device_local_vram && hp_ws.fallback_mem_type < 0);
    dev.is_ws = false;

    /* Internal CPU-readback/staging buffers (RDNA4_OPT_HOST_CACHED -> GM_SHARED_VRAM_FORCE_OFF)
     * must stay strictly in HOST_CACHED GTT even for >= 1536 KiB (e.g. 7860 KiB writeback) under
     * both AUTO and FORCE_ON device policies, while user >= 1536 KiB Shared buffers still land in
     * BAR0 VRAM. */
    {
        const uint64_t staging_bytes = 7860ull << 10;
        const gm_shared_vram_mode_t saved_mode = dev.bar.shared_vram_mode;
        const gm_shared_vram_mode_t dev_modes[2] = { GM_SHARED_VRAM_AUTO, GM_SHARED_VRAM_FORCE_ON };
        for (size_t mi = 0u; mi < 2u; ++mi) {
            dev.bar.shared_vram_mode = dev_modes[mi];
            uint64_t vram_before = atomic_load(&pool.vram_alloc_total);
            gm_mem_alloc_t stg_alloc;
            bool stg_fb = false;
            assert(gm_memory_pool_alloc_shared_buffer_mode(
                &pool, UINT32_MAX, false, GM_STORAGE_SHARED, staging_bytes, 256ull,
                GM_SHARED_VRAM_FORCE_OFF, false, &stg_alloc, &stg_fb) == VK_SUCCESS);
            assert(!stg_alloc.is_device_local && !stg_fb);
            assert((dev.mem_props.memoryTypes[stg_alloc.mem_type].propertyFlags &
                    VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0u);
            assert(atomic_load(&pool.vram_alloc_total) == vram_before);

            gm_mem_alloc_t user_alloc;
            bool user_fb = false;
            assert(gm_memory_pool_alloc_shared_buffer_mode(
                &pool, UINT32_MAX, false, GM_STORAGE_SHARED, staging_bytes, 256ull,
                dev.bar.shared_vram_mode, false, &user_alloc, &user_fb) == VK_SUCCESS);
            assert(user_alloc.is_device_local && !user_fb);
            if (!user_alloc.reused) {
                assert(atomic_load(&pool.vram_alloc_total) == vram_before + staging_bytes);
            }

            gm_memory_pool_free(&pool, &user_alloc, 0ull);
            gm_memory_pool_free(&pool, &stg_alloc, 0ull);
        }
        dev.bar.shared_vram_mode = saved_mode;
    }

    /* Small-BAR stays strictly on host-import GTT even with GARNET_SHARED_VRAM=1. */
    dev.bar.full_bar = false;
    gm_shared_buf_plan_t small_plan = gm_buffer_plan_shared_placement(
        &dev, 0ull, false, GM_STORAGE_SHARED, lm_head_bytes, true);
    assert(small_plan.strategy == GM_BUF_PLACE_HOST_IMPORT_GTT);

    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);

    /* Strict GARNET_SHARED_VRAM env parsing: invalid value fails closed, and is_ws clears opt_in. */
    mock_vk_set_env(&mv, "GARNET_SHARED_VRAM", "off");
    gm_vk_device_t dev_bad_env;
    assert(gm_vk_device_open(&dev_bad_env, &vk, &plat, false) == VK_SUCCESS);
    assert(dev_bad_env.bar.full_bar);
    assert(dev_bad_env.bar.shared_vram_mode == GM_SHARED_VRAM_FORCE_OFF);
    assert(!dev_bad_env.bar.shared_vram_opt_in);
    gm_vk_device_close(&dev_bad_env);

    mock_vk_set_env(&mv, "GARNET_SHARED_VRAM", "1");
    gm_vk_device_t dev_ws_env;
    assert(gm_vk_device_open(&dev_ws_env, &vk, &plat, true) == VK_SUCCESS);
    assert(dev_ws_env.bar.full_bar);
    /* WindowServer ignores proactive GARNET_SHARED_VRAM=1 (opt_in stays false), keeping
     * steady-state allocations in HOST_CACHED GTT while allowing BAR0 spill on GTT OOM. */
    assert(dev_ws_env.bar.shared_vram_mode == GM_SHARED_VRAM_GTT_PREFER_FALLBACK);
    assert(!dev_ws_env.bar.shared_vram_opt_in);
    gm_vk_device_close(&dev_ws_env);

    /* Explicit GARNET_SHARED_VRAM=0 kill-switch forces WS strictly fail-closed (no BAR0 spill). */
    mock_vk_set_env(&mv, "GARNET_SHARED_VRAM", "0");
    gm_vk_device_t dev_ws_off;
    assert(gm_vk_device_open(&dev_ws_off, &vk, &plat, true) == VK_SUCCESS);
    assert(dev_ws_off.bar.full_bar);
    assert(dev_ws_off.bar.shared_vram_mode == GM_SHARED_VRAM_FORCE_OFF);
    assert(!dev_ws_off.bar.shared_vram_opt_in);
    gm_vk_device_close(&dev_ws_off);

    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

typedef struct {
    gm_memory_pool_t *pool;
    uint32_t          mem_type;
    int               ran;
} reentrant_cb_ctx_t;

static void reentrant_retire_cb(void *arg) {
    reentrant_cb_ctx_t *c = (reentrant_cb_ctx_t *)arg;
    /* Re-entering gm_memory_pool_alloc inside a deferred callback MUST NOT deadlock pool_mu! */
    gm_mem_alloc_t tmp;
    assert(gm_memory_pool_alloc(c->pool, c->mem_type, 4096ull, 256ull, false, false, true, &tmp) == VK_SUCCESS);
    gm_memory_pool_free(c->pool, &tmp, 0ull);
    c->ran++;
}

static void test_v021_slab_bda_per_span_defer_zerofill_and_dirty_shift(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 0ull);

    /* 1. Slab allocation chains VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT and updates alloc_total. */
    gm_mem_alloc_t s1, s2;
    assert(gm_memory_pool_alloc(&pool, 0u, 4096ull, 256ull, false, false, true, &s1) == VK_SUCCESS);
    assert(s1.pooled && mv.last_alloc_had_bda_flag == 1);
    assert(atomic_load(&pool.alloc_total) == 4096ull);

    /* 2. Per-span deferred slab free does NOT poison the whole slab: s2 allocates from SAME slab! */
    uint32_t slab0 = s1.slab_idx;
    gm_memory_pool_free(&pool, &s1, 99ull);
    assert(atomic_load(&pool.alloc_total) == 0ull);
    assert(gm_memory_pool_alloc(&pool, 0u, 4096ull, 256ull, false, false, true, &s2) == VK_SUCCESS);
    assert(s2.pooled && s2.slab_idx == slab0 && s2.offset != s1.offset);
    gm_memory_pool_free(&pool, &s2, 0ull);

    /* 3. Re-entrant deferred callback fires outside pool_mu without deadlock/lock-rank abort. */
    reentrant_cb_ctx_t rctx = { .pool = &pool, .mem_type = 0u, .ran = 0 };
    gm_memory_pool_defer_callback(&pool, reentrant_retire_cb, &rctx, 100ull);
    assert(rctx.ran == 0);
    gm_memory_pool_reap(&pool, 100ull, mv.mock_clock_ns);
    assert(rctx.ran == 1);
    assert(gm_memory_pool_alloc(&pool, 0u, 4096ull, 256ull, false, false, true, &s1) == VK_SUCCESS);
    assert(s1.slab_idx == slab0 && s1.offset == 0u && s1.reused);
    gm_memory_pool_free(&pool, &s1, 0ull);

    /* 4. Recycled shared buffer with zero_fill=true zeros stale bytes. */
    gm_mem_alloc_t g1, g2;
    bool fell_back = false;
    assert(gm_memory_pool_alloc_shared_buffer_ex(&pool, UINT32_MAX, false, GM_STORAGE_SHARED,
                                                 1ull << 20, 4096ull, false, true,
                                                 &g1, &fell_back) == VK_SUCCESS);
    assert(g1.mapped != NULL);
    memset(g1.mapped, 0xAB, 64u);
    gm_memory_pool_free(&pool, &g1, 0ull);
    assert(gm_memory_pool_alloc_shared_buffer_ex(&pool, UINT32_MAX, false, GM_STORAGE_SHARED,
                                                 1ull << 20, 4096ull, false, true,
                                                 &g2, &fell_back) == VK_SUCCESS);
    assert(g2.mapped != NULL);
    for (size_t i = 0u; i < 64u; ++i) assert(((uint8_t *)g2.mapped)[i] == 0u);
    gm_memory_pool_free(&pool, &g2, 0ull);

    /* 5. gm_managed_drain_buf_dirty shifts remaining ranges when count > max_ranges (never drops!). */
    gm_managed_mgr_t mgr;
    gm_managed_mgr_init(&mgr, &dev, &pool, 8ull << 30);
    gm_managed_buf_t mb;
    assert(gm_managed_buf_create(&mgr, 256ull << 10, false, NULL, &mb) == VK_SUCCESS);
    assert(gm_managed_promote_vram(&mgr, &mb, mv.mock_clock_ns) == VK_SUCCESS);
    for (uint64_t k = 0u; k < 5u; ++k) {
        assert(gm_managed_did_modify_range(&mgr, &mb, k * 16384ull, 1024ull));
    }
    garnet_managed_range_t out2[2];
    uint32_t n1 = gm_managed_drain_buf_dirty(&mgr, &mb, out2, 2u);
    assert(n1 == 2u && mb.dirty.count == 3u);
    assert(atomic_load(&mgr.any_dirty_count) == 1u);
    garnet_managed_range_t out4[4];
    uint32_t n2 = gm_managed_drain_buf_dirty(&mgr, &mb, out4, 4u);
    assert(n2 == 3u && mb.dirty.count == 0u);
    assert(atomic_load(&mgr.any_dirty_count) == 0u);

    gm_managed_buf_destroy(&mgr, &mb, 0ull);
    gm_managed_mgr_destroy(&mgr);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

typedef struct {
    mock_vk_state_t *mv;
    uint32_t         expected_bufs;
    uint32_t         expected_mems;
    int              ran;
} defer_order_cb_ctx_t;

static void defer_order_verify_cb(void *arg) {
    defer_order_cb_ctx_t *c = (defer_order_cb_ctx_t *)arg;
    /* Queued defer_buffer(ser) MUST have destroyed VkBuffer (1u) & freed VkDeviceMemory (2u) BEFORE cb runs! */
    assert(mock_vk_live_count(c->mv, 1u) == c->expected_bufs);
    assert(mock_vk_live_count(c->mv, 2u) == c->expected_mems);
    c->ran++;
}

static void test_v021_defer_callback_fifo_ordering_on_completed_serial(void) {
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
    gm_memory_pool_init(&pool, &dev, 0ull);

    /* Allocate a standalone VkBuffer + VkDeviceMemory directly. */
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = 4096u,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
    };
    VkBuffer buf = VK_NULL_HANDLE;
    assert(dev.vk.create_buffer(dev.dev, &bci, NULL, &buf) == VK_SUCCESS);
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = 4096u,
        .memoryTypeIndex = 2u,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    assert(dev.vk.allocate_memory(dev.dev, &mai, NULL, &mem) == VK_SUCCESS);
    assert(mock_vk_live_count(&mv, 1u) == 1u && mock_vk_live_count(&mv, 2u) == 1u);

    /* Defer buffer+mem at serial 5 while completed_serial is 4 -> stays queued. */
    gm_memory_pool_complete_serial(&pool, 4ull);
    gm_memory_pool_defer_buffer(&pool, buf, mem, 4096ull, 2u, false, 5ull);
    assert(mock_vk_live_count(&mv, 1u) == 1u && mock_vk_live_count(&mv, 2u) == 1u);

    /* Race condition: completed_serial advances to 5 BEFORE defer_callback(5) is called!
     * defer_callback(5) MUST drain the queued defer_buffer(5) FIRST before invoking cb. */
    gm_memory_pool_complete_serial(&pool, 5ull);
    defer_order_cb_ctx_t octx = { .mv = &mv, .expected_bufs = 0u, .expected_mems = 0u, .ran = 0 };
    gm_memory_pool_defer_callback(&pool, defer_order_verify_cb, &octx, 5ull);
    assert(octx.ran == 1);
    assert(mock_vk_live_count(&mv, 1u) == 0u && mock_vk_live_count(&mv, 2u) == 0u);

    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static int g_oom_wait_idle_calls = 0;
static VKAPI_ATTR VkResult VKAPI_CALL mock_oom_device_wait_idle(VkDevice d) {
    (void)d;
    g_oom_wait_idle_calls++;
    return VK_SUCCESS;
}

static void test_v021_oom_flush_and_wait_idle_retry(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_bind_current(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    vk.device_wait_idle = mock_oom_device_wait_idle;
    g_oom_wait_idle_calls = 0;
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 64ull << 20);

    /* 1. Ready recycled block of mismatched size (1 MiB) is flushed on OOM so 10 MiB retry succeeds. */
    gm_mem_alloc_t r1;
    assert(gm_memory_pool_alloc(&pool, 0u, 1ull << 20, 4096ull, false, false, false, &r1) == VK_SUCCESS);
    gm_memory_pool_free(&pool, &r1, 0ull);
    assert(pool.nrecycled == 1u);

    mv.inject_oom_countdown = 1;
    gm_mem_alloc_t big1;
    assert(gm_memory_pool_alloc(&pool, 0u, 10ull << 20, 4096ull, false, false, false, &big1) == VK_SUCCESS);
    assert(pool.nrecycled == 0u && g_oom_wait_idle_calls == 0);

    /* 2. Pending retired block (retire_serial > completed_serial) triggers device_wait_idle + reap + retry. */
    uint64_t ser = gm_memory_pool_next_serial(&pool);
    gm_memory_pool_free(&pool, &big1, ser);
    /* Still recycled or retired; force an 80 MiB block into retired by exceeding 64 MiB recycle cap. */
    gm_mem_alloc_t big2;
    assert(gm_memory_pool_alloc(&pool, 0u, 80ull << 20, 4096ull, false, false, false, &big2) == VK_SUCCESS);
    gm_memory_pool_free(&pool, &big2, ser);
    assert(pool.nretired >= 1u);

    mv.inject_oom_countdown = 1;
    gm_mem_alloc_t big3;
    assert(gm_memory_pool_alloc(&pool, 0u, 10ull << 20, 4096ull, false, false, false, &big3) == VK_SUCCESS);
    assert(g_oom_wait_idle_calls == 1);
    assert(pool.nretired == 0u && pool.nrecycled == 0u);
    assert(atomic_load(&pool.completed_serial) >= ser);

    gm_memory_pool_free(&pool, &big3, 0ull);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static gm_memory_pool_t *g_destroy_reentry_pool = NULL;
static PFN_vkDestroyBuffer g_real_mock_destroy_buffer = NULL;
static int g_destroy_outside_lock_ok = 0;

static VKAPI_ATTR void VKAPI_CALL mock_reentrant_destroy_buffer(
    VkDevice d, VkBuffer b, const VkAllocationCallbacks *a) {
    if (g_destroy_reentry_pool) {
        /* Acquiring pool_mu inside vkDestroyBuffer proves gm_memory_pool released pool_mu first! */
        gm_mutex_lock(&g_destroy_reentry_pool->pool_mu);
        g_destroy_outside_lock_ok++;
        gm_mutex_unlock(&g_destroy_reentry_pool->pool_mu);
    }
    if (g_real_mock_destroy_buffer) g_real_mock_destroy_buffer(d, b, a);
}

static void test_eager_managed_vram_bda_init_sync_and_pool_improvements(void) {
    /* 1. GARNET_MANAGED_ADAPTIVE=0 eager VRAM allocation (>= 64 KiB) with init_bytes queues
     *    initial upload, and write-then-sync does NOT permanently demote compute buffers to GTT. */
    {
        mock_vk_state_t mv;
        mock_vk_init(&mv);
        mock_vk_set_env(&mv, "GARNET_MANAGED_ADAPTIVE", "0");
        mock_vk_bind_current(&mv);
        gm_vk_dispatch_t vk;
        gm_platform_ops_t plat;
        mock_vk_fill_dispatch(&vk);
        g_real_mock_destroy_buffer = vk.destroy_buffer;
        vk.destroy_buffer = mock_reentrant_destroy_buffer;
        mock_vk_fill_platform(&mv, &plat);

        gm_vk_device_t dev;
        assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
        gm_memory_pool_t pool;
        gm_memory_pool_init(&pool, &dev, 512ull << 20);
        g_destroy_reentry_pool = &pool;
        g_destroy_outside_lock_ok = 0;

        gm_managed_mgr_t mgr;
        gm_managed_mgr_init(&mgr, &dev, &pool, 8ull << 30);
        assert(mgr.dualcopy_enabled && !mgr.adaptive_enabled);

        uint8_t *init_data = (uint8_t *)calloc(1u, 128ull << 10);
        assert(init_data != NULL);
        memset(init_data, 0x3C, 128ull << 10);

        gm_managed_buf_t eager;
        assert(gm_managed_buf_create(&mgr, 128ull << 10, true, init_data, &eager) == VK_SUCCESS);
        assert(eager.managed_dual && eager.vram_buf != VK_NULL_HANDLE);
        assert(eager.dirty.count == 1u && atomic_load(&mgr.any_dirty_count) == 1u);
        free(init_data);

        /* Multiple synchronizeResource calls MUST NOT permanently demote compute buffer to GTT. */
        for (int i = 0; i < 4; ++i) {
            assert(gm_managed_note_write_then_sync(&mgr, &eager, 0ull, mv.mock_clock_ns) == VK_SUCCESS);
        }
        assert(eager.managed_dual && !eager.write_then_sync_demoted);

        /* 192 MiB block fits within GM_POOL_RECYCLE_BLOCK_MAX (256 MiB) and recycles cleanly. */
        assert(GM_POOL_RECYCLE_BLOCK_MAX == (256ull << 20));
        gm_mem_alloc_t big1, big2;
        assert(gm_memory_pool_alloc(&pool, 0u, 192ull << 20, 4096ull, false, false, false, &big1) == VK_SUCCESS);
        VkDeviceMemory big_mem = big1.mem;
        gm_memory_pool_free(&pool, &big1, 0ull);
        assert(pool.nrecycled >= 1u);
        assert(gm_memory_pool_alloc(&pool, 0u, 192ull << 20, 4096ull, false, false, false, &big2) == VK_SUCCESS);
        assert(big2.reused);
        assert(big2.mem == big_mem);
        gm_memory_pool_free(&pool, &big2, 0ull);

        /* Regression: gm_managed_note_write_then_sync must NOT clear vram_dirty_for_host (Bug 6.3). */
        eager.vram_dirty_for_host = true;
        assert(gm_managed_note_write_then_sync(&mgr, &eager, 0ull, mv.mock_clock_ns) == false);
        assert(eager.vram_dirty_for_host == true);

        /* Regression: out-of-order serial completion must hold completed_serial behind slower active CB. */
        uint64_t s_slow = gm_memory_pool_next_serial(&pool);
        uint64_t s_fast = gm_memory_pool_next_serial(&pool);
        uint64_t before_comp = atomic_load(&pool.completed_serial);
        gm_memory_pool_complete_serial(&pool, s_fast);
        assert(atomic_load(&pool.completed_serial) == before_comp);
        gm_memory_pool_complete_serial(&pool, s_slow);
        assert(atomic_load(&pool.completed_serial) >= s_fast);

        /* Regression: map_host failure fails closed with VK_ERROR_MEMORY_MAP_FAILED and leaks nothing. */
        PFN_vkMapMemory saved_map = dev.vk.map_memory;
        dev.vk.map_memory = NULL;
        gm_mem_alloc_t bad_map;
        memset(&bad_map, 0, sizeof(bad_map));
        assert(gm_memory_pool_alloc(&pool, 2u, 1ull << 20, 4096ull, true, false, false, &bad_map) == VK_ERROR_MEMORY_MAP_FAILED);
        dev.vk.map_memory = saved_map;

        /* Deferred buffer destroy runs vkDestroyBuffer OUTSIDE pool_mu (re-entrant lock check). */
        uint64_t ser = gm_memory_pool_next_serial(&pool);
        gm_managed_buf_destroy(&mgr, &eager, ser);
        gm_memory_pool_complete_serial(&pool, ser);
        gm_memory_pool_reap(&pool, ser, mv.mock_clock_ns);
        assert(g_destroy_outside_lock_ok >= 1);

        g_destroy_reentry_pool = NULL;
        gm_managed_mgr_destroy(&mgr);
        gm_memory_pool_destroy(&pool);
        gm_vk_device_close(&dev);
        assert(mock_vk_assert_no_leaks(&mv));
        mock_vk_destroy(&mv);
    }

    /* 2. In opt-in non-WS adaptive mode (GARNET_MANAGED_ADAPTIVE=1), gm_managed_pin_bda promotes
     *    even init_bytes/host_modified buffers. */
    {
        mock_vk_state_t mv;
        mock_vk_init(&mv);
        mock_vk_set_env(&mv, "GARNET_MANAGED_ADAPTIVE", "1");
        gm_vk_dispatch_t vk;
        gm_platform_ops_t plat;
        mock_vk_fill_dispatch(&vk);
        mock_vk_fill_platform(&mv, &plat);

        gm_vk_device_t dev;
        assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
        gm_memory_pool_t pool;
        gm_memory_pool_init(&pool, &dev, 64ull << 20);
        gm_managed_mgr_t mgr;
        gm_managed_mgr_init(&mgr, &dev, &pool, 8ull << 30);
        assert(mgr.adaptive_enabled);

        gm_managed_buf_t b;
        assert(gm_managed_buf_create(&mgr, 128ull << 10, true, NULL, &b) == VK_SUCCESS);
        assert(!b.managed_dual);
        assert(gm_managed_did_modify_range(&mgr, &b, 0ull, 4096ull));
        VkDeviceAddress va = gm_managed_pin_bda(&mgr, &b, GM_BDA_PIN_GPU_ADDRESS);
        assert(va != 0ull && b.managed_dual && b.dirty.count == 1u);

        gm_managed_buf_destroy(&mgr, &b, 0ull);
        gm_managed_mgr_destroy(&mgr);
        gm_memory_pool_destroy(&pool);
        gm_vk_device_close(&dev);
        assert(mock_vk_assert_no_leaks(&mv));
        mock_vk_destroy(&mv);
    }

    /* 3. Zero-initialized Managed buffer promoted onto recycled VRAM queues full [0, length) upload. */
    {
        mock_vk_state_t mv;
        mock_vk_init(&mv);
        mock_vk_set_env(&mv, "GARNET_MANAGED_ADAPTIVE", "0");
        gm_vk_dispatch_t vk;
        gm_platform_ops_t plat;
        mock_vk_fill_dispatch(&vk);
        mock_vk_fill_platform(&mv, &plat);

        gm_vk_device_t dev;
        assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
        gm_memory_pool_t pool;
        gm_memory_pool_init(&pool, &dev, 64ull << 20);
        gm_managed_mgr_t mgr;
        gm_managed_mgr_init(&mgr, &dev, &pool, 8ull << 30);
        assert(!mgr.adaptive_enabled);

        gm_managed_buf_t b1, b2;
        assert(gm_managed_buf_create(&mgr, 128ull << 10, false, NULL, &b1) == VK_SUCCESS);
        assert(b1.managed_dual && !b1.vram_mem.reused && b1.dirty.count == 0u);
        gm_managed_buf_destroy(&mgr, &b1, 0ull);

        assert(gm_managed_buf_create(&mgr, 128ull << 10, false, NULL, &b2) == VK_SUCCESS);
        assert(b2.managed_dual && b2.vram_mem.reused);
        assert(b2.dirty.count == 1u && b2.dirty.ranges[0].offset == 0ull &&
               b2.dirty.ranges[0].length == (128ull << 10));

        gm_managed_buf_destroy(&mgr, &b2, 0ull);
        gm_managed_mgr_destroy(&mgr);
        gm_memory_pool_destroy(&pool);
        gm_vk_device_close(&dev);
        assert(mock_vk_assert_no_leaks(&mv));
        mock_vk_destroy(&mv);
    }
}

static void test_heap_reuse_highwater_and_alias_gate(void) {
    /* 1. Automatic heap high-water tracks recycled spans across alloc/free/reset. */
    gm_heap_alloc_t ha;
    gm_heap_alloc_init(&ha, 1ull << 20);
    uint64_t off1 = 0, id1 = 0, off2 = 0, id2 = 0, off3 = 0, id3 = 0;
    bool reused = true;

    assert(gm_heap_alloc_ext_ex(&ha, 64ull << 10, 64ull << 10, 4096ull, &off1, &id1, &reused));
    assert(off1 == 0ull && !reused && ha.high_water == (64ull << 10));

    assert(gm_heap_alloc_ext_ex(&ha, 64ull << 10, 64ull << 10, 4096ull, &off2, &id2, &reused));
    assert(off2 == (64ull << 10) && !reused && ha.high_water == (128ull << 10));

    /* Freeing span 1 and reallocating at offset 0 MUST report reused == true (requires zero-fill). */
    assert(gm_heap_alloc_free(&ha, id1));
    assert(gm_heap_alloc_ext_ex(&ha, 32ull << 10, 32ull << 10, 4096ull, &off3, &id3, &reused));
    assert(off3 == 0ull && reused && ha.high_water == (128ull << 10));

    /* Allocating past high_water (offset 128 KiB) is virgin backing (reused == false). */
    uint64_t off4 = 0, id4 = 0;
    assert(gm_heap_alloc_ext_ex(&ha, 64ull << 10, 64ull << 10, 4096ull, &off4, &id4, &reused));
    assert(off4 == (128ull << 10) && !reused && ha.high_water == (192ull << 10));

    /* Resetting high-water after MTLPurgeableStateEmpty backing reallocation clears reuse flag. */
    assert(gm_heap_alloc_free(&ha, id2));
    assert(gm_heap_alloc_free(&ha, id3));
    assert(gm_heap_alloc_free(&ha, id4));
    gm_heap_alloc_reset_high_water(&ha);
    assert(ha.high_water == 0ull);
    assert(gm_heap_alloc_ext_ex(&ha, 64ull << 10, 64ull << 10, 4096ull, &off1, &id1, &reused));
    assert(off1 == 0ull && !reused);
    gm_heap_alloc_destroy(&ha);

    /* 2. Heap-level useHeap/useResidencySet alias deferral gate blocks premature reuse. */
    gm_heap_alias_gate_t gate;
    gm_heap_alias_gate_init(&gate);

    /* Idle heap: try_defer_locked returns false (caller may release span directly). */
    assert(!gm_heap_alias_gate_try_defer_locked(&gate, 100ull));

    /* Two CBs acquire useHeap: all 20 makeAliasable spans stay deferred past realloc growth. */
    gm_heap_alias_gate_acquire(&gate);
    gm_heap_alias_gate_acquire(&gate);
    for (uint64_t aid = 1ull; aid <= 20ull; ++aid) {
        assert(gm_heap_alias_gate_try_defer_locked(&gate, aid));
    }
    assert(gate.deferred_count == 20u);

    /* First CB finishes: use_refs drops 2 -> 1, spans MUST remain deferred. */
    assert(!gm_heap_alias_gate_release_begin(&gate));
    uint64_t *ids = NULL;
    size_t count = 0u;
    assert(!gm_heap_alias_gate_take_deferred_locked(&gate, &ids, &count));
    assert(ids == NULL && count == 0u);

    /* Second CB finishes (1 -> 0), but a third CB re-acquires before take_deferred -> still protected! */
    assert(gm_heap_alias_gate_release_begin(&gate));
    gm_heap_alias_gate_acquire(&gate);
    assert(!gm_heap_alias_gate_take_deferred_locked(&gate, &ids, &count));
    assert(ids == NULL && count == 0u);

    /* Third CB finishes (1 -> 0): all 20 deferred alloc IDs drain cleanly in order. */
    assert(gm_heap_alias_gate_release_begin(&gate));
    assert(gm_heap_alias_gate_take_deferred_locked(&gate, &ids, &count));
    assert(ids != NULL && count == 20u);
    for (size_t i = 0u; i < 20u; ++i) {
        assert(ids[i] == (uint64_t)(i + 1u));
    }
    free(ids);
    assert(gate.deferred_count == 0u);
    assert(!gm_heap_alias_gate_try_defer_locked(&gate, 999ull));
    gm_heap_alias_gate_destroy(&gate);
}

static void test_heap_subresource_and_placement_validation(void) {
    /* 1. Subresource type/offset and storage-mode validation (both buffers and textures). */
    assert(gm_heap_validate_subresource(GM_HEAP_PLACEMENT, GM_STORAGE_PRIVATE, GM_STORAGE_PRIVATE, true, false));
    assert(gm_heap_validate_subresource(GM_HEAP_PLACEMENT, GM_STORAGE_PRIVATE, GM_STORAGE_PRIVATE, true, true));
    assert(gm_heap_validate_subresource(GM_HEAP_PLACEMENT, GM_STORAGE_SHARED, GM_STORAGE_SHARED, true, false));
    assert(gm_heap_validate_subresource(GM_HEAP_AUTOMATIC, GM_STORAGE_PRIVATE, GM_STORAGE_PRIVATE, false, false));
    assert(gm_heap_validate_subresource(GM_HEAP_AUTOMATIC, GM_STORAGE_SHARED, GM_STORAGE_SHARED, false, true));

    /* Storage-mode mismatches rejected on both placement and automatic heaps. */
    assert(!gm_heap_validate_subresource(GM_HEAP_PLACEMENT, GM_STORAGE_PRIVATE, GM_STORAGE_SHARED, true, false));
    assert(!gm_heap_validate_subresource(GM_HEAP_PLACEMENT, GM_STORAGE_PRIVATE, GM_STORAGE_SHARED, true, true));
    assert(!gm_heap_validate_subresource(GM_HEAP_PLACEMENT, GM_STORAGE_SHARED, GM_STORAGE_PRIVATE, true, false));
    assert(!gm_heap_validate_subresource(GM_HEAP_AUTOMATIC, GM_STORAGE_PRIVATE, GM_STORAGE_SHARED, false, false));
    assert(!gm_heap_validate_subresource(GM_HEAP_AUTOMATIC, GM_STORAGE_SHARED, GM_STORAGE_PRIVATE, false, true));

    /* Offset-vs-heap-type mismatch, Memoryless, and out-of-range enums rejected. */
    assert(!gm_heap_validate_subresource(GM_HEAP_PLACEMENT, GM_STORAGE_PRIVATE, GM_STORAGE_PRIVATE, false, false));
    assert(!gm_heap_validate_subresource(GM_HEAP_AUTOMATIC, GM_STORAGE_PRIVATE, GM_STORAGE_PRIVATE, true, false));
    assert(!gm_heap_validate_subresource(GM_HEAP_PLACEMENT, GM_STORAGE_MEMORYLESS, GM_STORAGE_MEMORYLESS, true, true));
    assert(!gm_heap_validate_subresource(GM_HEAP_PLACEMENT, GM_STORAGE_PRIVATE, GM_STORAGE_MEMORYLESS, true, true));
    assert(!gm_heap_validate_subresource(2u, GM_STORAGE_PRIVATE, GM_STORAGE_PRIVATE, true, false));
    assert(!gm_heap_validate_subresource(GM_HEAP_PLACEMENT, 4u, 4u, true, false));

    /* 2. Full resource options: storage, CPU cache, and hazard tracking normalization. */
    /* Heap hazard Default(0) resolves to Untracked(1); resource Default(0) inherits heap mode. */
    assert(gm_heap_validate_resource_options(GM_HEAP_PLACEMENT, GM_STORAGE_PRIVATE, 0u, GM_HAZARD_DEFAULT,
                                             GM_STORAGE_PRIVATE, 0u, GM_HAZARD_DEFAULT, true, false));
    assert(gm_heap_validate_resource_options(GM_HEAP_PLACEMENT, GM_STORAGE_PRIVATE, 0u, GM_HAZARD_DEFAULT,
                                             GM_STORAGE_PRIVATE, 0u, GM_HAZARD_UNTRACKED, true, false));
    assert(!gm_heap_validate_resource_options(GM_HEAP_PLACEMENT, GM_STORAGE_PRIVATE, 0u, GM_HAZARD_DEFAULT,
                                              GM_STORAGE_PRIVATE, 0u, GM_HAZARD_TRACKED, true, false));
    assert(gm_heap_validate_resource_options(GM_HEAP_PLACEMENT, GM_STORAGE_PRIVATE, 0u, GM_HAZARD_TRACKED,
                                             GM_STORAGE_PRIVATE, 0u, GM_HAZARD_DEFAULT, true, false));
    assert(gm_heap_validate_resource_options(GM_HEAP_PLACEMENT, GM_STORAGE_PRIVATE, 0u, GM_HAZARD_TRACKED,
                                             GM_STORAGE_PRIVATE, 0u, GM_HAZARD_TRACKED, true, false));
    assert(!gm_heap_validate_resource_options(GM_HEAP_PLACEMENT, GM_STORAGE_PRIVATE, 0u, GM_HAZARD_TRACKED,
                                              GM_STORAGE_PRIVATE, 0u, GM_HAZARD_UNTRACKED, true, false));
    /* Invalid hazard mode (3), CPU cache mismatch, and storage mismatch rejected. */
    assert(!gm_heap_validate_resource_options(GM_HEAP_PLACEMENT, GM_STORAGE_PRIVATE, 0u, GM_HAZARD_UNTRACKED,
                                              GM_STORAGE_PRIVATE, 0u, 3u, true, false));
    assert(!gm_heap_validate_resource_options(GM_HEAP_PLACEMENT, GM_STORAGE_PRIVATE, 0u, GM_HAZARD_UNTRACKED,
                                              GM_STORAGE_PRIVATE, 1u, GM_HAZARD_UNTRACKED, true, false));
    assert(!gm_heap_validate_resource_options(GM_HEAP_PLACEMENT, GM_STORAGE_PRIVATE, 0u, GM_HAZARD_UNTRACKED,
                                              GM_STORAGE_SHARED, 0u, GM_HAZARD_UNTRACKED, true, false));
    assert(!gm_heap_validate_resource_options(GM_HEAP_PLACEMENT, GM_STORAGE_PRIVATE, 0u, GM_HAZARD_UNTRACKED,
                                              GM_STORAGE_SHARED, 0u, GM_HAZARD_UNTRACKED, true, true));

    /* 3. Placement range validation: zero-length, alignment, granularity, OOB, overflow. */
    const uint64_t heap_sz = 65536ull;
    assert(gm_heap_validate_placement_range(heap_sz, 0ull, 1024ull, 256ull, 1ull));
    assert(gm_heap_validate_placement_range(heap_sz, 0ull, heap_sz, 256ull, 4096ull));
    assert(gm_heap_validate_placement_range(heap_sz, heap_sz - 256ull, 256ull, 256ull, 1ull));
    /* Zero-length placement buffer & zero-sized heap MUST be rejected. */
    assert(!gm_heap_validate_placement_range(heap_sz, 0ull, 0ull, 256ull, 1ull));
    assert(!gm_heap_validate_placement_range(0ull, 0ull, 256ull, 256ull, 1ull));
    /* Misaligned to alignment or bufferImageGranularity, or non-pow2 alignment/granularity. */
    assert(!gm_heap_validate_placement_range(heap_sz, 1ull, 1024ull, 256ull, 1ull));
    assert(!gm_heap_validate_placement_range(heap_sz, 1ull, 4096ull, 4096ull, 1ull));
    assert(!gm_heap_validate_placement_range(heap_sz, 256ull, 1024ull, 256ull, 4096ull));
    assert(!gm_heap_validate_placement_range(heap_sz, 0ull, 1024ull, 24ull, 1ull));
    assert(!gm_heap_validate_placement_range(heap_sz, 0ull, 1024ull, 256ull, 3000ull));
    /* Out-of-bounds and 64-bit wraparound offsets MUST be rejected. */
    assert(!gm_heap_validate_placement_range(heap_sz, heap_sz, 256ull, 256ull, 1ull));
    assert(!gm_heap_validate_placement_range(heap_sz, heap_sz - 256ull, 512ull, 256ull, 1ull));
    assert(!gm_heap_validate_placement_range(heap_sz, UINT64_MAX & ~255ull, 256ull, 256ull, 1ull));
    assert(!gm_heap_validate_placement_range(UINT64_MAX, UINT64_MAX & ~4095ull, 4096ull, 4096ull, 1ull));
}

typedef struct {
    uint32_t calls;
    bool     should_free;
} mock_oom_flush_ctx_t;

static bool mock_oom_flush_cb(void *ctx, uint32_t mem_type, bool is_device_local) {
    (void)mem_type;
    mock_oom_flush_ctx_t *fc = (mock_oom_flush_ctx_t *)ctx;
    assert(gm_lock_tls()->depth == 0u);
    assert(!is_device_local);
    fc->calls++;
    return fc->should_free;
}

static void test_managed_and_host_cached_fullbar_oom_fallback(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    /* (a) Full-BAR Managed buffer falls back cleanly to single-copy host-visible BAR0 VRAM
     * on GTT VK_ERROR_OUT_OF_DEVICE_MEMORY; didModifyRange/pin/destroy work without leaks. */
    {
        gm_vk_device_t dev;
        assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
        assert(dev.bar.full_bar);

        gm_memory_pool_t pool;
        gm_memory_pool_init(&pool, &dev, 64ull << 20);

        gm_managed_mgr_t mgr;
        gm_managed_mgr_init(&mgr, &dev, &pool, 16ull << 30);
        assert(mgr.vram_primary_mt >= 0 && mgr.vram_primary_mt != mgr.gtt_mt);

        const uint64_t len = 512ull << 10;
        uint8_t *init_buf = (uint8_t *)malloc((size_t)len);
        assert(init_buf != NULL);
        memset(init_buf, 0x5Au, (size_t)len);

        uint64_t vram_before = atomic_load(&pool.vram_alloc_total);
        mv.inject_oom_countdown = 1; /* Fail GTT shadow alloc -> fall back to Full-BAR VRAM. */
        gm_managed_buf_t mb;
        assert(gm_managed_buf_create(&mgr, len, true, init_buf, &mb) == VK_SUCCESS);
        assert(mb.vram_single_copy);
        assert(!mb.managed_dual);
        assert(mb.shadow_mem.is_device_local);
        assert(mb.vram_buf == VK_NULL_HANDLE);
        assert(mb.active_buf == mb.shadow_buf && mb.active_va == mb.shadow_va);
        assert(mb.contents != NULL && memcmp(mb.contents, init_buf, (size_t)len) == 0);
        assert(mgr.vram_single_copy_fallbacks == 1ull);
        assert(atomic_load(&pool.vram_alloc_total) == vram_before + len);

        /* didModifyRange flushes WC without queuing dual-copy dirty ranges; promotion is skipped. */
        ((uint8_t *)mb.contents)[0] = 0xA5u;
        assert(gm_managed_did_modify_range(&mgr, &mb, 0ull, 4096ull));
        assert(mb.dirty.count == 0u);
        assert(atomic_load(&mgr.any_dirty_count) == 0u);
        assert(gm_managed_on_pre_encode_touch(&mgr, &mb, true, false, mv.mock_clock_ns) == GM_PROMOTE_NONE);
        assert(!mb.managed_dual);
        assert(gm_managed_promote_vram(&mgr, &mb, mv.mock_clock_ns) == VK_ERROR_FEATURE_NOT_PRESENT);
        assert(gm_managed_pin_bda(&mgr, &mb, GM_BDA_PIN_GPU_ADDRESS) == mb.shadow_va);
        assert(!mb.managed_dual);

        gm_managed_buf_destroy(&mgr, &mb, 0ull);
        gm_memory_pool_reap(&pool, 0ull, mv.mock_clock_ns + GM_POOL_IDLE_RELEASE_NS + 1ull);
        assert(atomic_load(&pool.vram_alloc_total) == vram_before);

        /* Strict GARNET_SHARED_VRAM=0 (GM_SHARED_VRAM_FORCE_OFF) forbids Managed BAR0 fallback. */
        dev.bar.shared_vram_mode = GM_SHARED_VRAM_FORCE_OFF;
        mv.inject_oom_countdown = 1;
        gm_managed_buf_t mb_off;
        assert(gm_managed_buf_create(&mgr, len, false, NULL, &mb_off) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
        assert(mgr.buf_count == 0u);
        assert(mgr.vram_single_copy_fallbacks == 1ull);
        dev.bar.shared_vram_mode = GM_SHARED_VRAM_AUTO;

        free(init_buf);
        gm_managed_mgr_destroy(&mgr);
        gm_memory_pool_destroy(&pool);
        gm_vk_device_close(&dev);
        assert(mock_vk_assert_no_leaks(&mv));
    }

    /* (b) Small-BAR fails closed on Managed GTT OOM without corrupting manager state or leaking. */
    {
        mv.bar0_bytes = 256ull << 20;
        gm_vk_device_t dev;
        assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
        assert(!dev.bar.full_bar);

        gm_memory_pool_t pool;
        gm_memory_pool_init(&pool, &dev, 64ull << 20);
        gm_managed_mgr_t mgr;
        gm_managed_mgr_init(&mgr, &dev, &pool, 16ull << 30);

        mv.inject_oom_countdown = 1;
        gm_managed_buf_t mb;
        assert(gm_managed_buf_create(&mgr, 512ull << 10, false, NULL, &mb) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
        assert(mgr.buf_count == 0u);
        assert(mgr.vram_single_copy_fallbacks == 0ull);

        gm_managed_mgr_destroy(&mgr);
        gm_memory_pool_destroy(&pool);
        gm_vk_device_close(&dev);
        assert(mock_vk_assert_no_leaks(&mv));
        mv.bar0_bytes = 16ull << 30;
    }

    /* (c) RDNA4_OPT_HOST_CACHED (GM_SHARED_VRAM_GTT_PREFER_FALLBACK): prefers HOST_CACHED GTT
     * when available, spills to Full-BAR BAR0 VRAM on GTT OOM, and keeps GARNET_SHARED_VRAM=0 strict. */
    {
        gm_vk_device_t dev;
        assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
        assert(dev.bar.full_bar);

        gm_memory_pool_t pool;
        gm_memory_pool_init(&pool, &dev, 0ull);

        const uint64_t stg_bytes = 4ull << 20;
        gm_mem_alloc_t a_gtt;
        bool fb = false;
        uint64_t vram_before = atomic_load(&pool.vram_alloc_total);
        assert(gm_memory_pool_alloc_shared_buffer_mode(
            &pool, UINT32_MAX, false, GM_STORAGE_SHARED, stg_bytes, 256ull,
            GM_SHARED_VRAM_GTT_PREFER_FALLBACK, false, &a_gtt, &fb) == VK_SUCCESS);
        assert(!a_gtt.is_device_local && !fb);
        assert((dev.mem_props.memoryTypes[a_gtt.mem_type].propertyFlags &
                VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0u);
        assert(atomic_load(&pool.vram_alloc_total) == vram_before);
        gm_memory_pool_free(&pool, &a_gtt, 0ull);

        /* Inject GTT OOM while GTT pool has no recyclable block -> staging buffer spills cleanly
         * to Full-BAR host-visible VRAM. */
        gm_memory_pool_reap(&pool, 0ull, mv.mock_clock_ns + GM_POOL_IDLE_RELEASE_NS + 1ull);
        mv.inject_oom_countdown = 1;
        gm_mem_alloc_t a_spill;
        fb = false;
        assert(gm_memory_pool_alloc_shared_buffer_mode(
            &pool, UINT32_MAX, false, GM_STORAGE_SHARED, stg_bytes, 256ull,
            GM_SHARED_VRAM_GTT_PREFER_FALLBACK, false, &a_spill, &fb) == VK_SUCCESS);
        assert(a_spill.is_device_local && fb && a_spill.mapped != NULL);
        gm_memory_pool_free(&pool, &a_spill, 0ull);
        gm_memory_pool_reap(&pool, 0ull, mv.mock_clock_ns + 2ull * (GM_POOL_IDLE_RELEASE_NS + 1ull));

        /* Strict GARNET_SHARED_VRAM=0 kill-switch forbids BAR0 spill even for GTT_PREFER_FALLBACK. */
        dev.bar.shared_vram_mode = GM_SHARED_VRAM_FORCE_OFF;
        mv.inject_oom_countdown = 1;
        gm_mem_alloc_t a_blocked;
        assert(gm_memory_pool_alloc_shared_buffer_mode(
            &pool, UINT32_MAX, false, GM_STORAGE_SHARED, stg_bytes, 256ull,
            GM_SHARED_VRAM_GTT_PREFER_FALLBACK, false, &a_blocked, &fb) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
        dev.bar.shared_vram_mode = GM_SHARED_VRAM_AUTO;

        /* Small-BAR also forbids BAR0 spill on GTT OOM. */
        dev.bar.full_bar = false;
        mv.inject_oom_countdown = 1;
        assert(gm_memory_pool_alloc_shared_buffer_mode(
            &pool, UINT32_MAX, false, GM_STORAGE_SHARED, stg_bytes, 256ull,
            GM_SHARED_VRAM_GTT_PREFER_FALLBACK, false, &a_blocked, &fb) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
        dev.bar.full_bar = true;

        /* Pool GTT OOM invokes registered oom_flush_fn (outside ranked locks) and retries before failing. */
        mock_oom_flush_ctx_t fctx = { .calls = 0u, .should_free = true };
        gm_memory_pool_set_oom_flush(&pool, mock_oom_flush_cb, &fctx);
        mv.inject_oom_countdown = 1;
        gm_mem_alloc_t a_retry;
        fb = false;
        assert(gm_memory_pool_alloc_shared_buffer_mode(
            &pool, UINT32_MAX, false, GM_STORAGE_SHARED, stg_bytes, 256ull,
            GM_SHARED_VRAM_GTT_PREFER_FALLBACK, false, &a_retry, &fb) == VK_SUCCESS);
        assert(fctx.calls == 1u);
        assert(!a_retry.is_device_local && !fb);
        gm_memory_pool_free(&pool, &a_retry, 0ull);

        gm_memory_pool_destroy(&pool);
        gm_vk_device_close(&dev);
        assert(mock_vk_assert_no_leaks(&mv));
    }

    /* (d) WindowServer (is_ws == true) on Full-BAR: stays strictly GTT-first for IOSurface staging
     * (_iosStaging / RDNA4_OPT_HOST_CACHED), Shared buffers, Shared heaps, and Managed buffers,
     * spills to Full-BAR host-visible BAR0 VRAM ONLY on GTT OOM, and keeps GARNET_SHARED_VRAM=0
     * and Small-BAR strictly fail-closed. */
    {
        mock_vk_set_env(&mv, "GARNET_SHARED_VRAM", "");
        gm_vk_device_t ws_dev;
        assert(gm_vk_device_open(&ws_dev, &vk, &plat, true) == VK_SUCCESS);
        assert(ws_dev.is_ws && ws_dev.bar.full_bar);
        assert(!ws_dev.bar.shared_vram_opt_in);
        assert(ws_dev.bar.shared_vram_mode == GM_SHARED_VRAM_GTT_PREFER_FALLBACK);

        gm_memory_pool_t ws_pool;
        gm_memory_pool_init(&ws_pool, &ws_dev, 0ull);
        gm_managed_mgr_t ws_mgr;
        gm_managed_mgr_init(&ws_mgr, &ws_dev, &ws_pool, 16ull << 30);

        /* Steady-state WS staging (4 MiB, >= 1.5 MiB threshold): stays in HOST_CACHED GTT, 0 VRAM. */
        const uint64_t ios_stg_bytes = 4ull << 20;
        gm_shared_buf_plan_t ws_plan = gm_buffer_plan_shared_placement_mode(
            &ws_dev, 0ull, UINT32_MAX, false, GM_STORAGE_SHARED, ios_stg_bytes,
            ws_dev.bar.shared_vram_mode);
        assert(ws_plan.strategy != GM_BUF_PLACE_VRAM_HOST_FIRST);
        assert(ws_plan.allow_oom_fallback && ws_plan.vram_host_mem_type >= 0);

        gm_heap_placement_t ws_hp = gm_heap_plan_placement(
            &ws_dev, GM_STORAGE_SHARED, GM_HEAP_AUTOMATIC, 64ull << 20);
        assert(ws_hp.valid && !ws_hp.use_device_local_vram && ws_hp.fallback_mem_type >= 0);

        gm_mem_alloc_t a_gtt;
        bool fb = false;
        uint64_t vram_before = atomic_load(&ws_pool.vram_alloc_total);
        assert(gm_memory_pool_alloc_shared_buffer_mode(
            &ws_pool, UINT32_MAX, false, GM_STORAGE_SHARED, ios_stg_bytes, 256ull,
            ws_dev.bar.shared_vram_mode, false, &a_gtt, &fb) == VK_SUCCESS);
        assert(!a_gtt.is_device_local && !fb);
        assert((ws_dev.mem_props.memoryTypes[a_gtt.mem_type].propertyFlags &
                VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0u);
        assert(atomic_load(&ws_pool.vram_alloc_total) == vram_before);
        gm_memory_pool_free(&ws_pool, &a_gtt, 0ull);
        gm_memory_pool_reap(&ws_pool, 0ull, mv.mock_clock_ns + GM_POOL_IDLE_RELEASE_NS + 1ull);

        /* GTT OOM (e.g. concurrent VCN5 decode exhausting gSysHeldBytes): WS _iosStaging spills
         * cleanly to Full-BAR host-visible BAR0 VRAM instead of returning nil. */
        mv.inject_oom_countdown = 1;
        gm_mem_alloc_t a_spill;
        fb = false;
        assert(gm_memory_pool_alloc_shared_buffer_mode(
            &ws_pool, UINT32_MAX, false, GM_STORAGE_SHARED, ios_stg_bytes, 256ull,
            ws_dev.bar.shared_vram_mode, false, &a_spill, &fb) == VK_SUCCESS);
        assert(a_spill.is_device_local && fb && a_spill.mapped != NULL);
        gm_memory_pool_free(&ws_pool, &a_spill, 0ull);
        gm_memory_pool_reap(&ws_pool, 0ull, mv.mock_clock_ns + 2ull * (GM_POOL_IDLE_RELEASE_NS + 1ull));

        /* WS Managed buffer on GTT OOM also spills to single-copy Full-BAR BAR0 VRAM. */
        mv.inject_oom_countdown = 1;
        gm_managed_buf_t ws_mb;
        assert(gm_managed_buf_create(&ws_mgr, 512ull << 10, false, NULL, &ws_mb) == VK_SUCCESS);
        assert(ws_mb.vram_single_copy && ws_mb.contents != NULL && !ws_mb.managed_dual);
        gm_managed_buf_destroy(&ws_mgr, &ws_mb, 0ull);
        gm_memory_pool_reap(&ws_pool, 0ull, mv.mock_clock_ns + 3ull * (GM_POOL_IDLE_RELEASE_NS + 1ull));

        /* Strict GARNET_SHARED_VRAM=0 kill-switch forbids WS BAR0 spill on both staging & heap. */
        ws_dev.bar.shared_vram_mode = GM_SHARED_VRAM_FORCE_OFF;
        gm_heap_placement_t ws_hp_off = gm_heap_plan_placement(
            &ws_dev, GM_STORAGE_SHARED, GM_HEAP_AUTOMATIC, 64ull << 20);
        assert(ws_hp_off.valid && !ws_hp_off.use_device_local_vram && ws_hp_off.fallback_mem_type < 0);
        mv.inject_oom_countdown = 1;
        gm_mem_alloc_t a_blocked;
        assert(gm_memory_pool_alloc_shared_buffer_mode(
            &ws_pool, UINT32_MAX, false, GM_STORAGE_SHARED, ios_stg_bytes, 256ull,
            GM_SHARED_VRAM_GTT_PREFER_FALLBACK, false, &a_blocked, &fb) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
        ws_dev.bar.shared_vram_mode = GM_SHARED_VRAM_GTT_PREFER_FALLBACK;

        /* Small-BAR also forbids WS BAR0 spill on GTT OOM. */
        ws_dev.bar.full_bar = false;
        mv.inject_oom_countdown = 1;
        assert(gm_memory_pool_alloc_shared_buffer_mode(
            &ws_pool, UINT32_MAX, false, GM_STORAGE_SHARED, ios_stg_bytes, 256ull,
            GM_SHARED_VRAM_GTT_PREFER_FALLBACK, false, &a_blocked, &fb) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
        ws_dev.bar.full_bar = true;

        gm_managed_mgr_destroy(&ws_mgr);
        gm_memory_pool_destroy(&ws_pool);
        gm_vk_device_close(&ws_dev);
        assert(mock_vk_assert_no_leaks(&mv));
    }

    mock_vk_destroy(&mv);
}

typedef struct {
    gm_managed_mgr_t *mgr;
    gm_memory_pool_t *pool;
    uint64_t          now_ns;
    int               vram_oom_calls;
} test_vram_oom_ctx_t;

static bool test_vram_oom_flush_cb(void *ctx, uint32_t mem_type, bool is_device_local) {
    (void)mem_type;
    test_vram_oom_ctx_t *c = (test_vram_oom_ctx_t *)ctx;
    if (!c || !is_device_local) return false;
    c->vram_oom_calls++;
    uint64_t done = atomic_load_explicit(&c->pool->completed_serial, memory_order_acquire);
    uint32_t dem = gm_managed_sweep_demote(c->mgr, done, c->now_ns, true, mock_sync_copy, NULL);
    if (dem > 0u) {
        gm_memory_pool_reap(c->pool, done, c->now_ns + GM_POOL_IDLE_RELEASE_NS + 1ull);
    }
    return dem > 0u;
}

static void test_v026_managed_6site_bda_stage_narrowing_and_vram_oom(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_set_env(&mv, "GARNET_MANAGED_ADAPTIVE", "1");
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 64ull << 20);
    gm_managed_mgr_t mgr;
    const uint64_t ws8  = 8ull << 30;
    const uint64_t ws16 = 16ull << 30;
    gm_managed_mgr_init(&mgr, &dev, &pool, ws8);

    /* Exact 8 GiB & 16 GiB usable VRAM and 85% / 70% hysteresis watermark verification. */
    assert(gm_managed_usable_vram(ws8) == (6ull << 30));
    assert(gm_managed_high_watermark(ws8) == (((6ull << 30) / 100ull) * 85ull + (((6ull << 30) % 100ull) * 85ull) / 100ull));
    assert(gm_managed_low_watermark(ws8) == (((6ull << 30) / 100ull) * 70ull + (((6ull << 30) % 100ull) * 70ull) / 100ull));
    assert(gm_managed_usable_vram(ws16) == (12ull << 30));
    assert(gm_managed_high_watermark(ws16) > gm_managed_low_watermark(ws16));
    assert(gm_managed_low_watermark(ws16) > gm_managed_high_watermark(ws8));

    /* All 6 external persistent BDA capture sites pin bda_pinned and block demotion. */
    const gm_bda_pin_site_t sites[6] = {
        GM_BDA_PIN_GPU_ADDRESS,
        GM_BDA_PIN_ARG_ENCODER,
        GM_BDA_PIN_MTL4_TENSOR,
        GM_BDA_PIN_ICB_REF,
        GM_BDA_PIN_RT_AS_SBT,
        GM_BDA_PIN_TEXEL_BUFFER,
    };
    gm_managed_buf_t bufs[6];
    for (int i = 0; i < 6; ++i) {
        assert(gm_managed_buf_create(&mgr, 128ull << 10, false, NULL, &bufs[i]) == VK_SUCCESS);
        VkDeviceAddress va = gm_managed_pin_bda(&mgr, &bufs[i], sites[i]);
        assert(va != 0ull && atomic_load(&bufs[i].bda_pinned));
        assert(gm_managed_demote_to_gtt(&mgr, &bufs[i], 0ull, mv.mock_clock_ns, mock_sync_copy, NULL) ==
               VK_ERROR_NOT_PERMITTED_KHR);
        gm_managed_buf_destroy(&mgr, &bufs[i], 0ull);
    }

    /* GFX12 barrier dstStage narrowing vs fail-closed global fallback. */
    const VkPipelineStageFlags gfxRender =
        VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
    assert(gm_managed_upload_dst_stage(false, gfxRender, false) == gfxRender);
    assert((gm_managed_upload_dst_stage(false, gfxRender, false) &
            (VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
             VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
             VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT)) == 0u);
    assert(gm_managed_upload_dst_stage(false, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, false) ==
           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    assert(gm_managed_upload_dst_stage(false, VK_PIPELINE_STAGE_TRANSFER_BIT, false) ==
           VK_PIPELINE_STAGE_TRANSFER_BIT);
    assert(gm_managed_upload_dst_stage(false, gfxRender, true) == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    assert(gm_managed_upload_dst_stage(false, 0u, false) == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    assert(gm_managed_upload_dst_stage(true, gfxRender, false) ==
           (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
            VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT));

    /* DEVICE_LOCAL hard OOM invokes oom_flush_fn -> emergency 250ms Pass-2 demotion -> retry succeeds. */
    gm_managed_buf_t b_idle;
    assert(gm_managed_buf_create(&mgr, 256ull << 10, false, NULL, &b_idle) == VK_SUCCESS);
    assert(gm_managed_promote_vram(&mgr, &b_idle, mv.mock_clock_ns) == VK_SUCCESS);
    garnet_managed_range_t drained_idle[4];
    (void)gm_managed_drain_buf_dirty(&mgr, &b_idle, drained_idle, 4u);
    b_idle.vram_dirty_for_host = true;
    mv.mock_clock_ns += UINT64_C(300000000); /* 300 ms >= 250 ms OOM threshold */

    test_vram_oom_ctx_t oom_ctx = { .mgr = &mgr, .pool = &pool, .now_ns = mv.mock_clock_ns, .vram_oom_calls = 0 };
    gm_memory_pool_set_oom_flush(&pool, test_vram_oom_flush_cb, &oom_ctx);
    g_sync_copy_calls = 0;
    mv.inject_oom_countdown = 1; /* Fail first DEVICE_LOCAL alloc once, recover after demotion flush. */
    gm_mem_alloc_t recovered;
    assert(gm_memory_pool_alloc(&pool, (uint32_t)mgr.vram_primary_mt, 256ull << 10, 256ull,
                                false, false, false, &recovered) == VK_SUCCESS);
    assert(oom_ctx.vram_oom_calls == 1 && g_sync_copy_calls == 1 && !b_idle.managed_dual);
    gm_memory_pool_set_oom_flush(&pool, NULL, NULL);
    gm_memory_pool_free(&pool, &recovered, 0ull);
    gm_managed_buf_destroy(&mgr, &b_idle, 0ull);

    gm_managed_mgr_destroy(&mgr);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_managed_adaptive_defaults_ws_and_killswitch(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    /* Non-WS Full-BAR unset env: eager creation-time promotion is default-ON (!adaptive_enabled). */
    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 64ull << 20);
    gm_managed_mgr_t mgr;
    gm_managed_mgr_init(&mgr, &dev, &pool, 8ull << 30);
    assert(mgr.dualcopy_enabled && !mgr.adaptive_enabled);
    gm_managed_buf_t b;
    assert(gm_managed_buf_create(&mgr, 128ull << 10, false, NULL, &b) == VK_SUCCESS);
    assert(b.managed_dual);
    gm_managed_buf_destroy(&mgr, &b, 0ull);
    gm_managed_mgr_destroy(&mgr);

    /* Non-WS Full-BAR GARNET_MANAGED_ADAPTIVE=1 opts into lazy adaptive mode. */
    mock_vk_set_env(&mv, "GARNET_MANAGED_ADAPTIVE", "1");
    gm_managed_mgr_init(&mgr, &dev, &pool, 8ull << 30);
    assert(mgr.dualcopy_enabled && mgr.adaptive_enabled);
    assert(gm_managed_buf_create(&mgr, 128ull << 10, false, NULL, &b) == VK_SUCCESS);
    assert(!b.managed_dual);
    gm_managed_buf_destroy(&mgr, &b, 0ull);
    gm_managed_mgr_destroy(&mgr);

    /* Non-WS Full-BAR GARNET_MANAGED_ADAPTIVE=0 explicitly selects eager dual-copy. */
    mock_vk_set_env(&mv, "GARNET_MANAGED_ADAPTIVE", "0");
    gm_managed_mgr_init(&mgr, &dev, &pool, 8ull << 30);
    assert(mgr.dualcopy_enabled && !mgr.adaptive_enabled);
    assert(gm_managed_buf_create(&mgr, 128ull << 10, false, NULL, &b) == VK_SUCCESS);
    assert(b.managed_dual);
    gm_managed_buf_destroy(&mgr, &b, 0ull);
    gm_managed_mgr_destroy(&mgr);

    /* Low-headroom Full-BAR (usable VRAM < 64 KiB) defaults safely to lazy adaptive. */
    mock_vk_set_env(&mv, "GARNET_MANAGED_ADAPTIVE", "");
    gm_managed_mgr_init(&mgr, &dev, &pool, 1ull << 30);
    assert(mgr.dualcopy_enabled && mgr.adaptive_enabled);
    gm_managed_mgr_destroy(&mgr);

    /* Small-BAR unset env defaults safely to lazy adaptive; =0 overrides to eager. */
    dev.bar.full_bar = false;
    gm_managed_mgr_init(&mgr, &dev, &pool, 8ull << 30);
    assert(mgr.dualcopy_enabled && mgr.adaptive_enabled);
    gm_managed_mgr_destroy(&mgr);
    mock_vk_set_env(&mv, "GARNET_MANAGED_ADAPTIVE", "0");
    gm_managed_mgr_init(&mgr, &dev, &pool, 8ull << 30);
    assert(mgr.dualcopy_enabled && !mgr.adaptive_enabled);
    gm_managed_mgr_destroy(&mgr);
    dev.bar.full_bar = true;

    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);

    /* WindowServer stays strictly OFF with unset env and even if GARNET_MANAGED_ADAPTIVE=1. */
    mock_vk_set_env(&mv, "GARNET_MANAGED_ADAPTIVE", "");
    gm_vk_device_t wsdev;
    assert(gm_vk_device_open(&wsdev, &vk, &plat, true) == VK_SUCCESS);
    gm_memory_pool_t wspool;
    gm_memory_pool_init(&wspool, &wsdev, 64ull << 20);
    gm_managed_mgr_t wsmgr;
    gm_managed_mgr_init(&wsmgr, &wsdev, &wspool, 8ull << 30);
    assert(!wsmgr.adaptive_enabled);
    gm_managed_mgr_destroy(&wsmgr);

    mock_vk_set_env(&mv, "GARNET_MANAGED_ADAPTIVE", "1");
    gm_managed_mgr_init(&wsmgr, &wsdev, &wspool, 8ull << 30);
    assert(!wsmgr.adaptive_enabled);
    gm_managed_mgr_destroy(&wsmgr);

    /* NULL device fails closed to adaptive_enabled == false. */
    gm_managed_mgr_t nullmgr;
    gm_managed_mgr_init(&nullmgr, NULL, NULL, 8ull << 30);
    assert(!nullmgr.adaptive_enabled);
    gm_managed_mgr_destroy(&nullmgr);

    gm_memory_pool_destroy(&wspool);
    gm_vk_device_close(&wsdev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_managed_adaptive_readonly_compute_skip(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_set_env(&mv, "GARNET_MANAGED_ADAPTIVE", "1");
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 64ull << 20);
    gm_managed_mgr_t mgr;
    gm_managed_mgr_init(&mgr, &dev, &pool, 8ull << 30);
    assert(mgr.dualcopy_enabled && mgr.adaptive_enabled);

    uint8_t *init_data = (uint8_t *)malloc(256u << 10);
    assert(init_data != NULL);
    memset(init_data, 0x5A, 256u << 10);
    gm_managed_buf_t ro_buf, rw_buf;
    assert(gm_managed_buf_create(&mgr, 256ull << 10, true, init_data, &ro_buf) == VK_SUCCESS);
    assert(gm_managed_buf_create(&mgr, 256ull << 10, true, init_data, &rw_buf) == VK_SUCCESS);
    assert(!ro_buf.managed_dual && !rw_buf.managed_dual);

    /* Opt 1: Read-only >= 64 KiB compute buffer promotes on first compute use under
     * Full-BAR + healthy VRAM headroom while keeping vram_dirty_for_host=false.
     * Writable compute buffer evaluated BEFORE encode_refs++ promotes on dispatch #1. */
    const uint64_t t0 = UINT64_C(1000000000);
    assert(gm_managed_on_pre_encode_touch_ex(&mgr, &ro_buf, false, false, true, t0) == GM_PROMOTE_COMPUTE_READ);
    assert(ro_buf.managed_dual && !ro_buf.vram_dirty_for_host && !ro_buf.shadow_gpu_written);
    assert(gm_managed_on_pre_encode_touch(&mgr, &rw_buf, true, false, t0) == GM_PROMOTE_MULTI_OR_WRITE);
    assert(rw_buf.managed_dual && rw_buf.vram_dirty_for_host && !rw_buf.shadow_gpu_written);

    /* Clear initial upload dirty ranges so demotion eligibility can be verified. */
    garnet_managed_range_t drained[4];
    (void)gm_managed_drain_buf_dirty(&mgr, &ro_buf, drained, 4u);
    (void)gm_managed_drain_buf_dirty(&mgr, &rw_buf, drained, 4u);

    /* Clean demotion of ro_buf requires ZERO sync copies; dirty rw_buf requires sync copy. */
    int before_sync = g_sync_copy_calls;
    assert(gm_managed_demote_to_gtt(&mgr, &ro_buf, 1ull, t0 + 5000ull, NULL, NULL) == VK_SUCCESS);
    assert(!ro_buf.managed_dual && g_sync_copy_calls == before_sync);
    assert(gm_managed_demote_to_gtt(&mgr, &rw_buf, 1ull, t0 + 5000ull, NULL, NULL) == VK_ERROR_NOT_PERMITTED_KHR);
    assert(gm_managed_demote_to_gtt(&mgr, &rw_buf, 1ull, t0 + 5000ull, mock_sync_copy, NULL) == VK_SUCCESS);
    assert(!rw_buf.managed_dual && g_sync_copy_calls == before_sync + 1);

    /* BDA safety: never promote if already in_encode_segment or encode_refs > 0. */
    ro_buf.in_encode_segment = true;
    atomic_fetch_add(&ro_buf.encode_refs, 1u);
    assert(gm_managed_on_pre_encode_touch_ex(&mgr, &ro_buf, false, false, true, t0 + 6000ull) == GM_PROMOTE_NONE);
    assert(!ro_buf.managed_dual);
    atomic_fetch_sub(&ro_buf.encode_refs, 1u);
    ro_buf.in_encode_segment = false;

    /* Sub-64KiB read-only compute buffer (< GM_MANAGED_MIN_BYTES) stays in GTT. */
    gm_managed_buf_t small_ro_buf;
    assert(gm_managed_buf_create(&mgr, 32768ull, true, init_data, &small_ro_buf) == VK_SUCCESS);
    assert(gm_managed_on_pre_encode_touch_ex(&mgr, &small_ro_buf, false, false, true, t0 + 7000ull) == GM_PROMOTE_NONE);
    assert(!small_ro_buf.managed_dual);
    gm_managed_buf_destroy(&mgr, &small_ro_buf, 1ull);

    /* Fail-closed checks for first-use read-only compute promotion:
     * 1) Small-BAR must NOT fast-promote on first touch; 2) VRAM pressure >= low_wm must NOT fast-promote. */
    gm_managed_buf_t sbar_ro_buf, press_ro_buf;
    assert(gm_managed_buf_create(&mgr, 128ull << 10, true, init_data, &sbar_ro_buf) == VK_SUCCESS);
    assert(gm_managed_buf_create(&mgr, 128ull << 10, true, init_data, &press_ro_buf) == VK_SUCCESS);

    dev.bar.full_bar = false;
    assert(gm_managed_on_pre_encode_touch_ex(&mgr, &sbar_ro_buf, false, false, true, t0 + 8000ull) == GM_PROMOTE_NONE);
    assert(!sbar_ro_buf.managed_dual);
    dev.bar.full_bar = true;

    const uint64_t saved_vram = atomic_load(&pool.vram_alloc_total);
    atomic_store(&pool.vram_alloc_total, gm_managed_low_watermark(mgr.working_set_bytes));
    assert(gm_managed_on_pre_encode_touch_ex(&mgr, &press_ro_buf, false, false, true, t0 + 9000ull) == GM_PROMOTE_NONE);
    assert(!press_ro_buf.managed_dual);
    atomic_store(&pool.vram_alloc_total, saved_vram);

    gm_managed_buf_destroy(&mgr, &sbar_ro_buf, 1ull);
    gm_managed_buf_destroy(&mgr, &press_ro_buf, 1ull);

    /* Healthy Full-BAR first-use promotion succeeds on fresh >= 64 KiB read-only buffer. */
    gm_managed_buf_t ro_buf2;
    assert(gm_managed_buf_create(&mgr, 128ull << 10, true, init_data, &ro_buf2) == VK_SUCCESS);
    assert(gm_managed_on_pre_encode_touch_ex(&mgr, &ro_buf2, false, false, true, t0 + 10000ull) == GM_PROMOTE_COMPUTE_READ);
    assert(ro_buf2.managed_dual && !ro_buf2.vram_dirty_for_host);
    gm_managed_buf_destroy(&mgr, &ro_buf2, 1ull);
    free(init_data);

    /* Source pin: garnet_compute_blit_encoder.m evaluates pre-encode write/read promotion
     * BEFORE rdna4TouchManaged: and BEFORE gm_stage_sync_backing_gen, and does NOT call
     * rdna4TouchManaged: in setBuffer:offset:atIndex:. */
    FILE *efp = fopen("../garnet_compute_blit_encoder.m", "rb");
    if (!efp) efp = fopen("src/garnet-metal/garnet_compute_blit_encoder.m", "rb");
    assert(efp != NULL);
    assert(fseek(efp, 0, SEEK_END) == 0);
    long elen = ftell(efp);
    assert(elen > 0);
    rewind(efp);
    char *ebuf = (char *)malloc((size_t)elen + 1u);
    assert(ebuf != NULL);
    assert(fread(ebuf, 1u, (size_t)elen, efp) == (size_t)elen);
    ebuf[elen] = '\0';
    fclose(efp);
    assert(strstr(ebuf, "|| RDNA4R.managedMgr.adaptive_enabled") == NULL);
    assert(strstr(ebuf, "&& !RDNA4R.managedMgr.adaptive_enabled") == NULL);
    const char *rec = strstr(ebuf, "- (void)rdna4RecordComputeGrid:");
    assert(rec != NULL);
    const char *pre_w = strstr(rec, "rdna4NotePreEncodeWrite:YES");
    const char *pre_ro = strstr(rec, "rdna4NotePreEncodeComputeRead");
    const char *touch_m = strstr(rec, "[_cb rdna4TouchManaged:");
    const char *sync_gen = strstr(rec, "gm_stage_sync_backing_gen(");
    assert(pre_w != NULL && pre_ro != NULL && touch_m != NULL && sync_gen != NULL);
    assert(pre_w < touch_m && pre_ro < touch_m && touch_m < sync_gen);
    const char *set_buf = strstr(ebuf, "- (void)setBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx");
    const char *set_buf_end = set_buf ? strstr(set_buf, "- (void)setBufferOffset:") : NULL;
    assert(set_buf != NULL && set_buf_end != NULL && set_buf < set_buf_end);
    const char *bad_touch = strstr(set_buf, "[_cb rdna4TouchManaged:");
    assert(bad_touch == NULL || bad_touch > set_buf_end);
    free(ebuf);

    gm_managed_buf_destroy(&mgr, &ro_buf, 1ull);
    gm_managed_buf_destroy(&mgr, &rw_buf, 1ull);
    gm_managed_mgr_destroy(&mgr);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

typedef struct {
    uint32_t calls;
    uint32_t vram_calls;
    uint32_t gtt_calls;
    bool     free_on_vram;
    bool     free_on_gtt;
    uint64_t min_completed_for_free;
    gm_memory_pool_t *pool;
} mock_ded_oom_flush_ctx_t;

static bool mock_ded_oom_flush_cb(void *ctx, uint32_t mem_type, bool is_device_local) {
    (void)mem_type;
    mock_ded_oom_flush_ctx_t *c = (mock_ded_oom_flush_ctx_t *)ctx;
    assert(gm_lock_tls()->depth == 0u);
    c->calls++;
    if (is_device_local) c->vram_calls++;
    else c->gtt_calls++;
    uint64_t comp = c->pool ? atomic_load_explicit(&c->pool->completed_serial, memory_order_acquire) : 0ull;
    if (comp < c->min_completed_for_free) return false;
    return is_device_local ? c->free_on_vram : c->free_on_gtt;
}

typedef struct {
    gm_memory_pool_t *pool;
    uint64_t          pending_serial;
    bool              gpu_done;
    uint32_t          poll_calls;
} mock_free_poll_ctx_t;

static void mock_free_poll_cb(void *ctx) {
    mock_free_poll_ctx_t *c = (mock_free_poll_ctx_t *)ctx;
    assert(gm_lock_tls()->depth == 0u);
    c->poll_calls++;
    if (c->gpu_done && c->pending_serial != 0ull) {
        uint64_t ser = c->pending_serial;
        c->pending_serial = 0ull;
        gm_memory_pool_complete_serial(c->pool, ser);
    }
}

static void test_oom_reclaim_helpers_and_free_poll_extra(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_bind_current(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    vk.device_wait_idle = mock_oom_device_wait_idle;
    g_oom_wait_idle_calls = 0;
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 64ull << 20);

    mock_ded_oom_flush_ctx_t fctx = {
        .pool = &pool,
        .free_on_vram = true,
        .free_on_gtt = false,
        .min_completed_for_free = 0ull,
    };
    gm_memory_pool_set_oom_flush(&pool, mock_ded_oom_flush_cb, &fctx);

    /* 1. Dedicated-path ready reclaim flushes ready recycled blocks + invokes VRAM oom_flush_fn
     *    without calling vkDeviceWaitIdle. */
    gm_mem_alloc_t r1;
    assert(gm_memory_pool_alloc(&pool, 0u, 2ull << 20, 4096ull, false, false, false, &r1) == VK_SUCCESS);
    gm_memory_pool_free(&pool, &r1, 0ull);
    assert(pool.nrecycled == 1u);
    assert(gm_memory_pool_oom_reclaim_ready(&pool, 0u, true));
    assert(pool.nrecycled == 0u && fctx.vram_calls == 1u && g_oom_wait_idle_calls == 0);

    /* 2. Pending retired dedicated block (retire_serial > completed_serial): ready reclaim
     *    cannot free it when oom_flush_fn returns false; wait_idle runs vkDeviceWaitIdle,
     *    advances completed_serial, flushes retired[], and re-invokes oom_flush_fn. */
    fctx.free_on_vram = false;
    uint64_t ser1 = gm_memory_pool_next_serial(&pool);
    gm_mem_alloc_t big1;
    assert(gm_memory_pool_alloc(&pool, 0u, 80ull << 20, 4096ull, false, false, false, &big1) == VK_SUCCESS);
    gm_memory_pool_free(&pool, &big1, ser1);
    assert(pool.nretired == 1u);

    assert(!gm_memory_pool_oom_reclaim_ready(&pool, 0u, true));
    assert(pool.nretired == 1u && g_oom_wait_idle_calls == 0);

    assert(gm_memory_pool_oom_wait_idle(&pool, 0u, true));
    assert(g_oom_wait_idle_calls == 1 && pool.nretired == 0u);
    assert(atomic_load(&pool.completed_serial) >= ser1);
    assert(fctx.vram_calls == 3u);

    /* 3. In-flight serial with empty retired[] still runs wait_idle when oom_flush_fn is set
     *    (allowing previously-in-flight Managed / IOAccel VRAM entries to be evicted). */
    uint64_t ser2 = gm_memory_pool_next_serial(&pool);
    fctx.free_on_vram = true;
    fctx.min_completed_for_free = ser2;
    assert(!gm_memory_pool_oom_reclaim_ready(&pool, 0u, true));
    assert(gm_memory_pool_oom_wait_idle(&pool, 0u, true));
    assert(g_oom_wait_idle_calls == 2 && atomic_load(&pool.completed_serial) >= ser2);

    /* 4. Ranked lock held suppresses wait_idle cleanly (no lock-order inversion). */
    uint64_t ser3 = gm_memory_pool_next_serial(&pool);
    gm_mutex_lock(&dev.queue_mu);
    assert(!gm_memory_pool_oom_wait_idle(&pool, 0u, true));
    gm_mutex_unlock(&dev.queue_mu);
    assert(g_oom_wait_idle_calls == 2);
    gm_memory_pool_complete_serial(&pool, ser3);

    /* 5. gm_memory_pool_free() polls poll_extra_fn at entry so direct callers (e.g. Managed/ring)
     *    unstick completed async-zero serials and free immediately without growing retired[]. */
    gm_memory_pool_set_oom_flush(&pool, NULL, NULL);
    mock_free_poll_ctx_t pctx = { .pool = &pool };
    gm_memory_pool_set_poll_extra(&pool, mock_free_poll_cb, &pctx);
    pctx.pending_serial = gm_memory_pool_next_serial(&pool);
    gm_mem_alloc_t big2;
    assert(gm_memory_pool_alloc(&pool, 0u, 80ull << 20, 4096ull, false, false, false, &big2) == VK_SUCCESS);
    pctx.gpu_done = true;
    uint32_t polls_before = pctx.poll_calls;
    gm_memory_pool_free(&pool, &big2, pctx.pending_serial);
    assert(pctx.poll_calls > polls_before);
    assert(pctx.pending_serial == 0ull);
    assert(pool.nretired == 0u);

    /* 6. Quarantined device suppresses wait_idle fail-closed (zero vkDeviceWaitIdle calls). */
    uint64_t ser4 = gm_memory_pool_next_serial(&pool);
    gm_memory_pool_set_oom_flush(&pool, mock_ded_oom_flush_cb, &fctx);
    gm_vk_quarantine(&dev, VK_ERROR_DEVICE_LOST);
    assert(!gm_memory_pool_oom_wait_idle(&pool, 0u, true));
    assert(g_oom_wait_idle_calls == 2);
    gm_memory_pool_complete_serial(&pool, ser4);

    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_azero_drain_deadline_helpers(void) {
    assert(gm_azero_drain_budget_ns(true) == GM_AZERO_DRAIN_BUDGET_WS_NS);
    assert(gm_azero_drain_budget_ns(false) == GM_AZERO_DRAIN_BUDGET_APP_NS);
    assert(gm_azero_drain_budget_ns(true) < gm_azero_drain_budget_ns(false));

    const uint64_t t0 = UINT64_C(100000000000);
    const uint64_t dl = t0 + gm_azero_drain_budget_ns(true);
    assert(gm_deadline_remaining_ns(t0, dl) == GM_AZERO_DRAIN_BUDGET_WS_NS);
    assert(gm_deadline_remaining_ns(t0 + UINT64_C(1500000000), dl) == UINT64_C(3500000000));
    assert(gm_deadline_remaining_ns(dl, dl) == 0ull);
    assert(gm_deadline_remaining_ns(dl + 1ull, dl) == 0ull);
}

typedef struct {
    gm_vk_device_t *dev;
    uint32_t        created;
    uint32_t        destroyed;
    uint32_t        submits;
    uint32_t        waits;
    uint32_t        last_wait_count;
    uint64_t        last_wait_timeout;
    bool            queue_mu_unlocked_during_wait;
    VkResult        wait_result;
    uint32_t        fail_submit_at;
    VkResult        fail_submit_result;
} mock_bounded_drain_t;

static mock_bounded_drain_t *g_bd = NULL;

static VKAPI_ATTR VkResult VKAPI_CALL mock_bd_create_fence(
    VkDevice d, const VkFenceCreateInfo *ci, const VkAllocationCallbacks *a, VkFence *out) {
    (void)d; (void)ci; (void)a;
    g_bd->created++;
    *out = (VkFence)(uintptr_t)(0x5000u + g_bd->created);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_bd_destroy_fence(
    VkDevice d, VkFence f, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    if (f != VK_NULL_HANDLE) g_bd->destroyed++;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_bd_queue_submit(
    VkQueue q, uint32_t cnt, const VkSubmitInfo *sis, VkFence f) {
    (void)q; (void)cnt; (void)sis; (void)f;
    g_bd->submits++;
    if (g_bd->fail_submit_at != 0u && g_bd->submits == g_bd->fail_submit_at)
        return g_bd->fail_submit_result;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_bd_wait_for_fences(
    VkDevice d, uint32_t cnt, const VkFence *fences, VkBool32 wait_all, uint64_t timeout) {
    (void)d; (void)fences; (void)wait_all;
    g_bd->waits++;
    g_bd->last_wait_count = cnt;
    g_bd->last_wait_timeout = timeout;
    if (g_bd->dev) {
        /* Proves queue locks were released prior to waiting on the GPU. */
        gm_mutex_lock(&g_bd->dev->queue_mu);
        g_bd->queue_mu_unlocked_during_wait = true;
        gm_mutex_unlock(&g_bd->dev->queue_mu);
    }
    return g_bd->wait_result;
}

static void test_oom_wait_idle_bounded_fence_drain(void) {
    /* 1. Multi-queue WS bounded fence drain: unlocks queue_mu before waiting, uses WS 5s budget,
     *    destroys all fences on success, advances completed_serial, never calls vkDeviceWaitIdle. */
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_bind_current(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);
    vk.create_fence    = mock_bd_create_fence;
    vk.destroy_fence   = mock_bd_destroy_fence;
    vk.queue_submit    = mock_bd_queue_submit;
    vk.wait_for_fences = mock_bd_wait_for_fences;
    vk.device_wait_idle = mock_oom_device_wait_idle;
    g_oom_wait_idle_calls = 0;

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, true) == VK_SUCCESS);
    dev.async_compute_on = true;
    dev.compute_q = (VkQueue)(uintptr_t)0x9001u;
    dev.async_transfer_on = true;
    dev.transfer_q = (VkQueue)(uintptr_t)0x9002u;

    mock_bounded_drain_t bd = { .dev = &dev, .wait_result = VK_SUCCESS };
    g_bd = &bd;

    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 64ull << 20);

    uint64_t ser1 = gm_memory_pool_next_serial(&pool);
    gm_mem_alloc_t big1;
    assert(gm_memory_pool_alloc(&pool, 0u, 80ull << 20, 4096ull, false, false, false, &big1) == VK_SUCCESS);
    gm_memory_pool_free(&pool, &big1, ser1);
    assert(pool.nretired == 1u);

    assert(gm_memory_pool_oom_wait_idle(&pool, 0u, true));
    assert(g_oom_wait_idle_calls == 0);
    assert(bd.created == 3u && bd.destroyed == 3u && bd.submits == 3u && bd.waits == 1u);
    assert(bd.last_wait_count == 3u && bd.last_wait_timeout == GM_AZERO_DRAIN_BUDGET_WS_NS);
    assert(bd.queue_mu_unlocked_during_wait);
    assert(pool.nretired == 0u && atomic_load(&pool.completed_serial) >= ser1);

    /* 2. Timeout fails closed: retired BO stays alive, completed_serial does NOT advance,
     *    and unresolved submitted fences are NOT destroyed. */
    uint64_t ser2 = gm_memory_pool_next_serial(&pool);
    gm_mem_alloc_t big2;
    assert(gm_memory_pool_alloc(&pool, 0u, 80ull << 20, 4096ull, false, false, false, &big2) == VK_SUCCESS);
    gm_memory_pool_free(&pool, &big2, ser2);
    assert(pool.nretired == 1u);

    bd.wait_result = VK_TIMEOUT;
    uint32_t destroyed_before = bd.destroyed;
    assert(!gm_memory_pool_oom_wait_idle(&pool, 0u, true));
    assert(g_oom_wait_idle_calls == 0);
    assert(bd.destroyed == destroyed_before);
    assert(pool.nretired == 1u && atomic_load(&pool.completed_serial) < ser2);

    /* 3. Device lost quarantines device and fails closed without freeing retired BO. */
    bd.wait_result = VK_ERROR_DEVICE_LOST;
    destroyed_before = bd.destroyed;
    assert(!gm_memory_pool_oom_wait_idle(&pool, 0u, true));
    assert(gm_vk_is_quarantined(&dev));
    assert(bd.destroyed == destroyed_before);
    assert(pool.nretired == 1u && atomic_load(&pool.completed_serial) < ser2);

    gm_memory_pool_complete_serial(&pool, ser2);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);

    /* 4. WindowServer without fence procs refuses unbounded vkDeviceWaitIdle fail-closed. */
    mock_vk_init(&mv);
    mock_vk_bind_current(&mv);
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);
    vk.device_wait_idle = mock_oom_device_wait_idle;
    g_oom_wait_idle_calls = 0;

    assert(gm_vk_device_open(&dev, &vk, &plat, true) == VK_SUCCESS);
    gm_memory_pool_init(&pool, &dev, 64ull << 20);
    uint64_t ser3 = gm_memory_pool_next_serial(&pool);
    gm_mem_alloc_t big3;
    assert(gm_memory_pool_alloc(&pool, 0u, 80ull << 20, 4096ull, false, false, false, &big3) == VK_SUCCESS);
    gm_memory_pool_free(&pool, &big3, ser3);
    assert(!gm_memory_pool_oom_wait_idle(&pool, 0u, true));
    assert(g_oom_wait_idle_calls == 0 && pool.nretired == 1u);

    gm_memory_pool_complete_serial(&pool, ser3);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
    g_bd = NULL;
}

static void test_mlx_fullbar_vram_residency_policy(void) {
    /* Env helper: default-ON, GARNET_MLX_VRAM_RESIDENCY=0 disables. */
    assert(gm_mlx_vram_residency_env_enabled(NULL) == true);
    assert(gm_mlx_vram_residency_env_enabled("") == true);
    assert(gm_mlx_vram_residency_env_enabled("1") == true);
    assert(gm_mlx_vram_residency_env_enabled("0") == false);

    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    /* Full-BAR non-WindowServer (16 GiB host-visible VRAM >= 1 GiB). */
    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    dev.bar = gm_vk_derive_bar_policy(16ull << 30, 16ull << 30, false);
    /* Ensure host-visible VRAM heap reports >= 1 GiB in Vulkan mem_props. */
    for (uint32_t i = 0u; i < dev.mem_props.memoryTypeCount; ++i) {
        VkMemoryPropertyFlags fl = dev.mem_props.memoryTypes[i].propertyFlags;
        if ((fl & (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) ==
            (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
            dev.mem_props.memoryHeaps[dev.mem_props.memoryTypes[i].heapIndex].size = 16ull << 30;
        }
    }
    assert(gm_vk_host_visible_vram_bytes(&dev) >= GM_MLX_FULL_BAR_MIN_BYTES);
    assert(gm_mlx_vram_residency_active(&dev, true) == true);
    assert(gm_mlx_vram_residency_active(&dev, false) == false);

    /* Managed MTLHeap >= 64 KiB lands in Full-BAR BAR0 VRAM with GTT fallback when enabled. */
    gm_heap_placement_t mg_vram = gm_heap_plan_placement_mlx(
        &dev, 0ull, GM_STORAGE_MANAGED, GM_HEAP_AUTOMATIC, 128ull << 10, true);
    assert(mg_vram.valid && mg_vram.use_device_local_vram && mg_vram.host_visible &&
           mg_vram.fallback_mem_type >= 0);

    /* GARNET_MLX_VRAM_RESIDENCY=0 kill-switch restores cached GTT for Managed MTLHeap. */
    gm_heap_placement_t mg_off = gm_heap_plan_placement_mlx(
        &dev, 0ull, GM_STORAGE_MANAGED, GM_HEAP_AUTOMATIC, 128ull << 10, false);
    assert(mg_off.valid && !mg_off.use_device_local_vram && mg_off.host_visible);

    /* Shared compute weight buffer >= 64 KiB lands in Full-BAR VRAM when MLX residency ON,
     * while < 64 KiB stays in cached GTT pool and GARNET_MLX_VRAM_RESIDENCY=0 reverts 256 KiB to GTT. */
    gm_shared_buf_plan_t sh_256k_on = gm_buffer_plan_shared_placement_mlx(
        &dev, 0ull, UINT32_MAX, false, GM_STORAGE_SHARED, 256ull << 10, GM_SHARED_VRAM_AUTO, true);
    assert(sh_256k_on.strategy == GM_BUF_PLACE_VRAM_HOST_FIRST && sh_256k_on.allow_oom_fallback);

    gm_shared_buf_plan_t sh_32k_on = gm_buffer_plan_shared_placement_mlx(
        &dev, 0ull, UINT32_MAX, false, GM_STORAGE_SHARED, 32ull << 10, GM_SHARED_VRAM_AUTO, true);
    assert(sh_32k_on.strategy == GM_BUF_PLACE_POOL_GTT);

    gm_shared_buf_plan_t sh_256k_off = gm_buffer_plan_shared_placement_mlx(
        &dev, 0ull, UINT32_MAX, false, GM_STORAGE_SHARED, 256ull << 10, GM_SHARED_VRAM_AUTO, false);
    assert(sh_256k_off.strategy == GM_BUF_PLACE_POOL_GTT);

    /* Staging/readback (GTT_PREFER_FALLBACK) stays cached GTT even with MLX residency ON. */
    gm_shared_buf_plan_t stg_plan = gm_buffer_plan_shared_placement_mlx(
        &dev, 0ull, UINT32_MAX, false, GM_STORAGE_SHARED, 4ull << 20,
        GM_SHARED_VRAM_GTT_PREFER_FALLBACK, true);
    assert(stg_plan.strategy == GM_BUF_PLACE_POOL_GTT);

    /* WindowServer MUST stay off MLX Full-BAR VRAM residency. */
    dev.is_ws = true;
    assert(gm_mlx_vram_residency_active(&dev, true) == false);
    gm_heap_placement_t mg_ws = gm_heap_plan_placement_mlx(
        &dev, 0ull, GM_STORAGE_MANAGED, GM_HEAP_AUTOMATIC, 64ull << 20, true);
    assert(mg_ws.valid && !mg_ws.use_device_local_vram);
    dev.is_ws = false;

    /* Small-BAR (256 MiB host-visible VRAM < 1 GiB) MUST stay off MLX VRAM residency. */
    dev.bar = gm_vk_derive_bar_policy(256ull << 20, 16ull << 30, false);
    for (uint32_t i = 0u; i < dev.mem_props.memoryTypeCount; ++i) {
        VkMemoryPropertyFlags fl = dev.mem_props.memoryTypes[i].propertyFlags;
        if ((fl & (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) ==
            (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
            dev.mem_props.memoryHeaps[dev.mem_props.memoryTypes[i].heapIndex].size = 256ull << 20;
        }
    }
    assert(gm_vk_host_visible_vram_bytes(&dev) < GM_MLX_FULL_BAR_MIN_BYTES);
    assert(gm_mlx_vram_residency_active(&dev, true) == false);
    gm_heap_placement_t mg_sbar = gm_heap_plan_placement_mlx(
        &dev, 0ull, GM_STORAGE_MANAGED, GM_HEAP_AUTOMATIC, 64ull << 20, true);
    assert(mg_sbar.valid && !mg_sbar.use_device_local_vram);
    gm_shared_buf_plan_t sh_sbar = gm_buffer_plan_shared_placement_mlx(
        &dev, 0ull, UINT32_MAX, false, GM_STORAGE_SHARED, 256ull << 10, GM_SHARED_VRAM_AUTO, true);
    assert(sh_sbar.strategy == GM_BUF_PLACE_POOL_GTT);

    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_encode_cb_retire_serial_abandoned_reap_and_bar0_flush(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_bind_current(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    gm_memory_pool_t pool;
    assert(gm_vk_device_open(&dev, &vk, &plat, true) == VK_SUCCESS);
    gm_memory_pool_init(&pool, &dev, 64ull << 20);

    /* Advance to steady-state idle: submitted_serial == completed_serial == 1. */
    uint64_t s1 = gm_memory_pool_next_serial(&pool);
    gm_memory_pool_complete_serial(&pool, s1);
    assert(atomic_load(&pool.submitted_serial) == 1ull);
    assert(atomic_load(&pool.completed_serial) == 1ull);
    assert(gm_memory_pool_retire_serial(&pool) == 1ull);

    /* 1. Active uncommitted CB prevents premature slab-span & image retirement when sub == comp. */
    gm_memory_pool_encode_cb_begin(&pool);
    assert(gm_memory_pool_retire_serial(&pool) == 2ull);

    gm_mem_alloc_t a1;
    assert(gm_memory_pool_alloc(&pool, 0u, 4096ull, 4096ull, false, false, true, &a1) == VK_SUCCESS);
    assert(a1.pooled);
    const uint64_t a1_off = a1.offset;
    const uint64_t rser1 = gm_memory_pool_retire_serial(&pool);
    assert(rser1 == 2ull);
    gm_memory_pool_free(&pool, &a1, rser1);
    assert(pool.nslab_deferred == 1u);

    /* Allocating while uncommitted CB is still encoding MUST NOT reuse a1's offset. */
    gm_mem_alloc_t a2;
    assert(gm_memory_pool_alloc(&pool, 0u, 4096ull, 4096ull, false, false, true, &a2) == VK_SUCCESS);
    assert(a2.pooled && a2.offset != a1_off);

    /* Deferring an image at rser1 MUST NOT destroy it immediately while CB is encoding. */
    VkImage dummy_img = (VkImage)(uintptr_t)0xA100u;
    gm_memory_pool_defer_image(&pool, dummy_img, VK_NULL_HANDLE, VK_NULL_HANDLE, 0ull, 0u, false, rser1);
    assert(pool.nretired == 1u);
    gm_memory_pool_reap(&pool, 1ull, 1000ull);
    assert(pool.nretired == 1u && pool.nslab_deferred == 1u);

    /* Commit CB (next_serial -> 2, then encode_cb_end(false)): stays protected until GPU completes 2. */
    uint64_t s2 = gm_memory_pool_next_serial(&pool);
    assert(s2 == 2ull);
    gm_memory_pool_encode_cb_end(&pool, false);
    gm_memory_pool_reap(&pool, 1ull, 2000ull);
    assert(pool.nretired == 1u && pool.nslab_deferred == 1u);

    /* Once GPU completes serial 2, both image and slab span reap promptly and a1_off is reusable. */
    gm_memory_pool_reap(&pool, s2, 3000ull);
    assert(pool.nretired == 0u && pool.nslab_deferred == 0u);
    gm_mem_alloc_t a3;
    assert(gm_memory_pool_alloc(&pool, 0u, 4096ull, 4096ull, false, false, true, &a3) == VK_SUCCESS);
    assert(a3.offset == a1_off);
    gm_memory_pool_free(&pool, &a2, s2);
    gm_memory_pool_free(&pool, &a3, s2);

    /* 2. Abandoned uncommitted CB: retirement is held while encoding, then reaps cleanly
     * with zero leak once the abandoned CB ends and GPU is idle (sub == comp == 2). */
    gm_memory_pool_encode_cb_begin(&pool);
    const uint64_t rser_ab = gm_memory_pool_retire_serial(&pool);
    assert(rser_ab == 3ull);
    VkImage ab_img = (VkImage)(uintptr_t)0xA200u;
    gm_memory_pool_defer_image(&pool, ab_img, VK_NULL_HANDLE, VK_NULL_HANDLE, 0ull, 0u, false, rser_ab);
    assert(pool.nretired == 1u);
    gm_memory_pool_reap(&pool, 2ull, 4000ull);
    assert(pool.nretired == 1u);

    gm_memory_pool_encode_cb_end(&pool, true);
    assert(atomic_load(&pool.active_encode_cbs) == 0u);
    assert(gm_memory_pool_idle_reap_limit(&pool, 2ull) == 3ull);
    gm_memory_pool_reap(&pool, 2ull, 5000ull);
    assert(pool.nretired == 0u);

    /* 3. BAR0 WC flush helper drains via readback and bumps hic_host_write_gen for GL2 invalidation. */
    uint32_t bar0_buf[4] = { 0x11223344u, 0u, 0u, 0u };
    const uint64_t gen_before = atomic_load(&dev.hic_host_write_gen);
    gm_bar0_wc_flush_after_memset(&dev, bar0_buf, sizeof(bar0_buf));
    assert(atomic_load(&dev.hic_host_write_gen) == gen_before + 1ull);

    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    mock_vk_destroy(&mv);
}

static void test_wc_bar0_mem_type_classification_and_chunked_memcpy(void) {
    VkPhysicalDeviceMemoryProperties mp;
    memset(&mp, 0, sizeof(mp));
    mp.memoryTypeCount = 6u;
    mp.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    mp.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    mp.memoryTypes[2].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    mp.memoryTypes[3].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                      VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    mp.memoryTypes[4].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                      VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    mp.memoryTypes[5].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    assert(!gm_vk_mem_type_is_wc_bar0(&mp, 0u));
    assert(gm_vk_mem_type_is_wc_bar0(&mp, 1u));
    assert(!gm_vk_mem_type_is_wc_bar0(&mp, 2u));
    assert(!gm_vk_mem_type_is_wc_bar0(&mp, 3u));
    assert(!gm_vk_mem_type_is_wc_bar0(&mp, 4u));
    assert(gm_vk_mem_type_is_wc_bar0(&mp, 5u));
    assert(!gm_vk_mem_type_is_wc_bar0(&mp, 6u));
    assert(!gm_vk_mem_type_is_wc_bar0(&mp, UINT32_MAX));
    assert(!gm_vk_mem_type_is_wc_bar0(NULL, 1u));

    const size_t sizes[] = {
        0u, 1u, 7u, 64u, 4096u,
        GM_AMD_DARWIN_MEMCPY_CHUNK_BYTES - 1u,
        GM_AMD_DARWIN_MEMCPY_CHUNK_BYTES,
        GM_AMD_DARWIN_MEMCPY_CHUNK_BYTES + 1u,
        GM_AMD_DARWIN_MEMCPY_CHUNK_BYTES * 2u - 1u,
        GM_AMD_DARWIN_MEMCPY_CHUNK_BYTES * 2u,
        GM_AMD_DARWIN_MEMCPY_CHUNK_BYTES * 2u + 13u,
    };
    const size_t max_len = GM_AMD_DARWIN_MEMCPY_CHUNK_BYTES * 2u + 64u;
    uint8_t *src = (uint8_t *)malloc(max_len);
    uint8_t *dst = (uint8_t *)malloc(max_len);
    assert(src && dst);
    for (size_t i = 0u; i < max_len; ++i) src[i] = (uint8_t)((i * 131u + 17u) & 0xffu);
    const size_t offs[] = { 0u, 1u, 7u };
    for (size_t si = 0u; si < sizeof(sizes) / sizeof(sizes[0]); ++si) {
        const size_t sz = sizes[si];
        for (size_t oi = 0u; oi < 3u; ++oi) {
            const size_t src_off = offs[oi];
            const size_t dst_off = 16u + offs[oi];
            memset(dst + dst_off - 16u, 0xAA, 16u);
            memset(dst + dst_off, 0x00, sz);
            memset(dst + dst_off + sz, 0x55, 16u);
            void *ret = gm_wc_memcpy(dst + dst_off, src + src_off, sz);
            assert(ret == dst + dst_off);
            for (size_t g = 0u; g < 16u; ++g) assert(dst[dst_off - 16u + g] == 0xAA);
            for (size_t g = 0u; g < 16u; ++g) assert(dst[dst_off + sz + g] == 0x55);
            if (sz > 0u) assert(memcmp(dst + dst_off, src + src_off, sz) == 0);

            memset(dst + dst_off, 0x00, sz);
            ret = gm_wc_memcpy_chunked(dst + dst_off, src + src_off, sz,
                                       GM_AMD_DARWIN_MEMCPY_CHUNK_BYTES);
            assert(ret == dst + dst_off);
            for (size_t g = 0u; g < 16u; ++g) assert(dst[dst_off - 16u + g] == 0xAA);
            for (size_t g = 0u; g < 16u; ++g) assert(dst[dst_off + sz + g] == 0x55);
            if (sz > 0u) assert(memcmp(dst + dst_off, src + src_off, sz) == 0);
        }
    }
    free(src);
    free(dst);
}

int main(void) {
    test_vram_counter_isolation_and_heap_placement();
    test_managed_adaptive_defaults_ws_and_killswitch();
    test_managed_adaptive_promotion_bda_and_hysteresis();
    test_managed_background_clean_only_sweep();
    test_managed_killswitches();
    test_shared_vram_large_buffer_and_oom_fallback();
    test_v021_slab_bda_per_span_defer_zerofill_and_dirty_shift();
    test_v021_defer_callback_fifo_ordering_on_completed_serial();
    test_v021_oom_flush_and_wait_idle_retry();
    test_oom_reclaim_helpers_and_free_poll_extra();
    test_eager_managed_vram_bda_init_sync_and_pool_improvements();
    test_heap_reuse_highwater_and_alias_gate();
    test_heap_subresource_and_placement_validation();
    test_managed_and_host_cached_fullbar_oom_fallback();
    test_v026_managed_6site_bda_stage_narrowing_and_vram_oom();
    test_managed_adaptive_readonly_compute_skip();
    test_azero_drain_deadline_helpers();
    test_oom_wait_idle_bounded_fence_drain();
    test_mlx_fullbar_vram_residency_policy();
    test_encode_cb_retire_serial_abandoned_reap_and_bar0_flush();
    test_wc_bar0_mem_type_classification_and_chunked_memcpy();
    puts("PASS test-core-memory-managed");
    return 0;
}
