/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_mrt_selfread.cpp - Host ASan+UBSan unit tests for FBF-aware
 * pooled MRT self-read snapshots (B.6 / Native Upgrade #6).
 */
#include "native/gm_native_mrt_selfread_pure.h"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

using namespace gm::native;

namespace {

int g_failures = 0;

void expect(bool cond, const char *name) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", name);
        ++g_failures;
    }
}

/* 1. SwiftUI mesh-gradient 2-target stencil Zero scenario (own-targets-probe):
 * color(0) + color(1) both cleared; Draw 0 writes color(1); Draw 1 samples
 * color(1) via texture2d while writing color(0) + clearing color(1) under
 * stencil Zero. Must split into [GFX: clear + Draw 0] -> [Copy color(1)] ->
 * [GFX: Draw 1 executed ONCE]. */
void test_swiftui_two_target_stencil_zero() {
    int tex0 = 0, tex1 = 0;
    MrtColorAttachmentInfo atts[kMrtMaxColorTargets] = {};
    atts[0].enabled = true;
    atts[0].cleared = true;
    atts[0].root = &tex0;
    atts[1].enabled = true;
    atts[1].cleared = true;
    atts[1].root = &tex1;

    MrtBoundTextureInfo d1Bind{};
    d1Bind.stage = MrtStage::Fragment;
    d1Bind.slot = 0u;
    d1Bind.root = &tex1;

    MrtWritableTexMask emptyWritable{};
    const auto d0Alias = mrt_detect_draw_aliases(
        atts, nullptr, 0u, 0u, emptyWritable, emptyWritable, emptyWritable);
    const auto d1Alias = mrt_detect_draw_aliases(
        atts, &d1Bind, 1u, 0u, emptyWritable, emptyWritable, emptyWritable);

    expect(d0Alias.aliased_slot_mask == 0u, "swiftui: draw 0 has no alias");
    expect(d1Alias.aliased_slot_mask == (1u << 1u), "swiftui: draw 1 aliases color(1)");
    expect(d1Alias.aliases.size() == 1u &&
               d1Alias.aliases[0].stage == MrtStage::Fragment &&
               d1Alias.aliases[0].tex_slot == 0u &&
               d1Alias.aliases[0].attachment_slot == 1u,
           "swiftui: draw 1 alias details match FS slot 0 -> color(1)");
    expect(mrt_binding_fits_single_slice_snapshot(atts[1], d1Bind),
           "swiftui: 2D single-slice snapshot eligible");

    const MrtDrawPlanInput draws[2] = {
        {/*is_barrier=*/false, /*is_real_draw=*/true, /*write_phys_mask=*/(1u << 1u), d0Alias.aliased_slot_mask},
        {/*is_barrier=*/false, /*is_real_draw=*/true, /*write_phys_mask=*/0x3u, d1Alias.aliased_slot_mask},
    };
    const auto plan = mrt_plan_encoder_splits(0x3u, 0x3u, draws, 2u);
    expect(plan.has_snapshots, "swiftui: snapshot split active");
    expect(plan.all_snapshotted_slots == (1u << 1u), "swiftui: only color(1) leased");
    expect(plan.pre_copy_mask == 0u, "swiftui: no pre-copy before clear/draw 0");
    expect(plan.total_copy_batches == 1u && plan.total_slot_copies == 1u,
           "swiftui: exactly 1 copy batch for 1 slot");
    expect(plan.segments.size() == 2u, "swiftui: 2 GFX segments");
    if (plan.segments.size() == 2u) {
        expect(plan.segments[0].draw_begin == 0u && plan.segments[0].draw_end == 1u &&
                   plan.segments[0].is_first && !plan.segments[0].is_last &&
                   plan.segments[0].copy_after_mask == (1u << 1u),
               "swiftui: seg 0 runs clear + draw 0 then copies color(1)");
        expect(plan.segments[1].draw_begin == 1u && plan.segments[1].draw_end == 2u &&
                   !plan.segments[1].is_first && plan.segments[1].is_last &&
                   plan.segments[1].copy_after_mask == 0u,
               "swiftui: seg 1 runs draw 1 once with MTLLoadActionLoad");
    }
    expect(!mrt_can_coalesce_render_pass(true, plan.has_snapshots),
           "swiftui: coalescing disabled when snapshots present");
    expect(mrt_exclude_original_from_read_hazards(true),
           "swiftui: snapshotted binding excluded from original read hazard");
}

