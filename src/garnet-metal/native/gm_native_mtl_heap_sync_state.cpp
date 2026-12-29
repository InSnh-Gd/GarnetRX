/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_mtl_heap_sync_state.cpp - Pure C++17 MTLHeap sub-allocator,
 * monotonic timeline event / fence state machines, and MSAA resolve validation.
 */
#include "gm_native_mtl_heap_sync_state.h"
#include "gm_native_sparse_prt.h"

#include <algorithm>
#include <chrono>

namespace gm::native::mtl {

namespace {

inline constexpr uint64_t kHeapPageAlignBytes = 4096ull;
inline constexpr uint64_t kMinHeapBufAlignBytes = 256ull;
inline constexpr uint64_t kSparseHeapAlignBytes = gm::native::kSparsePageSize64KiB;

inline bool is_pow2_u64(uint64_t v) {
    return v != 0ull && (v & (v - 1ull)) == 0ull;
}

inline bool add_u64_ok(uint64_t a, uint64_t b, uint64_t &out) {
    if (a > UINT64_MAX - b) {
        return false;
    }
    out = a + b;
    return true;
}

inline bool align_up_u64_ok(uint64_t v, uint64_t align, uint64_t &out) {
    if (align <= 1ull) {
        out = v;
        return true;
    }
    if (!is_pow2_u64(align)) {
        return false;
    }
    const uint64_t mask = align - 1ull;
    if (v > UINT64_MAX - mask) {
        return false;
    }
    out = (v + mask) & ~mask;
    return true;
}

inline bool is_canonical_48_va(uint64_t va) {
    const uint64_t top = va >> 48;
    return top == 0ull || top == 0xFFFFull;
}

} // namespace

MtlStatus validate_heap_desc(const HeapDescInput &in,
                             ValidatedHeapDesc &out,
                             std::string &out_error) {
    out = {};
    if (in.size == 0ull) {
        out_error = "MTLHeapDescriptor.size must be > 0";
        return MtlStatus::InvalidArgument;
    }
    if (in.type > static_cast<uint64_t>(MtlHeapType::Sparse)) {
        out_error = "invalid MTLHeapType";
        return MtlStatus::InvalidArgument;
    }
    if (in.storage_mode > static_cast<uint64_t>(MtlStorageMode::Memoryless)) {
        out_error = "invalid MTLHeapDescriptor storageMode";
        return MtlStatus::InvalidArgument;
    }
    const auto sm = static_cast<MtlStorageMode>(in.storage_mode);
    if (sm == MtlStorageMode::Memoryless) {
        out_error = "UNSUPPORTED: MTLStorageModeMemoryless is invalid for MTLHeap";
        return MtlStatus::Unsupported;
    }
    const auto ht = static_cast<MtlHeapType>(in.type);
    uint32_t sparse_page_bytes = 0u;
    uint64_t page_align = kHeapPageAlignBytes;
    if (ht == MtlHeapType::Sparse) {
        if (sm != MtlStorageMode::Private) {
            out_error = "MTLHeapTypeSparse requires MTLStorageModePrivate";
            return MtlStatus::InvalidArgument;
        }
        if (in.sparse_page_size == 0ull ||
            in.sparse_page_size == static_cast<uint64_t>(gm::native::SparsePageSize::Size64KiB)) {
            sparse_page_bytes = gm::native::kSparsePageSize64KiB;
        } else if (in.sparse_page_size == static_cast<uint64_t>(gm::native::SparsePageSize::Size16KiB)) {
            sparse_page_bytes = gm::native::kSparsePageSize16KiB;
        } else {
            out_error = "UNSUPPORTED: MTLSparsePageSize must be default, 16 KiB, or 64 KiB";
            return MtlStatus::Unsupported;
        }
        /* Match GFX12 SW_64KB_2D backing BO alignment even when virtual tiles are 16 KiB. */
        page_align = kSparseHeapAlignBytes;
    }
    if (in.cpu_cache_mode > static_cast<uint64_t>(MtlCpuCacheMode::WriteCombined)) {
        out_error = "invalid MTLHeapDescriptor cpuCacheMode";
        return MtlStatus::InvalidArgument;
    }
    if (in.hazard_tracking_mode > 2ull) {
        out_error = "invalid MTLHeapDescriptor hazardTrackingMode";
        return MtlStatus::InvalidArgument;
    }

    uint64_t aligned = 0ull;
    if (!align_up_u64_ok(in.size, page_align, aligned)) {
        out_error = "MTLHeapDescriptor.size overflows page alignment";
        return MtlStatus::OutOfBounds;
    }
    if (in.max_device_bytes > 0ull && aligned > in.max_device_bytes) {
        out_error = "MTLHeapDescriptor.size exceeds device recommended working set";
        return MtlStatus::OutOfBounds;
    }

    out.size = in.size;
    out.aligned_size = aligned;
    out.storage_mode = sm;
    out.cpu_cache_mode = static_cast<MtlCpuCacheMode>(in.cpu_cache_mode);
    out.hazard_tracking_mode = in.hazard_tracking_mode;
    out.type = ht;
    out.sparse_page_size_bytes = sparse_page_bytes;
    return MtlStatus::Ok;
}

void compute_heap_buffer_size_and_align(uint64_t length,
                                        uint64_t &out_size,
                                        uint64_t &out_align) {
    out_align = kMinHeapBufAlignBytes;
    uint64_t sz = 0ull;
    if (length == 0ull) {
        out_size = 0ull;
        return;
    }
    if (!align_up_u64_ok(length, kMinHeapBufAlignBytes, sz)) {
        out_size = length;
        return;
    }
    out_size = sz;
}

/* ---- MtlHeapAllocator ---- */

MtlStatus MtlHeapAllocator::init(uint64_t capacity,
                                 uint64_t base_gpu_va,
                                 MtlStorageMode storage_mode,
                                 MtlCpuCacheMode cpu_cache_mode,
                                 MtlHeapType type,
                                 std::string &out_error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (capacity == 0ull) {
        out_error = "heap allocator capacity must be > 0";
        return MtlStatus::InvalidArgument;
    }
    if (storage_mode == MtlStorageMode::Memoryless) {
        out_error = "heap storage mode cannot be Memoryless";
        return MtlStatus::Unsupported;
    }
    if (type != MtlHeapType::Automatic && type != MtlHeapType::Placement &&
        type != MtlHeapType::Sparse) {
        out_error = "unsupported heap type for MtlHeapAllocator";
        return MtlStatus::Unsupported;
    }
    if (type == MtlHeapType::Sparse) {
        if (storage_mode != MtlStorageMode::Private) {
            out_error = "sparse heap allocator requires MTLStorageModePrivate";
            return MtlStatus::InvalidArgument;
        }
        if ((capacity & (kSparseHeapAlignBytes - 1ull)) != 0ull) {
            out_error = "sparse heap capacity must be 64 KiB aligned";
            return MtlStatus::InvalidArgument;
        }
    }
    if (base_gpu_va != 0ull) {
        uint64_t end_va = 0ull;
        if (!is_canonical_48_va(base_gpu_va) ||
            !add_u64_ok(base_gpu_va, capacity - 1ull, end_va) ||
            !is_canonical_48_va(end_va)) {
            out_error = "heap base GPU VA range is not canonical 48-bit";
            return MtlStatus::OutOfBounds;
        }
    }

    initialized_ = true;
    capacity_ = capacity;
    base_gpu_va_ = base_gpu_va;
    storage_mode_ = storage_mode;
    cpu_cache_mode_ = cpu_cache_mode;
    type_ = type;
    aliasable_ = false;
    next_handle_ = 1ull;
    used_bytes_ = 0ull;
    free_blocks_.clear();
    free_blocks_.push_back({0ull, capacity});
    live_allocs_.clear();
    return MtlStatus::Ok;
}

bool MtlHeapAllocator::is_initialized() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return initialized_;
}

