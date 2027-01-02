/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_mrt_selfread_pure.h - Pure host-testable policy for FBF-aware
 * pooled MRT self-read snapshots (B.6 / Native Upgrade #6).
 *
 * Covers:
 * - All-target MRT alias detection (color attachments 0..7) across VS/FS/Object
 *   read-only texture bindings (root identity + IOSurface alias key +
 *   subresource level/slice overlap).
 * - Zero-copy skip for [[color(n)]] framebuffer fetch (`ps_color_fetch_mask`).
 * - Writable/UAV shader texture binding exclusion (preserves image-store
 *   semantics without clobbering writes).
 * - Per-encoder draw-stream split planner (`[GFX prefix] -> [Compute copy] ->
 *   [GFX draw]`), reusing snapshots across consecutive reads and refreshing
 *   only when a target was written or crossed a barrier.
 * - Subpass-coalescing gate (`hasSelfReadSnapshots`) and hazard-ref filtering.
 * - Bounded per-device LRU snapshot pool with confirmed-only recycling.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_MRT_SELFREAD_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_MRT_SELFREAD_PURE_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace gm::native {

inline constexpr uint32_t kMrtMaxColorTargets = 8u;
inline constexpr uint32_t kMrtMaxTexBindings = 128u;
inline constexpr uint32_t kMrtSnapshotPoolMaxEntries = 16u;
inline constexpr uint64_t kMrtSnapshotPoolMaxBytes = 64ull * 1024ull * 1024ull;

enum class MrtStage : uint8_t {
    Vertex = 0u,
    Fragment = 1u,
    Object = 2u,
};

/* 128-bit bitmask of texture slots declared writable (access::write / access::read_write)
 * by a shader stage. */
struct MrtWritableTexMask {
    uint64_t words[2] = {0ull, 0ull};

    constexpr bool is_writable(uint32_t slot) const {
        if (slot >= kMrtMaxTexBindings) return false;
        return ((words[slot >> 6u] >> (slot & 63u)) & 1ull) != 0ull;
    }

    constexpr void mark_writable(uint32_t slot) {
        if (slot >= kMrtMaxTexBindings) return;
        words[slot >> 6u] |= (1ull << (slot & 63u));
    }

    constexpr void mark_range_writable(uint32_t first, uint32_t count) {
        if (count == 0u) count = 1u;
        const uint32_t end = (first < kMrtMaxTexBindings)
                                 ? std::min<uint32_t>(kMrtMaxTexBindings, first + count)
                                 : kMrtMaxTexBindings;
        for (uint32_t s = first; s < end; ++s) {
            mark_writable(s);
        }
    }

    constexpr void mark_all_writable() {
        words[0] = ~0ull;
        words[1] = ~0ull;
    }

    constexpr bool any() const {
        return (words[0] | words[1]) != 0ull;
    }
};

struct MrtColorAttachmentInfo {
    bool enabled = false;
    bool cleared = false; /* MTLLoadActionClear */
    const void *root = nullptr;
    uint64_t iosurface_alias_key = 0ull;
    uint32_t root_level = 0u;
    uint32_t root_slice = 0u;
    uint32_t rt_layers = 1u;
    bool is_3d = false;
    bool snapshot_supported = true;
};

struct MrtBoundTextureInfo {
    MrtStage stage = MrtStage::Fragment;
    uint32_t slot = 0u;
    const void *root = nullptr;
    uint64_t iosurface_alias_key = 0ull;
    uint32_t root_level = 0u;
    uint32_t level_count = 1u;
    uint32_t root_slice = 0u;
    uint32_t slice_count = 1u;
    bool is_3d = false;
};

struct MrtAliasedBinding {
    MrtStage stage = MrtStage::Fragment;
    uint32_t tex_slot = 0u;
    uint32_t attachment_slot = 0u;
    uint32_t bound_index = 0u;
};

struct MrtDrawAliasResult {
    std::vector<MrtAliasedBinding> aliases;
    uint32_t aliased_slot_mask = 0u;     /* physical color slots 0..7 needing snapshot */
    uint32_t skipped_fbf_mask = 0u;      /* physical color slots skipped via [[color(n)]] FBF */
    uint32_t skipped_writable_mask = 0u; /* physical color slots skipped due to writable binding */
    uint32_t skipped_unsupported_mask = 0u;
};

/* True when a bound shader texture overlaps an enabled MRT color attachment's
 * backing resource and rendered subresource range. */
inline constexpr bool mrt_texture_aliases_attachment(const MrtColorAttachmentInfo &att,
                                                     const MrtBoundTextureInfo &bound) {
    if (!att.enabled || !att.root || !bound.root) return false;
    const bool same_root = (bound.root == att.root);
    const bool same_iosurface =
        (att.iosurface_alias_key != 0ull && bound.iosurface_alias_key == att.iosurface_alias_key);
    if (!same_root && !same_iosurface) return false;

    const uint32_t bound_levels = bound.level_count ? bound.level_count : 1u;
    if (att.root_level < bound.root_level ||
        (att.root_level - bound.root_level) >= bound_levels) {
        return false;
    }

    if (!att.is_3d && !bound.is_3d) {
        const uint32_t att_layers = att.rt_layers ? att.rt_layers : 1u;
        const uint32_t bound_slices = bound.slice_count ? bound.slice_count : 1u;
        const uint64_t att_end = static_cast<uint64_t>(att.root_slice) + att_layers;
        const uint64_t bound_end = static_cast<uint64_t>(bound.root_slice) + bound_slices;
        if (att_end <= bound.root_slice || bound_end <= att.root_slice) {
            return false;
        }
    }
    return true;
}

/* Detects all read-only texture bindings in VS/FS/Object stages that alias any
 * enabled MRT color attachment 0..7.
 *
 * Rules:
 * 1. FBF zero-copy skip: fragment bindings whose aliased physical attachment is
 *    covered by `fbf_phys_mask` ([[color(n)]]) are NEVER snapshotted.
 * 2. Writable exclusion: any texture binding marked writable in its stage's
 *    `MrtWritableTexMask` is NEVER snapshotted (falls back to barrier).
 * 3. Unsupported targets (e.g. invalid layout / unsupported raw-copy BPE) are
 *    recorded in `skipped_unsupported_mask` without failing the draw.
 */
inline MrtDrawAliasResult mrt_detect_draw_aliases(
    const MrtColorAttachmentInfo attachments[kMrtMaxColorTargets],
    const MrtBoundTextureInfo *bindings,
    size_t binding_count,
    uint32_t fbf_phys_mask,
    const MrtWritableTexMask &vs_writable,
    const MrtWritableTexMask &fs_writable,
    const MrtWritableTexMask &obj_writable) {
    MrtDrawAliasResult out;
    if (!bindings || binding_count == 0u) return out;

    auto writable_for_stage = [&](MrtStage stage) -> const MrtWritableTexMask & {
        switch (stage) {
        case MrtStage::Vertex: return vs_writable;
        case MrtStage::Object: return obj_writable;
        case MrtStage::Fragment:
        default: return fs_writable;
        }
    };

    for (size_t bi = 0u; bi < binding_count; ++bi) {
        const MrtBoundTextureInfo &b = bindings[bi];
        if (b.slot >= kMrtMaxTexBindings || !b.root) continue;
        const bool is_writable = writable_for_stage(b.stage).is_writable(b.slot);

        for (uint32_t s = 0u; s < kMrtMaxColorTargets; ++s) {
            if (!mrt_texture_aliases_attachment(attachments[s], b)) continue;
            const uint32_t bit = 1u << s;
            if (is_writable) {
                out.skipped_writable_mask |= bit;
                break;
            }
            if (b.stage == MrtStage::Fragment && (fbf_phys_mask & bit) != 0u) {
                out.skipped_fbf_mask |= bit;
                break;
            }
            if (!attachments[s].snapshot_supported) {
                out.skipped_unsupported_mask |= bit;
                break;
            }
            out.aliases.push_back(
                {b.stage, b.slot, s, static_cast<uint32_t>(bi)});
            out.aliased_slot_mask |= bit;
            break;
        }
    }
    return out;
}

/* Per-draw input to the encoder-level snapshot/split planner. */
struct MrtDrawPlanInput {
    bool is_barrier = false;
    bool is_real_draw = false;
    uint32_t write_phys_mask = 0u;   /* physical MRT slots 0..7 written by this draw */
    uint32_t aliased_slot_mask = 0u; /* physical MRT slots 0..7 read via snapshot */
};

/* One GFX render-pass segment produced when an encoder needs mid-pass snapshots. */
struct MrtEncoderSegment {
    uint32_t draw_begin = 0u;
    uint32_t draw_end = 0u;      /* exclusive */
    bool is_first = false;       /* applies original loadActions + startSamples */
    bool is_last = false;        /* applies original storeActions + resolves + endSamples */
    uint32_t copy_after_mask = 0u; /* physical slots to compute-copy after this segment */
};

struct MrtEncoderPlan {
    bool has_snapshots = false;
    uint32_t all_snapshotted_slots = 0u; /* union of all physical slots leased for encoder */
    uint32_t pre_copy_mask = 0u;         /* physical slots to copy BEFORE segment 0 */
    std::vector<MrtEncoderSegment> segments;
    uint32_t total_copy_batches = 0u;
    uint32_t total_slot_copies = 0u;
};

/* Plans `[GFX prefix] -> [Compute snapshot copy] -> [GFX draw]` segments for one
 * render command encoder.
 *
 * Snapshot lifecycle per physical slot `s`:
 * - Initially `valid = 0`, `dirty = cleared_mask`.
 * - Before a draw aliasing `s`: `needs_copy = (!valid(s) || dirty(s))`.
 * - If `needs_copy`:
 *   - If no GFX work has executed yet in segment 0 AND `(need_copy & cleared_mask) == 0`,
 *     the copy runs in `pre_copy_mask` BEFORE segment 0 (avoiding an empty GFX prefix).
 *   - Otherwise, close the current GFX segment with `copy_after_mask = need_copy` and
 *     open the next GFX segment (which loads all attachments via MTLLoadActionLoad).
 *   - Mark `valid |= need_copy`, `dirty &= ~need_copy`.
 * - After a draw executes: `dirty |= draw.write_phys_mask` (so consecutive draws that
 *   do NOT write slot `s` reuse the existing snapshot with zero extra copies, while
 *   any draw that writes slot `s` forces a refresh before the next aliasing draw).
 * - On an explicit intra-pass barrier: `dirty |= color_enable_mask` so snapshots are
 *   never served stale across a barrier.
 */
inline MrtEncoderPlan mrt_plan_encoder_splits(uint32_t color_enable_mask,
                                              uint32_t cleared_color_mask,
                                              const MrtDrawPlanInput *draws,
                                              size_t draw_count) {
    MrtEncoderPlan plan;
    if (!draws || draw_count == 0u || color_enable_mask == 0u) return plan;

    uint32_t all_aliased = 0u;
    for (size_t i = 0u; i < draw_count; ++i) {
        all_aliased |= (draws[i].aliased_slot_mask & color_enable_mask);
    }
    if (all_aliased == 0u) {
        return plan;
    }

    plan.has_snapshots = true;
    plan.all_snapshotted_slots = all_aliased;

    uint32_t snapshot_valid_mask = 0u;
    uint32_t snapshot_dirty_mask = cleared_color_mask & color_enable_mask;
    uint32_t seg_begin = 0u;
    bool seg_has_prior_draws = false;
    bool emitted_any_segment = false;

    auto popcount8 = [](uint32_t m) -> uint32_t {
        uint32_t c = 0u;
        for (uint32_t b = 0u; b < kMrtMaxColorTargets; ++b) {
            if ((m & (1u << b)) != 0u) ++c;
        }
        return c;
    };

    for (size_t i = 0u; i < draw_count; ++i) {
        const MrtDrawPlanInput &d = draws[i];
        if (d.is_barrier) {
            snapshot_dirty_mask |= color_enable_mask;
            seg_has_prior_draws = true;
            continue;
        }

        const uint32_t aliased = d.aliased_slot_mask & color_enable_mask;
        const uint32_t need_copy = aliased & (~snapshot_valid_mask | snapshot_dirty_mask);
        if (need_copy != 0u) {
            const bool need_gfx_before_copy =
                emitted_any_segment || seg_has_prior_draws ||
                ((need_copy & cleared_color_mask) != 0u);
            if (!need_gfx_before_copy) {
                /* Safe to copy directly before segment 0 (no prior draw and target not cleared). */
                plan.pre_copy_mask |= need_copy;
                plan.total_copy_batches += 1u;
                plan.total_slot_copies += popcount8(need_copy);
            } else {
                MrtEncoderSegment seg;
                seg.draw_begin = seg_begin;
                seg.draw_end = static_cast<uint32_t>(i);
                seg.is_first = !emitted_any_segment;
                seg.is_last = false;
                seg.copy_after_mask = need_copy;
                plan.segments.push_back(seg);
                emitted_any_segment = true;
                seg_begin = static_cast<uint32_t>(i);
                seg_has_prior_draws = false;
                plan.total_copy_batches += 1u;
                plan.total_slot_copies += popcount8(need_copy);
            }
            snapshot_valid_mask |= need_copy;
            snapshot_dirty_mask &= ~need_copy;
        }

        if (d.is_real_draw) {
            seg_has_prior_draws = true;
            snapshot_dirty_mask |= (d.write_phys_mask & color_enable_mask);
        }
    }

    MrtEncoderSegment last_seg;
    last_seg.draw_begin = seg_begin;
    last_seg.draw_end = static_cast<uint32_t>(draw_count);
    last_seg.is_first = !emitted_any_segment;
    last_seg.is_last = true;
    last_seg.copy_after_mask = 0u;
    plan.segments.push_back(last_seg);
    return plan;
}

/* Subpass-coalescing gate: passes containing self-read snapshots must never
 * coalesce into a multi-pass GFX IB because compute copies split the ring. */
inline constexpr bool mrt_can_coalesce_render_pass(bool other_conditions_allow,
                                                   bool has_self_read_snapshots) {
    return other_conditions_allow && !has_self_read_snapshots;
}

/* When a read binding is redirected to a snapshot texture, exclude the original
 * target root from readRefs / hazard_read_keys so it does not trigger a spurious
 * intra-draw hazard split while keeping the target root in writeRefs. */
inline constexpr bool mrt_exclude_original_from_read_hazards(bool binding_uses_snapshot) {
    return binding_uses_snapshot;
}

/* Key for the bounded per-device transient snapshot texture pool. */
struct MrtSnapshotPoolKey {
    uint32_t pixel_format = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t depth = 1u;
    uint32_t mipmap_levels = 1u;
    uint32_t array_length = 1u;
    uint32_t sample_count = 1u;
    uint32_t texture_type = 0u;
    bool allow_dcc = false; /* Write-once snapshots default to non-DCC key semantics */

    bool operator==(const MrtSnapshotPoolKey &o) const {
        return pixel_format == o.pixel_format &&
               width == o.width &&
               height == o.height &&
               depth == o.depth &&
               mipmap_levels == o.mipmap_levels &&
               array_length == o.array_length &&
               sample_count == o.sample_count &&
               texture_type == o.texture_type &&
               allow_dcc == o.allow_dcc;
    }
};

/* Bounded LRU pool for transient MRT self-read snapshot textures.
 * Callers hold an external leaf mutex around acquire/release/drain and destroy
 * any entries returned in `out_dropped` AFTER releasing the mutex. */
template <typename Handle>
class MrtSnapshotPool {
public:
    struct Entry {
        MrtSnapshotPoolKey key{};
        uint64_t bytes = 0ull;
        Handle handle{};
    };

    explicit MrtSnapshotPool(uint32_t max_entries = kMrtSnapshotPoolMaxEntries,
                             uint64_t max_bytes = kMrtSnapshotPoolMaxBytes)
        : max_entries_(max_entries), max_bytes_(max_bytes) {}

    bool acquire(const MrtSnapshotPoolKey &key, Handle &out_handle) {
        /* Scan from back (MRU) to front (LRU). */
        for (size_t i = entries_.size(); i > 0u; --i) {
            const size_t idx = i - 1u;
            if (entries_[idx].key == key) {
                out_handle = std::move(entries_[idx].handle);
                total_bytes_ = (total_bytes_ >= entries_[idx].bytes)
                                   ? (total_bytes_ - entries_[idx].bytes)
                                   : 0ull;
                entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(idx));
                ++hits_;
                return true;
            }
        }
        ++misses_;
        return false;
    }

    void release(const MrtSnapshotPoolKey &key,
                 uint64_t bytes,
                 Handle handle,
                 bool confirmed,
                 std::vector<Handle> &out_dropped) {
        if (!confirmed || max_entries_ == 0u || bytes > max_bytes_) {
            out_dropped.push_back(std::move(handle));
            ++unconfirmed_or_oversized_drops_;
            return;
        }
        while (!entries_.empty() &&
               (entries_.size() >= max_entries_ || total_bytes_ + bytes > max_bytes_)) {
            total_bytes_ = (total_bytes_ >= entries_.front().bytes)
                               ? (total_bytes_ - entries_.front().bytes)
                               : 0ull;
            out_dropped.push_back(std::move(entries_.front().handle));
            entries_.erase(entries_.begin());
            ++evictions_;
        }
        total_bytes_ += bytes;
        entries_.push_back({key, bytes, std::move(handle)});
    }

    void drain(std::vector<Handle> &out_dropped) {
        for (auto &e : entries_) {
            out_dropped.push_back(std::move(e.handle));
        }
        entries_.clear();
        total_bytes_ = 0ull;
    }

    size_t size() const { return entries_.size(); }
    uint64_t total_bytes() const { return total_bytes_; }
    uint64_t hits() const { return hits_; }
    uint64_t misses() const { return misses_; }
    uint64_t evictions() const { return evictions_; }
    uint64_t unconfirmed_or_oversized_drops() const { return unconfirmed_or_oversized_drops_; }

private:
    uint32_t max_entries_;
    uint64_t max_bytes_;
    std::vector<Entry> entries_;
    uint64_t total_bytes_ = 0ull;
    uint64_t hits_ = 0ull;
    uint64_t misses_ = 0ull;
    uint64_t evictions_ = 0ull;
    uint64_t unconfirmed_or_oversized_drops_ = 0ull;
};

/* Helper: determines whether a single-slice snapshot of `(ct_level, ct_slice)`
 * suffices for all bindings aliasing attachment `s`, or whether a full-root
 * snapshot is needed (e.g. multi-mip/multi-slice/3D sampling). */
inline constexpr bool mrt_binding_fits_single_slice_snapshot(
    const MrtColorAttachmentInfo &att,
    const MrtBoundTextureInfo &bound) {
    if (att.is_3d || bound.is_3d) return false;
    const uint32_t att_layers = att.rt_layers ? att.rt_layers : 1u;
    const uint32_t bound_levels = bound.level_count ? bound.level_count : 1u;
    const uint32_t bound_slices = bound.slice_count ? bound.slice_count : 1u;
    return att_layers == 1u &&
           bound_levels == 1u &&
           bound_slices == 1u &&
           bound.root_level == att.root_level &&
           bound.root_slice == att.root_slice;
}

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_MRT_SELFREAD_PURE_H */
