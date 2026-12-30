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
    public static let selectorOdV2Get: UInt32 = 28
    public static let selectorOdV2Set: UInt32 = 29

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

        var vramScalars = [UInt64](repeating: 0, count: 4)
        var vramCnt: UInt32 = 4
        let vKr = IOConnectCallScalarMethod(
            conn, RDNA4OdV2ABI.selectorGetVramStats,
            nil, 0, &vramScalars, &vramCnt
        )
        let vramTotal = (vKr == KERN_SUCCESS && vramCnt >= 3) ? vramScalars[0] : 0
        let vramUsed = (vKr == KERN_SUCCESS && vramCnt >= 3) ? vramScalars[1] : 0
        let vramFree = (vKr == KERN_SUCCESS && vramCnt >= 3) ? vramScalars[2] : 0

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
            vramTotalBytes: vramTotal,
            vramUsedBytes: vramUsed,
            vramFreeBytes: vramFree,
            odV2: odSnap
        )
        #else
        _ = gpuIndex
        return nil
        #endif
    }
}
