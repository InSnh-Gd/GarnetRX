/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test-core-dispatch-split.c - partitioning of direct dispatches above
 * maxComputeWorkGroupCount: exact single coverage, in-limit pieces, zero-based first
 * piece, DispatchRegion packing per piece, and bounded piece counts.
 */
#include "core/gm_dispatch_split.h"
#include "garnet_m2vrt_bind.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t k_radv_limit[3] = { 4294967295u, 65535u, 65535u };

static void test_env_only_zero_disables(void) {
    assert(gm_dispatch_split_env_enabled(NULL));
    assert(gm_dispatch_split_env_enabled(""));
    assert(!gm_dispatch_split_env_enabled("0"));
    assert(gm_dispatch_split_env_enabled("1"));
    assert(gm_indirect_fold_env_enabled(NULL) && gm_indirect_fold_env_enabled("1"));
    assert(!gm_indirect_fold_env_enabled("0"));
}

static void test_in_limit_grids_stay_one_dispatch(void) {
    const uint32_t grids[][3] = {
        { 1u, 1u, 1u }, { 4294967295u, 1u, 1u }, { 7u, 65535u, 65535u },
    };
    for (size_t i = 0u; i < sizeof(grids) / sizeof(grids[0]); ++i) {
        assert(!gm_dispatch_needs_split(grids[i], k_radv_limit));
        assert(gm_dispatch_piece_count(grids[i], k_radv_limit) == 1u);
        gm_dispatch_piece_t p;
        assert(gm_dispatch_piece_at(grids[i], k_radv_limit, 0u, &p));
        assert(p.base[0] == 0u && p.base[1] == 0u && p.base[2] == 0u);
        assert(memcmp(p.count, grids[i], sizeof(p.count)) == 0);
    }
}

static void test_ggml_copy_grid(void) {
    /* The Y extent reported against RDNA4.kext (#128): 524,281 threadgroups. */
    const uint32_t g[3] = { 1u, 524281u, 1u };
    assert(gm_dispatch_needs_split(g, k_radv_limit));
    assert(gm_dispatch_piece_count(g, k_radv_limit) == 9u);
    uint64_t next = 0ull;
    for (uint32_t i = 0u; i < 9u; ++i) {
        gm_dispatch_piece_t p;
        assert(gm_dispatch_piece_at(g, k_radv_limit, i, &p));
        assert(p.base[1] == next && p.count[1] <= 65535u && p.count[1] > 0u);
        next += p.count[1];
    }
    assert(next == g[1]);
}

/* Every threadgroup of a small grid under small limits runs exactly once. */
static void test_exact_cover(void) {
    const uint32_t limit[3] = { 5u, 3u, 4u };
    for (uint32_t x = 1u; x <= 11u; ++x)
    for (uint32_t y = 1u; y <= 10u; ++y)
    for (uint32_t z = 1u; z <= 9u; ++z) {
        const uint32_t g[3] = { x, y, z };
        uint8_t hit[11u * 10u * 9u] = { 0 };
        const uint32_t n = gm_dispatch_piece_count(g, limit);
        assert(n > 0u);
        assert(gm_dispatch_needs_split(g, limit) == (n > 1u));
        for (uint32_t i = 0u; i < n; ++i) {
            gm_dispatch_piece_t p;
            assert(gm_dispatch_piece_at(g, limit, i, &p));
            for (uint32_t d = 0u; d < 3u; ++d) {
                assert(p.count[d] >= 1u && p.count[d] <= limit[d]);
                assert(p.base[d] + p.count[d] <= g[d]);
            }
            for (uint32_t c = 0u; c < p.count[2]; ++c)
            for (uint32_t b = 0u; b < p.count[1]; ++b)
            for (uint32_t a = 0u; a < p.count[0]; ++a)
                ++hit[((p.base[2] + c) * y + p.base[1] + b) * x + p.base[0] + a];
        }
        for (uint32_t i = 0u; i < x * y * z; ++i) assert(hit[i] == 1u);
        gm_dispatch_piece_t past;
        assert(!gm_dispatch_piece_at(g, limit, n, &past));
    }
}

static void test_bounds(void) {
    const uint32_t empty[3] = { 4u, 0u, 1u };
    assert(gm_dispatch_piece_count(empty, k_radv_limit) == 0u);
    const uint32_t huge[3] = { 1u, 4294967295u, 4294967295u };
    assert(gm_dispatch_needs_split(huge, k_radv_limit));
    assert(gm_dispatch_piece_count(huge, k_radv_limit) == 0u);
    /* An unreported (zero) limit never splits and never divides by zero. */
    const uint32_t unreported[3] = { 0u, 0u, 0u };
    const uint32_t g[3] = { 9u, 100000u, 2u };
    assert(!gm_dispatch_needs_split(g, unreported));
    assert(gm_dispatch_piece_count(g, unreported) == 1u);
}

static void test_region_packing_carries_base_and_whole_grid(void) {
    const uint32_t g[3] = { 1u, 70000u, 1u };
    const uint32_t local[3] = { 4u, 2u, 1u };
    const uint32_t threads[3] = { 4u, 140000u, 1u };
    gm_dispatch_piece_t p;
    assert(gm_dispatch_piece_at(g, k_radv_limit, 1u, &p));
    uint8_t region[32];
    assert(rdna4x_v4_pack_dispatch_region(region, p.base, local, threads, 0u) == 0);
    uint32_t w[8];
    memcpy(w, region, sizeof(w));
    assert(w[0] == 0u && w[1] == 65535u && w[2] == 0u);
    assert(w[3] == (3u | (1u << 10)));
    assert(w[4] == 4u && w[5] == 140000u && w[6] == 1u && w[7] == 0u);
    assert(p.count[1] == 70000u - 65535u);
}

/* The encoder must gate on the switch, send the PM4 route to RADV, and re-push each base. */
static void test_encoder_wiring(void) {
    FILE *f = fopen("../garnet_compute_blit_encoder.m", "rb");
    if (!f) f = fopen("src/garnet-metal/garnet_compute_blit_encoder.m", "rb");
    assert(f);
    assert(fseek(f, 0, SEEK_END) == 0);
    const long n = ftell(f);
    assert(n > 0 && fseek(f, 0, SEEK_SET) == 0);
    char *src = calloc(1u, (size_t)n + 1u);
    assert(src && fread(src, 1u, (size_t)n, f) == (size_t)n);
    fclose(f);
    assert(strstr(src, "gm_dispatch_split_env_enabled(garnet_getenv(\"GARNET_DISPATCH_SPLIT\"))"));
    assert(strstr(src, "gm_dispatch_needs_split(pm4Groups, RDNA4R.lim.maxComputeWorkGroupCount)"));
    assert(strstr(src, "rdna4x_v4_pack_dispatch_region(pin.dispatch_region, piece.base, nominal, threads, flags)"));
    free(src);
}

int main(void) {
    test_env_only_zero_disables();
    test_in_limit_grids_stay_one_dispatch();
    test_ggml_copy_grid();
    test_exact_cover();
    test_bounds();
    test_region_packing_carries_base_and_whole_grid();
    test_encoder_wiring();
    printf("test-core-dispatch-split: ALL PASS\n");
    return 0;
}
