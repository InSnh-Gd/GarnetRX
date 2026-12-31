import Foundation
import CryptoKit
#if canImport(GarnetCore)
import GarnetCore
#endif

private final class BootKCRootPinRecorder: @unchecked Sendable {
    var names: [String] = []
}

private final class BootKCRunnerTestMock: CommandRunning, @unchecked Sendable {
    var darwinRelease: String = "25.1.0"
    var optionsIoreg: String = "\"csr-active-config\" = <03000000>\n\"boot-args\" = \"-v amfi=0x80\"\n"
    var csrutilStatus: String = "System Integrity Protection status: unknown (Custom Configuration).\n\tKext Signing: disabled\n\tFilesystem Protections: disabled\n"
    var driverIoreg: String = ""
    var pciIoreg: String = ""
    var accelIoreg: String = ""
    var loadedKexts: String = ""
    var kmutilInspectOut: String = ""
    var kmutilInspectExit: Int32 = 0

    func run(_ executable: String, arguments: [String], environment: [String: String]? = nil) -> CommandResult {
        if executable == "/usr/sbin/sysctl", arguments == ["-n", "kern.osrelease"] {
            return CommandResult(exitCode: 0, stdout: darwinRelease + "\n", stderr: "")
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
        if executable == "/usr/bin/csrutil" {
            if arguments == ["authenticated-root", "status"] {
                return CommandResult(exitCode: 0, stdout: "Authenticated Root status: enabled\n", stderr: "")
            }
            return CommandResult(exitCode: 0, stdout: csrutilStatus, stderr: "")
        }
        if executable == "/usr/bin/kmutil" {
            if arguments.first == "showloaded" {
                return CommandResult(exitCode: 0, stdout: loadedKexts, stderr: "")
            }
            if arguments.first == "inspect" {
                return CommandResult(exitCode: kmutilInspectExit, stdout: kmutilInspectOut, stderr: "")
            }
        }
        return CommandResult(exitCode: 0, stdout: "", stderr: "")
    }
}

private func makeSyntheticBootKCRecoverEFI() -> Data {
    var d = Data(count: 0x200)
    d[0] = 0x4D; d[1] = 0x5A
    d[0x3C] = 0x80
    let pe = 0x80
    d[pe] = 0x50; d[pe + 1] = 0x45; d[pe + 2] = 0x00; d[pe + 3] = 0x00
    d[pe + 4] = 0x64; d[pe + 5] = 0x86 // x86_64
    let opt = pe + 24
    d[opt] = 0x0B; d[opt + 1] = 0x02 // PE32+
    d[opt + 68] = 10; d[opt + 69] = 0 // EFI Application
    return d
}

private func writeSyntheticBootKCKext(
    at dir: URL,
    bundleID: String,
    execName: String,
    markBootKCLateBind: Bool
) throws {
    let fm = FileManager.default
    try fm.createDirectory(at: dir.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
    var dict: [String: Any] = [
        "CFBundleIdentifier": bundleID,
        "CFBundleExecutable": execName,
        "CFBundleVersion": "0.3.0"
    ]
    if markBootKCLateBind {
        dict["GarnetBootKCLateBind"] = true
    }
    let plistData = try PropertyListSerialization.data(fromPropertyList: dict, format: .xml, options: 0)
    try plistData.write(to: dir.appendingPathComponent("Contents/Info.plist"))
    try Data("dummy-kext-\(execName)".utf8).write(to: dir.appendingPathComponent("Contents/MacOS/\(execName)"))
}

private func makeMigrationFixturePlist(
    bootArgs: String = "-v keepsyms=1 alcid=11 amfi=0x80 garnet-aux=0 garnet-auxkc=1 rdna4-debug=1 rdna4bringup=1 garnet-pat-wc=1 garnet-uabi-gate=0",
    csrBytes: [UInt8] = [0x03, 0x00, 0x00, 0x00],
    includeLilu: Bool = true,
    includeUEFIRecoverBug: Bool = true,
    includeMidSlotGarnetAndTail: Bool = false
) throws -> Data {
    var kernelAdd: [[String: Any]] = []
    if includeLilu {
        kernelAdd.append([
            "Arch": "x86_64",
            "BundlePath": "Lilu.kext",
            "Enabled": true,
            "ExecutablePath": "Contents/MacOS/Lilu",
            "MaxKernel": "",
            "MinKernel": "",
            "PlistPath": "Contents/Info.plist"
        ])
    }
    kernelAdd.append([
        "Arch": "x86_64",
        "BundlePath": "SMCGarnetGPU.kext",
        "Enabled": true,
        "ExecutablePath": "Contents/MacOS/SMCGarnetGPU",
        "MaxKernel": "",
        "MinKernel": "",
        "PlistPath": "Contents/Info.plist"
    ])
    kernelAdd.append([
        "Arch": "x86_64",
        "BundlePath": "VirtualSMC.kext",
        "Enabled": true,
        "ExecutablePath": "Contents/MacOS/VirtualSMC",
        "MaxKernel": "",
        "MinKernel": "",
        "PlistPath": "Contents/Info.plist"
    ])
    kernelAdd.append([
        "Arch": "x86_64",
        "BundlePath": "RDNA4Bringup.kext",
        "Enabled": true,
        "ExecutablePath": "Contents/MacOS/RDNA4Bringup",
        "MaxKernel": "",
        "MinKernel": "",
        "PlistPath": "Contents/Info.plist"
    ])
    if includeMidSlotGarnetAndTail {
        kernelAdd.append([
            "Arch": "x86_64",
            "BundlePath": "GarnetAccel.kext",
            "Enabled": true,
            "ExecutablePath": "Contents/MacOS/GarnetAccel",
            "MaxKernel": "25.99.99",
            "MinKernel": "25.0.0",
            "PlistPath": "Contents/Info.plist"
        ])
        kernelAdd.append([
            "Arch": "x86_64",
            "BundlePath": "AppleALC.kext",
            "Enabled": true,
            "ExecutablePath": "Contents/MacOS/AppleALC",
            "MaxKernel": "",
            "MinKernel": "",
            "PlistPath": "Contents/Info.plist"
        ])
    }

    var drivers: [[String: Any]] = [
        [
            "Arguments": "",
            "Comment": "OpenRuntime",
            "Enabled": true,
            "LoadEarly": false,
            "Path": "OpenRuntime.efi"
        ]
    ]
    if includeUEFIRecoverBug {
        drivers.append([
            "Arguments": "",
            "Comment": "Misplaced recovery driver",
            "Enabled": true,
            "LoadEarly": false,
            "Path": "GarnetRecover.efi"
        ])
    }

    let bootDict: [String: Any] = [
        "boot-args": bootArgs,
        "csr-active-config": Data(csrBytes)
    ]
    let nvramDict: [String: Any] = [
        "Add": [OpenCoreValidator.nvramBootGUID: bootDict],
        "Delete": [OpenCoreValidator.nvramBootGUID: ["boot-args"]]
    ]
    let root: [String: Any] = [
        "Kernel": ["Add": kernelAdd],
        "Misc": ["Tools": [[String: Any]]()],
        "UEFI": ["Drivers": drivers],
        "NVRAM": nvramDict
    ]
    return try PropertyListSerialization.data(fromPropertyList: root, format: .xml, options: 0)
}

private func makeValidBootKCDigests(includeHDAU: Bool = false) -> [BootKCPayloadDigest] {
    let h1 = BootKCMigrator.sha256Hex(of: Data("pcibarcompat-bin".utf8))
    let h2 = BootKCMigrator.sha256Hex(of: Data("garnet-core-bin".utf8))
    let h3 = BootKCMigrator.sha256Hex(of: Data("garnet-accel-bin".utf8))
    var digests = [
        BootKCPayloadDigest(artifactName: "GarnetPCIBarCompat.kext", expectedSHA256: h1, actualSHA256: h1),
        BootKCPayloadDigest(artifactName: "Garnet.kext", expectedSHA256: h2, actualSHA256: h2),
        BootKCPayloadDigest(artifactName: "GarnetAccel.kext", expectedSHA256: h3, actualSHA256: h3)
    ]
    if includeHDAU {
        let h4 = BootKCMigrator.sha256Hex(of: Data("garnet-hdau-bin".utf8))
        digests.append(BootKCPayloadDigest(artifactName: "GarnetHDAU.kext", expectedSHA256: h4, actualSHA256: h4))
    }
    return digests
}

func runBootKCMigratorTests(tempRoot: URL, check: (String, Bool) -> Void) throws {
    let fm = FileManager.default
    let workDir = tempRoot.appendingPathComponent("bootkc-migrator")
    try fm.createDirectory(at: workDir, withIntermediateDirectories: true)

    // 1. Darwin major version gating + Darwin 24 UNTESTED / RELEASE-BLOCKING warning.
    let d24 = try? BootKCMigrator.validateDarwinMajor(24)
    let d25 = try? BootKCMigrator.validateDarwinMajor(25)
    let parsed24 = try? BootKCMigrator.parseDarwinMajor(from: "24.6.0")
    let parsed25 = try? BootKCMigrator.parseDarwinMajor(from: "25.1.0")
    let warn24 = BootKCMigrator.darwin24UntestedWarning(for: 24)
    let warn25 = BootKCMigrator.darwin24UntestedWarning(for: 25)
    check("BootKCMigrator accepts Darwin 24/25 and flags Darwin 24 as UNTESTED / RELEASE-BLOCKING",
          d24 == "macOS 15 Sequoia" && d25 == "macOS 26 Tahoe"
          && parsed24 == 24 && parsed25 == 25
          && (warn24?.contains("UNTESTED / RELEASE-BLOCKING") ?? false)
          && warn25 == nil)

    var rejected23 = false
    do { _ = try BootKCMigrator.validateDarwinMajor(23) }
    catch BootKCMigrationError.unsupportedDarwinVersion(23) { rejected23 = true }
    var rejected26 = false
    do { _ = try BootKCMigrator.validateDarwinMajor(26) }
    catch BootKCMigrationError.unsupportedDarwinVersion(26) { rejected26 = true }
    var rejectedBadRelease = false
    do { _ = try BootKCMigrator.parseDarwinMajor(from: "24.beta.0") }
    catch BootKCMigrationError.invalidDarwinRelease(_) { rejectedBadRelease = true }
    check("BootKCMigrator rejects Darwin 23, Darwin 26, and malformed release strings",
          rejected23 && rejected26 && rejectedBadRelease)

    // 2. Regression: GarnetRecover.efi goes into Misc.Tools (matching OpenCoreValidator) and disables erroneous UEFI.Drivers entry.
    let fixturePlist = try makeMigrationFixturePlist(includeMidSlotGarnetAndTail: true)
    let patchStage1 = try BootKCMigrator.patchOpenCoreConfig(
        fixturePlist,
        useAMFIAnchor: true,
        includeOptionalHDAUKext: false,
        csrPolicy: .preserveExisting
    )
    let decodedObj = try PropertyListSerialization.propertyList(from: patchStage1.patchedPlistData, options: [], format: nil)
    let decodedRoot = decodedObj as? [String: Any]
    let miscTools = ((decodedRoot?["Misc"] as? [String: Any])?["Tools"] as? [[String: Any]]) ?? []
    let recoverTool = miscTools.first(where: { ($0["Path"] as? String) == OpenCoreValidator.recoverToolFilename })
    let uefiDrivers = ((decodedRoot?["UEFI"] as? [String: Any])?["Drivers"] as? [[String: Any]]) ?? []
    let uefiRecover = uefiDrivers.first(where: { ($0["Path"] as? String) == OpenCoreValidator.recoverToolFilename })
    let uefiDiffRecorded = patchStage1.diffs.contains(where: { $0.keyPath == "UEFI.Drivers" })
    check("BootKCMigrator writes GarnetRecover.efi to Misc.Tools and disables misplaced UEFI.Drivers entry",
          patchStage1.miscTools == [OpenCoreValidator.recoverToolFilename]
          && (recoverTool?["Enabled"] as? Bool) == true
          && (recoverTool?["RealPath"] as? Bool) == true
          && (recoverTool?["TextMode"] as? Bool) == true
          && (recoverTool?["FullNvramAccess"] as? Bool) == true
          && (recoverTool?["Auxiliary"] as? Bool) == false
          && (recoverTool?["Name"] as? String) == OpenCoreValidator.recoverToolDisplayName
          && (uefiRecover?["Enabled"] as? Bool) == false
          && patchStage1.disabledUEFIRecoverDrivers == [OpenCoreValidator.recoverToolFilename]
          && uefiDiffRecorded)

    // 3. Regression: Full ordered Kernel.Add insertion + no GarnetAudio.kext + optional GarnetHDAU.kext + MinKernel=24.0.0.
    let patchWithHDAU = try BootKCMigrator.patchOpenCoreConfig(
        fixturePlist,
        useAMFIAnchor: true,
        includeOptionalHDAUKext: true,
        csrPolicy: .preserveExisting
    )
    let kernelAdd = ((decodedRoot?["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
    let retiredEntry = kernelAdd.first(where: { ($0["BundlePath"] as? String) == "RDNA4Bringup.kext" })
    let garnetCoreBoundsOK = kernelAdd.filter {
        let bp = ($0["BundlePath"] as? String) ?? ""
        return bp == "GarnetPCIBarCompat.kext" || bp == "Garnet.kext" || bp == "GarnetAccel.kext"
    }.allSatisfy {
        ($0["MinKernel"] as? String) == "24.0.0"
        && ($0["MaxKernel"] as? String) == "25.99.99"
        && ($0["Enabled"] as? Bool) == true
    }
    let noPhantomAudio = !patchStage1.kernelAddOrder.contains("GarnetAudio.kext")
        && !patchWithHDAU.kernelAddOrder.contains("GarnetAudio.kext")
    check("BootKCMigrator inserts ordered Kernel.Add preserving user kexts, disables retired kexts, omits GarnetAudio, supports optional GarnetHDAU, and keeps MinKernel=24.0.0",
          patchStage1.kernelAddOrder == [
              "Lilu.kext", "AMFIAnchor.kext", "GarnetAnchorInjector.kext",
              "VirtualSMC.kext", "SMCGarnetGPU.kext", "RDNA4Bringup.kext",
              "GarnetPCIBarCompat.kext", "Garnet.kext", "GarnetAccel.kext",
              "AppleALC.kext"
          ]
          && patchWithHDAU.kernelAddOrder == [
              "Lilu.kext", "AMFIAnchor.kext", "GarnetAnchorInjector.kext",
              "VirtualSMC.kext", "SMCGarnetGPU.kext", "RDNA4Bringup.kext",
              "GarnetPCIBarCompat.kext", "Garnet.kext", "GarnetHDAU.kext", "GarnetAccel.kext",
              "AppleALC.kext"
          ]
          && (retiredEntry?["Enabled"] as? Bool) == false
          && garnetCoreBoundsOK
          && noPhantomAudio)

    // Fail closed when Lilu.kext is absent in AMFIAnchor mode.
    let noLiluPlist = try makeMigrationFixturePlist(includeLilu: false)
    var rejectedNoLilu = false
    do {
        _ = try BootKCMigrator.patchOpenCoreConfig(noLiluPlist, useAMFIAnchor: true, csrPolicy: .preserveExisting)
    } catch BootKCMigrationError.missingRequiredLiluEntry {
        rejectedNoLilu = true
    }
    check("BootKCMigrator fails closed when Lilu.kext is missing in AMFIAnchor mode", rejectedNoLilu)

    // 4. Regression: Allowlist boot-arg scrubbing removes amfi=0x80, garnet-aux*, legacy rdna4-* and preserves all others.
    let scrubbed = BootKCMigrator.scrubBootArgs(
        "-v alcid=11 amfi=0x80 garnet-aux=0 garnet-auxkc=1 rdna4-debug=1 rdna4bringup=1 garnet-pat-wc=1 garnet-uabi-gate=0 keepsyms=1"
    )
    check("BootKCMigrator allowlist-scrubs amfi/garnet-aux/legacy rdna4 boot-args while preserving all other tokens",
          scrubbed.after == "-v alcid=11 garnet-pat-wc=1 garnet-uabi-gate=0 keepsyms=1"
          && scrubbed.removed == ["amfi=0x80", "garnet-aux=0", "garnet-auxkc=1", "rdna4-debug=1", "rdna4bringup=1"]
          && scrubbed.preserved == ["-v", "alcid=11", "garnet-pat-wc=1", "garnet-uabi-gate=0", "keepsyms=1"])

    // 5. Regression: Three-step state machine never sets csr=0 in Step 1 or Step 2, and enforces strict progression.
    let espReady = BootKCESPRecoveryState(recoverEFIPresent: true, dualSlotRollbackBackupPresent: true)
    let step1Plan = try BootKCMigrator.planStep1StageBootKC(BootKCStep1Input(
        darwinMajor: 24,
        currentCSRConfig: 0x0003,
        payloadDigests: makeValidBootKCDigests(includeHDAU: false),
        useAMFIAnchor: true,
        includeOptionalHDAUKext: false,
        espRecovery: espReady,
        openCoreConfigData: fixturePlist,
        currentState: .notStarted,
        dryRun: true
    ))
    let step1Decoded = try PropertyListSerialization.propertyList(
        from: step1Plan.openCorePatch!.patchedPlistData, options: [], format: nil
    ) as? [String: Any]
    let step1BootDict = ((step1Decoded?["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any]
    let step1CSRData = step1BootDict?["csr-active-config"] as? Data
    check("Step 1 stages BootKC, preserves CSR (never sets 0x00000000), marks legacy pending purge, and requires reboot",
          step1Plan.fromState == .notStarted
          && step1Plan.nextState.state == .bootKCStagedPendingReboot
          && step1Plan.requiresReboot
          && step1Plan.openCorePatch?.csrAfterHex == "03000000"
          && step1CSRData == Data([0x03, 0x00, 0x00, 0x00])
          && !step1Plan.steps.contains(where: { $0.kind == .tightenSip || $0.kind == .purgeLegacyAuxKC })
          && step1Plan.nextState.pendingLegacyPurgePaths.contains(GarnetPaths.auxKCPath)
          && (step1Plan.darwin24UntestedWarning?.contains("UNTESTED / RELEASE-BLOCKING") ?? false))

    // Step 2: verify armed + purge legacy while CSR 0x0002 is still unlocked; never sets csr=0.
    let step2Plan = try BootKCMigrator.planStep2VerifyAndPurgeLegacy(BootKCStep2Input(
        persistedState: step1Plan.nextState,
        currentCSRConfig: 0x0003,
        liveVerification: BootKCLiveVerification(
            bootKCLateBindStatus: "armed",
            accelVerdict: "ARMED",
            garnetTier: "display-only",
            legacyAuxKCPresent: true
        ),
        dryRun: true
    ))
    check("Step 2 verifies armed BootKC, purges legacy AuxKC with 0x0002 unlocked, never tightens SIP, and requires reboot",
          step2Plan.fromState == .bootKCStagedPendingReboot
          && step2Plan.nextState.state == .legacyPurgedPendingReboot
          && step2Plan.requiresReboot
          && step2Plan.openCorePatch == nil
          && step2Plan.steps.contains(where: { $0.kind == .purgeLegacyAuxKC })
          && !step2Plan.steps.contains(where: { $0.kind == .tightenSip })
          && step2Plan.nextState.pendingLegacyPurgePaths.isEmpty)

    // Step 3: only after legacy purged + Garnet,Tier=full + armed, tighten csr to 0x00000000 and scrub boot-args.
    let step3Plan = try BootKCMigrator.planStep3TightenFullSIP(BootKCStep3Input(
        persistedState: step2Plan.nextState,
        liveVerification: BootKCLiveVerification(
            bootKCLateBindStatus: "armed",
            accelVerdict: "ARMED",
            garnetTier: "full",
            legacyAuxKCPresent: false
        ),
        espRecovery: espReady,
        openCoreConfigData: step1Plan.openCorePatch!.patchedPlistData,
        dryRun: true
    ))
    let step3Decoded = try PropertyListSerialization.propertyList(
        from: step3Plan.openCorePatch!.patchedPlistData, options: [], format: nil
    ) as? [String: Any]
    let step3Nvram = step3Decoded?["NVRAM"] as? [String: Any]
    let step3BootDict = (step3Nvram?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any]
    let step3Del = (step3Nvram?["Delete"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String] ?? []
    check("Step 3 tightens CSR to 00000000 and scrubs legacy boot-args only after Tier full and legacy purge",
          step3Plan.fromState == .legacyPurgedPendingReboot
          && step3Plan.nextState.state == .completed
          && step3Plan.requiresReboot
          && step3Plan.openCorePatch?.csrAfterHex == "00000000"
          && (step3BootDict?["csr-active-config"] as? Data) == Data([0x00, 0x00, 0x00, 0x00])
          && (step3BootDict?["boot-args"] as? String) == "-v keepsyms=1 alcid=11 garnet-pat-wc=1 garnet-uabi-gate=0"
          && step3Del.contains("csr-active-config")
          && step3Del.contains("boot-args"))

    // 6. Illegal step-skipping and cross-step merging must be rejected.
    let initialPersisted = BootKCMigrationPersistedState(state: .notStarted, darwinMajor: 25)
    var rejectedSkip1To2 = false
    do {
        _ = try BootKCMigrator.planStep2VerifyAndPurgeLegacy(BootKCStep2Input(
            persistedState: initialPersisted,
            currentCSRConfig: 0x0003,
            liveVerification: BootKCLiveVerification(bootKCLateBindStatus: "armed", accelVerdict: "ARMED")
        ))
    } catch BootKCMigrationError.invalidStateTransition(expected: .bootKCStagedPendingReboot, actual: .notStarted, action: _) {
        rejectedSkip1To2 = true
    }

    var rejectedSkipToStep3FromStart = false
    do {
        _ = try BootKCMigrator.planStep3TightenFullSIP(BootKCStep3Input(
            persistedState: initialPersisted,
            liveVerification: BootKCLiveVerification(bootKCLateBindStatus: "armed", accelVerdict: "ARMED", garnetTier: "full", legacyAuxKCPresent: false),
            espRecovery: espReady,
            openCoreConfigData: fixturePlist
        ))
    } catch BootKCMigrationError.invalidStateTransition(expected: .legacyPurgedPendingReboot, actual: .notStarted, action: _) {
        rejectedSkipToStep3FromStart = true
    }

    var rejectedSkipStep2 = false
    do {
        _ = try BootKCMigrator.planStep3TightenFullSIP(BootKCStep3Input(
            persistedState: step1Plan.nextState,
            liveVerification: BootKCLiveVerification(bootKCLateBindStatus: "armed", accelVerdict: "ARMED", garnetTier: "full", legacyAuxKCPresent: false),
            espRecovery: espReady,
            openCoreConfigData: fixturePlist
        ))
    } catch BootKCMigrationError.invalidStateTransition(expected: .legacyPurgedPendingReboot, actual: .bootKCStagedPendingReboot, action: _) {
        rejectedSkipStep2 = true
    }

    var rejectedCrossStepMerge = false
    do {
        try BootKCMigrator.validateStepOrder(kinds: [.preflightVerify, .verifyRollbackSlot, .stageBootKCKexts, .tightenSip])
    } catch BootKCMigrationError.invalidStepOrder(_) {
        rejectedCrossStepMerge = true
    }
    check("BootKCMigrator rejects illegal state skips and cross-step merging",
          rejectedSkip1To2 && rejectedSkipToStep3FromStart && rejectedSkipStep2 && rejectedCrossStepMerge)

    // 7. Missing 0x0002 bit blocks legacy purge; failed live verification halts with GarnetRecover.efi rollback guidance.
    var rejectedStep1LockedCSR = false
    do {
        _ = try BootKCMigrator.planStep1StageBootKC(BootKCStep1Input(
            darwinMajor: 25,
            currentCSRConfig: 0x00000000,
            payloadDigests: makeValidBootKCDigests(),
            espRecovery: espReady,
            openCoreConfigData: fixturePlist
        ))
    } catch BootKCMigrationError.sfRestrictedBlocksLegacyPurge(_, _) {
        rejectedStep1LockedCSR = true
    }

    var rejectedStep2LockedCSR = false
    do {
        _ = try BootKCMigrator.planStep2VerifyAndPurgeLegacy(BootKCStep2Input(
            persistedState: step1Plan.nextState,
            currentCSRConfig: 0x00000000,
            liveVerification: BootKCLiveVerification(bootKCLateBindStatus: "armed", accelVerdict: "ARMED")
        ))
    } catch BootKCMigrationError.sfRestrictedBlocksLegacyPurge(_, _) {
        rejectedStep2LockedCSR = true
    }

    var rejectedUnarmedBootKC = false
    do {
        _ = try BootKCMigrator.planStep2VerifyAndPurgeLegacy(BootKCStep2Input(
            persistedState: step1Plan.nextState,
            currentCSRConfig: 0x0003,
            liveVerification: BootKCLiveVerification(bootKCLateBindStatus: "failed", accelVerdict: "ARMED")
        ))
    } catch BootKCMigrationError.liveVerificationFailed(detail: _, rollbackGuidance: let guidance) {
        rejectedUnarmedBootKC = guidance.contains("GarnetRecover.efi")
    }

    var rejectedDisplayOnlyTier = false
    do {
        _ = try BootKCMigrator.planStep3TightenFullSIP(BootKCStep3Input(
            persistedState: step2Plan.nextState,
            liveVerification: BootKCLiveVerification(
                bootKCLateBindStatus: "armed",
                accelVerdict: "ARMED",
                garnetTier: "display-only",
                legacyAuxKCPresent: false
            ),
            espRecovery: espReady,
            openCoreConfigData: fixturePlist
        ))
    } catch BootKCMigrationError.liveVerificationFailed(detail: _, rollbackGuidance: let guidance) {
        rejectedDisplayOnlyTier = guidance.contains("GarnetRecover.efi")
    }

    var rejectedLegacyStillPresent = false
    do {
        _ = try BootKCMigrator.planStep3TightenFullSIP(BootKCStep3Input(
            persistedState: step2Plan.nextState,
            liveVerification: BootKCLiveVerification(
                bootKCLateBindStatus: "armed",
                accelVerdict: "ARMED",
                garnetTier: "full",
                legacyAuxKCPresent: true
            ),
            espRecovery: espReady,
            openCoreConfigData: fixturePlist
        ))
    } catch BootKCMigrationError.liveVerificationFailed(detail: _, rollbackGuidance: let guidance) {
        rejectedLegacyStillPresent = guidance.contains("GarnetRecover.efi")
    }

    check("BootKCMigrator refuses legacy purge without 0x0002 and halts with GarnetRecover.efi rollback guidance on verification failure",
          rejectedStep1LockedCSR && rejectedStep2LockedCSR && rejectedUnarmedBootKC
          && rejectedDisplayOnlyTier && rejectedLegacyStillPresent)

    // 8. State JSON persistence round-trip and O_NOFOLLOW symlink refusal.
    let stateFileURL = workDir.appendingPathComponent("bootkc-migration.json")
    try BootKCMigrator.savePersistedState(step1Plan.nextState, to: stateFileURL.path, requireRootOwnership: false)
    let loadedState = try BootKCMigrator.loadPersistedState(from: stateFileURL.path, requireRootOwnership: false)

    let symlinkURL = workDir.appendingPathComponent("symlink-state.json")
    try fm.createSymbolicLink(at: symlinkURL, withDestinationURL: stateFileURL)
    var rejectedSymlinkLoad = false
    do {
        _ = try BootKCMigrator.loadPersistedState(from: symlinkURL.path, requireRootOwnership: false)
    } catch BootKCMigrationError.statePersistenceFailed(_) {
        rejectedSymlinkLoad = true
    }
    var rejectedSymlinkSave = false
    do {
        try BootKCMigrator.savePersistedState(step2Plan.nextState, to: symlinkURL.path, requireRootOwnership: false)
    } catch BootKCMigrationError.statePersistenceFailed(_) {
        rejectedSymlinkSave = true
    }
    check("BootKCMigrator persists state atomically and refuses symlink state paths via O_NOFOLLOW",
          loadedState == step1Plan.nextState && rejectedSymlinkLoad && rejectedSymlinkSave)

    // 9. Preflight payload digest mismatch, missing optional HDAU, missing ESP backup, and directory SHA256SUMS verification.
    var badDigests = makeValidBootKCDigests()
    badDigests[1] = BootKCPayloadDigest(
        artifactName: "Garnet.kext",
        expectedSHA256: badDigests[1].expectedSHA256,
        actualSHA256: String(repeating: "f", count: 64)
    )
    var rejectedHashMismatch = false
    do { _ = try BootKCMigrator.verifyPayloadBundle(digests: badDigests) }
    catch BootKCMigrationError.payloadDigestMismatch(artifact: "Garnet.kext", expected: _, actual: _) {
        rejectedHashMismatch = true
    }

    var rejectedMissingHDAU = false
    do { _ = try BootKCMigrator.verifyPayloadBundle(digests: makeValidBootKCDigests(includeHDAU: false), includeOptionalHDAUKext: true) }
    catch BootKCMigrationError.missingRequiredKext("GarnetHDAU.kext") {
        rejectedMissingHDAU = true
    }

    let payloadDir = workDir.appendingPathComponent("payload")
    for rel in [
        "GarnetPCIBarCompat.kext/Contents/MacOS/GarnetPCIBarCompat",
        "Garnet.kext/Contents/MacOS/Garnet",
        "GarnetAccel.kext/Contents/MacOS/GarnetAccel"
    ] {
        let fURL = payloadDir.appendingPathComponent(rel)
        try fm.createDirectory(at: fURL.deletingLastPathComponent(), withIntermediateDirectories: true)
        try Data("payload-\(rel)".utf8).write(to: fURL)
    }
    let sumsLines = try [
        "GarnetPCIBarCompat.kext/Contents/MacOS/GarnetPCIBarCompat",
        "Garnet.kext/Contents/MacOS/Garnet",
        "GarnetAccel.kext/Contents/MacOS/GarnetAccel"
    ].map { rel -> String in
        let hex = try PayloadVerifier.sha256Hex(fileURL: payloadDir.appendingPathComponent(rel))
        return "\(hex)  ./\(rel)"
    }.joined(separator: "\n") + "\n"
    try Data(sumsLines.utf8).write(to: payloadDir.appendingPathComponent("SHA256SUMS"))
    let dirVerified = try BootKCMigrator.verifyPayloadDirectory(payloadDir)
    check("BootKCMigrator verifies on-disk SHA256SUMS payload coverage and rejects mismatches or missing optional HDAU",
          rejectedHashMismatch && rejectedMissingHDAU && dirVerified.count == 3)

    // 10. BootKCMigrationRunner live verification parser (armed+full, armed+display-only, unarmed).
    let liveFull = BootKCMigrationRunner.parseLiveVerification(
        driverIoreg: "+-o GarnetDriver  <class GarnetDriver>\n  \"Garnet,BootKCLateBind\" = \"armed\"\n",
        pciIoreg: "+-o GFX0@0  <class IOPCIDevice>\n  \"Garnet,AccelLink\" = Yes\n  \"Garnet,Tier\" = \"full\"\n",
        accelIoreg: "+-o GarnetAccelerator  <class GarnetAccelerator>\n",
        loadedKextsOutput: "org.garnet.driver\norg.garnet.accel\n",
        legacyAuxKCPresent: false
    )
    let liveDisplayOnly = BootKCMigrationRunner.parseLiveVerification(
        driverIoreg: "+-o GarnetDriver  <class GarnetDriver>\n  \"Garnet,BootKCLateBind\" = \"armed\"\n",
        pciIoreg: "+-o GFX0@0  <class IOPCIDevice>\n  \"Garnet,AccelLink\" = Yes\n  \"Garnet,Tier\" = \"display-only\"\n",
        accelIoreg: "",
        loadedKextsOutput: "org.garnet.driver\n",
        legacyAuxKCPresent: true
    )
    let liveUnarmed = BootKCMigrationRunner.parseLiveVerification(
        driverIoreg: "",
        pciIoreg: "",
        accelIoreg: "",
        loadedKextsOutput: "",
        legacyAuxKCPresent: true
    )
    check("BootKCMigrationRunner parses live BootKC armed/full, armed/display-only, and unarmed IORegistry states",
          liveFull.isBootKCArmed && liveFull.isAccelArmed && liveFull.isTierFull && !liveFull.legacyAuxKCPresent
          && liveDisplayOnly.isBootKCArmed && liveDisplayOnly.isAccelArmed && !liveDisplayOnly.isTierFull
          && !liveUnarmed.isBootKCArmed && !liveUnarmed.isAccelArmed)

    // 11. BootKCMigrationRunner end-to-end 3-step sandbox lifecycle (stage -> purge-legacy -> tighten-sip -> reset-state).
    let runnerRoot = workDir.appendingPathComponent("runner-e2e")
    let runnerSysRoot = runnerRoot.appendingPathComponent("sysroot")
    let runnerEFIDir = runnerRoot.appendingPathComponent("EFI/OC")
    let runnerPayload = runnerRoot.appendingPathComponent("payload")
    try fm.createDirectory(at: runnerSysRoot, withIntermediateDirectories: true)
    try fm.createDirectory(at: runnerEFIDir, withIntermediateDirectories: true)
    try fm.createDirectory(at: runnerPayload.appendingPathComponent("optional"), withIntermediateDirectories: true)

    let runnerConfigURL = runnerEFIDir.appendingPathComponent("config.plist")
    try fixturePlist.write(to: runnerConfigURL)

    // Populate synthetic BootKC payload with SHA256SUMS + GarnetRecover.efi.
    try makeSyntheticBootKCRecoverEFI().write(to: runnerPayload.appendingPathComponent("optional/GarnetRecover.efi"))
    try writeSyntheticBootKCKext(
        at: runnerPayload.appendingPathComponent("optional/GarnetPCIBarCompat.kext"),
        bundleID: "org.garnet.pcibarcompat",
        execName: "GarnetPCIBarCompat",
        markBootKCLateBind: false
    )
    try writeSyntheticBootKCKext(
        at: runnerPayload.appendingPathComponent("optional/bootkc/Garnet.kext"),
        bundleID: SystemDiskInstaller.garnetBundleID,
        execName: "Garnet",
        markBootKCLateBind: true
    )
    try writeSyntheticBootKCKext(
        at: runnerPayload.appendingPathComponent("optional/bootkc/GarnetAccel.kext"),
        bundleID: SystemDiskInstaller.accelBundleID,
        execName: "GarnetAccel",
        markBootKCLateBind: true
    )
    let runnerRelFiles = [
        "optional/GarnetRecover.efi",
        "optional/GarnetPCIBarCompat.kext/Contents/Info.plist",
        "optional/GarnetPCIBarCompat.kext/Contents/MacOS/GarnetPCIBarCompat",
        "optional/bootkc/Garnet.kext/Contents/Info.plist",
        "optional/bootkc/Garnet.kext/Contents/MacOS/Garnet",
        "optional/bootkc/GarnetAccel.kext/Contents/Info.plist",
        "optional/bootkc/GarnetAccel.kext/Contents/MacOS/GarnetAccel"
    ]
    let runnerSums = try runnerRelFiles.map { rel -> String in
        let hex = try PayloadVerifier.sha256Hex(fileURL: runnerPayload.appendingPathComponent(rel))
        return "\(hex)  ./\(rel)"
    }.joined(separator: "\n") + "\n"
    try Data(runnerSums.utf8).write(to: runnerPayload.appendingPathComponent("SHA256SUMS"))

    // Seed legacy /Library/Extensions/Garnet.kext and Tier 1 GarnetMetal.bundle in sandbox sysRoot.
    let legacyGarnetExt = runnerSysRoot.appendingPathComponent("Library/Extensions/Garnet.kext")
    try fm.createDirectory(at: legacyGarnetExt, withIntermediateDirectories: true)
    try Data("legacy".utf8).write(to: legacyGarnetExt.appendingPathComponent("marker"))
    let tier1Metal = runnerSysRoot.appendingPathComponent("Library/GPUBundles/GarnetMetal.bundle")
    try fm.createDirectory(at: tier1Metal, withIntermediateDirectories: true)

    let runnerMock = BootKCRunnerTestMock()
    let runnerEnv = HostEnvironment(sysRoot: runnerSysRoot, runner: runnerMock, effectiveUID: 501)

    let status0 = BootKCMigrationRunner.collectHostStatus(env: runnerEnv, configURL: runnerConfigURL)
    let dryStage = try BootKCMigrationRunner.stageBootKC(
        configURL: runnerConfigURL,
        payloadURL: runnerPayload,
        useAMFIAnchor: true,
        includeOptionalHDAUKext: false,
        dryRun: true,
        allowNonRootSandbox: true,
        env: runnerEnv
    )
    let execStage = try BootKCMigrationRunner.stageBootKC(
        configURL: runnerConfigURL,
        payloadURL: runnerPayload,
        useAMFIAnchor: true,
        includeOptionalHDAUKext: false,
        dryRun: false,
        allowNonRootSandbox: true,
        env: runnerEnv
    )
    let espAfterStep1 = BootKCMigrationRunner.inspectESPRecovery(configURL: runnerConfigURL)

    // Simulate reboot with BootKC armed (before legacy purge).
    runnerMock.driverIoreg = "+-o GarnetDriver <class GarnetDriver>\n  \"Garnet,BootKCLateBind\" = \"armed\"\n"
    runnerMock.pciIoreg = "+-o GFX0@0 <class IOPCIDevice>\n  \"Garnet,AccelLink\" = Yes\n  \"Garnet,Tier\" = \"display-only\"\n"
    runnerMock.loadedKexts = "org.garnet.driver\norg.garnet.accel\n"

    let statusAfterStep1 = BootKCMigrationRunner.collectHostStatus(env: runnerEnv, configURL: runnerConfigURL)
    // An AuxKC that cannot be listed may hold third-party kexts: nothing may be removed.
    let auxKC = runnerSysRoot.appendingPathComponent(String(GarnetPaths.auxKCPath.dropFirst()))
    try fm.createDirectory(at: auxKC.deletingLastPathComponent(), withIntermediateDirectories: true)
    try Data("aux".utf8).write(to: auxKC)
    var unlisted: [Bool] = []
    for (exit, output) in [(Int32(1), ""), (Int32(0), "org.garnet.driver, not a plist")] {
        runnerMock.kmutilInspectExit = exit
        runnerMock.kmutilInspectOut = output
        var threw = false
        do {
            _ = try BootKCMigrationRunner.verifyAndPurgeLegacy(
                dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true, env: runnerEnv)
        } catch { threw = true }
        unlisted.append(threw && fm.fileExists(atPath: auxKC.path) && fm.fileExists(atPath: legacyGarnetExt.path))
    }
    check("legacy purge aborts, changing nothing, when the AuxKC cannot be listed", unlisted == [true, true])
    runnerMock.kmutilInspectExit = 0
    runnerMock.kmutilInspectOut = ""
    try fm.removeItem(at: auxKC)

    let execPurge = try BootKCMigrationRunner.verifyAndPurgeLegacy(
        payloadURL: nil,
        dryRun: false,
        verifyCodeSignatures: false,
        allowNonRootSandbox: true,
        env: runnerEnv
    )

    // Simulate second reboot: legacy gone, Garnet,Tier=full.
    runnerMock.pciIoreg = "+-o GFX0@0 <class IOPCIDevice>\n  \"Garnet,AccelLink\" = Yes\n  \"Garnet,Tier\" = \"full\"\n"
    let statusAfterStep2 = BootKCMigrationRunner.collectHostStatus(env: runnerEnv, configURL: runnerConfigURL)
    let execTighten = try BootKCMigrationRunner.tightenFullSIP(
        configURL: runnerConfigURL,
        dryRun: false,
        allowNonRootSandbox: true,
        env: runnerEnv
    )
    let statusFinal = BootKCMigrationRunner.collectHostStatus(env: runnerEnv, configURL: runnerConfigURL)
    let resetRemoved = try BootKCMigrationRunner.resetPersistedState(allowNonRootSandbox: true, env: runnerEnv)
    let statusReset = BootKCMigrationRunner.collectHostStatus(env: runnerEnv, configURL: runnerConfigURL)

    check("BootKCMigrationRunner executes full 3-step sandbox flow, purges legacy kexts, tightens CSR, and resets state cleanly",
          status0.nextAction == .stageBootKC
          && !dryStage.executed && dryStage.nextState.state == .bootKCStagedPendingReboot
          && execStage.executed && execStage.nextState.state == .bootKCStagedPendingReboot
          && espAfterStep1.recoverEFIPresent && espAfterStep1.dualSlotRollbackBackupPresent
          && fm.fileExists(atPath: runnerEFIDir.appendingPathComponent("Kexts/Garnet.kext/Contents/Info.plist").path)
          && statusAfterStep1.nextAction == .verifyAndPurgeLegacy
          && execPurge.executed && execPurge.nextState.state == .legacyPurgedPendingReboot
          && !fm.fileExists(atPath: legacyGarnetExt.path)
          && statusAfterStep2.nextAction == .tightenFullSIP
          && execTighten.executed && execTighten.nextState.state == .completed
          && statusFinal.nextAction == .completed
          && resetRemoved && statusReset.state == .notStarted)

    // 12. BootKCMigrateCLIArgs parsing (including --no-codesign-verify and --allow-untrusted-payload).
    let cliSt = try BootKCMigrateCLIArgs.parse(["status", "--config", "/Volumes/EFI", "--json"])
    let cliStage = try BootKCMigrateCLIArgs.parse(["stage", "--config", "/Volumes/EFI", "--payload", "/tmp/p", "--dry-run", "--without-hdau"])
    let cliStageOverrides = try BootKCMigrateCLIArgs.parse([
        "stage", "--config", "/Volumes/EFI", "--no-codesign-verify", "--allow-untrusted-payload"
    ])
    let cliPurge = try BootKCMigrateCLIArgs.parse(["purge-legacy", "--dry-run", "--json"])
    let cliTighten = try BootKCMigrateCLIArgs.parse(["tighten-sip", "--config", "/Volumes/EFI", "--dry-run"])
    let cliReset = try BootKCMigrateCLIArgs.parse(["reset-state", "--json"])
    var rejectedMissingCfg = false
    do { _ = try BootKCMigrateCLIArgs.parse(["stage", "--dry-run"]) }
    catch BootKCMigrateCLIArgsError.invalid(_) { rejectedMissingCfg = true }
    var rejectedBadSub = false
    do { _ = try BootKCMigrateCLIArgs.parse(["bogus"]) }
    catch BootKCMigrateCLIArgsError.invalid(_) { rejectedBadSub = true }
    check("BootKCMigrateCLIArgs parses all subcommands and rejects missing --config or unknown subcommands",
          cliSt == .status(configPath: "/Volumes/EFI", sysRoot: nil, json: true)
          && cliStage == .stage(
              configPath: "/Volumes/EFI",
              payloadPath: "/tmp/p",
              useAMFIAnchor: true,
              includeOptionalHDAUKext: false,
              dryRun: true,
              sysRoot: nil,
              noCodesignVerify: false,
              allowUntrustedPayload: false,
              allowNonRootSandbox: false,
              json: false
          )
          && cliStageOverrides == .stage(
              configPath: "/Volumes/EFI",
              payloadPath: nil,
              useAMFIAnchor: true,
              includeOptionalHDAUKext: nil,
              dryRun: false,
              sysRoot: nil,
              noCodesignVerify: true,
              allowUntrustedPayload: true,
              allowNonRootSandbox: false,
              json: false
          )
          && cliPurge == .purgeLegacy(
              payloadPath: nil,
              dryRun: true,
              sysRoot: nil,
              noCodesignVerify: false,
              allowUntrustedPayload: false,
              allowNonRootSandbox: false,
              json: true
          )
          && cliTighten == .tightenSip(
              configPath: "/Volumes/EFI",
              dryRun: true,
              sysRoot: nil,
              allowNonRootSandbox: false,
              json: false
          )
          && cliReset == .resetState(sysRoot: nil, allowNonRootSandbox: false, json: true)
          && rejectedMissingCfg && rejectedBadSub)

    // 13. BootKCMigrationRunner Root-CA pin pinned Root CA validation before copying to EFI/OC/Kexts/.
    let rootPin = GarnetPinnedRootAnchor(
        rootCertDER: Data(repeating: 0x30, count: 128),
        rootSPKIDER: Data(repeating: 0x55, count: 294),
        rootSKIDHex: "0102030405060708090a0b0c0d0e0f1011121314"
    )
    let rootPinEFIRoot = workDir.appendingPathComponent("rootpin-efi/EFI/OC")
    try fm.createDirectory(at: rootPinEFIRoot.appendingPathComponent("Kexts"), withIntermediateDirectories: true)
    let rootPinConfig = rootPinEFIRoot.appendingPathComponent("config.plist")
    try makeMigrationFixturePlist().write(to: rootPinConfig)

    let rootPinSysRoot = workDir.appendingPathComponent("rootpin-sysroot")
    try fm.createDirectory(at: rootPinSysRoot, withIntermediateDirectories: true)
    let rootPinEnv = HostEnvironment(sysRoot: rootPinSysRoot, runner: runnerMock, effectiveUID: 501)

    // Missing GarnetAnchorInjector.kext when pinned -> fails before mutating EFI/OC/Kexts/.
    var rejectedMissingInj = false
    do {
        _ = try BootKCMigrationRunner.stageBootKC(
            configURL: rootPinConfig,
            payloadURL: runnerPayload,
            useAMFIAnchor: true,
            includeOptionalHDAUKext: false,
            dryRun: false,
            verifyCodeSignatures: true,
            allowNonRootSandbox: true,
            expectedRootAnchor: rootPin,
            signerChainVerifier: { _, _ in },
            env: rootPinEnv
        )
    } catch BootKCMigrationError.payloadVerificationFailed(_) {
        rejectedMissingInj = true
    }

    // Add valid GarnetAnchorInjector.kext matching rootPin SPKI + SKID to a copy of runnerPayload.
    let rootPinPayload = workDir.appendingPathComponent("rootpin-payload")
    try fm.copyItem(at: runnerPayload, to: rootPinPayload)
    let injDir = rootPinPayload.appendingPathComponent("optional/GarnetAnchorInjector.kext/Contents")
    try fm.createDirectory(at: injDir, withIntermediateDirectories: true)
    let skidData = Data([0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a,
                         0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14])
    func writeInjPlist(spki: Data) throws {
        let p: [String: Any] = [
            "CFBundleIdentifier": "org.garnet.anchor-injector",
            "OSBundleRequired": "Root",
            "OSBundleLibraries": ["org.b00t0x.AMFIAnchor": "0.1.0"],
            "IOKitPersonalities": [
                "org.garnet.anchor-injector": [
                    "CFBundleIdentifier": "org.b00t0x.AMFIAnchor",
                    "IOClass": "AMFIAnchorProvider",
                    "AMFIAnchorConfig": [
                        "SchemaVersion": 1,
                        "Anchors": [
                            "org.garnet.code-signing": [
                                "Enabled": true,
                                "SPKI": spki,
                                "SKID": skidData
                            ]
                        ]
                    ]
                ]
            ]
        ]
        try PropertyListSerialization.data(fromPropertyList: p, format: .xml, options: 0)
            .write(to: injDir.appendingPathComponent("Info.plist"))
    }

    // SPKI-swapped injector -> rejected before copying anything to EFI/OC/Kexts/.
    try writeInjPlist(spki: Data(repeating: 0xAA, count: 294))
    var rejectedSwappedInj = false
    do {
        _ = try BootKCMigrationRunner.stageBootKC(
            configURL: rootPinConfig,
            payloadURL: rootPinPayload,
            useAMFIAnchor: true,
            includeOptionalHDAUKext: false,
            dryRun: false,
            verifyCodeSignatures: true,
            allowNonRootSandbox: true,
            expectedRootAnchor: rootPin,
            signerChainVerifier: { _, _ in },
            env: rootPinEnv
        )
    } catch BootKCMigrationError.payloadVerificationFailed(_) {
        rejectedSwappedInj = true
    }

    // Valid injector + failing BootKC kext signer chain -> rejected before copying anything to EFI/OC/Kexts/.
    try writeInjPlist(spki: rootPin.rootSPKIDER)
    var rejectedBadBootKCSigner = false
    do {
        _ = try BootKCMigrationRunner.stageBootKC(
            configURL: rootPinConfig,
            payloadURL: rootPinPayload,
            useAMFIAnchor: true,
            includeOptionalHDAUKext: false,
            dryRun: false,
            verifyCodeSignatures: true,
            allowNonRootSandbox: true,
            expectedRootAnchor: rootPin,
            signerChainVerifier: { url, _ in
                if url.lastPathComponent == "Garnet.kext" {
                    throw PayloadVerifyError.failed("wrong signer on BootKC Garnet.kext")
                }
            },
            env: rootPinEnv
        )
    } catch BootKCMigrationError.payloadVerificationFailed(_) {
        rejectedBadBootKCSigner = true
    }
    // Valid injector + failing AMFIAnchor.kext signer chain -> rejected before copying anything to EFI/OC/Kexts/.
    let amfiPayloadDir = rootPinPayload.appendingPathComponent("optional/AMFIAnchor.kext/Contents/MacOS")
    try fm.createDirectory(at: amfiPayloadDir, withIntermediateDirectories: true)
    let amfiPlist: [String: Any] = [
        "CFBundleIdentifier": "org.b00t0x.AMFIAnchor",
        "CFBundleExecutable": "AMFIAnchor",
        "CFBundleVersion": "0.1.0"
    ]
    try PropertyListSerialization.data(fromPropertyList: amfiPlist, format: .xml, options: 0)
        .write(to: rootPinPayload.appendingPathComponent("optional/AMFIAnchor.kext/Contents/Info.plist"))
    try Data("amfi-bin".utf8).write(to: amfiPayloadDir.appendingPathComponent("AMFIAnchor"))
    var rejectedBadAMFISigner = false
    do {
        _ = try BootKCMigrationRunner.stageBootKC(
            configURL: rootPinConfig,
            payloadURL: rootPinPayload,
            useAMFIAnchor: true,
            includeOptionalHDAUKext: false,
            dryRun: false,
            verifyCodeSignatures: true,
            allowNonRootSandbox: true,
            expectedRootAnchor: rootPin,
            signerChainVerifier: { url, _ in
                if url.lastPathComponent == "AMFIAnchor.kext" {
                    throw PayloadVerifyError.failed("wrong signer on AMFIAnchor.kext")
                }
            },
            env: rootPinEnv
        )
    } catch BootKCMigrationError.payloadVerificationFailed(_) {
        rejectedBadAMFISigner = true
    }
    let nothingCopiedBeforePass = !fm.fileExists(atPath: rootPinEFIRoot.appendingPathComponent("Kexts/Garnet.kext").path)
        && !fm.fileExists(atPath: rootPinEFIRoot.appendingPathComponent("Kexts/AMFIAnchor.kext").path)

    // Valid injector + passing signer chain (same Root CA as 0.3.2b3 -> 0.3.2 upgrade) -> succeeds and verifies all staged BootKC kexts!
    try Data("synthetic-recover-p7s".utf8)
        .write(to: rootPinPayload.appendingPathComponent("optional/GarnetRecover.efi.p7s"))
    let bootKCRecorder = BootKCRootPinRecorder()
    let userKextPlist = rootPinPayload.appendingPathComponent("optional/bootkc/Garnet.kext/Contents/Info.plist")
    let verifiedKextPlist = try Data(contentsOf: userKextPlist)
    var verifiedRecoverEFI = false
    let stagedPinned = try BootKCMigrationRunner.stageBootKC(
        configURL: rootPinConfig,
        payloadURL: rootPinPayload,
        useAMFIAnchor: true,
        includeOptionalHDAUKext: false,
        dryRun: false,
        verifyCodeSignatures: true,
        allowNonRootSandbox: true,
        expectedRootAnchor: rootPin,
        signerChainVerifier: { url, _ in
            bootKCRecorder.names.append(url.lastPathComponent)
        },
        recoverEFISignerVerifier: { _, _, _ in
            verifiedRecoverEFI = true
            // Everything is verified now. The payload folder belongs to the user, who changes a kext in it.
            try? Data("attacker".utf8).write(to: userKextPlist)
        },
        env: rootPinEnv
    )
    let stagedKextPlist = rootPinEFIRoot.appendingPathComponent("Kexts/Garnet.kext/Contents/Info.plist")
    check("BootKC staging ignores payload files changed after verification",
          (try? Data(contentsOf: stagedKextPlist)) == verifiedKextPlist)
    try verifiedKextPlist.write(to: userKextPlist)
    let verifiedNames = bootKCRecorder.names
    check("BootKCMigrationRunner validates pinned Root CA SPKI/SKID + BootKC kext & AMFIAnchor signer chain before mutating EFI/OC/Kexts/",
          rejectedMissingInj
          && rejectedSwappedInj
          && rejectedBadBootKCSigner
          && rejectedBadAMFISigner
          && nothingCopiedBeforePass
          && stagedPinned.executed
          && verifiedRecoverEFI
          && verifiedNames.contains("GarnetPCIBarCompat.kext")
          && verifiedNames.contains("Garnet.kext")
          && verifiedNames.contains("GarnetAccel.kext")
          && verifiedNames.contains("AMFIAnchor.kext")
          && fm.fileExists(atPath: rootPinEFIRoot.appendingPathComponent("Kexts/GarnetAnchorInjector.kext/Contents/Info.plist").path))

    // 10. stageBootKC stages optional SMCGarnetGPU.kext (when Lilu + VirtualSMC enabled), emits cross-version
    //     GarnetMetal.bundle warning, and verifyAndPurgeLegacy checks GarnetVulkan.bundle when referenced by ICD.
    let smcStageWork = workDir.appendingPathComponent("smc-crossver-stage")
    try fm.createDirectory(at: smcStageWork, withIntermediateDirectories: true)
    let smcStagePayload = smcStageWork.appendingPathComponent("payload")
    try fm.copyItem(at: rootPinPayload, to: smcStagePayload)
    try Data("GARNET_VERSION=0.4.0-alpha\nBUILD_UTC=2026-12-30T12:00:00Z\n".utf8)
        .write(to: smcStagePayload.appendingPathComponent("MANIFEST.txt"))
    let smcKextDir = smcStagePayload.appendingPathComponent("optional/SMCGarnetGPU.kext/Contents")
    try fm.createDirectory(at: smcKextDir.appendingPathComponent("MacOS"), withIntermediateDirectories: true)
    let smcInfo: [String: Any] = [
        "CFBundleIdentifier": "org.garnet.smc",
        "CFBundleExecutable": "SMCGarnetGPU",
        "OSBundleLibraries": [
            "as.vit9696.Lilu": "1.7.2",
            "as.vit9696.VirtualSMC": "1.3.8"
        ]
    ]
    try PropertyListSerialization.data(fromPropertyList: smcInfo, format: .xml, options: 0)
        .write(to: smcKextDir.appendingPathComponent("Info.plist"))
    try Data("smc-exec".utf8).write(to: smcKextDir.appendingPathComponent("MacOS/SMCGarnetGPU"))

    let smcStageEFI = smcStageWork.appendingPathComponent("EFI/OC")
    try fm.createDirectory(at: smcStageEFI.appendingPathComponent("Kexts"), withIntermediateDirectories: true)
    let smcStageConfig = smcStageEFI.appendingPathComponent("config.plist")
    try makeMigrationFixturePlist().write(to: smcStageConfig)

    let smcStageSysRoot = smcStageWork.appendingPathComponent("sysroot")
    try fm.createDirectory(at: smcStageSysRoot, withIntermediateDirectories: true)
    let smcStageEnv = HostEnvironment(sysRoot: smcStageSysRoot, runner: runnerMock, effectiveUID: 501)
    // Simulate older 0.3.5 GarnetMetal.bundle installed on host.
    try fm.createDirectory(at: smcStageEnv.url(forSystemPath: GarnetPaths.gpuBundlesDir + "/GarnetMetal.bundle"), withIntermediateDirectories: true)
    let oldManifestURL = smcStageEnv.url(forSystemPath: GarnetPaths.manifestPath)
    try fm.createDirectory(at: oldManifestURL.deletingLastPathComponent(), withIntermediateDirectories: true)
    try Data("GARNET_VERSION=0.3.5\nBUILD_UTC=2026-12-01T00:00:00Z\n".utf8).write(to: oldManifestURL)

    let smcStageRes = try BootKCMigrationRunner.stageBootKC(
        configURL: smcStageConfig,
        payloadURL: smcStagePayload,
        useAMFIAnchor: true,
        includeOptionalHDAUKext: false,
        dryRun: false,
        verifyCodeSignatures: true,
        allowNonRootSandbox: true,
        expectedRootAnchor: rootPin,
        signerChainVerifier: { _, _ in },
        recoverEFISignerVerifier: { _, _, _ in },
        env: smcStageEnv
    )
    let patchedDict = try PropertyListSerialization.propertyList(
        from: Data(contentsOf: smcStageConfig),
        options: [],
        format: nil
    ) as? [String: Any]
    let patchedAdd = ((patchedDict?["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
    let smcEntryInPlist = patchedAdd.first(where: { ($0["BundlePath"] as? String) == "SMCGarnetGPU.kext" })
    check("BootKCMigrationRunner.stageBootKC stages SMCGarnetGPU.kext and emits cross-version GarnetMetal.bundle warning",
          smcStageRes.executed
          && smcStageRes.bootKCKextsToStage.contains("SMCGarnetGPU.kext")
          && fm.fileExists(atPath: smcStageEFI.appendingPathComponent("Kexts/SMCGarnetGPU.kext/Contents/Info.plist").path)
          && (smcEntryInPlist?["Enabled"] as? Bool) == true
          && smcStageRes.message.contains("WARNING: installed userspace GPU bundles")
          && smcStageRes.message.contains("0.3.5")
          && smcStageRes.message.contains("0.4.0-alpha"))

    // verifyAndPurgeLegacy (without --payload) fails closed if radeon_icd.x86_64.json references GarnetVulkan.bundle
    // but GarnetVulkan.bundle is missing.
    let vkIcdURL = smcStageEnv.url(forSystemPath: GarnetPaths.vulkanICDPath)
    try fm.createDirectory(at: vkIcdURL.deletingLastPathComponent(), withIntermediateDirectories: true)
    try Data("{\"ICD\":{\"library_path\":\"/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib\"}}".utf8)
        .write(to: vkIcdURL)
    let armedMock = BootKCRunnerTestMock()
    armedMock.driverIoreg = "\"Garnet,BootKCLateBind\" = \"armed\""
    armedMock.pciIoreg = "+-o GFX0@0\n  \"Garnet,AccelLink\" = Yes\n  \"Garnet,Tier\" = \"full\"\n"
    armedMock.accelIoreg = "+-o GarnetAccelerator"
    armedMock.loadedKexts = "org.garnet.driver\norg.garnet.accel\n"
    let armedEnv = HostEnvironment(sysRoot: smcStageSysRoot, runner: armedMock, effectiveUID: 501)
    var rejectedMissingVkBundle = false
    do {
        _ = try BootKCMigrationRunner.verifyAndPurgeLegacy(
            payloadURL: nil,
            dryRun: false,
            allowNonRootSandbox: true,
            env: armedEnv
        )
    } catch BootKCMigrationError.liveVerificationFailed(let detail, _) {
        rejectedMissingVkBundle = detail.contains("GarnetVulkan.bundle")
    }
    check("BootKCMigrationRunner.verifyAndPurgeLegacy verifies GarnetVulkan.bundle presence when referenced by radeon_icd.x86_64.json",
          rejectedMissingVkBundle)
}
