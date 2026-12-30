// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// OverDrive V2 ABI encoding/decoding (96 B request, 256 B state) and unprivileged
// 'GRTM' read-only telemetry UserClient reader.

import Foundation
#if canImport(IOKit)
import IOKit
#endif

public enum RDNA4OdV2ABI {
    public static let abiVersion: UInt32 = 2
    public static let ucTypeTelemetry: UInt32 = 0x4752_544D // 'GRTM'
    public static let selectorGetTelemetry: UInt32 = 15
    public static let selectorGetVramStats: UInt32 = 16
    /// The kernel rejects a call with room for fewer results.
    public static let vramStatsScalars = 6
    public static let selectorOdV2Get: UInt32 = 28
    public static let selectorOdV2Set: UInt32 = 29
    public static let selectorGetUmqSnapshot: UInt32 = 30

    public static let requestSize = 96
    public static let stateSize = 256
    public static let vfZoneCount = 6
    public static let vfFloorMv: Int16 = -120

    public static let opResetStock: UInt32 = 0
    public static let opSetV2: UInt32 = 5

    public static let flagHasVfOffset: UInt32 = 1 << 0
    public static let flagHasGfxclkOffset: UInt32 = 1 << 1
    public static let flagHasSoftGfxclk: UInt32 = 1 << 2
    public static let flagHasBusyBoost: UInt32 = 1 << 3
    public static let flagPersisted: UInt32 = 1 << 4
    public static let flagAckRollback: UInt32 = 1 << 5

    public static let rollbackNone: UInt32 = 0
    public static let rollbackArmed: UInt32 = 1
    public static let rollbackTripped: UInt32 = 2
    public static let rollbackDisabled: UInt32 = 3
}

public struct RDNA4OdV2Request: Equatable, Sendable {
    public var op: UInt32
    public var v1Flags: UInt32
    public var v2Flags: UInt32
    public var vfOffsetMv: [Int16]
    public var gfxclkFoffsetMhz: Int16
    public var softMinMhz: UInt16
    public var softMaxMhz: UInt16
    public var busyBoost: Bool

    public init(
        op: UInt32 = RDNA4OdV2ABI.opSetV2,
        v1Flags: UInt32 = 0,
        v2Flags: UInt32 = 0,
        vfOffsetMv: [Int16] = Array(repeating: 0, count: RDNA4OdV2ABI.vfZoneCount),
        gfxclkFoffsetMhz: Int16 = 0,
        softMinMhz: UInt16 = 0,
        softMaxMhz: UInt16 = 0,
        busyBoost: Bool = true
    ) {
        self.op = op
        self.v1Flags = v1Flags
        self.v2Flags = v2Flags
        self.vfOffsetMv = vfOffsetMv
        self.gfxclkFoffsetMhz = gfxclkFoffsetMhz
        self.softMinMhz = softMinMhz
        self.softMaxMhz = softMaxMhz
        self.busyBoost = busyBoost
    }

    /// Encodes a 96-byte RDNA4OdRequestV2 wire payload matching GarnetUserClientABI.h.
    /// Returns nil if any VF offset is positive (overvolt) or below -120 mV.
    public func encode() -> [UInt8]? {
        guard vfOffsetMv.count == RDNA4OdV2ABI.vfZoneCount else { return nil }
        if (v2Flags & RDNA4OdV2ABI.flagHasVfOffset) != 0 {
            for mv in vfOffsetMv {
                if mv > 0 || mv < RDNA4OdV2ABI.vfFloorMv {
                    return nil
                }
            }
        }
        var buf = [UInt8](repeating: 0, count: RDNA4OdV2ABI.requestSize)
        func putU32(_ off: Int, _ v: UInt32) {
            let le = v.littleEndian
            buf[off + 0] = UInt8(truncatingIfNeeded: le)
            buf[off + 1] = UInt8(truncatingIfNeeded: le >> 8)
            buf[off + 2] = UInt8(truncatingIfNeeded: le >> 16)
            buf[off + 3] = UInt8(truncatingIfNeeded: le >> 24)
        }
        func putU16(_ off: Int, _ v: UInt16) {
            let le = v.littleEndian
            buf[off + 0] = UInt8(truncatingIfNeeded: le)
            buf[off + 1] = UInt8(truncatingIfNeeded: le >> 8)
        }
        func putI16(_ off: Int, _ v: Int16) {
            putU16(off, UInt16(bitPattern: v))
        }

        // Base RDNA4OdRequest prefix (48 bytes).
        putU32(0, RDNA4OdV2ABI.abiVersion)
        putU32(4, op)
        putU32(8, v1Flags)

        // V2 extension starting at byte 48.
        putU32(48, v2Flags)
        for i in 0..<RDNA4OdV2ABI.vfZoneCount {
            putI16(52 + i * 2, vfOffsetMv[i])
        }
        putI16(64, gfxclkFoffsetMhz)
        putU16(66, softMinMhz)
        putU16(68, softMaxMhz)
        buf[70] = busyBoost ? 1 : 0
        return buf
    }
}

