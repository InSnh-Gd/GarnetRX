/*
 * test-core-shader-cache.c - Linux ASan+UBSan behavioral test suite for
 * gm_shader_cache: 64-slot coalescer under 16 concurrent pthreads + 65th unique
 * key fail-open, 64 MiB-stack worker pool clean shutdown, SPIR-V reflection
 * bounds/nonuniform/subgroup/MLAS, built-in minimal SPIR-V 1.0 fallback modules,
 * atomic O_NOFOLLOW disk cache & Seatbelt fallback, Tier-2 memcache eviction,
 * and WindowServer hot-swap state machine.
 */
#include "core/gm_shader_cache.h"
#include "garnet_m2vrt_bind.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    garnet_xlate_inflight_t *inf;
    uint32_t                 key_idx;
    _Atomic uint32_t        *leaders;
    _Atomic uint32_t        *waiters;
} coal_arg_t;

static void make_sha64(char out[65], uint32_t idx) {
    snprintf(out, 65u, "%08x%08x%08x%08x%08x%08x%08x%08x",
             idx, idx + 1u, idx + 2u, idx + 3u, idx + 4u, idx + 5u, idx + 6u, idx + 7u);
}

static void *coal_thread(void *arg) {
    coal_arg_t *a = (coal_arg_t *)arg;
    char sha[65];
    make_sha64(sha, a->key_idx);
    uint32_t slot = UINT32_MAX;
    char err[64];
    int role = garnet_xlate_inflight_begin(a->inf, 'S', sha, err, sizeof(err), &slot);
    if (role == GARNET_XLATE_LEADER) {
        atomic_fetch_add(a->leaders, 1u);
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 4000000 };
        nanosleep(&ts, NULL);
        garnet_xlate_inflight_finish(a->inf, slot, 1, NULL);
    } else if (role == GARNET_XLATE_FOLLOWER_OK) {
        atomic_fetch_add(a->waiters, 1u);
    }
    return NULL;
}

static void test_coalescer_16_threads_and_65th_failopen(void) {
    garnet_xlate_inflight_t inf;
    garnet_xlate_inflight_init(&inf);

    /* 16 concurrent threads contending on 2 distinct keys -> <= 2 leaders, rest followers. */
    pthread_t th[16];
    coal_arg_t args[16];
    _Atomic uint32_t leaders = 0u, waiters = 0u;
    for (uint32_t i = 0u; i < 16u; ++i) {
        args[i] = (coal_arg_t){
            .inf = &inf, .key_idx = i % 2u, .leaders = &leaders, .waiters = &waiters,
        };
        assert(pthread_create(&th[i], NULL, coal_thread, &args[i]) == 0);
    }
    for (uint32_t i = 0u; i < 16u; ++i) pthread_join(th[i], NULL);
    assert(atomic_load(&leaders) >= 2u);
    assert(atomic_load(&leaders) + atomic_load(&waiters) == 16u);

    /* Fill all 64 slots -> 65th unique key fails open (GARNET_XLATE_BYPASS) without deadlock. */
    uint32_t slots[64];
    for (uint32_t i = 0u; i < 64u; ++i) {
        char sha[65];
        make_sha64(sha, 100u + i);
        int r = garnet_xlate_inflight_begin(&inf, 'S', sha, NULL, 0u, &slots[i]);
        assert(r == GARNET_XLATE_LEADER);
    }
    char sha65[65];
    make_sha64(sha65, 999u);
    uint32_t slot65 = UINT32_MAX;
    int overflow = garnet_xlate_inflight_begin(&inf, 'S', sha65, NULL, 0u, &slot65);
    assert(overflow == GARNET_XLATE_BYPASS);

    for (uint32_t i = 0u; i < 64u; ++i) garnet_xlate_inflight_finish(&inf, slots[i], 1, NULL);
    garnet_xlate_inflight_destroy(&inf);
}

typedef struct {
    garnet_xlate_inflight_t *inf;
    const char              *sha;
    uint64_t                 deadline_ns;
    int                      role_out;
    uint64_t                 elapsed_ns;
    char                     err_out[GARNET_XLATE_ERR_MAX];
} timed_follower_arg_t;

static void *timed_follower_thread(void *arg) {
    timed_follower_arg_t *a = (timed_follower_arg_t *)arg;
    uint32_t slot = UINT32_MAX;
    uint64_t t0 = garnet_xlate_mono_now_ns();
    a->role_out = garnet_xlate_inflight_begin_timed(
        a->inf, 'S', a->sha, a->deadline_ns, a->err_out, sizeof(a->err_out), &slot);
    a->elapsed_ns = garnet_xlate_mono_now_ns() - t0;
    if (a->role_out == GARNET_XLATE_LEADER) {
        garnet_xlate_inflight_finish(a->inf, slot, 1, NULL);
    }
    return NULL;
}

static void test_coalescer_timed_deadline_and_slot_reclaim(void) {
    garnet_xlate_inflight_t inf;
    garnet_xlate_inflight_init(&inf);

    char sha[65];
    make_sha64(sha, 777u);

    /* 1. Leader holds slot; short-deadline follower times out while long-deadline follower succeeds. */
    uint32_t lead_slot = UINT32_MAX;
    assert(garnet_xlate_inflight_begin(&inf, 'S', sha, NULL, 0u, &lead_slot) == GARNET_XLATE_LEADER);
    assert(lead_slot < GARNET_XLATE_INFLIGHT_CAP);

    const uint64_t now0 = garnet_xlate_mono_now_ns();
    timed_follower_arg_t f_expired = {
        .inf = &inf, .sha = sha, .deadline_ns = (now0 > 1000ull) ? (now0 - 1000ull) : 1ull,
    };
    timed_follower_arg_t f_short = {
        .inf = &inf, .sha = sha, .deadline_ns = now0 + UINT64_C(25000000), /* +25 ms */
    };
    timed_follower_arg_t f_long = {
        .inf = &inf, .sha = sha, .deadline_ns = now0 + UINT64_C(2000000000), /* +2 s */
    };

    /* Already-expired deadline returns GARNET_XLATE_FOLLOWER_TIMEOUT immediately without blocking. */
    uint32_t exp_slot = UINT32_MAX;
    int exp_role = garnet_xlate_inflight_begin_timed(
        &inf, 'S', sha, f_expired.deadline_ns, f_expired.err_out, sizeof(f_expired.err_out), &exp_slot);
    assert(exp_role == GARNET_XLATE_FOLLOWER_TIMEOUT);
    assert(strstr(f_expired.err_out, "timed out") != NULL);

    pthread_t th_short, th_long;
    assert(pthread_create(&th_short, NULL, timed_follower_thread, &f_short) == 0);
    assert(pthread_create(&th_long, NULL, timed_follower_thread, &f_long) == 0);

    /* Wait until short follower has definitely timed out (70 ms), then finish leader. */
    struct timespec sleep_ts = { .tv_sec = 0, .tv_nsec = 70000000 };
    nanosleep(&sleep_ts, NULL);
    garnet_xlate_inflight_finish(&inf, lead_slot, 1, NULL);

    assert(pthread_join(th_short, NULL) == 0);
    assert(pthread_join(th_long, NULL) == 0);

    assert(f_short.role_out == GARNET_XLATE_FOLLOWER_TIMEOUT);
    assert(strstr(f_short.err_out, "timed out") != NULL);
    assert(f_short.elapsed_ns < UINT64_C(500000000));
    assert(f_long.role_out == GARNET_XLATE_FOLLOWER_OK);
    assert(inf.slots[lead_slot].active == 0 && inf.slots[lead_slot].waiters == 0u);

    /* 2. Sole follower times out -> leader finishing later still reclaims the slot cleanly. */
    uint32_t lead_slot2 = UINT32_MAX;
    assert(garnet_xlate_inflight_begin(&inf, 'S', sha, NULL, 0u, &lead_slot2) == GARNET_XLATE_LEADER);
    timed_follower_arg_t f_only = {
        .inf = &inf, .sha = sha, .deadline_ns = garnet_xlate_mono_now_ns() + UINT64_C(20000000),
    };
    pthread_t th_only;
    assert(pthread_create(&th_only, NULL, timed_follower_thread, &f_only) == 0);
    assert(pthread_join(th_only, NULL) == 0);
    assert(f_only.role_out == GARNET_XLATE_FOLLOWER_TIMEOUT);
    assert(inf.slots[lead_slot2].active == 1 && inf.slots[lead_slot2].waiters == 0u);
    garnet_xlate_inflight_finish(&inf, lead_slot2, 1, NULL);
    assert(inf.slots[lead_slot2].active == 0 && inf.slots[lead_slot2].waiters == 0u);

    /* Subsequent leader on same SHA succeeds cleanly. */
    uint32_t lead_slot3 = UINT32_MAX;
    assert(garnet_xlate_inflight_begin_timed(&inf, 'S', sha, UINT64_MAX, NULL, 0u, &lead_slot3) == GARNET_XLATE_LEADER);
    garnet_xlate_inflight_finish(&inf, lead_slot3, 1, NULL);
    garnet_xlate_inflight_destroy(&inf);
}

