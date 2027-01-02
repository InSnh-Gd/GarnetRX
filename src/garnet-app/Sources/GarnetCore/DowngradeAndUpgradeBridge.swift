// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Cross-version 0.3.x <-> 0.4.0 upgrade/downgrade helpers: external DMG/app/payload
// resolution, Root CA trust-anchor compatibility inspection, existing Vulkan ICD
// migration, pre-downgrade 0.4.0 artifact cleanup, and OverDrive V2 NVRAM cleanup.

import Foundation
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif

public enum ExternalPayloadTrustStatus: Codable, Equatable, Sendable {
    case matchesPinnedRoot
    case noPinnedRootInBuild
    case differentRootCA(payloadSKID: String, pinnedSKID: String)
    case adHocOrUnsigned(pinnedSKID: String)

    public var requiresExplicitTrustConfirmation: Bool {
        switch self {
        case .matchesPinnedRoot, .noPinnedRootInBuild:
            return false
        case .differentRootCA, .adHocOrUnsigned:
            return true
        }
    }
}

public struct ExternalPayloadInspection: Codable, Equatable, Sendable {
    public let sourcePath: String
    public let sourceKind: String
    public let garnetVersion: String
    public let targetSilicon: String
    public let targetPCIIDs: String
    public let trustAnchorEnabled: Bool
    public let trustAnchorSKID: String?
    public let trustStatus: ExternalPayloadTrustStatus
    public let isPre040Layout: Bool
    public let downgradeWarning: String?

    public init(
        sourcePath: String,
        sourceKind: String,
        garnetVersion: String,
        targetSilicon: String,
        targetPCIIDs: String,
        trustAnchorEnabled: Bool,
        trustAnchorSKID: String?,
        trustStatus: ExternalPayloadTrustStatus,
        isPre040Layout: Bool,
        downgradeWarning: String?
    ) {
        self.sourcePath = sourcePath
        self.sourceKind = sourceKind
        self.garnetVersion = garnetVersion
        self.targetSilicon = targetSilicon
        self.targetPCIIDs = targetPCIIDs
        self.trustAnchorEnabled = trustAnchorEnabled
        self.trustAnchorSKID = trustAnchorSKID
        self.trustStatus = trustStatus
        self.isPre040Layout = isPre040Layout
        self.downgradeWarning = downgradeWarning
    }
}

public struct DowngradePreparationResult: Codable, Equatable, Sendable {
    public let executed: Bool
    public let dryRun: Bool
    public let removedPaths: [String]
    public let clearedNVRAMKeys: [String]
    public let unregisteredHelper: Bool
    public let message: String

    public init(
        executed: Bool,
        dryRun: Bool,
        removedPaths: [String],
        clearedNVRAMKeys: [String],
        unregisteredHelper: Bool,
        message: String
    ) {
        self.executed = executed
        self.dryRun = dryRun
        self.removedPaths = removedPaths
        self.clearedNVRAMKeys = clearedNVRAMKeys
        self.unregisteredHelper = unregisteredHelper
        self.message = message
    }
}

public enum DowngradeAndUpgradeBridge {
    /// Kernel `IODTNVRAM` property key written by OverDrive V2 anti-brick state machine.
    public static let odRollbackNVRAMKey = "garnet-od-state"

