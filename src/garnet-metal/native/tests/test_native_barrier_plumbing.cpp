/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_barrier_plumbing.cpp - Offline ASan+UBSan tests for B.5 / Native
 * Upgrade #3 stage-scoped barrier planning and Metal 4 CounterHeap slot VA math.
 */
#include "native/gm_native_objc_mtl4_barrier_pure.h"

#include <cassert>
#include <cstdio>

using namespace gm::native::mtl;

static void test_mtl4_barrier_validation() {
    assert(validate_mtl4_barrier_args(kMtlRenderStageFragment, kMtlRenderStageVertex, kMtl4VisibilityNone));
    assert(validate_mtl4_barrier_args(kMtlStageDispatch, kMtlStageBlit, kMtl4VisibilityDevice));
    assert(validate_mtl4_barrier_args(kMtlStageAll, kMtlStageAll, kMtl4VisibilityDevice | kMtl4VisibilityResourceAlias));
    assert(validate_mtl4_barrier_args(kMtlStageResourceState | kMtlStageMachineLearning,
                                      kMtlStageAccelerationStructure, kMtl4VisibilityResourceAlias));

    /* Empty stages, unknown stage bits, and unknown visibility bits must fail closed. */
    assert(!validate_mtl4_barrier_args(0ull, kMtlStageDispatch, kMtl4VisibilityDevice));
    assert(!validate_mtl4_barrier_args(kMtlStageDispatch, 0ull, kMtl4VisibilityDevice));
    assert(!validate_mtl4_barrier_args(1ull << 5, kMtlStageDispatch, kMtl4VisibilityDevice));
    assert(!validate_mtl4_barrier_args(kMtlStageDispatch, 1ull << 31, kMtl4VisibilityDevice));
    assert(!validate_mtl4_barrier_args(kMtlStageDispatch, kMtlStageBlit, 1ull << 2));
}

static void test_render_memory_barrier_scoping() {
    /* Fragment -> Vertex with Buffers|Textures: full CB/DB flush + PFP sync. */
    {
        const auto p = plan_render_memory_barrier(
            kMtlBarrierScopeBuffers | kMtlBarrierScopeTextures,
            kMtlRenderStageFragment, kMtlRenderStageVertex);
        assert(p.flush_cb && p.flush_db && p.sync_pfp);
    }
    /* Fragment -> Fragment with Buffers|Textures: CB/DB flush, NO PFP stall. */
    {
        const auto p = plan_render_memory_barrier(
            kMtlBarrierScopeBuffers | kMtlBarrierScopeTextures,
            kMtlRenderStageFragment, kMtlRenderStageFragment);
        assert(p.flush_cb && p.flush_db && !p.sync_pfp);
    }
    /* Fragment -> Vertex with Textures only: CB/DB flush, NO PFP stall. */
    {
        const auto p = plan_render_memory_barrier(
            kMtlBarrierScopeTextures,
            kMtlRenderStageFragment, kMtlRenderStageVertex);
        assert(p.flush_cb && p.flush_db && !p.sync_pfp);
    }
    /* Fragment -> Vertex with Buffers only: NO CB/DB flush, keeps PFP sync. */
    {
        const auto p = plan_render_memory_barrier(
            kMtlBarrierScopeBuffers,
            kMtlRenderStageFragment, kMtlRenderStageVertex);
        assert(!p.flush_cb && !p.flush_db && p.sync_pfp);
    }
    /* Vertex -> Fragment with Buffers|Textures: Vertex does not write CB/DB, Fragment does not need PFP. */
    {
        const auto p = plan_render_memory_barrier(
            kMtlBarrierScopeBuffers | kMtlBarrierScopeTextures,
            kMtlRenderStageVertex, kMtlRenderStageFragment);
        assert(!p.flush_cb && !p.flush_db && !p.sync_pfp);
    }
    /* Vertex -> Mesh with Buffers|Textures: NO CB/DB flush, keeps PFP sync for Mesh. */
    {
        const auto p = plan_render_memory_barrier(
            kMtlBarrierScopeBuffers | kMtlBarrierScopeTextures,
            kMtlRenderStageVertex, kMtlRenderStageMesh);
        assert(!p.flush_cb && !p.flush_db && p.sync_pfp);
    }
    /* Explicit RenderTargets scope always flushes CB/DB even if after is Vertex. */
    {
        const auto p = plan_render_memory_barrier(
            kMtlBarrierScopeRenderTargets,
            kMtlRenderStageVertex, kMtlRenderStageFragment);
        assert(p.flush_cb && p.flush_db && !p.sync_pfp);
    }
    /* Execution-only barrier (scope == 0): neither CB/DB flush nor PFP stall. */
    {
        const auto p = plan_render_memory_barrier(
            0ull, kMtlRenderStageFragment, kMtlRenderStageVertex);
        assert(!p.flush_cb && !p.flush_db && !p.sync_pfp);
    }
    /* Unknown stage/scope bits fail closed conservatively. */
    {
        const auto p1 = plan_render_memory_barrier(
            kMtlBarrierScopeBuffers | kMtlBarrierScopeTextures,
            1ull << 12, kMtlRenderStageFragment);
        assert(p1.flush_cb && p1.flush_db && !p1.sync_pfp);

        const auto p2 = plan_render_memory_barrier(
            kMtlBarrierScopeBuffers | kMtlBarrierScopeTextures,
            kMtlRenderStageVertex, 1ull << 12);
        assert(!p2.flush_cb && !p2.flush_db && p2.sync_pfp);

        const auto p3 = plan_render_memory_barrier(
            1ull << 8, kMtlRenderStageVertex, kMtlRenderStageVertex);
        assert(p3.flush_cb && p3.flush_db && p3.sync_pfp);
    }
}

