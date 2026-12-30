import Foundation
import CryptoKit
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif

public enum ChannelReleaseError: Error, CustomStringConvertible, Equatable, Sendable {
    case invalidVersionJSON(String)
    case invalidVersionString(String)
    case invalidManifest(String)
    case invalidSHA256Sums(String)
    case pathTraversalRefused(String)
    case symlinkRefused(String)
    case missingFile(String)
    case digestMismatch(path: String, expected: String, actual: String)
    case uncoveredFiles([String])
    case cloudKeyForbidden(String)
    case unsafeCADirectory(String)
    case invalidCommonName(String)
    case missingRequiredSignableTargets([String])
    case invalidSignableTarget(String)

    public var description: String {
        switch self {
        case .invalidVersionJSON(let msg): return "Invalid VERSION.json: \(msg)"
        case .invalidVersionString(let raw): return "Invalid release version string: \(raw)"
        case .invalidManifest(let msg): return "Invalid MANIFEST.txt: \(msg)"
        case .invalidSHA256Sums(let msg): return "Invalid SHA256SUMS: \(msg)"
        case .pathTraversalRefused(let path): return "Refusing path traversal entry: \(path)"
        case .symlinkRefused(let path): return "Refusing symbolic link path: \(path)"
        case .missingFile(let path): return "Missing payload file: \(path)"
        case .digestMismatch(let path, let expected, let actual):
            return "SHA-256 mismatch for \(path): expected \(expected), got \(actual)"
        case .uncoveredFiles(let files):
            return "Files not covered by SHA256SUMS: \(files.joined(separator: ", "))"
        case .cloudKeyForbidden(let msg): return "Local CA forbids cloud or remote keys: \(msg)"
        case .unsafeCADirectory(let msg): return "Unsafe local CA directory: \(msg)"
        case .invalidCommonName(let msg): return "Invalid local CA common name prefix: \(msg)"
        case .missingRequiredSignableTargets(let names):
            return "Local CA signing plan missing required Full-AMFI targets: \(names.joined(separator: ", "))"
        case .invalidSignableTarget(let msg): return "Invalid signable target: \(msg)"
        }
    }
}

public enum ReleaseChannel: String, Codable, CaseIterable, Equatable, Sendable {
    case stable = "stable"
    case beta = "beta"
    case cuttingEdge = "cutting-edge"

    public var displayName: String {
        switch self {
        case .stable: return "Stable"
        case .beta: return "Beta"
        case .cuttingEdge: return "Cutting Edge"
        }
    }
}

public struct GarnetSemVerTriplet: Codable, Equatable, Comparable, Sendable {
    public let major: Int
    public let minor: Int
    public let patch: Int

    public init(major: Int, minor: Int, patch: Int) {
        self.major = major
        self.minor = minor
        self.patch = patch
    }

    public var stringValue: String { "\(major).\(minor).\(patch)" }

    public static func < (lhs: GarnetSemVerTriplet, rhs: GarnetSemVerTriplet) -> Bool {
        if lhs.major != rhs.major { return lhs.major < rhs.major }
        if lhs.minor != rhs.minor { return lhs.minor < rhs.minor }
        return lhs.patch < rhs.patch
    }
}

public struct GarnetABIVersions: Codable, Equatable, Sendable {
    public let nativeGrnt: String
    public let metalOps: Int
    public let displayOps: Int?
    public let m2vrtAbi: Int
    public let fxPlugin: Int
    public let coreHwOps: Int?

    public init(
        nativeGrnt: String,
        metalOps: Int,
        displayOps: Int? = nil,
        m2vrtAbi: Int,
        fxPlugin: Int,
        coreHwOps: Int? = nil
    ) {
        self.nativeGrnt = nativeGrnt
        self.metalOps = metalOps
        self.displayOps = displayOps
        self.m2vrtAbi = m2vrtAbi
        self.fxPlugin = fxPlugin
        self.coreHwOps = coreHwOps
    }

    enum CodingKeys: String, CodingKey {
        case nativeGrnt = "native_grnt"
        case metalOps = "metal_ops"
        case displayOps = "display_ops"
        case m2vrtAbi = "m2vrt_abi"
        case xlateV4 = "xlate_v4"
        case fxPlugin = "fx_plugin"
        case coreHwOps = "core_hw_ops"
    }

    public init(from decoder: Decoder) throws {
        let container = try decoder.container(keyedBy: CodingKeys.self)
        self.nativeGrnt = try container.decode(String.self, forKey: .nativeGrnt)
        self.metalOps = try container.decode(Int.self, forKey: .metalOps)
        self.displayOps = try container.decodeIfPresent(Int.self, forKey: .displayOps)
        // Prefer m2vrt_abi; accept legacy xlate_v4 for v0.2.x release manifests.
        if let m2vrt = try container.decodeIfPresent(Int.self, forKey: .m2vrtAbi) {
            self.m2vrtAbi = m2vrt
        } else if let legacy = try container.decodeIfPresent(Int.self, forKey: .xlateV4) {
            self.m2vrtAbi = legacy
        } else {
            throw DecodingError.keyNotFound(
                CodingKeys.m2vrtAbi,
                DecodingError.Context(
                    codingPath: decoder.codingPath,
                    debugDescription: "Missing required abi.m2vrt_abi (or legacy abi.xlate_v4)"
                )
            )
        }
        self.fxPlugin = try container.decode(Int.self, forKey: .fxPlugin)
        self.coreHwOps = try container.decodeIfPresent(Int.self, forKey: .coreHwOps)
    }

