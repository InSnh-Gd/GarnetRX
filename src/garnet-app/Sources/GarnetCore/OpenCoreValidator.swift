import Foundation

public enum OpenCoreMode: String, Codable, CaseIterable, Sendable {
    case full = "full"
    case modeSmall = "small"

    public var displayName: String {
        switch self {
        case .full: return "Full-BAR (8/16/32 GiB)"
        case .modeSmall: return "256 MiB Small-BAR"
        }
    }
}

public enum OpenCoreAMFIMode: String, Codable, CaseIterable, Sendable {
    case anchor = "anchor"
    case legacy = "legacy"

    public var displayName: String {
        switch self {
        case .anchor: return "AMFIAnchor (AMFI Enabled)"
        case .legacy: return "Legacy (amfi=0x80)"
        }
    }
}

public enum OpenCoreInstallMode: String, Codable, CaseIterable, Sendable {
    case auxkc = "auxkc"
    case bootkc = "bootkc"

    public static let bootkcExperimental: OpenCoreInstallMode = .bootkc

    public init(from decoder: Decoder) throws {
        let container = try decoder.singleValueContainer()
        let raw = try container.decode(String.self)
        guard let parsed = Self.parseCLI(raw) else {
            throw DecodingError.dataCorruptedError(in: container, debugDescription: "Invalid OpenCoreInstallMode '\(raw)'")
        }
        self = parsed
    }

    public static func parseCLI(_ raw: String) -> OpenCoreInstallMode? {
        switch raw {
        case "auxkc": return .auxkc
        case "bootkc", "bootkc-experimental": return .bootkc
        default: return nil
        }
    }

    public var displayName: String {
        switch self {
        case .auxkc: return "AuxKC (SSV-Sealed, SIP 0x0003)"
        case .bootkc: return "Full SIP BootKC (0x00000000)"
        }
    }
}

public enum FindingSeverity: String, Codable, Equatable, Sendable {
    case pass = "PASS"
    case info = "INFO"
    case warn = "WARN"
    case error = "ERROR"
}

public struct OpenCoreFinding: Codable, Equatable, Sendable {
    public let severity: FindingSeverity
    public let keyPath: String
    public let message: String
}

public struct OpenCoreReport: Codable, Equatable, Sendable {
    public let configPath: String
    public let mode: OpenCoreMode
    public let amfiMode: OpenCoreAMFIMode
    public let installMode: OpenCoreInstallMode
    public let valid: Bool
    public let errorCount: Int
    public let warnCount: Int
    public let findings: [OpenCoreFinding]
    public let readOnlyVerified: Bool

    public init(
        configPath: String,
        mode: OpenCoreMode,
        amfiMode: OpenCoreAMFIMode,
        installMode: OpenCoreInstallMode = .auxkc,
        valid: Bool,
        errorCount: Int,
        warnCount: Int,
        findings: [OpenCoreFinding],
        readOnlyVerified: Bool
    ) {
        self.configPath = configPath
        self.mode = mode
        self.amfiMode = amfiMode
        self.installMode = installMode
        self.valid = valid
        self.errorCount = errorCount
        self.warnCount = warnCount
        self.findings = findings
        self.readOnlyVerified = readOnlyVerified
    }
}

public enum OpenCoreConfigureError: Error, CustomStringConvertible {
    case failed(String)

    public var description: String {
        switch self {
        case .failed(let message): return message
        }
    }
}

public struct OpenCoreConfigureResult: Codable, Equatable, Sendable {
    public let configPath: String
    public let backupPath: String
    public let baselineBackupPath: String?
    public let kextInstalledPath: String?
    public let recoverToolInstalledPath: String?
    public let anchorInjectorInstalledPath: String?
    public let amfiAnchorInstalledPath: String?
    public let bootKCGarnetInstalledPath: String?
    public let bootKCHdauInstalledPath: String?
    public let bootKCAccelInstalledPath: String?
    public let smcGarnetInstalledPath: String?
    public let mode: OpenCoreMode
    public let amfiMode: OpenCoreAMFIMode
    public let installMode: OpenCoreInstallMode
    public let report: OpenCoreReport

    public init(
        configPath: String,
        backupPath: String,
        baselineBackupPath: String?,
        kextInstalledPath: String?,
        recoverToolInstalledPath: String?,
        anchorInjectorInstalledPath: String?,
        amfiAnchorInstalledPath: String?,
        bootKCGarnetInstalledPath: String? = nil,
        bootKCHdauInstalledPath: String? = nil,
        bootKCAccelInstalledPath: String? = nil,
        smcGarnetInstalledPath: String? = nil,
        mode: OpenCoreMode,
        amfiMode: OpenCoreAMFIMode,
        installMode: OpenCoreInstallMode = .auxkc,
        report: OpenCoreReport
    ) {
        self.configPath = configPath
        self.backupPath = backupPath
        self.baselineBackupPath = baselineBackupPath
        self.kextInstalledPath = kextInstalledPath
        self.recoverToolInstalledPath = recoverToolInstalledPath
        self.anchorInjectorInstalledPath = anchorInjectorInstalledPath
        self.amfiAnchorInstalledPath = amfiAnchorInstalledPath
        self.bootKCGarnetInstalledPath = bootKCGarnetInstalledPath
        self.bootKCHdauInstalledPath = bootKCHdauInstalledPath
        self.bootKCAccelInstalledPath = bootKCAccelInstalledPath
        self.smcGarnetInstalledPath = smcGarnetInstalledPath
        self.mode = mode
        self.amfiMode = amfiMode
        self.installMode = installMode
        self.report = report
    }
}

public struct OpenCoreRestoreResult: Codable, Equatable, Sendable {
    public let configPath: String
    public let preRestoreBackupPath: String
    public let restoredFromBackupPath: String?
    public let stripOnly: Bool
    public let removedArtifacts: [String]
    /// Where the pre-Garnet baseline used by this restore was archived, if it was.
    public let archivedBaselinePath: String?
    /// Kernel.Add entries the restored config had enabled but that are not on the ESP,
    /// written with Enabled = false.
    public let disabledKexts: [String]
    /// Relaxed security settings a strip-only restore leaves in place, because they may be the user's own.
    public let remainingSecuritySettings: [String]
}

public struct MultiDisplayToggleResult: Codable, Equatable, Sendable {
    public let configPath: String
    public let backupPath: String
    public let enabled: Bool
    public let removedLegacyTokens: [String]
    public let bootArgs: String
    public let report: OpenCoreReport
}

public struct PowerOptionsUpdateResult: Codable, Equatable, Sendable {
    public let configPath: String
    public let backupPath: String
    public let powerOptions: OpenCoreValidator.PowerFeatureOptions
    public let bootArgs: String
}

public struct DisplayOptionsUpdateResult: Codable, Equatable, Sendable {
    public let configPath: String
    public let backupPath: String
    public let displayOptions: OpenCoreValidator.DisplayFeatureOptions
    public let bootArgs: String
}

public struct OpenCoreSIPUpdateResult: Codable, Equatable, Sendable {
    public let configPath: String
    public let backupPath: String
    public let csrActiveConfigHex: String
    public let csrValue: UInt32
    public let filesystemProtectionsUnlocked: Bool
    public let message: String

    public init(
        configPath: String,
        backupPath: String,
        csrActiveConfigHex: String,
        csrValue: UInt32,
        filesystemProtectionsUnlocked: Bool,
        message: String
    ) {
        self.configPath = configPath
        self.backupPath = backupPath
        self.csrActiveConfigHex = csrActiveConfigHex
        self.csrValue = csrValue
        self.filesystemProtectionsUnlocked = filesystemProtectionsUnlocked
        self.message = message
    }
}

public enum OpenCoreValidator {
    public static let nvramBootGUID = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
    public static let garnetVendorGUID = "6E727447-6172-4E65-9452-65636F766572"
    public static let baselineBackupFilename = "config.plist.garnet-pre-garnet"
    public static let maxArchivedBaselines = 3
    /// Root-level comment key (ignored by OpenCore) written by `configure`, so a configured
    /// install is recognised even when it has no Garnet kext or tool entry.
    static let configuredMarkerKey = "#Garnet"
    public static let recoverToolFilename = "GarnetRecover.efi"
    public static let recoverToolDisplayName = "Garnet: Safe Boot & Recovery"
    public static let fullSIPCSRValue: UInt32 = 0x0000
    public static let bootKCFsUnlockCSRValue: UInt32 = 0x0002
    public static let requiredCSRMask: UInt32 = 0x0003
    public static let unauthenticatedRootCSRBit: UInt32 = 0x0800
    public static let minimumLiluVersionForAMFIAnchor = "1.7.2"
    public static let minimumVirtualSMCVersionForSMCGarnet = "1.3.8"

    public struct LiluVersionInfo: Equatable, Sendable {
        public let rawVersion: String
        public let major: Int
        public let minor: Int
        public let patch: Int
        public let isPrerelease: Bool

        public init(rawVersion: String, major: Int, minor: Int, patch: Int, isPrerelease: Bool = false) {
            self.rawVersion = rawVersion
            self.major = major
            self.minor = minor
            self.patch = patch
            self.isPrerelease = isPrerelease
        }

        public func isAtLeast(_ minMajor: Int, _ minMinor: Int, _ minPatch: Int) -> Bool {
            if major != minMajor { return major > minMajor }
            if minor != minMinor { return minor > minMinor }
            if patch != minPatch { return patch > minPatch }
            return !isPrerelease
        }

        public var meetsMinimumForAMFIAnchor: Bool {
            isAtLeast(1, 7, 2)
        }

        public var meetsMinimumForSMCGarnetVirtualSMC: Bool {
            isAtLeast(1, 3, 8)
        }
    }

