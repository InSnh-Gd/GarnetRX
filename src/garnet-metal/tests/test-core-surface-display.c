/*
 * test-core-surface-display.c - Linux ASan+UBSan behavioral test suite for
 * gm_surface_display & gm_texture_format: WindowServer OPTIMAL VRAM surface
 * cache (GFX12 DCC MUTABLE_FORMAT_BIT + VkImageFormatListCreateInfo, capture
 * exclusion, Class 2 write-observed admission, 50 ms idle flush, lock rank
 * surface_mu -> pool_mu), adaptive condvar Present Hold wakeup on COMP and
 * superseded slot, IOSurface linear VkImage reuse cache, and HIC bounds.
 */
#include "mock_vk_device.h"
#include "core/gm_surface_display.h"
#include "GarnetNativeABI.h"
#include "core/gm_ioaccel_vram_cache.h"
#include "core/gm_managed_lifecycle.h"
#include "core/gm_command_sched.h"
#include "garnet_managed_dirty.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

typedef struct {
    uint32_t flushed_count;
    uint32_t last_sid;
} flush_ctx_t;

static bool on_vs_flush(void *ctx, const gm_vram_surf_entry_t *e) {
    flush_ctx_t *fc = (flush_ctx_t *)ctx;
    fc->flushed_count++;
    fc->last_sid = e->iosurface_id;
    return true;
}

static void test_ws_vram_surface_cache_and_dcc(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, true) == VK_SUCCESS);

    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &vkd, 0u);

    gm_vram_surf_cache_t vc;
    gm_vs_cache_init(&vc, &vkd, &pool, true, false);
    assert(vc.enabled);

    /* Capture callers are excluded from OPTIMAL VRAM residency. */
    assert(gm_vs_caller_is_capture("SCStreamFrameCapture"));
    assert(gm_vs_caller_is_capture("CGDisplayCreateImage"));
    assert(!gm_vs_caller_is_capture("WindowServerComposite"));

    VkImage img = VK_NULL_HANDLE;
    uint64_t vs_id = 0u;
    assert(gm_vs_cache_observe_and_bind(&vc, 100u, 1920u, 1080u, 80u,
                                        "SCStreamCapture", 1000u, &img, &vs_id) == VK_ERROR_NOT_PERMITTED_KHR);
    assert(img == VK_NULL_HANDLE);
    assert(vc.capture_exclusions == 1u);

    /* Class 2 admission: first write records observation, second promotes to OPTIMAL VRAM
     * with VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT + VkImageFormatListCreateInfo. */
    assert(gm_vs_cache_observe_and_bind(&vc, 200u, 1920u, 1080u, 80u,
                                        "WindowServerComposite", 2000u, &img, &vs_id) == VK_INCOMPLETE);
    assert(img == VK_NULL_HANDLE);

    assert(gm_vs_cache_observe_and_bind(&vc, 200u, 1920u, 1080u, 80u,
                                        "WindowServerComposite", 3000u, &img, &vs_id) == VK_SUCCESS);
    assert(img != VK_NULL_HANDLE && vs_id != 0u);
    assert(mock.last_image_had_mutable_fmt_list == 1u);

    /* Mark dirty and verify 50 ms idle flush threshold. */
    gm_vs_cache_mark_dirty(&vc, vs_id, 10000000ull);
    flush_ctx_t fc = { 0 };
    assert(gm_vs_cache_flush_idle(&vc, 10000000ull + 20000000ull, on_vs_flush, &fc) == 0u);
    assert(gm_vs_cache_flush_idle(&vc, 10000000ull + GM_VS_IDLE_FLUSH_NS + 1u, on_vs_flush, &fc) == 1u);
    assert(fc.flushed_count == 1u && fc.last_sid == 200u);

    gm_vs_cache_destroy(&vc);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

typedef struct {
    mock_vk_state_t *mock;
    uint32_t         releases;
    uint32_t         live_at_release;
} test_imp_owner_t;

static void test_imp_release_owner(void *ctx) {
    test_imp_owner_t *o = (test_imp_owner_t *)ctx;
    o->releases++;
    o->live_at_release = mock_vk_live_count(o->mock, 0u);
}

static void test_impcache_and_hic_bounds(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, false) == VK_SUCCESS);

    gm_impcache_t ic;
    gm_impcache_init(&ic, &vkd, false, 0u);

    const uint32_t live_before = mock_vk_live_count(&mock, 0u);
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = 4096u };
    assert(vk.allocate_memory(vkd.dev, &mai, NULL, &mem) == VK_SUCCESS);
    VkImage img = VK_NULL_HANDLE;
    VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    assert(vk.create_image(vkd.dev, &ici, NULL, &img) == VK_SUCCESS);
    assert(mock_vk_live_count(&mock, 0u) == live_before + 2u);

    gm_imp_key_t k = { .iosurface_id = 77u, .width = 64u, .height = 64u, .mtl_fmt = 80u, .bytes_per_row = 256u, .host_base = 0x10000u };
    /* Host-pointer cache entries must supply an owned backing reference. */
    assert(!gm_impcache_insert(&ic, &k, mem, img, NULL, NULL, 1000u));
    test_imp_owner_t owner = { .mock = &mock };
    assert(!gm_impcache_insert(&ic, &k, mem, img, &owner, NULL, 1000u));
    assert(gm_impcache_insert(&ic, &k, mem, img, &owner, test_imp_release_owner, 1000u));

    VkDeviceMemory got_mem = VK_NULL_HANDLE;
    VkImage got_img = VK_NULL_HANDLE;
    bool inited = false;
    /* Different host_base for same IOSurface ID must miss! */
    gm_imp_key_t k_diff = k;
    k_diff.host_base = 0x20000u;
    assert(!gm_impcache_lookup(&ic, &k_diff, 2000u, &got_mem, &got_img, &inited));

    assert(gm_impcache_lookup(&ic, &k, 2000u, &got_mem, &got_img, &inited));
    assert(got_mem == mem && got_img == img && !inited);
    gm_impcache_mark_inited(&ic, mem);
    assert(gm_impcache_lookup(&ic, &k, 2000u, &got_mem, &got_img, &inited));
    assert(got_mem == mem && got_img == img && inited);
    gm_impcache_unref(&ic, mem, 2000u);

    gm_impcache_unref(&ic, mem, 2000u);
    gm_impcache_unref(&ic, mem, 2000u);
    assert(owner.releases == 0u);
    assert(gm_impcache_evict_idle(&ic, 2000u + GM_IMPCACHE_IDLE_NS + 1u) == 1u);
    /* Image and Vulkan memory must be torn down before releasing host backing ownership. */
    assert(owner.releases == 1u);
    assert(owner.live_at_release == live_before);

    /* HIC bounds & read-threshold guard. */
    assert(gm_hic_can_transfer(true, false, true, false, 16384u, 64u,
                               0u, 0u, 0u, 64u, 64u, 1u, 64u, 64u, 1u));
    assert(!gm_hic_can_transfer(true, false, true, false, 16384u, 64u,
                                32u, 0u, 0u, 40u, 64u, 1u, 64u, 64u, 1u));
    assert(!gm_hic_can_transfer(true, false, true, true, 128u * 1024u, 64u,
                                0u, 0u, 0u, 64u, 64u, 1u, 64u, 64u, 1u));

    gm_impcache_destroy(&ic);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static void test_ws_vram_idle_flush_quiescence(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, true) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &vkd, 0u);
    gm_vram_surf_cache_t vc;
    gm_vs_cache_init(&vc, &vkd, &pool, true, false);

    VkImage img = VK_NULL_HANDLE;
    uint64_t vs_id = 0ull;
    assert(gm_vs_cache_observe_and_bind(&vc, 501u, 1920u, 1080u, 80u, "WindowServerComposite",
                                        100000000ull, &img, &vs_id) == VK_INCOMPLETE);
    assert(gm_vs_cache_observe_and_bind(&vc, 501u, 1920u, 1080u, 80u, "WindowServerComposite",
                                        100001000ull, &img, &vs_id) == VK_SUCCESS);
    gm_vs_cache_mark_dirty(&vc, vs_id, 100001000ull);
    gm_vs_cache_put(&vc, vs_id);

    /* Active compositor submit within 50 ms defers idle flush via quiesce_deferrals. */
    gm_vs_cache_note_submit(&vc, 140000000ull);
    flush_ctx_t fc = { 0, 0 };
    assert(gm_vs_cache_flush_idle(&vc, 160000000ull, on_vs_flush, &fc) == 0u);
    assert(fc.flushed_count == 0u && vc.quiesce_deferrals == 1u);

    /* After 50 ms quiescence past last_submit_ns, idle flush runs once. */
    assert(gm_vs_cache_flush_idle(&vc, 140000000ull + GM_VS_IDLE_FLUSH_NS, on_vs_flush, &fc) == 1u);
    assert(fc.flushed_count == 1u && fc.last_sid == 501u);

    gm_vs_cache_destroy(&vc);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

typedef struct {
    gm_vk_device_t *vkd;
    uint32_t        calls;
    bool            fail_flush;
} vs_flush_rank_ctx_t;

static bool vs_flush_acquires_queue_mu_cb(void *ctx, const gm_vram_surf_entry_t *e) {
    vs_flush_rank_ctx_t *fc = (vs_flush_rank_ctx_t *)ctx;
    assert(e != NULL && e->dirty_for_ios);
    /* Acquiring Rank 2 queue_mu inside flush_cb would ABORT if surface_mu (Rank 3) were held! */
    gm_mutex_lock(&fc->vkd->queue_mu);
    fc->calls++;
    gm_mutex_unlock(&fc->vkd->queue_mu);
    return true;
}

static bool vs_pressure_flush_acquires_queue_mu_cb(void *ctx, const gm_vram_surf_entry_t *e) {
    vs_flush_rank_ctx_t *fc = (vs_flush_rank_ctx_t *)ctx;
    assert(e != NULL && e->dirty_for_ios);
    gm_mutex_lock(&fc->vkd->queue_mu);
    fc->calls++;
    const bool ok = !fc->fail_flush;
    gm_mutex_unlock(&fc->vkd->queue_mu);
    return ok;
}

static void test_v021_vs_cache_refcnt_eviction_and_unlock_flush(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, true) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &vkd, 0u);
    gm_vram_surf_cache_t vc;
    gm_vs_cache_init(&vc, &vkd, &pool, true, false);

    /* Observe 64 surfaces, pinning entry #1 (refcnt > 0) and releasing all others via put(). */
    uint64_t pinned_id = 0ull;
    VkImage img = VK_NULL_HANDLE;
    uint64_t vs_id = 0ull;
    for (uint32_t sid = 1u; sid <= 64u; ++sid) {
        assert(gm_vs_cache_observe_and_bind(&vc, sid, 512u, 512u, 80u, "WS", sid * 1000ull, &img, &vs_id) == VK_INCOMPLETE);
        assert(gm_vs_cache_observe_and_bind(&vc, sid, 512u, 512u, 80u, "WS", sid * 1000ull + 10ull, &img, &vs_id) == VK_SUCCESS);
        assert(vs_id != 0ull && img != VK_NULL_HANDLE);
        if (sid == 1u) {
            pinned_id = vs_id;
            gm_vs_cache_mark_dirty(&vc, vs_id, 100000ull);
        } else {
            gm_vs_cache_put(&vc, vs_id);
        }
    }

    /* Flush idle MUST invoke callback OUTSIDE surface_mu (proven by locking Rank 2 queue_mu!). */
    vs_flush_rank_ctx_t fctx = { .vkd = &vkd, .calls = 0u };
    uint32_t nf = gm_vs_cache_flush_idle(&vc, 100000ull + GM_VS_IDLE_FLUSH_NS + 1ull,
                                         vs_flush_acquires_queue_mu_cb, &fctx);
    assert(nf == 1u && fctx.calls == 1u);

    /* 65th surface MUST evict an unreferenced (refcnt==0) entry, NEVER the pinned refcnt>0 entry #1! */
    assert(gm_vs_cache_observe_and_bind(&vc, 65u, 512u, 512u, 80u, "WS", 200000ull, &img, &vs_id) == VK_INCOMPLETE);
    assert(gm_vs_cache_observe_and_bind(&vc, 65u, 512u, 512u, 80u, "WS", 200010ull, &img, &vs_id) == VK_SUCCESS);
    assert(vs_id != 0ull && img != VK_NULL_HANDLE);
    gm_vs_cache_put(&vc, vs_id);
    /* Pinned surface #1 is still present. */
    bool found_pinned = false;
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        if (vc.entries[i].occupied && vc.entries[i].vs_id == pinned_id) found_pinned = true;
    }
    assert(found_pinned);
    gm_vs_cache_put(&vc, pinned_id);

    gm_vs_cache_destroy(&vc);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static bool count_flush_one_cb(void *ctx, const gm_vram_surf_entry_t *e) {
    uint32_t *n = (uint32_t *)ctx;
    if (n && e && e->opt_img != VK_NULL_HANDLE) (*n)++;
    return true;
}

