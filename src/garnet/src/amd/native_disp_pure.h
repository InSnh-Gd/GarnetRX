// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// native_disp_pure.h: Pure decisions and IOAcceleratorFamily2 layout constants
// for Garnet's live IOAccelDisplayPipe runtime (adoption, arming, slots
// 267/277/278/279, resource slot 62, prepared-descriptor cache, BAR0 console
// bounds, vblank timestamps, crash-loop guard, and reload/mode-change windows).

#pragma once

#include <stdint.h>

#include "../GarnetMetalOps.h"
#include "../dcn/dcn41_gamma_pure.h"
#include "../dcn/dcn_display_pipe_pure.h"
#include "garnet_boot_default_pure.h"
#include "garnet_latch_pure.h"
#include "native_metal_pure.h"

namespace rdna4m6 {
constexpr uint32_t kInstDp   = 0u;
constexpr uint32_t kInstMonA = 1u;
constexpr uint32_t kInstMonB = 2u;
constexpr uint32_t otg_of_inst(uint32_t inst) { return inst <= 2u ? inst : 0u; }
} // namespace rdna4m6

namespace rdna4disp {

// ---- Return codes and display-pipe statuses --------------------------------
constexpr uint32_t kIoOk        = 0u;
// kIOReturnNotReady tells IOAccelDisplayPipe::submitTransaction to proceed to
// performTransaction without inserting an event-machine fence.
constexpr uint32_t kWillPerform = 0xE00002D8u;

enum Status : uint32_t {
    kOk               = 0u,
    kBadArg           = 1u,
    kOff              = 2u,
    kNoAccel          = 3u,
    kAccelLayout      = 4u,
    kFactsOff         = 5u,
    kHasPipes         = 6u,
    kNoPipe           = 7u,
    kPipeNotOurs      = 8u,
    kPipeMismatch     = 9u,
    kProbeFailed      = 10u,
    kAlready          = 11u,
    kWriteFailed      = 12u,
    kNoDisplayMachine = 13u,
    kCapsFailed       = 14u,
    kBusy             = 15u,
    kNoEventMachine   = 16u,
    kNullPipe         = 17u,
    kFbNub            = 18u,
    kStatusCount      = 19u,
};

constexpr const char *status_name(uint32_t s) {
    return s == kOk               ? "OK"
         : s == kBadArg           ? "bad argument"
         : s == kOff              ? "display is OFF (garnet-metal-disp=0)"
         : s == kNoAccel          ? "no GarnetAccelerator attached to GPU PCI device"
         : s == kAccelLayout      ? "accelerator positive controls failed"
         : s == kFactsOff         ? "required resource factory bits are off"
         : s == kHasPipes         ? "display machine holds unverified pipes"
         : s == kNoPipe           ? "no display pipe exists"
         : s == kPipeNotOurs      ? "display pipe is not a verified GarnetDisplayPipe"
         : s == kPipeMismatch     ? "display pipe back-links do not match accelerator/DM/primary FB"
         : s == kProbeFailed      ? "requestProbe(1) failed"
         : s == kAlready          ? "already adopted"
         : s == kWriteFailed      ? "gate-byte write did not read back"
         : s == kNoDisplayMachine ? "accel+0x378 is not a GarnetDisplayMachine"
         : s == kCapsFailed       ? "IOAccelDisplayPipeCapabilities could not be published"
         : s == kBusy             ? "another display adoption is already in progress"
         : s == kNoEventMachine   ? "accel+0x380 is not a GarnetEventMachine"
         : s == kNullPipe         ? "display machine stored a NULL pipe"
         : s == kFbNub            ? "display nub interlock refused adoption"
         : "unknown";
}

// ---- Boot-arg latch (default ON unless garnet-metal-disp=0) ----------------
using rdna4latch::kLatchUnset;
using rdna4latch::kLatchOff;
using rdna4latch::kLatchOn;

constexpr uint32_t latch_value(bool present, uint32_t val) {
    return garnetboot::on_unless_zero(present, val) ? kLatchOn : kLatchOff;
}

constexpr bool latch_is_on(uint32_t latch) {
    return latch == kLatchOn;
}

// ---- Surviving diagnostic action admission ---------------------------------
constexpr uint32_t kActVramStat = 108u;

constexpr bool is_pipe_verb(uint32_t action) {
    return action >= 83u && action <= 87u;
}

constexpr bool is_new_action(uint32_t action) {
    return action == kActVramStat;
}

constexpr bool action_admitted(bool latchOn, uint32_t action) {
    return latchOn && (is_pipe_verb(action) || action == kActVramStat);
}

constexpr bool verb_args_ok(uint32_t action, uint64_t arg) {
    return (action == kActVramStat && arg == 0ull) ||
           (is_pipe_verb(action) && arg <= 2ull);
}

constexpr bool native_exempt(bool latchOn, uint32_t action, uint64_t arg) {
    return action_admitted(latchOn, action) && verb_args_ok(action, arg);
}

// ---- Ops-table shape and required factory mask -----------------------------
struct OpsShape {
    uint32_t abi;
    uint32_t size;
    uint32_t dispFlags;
};

constexpr OpsShape ops_shape(bool dispOn) {
    return OpsShape{ GARNET_METAL_ABI, GARNET_METAL_OPS_V8, dispOn ? GARNET_DISP_F_ON : 0u };
}

// IOAccelDisplayPipe::init calls createResource(NULL, 0x40) unconditionally, and
// IOAccelResource2::map() requires GarnetMemoryMap, so RESOURCE, SYSMEMORY,
// VIDMEMORY, and MEMORYMAP factories must be active before requestProbe(1).
constexpr uint32_t kNeedFacts = GARNET_FACT_RESOURCE | GARNET_FACT_SYSMEMORY |
                                GARNET_FACT_VIDMEMORY | GARNET_FACT_MEMORYMAP;

constexpr bool facts_ok(uint32_t mask) {
    return (mask & kNeedFacts) == kNeedFacts;
}

constexpr uint32_t fact_mask(bool latchOn, uint32_t baseMask, uint32_t runtimeBits) {
    return latchOn ? (baseMask | (runtimeBits & kNeedFacts)) : baseMask;
}

// ---- IOAcceleratorFamily2 object layout constants --------------------------
// IOAccelDisplayPipe (size 0x318)
constexpr uint32_t kPipeSize   = 0x318u;
constexpr uint32_t kPipeAccel  = 0x88u;
constexpr uint32_t kPipeDm     = 0x90u;
constexpr uint32_t kPipeFb     = 0x98u;
constexpr uint32_t kPipeFbRes  = 0xe0u;
constexpr uint32_t kPipeActive = 0x298u;

// IOGraphicsAccelerator2 (size 0xdd8)
constexpr uint32_t kAccelSize     = 0xdd8u;
constexpr uint32_t kAccelProvider = 0x368u;
constexpr uint32_t kAccelDm       = 0x378u;
constexpr uint32_t kAccelEm       = 0x380u;
constexpr uint32_t kAccelCfgBase  = 0xc88u;
constexpr uint32_t kAccelPipeGate = kAccelCfgBase + garnetmetal::kOffPipeUC; // 0xccf
constexpr uint32_t kAccelCfgF0    = kAccelCfgBase + garnetmetal::kOffF0;     // 0xc90
constexpr uint32_t kAccelCfgF4    = kAccelCfgBase + garnetmetal::kOffF4;     // 0xcb0
static_assert(kAccelPipeGate == 0xccfu && kAccelCfgF4 == 0xcb0u,
              "IOAccelConfig base offsets must align with accel+0xccf and accel+0xcb0");

// IOAccelDisplayMachine
constexpr uint32_t kDmPipes = 0x88u;
constexpr uint32_t kDmCount = 0x108u;

// IOAccelEventMachineFast2 (size 0xd30)
constexpr uint32_t kEmSize  = 0xd30u;
constexpr uint32_t kEmCount = 0x30u;
constexpr uint32_t kEmDone  = 0xf8u;
constexpr uint32_t kEmSub   = 0xfcu;

// IOAccelDisplayPipeTransaction2 (size 0x1b8)
constexpr uint32_t kTxnSize     = 0x1b8u;
constexpr uint32_t kTxnPlanes   = 0x38u;
constexpr uint32_t kTxnDirty    = 0x48u;
constexpr uint32_t kTxnStatus   = 0x58u;
constexpr uint32_t kTxnVblTime  = 0x178u;
constexpr uint32_t kTxnVblNext  = 0x188u;
constexpr uint32_t kPlaneSurf   = 0x20u;
constexpr uint32_t kPlaneRes    = 0x30u;
constexpr uint64_t kDirtyPlane0 = 1ull;
constexpr const char kTxnClass[] = "IOAccelDisplayPipeTransaction2";

// IOSurface fields read on display transactions
constexpr uint32_t kSurfW      = 0x58u;
constexpr uint32_t kSurfH      = 0x60u;
constexpr uint32_t kSurfBpr    = 0x68u;
constexpr uint32_t kSurfBpe    = 0x70u;
constexpr uint32_t kSurfElemW  = 0x72u;
constexpr uint32_t kSurfBase   = 0x78u;
constexpr uint32_t kSurfFmt    = 0x80u;
constexpr uint32_t kSurfUnk88  = 0x88u;
constexpr uint32_t kSurfPlanes = 0x98u;
constexpr uint32_t kSurfFlags  = 0x3dau;

// IOAccelResource2, device cache, and IOAccelSysMemory
constexpr uint32_t kResShortcutFlag = 0xeu;
constexpr uint32_t kResPrepared     = 0x70u;
constexpr uint32_t kResSysMem       = 0x80u;
constexpr uint32_t kResW            = 0xb0u;
constexpr uint32_t kResH            = 0xb2u;
constexpr uint32_t kResBpr          = 0xc0u;
constexpr uint32_t kResDc           = 0xe0u;
constexpr uint8_t  kResShortcutBit  = 0x10u;
constexpr uint32_t kDcSurf          = 0x10u;
constexpr uint32_t kSmFlags         = 0xcu;
constexpr uint32_t kSmLen           = 0x40u;
constexpr uint32_t kSmMd            = 0xd0u;
constexpr uint8_t  kSmBit4          = 0x04u;

// ---- Kernel pointer and object-bounds helpers ------------------------------
constexpr uint64_t kKernelHalf = 0xffffff7000000000ull;
constexpr bool kptr_ok(uint64_t p) { return p >= kKernelHalf; }

constexpr bool in_object(uint64_t off, uint64_t width, uint64_t size) {
    return width != 0ull && off <= size && width <= size - off;
}
static_assert(in_object(kDmCount, 4u, 0x178u) && !in_object(0x178u, 1u, 0x178u),
              "in_object edge cases");
static_assert(in_object(kTxnVblTime, 8u, kTxnSize) &&
              in_object(kTxnVblNext, 8u, kTxnSize) &&
              kTxnVblNext == kTxnVblTime + 0x10u,
              "vblank timestamp words lie inside IOAccelDisplayPipeTransaction2");
static_assert(kAccelPipeGate < kAccelSize && kAccelCfgF4 + 4u <= kAccelSize,
              "accelerator config control offsets lie inside IOGraphicsAccelerator2");

// ---- Accelerator positive controls -----------------------------------------
constexpr bool accel_layout_ok(uint32_t atCfgF0, uint32_t atCfgF4Low, uint8_t pipeGate) {
    return atCfgF0 == 0x480000u && atCfgF4Low == 8u && pipeGate <= 1u;
}
static_assert(garnetmetal::kCfgStores[1].off == garnetmetal::kOffF0 &&
              garnetmetal::kCfgStores[1].value == 0x480000ull,
              "accel_layout_ok +0x08 constant matches populate_config");
static_assert(garnetmetal::kCfgStores[6].off == garnetmetal::kOffF4 &&
              (garnetmetal::kCfgStores[6].value & 0xffffffffull) == 8ull,
              "accel_layout_ok +0x28 constant matches populate_config");

// ---- Pipe table and display-pipe adoption & arming decisions ---------------
constexpr uint32_t kMaxPipes = 8u;

inline int pipe_table_find(const uint64_t *t, uint32_t n, uint64_t p) {
    for (uint32_t i = 0u; i < n && i < kMaxPipes; ++i) {
        if (t[i] == p && p != 0ull) return static_cast<int>(i);
    }
    return -1;
}

struct PipeFbEntry {
    uint64_t pipe      { 0ull };
    uint64_t fb        { 0ull };
    uint32_t dispIndex { 0u }; // 0 = primary boot/console FB, 1..4 = secondary GarnetDisplayNub FB
    uint32_t otg       { 0u };
};

struct PipeFbMap {
    PipeFbEntry e[kMaxPipes] {};
    uint32_t    count { 0u };
};

inline int pipe_map_find(const PipeFbMap &m, uint64_t pipe) {
    if (pipe == 0ull) return -1;
    const uint32_t n = m.count > kMaxPipes ? kMaxPipes : m.count;
    for (uint32_t i = 0u; i < n; ++i) {
        if (m.e[i].pipe == pipe) return static_cast<int>(i);
    }
    return -1;
}

inline bool pipe_map_has_fb(const PipeFbMap &m, uint64_t fb) {
    if (fb == 0ull) return false;
    const uint32_t n = m.count > kMaxPipes ? kMaxPipes : m.count;
    for (uint32_t i = 0u; i < n; ++i) {
        if (m.e[i].fb == fb) return true;
    }
    return false;
}

inline bool pipe_map_insert(PipeFbMap &m, uint64_t pipe, uint64_t fb,
                            uint32_t dispIndex, uint32_t otg) {
    if (pipe == 0ull || fb == 0ull || m.count >= kMaxPipes) return false;
    if (pipe_map_find(m, pipe) >= 0 || pipe_map_has_fb(m, fb)) return false;
    m.e[m.count] = PipeFbEntry { pipe, fb, dispIndex, otg };
    ++m.count;
    return true;
}

constexpr uint32_t kInvalidDispIndex = 0xFFFFFFFFu;

inline uint32_t pipe_map_disp_index(const PipeFbMap &m, uint64_t pipe) {
    const int idx = pipe_map_find(m, pipe);
    return idx >= 0 ? m.e[idx].dispIndex : kInvalidDispIndex;
}

// Lockless double-buffered PipeFbMap with per-slot sequence validation so
// concurrent DisplayPipe transactions never observe an empty or torn map during
// rdna4disp_refresh_pipes(), and unmapped/cleared maps always fail closed to
// kInvalidDispIndex (never aliasing Display 0).
struct AtomicPipeFbMap {
    PipeFbMap         slots[2] {};
    volatile uint32_t slotSeq[2] {};
    volatile uint32_t activeIdx { 0u };