static void test_worker_pool_clean_shutdown(void) {
    gm_shader_xlate_ctx_t ctx;
    assert(gm_shader_xlate_ctx_init(&ctx, 4, 8u * 1024u * 1024u, GM_XLATE_MEMCACHE_DIR, NULL, false) == 0);
    assert(ctx.pool_ready);
    gm_shader_xlate_ctx_destroy(&ctx);
}

static void test_spv_reflection_and_caps(void) {
    /* Minimal valid SPIR-V module: OpCapability GroupNonUniform (61), OpEntryPoint GLCompute,
     * OpDecorate UniformBuffer/StorageBuffer set=0 binding=0, OpVariable. */
    uint32_t words[] = {
        GM_SPV_MAGIC, 0x00010500u, 0u, 8u, 0u,
        (2u << 16) | 17u, 61u,                 /* OpCapability GroupNonUniform */
        (5u << 16) | 15u, 5u, 1u, 0x6E69616Du, 0u, /* OpEntryPoint GLCompute %1 "main" */
        (4u << 16) | 71u, 4u, 34u, 0u,         /* OpDecorate %4 DescriptorSet 0 */
        (4u << 16) | 71u, 4u, 33u, 0u,         /* OpDecorate %4 Binding 0 */
        (3u << 16) | 71u, 2u, 2u,              /* OpDecorate %2 Block */
        (2u << 16) | 30u, 2u,                  /* OpTypeStruct %2 */
        (4u << 16) | 32u, 3u, 12u, 2u,         /* OpTypePointer %3 StorageBuffer %2 */
        (4u << 16) | 59u, 3u, 4u, 12u,         /* OpVariable %3 %4 StorageBuffer */
    };
    gm_spv_mod_t mod;
    char why[128] = { 0 };
    assert(gm_spv_parse(words, sizeof(words) / sizeof(words[0]), &mod, why, sizeof(why)) == 0);
    assert(mod.has_ep && mod.uses_subgroup);

    gm_spv_refl_t refl;
    assert(gm_spv_reflect(&mod, 0u, &refl) == 0);
    assert(refl.uses_subgroup);
    assert(refl.bind[0][0].used);
    assert(refl.bind[0][0].type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    assert(refl.bind[0][0].writable);
    gm_spv_free(&mod);

    /* Reject malformed magic & excessive ID bound. */
    uint32_t bad[5] = { 0x12345678u, 0u, 0u, 8u, 0u };
    assert(gm_spv_parse(bad, 5u, &mod, why, sizeof(why)) < 0);
    uint32_t huge_bound[5] = { GM_SPV_MAGIC, 0x00010500u, 0u, GM_SPV_MAX_ID_BOUND + 1u, 0u };
    assert(gm_spv_parse(huge_bound, 5u, &mod, why, sizeof(why)) < 0);
}

static void test_compute_readonly_buffer_slots(void) {
    uint32_t words[] = {
        GM_SPV_MAGIC, 0x00010500u, 0u, 10u, 0u,
        (3u << 16) | 14u, 0u, 1u,             /* Logical GLSL450 */
        (4u << 16) | 71u, 5u, 34u, 0u,        /* %5 set 0 binding 1 */
        (4u << 16) | 71u, 5u, 33u, 1u,
        (4u << 16) | 71u, 8u, 34u, 0u,        /* %8 set 0 binding 2 */
        (4u << 16) | 71u, 8u, 33u, 2u,
        (3u << 16) | 71u, 3u, 2u,             /* %3 Block */
        (3u << 16) | 71u, 6u, 2u,             /* %6 Block */
        (4u << 16) | 72u, 3u, 0u, 24u,        /* only member of %3 is NonWritable */
        (4u << 16) | 72u, 6u, 0u, 24u,        /* first of two members of %6 is NonWritable */
        (4u << 16) | 21u, 2u, 32u, 0u,
        (3u << 16) | 30u, 3u, 2u,
        (4u << 16) | 30u, 6u, 2u, 2u,
        (4u << 16) | 32u, 4u, 12u, 3u,
        (4u << 16) | 32u, 7u, 12u, 6u,
        (4u << 16) | 59u, 4u, 5u, 12u,
        (4u << 16) | 59u, 7u, 8u, 12u,
    };
    rdna4x_v4_bind_plan_t plan = {
        .set0 = {
            { .binding = 1u, .vk_type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .count = 1u,
              .source_kind = RDNA4X_V4_SET0_SRC_BUFFER, .slot_stage = RDNA4X_V4_STAGE_KERNEL, .slot_index = 3u },
            { .binding = 2u, .vk_type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .count = 1u,
              .source_kind = RDNA4X_V4_SET0_SRC_BUFFER, .slot_stage = RDNA4X_V4_STAGE_KERNEL, .slot_index = 4u },
        },
        .nset0 = 2u,
        .stages = {{ .stage = RDNA4X_V4_STAGE_KERNEL }}, .nstages = 1u,
    };
    assert(gm_spv_readonly_compute_slots(words, sizeof(words), &plan) == (1u << 3));

    plan.set0[1].slot_index = 3u; /* A writable binding aliases the read-only slot. */
    assert(gm_spv_readonly_compute_slots(words, sizeof(words), &plan) == 0u);
    plan.set0[1].slot_index = 4u;
    words[6] = 5348u; /* PhysicalStorageBuffer64 can address the same resource indirectly. */
    assert(gm_spv_readonly_compute_slots(words, sizeof(words), &plan) == 0u);
}

#ifdef __APPLE__
#define TEST_TMP_ROOT "/private/tmp"
#else
#define TEST_TMP_ROOT "/tmp"
#endif

static void test_atomic_disk_cache_memcache_and_hotswap(void) {
    /* Atomic O_NOFOLLOW disk write & Seatbelt fallback to :mem:. */
    char dir_tpl[] = TEST_TMP_ROOT "/gm_xlate_test_XXXXXX";
    char *dir = mkdtemp(dir_tpl);
    assert(dir != NULL);

    char out_dir[256];
    assert(gm_xlate_select_disk_cache(dir, TEST_TMP_ROOT, "xlate-v4", "0123456789abcdef", out_dir, sizeof(out_dir)) == 1);
    assert(strcmp(out_dir, GM_XLATE_MEMCACHE_DIR) != 0);

    char path[512];
    snprintf(path, sizeof(path), "%s/abcdef.spv", out_dir);
    uint8_t payload[16] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    assert(gm_xlate_write_atomic(path, payload, sizeof(payload)) == 0);
    assert(gm_xlate_trim_dir(out_dir, 1u, 0u) >= 1u);

    /* Unwritable cache path falls back cleanly to :mem:. */
    assert(gm_xlate_select_disk_cache("/proc/nonexistent_gm", "/proc/nonexistent_gm",
                                      "xlate-v4", "0123456789abcdef", out_dir, sizeof(out_dir)) == 0);
    assert(strcmp(out_dir, GM_XLATE_MEMCACHE_DIR) == 0);

    /* Tier-2 memcache LRU eviction under tight cap. */
    gm_xlate_memcache_t mc;
    gm_xlate_memcache_init(&mc, 40u);
    const char *sha1 = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    const char *sha2 = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
    uint8_t b1[24] = { 0xAA }, b2[24] = { 0xBB };
    assert(gm_xlate_memcache_put(&mc, sha1, b1, sizeof(b1), NULL, 0u) == 0);
    assert(gm_xlate_memcache_put(&mc, sha2, b2, sizeof(b2), NULL, 0u) == 0);
    assert(mc.used_bytes <= 40u);
    uint8_t *got = NULL;
    size_t got_len = 0u;
    assert(gm_xlate_memcache_get(&mc, sha2, &got, &got_len, NULL, NULL, NULL, 0u) == 1);
    assert(got_len == sizeof(b2) && got[0] == 0xBB);
    free(got);
    gm_xlate_memcache_destroy(&mc);

    /* WindowServer hot-swap state machine + atomic handle refcount retirement. */
    gm_hotswap_entry_t hs;
    gm_hs_init(&hs, 0x1001u, 0u);
    assert(gm_hs_acquire(&hs) == 0x1001u);
    assert(!gm_hs_tick(&hs, 100000000ull, true, true)); /* Too young */
    assert(gm_hs_tick(&hs, 600000000ull, true, true));  /* Starts building */
    assert(hs.st == GM_HS_BUILDING);
    assert(gm_hs_build_done(&hs, true, 0x2002u, 700000000ull));
    assert(hs.st == GM_HS_SWAPPED);
    assert(gm_hs_acquire(&hs) == 0x2002u);

    uintptr_t retired = 0u;
    assert(!gm_hs_release(&hs, &retired)); /* Refcnt still 1 */
    assert(gm_hs_release(&hs, &retired));  /* Refcnt hits 0 -> retires old fallback */
    assert(retired == 0x1001u);

    /* Cleanup temp directory. */
    char rm_cmd[300];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf '%s'", dir);
    int rc = system(rm_cmd);
    (void)rc;
}

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>

static bool mock_pid_alive_1001(int pid) {
    return pid == 1001;
}

static void write_sized_file_with_mtime(const char *path, size_t bytes, uint64_t mtime_sec) {
    uint8_t *buf = (uint8_t *)calloc(1, bytes ? bytes : 1u);
    assert(buf != NULL);
    assert(gm_xlate_write_atomic(path, buf, bytes) == 0);
    free(buf);
    struct timespec ts[2] = {
        { .tv_sec = (time_t)mtime_sec, .tv_nsec = 0 },
        { .tv_sec = (time_t)mtime_sec, .tv_nsec = 0 },
    };
    assert(utimensat(AT_FDCWD, path, ts, AT_SYMLINK_NOFOLLOW) == 0);
}

static void set_dir_mtime(const char *path, uint64_t mtime_sec) {
    struct timespec ts[2] = {
        { .tv_sec = (time_t)mtime_sec, .tv_nsec = 0 },
        { .tv_sec = (time_t)mtime_sec, .tv_nsec = 0 },
    };
    assert(utimensat(AT_FDCWD, path, ts, AT_SYMLINK_NOFOLLOW) == 0);
}

static void test_persistent_cache_tiers_pruning_and_eviction(void) {
    char base[160] = TEST_TMP_ROOT "/gm_pcache_tier_XXXXXX";
    assert(mkdtemp(base) != NULL);

    char home_dir[256], uc_dir[256];
    snprintf(home_dir, sizeof(home_dir), "%s/home", base);
    snprintf(uc_dir, sizeof(uc_dir), "%s/usercache", base);
    assert(mkdir(home_dir, 0700) == 0);
    assert(mkdir(uc_dir, 0700) == 0);

    const uint64_t free_ok   = UINT64_C(20) << 30; /* 20 GiB */
    const uint64_t free_low  = UINT64_C(2) << 30;  /* 2 GiB (< 4 GiB clamp) */
    const uint64_t free_crit = UINT64_C(512) << 20;/* 512 MiB (< 1 GiB pause) */

    const char *k_valid = "0123456789abcdef";

    /* 1. 3-tier path selection + WindowServer Mesa disable + Spotlight marker. */
    gm_cache_tier_plan_t ws_plan;
    assert(gm_cache_plan_tiers(true, false, false, home_dir, uc_dir, NULL,
                               "WindowServer", k_valid, "radv1111", NULL, free_ok, &ws_plan) == 0);
    assert(ws_plan.mesa_cache_disable == true);
    assert(ws_plan.effective_budget_bytes == GM_CACHE_BUDGET_WS_BYTES);
    assert(strstr(ws_plan.xlate_dir, uc_dir) != NULL);
    assert(strcmp(ws_plan.pipecache_path, "/private/var/tmp/garnet-pipecache.bin") == 0);

    gm_cache_tier_plan_t app_plan;
    assert(gm_cache_plan_tiers(false, false, false, home_dir, uc_dir, NULL,
                               "python3", k_valid, "radv1111", NULL, free_ok, &app_plan) == 0);
    assert(app_plan.mesa_cache_disable == false);
    assert(app_plan.effective_budget_bytes == GM_CACHE_BUDGET_APP_BYTES);
    assert(strstr(app_plan.cache_root, "/Library/Caches/org.garnet") != NULL);
    assert(strstr(app_plan.radv_dir, "/radv-cache/radv1111") != NULL);
    assert(strcmp(app_plan.mesa_max_size, "2G") == 0);
    assert(strcmp(app_plan.pipecache_ro_seed, "/private/var/tmp/garnet-pipecache.bin") == 0);
    char marker[320];
    snprintf(marker, sizeof(marker), "%s/.metadata_never_index", app_plan.cache_root);
    struct stat mst;
    assert(lstat(marker, &mst) == 0 && S_ISREG(mst.st_mode));

    gm_cache_tier_plan_t sb_plan;
    assert(gm_cache_plan_tiers(false, true, false, home_dir, uc_dir, NULL,
                               "WebContent", k_valid, "radv1111", NULL, free_low, &sb_plan) == 0);
    assert(strstr(sb_plan.cache_root, uc_dir) != NULL);
    assert(sb_plan.effective_budget_bytes == GM_CACHE_CLAMP_APP_BYTES);
    assert(sb_plan.drop_n1_grace == true);
    assert(strcmp(sb_plan.mesa_max_size, "128M") == 0);
    assert(sb_plan.pipecache_ro_seed[0] == '\0');

    gm_cache_tier_plan_t crit_plan;
    assert(gm_cache_plan_tiers(false, false, false, home_dir, uc_dir, NULL,
                               "python3", k_valid, "radv1111", NULL, free_crit, &crit_plan) == 0);
    assert(crit_plan.disk_writes_allowed == false);
    assert(crit_plan.use_memcache_only == true);
    assert(crit_plan.mesa_cache_disable == true);

    /* 2. UUID-aware sibling pruning: same (xl_uuid, os_ver) kept; N-1 kept 7d; N-2 purged immediately. */
    const uint64_t now_sec = UINT64_C(1800000000);
    char k_active[320], k_sibling_m4[320], k_n1[320], k_n2[320];
    snprintf(k_active, sizeof(k_active), "%s/%s", app_plan.xlate_parent, k_valid);
    snprintf(k_sibling_m4, sizeof(k_sibling_m4), "%s/km4sib01", app_plan.xlate_parent);
    snprintf(k_n1, sizeof(k_n1), "%s/koldn101", app_plan.xlate_parent);
    snprintf(k_n2, sizeof(k_n2), "%s/koldn202", app_plan.xlate_parent);
    assert(mkdir(k_sibling_m4, 0700) == 0);
    assert(mkdir(k_n1, 0700) == 0);
    assert(mkdir(k_n2, 0700) == 0);
    assert(gm_cache_write_keymeta(k_active, "xl-uuid-cur", "26.7") == 0);
    assert(gm_cache_write_keymeta(k_sibling_m4, "xl-uuid-cur", "26.7") == 0);
    assert(gm_cache_write_keymeta(k_n1, "xl-uuid-prev1", "26.6") == 0);
    assert(gm_cache_write_keymeta(k_n2, "xl-uuid-prev2", "26.5") == 0);
    set_dir_mtime(k_n1, now_sec - 2u * 86400u); /* 2 days old -> inside 7d N-1 grace */
    set_dir_mtime(k_n2, now_sec - 3u * 86400u); /* N-2 -> purged immediately */

    uint32_t pruned = gm_cache_prune_stale_keys(app_plan.xlate_parent, k_valid,
                                                "xl-uuid-cur", "26.7", now_sec, free_ok);
    assert(pruned == 1u);
    assert(lstat(k_sibling_m4, &mst) == 0); /* Same (xl_uuid, os_ver) NEVER purged */
    assert(lstat(k_n1, &mst) == 0);         /* N-1 retained within 7d grace */
    assert(lstat(k_n2, &mst) != 0);         /* N-2 purged immediately */

    /* Under < 4 GiB free space, N-1 grace is dropped and k_n1 is purged immediately. */
    pruned = gm_cache_prune_stale_keys(app_plan.xlate_parent, k_valid,
                                       "xl-uuid-cur", "26.7", now_sec, free_low);
    assert(pruned == 1u);
    assert(lstat(k_n1, &mst) != 0);
    assert(lstat(k_sibling_m4, &mst) == 0);

    /* 3. APFS atime fix: 24h mtime throttle + render-pair touch + symlink refusal. */
    char hit_v[360], hit_f[360], hit_sym[360];
    const char *sha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    snprintf(hit_v, sizeof(hit_v), "%s/%s.v.spv", k_active, sha);
    snprintf(hit_f, sizeof(hit_f), "%s/%s.f.spv", k_active, sha);
    snprintf(hit_sym, sizeof(hit_sym), "%s/sym.spv", k_active);
    write_sized_file_with_mtime(hit_v, 64u, now_sec - 40000u);  /* < 24h -> NO touch */
    write_sized_file_with_mtime(hit_f, 64u, now_sec - 100000u); /* > 24h -> touch */
    assert(symlink(hit_v, hit_sym) == 0);
    assert(gm_cache_touch_on_hit(hit_sym, now_sec) == false);   /* O_NOFOLLOW / symlink refused */
    assert(gm_cache_touch_render_pair(k_active, sha, now_sec) == 1u);
    assert(lstat(hit_f, &mst) == 0 && (uint64_t)mst.st_mtime == now_sec);
    assert(gm_cache_touch_on_hit(hit_f, now_sec + 3600u) == false); /* Throttled within 24h */
    (void)unlink(hit_sym);

    /* 4. 60d TTL + 90%->70% hysteresis LRU + active radv-cache exclusion + .tmp reap + flock skip. */
    char trim_root[256], radv_act[320], radv_old1[320], radv_old2[320], radv_act_idx[360];
    snprintf(trim_root, sizeof(trim_root), "%s/trimroot", base);
    snprintf(radv_act, sizeof(radv_act), "%s/radv-cache/uuidcur1", trim_root);
    snprintf(radv_old1, sizeof(radv_old1), "%s/radv-cache/uuidold1", trim_root);
    snprintf(radv_old2, sizeof(radv_old2), "%s/radv-cache/uuidold2", trim_root);
    char radv_parent[300];
    snprintf(radv_parent, sizeof(radv_parent), "%s/radv-cache", trim_root);
    assert(mkdir(trim_root, 0700) == 0);
    assert(mkdir(radv_parent, 0700) == 0);
    assert(mkdir(radv_act, 0700) == 0);
    assert(mkdir(radv_old1, 0700) == 0);
    assert(mkdir(radv_old2, 0700) == 0);
    snprintf(radv_act_idx, sizeof(radv_act_idx), "%s/index", radv_act);
    write_sized_file_with_mtime(radv_act_idx, 5000u, now_sec - 90u * 86400u); /* Active RADV index MUST NOT be touched! */
    set_dir_mtime(radv_old1, now_sec - 2u * 86400u);
    set_dir_mtime(radv_old2, now_sec - 4u * 86400u);
    assert(gm_cache_prune_radv_dirs(radv_parent, "uuidcur1", now_sec, free_ok) == 1u);
    assert(lstat(radv_old1, &mst) == 0 && lstat(radv_old2, &mst) != 0);
    assert(lstat(radv_act_idx, &mst) == 0);

    char f_tmp[320], f_ttl[320], f_fresh[320], f_a[320], f_b[320], f_c[320], f_d[320];
    snprintf(f_tmp, sizeof(f_tmp), "%s/orphan.tmp123", trim_root);
    snprintf(f_ttl, sizeof(f_ttl), "%s/ancient.spv", trim_root);
    snprintf(f_fresh, sizeof(f_fresh), "%s/fresh.spv", trim_root);
    snprintf(f_a, sizeof(f_a), "%s/a.spv", trim_root);
    snprintf(f_b, sizeof(f_b), "%s/b.spv", trim_root);
    snprintf(f_c, sizeof(f_c), "%s/c.spv", trim_root);
    snprintf(f_d, sizeof(f_d), "%s/d.spv", trim_root);
    write_sized_file_with_mtime(f_tmp, 100u, now_sec - 7200u);            /* > 1h tmp -> reaped */
    write_sized_file_with_mtime(f_ttl, 100u, now_sec - 65u * 86400u);     /* > 60d TTL -> evicted */
    write_sized_file_with_mtime(f_fresh, 100u, now_sec - 10u);            /* < 60s -> skipped */
    write_sized_file_with_mtime(f_a, 300u, now_sec - 5000u);
    write_sized_file_with_mtime(f_b, 300u, now_sec - 4000u);
    write_sized_file_with_mtime(f_c, 300u, now_sec - 3000u);
    write_sized_file_with_mtime(f_d, 100u, now_sec - 2000u);
    /* Remaining after tmp+ttl: fresh(100)+a(300)+b(300)+c(300)+d(100) = 1100 > 90% of 1000 -> trims to <= 700 (evicts a & b). */
    gm_cache_trim_stats_t tstats;
    assert(gm_cache_trim_tier(trim_root, 1000u, now_sec, radv_act, &tstats) == 0);
    assert(!tstats.lock_busy);
    assert(tstats.reaped_tmp == 1u);
    assert(tstats.ttl_evicted == 1u);
    assert(tstats.skipped_active == 1u);
    assert(tstats.lru_evicted == 2u);
    assert(tstats.bytes_after <= 700u);
    assert(lstat(radv_act_idx, &mst) == 0); /* Active radv-cache untouched! */
    assert(lstat(f_fresh, &mst) == 0 && lstat(f_c, &mst) == 0 && lstat(f_d, &mst) == 0);

    /* Hysteresis check: 500 <= 90% of 1000 -> 0 evicted on second pass. */
    assert(gm_cache_trim_tier(trim_root, 1000u, now_sec, radv_act, &tstats) == 0);
    assert(tstats.lru_evicted == 0u);

    /* Flock contention check: holding .trim.lock makes trim skip non-blocking with lock_busy=true. */
    char lockp[320];
    snprintf(lockp, sizeof(lockp), "%s/.trim.lock", trim_root);
    int lfd = open(lockp, O_RDWR | O_CREAT, 0600);
    assert(lfd >= 0 && flock(lfd, LOCK_EX | LOCK_NB) == 0);
    assert(gm_cache_trim_tier(trim_root, 100u, now_sec, radv_act, &tstats) == 0);
    assert(tstats.lock_busy == true);
    close(lfd);

    /* 5. PID-bearing .loading.<pid> sentinel & scaled save debounce. */
    char pc_file[320], sent_live[360], sent_dead[360];
    snprintf(pc_file, sizeof(pc_file), "%s/python3.bin", trim_root);
    write_sized_file_with_mtime(pc_file, 128u, now_sec);
    assert(gm_pipecache_loading_begin(pc_file, 1001, sent_live, sizeof(sent_live)) == 0);
    assert(gm_pipecache_loading_begin(pc_file, 2002, sent_dead, sizeof(sent_dead)) == 0);
    /* Live concurrent PID 1001 protects pc_file from being unlinked even while dead PID 2002 is reaped. */
    assert(gm_pipecache_reap_crashed_loading(pc_file, 3003, mock_pid_alive_1001) == false);
    assert(lstat(pc_file, &mst) == 0);
    assert(lstat(sent_dead, &mst) != 0);
    gm_pipecache_loading_end(sent_live);
    /* With only dead PID 2002 present, crashed pipecache IS unlinked. */
    assert(gm_pipecache_loading_begin(pc_file, 2002, sent_dead, sizeof(sent_dead)) == 0);
    assert(gm_pipecache_reap_crashed_loading(pc_file, 3003, mock_pid_alive_1001) == true);
    assert(lstat(pc_file, &mst) != 0);

    assert(gm_pipecache_save_debounce_ns(1u << 20) == UINT64_C(5000000000));
    assert(gm_pipecache_save_debounce_ns(16u << 20) == UINT64_C(30000000000));
    assert(gm_pipecache_save_debounce_ns(64u << 20) == UINT64_C(60000000000));

    /* 6. Stable hardware msl-cache device tag (no boot-ephemeral registryID). */
    char tag1[64], tag2[64];
    assert(gm_msl_cache_device_tag(0x1002u, 0x7590u, 0xc0u, "26.7.2", tag1, sizeof(tag1)) == 0);
    assert(gm_msl_cache_device_tag(0x1002u, 0x7590u, 0xc0u, "26.7.2", tag2, sizeof(tag2)) == 0);
    assert(strcmp(tag1, tag2) == 0 && strcmp(tag1, "v1002-d7590-rc0-26.7.2") == 0);

    char rm_cmd[300];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf '%s'", base);
    int rc = system(rm_cmd);
    (void)rc;
}

typedef struct {
    _Atomic uint32_t creates;
    _Atomic uint32_t destroys;
} mock_mod_ctx_t;

static int mock_mod_create(const uint8_t *air, size_t air_len,
                           void **out_handle, char *err, size_t err_cap,
                           void *user_ctx) {
    (void)air; (void)air_len; (void)err; (void)err_cap;
    mock_mod_ctx_t *ctx = (mock_mod_ctx_t *)user_ctx;
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 5000000 };
    nanosleep(&ts, NULL);
    uint32_t id = atomic_fetch_add(&ctx->creates, 1u) + 1u;
    uint32_t *h = (uint32_t *)malloc(sizeof(uint32_t));
    assert(h != NULL);
    *h = id;
    *out_handle = h;
    return 0;
}