static void test_class1_display_vram_bind_and_layout(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, true) == VK_SUCCESS);

    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &vkd, 64ull << 20);

    gm_vram_surf_cache_t vc;
    gm_vs_cache_init(&vc, &vkd, &pool, true, false);

    VkImage img1 = VK_NULL_HANDLE, img2 = VK_NULL_HANDLE;
    uint64_t vs1 = 0ull, vs2 = 0ull;
    bool is_new = false;
    VkImageLayout lay = VK_IMAGE_LAYOUT_GENERAL;

    /* First wrap admits immediately (no 2-write delay) and marks is_new = true. */
    assert(gm_vs_cache_bind_display(&vc, 909u, 3840u, 2160u, 80u, 1000ull,
                                    &img1, &vs1, &is_new, &lay) == VK_SUCCESS);
    assert(img1 != VK_NULL_HANDLE && vs1 != 0ull && is_new && lay == VK_IMAGE_LAYOUT_UNDEFINED);

    gm_vs_cache_set_layout(&vc, vs1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    assert(gm_vs_cache_get_layout(&vc, vs1) == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    gm_vs_cache_set_seed(&vc, vs1, 42u, true, 2000ull);
    assert(gm_vs_cache_seed_matches(&vc, vs1, 42u));
    assert(!gm_vs_cache_seed_matches(&vc, vs1, 43u));
    gm_vs_cache_put(&vc, vs1);

    /* Lookup-only hit for read-only WS wrap finds the resident VRAM image + live layout/seed. */
    VkImage imgRo = VK_NULL_HANDLE;
    uint64_t vsRo = 0ull;
    VkImageLayout layRo = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t seedRo = 0u;
    bool seedValidRo = false;
    assert(gm_vs_cache_lookup_existing(&vc, 909u, 3840u, 2160u, 80u,
                                       &imgRo, &vsRo, &layRo, &seedRo, &seedValidRo));
    assert(imgRo == img1 && vsRo == vs1 && layRo == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
           seedValidRo && seedRo == 42u);
    assert(!gm_vs_cache_lookup_existing(&vc, 910u, 3840u, 2160u, 80u,
                                        &imgRo, &vsRo, &layRo, &seedRo, &seedValidRo));
    gm_vs_cache_put(&vc, vsRo);

    /* Re-wrap returns the exact same persistent VkImage and preserved layout. */
    assert(gm_vs_cache_bind_display(&vc, 909u, 3840u, 2160u, 80u, 3000ull,
                                    &img2, &vs2, &is_new, &lay) == VK_SUCCESS);
    assert(img2 == img1 && vs2 == vs1 && !is_new && lay == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    uint32_t flushed = 0u;
    assert(gm_vs_cache_flush_one(&vc, vs2, count_flush_one_cb, &flushed));
    assert(flushed == 1u);
    gm_vs_cache_put(&vc, vs2);

    gm_vs_cache_destroy(&vc);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

typedef struct {
    uint32_t    import_calls;
    uint32_t    destroy_calls;
    VkSemaphore last_destroyed;
    uintptr_t   next_sem;
} mock_fence_cache_ctx_t;

static int mock_fence_import_cb(void *ctx, uint64_t token, VkSemaphore *out_sem) {
    mock_fence_cache_ctx_t *m = (mock_fence_cache_ctx_t *)ctx;
    (void)token;
    m->import_calls++;
    m->next_sem += 0x10u;
    *out_sem = (VkSemaphore)(uintptr_t)m->next_sem;
    return 0;
}

static void mock_fence_destroy_cb(void *ctx, VkSemaphore sem) {
    mock_fence_cache_ctx_t *m = (mock_fence_cache_ctx_t *)ctx;
    m->destroy_calls++;
    m->last_destroyed = sem;
}

static void test_shadow_fence_cache_lru_and_deferred_reap(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, true) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &vkd, 64ull << 20);

    /* 3. Refcounted shadow fence cache: never evicts pinned (refcnt > 0) semaphores; revives pending-reap. */
    mock_fence_cache_ctx_t fctx;
    memset(&fctx, 0, sizeof(fctx));
    gm_shadow_fence_cache_t fc;
    gm_shadow_fence_cache_init(&fc, &pool, &fctx, mock_fence_import_cb, mock_fence_destroy_cb);

    VkSemaphore sems[GM_SHADOW_FENCE_CACHE_CAP];
    for (uint32_t i = 0u; i < GM_SHADOW_FENCE_CACHE_CAP; ++i) {
        sems[i] = gm_shadow_fence_cache_acquire(&fc, (uint64_t)(i + 1u));
        assert(sems[i] != VK_NULL_HANDLE);
    }
    assert(fctx.import_calls == GM_SHADOW_FENCE_CACHE_CAP && fctx.destroy_calls == 0u);

    /* All 32 slots pinned (refcnt == 1) -> token 33 fails closed with 0 imports and 0 evictions. */
    assert(gm_shadow_fence_cache_acquire(&fc, 33ull) == VK_NULL_HANDLE);
    assert(fctx.import_calls == GM_SHADOW_FENCE_CACHE_CAP && fctx.destroy_calls == 0u);

    /* Releasing token 1 allows token 33 to evict ONLY token 1 (deferred to submitted_serial + 1). */
    gm_shadow_fence_cache_release(&fc, 1ull);
    VkSemaphore sem33 = gm_shadow_fence_cache_acquire(&fc, 33ull);
    assert(sem33 != VK_NULL_HANDLE);
    assert(fctx.import_calls == GM_SHADOW_FENCE_CACHE_CAP + 1u && fctx.destroy_calls == 0u);

    /* Release token 2 and revive token 1 before its deferred reap runs -> 0 new import, cancels destroy! */
    gm_shadow_fence_cache_release(&fc, 2ull);
    VkSemaphore rev1 = gm_shadow_fence_cache_acquire(&fc, 1ull);
    assert(rev1 == sems[0]);
    assert(fctx.import_calls == GM_SHADOW_FENCE_CACHE_CAP + 1u && fctx.destroy_calls == 0u);

    /* Advance & complete serial past submitted_serial + 1 -> ONLY token 2's semaphore is destroyed! */
    uint64_t fser = gm_memory_pool_next_serial(&pool);
    gm_memory_pool_complete_serial(&pool, fser);
    gm_memory_pool_reap(&pool, fser, 9000000ull);
    assert(fctx.destroy_calls == 1u && fctx.last_destroyed == sems[1]);

    /* Release remaining held tokens and tear down cleanly (0 leaks). */
    gm_shadow_fence_cache_release(&fc, 1ull);
    gm_shadow_fence_cache_release(&fc, 33ull);
    for (uint32_t i = 2u; i < GM_SHADOW_FENCE_CACHE_CAP; ++i) {
        gm_shadow_fence_cache_release(&fc, (uint64_t)(i + 1u));
    }
    gm_shadow_fence_cache_destroy(&fc);
    assert(fctx.destroy_calls == GM_SHADOW_FENCE_CACHE_CAP + 1u);

    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

typedef struct {
    gm_vram_surf_cache_t *vc;
    uint32_t              id;
    uint32_t              release_calls;
    bool                  unlocked_ok;
} mock_vs_ios_owner_t;

static void mock_vs_ios_owner_release(void *arg) {
    mock_vs_ios_owner_t *o = (mock_vs_ios_owner_t *)arg;
    /* Re-entering surface_mu via gm_vs_cache_lookup_existing proves release runs OUTSIDE surface_mu. */
    if (o->vc) {
        (void)gm_vs_cache_lookup_existing(o->vc, 0u, 0u, 0u, 0u, NULL, NULL, NULL, NULL, NULL);
        o->unlocked_ok = true;
    }
    o->release_calls++;
}

static void test_vs_cache_ios_owner_retain_evict_and_destroy(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, true) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &vkd, 64ull << 20);
    gm_vram_surf_cache_t vc;
    gm_vs_cache_init(&vc, &vkd, &pool, true, false);

    /* 1. Rejected bind (capture caller / unsupported size) releases incoming owner cleanly. */
    mock_vs_ios_owner_t rej_owner = { .vc = &vc, .id = 1u };
    VkImage img = VK_NULL_HANDLE;
    uint64_t vs_id = 0ull;
    assert(gm_vs_cache_observe_and_bind_owned(&vc, 100u, 256u, 256u, 80u, "SCStreamCapture",
                                              1000ull, &rej_owner, mock_vs_ios_owner_release,
                                              &img, &vs_id) == VK_ERROR_NOT_PERMITTED_KHR);
    assert(rej_owner.release_calls == 1u && rej_owner.unlocked_ok);
    mock_vs_ios_owner_t small_owner = { .vc = &vc, .id = 2u };
    assert(gm_vs_cache_bind_display_owned(&vc, 101u, 128u, 128u, 80u, 1100ull,
                                          &small_owner, mock_vs_ios_owner_release,
                                          &img, &vs_id, NULL, NULL) == VK_ERROR_FEATURE_NOT_PRESENT);
    assert(small_owner.release_calls == 1u && small_owner.unlocked_ok);

    /* 1b. Vulkan allocation failure clears the unadmitted slot and releases ios_owner outside lock. */
    mock_vs_ios_owner_t oom_owner = { .vc = &vc, .id = 3u };
    mock.inject_oom_countdown = 1;
    assert(gm_vs_cache_bind_display_owned(&vc, 102u, 256u, 256u, 80u, 1200ull,
                                          &oom_owner, mock_vs_ios_owner_release,
                                          &img, &vs_id, NULL, NULL) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
    assert(oom_owner.release_calls == 1u && oom_owner.unlocked_ok);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        assert(!vc.entries[i].occupied);
    }

    /* 2. Initial display bind retains owner; re-bind of same surface releases duplicate owner only. */
    mock_vs_ios_owner_t owners[GM_VS_CACHE_CAP + 2u];
    memset(owners, 0, sizeof(owners));
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP + 2u; ++i) {
        owners[i].vc = &vc;
        owners[i].id = i + 10u;
    }

    bool is_new = false;
    VkImageLayout lay = VK_IMAGE_LAYOUT_UNDEFINED;
    assert(gm_vs_cache_bind_display_owned(&vc, 500u, 256u, 256u, 80u, 2000ull,
                                          &owners[0], mock_vs_ios_owner_release,
                                          &img, &vs_id, &is_new, &lay) == VK_SUCCESS);
    assert(is_new && owners[0].release_calls == 0u);

    mock_vs_ios_owner_t dup_owner = { .vc = &vc, .id = 999u };
    uint64_t vs_id2 = 0ull;
    assert(gm_vs_cache_bind_display_owned(&vc, 500u, 256u, 256u, 80u, 2100ull,
                                          &dup_owner, mock_vs_ios_owner_release,
                                          &img, &vs_id2, &is_new, &lay) == VK_SUCCESS);
    assert(!is_new && vs_id2 == vs_id);
    assert(dup_owner.release_calls == 1u && dup_owner.unlocked_ok);
    assert(owners[0].release_calls == 0u);
    gm_vs_cache_put(&vc, vs_id);
    gm_vs_cache_put(&vc, vs_id2);
    /* Still cached (refcnt == 0) so IOSurface owner remains retained to block kernel ID reuse! */
    assert(owners[0].release_calls == 0u);

    /* 3. Fill remaining cache slots, then bind one more to trigger LRU eviction of slot 0. */
    for (uint32_t i = 1u; i < GM_VS_CACHE_CAP; ++i) {
        uint64_t id_i = 0ull;
        assert(gm_vs_cache_bind_display_owned(&vc, 500u + i, 256u, 256u, 80u,
                                              3000ull + (uint64_t)i * 100ull,
                                              &owners[i], mock_vs_ios_owner_release,
                                              &img, &id_i, &is_new, &lay) == VK_SUCCESS);
        gm_vs_cache_put(&vc, id_i);
        assert(owners[i].release_calls == 0u);
    }

    uint64_t evict_id = 0ull;
    assert(gm_vs_cache_bind_display_owned(&vc, 900u, 256u, 256u, 80u, 90000ull,
                                          &owners[GM_VS_CACHE_CAP], mock_vs_ios_owner_release,
                                          &img, &evict_id, &is_new, &lay) == VK_SUCCESS);
    gm_vs_cache_put(&vc, evict_id);
    assert(owners[0].release_calls == 1u && owners[0].unlocked_ok);
    assert(owners[GM_VS_CACHE_CAP].release_calls == 0u);

    /* 4. Destroying cache releases every remaining retained IOSurface owner outside surface_mu. */
    gm_vs_cache_destroy(&vc);
    for (uint32_t i = 0u; i <= GM_VS_CACHE_CAP; ++i) {
        assert(owners[i].release_calls == 1u);
    }

    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static void test_class2_storage_barrier_leak_fix_and_pressure_caps(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, true) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &vkd, 64ull << 20);
    gm_vram_surf_cache_t vc;
    gm_vs_cache_init(&vc, &vkd, &pool, true, false);

    /* 1. Observation-slot leak fix: write #1 (VK_INCOMPLETE) MUST release ios_owner immediately
     *    outside surface_mu and NEVER retain owners on unadmitted probe slots. */
    mock_vs_ios_owner_t probe_owners[16];
    memset(probe_owners, 0, sizeof(probe_owners));
    VkImage img = VK_NULL_HANDLE;
    uint64_t vs_id = 0ull;
    bool is_new = false;
    VkImageLayout lay = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageUsageFlags usage = 0u;
    VkImageCreateFlags flags = 0u;
    bool has_storage = false;
    for (uint32_t i = 0u; i < 16u; ++i) {
        probe_owners[i].vc = &vc;
        probe_owners[i].id = 1000u + i;
        assert(gm_vs_cache_observe_and_bind_owned_ex(
                   &vc, 3000u + i, 512u, 512u, GM_PF_BGRA8Unorm, "HDRProcessor",
                   1000ull + i, true, &probe_owners[i], mock_vs_ios_owner_release,
                   &img, &vs_id, &is_new, &lay, &usage, &flags, &has_storage) == VK_INCOMPLETE);
        assert(img == VK_NULL_HANDLE && vs_id == 0ull);
        assert(probe_owners[i].release_calls == 1u && probe_owners[i].unlocked_ok);
    }
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        if (vc.entries[i].occupied) {
            assert(!vc.entries[i].admitted && vc.entries[i].ios_owner == NULL);
        }
    }

    /* Write #2 admits surface 3000: retains owner, sets STORAGE_BIT + EXTENDED_USAGE_BIT + MUTABLE. */
    mock_vs_ios_owner_t admit_owner = { .vc = &vc, .id = 2000u };
    assert(gm_vs_cache_observe_and_bind_owned_ex(
               &vc, 3000u, 512u, 512u, GM_PF_BGRA8Unorm, "HDRProcessor",
               2000ull, true, &admit_owner, mock_vs_ios_owner_release,
               &img, &vs_id, &is_new, &lay, &usage, &flags, &has_storage) == VK_SUCCESS);
    assert(img != VK_NULL_HANDLE && vs_id != 0ull && is_new);
    assert(admit_owner.release_calls == 0u);
    assert(has_storage);
    assert((usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0u);
    assert((flags & (VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT)) ==
           (VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT));
    assert((mock.last_image_usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0u);
    assert((mock.last_image_flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) != 0u);

    /* 2. sRGB base with linear storage twin also gains STORAGE_BIT + EXTENDED_USAGE_BIT,
     *    while FP16 (no sRGB partner) gets STORAGE_BIT without EXTENDED_USAGE_BIT. */
    VkImage img_srgb = VK_NULL_HANDLE;
    uint64_t vs_srgb = 0ull;
    assert(gm_vs_cache_bind_display_owned_ex(
               &vc, 3100u, 512u, 512u, GM_PF_BGRA8Unorm_sRGB, 2100ull, true,
               NULL, NULL, &img_srgb, &vs_srgb, &is_new, &lay, &usage, &flags, &has_storage) == VK_SUCCESS);
    assert(has_storage && (usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0u &&
           (flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) != 0u);
    gm_vs_cache_put(&vc, vs_srgb);

    VkImage img_fp16 = VK_NULL_HANDLE;
    uint64_t vs_fp16 = 0ull;
    assert(gm_vs_cache_bind_display_owned_ex(
               &vc, 3101u, 512u, 512u, GM_PF_RGBA16Float, 2200ull, true,
               NULL, NULL, &img_fp16, &vs_fp16, &is_new, &lay, &usage, &flags, &has_storage) == VK_SUCCESS);
    assert(has_storage && (usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0u &&
           (flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) == 0u);
    gm_vs_cache_put(&vc, vs_fp16);

    /* 3. Storage probe fail-closed mismatch when physical device rejects STORAGE_BIT. */
    mock.omit_storage_image_support = true;
    mock_vs_ios_owner_t no_st_owner = { .vc = &vc, .id = 2001u };
    VkImage img_nost = VK_NULL_HANDLE;
    uint64_t vs_nost = 0ull;
    assert(gm_vs_cache_bind_display_owned_ex(
               &vc, 3102u, 512u, 512u, GM_PF_RGBA16Float, 2300ull, true,
               &no_st_owner, mock_vs_ios_owner_release,
               &img_nost, &vs_nost, &is_new, &lay, &usage, &flags, &has_storage) ==
           VK_ERROR_FORMAT_NOT_SUPPORTED);
    assert(img_nost == VK_NULL_HANDLE && vs_nost == 0ull && no_st_owner.release_calls == 1u);

    /* Non-storage bind succeeds with has_storage=false; later require_storage=true fails closed. */
    assert(gm_vs_cache_bind_display_owned_ex(
               &vc, 3102u, 512u, 512u, GM_PF_RGBA16Float, 2310ull, false,
               NULL, NULL, &img_nost, &vs_nost, &is_new, &lay, &usage, &flags, &has_storage) == VK_SUCCESS);
    assert(!has_storage && (usage & VK_IMAGE_USAGE_STORAGE_BIT) == 0u);
    gm_vs_cache_put(&vc, vs_nost);

    mock_vs_ios_owner_t st_mismatch_owner = { .vc = &vc, .id = 2002u };
    assert(gm_vs_cache_bind_display_owned_ex(
               &vc, 3102u, 512u, 512u, GM_PF_RGBA16Float, 2320ull, true,
               &st_mismatch_owner, mock_vs_ios_owner_release,
               &img_nost, &vs_nost, &is_new, &lay, &usage, &flags, &has_storage) ==
           VK_ERROR_FORMAT_NOT_SUPPORTED);
    assert(st_mismatch_owner.release_calls == 1u && st_mismatch_owner.unlocked_ok);
    mock.omit_storage_image_support = false;

    /* 4. Cross-CB needs_read_barrier stays armed until caller confirms attach with matching write_gen. */
    gm_vs_cache_set_seed(&vc, vs_id, 55u, true, 3000ull);
    gm_vs_cache_put(&vc, vs_id);

    bool needs_barrier = false;
    uint64_t write_gen = 0ull;
    uint32_t out_seed = 0u;
    bool seed_valid = false;
    assert(gm_vs_cache_lookup_existing_ex(&vc, 3000u, 512u, 512u, GM_PF_BGRA8Unorm,
                                          &img, &vs_id, &lay, &out_seed, &seed_valid,
                                          &usage, &flags, &has_storage, &needs_barrier, &write_gen));
    assert(seed_valid && out_seed == 55u && has_storage && needs_barrier && write_gen == 1ull);
    /* Simulate failed attach (e.g. storage mismatch / upload failure): do NOT clear read barrier. */
    gm_vs_cache_put(&vc, vs_id);

    assert(gm_vs_cache_lookup_existing_ex(&vc, 3000u, 512u, 512u, GM_PF_BGRA8Unorm,
                                          &img, &vs_id, &lay, &out_seed, &seed_valid,
                                          &usage, &flags, &has_storage, &needs_barrier, &write_gen));
    assert(needs_barrier && write_gen == 1ull);
    gm_vs_cache_clear_read_barrier(&vc, vs_id, write_gen);
    gm_vs_cache_put(&vc, vs_id);

    /* Next lookup without an intervening write observes needs_barrier == false. */
    assert(gm_vs_cache_lookup_existing_ex(&vc, 3000u, 512u, 512u, GM_PF_BGRA8Unorm,
                                          &img, &vs_id, &lay, &out_seed, &seed_valid,
                                          &usage, &flags, &has_storage, &needs_barrier, &write_gen));
    assert(!needs_barrier && write_gen == 1ull);
    gm_vs_cache_put(&vc, vs_id);

    /* Concurrent write advances write_gen: clearing with a stale write_gen MUST leave barrier armed. */
    gm_vs_cache_mark_dirty(&vc, vs_id, 3500ull);
    assert(gm_vs_cache_lookup_existing_ex(&vc, 3000u, 512u, 512u, GM_PF_BGRA8Unorm,
                                          &img, &vs_id, &lay, &out_seed, &seed_valid,
                                          &usage, &flags, &has_storage, &needs_barrier, &write_gen));
    assert(needs_barrier && write_gen == 2ull);
    gm_vs_cache_clear_read_barrier(&vc, vs_id, 1ull); /* stale gen -> ignored */
    gm_vs_cache_put(&vc, vs_id);
    assert(gm_vs_cache_lookup_existing_ex(&vc, 3000u, 512u, 512u, GM_PF_BGRA8Unorm,
                                          &img, &vs_id, &lay, &out_seed, &seed_valid,
                                          &usage, &flags, &has_storage, &needs_barrier, &write_gen));
    assert(needs_barrier && write_gen == 2ull);
    gm_vs_cache_clear_read_barrier(&vc, vs_id, write_gen);
    gm_vs_cache_put(&vc, vs_id);

    /* Reset cache cleanly for exact Class 2 byte-ceiling verification (512 / 96 / 0 MiB). */
    gm_vs_cache_destroy(&vc);
    assert(admit_owner.release_calls == 1u);

    gm_vs_cache_init(&vc, &vkd, &pool, true, false);
    assert(gm_vs_cache_class2_active_cap(&vc) == GM_VS_CLASS2_CAP_NORMAL_BYTES);
    assert(GM_VS_CLASS2_CAP_NORMAL_BYTES == (512ull << 20));
    gm_vs_cache_set_vram_pressure(&vc, 1u);
    assert(gm_vs_cache_class2_active_cap(&vc) == (96ull << 20));
    gm_vs_cache_set_vram_pressure(&vc, 2u);
    assert(gm_vs_cache_class2_active_cap(&vc) == 0ull);
    gm_vs_cache_set_vram_pressure(&vc, 0u);

    /* Admit a Class 1 display swapchain surface (64 MiB): MUST NOT count toward class2_vram_bytes. */
    uint64_t c1_id = 0ull;
    assert(gm_vs_cache_bind_display_owned_ex(
               &vc, 4000u, 4096u, 2048u, GM_PF_RGBA16Float, 1000ull, false,
               NULL, NULL, &img, &c1_id, &is_new, &lay, &usage, &flags, &has_storage) == VK_SUCCESS);
    assert(vc.class2_vram_bytes == 0ull);
    gm_vs_cache_put(&vc, c1_id);

    /* Fill Class 2 to exact 512 MiB ceiling: 8 x 64 MiB (4096x2048 RGBA16Float), all dirty. */
    uint64_t c2_ids[8] = { 0 };
    for (uint32_t i = 0u; i < 8u; ++i) {
        const uint32_t sid = 4100u + i;
        assert(gm_vs_cache_observe_and_bind(&vc, sid, 4096u, 2048u, GM_PF_RGBA16Float,
                                            "HDRProcessor", 2000ull + i * 100ull, &img, &vs_id) == VK_INCOMPLETE);
        assert(gm_vs_cache_observe_and_bind(&vc, sid, 4096u, 2048u, GM_PF_RGBA16Float,
                                            "HDRProcessor", 2010ull + i * 100ull, &img, &vs_id) == VK_SUCCESS);
        c2_ids[i] = vs_id;
        gm_vs_cache_mark_dirty(&vc, vs_id, 2020ull + i * 100ull);
        gm_vs_cache_put(&vc, vs_id);
    }
    assert(vc.class2_vram_bytes == (512ull << 20));

    /* 9th 64 MiB Class 2 surface fails closed (OOM -> host_import) because all 8 resident entries are dirty
     * and sync admission NEVER flushes dirty entries on ws_main_thread! */
    assert(gm_vs_cache_observe_and_bind(&vc, 4108u, 4096u, 2048u, GM_PF_RGBA16Float,
                                        "HDRProcessor", 3000ull, &img, &vs_id) == VK_INCOMPLETE);
    assert(gm_vs_cache_observe_and_bind(&vc, 4108u, 4096u, 2048u, GM_PF_RGBA16Float,
                                        "HDRProcessor", 3010ull, &img, &vs_id) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
    assert(vc.class2_vram_bytes == (512ull << 20));

    /* Mark oldest Class 2 entry clean -> next Class 2 admission evicts ONLY the clean LRU entry. */
    uint32_t dummy_flush = 0u;
    assert(gm_vs_cache_flush_one(&vc, c2_ids[0], count_flush_one_cb, &dummy_flush));
    assert(dummy_flush == 1u);
    assert(gm_vs_cache_observe_and_bind(&vc, 4109u, 4096u, 2048u, GM_PF_RGBA16Float,
                                        "HDRProcessor", 4000ull, &img, &vs_id) == VK_INCOMPLETE);
    assert(gm_vs_cache_observe_and_bind(&vc, 4109u, 4096u, 2048u, GM_PF_RGBA16Float,
                                        "HDRProcessor", 4010ull, &img, &vs_id) == VK_SUCCESS);
    gm_vs_cache_mark_dirty(&vc, vs_id, 4020ull);
    gm_vs_cache_put(&vc, vs_id);
    assert(vc.class2_vram_bytes == (512ull << 20));

    /* 5. WARN pressure (96 MiB cap): first prove failed readback fails closed (zero eviction,
     *    dirty_for_ios preserved, refcnt restored to 0, flushes_completed unchanged). */
    gm_vs_cache_set_vram_pressure(&vc, 1u);
    assert(gm_vs_cache_class2_over_cap(&vc));
    const uint64_t flushes_before_fail = vc.flushes_completed;
    vs_flush_rank_ctx_t fail_ctx = { .vkd = &vkd, .calls = 0u, .fail_flush = true };
    uint32_t evicted_fail = gm_vs_cache_evict_class2_for_pressure(
        &vc, vs_pressure_flush_acquires_queue_mu_cb, &fail_ctx);
    assert(evicted_fail == 0u && fail_ctx.calls == 8u);
    assert(vc.flushes_completed == flushes_before_fail);
    assert(vc.class2_vram_bytes == (512ull << 20));
    uint32_t dirty_c2_remaining = 0u;
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        if (vc.entries[i].occupied && vc.entries[i].admitted && vc.entries[i].is_class2) {
            assert(vc.entries[i].dirty_for_ios && vc.entries[i].refcnt == 0u);
            dirty_c2_remaining++;
        }
    }
    assert(dirty_c2_remaining == 8u);

    /* Succeeding pressure eviction flushes dirty entries outside surface_mu (acquires Rank 2
     * queue_mu inside callback) until class2_vram_bytes <= 96 MiB. */
    vs_flush_rank_ctx_t pctx = { .vkd = &vkd, .calls = 0u, .fail_flush = false };
    uint32_t evicted_warn = gm_vs_cache_evict_class2_for_pressure(
        &vc, vs_pressure_flush_acquires_queue_mu_cb, &pctx);
    assert(evicted_warn == 7u && pctx.calls == 7u);
    assert(vc.flushes_completed == flushes_before_fail + 7u);
    assert(vc.class2_vram_bytes == (64ull << 20));
    assert(!gm_vs_cache_class2_over_cap(&vc));

    /* 6. CRITICAL pressure (0 MiB cap): new Class 2 binds fail closed, pressure eviction drains to 0,
     *    while Class 1 display swapchain surface (sid 4000) stays untouched! */
    gm_vs_cache_set_vram_pressure(&vc, 2u);
    assert(gm_vs_cache_class2_over_cap(&vc));
    assert(gm_vs_cache_observe_and_bind(&vc, 4199u, 512u, 512u, GM_PF_BGRA8Unorm,
                                        "HDRProcessor", 5000ull, &img, &vs_id) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
    uint32_t evicted_crit = gm_vs_cache_evict_class2_for_pressure(
        &vc, vs_pressure_flush_acquires_queue_mu_cb, &pctx);
    assert(evicted_crit == 1u && pctx.calls == 8u);
    assert(vc.class2_vram_bytes == 0ull);
    assert(!gm_vs_cache_class2_over_cap(&vc));

    /* Class 1 display surface 4000 is still resident. */
    assert(gm_vs_cache_lookup_existing(&vc, 4000u, 4096u, 2048u, GM_PF_RGBA16Float,
                                       &img, &vs_id, &lay, NULL, NULL));
    assert(vs_id == c1_id);
    gm_vs_cache_put(&vc, vs_id);

    gm_vs_cache_destroy(&vc);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

typedef struct {
    gm_mutex_t *mu;
    uint32_t    calls;
} nested_cb_ctx_t;

static void nested_retire_locks_surface_cb(void *ctx) {
    nested_cb_ctx_t *c = (nested_cb_ctx_t *)ctx;
    gm_mutex_lock(c->mu);
    c->calls++;
    gm_mutex_unlock(c->mu);
}

static bool flush_with_concurrent_write_cb(void *ctx, const gm_vram_surf_entry_t *e) {
    gm_vram_surf_cache_t *vc = (gm_vram_surf_cache_t *)ctx;
    gm_vs_cache_mark_dirty(vc, e->vs_id, 5000ull);
    return true;
}

static void test_lock_order_nested_pool_alloc_and_capture_syms(void) {
    /* Verify capture symbol matching covers WindowServer CaptureSurface/CGXCapture paths. */
    assert(gm_vs_caller_is_capture("CaptureSurfaceMetal::Populate"));
    assert(gm_vs_caller_is_capture("WS::Capture::Readback"));
    assert(gm_vs_caller_is_capture("CGXCaptureWindowList"));

    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, true) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &vkd, 64ull << 20);
    gm_impcache_t ic;
    gm_impcache_init(&ic, &vkd, true, 0u);
    assert(ic.mu.rank == GM_LOCK_RANK_CACHE);

    /* Enqueue a completed retire callback that acquires a Rank-3 SURFACE mutex. */
    gm_mutex_t surf_mu;
    gm_mutex_init(&surf_mu, GM_LOCK_RANK_SURFACE, "test_surface_mu");
    nested_cb_ctx_t cb_ctx = { .mu = &surf_mu, .calls = 0u };
    uint64_t ser = gm_memory_pool_next_serial(&pool);
    gm_memory_pool_defer_callback(&pool, nested_retire_locks_surface_cb, &cb_ctx, ser);
    gm_memory_pool_complete_serial(&pool, ser);

    /* Calling gm_memory_pool_alloc while holding a Rank-3 lock MUST defer the callback
     * rather than running it inline and aborting in gm_lock_order_abort. */
    gm_mutex_lock(&surf_mu);
    gm_mem_alloc_t alloc;
    assert(gm_memory_pool_alloc(&pool, 0u, 4096ull, 256ull, false, false, true, &alloc) == VK_SUCCESS);
    assert(cb_ctx.calls == 0u);
    gm_memory_pool_free(&pool, &alloc, 0ull);
    gm_mutex_unlock(&surf_mu);

    /* Next top-level reap (lock depth 0) drains the deferred callback cleanly. */
    gm_memory_pool_reap(&pool, ser, 1000000ull);
    assert(cb_ctx.calls == 1u);

    /* Capture flush by iosurface_id must flush dirty Class 1 & Class 2 VRAM entries
     * regardless of view format, preserve dirty_for_ios if a concurrent write advances
     * write_gen mid-flush, and leave uncached capture destinations unpromoted. */
    gm_vram_surf_cache_t vc;
    gm_vs_cache_init(&vc, &vkd, &pool, true, false);
    VkImage c1_img = VK_NULL_HANDLE, c2_img = VK_NULL_HANDLE;
    uint64_t c1_id = 0ull, c2_id = 0ull;
    bool c1_new = false;
    VkImageLayout c1_lay = VK_IMAGE_LAYOUT_UNDEFINED;
    assert(gm_vs_cache_bind_display(&vc, 7701u, 1920u, 1080u, 80u, 1000ull,
                                    &c1_img, &c1_id, &c1_new, &c1_lay) == VK_SUCCESS);
    gm_vs_cache_mark_dirty(&vc, c1_id, 2000ull);
    assert(gm_vs_cache_observe_and_bind(&vc, 7702u, 512u, 512u, 80u, "SkyLight", 1000ull,
                                        &c2_img, &c2_id) == VK_INCOMPLETE);
    assert(gm_vs_cache_observe_and_bind(&vc, 7702u, 512u, 512u, 80u, "SkyLight", 2000ull,
                                        &c2_img, &c2_id) == VK_SUCCESS);
    gm_vs_cache_mark_dirty(&vc, c2_id, 3000ull);

    uint32_t flushed = 0u;
    assert(gm_vs_cache_flush_iosurface(&vc, 7701u, count_flush_one_cb, &flushed) == 1u);
    assert(flushed == 1u);
    /* Second capture flush of already-clean surface is a no-op. */
    assert(gm_vs_cache_flush_iosurface(&vc, 7701u, count_flush_one_cb, &flushed) == 0u);
    /* Concurrent write during flush preserves dirty_for_ios so next capture flushes again. */
    assert(gm_vs_cache_flush_iosurface(&vc, 7702u, flush_with_concurrent_write_cb, &vc) == 1u);
    assert(gm_vs_cache_flush_iosurface(&vc, 7702u, count_flush_one_cb, &flushed) == 1u);
    assert(flushed == 2u);
    assert(gm_vs_cache_flush_iosurface(&vc, 7702u, count_flush_one_cb, &flushed) == 0u);
    assert(gm_vs_cache_flush_iosurface(&vc, 9999u, count_flush_one_cb, &flushed) == 0u);

    gm_vs_cache_put(&vc, c1_id);
    gm_vs_cache_put(&vc, c2_id);
    gm_vs_cache_destroy(&vc);

    gm_mutex_destroy(&surf_mu);
    gm_impcache_destroy(&ic);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static char *read_text_file_alloc(const char *path);

static void test_display_pipe_sync_and_iosurface_policy(void) {
    /* 1. Unified DisplayPipe sync: WindowServer CBs with non-ioaccel_vram display surfaces
     *    wait for completion so fallback host_import / vs_flush writes reach DRAM before flip;
     *    pure ioaccel_vram or non-display WS CBs and non-WS clients stay async. */
    assert(!gm_cb_needs_display_pipe_sync(/*is_ws=*/true, /*has_non_ioaccel_disp=*/false));
    assert(gm_cb_needs_display_pipe_sync(/*is_ws=*/true, /*has_non_ioaccel_disp=*/true));
    assert(!gm_cb_needs_display_pipe_sync(/*is_ws=*/false, /*has_non_ioaccel_disp=*/true));
    assert(!gm_cb_needs_display_pipe_sync(/*is_ws=*/false, /*has_non_ioaccel_disp=*/false));

    /* 2. MTLTextureUsage write / render-target classification. */
    assert(gm_mtl_usage_allows_rt(0u));          /* MTLTextureUsageUnknown */
    assert(!gm_mtl_usage_allows_rt(1u));         /* ShaderRead only */
    assert(!gm_mtl_usage_allows_rt(2u));         /* ShaderWrite only */
    assert(gm_mtl_usage_allows_rt(4u));          /* RenderTarget */
    assert(gm_mtl_usage_allows_rt(1u | 4u));
    assert(gm_mtl_usage_allows_write(0u));       /* Unknown */
    assert(!gm_mtl_usage_allows_write(1u));      /* ShaderRead only */
    assert(gm_mtl_usage_allows_write(2u));       /* ShaderWrite */
    assert(gm_mtl_usage_allows_write(4u));       /* RenderTarget */
    assert(gm_mtl_usage_allows_write(1u | 2u));

    /* 3. IOSurface import preference: prefer ioaccel_vram unless already resident in vs_cache
     *    (preserving backing affinity so two wraps of the same IOSurfaceID never split-brain). */
    assert(gm_iosurface_prefer_ioaccel_vram(/*in_vs_cache=*/false, /*in_ioaccel_vram_cache=*/false));
    assert(gm_iosurface_prefer_ioaccel_vram(/*in_vs_cache=*/false, /*in_ioaccel_vram_cache=*/true));
    assert(!gm_iosurface_prefer_ioaccel_vram(/*in_vs_cache=*/true, /*in_ioaccel_vram_cache=*/true));
    assert(!gm_iosurface_prefer_ioaccel_vram(/*in_vs_cache=*/true, /*in_ioaccel_vram_cache=*/false));

    /* 4. Retired 0.3.0 _disp g_vsCache OPTIMAL+DCC standin & rdna4_vs_flush_one linear copyback:
     *    verify garnet_surface.m excludes tex->_disp from rdna4_vs_try_bind and drops rdna4_vs_flush_one
     *    while keeping generic host_import and DisplayPipe sync intact. */
    {
        char *surf_src = read_text_file_alloc("../garnet_surface.m");
        if (!surf_src) surf_src = read_text_file_alloc("src/garnet-metal/garnet_surface.m");
        assert(surf_src != NULL);
        assert(strstr(surf_src, "tex->_disp") != NULL);
        assert(strstr(surf_src, "gm_vs_cache_bind_display_owned_ex") == NULL);
        assert(strstr(surf_src, "rdna4_vs_flush_one") == NULL);
        free(surf_src);

        char *cb_src = read_text_file_alloc("../garnet_command_buffer.m");
        if (!cb_src) cb_src = read_text_file_alloc("src/garnet-metal/garnet_command_buffer.m");
        assert(cb_src != NULL);
        assert(strstr(cb_src, "rdna4_vs_flush_one") == NULL);
        assert(strstr(cb_src, "gm_disp_publish_needs_vs_flush") == NULL);
        assert(strstr(cb_src, "gm_cb_needs_display_pipe_sync(") != NULL);
        free(cb_src);
    }
}

static void test_impcache_byte_cap_lru_idle_and_active_protection(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, false) == VK_SUCCESS);
    /* Exercise floor budget (4 GiB VRAM -> 128 MiB app / 256 MiB WS) for 4 x 48 MiB eviction math. */
    vkd.bar.vram_bytes = 4ull << 30;

    gm_impcache_t app_c, ws_c;
    gm_impcache_init(&app_c, &vkd, false, 0u);
    gm_impcache_init(&ws_c, &vkd, true, 0u);
    assert(app_c.byte_cap == GM_IMPCACHE_APP_MIN_BYTE_CAP);
    assert(ws_c.byte_cap == GM_IMPCACHE_WS_MIN_BYTE_CAP);

    /* 1. LRU byte-cap eviction on idle entries: 4 x 48 MiB exceeds 128 MiB app cap. */
    const uint64_t surf_bytes = 48ull << 20;
    VkDeviceMemory mems[4] = { 0 };
    for (uint32_t i = 0u; i < 4u; ++i) {
        VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = 4096u };
        assert(vk.allocate_memory(vkd.dev, &mai, NULL, &mems[i]) == VK_SUCCESS);
        VkImage img = VK_NULL_HANDLE;
        VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        assert(vk.create_image(vkd.dev, &ici, NULL, &img) == VK_SUCCESS);
        gm_imp_key_t k = {
            .iosurface_id = 1000u + i, .width = 3840u, .height = 2160u,
            .mtl_fmt = 80u, .bytes_per_row = 16384u, .plane = 0u,
        };
        assert(gm_impcache_insert_sized(&app_c, &k, mems[i], img, NULL, NULL,
                                        surf_bytes, (uint64_t)(i + 1u) * 1000ull));
        gm_impcache_unref(&app_c, mems[i], (uint64_t)(i + 1u) * 1000ull);
        assert(app_c.cached_bytes <= GM_IMPCACHE_APP_BYTE_CAP);
    }
    assert(app_c.count == 2u);
    assert(app_c.cached_bytes == 2ull * surf_bytes);
    assert(app_c.evictions == 2ull);

    /* Oldest entries (1000, 1001) were evicted; newest entries (1002, 1003) still hit. */
    VkDeviceMemory got_m = VK_NULL_HANDLE;
    VkImage got_i = VK_NULL_HANDLE;
    bool inited = false;
    gm_imp_key_t k_old = { .iosurface_id = 1000u, .width = 3840u, .height = 2160u, .mtl_fmt = 80u, .bytes_per_row = 16384u };
    gm_imp_key_t k_new = { .iosurface_id = 1003u, .width = 3840u, .height = 2160u, .mtl_fmt = 80u, .bytes_per_row = 16384u };
    assert(!gm_impcache_lookup(&app_c, &k_old, 5000ull, &got_m, &got_i, &inited));
    assert(gm_impcache_lookup(&app_c, &k_new, 5000ull, &got_m, &got_i, &inited));
    gm_impcache_unref(&app_c, got_m, 5000ull);

    /* 2. Flush idle entries cleanly via UINT64_MAX (OOM flush path). */
    assert(gm_impcache_evict_idle(&app_c, UINT64_MAX) == 2u);
    assert(app_c.count == 0u && app_c.cached_bytes == 0ull);

    /* 3. Active-entry protection: 3 x 48 MiB active entries (144 MiB > 128 MiB) must NEVER be
     * evicted while refcnt > 0, then trim cleanly to <= byte_cap the instant unref drops refcnt. */
    VkDeviceMemory act_mems[3] = { 0 };
    for (uint32_t i = 0u; i < 3u; ++i) {
        VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = 4096u };
        assert(vk.allocate_memory(vkd.dev, &mai, NULL, &act_mems[i]) == VK_SUCCESS);
        VkImage img = VK_NULL_HANDLE;
        VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        assert(vk.create_image(vkd.dev, &ici, NULL, &img) == VK_SUCCESS);
        gm_imp_key_t k = {
            .iosurface_id = 2000u + i, .width = 3840u, .height = 2160u,
            .mtl_fmt = 80u, .bytes_per_row = 16384u, .plane = 0u,
        };
        assert(gm_impcache_insert_sized(&app_c, &k, act_mems[i], img, NULL, NULL,
                                        surf_bytes, 10000ull + (uint64_t)i * 1000ull));
    }
    assert(app_c.count == 3u && app_c.cached_bytes == 3ull * surf_bytes);
    assert(gm_impcache_evict_idle(&app_c, UINT64_MAX) == 0u);
    assert(app_c.count == 3u);

    /* Unref first active entry -> immediately evicted to restore cached_bytes <= byte_cap. */
    gm_impcache_unref(&app_c, act_mems[0], 20000ull);
    assert(app_c.count == 2u && app_c.cached_bytes == 2ull * surf_bytes);

    /* Unref remaining entries -> stay cached until GM_IMPCACHE_IDLE_NS expires, then evict cleanly. */
    gm_impcache_unref(&app_c, act_mems[1], 21000ull);
    gm_impcache_unref(&app_c, act_mems[2], 22000ull);
    assert(app_c.count == 2u);
    assert(gm_impcache_evict_idle(&app_c, 22000ull + GM_IMPCACHE_IDLE_NS - 1ull) == 1u);
    assert(app_c.count == 1u && app_c.cached_bytes == surf_bytes);
    assert(gm_impcache_evict_idle(&app_c, 22000ull + GM_IMPCACHE_IDLE_NS) == 1u);
    assert(app_c.count == 0u && app_c.cached_bytes == 0ull);

    gm_impcache_destroy(&ws_c);
    gm_impcache_destroy(&app_c);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static void test_impcache_vram_scaled_caps_and_resize(void) {
    /* Pure VRAM-scaled cap curve across 0 / 4 / 8 / 16 / 24 GiB VRAM pools. */
    assert(gm_impcache_byte_cap_for_vram(0ull, true) == (256ull << 20));
    assert(gm_impcache_byte_cap_for_vram(0ull, false) == (128ull << 20));
    assert(gm_impcache_byte_cap_for_vram(4ull << 30, true) == (256ull << 20));
    assert(gm_impcache_byte_cap_for_vram(4ull << 30, false) == (128ull << 20));
    assert(gm_impcache_byte_cap_for_vram(8ull << 30, true) == (512ull << 20));
    assert(gm_impcache_byte_cap_for_vram(8ull << 30, false) == (256ull << 20));
    assert(gm_impcache_byte_cap_for_vram(16ull << 30, true) == (1024ull << 20));
    assert(gm_impcache_byte_cap_for_vram(16ull << 30, false) == (512ull << 20));
    assert(gm_impcache_byte_cap_for_vram(24ull << 30, true) == (1024ull << 20));
    assert(gm_impcache_byte_cap_for_vram(24ull << 30, false) == (512ull << 20));

    /* NULL device falls back to minimum floor budgets cleanly. */
    gm_impcache_t null_ws, null_app;
    gm_impcache_init(&null_ws, NULL, true, 0u);
    gm_impcache_init(&null_app, NULL, false, 0u);
    assert(null_ws.byte_cap == GM_IMPCACHE_WS_MIN_BYTE_CAP);
    assert(null_app.byte_cap == GM_IMPCACHE_APP_MIN_BYTE_CAP);
    gm_impcache_destroy(&null_ws);
    gm_impcache_destroy(&null_app);

    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, false) == VK_SUCCESS);
    vkd.bar.vram_bytes = 16ull << 30;

    gm_impcache_t ws_c, app_c;
    gm_impcache_init(&ws_c, &vkd, true, 0u);
    gm_impcache_init(&app_c, &vkd, false, 0u);
    assert(ws_c.byte_cap == (1024ull << 20));
    assert(app_c.byte_cap == (512ull << 20));

    /* 5 x 80 MiB 4K surfaces (400 MiB) stay resident in 16 GiB WS & App budgets with 0 evictions. */
    const uint64_t surf_4k = 80ull << 20;
    VkDeviceMemory ws_mems[5] = { 0 };
    for (uint32_t i = 0u; i < 5u; ++i) {
        VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = 4096u };
        assert(vk.allocate_memory(vkd.dev, &mai, NULL, &ws_mems[i]) == VK_SUCCESS);
        VkImage img = VK_NULL_HANDLE;
        VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        assert(vk.create_image(vkd.dev, &ici, NULL, &img) == VK_SUCCESS);
        gm_imp_key_t k = {
            .iosurface_id = 3000u + i, .width = 3840u, .height = 2160u,
            .mtl_fmt = 80u, .bytes_per_row = 16384u, .plane = 0u,
        };
        assert(gm_impcache_insert_sized(&ws_c, &k, ws_mems[i], img, NULL, NULL,
                                        surf_4k, (uint64_t)(i + 1u) * 1000ull));
        if (i < 4u) {
            gm_impcache_unref(&ws_c, ws_mems[i], (uint64_t)(i + 1u) * 1000ull);
        }
    }
    assert(ws_c.count == 5u && ws_c.evictions == 0ull && ws_c.cached_bytes == 5ull * surf_4k);

    /* Dynamic resize down to 4 GiB floor (256 MiB WS) evicts oldest idle entries while protecting active entry #4. */
    gm_impcache_resize_budget(&ws_c, 4ull << 30, true);
    assert(ws_c.byte_cap == (256ull << 20));
    assert(ws_c.cached_bytes <= ws_c.byte_cap);
    assert(ws_c.evictions == 2ull && ws_c.count == 3u);
    gm_impcache_unref(&ws_c, ws_mems[4], 6000ull);

    gm_impcache_destroy(&ws_c);
    gm_impcache_destroy(&app_c);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static void test_buf_tex_linear_imported_default_and_killswitch(void) {
    assert(gm_buf_tex_linear_imported_policy_enabled(NULL));
    assert(gm_buf_tex_linear_imported_policy_enabled(""));
    assert(gm_buf_tex_linear_imported_policy_enabled("0"));
    assert(gm_buf_tex_linear_imported_policy_enabled("2"));
    assert(!gm_buf_tex_linear_imported_policy_enabled("1"));

    /* Default-ON permits writable imported host buffers; kill-switch disables them while keeping Managed dual-copy ON. */
    const int default_allow = gm_buf_tex_linear_imported_policy_enabled(NULL) ? 1 : 0;
    const int killed_allow = gm_buf_tex_linear_imported_policy_enabled("1") ? 1 : 0;
    assert(garnet_buf_tex_linear_backing_ok(0, 1, 0, default_allow) == 1);
    assert(garnet_buf_tex_linear_backing_ok(0, 1, 0, killed_allow) == 0);
    /* Read-only imported host buffers are always rejected for linear backing. */
    assert(garnet_buf_tex_linear_backing_ok(0, 1, 1, default_allow) == 0);
    /* Managed dual-copy buffers remain enabled regardless of imported kill-switch. */
    assert(garnet_buf_tex_linear_backing_ok(1, 0, 0, killed_allow) == 1);
}