    void commit(const PipeFbMap &m) {
        const uint32_t cur = __atomic_load_n(&activeIdx, __ATOMIC_RELAXED) & 1u;
        const uint32_t next = cur ^ 1u;
        uint32_t s = __atomic_load_n(&slotSeq[next], __ATOMIC_RELAXED);
        __atomic_store_n(&slotSeq[next], s + 1u, __ATOMIC_RELEASE); // odd = writing
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        PipeFbMap clamped {};
        const uint32_t n = m.count > kMaxPipes ? kMaxPipes : m.count;
        clamped.count = n;
        for (uint32_t i = 0u; i < n; ++i) {
            clamped.e[i] = m.e[i];
        }
        slots[next] = clamped;
        __atomic_store_n(&slotSeq[next], s + 2u, __ATOMIC_RELEASE); // even = stable
        __atomic_store_n(&activeIdx, next, __ATOMIC_RELEASE);
    }

    void clear() {
        commit(PipeFbMap {});
    }

    uint32_t lookup(uint64_t pipe) const {
        if (pipe == 0ull) return kInvalidDispIndex;
        for (uint32_t attempt = 0u; attempt < 4u; ++attempt) {
            const uint32_t idx = __atomic_load_n(&activeIdx, __ATOMIC_ACQUIRE) & 1u;
            const uint32_t s0 = __atomic_load_n(&slotSeq[idx], __ATOMIC_ACQUIRE);
            if ((s0 & 1u) != 0u) continue;
            const uint32_t dispIdx = pipe_map_disp_index(slots[idx], pipe);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            const uint32_t s1 = __atomic_load_n(&slotSeq[idx], __ATOMIC_ACQUIRE);
            if (s0 == s1) return dispIdx;
        }
        return kInvalidDispIndex;
    }
};

struct PipeProbe {
    bool     accelOk       { false };
    bool     dmReadable    { false };
    uint32_t count         { 0u };
    bool     havePipe      { false };
    bool     nullPipe      { false };
    bool     classOurs     { false };
    bool     traced        { false };
    bool     backAccel     { false };
    bool     backDm        { false };
    bool     backFb        { false };
    bool     fbOurs        { false };
    uint32_t maxPipes      { 1u };
    uint32_t verifiedCount { 0u };
    bool     dupFb         { false };
};

constexpr bool pipe_count_ok(const PipeProbe &p) {
    return p.count >= 1u &&
           p.count <= (p.maxPipes >= 1u ? p.maxPipes : 1u) &&
           p.count <= kMaxPipes &&
           !p.dupFb &&
           (p.count == 1u || p.verifiedCount == p.count);
}

constexpr bool pipe_ok(const PipeProbe &p) {
    return p.accelOk && p.dmReadable && pipe_count_ok(p) && p.havePipe && !p.nullPipe &&
           p.classOurs && p.traced && p.backAccel && p.backDm && p.backFb && p.fbOurs;
}

constexpr uint32_t pipe_verdict(const PipeProbe &p) {
    return !p.accelOk                          ? kNoAccel
         : !p.dmReadable                       ? kNoDisplayMachine
         : p.count == 0u                       ? kNoPipe
         : p.nullPipe                          ? kNullPipe
         : !p.havePipe                         ? kNoPipe
         : (!p.classOurs || !p.traced)         ? kPipeNotOurs
         : (!pipe_count_ok(p) || !p.backAccel ||
            !p.backDm || !p.backFb || !p.fbOurs) ? kPipeMismatch
         : kOk;
}

constexpr uint32_t adopt_precheck(const PipeProbe &before) {
    return !before.accelOk    ? kNoAccel
         : !before.dmReadable ? kNoDisplayMachine
         : before.count == 0u ? kOk
         : before.nullPipe    ? kNullPipe
         : pipe_ok(before)    ? kAlready
         : kHasPipes;
}

constexpr uint32_t kAdoptMismatchRetrySliceMs = 20u;
constexpr uint32_t kAdoptMismatchRetryMaxMs   = 1000u;
constexpr uint32_t kAdoptMismatchMaxRetries   = kAdoptMismatchRetryMaxMs / kAdoptMismatchRetrySliceMs;

constexpr bool adopt_status_retryable(uint32_t status) {
    return status == kPipeMismatch;
}

struct ArmIn {
    bool latchOn;
    bool factsOk;
    bool pipeOk;
    bool accelLayoutOk;
};

constexpr uint32_t arm_decide(uint64_t arg, const ArmIn &a) {
    return arg > 1ull        ? kBadArg
         : arg == 0ull       ? kOk
         : !a.latchOn        ? kOff
         : !a.factsOk        ? kFactsOff
         : !a.pipeOk         ? kNoPipe
         : !a.accelLayoutOk  ? kAccelLayout
         : kOk;
}

// ---- Crash-loop guard, auto-disarm causes, reload & mode-change windows ----
constexpr uint32_t kGuardCalls    = 3u;
constexpr uint64_t kGuardWindowNs = 120ull * 1000000000ull;

constexpr bool guard_trip(uint32_t idx, uint64_t nowNs, uint64_t oldestNs) {
    return idx + 1u >= kGuardCalls && nowNs >= oldestNs && (nowNs - oldestNs) <= kGuardWindowNs;
}

enum AutoCause : uint32_t {
    kAdNone    = 0u,
    kAdGuard   = 1u,
    kAdWsClose = 2u,
    kAdHung    = 3u,
    kAdCount   = 4u,
};

constexpr const char *auto_cause_name(uint32_t c) {
    return c == kAdGuard   ? "WindowServer restart loop (slot 267 x3 within 120 s)"
         : c == kAdWsClose ? "WindowServer GPU client closed while armed"
         : c == kAdHung    ? "GPU declared HUNG while armed"
         : "none";
}

constexpr uint64_t kReloadWindowNs = 15ull * 1000000000ull;
constexpr uint64_t kReloadSettleNs = 12ull * 1000000000ull;

constexpr bool reload_live(uint32_t open, uint64_t openNs, uint64_t nowNs) {
    return open != 0u && nowNs >= openNs && (nowNs - openNs) < kReloadWindowNs;
}

constexpr bool reload_honoured(bool live, bool hung) {
    return live && !hung;
}

constexpr bool reload_settled(bool closeSeen, bool seen267, uint64_t lastTolNs, uint64_t nowNs) {
    return closeSeen && seen267 && (nowNs < lastTolNs || (nowNs - lastTolNs) >= kReloadSettleNs);
}

enum ReloadEv : uint32_t {
    kRwOpened    = 0u,
    kRwTolerated = 1u,
    kRwClosed267 = 2u,
    kRwExpired   = 3u,
    kRwCount     = 4u,
};

constexpr uint32_t reload_state(bool live, bool closeSeen) {
    return live ? (closeSeen ? 2u : 1u) : 0u;
}

constexpr uint64_t kModeChangeWindowNs = 5ull * 1000000000ull;

constexpr bool mode_change_live(uint32_t pending, uint64_t armedNs, uint64_t nowNs) {
    return pending != 0u && nowNs >= armedNs && (nowNs - armedNs) < kModeChangeWindowNs;
}

constexpr bool mode_change_honoured(bool live, bool hung) {
    return live && !hung;
}

// ---- PCI admission, status flags, and WindowServer close-disarm policy -----
constexpr bool pci_admit(bool latchOn, uint32_t factoryMask) {
    return latchOn && facts_ok(factoryMask);
}

constexpr uint32_t kFlagOn           = 1u;
constexpr uint32_t kFlagAdopted      = 2u;
constexpr uint32_t kFlagArmed        = 4u;
constexpr uint32_t kFlagCaps         = 8u;
constexpr uint32_t kFlagShortcut     = 16u;
constexpr uint32_t kFlagBar0Wc       = 32u;
constexpr uint32_t kFlagAutoDisarmed = 64u;
constexpr uint32_t kFlagVramFlip     = 128u;
constexpr uint32_t kFlagCauseShift   = 8u;

constexpr uint32_t disp_flags(bool on, bool adopted, bool armed, bool caps,
                              bool shortcut, bool bar0Wc, uint32_t autoCause = 0u,
                              bool vramFlip = false) {
    return (on ? kFlagOn : 0u) |
           (adopted ? kFlagAdopted : 0u) |
           (armed ? kFlagArmed : 0u) |
           (caps ? kFlagCaps : 0u) |
           (shortcut ? kFlagShortcut : 0u) |
           (bar0Wc ? kFlagBar0Wc : 0u) |
           (vramFlip ? kFlagVramFlip : 0u) |
           (autoCause != 0u && autoCause < kAdCount
                ? (kFlagAutoDisarmed | (autoCause << kFlagCauseShift))
                : 0u);
}

constexpr bool ws_close_disarms(bool latchOn, bool closingIsWsSession) {
    return latchOn && closingIsWsSession;
}

constexpr uint32_t kWsRearmBudget = 2u;

// Bounded per-boot WindowServer respawn re-arm policy: allow up to kWsRearmBudget
// respawns while the GPU is healthy; once exhausted or hung, permanently auto-disarm.
constexpr bool ws_close_can_rearm(uint32_t rearmCount, bool hung) {
    return !hung && rearmCount < kWsRearmBudget;
}

// ---- Display pipe submit / validate / BAR0 recovery copy bounds ------------
constexpr uint32_t kIoReturnOk     = 0u;
constexpr uint32_t kIoReturnBadArg = 0xe00002c2u;
constexpr uint32_t kIoReturnAbort  = 0xe00002ebu;
constexpr uint32_t kMaxTxnDimPx    = 16384u;
constexpr uint64_t kMaxTxnRowBytes = 131072ull; // 16384 * 8 bytes/pixel ('RGhA')

struct TxnValidateIn {
    bool     txnPtrOk    { false };
    bool     classOk     { false };
    bool     hung        { false };
    bool     fieldsKnown { false };
    uint64_t dirtyMask   { 0ull };
    bool     hasPlane0   { false };
    bool     resPtrValid { true };
    bool     surfPtrValid{ true };
    bool     surfPresent { false };
    bool     surfKnown   { false };
    uint32_t surfW       { 0u };
    uint32_t surfH       { 0u };
    uint64_t surfBpr     { 0ull };
    uint32_t surfBpe     { 0u };
};

// Pure validation contract for GarnetDisplayPipe::validateTransaction (slot 276).
// Rejects null/non-canonical/wrong-class transactions, hung GPUs, non-canonical
// plane0 resource/IOSurface pointers, and zero/oversized/overflowing surface geometry.
constexpr uint32_t validate_txn_verdict(const TxnValidateIn &in) {
    if (!in.txnPtrOk || !in.classOk || !in.fieldsKnown) return kIoReturnBadArg;
    if (in.hung) return kIoReturnAbort;
    if (in.hasPlane0) {
        if (!in.resPtrValid || !in.surfPtrValid) return kIoReturnBadArg;
        if (in.surfPresent) {
            if (!in.surfKnown) return kIoReturnBadArg;
            if (in.surfW == 0u || in.surfH == 0u ||
                in.surfW > kMaxTxnDimPx || in.surfH > kMaxTxnDimPx) {
                return kIoReturnBadArg;
            }
            const uint64_t minBpe = (in.surfBpe != 0u) ? static_cast<uint64_t>(in.surfBpe) : 4ull;
            if (minBpe > 16ull) return kIoReturnBadArg;
            const uint64_t minBpr = static_cast<uint64_t>(in.surfW) * minBpe;
            if (in.surfBpr < minBpr || in.surfBpr > kMaxTxnRowBytes) {
                return kIoReturnBadArg;
            }
            // Reject byte-size overflow (bpr * h > UINT32_MAX).
            if (in.surfBpr > (0xFFFFFFFFull / static_cast<uint64_t>(in.surfH))) {
                return kIoReturnBadArg;
            }
        }
    }
    return kIoReturnOk;
}

constexpr uint32_t submit_result(bool statusKnown, uint32_t txnStatus) {
    return (statusKnown && txnStatus != 0u) ? txnStatus : kWillPerform;
}

constexpr uint32_t kFmtBGRA = 0x42475241u; // 'BGRA' (kCVPixelFormatType_32BGRA)
constexpr uint32_t kFmtL10R = 0x6C313072u; // 'l10r' (kCVPixelFormatType_ARGB2101010LEPacked)
constexpr uint32_t kFmtW30R = 0x77333072u; // 'w30r' (kCVPixelFormatType_30RGBLEPackedWideGamut / BGR10_XR)
constexpr uint32_t kFmtRGhA = 0x52476841u; // 'RGhA' (kCVPixelFormatType_64RGBAHalf)
constexpr uint32_t kPlaneFmtARGB8888    = 8u;
constexpr uint32_t kPlaneFmtARGB2101010 = 10u;

enum CopyOp : uint32_t {
    kCopyReject     = 0u,
    kCopyRaw        = 1u,
    kCopyBgraToL10r = 2u,
    kCopyL10rToBgra = 3u,
    kCopyRghaToBgra   = 4u,
    kCopyRghaToL10r   = 5u,
    kCopyRghaToL10rPq = 6u,
    kCopyW30rToBgra   = 7u,
    kCopyW30rToL10r   = 8u,
};

constexpr CopyOp copy_op_for_formats(uint32_t srcFmt, uint32_t planeFmt, bool hdr10Active = false) {
    if (planeFmt == kPlaneFmtARGB8888) {
        if (srcFmt == kFmtBGRA) return kCopyRaw;
        if (srcFmt == kFmtL10R) return kCopyL10rToBgra;
        if (srcFmt == kFmtW30R) return kCopyW30rToBgra;
        if (srcFmt == kFmtRGhA) return kCopyRghaToBgra;
        return kCopyReject;
    }
    if (planeFmt == kPlaneFmtARGB2101010) {
        (void)hdr10Active;
        if (srcFmt == kFmtL10R) return kCopyRaw;
        if (srcFmt == kFmtBGRA) return kCopyBgraToL10r;
        if (srcFmt == kFmtW30R) return kCopyW30rToL10r;
        // CoreDisplay emits wire-format ST.2084 PQ [0..1] in 'RGhA' under AGDC FLAT_ONLY.
        if (srcFmt == kFmtRGhA) return kCopyRghaToL10r;
        return kCopyReject;
    }
    return kCopyReject;
}

constexpr uint32_t src_bpe_for_format(uint32_t srcFmt) {
    if (srcFmt == kFmtBGRA || srcFmt == kFmtL10R || srcFmt == kFmtW30R) return 4u;
    if (srcFmt == kFmtRGhA) return 8u;
    return 0u;
}

constexpr bool source_admitted(uint64_t baseOffset, uint32_t planeCount,
                               uint32_t pixelFormat, uint32_t bytesPerElement,
                               uint32_t planeFmt = kPlaneFmtARGB8888) {
    const uint32_t wantBpe = src_bpe_for_format(pixelFormat);
    return baseOffset == 0ull && planeCount <= 1u && wantBpe != 0u &&
           bytesPerElement == wantBpe &&
           copy_op_for_formats(pixelFormat, planeFmt) != kCopyReject;
}

// Pure integer (zero-FP/SIMD) IEEE-754 binary16 -> unsigned 16-bit normalized [0..65535].
// Clamps negative values and NaN to 0, >= 1.0 and +Inf to 65535.
constexpr uint32_t fp16_to_unorm16(uint16_t h) {
    if ((h & 0x8000u) != 0u) return 0u;
    const uint32_t exp  = (static_cast<uint32_t>(h) >> 10) & 0x1Fu;
    const uint32_t mant = static_cast<uint32_t>(h) & 0x3FFu;
    if (exp == 31u) return (mant == 0u) ? 65535u : 0u; // +Inf -> 1.0, NaN -> 0
    if (exp >= 15u) return 65535u;                     // >= 1.0 -> clamp 1.0
    if (exp == 0u)  return 0u;                         // subnormal < 2^-14 -> 0
    const uint32_t shift = 15u - exp;                  // 1..14
    const uint32_t v = ((1024u | mant) << 6) >> shift; // 16-bit fixed-point in [0..65504]
    return (v > 65535u) ? 65535u : v;
}

// Pure integer 64-bit RGBA16F ('RGhA' LE: R16, G16, B16, A16) -> 8-bit ARGB8888 ('BGRA' LE).
constexpr uint32_t rgha_to_bgra8(uint16_t r16, uint16_t g16, uint16_t b16, uint16_t a16) {
    const uint32_t r8 = (fp16_to_unorm16(r16) * 255u + 32768u) >> 16;
    const uint32_t g8 = (fp16_to_unorm16(g16) * 255u + 32768u) >> 16;
    const uint32_t b8 = (fp16_to_unorm16(b16) * 255u + 32768u) >> 16;
    const uint32_t a8 = (fp16_to_unorm16(a16) * 255u + 32768u) >> 16;
    return (a8 << 24) | (r8 << 16) | (g8 << 8) | b8;
}

// Pure integer 64-bit RGBA16F ('RGhA' LE: R16, G16, B16, A16) -> 10-bit ARGB2101010 ('l10r' LE).
constexpr uint32_t rgha_to_l10r(uint16_t r16, uint16_t g16, uint16_t b16, uint16_t a16) {
    const uint32_t r10 = (fp16_to_unorm16(r16) * 1023u + 32768u) >> 16;
    const uint32_t g10 = (fp16_to_unorm16(g16) * 1023u + 32768u) >> 16;
    const uint32_t b10 = (fp16_to_unorm16(b16) * 1023u + 32768u) >> 16;
    const uint32_t a2  = (fp16_to_unorm16(a16) * 3u + 32768u) >> 16;
    return (a2 << 30) | (r10 << 20) | (g10 << 10) | b10;
}

// Pure integer linear extended FP16 (1.0 == refWhiteNits SDR white, default 203) ->
// 10-bit SMPTE ST.2084 PQ OETF [0..1023]. At 203 nits, indexed by (h >> 6) over [0x0000..0x5240]
// (clamping >= 10,000 nits / +Inf to 1023 and negatives/NaN to 0); non-203 nits scales in log2 space.
inline uint32_t fp16_linear_to_pq10(uint16_t h, uint32_t refWhiteNits = DCN41_HDR_REFWHITE_DEFAULT_NITS) {
    if ((h & 0x8000u) != 0u) return 0u;
    if ((h & 0x7FFFu) > 0x7C00u) return 0u;  // NaN -> 0
    if (h == 0x7C00u) return 1023u;          // +Inf -> 1023
    if (h == 0x0000u) return 0u;             // +0.0 -> 0
    const uint32_t effRw = dcn41_hdr_refwhite_clamp(refWhiteNits);
    if (effRw != DCN41_HDR_REFWHITE_DEFAULT_NITS) {
        const uint32_t exp  = (static_cast<uint32_t>(h) >> 10) & 0x1Fu;
        const uint32_t mant = static_cast<uint32_t>(h) & 0x3FFu;
        int32_t e = 0;
        uint32_t m10 = 0u;
        if (exp == 0u) {
            const uint32_t msb = dcn41_gamma_msb64(static_cast<uint64_t>(mant));
            e = static_cast<int32_t>(msb) - 24;
            m10 = (mant << (10u - msb)) & 0x3FFu;
        } else {
            e = static_cast<int32_t>(exp) - 15;
            m10 = mant;
        }
        const int32_t log2H = (e << 16) + dcn41_hdr_log2_mant10_q16(m10);
        const int32_t log2Y = log2H + dcn41_hdr_log2_u32_q16(effRw) - DCN41_HDR_LOG2_10000_Q16;
        const uint32_t pq16 = static_cast<uint32_t>(dcn41_hdr_log2_q16_to_pq16(log2Y));
        const uint32_t pq10 = (pq16 * 1023u + 32768u) >> 16;
        return (pq10 > 1023u) ? 1023u : pq10;
    }
    if (h >= 0x5229u) return 1023u;          // >= 49.28125 (>= 10,000 nits) -> 1023
    static constexpr uint16_t kFp16ToPq16[330] = {
            0u,   358u,   527u,   657u,   767u,   864u,   951u,  1030u,  1104u,  1173u,
         1238u,  1299u,  1357u,  1413u,  1466u,  1517u,  1566u,  1614u,  1660u,  1704u,
         1748u,  1790u,  1830u,  1870u,  1909u,  1947u,  1984u,  2020u,  2055u,  2089u,
         2123u,  2156u,  2189u,  2252u,  2313u,  2372u,  2430u,  2485u,  2539u,  2592u,
         2643u,  2692u,  2741u,  2788u,  2835u,  2880u,  2924u,  2967u,  3010u,  3093u,
         3172u,  3249u,  3323u,  3395u,  3465u,  3533u,  3598u,  3663u,  3725u,  3786u,
         3845u,  3903u,  3960u,  4016u,  4070u,  4175u,  4277u,  4375u,  4469u,  4560u,
         4648u,  4734u,  4817u,  4898u,  4977u,  5053u,  5128u,  5201u,  5272u,  5342u,
         5410u,  5541u,  5668u,  5789u,  5907u,  6020u,  6129u,  6235u,  6338u,  6438u,
         6535u,  6629u,  6721u,  6811u,  6898u,  6983u,  7067u,  7228u,  7382u,  7530u,
         7673u,  7810u,  7943u,  8072u,  8196u,  8317u,  8434u,  8547u,  8658u,  8766u,
         8871u,  8973u,  9073u,  9266u,  9450u,  9627u,  9797u,  9961u, 10119u, 10271u,
        10418u, 10561u, 10699u, 10833u, 10964u, 11091u, 11214u, 11335u, 11452u, 11678u,
        11895u, 12101u, 12300u, 12490u, 12674u, 12851u, 13022u, 13188u, 13348u, 13503u,
        13654u, 13801u, 13943u, 14082u, 14217u, 14477u, 14725u, 14962u, 15189u, 15407u,
        15617u, 15819u, 16014u, 16202u, 16384u, 16560u, 16731u, 16897u, 17058u, 17215u,
        17368u, 17661u, 17941u, 18207u, 18462u, 18707u, 18942u, 19168u, 19385u, 19595u,
        19798u, 19995u, 20185u, 20369u, 20548u, 20722u, 20892u, 21217u, 21526u, 21820u,
        22102u, 22371u, 22629u, 22878u, 23117u, 23347u, 23569u, 23784u, 23992u, 24194u,
        24389u, 24579u, 24764u, 25118u, 25454u, 25773u, 26078u, 26370u, 26649u, 26918u,
        27176u, 27424u, 27664u, 27895u, 28119u, 28335u, 28545u, 28749u, 28947u, 29326u,
        29685u, 30027u, 30352u, 30663u, 30960u, 31246u, 31520u, 31783u, 32038u, 32283u,
        32520u, 32749u, 32971u, 33186u, 33395u, 33795u, 34173u, 34533u, 34875u, 35201u,
        35513u, 35812u, 36099u, 36375u, 36640u, 36896u, 37144u, 37383u, 37614u, 37838u,
        38055u, 38471u, 38864u, 39237u, 39592u, 39930u, 40252u, 40561u, 40857u, 41142u,
        41416u, 41680u, 41934u, 42180u, 42418u, 42648u, 42871u, 43298u, 43701u, 44083u,
        44445u, 44791u, 45120u, 45435u, 45737u, 46027u, 46306u, 46574u, 46833u, 47083u,
        47325u, 47558u, 47785u, 48217u, 48625u, 49011u, 49377u, 49726u, 50058u, 50376u,
        50681u, 50972u, 51253u, 51523u, 51783u, 52034u, 52276u, 52511u, 52738u, 53171u,
        53579u, 53965u, 54332u, 54680u, 55012u, 55328u, 55632u, 55922u, 56201u, 56470u,
        56728u, 56978u, 57219u, 57451u, 57676u, 58106u, 58511u, 58893u, 59255u, 59599u,
        59927u, 60240u, 60539u, 60826u, 61101u, 61365u, 61620u, 61865u, 62102u, 62331u,
        62552u, 62974u, 63371u, 63746u, 64101u, 64438u, 64759u, 65065u, 65357u, 65535u
    };
    const uint32_t idx  = static_cast<uint32_t>(h) >> 6;
    const uint32_t frac = static_cast<uint32_t>(h) & 63u;
    const uint32_t lo   = kFp16ToPq16[idx];
    const uint32_t hi   = kFp16ToPq16[idx + 1u];
    const uint32_t pq16 = lo + (((hi - lo) * frac + 32u) >> 6);
    const uint32_t pq10 = (pq16 * 1023u + 32768u) >> 16;
    return (pq10 > 1023u) ? 1023u : pq10;
}

// Linear RGBA16F ('RGhA') -> 10-bit ST.2084 PQ ARGB2101010 ('l10r') for HDR10 CPU fallback.
inline uint32_t rgha_to_l10r_pq(uint16_t r16, uint16_t g16, uint16_t b16, uint16_t a16,
                                uint32_t refWhiteNits = DCN41_HDR_REFWHITE_DEFAULT_NITS) {
    const uint32_t r10 = fp16_linear_to_pq10(r16, refWhiteNits);
    const uint32_t g10 = fp16_linear_to_pq10(g16, refWhiteNits);
    const uint32_t b10 = fp16_linear_to_pq10(b16, refWhiteNits);
    const uint32_t a2  = (fp16_to_unorm16(a16) * 3u + 32768u) >> 16;
    return (a2 << 30) | (r10 << 20) | (g10 << 10) | b10;
}

// Convert 8 Bpp 'RGhA' pixels in buf[0..pixelCount*8) in-place into 4 Bpp buf[0..pixelCount*4).
// Safe in-place because destination index i*4 <= source index i*8 for all i >= 0.
inline void convert_rgha_chunk_inplace(uint8_t *buf, uint64_t pixelCount, CopyOp op,
                                       uint32_t refWhiteNits = DCN41_HDR_REFWHITE_DEFAULT_NITS) {
    if (op != kCopyRghaToBgra && op != kCopyRghaToL10r && op != kCopyRghaToL10rPq) return;
    for (uint64_t i = 0ull; i < pixelCount; ++i) {
        const uint8_t *s = buf + i * 8ull;
        const uint16_t r16 = static_cast<uint16_t>(static_cast<uint32_t>(s[0]) | (static_cast<uint32_t>(s[1]) << 8));
        const uint16_t g16 = static_cast<uint16_t>(static_cast<uint32_t>(s[2]) | (static_cast<uint32_t>(s[3]) << 8));
        const uint16_t b16 = static_cast<uint16_t>(static_cast<uint32_t>(s[4]) | (static_cast<uint32_t>(s[5]) << 8));
        const uint16_t a16 = static_cast<uint16_t>(static_cast<uint32_t>(s[6]) | (static_cast<uint32_t>(s[7]) << 8));
        const uint32_t dst = (op == kCopyRghaToL10rPq) ? rgha_to_l10r_pq(r16, g16, b16, a16, refWhiteNits)
                           : (op == kCopyRghaToL10r)   ? rgha_to_l10r(r16, g16, b16, a16)
                                                       : rgha_to_bgra8(r16, g16, b16, a16);
        uint8_t *d = buf + i * 4ull;
        d[0] = static_cast<uint8_t>(dst & 0xFFu);
        d[1] = static_cast<uint8_t>((dst >> 8) & 0xFFu);
        d[2] = static_cast<uint8_t>((dst >> 16) & 0xFFu);
        d[3] = static_cast<uint8_t>((dst >> 24) & 0xFFu);
    }
}

// Pure integer 8-bit ARGB8888 ('BGRA' LE: A[31:24] R[23:16] G[15:8] B[7:0]) ->
// 10-bit ARGB2101010 ('l10r' LE: A[31:30] R[29:20] G[19:10] B[9:0]).
constexpr uint32_t bgra8_to_l10r(uint32_t px) {
    const uint32_t a2  = (px >> 30) & 0x3u;
    const uint32_t r8  = (px >> 16) & 0xFFu;
    const uint32_t g8  = (px >> 8)  & 0xFFu;
    const uint32_t b8  =  px        & 0xFFu;
    const uint32_t r10 = (r8 << 2) | (r8 >> 6);
    const uint32_t g10 = (g8 << 2) | (g8 >> 6);
    const uint32_t b10 = (b8 << 2) | (b8 >> 6);
    return (a2 << 30) | (r10 << 20) | (g10 << 10) | b10;
}

// Pure integer 10-bit ARGB2101010 ('l10r' LE) -> 8-bit ARGB8888 ('BGRA' LE).
constexpr uint32_t l10r_to_bgra8(uint32_t px) {
    const uint32_t a2 = (px >> 30) & 0x3u;
    const uint32_t a8 = a2 * 0x55u;
    const uint32_t r8 = (px >> 22) & 0xFFu;
    const uint32_t g8 = (px >> 12) & 0xFFu;
    const uint32_t b8 = (px >> 2)  & 0xFFu;
    return (a8 << 24) | (r8 << 16) | (g8 << 8) | b8;
}

// Apple XR10 ('w30r' LE: B[9:0] G[19:10] R[29:20], (u - 384) / 510) -> [0..255] / [0..1023].
// Clamps extended values below 0.0 (< 384) to 0 and above 1.0 (> 894) to peak SDR.
constexpr uint32_t xr10_to_unorm8(uint32_t u10) {
    const uint32_t c = u10 & 0x3FFu;
    if (c <= 384u) return 0u;
    if (c >= 894u) return 255u;
    return (c - 384u + 1u) >> 1;
}

constexpr uint32_t xr10_to_unorm10(uint32_t u10) {
    const uint32_t c = u10 & 0x3FFu;
    if (c <= 384u) return 0u;
    if (c >= 894u) return 1023u;
    return ((c - 384u) * 1023u + 255u) / 510u;
}

constexpr uint32_t w30r_to_bgra8(uint32_t px) {
    const uint32_t b8 = xr10_to_unorm8(px);
    const uint32_t g8 = xr10_to_unorm8(px >> 10);
    const uint32_t r8 = xr10_to_unorm8(px >> 20);
    return (0xFFu << 24) | (r8 << 16) | (g8 << 8) | b8;
}

constexpr uint32_t w30r_to_l10r(uint32_t px) {
    const uint32_t b10 = xr10_to_unorm10(px);
    const uint32_t g10 = xr10_to_unorm10(px >> 10);
    const uint32_t r10 = xr10_to_unorm10(px >> 20);
    return (0x3u << 30) | (r10 << 20) | (g10 << 10) | b10;
}

inline void convert_row_inplace(uint8_t *buf, uint64_t pixelCount, CopyOp op) {
    if (op == kCopyBgraToL10r) {
        for (uint64_t i = 0ull; i < pixelCount; ++i) {
            uint8_t *p = buf + i * 4ull;
            const uint32_t src = static_cast<uint32_t>(p[0]) |
                                 (static_cast<uint32_t>(p[1]) << 8) |
                                 (static_cast<uint32_t>(p[2]) << 16) |
                                 (static_cast<uint32_t>(p[3]) << 24);
            const uint32_t dst = bgra8_to_l10r(src);
            p[0] = static_cast<uint8_t>(dst & 0xFFu);
            p[1] = static_cast<uint8_t>((dst >> 8) & 0xFFu);
            p[2] = static_cast<uint8_t>((dst >> 16) & 0xFFu);
            p[3] = static_cast<uint8_t>((dst >> 24) & 0xFFu);
        }
    } else if (op == kCopyL10rToBgra) {
        for (uint64_t i = 0ull; i < pixelCount; ++i) {
            uint8_t *p = buf + i * 4ull;
            const uint32_t src = static_cast<uint32_t>(p[0]) |
                                 (static_cast<uint32_t>(p[1]) << 8) |
                                 (static_cast<uint32_t>(p[2]) << 16) |
                                 (static_cast<uint32_t>(p[3]) << 24);
            const uint32_t dst = l10r_to_bgra8(src);
            p[0] = static_cast<uint8_t>(dst & 0xFFu);
            p[1] = static_cast<uint8_t>((dst >> 8) & 0xFFu);
            p[2] = static_cast<uint8_t>((dst >> 16) & 0xFFu);
            p[3] = static_cast<uint8_t>((dst >> 24) & 0xFFu);
        }
    } else if (op == kCopyW30rToBgra || op == kCopyW30rToL10r) {
        for (uint64_t i = 0ull; i < pixelCount; ++i) {
            uint8_t *p = buf + i * 4ull;
            const uint32_t src = static_cast<uint32_t>(p[0]) |
                                 (static_cast<uint32_t>(p[1]) << 8) |
                                 (static_cast<uint32_t>(p[2]) << 16) |
                                 (static_cast<uint32_t>(p[3]) << 24);
            const uint32_t dst = (op == kCopyW30rToL10r) ? w30r_to_l10r(src) : w30r_to_bgra8(src);
            p[0] = static_cast<uint8_t>(dst & 0xFFu);
            p[1] = static_cast<uint8_t>((dst >> 8) & 0xFFu);
            p[2] = static_cast<uint8_t>((dst >> 16) & 0xFFu);
            p[3] = static_cast<uint8_t>((dst >> 24) & 0xFFu);
        }
    }
}

constexpr uint32_t kScratchBytes = 16384u;

enum BoundsVerdict : uint32_t {
    kBOk     = 0u,
    kBBadArg = 1u,
    kBGeom   = 2u,
    kBStride = 3u,
    kBDest   = 4u,
    kBSrc    = 5u,
};

struct BoundsIn {
    uint64_t width;
    uint64_t height;
    uint64_t srcBytesPerRow;
    uint64_t srcBytes;
    uint64_t consoleWidth;
    uint64_t consoleHeight;
    uint64_t consoleStride;
    uint64_t consoleBytes;
    uint32_t srcBpe = 4u;
};

constexpr uint32_t bounds_check(const BoundsIn &b) {
    if (b.width == 0ull || b.height == 0ull || b.srcBytesPerRow == 0ull || b.srcBytes == 0ull ||
        b.consoleWidth == 0ull || b.consoleHeight == 0ull ||
        b.consoleStride == 0ull || b.consoleBytes == 0ull ||
        (b.srcBpe != 4u && b.srcBpe != 8u)) {
        return kBBadArg;
    }
    if (b.width > 0xffffffffull || b.height > 0xffffffffull ||
        b.srcBytesPerRow > 0xffffffffull || b.consoleStride > 0xffffffffull ||
        b.consoleHeight > 0xffffffffull) {
        return kBBadArg;
    }
    if (b.width != b.consoleWidth || b.height > b.consoleHeight) return kBGeom;
    const uint64_t dstRow = b.width * 4ull;
    const uint64_t srcRow = b.width * static_cast<uint64_t>(b.srcBpe);
    if (b.srcBytesPerRow < srcRow || b.consoleStride < dstRow) return kBStride;
    if (b.width * b.height * 4ull > b.consoleBytes) return kBDest;
    if ((b.height - 1ull) * b.consoleStride + dstRow > b.consoleBytes) return kBDest;
    if ((b.height - 1ull) * b.srcBytesPerRow + srcRow > b.srcBytes) return kBSrc;
    return kBOk;
}

enum PerfReason : uint32_t {
    kPfCopied       = 0u,
    kPfDisarmed     = 1u,
    kPfNoPlane      = 2u,
    kPfBadTxn       = 3u,
    kPfBadArr       = 4u,
    kPfBadSurf      = 5u,
    kPfBadRes       = 6u,
    kPfBadSrc       = 7u,
    kPfFormat       = 8u,
    kPfMismatch     = 9u,
    kPfNoConsole    = 10u,
    kPfGeom         = 11u,
    kPfStride       = 12u,
    kPfDest         = 13u,
    kPfSrcRange     = 14u,
    kPfBusy         = 15u,
    kPfNoScratch    = 16u,
    kPfSrcRead      = 17u,
    kPfDstWrite     = 18u,
    kPfNotPrepared  = 19u,
    kPfTransition   = 20u,
    kPfVramFlipped  = 21u,
    kPfVramHeldBusy = 22u,
    kPfCount        = 23u,
};

constexpr const char *perf_name(uint32_t r) {
    return r == kPfCopied      ? "copied"
         : r == kPfDisarmed    ? "disarmed"
         : r == kPfNoPlane     ? "no plane 0"
         : r == kPfBadTxn      ? "bad txn pointer"
         : r == kPfBadArr      ? "bad plane array pointer"
         : r == kPfBadSurf     ? "bad IOSurface/resource pointer"
         : r == kPfBadRes      ? "unreadable resource fields"
         : r == kPfBadSrc      ? "unreadable SysMemory descriptor"
         : r == kPfFormat      ? "unsupported surface format/layout"
         : r == kPfMismatch    ? "IOSurface/resource geometry mismatch"
         : r == kPfNoConsole   ? "console region unavailable"
         : r == kPfGeom        ? "geometry out of bounds"
         : r == kPfStride      ? "stride too narrow"
         : r == kPfDest        ? "destination past console"
         : r == kPfSrcRange    ? "source past SysMemory"
         : r == kPfBusy        ? "scratch busy"
         : r == kPfNoScratch   ? "scratch unavailable"
         : r == kPfSrcRead     ? "short source read"
         : r == kPfDstWrite    ? "console write refused"
         : r == kPfNotPrepared ? "descriptor not prepared by submit"
         : r == kPfTransition  ? "display mode/depth transition in progress"
         : r == kPfVramFlipped  ? "zero-copy VRAM flip"
         : r == kPfVramHeldBusy ? "VRAM frontbuffer held (producer busy)"
         : "unknown";
}

constexpr uint32_t perf_reason_from_bounds(uint32_t bv) {
    return bv == kBOk                              ? kPfCopied
         : (bv == kBGeom || bv == kBBadArg)        ? kPfGeom
         : bv == kBStride                          ? kPfStride
         : bv == kBDest                            ? kPfDest
         : kPfSrcRange;
}

constexpr bool geometry_agrees(uint64_t sw, uint64_t sh, uint64_t sbpr,
                               uint64_t rw, uint64_t rh, uint64_t rbpr) {
    return sw == rw && sh == rh && sbpr == rbpr;
}

// ---- Lock-free prepared IOMemoryDescriptor cache (submit wires, perform reads) --
constexpr uint32_t kMdCacheN = 8u;

enum MdState : uint32_t {
    kMdEmpty    = 0u,
    kMdFilling  = 1u,
    kMdReady    = 2u,
    kMdRetiring = 3u,
};

struct MdEntry {
    uint64_t md;
    uint32_t state;
    uint32_t busy;
    uint64_t last;
    bool writable;
};

struct MdCache {
    MdEntry  e[kMdCacheN];
    uint64_t tick;
    uint64_t prepared, prepFail, hits, misses, evicted, evictBlocked, full, tornDown, leaked, drainFail;
};

inline int mdc_acquire(MdCache &c, uint64_t md) {
    if (md == 0ull) return -1;
    for (uint32_t i = 0u; i < kMdCacheN; ++i) {
        if (__atomic_load_n(&c.e[i].state, __ATOMIC_ACQUIRE) != kMdReady ||
            __atomic_load_n(&c.e[i].md, __ATOMIC_ACQUIRE) != md) {
            continue;
        }
        __atomic_add_fetch(&c.e[i].busy, 1u, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&c.e[i].state, __ATOMIC_SEQ_CST) == kMdReady &&
            __atomic_load_n(&c.e[i].md, __ATOMIC_ACQUIRE) == md) {
            __atomic_store_n(&c.e[i].last, __atomic_add_fetch(&c.tick, 1ull, __ATOMIC_RELAXED),
                             __ATOMIC_RELAXED);
            return static_cast<int>(i);
        }
        __atomic_sub_fetch(&c.e[i].busy, 1u, __ATOMIC_RELEASE);
    }
    return -1;
}

