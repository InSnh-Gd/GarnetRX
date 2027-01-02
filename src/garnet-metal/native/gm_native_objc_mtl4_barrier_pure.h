/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_mtl4_barrier_pure.h - Pure C++ stage-scoped barrier and
 * Metal 4 counter-heap slot VA helpers (unit-testable on Linux without Metal headers).
 */
#pragma once

#include <climits>
#include <cstdint>

namespace gm::native::mtl {

/* Mirror Apple Metal barrier scope and stage masks for pure C++ planning and tests. */
inline constexpr uint64_t kMtlBarrierScopeBuffers       = 1ull << 0;
inline constexpr uint64_t kMtlBarrierScopeTextures      = 1ull << 1;
inline constexpr uint64_t kMtlBarrierScopeRenderTargets = 1ull << 2;
inline constexpr uint64_t kMtlBarrierScopeKnownMask =
    kMtlBarrierScopeBuffers | kMtlBarrierScopeTextures | kMtlBarrierScopeRenderTargets;

inline constexpr uint64_t kMtlRenderStageVertex   = 1ull << 0;
inline constexpr uint64_t kMtlRenderStageFragment = 1ull << 1;
inline constexpr uint64_t kMtlRenderStageTile     = 1ull << 2;
inline constexpr uint64_t kMtlRenderStageObject   = 1ull << 3;
inline constexpr uint64_t kMtlRenderStageMesh     = 1ull << 4;
inline constexpr uint64_t kMtlRenderStageKnownMask =
    kMtlRenderStageVertex | kMtlRenderStageFragment | kMtlRenderStageTile |
    kMtlRenderStageObject | kMtlRenderStageMesh;
inline constexpr uint64_t kMtlRenderStagePreFragmentMask =
    kMtlRenderStageVertex | kMtlRenderStageObject | kMtlRenderStageMesh;
inline constexpr uint64_t kMtlRenderStageRtWriterMask =
    kMtlRenderStageFragment | kMtlRenderStageTile;

/* Apple macOS 26 MTLStages bits. */
inline constexpr uint64_t kMtlStageResourceState         = 1ull << 26;
inline constexpr uint64_t kMtlStageDispatch              = 1ull << 27;
inline constexpr uint64_t kMtlStageBlit                  = 1ull << 28;
inline constexpr uint64_t kMtlStageAccelerationStructure = 1ull << 29;
inline constexpr uint64_t kMtlStageMachineLearning       = 1ull << 30;
inline constexpr uint64_t kMtlStageQueueKnownMask =
    kMtlStageResourceState | kMtlStageDispatch | kMtlStageBlit |
    kMtlStageAccelerationStructure | kMtlStageMachineLearning;
inline constexpr uint64_t kMtlStageKnownMask = kMtlRenderStageKnownMask | kMtlStageQueueKnownMask;
inline constexpr uint64_t kMtlStageComputeEncoderMask =
    kMtlStageDispatch | kMtlStageBlit | kMtlStageAccelerationStructure;
inline constexpr uint64_t kMtlStageAll = static_cast<uint64_t>(INT64_MAX);

/* Apple macOS 26 MTL4VisibilityOptions bits. */
inline constexpr uint64_t kMtl4VisibilityNone          = 0ull;
inline constexpr uint64_t kMtl4VisibilityDevice        = 1ull << 0;
inline constexpr uint64_t kMtl4VisibilityResourceAlias = 1ull << 1;
inline constexpr uint64_t kMtl4VisibilityKnownMask =
    kMtl4VisibilityDevice | kMtl4VisibilityResourceAlias;

inline bool validate_mtl4_barrier_args(uint64_t after, uint64_t before, uint64_t visibility) {
    const auto valid_stages = [](uint64_t s) {
        return s != 0ull && (s == kMtlStageAll || (s & ~kMtlStageKnownMask) == 0ull);
    };
    return valid_stages(after) && valid_stages(before) &&
           (visibility & ~kMtl4VisibilityKnownMask) == 0ull;
}

struct RenderMemoryBarrierPlan {
    bool flush_cb = false;
    bool flush_db = false;
    bool sync_pfp = false;
};

/* Maps MTLBarrierScope + MTLRenderStages to GFX12 render barrier flush/PFP flags.
 * Preserves narrow caller masks while failing closed on unknown or empty stage/scope bits. */
inline RenderMemoryBarrierPlan plan_render_memory_barrier(
    uint64_t scope, uint64_t after_render_stages, uint64_t before_render_stages) {
    RenderMemoryBarrierPlan plan{};
    const uint64_t eff_scope =
        (scope & ~kMtlBarrierScopeKnownMask) != 0ull ? kMtlBarrierScopeKnownMask : scope;
    const bool after_unknown =
        after_render_stages == 0ull || (after_render_stages & ~kMtlRenderStageKnownMask) != 0ull;
    const bool after_writes_rt =
        after_unknown || (after_render_stages & kMtlRenderStageRtWriterMask) != 0ull;
    const bool before_unknown =
        before_render_stages == 0ull || (before_render_stages & ~kMtlRenderStageKnownMask) != 0ull;
    const bool before_pre_fs =
        before_unknown || (before_render_stages & kMtlRenderStagePreFragmentMask) != 0ull;

    const bool flush_rt =
        (eff_scope & kMtlBarrierScopeRenderTargets) != 0ull ||
        ((eff_scope & kMtlBarrierScopeTextures) != 0ull && after_writes_rt);
    plan.flush_cb = flush_rt;
    plan.flush_db = flush_rt;
    plan.sync_pfp = before_pre_fs && ((eff_scope & kMtlBarrierScopeBuffers) != 0ull);
    return plan;
}

enum class Mtl4BarrierKind : uint8_t {
    IntraEncoder = 0u,
    AfterQueue   = 1u,
    BeforeQueue  = 2u,
};

struct StageScopedRenderBarrierPlan {
    bool emit_in_pass = false;
    bool drain_at_end = false;
    uint64_t scope = 0ull;
    uint64_t after_render_stages = 0ull;
    uint64_t before_render_stages = 0ull;
    RenderMemoryBarrierPlan memory{};
};

/* Maps MTLStages + optional MTL4VisibilityOptions to an in-pass render memory barrier
 * or end-of-pass queue drain. Unknown stage/visibility bits fail closed conservatively. */
inline StageScopedRenderBarrierPlan plan_stage_barrier_for_render(
    Mtl4BarrierKind kind, uint64_t after, uint64_t before,
    uint64_t visibility, bool has_visibility) {
    StageScopedRenderBarrierPlan out{};

    uint64_t scope = kMtlBarrierScopeBuffers | kMtlBarrierScopeTextures;
    if (has_visibility) {
        if ((visibility & ~kMtl4VisibilityKnownMask) != 0ull) {
            scope = kMtlBarrierScopeKnownMask;
        } else if ((visibility & kMtl4VisibilityResourceAlias) != 0ull) {
            scope = kMtlBarrierScopeKnownMask;
        } else if ((visibility & kMtl4VisibilityDevice) != 0ull) {
            scope = kMtlBarrierScopeBuffers | kMtlBarrierScopeTextures;
        } else {
            scope = 0ull; /* MTL4VisibilityOptionNone: execution ordering only */
        }
    }
    out.scope = scope;

    const bool after_unknown =
        after == 0ull || after == kMtlStageAll || (after & ~kMtlStageKnownMask) != 0ull;

    if (kind == Mtl4BarrierKind::BeforeQueue) {
        /* Producer barrier from this render pass to subsequent queue encoders:
         * drain and flush at pass end (which also breaks render pass coalescing). */
        out.drain_at_end = after_unknown || (after & kMtlRenderStageKnownMask) != 0ull;
        out.emit_in_pass = false;
        return out;
    }

    const bool before_unknown =
        before == 0ull || before == kMtlStageAll || (before & ~kMtlStageKnownMask) != 0ull;

    if (after_unknown) {
        out.after_render_stages = kMtlRenderStageKnownMask;
    } else if ((after & kMtlRenderStageKnownMask) != 0ull) {
        out.after_render_stages = after & kMtlRenderStageKnownMask;
    } else {
        /* Only non-render queue stages (Dispatch/Blit/etc.): prior queue passes already
         * drained before this pass started and did not dirty this pass's CB/DB targets. */
        out.after_render_stages = kMtlRenderStageVertex;
    }

    if (before_unknown) {
        out.before_render_stages = kMtlRenderStageKnownMask;
    } else if ((before & kMtlRenderStageKnownMask) != 0ull) {
        out.before_render_stages = before & kMtlRenderStageKnownMask;
    } else {
        /* Non-render bits passed as `before` on a render encoder -> fail closed. */
        out.before_render_stages = kMtlRenderStageKnownMask;
    }

    out.emit_in_pass = true;
    out.memory = plan_render_memory_barrier(out.scope, out.after_render_stages, out.before_render_stages);
    return out;
}

struct StageScopedComputeBarrierPlan {
    bool emit_now = false;
    bool drain_at_end = false;
};

/* Maps MTLStages + MTL4VisibilityOptions for a Metal 4 compute/blit/AS encoder.
 * Fails closed whenever unknown bits or MTLStageAll are passed. */
inline StageScopedComputeBarrierPlan plan_stage_barrier_for_compute(
    Mtl4BarrierKind kind, uint64_t after, uint64_t before, uint64_t visibility) {
    (void)visibility; /* Compute-ring barrier always drains waves and enforces L0/L2 coherency. */
    StageScopedComputeBarrierPlan out{};
    const bool after_unknown =
        after == 0ull || after == kMtlStageAll || (after & ~kMtlStageKnownMask) != 0ull;
    const bool before_unknown =
        before == 0ull || before == kMtlStageAll || (before & ~kMtlStageKnownMask) != 0ull;
    const bool after_hits_compute =
        after_unknown || (after & kMtlStageComputeEncoderMask) != 0ull;
    const bool before_hits_compute =
        before_unknown || (before & kMtlStageComputeEncoderMask) != 0ull;

    switch (kind) {
    case Mtl4BarrierKind::IntraEncoder:
        out.emit_now = after_hits_compute && before_hits_compute;
        break;
    case Mtl4BarrierKind::AfterQueue:
        out.emit_now = before_hits_compute;
        break;
    case Mtl4BarrierKind::BeforeQueue:
        out.drain_at_end = after_hits_compute;
        break;
    }
    return out;
}

/* Computes the 8-byte aligned GPU VA of a Metal 4 CounterHeap timestamp slot,
 * failing closed to 0 when no valid aligned GPU timestamp buffer is attached. */
inline uint64_t mtl4_counter_heap_slot_va(uint64_t base_gpu_va, uint64_t count, uint64_t index) {
    if (base_gpu_va == 0ull || (base_gpu_va & 7ull) != 0ull || index >= count) {
        return 0ull;
    }
    if (index > (UINT64_MAX - base_gpu_va) / sizeof(uint64_t)) {
        return 0ull;
    }
    return base_gpu_va + index * sizeof(uint64_t);
}

} // namespace gm::native::mtl