uint64_t MtlHeapAllocator::capacity() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return capacity_;
}

uint64_t MtlHeapAllocator::base_gpu_va() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return base_gpu_va_;
}

MtlStorageMode MtlHeapAllocator::storage_mode() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return storage_mode_;
}

MtlCpuCacheMode MtlHeapAllocator::cpu_cache_mode() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cpu_cache_mode_;
}

MtlHeapType MtlHeapAllocator::heap_type() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return type_;
}

uint64_t MtlHeapAllocator::used_size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return used_bytes_;
}

uint64_t MtlHeapAllocator::current_allocated_size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return capacity_;
}

size_t MtlHeapAllocator::live_allocation_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return live_allocs_.size();
}

size_t MtlHeapAllocator::free_block_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return free_blocks_.size();
}

uint64_t MtlHeapAllocator::max_available_size_with_alignment(uint64_t align) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) {
        return 0ull;
    }
    const uint64_t eff_align = align ? align : 1ull;
    if (!is_pow2_u64(eff_align)) {
        return 0ull;
    }
    uint64_t best = 0ull;
    for (const auto &blk : free_blocks_) {
        uint64_t aligned_start = 0ull;
        if (!align_up_u64_ok(blk.offset, eff_align, aligned_start)) {
            continue;
        }
        const uint64_t blk_end = blk.offset + blk.size;
        if (aligned_start < blk_end) {
            const uint64_t avail = blk_end - aligned_start;
            if (avail > best) {
                best = avail;
            }
        }
    }
    return best;
}

