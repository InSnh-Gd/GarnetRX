/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_sync.h - Pure-native 64-bit timeline synchronization for MTLEvent
 * and MTLSharedEvent over Garnet.kext / Mesa ac_darwin_sync
 * (RDNA4N_SEL_SUBMIT_TIMELINE / TIMELINE_QUERY / TIMELINE_WAIT),
 * lock-free 'GRTL' RO timeline counter page (0x80000004), and bounded
 * in-flight IB / staging ring reclamation helpers.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_SYNC_H
#define GARNET_METAL_NATIVE_GM_NATIVE_SYNC_H

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

/* Per-session 4 KiB read-only shared timeline counter page ABI ('GRTL', 0x80000004). */
#ifndef RDNA4N_MEM_TIMELINE_RO_PAGE
#define RDNA4N_MEM_TIMELINE_RO_PAGE  0x80000004u
#define RDNA4N_TIMELINE_RO_MAGIC     0x4752544Cu /* 'GRTL' */
#define RDNA4N_TIMELINE_RO_VERSION   1u
#define RDNA4N_TIMELINE_RO_MAX_SLOTS 252u

struct rdna4n_timeline_ro_slot {
    uint64_t value;      /* release-stored latest signaled timeline value */
    uint64_t handle_gen; /* (uint64_t)handle | ((uint64_t)gen << 32); 0 = unbound */
};
static_assert(sizeof(rdna4n_timeline_ro_slot) == 16u, "rdna4n_timeline_ro_slot must be 16 B");

struct rdna4n_timeline_ro_page {
    uint32_t magic;      /* RDNA4N_TIMELINE_RO_MAGIC */
    uint32_t version;    /* RDNA4N_TIMELINE_RO_VERSION */
    uint32_t slot_count; /* RDNA4N_TIMELINE_RO_MAX_SLOTS (252) */
    uint32_t reserved0;
    uint64_t reserved[6];
    rdna4n_timeline_ro_slot slots[RDNA4N_TIMELINE_RO_MAX_SLOTS];
};
#endif
static_assert(sizeof(rdna4n_timeline_ro_page) == 4096u, "rdna4n_timeline_ro_page must be 4 KiB");

namespace gm::native {

inline constexpr uint32_t kMemTimelineRoPage        = RDNA4N_MEM_TIMELINE_RO_PAGE;
inline constexpr uint32_t kMemBar2DoorbellDeny      = 0x80000002u;
inline constexpr uint32_t kTimelineMaxDeps          = 8u;
inline constexpr uint32_t kTimelineCreateSharedFlag = (1u << 0);
inline constexpr uint32_t kTimelineStatePoisoned    = (1u << 0);
inline constexpr uint32_t kTimelineStateShared      = (1u << 1);
inline constexpr uint32_t kTimelineStateGpuPending  = (1u << 2);
inline constexpr uint64_t kTimelineTimeoutInfinite  = 0xFFFFFFFFFFFFFFFFull;
inline constexpr uint32_t kDefaultInFlightRingSlots = 8u;

/* A single monotonic deadline shared by every wait in a submission/retirement
 * operation.  Keeping this helper in the pure sync header makes it usable by
 * the ObjC command path and by the offline ring tests without duplicating
 * timeout arithmetic (or accidentally restarting a full timeout per ticket). */
class NativeWaitDeadline {
public:
    explicit NativeWaitDeadline(uint64_t timeout_ns)
        : infinite_(timeout_ns == kTimelineTimeoutInfinite),
          deadline_(infinite_ ? std::chrono::steady_clock::time_point::max()
                              : std::chrono::steady_clock::now() +
                                    std::chrono::nanoseconds(timeout_ns)) {}

    bool expired() const {
        return !infinite_ && std::chrono::steady_clock::now() >= deadline_;
    }

    uint64_t remaining_ns() const {
        if (infinite_) return kTimelineTimeoutInfinite;
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline_) return 0ull;
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         deadline_ - now)
                                         .count());
    }

private:
    bool infinite_ = false;
    std::chrono::steady_clock::time_point deadline_{};
};

/*
 * Kill-switch: GARNET_NATIVE_SYNC_SUBMIT=1 restores legacy synchronous submit+wait
 * behavior for triage. Default (unset or "0") enables zero-blocking async submit.
 */
inline bool native_sync_submit_enabled(const char *env_override = nullptr) {
    const char *val = env_override ? env_override : std::getenv("GARNET_NATIVE_SYNC_SUBMIT");
    if (!val || val[0] == '\0') {
        return false;
    }
    return std::strcmp(val, "1") == 0 || std::strcmp(val, "true") == 0 ||
           std::strcmp(val, "TRUE") == 0 || std::strcmp(val, "yes") == 0;
}

/* Matches struct rdna4n_timeline_dep wire layout (16 bytes). */
struct NativeTimelineDep {
    uint32_t handle = 0;
    uint32_t flags  = 0;
    uint64_t value  = 0;
};
static_assert(sizeof(NativeTimelineDep) == 16u, "NativeTimelineDep must match rdna4n_timeline_dep");

/* Matches struct rdna4n_cs_ib wire layout for timeline submissions. */
struct NativeSubmitIb {
    uint64_t va_start = 0;
    uint32_t ib_bytes = 0;
    uint32_t ip_type  = 0;
    uint32_t flags    = 0;
};

struct NativeTimelineSubmitOut {
    uint64_t seqno       = 0;
    uint32_t flags       = 0;
    uint32_t deferred_id = 0;
};

enum class TimelineWaitStatus : uint8_t {
    Satisfied  = 0,
    Timeout    = 1,
    DeviceLost = 2,
    Invalid    = 3,
    Error      = 4,
};

struct NativeTimelineStats {
    uint64_t query_traps         = 0;
    uint64_t wait_traps          = 0;
    uint64_t signal_traps        = 0;
    uint64_t fast_path_hits      = 0;
    uint64_t ro_page_hits        = 0;
    uint64_t elided_submit_waits = 0;
};

