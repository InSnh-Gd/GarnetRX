import Foundation
import CryptoKit
import Darwin

public enum BootKCMigrationError: Error, CustomStringConvertible, Equatable, Sendable {
    case unsupportedDarwinVersion(Int)
    case invalidDarwinRelease(String)
    case missingRequiredKext(String)
    case missingRequiredLiluEntry
    case duplicatePayloadArtifact(String)
    case invalidDigestFormat(artifact: String, value: String)
    case payloadDigestMismatch(artifact: String, expected: String, actual: String)
    case payloadVerificationFailed(String)
    case missingRecoverEFI
    case missingDualSlotRollbackBackup
    case sfRestrictedBlocksLegacyPurge(currentCSRHex: String, legacyPaths: [String])
    case invalidStepOrder(String)
    case invalidStateTransition(expected: BootKCMigrationStepState, actual: BootKCMigrationStepState, action: String)
    case liveVerificationFailed(detail: String, rollbackGuidance: String)
    case statePersistenceFailed(String)
    case invalidOpenCorePlist(String)

    public var description: String {
        switch self {
        case .unsupportedDarwinVersion(let major):
            return "Unsupported Darwin major version \(major); Pure BootKC requires Darwin 24 (macOS 15) or Darwin 25 (macOS 26)"
        case .invalidDarwinRelease(let raw):
            return "Invalid Darwin kernel release string: \(raw)"
        case .missingRequiredKext(let name):
            return "BootKC payload missing required kext artifact: \(name)"
        case .missingRequiredLiluEntry:
            return "OpenCore Kernel.Add must contain Lilu.kext before enabling AMFIAnchor Pure BootKC"
        case .duplicatePayloadArtifact(let name):
            return "Duplicate BootKC payload artifact digest entry: \(name)"
        case .invalidDigestFormat(let artifact, let value):
            return "Invalid SHA-256 digest for \(artifact): \(value)"
        case .payloadDigestMismatch(let artifact, let expected, let actual):
            return "SHA-256 mismatch for \(artifact): expected \(expected), got \(actual)"
        case .payloadVerificationFailed(let msg):
            return "BootKC payload verification failed: \(msg)"
        case .missingRecoverEFI:
            return "GarnetRecover.efi must exist on the ESP before migrating to Pure BootKC"
        case .missingDualSlotRollbackBackup:
            return "Dual-slot rollback backup must exist on the ESP before mutating OpenCore or SIP"
        case .sfRestrictedBlocksLegacyPurge(let csrHex, let paths):
            return "Cannot purge legacy /Library/Extensions entries (\(paths.joined(separator: ", "))) while csr-active-config is 0x\(csrHex); unrestricted-FS bit (0x0002) is required before tightening SIP to 0x00000000"
        case .invalidStepOrder(let msg):
            return "Migration step ordering violation: \(msg)"
        case .invalidStateTransition(let expected, let actual, let action):
            return "Cannot run \(action) while migration state is \(actual.rawValue) (expected \(expected.rawValue)). \(BootKCMigrator.rollbackGuidance)"
        case .liveVerificationFailed(let detail, let guidance):
            return "Live BootKC verification failed: \(detail). \(guidance)"
        case .statePersistenceFailed(let msg):
            return "BootKC migration state persistence failed: \(msg)"
        case .invalidOpenCorePlist(let msg):
            return "Invalid OpenCore config.plist: \(msg)"
        }
    }
}

public enum BootKCMigrationStepState: String, Codable, Equatable, Sendable {
    case notStarted = "not-started"
    case bootKCStagedPendingReboot = "bootkc-staged-pending-reboot"
    case legacyPurgedPendingReboot = "legacy-purged-pending-reboot"
    case completed = "completed"
}

public struct BootKCMigrationPersistedState: Codable, Equatable, Sendable {
    public let schemaVersion: Int
    public let state: BootKCMigrationStepState
    public let darwinMajor: Int
    public let useAMFIAnchor: Bool
    public let includeOptionalHDAUKext: Bool
    public let pendingLegacyPurgePaths: [String]
    public let lastUpdatedISO8601: String

    public init(
        schemaVersion: Int = 1,
        state: BootKCMigrationStepState,
        darwinMajor: Int,
        useAMFIAnchor: Bool = true,
        includeOptionalHDAUKext: Bool = false,
        pendingLegacyPurgePaths: [String] = [],
        lastUpdatedISO8601: String = ""
    ) {
        self.schemaVersion = schemaVersion
        self.state = state
        self.darwinMajor = darwinMajor
        self.useAMFIAnchor = useAMFIAnchor
        self.includeOptionalHDAUKext = includeOptionalHDAUKext
        self.pendingLegacyPurgePaths = pendingLegacyPurgePaths
        self.lastUpdatedISO8601 = lastUpdatedISO8601
    }
}

public struct BootKCLiveVerification: Codable, Equatable, Sendable {
    public let bootKCLateBindStatus: String
    public let accelVerdict: String
    public let garnetTier: String
    public let legacyAuxKCPresent: Bool

    public init(
        bootKCLateBindStatus: String,
        accelVerdict: String,
        garnetTier: String = "display-only",
        legacyAuxKCPresent: Bool = true
    ) {
        self.bootKCLateBindStatus = bootKCLateBindStatus
        self.accelVerdict = accelVerdict
        self.garnetTier = garnetTier
        self.legacyAuxKCPresent = legacyAuxKCPresent
    }

    public var isBootKCArmed: Bool {
        bootKCLateBindStatus.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() == "armed"
    }

    public var isAccelArmed: Bool {
        accelVerdict.trimmingCharacters(in: .whitespacesAndNewlines).uppercased() == "ARMED"
    }

    public var isTierFull: Bool {
        garnetTier.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() == "full"
    }
}

public struct BootKCKextSpec: Codable, Equatable, Sendable {
    public let bundleName: String
    public let executablePath: String
    public let plistPath: String
    public let comment: String
    public let optional: Bool

    public init(
        bundleName: String,
        executablePath: String,
        plistPath: String = "Contents/Info.plist",
        comment: String,
        optional: Bool = false
    ) {
        self.bundleName = bundleName
        self.executablePath = executablePath
        self.plistPath = plistPath
        self.comment = comment
        self.optional = optional
    }
}

public struct BootKCPayloadDigest: Codable, Equatable, Sendable {
    public let artifactName: String
    public let expectedSHA256: String
    public let actualSHA256: String

    public init(artifactName: String, expectedSHA256: String, actualSHA256: String) {
        self.artifactName = artifactName
        self.expectedSHA256 = expectedSHA256
        self.actualSHA256 = actualSHA256
    }
}

public struct BootKCESPRecoveryState: Codable, Equatable, Sendable {
    public let recoverEFIPresent: Bool
    public let dualSlotRollbackBackupPresent: Bool
    public let rollbackSlotPath: String
    /// Set when the pre-Garnet baseline was not recorded as a plain copy of config.plist.
    public var baselineNote: String? = nil

    public init(
        recoverEFIPresent: Bool,
        dualSlotRollbackBackupPresent: Bool,
        rollbackSlotPath: String = "EFI/OC/.garnet-prev"
    ) {
        self.recoverEFIPresent = recoverEFIPresent
        self.dualSlotRollbackBackupPresent = dualSlotRollbackBackupPresent
        self.rollbackSlotPath = rollbackSlotPath
    }
}

public enum BootKCMigrationStepKind: String, Codable, Equatable, Sendable {
    case preflightVerify = "preflight-verify"
    case verifyRollbackSlot = "verify-rollback-slot"
    case stageBootKCKexts = "stage-bootkc-kexts"
    case patchOpenCoreBootKC = "patch-opencore-bootkc"
    case markLegacyPendingPurge = "mark-legacy-pending-purge"
    case verifyBootKCArmed = "verify-bootkc-armed"
    case verifyTier1Userspace = "verify-tier1-userspace"
    case purgeLegacyAuxKC = "purge-legacy-auxkc"
    case verifyTierFull = "verify-tier-full"
    case tightenSip = "tighten-sip"
    case rebootRequired = "reboot-required"
}

