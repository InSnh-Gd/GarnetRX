import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

private final class VideoSelfcheckMockRunner: CommandRunning, @unchecked Sendable {
    var bootArgs = "amfi=0x80\n"
    var driverIoreg = """
    +-o GarnetDriver  <class GarnetDriver>
      "Garnet,BootState" = "ARMED"
      "Garnet,BootReason" = "ok"
      "Garnet,WebKitMmapHook" = Yes
      "Garnet,WebKitMmapStatus" = "installed"
      "Garnet,IRQFaults" = 0
    """
    var accelIoreg = """
    +-o GarnetAccelerator  <class GarnetAccelerator>
      "Garnet,DisplayActive" = Yes
      "IODVDBundleName" = "GarnetVADriver"
      "IOGVACodec" = "AMDVCN2"
      "IOGVAHEVCDecode" = "1"
      "IOGVAHEVCEncode" = "1"
    """
    var pciIoreg = """
    +-o GFX0@0  <class IOPCIDevice, id 0x100000100>
      +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>
    """
    var agdcIoreg = "+-o GarnetAGDC  <class AppleGraphicsDeviceControl>\n"
    var pluginkitStdout = "+    org.garnet.app.videodecoder(0.2.1)\n"
    var vcnCtlStdout = """
    accel vcnctl status:
      S_prefix                : 3 (0-dw clean / 24-dw@Eng0/1)
      S_workload              : 1 (SMU video mask active: 1)
      S_vt_enable             : 1 (RDNA4N_INFO_VT_ENABLED)
      S_vt_xpc_mmap           : 1 (VTDecoderXPCService mmap hook)
      VCN probe mask / DPG    : 0x1 / 1
      mmap hook allows/vtxpc  : 12 / 4
    """
    var smokeExitCode: Int32 = 0
    var smokeStdout = "PASS decode h264,hevc10,vp9,av1\nPASS encode h264,hevc,av1\n"
    var smokeStderr = ""
    var driverIoregAfterSmoke: String?
    var didRunSmoke = false
    var lastSmokeEnv: [String: String]?
    var calls: [(exe: String, args: [String])] = []

    func run(_ executable: String, arguments: [String], environment: [String: String]?) -> CommandResult {
        calls.append((executable, arguments))
        if executable == "/usr/sbin/sysctl" && arguments.contains("kern.bootargs") {
            return CommandResult(exitCode: 0, stdout: bootArgs, stderr: "")
        }
        if executable == "/usr/sbin/ioreg" {
            if arguments.contains("GarnetDriver") {
                let text = (didRunSmoke ? driverIoregAfterSmoke : nil) ?? driverIoreg
                return CommandResult(exitCode: 0, stdout: text, stderr: "")
            }
            if arguments.contains("GarnetAccelerator") {
                return CommandResult(exitCode: 0, stdout: accelIoreg, stderr: "")
            }
            if arguments.contains("IOPCIDevice") {
                return CommandResult(exitCode: 0, stdout: pciIoreg, stderr: "")
            }
            if arguments.contains("GarnetAGDC") {
                return CommandResult(exitCode: 0, stdout: agdcIoreg, stderr: "")
            }
            return CommandResult(exitCode: 0, stdout: "", stderr: "")
        }
        if executable == "/usr/bin/pluginkit" {
            return CommandResult(exitCode: 0, stdout: pluginkitStdout, stderr: "")
        }
        if executable.hasSuffix("/garnettest") && arguments == ["accel", "vcnctl", "status"] {
            return CommandResult(exitCode: 0, stdout: vcnCtlStdout, stderr: "")
        }
        if executable.hasSuffix("/native-bundle-check") {
            return CommandResult(exitCode: 0, stdout: "PASS load-only verification\n", stderr: "")
        }
        if executable.hasSuffix("/mtlprobe-direct") {
            return CommandResult(
                exitCode: 0,
                stdout: "PASS compute 1\nPASS quad 1\nPASS sysdraw 1\nPASS windowserver-lut 1\nTOTAL 4\n",
                stderr: ""
            )
        }
        if executable.hasSuffix("/garnet-vt-smoke") {
            didRunSmoke = true
            lastSmokeEnv = environment
            return CommandResult(exitCode: smokeExitCode, stdout: smokeStdout, stderr: smokeStderr)
        }
        return CommandResult(exitCode: 0, stdout: "", stderr: "")
    }
}