static void test_ioaccel_shared_vram_wait_sched_and_idle_flush_policy(void) {
    /* Shared-VRAM IOAccelResource2 writes skip legacy DRAM staging when a GPU timeline exists,
     * fail closed if no GPU timeline is available, and keep legacy non-VS IOSurfaces synchronous. */
    assert(!gm_cb_iosurface_write_needs_staging_sync(false, true, true));
    assert(gm_cb_iosurface_write_needs_staging_sync(false, true, false));
    assert(gm_cb_iosurface_write_needs_staging_sync(false, false, true));
    assert(!gm_cb_iosurface_write_needs_staging_sync(true, false, false));

    /* waitUntilScheduled stays non-blocking for published shared-VRAM writes and WS async frames,
     * while remaining synchronous for legacy DRAM-staging handoffs. */
    assert(!gm_cb_wait_scheduled_needs_completion(false, false, false, false));
    assert(!gm_cb_wait_scheduled_needs_completion(false, true, false, true));
    assert(!gm_cb_wait_scheduled_needs_completion(false, true, true, false));
    assert(gm_cb_wait_scheduled_needs_completion(true, false, false, true));
    assert(gm_cb_wait_scheduled_needs_completion(false, true, false, false));

    /* Idle readback flush bypass: shared-VRAM surfaces never enroll (kernel pageoff handles
     * IOSurfaceLock on demand); WS OPTIMAL+DCC display surfaces skip idle desktop flushes and
     * only run when capture/Screen Sharing or explicit CPU readback is active. */
    assert(!gm_vs_idle_flush_should_run(true, false, false));
    assert(!gm_vs_idle_flush_should_run(true, true, false));
    assert(!gm_vs_idle_flush_should_run(true, false, true));
    assert(!gm_vs_idle_flush_should_run(false, false, false));
    assert(gm_vs_idle_flush_should_run(false, true, false));
    assert(gm_vs_idle_flush_should_run(false, false, true));
}

typedef struct {
    mock_vk_state_t *mock;
    bool             ran;
    uint32_t         live_images_at_cb;
} ioaccel_retire_probe_t;

static void on_ioaccel_vram_mem_retire_probe(void *ctx) {
    ioaccel_retire_probe_t *pr = (ioaccel_retire_probe_t *)ctx;
    pr->ran = true;
    pr->live_images_at_cb = mock_vk_live_count(pr->mock, 3u);
}