void MtlHeapAllocator::make_aliasable() {
    std::lock_guard<std::mutex> lock(mutex_);
    aliasable_ = true;
    for (auto &a : live_allocs_) {
        a.aliasable = true;
    }
}

bool MtlHeapAllocator::is_aliasable() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return aliasable_;
}

MtlStatus MtlHeapAllocator::validate_child_storage_mode(uint64_t child_storage_mode,
                                                        std::string &out_error) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) {
        out_error = "heap allocator is not initialized";
        return MtlStatus::InvalidState;
    }
    if (child_storage_mode != static_cast<uint64_t>(storage_mode_)) {
        out_error = "child resource storageMode does not match parent MTLHeap storageMode";
        return MtlStatus::InvalidArgument;
    }
    return MtlStatus::Ok;
}

void MtlHeapAllocator::insert_and_coalesce_locked(uint64_t offset, uint64_t size) {
    if (size == 0ull) {
        return;
    }
    const uint64_t end = offset + size;
    auto it = free_blocks_.begin();
    while (it != free_blocks_.end() && it->offset < offset) {
        ++it;
    }
    it = free_blocks_.insert(it, {offset, size});

    /* Coalesce with previous block if adjacent or overlapping. */
    if (it != free_blocks_.begin()) {
        auto prev = it - 1;
        const uint64_t prev_end = prev->offset + prev->size;
        if (prev_end >= it->offset) {
            const uint64_t new_end = std::max(prev_end, end);
            prev->size = new_end - prev->offset;
            free_blocks_.erase(it);
            it = prev;
        }
    }
    /* Coalesce with following blocks if adjacent or overlapping. */
    while (it + 1 != free_blocks_.end()) {
        auto next = it + 1;
        const uint64_t cur_end = it->offset + it->size;
        if (cur_end >= next->offset) {
            const uint64_t next_end = next->offset + next->size;
            it->size = std::max(cur_end, next_end) - it->offset;
            free_blocks_.erase(next);
        } else {
            break;
        }
    }
}

void MtlHeapAllocator::subtract_from_free_locked(uint64_t offset, uint64_t size) {
    if (size == 0ull) {
        return;
    }
    const uint64_t end = offset + size;
    std::vector<FreeBlock> updated;
    updated.reserve(free_blocks_.size() + 1u);
    for (const auto &blk : free_blocks_) {
        const uint64_t b_end = blk.offset + blk.size;
        if (b_end <= offset || blk.offset >= end) {
            updated.push_back(blk);
            continue;
        }
        if (blk.offset < offset) {
            updated.push_back({blk.offset, offset - blk.offset});
        }
        if (b_end > end) {
            updated.push_back({end, b_end - end});
        }
    }
    free_blocks_.swap(updated);
}

