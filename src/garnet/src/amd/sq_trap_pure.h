// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// sq_trap_pure.h: Pure host-testable GFX12 SQ shader trap handler machine code,
// 2-page kernel-reserved GPU VA geometry (Page 0 = RO+X TBA, Page 1 = reserved
// kernel-private TMA fault-PC ring for 0.4.1), SQ_SHADER_TBA / SQ_CMD register
// encoders, boot-arg kill-switch policy (garnet-sq-trap=0), and Decision 8
// aborted-fence exemption helpers.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace garnet_sq_trap {

// ---- 2-Page Kernel-Reserved GPU VA Geometry (VMs 1..15) --------------------
// Carves out 2 fixed 4 KiB pages at the top of the low kernel-reserved window
// [0x0000..0x3FFFF] (strictly disjoint from null guard 0x0000, buffer-op IB
// 0x1000, and 4-slot VCN5 sealed IB staging arena 0x2000..0x39FFF, and below
// user VA floor kVaFirst = 0x40000):
//   Page 0 (0x3E000): RO+X GFX12 first-level SQ shader trap handler (TBA)
//   Page 1 (0x3F000): Reserved kernel-private TMA fault-PC ring (0.4.1)
constexpr uint64_t kSqTrapPageBytes    = 4096ull;
constexpr uint32_t kSqTrapPageDwords   = 1024u;
constexpr uint32_t kSqTrapReservePages = 2u;
constexpr uint64_t kSqTrapReserveBytes = static_cast<uint64_t>(kSqTrapReservePages) * kSqTrapPageBytes;
constexpr uint64_t kSqTrapTbaVa        = 0x000000000003E000ull;
constexpr uint64_t kSqTrapTmaVa        = 0x000000000003F000ull;
constexpr uint64_t kSqTrapReserveStart = kSqTrapTbaVa;
constexpr uint64_t kSqTrapReserveEnd   = kSqTrapTbaVa + kSqTrapReserveBytes; // 0x40000
constexpr uint64_t kSqTrapUserVaFloor  = 0x0000000000040000ull;

static_assert((kSqTrapTbaVa & 0xFFFull) == 0ull, "TBA VA must be 4 KiB aligned");
static_assert((kSqTrapTbaVa & 0xFFull) == 0ull, "TBA VA must be 256-byte aligned for SQ_SHADER_TBA");
static_assert(kSqTrapTmaVa == kSqTrapTbaVa + kSqTrapPageBytes, "TMA VA must immediately follow TBA page");
static_assert(kSqTrapReserveEnd == kSqTrapUserVaFloor, "2-page TBA/TMA reservation sits cleanly below kVaFirst");

// Default-ON boot-arg policy; `garnet-sq-trap=0` disables trap handler & restores
// legacy 1st-fault UTCL2 isolation for triage.
constexpr bool sq_trap_boot_enabled(bool present, uint32_t argVal) {
    return !present || argVal != 0u;
}

// Returns true if [vaStripped, vaStripped + bytes) overflows or overlaps either
// reserved kernel SQ-trap page (Page 0 TBA @ 0x3E000 or Page 1 TMA @ 0x3F000).
constexpr bool sq_trap_va_overlaps_reserved(uint64_t vaStripped, uint64_t bytes) {
    if (bytes == 0ull) return false;
    if (vaStripped > ~0ull - bytes) return true;
    const uint64_t end = vaStripped + bytes;
    return vaStripped < kSqTrapReserveEnd && kSqTrapReserveStart < end;
}

// Returns true only when [vaStripped, vaStripped + bytes) is strictly outside the
// kernel-reserved low VA window (including both TBA and TMA pages) and does not wrap.
constexpr bool sq_trap_va_is_user_safe(uint64_t vaStripped, uint64_t bytes) {
    if (bytes == 0ull || vaStripped > ~0ull - bytes) return false;
    if (vaStripped < kSqTrapUserVaFloor) return false;
    return !sq_trap_va_overlaps_reserved(vaStripped, bytes);
}

