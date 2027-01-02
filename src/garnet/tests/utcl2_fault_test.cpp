// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#include "amd/utcl2_fault_pure.h"
#include "amd/rdna4_vmid_pool.h"

#include <cstdint>
#include <cstdio>

namespace {

int gChecks = 0;
int gFail   = 0;

void expect(bool cond, const char *msg) {
    ++gChecks;
    if (!cond) {
        ++gFail;
        std::printf("FAIL: %s\n", msg);
    }
}

void make_raw_iv(uint32_t dw[8],
                 uint32_t clientId,
                 uint32_t srcId,
                 uint32_t ringId,
                 uint32_t vmid,
                 uint32_t vmidSrc,
                 uint64_t ts,
                 uint32_t pasid,
                 uint32_t nodeId,
                 uint64_t faultAddr,
                 bool retryBit7,
                 bool rwBit5,
                 uint32_t extraSrcData1Bits = 0u) {
    dw[0] = (clientId & 0xFFu) |
            ((srcId & 0xFFu) << 8) |
            ((ringId & 0xFFu) << 16) |
            ((vmid & 0x0Fu) << 24) |
            ((vmidSrc & 0x01u) << 31);
    dw[1] = static_cast<uint32_t>(ts & 0xFFFFFFFFull);
    dw[2] = static_cast<uint32_t>((ts >> 32) & 0xFFFFull);
    dw[3] = (pasid & 0xFFFFu) | ((nodeId & 0xFFu) << 16);
    dw[4] = static_cast<uint32_t>((faultAddr >> 12) & 0xFFFFFFFFull);
    dw[5] = static_cast<uint32_t>((faultAddr >> 44) & 0x0Fu) |
            (rwBit5 ? rdna4utcl2::kSrcData1RwBit : 0u) |
            (retryBit7 ? rdna4utcl2::kSrcData1RetryBit : 0u) |
            extraSrcData1Bits;
    dw[6] = 0u;
    dw[7] = 0u;
}

uint32_t make_fault_status_lo(uint32_t vmid,
                              uint32_t perm,
                              uint32_t walker,
                              bool mapErr,
                              uint32_t cid,
                              bool rw,
                              bool uce) {
    return ((walker & 0x7u) << 1) |
           ((perm & 0xFu) << 4) |
           (mapErr ? (1u << 8) : 0u) |
           ((cid & 0x1FFu) << 9) |
           (rw ? (1u << 18) : 0u) |
           ((vmid & 0xFu) << 20) |
           (uce ? (1u << 31) : 0u);
}

void test_packet_decode_retry_bit7_and_mmio_status() {
    uint32_t dw[8] {};
    const uint64_t va = 0x0000ABC123456000ull;
    const uint64_t ts = 0x0000123456789ABCull;

    // GFX12 retry is bit 7 (0x80); bit 4 (0x10) must NOT set retry.
    make_raw_iv(dw, rdna4utcl2::kIhClientUtcl2, rdna4utcl2::kIhSrcVmFault,
                2u, 11u, rdna4utcl2::kVmidSrcGfxHub, ts, 0x4210u, 3u,
                va, /*retryBit7=*/false, /*rwBit5=*/true, /*extra=*/(1u << 4));
    rdna4utcl2::Utcl2FaultPacket pkt {};
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "valid UTCL2 IH packet decodes");
    expect(pkt.valid && !pkt.retry && pkt.rw, "bit 4 does not set retry; bit 5 sets rw");

