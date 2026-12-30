/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_managed_lifecycle.h - Pure-native MTLStorageModeManaged dual-copy
 * lifecycle state machine: GTT shadow + Private VRAM promotion/demotion,
 * 85%/70% VRAM hysteresis, disjoint dirty-range coalescing, and 6 BDA-pin sites.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_MANAGED_LIFECYCLE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_MANAGED_LIFECYCLE_H

#include <cstdint>
#include <array>

namespace gm::native {

inline constexpr const char *kManagedDualCopyEnvVar      = "GARNET_NATIVE_MANAGED_DUALCOPY";
inline constexpr uint64_t    kManagedDualCopyMinBytes    = 64ull * 1024ull; /* 64 KiB */
inline constexpr uint64_t    kManagedDualCopyMaxBytes    = 1024ull * 1024ull * 1024ull; /* 1 GiB GTT shadow BO cap */
inline constexpr uint64_t    kManagedWcFastUploadMaxBytes = 64ull * 1024ull; /* 64 KiB WC BAR0 fast path */

inline bool managed_dualcopy_length_eligible(uint64_t length, uint64_t gtt_max_bo = kManagedDualCopyMaxBytes) {
    const uint64_t cap = (gtt_max_bo > 0ull && gtt_max_bo < kManagedDualCopyMaxBytes)
                             ? gtt_max_bo
                             : kManagedDualCopyMaxBytes;
    return length >= kManagedDualCopyMinBytes && length <= cap;
}
inline constexpr uint32_t    kManagedVramDemoteHighPct   = 85u;
inline constexpr uint32_t    kManagedVramDemoteLowPct    = 70u;
inline constexpr uint32_t    kManagedAdaptivePromoteReads = 2u;
inline constexpr uint32_t    kManagedStreamDirtyThreshold = 4u;
inline constexpr uint32_t    kManagedMaxDirtyRanges       = 16u;

/* Default-ON gate for pure-native Managed dual-copy:
 * - Enabled by default for non-WindowServer processes (opt-out via GARNET_NATIVE_MANAGED_DUALCOPY=0).
 * - WindowServer always false (uses GTT/IOSurface paths directly). */
bool native_managed_dualcopy_ready(bool is_windowserver, const char *env_override);

inline bool managed_wants_wc_fast_upload(uint64_t byte_len, bool has_shadow_cpu, bool has_vram_cpu) {
    return has_shadow_cpu && has_vram_cpu && byte_len > 0ull && byte_len <= kManagedWcFastUploadMaxBytes;
}

/* Remembers which buffers of a batch were already checked, and for what access. Dispatches mostly
 * reuse a few buffers, and each check takes several locks. A full table only costs repeated checks. */
class ManagedUseMemo {
public:
    enum class Use : uint8_t { None = 0u, Read, Write, Unmanaged };

    Use seen(const void *buf) const {
        for (uint32_t i = 0u; i < count_; ++i)
            if (entries_[i].buf == buf) return entries_[i].use;
        return Use::None;
    }
    void record(const void *buf, Use use) {
        for (uint32_t i = 0u; i < count_; ++i) {
            if (entries_[i].buf != buf) continue;
            entries_[i].use = use;
            return;
        }
        if (count_ < entries_.size()) entries_[count_++] = {buf, use};
        else entries_[next_++ % entries_.size()] = {buf, use};
    }
    /* A readback takes the "written by the GPU" mark away: later writes must set it again. */
    void clear() { count_ = next_ = 0u; }

private:
    struct Entry {
        const void *buf = nullptr;
        Use use = Use::None;
    };
    std::array<Entry, 16u> entries_{};
    uint32_t count_ = 0u, next_ = 0u;
};

/* All 6 BDA-pin sites where a buffer's GPU virtual address is exposed to shaders
 * or hardware command streams and MUST NEVER migrate across shadow <-> VRAM. */
enum class BdaPinSite : uint8_t {
    GpuAddressQuery       = 0u, /* -[MTLBuffer gpuAddress] */
    ArgumentBuffer        = 1u, /* MTLArgumentEncoder / Tier-2 argbuf binding */
    RtAccelAndSidecar     = 2u, /* MTLAccelerationStructure / BLAS / TLAS / RT sidecar */
    FunctionTable         = 3u, /* MTLVisibleFunctionTable / MTLIntersectionFunctionTable */
    IndirectCommandBuffer = 4u, /* MTLIndirectCommandBuffer command/arg buffer */
    HeapOrAliased         = 5u, /* MTLHeap suballocation / aliased resource */
};

inline constexpr uint32_t bda_pin_bit(BdaPinSite site) {
    return 1u << static_cast<uint32_t>(site);
}

/* Device-wide 85% / 70% VRAM hysteresis tracker to prevent promotion/demotion thrashing. */
struct ManagedVramHysteresis {
    bool in_demotion_wave = false;

