// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GFX12 / GCVM UTCL2 IH fault packet decoding, GCVM_L2_PROTECTION_FAULT_STATUS
// MMIO field extraction, single-VMID quarantine policy, per-ring non-fatal
// recovery decisions, and drained VMID reclaim tracking.

#pragma once

#include <stdint.h>

namespace rdna4utcl2 {

// OSSSYS v7.0 / SOC21 IH client & source IDs for VM / UTCL2 protection faults.
constexpr uint32_t kIhSrcVmFault       = 0u;
constexpr uint32_t kIhClientGfx        = 0x0Au;
constexpr uint32_t kIhClientVmc        = 0x12u;
constexpr uint32_t kIhClientUtcl2      = 0x1Bu;
constexpr uint32_t kIhClientVmc1       = 0x1Cu;

constexpr uint32_t kVmidSrcGfxHub      = 0u;
constexpr uint32_t kVmidSrcMmHub       = 1u;

// GFX12 UTCL2 IH src_data[1] bit positions.
constexpr uint32_t kSrcData1AddrHiMask = 0x0Fu;       // bits [3:0] = VA[47:44]
constexpr uint32_t kSrcData1RwBit      = 1u << 5;     // bit [5] = 0 read, 1 write
constexpr uint32_t kSrcData1RetryBit   = 1u << 7;     // bit [7] = retry fault

// GFX12 GCVM_L2_PROTECTION_FAULT_STATUS_LO32 / HI32 bit positions (gfx12).
constexpr uint32_t kFaultStatusHiFedMask       = 1u << 0;  // HI32[0]     = FED
constexpr uint32_t kFaultStatusLoWalkerShift   = 1u;       // LO32[3:1]   = WALKER_ERROR
constexpr uint32_t kFaultStatusLoWalkerMask    = 0x7u;
constexpr uint32_t kFaultStatusLoPermShift     = 4u;       // LO32[7:4]   = PERMISSION_FAULTS
constexpr uint32_t kFaultStatusLoPermMask      = 0xFu;
constexpr uint32_t kFaultStatusLoMapErrBit     = 1u << 8;  // LO32[8]     = MAPPING_ERROR
constexpr uint32_t kFaultStatusLoCidShift      = 9u;       // LO32[17:9]  = CID
constexpr uint32_t kFaultStatusLoCidMask       = 0x1FFu;
constexpr uint32_t kFaultStatusLoRwBit         = 1u << 18; // LO32[18]    = RW
constexpr uint32_t kFaultStatusLoVmidShift     = 20u;      // LO32[23:20] = VMID
constexpr uint32_t kFaultStatusLoVmidMask      = 0xFu;
constexpr uint32_t kFaultStatusLoUceBit        = 1u << 31; // LO32[31]    = UCE

constexpr uint32_t kMaxVmids           = 16u;
constexpr uint32_t kKernelVmid         = 0u;
constexpr uint32_t kFirstMesVmid       = 1u;
constexpr uint32_t kLastMesVmid        = 7u;
constexpr uint32_t kWsVmid             = 8u;
constexpr uint32_t kFirstUserVmid      = 8u;
constexpr uint32_t kFirstPooledUserVmid = 9u;
constexpr uint32_t kLastUserVmid       = 15u;
constexpr uint32_t kNoSlot             = 0xFFFFFFFFu;

// Hybrid GFX12 SQ-trap burst-storm threshold: while SQ trap handler is active,
// isolated recoverable MEM_VIOL faults are counted in a 1 s sliding window per VMID;
// exceeding kDefaultBurstStormThreshold faults triggers quarantine / isolation / escalation.
constexpr uint32_t kDefaultBurstStormThreshold = 64u;
constexpr uint64_t kBurstStormWindowNs         = 1000000000ull; // 1 s sliding window

// Decoded GFX12 UTCL2 / GCVM IH fault packet enriched with MMIO fault status.
struct Utcl2FaultPacket {
    bool     valid       { false };
    uint8_t  clientId    { 0u };
    uint8_t  srcId       { 0u };
    uint8_t  ringId      { 0u };
    uint8_t  vmid        { 0u };
    uint8_t  vmidSrc     { 0u };
    uint8_t  nodeId      { 0u };
    uint8_t  prot        { 0u }; // packed MMIO PERMISSION_FAULTS[3:0] | WALKER_ERROR[6:4] | MAPPING_ERROR[7]
    uint16_t subClientId { 0u }; // MMIO CID[8:0]
    uint16_t pasid       { 0u };
    bool     rw          { false }; // false = read, true = write
    bool     retry       { false };
    bool     fed         { false }; // HI32.FED fatal error detected
    bool     uce         { false }; // LO32.UCE uncorrectable error
    uint64_t timestamp      { 0ull };
    uint64_t addr           { 0ull };  // 48-bit page-aligned GPU VA
    uint32_t coalescedCount { 1u };    // IH-queue coalesced fault count (>= 1)
};

constexpr bool is_utcl2_fault_client(uint32_t clientId) {
    return clientId == kIhClientUtcl2 ||
           clientId == kIhClientGfx ||
           clientId == kIhClientVmc ||
           clientId == kIhClientVmc1;
}

constexpr bool is_mes_vmid(uint32_t vmid) {
    return vmid >= kFirstMesVmid && vmid <= kLastMesVmid;
}

constexpr bool is_user_vmid(uint32_t vmid) {
    return vmid >= kFirstUserVmid && vmid <= kLastUserVmid;
}

constexpr bool is_pooled_user_vmid(uint32_t vmid) {
    return vmid >= kFirstPooledUserVmid && vmid <= kLastUserVmid;
}

// Decode a UTCL2 / GCVM protection fault from parsed OSSSYS v7.0 IH entry fields.
// srcData[0] carries VA bits [43:12]; srcData[1] carries VA[47:44] in [3:0],
// rw in [5] (0x20), and retry in [7] (0x80). MMIO FED/prot/CID are merged via
// apply_mmio_fault_status() before clearing GCVM_L2_PROTECTION_FAULT_STATUS.
inline bool decode_ih_fault_fields(uint32_t clientId,
                                   uint32_t srcId,
                                   uint32_t ringId,
                                   uint32_t vmid,
                                   uint32_t vmidSrc,
                                   uint64_t timestamp,
                                   uint32_t pasid,
                                   uint32_t nodeId,
                                   const uint32_t srcData[4],
                                   Utcl2FaultPacket *out) {
    if (!out) return false;
    *out = Utcl2FaultPacket{};
    if (!srcData) return false;
    if (srcId != kIhSrcVmFault || !is_utcl2_fault_client(clientId) || vmid >= kMaxVmids) {
        return false;
    }

    const uint32_t d0 = srcData[0];
    const uint32_t d1 = srcData[1];
    const uint64_t va = (static_cast<uint64_t>(d0) << 12) |
                        (static_cast<uint64_t>(d1 & kSrcData1AddrHiMask) << 44);

    out->valid     = true;
    out->clientId  = static_cast<uint8_t>(clientId & 0xFFu);
    out->srcId     = static_cast<uint8_t>(srcId & 0xFFu);
    out->ringId    = static_cast<uint8_t>(ringId & 0xFFu);
    out->vmid      = static_cast<uint8_t>(vmid & 0x0Fu);
    out->vmidSrc   = static_cast<uint8_t>(vmidSrc & 0x01u);
    out->nodeId    = static_cast<uint8_t>(nodeId & 0xFFu);
    out->pasid     = static_cast<uint16_t>(pasid & 0xFFFFu);
    out->timestamp = timestamp;
    out->addr      = va;
    out->rw        = (d1 & kSrcData1RwBit) != 0u;
    out->retry     = (d1 & kSrcData1RetryBit) != 0u;
    return true;
}

// Merge GFX12 GCVM_L2_PROTECTION_FAULT_STATUS_LO32 and HI32 MMIO readback into
// a decoded IH fault packet BEFORE clearing the protection fault latch.
inline void apply_mmio_fault_status(Utcl2FaultPacket &pkt,
                                    uint32_t statusLo,
                                    uint32_t statusHi) {
    if (!pkt.valid) return;
    if (statusHi != 0xFFFFFFFFu && (statusHi & kFaultStatusHiFedMask) != 0u) {
        pkt.fed = true;
    }
    if (statusLo == 0u || statusLo == 0xFFFFFFFFu) return;

    const uint32_t mmioVmid = (statusLo >> kFaultStatusLoVmidShift) & kFaultStatusLoVmidMask;
    if (mmioVmid == pkt.vmid) {
        const uint32_t perm   = (statusLo >> kFaultStatusLoPermShift) & kFaultStatusLoPermMask;
        const uint32_t walker = (statusLo >> kFaultStatusLoWalkerShift) & kFaultStatusLoWalkerMask;
        const uint32_t mapErr = (statusLo & kFaultStatusLoMapErrBit) ? 1u : 0u;
        pkt.prot        = static_cast<uint8_t>(perm | (walker << 4) | (mapErr << 7));
        pkt.subClientId = static_cast<uint16_t>((statusLo >> kFaultStatusLoCidShift) & kFaultStatusLoCidMask);
        if ((statusLo & kFaultStatusLoRwBit) != 0u) {
            pkt.rw = true;
        }
        if ((statusLo & kFaultStatusLoUceBit) != 0u) {
            pkt.uce = true;
        }
    }
}

// Decode directly from a raw 8-dword OSSSYS v7.0 IH ring packet.
inline bool decode_ih_fault_raw(const uint32_t dw[8], Utcl2FaultPacket *out) {
    if (!out) return false;
    *out = Utcl2FaultPacket{};
    if (!dw) return false;

    const uint32_t clientId = dw[0] & 0xFFu;
    const uint32_t srcId    = (dw[0] >> 8) & 0xFFu;
    const uint32_t ringId   = (dw[0] >> 16) & 0xFFu;
    const uint32_t vmid     = (dw[0] >> 24) & 0x0Fu;
    const uint32_t vmidSrc  = (dw[0] >> 31) & 0x01u;
    const uint64_t ts       = static_cast<uint64_t>(dw[1]) |
                              (static_cast<uint64_t>(dw[2] & 0xFFFFu) << 32);
    const uint32_t pasid    = dw[3] & 0xFFFFu;
    const uint32_t nodeId   = (dw[3] >> 16) & 0xFFu;
    const uint32_t srcData[4] = { dw[4], dw[5], dw[6], dw[7] };

    return decode_ih_fault_fields(clientId, srcId, ringId, vmid, vmidSrc,
                                  ts, pasid, nodeId, srcData, out);
}

enum class FaultAction : uint32_t {
    Ignore                = 0u,
    QuarantineVmidOnly    = 1u,
    QuarantineAndResetGfx = 2u,
    QuarantineAndResetKcq = 3u,
    EscalateFullHang      = 4u,
    IsolateMesUmq         = 5u,
    TrapContinue          = 6u,
};

enum class EscalationReason : uint32_t {
    None                    = 0u,
    KernelVmid0             = 1u,
    FatalErrorDetected      = 2u,
    ReservedMesVmid         = 3u,
    WindowServerFault       = 4u,
    RecoveryBudgetExhausted = 5u,
    MesUnavailable          = 6u,
    BurstStormThreshold     = 7u,
};

struct FaultContext {
    bool     ownerFound          { false };
    bool     ownerIsWs           { false };
    bool     mesUmqOwnerFound    { false };
    bool     alreadyQuarantined  { false };
    bool     gfxRingStalled      { false };
    bool     kcqRingStalled      { false };
    bool     mesAvailable        { false };
    uint64_t gfxRecoveryAttempts { 0ull };
    uint64_t kcqRecoveryAttempts { 0ull };
    uint64_t maxRecoveries       { 3ull };
    bool     sqTrapActive        { false };
    uint32_t recentTrapFaults    { 0u };
    uint32_t burstStormThreshold { kDefaultBurstStormThreshold };
};

struct FaultDecision {
    FaultAction      action              { FaultAction::Ignore };
    EscalationReason escalationReason    { EscalationReason::None };
    bool             parkVmidRoot        { false };
    bool             markSessionFaulted  { false };
    bool             clearVmFaultRegs    { false };
    bool             recordTrapTelemetry { false };
};

// Decide single-VMID quarantine vs targeted ring reset vs MES UMQ isolation vs
// SQ-trap continuation (burst-storm gated) vs fail-closed hang.
//
// Invariants:
// - FED/UCE hardware errors, kernel VMID 0, and unowned MES VMIDs 1..7 ALWAYS
//   escalate immediately to full recovery even when sqTrapActive == true.
// - When sqTrapActive == false (garnet-sq-trap=0), legacy 1st-fault isolation
//   applies identically to pre-0.4.0 behavior.
// - When sqTrapActive == true and rings are healthy, recoverable MEM_VIOL faults
//   on owned MES UMQ VMIDs 1..7, WindowServer VMID 8, and pooled VMIDs 9..15
//   return TrapContinue (clear regs + record telemetry) while recentTrapFaults <
//   burstStormThreshold, and quarantine / isolate / escalate once the burst-storm
//   threshold is reached.
constexpr FaultDecision decide_fault_action(const Utcl2FaultPacket &pkt,
                                            const FaultContext &ctx) {
    FaultDecision d {};
    if (!pkt.valid) return d;

    if (pkt.fed || pkt.uce) {
        d.action = FaultAction::EscalateFullHang;
        d.escalationReason = EscalationReason::FatalErrorDetected;
        d.clearVmFaultRegs = true;
        return d;
    }

    if (pkt.vmid == kKernelVmid) {
        d.action = FaultAction::EscalateFullHang;
        d.escalationReason = EscalationReason::KernelVmid0;
        d.clearVmFaultRegs = true;
        return d;
    }

    const uint32_t burstThresh =
        (ctx.burstStormThreshold != 0u) ? ctx.burstStormThreshold : kDefaultBurstStormThreshold;
    const bool trapBurstExceeded = ctx.sqTrapActive && (ctx.recentTrapFaults >= burstThresh);
    const bool trapRecoverable   = ctx.sqTrapActive &&
                                   !ctx.gfxRingStalled && !ctx.kcqRingStalled &&
                                   !ctx.alreadyQuarantined && !trapBurstExceeded;

    if (!is_user_vmid(pkt.vmid)) {
        if (is_mes_vmid(pkt.vmid) && ctx.mesUmqOwnerFound && !ctx.ownerIsWs) {
            if (ctx.alreadyQuarantined) {
                d.action = FaultAction::Ignore;
                d.clearVmFaultRegs = true;
                return d;
            }
            if (trapRecoverable) {
                d.action = FaultAction::TrapContinue;
                d.clearVmFaultRegs = true;
                d.recordTrapTelemetry = true;
                return d;
            }
            d.action = FaultAction::IsolateMesUmq;
            d.escalationReason = trapBurstExceeded ? EscalationReason::BurstStormThreshold
                                                   : EscalationReason::None;
            d.parkVmidRoot = false;
            d.markSessionFaulted = true;
            d.clearVmFaultRegs = true;
            return d;
        }
        d.action = FaultAction::EscalateFullHang;
        d.escalationReason = EscalationReason::ReservedMesVmid;
        d.clearVmFaultRegs = true;
        return d;
    }

    // WindowServer (VMID 8): under SQ trap handler, isolated recoverable MEM_VIOL
    // faults continue cleanly instead of hanging the desktop; burst-storm faults,
    // stalled rings, or legacy mode (garnet-sq-trap=0) escalate fail-closed so WS
    // is never parked in an un-reclaimable state.
    if (ctx.ownerIsWs || pkt.vmid == kWsVmid) {
        if (trapRecoverable) {
            d.action = FaultAction::TrapContinue;
            d.clearVmFaultRegs = true;
            d.recordTrapTelemetry = true;
            return d;
        }
        d.action = FaultAction::EscalateFullHang;
        d.escalationReason = trapBurstExceeded ? EscalationReason::BurstStormThreshold
                                               : EscalationReason::WindowServerFault;
        d.markSessionFaulted = ctx.ownerFound;
        d.clearVmFaultRegs = true;
        return d;
    }

    // Pooled client VMID (9..15). If neither ring stalled, either continue under
    // SQ trap (below burst-storm threshold) or quarantine only this VMID.
    if (!ctx.gfxRingStalled && !ctx.kcqRingStalled) {
        if (ctx.alreadyQuarantined) {
            d.action = FaultAction::Ignore;
            d.clearVmFaultRegs = true;
            return d;
        }
        if (trapRecoverable) {
            d.action = FaultAction::TrapContinue;
            d.clearVmFaultRegs = true;
            d.recordTrapTelemetry = true;
            return d;
        }
        d.action = FaultAction::QuarantineVmidOnly;
        d.escalationReason = trapBurstExceeded ? EscalationReason::BurstStormThreshold
                                               : EscalationReason::None;
        d.parkVmidRoot = true;
        d.markSessionFaulted = ctx.ownerFound;
        d.clearVmFaultRegs = true;
        return d;
    }

    if (!ctx.mesAvailable) {
        d.action = FaultAction::EscalateFullHang;
        d.escalationReason = EscalationReason::MesUnavailable;
        d.parkVmidRoot = true;
        d.markSessionFaulted = ctx.ownerFound;
        d.clearVmFaultRegs = true;
        return d;
    }

    if (ctx.kcqRingStalled) {
        if (ctx.kcqRecoveryAttempts >= ctx.maxRecoveries) {
            d.action = FaultAction::EscalateFullHang;
            d.escalationReason = EscalationReason::RecoveryBudgetExhausted;
            d.parkVmidRoot = true;
            d.markSessionFaulted = ctx.ownerFound;
            d.clearVmFaultRegs = true;
            return d;
        }
        d.action = FaultAction::QuarantineAndResetKcq;
        d.parkVmidRoot = true;
        d.markSessionFaulted = ctx.ownerFound;
        d.clearVmFaultRegs = true;
        return d;
    }

    // GFX ring stalled.
    if (ctx.gfxRecoveryAttempts >= ctx.maxRecoveries) {
        d.action = FaultAction::EscalateFullHang;
        d.escalationReason = EscalationReason::RecoveryBudgetExhausted;
        d.parkVmidRoot = true;
        d.markSessionFaulted = ctx.ownerFound;
        d.clearVmFaultRegs = true;
        return d;
    }
    d.action = FaultAction::QuarantineAndResetGfx;
    d.parkVmidRoot = true;
    d.markSessionFaulted = ctx.ownerFound;
    d.clearVmFaultRegs = true;
    return d;
}

enum class VmidQuarantineState : uint8_t {
    Healthy     = 0u,
    Quarantined = 1u,
};

struct VmidQuarantineEntry {
    VmidQuarantineState state { VmidQuarantineState::Healthy };
    uint8_t  lastProt         { 0u };
    uint8_t  lastClientId     { 0u };
    bool     lastRw           { false };
    uint16_t lastPasid        { 0u };
    uint16_t _pad             { 0u };
    uint32_t ownerSlot        { kNoSlot };
    uint32_t ownerSessionId   { 0u };
    uint64_t faultCount       { 0ull };
    uint64_t lastFaultAddr    { 0ull };
    uint64_t drainGfxSeq       { 0ull };
    uint64_t drainKcqSeq       { 0ull };
    uint64_t quarantinedAtNs   { 0ull };
    uint64_t trapFaultCount    { 0ull };
    uint64_t burstWindowStartNs { 0ull };
    uint32_t burstWindowCount  { 0u };
    uint32_t _pad2             { 0u };
};

// Bounded per-VMID quarantine & SQ-trap burst-storm tracker (caller holds gVmidLock).
struct VmidQuarantineTable {
    VmidQuarantineEntry entries[kMaxVmids] {};
    uint64_t totalFaults      { 0ull };
    uint64_t totalTrapFaults  { 0ull };
    uint64_t totalQuarantines { 0ull };
    uint64_t totalReclaims    { 0ull };
    uint64_t totalEscalations { 0ull };