    make_raw_iv(dw, rdna4utcl2::kIhClientUtcl2, rdna4utcl2::kIhSrcVmFault,
                2u, 11u, rdna4utcl2::kVmidSrcGfxHub, ts, 0x4210u, 3u,
                va, /*retryBit7=*/true, /*rwBit5=*/true);
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "retry bit 7 UTCL2 IH packet decodes");
    expect(pkt.clientId == rdna4utcl2::kIhClientUtcl2, "client_id decoded");
    expect(pkt.srcId == rdna4utcl2::kIhSrcVmFault, "src_id decoded");
    expect(pkt.ringId == 2u, "ring_id decoded");
    expect(pkt.vmid == 11u, "vmid decoded");
    expect(pkt.vmidSrc == rdna4utcl2::kVmidSrcGfxHub, "vmid_src decoded");
    expect(pkt.timestamp == ts, "48-bit timestamp decoded");
    expect(pkt.pasid == 0x4210u, "pasid decoded");
    expect(pkt.nodeId == 3u, "node_id decoded");
    expect(pkt.addr == va, "48-bit page-aligned fault VA decoded");
    expect(pkt.retry && pkt.rw && !pkt.fed && !pkt.uce, "bit 7 sets retry; fed/uce initially false");

    // Merge MMIO GCVM_L2_PROTECTION_FAULT_STATUS_LO32/HI32.
    const uint32_t stLo = make_fault_status_lo(11u, 0x9u, 0x3u, true, 0x12Au, true, false);
    rdna4utcl2::apply_mmio_fault_status(pkt, stLo, 0u);
    expect(pkt.prot == static_cast<uint8_t>(0x9u | (0x3u << 4) | (1u << 7)),
           "MMIO PERMISSION_FAULTS/WALKER_ERROR/MAPPING_ERROR merged into prot");
    expect(pkt.subClientId == 0x12Au, "MMIO 9-bit CID merged");
    expect(!pkt.fed && !pkt.uce, "zero HI32.FED and LO32.UCE keep fed/uce false");

    // MMIO 0xFFFFFFFF bus error readback must not falsely trigger FED or overwrite prot.
    const uint8_t prevProt = pkt.prot;
    rdna4utcl2::apply_mmio_fault_status(pkt, 0xFFFFFFFFu, 0xFFFFFFFFu);
    expect(!pkt.fed && !pkt.uce && pkt.prot == prevProt, "0xFFFFFFFF MMIO read ignored safely");

    // MMIO HI32 bit 0 (FED) triggers hardware fatal error flag.
    rdna4utcl2::apply_mmio_fault_status(pkt, stLo, rdna4utcl2::kFaultStatusHiFedMask);
    expect(pkt.fed, "MMIO GCVM_L2_PROTECTION_FAULT_STATUS_HI32.FED sets pkt.fed");

    // MMIO LO32 bit 31 (UCE) triggers uncorrectable error flag.
    rdna4utcl2::Utcl2FaultPacket ucePkt {};
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &ucePkt), "UCE test packet decodes");
    const uint32_t uceLo = make_fault_status_lo(11u, 0x1u, 0u, false, 0x5u, false, true);
    rdna4utcl2::apply_mmio_fault_status(ucePkt, uceLo, 0u);
    expect(ucePkt.uce, "MMIO GCVM_L2_PROTECTION_FAULT_STATUS_LO32.UCE sets pkt.uce");

    // Non-zero src_id or non-VM client must fail closed.
    make_raw_iv(dw, rdna4utcl2::kIhClientUtcl2, 181u, 0u, 9u, 0u, 0ull, 0u, 0u, va, false, false);
    expect(!rdna4utcl2::decode_ih_fault_raw(dw, &pkt) && !pkt.valid, "non-fault src_id rejected");

    make_raw_iv(dw, 0x14u, 0u, 0u, 9u, 0u, 0ull, 0u, 0u, va, false, false);
    expect(!rdna4utcl2::decode_ih_fault_raw(dw, &pkt) && !pkt.valid, "DCE client rejected");

    expect(!rdna4utcl2::decode_ih_fault_raw(nullptr, &pkt), "null raw packet rejected");
    expect(!rdna4utcl2::decode_ih_fault_raw(dw, nullptr), "null output rejected");
}

