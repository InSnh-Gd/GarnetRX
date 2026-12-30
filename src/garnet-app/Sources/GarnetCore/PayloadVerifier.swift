import Foundation
import CryptoKit
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif
#if canImport(Security)
import Security
#endif

public struct VerifiedPayloadInfo: Codable, Equatable, Sendable {
    public let payloadPath: String
    public let fileCount: Int
    public let defaultLayoutId: String
    public let defaultShortId: String
    public let targetSilicon: String
    public let targetPCIIDs: String
    public let releaseMode: String
    public let garnetVersion: String
    public let accelVersion: String
    public let pcibarCompatVersion: String
    public let trustAnchorEnabled: Bool
    public let trustAnchorID: String?
    public let trustAnchorSKID: String?
    public let amfiAnchorBundled: Bool
    public let recoverEFIPresent: Bool
    public let vaDriverBundled: Bool
    public let pinnedSignerVerified: Bool

    public init(
        payloadPath: String,
        fileCount: Int,
        defaultLayoutId: String,
        defaultShortId: String,
        targetSilicon: String,
        targetPCIIDs: String,
        releaseMode: String,
        garnetVersion: String,
        accelVersion: String,
        pcibarCompatVersion: String,
        trustAnchorEnabled: Bool,
        trustAnchorID: String?,
        trustAnchorSKID: String?,
        amfiAnchorBundled: Bool,
        recoverEFIPresent: Bool,
        vaDriverBundled: Bool = false,
        pinnedSignerVerified: Bool = false
    ) {
        self.payloadPath = payloadPath
        self.fileCount = fileCount
        self.defaultLayoutId = defaultLayoutId
        self.defaultShortId = defaultShortId
        self.targetSilicon = targetSilicon
        self.targetPCIIDs = targetPCIIDs
        self.releaseMode = releaseMode
        self.garnetVersion = garnetVersion
        self.accelVersion = accelVersion
        self.pcibarCompatVersion = pcibarCompatVersion
        self.trustAnchorEnabled = trustAnchorEnabled
        self.trustAnchorID = trustAnchorID
        self.trustAnchorSKID = trustAnchorSKID
        self.amfiAnchorBundled = amfiAnchorBundled
        self.recoverEFIPresent = recoverEFIPresent
        self.vaDriverBundled = vaDriverBundled
        self.pinnedSignerVerified = pinnedSignerVerified
    }
}

public enum PayloadVerifyError: Error, CustomStringConvertible {
    case failed(String)

    public var description: String {
        switch self {
        case .failed(let msg): return msg
        }
    }
}

public enum PayloadVerifier {
    public static func sha256Hex(fileURL: URL) throws -> String {
        guard let fh = FileHandle(forReadingAtPath: fileURL.path) else {
            throw PayloadVerifyError.failed("Cannot open file for SHA-256: \(fileURL.path)")
        }
        defer { try? fh.close() }
        var hasher = SHA256()
        while true {
            let chunk = try fh.read(upToCount: 1024 * 1024) ?? Data()
            if chunk.isEmpty { break }
            hasher.update(data: chunk)
        }
        return hasher.finalize().map { String(format: "%02x", $0) }.joined()
    }

    public static func parseKVFile(at url: URL) throws -> [String: String] {
        let text = try String(contentsOf: url, encoding: .utf8)
        var result: [String: String] = [:]
        for line in text.components(separatedBy: .newlines) {
            if line.isEmpty || line.hasPrefix("#") || !line.contains("=") { continue }
            let parts = line.split(separator: "=", maxSplits: 1, omittingEmptySubsequences: false)
            if parts.count == 2 {
                result[String(parts[0])] = String(parts[1])
            }
        }
        return result
    }

    public static let recoverEFISignatureRelPath = "optional/GarnetRecover.efi.p7s"

