import Foundation
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif

public enum BootKCMigrationAction: String, Codable, Equatable, Sendable {
    case stageBootKC = "stage-bootkc"
    case verifyAndPurgeLegacy = "verify-and-purge-legacy"
    case tightenFullSIP = "tighten-full-sip"
    case completed = "completed"
    case blocked = "blocked"
}

public struct BootKCMigrationHostStatus: Codable, Equatable, Sendable {
    public let state: BootKCMigrationStepState
    public let persistedState: BootKCMigrationPersistedState?
    public let stateFilePath: String
    public let stateLoadError: String?
    public let darwinRelease: String
    public let darwinMajor: Int?
    public let macOSLabel: String?
    public let darwin24Warning: String?
    public let currentCSRConfig: UInt32?
    public let currentCSRHex: String?
    public let fsProtectionsDisabled: Bool
    public let liveVerification: BootKCLiveVerification
    public let legacyAuxKCPathsPresent: [String]
    public let staleAuxKCPresent: Bool
    public let espRecovery: BootKCESPRecoveryState?
    public let configPath: String?
    public let nextAction: BootKCMigrationAction
    public let nextActionSummary: String
    public let rollbackGuidance: String

    public init(
        state: BootKCMigrationStepState,
        persistedState: BootKCMigrationPersistedState?,
        stateFilePath: String,
        stateLoadError: String?,
        darwinRelease: String,
        darwinMajor: Int?,
        macOSLabel: String?,
        darwin24Warning: String?,
        currentCSRConfig: UInt32?,
        currentCSRHex: String?,
        fsProtectionsDisabled: Bool,
        liveVerification: BootKCLiveVerification,
        legacyAuxKCPathsPresent: [String],
        staleAuxKCPresent: Bool,
        espRecovery: BootKCESPRecoveryState?,
        configPath: String?,
        nextAction: BootKCMigrationAction,
        nextActionSummary: String,
        rollbackGuidance: String
    ) {
        self.state = state
        self.persistedState = persistedState
        self.stateFilePath = stateFilePath
        self.stateLoadError = stateLoadError
        self.darwinRelease = darwinRelease
        self.darwinMajor = darwinMajor
        self.macOSLabel = macOSLabel
        self.darwin24Warning = darwin24Warning
        self.currentCSRConfig = currentCSRConfig
        self.currentCSRHex = currentCSRHex
        self.fsProtectionsDisabled = fsProtectionsDisabled
        self.liveVerification = liveVerification
        self.legacyAuxKCPathsPresent = legacyAuxKCPathsPresent
        self.staleAuxKCPresent = staleAuxKCPresent
        self.espRecovery = espRecovery
        self.configPath = configPath
        self.nextAction = nextAction
        self.nextActionSummary = nextActionSummary
        self.rollbackGuidance = rollbackGuidance
    }
}

public struct BootKCMigrationExecutionResult: Codable, Equatable, Sendable {
    public let executed: Bool
    public let dryRun: Bool
    public let stepName: String
    public let darwinMajor: Int
    public let macOSLabel: String
    public let darwin24Warning: String?
    public let fromState: BootKCMigrationStepState
    public let nextState: BootKCMigrationPersistedState
    public let requiresReboot: Bool
    public let steps: [BootKCMigrationStep]
    public let verifiedArtifacts: [String]
    public let bootKCKextsToStage: [String]
    public let legacyPathsToPurge: [String]
    public let diffSummary: [String]
    public let configPath: String?
    public let backupPath: String?
    public let stateFilePath: String
    public let message: String

    public init(
        executed: Bool,
        dryRun: Bool,
        stepName: String,
        darwinMajor: Int,
        macOSLabel: String,
        darwin24Warning: String?,
        fromState: BootKCMigrationStepState,
        nextState: BootKCMigrationPersistedState,
        requiresReboot: Bool,
        steps: [BootKCMigrationStep],
        verifiedArtifacts: [String],
        bootKCKextsToStage: [String],
        legacyPathsToPurge: [String],
        diffSummary: [String],
        configPath: String?,
        backupPath: String?,
        stateFilePath: String,
        message: String
    ) {
        self.executed = executed
        self.dryRun = dryRun
        self.stepName = stepName
        self.darwinMajor = darwinMajor
        self.macOSLabel = macOSLabel
        self.darwin24Warning = darwin24Warning
        self.fromState = fromState
        self.nextState = nextState
        self.requiresReboot = requiresReboot
        self.steps = steps
        self.verifiedArtifacts = verifiedArtifacts
        self.bootKCKextsToStage = bootKCKextsToStage
        self.legacyPathsToPurge = legacyPathsToPurge
        self.diffSummary = diffSummary
        self.configPath = configPath
        self.backupPath = backupPath
        self.stateFilePath = stateFilePath
        self.message = message
    }
}

public enum BootKCMigrateCLIAction: Equatable, Sendable {
    case help
    case status(configPath: String?, sysRoot: String?, json: Bool)
    case stage(
        configPath: String,
        payloadPath: String?,
        useAMFIAnchor: Bool,
        includeOptionalHDAUKext: Bool?,
        dryRun: Bool,
        sysRoot: String?,
        noCodesignVerify: Bool,
        allowUntrustedPayload: Bool,
        allowNonRootSandbox: Bool,
        json: Bool
    )
    case purgeLegacy(
        payloadPath: String?,
        dryRun: Bool,
        sysRoot: String?,
        noCodesignVerify: Bool,
        allowUntrustedPayload: Bool,
        allowNonRootSandbox: Bool,
        json: Bool
    )
    case tightenSip(
        configPath: String,
        dryRun: Bool,
        sysRoot: String?,
        allowNonRootSandbox: Bool,
        json: Bool
    )
    case resetState(sysRoot: String?, allowNonRootSandbox: Bool, json: Bool)
}

public enum BootKCMigrateCLIArgsError: Error, CustomStringConvertible, Equatable, Sendable {
    case invalid(String)

    public var description: String {
        switch self {
        case .invalid(let msg): return msg
        }
    }
}