static void test_ioaccel_tex_preflight_and_deferred_retire(void) {
    /* 1. Minimum bytesPerRow helper: regular, packed, compressed, and invalid inputs. */
    assert(gm_tex_min_row_bytes(16u, 1u, 1u) == 16ull);
    assert(gm_tex_min_row_bytes(16u, 2u, 1u) == 32ull);
    assert(gm_tex_min_row_bytes(16u, 4u, 1u) == 64ull);     /* BGRA8 / BGR10A2 */
    assert(gm_tex_min_row_bytes(16u, 8u, 1u) == 128ull);    /* RGBA16F */
    assert(gm_tex_min_row_bytes(16u, 16u, 1u) == 256ull);   /* RGBA32F */
    assert(gm_tex_min_row_bytes(1u, 8u, 4u) == 8ull);       /* BC1 1px -> 1 block */
    assert(gm_tex_min_row_bytes(5u, 8u, 4u) == 16ull);      /* BC1 5px -> 2 blocks */
    assert(gm_tex_min_row_bytes(17u, 16u, 4u) == 80ull);    /* BC7 17px -> 5 blocks */
    assert(gm_tex_min_row_bytes(0u, 4u, 1u) == 0ull);
    assert(gm_tex_min_row_bytes(16u, 0u, 1u) == 0ull);
    assert(gm_tex_min_row_bytes(16u, 4u, 0u) == 0ull);

    /* Base valid 64x64 BGRA8 IOSurface with 256B-aligned stride. */
    const gm_ioaccel_tex_preflight_t valid = {
        .texture_type = GM_TEX_2D,
        .storage_mode = GM_STORAGE_SHARED,
        .width = 64u,
        .height = 64u,
        .depth = 1u,
        .mipmap_level_count = 1u,
        .array_length = 1u,
        .sample_count = 1u,
        .plane = 0u,
        .plane_count = 0u,
        .plane_width = 64u,
        .plane_height = 64u,
        .bytes_per_block = 4u,
        .block_dim = 1u,
        .is_compressed = false,
        .is_depth_stencil = false,
        .bytes_per_row = 256ull,
        .plane_offset = 0ull,
        .alloc_size = 256ull * 64ull,
        .linear_align = 16ull,
        .max_dim_2d = 16384u,
    };
    assert(gm_ioaccel_tex_preflight_ok(&valid));
    assert(!gm_ioaccel_tex_preflight_ok(NULL));

    /* 2. Arbitrary 16B/64B-aligned IOSurface bytesPerRow (16, 64, 128, 192, 448, 12400) MUST succeed
     *    when linear_align == 16 (matching iosurfaceTextureAlignmentBytes); unaligned bytesPerRow
     *    against linear_align (e.g. bpr=20 @ align=16, or bpr=64 @ align=256) MUST fail closed so
     *    Apple's _mtlValidateStrideTextureParameters cannot trigger MTLReportFailure/SIGABRT. */
    const uint64_t aligned_16b_bprs[] = { 16ull, 64ull, 128ull, 192ull, 448ull, 12400ull };
    for (size_t i = 0u; i < sizeof(aligned_16b_bprs) / sizeof(aligned_16b_bprs[0]); ++i) {
        gm_ioaccel_tex_preflight_t t = valid;
        t.width = (uint32_t)(aligned_16b_bprs[i] / 4ull);
        t.plane_width = t.width;
        t.bytes_per_row = aligned_16b_bprs[i];
        t.alloc_size = aligned_16b_bprs[i] * t.height;
        assert(gm_ioaccel_tex_preflight_ok(&t));
    }
    {
        gm_ioaccel_tex_preflight_t t = valid;
        t.width = 5u; t.plane_width = 5u; t.bytes_per_row = 20ull; t.alloc_size = 20ull * t.height;
        assert(!gm_ioaccel_tex_preflight_ok(&t)); /* 20 % 16 != 0 */

        t = valid;
        t.linear_align = 256ull;
        t.width = 16u; t.plane_width = 16u; t.bytes_per_row = 64ull; t.alloc_size = 64ull * t.height;
        assert(!gm_ioaccel_tex_preflight_ok(&t)); /* 64 % 256 != 0 */

        t = valid;
        t.linear_align = 24ull; /* non-power-of-two alignment */
        assert(!gm_ioaccel_tex_preflight_ok(&t));
    }

    /* Aligned strides (256, 512, 7680, 24064, 262144) succeed. */
    {
        gm_ioaccel_tex_preflight_t t = valid;
        t.width = 16u; t.plane_width = 16u; t.bytes_per_row = 256ull; t.alloc_size = 256ull * 64ull;
        assert(gm_ioaccel_tex_preflight_ok(&t));
        t.storage_mode = GM_STORAGE_MANAGED;
        assert(gm_ioaccel_tex_preflight_ok(&t));

        t.width = 1920u; t.height = 1080u; t.plane_width = 1920u; t.plane_height = 1080u;
        t.bytes_per_row = 7680ull; t.alloc_size = 7680ull * 1080ull;
        assert(gm_ioaccel_tex_preflight_ok(&t));

        t.width = 3008u; t.height = 1692u; t.plane_width = 3008u; t.plane_height = 1692u;
        t.bytes_per_block = 8u; t.bytes_per_row = 24064ull; t.alloc_size = 24064ull * 1692ull;
        assert(gm_ioaccel_tex_preflight_ok(&t));

        t.width = 16384u; t.height = 1u; t.plane_width = 16384u; t.plane_height = 1u;
        t.bytes_per_block = 16u; t.bytes_per_row = 262144ull; t.alloc_size = 262144ull;
        assert(gm_ioaccel_tex_preflight_ok(&t));
    }

    /* 3. Zero/insufficient stride, zero linearAlign, non-multiple of bpp, and max stride bounds. */
    {
        gm_ioaccel_tex_preflight_t t = valid;
        t.linear_align = 0ull;
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid;
        t.bytes_per_row = 0ull;
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid;
        t.width = 100u; t.plane_width = 100u; /* minRowBytes = 400 > 256 */
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid;
        t.linear_align = 2ull; t.bytes_per_row = 258ull; /* not divisible by bpp=4 */
        t.alloc_size = 258ull * 64ull;
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid;
        t.bytes_per_row = (uint64_t)valid.max_dim_2d * 4ull + 256ull;
        t.alloc_size = t.bytes_per_row * t.height;
        assert(!gm_ioaccel_tex_preflight_ok(&t));
    }

    /* 4. Planar YUV (NV12 / P010) and out-of-range planes MUST reject to host_import standin. */
    {
        gm_ioaccel_tex_preflight_t t = valid;
        t.plane_count = 2u; t.plane = 0u;
        assert(!gm_ioaccel_tex_preflight_ok(&t));
        t.plane = 1u;
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid;
        t.plane_count = 0u; t.plane = 1u;
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid;
        t.plane_count = 1u; t.plane = 0u;
        assert(gm_ioaccel_tex_preflight_ok(&t));
        t.plane = 1u;
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid;
        t.plane_width = 32u; /* texture width 64 > plane width 32 */
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        /* Sub-rect descriptor wraps (width < plane_width or height < plane_height)
         * and missing plane dimensions MUST reject to host_import standin so ioaccel_vram never
         * sends cropped dimensions to kernel IOACCEL_RES_IMPORT / pageon / pageoff. */
        t = valid;
        t.width = 32u; /* 32 < plane_width 64 */
        assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid;
        t.height = 32u; /* 32 < plane_height 64 */
        assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid;
        t.plane_width = 0u;
        assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid;
        t.plane_height = 0u;
        assert(!gm_ioaccel_tex_preflight_ok(&t));
    }

    /* 5. Non-2D, mipmapped, array, MSAA, 3D, and dimension bounds. */
    {
        const uint32_t bad_types[] = {
            GM_TEX_1D, GM_TEX_1D_ARRAY, GM_TEX_2D_ARRAY, GM_TEX_2D_MS,
            GM_TEX_CUBE, GM_TEX_CUBE_ARRAY, GM_TEX_3D, GM_TEX_2D_MS_ARR, GM_TEX_BUFFER
        };
        for (size_t i = 0u; i < sizeof(bad_types) / sizeof(bad_types[0]); ++i) {
            gm_ioaccel_tex_preflight_t t = valid;
            t.texture_type = bad_types[i];
            assert(!gm_ioaccel_tex_preflight_ok(&t));
        }
        gm_ioaccel_tex_preflight_t t = valid;
        t.mipmap_level_count = 2u; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.mipmap_level_count = 0u; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.array_length = 2u; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.sample_count = 4u; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.depth = 2u; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.width = 0u; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.height = 0u; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.width = 16385u; t.plane_width = 16385u; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.height = 16385u; t.plane_height = 16385u; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.max_dim_2d = 0u; assert(!gm_ioaccel_tex_preflight_ok(&t));
    }

    /* 6. storageMode (Shared/Managed/Private valid; Memoryless/unknown rejected) and BC/DS. */
    {
        gm_ioaccel_tex_preflight_t t = valid;
        t.storage_mode = GM_STORAGE_PRIVATE;
        assert(gm_ioaccel_tex_preflight_ok(&t));
        t.storage_mode = GM_STORAGE_MEMORYLESS;
        assert(!gm_ioaccel_tex_preflight_ok(&t));
        t.storage_mode = 4u;
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid; t.is_compressed = true; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.block_dim = 4u; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.is_depth_stencil = true; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.bytes_per_block = 0u; assert(!gm_ioaccel_tex_preflight_ok(&t));
    }

    /* 7. Plane offset alignment & allocSize bounds (overflow-safe). */
    {
        gm_ioaccel_tex_preflight_t t = valid;
        t.alloc_size = valid.bytes_per_row * valid.height - 1ull;
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid;
        t.plane_offset = 4096ull;
        t.alloc_size = 4096ull + valid.bytes_per_row * valid.height;
        assert(gm_ioaccel_tex_preflight_ok(&t));

        t.alloc_size = 4096ull + valid.bytes_per_row * valid.height - 1ull;
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid;
        t.plane_offset = 8ull; /* not 16B aligned */
        t.alloc_size = 8ull + valid.bytes_per_row * valid.height;
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid;
        t.plane_offset = t.alloc_size + 256ull;
        assert(!gm_ioaccel_tex_preflight_ok(&t));
    }

    /* 8. ioaccel_vram deferred teardown ordering: views & image destroy strictly before vkFreeMemory cb. */
    {
        mock_vk_state_t mock;
        mock_vk_init(&mock);
        mock_vk_bind_current(&mock);
        gm_vk_dispatch_t vk;
        gm_platform_ops_t plat;
        mock_vk_fill_dispatch(&vk);
        mock_vk_fill_platform(&mock, &plat);

        gm_vk_device_t vkd;
        assert(gm_vk_device_open(&vkd, &vk, &plat, false) == VK_SUCCESS);
        gm_memory_pool_t pool;
        gm_memory_pool_init(&pool, &vkd, 0u);

        VkImageCreateInfo ici = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_B8G8R8A8_UNORM,
            .extent = { 64u, 64u, 1u },
            .mipLevels = 1u,
            .arrayLayers = 1u,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_LINEAR,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        };
        VkImage img = VK_NULL_HANDLE;
        assert(vkd.vk.create_image(vkd.dev, &ici, NULL, &img) == VK_SUCCESS && img != VK_NULL_HANDLE);

        const uint32_t live_before_retire = mock_vk_live_count(&mock, 3u);
        assert(live_before_retire >= 1u);

        const uint64_t ser = gm_memory_pool_next_serial(&pool);
        ioaccel_retire_probe_t probe = { .mock = &mock, .live_images_at_cb = 99u };
        gm_memory_pool_defer_image(&pool, img, VK_NULL_HANDLE, VK_NULL_HANDLE, 0ull, 0u, false, ser);
        gm_memory_pool_defer_callback(&pool, on_ioaccel_vram_mem_retire_probe, &probe, ser);

        /* Must remain deferred while GPU serial is still in flight. */
        assert(!probe.ran);
        assert(mock_vk_live_count(&mock, 3u) == live_before_retire);

        /* Once GPU completes serial, views & image destroy BEFORE memory-free callback fires. */
        gm_memory_pool_complete_serial(&pool, ser);
        gm_memory_pool_reap(&pool, ser, 1000000ull);
        assert(probe.ran);
        assert(probe.live_images_at_cb == 0u);

        gm_memory_pool_destroy(&pool);
        gm_vk_device_close(&vkd);
        assert(mock_vk_assert_no_leaks(&mock));
        mock_vk_destroy(&mock);
    }

    /* 9. Source-order pin: ioaccel_vram preflight runs before super IOSurface init, and
     * [dev lazyInitialize] runs before checking [dev sharedRef] != NULL. */
    {
        FILE *fp = fopen("../garnet_textures.m", "rb");
        if (!fp) fp = fopen("src/garnet-metal/garnet_textures.m", "rb");
        assert(fp != NULL);
        assert(fseek(fp, 0, SEEK_END) == 0);
        long flen = ftell(fp);
        assert(flen > 0);
        rewind(fp);
        char *buf = (char *)malloc((size_t)flen + 1u);
        assert(buf != NULL);
        assert(fread(buf, 1u, (size_t)flen, fp) == (size_t)flen);
        buf[flen] = '\0';
        fclose(fp);

        const char *fn = strstr(buf, "- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d\n"
                                     "                     iosurface:(IOSurfaceRef)iosurface plane:(NSUInteger)plane {");
        assert(fn != NULL);
        const char *preflight = strstr(fn, "gm_ioaccel_tex_preflight_ok(&pathAPreflight)");
        const char *lazy = strstr(fn, "@selector(lazyInitialize)");
        const char *shared_ref = strstr(fn, "@selector(sharedRef)");
        const char *super_init = strstr(fn, "self = [super initWithDevice:dev");
        assert(preflight != NULL && lazy != NULL && shared_ref != NULL && super_init != NULL);
        assert(preflight < lazy && lazy < shared_ref && shared_ref < super_init);

        /* Source pin: gm_ioaccel_vram_import_vk_resources creates images unconditionally via
         * VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT (retired VK_IMAGE_TILING_LINEAR fallback in 0.3.0). */
        const char *imp_fn = strstr(buf, "static BOOL gm_ioaccel_vram_import_vk_resources(");
        assert(imp_fn != NULL);
        const char *imp_end = strstr(imp_fn, "\nstatic ");
        const char *drm_pos = strstr(imp_fn, "VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT");
        const char *lin_pos = strstr(imp_fn, "if (img == VK_NULL_HANDLE");
        assert(drm_pos != NULL && (!imp_end || drm_pos < imp_end));
        assert(lin_pos == NULL || (imp_end && lin_pos > imp_end));
        free(buf);
    }

    /* 10. NoCopy deallocator tile pooling eligibility, _bufLinear per-CB host barrier policy,
     * and non-linear buffer-backed texture skipZero eligibility. */
    {
        /* Pooling allowed ONLY for deallocator-owned read-only tiles <= 2 MiB (kill-switchable). */
        assert(gm_nocopy_tile_pool_eligible(true, 1u /* ShaderRead */, 262144ull,
                                            GM_NOCOPY_TILE_POOL_MAX_BYTES, false));
        assert(gm_nocopy_tile_pool_eligible(true, 1u | 16u /* ShaderRead|PixelFormatView */,
                                            GM_NOCOPY_TILE_POOL_MAX_BYTES,
                                            GM_NOCOPY_TILE_POOL_MAX_BYTES, false));
        /* deallocator == nil MUST stay true NoCopy (caller can mutate ptr in-place). */
        assert(!gm_nocopy_tile_pool_eligible(false, 1u, 262144ull,
                                             GM_NOCOPY_TILE_POOL_MAX_BYTES, false));
        /* Unknown (0), ShaderWrite (2), and RenderTarget (4) usages MUST stay true NoCopy. */
        assert(!gm_nocopy_tile_pool_eligible(true, 0u, 262144ull,
                                             GM_NOCOPY_TILE_POOL_MAX_BYTES, false));
        assert(!gm_nocopy_tile_pool_eligible(true, 1u | 2u, 262144ull,
                                             GM_NOCOPY_TILE_POOL_MAX_BYTES, false));
        assert(!gm_nocopy_tile_pool_eligible(true, 1u | 4u, 262144ull,
                                             GM_NOCOPY_TILE_POOL_MAX_BYTES, false));
        /* Over-cap, zero-length, and kill-switch reject cleanly. */
        assert(!gm_nocopy_tile_pool_eligible(true, 1u, GM_NOCOPY_TILE_POOL_MAX_BYTES + 1ull,
                                             GM_NOCOPY_TILE_POOL_MAX_BYTES, false));
        assert(!gm_nocopy_tile_pool_eligible(true, 1u, 0ull,
                                             GM_NOCOPY_TILE_POOL_MAX_BYTES, false));
        assert(!gm_nocopy_tile_pool_eligible(true, 1u, 262144ull,
                                             GM_NOCOPY_TILE_POOL_MAX_BYTES, true));

        /* Writable _bufLinear textures require a HOST_WRITE preamble barrier on EVERY CB
         * (including after initial PREINITIALIZED -> GENERAL transition on UMQ), while
         * read-only _bufLinear textures only need the initial transition. */
        assert(gm_buf_tex_linear_needs_host_barrier(true, false, false, VK_IMAGE_LAYOUT_PREINITIALIZED));
        assert(gm_buf_tex_linear_needs_host_barrier(true, false, true, VK_IMAGE_LAYOUT_GENERAL));
        assert(gm_buf_tex_linear_needs_host_barrier(true, true, false, VK_IMAGE_LAYOUT_PREINITIALIZED));
        assert(!gm_buf_tex_linear_needs_host_barrier(true, true, true, VK_IMAGE_LAYOUT_GENERAL));
        assert(!gm_buf_tex_linear_needs_host_barrier(false, false, false, VK_IMAGE_LAYOUT_PREINITIALIZED));

        /* Non-linear fallback OPTIMAL textures can skip rdna4_mem_zero_reused() iff single-level
         * single-slice 2D 1x MSAA (100% overwritten by gm_record_buffer_to_2d_image_ex). */
        assert(gm_buf_tex_fallback_skip_zero_ok(GM_TEX_2D, 1u, 1u, 1u, 1u));
        assert(!gm_buf_tex_fallback_skip_zero_ok(GM_TEX_2D, 2u, 1u, 1u, 1u));
        assert(!gm_buf_tex_fallback_skip_zero_ok(GM_TEX_2D, 1u, 2u, 1u, 1u));
        assert(!gm_buf_tex_fallback_skip_zero_ok(GM_TEX_2D, 1u, 1u, 2u, 1u));
        assert(!gm_buf_tex_fallback_skip_zero_ok(GM_TEX_2D, 1u, 1u, 1u, 4u));
        assert(!gm_buf_tex_fallback_skip_zero_ok(GM_TEX_3D, 1u, 1u, 1u, 1u));
        assert(!gm_buf_tex_fallback_skip_zero_ok(GM_TEX_2D_ARRAY, 1u, 1u, 1u, 1u));
        assert(!gm_buf_tex_fallback_skip_zero_ok(GM_TEX_CUBE, 1u, 1u, 1u, 1u));
    }

    /* 11. Shared-texture IOSurface layout (copyIOSurfaceSharedTextureProperties:) and
     * end-to-end round-trip into ioaccel_vram preflight with MTLStorageModePrivate. */
    {
        gm_shared_tex_iosurface_props_t lay;
        assert(!gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_BGRA8Unorm, 256u, 256u, 1u,
                                               1u, 1u, 1u, 4u, false, false, 256ull, 16384u, NULL));

        /* Unaligned width (16x16 BGRA8 -> min 64B -> aligned up to 256B, page-aligned 4096B). */
        assert(gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_BGRA8Unorm, 16u, 16u, 1u,
                                              1u, 1u, 1u, 4u, false, false, 256ull, 16384u, &lay));
        assert(lay.width == 16u && lay.height == 16u && lay.bytes_per_element == 4u);
        assert(lay.bytes_per_row == 256u && lay.alloc_size == 4096ull);
        assert(lay.iosurface_pixel_format == 0x42475241u); /* 'BGRA' */

        /* Round-trip into ioaccel_vram preflight with MTLStorageModePrivate MUST succeed. */
        gm_ioaccel_tex_preflight_t rt = {
            .texture_type = GM_TEX_2D,
            .storage_mode = GM_STORAGE_PRIVATE,
            .width = lay.width,
            .height = lay.height,
            .depth = 1u,
            .mipmap_level_count = 1u,
            .array_length = 1u,
            .sample_count = 1u,
            .plane = 0u,
            .plane_count = 0u,
            .plane_width = lay.width,
            .plane_height = lay.height,
            .bytes_per_block = lay.bytes_per_element,
            .block_dim = 1u,
            .is_compressed = false,
            .is_depth_stencil = false,
            .bytes_per_row = lay.bytes_per_row,
            .plane_offset = 0ull,
            .alloc_size = lay.alloc_size,
            .linear_align = 256ull,
            .max_dim_2d = 16384u,
        };
        assert(gm_ioaccel_tex_preflight_ok(&rt));

        /* Non-power-of-two 300x200 BGRA8: minRow=1200 -> bpr=1280, allocSize=align4k(256000)=258048. */
        assert(gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_RGBA8Unorm_sRGB, 300u, 200u, 1u,
                                              1u, 1u, 1u, 4u, false, false, 256ull, 16384u, &lay));
        assert(lay.bytes_per_row == 1280u && lay.alloc_size == 258048ull);
        assert(lay.iosurface_pixel_format == 0x52474241u); /* 'RGBA' */

        /* FourCC coverage: RGBA16F, BGR10A2, RGB10A2, R8, RG8, and generic RGBA32F (FourCC 0). */
        assert(gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_RGBA16Float, 64u, 64u, 1u,
                                              1u, 1u, 1u, 8u, false, false, 256ull, 16384u, &lay));
        assert(lay.bytes_per_row == 512u && lay.iosurface_pixel_format == 0x52476841u);
        assert(gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_BGR10A2Unorm, 64u, 64u, 1u,
                                              1u, 1u, 1u, 4u, false, false, 256ull, 16384u, &lay));
        assert(lay.iosurface_pixel_format == 0x6C313072u);
        assert(gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_RGB10A2Unorm, 64u, 64u, 1u,
                                              1u, 1u, 1u, 4u, false, false, 256ull, 16384u, &lay));
        assert(lay.iosurface_pixel_format == 0x5231306Bu);
        assert(gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_R8Unorm, 64u, 64u, 1u,
                                              1u, 1u, 1u, 1u, false, false, 256ull, 16384u, &lay));
        assert(lay.bytes_per_row == 256u && lay.iosurface_pixel_format == 0x4C303038u);
        assert(gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_RG8Unorm, 64u, 64u, 1u,
                                              1u, 1u, 1u, 2u, false, false, 256ull, 16384u, &lay));
        assert(lay.bytes_per_row == 256u && lay.iosurface_pixel_format == 0x32433038u);
        assert(gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_RGBA32Float, 64u, 64u, 1u,
                                              1u, 1u, 1u, 16u, false, false, 256ull, 16384u, &lay));
        assert(lay.bytes_per_row == 1024u && lay.iosurface_pixel_format == 0u);

        /* Reject non-2D, mipmapped, array, MSAA, 3D, compressed, depth/stencil, and out-of-bounds. */
        assert(!gm_shared_tex_iosurface_layout(GM_TEX_3D, GM_PF_BGRA8Unorm, 64u, 64u, 1u,
                                               1u, 1u, 1u, 4u, false, false, 256ull, 16384u, &lay));
        assert(!gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_BGRA8Unorm, 64u, 64u, 1u,
                                               2u, 1u, 1u, 4u, false, false, 256ull, 16384u, &lay));
        assert(!gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_BGRA8Unorm, 64u, 64u, 1u,
                                               1u, 2u, 1u, 4u, false, false, 256ull, 16384u, &lay));
        assert(!gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_BGRA8Unorm, 64u, 64u, 1u,
                                               1u, 1u, 4u, 4u, false, false, 256ull, 16384u, &lay));
        assert(!gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_BC1_RGBA, 64u, 64u, 1u,
                                               1u, 1u, 1u, 8u, true, false, 256ull, 16384u, &lay));
        assert(!gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_Depth32Float, 64u, 64u, 1u,
                                               1u, 1u, 1u, 4u, false, true, 256ull, 16384u, &lay));
        assert(!gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_BGRA8Unorm, 16385u, 64u, 1u,
                                               1u, 1u, 1u, 4u, false, false, 256ull, 16384u, &lay));

        /* Source pin: GarnetDevice implements copyIOSurfaceSharedTextureProperties:. */
        FILE *dfp = fopen("../garnet_device.m", "rb");
        if (!dfp) dfp = fopen("src/garnet-metal/garnet_device.m", "rb");
        assert(dfp != NULL);
        assert(fseek(dfp, 0, SEEK_END) == 0);
        long dlen = ftell(dfp);
        assert(dlen > 0);
        rewind(dfp);
        char *dbuf = (char *)malloc((size_t)dlen + 1u);
        assert(dbuf != NULL);
        assert(fread(dbuf, 1u, (size_t)dlen, dfp) == (size_t)dlen);
        dbuf[dlen] = '\0';
        fclose(dfp);
        assert(strstr(dbuf, "- (NSMutableDictionary *)copyIOSurfaceSharedTextureProperties:(MTLTextureDescriptor *)desc") != NULL);
        assert(strstr(dbuf, "kIOSurfaceAllocSize") != NULL);
        free(dbuf);
    }
}

typedef struct {
    uint32_t destroyed_count;
    VkDeviceMemory last_mem;
    gm_ioaccel_vram_cache_t *cache;
} test_ioaccel_vram_destroy_ctx_t;

static void test_ioaccel_vram_destroy_cb(void *ctx, const gm_ioaccel_vram_val_t *val) {
    test_ioaccel_vram_destroy_ctx_t *dc = (test_ioaccel_vram_destroy_ctx_t *)ctx;
    assert(dc != NULL && val != NULL);
    /* Verify destructor runs strictly outside cache->mu (re-acquiring mu must not deadlock). */
    gm_mutex_lock(&dc->cache->mu);
    gm_mutex_unlock(&dc->cache->mu);
    dc->destroyed_count++;
    dc->last_mem = val->vram_mem;
}

typedef struct {
    uint32_t id;
    uint32_t refs;
} test_staging_buf_t;

static void *test_staging_retain(void *p) {
    test_staging_buf_t *b = (test_staging_buf_t *)p;
    assert(b != NULL && b->refs > 0u);
    b->refs++;
    return b;
}

static void test_staging_release(void *p) {
    test_staging_buf_t *b = (test_staging_buf_t *)p;
    assert(b != NULL && b->refs > 0u);
    b->refs--;
}

