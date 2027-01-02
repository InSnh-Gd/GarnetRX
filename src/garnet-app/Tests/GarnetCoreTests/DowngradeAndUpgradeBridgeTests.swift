// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Unit tests for 0.3.x <-> 0.4.0 upgrade/downgrade bridge, XPC 52-byte wire
// encoding, AppProfilePatch MPS/SMU options, BootKC cross-version purge gate,
// and 0.4.0 OpenCore boot-args.

import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

private final class DowngradeTestMockRunner: CommandRunning, @unchecked Sendable {
    var mountedPayloadDir: URL?
    var detachCalls: [String] = []
    var csrutilStatus: String = "System Integrity Protection status: unknown (Custom Configuration).\n\tKext Signing: disabled\n\tFilesystem Protections: disabled\n"
    var optionsIoreg: String = "\"csr-active-config\" = <03000000>\n\"boot-args\" = \"-v\"\n"
    var darwinRelease: String = "25.1.0"
    var driverIoreg: String = "\"Garnet,BootKCLateBind\" = \"armed\""
    var pciIoreg: String = "+-o GFX0@0\n  \"Garnet,AccelLink\" = Yes\n  \"Garnet,Tier\" = \"full\"\n"
    var accelIoreg: String = "+-o GarnetAccelerator"
    var loadedKexts: String = "  123    1 0xffffff7f95c00000 0x322000   0x322000   org.garnet.driver (0.4.0-alpha) 11111111-2222-3333-4444-555555555555 <44 21>\norg.garnet.accel\n"

    func run(_ executable: String, arguments: [String], environment: [String: String]? = nil) -> CommandResult {
        if executable == "/usr/bin/hdiutil" {
            if arguments.first == "attach", let mp = mountedPayloadDir?.path {
                let plist = """
                <?xml version="1.0" encoding="UTF-8"?>
                <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
                <plist version="1.0"><dict>
                <key>system-entities</key><array>
                    <dict><key>dev-entry</key><string>/dev/disk9</string></dict>
                    <dict><key>dev-entry</key><string>/dev/disk9s1</string><key>mount-point</key><string>\(mp)</string></dict>
                </array>
                </dict></plist>
                """
                return CommandResult(exitCode: 0, stdout: "Checksumming...\n" + plist, stderr: "")
            }
            if arguments.first == "detach", let last = arguments.last {
                detachCalls.append(last)
                return CommandResult(exitCode: 0, stdout: "", stderr: "")
            }
        }
        if executable == "/usr/bin/codesign" {
            return CommandResult(exitCode: 0, stdout: "", stderr: "")
        }
        if executable == "/usr/bin/csrutil" {
            if arguments == ["authenticated-root", "status"] {
                return CommandResult(exitCode: 0, stdout: "Authenticated Root status: enabled\n", stderr: "")
            }
            return CommandResult(exitCode: 0, stdout: csrutilStatus, stderr: "")
        }
        if executable == "/usr/sbin/ioreg" {
            if arguments.contains("options") {
                return CommandResult(exitCode: 0, stdout: optionsIoreg, stderr: "")
            }
            if arguments.contains("GarnetDriver") {
                return CommandResult(exitCode: 0, stdout: driverIoreg, stderr: "")
            }
            if arguments.contains("IOPCIDevice") {
                return CommandResult(exitCode: 0, stdout: pciIoreg, stderr: "")
            }
            if arguments.contains("GarnetAccelerator") {
                return CommandResult(exitCode: 0, stdout: accelIoreg, stderr: "")
            }
        }
        if executable == "/usr/sbin/sysctl", arguments == ["-n", "kern.osrelease"] {
            return CommandResult(exitCode: 0, stdout: darwinRelease + "\n", stderr: "")
        }
        if executable == "/usr/bin/kmutil", arguments.first == "showloaded" {
            return CommandResult(exitCode: 0, stdout: loadedKexts, stderr: "")
        }
        return CommandResult(exitCode: 0, stdout: "", stderr: "")
    }
}

private func writeBridgeTestPlist(_ dict: [String: Any], to url: URL) throws {
    try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
    let data = try PropertyListSerialization.data(fromPropertyList: dict, format: .xml, options: 0)
    try data.write(to: url)
}