void test_single_vmid_quarantine_vs_ws_and_vmid0_escalation() {
    uint32_t dw[8] {};
    rdna4utcl2::Utcl2FaultPacket pkt {};

    // 1. Pooled client VMID 10 fault with healthy rings -> quarantine ONLY VMID 10.
    make_raw_iv(dw, rdna4utcl2::kIhClientGfx, 0u, 0u, 10u, 0u, 100ull, 77u, 0u,
                0x0000001000004000ull, false, true);
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "client VMID 10 packet decodes");

    rdna4utcl2::FaultContext ctx {};
    ctx.ownerFound   = true;
    ctx.mesAvailable = true;
    auto d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::QuarantineVmidOnly, "healthy rings isolate single VMID without reset");
    expect(d.parkVmidRoot && d.markSessionFaulted && d.clearVmFaultRegs, "quarantine parks root, faults session, clears regs");

    // Duplicate fault on already-quarantined VMID with healthy rings is ignored after clearing regs.
    ctx.alreadyQuarantined = true;
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::Ignore && d.clearVmFaultRegs, "duplicate fault on quarantined VMID ignored");

    // 2. Stalled GFX ring on client VMID 10 -> targeted KGQ reset.
    ctx.alreadyQuarantined = false;
    ctx.gfxRingStalled = true;
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::QuarantineAndResetGfx, "stalled GFX ring triggers targeted KGQ reset");

    // 3. Stalled KCQ ring on client VMID 10 -> targeted KCQ reset.
    ctx.gfxRingStalled = false;
    ctx.kcqRingStalled = true;
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::QuarantineAndResetKcq, "stalled KCQ ring triggers targeted KCQ reset");

    // 4. Exhausted recovery budget fails closed to full hang.
    ctx.kcqRecoveryAttempts = 3ull;
    ctx.maxRecoveries = 3ull;
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::EscalateFullHang &&
               d.escalationReason == rdna4utcl2::EscalationReason::RecoveryBudgetExhausted,
           "exhausted recovery budget escalates fail-closed");

    // 5. WindowServer (VMID 8) fault with NON-STALLING rings MUST escalate fail-closed
    //    before QuarantineVmidOnly so WS is never permanently parked & un-reclaimable.
    make_raw_iv(dw, rdna4utcl2::kIhClientUtcl2, 0u, 0u, rdna4utcl2::kWsVmid, 0u, 150ull, 1u, 0u,
                0x0000002000008000ull, false, true);
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "VMID 8 WS packet decodes");
    ctx = rdna4utcl2::FaultContext{};
    ctx.ownerFound   = true;
    ctx.ownerIsWs    = true;
    ctx.mesAvailable = true;
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::EscalateFullHang &&
               d.escalationReason == rdna4utcl2::EscalationReason::WindowServerFault &&
               !d.parkVmidRoot,
           "non-stalling WindowServer VMID 8 fault escalates fail-closed instead of parking");

    // Even if ownerIsWs wasn't looked up, static VMID 8 escalates fail-closed.
    ctx.ownerIsWs = false;
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::EscalateFullHang &&
               d.escalationReason == rdna4utcl2::EscalationReason::WindowServerFault,
           "static VMID 8 always escalates fail-closed");

    // 6. VMID 0 (kernel fault) ALWAYS escalates immediately.
    make_raw_iv(dw, rdna4utcl2::kIhClientUtcl2, 0u, 0u, 0u, 0u, 200ull, 0u, 0u,
                0x0000000000200000ull, false, false);
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "VMID 0 fault packet decodes");
    ctx = rdna4utcl2::FaultContext{};
    ctx.mesAvailable = true;
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::EscalateFullHang &&
               d.escalationReason == rdna4utcl2::EscalationReason::KernelVmid0,
           "VMID 0 kernel fault always escalates to full recovery");

    // 7. MES-reserved VMID 3 with no owning UMQ session fails closed.
    make_raw_iv(dw, rdna4utcl2::kIhClientVmc, 0u, 0u, 3u, 1u, 300ull, 0u, 0u,
                0x0000000000400000ull, false, false);
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "reserved VMID 3 packet decodes");
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::EscalateFullHang &&
               d.escalationReason == rdna4utcl2::EscalationReason::ReservedMesVmid,
           "unowned MES-reserved VMID escalates fail-closed");

    // 7b. Owned non-WS MES UMQ fault on VMID 1..7 isolates ONLY that UMQ session without parking VMID root.
    make_raw_iv(dw, rdna4utcl2::kIhClientGfx, 0u, 64u, 1u, 0u, 310ull, 0x00C3u, 0u,
                0x0000000100000000ull, false, false);
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "MES VMID 1 UMQ packet decodes");
    ctx = rdna4utcl2::FaultContext{};
    ctx.ownerFound       = true;
    ctx.ownerIsWs        = false;
    ctx.mesUmqOwnerFound = true;
    ctx.mesAvailable     = true;
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::IsolateMesUmq &&
               !d.parkVmidRoot && d.markSessionFaulted && d.clearVmFaultRegs,
           "owned non-WS MES VMID 1..7 fault isolates UMQ session without global hang or root parking");

    // 7c. Duplicate / stale burst fault on already-faulted or evicted MES UMQ is ignored after clearing regs.
    ctx.alreadyQuarantined = true;
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::Ignore && d.clearVmFaultRegs,
           "duplicate or post-eviction MES UMQ fault is ignored cleanly");

    // 7d. WindowServer owner on MES VMID or FED/UCE on owned MES UMQ still fails closed.
    ctx.alreadyQuarantined = false;
    ctx.ownerIsWs = true;
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::EscalateFullHang &&
               d.escalationReason == rdna4utcl2::EscalationReason::ReservedMesVmid,
           "WS owner on MES VMID escalates fail-closed");

    ctx.ownerIsWs = false;
    rdna4utcl2::apply_mmio_fault_status(pkt, make_fault_status_lo(1u, 0x8u, 0u, false, 1u, false, true), 0u);
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::EscalateFullHang &&
               d.escalationReason == rdna4utcl2::EscalationReason::FatalErrorDetected,
           "UCE on owned MES UMQ VMID still triggers EscalateFullHang");
    ctx = rdna4utcl2::FaultContext{};
    ctx.mesAvailable = true;

    // 8. Hardware MMIO FED on a pooled client VMID 12 triggers EscalateFullHang.
    make_raw_iv(dw, rdna4utcl2::kIhClientUtcl2, 0u, 0u, 12u, 0u, 400ull, 5u, 0u,
                0x0000000000800000ull, false, true);
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "VMID 12 packet decodes");
    rdna4utcl2::apply_mmio_fault_status(pkt, make_fault_status_lo(12u, 0x2u, 0u, false, 1u, true, false),
                                        rdna4utcl2::kFaultStatusHiFedMask);
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::EscalateFullHang &&
               d.escalationReason == rdna4utcl2::EscalationReason::FatalErrorDetected,
           "MMIO FED triggers EscalateFullHang on user VMID");

    // 9. Hardware MMIO UCE on a pooled client VMID 12 triggers EscalateFullHang.
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "VMID 12 UCE packet decodes");
    rdna4utcl2::apply_mmio_fault_status(pkt, make_fault_status_lo(12u, 0x2u, 0u, false, 1u, true, true), 0u);
    d = rdna4utcl2::decide_fault_action(pkt, ctx);
    expect(d.action == rdna4utcl2::FaultAction::EscalateFullHang &&
               d.escalationReason == rdna4utcl2::EscalationReason::FatalErrorDetected,
           "MMIO UCE triggers EscalateFullHang on user VMID");
}