public struct BootKCMigrationStep: Codable, Equatable, Sendable {
    public let kind: BootKCMigrationStepKind
    public let summary: String
    public let targetPaths: [String]
    public let mutatesSystem: Bool

    public init(
        kind: BootKCMigrationStepKind,
        summary: String,
        targetPaths: [String] = [],
        mutatesSystem: Bool
    ) {
        self.kind = kind
        self.summary = summary
        self.targetPaths = targetPaths
        self.mutatesSystem = mutatesSystem
    }
}

public struct BootArgScrubResult: Codable, Equatable, Sendable {
    public let before: String
    public let after: String
    public let removed: [String]
    public let preserved: [String]

    public init(before: String, after: String, removed: [String], preserved: [String]) {
        self.before = before
        self.after = after
        self.removed = removed
        self.preserved = preserved
    }
}

public struct BootKCConfigDiffEntry: Codable, Equatable, Sendable {
    public let section: String
    public let keyPath: String
    public let before: String
    public let after: String

    public init(section: String, keyPath: String, before: String, after: String) {
        self.section = section
        self.keyPath = keyPath
        self.before = before
        self.after = after
    }
}

public enum BootKCCSRPatchPolicy: String, Codable, Equatable, Sendable {
    case preserveExisting = "preserve-existing"
    case tightenToFullSIPAndScrubBootArgs = "tighten-full-sip-and-scrub-boot-args"
}

public struct BootKCOpenCorePatchResult: Equatable, Sendable {
    public let patchedPlistData: Data
    public let kernelAddOrder: [String]
    public let miscTools: [String]
    public let disabledUEFIRecoverDrivers: [String]
    public let bootArgs: BootArgScrubResult
    public let csrBeforeHex: String?
    public let csrAfterHex: String?
    public let diffs: [BootKCConfigDiffEntry]

    public init(
        patchedPlistData: Data,
        kernelAddOrder: [String],
        miscTools: [String],
        disabledUEFIRecoverDrivers: [String],
        bootArgs: BootArgScrubResult,
        csrBeforeHex: String?,
        csrAfterHex: String?,
        diffs: [BootKCConfigDiffEntry]
    ) {
        self.patchedPlistData = patchedPlistData
        self.kernelAddOrder = kernelAddOrder
        self.miscTools = miscTools
        self.disabledUEFIRecoverDrivers = disabledUEFIRecoverDrivers
        self.bootArgs = bootArgs
        self.csrBeforeHex = csrBeforeHex
        self.csrAfterHex = csrAfterHex
        self.diffs = diffs
    }
}

public struct BootKCStep1Input: Equatable, Sendable {
    public let darwinMajor: Int
    public let currentCSRConfig: UInt32
    public let payloadDigests: [BootKCPayloadDigest]
    public let useAMFIAnchor: Bool
    public let includeOptionalHDAUKext: Bool
    public let espRecovery: BootKCESPRecoveryState
    public let legacyAuxKCExtensionPaths: [String]
    public let staleAuxKCPresent: Bool
    public let openCoreConfigData: Data
    public let currentState: BootKCMigrationStepState
    public let dryRun: Bool

    public init(
        darwinMajor: Int,
        currentCSRConfig: UInt32 = OpenCoreValidator.requiredCSRMask,
        payloadDigests: [BootKCPayloadDigest],
        useAMFIAnchor: Bool = true,
        includeOptionalHDAUKext: Bool = false,
        espRecovery: BootKCESPRecoveryState,
        legacyAuxKCExtensionPaths: [String] = [
            GarnetPaths.extensionsDir + "/Garnet.kext",
            GarnetPaths.extensionsDir + "/GarnetHDAU.kext",
            GarnetPaths.extensionsDir + "/GarnetAccel.kext"
        ],
        staleAuxKCPresent: Bool = true,
        openCoreConfigData: Data,
        currentState: BootKCMigrationStepState = .notStarted,
        dryRun: Bool = true
    ) {
        self.darwinMajor = darwinMajor
        self.currentCSRConfig = currentCSRConfig
        self.payloadDigests = payloadDigests
        self.useAMFIAnchor = useAMFIAnchor
        self.includeOptionalHDAUKext = includeOptionalHDAUKext
        self.espRecovery = espRecovery
        self.legacyAuxKCExtensionPaths = legacyAuxKCExtensionPaths
        self.staleAuxKCPresent = staleAuxKCPresent
        self.openCoreConfigData = openCoreConfigData
        self.currentState = currentState
        self.dryRun = dryRun
    }
}

public struct BootKCStep2Input: Equatable, Sendable {
    public let persistedState: BootKCMigrationPersistedState
    public let currentCSRConfig: UInt32
    public let liveVerification: BootKCLiveVerification
    public let tier1BundlePaths: [String]
    public let dryRun: Bool

    public init(
        persistedState: BootKCMigrationPersistedState,
        currentCSRConfig: UInt32 = OpenCoreValidator.requiredCSRMask,
        liveVerification: BootKCLiveVerification,
        tier1BundlePaths: [String] = [GarnetPaths.gpuBundlesDir + "/GarnetMetal.bundle"],
        dryRun: Bool = true
    ) {
        self.persistedState = persistedState
        self.currentCSRConfig = currentCSRConfig
        self.liveVerification = liveVerification
        self.tier1BundlePaths = tier1BundlePaths
        self.dryRun = dryRun
    }
}

public struct BootKCStep3Input: Equatable, Sendable {
    public let persistedState: BootKCMigrationPersistedState
    public let liveVerification: BootKCLiveVerification
    public let espRecovery: BootKCESPRecoveryState
    public let openCoreConfigData: Data
    public let dryRun: Bool

    public init(
        persistedState: BootKCMigrationPersistedState,
        liveVerification: BootKCLiveVerification,
        espRecovery: BootKCESPRecoveryState,
        openCoreConfigData: Data,
        dryRun: Bool = true
    ) {
        self.persistedState = persistedState
        self.liveVerification = liveVerification
        self.espRecovery = espRecovery
        self.openCoreConfigData = openCoreConfigData
        self.dryRun = dryRun
    }
}

public struct BootKCMigrationStepPlan: Equatable, Sendable {
    public let dryRun: Bool
    public let darwinMajor: Int
    public let macOSLabel: String
    public let darwin24UntestedWarning: String?
    public let fromState: BootKCMigrationStepState
    public let nextState: BootKCMigrationPersistedState
    public let requiresReboot: Bool
    public let steps: [BootKCMigrationStep]
    public let verifiedArtifacts: [String]
    public let legacyPathsToPurge: [String]
    public let bootKCKextsToStage: [String]
    public let openCorePatch: BootKCOpenCorePatchResult?
    public let diffSummary: [String]

    public init(
        dryRun: Bool,
        darwinMajor: Int,
        macOSLabel: String,
        darwin24UntestedWarning: String?,
        fromState: BootKCMigrationStepState,
        nextState: BootKCMigrationPersistedState,
        requiresReboot: Bool,
        steps: [BootKCMigrationStep],
        verifiedArtifacts: [String],
        legacyPathsToPurge: [String],
        bootKCKextsToStage: [String],
        openCorePatch: BootKCOpenCorePatchResult?,
        diffSummary: [String]
    ) {
        self.dryRun = dryRun
        self.darwinMajor = darwinMajor
        self.macOSLabel = macOSLabel
        self.darwin24UntestedWarning = darwin24UntestedWarning
        self.fromState = fromState
        self.nextState = nextState
        self.requiresReboot = requiresReboot
        self.steps = steps
        self.verifiedArtifacts = verifiedArtifacts
        self.legacyPathsToPurge = legacyPathsToPurge
        self.bootKCKextsToStage = bootKCKextsToStage
        self.openCorePatch = openCorePatch
        self.diffSummary = diffSummary
    }
}