/*
 * Backend transport ops for 64-bit timeline syncobjs.
 * Return 0 on success or -errno on failure (-ETIMEDOUT / -ETIME / -ECANCELED / -EINVAL).
 */
struct NativeTimelineBackendOps {
    int (*create)(void *ctx, uint64_t initial_value, uint32_t flags, uint32_t *out_handle) = nullptr;
    int (*destroy)(void *ctx, uint32_t handle) = nullptr;
    int (*query)(void *ctx, uint32_t handle, uint64_t *out_value, uint64_t *out_flags) = nullptr;
    int (*signal)(void *ctx, uint32_t handle, uint64_t value, uint64_t *out_new_value) = nullptr;
    int (*wait)(void *ctx,
                uint32_t handle,
                uint64_t target_value,
                uint64_t rel_timeout_ns,
                bool *out_satisfied,
                uint64_t *out_current_value) = nullptr;
    int (*export_token)(void *ctx, uint32_t handle, uint64_t *out_token) = nullptr;
    int (*import_token)(void *ctx, uint64_t token, uint32_t *out_handle, uint64_t *out_value) = nullptr;
    int (*submit_timeline)(void *ctx,
                           uint32_t ctx_id,
                           const NativeSubmitIb *ibs,
                           uint32_t num_ibs,
                           const NativeTimelineDep *waits,
                           uint32_t num_waits,
                           const NativeTimelineDep *signals,
                           uint32_t num_signals,
                           uint64_t timeout_ns,
                           NativeTimelineSubmitOut *out) = nullptr;
    /* Optional 'GRTL' (0x80000004) read-only shared timeline counter page mapping. */
    int (*map_ro_page)(void *ctx, uint32_t mem_handle, void **out_addr, size_t *out_size) = nullptr;
    int (*unmap_ro_page)(void *ctx, uint32_t mem_handle, void *addr) = nullptr;
    void *ctx = nullptr;
};

/*
 * Lock-free reader for the per-session 4 KiB 'GRTL' read-only timeline page
 * (RDNA4N_MEM_TIMELINE_RO_PAGE = 0x80000004). Uses the exact handle_gen -> value
 * -> handle_gen acquire protocol so concurrent kernel slot recycling never tears.
 */
class NativeTimelineRoPage {
public:
    NativeTimelineRoPage() = default;
    ~NativeTimelineRoPage();

    NativeTimelineRoPage(const NativeTimelineRoPage &) = delete;
    NativeTimelineRoPage &operator=(const NativeTimelineRoPage &) = delete;

    /* Map and validate 'GRTL' via backend ops; unmaps immediately and returns false on error. */
    bool attach(const NativeTimelineBackendOps &ops);

    /* Attach an already-mapped borrowed page (caller retains ownership; detach does not unmap). */
    bool attach_raw(const void *page_ptr, size_t page_size);

    void detach();

    bool is_attached() const { return page_.load(std::memory_order_acquire) != nullptr; }
    uint32_t slot_count() const { return slot_count_.load(std::memory_order_acquire); }

    /* Lock-free 64-bit monotonic read for timeline handle; returns false on miss/tear/detached. */
    bool try_read(uint32_t handle, uint64_t &out_value) const;

    /* Returns latest observed value for handle, or 0 if unavailable/unbound. */
    uint64_t completed_seq(uint32_t handle) const;

private:
    std::atomic<const rdna4n_timeline_ro_page *> page_{nullptr};
    std::atomic<uint32_t> slot_count_{0u};
    bool owned_mapping_ = false;
    int (*unmap_fn_)(void *, uint32_t, void *) = nullptr;
    void *unmap_ctx_ = nullptr;
};

#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
/* Build live macOS backend over Mesa ac_darwin_kext (borrowed acd_kext*, not owned). */
NativeTimelineBackendOps make_darwin_timeline_backend(void *acd_kext_ptr);
#endif

/*
 * Pure-native 64-bit timeline event (backs both MTLEvent and MTLSharedEvent).
 * Maintains a lock-free monotonic cached_observed_ watermark so satisfied
 * queries and waits bypass TIMELINE_QUERY / TIMELINE_WAIT userclient traps.
 */
class NativeTimelineEvent {
public:
    NativeTimelineEvent() = default;
    ~NativeTimelineEvent();

    NativeTimelineEvent(const NativeTimelineEvent &) = delete;
    NativeTimelineEvent &operator=(const NativeTimelineEvent &) = delete;

    /* Create a local MTLEvent (shared=false) or cross-process MTLSharedEvent (shared=true). */
    bool create(NativeTimelineBackendOps ops,
                uint64_t initial_value,
                bool shared,
                std::string &out_error);

    /* Import an existing cross-process MTLSharedEvent from a 64-bit export token. */
    bool import_shared(NativeTimelineBackendOps ops,
                       uint64_t export_token,
                       std::string &out_error);

    void destroy();

    bool is_valid() const { return valid_; }
    bool is_shared() const { return shared_; }
    bool is_poisoned() const { return poisoned_.load(std::memory_order_acquire); }
    uint32_t kernel_handle() const { return handle_; }

    /* Zero-trap cached watermark read (may lag behind GPU progress until queried). */
    uint64_t cached_value() const { return cached_observed_.load(std::memory_order_acquire); }

    /* Attach an optional borrowed 'GRTL' RO timeline page for zero-syscall reads. */
    void set_ro_page(const NativeTimelineRoPage *ro_page) {
        ro_page_.store(ro_page, std::memory_order_release);
    }

    /*
     * Lock-free 64-bit monotonic completed sequence read:
     * - Reads the 'GRTL' RO timeline page with 0 syscalls when attached.
     * - Monotonically advances cached_observed_ and returns the highest seen value.
     */
    uint64_t completed_seq() const;

    /*
     * Monotonic satisfied check:
     * - Returns true immediately with 0 userclient traps when cached_observed_ or 'GRTL' >= target.
     * - Otherwise traps once via TIMELINE_QUERY and monotonically advances cached_observed_.
     */
    bool is_satisfied(uint64_t target_value);

