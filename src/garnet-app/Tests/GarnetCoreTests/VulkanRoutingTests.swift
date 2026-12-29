import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

private final class VulkanMockRunner: CommandRunning, @unchecked Sendable {
    var steamRunning: Bool = false
    var allowDyldEntitlement: Bool = false
    var launchctlEnv: [String: String] = [:]
    var calls: [(exe: String, args: [String])] = []

    func run(_ executable: String, arguments: [String], environment: [String: String]? = nil) -> CommandResult {
        calls.append((executable, arguments))
        if executable == "/usr/bin/pgrep" && arguments == ["-x", "steam_osx"] {
            return CommandResult(exitCode: steamRunning ? 0 : 1, stdout: steamRunning ? "12345\n" : "", stderr: "")
        }
        if executable == "/bin/launchctl" {
            guard let sub = arguments.first else {
                return CommandResult(exitCode: 0, stdout: "", stderr: "")
            }
            switch sub {
            case "setenv" where arguments.count >= 3:
                launchctlEnv[arguments[1]] = arguments[2]
                return CommandResult(exitCode: 0, stdout: "", stderr: "")
            case "unsetenv" where arguments.count >= 2:
                launchctlEnv.removeValue(forKey: arguments[1])
                return CommandResult(exitCode: 0, stdout: "", stderr: "")
            case "getenv" where arguments.count >= 2:
                let val = launchctlEnv[arguments[1]] ?? ""
                return CommandResult(exitCode: 0, stdout: val.isEmpty ? "" : val + "\n", stderr: "")
            default:
                return CommandResult(exitCode: 0, stdout: "", stderr: "")
            }
        }
        if executable == "/usr/bin/codesign" {
            if arguments.contains("--entitlements") {
                if allowDyldEntitlement {
                    let xml = """
                    <?xml version="1.0" encoding="UTF-8"?>
                    <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
                    <plist version="1.0"><dict>
                    <key>com.apple.security.cs.allow-dyld-environment-variables</key><true/>
                    <key>com.apple.security.cs.disable-library-validation</key><true/>
                    </dict></plist>
                    """
                    return CommandResult(exitCode: 0, stdout: xml, stderr: "Executable=/mock/wineloader\n")
                } else {
                    let xml = """
                    <?xml version="1.0" encoding="UTF-8"?>
                    <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
                    <plist version="1.0"><dict>
                    <key>com.apple.security.cs.disable-library-validation</key><true/>
                    </dict></plist>
                    """
                    return CommandResult(exitCode: 0, stdout: xml, stderr: "Executable=/mock/wineloader\n")
                }
            }
            if arguments.contains("-dvv") {
                return CommandResult(
                    exitCode: 0,
                    stdout: "",
                    stderr: "CodeDirectory v=20500 size=1024 flags=0x10000(runtime) hashes=1+7\n"
                )
            }
        }
        return CommandResult(exitCode: 0, stdout: "", stderr: "")
    }
}

/// Builds a minimal valid 64-bit Mach-O binary containing `LC_LOAD_DYLIB` commands for read-only classifier tests.
private func makeSyntheticMachO64(loadedDylibs: [String]) -> Data {
    var cmds = Data()
    for dylib in loadedDylibs {
        let nameBytes = Array(dylib.utf8) + [0]
        let rawSize = 24 + nameBytes.count
        let alignedSize = (rawSize + 7) & ~7
        var cmd = Data(count: alignedSize)
        func writeU32(_ off: Int, _ v: UInt32) {
            cmd[off] = UInt8(v & 0xFF)
            cmd[off + 1] = UInt8((v >> 8) & 0xFF)
            cmd[off + 2] = UInt8((v >> 16) & 0xFF)
            cmd[off + 3] = UInt8((v >> 24) & 0xFF)
        }
        writeU32(0, 0x0000000C) // LC_LOAD_DYLIB
        writeU32(4, UInt32(alignedSize))
        writeU32(8, 24) // dylib.name.offset
        writeU32(12, 2) // timestamp
        writeU32(16, 0x00010000) // current_version
        writeU32(20, 0x00010000) // compatibility_version
        for (i, b) in nameBytes.enumerated() {
            cmd[24 + i] = b
        }
        cmds.append(cmd)
    }

    var header = Data(count: 32)
    func writeHdrU32(_ off: Int, _ v: UInt32) {
        header[off] = UInt8(v & 0xFF)
        header[off + 1] = UInt8((v >> 8) & 0xFF)
        header[off + 2] = UInt8((v >> 16) & 0xFF)
        header[off + 3] = UInt8((v >> 24) & 0xFF)
    }
    writeHdrU32(0, 0xFEEDFACF) // MH_MAGIC_64
    writeHdrU32(4, 0x01000007) // CPU_TYPE_X86_64
    writeHdrU32(8, 3)          // CPU_SUBTYPE_X86_64_ALL
    writeHdrU32(12, 2)         // MH_EXECUTE
    writeHdrU32(16, UInt32(loadedDylibs.count))
    writeHdrU32(20, UInt32(cmds.count))
    writeHdrU32(24, 0)
    writeHdrU32(28, 0)
    header.append(cmds)
    return header
}