    public static func verify(
        payloadURL: URL,
        runner: CommandRunning,
        verifyCodeSignatures: Bool = true,
        expectedRootAnchor: GarnetPinnedRootAnchor? = GarnetBuildTrustAnchor.pinnedRoot,
        allowUntrustedPayload: Bool = false,
        signerChainVerifier: ((URL, GarnetPinnedRootAnchor) throws -> Void)? = nil,
        recoverEFISignerVerifier: ((URL, URL, GarnetPinnedRootAnchor) throws -> Void)? = nil
    ) throws -> VerifiedPayloadInfo {
        let effectiveAnchor: GarnetPinnedRootAnchor? = allowUntrustedPayload ? nil : expectedRootAnchor
        if let anchor = effectiveAnchor, !anchor.isWellFormed {
            throw PayloadVerifyError.failed("Pinned Root CA anchor metadata is malformed")
        }
        let root = payloadURL.standardizedFileURL.resolvingSymlinksInPath()
        let fm = FileManager.default
        var isDir: ObjCBool = false
        guard fm.fileExists(atPath: root.path, isDirectory: &isDir), isDir.boolValue else {
            throw PayloadVerifyError.failed("Payload directory not found: \(payloadURL.path)")
        }

        // 1. Enumerate every file strictly via relative paths and forbid any symlinks anywhere inside payload.
        var actualFiles: Set<String> = []
        guard let enumr = fm.enumerator(atPath: root.path) else {
            throw PayloadVerifyError.failed("Cannot traverse payload directory")
        }
        while let rel = enumr.nextObject() as? String {
            let itemURL = root.appendingPathComponent(rel)
            var st = stat()
            guard lstat(itemURL.path, &st) == 0 else {
                throw PayloadVerifyError.failed("Cannot stat payload item: \(rel)")
            }
            let ftype = st.st_mode & S_IFMT
            if ftype == S_IFLNK {
                throw PayloadVerifyError.failed("Refusing symlink inside payload: \(itemURL.path)")
            }
            if ftype == S_IFREG {
                actualFiles.insert(rel)
            }
        }
        let resolvedPrefix = root.path.hasSuffix("/") ? root.path : root.path + "/"

        // 2. Verify SHA256SUMS covers 100% of files with zero extra/missing/mismatched files.
        let sumsURL = root.appendingPathComponent("SHA256SUMS")
        guard actualFiles.contains("SHA256SUMS") else {
            throw PayloadVerifyError.failed("Missing SHA256SUMS in payload")
        }
        let sumsText = try String(contentsOf: sumsURL, encoding: .utf8)
        var verifiedCount = 0
        var coveredFiles: Set<String> = []

        for rawLine in sumsText.components(separatedBy: .newlines) {
            if rawLine.isEmpty { continue }
            guard let sep = rawLine.range(of: "  ./") else {
                throw PayloadVerifyError.failed("Malformed SHA256SUMS line: \(rawLine)")
            }
            let expectedHex = String(rawLine[..<sep.lowerBound])
            let relPath = String(rawLine[sep.upperBound...])
            guard expectedHex.count == 64,
                  !relPath.isEmpty,
                  !relPath.hasPrefix("/"),
                  !relPath.contains("\\"),
                  !relPath.split(separator: "/").contains(".."),
                  relPath != "SHA256SUMS",
                  !coveredFiles.contains(relPath) else {
                throw PayloadVerifyError.failed("Invalid or duplicate SHA256SUMS entry: \(rawLine)")
            }
            let targetURL = root.appendingPathComponent(relPath).standardizedFileURL
            guard targetURL.path.hasPrefix(resolvedPrefix), actualFiles.contains(relPath) else {
                throw PayloadVerifyError.failed("SHA256SUMS references missing file: \(relPath)")
            }
            let actualHex = try sha256Hex(fileURL: targetURL)
            guard actualHex == expectedHex else {
                throw PayloadVerifyError.failed("SHA-256 mismatch for \(relPath): expected \(expectedHex), got \(actualHex)")
            }
            coveredFiles.insert(relPath)
            verifiedCount += 1
        }

        let expectedSet = actualFiles.subtracting(["SHA256SUMS"])
        if coveredFiles != expectedSet {
            let uncovered = expectedSet.subtracting(coveredFiles).sorted().prefix(5).joined(separator: ", ")
            throw PayloadVerifyError.failed("Payload files not covered by SHA256SUMS: \(uncovered)")
        }

        // 3. Verify MANIFEST.txt release contract.
        let manifestURL = root.appendingPathComponent("MANIFEST.txt")
        guard coveredFiles.contains("MANIFEST.txt") else {
            throw PayloadVerifyError.failed("Missing MANIFEST.txt in payload")
        }
        let manifest = try parseKVFile(at: manifestURL)
        let supportedTargets = [
            "navi44": "1002:7590",
            "navi48": "1002:7550,1002:7551",
            "rdna4": "1002:7590,1002:7550,1002:7551"
        ]
        guard manifest["FORMAT"] == "garnet-delivery-v1",
              manifest["RELEASE_MODE"] == "1",
              let targetSilicon = manifest["TARGET_SILICON"],
              let expectedPCIIDs = supportedTargets[targetSilicon],
              manifest["TARGET_PCI_IDS"] == expectedPCIIDs,
              manifest["CHIPS"] == (targetSilicon == "rdna4" ? "navi48 navi44" : targetSilicon),
              manifest["AMD_FIRMWARE_LICENSE"] == "LICENSE.amdgpu",
              manifest["GARNET_BUNDLE_ID"] == "org.garnet.driver",
              (manifest["HDAU_BUNDLE_ID"] == nil || manifest["HDAU_BUNDLE_ID"] == SystemDiskInstaller.hdauBundleID),
              manifest["ACCEL_BUNDLE_ID"] == "org.garnet.accel",
              manifest["PCIBARCOMPAT_BUNDLE_ID"] == "org.garnet.pcibarcompat",
              let lid = manifest["DEFAULT_LAYOUT_ID"], lid.count == 64 else {
            throw PayloadVerifyError.failed("MANIFEST.txt failed release contract validation")
        }

        // 4. Verify required files & variants index.
        let requiredRel = [
            "LICENSE.amdgpu",
            "default-app-denylist.txt",
            "Garnet.kext/Contents/Info.plist",
            "GarnetHDAU.kext/Contents/Info.plist",
            "GarnetHDAU.kext/Contents/MacOS/GarnetHDAU",
            "optional/GarnetPCIBarCompat.kext/Contents/Info.plist",
            "optional/vulkan/radeon_icd.x86_64.json",
            "optional/vulkan/radv-app.sh",
            "GarnetMetal.bundle.tar",
            "variants/index.json",
            "layout-fingerprint.json",
            "recover-uninstall.sh",
            "deploy-common.sh",
            "garnettest",
            "native-bundle-check",
            "mtlprobe-direct",
            "com.garnet.recovery.plist"
        ]
        for rel in requiredRel where !coveredFiles.contains(rel) {
            throw PayloadVerifyError.failed("Required release payload item missing: \(rel)")
        }
        try verifyHDAUKextPlist(at: root.appendingPathComponent("GarnetHDAU.kext/Contents/Info.plist"))
        let licenseData = try Data(contentsOf: root.appendingPathComponent("LICENSE.amdgpu"))
        if licenseData.isEmpty {
            throw PayloadVerifyError.failed("LICENSE.amdgpu must not be empty")
        }

        let bootKCFilesPresent = coveredFiles.contains(where: { $0.hasPrefix("optional/bootkc/") })
        let bootKCBundles: [(name: String, bundleID: String, executable: String)] = [
            ("Garnet.kext", SystemDiskInstaller.garnetBundleID, "Garnet"),
            ("GarnetHDAU.kext", SystemDiskInstaller.hdauBundleID, "GarnetHDAU"),
            ("GarnetAccel.kext", SystemDiskInstaller.accelBundleID, "GarnetAccel")
        ]
        if bootKCFilesPresent {
            for item in bootKCBundles {
                let plistRel = "optional/bootkc/\(item.name)/Contents/Info.plist"
                let execRel = "optional/bootkc/\(item.name)/Contents/MacOS/\(item.executable)"
                guard coveredFiles.contains(plistRel), coveredFiles.contains(execRel) else {
                    throw PayloadVerifyError.failed("optional/bootkc missing required bundle files for \(item.name)")
                }
                do {
                    try OpenCoreValidator.verifyBootKCLateBindKext(
                        at: root.appendingPathComponent("optional/bootkc/\(item.name)"),
                        expectedBundleID: item.bundleID,
                        expectedExecutable: item.executable
                    )
                } catch {
                    throw PayloadVerifyError.failed("BootKC payload verification failed for \(item.name): \(error)")
                }
            }
        }

        let recoverEFIRel = "optional/GarnetRecover.efi"
        let recoverEFIPresent = coveredFiles.contains(recoverEFIRel)
        if recoverEFIPresent {
            try verifyPE32PlusEFI(at: root.appendingPathComponent(recoverEFIRel))
        }

        let trustAnchorFlag = manifest["TRUST_ANCHOR_ENABLED"] ?? "0"
        let trustAnchorEnabled: Bool
        var trustAnchorID: String?
        var trustAnchorSKID: String?
        var amfiAnchorBundled = false
        let injectorRel = "optional/GarnetAnchorInjector.kext/Contents/Info.plist"
        if trustAnchorFlag == "1" {
            trustAnchorEnabled = true
            guard coveredFiles.contains(injectorRel) else {
                throw PayloadVerifyError.failed("TRUST_ANCHOR_ENABLED=1 requires \(injectorRel)")
            }
            let expectedAnchorID = manifest["TRUST_ANCHOR_ID"] ?? ""
            let expectedSKID = manifest["TRUST_ANCHOR_SKID"] ?? ""
            let requiredAnchorID = effectiveAnchor?.anchorID ?? "org.garnet.code-signing"
            guard expectedAnchorID == requiredAnchorID, expectedSKID.count == 40 else {
                throw PayloadVerifyError.failed("MANIFEST.txt has invalid TRUST_ANCHOR_ID or TRUST_ANCHOR_SKID")
            }
            try verifyAnchorInjectorPlist(
                at: root.appendingPathComponent(injectorRel),
                expectedAnchorID: expectedAnchorID,
                expectedSKIDHex: expectedSKID,
                expectedRootAnchor: effectiveAnchor
            )
            trustAnchorID = expectedAnchorID
            trustAnchorSKID = expectedSKID
            if manifest["AMFIANCHOR_BUNDLED"] == "1" {
                let amfiPlistRel = "optional/AMFIAnchor.kext/Contents/Info.plist"
                guard coveredFiles.contains(amfiPlistRel) else {
                    throw PayloadVerifyError.failed("AMFIANCHOR_BUNDLED=1 requires \(amfiPlistRel)")
                }
                try verifyAMFIAnchorBundle(at: root.appendingPathComponent("optional/AMFIAnchor.kext"))
                amfiAnchorBundled = true
            }
        } else if trustAnchorFlag == "0" {
            if let pinned = effectiveAnchor {
                throw PayloadVerifyError.failed(
                    "Refusing untrusted payload (TRUST_ANCHOR_ENABLED=0): this build pins Root CA SKID \(pinned.rootSKIDHex); pass --allow-untrusted-payload to override"
                )
            }
            trustAnchorEnabled = false
            if coveredFiles.contains(injectorRel) {
                throw PayloadVerifyError.failed("Unexpected \(injectorRel) when TRUST_ANCHOR_ENABLED=0")
            }
        } else {
            throw PayloadVerifyError.failed("Invalid TRUST_ANCHOR_ENABLED value: '\(trustAnchorFlag)'")
        }

        let vaPrefix = GarnetPaths.vaDriverPayloadRelPath + "/"
        let vaFiles = coveredFiles.filter { $0.hasPrefix(vaPrefix) }
        let vaDriverFlag = manifest["VA_GVA_BUNDLED"]
        let vaDriverBundled: Bool
        if vaDriverFlag == "1" {
            guard !vaFiles.isEmpty else {
                throw PayloadVerifyError.failed("VA_GVA_BUNDLED=1 requires \(GarnetPaths.vaDriverPayloadRelPath)")
            }
            try verifyVADriverPayload(
                root: root,
                vaFiles: vaFiles,
                manifest: manifest
            )
            vaDriverBundled = true
        } else if vaDriverFlag == "0" {
            if !vaFiles.isEmpty {
                throw PayloadVerifyError.failed("Unexpected \(GarnetPaths.vaDriverPayloadRelPath) when VA_GVA_BUNDLED=0")
            }
            vaDriverBundled = false
        } else if vaDriverFlag == nil {
            if !vaFiles.isEmpty {
                try verifyVADriverPayload(
                    root: root,
                    vaFiles: vaFiles,
                    manifest: manifest
                )
                vaDriverBundled = true
            } else {
                vaDriverBundled = false
            }
        } else {
            throw PayloadVerifyError.failed("Invalid VA_GVA_BUNDLED value: '\(vaDriverFlag ?? "")'")
        }

        let idxData = try Data(contentsOf: root.appendingPathComponent("variants/index.json"))
        let index = try JSONDecoder().decode(VariantsIndex.self, from: idxData)
        let bootkcGarnetPlistRel = "optional/bootkc/Garnet.kext/Contents/Info.plist"
        if coveredFiles.contains(bootkcGarnetPlistRel) {
            try verifyBootKCFirmwareContract(
                garnetPlistURL: root.appendingPathComponent(bootkcGarnetPlistRel),
                coveredFiles: coveredFiles
            )
        }
        guard index.schema == "garnet-accel-variants-v2", index.defaultVariant == lid, !index.variants.isEmpty else {
            throw PayloadVerifyError.failed("variants/index.json schema or defaultVariant mismatch")
        }
        for variant in index.variants {
            guard variant.metalAbi == 4 else {
                throw PayloadVerifyError.failed("Variant \(variant.shortId) has unsupported metalAbi \(variant.metalAbi) (expected 4)")
            }
            let accelPlistURL = root.appendingPathComponent(variant.accelBundleRelPath).appendingPathComponent("Contents/Info.plist")
            try verifyAccelPCIProviderPlist(at: accelPlistURL, shortId: variant.shortId)
        }

        // 5. Strict code signature & pinned Root CA signer-chain verification across all signed payload targets.
        if verifyCodeSignatures {
            var bundlesToCheck: [URL] = [
                root.appendingPathComponent("Garnet.kext"),
                root.appendingPathComponent("GarnetHDAU.kext"),
                root.appendingPathComponent("optional/GarnetPCIBarCompat.kext")
            ]
            if bootKCFilesPresent {
                for item in bootKCBundles {
                    bundlesToCheck.append(root.appendingPathComponent("optional/bootkc/\(item.name)"))
                }
            }
            if coveredFiles.contains("optional/SMCGarnetGPU.kext/Contents/Info.plist") {
                bundlesToCheck.append(root.appendingPathComponent("optional/SMCGarnetGPU.kext"))
            }
            if amfiAnchorBundled {
                bundlesToCheck.append(root.appendingPathComponent("optional/AMFIAnchor.kext"))
            }
            for variant in index.variants {
                bundlesToCheck.append(root.appendingPathComponent(variant.accelBundleRelPath))
            }
            if vaDriverBundled {
                bundlesToCheck.append(root.appendingPathComponent(GarnetPaths.vaDriverPayloadRelPath))
            }
            if coveredFiles.contains("\(GarnetPaths.displayAudioPayloadRelPath)/Contents/Info.plist") {
                bundlesToCheck.append(root.appendingPathComponent(GarnetPaths.displayAudioPayloadRelPath))
            }
            if coveredFiles.contains("optional/GarnetVideoDecoder.appex/Contents/Info.plist") {
                bundlesToCheck.append(root.appendingPathComponent("optional/GarnetVideoDecoder.appex"))
            }
            if coveredFiles.contains("\(GarnetPaths.zinkGLPayloadRelPath)/Contents/Info.plist") {
                bundlesToCheck.append(root.appendingPathComponent(GarnetPaths.zinkGLPayloadRelPath))
            }

            var binariesToCheck: [URL] = [
                root.appendingPathComponent("garnettest"),
                root.appendingPathComponent("native-bundle-check"),
                root.appendingPathComponent("mtlprobe-direct")
            ]
            for optionalBinary in [
                "garnetctl",
                "coreml-check",
                "garnet-shader-prewarm",
                "optional/gl/garnet-gl-test",
                "optional/opencl/libgarnetopencl.dylib",
                "optional/opencl/clspv",
                "optional/afmf/libgarnet_afmf_layer.dylib",
                "optional/vulkan/libvulkan_radeon.dylib",
                "optional/vulkan/libvulkan.1.dylib",
                "optional/vulkan/garnet-mvk-bridge/libMoltenVK.dylib"
            ] {
                if coveredFiles.contains(optionalBinary) {
                    binariesToCheck.append(root.appendingPathComponent(optionalBinary))
                }
            }
            let glDylibs = coveredFiles
                .filter { rel in
                    guard rel.hasPrefix("optional/gl/"), rel.hasSuffix(".dylib") else { return false }
                    let tail = rel.dropFirst("optional/gl/".count)
                    return !tail.contains("/")
                }
                .sorted()
            for glDylib in glDylibs {
                binariesToCheck.append(root.appendingPathComponent(glDylib))
            }

            for bundleURL in bundlesToCheck {
                try verifySignedBundle(
                    at: bundleURL,
                    runner: runner,
                    expectedRootAnchor: effectiveAnchor,
                    signerChainVerifier: signerChainVerifier
                )
            }
            for binURL in binariesToCheck {
                try verifySignedBinary(
                    at: binURL,
                    runner: runner,
                    expectedRootAnchor: effectiveAnchor,
                    signerChainVerifier: signerChainVerifier
                )
            }
            if recoverEFIPresent, let anchor = effectiveAnchor {
                try verifyRecoverEFISignature(
                    at: root.appendingPathComponent(recoverEFIRel),
                    signatureURL: root.appendingPathComponent(recoverEFISignatureRelPath),
                    expectedRootAnchor: anchor,
                    detachedSignerVerifier: recoverEFISignerVerifier
                )
            }
        }

        return VerifiedPayloadInfo(
            payloadPath: root.path,
            fileCount: verifiedCount,
            defaultLayoutId: lid,
            defaultShortId: String(lid.prefix(16)),
            targetSilicon: targetSilicon,
            targetPCIIDs: expectedPCIIDs,
            releaseMode: "1",
            garnetVersion: manifest["GARNET_VERSION"] ?? "?",
            accelVersion: manifest["ACCEL_VERSION"] ?? "?",
            pcibarCompatVersion: manifest["PCIBARCOMPAT_VERSION"] ?? "?",
            trustAnchorEnabled: trustAnchorEnabled,
            trustAnchorID: trustAnchorID,
            trustAnchorSKID: trustAnchorSKID,
            amfiAnchorBundled: amfiAnchorBundled,
            recoverEFIPresent: recoverEFIPresent,
            vaDriverBundled: vaDriverBundled,
            pinnedSignerVerified: verifyCodeSignatures && effectiveAnchor != nil
        )
    }