/* 2. FBF [[color(n)]] zero-copy skip: never snapshot for FBF reads. */
void test_fbf_zero_copy_skip() {
    int tex0 = 0, tex1 = 0;
    MrtColorAttachmentInfo atts[kMrtMaxColorTargets] = {};
    atts[0].enabled = true;
    atts[0].root = &tex0;
    atts[1].enabled = true;
    atts[1].root = &tex1;

    MrtBoundTextureInfo fsBind1{};
    fsBind1.stage = MrtStage::Fragment;
    fsBind1.slot = 0u;
    fsBind1.root = &tex1;

    MrtWritableTexMask emptyWritable{};
    const auto fbfOnly = mrt_detect_draw_aliases(
        atts, &fsBind1, 1u, /*fbf_phys_mask=*/(1u << 1u),
        emptyWritable, emptyWritable, emptyWritable);
    expect(fbfOnly.aliased_slot_mask == 0u, "fbf: zero aliased slots when covered by [[color(1)]]");
    expect(fbfOnly.aliases.empty(), "fbf: zero alias records emitted");
    expect(fbfOnly.skipped_fbf_mask == (1u << 1u), "fbf: skipped_fbf_mask records slot 1");

    const MrtDrawPlanInput draws[2] = {
        {false, true, (1u << 1u), 0u},
        {false, true, 0x3u, fbfOnly.aliased_slot_mask},
    };
    const auto plan = mrt_plan_encoder_splits(0x3u, 0x3u, draws, 2u);
    expect(!plan.has_snapshots && plan.segments.empty() && plan.total_copy_batches == 0u,
           "fbf: zero snapshots, zero copies, stays on coalescable path");
    expect(mrt_can_coalesce_render_pass(true, plan.has_snapshots),
           "fbf: coalescing remains eligible");

    /* Mixed: color(0) via [[color(0)]] FBF + color(1) via texture2d, plus VS reading color(0). */
    MrtBoundTextureInfo mixed[3] = {};
    mixed[0] = {MrtStage::Fragment, 0u, &tex0, 0ull, 0u, 1u, 0u, 1u, false};
    mixed[1] = {MrtStage::Fragment, 1u, &tex1, 0ull, 0u, 1u, 0u, 1u, false};
    mixed[2] = {MrtStage::Vertex, 2u, &tex0, 0ull, 0u, 1u, 0u, 1u, false};
    const auto mixRes = mrt_detect_draw_aliases(
        atts, mixed, 3u, /*fbf_phys_mask=*/(1u << 0u),
        emptyWritable, emptyWritable, emptyWritable);
    expect(mixRes.skipped_fbf_mask == (1u << 0u), "fbf mixed: FS color(0) skipped");
    expect(mixRes.aliased_slot_mask == 0x3u,
           "fbf mixed: FS color(1) and VS color(0) both snapshotted");
    expect(mixRes.aliases.size() == 2u, "fbf mixed: exactly 2 aliases (FS slot 1, VS slot 2)");
}