private func writeSyntheticApp(
    at appURL: URL,
    bundleId: String,
    executableName: String,
    loadedDylibs: [String],
    withBundledICD: Bool = false,
    withBundledMoltenVK: Bool = false
) throws {
    let fm = FileManager.default
    try fm.createDirectory(at: appURL.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
    let plist = """
    <?xml version="1.0" encoding="UTF-8"?>
    <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
    <plist version="1.0"><dict>
    <key>CFBundleIdentifier</key><string>\(bundleId)</string>
    <key>CFBundleExecutable</key><string>\(executableName)</string>
    <key>CFBundleDisplayName</key><string>\(appURL.deletingPathExtension().lastPathComponent)</string>
    </dict></plist>
    """
    try plist.write(to: appURL.appendingPathComponent("Contents/Info.plist"), atomically: true, encoding: .utf8)
    let binURL = appURL.appendingPathComponent("Contents/MacOS/\(executableName)")
    try makeSyntheticMachO64(loadedDylibs: loadedDylibs).write(to: binURL)
    if withBundledICD {
        let icdDir = appURL.appendingPathComponent("Contents/Resources/vulkan/icd.d")
        try fm.createDirectory(at: icdDir, withIntermediateDirectories: true)
        try Data("{\"ICD\":{\"library_path\":\"../../../Frameworks/libMoltenVK.dylib\"}}\n".utf8)
            .write(to: icdDir.appendingPathComponent("MoltenVK_icd.json"))
    }
    if withBundledMoltenVK {
        let fwDir = appURL.appendingPathComponent("Contents/Frameworks")
        try fm.createDirectory(at: fwDir, withIntermediateDirectories: true)
        try Data("mvk\n".utf8).write(to: fwDir.appendingPathComponent("libMoltenVK.dylib"))
    }
}

func runVulkanRoutingTests(tempRoot: URL, check: (String, Bool) -> Void) throws {
    let fm = FileManager.default
    let root = tempRoot.appendingPathComponent("vulkan-routing-sandbox")
    let fakeHome = root.appendingPathComponent("Users/tester")
    try fm.createDirectory(at: fakeHome, withIntermediateDirectories: true)

    let runner = VulkanMockRunner()
    let env = HostEnvironment(
        sysRoot: root,
        runner: runner,
        effectiveUID: 501,
        userHomeDirectories: ["/Users/tester"]
    )

    // 1. Global session routing enable / LaunchAgent / Steam advisory / WSI mode / disable
    runner.steamRunning = true
    let enableRes = try VulkanRoutingManager.enableGlobalRouting(env: env, wsiMode: .iosurface)
    let agentURL = env.url(forSystemPath: GarnetPaths.vulkanEnvAgentPath)
    let agentPlist = try PropertyListSerialization.propertyList(
        from: Data(contentsOf: agentURL),
        options: [],
        format: nil
    ) as? [String: Any]
    check("Vulkan enable generates LaunchAgent plist calling garnetctl vulkan apply-session-env",
          enableRes.enabled
          && (agentPlist?["Label"] as? String) == GarnetPaths.vulkanEnvAgentLabel
          && (agentPlist?["ProgramArguments"] as? [String]) == [GarnetPaths.selfContainedCLIPath, "vulkan", "apply-session-env"])
    check("Vulkan enable sets VK_DRIVER_FILES, VK_ICD_FILENAMES, LIBVULKAN_PATH, VK_ADD_IMPLICIT_LAYER_PATH, and GARNET_WSI_PRESENT_MODE",
          runner.launchctlEnv["VK_DRIVER_FILES"] == GarnetPaths.vulkanICDPath
          && runner.launchctlEnv["VK_ICD_FILENAMES"] == GarnetPaths.vulkanICDPath
          && runner.launchctlEnv["LIBVULKAN_PATH"] == GarnetPaths.vulkanLoaderDylibPath
          && runner.launchctlEnv["VK_ADD_IMPLICIT_LAYER_PATH"] == GarnetPaths.vulkanImplicitLayerDir
          && runner.launchctlEnv["GARNET_WSI_PRESENT_MODE"] == "iosurface")
    check("Vulkan enable reports Steam restart advisory when steam_osx is running",
          enableRes.steamRunning && enableRes.steamRestartAdvisory != nil)

    let shadowRes = try VulkanRoutingManager.setWSIPresentMode(.vramShadow, env: env)
    check("WSI mode vram-shadow is non-experimental, reflects Full-BAR default-ON with fallbacks, and updates session env",
          shadowRes.wsiPresentMode == .vramShadow
          && !shadowRes.wsiPresentMode.isExperimental
          && !VulkanWSIPresentMode.auto.isExperimental
          && !VulkanWSIPresentMode.iosurface.isExperimental
          && !VulkanWSIPresentMode.metal.isExperimental
          && !shadowRes.wsiPresentMode.displayName.contains("Experimental")
          && shadowRes.wsiPresentMode.shortDescription.contains("Full-BAR")
          && shadowRes.wsiPresentMode.shortDescription.contains("iosurface")
          && runner.launchctlEnv["GARNET_WSI_PRESENT_MODE"] == "vram-shadow"
          && !shadowRes.message.contains("EXPERIMENTAL"))

    let disRes = try VulkanRoutingManager.disableGlobalRouting(env: env)
    check("Vulkan disable removes LaunchAgent plist and unsets all session env vars",
          !disRes.enabled
          && !fm.fileExists(atPath: agentURL.path)
          && runner.launchctlEnv.isEmpty)

    // 2. Per-app denylist exact JSON schema + zero .app mutation + protected target rejection
    let sampleApp = root.appendingPathComponent("Applications/SampleGame.app")
    try writeSyntheticApp(
        at: sampleApp,
        bundleId: "com.example.SampleGame",
        executableName: "SampleGameBin",
        loadedDylibs: ["@rpath/libvulkan.1.dylib"],
        withBundledICD: true
    )
    let beforePlistData = try Data(contentsOf: sampleApp.appendingPathComponent("Contents/Info.plist"))
    let addRes = try VulkanRoutingManager.addDenylistTarget(
        sampleApp.path,
        scope: .system,
        env: env,
        timestamp: "2026-12-03T00:00:00Z"
    )
    let rawDenylistData = try Data(contentsOf: env.url(forSystemPath: GarnetPaths.vulkanDenylistPath))
    let rawDenylistObj = try JSONSerialization.jsonObject(with: rawDenylistData) as? [String: Any]
    let deniedArr = rawDenylistObj?["denied"] as? [[String: Any]]
    let firstDenied = deniedArr?.first
    check("vulkan-denylist.json matches exact C parser schema (version=1, bundleId/executablePath/basename/addedAt)",
          (rawDenylistObj?["version"] as? Int) == 1
          && deniedArr?.count == 1
          && (firstDenied?["bundleId"] as? String) == "com.example.SampleGame"
          && (firstDenied?["executablePath"] as? String) == sampleApp.appendingPathComponent("Contents/MacOS/SampleGameBin").path
          && (firstDenied?["basename"] as? String) == "SampleGameBin"
          && (firstDenied?["addedAt"] as? String) == "2026-12-03T00:00:00Z"
          && addRes.entry.bundleId == "com.example.SampleGame")
    let afterPlistData = try Data(contentsOf: sampleApp.appendingPathComponent("Contents/Info.plist"))
    check("Adding .app to Vulkan denylist leaves .app bundle 100% unmodified",
          beforePlistData == afterPlistData)

    var rejectedWS = false
    do {
        _ = try VulkanRoutingManager.addDenylistTarget("com.apple.WindowServer", scope: .system, env: env)
    } catch {
        rejectedWS = true
    }
    check("Vulkan denylist rejects WindowServer protected target", rejectedWS)

    _ = try VulkanRoutingManager.addDenylistTarget("com.user.OnlyApp", scope: .user, env: env)
    let mergedDeny = try VulkanRoutingManager.loadDenylist(scope: .merged, env: env)
    check("Vulkan denylist merges system and user scopes cleanly",
          mergedDeny.count == 2
          && mergedDeny.contains(where: { $0.bundleId == "com.example.SampleGame" })
          && mergedDeny.contains(where: { $0.bundleId == "com.user.OnlyApp" }))

    let remRes = try VulkanRoutingManager.removeDenylistTarget("com.user.OnlyApp", scope: .user, env: env)
    check("Vulkan denylist remove removes matching target cleanly",
          remRes.removed == 1 && remRes.entries.isEmpty)

    // 3. Read-only Steam + Emulator + CrossOver scan & Mach-O classification
    let steamBase = fakeHome.appendingPathComponent("Library/Application Support/Steam")
    let steamLib = root.appendingPathComponent("SteamLib")
    try fm.createDirectory(at: steamBase.appendingPathComponent("steamapps"), withIntermediateDirectories: true)
    let libVdf = """
    "libraryfolders"
    {
    \t"0"
    \t{
    \t\t"path"\t\t"/SteamLib"
    \t}
    }
    """
    try libVdf.write(
        to: steamBase.appendingPathComponent("steamapps/libraryfolders.vdf"),
        atomically: true,
        encoding: .utf8
    )
    try writeSyntheticApp(
        at: steamLib.appendingPathComponent("steamapps/common/EuroTruck/ets2.app"),
        bundleId: "com.scssoft.ets2",
        executableName: "eurotrucks2",
        loadedDylibs: ["@executable_path/../Frameworks/libvulkan.1.dylib"],
        withBundledICD: true
    )
    try writeSyntheticApp(
        at: root.appendingPathComponent("Applications/Dolphin.app"),
        bundleId: "org.dolphin-emu.dolphin",
        executableName: "Dolphin",
        loadedDylibs: ["@rpath/libMoltenVK.dylib"],
        withBundledMoltenVK: true
    )
    try writeSyntheticApp(
        at: root.appendingPathComponent("Applications/PPSSPP.app"),
        bundleId: "org.ppsspp.ppsspp",
        executableName: "PPSSPPSDL",
        loadedDylibs: ["@executable_path/../Frameworks/libMoltenVK.dylib"],
        withBundledMoltenVK: true
    )
    let cxAppURL = root.appendingPathComponent("Applications/CrossOver.app")
    try writeSyntheticApp(
        at: cxAppURL,
        bundleId: "com.codeweavers.CrossOver",
        executableName: "CrossOver",
        loadedDylibs: ["/usr/lib/libSystem.B.dylib"]
    )
    // Populate CrossOver SharedSupport tree (read-only fixture)
    let cxShared = cxAppURL.appendingPathComponent("Contents/SharedSupport/CrossOver")
    try fm.createDirectory(at: cxShared.appendingPathComponent("bin"), withIntermediateDirectories: true)
    try fm.createDirectory(at: cxShared.appendingPathComponent("lib64"), withIntermediateDirectories: true)
    try fm.createDirectory(at: cxShared.appendingPathComponent("share"), withIntermediateDirectories: true)
    try Data("#!/usr/bin/perl\n".utf8).write(to: cxShared.appendingPathComponent("bin/wine"))
    try Data("wineloader\n".utf8).write(to: cxShared.appendingPathComponent("bin/wineloader"))
    try Data("stock-mvk\n".utf8).write(to: cxShared.appendingPathComponent("lib64/libMoltenVK.dylib"))
    try Data("wine-lib\n".utf8).write(to: cxShared.appendingPathComponent("lib64/libwine.1.dylib"))

    let scanReport = VulkanRoutingManager.scanInstalledApps(env: env)
    let ets2App = scanReport.apps.first(where: { $0.bundleId == "com.scssoft.ets2" })
    let dolphinApp = scanReport.apps.first(where: { $0.bundleId == "org.dolphin-emu.dolphin" })
    let ppssppApp = scanReport.apps.first(where: { $0.bundleId == "org.ppsspp.ppsspp" })
    let sampleScanned = scanReport.apps.first(where: { $0.bundleId == "com.example.SampleGame" })
    let cxScanned = scanReport.apps.first(where: { $0.bundleId == "com.codeweavers.CrossOver" })
    check("Read-only scan classifies Cat 1, Cat 1.5, Cat 2, Cat 3 accurately via Mach-O LC_LOAD_DYLIB",
          ets2App?.category == .cat1LibVulkan
          && dolphinApp?.category == .cat15LibVulkanPath
          && ppssppApp?.category == .cat2DirectMoltenVK
          && cxScanned?.category == .cat3WineCrossOver
          && sampleScanned?.isDenylisted == true)

    // 4. Steam localconfig.vdf override & precision strip (refuses while running; lossless round-trip)
    let vdfDir = steamBase.appendingPathComponent("userdata/42/config")
    try fm.createDirectory(at: vdfDir, withIntermediateDirectories: true)
    let vdfURL = vdfDir.appendingPathComponent("localconfig.vdf")
    let sampleVDF = """
    "UserLocalConfigStore"
    {
    \t"Software"
    \t{
    \t\t"Valve"
    \t\t{
    \t\t\t"Steam"
    \t\t\t{
    \t\t\t\t"apps"
    \t\t\t\t{
    \t\t\t\t\t"227300"
    \t\t\t\t\t{
    \t\t\t\t\t\t"LaunchOptions"\t\t"-novid -fullscreen"
    \t\t\t\t\t\t"Playtime"\t\t"123"
    \t\t\t\t\t}
    \t\t\t\t\t"730"
    \t\t\t\t\t{
    \t\t\t\t\t\t"LaunchOptions"\t\t"FOO=1 %command% -windowed"
    \t\t\t\t\t}
    \t\t\t\t}
    \t\t\t}
    \t\t}
    \t}
    }
    """
    try sampleVDF.write(to: vdfURL, atomically: true, encoding: .utf8)

    runner.steamRunning = true
    var refusedRunningSteam = false
    do {
        _ = try VulkanRoutingManager.updateSteamLocalConfig(vdfURL: vdfURL, appId: "227300", overrideEnabled: true, env: env)
    } catch VulkanRoutingError.steamRunning {
        refusedRunningSteam = true
    }
    check("Steam localconfig.vdf refuses edits while steam_osx is running", refusedRunningSteam)

    runner.steamRunning = false
    let ov1 = try VulkanRoutingManager.updateSteamLocalConfig(vdfURL: vdfURL, appId: "227300", overrideEnabled: true, env: env)
    let ov2 = try VulkanRoutingManager.updateSteamLocalConfig(vdfURL: vdfURL, appId: "730", overrideEnabled: true, env: env)
    check("Steam override uses macOS open --env command, backs up VDF, and preserves user args",
          ov1.changed
          && ov1.backupPath != nil
          && ov1.updatedLaunchOptions.contains("/bin/sh -c 'open --env GARNET_VULKAN_LAUNCH=1")
          && ov1.updatedLaunchOptions.contains("--args -novid -fullscreen")
          && ov2.updatedLaunchOptions.hasPrefix("FOO=1 /bin/sh -c 'open --env GARNET_VULKAN_LAUNCH=1")
          && ov2.updatedLaunchOptions.hasSuffix("-windowed"))

    let ov1Repeat = try VulkanRoutingManager.updateSteamLocalConfig(vdfURL: vdfURL, appId: "227300", overrideEnabled: true, env: env)
    check("Steam override is idempotent on repeated application", !ov1Repeat.changed)

    let clr1 = try VulkanRoutingManager.updateSteamLocalConfig(vdfURL: vdfURL, appId: "227300", overrideEnabled: false, env: env)
    let clr2 = try VulkanRoutingManager.updateSteamLocalConfig(vdfURL: vdfURL, appId: "730", overrideEnabled: false, env: env)
    check("Steam clear strips ONLY Garnet segment and restores exact user launch options",
          clr1.changed && clr1.updatedLaunchOptions == "-novid -fullscreen"
          && clr2.changed && clr2.updatedLaunchOptions == "FOO=1 %command% -windowed")

    // Re-apply 227300 override so we also verify uninstall auto-strip below!
    _ = try VulkanRoutingManager.updateSteamLocalConfig(vdfURL: vdfURL, appId: "227300", overrideEnabled: true, env: env)

    // 5. CrossOver / Wine Bottle Manager: T1, T2, and T4b + zero CrossOver.app mutation + undo
    let sikBottle = fakeHome.appendingPathComponent("Library/Application Support/Sikarugir/Bottles/GamingPrefix")
    try fm.createDirectory(at: sikBottle.appendingPathComponent("drive_c"), withIntermediateDirectories: true)
    let t1Res = try VulkanRoutingManager.enableBottle(nameOrPath: "GamingPrefix", env: env)
    let t1Plan = try VulkanRoutingManager.prepareBottleRun(nameOrPath: "GamingPrefix", commandArgs: ["game.exe"], env: env)
    check("Bottle T1 enables pure VK_DRIVER_FILES/VK_ICD_FILENAMES for Sikarugir without DYLD_*",
          t1Res.strategy == .t1LibVulkan
          && t1Plan.environment["VK_DRIVER_FILES"] == GarnetPaths.vulkanICDPath
          && t1Plan.environment["DYLD_INSERT_LIBRARIES"] == nil)
    _ = try VulkanRoutingManager.undoBottle(nameOrPath: "GamingPrefix", env: env)

    let cxBottle = fakeHome.appendingPathComponent("Library/Application Support/CrossOver/Bottles/Win11DX11")
    try fm.createDirectory(at: cxBottle, withIntermediateDirectories: true)
    let origCxConf = """
    [Bottle]
    "MenuRoot" = "Win11DX11"

    [EnvironmentVariables]
    "CX_GRAPHICS_BACKEND" = "wine"
    "WINEESYNC" = "1"
    """
    let cxConfURL = cxBottle.appendingPathComponent("cxbottle.conf")
    try origCxConf.write(to: cxConfURL, atomically: true, encoding: .utf8)

    // 5a. T2 when wineloader carries allow-dyld-environment-variables
    runner.allowDyldEntitlement = true
    let t2Res = try VulkanRoutingManager.enableBottle(nameOrPath: "Win11DX11", env: env)
    let t2Conf = try String(contentsOf: cxConfURL, encoding: .utf8)
    check("Bottle T2 injects isolated DYLD_LIBRARY_PATH, strips CX_GRAPHICS_BACKEND=wine, never uses DYLD_INSERT_LIBRARIES",
          t2Res.strategy == .t2CxBottleDyld
          && t2Conf.contains("\"DYLD_LIBRARY_PATH\" = \"/Library/Vulkan/garnet-mvk-bridge\"")
          && t2Conf.contains("\"VK_DRIVER_FILES\" = \"/Library/Vulkan/icd.d/radeon_icd.x86_64.json\"")
          && t2Conf.contains("\"WINEESYNC\" = \"1\"")
          && !t2Conf.contains("CX_GRAPHICS_BACKEND")
          && !t2Conf.contains("DYLD_INSERT_LIBRARIES"))

    _ = try VulkanRoutingManager.undoBottle(nameOrPath: "Win11DX11", env: env)
    let restoredAfterT2 = try String(contentsOf: cxConfURL, encoding: .utf8)
    check("Bottle T2 undo restores byte-identical original cxbottle.conf", restoredAfterT2 == origCxConf)

    // Changes the user makes in CrossOver while routing is on survive the undo.
    _ = try VulkanRoutingManager.enableBottle(nameOrPath: "Win11DX11", env: env)
    let editedConf = try String(contentsOf: cxConfURL, encoding: .utf8)
        .replacingOccurrences(of: "\"WINEESYNC\" = \"1\"", with: "\"WINEESYNC\" = \"0\"\n\"WINEMSYNC\" = \"1\"")
    try editedConf.write(to: cxConfURL, atomically: true, encoding: .utf8)
    _ = try VulkanRoutingManager.undoBottle(nameOrPath: "Win11DX11", env: env)
    let undoneEdited = try String(contentsOf: cxConfURL, encoding: .utf8)
    check("Bottle undo keeps later user edits and puts back what Garnet changed",
          undoneEdited.contains("\"WINEESYNC\" = \"0\"")
          && undoneEdited.contains("\"WINEMSYNC\" = \"1\"")
          && undoneEdited.contains("\"CX_GRAPHICS_BACKEND\" = \"wine\"")
          && !undoneEdited.contains("VK_DRIVER_FILES") && !undoneEdited.contains("VK_ICD_FILENAMES")
          && !undoneEdited.contains("DYLD_LIBRARY_PATH"))
    let mixed = "[EnvironmentVariables]\n\"WINEDLLOVERRIDES\" = \"dxgi=n;opengl32=n,b\"\n\"CX_GRAPHICS_BACKEND\" = \"dxvk\"\n"
    let mixedOriginal = "[EnvironmentVariables]\n\"WINEDLLOVERRIDES\" = \"opengl32=b\"\n\"CX_GRAPHICS_BACKEND\" = \"wine\"\n"
    let mixedResult = VulkanRoutingManager.restoredCxBottleConf(current: mixed, original: mixedOriginal)
    check("Bottle undo keeps a backend the user picked since and restores the original opengl32 override",
          VulkanRoutingManager.readCxBottleEnvValue(mixedResult, key: "CX_GRAPHICS_BACKEND") == "dxvk"
          && VulkanRoutingManager.readCxBottleEnvValue(mixedResult, key: "WINEDLLOVERRIDES") == "dxgi=n;opengl32=b")
    try origCxConf.write(to: cxConfURL, atomically: true, encoding: .utf8)

    // 5b. T4b when wineloader enforces Hardened Runtime without allow-dyld-environment-variables (CrossOver 26)
    runner.allowDyldEntitlement = false
    let mirrorURL = VulkanRoutingManager.cxRootMirrorURL(env: env)
    var missingBridgeThrew = false
    do {
        _ = try VulkanRoutingManager.buildCXRootMirror(crossOverAppURL: cxAppURL, env: env)
    } catch VulkanRoutingError.notFound(let msg) {
        missingBridgeThrew = msg.contains(GarnetPaths.vulkanMvkBridgeDylibPath)
    }
    check("buildCXRootMirror fails closed with actionable error when MoltenVK bridge is absent (no dangling symlink)",
          missingBridgeThrew && !fm.fileExists(atPath: mirrorURL.path))

    let sandboxBridgeURL = env.url(forSystemPath: GarnetPaths.vulkanMvkBridgeDylibPath)
    try fm.createDirectory(at: sandboxBridgeURL.deletingLastPathComponent(), withIntermediateDirectories: true)
    try Data("garnet-mvk-bridge\n".utf8).write(to: sandboxBridgeURL)

    let t4bRes = try VulkanRoutingManager.enableBottle(nameOrPath: "Win11DX11", env: env)
    let t4bConf = try String(contentsOf: cxConfURL, encoding: .utf8)
    let swappedMvkTarget = VulkanRoutingManager.readSymlinkTarget(at: mirrorURL.appendingPathComponent("lib64/libMoltenVK.dylib"))
    let siblingLibTarget = VulkanRoutingManager.readSymlinkTarget(at: mirrorURL.appendingPathComponent("lib64/libwine.1.dylib"))
    let stockMvkBytes = try Data(contentsOf: cxShared.appendingPathComponent("lib64/libMoltenVK.dylib"))
    let t4bPlan = try VulkanRoutingManager.prepareBottleRun(nameOrPath: "Win11DX11", commandArgs: ["steam.exe"], env: env)
    check("Bottle T4b builds external space-free user-writable CX_ROOT symlink mirror with zero CrossOver.app edits and zero DYLD_*",
          t4bRes.strategy == .t4bCxRootMirror
          && mirrorURL.path.hasSuffix("/Users/Shared/Garnet/cxroot-501")
          && swappedMvkTarget == GarnetPaths.vulkanMvkBridgeDylibPath
          && siblingLibTarget == cxShared.appendingPathComponent("lib64/libwine.1.dylib").path
          && stockMvkBytes == Data("stock-mvk\n".utf8)
          && !t4bConf.contains("DYLD_LIBRARY_PATH")
          && !t4bConf.contains("DYLD_INSERT_LIBRARIES")
          && !t4bConf.contains("CX_GRAPHICS_BACKEND")
          && t4bPlan.environment["CX_ROOT"] == mirrorURL.path
          && t4bPlan.executablePath == mirrorURL.appendingPathComponent("bin/wine").path)

    // 5c. User WSI present mode merges over system vulkan-routing.json; Steam quoting handles spaces & interior quotes
    try VulkanRoutingManager.saveConfig(VulkanRoutingConfig(globalRoutingEnabled: true, wsiPresentMode: .auto), env: env, scope: .system)
    try VulkanRoutingManager.saveConfig(VulkanRoutingConfig(globalRoutingEnabled: true, wsiPresentMode: .vramShadow), env: env, scope: .user)
    let mergedCfg = VulkanRoutingManager.loadConfig(env: env)
    check("User WSI present mode is not shadowed by system vulkan-routing.json",
          mergedCfg.globalRoutingEnabled && mergedCfg.wsiPresentMode == .vramShadow)

    let quotedSteam = VulkanRoutingManager.injectGarnetSteamLaunchOptions(existing: "+name \"Player 1\" -dx11", wsiMode: .iosurface)
    let strippedSteam = VulkanRoutingManager.stripGarnetSteamLaunchOptions(quotedSteam)
    check("Steam launch options preserve spaces and interior quotes cleanly across inject/strip round-trip",
          quotedSteam.contains("-nW \"$@\"' _ %command% --args +name \"Player 1\" -dx11")
          && strippedSteam.changed
          && strippedSteam.stripped == "+name \"Player 1\" -dx11")

    // 6. Safe symlink helpers + performUninstallCleanup preserves foreign /usr/local files while cleaning owned links, Steam, & bottles
    let foreignLoader = env.url(forSystemPath: GarnetPaths.usrLocalLibVulkan1Path)
    let foreignSym = env.url(forSystemPath: GarnetPaths.usrLocalLibVulkanPath)
    let ownedICDLink = env.url(forSystemPath: GarnetPaths.usrLocalVulkanICDPath)
    try fm.createDirectory(at: foreignLoader.deletingLastPathComponent(), withIntermediateDirectories: true)
    try Data("lunarg-sdk-loader\n".utf8).write(to: foreignLoader)
    try fm.createSymbolicLink(atPath: foreignSym.path, withDestinationPath: "/usr/local/Cellar/vulkan-loader/libvulkan.1.dylib")

    let o1 = try VulkanRoutingManager.installManagedSymlinkIfSafe(linkURL: foreignLoader, targetPath: GarnetPaths.vulkanLoaderDylibPath)
    let o2 = try VulkanRoutingManager.installManagedSymlinkIfSafe(linkURL: foreignSym, targetPath: GarnetPaths.vulkanLoaderDylibPath)
    let o3 = try VulkanRoutingManager.installManagedSymlinkIfSafe(linkURL: ownedICDLink, targetPath: GarnetPaths.vulkanICDPath)
    check("installManagedSymlinkIfSafe preserves foreign /usr/local files/symlinks and creates owned Garnet symlink",
          o1 == .preservedForeign("existing-non-symlink")
          && o2 == .preservedForeign("/usr/local/Cellar/vulkan-loader/libvulkan.1.dylib")
          && o3 == .created
          && VulkanRoutingManager.isGarnetOwnedVulkanSymlink(at: ownedICDLink))

    let cleanupActions = VulkanRoutingManager.performUninstallCleanup(env: env, dryRun: false)
    let vdfAfterUninstall = try String(contentsOf: vdfURL, encoding: .utf8)
    let cxConfAfterUninstall = try String(contentsOf: cxConfURL, encoding: .utf8)
    let foreignLoaderAfterUninstall = try Data(contentsOf: foreignLoader)
    check("Uninstall cleanup removes ONLY owned Garnet symlink, preserves foreign /usr/local files, strips Steam, and undoes T4b bottle",
          cleanupActions.contains("remove-owned-symlink:\(GarnetPaths.usrLocalVulkanICDPath)")
          && !fm.fileExists(atPath: ownedICDLink.path)
          && VulkanRoutingManager.readSymlinkTarget(at: ownedICDLink) == nil
          && foreignLoaderAfterUninstall == Data("lunarg-sdk-loader\n".utf8)
          && VulkanRoutingManager.readSymlinkTarget(at: foreignSym) == "/usr/local/Cellar/vulkan-loader/libvulkan.1.dylib"
          && !vdfAfterUninstall.contains("GARNET_VULKAN_LAUNCH")
          && vdfAfterUninstall.contains("-novid -fullscreen")
          && cxConfAfterUninstall == origCxConf
          && !fm.fileExists(atPath: mirrorURL.path))
}