public enum BootKCMigrator {
    public static let supportedDarwinMajors: ClosedRange<Int> = 24...25
    public static let bootKCMinKernel = "24.0.0"
    public static let bootKCMaxKernel = "25.99.99"
    public static let fullSipCSRConfig: UInt32 = 0x00000000
    public static let csrAllowUnrestrictedFSBit: UInt32 = 0x0002
    public static let recoverToolFilename = OpenCoreValidator.recoverToolFilename
    public static let stateFilePath = GarnetPaths.bootKCMigrationStatePath
    public static let rollbackGuidance =
        "Migration halted on the current step. Boot GarnetRecover.efi from OpenCore Misc.Tools (or add boot-arg garnet-bootkc=0) to restore the dual-slot ESP backup before retrying."

    private static let retiredKextBundleNames: Set<String> = [
        "RDNA4Bringup.kext",
        "RDNA4FB.kext",
        "Navi48FB.kext",
        "Navi48Bringup.kext",
        "RDNA4Accel.kext",
        "Navi48Accel.kext"
    ]

    public static let coreBootKCKexts: [BootKCKextSpec] = [
        BootKCKextSpec(
            bundleName: "GarnetPCIBarCompat.kext",
            executablePath: "Contents/MacOS/GarnetPCIBarCompat",
            comment: "Garnet Full-BAR PCI compatibility (BootKC)"
        ),
        BootKCKextSpec(
            bundleName: "Garnet.kext",
            executablePath: "Contents/MacOS/Garnet",
            comment: "Garnet RDNA 4 core driver (BootKC)"
        ),
        BootKCKextSpec(
            bundleName: "GarnetAccel.kext",
            executablePath: "Contents/MacOS/GarnetAccel",
            comment: "Garnet acceleration trampoline (BootKC)"
        )
    ]

    public static let optionalHDAUKext = BootKCKextSpec(
        bundleName: "GarnetHDAU.kext",
        executablePath: "Contents/MacOS/GarnetHDAU",
        comment: "Garnet display audio HDA controller support (BootKC optional)",
        optional: true
    )

    public static func activeBootKCKexts(includeOptionalHDAUKext: Bool = false) -> [BootKCKextSpec] {
        guard includeOptionalHDAUKext else { return coreBootKCKexts }
        return [
            coreBootKCKexts[0],
            coreBootKCKexts[1],
            optionalHDAUKext,
            coreBootKCKexts[2]
        ]
    }

    public static func darwin24UntestedWarning(for major: Int) -> String? {
        guard major == 24 else { return nil }
        return "Darwin 24 (macOS 15 Sequoia) Pure BootKC is UNTESTED / RELEASE-BLOCKING; keep GarnetRecover.efi verified before tightening SIP."
    }

    public static func parseDarwinMajor(from kernelRelease: String) throws -> Int {
        let parts = kernelRelease
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .split(separator: ".", omittingEmptySubsequences: false)
        guard !parts.isEmpty,
              let major = Int(parts[0]),
              major > 0,
              parts.allSatisfy({ !$0.isEmpty && $0.utf8.allSatisfy { $0 >= 48 && $0 <= 57 } }) else {
            throw BootKCMigrationError.invalidDarwinRelease(kernelRelease)
        }
        return major
    }

    public static func validateDarwinMajor(_ major: Int) throws -> String {
        switch major {
        case 24: return "macOS 15 Sequoia"
        case 25: return "macOS 26 Tahoe"
        default: throw BootKCMigrationError.unsupportedDarwinVersion(major)
        }
    }

    public static func verifyPayloadBundle(
        digests: [BootKCPayloadDigest],
        includeOptionalHDAUKext: Bool = false
    ) throws -> [String] {
        var verifiedByName: [String: String] = [:]
        for item in digests {
            guard verifiedByName[item.artifactName] == nil else {
                throw BootKCMigrationError.duplicatePayloadArtifact(item.artifactName)
            }
            let expected = item.expectedSHA256.lowercased()
            let actual = item.actualSHA256.lowercased()
            guard isValidSHA256Hex(expected) else {
                throw BootKCMigrationError.invalidDigestFormat(artifact: item.artifactName, value: item.expectedSHA256)
            }
            guard isValidSHA256Hex(actual) else {
                throw BootKCMigrationError.invalidDigestFormat(artifact: item.artifactName, value: item.actualSHA256)
            }
            guard expected == actual else {
                throw BootKCMigrationError.payloadDigestMismatch(artifact: item.artifactName, expected: expected, actual: actual)
            }
            verifiedByName[item.artifactName] = actual
        }

        try verifyRequiredKextCoverage(
            verifiedArtifacts: Array(verifiedByName.keys),
            includeOptionalHDAUKext: includeOptionalHDAUKext
        )
        return verifiedByName.keys.sorted()
    }

    public static func verifyPayloadDirectory(
        _ payloadURL: URL,
        sumsText: String? = nil,
        includeOptionalHDAUKext: Bool = false
    ) throws -> [String] {
        let rootURL = payloadURL.standardizedFileURL
        let rawSums: String
        if let provided = sumsText {
            rawSums = provided
        } else {
            let sumsURL = rootURL.appendingPathComponent("SHA256SUMS")
            do {
                rawSums = try String(contentsOf: sumsURL, encoding: .utf8)
            } catch {
                throw BootKCMigrationError.payloadVerificationFailed("Cannot read SHA256SUMS: \(error)")
            }
        }

        var digests: [BootKCPayloadDigest] = []
        let lines = rawSums.components(separatedBy: .newlines)
        for line in lines where !line.isEmpty {
            guard let sep = line.range(of: "  ") else {
                throw BootKCMigrationError.payloadVerificationFailed("Malformed SHA256SUMS line: \(line)")
            }
            let expected = String(line[..<sep.lowerBound]).lowercased()
            var relPath = String(line[sep.upperBound...])
            if relPath.hasPrefix("./") {
                relPath.removeFirst(2)
            }
            guard !relPath.isEmpty,
                  !relPath.hasPrefix("/"),
                  !relPath.split(separator: "/").contains("..") else {
                throw BootKCMigrationError.payloadVerificationFailed("Unsafe relative path in SHA256SUMS: \(relPath)")
            }
            let fileURL = rootURL.appendingPathComponent(relPath)
            var st = stat()
            guard Darwin.lstat(fileURL.path, &st) == 0,
                  (st.st_mode & S_IFMT) == S_IFREG else {
                throw BootKCMigrationError.payloadVerificationFailed("Missing or non-regular payload file: \(relPath)")
            }
            let actual: String
            do {
                actual = try PayloadVerifier.sha256Hex(fileURL: fileURL)
            } catch {
                throw BootKCMigrationError.payloadVerificationFailed("SHA-256 read failed for \(relPath): \(error)")
            }
            digests.append(BootKCPayloadDigest(
                artifactName: relPath,
                expectedSHA256: expected,
                actualSHA256: actual
            ))
        }

        guard !digests.isEmpty else {
            throw BootKCMigrationError.payloadVerificationFailed("SHA256SUMS is empty")
        }
        return try verifyPayloadBundle(digests: digests, includeOptionalHDAUKext: includeOptionalHDAUKext)
    }

    public static func validateStepOrder(_ steps: [BootKCMigrationStep]) throws {
        try validateStepOrder(kinds: steps.map(\.kind))
    }