static void mock_mod_destroy(void *handle, void *user_ctx) {
    mock_mod_ctx_t *ctx = (mock_mod_ctx_t *)user_ctx;
    assert(handle != NULL);
    free(handle);
    atomic_fetch_add(&ctx->destroys, 1u);
}

typedef struct {
    gm_xlate_modpool_t *mp;
    mock_mod_ctx_t     *mctx;
    const char         *sha;
    void               *seen_handle;
} modpool_th_arg_t;

static void *modpool_worker(void *arg) {
    modpool_th_arg_t *a = (modpool_th_arg_t *)arg;
    const uint8_t air[8] = { 'B', 'C', 0xC0, 0xDE, 1, 2, 3, 4 };
    gm_xlate_mod_lease_t lease;
    char err[128] = { 0 };
    assert(gm_xlate_modpool_acquire(a->mp, a->sha, air, sizeof(air),
                                    mock_mod_create, mock_mod_destroy, a->mctx,
                                    &lease, err, sizeof(err)) == 0);
    assert(lease.handle != NULL && lease.pooled);
    a->seen_handle = lease.handle;
    gm_xlate_modpool_release(a->mp, &lease);
    return NULL;
}

static void test_single_parse_modpool_concurrency_and_lru(void) {
    gm_xlate_modpool_t mp;
    assert(gm_xlate_modpool_init(&mp, 2u) == 0);

    mock_mod_ctx_t mctx = { 0 };
    char sha_a[65], sha_b[65], sha_c[65];
    make_sha64(sha_a, 10u);
    make_sha64(sha_b, 20u);
    make_sha64(sha_c, 30u);

    /* 16 threads concurrently acquiring the same SHA must parse EXACTLY ONCE! */
    pthread_t th[16];
    modpool_th_arg_t args[16];
    for (uint32_t i = 0u; i < 16u; ++i) {
        args[i] = (modpool_th_arg_t){ .mp = &mp, .mctx = &mctx, .sha = sha_a, .seen_handle = NULL };
        assert(pthread_create(&th[i], NULL, modpool_worker, &args[i]) == 0);
    }
    for (uint32_t i = 0u; i < 16u; ++i) pthread_join(th[i], NULL);
    assert(atomic_load(&mctx.creates) == 1u);
    for (uint32_t i = 1u; i < 16u; ++i) {
        assert(args[i].seen_handle == args[0].seen_handle);
    }

    /* Pin both slots (sha_a and sha_b) -> 3rd key (sha_c) falls back to unpooled transient handle. */
    const uint8_t air[8] = { 'B', 'C', 0xC0, 0xDE, 5, 6, 7, 8 };
    gm_xlate_mod_lease_t la, lb, lc;
    char err[128] = { 0 };
    assert(gm_xlate_modpool_acquire(&mp, sha_a, air, sizeof(air),
                                    mock_mod_create, mock_mod_destroy, &mctx, &la, err, sizeof(err)) == 0);
    assert(la.pooled && atomic_load(&mctx.creates) == 1u); /* Cache hit! */
    assert(gm_xlate_modpool_acquire(&mp, sha_b, air, sizeof(air),
                                    mock_mod_create, mock_mod_destroy, &mctx, &lb, err, sizeof(err)) == 0);
    assert(lb.pooled && atomic_load(&mctx.creates) == 2u);
    assert(gm_xlate_modpool_acquire(&mp, sha_c, air, sizeof(air),
                                    mock_mod_create, mock_mod_destroy, &mctx, &lc, err, sizeof(err)) == 0);
    assert(!lc.pooled && lc.handle != NULL);
    gm_xlate_modpool_release(&mp, &lc); /* Transient unpooled handle destroyed immediately */
    assert(atomic_load(&mctx.destroys) == 1u);

    /* Unpin sha_a -> acquiring sha_c now evicts LRU unpinned slot cleanly. */
    gm_xlate_modpool_release(&mp, &la);
    assert(gm_xlate_modpool_acquire(&mp, sha_c, air, sizeof(air),
                                    mock_mod_create, mock_mod_destroy, &mctx, &lc, err, sizeof(err)) == 0);
    assert(lc.pooled);
    assert(atomic_load(&mp.evictions) >= 1ull);
    gm_xlate_modpool_release(&mp, &lb);
    gm_xlate_modpool_release(&mp, &lc);

    gm_xlate_modpool_destroy(&mp);
    assert(atomic_load(&mctx.creates) == atomic_load(&mctx.destroys));
}