static void test_stage_scoped_render_barriers() {
    /* Metal 4 IntraEncoder: Fragment -> Fragment with Device visibility omits PFP sync. */
    {
        const auto p = plan_stage_barrier_for_render(
            Mtl4BarrierKind::IntraEncoder,
            kMtlRenderStageFragment, kMtlRenderStageFragment,
            kMtl4VisibilityDevice, true);
        assert(p.emit_in_pass && !p.drain_at_end);
        assert(p.scope == (kMtlBarrierScopeBuffers | kMtlBarrierScopeTextures));
        assert(p.after_render_stages == kMtlRenderStageFragment);
        assert(p.before_render_stages == kMtlRenderStageFragment);
        assert(p.memory.flush_cb && p.memory.flush_db && !p.memory.sync_pfp);
    }
    /* Metal 4 IntraEncoder: VisibilityNone -> execution-only scope (no CB/DB flush, no PFP). */
    {
        const auto p = plan_stage_barrier_for_render(
            Mtl4BarrierKind::IntraEncoder,
            kMtlRenderStageFragment, kMtlRenderStageVertex,
            kMtl4VisibilityNone, true);
        assert(p.emit_in_pass && !p.drain_at_end);
        assert(p.scope == 0ull);
        assert(!p.memory.flush_cb && !p.memory.flush_db && !p.memory.sync_pfp);
    }
    /* Metal 4 IntraEncoder: ResourceAlias forces RenderTargets scope even for Vertex -> Fragment. */
    {
        const auto p = plan_stage_barrier_for_render(
            Mtl4BarrierKind::IntraEncoder,
            kMtlRenderStageVertex, kMtlRenderStageFragment,
            kMtl4VisibilityResourceAlias, true);
        assert(p.emit_in_pass && !p.drain_at_end);
        assert(p.scope == kMtlBarrierScopeKnownMask);
        assert(p.memory.flush_cb && p.memory.flush_db && !p.memory.sync_pfp);
    }
    /* AfterQueue (Metal 3 barrierAfterQueueStages:beforeStages: without visibilityOptions):
     * Dispatch -> Fragment should NOT flush CB/DB of this pass or stall PFP. */
    {
        const auto p = plan_stage_barrier_for_render(
            Mtl4BarrierKind::AfterQueue,
            kMtlStageDispatch, kMtlRenderStageFragment,
            0ull, false);
        assert(p.emit_in_pass && !p.drain_at_end);
        assert(!p.memory.flush_cb && !p.memory.flush_db && !p.memory.sync_pfp);
    }
    /* AfterQueue: Dispatch -> Vertex needs PFP sync, not CB/DB flush. */
    {
        const auto p = plan_stage_barrier_for_render(
            Mtl4BarrierKind::AfterQueue,
            kMtlStageDispatch, kMtlRenderStageVertex,
            0ull, false);
        assert(p.emit_in_pass && !p.drain_at_end);
        assert(!p.memory.flush_cb && !p.memory.flush_db && p.memory.sync_pfp);
    }
    /* AfterQueue with unknown bits fails closed to full CB/DB + PFP. */
    {
        const auto p = plan_stage_barrier_for_render(
            Mtl4BarrierKind::AfterQueue,
            1ull << 40, 1ull << 41,
            0ull, false);
        assert(p.emit_in_pass && !p.drain_at_end);
        assert(p.after_render_stages == kMtlRenderStageKnownMask);
        assert(p.before_render_stages == kMtlRenderStageKnownMask);
        assert(p.memory.flush_cb && p.memory.flush_db && p.memory.sync_pfp);
    }
    /* BeforeQueue: Fragment -> Blit sets drain_at_end without redundant mid-pass barrier. */
    {
        const auto p = plan_stage_barrier_for_render(
            Mtl4BarrierKind::BeforeQueue,
            kMtlRenderStageFragment, kMtlStageBlit,
            kMtl4VisibilityDevice, true);
        assert(!p.emit_in_pass && p.drain_at_end);
    }
}