inline void mdc_release(MdCache &c, int i) {
    if (i >= 0 && static_cast<uint32_t>(i) < kMdCacheN) {
        __atomic_sub_fetch(&c.e[i].busy, 1u, __ATOMIC_RELEASE);
    }
}

inline bool mdc_held(MdCache &c, uint64_t md) {
    if (md == 0ull) return false;
    for (uint32_t i = 0u; i < kMdCacheN; ++i) {
        if (__atomic_load_n(&c.e[i].state, __ATOMIC_ACQUIRE) == kMdReady &&
            __atomic_load_n(&c.e[i].md, __ATOMIC_ACQUIRE) == md &&
            __atomic_load_n(&c.e[i].busy, __ATOMIC_ACQUIRE) != 0u) {
            return true;
        }
    }
    return false;
}

inline bool mdc_touch(MdCache &c, uint64_t md) {
    for (uint32_t i = 0u; i < kMdCacheN; ++i) {
        if (__atomic_load_n(&c.e[i].state, __ATOMIC_ACQUIRE) == kMdReady &&
            __atomic_load_n(&c.e[i].md, __ATOMIC_ACQUIRE) == md) {
            __atomic_store_n(&c.e[i].last, __atomic_add_fetch(&c.tick, 1ull, __ATOMIC_RELAXED),
                             __ATOMIC_RELAXED);
            return true;
        }
    }
    return false;
}

