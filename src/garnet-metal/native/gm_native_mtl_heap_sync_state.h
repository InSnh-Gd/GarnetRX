/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_mtl_heap_sync_state.h - Pure C++17 host-testable state machines for:
 *   - MTLHeap aligned free-list / placement sub-allocator (automatic + placement,
 *     coalescence on free, aliasable tracking, storage-mode & OOB validation)
 *   - MTLEvent / MTLSharedEvent monotonic 64-bit timeline state transitions,
 *     bounded waits, poisoning, listener dispatch queue, and deadlock checks
 *   - MTLFence monotonic generation tracking and batch-splitting decisions
 *
 * Free of Objective-C, Darwin, and Mesa headers so every path is exhaustively
 * verified on Linux under ASan+UBSan.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_MTL_HEAP_SYNC_STATE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_MTL_HEAP_SYNC_STATE_H

#include "gm_native_mtl_state.h"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace gm::native::mtl {

/* ---- Mirrors of Apple Metal heap enums ---- */
enum class MtlHeapType : uint64_t {
    Automatic = 0ull,
    Placement = 1ull,
    Sparse    = 2ull,
};

struct HeapDescInput {
    uint64_t size                 = 0ull;
    uint64_t storage_mode         = static_cast<uint64_t>(MtlStorageMode::Private);
    uint64_t cpu_cache_mode       = static_cast<uint64_t>(MtlCpuCacheMode::DefaultCache);
    uint64_t hazard_tracking_mode = 0ull; /* Default=0, Untracked=1, Tracked=2 */
    uint64_t resource_options     = 0ull;
    uint64_t type                 = static_cast<uint64_t>(MtlHeapType::Automatic);
    uint64_t sparse_page_size     = 0ull; /* 0=default(64 KiB), 101=16 KiB, 102=64 KiB */
    uint64_t max_device_bytes     = 0ull;
};

struct ValidatedHeapDesc {
    uint64_t        size                   = 0ull;
    uint64_t        aligned_size           = 0ull;
    MtlStorageMode  storage_mode           = MtlStorageMode::Private;
    MtlCpuCacheMode cpu_cache_mode         = MtlCpuCacheMode::DefaultCache;
    uint64_t        hazard_tracking_mode   = 0ull;
    MtlHeapType     type                   = MtlHeapType::Automatic;
    uint32_t        sparse_page_size_bytes = 0u; /* 0 for non-sparse; 16384 or 65536 for Sparse */
};

/* Validate MTLHeapDescriptor fields and round capacity up to 4 KiB page boundary. */
MtlStatus validate_heap_desc(const HeapDescInput &in,
                             ValidatedHeapDesc &out,
                             std::string &out_error);

/* Compute Metal-compliant size/alignment for a heap-backed buffer. */
void compute_heap_buffer_size_and_align(uint64_t length,
                                        uint64_t &out_size,
                                        uint64_t &out_align);

/*
 * Thread-safe aligned free-list + placement sub-allocator for MTLHeap.
 *
 * Guarantees:
 *   - All automatic allocations are aligned to power-of-two `align`, best-fit
 *     over sorted free blocks, with leading/trailing slack returned to free list.
 *   - Placement allocations validate alignment, overflow, bounds, and overlap
 *     against non-aliasable live allocations.
 *   - Freeing returns sub-ranges exactly once (double-free / unknown-handle safe)
 *     and coalesces adjacent free blocks.
 *   - `make_aliasable()` permits subsequent automatic/placement reuse of marked
 *     ranges while keeping parent heap backing BO alive until every child dies.
 */
class MtlHeapAllocator {
public:
    MtlHeapAllocator() = default;

    MtlStatus init(uint64_t capacity,
                   uint64_t base_gpu_va,
                   MtlStorageMode storage_mode,
                   MtlCpuCacheMode cpu_cache_mode,
                   MtlHeapType type,
                   std::string &out_error);

    bool is_initialized() const;
    uint64_t capacity() const;
    uint64_t base_gpu_va() const;
    MtlStorageMode storage_mode() const;
    MtlCpuCacheMode cpu_cache_mode() const;
    MtlHeapType heap_type() const;