static void test_stage_scoped_compute_barriers() {
    /* IntraEncoder: Dispatch -> Blit emits immediately. */
    {
        const auto p = plan_stage_barrier_for_compute(
            Mtl4BarrierKind::IntraEncoder,
            kMtlStageDispatch, kMtlStageBlit, kMtl4VisibilityDevice);
        assert(p.emit_now && !p.drain_at_end);
    }
    /* IntraEncoder: Vertex -> Fragment does not touch compute encoder stages. */
    {
        const auto p = plan_stage_barrier_for_compute(
            Mtl4BarrierKind::IntraEncoder,
            kMtlRenderStageVertex, kMtlRenderStageFragment, kMtl4VisibilityDevice);
        assert(!p.emit_now && !p.drain_at_end);
    }
    /* AfterQueue: Fragment -> Blit emits immediately because Blit runs on this encoder. */
    {
        const auto p = plan_stage_barrier_for_compute(
            Mtl4BarrierKind::AfterQueue,
            kMtlRenderStageFragment, kMtlStageBlit, kMtl4VisibilityDevice);
        assert(p.emit_now && !p.drain_at_end);
    }
    /* BeforeQueue: Dispatch -> Vertex defers drain to endEncoding. */
    {
        const auto p = plan_stage_barrier_for_compute(
            Mtl4BarrierKind::BeforeQueue,
            kMtlStageDispatch, kMtlRenderStageVertex, kMtl4VisibilityDevice);
        assert(!p.emit_now && p.drain_at_end);
    }
    /* Unknown stage bits fail closed conservatively. */
    {
        const auto p1 = plan_stage_barrier_for_compute(
            Mtl4BarrierKind::IntraEncoder, 1ull << 42, 1ull << 43, kMtl4VisibilityDevice);
        assert(p1.emit_now && !p1.drain_at_end);

        const auto p2 = plan_stage_barrier_for_compute(
            Mtl4BarrierKind::BeforeQueue, 1ull << 42, kMtlRenderStageFragment, kMtl4VisibilityDevice);
        assert(!p2.emit_now && p2.drain_at_end);
    }
}

static void test_counter_heap_slot_va() {
    /* Zero or unaligned GPU VA must fail closed to 0 for EVERY index (including index > 0!). */
    assert(mtl4_counter_heap_slot_va(0ull, 4u, 0u) == 0ull);
    assert(mtl4_counter_heap_slot_va(0ull, 4u, 1u) == 0ull);
    assert(mtl4_counter_heap_slot_va(0x1004ull, 4u, 0u) == 0ull);
    assert(mtl4_counter_heap_slot_va(0x100000ull, 4u, 4u) == 0ull);
    assert(mtl4_counter_heap_slot_va(0x100000ull, 0u, 0u) == 0ull);
    assert(mtl4_counter_heap_slot_va(UINT64_MAX - 7ull, 4u, 1u) == 0ull);

    assert(mtl4_counter_heap_slot_va(0x100000ull, 4u, 0u) == 0x100000ull);
    assert(mtl4_counter_heap_slot_va(0x100000ull, 4u, 3u) == 0x100018ull);
}

int main() {
    test_mtl4_barrier_validation();
    test_render_memory_barrier_scoping();
    test_stage_scoped_render_barriers();
    test_stage_scoped_compute_barriers();
    test_counter_heap_slot_va();
    std::printf("test_native_barrier_plumbing: PASS\n");
    return 0;
}