struct MockFenceEnv {
    uint64_t retired[rdna4vmid::kMaxDomains] {};
};

bool mock_fence_reached(void *ctx, uint32_t domain, uint64_t seq) {
    const auto *env = static_cast<const MockFenceEnv *>(ctx);
    return domain < rdna4vmid::kMaxDomains && env->retired[domain] >= seq;
}

void test_non_faulted_survival_and_vmid_reclaim() {
    MockFenceEnv env {};
    rdna4vmid::Pool pool;
    // Reserve VMIDs 1..8 (MES 1..7 + WS 8), leaving pooled user VMIDs 9..15.
    pool.init(&mock_fence_reached, &env, 0x01FEu, nullptr);

    const uintptr_t sessA = 0x1001u;
    const uintptr_t sessB = 0x2002u;
    const uintptr_t sessC = 0x3003u;
    rdna4vmid::Grant gA {}, gB {}, gC {};

    expect(pool.grab(sessA, 0xAA000ull, 1u, gA) == rdna4vmid::Result::Ok && gA.vmid == 9u,
           "session A gets VMID 9");
    expect(pool.flushComplete(sessA, gA.vmid, gA.flushSeq), "session A flush complete");
    expect(pool.grab(sessB, 0xBB000ull, 1u, gB) == rdna4vmid::Result::Ok && gB.vmid == 10u,
           "session B gets VMID 10");
    expect(pool.flushComplete(sessB, gB.vmid, gB.flushSeq), "session B flush complete");

    uint32_t dw[8] {};
    make_raw_iv(dw, rdna4utcl2::kIhClientUtcl2, 0u, 0u, gA.vmid, 0u, 999ull, 12u, 0u,
                0x0000000100001000ull, false, true);
    rdna4utcl2::Utcl2FaultPacket pkt {};
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "session A fault packet decodes");

    rdna4utcl2::VmidQuarantineTable qtbl {};
    // VMID 8 (WindowServer) must be refused by quarantine table.
    expect(!qtbl.mark_quarantined(rdna4utcl2::kWsVmid, 0u, 1u, pkt, 1ull, 1ull, 5000ull),
           "quarantine table rejects WindowServer VMID 8");

    expect(qtbl.mark_quarantined(gA.vmid, 1u, 101u, pkt, 42ull, 7ull, 5000ull),
           "VMID 9 newly quarantined");
    expect(pool.quarantine(sessA, gA.vmid), "VMID 9 quarantined in pool");
    expect(pool.isQuarantined(gA.vmid) && qtbl.is_quarantined(gA.vmid), "VMID 9 quarantined in both tables");

    // Non-faulted session B on VMID 10 continues undisturbed.
    rdna4vmid::Grant gB2 {};
    expect(pool.grab(sessB, 0xBB000ull, 1u, gB2) == rdna4vmid::Result::Ok &&
               gB2.vmid == 10u && !gB2.rebind && !qtbl.is_quarantined(10u),
           "non-faulted session B survives undisturbed on VMID 10");

    // Cannot reclaim VMID 9 before rings drain or while session is still bound.
    expect(!qtbl.can_reclaim(9u, 41ull, 7ull, true), "reclaim blocked while GFX drain seq unretired");
    expect(!qtbl.can_reclaim(9u, 42ull, 6ull, true), "reclaim blocked while KCQ drain seq unretired");
    expect(!qtbl.can_reclaim(9u, 42ull, 7ull, false), "reclaim blocked while session still bound");
    expect(!qtbl.reclaim(9u, 41ull, 7ull, true), "reclaim() refuses undrained VMID");

    // Once GFX/KCQ drain and session A unbinds, VMID 9 reclaims cleanly and is reusable.
    expect(qtbl.reclaim(9u, 42ull, 7ull, true), "reclaim succeeds after drain + unbind");
    expect(!qtbl.is_quarantined(9u) && qtbl.totalReclaims == 1ull, "quarantine table cleared & counted");
    expect(pool.reclaimQuarantined(9u), "pool reclaims quarantined VMID 9");
    expect(!pool.isQuarantined(9u) && pool.stats().reclaims == 1u, "pool clears quarantine flag");

    // New session C can now reuse reclaimed VMID 9 cleanly.
    expect(pool.grab(sessC, 0xCC000ull, 1u, gC) == rdna4vmid::Result::Ok && gC.vmid == 9u && gC.rebind,
           "reclaimed VMID 9 cleanly reused by new session C");
}