inline bool mdc_retire(MdCache &c, uint32_t i) {
    uint32_t exp = kMdReady;
    if (!__atomic_compare_exchange_n(&c.e[i].state, &exp, static_cast<uint32_t>(kMdRetiring),
                                     false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        return false;
    }
    if (__atomic_load_n(&c.e[i].busy, __ATOMIC_SEQ_CST) != 0u) {
        __atomic_store_n(&c.e[i].state, static_cast<uint32_t>(kMdReady), __ATOMIC_SEQ_CST);
        return false;
    }
    return true;
}

// ---- Resource slot 62 (type 0xC0 display IOSurfaces) and prepare shortcut --
// Skip the prepared shortcut when SysMemory+0xc bit 4 is set or unreadable so
// IOAccelVidMemoryList::moveMemoryToHead is never bypassed unsafely.
constexpr bool shortcut_allowed(bool sysMemFlagsKnown, bool bit4Set) {
    return sysMemFlagsKnown && !bit4Set;
}

struct Res62In {
    bool     smKnown;
    uint64_t smLen;
    bool     surfKnown;
    uint64_t surfBpr;
    bool     flagsKnown;
    bool     bit4;
    bool     switchOn;
};

struct Res62Plan {
    bool     handled;
    uint64_t allocSize;
    uint64_t bytesPerRow;
    bool     shortcut;
    bool     shortcutRefused;
};

constexpr Res62Plan res62_plan(const Res62In &in) {
    const bool ok = in.smKnown && in.smLen != 0ull && in.surfKnown && in.surfBpr != 0ull;
    const bool allowSc = shortcut_allowed(in.flagsKnown, in.bit4);
    return Res62Plan{
        ok,
        ok ? in.smLen : 0ull,
        ok ? in.surfBpr : 0ull,
        in.switchOn && allowSc,
        in.switchOn && !allowSc,
    };
}

// ---- Stand-in memory object returned by slot 267 (initFramebufferResource) -
// +0xd bit 0x10 skips pruneOrphanedMappings on destroy; slot 39 (map) returns 0
// and slot 5 (release) is a static-storage no-op.
constexpr uint32_t kObjSize        = 0x80u;
constexpr uint32_t kObjFlagC       = 0x0cu;
constexpr uint32_t kObjFlagD       = 0x0du;
constexpr uint32_t kObjZero38      = 0x38u;
constexpr uint8_t  kObjFlagDValue  = 0x10u;
constexpr uint32_t kObjVtSlots     = 48u;
constexpr uint32_t kObjSlotRelease = 5u;
constexpr uint32_t kObjSlotMap     = 39u;
static_assert(kObjSlotRelease * 8u == 0x28u && kObjSlotMap * 8u == 0x138u,
              "stand-in vtable slots must match release (+0x28) and map (+0x138)");
static_assert(kObjVtSlots > kObjSlotMap && kObjZero38 + 8u <= kObjSize,
              "stand-in storage must cover all accessed fields and vtable slots");

inline void standin_fill(uint8_t *o) {
    for (uint32_t i = 8u; i < kObjSize; ++i) o[i] = 0u;
    o[kObjFlagC] = 0u;
    o[kObjFlagD] = kObjFlagDValue;
}

inline uint32_t standin_check(const uint8_t *o) {
    if (o[kObjFlagD] != kObjFlagDValue) return 1u;
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (o[kObjZero38 + i] != 0u) return 2u;
    }
    return 0u;
}