    public static func verifySignedBundle(
        at bundleURL: URL,
        runner: CommandRunning,
        expectedRootAnchor: GarnetPinnedRootAnchor? = GarnetBuildTrustAnchor.pinnedRoot,
        signerChainVerifier: ((URL, GarnetPinnedRootAnchor) throws -> Void)? = nil
    ) throws {
        let cs = runner.run("/usr/bin/codesign", ["--verify", "--deep", "--strict", bundleURL.path])
        if cs.exitCode != 0 {
            throw PayloadVerifyError.failed("Code signature verification failed for \(bundleURL.path): \(cs.stderr)")
        }
        guard let anchor = expectedRootAnchor else { return }
        if let custom = signerChainVerifier {
            try custom(bundleURL, anchor)
        } else {
            try verifyPinnedSignerChain(at: bundleURL, expectedRootAnchor: anchor)
        }
        for dylibURL in try enumerateBundleInnerDylibs(in: bundleURL) {
            let dylibCS = runner.run("/usr/bin/codesign", ["--verify", "--strict", dylibURL.path])
            if dylibCS.exitCode != 0 {
                throw PayloadVerifyError.failed("Inner bundle dylib code signature failed for \(dylibURL.path): \(dylibCS.stderr)")
            }
            if let custom = signerChainVerifier {
                try custom(dylibURL, anchor)
            } else {
                try verifyPinnedSignerChain(at: dylibURL, expectedRootAnchor: anchor)
            }
        }
    }

