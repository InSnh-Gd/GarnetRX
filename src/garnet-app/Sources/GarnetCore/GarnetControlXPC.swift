// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// SMAppService lifecycle and privileged XPC client for org.garnet.ctl-helper.

import Foundation
#if canImport(ServiceManagement)
import ServiceManagement
#endif
#if canImport(XPC)
import XPC
#endif

public enum GarnetControlHelperStatus: String, Codable, Equatable, Sendable {
    case notRegistered
    case enabled
    case requiresApproval
    case notFound
    case unsupported
}

public enum GarnetControlStatus: Int64, Equatable, Sendable {
    case ok = 0
    case invalidArg = -1
    case abiMismatch = -2
    case notFound = -3
    case notPrivileged = -4
    case unsupported = -5
    case xpcUnavailable = -6
    case ioError = -7
    case rateLimited = -8
    case rollbackLocked = -9

    public var message: String {
        switch self {
        case .ok: return "OK"
        case .invalidArg: return "Invalid control parameter."
        case .abiMismatch: return "Control helper ABI version mismatch."
        case .notFound: return "Target GPU or named SMU profile was not found."
        case .notPrivileged: return "Caller is not authorized by the privileged control helper."
        case .unsupported: return "Operation is not supported on this host."
        case .xpcUnavailable: return "Cannot connect to org.garnet.ctl-helper."
        case .ioError: return "Driver rejected or failed the SMU control write."
        case .rateLimited: return "Control write rate limit exceeded; retry shortly."
        case .rollbackLocked: return "OverDrive V2 automatic rollback is tripped; acknowledge rollback before re-applying."
        }
    }
}

/// 52-byte wire payload matching `garnet_ctl_od_v2_request_t` in `GarnetControlABI.h`.
public struct GarnetControlOdV2WireRequest: Equatable, Sendable {
    public static let wireSize = 52
    public static let fanPoints = 5

    public var op: UInt32
    public var v1Flags: UInt32
    public var v2Flags: UInt32
    public var curveTempC: [UInt8]
    public var curvePwmPct: [UInt8]
    public var zeroRpmEnable: Bool
    public var zeroRpmStopTempC: UInt8
    public var zeroRpmHysteresisC: UInt8
    public var busyBoost: Bool
    public var pptOffsetPct: Int16
    public var vfOffsetMv: [Int16]
    public var gfxclkFoffsetMhz: Int16
    public var softMinMhz: UInt16
    public var softMaxMhz: UInt16

    public init(
        op: UInt32 = RDNA4OdV2ABI.opSetV2,
        v1Flags: UInt32 = 0,
        v2Flags: UInt32 = 0,
        curveTempC: [UInt8] = Array(repeating: 0, count: GarnetControlOdV2WireRequest.fanPoints),
        curvePwmPct: [UInt8] = Array(repeating: 0, count: GarnetControlOdV2WireRequest.fanPoints),
        zeroRpmEnable: Bool = false,
        zeroRpmStopTempC: UInt8 = 0,
        zeroRpmHysteresisC: UInt8 = 0,
        busyBoost: Bool = false,
        pptOffsetPct: Int16 = 0,
        vfOffsetMv: [Int16] = Array(repeating: 0, count: RDNA4OdV2ABI.vfZoneCount),
        gfxclkFoffsetMhz: Int16 = 0,
        softMinMhz: UInt16 = 0,
        softMaxMhz: UInt16 = 0
    ) {
        self.op = op
        self.v1Flags = v1Flags
        self.v2Flags = v2Flags
        self.curveTempC = curveTempC
        self.curvePwmPct = curvePwmPct
        self.zeroRpmEnable = zeroRpmEnable
        self.zeroRpmStopTempC = zeroRpmStopTempC
        self.zeroRpmHysteresisC = zeroRpmHysteresisC
        self.busyBoost = busyBoost
        self.pptOffsetPct = pptOffsetPct
        self.vfOffsetMv = vfOffsetMv
        self.gfxclkFoffsetMhz = gfxclkFoffsetMhz
        self.softMinMhz = softMinMhz
        self.softMaxMhz = softMaxMhz
    }