public struct RDNA4OdV2StateSnapshot: Codable, Equatable, Sendable {
    public let capsMask: UInt32
    public let v2Caps: UInt32
    public let v2FlagsActive: UInt32
    public let vfOffsetMv: [Int16]
    public let vfOffsetMinMv: Int16
    public let vfOffsetMaxMv: Int16
    public let gfxclkFoffsetMhz: Int16
    public let gfxclkFoffsetMinMhz: Int16
    public let gfxclkFoffsetMaxMhz: Int16
    public let softMinMhz: UInt16
    public let softMaxMhz: UInt16
    public let dpmMinMhz: UInt16
    public let dpmMaxMhz: UInt16
    public let busyBoostEnabled: Bool
    public let busyBoostActive: Bool
    public let rollbackState: UInt32
    public let rollbackReason: UInt32
    public let uncleanBootCount: UInt32
    public let killSwitch: Bool

    public static func decode(_ bytes: [UInt8]) -> RDNA4OdV2StateSnapshot? {
        guard bytes.count >= RDNA4OdV2ABI.stateSize else { return nil }
        func getU32(_ off: Int) -> UInt32 {
            UInt32(bytes[off])
                | (UInt32(bytes[off + 1]) << 8)
                | (UInt32(bytes[off + 2]) << 16)
                | (UInt32(bytes[off + 3]) << 24)
        }
        func getU16(_ off: Int) -> UInt16 {
            UInt16(bytes[off]) | (UInt16(bytes[off + 1]) << 8)
        }
        func getI16(_ off: Int) -> Int16 {
            Int16(bitPattern: getU16(off))
        }

        var vf: [Int16] = []
        vf.reserveCapacity(RDNA4OdV2ABI.vfZoneCount)
        for i in 0..<RDNA4OdV2ABI.vfZoneCount {
            vf.append(getI16(136 + i * 2))
        }
        return RDNA4OdV2StateSnapshot(
            capsMask: getU32(4),
            v2Caps: getU32(128),
            v2FlagsActive: getU32(132),
            vfOffsetMv: vf,
            vfOffsetMinMv: getI16(148),
            vfOffsetMaxMv: getI16(150),
            gfxclkFoffsetMhz: getI16(152),
            gfxclkFoffsetMinMhz: getI16(154),
            gfxclkFoffsetMaxMhz: getI16(156),
            softMinMhz: getU16(158),
            softMaxMhz: getU16(160),
            dpmMinMhz: getU16(162),
            dpmMaxMhz: getU16(164),
            busyBoostEnabled: bytes[166] != 0,
            busyBoostActive: bytes[167] != 0,
            rollbackState: getU32(168),
            rollbackReason: getU32(172),
            uncleanBootCount: getU32(176),
            killSwitch: getU32(180) != 0
        )
    }
}

public struct GarnetLiveTelemetrySnapshot: Codable, Equatable, Sendable {
    public let gfxclkMhz: UInt32
    public let socclkMhz: UInt32
    public let uclkMhz: UInt32
    public let fclkMhz: UInt32
    public let tempEdgeC: UInt32
    public let tempHotspotC: UInt32
    public let tempMemC: UInt32
    public let socketPowerW: UInt32
    public let boardPowerW: UInt32
    public let gfxActivityPct: UInt32
    public let memActivityPct: UInt32
    public let fanRpm: UInt32
    public let fanPwmPct: UInt32
    public let pcieGen: UInt32
    public let pcieWidth: UInt32
    public let vramTotalBytes: UInt64
    public let vramUsedBytes: UInt64
    public let vramFreeBytes: UInt64
    public let odV2: RDNA4OdV2StateSnapshot?
}

public enum GarnetReadOnlyTelemetryReader {
    /// Results of selector 16: [0] VRAM size, [3] and [5] free bytes of the CPU-visible and the other pool.
    /// Used covers driver reservations too, so that used + free is always the total.
    public static func vramUsage<S: Collection>(_ scalars: S) -> (total: UInt64, used: UInt64, free: UInt64)
    where S.Element == UInt64 {
        let s = Array(scalars)
        guard s.count >= RDNA4OdV2ABI.vramStatsScalars else { return (0, 0, 0) }
        let free = min(s[0], s[3] &+ s[5])
        return (s[0], s[0] - free, free)
    }