    public func encode(to encoder: Encoder) throws {
        var container = encoder.container(keyedBy: CodingKeys.self)
        try container.encode(nativeGrnt, forKey: .nativeGrnt)
        try container.encode(metalOps, forKey: .metalOps)
        try container.encodeIfPresent(displayOps, forKey: .displayOps)
        try container.encode(m2vrtAbi, forKey: .m2vrtAbi)
        try container.encode(fxPlugin, forKey: .fxPlugin)
        try container.encodeIfPresent(coreHwOps, forKey: .coreHwOps)
    }
}

public struct GarnetVersionManifest: Codable, Equatable, Sendable {
    public static let expectedSchema = "garnet-version-v1"

    public let schema: String
    public let semver: GarnetSemVerTriplet
    public let channel: ReleaseChannel
    public let prerelease: String
    public let bundleBuild: Int
    public let abi: GarnetABIVersions
    public let minDarwinKernel: String
    public let maxDarwinKernel: String

    public init(
        schema: String = GarnetVersionManifest.expectedSchema,
        semver: GarnetSemVerTriplet,
        channel: ReleaseChannel,
        prerelease: String,
        bundleBuild: Int,
        abi: GarnetABIVersions,
        minDarwinKernel: String,
        maxDarwinKernel: String
    ) {
        self.schema = schema
        self.semver = semver
        self.channel = channel
        self.prerelease = prerelease
        self.bundleBuild = bundleBuild
        self.abi = abi
        self.minDarwinKernel = minDarwinKernel
        self.maxDarwinKernel = maxDarwinKernel
    }

    enum CodingKeys: String, CodingKey {
        case schema
        case semver
        case channel
        case prerelease
        case bundleBuild = "bundle_build"
        case abi
        case minDarwinKernel = "min_darwin_kernel"
        case maxDarwinKernel = "max_darwin_kernel"
    }

    public var displayVersion: String {
        prerelease.isEmpty ? semver.stringValue : "\(semver.stringValue)-\(prerelease)"
    }

    public func releaseVersion() throws -> GarnetReleaseVersion {
        try GarnetReleaseVersion.parse(displayVersion)
    }
}

public struct ReleaseManifestInfo: Codable, Equatable, Sendable {
    public let format: String?
    public let channel: ReleaseChannel?
    public let displayVersion: String?
    public let targetSilicon: String?
    public let fields: [String: String]

    public init(
        format: String?,
        channel: ReleaseChannel?,
        displayVersion: String?,
        targetSilicon: String?,
        fields: [String: String]
    ) {
        self.format = format
        self.channel = channel
        self.displayVersion = displayVersion
        self.targetSilicon = targetSilicon
        self.fields = fields
    }
}

public struct SHA256SumEntry: Codable, Equatable, Sendable {
    public let digestHex: String
    public let relativePath: String

    public init(digestHex: String, relativePath: String) {
        self.digestHex = digestHex
        self.relativePath = relativePath
    }
}

public struct SHA256VerificationReport: Codable, Equatable, Sendable {
    public let rootPath: String
    public let verifiedFiles: [String]
    public let fileCount: Int

    public init(rootPath: String, verifiedFiles: [String]) {
        self.rootPath = rootPath
        self.verifiedFiles = verifiedFiles
        self.fileCount = verifiedFiles.count
    }
}

public struct CuttingEdgeStamp: Codable, Equatable, Comparable, Sendable {
    public let dateYYYYMMDD: Int
    public let gitSha: String

    public init(dateYYYYMMDD: Int, gitSha: String) {
        self.dateYYYYMMDD = dateYYYYMMDD
        self.gitSha = gitSha
    }

    public static func < (lhs: CuttingEdgeStamp, rhs: CuttingEdgeStamp) -> Bool {
        lhs.dateYYYYMMDD != rhs.dateYYYYMMDD ? lhs.dateYYYYMMDD < rhs.dateYYYYMMDD : lhs.gitSha < rhs.gitSha
    }
}

public struct GarnetReleaseVersion: Codable, Equatable, Comparable, Sendable {
    public let major: Int
    public let minor: Int
    public let patch: Int
    public let prerelease: String
    public let ceStamp: CuttingEdgeStamp?

    public init(
        major: Int,
        minor: Int,
        patch: Int,
        prerelease: String = "",
        ceStamp: CuttingEdgeStamp? = nil
    ) {
        self.major = major
        self.minor = minor
        self.patch = patch
        self.prerelease = prerelease
        self.ceStamp = ceStamp
    }

    public var canonicalString: String {
        prerelease.isEmpty ? "\(major).\(minor).\(patch)" : "\(major).\(minor).\(patch)-\(prerelease)"
    }

    private static func parseNonNegativeSemVerInt(_ part: Substring) -> Int? {
        guard !part.isEmpty,
              part.utf8.allSatisfy({ $0 >= 48 && $0 <= 57 }),
              !(part.count > 1 && part.first == "0") else {
            return nil
        }
        return Int(part)
    }

