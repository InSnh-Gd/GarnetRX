/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_render_arena.h - Pure C++ render hot-path arenas, flat pools,
 * stage-table version cache, and dirty-bit state tracker.
 *
 * Zero Objective-C / Darwin / Mesa runtime dependencies so all hot-path
 * invariants (zero heap alloc, zero BO alloc after warmup, exact PM4 dirty
 * state elision) run under Linux ASan + UBSan unit benchmarks.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_RENDER_ARENA_H
#define GARNET_METAL_NATIVE_GM_NATIVE_RENDER_ARENA_H

#include "gm_native_gfx_state.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <type_traits>
#include <utility>
#include <vector>

namespace gm::native {

/* The draws of one pass. Most passes have a few, and one in a frame has hundreds. Recycled pools are
 * handed out in no fixed order, so in time each of them would hold the memory of the large pass.
 * A list therefore keeps room for kFew entries only and borrows the rest from lists shared by the
 * process, of which as many exist as large passes were recorded at once. */
template <typename T>
class DrawList : public std::vector<T> {
    using Base = std::vector<T>;

public:
    static constexpr size_t kFew = 32u;
    static constexpr size_t kMany = 1024u;
    static constexpr size_t kMaxShared = 16u;

    DrawList() = default;
    DrawList(const DrawList &) = delete;
    DrawList &operator=(const DrawList &) = delete;
    ~DrawList() { clear(); }

    template <typename... Args>
    T &emplace_back(Args &&...args) {
        if (Base::size() == Base::capacity()) grow();
        return Base::emplace_back(std::forward<Args>(args)...);
    }
    void push_back(const T &value) { (void)emplace_back(value); }
    void push_back(T &&value) { (void)emplace_back(std::move(value)); }

    void clear() {
        Base::clear();
        if (Base::capacity() <= kFew) return;
        Shared &pool = shared();
        {
            std::lock_guard<std::mutex> lock(pool.mutex);
            if (Base::capacity() <= 4u * kMany && pool.idle.size() < kMaxShared)
                pool.idle.push_back(std::move(static_cast<Base &>(*this)));
        }
        Base().swap(*this);
        Base::swap(few_);
    }

    static size_t shared_count() {
        std::lock_guard<std::mutex> lock(shared().mutex);
        return shared().idle.size();
    }

private:
    struct Shared {
        std::mutex mutex;
        std::vector<Base> idle;
    };
    /* Never destroyed: encoders can outlive static destructors. */
    static Shared &shared() {
        static Shared *const pool = new Shared();
        return *pool;
    }

    void grow() {
        if (Base::capacity() == 0u) {
            if (few_.capacity() != 0u) Base::swap(few_);
            else Base::reserve(kFew);
            return;
        }
        if (Base::capacity() > kFew) return; /* std::vector doubles it */
        Base many;
        {
            std::lock_guard<std::mutex> lock(shared().mutex);
            if (!shared().idle.empty()) {
                many = std::move(shared().idle.back());
                shared().idle.pop_back();
            }
        }
        many.reserve(kMany);
        for (T &value : *this) many.push_back(std::move(value));
        Base::clear();
        few_ = std::move(static_cast<Base &>(*this));
        Base::operator=(std::move(many));
    }

    Base few_;
};

/* -------------------------------------------------------------------------
 * SmallInlineVec: zero-heap inline vector for <= N trivial elements, falling
 * back to std::vector while retaining capacity across clear().
 * ------------------------------------------------------------------------- */
template <typename T, size_t N>
class SmallInlineVec {
    static_assert(std::is_trivially_copyable_v<T>, "SmallInlineVec requires trivially copyable T");

public:
    SmallInlineVec() = default;
    SmallInlineVec(std::initializer_list<T> init) { assign(init.begin(), init.end()); }

    SmallInlineVec &operator=(std::initializer_list<T> init) {
        assign(init.begin(), init.end());
        return *this;
    }

    bool empty() const { return size() == 0u; }
    size_t size() const { return spilled_ ? overflow_.size() : count_; }

    T *data() { return spilled_ ? overflow_.data() : inline_.data(); }
    const T *data() const { return spilled_ ? overflow_.data() : inline_.data(); }

    T *begin() { return data(); }
    const T *begin() const { return data(); }
    T *end() { return data() + size(); }
    const T *end() const { return data() + size(); }