    void reset() {
        for (uint32_t i = 0u; i < kMaxVmids; ++i) {
            entries[i] = VmidQuarantineEntry{};
        }
        totalFaults = 0ull;
        totalTrapFaults = 0ull;
        totalQuarantines = 0ull;
        totalReclaims = 0ull;
        totalEscalations = 0ull;
    }

    // Record recoverable SQ-trap MEM_VIOL fault(s) in the per-VMID sliding window
    // across non-kernel VMIDs 1..15. Fail-closed on clock regression (preserves
    // current burst count rather than resetting). Returns updated window count.
    uint32_t note_trap_fault(uint32_t vmid,
                             const Utcl2FaultPacket &pkt,
                             uint64_t nowNs,
                             uint32_t count = 1u,
                             uint64_t windowNs = kBurstStormWindowNs) {
        if (vmid == kKernelVmid || vmid >= kMaxVmids) return 0u;
        const uint32_t add = (count == 0u) ? 1u : count;
        VmidQuarantineEntry &e = entries[vmid];
        const bool expired = (e.burstWindowStartNs != 0ull) &&
                             (nowNs >= e.burstWindowStartNs) &&
                             ((nowNs - e.burstWindowStartNs) >= windowNs);
        if (e.burstWindowStartNs == 0ull || expired) {
            e.burstWindowStartNs = nowNs;
            e.burstWindowCount   = add;
        } else {
            e.burstWindowCount = (e.burstWindowCount > (0xFFFFFFFFu - add))
                                     ? 0xFFFFFFFFu
                                     : (e.burstWindowCount + add);
        }
        e.lastProt      = pkt.prot;
        e.lastClientId  = pkt.clientId;
        e.lastRw        = pkt.rw;
        e.lastPasid     = pkt.pasid;
        e.lastFaultAddr = pkt.addr;
        e.trapFaultCount += add;
        e.faultCount     += add;
        totalTrapFaults  += add;
        totalFaults      += add;
        return e.burstWindowCount;
    }