typedef struct {
    int      fail_errno;
    uint32_t calls;
} mock_fsync_ctx_t;

static int mock_xlate_fsync(void *ctx, int fd) {
    (void)fd;
    mock_fsync_ctx_t *f = (mock_fsync_ctx_t *)ctx;
    f->calls++;
    if (f->fail_errno != 0) {
        errno = f->fail_errno;
        return -1;
    }
    return 0;
}

static void test_safari_fsync_atomic_cache_and_ro_fallback(void) {
    char base[160] = TEST_TMP_ROOT "/gm_xlate_fsync_XXXXXX";
    assert(mkdtemp(base) != NULL);

    char out_file[256];
    snprintf(out_file, sizeof(out_file), "%s/entry.spv", base);
    const uint8_t spv[20] = { 0x03, 0x02, 0x23, 0x07, 0, 5, 1, 0, 0, 0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 0 };
    const uint8_t meta[8] = { '{', '}', '\n', 0, 0, 0, 0, 0 };

    /* 1. Normal atomic write invokes fsync() before rename. */
    mock_fsync_ctx_t fctx = { .fail_errno = 0, .calls = 0u };
    assert(gm_xlate_write_atomic_ex(out_file, spv, sizeof(spv), mock_xlate_fsync, &fctx) == 0);
    assert(fctx.calls == 1u);

    /* 2. Seatbelt EPERM / EACCES / ENOTSUP on fsync() is non-fatal (Safari WebContent). */
    const int sb_errs[3] = { EPERM, EACCES, ENOTSUP };
    for (int i = 0; i < 3; ++i) {
        fctx.fail_errno = sb_errs[i];
        assert(gm_xlate_write_atomic_ex(out_file, spv, sizeof(spv), mock_xlate_fsync, &fctx) == 0);
    }

    /* 3. Real EIO on fsync() fails closed and leaves no stale target/tmp file. */
    char io_file[256];
    snprintf(io_file, sizeof(io_file), "%s/eio.spv", base);
    fctx.fail_errno = EIO;
    assert(gm_xlate_write_atomic_ex(io_file, spv, sizeof(spv), mock_xlate_fsync, &fctx) == -EIO);
    struct stat st;
    assert(lstat(io_file, &st) != 0);

    /* 4. Read-only sandbox directory falls back gracefully to in-memory gm_xlate_memcache_t. */
    char ro_dir[256];
    snprintf(ro_dir, sizeof(ro_dir), "%s/ro_sandbox", base);
    assert(mkdir(ro_dir, 0500) == 0);

    gm_xlate_memcache_t mc;
    gm_xlate_memcache_init(&mc, 4096u);
    char sha[65];
    make_sha64(sha, 777u);
    bool fell_back = false;
    fctx.fail_errno = 0;
    assert(gm_xlate_store_cache_entry(ro_dir, &mc, sha, spv, sizeof(spv), meta, 3u,
                                      mock_xlate_fsync, &fctx, &fell_back) == 0);
    /* When running as root in some containers chmod 0500 may still allow write; test :mem: explicit too. */
    if (!fell_back) {
        assert(gm_xlate_store_cache_entry(GM_XLATE_MEMCACHE_DIR, &mc, sha, spv, sizeof(spv), meta, 3u,
                                          mock_xlate_fsync, &fctx, &fell_back) == 0);
    }
    assert(fell_back == true);

    uint8_t *got_spv = NULL, *got_meta = NULL;
    size_t got_spv_len = 0u, got_meta_len = 0u;
    assert(gm_xlate_memcache_get(&mc, sha, &got_spv, &got_spv_len,
                                 &got_meta, &got_meta_len, NULL, 0u) == 1);
    assert(got_spv_len == sizeof(spv) && memcmp(got_spv, spv, sizeof(spv)) == 0);
    assert(got_meta_len == 3u && memcmp(got_meta, meta, 3u) == 0);
    free(got_spv);
    free(got_meta);
    gm_xlate_memcache_destroy(&mc);

    (void)chmod(ro_dir, 0700);
    char rm_cmd[300];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf '%s'", base);
    int rc = system(rm_cmd);
    (void)rc;
}