// ---- Timing stats ----------------------------------------------------------
struct Dur {
    uint64_t n, sum, min, max;
};

inline void dur_note(Dur &d, uint64_t ns) {
    if (d.n == 0ull || ns < d.min) d.min = ns;
    if (ns > d.max) d.max = ns;
    d.sum += ns;
    d.n += 1ull;
}

constexpr uint64_t dur_avg(const Dur &d) {
    return d.n ? d.sum / d.n : 0ull;
}

struct Ival {
    uint64_t last;
    Dur      d;
};

inline void ival_note(Ival &v, uint64_t nowNs) {
    const uint64_t prev = __atomic_exchange_n(&v.last, nowNs, __ATOMIC_ACQ_REL);
    if (prev != 0ull && nowNs >= prev) dur_note(v.d, nowNs - prev);
}

inline void ival_reset(Ival &v) {
    __atomic_store_n(&v.last, 0ull, __ATOMIC_RELEASE);
    v.d = Dur{};
}

// ---- Vblank period, next-vblank delay, and mach_absolute_time stamping -----
constexpr uint64_t kVblPeriodMinNs = 1000000ull;   // 1000 Hz
constexpr uint64_t kVblPeriodMaxNs = 100000000ull; // 10 Hz

// 128-bit by 64-bit floor division using shift-subtract so x86_64 kernel builds
// never emit a __udivti3 compiler-rt reference.
constexpr uint64_t muldiv64_floor(uint64_t a, uint64_t b, uint64_t d) {
    if (d == 0ull || a == 0ull || b == 0ull) return 0ull;
    const unsigned __int128 prod =
        static_cast<unsigned __int128>(a) * static_cast<unsigned __int128>(b);
    uint64_t hi = static_cast<uint64_t>(prod >> 64);
    uint64_t lo = static_cast<uint64_t>(prod);
    if (hi == 0ull) return lo / d;
    if (hi >= d) return ~0ull;
    uint64_t q = 0ull;
    uint64_t r = hi;
    for (int i = 63; i >= 0; --i) {
        const bool msb = (r >> 63) != 0ull;
        r = (r << 1) | ((lo >> i) & 1ull);
        if (msb || r >= d) {
            r -= d;
            q |= (1ull << i);
        }
    }
    return q;
}

constexpr uint64_t vbl_period_ns(uint32_t hTot, uint32_t vTot, uint64_t pixHz) {
    if (hTot == 0u || vTot == 0u || pixHz == 0ull || pixHz > 4000000000ull) return 0ull;
    const uint64_t pixels = static_cast<uint64_t>(hTot) * static_cast<uint64_t>(vTot);
    if (pixels == 0ull) return 0ull;
    const uint64_t ns = muldiv64_floor(pixels, 1000000000ull, pixHz);
    return (ns >= kVblPeriodMinNs && ns <= kVblPeriodMaxNs) ? ns : 0ull;
}

constexpr bool vbl_delay_ns(uint32_t vPos, uint32_t hPos, uint32_t vBlankStart,
                            uint32_t hTot, uint32_t vTot, uint64_t periodNs,
                            uint64_t *delayOut) {
    if (delayOut == nullptr || hTot == 0u || vTot == 0u ||
        vPos >= vTot || hPos >= hTot || vBlankStart >= vTot ||
        periodNs < kVblPeriodMinNs || periodNs > kVblPeriodMaxNs) {
        return false;
    }
    const uint64_t totalPx = static_cast<uint64_t>(hTot) * static_cast<uint64_t>(vTot);
    const uint64_t curPx   = static_cast<uint64_t>(vPos) * static_cast<uint64_t>(hTot) + static_cast<uint64_t>(hPos);
    const uint64_t vbsPx   = static_cast<uint64_t>(vBlankStart) * static_cast<uint64_t>(hTot);
    const uint64_t remPx   = (curPx <= vbsPx) ? (vbsPx - curPx) : (totalPx - curPx + vbsPx);
    *delayOut = muldiv64_floor(remPx, periodNs, totalPx);
    return true;
}

constexpr bool ns_to_abs(uint64_t ns, uint32_t numer, uint32_t denom, uint64_t *out) {
    if (numer == 0u || denom == 0u || out == nullptr) return false;
    const uint64_t q = ns / numer;
    const uint64_t r = ns % numer;
    if (q > ~0ull / denom) return false;
    const uint64_t hi = q * denom;
    const uint64_t lo = r * denom / numer;
    if (hi > ~0ull - lo) return false;
    *out = hi + lo;
    return true;
}

struct VblPlan {
    bool     ok;
    uint64_t t;
    uint64_t next;
    uint64_t periodAbs;
};

// Reports the most recent completed VBL timestamp (`t <= nowAbs`) for
// actual_host_time and the upcoming VBL (`next = t + periodAbs > nowAbs`).
constexpr VblPlan vbl_plan(uint64_t nowAbs, uint64_t delayNs, uint64_t periodNs,
                           uint32_t numer, uint32_t denom) {
    VblPlan p { false, 0ull, 0ull, 0ull };
    if (delayNs > periodNs) return p;
    uint64_t dAbs = 0ull, pAbs = 0ull;
    if (!ns_to_abs(delayNs, numer, denom, &dAbs) ||
        !ns_to_abs(periodNs, numer, denom, &pAbs) ||
        pAbs == 0ull || dAbs > pAbs) {
        return p;
    }
    uint64_t t = 0ull;
    uint64_t next = 0ull;
    if (dAbs == 0ull) {
        if (pAbs > ~0ull - nowAbs) return p;
        t    = nowAbs;
        next = nowAbs + pAbs;
    } else {
        if (dAbs > ~0ull - nowAbs) return p;
        next = nowAbs + dAbs;
        if (next < pAbs) return p;
        t = next - pAbs;
    }
    p.ok        = true;
    p.t         = t;
    p.next      = next;
    p.periodAbs = pAbs;
    return p;
}

enum VblReason : uint32_t {
    kVblWrote     = 0u,
    kVblOff       = 1u,
    kVblDisarmed  = 2u,
    kVblBadTxn    = 3u,
    kVblNotTxn    = 4u,
    kVblHung      = 5u,
    kVblNoTiming  = 6u,
    kVblBadMath   = 7u,
    kVblWriteFail = 8u,
    kVblCount     = 9u,
};

constexpr const char *vbl_name(uint32_t r) {
    return r == kVblWrote     ? "timestamps written"
         : r == kVblOff       ? "switch OFF"
         : r == kVblDisarmed  ? "pipe not armed"
         : r == kVblBadTxn    ? "bad txn pointer"
         : r == kVblNotTxn    ? "not IOAccelDisplayPipeTransaction2"
         : r == kVblHung      ? "GPU hung"
         : r == kVblNoTiming  ? "no coherent OTG timing sample"
         : r == kVblBadMath   ? "timestamp overflow"
         : r == kVblWriteFail ? "write refused"
         : "unknown";
}

// ---- Event-machine stamp read bounds ---------------------------------------
constexpr uint32_t kStampMaxSlots = 64u;
constexpr uint32_t stamp_walk_bound(uint32_t requested) {
    return requested > kStampMaxSlots ? kStampMaxSlots : requested;
}
constexpr bool stamp_hazard(uint32_t completed, uint32_t submitted) {
    return submitted > completed;
}
constexpr bool stamp_reads_in_bounds() {
    return in_object(kEmCount, 4u, kEmSize) &&
           in_object(kEmDone, 4u, kEmSize) &&
           in_object(kEmSub, 4u, kEmSize);
}
static_assert(stamp_reads_in_bounds(), "event-machine stamp offsets lie inside object");

// ---- Zero-copy GarnetSharedVramBo scanout validation & flip retirement -----
constexpr uint32_t kPlaneFmtABGR2101010   = 11u;
constexpr uint32_t kPlaneFmtARGB16161616F = 24u;
constexpr uint32_t kPlaneFmtABGR16161616F = 25u;
constexpr uint32_t kFmtAB30               = 0x41423330u; // 'AB30' (ABGR2101010)
constexpr uint32_t kVramFlipAlign         = 256u;
constexpr uint32_t kVramFlipMaxPitchPx    = 16384u;
constexpr uint32_t kVramFlipMaxDim        = 8192u;
constexpr uint64_t kFlipCompleteTimeoutNs = 100ull * 1000000ull; // 100 ms bounded VBLANK completion
constexpr uint64_t kFlipRetireTimeoutNs   = 250ull * 1000000ull; // 250 ms bounded BO retirement