    /// Parses compact Apple-style prerelease suffixes attached to the patch component
    /// (e.g. `2b3` -> `(2, "beta.3")`, `2a1` -> `(2, "alpha.1")`, `2rc1` -> `(2, "rc.1")`, `2d1` -> `(2, "dev.1")`).
    private static func parsePatchAndCompactPrerelease(_ part: Substring) -> (patch: Int, prerelease: String)? {
        guard !part.isEmpty else { return nil }
        var digitEnd = part.startIndex
        while digitEnd < part.endIndex {
            let b = part[digitEnd].asciiValue
            if let b, b >= 48 && b <= 57 {
                digitEnd = part.index(after: digitEnd)
            } else {
                break
            }
        }
        let patchSlice = part[..<digitEnd]
        guard let patchNum = parseNonNegativeSemVerInt(patchSlice) else { return nil }
        if digitEnd == part.endIndex {
            return (patchNum, "")
        }
        let suffix = part[digitEnd...]
        let normalizedPrefix: String
        let numSlice: Substring
        if suffix.hasPrefix("rc") {
            normalizedPrefix = "rc"
            numSlice = suffix.dropFirst(2)
        } else if suffix.hasPrefix("a") {
            normalizedPrefix = "alpha"
            numSlice = suffix.dropFirst(1)
        } else if suffix.hasPrefix("b") {
            normalizedPrefix = "beta"
            numSlice = suffix.dropFirst(1)
        } else if suffix.hasPrefix("d") {
            normalizedPrefix = "dev"
            numSlice = suffix.dropFirst(1)
        } else {
            return nil
        }
        guard parseNonNegativeSemVerInt(numSlice) != nil else { return nil }
        return (patchNum, "\(normalizedPrefix).\(numSlice)")
    }

    public static func parse(_ raw: String) throws -> GarnetReleaseVersion {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { throw ChannelReleaseError.invalidVersionString(raw) }
        let body = trimmed.hasPrefix("v") ? String(trimmed.dropFirst()) : trimmed
        let mainAndPre = body.split(separator: "-", maxSplits: 1, omittingEmptySubsequences: false)
        let coreParts = mainAndPre[0].split(separator: ".", omittingEmptySubsequences: false)
        guard coreParts.count == 3 else { throw ChannelReleaseError.invalidVersionString(raw) }

        guard let major = parseNonNegativeSemVerInt(coreParts[0]),
              let minor = parseNonNegativeSemVerInt(coreParts[1]) else {
            throw ChannelReleaseError.invalidVersionString(raw)
        }

        let patch: Int
        let prerelease: String
        var ceStamp: CuttingEdgeStamp?
        if mainAndPre.count == 2 {
            guard let p = parseNonNegativeSemVerInt(coreParts[2]) else {
                throw ChannelReleaseError.invalidVersionString(raw)
            }
            patch = p
            let pre = String(mainAndPre[1])
            guard !pre.isEmpty else { throw ChannelReleaseError.invalidVersionString(raw) }
            let preIds = pre.split(separator: ".", omittingEmptySubsequences: false)
            for id in preIds {
                guard !id.isEmpty, id.utf8.allSatisfy({
                    ($0 >= 48 && $0 <= 57) || ($0 >= 65 && $0 <= 90) || ($0 >= 97 && $0 <= 122) || $0 == 45
                }) else {
                    throw ChannelReleaseError.invalidVersionString(raw)
                }
            }
            if preIds.first.map(String.init) == "ce" {
                guard preIds.count == 3 else { throw ChannelReleaseError.invalidVersionString(raw) }
                let dateStr = String(preIds[1])
                let shaStr = String(preIds[2])
                guard dateStr.utf8.count == 8,
                      dateStr.utf8.allSatisfy({ $0 >= 48 && $0 <= 57 }),
                      let dateInt = Int(dateStr),
                      let month = Int(dateStr.dropFirst(4).prefix(2)),
                      let day = Int(dateStr.dropFirst(6).prefix(2)),
                      (1...12).contains(month),
                      (1...31).contains(day),
                      (7...40).contains(shaStr.utf8.count),
                      shaStr.utf8.allSatisfy({ ($0 >= 48 && $0 <= 57) || ($0 >= 97 && $0 <= 102) }) else {
                    throw ChannelReleaseError.invalidVersionString(raw)
                }
                ceStamp = CuttingEdgeStamp(dateYYYYMMDD: dateInt, gitSha: shaStr)
            }
            prerelease = pre
        } else {
            guard let parsedPatch = parsePatchAndCompactPrerelease(coreParts[2]) else {
                throw ChannelReleaseError.invalidVersionString(raw)
            }
            patch = parsedPatch.patch
            prerelease = parsedPatch.prerelease
        }

        return GarnetReleaseVersion(
            major: major,
            minor: minor,
            patch: patch,
            prerelease: prerelease,
            ceStamp: ceStamp
        )
    }

    public static func < (lhs: GarnetReleaseVersion, rhs: GarnetReleaseVersion) -> Bool {
        if lhs.major != rhs.major { return lhs.major < rhs.major }
        if lhs.minor != rhs.minor { return lhs.minor < rhs.minor }
        if lhs.patch != rhs.patch { return lhs.patch < rhs.patch }
        if lhs.prerelease == rhs.prerelease { return false }
        if lhs.prerelease.isEmpty { return false }
        if rhs.prerelease.isEmpty { return true }
        if let lce = lhs.ceStamp, let rce = rhs.ceStamp { return lce < rce }

        let lParts = lhs.prerelease.split(separator: ".").map(String.init)
        let rParts = rhs.prerelease.split(separator: ".").map(String.init)
        for idx in 0..<min(lParts.count, rParts.count) {
            let lp = lParts[idx]
            let rp = rParts[idx]
            if lp == rp { continue }
            switch (Int(lp), Int(rp)) {
            case let (ln?, rn?): return ln < rn
            case (.some, .none): return true
            case (.none, .some): return false
            case (.none, .none): return lp < rp
            }
        }
        return lParts.count < rParts.count
    }
}

