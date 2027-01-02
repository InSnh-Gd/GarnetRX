// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_multisession_pure.h: Multi-session slot allocation (256 software
// sessions / 8 hardware VMIDs 8..15), lockless 256-entry submission owner log,
// guilty-session attribution, budgeted GFX/KCQ recovery state machines, VRAM
// and host-system memory budgets, and sessstat page formatting.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "garnet_latch_pure.h"
#include "garnet_submit_pure.h"

namespace rdna4native { namespace g2 {

using rdna4latch::kLatchUnset;
using rdna4latch::kLatchOff;
using rdna4latch::kLatchOn;

using s1c::kOk;
using s1c::kBadArg;
using s1c::kExclusive;
using s1c::kBusy;
using s1c::kAborted;

constexpr uint32_t kMaxSessions        = 256u;
constexpr uint32_t kHwVmids            = 8u;
constexpr uint32_t kStatGlobal         = 8u;
constexpr uint32_t kOutN               = 13u;
constexpr uint32_t kActSessStat        = 103u;
constexpr uint32_t kNoSlot             = 0xFFFFFFFFu;
constexpr uint32_t kOwnerN             = 256u;
constexpr uint16_t kOwnerKernel        = 0xFFFFu;
constexpr uint64_t kMaxAutoRecoveries  = 3ull;
constexpr uint64_t kRecoveryRefillNs   = 600000000000ull; // 10 min
constexpr uint64_t kVerifyNs           = 1000000000ull;
constexpr uint64_t kSysGlobalCap       = 6ull << 30;
constexpr uint64_t kHostSysReserve     = 2ull << 30;
constexpr uint64_t kAppWsGrowthReserve = 1ull << 30;
constexpr uint64_t kAppKernelReserve   = 64ull << 20;

// Per-client GFX ring-depth QoS defaults (non-WS clients when WindowServer is active).
constexpr uint32_t kGfxQosDefaultDepth = 1u;
constexpr uint32_t kGfxQosMaxDepth     = 16u;
constexpr uint32_t kGfxQosDepthUnset   = 0xFFFFFFFFu;
constexpr uint64_t kGfxQosWsWindowNs   = 250000000ull; // 250 ms WS compositing activity window
constexpr uint64_t kGfxQosMaxWaitNs    = 25000000ull;  // 25 ms bounded lock-free wait budget

enum SlotState : uint8_t {
    kSlotFree = 0u,
    kSlotOpen = 1u,
    kSlotDead = 2u,
};

enum StallAction : uint32_t {
    kStallLatch   = 0u,
    kStallRecover = 1u,
};

enum BoundVerdict : uint32_t {
    kBoundNoBlame = 0u,
    kBoundBusy    = 1u,
    kBoundStalled = 2u,
};

enum StatStatus : uint32_t {
    kStatOk = 0u,
};

enum KcqRecOutcome : uint32_t {
    kKcqRecOk              = 0u,
    kKcqRecGfxOffFailed    = 1u,
    kKcqRecResetFailed     = 2u,
    kKcqRecMqdInitFailed   = 3u,
    kKcqRecRemapFailed     = 4u,
    kKcqRecProbeEmitFailed = 5u,
    kKcqRecProbeTimeout    = 6u,
};

constexpr uint32_t latch_value(bool present, uint32_t val) {
    return (!present || val != 0u) ? kLatchOn : kLatchOff;
}

constexpr bool latch_is_on(uint32_t latch) {
    return latch == kLatchOn;
}

constexpr bool is_g2_action(uint32_t action) {
    return action == kActSessStat;
}

constexpr bool action_admitted(bool latchOn, uint32_t action) {
    return latchOn && is_g2_action(action);
}

constexpr bool args_ok(uint32_t action, uint64_t arg) {
    if (action != kActSessStat) return false;
    return arg <= kStatGlobal || (arg >= 100ull && arg < 100ull + kMaxSessions);
}

constexpr bool native_exempt(bool latchOn, uint32_t action, uint64_t arg) {
    return action_admitted(latchOn, action) && args_ok(action, arg);
}

constexpr uint32_t stat_slot_of_page(uint64_t page) {
    if (page < kStatGlobal) return static_cast<uint32_t>(page);
    if (page >= 100ull && page < 100ull + kMaxSessions) return static_cast<uint32_t>(page - 100ull);
    return kNoSlot;
}

constexpr uint32_t slots_in_use(bool multi) {
    return multi ? kMaxSessions : 1u;
}

constexpr uint32_t vmid_of_slot(uint32_t slot) {
    return kNativeVmid + (slot % kHwVmids);
}

// ---- Saturating arithmetic & host-system memory budget ---------------------
constexpr uint64_t sat_add(uint64_t a, uint64_t b) {
    return a > ~0ull - b ? ~0ull : (a + b);
}

constexpr uint64_t sat_sub(uint64_t a, uint64_t b) {
    return a >= b ? (a - b) : 0ull;
}

constexpr uint64_t host_sys_cap(uint64_t physMemBytes) {
    const uint64_t minusRes = sat_sub(physMemBytes, kHostSysReserve);
    const uint64_t threeQ   = (physMemBytes / 4ull) * 3ull + ((physMemBytes % 4ull) * 3ull) / 4ull;
    return minusRes < threeQ ? minusRes : threeQ;
}

constexpr uint64_t host_effective_cap(uint64_t physMemBytes) {
    return physMemBytes == 0ull ? kSysGlobalCap : host_sys_cap(physMemBytes);
}

constexpr uint64_t gtt_reported_used(uint64_t held, uint64_t pending, uint64_t cap) {
    const uint64_t used = sat_add(held, pending);
    return used < cap ? used : cap;
}

constexpr bool host_reserve_ok(uint64_t held, uint64_t pending, uint64_t add, uint64_t cap) {
    if (add == 0ull) return true;
    const uint64_t used = sat_add(held, pending);
    return used <= cap && add <= cap - used;
}

constexpr uint64_t host_pending_acquire(uint64_t pending, uint64_t add) {
    return sat_add(pending, add);
}

constexpr uint64_t host_pending_release(uint64_t pending, uint64_t sub) {
    return sat_sub(pending, sub);
}

struct HostCommit {
    uint64_t held;
    uint64_t pending;
};

constexpr HostCommit host_commit(uint64_t held, uint64_t pending, uint64_t size) {
    return HostCommit{ sat_add(held, size), sat_sub(pending, size) };
}

constexpr bool sys_budget_ok(bool multi, bool isWs, uint64_t held, uint64_t add) {
    if (!multi || isWs) return true;
    return held <= kSysGlobalCap && add <= kSysGlobalCap - held;
}

// ---- Session slot picker & lifecycle ---------------------------------------
struct OpenPick {
    uint32_t rc;
    uint32_t slot;
};

constexpr uint32_t free_slots(const uint8_t *state) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < kMaxSessions; ++i) {
        if (state[i] == kSlotFree) ++n;
    }
    return n;
}