    public func encode() -> [UInt8]? {
        guard curveTempC.count == Self.fanPoints,
              curvePwmPct.count == Self.fanPoints,
              vfOffsetMv.count == RDNA4OdV2ABI.vfZoneCount else {
            return nil
        }
        if (v2Flags & RDNA4OdV2ABI.flagHasVfOffset) != 0 {
            for mv in vfOffsetMv where mv > 0 || mv < RDNA4OdV2ABI.vfFloorMv {
                return nil
            }
        }
        var buf = [UInt8](repeating: 0, count: Self.wireSize)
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

        putU32(0, UInt32(Self.wireSize))
        putU32(4, op)
        putU32(8, v1Flags)
        putU32(12, v2Flags)
        for i in 0..<Self.fanPoints {
            buf[16 + i] = curveTempC[i]
            buf[21 + i] = curvePwmPct[i]
        }
        buf[26] = zeroRpmEnable ? 1 : 0
        buf[27] = zeroRpmStopTempC
        buf[28] = zeroRpmHysteresisC
        buf[29] = busyBoost ? 1 : 0
        putI16(30, pptOffsetPct)
        for i in 0..<RDNA4OdV2ABI.vfZoneCount {
            putI16(32 + i * 2, vfOffsetMv[i])
        }
        putI16(44, gfxclkFoffsetMhz)
        putU16(46, softMinMhz)
        putU16(48, softMaxMhz)
        return buf
    }
}

public enum GarnetControlXPCClient {
    public static let machServiceName = "org.garnet.ctl-helper"
    public static let daemonPlistName = "org.garnet.ctl-helper.plist"
    public static let abiMajor: UInt64 = 1

    private static let opOdV2Set: UInt64 = 1
    private static let opHdrRefWhiteSet: UInt64 = 3
    private static let opApplyProfile: UInt64 = 4

    public static let builtInProfileNames: [String] = [
        "default",
        "quiet",
        "performance",
    ]