bool MtlHeapAllocator::range_overlaps_non_aliasable_locked(uint64_t offset, uint64_t size) const {
    const uint64_t end = offset + size;
    for (const auto &a : live_allocs_) {
        if (a.aliasable) {
            continue;
        }
        const uint64_t a_end = a.offset + a.size;
        if (offset < a_end && a.offset < end) {
            return true;
        }
    }
    return false;
}

void MtlHeapAllocator::recompute_used_bytes_locked() {
    uint64_t total_free = 0ull;
    for (const auto &blk : free_blocks_) {
        total_free += blk.size;
    }
    used_bytes_ = (total_free <= capacity_) ? (capacity_ - total_free) : 0ull;
}

MtlStatus MtlHeapAllocator::alloc_automatic(uint64_t size,
                                            uint64_t align,
                                            uint64_t &out_offset,
                                            uint64_t &out_handle,
                                            std::string &out_error) {
    out_offset = 0ull;
    out_handle = 0ull;

    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) {
        out_error = "heap allocator is not initialized";
        return MtlStatus::InvalidState;
    }
    if (type_ != MtlHeapType::Automatic) {
        out_error = "automatic allocation is only valid on MTLHeapTypeAutomatic";
        return MtlStatus::InvalidArgument;
    }
    if (size == 0ull) {
        out_error = "heap allocation size must be > 0";
        return MtlStatus::InvalidArgument;
    }
    const uint64_t eff_align = align ? align : 1ull;
    if (!is_pow2_u64(eff_align)) {
        out_error = "heap allocation alignment must be a power of two";
        return MtlStatus::InvalidArgument;
    }

    size_t best_idx = free_blocks_.size();
    uint64_t best_waste = UINT64_MAX;
    uint64_t best_offset = 0ull;

    for (size_t i = 0; i < free_blocks_.size(); ++i) {
        const auto &blk = free_blocks_[i];
        uint64_t blk_va = 0ull, aligned_va = 0ull;
        if (!add_u64_ok(base_gpu_va_, blk.offset, blk_va) ||
            !align_up_u64_ok(blk_va, eff_align, aligned_va)) {
            continue;
        }
        const uint64_t aligned_start = aligned_va - base_gpu_va_;
        const uint64_t blk_end = blk.offset + blk.size;
        if (aligned_start >= blk_end || size > blk_end - aligned_start) {
            continue;
        }
        const uint64_t waste = blk.size - size;
        if (waste < best_waste) {
            best_waste = waste;
            best_idx = i;
            best_offset = aligned_start;
            if (waste == 0ull) {
                break;
            }
        }
    }

    if (best_idx == free_blocks_.size()) {
        out_error = "MTLHeap out of space for requested size and alignment";
        return MtlStatus::OutOfBounds;
    }

    subtract_from_free_locked(best_offset, size);
    const uint64_t handle = next_handle_++;
    live_allocs_.push_back({handle, best_offset, size, aliasable_});
    recompute_used_bytes_locked();

    out_offset = best_offset;
    out_handle = handle;
    return MtlStatus::Ok;
}

MtlStatus MtlHeapAllocator::alloc_placement(uint64_t offset,
                                            uint64_t size,
                                            uint64_t align,
                                            uint64_t &out_handle,
                                            std::string &out_error) {
    out_handle = 0ull;

    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) {
        out_error = "heap allocator is not initialized";
        return MtlStatus::InvalidState;
    }
    if (type_ != MtlHeapType::Placement) {
        out_error = "placement allocation is only valid on MTLHeapTypePlacement";
        return MtlStatus::InvalidArgument;
    }
    if (size == 0ull) {
        out_error = "heap placement allocation size must be > 0";
        return MtlStatus::InvalidArgument;
    }
    const uint64_t eff_align = align ? align : 1ull;
    if (!is_pow2_u64(eff_align)) {
        out_error = "heap placement alignment must be a power of two";
        return MtlStatus::InvalidArgument;
    }
    if ((offset & (eff_align - 1ull)) != 0ull ||
        (base_gpu_va_ != 0ull && ((base_gpu_va_ + offset) & (eff_align - 1ull)) != 0ull)) {
        out_error = "heap placement offset is not aligned to required resource alignment";
        return MtlStatus::InvalidArgument;
    }
    uint64_t end = 0ull;
    if (!add_u64_ok(offset, size, end) || end > capacity_) {
        out_error = "heap placement range exceeds MTLHeap capacity";
        return MtlStatus::OutOfBounds;
    }
    /* On MTLHeapTypePlacement, Metal permits explicit-offset overlapping placements
     * (the application synchronizes aliasing via events/fences/command buffers). */
    if (type_ != MtlHeapType::Placement && range_overlaps_non_aliasable_locked(offset, size)) {
        out_error = "heap placement range overlaps a live non-aliasable allocation";
        return MtlStatus::Overlap;
    }

    subtract_from_free_locked(offset, size);
    const uint64_t handle = next_handle_++;
    live_allocs_.push_back({handle, offset, size, aliasable_});
    recompute_used_bytes_locked();

    out_handle = handle;
    return MtlStatus::Ok;
}