public enum BootKCMigrateCLIArgs {
    public static func parse(_ args: [String]) throws -> BootKCMigrateCLIAction {
        guard let sub = args.first else {
            throw BootKCMigrateCLIArgsError.invalid(
                "migrate-bootkc requires a subcommand: status, stage, purge-legacy, tighten-sip, or reset-state"
            )
        }
        if sub == "-h" || sub == "--help" || sub == "help" {
            return .help
        }
        let rest = Array(args.dropFirst())
        switch sub {
        case "status":
            var configPath: String?
            var sysRoot: String?
            var json = false
            var i = 0
            while i < rest.count {
                let a = rest[i]
                if a == "-h" || a == "--help" { return .help }
                else if a == "--json" { json = true; i += 1 }
                else if a == "--config" {
                    guard i + 1 < rest.count else { throw BootKCMigrateCLIArgsError.invalid("Missing value for --config") }
                    configPath = rest[i + 1]; i += 2
                } else if a == "--sysroot" {
                    guard i + 1 < rest.count else { throw BootKCMigrateCLIArgsError.invalid("Missing value for --sysroot") }
                    sysRoot = rest[i + 1]; i += 2
                } else if !a.hasPrefix("--") && configPath == nil {
                    configPath = a; i += 1
                } else {
                    throw BootKCMigrateCLIArgsError.invalid("migrate-bootkc status: unexpected argument '\(a)'")
                }
            }
            return .status(configPath: configPath, sysRoot: sysRoot, json: json)

        case "stage":
            var configPath: String?
            var payloadPath: String?
            var useAMFIAnchor = true
            var includeHDAU: Bool? = nil
            var dryRun = false
            var sysRoot: String?
            var noCodesignVerify = false
            var allowUntrustedPayload = false
            var allowSandbox = false
            var json = false
            var i = 0
            while i < rest.count {
                let a = rest[i]
                if a == "-h" || a == "--help" { return .help }
                else if a == "--dry-run" { dryRun = true; i += 1 }
                else if a == "--json" { json = true; i += 1 }
                else if a == "--no-amfi-anchor" { useAMFIAnchor = false; i += 1 }
                else if a == "--with-hdau" { includeHDAU = true; i += 1 }
                else if a == "--without-hdau" { includeHDAU = false; i += 1 }
                else if a == "--no-codesign-verify" { noCodesignVerify = true; i += 1 }
                else if a == "--allow-untrusted-payload" { allowUntrustedPayload = true; i += 1 }
                else if a == "--allow-nonroot-sandbox" { allowSandbox = true; i += 1 }
                else if a == "--config" {
                    guard i + 1 < rest.count else { throw BootKCMigrateCLIArgsError.invalid("Missing value for --config") }
                    configPath = rest[i + 1]; i += 2
                } else if a == "--payload" {
                    guard i + 1 < rest.count else { throw BootKCMigrateCLIArgsError.invalid("Missing value for --payload") }
                    payloadPath = rest[i + 1]; i += 2
                } else if a == "--sysroot" {
                    guard i + 1 < rest.count else { throw BootKCMigrateCLIArgsError.invalid("Missing value for --sysroot") }
                    sysRoot = rest[i + 1]; i += 2
                } else if !a.hasPrefix("--") && configPath == nil {
                    configPath = a; i += 1
                } else {
                    throw BootKCMigrateCLIArgsError.invalid("migrate-bootkc stage: unexpected argument '\(a)'")
                }
            }
            guard let cfg = configPath, !cfg.isEmpty else {
                throw BootKCMigrateCLIArgsError.invalid("migrate-bootkc stage requires --config <EFI-or-config.plist>")
            }
            return .stage(
                configPath: cfg,
                payloadPath: payloadPath,
                useAMFIAnchor: useAMFIAnchor,
                includeOptionalHDAUKext: includeHDAU,
                dryRun: dryRun,
                sysRoot: sysRoot,
                noCodesignVerify: noCodesignVerify,
                allowUntrustedPayload: allowUntrustedPayload,
                allowNonRootSandbox: allowSandbox,
                json: json
            )

        case "purge-legacy":
            var payloadPath: String?
            var dryRun = false
            var sysRoot: String?
            var noCodesignVerify = false
            var allowUntrustedPayload = false
            var allowSandbox = false
            var json = false
            var i = 0
            while i < rest.count {
                let a = rest[i]
                if a == "-h" || a == "--help" { return .help }
                else if a == "--dry-run" { dryRun = true; i += 1 }
                else if a == "--json" { json = true; i += 1 }
                else if a == "--no-codesign-verify" { noCodesignVerify = true; i += 1 }
                else if a == "--allow-untrusted-payload" { allowUntrustedPayload = true; i += 1 }
                else if a == "--allow-nonroot-sandbox" { allowSandbox = true; i += 1 }
                else if a == "--payload" {
                    guard i + 1 < rest.count else { throw BootKCMigrateCLIArgsError.invalid("Missing value for --payload") }
                    payloadPath = rest[i + 1]; i += 2
                } else if a == "--sysroot" {
                    guard i + 1 < rest.count else { throw BootKCMigrateCLIArgsError.invalid("Missing value for --sysroot") }
                    sysRoot = rest[i + 1]; i += 2
                } else {
                    throw BootKCMigrateCLIArgsError.invalid("migrate-bootkc purge-legacy: unexpected argument '\(a)'")
                }
            }
            return .purgeLegacy(
                payloadPath: payloadPath,
                dryRun: dryRun,
                sysRoot: sysRoot,
                noCodesignVerify: noCodesignVerify,
                allowUntrustedPayload: allowUntrustedPayload,
                allowNonRootSandbox: allowSandbox,
                json: json
            )

        case "tighten-sip":
            var configPath: String?
            var dryRun = false
            var sysRoot: String?
            var allowSandbox = false
            var json = false
            var i = 0
            while i < rest.count {
                let a = rest[i]
                if a == "-h" || a == "--help" { return .help }
                else if a == "--dry-run" { dryRun = true; i += 1 }
                else if a == "--json" { json = true; i += 1 }
                else if a == "--allow-nonroot-sandbox" { allowSandbox = true; i += 1 }
                else if a == "--config" {
                    guard i + 1 < rest.count else { throw BootKCMigrateCLIArgsError.invalid("Missing value for --config") }
                    configPath = rest[i + 1]; i += 2
                } else if a == "--sysroot" {
                    guard i + 1 < rest.count else { throw BootKCMigrateCLIArgsError.invalid("Missing value for --sysroot") }
                    sysRoot = rest[i + 1]; i += 2
                } else if !a.hasPrefix("--") && configPath == nil {
                    configPath = a; i += 1
                } else {
                    throw BootKCMigrateCLIArgsError.invalid("migrate-bootkc tighten-sip: unexpected argument '\(a)'")
                }
            }
            guard let cfg = configPath, !cfg.isEmpty else {
                throw BootKCMigrateCLIArgsError.invalid("migrate-bootkc tighten-sip requires --config <EFI-or-config.plist>")
            }
            return .tightenSip(
                configPath: cfg,
                dryRun: dryRun,
                sysRoot: sysRoot,
                allowNonRootSandbox: allowSandbox,
                json: json
            )

        case "reset-state":
            var sysRoot: String?
            var allowSandbox = false
            var json = false
            var i = 0
            while i < rest.count {
                let a = rest[i]
                if a == "-h" || a == "--help" { return .help }
                else if a == "--json" { json = true; i += 1 }
                else if a == "--allow-nonroot-sandbox" { allowSandbox = true; i += 1 }
                else if a == "--sysroot" {
                    guard i + 1 < rest.count else { throw BootKCMigrateCLIArgsError.invalid("Missing value for --sysroot") }
                    sysRoot = rest[i + 1]; i += 2
                } else {
                    throw BootKCMigrateCLIArgsError.invalid("migrate-bootkc reset-state: unexpected argument '\(a)'")
                }
            }
            return .resetState(sysRoot: sysRoot, allowNonRootSandbox: allowSandbox, json: json)

        default:
            throw BootKCMigrateCLIArgsError.invalid(
                "Unknown migrate-bootkc subcommand '\(sub)' (expected status, stage, purge-legacy, tighten-sip, or reset-state)"
            )
        }
    }
}

public enum BootKCMigrationRunner {
    private static let legacyExtensionPaths: [String] = [
        GarnetPaths.extensionsDir + "/Garnet.kext",
        GarnetPaths.extensionsDir + "/GarnetHDAU.kext",
        GarnetPaths.extensionsDir + "/GarnetAccel.kext"
    ]

    public static func resolvedStatePath(env: HostEnvironment, explicitStatePath: String? = nil) -> String {
        if let explicitStatePath, !explicitStatePath.isEmpty {
            return explicitStatePath
        }
        return env.url(forSystemPath: BootKCMigrator.stateFilePath).path
    }

    public static func parseLiveVerification(
        driverIoreg: String,
        pciIoreg: String,
        accelIoreg: String,
        loadedKextsOutput: String,
        legacyAuxKCPresent: Bool
    ) -> BootKCLiveVerification {
        var bootKCLateBind = "not-loaded"
        for rawLine in driverIoreg.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            if line.contains("\"Garnet,BootKCLateBind\""),
               let val = extractQuotedIoregString(from: line) {
                bootKCLateBind = val
                break
            }
        }