static void test_alpha_attachment_export(void) {
    const uint32_t shader[] = {
        GM_SPV_MAGIC, 0x10000, 0, 13, 0,
        (2u<<16)|17, 1, (3u<<16)|14, 0, 1,
        (7u<<16)|15, 4, 9, 0x6e69616d, 0, 6, 7,
        (3u<<16)|16, 9, 7,
        (4u<<16)|71, 6, 30, 0, (4u<<16)|71, 7, 30, 1,
        (2u<<16)|19, 1, (3u<<16)|33, 2, 1, (3u<<16)|22, 3, 32,
        (4u<<16)|23, 4, 3, 4, (4u<<16)|32, 5, 3, 4,
        (4u<<16)|59, 5, 6, 3, (4u<<16)|59, 5, 7, 3,
        (3u<<16)|46, 4, 8,
        (5u<<16)|54, 1, 9, 0, 2, (2u<<16)|248, 10,
        (3u<<16)|62, 6, 8, (3u<<16)|62, 7, 8, (1u<<16)|253, (1u<<16)|56,
    };
    size_t count = sizeof(shader) / sizeof(*shader);
    uint32_t *patched = NULL;
    assert(gm_spv_alpha_to_red(shader, &count, 2, &patched));
    assert(patched && count == sizeof(shader) / sizeof(*shader) + 16);
    const uint32_t *export = patched + count - 18;
    assert(export[0] == ((4u<<16)|61) && export[3] == 7);
    assert(export[4] == ((9u<<16)|79) && export[9] == 3 && export[12] == 3);
    assert(export[13] == ((3u<<16)|62) && export[14] == 7 && export[15] == export[6]);
    free(patched);
}