/* 3. Consecutive-draw snapshot reuse vs dirty refresh vs barrier vs Draw-0 Load/Clear. */
void test_reuse_vs_dirty_refresh_and_draw0() {
    /* Draw 0 writes color(1).
     * Draw 1 reads color(1), writes ONLY color(0) (color(1) writeMask=0).
     * Draw 2 reads color(1) -> REUSES snapshot (no copy, no split!). Writes color(0)+color(1).
     * Draw 3 reads color(1) -> REFRESHES snapshot (color(1) dirtied by Draw 2!).
     * Barrier -> dirties all color slots.
     * Draw 4 reads color(1) -> REFRESHES snapshot again across barrier. */
    const MrtDrawPlanInput draws[6] = {
        {false, true,  (1u << 1u), 0u},
        {false, true,  (1u << 0u), (1u << 1u)},
        {false, true,  0x3u,       (1u << 1u)},
        {false, true,  (1u << 0u), (1u << 1u)},
        {true,  false, 0u,         0u},
        {false, true,  (1u << 0u), (1u << 1u)},
    };
    const auto plan = mrt_plan_encoder_splits(0x3u, 0x3u, draws, 6u);
    expect(plan.has_snapshots, "reuse: snapshots active");
    expect(plan.total_copy_batches == 3u && plan.total_slot_copies == 3u,
           "reuse: 3 copies total (before D1, before D3, before D5; D2 reused!)");
    expect(plan.segments.size() == 4u, "reuse: 4 GFX segments");
    if (plan.segments.size() == 4u) {
        expect(plan.segments[0].draw_begin == 0u && plan.segments[0].draw_end == 1u,
               "reuse: seg 0 = [0,1)");
        expect(plan.segments[1].draw_begin == 1u && plan.segments[1].draw_end == 3u,
               "reuse: seg 1 = [1,3) combines D1 + D2 without split");
        expect(plan.segments[2].draw_begin == 3u && plan.segments[2].draw_end == 5u,
               "reuse: seg 2 = [3,5) runs D3 + barrier");
        expect(plan.segments[3].draw_begin == 5u && plan.segments[3].draw_end == 6u &&
                   plan.segments[3].is_last,
               "reuse: seg 3 = [5,6) runs D5 after barrier refresh");
    }

    /* Draw 0 self-reads LoadActionLoad target (color(1) NOT cleared; color(0) cleared). */
    const MrtDrawPlanInput loadDraw[1] = {
        {false, true, 0x3u, (1u << 1u)},
    };
    const auto loadPlan = mrt_plan_encoder_splits(0x3u, /*cleared=*/(1u << 0u), loadDraw, 1u);
    expect(loadPlan.has_snapshots, "draw0 load: snapshot active");
    expect(loadPlan.pre_copy_mask == (1u << 1u), "draw0 load: pre_copy_mask copies color(1) before seg 0");
    expect(loadPlan.segments.size() == 1u &&
               loadPlan.segments[0].is_first && loadPlan.segments[0].is_last &&
               loadPlan.segments[0].draw_begin == 0u && loadPlan.segments[0].draw_end == 1u,
           "draw0 load: stays in single GFX segment");

    /* Draw 0 self-reads LoadActionClear target (color(1) IS cleared). */
    const auto clearPlan = mrt_plan_encoder_splits(0x3u, /*cleared=*/0x3u, loadDraw, 1u);
    expect(clearPlan.has_snapshots && clearPlan.pre_copy_mask == 0u,
           "draw0 clear: cannot pre-copy before clear");
    expect(clearPlan.segments.size() == 2u &&
               clearPlan.segments[0].draw_begin == 0u && clearPlan.segments[0].draw_end == 0u &&
               clearPlan.segments[0].is_first && clearPlan.segments[0].copy_after_mask == (1u << 1u) &&
               clearPlan.segments[1].draw_begin == 0u && clearPlan.segments[1].draw_end == 1u &&
               !clearPlan.segments[1].is_first && clearPlan.segments[1].is_last,
           "draw0 clear: emits clear-only seg 0 -> copy -> draw seg 1");
}