constexpr bool ws_already_open(bool appsOn, bool anyOpen, bool wsOpen) {
    return appsOn ? wsOpen : anyOpen;
}

inline OpenPick open_pick(bool multi, const uint8_t *state, uint32_t openCount, bool ws, bool g1Holds, bool apps = false, bool wsOpen = false) {
    if (!multi) {
        return (openCount == 0u && state[0] == kSlotFree)
                   ? OpenPick{ kOk, 0u }
                   : OpenPick{ kExclusive, kNoSlot };
    }
    if (g1Holds) return OpenPick{ kExclusive, kNoSlot };
    if (!apps) {
        if (ws && openCount != 0u) return OpenPick{ kExclusive, kNoSlot };
        for (uint32_t i = 0u; i < kMaxSessions; ++i) {
            if (state[i] == kSlotFree) return OpenPick{ kOk, i };
        }
        return OpenPick{ kExclusive, kNoSlot };
    }
    if (ws) {
        if (wsOpen) return OpenPick{ kExclusive, kNoSlot };
        for (uint32_t i = 0u; i < kMaxSessions; ++i) {
            if (state[i] == kSlotFree) return OpenPick{ kOk, i };
        }
        return OpenPick{ kExclusive, kNoSlot };
    }
    // Non-WindowServer session with apps ON: reserve 1 free slot for WindowServer when WS is not open.
    const uint32_t fr = free_slots(state);
    if (fr == 0u || (!wsOpen && fr < 2u)) return OpenPick{ kExclusive, kNoSlot };
    for (uint32_t i = 0u; i < kMaxSessions; ++i) {
        if (state[i] == kSlotFree) return OpenPick{ kOk, i };
    }
    return OpenPick{ kExclusive, kNoSlot };
}