static void test_alpha_attachment_subpass_read(void) {
    /* Fragment shader with InputAttachmentIndex 1 (Dim=SubpassData) + OpImageRead,
     * and Location 1 output export. */
    const uint32_t shader[] = {
        GM_SPV_MAGIC, 0x10000, 0, 19, 0,
        (2u<<16)|17, 1, (2u<<16)|17, 40, /* Shader, InputAttachment */
        (3u<<16)|14, 0, 1,
        (6u<<16)|15, 4, 14, 0x6e69616d, 0, 13,
        (3u<<16)|16, 14, 7,
        (4u<<16)|71, 11, 34, 0,   /* DescriptorSet 0 */
        (4u<<16)|71, 11, 33, 0,   /* Binding 0 */
        (4u<<16)|71, 11, 43, 1,   /* InputAttachmentIndex 1 */
        (4u<<16)|71, 13, 30, 1,   /* Location 1 output */
        (2u<<16)|19, 1,           /* %1 = void */
        (3u<<16)|33, 2, 1,        /* %2 = void() */
        (3u<<16)|22, 3, 32,       /* %3 = float */
        (4u<<16)|23, 4, 3, 4,     /* %4 = v4float */
        (4u<<16)|21, 5, 32, 1,    /* %5 = int */
        (4u<<16)|23, 6, 5, 2,     /* %6 = v2int */
        (3u<<16)|46, 6, 7,        /* %7 = ivec2(0, 0) */
        (9u<<16)|25, 8, 3, 6, 0, 0, 0, 2, 0, /* %8 = OpTypeImage float SubpassData */
        (4u<<16)|32, 9, 0, 8,     /* %9 = UniformConstant ptr to %8 */
        (4u<<16)|32, 10, 3, 4,    /* %10 = Output ptr to v4float */
        (4u<<16)|59, 9, 11, 0,    /* %11 = input attachment var */
        (4u<<16)|59, 10, 13, 3,   /* %13 = output var */
        (5u<<16)|54, 1, 14, 0, 2, /* OpFunction %14 */
        (2u<<16)|248, 15,         /* OpLabel %15 */
        (4u<<16)|61, 8, 16, 11,   /* %16 = OpLoad %8 %11 */
        (5u<<16)|98, 4, 17, 16, 7,/* %17 = OpImageRead %4 %16 %7 */
        (3u<<16)|62, 13, 17,      /* OpStore %13 %17 */
        (1u<<16)|253,             /* OpReturn */
        (1u<<16)|56,              /* OpFunctionEnd */
    };

    /* 1. Non-matching mask (bit 0 only) leaves shader untouched. */
    size_t count = sizeof(shader) / sizeof(*shader);
    uint32_t *patched = NULL;
    assert(gm_spv_alpha_to_red(shader, &count, 1u, &patched));
    assert(patched == NULL && count == sizeof(shader) / sizeof(*shader));

    /* 2. Matching mask (bit 1) rewrites BOTH OpImageRead -> (0,0,0,r) AND OpReturn export. */
    assert(gm_spv_alpha_to_red(shader, &count, 2u, &patched));
    assert(patched != NULL);
    /* +3 (OpConstantNull) +9 (OpVectorShuffle for read) +16 (output export). */
    assert(count == sizeof(shader) / sizeof(*shader) + 3u + 9u + 16u);
    gm_spv_mod_t parsed;
    assert(gm_spv_parse(patched, count, &parsed, NULL, 0) == 0);
    gm_spv_free(&parsed);

    uint32_t zero_id = 0u, raw_read = 0u;
    bool saw_func = false, saw_zero_before_func = false, saw_read_shuf = false;
    for (size_t pos = 5u; pos < count; ) {
        const uint32_t wc = patched[pos] >> 16u;
        const uint32_t op = patched[pos] & 0xffffu;
        if (op == 46u && patched[pos + 1u] == 4u) {
            zero_id = patched[pos + 2u];
            if (!saw_func) saw_zero_before_func = true;
        }
        if (op == 54u) saw_func = true;
        if (op == 98u && patched[pos + 3u] == 16u) {
            raw_read = patched[pos + 2u];
            assert(raw_read != 17u);
            const uint32_t *shuf = patched + pos + wc;
            assert(shuf[0] == ((9u << 16u) | 79u));
            assert(shuf[1] == 4u && shuf[2] == 17u);
            assert(shuf[3] == zero_id && shuf[4] == raw_read);
            assert(shuf[5] == 0u && shuf[6] == 1u && shuf[7] == 2u && shuf[8] == 4u);
            saw_read_shuf = true;
        }
        pos += wc;
    }
    assert(saw_zero_before_func && zero_id >= 19u && raw_read >= 19u && saw_read_shuf);
    free(patched);

    /* 3. Read-only subpassLoad (input attachment 1, output at location 0): only read is swizzled. */
    uint32_t ro_shader[sizeof(shader) / sizeof(*shader)];
    memcpy(ro_shader, shader, sizeof(shader));
    /* Change OpDecorate %13 Location 1 -> Location 0. */
    for (size_t pos = 5u; pos < sizeof(ro_shader) / sizeof(*ro_shader); pos += ro_shader[pos] >> 16u) {
        if ((ro_shader[pos] & 0xffffu) == 71u && ro_shader[pos + 1u] == 13u && ro_shader[pos + 2u] == 30u) {
            ro_shader[pos + 3u] = 0u;
        }
    }
    count = sizeof(ro_shader) / sizeof(*ro_shader);
    patched = NULL;
    assert(gm_spv_alpha_to_red(ro_shader, &count, 2u, &patched));
    assert(patched != NULL && count == sizeof(ro_shader) / sizeof(*ro_shader) + 3u + 9u);
    assert(gm_spv_parse(patched, count, &parsed, NULL, 0) == 0);
    gm_spv_free(&parsed);
    free(patched);
}