    T &operator[](size_t i) { return data()[i]; }
    const T &operator[](size_t i) const { return data()[i]; }

    void clear() {
        spilled_ = false;
        count_ = 0u;
        overflow_.clear();
    }

    void push_back(const T &val) {
        if (!spilled_) {
            if (count_ < N) {
                inline_[count_++] = val;
                return;
            }
            overflow_.clear();
            overflow_.reserve(N * 2u);
            overflow_.insert(overflow_.end(), inline_.data(), inline_.data() + count_);
            spilled_ = true;
        }
        overflow_.push_back(val);
    }

    template <typename Iter>
    void assign(Iter first, Iter last) {
        clear();
        const auto dist = static_cast<size_t>(std::distance(first, last));
        if (dist <= N) {
            for (Iter it = first; it != last; ++it) {
                inline_[count_++] = *it;
            }
        } else {
            spilled_ = true;
            overflow_.assign(first, last);
        }
    }

private:
    std::array<T, N> inline_{};
    size_t count_ = 0u;
    bool spilled_ = false;
    std::vector<T> overflow_;
};

/* -------------------------------------------------------------------------
 * RenderStageArena: chunked bump-ring for render stage tables and clear params.
 * Once pre-warmed to a pass's peak chunk count, reset_cursor() rewinds all
 * chunk offsets with zero BO allocations and zero heap allocations.
 * ------------------------------------------------------------------------- */
struct RenderArenaChunk {
    void    *cpu = nullptr;
    uint64_t gpu_va = 0ull;
    uint64_t capacity = 0ull;
    uint64_t offset = 0ull;
    uint64_t handle = 0ull;
    /* Stage tables grow from the end of the chunk at a fixed stride, so each slot knows which
     * parts its previous table wrote. */
    uint32_t tables = 0u;
    std::vector<uint32_t> table_dirty;
};

struct RenderArenaOps {
    void *ctx = nullptr;
    bool (*alloc_chunk)(void *ctx, uint64_t min_bytes, uint64_t align, RenderArenaChunk &out) = nullptr;
    void (*free_chunk)(void *ctx, RenderArenaChunk &chunk) = nullptr;
};

class RenderStageArena {
public:
    static constexpr uint64_t kDefaultChunkBytes = 64ull * 1024ull;
    static constexpr uint64_t kStageTableStride = 8192ull;
    static constexpr size_t   kPreReservedChunks = 16u;

    RenderStageArena() { chunks_.reserve(kPreReservedChunks); }

    void reset_cursor() {
        for (auto &c : chunks_) {
            c.offset = 0ull;
            c.tables = 0u;
        }
        active_idx_ = 0u;
    }

    bool alloc(uint64_t size_bytes,
               uint64_t align,
               const RenderArenaOps &ops,
               void *&out_cpu,
               uint64_t &out_va) {
        out_cpu = nullptr;
        out_va = 0ull;
        if (size_bytes == 0ull) {
            return false;
        }
        const uint64_t eff_align =
            (align > 1ull && (align & (align - 1ull)) == 0ull) ? align : 256ull;
        const uint64_t mask = eff_align - 1ull;

        /* Scan existing chunks starting at active_idx_ before growing. */
        for (size_t idx = active_idx_; idx < chunks_.size(); ++idx) {
            RenderArenaChunk &c = chunks_[idx];
            if (!c.cpu || c.gpu_va == 0ull || c.capacity < size_bytes ||
                c.offset > UINT64_MAX - mask) {
                continue;
            }
            const uint64_t aligned_off = (c.offset + mask) & ~mask;
            const uint64_t limit = c.capacity - c.tables * kStageTableStride;
            if (aligned_off <= limit && size_bytes <= limit - aligned_off) {
                c.offset = aligned_off + size_bytes;
                for (size_t s = c.table_dirty.size(); s-- > 0u;) {
                    if (c.capacity - (s + 1u) * kStageTableStride >= c.offset) break;
                    c.table_dirty[s] = UINT32_MAX;
                }
                active_idx_ = idx;
                out_cpu = static_cast<uint8_t *>(c.cpu) + aligned_off;
                out_va = c.gpu_va + aligned_off;
                ++allocs_served_;
                return true;
            }
        }

        if (!ops.alloc_chunk) {
            return false;
        }
        const uint64_t req = std::max<uint64_t>(kDefaultChunkBytes, size_bytes + eff_align);
        RenderArenaChunk fresh{};
        if (!ops.alloc_chunk(ops.ctx, req, eff_align, fresh) ||
            !fresh.cpu || fresh.gpu_va == 0ull || fresh.capacity < size_bytes) {
            if (ops.free_chunk && fresh.gpu_va != 0ull) {
                ops.free_chunk(ops.ctx, fresh);
            }
            return false;
        }
        fresh.offset = size_bytes;
        chunks_.push_back(fresh);
        active_idx_ = chunks_.size() - 1u;
        ++bo_alloc_calls_;
        ++allocs_served_;
        out_cpu = fresh.cpu;
        out_va = fresh.gpu_va;
        return true;
    }