// ---- GFX12 First-Level SQ Shader Trap Handler Machine Code -----------------
// Assembled & disassembly-verified via:
//   llvm-mc -triple=amdgcn-amd-amdhsa -mcpu=gfx1201 -filetype=obj
//   llvm-objdump -d --mcpu=gfx1201
//
// Semantics (GFX12 / RDNA 4, Wave32 & Wave64):
//   0x00: s_getreg_b32  ttmp12, hwreg(HW_REG_WAVE_STATE_PRIV)          ; save SCC (bit 9)
//   0x04: s_getreg_b32  ttmp3,  hwreg(HW_REG_WAVE_EXCP_FLAG_PRIV)      ; read exception flags
//   0x08: s_and_b32     ttmp2,  ttmp3, 0xc0                            ; ILLEGAL_INST (bit 6) | HOST_TRAP (bit 7)
//   0x10: s_cbranch_scc1 .Lend (+11 dwords -> 0x40)
//   0x14: s_lshr_b32    ttmp2,  ttmp1, 28                              ; s_trap id in ttmp1[31:28]
//   0x18: s_cbranch_scc1 .Lend (+9 dwords -> 0x40)
//   0x1c: s_mov_b32     ttmp2,  0
//   0x20: s_setreg_b32  hwreg(HW_REG_WAVE_EXCP_FLAG_PRIV, 4, 1), ttmp2 ; clear MEM_VIOL (bit 4)
//   0x24: s_and_b32     ttmp1,  ttmp1, 0xffff                          ; mask return PC hi[15:0]
//   0x2c: s_and_b64     exec,   exec,  exec                            ; restore STATUS.EXECZ
//   0x30: s_and_b64     vcc,    vcc,   vcc                             ; restore STATUS.VCCZ
//   0x34: s_lshr_b32    ttmp12, ttmp12, 9
//   0x38: s_setreg_b32  hwreg(HW_REG_WAVE_STATE_PRIV, 9, 1), ttmp12    ; restore SCC
//   0x3c: s_rfe_b64     [ttmp0, ttmp1]                                 ; resume wave (reads=0, writes dropped)
// .Lend (0x40):
//   0x40: s_getreg_b32  ttmp2,  hwreg(HW_REG_WAVE_STATUS)
//   0x44: s_bitcmp0_b32 ttmp2,  27                                     ; MUST_EXPORT (bit 27)
//   0x48: s_cbranch_scc1 .Lout (+2 dwords -> 0x54)
//   0x4c: exp           mrt0 off, off, off, off done                   ; satisfy pixel export contract
// .Lout (0x54):
//   0x54: s_endpgm
constexpr uint32_t kSqTrapEndpgmWord = 0xbfb00000u;

constexpr uint32_t kSqTrapHandlerWords[22] = {
    0xb8f8f804u, // 0x00: s_getreg_b32 ttmp12, hwreg(HW_REG_WAVE_STATE_PRIV)
    0xb8eff811u, // 0x04: s_getreg_b32 ttmp3,  hwreg(HW_REG_WAVE_EXCP_FLAG_PRIV)
    0x8b6eff6fu, // 0x08: s_and_b32 ttmp2, ttmp3, 0xc0
    0x000000c0u, // 0x0c:   imm32 0xc0 (ILLEGAL_INST | HOST_TRAP)
    0xbfa2000bu, // 0x10: s_cbranch_scc1 .Lend (+11 dwords -> 0x40)
    0x856e9c6du, // 0x14: s_lshr_b32 ttmp2, ttmp1, 28
    0xbfa20009u, // 0x18: s_cbranch_scc1 .Lend (+9 dwords -> 0x40)
    0xbeee0080u, // 0x1c: s_mov_b32 ttmp2, 0
    0xb96e0111u, // 0x20: s_setreg_b32 hwreg(HW_REG_WAVE_EXCP_FLAG_PRIV, 4, 1), ttmp2
    0x8b6dff6du, // 0x24: s_and_b32 ttmp1, ttmp1, 0xffff
    0x0000ffffu, // 0x28:   imm32 0xffff
    0x8bfe7e7eu, // 0x2c: s_and_b64 exec, exec, exec
    0x8bea6a6au, // 0x30: s_and_b64 vcc, vcc, vcc
    0x85788978u, // 0x34: s_lshr_b32 ttmp12, ttmp12, 9
    0xb9780244u, // 0x38: s_setreg_b32 hwreg(HW_REG_WAVE_STATE_PRIV, 9, 1), ttmp12
    0xbe804a6cu, // 0x3c: s_rfe_b64 [ttmp0, ttmp1]
    0xb8eef802u, // 0x40: s_getreg_b32 ttmp2, hwreg(HW_REG_WAVE_STATUS)
    0xbf0c9b6eu, // 0x44: s_bitcmp0_b32 ttmp2, 27 (MUST_EXPORT)
    0xbfa20002u, // 0x48: s_cbranch_scc1 .Lout (+2 dwords -> 0x54)
    0xf8000800u, // 0x4c: exp mrt0 off, off, off, off done
    0x00000000u, // 0x50:   vsrc = 0
    0xbfb00000u, // 0x54: s_endpgm
};

