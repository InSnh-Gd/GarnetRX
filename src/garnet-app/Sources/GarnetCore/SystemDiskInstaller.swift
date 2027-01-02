import Foundation
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif

public struct InstallOptions: Sendable {
    public let installVulkanICD: Bool
    public let dryRun: Bool
    public let verifyCodeSignatures: Bool
    public let allowNonRootSandbox: Bool
    public let selfContainedCLIURL: URL?
    public let allowExperimentalNavi48: Bool
    public let installMode: OpenCoreInstallMode
    /// Free bytes on the system volume to assume; nil asks the volume.
    public let availableBytes: Int64?
    /// Explicit non-default override allowing an ad-hoc / unpinned payload in a CA-pinned build.
    public let allowUntrustedPayload: Bool
    /// Expected Root CA anchor (defaults to build-time pin; injectable for unit tests).
    public let expectedRootAnchor: GarnetPinnedRootAnchor?
    /// Injectable signer-chain verifier hook for unit tests (defaults to Security.framework).
    public let signerChainVerifier: (@Sendable (URL, GarnetPinnedRootAnchor) throws -> Void)?

    public init(
        installVulkanICD: Bool = true,
        dryRun: Bool = false,
        verifyCodeSignatures: Bool = true,
        allowNonRootSandbox: Bool = false,
        selfContainedCLIURL: URL? = nil,
        allowExperimentalNavi48: Bool = false,
        installMode: OpenCoreInstallMode = .auxkc,
        availableBytes: Int64? = nil,
        allowUntrustedPayload: Bool = false,
        expectedRootAnchor: GarnetPinnedRootAnchor? = GarnetBuildTrustAnchor.pinnedRoot,
        signerChainVerifier: (@Sendable (URL, GarnetPinnedRootAnchor) throws -> Void)? = nil
    ) {
        self.availableBytes = availableBytes
        self.installVulkanICD = installVulkanICD
        self.dryRun = dryRun
        self.verifyCodeSignatures = verifyCodeSignatures
        self.allowNonRootSandbox = allowNonRootSandbox
        self.selfContainedCLIURL = selfContainedCLIURL
        self.allowExperimentalNavi48 = allowExperimentalNavi48
        self.installMode = installMode
        self.allowUntrustedPayload = allowUntrustedPayload
        self.expectedRootAnchor = expectedRootAnchor
        self.signerChainVerifier = signerChainVerifier
    }

    public static func resolveInstallVulkanICD(withVulkan: Bool, withoutVulkan: Bool) -> Bool? {
        if withVulkan && withoutVulkan { return nil }
        return !withoutVulkan
    }
}

public struct UninstallOptions: Sendable {
    public let removeDenylist: Bool
    public let dryRun: Bool
    public let allowNonRootSandbox: Bool
    public let skipRecoveryDaemonBootout: Bool
    /// With Filesystem Protections on, leave /Library/GPUBundles in place and remove the rest
    /// instead of failing. For the recovery daemon, which has no one to show an error to.
    public let skipRestrictedBundles: Bool
    /// SIP state to assume; nil reads the host's (only meaningful on the live system).
    public let sipStatus: SIPStatusInfo?

    public init(
        removeDenylist: Bool = false,
        dryRun: Bool = false,
        allowNonRootSandbox: Bool = false,
        skipRecoveryDaemonBootout: Bool = false,
        skipRestrictedBundles: Bool = false,
        sipStatus: SIPStatusInfo? = nil
    ) {
        self.skipRestrictedBundles = skipRestrictedBundles
        self.sipStatus = sipStatus
        self.removeDenylist = removeDenylist
        self.dryRun = dryRun
        self.allowNonRootSandbox = allowNonRootSandbox
        self.skipRecoveryDaemonBootout = skipRecoveryDaemonBootout
    }
}

public struct AuxKCForeignKext: Codable, Equatable, Sendable {
    public let bundleID: String
    public let bundlePath: String
}

public struct InstallPlanResult: Codable, Equatable, Sendable {
    public let executed: Bool
    public let dryRun: Bool
    public let installMode: OpenCoreInstallMode
    public let payloadVersion: String
    public let matchedLayoutId: String
    public let matchedShortId: String
    public let matchedVariantRelPath: String
    public let preservedForeignAuxKexts: [AuxKCForeignKext]
    public let plannedPaths: [String]
    public let vulkanICDInstalled: Bool
    public let vaDriverInstalled: Bool
    public let zinkGLBundleInstalled: Bool
    public let denylistPreservedOnUpgrade: Bool
    public let firmwareStagedCount: Int
    public let legacyAuxKCKextsDetected: Bool
    public let mediaExtension: MediaExtensionStatus?
    public let backupDirectory: String?
    public let message: String

    public init(
        executed: Bool,
        dryRun: Bool,
        installMode: OpenCoreInstallMode = .auxkc,
        payloadVersion: String,
        matchedLayoutId: String,
        matchedShortId: String,
        matchedVariantRelPath: String,
        preservedForeignAuxKexts: [AuxKCForeignKext],
        plannedPaths: [String],
        vulkanICDInstalled: Bool,
        vaDriverInstalled: Bool = false,
        zinkGLBundleInstalled: Bool = false,
        denylistPreservedOnUpgrade: Bool,
        firmwareStagedCount: Int = 0,
        legacyAuxKCKextsDetected: Bool = false,
        mediaExtension: MediaExtensionStatus? = nil,
        backupDirectory: String?,
        message: String
    ) {
        self.executed = executed
        self.dryRun = dryRun
        self.installMode = installMode
        self.payloadVersion = payloadVersion
        self.matchedLayoutId = matchedLayoutId
        self.matchedShortId = matchedShortId
        self.matchedVariantRelPath = matchedVariantRelPath
        self.preservedForeignAuxKexts = preservedForeignAuxKexts
        self.plannedPaths = plannedPaths
        self.vulkanICDInstalled = vulkanICDInstalled
        self.vaDriverInstalled = vaDriverInstalled
        self.zinkGLBundleInstalled = zinkGLBundleInstalled
        self.denylistPreservedOnUpgrade = denylistPreservedOnUpgrade
        self.firmwareStagedCount = firmwareStagedCount
        self.legacyAuxKCKextsDetected = legacyAuxKCKextsDetected
        self.mediaExtension = mediaExtension
        self.backupDirectory = backupDirectory
        self.message = message
    }
}

public struct UninstallPlanResult: Codable, Equatable, Sendable {
    public let executed: Bool
    public let dryRun: Bool
    public let removedPaths: [String]
    /// SIP-protected paths left in place because `skipRestrictedBundles` was set.
    public let residualPaths: [String]
    public let preservedDenylist: Bool
    public let preservedForeignAuxKexts: [AuxKCForeignKext]
    public let auxKCRemoved: Bool
    public let backupDirectory: String?
    public let message: String
}

public struct RebuildAuxOptions: Sendable {
    public let dryRun: Bool
    public let allowNonRootSandbox: Bool

    public init(
        dryRun: Bool = false,
        allowNonRootSandbox: Bool = false
    ) {
        self.dryRun = dryRun
        self.allowNonRootSandbox = allowNonRootSandbox
    }
}

public struct RebuildAuxResult: Codable, Equatable, Sendable {
    public let executed: Bool
    public let dryRun: Bool
    public let verifiedLayoutId: String?
    public let verifiedShortId: String?
    public let preservedForeignAuxKexts: [AuxKCForeignKext]
    public let backupDirectory: String?
    public let auxKCPath: String
    public let diagnostics: [String]
    public let message: String
}

public enum SystemInstallError: Error, CustomStringConvertible {
    case preflightFailed(String)
    case payloadInvalid(String)
    case permissionDenied(String)
    case symlinkRefused(String)
    case kmutilFailed(String)
    case transactionFailed(String)
    case rollbackIncomplete(String)

    public var description: String {
        switch self {
        case .preflightFailed(let m): return "Preflight blocked install: \(m)"
        case .payloadInvalid(let m): return "Payload verification failed: \(m)"
        case .permissionDenied(let m): return "Administrator privileges required: \(m)"
        case .symlinkRefused(let m): return "Refusing symbolic-link target path: \(m)"
        case .kmutilFailed(let m): return "AuxKC rebuild/verification failed: \(m)"
        case .transactionFailed(let m): return "System disk transaction failed (rolled back): \(m)"
        case .rollbackIncomplete(let m): return "System disk transaction failed, INCOMPLETE ROLLBACK: \(m)"
        }
    }
}

public enum SystemDiskInstaller {
    public static let garnetBundleID = "org.garnet.driver"
    public static let hdauBundleID = "org.garnet.hdau"
    public static let accelBundleID = "org.garnet.accel"

    // Matches AUX_OURS in tools/rdna4/deploy-common.sh
    public static let ourAuxKCBundleIDs: Set<String> = [
        "org.garnet.accel",
        "org.garnet.driver",
        "org.garnet.hdau",
        "com.rdna4.accelprobe",
        "com.hackintosh.RDNA4FB",
        "com.rdna4.bringup",
        "com.navi48.accelprobe",
        "com.navi48.bringup"
    ]

    public static let auxKCPath = GarnetPaths.auxKCPath
    public static let extensionsDir = GarnetPaths.extensionsDir
    public static let gpuBundlesDir = GarnetPaths.gpuBundlesDir
    public static let launchDaemonsDir = GarnetPaths.launchDaemonsDir
    public static let nativeSupportDir = GarnetPaths.nativeSupportDir
    public static let vulkanICDDir = GarnetPaths.vulkanICDDir
    public static let vulkanICDPath = GarnetPaths.vulkanICDPath
    public static let radvAppBinPath = GarnetPaths.radvAppBinPath
    public static let afmfPayloadRelDir = "optional/afmf"
    public static let afmfDylibPath = "\(GarnetPaths.usrLocalLibDir)/libgarnet_afmf_layer.dylib"
    public static let afmfLayerManifestPath = GarnetPaths.vulkanAFMFLayerPath
    public static let usrLocalAFMFLayerManifestPath = GarnetPaths.usrLocalVulkanAFMFLayerPath
    public static let openclPayloadRelDir = GarnetPaths.openclPayloadRelDir
    public static let openclDylibPath = GarnetPaths.openclDylibPath

    private static let usrLocalLegacyAFMFLayerPath = "\(GarnetPaths.usrLocalVulkanImplicitLayerDir)/VkLayer_garnet_afmf.json"

    private static let legacyDaemonLabels: [String] = [
        "com.garnet.native",
        "com.garnet.native-translate",
        "com.garnet.recovery",
        "com.rdna4.native",
        "com.rdna4.native-translate",
        "com.rdna4.translate",
        "com.navi48.native",
        "com.navi48.native-translate",
        "com.navi48.translate",
        "com.navi44.native",
        "com.navi44.translate",
        "com.navi44.desktop-test"
    ]

    private static let retiredSystemPaths: [String] = [
        "/Library/LaunchDaemons/com.garnet.native.plist",
        GarnetPaths.nativeTranslateDaemonPath,
        "\(nativeSupportDir)/activate-native.sh",
        "\(nativeSupportDir)/publish-metal",
        "\(nativeSupportDir)/native-translate",
        "/Library/Extensions/RDNA4Accel.kext",
        "/Library/Extensions/RDNA4Bringup.kext",
        "/Library/Extensions/RDNA4FB.kext",
        "/Library/Extensions/Navi48Accel.kext",
        "/Library/Extensions/Navi48Bringup.kext",
        "/Library/Extensions/Navi48FB.kext",
        "/Library/GPUBundles/RDNA4Metal.bundle",
        "/Library/GPUBundles/Navi48Metal.bundle",
        "/Library/Audio/Plug-Ins/HAL/GarnetDisplayAudioPlugIn.driver",
        "/usr/local/lib/libVkLayer_garnet_afmf.dylib",
        "/Library/Vulkan/implicit_layer.d/VkLayer_garnet_afmf.json",
        "/Library/Vulkan/lib/libgarnet_afmf_layer.dylib",
        "/Library/GPUBundles/GarnetOpenCL.dylib",
        "/usr/local/lib/GarnetOpenCL.dylib",
        "/Library/GPUBundles/GarnetMediaExtension.appex",
        "/Library/Application Support/Garnet/GarnetMediaExtension.appex",
        "/Library/Application Support/Garnet/GarnetVideoDecoder.appex",
        "/usr/local/navi48",
        "/usr/local/rdna4",
        "/Library/Application Support/Navi44/native",
        "/Library/LaunchDaemons/com.rdna4.native.plist",
        "/Library/LaunchDaemons/com.rdna4.native-translate.plist",
        "/Library/LaunchDaemons/com.rdna4.translate.plist",
        "/Library/LaunchDaemons/com.navi48.native.plist",
        "/Library/LaunchDaemons/com.navi48.native-translate.plist",
        "/Library/LaunchDaemons/com.navi48.translate.plist",
        "/Library/LaunchDaemons/com.navi44.native.plist",
        "/Library/LaunchDaemons/com.navi44.translate.plist",
        "/Library/LaunchDaemons/com.navi44.desktop-test.plist"
    ]

    private static let nativeSupportFiles: [String] = [
        "recover-uninstall.sh",
        "deploy-common.sh",
        "garnettest",
        "native-bundle-check",
        "mtlprobe-direct",
        "MANIFEST.txt",
        "layout-fingerprint.json",
        "LICENSE.amdgpu",
        "default-app-denylist.txt"
    ]

    /// Removes retired native-translate sockets (skipping symlinks).
    private static func removeLegacyTranslateSockets(env: HostEnvironment) {
        let fm = FileManager.default
        let dirs = ["/private/tmp", "/private/var/tmp"]
        let prefixes = ["garnet-translate"]
        for dir in dirs {
            let dirURL = env.url(forSystemPath: dir)
            guard let items = try? fm.contentsOfDirectory(atPath: dirURL.path) else { continue }
            for name in items {
                guard prefixes.contains(where: { name.hasPrefix($0) }) else { continue }
                let itemURL = dirURL.appendingPathComponent(name)
                if let attrs = try? fm.attributesOfItem(atPath: itemURL.path),
                   (attrs[.type] as? FileAttributeType) == .typeSymbolicLink {
                    continue
                }
                try? fm.removeItem(at: itemURL)
            }
        }
    }

    public static func bootoutLabelsForUninstall(
        skipRecoveryDaemonBootout: Bool,
        environment: [String: String] = ProcessInfo.processInfo.environment
    ) -> [String] {
        let skipRecovery = skipRecoveryDaemonBootout || environment["GARNET_RECOVERY_DAEMON"] == "1"
        let labels = legacyDaemonLabels + [GarnetPaths.fanProfileDaemonLabel]
        return labels.filter { !($0 == "com.garnet.recovery" && skipRecovery) }
    }