void test_sq_trap_burst_storm_vs_fatal_escalation() {
    uint32_t dw[8] {};
    rdna4utcl2::Utcl2FaultPacket pkt {};
    rdna4utcl2::VmidQuarantineTable qtbl {};

    // 1. Pooled client VMID 11 with sqTrapActive=true: isolated MEM_VIOL faults below burst threshold
    //    return TrapContinue (clear regs + telemetry, no quarantine/park/faulted).
    make_raw_iv(dw, rdna4utcl2::kIhClientGfx, 0u, 0u, 11u, 0u, 1000ull, 0x22u, 0u,
                0x0000000100004000ull, false, false);
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "VMID 11 trap fault decodes");

    const uint64_t t0 = 1000000000ull;
    rdna4utcl2::FaultContext ctx {};
    ctx.ownerFound          = true;
    ctx.mesAvailable        = true;
    ctx.sqTrapActive        = true;
    ctx.burstStormThreshold = 4u;

    for (uint32_t i = 1u; i <= 3u; ++i) {
        ctx.recentTrapFaults = qtbl.note_trap_fault(pkt.vmid, pkt, t0 + i * 1000ull, 1u);
        auto d = rdna4utcl2::decide_fault_action(pkt, ctx);
        expect(ctx.recentTrapFaults == i &&
                   d.action == rdna4utcl2::FaultAction::TrapContinue &&
                   d.clearVmFaultRegs && d.recordTrapTelemetry &&
                   !d.parkVmidRoot && !d.markSessionFaulted,
               "recoverable MEM_VIOL below burst threshold continues under SQ trap");
    }

    // 4th fault within 1 s window hits burstStormThreshold -> QuarantineVmidOnly with BurstStormThreshold.
    ctx.recentTrapFaults = qtbl.note_trap_fault(pkt.vmid, pkt, t0 + 500000ull, 1u);
    {
        auto d = rdna4utcl2::decide_fault_action(pkt, ctx);
        expect(ctx.recentTrapFaults == 4u &&
                   d.action == rdna4utcl2::FaultAction::QuarantineVmidOnly &&
                   d.escalationReason == rdna4utcl2::EscalationReason::BurstStormThreshold &&
                   d.parkVmidRoot && d.markSessionFaulted && d.clearVmFaultRegs,
               "pooled VMID exceeding burst-storm threshold quarantines VMID");
    }

    // Window started at t0 + 1000: 1 ns before expiry still accumulates; at exact 1 s boundary resets cleanly;
    // clock regression fails closed (preserves count and accumulates coalesced burst count).
    const uint64_t winStart = t0 + 1000ull;
    const uint32_t beforeExpire = qtbl.note_trap_fault(pkt.vmid, pkt, winStart + rdna4utcl2::kBurstStormWindowNs - 1ull, 1u);
    expect(beforeExpire == 5u, "burst window still accumulates 1 ns before expiry");
    const uint32_t afterExpire = qtbl.note_trap_fault(pkt.vmid, pkt, winStart + rdna4utcl2::kBurstStormWindowNs, 1u);
    expect(afterExpire == 1u, "burst window resets at exact 1 s expiry boundary");
    const uint32_t afterRegress = qtbl.note_trap_fault(pkt.vmid, pkt, t0, 2u);
    expect(afterRegress == 3u, "clock regression fails closed and accumulates coalesced burst count");

    // 2. Owned non-WS MES UMQ VMID 2: TrapContinue below threshold, IsolateMesUmq at threshold.
    make_raw_iv(dw, rdna4utcl2::kIhClientGfx, 0u, 64u, 2u, 0u, 2000ull, 0x0102u, 0u,
                0x0000000200008000ull, false, true);
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "MES VMID 2 packet decodes");
    ctx = rdna4utcl2::FaultContext{};
    ctx.ownerFound          = true;
    ctx.mesUmqOwnerFound    = true;
    ctx.mesAvailable        = true;
    ctx.sqTrapActive        = true;
    ctx.burstStormThreshold = 64u;
    ctx.recentTrapFaults    = qtbl.note_trap_fault(2u, pkt, t0, 63u);
    {
        auto d = rdna4utcl2::decide_fault_action(pkt, ctx);
        expect(d.action == rdna4utcl2::FaultAction::TrapContinue &&
                   d.recordTrapTelemetry && !d.markSessionFaulted,
               "MES UMQ MEM_VIOL below burst threshold returns TrapContinue");
    }
    ctx.recentTrapFaults = qtbl.note_trap_fault(2u, pkt, t0 + 1000ull, 1u);
    {
        auto d = rdna4utcl2::decide_fault_action(pkt, ctx);
        expect(d.action == rdna4utcl2::FaultAction::IsolateMesUmq &&
                   d.escalationReason == rdna4utcl2::EscalationReason::BurstStormThreshold &&
                   d.markSessionFaulted && !d.parkVmidRoot,
               "MES UMQ exceeding burst threshold isolates UMQ session");
    }

    // 3. WindowServer (VMID 8): TrapContinue below threshold when SQ trap active;
    //    burst-storm or legacy (sqTrapActive=false) escalates fail-closed.
    make_raw_iv(dw, rdna4utcl2::kIhClientUtcl2, 0u, 0u, rdna4utcl2::kWsVmid, 0u, 2500ull, 1u, 0u,
                0x000000030000C000ull, false, false);
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "WS VMID 8 packet decodes");
    ctx = rdna4utcl2::FaultContext{};
    ctx.ownerFound          = true;
    ctx.ownerIsWs           = true;
    ctx.mesAvailable        = true;
    ctx.sqTrapActive        = true;
    ctx.burstStormThreshold = 64u;
    ctx.recentTrapFaults    = 1u;
    {
        auto d = rdna4utcl2::decide_fault_action(pkt, ctx);
        expect(d.action == rdna4utcl2::FaultAction::TrapContinue &&
                   d.clearVmFaultRegs && !d.markSessionFaulted && !d.parkVmidRoot,
               "WS VMID 8 isolated MEM_VIOL continues under SQ trap without full-hanging desktop");
    }
    ctx.recentTrapFaults = 64u;
    {
        auto d = rdna4utcl2::decide_fault_action(pkt, ctx);
        expect(d.action == rdna4utcl2::FaultAction::EscalateFullHang &&
                   d.escalationReason == rdna4utcl2::EscalationReason::BurstStormThreshold &&
                   !d.parkVmidRoot,
               "WS VMID 8 burst storm escalates fail-closed");
    }
    ctx.sqTrapActive = false; // garnet-sq-trap=0 restores legacy 1st-fault WS escalation
    ctx.recentTrapFaults = 1u;
    {
        auto d = rdna4utcl2::decide_fault_action(pkt, ctx);
        expect(d.action == rdna4utcl2::FaultAction::EscalateFullHang &&
                   d.escalationReason == rdna4utcl2::EscalationReason::WindowServerFault,
               "garnet-sq-trap=0 preserves legacy 1st-fault WS escalation");
    }

    // 4. FED, UCE, VMID 0, and unowned MES VMIDs ALWAYS immediately EscalateFullHang
    //    even when sqTrapActive=true and recentTrapFaults=1!
    ctx = rdna4utcl2::FaultContext{};
    ctx.ownerFound          = true;
    ctx.mesAvailable        = true;
    ctx.sqTrapActive        = true;
    ctx.recentTrapFaults    = 1u;
    ctx.burstStormThreshold = 64u;

    // 4a. VMID 0
    make_raw_iv(dw, rdna4utcl2::kIhClientUtcl2, 0u, 0u, 0u, 0u, 3000ull, 0u, 0u,
                0x0000000000200000ull, false, false);
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "VMID 0 packet decodes");
    {
        auto d = rdna4utcl2::decide_fault_action(pkt, ctx);
        expect(d.action == rdna4utcl2::FaultAction::EscalateFullHang &&
                   d.escalationReason == rdna4utcl2::EscalationReason::KernelVmid0,
               "VMID 0 kernel fault escalates immediately even with SQ trap active");
    }
    // 4b. Unowned MES VMID 5
    make_raw_iv(dw, rdna4utcl2::kIhClientVmc, 0u, 0u, 5u, 0u, 3100ull, 0u, 0u,
                0x0000000000400000ull, false, false);
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "unowned MES VMID 5 decodes");
    {
        auto d = rdna4utcl2::decide_fault_action(pkt, ctx);
        expect(d.action == rdna4utcl2::FaultAction::EscalateFullHang &&
                   d.escalationReason == rdna4utcl2::EscalationReason::ReservedMesVmid,
               "unowned MES VMID escalates immediately even with SQ trap active");
    }
    // 4c. FED on pooled VMID 12
    make_raw_iv(dw, rdna4utcl2::kIhClientUtcl2, 0u, 0u, 12u, 0u, 3200ull, 5u, 0u,
                0x0000000000800000ull, false, true);
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "VMID 12 FED packet decodes");
    rdna4utcl2::apply_mmio_fault_status(pkt, make_fault_status_lo(12u, 0x2u, 0u, false, 1u, true, false),
                                        rdna4utcl2::kFaultStatusHiFedMask);
    {
        auto d = rdna4utcl2::decide_fault_action(pkt, ctx);
        expect(d.action == rdna4utcl2::FaultAction::EscalateFullHang &&
                   d.escalationReason == rdna4utcl2::EscalationReason::FatalErrorDetected,
               "FED escalates immediately even with SQ trap active");
    }
    // 4d. UCE on pooled VMID 12
    expect(rdna4utcl2::decode_ih_fault_raw(dw, &pkt), "VMID 12 UCE packet decodes");
    rdna4utcl2::apply_mmio_fault_status(pkt, make_fault_status_lo(12u, 0x2u, 0u, false, 1u, true, true), 0u);
    {
        auto d = rdna4utcl2::decide_fault_action(pkt, ctx);
        expect(d.action == rdna4utcl2::FaultAction::EscalateFullHang &&
                   d.escalationReason == rdna4utcl2::EscalationReason::FatalErrorDetected,
               "UCE escalates immediately even with SQ trap active");
    }
}

} // namespace

int main() {
    test_packet_decode_retry_bit7_and_mmio_status();
    test_single_vmid_quarantine_vs_ws_and_vmid0_escalation();
    test_non_faulted_survival_and_vmid_reclaim();
    test_sq_trap_burst_storm_vs_fatal_escalation();

    if (gFail != 0) {
        std::printf("utcl2_fault_test: %d/%d FAILED\n", gFail, gChecks);
        return 1;
    }
    std::printf("utcl2_fault_test: ALL PASS (%d checks)\n", gChecks);
    return 0;
}
