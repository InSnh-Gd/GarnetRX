// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_app_policy_pure.h: Pure G4 application access policy — default-allow
// with opt-in strict allowlist (32 entries), persistent denylist (64 entries),
// per-app strike table (3 strikes), QueryInfo VRAM budget reporting,
// close_vram_return_ok and the close-time unmap sweep are keyed on apps_on(),
// visible-VRAM cap on small BAR, and refusal log rate limiter.

#pragma once

#include <stdint.h>

#include "../GarnetAppKey.h"
#include "../GarnetNativeABI.h"
#include "garnet_latch_pure.h"
#include "garnet_multisession_pure.h"
#include "native_open_policy_pure.h"

namespace rdna4native { namespace g4 {

using rdna4latch::kLatchUnset;
using rdna4latch::kLatchOff;
using rdna4latch::kLatchOn;

constexpr uint32_t kActAppAllow     = 104u;
constexpr uint32_t kActAppDeny      = 110u;
constexpr uint32_t kMaxEntries      = 32u;
constexpr uint32_t kMaxDenyEntries  = 64u;
constexpr uint32_t kListPerPage     = 8u;
constexpr uint32_t kListPages       = kMaxEntries / kListPerPage;
constexpr uint32_t kDenyListPages   = kMaxDenyEntries / kListPerPage;
constexpr uint32_t kOutN            = g2::kOutN;
constexpr uint32_t kStrikeLimit     = 3u;
constexpr uint32_t kStrikeSlots     = 4u;
constexpr uint64_t kVideoHelperStrikeDecayNs = 300ull * 1000000000ull;
constexpr uint64_t kVideoHelperCooldownNs    = 60ull * 1000000000ull;
constexpr uint32_t kUnmapMaxPerBo   = 256u;
constexpr uint32_t kLogPerSec       = 5u;
constexpr uint64_t kAppVisDefault   = 64ull << 20;
constexpr uint32_t kAppVisMinMiB    = 16u;
constexpr uint32_t kAppVisMaxMiB    = 128u;

enum AllowStatus : uint32_t {
    kAllowOk       = 0u,
    kAllowOff      = 1u,
    kAllowBadArg   = 2u,
    kAllowExists   = 3u,
    kAllowFull     = 4u,
    kAllowNotFound = 5u,
};

enum CallClass : uint32_t {
    kCallOther    = 0u,
    kCallReadRegs = 1u,
    kCallScanout  = 2u,
};

constexpr uint32_t latch_value(bool present, uint32_t val) {
    return (!present || val != 0u) ? kLatchOn : kLatchOff;
}

constexpr uint32_t strict_latch_value(bool present, uint32_t val) {
    return (present && val == 1u) ? kLatchOn : kLatchOff;
}

constexpr bool latch_is_on(uint32_t latch) {
    return latch == kLatchOn;
}

constexpr bool apps_enabled(bool appsLatch, bool multiLatch) {
    return appsLatch && multiLatch;
}

constexpr bool is_g4_action(uint32_t action) {
    return action == kActAppAllow || action == kActAppDeny;
}

constexpr bool action_admitted(bool roleOn, uint32_t action) {
    return roleOn && is_g4_action(action);
}

constexpr bool args_ok(uint32_t action, uint64_t arg) {
    const uint32_t op = rdna4a_op(arg);
    const uint64_t pl = rdna4a_payload(arg);
    if (action == kActAppAllow) {
        if (op == RDNA4A_OP_ADD || op == RDNA4A_OP_REMOVE) return pl != 0ull;
        if (op == RDNA4A_OP_LIST)    return pl < kListPages;
        if (op == RDNA4A_OP_STRIKES) return pl == 0ull;
        return false;
    }
    if (action == kActAppDeny) {
        if (op == RDNA4A_OP_ADD || op == RDNA4A_OP_REMOVE) return pl != 0ull;
        if (op == RDNA4A_OP_LIST)  return pl < kDenyListPages;
        if (op == RDNA4A_OP_CLEAR) return pl == 0ull;
        return false;
    }
    return false;
}

constexpr bool native_exempt(bool roleOn, uint32_t action, uint64_t arg) {
    return action_admitted(roleOn, action) && args_ok(action, arg);
}

constexpr bool app_call_allowed(bool isApp, uint32_t callClass) {
    if (!isApp) return true;
    return callClass == kCallOther;
}

// ---- Lock-free key-set helpers (allowlist & denylist) ----------------------
inline bool keyset_contains(const uint64_t *list, uint32_t cap, uint64_t key) {
    if (key == 0ull || (key & ~RDNA4A_KEY_MASK) != 0ull) return false;
    for (uint32_t i = 0u; i < cap; ++i) {
        if (__atomic_load_n(&list[i], __ATOMIC_ACQUIRE) == key) return true;
    }
    return false;
}

inline uint32_t keyset_count(const uint64_t *list, uint32_t cap) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < cap; ++i) {
        if (__atomic_load_n(&list[i], __ATOMIC_ACQUIRE) != 0ull) ++n;
    }
    return n;
}