private func seedVADriverAndSharedRadv(in sysRoot: URL, mode: Int = 0o755, plistMode: Int = 0o644) throws {
    let fm = FileManager.default
    let vaBundle = sysRoot.appendingPathComponent("Library/GPUBundles/GarnetVADriver.bundle")
    try? fm.removeItem(at: vaBundle)
    try fm.createDirectory(at: vaBundle.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
    try fm.createDirectory(at: vaBundle.appendingPathComponent("Contents/Resources"), withIntermediateDirectories: true)
    let plist = """
    <?xml version="1.0" encoding="UTF-8"?>
    <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
    <plist version="1.0"><dict>
    <key>CFBundleIdentifier</key><string>org.garnet.GarnetVADriver</string>
    <key>CFBundleExecutable</key><string>GarnetVADriver</string>
    <key>CFBundleVersion</key><string>0.2.1</string>
    </dict></plist>
    """
    let plistURL = vaBundle.appendingPathComponent("Contents/Info.plist")
    let exeURL = vaBundle.appendingPathComponent("Contents/MacOS/GarnetVADriver")
    try plist.write(to: plistURL, atomically: true, encoding: .utf8)
    try Data("vadriver-macho".utf8).write(to: exeURL)
    try fm.setAttributes([.posixPermissions: mode], ofItemAtPath: vaBundle.path)
    try fm.setAttributes([.posixPermissions: mode], ofItemAtPath: vaBundle.appendingPathComponent("Contents").path)
    try fm.setAttributes([.posixPermissions: mode], ofItemAtPath: vaBundle.appendingPathComponent("Contents/MacOS").path)
    try fm.setAttributes([.posixPermissions: mode], ofItemAtPath: exeURL.path)
    try fm.setAttributes([.posixPermissions: plistMode], ofItemAtPath: plistURL.path)

    let sharedRadv = sysRoot.appendingPathComponent("Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib")
    try fm.createDirectory(at: sharedRadv.deletingLastPathComponent(), withIntermediateDirectories: true)
    try Data("shared-radv".utf8).write(to: sharedRadv)

    let vtBridge = sysRoot.appendingPathComponent("Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/libgarnetvt.dylib")
    try fm.createDirectory(at: vtBridge.deletingLastPathComponent(), withIntermediateDirectories: true)
    try Data("vt-bridge".utf8).write(to: vtBridge)
}

func runHardwareVideoSelfcheckTests(tempRoot: URL, check: (String, Bool) -> Void) throws {
    let fm = FileManager.default
    let work = tempRoot.appendingPathComponent("hardware-video-selfcheck")
    try fm.createDirectory(at: work, withIntermediateDirectories: true)

    // 1. Pure vcnctl status parser.
    let parsedVcn = HardwareVideoSelfcheck.parseVcnCtlStatus("""
    accel vcnctl status:
      S_vt_enable             : 1 (RDNA4N_INFO_VT_ENABLED)
      S_vt_xpc_mmap           : 1 (VTDecoderXPCService mmap hook)
      VCN probe mask / DPG    : 0x1 / 1
      mmap hook allows/vtxpc  : 19 / 5
    """)
    check("parseVcnCtlStatus parses VCN probe mask, DPG, VT, and MACF counters",
          parsedVcn.probeMask == 1 && parsedVcn.dpgEnabled == true && parsedVcn.vtEnabled == true
          && parsedVcn.vtXpcMmapEnabled == true && parsedVcn.mmapAllows == 19 && parsedVcn.mmapVtXpcAllows == 5)
    let parsedEmpty = HardwareVideoSelfcheck.parseVcnCtlStatus("")
    check("parseVcnCtlStatus returns nil fields on empty output",
          parsedEmpty.probeMask == nil && parsedEmpty.vtEnabled == nil)

    // 2. Pure MACF root/mode ownership policy evaluator.
    let dirOk = HardwareVideoSelfcheck.evaluateBundleEntryMode(
        uid: 0, gid: 0, mode: 0o040755, isDirectory: true, isExecutable: false, requireRoot: true
    )
    let plistOk = HardwareVideoSelfcheck.evaluateBundleEntryMode(
        uid: 0, gid: 0, mode: 0o100644, isDirectory: false, isExecutable: false, requireRoot: true
    )
    let nonRootBad = HardwareVideoSelfcheck.evaluateBundleEntryMode(
        uid: 501, gid: 20, mode: 0o100755, isDirectory: false, isExecutable: true, requireRoot: true
    )
    let groupWritableBad = HardwareVideoSelfcheck.evaluateBundleEntryMode(
        uid: 0, gid: 0, mode: 0o100775, isDirectory: false, isExecutable: true, requireRoot: true
    )
    let worldWritableBad = HardwareVideoSelfcheck.evaluateBundleEntryMode(
        uid: 0, gid: 0, mode: 0o100646, isDirectory: false, isExecutable: false, requireRoot: true
    )
    let unreadableBad = HardwareVideoSelfcheck.evaluateBundleEntryMode(
        uid: 0, gid: 0, mode: 0o100700, isDirectory: false, isExecutable: true, requireRoot: true
    )
    check("evaluateBundleEntryMode enforces root:wheel and non-group/world-writable 0755/0644 modes",
          dirOk.ok && plistOk.ok && !nonRootBad.ok && !groupWritableBad.ok && !worldWritableBad.ok && !unreadableBad.ok)

    // 3. Pure live video smoke output parser.
    let smokeOk = HardwareVideoSelfcheck.parseVideoSmokeOutput("PASS decode h264,hevc10,vp9,av1\nPASS encode h264,hevc,av1\n")
    let smokeMissingEnc = HardwareVideoSelfcheck.parseVideoSmokeOutput("PASS decode h264\n")
    let smokeFail = HardwareVideoSelfcheck.parseVideoSmokeOutput("PASS decode h264\nFAIL encode hevc\n")
    check("parseVideoSmokeOutput requires decode and encode PASS with zero FAIL lines",
          smokeOk.passed && smokeOk.decodePassed && smokeOk.encodePassed
          && !smokeMissingEnc.passed && !smokeFail.passed)

    // 4. Pure kernel VCN/GVA/MACF policy checks.
    let healthyPolicy = HardwareVideoSelfcheck.evaluateKernelVideoPolicy(
        bootArgs: "amfi=0x80",
        driverIoreg: "\"Garnet,BootState\" = \"ARMED\"\n\"Garnet,WebKitMmapStatus\" = \"installed\"\n",
        accelIoreg: "\"IODVDBundleName\" = \"GarnetVADriver\"\n\"IOGVAHEVCDecode\" = \"1\"\n\"IOGVAHEVCEncode\" = \"1\"\n",
        vcnCtl: parsedVcn,
        requireFullStack: true
    )
    check("evaluateKernelVideoPolicy passes when VCN 5.0, GVA decode/encode, and MACF allowlist are active",
          healthyPolicy.vcnCheck.status == .pass && healthyPolicy.gvaMacfCheck.status == .pass
          && healthyPolicy.vcnActive && healthyPolicy.mmhubActive && healthyPolicy.gvaActive && healthyPolicy.macfActive)

    let hevc10Policy = HardwareVideoSelfcheck.evaluateKernelVideoPolicy(
        bootArgs: "amfi=0x80",
        driverIoreg: "\"Garnet,BootState\" = \"ARMED\"\n\"Garnet,WebKitMmapStatus\" = \"installed\"\n",
        accelIoreg: "\"IODVDBundleName\" = \"GarnetVADriver\"\n\"IOGVAHEVCDecode\" = \"2\"\n\"IOGVAHEVCEncode\" = \"2\"\n",
        vcnCtl: parsedVcn,
        requireFullStack: true
    )
    check("evaluateKernelVideoPolicy accepts 10-bit OSString values (\"2\") for IOGVAHEVCDecode/Encode",
          hevc10Policy.gvaMacfCheck.status == .pass && hevc10Policy.gvaActive)

    let gvaOffPolicy = HardwareVideoSelfcheck.evaluateKernelVideoPolicy(
        bootArgs: "garnet-gva=0",
        driverIoreg: "\"Garnet,BootState\" = \"ARMED\"\n\"Garnet,WebKitMmapStatus\" = \"installed\"\n",
        accelIoreg: "\"Garnet,DisplayActive\" = Yes\n",
        vcnCtl: parsedVcn,
        requireFullStack: true
    )
    check("evaluateKernelVideoPolicy skips GVA/MACF cleanly when garnet-gva=0 kill-switch is set",
          gvaOffPolicy.vcnCheck.status == .pass && gvaOffPolicy.gvaMacfCheck.status == .skipped && gvaOffPolicy.gvaDisabledByBootArg)

    let vcnOffPolicy = HardwareVideoSelfcheck.evaluateKernelVideoPolicy(
        bootArgs: "garnet-vcn=0",
        driverIoreg: "\"Garnet,BootState\" = \"ARMED\"\n",
        accelIoreg: "",
        vcnCtl: nil,
        requireFullStack: true
    )
    check("evaluateKernelVideoPolicy skips VCN and GVA when garnet-vcn=0 kill-switch is set",
          vcnOffPolicy.vcnCheck.status == .skipped && vcnOffPolicy.gvaMacfCheck.status == .skipped && vcnOffPolicy.vcnDisabledByBootArg)

    let macfBrokenPolicy = HardwareVideoSelfcheck.evaluateKernelVideoPolicy(
        bootArgs: "",
        driverIoreg: "\"Garnet,BootState\" = \"ARMED\"\n\"Garnet,WebKitMmapStatus\" = \"slide-mismatch\"\n",
        accelIoreg: "\"IODVDBundleName\" = \"GarnetVADriver\"\n\"IOGVAHEVCDecode\" = \"1\"\n\"IOGVAHEVCEncode\" = \"1\"\n",
        vcnCtl: parsedVcn,
        requireFullStack: true
    )
    check("evaluateKernelVideoPolicy fails closed when Garnet,WebKitMmapStatus is not installed",
          macfBrokenPolicy.gvaMacfCheck.status == .fail && !macfBrokenPolicy.macfActive)

    let nonVaGvaMacfPolicy = HardwareVideoSelfcheck.evaluateKernelVideoPolicy(
        bootArgs: "amfi=0x80",
        driverIoreg: "\"Garnet,BootState\" = \"ARMED\"\n\"Garnet,WebKitMmapStatus\" = \"installed\"\n",
        accelIoreg: "\"Garnet,DisplayActive\" = Yes\n",
        vcnCtl: nil,
        requireFullStack: false
    )
    check("evaluateKernelVideoPolicy warns (not fails) when requireFullStack is false with MACF installed and no IODVDBundleName",
          nonVaGvaMacfPolicy.gvaMacfCheck.status == .warn && nonVaGvaMacfPolicy.macfActive && !nonVaGvaMacfPolicy.gvaActive
          && nonVaGvaMacfPolicy.vcnCheck.status == .warn)

    // 5. Full selfcheck with smoke binary absent -> gracefully skips smoke, passes overall.
    let sysRoot = work.appendingPathComponent("sysroot")
    try seedVADriverAndSharedRadv(in: sysRoot)
    let appExtDir = sysRoot.appendingPathComponent("Applications/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex")
    try fm.createDirectory(at: appExtDir, withIntermediateDirectories: true)
    let mock = VideoSelfcheckMockRunner()
    let env = HostEnvironment(sysRoot: sysRoot, runner: mock, effectiveUID: 501)

    let repAbsentSmoke = HardwareVideoSelfcheck.run(env: env, runLiveSmoke: true, requireFullStack: true, environment: [:])
    check("HardwareVideoSelfcheck passes and gracefully skips smoke when vt-run test binary is absent",
          repAbsentSmoke.passed && repAbsentSmoke.vcnActive && repAbsentSmoke.gvaActive
          && repAbsentSmoke.macfAllowlistActive && repAbsentSmoke.vaDriverInstalled && repAbsentSmoke.vaDriverOwnershipModeOK
          && repAbsentSmoke.mediaExtension.enabled && repAbsentSmoke.smokeTestStatus == .skipped)

    // 6. Live smoke binary present + IRQFaults == 0 -> smoke PASS and vt-run env wired.
    let smokeBin = sysRoot.appendingPathComponent("Library/Application Support/Garnet/native/garnet-vt-smoke")
    try fm.createDirectory(at: smokeBin.deletingLastPathComponent(), withIntermediateDirectories: true)
    try Data("#!/bin/sh\nexit 0\n".utf8).write(to: smokeBin)
    try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: smokeBin.path)
    let repLiveOk = HardwareVideoSelfcheck.run(env: env, runLiveSmoke: true, requireFullStack: true, environment: [:])
    let bridgePath = sysRoot.appendingPathComponent("Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/libgarnetvt.dylib").path
    check("HardwareVideoSelfcheck runs live decode+encode smoke with vt-run env and checks IRQFaults==0",
          repLiveOk.passed && repLiveOk.smokeTestStatus == .pass
          && repLiveOk.irqFaultsBefore == 0 && repLiveOk.irqFaultsAfter == 0
          && mock.lastSmokeEnv?["GARNET_VT"] == "1"
          && mock.lastSmokeEnv?["DYLD_INSERT_LIBRARIES"] == bridgePath)

    // 7. Live smoke binary triggers IRQFaults > 0 -> FAIL.
    mock.didRunSmoke = false
    mock.driverIoregAfterSmoke = """
    +-o GarnetDriver  <class GarnetDriver>
      "Garnet,BootState" = "ARMED"
      "Garnet,WebKitMmapStatus" = "installed"
      "Garnet,IRQFaults" = 2
    """
    let repFault = HardwareVideoSelfcheck.run(env: env, runLiveSmoke: true, requireFullStack: true, environment: [:])
    check("HardwareVideoSelfcheck fails when live video smoke causes IRQFaults > 0",
          !repFault.passed && repFault.smokeTestStatus == .fail && repFault.irqFaultsAfter == 2)
    mock.driverIoregAfterSmoke = nil
    mock.didRunSmoke = false

    // 8. Group/world-writable GarnetVADriver.bundle fails ownership/mode check and VerifyManager.
    try fm.setAttributes(
        [.posixPermissions: 0o775],
        ofItemAtPath: sysRoot.appendingPathComponent("Library/GPUBundles/GarnetVADriver.bundle/Contents/MacOS/GarnetVADriver").path
    )
    let repBadPerm = HardwareVideoSelfcheck.run(env: env, runLiveSmoke: false, requireFullStack: true, environment: [:])
    check("HardwareVideoSelfcheck fails when GarnetVADriver executable is group-writable",
          !repBadPerm.passed && !repBadPerm.vaDriverOwnershipModeOK)
    let verBadPerm = VerifyManager.run(vmLoadOnly: false, videoOnly: false, env: env, environment: [:])
    check("VerifyManager native mode fails when installed GarnetVADriver.bundle has insecure MACF permissions",
          !verBadPerm.passed && verBadPerm.videoSelfcheck?.vaDriverOwnershipModeOK == false)

    // 9. Duplicate bundled libvulkan_radeon.dylib inside GarnetVADriver.bundle fails selfcheck.
    try seedVADriverAndSharedRadv(in: sysRoot)
    let dupRadv = sysRoot.appendingPathComponent("Library/GPUBundles/GarnetVADriver.bundle/Contents/Resources/libvulkan_radeon.dylib")
    try Data("dup".utf8).write(to: dupRadv)
    let repDup = HardwareVideoSelfcheck.run(env: env, runLiveSmoke: false, requireFullStack: true, environment: [:])
    check("HardwareVideoSelfcheck rejects duplicate libvulkan_radeon.dylib inside GarnetVADriver.bundle",
          !repDup.passed && !repDup.vaDriverOwnershipModeOK)
    try fm.removeItem(at: dupRadv)

    // 10. VerifyManager --video mode passes on healthy full stack.
    let verVideo = VerifyManager.run(vmLoadOnly: false, videoOnly: true, env: env, environment: [:])
    check("VerifyManager videoOnly mode passes on healthy video stack",
          verVideo.passed && verVideo.mode == "video" && verVideo.videoSelfcheck?.passed == true)

    // 11. Non-VA-GVA / v0.2.0 host (GarnetVADriver.bundle absent, MACF installed, no IODVDBundleName) warns and passes native verify.
    let noVaSysRoot = work.appendingPathComponent("sysroot-no-vadriver")
    try fm.createDirectory(at: noVaSysRoot, withIntermediateDirectories: true)
    let noVaMock = VideoSelfcheckMockRunner()
    noVaMock.accelIoreg = "+-o GarnetAccelerator  <class GarnetAccelerator>\n  \"Garnet,DisplayActive\" = Yes\n"
    let noVaEnv = HostEnvironment(sysRoot: noVaSysRoot, runner: noVaMock, effectiveUID: 501)
    let noVaVideoRep = HardwareVideoSelfcheck.run(env: noVaEnv, runLiveSmoke: false, requireFullStack: false, environment: [:])
    let noVaVerify = VerifyManager.run(vmLoadOnly: false, videoOnly: false, env: noVaEnv, environment: [:])
    let noVaGvaCheck = noVaVideoRep.checks.first(where: { $0.id == "kernel-gva-macf" })
    check("VerifyManager native mode passes with degraded warning on non-VA-GVA host when MACF is installed",
          noVaVideoRep.passed && noVaVideoRep.degraded && noVaGvaCheck?.status == .warn
          && noVaVerify.passed && noVaVerify.videoSelfcheck?.passed == true)
}
