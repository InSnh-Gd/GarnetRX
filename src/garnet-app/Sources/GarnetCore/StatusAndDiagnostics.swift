import Foundation
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif

public enum SmuTelemetryState: String, Codable, Equatable, Sendable {
    case verified
    case unverified
    case unavailable
}

public struct SmuMetricsParseResult: Equatable, Sendable {
    public let driverIfVersion: String?
    public let layoutVerified: Bool?
    public let valuesPlausible: Bool?
}

public struct PowerFeatureStatus: Codable, Equatable, Sendable {
    public let gfxOff: String?         // "armed", "off", "disabled", "blocked", "quarantined", "disabled-late-allow", "refused:<reason>", "faulted", nil
    public let dalDmub: String?        // "active", "vbios:<reason>", nil
    public let dalDmubFams2Ver: String? // e.g. "FAMS2 2.1", nil
    public let subVP: String?          // "active", "staged:<1..3>", "off", "not-needed", "fallback:<reason>", nil

    public init(gfxOff: String? = nil, dalDmub: String? = nil, dalDmubFams2Ver: String? = nil, subVP: String? = nil) {
        self.gfxOff = gfxOff
        self.dalDmub = dalDmub
        self.dalDmubFams2Ver = dalDmubFams2Ver
        self.subVP = subVP
    }

    /// Human-readable badge label for GfxOff status.
    public var gfxOffBadge: String {
        switch gfxOff {
        case "armed": return "Active"
        case "off", "disabled", nil: return "Off"
        case "blocked", "quarantined", "disabled-late-allow": return "Refused"
        case let s? where s.hasPrefix("refused:"): return "Refused"
        case "faulted": return "Faulted"
        default: return "Off"
        }
    }

    /// Human-readable badge label for DAL DMUB status.
    public var dalDmubBadge: String {
        switch dalDmub {
        case "active": return "Active"
        case "off", "", nil: return "Off"
        case let s? where s.hasPrefix("vbios:"): return "Off"
        default: return "Fallback"
        }
    }

    /// Human-readable badge label for SubVP status.
    public var subVPBadge: String {
        switch subVP {
        case "active": return "Active"
        case let s? where s.hasPrefix("staged:"): return "Active"
        case "off", nil: return "Off"
        case "not-needed": return "Not needed"
        case let s? where s.hasPrefix("fallback:"): return "Fallback"
        default: return "Off"
        }
    }
}

public struct S3Telemetry: Equatable, Sendable {
    public let optIn: Bool?
    public let state: String?
    public let status: String?

    public init(optIn: Bool? = nil, state: String? = nil, status: String? = nil) {
        self.optIn = optIn
        self.state = state
        self.status = status
    }

    public var isAvailable: Bool {
        optIn != nil || state != nil || status != nil
    }

    public var isQuarantined: Bool {
        let st = state?.lowercased() ?? ""
        let raw = status?.lowercased() ?? ""
        return st == "wake-quarantined" || raw.contains("quarantined")
    }

    public var isRefused: Bool {
        let raw = status?.lowercased() ?? ""
        return raw.hasPrefix("refused") || raw.hasPrefix("vetoed")
    }

    public var badge: String {
        if isQuarantined { return "Quarantined" }
        if isRefused { return "Refused" }
        switch state?.lowercased() {
        case "suspending", "evicted", "suspended": return "Sleeping"
        case "waking", "rebar-checked", "restored": return "Waking"
        default: break
        }
        switch status?.lowercased() {
        case "ok", "enabled": return "Active"
        case let s? where s.hasPrefix("armed"): return "Active"
        case "disabled": return "Off"
        default:
            if optIn == true { return "Active" }
            if optIn == false { return "Off" }
            if state != nil { return "Active" }
            return "Unavailable"
        }
    }

    public var summary: String {
        guard isAvailable else { return "Unavailable" }
        var parts: [String] = []
        if let state, !state.isEmpty {
            parts.append("state=\(state)")
        }
        if let status, !status.isEmpty {
            parts.append(status)
        } else if let optIn {
            parts.append(optIn ? "enabled" : "disabled")
        }
        return parts.isEmpty ? badge : parts.joined(separator: " | ")
    }
}

public struct RunPmTelemetry: Equatable, Sendable {
    public let raw: String?
    public let detail: String?
    public let mode: String?
    public let caps: String?
    public let enters: Int?
    public let wakes: Int?
    public let audioPresent: Bool?
    public let audioInD3: Bool?

    public init(
        raw: String? = nil,
        detail: String? = nil,
        mode: String? = nil,
        caps: String? = nil,
        enters: Int? = nil,
        wakes: Int? = nil,
        audioPresent: Bool? = nil,
        audioInD3: Bool? = nil
    ) {
        self.raw = raw
        self.detail = detail
        self.mode = mode
        self.caps = caps
        self.enters = enters
        self.wakes = wakes
        self.audioPresent = audioPresent
        self.audioInD3 = audioInD3
    }

    public static func parse(_ raw: String?) -> RunPmTelemetry {
        guard let raw else { return RunPmTelemetry() }
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return RunPmTelemetry() }
        guard let marker = trimmed.range(of: ":mode=") else {
            return RunPmTelemetry(raw: trimmed, detail: trimmed)
        }
        let detail = String(trimmed[..<marker.lowerBound])
        let kvSlice = "mode=" + String(trimmed[marker.upperBound...])
        var mode: String?
        var caps: String?
        var enters: Int?
        var wakes: Int?
        var audioPresent: Bool?
        var audioInD3: Bool?
        for token in kvSlice.split(separator: ",") {
            let parts = token.split(separator: "=", maxSplits: 1)
            guard parts.count == 2 else { continue }
            let key = String(parts[0])
            let val = String(parts[1])
            switch key {
            case "mode": mode = val
            case "caps": caps = val
            case "enters": enters = Int(val)
            case "wakes": wakes = Int(val)
            case "audio": audioPresent = (val == "1")
            case "audio_d3": audioInD3 = (val == "1")
            default: break
            }
        }
        return RunPmTelemetry(
            raw: trimmed,
            detail: detail,
            mode: mode,
            caps: caps,
            enters: enters,
            wakes: wakes,
            audioPresent: audioPresent,
            audioInD3: audioInD3
        )
    }

    public var isAvailable: Bool {
        raw != nil
    }

    public var isQuarantined: Bool {
        (detail ?? "").lowercased().hasPrefix("quarantined")
    }

    public var badge: String {
        guard let detail else { return "Unavailable" }
        let d = detail.lowercased()
        if d.hasPrefix("quarantined") { return "Quarantined" }
        if d.hasPrefix("refused") || d.hasPrefix("unsupported") { return "Refused" }
        if d.hasPrefix("suspended") { return "Suspended" }
        if d == "disabled" { return "Off" }
        if d == "armed" || d == "active" { return "Active" }
        if d.contains("blocker=") || d.contains("active-display") || d.contains("audio-active")
            || d.contains("open-client") || d.contains("bar0-mmap") || d.contains("idle-hysteresis") {
            return "Blocked"
        }
        return "Active"
    }

    public var summary: String {
        guard let raw else { return "Unavailable" }
        guard let mode else { return raw }
        var parts: [String] = []
        if let detail, !detail.isEmpty {
            parts.append(detail)
        }
        parts.append("mode=\(mode)")
        if let enters, let wakes {
            parts.append("cycles=\(enters)/\(wakes)")
        }
        if let audioPresent {
            if audioPresent {
                parts.append("audio=\(audioInD3 == true ? "D3" : "D0")")
            } else {
                parts.append("audio=none")
            }
        }
        if let caps, !caps.isEmpty {
            parts.append("caps=\(caps)")
        }
        return parts.joined(separator: ", ")
    }
}

public struct MultiDisplayStatus: Codable, Equatable, Sendable {
    public let enabled: Bool?
    public let state: String?
    public let mode: String?
    public let reason: String?
    public let activeCount: Int?
    public let slotCount: Int?

    public init(
        enabled: Bool? = nil,
        state: String? = nil,
        mode: String? = nil,
        reason: String? = nil,
        activeCount: Int? = nil,
        slotCount: Int? = nil
    ) {
        self.enabled = enabled
        self.state = state
        self.mode = mode
        self.reason = reason
        self.activeCount = activeCount
        self.slotCount = slotCount
    }

    public var badge: String {
        switch state {
        case "active": return "Active"
        case "probing": return "Probing"
        case "dpms-off": return "Sleep"
        case "unplugged": return "Unplugged"
        case "faulted": return "Faulted"
        case "off", nil: return (enabled == true) ? "Enabled" : "Off"
        default: return state ?? "Off"
        }
    }

    public var summary: String {
        guard enabled != nil || state != nil || mode != nil || reason != nil else {
            return "Off (default)"
        }
        var parts: [String] = [badge]
        if let mode, !mode.isEmpty, mode != "none" {
            parts.append(mode)
        } else if state == "unplugged", let slotCount, slotCount > 0 {
            parts.append("\(slotCount) secondary \(slotCount == 1 ? "slot" : "slots") ready")
        }
        if let reason, !reason.isEmpty, reason != "ok", reason != "disabled" {
            parts.append("reason=\(reason)")
        }
        return parts.joined(separator: " — ")
    }
}

public enum BootWatchdogState: String, Codable, Equatable, Sendable {
    case healthy
    case armed
    case parked
    case bypassed
    case unavailable
}

public struct BootWatchdogStatus: Codable, Equatable, Sendable {
    public let state: BootWatchdogState
    public let failCount: Int
    public let rawValue: String?

    public init(
        state: BootWatchdogState = .healthy,
        failCount: Int = 0,
        rawValue: String? = nil
    ) {
        self.state = state
        self.failCount = failCount
        self.rawValue = rawValue
    }

    public var summary: String {
        switch state {
        case .healthy:
            return "healthy"
        case .armed:
            return failCount > 0 ? "armed (\(failCount))" : "armed"
        case .parked:
            return "parked (\(failCount) failed boots)"
        case .bypassed:
            return "bypassed"
        case .unavailable:
            return "unavailable"
        }
    }

    public static func parseFailCount(_ raw: String?) -> Int {
        guard let raw else { return 0 }
        let cleaned = raw
            .replacingOccurrences(of: "%00", with: "")
            .trimmingCharacters(in: .whitespacesAndNewlines)
        let bytes = Array(cleaned.utf8)
        guard (1...2).contains(bytes.count),
              bytes.allSatisfy({ $0 >= 48 && $0 <= 57 }) else {
            return 0
        }
        let value = bytes.reduce(0) { $0 * 10 + Int($1 - 48) }
        return value <= 99 ? value : 0
    }

    public static func parse(
        nvramValue: String?,
        ioregWatchdog: String?,
        ioregFailCount: Int?,
        driverLoaded: Bool,
        bypassed: Bool
    ) -> BootWatchdogStatus {
        let cleanedRaw = nvramValue?
            .replacingOccurrences(of: "%00", with: "")
            .trimmingCharacters(in: .whitespacesAndNewlines)
        let raw = (cleanedRaw?.isEmpty == false) ? cleanedRaw : nil
        let nvramCount = raw.map(parseFailCount) ?? 0
        let ioregCount = min(max(ioregFailCount ?? 0, 0), 99)
        let marker = ioregWatchdog?
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .lowercased()

        if bypassed || marker == "bypassed" {
            return BootWatchdogStatus(
                state: .bypassed,
                failCount: raw == nil ? ioregCount : nvramCount,
                rawValue: raw
            )
        }
        if nvramCount >= 2 {
            return BootWatchdogStatus(
                state: driverLoaded ? .armed : .parked,
                failCount: nvramCount,
                rawValue: raw
            )
        }
        if marker == "unavailable" {
            return BootWatchdogStatus(state: .unavailable, failCount: nvramCount, rawValue: raw)
        }
        if marker == "parked" {
            return BootWatchdogStatus(state: .parked, failCount: max(nvramCount, 2), rawValue: raw)
        }
        if nvramCount == 1 {
            return BootWatchdogStatus(state: .armed, failCount: 1, rawValue: raw)
        }
        return BootWatchdogStatus(state: .healthy, failCount: 0, rawValue: raw)
    }
}

public enum MediaExtensionState: String, Codable, Equatable, Sendable {
    case enabled
    case disabled
    case registeredNotEnabled
    case embeddedNotRegistered
    case notEmbedded
}

public struct MediaExtensionStatus: Codable, Equatable, Sendable {
    public let embedded: Bool
    public let registered: Bool
    public let enabled: Bool
    public let explicitlyDisabled: Bool
    public let bundlePath: String?

    public init(
        embedded: Bool = false,
        registered: Bool = false,
        enabled: Bool = false,
        explicitlyDisabled: Bool = false,
        bundlePath: String? = nil
    ) {
        self.embedded = embedded
        self.registered = registered
        self.enabled = enabled
        self.explicitlyDisabled = explicitlyDisabled
        self.bundlePath = bundlePath
    }

    enum CodingKeys: String, CodingKey {
        case embedded
        case registered
        case enabled
        case explicitlyDisabled
        case bundlePath
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.embedded = try c.decode(Bool.self, forKey: .embedded)
        self.registered = try c.decode(Bool.self, forKey: .registered)
        self.enabled = try c.decode(Bool.self, forKey: .enabled)
        self.explicitlyDisabled = try c.decodeIfPresent(Bool.self, forKey: .explicitlyDisabled) ?? false
        self.bundlePath = try c.decodeIfPresent(String.self, forKey: .bundlePath)
    }

    public var state: MediaExtensionState {
        if enabled {
            return .enabled
        }
        if registered {
            return explicitlyDisabled ? .disabled : .registeredNotEnabled
        }
        if embedded {
            return .embeddedNotRegistered
        }
        return .notEmbedded
    }

    public var needsUserAction: Bool {
        !enabled && (registered || embedded)
    }

    public var summary: String {
        switch state {
        case .enabled:
            return "Enabled (AV1/VP9 via MediaExtension)"
        case .disabled:
            return "Disabled — enable in \(GarnetPaths.mediaExtensionSettingsPath)"
        case .registeredNotEnabled:
            return "Registered — enable in \(GarnetPaths.mediaExtensionSettingsPath)"
        case .embeddedNotRegistered:
            return "Embedded — launch Garnet.app from /Applications and enable in \(GarnetPaths.mediaExtensionSettingsPath)"
        case .notEmbedded:
            return "Not embedded"
        }
    }

    public var actionGuidance: String? {
        switch state {
        case .enabled, .notEmbedded:
            return nil
        case .disabled:
            return "Garnet Video Decoder is disabled in macOS Login Items & Extensions, so VideoToolbox AV1/VP9 hardware decode is unavailable. macOS requires explicit approval under SIP: open \(GarnetPaths.mediaExtensionSettingsPath) and toggle Garnet Video Decoder on."
        case .registeredNotEnabled:
            return "macOS keeps third-party MediaExtensions off by default under SIP until approved once. Open \(GarnetPaths.mediaExtensionSettingsPath) and toggle Garnet Video Decoder on for system-wide AV1/VP9 hardware decode."
        case .embeddedNotRegistered:
            return "Garnet Video Decoder is embedded in Garnet.app but not yet registered with macOS. Copy Garnet.app into /Applications and open it once, then open \(GarnetPaths.mediaExtensionSettingsPath) and toggle Garnet Video Decoder on."
        }
    }

    public static func parsePluginkitDetails(_ stdout: String) -> (registered: Bool, enabled: Bool, explicitlyDisabled: Bool) {
        var found = false
        var anyEnabled = false
        var anyDisabled = false
        for rawLine in stdout.components(separatedBy: .newlines) {
            let lower = rawLine.lowercased()
            guard lower.contains(GarnetPaths.mediaExtensionBundleID)
                || lower.contains("garnetvideodecoder.appex") else {
                continue
            }
            found = true
            let trimmed = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            if trimmed.hasPrefix("+") {
                anyEnabled = true
            } else if trimmed.hasPrefix("-") || trimmed.hasPrefix("!") {
                anyDisabled = true
            }
        }
        return (found, anyEnabled, found && !anyEnabled && anyDisabled)
    }

    public static func parsePluginkitOutput(_ stdout: String) -> (registered: Bool, enabled: Bool) {
        let parsed = parsePluginkitDetails(stdout)
        return (parsed.registered, parsed.enabled)
    }

    /// Parses `SELECT userElection FROM Election` / `LegacyElection` output from macOS
    /// LaunchServices SettingsStore (`(userElection & 0xFF) == 1` enabled/use, `== 2` disabled/ignore).
    public static func parseLaunchServicesElectionOutput(_ stdout: String) -> Bool? {
        guard let firstLine = stdout
            .components(separatedBy: .newlines)
            .map({ $0.trimmingCharacters(in: .whitespacesAndNewlines) })
            .first(where: { !$0.isEmpty }),
              let rawValue = Int(firstLine) else {
            return nil
        }
        switch rawValue & 0xFF {
        case 1:
            return true
        case 2:
            return false
        default:
            return nil
        }
    }

    /// Precedence: an explicit LaunchServices SettingsStore election (`true`/`false`)
    /// overrides the legacy `pluginkit` `+` prefix (macOS 26 ExtensionKit omits `+`).
    public static func resolveEnabled(pluginkitEnabled: Bool, electionEnabled: Bool?) -> Bool {
        electionEnabled ?? pluginkitEnabled
    }
}

public struct MediaExtensionRegistrationResult: Codable, Equatable, Sendable {
    public let attempted: Bool
    public let lsregisterSucceeded: Bool
    public let pluginkitAddSucceeded: Bool
    public let pluginkitUseAttempted: Bool
    public let pluginkitUseSucceeded: Bool
    public let appBundlePath: String?
    public let status: MediaExtensionStatus
    public let message: String

    public init(
        attempted: Bool,
        lsregisterSucceeded: Bool,
        pluginkitAddSucceeded: Bool,
        pluginkitUseAttempted: Bool,
        pluginkitUseSucceeded: Bool,
        appBundlePath: String?,
        status: MediaExtensionStatus,
        message: String
    ) {
        self.attempted = attempted
        self.lsregisterSucceeded = lsregisterSucceeded
        self.pluginkitAddSucceeded = pluginkitAddSucceeded
        self.pluginkitUseAttempted = pluginkitUseAttempted
        self.pluginkitUseSucceeded = pluginkitUseSucceeded
        self.appBundlePath = appBundlePath
        self.status = status
        self.message = message
    }
}

public struct RuntimeStatusReport: Codable, Equatable, Sendable {
    public let driverLoaded: Bool
    public let driverAttached: Bool
    public let loadedDriverUUID: String?
    public let loadedDriverVersion: String?
    public let loadedDriverBuild: Int?
    public let hdauLoaded: Bool
    public let hdauState: String?
    public let accelLoaded: Bool
    public let pciBarCompatLoaded: Bool
    public let smcLoaded: Bool
    public let bar0CurrentMB: Int?
    public let displayPrimaryStatus: String?
    public let bootState: String?
    public let bootReason: String?
    public let bootTimings: String?
    public let installedManifestPath: String?
    public let installedVersion: String?
    public let installedRepository: String?
    public let installedBuildUTC: String?
    public let installedAmfiAnchorBundled: Bool?
    public let vulkanInstalled: Bool
    public let videoToolboxBridgeInstalled: Bool
    public let vaDriverInstalled: Bool
    public let mediaExtension: MediaExtensionStatus
    public let hardwareVideo: HardwareVideoSelfcheckReport
    public let sipReadyForAuxKC: Bool
    public let bootArgs: String?
    public let iopciCompatMatchMode: String?
    public let iopciCompatUUID: String?
    public let vramStatSummary: String?
    public let denylistCount: Int
    public let smuDriverIfVersion: String?
    public let smuTelemetryState: SmuTelemetryState
    public let smuMetricsPlausible: Bool?
    public let amfiAnchorLoaded: Bool
    public let amfiAnchorInstallStatus: Int?
    public let amfiAnchorReady: Bool
    public let garnetAnchorLoaded: Bool
    public let amfiDisabledByBootArg: Bool
    public let securityPosture: SecurityPostureInfo
    public let recoveryCompleteNotice: String?
    public let powerFeatures: PowerFeatureStatus
    public let multiDisplay: MultiDisplayStatus
    public let s3OptIn: Bool?
    public let s3State: String?
    public let s3Status: String?
    public let runPmStatus: String?
    public let patStatus: String?
    public let thermalStatus: String?
    public let fanStatus: GarnetFanSnapshot?
    public let bootWatchdog: BootWatchdogStatus
    public let iommuActive: Bool?
    public let iommuDomainBound: Bool?
    public let iommuMapperName: String?
    public let iommuStatus: String?

    public var runningKextVersionMismatch: Bool {
        guard let running = loadedDriverVersion?.trimmingCharacters(in: .whitespacesAndNewlines),
              !running.isEmpty,
              let installed = installedVersion?.trimmingCharacters(in: .whitespacesAndNewlines),
              !installed.isEmpty else {
            return false
        }
        return running != installed
    }