    public static func validateStepOrder(kinds: [BootKCMigrationStepKind]) throws {
        guard !kinds.isEmpty else {
            throw BootKCMigrationError.invalidStepOrder("Migration plan must not be empty")
        }

        // Cross-step merge guard: staging BootKC, purging legacy AuxKC, and tightening SIP
        // must each execute in separate reboot-verified steps.
        let hasStage = kinds.contains(.stageBootKCKexts) || kinds.contains(.patchOpenCoreBootKC)
        let hasPurge = kinds.contains(.purgeLegacyAuxKC)
        let hasTighten = kinds.contains(.tightenSip)
        if hasStage && hasTighten {
            throw BootKCMigrationError.invalidStepOrder("Cross-step merge forbidden: staging BootKC and tightening SIP must be separated by live verification reboots")
        }
        if hasStage && hasPurge {
            throw BootKCMigrationError.invalidStepOrder("Cross-step merge forbidden: staging BootKC and purging legacy AuxKC must be separated by a reboot confirming BootKC armed")
        }
        if hasPurge && hasTighten {
            throw BootKCMigrationError.invalidStepOrder("Cross-step merge forbidden: purging legacy AuxKC and tightening SIP must be separated by a reboot confirming Tier full")
        }

        if hasStage {
            guard let preflightIdx = kinds.firstIndex(of: .preflightVerify),
                  let rollbackIdx = kinds.firstIndex(of: .verifyRollbackSlot),
                  let firstMutate = kinds.firstIndex(where: { $0 == .stageBootKCKexts || $0 == .patchOpenCoreBootKC }) else {
                throw BootKCMigrationError.invalidStepOrder("BootKC staging step requires preflightVerify and verifyRollbackSlot first")
            }
            guard preflightIdx < firstMutate && rollbackIdx < firstMutate else {
                throw BootKCMigrationError.invalidStepOrder("Preflight and rollback verification must precede BootKC staging")
            }
        }

        if hasPurge {
            guard let armedIdx = kinds.firstIndex(of: .verifyBootKCArmed),
                  let purgeIdx = kinds.firstIndex(of: .purgeLegacyAuxKC),
                  armedIdx < purgeIdx else {
                throw BootKCMigrationError.invalidStepOrder("purgeLegacyAuxKC requires verifyBootKCArmed first")
            }
        }

        if hasTighten {
            guard let tierIdx = kinds.firstIndex(of: .verifyTierFull),
                  let tightenIdx = kinds.firstIndex(of: .tightenSip),
                  tierIdx < tightenIdx else {
                throw BootKCMigrationError.invalidStepOrder("tightenSip requires verifyTierFull first")
            }
        }
    }

    public static func scrubBootArgs(_ existing: String) -> BootArgScrubResult {
        var removed: [String] = []
        var preserved: [String] = []
        for raw in existing.split(whereSeparator: { $0.isWhitespace }) {
            let token = String(raw)
            if isLegacyBootArgToScrub(token) {
                removed.append(token)
            } else {
                preserved.append(token)
            }
        }
        return BootArgScrubResult(
            before: existing,
            after: preserved.joined(separator: " "),
            removed: removed,
            preserved: preserved
        )
    }

    public static func patchOpenCoreConfig(
        _ rawPlistData: Data,
        useAMFIAnchor: Bool = true,
        includeOptionalHDAUKext: Bool = false,
        csrPolicy: BootKCCSRPatchPolicy = .preserveExisting
    ) throws -> BootKCOpenCorePatchResult {
        let obj: Any
        do {
            obj = try PropertyListSerialization.propertyList(from: rawPlistData, options: [], format: nil)
        } catch {
            throw BootKCMigrationError.invalidOpenCorePlist("Failed to decode plist: \(error)")
        }
        guard var root = obj as? [String: Any] else {
            throw BootKCMigrationError.invalidOpenCorePlist("Root plist object must be a dictionary")
        }

        var diffs: [BootKCConfigDiffEntry] = []

        // 1. Kernel.Add: insert ordered BootKC stack while preserving existing user kexts.
        var kernel = (root["Kernel"] as? [String: Any]) ?? [:]
        let rawKernelAdd = (kernel["Add"] as? [[String: Any]]) ?? []
        let beforeKernelOrder = rawKernelAdd.compactMap { $0["BundlePath"] as? String }
        let updatedKernelAdd = try arrangeBootKCKernelAdd(
            rawKernelAdd,
            useAMFIAnchor: useAMFIAnchor,
            includeOptionalHDAUKext: includeOptionalHDAUKext
        )
        kernel["Add"] = updatedKernelAdd
        root["Kernel"] = kernel
        let afterKernelOrder = updatedKernelAdd.compactMap { $0["BundlePath"] as? String }
        if beforeKernelOrder != afterKernelOrder {
            diffs.append(BootKCConfigDiffEntry(
                section: "Kernel",
                keyPath: "Kernel.Add",
                before: beforeKernelOrder.joined(separator: " -> "),
                after: afterKernelOrder.joined(separator: " -> ")
            ))
        }

        // 2. Misc.Tools: register GarnetRecover.efi matching OpenCoreValidator.applyRecoveryToolEntry.
        var misc = (root["Misc"] as? [String: Any]) ?? [:]
        var tools = (misc["Tools"] as? [[String: Any]]) ?? []
        let beforeTools = tools
            .filter { ($0["Enabled"] as? Bool) ?? true }
            .compactMap { $0["Path"] as? String }
        let recoverToolEntry: [String: Any] = [
            "Arguments": "",
            "Auxiliary": false,
            "Comment": "Garnet Safe Boot & Recovery Tool (booted-ESP baseline restore)",
            "Enabled": true,
            "Flavour": "Auto",
            "FullNvramAccess": true,
            "Name": OpenCoreValidator.recoverToolDisplayName,
            "Path": recoverToolFilename,
            "RealPath": true,
            "TextMode": true
        ]
        var updatedRecoverTool = false
        for idx in tools.indices {
            let base = (((tools[idx]["Path"] as? String) ?? "") as NSString).lastPathComponent
            if base == recoverToolFilename {
                if !updatedRecoverTool {
                    tools[idx] = recoverToolEntry
                    updatedRecoverTool = true
                } else {
                    tools[idx]["Enabled"] = false
                }
            }
        }
        if !updatedRecoverTool {
            tools.append(recoverToolEntry)
        }
        misc["Tools"] = tools
        root["Misc"] = misc
        let afterTools = tools
            .filter { ($0["Enabled"] as? Bool) ?? true }
            .compactMap { $0["Path"] as? String }
        if beforeTools != afterTools {
            diffs.append(BootKCConfigDiffEntry(
                section: "Misc",
                keyPath: "Misc.Tools",
                before: beforeTools.joined(separator: ", "),
                after: afterTools.joined(separator: ", ")
            ))
        }

        // 3. UEFI.Drivers: disable any erroneous GarnetRecover.efi entry and report it in diffs.
        var disabledUEFIRecoverDrivers: [String] = []
        if var uefi = root["UEFI"] as? [String: Any] {
            var driverDicts: [[String: Any]]?
            if let existing = uefi["Drivers"] as? [[String: Any]] {
                driverDicts = existing
            } else if let legacyNames = uefi["Drivers"] as? [String] {
                driverDicts = legacyNames.map { name -> [String: Any] in
                    ["Arguments": "", "Comment": "", "Enabled": true, "LoadEarly": false, "Path": name]
                }
            }
            if var drivers = driverDicts {
                let beforeEnabled = drivers
                    .filter { ($0["Enabled"] as? Bool) ?? true }
                    .compactMap { $0["Path"] as? String }
                var mutatedDrivers = false
                for idx in drivers.indices {
                    let path = (drivers[idx]["Path"] as? String) ?? ""
                    if (path as NSString).lastPathComponent == recoverToolFilename {
                        let wasEnabled = (drivers[idx]["Enabled"] as? Bool) ?? true
                        if wasEnabled {
                            drivers[idx]["Enabled"] = false
                            disabledUEFIRecoverDrivers.append(path)
                            mutatedDrivers = true
                        }
                    }
                }
                if mutatedDrivers {
                    uefi["Drivers"] = drivers
                    root["UEFI"] = uefi
                    let afterEnabled = drivers
                        .filter { ($0["Enabled"] as? Bool) ?? true }
                        .compactMap { $0["Path"] as? String }
                    diffs.append(BootKCConfigDiffEntry(
                        section: "UEFI",
                        keyPath: "UEFI.Drivers",
                        before: beforeEnabled.joined(separator: ", "),
                        after: afterEnabled.joined(separator: ", ")
                    ))
                }
            }
        }

        // 4. NVRAM: preserve CSR and boot-args until final Full-SIP tightening step.
        let bootGUID = OpenCoreValidator.nvramBootGUID
        var nvram = (root["NVRAM"] as? [String: Any]) ?? [:]
        var nvramAdd = (nvram["Add"] as? [String: Any]) ?? [:]
        var bootDict = (nvramAdd[bootGUID] as? [String: Any]) ?? [:]

        let csrBeforeHex = (bootDict["csr-active-config"] as? Data).map { hexString(from: $0) }
        let existingBootArgs = (bootDict["boot-args"] as? String) ?? ""
        let csrAfterHex: String?
        let bootArgsResult: BootArgScrubResult

        switch csrPolicy {
        case .preserveExisting:
            csrAfterHex = csrBeforeHex
            let tokens = existingBootArgs.split(whereSeparator: { $0.isWhitespace }).map(String.init)
            bootArgsResult = BootArgScrubResult(
                before: existingBootArgs,
                after: existingBootArgs,
                removed: [],
                preserved: tokens
            )
        case .tightenToFullSIPAndScrubBootArgs:
            let csrAfterData = Data([0x00, 0x00, 0x00, 0x00])
            let tightenedHex = hexString(from: csrAfterData)
            bootDict["csr-active-config"] = csrAfterData
            csrAfterHex = tightenedHex
            if csrBeforeHex != tightenedHex {
                diffs.append(BootKCConfigDiffEntry(
                    section: "NVRAM",
                    keyPath: "NVRAM.Add.\(bootGUID).csr-active-config",
                    before: csrBeforeHex ?? "<unset>",
                    after: tightenedHex
                ))
            }

            let scrubbed = scrubBootArgs(existingBootArgs)
            bootDict["boot-args"] = scrubbed.after
            bootArgsResult = scrubbed
            if scrubbed.before != scrubbed.after {
                diffs.append(BootKCConfigDiffEntry(
                    section: "NVRAM",
                    keyPath: "NVRAM.Add.\(bootGUID).boot-args",
                    before: scrubbed.before,
                    after: scrubbed.after
                ))
            }

            nvramAdd[bootGUID] = bootDict
            nvram["Add"] = nvramAdd
            var nvramDelete = (nvram["Delete"] as? [String: Any]) ?? [:]
            var deleteKeys = (nvramDelete[bootGUID] as? [String]) ?? []
            for key in ["boot-args", "csr-active-config"] where !deleteKeys.contains(key) {
                deleteKeys.append(key)
            }
            nvramDelete[bootGUID] = deleteKeys
            nvram["Delete"] = nvramDelete
            root["NVRAM"] = nvram
        }

        let patchedData: Data
        do {
            patchedData = try PropertyListSerialization.data(fromPropertyList: root, format: .xml, options: 0)
        } catch {
            throw BootKCMigrationError.invalidOpenCorePlist("Failed to encode patched plist: \(error)")
        }

        return BootKCOpenCorePatchResult(
            patchedPlistData: patchedData,
            kernelAddOrder: afterKernelOrder,
            miscTools: afterTools,
            disabledUEFIRecoverDrivers: disabledUEFIRecoverDrivers,
            bootArgs: bootArgsResult,
            csrBeforeHex: csrBeforeHex,
            csrAfterHex: csrAfterHex,
            diffs: diffs
        )
    }