    uint64_t used_size() const;
    uint64_t current_allocated_size() const;
    size_t live_allocation_count() const;
    size_t free_block_count() const;

    uint64_t max_available_size_with_alignment(uint64_t align) const;

    void make_aliasable();
    bool is_aliasable() const;

    /* Validate that child resource options do not contradict parent heap storage mode. */
    MtlStatus validate_child_storage_mode(uint64_t child_storage_mode,
                                          std::string &out_error) const;

    /* Automatic sub-allocation (only valid for MtlHeapType::Automatic). */
    MtlStatus alloc_automatic(uint64_t size,
                              uint64_t align,
                              uint64_t &out_offset,
                              uint64_t &out_handle,
                              std::string &out_error);

    /* Explicit placement sub-allocation at `offset` (valid for Placement or Automatic). */
    MtlStatus alloc_placement(uint64_t offset,
                              uint64_t size,
                              uint64_t align,
                              uint64_t &out_handle,
                              std::string &out_error);

    /* Mark a single live allocation aliasable (allows overlapping placement reuse). */
    MtlStatus mark_allocation_aliasable(uint64_t handle);

    /* Return a sub-allocation by handle; coalesces adjacent free blocks. */
    bool free(uint64_t handle);

    /* Query live allocation extent for diagnostics/tests. */
    bool lookup_allocation(uint64_t handle, uint64_t &out_offset, uint64_t &out_size) const;

private:
    struct FreeBlock {
        uint64_t offset = 0ull;
        uint64_t size   = 0ull;
    };

    struct LiveAlloc {
        uint64_t handle    = 0ull;
        uint64_t offset    = 0ull;
        uint64_t size      = 0ull;
        bool     aliasable = false;
    };

    void insert_and_coalesce_locked(uint64_t offset, uint64_t size);
    void subtract_from_free_locked(uint64_t offset, uint64_t size);
    bool range_overlaps_non_aliasable_locked(uint64_t offset, uint64_t size) const;
    void recompute_used_bytes_locked();

    mutable std::mutex mutex_;
    bool initialized_ = false;
    uint64_t capacity_ = 0ull;
    uint64_t base_gpu_va_ = 0ull;
    MtlStorageMode storage_mode_ = MtlStorageMode::Private;
    MtlCpuCacheMode cpu_cache_mode_ = MtlCpuCacheMode::DefaultCache;
    MtlHeapType type_ = MtlHeapType::Automatic;
    bool aliasable_ = false;
    uint64_t next_handle_ = 1ull;
    uint64_t used_bytes_ = 0ull;
    std::vector<FreeBlock> free_blocks_;
    std::vector<LiveAlloc> live_allocs_;
};

/* ---- Monotonic 64-bit timeline event state machine (MTLEvent / MTLSharedEvent) ---- */

enum class EventWaitResult : uint8_t {
    Satisfied = 0,
    Timeout   = 1,
    Poisoned  = 2,
    Invalid   = 3,
};

struct PendingEventListener {
    uint64_t listener_id  = 0ull;
    uint64_t target_value = 0ull;
};

class TimelineEventState {
public:
    TimelineEventState() = default;
    explicit TimelineEventState(uint64_t initial_value);

    uint64_t value() const;
    bool is_poisoned() const;
    std::string poison_reason() const;

    /*
     * Monotonically advance timeline value to `new_value`.
     * Rejects non-monotonic values (< current) and poisoned events.
     * Appends every newly satisfied listener ID into `out_ready_listeners`
     * so callers invoke blocks OUTSIDE this lock.
     */
    MtlStatus signal(uint64_t new_value,
                     std::vector<uint64_t> &out_ready_listeners,
                     std::string &out_error);

    /*
     * Advance monotonically from an external kernel timeline observation
     * ('GRTL' RO page or TIMELINE_QUERY/WAIT completion). Values <= current
     * are harmless no-ops (unlike signal(), which rejects strictly smaller values).
     * Never resurrects a poisoned event.
     */
    bool observe_external(uint64_t observed_value,
                          std::vector<uint64_t> &out_ready_listeners);

    /*
     * Poison the event (e.g., GPU fault, command buffer error, timeout abort)
     * and wake all blocked waiters immediately.
     */
    void poison(const std::string &reason,
                std::vector<uint64_t> &out_cancelled_listeners);