private func writeBridgeMinimalPayload(
    at root: URL,
    version: String,
    include040Artifacts: Bool,
    trustAnchorSKIDHex: String?
) throws {
    let fm = FileManager.default
    try? fm.removeItem(at: root)
    try fm.createDirectory(at: root, withIntermediateDirectories: true)

    let layoutID = String(repeating: "b", count: 64)
    let shortID = String(layoutID.prefix(16))

    func writeBundle(_ rel: String, id: String, exec: String, extra: [String: Any] = [:]) throws {
        let dir = root.appendingPathComponent(rel)
        try fm.createDirectory(at: dir.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
        var plist: [String: Any] = [
            "CFBundleIdentifier": id,
            "CFBundleExecutable": exec,
            "CFBundleVersion": version,
            "CFBundleShortVersionString": version
        ]
        for (k, v) in extra { plist[k] = v }
        try writeBridgeTestPlist(plist, to: dir.appendingPathComponent("Contents/Info.plist"))
        try Data("bin-\(exec)".utf8).write(to: dir.appendingPathComponent("Contents/MacOS/\(exec)"))
    }

    try writeBundle("Garnet.kext", id: "org.garnet.driver", exec: "Garnet")
    try writeBundle("GarnetHDAU.kext", id: "org.garnet.hdau", exec: "GarnetHDAU")
    try writeBundle("optional/GarnetPCIBarCompat.kext", id: "org.garnet.pcibarcompat", exec: "GarnetPCIBarCompat")
    try writeBundle(
        "variants/\(shortID)/GarnetAccel.kext",
        id: "org.garnet.accel",
        exec: "GarnetAccel",
        extra: ["IOKitPersonalities": ["GarnetAccelerator": ["IOProviderClass": "IOPCIDevice"]]]
    )

    let metalWork = root.deletingLastPathComponent().appendingPathComponent("tmp-metal-\(UUID().uuidString)/GarnetMetal.bundle")
    defer { try? fm.removeItem(at: metalWork.deletingLastPathComponent()) }
    try fm.createDirectory(at: metalWork.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
    try writeBridgeTestPlist([
        "CFBundleIdentifier": "org.garnet.metal",
        "CFBundleExecutable": "GarnetMetal",
        "CFBundleVersion": version,
        "CFBundleShortVersionString": version
    ], to: metalWork.appendingPathComponent("Contents/Info.plist"))
    try Data("release-metal".utf8).write(to: metalWork.appendingPathComponent("Contents/MacOS/GarnetMetal"))
    if !include040Artifacts {
        let resDir = metalWork.appendingPathComponent("Contents/Resources")
        try fm.createDirectory(at: resDir, withIntermediateDirectories: true)
        try Data("bundled-radv-03x".utf8).write(to: resDir.appendingPathComponent("libvulkan_radeon.dylib"))
    }
    let tarExe = fm.isExecutableFile(atPath: "/usr/bin/tar") ? "/usr/bin/tar" : "/bin/tar"
    _ = ProcessCommandRunner().run(tarExe, ["-cf", root.appendingPathComponent("GarnetMetal.bundle.tar").path, "-C", metalWork.deletingLastPathComponent().path, "GarnetMetal.bundle"])

    for rel in [
        "LICENSE.amdgpu",
        "default-app-denylist.txt",
        "layout-fingerprint.json",
        "recover-uninstall.sh",
        "deploy-common.sh",
        "com.garnet.recovery.plist",
        "native-bundle-check",
        "mtlprobe-direct",
        "garnettest"
    ] {
        try Data("stub-\(rel)\n".utf8).write(to: root.appendingPathComponent(rel))
    }

    let vkDir = root.appendingPathComponent("optional/vulkan")
    try fm.createDirectory(at: vkDir, withIntermediateDirectories: true)
    let icdLibPath = include040Artifacts
        ? "/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib"
        : "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib"
    try Data("{\"file_format_version\":\"1.0.0\",\"ICD\":{\"api_version\":\"1.4.305\",\"library_path\":\"\(icdLibPath)\"}}\n".utf8)
        .write(to: vkDir.appendingPathComponent("radeon_icd.x86_64.json"))
    try Data("#!/bin/sh\nexit 0\n".utf8).write(to: vkDir.appendingPathComponent("radv-app.sh"))

    if include040Artifacts {
        try Data("#!/bin/sh\nexit 0\n".utf8).write(to: root.appendingPathComponent("garnet-shader-prewarm"))
        try Data("standalone-radv-040".utf8).write(to: vkDir.appendingPathComponent("libvulkan_radeon.dylib"))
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
    try Data(variantsIdx.utf8).write(to: root.appendingPathComponent("variants/index.json"))

    var manifest = [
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
        "GARNET_VERSION=\(version)",
        "ACCEL_VERSION=\(version)"
    ]
    if let skidHex = trustAnchorSKIDHex {
        var skidBytes: [UInt8] = []
        var idx = skidHex.startIndex
        while idx < skidHex.endIndex {
            let next = skidHex.index(idx, offsetBy: 2)
            if let byte = UInt8(skidHex[idx..<next], radix: 16) {
                skidBytes.append(byte)
            }
            idx = next
        }
        let anchorPlist: [String: Any] = [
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
                            "org.garnet.code-signing": [
                                "Enabled": true,
                                "SPKI": Data(repeating: 0x55, count: 128),
                                "SKID": Data(skidBytes)
                            ]
                        ]
                    ]
                ]
            ]
        ]
        try writeBridgeTestPlist(
            anchorPlist,
            to: root.appendingPathComponent("optional/GarnetAnchorInjector.kext/Contents/Info.plist")
        )
        manifest.append("TRUST_ANCHOR_ENABLED=1")
        manifest.append("TRUST_ANCHOR_ID=org.garnet.code-signing")
        manifest.append("TRUST_ANCHOR_SKID=\(skidHex)")
    } else {
        manifest.append("TRUST_ANCHOR_ENABLED=0")
    }
    try Data((manifest.joined(separator: "\n") + "\n").utf8).write(to: root.appendingPathComponent("MANIFEST.txt"))

    var files: [String] = []
    if let enumr = fm.enumerator(atPath: root.path) {
        while let rel = enumr.nextObject() as? String {
            if rel == "SHA256SUMS" { continue }
            var isDir: ObjCBool = false
            let u = root.appendingPathComponent(rel)
            if fm.fileExists(atPath: u.path, isDirectory: &isDir), !isDir.boolValue {
                files.append(rel)
            }
        }
    }
    let sums = try files.sorted().map { rel -> String in
        let hex = try PayloadVerifier.sha256Hex(fileURL: root.appendingPathComponent(rel))
        return "\(hex)  ./\(rel)"
    }
    try Data((sums.joined(separator: "\n") + "\n").utf8).write(to: root.appendingPathComponent("SHA256SUMS"))
}

