// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// native_disp_flow.h: Host-testable sequencing flows for IOAccelDisplayPipe
// adoption, arming, slots 267/277/278/279, resource slot 62, prepared
// descriptor cache, BAR0 console present, vblank stamping, and auto-disarm.

#pragma once

#include <stdint.h>

#include "native_disp_pure.h"

namespace rdna4disp {

struct ConsoleInfo {
    uint64_t width;
    uint64_t height;
    uint64_t stride;
    uint64_t bytes;
};

struct CrashGuard {
    uint64_t ts[3];
    uint32_t n;
    uint32_t performed;
    int32_t  lastPid;
};

inline void guard_reset(CrashGuard &g) {
    for (int i = 0; i < 3; ++i) __atomic_store_n(&g.ts[i], 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g.performed, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g.lastPid, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g.n, 0u, __ATOMIC_RELEASE);
}

inline void guard_clear_pid(CrashGuard &g) {
    __atomic_store_n(&g.lastPid, 0, __ATOMIC_RELEASE);
}

inline void guard_note_pid(CrashGuard &g, int32_t pid) {
    if (pid > 0) __atomic_store_n(&g.lastPid, pid, __ATOMIC_RELEASE);
}

inline void guard_on_perform(CrashGuard &g) {
    __atomic_store_n(&g.performed, 1u, __ATOMIC_RELEASE);
}

// Coalesce repeated slot-267 calls from the same live WindowServer PID
// (CGXConstructVirtualFramebufferSet probes multiple virtual modes in one process);
// only distinct process incarnations (or unknown PID <= 0) count toward restart trip.
inline bool guard_on_init_fb(CrashGuard &g, uint64_t nowNs, int32_t pid) {
    if (pid > 0) {
        const int32_t prev = __atomic_exchange_n(&g.lastPid, pid, __ATOMIC_ACQ_REL);
        if (prev == pid) return false;
    }
    const uint32_t idx = __atomic_fetch_add(&g.n, 1u, __ATOMIC_ACQ_REL);
    __atomic_store_n(&g.ts[idx % 3u], nowNs, __ATOMIC_RELEASE);
    const uint64_t oldest = __atomic_load_n(&g.ts[(idx + 1u) % 3u], __ATOMIC_ACQUIRE);
    return guard_trip(idx, nowNs, oldest);
}

// ---- One-shot display mode-change exemption for crash-loop guard -----------
struct ModeChangeWin {
    uint64_t armedNs;
    uint32_t pending;
    uint32_t nextTag;
    uint64_t armed;
    uint64_t exempted;
    uint64_t expired;
};

inline void mode_change_shut(ModeChangeWin &m) {
    __atomic_store_n(&m.pending, 0u, __ATOMIC_RELEASE);
}

template <class E>
inline void mode_change_arm_flow(E &e) {
    if (!e.latch_on() || !e.armed() || e.hung()) return;
    ModeChangeWin &m = e.mc();
    __atomic_store_n(&m.pending, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&m.armedNs, e.now_ns(), __ATOMIC_RELEASE);
    uint32_t tag = __atomic_add_fetch(&m.nextTag, 1u, __ATOMIC_RELAXED);
    if (tag == 0u) tag = __atomic_add_fetch(&m.nextTag, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&m.pending, tag, __ATOMIC_RELEASE);
    __atomic_add_fetch(&m.armed, 1ull, __ATOMIC_RELAXED);
}

template <class E>
inline bool mode_change_consume_flow(E &e) {
    ModeChangeWin &m = e.mc();
    uint32_t tag = __atomic_load_n(&m.pending, __ATOMIC_ACQUIRE);
    if (tag == 0u) return false;
    const uint64_t on = __atomic_load_n(&m.armedNs, __ATOMIC_ACQUIRE);
    const uint64_t now = e.now_ns();
    if (!mode_change_live(tag, on, now)) {
        if (__atomic_compare_exchange_n(&m.pending, &tag, 0u, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_add_fetch(&m.expired, 1ull, __ATOMIC_RELAXED);
        }
        return false;
    }
    if (!mode_change_honoured(true, e.hung())) return false;
    if (!__atomic_compare_exchange_n(&m.pending, &tag, 0u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return false;
    }
    __atomic_add_fetch(&m.exempted, 1ull, __ATOMIC_RELAXED);
    e.note_mode_change_exempt();
    return true;
}

// ---- Bounded per-boot WindowServer respawn re-arm state --------------------
struct WsRearmState {
    uint32_t count;   // Monotonic per-boot respawn count (never reset)
    uint32_t pending; // 1 while awaiting respawned WindowServer slot 267 re-arm
};

inline uint32_t ws_rearm_count(const WsRearmState &r) {
    return __atomic_load_n(&r.count, __ATOMIC_ACQUIRE);
}

inline bool ws_rearm_pending(const WsRearmState &r) {
    return __atomic_load_n(&r.pending, __ATOMIC_ACQUIRE) != 0u;
}

inline void ws_rearm_set_pending(WsRearmState &r) {
    __atomic_store_n(&r.pending, 1u, __ATOMIC_RELEASE);
}

inline void ws_rearm_clear_pending(WsRearmState &r) {
    __atomic_store_n(&r.pending, 0u, __ATOMIC_RELEASE);
}

inline bool ws_rearm_try_consume(WsRearmState &r, bool hung) {
    if (hung) return false;
    uint32_t cur = __atomic_load_n(&r.count, __ATOMIC_ACQUIRE);
    while (ws_close_can_rearm(cur, hung)) {
        if (__atomic_compare_exchange_n(&r.count, &cur, cur + 1u, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return true;
        }
    }
    return false;
}

// ---- WindowServer reload window --------------------------------------------
struct ReloadWin {
    uint64_t openNs;
    uint32_t open;
    uint32_t closeSeen;
    uint32_t seen267;
    uint32_t pad;
    uint64_t lastTolNs;
    uint64_t opens;
    uint64_t tolerated;
    uint64_t closed267;
    uint64_t expired;
};

inline void reload_shut(ReloadWin &w) {
    __atomic_store_n(&w.open, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&w.closeSeen, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&w.seen267, 0u, __ATOMIC_RELEASE);
}

template <class E>
inline bool reload_close_settled(E &e) {
    ReloadWin &w = e.rw();
    uint32_t exp = 1u;
    if (!__atomic_compare_exchange_n(&w.open, &exp, 0u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return false;
    }
    __atomic_store_n(&w.closeSeen, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&w.seen267, 0u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&w.closed267, 1ull, __ATOMIC_RELAXED);
    e.note_reload(kRwClosed267);
    return true;
}

template <class E>
inline bool reload_honoured_now(E &e) {
    ReloadWin &w = e.rw();
    if (__atomic_load_n(&w.open, __ATOMIC_ACQUIRE) == 0u) return false;
    const uint64_t on = __atomic_load_n(&w.openNs, __ATOMIC_ACQUIRE);
    const uint64_t now = e.now_ns();
    if (!reload_live(1u, on, now)) {
        uint32_t exp = 1u;
        if (__atomic_compare_exchange_n(&w.open, &exp, 0u, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&w.closeSeen, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&w.seen267, 0u, __ATOMIC_RELEASE);
            __atomic_add_fetch(&w.expired, 1ull, __ATOMIC_RELAXED);
            e.note_reload(kRwExpired);
        }
        return false;
    }
    if (reload_settled(__atomic_load_n(&w.closeSeen, __ATOMIC_ACQUIRE) != 0u,
                       __atomic_load_n(&w.seen267, __ATOMIC_ACQUIRE) != 0u,
                       __atomic_load_n(&w.lastTolNs, __ATOMIC_ACQUIRE),
                       now)) {
        (void)reload_close_settled(e);
        return false;
    }
    return reload_honoured(true, e.hung());
}

template <class E>
inline void reload_open_flow(E &e) {
    ReloadWin &w = e.rw();
    __atomic_store_n(&w.open, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&w.closeSeen, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&w.seen267, 0u, __ATOMIC_RELEASE);
    const uint64_t now = e.now_ns();
    __atomic_store_n(&w.lastTolNs, now, __ATOMIC_RELEASE);
    __atomic_store_n(&w.openNs, now, __ATOMIC_RELEASE);
    __atomic_store_n(&w.open, 1u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&w.opens, 1ull, __ATOMIC_RELAXED);
    e.note_reload(kRwOpened);
}

template <class E>
inline uint32_t reload_state_flow(E &e, uint64_t *remainingNs) {
    ReloadWin &w = e.rw();
    if (remainingNs) *remainingNs = 0ull;
    if (__atomic_load_n(&w.open, __ATOMIC_ACQUIRE) == 0u) return 0u;
    (void)reload_honoured_now(e);
    if (__atomic_load_n(&w.open, __ATOMIC_ACQUIRE) == 0u) return 0u;
    const uint64_t on = __atomic_load_n(&w.openNs, __ATOMIC_ACQUIRE);
    const uint64_t now = e.now_ns();
    if (!reload_live(1u, on, now)) return 0u;
    if (remainingNs) *remainingNs = kReloadWindowNs - (now - on);
    return reload_state(true, __atomic_load_n(&w.closeSeen, __ATOMIC_ACQUIRE) != 0u);
}

template <class E>
inline bool reload_tolerate_close(E &e) {
    if (!reload_honoured_now(e)) return false;
    ReloadWin &w = e.rw();
    __atomic_store_n(&w.lastTolNs, e.now_ns(), __ATOMIC_RELEASE);
    __atomic_store_n(&w.closeSeen, 1u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&w.tolerated, 1ull, __ATOMIC_RELAXED);
    e.note_reload(kRwTolerated);
    return true;
}

template <class E>
inline bool reload_on_init_fb(E &e) {
    if (!reload_honoured_now(e)) return false;
    ReloadWin &w = e.rw();
    if (__atomic_load_n(&w.closeSeen, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_store_n(&w.seen267, 1u, __ATOMIC_RELEASE);
        if (reload_settled(true, true, __atomic_load_n(&w.lastTolNs, __ATOMIC_ACQUIRE), e.now_ns())) {
            (void)reload_close_settled(e);
        }
    }
    return true;
}

// ---- Plane-0 accessors & prepared-descriptor cache flows -------------------
template <class E>
inline uint32_t plane0_locate(E &e, uint64_t txn, uint64_t *surf, uint64_t *res) {
    if (!kptr_ok(txn)) return kPfBadTxn;
    uint64_t dirty = 0ull, arr = 0ull;
    if (!e.rd64(txn + kTxnDirty, &dirty)) return kPfBadTxn;
    if ((dirty & kDirtyPlane0) == 0ull) return kPfNoPlane;
    if (!e.rd64(txn + kTxnPlanes, &arr) || !kptr_ok(arr)) return kPfBadArr;
    if (!e.rd64(arr + kPlaneSurf, surf) || !e.rd64(arr + kPlaneRes, res) ||
        !kptr_ok(*surf) || !kptr_ok(*res)) {
        return kPfBadSurf;
    }
    return 0u;
}

template <class E>
inline bool sysmem_md(E &e, uint64_t sm, uint64_t *smLen, uint64_t *md) {
    return kptr_ok(sm) && e.rd64(sm + kSmLen, smLen) && e.rd64(sm + kSmMd, md) && kptr_ok(*md);
}

constexpr uint64_t kMdDrainNs = 200ull * 1000000ull;

enum MdEnsure : uint32_t {
    kMdHit            = 0u,
    kMdFilled         = 1u,
    kMdPrepFail       = 2u,
    kMdFull           = 3u,
    kMdHungRefused    = 4u,
    kMdBadPtr         = 5u,
    kMdSkipDisarmed   = 6u,
    kMdNoSource       = 7u,
    kMdSkipTransition = 8u,
};

enum MdNote : uint32_t {
    kMdNoteFill      = 0u,
    kMdNotePrepFail  = 1u,
    kMdNoteEvict     = 2u,
    kMdNoteFull      = 3u,
    kMdNoteTorn      = 4u,
    kMdNoteLeak      = 5u,
    kMdNoteDrainFail = 6u,
    kMdNoteHung      = 7u,
    kMdNoteMiss      = 8u,
};

// Runs only from submitTransaction (thread context, may wire via prepare()).
template <class E>
inline uint32_t mdc_ensure(E &e, uint64_t md, bool writable) {
    MdCache &c = e.mdc();
    if (!kptr_ok(md)) return kMdBadPtr;
    if (mdc_touch(c, md)) {
        __atomic_add_fetch(&c.hits, 1ull, __ATOMIC_RELAXED);
        return kMdHit;
    }
    if (e.hung()) {
        e.note_md(kMdNoteHung, md, 0ull);
        return kMdHungRefused;
    }
    int slot = -1;
    for (uint32_t i = 0u; i < kMdCacheN && slot < 0; ++i) {
        uint32_t exp = kMdEmpty;
        if (__atomic_compare_exchange_n(&c.e[i].state, &exp, static_cast<uint32_t>(kMdFilling),
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            slot = static_cast<int>(i);
        }
    }
    if (slot < 0) {
        bool tried[kMdCacheN] = {};
        for (uint32_t n = 0u; n < kMdCacheN && slot < 0; ++n) {
            int v = -1;
            uint64_t best = ~0ull;
            for (uint32_t i = 0u; i < kMdCacheN; ++i) {
                if (tried[i] || __atomic_load_n(&c.e[i].state, __ATOMIC_ACQUIRE) != kMdReady) {
                    continue;
                }
                const uint64_t l = __atomic_load_n(&c.e[i].last, __ATOMIC_RELAXED);
                if (v < 0 || l < best) {
                    v = static_cast<int>(i);
                    best = l;
                }
            }
            if (v < 0) break;
            tried[v] = true;
            if (!mdc_retire(c, static_cast<uint32_t>(v))) {
                __atomic_add_fetch(&c.evictBlocked, 1ull, __ATOMIC_RELAXED);
                continue;
            }
            const uint64_t old = c.e[v].md;
            e.md_unprepare(old, c.e[v].writable);
            __atomic_add_fetch(&c.evicted, 1ull, __ATOMIC_RELAXED);
            e.note_md(kMdNoteEvict, old, static_cast<uint64_t>(v));
            __atomic_store_n(&c.e[v].md, 0ull, __ATOMIC_RELEASE);
            __atomic_store_n(&c.e[v].state, static_cast<uint32_t>(kMdFilling), __ATOMIC_RELEASE);
            slot = v;
        }
        if (slot < 0) {
            __atomic_add_fetch(&c.full, 1ull, __ATOMIC_RELAXED);
            e.note_md(kMdNoteFull, md, 0ull);
            return kMdFull;
        }
    }
    if (!e.md_prepare(md, writable)) {
        __atomic_store_n(&c.e[slot].md, 0ull, __ATOMIC_RELEASE);
        __atomic_store_n(&c.e[slot].state, static_cast<uint32_t>(kMdEmpty), __ATOMIC_RELEASE);
        __atomic_add_fetch(&c.prepFail, 1ull, __ATOMIC_RELAXED);
        e.note_md(kMdNotePrepFail, md, 0ull);
        return kMdPrepFail;
    }
    c.e[slot].writable = writable;
    __atomic_store_n(&c.e[slot].md, md, __ATOMIC_RELEASE);
    __atomic_store_n(&c.e[slot].last, __atomic_add_fetch(&c.tick, 1ull, __ATOMIC_RELAXED),
                     __ATOMIC_RELAXED);
    __atomic_store_n(&c.e[slot].state, static_cast<uint32_t>(kMdReady), __ATOMIC_RELEASE);
    __atomic_add_fetch(&c.prepared, 1ull, __ATOMIC_RELAXED);
    e.note_md(kMdNoteFill, md, static_cast<uint64_t>(slot));
    return kMdFilled;
}

// Under HUNG, descriptors are intentionally leaked in Retiring state so pages
// that a hung GPU may still reference are never unwired or freed.
template <class E>
inline void mdc_teardown(E &e) {
    MdCache &c = e.mdc();
    const bool hung = e.hung();
    for (uint32_t i = 0u; i < kMdCacheN; ++i) {
        uint32_t exp = kMdReady;
        if (!__atomic_compare_exchange_n(&c.e[i].state, &exp, static_cast<uint32_t>(kMdRetiring),
                                         false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            continue;
        }
        const uint64_t old = c.e[i].md;
        if (hung) {
            __atomic_add_fetch(&c.leaked, 1ull, __ATOMIC_RELAXED);
            e.note_md(kMdNoteLeak, old, 1ull);
            continue;
        }
        const uint64_t t0 = e.now_ns();
        while (__atomic_load_n(&c.e[i].busy, __ATOMIC_SEQ_CST) != 0u &&
               (e.now_ns() - t0) < kMdDrainNs) {
        }
        if (__atomic_load_n(&c.e[i].busy, __ATOMIC_SEQ_CST) != 0u) {
            __atomic_add_fetch(&c.drainFail, 1ull, __ATOMIC_RELAXED);
            __atomic_add_fetch(&c.leaked, 1ull, __ATOMIC_RELAXED);
            e.note_md(kMdNoteDrainFail, old, 0ull);
            continue;
        }
        e.md_unprepare(old, c.e[i].writable);
        __atomic_add_fetch(&c.tornDown, 1ull, __ATOMIC_RELAXED);
        e.note_md(kMdNoteTorn, old, static_cast<uint64_t>(i));
        __atomic_store_n(&c.e[i].md, 0ull, __ATOMIC_RELEASE);
        __atomic_store_n(&c.e[i].state, static_cast<uint32_t>(kMdEmpty), __ATOMIC_RELEASE);
    }
}

struct ScanoutBoFlow {
    uint64_t boToken       { 0ull };
    uint64_t gpuMc         { 0ull };
    uint64_t size          { 0ull };
    uint32_t vramPitch     { 0u };
    uint32_t width         { 0u };
    uint32_t height        { 0u };
    bool     vramValid     { false };
    uint64_t writeGen      { 0ull };
    bool     producerReady { false };
    bool     seedKnown     { false };
    uint32_t liveSeed      { 0u };
    uint32_t syncedSeed    { 0u };
    uint8_t  swizzleMode   { 0u };
    bool     dcc           { false };
};

struct DispPipeHwFlow {
    bool     ready           { false };
    bool     transitionBusy  { false };
    bool     hdr10Active     { false };
    bool     fp16DmlReady    { false };
    bool     tiledDmlReady   { false };
    bool     tiledAllowed    { false };
    bool     dccDmlReady     { false };
    bool     dccAllowed      { false };
    bool     vblArmed        { false };
    uint8_t  dmlSlotMask     { 0u };
    uint32_t dispIdx         { 0u };
    uint32_t otg             { 0u };
    uint32_t nHubps          { 0u };
    uint32_t hubps[4]        {};
    uint32_t width           { 0u };
    uint32_t height          { 0u };
    uint32_t pitchPx         { 0u };
    uint32_t fallbackPitchPx { 0u };
    uint32_t fmt             { 0u };
    uint32_t fallbackFmt     { 0u };
    uint32_t sw              { 0u };
    bool     dcc             { false };
    uint64_t scanoutLo       { 0ull };
    uint64_t scanoutHi       { 0ull };
    uint64_t fallbackMc      { 0ull };
    uint64_t fallbackBytes   { 0ull };
};

template <class E>
inline void release_flip_batch(E &e, const ReleaseBatch &rel, bool leakAll = false) {
    for (uint32_t i = 0u; i < rel.count; ++i) {
        if (rel.items[i].boToken != 0ull) {
            const bool lk = leakAll || rel.items[i].leak;
            if (rel.items[i].vmMapped) {
                e.unmap_display_vm_bo(rel.items[i].boToken, lk);
            }
            e.release_scanout_bo(rel.items[i].boToken, lk);
        }
    }
}

template <class E>
inline void flip_teardown_flow(E &e, bool restoreHw, bool syncRelease, bool leak) {
    for (uint32_t i = 0u; i < kMaxPipes; ++i) {
        bool     active          = false;
        uint32_t dispIdx         = 0u;
        uint32_t otg             = 0u;
        uint32_t hubps[kMaxSlotHubps] { 0u, 0u };
        uint32_t nHubps          = 1u;
        uint64_t fallbackMc      = 0ull;
        uint32_t fallbackPitchPx = 0u;
        uint32_t fallbackFmt     = 0u;
        ReleaseBatch rel         {};
        bool clearDisp0Owned     = false;

        e.flip_lock();
        PipeFlipTable &ft = e.flips();
        PipeFlipSlot &sl = ft.s[i];
        if (sl.vramActive || sl.activeBo != 0ull || sl.retireCount != 0u ||
            sl.quarantineCount != 0u || sl.flipPending) {
            active          = sl.vramActive;
            dispIdx         = sl.dispIdx;
            otg             = sl.otg;
            nHubps          = pipe_slot_hubps(sl, hubps);
            fallbackMc      = sl.fallbackMc;
            fallbackPitchPx = sl.fallbackPitchPx;
            fallbackFmt     = sl.fallbackFmt;
            if (sl.vramActive && sl.dispIdx == 0u) clearDisp0Owned = true;
            pipe_flip_poll_retire(sl, false, false, 0ull, 0ull, /*forceRelease=*/true, leak, rel);
            ft.boRetired += rel.count;
            if (active && restoreHw) ++ft.restores;
        }
        e.flip_unlock();

        if (clearDisp0Owned) {
            e.set_disp_flip_owned(false);
        }
        bool slotLeak = leak;
        if (active && restoreHw && fallbackMc != 0ull) {
            if (syncRelease) {
                if (!e.restore_pipe_fallback(dispIdx, otg, hubps, nHubps,
                                             fallbackMc, fallbackPitchPx,
                                             fallbackFmt)) {
                    slotLeak = true;
                }
            } else {
                e.defer_restore_fallback(dispIdx, otg, hubps, nHubps,
                                         fallbackMc, fallbackPitchPx,
                                         fallbackFmt);
            }
        }
        if (rel.count != 0u) {
            if (syncRelease) {
                release_flip_batch(e, rel, slotLeak);
            } else {
                e.defer_flip_batch(rel, slotLeak);
            }
        }
        e.notify_flip_waiters();
    }
}

template <class E>
inline void flip_teardown_disp_flow(E &e, uint32_t dispIdx, bool restoreHw, bool leak,
                                    bool syncRelease = true) {
    for (uint32_t i = 0u; i < kMaxPipes; ++i) {
        ReleaseBatch rel         {};
        bool     active          = false;
        uint32_t otg             = 0u;
        uint32_t hubps[kMaxSlotHubps] { 0u, 0u };
        uint32_t nHubps          = 1u;
        uint64_t fallbackMc      = 0ull;
        uint32_t fallbackPitchPx = 0u;
        uint32_t fallbackFmt     = 0u;
        bool clearDisp0Owned     = false;

        e.flip_lock();
        PipeFlipTable &ft = e.flips();
        PipeFlipSlot &sl = ft.s[i];
        if ((sl.vramActive || sl.activeBo != 0ull || sl.retireCount != 0u ||
             sl.quarantineCount != 0u || sl.flipPending) &&
            sl.dispIdx == dispIdx) {
            active          = sl.vramActive;
            otg             = sl.otg;
            nHubps          = pipe_slot_hubps(sl, hubps);
            fallbackMc      = sl.fallbackMc;
            fallbackPitchPx = sl.fallbackPitchPx;
            fallbackFmt     = sl.fallbackFmt;
            if (sl.vramActive && dispIdx == 0u) clearDisp0Owned = true;
            pipe_flip_poll_retire(sl, false, false, 0ull, 0ull, /*forceRelease=*/true, leak, rel);
            ft.boRetired += rel.count;
            if (active && restoreHw) ++ft.restores;
        }
        e.flip_unlock();

        if (clearDisp0Owned) {
            e.set_disp_flip_owned(false);
        }
        bool slotLeak = leak;
        bool hasVmMapped = false;
        for (uint32_t k = 0u; k < rel.count; ++k) {
            if (rel.items[k].vmMapped) {
                hasVmMapped = true;
                break;
            }
        }
        if (active && restoreHw && fallbackMc != 0ull) {
            if (!e.restore_pipe_fallback(dispIdx, otg, hubps, nHubps,
                                         fallbackMc, fallbackPitchPx,
                                         fallbackFmt)) {
                slotLeak = true;
            } else if ((hasVmMapped || rel.count != 0u) && !slotLeak &&
                       !e.wait_fallback_latched(hubps, nHubps, fallbackMc)) {
                // Fail closed: never unmap VMID 15 PTBs or free BOs until ALL active HUBPs latch VMID 0 fallback.
                slotLeak = true;
            }
        }
        if (rel.count != 0u) {
            if (syncRelease) {
                release_flip_batch(e, rel, slotLeak);
            } else {
                e.defer_flip_batch(rel, slotLeak);
            }
        }
        e.notify_flip_waiters();
    }
}

template <class E>
inline bool submit_expects_direct_vram_flip(E &e, uint64_t pipe, uint64_t surf, uint64_t res,
                                            VramFlipFmtSpec *outFmt = nullptr,
                                            uint32_t *outPitchPx = nullptr,
                                            DispPipeHwFlow *outHw = nullptr) {
    uint64_t sw = 0ull, sh = 0ull, sbpr = 0ull, base = 0ull;
    uint16_t bpe16 = 0u, rw = 0u, rh = 0u;
    uint32_t fmt = 0u, planes = 0u;
    if (!e.rd64(surf + kSurfW, &sw) || !e.rd64(surf + kSurfH, &sh) ||
        !e.rd64(surf + kSurfBpr, &sbpr) || !e.rd16(surf + kSurfBpe, &bpe16) ||
        !e.rd64(surf + kSurfBase, &base) || !e.rd32(surf + kSurfFmt, &fmt) ||
        !e.rd32(surf + kSurfPlanes, &planes) ||
        !e.rd16(res + kResW, &rw) || !e.rd16(res + kResH, &rh)) {
        return false;
    }
    if (sw != static_cast<uint64_t>(rw) || sh != static_cast<uint64_t>(rh)) return false;
    if (base != 0ull || planes > 1u) return false;
    DispPipeHwFlow hw {};
    if (!e.pipe_hw_info(pipe, &hw)) return false;
    if (!hw.ready || hw.transitionBusy || !hw.vblArmed || hw.nHubps == 0u) return false;
    if ((hw.sw != kVramFlipSwLinear && hw.sw != kVramFlipSw64k2d) ||
        (hw.sw == kVramFlipSwLinear && hw.dcc)) {
        return false;
    }
    if (static_cast<uint32_t>(sw) != hw.width || static_cast<uint32_t>(sh) != hw.height) {
        return false;
    }
    const VramFlipFmtSpec fs = vram_flip_resolve_surface_format(fmt, bpe16);
    if (fs.cnvcFmt == 0u || fs.bpe == 0u || hw.fmt == 0u) return false;
    const uint32_t pitchPx =
        (sbpr >= sw * static_cast<uint64_t>(fs.bpe))
            ? static_cast<uint32_t>(sbpr / static_cast<uint64_t>(fs.bpe))
            : static_cast<uint32_t>(sw);
    if (outFmt) *outFmt = fs;
    if (outPitchPx) *outPitchPx = pitchPx;
    if (outHw) *outHw = hw;
    return true;
}

template <class E>
inline uint32_t submit_prepare(E &e, uint64_t pipe, uint64_t txn) {
    if (!e.armed()) return kMdSkipDisarmed;
    // Skip BO prepare and VRAM->SysMem pageoffs while a modeset or WSAA Defer holds flips.
    if (e.transition_busy(pipe)) return kMdSkipTransition;
    uint64_t surf = 0ull, res = 0ull, sm = 0ull, smLen = 0ull, md = 0ull;
    if (plane0_locate(e, txn, &surf, &res) != 0u) return kMdNoSource;
    bool producerBusy = false;
    VramFlipFmtSpec fs {};
    uint32_t pitchPx = 0u;
    DispPipeHwFlow hw {};
    bool expectDirect = submit_expects_direct_vram_flip(e, pipe, surf, res, &fs, &pitchPx, &hw);
    if (expectDirect) {
        uint8_t boSw = 0u;
        bool boDcc = false;
        uint32_t boPitchPx = pitchPx;
        ScanoutBoFlow peekBo {};
        if (e.lookup_scanout_bo(res, surf, &peekBo)) {
            boSw = peekBo.swizzleMode;
            boDcc = peekBo.dcc && (boSw == kVramFlipSw64k2d);
            if (peekBo.vramPitch != 0u && fs.bpe != 0u && (peekBo.vramPitch % fs.bpe) == 0u) {
                boPitchPx = peekBo.vramPitch / fs.bpe;
            }
            if (peekBo.boToken != 0ull) e.release_scanout_bo(peekBo.boToken, false);
        }
        const uint8_t wantBpp = static_cast<uint8_t>(fs.bpe);
        const bool wantSlotCached =
            (hw.dmlSlotMask == 0u) ||
            ((hw.dmlSlotMask & rdna4dcn::pipe_dml_slot_bit(wantBpp, boSw, boDcc)) != 0u);
        if (boDcc) {
            if (!hw.tiledAllowed || !hw.dccAllowed) {
                expectDirect = false;
            } else if (!hw.dccDmlReady || (fs.isFp16 && !hw.fp16DmlReady) || !wantSlotCached) {
                if (!e.ensure_pipe_surface_dml(pipe, wantBpp, boPitchPx,
                                               kVramFlipSw64k2d, true)) {
                    expectDirect = false;
                }
            } else if (!fs.isFp16 && hw.fmt != kPlaneFmtABGR16161616F && hw.fp16DmlReady) {
                // Reclaim 4-BPP DML budget only after HUBP is already scanning 4-BPP.
                (void)e.ensure_pipe_surface_dml(pipe, 4u, boPitchPx, kVramFlipSw64k2d, true);
            }
        } else if (boSw == kVramFlipSw64k2d) {
            if (!hw.tiledAllowed) {
                expectDirect = false;
            } else if (!hw.tiledDmlReady || (fs.isFp16 && !hw.fp16DmlReady) || !wantSlotCached) {
                if (!e.ensure_pipe_surface_dml(pipe, wantBpp, boPitchPx,
                                               boSw, false)) {
                    expectDirect = false;
                }
            } else if (!fs.isFp16 && hw.fmt != kPlaneFmtABGR16161616F && hw.fp16DmlReady) {
                // Reclaim 4-BPP DML budget only after HUBP is already scanning 4-BPP.
                (void)e.ensure_pipe_surface_dml(pipe, 4u, boPitchPx, boSw, false);
            }
        } else if (fs.isFp16 &&
                   ((hw.fmt != kPlaneFmtABGR16161616F && !hw.fp16DmlReady) || !wantSlotCached)) {
            // Upgrade DML 2.1 clocks/DET/RQ/DLG/TTU to 8-BPP BEFORE flipping HUBP to FP16.
            // If 8-BPP cannot fit the active multi-display budget, fail closed cleanly to SysMem fallback.
            if (!e.ensure_pipe_surface_dml(pipe, 8u, boPitchPx, 0u, false)) {
                expectDirect = false;
            }
        } else if (!fs.isFp16 && hw.fmt != kPlaneFmtABGR16161616F && hw.fp16DmlReady) {
            // Reclaim 4-BPP DML budget only after HUBP is already scanning 4-BPP.
            (void)e.ensure_pipe_surface_dml(pipe, 4u, boPitchPx, 0u, false);
        }
    }
    const bool boPrepared = expectDirect && e.prepare_scanout_bo(res, surf, &producerBusy);
    if (!e.rd64(res + kResSysMem, &sm) ||
        !sysmem_md(e, sm, &smLen, &md)) {
        if (boPrepared) {
            (void)e.note_display_source(pipe, surf, res, 0ull);
        }
        return boPrepared ? static_cast<uint32_t>(kMdReady) : static_cast<uint32_t>(kMdNoSource);
    }
    const bool sharedBacking = e.note_display_source(pipe, surf, res, md);
    const uint32_t r = mdc_ensure(e, md, sharedBacking);
    if (!e.armed()) {
        mdc_teardown(e);
        return r;
    }
    // On true non-busy fallback (VRAM flip disabled, format/geometry/tiling mismatch,
    // or non-busy prepare failure), page off GPU-dirty VRAM -> SysMem on demand before
    // perform_inner reads SysMem; skip when busy-hold will retain the live VRAM frontbuffer.
    const bool willHoldBusy = expectDirect && producerBusy && e.vram_flip_active(pipe);
    if (!boPrepared && !willHoldBusy && (r == kMdHit || r == kMdFilled)) {
        if (e.pageoff_scanout_bo(res, surf, md)) {
            __atomic_add_fetch(&e.flips().fallbackPageoff, 1ull, __ATOMIC_RELAXED);
        }
    }
    return r;
}

template <class E>
inline bool pci_admit_flow(E &e) {
    return pci_admit(e.latch_on(), e.facts());
}

// Disarm gate byte FIRST, then tear down flip BOs/cache and forget pipes.
template <class E>
inline void withdraw_flow(E &e) {
    const bool was = e.armed();
    ws_rearm_clear_pending(e.ws_rearm());
    e.disarm();
    flip_teardown_flow(e, /*restoreHw=*/!e.hung(), /*syncRelease=*/true, /*leak=*/e.hung());
    mdc_teardown(e);
    reload_shut(e.rw());
    mode_change_shut(e.mc());
    e.forget_pipes();
    e.note_withdraw(was);
}

struct SourceLog {
    uint64_t sw, sh, sbpr, base, unk88, smLen;
    uint32_t bpe, fmt, planes;
    uint16_t rw, rh;
    uint64_t rbpr;
    uint8_t  elemW;
};

// ---- BAR0 console/secondary present copy (performTransaction, slot 277) ----
template <class E>
inline uint32_t perform_inner(E &e, uint64_t pipe, uint64_t txn, uint64_t *bytesOut) {
    *bytesOut = 0ull;
    if (!e.armed()) return kPfDisarmed;
    if (e.transition_busy(pipe)) return kPfTransition;
    uint64_t surf = 0ull, res = 0ull;
    const uint32_t lr = plane0_locate(e, txn, &surf, &res);
    if (lr != 0u) return lr;

    SourceLog s {};
    uint8_t bpe8 = 0u;
    uint16_t bpe16 = 0u;
    if (!e.rd64(surf + kSurfW, &s.sw) || !e.rd64(surf + kSurfH, &s.sh) ||
        !e.rd64(surf + kSurfBpr, &s.sbpr) || !e.rd16(surf + kSurfBpe, &bpe16) ||
        !e.rd64(surf + kSurfBase, &s.base) || !e.rd32(surf + kSurfFmt, &s.fmt) ||
        !e.rd32(surf + kSurfPlanes, &s.planes) || !e.rd8(surf + kSurfElemW, &bpe8)) {
        return kPfBadSurf;
    }
    (void)e.rd64(surf + kSurfUnk88, &s.unk88);
    s.bpe = bpe16;
    s.elemW = bpe8;

    uint64_t sm = 0ull, md = 0ull;
    if (!e.rd16(res + kResW, &s.rw) || !e.rd16(res + kResH, &s.rh) ||
        !e.rd64(res + kResBpr, &s.rbpr) || !e.rd64(res + kResSysMem, &sm)) {
        return kPfBadRes;
    }

    // Deferred console restore guard: when falling back from an active VRAM flip
    // to the SysMem copy path, copy the fresh frame into the console buffer FIRST
    // and switch HUBP back to fallbackMc/fallbackPitchPx on scope exit so the user
    // never sees a stale frame.
    struct FallbackRestoreGuard {
        E       &env;
        bool     armed           { false };
        bool     allowHw         { false };
        uint32_t dispIdx         { 0u };
        uint32_t otg             { 0u };
        uint32_t hubps[kMaxSlotHubps] { 0u, 0u };
        uint32_t nHubps          { 1u };
        uint64_t fallbackMc      { 0ull };
        uint32_t fallbackPitchPx { 0u };
        uint32_t fallbackFmt     { 0u };
        ~FallbackRestoreGuard() {
            if (!armed) return;
            if (dispIdx == 0u) env.set_disp_flip_owned(false);
            if (allowHw && fallbackMc != 0ull) {
                (void)env.restore_pipe_fallback(dispIdx, otg, hubps, nHubps, fallbackMc,
                                                fallbackPitchPx, fallbackFmt);
            }
        }
    } fbRestore { e };

    bool pipeHdr10 = false;
    bool queriedHw = false;
    // Unified DisplayPipe zero-copy VRAM flip hot path (unconditional on 0.3.0).
    // Falls through to the recovery rail below only when prober fails, no BO
    // exists, format/geometry mismatches, or VBL is unarmed.
    {
        const int slotIdx = e.flip_slot(pipe);
        bool needPoll = false;
        uint32_t pollHubps[kMaxSlotHubps] { 0u, 0u };
        uint32_t pollNHubps = 1u;
        uint32_t pollOtg = 0u;
        uint64_t pollExpMc = 0ull;
        if (slotIdx >= 0) {
            e.flip_lock();
            const PipeFlipSlot &sl = e.flips().s[slotIdx];
            needPoll   = sl.flipPending || sl.retireCount != 0u || sl.quarantineCount != 0u;
            pollNHubps = pipe_slot_hubps(sl, pollHubps);
            pollOtg    = sl.otg;
            pollExpMc  = sl.pendingMc;
            e.flip_unlock();
        }
        bool pollOk = false, hwLatched = false;
        uint64_t earliestMc = 0ull;
        uint64_t earliestMcs[kMaxSlotHubps] {};
        uint32_t nEarliest = 0u;
        bool hasPollFrame = false;
        uint32_t pollFrame = 0u;
        if (needPoll) {
            pollOk = e.poll_flip_status_multi(pollHubps, pollNHubps, pollExpMc,
                                              &hwLatched, &earliestMc, earliestMcs, &nEarliest);
            hasPollFrame = e.sample_otg_frame_count(pollOtg, &pollFrame);
        }

        ScanoutBoFlow bo {};
        const bool gotBo = e.lookup_scanout_bo(res, surf, &bo);
        DispPipeHwFlow hw {};
        const bool gotHw = e.pipe_hw_info(pipe, &hw);
        queriedHw = true;
        pipeHdr10 = gotHw && hw.hdr10Active;

        VramFlipIn vin {};
        vin.hasBo         = gotBo;
        vin.vramValid     = bo.vramValid;
        vin.writeGen      = bo.writeGen;
        vin.producerReady = bo.producerReady;
        vin.seedKnown     = bo.seedKnown;
        vin.liveSeed      = bo.liveSeed;
        vin.syncedSeed    = bo.syncedSeed;
        vin.gpuMc         = bo.gpuMc;
        vin.boSize        = bo.size;
        vin.vramPitch     = bo.vramPitch;
        vin.boWidth       = bo.width;
        vin.boHeight      = bo.height;
        vin.surfW         = static_cast<uint32_t>(s.sw);
        vin.surfH         = static_cast<uint32_t>(s.sh);
        vin.surfBpr       = s.sbpr;
        vin.surfBpe       = s.bpe;
        vin.surfFmt       = s.fmt;
        vin.surfPlanes    = s.planes;
        vin.surfBase      = s.base;
        vin.pipeReady     = gotHw && hw.ready && !hw.transitionBusy &&
                            hw.nHubps > 0u && s.sw == static_cast<uint64_t>(s.rw) &&
                            s.sh == static_cast<uint64_t>(s.rh);
        vin.pipeW         = hw.width;
        vin.pipeH         = hw.height;
        vin.pipePitchPx   = hw.pitchPx;
        vin.pipeFmt       = hw.fmt;
        vin.pipeSwMode    = hw.sw;
        vin.pipeDcc       = hw.dcc;
        vin.scanoutLo     = hw.scanoutLo;
        vin.scanoutHi     = hw.scanoutHi;
        vin.fallbackMc    = hw.fallbackMc;
        vin.fallbackBytes = hw.fallbackBytes;
        vin.fp16DmlReady  = hw.fp16DmlReady;
        vin.pipeVblArmed  = hw.vblArmed;
        vin.boSwMode      = bo.swizzleMode;
        vin.tiledDmlReady = hw.tiledDmlReady;
        vin.tiledAllowed  = hw.tiledAllowed;
        vin.boDcc         = bo.dcc;
        vin.dccDmlReady   = hw.dccDmlReady;
        vin.dccAllowed    = hw.dccAllowed;
        vin.dmlSlotMask   = hw.dmlSlotMask;

        const uint32_t vr = vram_flip_validate(vin);
        uint64_t nowNs = e.now_ns();
        ReleaseBatch rel {};
        bool canCommit = false;
        bool timedOut = false;
        uint32_t quarantined = 0u;

        if (vr == kVfAdmit && slotIdx >= 0) {
            bool needLatchWait = false;
            uint32_t waitHubps[kMaxSlotHubps] { 0u, 0u };
            uint32_t waitNHubps = 1u;
            uint32_t waitOtg = 0u;
            uint64_t waitExpMc = 0ull;

            e.flip_lock();
            PipeFlipTable &ft = e.flips();
            pipe_flip_poll_retire(ft.s[slotIdx], pollOk, hwLatched, earliestMc, nowNs,
                                  /*forceRelease=*/false, false, rel, &timedOut, &quarantined,
                                  hasPollFrame, pollFrame, earliestMcs, nEarliest);
            if (timedOut) ++ft.txnTimeouts;
            ft.boQuarantined += quarantined;
            ft.boRetired += rel.count;
            needLatchWait = pipe_flip_needs_latch_wait(ft.s[slotIdx], bo.boToken);
            if (needLatchWait) {
                waitNHubps = pipe_slot_hubps(ft.s[slotIdx], waitHubps);
                waitOtg    = ft.s[slotIdx].otg;
                waitExpMc  = ft.s[slotIdx].pendingMc;
            }
            canCommit = pipe_flip_can_commit(ft.s[slotIdx], bo.boToken);
            e.flip_unlock();

            if (needLatchWait && e.wait_pending_flip_latched(pipe, waitHubps, waitNHubps, waitOtg, waitExpMc)) {
                pollOk = e.poll_flip_status_multi(waitHubps, waitNHubps, waitExpMc,
                                                  &hwLatched, &earliestMc, earliestMcs, &nEarliest);
                hasPollFrame = e.sample_otg_frame_count(waitOtg, &pollFrame);
                nowNs = e.now_ns();
                bool timedOut2 = false;
                uint32_t quarantined2 = 0u;
                const uint32_t relBefore = rel.count;

                e.flip_lock();
                pipe_flip_poll_retire(ft.s[slotIdx], pollOk, hwLatched, earliestMc, nowNs,
                                      /*forceRelease=*/false, false, rel, &timedOut2, &quarantined2,
                                      hasPollFrame, pollFrame, earliestMcs, nEarliest);
                if (timedOut2) ++ft.txnTimeouts;
                ft.boQuarantined += quarantined2;
                ft.boRetired += (rel.count - relBefore);
                canCommit = pipe_flip_can_commit(ft.s[slotIdx], bo.boToken);
                e.flip_unlock();

                DispPipeHwFlow hw2 {};
                if (!e.pipe_hw_info(pipe, &hw2) || !hw2.ready || hw2.transitionBusy ||
                    hw2.nHubps == 0u) {
                    if (hw2.transitionBusy) hw.transitionBusy = true;
                    canCommit = false;
                } else {
                    hw = hw2;
                    pipeHdr10 = hw.hdr10Active;
                }
            }
        }

        const VramFlipFmtSpec fs = vram_flip_resolve_surface_format(s.fmt, s.bpe);
        const uint32_t flipPitchPx = (fs.bpe != 0u) ? (bo.vramPitch / fs.bpe) : 0u;
        // While AGDC 0x711 advertises FLAT_ONLY (0x4000) without HW CSC/Degamma,
        // CoreDisplay already outputs BT.2020 ST.2084 PQ in 'RGhA' (matching 'l10r');
        // enabling CM_HDR_MULT + P3->BT2020 + MPCC_OGAM PQ here double-encodes PQ.
        const bool hdr10Fp16 = false;
        uint64_t flipAddr = bo.gpuMc;
        uint32_t flipVmid = 0u;
        bool mappedDispVm = false;
        bool flipReady = (vr == kVfAdmit && slotIdx >= 0 && canCommit);
        if (flipReady && bo.dcc) {
            uint64_t vmVa = 0ull;
            if (e.map_display_vm_bo(bo.boToken, bo.gpuMc, bo.size, true, &vmVa) && vmVa != 0ull) {
                flipAddr = vmVa;
                flipVmid = 15u;
                mappedDispVm = true;
            } else {
                flipReady = false;
            }
        }
        uint32_t startFrame = 0u;
        const bool hasStartFrame = flipReady ? e.sample_otg_frame_count(hw.otg, &startFrame) : false;
        if (flipReady &&
            e.program_flip(hw.dispIdx, hw.otg, hw.hubps, hw.nHubps, flipAddr,
                           hw.dispIdx == 0u, flipPitchPx, fs.cnvcFmt, fs.swapRb, hdr10Fp16,
                           bo.swizzleMode, bo.dcc, flipVmid)) {
            if (hw.dispIdx == 0u) e.set_disp_flip_owned(true);
            uint64_t dupBoToDrop = 0ull;
            bool dupVmMapped = false;
            e.flip_lock();
            PipeFlipTable &ft = e.flips();
            (void)pipe_flip_commit_vram(ft.s[slotIdx], bo.boToken, flipAddr, hw.fallbackMc,
                                        hw.hubps[0], hw.otg, hw.dispIdx, txn, nowNs, &dupBoToDrop,
                                        hw.fallbackPitchPx, hw.fallbackFmt, mappedDispVm, &dupVmMapped,
                                        hasStartFrame, startFrame, hw.hubps, hw.nHubps);
            ++ft.vramFlips;
            if (dupBoToDrop != 0ull) ++ft.vramSameBo;
            e.flip_unlock();
            if (dupBoToDrop != 0ull) {
                if (dupVmMapped) e.unmap_display_vm_bo(dupBoToDrop, false);
                e.release_scanout_bo(dupBoToDrop, false);
            }
            if (rel.count != 0u) {
                release_flip_batch(e, rel, false);
                e.notify_flip_waiters();
            }
            e.note_source(s);
            return kPfVramFlipped;
        }

        if (mappedDispVm && bo.boToken != 0ull) {
            e.unmap_display_vm_bo(bo.boToken, false);
        }
        if (gotBo && bo.boToken != 0ull) {
            e.release_scanout_bo(bo.boToken, false);
        }
        // If a modeset or WSAA Defer flipped transitionBusy 0->1 mid-call, return
        // kPfTransition without beginning a fallback restore so the live scanout BO
        // and gDispVramFlipOwned are not orphaned.
        if ((gotHw && hw.transitionBusy) || e.transition_busy(pipe)) {
            if (rel.count != 0u) {
                release_flip_batch(e, rel, false);
                e.notify_flip_waiters();
            }
            return kPfTransition;
        }
        uint32_t holdStartFrame = 0u;
        const bool hasHoldFrame =
            (vr == kVfProducerBusy && gotHw) ? e.sample_otg_frame_count(hw.otg, &holdStartFrame) : false;
        bool holdBusyFrontbuffer = false;
        if (slotIdx >= 0) {
            e.flip_lock();
            PipeFlipTable &ft = e.flips();
            PipeFlipSlot &sl = ft.s[slotIdx];
            if (vr != kVfAdmit && vr < kVfRejectCount) {
                ++ft.rejects[vr];
                if (vr == kVfNotValid || vr == kVfSeedStale ||
                    vr == kVfNotAuthoritative || vr == kVfProducerBusy) {
                    ++ft.staleRejects;
                }
            } else {
                ++ft.flipProgFail;
            }
            if (!canCommit || vr != kVfAdmit) {
                quarantined = 0u;
                pipe_flip_poll_retire(sl, pollOk, hwLatched, earliestMc, nowNs,
                                      /*forceRelease=*/false, false, rel, &timedOut, &quarantined,
                                      hasPollFrame, pollFrame, earliestMcs, nEarliest);
                if (timedOut) ++ft.txnTimeouts;
                ft.boQuarantined += quarantined;
                ft.boRetired += rel.count;
            }
            if (vr == kVfProducerBusy && sl.vramActive) {
                // Producer exceeded 1 vblank (~16 ms): hold the live VRAM frontbuffer
                // instead of restoring the stale console buffer or copying unsynced SysMem,
                // and pace txn completion to the next OTG VBLANK edge.
                (void)pipe_flip_note_held_busy(sl, txn, nowNs, hasHoldFrame, holdStartFrame);
                ++ft.vramHeldBusy;
                holdBusyFrontbuffer = true;
            } else if (sl.vramActive) {
                fbRestore.armed           = true;
                fbRestore.dispIdx         = sl.dispIdx;
                fbRestore.otg             = sl.otg;
                fbRestore.nHubps          = pipe_slot_hubps(sl, fbRestore.hubps);
                fbRestore.fallbackMc      = (gotHw && hw.fallbackMc != 0ull) ? hw.fallbackMc : sl.fallbackMc;
                fbRestore.fallbackPitchPx = (gotHw && hw.fallbackPitchPx != 0u) ? hw.fallbackPitchPx : sl.fallbackPitchPx;
                fbRestore.fallbackFmt     = (sl.fallbackFmt != 0u) ? sl.fallbackFmt : (gotHw ? hw.fallbackFmt : 0u);
                fbRestore.allowHw         = (!gotHw || !hw.transitionBusy);
                if (!pipe_flip_begin_restore(sl, fbRestore.fallbackMc, 0ull, nowNs)) {
                    ReleaseBatch extra {};
                    pipe_flip_poll_retire(sl, false, false, 0ull, nowNs,
                                          /*forceRelease=*/true, /*leak=*/true, extra);
                    ft.boRetired += extra.count;
                    for (uint32_t k = 0u; k < extra.count; ++k) {
                        rel.push(extra.items[k].boToken, extra.items[k].leak, extra.items[k].vmMapped);
                    }
                }
                ++ft.restores;
            }
            e.flip_unlock();
        }
        release_flip_batch(e, rel, false);
        if (holdBusyFrontbuffer) {
            e.note_source(s);
            return kPfVramHeldBusy;
        }
    }

    if (!sysmem_md(e, sm, &s.smLen, &md)) return kPfBadSrc;
    e.note_source(s);

    if (!queriedHw && s.fmt == kFmtRGhA) {
        DispPipeHwFlow hw {};
        if (e.pipe_hw_info(pipe, &hw)) {
            pipeHdr10 = hw.hdr10Active;
        }
    }
    const uint32_t planeFmt = (fbRestore.armed && fbRestore.fallbackFmt != 0u)
                                  ? fbRestore.fallbackFmt
                                  : e.plane_format(pipe);
    const CopyOp copyOp = copy_op_for_formats(s.fmt, planeFmt, pipeHdr10);
    if (!source_admitted(s.base, s.planes, s.fmt, s.bpe, planeFmt) || copyOp == kCopyReject) {
        return kPfFormat;
    }
    if (!geometry_agrees(s.sw, s.sh, s.sbpr, s.rw, s.rh, s.rbpr)) return kPfMismatch;

    ConsoleInfo c {};
    if (!e.console(pipe, &c)) return kPfNoConsole;
    const BoundsIn b { s.sw, s.sh, s.sbpr, s.smLen, c.width, c.height, c.stride, c.bytes, s.bpe };
    const uint32_t bv = bounds_check(b);
    if (bv != kBOk) return perf_reason_from_bounds(bv);

    // perform runs under the command gate and must never wire; read only submit-prepared MDs.
    const int ci = mdc_acquire(e.mdc(), md);
    if (ci < 0) {
        __atomic_add_fetch(&e.mdc().misses, 1ull, __ATOMIC_RELAXED);
        e.note_md(kMdNoteMiss, md, 0ull);
        return kPfNotPrepared;
    }
    uint8_t *buf = nullptr;
    uint32_t cap = 0u;
    const uint32_t sa = e.scratch_acquire(&buf, &cap);
    if (sa == 1u) {
        mdc_release(e.mdc(), ci);
        return kPfBusy;
    }
    if (sa != 0u) {
        mdc_release(e.mdc(), ci);
        return kPfNoScratch;
    }
    // Recovery rail: unified chunked SysMem -> BAR0 copy (works for any width
    // without a 16 KiB single-row HiDPI ceiling; never executes on the VRAM-flip hot path).
    const bool isRgha = (copyOp == kCopyRghaToBgra || copyOp == kCopyRghaToL10r ||
                         copyOp == kCopyRghaToL10rPq);
    const uint64_t srcBpe = isRgha ? 8ull : 4ull;
    uint32_t reason = kPfCopied;
    if (!buf || cap < srcBpe) {
        reason = kPfNoScratch;
    } else {
        const uint64_t maxChunkPx = static_cast<uint64_t>(cap) / srcBpe;
        for (uint64_t y = 0ull; y < s.sh && reason == kPfCopied; ++y) {
            for (uint64_t x = 0ull; x < s.sw; ) {
                const uint64_t chunkPx = ((s.sw - x) < maxChunkPx) ? (s.sw - x) : maxChunkPx;
                if (e.transition_busy(pipe)) {
                    reason = kPfTransition;
                    break;
                }
                if (!e.src_read(md, y * s.sbpr + x * srcBpe, buf, chunkPx * srcBpe)) {
                    reason = kPfSrcRead;
                    break;
                }
                if (isRgha) {
                    convert_rgha_chunk_inplace(buf, chunkPx, copyOp);
                } else if (copyOp != kCopyRaw) {
                    convert_row_inplace(buf, chunkPx, copyOp);
                }
                if (e.transition_busy(pipe)) {
                    reason = kPfTransition;
                    break;
                }
                if (!e.console_write(pipe, y * c.stride + x * 4ull, buf, chunkPx * 4ull)) {
                    reason = kPfDstWrite;
                    break;
                }
                *bytesOut += chunkPx * 4ull;
                x += chunkPx;
            }
        }
    }
    e.scratch_release();
    mdc_release(e.mdc(), ci);
    return reason;
}

// ---- Vblank timestamp stamping for CoreDisplay SetVBLInfo ------------------
struct VblSample {
    uint64_t periodNs;
    uint64_t delayNs;
    uint64_t nowAbs;
    uint32_t numer;
    uint32_t denom;
};

template <class E>
inline uint32_t vbl_stamp_flow(E &e, uint64_t pipe, uint64_t txn, uint32_t performReason) {
    if (!e.vbl_on()) return kVblOff;
    if (performReason == kPfDisarmed) return kVblDisarmed;
    if (!kptr_ok(txn)) return kVblBadTxn;
    if (!e.class_derives(txn, kTxnClass)) return kVblNotTxn;
    if (e.hung()) return kVblHung;
    VblSample s {};
    if (!e.vbl_sample(pipe, &s)) return kVblNoTiming;
    const VblPlan p = vbl_plan(s.nowAbs, s.delayNs, s.periodNs, s.numer, s.denom);
    if (!p.ok) return kVblBadMath;
    if (!e.wr64(txn + kTxnVblTime, p.t) || !e.wr64(txn + kTxnVblNext, p.next)) {
        return kVblWriteFail;
    }
    e.note_vbl(kVblWrote, p, s.periodNs, s.delayNs);
    return kVblWrote;
}

template <class E>
inline uint32_t perform_flow(E &e, uint64_t pipe, uint64_t txn) {
    const uint64_t t0 = e.now_ns();
    uint64_t bytes = 0ull;
    const uint32_t r = perform_inner(e, pipe, txn, &bytes);
    const uint32_t v = vbl_stamp_flow(e, pipe, txn, r);
    if (v != kVblWrote) {
        e.note_vbl(v, VblPlan{}, 0ull, 0ull);
    }
    e.note_perform(r, bytes, e.now_ns() - t0);
    return r;
}

// ---- Auto-disarm flows (WindowServer close, guard trip, and HUNG latch) ----
template <class E>
inline bool auto_disarm_flow(E &e, uint32_t cause) {
    if (!e.armed() && !ws_rearm_pending(e.ws_rearm())) return false;
    ws_rearm_clear_pending(e.ws_rearm());
    e.disarm();
    const bool hung = (cause == kAdHung) || e.hung();
    flip_teardown_flow(e, /*restoreHw=*/!hung, /*syncRelease=*/e.sync_flip_release() && !hung, /*leak=*/hung);
    mdc_teardown(e);
    reload_shut(e.rw());
    mode_change_shut(e.mc());
    e.note_autodisarm(cause);
    e.notify_accel_unavailable();
    return true;
}

template <class E>
inline bool ws_client_closed_flow(E &e, bool closingIsWsSession) {
    if (!ws_close_disarms(e.latch_on(), closingIsWsSession)) return false;
    guard_clear_pid(e.guard());
    if (e.armed() && reload_tolerate_close(e)) return false;
    if (!e.armed() && !ws_rearm_pending(e.ws_rearm())) return false;
    if (ws_rearm_try_consume(e.ws_rearm(), e.hung())) {
        // Set pending before soft-disarming so a racing HUNG latch never sees both false.
        // Keep accel+0xccf == 1 so the respawned WindowServer can open type-4 UC and reach slot 267.
        ws_rearm_set_pending(e.ws_rearm());
        e.disarm_soft();
        const bool hung = e.hung();
        flip_teardown_flow(e, /*restoreHw=*/!hung, /*syncRelease=*/!hung, /*leak=*/hung);
        mdc_teardown(e);
        e.clear_pipes_active();
        e.reset_primary_wsaa_defer();
        guard_reset(e.guard());
        reload_shut(e.rw());
        mode_change_shut(e.mc());
        ival_reset(e.ivl());
        e.clear_autodisarm();
        e.note_ws_rearm(ws_rearm_count(e.ws_rearm()));
        return false;
    }
    return auto_disarm_flow(e, e.hung() ? kAdHung : kAdWsClose);
}

template <class E>
inline bool hung_latched_flow(E &e) {
    if (!e.latch_on()) return false;
    return auto_disarm_flow(e, kAdHung);
}

// ---- Slot 267: initFramebufferResource -------------------------------------
template <class E>
inline int init_fb_flow(E &e, uint64_t pipe, uint64_t res, uint64_t *ret) {
    if (!e.known_pipe(pipe)) return 0;
    uint8_t *obj = e.standin(pipe);
    if (!obj) return 0;
    standin_fill(obj);
    if (!e.wr8(pipe + kPipeActive, 1u)) return 0;
    e.note_init_fb(pipe, res);
    *ret = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(obj));
    if (ws_rearm_pending(e.ws_rearm())) {
        if (e.hung()) {
            (void)auto_disarm_flow(e, kAdHung);
        } else if (e.arm_write(1u)) {
            ws_rearm_clear_pending(e.ws_rearm());
            if (e.hung()) {
                (void)auto_disarm_flow(e, kAdHung);
            } else {
                guard_reset(e.guard());
                mode_change_shut(e.mc());
                ival_reset(e.ivl());
                e.clear_autodisarm();
            }
        } else {
            (void)auto_disarm_flow(e, kAdWsClose);
        }
    }
    if (e.armed()) {
        const int32_t pid = e.caller_pid();
        if (reload_on_init_fb(e) || mode_change_consume_flow(e)) {
            guard_note_pid(e.guard(), pid);
        } else if (guard_on_init_fb(e.guard(), e.now_ns(), pid)) {
            (void)auto_disarm_flow(e, kAdGuard);
        }
    }
    return 1;
}

template <class E>
inline uint64_t iscomplete_flow(E &e, uint64_t pipe, uint64_t txn) {
    const int slotIdx = e.flip_slot(pipe);
    if (slotIdx < 0) return 1ull;

    bool needPoll = false;
    uint32_t hubps[kMaxSlotHubps] { 0u, 0u };
    uint32_t nHubps = 1u;
    uint32_t otg = 0u;
    uint64_t expMc = 0ull;
    e.flip_lock();
    const PipeFlipSlot &sl0 = e.flips().s[slotIdx];
    needPoll = sl0.flipPending || sl0.retireCount != 0u || sl0.quarantineCount != 0u;
    nHubps   = pipe_slot_hubps(sl0, hubps);
    otg      = sl0.otg;
    expMc    = sl0.pendingMc;
    e.flip_unlock();

    if (!needPoll) return 1ull;

    bool hwLatched = false;
    uint64_t earliestMc = 0ull;
    uint64_t earliestMcs[kMaxSlotHubps] {};
    uint32_t nEarliest = 0u;
    const bool pollOk      = e.poll_flip_status_multi(hubps, nHubps, expMc,
                                                      &hwLatched, &earliestMc,
                                                      earliestMcs, &nEarliest);
    uint32_t curFrame      = 0u;
    const bool hasCurFrame = e.sample_otg_frame_count(otg, &curFrame);
    const bool armed       = e.armed();
    const bool hung        = e.hung();
    const bool transBusy   = e.transition_busy(pipe) || !e.pipe_vbl_armed(pipe);
    const uint64_t nowNs   = e.now_ns();

    ReleaseBatch rel {};
    bool timedOut = false;
    uint32_t quarantined = 0u;
    bool clearDisp0Owned = false;

    e.flip_lock();
    PipeFlipTable &ft = e.flips();
    PipeFlipSlot &sl  = ft.s[slotIdx];
    const bool wasDisp0Active = sl.vramActive && sl.dispIdx == 0u;
    const uint64_t done = pipe_flip_is_complete(
        sl, txn, armed, hung, transBusy, pollOk, hwLatched, earliestMc, nowNs, rel,
        &timedOut, &quarantined, hasCurFrame, curFrame, earliestMcs, nEarliest);
    if (wasDisp0Active && !sl.vramActive) clearDisp0Owned = true;
    if (done == 0ull) ++ft.txnWaits;
    if (timedOut) ++ft.txnTimeouts;
    ft.boQuarantined += quarantined;
    ft.boRetired += rel.count;
    e.flip_unlock();

    if (clearDisp0Owned) {
        e.set_disp_flip_owned(false);
    }
    if (rel.count != 0u) {
        if (hung || !e.sync_flip_release()) {
            e.defer_flip_batch(rel, hung);
        } else {
            release_flip_batch(e, rel, false);
        }
        e.notify_flip_waiters();
    }
    return done;
}

// ---- Display pipe transaction validation (slot 276) ------------------------
template <class E>
inline uint64_t validate_txn_flow(E &e, uint64_t pipe, uint64_t txn) {
    (void)pipe;
    TxnValidateIn in {};
    in.txnPtrOk = kptr_ok(txn);
    in.hung     = e.hung();
    if (in.txnPtrOk) {
        in.classOk = e.class_is(txn, kTxnClass);
    }
    if (in.txnPtrOk && in.classOk) {
        uint64_t dirty = 0ull;
        uint32_t st = 0u;
        if (e.rd64(txn + kTxnDirty, &dirty) && e.rd32(txn + kTxnStatus, &st)) {
            in.fieldsKnown = true;
            in.dirtyMask   = dirty;
            if ((dirty & kDirtyPlane0) != 0ull) {
                in.hasPlane0 = true;
                uint64_t arr = 0ull;
                if (!e.rd64(txn + kTxnPlanes, &arr) || !kptr_ok(arr)) {
                    in.resPtrValid  = false;
                    in.surfPtrValid = false;
                } else {
                    uint64_t res = 0ull, surf = 0ull;
                    const bool okRes  = e.rd64(arr + kPlaneRes, &res);
                    const bool okSurf = e.rd64(arr + kPlaneSurf, &surf);
                    in.resPtrValid  = okRes && (res == 0ull || kptr_ok(res));
                    in.surfPtrValid = okSurf && (surf == 0ull || kptr_ok(surf));
                    if (in.surfPtrValid && surf != 0ull) {
                        in.surfPresent = true;
                        uint64_t w = 0ull, h = 0ull, bpr = 0ull;
                        uint16_t bpe = 0u;
                        if (e.rd64(surf + kSurfW, &w) &&
                            e.rd64(surf + kSurfH, &h) &&
                            e.rd64(surf + kSurfBpr, &bpr) &&
                            e.rd16(surf + kSurfBpe, &bpe) &&
                            w <= 0xFFFFFFFFull && h <= 0xFFFFFFFFull) {
                            in.surfKnown = true;
                            in.surfW     = static_cast<uint32_t>(w);
                            in.surfH     = static_cast<uint32_t>(h);
                            in.surfBpr   = bpr;
                            in.surfBpe   = static_cast<uint32_t>(bpe);
                        }
                    }
                }
            }
        }
    }
    return static_cast<uint64_t>(validate_txn_verdict(in));
}

// ---- GarnetMetalOps::disp_hook dispatcher (slots 267/276/277/278/279) ------
template <class E>
inline int hook_dispatch(E &e, uint32_t cls, uint32_t slot, uint64_t self,
                         const uint64_t *args, uint32_t nargs, uint64_t *ret) {
    if (cls != GARNET_VC_DISPLAYPIPE || !args || !ret || nargs > 6u) return 0;
    if (!e.latch_on()) return 0;
    switch (slot) {
    case 267u: // initFramebufferResource
        if (nargs != 2u) return 0;
        return init_fb_flow(e, self, args[1], ret);
    case 276u: // validateTransaction
        if (nargs != 1u) return 0;
        *ret = validate_txn_flow(e, self, args[0]);
        return 1;
    case 277u: // performTransaction
        if (nargs != 1u || !e.known_pipe(self)) return 0;
        guard_on_perform(e.guard());
        (void)perform_flow(e, self, args[0]);
        *ret = 0ull; // Always retire the transaction ring slot cleanly.
        return 1;
    case 278u: // isTransactionComplete
        if (nargs != 1u || !e.known_pipe(self)) return 0;
        *ret = iscomplete_flow(e, self, args[0]);
        return 1;
    case 279u: { // submitTransaction
        if (nargs != 1u || !e.known_pipe(self)) return 0;
        ival_note(e.ivl(), e.now_ns());
        uint32_t st = 0u;
        const bool known = kptr_ok(args[0]) && e.rd32(args[0] + kTxnStatus, &st);
        *ret = submit_result(known, st);
        if (*ret == kWillPerform) {
            (void)submit_prepare(e, self, args[0]);
        }
        return 1;
    }
    default:
        return 0;
    }
}

// ---- Display pipe adoption (pre-register) and arming -----------------------
template <class E>
inline PipeProbe probe_pipe_with_retry(E &e, uint32_t *verdictOut) {
    PipeProbe after = e.probe_pipe();
    uint32_t v = pipe_verdict(after);
    if (adopt_status_retryable(v)) {
        const uint64_t t0 = e.now_ns();
        const uint64_t maxNs = static_cast<uint64_t>(kAdoptMismatchRetryMaxMs) * 1000000ull;
        uint32_t retries = 0u;
        while (adopt_status_retryable(v) && retries < kAdoptMismatchMaxRetries) {
            const uint64_t now = e.now_ns();
            if (now >= t0 && (now - t0) >= maxNs) break;
            if (!e.adopt_retry_wait()) break;
            ++retries;
            after = e.probe_pipe();
            v = pipe_verdict(after);
        }
        e.note_adopt_retry(retries, v, after);
    }
    if (verdictOut) *verdictOut = v;
    return after;
}

template <class E>
inline uint32_t adopt_inner(E &e) {
    if (!e.find_accel()) return kNoAccel;
    if (!e.accel_layout_ok()) return kAccelLayout;
    const PipeProbe before = e.probe_pipe();
    const uint32_t pre = adopt_precheck(before);
    if (pre != kOk && pre != kAlready) return pre;
    e.facts_add(kNeedFacts);
    if (!facts_ok(e.facts())) return kFactsOff;
    if (pre == kOk && !e.request_probe()) return kProbeFailed;
    uint32_t v = kNoPipe;
    const PipeProbe after = probe_pipe_with_retry(e, &v);
    if (v != kOk) return v;
    if (!e.publish_caps()) return kCapsFailed;
    e.record_adopted(after);
    return pre == kAlready ? kAlready : kOk;
}

template <class E>
inline uint32_t adopt_flow(E &e) {
    if (!e.latch_on()) return kOff;
    if (!e.adopt_begin()) return kBusy;
    const uint32_t st = adopt_inner(e);
    if (st == kNullPipe) e.note_null_pipe();
    e.adopt_end(st);
    return st;
}

template <class E>
inline uint32_t refresh_pipes_flow(E &e) {
    if (!e.latch_on()) return kOff;
    if (!e.adopt_begin()) return kBusy;
    uint32_t st = kNoAccel;
    do {
        if (!e.find_accel()) { st = kNoAccel; break; }
        if (!e.accel_layout_ok()) { st = kAccelLayout; break; }
        if (!e.request_probe()) { st = kProbeFailed; break; }
        const PipeProbe after = probe_pipe_with_retry(e, &st);
        if (st == kOk) e.record_adopted(after);
    } while (false);
    if (st == kNullPipe) e.note_null_pipe();
    e.adopt_end(st);
    return st;
}

template <class E>
inline uint32_t arm_flow(E &e, uint64_t arg) {
    ArmIn a { false, false, false, false };
    if (arg == 1ull) {
        a.latchOn = e.latch_on();
        a.factsOk = facts_ok(e.facts());
        if (a.latchOn && a.factsOk) {
            a.pipeOk = pipe_ok(e.probe_pipe());
            if (a.pipeOk) a.accelLayoutOk = e.accel_layout_ok();
        }
    }
    const uint32_t d = arm_decide(arg, a);
    if (d != kOk) return d;
    if (arg == 0ull) {
        ws_rearm_clear_pending(e.ws_rearm());
        e.disarm();
        flip_teardown_flow(e, /*restoreHw=*/!e.hung(), /*syncRelease=*/true, /*leak=*/e.hung());
        mdc_teardown(e);
        reload_shut(e.rw());
        mode_change_shut(e.mc());
        return kOk;
    }
    if (e.hung()) return kOff;
    ws_rearm_clear_pending(e.ws_rearm());
    guard_reset(e.guard());
    mode_change_shut(e.mc());
    ival_reset(e.ivl());
    const bool ok = e.arm_write(1u);
    if (ok) e.clear_autodisarm();
    return ok ? static_cast<uint32_t>(kOk) : static_cast<uint32_t>(kWriteFailed);
}

// ---- Event-machine stamp inspection ----------------------------------------
struct StampsOut {
    uint64_t em;
    uint32_t count, clamped, completed, submitted;
    bool     hazard;
};

template <class E>
inline uint32_t stamps_flow(E &e, StampsOut *o) {
    const uint64_t acc = e.accel_addr();
    uint64_t em = 0ull;
    if (!acc) return kNoAccel;
    if (!e.rd64(acc + kAccelEm, &em) || !kptr_ok(em) || !e.class_is(em, "GarnetEventMachine")) {
        return kNoEventMachine;
    }
    o->em = em;
    if (!e.rd32(em + kEmCount, &o->count) ||
        !e.rd32(em + kEmDone, &o->completed) ||
        !e.rd32(em + kEmSub, &o->submitted)) {
        return kNoEventMachine;
    }
    o->clamped = stamp_walk_bound(o->count);
    o->hazard = stamp_hazard(o->completed, o->submitted);
    return kOk;
}

// ---- Resource slot 62 (calculateIOSurfaceDeviceCacheVRAMBytes) -------------
constexpr uint32_t kResOutBpr   = 0xb8u;
constexpr uint32_t kResOutAlloc = 0xc8u;

template <class E>
inline int res62_flow(E &e, uint64_t res, const uint64_t *args, uint32_t nargs,
                      uint64_t *ret, bool shortcutSwitch) {
    if (!e.latch_on() || !args || !ret || nargs != 2u || !kptr_ok(res)) return 0;
    if ((e.facts() & GARNET_FACT_RESOURCE) == 0u) return 0;
    if (!kptr_ok(args[0]) || !kptr_ok(args[1]) || args[0] == args[1] ||
        (args[0] & 7ull) != 0ull || (args[1] & 7ull) != 0ull) {
        return 0;
    }
    Res62In in {};
    in.switchOn = shortcutSwitch;
    uint64_t sm = 0ull, dc = 0ull, surf = 0ull;
    uint8_t fl = 0u;
    if (e.rd64(res + kResSysMem, &sm) && kptr_ok(sm)) {
        in.smKnown    = e.rd64(sm + kSmLen, &in.smLen);
        in.flagsKnown = e.rd8(sm + kSmFlags, &fl);
        in.bit4       = (fl & kSmBit4) != 0u;
    }
    if (e.rd64(res + kResDc, &dc) && kptr_ok(dc) &&
        e.rd64(dc + kDcSurf, &surf) && kptr_ok(surf)) {
        in.surfKnown = e.rd64(surf + kSurfBpr, &in.surfBpr);
    }
    const Res62Plan p = res62_plan(in);
    e.note_res62(p, in.smKnown, in.surfKnown, in.flagsKnown, in.bit4);
    if (p.shortcut) {
        uint8_t f = 0u;
        uint64_t smp = 0ull;
        if (e.rd8(res + kResShortcutFlag, &f) && e.rd64(res + kResSysMem, &smp)) {
            (void)e.wr64(res + kResPrepared, smp);
            (void)e.wr8(res + kResShortcutFlag, static_cast<uint8_t>(f | kResShortcutBit));
        }
    }
    if (!p.handled) return 0;
    if (!e.wr64(args[0], p.allocSize) || !e.wr64(args[1], p.bytesPerRow)) return 0;
    *ret = 0ull;
    return 1;
}

} // namespace rdna4disp