public struct ChannelReleaseDescriptor: Codable, Equatable, Sendable {
    public let version: GarnetReleaseVersion
    public let channel: ReleaseChannel

    public init(version: GarnetReleaseVersion, channel: ReleaseChannel) {
        self.version = version
        self.channel = channel
    }
}

public enum ChannelTransitionKind: String, Codable, Equatable, Sendable {
    case upToDate = "up-to-date"
    case upgrade = "upgrade"
    case channelSwitch = "channel-switch"
    case forcedDowngrade = "forced-downgrade"
    case blockedDowngrade = "blocked-downgrade"
    case blockedChannelMismatch = "blocked-channel-mismatch"
}

public struct ChannelTransitionDecision: Codable, Equatable, Sendable {
    public let allowed: Bool
    public let kind: ChannelTransitionKind
    public let installed: ChannelReleaseDescriptor
    public let candidate: ChannelReleaseDescriptor
    public let targetChannel: ReleaseChannel
    public let forceChannel: Bool
    public let reason: String

    public init(
        allowed: Bool,
        kind: ChannelTransitionKind,
        installed: ChannelReleaseDescriptor,
        candidate: ChannelReleaseDescriptor,
        targetChannel: ReleaseChannel,
        forceChannel: Bool,
        reason: String
    ) {
        self.allowed = allowed
        self.kind = kind
        self.installed = installed
        self.candidate = candidate
        self.targetChannel = targetChannel
        self.forceChannel = forceChannel
        self.reason = reason
    }
}

public enum LocalCASigningTargetKind: String, Codable, Equatable, Sendable {
    case dylib = "dylib"
    case executable = "executable"
    case halDriverBundle = "hal-driver-bundle"
    case gpuBundle = "gpu-bundle"
    case appBundle = "app-bundle"
}

public struct LocalCASigningTarget: Codable, Equatable, Sendable {
    public let name: String
    public let installPath: String
    public let kind: LocalCASigningTargetKind
    public let required: Bool
    public let signOrder: Int

    public init(
        name: String,
        installPath: String,
        kind: LocalCASigningTargetKind,
        required: Bool = true,
        signOrder: Int
    ) {
        self.name = name
        self.installPath = installPath
        self.kind = kind
        self.required = required
        self.signOrder = signOrder
    }
}

public enum LocalCAKeySource: String, Codable, Equatable, Sendable {
    case localOfflineOnly = "local-offline-only"
}

public struct LocalCAInitRequest: Codable, Equatable, Sendable {
    public let caDirectoryPath: String
    public let commonNamePrefix: String
    public let repositoryRootPath: String?
    public let keySourceURI: String?
    public let targets: [LocalCASigningTarget]

    public init(
        caDirectoryPath: String,
        commonNamePrefix: String = "Garnet Local",
        repositoryRootPath: String? = nil,
        keySourceURI: String? = nil,
        targets: [LocalCASigningTarget] = ChannelReleaseManager.defaultSignableTargets
    ) {
        self.caDirectoryPath = caDirectoryPath
        self.commonNamePrefix = commonNamePrefix
        self.repositoryRootPath = repositoryRootPath
        self.keySourceURI = keySourceURI
        self.targets = targets
    }
}

public struct LocalCAPlanStep: Codable, Equatable, Sendable {
    public let id: String
    public let summary: String
    public let paths: [String]

    public init(id: String, summary: String, paths: [String]) {
        self.id = id
        self.summary = summary
        self.paths = paths
    }
}

public struct LocalCAInitPlan: Codable, Equatable, Sendable {
    public let command: String
    public let caDirectoryPath: String
    public let commonNamePrefix: String
    public let keySource: LocalCAKeySource
    public let applePlatformMarkerOID: String
    public let privateKeyPaths: [String]
    public let certificatePaths: [String]
    public let anchorInjectorPath: String
    public let signableTargets: [LocalCASigningTarget]
    public let steps: [LocalCAPlanStep]

    public init(
        command: String,
        caDirectoryPath: String,
        commonNamePrefix: String,
        keySource: LocalCAKeySource,
        applePlatformMarkerOID: String,
        privateKeyPaths: [String],
        certificatePaths: [String],
        anchorInjectorPath: String,
        signableTargets: [LocalCASigningTarget],
        steps: [LocalCAPlanStep]
    ) {
        self.command = command
        self.caDirectoryPath = caDirectoryPath
        self.commonNamePrefix = commonNamePrefix
        self.keySource = keySource
        self.applePlatformMarkerOID = applePlatformMarkerOID
        self.privateKeyPaths = privateKeyPaths
        self.certificatePaths = certificatePaths
        self.anchorInjectorPath = anchorInjectorPath
        self.signableTargets = signableTargets
        self.steps = steps
    }
}

public enum ChannelReleaseManager {
    public static let applePlatformMarkerOID = "1.2.840.113635.100.6.22"
    public static let displayAudioHALPath = "/Library/Audio/Plug-Ins/HAL/GarnetDisplayAudio.driver"
    public static let openCLICDDylibPath = "/usr/local/lib/libgarnetopencl.dylib"
    public static let afmfLayerDylibPath = SystemDiskInstaller.afmfDylibPath