struct VramFlipFmtSpec {
    uint32_t cnvcFmt;     // Target CNVC_SURFACE_PIXEL_FORMAT (8, 10, 25) or 0 (unsupported)
    uint32_t hubpFmt;     // Target HUBP DCSURF_SURFACE_CONFIG format (8, 10, 24)
    uint32_t bpe;         // Bytes per element (4 or 8)
    bool     swapRb;      // True for ABGR memory order ('AB30', 'RGhA') via HUBPRET crossbar
    bool     isFp16;      // True for 8-BPP linear FP16 ('RGhA')
    bool     isPqEncoded; // Reserved; wire PQ uses 'l10r'/'RGhA', never XR10 'w30r'
};

// Map IOSurface FourCC + BPE to DCN 4.01 dynamic HUBP/CNVC scanout format.
// 'RGhA' ([R,G,B,A] FP16) ALWAYS maps to CNVC=25 (ABGR16161616F) + HUBPRET R/B swap, never 24.
// 'w30r' (Apple BGR10_XR, (u - 384) / 510) fails closed here because DCN HUBP=10 expects
// [0, 1] unsigned normalized / wire PQ; 'w30r' routes to perform_inner integer conversion.
constexpr VramFlipFmtSpec vram_flip_resolve_surface_format(uint32_t surfFourcc, uint32_t surfBpe) {
    if (surfFourcc == kFmtBGRA && surfBpe == 4u) {
        return VramFlipFmtSpec{ kPlaneFmtARGB8888, kPlaneFmtARGB8888, 4u, false, false, false };
    }
    if (surfFourcc == kFmtL10R && surfBpe == 4u) {
        return VramFlipFmtSpec{ kPlaneFmtARGB2101010, kPlaneFmtARGB2101010, 4u, false, false, false };
    }
    if (surfFourcc == kFmtAB30 && surfBpe == 4u) {
        return VramFlipFmtSpec{ kPlaneFmtARGB2101010, kPlaneFmtARGB2101010, 4u, true, false, false };
    }
    if (surfFourcc == kFmtRGhA && surfBpe == 8u) {
        return VramFlipFmtSpec{ kPlaneFmtABGR16161616F, kPlaneFmtARGB16161616F, 8u, true, true, false };
    }
    return VramFlipFmtSpec{ 0u, 0u, 0u, false, false, false };
}

// Returns bytes-per-element (4 or 8) when IOSurface FourCC & BPE are supported for
// native linear zero-copy scanout on a live DCN pipe; returns 0 (fail closed) otherwise.
constexpr uint32_t vram_flip_format_bpe(uint32_t surfFourcc, uint32_t surfBpe, uint32_t pipeFmt) {
    if (pipeFmt == 0u) return 0u;
    const VramFlipFmtSpec fs = vram_flip_resolve_surface_format(surfFourcc, surfBpe);
    return fs.bpe;
}

enum VramFlipReject : uint32_t {
    kVfAdmit           = 0u,
    kVfNoBo            = 1u,
    kVfNotValid        = 2u,
    kVfSeedStale       = 3u,
    kVfPipeNotReady    = 4u,
    kVfTiledOrDcc      = 5u,
    kVfFormat          = 6u,
    kVfGeom            = 7u,
    kVfPitch           = 8u,
    kVfAlign           = 9u,
    kVfBounds          = 10u,
    kVfAperture        = 11u,
    kVfConsoleHit      = 12u,
    kVfNotAuthoritative = 13u,
    kVfProducerBusy    = 14u,
    kVfNoVbl           = 15u,
    kVfRejectCount     = 16u,
};

constexpr const char *vram_flip_reject_name(uint32_t r) {
    return r == kVfAdmit            ? "admit"
         : r == kVfNoBo             ? "no GarnetSharedVramBo"
         : r == kVfNotValid         ? "VRAM contents not valid"
         : r == kVfSeedStale        ? "IOSurface seed stale"
         : r == kVfPipeNotReady     ? "DCN pipe not ready"
         : r == kVfTiledOrDcc       ? "pipe tiled or DCC enabled"
         : r == kVfFormat           ? "format mismatch"
         : r == kVfGeom             ? "geometry mismatch"
         : r == kVfPitch            ? "pitch alignment/stride mismatch"
         : r == kVfAlign            ? "MC address not 256B aligned"
         : r == kVfBounds           ? "BO size smaller than pitched frame"
         : r == kVfAperture         ? "MC outside DCN 48-bit scanout aperture"
         : r == kVfConsoleHit       ? "overlaps static console/fallback region"
         : r == kVfNotAuthoritative ? "BO not VRAM-authoritative (no PUBLISH_WRITE)"
         : r == kVfProducerBusy     ? "GPU producer fence not signaled"
         : r == kVfNoVbl            ? "no armed framebuffer VBL interrupt"
         : "unknown";
}

struct VramFlipIn {
    bool     hasBo;
    bool     vramValid;
    uint64_t writeGen;
    bool     producerReady;
    bool     seedKnown;
    uint32_t liveSeed;
    uint32_t syncedSeed;
    uint64_t gpuMc;
    uint64_t boSize;
    uint32_t vramPitch;
    uint32_t boWidth;
    uint32_t boHeight;
    uint32_t surfW;
    uint32_t surfH;
    uint64_t surfBpr;
    uint32_t surfBpe;
    uint32_t surfFmt;
    uint32_t surfPlanes;
    uint64_t surfBase;
    bool     pipeReady;
    uint32_t pipeW;
    uint32_t pipeH;
    uint32_t pipePitchPx;
    uint32_t pipeFmt;
    uint32_t pipeSwMode;
    bool     pipeDcc;
    uint64_t scanoutLo;
    uint64_t scanoutHi;
    uint64_t fallbackMc;
    uint64_t fallbackBytes;
    bool     fp16DmlReady;
    bool     pipeVblArmed;
    uint8_t  boSwMode;      // 0 = SW_LINEAR, 3 = SW_64KB_2D
    bool     tiledDmlReady; // DML 2.1 solved & cached SW_64KB_2D RQ/DLG/TTU/DET
    bool     tiledAllowed;  // boot-arg garnet-tiled-scanout enabled (default-ON)
    uint32_t rotationFlags { 0u }; // kIOScaleRotate0/90/180/270 (0x00/0x30/0x60/0x50)
    bool     boDcc         { false }; // GFX12 Inline DCC BO (requires SW_64KB_2D + VMID 15 + mcache)
    bool     dccDmlReady   { false }; // DML 2.1 solved & cached SW_64KB_2D + DCC mcache/RQ/DLG/TTU
    bool     dccAllowed    { false }; // boot-arg garnet-dcc-scanout enabled (default-ON)
    uint8_t  dmlSlotMask   { 0u };    // Optional 6-bit cached (bpp, sw, dcc) DML snapshot mask (0 = legacy bools only)
};

constexpr uint32_t kVramFlipSwLinear   = 0u;
constexpr uint32_t kVramFlipSw64k2d    = 3u;
constexpr uint64_t kVramFlipTiledAlign = 65536ull;

constexpr bool vram_flip_rotation_valid(uint32_t flags) {
    return flags == 0x00u || flags == 0x30u || flags == 0x60u || flags == 0x50u;
}

constexpr uint32_t vram_flip_validate(const VramFlipIn &in) {
    if (!in.hasBo || in.gpuMc == 0ull || in.boSize == 0ull) return kVfNoBo;
    if (!in.pipeReady || in.pipeW == 0u || in.pipeH == 0u || in.pipePitchPx == 0u) {
        return kVfPipeNotReady;
    }
    // Async VRAM flips rely on IOFramebuffer kIOFBVBLInterruptType delivery to wake
    // IOAccelDisplayPipe::transaction_wait_gated; fail closed if VBL is not armed.
    if (!in.pipeVblArmed) return kVfNoVbl;
    if (!vram_flip_rotation_valid(in.rotationFlags)) return kVfGeom;
    const bool pipeModeOk = (in.pipeSwMode == kVramFlipSwLinear && !in.pipeDcc) ||
                            (in.pipeSwMode == kVramFlipSw64k2d);
    if (!pipeModeOk) {
        return kVfTiledOrDcc;
    }
    if (in.boSwMode != kVramFlipSwLinear && in.boSwMode != kVramFlipSw64k2d) {
        return kVfTiledOrDcc;
    }
    const bool wantTiled = (in.boSwMode == kVramFlipSw64k2d);
    if (in.boDcc && !wantTiled) {
        return kVfTiledOrDcc;
    }
    if (wantTiled && !in.boDcc && (!in.tiledAllowed || !in.tiledDmlReady)) {
        return kVfTiledOrDcc;
    }
    if (in.boDcc && (!in.tiledAllowed || !in.dccAllowed || !in.dccDmlReady)) {
        return kVfTiledOrDcc;
    }
    if (in.surfBase != 0ull || in.surfPlanes > 1u) return kVfFormat;

    const VramFlipFmtSpec fs = vram_flip_resolve_surface_format(in.surfFmt, in.surfBpe);
    if (fs.cnvcFmt == 0u || fs.bpe == 0u || in.pipeFmt == 0u) return kVfFormat;
    // 8-BPP FP16 requires DML 2.1 (dml2_444_64) readiness unless pipe is already in FP16.
    if (fs.isFp16 && in.pipeFmt != kPlaneFmtABGR16161616F && !in.fp16DmlReady) {
        return kVfFormat;
    }
    // When the 6-slot DML cache mask is populated, verify the exact (bpp, sw, dcc) snapshot
    // exists so BPP or tiling transitions never flip onto a stale-BPP RQ/DLG/TTU configuration.
    if (in.dmlSlotMask != 0u && (wantTiled || fs.isFp16)) {
        const uint8_t reqBit = rdna4dcn::pipe_dml_slot_bit(
            static_cast<uint8_t>(fs.bpe), in.boSwMode, in.boDcc);
        if ((in.dmlSlotMask & reqBit) == 0u) {
            return wantTiled ? kVfTiledOrDcc : kVfFormat;
        }
    }
    const uint32_t bpe = fs.bpe;

    if (in.surfW == 0u || in.surfH == 0u ||
        in.surfW > kVramFlipMaxDim || in.surfH > kVramFlipMaxDim) {
        return kVfGeom;
    }
    if (in.surfW != in.pipeW || in.surfH != in.pipeH) return kVfGeom;
    if (in.boWidth != 0u && in.boWidth != in.surfW) return kVfGeom;
    if (in.boHeight != 0u && in.boHeight != in.surfH) return kVfGeom;

    const uint64_t reqAlign = wantTiled ? kVramFlipTiledAlign : static_cast<uint64_t>(kVramFlipAlign);
    if ((in.gpuMc & (reqAlign - 1ull)) != 0ull) return kVfAlign;
    if (in.vramPitch == 0u || (in.vramPitch & (kVramFlipAlign - 1u)) != 0u) return kVfPitch;
    if ((in.vramPitch % bpe) != 0u) return kVfPitch;
    const uint32_t pitchPx = in.vramPitch / bpe;
    if (pitchPx < in.surfW || pitchPx > kVramFlipMaxPitchPx) return kVfPitch;
    if (wantTiled && (pitchPx % 128u) != 0u) return kVfPitch;
    const uint64_t minRowBytes = static_cast<uint64_t>(in.surfW) * static_cast<uint64_t>(bpe);
    if (in.surfBpr < minRowBytes || static_cast<uint64_t>(in.vramPitch) < in.surfBpr) {
        return kVfPitch;
    }

    const uint32_t hAlign = wantTiled ? ((bpe == 8u) ? 64u : 128u) : 1u;
    const uint64_t effH = (static_cast<uint64_t>(in.surfH) + (hAlign - 1u)) & ~static_cast<uint64_t>(hAlign - 1u);
    const uint64_t frameBytes = static_cast<uint64_t>(in.vramPitch) * effH;
    if (frameBytes == 0ull || frameBytes > in.boSize) return kVfBounds;
    if (in.gpuMc > (0xFFFFFFFFFFFFFFFFull - frameBytes)) return kVfBounds;
    const uint64_t endMc = in.gpuMc + frameBytes;

    // DCN 4.01 HUBP takes full 48-bit MC addresses (PRIMARY_SURFACE_ADDRESS_HIGH[15:0] + LOW[31:0]).
    if ((in.gpuMc >> 48) != 0ull || ((endMc - 1ull) >> 48) != 0ull) return kVfAperture;
    if (in.scanoutHi != 0ull && (in.gpuMc < in.scanoutLo || endMc > in.scanoutHi)) {
        return kVfAperture;
    }
    if (in.fallbackMc != 0ull && in.fallbackBytes != 0ull &&
        in.fallbackMc <= (0xFFFFFFFFFFFFFFFFull - in.fallbackBytes)) {
        const uint64_t fbEnd = in.fallbackMc + in.fallbackBytes;
        if (in.gpuMc < fbEnd && endMc > in.fallbackMc) return kVfConsoleHit;
    }

    // Dynamic residency / producer readiness checks run after structural compatibility so
    // non-flippable formats/geometries never misclassify as transient kVfProducerBusy holds.
    if (!in.vramValid) return kVfNotValid;
    if (in.writeGen == 0ull) return kVfNotAuthoritative;
    if (!in.producerReady) return kVfProducerBusy;
    if (in.seedKnown && in.liveSeed != in.syncedSeed) return kVfSeedStale;
    return kVfAdmit;
}

constexpr uint32_t kMaxRetiringBos    = 4u;
constexpr uint32_t kMaxQuarantinedBos = 8u;
constexpr uint32_t kMaxPendingTxns    = kMaxRetiringBos;
constexpr uint64_t kFlipPendingWaitCapNs   = 16ull * 1000000ull; // Bounded <= 16 ms pending-flip latch wait
constexpr uint64_t kScanoutRetireWaitCapNs = 40ull * 1000000ull; // Bounded <= 40 ms scanout retire wait