constexpr size_t kSqTrapHandlerWordCount = sizeof(kSqTrapHandlerWords) / sizeof(kSqTrapHandlerWords[0]);
static_assert(kSqTrapHandlerWordCount == 22u, "GFX12 first-level trap handler is 22 dwords");
static_assert(kSqTrapHandlerWords[kSqTrapHandlerWordCount - 1u] == kSqTrapEndpgmWord,
              "trap handler must terminate with s_endpgm");

inline void sq_trap_fill_page(uint32_t pageWords[kSqTrapPageDwords]) {
    if (!pageWords) return;
    for (uint32_t i = 0u; i < kSqTrapPageDwords; ++i) {
        pageWords[i] = (i < kSqTrapHandlerWordCount) ? kSqTrapHandlerWords[i] : kSqTrapEndpgmWord;
    }
}

// ---- GFX12 Hardware Register Encoding Helpers ------------------------------
constexpr uint32_t kSqShaderTbaHiTrapEnBit = 1u << 31;
constexpr uint32_t kGrbmGfxIndexBroadcastAll = 7u << 29; // SE | INSTANCE | SA broadcast writes

constexpr uint32_t kSqCmdTrap        = 5u;       // SQ_CMD.CMD = 5 (HOST_TRAP)
constexpr uint32_t kSqCmdModeAll     = 1u << 4;  // SQ_CMD.MODE = 1 (all waves)
constexpr uint32_t kSqCmdCheckVmid   = 1u << 7;  // SQ_CMD.CHECK_VMID = 1
constexpr uint32_t kSqCmdDataShift   = 8u;       // SQ_CMD.DATA (trap id)
constexpr uint32_t kSqCmdVmidShift   = 28u;      // SQ_CMD.VM_ID [31:28]

// Maximum bounded duration for SQ_CMD wave-termination pulses on a 2 s hung draw/dispatch.
// Strictly separated from Decision 16's 300 ms mes_reset_user_hqd() control-plane timeout.
constexpr uint32_t kSqTrapHangPulseMaxMs = 2000u;

constexpr uint32_t sq_shader_tba_lo(uint64_t tbaVa) {
    return static_cast<uint32_t>((tbaVa >> 8) & 0xFFFFFFFFull);
}

constexpr uint32_t sq_shader_tba_hi(uint64_t tbaVa, bool trapEn) {
    return static_cast<uint32_t>((tbaVa >> 40) & 0xFFull) | (trapEn ? kSqShaderTbaHiTrapEnBit : 0u);
}

// Encodes GFX12 SQ_CMD to broadcast HOST_TRAP (CMD=5) to all waves belonging to `vmid` (1..15).
// Returns 0 (fail-closed) for VMID 0 (kernel) or out-of-range VMIDs.
constexpr uint32_t sq_cmd_host_trap_vmid(uint32_t vmid, uint32_t trapId = 1u) {
    if (vmid == 0u || vmid >= 16u) return 0u;
    const uint32_t tid = (trapId == 0u) ? 1u : (trapId & 0xFFu);
    return kSqCmdTrap | kSqCmdModeAll | kSqCmdCheckVmid |
           (tid << kSqCmdDataShift) | ((vmid & 0xFu) << kSqCmdVmidShift);
}

// ---- Decision 8 Aborted-Fence Policy (WindowServer Exemption) --------------
constexpr uint32_t kSqTrapWsVmid = 8u;

// Per Decision 8: WindowServer (VMID 8 / ownerIsWs) MUST NEVER receive an aborted-fence
// timeout error because returning an error to WindowServer can terminate the login session.
// Non-WS guilty clients DO record the aborted fence so their next wait hears kIOReturnTimeout once.
constexpr bool sq_trap_should_report_aborted_fence(bool ownerFound, bool ownerIsWs, uint32_t vmid) {
    return ownerFound && !ownerIsWs && vmid != 0u && vmid != kSqTrapWsVmid;
}

// One-shot atomic consumer for a session's aborted-fence watermark (`abortedSeq`):
// returns true ONCE when a non-WS client waits on a fence >= `abortedSeq`, clearing it.
inline bool sq_trap_consume_aborted_fence(uint64_t *abortedSeq, uint64_t waitedSeq, bool isWs) {
    if (!abortedSeq || isWs || waitedSeq == 0ull) return false;
    uint64_t from = __atomic_load_n(abortedSeq, __ATOMIC_ACQUIRE);
    while (from != 0ull && waitedSeq >= from) {
        if (__atomic_compare_exchange_n(abortedSeq, &from, 0ull, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return true;
        }
    }
    return false;
}

} // namespace garnet_sq_trap