template <class Hook>
inline uint32_t keyset_add_h(uint64_t *list, uint32_t cap, uint64_t key, Hook &&hook) {
    if (key == 0ull || (key & ~RDNA4A_KEY_MASK) != 0ull) return kAllowBadArg;
    if (keyset_contains(list, cap, key)) return kAllowExists;
    hook(0u);
    for (uint32_t tries = 0u; tries < 4u; ++tries) {
        uint32_t claimed = cap;
        for (uint32_t i = 0u; i < cap; ++i) {
            uint64_t expected = 0ull;
            if (__atomic_compare_exchange_n(&list[i], &expected, key, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                claimed = i;
                break;
            }
            if (expected == key) return kAllowExists;
        }
        if (claimed == cap) continue;
        hook(1u);
        // Deduplicate: lowest slot wins; retreat if a rival won a lower slot,
        // and clear any higher duplicate slots.
        bool lowerExists = false;
        for (uint32_t j = 0u; j < claimed; ++j) {
            if (__atomic_load_n(&list[j], __ATOMIC_ACQUIRE) == key) {
                lowerExists = true;
                break;
            }
        }
        if (lowerExists) {
            uint64_t exp = key;
            (void)__atomic_compare_exchange_n(&list[claimed], &exp, 0ull, false,
                                              __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            return kAllowExists;
        }
        for (uint32_t j = claimed + 1u; j < cap; ++j) {
            uint64_t exp = key;
            (void)__atomic_compare_exchange_n(&list[j], &exp, 0ull, false,
                                              __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        }
        return kAllowOk;
    }
    return keyset_contains(list, cap, key) ? kAllowExists : kAllowFull;
}

inline uint32_t keyset_remove(uint64_t *list, uint32_t cap, uint64_t key) {
    if (key == 0ull || (key & ~RDNA4A_KEY_MASK) != 0ull) return kAllowBadArg;
    bool removed = false;
    for (uint32_t i = 0u; i < cap; ++i) {
        uint64_t exp = key;
        if (__atomic_compare_exchange_n(&list[i], &exp, 0ull, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            removed = true;
        }
    }
    return removed ? kAllowOk : kAllowNotFound;
}

inline void keyset_clear(uint64_t *list, uint32_t cap) {
    for (uint32_t i = 0u; i < cap; ++i) {
        __atomic_store_n(&list[i], 0ull, __ATOMIC_RELEASE);
    }
}

inline bool al_contains(const uint64_t *list, uint64_t key) {
    return keyset_contains(list, kMaxEntries, key);
}
inline uint32_t al_count(const uint64_t *list) {
    return keyset_count(list, kMaxEntries);
}
template <class Hook>
inline uint32_t al_add_h(uint64_t *list, uint64_t key, Hook &&hook) {
    return keyset_add_h(list, kMaxEntries, key, hook);
}
inline uint32_t al_add(uint64_t *list, uint64_t key) {
    return al_add_h(list, key, [](uint32_t) {});
}
inline uint32_t al_remove(uint64_t *list, uint64_t key) {
    return keyset_remove(list, kMaxEntries, key);
}

inline bool dl_contains(const uint64_t *list, uint64_t key) {
    return keyset_contains(list, kMaxDenyEntries, key);
}
inline uint32_t dl_count(const uint64_t *list) {
    return keyset_count(list, kMaxDenyEntries);
}
inline uint32_t dl_add(uint64_t *list, uint64_t key) {
    return keyset_add_h(list, kMaxDenyEntries, key, [](uint32_t) {});
}
inline uint32_t dl_remove(uint64_t *list, uint64_t key) {
    return keyset_remove(list, kMaxDenyEntries, key);
}
inline void dl_clear(uint64_t *list) {
    keyset_clear(list, kMaxDenyEntries);
}

// ---- Per-app strike table --------------------------------------------------
struct StrikeTab {
    uint64_t key[kStrikeSlots];
    uint32_t cnt[kStrikeSlots];
    uint64_t lastNs[kStrikeSlots];
};

inline uint32_t strike_count(const StrikeTab &t, uint64_t key) {
    if (key == 0ull) return 0u;
    for (uint32_t i = 0u; i < kStrikeSlots; ++i) {
        if (__atomic_load_n(&t.key[i], __ATOMIC_ACQUIRE) == key) {
            return __atomic_load_n(&t.cnt[i], __ATOMIC_ACQUIRE);
        }
    }
    return 0u;
}

inline uint32_t strike_add_at(StrikeTab &t, uint64_t key, uint64_t nowNs) {
    if (key == 0ull) return kStrikeLimit;
    for (uint32_t i = 0u; i < kStrikeSlots; ++i) {
        uint64_t cur = __atomic_load_n(&t.key[i], __ATOMIC_ACQUIRE);
        if (cur == key) {
            __atomic_store_n(&t.lastNs[i], nowNs, __ATOMIC_RELEASE);
            return __atomic_add_fetch(&t.cnt[i], 1u, __ATOMIC_ACQ_REL);
        }
        if (cur == 0ull) {
            uint64_t exp = 0ull;
            if (__atomic_compare_exchange_n(&t.key[i], &exp, key, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ||
                exp == key) {
                __atomic_store_n(&t.lastNs[i], nowNs, __ATOMIC_RELEASE);
                return __atomic_add_fetch(&t.cnt[i], 1u, __ATOMIC_ACQ_REL);
            }
        }
    }
    // Check once more if a racing thread inserted into a later slot.
    for (uint32_t i = 0u; i < kStrikeSlots; ++i) {
        if (__atomic_load_n(&t.key[i], __ATOMIC_ACQUIRE) == key) {
            __atomic_store_n(&t.lastNs[i], nowNs, __ATOMIC_RELEASE);
            return __atomic_add_fetch(&t.cnt[i], 1u, __ATOMIC_ACQ_REL);
        }
    }
    return kStrikeLimit; // Table full: fail closed
}

inline uint32_t strike_add(StrikeTab &t, uint64_t key) {
    return strike_add_at(t, key, 0ull);
}

constexpr bool strike_refused(uint32_t strikes) {
    return strikes >= kStrikeLimit;
}

constexpr uint64_t strike_elapsed_ns(uint64_t lastNs, uint64_t nowNs) {
    return (nowNs >= lastNs) ? (nowNs - lastNs) : 0ull;
}

/* Decay idle video-helper strikes after 5 minutes and clear them after 60 s cooldown. */
inline void strike_decay_and_reset(StrikeTab &t, uint64_t key, uint64_t nowNs,
                                   bool isVideoHelper, bool *resetOut = nullptr) {
    if (resetOut) *resetOut = false;
    if (key == 0ull || !isVideoHelper) return;
    for (uint32_t i = 0u; i < kStrikeSlots; ++i) {
        if (__atomic_load_n(&t.key[i], __ATOMIC_ACQUIRE) != key) continue;
        uint32_t cur = __atomic_load_n(&t.cnt[i], __ATOMIC_ACQUIRE);
        if (cur == 0u) continue;
        const uint64_t lastNs = __atomic_load_n(&t.lastNs[i], __ATOMIC_ACQUIRE);
        const uint64_t elapsed = strike_elapsed_ns(lastNs, nowNs);
        const bool decayed = lastNs != 0ull && elapsed >= kVideoHelperStrikeDecayNs;
        const bool cooled = strike_refused(cur) && lastNs != 0ull &&
                            elapsed >= kVideoHelperCooldownNs;
        if (!decayed && !cooled) continue;
        if (__atomic_compare_exchange_n(&t.cnt[i], &cur, 0u, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&t.lastNs[i], 0ull, __ATOMIC_RELEASE);
            if (resetOut) *resetOut = true;
        }
        return;
    }
}

inline uint64_t strike_last_ns(const StrikeTab &t, uint64_t key) {
    if (key == 0ull) return 0ull;
    for (uint32_t i = 0u; i < kStrikeSlots; ++i) {
        if (__atomic_load_n(&t.key[i], __ATOMIC_ACQUIRE) == key) {
            return __atomic_load_n(&t.lastNs[i], __ATOMIC_ACQUIRE);
        }
    }
    return 0ull;
}

inline void strike_clear(StrikeTab &t, uint64_t key) {
    if (key == 0ull) return;
    for (uint32_t i = 0u; i < kStrikeSlots; ++i) {
        if (__atomic_load_n(&t.key[i], __ATOMIC_ACQUIRE) == key) {
            __atomic_store_n(&t.cnt[i], 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&t.lastNs[i], 0ull, __ATOMIC_RELEASE);
            return;
        }
    }
}

/*
 * Effective refusal and recovery decision for a caller with `strikes`:
 * ordinary apps remain refused permanently at 3 strikes; video helpers are
 * refused during a 60 s cooldown after the 3rd strike and admitted again once
 * it expires (or after 5 minutes idle decay). `resetOut` signals that the
 * helper's stored strike entry should be cleared.
 */
constexpr bool strike_effective_refused(uint32_t strikes, uint64_t lastStrikeNs,
                                        uint64_t nowNs, bool isVideoHelper,
                                        bool *resetOut = nullptr) {
    if (resetOut) *resetOut = false;
    if (!strike_refused(strikes)) return false;
    if (!isVideoHelper) return true;
    const uint64_t elapsed = strike_elapsed_ns(lastStrikeNs, nowNs);
    if (lastStrikeNs != 0ull && (elapsed >= kVideoHelperCooldownNs ||
                                 elapsed >= kVideoHelperStrikeDecayNs)) {
        if (resetOut) *resetOut = true;
        return false;
    }
    return true;
}

/* Full admission wrapper for a named caller; helpers recover after cooldown/decay. */
inline bool strike_admit_named(bool listed, uint32_t strikes, uint64_t lastStrikeNs,
                               uint64_t nowNs, const char *comm, bool strict = false,
                               bool denied = false, bool *resetOut = nullptr) {
    const bool helper = rdna4native::policy::video_helper_name(comm);
    bool reset = false;
    const bool refused = strike_effective_refused(strikes, lastStrikeNs, nowNs, helper, &reset);
    if (resetOut) *resetOut = reset || refused;
    if (denied || (!listed && strict)) return false;
    return !refused;
}

constexpr bool app_admit(bool listed, uint32_t strikes, bool strict = false, bool denied = false) {
    return !denied && (listed || !strict) && !strike_refused(strikes);
}

// ---- Allowlist & denylist verb executors -----------------------------------
inline uint32_t verb_run(bool roleOn, uint64_t *list, uint64_t arg,
                         uint64_t o[kOutN], const StrikeTab *strikes = nullptr) {
    for (uint32_t i = 0u; i < kOutN; ++i) o[i] = 0ull;
    if (!roleOn) { o[0] = kAllowOff; return kAllowOff; }
    if (!args_ok(kActAppAllow, arg)) { o[0] = kAllowBadArg; return kAllowBadArg; }

    const uint32_t op = rdna4a_op(arg);
    const uint64_t pl = rdna4a_payload(arg);
    uint32_t rc = kAllowBadArg;
    if (op == RDNA4A_OP_ADD) {
        rc = al_add(list, pl);
        o[4] = pl;
    } else if (op == RDNA4A_OP_REMOVE) {
        rc = al_remove(list, pl);
        o[4] = pl;
    } else if (op == RDNA4A_OP_LIST) {
        rc = kAllowOk;
        const uint32_t base = static_cast<uint32_t>(pl) * kListPerPage;
        for (uint32_t i = 0u; i < kListPerPage && (base + i) < kMaxEntries; ++i) {
            o[4u + i] = __atomic_load_n(&list[base + i], __ATOMIC_ACQUIRE);
        }
    } else if (op == RDNA4A_OP_STRIKES) {
        rc = kAllowOk;
        if (strikes != nullptr) {
            for (uint32_t i = 0u; i < kStrikeSlots; ++i) {
                o[4u + 2u * i] = __atomic_load_n(&strikes->key[i], __ATOMIC_ACQUIRE);
                o[5u + 2u * i] = __atomic_load_n(&strikes->cnt[i], __ATOMIC_ACQUIRE);
            }
        }
        o[12] = kStrikeLimit;
    }
    o[0] = rc;
    o[1] = al_count(list);
    o[2] = op;
    o[3] = kMaxEntries;
    return rc;
}

inline uint32_t deny_verb_run(bool roleOn, uint64_t *deny, uint64_t arg, uint64_t o[kOutN]) {
    for (uint32_t i = 0u; i < kOutN; ++i) o[i] = 0ull;
    if (!roleOn) { o[0] = kAllowOff; return kAllowOff; }
    if (!args_ok(kActAppDeny, arg)) { o[0] = kAllowBadArg; return kAllowBadArg; }

    const uint32_t op = rdna4a_op(arg);
    const uint64_t pl = rdna4a_payload(arg);
    uint32_t rc = kAllowBadArg;
    if (op == RDNA4A_OP_ADD) {
        rc = dl_add(deny, pl);
        o[4] = pl;
    } else if (op == RDNA4A_OP_REMOVE) {
        rc = dl_remove(deny, pl);
        o[4] = pl;
    } else if (op == RDNA4A_OP_LIST) {
        rc = kAllowOk;
        const uint32_t base = static_cast<uint32_t>(pl) * kListPerPage;
        for (uint32_t i = 0u; i < kListPerPage && (base + i) < kMaxDenyEntries; ++i) {
            o[4u + i] = __atomic_load_n(&deny[base + i], __ATOMIC_ACQUIRE);
        }
    } else if (op == RDNA4A_OP_CLEAR) {
        dl_clear(deny);
        rc = kAllowOk;
    }
    o[0] = rc;
    o[1] = dl_count(deny);
    o[2] = op;
    o[3] = kMaxDenyEntries;
    return rc;
}

// ---- QueryInfo budget report -----------------------------------------------
struct BudgetReport {
    uint32_t flags;
    uint64_t cap;
    uint64_t avail;
};

constexpr BudgetReport budget_report(bool multiOn, bool isWs, bool isApp,
                                     uint64_t othersHeld, uint64_t poolTotal,
                                     uint64_t poolFree, uint64_t ptHeld) {
    if (!multiOn || isWs) return BudgetReport{ 0u, 0ull, 0ull };
    const uint32_t fl = static_cast<uint32_t>(RDNA4N_BUDGET_VALID) |
                        (isApp ? static_cast<uint32_t>(RDNA4N_BUDGET_APP) : 0u);
    const uint64_t cap   = g2::app_vram_cap(poolTotal, poolFree, othersHeld, ptHeld);
    const uint64_t avail = g2::app_vram_avail(cap, othersHeld, poolFree);
    return BudgetReport{ fl, cap, avail };
}

inline void budget_pack(const BudgetReport &r, uint32_t reserved[8]) {
    reserved[RDNA4N_INFO_R_BUDGET_FLAGS]    = r.flags;
    reserved[RDNA4N_INFO_R_BUDGET_CAP_LO]   = static_cast<uint32_t>(r.cap & 0xFFFFFFFFull);
    reserved[RDNA4N_INFO_R_BUDGET_CAP_HI]   = static_cast<uint32_t>(r.cap >> 32);
    reserved[RDNA4N_INFO_R_BUDGET_AVAIL_LO] = static_cast<uint32_t>(r.avail & 0xFFFFFFFFull);
    reserved[RDNA4N_INFO_R_BUDGET_AVAIL_HI] = static_cast<uint32_t>(r.avail >> 32);
}

// ---- Close-time visible-VRAM safety & unmap sweep --------------------------
constexpr bool close_vram_return_ok(bool appsOn, bool isVis, bool hasDesc, uint32_t descRefs) {
    if (!appsOn || !isVis || !hasDesc) return true;
    return descRefs <= 1u;
}

constexpr uint32_t unmap_attempts(bool appsOn, bool isVis, bool hasDesc, uint32_t descRefs) {
    if (!appsOn || !isVis || !hasDesc || descRefs <= 1u) return 0u;
    const uint32_t extra = descRefs - 1u;
    return extra < kUnmapMaxPerBo ? extra : kUnmapMaxPerBo;
}

// ---- Lock-free refusal log rate limiter (5 lines/sec) ----------------------
inline uint64_t log_gate_step(uint64_t word, uint64_t nowSec, bool *admitOut, uint32_t *supOut) {
    constexpr uint64_t kSecMask = (1ull << 44) - 1ull;
    const uint64_t curSec = nowSec & kSecMask;
    const uint64_t oldSec = word & kSecMask;
    const uint32_t oldCnt = static_cast<uint32_t>((word >> 44) & 0xFu);
    const uint32_t oldSup = static_cast<uint32_t>((word >> 48) & 0xFFFFu);

    if (word == 0ull || oldSec != curSec) {
        if (admitOut) *admitOut = true;
        if (supOut)   *supOut   = oldSup;
        return curSec | (1ull << 44);
    }
    if (oldCnt < kLogPerSec) {
        if (admitOut) *admitOut = true;
        if (supOut)   *supOut   = 0u;
        return curSec | (static_cast<uint64_t>(oldCnt + 1u) << 44) | (static_cast<uint64_t>(oldSup) << 48);
    }
    if (admitOut) *admitOut = false;
    if (supOut)   *supOut   = 0u;
    const uint32_t newSup = oldSup < 0xFFFFu ? (oldSup + 1u) : 0xFFFFu;
    return curSec | (static_cast<uint64_t>(oldCnt) << 44) | (static_cast<uint64_t>(newSup) << 48);
}

// ---- Small-BAR visible-VRAM sub-cap & hi-pool preference -------------------
constexpr bool is_full_bar_visible(uint64_t visibleVramBytes) {
    return visibleVramBytes > (1ull << 30);
}

constexpr uint64_t appvis_cap_bytes(bool present, uint32_t valMiB) {
    if (!present || valMiB < kAppVisMinMiB || valMiB > kAppVisMaxMiB) return kAppVisDefault;
    return static_cast<uint64_t>(valMiB) << 20;
}

constexpr bool appvis_active(bool appsOn, bool fullBar) {
    return appsOn && !fullBar;
}

constexpr bool hi_first(bool fullBar, bool hiOk) {
    return !fullBar && hiOk;
}

constexpr bool appvis_ok(bool appsNow, bool isWs, uint64_t held, uint64_t add, uint64_t cap) {
    if (!appsNow || isWs) return true;
    return held <= cap && add <= cap - held;
}

constexpr bool appvis_counts(bool appsNow, bool isWs, bool isVis) {
    return appsNow && !isWs && isVis;
}

// ---- Universal multi-SKU VRAM / visible-VRAM caps & QueryInfo avail --------
constexpr uint64_t add_sat_u64(uint64_t a, uint64_t b) {
    return (b > UINT64_MAX - a) ? UINT64_MAX : (a + b);
}

constexpr uint64_t three_quarters_u64(uint64_t v) {
    return (v / 4ull) * 3ull + ((v % 4ull) * 3ull) / 4ull;
}

// Non-WindowServer visible-VRAM cap across Full-BAR (75% of allocatable visible pool)
// and Small-BAR (min(bootCap, visBase / 2) to protect WindowServer scanout & PTs).
constexpr uint64_t app_vis_cap(uint64_t visPoolBytes, uint64_t visibleVramBytes,
                               uint64_t smallBarBootCapBytes = kAppVisDefault) {
    const uint64_t visBase = visPoolBytes ? visPoolBytes : visibleVramBytes;
    if (is_full_bar_visible(visibleVramBytes)) {
        return three_quarters_u64(visBase);
    }
    const uint64_t halfPool = visBase / 2ull;
    return (smallBarBootCapBytes < halfPool) ? smallBarBootCapBytes : halfPool;
}

// Non-WindowServer aggregate VRAM cap across all RDNA4 SKUs (8..32+ GiB, Full-BAR &
// Small-BAR). Bounded by both 75% of allocatable pools and app_vis_cap + hiPoolBytes
// so QueryInfo/MemoryCaps never advertise VRAM that n1c_bo_create cannot allocate.
constexpr uint64_t app_vram_cap(uint64_t visPoolBytes, uint64_t hiPoolBytes,
                                uint64_t visibleVramBytes, uint64_t realVramBytes,
                                uint64_t smallBarBootCapBytes = kAppVisDefault) {
    const uint64_t visCap = app_vis_cap(visPoolBytes, visibleVramBytes, smallBarBootCapBytes);
    const uint64_t poolTotal = (visPoolBytes || hiPoolBytes)
                                   ? add_sat_u64(visPoolBytes, hiPoolBytes)
                                   : realVramBytes;
    const uint64_t rawCap = three_quarters_u64(poolTotal);
    const uint64_t maxAllocatable = add_sat_u64(visCap, hiPoolBytes);
    return (rawCap < maxAllocatable) ? rawCap : maxAllocatable;
}

// Remaining allocatable non-WindowServer VRAM for QueryInfo: clamps visible-pool free
// bytes by remaining visible-cap headroom before combining with hi-pool free bytes.
constexpr uint64_t app_budget_avail(uint64_t vramCap, uint64_t vramHeld,
                                    uint64_t visCap, uint64_t visHeld,
                                    uint64_t visFree, uint64_t hiFree) {
    const uint64_t capAvail    = (vramCap > vramHeld) ? (vramCap - vramHeld) : 0ull;
    const uint64_t visCapAvail = (visCap > visHeld) ? (visCap - visHeld) : 0ull;
    const uint64_t effVisFree  = (visFree < visCapAvail) ? visFree : visCapAvail;
    const uint64_t effPoolFree = add_sat_u64(effVisFree, hiFree);
    return (capAvail < effPoolFree) ? capAvail : effPoolFree;
}

} } // namespace rdna4native::g4