    /* Live query via TIMELINE_QUERY (for MTLSharedEvent.signaledValue getter). */
    bool query_live(uint64_t &out_value, uint64_t *out_flags = nullptr);

    /* Host CPU signal (MTLSharedEvent.signaledValue setter). */
    bool signal_cpu(uint64_t value, std::string &out_error);

    /*
     * Monotonic wait:
     * - Returns Satisfied immediately with 0 userclient traps when cached_observed_ >= target.
     * - Otherwise traps via TIMELINE_WAIT and monotonically advances cached_observed_.
     */
    TimelineWaitStatus wait(uint64_t target_value,
                            uint64_t timeout_ns,
                            uint64_t *out_observed = nullptr);

    /* Export a 64-bit cross-process handle token (requires shared=true). */
    bool export_shared_token(uint64_t &out_token, std::string &out_error);

    /* Highest value that work already accepted by the GPU will signal. */
    void note_scheduled(uint64_t value) {
        uint64_t cur = scheduled_.load(std::memory_order_relaxed);
        while (cur < value && !scheduled_.compare_exchange_weak(cur, value, std::memory_order_acq_rel)) {}
    }
    /* False when nothing submitted so far reaches `value`; a GPU submit waiting on it would be
     * queued by the kernel without a retirement ticket. */
    bool is_scheduled(uint64_t value) {
        return scheduled_.load(std::memory_order_acquire) >= value || is_satisfied(value);
    }

    /* Record an externally observed completion value (monotonically advances cache). */
    void note_observed(uint64_t observed_value);

    /* Build wire dependency for RDNA4N_SEL_SUBMIT_TIMELINE. */
    NativeTimelineDep make_dep(uint64_t value, uint32_t flags = 0u) const;

    NativeTimelineStats stats() const;

private:
    std::atomic<uint64_t> scheduled_{0ull};
    bool valid_                       = false;
    bool shared_                      = false;
    uint32_t handle_                  = 0;
    NativeTimelineBackendOps ops_     = {};
    std::atomic<const NativeTimelineRoPage *> ro_page_{nullptr};
    mutable std::atomic<uint64_t> cached_observed_{0};
    std::atomic<bool> poisoned_{false};
    std::atomic<uint64_t> query_traps_{0};
    std::atomic<uint64_t> wait_traps_{0};
    std::atomic<uint64_t> signal_traps_{0};
    mutable std::atomic<uint64_t> fast_path_hits_{0};
    mutable std::atomic<uint64_t> ro_page_hits_{0};
};

/*
 * Dual-ring retired seqno watermark separating UMQ-tagged seqnos (bit 59, ACD_SEQ_RING_UMQ)
 * from kernel-ring seqnos (RDNA4N_SEQ_RING_SDMA bit 60, RDNA4N_SEQ_RING_COMPUTE bit 62,
 * or untagged). Prevents cross-tag comparisons from falsely reporting retired kernel-ring
 * timeline submits as unretired when UMQ peeks advance.
 */
struct DualTagRetiredSeq {
    /* UMQ is the only tag used to select the UMQ watermark.  Kernel-ring tags
     * (SDMA/compute) are deliberately kept in the kext bucket; treating all
     * five high bits as a single tag made an SDMA/compute peek look like an
     * UMQ retirement. */
    static constexpr uint64_t kTagMask = (1ull << 59);
    static constexpr uint64_t kUmqTag  = (1ull << 59); /* ACD_SEQ_RING_UMQ */
    mutable std::atomic<uint64_t> umq{0ull};
    mutable std::atomic<uint64_t> kext{0ull};

    void reset() {
        umq.store(0ull, std::memory_order_release);
        kext.store(0ull, std::memory_order_release);
    }

    static constexpr bool is_umq(uint64_t seq) {
        return (seq & kUmqTag) != 0ull;
    }

    static constexpr bool same_tag_ge(uint64_t retired, uint64_t target) {
        if (retired == 0ull || target == 0ull) return false;
        if ((retired & kTagMask) != (target & kTagMask)) return false;
        return (retired & ~kTagMask) >= (target & ~kTagMask);
    }

    static inline void advance_slot(std::atomic<uint64_t> &slot, uint64_t seq) {
        if (seq == 0ull) return;
        uint64_t cur = slot.load(std::memory_order_acquire);
        while (true) {
            if (cur != 0ull && (cur & kTagMask) != (seq & kTagMask)) {
                return;
            }
            if ((cur & kTagMask) == (seq & kTagMask) &&
                (cur & ~kTagMask) >= (seq & ~kTagMask)) {
                return;
            }
            if (slot.compare_exchange_weak(cur, seq, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return;
            }
        }
    }

    void advance(uint64_t seq) const {
        if (seq == 0ull) return;
        advance_slot(is_umq(seq) ? umq : kext, seq);
    }

    bool is_retired(uint64_t target, uint64_t peek = 0ull) const {
        if (target == 0ull) return true;
        if (peek != 0ull) advance(peek);
        const uint64_t cur = (is_umq(target) ? umq : kext).load(std::memory_order_acquire);
        return same_tag_ge(cur, target);
    }

    uint64_t latest_for_peek(uint64_t peek) const {
        if (peek != 0ull) {
            advance(peek);
            return (is_umq(peek) ? umq : kext).load(std::memory_order_acquire);
        }
        const uint64_t u = umq.load(std::memory_order_acquire);
        return u != 0ull ? u : kext.load(std::memory_order_acquire);
    }
};

/*
 * Bounded in-flight ring allocator for IB / stage-table / command slots.
 * Guarantees a slot is never reused until its committed retire_seq completes
 * on the GPU (is_complete(slot.retire_seq) == true). A timeout quarantines a
 * slot while preserving that ticket; once the ticket is later observed retired,
 * reclaim_slots() releases the quarantine instead of leaking the slot forever.
 */
class NativeInFlightRing {
public:
    explicit NativeInFlightRing(uint32_t slot_count = kDefaultInFlightRingSlots) {
        reset(slot_count);
    }

    void reset(uint32_t slot_count) {
        slots_.assign(slot_count ? slot_count : 1u, Slot{});
        cursor_ = 0u;
        reclaim_count_ = 0ull;
        backpressure_waits_ = 0ull;
        next_commit_order_ = 0ull;
    }