struct RetiringBo {
    uint64_t boToken  { 0ull };
    uint64_t mc       { 0ull };
    uint64_t queuedNs { 0ull };
    bool     vmMapped { false };
};

struct PendingFlipTxn {
    uint64_t txn             { 0ull };
    uint64_t targetMc        { 0ull };
    uint64_t displacedMc     { 0ull };
    uint64_t startNs         { 0ull };
    uint32_t startFrameCount { 0u };
    bool     sameBo          { false };
    bool     hasStartFrame   { false };
    bool     heldBusy        { false };
};

enum ScanoutBoState : uint32_t {
    kScanoutBoIdle             = 0u,
    kScanoutBoRetiring         = 1u,
    kScanoutBoStationaryActive = 2u,
};

constexpr uint32_t kMaxSlotHubps      = 2u;

struct ScanoutBoQuery {
    uint32_t state      { kScanoutBoIdle };
    uint32_t slotIdx    { 0u };
    uint32_t hubp       { 0u };
    uint32_t hubps[kMaxSlotHubps] { 0u, 0u };
    uint32_t nHubps     { 0u };
    uint32_t otg        { 0u };
    uint32_t dispIdx    { 0u };
    uint64_t boMc       { 0ull };
    uint64_t expectedMc { 0ull };
};

struct PipeFlipSlot {
    bool           vramActive      { false };
    bool           restoringFb     { false };
    bool           activeVmMapped  { false };
    uint64_t       activeBo        { 0ull };
    uint64_t       activeMc        { 0ull };
    uint64_t       fallbackMc      { 0ull };
    uint32_t       fallbackPitchPx { 0u };
    uint32_t       fallbackFmt     { 0u };
    uint32_t       hubp            { 0u };
    uint32_t       hubps[kMaxSlotHubps] { 0u, 0u };
    uint32_t       nHubps          { 0u };
    uint32_t       otg             { 0u };
    uint32_t       dispIdx         { 0u };
    bool           flipPending     { false };
    uint64_t       pendingTxn      { 0ull };
    uint64_t       pendingMc       { 0ull };
    uint64_t       pendingStartNs  { 0ull };
    PendingFlipTxn pendingTxns[kMaxPendingTxns] {};
    uint32_t       pendingTxnCount { 0u };
    RetiringBo     retiring[kMaxRetiringBos] {};
    uint32_t       retireCount     { 0u };
    RetiringBo     quarantine[kMaxQuarantinedBos] {};
    uint32_t       quarantineCount { 0u };
};

inline uint32_t pipe_slot_hubps(const PipeFlipSlot &slot, uint32_t outHubps[kMaxSlotHubps]) {
    if (slot.nHubps >= 1u) {
        const uint32_t n = (slot.nHubps > kMaxSlotHubps) ? kMaxSlotHubps : slot.nHubps;
        for (uint32_t i = 0u; i < n; ++i) outHubps[i] = slot.hubps[i];
        for (uint32_t i = n; i < kMaxSlotHubps; ++i) outHubps[i] = 0u;
        return n;
    }
    outHubps[0] = slot.hubp;
    for (uint32_t i = 1u; i < kMaxSlotHubps; ++i) outHubps[i] = 0u;
    return 1u;
}

struct PipeFlipTable {
    PipeFlipSlot s[kMaxPipes] {};
    uint64_t     vramFlips            { 0ull };
    uint64_t     vramSameBo           { 0ull };
    uint64_t     vramHeldBusy         { 0ull };
    uint64_t     fallbackPageoff      { 0ull };
    uint64_t     restores             { 0ull };
    uint64_t     rejects[kVfRejectCount] {};
    uint64_t     staleRejects         { 0ull };
    uint64_t     pageonPerTxn         { 0ull };
    uint64_t     flipProgFail         { 0ull };
    uint64_t     txnWaits             { 0ull };
    uint64_t     txnTimeouts          { 0ull };
    uint64_t     boRetired            { 0ull };
    uint64_t     boQuarantined        { 0ull };
    uint64_t     scanoutWriteWaits    { 0ull };
    uint64_t     scanoutWriteTimeouts { 0ull };
    uint64_t     scanoutWriteHazard   { 0ull };
};

struct ReleaseItem {
    uint64_t boToken  { 0ull };
    bool     leak     { false };
    bool     vmMapped { false };
};

struct ReleaseBatch {
    static constexpr uint32_t kCap = kMaxRetiringBos + kMaxQuarantinedBos + 1u;
    ReleaseItem items[kCap] {};
    uint32_t    count { 0u };

    void push(uint64_t tok, bool leak, bool vmMapped = false) {
        if (tok != 0ull && count < kCap) {
            items[count++] = ReleaseItem{ tok, leak, vmMapped };
        }
    }
};

inline void pipe_flip_clear_pending(PipeFlipSlot &slot) {
    for (uint32_t i = 0u; i < kMaxPendingTxns; ++i) {
        slot.pendingTxns[i] = PendingFlipTxn {};
    }
    slot.pendingTxnCount = 0u;
    slot.flipPending     = false;
    slot.pendingTxn      = 0ull;
    slot.pendingStartNs  = 0ull;
    if (slot.restoringFb) slot.restoringFb = false;
}

inline void pipe_flip_poll_retire(PipeFlipSlot &slot,
                                  bool pollOk,
                                  bool hwLatched,
                                  uint64_t earliestMc,
                                  uint64_t nowNs,
                                  bool forceRelease,
                                  bool leak,
                                  ReleaseBatch &rel,
                                  bool *outTimedOut = nullptr,
                                  uint32_t *outQuarantined = nullptr,
                                  bool hasCurFrame = false,
                                  uint32_t curFrameCount = 0u,
                                  const uint64_t *earliestMcs = nullptr,
                                  uint32_t nEarliest = 0u) {
    if (outTimedOut) *outTimedOut = false;
    if (outQuarantined) *outQuarantined = 0u;

    uint64_t singleMc[1] = { earliestMc };
    const uint64_t *mcs = (earliestMcs != nullptr && nEarliest > 0u) ? earliestMcs : singleMc;
    const uint32_t nMcs = (earliestMcs != nullptr && nEarliest > 0u) ? nEarliest : 1u;

    auto allNonZero = [&]() -> bool {
        for (uint32_t k = 0u; k < nMcs; ++k) {
            if (mcs[k] == 0ull) return false;
        }
        return true;
    };
    auto anyEqMc = [&](uint64_t mc) -> bool {
        for (uint32_t k = 0u; k < nMcs; ++k) {
            if (mcs[k] == mc) return true;
        }
        return false;
    };
    auto allOffMc = [&](uint64_t mc) -> bool {
        for (uint32_t k = 0u; k < nMcs; ++k) {
            if (mcs[k] == 0ull || mcs[k] == mc) return false;
        }
        return true;
    };
    auto allEqMc = [&](uint64_t mc) -> bool {
        if (mc == 0ull) return false;
        for (uint32_t k = 0u; k < nMcs; ++k) {
            if (mcs[k] != mc) return false;
        }
        return true;
    };

    if (slot.pendingTxnCount > 0u) {
        // Identify the latest real hardware flip entry (non-heldBusy) so superseded
        // transactions can retire as soon as ALL active HUBPs move off their displaced frontbuffer.
        int32_t latestHwIdx = -1;
        for (uint32_t i = 0u; i < slot.pendingTxnCount && i < kMaxPendingTxns; ++i) {
            if (!slot.pendingTxns[i].heldBusy) latestHwIdx = static_cast<int32_t>(i);
        }

        uint32_t pKeep = 0u;
        for (uint32_t i = 0u; i < slot.pendingTxnCount && i < kMaxPendingTxns; ++i) {
            const PendingFlipTxn &p = slot.pendingTxns[i];
            const bool timedOut =
                (nowNs < p.startNs) || ((nowNs - p.startNs) >= kFlipCompleteTimeoutNs);
            if (timedOut && !forceRelease && outTimedOut) *outTimedOut = true;

            bool done = forceRelease || timedOut;
            if (!done) {
                const bool frameAdvanced =
                    !p.hasStartFrame || (hasCurFrame && curFrameCount != p.startFrameCount);
                if (p.heldBusy) {
                    done = frameAdvanced;
                } else if (p.sameBo) {
                    done = pollOk && hwLatched && frameAdvanced;
                } else if (static_cast<int32_t>(i) == latestHwIdx) {
                    const bool offDisplaced =
                        (p.displacedMc == 0ull) || allOffMc(p.displacedMc);
                    done = pollOk && hwLatched && offDisplaced;
                } else {
                    // Superseded flip: complete only once ALL active HUBPs' EARLIEST_INUSE are
                    // provably off the displaced frontbuffer and have latched either this target
                    // or the newer programmed target.
                    const bool offDisplaced =
                        (p.displacedMc == 0ull) || allOffMc(p.displacedMc);
                    const bool hwMovedOn = allEqMc(p.targetMc) || hwLatched;
                    done = pollOk && offDisplaced && hwMovedOn;
                }
            }
            if (!done) {
                slot.pendingTxns[pKeep++] = p;
            }
        }
        for (uint32_t i = pKeep; i < kMaxPendingTxns; ++i) {
            slot.pendingTxns[i] = PendingFlipTxn {};
        }
        slot.pendingTxnCount = pKeep;
        slot.flipPending     = (pKeep != 0u);
        slot.pendingTxn      = (pKeep != 0u) ? slot.pendingTxns[pKeep - 1u].txn : 0ull;
        slot.pendingStartNs  = (pKeep != 0u) ? slot.pendingTxns[pKeep - 1u].startNs : 0ull;
        if (!slot.flipPending && slot.restoringFb) {
            slot.restoringFb = false;
        }
    } else if (slot.flipPending) {
        const bool timedOut =
            (nowNs < slot.pendingStartNs) ||
            ((nowNs - slot.pendingStartNs) >= kFlipCompleteTimeoutNs);
        if (timedOut && !forceRelease && outTimedOut) *outTimedOut = true;
        if ((pollOk && hwLatched) || timedOut || forceRelease) {
            slot.flipPending = false;
            slot.pendingTxn  = 0ull;
            if (slot.restoringFb) slot.restoringFb = false;
        }
    }

    // Re-poll previously quarantined BOs: only recycle once ALL active HUBPs are provably off them.
    uint32_t qKeep = 0u;
    for (uint32_t i = 0u; i < slot.quarantineCount && i < kMaxQuarantinedBos; ++i) {
        const RetiringBo &q = slot.quarantine[i];
        if (q.boToken == 0ull) continue;
        const bool hwAwayFromQ =
            pollOk && !anyEqMc(q.mc) &&
            (hwLatched || (allNonZero() && q.mc != slot.activeMc));
        if (hwAwayFromQ) {
            rel.push(q.boToken, leak, q.vmMapped);
        } else if (forceRelease) {
            rel.push(q.boToken, true, q.vmMapped);
        } else {
            slot.quarantine[qKeep++] = q;
        }
    }
    for (uint32_t i = qKeep; i < kMaxQuarantinedBos; ++i) {
        slot.quarantine[i] = RetiringBo {};
    }
    slot.quarantineCount = qKeep;

    // When a flip is still in flight (!hwLatched) and any HUBP points to an older retiring
    // entry, only entries strictly older than the LAGGING HUBP are provably off-screen; newer
    // entries stay retained until ALL active HUBPs latch past them.
    int32_t earliestRetIdx = -1;
    if (pollOk && !hwLatched && allNonZero() && slot.retireCount > 0u) {
        int32_t minIdx = static_cast<int32_t>(slot.retireCount);
        bool allLocated = true;
        for (uint32_t k = 0u; k < nMcs; ++k) {
            if (slot.activeMc != 0ull && mcs[k] == slot.activeMc) {
                continue;
            }
            int32_t idxK = -1;
            for (uint32_t i = 0u; i < slot.retireCount && i < kMaxRetiringBos; ++i) {
                if (slot.retiring[i].boToken != 0ull && slot.retiring[i].mc == mcs[k]) {
                    idxK = static_cast<int32_t>(i);
                }
            }
            if (idxK < 0) {
                allLocated = false;
                break;
            }
            if (idxK < minIdx) minIdx = idxK;
        }
        if (allLocated && minIdx < static_cast<int32_t>(slot.retireCount)) {
            earliestRetIdx = minIdx;
        }
    }

    const bool hwAtTarget =
        (slot.activeMc != 0ull && allEqMc(slot.activeMc)) ||
        (slot.restoringFb && slot.fallbackMc != 0ull && allEqMc(slot.fallbackMc));

    uint32_t keep = 0u;
    for (uint32_t i = 0u; i < slot.retireCount && i < kMaxRetiringBos; ++i) {
        const RetiringBo &r = slot.retiring[i];
        if (r.boToken == 0ull) continue;
        const bool retTimedOut =
            (nowNs < r.queuedNs) || ((nowNs - r.queuedNs) >= kFlipRetireTimeoutNs);
        const bool hwAwayFromR =
            pollOk && !anyEqMc(r.mc) &&
            (hwLatched || hwAtTarget ||
             (earliestRetIdx >= 0 && static_cast<int32_t>(i) < earliestRetIdx &&
              r.mc != slot.activeMc));
        if (forceRelease || hwAwayFromR) {
            rel.push(r.boToken, leak, r.vmMapped);
        } else if (retTimedOut) {
            // Never recycle a BO while any HUBP may still be scanning it; quarantine or leak.
            if (slot.quarantineCount < kMaxQuarantinedBos) {
                slot.quarantine[slot.quarantineCount++] = r;
            } else {
                rel.push(r.boToken, true, r.vmMapped);
            }
            if (outQuarantined) ++(*outQuarantined);
        } else {
            slot.retiring[keep++] = r;
        }
    }
    for (uint32_t i = keep; i < kMaxRetiringBos; ++i) {
        slot.retiring[i] = RetiringBo {};
    }
    slot.retireCount = keep;

    if (forceRelease) {
        if (slot.activeBo != 0ull) {
            rel.push(slot.activeBo, leak, slot.activeVmMapped);
        }
        slot.activeBo       = 0ull;
        slot.activeMc       = 0ull;
        slot.activeVmMapped = false;
        slot.vramActive     = false;
        slot.pendingMc      = 0ull;
        pipe_flip_clear_pending(slot);
    }
}

