import Foundation
import CryptoKit
#if canImport(GarnetCore)
import GarnetCore
#endif

private final class RootPinMockRunner: CommandRunning, @unchecked Sendable {
    var codesignFailSuffix: String?
    var codesignCalls: [[String]] = []

    func run(_ executable: String, arguments: [String], environment: [String: String]? = nil) -> CommandResult {
        if executable == "/usr/bin/codesign" {
            codesignCalls.append(arguments)
            if let failSuffix = codesignFailSuffix,
               let target = arguments.last,
               target.hasSuffix(failSuffix) {
                return CommandResult(exitCode: 1, stdout: "", stderr: "mock codesign failure on \(target)")
            }
            return CommandResult(exitCode: 0, stdout: "", stderr: "")
        }
        return CommandResult(exitCode: 0, stdout: "", stderr: "")
    }
}

private func writeRootPinPlist(_ dict: [String: Any], to url: URL) throws {
    try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
    let data = try PropertyListSerialization.data(fromPropertyList: dict, format: .xml, options: 0)
    try data.write(to: url)
}

private func writeRootPinBundle(
    at dir: URL,
    bundleID: String,
    executable: String,
    extraPlist: [String: Any] = [:],
    innerDylibs: [String] = []
) throws {
    let fm = FileManager.default
    try fm.createDirectory(at: dir.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
    var plist: [String: Any] = [
        "CFBundleIdentifier": bundleID,
        "CFBundleExecutable": executable,
        "CFBundleVersion": "0.3.2"
    ]
    for (k, v) in extraPlist { plist[k] = v }
    try writeRootPinPlist(plist, to: dir.appendingPathComponent("Contents/Info.plist"))
    try Data("binary-\(executable)".utf8).write(to: dir.appendingPathComponent("Contents/MacOS/\(executable)"))
    for rel in innerDylibs {
        let u = dir.appendingPathComponent(rel)
        try fm.createDirectory(at: u.deletingLastPathComponent(), withIntermediateDirectories: true)
        try Data("dylib-\(rel)".utf8).write(to: u)
    }
}

private func writeRootPinAnchorInjector(
    at kextURL: URL,
    anchorID: String = "org.garnet.code-signing",
    spki: Data,
    skid: Data
) throws {
    let plist: [String: Any] = [
        "CFBundleIdentifier": "org.garnet.anchor-injector",
        "CFBundleName": "GarnetAnchorInjector",
        "CFBundleVersion": "1.0.0",
        "CFBundleShortVersionString": "1.0.0",
        "CFBundlePackageType": "KEXT",
        "OSBundleRequired": "Root",
        "OSBundleLibraries": [
            "org.b00t0x.AMFIAnchor": "0.1.0"
        ],
        "IOKitPersonalities": [
            "org.garnet.anchor-injector": [
                "CFBundleIdentifier": "org.b00t0x.AMFIAnchor",
                "IOClass": "AMFIAnchorProvider",
                "IOProviderClass": "IOResources",
                "IOResourceMatch": "IOKit",
                "IOMatchCategory": "org.garnet.anchor-injector",
                "AMFIAnchorProviderID": "org.garnet.anchor-injector",
                "AMFIAnchorConfig": [
                    "SchemaVersion": 1,
                    "Anchors": [
                        anchorID: [
                            "Enabled": true,
                            "SPKI": spki,
                            "SKID": skid
                        ]
                    ]
                ]
            ]
        ]
    ]
    try writeRootPinPlist(plist, to: kextURL.appendingPathComponent("Contents/Info.plist"))
}

private func writeRootPinSHA256SUMS(in root: URL) throws {
    let fm = FileManager.default
    guard let enumr = fm.enumerator(atPath: root.path) else { return }
    var files: [String] = []
    while let rel = enumr.nextObject() as? String {
        if rel == "SHA256SUMS" { continue }
        var isDir: ObjCBool = false
        let u = root.appendingPathComponent(rel)
        if fm.fileExists(atPath: u.path, isDirectory: &isDir), !isDir.boolValue {
            files.append(rel)
        }
    }
    let lines = try files.sorted().map { rel -> String in
        let hex = try PayloadVerifier.sha256Hex(fileURL: root.appendingPathComponent(rel))
        return "\(hex)  ./\(rel)"
    }
    try Data((lines.joined(separator: "\n") + "\n").utf8)
        .write(to: root.appendingPathComponent("SHA256SUMS"))
}

private func makeRootPinFullPayload(
    at root: URL,
    trustAnchorEnabled: Bool,
    anchor: GarnetPinnedRootAnchor?,
    anchorSPKIOverride: Data? = nil,
    anchorSKIDOverride: Data? = nil
) throws {
    let fm = FileManager.default
    try? fm.removeItem(at: root)
    try fm.createDirectory(at: root, withIntermediateDirectories: true)

    let layoutID = String(repeating: "a", count: 64)
    let shortID = String(layoutID.prefix(16))

    try writeRootPinBundle(at: root.appendingPathComponent("Garnet.kext"), bundleID: "org.garnet.driver", executable: "Garnet")
    try writeRootPinBundle(at: root.appendingPathComponent("GarnetHDAU.kext"), bundleID: "org.garnet.hdau", executable: "GarnetHDAU")
    try writeRootPinBundle(
        at: root.appendingPathComponent("optional/GarnetPCIBarCompat.kext"),
        bundleID: "org.garnet.pcibarcompat",
        executable: "GarnetPCIBarCompat"
    )
    try writeRootPinBundle(
        at: root.appendingPathComponent("optional/SMCGarnetGPU.kext"),
        bundleID: "org.garnet.smc",
        executable: "SMCGarnetGPU"
    )
    try writeRootPinBundle(
        at: root.appendingPathComponent("variants/\(shortID)/GarnetAccel.kext"),
        bundleID: "org.garnet.accel",
        executable: "GarnetAccel",
        extraPlist: [
            "IOKitPersonalities": [
                "GarnetAccelerator": ["IOProviderClass": "IOPCIDevice"]
            ]
        ]
    )
    // BootKC late-bind kexts
    try writeRootPinBundle(
        at: root.appendingPathComponent("optional/bootkc/Garnet.kext"),
        bundleID: "org.garnet.driver",
        executable: "Garnet",
        extraPlist: ["GarnetBootKCLateBind": true]
    )
    try writeRootPinBundle(
        at: root.appendingPathComponent("optional/bootkc/GarnetHDAU.kext"),
        bundleID: "org.garnet.hdau",
        executable: "GarnetHDAU",
        extraPlist: ["GarnetBootKCLateBind": true]
    )
    try writeRootPinBundle(
        at: root.appendingPathComponent("optional/bootkc/GarnetAccel.kext"),
        bundleID: "org.garnet.accel",
        executable: "GarnetAccel",
        extraPlist: ["GarnetBootKCLateBind": true, "IOKitPersonalities": [String: Any]()]
    )

    // Userspace bundles (including inner dylibs)
    try writeRootPinBundle(
        at: root.appendingPathComponent(GarnetPaths.vaDriverPayloadRelPath),
        bundleID: GarnetPaths.vaDriverBundleID,
        executable: GarnetPaths.vaDriverExecutableName
    )
    try writeRootPinBundle(
        at: root.appendingPathComponent(GarnetPaths.displayAudioPayloadRelPath),
        bundleID: GarnetPaths.displayAudioBundleID,
        executable: GarnetPaths.displayAudioExecutableName
    )
    try writeRootPinBundle(
        at: root.appendingPathComponent("optional/GarnetVideoDecoder.appex"),
        bundleID: GarnetPaths.mediaExtensionBundleID,
        executable: "GarnetVideoDec",
        innerDylibs: ["Contents/Resources/libvulkan_radeon.dylib"]
    )
    try writeRootPinBundle(
        at: root.appendingPathComponent(GarnetPaths.zinkGLPayloadRelPath),
        bundleID: GarnetPaths.zinkGLBundleID,
        executable: GarnetPaths.zinkGLExecutableName,
        innerDylibs: ["Contents/Resources/libgallium-26.0.0.dylib"]
    )

    // Standalone tools & optional dylibs
    let flatFiles: [String] = [
        "LICENSE.amdgpu",
        "default-app-denylist.txt",
        "GarnetMetal.bundle.tar",
        "layout-fingerprint.json",
        "recover-uninstall.sh",
        "deploy-common.sh",
        "com.garnet.recovery.plist",
        "garnetctl",
        "garnettest",
        "native-bundle-check",
        "mtlprobe-direct",
        "coreml-check",
        "garnet-shader-prewarm",
        "optional/vulkan/radeon_icd.x86_64.json",
        "optional/vulkan/radv-app.sh",
        "optional/vulkan/libvulkan.1.dylib",
        "optional/vulkan/garnet-mvk-bridge/libMoltenVK.dylib",
        "optional/gl/libEGL.1.dylib",
        "optional/gl/libGLESv2.2.dylib",
        "optional/gl/libGLzink.dylib",
        "optional/gl/libglfw.3.dylib",
        "optional/gl/libgallium-26.0.0.dylib",
        "optional/gl/garnet-gl-test",
        "optional/opencl/libgarnetopencl.dylib",
        "optional/opencl/clspv",
        "optional/afmf/libgarnet_afmf_layer.dylib"
    ]
    for rel in flatFiles {
        let u = root.appendingPathComponent(rel)
        try fm.createDirectory(at: u.deletingLastPathComponent(), withIntermediateDirectories: true)
        try Data("stub-\(rel)\n".utf8).write(to: u)
    }

    let variantsIdx = """
    {
      "schema": "garnet-accel-variants-v2",
      "defaultVariant": "\(layoutID)",
      "variants": [
        {
          "layoutId": "\(layoutID)",
          "shortId": "\(shortID)",
          "metalAbi": 4,
          "accelBundleRelPath": "variants/\(shortID)/GarnetAccel.kext",
          "fingerprintRelPath": "layout-fingerprint.json",
          "verifiedBuilds": ["25A000"]
        }
      ]
    }
    """
    try fm.createDirectory(at: root.appendingPathComponent("variants"), withIntermediateDirectories: true)
    try Data(variantsIdx.utf8).write(to: root.appendingPathComponent("variants/index.json"))

    var manifestLines = [
        "FORMAT=garnet-delivery-v1",
        "RELEASE_MODE=1",
        "TARGET_SILICON=rdna4",
        "TARGET_PCI_IDS=1002:7590,1002:7550,1002:7551",
        "CHIPS=navi48 navi44",
        "AMD_FIRMWARE_LICENSE=LICENSE.amdgpu",
        "GARNET_BUNDLE_ID=org.garnet.driver",
        "HDAU_BUNDLE_ID=org.garnet.hdau",
        "ACCEL_BUNDLE_ID=org.garnet.accel",
        "PCIBARCOMPAT_BUNDLE_ID=org.garnet.pcibarcompat",
        "DEFAULT_LAYOUT_ID=\(layoutID)",
        "GARNET_VERSION=0.3.2",
        "ACCEL_VERSION=0.3.2",
        "PCIBARCOMPAT_VERSION=0.3.2",
        "VA_GVA_BUNDLED=1"
    ]
    if trustAnchorEnabled, let anchor {
        let skidBytes = anchorSKIDOverride ?? hexToData(anchor.rootSKIDHex)
        let spkiBytes = anchorSPKIOverride ?? anchor.rootSPKIDER
        try writeRootPinAnchorInjector(
            at: root.appendingPathComponent("optional/GarnetAnchorInjector.kext"),
            anchorID: anchor.anchorID,
            spki: spkiBytes,
            skid: skidBytes
        )
        manifestLines.append("TRUST_ANCHOR_ENABLED=1")
        manifestLines.append("TRUST_ANCHOR_ID=\(anchor.anchorID)")
        manifestLines.append("TRUST_ANCHOR_SKID=\(skidBytes.map { String(format: "%02x", $0) }.joined())")
    } else {
        manifestLines.append("TRUST_ANCHOR_ENABLED=0")
    }
    try Data((manifestLines.joined(separator: "\n") + "\n").utf8)
        .write(to: root.appendingPathComponent("MANIFEST.txt"))
    try writeRootPinSHA256SUMS(in: root)
}

private func hexToData(_ hex: String) -> Data {
    var out = Data()
    var idx = hex.startIndex
    while idx < hex.endIndex {
        let next = hex.index(idx, offsetBy: 2)
        if let b = UInt8(hex[idx..<next], radix: 16) {
            out.append(b)
        }
        idx = next
    }
    return out
}

private func generateRealTestCAChain(in dir: URL, cnPrefix: String) -> (anchor: GarnetPinnedRootAnchor, chainDER: [Data], rootDER: Data)? {
    let fm = FileManager.default
    let opensslPath = "/usr/bin/openssl"
    guard fm.isExecutableFile(atPath: opensslPath) else { return nil }
    do {
        try fm.createDirectory(at: dir, withIntermediateDirectories: true)
        let cnfURL = dir.appendingPathComponent("ca.cnf")
        let cnf = """
        [req]
        distinguished_name = req_dn
        x509_extensions = root_ca
        prompt = no
        [req_dn]
        CN = \(cnPrefix)
        [root_ca]
        basicConstraints = critical, CA:true, pathlen:1
        keyUsage = critical, keyCertSign, cRLSign
        subjectKeyIdentifier = hash
        authorityKeyIdentifier = keyid:always
        [intermediate_ca]
        basicConstraints = critical, CA:true, pathlen:0
        keyUsage = critical, keyCertSign, cRLSign
        extendedKeyUsage = codeSigning
        subjectKeyIdentifier = hash
        authorityKeyIdentifier = keyid:always
        [code_signing]
        basicConstraints = critical, CA:false
        keyUsage = critical, digitalSignature
        extendedKeyUsage = codeSigning
        subjectKeyIdentifier = hash
        authorityKeyIdentifier = keyid:always
        """
        try Data(cnf.utf8).write(to: cnfURL)
        let proc = ProcessCommandRunner()
        func runSSL(_ args: [String]) -> Bool {
            proc.run(opensslPath, args).exitCode == 0
        }
        let rootKey = dir.appendingPathComponent("root.key.pem").path
        let rootCert = dir.appendingPathComponent("root.cert.pem").path
        let rootDERURL = dir.appendingPathComponent("root.cert.der")
        let interKey = dir.appendingPathComponent("inter.key.pem").path
        let interCSR = dir.appendingPathComponent("inter.csr.pem").path
        let interCert = dir.appendingPathComponent("inter.cert.pem").path
        let interDERURL = dir.appendingPathComponent("inter.cert.der")
        let leafKey = dir.appendingPathComponent("leaf.key.pem").path
        let leafCSR = dir.appendingPathComponent("leaf.csr.pem").path
        let leafCert = dir.appendingPathComponent("leaf.cert.pem").path
        let leafDERURL = dir.appendingPathComponent("leaf.cert.der")

        guard runSSL(["genrsa", "-out", rootKey, "2048"]),
              runSSL(["req", "-new", "-x509", "-sha256", "-days", "30", "-key", rootKey,
                      "-subj", "/CN=\(cnPrefix) Root CA", "-config", cnfURL.path, "-extensions", "root_ca", "-out", rootCert]),
              runSSL(["x509", "-in", rootCert, "-outform", "DER", "-out", rootDERURL.path]),
              runSSL(["genrsa", "-out", interKey, "2048"]),
              runSSL(["req", "-new", "-sha256", "-key", interKey, "-subj", "/CN=\(cnPrefix) Inter CA", "-out", interCSR]),
              runSSL(["x509", "-req", "-sha256", "-days", "30", "-in", interCSR, "-CA", rootCert, "-CAkey", rootKey,
                      "-CAcreateserial", "-extfile", cnfURL.path, "-extensions", "intermediate_ca", "-out", interCert]),
              runSSL(["x509", "-in", interCert, "-outform", "DER", "-out", interDERURL.path]),
              runSSL(["genrsa", "-out", leafKey, "2048"]),
              runSSL(["req", "-new", "-sha256", "-key", leafKey, "-subj", "/CN=\(cnPrefix) Leaf", "-out", leafCSR]),
              runSSL(["x509", "-req", "-sha256", "-days", "30", "-in", leafCSR, "-CA", interCert, "-CAkey", interKey,
                      "-CAcreateserial", "-extfile", cnfURL.path, "-extensions", "code_signing", "-out", leafCert]),
              runSSL(["x509", "-in", leafCert, "-outform", "DER", "-out", leafDERURL.path]) else {
            return nil
        }

        let rootDER = try Data(contentsOf: rootDERURL)
        let interDER = try Data(contentsOf: interDERURL)
        let leafDER = try Data(contentsOf: leafDERURL)
        guard let parsed = X509CertificateDERInspector.inspect(rootDER),
              let skid = parsed.skidHex else {
            return nil
        }
        let anchor = GarnetPinnedRootAnchor(
            rootCertDER: rootDER,
            rootSPKIDER: parsed.spkiDER,
            rootSKIDHex: skid
        )
        return (anchor, [leafDER, interDER, rootDER], rootDER)
    } catch {
        return nil
    }
}

func runPayloadRootPinTests(tempRoot: URL, check: (String, Bool) -> Void) throws {
    let fm = FileManager.default
    let workDir = tempRoot.appendingPathComponent("rootpin-root-pin")
    try fm.createDirectory(at: workDir, withIntermediateDirectories: true)

    // Build deterministic synthetic anchors for mock verifier tests (works even without openssl).
    let anchor1 = GarnetPinnedRootAnchor(
        rootCertDER: Data(repeating: 0x30, count: 128),
        rootSPKIDER: Data(repeating: 0x41, count: 294),
        rootSKIDHex: "11223344556677889900aabbccddeeff00112233"
    )
    let anchor2 = GarnetPinnedRootAnchor(
        rootCertDER: Data(repeating: 0x31, count: 128),
        rootSPKIDER: Data(repeating: 0x42, count: 294),
        rootSKIDHex: "ffeeddccbbaa00998877665544332211ffeeddcc"
    )
    check("GarnetPinnedRootAnchor well-formed check passes valid anchor and rejects zero SKID or bad SHA",
          anchor1.isWellFormed
          && !GarnetPinnedRootAnchor(
              rootCertDER: Data([1, 2, 3]),
              rootSPKIDER: Data(repeating: 0x41, count: 128),
              rootSKIDHex: String(repeating: "0", count: 40)
          ).isWellFormed)

    // 1. Valid-pin full payload verification visits EVERY signed bundle, kext, binary, and inner dylib blind spot.
    let validPayload = workDir.appendingPathComponent("payload-valid")
    try makeRootPinFullPayload(at: validPayload, trustAnchorEnabled: true, anchor: anchor1)

    let mock = RootPinMockRunner()
    var verifiedPaths: [String] = []
    let info = try PayloadVerifier.verify(
        payloadURL: validPayload,
        runner: mock,
        verifyCodeSignatures: true,
        expectedRootAnchor: anchor1,
        signerChainVerifier: { url, pinned in
            guard pinned == anchor1 else {
                throw PayloadVerifyError.failed("wrong pin")
            }
            verifiedPaths.append(url.path)
        }
    )
    let expectedSuffixes = [
        "/Garnet.kext",
        "/GarnetHDAU.kext",
        "/optional/GarnetPCIBarCompat.kext",
        "/optional/SMCGarnetGPU.kext",
        "/optional/bootkc/Garnet.kext",
        "/optional/bootkc/GarnetHDAU.kext",
        "/optional/bootkc/GarnetAccel.kext",
        "/GarnetAccel.kext",
        "/optional/GarnetVADriver.bundle",
        "/optional/GarnetDisplayAudio.driver",
        "/optional/GarnetVideoDecoder.appex",
        "/optional/GarnetVideoDecoder.appex/Contents/Resources/libvulkan_radeon.dylib",
        "/optional/GarnetZinkGLDriver.bundle",
        "/optional/GarnetZinkGLDriver.bundle/Contents/Resources/libgallium-26.0.0.dylib",
        "/garnetctl",
        "/garnettest",
        "/native-bundle-check",
        "/mtlprobe-direct",
        "/coreml-check",
        "/garnet-shader-prewarm",
        "/optional/gl/libEGL.1.dylib",
        "/optional/gl/libGLESv2.2.dylib",
        "/optional/gl/libGLzink.dylib",
        "/optional/gl/libglfw.3.dylib",
        "/optional/gl/libgallium-26.0.0.dylib",
        "/optional/gl/garnet-gl-test",
        "/optional/opencl/libgarnetopencl.dylib",
        "/optional/opencl/clspv",
        "/optional/afmf/libgarnet_afmf_layer.dylib",
        "/optional/vulkan/libvulkan.1.dylib",
        "/optional/vulkan/garnet-mvk-bridge/libMoltenVK.dylib"
    ]
    let allBlindSpotsCovered = expectedSuffixes.allSatisfy { suffix in
        verifiedPaths.contains(where: { $0.hasSuffix(suffix) })
    }
    check("PayloadVerifier Root-CA pin verifies valid-pin payload and covers every kext, tool, bundle, and inner dylib blind spot",
          info.trustAnchorEnabled && info.pinnedSignerVerified && allBlindSpotsCovered)

    // 2. Wrong-pin rejection.
    var rejectedWrongPin = false
    do {
        _ = try PayloadVerifier.verify(
            payloadURL: validPayload,
            runner: mock,
            verifyCodeSignatures: true,
            expectedRootAnchor: anchor2,
            signerChainVerifier: { _, _ in }
        )
    } catch {
        rejectedWrongPin = true
    }
    check("PayloadVerifier Root-CA pin rejects payload signed for a different Root CA pin", rejectedWrongPin)

    // 3. Signer-chain failure on an individual optional binary (e.g. opencl/clspv or SMCGarnetGPU.kext) fails closed.
    var rejectedSingleTarget = false
    do {
        _ = try PayloadVerifier.verify(
            payloadURL: validPayload,
            runner: mock,
            verifyCodeSignatures: true,
            expectedRootAnchor: anchor1,
            signerChainVerifier: { url, _ in
                if url.path.hasSuffix("/optional/opencl/clspv") {
                    throw PayloadVerifyError.failed("ad-hoc downgrade on clspv")
                }
            }
        )
    } catch {
        rejectedSingleTarget = "\(error)".contains("clspv")
    }
    check("PayloadVerifier Root-CA pin fails closed when any optional payload binary fails signer-chain check", rejectedSingleTarget)

    // 4. Tampered TRUST_ANCHOR_ENABLED=0 downgrade rejected by default when pinned, allowed only via explicit override.
    let downgradePayload = workDir.appendingPathComponent("payload-downgrade")
    try makeRootPinFullPayload(at: downgradePayload, trustAnchorEnabled: false, anchor: nil)
    var rejectedDowngrade = false
    do {
        _ = try PayloadVerifier.verify(
            payloadURL: downgradePayload,
            runner: mock,
            verifyCodeSignatures: true,
            expectedRootAnchor: anchor1,
            allowUntrustedPayload: false,
            signerChainVerifier: { _, _ in }
        )
    } catch {
        rejectedDowngrade = "\(error)".contains("TRUST_ANCHOR_ENABLED=0")
    }
    let allowedWithOverride = try PayloadVerifier.verify(
        payloadURL: downgradePayload,
        runner: mock,
        verifyCodeSignatures: true,
        expectedRootAnchor: anchor1,
        allowUntrustedPayload: true,
        signerChainVerifier: { _, _ in
            throw PayloadVerifyError.failed("should not be called when allowUntrustedPayload=true")
        }
    )
    check("PayloadVerifier Root-CA pin rejects TRUST_ANCHOR_ENABLED=0 downgrade unless explicit allowUntrustedPayload override is set",
          rejectedDowngrade && !allowedWithOverride.trustAnchorEnabled && !allowedWithOverride.pinnedSignerVerified)

    // 5. GarnetAnchorInjector.kext SPKI-swap attack (same SKID, swapped SPKI bytes) is rejected by both PayloadVerifier and exportAnchorInjector.
    let swappedSPKI = Data(repeating: 0x99, count: 294)
    let spkiSwapPayload = workDir.appendingPathComponent("payload-spki-swap")
    try makeRootPinFullPayload(
        at: spkiSwapPayload,
        trustAnchorEnabled: true,
        anchor: anchor1,
        anchorSPKIOverride: swappedSPKI
    )
    var rejectedSPKISwap = false
    do {
        _ = try PayloadVerifier.verify(
            payloadURL: spkiSwapPayload,
            runner: mock,
            verifyCodeSignatures: true,
            expectedRootAnchor: anchor1,
            signerChainVerifier: { _, _ in }
        )
    } catch {
        rejectedSPKISwap = "\(error)".contains("SPKI")
    }
    let exportDest = workDir.appendingPathComponent("export-dest")
    var rejectedExportSwap = false
    do {
        _ = try SystemDiskInstaller.exportAnchorInjector(
            fromPayload: spkiSwapPayload,
            toDestination: exportDest,
            expectedRootAnchor: anchor1
        )
    } catch {
        rejectedExportSwap = "\(error)".contains("SPKI")
    }
    check("PayloadVerifier and exportAnchorInjector reject GarnetAnchorInjector.kext SPKI-swap even with matching SKID",
          rejectedSPKISwap && rejectedExportSwap && !fm.fileExists(atPath: exportDest.appendingPathComponent("GarnetAnchorInjector.kext").path))

    // 6. Extracted GarnetMetal.bundle + inner dylibs verification (libvulkan_radeon, libgarnet_m2vrt, libgarnetvt).
    let metalBundle = workDir.appendingPathComponent("GarnetMetal.bundle")
    try writeRootPinBundle(
        at: metalBundle,
        bundleID: "org.garnet.metal",
        executable: "GarnetMetal",
        innerDylibs: [
            "Contents/MacOS/libgarnetvt.dylib",
            "Contents/Resources/libvulkan_radeon.dylib",
            "Contents/Resources/libgarnet_m2vrt.dylib",
            "Contents/Resources/libgarnetvt.dylib"
        ]
    )
    var metalVisited: [String] = []
    try PayloadVerifier.verifySignedBundle(
        at: metalBundle,
        runner: mock,
        expectedRootAnchor: anchor1,
        signerChainVerifier: { url, _ in metalVisited.append(url.path) }
    )
    var rejectedInnerDylib = false
    do {
        try PayloadVerifier.verifySignedBundle(
            at: metalBundle,
            runner: mock,
            expectedRootAnchor: anchor1,
            signerChainVerifier: { url, _ in
                if url.lastPathComponent == "libgarnet_m2vrt.dylib" {
                    throw PayloadVerifyError.failed("wrong signer on libgarnet_m2vrt.dylib")
                }
            }
        )
    } catch {
        rejectedInnerDylib = "\(error)".contains("libgarnet_m2vrt.dylib")
    }
    check("verifySignedBundle covers GarnetMetal.bundle and all inner dylibs (RADV, M2VRT, VT) and rejects tampered inner signer",
          metalVisited.contains(where: { $0.hasSuffix("/GarnetMetal.bundle") })
          && metalVisited.contains(where: { $0.hasSuffix("/Contents/Resources/libvulkan_radeon.dylib") })
          && metalVisited.contains(where: { $0.hasSuffix("/Contents/Resources/libgarnet_m2vrt.dylib") })
          && metalVisited.contains(where: { $0.hasSuffix("/Contents/MacOS/libgarnetvt.dylib") })
          && metalVisited.contains(where: { $0.hasSuffix("/Contents/Resources/libgarnetvt.dylib") })
          && rejectedInnerDylib)

    // 7. Real Security.framework X.509 SecTrust chain tests when /usr/bin/openssl is available (macOS).
    #if canImport(Security)
    if let ca1 = generateRealTestCAChain(in: workDir.appendingPathComponent("ca1"), cnPrefix: "Garnet Test One"),
       let ca2 = generateRealTestCAChain(in: workDir.appendingPathComponent("ca2"), cnPrefix: "Garnet Test Two") {
        var realValidPassed = false
        do {
            try PayloadVerifier.verifyCertificateChain(
                ca1.chainDER,
                isSigned: true,
                isAdHoc: false,
                targetLabel: "test-valid",
                expectedRootAnchor: ca1.anchor
            )
            // Also verify chain without embedded root (root provided strictly via pinned anchor).
            try PayloadVerifier.verifyCertificateChain(
                Array(ca1.chainDER.prefix(2)),
                isSigned: true,
                isAdHoc: false,
                targetLabel: "test-valid-no-embedded-root",
                expectedRootAnchor: ca1.anchor
            )
            realValidPassed = true
        } catch {
            realValidPassed = false
        }

        var realWrongPinRejected = false
        do {
            try PayloadVerifier.verifyCertificateChain(
                ca2.chainDER,
                isSigned: true,
                isAdHoc: false,
                targetLabel: "test-wrong-ca",
                expectedRootAnchor: ca1.anchor
            )
        } catch {
            realWrongPinRejected = true
        }

        var realAdHocRejected = false
        do {
            try PayloadVerifier.verifyCertificateChain(
                ca1.chainDER,
                isSigned: true,
                isAdHoc: true,
                targetLabel: "test-adhoc",
                expectedRootAnchor: ca1.anchor
            )
        } catch {
            realAdHocRejected = "\(error)".contains("ad-hoc")
        }

        var realNoEKURejected = false
        do {
            // Root CA certificate lacks Code Signing EKU -> must be rejected as a leaf.
            try PayloadVerifier.verifyCertificateChain(
                [ca1.rootDER],
                isSigned: true,
                isAdHoc: false,
                targetLabel: "test-root-as-leaf",
                expectedRootAnchor: ca1.anchor
            )
        } catch {
            realNoEKURejected = "\(error)".contains("Code Signing EKU")
        }

        check("Security.framework SecTrust verifies valid pinned chain (offline) and rejects wrong CA, ad-hoc, and missing Code Signing EKU",
              realValidPassed && realWrongPinRejected && realAdHocRejected && realNoEKURejected)
    }
    #endif

    // 8. AMFIAnchor.kext and GarnetRecover.efi signer/integrity gating before writing to EFI.
    let efiSecPayload = workDir.appendingPathComponent("efi-sec-payload")
    try fm.createDirectory(at: efiSecPayload.appendingPathComponent("optional"), withIntermediateDirectories: true)
    let amfiSrc = efiSecPayload.appendingPathComponent("optional/AMFIAnchor.kext")
    try writeRootPinBundle(at: amfiSrc, bundleID: "org.b00t0x.AMFIAnchor", executable: "AMFIAnchor")
    // Construct a minimal valid x86_64 PE32+ EFI stub (MZ + PE32+ magic + EFI subsystem 10).
    var peData = Data(count: 0x100)
    peData[0] = 0x4D; peData[1] = 0x5A
    peData[0x3C] = 0x40
    peData[0x40] = 0x50; peData[0x41] = 0x45
    peData[0x44] = 0x64; peData[0x45] = 0x86 // AMD64
    peData[0x58] = 0x0B; peData[0x59] = 0x02 // PE32+
    peData[0x58 + 68] = 10 // EFI_APPLICATION
    let efiSrc = efiSecPayload.appendingPathComponent("optional/GarnetRecover.efi")
    try peData.write(to: efiSrc)
    let efiSigSrc = efiSecPayload.appendingPathComponent(PayloadVerifier.recoverEFISignatureRelPath)
    try writeRootPinSHA256SUMS(in: efiSecPayload)

    let efiOutDir = workDir.appendingPathComponent("efi-sec-out/EFI/OC/Kexts")
    let toolsOutDir = workDir.appendingPathComponent("efi-sec-out/EFI/OC/Tools")

    // Missing GarnetRecover.efi.p7s with active Root CA pin -> fail closed, nothing written to EFI.
    var rejectedMissingRecoverSig = false
    do {
        _ = try SystemDiskInstaller.exportRecoverEFI(
            fromPayload: efiSecPayload,
            toDestination: toolsOutDir,
            expectedRootAnchor: anchor1,
            recoverEFISignerVerifier: { _, _, _ in }
        )
    } catch SystemInstallError.payloadInvalid(let msg) {
        rejectedMissingRecoverSig = msg.contains("detached signature")
    }
    let recoverNotWrittenOnMissing = !fm.fileExists(atPath: toolsOutDir.appendingPathComponent("GarnetRecover.efi").path)

    // Add detached signature file, then simulate untrusted signer -> fail closed, nothing written.
    try Data("stub-p7s".utf8).write(to: efiSigSrc)
    try writeRootPinSHA256SUMS(in: efiSecPayload)
    var rejectedBadRecoverSig = false
    do {
        _ = try SystemDiskInstaller.exportRecoverEFI(
            fromPayload: efiSecPayload,
            toDestination: toolsOutDir,
            expectedRootAnchor: anchor1,
            recoverEFISignerVerifier: { _, _, _ in
                throw PayloadVerifyError.failed("untrusted GarnetRecover.efi signer")
            }
        )
    } catch SystemInstallError.payloadInvalid(let msg) {
        rejectedBadRecoverSig = msg.contains("untrusted GarnetRecover.efi signer")
    }

    // Valid pinned signer -> exports cleanly.
    let exportedRecover = try SystemDiskInstaller.exportRecoverEFI(
        fromPayload: efiSecPayload,
        toDestination: toolsOutDir,
        expectedRootAnchor: anchor1,
        recoverEFISignerVerifier: { _, _, _ in }
    )

    // Tampered AMFIAnchor.kext signer -> fail closed, nothing written to EFI.
    var rejectedBadAMFISigner = false
    do {
        _ = try SystemDiskInstaller.exportAMFIAnchor(
            fromPayload: efiSecPayload,
            toDestination: efiOutDir,
            runner: mock,
            expectedRootAnchor: anchor1,
            signerChainVerifier: { _, _ in
                throw PayloadVerifyError.failed("untrusted AMFIAnchor signer")
            }
        )
    } catch SystemInstallError.payloadInvalid(let msg) {
        rejectedBadAMFISigner = msg.contains("untrusted AMFIAnchor signer")
    }
    let amfiNotWrittenOnBadSigner = !fm.fileExists(atPath: efiOutDir.appendingPathComponent("AMFIAnchor.kext").path)

    // Wrong AMFIAnchor bundle identity -> fail closed before signing/copying.
    let badAmfiPayload = workDir.appendingPathComponent("efi-sec-bad-amfi")
    try fm.copyItem(at: efiSecPayload, to: badAmfiPayload)
    try writeRootPinBundle(
        at: badAmfiPayload.appendingPathComponent("optional/AMFIAnchor.kext"),
        bundleID: "com.evil.fake-amfi",
        executable: "AMFIAnchor"
    )
    try writeRootPinSHA256SUMS(in: badAmfiPayload)
    var rejectedBadAMFIIdentity = false
    do {
        _ = try SystemDiskInstaller.exportAMFIAnchor(
            fromPayload: badAmfiPayload,
            toDestination: efiOutDir,
            runner: mock,
            expectedRootAnchor: anchor1,
            signerChainVerifier: { _, _ in }
        )
    } catch SystemInstallError.payloadInvalid(let msg) {
        rejectedBadAMFIIdentity = msg.contains("org.b00t0x.AMFIAnchor")
    }

    // Valid pinned AMFIAnchor signer + identity -> exports cleanly.
    let exportedAMFI = try SystemDiskInstaller.exportAMFIAnchor(
        fromPayload: efiSecPayload,
        toDestination: efiOutDir,
        runner: mock,
        expectedRootAnchor: anchor1,
        signerChainVerifier: { _, _ in }
    )

    check("exportRecoverEFI and exportAMFIAnchor enforce identity, SHA256SUMS, and pinned Root CA signer before writing to EFI",
          rejectedMissingRecoverSig
          && recoverNotWrittenOnMissing
          && rejectedBadRecoverSig
          && fm.fileExists(atPath: exportedRecover.path)
          && rejectedBadAMFISigner
          && amfiNotWrittenOnBadSigner
          && rejectedBadAMFIIdentity
          && exportedAMFI != nil
          && fm.fileExists(atPath: exportedAMFI!.path))
}