    public static func helperStatus() -> GarnetControlHelperStatus {
        #if canImport(ServiceManagement)
        if #available(macOS 13.0, *) {
            let svc = SMAppService.daemon(plistName: daemonPlistName)
            switch svc.status {
            case .notRegistered: return .notRegistered
            case .enabled: return .enabled
            case .requiresApproval: return .requiresApproval
            case .notFound: return .notFound
            @unknown default: return .notFound
            }
        }
        #endif
        return .unsupported
    }

    public static func registerHelper() -> Result<GarnetControlHelperStatus, Error> {
        #if canImport(ServiceManagement)
        if #available(macOS 13.0, *) {
            let svc = SMAppService.daemon(plistName: daemonPlistName)
            do {
                try svc.register()
                return .success(helperStatus())
            } catch {
                return .failure(error)
            }
        }
        #endif
        return .success(.unsupported)
    }

    public static func unregisterHelper() -> Result<GarnetControlHelperStatus, Error> {
        #if canImport(ServiceManagement)
        if #available(macOS 13.0, *) {
            let svc = SMAppService.daemon(plistName: daemonPlistName)
            do {
                try svc.unregister()
                return .success(helperStatus())
            } catch {
                return .failure(error)
            }
        }
        #endif
        return .success(.unsupported)
    }

    /// Best-effort unregister used during uninstall and downgrade preparation.
    public static func unregisterHelperIfPresent() -> GarnetControlHelperStatus {
        let cur = helperStatus()
        guard cur == .enabled || cur == .requiresApproval else { return cur }
        switch unregisterHelper() {
        case .success(let next): return next
        case .failure: return helperStatus()
        }
    }

    /// Sends a named SMU profile switch (`op=4`) to `org.garnet.ctl-helper` over Mach XPC.
    public static func applyNamedProfile(_ name: String, gpuIndex: UInt32 = 0) -> (applied: Bool, message: String) {
        guard GarnetURLRoute.isValidProfileName(name) else {
            return (false, "Invalid profile name.")
        }
        let status = helperStatus()
        if status == .requiresApproval || status == .notRegistered || status == .unsupported {
            return (false, "Privileged control helper is not active (\(status.rawValue)).")
        }
        let rc = sendXPCRequest(op: opApplyProfile, gpuIndex: gpuIndex) { msg in
            #if canImport(XPC)
            name.withCString { cStr in
                xpc_dictionary_set_string(msg, "profile", cStr)
            }
            #endif
        }
        if rc == .ok {
            return (true, "Applied profile \(name).")
        }
        return (false, rc.message)
    }

    /// Sends a 52-byte OverDrive V2 request (`op=1`) to `org.garnet.ctl-helper` over Mach XPC.
    public static func setOdV2(_ request: GarnetControlOdV2WireRequest, gpuIndex: UInt32 = 0) -> (applied: Bool, status: GarnetControlStatus, message: String) {
        guard let wire = request.encode() else {
            return (false, .invalidArg, GarnetControlStatus.invalidArg.message)
        }
        let helper = helperStatus()
        if helper == .requiresApproval || helper == .notRegistered || helper == .unsupported {
            return (false, .xpcUnavailable, "Privileged control helper is not active (\(helper.rawValue)).")
        }
        let rc = sendXPCRequest(op: opOdV2Set, gpuIndex: gpuIndex) { msg in
            #if canImport(XPC)
            wire.withUnsafeBytes { raw in
                xpc_dictionary_set_data(msg, "payload", raw.baseAddress, raw.count)
            }
            #endif
        }
        return (rc == .ok, rc, rc == .ok ? "OverDrive V2 settings applied." : rc.message)
    }

    public static func resetOdStock(gpuIndex: UInt32 = 0) -> (applied: Bool, status: GarnetControlStatus, message: String) {
        let req = GarnetControlOdV2WireRequest(op: RDNA4OdV2ABI.opResetStock)
        return setOdV2(req, gpuIndex: gpuIndex)
    }

    public static func ackOdRollback(gpuIndex: UInt32 = 0) -> (applied: Bool, status: GarnetControlStatus, message: String) {
        let req = GarnetControlOdV2WireRequest(
            op: RDNA4OdV2ABI.opSetV2,
            v2Flags: RDNA4OdV2ABI.flagAckRollback
        )
        return setOdV2(req, gpuIndex: gpuIndex)
    }

    #if canImport(XPC)
    private static func sendXPCRequest(
        op: UInt64,
        gpuIndex: UInt32,
        populate: (xpc_object_t) -> Void
    ) -> GarnetControlStatus {
        let conn = machServiceName.withCString { svc in
            xpc_connection_create_mach_service(svc, nil, UInt64(XPC_CONNECTION_MACH_SERVICE_PRIVILEGED))
        }
        xpc_connection_set_event_handler(conn) { _ in }
        xpc_connection_resume(conn)
        defer { xpc_connection_cancel(conn) }

        let msg = xpc_dictionary_create(nil, nil, 0)
        xpc_dictionary_set_uint64(msg, "abi_major", abiMajor)
        xpc_dictionary_set_uint64(msg, "op", op)
        xpc_dictionary_set_uint64(msg, "gpu_index", UInt64(gpuIndex))
        populate(msg)

        let reply = xpc_connection_send_message_with_reply_sync(conn, msg)
        guard xpc_get_type(reply) == XPC_TYPE_DICTIONARY else {
            return .xpcUnavailable
        }
        if xpc_dictionary_get_value(reply, "status") == nil {
            return .xpcUnavailable
        }
        let raw = xpc_dictionary_get_int64(reply, "status")
        return GarnetControlStatus(rawValue: raw) ?? .ioError
    }
    #else
    private static func sendXPCRequest(
        op: UInt64,
        gpuIndex: UInt32,
        populate: (Any) -> Void
    ) -> GarnetControlStatus {
        _ = (op, gpuIndex, populate)
        return .unsupported
    }
    #endif
}