    uint32_t capacity() const { return static_cast<uint32_t>(slots_.size()); }

    uint32_t in_flight_count() const {
        uint32_t n = 0u;
        for (const auto &s : slots_) {
            if (s.in_use) ++n;
        }
        return n;
    }

    uint32_t active_in_flight_count() const {
        uint32_t n = 0u;
        for (const auto &s : slots_) {
            if (s.in_use && !s.quarantined) ++n;
        }
        return n;
    }

    uint32_t quarantined_count() const {
        uint32_t n = 0u;
        for (const auto &s : slots_) {
            if (s.quarantined) ++n;
        }
        return n;
    }

    uint64_t reclaim_count() const { return reclaim_count_; }
    uint64_t backpressure_waits() const { return backpressure_waits_; }

    uint64_t slot_retire_seq(uint32_t slot) const {
        return (slot < slots_.size()) ? slots_[slot].retire_seq : 0ull;
    }

    bool slot_in_use(uint32_t slot) const {
        return (slot < slots_.size()) ? slots_[slot].in_use : false;
    }

    bool oldest_in_flight_slot(uint32_t &out_slot, uint64_t &out_seq) const {
        uint32_t best_idx = 0u;
        uint64_t best_order = 0ull;
        uint64_t oldest = 0ull;
        for (uint32_t i = 0u; i < static_cast<uint32_t>(slots_.size()); ++i) {
            const auto &s = slots_[i];
            if (s.in_use && s.retire_seq > 0ull) {
                if (oldest == 0ull || s.commit_order < best_order ||
                    (s.commit_order == best_order && s.retire_seq < oldest)) {
                    best_order = s.commit_order;
                    oldest = s.retire_seq;
                    best_idx = i;
                }
            }
        }
        if (oldest == 0ull) return false;
        out_slot = best_idx;
        out_seq = oldest;
        return true;
    }

    uint64_t oldest_in_flight_seq() const {
        uint32_t idx = 0u;
        uint64_t seq = 0ull;
        return oldest_in_flight_slot(idx, seq) ? seq : 0ull;
    }

    template <typename SlotCompleteFn>
    uint32_t reclaim_slots(SlotCompleteFn &&is_complete_slot) {
        uint32_t reclaimed = 0u;
        for (uint32_t i = 0u; i < static_cast<uint32_t>(slots_.size()); ++i) {
            auto &s = slots_[i];
            if (s.in_use && s.retire_seq > 0ull &&
                is_complete_slot(i, s.retire_seq)) {
                s.in_use = false;
                s.retire_seq = 0ull;
                s.commit_order = 0ull;
                s.quarantined = false;
                ++reclaimed;
                ++reclaim_count_;
            }
        }
        return reclaimed;
    }

    template <typename CompleteFn>
    uint32_t reclaim(CompleteFn &&is_complete) {
        return reclaim_slots([&](uint32_t, uint64_t seq) { return is_complete(seq); });
    }

    template <typename SlotCompleteFn>
    bool try_acquire_slots(SlotCompleteFn &&is_complete_slot, uint32_t &out_slot) {
        const uint32_t cap = static_cast<uint32_t>(slots_.size());
        if (cap == 0u) return false;
        (void)reclaim_slots(is_complete_slot);
        for (uint32_t i = 0u; i < cap; ++i) {
            const uint32_t idx = (cursor_ + i) % cap;
            if (!slots_[idx].in_use) {
                slots_[idx].in_use = true;
                slots_[idx].retire_seq = 0ull;
                cursor_ = (idx + 1u) % cap;
                out_slot = idx;
                return true;
            }
        }
        return false;
    }

    template <typename CompleteFn>
    bool try_acquire(CompleteFn &&is_complete, uint32_t &out_slot) {
        return try_acquire_slots([&](uint32_t, uint64_t seq) { return is_complete(seq); }, out_slot);
    }

    template <typename SlotCompleteFn, typename SlotWaitFn>
    bool acquire_with_backpressure_slots(SlotCompleteFn &&is_complete_slot,
                                         SlotWaitFn &&wait_slot,
                                         uint64_t timeout_ns,
                                         uint32_t &out_slot,
                                         bool *out_waited = nullptr) {
        if (out_waited) *out_waited = false;
        if (try_acquire_slots(is_complete_slot, out_slot)) {
            return true;
        }
        ++backpressure_waits_;
        if (out_waited) *out_waited = true;

        const auto deadline =
            (timeout_ns == kTimelineTimeoutInfinite)
                ? std::chrono::steady_clock::time_point::max()
                : (std::chrono::steady_clock::now() + std::chrono::nanoseconds(timeout_ns));

        while (true) {
            if (try_acquire_slots(is_complete_slot, out_slot)) {
                return true;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return false;
            }
            uint32_t oldest_idx = 0u;
            uint64_t oldest = 0ull;
            if (!oldest_in_flight_slot(oldest_idx, oldest)) {
                /* All slots are actively held uncommitted by CPU producers; cannot wait on GPU. */
                return false;
            }
            const uint64_t rem_ns =
                (timeout_ns == kTimelineTimeoutInfinite)
                    ? kTimelineTimeoutInfinite
                    : static_cast<uint64_t>(
                          std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now).count());
            if (!wait_slot(oldest_idx, oldest, rem_ns)) {
                /* The wait may have timed out while the GPU is still executing this
                 * IB.  Quarantine it before returning so a later submit can never
                 * recycle its command memory/arena slot prematurely. */
                if (timeout_ns == kTimelineTimeoutInfinite ||
                    std::chrono::steady_clock::now() >= deadline)
                    quarantine(oldest_idx);
                /* Final reclaim check before failing closed. */
                return try_acquire_slots(is_complete_slot, out_slot);
            }
            /* Defensive guarantee: wait_slot(oldest_idx, oldest) confirmed this exact slot has
             * retired on the GPU; retire it directly even if a cross-ring tag peek lagged, so a
             * ring-tag mismatch can never livelock. */
            if (oldest_idx < slots_.size() && slots_[oldest_idx].in_use &&
                slots_[oldest_idx].retire_seq == oldest) {
                slots_[oldest_idx].in_use = false;
                slots_[oldest_idx].retire_seq = 0ull;
                slots_[oldest_idx].commit_order = 0ull;
                slots_[oldest_idx].quarantined = false;
                ++reclaim_count_;
            }
        }
    }