constexpr uint8_t slot_after_close(bool parked, bool ownIdle) {
    return (parked && ownIdle) ? kSlotFree : kSlotDead;
}

template <class Sess>
inline void sess_wipe_keep_lock(Sess *s) {
    if (s == nullptr) return;
    const size_t lockOff = offsetof(Sess, lock);
    const size_t lockEnd = lockOff + sizeof(s->lock);
    uint8_t *raw = reinterpret_cast<uint8_t *>(s);
    if (lockOff > 0u) memset(raw, 0, lockOff);
    if (lockEnd < sizeof(Sess)) memset(raw + lockEnd, 0, sizeof(Sess) - lockEnd);
}

// ---- Per-client GFX ring-depth QoS policy ----------------------------------
constexpr uint32_t gfx_qos_depth_value(bool present, uint32_t val) {
    if (!present) return kGfxQosDefaultDepth;
    if (val == 0u) return 0u; // explicit garnet-gfx-depth=0 kill-switch (unlimited)
    return val > kGfxQosMaxDepth ? kGfxQosMaxDepth : val;
}

constexpr bool gfx_qos_ws_active(bool wsOpen, uint64_t lastWsNs, uint64_t nowNs,
                                 uint64_t windowNs = kGfxQosWsWindowNs) {
    if (!wsOpen || lastWsNs == 0ull || nowNs < lastWsNs) return false;
    return (nowNs - lastWsNs) < windowNs;
}

struct GfxQosTracker {
    uint64_t seqs[kGfxQosMaxDepth];
    uint32_t head;
    uint32_t count;
};

inline void gfx_qos_reset(GfxQosTracker &t) {
    for (uint32_t i = 0u; i < kGfxQosMaxDepth; ++i) t.seqs[i] = 0ull;
    t.head = 0u;
    t.count = 0u;
}

inline void gfx_qos_note_submit(GfxQosTracker &t, uint64_t seq) {
    if (seq == 0ull) return;
    t.seqs[t.head % kGfxQosMaxDepth] = seq;
    t.head = (t.head + 1u) % kGfxQosMaxDepth;
    if (t.count < kGfxQosMaxDepth) ++t.count;
}

inline uint32_t gfx_qos_in_flight(const GfxQosTracker &t, uint64_t retired) {
    uint32_t n = 0u;
    const uint32_t lim = t.count < kGfxQosMaxDepth ? t.count : kGfxQosMaxDepth;
    for (uint32_t i = 0u; i < lim; ++i) {
        const uint32_t idx = (t.head + kGfxQosMaxDepth - 1u - i) % kGfxQosMaxDepth;
        if (t.seqs[idx] > retired) ++n;
        else break;
    }
    return n;
}

// Returns the seqno this client should wait to retire outside all locks so its
// in-flight GFX count drops below maxDepth, or 0 when admission needs no wait.
inline uint64_t gfx_qos_wait_target(const GfxQosTracker &t, uint64_t retired,
                                    uint32_t maxDepth, bool isWs, bool isGfxIp,
                                    bool wsActive) {
    if (maxDepth == 0u || isWs || !isGfxIp || !wsActive) return 0ull;
    const uint32_t cap = maxDepth > kGfxQosMaxDepth ? kGfxQosMaxDepth : maxDepth;
    if (gfx_qos_in_flight(t, retired) < cap) return 0ull;
    const uint32_t idx = (t.head + kGfxQosMaxDepth - cap) % kGfxQosMaxDepth;
    const uint64_t target = t.seqs[idx];
    return target > retired ? target : 0ull;
}