    public static func verifySignedBinary(
        at binaryURL: URL,
        runner: CommandRunning,
        expectedRootAnchor: GarnetPinnedRootAnchor? = GarnetBuildTrustAnchor.pinnedRoot,
        signerChainVerifier: ((URL, GarnetPinnedRootAnchor) throws -> Void)? = nil
    ) throws {
        let cs = runner.run("/usr/bin/codesign", ["--verify", "--strict", binaryURL.path])
        if cs.exitCode != 0 {
            throw PayloadVerifyError.failed("Code signature verification failed for \(binaryURL.path): \(cs.stderr)")
        }
        guard let anchor = expectedRootAnchor else { return }
        if let custom = signerChainVerifier {
            try custom(binaryURL, anchor)
        } else {
            try verifyPinnedSignerChain(at: binaryURL, expectedRootAnchor: anchor)
        }
    }

    public static func enumerateBundleInnerDylibs(in bundleURL: URL) throws -> [URL] {
        let fm = FileManager.default
        let contentsURL = bundleURL.appendingPathComponent("Contents")
        try rejectSymlink(at: bundleURL)
        try rejectSymlink(at: contentsURL)

        let searchDirs: [(rel: String, maxDepth: Int)] = [
            ("Contents/MacOS", 1),
            ("Contents/Resources", 2),
            ("Contents/Frameworks", 2)
        ]
        var dylibs: [URL] = []
        for entry in searchDirs {
            let dirURL = bundleURL.appendingPathComponent(entry.rel)
            var dirSt = stat()
            guard lstat(dirURL.path, &dirSt) == 0 else { continue }
            if (dirSt.st_mode & S_IFMT) == S_IFLNK {
                throw PayloadVerifyError.failed("Refusing symlink directory inside bundle: \(dirURL.path)")
            }
            guard (dirSt.st_mode & S_IFMT) == S_IFDIR else { continue }
            guard let enumr = fm.enumerator(atPath: dirURL.path) else {
                throw PayloadVerifyError.failed("Cannot traverse bundle directory: \(dirURL.path)")
            }
            while let rel = enumr.nextObject() as? String {
                let components = rel.split(separator: "/")
                if components.count > entry.maxDepth {
                    enumr.skipDescendants()
                    continue
                }
                let childURL = dirURL.appendingPathComponent(rel)
                var st = stat()
                guard lstat(childURL.path, &st) == 0 else {
                    throw PayloadVerifyError.failed("Cannot stat bundle item: \(childURL.path)")
                }
                let ftype = st.st_mode & S_IFMT
                if ftype == S_IFLNK {
                    throw PayloadVerifyError.failed("Refusing symlink inside bundle: \(childURL.path)")
                }
                if ftype == S_IFREG && childURL.pathExtension == "dylib" {
                    dylibs.append(childURL)
                }
            }
        }
        return dylibs.sorted { $0.path < $1.path }
    }

    public static func verifyPinnedSignerChain(
        at targetURL: URL,
        expectedRootAnchor: GarnetPinnedRootAnchor
    ) throws {
        try rejectSymlink(at: targetURL)
        #if canImport(Security)
        var staticCode: SecStaticCode?
        let createStatus = SecStaticCodeCreateWithPath(targetURL as CFURL, SecCSFlags(), &staticCode)
        guard createStatus == errSecSuccess, let code = staticCode else {
            throw PayloadVerifyError.failed(
                "SecStaticCodeCreateWithPath failed for \(targetURL.path) (OSStatus \(createStatus))"
            )
        }
        var infoCF: CFDictionary?
        let infoFlags = SecCSFlags(rawValue: UInt32(kSecCSSigningInformation))
        let copyStatus = SecCodeCopySigningInformation(code, infoFlags, &infoCF)
        guard copyStatus == errSecSuccess, let dict = infoCF as? [String: Any] else {
            throw PayloadVerifyError.failed(
                "SecCodeCopySigningInformation failed for \(targetURL.path) (OSStatus \(copyStatus))"
            )
        }
        let isSigned = (dict[kSecCodeInfoIdentifier as String] != nil)
        let flagsNum = (dict[kSecCodeInfoFlags as String] as? NSNumber)?.uint32Value ?? 0
        let isAdHoc = (flagsNum & 0x0002) != 0 // kSecCodeSignatureAdhoc
        let certsDER: [Data] = (dict[kSecCodeInfoCertificates as String] as? [SecCertificate])?.map {
            SecCertificateCopyData($0) as Data
        } ?? []
        try verifyCertificateChain(
            certsDER,
            isSigned: isSigned,
            isAdHoc: isAdHoc,
            targetLabel: targetURL.path,
            expectedRootAnchor: expectedRootAnchor
        )
        #else
        throw PayloadVerifyError.failed(
            "Security.framework is unavailable on this platform to verify signer chain for \(targetURL.path)"
        )
        #endif
    }