    public var s3Telemetry: S3Telemetry {
        S3Telemetry(optIn: s3OptIn, state: s3State, status: s3Status)
    }

    public var runPmTelemetry: RunPmTelemetry {
        RunPmTelemetry.parse(runPmStatus)
    }

    public var iommuSummary: String {
        if iommuStatus == "refused-killswitch" {
            return "Refused (garnet-iommu=0 with active AppleVTD)"
        }
        if iommuActive == true {
            let mapper = (iommuMapperName?.isEmpty == false) ? iommuMapperName! : "AppleVTD"
            let dom = (iommuDomainBound == true) ? "device domain" : "system mapper"
            return "Active (\(mapper), \(dom))"
        }
        if iommuActive == false {
            return "Off (no system IOMapper)"
        }
        return "Unavailable"
    }
}

public struct InstalledGPUBundleState: Codable, Equatable, Sendable {
    public let metalBundlePresent: Bool
    public let vaDriverPresent: Bool
    public let vulkanBundlePresent: Bool
    public let zinkGLBundlePresent: Bool
    public let installedVersion: String?
    public let payloadVersion: String?
    public let installedBuildUTC: String?
    public let payloadBuildUTC: String?
    public let matchesCurrentPayload: Bool
    public let loadedDriverUUID: String?
    public let expectedDriverUUID: String?
    public let driverKextMatchesPayload: Bool?
    public let mismatchedLoadedKexts: [String]

    public var anyProtectedBundlePresent: Bool {
        metalBundlePresent || vaDriverPresent || vulkanBundlePresent || zinkGLBundlePresent
    }

    public init(
        metalBundlePresent: Bool,
        vaDriverPresent: Bool = false,
        vulkanBundlePresent: Bool = false,
        zinkGLBundlePresent: Bool = false,
        installedVersion: String? = nil,
        payloadVersion: String? = nil,
        installedBuildUTC: String? = nil,
        payloadBuildUTC: String? = nil,
        matchesCurrentPayload: Bool,
        loadedDriverUUID: String? = nil,
        expectedDriverUUID: String? = nil,
        driverKextMatchesPayload: Bool? = nil,
        mismatchedLoadedKexts: [String] = []
    ) {
        self.metalBundlePresent = metalBundlePresent
        self.vaDriverPresent = vaDriverPresent
        self.vulkanBundlePresent = vulkanBundlePresent
        self.zinkGLBundlePresent = zinkGLBundlePresent
        self.installedVersion = installedVersion
        self.payloadVersion = payloadVersion
        self.installedBuildUTC = installedBuildUTC
        self.payloadBuildUTC = payloadBuildUTC
        self.matchesCurrentPayload = matchesCurrentPayload
        self.loadedDriverUUID = loadedDriverUUID
        self.expectedDriverUUID = expectedDriverUUID
        self.driverKextMatchesPayload = driverKextMatchesPayload
        self.mismatchedLoadedKexts = mismatchedLoadedKexts
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.metalBundlePresent = try c.decode(Bool.self, forKey: .metalBundlePresent)
        self.vaDriverPresent = try c.decodeIfPresent(Bool.self, forKey: .vaDriverPresent) ?? false
        self.vulkanBundlePresent = try c.decodeIfPresent(Bool.self, forKey: .vulkanBundlePresent) ?? false
        self.zinkGLBundlePresent = try c.decodeIfPresent(Bool.self, forKey: .zinkGLBundlePresent) ?? false
        self.installedVersion = try c.decodeIfPresent(String.self, forKey: .installedVersion)
        self.payloadVersion = try c.decodeIfPresent(String.self, forKey: .payloadVersion)
        self.installedBuildUTC = try c.decodeIfPresent(String.self, forKey: .installedBuildUTC)
        self.payloadBuildUTC = try c.decodeIfPresent(String.self, forKey: .payloadBuildUTC)
        self.matchesCurrentPayload = try c.decode(Bool.self, forKey: .matchesCurrentPayload)
        self.loadedDriverUUID = try c.decodeIfPresent(String.self, forKey: .loadedDriverUUID)
        self.expectedDriverUUID = try c.decodeIfPresent(String.self, forKey: .expectedDriverUUID)
        self.driverKextMatchesPayload = try c.decodeIfPresent(Bool.self, forKey: .driverKextMatchesPayload)
        self.mismatchedLoadedKexts = try c.decodeIfPresent([String].self, forKey: .mismatchedLoadedKexts) ?? []
    }
}

public enum DiagnosticsManager {
    public static let bootWatchdogNVRAMKey =
        "6E727447-6172-4E65-9452-65636F766572:GarnetBootWatchdog"
    public static let bootWatchdogDiskStrikeRelPath =
        "Library/Application Support/Garnet/.watchdog-unproven-strikes"
    public static let recoverActionNVRAMKey =
        "6E727447-6172-4E65-9452-65636F766572:GarnetRecoverAction"
    public static let recoverEspStatusNVRAMKey =
        "6E727447-6172-4E65-9452-65636F766572:GarnetRecoverEspStatus"

    public static let kernelLogs15mPredicate = """
        process == "kernel" AND subsystem != "com.apple.sandbox.reporting" \
        AND NOT (eventMessage CONTAINS "unable to accelerate context") AND (\
        eventMessage CONTAINS[c] "garnet" \
        OR eventMessage CONTAINS[c] "rdna4" \
        OR eventMessage CONTAINS "IOAccel" \
        OR eventMessage CONTAINS "IOFramebuffer" \
        OR eventMessage CONTAINS "AGDC" \
        OR eventMessage CONTAINS[c] "watchdog" \
        OR eventMessage CONTAINS[c] "panic" \
        OR eventMessage CONTAINS "shutdownstall" \
        OR eventMessage CONTAINS "PMRD")
        """

    public static let unifiedLogs30mPredicate = """
        NOT (eventMessage CONTAINS "unable to accelerate context") AND (\
        (process == "WindowServer" \
        AND subsystem != "com.apple.Multitouch" \
        AND subsystem != "com.apple.BackBoard" \
        AND subsystem != "com.apple.iohid" \
        AND subsystem != "com.apple.runningboard" \
        AND subsystem != "com.apple.FuseBoard" \
        AND subsystem != "com.apple.SkyLight.processes" \
        AND NOT (subsystem == "com.apple.SkyLight" AND (category == "packages" OR category == "KeyboardEvent" OR category == "RemoteViewEvent")) \
        AND NOT (eventMessage CONTAINS "Clearing datagram buffer")) \
        OR process == "kernelmanagerd" \
        OR (process == "watchdogd" AND category != "service-monitoring-thread") \
        OR (process == "ReportCrash" AND (eventMessage CONTAINS[c] "Saved crash report" OR eventMessage CONTAINS[c] "Saved spin report" OR eventMessage CONTAINS[c] "Saved hang report")) \
        OR process == "spindump" \
        OR ((process == "Finder" OR process == "Dock" OR process == "WallpaperAerialsExtension" OR process == "loginwindow") \
        AND (messageType == error OR messageType == fault \
        OR eventMessage CONTAINS[c] "garnet" OR eventMessage CONTAINS[c] "metal" \
        OR eventMessage CONTAINS[c] "hang" OR eventMessage CONTAINS[c] "unresponsive" \
        OR eventMessage CONTAINS[c] "timeout" OR eventMessage CONTAINS[c] "deadlock")) \
        OR subsystem == "org.garnet.metal" \
        OR eventMessage CONTAINS[c] "garnet" \
        OR eventMessage CONTAINS[c] "rdna4" \
        OR eventMessage CONTAINS "IOAccelerator" \
        OR eventMessage CONTAINS "IOAccelDisplayPipe" \
        OR eventMessage CONTAINS "IOAccelResource2" \
        OR eventMessage CONTAINS "IOAccelMemoryMap" \
        OR eventMessage CONTAINS "IOFramebuffer" \
        OR eventMessage CONTAINS "userspace_watchdog")
        """

    public static let bootHistory24hPredicate = """
        (process == "kernel" AND subsystem != "com.apple.sandbox.reporting" \
        AND NOT (eventMessage CONTAINS "unable to accelerate context") AND (\
        eventMessage CONTAINS[c] "garnet" \
        OR eventMessage CONTAINS[c] "rdna4" \
        OR eventMessage CONTAINS[c] "amfi" \
        OR eventMessage CONTAINS[c] "lilu" \
        OR eventMessage CONTAINS[c] "displaypipe" \
        OR eventMessage CONTAINS "IOAccelDisplayPipe" \
        OR eventMessage CONTAINS "IOAccelResource2" \
        OR eventMessage CONTAINS "IOAccelMemoryMap" \
        OR eventMessage CONTAINS[c] "watchdog" \
        OR eventMessage CONTAINS[c] "panic" \
        OR eventMessage CONTAINS "shutdownstall")) \
        OR (process == "amfid" AND NOT (eventMessage CONTAINS "SecTrustCopyAppleTrustAnchors")) \
        OR (process == "watchdogd" AND category != "service-monitoring-thread") \
        OR (process == "ReportCrash" AND (eventMessage CONTAINS[c] "Saved crash report" OR eventMessage CONTAINS[c] "Saved spin report" OR eventMessage CONTAINS[c] "Saved hang report")) \
        OR (process == "WindowServer" \
        AND subsystem != "com.apple.BackBoard" \
        AND subsystem != "com.apple.SkyLight.processes" \
        AND (eventMessage CONTAINS[c] "garnet" \
        OR eventMessage CONTAINS[c] "metal" \
        OR eventMessage CONTAINS[c] "amfi" \
        OR eventMessage CONTAINS[c] "signature"))
        """

    public static func collectStatus(env: HostEnvironment, appBundleURL: URL? = nil) -> RuntimeStatusReport {
        let km = env.runner.run("/usr/bin/kmutil", ["showloaded", "--list-only"], timeoutSeconds: 15).stdout
        let tokens = Set(km.split(whereSeparator: { $0.isWhitespace }).map(String.init))
        let drvLoaded = tokens.contains("org.garnet.driver")
        let loadedDrvUUID = parseLoadedKextUUID(fromKmutilOutput: km, bundleID: "org.garnet.driver")
        let hdauLoaded = tokens.contains("org.garnet.hdau")
        let accLoaded = tokens.contains("org.garnet.accel")
        let barCompatLoaded = tokens.contains("org.garnet.pcibarcompat")
        let smcLoaded = tokens.contains("org.garnet.smc")

        let hdauIoreg = env.runner.run("/usr/sbin/ioreg", ["-rc", "GarnetHDAU", "-d", "2"], timeoutSeconds: 10).stdout
        var hdauState: String?
        for rawLine in hdauIoreg.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            if line.contains("\"Garnet,HDAUState\""), let s = stringValue(from: line) {
                hdauState = s
                break
            }
        }

        let drvIoreg = env.runner.run("/usr/sbin/ioreg", ["-rc", "GarnetDriver", "-d", "2"], timeoutSeconds: 10).stdout
        var bar0MB: Int?
        var dispStatus: String?
        var loadedDrvVersion: String?
        var loadedDrvBuild: Int?
        var bootState: String?
        var bootReason: String?
        var bootTimings: String?
        var matchMode: String?
        var matchUUID: String?
        var smuIfVer: String?
        var smuLayoutVerified: Bool?
        var smuValuesPlausible: Bool?
        var pwrGfxOff: String?
        var pwrDalDmub: String?
        var pwrDalDmubFams2Raw: Int?
        var pwrSubVP: String?
        var pwrWatchdog: String?
        var pwrWatchdogFailCount: Int?
        var s3OptIn: Bool?
        var s3State: String?
        var s3Status: String?
        var runPmStatus: String?
        var patStatus: String?
        var thermalStatus: String?
        var iommuActive: Bool?
        var iommuDomainBound: Bool?
        var iommuMapperName: String?
        var iommuStatus: String?
        var multiDisplayEnabled: Bool?
        var multiDisplayState: String?
        var multiDisplayMode: String?
        var multiDisplayReason: String?
        var multiDisplayActiveCount: Int?
        var multiDisplaySlotCount: Int?
        var legacyDualEnabled: Bool?
        var legacyDualState: String?
        var legacyDualMode: String?
        var legacyDualReason: String?