    /* One stage table. `*out_dirty` names the texture blocks of this memory that may not be zero;
     * the writer clears those and stores the mask of the blocks it filled. */
    bool alloc_table(const RenderArenaOps &ops, void *&out_cpu, uint64_t &out_va, uint32_t *&out_dirty) {
        out_dirty = nullptr;
        for (int attempt = 0; attempt < 2; ++attempt) {
            for (size_t idx = active_idx_; idx < chunks_.size(); ++idx) {
                RenderArenaChunk &c = chunks_[idx];
                const uint64_t used = (c.tables + 1ull) * kStageTableStride;
                if (!c.cpu || c.gpu_va == 0ull || (c.capacity & 255ull) != 0ull ||
                    used > c.capacity || c.offset > c.capacity - used)
                    continue;
                if (c.tables >= c.table_dirty.size()) c.table_dirty.push_back(UINT32_MAX);
                out_dirty = &c.table_dirty[c.tables++];
                out_cpu = static_cast<uint8_t *>(c.cpu) + (c.capacity - used);
                out_va = c.gpu_va + (c.capacity - used);
                active_idx_ = idx;
                ++allocs_served_;
                return true;
            }
            /* Grow through alloc() and give the space back. */
            void *cpu = nullptr;
            uint64_t va = 0ull;
            if (attempt != 0 || !alloc(kStageTableStride, 256ull, ops, cpu, va)) return false;
            chunks_[active_idx_].offset -= kStageTableStride;
        }
        return false;
    }

    void destroy(const RenderArenaOps &ops) {
        if (ops.free_chunk) {
            for (auto &c : chunks_) {
                if (c.gpu_va != 0ull) {
                    ops.free_chunk(ops.ctx, c);
                }
            }
        }
        chunks_.clear();
        active_idx_ = 0u;
    }

    void trim_to_first_chunk() {
        if (chunks_.size() > 1u) {
            chunks_.resize(1u);
        }
        reset_cursor();
    }

    size_t chunk_count() const { return chunks_.size(); }
    uint64_t bo_alloc_calls() const { return bo_alloc_calls_; }
    uint64_t allocs_served() const { return allocs_served_; }

private:
    std::vector<RenderArenaChunk> chunks_;
    size_t active_idx_ = 0u;
    uint64_t bo_alloc_calls_ = 0ull;
    uint64_t allocs_served_ = 0ull;
};

/* -------------------------------------------------------------------------
 * One texture a render pass writes or reads, for the decision whether the next pass
 * may join the same submission.
 * ------------------------------------------------------------------------- */
struct RenderPassHazardRef {
    const void *root = nullptr;
    uint64_t surface_key = 0ull;  /* IOSurface and plane, 0 for none */
    bool plain_private = false;   /* the runner orders repeated writes inside one IB */
};

/* True when `next` must not join a submission that contains `prev`: both write the same shared
 * surface or depth memory, or they reach one IOSurface through different textures. A read of the
 * exact texture written before stays in the submission behind a barrier. */
inline bool render_passes_need_split(const std::vector<RenderPassHazardRef> &prev_writes,
                                     const std::vector<RenderPassHazardRef> &prev_reads,
                                     const std::vector<RenderPassHazardRef> &next_writes,
                                     const std::vector<RenderPassHazardRef> &next_reads) {
    for (const auto &w : prev_writes) {
        for (const auto &n : next_writes) {
            if (w.root == n.root && !w.plain_private) return true;
            if (w.surface_key != 0ull && w.surface_key == n.surface_key) return true;
        }
        if (w.surface_key == 0ull) continue;
        for (const auto &r : next_reads)
            if (w.surface_key == r.surface_key && w.root != r.root) return true;
    }
    for (const auto &n : next_writes) {
        if (n.surface_key == 0ull) continue;
        for (const auto &r : prev_reads)
            if (n.surface_key == r.surface_key && n.root != r.root) return true;
    }
    return false;
}

/* -------------------------------------------------------------------------
 * StageTableReuseCache: per-stage VA memoization keyed by (pipeline, version, amp_id).
 * ------------------------------------------------------------------------- */
/* Draw state written into a stage table besides its bindings. */
using StageTableState = std::array<uint32_t, 5>;

struct StageTableReuseCache {
    uint64_t pipeline_key = 0ull;
    uint64_t binding_ver = 0ull;
    uint64_t stage_table_va = 0ull;
    uint32_t amp_id = 0u;
    bool valid = false;
    StageTableState state{};