    /// Cryptographically validates a leaf-to-root DER certificate chain against a single
    /// pinned Root CA anchor (offline-safe, compatible with `rcodesign --timestamp-url none`).
    public static func verifyCertificateChain(
        _ certsDER: [Data],
        isSigned: Bool,
        isAdHoc: Bool,
        targetLabel: String,
        expectedRootAnchor: GarnetPinnedRootAnchor
    ) throws {
        guard expectedRootAnchor.isWellFormed else {
            throw PayloadVerifyError.failed("Pinned Root CA anchor metadata is malformed")
        }
        guard isSigned else {
            throw PayloadVerifyError.failed("Refusing unsigned payload target: \(targetLabel)")
        }
        guard !isAdHoc else {
            throw PayloadVerifyError.failed(
                "Refusing ad-hoc signature on \(targetLabel) (expected Root CA SKID \(expectedRootAnchor.rootSKIDHex))"
            )
        }
        guard !certsDER.isEmpty else {
            throw PayloadVerifyError.failed("Missing embedded certificate chain on \(targetLabel)")
        }
        guard let pinnedFields = X509CertificateDERInspector.inspect(expectedRootAnchor.rootCertDER),
              pinnedFields.spkiDER == expectedRootAnchor.rootSPKIDER,
              pinnedFields.skidHex == expectedRootAnchor.rootSKIDHex else {
            throw PayloadVerifyError.failed("Pinned Root CA DER does not match its SPKI/SKID metadata")
        }
        guard let leafFields = X509CertificateDERInspector.inspect(certsDER[0]),
              leafFields.hasCodeSigningEKU else {
            throw PayloadVerifyError.failed(
                "Leaf signing certificate on \(targetLabel) is missing Code Signing EKU (1.3.6.1.5.5.7.3.3)"
            )
        }

        #if canImport(Security)
        guard let pinnedRootCert = SecCertificateCreateWithData(nil, expectedRootAnchor.rootCertDER as CFData) else {
            throw PayloadVerifyError.failed("Cannot decode pinned Root CA DER certificate")
        }
        var secCerts: [SecCertificate] = []
        secCerts.reserveCapacity(certsDER.count)
        for (idx, der) in certsDER.enumerated() {
            guard let cert = SecCertificateCreateWithData(nil, der as CFData) else {
                throw PayloadVerifyError.failed("Malformed X.509 certificate at index \(idx) on \(targetLabel)")
            }
            secCerts.append(cert)
        }

        // Basic X.509 + pinned-anchor-only + offline-only avoids RFC 3161 timestamp failures
        // with `rcodesign --timestamp-url none` while enforcing full cryptographic chain validation,
        // BasicConstraints, KeyUsage, and Code Signing EKU (verified above).
        let policy = SecPolicyCreateBasicX509()
        var trust: SecTrust?
        let trustStatus = SecTrustCreateWithCertificates(secCerts as CFArray, policy, &trust)
        guard trustStatus == errSecSuccess, let trustRef = trust else {
            throw PayloadVerifyError.failed(
                "SecTrustCreateWithCertificates failed for \(targetLabel) (OSStatus \(trustStatus))"
            )
        }
        let anchorStatus = SecTrustSetAnchorCertificates(trustRef, [pinnedRootCert] as CFArray)
        guard anchorStatus == errSecSuccess else {
            throw PayloadVerifyError.failed(
                "SecTrustSetAnchorCertificates failed for \(targetLabel) (OSStatus \(anchorStatus))"
            )
        }
        let onlyStatus = SecTrustSetAnchorCertificatesOnly(trustRef, true)
        guard onlyStatus == errSecSuccess else {
            throw PayloadVerifyError.failed(
                "SecTrustSetAnchorCertificatesOnly failed for \(targetLabel) (OSStatus \(onlyStatus))"
            )
        }
        let netStatus = SecTrustSetNetworkFetchAllowed(trustRef, false)
        guard netStatus == errSecSuccess else {
            throw PayloadVerifyError.failed(
                "SecTrustSetNetworkFetchAllowed failed for \(targetLabel) (OSStatus \(netStatus))"
            )
        }

        var evalError: CFError?
        let trusted = SecTrustEvaluateWithError(trustRef, &evalError)
        guard trusted else {
            let detail = evalError.map { ($0 as Error).localizedDescription } ?? "SecTrust evaluation rejected chain"
            throw PayloadVerifyError.failed("Signer chain untrusted for \(targetLabel): \(detail)")
        }

        guard let evaluatedChain = SecTrustCopyCertificateChain(trustRef) as? [SecCertificate],
              let evaluatedRoot = evaluatedChain.last else {
            throw PayloadVerifyError.failed("Evaluated certificate chain is empty for \(targetLabel)")
        }
        let evaluatedRootDER = SecCertificateCopyData(evaluatedRoot) as Data
        let evaluatedRootSHA256 = GarnetPinnedRootAnchor.sha256Hex(evaluatedRootDER)
        guard evaluatedRootDER == expectedRootAnchor.rootCertDER,
              evaluatedRootSHA256 == expectedRootAnchor.rootCertDERSHA256Hex else {
            throw PayloadVerifyError.failed(
                "Signer root CA mismatch on \(targetLabel): expected DER SHA-256 \(expectedRootAnchor.rootCertDERSHA256Hex), got \(evaluatedRootSHA256)"
            )
        }
        guard let rootFields = X509CertificateDERInspector.inspect(evaluatedRootDER),
              rootFields.spkiDER == expectedRootAnchor.rootSPKIDER,
              GarnetPinnedRootAnchor.sha256Hex(rootFields.spkiDER) == expectedRootAnchor.rootSPKISHA256Hex,
              rootFields.skidHex == expectedRootAnchor.rootSKIDHex else {
            throw PayloadVerifyError.failed("Evaluated root CA SPKI/SKID mismatch on \(targetLabel)")
        }
        #else
        throw PayloadVerifyError.failed(
            "Security.framework is unavailable on this platform to evaluate signer chain for \(targetLabel)"
        )
        #endif
    }

