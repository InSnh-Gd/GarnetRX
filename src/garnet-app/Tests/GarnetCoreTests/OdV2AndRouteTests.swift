// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Offline unit tests for OverDrive V2 ABI encoding/decoding, garnet:// URL
// route parsing, and per-app MPS FP32 exact mode / SMU profile fields.

import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

func runOdV2AndRouteTests(check: (String, Bool) -> Void) {
    // 1. RDNA4OdV2Request 96-byte encoding and overvolt rejection.
    let validReq = RDNA4OdV2Request(
        op: RDNA4OdV2ABI.opSetV2,
        v1Flags: 0,
        v2Flags: RDNA4OdV2ABI.flagHasVfOffset | RDNA4OdV2ABI.flagHasGfxclkOffset
            | RDNA4OdV2ABI.flagHasSoftGfxclk | RDNA4OdV2ABI.flagHasBusyBoost,
        vfOffsetMv: [-30, -40, -50, -60, -55, -50],
        gfxclkFoffsetMhz: 100,
        softMinMhz: 700,
        softMaxMhz: 2600,
        busyBoost: true
    )
    let encoded = validReq.encode()
    check("RDNA4OdV2Request encodes to 96 bytes", encoded?.count == 96)
    if let b = encoded {
        check("RDNA4OdV2Request sets version 2 at offset 0", b[0] == 2 && b[1] == 0)
        check("RDNA4OdV2Request sets op 5 at offset 4", b[4] == 5)
        check("RDNA4OdV2Request sets v2_flags at offset 48", b[48] == 0x0F)
        check("RDNA4OdV2Request sets busy_boost=1 at offset 70", b[70] == 1)
    }

    let overvoltReq = RDNA4OdV2Request(
        v2Flags: RDNA4OdV2ABI.flagHasVfOffset,
        vfOffsetMv: [0, 0, 5, 0, 0, 0]
    )
    check("RDNA4OdV2Request rejects positive voltage offset", overvoltReq.encode() == nil)

    let deepUvReq = RDNA4OdV2Request(
        v2Flags: RDNA4OdV2ABI.flagHasVfOffset,
        vfOffsetMv: [-125, 0, 0, 0, 0, 0]
    )
    check("RDNA4OdV2Request rejects undervolt below -120 mV", deepUvReq.encode() == nil)

    // 2. RDNA4OdV2StateSnapshot 256-byte decoding.
    var rawState = [UInt8](repeating: 0, count: 256)
    rawState[128] = 0x78 // v2_caps
    rawState[148] = UInt8(bitPattern: Int8(-90))
    rawState[149] = 0xFF // -90 in little-endian int16
    rawState[166] = 1    // busy_boost_enabled
    rawState[168] = 2    // rollback_state = TRIPPED
    rawState[172] = 1    // rollback_reason = GPU_RESET
    rawState[176] = 2    // unclean_boot_count = 2
    let decoded = RDNA4OdV2StateSnapshot.decode(rawState)
    check("RDNA4OdV2StateSnapshot decodes 256B state", decoded != nil)
    if let d = decoded {
        check("RDNA4OdV2StateSnapshot decodes signed vfOffsetMinMv (-90)", d.vfOffsetMinMv == -90)
        check("RDNA4OdV2StateSnapshot decodes rollback TRIPPED + GPU_RESET",
              d.rollbackState == RDNA4OdV2ABI.rollbackTripped && d.rollbackReason == 1 && d.uncleanBootCount == 2)
    }

    // 3. garnet:// URL scheme parser.
    let gib: UInt64 = 1 << 30
    let vram = GarnetReadOnlyTelemetryReader.vramUsage([16 * gib, 16 * gib, gib / 4, gib / 8, 15 * gib, 12 * gib])
    check("VRAM usage adds the free bytes of both pools",
          vram.total == 16 * gib && vram.free == 12 * gib + gib / 8 && vram.used == 4 * gib - gib / 8)
    let short = GarnetReadOnlyTelemetryReader.vramUsage([16 * gib, 16 * gib, gib, gib])
    check("VRAM usage is unknown when the kernel returns fewer results", short.total == 0 && short.used == 0)
    check("garnet://tab/cooling parses",
          GarnetURLRoute.parse(URL(string: "garnet://tab/cooling")!) == .openTab("cooling"))
    check("garnet://hud/hide parses",
          GarnetURLRoute.parse(URL(string: "garnet://hud/hide")!) == .hudHide)
    check("garnet://profile/apply/quiet-3d parses",
          GarnetURLRoute.parse(URL(string: "garnet://profile/apply/quiet-3d")!) == .applyProfile("quiet-3d"))
    check("garnet:// URL rejects query parameters (no raw voltage/clock)",
          GarnetURLRoute.parse(URL(string: "garnet://profile/apply/quiet?mv=-50")!) == nil)
    check("garnet:// URL rejects traversal profile names",
          GarnetURLRoute.parse(URL(string: "garnet://profile/apply/..bad")!) == nil)
    check("garnet:// URL rejects unknown tab",
          GarnetURLRoute.parse(URL(string: "garnet://tab/secret")!) == nil)

    // 4. AppPerformanceProfile mpsFP32Exact emits GARNET_MPS_FP32_MODE=exact.
    let prof = AppPerformanceProfile(id: "com.example.ai", displayName: "AI", mpsFP32Exact: true, smuProfileName: "compute")
    let env = AppColdCacheConfig.profileEnvironmentOverrides(for: prof, baseEnv: [:])
    check("AppPerformanceProfile mpsFP32Exact sets GARNET_MPS_FP32_MODE=exact",
          env[AppColdCacheConfig.envMpsFP32Mode] == "exact")
    let defaultProf = AppPerformanceProfile(id: "com.example.def", displayName: "Def")
    let defaultEnv = AppColdCacheConfig.profileEnvironmentOverrides(for: defaultProf, baseEnv: [:])
    check("Default AppPerformanceProfile leaves GARNET_MPS_FP32_MODE unset",
          defaultEnv[AppColdCacheConfig.envMpsFP32Mode] == nil)

    // 5. RDNA4UmqSnapshot 3904-byte wire decoding.
    var rawUmq = [UInt8](repeating: 0, count: RDNA4UmqSnapshotABI.snapshotSize)
    func putU32(_ buf: inout [UInt8], _ off: Int, _ v: UInt32) {
        buf[off + 0] = UInt8(truncatingIfNeeded: v)
        buf[off + 1] = UInt8(truncatingIfNeeded: v >> 8)
        buf[off + 2] = UInt8(truncatingIfNeeded: v >> 16)
        buf[off + 3] = UInt8(truncatingIfNeeded: v >> 24)
    }
    func putU64(_ buf: inout [UInt8], _ off: Int, _ v: UInt64) {
        putU32(&buf, off, UInt32(truncatingIfNeeded: v))
        putU32(&buf, off + 4, UInt32(truncatingIfNeeded: v >> 32))
    }
    putU32(&rawUmq, 0, RDNA4UmqSnapshotABI.abiVersion)
    putU32(&rawUmq, 4, RDNA4UmqSnapshotABI.snapFlagReady)
    putU32(&rawUmq, 8, 0)
    putU32(&rawUmq, 12, RDNA4UmqSnapshotABI.endSentinel)
    putU32(&rawUmq, 16, 2) // entry_count
    putU32(&rawUmq, 20, 1) // total_active
    putU32(&rawUmq, 24, 1) // total_compute_mapped
    putU32(&rawUmq, 28, 0) // total_gfx_mapped
    putU32(&rawUmq, 32, 1) // total_tombstoned
    putU32(&rawUmq, 36, 0) // total_unmap_unconfirmed
    putU32(&rawUmq, 40, 1000) // gang_quantum_us

    // Entry 0: active mapped compute queue
    let e0 = RDNA4UmqSnapshotABI.headerSize
    putU32(&rawUmq, e0 + 0, 2) // slot_index
    putU32(&rawUmq, e0 + 4, 1) // session_slot
    putU32(&rawUmq, e0 + 8, 7) // queue_id
    putU32(&rawUmq, e0 + 12, 1) // compute
    putU32(&rawUmq, e0 + 16, UInt32(bitPattern: Int32(4321))) // pid
    putU32(&rawUmq, e0 + 20, 0x800) // doorbell_dword_offset
    putU32(&rawUmq, e0 + 24, 16384) // ring_size_bytes (4096 dwords)
    putU32(&rawUmq, e0 + 28, RDNA4UmqSnapshotABI.qFlagActive | RDNA4UmqSnapshotABI.qFlagHwMapped | RDNA4UmqSnapshotABI.qFlagGartMapped)
    putU64(&rawUmq, e0 + 32, 0x10) // rptr
    putU64(&rawUmq, e0 + 40, 0x38) // wptr (pending = 0x28 = 40 dwords)
    putU64(&rawUmq, e0 + 48, 0x30) // last_observed_wptr
    putU64(&rawUmq, e0 + 56, 0x28) // last_observed_compute_wptr

    // Entry 1: tombstoned inactive queue with pid = -1
    let e1 = RDNA4UmqSnapshotABI.headerSize + RDNA4UmqSnapshotABI.entrySize
    putU32(&rawUmq, e1 + 0, 5) // slot_index
    putU32(&rawUmq, e1 + 4, 2) // session_slot
    putU32(&rawUmq, e1 + 16, UInt32(bitPattern: Int32(-1))) // pid = -1
    putU32(&rawUmq, e1 + 28, RDNA4UmqSnapshotABI.qFlagTombstoned)

    let umqSnap = RDNA4UmqSnapshot.decode(rawUmq)
    check("RDNA4UmqSnapshot decodes 3904B snapshot", umqSnap != nil)
    if let u = umqSnap {
        check("RDNA4UmqSnapshot decodes header totals and quantum",
              u.isReady && !u.isQuarantined && u.entryCount == 2 && u.totalActive == 1
                  && u.totalComputeMapped == 1 && u.totalTombstoned == 1 && u.gangQuantumUs == 1000)
        check("RDNA4UmqSnapshot decodes active compute queue fields and pending dwords",
              u.entries.count == 2 && u.entries[0].slotIndex == 2 && u.entries[0].queueId == 7
                  && u.entries[0].queueTypeName == "compute" && u.entries[0].pid == 4321
                  && u.entries[0].isHwMapped && u.entries[0].pendingDwords == 40
                  && u.entries[0].lastObservedWptr == 0x30 && u.entries[0].lastObservedComputeWptr == 0x28)
        check("RDNA4UmqSnapshot decodes tombstoned queue with pid -1",
              u.entries[1].slotIndex == 5 && u.entries[1].pid == -1
                  && !u.entries[1].isActive && u.entries[1].isTombstoned && u.entries[1].queueTypeName == "-")
    }
    check("RDNA4UmqSnapshot rejects truncated buffer",
          RDNA4UmqSnapshot.decode(Array(rawUmq.prefix(64))) == nil)
    var badAbi = rawUmq
    putU32(&badAbi, 0, 99)
    check("RDNA4UmqSnapshot rejects unknown ABI version",
          RDNA4UmqSnapshot.decode(badAbi) == nil)
    var badCount = rawUmq
    putU32(&badCount, 16, UInt32(RDNA4UmqSnapshotABI.maxEntries + 1))
    check("RDNA4UmqSnapshot rejects entry_count > maxEntries",
          RDNA4UmqSnapshot.decode(badCount) == nil)
}