MtlStatus MtlHeapAllocator::mark_allocation_aliasable(uint64_t handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &a : live_allocs_) {
        if (a.handle == handle) {
            if (!a.aliasable) {
                a.aliasable = true;
                /* Rebuild free blocks from non-aliasable live allocations so usedSize and
                 * maxAvailableSize reflect reusable space immediately (matching Metal). */
                free_blocks_.clear();
                free_blocks_.push_back({0ull, capacity_});
                for (const auto &other : live_allocs_) {
                    if (!other.aliasable) {
                        subtract_from_free_locked(other.offset, other.size);
                    }
                }
                recompute_used_bytes_locked();
            }
            return MtlStatus::Ok;
        }
    }
    return MtlStatus::InvalidArgument;
}

bool MtlHeapAllocator::free(uint64_t handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || handle == 0ull) {
        return false;
    }
    auto it = std::find_if(live_allocs_.begin(), live_allocs_.end(),
                           [handle](const LiveAlloc &a) { return a.handle == handle; });
    if (it == live_allocs_.end()) {
        return false;
    }
    const uint64_t off = it->offset;
    const uint64_t sz = it->size;
    live_allocs_.erase(it);

    /* Reclaim [off, off + sz) and subtract any sub-ranges still covered by live
     * aliasable allocations so aliasing never causes premature reuse. */
    insert_and_coalesce_locked(off, sz);
    for (const auto &other : live_allocs_) {
        if (!other.aliasable && other.offset < off + sz && off < other.offset + other.size) {
            subtract_from_free_locked(other.offset, other.size);
        }
    }
    recompute_used_bytes_locked();
    return true;
}

bool MtlHeapAllocator::lookup_allocation(uint64_t handle,
                                         uint64_t &out_offset,
                                         uint64_t &out_size) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &a : live_allocs_) {
        if (a.handle == handle) {
            out_offset = a.offset;
            out_size = a.size;
            return true;
        }
    }
    return false;
}

/* ---- TimelineEventState ---- */

TimelineEventState::TimelineEventState(uint64_t initial_value) : value_(initial_value) {}

uint64_t TimelineEventState::value() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return value_;
}

bool TimelineEventState::is_poisoned() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return poisoned_;
}

std::string TimelineEventState::poison_reason() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return poison_reason_;
}

MtlStatus TimelineEventState::signal(uint64_t new_value,
                                     std::vector<uint64_t> &out_ready_listeners,
                                     std::string &out_error) {
    out_ready_listeners.clear();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (poisoned_) {
            out_error = poison_reason_.empty() ? "timeline event is poisoned" : poison_reason_;
            return MtlStatus::InvalidState;
        }
        if (new_value < value_) {
            out_error = "timeline event signal value must be monotonic (>= current value)";
            return MtlStatus::InvalidArgument;
        }
        value_ = new_value;
        auto it = listeners_.begin();
        while (it != listeners_.end()) {
            if (value_ >= it->target_value) {
                out_ready_listeners.push_back(it->listener_id);
                it = listeners_.erase(it);
            } else {
                ++it;
            }
        }
    }
    cv_.notify_all();
    return MtlStatus::Ok;
}