    // MARK: - Three-step persisted state machine

    /// Step 1: Stage BootKC kexts onto ESP while keeping CSR unlocked (0x0002 required),
    /// record legacy /Library/Extensions paths as pending purge, and require a reboot.
    public static func planStep1StageBootKC(_ input: BootKCStep1Input) throws -> BootKCMigrationStepPlan {
        guard input.currentState == .notStarted else {
            throw BootKCMigrationError.invalidStateTransition(
                expected: .notStarted,
                actual: input.currentState,
                action: "stage-bootkc"
            )
        }
        let macOSLabel = try validateDarwinMajor(input.darwinMajor)
        let verifiedArtifacts = try verifyPayloadBundle(
            digests: input.payloadDigests,
            includeOptionalHDAUKext: input.includeOptionalHDAUKext
        )
        guard input.espRecovery.recoverEFIPresent else {
            throw BootKCMigrationError.missingRecoverEFI
        }
        guard input.espRecovery.dualSlotRollbackBackupPresent else {
            throw BootKCMigrationError.missingDualSlotRollbackBackup
        }

        let legacyPaths = input.legacyAuxKCExtensionPaths
            .map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }
            .filter { !$0.isEmpty }
        if (input.currentCSRConfig & csrAllowUnrestrictedFSBit) == 0 {
            throw BootKCMigrationError.sfRestrictedBlocksLegacyPurge(
                currentCSRHex: String(format: "%08x", input.currentCSRConfig),
                legacyPaths: legacyPaths
            )
        }

        let openCorePatch = try patchOpenCoreConfig(
            input.openCoreConfigData,
            useAMFIAnchor: input.useAMFIAnchor,
            includeOptionalHDAUKext: input.includeOptionalHDAUKext,
            csrPolicy: .preserveExisting
        )

        let pendingPurge = input.staleAuxKCPresent ? legacyPaths + [GarnetPaths.auxKCPath] : legacyPaths
        let kextsToStage = activeBootKCKexts(includeOptionalHDAUKext: input.includeOptionalHDAUKext)
            .map { "EFI/OC/Kexts/\($0.bundleName)" }

        let steps: [BootKCMigrationStep] = [
            BootKCMigrationStep(
                kind: .preflightVerify,
                summary: "Verify Darwin \(input.darwinMajor) (\(macOSLabel)) and SHA-256 digests for \(verifiedArtifacts.count) BootKC artifacts",
                targetPaths: verifiedArtifacts,
                mutatesSystem: false
            ),
            BootKCMigrationStep(
                kind: .verifyRollbackSlot,
                summary: "Verify GarnetRecover.efi and dual-slot rollback backup at \(input.espRecovery.rollbackSlotPath)",
                targetPaths: [input.espRecovery.rollbackSlotPath, recoverToolFilename],
                mutatesSystem: false
            ),
            BootKCMigrationStep(
                kind: .stageBootKCKexts,
                summary: "Stage Pure BootKC kexts onto EFI/OC/Kexts/ (leaving CSR unchanged)",
                targetPaths: kextsToStage,
                mutatesSystem: true
            ),
            BootKCMigrationStep(
                kind: .patchOpenCoreBootKC,
                summary: "Patch OpenCore Kernel.Add load order and Misc.Tools GarnetRecover.efi without tightening SIP",
                targetPaths: ["EFI/OC/config.plist"],
                mutatesSystem: true
            ),
            BootKCMigrationStep(
                kind: .markLegacyPendingPurge,
                summary: "Record legacy /Library/Extensions Garnet kexts as pending purge after BootKC boot verification",
                targetPaths: pendingPurge,
                mutatesSystem: false
            ),
            BootKCMigrationStep(
                kind: .rebootRequired,
                summary: "Reboot to verify Garnet,BootKCLateBind=armed and GarnetAccel ARMED before purging legacy AuxKC",
                targetPaths: [],
                mutatesSystem: false
            )
        ]
        try validateStepOrder(steps)