    /// Opens the unprivileged 'GRTM' read-only UserClient on macOS and queries live telemetry + OD V2 state.
    public static func readSnapshot(gpuIndex: UInt32 = 0) -> GarnetLiveTelemetrySnapshot? {
        #if canImport(IOKit)
        var iter: io_iterator_t = 0
        guard IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("GarnetDriver"), &iter) == KERN_SUCCESS else {
            return nil
        }
        defer { IOObjectRelease(iter) }

        var svc: io_service_t = 0
        var idx: UInt32 = 0
        while true {
            let cur = IOIteratorNext(iter)
            if cur == 0 { break }
            if idx == gpuIndex {
                svc = cur
                break
            }
            IOObjectRelease(cur)
            idx += 1
        }
        guard svc != 0 else { return nil }
        defer { IOObjectRelease(svc) }

        var conn: io_connect_t = 0
        guard IOServiceOpen(svc, mach_task_self_, RDNA4OdV2ABI.ucTypeTelemetry, &conn) == KERN_SUCCESS,
              conn != 0 else {
            return nil
        }
        defer { IOServiceClose(conn) }

        var metricsBuf = [UInt8](repeating: 0, count: 80)
        var metricsSize = metricsBuf.count
        let mKr = metricsBuf.withUnsafeMutableBytes { ptr in
            IOConnectCallStructMethod(
                conn, RDNA4OdV2ABI.selectorGetTelemetry,
                nil, 0, ptr.baseAddress, &metricsSize
            )
        }
        guard mKr == KERN_SUCCESS, metricsSize >= 80 else { return nil }

        func u32(_ off: Int) -> UInt32 {
            UInt32(metricsBuf[off])
                | (UInt32(metricsBuf[off + 1]) << 8)
                | (UInt32(metricsBuf[off + 2]) << 16)
                | (UInt32(metricsBuf[off + 3]) << 24)
        }

        var vramScalars = [UInt64](repeating: 0, count: RDNA4OdV2ABI.vramStatsScalars)
        var vramCnt = UInt32(vramScalars.count)
        let vKr = IOConnectCallScalarMethod(
            conn, RDNA4OdV2ABI.selectorGetVramStats,
            nil, 0, &vramScalars, &vramCnt
        )
        let vram = vKr == KERN_SUCCESS ? vramUsage(vramScalars.prefix(Int(vramCnt))) : (total: 0, used: 0, free: 0)

        var odBuf = [UInt8](repeating: 0, count: RDNA4OdV2ABI.stateSize)
        var odSize = odBuf.count
        let odKr = odBuf.withUnsafeMutableBytes { ptr in
            IOConnectCallStructMethod(
                conn, RDNA4OdV2ABI.selectorOdV2Get,
                nil, 0, ptr.baseAddress, &odSize
            )
        }
        let odSnap = (odKr == KERN_SUCCESS && odSize >= RDNA4OdV2ABI.stateSize)
            ? RDNA4OdV2StateSnapshot.decode(odBuf)
            : nil