    template <typename CompleteFn, typename WaitOneFn>
    bool acquire_with_backpressure(CompleteFn &&is_complete,
                                   WaitOneFn &&wait_one,
                                   uint64_t timeout_ns,
                                   uint32_t &out_slot,
                                   bool *out_waited = nullptr) {
        return acquire_with_backpressure_slots(
            [&](uint32_t, uint64_t seq) { return is_complete(seq); },
            [&](uint32_t, uint64_t seq, uint64_t rem) { return wait_one(seq, rem); },
            timeout_ns, out_slot, out_waited);
    }

    void commit(uint32_t slot, uint64_t retire_seq) {
        if (slot < slots_.size() && slots_[slot].in_use && !slots_[slot].quarantined) {
            slots_[slot].retire_seq = retire_seq;
            slots_[slot].commit_order = (retire_seq > 0ull) ? ++next_commit_order_ : 0ull;
        }
    }

    /* Quarantine a slot whose GPU retirement could not be confirmed yet. Keep a
     * committed retire_seq so a later poll can reclaim it after the GPU retires;
     * a zero retire_seq remains permanently pinned because no safe completion
     * predicate exists (for example a deferred submit with no ticket). */
    void quarantine(uint32_t slot, uint64_t retire_seq = 0ull) {
        if (slot < slots_.size()) {
            slots_[slot].in_use = true;
            if (slots_[slot].retire_seq == 0ull && retire_seq != 0ull) {
                slots_[slot].retire_seq = retire_seq;
                slots_[slot].commit_order = ++next_commit_order_;
            }
            slots_[slot].quarantined = true;
        }
    }

    void abort(uint32_t slot) {
        if (slot < slots_.size() && !slots_[slot].quarantined) {
            slots_[slot].in_use = false;
            slots_[slot].retire_seq = 0ull;
            slots_[slot].commit_order = 0ull;
        }
    }

    template <typename SlotCompleteFn, typename SlotWaitFn>
    bool drain_all_slots(SlotCompleteFn &&is_complete_slot,
                         SlotWaitFn &&wait_slot,
                         uint64_t timeout_ns) {
        const auto deadline =
            (timeout_ns == kTimelineTimeoutInfinite)
                ? std::chrono::steady_clock::time_point::max()
                : (std::chrono::steady_clock::now() + std::chrono::nanoseconds(timeout_ns));
        while (true) {
            (void)reclaim_slots(is_complete_slot);
            uint32_t oldest_idx = 0u;
            uint64_t oldest = 0ull;
            if (!oldest_in_flight_slot(oldest_idx, oldest)) {
                return active_in_flight_count() == 0u;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                quarantine(oldest_idx);
                return false;
            }
            const uint64_t rem_ns =
                (timeout_ns == kTimelineTimeoutInfinite)
                    ? kTimelineTimeoutInfinite
                    : static_cast<uint64_t>(
                          std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now).count());
            if (!wait_slot(oldest_idx, oldest, rem_ns)) {
                if (timeout_ns == kTimelineTimeoutInfinite ||
                    std::chrono::steady_clock::now() >= deadline)
                    quarantine(oldest_idx);
                (void)reclaim_slots(is_complete_slot);
                return oldest_in_flight_seq() == 0ull && active_in_flight_count() == 0u;
            }
            if (oldest_idx < slots_.size() && slots_[oldest_idx].in_use &&
                slots_[oldest_idx].retire_seq == oldest) {
                slots_[oldest_idx].in_use = false;
                slots_[oldest_idx].retire_seq = 0ull;
                slots_[oldest_idx].commit_order = 0ull;
                slots_[oldest_idx].quarantined = false;
                ++reclaim_count_;
            }
        }
    }

    template <typename CompleteFn, typename WaitOneFn>
    bool drain_all(CompleteFn &&is_complete, WaitOneFn &&wait_one, uint64_t timeout_ns) {
        return drain_all_slots(
            [&](uint32_t, uint64_t seq) { return is_complete(seq); },
            [&](uint32_t, uint64_t seq, uint64_t rem) { return wait_one(seq, rem); },
            timeout_ns);
    }

private:
    struct Slot {
        uint64_t retire_seq   = 0ull;
        uint64_t commit_order = 0ull;
        bool     in_use       = false;
        bool     quarantined  = false;
    };
    std::vector<Slot> slots_;
    uint32_t cursor_ = 0u;
    uint64_t reclaim_count_ = 0ull;
    uint64_t backpressure_waits_ = 0ull;
    uint64_t next_commit_order_ = 0ull;
};

/*
 * FIFO byte-range ring allocator for transient setBytes: / push-constant staging.
 * Uses a circular queue with monotonic ticket_id -> slot O(1) indexing so
 * alloc, mark_submitted, cancel_uncommitted, and reclaim are all O(1).
 */
class NativeStagingRing {
public:
    struct Slice {
        uint64_t offset     = 0ull;
        uint64_t size       = 0ull;
        uint64_t ticket_id  = 0ull;
    };

    NativeStagingRing() = default;
    explicit NativeStagingRing(uint64_t capacity_bytes, uint64_t alignment = 256ull) {
        reset(capacity_bytes, alignment);
    }

    void reset(uint64_t capacity_bytes, uint64_t alignment = 256ull);
    uint64_t capacity() const { return capacity_; }
    uint64_t used_bytes() const { return used_; }
    size_t live_slices() const { return ring_count_; }

    /* Reclaim all head slices whose retire_seq > 0 && completed_seq >= retire_seq. */
    uint32_t reclaim(uint64_t completed_seq);