// ---- Per-session waits & submission owner log ------------------------------
constexpr bool own_idle(uint64_t retired, uint64_t ownLast) {
    return ownLast == 0ull || retired >= ownLast;
}

inline uint32_t own_wait_resolve(uint64_t target, uint64_t globalEmitted,
                                 uint64_t ownLast, uint64_t *out) {
    if (out == nullptr) return kBadArg;
    if (target == RDNA4N_SEQ_LAST) { *out = ownLast; return kOk; }
    if (target > globalEmitted) return kBadArg;
    *out = target;
    return kOk;
}

struct OwnerEnt {
    uint64_t seq;
    uint64_t startWc;
    uint64_t submitNs;
    uint32_t sessId;
    uint16_t slot;
    uint8_t  vmid;
    uint8_t  _pad;
};

struct OwnerLog {
    OwnerEnt e[kOwnerN];
};

inline void owner_note(OwnerLog &log, uint64_t seq, uint16_t slot, uint32_t sessId,
                       uint64_t startWc, uint8_t vmid = 0u, uint64_t submitNs = 0ull) {
    OwnerEnt &ent = log.e[seq % kOwnerN];
    ent.seq      = seq;
    ent.startWc  = startWc;
    ent.submitNs = submitNs;
    ent.sessId   = sessId;
    ent.slot     = slot;
    ent.vmid     = vmid;
    ent._pad     = 0u;
}

struct Guilty {
    bool     known;
    uint64_t seq;
    uint64_t startWc;
    uint32_t sessId;
    uint16_t slot;
    uint8_t  vmid;
};

inline Guilty guilty_of(const OwnerLog &log, uint64_t retired, uint64_t emitted) {
    Guilty g { false, 0ull, 0ull, 0u, 0u, 0u };
    if (retired >= emitted) return g;
    if (emitted - retired > kOwnerN) return g;
    const uint64_t oldest = retired + 1ull;
    const OwnerEnt &ent = log.e[oldest % kOwnerN];
    if (ent.seq != oldest) return g;
    g.known   = true;
    g.seq     = oldest;
    g.startWc = ent.startWc;
    g.sessId  = ent.sessId;
    g.slot    = ent.slot;
    g.vmid    = ent.vmid;
    return g;
}

// ---- Jobs dropped by queue resets ------------------------------------------
// A reset marks every queued job as finished although it never ran. This keeps count of
// whose jobs those were. Record only: waits still report the jobs as complete.
struct ResetImpact {
    uint64_t resets;             // successful resets that dropped at least one job
    uint64_t jobs;               // jobs dropped in total
    uint64_t unattributed;       // of those: kernel jobs, or jobs older than the owner log
    uint64_t sessions;           // sessions hit, counted once per reset
    uint32_t sessId[kMaxSessions];
    uint32_t sessJobs[kMaxSessions];
    uint64_t lastReset[kMaxSessions];
};

// Jobs (retired, emitted] were dropped. Returns how many sessions owned some of them.
inline uint32_t reset_impact_note(ResetImpact &r, const OwnerLog &log, uint64_t retired, uint64_t emitted) {
    if (retired >= emitted) return 0u;
    const uint64_t lost = emitted - retired;
    ++r.resets;
    r.jobs += lost;
    uint64_t attributed = 0ull;
    uint32_t hit = 0u;
    for (uint64_t i = 0ull; i < lost && i < kOwnerN; ++i) {
        const uint64_t seq = emitted - i;
        const OwnerEnt &ent = log.e[seq % kOwnerN];
        if (ent.seq != seq || ent.slot >= kMaxSessions || ent.sessId == 0u) continue;
        ++attributed;
        if (r.sessId[ent.slot] != ent.sessId) {
            r.sessId[ent.slot]    = ent.sessId;
            r.sessJobs[ent.slot]  = 0u;
            r.lastReset[ent.slot] = 0ull;
        }
        ++r.sessJobs[ent.slot];
        if (r.lastReset[ent.slot] != r.resets) {
            r.lastReset[ent.slot] = r.resets;
            ++hit;
        }
    }
    r.unattributed += lost - attributed;
    r.sessions += hit;
    return hit;
}