        return GarnetLiveTelemetrySnapshot(
            gfxclkMhz: u32(0),
            socclkMhz: u32(4),
            uclkMhz: u32(8),
            fclkMhz: u32(12),
            tempEdgeC: u32(16),
            tempHotspotC: u32(20),
            tempMemC: u32(24),
            socketPowerW: u32(28),
            boardPowerW: u32(32),
            gfxActivityPct: u32(36),
            memActivityPct: u32(40),
            fanRpm: u32(44),
            fanPwmPct: u32(48),
            pcieGen: u32(52),
            pcieWidth: u32(56),
            vramTotalBytes: vram.total,
            vramUsedBytes: vram.used,
            vramFreeBytes: vram.free,
            odV2: odSnap
        )
        #else
        _ = gpuIndex
        return nil
        #endif
    }

    /// Opens the unprivileged 'GRTM' read-only UserClient (falling back to type 0 if needed)
    /// and paginates kGarnetUcGetUmqSnapshot into a complete per-queue snapshot.
    public static func readUmqSnapshot(gpuIndex: UInt32 = 0) -> RDNA4UmqSnapshot? {
        #if canImport(IOKit)
        var iter: io_iterator_t = 0
        guard IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("GarnetDriver"), &iter) == KERN_SUCCESS else {
            return nil
        }
        defer { IOObjectRelease(iter) }

        var svc: io_service_t = 0
        var idx: UInt32 = 0
        while true {
            let cur = IOIteratorNext(iter)
            if cur == 0 { break }
            if idx == gpuIndex {
                svc = cur
                break
            }
            IOObjectRelease(cur)
            idx += 1
        }
        guard svc != 0 else { return nil }
        defer { IOObjectRelease(svc) }

        var conn: io_connect_t = 0
        var openKr = IOServiceOpen(svc, mach_task_self_, RDNA4OdV2ABI.ucTypeTelemetry, &conn)
        if openKr != KERN_SUCCESS || conn == 0 {
            openKr = IOServiceOpen(svc, mach_task_self_, 0, &conn)
        }
        guard openKr == KERN_SUCCESS, conn != 0 else {
            return nil
        }
        defer { IOServiceClose(conn) }

        var startIndex: UInt32 = 0
        var firstHeader: RDNA4UmqSnapshot?
        var allEntries: [RDNA4UmqQueueInfoSnapshot] = []

        for _ in 0..<16 {
            var buf = [UInt8](repeating: 0, count: RDNA4UmqSnapshotABI.snapshotSize)
            var outSize = buf.count
            var startScalar = UInt64(startIndex)
            let kr = buf.withUnsafeMutableBytes { ptr in
                IOConnectCallMethod(
                    conn, RDNA4UmqSnapshotABI.selectorGetUmqSnapshot,
                    &startScalar, 1, nil, 0,
                    nil, nil, ptr.baseAddress, &outSize
                )
            }
            guard kr == KERN_SUCCESS, outSize >= RDNA4UmqSnapshotABI.snapshotSize,
                  let page = RDNA4UmqSnapshot.decode(buf) else {
                return nil
            }
            if firstHeader == nil {
                firstHeader = page
            }
            allEntries.append(contentsOf: page.entries)
            if page.nextStartIndex == RDNA4UmqSnapshotABI.endSentinel ||
                page.nextStartIndex <= startIndex {
                break
            }
            startIndex = page.nextStartIndex
        }

        guard let hdr = firstHeader else { return nil }
        return RDNA4UmqSnapshot(
            abiVersion: hdr.abiVersion,
            flags: hdr.flags,
            startIndex: 0,
            nextStartIndex: RDNA4UmqSnapshotABI.endSentinel,
            entryCount: UInt32(allEntries.count),
            totalActive: hdr.totalActive,
            totalComputeMapped: hdr.totalComputeMapped,
            totalGfxMapped: hdr.totalGfxMapped,
            totalTombstoned: hdr.totalTombstoned,
            totalUnmapUnconfirmed: hdr.totalUnmapUnconfirmed,
            gangQuantumUs: hdr.gangQuantumUs,
            entries: allEntries
        )
        #else
        _ = gpuIndex
        return nil
        #endif
    }
}

public enum RDNA4UmqSnapshotABI {
    public static let selectorGetUmqSnapshot: UInt32 = 30
    public static let abiVersion: UInt32 = 1
    public static let maxEntries = 60
    public static let endSentinel: UInt32 = 0xFFFF_FFFF
    public static let headerSize = 64
    public static let entrySize = 64
    public static let snapshotSize = headerSize + maxEntries * entrySize

    public static let snapFlagReady: UInt32 = 1 << 0
    public static let snapFlagQuarantined: UInt32 = 1 << 1
    public static let snapFlagS3Quiesced: UInt32 = 1 << 2

    public static let qFlagActive: UInt32 = 1 << 0
    public static let qFlagHwMapped: UInt32 = 1 << 1
    public static let qFlagTombstoned: UInt32 = 1 << 2
    public static let qFlagUnmapUnconfirmed: UInt32 = 1 << 3
    public static let qFlagGartMapped: UInt32 = 1 << 4
    public static let qFlagS3Quiesced: UInt32 = 1 << 5
}

public struct RDNA4UmqQueueInfoSnapshot: Codable, Equatable, Sendable {
    public let slotIndex: UInt32
    public let sessionSlot: UInt32
    public let queueId: UInt32
    public let queueType: UInt32
    public let pid: Int32
    public let doorbellDwordOffset: UInt32
    public let ringSizeBytes: UInt32
    public let flags: UInt32
    public let rptr: UInt64
    public let wptr: UInt64
    public let lastObservedWptr: UInt64
    public let lastObservedComputeWptr: UInt64

