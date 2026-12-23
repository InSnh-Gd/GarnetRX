// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Pure freestanding BootKC deferred-VFS state machine & readiness predicate.
// Coordinates deterministic IOBSD resource-matching notifications with the
// mandatory fail-closed root_mounted() guard, once-only dispatch, and
// teardown-safe notifier removal + in-flight drain.
#pragma once

#include <stdint.h>

namespace garnet_vfs {

inline bool root_mounted_check(bool hasIobsd, bool hasRootVnode) {
    return hasIobsd && hasRootVnode;
}

enum class DeferredVfsAction : uint32_t {
    kNone                  = 0u,
    kDeferUntilRootMounted = 1u,
    kRunOnce               = 2u,
    kAlreadyTriggered      = 3u,
    kStopping              = 4u,
};

struct DeferredVfsState {
    static constexpr uint32_t kMaxRootMountRetries = 200u; // 200 * 50 ms = 10 s bounded wait after IOBSD

    uint32_t notifierArmed  { 0u };
    uint32_t iobsdPublished { 0u };
    uint32_t triggeredOnce  { 0u };
    uint32_t stopping       { 0u };
    uint32_t inFlight       { 0u };
    uint32_t retryCount     { 0u };

    void reset() {
        __atomic_store_n(&notifierArmed,  0u, __ATOMIC_RELAXED);
        __atomic_store_n(&iobsdPublished, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&triggeredOnce,  0u, __ATOMIC_RELAXED);
        __atomic_store_n(&stopping,       0u, __ATOMIC_RELAXED);
        __atomic_store_n(&inFlight,       0u, __ATOMIC_RELAXED);
        __atomic_store_n(&retryCount,     0u, __ATOMIC_RELEASE);
    }

    // Marks the IOBSD matching notification armed. Returns true iff newly armed
    // while not stopping (guards against duplicate registration).
    bool mark_notifier_armed() {
        if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) != 0u) return false;
        return __atomic_exchange_n(&notifierArmed, 1u, __ATOMIC_ACQ_REL) == 0u;
    }

    // Invoked from the IOBSD matching notification callback (synchronously if
    // IOBSD was already published, or asynchronously when bsd_init publishes it).
    // Returns true iff the caller should schedule deferred VFS work.
    bool on_iobsd_published() {
        __atomic_store_n(&iobsdPublished, 1u, __ATOMIC_RELEASE);
        if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) != 0u) return false;
        return __atomic_load_n(&triggeredOnce, __ATOMIC_ACQUIRE) == 0u;
    }

    // Enters a deferred VFS worker execution; prevents teardown UAF via inFlight.
    bool enter_dispatch() {
        if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) != 0u) return false;
        __atomic_fetch_add(&inFlight, 1u, __ATOMIC_ACQ_REL);
        if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) != 0u) {
            __atomic_fetch_sub(&inFlight, 1u, __ATOMIC_ACQ_REL);
            return false;
        }
        return true;
    }

    void leave_dispatch() {
        __atomic_fetch_sub(&inFlight, 1u, __ATOMIC_ACQ_REL);
    }

    // Evaluates whether deferred VFS work should run now, retry while waiting
    // for vfs_rootvnode(), or stop. Guarantees at-most-once execution and never
    // consumes the once-flag while rootMounted is false.
    DeferredVfsAction try_claim_once(bool rootMounted) {
        if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) != 0u) {
            return DeferredVfsAction::kStopping;
        }
        if (__atomic_load_n(&triggeredOnce, __ATOMIC_ACQUIRE) != 0u) {
            return DeferredVfsAction::kAlreadyTriggered;
        }
        if (!rootMounted) {
            const uint32_t n = __atomic_fetch_add(&retryCount, 1u, __ATOMIC_ACQ_REL);
            return (n < kMaxRootMountRetries)
                       ? DeferredVfsAction::kDeferUntilRootMounted
                       : DeferredVfsAction::kNone;
        }
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&triggeredOnce, &expected, 1u,
                                        /*weak=*/false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return DeferredVfsAction::kRunOnce;
        }
        return DeferredVfsAction::kAlreadyTriggered;
    }

    // Idempotent teardown latch called from stop() and free(). Returns true on
    // the single transition that owns removing the armed IONotifier.
    bool begin_teardown() {
        __atomic_store_n(&stopping, 1u, __ATOMIC_SEQ_CST);
        return __atomic_exchange_n(&notifierArmed, 0u, __ATOMIC_ACQ_REL) != 0u;
    }

    bool has_in_flight() const {
        return __atomic_load_n(&inFlight, __ATOMIC_ACQUIRE) != 0u;
    }
    bool is_iobsd_published() const {
        return __atomic_load_n(&iobsdPublished, __ATOMIC_ACQUIRE) != 0u;
    }
    bool is_triggered() const {
        return __atomic_load_n(&triggeredOnce, __ATOMIC_ACQUIRE) != 0u;
    }
    bool is_stopping() const {
        return __atomic_load_n(&stopping, __ATOMIC_ACQUIRE) != 0u;
    }
};

} // namespace garnet_vfs