    bool update(uint32_t vram_used_pct) {
        if (!in_demotion_wave) {
            if (vram_used_pct >= kManagedVramDemoteHighPct) {
                in_demotion_wave = true;
            }
        } else {
            if (vram_used_pct <= kManagedVramDemoteLowPct) {
                in_demotion_wave = false;
            }
        }
        return in_demotion_wave;
    }
};

struct NativeManagedBufferState {
    struct DirtyRange {
        uint64_t offset = 0ull;
        uint64_t length = 0ull;
    };

    uint64_t logical_length            = 0ull;
    uint64_t shadow_gpu_va             = 0ull;
    uint64_t vram_gpu_va               = 0ull;
    uint32_t bda_pin_mask              = 0u;
    uint32_t consecutive_dirty_uploads = 0u;
    uint32_t gpu_read_count            = 0u;
    std::array<DirtyRange, kManagedMaxDirtyRanges> dirty_ranges = {};
    uint32_t dirty_range_count         = 0u;
    std::array<DirtyRange, kManagedMaxDirtyRanges> gpu_dirty_ranges = {};
    uint32_t gpu_dirty_range_count     = 0u;
    bool     gpu_dirty_full            = false;
    bool     dual_copy_enabled         = false;
    bool     full_bar                  = false;
    bool     vram_resident             = false;
    bool     has_cpu_dirty             = false;
    bool     streaming_demoted         = false;
    bool     gpu_written               = false;
    bool     gpu_va_bound              = false;
    bool     needs_gl2_inv             = false;

    /* Upload running on the GPU. Its own queue orders later work behind it; others have to wait. */
    const void *async_owner            = nullptr;
    std::array<DirtyRange, kManagedMaxDirtyRanges> async_ranges = {};
    uint32_t async_range_count         = 0u; /* taken, not submitted yet */
    uint64_t async_compute_seq         = 0ull;
    uint64_t async_sdma_seq            = 0ull;
    uint64_t async_timeline_value      = 0ull; /* on the owner's queue timeline, 0 = no signal */
    const void *last_queue             = nullptr;
    bool     multi_queue               = false; /* sticky */

    void init(uint64_t length_bytes,
              uint64_t shadow_va,
              bool is_full_bar,
              bool enable_dual_copy);

    bool is_bda_pinned() const { return bda_pin_mask != 0u; }
    bool has_bda_pin(BdaPinSite site) const { return (bda_pin_mask & bda_pin_bit(site)) != 0u; }
    uint64_t active_gpu_va() const { return vram_resident ? vram_gpu_va : shadow_gpu_va; }

    /* Full-BAR non-WS eager creation-time VRAM promotion (>= 64 KiB + headroom). */
    bool wants_eager_vram_promotion(bool has_vram_headroom) const;

    /* Attach Private VRAM copy (fails closed if already BDA-pinned or invalid VA). */
    bool attach_vram(uint64_t vram_va);

    /* Lock active_gpu_va() forever at one of the 6 BDA-pin sites. */
    void pin_bda(BdaPinSite site);

    /* A command stream has captured active_gpu_va(); keep that VA stable for
     * the lifetime of the resource rather than migrating it mid-pass. */
    void mark_gpu_va_bound() { gpu_va_bound = true; }

    /* Insert [offset, offset + length) into the sorted coalesced dirty ranges. */
    void record_cpu_dirty_range(uint64_t offset, uint64_t length);

    /* Consume pending CPU->VRAM upload ranges before GPU submission. */
    bool consume_upload_ranges(DirtyRange *out_ranges,
                               uint32_t out_capacity,
                               uint32_t &out_count);