    private static func rejectSymlink(at url: URL) throws {
        var st = stat()
        if lstat(url.path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFLNK {
            throw PayloadVerifyError.failed("Refusing symlink target: \(url.path)")
        }
    }

    public static func verifyVADriverBundle(at bundleURL: URL) throws {
        var rootSt = stat()
        guard lstat(bundleURL.path, &rootSt) == 0 else {
            throw PayloadVerifyError.failed("Missing \(GarnetPaths.vaDriverBundleName) at \(bundleURL.path)")
        }
        guard (rootSt.st_mode & S_IFMT) != S_IFLNK else {
            throw PayloadVerifyError.failed("Refusing symlink for \(GarnetPaths.vaDriverBundleName) at \(bundleURL.path)")
        }
        guard (rootSt.st_mode & S_IFMT) == S_IFDIR else {
            throw PayloadVerifyError.failed("\(GarnetPaths.vaDriverBundleName) is not a directory: \(bundleURL.path)")
        }
        let plistURL = bundleURL.appendingPathComponent("Contents/Info.plist")
        let exeURL = bundleURL.appendingPathComponent("Contents/MacOS/\(GarnetPaths.vaDriverExecutableName)")
        let fm = FileManager.default
        guard fm.fileExists(atPath: plistURL.path), fm.fileExists(atPath: exeURL.path) else {
            throw PayloadVerifyError.failed("\(GarnetPaths.vaDriverBundleName) missing Contents/Info.plist or Contents/MacOS/\(GarnetPaths.vaDriverExecutableName)")
        }
        let data = try Data(contentsOf: plistURL)
        let obj = try PropertyListSerialization.propertyList(from: data, options: [], format: nil)
        guard let info = obj as? [String: Any],
              (info["CFBundleIdentifier"] as? String) == GarnetPaths.vaDriverBundleID,
              (info["CFBundleExecutable"] as? String) == GarnetPaths.vaDriverExecutableName else {
            throw PayloadVerifyError.failed("Invalid \(GarnetPaths.vaDriverBundleName) Info.plist identity")
        }
        if let enumr = fm.enumerator(atPath: bundleURL.path) {
            while let rel = enumr.nextObject() as? String {
                let itemURL = bundleURL.appendingPathComponent(rel)
                var st = stat()
                guard lstat(itemURL.path, &st) == 0 else {
                    throw PayloadVerifyError.failed("Cannot stat \(GarnetPaths.vaDriverBundleName) item: \(rel)")
                }
                if (st.st_mode & S_IFMT) == S_IFLNK {
                    throw PayloadVerifyError.failed("Refusing symlink inside \(GarnetPaths.vaDriverBundleName): \(rel)")
                }
                let name = itemURL.lastPathComponent
                if name == "libvulkan_radeon.dylib" || name == "libgarnet_m2vrt.dylib" || name == "libgarnetxlate.dylib" {
                    throw PayloadVerifyError.failed("\(GarnetPaths.vaDriverBundleName) must load shared \(GarnetPaths.sharedRadvDylibPath) instead of bundling duplicate \(rel)")
                }
            }
        }
    }

    private static func verifyVADriverPayload(
        root: URL,
        vaFiles: Set<String>,
        manifest: [String: String]
    ) throws {
        let plistRel = "\(GarnetPaths.vaDriverPayloadRelPath)/Contents/Info.plist"
        let exeRel = "\(GarnetPaths.vaDriverPayloadRelPath)/Contents/MacOS/\(GarnetPaths.vaDriverExecutableName)"
        guard vaFiles.contains(plistRel), vaFiles.contains(exeRel) else {
            throw PayloadVerifyError.failed("\(GarnetPaths.vaDriverPayloadRelPath) missing Info.plist or executable")
        }
        for rel in vaFiles {
            let name = URL(fileURLWithPath: rel).lastPathComponent
            if name == "libvulkan_radeon.dylib" || name == "libgarnet_m2vrt.dylib" || name == "libgarnetxlate.dylib" {
                throw PayloadVerifyError.failed("\(GarnetPaths.vaDriverPayloadRelPath) must not bundle duplicate \(name)")
            }
        }
        let bundleURL = root.appendingPathComponent(GarnetPaths.vaDriverPayloadRelPath)
        try verifyVADriverBundle(at: bundleURL)
        if let expectedID = manifest["VA_GVA_BUNDLE_ID"], expectedID != GarnetPaths.vaDriverBundleID {
            throw PayloadVerifyError.failed("MANIFEST.txt VA_GVA_BUNDLE_ID mismatch: \(expectedID)")
        }
        if let expectedExeSHA = manifest["VA_GVA_EXECUTABLE_SHA256"] {
            let actualExeSHA = try sha256Hex(fileURL: root.appendingPathComponent(exeRel))
            guard actualExeSHA == expectedExeSHA else {
                throw PayloadVerifyError.failed("MANIFEST.txt VA_GVA_EXECUTABLE_SHA256 mismatch")
            }
        }
        if let expectedInfoSHA = manifest["VA_GVA_INFO_SHA256"] {
            let actualInfoSHA = try sha256Hex(fileURL: root.appendingPathComponent(plistRel))
            guard actualInfoSHA == expectedInfoSHA else {
                throw PayloadVerifyError.failed("MANIFEST.txt VA_GVA_INFO_SHA256 mismatch")
            }
        }
    }

    public static func verifySHA256Entry(relativePath: String, in payloadURL: URL) throws {
        guard !relativePath.isEmpty,
              !relativePath.hasPrefix("/"),
              !relativePath.contains("\\"),
              !relativePath.contains("\0"),
              !relativePath.split(separator: "/").contains(".."),
              !relativePath.split(separator: "/").contains(".") else {
            throw PayloadVerifyError.failed("Invalid relative path for SHA-256 verification: \(relativePath)")
        }
        let root = payloadURL.standardizedFileURL.resolvingSymlinksInPath()
        let rootPrefix = root.path.hasSuffix("/") ? root.path : root.path + "/"
        let sumsURL = root.appendingPathComponent("SHA256SUMS")
        try rejectSymlink(at: sumsURL)
        guard FileManager.default.fileExists(atPath: sumsURL.path) else {
            throw PayloadVerifyError.failed("Missing SHA256SUMS in payload: \(root.path)")
        }
        let sumsText = try String(contentsOf: sumsURL, encoding: .utf8)
        var expectedHex: String?
        for rawLine in sumsText.components(separatedBy: .newlines) {
            if rawLine.isEmpty { continue }
            guard let sep = rawLine.range(of: "  ") else {
                throw PayloadVerifyError.failed("Malformed SHA256SUMS line: \(rawLine)")
            }
            let digest = String(rawLine[..<sep.lowerBound]).lowercased()
            var entryPath = String(rawLine[sep.upperBound...])
            if entryPath.hasPrefix("./") {
                entryPath = String(entryPath.dropFirst(2))
            }
            if entryPath == relativePath {
                guard digest.count == 64,
                      digest.utf8.allSatisfy({ ($0 >= 48 && $0 <= 57) || ($0 >= 97 && $0 <= 102) }) else {
                    throw PayloadVerifyError.failed("Invalid SHA-256 digest in SHA256SUMS for \(relativePath)")
                }
                if expectedHex != nil {
                    throw PayloadVerifyError.failed("Duplicate SHA256SUMS entry for \(relativePath)")
                }
                expectedHex = digest
            }
        }
        guard let expected = expectedHex else {
            throw PayloadVerifyError.failed("SHA256SUMS does not cover \(relativePath)")
        }
        var probe = root
        let comps = relativePath.split(separator: "/").map(String.init)
        for (idx, comp) in comps.enumerated() {
            probe.appendPathComponent(comp)
            var st = stat()
            guard lstat(probe.path, &st) == 0 else {
                throw PayloadVerifyError.failed("Missing payload file referenced by SHA256SUMS: \(relativePath)")
            }
            let ftype = st.st_mode & S_IFMT
            if ftype == S_IFLNK {
                throw PayloadVerifyError.failed("Refusing symlink inside payload: \(probe.path)")
            }
            if idx == comps.count - 1 && ftype != S_IFREG {
                throw PayloadVerifyError.failed("Payload entry is not a regular file: \(relativePath)")
            }
        }
        let targetURL = root.appendingPathComponent(relativePath).standardizedFileURL
        guard targetURL.path.hasPrefix(rootPrefix) else {
            throw PayloadVerifyError.failed("SHA256SUMS entry escapes payload root: \(relativePath)")
        }
        let actual = try sha256Hex(fileURL: targetURL)
        guard actual == expected else {
            throw PayloadVerifyError.failed("SHA-256 mismatch for \(relativePath): expected \(expected), got \(actual)")
        }
    }

    public static func verifyAMFIAnchorBundle(at bundleURL: URL) throws {
        var rootSt = stat()
        guard lstat(bundleURL.path, &rootSt) == 0 else {
            throw PayloadVerifyError.failed("Missing AMFIAnchor.kext at \(bundleURL.path)")
        }
        guard (rootSt.st_mode & S_IFMT) != S_IFLNK else {
            throw PayloadVerifyError.failed("Refusing symlink for AMFIAnchor.kext at \(bundleURL.path)")
        }
        guard (rootSt.st_mode & S_IFMT) == S_IFDIR else {
            throw PayloadVerifyError.failed("AMFIAnchor.kext is not a directory: \(bundleURL.path)")
        }
        let plistURL = bundleURL.appendingPathComponent("Contents/Info.plist")
        let exeURL = bundleURL.appendingPathComponent("Contents/MacOS/AMFIAnchor")
        try rejectSymlink(at: bundleURL.appendingPathComponent("Contents"))
        try rejectSymlink(at: plistURL)
        try rejectSymlink(at: bundleURL.appendingPathComponent("Contents/MacOS"))
        try rejectSymlink(at: exeURL)
        var exeSt = stat()
        guard FileManager.default.fileExists(atPath: plistURL.path),
              lstat(exeURL.path, &exeSt) == 0,
              (exeSt.st_mode & S_IFMT) == S_IFREG else {
            throw PayloadVerifyError.failed("AMFIAnchor.kext missing Contents/Info.plist or Contents/MacOS/AMFIAnchor")
        }
        let data = try Data(contentsOf: plistURL)
        let obj = try PropertyListSerialization.propertyList(from: data, options: [], format: nil)
        guard let info = obj as? [String: Any],
              (info["CFBundleIdentifier"] as? String) == "org.b00t0x.AMFIAnchor",
              (info["CFBundleExecutable"] as? String) == "AMFIAnchor",
              let version = info["CFBundleVersion"] as? String, !version.isEmpty else {
            throw PayloadVerifyError.failed("Invalid AMFIAnchor.kext Info.plist identity (expected org.b00t0x.AMFIAnchor / AMFIAnchor)")
        }
        if let enumr = FileManager.default.enumerator(atPath: bundleURL.path) {
            while let rel = enumr.nextObject() as? String {
                var st = stat()
                let itemURL = bundleURL.appendingPathComponent(rel)
                guard lstat(itemURL.path, &st) == 0 else {
                    throw PayloadVerifyError.failed("Cannot stat AMFIAnchor.kext item: \(rel)")
                }
                if (st.st_mode & S_IFMT) == S_IFLNK {
                    throw PayloadVerifyError.failed("Refusing symlink inside AMFIAnchor.kext: \(rel)")
                }
            }
        }
    }

    public static func verifyRecoverEFISignature(
        at efiURL: URL,
        signatureURL: URL,
        expectedRootAnchor: GarnetPinnedRootAnchor,
        detachedSignerVerifier: ((URL, URL, GarnetPinnedRootAnchor) throws -> Void)? = nil
    ) throws {
        guard expectedRootAnchor.isWellFormed else {
            throw PayloadVerifyError.failed("Pinned Root CA anchor metadata is malformed")
        }
        try rejectSymlink(at: efiURL)
        try rejectSymlink(at: signatureURL)
        var sigSt = stat()
        guard lstat(signatureURL.path, &sigSt) == 0,
              (sigSt.st_mode & S_IFMT) == S_IFREG,
              sigSt.st_size > 0 else {
            throw PayloadVerifyError.failed(
                "Missing or empty detached signature for GarnetRecover.efi: \(signatureURL.path)"
            )
        }
        if let custom = detachedSignerVerifier {
            try custom(efiURL, signatureURL, expectedRootAnchor)
            return
        }
        #if canImport(Security)
        let efiData = try Data(contentsOf: efiURL)
        let sigData = try Data(contentsOf: signatureURL)
        var decoderOpt: CMSDecoder?
        let createStatus = CMSDecoderCreate(&decoderOpt)
        guard createStatus == errSecSuccess, let decoder = decoderOpt else {
            throw PayloadVerifyError.failed("CMSDecoderCreate failed (OSStatus \(createStatus))")
        }
        let updateStatus = sigData.withUnsafeBytes { rawBuf -> OSStatus in
            guard let base = rawBuf.baseAddress else { return errSecParam }
            return CMSDecoderUpdateMessage(decoder, base, rawBuf.count)
        }
        guard updateStatus == errSecSuccess else {
            throw PayloadVerifyError.failed("Invalid CMS signature encoding for \(efiURL.path) (OSStatus \(updateStatus))")
        }
        let finalizeStatus = CMSDecoderFinalizeMessage(decoder)
        guard finalizeStatus == errSecSuccess else {
            throw PayloadVerifyError.failed("Failed to finalize CMS signature for \(efiURL.path) (OSStatus \(finalizeStatus))")
        }
        let contentStatus = CMSDecoderSetDetachedContent(decoder, efiData as CFData)
        guard contentStatus == errSecSuccess else {
            throw PayloadVerifyError.failed("Failed to attach GarnetRecover.efi content for CMS verification (OSStatus \(contentStatus))")
        }
        var numSigners = 0
        let countStatus = CMSDecoderGetNumSigners(decoder, &numSigners)
        guard countStatus == errSecSuccess, numSigners == 1 else {
            throw PayloadVerifyError.failed("GarnetRecover.efi CMS signature must have exactly 1 signer (found \(numSigners))")
        }
        var signerStatus: CMSSignerStatus = .unsigned
        var verifyResult: OSStatus = errSecSuccess
        let statusErr = CMSDecoderCopySignerStatus(
            decoder,
            0,
            SecPolicyCreateBasicX509(),
            false,
            &signerStatus,
            nil,
            &verifyResult
        )
        guard statusErr == errSecSuccess, signerStatus == .valid else {
            throw PayloadVerifyError.failed(
                "GarnetRecover.efi detached CMS signature verification failed (status=\(signerStatus.rawValue), os=\(statusErr), verify=\(verifyResult))"
            )
        }
        var leafCertOpt: SecCertificate?
        let leafStatus = CMSDecoderCopySignerCert(decoder, 0, &leafCertOpt)
        guard leafStatus == errSecSuccess, let leafCert = leafCertOpt else {
            throw PayloadVerifyError.failed("GarnetRecover.efi CMS signature missing signer certificate (OSStatus \(leafStatus))")
        }
        let leafDER = SecCertificateCopyData(leafCert) as Data
        var allCertsOpt: CFArray?
        let allStatus = CMSDecoderCopyAllCerts(decoder, &allCertsOpt)
        var chainDER: [Data] = [leafDER]
        if allStatus == errSecSuccess, let allCerts = allCertsOpt as? [SecCertificate] {
            for cert in allCerts {
                let der = SecCertificateCopyData(cert) as Data
                if der != leafDER {
                    chainDER.append(der)
                }
            }
        }
        try verifyCertificateChain(
            chainDER,
            isSigned: true,
            isAdHoc: false,
            targetLabel: efiURL.path,
            expectedRootAnchor: expectedRootAnchor
        )
        #else
        throw PayloadVerifyError.failed(
            "Security.framework is unavailable on this platform to verify GarnetRecover.efi signature at \(signatureURL.path)"
        )
        #endif
    }

    public static func verifyPE32PlusEFI(at url: URL) throws {
        let data = try Data(contentsOf: url)
        guard data.count >= 0x100, data[0] == 0x4D, data[1] == 0x5A else {
            throw PayloadVerifyError.failed("Invalid EFI binary (missing MZ header): \(url.path)")
        }
        let peOff = Int(readUInt32LE(data, offset: 0x3C))
        guard peOff >= 0, peOff + 0x70 <= data.count,
              data[peOff] == 0x50, data[peOff + 1] == 0x45, data[peOff + 2] == 0, data[peOff + 3] == 0 else {
            throw PayloadVerifyError.failed("Invalid EFI binary (missing PE header): \(url.path)")
        }
        let machine = readUInt16LE(data, offset: peOff + 4)
        let optOff = peOff + 24
        let magic = readUInt16LE(data, offset: optOff)
        let subsystem = readUInt16LE(data, offset: optOff + 68)
        guard machine == 0x8664, magic == 0x020B, subsystem == 10 else {
            throw PayloadVerifyError.failed("EFI binary is not x86_64 PE32+ EFI application: \(url.path)")
        }
    }

    private static func verifyBootKCFirmwareContract(
        garnetPlistURL: URL,
        coveredFiles: Set<String>
    ) throws {
        let data = try Data(contentsOf: garnetPlistURL)
        let obj = try PropertyListSerialization.propertyList(from: data, options: [], format: nil)
        let info = obj as? [String: Any]
        let externalFirmware = (info?["GarnetExternalFirmware"] as? Bool) ?? false
        let fwFiles = coveredFiles.filter { $0.hasPrefix("firmware/") }
        if externalFirmware {
            let hasManifest = fwFiles.contains("firmware/manifest.sha256")
            let hasBlob = fwFiles.contains(where: { $0.hasSuffix(".bin") })
            guard hasManifest && hasBlob else {
                throw PayloadVerifyError.failed(
                    "BootKC Garnet.kext has GarnetExternalFirmware=true but payload/firmware/ is missing manifest.sha256 or .bin blobs"
                )
            }
        } else if !fwFiles.isEmpty {
            throw PayloadVerifyError.failed(
                "BootKC Garnet.kext embeds firmware (GarnetExternalFirmware!=true); refusing mixed payload/firmware/ directory"
            )
        }
    }

    private static func verifyHDAUKextPlist(at url: URL) throws {
        let data = try Data(contentsOf: url)
        let obj = try PropertyListSerialization.propertyList(from: data, options: [], format: nil)
        guard let info = obj as? [String: Any],
              (info["CFBundleIdentifier"] as? String) == SystemDiskInstaller.hdauBundleID,
              (info["CFBundleExecutable"] as? String) == "GarnetHDAU" else {
            throw PayloadVerifyError.failed("Invalid GarnetHDAU.kext Info.plist identity (expected \(SystemDiskInstaller.hdauBundleID) / GarnetHDAU)")
        }
        if let libs = info["OSBundleLibraries"] as? [String: Any], libs["as.vit9696.Lilu"] != nil {
            throw PayloadVerifyError.failed("GarnetHDAU.kext must not link as.vit9696.Lilu")
        }
    }

    private static func verifyAccelPCIProviderPlist(at url: URL, shortId: String) throws {
        let data = try Data(contentsOf: url)
        let obj = try PropertyListSerialization.propertyList(from: data, options: [], format: nil)
        guard let info = obj as? [String: Any],
              let pers = info["IOKitPersonalities"] as? [String: Any],
              let accel = pers["GarnetAccelerator"] as? [String: Any],
              (accel["IOProviderClass"] as? String) == "IOPCIDevice" else {
            throw PayloadVerifyError.failed("Variant \(shortId) GarnetAccel.kext GarnetAccelerator IOProviderClass must be IOPCIDevice")
        }
    }

    public static func verifyAnchorInjectorPlist(
        at url: URL,
        expectedAnchorID: String,
        expectedSKIDHex: String,
        expectedRootAnchor: GarnetPinnedRootAnchor? = nil
    ) throws {
        try rejectSymlink(at: url)
        let data = try Data(contentsOf: url)
        if let text = String(data: data, encoding: .utf8), text.uppercased().contains("PRIVATE KEY") {
            throw PayloadVerifyError.failed("Private key material forbidden in \(url.path)")
        }
        let obj = try PropertyListSerialization.propertyList(from: data, options: [], format: nil)
        guard let info = obj as? [String: Any],
              (info["CFBundleIdentifier"] as? String) == "org.garnet.anchor-injector",
              info["CFBundleExecutable"] == nil,
              (info["OSBundleRequired"] as? String) == "Root",
              let libs = info["OSBundleLibraries"] as? [String: Any],
              (libs["org.b00t0x.AMFIAnchor"] as? String) == "0.1.0",
              libs["as.vit9696.Lilu"] == nil,
              let pers = info["IOKitPersonalities"] as? [String: Any],
              let p = pers["org.garnet.anchor-injector"] as? [String: Any],
              (p["CFBundleIdentifier"] as? String) == "org.b00t0x.AMFIAnchor",
              (p["IOClass"] as? String) == "AMFIAnchorProvider",
              let cfg = p["AMFIAnchorConfig"] as? [String: Any],
              (cfg["SchemaVersion"] as? Int) == 1,
              let anchors = cfg["Anchors"] as? [String: Any],
              let entry = anchors[expectedAnchorID] as? [String: Any],
              (entry["Enabled"] as? Bool) != false,
              let spki = entry["SPKI"] as? Data, (64...1024).contains(spki.count),
              let skid = entry["SKID"] as? Data, skid.count == 20, skid.contains(where: { $0 != 0 }) else {
            throw PayloadVerifyError.failed("Invalid Schema-1 GarnetAnchorInjector.kext Info.plist")
        }
        let actualHex = skid.map { String(format: "%02x", $0) }.joined()
        guard actualHex == expectedSKIDHex.lowercased() else {
            throw PayloadVerifyError.failed("GarnetAnchorInjector SKID mismatch: expected \(expectedSKIDHex), got \(actualHex)")
        }
        if let pinned = expectedRootAnchor {
            guard pinned.isWellFormed else {
                throw PayloadVerifyError.failed("Pinned Root CA anchor metadata is malformed")
            }
            guard expectedAnchorID == pinned.anchorID else {
                throw PayloadVerifyError.failed(
                    "GarnetAnchorInjector anchor ID mismatch: expected \(pinned.anchorID), got \(expectedAnchorID)"
                )
            }
            guard actualHex == pinned.rootSKIDHex else {
                throw PayloadVerifyError.failed(
                    "GarnetAnchorInjector SKID does not match pinned Root CA: expected \(pinned.rootSKIDHex), got \(actualHex)"
                )
            }
            let actualSPKISHA256 = GarnetPinnedRootAnchor.sha256Hex(spki)
            guard spki == pinned.rootSPKIDER, actualSPKISHA256 == pinned.rootSPKISHA256Hex else {
                throw PayloadVerifyError.failed(
                    "GarnetAnchorInjector SPKI does not match pinned Root CA (expected SHA-256 \(pinned.rootSPKISHA256Hex), got \(actualSPKISHA256))"
                )
            }
        }
    }

    private static func readUInt16LE(_ data: Data, offset: Int) -> UInt16 {
        UInt16(data[offset]) | (UInt16(data[offset + 1]) << 8)
    }

    private static func readUInt32LE(_ data: Data, offset: Int) -> UInt32 {
        UInt32(data[offset])
            | (UInt32(data[offset + 1]) << 8)
            | (UInt32(data[offset + 2]) << 16)
            | (UInt32(data[offset + 3]) << 24)
    }
}