    /*
     * Register a listener waiting for `target_value`.
     * Returns true immediately in `out_already_satisfied` if value >= target_value
     * (without storing into pending queue).
     */
    MtlStatus register_listener(uint64_t target_value,
                                uint64_t &out_listener_id,
                                bool &out_already_satisfied,
                                bool &out_poisoned);

    /*
     * Wait until timeline reaches >= `target_value`, poisons, or `timeout_ms` elapses.
     * Zero timeout performs a non-blocking check.
     */
    EventWaitResult wait_until(uint64_t target_value,
                               uint64_t timeout_ms,
                               uint64_t &out_observed);

    size_t pending_listener_count() const;

private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    uint64_t value_ = 0ull;
    bool poisoned_ = false;
    std::string poison_reason_;
    uint64_t next_listener_id_ = 1ull;
    std::vector<PendingEventListener> listeners_;
};

/*
 * Check whether an encodeWaitForEvent:value: inside a command buffer conflicts
 * with an un-signaled earlier state on the same command buffer (no prior signal
 * >= target_value recorded on the same CB while caller has self-waited).
 */
struct CbEventRecord {
    uint64_t event_id = 0ull;
    uint64_t max_signaled = 0ull;
    bool     has_signal = false;
};

/*
 * Validate whether waiting on `wait_value` of `event_id` creates a self-cycle
 * against `current_event_value` and `records`. Note: cross-queue waits where
 * another queue will signal `event_id` are valid and return Ok; only an
 * explicit self-blocking wait strictly greater than a signal later queued on
 * the same command buffer is rejected by `validate_cb_same_stream_deadlock`.
 */
bool would_deadlock_same_cb(uint64_t current_observed,
                            bool prior_signal_in_same_cb,
                            uint64_t prior_signal_value,
                            bool later_signal_in_same_cb,
                            uint64_t later_signal_value,
                            uint64_t wait_value);

/* ---- Monotonic MTLFence state machine ---- */

class FenceState {
public:
    FenceState() = default;

    /* Publish exactly the completed generation, ignoring stale callbacks. */
    void complete(uint64_t generation);

    /* Current completed fence generation. */
    uint64_t generation() const;

    /* Bounded wait until fence generation reaches >= `target_gen`. */
    EventWaitResult wait_generation(uint64_t target_gen,
                                    uint64_t timeout_ms,
                                    uint64_t &out_observed);

    /* Poison the fence on command buffer error. */
    void poison(const std::string &reason);
    bool is_poisoned() const;

    /* Fence wait/update always splits active encoder batch to preserve ordering. */
    static constexpr bool should_split_batch(bool has_pending_ops) {
        return has_pending_ops;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    uint64_t generation_ = 0ull;
    bool poisoned_ = false;
    std::string poison_reason_;
};

/* ---- Render pass MSAA resolve & depth/stencil validation ---- */

struct MsaaResolveValidationInput {
    bool     color_enabled = false;
    uint64_t store_action  = 0ull;
    uint32_t src_w         = 0u;
    uint32_t src_h         = 0u;
    uint32_t src_samples   = 1u;
    uint32_t src_format    = 0u;
    bool     has_resolve   = false;
    bool     drawn         = false; /* A pass of its own, which also copies one sample and converts */
    uint32_t dst_w         = 0u;
    uint32_t dst_h         = 0u;
    uint32_t dst_samples   = 1u;
    uint32_t dst_format    = 0u;
    uint32_t dst_mip_level = 0u;
    uint32_t dst_mip_count = 1u;
    uint32_t dst_slice     = 0u;
    uint32_t dst_slices    = 1u;
};

/*
 * Validate MTLStoreActionMultisampleResolve / StoreAndMultisampleResolve
 * color attachment configuration. Fails closed on sample count <= 1, missing
 * resolveTexture, dimension/format mismatch, or OOB mip/slice.
 */
MtlStatus validate_msaa_resolve_attachment(const MsaaResolveValidationInput &in,
                                           bool &out_needs_resolve,
                                           std::string &out_error);

} // namespace gm::native::mtl

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_MTL_HEAP_SYNC_STATE_H */