    /// Verifies that a directory is a regular non-symlink bundle with no symlinks in its subtree
    /// and matches `expectedBundleID`.
    public static func isManagedGarnetBundle(at bundleURL: URL, expectedBundleID: String) -> Bool {
        var st = stat()
        guard lstat(bundleURL.path, &st) == 0,
              (st.st_mode & S_IFMT) == S_IFDIR else {
            return false
        }
        let fm = FileManager.default
        if let enumr = fm.enumerator(atPath: bundleURL.path) {
            while let rel = enumr.nextObject() as? String {
                let itemURL = bundleURL.appendingPathComponent(rel)
                var childSt = stat()
                guard lstat(itemURL.path, &childSt) == 0,
                      (childSt.st_mode & S_IFMT) != S_IFLNK else {
                    return false
                }
            }
        }
        let plistURL = bundleURL.appendingPathComponent("Contents/Info.plist")
        guard let data = try? Data(contentsOf: plistURL),
              let dict = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any],
              let bid = dict["CFBundleIdentifier"] as? String else {
            return false
        }
        return bid == expectedBundleID
    }

    /// Returns existing `/Library/GPUBundles/*` bundles that will be deleted when installing a payload
    /// that omits optional 0.4.0 bundles (`GarnetVulkan.bundle`, `GarnetVADriver.bundle`, `GarnetZinkGLDriver.bundle`).
    /// Removing a top-level entry from `/Library/GPUBundles` mutates an `SF_RESTRICTED` directory and always
    /// requires SIP Filesystem Protections disabled (`0x0002` / `0x0003`).
    public static func removedGPUBundlesForPayload(
        hasVADriver: Bool,
        hasZinkGLBundle: Bool,
        hasStandaloneRadv: Bool,
        env: HostEnvironment
    ) -> [String] {
        let fm = FileManager.default
        var removed: [String] = []
        if !hasStandaloneRadv {
            let u = env.url(forSystemPath: GarnetPaths.vulkanBundlePath)
            if fm.fileExists(atPath: u.path) {
                removed.append(GarnetPaths.vulkanBundlePath)
            }
        }
        if !hasVADriver {
            let u = env.url(forSystemPath: GarnetPaths.vaDriverBundlePath)
            if fm.fileExists(atPath: u.path) {
                removed.append(GarnetPaths.vaDriverBundlePath)
            }
        }
        if !hasZinkGLBundle {
            let u = env.url(forSystemPath: GarnetPaths.zinkGLBundlePath)
            if fm.fileExists(atPath: u.path) {
                removed.append(GarnetPaths.zinkGLBundlePath)
            }
        }
        return removed
    }

    /// Parses `ICD.library_path` from an existing non-symlink `radeon_icd.x86_64.json` only if it points
    /// to a Garnet-managed RADV dylib (`GarnetMetal.bundle` in 0.3.x or `GarnetVulkan.bundle` in 0.4.0).
    public static func existingManagedVulkanICDLibraryPath(at icdURL: URL) -> String? {
        var st = stat()
        guard lstat(icdURL.path, &st) == 0,
              (st.st_mode & S_IFMT) == S_IFREG,
              let data = try? Data(contentsOf: icdURL),
              let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
              let icd = obj["ICD"] as? [String: Any],
              let libPath = icd["library_path"] as? String else {
            return nil
        }
        if libPath == GarnetPaths.legacyBundledRadvDylibPath || libPath == GarnetPaths.sharedRadvDylibPath {
            return libPath
        }
        return nil
    }

    /// Refreshes an existing Garnet-managed `/Library/Vulkan/icd.d/radeon_icd.x86_64.json` across
    /// 0.3.x <-> 0.4.0 transitions even when `--without-vulkan` was passed, preventing dangling RADV paths.
    public static func reconcileExistingVulkanICDWhenSkipped(
        payloadRoot: URL,
        stagedHasBundledRadv: Bool,
        hasStandaloneRadv: Bool,
        env: HostEnvironment,
        recordAndBackup: (URL) throws -> Void
    ) throws {
        let icdDst = env.url(forSystemPath: GarnetPaths.vulkanICDPath)
        guard let currentLibPath = existingManagedVulkanICDLibraryPath(at: icdDst) else {
            return
        }
        let targetLibPath: String?
        if hasStandaloneRadv {
            targetLibPath = GarnetPaths.sharedRadvDylibPath
        } else if stagedHasBundledRadv {
            targetLibPath = GarnetPaths.legacyBundledRadvDylibPath
        } else {
            targetLibPath = nil
        }
        guard currentLibPath != targetLibPath else { return }

        try recordAndBackup(icdDst)
        let fm = FileManager.default
        guard let targetLibPath else {
            try? fm.removeItem(at: icdDst)
            return
        }
        let payloadICD = payloadRoot.appendingPathComponent("optional/vulkan/radeon_icd.x86_64.json")
        if fm.fileExists(atPath: payloadICD.path),
           existingManagedVulkanICDLibraryPath(at: payloadICD) == targetLibPath,
           let raw = try? Data(contentsOf: payloadICD) {
            try raw.write(to: icdDst, options: .atomic)
        } else {
            let jsonObj: [String: Any] = [
                "file_format_version": "1.0.0",
                "ICD": [
                    "api_version": "1.4.305",
                    "library_path": targetLibPath
                ]
            ]
            let data = try JSONSerialization.data(withJSONObject: jsonObj, options: [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes])
            var out = data
            out.append(0x0A)
            try out.write(to: icdDst, options: .atomic)
        }
        try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: icdDst.path)
    }

    /// Reclaims stale 0.3.x metal2vulkan SPIR-V cache files inside `/private/var/tmp/garnet-spv`
    /// when upgrading to a pure-native 0.4.0 bundle without following symlinks or deleting the directory.
    public static func purgeStaleSpvCacheContentsIfPureNative(
        stagedHasBundledRadv: Bool,
        env: HostEnvironment
    ) {
        guard !stagedHasBundledRadv else { return }
        let spvDir = env.url(forSystemPath: GarnetPaths.spvCacheDir)
        var dirSt = stat()
        guard lstat(spvDir.path, &dirSt) == 0,
              (dirSt.st_mode & S_IFMT) == S_IFDIR else {
            return
        }
        let fm = FileManager.default
        guard let children = try? fm.contentsOfDirectory(atPath: spvDir.path) else { return }
        for child in children {
            let childURL = spvDir.appendingPathComponent(child)
            var st = stat()
            guard lstat(childURL.path, &st) == 0 else { continue }
            if (st.st_mode & S_IFMT) == S_IFLNK {
                continue
            }
            try? fm.removeItem(at: childURL)
        }
    }

    /// Unregisters `org.garnet.ctl-helper` (on live `/`) and removes `garnet-od-state` from NVRAM.
    @discardableResult
    public static func clearOdV2AndHelperStateBestEffort(env: HostEnvironment) -> (clearedNVRAM: Bool, unregisteredHelper: Bool) {
        guard env.sysRoot.path == "/" else { return (false, false) }
        let beforeHelper = GarnetControlXPCClient.helperStatus()
        if beforeHelper == .enabled {
            _ = GarnetControlXPCClient.resetOdStock(gpuIndex: 0)
        }
        let afterHelper = GarnetControlXPCClient.unregisterHelperIfPresent()
        let unregistered = (beforeHelper == .enabled || beforeHelper == .requiresApproval) && afterHelper != .enabled
        let nvRes = env.runner.run("/usr/sbin/nvram", ["-d", odRollbackNVRAMKey])
        return (nvRes.exitCode == 0, unregistered)
    }

    /// Resolves a `.dmg` file, `.app` bundle, or raw `payload` directory to a verified payload directory URL,
    /// guaranteeing `hdiutil detach` on scope exit whenever a disk image was mounted.
    public static func withResolvedPayload<T>(
        from sourceURL: URL,
        env: HostEnvironment = HostEnvironment(),
        body: (_ payloadURL: URL, _ sourceKind: String) throws -> T
    ) throws -> T {
        let stdURL = sourceURL.standardizedFileURL
        var st = stat()
        guard lstat(stdURL.path, &st) == 0 else {
            throw SystemInstallError.payloadInvalid("External installer source not found: \(stdURL.path)")
        }
        if (st.st_mode & S_IFMT) == S_IFLNK {
            throw SystemInstallError.symlinkRefused(stdURL.path)
        }

        let fm = FileManager.default
        if (st.st_mode & S_IFMT) == S_IFDIR {
            if stdURL.pathExtension.lowercased() == "app" {
                for rel in ["Contents/Resources/Payload", "Contents/Resources/payload"] {
                    let cand = stdURL.appendingPathComponent(rel)
                    if fm.fileExists(atPath: cand.appendingPathComponent("MANIFEST.txt").path) {
                        return try body(cand, "app")
                    }
                }
                throw SystemInstallError.payloadInvalid("No embedded Payload/MANIFEST.txt found inside \(stdURL.path)")
            }
            if fm.fileExists(atPath: stdURL.appendingPathComponent("MANIFEST.txt").path) {
                return try body(stdURL, "payload")
            }
            let nestedApp = stdURL.appendingPathComponent("Garnet.app/Contents/Resources/Payload")
            if fm.fileExists(atPath: nestedApp.appendingPathComponent("MANIFEST.txt").path) {
                return try body(nestedApp, "directory")
            }
            throw SystemInstallError.payloadInvalid("Directory does not contain MANIFEST.txt or Garnet.app: \(stdURL.path)")
        }

        guard (st.st_mode & S_IFMT) == S_IFREG,
              stdURL.pathExtension.lowercased() == "dmg" else {
            throw SystemInstallError.payloadInvalid("Expected a .dmg image, Garnet.app bundle, or payload directory: \(stdURL.path)")
        }

        let attach = env.runner.run(
            "/usr/bin/hdiutil",
            ["attach", "-nobrowse", "-readonly", "-noverify", "-plist", stdURL.path]
        )
        guard attach.exitCode == 0 else {
            let detail = attach.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
            throw SystemInstallError.payloadInvalid("Failed mounting \(stdURL.lastPathComponent): \(detail.isEmpty ? "hdiutil exited \(attach.exitCode)" : detail)")
        }
        guard let mountPoint = parseHdiutilMountPoint(plistOutput: attach.stdout) else {
            throw SystemInstallError.payloadInvalid("Could not determine mount point for \(stdURL.lastPathComponent)")
        }
        defer {
            let det = env.runner.run("/usr/bin/hdiutil", ["detach", mountPoint])
            if det.exitCode != 0 {
                _ = env.runner.run("/usr/bin/hdiutil", ["detach", "-force", mountPoint])
            }
        }

        let mountURL = URL(fileURLWithPath: mountPoint)
        for rel in [
            "Garnet.app/Contents/Resources/Payload",
            "Garnet.app/Contents/Resources/payload",
            "Payload",
            "payload"
        ] {
            let cand = mountURL.appendingPathComponent(rel)
            if fm.fileExists(atPath: cand.appendingPathComponent("MANIFEST.txt").path) {
                return try body(cand, "dmg")
            }
        }
        throw SystemInstallError.payloadInvalid("Mounted disk image \(stdURL.lastPathComponent) does not contain Garnet.app/Contents/Resources/Payload")
    }

    public static func parseHdiutilMountPoint(plistOutput: String) -> String? {
        guard let startRange = plistOutput.range(of: "<?xml") ?? plistOutput.range(of: "<plist") else {
            return nil
        }
        let xmlSlice = String(plistOutput[startRange.lowerBound...])
        guard let data = xmlSlice.data(using: .utf8),
              let plist = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any],
              let entities = plist["system-entities"] as? [[String: Any]] else {
            return nil
        }
        for ent in entities {
            if let mp = ent["mount-point"] as? String, !mp.isEmpty {
                return mp
            }
        }
        return nil
    }

    /// Inspects an external `.dmg`, `.app`, or payload directory, enforcing full `SHA256SUMS` coverage
    /// and `codesign --verify` while reporting whether its Root CA anchor matches this build's pinned CA.
    public static func inspectExternalPayload(
        from sourceURL: URL,
        verifyCodeSignatures: Bool = true,
        pinnedRoot: GarnetPinnedRootAnchor? = GarnetBuildTrustAnchor.pinnedRoot,
        env: HostEnvironment = HostEnvironment()
    ) throws -> ExternalPayloadInspection {
        try withResolvedPayload(from: sourceURL, env: env) { payloadURL, sourceKind in
            let verified = try PayloadVerifier.verify(
                payloadURL: payloadURL,
                runner: env.runner,
                verifyCodeSignatures: verifyCodeSignatures,
                expectedRootAnchor: nil,
                allowUntrustedPayload: true
            )
            let fm = FileManager.default
            let hasStandaloneRadv = fm.fileExists(atPath: payloadURL.appendingPathComponent("optional/vulkan/libvulkan_radeon.dylib").path)
            let hasShaderPrewarm = fm.fileExists(atPath: payloadURL.appendingPathComponent("garnet-shader-prewarm").path)
            let trustStatus: ExternalPayloadTrustStatus
            if let pinned = pinnedRoot {
                let pinnedUpper = pinned.rootSKIDHex.uppercased()
                if verified.trustAnchorEnabled, let skid = verified.trustAnchorSKID, !skid.isEmpty {
                    let payloadUpper = skid.uppercased()
                    if payloadUpper == pinnedUpper {
                        trustStatus = .matchesPinnedRoot
                    } else {
                        trustStatus = .differentRootCA(payloadSKID: payloadUpper, pinnedSKID: pinnedUpper)
                    }
                } else {
                    trustStatus = .adHocOrUnsigned(pinnedSKID: pinnedUpper)
                }
            } else {
                trustStatus = .noPinnedRootInBuild
            }

            let warn = ChannelReleaseManager.downgradeWarning(payloadURL: payloadURL, env: env)
            return ExternalPayloadInspection(
                sourcePath: sourceURL.standardizedFileURL.path,
                sourceKind: sourceKind,
                garnetVersion: verified.garnetVersion,
                targetSilicon: verified.targetSilicon,
                targetPCIIDs: verified.targetPCIIDs,
                trustAnchorEnabled: verified.trustAnchorEnabled,
                trustAnchorSKID: verified.trustAnchorSKID,
                trustStatus: trustStatus,
                isPre040Layout: !hasStandaloneRadv && !hasShaderPrewarm,
                downgradeWarning: warn
            )
        }
    }

    /// Removes 0.4.0-exclusive system-disk artifacts (`GarnetVulkan.bundle`, `garnet-shader-prewarm`,
    /// `cache/pso-prewarm`, dangling `GarnetVulkan.bundle` ICD, `org.garnet.ctl-helper`, and `garnet-od-state` NVRAM)
    /// so an already-released 0.3.x installer DMG can run without leaving orphaned restricted bundles.
    public static func prepareForLegacyDowngrade(
        dryRun: Bool = false,
        allowNonRootSandbox: Bool = false,
        env: HostEnvironment = HostEnvironment()
    ) throws -> DowngradePreparationResult {
        let isSandbox = env.sysRoot.path != "/"
        if !dryRun {
            if !isSandbox && env.effectiveUID != 0 {
                throw SystemInstallError.permissionDenied("Preparing for a 0.3.x downgrade requires root privileges (use Garnet.app or sudo garnetctl prepare-downgrade)")
            }
            if isSandbox && env.effectiveUID != 0 && !allowNonRootSandbox {
                throw SystemInstallError.permissionDenied("Sandbox prepare-downgrade requires allowNonRootSandbox=true when non-root")
            }
        }

        let fm = FileManager.default
        var candidates: [String] = []

        let vkBundleURL = env.url(forSystemPath: GarnetPaths.vulkanBundlePath)
        var vkSt = stat()
        if lstat(vkBundleURL.path, &vkSt) == 0 {
            if (vkSt.st_mode & S_IFMT) == S_IFLNK {
                throw SystemInstallError.symlinkRefused(vkBundleURL.path)
            }
            guard isManagedGarnetBundle(at: vkBundleURL, expectedBundleID: GarnetPaths.vulkanBundleID) else {
                throw SystemInstallError.preflightFailed("Refusing to remove foreign bundle at \(vkBundleURL.path)")
            }
            candidates.append(GarnetPaths.vulkanBundlePath)
        }

        let prewarmBinURL = env.url(forSystemPath: GarnetPaths.shaderPrewarmBinPath)
        var pwSt = stat()
        if lstat(prewarmBinURL.path, &pwSt) == 0 {
            if (pwSt.st_mode & S_IFMT) == S_IFLNK {
                throw SystemInstallError.symlinkRefused(prewarmBinURL.path)
            }
            candidates.append(GarnetPaths.shaderPrewarmBinPath)
        }

        let psoDirURL = env.url(forSystemPath: GarnetPaths.psoPrewarmCacheDir)
        var psoSt = stat()
        if lstat(psoDirURL.path, &psoSt) == 0 {
            if (psoSt.st_mode & S_IFMT) == S_IFLNK {
                throw SystemInstallError.symlinkRefused(psoDirURL.path)
            }
            if let enumr = fm.enumerator(atPath: psoDirURL.path) {
                while let rel = enumr.nextObject() as? String {
                    let childURL = psoDirURL.appendingPathComponent(rel)
                    var cst = stat()
                    if lstat(childURL.path, &cst) == 0 && (cst.st_mode & S_IFMT) == S_IFLNK {
                        throw SystemInstallError.symlinkRefused(childURL.path)
                    }
                }
            }
            candidates.append(GarnetPaths.psoPrewarmCacheDir)
        }

        let icdURL = env.url(forSystemPath: GarnetPaths.vulkanICDPath)
        if existingManagedVulkanICDLibraryPath(at: icdURL) == GarnetPaths.sharedRadvDylibPath {
            candidates.append(GarnetPaths.vulkanICDPath)
        }

        if candidates.contains(GarnetPaths.vulkanBundlePath) {
            try SystemDiskInstaller.checkGPUBundlesSIPWritable(
                env: env,
                targetPaths: [GarnetPaths.vulkanBundlePath],
                operation: "remove 0.4.0 GPUBundles for downgrade"
            )
        }

        if dryRun {
            let summary = candidates.isEmpty
                ? "Dry-run: no 0.4.0-exclusive system-disk artifacts present."
                : "Dry-run: ready to remove \(candidates.count) 0.4.0-exclusive artifact(s) and clear OverDrive V2 state before running a 0.3.x installer."
            return DowngradePreparationResult(
                executed: false,
                dryRun: true,
                removedPaths: candidates,
                clearedNVRAMKeys: isSandbox ? [] : [odRollbackNVRAMKey],
                unregisteredHelper: false,
                message: summary
            )
        }

        var removed: [String] = []
        for sysPath in candidates {
            let u = env.url(forSystemPath: sysPath)
            if fm.fileExists(atPath: u.path) {
                try fm.removeItem(at: u)
                removed.append(sysPath)
            }
        }
        let cacheRootURL = env.url(forSystemPath: GarnetPaths.psoPrewarmCacheDir).deletingLastPathComponent()
        _ = rmdir(cacheRootURL.path)

        let cleanup = clearOdV2AndHelperStateBestEffort(env: env)
        let nvramList = cleanup.clearedNVRAM ? [odRollbackNVRAMKey] : []
        let msg = removed.isEmpty
            ? "Pre-downgrade cleanup complete (no 0.4.0-exclusive files were present; OverDrive V2 helper and NVRAM state cleared). You can now run the 0.3.x installer and update OpenCore EFI."
            : "Removed \(removed.count) 0.4.0-exclusive artifact(s) and cleared OverDrive V2 state. You can now run the 0.3.x installer and update OpenCore EFI."
        return DowngradePreparationResult(
            executed: true,
            dryRun: false,
            removedPaths: removed,
            clearedNVRAMKeys: nvramList,
            unregisteredHelper: cleanup.unregisteredHelper,
            message: msg
        )
    }
}