    /// Ensures com.garnet.native-translate.plist does not unconditionally auto-start under
    /// ABI v4 in-process translation; activates only when /private/tmp/garnet-noinproc exists.
    public static func enforceOnDemandNativeTranslatePlist(_ data: Data) -> Data {
        guard let obj = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil),
              var dict = obj as? [String: Any] else {
            return data
        }
        var changed = false
        if (dict["RunAtLoad"] as? Bool) == true {
            dict["RunAtLoad"] = false
            changed = true
        }
        if !(dict["KeepAlive"] is [String: Any]), (dict["KeepAlive"] as? Bool) == true {
            dict["KeepAlive"] = [
                "PathState": [
                    GarnetPaths.nativeTranslateNoInprocPath: true
                ]
            ]
            changed = true
        }
        guard changed,
              let serialized = try? PropertyListSerialization.data(fromPropertyList: dict, format: .xml, options: 0) else {
            return data
        }
        return serialized
    }

    private static func inspectAuxKCState(
        env: HostEnvironment,
        allowUnreadableInDryRun: Bool = false,
        skipMissingForeign: Bool = false
    ) throws -> (hasGarnetOrRetired: Bool, foreignKexts: [AuxKCForeignKext], missingForeign: [AuxKCForeignKext]) {
        let auxURL = env.url(forSystemPath: auxKCPath)
        let fm = FileManager.default
        guard fm.fileExists(atPath: auxURL.path) else {
            return (false, [], [])
        }
        try assertNotSymlink(url: auxURL)
        if allowUnreadableInDryRun && env.effectiveUID != 0 && env.sysRoot.path == "/" && !fm.isReadableFile(atPath: auxURL.path) {
            return (false, [], [])
        }

        let inspectRes = env.runner.run("/usr/bin/kmutil", [
            "inspect", "-A", auxURL.path, "--show-prelink-info", "--no-header"
        ])
        if inspectRes.exitCode != 0 {
            if allowUnreadableInDryRun && env.effectiveUID != 0 {
                return (false, [], [])
            }
            throw SystemInstallError.kmutilFailed("kmutil inspect \(auxURL.path) exited \(inspectRes.exitCode): \(inspectRes.stderr)")
        }

        let entries = try parsePrelinkInfoEntries(from: inspectRes.stdout)
        var hasGarnetOrRetired = false
        var result: [AuxKCForeignKext] = []
        var seenIDs: Set<String> = []
        var missing: [AuxKCForeignKext] = []
        for (bundleID, bundlePath) in entries {
            if ourAuxKCBundleIDs.contains(bundleID) {
                hasGarnetOrRetired = true
                continue
            }
            if !seenIDs.insert(bundleID).inserted { continue }
            let resolvedURL = resolveForeignKextURL(bundlePath, env: env)
            var isDir: ObjCBool = false
            guard fm.fileExists(atPath: resolvedURL.path, isDirectory: &isDir), isDir.boolValue else {
                if skipMissingForeign {
                    missing.append(AuxKCForeignKext(bundleID: bundleID, bundlePath: bundlePath))
                    continue
                }
                throw SystemInstallError.kmutilFailed("Foreign AuxKC kext missing or not a directory: \(bundleID) at \(bundlePath). Reinstall that kext at this path, then try again; uninstalling Garnet works without it.")
            }
            try assertNotSymlink(url: resolvedURL)
            result.append(AuxKCForeignKext(bundleID: bundleID, bundlePath: bundlePath))
        }
        return (hasGarnetOrRetired, result, missing)
    }

    public static func inspectAuxKCForeignKexts(env: HostEnvironment, allowUnreadableInDryRun: Bool = false) throws -> [AuxKCForeignKext] {
        try inspectAuxKCState(env: env, allowUnreadableInDryRun: allowUnreadableInDryRun).foreignKexts
    }

    private static func auxKCContainsGarnetKexts(env: HostEnvironment) -> Bool {
        let auxURL = env.url(forSystemPath: auxKCPath)
        let fm = FileManager.default
        guard fm.fileExists(atPath: auxURL.path) else { return false }
        var st = stat()
        guard lstat(auxURL.path, &st) == 0, (st.st_mode & S_IFMT) != S_IFLNK else { return false }
        if env.effectiveUID != 0 && env.sysRoot.path == "/" && !fm.isReadableFile(atPath: auxURL.path) {
            return false
        }
        let inspectRes = env.runner.run("/usr/bin/kmutil", [
            "inspect", "-A", auxURL.path, "--show-prelink-info", "--no-header"
        ])
        guard inspectRes.exitCode == 0,
              let entries = try? parsePrelinkInfoEntries(from: inspectRes.stdout) else {
            return false
        }
        return entries.contains { ourAuxKCBundleIDs.contains($0.bundleID) }
    }

    /// Pure decision helper for inferring whether a host uses Full SIP BootKC or AuxKC mode.
    public static func detectInstalledMode(
        bootKCLateBindArmed: Bool,
        hasLEGarnetKext: Bool,
        hasLEAccelKext: Bool,
        hasExternalFirmwareManifest: Bool,
        hasGarnetInAuxKC: Bool,
        hasLEHdauKext: Bool = false
    ) -> OpenCoreInstallMode {
        if bootKCLateBindArmed {
            return .bootkc
        }
        if !hasLEGarnetKext && !hasLEHdauKext && !hasLEAccelKext && hasExternalFirmwareManifest && !hasGarnetInAuxKC {
            return .bootkc
        }
        return .auxkc
    }

    /// Probes live IORegistry (`Garnet,BootKCLateBind`) and installed system paths to detect
    /// an active BootKC installation before defaulting to `.auxkc`.
    public static func detectInstalledMode(env: HostEnvironment) -> OpenCoreInstallMode {
        let bootKCLateBindArmed = env.readBootKCLateBindArmed()
        if bootKCLateBindArmed {
            return .bootkc
        }
        let fm = FileManager.default
        let hasLEGarnet = fm.fileExists(atPath: env.url(forSystemPath: "\(extensionsDir)/Garnet.kext").path)
        let hasLEHdau = fm.fileExists(atPath: env.url(forSystemPath: "\(extensionsDir)/GarnetHDAU.kext").path)
        let hasLEAccel = fm.fileExists(atPath: env.url(forSystemPath: "\(extensionsDir)/GarnetAccel.kext").path)
        let hasFwManifest = fm.fileExists(atPath: env.url(forSystemPath: GarnetPaths.firmwareManifestPath).path)
        let hasGarnetInAuxKC = (!hasLEGarnet && !hasLEHdau && !hasLEAccel && hasFwManifest)
            ? auxKCContainsGarnetKexts(env: env)
            : false
        return detectInstalledMode(
            bootKCLateBindArmed: bootKCLateBindArmed,
            hasLEGarnetKext: hasLEGarnet,
            hasLEAccelKext: hasLEAccel,
            hasExternalFirmwareManifest: hasFwManifest,
            hasGarnetInAuxKC: hasGarnetInAuxKC,
            hasLEHdauKext: hasLEHdau
        )
    }

    /// On real macOS `/etc` is a symlink to `private/etc`. Resolve OpenCL ICD paths through
    /// `/private/etc/OpenCL/...` whenever `/etc` is a symlink so symlink guards check only
    /// OpenCL directories and never trip on macOS's built-in `/etc -> private/etc` link.
    public static func resolvedOpenCLPaths(env: HostEnvironment) -> (rootDir: String, vendorsDir: String, icdPath: String, usesPrivateEtc: Bool) {
        if isSymlink(url: env.url(forSystemPath: "/etc")) {
            return (
                GarnetPaths.privateOpenclRootDir,
                GarnetPaths.privateOpenclVendorsDir,
                GarnetPaths.privateOpenclICDPath,
                true
            )
        }
        return (
            GarnetPaths.openclRootDir,
            GarnetPaths.openclVendorsDir,
            GarnetPaths.openclICDPath,
            false
        )
    }

    /// Resolves CLI `--mode` (always honoring explicit values; auto-selecting `.bootkc` when omitted
    /// on a detected BootKC host). Returns `nil` for unrecognized explicit values.
    public static func resolveCLIInstallMode(
        explicitModeArg: String?,
        env: HostEnvironment
    ) -> (mode: OpenCoreInstallMode, autoDetected: Bool)? {
        if let explicitModeArg {
            guard let parsed = OpenCoreInstallMode.parseCLI(explicitModeArg) else {
                return nil
            }
            return (parsed, false)
        }
        let detected = detectInstalledMode(env: env)
        return (detected, detected == .bootkc)
    }

    /// Resolves OpenCore CLI flags (`--mode`, `--bar`, `--install-mode`, `--bootkc`, `--auxkc`).
    /// When no explicit install-mode flag is provided, preserves an active BootKC installation via
    /// `detectInstalledMode(env:)` so running `garnetctl configure-oc --config ...` on a BootKC host
    /// never silently downgrades to AuxKC and deletes BootKC EFI kexts.
    public static func resolveCLIOCModes(
        rawMode: String?,
        rawBar: String?,
        rawInstallMode: String?,
        explicitBootKC: Bool = false,
        explicitAuxKC: Bool = false,
        env: HostEnvironment
    ) throws -> (mode: OpenCoreMode, installMode: OpenCoreInstallMode, autoDetectedInstallMode: Bool) {
        if explicitBootKC && explicitAuxKC {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Conflicting flags: --bootkc and --auxkc cannot both be specified"
            ])
        }
        var explicitInstallMode: OpenCoreInstallMode? = nil
        if explicitBootKC { explicitInstallMode = .bootkc }
        if explicitAuxKC { explicitInstallMode = .auxkc }
        var barMode: OpenCoreMode = .full

        if let rawMode {
            if let im = OpenCoreInstallMode.parseCLI(rawMode) {
                if let prev = explicitInstallMode, prev != im {
                    throw NSError(domain: "garnetctl", code: 2, userInfo: [
                        NSLocalizedDescriptionKey: "Conflicting install-mode flags: --mode \(rawMode) conflicts with \(prev.rawValue)"
                    ])
                }
                explicitInstallMode = im
            } else if let m = OpenCoreMode(rawValue: rawMode) {
                barMode = m
            } else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [
                    NSLocalizedDescriptionKey: "Invalid --mode '\(rawMode)' (expected full, small, auxkc, or bootkc)"
                ])
            }
        }
        if let rawBar {
            guard let m = OpenCoreMode(rawValue: rawBar) else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [
                    NSLocalizedDescriptionKey: "Invalid --bar '\(rawBar)' (expected full or small)"
                ])
            }
            barMode = m
        }
        if let rawInstallMode {
            guard let im = OpenCoreInstallMode.parseCLI(rawInstallMode) else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [
                    NSLocalizedDescriptionKey: "Invalid --install-mode '\(rawInstallMode)' (expected auxkc or bootkc)"
                ])
            }
            if let prev = explicitInstallMode, prev != im {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [
                    NSLocalizedDescriptionKey: "Conflicting install-mode flags: --install-mode \(rawInstallMode) conflicts with \(prev.rawValue)"
                ])
            }
            explicitInstallMode = im
        }
        if let explicit = explicitInstallMode {
            return (barMode, explicit, false)
        }
        let detected = detectInstalledMode(env: env)
        return (barMode, detected, detected == .bootkc)
    }

    /// Refuses a GarnetMetal.bundle built without RDNA4_RELEASE=1: it keeps lock-order checks
    /// that abort() the host process, WindowServer included. Their message identifies the build.
    public static func requireReleaseMetalBundle(
        at bundle: URL,
        environment: [String: String] = ProcessInfo.processInfo.environment
    ) throws {
        let executable = bundle.appendingPathComponent("Contents/MacOS/GarnetMetal")
        // A missing executable is left to the code-signature verification.
        guard FileManager.default.fileExists(atPath: executable.path) else { return }
        let data = try Data(contentsOf: executable, options: .mappedIfSafe)
        guard data.range(of: Data("GARNET LOCK ORDER VIOLATION".utf8)) != nil,
              environment["GARNET_ALLOW_DEV_BUNDLE"] != "1" else { return }
        throw SystemInstallError.payloadInvalid(
            "GarnetMetal.bundle is a development build (no RDNA4_RELEASE=1); rebuild it, or set GARNET_ALLOW_DEV_BUNDLE=1 to install it anyway")
    }

    /// Recursively strips `com.apple.quarantine` extended attributes without following symlinks
    /// so browser-downloaded DMG payloads never leave quarantined bundles/dylibs on disk.
    public static func stripQuarantineXattr(at url: URL) {
        #if canImport(Darwin)
        let attrName = "com.apple.quarantine"
        _ = removexattr(url.path, attrName, XATTR_NOFOLLOW)
        var st = stat()
        guard lstat(url.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFDIR else {
            return
        }
        if let enumerator = FileManager.default.enumerator(
            at: url,
            includingPropertiesForKeys: nil,
            options: []
        ) {
            for case let child as URL in enumerator {
                _ = removexattr(child.path, attrName, XATTR_NOFOLLOW)
            }
        }
        #endif
    }

    /// Retains the `keepCount` most recent `<prefix>*` backup directories under `backupsRoot`
    /// and removes older snapshots so repeated upgrades do not accumulate stale copies.
    static func pruneOldBackups(in backupsRoot: URL, prefix: String, keepCount: Int = 3) {
        guard keepCount >= 1 else { return }
        let fm = FileManager.default
        var rootSt = stat()
        guard lstat(backupsRoot.path, &rootSt) == 0, (rootSt.st_mode & S_IFMT) == S_IFDIR else {
            return
        }
        guard let names = try? fm.contentsOfDirectory(atPath: backupsRoot.path) else {
            return
        }
        let backupDirs = names.compactMap { name -> URL? in
            guard name.hasPrefix(prefix) else { return nil }
            let u = backupsRoot.appendingPathComponent(name)
            var st = stat()
            guard lstat(u.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFDIR else {
                return nil
            }
            return u
        }.sorted { lhs, rhs in
            // Names carry ISO-8601 UTC timestamps (`<prefix>YYYYMMDDTHHMMSSZ-...`), so descending
            // lexical order places the newest snapshots first; break ties by mtime.
            if lhs.lastPathComponent != rhs.lastPathComponent {
                return lhs.lastPathComponent > rhs.lastPathComponent
            }
            let lm = (try? fm.attributesOfItem(atPath: lhs.path)[.modificationDate] as? Date) ?? .distantPast
            let rm = (try? fm.attributesOfItem(atPath: rhs.path)[.modificationDate] as? Date) ?? .distantPast
            return lm > rm
        }
        guard backupDirs.count > keepCount else { return }
        for old in backupDirs.dropFirst(keepCount) {
            try? fm.removeItem(at: old)
        }
    }

    public static func parsePrelinkInfoEntries(from rawOutput: String) throws -> [(bundleID: String, bundlePath: String)] {
        guard let xmlStart = rawOutput.range(of: "<?xml") ?? rawOutput.range(of: "<plist") else {
            throw SystemInstallError.kmutilFailed("kmutil --show-prelink-info output did not contain XML plist")
        }
        let xmlSlice: Substring
        if let xmlEnd = rawOutput.range(of: "</plist>", options: .backwards, range: xmlStart.lowerBound..<rawOutput.endIndex) {
            xmlSlice = rawOutput[xmlStart.lowerBound..<xmlEnd.upperBound]
        } else {
            xmlSlice = rawOutput[xmlStart.lowerBound...]
        }
        let xmlText = String(xmlSlice).replacingOccurrences(of: "\0", with: "")
        guard let data = xmlText.data(using: .utf8) else {
            throw SystemInstallError.kmutilFailed("Cannot decode prelink info UTF-8")
        }
        let obj = try PropertyListSerialization.propertyList(from: data, options: [], format: nil)
        guard let root = obj as? [String: Any],
              let arr = root["_PrelinkInfoDictionary"] as? [[String: Any]] else {
            throw SystemInstallError.kmutilFailed("Missing _PrelinkInfoDictionary array in kmutil inspect output")
        }
        var items: [(String, String)] = []
        for item in arr {
            guard let bid = item["CFBundleIdentifier"] as? String, !bid.isEmpty,
                  let bpath = item["_PrelinkBundlePath"] as? String, !bpath.isEmpty else {
                continue
            }
            items.append((bid, bpath))
        }
        return items
    }

    /// Atomically swaps two existing non-symlink directories using renamex_np(RENAME_SWAP).
    public static func swapDirectories(at pathA: String, with pathB: String) throws {
        for p in [pathA, pathB] {
            var st = stat()
            guard lstat(p, &st) == 0 else {
                throw SystemInstallError.transactionFailed("swap-dir target does not exist: \(p)")
            }
            guard (st.st_mode & S_IFMT) == S_IFDIR else {
                throw SystemInstallError.transactionFailed("swap-dir target must be a regular directory (not symlink/file): \(p)")
            }
        }
        #if canImport(Darwin)
        if renamex_np(pathA, pathB, UInt32(RENAME_SWAP)) != 0 {
            let err = errno
            throw SystemInstallError.transactionFailed("renamex_np(RENAME_SWAP) failed for \(pathA) <-> \(pathB): \(String(cString: strerror(err))) (errno=\(err))")
        }
        #else
        throw SystemInstallError.transactionFailed("renamex_np(RENAME_SWAP) is only supported on macOS")
        #endif
    }

    /// Runtime probe for the BSD SF_RESTRICTED flag on an existing GPUBundle and its Contents/.
    /// Returns true if either path is missing, unreadable, a symlink, or carries SF_RESTRICTED.
    public static func bundleSubtreeIsRestricted(at bundlePath: String) -> Bool {
        let contentsPath = (bundlePath as NSString).appendingPathComponent("Contents")
        for p in [bundlePath, contentsPath] {
            var st = stat()
            guard lstat(p, &st) == 0, (st.st_mode & S_IFMT) == S_IFDIR else {
                return true
            }
            #if canImport(Darwin)
            if (st.st_flags & UInt32(SF_RESTRICTED)) != 0 {
                return true
            }
            #else
            return true
            #endif
        }
        return false
    }

    /// Fails closed before mutating /Library/GPUBundles (SF_RESTRICTED) on live "/" when
    /// SIP Filesystem Protections (CSR_ALLOW_UNRESTRICTED_FS, bit 0x2) are still enabled.
    /// Creation or deletion of a top-level bundle always requires FS unlock; an in-place
    /// upgrade of an existing bundle is allowed without FS unlock only when runtime probing
    /// proves neither the bundle nor its Contents/ directory carries SF_RESTRICTED.
    /// Test sysroots (env.sysRoot.path != "/") are never blocked by host SIP.
    public static func checkGPUBundlesSIPWritable(
        env: HostEnvironment,
        targetPaths: [String],
        removedPaths: [String] = [],
        operation: String,
        sip: SIPStatusInfo? = nil
    ) throws {
        guard env.sysRoot.path == "/" else { return }
        let protectedTargets = targetPaths.filter { $0 == gpuBundlesDir || $0.hasPrefix("\(gpuBundlesDir)/") }
        let protectedRemovals = removedPaths.filter { $0 == gpuBundlesDir || $0.hasPrefix("\(gpuBundlesDir)/") }
        let allProtected = Array(Set(protectedTargets + protectedRemovals)).sorted()
        guard !allProtected.isEmpty else { return }
        let isDelete = operation.lowercased().contains("uninstall") || operation.lowercased().contains("remove")
        let needsFSUnlock: Bool = {
            if isDelete || !protectedRemovals.isEmpty { return true }
            for path in protectedTargets {
                if path == gpuBundlesDir || bundleSubtreeIsRestricted(at: path) {
                    return true
                }
            }
            return false
        }()
        guard needsFSUnlock else { return }
        let effectiveSIP = sip ?? env.readSIPStatus()
        guard effectiveSIP.filesystemProtectionsDisabled else {
            let names = allProtected.map { URL(fileURLWithPath: $0).lastPathComponent }.joined(separator: ", ")
            throw SystemInstallError.preflightFailed(
                "Full SIP protects /Library/GPUBundles (SF_RESTRICTED) and blocks \(operation) of \(names). Temporarily disable Filesystem Protections (csr-active-config 0x0002 or 0x0003, or macOS Recovery) before installing, upgrading, or uninstalling, then re-lock SIP to 0x00000000 for daily BootKC use (\(effectiveSIP.detail))."
            )
        }
    }

    public static func install(payloadURL: URL, options: InstallOptions, env: HostEnvironment) throws -> InstallPlanResult {
        if options.dryRun { return try installPayload(payloadURL, options: options, env: env) }
        return try PayloadSnapshot.with(payloadURL, env: env) { try installPayload($0, options: options, env: env) }
    }

    private static func installPayload(_ payloadURL: URL, options: InstallOptions, env: HostEnvironment) throws -> InstallPlanResult {
        let isSandbox = env.sysRoot.path != "/"
        let useSigVerify = options.verifyCodeSignatures
        let effectiveAnchor: GarnetPinnedRootAnchor? = options.allowUntrustedPayload ? nil : options.expectedRootAnchor

        let bridgedSignerVerifier: ((URL, GarnetPinnedRootAnchor) throws -> Void)? = options.signerChainVerifier.map { fn in
            { try fn($0, $1) }
        }

        let verified: VerifiedPayloadInfo
        do {
            verified = try PayloadVerifier.verify(
                payloadURL: payloadURL,
                runner: env.runner,
                verifyCodeSignatures: useSigVerify,
                expectedRootAnchor: options.expectedRootAnchor,
                allowUntrustedPayload: options.allowUntrustedPayload,
                signerChainVerifier: bridgedSignerVerifier
            )
        } catch {
            throw SystemInstallError.payloadInvalid("\(error)")
        }

        let isBootKC = (options.installMode == .bootkc)
        let preflight = PreflightChecker.run(
            env: env,
            payloadURL: payloadURL,
            targetSilicon: verified.targetSilicon,
            installMode: options.installMode
        )
        // On live "/", BootKC still requires Filesystem Protections disabled (0x0002 or 0x0003)
        // because /Library/GPUBundles is SF_RESTRICTED; test sysroots stay unaffected by host SIP.
        let preflightReady = (isBootKC && isSandbox)
            ? (preflight.overallStatus != .blocked)
            : preflight.canInstall
        if !preflightReady {
            let reasons = preflight.checks
                .filter {
                    !$0.passed
                        && !(isBootKC && $0.name == "KernelCollection Layout")
                        && !(isBootKC && isSandbox && $0.name == "SIP / AuxKC Policy")
                }
                .map { "\($0.name): \($0.detail)" }
                .joined(separator: "; ")
            throw SystemInstallError.preflightFailed(reasons.isEmpty ? "Preflight did not return ready" : reasons)
        }
        if preflight.requiresExperimentalNavi48Ack && !options.allowExperimentalNavi48 {
            throw SystemInstallError.preflightFailed(
                "For experimental Navi 48 GPUs (non-0xC0/0xC2/0xC3 1002:7550 or non-kicker 1002:7551), enable experimental Navi 48 support in Garnet.app or pass --experimental-navi48."
            )
        }
        let matchedLayoutId: String
        let matchedShortId: String
        let matchedVariantRel: String
        if isBootKC {
            matchedLayoutId = preflight.layoutMatch?.matchedLayoutId ?? "bootkc-late-bind"
            matchedShortId = preflight.layoutMatch?.matchedShortId ?? "bootkc"
            matchedVariantRel = preflight.layoutMatch?.matchedVariantRelPath ?? ""
        } else {
            guard let layoutMatch = preflight.layoutMatch,
                  layoutMatch.matched,
                  let lid = layoutMatch.matchedLayoutId,
                  let sid = layoutMatch.matchedShortId,
                  let rel = layoutMatch.matchedVariantRelPath else {
                throw SystemInstallError.preflightFailed("No matching GarnetAccel layout variant for host KernelCollection")
            }
            matchedLayoutId = lid
            matchedShortId = sid
            matchedVariantRel = rel
        }

        if !options.dryRun {
            if !isSandbox && env.effectiveUID != 0 {
                throw SystemInstallError.permissionDenied("Real system disk install requires root privileges (use Garnet.app elevation or sudo garnetctl)")
            }
            if isSandbox && env.effectiveUID != 0 && !options.allowNonRootSandbox {
                throw SystemInstallError.permissionDenied("Sandbox install requires allowNonRootSandbox=true when non-root")
            }
        }

        let fmForPlan = FileManager.default
        let legacyAuxKextCandidates = [
            "\(extensionsDir)/Garnet.kext",
            "\(extensionsDir)/GarnetHDAU.kext",
            "\(extensionsDir)/GarnetAccel.kext"
        ]
        let legacyAuxKextPathsPresent = isBootKC
            ? legacyAuxKextCandidates.filter { fmForPlan.fileExists(atPath: env.url(forSystemPath: $0).path) }
            : []
        let auxState: (hasGarnetOrRetired: Bool, foreignKexts: [AuxKCForeignKext], missingForeign: [AuxKCForeignKext])
        do {
            auxState = try inspectAuxKCState(
                env: env,
                allowUnreadableInDryRun: options.dryRun,
                skipMissingForeign: isBootKC
            )
        } catch let err as SystemInstallError {
            // In BootKC mode, when zero legacy /Library/Extensions/Garnet*.kext exist,
            // an unreadable/corrupt foreign AuxKC must not block userspace-only BootKC install
            // because AuxKC is never modified unless Garnet kexts exist. Keep fail-closed
            // whenever any /Library/Extensions/Garnet*.kext exists, in AuxKC mode, or on symlinkRefused.
            if case .kmutilFailed = err, isBootKC, legacyAuxKextPathsPresent.isEmpty {
                auxState = (false, [], [])
            } else {
                throw err
            }
        }
        let legacyAuxKCKextsDetected = isBootKC && (!legacyAuxKextPathsPresent.isEmpty || auxState.hasGarnetOrRetired)
        if (!isBootKC || legacyAuxKCKextsDetected), let firstMissing = auxState.missingForeign.first {
            throw SystemInstallError.kmutilFailed(
                "Foreign AuxKC kext missing or not a directory: \(firstMissing.bundleID) at \(firstMissing.bundlePath). Reinstall that kext at this path, then try again; uninstalling Garnet works without it."
            )
        }
        let foreignKexts = (!isBootKC || legacyAuxKCKextsDetected) ? auxState.foreignKexts : []
        let denylistURL = env.url(forSystemPath: DenylistManager.denylistPath)
        let legacyDenylistURL = env.url(forSystemPath: GarnetPaths.legacyDenylistPath)
        let denylistExists = fmForPlan.fileExists(atPath: denylistURL.path)
        let legacyDenylistExists = fmForPlan.fileExists(atPath: legacyDenylistURL.path)
        let willPreserveOrMigrateDenylist = denylistExists || legacyDenylistExists

        // Discover optional externalized firmware blobs + manifest.sha256 in payload/firmware/.
        // BootKC embeds dual-chip firmware by default (GarnetExternalFirmware=false) and only
        // requires payload/firmware/ when GarnetExternalFirmware=true in BootKC Garnet.kext Info.plist.
        let payloadRootResolved = payloadURL.standardizedFileURL.resolvingSymlinksInPath()
        let bootKCGarnetPlistURL: URL = {
            let opt = payloadRootResolved.appendingPathComponent("optional/bootkc/Garnet.kext/Contents/Info.plist")
            if FileManager.default.fileExists(atPath: opt.path) { return opt }
            return payloadRootResolved.appendingPathComponent("Garnet.kext/Contents/Info.plist")
        }()
        let bootKCExternalFirmware: Bool = {
            guard isBootKC,
                  let data = try? Data(contentsOf: bootKCGarnetPlistURL),
                  let obj = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil),
                  let info = obj as? [String: Any] else {
                return false
            }
            return (info["GarnetExternalFirmware"] as? Bool) ?? false
        }()
        let payloadFwDir = payloadRootResolved.appendingPathComponent("firmware")
        var payloadFwFiles: [String] = []
        var fwDirIsDir: ObjCBool = false
        let fwDirExists = fmForPlan.fileExists(atPath: payloadFwDir.path, isDirectory: &fwDirIsDir)
        if fwDirExists && fwDirIsDir.boolValue {
            try assertNotSymlink(url: payloadFwDir)
            if let names = try? fmForPlan.contentsOfDirectory(atPath: payloadFwDir.path) {
                for name in names.sorted() {
                    guard !name.hasPrefix("."),
                          (name.hasSuffix(".bin") || name == "manifest.sha256") else { continue }
                    let srcItem = payloadFwDir.appendingPathComponent(name)
                    try assertNotSymlink(url: srcItem)
                    payloadFwFiles.append(name)
                }
            }
        }
        let hasFwBlob = payloadFwFiles.contains(where: { $0.hasSuffix(".bin") })
        let hasFwManifest = payloadFwFiles.contains("manifest.sha256")
        if isBootKC {
            if bootKCExternalFirmware {
                if !hasFwBlob || !hasFwManifest {
                    throw SystemInstallError.payloadInvalid(
                        "Full SIP BootKC mode requires externalized firmware .bin blobs and manifest.sha256 under payload/firmware/"
                    )
                }
            } else if fwDirExists {
                throw SystemInstallError.payloadInvalid(
                    "BootKC Garnet.kext embeds firmware (GarnetExternalFirmware!=true); refusing mixed payload/firmware/ directory"
                )
            }
        }

        let legacyAuxDryRunNote = legacyAuxKCKextsDetected
            ? " Legacy AuxKC kexts/entries detected and will be automatically removed (preserving \(foreignKexts.count) foreign AuxKC kext(s))."
            : ""

        let resolvedSelfCLIURL: URL? = try {
            if let explicit = options.selfContainedCLIURL {
                return explicit.standardizedFileURL
            }
            let payloadCLI = payloadRootResolved.appendingPathComponent("garnetctl")
            var st = stat()
            if lstat(payloadCLI.path, &st) == 0 {
                try assertNotSymlink(url: payloadCLI)
                if (st.st_mode & S_IFMT) == S_IFREG && fmForPlan.isExecutableFile(atPath: payloadCLI.path) {
                    if useSigVerify {
                        let cs = env.runner.run("/usr/bin/codesign", ["--verify", "--strict", payloadCLI.path])
                        if cs.exitCode != 0 {
                            throw SystemInstallError.payloadInvalid("payload/garnetctl code signature failed: \(cs.stderr)")
                        }
                    }
                    return payloadCLI
                }
            }
            let arg0 = CommandLine.arguments.first ?? ""
            if !arg0.isEmpty {
                let cand = URL(fileURLWithPath: arg0).standardizedFileURL.resolvingSymlinksInPath()
                if cand.lastPathComponent == "garnetctl" && fmForPlan.isExecutableFile(atPath: cand.path) {
                    return cand
                }
            }
            return nil
        }()

        let hasVADriver = verified.vaDriverBundled
        let vaDriverDstURL = env.url(forSystemPath: GarnetPaths.vaDriverBundlePath)
        try assertNotSymlink(url: vaDriverDstURL)
        let existingVADriver = fmForPlan.fileExists(atPath: vaDriverDstURL.path)
        if existingVADriver {
            try verifyManagedVADriverIdentity(at: vaDriverDstURL)
        }

        let zinkBundleSrcURL = payloadRootResolved.appendingPathComponent(GarnetPaths.zinkGLPayloadRelPath)
        let zinkBundleDstURL = env.url(forSystemPath: GarnetPaths.zinkGLBundlePath)
        try assertNotSymlink(url: zinkBundleDstURL)
        if FileManager.default.fileExists(atPath: zinkBundleDstURL.path) {
            try verifyManagedZinkGLBundleIdentity(at: zinkBundleDstURL)
        }
        var zinkSrcSt = stat()
        var hasZinkGLBundle = false
        var zinkBundleGalliumName: String? = nil
        if lstat(zinkBundleSrcURL.path, &zinkSrcSt) == 0 {
            try assertNotSymlink(url: zinkBundleSrcURL)
            let discoveredBundleGallium = try verifyZinkGLBundlePayload(at: zinkBundleSrcURL)
            if useSigVerify {
                let cs = env.runner.run("/usr/bin/codesign", ["--verify", "--deep", "--strict", zinkBundleSrcURL.path])
                if cs.exitCode != 0 {
                    throw SystemInstallError.payloadInvalid("\(GarnetPaths.zinkGLPayloadRelPath) code signature failed: \(cs.stderr)")
                }
            }
            zinkBundleGalliumName = discoveredBundleGallium
            hasZinkGLBundle = true
        }

        let displayAudioSrcURL = payloadRootResolved.appendingPathComponent(GarnetPaths.displayAudioPayloadRelPath)
        var displayAudioIsDir: ObjCBool = false
        let hasDisplayAudio = fmForPlan.fileExists(atPath: displayAudioSrcURL.path, isDirectory: &displayAudioIsDir)
            && displayAudioIsDir.boolValue
        let displayAudioDstURL = env.url(forSystemPath: GarnetPaths.displayAudioBundlePath)
        try assertNotSymlink(url: displayAudioDstURL)
        if hasDisplayAudio {
            try assertNotSymlink(url: displayAudioSrcURL)
            try verifyManagedDisplayAudioIdentity(at: displayAudioSrcURL)
            if useSigVerify {
                let cs = env.runner.run("/usr/bin/codesign", ["--verify", "--deep", "--strict", displayAudioSrcURL.path])
                if cs.exitCode != 0 {
                    throw SystemInstallError.payloadInvalid("optional/GarnetDisplayAudio.driver code signature failed: \(cs.stderr)")
                }
            }
            if fmForPlan.fileExists(atPath: displayAudioDstURL.path) {
                try verifyManagedDisplayAudioIdentity(at: displayAudioDstURL)
            }
        }

        let payloadOpenCLDir = payloadRootResolved.appendingPathComponent(openclPayloadRelDir)
        let openclDylibSrcURL = payloadOpenCLDir.appendingPathComponent("libgarnetopencl.dylib")
        let openclICDSrcURL = payloadOpenCLDir.appendingPathComponent("garnet.icd")
        let openclPaths = resolvedOpenCLPaths(env: env)
        var openclEntrySt = stat()
        let openclCompilerSrcURL = payloadOpenCLDir.appendingPathComponent("clspv")
        var hasOpenCL = false
        var hasOpenCLCompiler = false
        if lstat(payloadOpenCLDir.path, &openclEntrySt) == 0 {
            try assertNotSymlink(url: payloadOpenCLDir)
            guard (openclEntrySt.st_mode & S_IFMT) == S_IFDIR else {
                throw SystemInstallError.payloadInvalid("\(openclPayloadRelDir) must be a directory")
            }
            if let enumr = fmForPlan.enumerator(atPath: payloadOpenCLDir.path) {
                while let rel = enumr.nextObject() as? String {
                    try assertNotSymlink(url: payloadOpenCLDir.appendingPathComponent(rel))
                }
            }
            var openclSources = [
                (openclDylibSrcURL, "\(openclPayloadRelDir)/libgarnetopencl.dylib"),
                (openclICDSrcURL, "\(openclPayloadRelDir)/garnet.icd")
            ]
            if fmForPlan.fileExists(atPath: openclCompilerSrcURL.path) {
                hasOpenCLCompiler = true
                openclSources.append((openclCompilerSrcURL, "\(openclPayloadRelDir)/clspv"))
            }
            for (srcURL, label) in openclSources {
                try assertNotSymlink(url: srcURL)
                var st = stat()
                guard lstat(srcURL.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFREG else {
                    throw SystemInstallError.payloadInvalid("Missing regular file in payload: \(label)")
                }
            }
            try verifyOpenCLICDFile(at: openclICDSrcURL)
            if useSigVerify {
                for srcURL in [openclDylibSrcURL] + (hasOpenCLCompiler ? [openclCompilerSrcURL] : []) {
                    let cs = env.runner.run("/usr/bin/codesign", ["--verify", "--strict", srcURL.path])
                    if cs.exitCode != 0 {
                        throw SystemInstallError.payloadInvalid("\(openclPayloadRelDir)/\(srcURL.lastPathComponent) code signature failed: \(cs.stderr)")
                    }
                }
            }
            hasOpenCL = true
        }

        let payloadAFMFDir = payloadRootResolved.appendingPathComponent(afmfPayloadRelDir)
        let afmfDylibSrcURL = payloadAFMFDir.appendingPathComponent("libgarnet_afmf_layer.dylib")
        let afmfManifestSrcURL = payloadAFMFDir.appendingPathComponent("garnet_afmf_layer.json")
        var afmfEntrySt = stat()
        var hasAFMF = false
        if lstat(payloadAFMFDir.path, &afmfEntrySt) == 0 {
            try assertNotSymlink(url: payloadAFMFDir)
            guard (afmfEntrySt.st_mode & S_IFMT) == S_IFDIR else {
                throw SystemInstallError.payloadInvalid("\(afmfPayloadRelDir) must be a directory")
            }
            if let enumr = fmForPlan.enumerator(atPath: payloadAFMFDir.path) {
                while let rel = enumr.nextObject() as? String {
                    try assertNotSymlink(url: payloadAFMFDir.appendingPathComponent(rel))
                }
            }
            for (srcURL, label) in [
                (afmfDylibSrcURL, "\(afmfPayloadRelDir)/libgarnet_afmf_layer.dylib"),
                (afmfManifestSrcURL, "\(afmfPayloadRelDir)/garnet_afmf_layer.json")
            ] {
                try assertNotSymlink(url: srcURL)
                var st = stat()
                guard lstat(srcURL.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFREG else {
                    throw SystemInstallError.payloadInvalid("Missing regular file in payload: \(label)")
                }
            }
            try verifyAFMFManifest(at: afmfManifestSrcURL)
            if useSigVerify {
                let cs = env.runner.run("/usr/bin/codesign", ["--verify", "--strict", afmfDylibSrcURL.path])
                if cs.exitCode != 0 {
                    throw SystemInstallError.payloadInvalid("\(afmfPayloadRelDir)/libgarnet_afmf_layer.dylib code signature failed: \(cs.stderr)")
                }
            }
            hasAFMF = true
        }

        let usrLocalVulkanIsSymlink = isSymlink(url: env.url(forSystemPath: "/usr/local/share/vulkan"))
        let usrLocalAFMFDirIsSymlink = usrLocalVulkanIsSymlink
            || isSymlink(url: env.url(forSystemPath: GarnetPaths.usrLocalVulkanImplicitLayerDir))
        let skipUsrLocalAFMFSymlink = hasAFMF && usrLocalAFMFDirIsSymlink

        var planned: [String] = []
        if !isBootKC {
            planned.append("\(extensionsDir)/Garnet.kext")
            planned.append("\(extensionsDir)/GarnetHDAU.kext")
            planned.append("\(extensionsDir)/GarnetAccel.kext")
        }
        planned.append(contentsOf: [
            "\(gpuBundlesDir)/GarnetMetal.bundle",
            GarnetPaths.recoveryDaemonPath,
            "\(nativeSupportDir)/MANIFEST.txt",
            "\(nativeSupportDir)/profile",
            "\(nativeSupportDir)/variants/index.json"
        ])
        if hasVADriver {
            planned.append(GarnetPaths.vaDriverBundlePath)
        }
        if hasZinkGLBundle {
            planned.append(GarnetPaths.zinkGLBundlePath)
        }
        if hasDisplayAudio {
            planned.append(GarnetPaths.displayAudioBundlePath)
        }
        if hasOpenCL {
            planned.append(openclDylibPath)
            planned.append(openclPaths.icdPath)
        }
        if hasOpenCLCompiler {
            planned.append(GarnetPaths.openclCompilerPath)
        }
        if hasAFMF {
            planned.append(afmfDylibPath)
            planned.append(afmfLayerManifestPath)
            if !skipUsrLocalAFMFSymlink {
                planned.append(usrLocalAFMFLayerManifestPath)
            }
        }
        for fwName in payloadFwFiles {
            planned.append("\(GarnetPaths.firmwareDir)/\(fwName)")
        }
        if resolvedSelfCLIURL != nil {
            planned.append(GarnetPaths.selfContainedCLIPath)
        }
        let hasPayloadShaderPrewarm = FileManager.default.fileExists(atPath: payloadRootResolved.appendingPathComponent("garnet-shader-prewarm").path)
        if hasPayloadShaderPrewarm {
            planned.append(GarnetPaths.shaderPrewarmBinPath)
        }
        for f in nativeSupportFiles where f != "MANIFEST.txt" {
            planned.append("\(nativeSupportDir)/\(f)")
        }
        if !denylistExists {
            planned.append(DenylistManager.denylistPath)
        }
        let payloadStandaloneRadvSrc = payloadRootResolved.appendingPathComponent("optional/vulkan/libvulkan_radeon.dylib")
        let payloadVulkanLoaderSrc = payloadRootResolved.appendingPathComponent("optional/vulkan/libvulkan.1.dylib")
        let payloadVulkanBridgeSrc = payloadRootResolved.appendingPathComponent("optional/vulkan/garnet-mvk-bridge/libMoltenVK.dylib")
        let hasPayloadStandaloneRadv = FileManager.default.fileExists(atPath: payloadStandaloneRadvSrc.path)
        let hasPayloadVulkanLoader = FileManager.default.fileExists(atPath: payloadVulkanLoaderSrc.path)
        let hasPayloadVulkanBridge = FileManager.default.fileExists(atPath: payloadVulkanBridgeSrc.path)
        if hasPayloadStandaloneRadv {
            planned.append(GarnetPaths.vulkanBundlePath)
        }

        let payloadGLDir = payloadRootResolved.appendingPathComponent("optional/gl")
        var payloadGLIsDir: ObjCBool = false
        let hasPayloadOpenGL = FileManager.default.fileExists(atPath: payloadGLDir.path, isDirectory: &payloadGLIsDir)
            && payloadGLIsDir.boolValue
            && FileManager.default.fileExists(atPath: payloadGLDir.appendingPathComponent("libEGL.1.dylib").path)
        let payloadGLWin64Dir = payloadGLDir.appendingPathComponent("win64")
        var payloadGLWin64IsDir: ObjCBool = false
        let hasPayloadOpenGLWin64 = hasPayloadOpenGL
            && FileManager.default.fileExists(atPath: payloadGLWin64Dir.path, isDirectory: &payloadGLWin64IsDir)
            && payloadGLWin64IsDir.boolValue
        let payloadGLTestSrc = payloadGLDir.appendingPathComponent("garnet-gl-test")
        let hasPayloadOpenGLTest = hasPayloadOpenGL && FileManager.default.fileExists(atPath: payloadGLTestSrc.path)

        var payloadGLGalliumName: String? = nil
        if hasPayloadOpenGL {
            try assertNotSymlink(url: payloadGLDir)
            let discoveredGallium: String
            do {
                discoveredGallium = try OpenGLRoutingManager.discoverSingleGalliumDylibName(inDirectory: payloadGLDir)
            } catch {
                throw SystemInstallError.payloadInvalid("optional/gl libgallium-*.dylib discovery failed: \(error)")
            }
            payloadGLGalliumName = discoveredGallium
            for libName in OpenGLRoutingManager.fixedNativeDylibNames + [discoveredGallium] {
                let libURL = payloadGLDir.appendingPathComponent(libName)
                try assertNotSymlink(url: libURL)
                guard FileManager.default.fileExists(atPath: libURL.path) else {
                    throw SystemInstallError.payloadInvalid("optional/gl/\(libName) missing in payload")
                }
                if useSigVerify {
                    let cs = env.runner.run("/usr/bin/codesign", ["--verify", "--strict", libURL.path])
                    if cs.exitCode != 0 {
                        throw SystemInstallError.payloadInvalid("optional/gl/\(libName) code signature failed: \(cs.stderr)")
                    }
                }
            }
            if hasPayloadOpenGLTest {
                try assertNotSymlink(url: payloadGLTestSrc)
                if useSigVerify {
                    let cs = env.runner.run("/usr/bin/codesign", ["--verify", "--strict", payloadGLTestSrc.path])
                    if cs.exitCode != 0 {
                        throw SystemInstallError.payloadInvalid("optional/gl/garnet-gl-test code signature failed: \(cs.stderr)")
                    }
                }
            }
            if hasPayloadOpenGLWin64 {
                do {
                    _ = try OpenGLRoutingManager.verifyWin64Manifest(inDirectory: payloadGLWin64Dir)
                } catch {
                    throw SystemInstallError.payloadInvalid("optional/gl/win64 verification failed: \(error)")
                }
            }
        }

        if options.installVulkanICD {
            planned.append(vulkanICDPath)
            if hasPayloadVulkanLoader {
                planned.append(GarnetPaths.vulkanLoaderDylibPath)
            }
            if hasPayloadVulkanBridge {
                planned.append(GarnetPaths.vulkanMvkBridgeDylibPath)
            }
            planned.append(GarnetPaths.vulkanEnvAgentPath)
            planned.append(GarnetPaths.vulkanRoutingConfigPath)
            planned.append(radvAppBinPath)
        }
        if hasPayloadOpenGL || hasZinkGLBundle {
            planned.append(GarnetPaths.openglRootDir)
            planned.append(GarnetPaths.openglEnvAgentPath)
            planned.append(GarnetPaths.openGLRoutingConfigPath)
        }
        if !isBootKC {
            planned.append(auxKCPath)
        }

        if options.dryRun {
            return InstallPlanResult(
                executed: false,
                dryRun: true,
                installMode: options.installMode,
                payloadVersion: verified.garnetVersion,
                matchedLayoutId: matchedLayoutId,
                matchedShortId: matchedShortId,
                matchedVariantRelPath: matchedVariantRel,
                preservedForeignAuxKexts: foreignKexts,
                plannedPaths: planned,
                vulkanICDInstalled: options.installVulkanICD,
                vaDriverInstalled: hasVADriver,
                zinkGLBundleInstalled: hasZinkGLBundle,
                denylistPreservedOnUpgrade: willPreserveOrMigrateDenylist,
                firmwareStagedCount: payloadFwFiles.count,
                legacyAuxKCKextsDetected: legacyAuxKCKextsDetected,
                backupDirectory: nil,
                message: isBootKC
                    ? "Dry-run verified Full SIP BootKC payload \(verified.garnetVersion) (layout \(matchedShortId), \(payloadFwFiles.count) firmware file(s)); \(legacyAuxKCKextsDetected ? "legacy AuxKC cleanup planned; ESP untouched.\(legacyAuxDryRunNote)" : "/Library/Extensions, AuxKC, and ESP untouched.")"
                    : "Dry-run verified payload \(verified.garnetVersion) and layout \(matchedShortId); ESP untouched; \(foreignKexts.count) foreign AuxKC kext(s) preserved"
            )
        }

        let removedGPUBundles = DowngradeAndUpgradeBridge.removedGPUBundlesForPayload(
            hasVADriver: hasVADriver,
            hasZinkGLBundle: hasZinkGLBundle,
            hasStandaloneRadv: hasPayloadStandaloneRadv,
            env: env
        )
        try checkGPUBundlesSIPWritable(
            env: env,
            targetPaths: planned,
            removedPaths: removedGPUBundles,
            operation: "install/upgrade",
            sip: preflight.sip
        )

        let fm = FileManager.default
        let payloadRoot = payloadURL.standardizedFileURL.resolvingSymlinksInPath()

        // Verify all parent directories & target paths are not symlinks
        for abs in [
            extensionsDir, gpuBundlesDir, launchDaemonsDir,
            GarnetPaths.supportRoot, nativeSupportDir, GarnetPaths.backupsDir,
            GarnetPaths.logsDir, GarnetPaths.translateLogsDir,
            GarnetPaths.xlateDumpDir, GarnetPaths.spvCacheDir,
            "/Library/KernelCollections",
            "/usr/local", GarnetPaths.usrLocalLibDir,
            "/usr/local/share"
        ] {
            try assertNotSymlink(url: env.url(forSystemPath: abs))
        }
        if hasOpenCL {
            var openclParents = [openclPaths.rootDir, openclPaths.vendorsDir, GarnetPaths.openclCompilerDir]
            if openclPaths.usesPrivateEtc {
                openclParents.insert("/private/etc", at: 0)
            } else {
                openclParents.insert("/etc", at: 0)
            }
            for abs in openclParents {
                try assertNotSymlink(url: env.url(forSystemPath: abs))
            }
        }
        if hasAFMF {
            for abs in [GarnetPaths.vulkanRootDir, GarnetPaths.vulkanImplicitLayerDir] {
                try assertNotSymlink(url: env.url(forSystemPath: abs))
            }
            if !skipUsrLocalAFMFSymlink {
                for abs in ["/usr/local/share/vulkan", GarnetPaths.usrLocalVulkanImplicitLayerDir] {
                    let u = env.url(forSystemPath: abs)
                    try assertNotSymlink(url: u)
                    var st = stat()
                    if lstat(u.path, &st) == 0 && (st.st_mode & S_IFMT) != S_IFDIR {
                        throw SystemInstallError.transactionFailed("Expected directory at \(u.path)")
                    }
                }
            }
        }
        if options.installVulkanICD {
            for abs in [
                GarnetPaths.vulkanRootDir, vulkanICDDir, GarnetPaths.vulkanLibDir,
                GarnetPaths.vulkanMvkBridgeDir, GarnetPaths.launchAgentsDir,
                "/usr/local/bin"
            ] {
                try assertNotSymlink(url: env.url(forSystemPath: abs))
            }
        }
        let skipUsrLocalVulkanICDSymlink = options.installVulkanICD && (
            usrLocalVulkanIsSymlink ||
            isSymlink(url: env.url(forSystemPath: GarnetPaths.usrLocalVulkanICDDir))
        )
        if hasPayloadOpenGL || hasZinkGLBundle {
            for abs in [
                GarnetPaths.vulkanRootDir, GarnetPaths.openglRootDir,
                GarnetPaths.openglWin64Dir, GarnetPaths.launchAgentsDir
            ] {
                try assertNotSymlink(url: env.url(forSystemPath: abs))
            }
        }
        for abs in planned + retiredSystemPaths + GarnetPaths.legacyRuntimeCleanupPaths {
            try assertNotSymlink(url: env.url(forSystemPath: abs))
        }
        if !usrLocalAFMFDirIsSymlink {
            try assertNotSymlink(url: env.url(forSystemPath: usrLocalLegacyAFMFLayerPath))
        }
        if legacyAuxKCKextsDetected {
            for abs in legacyAuxKextPathsPresent + [auxKCPath] {
                try assertNotSymlink(url: env.url(forSystemPath: abs))
            }
        }
        if legacyDenylistExists {
            try assertNotSymlink(url: legacyDenylistURL)
        }

        // Stage extracted GarnetMetal.bundle outside target paths first and verify codesign before mutating disk
        let stageDir = fm.temporaryDirectory.appendingPathComponent("garnet-install-stage-\(UUID().uuidString)")
        try fm.createDirectory(at: stageDir, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: stageDir) }

        let tarURL = payloadRoot.appendingPathComponent("GarnetMetal.bundle.tar")
        let extractDir = stageDir.appendingPathComponent("metal-extract")
        try fm.createDirectory(at: extractDir, withIntermediateDirectories: true)
        let untar = env.runner.run("/usr/bin/tar", ["-xf", tarURL.path, "-C", extractDir.path])
        if untar.exitCode != 0 {
            throw SystemInstallError.payloadInvalid("Failed extracting GarnetMetal.bundle.tar: \(untar.stderr)")
        }
        let stagedMetal = extractDir.appendingPathComponent("GarnetMetal.bundle")
        guard fm.fileExists(atPath: stagedMetal.path) else {
            throw SystemInstallError.payloadInvalid("GarnetMetal.bundle missing after extracting tarball")
        }
        try assertNotSymlink(url: stagedMetal)
        if let metalEnum = fm.enumerator(atPath: stagedMetal.path) {
            while let rel = metalEnum.nextObject() as? String {
                try assertNotSymlink(url: stagedMetal.appendingPathComponent(rel))
            }
        }
        stripQuarantineXattr(at: stagedMetal)
        try requireReleaseMetalBundle(at: stagedMetal)
        if useSigVerify {
            do {
                try PayloadVerifier.verifySignedBundle(
                    at: stagedMetal,
                    runner: env.runner,
                    expectedRootAnchor: effectiveAnchor,
                    signerChainVerifier: bridgedSignerVerifier
                )
            } catch {
                throw SystemInstallError.payloadInvalid("GarnetMetal.bundle code signature failed: \(error)")
            }
            if effectiveAnchor != nil {
                // Pure-native GarnetMetal.bundle ships zero Vulkan/m2vrt dylibs; standalone RADV is
                // verified under optional/vulkan/libvulkan_radeon.dylib. Legacy bundles carrying either
                // inner dylib must carry both as regular signed files.
                let innerRadv = stagedMetal.appendingPathComponent("Contents/Resources/libvulkan_radeon.dylib")
                let innerM2vrt = stagedMetal.appendingPathComponent("Contents/Resources/libgarnet_m2vrt.dylib")
                var radvSt = stat()
                var m2vrtSt = stat()
                let hasInnerRadv = lstat(innerRadv.path, &radvSt) == 0
                let hasInnerM2vrt = lstat(innerM2vrt.path, &m2vrtSt) == 0
                if hasInnerRadv != hasInnerM2vrt {
                    throw SystemInstallError.payloadInvalid(
                        "Extracted GarnetMetal.bundle has inconsistent legacy inner libraries (libvulkan_radeon=\(hasInnerRadv), libgarnet_m2vrt=\(hasInnerM2vrt))"
                    )
                }
                if hasInnerRadv && ((radvSt.st_mode & S_IFMT) != S_IFREG || (m2vrtSt.st_mode & S_IFMT) != S_IFREG) {
                    throw SystemInstallError.payloadInvalid(
                        "Extracted GarnetMetal.bundle inner libraries must be regular files"
                    )
                }
            }
            if hasPayloadStandaloneRadv {
                do {
                    try PayloadVerifier.verifySignedBinary(
                        at: payloadStandaloneRadvSrc,
                        runner: env.runner,
                        expectedRootAnchor: effectiveAnchor,
                        signerChainVerifier: bridgedSignerVerifier
                    )
                } catch {
                    throw SystemInstallError.payloadInvalid("Standalone libvulkan_radeon.dylib code signature failed: \(error)")
                }
            }
        }

        try checkSystemVolumeSpace(
            env: env,
            payload: payloadRoot,
            replaced: planned + retiredSystemPaths,
            available: options.availableBytes
        )

        // Create backup directory for atomic rollback (journal-on-mutation: only paths actually mutated are tracked)
        let backupsRoot = env.url(forSystemPath: GarnetPaths.backupsDir)
        let timestamp = ISO8601DateFormatter().string(from: Date()).replacingOccurrences(of: ":", with: "")
        let backupDir = backupsRoot.appendingPathComponent("install-\(timestamp)-\(UUID().uuidString.prefix(6))")
        try fm.createDirectory(at: backupDir, withIntermediateDirectories: true)

        var journal: [(target: URL, backup: URL?)] = []
        var journaledPaths: Set<String> = []
        var backupIndex = 0
        var createdVulkanSymlinks: [URL] = []
        var bootedOutDaemonPlists: [String] = []

        func recordAndBackup(target: URL) throws {
            let key = target.standardizedFileURL.path
            guard journaledPaths.insert(key).inserted else { return }
            try assertNotSymlink(url: target)
            if fm.fileExists(atPath: target.path) {
                let bak = backupDir.appendingPathComponent("item-\(backupIndex)-\(target.lastPathComponent)")
                backupIndex += 1
                try fm.copyItem(at: target, to: bak)
                journal.append((target, bak))
            } else {
                journal.append((target, nil))
            }
        }

        func rollback() -> [String] {
            for symURL in createdVulkanSymlinks.reversed() {
                _ = try? VulkanRoutingManager.removeManagedSymlinkIfOwned(at: symURL)
            }
            let failures = journal.reversed().compactMap {
                restoreJournaledItem(target: $0.target, backup: $0.backup, isSandbox: isSandbox, env: env)
            }
            if !isSandbox {
                for plistPath in bootedOutDaemonPlists {
                    if fm.fileExists(atPath: env.url(forSystemPath: plistPath).path) {
                        _ = env.runner.run("/bin/launchctl", ["bootstrap", "system", plistPath])
                    }
                }
            }
            if backupIndex == 0 && failures.isEmpty {
                try? fm.removeItem(at: backupDir)
            }
            return failures
        }

        do {
            // AuxKC-first gate: stage ONLY /Library/Extensions/Garnet*.kext and verify the rebuilt
            // AuxKC in stageDir BEFORE booting out LaunchDaemons or mutating any shared Data-volume
            // assets (GarnetMetal.bundle, GarnetVADriver.bundle, firmware/, AuxiliaryKernelExtensions.kc).
            // In BootKC mode, kexts live strictly in EFI/OC/Kexts/; when upgrading from an older
            // AuxKC install, automatically strip Garnet entries from AuxKC (preserving foreign kexts)
            // and remove legacy /Library/Extensions/Garnet*.kext bundles inside the same transaction.
            var stagedAuxKCURL: URL? = nil
            if !isBootKC {
                let extDirURL = env.url(forSystemPath: extensionsDir)
                try assertNotSymlink(url: extDirURL)
                try fm.createDirectory(at: extDirURL, withIntermediateDirectories: true)

                let garnetDst = env.url(forSystemPath: "\(extensionsDir)/Garnet.kext")
                let hdauDst = env.url(forSystemPath: "\(extensionsDir)/GarnetHDAU.kext")
                let accelDst = env.url(forSystemPath: "\(extensionsDir)/GarnetAccel.kext")
                try recordAndBackup(target: garnetDst)
                try replaceItem(from: payloadRoot.appendingPathComponent("Garnet.kext"), to: garnetDst)
                try recordAndBackup(target: hdauDst)
                try replaceItem(from: payloadRoot.appendingPathComponent("GarnetHDAU.kext"), to: hdauDst)
                try recordAndBackup(target: accelDst)
                let accelSrc = payloadRoot.appendingPathComponent(matchedVariantRel)
                try replaceItem(from: accelSrc, to: accelDst)

                if !isSandbox && env.effectiveUID == 0 {
                    for p in [garnetDst.path, hdauDst.path, accelDst.path] {
                        let ch = env.runner.run("/usr/sbin/chown", ["-R", "root:wheel", p])
                        if ch.exitCode != 0 {
                            throw SystemInstallError.transactionFailed("chown root:wheel \(p) failed: \(ch.stderr)")
                        }
                    }
                }
                let kextChmod = env.runner.run("/bin/chmod", ["-R", "go-w,a+rX", garnetDst.path, hdauDst.path, accelDst.path])
                if kextChmod.exitCode != 0 {
                    throw SystemInstallError.transactionFailed("chmod go-w,a+rX kexts failed: \(kextChmod.stderr)")
                }

                // Build temporary AuxKC with preserved foreign kexts + Garnet.kext + GarnetHDAU.kext + GarnetAccel.kext
                let tmpAuxURL = stageDir.appendingPathComponent("AuxiliaryKernelExtensions.kc")
                var kmArgs = [
                    "create", "-n", "aux", "-x", "-z", "--force", "--allow-missing-kdk",
                    "-B", env.url(forSystemPath: env.bootKCPath).path,
                    "-S", env.url(forSystemPath: env.systemKCPath).path,
                    "-A", tmpAuxURL.path
                ]
                for fk in foreignKexts {
                    kmArgs.append("-p")
                    kmArgs.append(resolveForeignKextURL(fk.bundlePath, env: env).path)
                }
                kmArgs.append("-p")
                kmArgs.append(garnetDst.path)
                kmArgs.append("-p")
                kmArgs.append(hdauDst.path)
                kmArgs.append("-p")
                kmArgs.append(accelDst.path)

                let kmCreate = env.runner.run("/usr/bin/kmutil", kmArgs)
                if kmCreate.exitCode != 0 {
                    throw SystemInstallError.kmutilFailed("kmutil create aux failed (\(kmCreate.exitCode)): \(kmCreate.stderr)")
                }

                // Verify newly built AuxKC includes our three kexts AND all preserved foreign kexts
                let kmVerify = env.runner.run("/usr/bin/kmutil", ["inspect", "-A", tmpAuxURL.path, "--show-prelink-info", "--no-header"])
                if kmVerify.exitCode != 0 {
                    throw SystemInstallError.kmutilFailed("kmutil verify new AuxKC failed: \(kmVerify.stderr)")
                }
                let verifiedEntries = try parsePrelinkInfoEntries(from: kmVerify.stdout)
                let verifiedIDs = Set(verifiedEntries.map { $0.bundleID })
                guard verifiedIDs.contains(garnetBundleID),
                      verifiedIDs.contains(hdauBundleID),
                      verifiedIDs.contains(accelBundleID) else {
                    throw SystemInstallError.kmutilFailed("Rebuilt AuxKC missing \(garnetBundleID), \(hdauBundleID), or \(accelBundleID)")
                }
                for fk in foreignKexts where !verifiedIDs.contains(fk.bundleID) {
                    throw SystemInstallError.kmutilFailed("Rebuilt AuxKC dropped foreign kext \(fk.bundleID)")
                }
                stagedAuxKCURL = tmpAuxURL
            } else if legacyAuxKCKextsDetected && !foreignKexts.isEmpty {
                // Pre-build & verify foreign-only AuxKC before mutating disk so cross-mode AuxKC -> BootKC
                // upgrades strip Garnet bundle IDs without dropping any third-party AuxKC extensions.
                let tmpAuxURL = stageDir.appendingPathComponent("AuxiliaryKernelExtensions.kc")
                var kmArgs = [
                    "create", "-n", "aux", "-x", "-z", "--force", "--allow-missing-kdk",
                    "-B", env.url(forSystemPath: env.bootKCPath).path,
                    "-S", env.url(forSystemPath: env.systemKCPath).path,
                    "-A", tmpAuxURL.path
                ]
                for fk in foreignKexts {
                    kmArgs.append("-p")
                    kmArgs.append(resolveForeignKextURL(fk.bundlePath, env: env).path)
                }
                let kmCreate = env.runner.run("/usr/bin/kmutil", kmArgs)
                if kmCreate.exitCode != 0 {
                    throw SystemInstallError.kmutilFailed("kmutil create foreign-only aux during BootKC upgrade failed (\(kmCreate.exitCode)): \(kmCreate.stderr)")
                }
                let kmVerify = env.runner.run("/usr/bin/kmutil", ["inspect", "-A", tmpAuxURL.path, "--show-prelink-info", "--no-header"])
                if kmVerify.exitCode != 0 {
                    throw SystemInstallError.kmutilFailed("kmutil verify foreign-only AuxKC during BootKC upgrade failed: \(kmVerify.stderr)")
                }
                let verifiedIDs = Set(try parsePrelinkInfoEntries(from: kmVerify.stdout).map { $0.bundleID })
                for fk in foreignKexts where !verifiedIDs.contains(fk.bundleID) {
                    throw SystemInstallError.kmutilFailed("Foreign-only AuxKC rebuild dropped foreign kext \(fk.bundleID)")
                }
                for ours in ourAuxKCBundleIDs where verifiedIDs.contains(ours) {
                    throw SystemInstallError.kmutilFailed("Foreign-only AuxKC rebuild still contains Garnet bundle \(ours)")
                }
                stagedAuxKCURL = tmpAuxURL
            }

            // Unload existing LaunchDaemons cleanly when modifying live "/", recording previously loaded labels for rollback
            if !isSandbox {
                for lbl in legacyDaemonLabels {
                    let wasLoaded = env.runner.run("/bin/launchctl", ["print", "system/\(lbl)"]).exitCode == 0
                    let plistPath = "\(launchDaemonsDir)/\(lbl).plist"
                    if wasLoaded && fm.fileExists(atPath: env.url(forSystemPath: plistPath).path) {
                        bootedOutDaemonPlists.append(plistPath)
                    }
                    _ = env.runner.run("/bin/launchctl", ["bootout", "system/\(lbl)"])
                }
            }

            // Remove legacy /Library/Extensions/Garnet*.kext bundles when upgrading AuxKC -> BootKC.
            if isBootKC && !legacyAuxKextPathsPresent.isEmpty {
                for legacyKextAbs in legacyAuxKextPathsPresent {
                    let legacyKextURL = env.url(forSystemPath: legacyKextAbs)
                    if fm.fileExists(atPath: legacyKextURL.path) {
                        try recordAndBackup(target: legacyKextURL)
                        try fm.removeItem(at: legacyKextURL)
                    }
                }
            }

            // Ensure target directories exist
            var dirsToCreate = [
                gpuBundlesDir, launchDaemonsDir,
                nativeSupportDir, "\(nativeSupportDir)/variants",
                GarnetPaths.logsDir, GarnetPaths.translateLogsDir,
                GarnetPaths.xlateDumpDir, GarnetPaths.spvCacheDir
            ]
            if !isBootKC {
                dirsToCreate.append("/Library/KernelCollections")
            }
            if !payloadFwFiles.isEmpty {
                dirsToCreate.append(GarnetPaths.firmwareDir)
            }
            if hasDisplayAudio {
                dirsToCreate.append(GarnetPaths.audioHalDir)
            }
            if hasOpenCL {
                dirsToCreate.append(GarnetPaths.usrLocalLibDir)
                dirsToCreate.append(openclPaths.vendorsDir)
            }
            if hasOpenCLCompiler {
                dirsToCreate.append(GarnetPaths.openclCompilerDir)
            }
            if hasAFMF {
                dirsToCreate.append(GarnetPaths.usrLocalLibDir)
                dirsToCreate.append(GarnetPaths.vulkanRootDir)
                dirsToCreate.append(GarnetPaths.vulkanImplicitLayerDir)
                if !skipUsrLocalAFMFSymlink {
                    dirsToCreate.append(GarnetPaths.usrLocalVulkanImplicitLayerDir)
                }
            }
            for dirAbs in dirsToCreate {
                try assertNotSymlink(url: env.url(forSystemPath: dirAbs))
                try fm.createDirectory(at: env.url(forSystemPath: dirAbs), withIntermediateDirectories: true)
            }
            // Diagnostics are exported by a normal user, who has to reach the logs in here.
            for dirAbs in [GarnetPaths.logsDir, GarnetPaths.translateLogsDir] {
                try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: env.url(forSystemPath: dirAbs).path)
            }
            if options.installVulkanICD {
                var vkDirs = [vulkanICDDir, GarnetPaths.launchAgentsDir, "/usr/local/bin"]
                if hasPayloadVulkanLoader { vkDirs.append(GarnetPaths.vulkanLibDir) }
                if hasPayloadVulkanBridge { vkDirs.append(GarnetPaths.vulkanMvkBridgeDir) }
                for dirAbs in vkDirs {
                    try fm.createDirectory(at: env.url(forSystemPath: dirAbs), withIntermediateDirectories: true)
                }
            }

            // Remove retired system files if present
            for retired in retiredSystemPaths {
                let rURL = env.url(forSystemPath: retired)
                if fm.fileExists(atPath: rURL.path) {
                    try recordAndBackup(target: rURL)
                    try fm.removeItem(at: rURL)
                }
            }
            if !usrLocalAFMFDirIsSymlink {
                let legacyUsrLocalAFMF = env.url(forSystemPath: usrLocalLegacyAFMFLayerPath)
                if fm.fileExists(atPath: legacyUsrLocalAFMF.path) {
                    try recordAndBackup(target: legacyUsrLocalAFMF)
                    try fm.removeItem(at: legacyUsrLocalAFMF)
                }
            }

            // Stage externalized firmware blobs + manifest.sha256 into /Library/Application Support/Garnet/firmware/
            // and prune any obsolete .bin blobs that are no longer part of the new payload.
            if !payloadFwFiles.isEmpty {
                let fwDstDir = env.url(forSystemPath: GarnetPaths.firmwareDir)
                try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: fwDstDir.path)
                let newFwSet = Set(payloadFwFiles)
                if let existingFwNames = try? fm.contentsOfDirectory(atPath: fwDstDir.path) {
                    for existingName in existingFwNames.sorted() where existingName.hasSuffix(".bin") && !newFwSet.contains(existingName) {
                        let obsoleteURL = fwDstDir.appendingPathComponent(existingName)
                        try assertNotSymlink(url: obsoleteURL)
                        try recordAndBackup(target: obsoleteURL)
                        try fm.removeItem(at: obsoleteURL)
                    }
                }
                for fwName in payloadFwFiles {
                    let fwSrc = payloadFwDir.appendingPathComponent(fwName)
                    let fwDst = fwDstDir.appendingPathComponent(fwName)
                    try recordAndBackup(target: fwDst)
                    try replaceItem(from: fwSrc, to: fwDst)
                    try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: fwDst.path)
                }
            }

            // Copy GarnetMetal.bundle and (when bundled) standalone RADV + GarnetVADriver.bundle
            let stagedHasBundledRadv = fm.fileExists(atPath: stagedMetal.appendingPathComponent("Contents/Resources/libvulkan_radeon.dylib").path)
            let metalDst = env.url(forSystemPath: "\(gpuBundlesDir)/GarnetMetal.bundle")
            try recordAndBackup(target: metalDst)
            try replaceDirectoryPreferringSwap(from: stagedMetal, to: metalDst, isSandbox: isSandbox, env: env)
            if !stagedHasBundledRadv {
                for staleRel in [
                    "Contents/Resources/libvulkan_radeon.dylib",
                    "Contents/Resources/libgarnet_m2vrt.dylib"
                ] {
                    let staleURL = metalDst.appendingPathComponent(staleRel)
                    if fm.fileExists(atPath: staleURL.path) {
                        try? fm.removeItem(at: staleURL)
                    }
                }
            }
            if hasPayloadStandaloneRadv {
                let vkBundleURL = env.url(forSystemPath: GarnetPaths.vulkanBundlePath)
                if !fm.fileExists(atPath: vkBundleURL.path) {
                    try recordAndBackup(target: vkBundleURL)
                }
                for rel in ["", "/Contents", "/Contents/Resources"] {
                    let dirAbs = GarnetPaths.vulkanBundlePath + rel
                    let dirURL = env.url(forSystemPath: dirAbs)
                    try assertNotSymlink(url: dirURL)
                    try fm.createDirectory(at: dirURL, withIntermediateDirectories: true)
                    try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: dirURL.path)
                }
                let vkPlistURL = vkBundleURL.appendingPathComponent("Contents/Info.plist")
                try recordAndBackup(target: vkPlistURL)
                let vkPlist = try PropertyListSerialization.data(
                    fromPropertyList: [
                        "CFBundleIdentifier": GarnetPaths.vulkanBundleID,
                        "CFBundleName": "GarnetVulkan",
                        "CFBundlePackageType": "BNDL"
                    ],
                    format: .xml,
                    options: 0
                )
                try vkPlist.write(to: vkPlistURL, options: .atomic)
                try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: vkPlistURL.path)
                let radvDst = env.url(forSystemPath: GarnetPaths.sharedRadvDylibPath)
                try recordAndBackup(target: radvDst)
                try replaceFileAtomically(
                    from: payloadStandaloneRadvSrc,
                    to: radvDst,
                    posixPermissions: 0o755
                )
            } else {
                let vkBundleURL = env.url(forSystemPath: GarnetPaths.vulkanBundlePath)
                if DowngradeAndUpgradeBridge.isManagedGarnetBundle(at: vkBundleURL, expectedBundleID: GarnetPaths.vulkanBundleID) {
                    try recordAndBackup(target: vkBundleURL)
                    try fm.removeItem(at: vkBundleURL)
                }
            }
            if hasVADriver {
                let vaSrc = payloadRoot.appendingPathComponent(GarnetPaths.vaDriverPayloadRelPath)
                try PayloadVerifier.verifyVADriverBundle(at: vaSrc)
                try recordAndBackup(target: vaDriverDstURL)
                try replaceDirectoryPreferringSwap(from: vaSrc, to: vaDriverDstURL, isSandbox: isSandbox, env: env)
            } else if fm.fileExists(atPath: vaDriverDstURL.path) {
                try recordAndBackup(target: vaDriverDstURL)
                try fm.removeItem(at: vaDriverDstURL)
            }
            if hasZinkGLBundle {
                try recordAndBackup(target: zinkBundleDstURL)
                try replaceDirectoryPreferringSwap(from: zinkBundleSrcURL, to: zinkBundleDstURL, isSandbox: isSandbox, env: env)
            } else if DowngradeAndUpgradeBridge.isManagedGarnetBundle(at: zinkBundleDstURL, expectedBundleID: GarnetPaths.zinkGLBundleID) {
                try recordAndBackup(target: zinkBundleDstURL)
                try fm.removeItem(at: zinkBundleDstURL)
            }
            if hasDisplayAudio {
                try recordAndBackup(target: displayAudioDstURL)
                try replaceItem(from: displayAudioSrcURL, to: displayAudioDstURL)
            }
            if hasOpenCL {
                for dirAbs in ["/usr/local", GarnetPaths.usrLocalLibDir, openclPaths.rootDir, openclPaths.vendorsDir] {
                    let dirURL = env.url(forSystemPath: dirAbs)
                    try assertNotSymlink(url: dirURL)
                    if let attrs = try? fm.attributesOfItem(atPath: dirURL.path),
                       let perms = attrs[.posixPermissions] as? Int,
                       (perms & 0o777) == 0o700 {
                        try? fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: dirURL.path)
                    }
                }
                let openclDylibDst = env.url(forSystemPath: openclDylibPath)
                try recordAndBackup(target: openclDylibDst)
                try replaceFileAtomically(
                    from: openclDylibSrcURL,
                    to: openclDylibDst,
                    posixPermissions: 0o755
                )
                let openclICDDst = env.url(forSystemPath: openclPaths.icdPath)
                try recordAndBackup(target: openclICDDst)
                try replaceFileAtomically(
                    from: openclICDSrcURL,
                    to: openclICDDst,
                    posixPermissions: 0o644
                )
            }
            if hasOpenCLCompiler {
                // libgarnetopencl.dylib refuses a compiler that anyone but root could replace.
                for dirAbs in [GarnetPaths.supportRoot, GarnetPaths.openclCompilerDir] {
                    let dirURL = env.url(forSystemPath: dirAbs)
                    try assertNotSymlink(url: dirURL)
                    try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: dirURL.path)
                }
                let compilerDst = env.url(forSystemPath: GarnetPaths.openclCompilerPath)
                try recordAndBackup(target: compilerDst)
                try replaceFileAtomically(from: openclCompilerSrcURL, to: compilerDst, posixPermissions: 0o755)
            }
            if hasAFMF {
                var afmfPermDirs = [
                    "/usr/local", GarnetPaths.usrLocalLibDir,
                    GarnetPaths.vulkanRootDir, GarnetPaths.vulkanImplicitLayerDir
                ]
                if !skipUsrLocalAFMFSymlink {
                    afmfPermDirs.append(contentsOf: [
                        "/usr/local/share", "/usr/local/share/vulkan",
                        GarnetPaths.usrLocalVulkanImplicitLayerDir
                    ])
                }
                for dirAbs in afmfPermDirs {
                    let dirURL = env.url(forSystemPath: dirAbs)
                    try assertNotSymlink(url: dirURL)
                    if let attrs = try? fm.attributesOfItem(atPath: dirURL.path),
                       let perms = attrs[.posixPermissions] as? Int,
                       (perms & 0o777) == 0o700 {
                        try? fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: dirURL.path)
                    }
                }
                let afmfDylibDst = env.url(forSystemPath: afmfDylibPath)
                try recordAndBackup(target: afmfDylibDst)
                try replaceFileAtomically(
                    from: afmfDylibSrcURL,
                    to: afmfDylibDst,
                    posixPermissions: 0o755
                )
                let afmfManifestDst = env.url(forSystemPath: afmfLayerManifestPath)
                try recordAndBackup(target: afmfManifestDst)
                try replaceFileAtomically(
                    from: afmfManifestSrcURL,
                    to: afmfManifestDst,
                    posixPermissions: 0o644
                )
                if !skipUsrLocalAFMFSymlink {
                    let usrLocalManifestDst = env.url(forSystemPath: usrLocalAFMFLayerManifestPath)
                    try recordAndBackup(target: usrLocalManifestDst)
                    try replaceFileAtomically(
                        from: afmfManifestSrcURL,
                        to: usrLocalManifestDst,
                        posixPermissions: 0o644
                    )
                }
            }

            // Copy native support tools & metadata
            for rel in nativeSupportFiles {
                let src = payloadRoot.appendingPathComponent(rel)
                let dst = env.url(forSystemPath: "\(nativeSupportDir)/\(rel)")
                try recordAndBackup(target: dst)
                try replaceItem(from: src, to: dst)
            }
            let varIdxDst = env.url(forSystemPath: "\(nativeSupportDir)/variants/index.json")
            try recordAndBackup(target: varIdxDst)
            try replaceItem(from: payloadRoot.appendingPathComponent("variants/index.json"), to: varIdxDst)
            let profileDst = env.url(forSystemPath: "\(nativeSupportDir)/profile")
            try recordAndBackup(target: profileDst)
            try Data("native\n".utf8).write(to: profileDst, options: .atomic)
            try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: profileDst.path)

            // Idempotent v0.1.0 -> Garnet app-denylist migration BEFORE cleaning legacy RDNA4/native:
            // preserve existing Garnet denylist; else migrate legacy RDNA4 denylist; else seed default.
            if !denylistExists {
                try recordAndBackup(target: denylistURL)
                if legacyDenylistExists {
                    try replaceItem(from: legacyDenylistURL, to: denylistURL)
                } else {
                    try replaceItem(from: payloadRoot.appendingPathComponent("default-app-denylist.txt"), to: denylistURL)
                }
            }

            // Clean retired native-translate sockets and legacy v0.1.0 runtime dirs
            // (NEVER touches RDNA4/hardware-test or its backups).
            removeLegacyTranslateSockets(env: env)
            for legacyAbs in GarnetPaths.legacyRuntimeCleanupPaths {
                let legURL = env.url(forSystemPath: legacyAbs)
                if fm.fileExists(atPath: legURL.path) {
                    try recordAndBackup(target: legURL)
                    try fm.removeItem(at: legURL)
                }
            }

            // Copy recovery LaunchDaemon (shader translation runs in-process via libgarnet_m2vrt).
            let recoverySrc = payloadRoot.appendingPathComponent("com.garnet.recovery.plist")
            let recoveryDst = env.url(forSystemPath: GarnetPaths.recoveryDaemonPath)
            try recordAndBackup(target: recoveryDst)
            try replaceItem(from: recoverySrc, to: recoveryDst)

            // Copy self-contained garnetctl binary so com.garnet.recovery works even if Garnet.app was removed.
            if let cliSrc = resolvedSelfCLIURL {
                try assertNotSymlink(url: cliSrc)
                let cliDst = env.url(forSystemPath: GarnetPaths.selfContainedCLIPath)
                try recordAndBackup(target: cliDst)
                try replaceItem(from: cliSrc, to: cliDst)
                try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: cliDst.path)
            }

            // Copy garnet-shader-prewarm when bundled; remove stale 0.4.0 prewarm binary & cache on downgrade.
            let prewarmSrc = payloadRoot.appendingPathComponent("garnet-shader-prewarm")
            let prewarmDst = env.url(forSystemPath: GarnetPaths.shaderPrewarmBinPath)
            if fm.fileExists(atPath: prewarmSrc.path) {
                try assertNotSymlink(url: prewarmSrc)
                try recordAndBackup(target: prewarmDst)
                try replaceItem(from: prewarmSrc, to: prewarmDst)
                try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: prewarmDst.path)
            } else {
                if fm.fileExists(atPath: prewarmDst.path) {
                    try assertNotSymlink(url: prewarmDst)
                    try recordAndBackup(target: prewarmDst)
                    try fm.removeItem(at: prewarmDst)
                }
                let psoDir = env.url(forSystemPath: GarnetPaths.psoPrewarmCacheDir)
                if fm.fileExists(atPath: psoDir.path) {
                    try assertNotSymlink(url: psoDir)
                    try recordAndBackup(target: psoDir)
                    try fm.removeItem(at: psoDir)
                    _ = rmdir(psoDir.deletingLastPathComponent().path)
                }
            }

            // Copy optional Vulkan ICD, loader, MoltenVK re-export bridge, LaunchAgent, and safe /usr/local symlinks
            if options.installVulkanICD {
                let icdDst = env.url(forSystemPath: vulkanICDPath)
                try recordAndBackup(target: icdDst)
                try replaceItem(
                    from: payloadRoot.appendingPathComponent("optional/vulkan/radeon_icd.x86_64.json"),
                    to: icdDst
                )
                try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: icdDst.path)

                if hasPayloadVulkanLoader {
                    let loaderDst = env.url(forSystemPath: GarnetPaths.vulkanLoaderDylibPath)
                    try recordAndBackup(target: loaderDst)
                    try replaceItem(from: payloadVulkanLoaderSrc, to: loaderDst)
                    try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: loaderDst.path)
                    let sym1 = env.url(forSystemPath: GarnetPaths.usrLocalLibVulkan1Path)
                    if try VulkanRoutingManager.installManagedSymlinkIfSafe(
                        linkURL: sym1,
                        targetPath: GarnetPaths.vulkanLoaderDylibPath
                    ) == .created {
                        createdVulkanSymlinks.append(sym1)
                    }
                    let sym2 = env.url(forSystemPath: GarnetPaths.usrLocalLibVulkanPath)
                    if try VulkanRoutingManager.installManagedSymlinkIfSafe(
                        linkURL: sym2,
                        targetPath: GarnetPaths.vulkanLoaderDylibPath
                    ) == .created {
                        createdVulkanSymlinks.append(sym2)
                    }
                }
                if hasPayloadVulkanBridge {
                    let bridgeDst = env.url(forSystemPath: GarnetPaths.vulkanMvkBridgeDylibPath)
                    try recordAndBackup(target: bridgeDst)
                    try replaceItem(from: payloadVulkanBridgeSrc, to: bridgeDst)
                    try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: bridgeDst.path)
                }

                if !skipUsrLocalVulkanICDSymlink {
                    let icdSym = env.url(forSystemPath: GarnetPaths.usrLocalVulkanICDPath)
                    if try VulkanRoutingManager.installManagedSymlinkIfSafe(
                        linkURL: icdSym,
                        targetPath: GarnetPaths.vulkanICDPath
                    ) == .created {
                        createdVulkanSymlinks.append(icdSym)
                    }
                }

                let agentData = try VulkanRoutingManager.generateLaunchAgentPlist()
                let agentDst = env.url(forSystemPath: GarnetPaths.vulkanEnvAgentPath)
                try recordAndBackup(target: agentDst)
                try writeDataReplacingItem(agentData, to: agentDst)
                try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: agentDst.path)

                let vkCfgDst = env.url(forSystemPath: GarnetPaths.vulkanRoutingConfigPath)
                try recordAndBackup(target: vkCfgDst)
                var vkCfg = VulkanRoutingManager.loadConfig(env: env)
                vkCfg.globalRoutingEnabled = true
                try VulkanRoutingManager.saveConfig(vkCfg, env: env, scope: .system)

                let radvDst = env.url(forSystemPath: radvAppBinPath)
                try recordAndBackup(target: radvDst)
                try replaceItem(
                    from: payloadRoot.appendingPathComponent("optional/vulkan/radv-app.sh"),
                    to: radvDst
                )
                try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: radvDst.path)
            } else {
                try DowngradeAndUpgradeBridge.reconcileExistingVulkanICDWhenSkipped(
                    payloadRoot: payloadRoot,
                    stagedHasBundledRadv: stagedHasBundledRadv,
                    hasStandaloneRadv: hasPayloadStandaloneRadv,
                    env: env,
                    recordAndBackup: recordAndBackup
                )
            }
            DowngradeAndUpgradeBridge.purgeStaleSpvCacheContentsIfPureNative(
                stagedHasBundledRadv: stagedHasBundledRadv,
                env: env
            )

            // Copy optional OpenGL 4.6 Zink runtime (/Library/Vulkan/gl/) + com.garnet.opengl-env.plist
            if hasPayloadOpenGL || hasZinkGLBundle {
                let glDstDir = env.url(forSystemPath: GarnetPaths.openglRootDir)
                try assertNotSymlink(url: glDstDir)
                try recordAndBackup(target: glDstDir)
                if fm.fileExists(atPath: glDstDir.path) {
                    try fm.removeItem(at: glDstDir)
                }
                try fm.createDirectory(at: glDstDir, withIntermediateDirectories: true)
                try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: glDstDir.path)
                try fm.createDirectory(at: env.url(forSystemPath: GarnetPaths.launchAgentsDir), withIntermediateDirectories: true)

                if hasPayloadOpenGL {
                    var glDylibsToCopy = OpenGLRoutingManager.fixedNativeDylibNames
                    if let galliumName = payloadGLGalliumName {
                        glDylibsToCopy.append(galliumName)
                    }
                    for libName in glDylibsToCopy {
                        let src = payloadGLDir.appendingPathComponent(libName)
                        let dst = glDstDir.appendingPathComponent(libName)
                        try replaceItem(from: src, to: dst)
                        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: dst.path)
                    }
                    try fm.createSymbolicLink(
                        atPath: glDstDir.appendingPathComponent("libEGL.dylib").path,
                        withDestinationPath: "libEGL.1.dylib"
                    )
                    try fm.createSymbolicLink(
                        atPath: glDstDir.appendingPathComponent("libGLESv2.dylib").path,
                        withDestinationPath: "libGLESv2.2.dylib"
                    )
                    try fm.createSymbolicLink(
                        atPath: glDstDir.appendingPathComponent("libglfw.dylib").path,
                        withDestinationPath: "libglfw.3.dylib"
                    )
                    if hasPayloadOpenGLTest {
                        let dst = glDstDir.appendingPathComponent("garnet-gl-test")
                        try replaceItem(from: payloadGLTestSrc, to: dst)
                        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: dst.path)
                    }
                    if hasPayloadOpenGLWin64 {
                        let win64DstDir = glDstDir.appendingPathComponent("win64")
                        try fm.createDirectory(at: win64DstDir, withIntermediateDirectories: true)
                        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: win64DstDir.path)
                        for fname in OpenGLRoutingManager.win64DLLNames + ["MANIFEST.sha256"] {
                            let src = payloadGLWin64Dir.appendingPathComponent(fname)
                            let dst = win64DstDir.appendingPathComponent(fname)
                            try replaceItem(from: src, to: dst)
                            try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: dst.path)
                        }
                    }
                } else {
                    // Compatibility symlinks into /Library/GPUBundles/GarnetZinkGLDriver.bundle
                    try fm.createSymbolicLink(
                        atPath: glDstDir.appendingPathComponent("libGLzink.dylib").path,
                        withDestinationPath: GarnetPaths.zinkGLExecutablePath
                    )
                    var bundleResLinks = ["libEGL.1.dylib", "libGLESv2.2.dylib", "libglfw.3.dylib"]
                    if let galliumName = zinkBundleGalliumName {
                        bundleResLinks.append(galliumName)
                    }
                    for libName in bundleResLinks {
                        try fm.createSymbolicLink(
                            atPath: glDstDir.appendingPathComponent(libName).path,
                            withDestinationPath: "\(GarnetPaths.zinkGLResourcesDir)/\(libName)"
                        )
                    }
                    try fm.createSymbolicLink(
                        atPath: glDstDir.appendingPathComponent("libEGL.dylib").path,
                        withDestinationPath: "libEGL.1.dylib"
                    )
                    try fm.createSymbolicLink(
                        atPath: glDstDir.appendingPathComponent("libGLESv2.dylib").path,
                        withDestinationPath: "libGLESv2.2.dylib"
                    )
                    try fm.createSymbolicLink(
                        atPath: glDstDir.appendingPathComponent("libglfw.dylib").path,
                        withDestinationPath: "libglfw.3.dylib"
                    )
                }

                let glAgentData = try OpenGLRoutingManager.generateLaunchAgentPlist()
                let glAgentDst = env.url(forSystemPath: GarnetPaths.openglEnvAgentPath)
                try recordAndBackup(target: glAgentDst)
                try writeDataReplacingItem(glAgentData, to: glAgentDst)
                try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: glAgentDst.path)

                let glCfgURL = env.url(forSystemPath: GarnetPaths.openGLRoutingConfigPath)
                if !fm.fileExists(atPath: glCfgURL.path) {
                    try recordAndBackup(target: glCfgURL)
                    try OpenGLRoutingManager.saveConfig(
                        OpenGLRoutingConfig(
                            version: 2,
                            enabled: true,
                            globalLWJGLEnabled: false,
                            mode: .whitelist
                        ),
                        env: env,
                        scope: .system
                    )
                }
            }

            // Permissions & ownership on real system root (set permissions AFTER chown so special bits like 01777 stick)
            let execNames = ["recover-uninstall.sh", "garnettest", "native-bundle-check", "mtlprobe-direct"]
            for name in execNames {
                let p = env.url(forSystemPath: "\(nativeSupportDir)/\(name)").path
                try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: p)
            }
            if !isSandbox && env.effectiveUID == 0 {
                var chownPaths = [metalDst.path,
                                  env.url(forSystemPath: GarnetPaths.recoveryDaemonPath).path,
                                  env.url(forSystemPath: GarnetPaths.supportRoot).path,
                                  env.url(forSystemPath: GarnetPaths.xlateDumpDir).path]
                if hasPayloadStandaloneRadv {
                    chownPaths.append(env.url(forSystemPath: GarnetPaths.vulkanBundlePath).path)
                }
                if hasVADriver {
                    chownPaths.append(vaDriverDstURL.path)
                }
                if hasZinkGLBundle {
                    chownPaths.append(zinkBundleDstURL.path)
                }
                if hasDisplayAudio {
                    chownPaths.append(displayAudioDstURL.path)
                }
                if hasOpenCL {
                    chownPaths.append(env.url(forSystemPath: openclDylibPath).path)
                    chownPaths.append(env.url(forSystemPath: openclPaths.rootDir).path)
                }
                if hasAFMF {
                    chownPaths.append(env.url(forSystemPath: afmfDylibPath).path)
                    chownPaths.append(env.url(forSystemPath: GarnetPaths.vulkanImplicitLayerDir).path)
                    if !skipUsrLocalAFMFSymlink {
                        chownPaths.append(env.url(forSystemPath: usrLocalAFMFLayerManifestPath).path)
                    }
                }
                if options.installVulkanICD {
                    chownPaths.append(env.url(forSystemPath: GarnetPaths.vulkanRootDir).path)
                    chownPaths.append(env.url(forSystemPath: GarnetPaths.vulkanEnvAgentPath).path)
                    chownPaths.append(env.url(forSystemPath: radvAppBinPath).path)
                }
                if hasPayloadOpenGL || hasZinkGLBundle {
                    chownPaths.append(env.url(forSystemPath: GarnetPaths.openglRootDir).path)
                    chownPaths.append(env.url(forSystemPath: GarnetPaths.openglEnvAgentPath).path)
                }
                for p in chownPaths {
                    let ch = env.runner.run("/usr/sbin/chown", ["-R", "root:wheel", p])
                    if ch.exitCode != 0 {
                        throw SystemInstallError.transactionFailed("chown root:wheel \(p) failed: \(ch.stderr)")
                    }
                }
                try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: env.url(forSystemPath: GarnetPaths.recoveryDaemonPath).path)
                let chSpv = env.runner.run("/usr/sbin/chown", ["-hR", "nobody:nobody", GarnetPaths.spvCacheDir])
                if chSpv.exitCode != 0 {
                    throw SystemInstallError.transactionFailed("chown nobody:nobody \(GarnetPaths.spvCacheDir) failed: \(chSpv.stderr)")
                }
                let chLog = env.runner.run("/usr/sbin/chown", ["nobody:nobody", GarnetPaths.translateLogsDir])
                if chLog.exitCode != 0 {
                    throw SystemInstallError.transactionFailed("chown nobody:nobody \(GarnetPaths.translateLogsDir) failed: \(chLog.stderr)")
                }
            }
            // Enforce world-readable o+rX (required by WebKit.GPUProcess.sb) and non-writable go-w on Metal bundle.
            let cm = env.runner.run("/bin/chmod", ["-R", "go-w,a+rX", metalDst.path])
            if cm.exitCode != 0 {
                throw SystemInstallError.transactionFailed("chmod go-w,a+rX failed: \(cm.stderr)")
            }
            if hasPayloadStandaloneRadv {
                let vkBundleURL = env.url(forSystemPath: GarnetPaths.vulkanBundlePath)
                let vkChmod = env.runner.run("/bin/chmod", ["-R", "go-w,a+rX", vkBundleURL.path])
                if vkChmod.exitCode != 0 {
                    throw SystemInstallError.transactionFailed("chmod go-w,a+rX \(vkBundleURL.path) failed: \(vkChmod.stderr)")
                }
                stripQuarantineXattr(at: vkBundleURL)
            }
            if hasVADriver {
                // Enforce root-owned, non-group/world-writable 0755/0644 modes for kernel MACF checks.
                let vaChmod = env.runner.run("/bin/chmod", ["-R", "go-w,a+rX", vaDriverDstURL.path])
                if vaChmod.exitCode != 0 {
                    throw SystemInstallError.transactionFailed("chmod go-w,a+rX \(vaDriverDstURL.path) failed: \(vaChmod.stderr)")
                }
                try enforceVADriverPermissions(at: vaDriverDstURL)
            }
            if hasZinkGLBundle {
                let zinkChmod = env.runner.run("/bin/chmod", ["-R", "go-w,a+rX", zinkBundleDstURL.path])
                if zinkChmod.exitCode != 0 {
                    throw SystemInstallError.transactionFailed("chmod go-w,a+rX \(zinkBundleDstURL.path) failed: \(zinkChmod.stderr)")
                }
                try enforceZinkGLBundlePermissions(at: zinkBundleDstURL)
            }
            if hasDisplayAudio {
                let audioChmod = env.runner.run("/bin/chmod", ["-R", "go-w,a+rX", displayAudioDstURL.path])
                if audioChmod.exitCode != 0 {
                    throw SystemInstallError.transactionFailed("chmod go-w,a+rX \(displayAudioDstURL.path) failed: \(audioChmod.stderr)")
                }
                try fm.setAttributes(
                    [.posixPermissions: 0o755],
                    ofItemAtPath: displayAudioDstURL.appendingPathComponent("Contents/MacOS/\(GarnetPaths.displayAudioExecutableName)").path
                )
                try fm.setAttributes(
                    [.posixPermissions: 0o644],
                    ofItemAtPath: displayAudioDstURL.appendingPathComponent("Contents/Info.plist").path
                )
            }
            if hasOpenCL {
                try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: env.url(forSystemPath: openclDylibPath).path)
                try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: env.url(forSystemPath: openclPaths.icdPath).path)
            }
            if hasAFMF {
                try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: env.url(forSystemPath: afmfDylibPath).path)
                try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: env.url(forSystemPath: afmfLayerManifestPath).path)
                if !skipUsrLocalAFMFSymlink {
                    try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: env.url(forSystemPath: usrLocalAFMFLayerManifestPath).path)
                }
            }
            try fm.setAttributes([.posixPermissions: 0o1777], ofItemAtPath: env.url(forSystemPath: GarnetPaths.xlateDumpDir).path)
            try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: env.url(forSystemPath: GarnetPaths.spvCacheDir).path)

            // Commit pre-verified AuxKC atomically last once all Data-volume assets are in place.
            if let tmpAuxURL = stagedAuxKCURL {
                let auxDst = env.url(forSystemPath: auxKCPath)
                try recordAndBackup(target: auxDst)
                try replaceItem(from: tmpAuxURL, to: auxDst)
                try? fm.setAttributes([.posixPermissions: 0o600], ofItemAtPath: auxDst.path)
                if !isSandbox && env.effectiveUID == 0 {
                    _ = env.runner.run("/usr/sbin/chown", ["root:wheel", auxDst.path])
                }
            } else if isBootKC && legacyAuxKCKextsDetected && foreignKexts.isEmpty {
                let auxDst = env.url(forSystemPath: auxKCPath)
                if fm.fileExists(atPath: auxDst.path) {
                    try recordAndBackup(target: auxDst)
                    try fm.removeItem(at: auxDst)
                }
            }
        } catch {
            throw errorAfterRollback(error, failures: rollback(), backupDir: backupDir)
        }

        let clearedIconCaches = clearIconCachesBestEffort(env: env)
        pruneOldBackups(in: backupsRoot, prefix: "install-")
        let cacheNote = clearedIconCaches.isEmpty ? "" : "; cleared \(clearedIconCaches.count) macOS icon cache path(s)"
        let mediaExtReg = DiagnosticsManager.registerMediaExtension(
            env: env,
            forceRegister: true,
            attemptEnable: true,
            overrideExplicitDisable: false
        )
        // Failures of the replaced install must not keep the new one parked.
        DiagnosticsManager.clearUnprovenWatchdogStrikeFile(env: env)
        let watchdogArm = armPostInstallBootWatchdog(env: env)
        let watchdogNote: String
        if watchdogArm.armed {
            watchdogNote = "; armed one-shot boot watchdog (GarnetBootWatchdog=1)"
        } else if let warn = watchdogArm.warning {
            watchdogNote = "; warning: \(warn)"
        } else {
            watchdogNote = ""
        }
        if !hasPayloadStandaloneRadv && !hasPayloadShaderPrewarm {
            _ = DowngradeAndUpgradeBridge.clearOdV2AndHelperStateBestEffort(env: env)
        }
        let prewarmNote: String
        if hasPayloadShaderPrewarm {
            prewarmNote = runShaderPrewarmBestEffort(env: env).installSummarySuffix
        } else {
            prewarmNote = ""
        }

        let usrLocalVulkanNote = skipUsrLocalVulkanICDSymlink
            ? "; skipped optional /usr/local/share/vulkan/icd.d convenience link because a parent Vulkan directory is a symlink (primary ICD installed under /Library/Vulkan/icd.d)"
            : ""
        let usrLocalAFMFNote = skipUsrLocalAFMFSymlink
            ? "; skipped optional /usr/local/share/vulkan/implicit_layer.d AFMF mirror because a parent Vulkan directory is a symlink (primary AFMF layer installed under /Library/Vulkan/implicit_layer.d)"
            : ""
        let bootKCAuxNote: String
        if legacyAuxKCKextsDetected {
            bootKCAuxNote = foreignKexts.isEmpty
                ? "automatically removed legacy AuxKC kexts & AuxiliaryKernelExtensions.kc; ESP untouched"
                : "automatically removed legacy AuxKC kexts & stripped Garnet entries from AuxKC (\(foreignKexts.count) foreign kext(s) preserved); ESP untouched"
        } else {
            bootKCAuxNote = "/Library/Extensions, AuxKC & ESP untouched"
        }

        return InstallPlanResult(
            executed: true,
            dryRun: false,
            installMode: options.installMode,
            payloadVersion: verified.garnetVersion,
            matchedLayoutId: matchedLayoutId,
            matchedShortId: matchedShortId,
            matchedVariantRelPath: matchedVariantRel,
            preservedForeignAuxKexts: foreignKexts,
            plannedPaths: planned,
            vulkanICDInstalled: options.installVulkanICD,
            vaDriverInstalled: hasVADriver,
            zinkGLBundleInstalled: hasZinkGLBundle,
            denylistPreservedOnUpgrade: willPreserveOrMigrateDenylist,
            firmwareStagedCount: payloadFwFiles.count,
            legacyAuxKCKextsDetected: legacyAuxKCKextsDetected,
            mediaExtension: mediaExtReg.status,
            backupDirectory: backupDir.path,
            message: isBootKC
                ? "Installed Garnet \(verified.garnetVersion) Data-volume components and \(payloadFwFiles.count) externalized firmware file(s) (Full SIP BootKC mode; \(bootKCAuxNote))\(cacheNote)\(watchdogNote)\(prewarmNote)\(usrLocalVulkanNote)\(usrLocalAFMFNote). Configure EFI/OC/Kexts/ with garnetctl configure-oc --mode bootkc (or OpenCore Assistant) and reboot."
                : "Installed Garnet \(verified.garnetVersion) (layout \(matchedShortId)) to system disk & AuxKC\(cacheNote)\(watchdogNote)\(prewarmNote)\(usrLocalVulkanNote)\(usrLocalAFMFNote); reboot required to activate. ESP was not modified."
        )
    }

    public static func uninstall(options: UninstallOptions, env: HostEnvironment) throws -> UninstallPlanResult {
        let isSandbox = env.sysRoot.path != "/"
        if !options.dryRun {
            if !isSandbox && env.effectiveUID != 0 {
                throw SystemInstallError.permissionDenied("Real system disk uninstall requires root privileges")
            }
            if isSandbox && env.effectiveUID != 0 && !options.allowNonRootSandbox {
                throw SystemInstallError.permissionDenied("Sandbox uninstall requires allowNonRootSandbox=true when non-root")
            }
        }

        // A third-party kext that is gone cannot be relinked, and must not keep Garnet installed.
        let auxState = try inspectAuxKCState(env: env, allowUnreadableInDryRun: options.dryRun, skipMissingForeign: true)
        let foreignKexts = auxState.foreignKexts
        let fm = FileManager.default
        let openclPaths = resolvedOpenCLPaths(env: env)
        let usrLocalAFMFDirIsSymlink = isSymlink(url: env.url(forSystemPath: "/usr/local/share/vulkan"))
            || isSymlink(url: env.url(forSystemPath: GarnetPaths.usrLocalVulkanImplicitLayerDir))
        let hasGarnetOrRetiredInLE = (["\(extensionsDir)/Garnet.kext", "\(extensionsDir)/GarnetHDAU.kext", "\(extensionsDir)/GarnetAccel.kext"]
            + retiredSystemPaths.filter { $0.hasPrefix("\(extensionsDir)/") })
            .contains { fm.fileExists(atPath: env.url(forSystemPath: $0).path) }
        let needsAuxKCMutation = auxState.hasGarnetOrRetired || hasGarnetOrRetiredInLE
        let missingForeignNote = !needsAuxKCMutation || auxState.missingForeign.isEmpty ? "" :
            " WARNING: left out of the AuxKC because the kext is no longer on disk: "
            + auxState.missingForeign.map { "\($0.bundleID) (\($0.bundlePath))" }.joined(separator: ", ") + "."

        var managedPaths = [
            "\(extensionsDir)/Garnet.kext",
            "\(extensionsDir)/GarnetHDAU.kext",
            "\(extensionsDir)/GarnetAccel.kext",
            "\(gpuBundlesDir)/GarnetMetal.bundle",
            GarnetPaths.vaDriverBundlePath,
            GarnetPaths.zinkGLBundlePath,
            GarnetPaths.vulkanBundlePath,
            GarnetPaths.displayAudioBundlePath,
            "/Library/Audio/Plug-Ins/HAL/GarnetDisplayAudioPlugIn.driver",
            openclDylibPath,
            openclPaths.icdPath,
            GarnetPaths.openclCompilerDir,
            GarnetPaths.vulkanSupportDir,
            afmfLayerManifestPath,
            "/Library/Vulkan/implicit_layer.d/garnet_afmf_layer.json",
            afmfDylibPath,
            "/Library/Vulkan/lib/libgarnet_afmf_layer.dylib",
            "\(launchDaemonsDir)/com.garnet.native-translate.plist",
            "\(launchDaemonsDir)/org.garnet.cache-janitor.plist",
            "\(GarnetPaths.launchAgentsDir)/org.garnet.cache-janitor.plist",
            GarnetPaths.recoveryDaemonPath,
            GarnetPaths.fanProfileDaemonPath,
            GarnetPaths.tuningProfilePath,
            GarnetPaths.fanProfileLogPath,
            GarnetPaths.vulkanEnvAgentPath,
            GarnetPaths.vulkanRoutingConfigPath,
            GarnetPaths.openglEnvAgentPath,
            GarnetPaths.openglRoutingConfigPath,
            GarnetPaths.selfContainedCLIPath,
            GarnetPaths.shaderPrewarmBinPath,
            GarnetPaths.psoPrewarmCacheDir,
            // Other Vulkan software may keep files in these two directories: only ours go.
            GarnetPaths.vulkanICDPath,
            GarnetPaths.vulkanLoaderDylibPath,
            GarnetPaths.vulkanMvkBridgeDir,
            GarnetPaths.vulkanCXRootMirrorDir,
            GarnetPaths.openglRootDir,
            radvAppBinPath
        ]
        if !usrLocalAFMFDirIsSymlink {
            managedPaths.append(usrLocalAFMFLayerManifestPath)
            managedPaths.append(usrLocalLegacyAFMFLayerPath)
        }
        for rel in nativeSupportFiles {
            managedPaths.append("\(nativeSupportDir)/\(rel)")
        }
        managedPaths.append("\(nativeSupportDir)/profile")
        managedPaths.append("\(nativeSupportDir)/variants/index.json")
        managedPaths.append(GarnetPaths.firmwareDir)
        managedPaths.append(GarnetPaths.xlateDumpDir)
        managedPaths.append(GarnetPaths.spvCacheDir)
        if options.removeDenylist {
            managedPaths.append(DenylistManager.denylistPath)
            managedPaths.append(GarnetPaths.vulkanDenylistPath)
            managedPaths.append(GarnetPaths.openglDenylistPath)
        }
        managedPaths.append(contentsOf: retiredSystemPaths)
        managedPaths.append(contentsOf: GarnetPaths.legacyRuntimeCleanupPaths)

        // Deduplicate while preserving order
        var seenPaths: Set<String> = []
        managedPaths = managedPaths.filter { seenPaths.insert($0).inserted }

        // Enumerate CrossOver/Wine shared bottle mirrors under /Users/Shared/Garnet/cxroot-*
        let sharedGarnetDir = "/Users/Shared/Garnet"
        let sharedGarnetURL = env.url(forSystemPath: sharedGarnetDir)
        if !isSymlink(url: sharedGarnetURL),
           let sharedNames = try? fm.contentsOfDirectory(atPath: sharedGarnetURL.path) {
            for name in sharedNames.sorted() where name.hasPrefix("cxroot-") {
                let candidate = "\(sharedGarnetDir)/\(name)"
                if isSymlink(url: env.url(forSystemPath: candidate)) {
                    continue
                }
                if seenPaths.insert(candidate).inserted {
                    managedPaths.append(candidate)
                }
            }
        }

        // Enumerate runtime/kill-switch markers under /private/tmp and /private/var/tmp matching garnet-* or rdna4m-*
        for tmpDir in ["/private/tmp", "/private/var/tmp"] {
            let tmpURL = env.url(forSystemPath: tmpDir)
            if let names = try? fm.contentsOfDirectory(atPath: tmpURL.path) {
                for name in names.sorted() where name.hasPrefix("garnet-") {
                    let candidate = "\(tmpDir)/\(name)"
                    let candURL = env.url(forSystemPath: candidate)
                    if let attrs = try? fm.attributesOfItem(atPath: candURL.path),
                       (attrs[.type] as? FileAttributeType) == .typeSymbolicLink {
                        continue
                    }
                    if seenPaths.insert(candidate).inserted {
                        managedPaths.append(candidate)
                    }
                }
            }
        }

        let newDenylistURL = env.url(forSystemPath: DenylistManager.denylistPath)
        let legacyDenylistURL = env.url(forSystemPath: GarnetPaths.legacyDenylistPath)
        let migrateLegacyDenylistBeforeCleanup = !options.removeDenylist
            && !fm.fileExists(atPath: newDenylistURL.path)
            && fm.fileExists(atPath: legacyDenylistURL.path)

        let vaUninstallURL = env.url(forSystemPath: GarnetPaths.vaDriverBundlePath)
        try assertNotSymlink(url: vaUninstallURL)
        let zinkUninstallURL = env.url(forSystemPath: GarnetPaths.zinkGLBundlePath)
        try assertNotSymlink(url: zinkUninstallURL)
        var existingTargets = managedPaths.filter { fm.fileExists(atPath: env.url(forSystemPath: $0).path) }
        var residualPaths: [String] = []
        if options.skipRestrictedBundles,
           let sip = options.sipStatus ?? (isSandbox ? nil : env.readSIPStatus()),
           !sip.filesystemProtectionsDisabled {
            residualPaths = existingTargets.filter { $0.hasPrefix("\(gpuBundlesDir)/") }
            existingTargets.removeAll { residualPaths.contains($0) }
        }
        if existingTargets.contains(GarnetPaths.vaDriverBundlePath) {
            try verifyManagedVADriverIdentity(at: vaUninstallURL)
        }
        if existingTargets.contains(GarnetPaths.zinkGLBundlePath) {
            try verifyManagedZinkGLBundleIdentity(at: zinkUninstallURL)
        }
        let auxRemoved = needsAuxKCMutation && foreignKexts.isEmpty

        if options.dryRun {
            return UninstallPlanResult(
                executed: false,
                dryRun: true,
                removedPaths: existingTargets,
                residualPaths: residualPaths,
                preservedDenylist: !options.removeDenylist,
                preservedForeignAuxKexts: foreignKexts,
                auxKCRemoved: auxRemoved,
                backupDirectory: nil,
                message: (needsAuxKCMutation
                    ? "Dry-run: would remove \(existingTargets.count) path(s), preserve \(foreignKexts.count) foreign AuxKC kext(s); ESP untouched"
                    : "Dry-run: would remove \(existingTargets.count) path(s); AuxKC untouched (no Garnet kexts in AuxKC or /Library/Extensions); ESP untouched")
                    + missingForeignNote
            )
        }

        let symlinkCheckTargets = needsAuxKCMutation ? (existingTargets + [auxKCPath]) : existingTargets
        for abs in symlinkCheckTargets {
            try assertNotSymlink(url: env.url(forSystemPath: abs))
        }
        if migrateLegacyDenylistBeforeCleanup {
            try assertNotSymlink(url: legacyDenylistURL)
            try assertNotSymlink(url: newDenylistURL)
        }

        try checkGPUBundlesSIPWritable(
            env: env,
            targetPaths: existingTargets,
            operation: "uninstall"
        )

        // Build & verify replacement foreign-only AuxKC BEFORE booting out LaunchDaemons or deleting any files.
        let uninstallStageDir = fm.temporaryDirectory.appendingPathComponent("garnet-uninstall-stage-\(UUID().uuidString)")
        var stagedAuxKCURL: URL? = nil
        defer { try? fm.removeItem(at: uninstallStageDir) }
        if needsAuxKCMutation && !foreignKexts.isEmpty {
            try fm.createDirectory(at: uninstallStageDir, withIntermediateDirectories: true)
            let tmpAuxURL = uninstallStageDir.appendingPathComponent("AuxiliaryKernelExtensions.kc")
            var kmArgs = [
                "create", "-n", "aux", "-x", "-z", "--force", "--allow-missing-kdk",
                "-B", env.url(forSystemPath: env.bootKCPath).path,
                "-S", env.url(forSystemPath: env.systemKCPath).path,
                "-A", tmpAuxURL.path
            ]
            for fk in foreignKexts {
                kmArgs.append("-p")
                kmArgs.append(resolveForeignKextURL(fk.bundlePath, env: env).path)
            }
            let kmCreate = env.runner.run("/usr/bin/kmutil", kmArgs)
            if kmCreate.exitCode != 0 {
                throw SystemInstallError.kmutilFailed("kmutil create aux during uninstall failed: \(kmCreate.stderr)")
            }
            let kmVerify = env.runner.run("/usr/bin/kmutil", ["inspect", "-A", tmpAuxURL.path, "--show-prelink-info", "--no-header"])
            if kmVerify.exitCode != 0 {
                throw SystemInstallError.kmutilFailed("kmutil inspect during uninstall failed: \(kmVerify.stderr)")
            }
            let verifiedIDs = Set(try parsePrelinkInfoEntries(from: kmVerify.stdout).map { $0.bundleID })
            for fk in foreignKexts where !verifiedIDs.contains(fk.bundleID) {
                throw SystemInstallError.kmutilFailed("Uninstall AuxKC rebuild dropped foreign kext \(fk.bundleID)")
            }
            stagedAuxKCURL = tmpAuxURL
        }

        let backupsRoot = env.url(forSystemPath: GarnetPaths.backupsDir)
        let timestamp = ISO8601DateFormatter().string(from: Date()).replacingOccurrences(of: ":", with: "")
        let backupDir = backupsRoot.appendingPathComponent("uninstall-\(timestamp)-\(UUID().uuidString.prefix(6))")
        try fm.createDirectory(at: backupDir, withIntermediateDirectories: true)

        var journal: [(target: URL, backup: URL?)] = []
        var journaledPaths: Set<String> = []
        var backupIndex = 0
        var bootedOutDaemonPlists: [String] = []

        func recordAndBackup(target: URL) throws {
            let key = target.standardizedFileURL.path
            guard journaledPaths.insert(key).inserted else { return }
            try assertNotSymlink(url: target)
            if fm.fileExists(atPath: target.path) {
                let bak = backupDir.appendingPathComponent("item-\(backupIndex)-\(target.lastPathComponent)")
                backupIndex += 1
                try fm.copyItem(at: target, to: bak)
                journal.append((target, bak))
            } else {
                journal.append((target, nil))
            }
        }

        func rollback() -> [String] {
            let failures = journal.reversed().compactMap {
                restoreJournaledItem(target: $0.target, backup: $0.backup, isSandbox: isSandbox, env: env)
            }
            if !isSandbox {
                for plistPath in bootedOutDaemonPlists {
                    if fm.fileExists(atPath: env.url(forSystemPath: plistPath).path) {
                        _ = env.runner.run("/bin/launchctl", ["bootstrap", "system", plistPath])
                    }
                }
            }
            if backupIndex == 0 && failures.isEmpty {
                try? fm.removeItem(at: backupDir)
            }
            return failures
        }

        do {
            if !isSandbox {
                for lbl in bootoutLabelsForUninstall(skipRecoveryDaemonBootout: options.skipRecoveryDaemonBootout) {
                    let wasLoaded = env.runner.run("/bin/launchctl", ["print", "system/\(lbl)"]).exitCode == 0
                    let plistPath = "\(launchDaemonsDir)/\(lbl).plist"
                    if wasLoaded && fm.fileExists(atPath: env.url(forSystemPath: plistPath).path) {
                        bootedOutDaemonPlists.append(plistPath)
                    }
                    _ = env.runner.run("/bin/launchctl", ["bootout", "system/\(lbl)"])
                }
                if let guiUID = activeConsoleUIDForUninstall(env: env) {
                    _ = env.runner.run("/bin/launchctl", ["bootout", "gui/\(guiUID)/\(GarnetPaths.cacheJanitorAgentLabel)"])
                }
            }

            // Preserve unmigrated v0.1.0 denylist before deleting legacy RDNA4/native directory
            if migrateLegacyDenylistBeforeCleanup {
                try recordAndBackup(target: newDenylistURL)
                try fm.createDirectory(at: newDenylistURL.deletingLastPathComponent(), withIntermediateDirectories: true)
                try fm.copyItem(at: legacyDenylistURL, to: newDenylistURL)
                try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: newDenylistURL.path)
            }

            for abs in existingTargets {
                let u = env.url(forSystemPath: abs)
                if fm.fileExists(atPath: u.path) {
                    try recordAndBackup(target: u)
                    try fm.removeItem(at: u)
                }
            }
            removeLegacyTranslateSockets(env: env)
            let variantsDir = env.url(forSystemPath: "\(nativeSupportDir)/variants")
            if fm.fileExists(atPath: variantsDir.path) {
                try? fm.removeItem(at: variantsDir)
            }

            if needsAuxKCMutation {
                let auxURL = env.url(forSystemPath: auxKCPath)
                if foreignKexts.isEmpty {
                    if fm.fileExists(atPath: auxURL.path) {
                        try recordAndBackup(target: auxURL)
                        try fm.removeItem(at: auxURL)
                    }
                } else if let tmpAuxURL = stagedAuxKCURL {
                    try recordAndBackup(target: auxURL)
                    try replaceItem(from: tmpAuxURL, to: auxURL)
                    try? fm.setAttributes([.posixPermissions: 0o600], ofItemAtPath: auxURL.path)
                    if !isSandbox && env.effectiveUID == 0 {
                        _ = env.runner.run("/usr/sbin/chown", ["root:wheel", auxURL.path])
                    }
                }
            }
        } catch {
            throw errorAfterRollback(error, failures: rollback(), backupDir: backupDir)
        }

        let clearedIconCaches = clearIconCachesBestEffort(env: env)
        let clearedNVRAMKeys = clearBootWatchdogAndRecoveryNVRAMBestEffort(env: env)
        let vulkanCleanupActions = VulkanRoutingManager.performUninstallCleanup(env: env, dryRun: false)
        let openglCleanupActions = OpenGLRoutingManager.performUninstallCleanup(env: env, dryRun: false)
        removeUserCacheJanitorLaunchAgents(env: env)
        for dirAbs in [
            GarnetPaths.vulkanImplicitLayerDir, GarnetPaths.vulkanICDDir, GarnetPaths.vulkanLibDir,
            GarnetPaths.vulkanRootDir
        ] {
            // rmdir(2) refuses a directory that still holds something.
            _ = rmdir(env.url(forSystemPath: dirAbs).path)
        }
        pruneOldBackups(in: backupsRoot, prefix: "uninstall-")
        let cacheNote = clearedIconCaches.isEmpty ? "" : "; cleared \(clearedIconCaches.count) macOS icon cache path(s)"
        let nvramNote = clearedNVRAMKeys.isEmpty ? "" : "; cleared \(clearedNVRAMKeys.count) Garnet NVRAM watchdog/recovery key(s)"
        let steamSkipped = vulkanCleanupActions.contains(VulkanRoutingManager.steamCleanupSkippedAction)
        let vkCleaned = vulkanCleanupActions.count - (steamSkipped ? 1 : 0)
        let vkNote = vkCleaned == 0 ? "" : "; cleaned \(vkCleaned) Vulkan routing action(s)"
        let glNote = openglCleanupActions.isEmpty ? "" : "; cleaned \(openglCleanupActions.count) OpenGL 4.6 action(s)"

        return UninstallPlanResult(
            executed: true,
            dryRun: false,
            removedPaths: existingTargets,
            residualPaths: residualPaths,
            preservedDenylist: !options.removeDenylist,
            preservedForeignAuxKexts: foreignKexts,
            auxKCRemoved: auxRemoved,
            backupDirectory: backupDir.path,
            message: "Uninstalled Garnet system-disk components (\(foreignKexts.count) foreign AuxKC kext(s) preserved)\(cacheNote)\(nvramNote)\(vkNote)\(glNote); reboot required. Remember to disable GarnetPCIBarCompat.kext / garnet* boot-args in OpenCore if reverting completely."
                + (residualPaths.isEmpty ? "" : " SIP-protected paths were NOT removed: \(residualPaths.joined(separator: ", ")). Remove them with Filesystem Protections off (csr-active-config 0x0002) or from macOS Recovery.")
                + (steamSkipped ? " Steam was running, so its games still have Garnet launch options that point to files that are now gone. Quit Steam and run the uninstall again, or clear Launch Options in each game's properties." : "")
                + missingForeignNote
        )
    }

    public static func rebuildAuxKC(options: RebuildAuxOptions = RebuildAuxOptions(), env: HostEnvironment) throws -> RebuildAuxResult {
        let isSandbox = env.sysRoot.path != "/"
        let fm = FileManager.default
        var diagnostics: [String] = []

        // 1. Verify SIP policy allows AuxKC rebuild (bits 0x003; SSV 0x0800 not required).
        let sip = env.readSIPStatus()
        guard sip.readyForAuxKC else {
            throw SystemInstallError.preflightFailed(
                "SIP blocks AuxKC rebuild (\(sip.detail)). Set OpenCore csr-active-config = <03000000> (0x0003) and reboot."
            )
        }
        diagnostics.append("SIP verified for AuxKC rebuild (\(sip.csrActiveConfigHex ?? "custom"))")

        if !options.dryRun {
            if !isSandbox && env.effectiveUID != 0 {
                throw SystemInstallError.permissionDenied("Real system disk AuxKC rebuild requires root privileges (use Garnet.app elevation or sudo garnetctl rebuild-aux)")
            }
            if isSandbox && env.effectiveUID != 0 && !options.allowNonRootSandbox {
                throw SystemInstallError.permissionDenied("Sandbox AuxKC rebuild requires allowNonRootSandbox=true when non-root")
            }
        }

        // 2. Reject symlinks and verify installed Garnet.kext, GarnetHDAU.kext & GarnetAccel.kext identity + ownership.
        let extDirURL = env.url(forSystemPath: extensionsDir)
        let kcDirURL = env.url(forSystemPath: "/Library/KernelCollections")
        let auxURL = env.url(forSystemPath: auxKCPath)
        let garnetURL = env.url(forSystemPath: "\(extensionsDir)/Garnet.kext")
        let hdauURL = env.url(forSystemPath: "\(extensionsDir)/GarnetHDAU.kext")
        let accelURL = env.url(forSystemPath: "\(extensionsDir)/GarnetAccel.kext")

        for u in [extDirURL, kcDirURL, auxURL, garnetURL, hdauURL, accelURL, env.url(forSystemPath: GarnetPaths.backupsDir)] {
            try assertNotSymlink(url: u)
        }

        func verifyInstalledKext(_ kextURL: URL, expectedBundleID: String) throws {
            var st = stat()
            guard lstat(kextURL.path, &st) == 0 else {
                throw SystemInstallError.preflightFailed("Missing installed kext: \(kextURL.path)")
            }
            if (st.st_mode & S_IFMT) == S_IFLNK {
                throw SystemInstallError.symlinkRefused(kextURL.path)
            }
            guard (st.st_mode & S_IFMT) == S_IFDIR else {
                throw SystemInstallError.preflightFailed("Expected regular kext bundle directory at \(kextURL.path)")
            }
            if !isSandbox && st.st_uid != 0 {
                throw SystemInstallError.preflightFailed("Refusing non-root-owned kext at \(kextURL.path) (uid=\(st.st_uid))")
            }
            let plistURL = kextURL.appendingPathComponent("Contents/Info.plist")
            try assertNotSymlink(url: plistURL)
            guard let data = try? Data(contentsOf: plistURL),
                  let dict = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any],
                  let bid = dict["CFBundleIdentifier"] as? String,
                  bid == expectedBundleID else {
                throw SystemInstallError.preflightFailed(
                    "Installed kext at \(kextURL.path) failed CFBundleIdentifier check (expected \(expectedBundleID))"
                )
            }
        }

        try verifyInstalledKext(garnetURL, expectedBundleID: garnetBundleID)
        try verifyInstalledKext(hdauURL, expectedBundleID: hdauBundleID)
        try verifyInstalledKext(accelURL, expectedBundleID: accelBundleID)
        diagnostics.append("Verified installed Garnet.kext (\(garnetBundleID)), GarnetHDAU.kext (\(hdauBundleID)), and GarnetAccel.kext (\(accelBundleID))")

        // 3. Fail-closed host KernelCollection layout verification against installed layout-fingerprint.json.
        let fpURL = env.url(forSystemPath: "\(nativeSupportDir)/layout-fingerprint.json")
        try assertNotSymlink(url: fpURL)
        guard fm.fileExists(atPath: fpURL.path) else {
            throw SystemInstallError.preflightFailed(
                "Missing installed layout fingerprint at \(fpURL.path); reinstall Garnet to restore layout metadata before rebuilding AuxKC."
            )
        }
        let layoutRes: LayoutMatchResult
        do {
            layoutRes = try MachOKCVerifier.verifyInstalledLayout(
                fingerprintURL: fpURL,
                bootKCPath: env.url(forSystemPath: env.bootKCPath).path,
                systemKCPath: env.url(forSystemPath: env.systemKCPath).path
            )
        } catch {
            throw SystemInstallError.preflightFailed("Host KernelCollection layout verification failed: \(error)")
        }
        guard layoutRes.matched else {
            throw SystemInstallError.preflightFailed(
                "Installed GarnetAccel layout (\(layoutRes.matchedShortId ?? "unknown")) is incompatible with the current host KernelCollection: \(layoutRes.summary). Install an updated Garnet release before rebuilding AuxKC."
            )
        }
        diagnostics.append(layoutRes.summary)

        // 4. Preserve all existing third-party AuxKC extensions (and never touch userspace bundles or ESP).
        let foreignKexts = try inspectAuxKCForeignKexts(env: env, allowUnreadableInDryRun: options.dryRun)
        diagnostics.append("Preserving \(foreignKexts.count) third-party AuxKC extension(s); userspace bundles and ESP untouched")

        if options.dryRun {
            return RebuildAuxResult(
                executed: false,
                dryRun: true,
                verifiedLayoutId: layoutRes.matchedLayoutId,
                verifiedShortId: layoutRes.matchedShortId,
                preservedForeignAuxKexts: foreignKexts,
                backupDirectory: nil,
                auxKCPath: auxKCPath,
                diagnostics: diagnostics,
                message: "Dry-run passed: installed kexts and layout \(layoutRes.matchedShortId ?? "?") match host KC; would rebuild \(auxKCPath) preserving \(foreignKexts.count) foreign kext(s) (ESP & userspace untouched)."
            )
        }

        // 5. Build & verify AuxKC in stageDir FIRST so failed kmutil never touches existing AuxKC;
        //    then back up and atomically swap into place with non-destructive rollback on commit error.
        let stageDir = fm.temporaryDirectory.appendingPathComponent("garnet-rebuild-aux-\(UUID().uuidString)")
        try fm.createDirectory(at: stageDir, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: stageDir) }

        let tmpAuxURL = stageDir.appendingPathComponent("AuxiliaryKernelExtensions.kc")
        var kmArgs = [
            "create", "-n", "aux", "-x", "-z", "--force", "--allow-missing-kdk",
            "-B", env.url(forSystemPath: env.bootKCPath).path,
            "-S", env.url(forSystemPath: env.systemKCPath).path,
            "-A", tmpAuxURL.path
        ]
        for fk in foreignKexts {
            kmArgs.append("-p")
            kmArgs.append(resolveForeignKextURL(fk.bundlePath, env: env).path)
        }
        kmArgs.append("-p")
        kmArgs.append(garnetURL.path)
        kmArgs.append("-p")
        kmArgs.append(hdauURL.path)
        kmArgs.append("-p")
        kmArgs.append(accelURL.path)

        let kmCreate = env.runner.run("/usr/bin/kmutil", kmArgs)
        if kmCreate.exitCode != 0 {
            throw SystemInstallError.kmutilFailed("kmutil create aux failed (\(kmCreate.exitCode)): \(kmCreate.stderr)")
        }

        let kmVerify = env.runner.run("/usr/bin/kmutil", ["inspect", "-A", tmpAuxURL.path, "--show-prelink-info", "--no-header"])
        if kmVerify.exitCode != 0 {
            throw SystemInstallError.kmutilFailed("kmutil verify rebuilt AuxKC failed: \(kmVerify.stderr)")
        }
        let verifiedEntries = try parsePrelinkInfoEntries(from: kmVerify.stdout)
        let verifiedIDs = Set(verifiedEntries.map { $0.bundleID })
        guard verifiedIDs.contains(garnetBundleID),
              verifiedIDs.contains(hdauBundleID),
              verifiedIDs.contains(accelBundleID) else {
            throw SystemInstallError.kmutilFailed("Rebuilt AuxKC missing \(garnetBundleID), \(hdauBundleID), or \(accelBundleID)")
        }
        for fk in foreignKexts where !verifiedIDs.contains(fk.bundleID) {
            throw SystemInstallError.kmutilFailed("Rebuilt AuxKC dropped foreign kext \(fk.bundleID)")
        }

        let backupsRoot = env.url(forSystemPath: GarnetPaths.backupsDir)
        let timestamp = ISO8601DateFormatter().string(from: Date()).replacingOccurrences(of: ":", with: "")
        let backupDir = backupsRoot.appendingPathComponent("rebuild-aux-\(timestamp)-\(UUID().uuidString.prefix(6))")
        try fm.createDirectory(at: backupDir, withIntermediateDirectories: true)

        let hadExistingAux = fm.fileExists(atPath: auxURL.path)
        let auxBackupURL = backupDir.appendingPathComponent("AuxiliaryKernelExtensions.kc")
        if hadExistingAux {
            try fm.copyItem(at: auxURL, to: auxBackupURL)
            diagnostics.append("Backed up existing AuxKC to \(auxBackupURL.path)")
        }

        var mutatedAuxKC = false
        do {
            try fm.createDirectory(at: kcDirURL, withIntermediateDirectories: true)
            mutatedAuxKC = true
            try replaceItem(from: tmpAuxURL, to: auxURL)
            try? fm.setAttributes([.posixPermissions: 0o600], ofItemAtPath: auxURL.path)
            if !isSandbox && env.effectiveUID == 0 {
                _ = env.runner.run("/usr/sbin/chown", ["root:wheel", auxURL.path])
            }
            diagnostics.append("Atomically installed verified AuxKC at \(auxKCPath)")
        } catch {
            let failure = !mutatedAuxKC ? nil : restoreJournaledItem(
                target: auxURL, backup: hadExistingAux ? auxBackupURL : nil, isSandbox: isSandbox, env: env)
            throw errorAfterRollback(error, failures: [failure].compactMap { $0 }, backupDir: backupDir)
        }

        var watchdogRebuildNote = ""
        if DiagnosticsManager.clearUnprovenWatchdogStrikeFile(env: env) {
            diagnostics.append("Cleared the on-disk boot watchdog strike count")
        }
        if !isSandbox {
            let wdKey = DiagnosticsManager.bootWatchdogNVRAMKey
            let wdRead = env.runner.run("/usr/sbin/nvram", [wdKey])
            let wdVal = (wdRead.exitCode == 0) ? DiagnosticsManager.nvramValue(from: wdRead.stdout, key: wdKey) : nil
            let wdCount = BootWatchdogStatus.parseFailCount(wdVal)
            if wdCount >= 2 {
                let rearm = armPostInstallBootWatchdog(env: env)
                if rearm.armed {
                    diagnostics.append("Reset parked boot watchdog in NVRAM (GarnetBootWatchdog=\(wdCount) -> 1)")
                    watchdogRebuildNote = "; reset parked boot watchdog (GarnetBootWatchdog=1)"
                } else {
                    let warn = rearm.warning ?? "boot watchdog remains parked (GarnetBootWatchdog=\(wdCount)); run sudo garnetctl watchdog reset before rebooting"
                    diagnostics.append("WARNING: \(warn)")
                    watchdogRebuildNote = "; WARNING: \(warn)"
                }
            }
        }

        pruneOldBackups(in: backupsRoot, prefix: "rebuild-aux-")
        return RebuildAuxResult(
            executed: true,
            dryRun: false,
            verifiedLayoutId: layoutRes.matchedLayoutId,
            verifiedShortId: layoutRes.matchedShortId,
            preservedForeignAuxKexts: foreignKexts,
            backupDirectory: backupDir.path,
            auxKCPath: auxKCPath,
            diagnostics: diagnostics,
            message: "Rebuilt \(auxKCPath) (layout \(layoutRes.matchedShortId ?? "?"), \(foreignKexts.count) foreign AuxKC kext(s) preserved; userspace bundles and ESP untouched)\(watchdogRebuildNote). Reboot required to activate."
        )
    }

    public static func exportPCIBarCompat(fromPayload payloadURL: URL, toDestination destDir: URL) throws -> URL {
        // destDir is usually EFI/OC/Kexts or EFI/OC/Tools.
        try OpenCoreValidator.rejectIfVaulted(ocDir: destDir.deletingLastPathComponent())
        try OpenCoreValidator.rejectIfVaulted(ocDir: destDir)
        let src = payloadURL.appendingPathComponent("optional/GarnetPCIBarCompat.kext")
        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: src.path, isDirectory: &isDir), isDir.boolValue else {
            throw SystemInstallError.payloadInvalid("optional/GarnetPCIBarCompat.kext missing in payload")
        }
        try FileManager.default.createDirectory(at: destDir, withIntermediateDirectories: true)
        let dst = destDir.appendingPathComponent("GarnetPCIBarCompat.kext")
        try replaceItem(from: src, to: dst)
        return dst
    }

    public static func exportRecoverEFI(
        fromPayload payloadURL: URL,
        toDestination destDir: URL,
        expectedRootAnchor: GarnetPinnedRootAnchor? = GarnetBuildTrustAnchor.pinnedRoot,
        allowUntrustedPayload: Bool = false,
        recoverEFISignerVerifier: ((URL, URL, GarnetPinnedRootAnchor) throws -> Void)? = nil
    ) throws -> URL {
        // destDir is usually EFI/OC/Kexts or EFI/OC/Tools.
        try OpenCoreValidator.rejectIfVaulted(ocDir: destDir.deletingLastPathComponent())
        try OpenCoreValidator.rejectIfVaulted(ocDir: destDir)
        let src = payloadURL.appendingPathComponent("optional/GarnetRecover.efi")
        try assertNotSymlink(url: src)
        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: src.path, isDirectory: &isDir), !isDir.boolValue else {
            throw SystemInstallError.payloadInvalid("optional/GarnetRecover.efi missing in payload")
        }
        do {
            try PayloadVerifier.verifyPE32PlusEFI(at: src)
            if let anchor = allowUntrustedPayload ? nil : expectedRootAnchor {
                try PayloadVerifier.verifySHA256Entry(
                    relativePath: "optional/GarnetRecover.efi",
                    in: payloadURL
                )
                let sigURL = payloadURL.appendingPathComponent(PayloadVerifier.recoverEFISignatureRelPath)
                try PayloadVerifier.verifyRecoverEFISignature(
                    at: src,
                    signatureURL: sigURL,
                    expectedRootAnchor: anchor,
                    detachedSignerVerifier: recoverEFISignerVerifier
                )
            } else if FileManager.default.fileExists(atPath: payloadURL.appendingPathComponent("SHA256SUMS").path) {
                try PayloadVerifier.verifySHA256Entry(
                    relativePath: "optional/GarnetRecover.efi",
                    in: payloadURL
                )
            }
        } catch {
            throw SystemInstallError.payloadInvalid("\(error)")
        }
        try FileManager.default.createDirectory(at: destDir, withIntermediateDirectories: true)
        let dst = destDir.appendingPathComponent("GarnetRecover.efi")
        try replaceItem(from: src, to: dst)
        return dst
    }

    public static func exportAnchorInjector(
        fromPayload payloadURL: URL,
        toDestination destDir: URL,
        expectedRootAnchor: GarnetPinnedRootAnchor? = GarnetBuildTrustAnchor.pinnedRoot,
        allowUntrustedPayload: Bool = false
    ) throws -> URL {
        // destDir is usually EFI/OC/Kexts or EFI/OC/Tools.
        try OpenCoreValidator.rejectIfVaulted(ocDir: destDir.deletingLastPathComponent())
        try OpenCoreValidator.rejectIfVaulted(ocDir: destDir)
        let src = payloadURL.appendingPathComponent("optional/GarnetAnchorInjector.kext")
        try assertNotSymlink(url: src)
        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: src.path, isDirectory: &isDir), isDir.boolValue else {
            throw SystemInstallError.payloadInvalid("optional/GarnetAnchorInjector.kext missing in payload (build with GARNET_SIGN_CA_DIR)")
        }
        if let anchor = allowUntrustedPayload ? nil : expectedRootAnchor {
            do {
                try PayloadVerifier.verifyAnchorInjectorPlist(
                    at: src.appendingPathComponent("Contents/Info.plist"),
                    expectedAnchorID: anchor.anchorID,
                    expectedSKIDHex: anchor.rootSKIDHex,
                    expectedRootAnchor: anchor
                )
            } catch {
                throw SystemInstallError.payloadInvalid("\(error)")
            }
        }
        try FileManager.default.createDirectory(at: destDir, withIntermediateDirectories: true)
        let dst = destDir.appendingPathComponent("GarnetAnchorInjector.kext")
        try replaceItem(from: src, to: dst)
        return dst
    }

    public static func exportAMFIAnchor(
        fromPayload payloadURL: URL,
        toDestination destDir: URL,
        runner: CommandRunning = ProcessCommandRunner(),
        expectedRootAnchor: GarnetPinnedRootAnchor? = GarnetBuildTrustAnchor.pinnedRoot,
        allowUntrustedPayload: Bool = false,
        signerChainVerifier: ((URL, GarnetPinnedRootAnchor) throws -> Void)? = nil
    ) throws -> URL? {
        // destDir is usually EFI/OC/Kexts or EFI/OC/Tools.
        try OpenCoreValidator.rejectIfVaulted(ocDir: destDir.deletingLastPathComponent())
        try OpenCoreValidator.rejectIfVaulted(ocDir: destDir)
        let src = payloadURL.appendingPathComponent("optional/AMFIAnchor.kext")
        try assertNotSymlink(url: src)
        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: src.path, isDirectory: &isDir), isDir.boolValue else {
            return nil
        }
        do {
            try PayloadVerifier.verifyAMFIAnchorBundle(at: src)
            if let anchor = allowUntrustedPayload ? nil : expectedRootAnchor {
                try PayloadVerifier.verifySHA256Entry(
                    relativePath: "optional/AMFIAnchor.kext/Contents/Info.plist",
                    in: payloadURL
                )
                try PayloadVerifier.verifySHA256Entry(
                    relativePath: "optional/AMFIAnchor.kext/Contents/MacOS/AMFIAnchor",
                    in: payloadURL
                )
                try PayloadVerifier.verifySignedBundle(
                    at: src,
                    runner: runner,
                    expectedRootAnchor: anchor,
                    signerChainVerifier: signerChainVerifier
                )
            } else if FileManager.default.fileExists(atPath: payloadURL.appendingPathComponent("SHA256SUMS").path) {
                try PayloadVerifier.verifySHA256Entry(
                    relativePath: "optional/AMFIAnchor.kext/Contents/Info.plist",
                    in: payloadURL
                )
                try PayloadVerifier.verifySHA256Entry(
                    relativePath: "optional/AMFIAnchor.kext/Contents/MacOS/AMFIAnchor",
                    in: payloadURL
                )
            }
        } catch {
            throw SystemInstallError.payloadInvalid("\(error)")
        }
        try FileManager.default.createDirectory(at: destDir, withIntermediateDirectories: true)
        let dst = destDir.appendingPathComponent("AMFIAnchor.kext")
        try replaceItem(from: src, to: dst)
        return dst
    }

    /// Arm the one-shot post-install boot watchdog (GarnetBootWatchdog=1) so the first boot
    /// after install/upgrade increments 1 -> 2 ("armed"), hard power-cycle auto-parks the next boot,
    /// an unhealthy desktop triggers a one-shot recovery reboot, and the first healthy desktop clears
    /// NVRAM back to zero-wear standby (0). Verifies readback so a failed overwrite of a parked
    /// watchdog (>= 2) surfaces an explicit recovery action instead of failing silently.
    public static func armPostInstallBootWatchdog(env: HostEnvironment) -> (armed: Bool, warning: String?) {
        if env.sysRoot.path != "/" {
            return (false, "skipped one-shot boot watchdog NVRAM arming on test sysroot (\(env.sysRoot.path))")
        }
        let key = DiagnosticsManager.bootWatchdogNVRAMKey
        let beforeRes = env.runner.run("/usr/sbin/nvram", [key])
        let beforeVal = (beforeRes.exitCode == 0) ? DiagnosticsManager.nvramValue(from: beforeRes.stdout, key: key) : nil
        let beforeCount = BootWatchdogStatus.parseFailCount(beforeVal)

        let arg = "\(key)=1"
        let res = env.runner.run("/usr/sbin/nvram", [arg])
        let afterRes = env.runner.run("/usr/sbin/nvram", [key])
        let afterVal = (afterRes.exitCode == 0) ? DiagnosticsManager.nvramValue(from: afterRes.stdout, key: key) : nil
        let afterCount = BootWatchdogStatus.parseFailCount(afterVal)

        if res.exitCode == 0 && afterCount == 1 {
            return (true, nil)
        }

        let reason: String
        if res.exitCode != 0 {
            let detail = res.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
            reason = detail.isEmpty ? "nvram exited \(res.exitCode)" : detail
        } else {
            reason = "readback returned \(afterVal ?? "<empty>") instead of 1"
        }

        if afterCount >= 2 || beforeCount >= 2 {
            let parkedCount = afterCount >= 2 ? afterCount : beforeCount
            return (
                false,
                "ACTION REQUIRED: boot watchdog is still PARKED in NVRAM (GarnetBootWatchdog=\(parkedCount)) because arming \(arg) failed (\(reason)). Run sudo garnetctl watchdog reset (or click Reset Watchdog & Re-enable in Garnet.app) before rebooting or Garnet will stay paused."
            )
        }
        return (false, "could not write \(arg) (\(reason))")
    }

    /// Best-effort deletion of GarnetBootWatchdog and recovery NVRAM keys after live-root uninstall
    /// commit (matching recover-uninstall.sh). Never touches host NVRAM on test sysroots.
    @discardableResult
    public static func clearBootWatchdogAndRecoveryNVRAMBestEffort(env: HostEnvironment) -> [String] {
        guard env.sysRoot.path == "/" else { return [] }
        _ = GarnetControlXPCClient.unregisterHelperIfPresent()
        let keys = [
            DiagnosticsManager.bootWatchdogNVRAMKey,
            DiagnosticsManager.recoverActionNVRAMKey,
            DiagnosticsManager.recoverEspStatusNVRAMKey,
            DowngradeAndUpgradeBridge.odRollbackNVRAMKey
        ]
        var cleared: [String] = []
        for key in keys {
            let res = env.runner.run("/usr/sbin/nvram", ["-d", key])
            if res.exitCode == 0 {
                cleared.append(key)
            }
        }
        _ = DiagnosticsManager.clearUnprovenWatchdogStrikeFile(env: env)
        return cleared
    }

    public struct ShaderPrewarmResult: Codable, Equatable {
        public let status: String
        public let cacheDir: String
        public let detail: String
        public let exitCode: Int32

        public var installSummarySuffix: String {
            switch status {
            case "ok", "partial":
                return "; precompiled local shader cache (\(cacheDir))"
            case "skipped":
                return "; skipped shader precompilation (\(detail))"
            case "deferred", "unavailable":
                return "; shader precompilation deferred (\(detail))"
            default:
                return "; shader precompilation warning (\(detail))"
            }
        }
    }

    /// Best-effort local shader precompilation into the read-only system GRBA v4
    /// prewarm cache directory. Respects GARNET_SKIP_SHADER_PREWARM=1 and cleanly
    /// defers without failing installation if the new GPU driver is not active yet.
    public static func runShaderPrewarmBestEffort(
        env: HostEnvironment,
        cacheDir: String? = nil,
        maxSeconds: Int? = nil,
        maxMemoryMB: Int? = nil,
        category: String? = nil,
        dryRun: Bool = false
    ) -> ShaderPrewarmResult {
        let procEnv = ProcessInfo.processInfo.environment
        let targetDir = (cacheDir?.isEmpty == false ? cacheDir! : nil)
            ?? (procEnv["GARNET_PSO_PREWARM_DIR"]?.isEmpty == false ? procEnv["GARNET_PSO_PREWARM_DIR"]! : nil)
            ?? env.url(forSystemPath: GarnetPaths.psoPrewarmCacheDir).path

        if procEnv["GARNET_SKIP_SHADER_PREWARM"] == "1" {
            return ShaderPrewarmResult(
                status: "skipped",
                cacheDir: targetDir,
                detail: "GARNET_SKIP_SHADER_PREWARM=1",
                exitCode: 0
            )
        }

        let explicitBin = procEnv["GARNET_SHADER_PREWARM_BIN"]
        let isSandbox = env.sysRoot.path != "/"
        if isSandbox && (explicitBin == nil || explicitBin!.isEmpty) && !dryRun {
            return ShaderPrewarmResult(
                status: "skipped",
                cacheDir: targetDir,
                detail: "sandbox sysroot without GARNET_SHADER_PREWARM_BIN",
                exitCode: 0
            )
        }

        let fm = FileManager.default
        let binPath = (explicitBin?.isEmpty == false ? explicitBin! : nil)
            ?? env.url(forSystemPath: GarnetPaths.shaderPrewarmBinPath).path
        guard fm.isExecutableFile(atPath: binPath) else {
            return ShaderPrewarmResult(
                status: "deferred",
                cacheDir: targetDir,
                detail: "garnet-shader-prewarm not installed yet; run garnetctl prewarm-shaders after reboot",
                exitCode: 0
            )
        }

        if !dryRun {
            try? fm.createDirectory(atPath: targetDir, withIntermediateDirectories: true)
        }

        var args = ["--cache-dir", targetDir]
        if let maxSeconds { args += ["--max-seconds", String(maxSeconds)] }
        if let maxMemoryMB { args += ["--max-memory-mb", String(maxMemoryMB)] }
        if let category, !category.isEmpty { args += ["--category", category] }
        if dryRun { args.append("--dry-run") }

        let timeoutSec = TimeInterval((maxSeconds ?? 120) + 30)
        let res = env.runner.run(binPath, args, timeoutSeconds: timeoutSec)
        let out = res.stdout.trimmingCharacters(in: .whitespacesAndNewlines)
        let err = res.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
        if res.timedOut {
            return ShaderPrewarmResult(
                status: "timed-out",
                cacheDir: targetDir,
                detail: "garnet-shader-prewarm timed out after \(Int(timeoutSec))s",
                exitCode: res.exitCode
            )
        }
        if res.exitCode == 0 {
            let status: String
            if out.contains("status=deferred") {
                status = "deferred"
            } else if out.contains("status=skipped") {
                status = "skipped"
            } else if out.contains("status=partial") {
                status = "partial"
            } else if out.contains("status=dry-run") {
                status = "dry-run"
            } else {
                status = "ok"
            }
            return ShaderPrewarmResult(
                status: status,
                cacheDir: targetDir,
                detail: out.isEmpty ? "completed" : out,
                exitCode: 0
            )
        }
        return ShaderPrewarmResult(
            status: "failed",
            cacheDir: targetDir,
            detail: err.isEmpty ? (out.isEmpty ? "exit \(res.exitCode)" : out) : err,
            exitCode: res.exitCode
        )
    }

    /// Best-effort deletion of macOS icon bitmap caches so iconservicesagent and Dock regenerate
    /// fresh icons after rebooting into a new (or removed) GarnetMetal stack. Never kills running
    /// daemons, never follows symlinks, and ignores missing/EPERM paths so install/uninstall cannot fail.
    @discardableResult
    public static func clearIconCachesBestEffort(env: HostEnvironment) -> [String] {
        let fm = FileManager.default
        var cleared: [String] = []

        func isRegularOrDir(_ url: URL) -> Bool {
            var st = stat()
            guard lstat(url.path, &st) == 0 else { return false }
            let kind = st.st_mode & S_IFMT
            return kind == S_IFREG || kind == S_IFDIR
        }

        func isRealDir(_ url: URL) -> Bool {
            var st = stat()
            return lstat(url.path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR
        }

        let sysStore = env.url(forSystemPath: GarnetPaths.systemIconCacheStorePath)
        if isRegularOrDir(sysStore) {
            do {
                try fm.removeItem(at: sysStore)
                cleared.append(GarnetPaths.systemIconCacheStorePath)
            } catch {}
        }

        let varFoldersURL = env.url(forSystemPath: GarnetPaths.varFoldersDir)
        if isRealDir(varFoldersURL),
           let buckets = try? fm.contentsOfDirectory(atPath: varFoldersURL.path) {
            for bucket in buckets.sorted() {
                let bucketURL = varFoldersURL.appendingPathComponent(bucket)
                guard isRealDir(bucketURL),
                      let users = try? fm.contentsOfDirectory(atPath: bucketURL.path) else {
                    continue
                }
                for userHash in users.sorted() {
                    let cDirURL = bucketURL.appendingPathComponent(userHash).appendingPathComponent("C")
                    guard isRealDir(cDirURL) else { continue }
                    for targetName in ["com.apple.iconservices", "com.apple.dock.iconcache"] {
                        let targetURL = cDirURL.appendingPathComponent(targetName)
                        guard isRegularOrDir(targetURL) else { continue }
                        do {
                            try fm.removeItem(at: targetURL)
                            cleared.append("\(GarnetPaths.varFoldersDir)/\(bucket)/\(userHash)/C/\(targetName)")
                        } catch {}
                    }
                }
            }
        }
        return cleared
    }

    private static func resolveForeignKextURL(_ bundlePath: String, env: HostEnvironment) -> URL {
        if env.sysRoot.path != "/" {
            let prefix = env.sysRoot.path.hasSuffix("/") ? env.sysRoot.path : env.sysRoot.path + "/"
            if bundlePath.hasPrefix(prefix) {
                return URL(fileURLWithPath: bundlePath)
            }
        }
        return env.url(forSystemPath: bundlePath)
    }

    private static func verifyManagedVADriverIdentity(at bundleURL: URL) throws {
        let plistURL = bundleURL.appendingPathComponent("Contents/Info.plist")
        try assertNotSymlink(url: bundleURL.appendingPathComponent("Contents"))
        try assertNotSymlink(url: plistURL)
        guard let data = try? Data(contentsOf: plistURL),
              let dict = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any],
              (dict["CFBundleIdentifier"] as? String) == GarnetPaths.vaDriverBundleID,
              (dict["CFBundleExecutable"] as? String) == GarnetPaths.vaDriverExecutableName else {
            throw SystemInstallError.preflightFailed(
                "Refusing unmanaged bundle at \(bundleURL.path) (expected \(GarnetPaths.vaDriverBundleID))"
            )
        }
    }

    private static func verifyManagedZinkGLBundleIdentity(at bundleURL: URL) throws {
        let contentsURL = bundleURL.appendingPathComponent("Contents")
        let plistURL = bundleURL.appendingPathComponent("Contents/Info.plist")
        let execURL = bundleURL.appendingPathComponent("Contents/MacOS/\(GarnetPaths.zinkGLExecutableName)")
        try assertNotSymlink(url: bundleURL)
        try assertNotSymlink(url: contentsURL)
        try assertNotSymlink(url: plistURL)
        try assertNotSymlink(url: execURL)
        var execSt = stat()
        guard lstat(execURL.path, &execSt) == 0, (execSt.st_mode & S_IFMT) == S_IFREG,
              let data = try? Data(contentsOf: plistURL),
              let dict = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any],
              (dict["CFBundleIdentifier"] as? String) == GarnetPaths.zinkGLBundleID,
              (dict["CFBundleExecutable"] as? String) == GarnetPaths.zinkGLExecutableName else {
            throw SystemInstallError.preflightFailed(
                "Refusing unmanaged bundle at \(bundleURL.path) (expected \(GarnetPaths.zinkGLBundleID))"
            )
        }
    }

    private static func verifyZinkGLBundlePayload(at bundleURL: URL) throws -> String {
        var st = stat()
        guard lstat(bundleURL.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFDIR else {
            throw SystemInstallError.payloadInvalid("\(GarnetPaths.zinkGLPayloadRelPath) must be a directory")
        }
        try verifyManagedZinkGLBundleIdentity(at: bundleURL)
        let fm = FileManager.default
        if let enumr = fm.enumerator(atPath: bundleURL.path) {
            while let rel = enumr.nextObject() as? String {
                let itemURL = bundleURL.appendingPathComponent(rel)
                try assertNotSymlink(url: itemURL)
                let base = itemURL.lastPathComponent
                if base == "libvulkan_radeon.dylib" || base == "libgarnet_m2vrt.dylib" || base == "libgarnetxlate.dylib" {
                    throw SystemInstallError.payloadInvalid(
                        "\(GarnetPaths.zinkGLBundleName) must load shared /Library/Vulkan/lib instead of bundling duplicate \(rel)"
                    )
                }
            }
        }
        let resDir = bundleURL.appendingPathComponent("Contents/Resources")
        var resSt = stat()
        guard lstat(resDir.path, &resSt) == 0, (resSt.st_mode & S_IFMT) == S_IFDIR else {
            throw SystemInstallError.payloadInvalid("\(GarnetPaths.zinkGLBundleName) missing Contents/Resources directory")
        }
        for reqLib in ["libEGL.1.dylib", "libGLESv2.2.dylib", "libglfw.3.dylib"] {
            let libURL = resDir.appendingPathComponent(reqLib)
            try assertNotSymlink(url: libURL)
            var libSt = stat()
            guard lstat(libURL.path, &libSt) == 0, (libSt.st_mode & S_IFMT) == S_IFREG else {
                throw SystemInstallError.payloadInvalid("\(GarnetPaths.zinkGLBundleName) missing Contents/Resources/\(reqLib)")
            }
        }
        do {
            return try OpenGLRoutingManager.discoverSingleGalliumDylibName(inDirectory: resDir)
        } catch {
            throw SystemInstallError.payloadInvalid("\(GarnetPaths.zinkGLBundleName) Contents/Resources libgallium-*.dylib discovery failed: \(error)")
        }
    }

    private static func verifyManagedDisplayAudioIdentity(at bundleURL: URL) throws {
        let plistURL = bundleURL.appendingPathComponent("Contents/Info.plist")
        let execURL = bundleURL.appendingPathComponent("Contents/MacOS/\(GarnetPaths.displayAudioExecutableName)")
        try assertNotSymlink(url: bundleURL.appendingPathComponent("Contents"))
        try assertNotSymlink(url: plistURL)
        try assertNotSymlink(url: execURL)
        guard FileManager.default.isExecutableFile(atPath: execURL.path),
              let data = try? Data(contentsOf: plistURL),
              let dict = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any],
              (dict["CFBundleIdentifier"] as? String) == GarnetPaths.displayAudioBundleID,
              (dict["CFBundleExecutable"] as? String) == GarnetPaths.displayAudioExecutableName else {
            throw SystemInstallError.preflightFailed(
                "Refusing unmanaged bundle at \(bundleURL.path) (expected \(GarnetPaths.displayAudioBundleID))"
            )
        }
    }

    private static func verifyOpenCLICDFile(at url: URL) throws {
        let text: String
        do {
            text = try String(contentsOf: url, encoding: .utf8)
        } catch {
            throw SystemInstallError.payloadInvalid("Cannot read \(openclPayloadRelDir)/garnet.icd: \(error)")
        }
        let trimmed = text.trimmingCharacters(in: .whitespacesAndNewlines)
        guard trimmed == openclDylibPath else {
            throw SystemInstallError.payloadInvalid(
                "Invalid \(openclPayloadRelDir)/garnet.icd (expected \(openclDylibPath), got '\(trimmed)')"
            )
        }
    }

    private static func verifyAFMFManifest(at url: URL) throws {
        let data: Data
        do {
            data = try Data(contentsOf: url)
        } catch {
            throw SystemInstallError.payloadInvalid("Cannot read \(afmfPayloadRelDir)/garnet_afmf_layer.json: \(error)")
        }
        guard let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
              let layer = obj["layer"] as? [String: Any],
              (layer["library_path"] as? String) == afmfDylibPath,
              (layer["name"] as? String) == "VK_LAYER_GARNET_afmf",
              let disableEnv = layer["disable_environment"] as? [String: String],
              disableEnv == ["GARNET_AFMF": "0"] else {
            throw SystemInstallError.payloadInvalid(
                "Invalid \(afmfPayloadRelDir)/garnet_afmf_layer.json (expected library_path=\(afmfDylibPath), name=VK_LAYER_GARNET_afmf, disable_environment={\"GARNET_AFMF\":\"0\"})"
            )
        }
    }

    private static func replaceFileAtomically(from src: URL, to dst: URL, posixPermissions: Int) throws {
        let fm = FileManager.default
        try assertNotSymlink(url: dst)
        let parent = dst.deletingLastPathComponent()
        try fm.createDirectory(at: parent, withIntermediateDirectories: true)
        let tmp = parent.appendingPathComponent(".\(dst.lastPathComponent).garnet-next-\(UUID().uuidString)")
        do {
            try fm.copyItem(at: src, to: tmp)
            stripQuarantineXattr(at: tmp)
            try fm.setAttributes([.posixPermissions: posixPermissions], ofItemAtPath: tmp.path)
            try assertNotSymlink(url: dst)
            if rename(tmp.path, dst.path) != 0 {
                let code = errno
                throw NSError(
                    domain: NSPOSIXErrorDomain,
                    code: Int(code),
                    userInfo: [NSLocalizedDescriptionKey: "rename(\(tmp.path) -> \(dst.path)) failed with errno \(code)"]
                )
            }
        } catch {
            try? fm.removeItem(at: tmp)
            throw error
        }
    }

    private static func enforceVADriverPermissions(at bundleURL: URL) throws {
        let fm = FileManager.default
        let dirPaths = [
            bundleURL.path,
            bundleURL.appendingPathComponent("Contents").path,
            bundleURL.appendingPathComponent("Contents/MacOS").path
        ]
        for dirPath in dirPaths {
            try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: dirPath)
        }
        let resPath = bundleURL.appendingPathComponent("Contents/Resources").path
        var isDir: ObjCBool = false
        if fm.fileExists(atPath: resPath, isDirectory: &isDir), isDir.boolValue {
            try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: resPath)
        }
        try fm.setAttributes(
            [.posixPermissions: 0o755],
            ofItemAtPath: bundleURL.appendingPathComponent("Contents/MacOS/\(GarnetPaths.vaDriverExecutableName)").path
        )
        try fm.setAttributes(
            [.posixPermissions: 0o644],
            ofItemAtPath: bundleURL.appendingPathComponent("Contents/Info.plist").path
        )
        if let enumr = fm.enumerator(atPath: bundleURL.path) {
            while let rel = enumr.nextObject() as? String {
                let itemURL = bundleURL.appendingPathComponent(rel)
                var st = stat()
                guard lstat(itemURL.path, &st) == 0 else { continue }
                let ftype = st.st_mode & S_IFMT
                if ftype == S_IFDIR {
                    try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: itemURL.path)
                } else if ftype == S_IFREG {
                    let isExec = (rel == "Contents/MacOS/\(GarnetPaths.vaDriverExecutableName)")
                    try fm.setAttributes([.posixPermissions: isExec ? 0o755 : 0o644], ofItemAtPath: itemURL.path)
                }
            }
        }
    }

    private static func enforceZinkGLBundlePermissions(at bundleURL: URL) throws {
        let fm = FileManager.default
        let dirPaths = [
            bundleURL.path,
            bundleURL.appendingPathComponent("Contents").path,
            bundleURL.appendingPathComponent("Contents/MacOS").path,
            bundleURL.appendingPathComponent("Contents/Resources").path
        ]
        for dirPath in dirPaths {
            try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: dirPath)
        }
        try fm.setAttributes(
            [.posixPermissions: 0o755],
            ofItemAtPath: bundleURL.appendingPathComponent("Contents/MacOS/\(GarnetPaths.zinkGLExecutableName)").path
        )
        try fm.setAttributes(
            [.posixPermissions: 0o644],
            ofItemAtPath: bundleURL.appendingPathComponent("Contents/Info.plist").path
        )
        if let enumr = fm.enumerator(atPath: bundleURL.path) {
            while let rel = enumr.nextObject() as? String {
                let itemURL = bundleURL.appendingPathComponent(rel)
                var st = stat()
                guard lstat(itemURL.path, &st) == 0 else { continue }
                let ftype = st.st_mode & S_IFMT
                if ftype == S_IFDIR {
                    try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: itemURL.path)
                } else if ftype == S_IFREG {
                    let isExec = (rel == "Contents/MacOS/\(GarnetPaths.zinkGLExecutableName)") || rel.hasSuffix(".dylib")
                    try fm.setAttributes([.posixPermissions: isExec ? 0o755 : 0o644], ofItemAtPath: itemURL.path)
                }
            }
        }
    }

    private static func isSymlink(url: URL) -> Bool {
        var st = stat()
        return lstat(url.path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFLNK
    }

    private static func assertNotSymlink(url: URL) throws {
        if isSymlink(url: url) {
            throw SystemInstallError.symlinkRefused(url.path)
        }
    }

    /// Replaces a `.bundle` directory under `/Library/GPUBundles/`, preferring an atomic
    /// `renamex_np(RENAME_SWAP)` of `Contents/` <-> `Contents.new/` when running on live `/`
    /// against an existing unrestricted bundle (matching `install-native.sh`'s Full-SIP in-place
    /// upgrade pattern, where `/Library/GPUBundles` itself carries `SF_RESTRICTED` so sibling
    /// temp files/renames in `/Library/GPUBundles` are denied with EPERM).
    /// Falls back to `replaceItem(from:to:)` in sandboxes, on fresh installs, or when the
    /// target bundle lacks a regular `Contents/` directory.
    private static func replaceDirectoryPreferringSwap(
        from src: URL,
        to dst: URL,
        isSandbox: Bool,
        env: HostEnvironment
    ) throws {
        let fm = FileManager.default
        if !isSandbox && !bundleSubtreeIsRestricted(at: dst.path) {
            let srcContents = src.appendingPathComponent("Contents")
            let dstContents = dst.appendingPathComponent("Contents")
            var srcSt = stat()
            var dstSt = stat()
            if lstat(srcContents.path, &srcSt) == 0,
               (srcSt.st_mode & S_IFMT) == S_IFDIR,
               lstat(dstContents.path, &dstSt) == 0,
               (dstSt.st_mode & S_IFMT) == S_IFDIR {
                let stagedContents = dst.appendingPathComponent("Contents.new")
                try assertNotSymlink(url: stagedContents)
                if fm.fileExists(atPath: stagedContents.path) {
                    try fm.removeItem(at: stagedContents)
                }
                do {
                    try fm.copyItem(at: srcContents, to: stagedContents)
                    stripQuarantineXattr(at: stagedContents)
                    // Normalize ownership and permissions BEFORE swapping live so WindowServer
                    // never observes restrictive tarball modes or build-host uid/gid.
                    if env.effectiveUID == 0 {
                        let ch = env.runner.run("/usr/sbin/chown", ["-R", "root:wheel", stagedContents.path])
                        if ch.exitCode != 0 {
                            throw SystemInstallError.transactionFailed("chown root:wheel \(stagedContents.path) failed: \(ch.stderr)")
                        }
                    }
                    let cm = env.runner.run("/bin/chmod", ["-R", "go-w,a+rX", stagedContents.path])
                    if cm.exitCode != 0 {
                        throw SystemInstallError.transactionFailed("chmod go-w,a+rX \(stagedContents.path) failed: \(cm.stderr)")
                    }
                    try swapDirectories(at: dstContents.path, with: stagedContents.path)
                    try? fm.removeItem(at: stagedContents)
                    return
                } catch {
                    if fm.fileExists(atPath: stagedContents.path) {
                        try? fm.removeItem(at: stagedContents)
                    }
                    throw error
                }
            }
        }
        try replaceItem(from: src, to: dst)
    }

    private static func replaceItem(from src: URL, to dst: URL) throws {
        let fm = FileManager.default
        var srcSt = stat()
        guard lstat(src.path, &srcSt) == 0 else {
            throw NSError(
                domain: NSPOSIXErrorDomain,
                code: Int(errno),
                userInfo: [NSLocalizedDescriptionKey: "Source missing for replaceItem: \(src.path)"]
            )
        }
        try assertNotSymlink(url: dst)
        let parent = dst.deletingLastPathComponent()
        try fm.createDirectory(at: parent, withIntermediateDirectories: true)
        let tmp = parent.appendingPathComponent(".\(dst.lastPathComponent).garnet-stage-\(UUID().uuidString)")
        do {
            try fm.copyItem(at: src, to: tmp)
            stripQuarantineXattr(at: tmp)
            try assertNotSymlink(url: dst)
            var dstSt = stat()
            if lstat(dst.path, &dstSt) != 0 {
                try fm.moveItem(at: tmp, to: dst)
                return
            }
            #if canImport(Darwin)
            do {
                _ = try fm.replaceItemAt(
                    dst,
                    withItemAt: tmp,
                    backupItemName: nil,
                    options: [.usingNewMetadataOnly]
                )
                return
            } catch {
                guard fm.fileExists(atPath: tmp.path) else { throw error }
            }
            #endif
            var dstCheck = stat()
            if lstat(dst.path, &dstCheck) != 0 {
                try fm.moveItem(at: tmp, to: dst)
                return
            }
            let oldTmp = parent.appendingPathComponent(".\(dst.lastPathComponent).garnet-old-\(UUID().uuidString)")
            try fm.moveItem(at: dst, to: oldTmp)
            do {
                try fm.moveItem(at: tmp, to: dst)
            } catch {
                try? fm.moveItem(at: oldTmp, to: dst)
                throw error
            }
            try? fm.removeItem(at: oldTmp)
        } catch {
            if fm.fileExists(atPath: tmp.path) {
                try? fm.removeItem(at: tmp)
            }
            throw error
        }
    }

    private static func restoreJournaledItem(
        target: URL,
        backup: URL?,
        isSandbox: Bool,
        env: HostEnvironment
    ) -> String? {
        let fm = FileManager.default
        if let bak = backup {
            var bakSt = stat()
            guard lstat(bak.path, &bakSt) == 0 else { return "\(target.path) (its backup is gone)" }
            do {
                if !isSandbox && target.path.hasPrefix("\(gpuBundlesDir)/") && target.path.hasSuffix(".bundle") {
                    try replaceDirectoryPreferringSwap(from: bak, to: target, isSandbox: isSandbox, env: env)
                } else {
                    try replaceItem(from: bak, to: target)
                }
            } catch {
                return "\(target.path) (\(error.localizedDescription))"
            }
            let isAuxKC = (target.lastPathComponent == "AuxiliaryKernelExtensions.kc")
            if isAuxKC {
                try? fm.setAttributes([.posixPermissions: 0o600], ofItemAtPath: target.path)
            }
            if !isSandbox && env.effectiveUID == 0 {
                let p = target.path
                let isBundle = p.hasSuffix(".kext") || p.hasSuffix(".bundle") || p.hasSuffix(".driver")
                let isLaunchPlist = (p.hasPrefix("\(launchDaemonsDir)/") || p.hasPrefix("\(GarnetPaths.launchAgentsDir)/"))
                    && p.hasSuffix(".plist")
                if isAuxKC {
                    _ = env.runner.run("/usr/sbin/chown", ["root:wheel", p])
                    try? fm.setAttributes([.posixPermissions: 0o600], ofItemAtPath: p)
                } else if isBundle {
                    _ = env.runner.run("/usr/sbin/chown", ["-R", "root:wheel", p])
                    _ = env.runner.run("/bin/chmod", ["-R", "go-w,a+rX", p])
                    if target.lastPathComponent == GarnetPaths.vaDriverBundleName {
                        try? enforceVADriverPermissions(at: target)
                    } else if target.lastPathComponent == GarnetPaths.zinkGLBundleName {
                        try? enforceZinkGLBundlePermissions(at: target)
                    }
                } else if isLaunchPlist {
                    _ = env.runner.run("/usr/sbin/chown", ["root:wheel", p])
                    try? fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: p)
                } else if p == GarnetPaths.spvCacheDir {
                    _ = env.runner.run("/usr/sbin/chown", ["-hR", "nobody:nobody", p])
                    try? fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: p)
                } else if p == GarnetPaths.xlateDumpDir {
                    _ = env.runner.run("/usr/sbin/chown", ["-R", "root:wheel", p])
                    try? fm.setAttributes([.posixPermissions: 0o1777], ofItemAtPath: p)
                } else if p.hasPrefix("/Library/") || p.hasPrefix("/usr/local/") || p.hasPrefix("/etc/") || p.hasPrefix("/private/etc/") {
                    _ = env.runner.run("/usr/sbin/chown", ["-R", "root:wheel", p])
                }
            }
        } else {
            var targetSt = stat()
            guard lstat(target.path, &targetSt) == 0 else { return nil }
            guard (targetSt.st_mode & S_IFMT) != S_IFLNK else {
                return "\(target.path) (now a symbolic link; not removed)"
            }
            do {
                try fm.removeItem(at: target)
            } catch {
                return "\(target.path) (\(error.localizedDescription))"
            }
        }
        return nil
    }

    /// The error to throw once a rollback has run. An incomplete one keeps the backups away from
    /// later pruning and names what is still changed.
    private static func errorAfterRollback(_ error: Error, failures: [String], backupDir: URL) -> Error {
        if failures.isEmpty {
            return (error as? SystemInstallError) ?? SystemInstallError.transactionFailed("\(error)")
        }
        var kept = backupDir
        let renamed = backupDir.deletingLastPathComponent().appendingPathComponent("keep-\(backupDir.lastPathComponent)")
        if (try? FileManager.default.moveItem(at: backupDir, to: renamed)) != nil {
            kept = renamed
        }
        var cause = "\(error)"
        if case SystemInstallError.transactionFailed(let message) = error {
            cause = message
        }
        return SystemInstallError.rollbackIncomplete(
            "\(cause). Not restored: \(failures.joined(separator: "; ")). The backups are in \(kept.path); copy them back before rebooting.")
    }

    private static func allocatedBytes(at url: URL) -> Int64 {
        let fm = FileManager.default
        guard let attrs = try? fm.attributesOfItem(atPath: url.path) else { return 0 }
        if (attrs[.type] as? FileAttributeType) != .typeDirectory {
            return (attrs[.size] as? NSNumber)?.int64Value ?? 0
        }
        let names = (try? fm.contentsOfDirectory(atPath: url.path)) ?? []
        return names.reduce(0) { $0 + allocatedBytes(at: url.appendingPathComponent($1)) }
    }

    /// Everything replaced is copied aside first, so a full volume would break the rollback too.
    private static func checkSystemVolumeSpace(
        env: HostEnvironment,
        payload: URL,
        replaced: [String],
        available: Int64?
    ) throws {
        let fsAttrs = try? FileManager.default.attributesOfFileSystem(forPath: env.url(forSystemPath: "/").path)
        guard let free = available ?? (fsAttrs?[.systemFreeSize] as? NSNumber)?.int64Value else { return }
        let backups = Set(replaced).reduce(Int64(0)) { $0 + allocatedBytes(at: env.url(forSystemPath: $1)) }
        let needed = (backups + allocatedBytes(at: payload)) * 11 / 10
        if free < needed {
            throw SystemInstallError.preflightFailed(
                "not enough free space on the system volume: \(needed >> 20) MiB needed for backups and new files, \(free >> 20) MiB available")
        }
    }

    private static func activeConsoleUIDForUninstall(env: HostEnvironment) -> UInt32? {
        if env.effectiveUID != 0 {
            return env.effectiveUID
        }
        var st = stat()
        if stat("/dev/console", &st) == 0 && st.st_uid != 0 {
            return st.st_uid
        }
        if let raw = ProcessInfo.processInfo.environment["SUDO_UID"], let uid = UInt32(raw), uid != 0 {
            return uid
        }
        return nil
    }

    private static func removeUserCacheJanitorLaunchAgents(env: HostEnvironment) {
        let fm = FileManager.default
        let isSandbox = env.sysRoot.path != "/"
        var candidateHomes: [URL] = []
        let usersDir = env.url(forSystemPath: "/Users")
        if let names = try? fm.contentsOfDirectory(atPath: usersDir.path) {
            for name in names.sorted() {
                candidateHomes.append(usersDir.appendingPathComponent(name))
            }
        }
        if !isSandbox,
           let guiUID = activeConsoleUIDForUninstall(env: env),
           let pw = getpwuid(guiUID),
           let dirPtr = pw.pointee.pw_dir {
            let homePath = String(cString: dirPtr)
            if !homePath.isEmpty {
                let homeURL = URL(fileURLWithPath: homePath)
                if !candidateHomes.contains(where: { $0.path == homeURL.path }) {
                    candidateHomes.append(homeURL)
                }
            }
        }
        for homeURL in candidateHomes {
            let libURL = homeURL.appendingPathComponent("Library")
            let agentsURL = libURL.appendingPathComponent("LaunchAgents")
            let plistURL = agentsURL.appendingPathComponent("\(GarnetPaths.cacheJanitorAgentLabel).plist")
            var safe = true
            for comp in [homeURL, libURL, agentsURL, plistURL] {
                var st = stat()
                if lstat(comp.path, &st) != 0 || (st.st_mode & S_IFMT) == S_IFLNK {
                    safe = false
                    break
                }
            }
            guard safe else { continue }
            var pst = stat()
            if lstat(plistURL.path, &pst) == 0 && (pst.st_mode & S_IFMT) == S_IFREG {
                _ = unlink(plistURL.path)
            }
        }
    }

    private static func writeDataReplacingItem(_ data: Data, to dst: URL) throws {
        let fm = FileManager.default
        try assertNotSymlink(url: dst)
        try fm.createDirectory(at: dst.deletingLastPathComponent(), withIntermediateDirectories: true)
        try data.write(to: dst, options: .atomic)
    }
}