func runDowngradeAndUpgradeBridgeTests(tempRoot: URL, check: (String, Bool) -> Void) throws {
    let fm = FileManager.default
    let work = tempRoot.appendingPathComponent("downgrade-upgrade-bridge")
    try fm.createDirectory(at: work, withIntermediateDirectories: true)

    // 1. GarnetControlOdV2WireRequest 52-byte encoding & positive overvolt refusal.
    let wireReq = GarnetControlOdV2WireRequest(
        op: RDNA4OdV2ABI.opSetV2,
        v1Flags: 0x03,
        v2Flags: RDNA4OdV2ABI.flagHasVfOffset | RDNA4OdV2ABI.flagHasGfxclkOffset
            | RDNA4OdV2ABI.flagHasSoftGfxclk | RDNA4OdV2ABI.flagHasBusyBoost,
        curveTempC: [40, 55, 70, 80, 90],
        curvePwmPct: [25, 40, 60, 80, 100],
        zeroRpmEnable: true,
        zeroRpmStopTempC: 48,
        zeroRpmHysteresisC: 5,
        busyBoost: true,
        pptOffsetPct: -10,
        vfOffsetMv: [-25, -35, -45, -55, -50, -40],
        gfxclkFoffsetMhz: 85,
        softMinMhz: 650,
        softMaxMhz: 2550
    )
    let wireBytes = wireReq.encode()
    check("GarnetControlOdV2WireRequest encodes to 52 bytes",
          wireBytes?.count == GarnetControlOdV2WireRequest.wireSize && wireBytes?.count == 52)
    if let b = wireBytes {
        let softMax = UInt16(b[48]) | (UInt16(b[49]) << 8)
        check("GarnetControlOdV2WireRequest packs structSize=52, op at 4, busyBoost at 29, softMaxMhz at 48",
              b[0] == UInt8(GarnetControlOdV2WireRequest.wireSize)
              && b[4] == UInt8(RDNA4OdV2ABI.opSetV2)
              && b[29] == 1
              && softMax == 2550)
    }
    let badWire = GarnetControlOdV2WireRequest(
        v2Flags: RDNA4OdV2ABI.flagHasVfOffset,
        vfOffsetMv: [0, 0, 10, 0, 0, 0]
    )
    check("GarnetControlOdV2WireRequest refuses positive overvolt offset", badWire.encode() == nil)

    // 2. AppColdCacheConfig CLI parsing & persistence for mpsFP32Exact and smuProfileName.
    let storeURL = work.appendingPathComponent("profiles/app-profiles.json")
    let parsedCmd = try AppColdCacheConfig.parseAppProfileCLIArgs([
        "set", "com.example.compute",
        "--mps-fp32-exact=on",
        "--smu-profile=quiet-3d",
        "--store", storeURL.path
    ])
    if case .set(let target, let patch, _, _) = parsedCmd {
        check("parseAppProfileCLIArgs parses --mps-fp32-exact and --smu-profile",
              target == "com.example.compute"
              && patch.mpsFP32Exact == true
              && patch.smuProfileName == .some("quiet-3d"))
        let saved = try AppColdCacheConfig.upsertTarget(target, patch: patch, in: storeURL).profile
        check("AppColdCacheConfig.upsertTarget persists mpsFP32Exact and smuProfileName",
              saved.mpsFP32Exact == true && saved.smuProfileName == "quiet-3d")
    } else {
        check("parseAppProfileCLIArgs returns .set command", false)
    }
    let clearCmd = try AppColdCacheConfig.parseAppProfileCLIArgs([
        "set", "com.example.compute", "--smu-profile=none"
    ])
    if case .set(_, let clearPatch, _, _) = clearCmd {
        let cleared = try AppColdCacheConfig.upsertTarget("com.example.compute", patch: clearPatch, in: storeURL).profile
        check("parseAppProfileCLIArgs --smu-profile=none clears smuProfileName while keeping mpsFP32Exact",
              cleared.smuProfileName == nil && cleared.mpsFP32Exact == true)
    } else {
        check("parseAppProfileCLIArgs --smu-profile=none returns .set", false)
    }

    // 3. OpenCoreValidator 0.4.0 boot-args: garnet-dp-dsc=0 round-trip + validator acceptance of garnet-od/odm/dp-dsc/hdr-slider=2.
    let ocDir = work.appendingPathComponent("oc-040/EFI/OC")
    try fm.createDirectory(at: ocDir.appendingPathComponent("Kexts"), withIntermediateDirectories: true)
    let ocCfg = ocDir.appendingPathComponent("config.plist")
    let baseOC: [String: Any] = [
        "Kernel": ["Add": [[String: Any]]()],
        "Misc": ["Security": ["Vault": "Optional", "SecureBootModel": "Disabled"], "Tools": [[String: Any]]()],
        "UEFI": [
            "AppleInput": [:],
            "Quirks": ["ResizeGpuBars": 0],
            "ResizeAppleGpuBars": 0
        ],
        "NVRAM": [
            "Add": [
                OpenCoreValidator.nvramBootGUID: [
                    "boot-args": "-v keepsyms=1 garnet-od=0 garnet-odm=0 garnet-hdr-slider=2",
                    "csr-active-config": Data([0x03, 0x00, 0x00, 0x00])
                ]
            ]
        ]
    ]
    try writeBridgeTestPlist(baseOC, to: ocCfg)
    let dscOff = try OpenCoreValidator.setDisplayOptions(
        targetURL: ocCfg,
        displayOptions: OpenCoreValidator.DisplayFeatureOptions(dpDsc: false, hdrSliderMode: 2)
    )
    let readDsc = try OpenCoreValidator.readDisplayOptions(configURL: ocCfg)
    let ocReport = try OpenCoreValidator.validate(configURL: ocCfg, mode: .modeSmall, amfiMode: .legacy, installMode: .auxkc)
    let unknownBootArgIssue = ocReport.findings.contains(where: {
        ($0.severity == .warn || $0.severity == .error)
        && ($0.message.contains("garnet-dp-dsc") || $0.message.contains("garnet-od") || $0.message.contains("garnet-odm"))
    })
    check("DisplayFeatureOptions round-trips garnet-dp-dsc=0 and OpenCoreValidator accepts 0.4.0 boot-args",
          !dscOff.displayOptions.dpDsc
          && readDsc == dscOff.displayOptions
          && dscOff.bootArgs.contains("garnet-dp-dsc=0")
          && dscOff.bootArgs.contains("garnet-od=0")
          && dscOff.bootArgs.contains("garnet-odm=0")
          && !unknownBootArgIssue)

    // 4. DowngradeAndUpgradeBridge: DMG resolution + hdiutil detach + CA SKID compatibility inspection.
    let skidA = "0102030405060708090a0b0c0d0e0f1011121314"
    let skidB = "aabbccddeeff00112233445566778899aabbccdd"
    let pinnedAnchor = GarnetPinnedRootAnchor(
        rootCertDER: Data(repeating: 0x30, count: 128),
        rootSPKIDER: Data(repeating: 0x55, count: 128),
        rootSKIDHex: skidA
    )
    let mountedVol = work.appendingPathComponent("mounted-035-dmg")
    let embeddedPayload = mountedVol.appendingPathComponent("Garnet.app/Contents/Resources/Payload")
    try writeBridgeMinimalPayload(at: embeddedPayload, version: "0.3.5", include040Artifacts: false, trustAnchorSKIDHex: skidB)
    let fakeDMG = work.appendingPathComponent("Garnet-0.3.5.dmg")
    try Data("dmg-placeholder".utf8).write(to: fakeDMG)

    let mockRunner = DowngradeTestMockRunner()
    mockRunner.mountedPayloadDir = mountedVol
    let sysRoot = work.appendingPathComponent("sysroot")
    try fm.createDirectory(at: sysRoot, withIntermediateDirectories: true)
    let env = HostEnvironment(sysRoot: sysRoot, runner: mockRunner, effectiveUID: 501)
    try fm.createDirectory(at: env.url(forSystemPath: GarnetPaths.nativeSupportDir), withIntermediateDirectories: true)
    try Data("GARNET_VERSION=0.4.0-alpha\n".utf8).write(to: env.url(forSystemPath: GarnetPaths.manifestPath))

    let inspectedDiffCA = try DowngradeAndUpgradeBridge.inspectExternalPayload(
        from: fakeDMG,
        verifyCodeSignatures: true,
        pinnedRoot: pinnedAnchor,
        env: env
    )
    check("inspectExternalPayload mounts DMG, detaches cleanly, flags pre-0.4.0 layout, downgrade warning, and different Root CA SKID",
          inspectedDiffCA.sourceKind == "dmg"
          && inspectedDiffCA.garnetVersion == "0.3.5"
          && inspectedDiffCA.isPre040Layout
          && inspectedDiffCA.trustStatus == .differentRootCA(payloadSKID: skidB.uppercased(), pinnedSKID: skidA.uppercased())
          && inspectedDiffCA.trustStatus.requiresExplicitTrustConfirmation
          && (inspectedDiffCA.downgradeWarning?.contains("0.4.0-alpha") ?? false)
          && mockRunner.detachCalls == [mountedVol.path])

    let sameCAPayload = work.appendingPathComponent("payload-040-same-ca")
    try writeBridgeMinimalPayload(at: sameCAPayload, version: "0.4.0-alpha", include040Artifacts: true, trustAnchorSKIDHex: skidA)
    let inspectedSameCA = try DowngradeAndUpgradeBridge.inspectExternalPayload(
        from: sameCAPayload,
        verifyCodeSignatures: true,
        pinnedRoot: pinnedAnchor,
        env: env
    )
    check("inspectExternalPayload recognizes matching Root CA SKID and 0.4.0 layout without requiring override",
          inspectedSameCA.sourceKind == "payload"
          && !inspectedSameCA.isPre040Layout
          && inspectedSameCA.trustStatus == .matchesPinnedRoot
          && !inspectedSameCA.trustStatus.requiresExplicitTrustConfirmation)

    // 5. Vulkan ICD reconciliation across 0.3.x <-> 0.4.0 when --without-vulkan is used, and stale garnet-spv purge.
    let icdURL = env.url(forSystemPath: GarnetPaths.vulkanICDPath)
    try fm.createDirectory(at: icdURL.deletingLastPathComponent(), withIntermediateDirectories: true)
    try Data("{\"file_format_version\":\"1.0.0\",\"ICD\":{\"api_version\":\"1.3.0\",\"library_path\":\"\(GarnetPaths.legacyBundledRadvDylibPath)\"}}\n".utf8)
        .write(to: icdURL)
    var backedUpPaths: [String] = []
    try DowngradeAndUpgradeBridge.reconcileExistingVulkanICDWhenSkipped(
        payloadRoot: sameCAPayload,
        stagedHasBundledRadv: false,
        hasStandaloneRadv: true,
        env: env,
        recordAndBackup: { backedUpPaths.append($0.path) }
    )
    check("reconcileExistingVulkanICDWhenSkipped migrates 0.3.x GarnetMetal ICD to 0.4.0 GarnetVulkan ICD",
          DowngradeAndUpgradeBridge.existingManagedVulkanICDLibraryPath(at: icdURL) == GarnetPaths.sharedRadvDylibPath
          && backedUpPaths == [icdURL.path])

    try DowngradeAndUpgradeBridge.reconcileExistingVulkanICDWhenSkipped(
        payloadRoot: embeddedPayload,
        stagedHasBundledRadv: true,
        hasStandaloneRadv: false,
        env: env,
        recordAndBackup: { _ in }
    )
    check("reconcileExistingVulkanICDWhenSkipped migrates 0.4.0 GarnetVulkan ICD back to 0.3.x GarnetMetal ICD",
          DowngradeAndUpgradeBridge.existingManagedVulkanICDLibraryPath(at: icdURL) == GarnetPaths.legacyBundledRadvDylibPath)

    let spvDir = env.url(forSystemPath: GarnetPaths.spvCacheDir)
    try fm.createDirectory(at: spvDir.appendingPathComponent("shard0"), withIntermediateDirectories: true)
    try Data("spv".utf8).write(to: spvDir.appendingPathComponent("shard0/old.spv"))
    let keepOutside = work.appendingPathComponent("spv-keep-target")
    try Data("keep".utf8).write(to: keepOutside)
    try fm.createSymbolicLink(atPath: spvDir.appendingPathComponent("keep-link").path, withDestinationPath: keepOutside.path)
    DowngradeAndUpgradeBridge.purgeStaleSpvCacheContentsIfPureNative(stagedHasBundledRadv: false, env: env)
    check("purgeStaleSpvCacheContentsIfPureNative removes regular cache entries while preserving directory and symlinks",
          fm.fileExists(atPath: spvDir.path)
          && !fm.fileExists(atPath: spvDir.appendingPathComponent("shard0").path)
          && fm.fileExists(atPath: keepOutside.path))

    // 6. prepareForLegacyDowngrade: foreign bundle refusal, Full-SIP refusal, dry-run, and cleanup execution.
    let vkBundle = env.url(forSystemPath: GarnetPaths.vulkanBundlePath)
    try writeBridgeTestPlist(["CFBundleIdentifier": "com.example.foreign"], to: vkBundle.appendingPathComponent("Contents/Info.plist"))
    var refusedForeign = false
    do {
        _ = try DowngradeAndUpgradeBridge.prepareForLegacyDowngrade(dryRun: false, allowNonRootSandbox: true, env: env)
    } catch SystemInstallError.preflightFailed(_) {
        refusedForeign = true
    }
    check("prepareForLegacyDowngrade refuses foreign GarnetVulkan.bundle", refusedForeign)

    try writeBridgeTestPlist(["CFBundleIdentifier": GarnetPaths.vulkanBundleID], to: vkBundle.appendingPathComponent("Contents/Info.plist"))
    let prewarmBin = env.url(forSystemPath: GarnetPaths.shaderPrewarmBinPath)
    try fm.createDirectory(at: prewarmBin.deletingLastPathComponent(), withIntermediateDirectories: true)
    try Data("prewarm".utf8).write(to: prewarmBin)
    let psoDir = env.url(forSystemPath: GarnetPaths.psoPrewarmCacheDir)
    try fm.createDirectory(at: psoDir.appendingPathComponent("grba"), withIntermediateDirectories: true)
    try Data("pso".utf8).write(to: psoDir.appendingPathComponent("grba/a.bin"))
    try Data("{\"file_format_version\":\"1.0.0\",\"ICD\":{\"api_version\":\"1.4.305\",\"library_path\":\"\(GarnetPaths.sharedRadvDylibPath)\"}}\n".utf8)
        .write(to: icdURL)

    mockRunner.csrutilStatus = "System Integrity Protection status: enabled.\n"
    mockRunner.optionsIoreg = "\"csr-active-config\" = <00000000>\n"
    let rootSimEnv = HostEnvironment(sysRoot: URL(fileURLWithPath: "/"), runner: mockRunner, effectiveUID: 0)
    var refusedFullSIP = false
    do {
        try SystemDiskInstaller.checkGPUBundlesSIPWritable(
            env: rootSimEnv,
            targetPaths: [],
            removedPaths: [GarnetPaths.vulkanBundlePath],
            operation: "downgrade"
        )
    } catch SystemInstallError.preflightFailed(let msg) {
        refusedFullSIP = msg.contains("SF_RESTRICTED")
    }
    check("checkGPUBundlesSIPWritable fails closed under Full SIP when GarnetVulkan.bundle must be deleted", refusedFullSIP)

    mockRunner.csrutilStatus = "System Integrity Protection status: unknown (Custom Configuration).\n\tFilesystem Protections: disabled\n"
    mockRunner.optionsIoreg = "\"csr-active-config\" = <03000000>\n"
    let dryPrep = try DowngradeAndUpgradeBridge.prepareForLegacyDowngrade(dryRun: true, allowNonRootSandbox: true, env: env)
    check("prepareForLegacyDowngrade dryRun lists all 4 0.4.0-exclusive paths without removing them",
          !dryPrep.executed && dryPrep.dryRun && dryPrep.removedPaths.count == 4 && fm.fileExists(atPath: vkBundle.path))

    let execPrep = try DowngradeAndUpgradeBridge.prepareForLegacyDowngrade(dryRun: false, allowNonRootSandbox: true, env: env)
    check("prepareForLegacyDowngrade removes GarnetVulkan.bundle, garnet-shader-prewarm, pso-prewarm, and dangling ICD",
          execPrep.executed
          && execPrep.removedPaths.count == 4
          && !fm.fileExists(atPath: vkBundle.path)
          && !fm.fileExists(atPath: prewarmBin.path)
          && !fm.fileExists(atPath: psoDir.path)
          && !fm.fileExists(atPath: icdURL.path))

    // 7. BootKCMigrationRunner.verifyAndPurgeLegacy (without --payload) rejects mismatched 0.3.5 GarnetMetal.bundle vs 0.4.0-alpha live Garnet.kext.
    let stateURL = work.appendingPathComponent("bootkc-migration-state.json")
    let stagedState = BootKCMigrationPersistedState(
        state: .bootKCStagedPendingReboot,
        darwinMajor: 25,
        useAMFIAnchor: true,
        pendingLegacyPurgePaths: ["/Library/Extensions/Garnet.kext"],
        lastUpdatedISO8601: "2027-01-01T00:00:00Z"
    )
    try BootKCMigrator.savePersistedState(stagedState, to: stateURL.path, requireRootOwnership: false)
    let metalPlist = env.url(forSystemPath: GarnetPaths.gpuBundlesDir + "/GarnetMetal.bundle/Contents/Info.plist")
    try writeBridgeTestPlist([
        "CFBundleIdentifier": "org.garnet.metal",
        "CFBundleShortVersionString": "0.3.5",
        "CFBundleVersion": "0.3.5"
    ], to: metalPlist)
    try Data("GARNET_VERSION=0.3.5\n".utf8).write(to: env.url(forSystemPath: GarnetPaths.manifestPath))
    var rejectedStaleMetalVsLiveKext = false
    do {
        _ = try BootKCMigrationRunner.verifyAndPurgeLegacy(
            payloadURL: nil,
            dryRun: false,
            allowNonRootSandbox: true,
            env: env,
            statePath: stateURL.path
        )
    } catch BootKCMigrationError.liveVerificationFailed(let detail, _) {
        rejectedStaleMetalVsLiveKext = detail.contains("0.4.0-alpha") && detail.contains("0.3.5")
    }
    check("BootKCMigrationRunner.verifyAndPurgeLegacy without --payload blocks purging AuxKC when Data-volume GarnetMetal.bundle mismatches live Garnet.kext",
          rejectedStaleMetalVsLiveKext)
}