static void test_ioaccel_vram_cache_staging_cache_and_import_preflight(void) {
    /* 1. Escape hatch env parser (default-ON, disabled iff == "1"). */
    assert(gm_ioaccel_vram_cache_env_enabled(NULL));
    assert(gm_ioaccel_vram_cache_env_enabled(""));
    assert(gm_ioaccel_vram_cache_env_enabled("0"));
    assert(gm_ioaccel_vram_cache_env_enabled("10"));
    assert(!gm_ioaccel_vram_cache_env_enabled("1"));

    /* 2. VRAM-scaled byte caps for WindowServer and apps. */
    assert(gm_ioaccel_vram_byte_cap_for_vram(4ull << 30, true) == GM_IOACCEL_VRAM_WS_MIN_BYTES);
    assert(gm_ioaccel_vram_byte_cap_for_vram(16ull << 30, true) == GM_IOACCEL_VRAM_WS_MAX_BYTES);
    assert(gm_ioaccel_vram_byte_cap_for_vram(8ull << 30, false) == (256ull << 20));
    assert(gm_ioaccel_vram_byte_cap_for_vram(4ull << 30, false) == GM_IOACCEL_VRAM_APP_MIN_BYTES);

    /* 3. Shared-VRAM IOAccel cache: hit/miss, layout persistence, active refcnt protection,
     *    recycled iosurface_id invalidation, sibling view preservation, TTL & pressure shed. */
    gm_ioaccel_vram_cache_t cache;
    test_ioaccel_vram_destroy_ctx_t dctx = { .destroyed_count = 0u, .last_mem = VK_NULL_HANDLE, .cache = &cache };
    gm_ioaccel_vram_cache_init(&cache, 4ull << 30, false, test_ioaccel_vram_destroy_cb, &dctx);
    assert(cache.cap == GM_IOACCEL_VRAM_APP_CAP && cache.byte_cap == (128ull << 20));

    const uint64_t t0 = UINT64_C(10000000000);
    gm_ioaccel_vram_key_t k1 = {
        .iosurface_id = 42u, .pixel_format = GM_PF_BGRA8Unorm,
        .width = 1920u, .height = 1080u, .bytes_per_row = 7680u,
        .usage = 1u, .plane = 0u, .swizzle_packed = 0u,
        .alloc_size = 7680ull * 1080ull, .host_base = (uintptr_t)0x200000u,
    };
    gm_ioaccel_vram_val_t v1 = {
        .vram_mem = (VkDeviceMemory)(uintptr_t)0x1001u,
        .img = (VkImage)(uintptr_t)0x2001u,
        .view = (VkImageView)(uintptr_t)0x3001u,
        .anchor = (void *)(uintptr_t)0x4001u,
        .iosurface = (void *)(uintptr_t)0x5001u,
        .ioaccel_resource_id = 701u, .bo_handle = 801u,
        .bo_size = 64ull << 20, .vram_pitch = 7680u,
        .layout = VK_IMAGE_LAYOUT_PREINITIALIZED, .synced_seed = 5u,
    };
    gm_ioaccel_vram_val_t out;
    assert(!gm_ioaccel_vram_cache_lookup(&cache, &k1, t0, 0u, &out));
    assert(cache.misses == 1u);

    uint64_t gen1 = 0ull;
    assert(gm_ioaccel_vram_cache_insert(&cache, &k1, &v1, t0, 0u, &gen1) && gen1 == 1ull);
    assert(cache.count == 1u && cache.cached_bytes == (64ull << 20));
    /* Duplicate concurrent insert is declined cleanly without leaking or duplicating slots. */
    assert(!gm_ioaccel_vram_cache_insert(&cache, &k1, &v1, t0, 0u, NULL));
    assert(cache.count == 1u);

    /* Layout update persists across cache hits. */
    gm_ioaccel_vram_cache_set_layout(&cache, v1.vram_mem, VK_IMAGE_LAYOUT_GENERAL);
    assert(gm_ioaccel_vram_cache_lookup(&cache, &k1, t0 + 1000ull, 0u, &out));
    assert(out.vram_mem == v1.vram_mem && out.img == v1.img && out.view == v1.view &&
           out.ioaccel_resource_id == 701u && out.bo_handle == 801u &&
           out.layout == VK_IMAGE_LAYOUT_GENERAL && out.generation == gen1);
    assert(cache.hits == 1u);

    /* Sibling pixelFormat view on the same live IOSurface coexists without invalidating k1. */
    gm_ioaccel_vram_key_t k1_srgb = k1;
    k1_srgb.pixel_format = GM_PF_BGRA8Unorm_sRGB;
    gm_ioaccel_vram_val_t v1_srgb = v1;
    v1_srgb.vram_mem = (VkDeviceMemory)(uintptr_t)0x1002u;
    v1_srgb.img = (VkImage)(uintptr_t)0x2002u;
    v1_srgb.view = (VkImageView)(uintptr_t)0x3002u;
    v1_srgb.bo_size = 32ull << 20;
    assert(gm_ioaccel_vram_cache_insert(&cache, &k1_srgb, &v1_srgb, t0 + 2000ull, 0u, NULL));
    assert(cache.count == 2u && cache.invalidations == 0u);

    /* Active entries (refcnt > 0) are NEVER evicted by TTL or critical VRAM pressure. */
    assert(gm_ioaccel_vram_cache_evict_idle(&cache, t0 + GM_IOACCEL_VRAM_IDLE_TTL_NS + 10ull, 2u) == 0u);
    assert(cache.count == 2u && dctx.destroyed_count == 0u);

    /* Drop k1_srgb refcnt to 0; k1 still has refcnt == 2 (insert + lookup). */
    gm_ioaccel_vram_cache_unref(&cache, v1_srgb.vram_mem, t0 + 3000ull, 0u);
    assert(dctx.destroyed_count == 0u);

    /* Recycled iosurface_id=42 with new geometry immediately evicts idle k1_srgb and marks
     * active k1 stale so no future lookup can alias stale VRAM! */
    gm_ioaccel_vram_key_t k1_recycled = k1;
    k1_recycled.width = 2560u;
    k1_recycled.bytes_per_row = 10240u;
    k1_recycled.alloc_size = 10240ull * 1080ull;
    assert(!gm_ioaccel_vram_cache_lookup(&cache, &k1_recycled, t0 + 4000ull, 0u, &out));
    assert(dctx.destroyed_count == 1u && dctx.last_mem == v1_srgb.vram_mem);
    assert(cache.invalidations == 2u);
    /* Original k1 is now stale so even an exact-key lookup misses until retired. */
    assert(!gm_ioaccel_vram_cache_lookup(&cache, &k1, t0 + 4500ull, 0u, &out));

    /* First unref leaves refcnt=1 (still in-flight); second unref drops refcnt=0 -> immediate destroy! */
    gm_ioaccel_vram_cache_unref(&cache, v1.vram_mem, t0 + 5000ull, 0u);
    assert(dctx.destroyed_count == 1u);
    gm_ioaccel_vram_cache_unref(&cache, v1.vram_mem, t0 + 5500ull, 0u);
    assert(dctx.destroyed_count == 2u && dctx.last_mem == v1.vram_mem && cache.count == 0u);

    /* LRU byte-cap eviction (128 MiB cap: two 64 MiB entries fit; 3rd evicts oldest idle). */
    gm_ioaccel_vram_key_t ka = k1, kb = k1, kc = k1;
    ka.iosurface_id = 101u; kb.iosurface_id = 102u; kc.iosurface_id = 103u;
    gm_ioaccel_vram_val_t va = v1, vb = v1, vc = v1;
    va.vram_mem = (VkDeviceMemory)(uintptr_t)0x1101u;
    vb.vram_mem = (VkDeviceMemory)(uintptr_t)0x1102u;
    vc.vram_mem = (VkDeviceMemory)(uintptr_t)0x1103u;
    assert(gm_ioaccel_vram_cache_insert(&cache, &ka, &va, t0 + 10000ull, 0u, NULL));
    gm_ioaccel_vram_cache_unref(&cache, va.vram_mem, t0 + 10001ull, 0u);
    assert(gm_ioaccel_vram_cache_insert(&cache, &kb, &vb, t0 + 20000ull, 0u, NULL));
    gm_ioaccel_vram_cache_unref(&cache, vb.vram_mem, t0 + 20001ull, 0u);
    assert(cache.count == 2u && cache.cached_bytes == (128ull << 20));
    assert(gm_ioaccel_vram_cache_insert(&cache, &kc, &vc, t0 + 30000ull, 0u, NULL));
    assert(cache.count == 2u && dctx.destroyed_count == 3u && dctx.last_mem == va.vram_mem);

    /* HIGH VRAM pressure shrinks TTL to 0.5 s; CRITICAL immediately sheds idle entries. */
    gm_ioaccel_vram_cache_unref(&cache, vc.vram_mem, t0 + 30001ull, 0u);
    assert(gm_ioaccel_vram_cache_evict_idle(&cache, t0 + 20001ull + GM_IOACCEL_VRAM_HIGH_TTL_NS, 1u) == 1u);
    assert(dctx.destroyed_count == 4u && dctx.last_mem == vb.vram_mem);
    assert(gm_ioaccel_vram_cache_evict_idle(&cache, t0 + 30002ull, 2u) == 1u);
    assert(dctx.destroyed_count == 5u && dctx.last_mem == vc.vram_mem && cache.count == 0u);

    /* Explicit invalidation by iosurface_id. */
    assert(gm_ioaccel_vram_cache_insert(&cache, &ka, &va, t0 + 40000ull, 0u, NULL));
    gm_ioaccel_vram_cache_unref(&cache, va.vram_mem, t0 + 40001ull, 0u);
    assert(gm_ioaccel_vram_cache_invalidate_id(&cache, ka.iosurface_id) == 1u);
    assert(dctx.destroyed_count == 6u && cache.count == 0u);

    gm_ioaccel_vram_cache_destroy(&cache);
    assert(dctx.destroyed_count == 6u);

    /* 4. Short-TTL negative import cache. */
    gm_ioaccel_vram_neg_cache_t neg;
    gm_ioaccel_vram_neg_cache_init(&neg);
    assert(!gm_ioaccel_vram_neg_cache_contains(&neg, 77u, 1280u, 720u, 5120u, t0));
    gm_ioaccel_vram_neg_cache_record(&neg, 77u, 1280u, 720u, 5120u, t0);
    assert(gm_ioaccel_vram_neg_cache_contains(&neg, 77u, 1280u, 720u, 5120u, t0 + 1000ull));
    /* Recycled geometry clears negative record immediately. */
    assert(!gm_ioaccel_vram_neg_cache_contains(&neg, 77u, 1920u, 1080u, 7680u, t0 + 2000ull));
    assert(!gm_ioaccel_vram_neg_cache_contains(&neg, 77u, 1280u, 720u, 5120u, t0 + 3000ull));
    /* Expiry after 2 s TTL. */
    gm_ioaccel_vram_neg_cache_record(&neg, 78u, 1000u, 500u, 4096u, t0);
    assert(!gm_ioaccel_vram_neg_cache_contains(&neg, 78u, 1000u, 500u, 4096u, t0 + GM_IOACCEL_VRAM_NEG_TTL_NS));
    gm_ioaccel_vram_neg_cache_destroy(&neg);

    /* 5. Standin zero-copy host-imported _iosStaging LRU cache. */
    gm_ios_staging_cache_t sc;
    gm_ios_staging_cache_init(&sc, false, test_staging_retain, test_staging_release);
    test_staging_buf_t sb1 = { .id = 1u, .refs = 1u };
    test_staging_buf_t sb2 = { .id = 2u, .refs = 1u };
    gm_ios_staging_key_t sk1 = {
        .iosurface_id = 500u, .plane = 0u,
        .host_ptr = (uintptr_t)0x400000u,
        .stage_len = 12400ull * 1800ull, .alloc_size = 12400ull * 1800ull,
    };
    assert(gm_ios_staging_cache_lookup(&sc, &sk1, t0) == NULL);
    assert(gm_ios_staging_cache_insert(&sc, &sk1, &sb1, t0));
    test_staging_buf_t *got = (test_staging_buf_t *)gm_ios_staging_cache_lookup(&sc, &sk1, t0 + 1000ull);
    assert(got == &sb1 && sb1.refs == 2u && sc.hits == 1u);
    test_staging_release(got);
    assert(sb1.refs == 1u);
    /* Recycled iosurface_id=500 with different host_ptr immediately drops sb1. */
    gm_ios_staging_key_t sk1_new = sk1;
    sk1_new.host_ptr = (uintptr_t)0x500000u;
    assert(gm_ios_staging_cache_lookup(&sc, &sk1_new, t0 + 2000ull) == NULL);
    assert(sb1.refs == 0u && sc.count == 0u);
    assert(gm_ios_staging_cache_insert(&sc, &sk1_new, &sb2, t0 + 2000ull));
    gm_ios_staging_cache_destroy(&sc);
    assert(sb2.refs == 0u);

    /* 6. Shared-VRAM import preflight: accepts 16B/64B-aligned non-256B resize pitch when
     *    device iosurface alignment is 16B, rejects stride misaligned to linear_align (preventing
     *    _mtlValidateStrideTextureParameters SIGABRT), zero iosurface_id, < min_row_bytes, and > 512 MiB. */
    gm_ioaccel_tex_preflight_t pf = {
        .texture_type = GM_TEX_2D, .storage_mode = GM_STORAGE_SHARED,
        .width = 3072u, .height = 1800u, .depth = 1u,
        .mipmap_level_count = 1u, .array_length = 1u, .sample_count = 1u,
        .plane = 0u, .plane_count = 1u, .plane_width = 3072u, .plane_height = 1800u,
        .bytes_per_block = 4u, .block_dim = 1u,
        .is_compressed = false, .is_depth_stencil = false,
        .bytes_per_row = 12288ull, .plane_offset = 0ull,
        .alloc_size = 12288ull * 1800ull, .linear_align = 16ull, .max_dim_2d = 16384u,
    };
    assert(gm_ioaccel_tex_import_preflight_ok(42u, &pf));
    assert(!gm_ioaccel_tex_import_preflight_ok(0u, &pf));

    /* Non-256B 16B-aligned resize pitch (3100 * 4 = 12400) accepted at align=16; kernel aligns vram_pitch=12544. */
    gm_ioaccel_tex_preflight_t non256_bpr = pf;
    non256_bpr.width = 3100u;
    non256_bpr.plane_width = 3100u;
    non256_bpr.bytes_per_row = 12400ull;
    non256_bpr.alloc_size = 12400ull * 1800ull;
    assert(gm_ioaccel_tex_import_preflight_ok(42u, &non256_bpr));

    /* Same non-256B pitch MUST fail closed if device alignment were 256B. */
    gm_ioaccel_tex_preflight_t strict256 = non256_bpr;
    strict256.linear_align = 256ull;
    assert(!gm_ioaccel_tex_import_preflight_ok(42u, &strict256));

    /* Non-multiple of bpp and < min_row_bytes still rejected before ioctl. */
    gm_ioaccel_tex_preflight_t bad_bpp = non256_bpr;
    bad_bpp.bytes_per_row = 12402ull;
    bad_bpp.alloc_size = 12402ull * 1800ull;
    assert(!gm_ioaccel_tex_import_preflight_ok(42u, &bad_bpp));
    gm_ioaccel_tex_preflight_t short_row = non256_bpr;
    short_row.bytes_per_row = 12352ull;
    assert(!gm_ioaccel_tex_import_preflight_ok(42u, &short_row));

    /* Oversized > 512 MiB (or vram_pitch-rounded > 512 MiB) rejected before ioctl. */
    gm_ioaccel_tex_preflight_t oversized = pf;
    oversized.alloc_size = GM_IOACCEL_MAX_BO_BYTES + 4096ull;
    assert(!gm_ioaccel_tex_import_preflight_ok(42u, &oversized));

    gm_ioaccel_tex_preflight_t pitch_overflow = pf;
    pitch_overflow.width = 16384u;
    pitch_overflow.plane_width = 16384u;
    pitch_overflow.height = 8192u;
    pitch_overflow.plane_height = 8192u;
    pitch_overflow.bytes_per_block = 4u;
    pitch_overflow.bytes_per_row = 65552ull; /* align_up_256 = 65792 -> 65792 * 8192 > 512 MiB */
    pitch_overflow.alloc_size = 65552ull * 8192ull;
    assert(!gm_ioaccel_tex_import_preflight_ok(42u, &pitch_overflow));

    /* 8-BPP linear FP16 ('RGhA'), 4-BPP standard 10-bit ('l10r'/'AB30'/'R10k'), and
     * Apple XR10 ('w30r'/'w40a'/'w40m') IOSurfaces map to their exact Metal formats. */
    assert(gm_mtl_fmt_for_iosurface_fourcc(0x52476841u, 8u) == GM_PF_RGBA16Float);
    assert(gm_mtl_fmt_for_iosurface_fourcc(0x6C313072u, 4u) == GM_PF_BGR10A2Unorm);
    assert(gm_mtl_fmt_for_iosurface_fourcc(0x77333072u, 4u) == GM_PF_BGR10_XR);
    assert(gm_mtl_fmt_for_iosurface_fourcc(0x77343061u, 8u) == GM_PF_BGRA10_XR);
    assert(gm_mtl_fmt_for_iosurface_fourcc(0x7734306Du, 8u) == GM_PF_BGRA10_XR);
    assert(gm_mtl_fmt_for_iosurface_fourcc(0x41423330u, 4u) == GM_PF_RGB10A2Unorm);
    assert(gm_mtl_fmt_for_iosurface_fourcc(0x5231306Bu, 4u) == GM_PF_RGB10A2Unorm);
    gm_ioaccel_tex_preflight_t fp16_hdr = pf;
    fp16_hdr.width = 3840u;
    fp16_hdr.plane_width = 3840u;
    fp16_hdr.height = 2160u;
    fp16_hdr.plane_height = 2160u;
    fp16_hdr.bytes_per_block = 8u;
    fp16_hdr.bytes_per_row = 3840ull * 8ull; /* 30720 B, 256B-aligned */
    fp16_hdr.alloc_size = fp16_hdr.bytes_per_row * 2160ull;
    fp16_hdr.linear_align = 16ull;
    assert(gm_ioaccel_tex_import_preflight_ok(77u, &fp16_hdr));
    /* Non-256B-aligned 8-BPP FP16 stride (64B-aligned) also passes for kernel 256B vram_pitch. */
    gm_ioaccel_tex_preflight_t fp16_non256 = fp16_hdr;
    fp16_non256.width = 2500u;
    fp16_non256.plane_width = 2500u;
    fp16_non256.height = 1400u;
    fp16_non256.plane_height = 1400u;
    fp16_non256.bytes_per_row = 20032ull; /* multiple of 64 and 8, non-multiple of 256 */
    fp16_non256.alloc_size = 20032ull * 1400ull;
    assert(gm_ioaccel_tex_import_preflight_ok(78u, &fp16_non256));
}

typedef struct {
    uint32_t batch_calls;
    uint32_t queued_count;
    VkDeviceMemory queued_mems[GM_IOACCEL_VRAM_MAX_DEAD_BATCH * 4u];
    gm_ioaccel_vram_cache_t *cache;
} test_ioaccel_async_batch_ctx_t;

static void test_ioaccel_vram_destroy_batch_cb(void *ctx,
                                               const gm_ioaccel_vram_val_t *vals,
                                               uint32_t count) {
    test_ioaccel_async_batch_ctx_t *bc = (test_ioaccel_async_batch_ctx_t *)ctx;
    assert(bc != NULL && vals != NULL && count > 0u);
    /* Async batch dispatcher must also run strictly outside cache->mu. */
    gm_mutex_lock(&bc->cache->mu);
    gm_mutex_unlock(&bc->cache->mu);
    bc->batch_calls++;
    for (uint32_t i = 0u; i < count; ++i) {
        if (bc->queued_count < (GM_IOACCEL_VRAM_MAX_DEAD_BATCH * 4u)) {
            bc->queued_mems[bc->queued_count++] = vals[i].vram_mem;
        }
    }
}

typedef struct {
    uint32_t batch_calls;
    uint32_t queued_count;
    void    *queued_refs[GM_IOS_STAGING_CAP * 4u];
} test_staging_async_batch_ctx_t;

static void test_staging_release_batch_cb(void *ctx, void *const *refs, uint32_t count) {
    test_staging_async_batch_ctx_t *bc = (test_staging_async_batch_ctx_t *)ctx;
    assert(bc != NULL && refs != NULL && count > 0u);
    bc->batch_calls++;
    for (uint32_t i = 0u; i < count; ++i) {
        if (bc->queued_count < (GM_IOS_STAGING_CAP * 4u)) {
            bc->queued_refs[bc->queued_count++] = refs[i];
        }
    }
}

static void test_ioaccel_vram_cache_hotfix_invariants(void) {
    const uint64_t t0 = UINT64_C(50000000000);

    /* 1. Layout persistence (PREINITIALIZED -> GENERAL) and write_gen dirty propagation
     *    across cached wrapper hits + concurrent wrappers. */
    gm_ioaccel_vram_cache_t cache;
    test_ioaccel_vram_destroy_ctx_t sync_ctx = { .destroyed_count = 0u, .last_mem = VK_NULL_HANDLE, .cache = &cache };
    test_ioaccel_async_batch_ctx_t async_ctx;
    memset(&async_ctx, 0, sizeof(async_ctx));
    async_ctx.cache = &cache;
    gm_ioaccel_vram_cache_init(&cache, 4ull << 30, false, test_ioaccel_vram_destroy_cb, &sync_ctx);
    gm_ioaccel_vram_cache_set_batch_destroy(&cache, test_ioaccel_vram_destroy_batch_cb, &async_ctx);

    gm_ioaccel_vram_key_t k = {
        .iosurface_id = 900u, .pixel_format = GM_PF_BGRA8Unorm,
        .width = 1280u, .height = 720u, .bytes_per_row = 5120u,
        .usage = 5u, .plane = 0u, .swizzle_packed = 0u,
        .alloc_size = 5120ull * 720ull, .host_base = (uintptr_t)0x800000u,
    };
    gm_ioaccel_vram_val_t v = {
        .vram_mem = (VkDeviceMemory)(uintptr_t)0x9001u,
        .img = (VkImage)(uintptr_t)0xA001u,
        .view = (VkImageView)(uintptr_t)0xB001u,
        .ioaccel_resource_id = 901u, .bo_handle = 902u,
        .bo_size = 32ull << 20, .vram_pitch = 5120u,
        .layout = VK_IMAGE_LAYOUT_PREINITIALIZED, .synced_seed = 1u,
    };

    /* 2-hit admission filter: 16 one-shot resize surfaces never promote (0 VRAM pinned). */
    for (uint32_t step = 0u; step < 16u; ++step) {
        gm_ioaccel_vram_key_t rk = k;
        rk.iosurface_id = 1000u + step;
        rk.width = 1024u + step * 64u;
        rk.bytes_per_row = rk.width * 4u;
        rk.alloc_size = (uint64_t)rk.bytes_per_row * rk.height;
        assert(!gm_ioaccel_vram_cache_observe_miss(&cache, &rk, t0 + step * UINT64_C(16000000)));
    }
    assert(cache.admit_filtered == 16u && cache.admit_promoted == 0u && cache.count == 0u);

    /* Steady-state surface promotes on 2nd sighting within window; recycled geometry resets. */
    assert(!gm_ioaccel_vram_cache_observe_miss(&cache, &k, t0 + UINT64_C(300000000)));
    gm_ioaccel_vram_key_t k_recycled = k;
    k_recycled.width = 1920u;
    k_recycled.bytes_per_row = 7680u;
    k_recycled.alloc_size = 7680ull * 720ull;
    assert(!gm_ioaccel_vram_cache_observe_miss(&cache, &k_recycled, t0 + UINT64_C(310000000)));
    assert(gm_ioaccel_vram_cache_observe_miss(&cache, &k_recycled, t0 + UINT64_C(320000000)));
    assert(cache.admit_promoted == 1u);

    /* Expired sighting past admission window does not promote on stale repeat. */
    assert(!gm_ioaccel_vram_cache_observe_miss(&cache, &k, t0 + UINT64_C(400000000)));
    assert(!gm_ioaccel_vram_cache_observe_miss(&cache, &k, t0 + UINT64_C(400000000) + GM_IOACCEL_VRAM_ADMIT_WINDOW_NS));
    assert(gm_ioaccel_vram_cache_observe_miss(&cache, &k, t0 + UINT64_C(400000000) + GM_IOACCEL_VRAM_ADMIT_WINDOW_NS + 1000ull));
    assert(cache.admit_promoted == 2u);

    /* Insert k (PREINITIALIZED), transition to GENERAL + mark written, verify hit & sync_state. */
    assert(gm_ioaccel_vram_cache_insert(&cache, &k, &v, t0 + UINT64_C(3000000000), 0u, NULL));
    gm_ioaccel_vram_cache_set_layout(&cache, v.vram_mem, VK_IMAGE_LAYOUT_GENERAL);
    assert(gm_ioaccel_vram_cache_note_write(&cache, v.vram_mem) == 1ull);
    VkImageLayout live_lay = VK_IMAGE_LAYOUT_UNDEFINED;
    uint64_t live_wgen = 0ull;
    assert(gm_ioaccel_vram_cache_sync_state(&cache, v.vram_mem, &live_lay, &live_wgen));
    assert(live_lay == VK_IMAGE_LAYOUT_GENERAL && live_wgen == 1ull);

    gm_ioaccel_vram_val_t hit;
    assert(gm_ioaccel_vram_cache_lookup(&cache, &k, t0 + UINT64_C(3001000000), 0u, &hit));
    assert(hit.layout == VK_IMAGE_LAYOUT_GENERAL && hit.write_gen == 1ull);
    assert(cache.consecutive_misses == 0u);
    gm_ioaccel_vram_cache_unref(&cache, v.vram_mem, t0 + UINT64_C(3002000000), 0u);
    gm_ioaccel_vram_cache_unref(&cache, v.vram_mem, t0 + UINT64_C(3003000000), 0u);

    /* 2. Miss-churn burst preserves a healthy steady-state swapchain floor (64 MiB app /
     *    128 MiB WS at pressure==0) while trimming excess above floor asynchronously,
     *    and pressure==1 still shrinks to 32 MiB cleanly. */
    gm_ioaccel_vram_key_t k2 = k;
    k2.iosurface_id = 901u;
    gm_ioaccel_vram_val_t v2 = v;
    v2.vram_mem = (VkDeviceMemory)(uintptr_t)0x9002u;
    assert(gm_ioaccel_vram_cache_insert(&cache, &k2, &v2, t0 + UINT64_C(3004000000), 0u, NULL));
    gm_ioaccel_vram_cache_unref(&cache, v2.vram_mem, t0 + UINT64_C(3005000000), 0u);
    gm_ioaccel_vram_key_t k3 = k;
    k3.iosurface_id = 902u;
    gm_ioaccel_vram_val_t v3 = v;
    v3.vram_mem = (VkDeviceMemory)(uintptr_t)0x9003u;
    assert(gm_ioaccel_vram_cache_insert(&cache, &k3, &v3, t0 + UINT64_C(3006000000), 0u, NULL));
    gm_ioaccel_vram_cache_unref(&cache, v3.vram_mem, t0 + UINT64_C(3007000000), 0u);
    assert(cache.cached_bytes == (96ull << 20)); /* three 32 MiB entries under 128 MiB normal cap */

    for (uint32_t m = 0u; m < GM_IOACCEL_VRAM_CHURN_MISS_THRESH; ++m) {
        gm_ioaccel_vram_key_t mk = k;
        mk.iosurface_id = 2000u + m;
        assert(!gm_ioaccel_vram_cache_lookup(&cache, &mk, t0 + UINT64_C(3010000000) + m * 1000ull, 0u, &hit));
    }
    /* Tightened churn cap preserves 64 MiB steady-state floor at pressure==0 (two 32 MiB siblings survive). */
    assert(cache.consecutive_misses == GM_IOACCEL_VRAM_CHURN_MISS_THRESH);
    assert(cache.cached_bytes == (64ull << 20) && cache.count == 2u);
    assert(async_ctx.batch_calls >= 1u && async_ctx.queued_count >= 1u);
    assert(sync_ctx.destroyed_count == 0u); /* NEVER synchronous during lookup! */

    /* Active sibling k3 remains cached and hits despite resize churn on another window. */
    assert(gm_ioaccel_vram_cache_lookup(&cache, &k3, t0 + UINT64_C(3015000000), 0u, &hit));
    gm_ioaccel_vram_cache_unref(&cache, v3.vram_mem, t0 + UINT64_C(3016000000), 0u);

    /* Under real VRAM pressure (pressure==1) + churn, cap still tightens to 32 MiB cleanly. */
    for (uint32_t m = 0u; m < GM_IOACCEL_VRAM_CHURN_MISS_THRESH; ++m) {
        gm_ioaccel_vram_key_t mk = k;
        mk.iosurface_id = 2100u + m;
        assert(!gm_ioaccel_vram_cache_lookup(&cache, &mk, t0 + UINT64_C(3017000000) + m * 1000ull, 1u, &hit));
    }
    assert(cache.cached_bytes <= (32ull << 20));

    /* 1-entry floor under churn allows inserting a 64 MiB settled post-resize surface,
     * and the next hit resets consecutive_misses back to 0. */
    gm_ioaccel_vram_key_t k_settled = k;
    k_settled.iosurface_id = 999u;
    gm_ioaccel_vram_val_t v_settled = v;
    v_settled.vram_mem = (VkDeviceMemory)(uintptr_t)0x9999u;
    v_settled.bo_size = 64ull << 20;
    assert(gm_ioaccel_vram_cache_insert(&cache, &k_settled, &v_settled, t0 + UINT64_C(3020000000), 0u, NULL));
    assert(cache.count == 1u && cache.cached_bytes == (64ull << 20));
    assert(gm_ioaccel_vram_cache_lookup(&cache, &k_settled, t0 + UINT64_C(3021000000), 0u, &hit));
    assert(cache.consecutive_misses == 0u);
    assert(sync_ctx.destroyed_count == 0u);

    /* Shutdown destroy runs synchronously via destroy_fn so all live entries drain cleanly. */
    gm_ioaccel_vram_cache_destroy(&cache);
    assert(sync_ctx.destroyed_count == 1u && sync_ctx.last_mem == v_settled.vram_mem);

    /* 3. Standin _iosStaging cache: 2-hit admission filter + async batch release + evict_idle. */
    gm_ios_staging_cache_t sc;
    test_staging_async_batch_ctx_t sbatch;
    memset(&sbatch, 0, sizeof(sbatch));
    gm_ios_staging_cache_init(&sc, false, test_staging_retain, test_staging_release);
    gm_ios_staging_cache_set_batch_release(&sc, test_staging_release_batch_cb, &sbatch);

    gm_ios_staging_key_t sk = {
        .iosurface_id = 700u, .plane = 0u,
        .host_ptr = (uintptr_t)0x600000u,
        .stage_len = 32ull << 20, .alloc_size = 32ull << 20,
    };
    for (uint32_t step = 0u; step < 16u; ++step) {
        gm_ios_staging_key_t rsk = sk;
        rsk.iosurface_id = 3000u + step;
        rsk.host_ptr = (uintptr_t)(0x700000u + step * 0x10000u);
        assert(!gm_ios_staging_cache_observe_miss(&sc, &rsk, t0 + step * UINT64_C(16000000)));
    }
    assert(sc.admit_filtered == 16u && sc.admit_promoted == 0u);
    assert(!gm_ios_staging_cache_observe_miss(&sc, &sk, t0 + UINT64_C(300000000)));
    assert(gm_ios_staging_cache_observe_miss(&sc, &sk, t0 + UINT64_C(316000000)));
    assert(sc.admit_promoted == 1u);

    test_staging_buf_t sb1 = { .id = 11u, .refs = 1u };
    test_staging_buf_t sb2 = { .id = 12u, .refs = 1u };
    assert(gm_ios_staging_cache_insert(&sc, &sk, &sb1, t0 + UINT64_C(316000000)));
    /* Idle eviction dispatches to async batch release callback (not inline release_fn). */
    assert(gm_ios_staging_cache_evict_idle(&sc, t0 + UINT64_C(316000000) + GM_IOS_STAGING_IDLE_TTL_NS, false) == 1u);
    assert(sbatch.batch_calls == 1u && sbatch.queued_count == 1u && sbatch.queued_refs[0] == &sb1);
    assert(sb1.refs == 1u); /* Deferred to background worker */
    test_staging_release(sbatch.queued_refs[0]);
    assert(sb1.refs == 0u);

    /* Shutdown destroy releases remaining entries synchronously. */
    assert(gm_ios_staging_cache_insert(&sc, &sk, &sb2, t0 + UINT64_C(5000000000)));
    gm_ios_staging_cache_destroy(&sc);
    assert(sb2.refs == 0u);
}