bool TimelineEventState::observe_external(uint64_t observed_value,
                                          std::vector<uint64_t> &out_ready_listeners) {
    out_ready_listeners.clear();
    bool advanced = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (poisoned_ || observed_value < value_) {
            return false;
        }
        if (observed_value > value_) {
            value_ = observed_value;
            advanced = true;
        }
        auto it = listeners_.begin();
        while (it != listeners_.end()) {
            if (value_ >= it->target_value) {
                out_ready_listeners.push_back(it->listener_id);
                it = listeners_.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (advanced || !out_ready_listeners.empty()) {
        cv_.notify_all();
    }
    return advanced;
}

void TimelineEventState::poison(const std::string &reason,
                                std::vector<uint64_t> &out_cancelled_listeners) {
    out_cancelled_listeners.clear();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        poisoned_ = true;
        if (poison_reason_.empty()) {
            poison_reason_ = reason.empty() ? "timeline event poisoned" : reason;
        }
        for (const auto &l : listeners_) {
            out_cancelled_listeners.push_back(l.listener_id);
        }
        listeners_.clear();
    }
    cv_.notify_all();
}

MtlStatus TimelineEventState::register_listener(uint64_t target_value,
                                                uint64_t &out_listener_id,
                                                bool &out_already_satisfied,
                                                bool &out_poisoned) {
    std::lock_guard<std::mutex> lock(mutex_);
    out_listener_id = next_listener_id_++;
    out_poisoned = poisoned_;
    if (poisoned_) {
        out_already_satisfied = false;
        return MtlStatus::InvalidState;
    }
    if (value_ >= target_value) {
        out_already_satisfied = true;
        return MtlStatus::Ok;
    }
    out_already_satisfied = false;
    listeners_.push_back({out_listener_id, target_value});
    return MtlStatus::Ok;
}

EventWaitResult TimelineEventState::wait_until(uint64_t target_value,
                                               uint64_t timeout_ms,
                                               uint64_t &out_observed) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (value_ >= target_value) {
        out_observed = value_;
        return EventWaitResult::Satisfied;
    }
    if (poisoned_) {
        out_observed = value_;
        return EventWaitResult::Poisoned;
    }
    if (timeout_ms == 0ull) {
        out_observed = value_;
        return EventWaitResult::Timeout;
    }

    const auto dur = std::chrono::milliseconds(
        std::min<uint64_t>(timeout_ms, static_cast<uint64_t>(INT64_MAX / 1000000)));
    const bool woke = cv_.wait_for(lock, dur, [&]() {
        return value_ >= target_value || poisoned_;
    });
    out_observed = value_;
    if (value_ >= target_value) {
        return EventWaitResult::Satisfied;
    }
    if (poisoned_) {
        return EventWaitResult::Poisoned;
    }
    return woke ? EventWaitResult::Satisfied : EventWaitResult::Timeout;
}

size_t TimelineEventState::pending_listener_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return listeners_.size();
}

bool would_deadlock_same_cb(uint64_t current_observed,
                            bool prior_signal_in_same_cb,
                            uint64_t prior_signal_value,
                            bool later_signal_in_same_cb,
                            uint64_t later_signal_value,
                            uint64_t wait_value) {
    if (current_observed >= wait_value) {
        return false;
    }
    if (prior_signal_in_same_cb && prior_signal_value >= wait_value) {
        return false;
    }
    if (later_signal_in_same_cb && later_signal_value >= wait_value) {
        return true;
    }
    return false;
}

/* ---- FenceState ---- */

void FenceState::complete(uint64_t generation) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (poisoned_ || generation <= generation_) return;
        generation_ = generation;
    }
    cv_.notify_all();
}

uint64_t FenceState::generation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return generation_;
}