    public static func parseSemanticVersion(_ raw: String) -> LiluVersionInfo? {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return nil }
        let noMeta = trimmed.split(separator: "+", maxSplits: 1, omittingEmptySubsequences: false).first.map(String.init) ?? trimmed
        let hyphenParts = noMeta.split(separator: "-", maxSplits: 1, omittingEmptySubsequences: false)
        let core = String(hyphenParts[0])
        let isPrerelease = hyphenParts.count > 1 && !hyphenParts[1].isEmpty
        let parts = core.split(separator: ".", omittingEmptySubsequences: false)
        guard parts.count >= 2 && parts.count <= 3 else { return nil }
        var nums: [Int] = []
        for part in parts {
            guard !part.isEmpty, part.allSatisfy({ $0.isASCII && $0.isNumber }), let n = Int(part) else {
                return nil
            }
            nums.append(n)
        }
        return LiluVersionInfo(
            rawVersion: trimmed,
            major: nums[0],
            minor: nums[1],
            patch: nums.count == 3 ? nums[2] : 0,
            isPrerelease: isPrerelease
        )
    }

    /// Read CFBundleShortVersionString from EFI/OC/Kexts/<bundleName>/Contents/Info.plist (rejecting symlinks).
    public static func readKextVersion(named bundleName: String, inKextsDir kextsDir: URL) -> LiluVersionInfo? {
        let kextURL = kextsDir.appendingPathComponent(bundleName)
        let contentsURL = kextURL.appendingPathComponent("Contents")
        let plistURL = contentsURL.appendingPathComponent("Info.plist")
        guard isRegularDir(at: kextURL), isRegularDir(at: contentsURL) else { return nil }
        var st = stat()
        guard lstat(plistURL.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFREG else { return nil }
        guard let data = try? Data(contentsOf: plistURL, options: .mappedIfSafe),
              let dict = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any],
              let rawVer = (dict["CFBundleShortVersionString"] as? String) ?? (dict["CFBundleVersion"] as? String) else {
            return nil
        }
        return parseSemanticVersion(rawVer)
    }

    /// Read CFBundleShortVersionString from EFI/OC/Kexts/Lilu.kext/Contents/Info.plist (rejecting symlinks).
    public static func readLiluVersion(inKextsDir kextsDir: URL) -> LiluVersionInfo? {
        readKextVersion(named: "Lilu.kext", inKextsDir: kextsDir)
    }

    /// Detect Apple macOS beta/seed builds (e.g. "25A5279m", "25G5012a") vs release builds (e.g. "25G332").
    public static func isMacOSBetaBuild(_ buildVersion: String?) -> Bool {
        guard let raw = buildVersion?.trimmingCharacters(in: .whitespacesAndNewlines), !raw.isEmpty else {
            return false
        }
        if raw.lowercased().contains("beta") {
            return true
        }
        var chars = Array(raw)
        guard let last = chars.popLast(), last.isASCII && last.isLowercase else {
            return false
        }
        var idx = 0
        let n = chars.count
        let digitStart = idx
        while idx < n && chars[idx].isASCII && chars[idx].isNumber { idx += 1 }
        guard idx > digitStart, idx < n, chars[idx].isASCII && chars[idx].isUppercase else {
            return false
        }
        idx += 1
        let trainDigitStart = idx
        while idx < n && chars[idx].isASCII && chars[idx].isNumber { idx += 1 }
        return idx > trainDigitStart && idx == n
    }

    private static func currentHostBuildVersion() -> String? {
        let s = ProcessInfo.processInfo.operatingSystemVersionString
        guard let startRange = s.range(of: "(Build "),
              let endIdx = s[startRange.upperBound...].firstIndex(of: ")") else {
            return nil
        }
        let build = String(s[startRange.upperBound..<endIdx]).trimmingCharacters(in: .whitespacesAndNewlines)
        return build.isEmpty ? nil : build
    }

    private static func readBootArgsTokens(fromConfigURL configURL: URL) -> Set<String> {
        guard let data = try? Data(contentsOf: configURL, options: .mappedIfSafe),
              let root = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any] else {
            return []
        }
        let nvramAdd = (((root["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[nvramBootGUID] as? [String: Any]) ?? [:]
        let bootArgs = (nvramAdd["boot-args"] as? String) ?? ""
        return Set(bootArgs.split(whereSeparator: { $0.isWhitespace }).map(String.init))
    }

    public struct AMFIModeRecommendation: Equatable, Sendable {
        public let mode: OpenCoreAMFIMode
        public let reason: String

        public init(mode: OpenCoreAMFIMode, reason: String) {
            self.mode = mode
            self.reason = reason
        }
    }

    /// Recommend AMFIAnchor mode when the payload is CA-signed (carries GarnetAnchorInjector.kext),
    /// user-supplied Lilu.kext (>= 1.7.2) is present in EFI/OC/Kexts/, and AMFIAnchor.kext is present
    /// either in EFI/OC/Kexts/ or bundled inside the payload.
    /// Strictly inspects only the user-selected configURL without auto-mounting any ESP.
    public static func recommendedAMFIMode(
        configURL: URL?,
        payloadURL: URL?,
        trustAnchorEnabled: Bool,
        hostBuildVersion: String? = nil
    ) -> AMFIModeRecommendation {
        let injectorInPayload = payloadURL?.appendingPathComponent("optional/GarnetAnchorInjector.kext")
        let amfiInPayload = payloadURL?.appendingPathComponent("optional/AMFIAnchor.kext")
        let hasInjectorInPayload = injectorInPayload.map { isRegularDir(at: $0) } ?? false
        let hasAmfiInPayload = amfiInPayload.map { isRegularDir(at: $0) } ?? false

        guard trustAnchorEnabled || hasInjectorInPayload else {
            return AMFIModeRecommendation(
                mode: .legacy,
                reason: "Embedded payload is ad-hoc signed; Legacy (amfi=0x80) is required unless rebuilt with a Garnet signing CA."
            )
        }

        if payloadURL != nil && !hasInjectorInPayload {
            return AMFIModeRecommendation(
                mode: .legacy,
                reason: "Payload is missing optional/GarnetAnchorInjector.kext; falling back to Legacy (amfi=0x80) to prevent reusing a stale CA trust anchor."
            )
        }

        var hasLilu = false
        var liluVersion: LiluVersionInfo?
        var hasAmfiInEFI = false
        var hasInjectorInEFI = false
        var bootArgsTokens: Set<String> = []

        if let targetURL = configURL, let resolvedConfig = try? resolveConfigURL(from: targetURL) {
            let kextsDir = resolvedConfig.deletingLastPathComponent().appendingPathComponent("Kexts")
            hasLilu = isRegularDir(at: kextsDir.appendingPathComponent("Lilu.kext"))
            if hasLilu {
                liluVersion = readLiluVersion(inKextsDir: kextsDir)
            }
            hasAmfiInEFI = isRegularDir(at: kextsDir.appendingPathComponent("AMFIAnchor.kext"))
            hasInjectorInEFI = isRegularDir(at: kextsDir.appendingPathComponent("GarnetAnchorInjector.kext"))
            bootArgsTokens = readBootArgsTokens(fromConfigURL: resolvedConfig)
        }

        if hasLilu {
            guard let ver = liluVersion else {
                return AMFIModeRecommendation(
                    mode: .legacy,
                    reason: "Lilu.kext in EFI/OC/Kexts/ is missing a valid CFBundleShortVersionString in Contents/Info.plist (requires Lilu \(minimumLiluVersionForAMFIAnchor)+ for AMFIAnchor); falling back to Legacy (amfi=0x80)."
                )
            }
            guard ver.meetsMinimumForAMFIAnchor else {
                return AMFIModeRecommendation(
                    mode: .legacy,
                    reason: "Lilu.kext \(ver.rawVersion) in EFI/OC/Kexts/ is older than required \(minimumLiluVersionForAMFIAnchor) for AMFIAnchor; falling back to Legacy (amfi=0x80). Update Lilu.kext to \(minimumLiluVersionForAMFIAnchor)+ to enable AMFIAnchor."
                )
            }
        }

        let hasValidInjector = (payloadURL != nil) ? hasInjectorInPayload : hasInjectorInEFI
        if hasLilu, let ver = liluVersion, ver.meetsMinimumForAMFIAnchor, (hasAmfiInPayload || hasAmfiInEFI), hasValidInjector {
            let effectiveBuild = hostBuildVersion ?? currentHostBuildVersion()
            let betaAdvisory: String
            if isMacOSBetaBuild(effectiveBuild), !bootArgsTokens.contains("-lilubetaall") {
                let buildLabel = effectiveBuild ?? "beta"
                betaAdvisory = " Advisory: macOS beta build (\(buildLabel)) detected without -lilubetaall in boot-args; add -lilubetaall so Lilu and AMFIAnchor load on macOS beta seeds."
            } else {
                betaAdvisory = ""
            }
            return AMFIModeRecommendation(
                mode: .anchor,
                reason: "CA-signed payload and Lilu.kext \(ver.rawVersion) detected: AMFIAnchor (AMFI Enabled) is selected by default without amfi=0x80.\(betaAdvisory)"
            )
        }

        if configURL == nil {
            return AMFIModeRecommendation(
                mode: .legacy,
                reason: "Mount or select your EFI/OC/config.plist containing Lilu.kext (\(minimumLiluVersionForAMFIAnchor)+) to auto-select AMFIAnchor (AMFI Enabled); otherwise Legacy (amfi=0x80) fallback is used."
            )
        }

        return AMFIModeRecommendation(
            mode: .legacy,
            reason: "Lilu.kext (\(minimumLiluVersionForAMFIAnchor)+) or AMFIAnchor.kext not found in the selected EFI/OC/Kexts/; using Legacy (amfi=0x80) fallback. Place Lilu.kext \(minimumLiluVersionForAMFIAnchor)+ in EFI/OC/Kexts/ to enable AMFIAnchor."
        )
    }

    private static func decodeCSRConfig(_ data: Data?) -> UInt32? {
        guard let data, data.count == 4 else { return nil }
        let bytes = Array(data)
        return UInt32(bytes[0])
            | (UInt32(bytes[1]) << 8)
            | (UInt32(bytes[2]) << 16)
            | (UInt32(bytes[3]) << 24)
    }

    private static func encodeCSRConfig(_ value: UInt32) -> Data {
        Data([
            UInt8(value & 0xFF),
            UInt8((value >> 8) & 0xFF),
            UInt8((value >> 16) & 0xFF),
            UInt8((value >> 24) & 0xFF)
        ])
    }

    // MARK: - Power Feature Options

    /// Power feature toggles. idleGpuSleep (garnet-gfxoff), displayPowerFirmware (garnet-dmcub-fw),
    /// and acpiS3Sleep (garnet-s3) default ON (=0 disables); highRefreshMemorySaving (garnet-subvp)
    /// and runtimePM (garnet-runpm) remain opt-in (default OFF).
    public struct PowerFeatureOptions: Codable, Equatable, Sendable {
        public var idleGpuSleep: Bool
        public var displayPowerFirmware: Bool
        public var highRefreshMemorySaving: Bool
        public var acpiS3Sleep: Bool
        public var runtimePM: Bool

        public init(
            idleGpuSleep: Bool = true,
            displayPowerFirmware: Bool = true,
            highRefreshMemorySaving: Bool = false,
            acpiS3Sleep: Bool = true,
            runtimePM: Bool = false
        ) {
            self.idleGpuSleep = idleGpuSleep
            self.displayPowerFirmware = displayPowerFirmware
            self.highRefreshMemorySaving = highRefreshMemorySaving
            self.acpiS3Sleep = acpiS3Sleep
            self.runtimePM = runtimePM
        }

        /// Read current state from an existing boot-args string.
        public static func from(bootArgs: String) -> PowerFeatureOptions {
            let ordered = bootArgs.split(whereSeparator: { $0.isWhitespace }).map(String.init)
            let tokens = Set(ordered)
            let lastGfxOff = ordered.last(where: { $0.hasPrefix("garnet-gfxoff=") })
            let gfxOffOn = (lastGfxOff != "garnet-gfxoff=0")
            let lastDmub = ordered.last(where: { $0.hasPrefix("garnet-dmcub-fw=") })
            let dmubOn = (lastDmub != "garnet-dmcub-fw=0")
            let lastS3 = ordered.last(where: { $0.hasPrefix("garnet-s3=") })
            let s3On = (lastS3 != "garnet-s3=0")
            return PowerFeatureOptions(
                idleGpuSleep: gfxOffOn,
                displayPowerFirmware: dmubOn,
                highRefreshMemorySaving: tokens.contains("garnet-subvp=1") && !tokens.contains("garnet-mall=0"),
                acpiS3Sleep: s3On,
                runtimePM: tokens.contains("garnet-runpm=1")
            )
        }

        /// Return a copy with dependency constraints enforced:
        /// highRefreshMemorySaving requires displayPowerFirmware;
        /// disabling displayPowerFirmware also disables highRefreshMemorySaving.
        public func resolved() -> PowerFeatureOptions {
            var opts = self
            if opts.highRefreshMemorySaving {
                opts.displayPowerFirmware = true
            }
            if !opts.displayPowerFirmware {
                opts.highRefreshMemorySaving = false
            }
            return opts
        }

        /// Boot-arg tokens this option set adds (after resolution).
        /// Default-ON idleGpuSleep, displayPowerFirmware, and acpiS3Sleep write =0 only
        /// when disabled and strip redundant =1 when enabled.
        public var bootArgTokens: [String] {
            let r = resolved()
            var tokens: [String] = []
            if !r.idleGpuSleep { tokens.append("garnet-gfxoff=0") }
            if !r.displayPowerFirmware { tokens.append("garnet-dmcub-fw=0") }
            if r.highRefreshMemorySaving {
                tokens.append("garnet-subvp=1")
                tokens.append("garnet-subvp-stage=4")
            }
            if !r.acpiS3Sleep { tokens.append("garnet-s3=0") }
            if r.runtimePM { tokens.append("garnet-runpm=1") }
            return tokens
        }
    }

    /// Read power feature state from an existing config.plist (or EFI/OC directory) at the given URL.
    public static func readPowerOptions(configURL: URL) throws -> PowerFeatureOptions {
        let resolvedURL = try resolveConfigURL(from: configURL)
        let rawData = try Data(contentsOf: resolvedURL, options: .mappedIfSafe)
        let plistAny = try PropertyListSerialization.propertyList(from: rawData, options: [], format: nil)
        guard let root = plistAny as? [String: Any] else {
            return PowerFeatureOptions()
        }
        let nvramAdd = (((root["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[nvramBootGUID] as? [String: Any]) ?? [:]
        let bootArgs = (nvramAdd["boot-args"] as? String) ?? ""
        return PowerFeatureOptions.from(bootArgs: bootArgs)
    }

    /// Boot-arg prefixes managed by power feature toggles.
    static let powerManagedPrefixes = [
        "garnet-gfxoff=", "garnet-dmcub-fw=", "garnet-subvp=", "garnet-subvp-stage=",
        "garnet-s3=", "garnet-runpm=",
    ]

    public static func applyPowerBootArgs(
        to existing: String,
        powerOptions: PowerFeatureOptions
    ) -> String {
        var kept = existing
            .split(whereSeparator: { $0.isWhitespace })
            .map(String.init)
            .filter { tok in !powerManagedPrefixes.contains(where: { tok.hasPrefix($0) }) }
        kept.append(contentsOf: powerOptions.resolved().bootArgTokens)
        return kept.joined(separator: " ")
    }

    /// Update only power-saving boot-args in config.plist (with backup and post-write verification)
    /// without altering Kernel.Add, Quirks, csr-active-config, or AMFI mode.
    public static func setPowerOptions(
        targetURL: URL,
        powerOptions: PowerFeatureOptions
    ) throws -> PowerOptionsUpdateResult {
        let configURL = try resolveConfigURL(from: targetURL)
        try rejectIfVaulted(ocDir: configURL.deletingLastPathComponent())
        let rawData = try Data(contentsOf: configURL)
        let plistAny = try PropertyListSerialization.propertyList(from: rawData, options: [], format: nil)
        guard var root = plistAny as? [String: Any] else {
            throw OpenCoreConfigureError.failed("Root object of \(configURL.path) must be a dictionary")
        }

        let backupURL = try writeTimestampedBackup(rawData: rawData, nextTo: configURL, label: "garnet-backup")
        let resolved = powerOptions.resolved()

        var nvram = (root["NVRAM"] as? [String: Any]) ?? [:]
        var nvramAdd = (nvram["Add"] as? [String: Any]) ?? [:]
        var bootDict = (nvramAdd[nvramBootGUID] as? [String: Any]) ?? [:]
        let existingArgs = (bootDict["boot-args"] as? String) ?? ""
        let updatedArgs = applyPowerBootArgs(to: existingArgs, powerOptions: resolved)
        bootDict["boot-args"] = updatedArgs
        nvramAdd[nvramBootGUID] = bootDict
        nvram["Add"] = nvramAdd

        var nvramDelete = (nvram["Delete"] as? [String: Any]) ?? [:]
        var deleteKeys = (nvramDelete[nvramBootGUID] as? [String]) ?? []
        if !deleteKeys.contains("boot-args") {
            deleteKeys.append("boot-args")
        }
        nvramDelete[nvramBootGUID] = deleteKeys
        nvram["Delete"] = nvramDelete
        root["NVRAM"] = nvram

        let newData = try PropertyListSerialization.data(fromPropertyList: root, format: .xml, options: 0)
        try newData.write(to: configURL, options: .atomic)

        let verified = try readPowerOptions(configURL: configURL)
        guard verified == resolved else {
            try? rawData.write(to: configURL, options: .atomic)
            throw OpenCoreConfigureError.failed("Post-write verification failed for power options (restored original config.plist)")
        }

        return PowerOptionsUpdateResult(
            configPath: configURL.path,
            backupPath: backupURL.path,
            powerOptions: resolved,
            bootArgs: updatedArgs
        )
    }

    // MARK: - Display, High-Refresh & HDR Options

    /// Display, high-refresh, HiDPI, and HDR10 options.
    /// hdrEnabled, highRefreshSynth, hidpiScaler, dpUhbr, and hdmiFrlOptIn all default ON
    /// (10 bpc, VRR standby, HDMI 2.1 FRL > 600 MHz enabled).
    public struct DisplayFeatureOptions: Codable, Equatable, Sendable {
        public var hdrEnabled: Bool
        public var linkBpcCap: Int
        public var highRefreshSynth: Bool
        public var hidpiScaler: Bool
        public var dpUhbr: Bool
        public var dpDsc: Bool
        public var vrrMode: Int
        public var hdmiFrlOptIn: Bool
        public var hdrRefWhiteNits: Int
        public var hdrSliderMode: Int

        public var hdrBrightnessSlider: Bool {
            get { hdrSliderMode != 0 }
            set { hdrSliderMode = newValue ? 1 : 0 }
        }

        public init(
            hdrEnabled: Bool = true,
            linkBpcCap: Int = 10,
            highRefreshSynth: Bool = true,
            hidpiScaler: Bool = true,
            dpUhbr: Bool = true,
            dpDsc: Bool = true,
            vrrMode: Int = 1,
            hdmiFrlOptIn: Bool = true,
            hdrRefWhiteNits: Int = 0,
            hdrSliderMode: Int = 1
        ) {
            self.hdrEnabled = hdrEnabled
            self.linkBpcCap = linkBpcCap
            self.highRefreshSynth = highRefreshSynth
            self.hidpiScaler = hidpiScaler
            self.dpUhbr = dpUhbr
            self.dpDsc = dpDsc
            self.vrrMode = vrrMode
            self.hdmiFrlOptIn = hdmiFrlOptIn
            self.hdrRefWhiteNits = hdrRefWhiteNits
            self.hdrSliderMode = hdrSliderMode
        }

        private static func lastValue(in tokens: [String], prefix: String) -> String? {
            guard let tok = tokens.last(where: { $0.hasPrefix(prefix) }) else { return nil }
            return String(tok.dropFirst(prefix.count))
        }

        public static func from(bootArgs: String) -> DisplayFeatureOptions {
            let ordered = bootArgs.split(whereSeparator: { $0.isWhitespace }).map(String.init)
            let hdrAdvOff = lastValue(in: ordered, prefix: "garnet-hdradv=") == "0"
            let hdr10Off = lastValue(in: ordered, prefix: "garnet-hdr10=") == "0"
            let fb30Off = lastValue(in: ordered, prefix: "garnet-fb30=") == "0"

            let parsedBpc = Int(lastValue(in: ordered, prefix: "garnet-linkbpc=") ?? "") ?? 10
            let normBpc = (parsedBpc >= 12) ? 12 : ((parsedBpc >= 10) ? 10 : 8)

            let synthOn = lastValue(in: ordered, prefix: "garnet-synth-modes=") != "0"
            let scalerOn = lastValue(in: ordered, prefix: "garnet-scaler=") != "0"
            let uhbrOn = lastValue(in: ordered, prefix: "garnet-uhbr=") != "0"
            let dscOn = lastValue(in: ordered, prefix: "garnet-dp-dsc=") != "0"

            let vrrRaw = lastValue(in: ordered, prefix: "garnet-vrr=")
            let vrrMode: Int
            if vrrRaw == "0" {
                vrrMode = 0
            } else if vrrRaw == "2" {
                vrrMode = 2
            } else {
                vrrMode = 1
            }

            let frlOn = lastValue(in: ordered, prefix: "garnet-hdmi-frl=") != "0"
            let refWhite = GarnetHdrRefWhiteControl.parseBootArgNits(
                lastValue(in: ordered, prefix: "garnet-hdr-refwhite=")
            )
            let hdrSliderRaw = lastValue(in: ordered, prefix: "garnet-hdr-slider=")
            let hdrSliderMode: Int
            if hdrSliderRaw == "0" {
                hdrSliderMode = 0
            } else if hdrSliderRaw == "2" {
                hdrSliderMode = 2
            } else {
                hdrSliderMode = 1
            }

            return DisplayFeatureOptions(
                hdrEnabled: !hdrAdvOff && !hdr10Off && !fb30Off && normBpc >= 10,
                linkBpcCap: normBpc,
                highRefreshSynth: synthOn,
                hidpiScaler: scalerOn,
                dpUhbr: uhbrOn,
                dpDsc: dscOn,
                vrrMode: vrrMode,
                hdmiFrlOptIn: frlOn,
                hdrRefWhiteNits: refWhite,
                hdrSliderMode: hdrSliderMode
            )
        }

        public func resolved() -> DisplayFeatureOptions {
            var opts = self
            opts.linkBpcCap = (opts.linkBpcCap >= 12) ? 12 : ((opts.linkBpcCap >= 10) ? 10 : 8)
            if opts.linkBpcCap < 10 {
                opts.hdrEnabled = false
            }
            if opts.vrrMode < 0 || opts.vrrMode > 2 {
                opts.vrrMode = 1
            }
            opts.hdrRefWhiteNits = GarnetHdrRefWhiteControl.normalizeBootArgNits(opts.hdrRefWhiteNits)
            if opts.hdrSliderMode < 0 || opts.hdrSliderMode > 2 {
                opts.hdrSliderMode = 1
            }
            return opts
        }

        /// Boot-arg tokens for non-default display overrides only (clean default-ON omission).
        public var bootArgTokens: [String] {
            let r = resolved()
            var tokens: [String] = []
            if !r.hdrEnabled && r.linkBpcCap >= 10 {
                tokens.append("garnet-hdradv=0")
            }
            if r.linkBpcCap != 10 {
                tokens.append("garnet-linkbpc=\(r.linkBpcCap)")
            }
            if !r.highRefreshSynth {
                tokens.append("garnet-synth-modes=0")
            }
            if !r.hidpiScaler {
                tokens.append("garnet-scaler=0")
            }
            if !r.dpUhbr {
                tokens.append("garnet-uhbr=0")
            }
            if !r.dpDsc {
                tokens.append("garnet-dp-dsc=0")
            }
            if r.vrrMode != 1 {
                tokens.append("garnet-vrr=\(r.vrrMode)")
            }
            if !r.hdmiFrlOptIn {
                tokens.append("garnet-hdmi-frl=0")
            }
            if r.hdrRefWhiteNits != 0 {
                tokens.append("garnet-hdr-refwhite=\(r.hdrRefWhiteNits)")
            }
            if r.hdrSliderMode != 1 {
                tokens.append("garnet-hdr-slider=\(r.hdrSliderMode)")
            }
            return tokens
        }
    }

    static let displayManagedPrefixes = [
        "garnet-hdradv=", "garnet-hdr10=", "garnet-fb30=", "garnet-linkbpc=",
        "garnet-synth-modes=", "garnet-scaler=", "garnet-uhbr=", "garnet-dp-dsc=",
        "garnet-vrr=", "garnet-hdmi-frl=", "garnet-hdr-refwhite=", "garnet-hdr-slider=",
    ]

    public static func readDisplayOptions(configURL: URL) throws -> DisplayFeatureOptions {
        let resolvedURL = try resolveConfigURL(from: configURL)
        let rawData = try Data(contentsOf: resolvedURL, options: .mappedIfSafe)
        let plistAny = try PropertyListSerialization.propertyList(from: rawData, options: [], format: nil)
        guard let root = plistAny as? [String: Any] else {
            return DisplayFeatureOptions()
        }
        let nvramAdd = (((root["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[nvramBootGUID] as? [String: Any]) ?? [:]
        let bootArgs = (nvramAdd["boot-args"] as? String) ?? ""
        return DisplayFeatureOptions.from(bootArgs: bootArgs)
    }

    public static func applyDisplayBootArgs(
        to existing: String,
        displayOptions: DisplayFeatureOptions
    ) -> String {
        var kept = existing
            .split(whereSeparator: { $0.isWhitespace })
            .map(String.init)
            .filter { tok in !displayManagedPrefixes.contains(where: { tok.hasPrefix($0) }) }
        kept.append(contentsOf: displayOptions.resolved().bootArgTokens)
        return kept.joined(separator: " ")
    }

    /// Update only display / high-refresh / HDR boot-args in config.plist
    /// (with timestamped backup and post-write verification) without touching
    /// Kernel.Add, Quirks, power options, csr-active-config, or AMFI mode.
    public static func setDisplayOptions(
        targetURL: URL,
        displayOptions: DisplayFeatureOptions
    ) throws -> DisplayOptionsUpdateResult {
        let configURL = try resolveConfigURL(from: targetURL)
        try rejectIfVaulted(ocDir: configURL.deletingLastPathComponent())
        let rawData = try Data(contentsOf: configURL)
        let plistAny = try PropertyListSerialization.propertyList(from: rawData, options: [], format: nil)
        guard var root = plistAny as? [String: Any] else {
            throw OpenCoreConfigureError.failed("Root object of \(configURL.path) must be a dictionary")
        }

        let backupURL = try writeTimestampedBackup(rawData: rawData, nextTo: configURL, label: "garnet-backup")
        let resolved = displayOptions.resolved()

        var nvram = (root["NVRAM"] as? [String: Any]) ?? [:]
        var nvramAdd = (nvram["Add"] as? [String: Any]) ?? [:]
        var bootDict = (nvramAdd[nvramBootGUID] as? [String: Any]) ?? [:]
        let existingArgs = (bootDict["boot-args"] as? String) ?? ""
        let updatedArgs = applyDisplayBootArgs(to: existingArgs, displayOptions: resolved)
        bootDict["boot-args"] = updatedArgs
        nvramAdd[nvramBootGUID] = bootDict
        nvram["Add"] = nvramAdd

        var nvramDelete = (nvram["Delete"] as? [String: Any]) ?? [:]
        var deleteKeys = (nvramDelete[nvramBootGUID] as? [String]) ?? []
        if !deleteKeys.contains("boot-args") {
            deleteKeys.append("boot-args")
        }
        nvramDelete[nvramBootGUID] = deleteKeys
        nvram["Delete"] = nvramDelete
        root["NVRAM"] = nvram

        let newData = try PropertyListSerialization.data(fromPropertyList: root, format: .xml, options: 0)
        try newData.write(to: configURL, options: .atomic)

        let verified = try readDisplayOptions(configURL: configURL)
        guard verified == resolved else {
            try? rawData.write(to: configURL, options: .atomic)
            throw OpenCoreConfigureError.failed("Post-write verification failed for display options (restored original config.plist)")
        }

        return DisplayOptionsUpdateResult(
            configPath: configURL.path,
            backupPath: backupURL.path,
            displayOptions: resolved,
            bootArgs: updatedArgs
        )
    }

    // MARK: - Automatic Multi-Display (DP / HDMI, up to 4 Displays)

    public static let multiDisplayBootArgPrefix = "garnet-multi-display="
    public static let multiDisplayEnabledToken = "garnet-multi-display=1"
    public static let multiDisplayDisabledToken = "garnet-multi-display=0"
    public static let legacyDualDisplayBootArgPrefix = "garnet-dual-display="
    static let legacyManualMultiDisplayPrefixes = [
        "garnet-disp2=", "garnet-fb2=", "garnet-m6=",
        "garnet-m6flip=", "garnet-m6flip1=", "garnet-dmubcmd=",
    ]

    public static func multiDisplayEnabled(in bootArgs: String) -> Bool {
        let tokens = bootArgs.split(whereSeparator: { $0.isWhitespace }).map(String.init)
        if let lastMulti = tokens.last(where: { $0.hasPrefix(multiDisplayBootArgPrefix) }) {
            return lastMulti != multiDisplayDisabledToken
        }
        if let lastLegacy = tokens.last(where: { $0.hasPrefix(legacyDualDisplayBootArgPrefix) }) {
            return lastLegacy != "garnet-dual-display=0"
        }
        return true
    }

    public static func readMultiDisplay(configURL: URL) throws -> Bool {
        let resolvedURL = try resolveConfigURL(from: configURL)
        let rawData = try Data(contentsOf: resolvedURL, options: .mappedIfSafe)
        let plistAny = try PropertyListSerialization.propertyList(from: rawData, options: [], format: nil)
        guard let root = plistAny as? [String: Any] else { return true }
        let nvramAdd = (((root["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[nvramBootGUID] as? [String: Any]) ?? [:]
        let bootArgs = (nvramAdd["boot-args"] as? String) ?? ""
        return multiDisplayEnabled(in: bootArgs)
    }

    public static func applyMultiDisplayBootArgs(
        to existing: String,
        enabled: Bool
    ) -> (bootArgs: String, removedLegacy: [String]) {
        var kept: [String] = []
        var removedLegacy: [String] = []
        for raw in existing.split(whereSeparator: { $0.isWhitespace }) {
            let tok = String(raw)
            if tok == "garnet-multi-display" || tok.hasPrefix(multiDisplayBootArgPrefix)
                || tok == "garnet-dual-display" || tok.hasPrefix(legacyDualDisplayBootArgPrefix) {
                continue
            }
            if tok == "garnet-dmubcmd=0" {
                kept.append(tok)
                continue
            }
            if legacyManualMultiDisplayPrefixes.contains(where: { tok.hasPrefix($0) }) {
                removedLegacy.append(tok)
                continue
            }
            kept.append(tok)
        }
        if !enabled {
            kept.append(multiDisplayDisabledToken)
        }
        return (kept.joined(separator: " "), removedLegacy)
    }

    /// One-click toggle for automatic DP / HDMI multi-display (default ON in Garnet.kext).
    /// Backs up config.plist, strips redundant `garnet-multi-display=1`, legacy `garnet-dual-display=*`,
    /// and legacy manual multi-display boot-args when enabled, writes `garnet-multi-display=0` when
    /// disabled, ensures NVRAM.Delete clears `boot-args`, and preserves all other settings.
    public static func setMultiDisplay(
        targetURL: URL,
        enabled: Bool
    ) throws -> MultiDisplayToggleResult {
        let configURL = try resolveConfigURL(from: targetURL)
        try rejectIfVaulted(ocDir: configURL.deletingLastPathComponent())
        let rawData = try Data(contentsOf: configURL)
        let plistAny = try PropertyListSerialization.propertyList(from: rawData, options: [], format: nil)
        guard var root = plistAny as? [String: Any] else {
            throw OpenCoreConfigureError.failed("Root object of \(configURL.path) must be a dictionary")
        }

        let backupURL = try writeTimestampedBackup(rawData: rawData, nextTo: configURL, label: "garnet-backup")

        var nvram = (root["NVRAM"] as? [String: Any]) ?? [:]
        var nvramAdd = (nvram["Add"] as? [String: Any]) ?? [:]
        var bootDict = (nvramAdd[nvramBootGUID] as? [String: Any]) ?? [:]
        let existingArgs = (bootDict["boot-args"] as? String) ?? ""
        let updated = applyMultiDisplayBootArgs(to: existingArgs, enabled: enabled)
        bootDict["boot-args"] = updated.bootArgs
        nvramAdd[nvramBootGUID] = bootDict
        nvram["Add"] = nvramAdd

        var nvramDelete = (nvram["Delete"] as? [String: Any]) ?? [:]
        var deleteKeys = (nvramDelete[nvramBootGUID] as? [String]) ?? []
        if !deleteKeys.contains("boot-args") {
            deleteKeys.append("boot-args")
        }
        nvramDelete[nvramBootGUID] = deleteKeys
        nvram["Delete"] = nvramDelete
        root["NVRAM"] = nvram

        let newData = try PropertyListSerialization.data(fromPropertyList: root, format: .xml, options: 0)
        try newData.write(to: configURL, options: .atomic)

        // Infer mode/AMFI for advisory validation report without rejecting unrelated user setups.
        let kernelAdd = ((root["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
        let hasCompatEnabled = kernelAdd.contains {
            let base = ((($0["BundlePath"] as? String) ?? "") as NSString).lastPathComponent
            return base == "GarnetPCIBarCompat.kext" && (($0["Enabled"] as? Bool) ?? false)
        }
        let hasAnchorEnabled = kernelAdd.contains {
            let base = ((($0["BundlePath"] as? String) ?? "") as NSString).lastPathComponent
            return base == "GarnetAnchorInjector.kext" && (($0["Enabled"] as? Bool) ?? false)
        }
        let hasBootKCEnabled = kernelAdd.contains {
            let base = ((($0["BundlePath"] as? String) ?? "") as NSString).lastPathComponent
            return base == "Garnet.kext" && (($0["Enabled"] as? Bool) ?? false)
        } && kernelAdd.contains {
            let base = ((($0["BundlePath"] as? String) ?? "") as NSString).lastPathComponent
            return base == "GarnetAccel.kext" && (($0["Enabled"] as? Bool) ?? false)
        }
        let report = try validate(
            configURL: configURL,
            mode: hasCompatEnabled ? .full : .modeSmall,
            amfiMode: hasAnchorEnabled ? .anchor : .legacy,
            installMode: hasBootKCEnabled ? .bootkc : .auxkc
        )
        let verifiedEnabled = try readMultiDisplay(configURL: configURL)
        guard verifiedEnabled == enabled else {
            try? rawData.write(to: configURL, options: .atomic)
            throw OpenCoreConfigureError.failed("Post-write verification failed for garnet-multi-display (restored original config.plist)")
        }

        return MultiDisplayToggleResult(
            configPath: configURL.path,
            backupPath: backupURL.path,
            enabled: enabled,
            removedLegacyTokens: updated.removedLegacy,
            bootArgs: updated.bootArgs,
            report: report
        )
    }

    // MARK: - Guided BootKC SIP FS-Unlock / Full-SIP Re-Lock

    /// Returns true when the user selected Full SIP BootKC in OpenCore Assistant while
    /// /Library/GPUBundles is missing or outdated and the current host is not already locked
    /// at Full SIP, warning before locking csr-active-config to 0x00000000.
    public static func shouldWarnBootKCSelfLockout(
        installMode: OpenCoreInstallMode,
        bundleState: InstalledGPUBundleState?,
        sip: SIPStatusInfo?
    ) -> Bool {
        guard installMode == .bootkc else { return false }
        guard bundleState?.matchesCurrentPayload != true else { return false }
        return sip?.filesystemProtectionsDisabled ?? true
    }

    public static func readCsrActiveConfig(configURL: URL) throws -> UInt32? {
        let resolvedURL = try resolveConfigURL(from: configURL)
        let rawData = try Data(contentsOf: resolvedURL, options: .mappedIfSafe)
        let plistAny = try PropertyListSerialization.propertyList(from: rawData, options: [], format: nil)
        guard let root = plistAny as? [String: Any] else {
            throw OpenCoreConfigureError.failed("Root object of \(resolvedURL.path) must be a dictionary")
        }
        let nvramAdd = (((root["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[nvramBootGUID] as? [String: Any]) ?? [:]
        return decodeCSRConfig(nvramAdd["csr-active-config"] as? Data)
    }

    /// Surgically updates ONLY NVRAM -> Add -> 7C436110-... -> csr-active-config (0x0002 to unlock
    /// Filesystem Protection for /Library/GPUBundles maintenance, or 0x0000 to re-lock Full SIP)
    /// and ensures NVRAM -> Delete includes csr-active-config so OpenCore applies the change on reboot.
    /// Preserves baseline backups, SecureBootModel, all Kernel.Add entries, and all other NVRAM keys.
    public static func setBootKCSipFsMode(
        targetURL: URL,
        unlockFs: Bool,
        runner: CommandRunning = ProcessCommandRunner()
    ) throws -> OpenCoreSIPUpdateResult {
        let fm = FileManager.default
        let configURL = try resolveConfigURL(from: targetURL)
        try rejectIfVaulted(ocDir: configURL.deletingLastPathComponent())
        let rawData = try Data(contentsOf: configURL)
        let plistAny = try PropertyListSerialization.propertyList(from: rawData, options: [], format: nil)
        guard var root = plistAny as? [String: Any] else {
            throw OpenCoreConfigureError.failed("Root object of \(configURL.path) must be a dictionary")
        }

        let targetValue: UInt32 = unlockFs ? bootKCFsUnlockCSRValue : fullSIPCSRValue
        let targetData = encodeCSRConfig(targetValue)
        let targetHex = unlockFs ? "0x0002" : "0x00000000"

        var nvram = (root["NVRAM"] as? [String: Any]) ?? [:]
        var nvramAdd = (nvram["Add"] as? [String: Any]) ?? [:]
        var bootDict = (nvramAdd[nvramBootGUID] as? [String: Any]) ?? [:]
        bootDict["csr-active-config"] = targetData
        nvramAdd[nvramBootGUID] = bootDict
        nvram["Add"] = nvramAdd

        var nvramDelete = (nvram["Delete"] as? [String: Any]) ?? [:]
        var deleteKeys = (nvramDelete[nvramBootGUID] as? [String]) ?? []
        if !deleteKeys.contains("csr-active-config") {
            deleteKeys.append("csr-active-config")
        }
        nvramDelete[nvramBootGUID] = deleteKeys
        nvram["Delete"] = nvramDelete
        root["NVRAM"] = nvram

        let newData = try PropertyListSerialization.data(fromPropertyList: root, format: .xml, options: 0)

        // Validate serialized plist (and run plutil -lint when available) BEFORE writing backup or config.plist.
        let preValTmpURL = fm.temporaryDirectory.appendingPathComponent("garnet-oc-sip-\(UUID().uuidString).plist")
        defer { try? fm.removeItem(at: preValTmpURL) }
        try newData.write(to: preValTmpURL, options: .atomic)
        let reparsedAny = try PropertyListSerialization.propertyList(from: newData, options: [], format: nil)
        guard let reparsedRoot = reparsedAny as? [String: Any],
              let reparsedAdd = (((reparsedRoot["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[nvramBootGUID] as? [String: Any]),
              (reparsedAdd["csr-active-config"] as? Data) == targetData,
              let reparsedDel = (((reparsedRoot["NVRAM"] as? [String: Any])?["Delete"] as? [String: Any])?[nvramBootGUID] as? [String]),
              reparsedDel.contains("csr-active-config") else {
            throw OpenCoreConfigureError.failed("Pre-write verification failed for csr-active-config (config.plist untouched)")
        }
        if fm.isExecutableFile(atPath: "/usr/bin/plutil") {
            let lint = runner.run("/usr/bin/plutil", ["-lint", preValTmpURL.path])
            guard lint.exitCode == 0 else {
                let errDetail = lint.stderr.isEmpty ? lint.stdout : lint.stderr
                throw OpenCoreConfigureError.failed("plutil -lint failed for updated config.plist (ESP untouched): \(errDetail.trimmingCharacters(in: .whitespacesAndNewlines))")
            }
        }

        let backupURL = try writeTimestampedBackup(rawData: rawData, nextTo: configURL, label: "garnet-backup")
        try newData.write(to: configURL, options: .atomic)

        let verified = try readCsrActiveConfig(configURL: configURL)
        guard verified == targetValue else {
            try? rawData.write(to: configURL, options: .atomic)
            throw OpenCoreConfigureError.failed("Post-write verification failed for csr-active-config (restored original config.plist)")
        }

        let message = unlockFs
            ? "Updated \(configURL.lastPathComponent) to temporarily unlock Filesystem Protection (csr-active-config = 0x0002). Reboot now, then run Garnet install, upgrade, or uninstall."
            : "Re-locked Full SIP (csr-active-config = 0x00000000) in \(configURL.lastPathComponent). Reboot now to return to Full SIP BootKC daily mode."
        return OpenCoreSIPUpdateResult(
            configPath: configURL.path,
            backupPath: backupURL.path,
            csrActiveConfigHex: targetHex,
            csrValue: targetValue,
            filesystemProtectionsUnlocked: unlockFs,
            message: message
        )
    }

    private static let forbiddenSystemKexts: [(pattern: String, why: String)] = [
        ("Garnet.kext", "Must live in /Library/Extensions (AuxKC), never in OpenCore EFI/OC/Kexts/ (requires SystemKC IOGraphicsFamily)"),
        ("GarnetHDAU.kext", "Must live in /Library/Extensions (AuxKC), never in OpenCore EFI/OC/Kexts/ outside Full SIP BootKC mode"),
        ("GarnetAccel.kext", "Must live in /Library/Extensions (AuxKC), never in OpenCore EFI/OC/Kexts/"),
        ("RDNA4Bringup.kext", "Retired legacy bringup kext; must be disabled/removed"),
        ("RDNA4FB.kext", "Retired legacy framebuffer kext; must be disabled/removed"),
        ("RDNA4Accel.kext", "Retired legacy accel kext; must be disabled/removed"),
        ("Navi48Bringup.kext", "Retired Navi 48 bringup kext; must be disabled/removed"),
        ("Navi48FB.kext", "Retired Navi 48 framebuffer kext; must be disabled/removed"),
        ("Navi48Accel.kext", "Retired Navi 48 accel kext; must be disabled/removed")
    ]

    /// Matches retired pre-Garnet legacy kexts (`RDNA4*.kext`, `*RDNA4*.kext`, `Navi48*.kext`).
    private static func isRetiredLegacyKextName(_ baseName: String) -> Bool {
        guard baseName.hasSuffix(".kext") else { return false }
        return baseName.contains("RDNA4") || baseName.hasPrefix("Navi48")
    }

    /// Fail-closed ownership check for retired pre-Garnet kext bundles in `EFI/OC/Kexts/`.
    private static func isRetiredLegacyBundleID(_ bundleID: String) -> Bool {
        if bundleID.hasPrefix("org.garnet.") { return false }
        return bundleID.hasPrefix("com.rdna4.")
            || bundleID.hasPrefix("com.navi48.")
            || bundleID.hasPrefix("com.hackintosh.RDNA4")
            || bundleID.contains("RDNA4")
    }

    /// The bytes to record as the pre-Garnet baseline for `rawData`: the config itself, or with
    /// Garnet's entries stripped when it already has them. `data` is nil when the config
    /// cannot be read well enough to tell; `note` says what was done instead of a plain copy.
    static func preGarnetBaselineData(from rawData: Data) -> (data: Data?, note: String?) {
        let unusable = "No pre-Garnet baseline was recorded: config.plist could not be parsed or stripped of Garnet entries."
        guard var root = (try? PropertyListSerialization.propertyList(from: rawData, options: [], format: nil)) as? [String: Any] else {
            return (nil, unusable)
        }
        guard looksAlreadyGarnetConfigured(root) else {
            return (sanitizeBaselinePlistData(rawData) ?? rawData, nil)
        }
        stripGarnetEntries(from: &root)
        guard !looksAlreadyGarnetConfigured(root),
              let stripped = try? PropertyListSerialization.data(fromPropertyList: root, format: .xml, options: 0) else {
            return (nil, unusable)
        }
        return (stripped, "config.plist already had Garnet entries; they were stripped from the recorded pre-Garnet baseline.")
    }

    /// Removes retired legacy `*RDNA4*.kext` / `Navi48*.kext` entries from a baseline plist so
    /// `GarnetRecover.efi [2]` and `restore` never re-inject deleted pre-Garnet kexts.
    /// Returns `nil` when no legacy entries exist (preserving byte-for-byte baseline SHA).
    private static func sanitizeBaselinePlistData(_ data: Data) -> Data? {
        guard var root = (try? PropertyListSerialization.propertyList(from: data, options: [], format: nil)) as? [String: Any],
              var kernel = root["Kernel"] as? [String: Any],
              var kernelAdd = kernel["Add"] as? [[String: Any]] else {
            return nil
        }
        let originalCount = kernelAdd.count
        kernelAdd.removeAll { entry in
            let base = (((entry["BundlePath"] as? String) ?? "") as NSString).lastPathComponent
            return isRetiredLegacyKextName(base)
        }
        guard kernelAdd.count != originalCount else { return nil }
        kernel["Add"] = kernelAdd
        root["Kernel"] = kernel
        return try? PropertyListSerialization.data(fromPropertyList: root, format: .xml, options: 0)
    }

    private static func removeRetiredLegacyESPKexts(
        in kextsDir: URL,
        recordArtifact: ((URL) throws -> Void)? = nil
    ) throws -> [String] {
        var removed: [String] = []
        for itemURL in try retiredLegacyESPKexts(in: kextsDir) {
            try recordArtifact?(itemURL)
            try FileManager.default.removeItem(at: itemURL)
            removed.append(itemURL.path)
        }
        return removed
    }

    private static func retiredLegacyESPKexts(in kextsDir: URL) throws -> [URL] {
        try rejectSymlink(at: kextsDir)
        guard isRegularDir(at: kextsDir) else { return [] }
        let fm = FileManager.default
        let items = (try? fm.contentsOfDirectory(at: kextsDir, includingPropertiesForKeys: nil, options: [])) ?? []
        var found: [URL] = []
        for itemURL in items.sorted(by: { $0.lastPathComponent < $1.lastPathComponent }) {
            let name = itemURL.lastPathComponent
            guard isRetiredLegacyKextName(name) else { continue }
            try rejectSymlink(at: itemURL)
            guard isRegularDir(at: itemURL) else { continue }
            let plistURL = itemURL.appendingPathComponent("Contents/Info.plist")
            try rejectSymlink(at: plistURL)
            guard let data = try? Data(contentsOf: plistURL),
                  let dict = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any],
                  let bid = dict["CFBundleIdentifier"] as? String,
                  isRetiredLegacyBundleID(bid) else {
                continue
            }
            found.append(itemURL)
        }
        return found
    }

    private static let baseRequiredBootArgs: [String] = []

    /// Production Garnet switches that default ON in the kexts; =1 is redundant and =0 is a kill switch.
    private static let defaultOnBootArgs: [(key: String, label: String, onToken: String)] = [
        ("garnet", "Garnet primary driver", "garnet=1"),
        ("garnet-interrupts", "MSI interrupts", "garnet-interrupts=1"),
        ("garnet-stage", "full bring-up ladder", "garnet-stage=17"),
        ("garnet-native", "native client path", "garnet-native=1"),
        ("garnet-metal", "Metal accelerator link", "garnet-metal=1"),
        ("garnet-metal-disp", "Metal display adoption", "garnet-metal-disp=1"),
        ("garnet-metal-ws", "WindowServer Metal admission", "garnet-metal-ws=1"),
        ("garnet-multisession", "multi-session support", "garnet-multisession=1"),
        ("garnet-apps", "user application Metal admission", "garnet-apps=1")
    ]

    public static let productionKillSwitches: [(token: String, label: String)] = [
        ("garnet=0", "Garnet primary driver"),
        ("garnet-stage=0", "full bring-up ladder"),
        ("garnet-native=0", "native client path"),
        ("garnet-metal=0", "Metal accelerator link"),
        ("garnet-metal-disp=0", "Metal display adoption"),
        ("garnet-metal-ws=0", "WindowServer Metal admission"),
        ("garnet-multisession=0", "multi-session support"),
        ("garnet-apps=0", "user application Metal admission"),
        ("garnet-aux=0", "GarnetAccel auxiliary driver"),
        ("garnet-uabi-gate=0", "userspace ABI compatibility gate")
    ]

    /// Verify that a kext bundle is a valid BootKC late-binding build before staging into EFI/OC/Kexts/.
    /// Refuses symlinks, AuxKC builds missing GarnetBootKCLateBind=true, and any bundle still declaring
    /// static SystemKC OSBundleLibraries (IOGraphicsFamily / IOAcceleratorFamily2) or Lilu.
    public static func verifyBootKCLateBindKext(
        at kextURL: URL,
        expectedBundleID: String,
        expectedExecutable: String? = nil
    ) throws {
        try rejectSymlink(at: kextURL)
        guard isRegularDir(at: kextURL) else {
            throw OpenCoreConfigureError.failed("BootKC kext bundle missing or not a directory: \(kextURL.path)")
        }
        let plistURL = kextURL.appendingPathComponent("Contents/Info.plist")
        try rejectSymlink(at: plistURL)
        guard let data = try? Data(contentsOf: plistURL),
              let dict = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any] else {
            throw OpenCoreConfigureError.failed("Cannot parse Info.plist for BootKC kext: \(kextURL.path)")
        }
        guard (dict["CFBundleIdentifier"] as? String) == expectedBundleID else {
            throw OpenCoreConfigureError.failed("BootKC kext CFBundleIdentifier mismatch at \(kextURL.path) (expected \(expectedBundleID))")
        }
        if let expectedExecutable {
            if let declaredExec = dict["CFBundleExecutable"] as? String, declaredExec != expectedExecutable {
                throw OpenCoreConfigureError.failed("BootKC kext CFBundleExecutable mismatch at \(kextURL.path) (expected \(expectedExecutable))")
            }
            let execURL = kextURL.appendingPathComponent("Contents/MacOS/\(expectedExecutable)")
            try rejectSymlink(at: execURL)
            var st = stat()
            guard lstat(execURL.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFREG else {
                throw OpenCoreConfigureError.failed("BootKC kext executable missing or not a regular file: \(execURL.path)")
            }
        }
        guard (dict["GarnetBootKCLateBind"] as? Bool) == true else {
            throw OpenCoreConfigureError.failed("Refusing non-BootKC AuxKC kext in EFI/OC/Kexts/: \(kextURL.lastPathComponent) lacks GarnetBootKCLateBind = true")
        }
        if let libs = dict["OSBundleLibraries"] as? [String: Any] {
            for forbiddenLib in ["com.apple.iokit.IOGraphicsFamily", "com.apple.iokit.IOAcceleratorFamily2", "as.vit9696.Lilu"] {
                if libs[forbiddenLib] != nil {
                    throw OpenCoreConfigureError.failed("Refusing BootKC kext \(kextURL.lastPathComponent) that links forbidden library \(forbiddenLib)")
                }
            }
        }
    }

    public static func validate(
        configURL: URL,
        mode: OpenCoreMode,
        amfiMode: OpenCoreAMFIMode = .legacy,
        installMode: OpenCoreInstallMode = .auxkc,
        hostBuildVersion: String? = nil
    ) throws -> OpenCoreReport {
        // Strictly read-only: open read bytes without ever writing or re-serializing the source file.
        let rawData = try Data(contentsOf: configURL, options: .mappedIfSafe)
        let plistAny = try PropertyListSerialization.propertyList(from: rawData, options: [], format: nil)
        guard let root = plistAny as? [String: Any] else {
            return OpenCoreReport(
                configPath: configURL.path,
                mode: mode,
                amfiMode: amfiMode,
                installMode: installMode,
                valid: false,
                errorCount: 1,
                warnCount: 0,
                findings: [OpenCoreFinding(severity: .error, keyPath: "/", message: "Root object of config.plist must be a dictionary")],
                readOnlyVerified: true
            )
        }

        var findings: [OpenCoreFinding] = []
        if isVaulted(ocDir: configURL.deletingLastPathComponent()) {
            findings.append(OpenCoreFinding(
                severity: .error,
                keyPath: "EFI/OC/vault.plist",
                message: "OpenCore is vaulted: Garnet cannot change this ESP, and any manual edit needs the vault generated and signed again."
            ))
        }

        // 1. Kernel -> Add checks (placement contrast, GarnetPCIBarCompat, AMFIAnchor & optional BootKC ordering)
        let kernelAdd = ((root["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
        var pciCompatEntry: [String: Any]?
        var pciCompatIdx: Int?
        var liluIdx: Int?
        var virtualSMCIdx: Int?
        var smcGarnetEntry: [String: Any]?
        var smcGarnetIdx: Int?
        var amfiAnchorIdx: Int?
        var garnetInjectorIdx: Int?
        var garnetInjectorEntry: [String: Any]?
        var amfiPassIdx: Int?
        var bootKCGarnetIdx: Int?
        var bootKCGarnetEntry: [String: Any]?
        var bootKCHdauIdx: Int?
        var bootKCHdauEntry: [String: Any]?
        var bootKCAccelIdx: Int?
        var bootKCAccelEntry: [String: Any]?

        for (idx, entry) in kernelAdd.enumerated() {
            let bundlePath = (entry["BundlePath"] as? String) ?? ""
            let enabled = (entry["Enabled"] as? Bool) ?? false
            let baseName = (bundlePath as NSString).lastPathComponent

            if baseName == "GarnetPCIBarCompat.kext" {
                pciCompatEntry = entry
                if enabled && pciCompatIdx == nil { pciCompatIdx = idx }
            }
            if baseName == "SMCGarnetGPU.kext" {
                smcGarnetEntry = entry
                if enabled && smcGarnetIdx == nil { smcGarnetIdx = idx }
            }
            if enabled {
                if baseName == "Lilu.kext" && liluIdx == nil { liluIdx = idx }
                if baseName == "VirtualSMC.kext" && virtualSMCIdx == nil { virtualSMCIdx = idx }
                if baseName == "AMFIAnchor.kext" && amfiAnchorIdx == nil { amfiAnchorIdx = idx }
                if baseName == "GarnetAnchorInjector.kext" && garnetInjectorIdx == nil {
                    garnetInjectorIdx = idx
                    garnetInjectorEntry = entry
                }
                if baseName == "AMFIPass.kext" && amfiPassIdx == nil { amfiPassIdx = idx }
                if baseName == "Garnet.kext" && bootKCGarnetIdx == nil {
                    bootKCGarnetIdx = idx
                    bootKCGarnetEntry = entry
                }
                if baseName == "GarnetHDAU.kext" && bootKCHdauIdx == nil {
                    bootKCHdauIdx = idx
                    bootKCHdauEntry = entry
                }
                if baseName == "GarnetAccel.kext" && bootKCAccelIdx == nil {
                    bootKCAccelIdx = idx
                    bootKCAccelEntry = entry
                }
            }
            var reportedForbidden = false
            for rule in forbiddenSystemKexts {
                if installMode == .bootkc && (rule.pattern == "Garnet.kext" || rule.pattern == "GarnetHDAU.kext" || rule.pattern == "GarnetAccel.kext") {
                    continue
                }
                if baseName == rule.pattern && enabled {
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[\(bundlePath)]",
                        message: "\(baseName) is enabled in OpenCore: \(rule.why)"
                    ))
                    reportedForbidden = true
                    break
                }
            }
            if !reportedForbidden && enabled && isRetiredLegacyKextName(baseName) {
                findings.append(OpenCoreFinding(
                    severity: .error,
                    keyPath: "Kernel.Add[\(bundlePath)]",
                    message: "\(baseName) is enabled in OpenCore: Retired legacy RDNA4/Navi48 kext; must be disabled/removed"
                ))
            }
        }
        if !findings.contains(where: { $0.keyPath.hasPrefix("Kernel.Add[") }) {
            findings.append(OpenCoreFinding(
                severity: .pass,
                keyPath: "Kernel.Add",
                message: installMode == .bootkc
                    ? "No retired RDNA4/Navi48 kext enabled in OpenCore (Full SIP BootKC mode allows late-binding Garnet.kext, GarnetHDAU.kext, and GarnetAccel.kext)"
                    : "No Garnet system kext or retired RDNA4/Navi48 kext enabled in OpenCore (Lilu/WEG unrelated entries preserved if needed)"
            ))
        }

        if installMode == .bootkc {
            if let gEntry = bootKCGarnetEntry {
                let execPath = (gEntry["ExecutablePath"] as? String) ?? ""
                let plistPath = (gEntry["PlistPath"] as? String) ?? ""
                let minK = (gEntry["MinKernel"] as? String) ?? ""
                let maxK = (gEntry["MaxKernel"] as? String) ?? ""
                if execPath != "Contents/MacOS/Garnet" || plistPath != "Contents/Info.plist" {
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[Garnet.kext]",
                        message: "BootKC Garnet.kext has invalid ExecutablePath ('\(execPath)') or PlistPath ('\(plistPath)')"
                    ))
                }
                if minK != "24.0.0" || maxK != "25.99.99" {
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[Garnet.kext]",
                        message: "BootKC Garnet.kext must use MinKernel='24.0.0' and MaxKernel='25.99.99' (found '\(minK)'..'\(maxK)')"
                    ))
                }
            } else {
                findings.append(OpenCoreFinding(
                    severity: .error,
                    keyPath: "Kernel.Add[Garnet.kext]",
                    message: "Full SIP BootKC mode requires late-binding Garnet.kext enabled in Kernel.Add"
                ))
            }
            if let hEntry = bootKCHdauEntry {
                let execPath = (hEntry["ExecutablePath"] as? String) ?? ""
                let plistPath = (hEntry["PlistPath"] as? String) ?? ""
                let minK = (hEntry["MinKernel"] as? String) ?? ""
                let maxK = (hEntry["MaxKernel"] as? String) ?? ""
                if execPath != "Contents/MacOS/GarnetHDAU" || plistPath != "Contents/Info.plist" {
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[GarnetHDAU.kext]",
                        message: "BootKC GarnetHDAU.kext has invalid ExecutablePath ('\(execPath)') or PlistPath ('\(plistPath)')"
                    ))
                }
                if minK != "24.0.0" || maxK != "25.99.99" {
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[GarnetHDAU.kext]",
                        message: "BootKC GarnetHDAU.kext must use MinKernel='24.0.0' and MaxKernel='25.99.99' (found '\(minK)'..'\(maxK)')"
                    ))
                }
            } else {
                findings.append(OpenCoreFinding(
                    severity: .error,
                    keyPath: "Kernel.Add[GarnetHDAU.kext]",
                    message: "Full SIP BootKC mode requires late-binding GarnetHDAU.kext enabled in Kernel.Add after Garnet.kext"
                ))
            }
            if let aEntry = bootKCAccelEntry {
                let execPath = (aEntry["ExecutablePath"] as? String) ?? ""
                let plistPath = (aEntry["PlistPath"] as? String) ?? ""
                let minK = (aEntry["MinKernel"] as? String) ?? ""
                let maxK = (aEntry["MaxKernel"] as? String) ?? ""
                if execPath != "Contents/MacOS/GarnetAccel" || plistPath != "Contents/Info.plist" {
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[GarnetAccel.kext]",
                        message: "BootKC GarnetAccel.kext has invalid ExecutablePath ('\(execPath)') or PlistPath ('\(plistPath)')"
                    ))
                }
                if minK != "24.0.0" || maxK != "25.99.99" {
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[GarnetAccel.kext]",
                        message: "BootKC GarnetAccel.kext must use MinKernel='24.0.0' and MaxKernel='25.99.99' (found '\(minK)'..'\(maxK)')"
                    ))
                }
            } else {
                findings.append(OpenCoreFinding(
                    severity: .error,
                    keyPath: "Kernel.Add[GarnetAccel.kext]",
                    message: "Full SIP BootKC mode requires late-binding GarnetAccel.kext enabled in Kernel.Add after Garnet.kext"
                ))
            }
            if let gi = bootKCGarnetIdx, let hi = bootKCHdauIdx, let ai = bootKCAccelIdx {
                var bootOrderOK = true
                if !(gi < hi) {
                    bootOrderOK = false
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[GarnetHDAU.kext]",
                        message: "Load order error: GarnetHDAU.kext (index \(hi)) must load AFTER Garnet.kext (index \(gi))"
                    ))
                }
                if !(gi < ai) {
                    bootOrderOK = false
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[GarnetAccel.kext]",
                        message: "Load order error: GarnetAccel.kext (index \(ai)) must load AFTER Garnet.kext (index \(gi))"
                    ))
                }
                if let pi = pciCompatIdx, !(pi < gi) {
                    bootOrderOK = false
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[Garnet.kext]",
                        message: "Load order error: Garnet.kext (index \(gi)) must load AFTER GarnetPCIBarCompat.kext (index \(pi))"
                    ))
                }
                if amfiMode == .anchor, let injIdx = garnetInjectorIdx, !(injIdx < gi) {
                    bootOrderOK = false
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[Garnet.kext]",
                        message: "Load order error: Garnet.kext (index \(gi)) must load AFTER GarnetAnchorInjector.kext (index \(injIdx))"
                    ))
                }
                if bootOrderOK {
                    findings.append(OpenCoreFinding(
                        severity: .pass,
                        keyPath: "Kernel.Add[BootKC]",
                        message: "BootKC late-binding kext order verified: Garnet.kext -> GarnetHDAU.kext -> GarnetAccel.kext"
                    ))
                }
            }
            let siblingKextsDir = configURL.deletingLastPathComponent().appendingPathComponent("Kexts")
            let siblingGarnetPlist = siblingKextsDir.appendingPathComponent("Garnet.kext/Contents/Info.plist")
            let siblingAccelPlist = siblingKextsDir.appendingPathComponent("GarnetAccel.kext/Contents/Info.plist")
            if FileManager.default.fileExists(atPath: siblingGarnetPlist.path)
                && FileManager.default.fileExists(atPath: siblingAccelPlist.path) {
                let gDict = (try? Data(contentsOf: siblingGarnetPlist))
                    .flatMap { try? PropertyListSerialization.propertyList(from: $0, options: [], format: nil) as? [String: Any] }
                let aDict = (try? Data(contentsOf: siblingAccelPlist))
                    .flatMap { try? PropertyListSerialization.propertyList(from: $0, options: [], format: nil) as? [String: Any] }
                let gUUID = (gDict?["GarnetBuildUUID"] as? String) ?? ""
                let aUUID = (aDict?["GarnetBuildUUID"] as? String) ?? ""
                let isWellFormedUUID: (String) -> Bool = { s in
                    s.count == 32 && s.unicodeScalars.allSatisfy {
                        ($0 >= "0" && $0 <= "9") || ($0 >= "a" && $0 <= "f")
                    }
                }
                if !isWellFormedUUID(gUUID) || !isWellFormedUUID(aUUID) {
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[BootKC]",
                        message: "BootKC EFI/OC/Kexts Garnet.kext / GarnetAccel.kext missing or malformed GarnetBuildUUID ('\(gUUID)' vs '\(aUUID)')"
                    ))
                } else if gUUID != aUUID {
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[BootKC]",
                        message: "BootKC kext GarnetBuildUUID mismatch: Garnet.kext ('\(gUUID)') != GarnetAccel.kext ('\(aUUID)'); reinstall a matched payload"
                    ))
                } else {
                    findings.append(OpenCoreFinding(
                        severity: .pass,
                        keyPath: "Kernel.Add[BootKC]",
                        message: "BootKC kext GarnetBuildUUID matched (\(gUUID.prefix(8))...)"
                    ))
                }
            }
        }

        // Optional SMCGarnetGPU.kext validation: requires Lilu < VirtualSMC < SMCGarnetGPU when enabled;
        // when dependencies are absent, SMCGarnetGPU.kext must remain Enabled = false.
        if let smcEntry = smcGarnetEntry {
            if let smcIdx = smcGarnetIdx {
                let execPath = (smcEntry["ExecutablePath"] as? String) ?? ""
                let plistPath = (smcEntry["PlistPath"] as? String) ?? ""
                var smcOK = true
                if execPath != "Contents/MacOS/SMCGarnetGPU" || plistPath != "Contents/Info.plist" {
                    smcOK = false
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[SMCGarnetGPU.kext]",
                        message: "SMCGarnetGPU.kext has invalid ExecutablePath ('\(execPath)') or PlistPath ('\(plistPath)')"
                    ))
                }
                if liluIdx == nil || virtualSMCIdx == nil {
                    smcOK = false
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[SMCGarnetGPU.kext]",
                        message: "SMCGarnetGPU.kext requires both Lilu.kext and VirtualSMC.kext enabled in Kernel.Add (set Enabled = false when dependencies are absent)"
                    ))
                } else if let li = liluIdx, let vi = virtualSMCIdx, !(li < vi && vi < smcIdx) {
                    smcOK = false
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[SMCGarnetGPU.kext]",
                        message: "Load order error: SMCGarnetGPU.kext (index \(smcIdx)) requires Lilu.kext (\(li)) < VirtualSMC.kext (\(vi)) < SMCGarnetGPU.kext (\(smcIdx))"
                    ))
                }
                if smcOK {
                    findings.append(OpenCoreFinding(
                        severity: .pass,
                        keyPath: "Kernel.Add[SMCGarnetGPU.kext]",
                        message: "SMCGarnetGPU.kext load order verified: Lilu.kext -> VirtualSMC.kext -> SMCGarnetGPU.kext"
                    ))
                }
            } else {
                findings.append(OpenCoreFinding(
                    severity: .info,
                    keyPath: "Kernel.Add[SMCGarnetGPU.kext]",
                    message: "SMCGarnetGPU.kext is present with Enabled = false"
                ))
            }
        }

        switch mode {
        case .full:
            if let compat = pciCompatEntry, ((compat["Enabled"] as? Bool) ?? false) {
                let execPath = (compat["ExecutablePath"] as? String) ?? ""
                let plistPath = (compat["PlistPath"] as? String) ?? ""
                if execPath == "Contents/MacOS/GarnetPCIBarCompat" && plistPath == "Contents/Info.plist" {
                    findings.append(OpenCoreFinding(
                        severity: .pass,
                        keyPath: "Kernel.Add[GarnetPCIBarCompat.kext]",
                        message: "GarnetPCIBarCompat.kext present and enabled for Full-BAR (8/16/32 GiB)"
                    ))
                } else {
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[GarnetPCIBarCompat.kext]",
                        message: "GarnetPCIBarCompat.kext has invalid ExecutablePath ('\(execPath)') or PlistPath ('\(plistPath)')"
                    ))
                }
            } else {
                findings.append(OpenCoreFinding(
                    severity: .error,
                    keyPath: "Kernel.Add[GarnetPCIBarCompat.kext]",
                    message: "Full-BAR (8/16/32 GiB) mode requires GarnetPCIBarCompat.kext in EFI/OC/Kexts/ and Enabled = true"
                ))
            }
        case .modeSmall:
            if let compat = pciCompatEntry, ((compat["Enabled"] as? Bool) ?? false) {
                findings.append(OpenCoreFinding(
                    severity: .error,
                    keyPath: "Kernel.Add[GarnetPCIBarCompat.kext]",
                    message: "256 MiB Small-BAR mode requires GarnetPCIBarCompat.kext disabled (Enabled = false) or removed"
                ))
            } else {
                findings.append(OpenCoreFinding(
                    severity: .pass,
                    keyPath: "Kernel.Add[GarnetPCIBarCompat.kext]",
                    message: "GarnetPCIBarCompat.kext disabled or absent (matches 256 MiB Small-BAR mode)"
                ))
            }
        }

        // AMFIAnchor load-order and Lilu version checks when in anchor mode
        if amfiMode == .anchor {
            if liluIdx == nil {
                findings.append(OpenCoreFinding(
                    severity: .error,
                    keyPath: "Kernel.Add[Lilu.kext]",
                    message: "AMFIAnchor mode requires user-installed Lilu.kext (\(minimumLiluVersionForAMFIAnchor)+) enabled in Kernel.Add"
                ))
            } else {
                let siblingKextsDir = configURL.deletingLastPathComponent().appendingPathComponent("Kexts")
                let siblingLiluDir = siblingKextsDir.appendingPathComponent("Lilu.kext")
                if isRegularDir(at: siblingLiluDir) {
                    if let ver = readLiluVersion(inKextsDir: siblingKextsDir) {
                        if !ver.meetsMinimumForAMFIAnchor {
                            findings.append(OpenCoreFinding(
                                severity: .error,
                                keyPath: "Kernel.Add[Lilu.kext]",
                                message: "EFI/OC/Kexts/Lilu.kext version \(ver.rawVersion) is older than required \(minimumLiluVersionForAMFIAnchor) for AMFIAnchor; update Lilu.kext to \(minimumLiluVersionForAMFIAnchor)+ or switch to Legacy (amfi=0x80)"
                            ))
                        }
                    } else {
                        findings.append(OpenCoreFinding(
                            severity: .error,
                            keyPath: "Kernel.Add[Lilu.kext]",
                            message: "EFI/OC/Kexts/Lilu.kext is missing a readable CFBundleShortVersionString in Contents/Info.plist (Lilu.kext >= \(minimumLiluVersionForAMFIAnchor) is required for AMFIAnchor)"
                        ))
                    }
                }
            }
            if amfiAnchorIdx == nil {
                findings.append(OpenCoreFinding(
                    severity: .error,
                    keyPath: "Kernel.Add[AMFIAnchor.kext]",
                    message: "AMFIAnchor mode requires AMFIAnchor.kext enabled in Kernel.Add after Lilu.kext"
                ))
            }
            if let inj = garnetInjectorEntry {
                let execPath = (inj["ExecutablePath"] as? String) ?? ""
                let plistPath = (inj["PlistPath"] as? String) ?? ""
                if !execPath.isEmpty || plistPath != "Contents/Info.plist" {
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[GarnetAnchorInjector.kext]",
                        message: "Codeless GarnetAnchorInjector.kext must have empty ExecutablePath and PlistPath = Contents/Info.plist"
                    ))
                }
            } else {
                findings.append(OpenCoreFinding(
                    severity: .error,
                    keyPath: "Kernel.Add[GarnetAnchorInjector.kext]",
                    message: "AMFIAnchor mode requires GarnetAnchorInjector.kext enabled in Kernel.Add after AMFIAnchor.kext"
                ))
            }
            if let li = liluIdx, let ai = amfiAnchorIdx, let gi = garnetInjectorIdx {
                var orderOK = true
                if !(li < ai) {
                    orderOK = false
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[AMFIAnchor.kext]",
                        message: "Load order error: AMFIAnchor.kext (index \(ai)) must load AFTER Lilu.kext (index \(li))"
                    ))
                }
                if !(ai < gi) {
                    orderOK = false
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[GarnetAnchorInjector.kext]",
                        message: "Load order error: GarnetAnchorInjector.kext (index \(gi)) must load AFTER AMFIAnchor.kext (index \(ai))"
                    ))
                }
                if let pi = amfiPassIdx, !(gi < pi) {
                    orderOK = false
                    findings.append(OpenCoreFinding(
                        severity: .error,
                        keyPath: "Kernel.Add[AMFIPass.kext]",
                        message: "Load order error: AMFIPass.kext (index \(pi)) must load AFTER Lilu -> AMFIAnchor -> GarnetAnchorInjector"
                    ))
                }
                if orderOK {
                    findings.append(OpenCoreFinding(
                        severity: .pass,
                        keyPath: "Kernel.Add[AMFIAnchor]",
                        message: "AMFIAnchor order verified: Lilu.kext -> AMFIAnchor.kext -> GarnetAnchorInjector.kext"
                    ))
                }
            }
        }

        // 2. NVRAM -> Add -> 7C436110... (boot-args + csr-active-config) & Delete
        let nvramAdd = (((root["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[nvramBootGUID] as? [String: Any]) ?? [:]
        let bootArgsStr = (nvramAdd["boot-args"] as? String) ?? ""
        let argTokens = bootArgsStr.split(whereSeparator: { $0.isWhitespace }).map(String.init)
        let argSet = Set(argTokens)

        if argSet.contains("garnet-vcn=0") {
            findings.append(OpenCoreFinding(
                severity: .warn,
                keyPath: "NVRAM.boot-args[garnet-vcn]",
                message: "garnet-vcn=0 disables hardware video."
            ))
        } else if argSet.contains("garnet-vcn-dpg=0") {
            findings.append(OpenCoreFinding(
                severity: .warn,
                keyPath: "NVRAM.boot-args[garnet-vcn-dpg]",
                message: "garnet-vcn-dpg=0 uses static power gating for hardware video."
            ))
        }

        if argSet.contains("garnet-runpm=1") {
            findings.append(OpenCoreFinding(
                severity: .info,
                keyPath: "NVRAM.boot-args[garnet-runpm]",
                message: "garnet-runpm=1 enables opt-in runtime PCIe D3hot BAMACO/BACO for idle headless/secondary GPUs (requires zero active displays, zero live BAR0 mmaps, and Func 1 audio in D3)."
            ))
        }
        if argSet.contains("garnet-vt=0") {
            findings.append(OpenCoreFinding(
                severity: .warn,
                keyPath: "NVRAM.boot-args[garnet-vt]",
                message: "garnet-vt=0 disables kernel VideoToolbox VCN routing (default ON)."
            ))
        }
        if argSet.contains("garnet-gva=0") {
            findings.append(OpenCoreFinding(
                severity: .warn,
                keyPath: "NVRAM.boot-args[garnet-gva]",
                message: "garnet-gva=0 disables default-ON AppleGVA IORegistry advertisement and VT/replayd MACF allowlist for GarnetVADriver.bundle."
            ))
        } else if argSet.contains("garnet-gva=1") {
            findings.append(OpenCoreFinding(
                severity: .info,
                keyPath: "NVRAM.boot-args[garnet-gva]",
                message: "garnet-gva=1 explicitly enables AppleGVA IORegistry advertisement for GarnetVADriver.bundle (default ON; remove as redundant or set garnet-gva=0 to disable)."
            ))
        }
        if argSet.contains("garnet-cold-post=1") {
            findings.append(OpenCoreFinding(
                severity: .info,
                keyPath: "NVRAM.boot-args[garnet-cold-post]",
                message: "garnet-cold-post=1 enables cold VBIOS POST when firmware did not initialize the GPU."
            ))
        }
        for (key, desc) in [
            ("garnet-vrr", "DCN 4.01 Variable Refresh Rate / FreeSync"),
            ("garnet-pat-wc", "all-core IA32_PAT PA6=WC write-combining"),
            ("garnet-pcie-atomic", "PCIe AtomicOps requester enablement"),
            ("garnet-jpeg", "VCN/JPEG 5.0 hardware decode"),
            ("garnet-mst", "DisplayPort 1.4/2.1 MST topology and VCPI allocation"),
            ("garnet-dmcub-fw", "DAL DMCUB display power firmware handoff"),
            ("garnet-gfxoff", "SMU GFXOFF idle GPU power gating"),
            ("garnet-dispclk-lower", "SMU DISPCLK/DPPCLK lowering to active pipe floors"),
            ("garnet-s3", "ACPI S3 deep sleep"),
            ("garnet-multi-display", "automatic DP / HDMI multi-display (up to 4 displays)"),
            ("garnet-hdmi-frl", "HDMI 2.1 Fixed Rate Link (FRL)"),
            ("garnet-mes-umq", "MES 12.1 user-mode graphics queue (UMQ)")
        ] {
            let lastTok = argTokens.last(where: { $0.hasPrefix("\(key)=") })
            if lastTok == "\(key)=0" {
                findings.append(OpenCoreFinding(
                    severity: .warn,
                    keyPath: "NVRAM.boot-args[\(key)]",
                    message: "\(key)=0 disables \(desc) (default ON)."
                ))
            } else if lastTok == "\(key)=1" {
                findings.append(OpenCoreFinding(
                    severity: .info,
                    keyPath: "NVRAM.boot-args[\(key)]",
                    message: "\(key)=1 is redundant (default ON; remove or set \(key)=0 to disable \(desc))."
                ))
            }
        }
        if let lastLegacyDual = argTokens.last(where: { $0.hasPrefix(legacyDualDisplayBootArgPrefix) }) {
            let hasCanonicalMulti = argTokens.contains(where: { $0.hasPrefix(multiDisplayBootArgPrefix) })
            if lastLegacyDual == "garnet-dual-display=0" {
                findings.append(OpenCoreFinding(
                    severity: hasCanonicalMulti ? .info : .warn,
                    keyPath: "NVRAM.boot-args[garnet-dual-display]",
                    message: hasCanonicalMulti
                        ? "Legacy alias garnet-dual-display=0 is overridden by garnet-multi-display= and can be removed."
                        : "Legacy alias garnet-dual-display=0 disables automatic DP / HDMI multi-display (prefer garnet-multi-display=0)."
                ))
            } else if lastLegacyDual == "garnet-dual-display=1" {
                findings.append(OpenCoreFinding(
                    severity: .info,
                    keyPath: "NVRAM.boot-args[garnet-dual-display]",
                    message: "Legacy alias garnet-dual-display=1 is redundant (automatic DP / HDMI multi-display is default ON; remove it)."
                ))
            }
        }
        if argSet.contains("garnet-dmubcmd=0") {
            findings.append(OpenCoreFinding(
                severity: .info,
                keyPath: "NVRAM.boot-args[garnet-dmubcmd]",
                message: "garnet-dmubcmd=0 disables DMUB display command submission independently (overrides default-ON garnet-multi-display)."
            ))
        }
        for (key, desc) in [
            ("garnet-fams2", "DMUB FAMS2 display memory-clock switching"),
            ("garnet-mall", "SubVP MALL display caching"),
            ("garnet-dpms", "hardware DisplayPort DPMS sleep/wake"),
            ("garnet-irq-wait", "MSI interrupt fence waits"),
            ("garnet-vbl-irq", "hardware VBLANK interrupt delivery"),
            ("garnet-gfx-cg", "GFX12 hardware clock gating"),
            ("garnet-det0", "DCN 4.01 DET0 buffer expansion"),
            ("garnet-synth-modes", "synthetic scaled display modes"),
            ("garnet-dcc", "GFX12 PTE.DCC VRAM compression"),
            ("garnet-async-compute", "dedicated MEC async compute ring")
        ] where argSet.contains("\(key)=0") {
            findings.append(OpenCoreFinding(
                severity: .warn,
                keyPath: "NVRAM.boot-args[\(key)]",
                message: "\(key)=0 disables \(desc)."
            ))
        }
        if multiDisplayEnabled(in: bootArgsStr) {
            let redundantLegacy = argTokens.filter { tok in
                tok != "garnet-dmubcmd=0" &&
                legacyManualMultiDisplayPrefixes.contains(where: { tok.hasPrefix($0) })
            }
            if !redundantLegacy.isEmpty {
                findings.append(OpenCoreFinding(
                    severity: .warn,
                    keyPath: "NVRAM.boot-args[garnet-multi-display-legacy]",
                    message: "Redundant legacy multi-display boot-args present alongside default-ON garnet-multi-display: \(redundantLegacy.joined(separator: " ")) (re-apply the one-click Multi-Display toggle to clean them)."
                ))
            }
        }
        for tok in argTokens where tok.hasPrefix(multiDisplayBootArgPrefix) {
            let val = String(tok.dropFirst(multiDisplayBootArgPrefix.count))
            if val != "0" && val != "1" {
                findings.append(OpenCoreFinding(
                    severity: .warn,
                    keyPath: "NVRAM.boot-args[garnet-multi-display]",
                    message: "Unexpected \(tok) value for automatic multi-display; expected 0 or 1."
                ))
            }
        }
        for tok in argTokens where tok.hasPrefix(legacyDualDisplayBootArgPrefix) {
            let val = String(tok.dropFirst(legacyDualDisplayBootArgPrefix.count))
            if val != "0" && val != "1" {
                findings.append(OpenCoreFinding(
                    severity: .warn,
                    keyPath: "NVRAM.boot-args[garnet-dual-display]",
                    message: "Unexpected \(tok) value for legacy dual-display alias; expected 0 or 1 (prefer garnet-multi-display=0)."
                ))
            }
        }
        for tok in argTokens where tok.hasPrefix("garnet-linkbpc=") {
            let val = String(tok.dropFirst("garnet-linkbpc=".count))
            if !["0", "8", "10", "12"].contains(val) {
                findings.append(OpenCoreFinding(
                    severity: .warn,
                    keyPath: "NVRAM.boot-args[garnet-linkbpc]",
                    message: "Unexpected \(tok) value; expected 8, 10, 12, or 0 (auto)."
                ))
            }
        }
        for tok in argTokens where tok.hasPrefix("garnet-hdr-refwhite=") {
            let val = String(tok.dropFirst("garnet-hdr-refwhite=".count))
            let parsed = Int(val)
            let ok = (parsed == 0) || (parsed != nil && parsed! >= GarnetHdrRefWhiteControl.minNits && parsed! <= GarnetHdrRefWhiteControl.maxNits)
            if !ok {
                findings.append(OpenCoreFinding(
                    severity: .warn,
                    keyPath: "NVRAM.boot-args[garnet-hdr-refwhite]",
                    message: "Unexpected \(tok) value; expected 0 (default 203 nits) or \(GarnetHdrRefWhiteControl.minNits)..\(GarnetHdrRefWhiteControl.maxNits) nits."
                ))
            }
        }
        for (key, label) in [
            ("garnet-fb30", "10-bit RGB30 framebuffer"),
            ("garnet-hdradv", "HDR capability advertisement"),
            ("garnet-hdr10", "HDR10 signaling"),
            ("garnet-scaler", "HiDPI scaled resolutions"),
            ("garnet-uhbr", "DisplayPort 2.1 UHBR link rates"),
            ("garnet-dp-dsc", "DisplayPort 1.4/2.1 DSC stream compression"),
            ("garnet-odm", "DCN 4.0.1 ODM 2:1 pipe combine"),
            ("garnet-od", "OverDrive V2 SMU tuning"),
            ("garnet-hdmi-frl", "HDMI 2.1 FRL")
        ] {
            for tok in argTokens where tok.hasPrefix("\(key)=") {
                let val = String(tok.dropFirst(key.count + 1))
                if val != "0" && val != "1" {
                    findings.append(OpenCoreFinding(
                        severity: .warn,
                        keyPath: "NVRAM.boot-args[\(key)]",
                        message: "Unexpected \(tok) value for \(label); expected 0 or 1."
                    ))
                }
            }
        }
        for tok in argTokens where tok.hasPrefix("garnet-hdr-slider=") {
            let val = String(tok.dropFirst("garnet-hdr-slider=".count))
            if val != "0" && val != "1" && val != "2" {
                findings.append(OpenCoreFinding(
                    severity: .warn,
                    keyPath: "NVRAM.boot-args[garnet-hdr-slider]",
                    message: "Unexpected \(tok) value for HDR10 locked-brightness slider bridge; expected 0, 1, or 2."
                ))
            }
        }

        let expectedRequiredArgs = baseRequiredBootArgs + (amfiMode == .legacy ? ["amfi=0x80"] : [])
        let missingArgs = expectedRequiredArgs.filter { !argSet.contains($0) }
        if missingArgs.isEmpty {
            findings.append(OpenCoreFinding(
                severity: .pass,
                keyPath: "NVRAM.Add.\(nvramBootGUID).boot-args",
                message: amfiMode == .legacy
                    ? "amfi=0x80 present (no Garnet boot-args required)"
                    : "Boot-args valid with zero Garnet boot-args required"
            ))
        } else {
            findings.append(OpenCoreFinding(
                severity: .error,
                keyPath: "NVRAM.Add.\(nvramBootGUID).boot-args",
                message: "Missing required boot-args: \(missingArgs.joined(separator: " "))"
            ))
        }

        if installMode == .bootkc && amfiMode == .legacy {
            findings.append(OpenCoreFinding(
                severity: .error,
                keyPath: "NVRAM.Add.\(nvramBootGUID).boot-args[amfi]",
                message: "Full SIP BootKC (0x00000000) does not support Legacy (amfi=0x80); use AMFIAnchor with a CA-signed payload and Lilu.kext >= \(minimumLiluVersionForAMFIAnchor)"
            ))
        }

        if amfiMode == .anchor && argSet.contains("amfi=0x80") {
            findings.append(OpenCoreFinding(
                severity: installMode == .bootkc ? .error : .warn,
                keyPath: "NVRAM.Add.\(nvramBootGUID).boot-args[amfi]",
                message: installMode == .bootkc
                    ? "Full SIP BootKC mode cannot carry amfi=0x80 in boot-args; remove amfi=0x80 and use AMFIAnchor"
                    : "Remove amfi=0x80 in AMFIAnchor mode so macOS AMFI remains enabled"
            ))
        }

        let effectiveBuild = hostBuildVersion ?? currentHostBuildVersion()
        if amfiMode == .anchor && isMacOSBetaBuild(effectiveBuild) && !argSet.contains("-lilubetaall") {
            findings.append(OpenCoreFinding(
                severity: .info,
                keyPath: "NVRAM.Add.\(nvramBootGUID).boot-args[lilubetaall]",
                message: "macOS beta build (\(effectiveBuild ?? "beta")) detected without -lilubetaall in boot-args; add -lilubetaall so Lilu and AMFIAnchor load on macOS beta seeds"
            ))
        }

        if argSet.contains("-radvesa") {
            findings.append(OpenCoreFinding(
                severity: .error,
                keyPath: "NVRAM.Add.\(nvramBootGUID).boot-args",
                message: "Remove -radvesa from boot-args (disables GPU acceleration)"
            ))
        }
        let legacyTokens = argTokens.filter { $0.hasPrefix("rdna4-") || $0.hasPrefix("rdna4bringup") || $0.hasPrefix("navi48-") || $0.hasPrefix("navi48bringup") }
        if !legacyTokens.isEmpty {
            findings.append(OpenCoreFinding(
                severity: .error,
                keyPath: "NVRAM.Add.\(nvramBootGUID).boot-args",
                message: "Remove retired legacy tokens: \(legacyTokens.joined(separator: " "))"
            ))
        }

        for item in defaultOnBootArgs {
            if argSet.contains(item.onToken) {
                findings.append(OpenCoreFinding(
                    severity: .info,
                    keyPath: "NVRAM.Add.\(nvramBootGUID).boot-args[\(item.key)]",
                    message: "\(item.onToken) is redundant (default ON)"
                ))
            }
            if argSet.contains("\(item.key)=0") {
                findings.append(OpenCoreFinding(
                    severity: .warn,
                    keyPath: "NVRAM.Add.\(nvramBootGUID).boot-args[\(item.key)]",
                    message: "\(item.label) disabled (\(item.key)=0)"
                ))
            }
        }
        if argSet.contains("garnet-aux=0") {
            findings.append(OpenCoreFinding(
                severity: .warn,
                keyPath: "NVRAM.Add.\(nvramBootGUID).boot-args[garnet-aux]",
                message: "GarnetAccel auxiliary driver disabled (garnet-aux=0)"
            ))
        }
        for tok in argTokens where tok.hasPrefix("garnet-stage=") && tok != "garnet-stage=17" && tok != "garnet-stage=0" {
            findings.append(OpenCoreFinding(
                severity: .warn,
                keyPath: "NVRAM.Add.\(nvramBootGUID).boot-args[garnet-stage]",
                message: "full bring-up ladder capped (\(tok))"
            ))
        }

        if let retiredAppsAll = argTokens.first(where: { $0 == "garnet-apps-all" || $0.hasPrefix("garnet-apps-all=") }) {
            findings.append(OpenCoreFinding(
                severity: .warn,
                keyPath: "NVRAM.Add.\(nvramBootGUID).boot-args[garnet-apps-all]",
                message: "\(retiredAppsAll) is retired (desktop apps are admitted by default); use garnet-apps-allowlist=1 for strict allow-list mode"
            ))
        }

        switch mode {
        case .full:
            if argSet.contains("garnet-full-bar=1") {
                findings.append(OpenCoreFinding(severity: .info, keyPath: "NVRAM.boot-args[garnet-full-bar]", message: "garnet-full-bar=1 is redundant (default ON)"))
            } else if argSet.contains("garnet-full-bar=0") {
                findings.append(OpenCoreFinding(severity: .warn, keyPath: "NVRAM.boot-args[garnet-full-bar]", message: "Full-BAR mapping disabled (garnet-full-bar=0)"))
            } else {
                findings.append(OpenCoreFinding(severity: .pass, keyPath: "NVRAM.boot-args[garnet-full-bar]", message: "Full-BAR defaults ON without garnet-full-bar boot-arg"))
            }
            if argSet.contains("npci=0x2000") || argSet.contains("npci=0x3000") {
                findings.append(OpenCoreFinding(severity: .error, keyPath: "NVRAM.boot-args[npci]", message: "Remove npci=0x2000/0x3000 in Full-BAR (8/16/32 GiB) mode (forces PCI resources below 4 GiB)"))
            }
            if argSet.contains("garnet-rebar-compat=0") {
                findings.append(OpenCoreFinding(severity: .error, keyPath: "NVRAM.boot-args[garnet-rebar-compat]", message: "Remove kill-switch garnet-rebar-compat=0 for normal Full-BAR (8/16/32 GiB) operation"))
            }
        case .modeSmall:
            if argSet.contains("garnet-full-bar=1") {
                findings.append(OpenCoreFinding(severity: .error, keyPath: "NVRAM.boot-args[garnet-full-bar]", message: "256 MiB Small-BAR mode must NOT carry garnet-full-bar=1"))
            } else {
                findings.append(OpenCoreFinding(severity: .pass, keyPath: "NVRAM.boot-args[garnet-full-bar]", message: "garnet-full-bar absent or =0 (valid for Small-BAR; only add npci=0x2000 if BIOS Above 4G Decoding is unavailable)"))
            }
            if argSet.contains("npci=0x2000") || argSet.contains("npci=0x3000") {
                findings.append(OpenCoreFinding(severity: .warn, keyPath: "NVRAM.boot-args[npci]", message: "npci=0x2000/0x3000 is set; keep only on boards without BIOS Above 4G Decoding (it can hang modern Above 4G boards)"))
            }
        }

        // csr-active-config policy depends on installMode:
        //  - auxkc: requires 0x0003 (LE <03000000>, SSV sealed); extra user bits preserved.
        //  - bootkc: allows full SIP 0x0000 (LE <00000000>) with zero relaxed bits.
        if installMode == .bootkc {
            if let csrVal = decodeCSRConfig(nvramAdd["csr-active-config"] as? Data) {
                if csrVal == 0 {
                    findings.append(OpenCoreFinding(
                        severity: .pass,
                        keyPath: "NVRAM.Add.\(nvramBootGUID).csr-active-config",
                        message: "csr-active-config = 0x0000 (Full SIP ON, SSV sealed — BootKC mode)"
                    ))
                } else {
                    findings.append(OpenCoreFinding(
                        severity: .pass,
                        keyPath: "NVRAM.Add.\(nvramBootGUID).csr-active-config",
                        message: String(format: "csr-active-config = 0x%04X (accepted in BootKC mode; can be tightened to <00000000> for Full SIP ON)", csrVal)
                    ))
                }
            } else {
                findings.append(OpenCoreFinding(
                    severity: .error,
                    keyPath: "NVRAM.Add.\(nvramBootGUID).csr-active-config",
                    message: "csr-active-config must be 4-byte Data (e.g. <00000000> for Full SIP ON in BootKC mode)"
                ))
            }
            if argSet.contains("garnet-bootkc=0") {
                findings.append(OpenCoreFinding(
                    severity: .warn,
                    keyPath: "NVRAM.boot-args[garnet-bootkc]",
                    message: "garnet-bootkc=0 disables BootKC late-binding"
                ))
            }
        } else if let csrVal = decodeCSRConfig(nvramAdd["csr-active-config"] as? Data),
                  (csrVal & requiredCSRMask) == requiredCSRMask {
            let ssvLabel = (csrVal & unauthenticatedRootCSRBit) == 0 ? "SSV sealed" : "SSV unauthenticated"
            findings.append(OpenCoreFinding(
                severity: .pass,
                keyPath: "NVRAM.Add.\(nvramBootGUID).csr-active-config",
                message: String(format: "csr-active-config = 0x%04X (includes required 0x0003 bits; %@)", csrVal, ssvLabel)
            ))
            if (csrVal & unauthenticatedRootCSRBit) != 0 {
                findings.append(OpenCoreFinding(
                    severity: .info,
                    keyPath: "NVRAM.Add.\(nvramBootGUID).csr-active-config[ssv]",
                    message: "Bit 0x0800 (CSR_ALLOW_UNAUTHENTICATED_ROOT) is no longer required by Garnet; clearing it to <03000000> (0x0003) restores sealed Authenticated Root (SSV)."
                ))
            }
        } else {
            findings.append(OpenCoreFinding(
                severity: .error,
                keyPath: "NVRAM.Add.\(nvramBootGUID).csr-active-config",
                message: "csr-active-config must be 4-byte Data with bits 0x0003 set (e.g. <03000000> for SSV-sealed AuxKC)"
            ))
        }

        let nvramDelete = (((root["NVRAM"] as? [String: Any])?["Delete"] as? [String: Any])?[nvramBootGUID] as? [String]) ?? []
        let delSet = Set(nvramDelete)
        if delSet.contains("boot-args") && delSet.contains("csr-active-config") {
            findings.append(OpenCoreFinding(severity: .pass, keyPath: "NVRAM.Delete.\(nvramBootGUID)", message: "NVRAM.Delete resets boot-args & csr-active-config"))
        } else {
            findings.append(OpenCoreFinding(severity: .error, keyPath: "NVRAM.Delete.\(nvramBootGUID)", message: "NVRAM.Delete.\(nvramBootGUID) must contain both 'boot-args' and 'csr-active-config'"))
        }

        // 3. Misc -> Security -> SecureBootModel (preserved as configured) & Misc -> Tools (GarnetRecover.efi if present)
        let miscDict = (root["Misc"] as? [String: Any]) ?? [:]
        let secModel = ((miscDict["Security"] as? [String: Any])?["SecureBootModel"] as? String) ?? ""
        findings.append(OpenCoreFinding(
            severity: .pass,
            keyPath: "Misc.Security.SecureBootModel",
            message: secModel.isEmpty ? "SecureBootModel unset (preserved)" : "SecureBootModel = '\(secModel)' (preserved)"
        ))

        let miscTools = (miscDict["Tools"] as? [[String: Any]]) ?? []
        if let recTool = miscTools.first(where: { ((($0["Path"] as? String) ?? "") as NSString).lastPathComponent == recoverToolFilename }) {
            let enabled = (recTool["Enabled"] as? Bool) ?? false
            let path = (recTool["Path"] as? String) ?? ""
            if enabled && path == recoverToolFilename {
                findings.append(OpenCoreFinding(
                    severity: .pass,
                    keyPath: "Misc.Tools[\(recoverToolFilename)]",
                    message: "\(recoverToolFilename) enabled in OpenCore Picker"
                ))
            } else if enabled {
                findings.append(OpenCoreFinding(
                    severity: .error,
                    keyPath: "Misc.Tools[\(recoverToolFilename)]",
                    message: "\(recoverToolFilename) must use Path = '\(recoverToolFilename)' (got '\(path)')"
                ))
            }
        }

        // 4. Booter / UEFI / Kernel BAR Quirks
        let booterQuirks = ((root["Booter"] as? [String: Any])?["Quirks"] as? [String: Any]) ?? [:]
        let uefiDict = (root["UEFI"] as? [String: Any]) ?? [:]
        let uefiQuirks = (uefiDict["Quirks"] as? [String: Any]) ?? [:]
        let kernelQuirks = ((root["Kernel"] as? [String: Any])?["Quirks"] as? [String: Any]) ?? [:]

        let resizeApple = (booterQuirks["ResizeAppleGpuBars"] as? Int) ?? 0
        let resizeUefi = uefiQuirks["ResizeGpuBars"] as? Int
        let incPciBar = (kernelQuirks["IncreasePciBarSize"] as? Bool) ?? false

        let wantResize = (mode == .full) ? -1 : 0
        if resizeApple == wantResize {
            findings.append(OpenCoreFinding(severity: .pass, keyPath: "Booter.Quirks.ResizeAppleGpuBars", message: "ResizeAppleGpuBars = \(wantResize)"))
        } else {
            findings.append(OpenCoreFinding(severity: .error, keyPath: "Booter.Quirks.ResizeAppleGpuBars", message: "Expected ResizeAppleGpuBars = \(wantResize), found \(resizeApple)"))
        }

        switch mode {
        case .full:
            let effectiveUefi = resizeUefi ?? 0
            if effectiveUefi == -1 {
                findings.append(OpenCoreFinding(severity: .pass, keyPath: "UEFI.Quirks.ResizeGpuBars", message: "ResizeGpuBars = -1"))
            } else {
                findings.append(OpenCoreFinding(severity: .error, keyPath: "UEFI.Quirks.ResizeGpuBars", message: "Expected ResizeGpuBars = -1, found \(effectiveUefi)"))
            }
        case .modeSmall:
            let desc = resizeUefi.map(String.init) ?? "unset"
            findings.append(OpenCoreFinding(severity: .pass, keyPath: "UEFI.Quirks.ResizeGpuBars", message: "ResizeGpuBars = \(desc) (left untouched to preserve Windows/Linux dual-boot ReBAR; macOS uses ResizeAppleGpuBars = 0)"))
        }

        if incPciBar {
            findings.append(OpenCoreFinding(severity: .error, keyPath: "Kernel.Quirks.IncreasePciBarSize", message: "IncreasePciBarSize must be false (1 GiB cap bug if true)"))
        } else {
            findings.append(OpenCoreFinding(severity: .pass, keyPath: "Kernel.Quirks.IncreasePciBarSize", message: "IncreasePciBarSize = false"))
        }

        // 5. UEFI -> Output -> Resolution (GOP boot resolution lock warning)
        let uefiOutput = (uefiDict["Output"] as? [String: Any]) ?? [:]
        if let rawResolution = uefiOutput["Resolution"] as? String {
            let resolution = rawResolution.trimmingCharacters(in: .whitespacesAndNewlines)
            if resolution.caseInsensitiveCompare("Max") == .orderedSame {
                findings.append(OpenCoreFinding(severity: .pass, keyPath: "UEFI.Output.Resolution", message: "UEFI.Output.Resolution = Max"))
            } else {
                findings.append(OpenCoreFinding(
                    severity: .warn,
                    keyPath: "UEFI.Output.Resolution",
                    message: "UEFI.Output.Resolution is '\(resolution)' instead of 'Max'; Garnet locks primary display size to the UEFI GOP boot mode — set Resolution = 'Max' for native panel resolution"
                ))
            }
        } else {
            findings.append(OpenCoreFinding(
                severity: .warn,
                keyPath: "UEFI.Output.Resolution",
                message: "UEFI.Output.Resolution is missing; Garnet locks primary display size to the UEFI GOP boot mode — set Resolution = 'Max' for native panel resolution"
            ))
        }

        let errCnt = findings.filter { $0.severity == .error }.count
        let warnCnt = findings.filter { $0.severity == .warn }.count
        return OpenCoreReport(
            configPath: configURL.path,
            mode: mode,
            amfiMode: amfiMode,
            installMode: installMode,
            valid: errCnt == 0,
            errorCount: errCnt,
            warnCount: warnCnt,
            findings: findings,
            readOnlyVerified: true
        )
    }

    public static let vaultFilename = "vault.plist"

    static func isVaulted(ocDir: URL) -> Bool {
        var st = stat()
        return lstat(ocDir.appendingPathComponent(vaultFilename).path, &st) == 0
    }

    /// OpenCore verifies every file against vault.plist whenever that file exists, whatever
    /// Misc -> Security -> Vault says, so changing anything under EFI/OC would stop the boot,
    /// GarnetRecover.efi included. Every ESP write calls this first.
    static func rejectIfVaulted(ocDir: URL) throws {
        guard isVaulted(ocDir: ocDir) else { return }
        throw OpenCoreConfigureError.failed(
            "\(ocDir.appendingPathComponent(vaultFilename).path) exists, so this OpenCore is vaulted and any change under EFI/OC would stop it from booting. Nothing was changed. Either turn the vault off (Misc -> Security -> Vault = Optional, then remove vault.plist and vault.sig) and retry, or retry that way and afterwards generate and sign the vault again."
        )
    }

    /// Resolve a user-selected EFI/OC directory or config.plist file without touching symlinks.
    public static func resolveConfigURL(from targetURL: URL) throws -> URL {
        let std = targetURL.standardizedFileURL
        try rejectSymlink(at: std)

        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: std.path, isDirectory: &isDir) else {
            throw OpenCoreConfigureError.failed("Path does not exist: \(std.path)")
        }

        let configURL: URL
        if isDir.boolValue {
            let candidates = [
                std.appendingPathComponent("config.plist"),
                std.appendingPathComponent("OC/config.plist"),
                std.appendingPathComponent("EFI/OC/config.plist")
            ]
            guard let found = candidates.first(where: { candidate in
                var subIsDir: ObjCBool = false
                return FileManager.default.fileExists(atPath: candidate.path, isDirectory: &subIsDir) && !subIsDir.boolValue
            }) else {
                throw OpenCoreConfigureError.failed("Could not find config.plist, OC/config.plist, or EFI/OC/config.plist under \(std.path)")
            }
            configURL = found
        } else {
            configURL = std
        }

        try rejectSymlink(at: configURL)
        return configURL
    }

    /// Back up config.plist (including one-time pre-Garnet baseline), deploy optional OpenCore artifacts,
    /// apply Garnet OpenCore settings, and verify.
    public static func configure(
        targetURL: URL,
        mode: OpenCoreMode,
        amfiMode: OpenCoreAMFIMode? = nil,
        payloadURL: URL?,
        powerOptions: PowerFeatureOptions = PowerFeatureOptions(),
        sealSSV: Bool = false,
        installMode: OpenCoreInstallMode = .auxkc,
        keepFsSipUnlockedForInstall: Bool = false,
        espAvailableCapacityOverrideBytes: Int64? = nil,
        expectedRootAnchor: GarnetPinnedRootAnchor? = GarnetBuildTrustAnchor.pinnedRoot,
        signerChainVerifier: ((URL, GarnetPinnedRootAnchor) throws -> Void)? = nil,
        recoverEFISignerVerifier: ((URL, URL, GarnetPinnedRootAnchor) throws -> Void)? = nil,
        commandRunner: CommandRunning = ProcessCommandRunner(),
        env: HostEnvironment? = nil,
        payloadIsPrivateCopy: Bool = false
    ) throws -> OpenCoreConfigureResult {
        if let payloadURL, !payloadIsPrivateCopy {
            return try PayloadSnapshot.with(payloadURL, env: env ?? HostEnvironment()) {
                try configure(
                    targetURL: targetURL, mode: mode, amfiMode: amfiMode, payloadURL: $0, powerOptions: powerOptions,
                    sealSSV: sealSSV, installMode: installMode, keepFsSipUnlockedForInstall: keepFsSipUnlockedForInstall,
                    espAvailableCapacityOverrideBytes: espAvailableCapacityOverrideBytes,
                    expectedRootAnchor: expectedRootAnchor, signerChainVerifier: signerChainVerifier,
                    recoverEFISignerVerifier: recoverEFISignerVerifier, commandRunner: commandRunner, env: env,
                    payloadIsPrivateCopy: true
                )
            }
        }
        let fm = FileManager.default
        let configURL = try resolveConfigURL(from: targetURL)
        let ocDir = configURL.deletingLastPathComponent()
        try rejectIfVaulted(ocDir: ocDir)
        let kextsDir = ocDir.appendingPathComponent("Kexts")
        let toolsDir = ocDir.appendingPathComponent("Tools")
        try rejectSymlink(at: kextsDir)
        try rejectSymlink(at: toolsDir)

        let rawData = try Data(contentsOf: configURL)
        let plistAny = try PropertyListSerialization.propertyList(from: rawData, options: [], format: nil)
        guard var root = plistAny as? [String: Any] else {
            throw OpenCoreConfigureError.failed("Root object of \(configURL.path) must be a dictionary")
        }

        if mode == .full && payloadURL == nil {
            throw OpenCoreConfigureError.failed("Full-BAR (8/16/32 GiB) mode requires a valid payload to copy GarnetPCIBarCompat.kext")
        }
        if installMode == .bootkc && payloadURL == nil {
            throw OpenCoreConfigureError.failed("Full SIP BootKC mode requires a valid payload containing late-binding Garnet.kext and GarnetAccel.kext")
        }

        // In BootKC mode, verify late-binding kexts BEFORE mutating config.plist or EFI.
        var bootKCGarnetSrc: URL?
        var bootKCHdauSrc: URL?
        var bootKCAccelSrc: URL?
        if installMode == .bootkc, let payloadURL {
            let optBootKC = payloadURL.appendingPathComponent("optional/bootkc")
            let candGarnet = isRegularDir(at: optBootKC.appendingPathComponent("Garnet.kext"))
                ? optBootKC.appendingPathComponent("Garnet.kext")
                : payloadURL.appendingPathComponent("Garnet.kext")
            let candHdau = isRegularDir(at: optBootKC.appendingPathComponent("GarnetHDAU.kext"))
                ? optBootKC.appendingPathComponent("GarnetHDAU.kext")
                : payloadURL.appendingPathComponent("GarnetHDAU.kext")
            let candAccel = isRegularDir(at: optBootKC.appendingPathComponent("GarnetAccel.kext"))
                ? optBootKC.appendingPathComponent("GarnetAccel.kext")
                : payloadURL.appendingPathComponent("GarnetAccel.kext")
            try verifyBootKCLateBindKext(at: candGarnet, expectedBundleID: SystemDiskInstaller.garnetBundleID, expectedExecutable: "Garnet")
            try verifyBootKCLateBindKext(at: candHdau, expectedBundleID: "org.garnet.hdau", expectedExecutable: "GarnetHDAU")
            try verifyBootKCLateBindKext(at: candAccel, expectedBundleID: SystemDiskInstaller.accelBundleID, expectedExecutable: "GarnetAccel")
            bootKCGarnetSrc = candGarnet
            bootKCHdauSrc = candHdau
            bootKCAccelSrc = candAccel
        }

        // Optional SMCGarnetGPU.kext in payload: verify before mutating config.plist or EFI.
        var smcGarnetSrc: URL?
        if let payloadURL {
            let candSMC = payloadURL.appendingPathComponent("optional/SMCGarnetGPU.kext")
            var st = stat()
            if lstat(candSMC.path, &st) == 0 {
                try verifySMCGarnetKext(at: candSMC)
                smcGarnetSrc = candSMC
            }
        }
        let smcInEFI = kextsDir.appendingPathComponent("SMCGarnetGPU.kext")
        try rejectSymlink(at: smcInEFI)
        let hasSMCInEFI = isRegularDir(at: smcInEFI)

        let liluInEFI = kextsDir.appendingPathComponent("Lilu.kext")
        let amfiAnchorInEFI = kextsDir.appendingPathComponent("AMFIAnchor.kext")
        let injectorInEFI = kextsDir.appendingPathComponent("GarnetAnchorInjector.kext")
        let amfiAnchorInPayload = payloadURL?.appendingPathComponent("optional/AMFIAnchor.kext")
        let injectorInPayload = payloadURL?.appendingPathComponent("optional/GarnetAnchorInjector.kext")
        let recoverInPayload = payloadURL?.appendingPathComponent("optional/\(recoverToolFilename)")

        let hasLiluInEFI = isRegularDir(at: liluInEFI)
        let liluVersion = hasLiluInEFI ? readLiluVersion(inKextsDir: kextsDir) : nil
        let virtualSMCVersion = readKextVersion(named: "VirtualSMC.kext", inKextsDir: kextsDir)
        let hasValidLiluInEFI = (liluVersion?.meetsMinimumForAMFIAnchor == true)
        var smcVersionWarnings: [String] = []
        if let lv = liluVersion, !lv.meetsMinimumForAMFIAnchor {
            smcVersionWarnings.append("Lilu.kext \(lv.rawVersion) < \(minimumLiluVersionForAMFIAnchor)")
        }
        if let vv = virtualSMCVersion, !vv.meetsMinimumForSMCGarnetVirtualSMC {
            smcVersionWarnings.append("VirtualSMC.kext \(vv.rawVersion) < \(minimumVirtualSMCVersionForSMCGarnet)")
        }
        let smcDepsMeetMinimum = smcVersionWarnings.isEmpty
        let hasAmfiInPayload = amfiAnchorInPayload.map { isRegularDir(at: $0) } ?? false
        let hasAmfiInEFI = isRegularDir(at: amfiAnchorInEFI)
        let hasInjectorInPayload = injectorInPayload.map { isRegularDir(at: $0) } ?? false
        let hasInjectorInEFI = isRegularDir(at: injectorInEFI)

        if installMode == .bootkc && amfiMode == .legacy {
            throw OpenCoreConfigureError.failed(
                "Full SIP BootKC (0x00000000) does not support Legacy (amfi=0x80); use AMFIAnchor mode with a CA-signed payload (GarnetAnchorInjector.kext), AMFIAnchor.kext, and Lilu.kext >= \(minimumLiluVersionForAMFIAnchor)."
            )
        }

        let resolvedAmfiMode: OpenCoreAMFIMode
        if let explicit = amfiMode {
            resolvedAmfiMode = explicit
        } else if installMode == .bootkc {
            resolvedAmfiMode = .anchor
        } else if hasInjectorInPayload && hasValidLiluInEFI && (hasAmfiInPayload || hasAmfiInEFI) {
            resolvedAmfiMode = .anchor
        } else {
            resolvedAmfiMode = .legacy
        }

        // Fail closed before mutating config.plist or EFI if AMFIAnchor dependencies are missing or incompatible.
        if resolvedAmfiMode == .anchor {
            let legacyFallbackHint = (installMode == .bootkc) ? "." : " or use --amfi legacy."
            guard hasLiluInEFI else {
                throw OpenCoreConfigureError.failed(
                    "AMFIAnchor mode requires user-installed Lilu.kext (\(minimumLiluVersionForAMFIAnchor)+) in \(kextsDir.path). Place Lilu.kext there\(legacyFallbackHint)"
                )
            }
            guard let ver = liluVersion else {
                throw OpenCoreConfigureError.failed(
                    "Lilu.kext in \(kextsDir.path) is missing a readable CFBundleShortVersionString in Contents/Info.plist; Lilu.kext >= \(minimumLiluVersionForAMFIAnchor) is required for AMFIAnchor\(installMode == .bootkc ? "." : " (or use --amfi legacy).")"
                )
            }
            guard ver.meetsMinimumForAMFIAnchor else {
                throw OpenCoreConfigureError.failed(
                    "AMFIAnchor mode requires Lilu.kext >= \(minimumLiluVersionForAMFIAnchor) in \(kextsDir.path) (found \(ver.rawVersion)). Update Lilu.kext\(legacyFallbackHint)"
                )
            }
            guard hasAmfiInPayload || hasAmfiInEFI else {
                throw OpenCoreConfigureError.failed(
                    "AMFIAnchor mode requires AMFIAnchor.kext in \(kextsDir.path) (or bundled in payload). Place AMFIAnchor.kext there\(legacyFallbackHint)"
                )
            }
            if payloadURL != nil {
                guard hasInjectorInPayload else {
                    throw OpenCoreConfigureError.failed(
                        "AMFIAnchor mode with a payload requires optional/GarnetAnchorInjector.kext in the payload (built with GARNET_SIGN_CA_DIR) to prevent reusing a stale CA trust anchor from \(kextsDir.path)."
                    )
                }
            } else {
                guard hasInjectorInEFI else {
                    throw OpenCoreConfigureError.failed(
                        "AMFIAnchor mode requires GarnetAnchorInjector.kext in payload (built with GARNET_SIGN_CA_DIR) or in \(kextsDir.path)."
                    )
                }
            }
        }

        let wasAlreadyGarnetConfigured = looksAlreadyGarnetConfigured(root)
        let willInstallRecover: Bool
        if let recSrc = recoverInPayload, fm.fileExists(atPath: recSrc.path) {
            willInstallRecover = true
            applyRecoveryToolEntry(to: &root)
        } else {
            willInstallRecover = false
        }

        let willStageSMCGarnet = applyKernelSettings(
            to: &root,
            mode: mode,
            amfiMode: resolvedAmfiMode,
            installMode: installMode,
            smcGarnetAvailableInPayload: smcGarnetSrc != nil,
            smcGarnetPresentOnESP: hasSMCInEFI,
            smcDepsMeetMinimum: smcDepsMeetMinimum
        )
        root[configuredMarkerKey] = "Configured by Garnet"
        applyQuirks(to: &root, mode: mode)
        applySecurityAndNVRAM(
            to: &root,
            mode: mode,
            amfiMode: resolvedAmfiMode,
            powerOptions: powerOptions,
            sealSSV: sealSSV,
            installMode: installMode,
            keepFsSipUnlockedForInstall: keepFsSipUnlockedForInstall
        )

        // Validate the serialized plist BEFORE mutating EFI/OC/{Kexts,Tools} or config.plist.
        let newData = try PropertyListSerialization.data(fromPropertyList: root, format: .xml, options: 0)
        let preValTmpURL = fm.temporaryDirectory.appendingPathComponent("garnet-oc-preval-\(UUID().uuidString).plist")
        defer { try? fm.removeItem(at: preValTmpURL) }
        try newData.write(to: preValTmpURL, options: .atomic)
        let preReport = try validate(configURL: preValTmpURL, mode: mode, amfiMode: resolvedAmfiMode, installMode: installMode)
        guard preReport.valid else {
            let issues = preReport.findings.filter { $0.severity == .error }.map { "\($0.keyPath): \($0.message)" }.joined(separator: "; ")
            throw OpenCoreConfigureError.failed("Pre-write validation failed (ESP untouched): \(issues)")
        }

        // Preflight ESP free space (exact net delta + 4 MiB FAT32/backup margin) BEFORE creating
        // backups or mutating EFI/OC/{Kexts,Tools,config.plist}.
        let baselineURL = ocDir.appendingPathComponent(baselineBackupFilename)
        try rejectSymlink(at: baselineURL)
        // A config without Garnet entries is the user's own current config, so it replaces
        // any older baseline; a configured install keeps the baseline it already has.
        let oldBaselineData: Data? = fm.fileExists(atPath: baselineURL.path) ? try Data(contentsOf: baselineURL) : nil
        let newBaselineData: Data? = wasAlreadyGarnetConfigured ? nil : (sanitizeBaselinePlistData(rawData) ?? rawData)
        let willWriteBaseline = newBaselineData != nil && newBaselineData != oldBaselineData
        let willArchiveBaseline = willWriteBaseline && oldBaselineData != nil
        var espArtifactPairs: [(source: URL?, destination: URL?)] = []
        if mode == .full, let payloadURL {
            espArtifactPairs.append((
                payloadURL.appendingPathComponent("optional/GarnetPCIBarCompat.kext"),
                kextsDir.appendingPathComponent("GarnetPCIBarCompat.kext")
            ))
        }
        if willInstallRecover, let recSrc = recoverInPayload {
            espArtifactPairs.append((recSrc, toolsDir.appendingPathComponent(recoverToolFilename)))
        }
        if resolvedAmfiMode == .anchor, let payloadURL {
            espArtifactPairs.append((
                payloadURL.appendingPathComponent("optional/GarnetAnchorInjector.kext"),
                injectorInEFI
            ))
            if hasAmfiInPayload {
                espArtifactPairs.append((
                    payloadURL.appendingPathComponent("optional/AMFIAnchor.kext"),
                    amfiAnchorInEFI
                ))
            }
        }
        if installMode == .bootkc, let gSrc = bootKCGarnetSrc, let hSrc = bootKCHdauSrc, let aSrc = bootKCAccelSrc {
            espArtifactPairs.append((gSrc, kextsDir.appendingPathComponent("Garnet.kext")))
            espArtifactPairs.append((hSrc, kextsDir.appendingPathComponent("GarnetHDAU.kext")))
            espArtifactPairs.append((aSrc, kextsDir.appendingPathComponent("GarnetAccel.kext")))
        }
        if willStageSMCGarnet, let smcSrc = smcGarnetSrc {
            espArtifactPairs.append((smcSrc, smcInEFI))
        }
        let configGrowthBytes = max(Int64(0), Int64(newData.count) - Int64(rawData.count))
        let configBackupBytes = Int64(rawData.count) + (willWriteBaseline ? Int64(rawData.count) : Int64(0))
            + (willArchiveBaseline ? Int64(oldBaselineData?.count ?? 0) : Int64(0))
        _ = try checkESPFreeSpace(
            volumeURL: ocDir,
            artifactPairs: espArtifactPairs,
            extraWrittenBytes: configBackupBytes + configGrowthBytes,
            availableCapacityOverrideBytes: espAvailableCapacityOverrideBytes
        )

        let backupURL = try writeTimestampedBackup(rawData: rawData, nextTo: configURL, label: "garnet-backup")
        var baselineRecordedPath: String?
        if willWriteBaseline, let newBaselineData {
            // Copy the old baseline aside first, then replace it in place, so a baseline
            // exists at every step.
            if let oldBaselineData {
                let archived = try writeTimestampedCopy(oldBaselineData, to: ocDir, baseName: baselineBackupFilename)
                pruneArchivedBaselines(in: ocDir, keeping: archived)
            }
            try newBaselineData.write(to: baselineURL, options: .atomic)
            baselineRecordedPath = baselineURL.path
        } else if let oldBaselineData {
            if let sanitizedBaseline = sanitizeBaselinePlistData(oldBaselineData) {
                try sanitizedBaseline.write(to: baselineURL, options: .atomic)
            }
            baselineRecordedPath = baselineURL.path
        }

        // Snapshot any EFI/OC/{Kexts,Tools} items we are about to mutate so we can roll back atomically on error.
        let stageBackupDir = fm.temporaryDirectory.appendingPathComponent("garnet-oc-rollback-\(UUID().uuidString)")
        try fm.createDirectory(at: stageBackupDir, withIntermediateDirectories: true)
        var keepStageBackupDir = false
        defer {
            if !keepStageBackupDir {
                try? fm.removeItem(at: stageBackupDir)
            }
        }
        var efiJournal: [(target: URL, backup: URL?)] = []
        func recordEFIArtifact(_ target: URL) throws {
            try rejectSymlink(at: target)
            if fm.fileExists(atPath: target.path) {
                let bak = stageBackupDir.appendingPathComponent("\(efiJournal.count)-\(target.lastPathComponent)")
                try fm.copyItem(at: target, to: bak)
                efiJournal.append((target, bak))
            } else {
                efiJournal.append((target, nil))
            }
        }
        func rollbackEFIArtifacts() -> [String] {
            var failures: [String] = []
            for item in efiJournal.reversed() {
                if fm.fileExists(atPath: item.target.path) {
                    do {
                        try fm.removeItem(at: item.target)
                    } catch {
                        failures.append("remove \(item.target.path): \(error.localizedDescription)")
                        continue
                    }
                }
                if let bak = item.backup {
                    do {
                        try fm.createDirectory(at: item.target.deletingLastPathComponent(), withIntermediateDirectories: true)
                        try fm.copyItem(at: bak, to: item.target)
                    } catch {
                        failures.append("restore \(item.target.path): \(error.localizedDescription)")
                    }
                }
            }
            do {
                try rawData.write(to: configURL, options: .atomic)
            } catch {
                failures.append("restore \(configURL.path): \(error.localizedDescription)")
            }
            if !failures.isEmpty {
                keepStageBackupDir = true
            }
            return failures
        }

        var kextInstalledPath: String?
        var recoverInstalledPath: String?
        var anchorInjectorInstalledPath: String?
        var amfiAnchorInstalledPath: String?
        var bootKCGarnetInstalledPath: String?
        var bootKCHdauInstalledPath: String?
        var bootKCAccelInstalledPath: String?
        var smcGarnetInstalledPath: String?
        let report: OpenCoreReport

        do {
            if mode == .full, let payloadURL {
                if let pinned = expectedRootAnchor {
                    let pciCompatSrc = payloadURL.appendingPathComponent("optional/GarnetPCIBarCompat.kext")
                    try PayloadVerifier.verifySignedBundle(
                        at: pciCompatSrc,
                        runner: commandRunner,
                        expectedRootAnchor: pinned,
                        signerChainVerifier: signerChainVerifier
                    )
                }
                try recordEFIArtifact(kextsDir.appendingPathComponent("GarnetPCIBarCompat.kext"))
                let dst = try SystemDiskInstaller.exportPCIBarCompat(fromPayload: payloadURL, toDestination: kextsDir)
                kextInstalledPath = dst.path
            }

            if willInstallRecover, let payloadURL {
                let dst = try SystemDiskInstaller.exportRecoverEFI(
                    fromPayload: payloadURL,
                    toDestination: toolsDir,
                    expectedRootAnchor: expectedRootAnchor,
                    recoverEFISignerVerifier: recoverEFISignerVerifier
                )
                recoverInstalledPath = dst.path
            }

            if resolvedAmfiMode == .anchor {
                if let payloadURL {
                    // Always refresh GarnetAnchorInjector.kext from payload so a stale EFI CA SKID is never reused.
                    try recordEFIArtifact(kextsDir.appendingPathComponent("GarnetAnchorInjector.kext"))
                    let dst = try SystemDiskInstaller.exportAnchorInjector(
                        fromPayload: payloadURL,
                        toDestination: kextsDir,
                        expectedRootAnchor: expectedRootAnchor
                    )
                    anchorInjectorInstalledPath = dst.path
                } else {
                    anchorInjectorInstalledPath = injectorInEFI.path
                }
                if let payloadURL, hasAmfiInPayload {
                    let amfiSrc = payloadURL.appendingPathComponent("optional/AMFIAnchor.kext")
                    try PayloadVerifier.verifyAMFIAnchorBundle(at: amfiSrc)
                    if let pinned = expectedRootAnchor {
                        try PayloadVerifier.verifySHA256Entry(
                            relativePath: "optional/AMFIAnchor.kext/Contents/Info.plist",
                            in: payloadURL
                        )
                        try PayloadVerifier.verifySHA256Entry(
                            relativePath: "optional/AMFIAnchor.kext/Contents/MacOS/AMFIAnchor",
                            in: payloadURL
                        )
                        try PayloadVerifier.verifySignedBundle(
                            at: amfiSrc,
                            runner: commandRunner,
                            expectedRootAnchor: pinned,
                            signerChainVerifier: signerChainVerifier
                        )
                    }
                    try recordEFIArtifact(kextsDir.appendingPathComponent("AMFIAnchor.kext"))
                    if let dst = try SystemDiskInstaller.exportAMFIAnchor(
                        fromPayload: payloadURL,
                        toDestination: kextsDir,
                        runner: commandRunner,
                        expectedRootAnchor: expectedRootAnchor,
                        signerChainVerifier: signerChainVerifier
                    ) {
                        amfiAnchorInstalledPath = dst.path
                    }
                } else {
                    amfiAnchorInstalledPath = amfiAnchorInEFI.path
                }
            }

            if installMode == .bootkc, let gSrc = bootKCGarnetSrc, let hSrc = bootKCHdauSrc, let aSrc = bootKCAccelSrc {
                if let pinned = expectedRootAnchor {
                    for srcKext in [gSrc, hSrc, aSrc] {
                        try PayloadVerifier.verifySignedBundle(
                            at: srcKext,
                            runner: commandRunner,
                            expectedRootAnchor: pinned,
                            signerChainVerifier: signerChainVerifier
                        )
                    }
                }
                try fm.createDirectory(at: kextsDir, withIntermediateDirectories: true)
                let gDst = kextsDir.appendingPathComponent("Garnet.kext")
                let hDst = kextsDir.appendingPathComponent("GarnetHDAU.kext")
                let aDst = kextsDir.appendingPathComponent("GarnetAccel.kext")
                try recordEFIArtifact(gDst)
                try recordEFIArtifact(hDst)
                try recordEFIArtifact(aDst)
                if fm.fileExists(atPath: gDst.path) { try fm.removeItem(at: gDst) }
                try fm.copyItem(at: gSrc, to: gDst)
                SystemDiskInstaller.stripQuarantineXattr(at: gDst)
                if fm.fileExists(atPath: hDst.path) { try fm.removeItem(at: hDst) }
                try fm.copyItem(at: hSrc, to: hDst)
                SystemDiskInstaller.stripQuarantineXattr(at: hDst)
                if fm.fileExists(atPath: aDst.path) { try fm.removeItem(at: aDst) }
                try fm.copyItem(at: aSrc, to: aDst)
                SystemDiskInstaller.stripQuarantineXattr(at: aDst)
                bootKCGarnetInstalledPath = gDst.path
                bootKCHdauInstalledPath = hDst.path
                bootKCAccelInstalledPath = aDst.path
            } else if installMode == .auxkc {
                // Switching BootKC -> AuxKC: remove orphaned verified BootKC kext bundles from EFI/OC/Kexts/.
                for (name, bid) in [
                    ("Garnet.kext", SystemDiskInstaller.garnetBundleID),
                    ("GarnetHDAU.kext", SystemDiskInstaller.hdauBundleID),
                    ("GarnetAccel.kext", SystemDiskInstaller.accelBundleID)
                ] {
                    let kextURL = kextsDir.appendingPathComponent(name)
                    try rejectSymlink(at: kextURL)
                    if isRegularDir(at: kextURL), hasVerifiedBundleID(at: kextURL, expectedBundleIDs: [bid]) {
                        try recordEFIArtifact(kextURL)
                        try fm.removeItem(at: kextURL)
                    }
                }
            }

            if willStageSMCGarnet, let smcSrc = smcGarnetSrc {
                if let pinned = expectedRootAnchor {
                    try PayloadVerifier.verifySignedBundle(
                        at: smcSrc,
                        runner: commandRunner,
                        expectedRootAnchor: pinned,
                        signerChainVerifier: signerChainVerifier
                    )
                }
                try fm.createDirectory(at: kextsDir, withIntermediateDirectories: true)
                try recordEFIArtifact(smcInEFI)
                if fm.fileExists(atPath: smcInEFI.path) { try fm.removeItem(at: smcInEFI) }
                try fm.copyItem(at: smcSrc, to: smcInEFI)
                SystemDiskInstaller.stripQuarantineXattr(at: smcInEFI)
                smcGarnetInstalledPath = smcInEFI.path
            }

            _ = try removeRetiredLegacyESPKexts(in: kextsDir, recordArtifact: recordEFIArtifact)

            try newData.write(to: configURL, options: .atomic)
            let postReport = try validate(configURL: configURL, mode: mode, amfiMode: resolvedAmfiMode, installMode: installMode)
            guard postReport.valid else {
                let issues = postReport.findings.filter { $0.severity == .error }.map { "\($0.keyPath): \($0.message)" }.joined(separator: "; ")
                throw OpenCoreConfigureError.failed("Post-write validation failed: \(issues)")
            }
            var mergedFindings = postReport.findings
            if smcGarnetSrc != nil && !smcDepsMeetMinimum {
                mergedFindings.append(OpenCoreFinding(
                    severity: .warn,
                    keyPath: "Kernel.Add[SMCGarnetGPU]",
                    message: "SMCGarnetGPU.kext was not auto-enabled because EFI kext dependency version is below minimum (\(smcVersionWarnings.joined(separator: "; "))). Update Lilu.kext (>= \(minimumLiluVersionForAMFIAnchor)) and VirtualSMC.kext (>= \(minimumVirtualSMCVersionForSMCGarnet)) before enabling SMCGarnetGPU.kext."
                ))
            }
            if installMode == .bootkc, let env {
                let bundleState = DiagnosticsManager.inspectInstalledGPUBundleState(
                    env: env,
                    payloadURL: payloadURL,
                    installMode: .bootkc
                )
                if !bundleState.metalBundlePresent {
                    mergedFindings.append(OpenCoreFinding(
                        severity: keepFsSipUnlockedForInstall ? .info : .warn,
                        keyPath: "System.BootKC[DataVolume]",
                        message: keepFsSipUnlockedForInstall
                            ? "GarnetMetal.bundle is not installed on the system Data volume yet; FS-SIP remains unlocked (0x0002) so you can run 'sudo garnetctl install --mode bootkc' before re-locking Full SIP."
                            : "GarnetMetal.bundle is not installed on the system Data volume yet, while OpenCore is configured with Full SIP (0x00000000). Run 'sudo garnetctl install --mode bootkc' BEFORE rebooting into Full SIP, or pass --keep-fs-sip-unlocked so /Library/GPUBundles stays writable."
                    ))
                } else if payloadURL != nil && !bundleState.matchesCurrentPayload {
                    mergedFindings.append(OpenCoreFinding(
                        severity: .warn,
                        keyPath: "System.BootKC[VersionMismatch]",
                        message: "Mixed-generation warning: installed Data-volume GarnetMetal.bundle (\(bundleState.installedVersion ?? "unknown")) does not match this payload (\(bundleState.payloadVersion ?? "unknown")). Run 'sudo garnetctl install --mode bootkc'\(keepFsSipUnlockedForInstall ? "" : " before locking Full SIP (0x00000000)") so userspace Metal/Vulkan/firmware stay matched with EFI/OC/Kexts/."
                    ))
                }
                let legacyKextsPresent = ["Garnet.kext", "GarnetHDAU.kext", "GarnetAccel.kext"].filter {
                    fm.fileExists(atPath: env.url(forSystemPath: "\(SystemDiskInstaller.extensionsDir)/\($0)").path)
                }
                if !legacyKextsPresent.isEmpty {
                    mergedFindings.append(OpenCoreFinding(
                        severity: .warn,
                        keyPath: "System.BootKC[LegacyAuxKC]",
                        message: "Legacy AuxKC kext(s) still exist in /Library/Extensions (\(legacyKextsPresent.joined(separator: ", "))). Run 'sudo garnetctl install --mode bootkc' while FS-SIP is unlocked to automatically remove them and strip Garnet entries from AuxKC before re-locking Full SIP (0x00000000)."
                    ))
                }
            }
            let errCount = mergedFindings.filter { $0.severity == .error }.count
            let warnCount = mergedFindings.filter { $0.severity == .warn }.count
            report = OpenCoreReport(
                configPath: postReport.configPath,
                mode: postReport.mode,
                amfiMode: postReport.amfiMode,
                installMode: postReport.installMode,
                valid: errCount == 0,
                errorCount: errCount,
                warnCount: warnCount,
                findings: mergedFindings,
                readOnlyVerified: postReport.readOnlyVerified
            )
        } catch {
            let rollbackFailures = rollbackEFIArtifacts()
            if !rollbackFailures.isEmpty {
                throw OpenCoreConfigureError.failed(
                    "\(error) [INCOMPLETE ROLLBACK — preserved original EFI artifact backups at \(stageBackupDir.path); rollback errors: \(rollbackFailures.joined(separator: "; "))]"
                )
            }
            if let ocErr = error as? OpenCoreConfigureError {
                throw OpenCoreConfigureError.failed("\(ocErr.description) (restored original EFI files and config.plist)")
            }
            throw error
        }

        return OpenCoreConfigureResult(
            configPath: configURL.path,
            backupPath: backupURL.path,
            baselineBackupPath: baselineRecordedPath,
            kextInstalledPath: kextInstalledPath,
            recoverToolInstalledPath: recoverInstalledPath,
            anchorInjectorInstalledPath: anchorInjectorInstalledPath,
            amfiAnchorInstalledPath: amfiAnchorInstalledPath,
            bootKCGarnetInstalledPath: bootKCGarnetInstalledPath,
            bootKCHdauInstalledPath: bootKCHdauInstalledPath,
            bootKCAccelInstalledPath: bootKCAccelInstalledPath,
            smcGarnetInstalledPath: smcGarnetInstalledPath,
            mode: mode,
            amfiMode: resolvedAmfiMode,
            installMode: installMode,
            report: report
        )
    }

    /// Restore a manually mounted OpenCore config.plist from the recorded pre-Garnet baseline backup
    /// (or explicit backup), or strip Garnet-managed entries in-place. Never removes Lilu.kext or AMFIAnchor.kext.
    public static func restore(
        targetURL: URL,
        backupURL: URL? = nil,
        stripOnly: Bool = false
    ) throws -> OpenCoreRestoreResult {
        let fm = FileManager.default
        let configURL = try resolveConfigURL(from: targetURL)
        let ocDir = configURL.deletingLastPathComponent()
        try rejectIfVaulted(ocDir: ocDir)
        let kextsDir = ocDir.appendingPathComponent("Kexts")
        let toolsDir = ocDir.appendingPathComponent("Tools")
        try rejectSymlink(at: kextsDir)
        try rejectSymlink(at: toolsDir)

        let currentData = try Data(contentsOf: configURL)
        let preRestoreBackup = try writeTimestampedBackup(rawData: currentData, nextTo: configURL, label: "garnet-before-restore")

        var restoredFrom: String?
        var restoredData: Data?

        if !stripOnly {
            let candidate: URL?
            if let explicit = backupURL {
                try rejectSymlink(at: explicit)
                guard fm.fileExists(atPath: explicit.path) else {
                    throw OpenCoreConfigureError.failed("Specified backup does not exist: \(explicit.path)")
                }
                candidate = explicit
            } else {
                let baseline = ocDir.appendingPathComponent(baselineBackupFilename)
                try rejectSymlink(at: baseline)
                candidate = fm.fileExists(atPath: baseline.path) ? baseline : nil
            }

            if let srcBackup = candidate {
                let bakData = try Data(contentsOf: srcBackup)
                let obj = try PropertyListSerialization.propertyList(from: bakData, options: [], format: nil)
                guard obj is [String: Any] else {
                    throw OpenCoreConfigureError.failed("Backup plist is not a valid dictionary: \(srcBackup.path)")
                }
                restoredData = (backupURL == nil) ? (sanitizeBaselinePlistData(bakData) ?? bakData) : bakData
                restoredFrom = srcBackup.path
            }
        }
        let effectiveStripOnly = restoredData == nil

        // Find the Garnet-owned EFI items to delete before anything is written. Only verified
        // ones; Lilu.kext and AMFIAnchor.kext are never touched.
        var artifacts: [URL] = []
        for (name, bundleID) in [
            ("GarnetPCIBarCompat.kext", "org.garnet.pcibarcompat"),
            ("GarnetAnchorInjector.kext", "org.garnet.anchor-injector"),
            ("Garnet.kext", SystemDiskInstaller.garnetBundleID),
            ("GarnetHDAU.kext", "org.garnet.hdau"),
            ("GarnetAccel.kext", SystemDiskInstaller.accelBundleID),
            ("SMCGarnetGPU.kext", "org.garnet.smc")
        ] {
            let kextURL = kextsDir.appendingPathComponent(name)
            if try isVerifiedKext(at: kextURL, expectedBundleIDs: [bundleID]) {
                artifacts.append(kextURL)
            }
        }
        artifacts.append(contentsOf: try retiredLegacyESPKexts(in: kextsDir))
        let removedKextNames = Set(artifacts.map { $0.lastPathComponent.lowercased() })
        let recoverToolURL = toolsDir.appendingPathComponent(recoverToolFilename)
        try rejectSymlink(at: recoverToolURL)
        if fm.fileExists(atPath: recoverToolURL.path),
           (try? PayloadVerifier.verifyPE32PlusEFI(at: recoverToolURL)) != nil {
            artifacts.append(recoverToolURL)
        }

        var disabledKexts: [String] = []
        var remainingSecuritySettings: [String] = []
        let newData: Data
        if let restoredData {
            var format = PropertyListSerialization.PropertyListFormat.xml
            var root = try PropertyListSerialization.propertyList(from: restoredData, options: [], format: &format) as? [String: Any] ?? [:]
            disabledKexts = disableMissingKexts(in: &root, kextsDir: kextsDir, removing: removedKextNames)
            // Keep the backup byte for byte when nothing had to change.
            newData = disabledKexts.isEmpty
                ? restoredData
                : try PropertyListSerialization.data(fromPropertyList: root, format: .xml, options: 0)
        } else {
            let plistAny = try PropertyListSerialization.propertyList(from: currentData, options: [], format: nil)
            guard var root = plistAny as? [String: Any] else {
                throw OpenCoreConfigureError.failed("Root object of \(configURL.path) must be a dictionary")
            }
            stripGarnetEntries(from: &root)
            remainingSecuritySettings = relaxedSecuritySettings(in: root)
            newData = try PropertyListSerialization.data(fromPropertyList: root, format: .xml, options: 0)
        }

        // Config first, then the files it no longer refers to.
        let stageDir = fm.temporaryDirectory.appendingPathComponent("garnet-oc-restore-\(UUID().uuidString)")
        try fm.createDirectory(at: stageDir, withIntermediateDirectories: true)
        var keepStageDir = false
        defer { if !keepStageDir { try? fm.removeItem(at: stageDir) } }
        var journal: [(target: URL, backup: URL)] = []
        var removed: [String] = []
        do {
            try newData.write(to: configURL, options: .atomic)
            guard try Data(contentsOf: configURL) == newData else {
                throw OpenCoreConfigureError.failed("Restored config.plist did not read back as written")
            }
            for target in artifacts {
                let backup = stageDir.appendingPathComponent("\(journal.count)-\(target.lastPathComponent)")
                try fm.copyItem(at: target, to: backup)
                journal.append((target, backup))
                try fm.removeItem(at: target)
                removed.append(target.path)
            }
        } catch {
            var failures: [String] = []
            for item in journal.reversed() where !fm.contentsEqual(atPath: item.target.path, andPath: item.backup.path) {
                do {
                    if fm.fileExists(atPath: item.target.path) { try fm.removeItem(at: item.target) }
                    try fm.copyItem(at: item.backup, to: item.target)
                } catch {
                    failures.append("restore \(item.target.path): \(error.localizedDescription)")
                }
            }
            // The previous config needs those files, so it only goes back when they are all
            // there. Otherwise the restored config stays: it enables nothing that was deleted.
            if failures.isEmpty {
                do {
                    try currentData.write(to: configURL, options: .atomic)
                } catch {
                    failures.append("restore \(configURL.path): \(error.localizedDescription)")
                }
            }
            if failures.isEmpty {
                throw OpenCoreConfigureError.failed("\(error) (restored original EFI files and config.plist)")
            }
            keepStageDir = true
            throw OpenCoreConfigureError.failed(
                "\(error) [INCOMPLETE ROLLBACK: \(failures.joined(separator: "; ")). config.plist holds the restored backup, which does not enable the removed files; the previous config is \(preRestoreBackup.path) and EFI file copies are in \(stageDir.path)]"
            )
        }

        // The baseline has done its job: move it aside so the next configure records the
        // config the user has by then. On failure it stays and configure archives it instead.
        var archivedBaselinePath: String?
        let usedBaseline = ocDir.appendingPathComponent(baselineBackupFilename)
        if restoredFrom == usedBaseline.path {
            let archived = unusedURL(in: ocDir, baseName: "\(baselineBackupFilename).\(backupTimestamp())")
            if (try? fm.moveItem(at: usedBaseline, to: archived)) != nil {
                archivedBaselinePath = archived.path
                pruneArchivedBaselines(in: ocDir, keeping: archived)
            }
        }

        return OpenCoreRestoreResult(
            configPath: configURL.path,
            preRestoreBackupPath: preRestoreBackup.path,
            restoredFromBackupPath: restoredFrom,
            stripOnly: effectiveStripOnly,
            removedArtifacts: removed,
            archivedBaselinePath: archivedBaselinePath,
            disabledKexts: disabledKexts,
            remainingSecuritySettings: remainingSecuritySettings
        )
    }

    /// Default FAT32 cluster-rounding and config-backup headroom (4096 KiB = 4 MiB).
    public static let espSpaceMarginBytes: Int64 = 4 * 1024 * 1024

    public struct ESPSpaceCheckResult: Equatable, Sendable {
        public let availableBytes: Int64
        public let stagedBytes: Int64
        public let replacedBytes: Int64
        public let requiredBytes: Int64
        public let marginBytes: Int64

        public init(
            availableBytes: Int64,
            stagedBytes: Int64,
            replacedBytes: Int64,
            requiredBytes: Int64,
            marginBytes: Int64
        ) {
            self.availableBytes = availableBytes
            self.stagedBytes = stagedBytes
            self.replacedBytes = replacedBytes
            self.requiredBytes = requiredBytes
            self.marginBytes = marginBytes
        }
    }

    private static func fileOrDirectorySizeBytes(at url: URL) throws -> Int64 {
        var st = stat()
        guard lstat(url.path, &st) == 0 else { return 0 }
        let fileType = st.st_mode & S_IFMT
        if fileType == S_IFLNK {
            return 0
        }
        if fileType == S_IFREG {
            return Int64(st.st_size)
        }
        guard fileType == S_IFDIR else { return 0 }
        let fm = FileManager.default
        let keys: Set<URLResourceKey> = [.isRegularFileKey, .isSymbolicLinkKey, .fileSizeKey]
        guard let enumerator = fm.enumerator(
            at: url,
            includingPropertiesForKeys: Array(keys),
            options: []
        ) else {
            return 0
        }
        var total: Int64 = 0
        for case let itemURL as URL in enumerator {
            let rv = try itemURL.resourceValues(forKeys: keys)
            if rv.isSymbolicLink == true { continue }
            if rv.isRegularFile == true {
                total += Int64(rv.fileSize ?? 0)
            }
        }
        return total
    }

    /// Compute exact net delta (`staged - replaced + margin`, clamped `>= margin`) against the ESP's
    /// available capacity (`URLResourceKey.volumeAvailableCapacityKey`). Fails closed with zero
    /// mutations when available capacity is insufficient.
    public static func checkESPFreeSpace(
        volumeURL: URL,
        artifactPairs: [(source: URL?, destination: URL?)],
        extraWrittenBytes: Int64 = 0,
        marginBytes: Int64 = espSpaceMarginBytes,
        availableCapacityOverrideBytes: Int64? = nil
    ) throws -> ESPSpaceCheckResult {
        guard marginBytes >= 0 else {
            throw OpenCoreConfigureError.failed("Invalid ESP space margin: \(marginBytes)")
        }
        var stagedBytes: Int64 = max(Int64(0), extraWrittenBytes)
        var replacedBytes: Int64 = 0
        for pair in artifactPairs {
            if let src = pair.source {
                stagedBytes += try fileOrDirectorySizeBytes(at: src)
            }
            if let dst = pair.destination {
                replacedBytes += try fileOrDirectorySizeBytes(at: dst)
            }
        }
        let netDelta = stagedBytes - replacedBytes
        let requiredBytes = max(marginBytes, netDelta + marginBytes)

        let availableBytes: Int64
        if let overrideBytes = availableCapacityOverrideBytes {
            guard overrideBytes >= 0 else {
                throw OpenCoreConfigureError.failed("Invalid ESP free-space override: \(overrideBytes)")
            }
            availableBytes = overrideBytes
        } else if let envOverride = ProcessInfo.processInfo.environment["GARNET_ESP_FREE_KIB_OVERRIDE"],
                  !envOverride.isEmpty {
            guard let kib = Int64(envOverride), kib >= 0, kib <= Int64.max / 1024 else {
                throw OpenCoreConfigureError.failed("Invalid GARNET_ESP_FREE_KIB_OVERRIDE: \(envOverride)")
            }
            availableBytes = kib * 1024
        } else {
            let rv = try volumeURL.resourceValues(forKeys: [.volumeAvailableCapacityKey])
            guard let cap = rv.volumeAvailableCapacity else {
                throw OpenCoreConfigureError.failed("Unable to determine available free space on ESP (\(volumeURL.path))")
            }
            availableBytes = Int64(cap)
        }

        if availableBytes < requiredBytes {
            let availKiB = availableBytes / 1024
            let reqKiB = (requiredBytes + 1023) / 1024
            let stagedKiB = (stagedBytes + 1023) / 1024
            let replacedKiB = (replacedBytes + 1023) / 1024
            let marginKiB = marginBytes / 1024
            throw OpenCoreConfigureError.failed(
                "Insufficient free space on ESP (\(volumeURL.path)): \(availKiB) KiB available, need at least \(reqKiB) KiB (staged \(stagedKiB) KiB - replaced \(replacedKiB) KiB + \(marginKiB) KiB margin). Free space on the EFI partition before retrying (ESP untouched)."
            )
        }

        return ESPSpaceCheckResult(
            availableBytes: availableBytes,
            stagedBytes: stagedBytes,
            replacedBytes: replacedBytes,
            requiredBytes: requiredBytes,
            marginBytes: marginBytes
        )
    }

    private static func isRegularDir(at url: URL) -> Bool {
        var st = stat()
        return lstat(url.path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR
    }

    private static func looksAlreadyGarnetConfigured(_ root: [String: Any]) -> Bool {
        if root[configuredMarkerKey] != nil {
            return true
        }
        let kernelAdd = ((root["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
        if kernelAdd.contains(where: { entry in
            let base = (((entry["BundlePath"] as? String) ?? "") as NSString).lastPathComponent
            return base == "GarnetPCIBarCompat.kext" || base == "GarnetAnchorInjector.kext"
        }) {
            return true
        }
        let hasBootKCGarnet = kernelAdd.contains { entry in
            let base = (((entry["BundlePath"] as? String) ?? "") as NSString).lastPathComponent
            return base == "Garnet.kext"
                && (entry["Enabled"] as? Bool) == true
                && (entry["MaxKernel"] as? String) == "25.99.99"
        }
        let hasBootKCAccel = kernelAdd.contains { entry in
            let base = (((entry["BundlePath"] as? String) ?? "") as NSString).lastPathComponent
            return base == "GarnetAccel.kext"
                && (entry["Enabled"] as? Bool) == true
                && (entry["MaxKernel"] as? String) == "25.99.99"
        }
        if hasBootKCGarnet && hasBootKCAccel {
            return true
        }
        let miscTools = ((root["Misc"] as? [String: Any])?["Tools"] as? [[String: Any]]) ?? []
        return miscTools.contains(where: { entry in
            (((entry["Path"] as? String) ?? "") as NSString).lastPathComponent == recoverToolFilename
        })
    }

    private static func hasVerifiedBundleID(at kextURL: URL, expectedBundleIDs: Set<String>) -> Bool {
        let plistURL = kextURL.appendingPathComponent("Contents/Info.plist")
        var st = stat()
        guard lstat(plistURL.path, &st) == 0, (st.st_mode & S_IFMT) != S_IFLNK else { return false }
        guard let data = try? Data(contentsOf: plistURL),
              let dict = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any],
              let bid = dict["CFBundleIdentifier"] as? String else {
            return false
        }
        return expectedBundleIDs.contains(bid)
    }

    internal static func verifySMCGarnetKext(at kextURL: URL) throws {
        try rejectSymlink(at: kextURL)
        guard isRegularDir(at: kextURL) else {
            throw OpenCoreConfigureError.failed("SMCGarnetGPU.kext bundle missing or not a directory: \(kextURL.path)")
        }
        let plistURL = kextURL.appendingPathComponent("Contents/Info.plist")
        try rejectSymlink(at: plistURL)
        guard let data = try? Data(contentsOf: plistURL),
              let dict = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any] else {
            throw OpenCoreConfigureError.failed("Cannot parse Info.plist for SMCGarnetGPU.kext: \(kextURL.path)")
        }
        guard (dict["CFBundleIdentifier"] as? String) == "org.garnet.smc",
              (dict["CFBundleExecutable"] as? String) == "SMCGarnetGPU" else {
            throw OpenCoreConfigureError.failed("Invalid SMCGarnetGPU.kext Info.plist identity at \(kextURL.path)")
        }
        let execURL = kextURL.appendingPathComponent("Contents/MacOS/SMCGarnetGPU")
        try rejectSymlink(at: execURL)
        var st = stat()
        guard lstat(execURL.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFREG else {
            throw OpenCoreConfigureError.failed("SMCGarnetGPU.kext executable missing or not a regular file: \(execURL.path)")
        }
        guard let libs = dict["OSBundleLibraries"] as? [String: Any],
              libs["as.vit9696.Lilu"] != nil,
              libs["as.vit9696.VirtualSMC"] != nil,
              !libs.keys.contains(where: { $0.hasPrefix("org.garnet.") }) else {
            throw OpenCoreConfigureError.failed("SMCGarnetGPU.kext OSBundleLibraries must require Lilu + VirtualSMC and never link org.garnet.*")
        }
    }

    private static func isVerifiedKext(at kextURL: URL, expectedBundleIDs: Set<String>) throws -> Bool {
        try rejectSymlink(at: kextURL)
        guard isRegularDir(at: kextURL) else { return false }
        try rejectSymlink(at: kextURL.appendingPathComponent("Contents/Info.plist"))
        return hasVerifiedBundleID(at: kextURL, expectedBundleIDs: expectedBundleIDs)
    }

    /// OpenCore halts on an enabled Kernel.Add entry whose files are missing. Disables such
    /// entries, counting anything in `removing` as missing, and returns their bundle paths.
    private static func disableMissingKexts(
        in root: inout [String: Any], kextsDir: URL, removing: Set<String>
    ) -> [String] {
        guard var kernel = root["Kernel"] as? [String: Any],
              var add = kernel["Add"] as? [[String: Any]] else {
            return []
        }
        func isFile(_ url: URL) -> Bool {
            var isDir: ObjCBool = false
            return FileManager.default.fileExists(atPath: url.path, isDirectory: &isDir) && !isDir.boolValue
        }
        var disabled: [String] = []
        for idx in add.indices {
            guard (add[idx]["Enabled"] as? Bool) == true,
                  let bundlePath = add[idx]["BundlePath"] as? String, !bundlePath.isEmpty else {
                continue
            }
            let bundle = kextsDir.appendingPathComponent(bundlePath)
            let plistPath = (add[idx]["PlistPath"] as? String) ?? ""
            let executable = (add[idx]["ExecutablePath"] as? String) ?? ""
            let topName = bundlePath.split(separator: "/").first.map { $0.lowercased() } ?? ""
            let present = !removing.contains(topName)
                && isFile(bundle.appendingPathComponent(plistPath.isEmpty ? "Contents/Info.plist" : plistPath))
                && (executable.isEmpty || isFile(bundle.appendingPathComponent(executable)))
            if !present {
                add[idx]["Enabled"] = false
                disabled.append(bundlePath)
            }
        }
        kernel["Add"] = add
        root["Kernel"] = kernel
        return disabled
    }

    private static func rejectSymlink(at url: URL) throws {
        var st = stat()
        if lstat(url.path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFLNK {
            throw OpenCoreConfigureError.failed("Refusing symbolic link path: \(url.path)")
        }
    }

    private static func backupTimestamp() -> String {
        let df = DateFormatter()
        df.locale = Locale(identifier: "en_US_POSIX")
        df.dateFormat = "yyyyMMdd-HHmmss"
        return df.string(from: Date())
    }

    private static func unusedURL(in dir: URL, baseName: String) -> URL {
        var url = dir.appendingPathComponent(baseName)
        var suffix = 1
        while FileManager.default.fileExists(atPath: url.path) {
            url = dir.appendingPathComponent("\(baseName)-\(suffix)")
            suffix += 1
        }
        return url
    }

    private static func writeTimestampedCopy(_ data: Data, to dir: URL, baseName: String) throws -> URL {
        let url = unusedURL(in: dir, baseName: "\(baseName).\(backupTimestamp())")
        try data.write(to: url, options: .atomic)
        return url
    }

    private static func writeTimestampedBackup(rawData: Data, nextTo configURL: URL, label: String) throws -> URL {
        try writeTimestampedCopy(
            rawData,
            to: configURL.deletingLastPathComponent(),
            baseName: "\(configURL.lastPathComponent).\(label)"
        )
    }

    /// Keeps `maxArchivedBaselines` archived baselines: `newest` and the latest others.
    private static func pruneArchivedBaselines(in dir: URL, keeping newest: URL) {
        let prefix = "\(baselineBackupFilename)."
        let names = (try? FileManager.default.contentsOfDirectory(atPath: dir.path)) ?? []
        let older = names.filter { $0.hasPrefix(prefix) && $0 != newest.lastPathComponent }
            .sorted { $0.compare($1, options: .numeric) == .orderedDescending }
        for name in older.dropFirst(maxArchivedBaselines - 1) {
            try? FileManager.default.removeItem(at: dir.appendingPathComponent(name))
        }
    }

    private static func applyRecoveryToolEntry(to root: inout [String: Any]) {
        var misc = (root["Misc"] as? [String: Any]) ?? [:]
        var tools = (misc["Tools"] as? [[String: Any]]) ?? []
        let entry: [String: Any] = [
            "Arguments": "",
            "Auxiliary": false,
            "Comment": "Garnet Safe Boot & Recovery Tool (booted-ESP baseline restore)",
            "Enabled": true,
            "Flavour": "Auto",
            "FullNvramAccess": true,
            "Name": recoverToolDisplayName,
            "Path": recoverToolFilename,
            // RealPath exposes LoadedImage->DeviceHandle so GarnetRecover.efi [2] can open the booted ESP.
            "RealPath": true,
            "TextMode": true
        ]
        var updated = false
        for idx in tools.indices {
            let p = ((tools[idx]["Path"] as? String) ?? "") as NSString
            if p.lastPathComponent == recoverToolFilename {
                if !updated {
                    tools[idx] = entry
                    updated = true
                } else {
                    tools[idx]["Enabled"] = false
                }
            }
        }
        if !updated {
            tools.append(entry)
        }
        misc["Tools"] = tools
        root["Misc"] = misc
    }

    @discardableResult
    private static func applyKernelSettings(
        to root: inout [String: Any],
        mode: OpenCoreMode,
        amfiMode: OpenCoreAMFIMode,
        installMode: OpenCoreInstallMode = .auxkc,
        smcGarnetAvailableInPayload: Bool = false,
        smcGarnetPresentOnESP: Bool = false,
        smcDepsMeetMinimum: Bool = true
    ) -> Bool {
        var kernel = (root["Kernel"] as? [String: Any]) ?? [:]
        var kernelAdd = (kernel["Add"] as? [[String: Any]]) ?? []
        var foundCompat = false

        for idx in kernelAdd.indices {
            let bundlePath = (kernelAdd[idx]["BundlePath"] as? String) ?? ""
            let baseName = (bundlePath as NSString).lastPathComponent

            if forbiddenSystemKexts.contains(where: { baseName == $0.pattern }) || isRetiredLegacyKextName(baseName) {
                kernelAdd[idx]["Enabled"] = false
            }

            if baseName == "GarnetPCIBarCompat.kext" {
                switch mode {
                case .full:
                    if !foundCompat {
                        kernelAdd[idx]["BundlePath"] = "GarnetPCIBarCompat.kext"
                        kernelAdd[idx]["Enabled"] = true
                        kernelAdd[idx]["ExecutablePath"] = "Contents/MacOS/GarnetPCIBarCompat"
                        kernelAdd[idx]["PlistPath"] = "Contents/Info.plist"
                        if (kernelAdd[idx]["MinKernel"] as? String ?? "").isEmpty {
                            kernelAdd[idx]["MinKernel"] = "24.0.0"
                        }
                        kernelAdd[idx]["MaxKernel"] = "25.99.99"
                        foundCompat = true
                    } else {
                        kernelAdd[idx]["Enabled"] = false
                    }
                case .modeSmall:
                    kernelAdd[idx]["Enabled"] = false
                }
            }

            if amfiMode == .legacy && baseName == "GarnetAnchorInjector.kext" {
                kernelAdd[idx]["Enabled"] = false
            }
        }

        if mode == .full && !foundCompat {
            kernelAdd.append([
                "Arch": "x86_64",
                "BundlePath": "GarnetPCIBarCompat.kext",
                "Comment": "Garnet Full-BAR (8/16/32 GiB) compatibility",
                "Enabled": true,
                "ExecutablePath": "Contents/MacOS/GarnetPCIBarCompat",
                "MaxKernel": "25.99.99",
                "MinKernel": "24.0.0",
                "PlistPath": "Contents/Info.plist"
            ])
        }

        if amfiMode == .anchor {
            kernelAdd = arrangeAMFIAnchorEntries(in: kernelAdd)
        }

        // Optional SMCGarnetGPU.kext auto-staging & upgrade:
        // - If Lilu.kext and VirtualSMC.kext are both enabled (and ordered Lilu < VirtualSMC),
        //   automatically stage/upgrade SMCGarnetGPU.kext and place it enabled immediately after VirtualSMC.kext.
        // - If SMCGarnetGPU.kext already exists on ESP or in Kernel.Add (e.g. upgrade from 0.2.6b3)
        //   without Lilu + VirtualSMC enabled, still upgrade the bundle on ESP while keeping Enabled = false.
        var shouldStageSMCGarnet = false
        if smcGarnetAvailableInPayload {
            let liluIdx = kernelAdd.firstIndex { entry in
                let base = (((entry["BundlePath"] as? String) ?? "") as NSString).lastPathComponent
                return base == "Lilu.kext" && (entry["Enabled"] as? Bool) == true
            }
            let virtualSMCIdx = kernelAdd.firstIndex { entry in
                let base = (((entry["BundlePath"] as? String) ?? "") as NSString).lastPathComponent
                return base == "VirtualSMC.kext" && (entry["Enabled"] as? Bool) == true
            }
            let hasExistingSMCEntry = kernelAdd.contains { entry in
                (((entry["BundlePath"] as? String) ?? "") as NSString).lastPathComponent == "SMCGarnetGPU.kext"
            }
            let canEnableSMC: Bool
            if smcDepsMeetMinimum, let li = liluIdx, let vi = virtualSMCIdx, li < vi {
                canEnableSMC = true
            } else {
                canEnableSMC = false
            }

            if canEnableSMC {
                shouldStageSMCGarnet = true
                kernelAdd.removeAll { entry in
                    (((entry["BundlePath"] as? String) ?? "") as NSString).lastPathComponent == "SMCGarnetGPU.kext"
                }
                if let insertAfter = kernelAdd.firstIndex(where: { entry in
                    let base = (((entry["BundlePath"] as? String) ?? "") as NSString).lastPathComponent
                    return base == "VirtualSMC.kext" && (entry["Enabled"] as? Bool) == true
                }) {
                    let smcEntry: [String: Any] = [
                        "Arch": "x86_64",
                        "BundlePath": "SMCGarnetGPU.kext",
                        "Comment": "Garnet RDNA 4 VirtualSMC GPU sensor plugin",
                        "Enabled": true,
                        "ExecutablePath": "Contents/MacOS/SMCGarnetGPU",
                        "MaxKernel": "25.99.99",
                        "MinKernel": "20.0.0",
                        "PlistPath": "Contents/Info.plist"
                    ]
                    kernelAdd.insert(smcEntry, at: insertAfter + 1)
                }
            } else if smcGarnetPresentOnESP || hasExistingSMCEntry {
                shouldStageSMCGarnet = true
                for idx in kernelAdd.indices {
                    let base = (((kernelAdd[idx]["BundlePath"] as? String) ?? "") as NSString).lastPathComponent
                    if base == "SMCGarnetGPU.kext" {
                        kernelAdd[idx]["Enabled"] = false
                    }
                }
            }
        }

        if installMode == .bootkc {
            // Enforce exact BootKC order:
            // Lilu -> AMFIAnchor -> GarnetAnchorInjector -> (preserved user kexts)
            // -> GarnetPCIBarCompat (Full-BAR only) -> Garnet -> GarnetHDAU -> GarnetAccel.
            var compatEntryForBootKC: [String: Any]?
            if mode == .full {
                for entry in kernelAdd {
                    let base = (((entry["BundlePath"] as? String) ?? "") as NSString).lastPathComponent
                    if base == "GarnetPCIBarCompat.kext" && ((entry["Enabled"] as? Bool) == true) && compatEntryForBootKC == nil {
                        compatEntryForBootKC = entry
                    }
                }
                kernelAdd.removeAll { entry in
                    let base = (((entry["BundlePath"] as? String) ?? "") as NSString).lastPathComponent
                    return base == "GarnetPCIBarCompat.kext"
                }
            }
            kernelAdd.removeAll { entry in
                let base = (((entry["BundlePath"] as? String) ?? "") as NSString).lastPathComponent
                return base == "Garnet.kext" || base == "GarnetHDAU.kext" || base == "GarnetAccel.kext"
            }
            if let compat = compatEntryForBootKC {
                kernelAdd.append(compat)
            }
            kernelAdd.append([
                "Arch": "x86_64",
                "BundlePath": "Garnet.kext",
                "Comment": "Garnet RDNA 4 driver (BootKC late-binding)",
                "Enabled": true,
                "ExecutablePath": "Contents/MacOS/Garnet",
                "MaxKernel": "25.99.99",
                "MinKernel": "24.0.0",
                "PlistPath": "Contents/Info.plist"
            ])
            kernelAdd.append([
                "Arch": "x86_64",
                "BundlePath": "GarnetHDAU.kext",
                "Comment": "Garnet HDMI/DP audio driver (BootKC late-binding)",
                "Enabled": true,
                "ExecutablePath": "Contents/MacOS/GarnetHDAU",
                "MaxKernel": "25.99.99",
                "MinKernel": "24.0.0",
                "PlistPath": "Contents/Info.plist"
            ])
            kernelAdd.append([
                "Arch": "x86_64",
                "BundlePath": "GarnetAccel.kext",
                "Comment": "GarnetAccel trampoline (BootKC late-binding)",
                "Enabled": true,
                "ExecutablePath": "Contents/MacOS/GarnetAccel",
                "MaxKernel": "25.99.99",
                "MinKernel": "24.0.0",
                "PlistPath": "Contents/Info.plist"
            ])
        }

        var quirks = (kernel["Quirks"] as? [String: Any]) ?? [:]
        quirks["IncreasePciBarSize"] = false
        kernel["Add"] = kernelAdd
        kernel["Quirks"] = quirks
        root["Kernel"] = kernel
        return shouldStageSMCGarnet
    }

    private static func darwinMajorVersion(from kernelStr: String) -> Int? {
        let trimmed = kernelStr.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return nil }
        let firstComp = trimmed.split(separator: ".").first.map(String.init) ?? ""
        return Int(firstComp)
    }

    private static func isKernelRangeCompatibleWithDarwin25(minKernel: String, maxKernel: String) -> Bool {
        if let minMaj = darwinMajorVersion(from: minKernel), minMaj > 25 {
            return false
        }
        if let maxMaj = darwinMajorVersion(from: maxKernel), maxMaj < 25 {
            return false
        }
        return true
    }

    /// Guarantee enabled order: Lilu.kext -> AMFIAnchor.kext -> GarnetAnchorInjector.kext (all before AMFIPass.kext).
    private static func arrangeAMFIAnchorEntries(in entries: [[String: Any]]) -> [[String: Any]] {
        var result: [[String: Any]] = []
        var liluEntry: [String: Any]?
        var liluChosenIdx: Int?
        var amfiEntry: [String: Any]?
        var injEntry: [String: Any]?

        // Prefer an already-enabled macOS 26 (Darwin 25) compatible Lilu.kext entry if multiple exist.
        for (idx, entry) in entries.enumerated() {
            let base = (((entry["BundlePath"] as? String) ?? "") as NSString).lastPathComponent
            guard base == "Lilu.kext" else { continue }
            let enabled = (entry["Enabled"] as? Bool) == true
            let minK = (entry["MinKernel"] as? String) ?? ""
            let maxK = (entry["MaxKernel"] as? String) ?? ""
            if enabled && isKernelRangeCompatibleWithDarwin25(minKernel: minK, maxKernel: maxK) {
                liluChosenIdx = idx
                break
            }
            if liluChosenIdx == nil {
                liluChosenIdx = idx
            }
        }

        for (idx, entry) in entries.enumerated() {
            let base = (((entry["BundlePath"] as? String) ?? "") as NSString).lastPathComponent
            if base == "Lilu.kext" && idx == liluChosenIdx {
                var e = entry
                e["Enabled"] = true
                let minK = (e["MinKernel"] as? String) ?? ""
                let maxK = (e["MaxKernel"] as? String) ?? ""
                if let minMaj = darwinMajorVersion(from: minK), minMaj > 25 {
                    e["MinKernel"] = ""
                }
                if let maxMaj = darwinMajorVersion(from: maxK), maxMaj < 25 {
                    e["MaxKernel"] = ""
                }
                liluEntry = e
            } else if base == "AMFIAnchor.kext" && amfiEntry == nil {
                var e = entry
                e["BundlePath"] = "AMFIAnchor.kext"
                e["Enabled"] = true
                e["ExecutablePath"] = "Contents/MacOS/AMFIAnchor"
                e["PlistPath"] = "Contents/Info.plist"
                e["MinKernel"] = "20.0.0"
                e["MaxKernel"] = "25.99.99"
                amfiEntry = e
            } else if base == "GarnetAnchorInjector.kext" && injEntry == nil {
                var e = entry
                e["BundlePath"] = "GarnetAnchorInjector.kext"
                e["Enabled"] = true
                e["ExecutablePath"] = ""
                e["PlistPath"] = "Contents/Info.plist"
                e["MinKernel"] = "24.0.0"
                e["MaxKernel"] = "25.99.99"
                injEntry = e
            } else if base == "AMFIAnchor.kext" || base == "GarnetAnchorInjector.kext" {
                continue
            } else {
                result.append(entry)
            }
        }

        let finalLilu: [String: Any] = liluEntry ?? [
            "Arch": "x86_64",
            "BundlePath": "Lilu.kext",
            "Comment": "Lilu (required for AMFIAnchor)",
            "Enabled": true,
            "ExecutablePath": "Contents/MacOS/Lilu",
            "MaxKernel": "",
            "MinKernel": "",
            "PlistPath": "Contents/Info.plist"
        ]
        let finalAmfi: [String: Any] = amfiEntry ?? [
            "Arch": "x86_64",
            "BundlePath": "AMFIAnchor.kext",
            "Comment": "AMFIAnchor trust-anchor engine",
            "Enabled": true,
            "ExecutablePath": "Contents/MacOS/AMFIAnchor",
            "MaxKernel": "25.99.99",
            "MinKernel": "20.0.0",
            "PlistPath": "Contents/Info.plist"
        ]
        let finalInj: [String: Any] = injEntry ?? [
            "Arch": "x86_64",
            "BundlePath": "GarnetAnchorInjector.kext",
            "Comment": "Garnet Root CA public trust anchor (codeless)",
            "Enabled": true,
            "ExecutablePath": "",
            "MaxKernel": "25.99.99",
            "MinKernel": "24.0.0",
            "PlistPath": "Contents/Info.plist"
        ]

        // Insert Lilu -> AMFIAnchor -> GarnetAnchorInjector at index 0 (guaranteed before AMFIPass.kext and other plugins).
        return [finalLilu, finalAmfi, finalInj] + result
    }

    private static func relaxedSecuritySettings(in root: [String: Any]) -> [String] {
        let vars = (((root["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[nvramBootGUID] as? [String: Any]) ?? [:]
        var found = ((vars["boot-args"] as? String) ?? "")
            .split(whereSeparator: { $0.isWhitespace })
            .map(String.init)
            .filter { $0.hasPrefix("amfi=") || $0.hasPrefix("amfi_get_out_of_my_way=") }
        if let csr = decodeCSRConfig(vars["csr-active-config"] as? Data), csr != 0 {
            found.append(String(format: "csr-active-config = 0x%04X", csr))
        }
        return found
    }

    private static func stripGarnetEntries(from root: inout [String: Any]) {
        root.removeValue(forKey: configuredMarkerKey)
        if var kernel = root["Kernel"] as? [String: Any],
           var kernelAdd = kernel["Add"] as? [[String: Any]] {
            kernelAdd.removeAll { entry in
                let base = (((entry["BundlePath"] as? String) ?? "") as NSString).lastPathComponent
                return base == "GarnetPCIBarCompat.kext"
                    || base == "GarnetAnchorInjector.kext"
                    || base == "Garnet.kext"
                    || base == "GarnetHDAU.kext"
                    || base == "GarnetAccel.kext"
                    || base == "SMCGarnetGPU.kext"
                    || isRetiredLegacyKextName(base)
            }
            kernel["Add"] = kernelAdd
            root["Kernel"] = kernel
        }

        if var misc = root["Misc"] as? [String: Any],
           var tools = misc["Tools"] as? [[String: Any]] {
            tools.removeAll { entry in
                (((entry["Path"] as? String) ?? "") as NSString).lastPathComponent == recoverToolFilename
            }
            misc["Tools"] = tools
            root["Misc"] = misc
        }

        if var nvram = root["NVRAM"] as? [String: Any],
           var nvramAdd = nvram["Add"] as? [String: Any],
           var bootDict = nvramAdd[nvramBootGUID] as? [String: Any],
           let existing = bootDict["boot-args"] as? String {
            let kept = existing.split(whereSeparator: { $0.isWhitespace }).map(String.init).filter { tok in
                if tok == "garnet" || tok.hasPrefix("garnet=") || tok.hasPrefix("garnet-") {
                    return false
                }
                if tok.hasPrefix("rdna4-") || tok.hasPrefix("rdna4bringup")
                    || tok.hasPrefix("navi48-") || tok.hasPrefix("navi48bringup") {
                    return false
                }
                return true
            }
            bootDict["boot-args"] = kept.joined(separator: " ")
            nvramAdd[nvramBootGUID] = bootDict
            nvram["Add"] = nvramAdd
            root["NVRAM"] = nvram
        }

        // Removing GarnetPCIBarCompat.kext while ResizeAppleGpuBars=-1 hangs macOS on Re-Size BAR hosts;
        // clamp macOS back to 256 MiB (0) while leaving UEFI.Quirks.ResizeGpuBars untouched for Windows/Linux dual-boot.
        if var booter = root["Booter"] as? [String: Any],
           var booterQuirks = booter["Quirks"] as? [String: Any],
           (booterQuirks["ResizeAppleGpuBars"] as? Int) == -1 {
            booterQuirks["ResizeAppleGpuBars"] = 0
            booter["Quirks"] = booterQuirks
            root["Booter"] = booter
        }
    }

    private static func applyQuirks(to root: inout [String: Any], mode: OpenCoreMode) {
        let wantResize = (mode == .full) ? -1 : 0

        var booter = (root["Booter"] as? [String: Any]) ?? [:]
        var booterQuirks = (booter["Quirks"] as? [String: Any]) ?? [:]
        booterQuirks["ResizeAppleGpuBars"] = wantResize
        booter["Quirks"] = booterQuirks
        root["Booter"] = booter

        // Only write UEFI.Quirks.ResizeGpuBars = -1 for Full-BAR; in Small-BAR leave it untouched
        // so Windows/Linux dual-boot keeps BIOS Re-Size BAR while macOS is clamped via ResizeAppleGpuBars = 0.
        if mode == .full {
            var uefi = (root["UEFI"] as? [String: Any]) ?? [:]
            var uefiQuirks = (uefi["Quirks"] as? [String: Any]) ?? [:]
            uefiQuirks["ResizeGpuBars"] = -1
            uefi["Quirks"] = uefiQuirks
            root["UEFI"] = uefi
        }
    }

    private static func applySecurityAndNVRAM(
        to root: inout [String: Any],
        mode: OpenCoreMode,
        amfiMode: OpenCoreAMFIMode,
        powerOptions: PowerFeatureOptions = PowerFeatureOptions(),
        sealSSV: Bool = false,
        installMode: OpenCoreInstallMode = .auxkc,
        keepFsSipUnlockedForInstall: Bool = false
    ) {
        var nvram = (root["NVRAM"] as? [String: Any]) ?? [:]
        var nvramAdd = (nvram["Add"] as? [String: Any]) ?? [:]
        var bootDict = (nvramAdd[nvramBootGUID] as? [String: Any]) ?? [:]

        if installMode == .bootkc {
            // Full SIP ON (<00000000>) by default; keep FS-SIP unlocked (<02000000>) when requested
            // so first-time or upgrading users can write /Library/GPUBundles before locking SIP.
            let targetCSR = keepFsSipUnlockedForInstall ? bootKCFsUnlockCSRValue : fullSIPCSRValue
            bootDict["csr-active-config"] = encodeCSRConfig(targetCSR)
        } else {
            let existingCSR = decodeCSRConfig(bootDict["csr-active-config"] as? Data) ?? 0
            var updatedCSR = existingCSR | requiredCSRMask
            if sealSSV {
                updatedCSR &= ~unauthenticatedRootCSRBit
            }
            bootDict["csr-active-config"] = encodeCSRConfig(updatedCSR)
        }
        let existingArgs = (bootDict["boot-args"] as? String) ?? ""
        bootDict["boot-args"] = updatedBootArgs(from: existingArgs, mode: mode, amfiMode: amfiMode, powerOptions: powerOptions)
        nvramAdd[nvramBootGUID] = bootDict
        nvram["Add"] = nvramAdd

        var nvramDelete = (nvram["Delete"] as? [String: Any]) ?? [:]
        var deleteKeys = (nvramDelete[nvramBootGUID] as? [String]) ?? []
        for key in ["boot-args", "csr-active-config"] where !deleteKeys.contains(key) {
            deleteKeys.append(key)
        }
        nvramDelete[nvramBootGUID] = deleteKeys
        nvram["Delete"] = nvramDelete
        root["NVRAM"] = nvram
    }

    private static func updatedBootArgs(
        from existing: String,
        mode: OpenCoreMode,
        amfiMode: OpenCoreAMFIMode,
        powerOptions: PowerFeatureOptions = PowerFeatureOptions()
    ) -> String {
        let managedPrefixes = [
            "garnet-stage=", "garnet-apps-all=",
            "amfi=", "rdna4-", "rdna4bringup", "navi48-", "navi48bringup"
        ] + powerManagedPrefixes
        let redundantDefaultOnOrRetiredTokens: Set<String> = [
            "garnet=1", "garnet-interrupts=1", "garnet-native=1",
            "garnet-metal=1", "garnet-metal-disp=1", "garnet-metal-ws=1",
            "garnet-multisession=1", "garnet-apps=1", "garnet-apps-all",
            "garnet-full-bar=1", "garnet-aux=1", "garnet-rebar-compat=1",
            "garnet-dual-display=1", "garnet-multi-display=1", "garnet-hdmi-frl=1"
        ]
        var kept: [String] = []
        for raw in existing.split(whereSeparator: { $0.isWhitespace }) {
            let tok = String(raw)
            if tok == "-radvesa" { continue }
            if mode == .full && (tok == "npci=0x2000" || tok == "npci=0x3000") { continue }
            if redundantDefaultOnOrRetiredTokens.contains(tok) { continue }
            if managedPrefixes.contains(where: { tok.hasPrefix($0) }) { continue }
            kept.append(tok)
        }

        kept.append(contentsOf: baseRequiredBootArgs)
        if amfiMode == .legacy {
            kept.append("amfi=0x80")
        }
        kept.append(contentsOf: powerOptions.resolved().bootArgTokens)
        return kept.joined(separator: " ")
    }

    public static func sampleConfigSnippet(
        mode: OpenCoreMode,
        amfiMode: OpenCoreAMFIMode = .legacy,
        installMode: OpenCoreInstallMode = .auxkc
    ) -> String {
        let amfiArg = (amfiMode == .legacy) ? " amfi=0x80" : ""
        let anchorNote: String
        if amfiMode == .anchor {
            anchorNote = """
               - AMFIAnchor mode (no amfi=0x80): place in EFI/OC/Kexts/ and Enable in exact order (before AMFIPass.kext if used):
                 1) Lilu.kext (1.7.2+, user-supplied)
                 2) AMFIAnchor.kext (MinKernel=20.0.0 MaxKernel=25.99.99)
                 3) GarnetAnchorInjector.kext (codeless: ExecutablePath="", MinKernel=24.0.0 MaxKernel=25.99.99)
            """
        } else {
            anchorNote = "   - Legacy AMFI mode: uses amfi=0x80 in boot-args (no Lilu/AMFIAnchor required)."
        }

        let kextPlacementStep: String
        let csrLineFull: String
        let csrLineSmall: String
        switch installMode {
        case .bootkc:
            kextPlacementStep = "Copy verified late-binding Garnet.kext, GarnetHDAU.kext, and GarnetAccel.kext (GarnetBootKCLateBind=true) to EFI/OC/Kexts/ and Enable in Kernel -> Add after user kexts and GarnetPCIBarCompat in order: Garnet.kext -> GarnetHDAU.kext -> GarnetAccel.kext (MinKernel=24.0.0 MaxKernel=25.99.99, zero AuxKC)."
            csrLineFull = "csr-active-config = <00000000>  (0x0000, Full SIP ON, SSV sealed)"
            csrLineSmall = "csr-active-config = <00000000>  (0x0000, Full SIP ON, SSV sealed)"
        case .auxkc:
            kextPlacementStep = "NEVER put Garnet.kext, GarnetHDAU.kext, or GarnetAccel.kext inside EFI/OC/Kexts/."
            csrLineFull = "csr-active-config = <03000000>  (0x0003, SSV sealed)"
            csrLineSmall = "csr-active-config = <03000000>  (0x0003, SSV sealed, or bitwise-OR 0x0003 with existing SIP bits)"
        }

        switch mode {
        case .full:
            return """
            # Full-BAR (8/16/32 GiB) OpenCore Checklist [\(amfiMode.displayName) | \(installMode.displayName)]
            1. Copy GarnetPCIBarCompat.kext to EFI/OC/Kexts/ and add & Enable in Kernel -> Add
               (Place AFTER Lilu/WEG/VirtualSMC; set MinKernel="24.0.0" MaxKernel="25.99.99").
            \(anchorNote)
            2. \(kextPlacementStep)
            3. Optional Recovery Tool: copy GarnetRecover.efi to EFI/OC/Tools/ and enable in Misc -> Tools (FullNvramAccess = true, RealPath = true, TextMode = true).
            4. Booter -> Quirks -> ResizeAppleGpuBars = -1
               UEFI -> Quirks -> ResizeGpuBars = -1
               Kernel -> Quirks -> IncreasePciBarSize = False
            5. NVRAM -> Add -> 7C436110-AB2A-4BBB-A880-FE41995C9F82:
               \(csrLineFull)
               boot-args = -v keepsyms=1\(amfiArg)
               (No Garnet boot-args required; DO NOT include npci=0x2000 or -radvesa)
            6. NVRAM -> Delete -> 7C436110-AB2A-4BBB-A880-FE41995C9F82: add boot-args and csr-active-config.
            """
        case .modeSmall:
            return """
            # 256 MiB Small-BAR OpenCore Checklist [\(amfiMode.displayName) | \(installMode.displayName)]
            1. Remove or Disable GarnetPCIBarCompat.kext in Kernel -> Add.
            \(anchorNote)
            2. \(kextPlacementStep)
            3. Optional Recovery Tool: copy GarnetRecover.efi to EFI/OC/Tools/ and enable in Misc -> Tools (FullNvramAccess = true, RealPath = true, TextMode = true).
            4. Booter -> Quirks -> ResizeAppleGpuBars = 0
               UEFI -> Quirks -> ResizeGpuBars = -1 (leave untouched to preserve Windows/Linux ReBAR)
               Kernel -> Quirks -> IncreasePciBarSize = False
            5. NVRAM -> Add -> 7C436110-AB2A-4BBB-A880-FE41995C9F82:
               \(csrLineSmall)
               boot-args = -v keepsyms=1\(amfiArg)
               (No Garnet boot-args required; DO NOT include garnet-full-bar=1 or -radvesa; only add npci=0x2000 if BIOS Above 4G Decoding is unavailable)
            6. NVRAM -> Delete -> 7C436110-AB2A-4BBB-A880-FE41995C9F82: add boot-args and csr-active-config.
            """
        }
    }

    public static func emergencyKillSwitchesText() -> String {
        """
        Emergency OpenCore Recovery & boot-arg Kill-Switches:
          - OpenCore Picker -> Garnet: Safe Boot & Recovery (GarnetRecover.efi):
              [1] Safe Boot Once (garnet=0 garnet-aux=0, keeps driver & Full-BAR compat active, zero ESP writes)
              [2] Safe Boot & Uninstall Garnet: on the exact booted ESP, restore the validated
                  config.plist.garnet-pre-garnet baseline after saving the current file as
                  config.plist.garnet-before-recover; then uninstall system-disk files on the next
                  macOS boot. No valid baseline -> zero ESP writes and use garnetctl restore-oc --strip-only.
          - Automatic boot watchdog: two consecutive incomplete boots auto-park Garnet on the third boot
            (safe EFI/VESA desktop, zero GPU bring-up). Reset with sudo garnetctl watchdog reset or the
            parked banner in Garnet.app; reboot once afterward. garnet-watchdog=0 bypasses the watchdog.
          - garnet=0              Disables Garnet.kext primary driver & GPU init completely (boots on VESA/fallback display).
          - garnet-aux=0          Disables GarnetAccel.kext / GarnetFramebuffer while keeping bringup diagnostics accessible.
          - garnet-rebar-compat=0 Disables GarnetPCIBarCompat.kext Full-BAR hook without removing it from EFI/OC/Kexts/.
          - garnet-watchdog=0     Bypasses boot-failure counting and auto-park (developer/CI escape hatch).
          - garnet-apps-allowlist=1 Restricts desktop app Metal access to the strict allow-list (7 desktop defaults seeded).
          - garnet-apps=0         Restricts Metal acceleration to WindowServer only.
          - garnet-irq-wait=0     Reverts kernel fence waits to legacy polling without disabling MSI interrupts.
          - garnet-vbl-irq=0      Reverts primary framebuffer VBLANK delivery to software timer without disabling MSI.
          - garnet-dpms=0         Disables hardware DisplayPort DPMS sleep/wake stream blanking and PHY power-down.
          - garnet-gfx-cg=0       Disables GFX12 CGCG/CGLS/MGCG/FGCG clock gating (leaves hardware reset defaults).
          - garnet-det0=0         Disables single-pipe DCN41 DET0 CRB expansion (keeps UEFI 192 KiB DET0).
          - garnet-uclk-pin=1     Forces GDDR6 UCLK pinned at top DPM clock (disables DET0-guarded UCLK unpinning).
          - garnet-webkitgpu=0    Disables Garnet.kext's version-independent _mac_file_check_mmap denylist hook for sandboxed GPU/media clients.
          - garnet-hpd-recover=0  Disables automatic DCN 4.0.1 DisplayPort HPD & link-loss recovery retraining.
          - garnet-idle-dpm=0     Disables activity-driven SMU GFXCLK idle governor (keeps SMUPowerState::Auto).
          - garnet-gfxoff=0 / =1  Disables default-ON SMU GFXOFF idle GPU power gating (=1 is redundant).
          - garnet-dispclk-lower=0 Disables default-ON SMU DISPCLK/DPPCLK lowering to active pipe floors.
          - garnet-vcn=0          Skips VCN initialization while keeping the graphics driver enabled.
          - garnet-vcn-dpg=0      Uses static power gating when VCN is enabled. Use this to diagnose dynamic power gating.
          - garnet-vt=0           Disables kernel VideoToolbox VCN routing (default ON).
          - garnet-jpeg=0         Disables default-ON VCN/JPEG 5.0 hardware decode.
          - garnet-gva=0 / garnet-gva=1 Disables (or explicitly forces) default-ON AppleGVA IORegistry advertisement and GarnetVADriver.bundle MACF mmap exemption.
          - garnet-cold-post=1    Enables cold VBIOS POST when firmware did not initialize the GPU (default OFF).
          - garnet-pcie-atomic=0  Disables default-ON PCIe AtomicOps requester enablement on root ports and GPU endpoint.
          - garnet-synth-modes=0  Disables synthetic scaled display modes (keeps raw EDID/GOP modes only).
          - garnet-dcc=0          Disables GFX12 PTE.DCC VRAM delta color compression.
          - garnet-async-compute=0 Disables dedicated MEC async compute ring (ctx.kcq).
          - garnet-mes-umq=0      Disables default-ON MES 12.1 user-mode graphics queue (reverts to legacy KCQ).
          - garnet-dmcub-fw=0     Disables default-ON DAL DMCUB display firmware handoff and keeps VBIOS DMUB untouched.
          - garnet-fams2=0        Keeps firmware-assisted display memory-clock switching off.
          - garnet-subvp=1 / garnet-subvp=0 Opt-in SubVP high-refresh memory power saving (default OFF / deprecated).
          - garnet-mall=0         Keeps SubVP and static-screen display caching off.
          - garnet-s3=0 / =1      Disables default-ON ACPI S3 deep sleep and restores the system sleep veto (=1 is redundant).
          - garnet-runpm=1 / =0   Opt-in runtime PCIe D3hot BAMACO/BACO for headless/secondary GPUs (default OFF; =0 disables).
          - garnet-pat-wc=0       Disables default-ON all-core x86_64 IA32_PAT PA6=WC write-combining.
          - garnet-linkbpc=<8|10> Overrides DisplayPort link color depth in bits per channel (0 = auto).
          - garnet-fb30=<0|1>     Controls 10-bit RGB30 framebuffer mode (=0 forces 8-bit).
          - garnet-hdradv=<0|1>   Controls HDR capability advertisement (=0 disables HDR advertisement).
          - garnet-hdr10=<0|1>    Controls HDR10 ST2084/BT.2020 signaling (=0 disables HDR10 output).
          - garnet-hdr-refwhite=<80..1000> Sets HDR10 SDR reference white in nits (0 or unset = 203 nits hardware bypass).
          - garnet-hdr-slider=<0|1> Bridges macOS brightness slider to HDR10 SDR reference white when monitor locks DDC/CI brightness in HDR10 (default ON; =0 disables).
          - garnet-audio=1 / =0   DCN 4.0.1 DisplayPort/HDMI display audio output (default ON; =0 disables).
          - garnet-vrr=0          Disables default-ON DCN 4.0.1 Variable Refresh Rate / FreeSync.
          - garnet-uhbr=0         Disables default-ON DisplayPort 2.1 UHBR10/13.5/20 128b/132b link rates (falls back to HBR3 8b/10b).
          - garnet-dp-dsc=0       Disables default-ON DisplayPort 1.4/2.1 VESA DSC 1.2a visual-lossless stream compression.
          - garnet-odm=0          Disables default-ON DCN 4.0.1 ODM 2:1 dual-pipe combine for high-pixel-clock modes.
          - garnet-od=0           Disables OverDrive V2 SMU voltage/clock/power writes and enforces stock PMFW defaults.
          - garnet-mst=0          Disables default-ON DisplayPort 1.4/2.1 MST topology and VCPI allocation.
          - garnet-hdmi-frl=0     Disables default-ON HDMI 2.1 Fixed Rate Link (FRL) modeset (falls back to HDMI 2.0 TMDS <= 600 MHz).
          - garnet-multi-display=0 Disables default-ON automatic DP / HDMI multi-display (up to 4 displays; legacy alias garnet-dual-display=0 is still accepted; single-monitor DP retains full DET0/UCLK power savings when no secondary monitor is attached).
          - garnet-dmubcmd=0      Disables DMUB display command submission independently (overrides default-ON garnet-multi-display).
        """
    }
}