// ---- Stall / recovery decisions --------------------------------------------
constexpr bool recovery_budget_left(uint64_t attempts) {
    return attempts < kMaxAutoRecoveries;
}

// Automatic resets charged against kMaxAutoRecoveries in a sliding-window timestamp ring.
// Each recorded reset expires independently once nowNs >= stamp + refillNs, so isolated faults
// spaced across uptime do not latch the GPU while burst hangs still exhaust the budget.
// Clock regression (nowNs < stamp) fails closed by keeping the charge active; refillNs == 0
// keeps every charge until reboot.
struct RecoveryBudget {
    uint64_t stamps[kMaxAutoRecoveries] {};
    uint32_t count { 0u };
};

constexpr uint64_t recovery_budget_used(const RecoveryBudget &b, uint64_t nowNs, uint64_t refillNs) {
    const uint32_t n = b.count <= kMaxAutoRecoveries
                           ? b.count
                           : static_cast<uint32_t>(kMaxAutoRecoveries);
    if (refillNs == 0ull) return static_cast<uint64_t>(n);
    uint64_t used = 0ull;
    for (uint32_t i = 0u; i < n; ++i) {
        const uint64_t s = b.stamps[i];
        if (nowNs < s || (nowNs - s) < refillNs) ++used;
    }
    return used;
}

constexpr RecoveryBudget recovery_budget_charge(const RecoveryBudget &b, uint64_t nowNs, uint64_t refillNs) {
    RecoveryBudget out {};
    const uint32_t n = b.count <= kMaxAutoRecoveries
                           ? b.count
                           : static_cast<uint32_t>(kMaxAutoRecoveries);
    for (uint32_t i = 0u; i < n; ++i) {
        const uint64_t s = b.stamps[i];
        if (refillNs == 0ull || nowNs < s || (nowNs - s) < refillNs) {
            out.stamps[out.count++] = s;
        }
    }
    if (out.count < kMaxAutoRecoveries) {
        out.stamps[out.count++] = nowNs;
    } else {
        for (uint32_t i = 1u; i < kMaxAutoRecoveries; ++i) {
            out.stamps[i - 1u] = out.stamps[i];
        }
        out.stamps[kMaxAutoRecoveries - 1u] = nowNs;
    }
    return out;
}

// WindowServer is recovered like any other session: stopping the GPU takes the desktop with it anyway.
constexpr uint32_t stall_action(bool multi, bool known, uint32_t slot, bool isUser,
                                bool mesTimedOut, bool g1Holds) {
    if (!multi || !known || slot >= kMaxSessions || !isUser || mesTimedOut || g1Holds) {
        return kStallLatch;
    }
    return kStallRecover;
}

constexpr uint32_t stall_action_budgeted(bool multi, bool known, uint32_t slot, bool isUser,
                                         bool mesTimedOut, bool g1Holds,
                                         uint64_t attempts) {
    if (!recovery_budget_left(attempts)) return kStallLatch;
    return stall_action(multi, known, slot, isUser, mesTimedOut, g1Holds);
}

constexpr uint32_t kcq_stall_action_budgeted(bool kcqMapped, bool known, uint32_t slot, bool isUser,
                                             bool mesTimedOut, bool g1Holds,
                                             uint64_t attempts) {
    if (!kcqMapped || !recovery_budget_left(attempts)) return kStallLatch;
    if (!known || slot >= kMaxSessions || !isUser || mesTimedOut || g1Holds) {
        return kStallLatch;
    }
    return kStallRecover;
}

constexpr bool recovery_ok(bool resetAcked, bool probeEmitted, bool probeRetired) {
    return resetAcked && probeEmitted && probeRetired;
}

constexpr bool kcq_recovery_ok(bool resetUnmapOk, bool mqdOk, bool remapOk,
                               bool probeEmitOk, bool probeRetireOk) {
    return resetUnmapOk && mqdOk && remapOk && probeEmitOk && probeRetireOk;
}