static void test_wait_scheduled_decoupling_ex(void) {
    /* 1. GARNET_SYNC_WAIT_SCHEDULED=1 kill-switch forces completion wait even for pure ioaccel_vram. */
    assert(gm_cb_wait_scheduled_needs_completion_ex(
        /*force_sync_env=*/true, /*has_ios_handoff=*/false,
        /*schedule_after_publish=*/false, /*allow_ws_async_sched=*/true,
        /*has_non_ioaccel_ios_write=*/false, /*has_ioaccel_writes=*/true,
        /*ioaccel_shared_writes_published=*/true,
        /*has_event_segments=*/false, /*has_sched_handlers=*/false));

    /* 2. Real host_import CPU staging handoff always blocks waitUntilScheduled. */
    assert(gm_cb_wait_scheduled_needs_completion_ex(
        false, true, true, false, true, false, false, false, false));
    assert(gm_cb_wait_scheduled_needs_completion_ex(
        false, true, false, true, false, true, true, false, false));

    /* 3. Unsubmitted ioaccel_vram write (timeline publish failed/absent) fails closed to sync. */
    assert(gm_cb_wait_scheduled_needs_completion_ex(
        false, false, true, false, false, true, false, false, false));
    assert(gm_cb_wait_scheduled_needs_completion_ex(
        false, false, false, true, false, true, false, false, false));

    /* 4. Unsubmitted event-segmented CBs and un-run scheduledHandlers ALWAYS stay on the wait path,
     * even when ioaccel_vram writes were published with a GPU timeline syncobj; once all event
     * segments have finished submission + PUBLISH_WRITE, gm_cb_has_unsubmitted_event_segments is false
     * and waitUntilScheduled decouples cleanly without falling through to waitUntilCompleted. */
    assert(gm_cb_has_unsubmitted_event_segments(true, false));
    assert(!gm_cb_has_unsubmitted_event_segments(true, true));
    assert(!gm_cb_has_unsubmitted_event_segments(false, false));
    assert(!gm_cb_has_unsubmitted_event_segments(false, true));
    assert(gm_cb_wait_scheduled_needs_completion_ex(
        false, false, false, false, false, true, true,
        gm_cb_has_unsubmitted_event_segments(true, false), false));
    assert(!gm_cb_wait_scheduled_needs_completion_ex(
        false, false, false, false, false, true, true,
        gm_cb_has_unsubmitted_event_segments(true, true), false));
    assert(gm_cb_wait_scheduled_needs_completion_ex(
        false, false, false, false, false, true, true, false, true));
    assert(gm_cb_wait_scheduled_needs_completion_ex(
        false, false, true, false, false, true, true, true, true));

    /* 5. Pure zero-copy ioaccel_vram published with GPU timeline syncobj (and no event segments
     * or un-run scheduledHandlers) decouples waitUntilScheduled cleanly. */
    assert(!gm_cb_wait_scheduled_needs_completion_ex(
        false, false, false, false, false, true, true, false, false));
    assert(!gm_cb_wait_scheduled_needs_completion_ex(
        false, false, true, false, false, true, true, false, false));

    /* 6. Mixed CB (ioaccel_vram + non-ioaccel_vram host_import/DisplayPipe) still syncs
     * unless async scheduling is explicitly allowed. */
    assert(gm_cb_wait_scheduled_needs_completion_ex(
        false, false, true, false, true, true, true, false, false));
    assert(!gm_cb_wait_scheduled_needs_completion_ex(
        false, false, true, true, true, false, false, false, false));
    assert(gm_cb_wait_scheduled_needs_completion_ex(
        false, false, true, false, true, false, false, false, false));

    /* 7. Plain GPU work with no IOSurface writes never blocks on GPU completion. */
    assert(!gm_cb_wait_scheduled_needs_completion_ex(
        false, false, false, false, false, false, false, false, false));

    /* 8. IOAccel sync_seed external-write detection: unchanged read-after-read stays false,
     * while SDMA pageon, IOSurface seed advance, or changed remote fence token/value sets dirty. */
    assert(!gm_ioaccel_sync_did_external_write(false, 7u, 7u, 11ull, 5ull, 11ull, 5ull));
    assert(!gm_ioaccel_sync_did_external_write(false, 7u, 7u, 11ull, 5ull, 0ull, 0ull));
    assert(gm_ioaccel_sync_did_external_write(true, 7u, 7u, 11ull, 5ull, 11ull, 5ull));
    assert(gm_ioaccel_sync_did_external_write(false, 7u, 8u, 11ull, 5ull, 11ull, 5ull));
    assert(gm_ioaccel_sync_did_external_write(false, 7u, 7u, 0ull, 0ull, 11ull, 1ull));
    assert(gm_ioaccel_sync_did_external_write(false, 7u, 7u, 11ull, 5ull, 11ull, 6ull));
    assert(gm_ioaccel_sync_did_external_write(false, 7u, 7u, 11ull, 5ull, 12ull, 5ull));

    /* 9. IOAccel VRAM import write permissions: ShaderRead-only textures preserve kernel
     * owner_uid recycling (kernel_writable == false) while mapping GPU PTE writable
     * (gpu_writable == true) so Metal blit copyFromBuffer:toTexture: never hits UTCL2 prot=0x04. */
    assert(!gm_ioaccel_vram_import_kernel_writable(1u));            /* MTLTextureUsageShaderRead */
    assert(gm_ioaccel_vram_import_gpu_writable(1u));
    assert(gm_ioaccel_vram_import_kernel_writable(0u));             /* MTLTextureUsageUnknown */
    assert(gm_ioaccel_vram_import_gpu_writable(0u));
    assert(gm_ioaccel_vram_import_kernel_writable(1u << 1));        /* MTLTextureUsageShaderWrite */
    assert(gm_ioaccel_vram_import_gpu_writable(1u << 1));
    assert(gm_ioaccel_vram_import_kernel_writable(1u << 2));        /* MTLTextureUsageRenderTarget */
    assert(gm_ioaccel_vram_import_gpu_writable(1u << 2));
}

static char *read_text_file_alloc(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    long sz = ftell(fp);
    if (sz < 0 || fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return NULL; }
    char *buf = (char *)malloc((size_t)sz + 1u);
    if (!buf) { fclose(fp); return NULL; }
    size_t nr = fread(buf, 1u, (size_t)sz, fp);
    fclose(fp);
    buf[nr] = '\0';
    return buf;
}

static void test_managed_parent_buf_view_and_texel_write_policy(void) {
    /* Pure policy classification for buffer-backed roots, texture views, and texel buffers. */
    assert(gm_tex_parent_buf_write_action(false, false, false, false) == GM_BUF_TEX_WRITE_NONE);
    assert(gm_tex_parent_buf_write_action(false, true,  false, false) == GM_BUF_TEX_WRITE_NONE);
    assert(gm_tex_parent_buf_write_action(false, false, true,  false) == GM_BUF_TEX_WRITE_NONE);
    assert(!gm_tex_parent_buf_should_touch_managed(false));

    /* Read-only backing buffers must never be dirtied by any view/texel write path. */
    assert(gm_tex_parent_buf_write_action(true, true,  false, true) == GM_BUF_TEX_WRITE_NONE);
    assert(gm_tex_parent_buf_write_action(true, false, true,  true) == GM_BUF_TEX_WRITE_NONE);
    assert(gm_tex_parent_buf_write_action(true, false, false, true) == GM_BUF_TEX_WRITE_NONE);

    /* Direct buffer-memory views (linear alias or texel buffer) write parentBuf directly. */
    assert(gm_tex_parent_buf_write_action(true, true,  false, false) == GM_BUF_TEX_WRITE_DIRECT_BUF);
    assert(gm_tex_parent_buf_write_action(true, false, true,  false) == GM_BUF_TEX_WRITE_DIRECT_BUF);
    assert(gm_tex_parent_buf_write_action(true, true,  true,  false) == GM_BUF_TEX_WRITE_DIRECT_BUF);
    assert(gm_tex_parent_buf_should_touch_managed(true));

    /* Non-linear, non-texel fallback OPTIMAL images use deferred image->buffer writeback. */
    assert(gm_tex_parent_buf_write_action(true, false, false, false) == GM_BUF_TEX_WRITE_STAGE_IMG);

    /* Behavioral check: Managed dual VRAM buffer written via a texel buffer or linear view
     * gets vram_dirty_for_host=true and is registered in the CB touched-managed set. */
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &vkd, 64ull << 20);
    gm_managed_mgr_t mgr;
    gm_managed_mgr_init(&mgr, &vkd, &pool, 8ull << 30);

    gm_managed_buf_t texel_buf;
    assert(gm_managed_buf_create(&mgr, 128ull << 10, false, NULL, &texel_buf) == VK_SUCCESS);
    assert(gm_managed_pin_bda(&mgr, &texel_buf, GM_BDA_PIN_TEXEL_BUFFER) != 0ull);
    assert(texel_buf.managed_dual && !texel_buf.vram_dirty_for_host);

    gm_cb_state_t cb;
    gm_cb_state_init(&cb, 1u, VK_NULL_HANDLE);
    if (gm_tex_parent_buf_write_action(true, false, true, false) == GM_BUF_TEX_WRITE_DIRECT_BUF) {
        (void)gm_managed_on_pre_encode_touch(&mgr, &texel_buf, true, false, 2000u);
        gm_cb_touch_managed(&cb, &texel_buf);
    }
    assert(texel_buf.vram_dirty_for_host == true);
    assert(cb.touched_count == 1u && cb.touched_inline[0] == &texel_buf);

    gm_cb_state_destroy(&cb);
    gm_managed_buf_destroy(&mgr, &texel_buf, 1u);
    gm_managed_mgr_destroy(&mgr);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&vkd);

    /* Production ObjC source wiring invariants (paths relative to src/garnet-metal/tests). */
    char *cb_src = read_text_file_alloc("../garnet_command_buffer.m");
    if (!cb_src) cb_src = read_text_file_alloc("src/garnet-metal/garnet_command_buffer.m");
    assert(cb_src != NULL);
    const char *iow_fn = strstr(cb_src, "- (void)rdna4IOWritten:(RDNA4Texture *)t skipIoAccelPageon:(BOOL)skipPageon");
    assert(iow_fn != NULL);
    const char *iow_end = strstr(iow_fn, "\n}\n");
    assert(iow_end != NULL);
    const size_t iow_len = (size_t)(iow_end - iow_fn);
    char *iow_body = (char *)malloc(iow_len + 1u);
    assert(iow_body != NULL);
    memcpy(iow_body, iow_fn, iow_len);
    iow_body[iow_len] = '\0';
    assert(strstr(iow_body, "while (t->_parentTex) t = t->_parentTex;") != NULL);
    assert(strstr(iow_body, "t.rootResource isKindOfClass:RDNA4Texture.class") == NULL);
    assert(strstr(iow_body, "gm_tex_parent_buf_write_action(") != NULL);
    assert(strstr(iow_body, "[t rdna4IsTexel]") != NULL);
    free(iow_body);
    free(cb_src);

    char *enc_src = read_text_file_alloc("../garnet_compute_blit_encoder.m");
    if (!enc_src) enc_src = read_text_file_alloc("src/garnet-metal/garnet_compute_blit_encoder.m");
    assert(enc_src != NULL);
    assert(strstr(enc_src, "gm_tex_parent_buf_should_touch_managed(") != NULL);
    assert(strstr(enc_src, "gm_tex_parent_buf_write_action(") != NULL);
    assert(strstr(enc_src, "gm_blit_copy_image_compatible(&cp)") != NULL);
    assert(strstr(enc_src, "gm_blit_subresource_range_ok(") != NULL);
    assert(strstr(enc_src, "gm_blit_whole_copy_plan(") != NULL);
    free(enc_src);
}

static gm_blit_copy_image_params_t make_valid_rgba8_copy(uint32_t w, uint32_t h, uint32_t mips, uint32_t layers) {
    gm_blit_copy_image_params_t p;
    memset(&p, 0, sizeof(p));
    p.src_has_image       = true;
    p.dst_has_image       = true;
    p.src_vk_fmt          = VK_FORMAT_R8G8B8A8_UNORM;
    p.dst_vk_fmt          = VK_FORMAT_R8G8B8A8_UNORM;
    p.src_valid_aspects   = VK_IMAGE_ASPECT_COLOR_BIT;
    p.dst_valid_aspects   = VK_IMAGE_ASPECT_COLOR_BIT;
    p.src_copy_aspect     = VK_IMAGE_ASPECT_COLOR_BIT;
    p.dst_copy_aspect     = VK_IMAGE_ASPECT_COLOR_BIT;
    p.src_bytes_per_block = 4u;
    p.dst_bytes_per_block = 4u;
    p.src_block_dim       = 1u;
    p.dst_block_dim       = 1u;
    p.src_samples         = 1u;
    p.dst_samples         = 1u;
    p.src_width           = w;
    p.src_height          = h;
    p.src_depth           = 1u;
    p.src_mips            = mips;
    p.src_layers          = layers;
    p.src_root_mips       = mips;
    p.src_root_layers     = layers;
    p.dst_width           = w;
    p.dst_height          = h;
    p.dst_depth           = 1u;
    p.dst_mips            = mips;
    p.dst_layers          = layers;
    p.dst_root_mips       = mips;
    p.dst_root_layers     = layers;
    p.ext_w               = w;
    p.ext_h               = h;
    p.ext_d               = 1u;
    return p;
}

static void test_blit_copy_image_compatible_and_whole_plan(void) {
    /* 1. Valid baseline uncompressed color copy passes. */
    gm_blit_copy_image_params_t p = make_valid_rgba8_copy(64u, 32u, 4u, 2u);
    assert(gm_blit_copy_image_compatible(&p));

    /* 2. Null params, null VkImage handles, and texel buffers fail closed. */
    assert(!gm_blit_copy_image_compatible(NULL));
    p = make_valid_rgba8_copy(64u, 32u, 1u, 1u); p.src_has_image = false;
    assert(!gm_blit_copy_image_compatible(&p));
    p = make_valid_rgba8_copy(64u, 32u, 1u, 1u); p.dst_has_image = false;
    assert(!gm_blit_copy_image_compatible(&p));
    p = make_valid_rgba8_copy(64u, 32u, 1u, 1u); p.src_is_texel = true;
    assert(!gm_blit_copy_image_compatible(&p));
    p = make_valid_rgba8_copy(64u, 32u, 1u, 1u); p.dst_is_texel = true;
    assert(!gm_blit_copy_image_compatible(&p));

    /* 3. Undefined format / zero block metadata fail closed. */
    p = make_valid_rgba8_copy(64u, 32u, 1u, 1u); p.src_vk_fmt = VK_FORMAT_UNDEFINED;
    assert(!gm_blit_copy_image_compatible(&p));
    p = make_valid_rgba8_copy(64u, 32u, 1u, 1u); p.dst_bytes_per_block = 0u;
    assert(!gm_blit_copy_image_compatible(&p));
    p = make_valid_rgba8_copy(64u, 32u, 1u, 1u); p.src_block_dim = 0u;
    assert(!gm_blit_copy_image_compatible(&p));

    /* 4. Sample count mismatch rejected; matching MSAA allowed. */
    p = make_valid_rgba8_copy(64u, 32u, 1u, 1u); p.src_samples = 4u; p.dst_samples = 1u;
    assert(!gm_blit_copy_image_compatible(&p));
    p.dst_samples = 4u;
    assert(gm_blit_copy_image_compatible(&p));

    /* 5. Aspect mismatch (color vs depth, depth vs stencil, invalid aspect option) rejected. */
    p = make_valid_rgba8_copy(64u, 32u, 1u, 1u);
    p.dst_vk_fmt = VK_FORMAT_D32_SFLOAT;
    p.dst_valid_aspects = VK_IMAGE_ASPECT_DEPTH_BIT;
    p.dst_copy_aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    assert(!gm_blit_copy_image_compatible(&p));

    /* Requesting stencil aspect from depth-only texture fails closed. */
    p = make_valid_rgba8_copy(64u, 32u, 1u, 1u);
    p.src_vk_fmt = VK_FORMAT_D32_SFLOAT;
    p.dst_vk_fmt = VK_FORMAT_D32_SFLOAT;
    p.src_valid_aspects = VK_IMAGE_ASPECT_DEPTH_BIT;
    p.dst_valid_aspects = VK_IMAGE_ASPECT_DEPTH_BIT;
    p.src_copy_aspect = VK_IMAGE_ASPECT_STENCIL_BIT;
    p.dst_copy_aspect = VK_IMAGE_ASPECT_STENCIL_BIT;
    assert(!gm_blit_copy_image_compatible(&p));

    /* Matching depth/stencil VkFormat passes for depth or stencil aspect; mismatched D32 vs D32S8 rejected. */
    p = make_valid_rgba8_copy(64u, 32u, 1u, 1u);
    p.src_vk_fmt = VK_FORMAT_D32_SFLOAT_S8_UINT;
    p.dst_vk_fmt = VK_FORMAT_D32_SFLOAT_S8_UINT;
    p.src_valid_aspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    p.dst_valid_aspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    p.src_copy_aspect = VK_IMAGE_ASPECT_STENCIL_BIT;
    p.dst_copy_aspect = VK_IMAGE_ASPECT_STENCIL_BIT;
    p.src_bytes_per_block = 8u;
    p.dst_bytes_per_block = 8u;
    assert(gm_blit_copy_image_compatible(&p));
    p.dst_vk_fmt = VK_FORMAT_D32_SFLOAT;
    p.dst_valid_aspects = VK_IMAGE_ASPECT_DEPTH_BIT;
    p.src_copy_aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    p.dst_copy_aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    assert(!gm_blit_copy_image_compatible(&p));

    /* 6. Color format block-byte compatibility: same bpp allowed, mismatched bpp rejected. */
    p = make_valid_rgba8_copy(64u, 32u, 1u, 1u);
    p.dst_vk_fmt = VK_FORMAT_B8G8R8A8_SRGB;
    assert(gm_blit_copy_image_compatible(&p));
    p.dst_vk_fmt = VK_FORMAT_R16G16B16A16_SFLOAT;
    p.dst_bytes_per_block = 8u;
    assert(!gm_blit_copy_image_compatible(&p));

    /* 7. Compressed <-> compressed and compressed <-> uncompressed copies. */
    p = make_valid_rgba8_copy(16u, 16u, 5u, 1u);
    p.src_vk_fmt = VK_FORMAT_BC7_UNORM_BLOCK;
    p.dst_vk_fmt = VK_FORMAT_BC7_SRGB_BLOCK;
    p.src_bytes_per_block = 16u; p.dst_bytes_per_block = 16u;
    p.src_block_dim = 4u; p.dst_block_dim = 4u;
    assert(gm_blit_copy_image_compatible(&p));
    /* Unaligned compressed origin rejected. */
    p.src_ox = 2u; p.ext_w = 8u;
    assert(!gm_blit_copy_image_compatible(&p));
    /* BC7 16x16 (4x4 blocks) -> RGBA32Uint 4x4 (16B/px) passes; -> 2x2 OOB fails. */
    p = make_valid_rgba8_copy(16u, 16u, 1u, 1u);
    p.src_vk_fmt = VK_FORMAT_BC7_UNORM_BLOCK;
    p.dst_vk_fmt = VK_FORMAT_R32G32B32A32_UINT;
    p.src_bytes_per_block = 16u; p.dst_bytes_per_block = 16u;
    p.src_block_dim = 4u; p.dst_block_dim = 1u;
    p.dst_width = 4u; p.dst_height = 4u;
    assert(gm_blit_copy_image_compatible(&p));
    p.dst_width = 2u; p.dst_height = 2u;
    assert(!gm_blit_copy_image_compatible(&p));
    /* RGBA32Uint 1x1 -> BC7 2x2 tail mip (1 block rounded up to 4x4) passes. */
    p = make_valid_rgba8_copy(1u, 1u, 1u, 1u);
    p.src_vk_fmt = VK_FORMAT_R32G32B32A32_UINT;
    p.dst_vk_fmt = VK_FORMAT_BC7_UNORM_BLOCK;
    p.src_bytes_per_block = 16u; p.dst_bytes_per_block = 16u;
    p.src_block_dim = 1u; p.dst_block_dim = 4u;
    p.dst_width = 2u; p.dst_height = 2u;
    assert(gm_blit_copy_image_compatible(&p));

    /* 8. OOB mip level, array slice, view parent bounds, extent, and UINT64_MAX overflow. */
    p = make_valid_rgba8_copy(16u, 16u, 4u, 3u);
    p.src_level = 4u;
    assert(!gm_blit_copy_image_compatible(&p));
    p = make_valid_rgba8_copy(16u, 16u, 4u, 3u);
    p.dst_slice = 3u;
    assert(!gm_blit_copy_image_compatible(&p));
    /* Texture view with parentLevel=2, view mips=2 inside root_mips=4 passes at level=1, fails if root_mips=3. */
    p = make_valid_rgba8_copy(4u, 4u, 2u, 1u);
    p.src_parent_level = 2u; p.src_root_mips = 4u; p.src_level = 1u;
    p.dst_width = 2u; p.dst_height = 2u; p.dst_mips = 1u; p.dst_root_mips = 1u;
    p.ext_w = 2u; p.ext_h = 2u;
    assert(gm_blit_copy_image_compatible(&p));
    p.src_root_mips = 3u;
    assert(!gm_blit_copy_image_compatible(&p));
    /* OOB dst mip extent (copying 16x16 into 8x8 dst mip 0) rejected cleanly. */
    p = make_valid_rgba8_copy(16u, 16u, 1u, 1u);
    p.dst_width = 8u; p.dst_height = 8u;
    assert(!gm_blit_copy_image_compatible(&p));
    /* Overflow origin (NSUIntegerMax) and zero extent rejected cleanly. */
    p = make_valid_rgba8_copy(16u, 16u, 1u, 1u);
    p.src_ox = UINT64_MAX;
    assert(!gm_blit_copy_image_compatible(&p));
    p = make_valid_rgba8_copy(16u, 16u, 1u, 1u);
    p.ext_w = 0u;
    assert(!gm_blit_copy_image_compatible(&p));

    /* 9. Subresource range guard prevents OOB and UINT64_MAX loop hangs. */
    assert(gm_blit_subresource_range_ok(1u, 1u, 2u, 0u, 2u, 3u, 5u, 4u, 6u, 4u));
    assert(!gm_blit_subresource_range_ok(0u, 0u, 0u, 0u, UINT64_MAX, 1u, 5u, 4u, 6u, 4u));
    assert(!gm_blit_subresource_range_ok(4u, 0u, 0u, 0u, 2u, 1u, 5u, 4u, 6u, 4u));
    assert(!gm_blit_subresource_range_ok(0u, 3u, 0u, 0u, 1u, 2u, 5u, 4u, 6u, 4u));
    assert(!gm_blit_subresource_range_ok(0u, 0u, 0u, 0u, 0u, 1u, 5u, 4u, 6u, 4u));

    /* 10. Whole-texture copy plan aligns same-size, upsize, and downsize pyramids; rejects mismatched sizes. */
    gm_blit_whole_copy_plan_t plan;
    assert(gm_blit_whole_copy_plan(8u, 8u, 1u, 4u, 5u, 1u, 8u, 8u, 1u, 4u, 6u, 1u, &plan));
    assert(plan.src_base_level == 0u && plan.dst_base_level == 0u &&
           plan.level_count == 4u && plan.slice_count == 5u);

    /* Upsize: 8x8 (4 mips) -> 16x16 (5 mips) aligns to dst mip 1. */
    assert(gm_blit_whole_copy_plan(8u, 8u, 1u, 4u, 2u, 1u, 16u, 16u, 1u, 5u, 2u, 1u, &plan));
    assert(plan.src_base_level == 0u && plan.dst_base_level == 1u &&
           plan.level_count == 4u && plan.slice_count == 2u);

    /* Downsize: 16x16 (5 mips) -> 8x8 (4 mips) aligns to src mip 1. */
    assert(gm_blit_whole_copy_plan(16u, 16u, 1u, 5u, 3u, 1u, 8u, 8u, 1u, 4u, 2u, 1u, &plan));
    assert(plan.src_base_level == 1u && plan.dst_base_level == 0u &&
           plan.level_count == 4u && plan.slice_count == 2u);

    /* Incompatible single-mip dimensions (100x100 vs 64x64) fail closed. */
    assert(!gm_blit_whole_copy_plan(100u, 100u, 1u, 1u, 1u, 1u, 64u, 64u, 1u, 1u, 1u, 1u, &plan));
}