    bool can_reuse(uint64_t cur_pipeline, uint64_t cur_ver, uint32_t cur_amp_id = 0u,
                   const StageTableState &cur_state = {}) const {
        return valid && pipeline_key == cur_pipeline && binding_ver == cur_ver &&
               amp_id == cur_amp_id && state == cur_state;
    }

    void record(uint64_t cur_pipeline, uint64_t cur_ver, uint64_t va, uint32_t cur_amp_id = 0u,
                const StageTableState &cur_state = {}) {
        state = cur_state;
        valid = (va != 0ull);
        pipeline_key = cur_pipeline;
        binding_ver = cur_ver;
        stage_table_va = va;
        amp_id = cur_amp_id;
    }

    void reset() {
        valid = false;
        pipeline_key = 0ull;
        binding_ver = 0ull;
        stage_table_va = 0ull;
        amp_id = 0u;
        state = {};
    }
};

/* -------------------------------------------------------------------------
 * FlatSlicePool: contiguous capacity-retaining pool replacing per-draw vectors.
 * ------------------------------------------------------------------------- */
struct RenderSliceRange {
    uint32_t offset = 0u;
    uint32_t count = 0u;
};

template <typename T>
class FlatSlicePool {
public:
    void reserve(size_t n) { items_.reserve(n); }
    void clear() { items_.clear(); }
    size_t size() const { return items_.size(); }
    size_t capacity() const { return items_.capacity(); }

    RenderSliceRange begin_slice() const {
        return {static_cast<uint32_t>(items_.size()), 0u};
    }

    void push(const T &v, RenderSliceRange &range) {
        items_.push_back(v);
        ++range.count;
    }

    template <typename U>
    void push(U &&v, RenderSliceRange &range) {
        items_.push_back(std::forward<U>(v));
        ++range.count;
    }

    const T *slice_data(const RenderSliceRange &range) const {
        if (range.count == 0u || range.offset >= items_.size()) {
            return nullptr;
        }
        return items_.data() + range.offset;
    }

    uint32_t slice_count(const RenderSliceRange &range) const {
        if (range.offset > items_.size()) {
            return 0u;
        }
        const size_t avail = items_.size() - range.offset;
        return static_cast<uint32_t>(std::min<size_t>(range.count, avail));
    }

    /* Returns what to add to the offset of a slice of `other` so that it names the copy. */
    uint32_t append(const FlatSlicePool &other) {
        const uint32_t base = static_cast<uint32_t>(items_.size());
        items_.insert(items_.end(), other.items_.begin(), other.items_.end());
        return base;
    }

private:
    std::vector<T> items_;
};

/* Records that keep their address until clear(), so that draws can share one. */
template <typename T, size_t kPerChunk = 16u>
class StablePool {
public:
    T &next() {
        if (used_ == chunks_.size() * kPerChunk) chunks_.push_back(std::make_unique<Chunk>());
        T &record = (*chunks_[used_ / kPerChunk])[used_ % kPerChunk];
        ++used_;
        record = T{};
        return record;
    }

    /* Takes over the records of `other`; pointers to them stay valid. */
    void adopt(StablePool &other) {
        const size_t taken = other.chunks_.size();
        chunks_.insert(chunks_.begin(), std::make_move_iterator(other.chunks_.begin()),
                       std::make_move_iterator(other.chunks_.end()));
        used_ += taken * kPerChunk;
        other.chunks_.clear();
        other.used_ = 0u;
    }

    void clear() {
        used_ = 0u;
        if (chunks_.size() > kKeepChunks) chunks_.resize(kKeepChunks);
    }

    size_t size() const { return used_; }
    size_t chunk_count() const { return chunks_.size(); }