        for rawLine in drvIoreg.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            if line.contains("\"ReBAR,BAR0,CurrentMB\""), let v = intValue(from: line) {
                bar0MB = v
            } else if line.contains("\"Garnet,DisplayPrimaryStatus\""), let s = stringValue(from: line) {
                dispStatus = s
            } else if line.contains("\"Garnet,Version\""), let s = stringValue(from: line) {
                loadedDrvVersion = s
            } else if line.contains("\"Garnet,Build\""), let v = intValue(from: line) {
                loadedDrvBuild = v
            } else if line.contains("\"Garnet,BootState\""), let s = stringValue(from: line) {
                bootState = s
            } else if line.contains("\"Garnet,BootReason\""), let s = stringValue(from: line) {
                bootReason = s
            } else if line.contains("\"Garnet,BootTimings\""), let s = stringValue(from: line) {
                bootTimings = s
            } else if line.contains("\"GarnetPCIBarCompat,MatchMode\""), let s = stringValue(from: line) {
                matchMode = s
            } else if line.contains("\"GarnetPCIBarCompat,IOPCIFamilyUUID\""), let s = stringValue(from: line) {
                matchUUID = s
            } else if line.contains("\"SMU,DriverIfVersion\""), let v = intValue(from: line), v > 0 {
                smuIfVer = String(format: "0x%x", v)
            } else if line.contains("\"SMU,MetricsLayoutVerified\""), let b = boolValue(from: line) {
                smuLayoutVerified = b
            } else if line.contains("\"SMU,MetricsValuesPlausible\""), let b = boolValue(from: line) {
                smuValuesPlausible = b
            } else if line.contains("\"Garnet,GfxOff\""), let s = stringValue(from: line) {
                pwrGfxOff = s
            } else if line.contains("\"Garnet,DalDmub\""), !line.contains("DalDmubFams2Ver"), let s = stringValue(from: line) {
                pwrDalDmub = s
            } else if line.contains("\"Garnet,DalDmubFams2Ver\""), let v = intValue(from: line) {
                pwrDalDmubFams2Raw = v
            } else if line.contains("\"Garnet,SubVP\""), let s = stringValue(from: line) {
                pwrSubVP = s
            } else if line.contains("\"Garnet,WatchdogFailCount\""), let v = intValue(from: line) {
                pwrWatchdogFailCount = v
            } else if line.contains("\"Garnet,Watchdog\""), let s = stringValue(from: line) {
                pwrWatchdog = s
            } else if line.contains("\"Garnet,S3OptIn\""), let b = boolValue(from: line) {
                s3OptIn = b
            } else if line.contains("\"Garnet,S3State\""), let s = stringValue(from: line) {
                s3State = s
            } else if line.contains("\"Garnet,S3Status\""), let s = stringValue(from: line) {
                s3Status = s
            } else if line.contains("\"Garnet,RunPmStatus\""), let s = stringValue(from: line) {
                runPmStatus = s
            } else if line.contains("\"Garnet,PatStatus\""), let s = stringValue(from: line) {
                patStatus = s
            } else if line.contains("\"Garnet,Thermal\""), let s = stringValue(from: line) {
                thermalStatus = s
            } else if line.contains("\"Garnet,IommuActive\""), let b = boolValue(from: line) {
                iommuActive = b
            } else if line.contains("\"Garnet,IommuDomainBound\""), let b = boolValue(from: line) {
                iommuDomainBound = b
            } else if line.contains("\"Garnet,IommuMapperName\""), let s = stringValue(from: line) {
                iommuMapperName = s
            } else if line.contains("\"Garnet,IommuStatus\""), let s = stringValue(from: line) {
                iommuStatus = s
            } else if line.contains("\"Garnet,MultiDisplayEnabled\""), let b = boolValue(from: line) {
                multiDisplayEnabled = b
            } else if line.contains("\"Garnet,MultiDisplayState\""), let s = stringValue(from: line) {
                multiDisplayState = s
            } else if line.contains("\"Garnet,MultiDisplayMode\""), let s = stringValue(from: line) {
                multiDisplayMode = s
            } else if line.contains("\"Garnet,MultiDisplayReason\""), let s = stringValue(from: line) {
                multiDisplayReason = s
            } else if line.contains("\"Garnet,MultiDisplayActiveCount\""), let v = intValue(from: line) {
                multiDisplayActiveCount = v
            } else if line.contains("\"Garnet,MultiDisplaySlotCount\""), let v = intValue(from: line) {
                multiDisplaySlotCount = v
            } else if line.contains("\"Garnet,DualDisplayEnabled\""), let b = boolValue(from: line) {
                legacyDualEnabled = b
            } else if line.contains("\"Garnet,DualDisplayState\""), let s = stringValue(from: line) {
                legacyDualState = s
            } else if line.contains("\"Garnet,DualDisplayMode\""), let s = stringValue(from: line) {
                legacyDualMode = s
            } else if line.contains("\"Garnet,DualDisplayReason\""), let s = stringValue(from: line) {
                legacyDualReason = s
            }
        }

        if matchMode == nil {
            for svcClass in ["GarnetPCIBarCompat", "IOPCIDevice"] where matchMode == nil {
                let pciIoreg = env.runner.run("/usr/sbin/ioreg", ["-rc", svcClass, "-d", "1"], timeoutSeconds: 10).stdout
                for rawLine in pciIoreg.components(separatedBy: .newlines) {
                    let line = rawLine.trimmingCharacters(in: .whitespaces)
                    if matchMode == nil && line.contains("\"GarnetPCIBarCompat,MatchMode\"") {
                        matchMode = stringValue(from: line)
                    }
                    if matchUUID == nil && line.contains("\"GarnetPCIBarCompat,IOPCIFamilyUUID\"") {
                        matchUUID = stringValue(from: line)
                    }
                }
            }
        }

        let primaryManifestURL = env.url(forSystemPath: GarnetPaths.manifestPath)
        let legacyManifestURL = env.url(forSystemPath: GarnetPaths.legacyManifestPath)
        let manifestURL = FileManager.default.fileExists(atPath: primaryManifestURL.path) ? primaryManifestURL : legacyManifestURL
        var manifestPath: String?
        var instVer: String?
        var instRepo: String?
        var instBuildUTC: String?
        var instAmfiAnchorBundled: Bool?
        if FileManager.default.fileExists(atPath: manifestURL.path),
           let kv = try? PayloadVerifier.parseKVFile(at: manifestURL) {
            manifestPath = manifestURL.path
            instVer = kv["GARNET_VERSION"]
            if let repo = kv["REPOSITORY"]?.trimmingCharacters(in: .whitespacesAndNewlines), !repo.isEmpty {
                instRepo = repo
            }
            if let buildUTC = kv["BUILD_UTC"]?.trimmingCharacters(in: .whitespacesAndNewlines), !buildUTC.isEmpty {
                instBuildUTC = buildUTC
            }
            if let bundledRaw = kv["AMFIANCHOR_BUNDLED"]?.trimmingCharacters(in: .whitespacesAndNewlines) {
                if bundledRaw == "1" {
                    instAmfiAnchorBundled = true
                } else if bundledRaw == "0" {
                    instAmfiAnchorBundled = false
                }
            }
        }

        let vulkanURL = env.url(forSystemPath: GarnetPaths.vulkanICDPath)
        let vulkanInstalled = FileManager.default.fileExists(atPath: vulkanURL.path)

        let vtBridgeURL = env.url(forSystemPath: GarnetPaths.videoToolboxBridgePath)
        var vtStat = stat()
        let videoToolboxBridgeInstalled =
            lstat(vtBridgeURL.path, &vtStat) == 0 && (vtStat.st_mode & S_IFMT) == S_IFREG

        let mediaExtStatus = collectMediaExtensionStatus(env: env, appBundleURL: appBundleURL)

        let sip = env.readSIPStatus()
        let hardwareVideoStatus = HardwareVideoSelfcheck.run(
            env: env,
            appBundleURL: appBundleURL,
            runLiveSmoke: false,
            requireFullStack: false,
            prefetchedBootArgs: sip.bootArgs,
            prefetchedDriverIoreg: drvIoreg,
            prefetchedMediaExtension: mediaExtStatus
        )
        var vramSummary: String?
        let primaryTest = env.url(forSystemPath: GarnetPaths.garnetTestPath)
        let legacyTest = env.url(forSystemPath: GarnetPaths.legacyGarnetTestPath)
        let garnettest = FileManager.default.isExecutableFile(atPath: primaryTest.path) ? primaryTest : legacyTest
        if env.effectiveUID == 0 && FileManager.default.isExecutableFile(atPath: garnettest.path) {
            let vr = env.runner.run(garnettest.path, ["accel", "vramstat"], timeoutSeconds: 15)
            if vr.exitCode == 0 && !vr.stdout.isEmpty {
                vramSummary = vr.stdout.trimmingCharacters(in: .whitespacesAndNewlines)
            }
            let mr = env.runner.run(garnettest.path, ["metrics"], timeoutSeconds: 15)
            if mr.exitCode == 0 && !mr.stdout.isEmpty {
                let parsed = parseSmuMetricsOutput(mr.stdout)
                if let v = parsed.driverIfVersion { smuIfVer = v }
                if let lv = parsed.layoutVerified, smuLayoutVerified == nil || !lv { smuLayoutVerified = lv }
                if let vp = parsed.valuesPlausible, smuValuesPlausible == nil || !vp { smuValuesPlausible = vp }
            }
        }

        let smuState: SmuTelemetryState
        if smuLayoutVerified == false || smuValuesPlausible == false {
            smuState = .unverified
        } else if smuLayoutVerified == true {
            smuState = .verified
        } else {
            smuState = .unavailable
        }

        let denyCount = (try? DenylistManager.load(env: env).count) ?? 0
        let amfiStatus = env.readAMFIAnchorStatus(bootArgs: sip.bootArgs)
        let amfiAnchorKextLoaded = tokens.contains("org.b00t0x.AMFIAnchor") || amfiStatus.servicePresent
        let securityPosture = env.readSecurityPosture(sip: sip, amfi: amfiStatus)

        var recoveryNotice: String?
        let recURL = env.url(forSystemPath: GarnetPaths.recoveryCompletePath)
        var recStat = stat()
        if lstat(recURL.path, &recStat) == 0 && (recStat.st_mode & S_IFMT) == S_IFREG,
           let rawRec = try? String(contentsOf: recURL, encoding: .utf8) {
            let trimmed = rawRec.trimmingCharacters(in: .whitespacesAndNewlines)
            if !trimmed.isEmpty {
                recoveryNotice = trimmed
            }
        }

        let fams2Str: String? = pwrDalDmubFams2Raw.flatMap { v in
            guard v > 0 else { return nil }
            let major = (v >> 5) & 0xFF
            let minor = v & 0x1F
            return "FAMS2 \(major).\(minor)"
        }

        let powerStatus = PowerFeatureStatus(
            gfxOff: pwrGfxOff,
            dalDmub: pwrDalDmub,
            dalDmubFams2Ver: fams2Str,
            subVP: pwrSubVP
        )

        let watchdogOutput = env.runner.run(
            "/usr/sbin/nvram",
            [bootWatchdogNVRAMKey],
            timeoutSeconds: 10
        ).stdout
        let watchdogValue = nvramValue(from: watchdogOutput, key: bootWatchdogNVRAMKey)
        let watchdogBypassed = Set(
            (sip.bootArgs ?? "").split(whereSeparator: { $0.isWhitespace }).map(String.init)
        ).contains("garnet-watchdog=0")
        // AuxKC loads kext binaries to run probe() even when probe() parks and returns nullptr;
        // require a live GarnetDriver IORegistry instance to treat the driver as active.
        let drvAttached = drvLoaded && !drvIoreg.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
        let watchdogStatus = BootWatchdogStatus.parse(
            nvramValue: watchdogValue,
            ioregWatchdog: pwrWatchdog,
            ioregFailCount: pwrWatchdogFailCount,
            driverLoaded: drvAttached,
            bypassed: watchdogBypassed
        )

        let accelIoregForFan = env.runner.run("/usr/sbin/ioreg", ["-rc", "GarnetAccelerator", "-d", "2"], timeoutSeconds: 10).stdout
        let parsedFan = GarnetFanControl.parseIoregFanSnapshot(driverIoreg: drvIoreg, accelIoreg: accelIoregForFan)
        let fanStatus: GarnetFanSnapshot? = parsedFan.available ? parsedFan : nil

        return RuntimeStatusReport(
            driverLoaded: drvLoaded,
            driverAttached: drvAttached,
            loadedDriverUUID: loadedDrvUUID,
            loadedDriverVersion: loadedDrvVersion,
            loadedDriverBuild: loadedDrvBuild,
            hdauLoaded: hdauLoaded,
            hdauState: hdauState,
            accelLoaded: accLoaded,
            pciBarCompatLoaded: barCompatLoaded,
            smcLoaded: smcLoaded,
            bar0CurrentMB: bar0MB,
            displayPrimaryStatus: dispStatus,
            bootState: bootState,
            bootReason: bootReason,
            bootTimings: bootTimings,
            installedManifestPath: manifestPath,
            installedVersion: instVer,
            installedRepository: instRepo,
            installedBuildUTC: instBuildUTC,
            installedAmfiAnchorBundled: instAmfiAnchorBundled,
            vulkanInstalled: vulkanInstalled,
            videoToolboxBridgeInstalled: videoToolboxBridgeInstalled,
            vaDriverInstalled: hardwareVideoStatus.vaDriverInstalled,
            mediaExtension: mediaExtStatus,
            hardwareVideo: hardwareVideoStatus,
            sipReadyForAuxKC: sip.readyForAuxKC,
            bootArgs: sip.bootArgs,
            iopciCompatMatchMode: matchMode,
            iopciCompatUUID: matchUUID,
            vramStatSummary: vramSummary,
            denylistCount: denyCount,
            smuDriverIfVersion: smuIfVer,
            smuTelemetryState: smuState,
            smuMetricsPlausible: smuValuesPlausible,
            amfiAnchorLoaded: amfiAnchorKextLoaded,
            amfiAnchorInstallStatus: amfiStatus.installStatus,
            amfiAnchorReady: amfiStatus.anchorReady,
            garnetAnchorLoaded: amfiStatus.garnetAnchorLoaded,
            amfiDisabledByBootArg: amfiStatus.amfiDisabledByBootArg,
            securityPosture: securityPosture,
            recoveryCompleteNotice: recoveryNotice,
            powerFeatures: powerStatus,
            multiDisplay: MultiDisplayStatus(
                enabled: multiDisplayEnabled ?? legacyDualEnabled,
                state: multiDisplayState ?? legacyDualState,
                mode: multiDisplayMode ?? legacyDualMode,
                reason: multiDisplayReason ?? legacyDualReason,
                activeCount: multiDisplayActiveCount,
                slotCount: multiDisplaySlotCount
            ),
            s3OptIn: s3OptIn,
            s3State: s3State,
            s3Status: s3Status,
            runPmStatus: runPmStatus,
            patStatus: patStatus,
            thermalStatus: thermalStatus,
            fanStatus: fanStatus,
            bootWatchdog: watchdogStatus,
            iommuActive: iommuActive,
            iommuDomainBound: iommuDomainBound,
            iommuMapperName: iommuMapperName,
            iommuStatus: iommuStatus
        )
    }

    private static func resolveEmbeddedMediaExtension(
        env: HostEnvironment,
        appBundleURL: URL? = nil
    ) -> (appURL: URL, appexURL: URL)? {
        var candidateAppBundles: [URL] = []
        if let explicitApp = appBundleURL {
            candidateAppBundles.append(explicitApp)
        } else if env.sysRoot.path == "/" {
            let mainBundleURL = Bundle.main.bundleURL
            if mainBundleURL.pathExtension == "app" {
                candidateAppBundles.append(mainBundleURL)
            } else if let arg0 = CommandLine.arguments.first, !arg0.isEmpty {
                var cur = URL(fileURLWithPath: arg0)
                    .standardizedFileURL
                    .resolvingSymlinksInPath()
                    .deletingLastPathComponent()
                while cur.path != "/" && !cur.path.isEmpty {
                    if cur.pathExtension == "app" {
                        candidateAppBundles.append(cur)
                        break
                    }
                    let parent = cur.deletingLastPathComponent()
                    if parent.path == cur.path { break }
                    cur = parent
                }
            }
        }
        let installedAppURL = env.url(forSystemPath: GarnetPaths.appInstallPath)
        if !candidateAppBundles.contains(where: { $0.standardizedFileURL.path == installedAppURL.standardizedFileURL.path }) {
            candidateAppBundles.append(installedAppURL)
        }

        for appURL in candidateAppBundles {
            var appStat = stat()
            guard lstat(appURL.path, &appStat) == 0,
                  (appStat.st_mode & S_IFMT) == S_IFDIR else {
                continue
            }
            let extURL = appURL.appendingPathComponent(GarnetPaths.mediaExtensionBundleRelPath)
            var extStat = stat()
            if lstat(extURL.path, &extStat) == 0 && (extStat.st_mode & S_IFMT) == S_IFDIR {
                return (appURL, extURL)
            }
        }
        return nil
    }

    private static func runUserSessionTool(
        _ executable: String,
        arguments: [String],
        env: HostEnvironment,
        allowDirectFallbackWhenRoot: Bool
    ) -> CommandResult {
        if env.sysRoot.path == "/" && env.effectiveUID == 0 {
            if let guiUID = VulkanRoutingManager.activeConsoleUID(env: env) {
                let res = env.runner.run(
                    "/bin/launchctl",
                    ["asuser", "\(guiUID)", "/usr/bin/sudo", "-n", "-u", "#\(guiUID)", "--", executable] + arguments,
                    timeoutSeconds: 10
                )
                if res.exitCode == 0 || !allowDirectFallbackWhenRoot {
                    return res
                }
            } else if !allowDirectFallbackWhenRoot {
                return CommandResult(exitCode: 1, stdout: "", stderr: "no active GUI user session")
            }
        }
        return env.runner.run(executable, arguments, timeoutSeconds: 10)
    }

    public static func collectMediaExtensionStatus(
        env: HostEnvironment,
        appBundleURL: URL? = nil
    ) -> MediaExtensionStatus {
        let embedded = resolveEmbeddedMediaExtension(env: env, appBundleURL: appBundleURL)
        let pkOut = runUserSessionTool(
            "/usr/bin/pluginkit",
            arguments: ["-m", "-p", GarnetPaths.mediaExtensionPointID, "-v"],
            env: env,
            allowDirectFallbackWhenRoot: true
        ).stdout
        var pkParsed = MediaExtensionStatus.parsePluginkitDetails(pkOut)
        if !pkParsed.registered {
            let pkByIdOut = runUserSessionTool(
                "/usr/bin/pluginkit",
                arguments: ["-m", "-v", "-i", GarnetPaths.mediaExtensionBundleID],
                env: env,
                allowDirectFallbackWhenRoot: true
            ).stdout
            pkParsed = MediaExtensionStatus.parsePluginkitDetails(pkByIdOut)
        }
        let electionEnabled = pkParsed.registered ? readLaunchServicesMediaExtensionElection(env: env) : nil
        let mediaExtEnabled = pkParsed.registered
            ? MediaExtensionStatus.resolveEnabled(pluginkitEnabled: pkParsed.enabled, electionEnabled: electionEnabled)
            : false
        let mediaExtDisabled = pkParsed.registered && !mediaExtEnabled
            && (electionEnabled == false || pkParsed.explicitlyDisabled)
        return MediaExtensionStatus(
            embedded: embedded != nil,
            registered: pkParsed.registered,
            enabled: mediaExtEnabled,
            explicitlyDisabled: mediaExtDisabled,
            bundlePath: embedded?.appexURL.path
        )
    }

    /// Registers an embedded GarnetVideoDecoder.appex with LaunchServices and PlugInKit
    /// (and optionally attempts best-effort activation via pluginkit -e use), then re-queries status.
    /// Non-fatal under macOS 26 SIP where System Settings GUI approval is required.
    public static func registerMediaExtension(
        env: HostEnvironment,
        appBundleURL: URL? = nil,
        forceRegister: Bool = false,
        attemptEnable: Bool = false,
        overrideExplicitDisable: Bool = false
    ) -> MediaExtensionRegistrationResult {
        let before = collectMediaExtensionStatus(env: env, appBundleURL: appBundleURL)
        guard let embedded = resolveEmbeddedMediaExtension(env: env, appBundleURL: appBundleURL) else {
            return MediaExtensionRegistrationResult(
                attempted: false,
                lsregisterSucceeded: false,
                pluginkitAddSucceeded: false,
                pluginkitUseAttempted: false,
                pluginkitUseSucceeded: false,
                appBundlePath: nil,
                status: before,
                message: "GarnetVideoDecoder.appex is not embedded in Garnet.app."
            )
        }

        if before.enabled && !forceRegister {
            return MediaExtensionRegistrationResult(
                attempted: false,
                lsregisterSucceeded: false,
                pluginkitAddSucceeded: false,
                pluginkitUseAttempted: false,
                pluginkitUseSucceeded: false,
                appBundlePath: embedded.appURL.path,
                status: before,
                message: "Garnet Video Decoder is registered and enabled for system-wide AV1/VP9 hardware decode."
            )
        }

        if before.registered && !forceRegister {
            return MediaExtensionRegistrationResult(
                attempted: false,
                lsregisterSucceeded: false,
                pluginkitAddSucceeded: false,
                pluginkitUseAttempted: false,
                pluginkitUseSucceeded: false,
                appBundlePath: embedded.appURL.path,
                status: before,
                message: before.actionGuidance ?? before.summary
            )
        }

        let lsRes = runUserSessionTool(
            GarnetPaths.lsregisterPath,
            arguments: ["-f", embedded.appURL.path],
            env: env,
            allowDirectFallbackWhenRoot: false
        )
        let pkAddRes = runUserSessionTool(
            "/usr/bin/pluginkit",
            arguments: ["-a", embedded.appexURL.path],
            env: env,
            allowDirectFallbackWhenRoot: false
        )

        var pkUseAttempted = false
        var pkUseSucceeded = false
        if attemptEnable && !before.enabled && (!before.explicitlyDisabled || overrideExplicitDisable) {
            pkUseAttempted = true
            let pkUseRes = runUserSessionTool(
                "/usr/bin/pluginkit",
                arguments: ["-e", "use", "-i", GarnetPaths.mediaExtensionBundleID],
                env: env,
                allowDirectFallbackWhenRoot: false
            )
            pkUseSucceeded = (pkUseRes.exitCode == 0)
        }

        let after = collectMediaExtensionStatus(env: env, appBundleURL: appBundleURL)
        let message: String
        switch after.state {
        case .enabled:
            message = "Garnet Video Decoder is registered and enabled for system-wide AV1/VP9 hardware decode."
        case .disabled:
            message = "Garnet Video Decoder is registered, but disabled in macOS settings. Open \(GarnetPaths.mediaExtensionSettingsPath) and toggle Garnet Video Decoder on."
        case .registeredNotEnabled:
            message = "Registered Garnet Video Decoder with macOS. macOS requires a one-time toggle under SIP: open \(GarnetPaths.mediaExtensionSettingsPath) and enable Garnet Video Decoder."
        case .embeddedNotRegistered:
            message = "Attempted to register \(embedded.appURL.path) with LaunchServices, but macOS has not listed Garnet Video Decoder yet. Move Garnet.app into /Applications, open it once, then check \(GarnetPaths.mediaExtensionSettingsPath)."
        case .notEmbedded:
            message = "GarnetVideoDecoder.appex is not embedded in Garnet.app."
        }

        return MediaExtensionRegistrationResult(
            attempted: true,
            lsregisterSucceeded: lsRes.exitCode == 0,
            pluginkitAddSucceeded: pkAddRes.exitCode == 0,
            pluginkitUseAttempted: pkUseAttempted,
            pluginkitUseSucceeded: pkUseSucceeded,
            appBundlePath: embedded.appURL.path,
            status: after,
            message: message
        )
    }

    private static func safeLaunchServicesSettingsStoreURL(in homeURL: URL) -> URL? {
        var st = stat()
        guard lstat(homeURL.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFDIR else {
            return nil
        }
        let components = GarnetPaths.launchServicesSettingsStoreRelPath.split(separator: "/").map(String.init)
        guard !components.isEmpty else { return nil }
        var current = homeURL
        for (idx, part) in components.enumerated() {
            current = current.appendingPathComponent(part)
            var compStat = stat()
            guard lstat(current.path, &compStat) == 0 else {
                return nil
            }
            let ftype = compStat.st_mode & S_IFMT
            if idx == components.count - 1 {
                guard ftype == S_IFREG else { return nil }
            } else {
                guard ftype == S_IFDIR else { return nil }
            }
        }
        return current
    }

    public static func readLaunchServicesMediaExtensionElection(env: HostEnvironment) -> Bool? {
        let queries = [
            "SELECT userElection FROM Election WHERE identifier='\(GarnetPaths.mediaExtensionBundleID)' LIMIT 1;",
            "SELECT userElection FROM LegacyElection WHERE identifier='\(GarnetPaths.mediaExtensionBundleID)' LIMIT 1;"
        ]
        for homeURL in env.candidateUserHomeURLs() {
            guard let dbURL = safeLaunchServicesSettingsStoreURL(in: homeURL) else {
                continue
            }
            for sql in queries {
                let res = env.runner.run("/usr/bin/sqlite3", ["-readonly", dbURL.path, sql], timeoutSeconds: 10)
                if res.exitCode == 0,
                   let elected = MediaExtensionStatus.parseLaunchServicesElectionOutput(res.stdout) {
                    return elected
                }
            }
        }
        return nil
    }

    public static func nvramValue(from output: String, key: String) -> String? {
        let firstLine = output
            .components(separatedBy: .newlines)
            .map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }
            .first(where: { !$0.isEmpty })
        guard var line = firstLine else { return nil }

        if let tab = line.firstIndex(of: "\t") {
            line = String(line[line.index(after: tab)...])
        } else if line.hasPrefix(key) {
            line = String(line.dropFirst(key.count))
        }
        line = line
            .replacingOccurrences(of: "%00", with: "")
            .trimmingCharacters(in: .whitespacesAndNewlines)
        return line.isEmpty ? nil : line
    }

    @discardableResult
    public static func clearUnprovenWatchdogStrikeFile(env: HostEnvironment) -> Bool {
        let dirURL = env.sysRoot.appendingPathComponent("Library/Application Support/Garnet")
        let fileURL = env.sysRoot.appendingPathComponent(bootWatchdogDiskStrikeRelPath)
        var dirSt = stat()
        if lstat(dirURL.path, &dirSt) != 0 {
            return false
        }
        guard (dirSt.st_mode & S_IFMT) == S_IFDIR else {
            return false
        }
        var fileSt = stat()
        if lstat(fileURL.path, &fileSt) != 0 {
            return false
        }
        guard (fileSt.st_mode & S_IFMT) == S_IFREG else {
            return false
        }
        do {
            try FileManager.default.removeItem(at: fileURL)
            return true
        } catch {
            return false
        }
    }

    public static func resetBootWatchdog(env: HostEnvironment) -> (ok: Bool, message: String) {
        let removedStrike = clearUnprovenWatchdogStrikeFile(env: env)
        let deletion = env.runner.run("/usr/sbin/nvram", ["-d", bootWatchdogNVRAMKey])
        let verification = env.runner.run("/usr/sbin/nvram", [bootWatchdogNVRAMKey])
        let remaining: String? = (verification.exitCode == 0)
            ? nvramValue(from: verification.stdout, key: bootWatchdogNVRAMKey)
            : nil

        if let rem = remaining, !rem.isEmpty {
            return (false, "Boot watchdog is still present after reset (raw value: \(rem))")
        }
        if deletion.exitCode != 0 && !removedStrike {
            let detail = deletion.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
            let reason = detail.isEmpty
                ? deletion.stdout.trimmingCharacters(in: .whitespacesAndNewlines)
                : detail
            return (
                false,
                "Failed to clear the boot watchdog\(reason.isEmpty ? "" : ": \(reason)")"
            )
        }
        return (true, "Boot watchdog cleared. Reboot once to re-enable GPU acceleration.")
    }

    public static func parseSmuMetricsOutput(_ stdout: String) -> SmuMetricsParseResult {
        var ifVer: String?
        var verified: Bool?
        var plausible: Bool?

        for rawLine in stdout.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            if line.contains("UNVERIFIED") {
                verified = false
                if line.contains("range check: passed") {
                    plausible = true
                } else if line.contains("range check: FAILED") {
                    plausible = false
                }
            }
            if let r = line.range(of: "version 0x") {
                let tail = line[r.upperBound...]
                let hex = String(tail.prefix(while: { $0.isHexDigit }))
                if !hex.isEmpty {
                    ifVer = "0x\(hex.lowercased())"
                }
            }
        }
        if verified == nil && stdout.contains("clocks") {
            verified = true
            plausible = true
        }
        return SmuMetricsParseResult(driverIfVersion: ifVer, layoutVerified: verified, valuesPlausible: plausible)
    }

    public static func defaultDiagnosticsArchiveURL(in directory: URL? = nil, now: Date = Date()) -> URL {
        let fm = FileManager.default
        let targetDir: URL
        if let directory {
            targetDir = directory
        } else {
            let desktop = fm.homeDirectoryForCurrentUser.appendingPathComponent("Desktop")
            var isDir: ObjCBool = false
            if fm.fileExists(atPath: desktop.path, isDirectory: &isDir), isDir.boolValue {
                targetDir = desktop
            } else {
                targetDir = fm.homeDirectoryForCurrentUser
            }
        }
        let df = DateFormatter()
        df.locale = Locale(identifier: "en_US_POSIX")
        df.dateFormat = "yyyyMMdd-HHmmss"
        return targetDir.appendingPathComponent("garnet-diagnostics-\(df.string(from: now)).tar.gz")
    }

    public static func sanitizeText(
        _ raw: String,
        context: DiagnosticRedactionContext = .current
    ) -> String {
        DiagnosticRedaction.redact(raw, context: context)
    }

    public static func redactionContext(env: HostEnvironment) -> DiagnosticRedactionContext {
        let base = DiagnosticRedactionContext.current
        var hosts = base.hostnames
        for key in ["LocalHostName", "HostName", "ComputerName"] {
            let res = env.runner.run(
                "/usr/sbin/scutil",
                arguments: ["--get", key],
                environment: nil,
                timeoutSeconds: 5,
                maxOutputBytes: 4096
            )
            if res.exitCode == 0 {
                let value = res.stdout.trimmingCharacters(in: .whitespacesAndNewlines)
                if !value.isEmpty && !hosts.contains(value) {
                    hosts.append(value)
                }
            }
        }
        return DiagnosticRedactionContext(
            homeDirectories: base.homeDirectories,
            usernames: base.usernames,
            hostnames: hosts
        )
    }

    private static func readRegularFileTail(at url: URL, maxBytes: Int) -> String? {
        var st = stat()
        guard lstat(url.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFREG else {
            return nil
        }
        guard let fh = FileHandle(forReadingAtPath: url.path) else {
            return nil
        }
        defer { try? fh.close() }
        let fileSize = st.st_size
        let truncated = fileSize > Int64(maxBytes)
        if truncated {
            try? fh.seek(toOffset: UInt64(fileSize - Int64(maxBytes)))
        }
        guard let data = try? fh.readToEnd() else {
            return nil
        }
        let text = String(decoding: data, as: UTF8.self)
        return truncated ? "[truncated to last \(maxBytes) bytes]\n\(text)" : text
    }

    /// Why `readRegularFileTail` returned nothing; a file the user may not read is not a missing one.
    private static func missingFileReason(at url: URL) -> String {
        var st = stat()
        if lstat(url.path, &st) != 0 {
            return errno == EACCES ? "permission_denied" : "absent_or_nonregular"
        }
        guard (st.st_mode & S_IFMT) == S_IFREG else { return "absent_or_nonregular" }
        return access(url.path, R_OK) == 0 ? "unreadable" : "permission_denied"
    }

    private static func readRegularFilePrefix(at url: URL, maxBytes: Int) -> (data: Data, fileSize: Int64)? {
        guard maxBytes > 0 else { return (Data(), 0) }
        let fd = open(url.path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)
        guard fd >= 0 else { return nil }
        defer { close(fd) }
        var st = stat()
        guard fstat(fd, &st) == 0, (st.st_mode & S_IFMT) == S_IFREG else {
            return nil
        }
        var data = Data()
        var buf = [UInt8](repeating: 0, count: min(maxBytes, 16384))
        while data.count < maxBytes {
            let remaining = min(buf.count, maxBytes - data.count)
            let n = buf.withUnsafeMutableBytes { raw -> Int in
                guard let base = raw.baseAddress else { return -1 }
                return read(fd, base, remaining)
            }
            if n > 0 {
                data.append(contentsOf: buf[0..<n])
            } else if n == 0 {
                break
            } else if errno == EINTR {
                continue
            } else {
                return nil
            }
        }
        return (data, Int64(st.st_size))
    }

    private static func truncateUTF8Head(_ text: String, maxBytes: Int) -> String {
        guard maxBytes > 0 else { return "" }
        let utf8 = Array(text.utf8)
        guard utf8.count > maxBytes else { return text }
        var end = maxBytes
        // Back up past UTF-8 continuation bytes (10xxxxxx) so slicing never splits a scalar.
        while end > 0 && (utf8[end] & 0xC0) == 0x80 {
            end -= 1
        }
        return String(decoding: utf8[..<end], as: UTF8.self)
    }

    private static let relevantSystemReportPrefixes = [
        "WindowServer",
        "panic-",
        "Garnet",
        "garnet",
        "Finder",
        "Dock",
        "loginwindow",
        "ControlCenter",
        "SystemUIServer",
        "Wallpaper",
        "VTDecoder",
        "Watchdog",
        "userspace_watchdog",
        "shutdownstall",
        "ShutdownStall",
        "gpuRestart",
        "GPUEvent"
    ]

    private static func isRelevantDiagnosticReportName(_ name: String) -> Bool {
        guard !name.isEmpty && !name.hasPrefix(".") else { return false }
        let lower = name.lowercased()
        if lower.hasSuffix(".hang") || lower.hasSuffix(".spin") {
            return true
        }
        return relevantSystemReportPrefixes.contains { name.hasPrefix($0) }
    }

    private static func isUserDiagnosticReportName(_ name: String) -> Bool {
        guard !name.isEmpty && !name.hasPrefix(".") else { return false }
        let lower = name.lowercased()
        return lower.hasSuffix(".ips")
            || lower.hasSuffix(".crash")
            || lower.hasSuffix(".hang")
            || lower.hasSuffix(".spin")
    }

    private static func isRealDirectoryNoFollow(_ url: URL) -> Bool {
        var st = stat()
        return lstat(url.path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR
    }

    private static let threadCrashedRegex = try? NSRegularExpression(
        pattern: #"Thread\s+.*Crashed"#
    )

    private static let graphicsImageKeywords = [
        "garnet", "radv", "vulkan", "m2vrt", "xlate", "metal", "ioaccelerator", "skylight"
    ]

    private static func isDiagnosticKeyMarkerLine(_ line: String) -> Bool {
        if line.contains("Heaviest stack")
            || line.contains("Application Specific Information")
            || line.contains("Termination Reason")
            || line.contains("panic(cpu") {
            return true
        }
        if let regex = threadCrashedRegex {
            let range = NSRange(line.startIndex..<line.endIndex, in: line)
            if regex.firstMatch(in: line, range: range) != nil {
                return true
            }
        }
        return false
    }

    private static func jsonScalarString(_ value: Any?) -> String? {
        guard let value else { return nil }
        if let s = value as? String {
            let trimmed = s.trimmingCharacters(in: .whitespacesAndNewlines)
            return trimmed.isEmpty ? nil : trimmed
        }
        if let i = value as? Int {
            return String(i)
        }
        if let d = value as? Double {
            return String(d)
        }
        if let n = value as? NSNumber {
            return n.stringValue
        }
        return nil
    }

    private static func jsonInt(_ value: Any?) -> Int? {
        guard let value else { return nil }
        if let i = value as? Int { return i }
        if let s = value as? String { return Int(s.trimmingCharacters(in: .whitespacesAndNewlines)) }
        return nil
    }

    private static func formatIPSReportDigest(data: Data) -> String? {
        var headerDict: [String: Any]?
        var bodyDict: [String: Any]?

        if let nl = data.firstIndex(of: 0x0A) {
            let firstLine = Data(data[data.startIndex..<nl])
            let rest = Data(data[data.index(after: nl)...])
            if let obj = try? JSONSerialization.jsonObject(with: firstLine),
               let hdr = obj as? [String: Any] {
                headerDict = hdr
            }
            if !rest.isEmpty,
               let obj = try? JSONSerialization.jsonObject(with: rest),
               let body = obj as? [String: Any] {
                bodyDict = body
            }
        }
        if bodyDict == nil,
           let obj = try? JSONSerialization.jsonObject(with: data),
           let single = obj as? [String: Any] {
            bodyDict = single
            if headerDict == nil {
                headerDict = single
            }
        }

        guard let body = bodyDict else { return nil }
        let hasIPSBodyKey = body["exception"] != nil
            || body["termination"] != nil
            || body["threads"] != nil
            || body["faultingThread"] != nil
            || body["panicString"] != nil
            || body["macOSPanicString"] != nil
            || body["usedImages"] != nil
        guard hasIPSBodyKey else { return nil }

        var out: [String] = []

        let appName = jsonScalarString(body["procName"])
            ?? jsonScalarString(headerDict?["app_name"])
            ?? jsonScalarString(headerDict?["name"])
        let bundleInfo = body["bundleInfo"] as? [String: Any]
        let bundleID = jsonScalarString(headerDict?["bundleID"])
            ?? jsonScalarString(body["bundleID"])
            ?? jsonScalarString(bundleInfo?["CFBundleIdentifier"])
        let procPath = jsonScalarString(body["procPath"]) ?? jsonScalarString(headerDict?["procPath"])
        let captureTime = jsonScalarString(body["captureTime"]) ?? jsonScalarString(headerDict?["timestamp"])
        let uptime = jsonScalarString(body["uptime"])
        let bugType = jsonScalarString(headerDict?["bug_type"]) ?? jsonScalarString(body["bug_type"])
        let pid = jsonScalarString(body["pid"])
        let osVersion: String? = {
            if let osDict = body["osVersion"] as? [String: Any] {
                let train = jsonScalarString(osDict["train"])
                let build = jsonScalarString(osDict["build"])
                if let train, let build { return "\(train) (\(build))" }
                return train ?? build
            }
            return jsonScalarString(body["osVersion"]) ?? jsonScalarString(headerDict?["os_version"])
        }()

        var metaParts: [String] = []
        if let appName { metaParts.append("app=\(appName)") }
        if let bundleID { metaParts.append("bundleID=\(bundleID)") }
        if let pid { metaParts.append("pid=\(pid)") }
        if let bugType { metaParts.append("bug_type=\(bugType)") }
        if let osVersion { metaParts.append("os=\(osVersion)") }
        if let captureTime { metaParts.append("captureTime=\(captureTime)") }
        if let uptime { metaParts.append("uptime=\(uptime)") }
        out.append(metaParts.isEmpty ? "[ips-digest]" : "[ips-digest] \(metaParts.joined(separator: " "))")
        if let procPath {
            out.append("procPath: \(procPath)")
        }

        if let panicRaw = (body["panicString"] as? String) ?? (body["macOSPanicString"] as? String) {
            let trimmedPanic = panicRaw.trimmingCharacters(in: .whitespacesAndNewlines)
            if !trimmedPanic.isEmpty {
                let panicLines = trimmedPanic.components(separatedBy: .newlines)
                out.append("panicString:")
                for line in panicLines.prefix(40) {
                    out.append("  \(line)")
                }
                if panicLines.count > 40 {
                    out.append("  ... (\(panicLines.count - 40) more panic lines)")
                }
            }
        }

        if let exc = body["exception"] as? [String: Any] {
            var parts: [String] = []
            if let t = jsonScalarString(exc["type"]) { parts.append("type=\(t)") }
            if let sig = jsonScalarString(exc["signal"]) { parts.append("signal=\(sig)") }
            if let sub = jsonScalarString(exc["subtype"]) { parts.append("subtype=\(sub)") }
            if let codes = jsonScalarString(exc["codes"]) { parts.append("codes=\(codes)") }
            if !parts.isEmpty {
                out.append("exception: \(parts.joined(separator: ", "))")
            }
        }

        if let term = body["termination"] as? [String: Any] {
            var parts: [String] = []
            if let ns = jsonScalarString(term["namespace"]) { parts.append("namespace=\(ns)") }
            if let code = jsonScalarString(term["code"]) { parts.append("code=\(code)") }
            if let ind = jsonScalarString(term["indicator"]) { parts.append("indicator=\(ind)") }
            if let byProc = jsonScalarString(term["byProc"]) { parts.append("byProc=\(byProc)") }
            if let reasons = term["reasons"] as? [String] {
                let joined = reasons
                    .map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }
                    .filter { !$0.isEmpty }
                    .joined(separator: "; ")
                if !joined.isEmpty { parts.append("reasons=\(joined)") }
            } else if let reason = jsonScalarString(term["reasons"]) {
                parts.append("reasons=\(reason)")
            }
            if !parts.isEmpty {
                out.append("termination: \(parts.joined(separator: ", "))")
            }
        }

        var asiLines: [String] = []
        if let asiDict = body["asi"] as? [String: Any] {
            for key in asiDict.keys.sorted() {
                if let msgs = asiDict[key] as? [String] {
                    for msg in msgs {
                        let trimmed = msg.trimmingCharacters(in: .whitespacesAndNewlines)
                        if !trimmed.isEmpty { asiLines.append("  \(key): \(trimmed)") }
                    }
                } else if let msg = jsonScalarString(asiDict[key]) {
                    asiLines.append("  \(key): \(msg)")
                }
            }
        } else if let asiArr = body["asi"] as? [String] {
            for msg in asiArr {
                let trimmed = msg.trimmingCharacters(in: .whitespacesAndNewlines)
                if !trimmed.isEmpty { asiLines.append("  \(trimmed)") }
            }
        } else if let asiStr = jsonScalarString(body["asi"]) {
            asiLines.append("  \(asiStr)")
        }
        if !asiLines.isEmpty {
            out.append("asi:")
            out.append(contentsOf: asiLines.prefix(20))
            if asiLines.count > 20 {
                out.append("  ... (\(asiLines.count - 20) more asi lines)")
            }
        }

        let usedImages = (body["usedImages"] as? [[String: Any]]) ?? []
        func resolveImageName(at index: Int?) -> String {
            guard let index, index >= 0, index < usedImages.count else {
                return index.map { "image[\($0)]" } ?? "???"
            }
            let img = usedImages[index]
            if let name = jsonScalarString(img["name"]) { return name }
            if let path = jsonScalarString(img["path"]) { return processBasename(from: path) }
            return "image[\(index)]"
        }

        func appendThreadFrames(_ thread: [String: Any], header: String, maxFrames: Int) {
            var descParts: [String] = []
            if let tName = jsonScalarString(thread["name"]) { descParts.append("name=\(tName)") }
            if let queue = jsonScalarString(thread["queue"]) { descParts.append("queue=\(queue)") }
            let suffix = descParts.isEmpty ? "" : " (\(descParts.joined(separator: ", ")))"
            out.append("\(header)\(suffix):")
            guard let frames = thread["frames"] as? [[String: Any]], !frames.isEmpty else {
                out.append("  (no frames)")
                return
            }
            for (idx, frame) in frames.prefix(maxFrames).enumerated() {
                let imgName = resolveImageName(at: jsonInt(frame["imageIndex"]))
                let symbol = jsonScalarString(frame["symbol"])
                let symLoc = jsonInt(frame["symbolLocation"])
                let imgOff = jsonInt(frame["imageOffset"])
                let offsetStr = imgOff.map { $0 >= 0 ? "0x\(String($0, radix: 16))" : "\($0)" }
                if let symbol {
                    let locPart = symLoc.map { " + \($0)" } ?? ""
                    let offPart = offsetStr.map { " (\($0))" } ?? ""
                    out.append("  #\(idx)  \(imgName)  \(symbol)\(locPart)\(offPart)")
                } else if let offsetStr {
                    out.append("  #\(idx)  \(imgName)  +\(offsetStr)")
                } else {
                    out.append("  #\(idx)  \(imgName)")
                }
            }
            if frames.count > maxFrames {
                out.append("  ... (\(frames.count - maxFrames) more frames)")
            }
        }

        let threads = (body["threads"] as? [[String: Any]]) ?? []
        let faultingThreadIdx: Int? = jsonInt(body["faultingThread"])
            ?? threads.firstIndex(where: { ($0["triggered"] as? Bool) == true })

        if let ft = faultingThreadIdx, ft >= 0, ft < threads.count {
            appendThreadFrames(threads[ft], header: "faultingThread \(ft)", maxFrames: 40)
        } else if let ft = faultingThreadIdx {
            out.append("faultingThread: \(ft)")
        }

        if faultingThreadIdx != 0, !threads.isEmpty {
            appendThreadFrames(threads[0], header: "thread 0 (main)", maxFrames: 25)
        }

        var graphicsImages: [String] = []
        for img in usedImages {
            let name = jsonScalarString(img["name"]) ?? ""
            let path = jsonScalarString(img["path"]) ?? ""
            let combinedLower = "\(name) \(path)".lowercased()
            guard graphicsImageKeywords.contains(where: { combinedLower.contains($0) }) else {
                continue
            }
            let label = !name.isEmpty ? name : processBasename(from: path)
            graphicsImages.append(path.isEmpty ? "  \(label)" : "  \(label)  \(path)")
            if graphicsImages.count >= 20 {
                break
            }
        }
        if !graphicsImages.isEmpty {
            out.append("loaded graphics images (\(graphicsImages.count)):")
            out.append(contentsOf: graphicsImages)
        }

        return out.joined(separator: "\n")
    }

    private static func formatPlainTextReportDigest(
        data: Data,
        fileSize: Int64,
        maxHeaderLines: Int,
        maxHeaderBytes: Int
    ) -> String {
        let text = String(decoding: data, as: UTF8.self)
        let allLines = text.components(separatedBy: .newlines)

        var outLines: [String] = []
        var headBytes = 0
        var includedCount = 0
        for line in allLines.prefix(maxHeaderLines) {
            let sepBytes = outLines.isEmpty ? 0 : 1
            let lineBytes = line.utf8.count
            if !outLines.isEmpty && headBytes + sepBytes + lineBytes > maxHeaderBytes {
                break
            }
            if outLines.isEmpty && lineBytes > maxHeaderBytes {
                outLines.append(truncateUTF8Head(line, maxBytes: maxHeaderBytes))
                headBytes = maxHeaderBytes
                includedCount += 1
                break
            }
            outLines.append(line)
            headBytes += sepBytes + lineBytes
            includedCount += 1
        }

        var excerptReachedEnd = (includedCount >= allLines.count) && (fileSize <= Int64(data.count))
        if includedCount < allLines.count,
           let markerIdx = (includedCount..<allLines.count).first(where: { isDiagnosticKeyMarkerLine(allLines[$0]) }) {
            var excerptLines: [String] = []
            var excerptBytes = 0
            let excerptLimitLines = 50
            let excerptLimitBytes = 8 * 1024
            var excerptConsumed = 0
            for line in allLines[markerIdx...].prefix(excerptLimitLines) {
                let sepBytes = excerptLines.isEmpty ? 0 : 1
                let lineBytes = line.utf8.count
                if !excerptLines.isEmpty && excerptBytes + sepBytes + lineBytes > excerptLimitBytes {
                    break
                }
                if excerptLines.isEmpty && lineBytes > excerptLimitBytes {
                    excerptLines.append(truncateUTF8Head(line, maxBytes: excerptLimitBytes))
                    excerptBytes = excerptLimitBytes
                    excerptConsumed += 1
                    break
                }
                excerptLines.append(line)
                excerptBytes += sepBytes + lineBytes
                excerptConsumed += 1
            }
            if !excerptLines.isEmpty {
                outLines.append("... [key section excerpt from line \(markerIdx + 1)] ...")
                outLines.append(contentsOf: excerptLines)
                excerptReachedEnd = (markerIdx + excerptConsumed >= allLines.count) && (fileSize <= Int64(data.count))
            }
        }

        if !excerptReachedEnd {
            outLines.append("[truncated: total \(fileSize) bytes]")
        }
        return outLines.joined(separator: "\n")
    }

    public static func extractDiagnosticReportDigest(
        at url: URL,
        name: String,
        maxHeaderLines: Int = 120,
        maxHeaderBytes: Int = 20480,
        redactionContext: DiagnosticRedactionContext = .current
    ) -> String? {
        let lineLimit = max(1, maxHeaderLines)
        let byteLimit = max(1, maxHeaderBytes)

        if name.lowercased().hasSuffix(".ips") {
            guard let prefix = readRegularFilePrefix(at: url, maxBytes: 512 * 1024) else {
                return nil
            }
            if let digest = formatIPSReportDigest(data: prefix.data) {
                return DiagnosticRedaction.redact(digest, context: redactionContext)
                    .trimmingCharacters(in: .whitespacesAndNewlines)
            }
            let plain = formatPlainTextReportDigest(
                data: prefix.data.prefix(max(64 * 1024, byteLimit)),
                fileSize: prefix.fileSize,
                maxHeaderLines: lineLimit,
                maxHeaderBytes: byteLimit
            )
            return DiagnosticRedaction.redact(plain, context: redactionContext)
                .trimmingCharacters(in: .whitespacesAndNewlines)
        }

        let readLimit = max(64 * 1024, byteLimit)
        guard let prefix = readRegularFilePrefix(at: url, maxBytes: readLimit) else {
            return nil
        }
        let plain = formatPlainTextReportDigest(
            data: prefix.data,
            fileSize: prefix.fileSize,
            maxHeaderLines: lineLimit,
            maxHeaderBytes: byteLimit
        )
        return DiagnosticRedaction.redact(plain, context: redactionContext)
            .trimmingCharacters(in: .whitespacesAndNewlines)
    }

    public static func collectDiagnosticReportsSummary(
        env: HostEnvironment,
        maxListed: Int = 20,
        maxHeaders: Int = 10,
        maxHeaderLines: Int = 120,
        maxHeaderBytes: Int = 20480,
        userMaxListed: Int = 15,
        userMaxHeaders: Int = 5,
        userMaxAgeDays: Int = 7,
        now: Date = Date(),
        redactionContext: DiagnosticRedactionContext? = nil
    ) -> String {
        let redactionCtx = redactionContext ?? Self.redactionContext(env: env)
        struct ReportEntry {
            let name: String
            let url: URL
            let size: Int64
            let mtimeSec: Int64
            let mtimeNsec: Int64
        }

        let utcFmt = ISO8601DateFormatter()
        let lineLimit = max(1, maxHeaderLines)
        var lines: [String] = []

        func appendReportSection(
            title: String,
            directoryAvailable: Bool,
            entries: [ReportEntry],
            listedLimit: Int,
            headerLimit: Int
        ) {
            if !lines.isEmpty {
                lines.append("")
            }
            lines.append(title)
            if !directoryAvailable {
                lines.append("(directory absent or unreadable)")
                return
            }
            if entries.isEmpty {
                lines.append("(none found)")
                return
            }
            let listed = entries.prefix(max(0, listedLimit))
            lines.append("matched=\(entries.count) listed=\(listed.count)")
            for entry in listed {
                let ts = utcFmt.string(from: Date(timeIntervalSince1970: TimeInterval(entry.mtimeSec)))
                lines.append("\(ts)  size=\(entry.size)  \(entry.name)")
            }
            for entry in entries.prefix(max(0, headerLimit)) {
                let ts = utcFmt.string(from: Date(timeIntervalSince1970: TimeInterval(entry.mtimeSec)))
                lines.append("")
                lines.append("--- \(entry.name) (\(ts), size=\(entry.size)) ---")
                if let digest = extractDiagnosticReportDigest(
                    at: entry.url,
                    name: entry.name,
                    maxHeaderLines: lineLimit,
                    maxHeaderBytes: maxHeaderBytes,
                    redactionContext: redactionCtx
                ) {
                    lines.append(digest.isEmpty ? "(empty)" : digest)
                } else {
                    lines.append("(unreadable)")
                }
            }
        }

        func readEntry(at fileURL: URL, name: String) -> (entry: ReportEntry, fileKey: String)? {
            var st = stat()
            guard lstat(fileURL.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFREG else {
                return nil
            }
            #if canImport(Darwin)
            let mtimeSec = Int64(st.st_mtimespec.tv_sec)
            let mtimeNsec = Int64(st.st_mtimespec.tv_nsec)
            #else
            let mtimeSec = Int64(st.st_mtim.tv_sec)
            let mtimeNsec = Int64(st.st_mtim.tv_nsec)
            #endif
            let entry = ReportEntry(
                name: name,
                url: fileURL,
                size: Int64(st.st_size),
                mtimeSec: mtimeSec,
                mtimeNsec: mtimeNsec
            )
            return (entry, "\(st.st_dev):\(st.st_ino)")
        }

        func sortNewestFirst(_ entries: inout [ReportEntry]) {
            entries.sort { a, b in
                if a.mtimeSec != b.mtimeSec { return a.mtimeSec > b.mtimeSec }
                if a.mtimeNsec != b.mtimeNsec { return a.mtimeNsec > b.mtimeNsec }
                return a.name < b.name
            }
        }

        // 1. System-wide DiagnosticReports (/Library/Logs/DiagnosticReports)
        let reportsDir = env.url(forSystemPath: "/Library/Logs/DiagnosticReports")
        var sysDirAvailable = false
        var sysEntries: [ReportEntry] = []
        if isRealDirectoryNoFollow(reportsDir),
           let names = try? FileManager.default.contentsOfDirectory(atPath: reportsDir.path) {
            sysDirAvailable = true
            for name in names where isRelevantDiagnosticReportName(name) {
                let fileURL = reportsDir.appendingPathComponent(name)
                if let parsed = readEntry(at: fileURL, name: name) {
                    sysEntries.append(parsed.entry)
                }
            }
            sortNewestFirst(&sysEntries)
        }
        appendReportSection(
            title: "=== /Library/Logs/DiagnosticReports (WindowServer*, panic-*, Garnet*, Desktop/Watchdog/GPU, *.hang, *.spin) ===",
            directoryAvailable: sysDirAvailable,
            entries: sysEntries,
            listedLimit: maxListed,
            headerLimit: maxHeaders
        )

        // 2. Per-user DiagnosticReports (~/Library/Logs/DiagnosticReports) for user-process .ips/.crash/.hang/.spin reports.
        let cutoffSec: Int64? = userMaxAgeDays > 0
            ? Int64(now.timeIntervalSince1970) - Int64(userMaxAgeDays) * 86_400
            : nil
        var userDirAvailable = false
        var seenUserFiles: Set<String> = []
        var userEntries: [ReportEntry] = []
        for homeURL in env.candidateUserHomeURLs() {
            let libURL = homeURL.appendingPathComponent("Library")
            let logsURL = libURL.appendingPathComponent("Logs")
            let userReportsDir = logsURL.appendingPathComponent("DiagnosticReports")
            guard isRealDirectoryNoFollow(homeURL),
                  isRealDirectoryNoFollow(libURL),
                  isRealDirectoryNoFollow(logsURL),
                  isRealDirectoryNoFollow(userReportsDir),
                  let names = try? FileManager.default.contentsOfDirectory(atPath: userReportsDir.path) else {
                continue
            }
            userDirAvailable = true
            for name in names where isUserDiagnosticReportName(name) {
                let fileURL = userReportsDir.appendingPathComponent(name)
                guard let parsed = readEntry(at: fileURL, name: name) else {
                    continue
                }
                if let cutoffSec, parsed.entry.mtimeSec < cutoffSec {
                    continue
                }
                if seenUserFiles.insert(parsed.fileKey).inserted {
                    userEntries.append(parsed.entry)
                }
            }
        }
        sortNewestFirst(&userEntries)
        let userSectionTitle = userMaxAgeDays > 0
            ? "=== ~/Library/Logs/DiagnosticReports (*.ips, *.crash, *.hang, *.spin, last \(userMaxAgeDays)d) ==="
            : "=== ~/Library/Logs/DiagnosticReports (*.ips, *.crash, *.hang, *.spin) ==="
        appendReportSection(
            title: userSectionTitle,
            directoryAvailable: userDirAvailable,
            entries: userEntries,
            listedLimit: userMaxListed,
            headerLimit: userMaxHeaders
        )

        return sanitizeText(lines.joined(separator: "\n") + "\n", context: redactionCtx)
    }

    private static func truncateUTF8Tail(_ text: String, maxBytes: Int) -> String {
        let utf8 = Array(text.utf8)
        guard utf8.count > maxBytes else { return text }
        var start = utf8.count - maxBytes
        // Advance past UTF-8 continuation bytes (10xxxxxx) so slicing stays valid.
        while start < utf8.count && (utf8[start] & 0xC0) == 0x80 {
            start += 1
        }
        let tail = String(decoding: utf8[start...], as: UTF8.self)
        return "[truncated to last \(maxBytes) bytes]\n\(tail)"
    }

    private static func formatCommandDump(title: String, result: CommandResult) -> String {
        let statusTag = result.timedOut ? "exit=\(result.exitCode), timed_out=true" : "exit=\(result.exitCode)"
        var parts = ["=== \(title) (\(statusTag)) ==="]
        if !result.stdout.isEmpty {
            parts.append(result.stdout.trimmingCharacters(in: .newlines))
        }
        if !result.stderr.isEmpty {
            parts.append("--- stderr ---\n\(result.stderr.trimmingCharacters(in: .newlines))")
        }
        return parts.joined(separator: "\n") + "\n"
    }

    private static func describeSystemPath(
        _ absPath: String,
        env: HostEnvironment,
        context: DiagnosticRedactionContext = .current
    ) -> String {
        let url = env.url(forSystemPath: absPath)
        var st = stat()
        if lstat(url.path, &st) != 0 {
            return "\(absPath): missing"
        }
        let ftype: String
        switch st.st_mode & S_IFMT {
        case S_IFREG: ftype = "file"
        case S_IFDIR: ftype = "dir"
        case S_IFLNK: ftype = "symlink"
        default: ftype = "other"
        }
        let modeHex = String(format: "%04o", st.st_mode & 0o7777)
        if ftype == "file" && url.lastPathComponent == "profile" {
            let content = readRegularFileTail(at: url, maxBytes: 1024)?.trimmingCharacters(in: .newlines) ?? "<unreadable>"
            return "\(absPath): \(ftype) mode=\(modeHex) size=\(st.st_size) content=\(sanitizeText(content, context: context))"
        }
        return "\(absPath): \(ftype) mode=\(modeHex) size=\(st.st_size)"
    }

    public static func parseLoadedKextUUID(fromKmutilOutput output: String, bundleID: String) -> String? {
        for rawLine in output.components(separatedBy: .newlines) {
            let cols = rawLine.split(whereSeparator: { $0.isWhitespace }).map(String.init)
            guard let idIdx = cols.firstIndex(of: bundleID) else { continue }
            for token in cols[(idIdx + 1)...] {
                if isCanonicalUUIDString(token) {
                    return token.uppercased()
                }
            }
        }
        return nil
    }

    private static func isCanonicalUUIDString(_ s: String) -> Bool {
        let bytes = Array(s.utf8)
        guard bytes.count == 36 else { return false }
        for (i, b) in bytes.enumerated() {
            if i == 8 || i == 13 || i == 18 || i == 23 {
                if b != 45 { return false }
            } else {
                let isHex = (b >= 48 && b <= 57) || (b >= 65 && b <= 70) || (b >= 97 && b <= 102)
                if !isHex { return false }
            }
        }
        return true
    }

    private static func readLE32(_ data: Data, at offset: Int) -> UInt32 {
        UInt32(data[offset])
            | (UInt32(data[offset + 1]) << 8)
            | (UInt32(data[offset + 2]) << 16)
            | (UInt32(data[offset + 3]) << 24)
    }

    /// Reads the Mach-O LC_UUID (0x1B) from a 64-bit Mach-O executable header without loading the full binary.
    public static func readMachOUUID(at url: URL) -> String? {
        guard let fh = try? FileHandle(forReadingFrom: url) else { return nil }
        defer { try? fh.close() }
        guard let header = try? fh.read(upToCount: 32), header.count == 32 else { return nil }
        guard readLE32(header, at: 0) == 0xFEEDFACF else { return nil }
        let ncmds = readLE32(header, at: 16)
        let sizeofcmds = Int(readLE32(header, at: 20))
        guard sizeofcmds >= 8, sizeofcmds <= 4 * 1024 * 1024 else { return nil }
        guard let cmds = try? fh.read(upToCount: sizeofcmds), cmds.count == sizeofcmds else { return nil }
        var off = 0
        for _ in 0..<ncmds {
            guard off + 8 <= cmds.count else { break }
            let cmd = readLE32(cmds, at: off)
            let cmdsize = Int(readLE32(cmds, at: off + 4))
            guard cmdsize >= 8, off + cmdsize <= cmds.count else { return nil }
            if cmd == 0x1B && cmdsize >= 24 {
                let u = Array(cmds[(off + 8)..<(off + 24)])
                return String(
                    format: "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                    u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
                    u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]
                )
            }
            off += cmdsize
        }
        return nil
    }

    public static func resolvePayloadKextExecutableURL(
        payloadURL: URL,
        installMode: OpenCoreInstallMode,
        bundleFilename: String,
        executableName: String,
        matchedVariantRelPath: String? = nil
    ) -> URL? {
        let fm = FileManager.default
        if installMode == .bootkc {
            let bootKCExec = payloadURL
                .appendingPathComponent("optional/bootkc")
                .appendingPathComponent(bundleFilename)
                .appendingPathComponent("Contents/MacOS")
                .appendingPathComponent(executableName)
            if fm.fileExists(atPath: bootKCExec.path) {
                return bootKCExec
            }
        } else if bundleFilename == "GarnetAccel.kext" {
            if let rel = matchedVariantRelPath, !rel.isEmpty {
                let varExec = payloadURL
                    .appendingPathComponent(rel)
                    .appendingPathComponent("Contents/MacOS")
                    .appendingPathComponent(executableName)
                if fm.fileExists(atPath: varExec.path) {
                    return varExec
                }
            }
            let idxURL = payloadURL.appendingPathComponent("variants/index.json")
            if let data = try? Data(contentsOf: idxURL),
               let idx = try? JSONDecoder().decode(VariantsIndex.self, from: data),
               let defVar = idx.variants.first(where: { $0.layoutId == idx.defaultVariant }) ?? idx.variants.first {
                let defExec = payloadURL
                    .appendingPathComponent(defVar.accelBundleRelPath)
                    .appendingPathComponent("Contents/MacOS")
                    .appendingPathComponent(executableName)
                if fm.fileExists(atPath: defExec.path) {
                    return defExec
                }
            }
        }
        let directExec = payloadURL
            .appendingPathComponent(bundleFilename)
            .appendingPathComponent("Contents/MacOS")
            .appendingPathComponent(executableName)
        return fm.fileExists(atPath: directExec.path) ? directExec : nil
    }

    public struct LoadedKextUUIDCheck: Equatable, Sendable {
        public let bundleFilename: String
        public let bundleID: String
        public let loadedUUID: String
        public let expectedUUID: String
        public var matches: Bool { loadedUUID == expectedUUID }
    }

    public static func checkLoadedKextUUIDs(
        kmutilOutput: String,
        payloadURL: URL,
        installMode: OpenCoreInstallMode,
        matchedVariantRelPath: String? = nil
    ) -> [LoadedKextUUIDCheck] {
        let targets: [(bundle: String, bundleID: String, exec: String)] = [
            ("Garnet.kext", SystemDiskInstaller.garnetBundleID, "Garnet"),
            ("GarnetHDAU.kext", SystemDiskInstaller.hdauBundleID, "GarnetHDAU"),
            ("GarnetAccel.kext", SystemDiskInstaller.accelBundleID, "GarnetAccel")
        ]
        var results: [LoadedKextUUIDCheck] = []
        for t in targets {
            guard let loadedUUID = parseLoadedKextUUID(fromKmutilOutput: kmutilOutput, bundleID: t.bundleID),
                  let expectedExec = resolvePayloadKextExecutableURL(
                      payloadURL: payloadURL,
                      installMode: installMode,
                      bundleFilename: t.bundle,
                      executableName: t.exec,
                      matchedVariantRelPath: matchedVariantRelPath
                  ),
                  let expectedUUID = readMachOUUID(at: expectedExec) else {
                continue
            }
            results.append(LoadedKextUUIDCheck(
                bundleFilename: t.bundle,
                bundleID: t.bundleID,
                loadedUUID: loadedUUID,
                expectedUUID: expectedUUID
            ))
        }
        return results
    }

    /// Verifies that EFI/OC/Kexts/{Garnet,GarnetHDAU,GarnetAccel}.kext (plus bundled
    /// GarnetAnchorInjector.kext and AMFIAnchor.kext when present in payload) match the payload.
    /// Returns `nil` if the payload does not provide readable BootKC kext binaries.
    public static func efiBootKCKextsMatchPayload(configURL: URL, payloadURL: URL) -> Bool? {
        let fm = FileManager.default
        let kextsDir = configURL.deletingLastPathComponent().appendingPathComponent("Kexts")
        let targets: [(bundle: String, exec: String)] = [
            ("Garnet.kext", "Garnet"),
            ("GarnetHDAU.kext", "GarnetHDAU"),
            ("GarnetAccel.kext", "GarnetAccel"),
        ]
        for target in targets {
            guard let payloadExec = resolvePayloadKextExecutableURL(
                payloadURL: payloadURL,
                installMode: .bootkc,
                bundleFilename: target.bundle,
                executableName: target.exec
            ), let expectedUUID = readMachOUUID(at: payloadExec) else {
                return nil
            }
            let efiExec = kextsDir
                .appendingPathComponent(target.bundle)
                .appendingPathComponent("Contents/MacOS")
                .appendingPathComponent(target.exec)
            guard let actualUUID = readMachOUUID(at: efiExec), actualUUID == expectedUUID else {
                return false
            }
        }
        // Prevent AMFI black-screen-with-cursor boots when Root CA / AMFIAnchor drifts in EFI.
        let payloadAnchorPlist = payloadURL.appendingPathComponent("optional/GarnetAnchorInjector.kext/Contents/Info.plist")
        if fm.fileExists(atPath: payloadAnchorPlist.path) {
            let efiAnchorPlist = kextsDir.appendingPathComponent("GarnetAnchorInjector.kext/Contents/Info.plist")
            var st = stat()
            guard lstat(efiAnchorPlist.path, &st) == 0,
                  (st.st_mode & S_IFMT) == S_IFREG,
                  let expectedData = try? Data(contentsOf: payloadAnchorPlist),
                  let actualData = try? Data(contentsOf: efiAnchorPlist),
                  actualData == expectedData else {
                return false
            }
        }
        let payloadAmfiExec = payloadURL.appendingPathComponent("optional/AMFIAnchor.kext/Contents/MacOS/AMFIAnchor")
        if fm.fileExists(atPath: payloadAmfiExec.path) {
            let efiAmfiExec = kextsDir.appendingPathComponent("AMFIAnchor.kext/Contents/MacOS/AMFIAnchor")
            guard let expectedUUID = readMachOUUID(at: payloadAmfiExec),
                  let actualUUID = readMachOUUID(at: efiAmfiExec),
                  actualUUID == expectedUUID else {
                return false
            }
        }
        return true
    }

    public static func inspectInstalledGPUBundleState(
        env: HostEnvironment,
        payloadURL: URL? = nil,
        installMode: OpenCoreInstallMode = .auxkc
    ) -> InstalledGPUBundleState {
        let fm = FileManager.default
        let metalURL = env.url(forSystemPath: "\(GarnetPaths.gpuBundlesDir)/GarnetMetal.bundle")
        let vaURL = env.url(forSystemPath: GarnetPaths.vaDriverBundlePath)
        let vulkanURL = env.url(forSystemPath: GarnetPaths.vulkanBundlePath)
        let zinkURL = env.url(forSystemPath: GarnetPaths.zinkGLBundlePath)
        let metalPresent = fm.fileExists(atPath: metalURL.path)
        let vaPresent = fm.fileExists(atPath: vaURL.path)
        let vulkanPresent = fm.fileExists(atPath: vulkanURL.path)
        let zinkPresent = fm.fileExists(atPath: zinkURL.path)

        let primaryManifestURL = env.url(forSystemPath: GarnetPaths.manifestPath)
        let legacyManifestURL = env.url(forSystemPath: GarnetPaths.legacyManifestPath)
        let installedManifestURL = fm.fileExists(atPath: primaryManifestURL.path) ? primaryManifestURL : legacyManifestURL
        let installedKV = fm.fileExists(atPath: installedManifestURL.path)
            ? ((try? PayloadVerifier.parseKVFile(at: installedManifestURL)) ?? [:])
            : [:]
        let installedVersion = installedKV["GARNET_VERSION"]?.trimmingCharacters(in: .whitespacesAndNewlines)
        let installedBuildUTC = installedKV["BUILD_UTC"]?.trimmingCharacters(in: .whitespacesAndNewlines)

        let payloadKV: [String: String]
        if let payloadURL {
            let pManifest = payloadURL.appendingPathComponent("MANIFEST.txt")
            payloadKV = fm.fileExists(atPath: pManifest.path)
                ? ((try? PayloadVerifier.parseKVFile(at: pManifest)) ?? [:])
                : [:]
        } else {
            payloadKV = [:]
        }
        let payloadVersion = payloadKV["GARNET_VERSION"]?.trimmingCharacters(in: .whitespacesAndNewlines)
        let payloadBuildUTC = payloadKV["BUILD_UTC"]?.trimmingCharacters(in: .whitespacesAndNewlines)

        let versionMatches: Bool
        if let pVer = payloadVersion, !pVer.isEmpty {
            if installedVersion != pVer {
                versionMatches = false
            } else if let pUTC = payloadBuildUTC, !pUTC.isEmpty,
                      let iUTC = installedBuildUTC, !iUTC.isEmpty {
                versionMatches = (iUTC == pUTC)
            } else {
                versionMatches = true
            }
        } else {
            versionMatches = metalPresent
        }

        let km = env.runner.run("/usr/bin/kmutil", ["showloaded", "--list-only"], timeoutSeconds: 15).stdout
        let loadedDriverUUID = parseLoadedKextUUID(fromKmutilOutput: km, bundleID: SystemDiskInstaller.garnetBundleID)
        let expectedDriverUUID: String?
        let kextChecks: [LoadedKextUUIDCheck]
        if let payloadURL {
            if let execURL = resolvePayloadKextExecutableURL(
                payloadURL: payloadURL,
                installMode: installMode,
                bundleFilename: "Garnet.kext",
                executableName: "Garnet"
            ) {
                expectedDriverUUID = readMachOUUID(at: execURL)
            } else {
                expectedDriverUUID = nil
            }
            var matchedVariantRel: String? = nil
            if installMode == .auxkc {
                if let lm = try? MachOKCVerifier.matchVariant(
                    variantsDirPayload: payloadURL,
                    bootKCPath: env.url(forSystemPath: env.bootKCPath).path,
                    systemKCPath: env.url(forSystemPath: env.systemKCPath).path
                ),
                   lm.matched {
                    matchedVariantRel = lm.matchedVariantRelPath
                }
            }
            kextChecks = checkLoadedKextUUIDs(
                kmutilOutput: km,
                payloadURL: payloadURL,
                installMode: installMode,
                matchedVariantRelPath: matchedVariantRel
            )
        } else {
            expectedDriverUUID = nil
            kextChecks = []
        }
        let mismatchedChecks = kextChecks.filter { !$0.matches }
        let mismatchedLoadedKexts = mismatchedChecks.map {
            "\($0.bundleFilename) (\($0.loadedUUID) != \($0.expectedUUID))"
        }
        let driverKextMatchesPayload: Bool?
        if !kextChecks.isEmpty {
            driverKextMatchesPayload = mismatchedChecks.isEmpty
        } else if let loaded = loadedDriverUUID, let expected = expectedDriverUUID {
            driverKextMatchesPayload = (loaded == expected)
        } else {
            driverKextMatchesPayload = nil
        }

        let vulkanMatchesPayload: Bool = {
            guard let payloadURL else { return true }
            let payloadRadvURL = payloadURL.appendingPathComponent("optional/vulkan/libvulkan_radeon.dylib")
            guard fm.fileExists(atPath: payloadRadvURL.path) else { return true }
            let installedRadvURL = env.url(forSystemPath: GarnetPaths.sharedRadvDylibPath)
            guard vulkanPresent,
                  fm.fileExists(atPath: installedRadvURL.path),
                  let expectedHash = try? PayloadVerifier.sha256Hex(fileURL: payloadRadvURL),
                  let actualHash = try? PayloadVerifier.sha256Hex(fileURL: installedRadvURL) else {
                return false
            }
            return expectedHash == actualHash
        }()

        let zinkMatchesPayload: Bool = {
            guard let payloadURL else { return true }
            let payloadZinkURL = payloadURL.appendingPathComponent(GarnetPaths.zinkGLPayloadRelPath)
            guard fm.fileExists(atPath: payloadZinkURL.path) else { return true }
            guard zinkPresent else { return false }
            let payloadExecURL = payloadZinkURL.appendingPathComponent("Contents/MacOS/\(GarnetPaths.zinkGLExecutableName)")
            guard fm.fileExists(atPath: payloadExecURL.path) else { return true }
            let installedExecURL = env.url(forSystemPath: GarnetPaths.zinkGLExecutablePath)
            guard fm.fileExists(atPath: installedExecURL.path),
                  let expectedHash = try? PayloadVerifier.sha256Hex(fileURL: payloadExecURL),
                  let actualHash = try? PayloadVerifier.sha256Hex(fileURL: installedExecURL) else {
                return false
            }
            return expectedHash == actualHash
        }()

        return InstalledGPUBundleState(
            metalBundlePresent: metalPresent,
            vaDriverPresent: vaPresent,
            vulkanBundlePresent: vulkanPresent,
            zinkGLBundlePresent: zinkPresent,
            installedVersion: installedVersion?.isEmpty == true ? nil : installedVersion,
            payloadVersion: payloadVersion?.isEmpty == true ? nil : payloadVersion,
            installedBuildUTC: installedBuildUTC?.isEmpty == true ? nil : installedBuildUTC,
            payloadBuildUTC: payloadBuildUTC?.isEmpty == true ? nil : payloadBuildUTC,
            matchesCurrentPayload: metalPresent && versionMatches && vulkanMatchesPayload && zinkMatchesPayload,
            loadedDriverUUID: loadedDriverUUID,
            expectedDriverUUID: expectedDriverUUID,
            driverKextMatchesPayload: driverKextMatchesPayload,
            mismatchedLoadedKexts: mismatchedLoadedKexts
        )
    }

    public static func inferredInstallMode(
        env: HostEnvironment,
        status: RuntimeStatusReport? = nil
    ) -> OpenCoreInstallMode {
        if SystemDiskInstaller.detectInstalledMode(env: env) == .bootkc {
            return .bootkc
        }
        let sipReady = status?.sipReadyForAuxKC ?? env.readSIPStatus().readyForAuxKC
        let drvLoaded = status?.driverLoaded ?? false
        let leGarnetPath = env.url(forSystemPath: "\(GarnetPaths.extensionsDir)/Garnet.kext").path
        let hasLEGarnet = FileManager.default.fileExists(atPath: leGarnetPath)
        if !sipReady && (drvLoaded || !hasLEGarnet) {
            return .bootkc
        }
        return .auxkc
    }

    public static let maxExportArchiveBytes: Int = 200 * 1024 * 1024

    private static let exportTrimTiers: [[(name: String, keepTail: Bool)]] = [
        // Tier 1: streaming and rolling logs (preserve newest tail).
        [
            ("unified-logs-30m.txt", true),
            ("boot-history-24h.txt", true),
            ("kernel-logs-15m.txt", true),
            ("dmesg.txt", true),
            ("power-sleep.txt", true),
            ("app-action-log.txt", true),
            ("recovery.log", true),
            ("recovery-complete.txt", true),
            ("driver-failed-boot.log", true),
            ("recovery.stdout", true),
            ("recovery.stderr", true),
            ("translate.stdout", true),
            ("translate.stderr", true),
            ("legacy-translate.stdout", true),
            ("legacy-translate.stderr", true)
        ],
        // Tier 2: verbose snapshots and command dumps.
        [
            ("ioreg-accel-display.txt", false),
            ("ioreg-pci.txt", false),
            ("ioreg-garnet.txt", false),
            ("ioreg-amfianchor.txt", false),
            ("kmutil-showloaded.txt", false),
            ("displays.txt", false),
            ("processes.txt", false),
            ("launchctl-com.garnet.native-translate.txt", false),
            ("installed-MANIFEST.txt", false),
            ("garnettest-log.txt", true),
            ("garnettest-info.txt", false),
            ("garnettest-counters.txt", false),
            ("garnettest-metrics.txt", false),
            ("garnettest-pipestat.txt", false),
            ("garnettest-vramstat.txt", false),
            ("garnettest-vcnctl-status.txt", false)
        ],
        // Tier 3: newest-first crash/hang/spin summaries.
        [
            ("diagnostic-reports.txt", false)
        ]
    ]

    private static func regularFileSizes(in dir: URL, excluding: Set<String> = []) -> [String: Int] {
        let fm = FileManager.default
        guard let names = try? fm.contentsOfDirectory(atPath: dir.path) else { return [:] }
        var sizes: [String: Int] = [:]
        for name in names where !excluding.contains(name) {
            let url = dir.appendingPathComponent(name)
            var st = stat()
            guard lstat(url.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFREG else { continue }
            sizes[name] = Int(st.st_size)
        }
        return sizes
    }

    private static func trimFileInPlace(at url: URL, maxBytes: Int, keepTail: Bool, budgetLimitBytes: Int) -> Int {
        guard let data = try? Data(contentsOf: url) else { return 0 }
        let currentSize = data.count
        guard currentSize > maxBytes else { return currentSize }
        if maxBytes <= 0 {
            try? Data().write(to: url, options: .atomic)
            return 0
        }

        let marker = keepTail
            ? "[truncated to fit \(budgetLimitBytes)-byte export limit]\n"
            : "\n[truncated to fit \(budgetLimitBytes)-byte export limit]\n"
        let markerBytes = Array(marker.utf8)
        let bytes = [UInt8](data)
        var out: [UInt8] = []

        if maxBytes <= markerBytes.count {
            if keepTail {
                var start = bytes.count - maxBytes
                while start < bytes.count && (bytes[start] & 0xC0) == 0x80 {
                    start += 1
                }
                out = Array(bytes[start...])
            } else {
                var end = maxBytes
                while end > 0 && (bytes[end] & 0xC0) == 0x80 {
                    end -= 1
                }
                out = Array(bytes[..<end])
            }
        } else {
            let payloadBudget = maxBytes - markerBytes.count
            if keepTail {
                var start = bytes.count - payloadBudget
                while start < bytes.count && (bytes[start] & 0xC0) == 0x80 {
                    start += 1
                }
                out.reserveCapacity(markerBytes.count + (bytes.count - start))
                out.append(contentsOf: markerBytes)
                out.append(contentsOf: bytes[start...])
            } else {
                var end = payloadBudget
                while end > 0 && (bytes[end] & 0xC0) == 0x80 {
                    end -= 1
                }
                out.reserveCapacity(end + markerBytes.count)
                out.append(contentsOf: bytes[..<end])
                out.append(contentsOf: markerBytes)
            }
        }

        try? Data(out).write(to: url, options: .atomic)
        return out.count
    }

    private static func enforceExportSizeBudget(
        stageDir: URL,
        targetStagedBytes: Int,
        maxArchiveBytes: Int
    ) -> (enforced: Bool, stagedBytes: Int, trimmedFiles: [String]) {
        var sizes = regularFileSizes(in: stageDir, excluding: ["capture-summary.txt"])
        var total = sizes.values.reduce(0, +)
        guard total > targetStagedBytes else {
            return (false, total, [])
        }

        var trimmedSet: Set<String> = []
        let pass1Floor = min(4096, max(256, targetStagedBytes / 16))
        for minFloor in [pass1Floor, 0] {
            guard total > targetStagedBytes else { break }
            for tier in exportTrimTiers {
                guard total > targetStagedBytes else { break }
                let ordered = tier
                    .compactMap { entry -> (name: String, keepTail: Bool, size: Int)? in
                        guard let sz = sizes[entry.name], sz > minFloor else { return nil }
                        return (entry.name, entry.keepTail, sz)
                    }
                    .sorted { a, b in
                        if a.size != b.size { return a.size > b.size }
                        return a.name < b.name
                    }
                for item in ordered {
                    guard total > targetStagedBytes else { break }
                    let excess = total - targetStagedBytes
                    let maxShrink = item.size - minFloor
                    guard maxShrink > 0 else { continue }
                    let targetSize = item.size - min(excess, maxShrink)
                    let url = stageDir.appendingPathComponent(item.name)
                    let newSize = trimFileInPlace(
                        at: url,
                        maxBytes: targetSize,
                        keepTail: item.keepTail,
                        budgetLimitBytes: maxArchiveBytes
                    )
                    if newSize < item.size {
                        total -= (item.size - newSize)
                        sizes[item.name] = newSize
                        trimmedSet.insert(item.name)
                    }
                }
            }
        }
        return (true, total, trimmedSet.sorted())
    }

    public static func exportSanitizedDiagnostics(
        toArchive archiveURL: URL,
        env: HostEnvironment,
        payloadURL: URL? = nil,
        appActionLog: String? = nil,
        maxArchiveBytes: Int = DiagnosticsManager.maxExportArchiveBytes
    ) throws -> URL {
        guard maxArchiveBytes > 0 else {
            throw NSError(
                domain: "GarnetDiag",
                code: 22,
                userInfo: [NSLocalizedDescriptionKey: "Invalid diagnostics archive size limit: \(maxArchiveBytes)"]
            )
        }
        let fm = FileManager.default
        let stageDir = fm.temporaryDirectory.appendingPathComponent("garnet-diag-\(UUID().uuidString)")
        try fm.createDirectory(at: stageDir, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: stageDir) }

        var summaryLines: [String] = []
        var timedOutCount = 0
        let utcFmt = ISO8601DateFormatter()
        summaryLines.append("timestamp_utc=\(utcFmt.string(from: Date()))")
        summaryLines.append("macos=\(env.readProductVersion()) (\(env.readBuildVersion()))")
        summaryLines.append("arch=\(env.readArch())")
        summaryLines.append("effective_uid=\(env.effectiveUID)")

        let redactionCtx = redactionContext(env: env)
        func writeText(_ name: String, _ text: String) {
            let ok = (try? sanitizeText(text, context: redactionCtx).data(using: .utf8)?.write(to: stageDir.appendingPathComponent(name))) != nil
            summaryLines.append("artifact.\(name)=\(ok ? "written" : "write_failed")")
        }

        func runDiag(
            _ label: String,
            _ executable: String,
            _ arguments: [String],
            timeoutSeconds: TimeInterval,
            maxOutputBytes: Int = 4 * 1024 * 1024,
            retainTail: Bool = false
        ) -> CommandResult {
            let res = env.runner.run(
                executable,
                arguments: arguments,
                environment: nil,
                timeoutSeconds: timeoutSeconds,
                maxOutputBytes: maxOutputBytes,
                retainTail: retainTail
            )
            if res.timedOut {
                timedOutCount += 1
                summaryLines.append("timeout.\(label)=timed_out(\(Int(timeoutSeconds))s)")
            }
            return res
        }

        let status = collectStatus(env: env)
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys]
        let statusRaw = String(decoding: try enc.encode(status), as: UTF8.self)
        try sanitizeText(statusRaw, context: redactionCtx).data(using: .utf8)?.write(to: stageDir.appendingPathComponent("status.json"))
        summaryLines.append("artifact.status.json=written")

        if let pURL = payloadURL {
            let inferredMode = inferredInstallMode(env: env, status: status)
            let preflight = PreflightChecker.run(env: env, payloadURL: pURL, installMode: inferredMode)
            let preflightRaw = String(decoding: try enc.encode(preflight), as: UTF8.self)
            try sanitizeText(preflightRaw, context: redactionCtx).data(using: .utf8)?.write(to: stageDir.appendingPathComponent("preflight.json"))
            summaryLines.append("artifact.preflight.json=written(mode=\(inferredMode.rawValue))")
        } else {
            summaryLines.append("artifact.preflight.json=skipped(no_payload)")
        }

        let ioregRaw = runDiag("ioreg-garnet", "/usr/sbin/ioreg", ["-rc", "GarnetDriver", "-d", "3"], timeoutSeconds: 10).stdout
        writeText("ioreg-garnet.txt", ioregRaw)

        let pciRaw = runDiag("ioreg-pci", "/usr/sbin/ioreg", ["-rc", "IOPCIDevice", "-d", "1", "-l"], timeoutSeconds: 10).stdout
        writeText("ioreg-pci.txt", pciRaw)

        let accelIoregRes = runDiag("ioreg-accel", "/usr/sbin/ioreg", ["-rc", "GarnetAccelerator", "-d", "3", "-l"], timeoutSeconds: 10)
        let accelDispParts = [
            ("ioreg -rc GarnetAccelerator -d 3 -l", accelIoregRes),
            ("ioreg -rc AMDGarnetPrimaryFramebuffer -d 2", runDiag("ioreg-primary-fb", "/usr/sbin/ioreg", ["-rc", "AMDGarnetPrimaryFramebuffer", "-d", "2"], timeoutSeconds: 10)),
            ("ioreg -rc GarnetDisplayNub -d 2", runDiag("ioreg-disp-nub", "/usr/sbin/ioreg", ["-rc", "GarnetDisplayNub", "-d", "2"], timeoutSeconds: 10)),
            ("ioreg -rc GarnetFramebuffer -d 2", runDiag("ioreg-fb", "/usr/sbin/ioreg", ["-rc", "GarnetFramebuffer", "-d", "2"], timeoutSeconds: 10)),
            ("ioreg -rc GarnetHDAU -d 2", runDiag("ioreg-hdau", "/usr/sbin/ioreg", ["-rc", "GarnetHDAU", "-d", "2"], timeoutSeconds: 10)),
            ("ioreg -rc GarnetBootFramebufferHold -d 2", runDiag("ioreg-boot-fb-hold", "/usr/sbin/ioreg", ["-rc", "GarnetBootFramebufferHold", "-d", "2"], timeoutSeconds: 10)),
            ("ioreg -rc GarnetPCIBarCompat -d 1", runDiag("ioreg-pci-compat", "/usr/sbin/ioreg", ["-rc", "GarnetPCIBarCompat", "-d", "1"], timeoutSeconds: 10))
        ].map { formatCommandDump(title: $0.0, result: $0.1) }
        writeText("ioreg-accel-display.txt", accelDispParts.joined(separator: "\n"))

        let nativeClientIoreg = runDiag("ioreg-native-client", "/usr/sbin/ioreg", ["-rc", "IOAccelGarnetNativeClient", "-d", "1"], timeoutSeconds: 10).stdout
        let driverUserClientIoreg = runDiag("ioreg-user-client", "/usr/sbin/ioreg", ["-rc", "GarnetUserClient", "-d", "1"], timeoutSeconds: 10).stdout
        let gpuClients = parseGPUUserClients(fromIoregOutputs: [
            accelIoregRes.stdout,
            nativeClientIoreg,
            driverUserClientIoreg,
            ioregRaw
        ])

        let amfiRaw = runDiag("ioreg-amfianchor", "/usr/sbin/ioreg", ["-r", "-c", "AMFIAnchor", "-l"], timeoutSeconds: 10).stdout
        try sanitizeText(amfiRaw, context: redactionCtx).data(using: .utf8)?.write(to: stageDir.appendingPathComponent("ioreg-amfianchor.txt"))

        let logTailLimit = 256 * 1024
        for (srcAbs, dstName) in [
            (GarnetPaths.recoveryLogPath, "recovery.log"),
            (GarnetPaths.recoveryCompletePath, "recovery-complete.txt"),
            (GarnetPaths.failedBootDriverLogPath, "driver-failed-boot.log")
        ] {
            let u = env.url(forSystemPath: srcAbs)
            if let text = readRegularFileTail(at: u, maxBytes: logTailLimit) {
                writeText(dstName, text)
            } else {
                summaryLines.append("artifact.\(dstName)=\(missingFileReason(at: u))(\(srcAbs))")
            }
        }

        let kmLoaded = runDiag("kmutil-showloaded", "/usr/bin/kmutil", ["showloaded"], timeoutSeconds: 15).stdout
        writeText("kmutil-showloaded.txt", kmLoaded)

        let sysInfoParts = [
            ("sw_vers", runDiag("sw_vers", "/usr/bin/sw_vers", [], timeoutSeconds: 10)),
            ("uname -a", runDiag("uname", "/usr/bin/uname", ["-a"], timeoutSeconds: 10)),
            ("sysctl kern.osversion", runDiag("sysctl-osversion", "/usr/sbin/sysctl", ["-n", "kern.osversion"], timeoutSeconds: 10)),
            ("sysctl kern.bootargs", runDiag("sysctl-bootargs", "/usr/sbin/sysctl", ["-n", "kern.bootargs"], timeoutSeconds: 10)),
            ("sysctl kern.boottime", runDiag("sysctl-boottime", "/usr/sbin/sysctl", ["-n", "kern.boottime"], timeoutSeconds: 10)),
            ("csrutil status", runDiag("csrutil", "/usr/bin/csrutil", ["status"], timeoutSeconds: 10))
        ].map { formatCommandDump(title: $0.0, result: $0.1) }
        writeText("system-info.txt", sysInfoParts.joined(separator: "\n"))

        if env.effectiveUID == 0 {
            let dmesgRes = runDiag("dmesg", "/sbin/dmesg", [], timeoutSeconds: 15, maxOutputBytes: 2 * 1024 * 1024, retainTail: true)
            let dmesgBody = truncateUTF8Tail(formatCommandDump(title: "dmesg", result: dmesgRes), maxBytes: 512 * 1024)
            writeText("dmesg.txt", dmesgBody)
        } else {
            summaryLines.append("artifact.dmesg.txt=skipped(uid=\(env.effectiveUID))")
        }

        let activationPaths = [
            GarnetPaths.profilePath,
            GarnetPaths.legacyProfilePath,
            "\(GarnetPaths.extensionsDir)/Garnet.kext",
            "\(GarnetPaths.extensionsDir)/GarnetAccel.kext",
            "\(GarnetPaths.gpuBundlesDir)/GarnetMetal.bundle",
            GarnetPaths.vaDriverBundlePath,
            GarnetPaths.vaDriverExecutablePath,
            GarnetPaths.sharedRadvDylibPath,
            GarnetPaths.videoToolboxBridgePath,
            "\(GarnetPaths.appInstallPath)/\(GarnetPaths.mediaExtensionBundleRelPath)",
            "\(GarnetPaths.launchDaemonsDir)/com.garnet.native-translate.plist",
            GarnetPaths.recoveryDaemonPath,
            GarnetPaths.firmwareDir,
            GarnetPaths.firmwareManifestPath,
            GarnetPaths.nativeSupportDir,
            GarnetPaths.legacyNativeSupportDir,
            GarnetPaths.auxKCPath
        ]
        writeText("activation-state.txt", activationPaths.map { describeSystemPath($0, env: env, context: redactionCtx) }.joined(separator: "\n") + "\n")

        let logFiles: [(name: String, path: String)] = [
            ("recovery.stdout", "\(GarnetPaths.logsDir)/recovery.stdout"),
            ("recovery.stderr", "\(GarnetPaths.logsDir)/recovery.stderr"),
            ("translate.stdout", "\(GarnetPaths.translateLogsDir)/translate.stdout"),
            ("translate.stderr", "\(GarnetPaths.translateLogsDir)/translate.stderr"),
            ("legacy-translate.stdout", "\(GarnetPaths.legacyTranslateLogsDir)/translate.stdout"),
            ("legacy-translate.stderr", "\(GarnetPaths.legacyTranslateLogsDir)/translate.stderr")
        ]
        for lf in logFiles {
            let u = env.url(forSystemPath: lf.path)
            if let text = readRegularFileTail(at: u, maxBytes: logTailLimit) {
                writeText(lf.name, text)
            } else {
                summaryLines.append("artifact.\(lf.name)=\(missingFileReason(at: u))(\(lf.path))")
            }
        }

        let nvramParts = [
            ("nvram-watchdog", bootWatchdogNVRAMKey),
            ("nvram-recover-action", recoverActionNVRAMKey),
            ("nvram-recover-esp", recoverEspStatusNVRAMKey)
        ].map { label, key in
            formatCommandDump(
                title: "nvram \(key)",
                result: runDiag(label, "/usr/sbin/nvram", [key], timeoutSeconds: 10)
            )
        }
        writeText("garnet-nvram.txt", nvramParts.joined(separator: "\n"))

        writeText("diagnostic-reports.txt", collectDiagnosticReportsSummary(env: env, redactionContext: redactionCtx))

        let launchXlate = runDiag("launchctl-translate", "/bin/launchctl", ["print", "system/com.garnet.native-translate"], timeoutSeconds: 10)
        writeText("launchctl-com.garnet.native-translate.txt", formatCommandDump(title: "launchctl print system/com.garnet.native-translate", result: launchXlate))

        let displaysRes = runDiag("system_profiler-displays", "/usr/sbin/system_profiler", ["SPDisplaysDataType", "-timeout", "15"], timeoutSeconds: 20)
        writeText("displays.txt", formatCommandDump(title: "system_profiler SPDisplaysDataType -timeout 15", result: displaysRes))

        let psRes = runDiag("ps", "/bin/ps", ["-axww", "-o", "pid,ppid,pcpu,pmem,etime,comm"], timeoutSeconds: 10)
        let psOut = formatProcessesReport(psResult: psRes, gpuClients: gpuClients)
        writeText("processes.txt", psOut)

        let pmsetAssertionsRes = runDiag("pmset-assertions", "/usr/bin/pmset", ["-g", "assertions"], timeoutSeconds: 10)
        let pmsetCustomRes = runDiag("pmset-custom", "/usr/bin/pmset", ["-g", "custom"], timeoutSeconds: 10)
        let pmsetLogRes = runDiag("pmset-log", "/usr/bin/pmset", ["-g", "log"], timeoutSeconds: 10, maxOutputBytes: 512 * 1024, retainTail: true)
        let pmsetLogTruncated = CommandResult(
            exitCode: pmsetLogRes.exitCode,
            stdout: truncateUTF8Tail(pmsetLogRes.stdout, maxBytes: 128 * 1024),
            stderr: pmsetLogRes.stderr,
            timedOut: pmsetLogRes.timedOut
        )
        let powerSleepParts = [
            formatCommandDump(title: "pmset -g assertions", result: pmsetAssertionsRes),
            formatCommandDump(title: "pmset -g custom", result: pmsetCustomRes),
            formatCommandDump(title: "pmset -g log", result: pmsetLogTruncated)
        ]
        writeText("power-sleep.txt", powerSleepParts.joined(separator: "\n"))

        let logShowRes = runDiag(
            "log-show-15m",
            "/usr/bin/log",
            ["show", "--last", "15m", "--predicate", kernelLogs15mPredicate],
            timeoutSeconds: 20,
            maxOutputBytes: 4 * 1024 * 1024,
            retainTail: true
        )
        writeText("kernel-logs-15m.txt", logShowRes.timedOut ? formatCommandDump(title: "log show --last 15m", result: logShowRes) : logShowRes.stdout)

        let unifiedRes = runDiag(
            "log-show-30m",
            "/usr/bin/log",
            ["show", "--last", "30m", "--style", "compact", "--info", "--predicate", unifiedLogs30mPredicate],
            timeoutSeconds: 20,
            maxOutputBytes: 12 * 1024 * 1024,
            retainTail: true
        )
        let unifiedBody = truncateUTF8Tail(formatCommandDump(title: "log show --last 30m", result: unifiedRes), maxBytes: 4 * 1024 * 1024)
        writeText("unified-logs-30m.txt", unifiedBody)

        // Omit --info on the 24h window so log show scans only default/error/fault persisted
        // entries instead of multi-GB .tracev3 info archives.
        let bootHistoryRes = runDiag(
            "log-show-24h",
            "/usr/bin/log",
            ["show", "--last", "24h", "--style", "compact", "--predicate", bootHistory24hPredicate],
            timeoutSeconds: 25,
            maxOutputBytes: 8 * 1024 * 1024,
            retainTail: true
        )
        let bootHistoryBody = truncateUTF8Tail(formatCommandDump(title: "log show --last 24h", result: bootHistoryRes), maxBytes: 1024 * 1024)
        writeText("boot-history-24h.txt", bootHistoryBody)

        let primaryTest = env.url(forSystemPath: GarnetPaths.garnetTestPath)
        let legacyTest = env.url(forSystemPath: GarnetPaths.legacyGarnetTestPath)
        let garnettest = fm.isExecutableFile(atPath: primaryTest.path) ? primaryTest : legacyTest
        if env.effectiveUID == 0 && fm.isExecutableFile(atPath: garnettest.path) {
            let gtCmds: [(String, [String])] = [
                ("garnettest-info.txt", ["info"]),
                ("garnettest-log.txt", ["log"]),
                ("garnettest-counters.txt", ["counters"]),
                ("garnettest-metrics.txt", ["metrics"]),
                ("garnettest-pipestat.txt", ["accel", "pipestat"]),
                ("garnettest-vramstat.txt", ["accel", "vramstat"]),
                ("garnettest-vcnctl-status.txt", ["accel", "vcnctl", "status"])
            ]
            for (fname, gtArgs) in gtCmds {
                let res = runDiag("garnettest-\(gtArgs.joined(separator: "-"))", garnettest.path, gtArgs, timeoutSeconds: 15)
                writeText(fname, formatCommandDump(title: "garnettest \(gtArgs.joined(separator: " "))", result: res))
            }
        } else {
            summaryLines.append("artifact.garnettest=skipped(uid=\(env.effectiveUID),exists=\(fm.isExecutableFile(atPath: garnettest.path)))")
        }

        let diagManifestURL: URL = {
            let u = env.url(forSystemPath: GarnetPaths.manifestPath)
            return fm.fileExists(atPath: u.path) ? u : env.url(forSystemPath: GarnetPaths.legacyManifestPath)
        }()
        if let manifest = try? String(contentsOf: diagManifestURL, encoding: .utf8) {
            writeText("installed-MANIFEST.txt", manifest)
        } else {
            summaryLines.append("artifact.installed-MANIFEST.txt=absent")
        }
        if let denyURL = DenylistManager.resolvedReadURL(env: env),
           let deny = try? String(contentsOf: denyURL, encoding: .utf8) {
            writeText("app-denylist.txt", deny)
        } else {
            summaryLines.append("artifact.app-denylist.txt=absent")
        }

        if let appActionLog, !appActionLog.isEmpty {
            writeText("app-action-log.txt", appActionLog)
        }

        summaryLines.append("timeouts.count=\(timedOutCount)")

        var budgetEnforced = false
        var trimmedFiles: Set<String> = []
        func buildArchive(targetStagedBytes: Int) throws -> Int {
            let budget = enforceExportSizeBudget(
                stageDir: stageDir,
                targetStagedBytes: targetStagedBytes,
                maxArchiveBytes: maxArchiveBytes
            )
            if budget.enforced {
                budgetEnforced = true
                trimmedFiles.formUnion(budget.trimmedFiles)
            }
            var finalSummary = summaryLines
            finalSummary.append("budget.max_bytes=\(maxArchiveBytes)")
            finalSummary.append("budget.enforced=\(budgetEnforced)")
            if !trimmedFiles.isEmpty {
                finalSummary.append("budget.trimmed_files=\(trimmedFiles.sorted().joined(separator: ","))")
            }
            finalSummary.append("budget.staged_bytes=\(budget.stagedBytes)")
            try sanitizeText(finalSummary.joined(separator: "\n") + "\n", context: redactionCtx)
                .data(using: .utf8)?
                .write(to: stageDir.appendingPathComponent("capture-summary.txt"))

            try fm.createDirectory(at: archiveURL.deletingLastPathComponent(), withIntermediateDirectories: true)
            let tarRes = env.runner.run("/usr/bin/tar", ["-czf", archiveURL.path, "-C", stageDir.path, "."], timeoutSeconds: 30)
            if tarRes.exitCode != 0 {
                throw NSError(domain: "GarnetDiag", code: Int(tarRes.exitCode), userInfo: [NSLocalizedDescriptionKey: "tar failed: \(tarRes.stderr)"])
            }
            let attrs = try fm.attributesOfItem(atPath: archiveURL.path)
            return (attrs[.size] as? NSNumber)?.intValue ?? 0
        }

        let summaryReserve = sanitizeText(summaryLines.joined(separator: "\n"), context: redactionCtx).utf8.count + 512
        var targetStagedBytes = max(0, maxArchiveBytes - summaryReserve)
        var archiveBytes = try buildArchive(targetStagedBytes: targetStagedBytes)
        for _ in 0..<2 where archiveBytes > maxArchiveBytes {
            let overshoot = archiveBytes - maxArchiveBytes
            let currentStaged = regularFileSizes(in: stageDir, excluding: ["capture-summary.txt"]).values.reduce(0, +)
            targetStagedBytes = max(0, currentStaged - overshoot - 4096)
            archiveBytes = try buildArchive(targetStagedBytes: targetStagedBytes)
        }
        if archiveBytes > maxArchiveBytes {
            try? fm.removeItem(at: archiveURL)
            throw NSError(
                domain: "GarnetDiag",
                code: 27,
                userInfo: [NSLocalizedDescriptionKey: "Diagnostics archive exceeds \(maxArchiveBytes)-byte limit (\(archiveBytes) bytes)."]
            )
        }
        return archiveURL
    }

    public static func processBasename(from comm: String) -> String {
        let trimmed = comm.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return "<unknown>" }
        if let last = trimmed.split(separator: "/").last, !last.isEmpty {
            return String(last)
        }
        return trimmed
    }

    public static func parseGPUUserClients(fromIoregOutputs outputs: [String]) -> [Int: GPUUserClientInfo] {
        var seenObjectKeys = Set<String>()
        var creatorByPid: [Int: String] = [:]
        var classesByPid: [Int: [String: Int]] = [:]

        for output in outputs {
            var currentClass = "IOUserClient"
            var currentObjectID: String?
            for rawLine in output.components(separatedBy: .newlines) {
                if rawLine.contains("+-o "), let classRange = rawLine.range(of: "<class ") {
                    let afterClass = rawLine[classRange.upperBound...]
                    let classEnd = afterClass.firstIndex(where: { $0 == "," || $0 == ">" }) ?? afterClass.endIndex
                    let parsedClass = String(afterClass[..<classEnd]).trimmingCharacters(in: .whitespaces)
                    currentClass = parsedClass.isEmpty ? "IOUserClient" : parsedClass
                    if let idRange = afterClass.range(of: ", id ") {
                        let afterID = afterClass[idRange.upperBound...]
                        let idEnd = afterID.firstIndex(where: { $0 == "," || $0 == ">" }) ?? afterID.endIndex
                        let parsedID = String(afterID[..<idEnd]).trimmingCharacters(in: .whitespaces)
                        currentObjectID = parsedID.isEmpty ? nil : parsedID
                    } else {
                        currentObjectID = nil
                    }
                    continue
                }

                guard rawLine.contains("\"IOUserClientCreator\""),
                      let rawCreator = stringValue(from: rawLine) else {
                    continue
                }
                let trimmed = rawCreator.trimmingCharacters(in: .whitespacesAndNewlines)
                guard trimmed.lowercased().hasPrefix("pid ") else { continue }
                let afterPid = trimmed.dropFirst(4).drop(while: { $0.isWhitespace })
                let digits = afterPid.prefix(while: { $0.isASCII && $0.isNumber })
                guard let pid = Int(digits), pid > 0 else { continue }

                var creatorName = ""
                if let comma = afterPid.firstIndex(of: ",") {
                    let rawName = String(afterPid[afterPid.index(after: comma)...]).trimmingCharacters(in: .whitespacesAndNewlines)
                    creatorName = rawName.contains("/") ? processBasename(from: rawName) : rawName
                }

                if let objID = currentObjectID {
                    let key = "\(objID)|\(pid)|\(currentClass)"
                    if !seenObjectKeys.insert(key).inserted {
                        continue
                    }
                }

                if creatorByPid[pid]?.isEmpty ?? true, !creatorName.isEmpty {
                    creatorByPid[pid] = creatorName
                } else if creatorByPid[pid] == nil {
                    creatorByPid[pid] = ""
                }
                classesByPid[pid, default: [:]][currentClass, default: 0] += 1
            }
        }

        var result: [Int: GPUUserClientInfo] = [:]
        for (pid, counts) in classesByPid {
            result[pid] = GPUUserClientInfo(
                pid: pid,
                creatorName: creatorByPid[pid] ?? "",
                clientClassCounts: counts
            )
        }
        return result
    }

    public static func parsePSOutput(_ stdout: String) -> [ProcessSnapshotEntry] {
        var entries: [ProcessSnapshotEntry] = []
        for rawLine in stdout.components(separatedBy: .newlines) {
            let trimmed = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !trimmed.isEmpty else { continue }
            guard let (fields, comm) = splitLeadingFields(trimmed, count: 5) else { continue }
            guard let pid = Int(fields[0]), pid > 0,
                  let ppid = Int(fields[1]), ppid >= 0 else {
                continue
            }
            let cpuStr = fields[2].replacingOccurrences(of: ",", with: ".")
            let memStr = fields[3].replacingOccurrences(of: ",", with: ".")
            guard let cpu = Double(cpuStr), cpu.isFinite,
                  let mem = Double(memStr), mem.isFinite else {
                continue
            }
            entries.append(ProcessSnapshotEntry(
                pid: pid,
                ppid: ppid,
                cpuPercent: cpu,
                memPercent: mem,
                etime: fields[4],
                rawComm: comm
            ))
        }
        return entries
    }

    public static func formatProcessesReport(
        psResult: CommandResult,
        gpuClients: [Int: GPUUserClientInfo],
        maxTopCpu: Int = 25,
        maxGuiProcesses: Int = 50
    ) -> String {
        let entries = parsePSOutput(psResult.stdout)
        var byPid: [Int: ProcessSnapshotEntry] = [:]
        for entry in entries where byPid[entry.pid] == nil {
            byPid[entry.pid] = entry
        }

        var lines: [String] = []
        lines.append("=== active GPU user clients from ioreg ===")
        if gpuClients.isEmpty {
            lines.append("(none detected)")
        } else {
            lines.append(
                "\(padLeft("PID", to: 7))  \(padLeft("CLIENTS", to: 7))  \(padLeft("%CPU", to: 6))  \(padLeft("%MEM", to: 5))  \(padLeft("ETIME", to: 11))  \(padRight("COMM", to: 26))  CLASSES"
            )
            let sortedClients = gpuClients.values.sorted { a, b in
                if a.totalClients != b.totalClients { return a.totalClients > b.totalClients }
                return a.pid < b.pid
            }
            for client in sortedClients {
                let psEntry = byPid[client.pid]
                let commLabel: String
                if let psEntry {
                    commLabel = psEntry.basename
                } else if !client.creatorName.isEmpty {
                    commLabel = "\(client.creatorName) (exited)"
                } else {
                    commLabel = "<exited>"
                }
                let cpuLabel = psEntry.map { formatOneDecimal($0.cpuPercent) } ?? "-"
                let memLabel = psEntry.map { formatOneDecimal($0.memPercent) } ?? "-"
                let etimeLabel = psEntry?.etime ?? "-"
                let classSummary = client.clientClassCounts.keys.sorted().map { cls in
                    "\(cls)(\(client.clientClassCounts[cls] ?? 0))"
                }.joined(separator: ", ")
                lines.append(
                    "\(padLeft(String(client.pid), to: 7))  \(padLeft(String(client.totalClients), to: 7))  \(padLeft(cpuLabel, to: 6))  \(padLeft(memLabel, to: 5))  \(padLeft(etimeLabel, to: 11))  \(padRight(commLabel, to: 26))  \(classSummary)"
                )
            }
        }

        func isCore(_ entry: ProcessSnapshotEntry) -> Bool {
            let baseLower = entry.basename.lowercased()
            let rawLower = entry.rawComm.lowercased()
            return baseLower.contains("windowserver")
                || baseLower.contains("native-translate")
                || baseLower.contains("garnet")
                || baseLower.contains("loginwindow")
                || rawLower.contains("native-translate")
                || rawLower.contains("garnet")
        }

        func isGui(_ entry: ProcessSnapshotEntry) -> Bool {
            entry.rawComm.contains(".app/Contents/MacOS/")
                || entry.rawComm.contains(".appex/Contents/MacOS/")
        }

        let topCpuPids = Set(
            entries
                .filter { $0.cpuPercent > 0.0 }
                .sorted { a, b in
                    if abs(a.cpuPercent - b.cpuPercent) > 0.001 { return a.cpuPercent > b.cpuPercent }
                    if abs(a.memPercent - b.memPercent) > 0.001 { return a.memPercent > b.memPercent }
                    return a.pid < b.pid
                }
                .prefix(max(0, maxTopCpu))
                .map(\.pid)
        )

        let selectedGuiPids = Set(
            entries
                .filter { isGui($0) }
                .sorted { a, b in
                    let aGpu = gpuClients[a.pid] != nil ? 0 : 1
                    let bGpu = gpuClients[b.pid] != nil ? 0 : 1
                    if aGpu != bGpu { return aGpu < bGpu }
                    if abs(a.cpuPercent - b.cpuPercent) > 0.001 { return a.cpuPercent > b.cpuPercent }
                    if abs(a.memPercent - b.memPercent) > 0.001 { return a.memPercent > b.memPercent }
                    return a.pid < b.pid
                }
                .prefix(max(0, maxGuiProcesses))
                .map(\.pid)
        )

        var seenPids = Set<Int>()
        let selectedEntries = entries.filter { entry in
            guard seenPids.insert(entry.pid).inserted else { return false }
            return isCore(entry)
                || gpuClients[entry.pid] != nil
                || topCpuPids.contains(entry.pid)
                || selectedGuiPids.contains(entry.pid)
        }.sorted { a, b in
            if abs(a.cpuPercent - b.cpuPercent) > 0.001 { return a.cpuPercent > b.cpuPercent }
            let aPri = (gpuClients[a.pid] != nil || isCore(a)) ? 0 : 1
            let bPri = (gpuClients[b.pid] != nil || isCore(b)) ? 0 : 1
            if aPri != bPri { return aPri < bPri }
            if abs(a.memPercent - b.memPercent) > 0.001 { return a.memPercent > b.memPercent }
            return a.pid < b.pid
        }

        lines.append("")
        lines.append("=== processes (core + GPU clients + top CPU + active GUI; exit=\(psResult.exitCode)) ===")
        if selectedEntries.isEmpty {
            lines.append("(no matching processes)")
        } else {
            lines.append(
                "\(padLeft("PID", to: 7))  \(padLeft("PPID", to: 7))  \(padLeft("%CPU", to: 6))  \(padLeft("%MEM", to: 5))  \(padLeft("ETIME", to: 11))  \(padRight("ROLES", to: 24))  COMM"
            )
            for entry in selectedEntries {
                var roles: [String] = []
                if isCore(entry) { roles.append("core") }
                if gpuClients[entry.pid] != nil { roles.append("gpu-client") }
                if topCpuPids.contains(entry.pid) { roles.append("top-cpu") }
                if isGui(entry) { roles.append("gui") }
                lines.append(
                    "\(padLeft(String(entry.pid), to: 7))  \(padLeft(String(entry.ppid), to: 7))  \(padLeft(formatOneDecimal(entry.cpuPercent), to: 6))  \(padLeft(formatOneDecimal(entry.memPercent), to: 5))  \(padLeft(entry.etime, to: 11))  \(padRight(roles.joined(separator: ","), to: 24))  \(entry.basename)"
                )
            }
        }

        var out = lines.joined(separator: "\n") + "\n"
        if !psResult.stderr.isEmpty {
            out += "--- stderr ---\n\(psResult.stderr)"
        }
        return out
    }

    private static func splitLeadingFields(_ line: String, count: Int) -> (fields: [String], remainder: String)? {
        var fields: [String] = []
        fields.reserveCapacity(count)
        var idx = line.startIndex
        let end = line.endIndex
        for _ in 0..<count {
            while idx < end && line[idx].isWhitespace {
                idx = line.index(after: idx)
            }
            guard idx < end else { return nil }
            let start = idx
            while idx < end && !line[idx].isWhitespace {
                idx = line.index(after: idx)
            }
            fields.append(String(line[start..<idx]))
        }
        while idx < end && line[idx].isWhitespace {
            idx = line.index(after: idx)
        }
        let remainder = String(line[idx..<end]).trimmingCharacters(in: .whitespacesAndNewlines)
        guard !remainder.isEmpty else { return nil }
        return (fields, remainder)
    }

    private static func formatOneDecimal(_ value: Double) -> String {
        String(format: "%.1f", locale: Locale(identifier: "en_US_POSIX"), value)
    }

    private static func padLeft(_ text: String, to width: Int) -> String {
        text.count >= width ? text : String(repeating: " ", count: width - text.count) + text
    }

    private static func padRight(_ text: String, to width: Int) -> String {
        text.count >= width ? text : text + String(repeating: " ", count: width - text.count)
    }

    private static func intValue(from line: String) -> Int? {
        guard let eq = line.range(of: "=") else { return nil }
        return Int(line[eq.upperBound...].trimmingCharacters(in: .whitespacesAndNewlines))
    }

    private static func boolValue(from line: String) -> Bool? {
        guard let eq = line.range(of: "=") else { return nil }
        switch line[eq.upperBound...].trimmingCharacters(in: .whitespacesAndNewlines).lowercased() {
        case "yes", "true", "1": return true
        case "no", "false", "0": return false
        default: return nil
        }
    }

    private static func stringValue(from line: String) -> String? {
        guard let eq = line.range(of: "=") else { return nil }
        var rhs = String(line[eq.upperBound...]).trimmingCharacters(in: .whitespacesAndNewlines)
        if rhs.hasPrefix("\"") && rhs.hasSuffix("\"") && rhs.count >= 2 {
            rhs = String(rhs.dropFirst().dropLast())
        }
        return rhs
    }
}