EventWaitResult FenceState::wait_generation(uint64_t target_gen,
                                            uint64_t timeout_ms,
                                            uint64_t &out_observed) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (generation_ >= target_gen) {
        out_observed = generation_;
        return EventWaitResult::Satisfied;
    }
    if (poisoned_) {
        out_observed = generation_;
        return EventWaitResult::Poisoned;
    }
    if (timeout_ms == 0ull) {
        out_observed = generation_;
        return EventWaitResult::Timeout;
    }
    const auto dur = std::chrono::milliseconds(
        std::min<uint64_t>(timeout_ms, static_cast<uint64_t>(INT64_MAX / 1000000)));
    cv_.wait_for(lock, dur, [&]() {
        return generation_ >= target_gen || poisoned_;
    });
    out_observed = generation_;
    if (generation_ >= target_gen) {
        return EventWaitResult::Satisfied;
    }
    if (poisoned_) {
        return EventWaitResult::Poisoned;
    }
    return EventWaitResult::Timeout;
}

void FenceState::poison(const std::string &reason) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        poisoned_ = true;
        if (poison_reason_.empty()) {
            poison_reason_ = reason.empty() ? "fence poisoned" : reason;
        }
    }
    cv_.notify_all();
}

bool FenceState::is_poisoned() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return poisoned_;
}

/* ---- MSAA resolve validation ---- */

static bool is_mtl_integer_pixel_format(uint32_t fmt) {
    switch (fmt) {
    case 13u:  /* R8Uint */
    case 14u:  /* R8Sint */
    case 23u:  /* R16Uint */
    case 24u:  /* R16Sint */
    case 33u:  /* RG8Uint */
    case 34u:  /* RG8Sint */
    case 53u:  /* R32Uint */
    case 54u:  /* R32Sint */
    case 63u:  /* RG16Uint */
    case 64u:  /* RG16Sint */
    case 73u:  /* RGBA8Uint */
    case 74u:  /* RGBA8Sint */
    case 91u:  /* RGB10A2Uint */
    case 103u: /* RG32Uint */
    case 104u: /* RG32Sint */
    case 113u: /* RGBA16Uint */
    case 114u: /* RGBA16Sint */
    case 123u: /* RGBA32Uint */
    case 124u: /* RGBA32Sint */
        return true;
    default:
        return false;
    }
}

MtlStatus validate_msaa_resolve_attachment(const MsaaResolveValidationInput &in,
                                           bool &out_needs_resolve,
                                           std::string &out_error) {
    out_needs_resolve = false;
    if (!in.color_enabled) {
        return MtlStatus::Ok;
    }
    /* MTLStoreActionMultisampleResolve = 2, MTLStoreActionStoreAndMultisampleResolve = 3. */
    const bool wants_resolve = (in.store_action == 2ull || in.store_action == 3ull);
    if (!wants_resolve) {
        return MtlStatus::Ok;
    }
    if (in.src_samples <= 1u && !in.drawn) {
        out_error = "MSAA resolve storeAction requires color attachment sampleCount > 1";
        return MtlStatus::InvalidArgument;
    }
    if (!in.has_resolve) {
        out_error = "MSAA resolve storeAction requires a non-nil resolveTexture";
        return MtlStatus::InvalidArgument;
    }
    if (in.dst_samples != 1u) {
        out_error = "resolveTexture must have sampleCount == 1";
        return MtlStatus::InvalidArgument;
    }
    if (in.dst_w != in.src_w || in.dst_h != in.src_h) {
        out_error = "resolveTexture dimensions must match MSAA color attachment dimensions";
        return MtlStatus::InvalidArgument;
    }
    if (in.dst_format != in.src_format && !in.drawn) {
        out_error = "resolveTexture pixelFormat must match MSAA color attachment pixelFormat";
        return MtlStatus::InvalidArgument;
    }
    if (!in.drawn && is_mtl_integer_pixel_format(in.src_format)) {
        out_error = "MSAA resolve storeAction is not supported for integer pixel formats";
        return MtlStatus::InvalidArgument;
    }
    if (in.dst_mip_level >= in.dst_mip_count || in.dst_slice >= in.dst_slices) {
        out_error = "resolveTexture mip level or slice out of bounds";
        return MtlStatus::OutOfBounds;
    }
    out_needs_resolve = true;
    return MtlStatus::Ok;
}

} // namespace gm::native::mtl