        let nextState = BootKCMigrationPersistedState(
            state: .bootKCStagedPendingReboot,
            darwinMajor: input.darwinMajor,
            useAMFIAnchor: input.useAMFIAnchor,
            includeOptionalHDAUKext: input.includeOptionalHDAUKext,
            pendingLegacyPurgePaths: pendingPurge,
            lastUpdatedISO8601: iso8601Now()
        )
        let diffSummary = openCorePatch.diffs.map { "\($0.keyPath): [\($0.before)] -> [\($0.after)]" }

        return BootKCMigrationStepPlan(
            dryRun: input.dryRun,
            darwinMajor: input.darwinMajor,
            macOSLabel: macOSLabel,
            darwin24UntestedWarning: darwin24UntestedWarning(for: input.darwinMajor),
            fromState: input.currentState,
            nextState: nextState,
            requiresReboot: true,
            steps: steps,
            verifiedArtifacts: verifiedArtifacts,
            legacyPathsToPurge: pendingPurge,
            bootKCKextsToStage: kextsToStage,
            openCorePatch: openCorePatch,
            diffSummary: diffSummary
        )
    }

    /// Step 2: Verify BootKC is live (`Garnet,BootKCLateBind=armed` and `GarnetAccel` `ARMED`),
    /// verify/install Tier 1 userspace, and purge legacy AuxKC while CSR 0x0002 is still active.
    public static func planStep2VerifyAndPurgeLegacy(_ input: BootKCStep2Input) throws -> BootKCMigrationStepPlan {
        guard input.persistedState.state == .bootKCStagedPendingReboot else {
            throw BootKCMigrationError.invalidStateTransition(
                expected: .bootKCStagedPendingReboot,
                actual: input.persistedState.state,
                action: "verify-and-purge-legacy"
            )
        }
        let macOSLabel = try validateDarwinMajor(input.persistedState.darwinMajor)

        guard input.liveVerification.isBootKCArmed else {
            throw BootKCMigrationError.liveVerificationFailed(
                detail: "Expected Garnet,BootKCLateBind=armed, got '\(input.liveVerification.bootKCLateBindStatus)'",
                rollbackGuidance: rollbackGuidance
            )
        }
        guard input.liveVerification.isAccelArmed else {
            throw BootKCMigrationError.liveVerificationFailed(
                detail: "Expected GarnetAccel verdict ARMED, got '\(input.liveVerification.accelVerdict)'",
                rollbackGuidance: rollbackGuidance
            )
        }

        let purgeTargets = input.persistedState.pendingLegacyPurgePaths
        if (input.currentCSRConfig & csrAllowUnrestrictedFSBit) == 0 {
            throw BootKCMigrationError.sfRestrictedBlocksLegacyPurge(
                currentCSRHex: String(format: "%08x", input.currentCSRConfig),
                legacyPaths: purgeTargets
            )
        }

        let steps: [BootKCMigrationStep] = [
            BootKCMigrationStep(
                kind: .verifyBootKCArmed,
                summary: "Confirmed live Garnet,BootKCLateBind=armed and GarnetAccel ARMED",
                targetPaths: [],
                mutatesSystem: false
            ),
            BootKCMigrationStep(
                kind: .verifyTier1Userspace,
                summary: "Install or verify Tier 1 userspace bundles while FS protections remain unlocked",
                targetPaths: input.tier1BundlePaths,
                mutatesSystem: !input.tier1BundlePaths.isEmpty
            ),
            BootKCMigrationStep(
                kind: .purgeLegacyAuxKC,
                summary: "Purge legacy /Library/Extensions Garnet kexts and rebuild AuxKC via SystemDiskInstaller.rebuildAuxKC",
                targetPaths: purgeTargets,
                mutatesSystem: !purgeTargets.isEmpty
            ),
            BootKCMigrationStep(
                kind: .rebootRequired,
                summary: "Reboot to verify clean BootKC boot and Garnet,Tier=full before tightening SIP to 0x00000000",
                targetPaths: [],
                mutatesSystem: false
            )
        ]
        try validateStepOrder(steps)

        let nextState = BootKCMigrationPersistedState(
            state: .legacyPurgedPendingReboot,
            darwinMajor: input.persistedState.darwinMajor,
            useAMFIAnchor: input.persistedState.useAMFIAnchor,
            includeOptionalHDAUKext: input.persistedState.includeOptionalHDAUKext,
            pendingLegacyPurgePaths: [],
            lastUpdatedISO8601: iso8601Now()
        )
        let summary = purgeTargets.isEmpty
            ? ["Verified BootKC armed; no legacy AuxKC kexts remaining"]
            : ["Purge legacy AuxKC before SIP tightening: \(purgeTargets.joined(separator: ", "))"]

        return BootKCMigrationStepPlan(
            dryRun: input.dryRun,
            darwinMajor: input.persistedState.darwinMajor,
            macOSLabel: macOSLabel,
            darwin24UntestedWarning: darwin24UntestedWarning(for: input.persistedState.darwinMajor),
            fromState: input.persistedState.state,
            nextState: nextState,
            requiresReboot: true,
            steps: steps,
            verifiedArtifacts: [],
            legacyPathsToPurge: purgeTargets,
            bootKCKextsToStage: [],
            openCorePatch: nil,
            diffSummary: summary
        )
    }

    /// Step 3: Only after BootKC is armed, legacy AuxKC is absent, and Garnet,Tier=full is confirmed,
    /// tighten csr-active-config to 0x00000000 and scrub allowlisted legacy boot-args.
    public static func planStep3TightenFullSIP(_ input: BootKCStep3Input) throws -> BootKCMigrationStepPlan {
        guard input.persistedState.state == .legacyPurgedPendingReboot else {
            throw BootKCMigrationError.invalidStateTransition(
                expected: .legacyPurgedPendingReboot,
                actual: input.persistedState.state,
                action: "tighten-full-sip"
            )
        }
        let macOSLabel = try validateDarwinMajor(input.persistedState.darwinMajor)
        guard input.espRecovery.recoverEFIPresent else {
            throw BootKCMigrationError.missingRecoverEFI
        }
        guard input.espRecovery.dualSlotRollbackBackupPresent else {
            throw BootKCMigrationError.missingDualSlotRollbackBackup
        }

        guard input.liveVerification.isBootKCArmed else {
            throw BootKCMigrationError.liveVerificationFailed(
                detail: "Expected Garnet,BootKCLateBind=armed, got '\(input.liveVerification.bootKCLateBindStatus)'",
                rollbackGuidance: rollbackGuidance
            )
        }
        guard input.liveVerification.isAccelArmed else {
            throw BootKCMigrationError.liveVerificationFailed(
                detail: "Expected GarnetAccel verdict ARMED, got '\(input.liveVerification.accelVerdict)'",
                rollbackGuidance: rollbackGuidance
            )
        }
        guard input.liveVerification.isTierFull else {
            throw BootKCMigrationError.liveVerificationFailed(
                detail: "Expected Garnet,Tier=full before tightening SIP, got '\(input.liveVerification.garnetTier)'",
                rollbackGuidance: rollbackGuidance
            )
        }
        guard !input.liveVerification.legacyAuxKCPresent else {
            throw BootKCMigrationError.liveVerificationFailed(
                detail: "Legacy AuxKC Garnet kexts are still present; refusing to tighten SIP to 0x00000000",
                rollbackGuidance: rollbackGuidance
            )
        }

        let openCorePatch = try patchOpenCoreConfig(
            input.openCoreConfigData,
            useAMFIAnchor: input.persistedState.useAMFIAnchor,
            includeOptionalHDAUKext: input.persistedState.includeOptionalHDAUKext,
            csrPolicy: .tightenToFullSIPAndScrubBootArgs
        )

        let steps: [BootKCMigrationStep] = [
            BootKCMigrationStep(
                kind: .verifyTierFull,
                summary: "Confirmed live Garnet,BootKCLateBind=armed, GarnetAccel ARMED, Garnet,Tier=full, and clean AuxKC",
                targetPaths: [],
                mutatesSystem: false
            ),
            BootKCMigrationStep(
                kind: .tightenSip,
                summary: "Set csr-active-config to 00000000 (Full SIP) and scrub allowlisted legacy boot-args",
                targetPaths: ["EFI/OC/config.plist"],
                mutatesSystem: true
            ),
            BootKCMigrationStep(
                kind: .rebootRequired,
                summary: "Reboot under Full SIP (0x00000000) and run Full-SIP + AMFI smoke verification",
                targetPaths: [],
                mutatesSystem: false
            )
        ]
        try validateStepOrder(steps)

        let nextState = BootKCMigrationPersistedState(
            state: .completed,
            darwinMajor: input.persistedState.darwinMajor,
            useAMFIAnchor: input.persistedState.useAMFIAnchor,
            includeOptionalHDAUKext: input.persistedState.includeOptionalHDAUKext,
            pendingLegacyPurgePaths: [],
            lastUpdatedISO8601: iso8601Now()
        )
        let diffSummary = openCorePatch.diffs.map { "\($0.keyPath): [\($0.before)] -> [\($0.after)]" }

        return BootKCMigrationStepPlan(
            dryRun: input.dryRun,
            darwinMajor: input.persistedState.darwinMajor,
            macOSLabel: macOSLabel,
            darwin24UntestedWarning: darwin24UntestedWarning(for: input.persistedState.darwinMajor),
            fromState: input.persistedState.state,
            nextState: nextState,
            requiresReboot: true,
            steps: steps,
            verifiedArtifacts: [],
            legacyPathsToPurge: [],
            bootKCKextsToStage: [],
            openCorePatch: openCorePatch,
            diffSummary: diffSummary
        )
    }

    // MARK: - Secure state persistence (root-owned, O_NOFOLLOW)

    public static func loadPersistedState(
        from path: String = stateFilePath,
        requireRootOwnership: Bool = true
    ) throws -> BootKCMigrationPersistedState? {
        var parentSt = stat()
        let parentPath = (path as NSString).deletingLastPathComponent
        if !parentPath.isEmpty, Darwin.lstat(parentPath, &parentSt) == 0 {
            if (parentSt.st_mode & S_IFMT) == S_IFLNK {
                throw BootKCMigrationError.statePersistenceFailed("Refusing symlink parent directory: \(parentPath)")
            }
        }

        let fd = Darwin.open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)
        if fd < 0 {
            let err = errno
            if err == ENOENT {
                return nil
            }
            if err == ELOOP {
                throw BootKCMigrationError.statePersistenceFailed("Refusing symlink migration state file: \(path)")
            }
            throw BootKCMigrationError.statePersistenceFailed("Cannot open migration state \(path): errno \(err)")
        }
        defer { Darwin.close(fd) }

        var st = stat()
        guard Darwin.fstat(fd, &st) == 0 else {
            throw BootKCMigrationError.statePersistenceFailed("fstat failed on \(path): errno \(errno)")
        }
        guard (st.st_mode & S_IFMT) == S_IFREG else {
            throw BootKCMigrationError.statePersistenceFailed("Migration state path is not a regular file: \(path)")
        }
        if requireRootOwnership {
            guard st.st_uid == 0 else {
                throw BootKCMigrationError.statePersistenceFailed("Migration state file must be owned by root (uid=0): \(path)")
            }
            guard (st.st_mode & 0o022) == 0 else {
                throw BootKCMigrationError.statePersistenceFailed("Migration state file must not be group/world writable: \(path)")
            }
        }
        guard st.st_size >= 0 && st.st_size <= 65536 else {
            throw BootKCMigrationError.statePersistenceFailed("Migration state file size out of range: \(st.st_size)")
        }

        var data = Data()
        var buf = [UInt8](repeating: 0, count: 4096)
        while true {
            let n = Darwin.read(fd, &buf, buf.count)
            if n < 0 {
                if errno == EINTR { continue }
                throw BootKCMigrationError.statePersistenceFailed("Read failed on \(path): errno \(errno)")
            }
            if n == 0 { break }
            data.append(contentsOf: buf[0..<n])
        }

        do {
            return try JSONDecoder().decode(BootKCMigrationPersistedState.self, from: data)
        } catch {
            throw BootKCMigrationError.statePersistenceFailed("Failed to decode migration state JSON: \(error)")
        }
    }

    public static func savePersistedState(
        _ state: BootKCMigrationPersistedState,
        to path: String = stateFilePath,
        requireRootOwnership: Bool = true
    ) throws {
        if requireRootOwnership && Darwin.geteuid() != 0 {
            throw BootKCMigrationError.statePersistenceFailed("Writing migration state requires root privileges (euid=0)")
        }
        let parentPath = (path as NSString).deletingLastPathComponent
        var parentSt = stat()
        if Darwin.lstat(parentPath, &parentSt) == 0 {
            guard (parentSt.st_mode & S_IFMT) == S_IFDIR else {
                throw BootKCMigrationError.statePersistenceFailed("Migration state parent is not a regular directory: \(parentPath)")
            }
        } else {
            do {
                try FileManager.default.createDirectory(atPath: parentPath, withIntermediateDirectories: true)
            } catch {
                throw BootKCMigrationError.statePersistenceFailed("Cannot create state directory \(parentPath): \(error)")
            }
        }

        var existingSt = stat()
        if Darwin.lstat(path, &existingSt) == 0 {
            guard (existingSt.st_mode & S_IFMT) == S_IFREG else {
                throw BootKCMigrationError.statePersistenceFailed("Refusing to overwrite non-regular/symlink path: \(path)")
            }
        }

        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        let payload: Data
        do {
            payload = try encoder.encode(state)
        } catch {
            throw BootKCMigrationError.statePersistenceFailed("Failed to encode migration state JSON: \(error)")
        }

        let tmpPath = path + ".tmp.\(UUID().uuidString)"
        let fd = Darwin.open(tmpPath, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode_t(0o644))
        guard fd >= 0 else {
            throw BootKCMigrationError.statePersistenceFailed("Cannot create temp state file \(tmpPath): errno \(errno)")
        }

        var committed = false
        defer {
            Darwin.close(fd)
            if !committed {
                _ = Darwin.unlink(tmpPath)
            }
        }

        try payload.withUnsafeBytes { rawBuf in
            guard let base = rawBuf.baseAddress else { return }
            var written = 0
            while written < rawBuf.count {
                let n = Darwin.write(fd, base.advanced(by: written), rawBuf.count - written)
                if n < 0 {
                    if errno == EINTR { continue }
                    throw BootKCMigrationError.statePersistenceFailed("Write failed on \(tmpPath): errno \(errno)")
                }
                written += n
            }
        }
        _ = Darwin.fsync(fd)
        guard Darwin.rename(tmpPath, path) == 0 else {
            throw BootKCMigrationError.statePersistenceFailed("Atomic rename to \(path) failed: errno \(errno)")
        }
        committed = true
    }

    public static func sha256Hex(of data: Data) -> String {
        SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
    }

    // MARK: - Private helpers

    private static func arrangeBootKCKernelAdd(
        _ entries: [[String: Any]],
        useAMFIAnchor: Bool,
        includeOptionalHDAUKext: Bool
    ) throws -> [[String: Any]] {
        var managedGarnetNames: Set<String> = Set(coreBootKCKexts.map(\.bundleName))
        if includeOptionalHDAUKext {
            managedGarnetNames.insert(optionalHDAUKext.bundleName)
        }

        // First select Lilu.kext if AMFIAnchor mode is active (fail closed if missing).
        var liluChosenIdx: Int?
        if useAMFIAnchor {
            for (idx, entry) in entries.enumerated() {
                let base = bundleBaseName(entry)
                guard base == "Lilu.kext" else { continue }
                let enabled = (entry["Enabled"] as? Bool) == true
                if enabled {
                    liluChosenIdx = idx
                    break
                }
                if liluChosenIdx == nil {
                    liluChosenIdx = idx
                }
            }
            guard liluChosenIdx != nil else {
                throw BootKCMigrationError.missingRequiredLiluEntry
            }
        }

        var liluEntry: [String: Any]?
        var amfiEntry: [String: Any]?
        var injEntry: [String: Any]?
        var preserved: [[String: Any]] = []
        var firstGarnetPreservedSlot: Int?

        for (idx, rawEntry) in entries.enumerated() {
            var entry = rawEntry
            let base = bundleBaseName(entry)

            if retiredKextBundleNames.contains(base) {
                entry["Enabled"] = false
                preserved.append(entry)
                continue
            }

            if useAMFIAnchor {
                if base == "Lilu.kext" && idx == liluChosenIdx {
                    entry["Enabled"] = true
                    liluEntry = entry
                    continue
                }
                if base == "AMFIAnchor.kext" {
                    if amfiEntry == nil {
                        entry["BundlePath"] = "AMFIAnchor.kext"
                        entry["Enabled"] = true
                        entry["ExecutablePath"] = "Contents/MacOS/AMFIAnchor"
                        entry["PlistPath"] = "Contents/Info.plist"
                        entry["MinKernel"] = "20.0.0"
                        entry["MaxKernel"] = bootKCMaxKernel
                        amfiEntry = entry
                    }
                    continue
                }
                if base == "GarnetAnchorInjector.kext" {
                    if injEntry == nil {
                        entry["BundlePath"] = "GarnetAnchorInjector.kext"
                        entry["Enabled"] = true
                        entry["ExecutablePath"] = ""
                        entry["PlistPath"] = "Contents/Info.plist"
                        entry["MinKernel"] = bootKCMinKernel
                        entry["MaxKernel"] = bootKCMaxKernel
                        injEntry = entry
                    }
                    continue
                }
            }

            if managedGarnetNames.contains(base) {
                if firstGarnetPreservedSlot == nil {
                    firstGarnetPreservedSlot = preserved.count
                }
                continue
            }

            preserved.append(entry)
        }

        // Preserve relative order of user kexts, ensuring SMCGarnetGPU.kext stays after VirtualSMC.kext if both exist.
        if let vsmcIdx = preserved.firstIndex(where: { bundleBaseName($0) == "VirtualSMC.kext" }),
           let smcGarnetIdx = preserved.firstIndex(where: { bundleBaseName($0) == "SMCGarnetGPU.kext" }),
           smcGarnetIdx < vsmcIdx {
            let moved = preserved.remove(at: smcGarnetIdx)
            let newVsmcIdx = preserved.firstIndex(where: { bundleBaseName($0) == "VirtualSMC.kext" }) ?? preserved.count - 1
            preserved.insert(moved, at: newVsmcIdx + 1)
            if let slot = firstGarnetPreservedSlot, slot <= newVsmcIdx + 1 {
                firstGarnetPreservedSlot = newVsmcIdx + 2
            }
        }

        var result: [[String: Any]] = []
        if useAMFIAnchor {
            let finalLilu = liluEntry!
            let finalAmfi: [String: Any] = amfiEntry ?? [
                "Arch": "x86_64",
                "BundlePath": "AMFIAnchor.kext",
                "Comment": "AMFIAnchor trust-anchor engine",
                "Enabled": true,
                "ExecutablePath": "Contents/MacOS/AMFIAnchor",
                "MaxKernel": bootKCMaxKernel,
                "MinKernel": "20.0.0",
                "PlistPath": "Contents/Info.plist"
            ]
            let finalInj: [String: Any] = injEntry ?? [
                "Arch": "x86_64",
                "BundlePath": "GarnetAnchorInjector.kext",
                "Comment": "Garnet Root CA public trust anchor (codeless)",
                "Enabled": true,
                "ExecutablePath": "",
                "MaxKernel": bootKCMaxKernel,
                "MinKernel": bootKCMinKernel,
                "PlistPath": "Contents/Info.plist"
            ]
            result.append(contentsOf: [finalLilu, finalAmfi, finalInj])
        }

        let anchorPrefixCount = result.count
        result.append(contentsOf: preserved)

        // Ensure Garnet BootKC stack is inserted after anchor prefix and after VirtualSMC / SMCGarnetGPU.
        var minInsertIdx = anchorPrefixCount
        for (idx, entry) in result.enumerated() {
            let base = bundleBaseName(entry)
            if base == "VirtualSMC.kext" || base == "SMCGarnetGPU.kext" || base == "Lilu.kext" {
                minInsertIdx = max(minInsertIdx, idx + 1)
            }
        }

        let garnetEntries: [[String: Any]] = activeBootKCKexts(includeOptionalHDAUKext: includeOptionalHDAUKext).map { spec in
            [
                "Arch": "x86_64",
                "BundlePath": spec.bundleName,
                "Comment": spec.comment,
                "Enabled": true,
                "ExecutablePath": spec.executablePath,
                "MaxKernel": bootKCMaxKernel,
                "MinKernel": bootKCMinKernel,
                "PlistPath": spec.plistPath
            ]
        }

        let insertIdx: Int
        if let existingSlot = firstGarnetPreservedSlot {
            insertIdx = max(minInsertIdx, min(anchorPrefixCount + existingSlot, result.count))
        } else {
            insertIdx = result.count
        }
        result.insert(contentsOf: garnetEntries, at: insertIdx)
        return result
    }

    private static func bundleBaseName(_ entry: [String: Any]) -> String {
        (((entry["BundlePath"] as? String) ?? "") as NSString).lastPathComponent
    }

    private static func verifyRequiredKextCoverage(verifiedArtifacts: [String], includeOptionalHDAUKext: Bool) throws {
        let artifactSet = Set(verifiedArtifacts)
        for spec in activeBootKCKexts(includeOptionalHDAUKext: includeOptionalHDAUKext) {
            let present = artifactSet.contains(spec.bundleName)
                || verifiedArtifacts.contains(where: { $0.hasPrefix(spec.bundleName + "/") })
            guard present else {
                throw BootKCMigrationError.missingRequiredKext(spec.bundleName)
            }
        }
    }

    private static func isLegacyBootArgToScrub(_ token: String) -> Bool {
        let lower = token.lowercased()
        if lower == "amfi=0x80" || lower.hasPrefix("amfi=") || lower == "amfi_get_out_of_my_way=1" {
            return true
        }
        if lower == "garnet-aux"
            || lower.hasPrefix("garnet-aux=")
            || lower.hasPrefix("garnet-aux-")
            || lower.hasPrefix("garnet-auxkc") {
            return true
        }
        return lower.hasPrefix("rdna4-") || lower.hasPrefix("rdna4bringup")
    }

    private static func isValidSHA256Hex(_ hex: String) -> Bool {
        hex.utf8.count == 64 && hex.utf8.allSatisfy { ($0 >= 48 && $0 <= 57) || ($0 >= 97 && $0 <= 102) }
    }

    private static func hexString(from data: Data) -> String {
        data.map { String(format: "%02x", $0) }.joined()
    }

    private static func iso8601Now() -> String {
        ISO8601DateFormatter().string(from: Date())
    }
}