    /* Takes the pending ranges for a GPU copy submitted by `owner`. Refuses while another owner's
     * upload, or an unsubmitted one, is outstanding; the blocking path then handles the ranges. */
    bool begin_async_upload(const void *owner, DirtyRange *out_ranges,
                            uint32_t out_capacity, uint32_t &out_count);
    /* True while `owner` may not rely on the buffer before order_async_upload(). */
    bool has_foreign_async_upload(const void *owner) const { return async_owner && async_owner != owner; }
    bool has_unsubmitted_foreign_upload(const void *owner) const {
        return has_foreign_async_upload(owner) && async_range_count != 0u;
    }
    /* Uploads of a buffer that several queues use signal the queue timeline, so that the others can
     * wait on the GPU. Others skip the signal: it would keep pure compute work off the user queue. */
    bool note_queue(const void *owner);
    void publish_async_upload(uint64_t compute_seq, uint64_t sdma_seq, uint64_t timeline_value);
    void abandon_async_upload();

    struct AsyncUploadWait {
        bool     needed      = false;
        bool     repeated    = false; /* ranges went back to dirty */
        uint64_t timeline_value = 0ull; /* the GPU can wait for this instead, 0 = wait on the CPU */
        uint64_t compute_seq = 0ull;
        uint64_t sdma_seq    = 0ull;
    };
    /* What `owner` has to wait for before it uses the buffer. Ranges another owner has taken but not
     * submitted become dirty again, so that `owner` copies them itself instead of waiting. */
    AsyncUploadWait order_async_upload(const void *owner);
    void finish_async_upload(const AsyncUploadWait &waited);

    /* Restore consumed upload ranges if SDMA upload fails (does not bump streaming counter). */
    void restore_upload_ranges(const DirtyRange *ranges, uint32_t range_count);

    /* Record completed CPU->VRAM upload so next GFX/Compute consumer invalidates GL2/L0. */
    void mark_upload_completed() { needs_gl2_inv = true; }
    bool consume_gl2_inv() {
        const bool needed = needs_gl2_inv;
        needs_gl2_inv = false;
        return needed;
    }

    /* Track GPU read heat; returns true when Small-BAR adaptive promotion should trigger. */
    bool record_gpu_read(bool has_vram_headroom);

    /* Insert [offset, offset + length) into a sorted coalesced range array (clamped to logical_length). */
    static void insert_range(std::array<DirtyRange, kManagedMaxDirtyRanges> &ranges,
                             uint32_t &range_count,
                             uint64_t logical_length,
                             uint64_t offset,
                             uint64_t length);

    /* Mark GPU write so synchronizeResource: triggers VRAM->GTT readback. */
    void record_gpu_dirty_range(uint64_t offset, uint64_t length);
    void mark_gpu_written();
    bool consume_readback_needed();
    bool consume_readback_ranges(DirtyRange *out_ranges,
                                 uint32_t out_capacity,
                                 uint32_t &out_count);
    void restore_readback_ranges(const DirtyRange *ranges, uint32_t range_count);
    bool plan_readback_ranges(bool force_full,
                              const DirtyRange *extra_ranges,
                              uint32_t extra_count,
                              DirtyRange *out_ranges,
                              uint32_t out_capacity,
                              uint32_t &out_count) const;
    /* Atomically plan and consume current GPU-dirty ranges under the buffer mutex so
     * concurrent writes from another queue after this point are never cleared. */
    /* `keep_records`: the copy runs behind a wait, so the ranges stay dirty for queues that sync first. */
    bool take_readback_ranges(bool force_full,
                              const DirtyRange *extra_ranges,
                              uint32_t extra_count,
                              DirtyRange *out_ranges,
                              uint32_t out_capacity,
                              uint32_t &out_count,
                              bool keep_records = false);

    /* Hysteresis-guarded demotion check (ALWAYS false when BDA-pinned, even at 99% VRAM). */
    bool should_demote_vram(uint32_t vram_used_pct, bool in_demotion_wave) const;

    /* Demote Private VRAM copy back to GTT shadow (fails closed if BDA-pinned). */
    bool demote_vram();
};

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_MANAGED_LIFECYCLE_H */