    public static let defaultSignableTargets: [LocalCASigningTarget] = [
        LocalCASigningTarget(name: "libgarnetopencl.dylib", installPath: openCLICDDylibPath, kind: .dylib, required: true, signOrder: 10),
        LocalCASigningTarget(name: "clspv", installPath: GarnetPaths.openclCompilerPath, kind: .executable, required: true, signOrder: 10),
        LocalCASigningTarget(name: "libgarnet_afmf_layer.dylib", installPath: afmfLayerDylibPath, kind: .dylib, required: true, signOrder: 10),
        LocalCASigningTarget(name: "garnetctl", installPath: GarnetPaths.selfContainedCLIPath, kind: .executable, required: true, signOrder: 20),
        LocalCASigningTarget(name: "garnet-shader-prewarm", installPath: GarnetPaths.shaderPrewarmBinPath, kind: .executable, required: true, signOrder: 20),
        LocalCASigningTarget(name: "GarnetDisplayAudio.driver", installPath: displayAudioHALPath, kind: .halDriverBundle, required: true, signOrder: 30),
        LocalCASigningTarget(name: "GarnetMetal.bundle", installPath: GarnetPaths.gpuBundlesDir + "/GarnetMetal.bundle", kind: .gpuBundle, required: true, signOrder: 30),
        LocalCASigningTarget(name: "GarnetVADriver.bundle", installPath: GarnetPaths.vaDriverBundlePath, kind: .gpuBundle, required: true, signOrder: 30),
        LocalCASigningTarget(name: "GarnetVulkan.bundle", installPath: GarnetPaths.vulkanBundlePath, kind: .gpuBundle, required: true, signOrder: 30),
        LocalCASigningTarget(name: "GarnetZinkGLDriver.bundle", installPath: GarnetPaths.zinkGLBundlePath, kind: .gpuBundle, required: true, signOrder: 30),
        LocalCASigningTarget(name: "Garnet.app", installPath: GarnetPaths.appInstallPath, kind: .appBundle, required: true, signOrder: 40)
    ]

    public static let requiredSignableTargetNames: [String] = defaultSignableTargets
        .filter(\.required)
        .map(\.name)

    public static func sha256Hex(of data: Data) -> String {
        SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
    }

    public static func parseVersionJSON(_ data: Data) throws -> GarnetVersionManifest {
        let decoded: GarnetVersionManifest
        do {
            decoded = try JSONDecoder().decode(GarnetVersionManifest.self, from: data)
        } catch {
            throw ChannelReleaseError.invalidVersionJSON("Failed to decode JSON: \(error)")
        }

        guard decoded.schema == GarnetVersionManifest.expectedSchema else {
            throw ChannelReleaseError.invalidVersionJSON("schema must be \(GarnetVersionManifest.expectedSchema), got \(decoded.schema)")
        }
        guard decoded.semver.major >= 0, decoded.semver.minor >= 0, decoded.semver.patch >= 0 else {
            throw ChannelReleaseError.invalidVersionJSON("semver components must be non-negative")
        }
        guard decoded.bundleBuild >= 1 else {
            throw ChannelReleaseError.invalidVersionJSON("bundle_build must be >= 1")
        }
        switch decoded.channel {
        case .stable:
            guard decoded.prerelease.isEmpty else {
                throw ChannelReleaseError.invalidVersionJSON("stable channel requires empty prerelease")
            }
        case .beta:
            guard !decoded.prerelease.isEmpty else {
                throw ChannelReleaseError.invalidVersionJSON("beta channel requires non-empty prerelease")
            }
        case .cuttingEdge:
            guard !decoded.prerelease.isEmpty else {
                throw ChannelReleaseError.invalidVersionJSON("cutting-edge channel requires non-empty prerelease")
            }
        }
        _ = try decoded.releaseVersion()

        let grntParts = decoded.abi.nativeGrnt.split(separator: ".", omittingEmptySubsequences: false)
        guard grntParts.count == 2,
              grntParts.allSatisfy({ !$0.isEmpty && $0.utf8.allSatisfy { $0 >= 48 && $0 <= 57 } }) else {
            throw ChannelReleaseError.invalidVersionJSON("abi.native_grnt must match X.Y")
        }
        guard decoded.abi.metalOps >= 1,
              decoded.abi.m2vrtAbi >= 1,
              decoded.abi.fxPlugin >= 1 else {
            throw ChannelReleaseError.invalidVersionJSON("abi version integers must be >= 1")
        }
        if let displayOps = decoded.abi.displayOps, displayOps < 1 {
            throw ChannelReleaseError.invalidVersionJSON("abi.display_ops must be >= 1 when present")
        }
        if let coreHw = decoded.abi.coreHwOps, coreHw < 1 {
            throw ChannelReleaseError.invalidVersionJSON("abi.core_hw_ops must be >= 1 when present")
        }
        let minKernel = try parseKernelTuple(decoded.minDarwinKernel, field: "min_darwin_kernel")
        let maxKernel = try parseKernelTuple(decoded.maxDarwinKernel, field: "max_darwin_kernel")
        guard minKernel <= maxKernel else {
            throw ChannelReleaseError.invalidVersionJSON("min_darwin_kernel (\(decoded.minDarwinKernel)) exceeds max_darwin_kernel (\(decoded.maxDarwinKernel))")
        }
        return decoded
    }

    /// Normalizes manifest channel tags (`stable`, `cutting-edge`, `beta`, `rc`) into a `ReleaseChannel`.
    public static func parseManifestChannel(_ raw: String) -> ReleaseChannel? {
        switch raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() {
        case "stable":
            return .stable
        case "beta", "rc":
            return .beta
        case "cutting-edge":
            return .cuttingEdge
        default:
            return nil
        }
    }