    public var isActive: Bool { (flags & RDNA4UmqSnapshotABI.qFlagActive) != 0 }
    public var isHwMapped: Bool { (flags & RDNA4UmqSnapshotABI.qFlagHwMapped) != 0 }
    public var isTombstoned: Bool { (flags & RDNA4UmqSnapshotABI.qFlagTombstoned) != 0 }
    public var isUnmapUnconfirmed: Bool { (flags & RDNA4UmqSnapshotABI.qFlagUnmapUnconfirmed) != 0 }
    public var isGartMapped: Bool { (flags & RDNA4UmqSnapshotABI.qFlagGartMapped) != 0 }
    public var isS3Quiesced: Bool { (flags & RDNA4UmqSnapshotABI.qFlagS3Quiesced) != 0 }

    public var queueTypeName: String {
        guard isActive else { return "-" }
        switch queueType {
        case 0: return "gfx"
        case 1: return "compute"
        default: return "unknown"
        }
    }

    public var pendingDwords: UInt32 {
        guard isActive, ringSizeBytes >= 16384, (ringSizeBytes & (ringSizeBytes - 1)) == 0 else {
            return 0
        }
        let mask = (ringSizeBytes >> 2) &- 1
        return (UInt32(truncatingIfNeeded: wptr) &- UInt32(truncatingIfNeeded: rptr)) & mask
    }
}

public struct RDNA4UmqSnapshot: Codable, Equatable, Sendable {
    public let abiVersion: UInt32
    public let flags: UInt32
    public let startIndex: UInt32
    public let nextStartIndex: UInt32
    public let entryCount: UInt32
    public let totalActive: UInt32
    public let totalComputeMapped: UInt32
    public let totalGfxMapped: UInt32
    public let totalTombstoned: UInt32
    public let totalUnmapUnconfirmed: UInt32
    public let gangQuantumUs: UInt32
    public let entries: [RDNA4UmqQueueInfoSnapshot]

    public var isReady: Bool { (flags & RDNA4UmqSnapshotABI.snapFlagReady) != 0 }
    public var isQuarantined: Bool { (flags & RDNA4UmqSnapshotABI.snapFlagQuarantined) != 0 }
    public var isS3Quiesced: Bool { (flags & RDNA4UmqSnapshotABI.snapFlagS3Quiesced) != 0 }

    public static func decode(_ bytes: [UInt8]) -> RDNA4UmqSnapshot? {
        guard bytes.count >= RDNA4UmqSnapshotABI.snapshotSize else { return nil }
        func getU32(_ off: Int) -> UInt32 {
            UInt32(bytes[off])
                | (UInt32(bytes[off + 1]) << 8)
                | (UInt32(bytes[off + 2]) << 16)
                | (UInt32(bytes[off + 3]) << 24)
        }
        func getI32(_ off: Int) -> Int32 {
            Int32(bitPattern: getU32(off))
        }
        func getU64(_ off: Int) -> UInt64 {
            UInt64(getU32(off)) | (UInt64(getU32(off + 4)) << 32)
        }

        let abiVersion = getU32(0)
        guard abiVersion == RDNA4UmqSnapshotABI.abiVersion else { return nil }
        let entryCount = getU32(16)
        guard entryCount <= UInt32(RDNA4UmqSnapshotABI.maxEntries) else { return nil }

        var entries: [RDNA4UmqQueueInfoSnapshot] = []
        entries.reserveCapacity(Int(entryCount))
        for i in 0..<Int(entryCount) {
            let base = RDNA4UmqSnapshotABI.headerSize + i * RDNA4UmqSnapshotABI.entrySize
            entries.append(RDNA4UmqQueueInfoSnapshot(
                slotIndex: getU32(base + 0),
                sessionSlot: getU32(base + 4),
                queueId: getU32(base + 8),
                queueType: getU32(base + 12),
                pid: getI32(base + 16),
                doorbellDwordOffset: getU32(base + 20),
                ringSizeBytes: getU32(base + 24),
                flags: getU32(base + 28),
                rptr: getU64(base + 32),
                wptr: getU64(base + 40),
                lastObservedWptr: getU64(base + 48),
                lastObservedComputeWptr: getU64(base + 56)
            ))
        }

        return RDNA4UmqSnapshot(
            abiVersion: abiVersion,
            flags: getU32(4),
            startIndex: getU32(8),
            nextStartIndex: getU32(12),
            entryCount: entryCount,
            totalActive: getU32(20),
            totalComputeMapped: getU32(24),
            totalGfxMapped: getU32(28),
            totalTombstoned: getU32(32),
            totalUnmapUnconfirmed: getU32(36),
            gangQuantumUs: getU32(40),
            entries: entries
        )
    }
}