public struct GPUUserClientInfo: Equatable, Sendable {
    public let pid: Int
    public let creatorName: String
    public let clientClassCounts: [String: Int]

    public var totalClients: Int {
        clientClassCounts.values.reduce(0, +)
    }

    public init(pid: Int, creatorName: String, clientClassCounts: [String: Int]) {
        self.pid = pid
        self.creatorName = creatorName
        self.clientClassCounts = clientClassCounts
    }
}

public struct ProcessSnapshotEntry: Equatable, Sendable {
    public let pid: Int
    public let ppid: Int
    public let cpuPercent: Double
    public let memPercent: Double
    public let etime: String
    public let rawComm: String
    public let basename: String

    public init(
        pid: Int,
        ppid: Int,
        cpuPercent: Double,
        memPercent: Double,
        etime: String,
        rawComm: String,
        basename: String? = nil
    ) {
        self.pid = pid
        self.ppid = ppid
        self.cpuPercent = cpuPercent
        self.memPercent = memPercent
        self.etime = etime
        self.rawComm = rawComm
        self.basename = basename ?? DiagnosticsManager.processBasename(from: rawComm)
    }
}

public struct VerifyCheckItem: Codable, Equatable, Sendable {
    public let name: String
    public let passed: Bool
    public let detail: String
    public let remedy: String?