template <class Env>
inline uint32_t kcq_recovery_exec(Env &e) {
    if (!e.wake_gfxoff()) return kKcqRecGfxOffFailed;
    e.lock_kcq();
    e.scrub_and_poison_guilty();
    if (!e.reset_and_unmap()) { e.unlock_kcq(); return kKcqRecResetFailed; }
    e.clear_ring_state();
    if (!e.init_mqd())        { e.unlock_kcq(); return kKcqRecMqdInitFailed; }
    if (!e.remap_queue())     { e.unlock_kcq(); return kKcqRecRemapFailed; }
    if (!e.emit_probe())      { e.unlock_kcq(); return kKcqRecProbeEmitFailed; }
    if (!e.wait_probe())      { e.unlock_kcq(); return kKcqRecProbeTimeout; }
    e.unlock_kcq();
    return kKcqRecOk;
}

constexpr uint64_t collateral(uint64_t guiltySeq, uint64_t emitted) {
    return emitted > guiltySeq ? (emitted - guiltySeq) : 0ull;
}

constexpr uint32_t bound_verdict(bool busy, bool mineExpired) {
    if (busy) return kBoundBusy;
    return mineExpired ? kBoundStalled : kBoundNoBlame;
}

constexpr uint32_t poison_rc(bool poisoned) {
    return poisoned ? kAborted : kOk;
}

constexpr uint64_t ctx_state2(bool hung, bool poisoned) {
    return (hung || poisoned) ? static_cast<uint64_t>(RDNA4N_CTX_QUERY2_RESET | RDNA4N_CTX_QUERY2_GUILTY) : 0ull;
}

constexpr uint32_t bofree_mapping_rc(bool multi, bool isVis, bool hasDesc, uint32_t descRefs) {
    if (!multi || !isVis || !hasDesc) return kOk;
    return descRefs > 1u ? kBusy : kOk;
}

// SDMA writes a user fence by physical address, so a BO without a GPU mapping can still be in use.
constexpr bool bofree_needs_drain(uint32_t mapCount, bool sdmaFencePending) {
    return mapCount > 0u || sdmaFencePending;
}

constexpr uint32_t kBoFreeFlushMaxAttempts    = 3u;
constexpr uint32_t kDeferredReclaimMaxRetries = 4u;

constexpr bool bofree_retry_flush(bool hung, bool ok, uint32_t attempt) {
    return !hung && !ok && (attempt + 1u) < kBoFreeFlushMaxAttempts;
}

constexpr bool bofree_release_leaks(bool hung, bool waitOk, bool tlbFlushOk) {
    return hung || !waitOk || !tlbFlushOk;
}

// ---- VRAM budget & PT accounting -------------------------------------------
constexpr uint64_t pt_held_bytes(uint32_t nBlocks, uint32_t blockBytes) {
    return static_cast<uint64_t>(nBlocks) * static_cast<uint64_t>(blockBytes);
}

constexpr uint64_t app_budget_ceiling(uint64_t poolTotal, uint64_t ptHeld) {
    const uint64_t ptExtra = ptHeld > kAppKernelReserve ? (ptHeld - kAppKernelReserve) : 0ull;
    const uint64_t reserve = sat_add(sat_add(kAppWsGrowthReserve, kAppKernelReserve), ptExtra);
    return sat_sub(poolTotal, reserve);
}

constexpr uint64_t app_vram_cap(uint64_t poolTotal, uint64_t poolFree,
                                uint64_t othersHeld, uint64_t ptHeld) {
    const uint64_t ceil = app_budget_ceiling(poolTotal, ptHeld);
    const uint64_t used = sat_sub(poolTotal, poolFree);
    const uint64_t nonAppUsed = sat_sub(used, othersHeld);
    const uint64_t wsAndKernel = sat_sub(nonAppUsed, ptHeld);
    const uint64_t live = sat_sub(ceil, wsAndKernel);
    return live < ceil ? live : ceil;
}

constexpr uint64_t app_vram_avail(uint64_t cap, uint64_t othersHeld, uint64_t poolFree) {
    const uint64_t rem = sat_sub(cap, othersHeld);
    return rem < poolFree ? rem : poolFree;
}