    static constexpr size_t kKeepChunks = 4u;

private:
    using Chunk = std::array<T, kPerChunk>;
    std::vector<std::unique_ptr<Chunk>> chunks_;
    size_t used_ = 0u;
};

/* -------------------------------------------------------------------------
 * RenderDirtyStateTracker: bitmask-keyed state elision across draws.
 * Eliminates redundant baked_pso_pm4, blend, raster, viewport, scissor, and
 * set_depth_stencil_state (HiZ FULL_REZ CP_COND_EXEC) emission.
 * ------------------------------------------------------------------------- */
enum RenderDirtyBits : uint32_t {
    kRenderDirtyPipeline      = 1u << 0,
    kRenderDirtyViewport      = 1u << 1,
    kRenderDirtyScissor       = 1u << 2,
    kRenderDirtyRaster        = 1u << 3,
    kRenderDirtyDepthStencil  = 1u << 4,
    kRenderDirtyBlendConst    = 1u << 5,
    kRenderDirtyColorBlends   = 1u << 6,
    kRenderDirtyStageTableVs  = 1u << 7,
    kRenderDirtyStageTableFs  = 1u << 8,
    kRenderDirtyStageTableObj = 1u << 9,
};

inline bool viewport_equal(const gm_native_gfx_viewport_t &a,
                           const gm_native_gfx_viewport_t &b) {
    return a.origin_x == b.origin_x && a.origin_y == b.origin_y &&
           a.width == b.width && a.height == b.height &&
           a.znear == b.znear && a.zfar == b.zfar &&
           a.y_flip == b.y_flip;
}

inline bool scissor_equal(const gm_native_gfx_scissor_t &a,
                          const gm_native_gfx_scissor_t &b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

inline bool raster_equal(const gm_native_gfx_raster_state_t &a,
                         const gm_native_gfx_raster_state_t &b) {
    return a.front_face == b.front_face &&
           a.cull_mode == b.cull_mode &&
           a.fill_mode == b.fill_mode &&
           a.depth_clip_mode == b.depth_clip_mode &&
           a.provoking_vertex == b.provoking_vertex &&
           a.y_flip == b.y_flip &&
           a.rasterizer_discard == b.rasterizer_discard &&
           a.point_sprite_enable == b.point_sprite_enable &&
           a.vs_writes_point_size == b.vs_writes_point_size &&
           a.vs_writes_vrs_rate == b.vs_writes_vrs_rate &&
           a.linked_vs_out_cntl == b.linked_vs_out_cntl &&
           a.clip_distance_mask == b.clip_distance_mask &&
           a.cull_distance_mask == b.cull_distance_mask &&
           a.point_size_px == b.point_size_px &&
           a.point_size_min_px == b.point_size_min_px &&
           a.point_size_max_px == b.point_size_max_px &&
           a.line_width_px == b.line_width_px &&
           a.line_diamond_exit == b.line_diamond_exit &&
           a.depth_bias_enable == b.depth_bias_enable &&
           a.depth_bias_constant == b.depth_bias_constant &&
           a.depth_bias_slope == b.depth_bias_slope &&
           a.depth_bias_clamp == b.depth_bias_clamp &&
           a.depth_bias_unorm16 == b.depth_bias_unorm16 &&
           a.split_fill_mode == b.split_fill_mode &&
           a.fill_mode_back == b.fill_mode_back &&
           a.viewport_transform_disabled == b.viewport_transform_disabled;
}

inline bool stencil_face_equal(const gm_native_gfx_stencil_face_t &a,
                               const gm_native_gfx_stencil_face_t &b) {
    return a.compare_func == b.compare_func &&
           a.fail_op == b.fail_op &&
           a.depth_fail_op == b.depth_fail_op &&
           a.pass_op == b.pass_op &&
           a.read_mask == b.read_mask &&
           a.write_mask == b.write_mask &&
           a.ref_value == b.ref_value;
}

inline bool depth_stencil_equal(const gm_native_gfx_depth_stencil_state_t &a,
                                const gm_native_gfx_depth_stencil_state_t &b) {
    return a.depth_test_enable == b.depth_test_enable &&
           a.depth_write_enable == b.depth_write_enable &&
           a.depth_compare_func == b.depth_compare_func &&
           a.stencil_enable == b.stencil_enable &&
           stencil_face_equal(a.front_stencil, b.front_stencil) &&
           stencil_face_equal(a.back_stencil, b.back_stencil) &&
           a.ps_exports_depth == b.ps_exports_depth &&
           a.ps_exports_stencil == b.ps_exports_stencil &&
           a.ps_uses_discard == b.ps_uses_discard &&
           a.ps_exports_sample_mask == b.ps_exports_sample_mask &&
           a.ps_writes_memory == b.ps_writes_memory &&
           a.ps_early_fragment_tests == b.ps_early_fragment_tests &&
           a.ps_ordered == b.ps_ordered &&
           a.ps_ordered_per_sample == b.ps_ordered_per_sample &&
           a.ps_log2_samples == b.ps_log2_samples &&
           a.alpha_to_coverage == b.alpha_to_coverage &&
           a.alpha_to_one == b.alpha_to_one &&
           a.depth_bounds_enable == b.depth_bounds_enable &&
           a.depth_bounds_min == b.depth_bounds_min &&
           a.depth_bounds_max == b.depth_bounds_max &&
           a.raster_op == b.raster_op &&
           a.samples_off == b.samples_off &&
           a.early_z_enable == b.early_z_enable &&
           a.db_shader_control == b.db_shader_control;
}

inline bool blend_state_equal(const gm_native_gfx_blend_state_t &a,
                              const gm_native_gfx_blend_state_t &b) {
    return a.blend_enable == b.blend_enable &&
           a.src_rgb == b.src_rgb &&
           a.dst_rgb == b.dst_rgb &&
           a.op_rgb == b.op_rgb &&
           a.src_alpha == b.src_alpha &&
           a.dst_alpha == b.dst_alpha &&
           a.op_alpha == b.op_alpha &&
           a.write_mask == b.write_mask;
}

inline bool color_blends_equal(const gm_native_gfx_blend_state_t *a,
                               const gm_native_gfx_blend_state_t *b,
                               uint32_t enable_mask) {
    for (uint32_t i = 0u; i < GM_NATIVE_MAX_COLOR_TARGETS; ++i) {
        if ((enable_mask & (1u << i)) != 0u && !blend_state_equal(a[i], b[i])) {
            return false;
        }
    }
    return true;
}

class RenderDirtyStateTracker {
public:
    void reset() { initialized_ = false; }

    void seed_initial(uint64_t pipeline_key,
                      const gm_native_gfx_viewport_t &vp,
                      const gm_native_gfx_scissor_t &sc,
                      const gm_native_gfx_raster_state_t &rs,
                      const gm_native_gfx_depth_stencil_state_t &ds,
                      uint32_t color_enable_mask,
                      const gm_native_gfx_blend_state_t blends[GM_NATIVE_MAX_COLOR_TARGETS]) {
        initialized_ = true;
        pipeline_key_ = pipeline_key;
        vp_ = vp;
        sc_ = sc;
        rs_ = rs;
        ds_ = ds;
        color_mask_ = color_enable_mask;
        for (uint32_t i = 0u; i < GM_NATIVE_MAX_COLOR_TARGETS; ++i) {
            blends_[i] = blends[i];
        }
        has_blend_const_ = false;
        for (float &c : blend_const_) c = 0.0f;
        vs_stage_key_ = 0ull;
        fs_stage_key_ = 0ull;
        obj_stage_key_ = 0ull;
    }

    uint32_t diff_draw(uint64_t pipeline_key,
                       const gm_native_gfx_viewport_t &vp,
                       const gm_native_gfx_scissor_t &sc,
                       const gm_native_gfx_raster_state_t &rs,
                       const gm_native_gfx_depth_stencil_state_t &ds,
                       bool has_blend_const,
                       const float blend_const[4],
                       uint32_t color_enable_mask,
                       const gm_native_gfx_blend_state_t blends[GM_NATIVE_MAX_COLOR_TARGETS],
                       uint64_t vs_st_va = 0ull,
                       uint64_t fs_st_va = 0ull,
                       uint64_t obj_st_va = 0ull) {
        if (!initialized_) {
            seed_initial(pipeline_key, vp, sc, rs, ds, color_enable_mask, blends);
            if (has_blend_const) {
                has_blend_const_ = true;
                for (uint32_t i = 0u; i < 4u; ++i) blend_const_[i] = blend_const[i];
            }
            vs_stage_key_ = vs_st_va;
            fs_stage_key_ = fs_st_va;
            obj_stage_key_ = obj_st_va;
            return kRenderDirtyPipeline | kRenderDirtyViewport | kRenderDirtyScissor |
                   kRenderDirtyRaster | kRenderDirtyDepthStencil |
                   (has_blend_const ? kRenderDirtyBlendConst : 0u) |
                   (color_enable_mask ? kRenderDirtyColorBlends : 0u) |
                   (vs_st_va ? kRenderDirtyStageTableVs : 0u) |
                   (fs_st_va ? kRenderDirtyStageTableFs : 0u) |
                   (obj_st_va ? kRenderDirtyStageTableObj : 0u);
        }

        uint32_t dirty = 0u;
        if (pipeline_key != pipeline_key_) {
            dirty |= kRenderDirtyPipeline;
            pipeline_key_ = pipeline_key;
        }
        if (!viewport_equal(vp, vp_)) {
            dirty |= kRenderDirtyViewport;
            vp_ = vp;
        }
        if (!scissor_equal(sc, sc_)) {
            dirty |= kRenderDirtyScissor;
            sc_ = sc;
        }
        if (!raster_equal(rs, rs_)) {
            dirty |= kRenderDirtyRaster;
            rs_ = rs;
        }
        if (!depth_stencil_equal(ds, ds_)) {
            dirty |= kRenderDirtyDepthStencil;
            ds_ = ds;
        }
        if (has_blend_const &&
            (!has_blend_const_ ||
             blend_const[0] != blend_const_[0] || blend_const[1] != blend_const_[1] ||
             blend_const[2] != blend_const_[2] || blend_const[3] != blend_const_[3])) {
            dirty |= kRenderDirtyBlendConst;
            has_blend_const_ = true;
            for (uint32_t i = 0u; i < 4u; ++i) blend_const_[i] = blend_const[i];
        }
        if (color_enable_mask != 0u &&
            (color_enable_mask != color_mask_ ||
             !color_blends_equal(blends, blends_, color_enable_mask))) {
            dirty |= kRenderDirtyColorBlends;
            color_mask_ = color_enable_mask;
            for (uint32_t i = 0u; i < GM_NATIVE_MAX_COLOR_TARGETS; ++i) {
                blends_[i] = blends[i];
            }
        }
        if (vs_st_va != vs_stage_key_) {
            dirty |= kRenderDirtyStageTableVs;
            vs_stage_key_ = vs_st_va;
        }
        if (fs_st_va != fs_stage_key_) {
            dirty |= kRenderDirtyStageTableFs;
            fs_stage_key_ = fs_st_va;
        }
        if (obj_st_va != obj_stage_key_) {
            dirty |= kRenderDirtyStageTableObj;
            obj_stage_key_ = obj_st_va;
        }
        return dirty;
    }

private:
    bool initialized_ = false;
    uint64_t pipeline_key_ = 0ull;
    gm_native_gfx_viewport_t vp_{};
    gm_native_gfx_scissor_t sc_{};
    gm_native_gfx_raster_state_t rs_{};
    gm_native_gfx_depth_stencil_state_t ds_{};
    bool has_blend_const_ = false;
    float blend_const_[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    uint32_t color_mask_ = 0u;
    gm_native_gfx_blend_state_t blends_[GM_NATIVE_MAX_COLOR_TARGETS]{};
    uint64_t vs_stage_key_ = 0ull;
    uint64_t fs_stage_key_ = 0ull;
    uint64_t obj_stage_key_ = 0ull;
};

/* -------------------------------------------------------------------------
 * AsyncRenderArenaLeasePool: isolates per-pass RenderStageArena BO ownership
 * across concurrent in-flight async command buffers. Retired leases reset and
 * recycle with zero BO churn; unconfirmed leases are quarantined permanently
 * to guarantee zero UAF on timeout or device-lost recovery.
 * Caller holds the owning device lock (e.g. core->gfxMutex).
 * ------------------------------------------------------------------------- */
template <typename BoType>
struct AsyncRenderArenaLease {
    RenderStageArena    arena;
    std::vector<BoType> bos;
    bool                in_flight = false;
    bool                quarantined = false;
};

template <typename BoType>
class AsyncRenderArenaLeasePool {
public:
    using Lease = AsyncRenderArenaLease<BoType>;
    /* 64 KiB each. A lease that is freed costs a new buffer and a full clear of its tables, so the
     * pool keeps as many as were in flight at once lately. */
    static constexpr size_t kMinIdleLeases = 256u;
    static constexpr size_t kMaxIdleLeases = 1024u;
    static constexpr uint32_t kPeakWindow = 4096u; /* passes */

    std::shared_ptr<Lease> acquire() {
        std::shared_ptr<Lease> lease;
        if (!idle_.empty()) {
            lease = std::move(idle_.back());
            idle_.pop_back();
            lease->arena.reset_cursor();
        } else {
            lease = std::make_shared<Lease>();
        }
        lease->in_flight = true;
        lease->quarantined = false;
        ++in_flight_count_;
        if (++window_uses_ > kPeakWindow) {
            last_peak_ = window_peak_;
            window_peak_ = 0u;
            window_uses_ = 1u;
        }
        window_peak_ = std::max(window_peak_, in_flight_count_);
        return lease;
    }

    /* Leases worth keeping, idle and in flight together. */
    size_t keep_count() const {
        return std::clamp(std::max(window_peak_, last_peak_), kMinIdleLeases, kMaxIdleLeases);
    }

    template <typename FreeFn>
    void release(std::shared_ptr<Lease> &lease, bool confirmed_retired, FreeFn &&free_bo) {
        if (!lease || !lease->in_flight) {
            return;
        }
        lease->in_flight = false;
        if (in_flight_count_ > 0u) {
            --in_flight_count_;
        }
        if (confirmed_retired) {
            /* Trim any multi-chunk burst down to the primary chunk so one large pass
             * does not permanently pin extra BOs on an idle lease. */
            if (lease->bos.size() > 1u) {
                for (size_t i = 1u; i < lease->bos.size(); ++i) {
                    free_bo(lease->bos[i]);
                }
                lease->bos.resize(1u);
                lease->arena.trim_to_first_chunk();
            } else {
                lease->arena.reset_cursor();
            }
            if (idle_.size() + in_flight_count_ >= keep_count()) {
                for (auto &bo : lease->bos) {
                    free_bo(bo);
                }
                lease->bos.clear();
                lease->arena.destroy({});
                lease.reset();
            } else {
                idle_.push_back(std::move(lease));
            }
        } else {
            lease->quarantined = true;
            quarantined_.push_back(std::move(lease));
        }
    }

    void release(std::shared_ptr<Lease> &lease, bool confirmed_retired) {
        if (!lease || !lease->in_flight) {
            return;
        }
        lease->in_flight = false;
        if (in_flight_count_ > 0u) {
            --in_flight_count_;
        }
        if (confirmed_retired) {
            lease->arena.reset_cursor();
            idle_.push_back(std::move(lease));
        } else {
            lease->quarantined = true;
            quarantined_.push_back(std::move(lease));
        }
    }

    template <typename FreeFn>
    void destroy_idle(FreeFn &&free_bo) {
        for (auto &lease : idle_) {
            if (!lease) continue;
            for (auto &bo : lease->bos) {
                free_bo(bo);
            }
            lease->bos.clear();
            lease->arena.reset_cursor();
        }
        idle_.clear();
    }

    size_t idle_count() const { return idle_.size(); }
    size_t in_flight_count() const { return in_flight_count_; }
    size_t quarantined_count() const { return quarantined_.size(); }

    uint64_t total_bo_allocs() const {
        uint64_t total = 0ull;
        for (const auto &l : idle_) {
            if (l) total += l->arena.bo_alloc_calls();
        }
        for (const auto &l : quarantined_) {
            if (l) total += l->arena.bo_alloc_calls();
        }
        return total;
    }

private:
    std::vector<std::shared_ptr<Lease>> idle_;
    std::vector<std::shared_ptr<Lease>> quarantined_;
    size_t in_flight_count_ = 0u;
    size_t window_peak_ = 0u;
    size_t last_peak_ = 0u;
    uint32_t window_uses_ = 0u;
};

/* Avoid racing CPU linear clears against in-flight GPU work when async render
 * or pending GPU timeline waits are active for the pass. */
inline bool native_render_allow_cpu_linear_clear(bool allow_async_render,
                                                 size_t pending_timeline_waits,
                                                 bool has_cpu_ptr,
                                                 bool is_linear,
                                                 uint32_t sample_count) {
    return !allow_async_render && pending_timeline_waits == 0u &&
           has_cpu_ptr && is_linear && sample_count == 1u;
}

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_RENDER_ARENA_H */