    bool is_quarantined(uint32_t vmid) const {
        return vmid < kMaxVmids && entries[vmid].state == VmidQuarantineState::Quarantined;
    }

    // Quarantine a single pooled client VMID (9..15) with drain watermarks for safe reclaim.
    bool mark_quarantined(uint32_t vmid,
                          uint32_t ownerSlot,
                          uint32_t ownerSessionId,
                          const Utcl2FaultPacket &pkt,
                          uint64_t drainGfxSeq,
                          uint64_t drainKcqSeq,
                          uint64_t nowNs) {
        if (!is_pooled_user_vmid(vmid)) return false;
        VmidQuarantineEntry &e = entries[vmid];
        const bool newlyQuarantined = (e.state != VmidQuarantineState::Quarantined);
        e.state           = VmidQuarantineState::Quarantined;
        e.lastProt        = pkt.prot;
        e.lastClientId    = pkt.clientId;
        e.lastRw          = pkt.rw;
        e.lastPasid       = pkt.pasid;
        e.ownerSlot       = ownerSlot;
        e.ownerSessionId  = ownerSessionId;
        e.lastFaultAddr   = pkt.addr;
        e.faultCount     += 1ull;
        if (drainGfxSeq > e.drainGfxSeq) e.drainGfxSeq = drainGfxSeq;
        if (drainKcqSeq > e.drainKcqSeq) e.drainKcqSeq = drainKcqSeq;
        if (newlyQuarantined) {
            e.quarantinedAtNs = nowNs;
            totalQuarantines += 1ull;
        }
        totalFaults += 1ull;
        return newlyQuarantined;
    }

    void note_escalation() {
        totalFaults += 1ull;
        totalEscalations += 1ull;
    }

    bool can_reclaim(uint32_t vmid,
                     uint64_t gfxRetired,
                     uint64_t kcqRetired,
                     bool sessionUnbound) const {
        if (!is_pooled_user_vmid(vmid)) return false;
        const VmidQuarantineEntry &e = entries[vmid];
        if (e.state != VmidQuarantineState::Quarantined) return false;
        if (!sessionUnbound) return false;
        return gfxRetired >= e.drainGfxSeq && kcqRetired >= e.drainKcqSeq;
    }

    bool reclaim(uint32_t vmid,
                 uint64_t gfxRetired,
                 uint64_t kcqRetired,
                 bool sessionUnbound) {
        if (!can_reclaim(vmid, gfxRetired, kcqRetired, sessionUnbound)) return false;
        entries[vmid] = VmidQuarantineEntry{};
        totalReclaims += 1ull;
        return true;
    }
};

} // namespace rdna4utcl2
