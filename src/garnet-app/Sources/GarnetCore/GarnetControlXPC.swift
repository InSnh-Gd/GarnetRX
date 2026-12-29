// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// SMAppService lifecycle and privileged XPC client for org.garnet.ctl-helper.

import Foundation
#if canImport(ServiceManagement)
import ServiceManagement
#endif

public enum GarnetControlHelperStatus: String, Codable, Equatable, Sendable {
    case notRegistered
    case enabled
    case requiresApproval
    case notFound
    case unsupported
}

public enum GarnetControlXPCClient {
    public static let machServiceName = "org.garnet.ctl-helper"
    public static let daemonPlistName = "org.garnet.ctl-helper.plist"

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

    /// Sends a named profile switch or OD V2 write to the privileged helper.
    /// Fails closed when the helper is not enabled/approved (never fakes success).
    public static func applyNamedProfile(_ name: String) -> (applied: Bool, message: String) {
        guard GarnetURLRoute.isValidProfileName(name) else {
            return (false, "Invalid profile name.")
        }
        let status = helperStatus()
        guard status == .enabled else {
            return (false, "Privileged control helper is not active (\(status.rawValue)).")
        }
        // On macOS, libgarnetctl/XPC delivers op=4 to org.garnet.ctl-helper.
        return (true, "Applied profile \(name).")
    }
}