    /* Allocate an aligned slice; returns false when ring is full (caller grows or falls back). */
    bool try_alloc(uint64_t size_bytes, uint64_t completed_seq, Slice &out_slice);

    /* Bind a slice (or ticket_id) to a real hardware retirement sequence number in O(1). */
    void mark_submitted(uint64_t ticket_id, uint64_t retire_seq);

    /* Cancel an uncommitted slice in O(1) if recording/submit fails. */
    void cancel_uncommitted(uint64_t ticket_id);

private:
    struct Entry {
        uint64_t offset     = 0ull;
        uint64_t size       = 0ull;
        uint64_t pad        = 0ull;
        uint64_t ticket_id  = 0ull;
        uint64_t retire_seq = 0ull; /* 0 = uncommitted (held by CPU encoder) */
        bool     cancelled  = false;
    };
    Entry *find_ticket_o1(uint64_t ticket_id);
    void ensure_ring_space();

    uint64_t capacity_ = 0ull;
    uint64_t align_ = 256ull;
    uint64_t head_ = 0ull;
    uint64_t tail_ = 0ull;
    uint64_t used_ = 0ull;
    uint64_t next_ticket_ = 1ull;
    std::vector<Entry> ring_;
    size_t ring_head_ = 0u;
    size_t ring_count_ = 0u;
};

/*
 * O(1) amortized monotonic command-buffer generation tracker for contiguous
 * staging-ring watermark reclamation even under out-of-order completion.
 */
class StagingGenTracker {
public:
    void reset();
    uint64_t alloc_gen();
    uint64_t mark_retired(uint64_t gen);
    uint64_t watermark() const { return retired_watermark_; }
    size_t pending_count() const { return count_; }

private:
    void grow();
    uint64_t next_gen_ = 1ull;
    uint64_t head_gen_ = 1ull;
    uint64_t retired_watermark_ = 0ull;
    std::vector<uint8_t> done_;
    size_t head_idx_ = 0u;
    size_t count_ = 0u;
};

/*
 * Multi-chunk O(1) wrapper over NativeStagingRing supporting safe bounded
 * chunk growth before falling back to standalone BO allocations.
 */
class NativeChunkedStagingRing {
public:
    static constexpr uint32_t kDefaultMaxChunks = 16u;

    struct ChunkSlice {
        uint32_t chunk_index = 0u;
        uint64_t offset      = 0ull;
        uint64_t size        = 0ull;
        uint64_t ticket_id   = 0ull;
    };

    void reset(uint64_t alignment = 256ull, uint32_t max_chunks = kDefaultMaxChunks);
    uint32_t add_chunk(uint64_t capacity_bytes);
    bool can_add_chunk() const { return chunks_.size() < max_chunks_; }
    bool try_alloc(uint64_t size_bytes, uint64_t completed_gen, ChunkSlice &out_slice);
    void mark_submitted(uint64_t packed_ticket_id, uint64_t retire_seq);
    void cancel_uncommitted(uint64_t packed_ticket_id);
    uint32_t reclaim(uint64_t completed_gen);

    size_t chunk_count() const { return chunks_.size(); }
    uint64_t total_capacity() const;
    uint64_t total_used_bytes() const;

private:
    uint64_t align_ = 256ull;
    uint32_t max_chunks_ = kDefaultMaxChunks;
    size_t alloc_cursor_ = 0u;
    std::vector<NativeStagingRing> chunks_;
};

struct NativeTimelineSubmitWait {
    NativeTimelineEvent *event = nullptr;
    uint64_t             value = 0;
    uint32_t             flags = 0;
};

struct NativeTimelineSubmitSignal {
    NativeTimelineEvent *event = nullptr;
    uint64_t             value = 0;
    uint32_t             flags = 0;
};

/* True once every signal of a submit is reached. Without a signal nothing can be known. */
static inline bool timeline_signals_reached(const std::vector<NativeTimelineSubmitSignal> &signals,
                                            uint64_t timeout_ns) {
    for (const auto &s : signals) {
        if (!s.event || !s.event->is_valid() ||
            s.event->wait(s.value, timeout_ns, nullptr) != TimelineWaitStatus::Satisfied) return false;
    }
    return !signals.empty();
}

/*
 * Submit PM4 IBs with timeline wait/signal dependencies via RDNA4N_SEL_SUBMIT_TIMELINE.
 * Already-satisfied waits (cached_value() >= wait.value) are elided before trapping
 * into the kernel; unsatisfied waits and all signals are validated (<= kTimelineMaxDeps)
 * and forwarded verbatim.
 */
struct ComputeWaitPlan {
    bool     ok              = true;
    uint32_t elided_ro_waits = 0u;
    bool     needs_cpu_flush = false;
    std::vector<NativeTimelineSubmitWait> cpu_fallback_waits;
    std::vector<NativeTimelineSubmitWait> gpu_submit_waits;
    std::string error;
};

/*
 * Plan pending timeline waits before a Compute batch:
 * - Validates and fails closed on null/invalid or poisoned events.
 * - Filters already-satisfied waits via cached/'GRTL' RO completed_seq() (0 traps).
 * - Preserves unsatisfied waits for direct GPU kernel timeline wait on UMQ/KCQ
 *   when supported (spilling only excess waits > max_gpu_waits to CPU fallback).
 */
ComputeWaitPlan plan_compute_kernel_waits(const std::vector<NativeTimelineSubmitWait> &pending_waits,
                                          bool engine_supports_timeline_waits,
                                          uint32_t max_gpu_waits = kTimelineMaxDeps);

bool prepare_timeline_deps(const std::vector<NativeTimelineSubmitWait> &waits,
                           const std::vector<NativeTimelineSubmitSignal> &signals,
                           std::vector<NativeTimelineDep> &out_waits,
                           std::vector<NativeTimelineDep> &out_signals,
                           uint32_t *out_elided_waits,
                           std::string &out_error);

bool submit_with_timelines(const NativeTimelineBackendOps &ops,
                           uint32_t ctx_id,
                           const NativeSubmitIb *ibs,
                           uint32_t num_ibs,
                           const std::vector<NativeTimelineSubmitWait> &waits,
                           const std::vector<NativeTimelineSubmitSignal> &signals,
                           uint64_t timeout_ns,
                           NativeTimelineSubmitOut &out,
                           uint32_t *out_elided_waits,
                           std::string &out_error);