constexpr bool app_vram_budget_ok(bool multi, bool isWs, uint64_t othersHeld, uint64_t add,
                                  uint64_t poolTotal, uint64_t poolFree, uint64_t ptHeld) {
    if (!multi || isWs) return true;
    const uint64_t cap = app_vram_cap(poolTotal, poolFree, othersHeld, ptHeld);
    return othersHeld <= cap && add <= cap - othersHeld;
}

// ---- Fault snapshot word ---------------------------------------------------
constexpr uint64_t fault_word(uint32_t statusLo, uint32_t addrLo) {
    return static_cast<uint64_t>(statusLo) | (static_cast<uint64_t>(addrLo) << 32);
}

constexpr uint32_t fault_word_vmid(uint64_t fw) {
    return fault_status_vmid(static_cast<uint32_t>(fw & 0xFFFFFFFFull));
}

constexpr bool fault_changed(uint64_t prev, uint64_t now) {
    return prev != now;
}

// ---- sessstat page formatting ----------------------------------------------
struct SessView {
    uint8_t  state;
    bool     ws;
    bool     hello;
    bool     poisoned;
    bool     app;
    uint32_t vmid;
    uint32_t id;
    uint64_t vram;
    uint64_t gtt;
    uint64_t imported;
    uint64_t ptBytes;
    uint64_t lastSeq;
    uint32_t nBos;
    uint64_t faultAtOpen;
};

struct GlobalView {
    uint32_t open;
    uint32_t dead;
    bool     hung;
    uint32_t mappedLeakBos;
    uint64_t appVisBytes;
    uint32_t appVisCapMiB;
    uint64_t emitted;
    uint64_t retired;
    uint64_t othersVram;
    uint64_t othersCap;
    uint64_t recoveries;
    uint32_t lastGuiltySlot;
    uint64_t lastGuiltySeq;
    uint64_t collateralTotal;
    uint64_t faultNow;
    uint64_t faultPrev;
};

inline void sess_out(uint32_t slot, const SessView &v, uint64_t o[kOutN]) {
    uint64_t flags = static_cast<uint64_t>(v.state);
    if (v.ws)       flags |= 0x100ull;
    if (v.hello)    flags |= 0x200ull;
    if (v.poisoned) flags |= 0x400ull;
    if (v.app)      flags |= 0x800ull;
    o[0]  = kStatOk;
    o[1]  = slot;
    o[2]  = flags;
    o[3]  = v.vmid;
    o[4]  = v.id;
    o[5]  = v.vram;
    o[6]  = v.gtt;
    o[7]  = v.imported;
    o[8]  = v.ptBytes;
    o[9]  = v.lastSeq;
    o[10] = v.nBos;
    o[11] = v.faultAtOpen;
    o[12] = 0ull;
}

inline void global_out(const GlobalView &g, uint64_t o[kOutN]) {
    const uint64_t openSat = g.open > 0xFFu ? 0xFFull : static_cast<uint64_t>(g.open);
    const uint64_t deadSat = g.dead > 0xFFu ? 0xFFull : static_cast<uint64_t>(g.dead);
    const uint64_t visKiB = (g.appVisBytes >> 10) & 0xFFFFFull;
    const uint64_t capMiB = static_cast<uint64_t>(g.appVisCapMiB & 0xFFu);
    const uint64_t flags =
        openSat |
        (deadSat << 8) |
        (g.hung ? 0x10000ull : 0ull) |
        (static_cast<uint64_t>(g.mappedLeakBos & 0xFFFFu) << 20) |
        (visKiB << 36) |
        (capMiB << 56);
    o[0]  = kStatOk;
    o[1]  = kStatGlobal;
    o[2]  = flags;
    o[3]  = g.emitted;
    o[4]  = g.retired;
    o[5]  = g.othersVram;
    o[6]  = g.othersCap;
    o[7]  = g.recoveries;
    o[8]  = g.lastGuiltySlot;
    o[9]  = g.lastGuiltySeq;
    o[10] = g.collateralTotal;
    o[11] = g.faultNow;
    o[12] = g.faultPrev;
}

} } // namespace rdna4native::g2