static void test_422_formats_and_simmetalhost_wait_sched(void) {
    /* 1. MTLPixelFormatGBGR422 (240) and MTLPixelFormatBGRG422 (241) lookup & Vulkan mapping. */
    const gm_fmt_info_t *gbgr = gm_fmt_lookup(GM_PF_GBGR422);
    const gm_fmt_info_t *bgrg = gm_fmt_lookup(GM_PF_BGRG422);
    assert(gbgr != NULL && bgrg != NULL);
    assert(gbgr->vk_fmt == VK_FORMAT_G8B8G8R8_422_UNORM && gbgr->bytes_per_block == 2u && gbgr->block_dim == 1u);
    assert(bgrg->vk_fmt == VK_FORMAT_B8G8R8G8_422_UNORM && bgrg->bytes_per_block == 2u && bgrg->block_dim == 1u);
    assert(gm_fmt_is_422(GM_PF_GBGR422) && gm_fmt_is_422(GM_PF_BGRG422) && !gm_fmt_is_422(GM_PF_BGRA8Unorm));

    /* 422 views are mutually compatible, never alias non-422 16-bit formats. */
    assert(gm_fmt_view_compatible(GM_PF_GBGR422, GM_PF_BGRG422));
    assert(gm_fmt_view_compatible(GM_PF_BGRG422, GM_PF_GBGR422));
    assert(!gm_fmt_view_compatible(GM_PF_GBGR422, GM_PF_RG8Unorm));
    assert(!gm_fmt_view_compatible(GM_PF_R16Unorm, GM_PF_BGRG422));

    /* Descriptor validation: requires 2D/2DArray, non-MSAA, even width. */
    gm_tex_desc_t d422 = {
        .texture_type = GM_TEX_2D, .pixel_format = GM_PF_GBGR422,
        .width = 1920u, .height = 1080u, .depth = 1u,
        .mipmap_level_count = 1u, .sample_count = 1u, .array_length = 1u,
    };
    assert(gm_tex_validate_desc(&d422, 16384u, 2048u, 2048u, 0xFu));
    d422.pixel_format = GM_PF_BGRG422;
    assert(gm_tex_validate_desc(&d422, 16384u, 2048u, 2048u, 0xFu));
    d422.width = 1921u; /* Odd width rejected */
    assert(!gm_tex_validate_desc(&d422, 16384u, 2048u, 2048u, 0xFu));
    d422.width = 1920u;
    d422.texture_type = GM_TEX_3D;
    assert(!gm_tex_validate_desc(&d422, 16384u, 2048u, 2048u, 0xFu));
    d422.texture_type = GM_TEX_2D_MS;
    d422.sample_count = 4u;
    assert(!gm_tex_validate_desc(&d422, 16384u, 2048u, 2048u, 0xFu));

    /* Linear-over-buffer rejects 422; IOSurface FourCC round-trips 'yuvs'/'YUY2' & '2vuy'/'UYVY'. */
    assert(!gm_tex_linear_over_buffer_ok(GM_TEX_2D, GM_PF_GBGR422, 1u, 1u, 3840u, 256u, false, true, false));
    assert(gm_mtl_fmt_for_iosurface_fourcc(0x79757673u, 2u) == GM_PF_GBGR422);
    assert(gm_mtl_fmt_for_iosurface_fourcc(0x59555932u, 2u) == GM_PF_GBGR422);
    assert(gm_mtl_fmt_for_iosurface_fourcc(0x32767579u, 2u) == GM_PF_BGRG422);
    assert(gm_mtl_fmt_for_iosurface_fourcc(0x55595659u, 2u) == GM_PF_BGRG422);

    /* 2. SimMetalHost drawn-first waitUntilScheduled guard & GARNET_SYNC_WAIT_SCHEDULED overrides. */
    assert(gm_cb_proc_requires_drawn_first_sched("SimMetalHost"));
    assert(gm_cb_proc_requires_drawn_first_sched("/Applications/Xcode.app/Contents/Developer/Platforms/SimMetalHost"));
    assert(!gm_cb_proc_requires_drawn_first_sched("WindowServer"));
    assert(!gm_cb_proc_requires_drawn_first_sched("SimMetalHostHelper"));
    assert(!gm_cb_proc_requires_drawn_first_sched(NULL));
    assert(!gm_cb_proc_requires_drawn_first_sched(""));

    assert(gm_cb_sync_wait_sched_policy("SimMetalHost", NULL));
    assert(!gm_cb_sync_wait_sched_policy("SimMetalHost", "0")); /* explicit kill-switch */
    assert(gm_cb_sync_wait_sched_policy("WindowServer", "1"));  /* explicit triage force */
    assert(!gm_cb_sync_wait_sched_policy("WindowServer", NULL));
    assert(!gm_cb_sync_wait_sched_policy("Safari", NULL));
}