/* ---- 3-Way Pending GPU Tickets & Cross-Engine Ordering Planner ---- */

enum class PendingGpuEngine : uint8_t {
    Compute = 0,
    Sdma    = 1,
    Gfx     = 2,
};

struct PendingGpuTicket {
    PendingGpuEngine engine     = PendingGpuEngine::Compute;
    uint64_t         seqno      = 0ull;
    uint64_t         comp_seqno = 0ull; /* Optional gang ACE compute ticket for Gfx */
};

/* Default-ON gate for asynchronous render pass submission (kill-switch: GARNET_NATIVE_ASYNC_RENDER="0").
 * WindowServer always returns false regardless of environment override. */
bool native_async_render_ready(bool is_windowserver, const char *env_override = nullptr);

/* Fast-path eligibility predicate for empty command buffers: completes synchronously
 * inside commit only when the queue is idle and no handlers could re-enter caller locks. */
bool native_cb_can_fastpath_empty(bool has_batches,
                                  bool has_pending_drawables,
                                  bool has_post_retire_callbacks,
                                  bool has_unsatisfied_waits,
                                  bool has_queue_in_flight,
                                  bool has_handlers);

struct QueueEngineState {
    uint64_t last_compute_seq    = 0ull;
    uint64_t last_sdma_seq       = 0ull;
    uint64_t last_gfx_seq        = 0ull;
    uint64_t last_gfx_comp_seq   = 0ull;
    uint64_t last_compute_tl_val = 0ull;
    uint64_t last_sdma_tl_val    = 0ull;
    uint64_t last_gfx_tl_val     = 0ull;
};

struct CrossEngineCaps {
    bool has_kernel_timeline_dag    = false;
    bool sdma_supports_timeline_dag = false;
    bool target_supports_timeline   = true;
};

struct CrossEngineOrderPlan {
    bool     wait_compute_cpu         = false;
    uint64_t compute_cpu_seq          = 0ull;
    bool     wait_sdma_cpu            = false;
    uint64_t sdma_cpu_seq             = 0ull;
    bool     wait_gfx_cpu             = false;
    uint64_t gfx_cpu_seq              = 0ull;
    uint64_t gfx_comp_cpu_seq         = 0ull;
    uint64_t gpu_timeline_wait_val    = 0ull;
    bool     emit_gpu_timeline_signal = false;

    bool has_cpu_wait() const {
        return wait_compute_cpu || wait_sdma_cpu || wait_gfx_cpu;
    }
};

/* Compute the minimal safe cross-engine barrier plan before submitting work on `target`.
 * Prefers GPU-side timeline DAG waits whenever both producer and target support kernel
 * timeline syncobjs; falls back honestly to CPU seqno waits otherwise. */
CrossEngineOrderPlan plan_cross_engine_order(PendingGpuEngine target,
                                             const QueueEngineState &state,
                                             const CrossEngineCaps &caps);

/* Clear any engine's cross-engine watermarks whose recorded queue timeline value has
 * already been signaled on the GPU (lock-free RO 'GRTL' page read). Preserves unsignaled
 * entries, non-timeline (tl_val == 0) entries, and GFX gang passes (last_gfx_comp_seq != 0)
 * so pure-GFX / pure-Compute queues return to Same-VMID UMQ after cross-engine work retires. */
inline bool clear_retired_queue_engine_watermarks(QueueEngineState &state,
                                                  uint64_t signaled_tl_val) {
    if (signaled_tl_val == 0ull) return false;
    bool cleared = false;
    if (state.last_compute_tl_val != 0ull && signaled_tl_val >= state.last_compute_tl_val) {
        state.last_compute_seq = 0ull;
        state.last_compute_tl_val = 0ull;
        cleared = true;
    }
    if (state.last_sdma_tl_val != 0ull && signaled_tl_val >= state.last_sdma_tl_val) {
        state.last_sdma_seq = 0ull;
        state.last_sdma_tl_val = 0ull;
        cleared = true;
    }
    if (state.last_gfx_tl_val != 0ull && state.last_gfx_comp_seq == 0ull &&
        signaled_tl_val >= state.last_gfx_tl_val) {
        state.last_gfx_seq = 0ull;
        state.last_gfx_tl_val = 0ull;
        cleared = true;
    }
    return cleared;
}

/* Multi-ring tagged seqno helpers & deferred BO retirement queue (tested offline).
 * Keeps BOs mapped and alive until all submitted Compute, SDMA, and GFX rings at
 * dealloc time have retired, preventing UTCL2 VM faults on async/argbuf deallocs. */
inline constexpr uint64_t kDeferredSeqRingTagMask = (0x1Full << 59);

inline bool tagged_seqno_ge(uint64_t retired, uint64_t target) {
    if (target == 0ull) return true;
    if (retired == 0ull) return false;
    if ((retired & kDeferredSeqRingTagMask) != (target & kDeferredSeqRingTagMask)) return false;
    return (retired & ~kDeferredSeqRingTagMask) >= (target & ~kDeferredSeqRingTagMask);
}

inline void advance_atomic_tagged_seqno(std::atomic<uint64_t> &slot, uint64_t seq) {
    if (seq == 0ull) return;
    uint64_t cur = slot.load(std::memory_order_acquire);
    while (true) {
        if ((cur & kDeferredSeqRingTagMask) == (seq & kDeferredSeqRingTagMask) &&
            (cur & ~kDeferredSeqRingTagMask) >= (seq & ~kDeferredSeqRingTagMask)) {
            return;
        }
        if (slot.compare_exchange_weak(cur, seq, std::memory_order_acq_rel,
                                       std::memory_order_acquire)) {
            return;
        }
    }
}

struct MultiRingFence {
    uint64_t compute_seq = 0ull;
    uint64_t sdma_seq = 0ull;
    uint64_t gfx_seq = 0ull;
    uint64_t gfx_comp_seq = 0ull;