constexpr bool pipe_flip_can_commit(const PipeFlipSlot &slot, uint64_t newBo) {
    return (newBo != 0ull) &&
           (slot.pendingTxnCount < kMaxPendingTxns) &&
           ((slot.vramActive && slot.activeBo == newBo) ||
            slot.retireCount < kMaxRetiringBos);
}

// Returns true when an earlier hardware flip to a different BO is still pending latch
// so the caller can wait boundedly for VUPDATE instead of overwriting it in HUBP.
constexpr bool pipe_flip_needs_latch_wait(const PipeFlipSlot &slot, uint64_t newBo) {
    if (!slot.flipPending || !slot.vramActive || slot.restoringFb ||
        newBo == 0ull || newBo == slot.activeBo || slot.pendingMc == 0ull) {
        return false;
    }
    for (uint32_t i = 0u; i < slot.pendingTxnCount && i < kMaxPendingTxns; ++i) {
        if (!slot.pendingTxns[i].heldBusy && !slot.pendingTxns[i].sameBo) {
            return true;
        }
    }
    return false;
}

inline bool pipe_flip_commit_vram(PipeFlipSlot &slot,
                                  uint64_t newBo,
                                  uint64_t newMc,
                                  uint64_t fallbackMc,
                                  uint32_t hubp,
                                  uint32_t otg,
                                  uint32_t dispIdx,
                                  uint64_t txn,
                                  uint64_t nowNs,
                                  uint64_t *dupBoToDrop,
                                  uint32_t fallbackPitchPx = 0u,
                                  uint32_t fallbackFmt = 0u,
                                  bool newVmMapped = false,
                                  bool *dupVmMapped = nullptr,
                                  bool hasStartFrame = false,
                                  uint32_t startFrameCount = 0u,
                                  const uint32_t *hubps = nullptr,
                                  uint32_t nHubps = 0u) {
    if (dupBoToDrop) *dupBoToDrop = 0ull;
    if (dupVmMapped) *dupVmMapped = false;
    if (!pipe_flip_can_commit(slot, newBo)) return false;

    const bool wasActive = slot.vramActive;
    const bool isSameBo = (slot.vramActive && slot.activeBo == newBo);
    const uint64_t displacedMc = isSameBo ? 0ull : (slot.activeBo != 0ull ? slot.activeMc : fallbackMc);
    if (isSameBo) {
        if (dupBoToDrop) *dupBoToDrop = newBo;
        if (dupVmMapped) *dupVmMapped = slot.activeVmMapped;
        slot.activeMc       = newMc;
        slot.activeVmMapped = newVmMapped;
    } else {
        if (slot.activeBo != 0ull) {
            slot.retiring[slot.retireCount++] =
                RetiringBo{ slot.activeBo, slot.activeMc, nowNs, slot.activeVmMapped };
        }
        slot.activeBo       = newBo;
        slot.activeMc       = newMc;
        slot.activeVmMapped = newVmMapped;
        slot.vramActive     = true;
        slot.restoringFb    = false;
    }
    slot.fallbackMc = fallbackMc;
    if (fallbackPitchPx != 0u) slot.fallbackPitchPx = fallbackPitchPx;
    // Preserve the initial console format across chained dynamic format switches.
    if ((!wasActive || slot.fallbackFmt == 0u) && fallbackFmt != 0u) {
        slot.fallbackFmt = fallbackFmt;
    }
    if (hubps != nullptr && nHubps >= 1u) {
        const uint32_t n = (nHubps > kMaxSlotHubps) ? kMaxSlotHubps : nHubps;
        slot.nHubps = n;
        for (uint32_t i = 0u; i < n; ++i) slot.hubps[i] = hubps[i];
        for (uint32_t i = n; i < kMaxSlotHubps; ++i) slot.hubps[i] = 0u;
        slot.hubp = slot.hubps[0];
    } else {
        slot.nHubps   = 1u;
        slot.hubps[0] = hubp;
        for (uint32_t i = 1u; i < kMaxSlotHubps; ++i) slot.hubps[i] = 0u;
        slot.hubp     = hubp;
    }
    slot.otg            = otg;
    slot.dispIdx        = dispIdx;
    slot.flipPending    = true;
    slot.pendingTxn     = txn;
    slot.pendingMc      = newMc;
    slot.pendingStartNs = nowNs;
    slot.pendingTxns[slot.pendingTxnCount++] = PendingFlipTxn{
        txn, newMc, displacedMc, nowNs, startFrameCount, isSameBo, hasStartFrame, false
    };
    return true;
}

inline bool pipe_flip_note_held_busy(PipeFlipSlot &slot,
                                     uint64_t txn,
                                     uint64_t nowNs,
                                     bool hasStartFrame,
                                     uint32_t startFrameCount) {
    if (!slot.vramActive || !hasStartFrame || txn == 0ull ||
        slot.pendingTxnCount >= kMaxPendingTxns) {
        return false;
    }
    slot.pendingTxns[slot.pendingTxnCount++] = PendingFlipTxn{
        txn, slot.activeMc, 0ull, nowNs, startFrameCount, false, true, true
    };
    slot.flipPending    = true;
    slot.pendingTxn     = txn;
    slot.pendingStartNs = nowNs;
    return true;
}

inline bool pipe_flip_begin_restore(PipeFlipSlot &slot,
                                    uint64_t fallbackMc,
                                    uint64_t txn,
                                    uint64_t nowNs,
                                    bool hasStartFrame = false,
                                    uint32_t startFrameCount = 0u) {
    if (slot.activeBo != 0ull && slot.retireCount >= kMaxRetiringBos) {
        return false;
    }
    if (txn != 0ull && slot.pendingTxnCount >= kMaxPendingTxns) {
        return false;
    }
    const uint64_t displacedMc = (slot.activeBo != 0ull) ? slot.activeMc : 0ull;
    if (slot.activeBo != 0ull) {
        slot.retiring[slot.retireCount++] =
            RetiringBo{ slot.activeBo, slot.activeMc, nowNs, slot.activeVmMapped };
    }
    slot.activeBo       = 0ull;
    slot.activeMc       = 0ull;
    slot.activeVmMapped = false;
    slot.vramActive     = false;
    slot.restoringFb    = true;
    slot.fallbackMc     = fallbackMc;
    slot.pendingMc      = fallbackMc;
    if (txn != 0ull) {
        slot.pendingTxns[slot.pendingTxnCount++] = PendingFlipTxn{
            txn, fallbackMc, displacedMc, nowNs, startFrameCount, false, hasStartFrame, false
        };
        slot.flipPending    = true;
        slot.pendingTxn     = txn;
        slot.pendingStartNs = nowNs;
    } else if (slot.pendingTxnCount == 0u) {
        slot.flipPending    = false;
        slot.pendingTxn     = 0ull;
        slot.pendingStartNs = 0ull;
    }
    return true;
}

inline uint64_t pipe_flip_is_complete(PipeFlipSlot &slot,
                                      uint64_t txn,
                                      bool armed,
                                      bool hung,
                                      bool transitionBusy,
                                      bool pollOk,
                                      bool hwLatched,
                                      uint64_t earliestMc,
                                      uint64_t nowNs,
                                      ReleaseBatch &rel,
                                      bool *outTimedOut = nullptr,
                                      uint32_t *outQuarantined = nullptr,
                                      bool hasCurFrame = false,
                                      uint32_t curFrameCount = 0u,
                                      const uint64_t *earliestMcs = nullptr,
                                      uint32_t nEarliest = 0u) {
    if (!armed || hung) {
        pipe_flip_poll_retire(slot, pollOk, hwLatched, earliestMc, nowNs,
                              /*forceRelease=*/true, /*leak=*/hung, rel, outTimedOut, outQuarantined,
                              hasCurFrame, curFrameCount, earliestMcs, nEarliest);
        return 1ull;
    }
    pipe_flip_poll_retire(slot, pollOk, hwLatched, earliestMc, nowNs,
                          /*forceRelease=*/false, /*leak=*/false, rel, outTimedOut, outQuarantined,
                          hasCurFrame, curFrameCount, earliestMcs, nEarliest);
    if (transitionBusy) {
        pipe_flip_clear_pending(slot);
        return 1ull;
    }
    if (!slot.flipPending) {
        return 1ull;
    }
    if (txn == 0ull) {
        return 0ull;
    }
    if (slot.pendingTxnCount > 0u) {
        for (uint32_t i = 0u; i < slot.pendingTxnCount && i < kMaxPendingTxns; ++i) {
            if (slot.pendingTxns[i].txn == txn) {
                return 0ull;
            }
        }
        return 1ull;
    }
    if (slot.pendingTxn != 0ull && slot.pendingTxn != txn) {
        return 1ull;
    }
    return 0ull;
}

// Inspect all PipeFlipSlots to determine whether `boToken` is currently being
// scanned out by any HUBP (primary or secondary). Returns:
//  - kScanoutBoRetiring: HUBP is flipping away from `boToken` (safe to wait on VBL/EARLIEST_INUSE)
//  - kScanoutBoStationaryActive: `boToken` is activeBo with no flip away (never deadlock-wait)
//  - kScanoutBoIdle: `boToken` is not referenced by any active/retiring/quarantined scanout slot.
inline ScanoutBoQuery pipe_flip_bo_scanout_state(const PipeFlipTable &ft, uint64_t boToken) {
    ScanoutBoQuery q {};
    if (boToken == 0ull) return q;

    bool foundStationary = false;
    ScanoutBoQuery stationaryQ {};
    for (uint32_t i = 0u; i < kMaxPipes; ++i) {
        const PipeFlipSlot &sl = ft.s[i];
        if (sl.vramActive && sl.activeBo == boToken) {
            if (sl.flipPending && sl.pendingMc != 0ull && sl.pendingMc != sl.activeMc) {
                q.state      = kScanoutBoRetiring;
                q.slotIdx    = i;
                q.nHubps     = pipe_slot_hubps(sl, q.hubps);
                q.hubp       = q.hubps[0];
                q.otg        = sl.otg;
                q.dispIdx    = sl.dispIdx;
                q.boMc       = sl.activeMc;
                q.expectedMc = sl.pendingMc;
                return q;
            }
            if (!foundStationary) {
                foundStationary        = true;
                stationaryQ.state      = kScanoutBoStationaryActive;
                stationaryQ.slotIdx    = i;
                stationaryQ.nHubps     = pipe_slot_hubps(sl, stationaryQ.hubps);
                stationaryQ.hubp       = stationaryQ.hubps[0];
                stationaryQ.otg        = sl.otg;
                stationaryQ.dispIdx    = sl.dispIdx;
                stationaryQ.boMc       = sl.activeMc;
                stationaryQ.expectedMc = sl.activeMc;
            }
            continue;
        }
        for (uint32_t j = 0u; j < sl.retireCount && j < kMaxRetiringBos; ++j) {
            if (sl.retiring[j].boToken == boToken) {
                q.state      = kScanoutBoRetiring;
                q.slotIdx    = i;
                q.nHubps     = pipe_slot_hubps(sl, q.hubps);
                q.hubp       = q.hubps[0];
                q.otg        = sl.otg;
                q.dispIdx    = sl.dispIdx;
                q.boMc       = sl.retiring[j].mc;
                q.expectedMc = (sl.pendingMc != 0ull) ? sl.pendingMc
                               : (sl.activeMc != 0ull ? sl.activeMc : sl.fallbackMc);
                return q;
            }
        }
        for (uint32_t j = 0u; j < sl.quarantineCount && j < kMaxQuarantinedBos; ++j) {
            if (sl.quarantine[j].boToken == boToken) {
                q.state      = kScanoutBoRetiring;
                q.slotIdx    = i;
                q.nHubps     = pipe_slot_hubps(sl, q.hubps);
                q.hubp       = q.hubps[0];
                q.otg        = sl.otg;
                q.dispIdx    = sl.dispIdx;
                q.boMc       = sl.quarantine[j].mc;
                q.expectedMc = (sl.pendingMc != 0ull) ? sl.pendingMc
                               : (sl.activeMc != 0ull ? sl.activeMc : sl.fallbackMc);
                return q;
            }
        }
    }
    return foundStationary ? stationaryQ : q;
}

constexpr bool scanout_bo_hw_off_surface(bool pollOk, uint64_t boMc, uint64_t earliestMc) {
    return pollOk && boMc != 0ull && earliestMc != 0ull && earliestMc != boMc;
}

inline bool scanout_bo_hw_off_surface_multi(bool pollOk, uint64_t boMc,
                                            const uint64_t *earliestMcs, uint32_t nEarliest) {
    if (!pollOk || boMc == 0ull || !earliestMcs || nEarliest == 0u) return false;
    for (uint32_t i = 0u; i < nEarliest; ++i) {
        if (earliestMcs[i] == 0ull || earliestMcs[i] == boMc) return false;
    }
    return true;
}

} // namespace rdna4disp