/* 4. Writable/UAV binding exclusion across stages and high slots (0..127). */
void test_writable_binding_exclusion() {
    int tex1 = 0, tex2 = 0, tex7 = 0;
    MrtColorAttachmentInfo atts[kMrtMaxColorTargets] = {};
    atts[1].enabled = true;
    atts[1].root = &tex1;
    atts[2].enabled = true;
    atts[2].root = &tex2;
    atts[7].enabled = true;
    atts[7].root = &tex7;

    MrtWritableTexMask vsW{}, fsW{}, objW{};
    fsW.mark_writable(0u);
    fsW.mark_range_writable(64u, 2u); /* slots 64, 65 */
    objW.mark_writable(127u);

    expect(fsW.is_writable(0u) && !fsW.is_writable(1u), "writable: slot 0 set, slot 1 clear");
    expect(fsW.is_writable(64u) && fsW.is_writable(65u) && !fsW.is_writable(66u),
           "writable: high word range 64..65 set");
    expect(objW.is_writable(127u) && !objW.is_writable(126u), "writable: slot 127 set");

    MrtBoundTextureInfo binds[4] = {};
    binds[0] = {MrtStage::Fragment, 0u, &tex1, 0ull, 0u, 1u, 0u, 1u, false};   /* writable -> skip */
    binds[1] = {MrtStage::Fragment, 1u, &tex2, 0ull, 0u, 1u, 0u, 1u, false};   /* read-only -> snap */
    binds[2] = {MrtStage::Fragment, 65u, &tex7, 0ull, 0u, 1u, 0u, 1u, false};  /* writable -> skip */
    binds[3] = {MrtStage::Object, 127u, &tex7, 0ull, 0u, 1u, 0u, 1u, false};   /* writable -> skip */

    const auto res = mrt_detect_draw_aliases(atts, binds, 4u, 0u, vsW, fsW, objW);
    expect(res.aliased_slot_mask == (1u << 2u), "writable: only read-only color(2) snapshotted");
    expect(res.skipped_writable_mask == ((1u << 1u) | (1u << 7u)),
           "writable: color(1) and color(7) excluded");

    MrtWritableTexMask allW{};
    allW.mark_all_writable();
    expect(allW.is_writable(0u) && allW.is_writable(63u) &&
               allW.is_writable(64u) && allW.is_writable(127u),
           "writable: mark_all_writable covers all 128 slots");
}

/* 5. All-target 0..7 detection, IOSurface alias key, and subresource overlap. */
void test_all_targets_iosurface_and_subresources() {
    int tex[kMrtMaxColorTargets] = {};
    int aliasWrapper = 0;
    MrtColorAttachmentInfo atts[kMrtMaxColorTargets] = {};
    for (uint32_t s = 0u; s < kMrtMaxColorTargets; ++s) {
        atts[s].enabled = true;
        atts[s].root = &tex[s];
        atts[s].root_level = 0u;
        atts[s].root_slice = 0u;
        atts[s].rt_layers = 1u;
    }
    atts[5].iosurface_alias_key = 0xCAFEBABE1234ull;
    atts[6].root_level = 1u;
    atts[6].root_slice = 2u;
    atts[6].rt_layers = 1u;
    atts[7].snapshot_supported = false;

    MrtBoundTextureInfo binds[6] = {};
    /* Matches slot 5 via IOSurface alias key despite distinct root pointer. */
    binds[0] = {MrtStage::Fragment, 0u, &aliasWrapper, 0xCAFEBABE1234ull, 0u, 1u, 0u, 1u, false};
    /* Distinct root + key 0 must NOT alias. */
    binds[1] = {MrtStage::Fragment, 1u, &aliasWrapper, 0ull, 0u, 1u, 0u, 1u, false};
    /* Slot 6 mip mismatch (renders mip 1, samples mip 0 only) -> NO alias. */
    binds[2] = {MrtStage::Fragment, 2u, &tex[6], 0ull, 0u, 1u, 2u, 1u, false};
    /* Slot 6 slice mismatch (renders slice 2, samples slice 0..1) -> NO alias. */
    binds[3] = {MrtStage::Fragment, 3u, &tex[6], 0ull, 1u, 1u, 0u, 2u, false};
    /* Slot 6 overlapping mip+slice range (mips 0..2, slices 1..3) -> ALIAS (needs full-root). */
    binds[4] = {MrtStage::Vertex, 4u, &tex[6], 0ull, 0u, 2u, 1u, 3u, false};
    /* Slot 7 unsupported target -> skipped_unsupported_mask. */
    binds[5] = {MrtStage::Fragment, 5u, &tex[7], 0ull, 0u, 1u, 0u, 1u, false};

    MrtWritableTexMask emptyW{};
    const auto res = mrt_detect_draw_aliases(atts, binds, 6u, 0u, emptyW, emptyW, emptyW);
    expect(res.aliased_slot_mask == ((1u << 5u) | (1u << 6u)),
           "subresource: slots 5 (IOSurface alias) and 6 (overlap) detected");
    expect(res.skipped_unsupported_mask == (1u << 7u),
           "subresource: slot 7 recorded as unsupported");
    expect(!mrt_binding_fits_single_slice_snapshot(atts[6], binds[4]),
           "subresource: multi-mip/slice binding requires full-root snapshot");
}