        // Parse Garnet,Tier strictly from a linked IOPCIDevice node (Garnet,AccelLink = Yes) when available.
        var linkedTier: String?
        var fallbackTier: String?
        var blockHasAccelLink = false
        var blockTier: String?
        func flushBlock() {
            if let tier = blockTier {
                if blockHasAccelLink && linkedTier == nil {
                    linkedTier = tier
                } else if fallbackTier == nil {
                    fallbackTier = tier
                }
            }
            blockHasAccelLink = false
            blockTier = nil
        }
        for rawLine in pciIoreg.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            if line.hasPrefix("+-o ") {
                flushBlock()
                continue
            }
            if line.contains("\"Garnet,AccelLink\""), line.lowercased().contains("yes") {
                blockHasAccelLink = true
            } else if line.contains("\"Garnet,Tier\""), let val = extractQuotedIoregString(from: line) {
                blockTier = val
            }
        }
        flushBlock()

        let tier = linkedTier ?? fallbackTier ?? "unknown"
        let tierLower = tier.lowercased()
        let accelLoaded = loadedKextsOutput.contains("org.garnet.accel")
        let accelServiceActive = accelIoreg.contains("GarnetAccelerator")
            || accelIoreg.contains("\"Garnet,DisplayPipeScanout\"")
        let accelArmed = (tierLower == "full" || tierLower == "display-only")
            || (accelLoaded && accelServiceActive)

        return BootKCLiveVerification(
            bootKCLateBindStatus: bootKCLateBind,
            accelVerdict: accelArmed ? "ARMED" : "UNARMED",
            garnetTier: tier,
            legacyAuxKCPresent: legacyAuxKCPresent
        )
    }

    public static func inspectESPRecovery(configURL: URL) -> BootKCESPRecoveryState {
        let resolvedConfig = (try? OpenCoreValidator.resolveConfigURL(from: configURL)) ?? configURL
        let ocDir = resolvedConfig.deletingLastPathComponent()
        let recoverURL = ocDir.appendingPathComponent("Tools/\(BootKCMigrator.recoverToolFilename)")
        let prevSlotConfig = ocDir.appendingPathComponent(".garnet-prev/config.plist")
        let baselineBackup = ocDir.appendingPathComponent("config.plist.garnet-pre-garnet")

        let recoverPresent = isRegularFileNoFollow(recoverURL.path)
        let prevSlotPresent = isRegularFileNoFollow(prevSlotConfig.path)
        let baselinePresent = isRegularFileNoFollow(baselineBackup.path)

        return BootKCESPRecoveryState(
            recoverEFIPresent: recoverPresent,
            dualSlotRollbackBackupPresent: prevSlotPresent || baselinePresent,
            rollbackSlotPath: prevSlotPresent ? "EFI/OC/.garnet-prev" : "EFI/OC/config.plist.garnet-pre-garnet"
        )
    }

    public static func prepareESPRecoverySlot(
        configURL: URL,
        payloadURL: URL?,
        expectedRootAnchor: GarnetPinnedRootAnchor? = GarnetBuildTrustAnchor.pinnedRoot,
        allowUntrustedPayload: Bool = false,
        recoverEFISignerVerifier: ((URL, URL, GarnetPinnedRootAnchor) throws -> Void)? = nil
    ) throws -> BootKCESPRecoveryState {
        let resolvedConfig = try OpenCoreValidator.resolveConfigURL(from: configURL)
        let ocDir = resolvedConfig.deletingLastPathComponent()
        let fm = FileManager.default

        try OpenCoreValidator.rejectIfVaulted(ocDir: ocDir)
        try rejectSymlinkPath(ocDir.path)
        try rejectSymlinkPath(resolvedConfig.path)

        let prevDir = ocDir.appendingPathComponent(".garnet-prev")
        if lstatExists(prevDir.path) {
            try rejectSymlinkPath(prevDir.path)
        } else {
            try fm.createDirectory(at: prevDir, withIntermediateDirectories: true)
        }

        let prevConfigURL = prevDir.appendingPathComponent("config.plist")
        try rejectSymlinkPath(prevConfigURL.path)
        if !isRegularFileNoFollow(prevConfigURL.path) {
            let cfgData = try Data(contentsOf: resolvedConfig)
            try cfgData.write(to: prevConfigURL, options: .atomic)
        }

        let baselineURL = ocDir.appendingPathComponent("config.plist.garnet-pre-garnet")
        var baselineNote: String?
        if !lstatExists(baselineURL.path) {
            let baseline = OpenCoreValidator.preGarnetBaselineData(from: try Data(contentsOf: resolvedConfig))
            try baseline.data?.write(to: baselineURL, options: .atomic)
            baselineNote = baseline.note
        } else {
            try rejectSymlinkPath(baselineURL.path)
        }

        let toolsDir = ocDir.appendingPathComponent("Tools")
        let recoverURL = toolsDir.appendingPathComponent(BootKCMigrator.recoverToolFilename)
        if !isRegularFileNoFollow(recoverURL.path), let payloadURL {
            if lstatExists(toolsDir.path) {
                try rejectSymlinkPath(toolsDir.path)
            }
            _ = try SystemDiskInstaller.exportRecoverEFI(
                fromPayload: payloadURL,
                toDestination: toolsDir,
                expectedRootAnchor: expectedRootAnchor,
                allowUntrustedPayload: allowUntrustedPayload,
                recoverEFISignerVerifier: recoverEFISignerVerifier
            )
        }

        var state = inspectESPRecovery(configURL: resolvedConfig)
        state.baselineNote = baselineNote
        return state
    }

    public static func collectPayloadBootKCDigests(
        payloadURL: URL,
        includeOptionalHDAUKext: Bool
    ) throws -> [BootKCPayloadDigest] {
        let rootURL = payloadURL.standardizedFileURL.resolvingSymlinksInPath()
        let sumsURL = rootURL.appendingPathComponent("SHA256SUMS")
        try rejectSymlinkPath(sumsURL.path)
        let sumsText: String
        do {
            sumsText = try String(contentsOf: sumsURL, encoding: .utf8)
        } catch {
            throw BootKCMigrationError.payloadVerificationFailed("Cannot read payload SHA256SUMS: \(error)")
        }

        let allowedPrefixes: [(sourcePrefix: String, normalizedPrefix: String)] = {
            var pairs: [(String, String)] = [
                ("optional/GarnetPCIBarCompat.kext/", "GarnetPCIBarCompat.kext/"),
                ("optional/bootkc/Garnet.kext/", "Garnet.kext/"),
                ("optional/bootkc/GarnetAccel.kext/", "GarnetAccel.kext/")
            ]
            if includeOptionalHDAUKext {
                pairs.append(("optional/bootkc/GarnetHDAU.kext/", "GarnetHDAU.kext/"))
            }
            return pairs
        }()

        let entries = try ChannelReleaseManager.parseSHA256Sums(sumsText)
        var digests: [BootKCPayloadDigest] = []
        for entry in entries {
            guard let mapping = allowedPrefixes.first(where: { entry.relativePath.hasPrefix($0.sourcePrefix) }) else {
                continue
            }
            let fileURL = rootURL.appendingPathComponent(entry.relativePath)
            guard isRegularFileNoFollow(fileURL.path) else {
                throw BootKCMigrationError.payloadVerificationFailed("Missing or non-regular BootKC artifact: \(entry.relativePath)")
            }
            let actual: String
            do {
                actual = try PayloadVerifier.sha256Hex(fileURL: fileURL)
            } catch {
                throw BootKCMigrationError.payloadVerificationFailed("Failed hashing \(entry.relativePath): \(error)")
            }
            let suffix = String(entry.relativePath.dropFirst(mapping.sourcePrefix.count))
            digests.append(BootKCPayloadDigest(
                artifactName: mapping.normalizedPrefix + suffix,
                expectedSHA256: entry.digestHex,
                actualSHA256: actual
            ))
        }
        return digests
    }

    public static func collectHostStatus(
        env: HostEnvironment = HostEnvironment(),
        configURL: URL? = nil,
        statePath: String? = nil
    ) -> BootKCMigrationHostStatus {
        let resolvedPath = resolvedStatePath(env: env, explicitStatePath: statePath)
        let requireRoot = (env.sysRoot.path == "/")
        var persisted: BootKCMigrationPersistedState?
        var loadError: String?
        do {
            persisted = try BootKCMigrator.loadPersistedState(from: resolvedPath, requireRootOwnership: requireRoot)
        } catch {
            loadError = "\(error)"
        }

        let darwinRelease = env.runner.run("/usr/sbin/sysctl", ["-n", "kern.osrelease"], timeoutSeconds: 5)
            .stdout.trimmingCharacters(in: .whitespacesAndNewlines)
        let darwinMajor = try? BootKCMigrator.parseDarwinMajor(from: darwinRelease)
        let macOSLabel = darwinMajor.flatMap { try? BootKCMigrator.validateDarwinMajor($0) }
        let darwin24Warn = darwinMajor.flatMap { BootKCMigrator.darwin24UntestedWarning(for: $0) }

        let sip = env.readSIPStatus()
        let legacyPaths = detectLegacyExtensionPaths(env: env)
        let staleAuxKC = detectGarnetInAuxKC(env: env)
        let legacyPresent = !legacyPaths.isEmpty || staleAuxKC

        let drvIoreg = env.runner.run("/usr/sbin/ioreg", ["-rc", "GarnetDriver", "-d", "2"], timeoutSeconds: 10).stdout
        let pciIoreg = env.runner.run("/usr/sbin/ioreg", ["-rc", "IOPCIDevice", "-d", "1"], timeoutSeconds: 10).stdout
        let accelIoreg = env.runner.run("/usr/sbin/ioreg", ["-rc", "GarnetAccelerator", "-d", "1"], timeoutSeconds: 10).stdout
        let loadedKexts = env.runner.run("/usr/bin/kmutil", ["showloaded", "--list-only"], timeoutSeconds: 10).stdout

        let live = parseLiveVerification(
            driverIoreg: drvIoreg,
            pciIoreg: pciIoreg,
            accelIoreg: accelIoreg,
            loadedKextsOutput: loadedKexts,
            legacyAuxKCPresent: legacyPresent
        )

        let resolvedCfgURL = configURL.flatMap { try? OpenCoreValidator.resolveConfigURL(from: $0) }
        let espState = resolvedCfgURL.map { inspectESPRecovery(configURL: $0) }
        let currentState = persisted?.state ?? .notStarted

        let (nextAction, summary): (BootKCMigrationAction, String) = {
            if let err = loadError {
                return (.blocked, "Migration state file failed validation: \(err)")
            }
            guard let major = darwinMajor, macOSLabel != nil else {
                return (.blocked, "Unsupported Darwin release '\(darwinRelease)'; Pure BootKC requires Darwin 24 or 25.")
            }
            switch currentState {
            case .notStarted:
                if !sip.fsProtectionsDisabled {
                    return (.blocked, "Step 1 requires Filesystem Protections unlocked (csr-active-config bit 0x0002) so legacy AuxKC kexts can be purged in Step 2.")
                }
                return (.stageBootKC, "Step 1 of 3: Stage BootKC kexts onto EFI/OC/Kexts/ and patch OpenCore while keeping SIP unlocked (Darwin \(major)).")
            case .bootKCStagedPendingReboot:
                if !live.isBootKCArmed || !live.isAccelArmed {
                    return (.blocked, "Reboot required (or verify BootKC boot): waiting for Garnet,BootKCLateBind=armed (got '\(live.bootKCLateBindStatus)') and GarnetAccel ARMED (got '\(live.accelVerdict)').")
                }
                if !sip.fsProtectionsDisabled {
                    return (.blocked, "Step 2 requires Filesystem Protections unlocked (0x0002) before purging legacy /Library/Extensions kexts.")
                }
                return (.verifyAndPurgeLegacy, "Step 2 of 3: Live BootKC is armed. Verify Tier 1 userspace bundles and purge legacy /Library/Extensions AuxKC kexts.")
            case .legacyPurgedPendingReboot:
                if !live.isBootKCArmed || !live.isAccelArmed || !live.isTierFull || live.legacyAuxKCPresent {
                    return (.blocked, "Reboot and confirm Garnet,BootKCLateBind=armed, GarnetAccel ARMED, Garnet,Tier=full (got '\(live.garnetTier)'), and zero legacy AuxKC kexts before tightening Full SIP.")
                }
                return (.tightenFullSIP, "Step 3 of 3: Live BootKC and Garnet,Tier=full verified with zero legacy AuxKC kexts. Ready to tighten csr-active-config to 0x00000000 (Full SIP).")
            case .completed:
                return (.completed, "Pure BootKC migration completed (Full SIP 0x00000000).")
            }
        }()

        return BootKCMigrationHostStatus(
            state: currentState,
            persistedState: persisted,
            stateFilePath: resolvedPath,
            stateLoadError: loadError,
            darwinRelease: darwinRelease,
            darwinMajor: darwinMajor,
            macOSLabel: macOSLabel,
            darwin24Warning: darwin24Warn,
            currentCSRConfig: sip.csrValue,
            currentCSRHex: sip.csrActiveConfigHex,
            fsProtectionsDisabled: sip.fsProtectionsDisabled,
            liveVerification: live,
            legacyAuxKCPathsPresent: legacyPaths,
            staleAuxKCPresent: staleAuxKC,
            espRecovery: espState,
            configPath: resolvedCfgURL?.path,
            nextAction: nextAction,
            nextActionSummary: summary,
            rollbackGuidance: BootKCMigrator.rollbackGuidance
        )
    }

    public static func stageBootKC(
        configURL: URL,
        payloadURL: URL,
        useAMFIAnchor: Bool = true,
        includeOptionalHDAUKext: Bool? = nil,
        dryRun: Bool = false,
        verifyCodeSignatures: Bool = true,
        allowNonRootSandbox: Bool = false,
        expectedRootAnchor: GarnetPinnedRootAnchor? = GarnetBuildTrustAnchor.pinnedRoot,
        allowUntrustedPayload: Bool = false,
        signerChainVerifier: (@Sendable (URL, GarnetPinnedRootAnchor) throws -> Void)? = nil,
        recoverEFISignerVerifier: ((URL, URL, GarnetPinnedRootAnchor) throws -> Void)? = nil,
        env: HostEnvironment = HostEnvironment(),
        statePath: String? = nil,
        payloadIsPrivateCopy: Bool = false
    ) throws -> BootKCMigrationExecutionResult {
        let isSandbox = env.sysRoot.path != "/"
        let requireRoot = !isSandbox || !allowNonRootSandbox
        if !dryRun && requireRoot && env.effectiveUID != 0 {
            throw BootKCMigrationError.statePersistenceFailed("Step 1 (stage BootKC) requires root privileges")
        }
        if !dryRun && !payloadIsPrivateCopy {
            return try PayloadSnapshot.with(payloadURL, env: env) {
                try stageBootKC(
                    configURL: configURL, payloadURL: $0, useAMFIAnchor: useAMFIAnchor,
                    includeOptionalHDAUKext: includeOptionalHDAUKext, dryRun: false,
                    verifyCodeSignatures: verifyCodeSignatures, allowNonRootSandbox: allowNonRootSandbox,
                    expectedRootAnchor: expectedRootAnchor, allowUntrustedPayload: allowUntrustedPayload,
                    signerChainVerifier: signerChainVerifier, recoverEFISignerVerifier: recoverEFISignerVerifier,
                    env: env, statePath: statePath, payloadIsPrivateCopy: true
                )
            }
        }

        let resolvedConfig = try OpenCoreValidator.resolveConfigURL(from: configURL)
        try OpenCoreValidator.rejectIfVaulted(ocDir: resolvedConfig.deletingLastPathComponent())
        let resolvedStatePath = resolvedStatePath(env: env, explicitStatePath: statePath)
        let persisted = try BootKCMigrator.loadPersistedState(from: resolvedStatePath, requireRootOwnership: requireRoot)
        let currentState = persisted?.state ?? .notStarted

        let darwinRelease = env.runner.run("/usr/sbin/sysctl", ["-n", "kern.osrelease"], timeoutSeconds: 5)
            .stdout.trimmingCharacters(in: .whitespacesAndNewlines)
        let darwinMajor = try BootKCMigrator.parseDarwinMajor(from: darwinRelease)
        let sip = env.readSIPStatus()
        let effectiveCSR: UInt32 = sip.csrValue ?? (sip.fsProtectionsDisabled ? BootKCMigrator.csrAllowUnrestrictedFSBit : 0)

        let payloadRoot = payloadURL.standardizedFileURL
        let hdauPayloadExists = FileManager.default.fileExists(
            atPath: payloadRoot.appendingPathComponent("optional/bootkc/GarnetHDAU.kext/Contents/Info.plist").path
        )
        let includeHDAU = includeOptionalHDAUKext ?? hdauPayloadExists
        let digests = try collectPayloadBootKCDigests(payloadURL: payloadRoot, includeOptionalHDAUKext: includeHDAU)

        // Optional SMCGarnetGPU.kext in payload: verify bundle structure before touching EFI.
        var smcGarnetSrc: URL?
        let candSMC = payloadRoot.appendingPathComponent("optional/SMCGarnetGPU.kext")
        if lstatExists(candSMC.path) {
            do {
                try OpenCoreValidator.verifySMCGarnetKext(at: candSMC)
            } catch {
                throw BootKCMigrationError.payloadVerificationFailed("\(error)")
            }
            smcGarnetSrc = candSMC
        }

        // Validate pinned Root CA SPKI/SKID on GarnetAnchorInjector.kext and signer chain on
        // BootKC kexts before touching the ESP (never blocks upgrades signed by the same Root CA).
        let effectiveAnchor: GarnetPinnedRootAnchor? = allowUntrustedPayload ? nil : expectedRootAnchor
        try verifyStageBootKCPayloadTrust(
            payloadRoot: payloadRoot,
            useAMFIAnchor: useAMFIAnchor,
            includeHDAU: includeHDAU,
            smcGarnetSrc: smcGarnetSrc,
            verifyCodeSignatures: verifyCodeSignatures,
            expectedRootAnchor: effectiveAnchor,
            signerChainVerifier: signerChainVerifier,
            runner: env.runner
        )

        let espRecovery: BootKCESPRecoveryState
        if dryRun {
            let inspected = inspectESPRecovery(configURL: resolvedConfig)
            var recoverReady = inspected.recoverEFIPresent
            if !recoverReady {
                let payloadRecover = payloadRoot.appendingPathComponent("optional/\(BootKCMigrator.recoverToolFilename)")
                if isRegularFileNoFollow(payloadRecover.path) {
                    try PayloadVerifier.verifyPE32PlusEFI(at: payloadRecover)
                    recoverReady = true
                }
            }
            let backupReady = inspected.dualSlotRollbackBackupPresent || isRegularFileNoFollow(resolvedConfig.path)
            espRecovery = BootKCESPRecoveryState(
                recoverEFIPresent: recoverReady,
                dualSlotRollbackBackupPresent: backupReady,
                rollbackSlotPath: inspected.dualSlotRollbackBackupPresent ? inspected.rollbackSlotPath : "EFI/OC/.garnet-prev"
            )
        } else {
            espRecovery = try prepareESPRecoverySlot(
                configURL: resolvedConfig,
                payloadURL: payloadRoot,
                expectedRootAnchor: expectedRootAnchor,
                allowUntrustedPayload: allowUntrustedPayload,
                recoverEFISignerVerifier: recoverEFISignerVerifier
            )
        }

        let configData = try Data(contentsOf: resolvedConfig)
        let legacyPaths = detectLegacyExtensionPaths(env: env)
        let staleAux = detectGarnetInAuxKC(env: env)

        let plan = try BootKCMigrator.planStep1StageBootKC(BootKCStep1Input(
            darwinMajor: darwinMajor,
            currentCSRConfig: effectiveCSR,
            payloadDigests: digests,
            useAMFIAnchor: useAMFIAnchor,
            includeOptionalHDAUKext: includeHDAU,
            espRecovery: espRecovery,
            legacyAuxKCExtensionPaths: legacyPaths,
            staleAuxKCPresent: staleAux,
            openCoreConfigData: configData,
            currentState: currentState,
            dryRun: dryRun
        ))

        let ocDir = resolvedConfig.deletingLastPathComponent()
        let kextsDir = ocDir.appendingPathComponent("Kexts")
        let smcInEFI = kextsDir.appendingPathComponent("SMCGarnetGPU.kext")
        var smcInEFISt = stat()
        let smcPresentOnESP = lstat(smcInEFI.path, &smcInEFISt) == 0 && (smcInEFISt.st_mode & S_IFMT) == S_IFDIR
        let liluVersion = OpenCoreValidator.readLiluVersion(inKextsDir: kextsDir)
        let virtualSMCVersion = OpenCoreValidator.readKextVersion(named: "VirtualSMC.kext", inKextsDir: kextsDir)
        let smcDepsMeetMinimum = (liluVersion?.meetsMinimumForAMFIAnchor ?? true)
            && (virtualSMCVersion?.meetsMinimumForSMCGarnetVirtualSMC ?? true)

        var patchedPlistData = plan.openCorePatch?.patchedPlistData
        var shouldStageSMCGarnet = false
        if let basePlistData = patchedPlistData, smcGarnetSrc != nil {
            let smcPatch = try applyOptionalSMCGarnetToPatchedPlist(
                basePlistData,
                smcGarnetAvailableInPayload: true,
                smcGarnetPresentOnESP: smcPresentOnESP,
                smcDepsMeetMinimum: smcDepsMeetMinimum
            )
            patchedPlistData = smcPatch.data
            shouldStageSMCGarnet = smcPatch.shouldStage
        }

        var stagedKextNames = plan.bootKCKextsToStage
        if shouldStageSMCGarnet && !stagedKextNames.contains("SMCGarnetGPU.kext") {
            stagedKextNames.append("SMCGarnetGPU.kext")
        }

        var backupPath: String?
        if !dryRun {
            guard let finalPlistData = patchedPlistData else {
                throw BootKCMigrationError.invalidOpenCorePlist("Step 1 plan did not produce an OpenCore patch")
            }
            try rejectSymlinkPath(kextsDir.path)
            try FileManager.default.createDirectory(at: kextsDir, withIntermediateDirectories: true)

            // Verify every BootKC kext bundle before copying onto EFI/OC/Kexts/.
            var bundlesToCopy: [(src: URL, dstName: String, verifyBootKC: (bundleID: String, exec: String)?)] = [
                (payloadRoot.appendingPathComponent("optional/GarnetPCIBarCompat.kext"), "GarnetPCIBarCompat.kext", nil),
                (payloadRoot.appendingPathComponent("optional/bootkc/Garnet.kext"), "Garnet.kext", (SystemDiskInstaller.garnetBundleID, "Garnet")),
                (payloadRoot.appendingPathComponent("optional/bootkc/GarnetAccel.kext"), "GarnetAccel.kext", (SystemDiskInstaller.accelBundleID, "GarnetAccel"))
            ]
            if includeHDAU {
                bundlesToCopy.append((
                    payloadRoot.appendingPathComponent("optional/bootkc/GarnetHDAU.kext"),
                    "GarnetHDAU.kext",
                    (SystemDiskInstaller.hdauBundleID, "GarnetHDAU")
                ))
            }
            if useAMFIAnchor {
                let injSrc = payloadRoot.appendingPathComponent("optional/GarnetAnchorInjector.kext")
                if FileManager.default.fileExists(atPath: injSrc.path) {
                    bundlesToCopy.append((injSrc, "GarnetAnchorInjector.kext", nil))
                }
                let amfiSrc = payloadRoot.appendingPathComponent("optional/AMFIAnchor.kext")
                if FileManager.default.fileExists(atPath: amfiSrc.path) {
                    bundlesToCopy.append((amfiSrc, "AMFIAnchor.kext", nil))
                }
            }
            if shouldStageSMCGarnet, let smcSrc = smcGarnetSrc {
                bundlesToCopy.append((smcSrc, "SMCGarnetGPU.kext", nil))
            }

            for item in bundlesToCopy {
                if let check = item.verifyBootKC {
                    try OpenCoreValidator.verifyBootKCLateBindKext(
                        at: item.src,
                        expectedBundleID: check.bundleID,
                        expectedExecutable: check.exec
                    )
                }
                let dst = kextsDir.appendingPathComponent(item.dstName)
                try replaceBundleSafely(from: item.src, to: dst)
            }

            backupPath = try writePatchedConfigAtomically(finalPlistData, to: resolvedConfig)
            try BootKCMigrator.savePersistedState(
                plan.nextState,
                to: resolvedStatePath,
                requireRootOwnership: requireRoot
            )
        }

        let bundleState = DiagnosticsManager.inspectInstalledGPUBundleState(
            env: env,
            payloadURL: payloadRoot,
            installMode: .bootkc
        )
        let crossVersionWarning: String
        if bundleState.metalBundlePresent && !bundleState.matchesCurrentPayload {
            let installedDesc = [bundleState.installedVersion, bundleState.installedBuildUTC]
                .compactMap { $0 }
                .joined(separator: " / ")
            let payloadDesc = [bundleState.payloadVersion, bundleState.payloadBuildUTC]
                .compactMap { $0 }
                .joined(separator: " / ")
            let installedLabel = installedDesc.isEmpty ? "unknown" : installedDesc
            let payloadLabel = payloadDesc.isEmpty ? "current payload" : payloadDesc
            crossVersionWarning = " WARNING: installed userspace GPU bundles (\(installedLabel)) differ from staged payload (\(payloadLabel)); install matching userspace bundles before or during Step 2 (purge-legacy --payload) to avoid cross-version mismatch."
        } else {
            crossVersionWarning = ""
        }

        let msg = (dryRun
            ? "Dry-run Step 1 passed: verified \(plan.verifiedArtifacts.count) BootKC artifacts and prepared OpenCore Kernel.Add patch (CSR preserved, reboot required after applying)."
            : "Step 1 complete: staged Pure BootKC kexts onto EFI/OC/Kexts/ and patched OpenCore (SIP preserved). Reboot now, then run Step 2 (purge-legacy)."
            + (espRecovery.baselineNote.map { " \($0)" } ?? ""))
            + crossVersionWarning

        return BootKCMigrationExecutionResult(
            executed: !dryRun,
            dryRun: dryRun,
            stepName: "stage-bootkc",
            darwinMajor: plan.darwinMajor,
            macOSLabel: plan.macOSLabel,
            darwin24Warning: plan.darwin24UntestedWarning,
            fromState: plan.fromState,
            nextState: plan.nextState,
            requiresReboot: plan.requiresReboot,
            steps: plan.steps,
            verifiedArtifacts: plan.verifiedArtifacts,
            bootKCKextsToStage: stagedKextNames,
            legacyPathsToPurge: plan.legacyPathsToPurge,
            diffSummary: plan.diffSummary,
            configPath: resolvedConfig.path,
            backupPath: backupPath,
            stateFilePath: resolvedStatePath,
            message: msg
        )
    }

    public static func verifyAndPurgeLegacy(
        payloadURL: URL? = nil,
        dryRun: Bool = false,
        verifyCodeSignatures: Bool = true,
        allowNonRootSandbox: Bool = false,
        expectedRootAnchor: GarnetPinnedRootAnchor? = GarnetBuildTrustAnchor.pinnedRoot,
        allowUntrustedPayload: Bool = false,
        signerChainVerifier: (@Sendable (URL, GarnetPinnedRootAnchor) throws -> Void)? = nil,
        recoverEFISignerVerifier: ((URL, URL, GarnetPinnedRootAnchor) throws -> Void)? = nil,
        env: HostEnvironment = HostEnvironment(),
        statePath: String? = nil
    ) throws -> BootKCMigrationExecutionResult {
        let isSandbox = env.sysRoot.path != "/"
        let requireRoot = !isSandbox || !allowNonRootSandbox
        if !dryRun && requireRoot && env.effectiveUID != 0 {
            throw BootKCMigrationError.statePersistenceFailed("Step 2 (purge legacy AuxKC) requires root privileges")
        }

        let resolvedStatePath = resolvedStatePath(env: env, explicitStatePath: statePath)
        guard let persisted = try BootKCMigrator.loadPersistedState(from: resolvedStatePath, requireRootOwnership: requireRoot) else {
            throw BootKCMigrationError.invalidStateTransition(
                expected: .bootKCStagedPendingReboot,
                actual: .notStarted,
                action: "verify-and-purge-legacy"
            )
        }

        let status = collectHostStatus(env: env, configURL: nil, statePath: resolvedStatePath)
        let effectiveCSR: UInt32 = status.currentCSRConfig ?? (status.fsProtectionsDisabled ? BootKCMigrator.csrAllowUnrestrictedFSBit : 0)
        let plan = try BootKCMigrator.planStep2VerifyAndPurgeLegacy(BootKCStep2Input(
            persistedState: persisted,
            currentCSRConfig: effectiveCSR,
            liveVerification: status.liveVerification,
            dryRun: dryRun
        ))

        if !dryRun {
            if let payloadURL {
                let opts = InstallOptions(
                    installVulkanICD: true,
                    dryRun: false,
                    verifyCodeSignatures: verifyCodeSignatures,
                    allowNonRootSandbox: allowNonRootSandbox,
                    installMode: .bootkc,
                    allowUntrustedPayload: allowUntrustedPayload,
                    expectedRootAnchor: expectedRootAnchor,
                    signerChainVerifier: signerChainVerifier
                )
                _ = try SystemDiskInstaller.install(payloadURL: payloadURL, options: opts, env: env)
                let payloadStandaloneRadv = payloadURL.standardizedFileURL
                    .appendingPathComponent("optional/vulkan/libvulkan_radeon.dylib")
                if FileManager.default.fileExists(atPath: payloadStandaloneRadv.path) {
                    let sharedRadv = env.url(forSystemPath: GarnetPaths.sharedRadvDylibPath)
                    guard FileManager.default.fileExists(atPath: sharedRadv.path) else {
                        throw BootKCMigrationError.liveVerificationFailed(
                            detail: "GarnetVulkan.bundle RADV library missing at \(sharedRadv.path) after Tier 1 install",
                            rollbackGuidance: BootKCMigrator.rollbackGuidance
                        )
                    }
                }
            } else {
                let metalBundle = env.url(forSystemPath: GarnetPaths.gpuBundlesDir + "/GarnetMetal.bundle")
                guard FileManager.default.fileExists(atPath: metalBundle.path) else {
                    throw BootKCMigrationError.liveVerificationFailed(
                        detail: "Tier 1 bundle missing at \(metalBundle.path); pass --payload <dir> to install Tier 1 bundles during Step 2",
                        rollbackGuidance: BootKCMigrator.rollbackGuidance
                    )
                }
                let metalPlistURL = metalBundle.appendingPathComponent("Contents/Info.plist")
                try rejectSymlinkPath(metalBundle.path)
                try rejectSymlinkPath(metalPlistURL.path)
                if let plistData = try? Data(contentsOf: metalPlistURL),
                   let plistDict = try? PropertyListSerialization.propertyList(from: plistData, options: [], format: nil) as? [String: Any],
                   let metalVer = (plistDict["CFBundleShortVersionString"] as? String) ?? (plistDict["CFBundleVersion"] as? String) {
                    let manifestURL = env.url(forSystemPath: GarnetPaths.nativeSupportDir + "/MANIFEST.txt")
                    if let manifestText = try? String(contentsOf: manifestURL, encoding: .utf8) {
                        let manifestVer = manifestText
                            .split(whereSeparator: \.isNewline)
                            .first(where: { $0.hasPrefix("GARNET_VERSION=") })
                            .map { String($0.dropFirst("GARNET_VERSION=".count)).trimmingCharacters(in: .whitespaces) }
                        if let mv = manifestVer, !mv.isEmpty, mv != metalVer {
                            throw BootKCMigrationError.liveVerificationFailed(
                                detail: "Installed GarnetMetal.bundle (\(metalVer)) does not match installed MANIFEST.txt (\(mv)); pass --payload <dir> to synchronize Data-volume bundles before purging legacy AuxKC",
                                rollbackGuidance: BootKCMigrator.rollbackGuidance
                            )
                        }
                    }
                    let kmOut = env.runner.run("/usr/bin/kmutil", ["showloaded", "--list-only", "-b", SystemDiskInstaller.garnetBundleID])
                    if kmOut.exitCode == 0,
                       let openIdx = kmOut.stdout.lastIndex(of: "("),
                       let closeIdx = kmOut.stdout.lastIndex(of: ")"),
                       openIdx < closeIdx {
                        let loadedVer = String(kmOut.stdout[kmOut.stdout.index(after: openIdx)..<closeIdx])
                            .trimmingCharacters(in: .whitespacesAndNewlines)
                        if !loadedVer.isEmpty && loadedVer != metalVer {
                            throw BootKCMigrationError.liveVerificationFailed(
                                detail: "Live BootKC Garnet.kext (\(loadedVer)) does not match Data-volume GarnetMetal.bundle (\(metalVer)); pass --payload <dir> to upgrade Data-volume bundles before purging legacy AuxKC",
                                rollbackGuidance: BootKCMigrator.rollbackGuidance
                            )
                        }
                    }
                }
                let icdURL = env.url(forSystemPath: GarnetPaths.vulkanICDPath)
                if let icdText = try? String(contentsOf: icdURL, encoding: .utf8),
                   icdText.contains("GarnetVulkan.bundle") {
                    let vkBundle = env.url(forSystemPath: GarnetPaths.vulkanBundlePath)
                    let sharedRadv = env.url(forSystemPath: GarnetPaths.sharedRadvDylibPath)
                    guard FileManager.default.fileExists(atPath: vkBundle.path),
                          FileManager.default.fileExists(atPath: sharedRadv.path) else {
                        throw BootKCMigrationError.liveVerificationFailed(
                            detail: "GarnetVulkan.bundle missing at \(vkBundle.path) while \(GarnetPaths.vulkanICDPath) references it; pass --payload <dir> to install Tier 1 bundles during Step 2",
                            rollbackGuidance: BootKCMigrator.rollbackGuidance
                        )
                    }
                }
                // List the AuxKC and build its replacement first: a failure must leave everything in place.
                let auxURL = env.url(forSystemPath: GarnetPaths.auxKCPath)
                let foreignKexts = try foreignKextsToRelink(env: env)
                let tmpAux = FileManager.default.temporaryDirectory
                    .appendingPathComponent("garnet-bootkc-purge-\(UUID().uuidString).kc")
                defer { try? FileManager.default.removeItem(at: tmpAux) }
                if let foreignKexts, !foreignKexts.isEmpty {
                    try rejectSymlinkPath(auxURL.path)
                    var kmArgs = [
                        "create", "-n", "aux", "-x", "-z", "--force", "--allow-missing-kdk",
                        "-B", env.url(forSystemPath: env.bootKCPath).path,
                        "-S", env.url(forSystemPath: env.systemKCPath).path,
                        "-A", tmpAux.path
                    ]
                    for bundlePath in foreignKexts {
                        kmArgs.append("-p")
                        kmArgs.append(bundlePath)
                    }
                    let res = env.runner.run("/usr/bin/kmutil", kmArgs)
                    guard res.exitCode == 0 else {
                        throw BootKCMigrationError.statePersistenceFailed(
                            "kmutil foreign-only AuxKC rebuild failed (exit \(res.exitCode)): \(res.stderr)"
                        )
                    }
                }
                for relPath in legacyExtensionPaths {
                    let target = env.url(forSystemPath: relPath)
                    try rejectSymlinkPath(target.path)
                    if FileManager.default.fileExists(atPath: target.path) {
                        try FileManager.default.removeItem(at: target)
                    }
                }
                if let foreignKexts {
                    try rejectSymlinkPath(auxURL.path)
                    if foreignKexts.isEmpty {
                        try FileManager.default.removeItem(at: auxURL)
                    } else {
                        try replaceFileAtomically(from: tmpAux, to: auxURL, mode: 0o600)
                    }
                }
            }

            try BootKCMigrator.savePersistedState(
                plan.nextState,
                to: resolvedStatePath,
                requireRootOwnership: requireRoot
            )
        }

        let msg = dryRun
            ? "Dry-run Step 2 passed: live BootKC armed and CSR 0x0002 unlocked; ready to verify Tier 1 userspace and purge legacy AuxKC."
            : "Step 2 complete: verified Tier 1 userspace and purged legacy AuxKC kexts. Reboot now and confirm Garnet,Tier=full before running Step 3 (tighten-sip)."

        return BootKCMigrationExecutionResult(
            executed: !dryRun,
            dryRun: dryRun,
            stepName: "verify-and-purge-legacy",
            darwinMajor: plan.darwinMajor,
            macOSLabel: plan.macOSLabel,
            darwin24Warning: plan.darwin24UntestedWarning,
            fromState: plan.fromState,
            nextState: plan.nextState,
            requiresReboot: plan.requiresReboot,
            steps: plan.steps,
            verifiedArtifacts: plan.verifiedArtifacts,
            bootKCKextsToStage: plan.bootKCKextsToStage,
            legacyPathsToPurge: plan.legacyPathsToPurge,
            diffSummary: plan.diffSummary,
            configPath: nil,
            backupPath: nil,
            stateFilePath: resolvedStatePath,
            message: msg
        )
    }

    public static func tightenFullSIP(
        configURL: URL,
        dryRun: Bool = false,
        allowNonRootSandbox: Bool = false,
        env: HostEnvironment = HostEnvironment(),
        statePath: String? = nil
    ) throws -> BootKCMigrationExecutionResult {
        let isSandbox = env.sysRoot.path != "/"
        let requireRoot = !isSandbox || !allowNonRootSandbox
        if !dryRun && requireRoot && env.effectiveUID != 0 {
            throw BootKCMigrationError.statePersistenceFailed("Step 3 (tighten Full SIP) requires root privileges")
        }

        let resolvedConfig = try OpenCoreValidator.resolveConfigURL(from: configURL)
        try OpenCoreValidator.rejectIfVaulted(ocDir: resolvedConfig.deletingLastPathComponent())
        let resolvedStatePath = resolvedStatePath(env: env, explicitStatePath: statePath)
        guard let persisted = try BootKCMigrator.loadPersistedState(from: resolvedStatePath, requireRootOwnership: requireRoot) else {
            throw BootKCMigrationError.invalidStateTransition(
                expected: .legacyPurgedPendingReboot,
                actual: .notStarted,
                action: "tighten-full-sip"
            )
        }

        let status = collectHostStatus(env: env, configURL: resolvedConfig, statePath: resolvedStatePath)
        let espRecovery = inspectESPRecovery(configURL: resolvedConfig)
        let configData = try Data(contentsOf: resolvedConfig)

        let plan = try BootKCMigrator.planStep3TightenFullSIP(BootKCStep3Input(
            persistedState: persisted,
            liveVerification: status.liveVerification,
            espRecovery: espRecovery,
            openCoreConfigData: configData,
            dryRun: dryRun
        ))

        var backupPath: String?
        if !dryRun {
            guard let patch = plan.openCorePatch else {
                throw BootKCMigrationError.invalidOpenCorePlist("Step 3 plan did not produce an OpenCore patch")
            }
            backupPath = try writePatchedConfigAtomically(patch.patchedPlistData, to: resolvedConfig)
            try BootKCMigrator.savePersistedState(
                plan.nextState,
                to: resolvedStatePath,
                requireRootOwnership: requireRoot
            )
        }

        let msg = dryRun
            ? "Dry-run Step 3 passed: live BootKC armed, Garnet,Tier=full, and zero legacy AuxKC kexts; ready to set csr-active-config to 00000000."
            : "Step 3 complete: tightened OpenCore csr-active-config to 00000000 (Full SIP) and scrubbed legacy boot-args. Reboot into Full SIP."

        return BootKCMigrationExecutionResult(
            executed: !dryRun,
            dryRun: dryRun,
            stepName: "tighten-full-sip",
            darwinMajor: plan.darwinMajor,
            macOSLabel: plan.macOSLabel,
            darwin24Warning: plan.darwin24UntestedWarning,
            fromState: plan.fromState,
            nextState: plan.nextState,
            requiresReboot: plan.requiresReboot,
            steps: plan.steps,
            verifiedArtifacts: plan.verifiedArtifacts,
            bootKCKextsToStage: plan.bootKCKextsToStage,
            legacyPathsToPurge: plan.legacyPathsToPurge,
            diffSummary: plan.diffSummary,
            configPath: resolvedConfig.path,
            backupPath: backupPath,
            stateFilePath: resolvedStatePath,
            message: msg
        )
    }

    @discardableResult
    public static func resetPersistedState(
        allowNonRootSandbox: Bool = false,
        env: HostEnvironment = HostEnvironment(),
        statePath: String? = nil
    ) throws -> Bool {
        let isSandbox = env.sysRoot.path != "/"
        let requireRoot = !isSandbox || !allowNonRootSandbox
        if requireRoot && env.effectiveUID != 0 {
            throw BootKCMigrationError.statePersistenceFailed("Resetting migration state requires root privileges")
        }
        let resolvedPath = resolvedStatePath(env: env, explicitStatePath: statePath)
        var st = stat()
        if lstat(resolvedPath, &st) != 0 {
            if errno == ENOENT { return false }
            throw BootKCMigrationError.statePersistenceFailed("Cannot stat migration state \(resolvedPath): errno \(errno)")
        }
        guard (st.st_mode & S_IFMT) == S_IFREG else {
            throw BootKCMigrationError.statePersistenceFailed("Refusing to remove non-regular/symlink migration state: \(resolvedPath)")
        }
        guard unlink(resolvedPath) == 0 else {
            throw BootKCMigrationError.statePersistenceFailed("Cannot unlink migration state \(resolvedPath): errno \(errno)")
        }
        return true
    }

    // MARK: - Private helpers

    private static func verifyStageBootKCPayloadTrust(
        payloadRoot: URL,
        useAMFIAnchor: Bool,
        includeHDAU: Bool,
        smcGarnetSrc: URL? = nil,
        verifyCodeSignatures: Bool,
        expectedRootAnchor: GarnetPinnedRootAnchor?,
        signerChainVerifier: (@Sendable (URL, GarnetPinnedRootAnchor) throws -> Void)?,
        runner: CommandRunning
    ) throws {
        guard let anchor = expectedRootAnchor else { return }
        guard anchor.isWellFormed else {
            throw BootKCMigrationError.payloadVerificationFailed("Pinned Root CA anchor metadata is malformed")
        }
        if useAMFIAnchor {
            let injPlist = payloadRoot.appendingPathComponent("optional/GarnetAnchorInjector.kext/Contents/Info.plist")
            guard isRegularFileNoFollow(injPlist.path) else {
                throw BootKCMigrationError.payloadVerificationFailed(
                    "Missing optional/GarnetAnchorInjector.kext in payload (required when Root CA pin is active)"
                )
            }
            do {
                try PayloadVerifier.verifyAnchorInjectorPlist(
                    at: injPlist,
                    expectedAnchorID: anchor.anchorID,
                    expectedSKIDHex: anchor.rootSKIDHex,
                    expectedRootAnchor: anchor
                )
            } catch {
                throw BootKCMigrationError.payloadVerificationFailed("\(error)")
            }
        }
        if verifyCodeSignatures {
            var kextsToVerify: [URL] = [
                payloadRoot.appendingPathComponent("optional/GarnetPCIBarCompat.kext"),
                payloadRoot.appendingPathComponent("optional/bootkc/Garnet.kext"),
                payloadRoot.appendingPathComponent("optional/bootkc/GarnetAccel.kext")
            ]
            if includeHDAU {
                kextsToVerify.append(payloadRoot.appendingPathComponent("optional/bootkc/GarnetHDAU.kext"))
            }
            if useAMFIAnchor {
                let amfiURL = payloadRoot.appendingPathComponent("optional/AMFIAnchor.kext")
                if lstatExists(amfiURL.path) {
                    do {
                        try PayloadVerifier.verifyAMFIAnchorBundle(at: amfiURL)
                    } catch {
                        throw BootKCMigrationError.payloadVerificationFailed("\(error)")
                    }
                    kextsToVerify.append(amfiURL)
                }
            }
            if let smcURL = smcGarnetSrc {
                kextsToVerify.append(smcURL)
            }
            let bridgedVerifier: ((URL, GarnetPinnedRootAnchor) throws -> Void)? = signerChainVerifier.map { fn in
                { try fn($0, $1) }
            }
            for kextURL in kextsToVerify {
                do {
                    try PayloadVerifier.verifySignedBundle(
                        at: kextURL,
                        runner: runner,
                        expectedRootAnchor: anchor,
                        signerChainVerifier: bridgedVerifier
                    )
                } catch {
                    throw BootKCMigrationError.payloadVerificationFailed("\(error)")
                }
            }
        }
    }

    private static func detectLegacyExtensionPaths(env: HostEnvironment) -> [String] {
        let fm = FileManager.default
        return legacyExtensionPaths.filter {
            fm.fileExists(atPath: env.url(forSystemPath: $0).path)
        }
    }

    private static func detectGarnetInAuxKC(env: HostEnvironment) -> Bool {
        let auxURL = env.url(forSystemPath: GarnetPaths.auxKCPath)
        guard FileManager.default.fileExists(atPath: auxURL.path) else {
            return false
        }
        let res = env.runner.run(
            "/usr/bin/kmutil",
            ["inspect", "-A", auxURL.path, "--show-prelink-info", "--no-header"],
            timeoutSeconds: 15
        )
        guard res.exitCode == 0 else { return false }
        if let entries = try? SystemDiskInstaller.parsePrelinkInfoEntries(from: res.stdout) {
            return entries.contains(where: { SystemDiskInstaller.ourAuxKCBundleIDs.contains($0.bundleID) })
        }
        for bid in SystemDiskInstaller.ourAuxKCBundleIDs {
            if res.stdout.contains(bid) {
                return true
            }
        }
        return false
    }

    /// Bundle paths to relink when the AuxKC holds Garnet; nil when it needs no change. Throws when
    /// it cannot be listed, because an empty list here means the whole AuxKC is deleted.
    private static func foreignKextsToRelink(env: HostEnvironment) throws -> [String]? {
        let auxURL = env.url(forSystemPath: GarnetPaths.auxKCPath)
        guard FileManager.default.fileExists(atPath: auxURL.path) else { return nil }
        let res = env.runner.run(
            "/usr/bin/kmutil",
            ["inspect", "-A", auxURL.path, "--show-prelink-info", "--no-header"],
            timeoutSeconds: 15
        )
        guard res.exitCode == 0,
              let entries = try? SystemDiskInstaller.parsePrelinkInfoEntries(from: res.stdout) else {
            throw BootKCMigrationError.statePersistenceFailed(
                "cannot list the kexts in \(auxURL.path) (kmutil exit \(res.exitCode)); nothing was removed"
            )
        }
        guard entries.contains(where: { SystemDiskInstaller.ourAuxKCBundleIDs.contains($0.bundleID) }) else {
            return nil
        }
        return entries
            .filter { !SystemDiskInstaller.ourAuxKCBundleIDs.contains($0.bundleID) }
            .map(\.bundlePath)
    }

    private static func extractQuotedIoregString(from line: String) -> String? {
        guard let eq = line.range(of: "=") else { return nil }
        var rhs = String(line[eq.upperBound...]).trimmingCharacters(in: .whitespacesAndNewlines)
        if rhs.hasPrefix("\"") && rhs.hasSuffix("\"") && rhs.count >= 2 {
            rhs = String(rhs.dropFirst().dropLast())
        }
        return rhs.isEmpty ? nil : rhs
    }

    private static func lstatExists(_ path: String) -> Bool {
        var st = stat()
        return lstat(path, &st) == 0
    }

    private static func isRegularFileNoFollow(_ path: String) -> Bool {
        var st = stat()
        return lstat(path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG
    }

    private static func rejectSymlinkPath(_ path: String) throws {
        var st = stat()
        if lstat(path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFLNK {
            throw BootKCMigrationError.statePersistenceFailed("Refusing symlink path: \(path)")
        }
    }

    private static func applyOptionalSMCGarnetToPatchedPlist(
        _ plistData: Data,
        smcGarnetAvailableInPayload: Bool,
        smcGarnetPresentOnESP: Bool,
        smcDepsMeetMinimum: Bool
    ) throws -> (data: Data, shouldStage: Bool) {
        guard smcGarnetAvailableInPayload else { return (plistData, false) }
        guard var root = try PropertyListSerialization.propertyList(
            from: plistData,
            options: [],
            format: nil
        ) as? [String: Any],
              var kernel = root["Kernel"] as? [String: Any],
              var kernelAdd = kernel["Add"] as? [[String: Any]] else {
            return (plistData, false)
        }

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

        var shouldStage = false
        if canEnableSMC {
            shouldStage = true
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
            shouldStage = true
            for idx in kernelAdd.indices {
                let base = (((kernelAdd[idx]["BundlePath"] as? String) ?? "") as NSString).lastPathComponent
                if base == "SMCGarnetGPU.kext" {
                    kernelAdd[idx]["Enabled"] = false
                }
            }
        }

        guard shouldStage else { return (plistData, false) }
        kernel["Add"] = kernelAdd
        root["Kernel"] = kernel
        let updated = try PropertyListSerialization.data(fromPropertyList: root, format: .xml, options: 0)
        return (updated, true)
    }

    private static func replaceBundleSafely(from src: URL, to dst: URL) throws {
        let fm = FileManager.default
        try rejectSymlinkPath(src.path)
        try rejectSymlinkPath(dst.path)
        let parent = dst.deletingLastPathComponent()
        let tmp = parent.appendingPathComponent(".\(dst.lastPathComponent).garnet-stage-\(UUID().uuidString)")
        defer { try? fm.removeItem(at: tmp) }
        try fm.copyItem(at: src, to: tmp)
        SystemDiskInstaller.stripQuarantineXattr(at: tmp)
        if lstatExists(dst.path) {
            try fm.removeItem(at: dst)
        }
        try fm.moveItem(at: tmp, to: dst)
    }

    private static func replaceFileAtomically(from src: URL, to dst: URL, mode: Int) throws {
        let fm = FileManager.default
        try rejectSymlinkPath(dst.path)
        let tmp = dst.deletingLastPathComponent()
            .appendingPathComponent(".\(dst.lastPathComponent).garnet-next-\(UUID().uuidString)")
        defer { try? fm.removeItem(at: tmp) }
        try fm.copyItem(at: src, to: tmp)
        try fm.setAttributes([.posixPermissions: mode], ofItemAtPath: tmp.path)
        guard rename(tmp.path, dst.path) == 0 else {
            throw BootKCMigrationError.statePersistenceFailed("Atomic rename to \(dst.path) failed: errno \(errno)")
        }
    }

    private static func writePatchedConfigAtomically(_ data: Data, to configURL: URL) throws -> String {
        try rejectSymlinkPath(configURL.path)
        let ts = ISO8601DateFormatter().string(from: Date()).replacingOccurrences(of: ":", with: "")
        let backupURL = configURL.deletingLastPathComponent()
            .appendingPathComponent("config.plist.garnet-migrate-\(ts)")
        let existing = try Data(contentsOf: configURL)
        try existing.write(to: backupURL, options: .atomic)
        try data.write(to: configURL, options: .atomic)
        return backupURL.path
    }
}
