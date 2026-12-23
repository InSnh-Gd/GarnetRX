// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_app_policy.cpp: G4 app allowlist/denylist, strike table, shared
// non-WindowServer VRAM/visible-VRAM budget accounting, rate-limited log gate,
// APP selector alias counters, and G5 WindowServer-priority credit scheduler.

#include "garnet_submit_internal.hpp"

namespace amdgpu {

namespace {

uint32_t gAppsLatch           { rdna4latch::kLatchUnset };
uint32_t gAllowStrictLatch    { rdna4latch::kLatchUnset };
uint32_t gG5Latch             { rdna4latch::kLatchUnset };
uint64_t gAppVisCapBootBytes  { 0ull };
bool     gAllowSeeded         { false };

uint64_t                    gAllowList[rdna4native::g4::kMaxEntries]     {};
uint64_t                    gDenyList[rdna4native::g4::kMaxDenyEntries]  {};
rdna4native::g4::StrikeTab  gStrikes                                     {};

uint64_t gAliasCount30   { 0ull };
uint64_t gAliasCount31   { 0ull };
uint64_t gAliasCount39   { 0ull };
volatile uint32_t gKillSwitch { 0u };

uint32_t cp_ring_free_dwords() {
    if (!gCtx || !gCtx->cp.inited || gCtx->cp.ring_size_dwords == 0u || !gCtx->cp.rptr_cpu) {
        return 0u;
    }
    const uint32_t mask = gCtx->cp.ring_ptr_mask;
    const uint32_t size = gCtx->cp.ring_size_dwords;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const uint32_t rptr = (*gCtx->cp.rptr_cpu) & mask;
    const uint32_t wptr = static_cast<uint32_t>(gCtx->cp.wptr) & mask;
    const uint32_t used = (wptr - rptr) & mask;
    return (used < size) ? (size - used) : 0u;
}

void ensure_allow_seeded_locked() {
    if (gAllowSeeded) return;
    gAllowSeeded = true;
    if (allowlist_strict_on()) {
        for (uint32_t i = 0u; i < kGarnetDefaultAppAllowCount; ++i) {
            const uint64_t key = rdna4a_comm_key(kGarnetDefaultAppAllow[i]);
            (void)rdna4native::g4::al_add(gAllowList, key);
        }
    }
}

} // namespace

__attribute__((weak)) bool n1c_kill_switch() {
    return __atomic_load_n(&gKillSwitch, __ATOMIC_ACQUIRE) != 0u;
}

__attribute__((weak)) void n1c_set_kill_switch(bool on) {
    __atomic_store_n(&gKillSwitch, on ? 1u : 0u, __ATOMIC_RELEASE);
}

bool apps_on() {
    uint32_t v = __atomic_load_n(&gAppsLatch, __ATOMIC_ACQUIRE);
    if (v == rdna4latch::kLatchUnset) {
        uint32_t arg = 1u;
        const bool present = PE_parse_boot_argn("garnet-apps", &arg, sizeof(arg));
        v = rdna4native::g4::latch_value(present, arg);
        __atomic_store_n(&gAppsLatch, v, __ATOMIC_RELEASE);
    }
    return rdna4native::g4::apps_enabled(rdna4native::g4::latch_is_on(v), multi_on());
}

bool n1c_apps_enabled() {
    return apps_on();
}

bool allowlist_strict_on() {
    uint32_t v = __atomic_load_n(&gAllowStrictLatch, __ATOMIC_ACQUIRE);
    if (v == rdna4latch::kLatchUnset) {
        uint32_t arg = 0u;
        const bool present = PE_parse_boot_argn("garnet-apps-allowlist", &arg, sizeof(arg));
        v = rdna4native::g4::strict_latch_value(present, arg);
        __atomic_store_n(&gAllowStrictLatch, v, __ATOMIC_RELEASE);
    }
    return rdna4native::g4::latch_is_on(v);
}

bool n1c_app_denied_lockfree(const char *comm) {
    if (!comm || comm[0] == '\0') return false;
    return rdna4native::g4::dl_contains(gDenyList, rdna4a_comm_key(comm));
}

bool n1c_app_allowed(const char *comm, bool *struckOut, bool *deniedOut, bool *strictOut) {
    n1c_ensure_locks();
    const bool strict = allowlist_strict_on();
    if (strictOut) *strictOut = strict;
    if (struckOut) *struckOut = false;
    if (deniedOut) *deniedOut = false;
    if (!apps_on()) return false;

    const uint64_t key = rdna4a_comm_key(comm);
    ScopedLock tbl(gSessionTableLock);
    ensure_allow_seeded_locked();

    const bool isVideoHelper = rdna4native::policy::video_helper_name(comm);
    const uint64_t nowNs = n1c_now_ns();
    bool resetStrikes = false;
    rdna4native::g4::strike_decay_and_reset(gStrikes, key, nowNs, isVideoHelper, &resetStrikes);
    uint32_t strikes = rdna4native::g4::strike_count(gStrikes, key);
    bool effectiveReset = false;
    const bool struck = rdna4native::g4::strike_effective_refused(
        strikes, rdna4native::g4::strike_last_ns(gStrikes, key), nowNs, isVideoHelper, &effectiveReset);
    if (effectiveReset && !resetStrikes) {
        rdna4native::g4::strike_clear(gStrikes, key);
        strikes = 0u;
    }
    if (struckOut) *struckOut = struck;
    if (struck) return false;

    const bool denied = rdna4native::g4::dl_contains(gDenyList, key);
    if (deniedOut) *deniedOut = denied;
    if (denied) return false;

    const bool listed = rdna4native::g4::al_contains(gAllowList, key);
    return rdna4native::g4::app_admit(listed, strikes, strict, denied);
}

IOReturn n1c_mark_app(const N1cRef &ref, uint64_t key) {
    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    s->isApp  = true;
    s->appKey = key;
    IOLockUnlock(s->lock);
    return kIOReturnSuccess;
}

void n1c_video_strike(uint64_t appKey) {
    if (appKey == 0ull) return;
    n1c_ensure_locks();
    ScopedLock tbl(gSessionTableLock);
    const uint64_t nowNs = n1c_now_ns();
    (void)rdna4native::g4::strike_add_at(gStrikes, appKey, nowNs ? nowNs : 1ull);
}

// ---- Shared non-WindowServer VRAM / visible-VRAM budget --------------------
namespace {

uint64_t app_vis_boot_cap_bytes() {
    uint64_t bootCap = __atomic_load_n(&gAppVisCapBootBytes, __ATOMIC_ACQUIRE);
    if (bootCap == 0ull) {
        uint32_t argMiB = 0u;
        bool present = PE_parse_boot_argn("garnet-appvis-mb", &argMiB, sizeof(argMiB));
        if (!present) {
            present = PE_parse_boot_argn("garnet-appvis", &argMiB, sizeof(argMiB));
        }
        bootCap = rdna4native::g4::appvis_cap_bytes(present, argMiB);
        __atomic_store_n(&gAppVisCapBootBytes, bootCap, __ATOMIC_RELEASE);
    }
    return bootCap;
}

} // namespace

uint64_t app_vram_cap_bytes_for(uint64_t visPool, uint64_t hiPool,
                                uint64_t visibleVram, uint64_t realVram) {
    const uint64_t bootCap = rdna4native::g4::is_full_bar_visible(visibleVram)
        ? 0ull : app_vis_boot_cap_bytes();
    return rdna4native::g4::app_vram_cap(visPool, hiPool, visibleVram, realVram, bootCap);
}

uint64_t app_vram_cap_bytes() {
    if (!gCtx) return 0ull;
    const uint64_t visPool = gCtx->gmc.vram_alloc.is_inited() ? gCtx->gmc.vram_alloc.size() : 0ull;
    const uint64_t hiPool  = gCtx->gmc.vram_alloc_hi.is_inited() ? gCtx->gmc.vram_alloc_hi.size() : 0ull;
    return app_vram_cap_bytes_for(visPool, hiPool, gCtx->gmc.visible_vram_size, gCtx->gmc.real_vram_size);
}

uint64_t app_vis_cap_bytes() {
    if (!gCtx) return 0ull;
    const uint64_t visPool = gCtx->gmc.vram_alloc.is_inited() ? gCtx->gmc.vram_alloc.size() : 0ull;
    const uint64_t vis     = gCtx->gmc.visible_vram_size;
    const uint64_t bootCap = rdna4native::g4::is_full_bar_visible(vis) ? 0ull : app_vis_boot_cap_bytes();
    return rdna4native::g4::app_vis_cap(visPool, vis, bootCap);
}

bool app_budget_take(Session *s, uint64_t bytes, bool vis) {
    if (!s || !s->isApp) return true;
    const uint64_t vramCap = app_vram_cap_bytes();
    const uint64_t visCap  = app_vis_cap_bytes();
    if (bytes > vramCap || gAppVramHeld > vramCap - bytes) return false;
    if (vis && (bytes > visCap || gAppVisHeld > visCap - bytes)) return false;
    gAppVramHeld += bytes;
    if (vis) gAppVisHeld += bytes;
    return true;
}

void app_budget_drop(Session *s, uint64_t bytes, bool vis) {
    if (!s || !s->isApp) return;
    gAppVramHeld = gAppVramHeld >= bytes ? (gAppVramHeld - bytes) : 0ull;
    if (vis) gAppVisHeld = gAppVisHeld >= bytes ? (gAppVisHeld - bytes) : 0ull;
}

// ---- G4 allow/deny diagnostic verbs & APP selector alias telemetry ---------
IOReturn n1c_app_verb(uint64_t arg, uint64_t *o) {
    if (!o) return kIOReturnBadArgument;
    n1c_ensure_locks();
    ScopedLock tbl(gSessionTableLock);
    ensure_allow_seeded_locked();
    (void)rdna4native::g4::verb_run(apps_on(), gAllowList, arg, o, &gStrikes);
    return kIOReturnSuccess;
}

IOReturn n1c_app_deny_verb(uint64_t arg, uint64_t *o) {
    if (!o) return kIOReturnBadArgument;
    n1c_ensure_locks();
    ScopedLock tbl(gSessionTableLock);
    (void)rdna4native::g4::deny_verb_run(apps_on(), gDenyList, arg, o);
    return kIOReturnSuccess;
}

void n1c_note_app_sel_alias(uint32_t rawSel) {
    if (rawSel == RDNA4N_SEL_BOCREATE_APP) {
        __atomic_fetch_add(&gAliasCount30, 1ull, __ATOMIC_RELAXED);
    } else if (rawSel == RDNA4N_SEL_BO_IMPORT_HOST_APP) {
        __atomic_fetch_add(&gAliasCount31, 1ull, __ATOMIC_RELAXED);
    } else if (rawSel == RDNA4N_SEL_BUFFER_COPY_APP) {
        __atomic_fetch_add(&gAliasCount39, 1ull, __ATOMIC_RELAXED);
    }
}

void n1c_app_sel_stats(bool reset, uint64_t *outExtra, uint32_t outCount) {
    if (outExtra && outCount >= 3u) {
        if (reset) {
            outExtra[0] = __atomic_exchange_n(&gAliasCount30, 0ull, __ATOMIC_ACQ_REL);
            outExtra[1] = __atomic_exchange_n(&gAliasCount31, 0ull, __ATOMIC_ACQ_REL);
            outExtra[2] = __atomic_exchange_n(&gAliasCount39, 0ull, __ATOMIC_ACQ_REL);
        } else {
            outExtra[0] = __atomic_load_n(&gAliasCount30, __ATOMIC_RELAXED);
            outExtra[1] = __atomic_load_n(&gAliasCount31, __ATOMIC_RELAXED);
            outExtra[2] = __atomic_load_n(&gAliasCount39, __ATOMIC_RELAXED);
        }
    }
}

// ---- G5 WindowServer-priority app credit scheduler -------------------------
bool g5_on() {
    uint32_t v = __atomic_load_n(&gG5Latch, __ATOMIC_ACQUIRE);
    if (v == rdna4latch::kLatchUnset) {
        uint32_t arg = 1u;
        const bool present = PE_parse_boot_argn("garnet-g5", &arg, sizeof(arg));
        v = rdna4native::g5::latch_value(present, arg);
        __atomic_store_n(&gG5Latch, v, __ATOMIC_RELEASE);
        uint32_t kArg = 1u;
        bool kPres = PE_parse_boot_argn("garnet-g5-k", &kArg, sizeof(kArg));
        if (!kPres) {
            kPres = PE_parse_boot_argn("garnet-g5credit", &kArg, sizeof(kArg));
        }
        gG5State.creditK = rdna4native::g5::credit_value(kPres, kArg);
    }
    return rdna4native::g5::on_effective(v == rdna4native::g2::kLatchOn, multi_on());
}

void g5_note_ws_submit(uint64_t nowNs) {
    ScopedLock lk(gHangLock);
    gG5State.lastWsNs = nowNs;
}

static bool g5_credit_check_ex(Session *s, uint64_t nowNs, uint32_t ringFreeDw, uint32_t needDw) {
    if (!s || s->ws) return true;
    const uint64_t emitted = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
    const uint64_t retired = gfx_seq_read();
    ScopedLock lk(gHangLock);
    const bool wsActive = rdna4native::g5::ws_active(gWsSessId != 0u, gG5State.lastWsNs, nowNs);
    const uint32_t inFlight = rdna4native::g5::app_in_flight(
        gOwners, retired, emitted, gWsSessId, gG5State.creditK + 1u);
    const bool older = rdna4native::g5::older_waiter(gG5State.since, s->slot, nowNs);
    const uint32_t verdict = rdna4native::g5::admit(
        true, false, wsActive, gG5State.creditK, inFlight,
        ringFreeDw, needDw, rdna4native::g5::kReserveDw, older);
    if (verdict == rdna4native::g5::kAdmit) {
        rdna4native::g5::since_clear(gG5State.since, s->slot);
        return true;
    }
    rdna4native::g5::since_mark(gG5State.since, s->slot, nowNs);
    return false;
}

bool g5_credit_check(Session *s, uint64_t nowNs) {
    const uint32_t ringFreeDw = cp_ring_free_dwords();
    return g5_credit_check_ex(s, nowNs, ringFreeDw, 64u);
}

} // namespace amdgpu