/* 6. Bounded per-device LRU snapshot pool & confirmed-only retirement. */
void test_bounded_snapshot_pool() {
    MrtSnapshotPool<int> pool(/*max_entries=*/3u, /*max_bytes=*/1000ull);
    std::vector<int> dropped;

    MrtSnapshotPoolKey kA{80u, 256u, 256u, 1u, 1u, 1u, 1u, 2u, false};
    MrtSnapshotPoolKey kB{80u, 512u, 512u, 1u, 1u, 1u, 1u, 2u, false};
    MrtSnapshotPoolKey kDcc = kA;
    kDcc.allow_dcc = true;

    int out = -1;
    expect(!pool.acquire(kA, out) && pool.misses() == 1u, "pool: cold miss");

    /* Unconfirmed release must NEVER be pooled. */
    pool.release(kA, 400ull, 101, /*confirmed=*/false, dropped);
    expect(pool.size() == 0u && dropped.size() == 1u && dropped[0] == 101,
           "pool: unconfirmed release dropped immediately");
    dropped.clear();

    /* Oversized single entry (> max_bytes) dropped without polluting pool. */
    pool.release(kA, 2000ull, 102, /*confirmed=*/true, dropped);
    expect(pool.size() == 0u && dropped.size() == 1u && dropped[0] == 102,
           "pool: oversized entry dropped");
    dropped.clear();

    /* Confirmed releases recycle cleanly; allow_dcc is part of key. */
    pool.release(kA, 400ull, 201, true, dropped);
    pool.release(kB, 400ull, 202, true, dropped);
    expect(pool.size() == 2u && pool.total_bytes() == 800ull && dropped.empty(),
           "pool: two entries cached");
    expect(!pool.acquire(kDcc, out), "pool: allow_dcc mismatch misses");

    /* Releasing a 3rd 400-byte entry exceeds 1000B budget -> evicts LRU (201). */
    pool.release(kA, 400ull, 203, true, dropped);
    expect(pool.size() == 2u && pool.total_bytes() == 800ull &&
               dropped.size() == 1u && dropped[0] == 201 && pool.evictions() == 1u,
           "pool: byte cap evicts oldest LRU entry");
    dropped.clear();

    /* Acquire hits MRU matching key (203). */
    expect(pool.acquire(kA, out) && out == 203 && pool.hits() == 1u &&
               pool.size() == 1u && pool.total_bytes() == 400ull,
           "pool: acquire returns cached handle and updates bytes");

    /* Entry count cap (max_entries = 3) evicts LRU when adding 4th small entry. */
    pool.release(kA, 100ull, 301, true, dropped);
    pool.release(kA, 100ull, 302, true, dropped);
    expect(pool.size() == 3u && dropped.empty(), "pool: 3 entries fit");
    pool.release(kA, 100ull, 303, true, dropped);
    expect(pool.size() == 3u && dropped.size() == 1u && dropped[0] == 202,
           "pool: max_entries cap evicts oldest entry (202)");
    dropped.clear();

    /* MRU order on acquire: 303 should come before 302. */
    expect(pool.acquire(kA, out) && out == 303, "pool: MRU hit returns 303 first");

    pool.drain(dropped);
    expect(pool.size() == 0u && pool.total_bytes() == 0ull && dropped.size() == 2u,
           "pool: drain empties all remaining entries");
}

} // namespace

int main() {
    test_swiftui_two_target_stencil_zero();
    test_fbf_zero_copy_skip();
    test_reuse_vs_dirty_refresh_and_draw0();
    test_writable_binding_exclusion();
    test_all_targets_iosurface_and_subresources();
    test_bounded_snapshot_pool();
    if (g_failures != 0) {
        std::fprintf(stderr, "test_native_mrt_selfread: %d failure(s)\n", g_failures);
        return EXIT_FAILURE;
    }
    std::printf("test_native_mrt_selfread: ALL PASS\n");
    return EXIT_SUCCESS;
}