static void test_ioaccel_tiled_64k_2d_policy_and_modifier(void) {
    /* 1. GARNET_TILED_SCANOUT default-ON policy with explicit =0 kill-switch. */
    assert(gm_ioaccel_tiled_scanout_env_enabled(NULL));
    assert(gm_ioaccel_tiled_scanout_env_enabled(""));
    assert(gm_ioaccel_tiled_scanout_env_enabled("1"));
    assert(gm_ioaccel_tiled_scanout_env_enabled("auto"));
    assert(!gm_ioaccel_tiled_scanout_env_enabled("0"));

    /* 2. Canonical AMD GFX12 64KB_2D DRM format modifier bit pattern (drm_fourcc.h). */
    assert(GM_DRM_MOD_LINEAR == 0ull);
    assert(GM_DRM_MOD_AMD_GFX12_64K_2D == UINT64_C(0x0200000000000305));

    /* 3. Tile alignments and exact layout math across all supported BPP values. */
    uint32_t wa = 0u, ha = 0u;
    assert(gm_gfx12_64k_2d_tile_align(1u, &wa, &ha) && wa == 256u && ha == 256u);
    assert(gm_gfx12_64k_2d_tile_align(2u, &wa, &ha) && wa == 256u && ha == 128u);
    assert(gm_gfx12_64k_2d_tile_align(4u, &wa, &ha) && wa == 128u && ha == 128u);
    assert(gm_gfx12_64k_2d_tile_align(8u, &wa, &ha) && wa == 128u && ha == 64u);
    assert(gm_gfx12_64k_2d_tile_align(16u, &wa, &ha) && wa == 64u && ha == 64u);
    assert(!gm_gfx12_64k_2d_tile_align(0u, &wa, &ha));
    assert(!gm_gfx12_64k_2d_tile_align(3u, &wa, &ha));
    assert(!gm_gfx12_64k_2d_tile_align(6u, &wa, &ha));
    assert(!gm_gfx12_64k_2d_tile_align(32u, &wa, &ha));

    uint32_t pitch = 0u, align_h = 0u;
    uint64_t min_bytes = 0ull;
    /* 2560x1600 4-BPP: 2560 aligned to 128 -> 10240 B; 1600 aligned to 128 -> 1664 px. */
    assert(gm_gfx12_64k_2d_layout(2560u, 1600u, 4u, &pitch, &align_h, &min_bytes));
    assert(pitch == 10240u && align_h == 1664u && min_bytes == 10240ull * 1664ull);
    assert((min_bytes & 65535ull) == 0ull);
    /* 2560x1600 8-BPP (FP16): 2560 aligned to 128 -> 20480 B; 1600 aligned to 64 -> 1600 px. */
    assert(gm_gfx12_64k_2d_layout(2560u, 1600u, 8u, &pitch, &align_h, &min_bytes));
    assert(pitch == 20480u && align_h == 1600u && min_bytes == 20480ull * 1600ull);
    /* 3840x2160 4-BPP: 3840 aligned to 128 -> 15360 B; 2160 aligned to 128 -> 2176 px. */
    assert(gm_gfx12_64k_2d_layout(3840u, 2160u, 4u, &pitch, &align_h, &min_bytes));
    assert(pitch == 15360u && align_h == 2176u && min_bytes == 15360ull * 2176ull);
    /* Non-tile-multiple window geometry (1446x1250 4-BPP): 1536x1280 tiles. */
    assert(gm_gfx12_64k_2d_layout(1446u, 1250u, 4u, &pitch, &align_h, &min_bytes));
    assert(pitch == 1536u * 4u && align_h == 1280u && min_bytes == (uint64_t)(1536u * 4u) * 1280ull);
    /* Zero / overflow rejected cleanly. */
    assert(!gm_gfx12_64k_2d_layout(0u, 1080u, 4u, &pitch, &align_h, &min_bytes));
    assert(!gm_gfx12_64k_2d_layout(1920u, 0u, 4u, &pitch, &align_h, &min_bytes));
    assert(!gm_gfx12_64k_2d_layout(UINT32_MAX, 16u, 4u, &pitch, &align_h, &min_bytes));
    assert(!gm_gfx12_64k_2d_layout(16u, UINT32_MAX, 4u, &pitch, &align_h, &min_bytes));

    /* 4. Status/swizzle decoding & modifier selection (linear, 64KB_2D, and fail-closed edges). */
    assert(RDNA4N_IOACCEL_STATUS_CODE_MASK == 0x0000FFFFu);
    assert(RDNA4N_IOACCEL_STATUS_SWIZZLE_SHIFT == 16u);
    assert(RDNA4N_IOACCEL_STATUS_SWIZZLE_MASK == 0x7u);
    assert(RDNA4N_IOACCEL_IMPORT_F_ALLOW_TILED_64K_2D == (1u << 2));
    const uint32_t st_linear = 0u;
    const uint32_t st_tiled = (GM_IOACCEL_SWIZZLE_64KB_2D << RDNA4N_IOACCEL_STATUS_SWIZZLE_SHIFT);
    uint32_t sw = 99u;
    uint64_t mod = UINT64_MAX;

    /* Linear works regardless of caller_allowed_tiled. */
    assert(gm_ioaccel_import_select_modifier(st_linear, false, 2560u, 1600u, 4u,
                                             10240u, 16384000ull, &sw, &mod));
    assert(sw == GM_IOACCEL_SWIZZLE_LINEAR && mod == GM_DRM_MOD_LINEAR);
    assert(gm_ioaccel_import_select_modifier(st_linear, true, 2560u, 1600u, 4u,
                                             10240u, 16384000ull, &sw, &mod));
    assert(sw == GM_IOACCEL_SWIZZLE_LINEAR && mod == GM_DRM_MOD_LINEAR);

    /* Tiled SW_64KB_2D accepted when caller allowed it and pitch/BO size match. */
    assert(gm_ioaccel_import_select_modifier(st_tiled, true, 2560u, 1600u, 4u,
                                             10240u, 10240ull * 1664ull, &sw, &mod));
    assert(sw == GM_IOACCEL_SWIZZLE_64KB_2D && mod == GM_DRM_MOD_AMD_GFX12_64K_2D);
    assert(gm_ioaccel_import_select_modifier(st_tiled, true, 2560u, 1600u, 8u,
                                             20480u, 20480ull * 1600ull, &sw, &mod));
    assert(sw == GM_IOACCEL_SWIZZLE_64KB_2D && mod == GM_DRM_MOD_AMD_GFX12_64K_2D);

    /* Fail closed: tiled returned when caller did NOT allow tiled (GARNET_TILED_SCANOUT=0). */
    assert(!gm_ioaccel_import_select_modifier(st_tiled, false, 2560u, 1600u, 4u,
                                              10240u, 10240ull * 1664ull, &sw, &mod));
    /* Fail closed: undersized BO (linear size instead of 64KB_2D aligned height). */
    assert(!gm_ioaccel_import_select_modifier(st_tiled, true, 2560u, 1600u, 4u,
                                              10240u, 16384000ull, &sw, &mod));
    /* Fail closed: mismatched pitch, non-page-aligned BO, error status bits, unknown swizzle. */
    assert(!gm_ioaccel_import_select_modifier(st_tiled, true, 2560u, 1600u, 4u,
                                              10496u, 10496ull * 1664ull, &sw, &mod));
    assert(!gm_ioaccel_import_select_modifier(st_tiled, true, 2560u, 1600u, 4u,
                                              10240u, 10240ull * 1664ull + 1024ull, &sw, &mod));
    assert(!gm_ioaccel_import_select_modifier(st_tiled | 4u, true, 2560u, 1600u, 4u,
                                              10240u, 10240ull * 1664ull, &sw, &mod));
    assert(!gm_ioaccel_import_select_modifier((2u << RDNA4N_IOACCEL_STATUS_SWIZZLE_SHIFT), true,
                                              2560u, 1600u, 4u, 10240u, 10240ull * 1664ull, &sw, &mod));
    assert(!gm_ioaccel_import_select_modifier((4u << RDNA4N_IOACCEL_STATUS_SWIZZLE_SHIFT), true,
                                              2560u, 1600u, 4u, 10240u, 10240ull * 1664ull, &sw, &mod));

    /* 4b. Shared-VRAM VkImage usage mask: writable color attachments MUST carry
     * VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT (for programmable blending / framebuffer fetch)
     * across both linear and SW_64KB_2D imports; read-only omits RT/input bits. */
    const VkImageUsageFlags ro_usage = gm_ioaccel_vram_image_usage(false, false);
    assert((ro_usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0u);
    assert((ro_usage & (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) ==
           (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT));
    assert((ro_usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                        VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
                        VK_IMAGE_USAGE_STORAGE_BIT)) == 0u);

    const VkImageUsageFlags rw_usage = gm_ioaccel_vram_image_usage(true, false);
    assert((rw_usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0u);
    assert((rw_usage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT) != 0u);
    assert((rw_usage & VK_IMAGE_USAGE_STORAGE_BIT) == 0u);

    const VkImageUsageFlags rws_usage = gm_ioaccel_vram_image_usage(true, true);
    assert((rws_usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0u);
    assert((rws_usage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT) != 0u);
    assert((rws_usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0u);
    assert((rws_usage & VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT) == 0u);

    const VkImageUsageFlags rw_fb_usage = gm_ioaccel_vram_image_usage_ex(true, false, true);
    assert((rw_fb_usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0u);
    assert((rw_fb_usage & VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT) != 0u);
    const VkImageUsageFlags ro_fb_usage = gm_ioaccel_vram_image_usage_ex(false, false, true);
    assert((ro_fb_usage & VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT) == 0u);

    /* 5. GFX12 Inline DCC kill-switch, modifier encoding, and v2-dlsym fail-closed fallback. */
    assert(gm_ioaccel_dcc_scanout_env_enabled(NULL));
    assert(gm_ioaccel_dcc_scanout_env_enabled(""));
    assert(gm_ioaccel_dcc_scanout_env_enabled("1"));
    assert(!gm_ioaccel_dcc_scanout_env_enabled("0"));
    assert(GM_DRM_MOD_AMD_GFX12_64K_2D_DCC_256B == UINT64_C(0x0200000000082305));
    assert(GM_DRM_MOD_AMD_GFX12_64K_2D_DCC_128B == UINT64_C(0x0200000000042305));
    assert(RDNA4N_IOACCEL_IMPORT_F_ALLOW_DCC_64K_2D == (1u << 3));
    assert(RDNA4N_IOACCEL_IMPORT_F_ALLOW_DCC_128B == (1u << 4));
    assert(RDNA4N_IOACCEL_STATUS_DCC_BIT == (1u << 19));

    const uint32_t st_dcc_256 =
        (GM_IOACCEL_SWIZZLE_64KB_2D << RDNA4N_IOACCEL_STATUS_SWIZZLE_SHIFT) |
        RDNA4N_IOACCEL_STATUS_DCC_BIT |
        (GM_IOACCEL_DCC_BLK_256B << RDNA4N_IOACCEL_STATUS_DCC_MAX_BLK_SHIFT);
    const uint32_t st_dcc_128 =
        (GM_IOACCEL_SWIZZLE_64KB_2D << RDNA4N_IOACCEL_STATUS_SWIZZLE_SHIFT) |
        RDNA4N_IOACCEL_STATUS_DCC_BIT |
        (GM_IOACCEL_DCC_BLK_128B << RDNA4N_IOACCEL_STATUS_DCC_MAX_BLK_SHIFT);
    bool dcc_out = false;
    uint32_t blk_out = 99u;
    assert(gm_ioaccel_import_select_modifier_ex(st_dcc_256, true, true, 2560u, 1600u, 4u,
                                               10240u, 10240ull * 1664ull,
                                               &sw, &dcc_out, &blk_out, &mod));
    assert(sw == GM_IOACCEL_SWIZZLE_64KB_2D && dcc_out &&
           blk_out == GM_IOACCEL_DCC_BLK_256B && mod == GM_DRM_MOD_AMD_GFX12_64K_2D_DCC_256B);
    assert(gm_ioaccel_import_select_modifier_ex(st_dcc_128, true, true, 2560u, 1600u, 4u,
                                               10240u, 10240ull * 1664ull,
                                               &sw, &dcc_out, &blk_out, &mod));
    assert(sw == GM_IOACCEL_SWIZZLE_64KB_2D && dcc_out &&
           blk_out == GM_IOACCEL_DCC_BLK_128B && mod == GM_DRM_MOD_AMD_GFX12_64K_2D_DCC_128B);
    /* Fail closed when caller did NOT allow DCC (e.g. v2 dlsym absent or GARNET_DCC_SCANOUT=0). */
    assert(!gm_ioaccel_import_select_modifier_ex(st_dcc_256, true, false, 2560u, 1600u, 4u,
                                                10240u, 10240ull * 1664ull,
                                                &sw, &dcc_out, &blk_out, &mod));
    assert(!gm_ioaccel_import_select_modifier(st_dcc_256, true, 2560u, 1600u, 4u,
                                              10240u, 10240ull * 1664ull, &sw, &mod));
    /* Fail closed when linear status illegally carries DCC bit or unknown DCC block size. */
    assert(!gm_ioaccel_import_select_modifier_ex(RDNA4N_IOACCEL_STATUS_DCC_BIT, true, true,
                                                2560u, 1600u, 4u, 10240u, 16384000ull,
                                                &sw, &dcc_out, &blk_out, &mod));
    const uint32_t st_dcc_bad_blk =
        (GM_IOACCEL_SWIZZLE_64KB_2D << RDNA4N_IOACCEL_STATUS_SWIZZLE_SHIFT) |
        RDNA4N_IOACCEL_STATUS_DCC_BIT |
        (3u << RDNA4N_IOACCEL_STATUS_DCC_MAX_BLK_SHIFT);
    assert(!gm_ioaccel_import_select_modifier_ex(st_dcc_bad_blk, true, true, 2560u, 1600u, 4u,
                                                10240u, 10240ull * 1664ull,
                                                &sw, &dcc_out, &blk_out, &mod));

    /* 5b. PAGEON_DONE status bit (bit 22) decoding, modifier compatibility, and one-shot cache clear. */
    assert(!gm_ioaccel_import_status_pageon_done(0u));
    assert(!gm_ioaccel_import_status_pageon_done(st_dcc_256));
    assert(gm_ioaccel_import_status_pageon_done(RDNA4N_IOACCEL_STATUS_PAGEON_DONE_BIT));
    assert(gm_ioaccel_import_status_pageon_done(st_dcc_256 | RDNA4N_IOACCEL_STATUS_PAGEON_DONE_BIT));
    assert(gm_ioaccel_import_status_pageon_done(st_dcc_128 | RDNA4N_IOACCEL_STATUS_PAGEON_DONE_BIT));

    assert(gm_ioaccel_import_select_modifier_ex(RDNA4N_IOACCEL_STATUS_PAGEON_DONE_BIT,
                                                false, false, 1920u, 1080u, 4u,
                                                7680u, 7680ull * 1080ull,
                                                &sw, &dcc_out, &blk_out, &mod));
    assert(sw == GM_IOACCEL_SWIZZLE_LINEAR && !dcc_out && mod == GM_DRM_MOD_LINEAR);

    assert(gm_ioaccel_import_select_modifier_ex(st_dcc_256 | RDNA4N_IOACCEL_STATUS_PAGEON_DONE_BIT,
                                                true, true, 2560u, 1600u, 4u,
                                                10240u, 10240ull * 1664ull,
                                                &sw, &dcc_out, &blk_out, &mod));
    assert(sw == GM_IOACCEL_SWIZZLE_64KB_2D && dcc_out &&
           blk_out == GM_IOACCEL_DCC_BLK_256B && mod == GM_DRM_MOD_AMD_GFX12_64K_2D_DCC_256B);

    {
        gm_ioaccel_vram_cache_t pcache;
        gm_ioaccel_vram_cache_init(&pcache, 8ull << 30, true, NULL, NULL);
        gm_ioaccel_vram_key_t pk = {
            .iosurface_id = 9001u, .pixel_format = GM_PF_BGRA8Unorm,
            .width = 1280u, .height = 720u, .bytes_per_row = 5120u,
            .usage = 1u, .plane = 0u, .alloc_size = 5120ull * 720ull,
        };
        gm_ioaccel_vram_val_t pv;
        memset(&pv, 0, sizeof(pv));
        pv.vram_mem = (VkDeviceMemory)(uintptr_t)0x9101u;
        pv.img = (VkImage)(uintptr_t)0x9201u;
        pv.view = (VkImageView)(uintptr_t)0x9301u;
        pv.bo_size = pk.alloc_size;
        pv.pageon_done = true;
        pv.layout = VK_IMAGE_LAYOUT_PREINITIALIZED;
        assert(gm_ioaccel_vram_cache_insert(&pcache, &pk, &pv, 1000ull, 0u, NULL));
        /* Caller's local pv retains pageon_done=true; cached lookup clears it (one-shot). */
        assert(pv.pageon_done);
        gm_ioaccel_vram_val_t pout;
        memset(&pout, 0, sizeof(pout));
        pout.pageon_done = true;
        assert(gm_ioaccel_vram_cache_lookup(&pcache, &pk, 2000ull, 0u, &pout));
        assert(!pout.pageon_done);
        gm_ioaccel_vram_cache_unref(&pcache, pv.vram_mem, 2500ull, 0u);
        gm_ioaccel_vram_cache_unref(&pcache, pv.vram_mem, 2600ull, 0u);
        gm_ioaccel_vram_cache_destroy(&pcache);
    }

    /* 6. Production wiring check in garnet_textures.m: tiled/DCC modifier probe, import flags,
     * v2-dlsym graceful fallback, shared-VRAM usage helper, and fail-closed linear-fallback guard. */
    char *tex_src = read_text_file_alloc("../garnet_textures.m");
    if (!tex_src) tex_src = read_text_file_alloc("src/garnet-metal/garnet_textures.m");
    assert(tex_src != NULL);
    const char *imp_fn = strstr(tex_src, "static BOOL gm_ioaccel_vram_import_vk_resources(");
    assert(imp_fn != NULL);
    assert(strstr(tex_src, "GARNET_TILED_SCANOUT") != NULL);
    assert(strstr(tex_src, "GARNET_DCC_SCANOUT") != NULL);
    assert(strstr(imp_fn, "gm_ioaccel_vram_image_usage(") != NULL);
    assert(strstr(imp_fn, "GM_DRM_MOD_AMD_GFX12_64K_2D") != NULL);
    const char *dcc128_pos = strstr(imp_fn, "GM_DRM_MOD_AMD_GFX12_64K_2D_DCC_128B");
    const char *dcc256_pos = strstr(imp_fn, "GM_DRM_MOD_AMD_GFX12_64K_2D_DCC_256B");
    assert(dcc128_pos != NULL && dcc256_pos != NULL && dcc128_pos < dcc256_pos);
    assert(strstr(imp_fn, "RDNA4N_IOACCEL_IMPORT_F_ALLOW_TILED_64K_2D") != NULL);
    assert(strstr(imp_fn, "RDNA4N_IOACCEL_IMPORT_F_ALLOW_DCC_64K_2D") != NULL);
    assert(strstr(imp_fn, "RDNA4N_IOACCEL_IMPORT_F_ALLOW_DCC_128B") != NULL);
    assert(strstr(imp_fn, "radvImportVramBoV2") != NULL);
    assert(strstr(imp_fn, "gm_ioaccel_import_select_modifier_ex(") != NULL);
    const char *imp_end = strstr(imp_fn, "\nstatic ");
    const char *lin_tiling = strstr(imp_fn, ".tiling = VK_IMAGE_TILING_LINEAR");
    assert(lin_tiling == NULL || (imp_end && lin_tiling > imp_end));
    free(tex_src);
}

static void test_vs_cache_cross_wrapper_write_gen_and_gfx_att(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t dev;
    gm_memory_pool_t pool;
    gm_vram_surf_cache_t vc;
    assert(gm_vk_device_open(&dev, &vk, &plat, true) == VK_SUCCESS);
    gm_memory_pool_init(&pool, &dev, 64ull << 20);
    gm_vs_cache_init(&vc, &dev, &pool, true, false);

    VkImage img = VK_NULL_HANDLE;
    uint64_t vs_id = 0ull;
    bool is_new = false;
    VkImageLayout lay = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageUsageFlags usage = 0u;
    VkImageCreateFlags flags = 0u;
    bool has_storage = false;
    assert(gm_vs_cache_bind_display_owned_ex(
               &vc, 4100u, 512u, 512u, GM_PF_BGRA8Unorm, 1000ull, false,
               NULL, NULL, &img, &vs_id, &is_new, &lay, &usage, &flags, &has_storage) == VK_SUCCESS);
    assert(is_new && vs_id != 0ull && img != VK_NULL_HANDLE);

    /* Initial state: write_gen == 0, last_writer_was_gfx_att == false. */
    uint64_t live_gen = 99ull;
    bool live_gfx_att = true;
    assert(gm_vs_cache_sync_state(&vc, vs_id, &lay, &live_gen, &live_gfx_att));
    assert(live_gen == 0ull && !live_gfx_att);

    /* Wrapper A renders to vs_id as a color attachment (layout + note_write + gfx_att). */
    gm_vs_cache_set_layout(&vc, vs_id, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    const uint64_t g1 = gm_vs_cache_note_write(&vc, vs_id, false);
    assert(g1 == 1ull);
    gm_vs_cache_set_last_writer_gfx_att(&vc, vs_id, true);

    /* Wrapper B (pre-existing with synced_gen=0) observes live_gen=1, COLOR_ATTACHMENT_OPTIMAL,
     * and last_writer_was_gfx_att=true even when layout stays unchanged on subsequent ops. */
    uint64_t wrapper_b_synced = 0ull;
    assert(gm_vs_cache_sync_state(&vc, vs_id, &lay, &live_gen, &live_gfx_att));
    assert(lay == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL && live_gen == 1ull && live_gfx_att);
    assert(live_gen != wrapper_b_synced);

    /* Transition into feedback-loop preserves last_writer_was_gfx_att when clear_gfx_att=false. */
    wrapper_b_synced = gm_vs_cache_note_barrier(&vc, vs_id,
                                                VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT,
                                                false);
    assert(wrapper_b_synced == 1ull);
    assert(gm_vs_cache_sync_state(&vc, vs_id, &lay, &live_gen, &live_gfx_att));
    assert(lay == VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT && live_gen == 1ull && live_gfx_att);

    /* Transition out to SHADER_READ_ONLY_OPTIMAL with clear_gfx_att=true clears gfx_att and
     * disarms needs_read_barrier while matching wrapper_b_synced. */
    wrapper_b_synced = gm_vs_cache_note_barrier(&vc, vs_id, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, true);
    assert(wrapper_b_synced == 1ull);
    assert(gm_vs_cache_sync_state(&vc, vs_id, &lay, &live_gen, &live_gfx_att));
    assert(lay == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && live_gen == 1ull && !live_gfx_att);

    bool needs_barrier = true;
    uint64_t lookup_gen = 0ull;
    assert(gm_vs_cache_lookup_existing_ex(&vc, 4100u, 512u, 512u, GM_PF_BGRA8Unorm,
                                          &img, &vs_id, &lay, NULL, NULL,
                                          NULL, NULL, NULL, &needs_barrier, &lookup_gen));
    assert(!needs_barrier && lookup_gen == 1ull);
    gm_vs_cache_put(&vc, vs_id);

    /* Second write via Wrapper A advances write_gen to 2 and re-arms barrier for Wrapper B. */
    const uint64_t g2 = gm_vs_cache_note_write(&vc, vs_id, true);
    assert(g2 == 2ull);
    assert(gm_vs_cache_sync_state(&vc, vs_id, &lay, &live_gen, &live_gfx_att));
    assert(live_gen == 2ull && live_gen != wrapper_b_synced && live_gfx_att);

    gm_vs_cache_put(&vc, vs_id);
    gm_vs_cache_destroy(&vc);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);

    /* Also verify ioaccel_vram cache layout sync preserves ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT. */
    gm_ioaccel_vram_cache_t ivc;
    gm_ioaccel_vram_cache_init(&ivc, 8ull << 30, true, NULL, NULL);
    gm_ioaccel_vram_key_t k = {
        .iosurface_id = 777u, .pixel_format = GM_PF_BGRA8Unorm,
        .width = 1920u, .height = 1080u, .bytes_per_row = 7680u,
        .usage = 5u, .plane = 0u, .alloc_size = 1920ull * 1080ull * 4ull,
    };
    gm_ioaccel_vram_val_t v;
    memset(&v, 0, sizeof(v));
    v.vram_mem = (VkDeviceMemory)(uintptr_t)0x5555u;
    v.img = (VkImage)(uintptr_t)0x6666u;
    v.view = (VkImageView)(uintptr_t)0x7777u;
    v.bo_size = k.alloc_size;
    v.layout = VK_IMAGE_LAYOUT_GENERAL;
    assert(gm_ioaccel_vram_cache_insert(&ivc, &k, &v, 1000ull, 0u, NULL));
    gm_ioaccel_vram_cache_set_layout(&ivc, v.vram_mem, VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT);
    const uint64_t iv_wgen = gm_ioaccel_vram_cache_note_write(&ivc, v.vram_mem);
    assert(iv_wgen == 1ull);
    VkImageLayout iv_lay = VK_IMAGE_LAYOUT_UNDEFINED;
    uint64_t iv_gen = 0ull;
    assert(gm_ioaccel_vram_cache_sync_state(&ivc, v.vram_mem, &iv_lay, &iv_gen));
    assert(iv_lay == VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT);
    assert(iv_gen == 1ull);
    gm_ioaccel_vram_cache_unref(&ivc, v.vram_mem, 1100ull, 0u);
    gm_ioaccel_vram_cache_destroy(&ivc);
}

static void test_submit_resync_att_fetch_view_and_memoryless_zero(void) {
    /* 1. Submit-time ioaccel_vram resync runs only for read-synced shared-VRAM IOSurfaces,
     *    and skips redundant kernel SYNC_SEED on immediate zero-wait submits with unchanged seed. */
    assert(gm_ioaccel_should_resync_at_submit(true, true, true));
    assert(!gm_ioaccel_should_resync_at_submit(true, true, false));  /* write-only full-clear target */
    assert(!gm_ioaccel_should_resync_at_submit(false, true, true));  /* non-shared-VRAM IOSurface */
    assert(!gm_ioaccel_should_resync_at_submit(true, false, true));  /* no IOSurface backing */
    assert(!gm_ioaccel_should_resync_at_submit(false, false, false));
    assert(!gm_ioaccel_should_resync_nonsegmented_submit(false, 42u, 42u));
    assert(gm_ioaccel_should_resync_nonsegmented_submit(false, 43u, 42u));
    assert(gm_ioaccel_should_resync_nonsegmented_submit(true, 42u, 42u));

    /* 2. Programmable-blend attachment fetch view mode never binds an IDENTITY attachment
     *    view into a sampled bindless slot for A8Unorm or non-identity swizzled textures. */
    assert(gm_select_att_fetch_view_mode(true, true, true) == GM_ATT_FETCH_VIEW_ROOT_SAMPLED);
    assert(gm_select_att_fetch_view_mode(true, false, false) == GM_ATT_FETCH_VIEW_ROOT_SAMPLED);
    assert(gm_select_att_fetch_view_mode(false, true, true) == GM_ATT_FETCH_VIEW_REUSE_ATT);
    assert(gm_select_att_fetch_view_mode(false, true, false) == GM_ATT_FETCH_VIEW_REUSE_ATT);
    /* Single-mip 2D A8Unorm / swizzled attachment reuses swizzled root view directly. */
    assert(gm_select_att_fetch_view_mode(false, false, true) == GM_ATT_FETCH_VIEW_ROOT_SAMPLED);
    /* Sub-mip / array-slice / multi-layer A8Unorm / swizzled attachment allocates a dedicated sampled view. */
    assert(gm_select_att_fetch_view_mode(false, false, false) == GM_ATT_FETCH_VIEW_CREATE_SWIZZLED);

    /* 3. Recycled DEVICE_LOCAL memoryless blocks backed by regular VRAM pools must be zeroed. */
    assert(gm_texture_should_zero_reused(false, false));
    assert(!gm_texture_should_zero_reused(true, false));
    assert(!gm_texture_should_zero_reused(false, true));
    assert(!gm_texture_should_zero_reused(true, true));

    /* 4. Write-intent SYNC_SEED scanout retirement fencing (RDNA4N_IOACCEL_SYNC_F_FOR_WRITE)
     *    stays wired across garnet_surface.m (with older-kernel retry) and garnet_command_buffer.m. */
    char *surf_src = read_text_file_alloc("../garnet_surface.m");
    if (!surf_src) surf_src = read_text_file_alloc("src/garnet-metal/garnet_surface.m");
    assert(surf_src != NULL);
    assert(strstr(surf_src, "RDNA4N_IOACCEL_SYNC_F_FOR_WRITE") != NULL);
    assert(strstr(surf_src, "rdna4_ioaccel_res_sync_seed_flags") != NULL);
    free(surf_src);

    char *cb_src = read_text_file_alloc("../garnet_command_buffer.m");
    if (!cb_src) cb_src = read_text_file_alloc("src/garnet-metal/garnet_command_buffer.m");
    assert(cb_src != NULL);
    assert(strstr(cb_src, "_ioAccelWriteSyncedTextures") != NULL);
    assert(strstr(cb_src, "rdna4_ioaccel_res_sync_seed_flags(root, skipPageon, forWrite") != NULL);
    assert(strstr(cb_src, "skipIoAccelPageon:skipPageon forWrite:YES") != NULL);
    assert(strstr(cb_src, "rdna4FenceIOAccelWriteTargetsBeforeSubmit") != NULL);
    assert(strstr(cb_src, "gm_cb_has_unsubmitted_event_segments(") != NULL);
    assert(strstr(cb_src, "gm_ioaccel_should_resync_nonsegmented_submit(") != NULL);
    assert(strstr(cb_src, "QOS_CLASS_USER_INTERACTIVE") != NULL);
    free(cb_src);
}

static void test_issue18_sync_seed_wait_attach_and_source_pins(void) {
    /* 1. Pure wait-attachment admission policy for SYNC_SEED external timeline waits. */
    assert(!gm_ioaccel_sync_should_attach_wait(0ull, 5ull, false, 0ull));
    assert(!gm_ioaccel_sync_should_attach_wait(99ull, 0ull, false, 0ull));
    assert(!gm_ioaccel_sync_should_attach_wait(99ull, 5ull, true, 5ull));
    assert(!gm_ioaccel_sync_should_attach_wait(99ull, 5ull, true, 9ull));
    assert(gm_ioaccel_sync_should_attach_wait(99ull, 5ull, true, 4ull));
    assert(gm_ioaccel_sync_should_attach_wait(99ull, 5ull, false, 99ull));

    /* 2. Source contract: garnet_surface.m uses gm_ioaccel_sync_should_attach_wait and clears
     *    stale shadow-fence state instead of resurrecting dropped kernel tokens. */
    char *surf_src = read_text_file_alloc("../garnet_surface.m");
    if (!surf_src) surf_src = read_text_file_alloc("src/garnet-metal/garnet_surface.m");
    assert(surf_src != NULL);
    assert(strstr(surf_src, "gm_ioaccel_sync_should_attach_wait(") != NULL);
    assert(strstr(surf_src, "get_semaphore_counter_value(") != NULL);
    assert(strstr(surf_src, "token = root->_ioAccelSyncFenceToken;") == NULL);
    free(surf_src);
}

static void test_webkit_small_bar_sync_and_full_bar_async_policy(void) {
    /* WebKit / Chromium GPU helpers must never be forced onto unconditional
     * drawn-first waitUntilScheduled sync (which would serialize Full-BAR ioaccel_vram). */
    assert(!gm_cb_proc_requires_drawn_first_sched("com.apple.WebKit.GPU"));
    assert(!gm_cb_proc_requires_drawn_first_sched(
        "/System/Library/Frameworks/WebKit.framework/Versions/A/XPCServices/com.apple.WebKit.GPU.xpc/Contents/MacOS/com.apple.WebKit.GPU"));
    assert(!gm_cb_proc_requires_drawn_first_sched("Google Chrome Helper (GPU)"));
    assert(!gm_cb_sync_wait_sched_policy("com.apple.WebKit.GPU", NULL));
    assert(!gm_cb_sync_wait_sched_policy("Google Chrome Helper (GPU)", NULL));

    /* Full-BAR (and timeline-published) pure ioaccel_vram IOSurface writes stay async. */
    assert(!gm_cb_wait_scheduled_needs_completion_ex(
        /*force_sync_env=*/false, /*has_ios_handoff=*/false,
        /*schedule_after_publish=*/false, /*allow_ws_async_sched=*/false,
        /*has_non_ioaccel_ios_write=*/false, /*has_ioaccel_writes=*/true,
        /*ioaccel_shared_writes_published=*/true,
        /*has_unsubmitted_event_segments=*/false, /*has_sched_handlers=*/false));

    /* Small-BAR / fallback host_import IOSurface writes always wait for completion before
     * waitUntilScheduled returns (both with _iosHandoff staging and without _iosHandoff,
     * even if schedule_after_publish were false). */
    assert(gm_cb_wait_scheduled_needs_completion_ex(
        false, true, true, false, true, false, false, false, false));
    assert(gm_cb_wait_scheduled_needs_completion_ex(
        false, false, true, false, true, false, false, false, false));
    assert(gm_cb_wait_scheduled_needs_completion_ex(
        false, false, false, false, true, false, false, false, false));

    /* Unpublished ioaccel_vram (e.g. missing/failed GPU timeline publish) and mixed
     * ioaccel_vram + host_import CBs fail closed to completion wait. */
    assert(gm_cb_wait_scheduled_needs_completion_ex(
        false, false, false, false, false, true, false, false, false));
    assert(gm_cb_wait_scheduled_needs_completion_ex(
        false, false, false, false, true, true, true, false, false));
}

static void test_v030_mesh_linked_and_vscache_hardening_pins(void) {
    /* 1. garnet_mesh.m: linked gm2vrt_pipeline_compile_mesh is default-ON primary path,
     *    single-stage fallback stays gated with diagnostics, no shadowed _v5Facts/_alphaToOne
     *    ivars in RDNA4MeshRenderPipelineState (), and dealloc destroys _pl and _dsl[1]. */
    char *mesh_src = read_text_file_alloc("../garnet_mesh.m");
    if (!mesh_src) mesh_src = read_text_file_alloc("src/garnet-metal/garnet_mesh.m");
    assert(mesh_src != NULL);
    const char *mesh_ext = strstr(mesh_src, "@interface RDNA4MeshRenderPipelineState ()");
    const char *mesh_ext_end = mesh_ext ? strstr(mesh_ext, "@end") : NULL;
    assert(mesh_ext != NULL && mesh_ext_end != NULL);
    size_t ext_len = (size_t)(mesh_ext_end - mesh_ext);
    char *ext_slice = (char *)malloc(ext_len + 1u);
    assert(ext_slice != NULL);
    memcpy(ext_slice, mesh_ext, ext_len);
    ext_slice[ext_len] = '\0';
    assert(strstr(ext_slice, "BOOL _alphaToOne;") == NULL);
    assert(strstr(ext_slice, "rdna4x_v5_runtime_facts_t _v5Facts;") == NULL);
    free(ext_slice);

    assert(strstr(mesh_src, "if (!emul && !hasDescLinkage && rdna4x_v5_ensure_xlib() != NULL)") != NULL);
    assert(strstr(mesh_src, "linked gm2vrt_pipeline_compile_mesh fell back to single-stage translation") != NULL);
    assert(strstr(mesh_src, "memset(&_v5Facts, 0, sizeof(_v5Facts));") != NULL);
    assert(strstr(mesh_src, "mode=%d linked=%u") != NULL);
    assert(strstr(mesh_src, "if (_pl && _pl != _fast.layout)") != NULL);
    assert(strstr(mesh_src, "vkDestroyDescriptorSetLayout(RDNA4R.dev, _dsl[1], NULL)") != NULL);
    free(mesh_src);

    /* 2. garnet_surface.m: Class 2 non-_disp g_vsCache attaches OPTIMAL VkImageView fail-closed
     *    via gm_render_image_view_ready and drops dead g_vsCaptureActiveUntilNs. */
    char *surf_src = read_text_file_alloc("../garnet_surface.m");
    if (!surf_src) surf_src = read_text_file_alloc("src/garnet-metal/garnet_surface.m");
    assert(surf_src != NULL);
    assert(strstr(surf_src, "static BOOL gm_surface_attach_opt_img(") != NULL);
    assert(strstr(surf_src, "gm_render_image_view_ready(vr, view)") != NULL);
    assert(strstr(surf_src, "g_vsCaptureActiveUntilNs") == NULL);
    free(surf_src);

    /* 3. garnet_textures.m: _disp stays excluded from g_vsCache and non-ioaccel dealloc
     *    queues VkImageView retirement before releasing g_vsCache ref via rdna4_vs_put. */
    char *tex_src = read_text_file_alloc("../garnet_textures.m");
    if (!tex_src) tex_src = read_text_file_alloc("src/garnet-metal/garnet_textures.m");
    assert(tex_src != NULL);
    assert(strstr(tex_src, "if (cacheFmt && !_disp && rdna4_is_ws() && RDNA4R.ok && rdna4_vs_try_bind(self, NULL))") != NULL);
    const char *dealloc_sec = strstr(tex_src, "- (void)dealloc {\n    rdna4_v4_texture_release(self);");
    assert(dealloc_sec != NULL);
    const char *defer_view_pos = strstr(dealloc_sec, "} else if (deferView != VK_NULL_HANDLE && RDNA4R.ok) {");
    const char *vs_put_after = defer_view_pos ? strstr(defer_view_pos, "rdna4_vs_put(_vsId);") : NULL;
    assert(defer_view_pos != NULL && vs_put_after != NULL);
    free(tex_src);
}

static void test_vs_plane_allowed(void) {
    /* Single-plane surfaces (plane_count 0 or 1) allow plane 0 only. */
    assert(gm_vs_plane_allowed(0u, 0u));
    assert(gm_vs_plane_allowed(0u, 1u));

    /* Multi-plane YCbCr surfaces stay off Class 2, and plane 1 is never allowed. */
    assert(!gm_vs_plane_allowed(0u, 2u));
    assert(!gm_vs_plane_allowed(0u, 3u));
    assert(!gm_vs_plane_allowed(1u, 0u));
    assert(!gm_vs_plane_allowed(1u, 1u));
    assert(!gm_vs_plane_allowed(1u, 2u));
    assert(!gm_vs_plane_allowed(1u, 3u));
}

typedef struct {
    gm_vram_surf_cache_t *vc;
    bool                  result;
    bool                  rewrite;
    uint32_t              calls;
} vs_writeback_ctx_t;

static bool vs_writeback_cb(void *ctx, const gm_vram_surf_entry_t *e) {
    vs_writeback_ctx_t *wc = (vs_writeback_ctx_t *)ctx;
    wc->calls++;
    /* Same timestamp as the snapshot: only the write generation can tell them apart. */
    if (wc->rewrite) gm_vs_cache_mark_dirty(wc->vc, e->vs_id, e->last_write_ns);
    return wc->result;
}

static bool vs_entry_dirty(const gm_vram_surf_cache_t *vc, uint64_t vs_id) {
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        if (vc->entries[i].occupied && vc->entries[i].vs_id == vs_id) return vc->entries[i].dirty_for_ios;
    }
    assert(!"entry missing");
    return false;
}

/* Every write-back path keeps the entry dirty on failure or on a write during the copy. */
static void test_vs_writeback_failure_stays_dirty(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    gm_vk_dispatch_t vk_disp;
    mock_vk_fill_dispatch(&vk_disp);
    gm_platform_ops_t plat;
    mock_vk_fill_platform(&mock, &plat);
    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk_disp, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &vkd, 64ull * 1024ull * 1024ull);
    gm_vram_surf_cache_t vc;
    gm_vs_cache_init(&vc, &vkd, &pool, true, false);

    VkImage img = VK_NULL_HANDLE;
    uint64_t vs_id = 0ull;
    assert(gm_vs_cache_observe_and_bind(&vc, 700u, 512u, 512u, 80u, "WindowServerComposite",
                                        1000u, &img, &vs_id) == VK_INCOMPLETE);
    assert(gm_vs_cache_observe_and_bind(&vc, 700u, 512u, 512u, 80u, "WindowServerComposite",
                                        1010u, &img, &vs_id) == VK_SUCCESS);
    gm_vs_cache_put(&vc, vs_id);

    const uint64_t written = 100000000ull;
    const uint64_t idle = written + GM_VS_IDLE_FLUSH_NS + 1ull;
    for (int rewrite = 0; rewrite < 2; ++rewrite) {
        vs_writeback_ctx_t wc = { .vc = &vc, .result = rewrite != 0, .rewrite = rewrite != 0 };
        gm_vs_cache_mark_dirty(&vc, vs_id, written);
        (void)gm_vs_cache_flush_one(&vc, vs_id, vs_writeback_cb, &wc);
        assert(wc.calls == 1u && vs_entry_dirty(&vc, vs_id));
        (void)gm_vs_cache_flush_iosurface(&vc, 700u, vs_writeback_cb, &wc);
        assert(wc.calls == 2u && vs_entry_dirty(&vc, vs_id));
        assert(gm_vs_cache_flush_idle(&vc, idle, vs_writeback_cb, &wc) == 0u);
        assert(wc.calls == 3u && vs_entry_dirty(&vc, vs_id));
    }

    vs_writeback_ctx_t ok = { .vc = &vc, .result = true };
    assert(gm_vs_cache_flush_idle(&vc, idle, vs_writeback_cb, &ok) == 1u);
    assert(!vs_entry_dirty(&vc, vs_id));

    gm_vs_cache_destroy(&vc);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

int main(void) {
    test_vs_plane_allowed();
    test_vs_writeback_failure_stays_dirty();
    test_ws_vram_surface_cache_and_dcc();
    test_impcache_and_hic_bounds();
    test_ws_vram_idle_flush_quiescence();
    test_v021_vs_cache_refcnt_eviction_and_unlock_flush();
    test_class1_display_vram_bind_and_layout();
    test_shadow_fence_cache_lru_and_deferred_reap();
    test_vs_cache_ios_owner_retain_evict_and_destroy();
    test_class2_storage_barrier_leak_fix_and_pressure_caps();
    test_lock_order_nested_pool_alloc_and_capture_syms();
    test_display_pipe_sync_and_iosurface_policy();
    test_impcache_byte_cap_lru_idle_and_active_protection();
    test_impcache_vram_scaled_caps_and_resize();
    test_buf_tex_linear_imported_default_and_killswitch();
    test_ioaccel_shared_vram_wait_sched_and_idle_flush_policy();
    test_ioaccel_tex_preflight_and_deferred_retire();
    test_ioaccel_vram_cache_staging_cache_and_import_preflight();
    test_ioaccel_vram_cache_hotfix_invariants();
    test_ioaccel_tiled_64k_2d_policy_and_modifier();
    test_wait_scheduled_decoupling_ex();
    test_managed_parent_buf_view_and_texel_write_policy();
    test_blit_copy_image_compatible_and_whole_plan();
    test_422_formats_and_simmetalhost_wait_sched();
    test_vs_cache_cross_wrapper_write_gen_and_gfx_att();
    test_submit_resync_att_fetch_view_and_memoryless_zero();
    test_issue18_sync_seed_wait_attach_and_source_pins();
    test_webkit_small_bar_sync_and_full_bar_async_policy();
    test_v030_mesh_linked_and_vscache_hardening_pins();
    printf("PASS test-core-surface-display\n");
    return 0;
}