    public init(name: String, passed: Bool, detail: String, remedy: String? = nil) {
        self.name = name
        self.passed = passed
        self.detail = detail
        self.remedy = remedy
    }
}

public struct VerifyReport: Codable, Equatable, Sendable {
    public let mode: String
    public let passed: Bool
    public let bootState: String?
    public let bootReason: String?
    public let bootTimings: String?
    public let checks: [VerifyCheckItem]
    public let remedies: [String]
    public let videoSelfcheck: HardwareVideoSelfcheckReport?

    public init(
        mode: String,
        passed: Bool,
        bootState: String?,
        bootReason: String?,
        bootTimings: String?,
        checks: [VerifyCheckItem],
        remedies: [String],
        videoSelfcheck: HardwareVideoSelfcheckReport? = nil
    ) {
        self.mode = mode
        self.passed = passed
        self.bootState = bootState
        self.bootReason = bootReason
        self.bootTimings = bootTimings
        self.checks = checks
        self.remedies = remedies
        self.videoSelfcheck = videoSelfcheck
    }
}

public enum VerifyManager {
    public static func remedy(forBootState state: String?, reason: String?) -> String? {
        guard let state else {
            return "GarnetDriver is not publishing Garnet,BootState; confirm Garnet.kext is installed in the Auxiliary Kernel Collection and not disabled by garnet=0 or an armed boot watchdog."
        }
        let r = reason ?? "unknown"
        if state == "FAILED" {
            switch r {
            case "accel":
                return "GarnetAccel.kext did not match this macOS build's IOAcceleratorFamily2 layout; install a matching variant and rebuild the Auxiliary Kernel Collection."
            case "hold-timeout":
                return "Boot sequencer timed out waiting for GarnetAccelerator to finish linking and birth-arming; inspect kernel logs and run garnetctl export-diag."
            default:
                return "Boot sequencer failed (\(r)); inspect kernel logs and run garnetctl export-diag."
            }
        }
        if state == "SKIPPED" {
            return "Boot sequencer skipped acceleration (\(r)); remove any garnet-stage=0 / garnet-metal=0 / garnet-native=0 boot-arg or reset the boot watchdog (sudo garnetctl watchdog reset) and reboot."
        }
        return nil
    }