    public static func parseManifest(_ text: String) throws -> ReleaseManifestInfo {
        var fields: [String: String] = [:]
        for rawLine in text.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            if line.isEmpty || line.hasPrefix("#") { continue }
            // Real build-all.sh MANIFEST.txt files append a trailing SHA256 digest listing section.
            if line.hasPrefix("SHA256 content files") { break }
            guard let eqIdx = line.firstIndex(of: "=") else {
                throw ChannelReleaseError.invalidManifest("Malformed MANIFEST.txt line: \(rawLine)")
            }
            let key = String(line[..<eqIdx]).trimmingCharacters(in: .whitespaces)
            let val = String(line[line.index(after: eqIdx)...]).trimmingCharacters(in: .whitespaces)
            guard !key.isEmpty else {
                throw ChannelReleaseError.invalidManifest("Empty key in MANIFEST.txt line: \(rawLine)")
            }
            fields[key] = val
        }
        guard !fields.isEmpty else {
            throw ChannelReleaseError.invalidManifest("MANIFEST.txt contains no entries")
        }

        var channel: ReleaseChannel?
        if let rawChan = fields["GARNET_CHANNEL"] ?? fields["CHANNEL"] {
            guard let parsed = parseManifestChannel(rawChan) else {
                throw ChannelReleaseError.invalidManifest("Unsupported manifest channel: \(rawChan)")
            }
            channel = parsed
        }
        return ReleaseManifestInfo(
            format: fields["FORMAT"],
            channel: channel,
            displayVersion: fields["GARNET_DISPLAY_VERSION"] ?? fields["GARNET_VERSION"],
            targetSilicon: fields["TARGET_SILICON"],
            fields: fields
        )
    }

    public static func parseSHA256Sums(_ text: String) throws -> [SHA256SumEntry] {
        var entries: [SHA256SumEntry] = []
        var seen: Set<String> = []
        for rawLine in text.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: CharacterSet(charactersIn: "\r"))
            if line.isEmpty { continue }
            guard let sep = line.range(of: "  ") else {
                throw ChannelReleaseError.invalidSHA256Sums("Malformed line (expected two-space separator): \(line)")
            }
            let digest = String(line[..<sep.lowerBound]).lowercased()
            var relPath = String(line[sep.upperBound...])
            if relPath.hasPrefix("./") {
                relPath = String(relPath.dropFirst(2))
            }
            guard isValidSHA256Hex(digest) else {
                throw ChannelReleaseError.invalidSHA256Sums("Invalid SHA-256 hex digest: \(digest)")
            }
            try validateSafeRelativePath(relPath)
            guard relPath != "SHA256SUMS" else {
                throw ChannelReleaseError.invalidSHA256Sums("SHA256SUMS must not reference itself")
            }
            guard seen.insert(relPath).inserted else {
                throw ChannelReleaseError.invalidSHA256Sums("Duplicate SHA256SUMS entry: \(relPath)")
            }
            entries.append(SHA256SumEntry(digestHex: digest, relativePath: relPath))
        }
        guard !entries.isEmpty else {
            throw ChannelReleaseError.invalidSHA256Sums("SHA256SUMS contains no entries")
        }
        return entries
    }

    public static func verifySHA256Sums(
        in rootURL: URL,
        sumsText: String? = nil,
        requireCompleteCoverage: Bool = false
    ) throws -> SHA256VerificationReport {
        let root = rootURL.standardizedFileURL.resolvingSymlinksInPath()
        let rootPrefix = root.path.hasSuffix("/") ? root.path : root.path + "/"
        var rootSt = stat()
        guard lstat(root.path, &rootSt) == 0, (rootSt.st_mode & S_IFMT) == S_IFDIR else {
            throw ChannelReleaseError.missingFile(root.path)
        }

        let resolvedSumsText: String
        if let sumsText {
            resolvedSumsText = sumsText
        } else {
            let sumsURL = root.appendingPathComponent("SHA256SUMS")
            try rejectSymlinkComponents(relativePath: "SHA256SUMS", root: root, requireRegularFinal: true)
            do {
                resolvedSumsText = try String(contentsOf: sumsURL, encoding: .utf8)
            } catch {
                throw ChannelReleaseError.missingFile(sumsURL.path)
            }
        }

        let entries = try parseSHA256Sums(resolvedSumsText)
        var verified: [String] = []
        var verifiedSet: Set<String> = []
        for entry in entries {
            try rejectSymlinkComponents(relativePath: entry.relativePath, root: root, requireRegularFinal: true)
            let targetURL = root.appendingPathComponent(entry.relativePath).standardizedFileURL.resolvingSymlinksInPath()
            guard targetURL.path.hasPrefix(rootPrefix) else {
                throw ChannelReleaseError.pathTraversalRefused(entry.relativePath)
            }
            let actual: String
            do {
                actual = try PayloadVerifier.sha256Hex(fileURL: targetURL)
            } catch {
                throw ChannelReleaseError.missingFile(entry.relativePath)
            }
            guard actual == entry.digestHex else {
                throw ChannelReleaseError.digestMismatch(path: entry.relativePath, expected: entry.digestHex, actual: actual)
            }
            verified.append(entry.relativePath)
            verifiedSet.insert(entry.relativePath)
        }

        if requireCompleteCoverage {
            guard let enumerator = FileManager.default.enumerator(atPath: root.path) else {
                throw ChannelReleaseError.missingFile(root.path)
            }
            var uncovered: [String] = []
            while let rel = enumerator.nextObject() as? String {
                var st = stat()
                guard lstat(root.appendingPathComponent(rel).path, &st) == 0 else {
                    throw ChannelReleaseError.missingFile(rel)
                }
                let ftype = st.st_mode & S_IFMT
                if ftype == S_IFLNK {
                    throw ChannelReleaseError.symlinkRefused(rel)
                }
                if ftype == S_IFREG && rel != "SHA256SUMS" && !verifiedSet.contains(rel) {
                    uncovered.append(rel)
                }
            }
            if !uncovered.isEmpty {
                throw ChannelReleaseError.uncoveredFiles(uncovered.sorted())
            }
        }

        return SHA256VerificationReport(rootPath: root.path, verifiedFiles: verified.sorted())
    }

    public static func evaluateTransition(
        installed: ChannelReleaseDescriptor,
        candidate: ChannelReleaseDescriptor,
        targetChannel: ReleaseChannel,
        forceChannel: Bool = false
    ) -> ChannelTransitionDecision {
        func make(_ allowed: Bool, _ kind: ChannelTransitionKind, _ reason: String) -> ChannelTransitionDecision {
            ChannelTransitionDecision(
                allowed: allowed,
                kind: kind,
                installed: installed,
                candidate: candidate,
                targetChannel: targetChannel,
                forceChannel: forceChannel,
                reason: reason
            )
        }

        if candidate.channel != targetChannel && !forceChannel {
            return make(
                false,
                .blockedChannelMismatch,
                "Candidate channel \(candidate.channel.rawValue) does not match selected channel \(targetChannel.rawValue); enable forceChannel to override"
            )
        }
        if candidate.version < installed.version {
            if forceChannel {
                return make(
                    true,
                    .forcedDowngrade,
                    "Allowing forced downgrade from \(installed.version.canonicalString) (\(installed.channel.rawValue)) to \(candidate.version.canonicalString) (\(candidate.channel.rawValue))"
                )
            }
            return make(
                false,
                .blockedDowngrade,
                "Blocked downgrade from \(installed.version.canonicalString) to \(candidate.version.canonicalString); pass forceChannel to allow downgrade"
            )
        }
        if candidate.version == installed.version {
            if candidate.channel == installed.channel {
                return make(true, .upToDate, "Already on \(installed.version.canonicalString) (\(installed.channel.rawValue))")
            }
            return make(
                true,
                .channelSwitch,
                "Switching channel from \(installed.channel.rawValue) to \(candidate.channel.rawValue) at \(candidate.version.canonicalString)"
            )
        }
        if candidate.channel != installed.channel {
            return make(
                true,
                .channelSwitch,
                "Upgrading across channels from \(installed.version.canonicalString) (\(installed.channel.rawValue)) to \(candidate.version.canonicalString) (\(candidate.channel.rawValue))"
            )
        }
        return make(
            true,
            .upgrade,
            "Upgrading \(installed.channel.rawValue) from \(installed.version.canonicalString) to \(candidate.version.canonicalString)"
        )
    }

    public static func validateSignableTargets(_ targets: [LocalCASigningTarget]) throws -> [LocalCASigningTarget] {
        var seenNames: Set<String> = []
        for target in targets {
            guard !target.name.isEmpty,
                  !target.installPath.isEmpty,
                  target.installPath.hasPrefix("/"),
                  !target.installPath.contains("\0"),
                  !target.installPath.split(separator: "/").contains("..") else {
                throw ChannelReleaseError.invalidSignableTarget("Invalid signable target \(target.name) at \(target.installPath)")
            }
            guard seenNames.insert(target.name).inserted else {
                throw ChannelReleaseError.invalidSignableTarget("Duplicate signable target: \(target.name)")
            }
        }
        let missing = requiredSignableTargetNames.filter { !seenNames.contains($0) }
        if !missing.isEmpty {
            throw ChannelReleaseError.missingRequiredSignableTargets(missing)
        }

        // Sign inner dylibs and CLI binaries before sealing enclosing bundles.
        return targets.sorted { lhs, rhs in
            lhs.signOrder != rhs.signOrder ? lhs.signOrder < rhs.signOrder : lhs.name < rhs.name
        }
    }

    public static func planInitLocalCA(_ request: LocalCAInitRequest) throws -> LocalCAInitPlan {
        if let uri = request.keySourceURI?.trimmingCharacters(in: .whitespacesAndNewlines), !uri.isEmpty {
            throw ChannelReleaseError.cloudKeyForbidden(
                "Remote or cloud key URI is forbidden (\(uri)); generate keys locally offline per Mac"
            )
        }

        let caDir = request.caDirectoryPath.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !caDir.isEmpty,
              caDir.hasPrefix("/"),
              !caDir.contains("\0"),
              !caDir.split(separator: "/").contains("..") else {
            throw ChannelReleaseError.unsafeCADirectory("CA directory must be a clean absolute path: \(caDir)")
        }
        let normalizedCADir = URL(fileURLWithPath: caDir).standardizedFileURL.path
        guard normalizedCADir != "/" else {
            throw ChannelReleaseError.unsafeCADirectory("CA directory must not be filesystem root /")
        }
        let lowerPathWithSlash = normalizedCADir.lowercased() + "/"
        let forbiddenCloudMarkers = [
            "/mobile documents/",
            "/clouddocs/",
            "/dropbox/",
            "/onedrive/",
            "/google drive/"
        ]
        if forbiddenCloudMarkers.contains(where: { lowerPathWithSlash.contains($0) }) {
            throw ChannelReleaseError.cloudKeyForbidden(
                "Refusing cloud-synced directory for local CA private keys: \(normalizedCADir)"
            )
        }
        if let repoRoot = request.repositoryRootPath, !repoRoot.isEmpty {
            let normalizedRepo = URL(fileURLWithPath: repoRoot).standardizedFileURL.path
            let repoPrefix = normalizedRepo.hasSuffix("/") ? normalizedRepo : normalizedRepo + "/"
            if normalizedCADir == normalizedRepo || normalizedCADir.hasPrefix(repoPrefix) {
                throw ChannelReleaseError.unsafeCADirectory(
                    "Refusing to place local CA private keys inside repository: \(normalizedCADir)"
                )
            }
        }

        let cnPrefix = request.commonNamePrefix.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !cnPrefix.isEmpty,
              !cnPrefix.contains("/"),
              !cnPrefix.contains("\n"),
              !cnPrefix.contains("\r"),
              !cnPrefix.contains("\0") else {
            throw ChannelReleaseError.invalidCommonName(request.commonNamePrefix)
        }

        let orderedTargets = try validateSignableTargets(request.targets)
        let privateKeys = [
            "\(normalizedCADir)/root.key.pem",
            "\(normalizedCADir)/intermediate.key.pem",
            "\(normalizedCADir)/leaf.key.pem"
        ]
        let certificates = [
            "\(normalizedCADir)/root.cert.pem",
            "\(normalizedCADir)/intermediate.cert.pem",
            "\(normalizedCADir)/leaf.cert.pem"
        ]
        let injectorPath = "\(normalizedCADir)/GarnetAnchorInjector.kext"

        let steps: [LocalCAPlanStep] = [
            LocalCAPlanStep(
                id: "generate-local-ca",
                summary: "Generate offline per-Mac RSA 4096 root/intermediate and RSA 2048 leaf chain with OID \(applePlatformMarkerOID) (mode 0600 keys)",
                paths: privateKeys + certificates
            ),
            LocalCAPlanStep(
                id: "build-anchor-injector",
                summary: "Generate codeless GarnetAnchorInjector.kext embedding public SPKI and SKID only (no private keys)",
                paths: [injectorPath]
            ),
            LocalCAPlanStep(
                id: "sign-full-amfi-targets",
                summary: "Sign all \(orderedTargets.count) required Full-AMFI targets inner-to-outer with local leaf chain",
                paths: orderedTargets.map(\.installPath)
            ),
            LocalCAPlanStep(
                id: "verify-strict-signatures",
                summary: "Verify every signed binary and bundle with strict deep signature validation",
                paths: orderedTargets.map(\.installPath)
            )
        ]

        return LocalCAInitPlan(
            command: "garnetctl sign init-local-ca",
            caDirectoryPath: normalizedCADir,
            commonNamePrefix: cnPrefix,
            keySource: .localOfflineOnly,
            applePlatformMarkerOID: applePlatformMarkerOID,
            privateKeyPaths: privateKeys,
            certificatePaths: certificates,
            anchorInjectorPath: injectorPath,
            signableTargets: orderedTargets,
            steps: steps
        )
    }

    private static func parseKernelTuple(_ raw: String, field: String) throws -> GarnetSemVerTriplet {
        let parts = raw.split(separator: ".", omittingEmptySubsequences: false)
        guard parts.count == 3 else {
            throw ChannelReleaseError.invalidVersionJSON("\(field) must match X.Y.Z, got \(raw)")
        }
        var nums: [Int] = []
        for p in parts {
            guard !p.isEmpty, p.utf8.allSatisfy({ $0 >= 48 && $0 <= 57 }), let n = Int(p) else {
                throw ChannelReleaseError.invalidVersionJSON("\(field) must match X.Y.Z, got \(raw)")
            }
            nums.append(n)
        }
        return GarnetSemVerTriplet(major: nums[0], minor: nums[1], patch: nums[2])
    }

    private static func validateSafeRelativePath(_ relPath: String) throws {
        guard !relPath.isEmpty,
              !relPath.hasPrefix("/"),
              !relPath.contains("\\"),
              !relPath.contains("\0") else {
            throw ChannelReleaseError.pathTraversalRefused(relPath)
        }
        let components = relPath.split(separator: "/", omittingEmptySubsequences: false)
        if components.contains("..") || components.contains(".") || components.contains("") {
            throw ChannelReleaseError.pathTraversalRefused(relPath)
        }
    }

    private static func rejectSymlinkComponents(
        relativePath: String,
        root: URL,
        requireRegularFinal: Bool
    ) throws {
        let components = relativePath.split(separator: "/").map(String.init)
        var probe = root
        for (idx, comp) in components.enumerated() {
            probe.appendPathComponent(comp)
            var st = stat()
            guard lstat(probe.path, &st) == 0 else {
                throw ChannelReleaseError.missingFile(relativePath)
            }
            let ftype = st.st_mode & S_IFMT
            if ftype == S_IFLNK {
                throw ChannelReleaseError.symlinkRefused(relativePath)
            }
            if requireRegularFinal && idx == components.count - 1 && ftype != S_IFREG {
                throw ChannelReleaseError.missingFile(relativePath)
            }
        }
    }

    private static func isValidSHA256Hex(_ hex: String) -> Bool {
        hex.utf8.count == 64 && hex.utf8.allSatisfy { ($0 >= 48 && $0 <= 57) || ($0 >= 97 && $0 <= 102) }
    }
}