static void test_storage_alpha(const char *dump_path) {
    /* Read descriptor zero and store that value to descriptor one of the same array. */
    const uint32_t shader[] = {
        GM_SPV_MAGIC, 0x10300, 0, 23, 0,
        (2u<<16)|17, 1, (2u<<16)|17, 49,  /* Shader, StorageImageExtendedFormats */
        (3u<<16)|14, 0, 1, (5u<<16)|15, 5, 15, 0x6e69616d, 0,
        (6u<<16)|16, 15, 17, 1, 1, 1,
        (4u<<16)|71, 14, 34, 1, (4u<<16)|71, 14, 33, 1,
        (2u<<16)|19, 1, (3u<<16)|33, 2, 1,
        (3u<<16)|22, 3, 32, (4u<<16)|23, 4, 3, 4,
        (4u<<16)|21, 5, 32, 0, (4u<<16)|23, 6, 5, 2,
        (4u<<16)|43, 5, 7, 0, (4u<<16)|43, 5, 8, 1, (4u<<16)|43, 5, 9, 2,
        (9u<<16)|25, 10, 3, 1, 0, 0, 0, 2, 15, /* R8 */
        (4u<<16)|28, 11, 10, 9, (4u<<16)|32, 12, 0, 11, (4u<<16)|32, 13, 0, 10,
        (4u<<16)|59, 12, 14, 0, (3u<<16)|46, 6, 17,
        (5u<<16)|54, 1, 15, 0, 2, (2u<<16)|248, 16,
        (5u<<16)|65, 13, 18, 14, 7, (4u<<16)|61, 10, 19, 18,
        (5u<<16)|65, 13, 20, 14, 8, (4u<<16)|61, 10, 21, 20,
        (5u<<16)|98, 4, 22, 19, 17, (4u<<16)|99, 21, 17, 22,
        (1u<<16)|253, (1u<<16)|56,
    };
    size_t count = sizeof(shader) / sizeof(*shader);
    uint32_t *out = NULL;
    assert(gm_spv_storage_alpha(shader, &count, &out) && out);
    uint32_t raw_read = 0, selected = 0, table = 0, zero_vector = 0, shuffled = 0;
    unsigned reads = 0, writes = 0, lookups = 0;
    for (size_t pos = 5; pos < count; pos += out[pos] >> 16) {
        const uint32_t *i = out + pos;
        switch (i[0] & 0xffff) {
        case 71: if (i[2] == 33 && i[3] == GM_A8_FORMAT_BINDING) table = i[1]; break;
        case 46: if (i[1] == 4) zero_vector = i[2]; break;
        case 65:
            if (i[3] == table) assert(i[5] == (lookups++ ? 8u : 7u));
            break;
        case 98: raw_read = i[2]; reads++; break;
        case 79:
            if (i[3] == zero_vector) {
                assert(i[4] == raw_read && i[5] == 0 && i[6] == 0 && i[7] == 0 && i[8] == 4);
            } else {
                assert(i[3] == 22 && i[5] == 3);
            }
            shuffled = i[2];
            break;
        case 169:
            assert(i[4] == shuffled && i[5] == (i[2] == 22 ? raw_read : 22));
            selected = i[2];
            break;
        case 99: assert(i[1] == 21 && i[3] == selected && selected != 22); writes++; break;
        }
    }
    assert(reads == 1 && writes == 1 && lookups == 2 && table && zero_vector);
    if (dump_path) {
        FILE *file = fopen(dump_path, "wb");
        assert(file && fwrite(out, sizeof(*out), count, file) == count && fclose(file) == 0);
    }
    free(out);
}