    public static func hasDirectPCIAccelerator(pciIoreg: String) -> Bool {
        var inPCI = false
        for rawLine in pciIoreg.components(separatedBy: .newlines) {
            if rawLine.hasPrefix("+-o ") {
                inPCI = rawLine.contains("<class IOPCIDevice,") || rawLine.contains("<class IOPCIDevice>")
                continue
            }
            guard inPCI else { continue }
            let isDirectChild = rawLine.hasPrefix("  +-o ") || rawLine.hasPrefix("  | +-o ")
            if isDirectChild && (rawLine.contains("<class GarnetAccelerator,") || rawLine.contains("<class GarnetAccelerator>")) {
                return true
            }
        }
        return false
    }

    public static func parseSelfcheckOutput(_ stdout: String) -> (allPassed: Bool, summary: String) {
        let required = ["compute", "quad", "sysdraw", "windowserver-lut"]
        var passedSet: Set<String> = []
        var failedList: [String] = []
        var totalLine: String?
        for rawLine in stdout.components(separatedBy: .newlines) {
            let parts = rawLine.split(whereSeparator: { $0.isWhitespace }).map(String.init)
            guard parts.count >= 2 else { continue }
            if parts[0] == "PASS" && required.contains(parts[1]) {
                passedSet.insert(parts[1])
            } else if parts[0] == "FAIL" && required.contains(parts[1]) {
                failedList.append(parts[1])
            } else if parts[0] == "TOTAL" {
                totalLine = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            }
        }
        let missing = required.filter { !passedSet.contains($0) && !failedList.contains($0) }
        let ok = failedList.isEmpty && missing.isEmpty && totalLine != nil
        if ok {
            return (true, "all 4 checks passed (\(totalLine ?? "TOTAL"))")
        }
        var details: [String] = []
        if !failedList.isEmpty { details.append("failed: \(failedList.joined(separator: ", "))") }
        if !missing.isEmpty { details.append("missing: \(missing.joined(separator: ", "))") }
        if totalLine == nil { details.append("missing TOTAL summary") }
        return (false, details.joined(separator: "; "))
    }