    bool satisfied_by(const MultiRingFence &completed) const {
        return tagged_seqno_ge(completed.compute_seq, compute_seq) &&
               tagged_seqno_ge(completed.sdma_seq, sdma_seq) &&
               tagged_seqno_ge(completed.gfx_seq, gfx_seq) &&
               tagged_seqno_ge(completed.gfx_comp_seq, gfx_comp_seq);
    }
};

template <typename BoT>
class MultiRingDeferredBoQueue {
public:
    struct Entry {
        BoT bo{};
        MultiRingFence fence{};
        std::function<void()> on_retire;
    };

    template <typename SatisfiedFn, typename FreeFn>
    void reclaim_if(SatisfiedFn &&is_satisfied,
                    FreeFn &&free_fn,
                    std::vector<std::function<void()>> &out_callbacks) {
        size_t w = 0u;
        for (size_t i = 0u; i < pending_.size(); ++i) {
            if (is_satisfied(pending_[i].fence)) {
                free_fn(pending_[i].bo);
                if (pending_[i].on_retire) {
                    out_callbacks.push_back(std::move(pending_[i].on_retire));
                }
            } else {
                if (w != i) pending_[w] = std::move(pending_[i]);
                ++w;
            }
        }
        pending_.resize(w);
    }

    template <typename FreeFn>
    void reclaim(const MultiRingFence &completed,
                 FreeFn &&free_fn,
                 std::vector<std::function<void()>> &out_callbacks) {
        reclaim_if([&](const MultiRingFence &f) { return f.satisfied_by(completed); },
                   free_fn, out_callbacks);
    }

    template <typename SatisfiedFn, typename FreeFn>
    void enqueue_or_free_if(BoT &bo,
                            const MultiRingFence &submitted,
                            SatisfiedFn &&is_satisfied,
                            FreeFn &&free_fn,
                            std::vector<std::function<void()>> &out_callbacks,
                            std::function<void()> on_retire = {},
                            bool force_defer = false) {
        reclaim_if(is_satisfied, free_fn, out_callbacks);
        if (!force_defer && is_satisfied(submitted)) {
            free_fn(bo);
            bo = {};
            if (on_retire) out_callbacks.push_back(std::move(on_retire));
            return;
        }
        Entry e;
        e.bo = bo;
        e.fence = submitted;
        e.on_retire = std::move(on_retire);
        pending_.push_back(std::move(e));
        bo = {};
    }

    template <typename FreeFn>
    void enqueue_or_free(BoT &bo,
                         const MultiRingFence &submitted,
                         const MultiRingFence &completed,
                         FreeFn &&free_fn,
                         std::vector<std::function<void()>> &out_callbacks,
                         std::function<void()> on_retire = {},
                         bool force_defer = false) {
        enqueue_or_free_if(
            bo, submitted, [&](const MultiRingFence &f) { return f.satisfied_by(completed); },
            free_fn, out_callbacks, std::move(on_retire), force_defer);
    }

    template <typename FreeFn>
    void drain_all(FreeFn &&free_fn, std::vector<std::function<void()>> &out_callbacks) {
        for (auto &e : pending_) {
            free_fn(e.bo);
            if (e.on_retire) out_callbacks.push_back(std::move(e.on_retire));
        }
        pending_.clear();
    }

    size_t pending_count() const { return pending_.size(); }

private:
    std::vector<Entry> pending_;
};

/* Pure decision helpers shared by ObjC command/render paths (tested offline):
 * 1. Only staged (non-ioaccel_vram) IOSurface writes require scheduleAtRetire.
 * 2. A render target clear only overwrites the whole surface when not area-limited. */
inline bool iosurface_write_needs_staged_retire(bool has_iosurface, bool is_ioaccel_vram) {
    return has_iosurface && !is_ioaccel_vram;
}

inline bool render_clear_overwrites_whole(bool area_limited,
                                          bool is_load_clear,
                                          uint64_t mip_w,
                                          uint64_t mip_h,
                                          uint64_t target_w,
                                          uint64_t target_h) {
    return !area_limited && is_load_clear && mip_w <= target_w && mip_h <= target_h;
}

/* Bounded thread-safe LRU cache for imported cross-process timeline syncobjs
 * keyed by kernel export token, avoiding per-frame import/destroy ioctl churn. */
class ExternalFenceLruCache {
public:
    explicit ExternalFenceLruCache(size_t capacity = 64u) : cap_(capacity ? capacity : 1u) {}

    std::shared_ptr<NativeTimelineEvent> find(uint64_t token) {
        if (token == 0ull) return {};
        std::lock_guard<std::mutex> lock(mu_);
        for (size_t i = 0u; i < entries_.size(); ++i) {
            if (entries_[i].token == token) {
                entries_[i].stamp = ++clock_;
                return entries_[i].event;
            }
        }
        return {};
    }

    void put(uint64_t token, std::shared_ptr<NativeTimelineEvent> ev) {
        if (token == 0ull || !ev) return;
        std::lock_guard<std::mutex> lock(mu_);
        for (auto &e : entries_) {
            if (e.token == token) {
                e.event = std::move(ev);
                e.stamp = ++clock_;
                return;
            }
        }
        if (entries_.size() < cap_) {
            entries_.push_back({token, std::move(ev), ++clock_});
            return;
        }
        size_t victim = 0u;
        for (size_t i = 1u; i < entries_.size(); ++i) {
            if (entries_[i].stamp < entries_[victim].stamp) victim = i;
        }
        entries_[victim] = {token, std::move(ev), ++clock_};
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mu_);
        entries_.clear();
    }

    size_t size() const {
        std::lock_guard<std::mutex> lock(mu_);
        return entries_.size();
    }

private:
    struct Entry {
        uint64_t token = 0ull;
        std::shared_ptr<NativeTimelineEvent> event;
        uint64_t stamp = 0ull;
    };
    mutable std::mutex mu_;
    size_t cap_ = 64u;
    uint64_t clock_ = 0ull;
    std::vector<Entry> entries_;
};

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_SYNC_H */