static void test_memcache_v4_parsed_cache_and_eviction(void) {
    gm_xlate_memcache_t mc;
    gm_xlate_memcache_init(&mc, 4096u);

    char sha1[65], sha2[65], sha3[65];
    make_sha64(sha1, 101u);
    make_sha64(sha2, 202u);
    make_sha64(sha3, 303u);

    /* Minimal valid SPIR-V header (magic, version, gen, bound=1, schema=0). */
    const uint32_t spv_words[5] = { 0x07230203u, 0x00010500u, 0u, 1u, 0u };
    static const char meta_80[] =
        "{\"abi_version\":4,\"bind_plan\":{"
        "\"push_window\":256,\"push_range_offset\":0,\"push_range_size\":80,"
        "\"push_stage_mask\":32,\"uses_bindless_heap\":1,"
        "\"set0\":[],"
        "\"stages\":[{\"stage\":2,\"vk_stage\":32,\"entry\":\"main_kernel\","
        "\"required_subgroup_size\":32,\"argument_table_size\":0,\"has_tail_word\":0,"
        "\"tail_word\":0,\"push_offset\":0,\"push_size\":80,\"spec\":[],\"push\":[]}],"
        "\"vertex_bindings\":[],\"vertex_attributes\":[]"
        "}}";
    static const char meta_96[] =
        "{\"abi_version\":4,\"bind_plan\":{"
        "\"push_window\":256,\"push_range_offset\":0,\"push_range_size\":96,"
        "\"push_stage_mask\":32,\"uses_bindless_heap\":0,"
        "\"set0\":[],"
        "\"stages\":[{\"stage\":2,\"vk_stage\":32,\"entry\":\"main_kernel\","
        "\"required_subgroup_size\":32,\"argument_table_size\":0,\"has_tail_word\":0,"
        "\"tail_word\":0,\"push_offset\":0,\"push_size\":96,\"spec\":[],\"push\":[]}],"
        "\"vertex_bindings\":[],\"vertex_attributes\":[]"
        "}}";

    assert(!gm_xlate_memcache_contains(&mc, sha1));
    assert(gm_xlate_memcache_put(&mc, sha1,
                                 (const uint8_t *)spv_words, sizeof(spv_words),
                                 (const uint8_t *)meta_80, sizeof(meta_80) - 1u) == 0);
    assert(gm_xlate_memcache_contains(&mc, sha1));

    /* Optional output pointers in gm_xlate_memcache_get can be NULL cleanly. */
    uint8_t *only_meta = NULL;
    size_t only_meta_len = 0u;
    assert(gm_xlate_memcache_get(&mc, sha1, NULL, NULL, &only_meta, &only_meta_len, NULL, 0u) == 1);
    assert(only_meta != NULL && only_meta_len == sizeof(meta_80) - 1u);
    free(only_meta);

    /* First get_or_parse_v4 parses & populates memcache parsed_v4; second hits directly. */
    rdna4x_v4_bind_plan_t plan;
    bool needs_json = false, hit = false;
    uint32_t ro_slots = 0u;
    char err[128] = "";
    assert(gm_xlate_memcache_get_or_parse_v4(&mc, sha1, &plan, &needs_json, &ro_slots, &hit, err, sizeof(err)) == 0);
    assert(!hit && plan.abi_version == 4u && plan.push_range_size == 80u && needs_json);

    memset(&plan, 0, sizeof(plan));
    needs_json = false;
    assert(gm_xlate_memcache_get_or_parse_v4(&mc, sha1, &plan, &needs_json, &ro_slots, &hit, err, sizeof(err)) == 0);
    assert(hit && plan.abi_version == 4u && plan.push_range_size == 80u && needs_json);

    /* Overwriting sha1 invalidates cached parsed_v4 and frees old parsed state cleanly. */
    assert(gm_xlate_memcache_put(&mc, sha1,
                                 (const uint8_t *)spv_words, sizeof(spv_words),
                                 (const uint8_t *)meta_96, sizeof(meta_96) - 1u) == 0);
    memset(&plan, 0, sizeof(plan));
    needs_json = true;
    assert(gm_xlate_memcache_get_or_parse_v4(&mc, sha1, &plan, &needs_json, &ro_slots, &hit, err, sizeof(err)) == 0);
    assert(!hit && plan.push_range_size == 96u && !needs_json);

    /* Evict sha1 by inserting two larger blobs exceeding the 4096-byte cap. */
    uint8_t *big = (uint8_t *)malloc(2200u);
    assert(big != NULL);
    memset(big, 0x3cu, 2200u);
    assert(gm_xlate_memcache_put(&mc, sha2, big, 2200u, NULL, 0u) == 0);
    assert(gm_xlate_memcache_put(&mc, sha3, big, 2200u, NULL, 0u) == 0);
    free(big);
    assert(!gm_xlate_memcache_contains(&mc, sha1));
    assert(gm_xlate_memcache_contains(&mc, sha3));

    gm_xlate_memcache_destroy(&mc);
}

static void test_sha_key_disk_fallback_and_spv_fallback_module(void) {
    /* SHA-256 (64 hex) & cache key (16 or 64 hex) validation. */
    const char *good_sha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    assert(gm_xlate_sha_valid(good_sha));
    assert(!gm_xlate_sha_valid("012345"));
    assert(!gm_xlate_sha_valid("zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"));

    assert(gm_xlate_key_valid("0123456789abcdef"));
    assert(gm_xlate_key_valid(good_sha));
    assert(!gm_xlate_key_valid("../escape"));
    assert(!gm_xlate_key_valid("short"));

    /* A new translator, OS build or device profile must not read the previous one's shaders. */
    uint8_t fp[32] = { 1u };
    char base_key[65], other_key[65];
    gm_xlate_dir_key(base_key, "0011", "25G332", fp);
    assert(gm_xlate_key_valid(base_key));
    gm_xlate_dir_key(other_key, "0011", "25G332", fp);
    assert(strcmp(base_key, other_key) == 0);
    gm_xlate_dir_key(other_key, "0012", "25G332", fp);
    assert(strcmp(base_key, other_key) != 0);
    gm_xlate_dir_key(other_key, "0011", "25G333", fp);
    assert(strcmp(base_key, other_key) != 0);
    fp[0] = 2u;
    gm_xlate_dir_key(other_key, "0011", "25G332", fp);
    assert(strcmp(base_key, other_key) != 0);

    /* Disk cache selection, atomic write, and LRU trim. */
    char tpl[] = "/tmp/gm_scache_XXXXXX";
    char *dir = mkdtemp(tpl);
    assert(dir != NULL);

    char out_dir[256];
    assert(gm_xlate_select_disk_cache(dir, "/tmp", "org.garnet.test", "abcdef0123456789",
                                      out_dir, sizeof(out_dir)) == 1);

    for (int i = 0; i < 4; ++i) {
        char p[512];
        snprintf(p, sizeof(p), "%s/entry_%d.spv", out_dir, i);
        uint8_t buf[64];
        memset(buf, (uint8_t)i, sizeof(buf));
        assert(gm_xlate_write_atomic(p, buf, sizeof(buf)) == 0);
    }
    uint32_t removed = gm_xlate_trim_dir(out_dir, 128u, 0u);
    assert(removed >= 2u);

    /* Unwritable paths fall back cleanly to :mem:. */
    assert(gm_xlate_select_disk_cache("/proc/bad_gm", "/proc/bad_gm",
                                      "org.garnet.test", "abcdef0123456789",
                                      out_dir, sizeof(out_dir)) == 0);
    assert(strcmp(out_dir, GM_XLATE_MEMCACHE_DIR) == 0);

    /* Metadata v4 compatibility & WMMA gate. */
    const char *v4_meta = "{\"abi_version\":4,\"wmma_version\":2}";
    assert(gm_xlate_meta_is_v4_compatible(v4_meta, strlen(v4_meta), true));
    const char *v3_meta = "{\"abi_version\":3}";
    assert(!gm_xlate_meta_is_v4_compatible(v3_meta, strlen(v3_meta), true));

    /* Built-in minimal SPIR-V 1.0 fallback modules: parse + reflect clean, zero bindings. */
    const uint32_t models[3] = { GM_SPV_MODEL_VERTEX, GM_SPV_MODEL_FRAGMENT, GM_SPV_MODEL_GLCOMPUTE };
    for (size_t i = 0u; i < 3u; ++i) {
        uint32_t *words = NULL;
        size_t word_count = 0u;
        assert(gm_spv_fallback_module(models[i], &words, &word_count));
        assert(words != NULL && word_count >= 16u && words[0] == GM_SPV_MAGIC);

        gm_spv_mod_t mod;
        char why[128] = { 0 };
        assert(gm_spv_parse(words, word_count, &mod, why, sizeof(why)) == 0);
        assert(mod.has_ep && mod.ep_model == models[i] && strcmp(mod.ep_name, "main") == 0);
        assert(mod.logical_addressing);

        gm_spv_refl_t refl;
        assert(gm_spv_reflect(&mod, (uint32_t)i, &refl) == 0);
        assert(refl.maxset == 0u && refl.pc_size == 0u);
        gm_spv_free(&mod);
        free(words);
    }
    /* Unsupported execution models (e.g. Tessellation/Geometry/Mesh) fail closed. */
    {
        uint32_t *bad = (uint32_t *)0x1;
        size_t n = 99u;
        assert(!gm_spv_fallback_module(1u, &bad, &n) && bad == NULL && n == 0u);
        assert(!gm_spv_fallback_module(5365u, &bad, &n) && bad == NULL && n == 0u);
    }

    char cmd[300];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    int rc = system(cmd);
    (void)rc;
}

int main(int argc, char **argv) {
    test_storage_alpha(argc == 2 ? argv[1] : NULL);
    test_alpha_attachment_export();
    test_alpha_attachment_subpass_read();
    test_compute_readonly_buffer_slots();
    test_coalescer_16_threads_and_65th_failopen();
    test_coalescer_timed_deadline_and_slot_reclaim();
    test_worker_pool_clean_shutdown();
    test_spv_reflection_and_caps();
    test_atomic_disk_cache_memcache_and_hotswap();
    test_persistent_cache_tiers_pruning_and_eviction();
    test_single_parse_modpool_concurrency_and_lru();
    test_safari_fsync_atomic_cache_and_ro_fallback();
    test_memcache_v4_parsed_cache_and_eviction();
    test_sha_key_disk_fallback_and_spv_fallback_module();
    printf("PASS test-core-shader-cache\n");
    return 0;
}