    public static func run(
        vmLoadOnly: Bool = false,
        videoOnly: Bool = false,
        env: HostEnvironment,
        appBundleURL: URL? = nil,
        environment: [String: String] = ProcessInfo.processInfo.environment
    ) -> VerifyReport {
        var checks: [VerifyCheckItem] = []
        var remedies: [String] = []
        func add(_ item: VerifyCheckItem) {
            checks.append(item)
            if let r = item.remedy, !remedies.contains(r) {
                remedies.append(r)
            }
        }

        if videoOnly && !vmLoadOnly {
            let videoReport = HardwareVideoSelfcheck.run(
                env: env,
                appBundleURL: appBundleURL,
                runLiveSmoke: true,
                requireFullStack: true,
                environment: environment
            )
            for item in videoReport.checks {
                add(VerifyCheckItem(
                    name: item.name,
                    passed: item.status != .fail,
                    detail: "[\(item.status.rawValue.uppercased())] \(item.detail)",
                    remedy: item.status == .fail ? item.remedy : nil
                ))
            }
            for r in videoReport.remedies where !remedies.contains(r) {
                remedies.append(r)
            }
            return VerifyReport(
                mode: "video",
                passed: videoReport.passed,
                bootState: nil,
                bootReason: nil,
                bootTimings: nil,
                checks: checks,
                remedies: remedies,
                videoSelfcheck: videoReport
            )
        }

        let bundleURL = env.url(forSystemPath: "\(GarnetPaths.gpuBundlesDir)/GarnetMetal.bundle")
        let bundleCheckURL = env.url(forSystemPath: "\(GarnetPaths.nativeSupportDir)/native-bundle-check")

        if vmLoadOnly {
            let isVM = env.readIsVM()
            add(VerifyCheckItem(
                name: "VM CPU Feature",
                passed: isVM,
                detail: isVM ? "VMM CPU feature present" : "VMM CPU feature absent (--vm-load-only requires a VM)",
                remedy: isVM ? nil : "Run garnetctl verify without --vm-load-only on physical hardware."
            ))

            let kmRes = env.runner.run("/usr/bin/kmutil", ["load", "-b", "org.garnet.accel", "--load-style", "start-only"])
            let kmDetail = kmRes.exitCode == 0
                ? "kmutil start-only load succeeded for org.garnet.accel"
                : "kmutil load exited \(kmRes.exitCode): \(kmRes.stderr.trimmingCharacters(in: .whitespacesAndNewlines))"
            add(VerifyCheckItem(
                name: "Accelerator Load-Only",
                passed: kmRes.exitCode == 0,
                detail: kmDetail,
                remedy: kmRes.exitCode == 0 ? nil : "Verify GarnetAccel.kext is built for this macOS build's IOAcceleratorFamily2 layout."
            ))

            let bcRes = env.runner.run(bundleCheckURL.path, [bundleURL.path])
            add(VerifyCheckItem(
                name: "Metal Bundle Check",
                passed: bcRes.exitCode == 0,
                detail: bcRes.exitCode == 0 ? "native-bundle-check passed on \(bundleURL.path)" : "native-bundle-check exited \(bcRes.exitCode): \(bcRes.stderr.trimmingCharacters(in: .whitespacesAndNewlines))",
                remedy: bcRes.exitCode == 0 ? nil : "Reinstall GarnetMetal.bundle and verify code signatures."
            ))

            return VerifyReport(
                mode: "vm-load-only",
                passed: checks.allSatisfy(\.passed),
                bootState: nil,
                bootReason: nil,
                bootTimings: nil,
                checks: checks,
                remedies: remedies
            )
        }

        // 1. native-bundle-check on installed GarnetMetal.bundle
        let bcRes = env.runner.run(bundleCheckURL.path, [bundleURL.path])
        add(VerifyCheckItem(
            name: "Metal Bundle Check",
            passed: bcRes.exitCode == 0,
            detail: bcRes.exitCode == 0 ? "native-bundle-check passed on \(bundleURL.path)" : "native-bundle-check exited \(bcRes.exitCode): \(bcRes.stderr.trimmingCharacters(in: .whitespacesAndNewlines))",
            remedy: bcRes.exitCode == 0 ? nil : "Reinstall GarnetMetal.bundle and check AMFIAnchor or amfi=0x80 configuration."
        ))

        // 2. IORegistry checks: GarnetDriver BootState, health flags, direct-PCI GarnetAccelerator, GarnetAGDC, DisplayActive
        let drvIoreg = env.runner.run("/usr/sbin/ioreg", ["-rc", "GarnetDriver", "-d", "2"]).stdout
        let bootState = parseStringProp("Garnet,BootState", in: drvIoreg)
        let bootReason = parseStringProp("Garnet,BootReason", in: drvIoreg)
        let bootTimings = parseStringProp("Garnet,BootTimings", in: drvIoreg)
        let bootArgsOut = env.runner.run("/usr/sbin/sysctl", ["-n", "kern.bootargs"]).stdout
        let bootArgTokens = Set(bootArgsOut.split(whereSeparator: { $0.isWhitespace }).map(String.init))
        let headlessAllowed = bootArgTokens.contains("garnet-metal-disp=0")
        let bootStateOk = (bootState == "ARMED") || (headlessAllowed && bootState == "READY_HEADLESS")
        let stateRemedy = bootStateOk ? nil : remedy(forBootState: bootState, reason: bootReason)
        let stateDetail = bootState.map { s in
            let rPart = bootReason.map { " reason=\($0)" } ?? ""
            let tPart = bootTimings.map { " timings=\($0)" } ?? ""
            return "Garnet,BootState=\(s)\(rPart)\(tPart)"
        } ?? "Garnet,BootState missing from GarnetDriver"
        add(VerifyCheckItem(
            name: "Boot Sequencer State",
            passed: bootStateOk,
            detail: stateDetail,
            remedy: stateRemedy
        ))

        let hasFault = drvIoreg.contains("STOP LATCHED")
            || drvIoreg.contains("Garnet,TeardownQuarantined")
            || drvIoreg.contains("\"Garnet,Hung\" = Yes")
            || drvIoreg.contains("\"Garnet,Hung\"=Yes")
        add(VerifyCheckItem(
            name: "Driver Health",
            passed: !drvIoreg.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty && !hasFault,
            detail: hasFault ? "Driver reported HUNG, STOP LATCHED, or TeardownQuarantined" : (drvIoreg.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty ? "GarnetDriver absent" : "No HUNG, STOP LATCHED, or quarantine flags"),
            remedy: hasFault ? "Cold reboot and export diagnostics with garnetctl export-diag." : nil
        ))

        let pciIoreg = env.runner.run("/usr/sbin/ioreg", ["-rc", "IOPCIDevice", "-d", "2"]).stdout
        let directPCI = hasDirectPCIAccelerator(pciIoreg: pciIoreg)
        add(VerifyCheckItem(
            name: "Accelerator PCI Parent",
            passed: directPCI,
            detail: directPCI ? "GarnetAccelerator attached directly to IOPCIDevice" : "GarnetAccelerator not found as direct child of IOPCIDevice",
            remedy: directPCI ? nil : (stateRemedy ?? "Verify GarnetAccel.kext (GARNET_METAL_ABI 7, IOPCIDevice provider) is loaded via OpenCore BootKC (EFI/OC/Kexts/) or the Auxiliary Kernel Collection.")
        ))

        let agdcIoreg = env.runner.run("/usr/sbin/ioreg", ["-rn", "GarnetAGDC", "-d", "1"]).stdout
        let agdcPresent = agdcIoreg.contains("GarnetAGDC")
        let agdcOk = agdcPresent || (headlessAllowed && bootState == "READY_HEADLESS")
        add(VerifyCheckItem(
            name: "GarnetAGDC Service",
            passed: agdcOk,
            detail: agdcPresent ? "GarnetAGDC published" : (headlessAllowed ? "GarnetAGDC omitted (garnet-metal-disp=0 headless mode)" : "GarnetAGDC not found in IORegistry"),
            remedy: agdcOk ? nil : "Inspect display adoption and AGDC logs via garnetctl export-diag."
        ))

        let accelIoreg = env.runner.run("/usr/sbin/ioreg", ["-rc", "GarnetAccelerator", "-d", "1"]).stdout
        let dispActiveVal = parseBoolProp("Garnet,DisplayActive", in: accelIoreg)
        let dispActiveOk: Bool
        if bootState == "ARMED" {
            dispActiveOk = (dispActiveVal == true)
        } else if headlessAllowed && bootState == "READY_HEADLESS" {
            dispActiveOk = (dispActiveVal != nil)
        } else {
            dispActiveOk = false
        }
        add(VerifyCheckItem(
            name: "Accelerator DisplayActive",
            passed: dispActiveOk,
            detail: dispActiveVal.map { "Garnet,DisplayActive=\($0 ? "Yes" : "No")" } ?? "Garnet,DisplayActive absent on GarnetAccelerator",
            remedy: dispActiveOk ? nil : "Ensure GarnetAccelerator birth-armed the display pipe before registration."
        ))

        // 3. mtlprobe-direct selfcheck
        let probeURL = env.url(forSystemPath: "\(GarnetPaths.nativeSupportDir)/mtlprobe-direct")
        let probeRes = env.runner.run(
            probeURL.path,
            arguments: ["selfcheck"],
            environment: ["GARNET_ALLOW": "1"]
        )
        let scParsed = parseSelfcheckOutput(probeRes.stdout)
        let probeOk = probeRes.exitCode == 0 && scParsed.allPassed
        add(VerifyCheckItem(
            name: "Metal Selfcheck",
            passed: probeOk,
            detail: probeOk ? scParsed.summary : "mtlprobe-direct selfcheck failed (exit=\(probeRes.exitCode)): \(scParsed.summary)",
            remedy: probeOk ? nil : "Run mtlprobe-direct selfcheck directly and inspect shader translation / RADV logs."
        ))

        // 4. Hardware Video Selfcheck (enforced fail-closed whenever GarnetVADriver.bundle is installed)
        var vaSt = stat()
        let vaPresentOnDisk = lstat(env.url(forSystemPath: GarnetPaths.vaDriverBundlePath).path, &vaSt) == 0
        let videoReport = HardwareVideoSelfcheck.run(
            env: env,
            appBundleURL: appBundleURL,
            runLiveSmoke: true,
            requireFullStack: vaPresentOnDisk,
            environment: environment,
            prefetchedBootArgs: bootArgsOut,
            prefetchedDriverIoreg: drvIoreg,
            prefetchedAccelIoreg: accelIoreg
        )
        add(VerifyCheckItem(
            name: "Hardware Video Selfcheck",
            passed: videoReport.passed,
            detail: videoReport.summary,
            remedy: videoReport.passed ? nil : videoReport.remedies.first
        ))
        if !videoReport.passed {
            for r in videoReport.remedies where !remedies.contains(r) {
                remedies.append(r)
            }
        }

        return VerifyReport(
            mode: "native",
            passed: checks.allSatisfy(\.passed),
            bootState: bootState,
            bootReason: bootReason,
            bootTimings: bootTimings,
            checks: checks,
            remedies: remedies,
            videoSelfcheck: videoReport
        )
    }

    private static func parseStringProp(_ key: String, in ioreg: String) -> String? {
        let needle = "\"\(key)\""
        for rawLine in ioreg.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            guard line.contains(needle), let eq = line.range(of: "=") else { continue }
            var rhs = String(line[eq.upperBound...]).trimmingCharacters(in: .whitespacesAndNewlines)
            if rhs.hasPrefix("\"") && rhs.hasSuffix("\"") && rhs.count >= 2 {
                rhs = String(rhs.dropFirst().dropLast())
            }
            return rhs
        }
        return nil
    }

    static func parseBoolProp(_ key: String, in ioreg: String) -> Bool? {
        let needle = "\"\(key)\""
        for rawLine in ioreg.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            guard line.contains(needle), let eq = line.range(of: "=") else { continue }
            var rhs = String(line[eq.upperBound...]).trimmingCharacters(in: .whitespacesAndNewlines)
            if rhs.hasPrefix("\"") && rhs.hasSuffix("\"") && rhs.count >= 2 {
                rhs = String(rhs.dropFirst().dropLast())
            }
            switch rhs.lowercased() {
            case "yes", "true", "1": return true
            case "no", "false", "0": return false
            default: return nil
            }
        }
        return nil
    }
}
