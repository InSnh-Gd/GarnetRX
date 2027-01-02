import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

private struct WatchdogResetJSON: Encodable {
    let ok: Bool
    let message: String
}

@main
struct GarnetCLI {
    static func main() {
        let code = runCLI(Array(CommandLine.arguments.dropFirst()))
        Foundation.exit(code)
    }

    static func runCLI(_ args: [String]) -> Int32 {
        guard let cmd = args.first else {
            printUsage()
            return 2
        }
        if cmd == "-h" || cmd == "--help" || cmd == "help" {
            printUsage()
            return 0
        }

        let rest = Array(args.dropFirst())
        do {
            switch cmd {
            case "preflight":
                return try cmdPreflight(rest)
            case "validate-oc":
                return try cmdValidateOC(rest)
            case "configure-oc":
                return try cmdConfigureOC(rest)
            case "restore-oc":
                return try cmdRestoreOC(rest)
            case "multi-display", "dual-display":
                return try cmdMultiDisplay(rest)
            case "display-options":
                return try cmdDisplayOptions(rest)
            case "display-rotate":
                return DisplayRotateCLI.run(args: rest)
            case "sip":
                return try cmdSIP(rest)
            case "migrate-bootkc":
                return try cmdMigrateBootKC(rest)
            case "channel":
                return try cmdChannel(rest)
            case "install":
                return try cmdInstall(rest)
            case "prepare-downgrade":
                return try cmdPrepareDowngrade(rest)
            case "inspect-payload":
                return try cmdInspectPayload(rest)
            case "rebuild-aux":
                return try cmdRebuildAux(rest)
            case "uninstall":
                return try cmdUninstall(rest)
            case "status":
                return try cmdStatus(rest)
            case "verify":
                return try cmdVerify(rest)
            case "watchdog":
                return try cmdWatchdog(rest)
            case "vt-run":
                try VideoToolboxLaunch.prepare(rest, environment: ProcessInfo.processInfo.environment).execute()
            case "video-smoke":
                return VideoSmokeProbe.run()
            case "app-profile":
                return try cmdAppProfile(rest)
            case "launch":
                return try cmdLaunch(rest)
            case "denylist":
                return try cmdDenylist(rest)
            case "vulkan":
                return try cmdVulkan(rest)
            case "opengl":
                return try cmdOpenGL(rest)
            case "cache":
                return try cmdCache(rest)
            case "prewarm-shaders":
                return try cmdPrewarmShaders(rest)
            case "plugin":
                return try cmdPlugin(rest)
            case "fx":
                return try cmdFX(rest)
            case "trace":
                return TraceCLI.run(args: rest)
            case "fan", "tuning":
                return FanCLI.run(args: rest)
            case "ppt":
                return FanCLI.runPptCommand(args: rest)
            case "telemetry":
                return OdV2CLI.runTelemetry(args: rest)
            case "od-v2":
                return OdV2CLI.runOdV2(args: rest)
            case "mps-fp32":
                return OdV2CLI.runMpsFP32(args: rest)
            case "umq-status":
                return OdV2CLI.runUmqStatus(args: rest)
            case "export-pcibarcompat":
                return try cmdExportPCIBarCompat(rest)
            case "export-recovery-tool":
                return try cmdExportRecoveryTool(rest)
            case "export-anchor-injector":
                return try cmdExportAnchorInjector(rest)
            case "export-diag":
                return try cmdExportDiag(rest)
            default:
                fputs("error: unknown subcommand '\(cmd)'\n", stderr)
                printUsage()
                return 2
            }
        } catch {
            fputs("error: \(error)\n", stderr)
            return 1
        }
    }

    // MARK: - Option Parsing Helpers

    struct ParsedArgs {
        var flags: Set<String> = []
        var options: [String: String] = [:]
        var positional: [String] = []
    }

    static func parse(_ args: [String], valueFlags: Set<String>, boolFlags: Set<String>) throws -> ParsedArgs {
        var out = ParsedArgs()
        var i = 0
        while i < args.count {
            let a = args[i]
            if valueFlags.contains(a) {
                guard i + 1 < args.count else {
                    throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "Missing value for \(a)"])
                }
                out.options[a] = args[i + 1]
                i += 2
            } else if boolFlags.contains(a) {
                out.flags.insert(a)
                i += 1
            } else if a.hasPrefix("--") {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "Unknown flag \(a)"])
            } else {
                out.positional.append(a)
                i += 1
            }
        }
        return out
    }

    private static func resolvePayloadURL(explicit: String?) throws -> URL {
        if let explicit, !explicit.isEmpty {
            return URL(fileURLWithPath: explicit).standardizedFileURL
        }
        let exeURL = URL(fileURLWithPath: CommandLine.arguments[0]).standardizedFileURL.resolvingSymlinksInPath()
        let exeDir = exeURL.deletingLastPathComponent()
        let candidates = [
            exeDir.appendingPathComponent("Payload"),
            exeDir.appendingPathComponent("../Resources/Payload").standardizedFileURL,
            exeDir.appendingPathComponent("payload"),
            exeDir.appendingPathComponent("../Resources/payload").standardizedFileURL
        ]
        for c in candidates {
            var isDir: ObjCBool = false
            if FileManager.default.fileExists(atPath: c.appendingPathComponent("MANIFEST.txt").path, isDirectory: &isDir), !isDir.boolValue {
                return c
            }
        }
        if let resURL = Bundle.main.resourceURL?.appendingPathComponent("Payload"),
           FileManager.default.fileExists(atPath: resURL.appendingPathComponent("MANIFEST.txt").path) {
            return resURL
        }
        throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "Cannot locate embedded Payload; pass --payload <dir> or --dmg <file>"])
    }

    private static func withCLIResolvedPayload<T>(
        explicitPayload: String?,
        explicitDMG: String?,
        env: HostEnvironment,
        body: (URL) throws -> T
    ) throws -> T {
        if explicitPayload != nil && explicitDMG != nil {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "Pass either --payload or --dmg, not both"])
        }
        if let dmg = explicitDMG, !dmg.isEmpty {
            return try DowngradeAndUpgradeBridge.withResolvedPayload(from: URL(fileURLWithPath: dmg), env: env) { url, _ in
                try body(url)
            }
        }
        if let exp = explicitPayload, !exp.isEmpty {
            let cand = URL(fileURLWithPath: exp).standardizedFileURL
            let ext = cand.pathExtension.lowercased()
            if ext == "dmg" || ext == "app" {
                return try DowngradeAndUpgradeBridge.withResolvedPayload(from: cand, env: env) { url, _ in
                    try body(url)
                }
            }
        }
        return try body(try resolvePayloadURL(explicit: explicitPayload))
    }

    private static func inferExistingOCBarMode(configURL: URL, env: HostEnvironment, payloadURL: URL, installMode: OpenCoreInstallMode) -> OpenCoreMode {
        if let resolved = try? OpenCoreValidator.resolveConfigURL(from: configURL),
           let data = try? Data(contentsOf: resolved),
           let root = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any] {
            let uefiQuirks = ((root["UEFI"] as? [String: Any])?["Quirks"] as? [String: Any]) ?? [:]
            if let resize = uefiQuirks["ResizeAppleGpuBars"] as? Int {
                if resize == -1 { return .full }
                if resize == 0 { return .modeSmall }
            }
            let kernelAdd = ((root["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
            let hasCompat = kernelAdd.contains {
                let bp = ($0["BundlePath"] as? String) ?? ""
                let en = ($0["Enabled"] as? Bool) ?? false
                return en && (bp == "GarnetPCIBarCompat.kext" || bp.hasSuffix("/GarnetPCIBarCompat.kext"))
            }
            if hasCompat { return .full }
        }
        let pf = PreflightChecker.run(env: env, payloadURL: payloadURL, installMode: installMode)
        return pf.barRecommendation == .fullBar ? .full : .modeSmall
    }

    static func buildEnv(sysRoot: String?, runner: CommandRunning = ProcessCommandRunner()) -> HostEnvironment {
        let rootURL = URL(fileURLWithPath: (sysRoot?.isEmpty == false ? sysRoot! : "/")).standardizedFileURL
        return HostEnvironment(sysRoot: rootURL, runner: runner)
    }

    private static func resolveSigVerify(noCodesignVerify: Bool, env: HostEnvironment) throws -> Bool {
        if noCodesignVerify {
            guard env.sysRoot.path != "/" else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "--no-codesign-verify is forbidden against real / sysroot"])
            }
            return false
        }
        return true
    }

    private static func resolveAllowNonRootSandbox(_ flag: Bool, env: HostEnvironment) throws -> Bool {
        if flag {
            guard env.sysRoot.path != "/" else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "--allow-nonroot-sandbox is forbidden against real / sysroot"])
            }
            return true
        }
        return false
    }

    static func emitJSON<T: Encodable>(_ value: T) throws {
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        let data = try enc.encode(value)
        if let s = String(data: data, encoding: .utf8) {
            print(s)
        }
    }

    // MARK: - Subcommands

    private static func cmdPreflight(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--payload", "--sysroot", "--mode"], boolFlags: ["--json", "--no-codesign-verify", "--allow-untrusted-payload"])
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        guard let resolvedMode = SystemDiskInstaller.resolveCLIInstallMode(
            explicitModeArg: parsed.options["--mode"],
            env: env
        ) else {
            let modeStr = parsed.options["--mode"] ?? ""
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Invalid --mode '\(modeStr)' (expected auxkc or bootkc)"
            ])
        }
        let installMode = resolvedMode.mode
        let payloadURL = try resolvePayloadURL(explicit: parsed.options["--payload"])
        let verifySig = try resolveSigVerify(noCodesignVerify: parsed.flags.contains("--no-codesign-verify"), env: env)
        let allowUntrusted = parsed.flags.contains("--allow-untrusted-payload")
        if allowUntrusted {
            fputs("WARNING: --allow-untrusted-payload disables pinned Root CA payload trust verification\n", stderr)
        }

        let verifiedPayload = try PayloadVerifier.verify(
            payloadURL: payloadURL,
            runner: env.runner,
            verifyCodeSignatures: verifySig,
            allowUntrustedPayload: allowUntrusted
        )
        let report = PreflightChecker.run(env: env, payloadURL: payloadURL, installMode: installMode)

        if parsed.flags.contains("--json") {
            struct PayloadAndPreflight: Encodable {
                let payload: VerifiedPayloadInfo
                let preflight: PreflightReport
            }
            try emitJSON(PayloadAndPreflight(payload: verifiedPayload, preflight: report))
        } else {
            if resolvedMode.autoDetected {
                print("Install Mode: \(installMode.rawValue) (auto-detected BootKC installation; pass --mode auxkc to override)")
            }
            print("Payload: Garnet \(verifiedPayload.garnetVersion) (files=\(verifiedPayload.fileCount), chip=\(verifiedPayload.targetSilicon) [\(verifiedPayload.targetPCIIDs)])")
            print("Overall Status: \(report.overallStatus.rawValue) (canInstall=\(report.canInstall))")
            for item in report.checks {
                print("  [\(item.level)] \(item.name): \(item.detail)")
            }
            print("BAR Recommendation: \(report.barRecommendation.rawValue) — \(report.barReason)")
            print("BIOS Reminder: \(report.biosReminder)")
            print("macOS Update Warning: \(report.macOSUpdateWarning)")
        }

        switch report.overallStatus {
        case .ready: return 0
        case .sipSetupRequired: return 3
        case .blocked: return 4
        }
    }

    private static func parseOCModes(_ parsed: ParsedArgs, env: HostEnvironment) throws -> (mode: OpenCoreMode, installMode: OpenCoreInstallMode, autoDetectedInstallMode: Bool) {
        return try SystemDiskInstaller.resolveCLIOCModes(
            rawMode: parsed.options["--mode"],
            rawBar: parsed.options["--bar"],
            rawInstallMode: parsed.options["--install-mode"],
            explicitBootKC: parsed.flags.contains("--bootkc"),
            explicitAuxKC: parsed.flags.contains("--auxkc"),
            env: env
        )
    }

    private static func cmdValidateOC(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--config", "--mode", "--bar", "--amfi", "--install-mode", "--sysroot"], boolFlags: ["--bootkc", "--auxkc", "--json"])
        guard let cfgPath = parsed.options["--config"] ?? parsed.positional.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "validate-oc requires --config <path>"])
        }
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let (mode, installMode, _) = try parseOCModes(parsed, env: env)
        let amfiStr = parsed.options["--amfi"] ?? "legacy"
        guard let amfiMode = OpenCoreAMFIMode(rawValue: amfiStr) else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "Invalid --amfi '\(amfiStr)' (expected anchor or legacy)"])
        }
        let report = try OpenCoreValidator.validate(configURL: URL(fileURLWithPath: cfgPath), mode: mode, amfiMode: amfiMode, installMode: installMode)
        if parsed.flags.contains("--json") {
            try emitJSON(report)
        } else {
            print("OpenCore config: \(report.configPath) (mode=\(report.mode.rawValue), installMode=\(report.installMode.rawValue), amfi=\(report.amfiMode.rawValue), valid=\(report.valid), errors=\(report.errorCount), warnings=\(report.warnCount), readOnly=\(report.readOnlyVerified))")
            for f in report.findings {
                print("  [\(f.severity.rawValue)] \(f.keyPath): \(f.message)")
            }
        }
        return report.valid ? 0 : 5
    }

    private static func cmdConfigureOC(_ args: [String]) throws -> Int32 {
        let parsed = try parse(
            args,
            valueFlags: ["--config", "--mode", "--bar", "--amfi", "--install-mode", "--payload", "--dmg", "--sysroot"],
            boolFlags: ["--bootkc", "--auxkc", "--seal-ssv", "--keep-fs-sip-unlocked", "--allow-untrusted-payload", "--json"]
        )
        guard let targetPath = parsed.options["--config"] ?? parsed.positional.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "configure-oc requires --config <EFI-or-config.plist>"])
        }
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let (mode, installMode, autoDetectedInstallMode) = try parseOCModes(parsed, env: env)
        if autoDetectedInstallMode && !parsed.flags.contains("--json") {
            print("Auto-detected Full SIP BootKC host (preserving BootKC mode; pass --auxkc or --mode auxkc to switch to AuxKC).")
        }
        var amfiMode: OpenCoreAMFIMode? = nil
        if let amfiStr = parsed.options["--amfi"] {
            guard let parsedAmfi = OpenCoreAMFIMode(rawValue: amfiStr) else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "Invalid --amfi '\(amfiStr)' (expected anchor or legacy)"])
            }
            amfiMode = parsedAmfi
        }
        let allowUntrusted = parsed.flags.contains("--allow-untrusted-payload")
        if allowUntrusted {
            fputs("WARNING: --allow-untrusted-payload disables pinned Root CA payload trust verification\n", stderr)
        }
        let hasExplicitSource = (parsed.options["--payload"] != nil || parsed.options["--dmg"] != nil)
        let result: OpenCoreConfigureResult
        if hasExplicitSource || mode == .full || installMode == .bootkc {
            result = try withCLIResolvedPayload(
                explicitPayload: parsed.options["--payload"],
                explicitDMG: parsed.options["--dmg"],
                env: env
            ) { resolvedPayload in
                try OpenCoreValidator.configure(
                    targetURL: URL(fileURLWithPath: targetPath),
                    mode: mode,
                    amfiMode: amfiMode,
                    payloadURL: resolvedPayload,
                    sealSSV: parsed.flags.contains("--seal-ssv"),
                    installMode: installMode,
                    keepFsSipUnlockedForInstall: parsed.flags.contains("--keep-fs-sip-unlocked"),
                    expectedRootAnchor: allowUntrusted ? nil : GarnetBuildTrustAnchor.pinnedRoot,
                    env: env
                )
            }
        } else {
            let optionalPayload = try? resolvePayloadURL(explicit: nil)
            result = try OpenCoreValidator.configure(
                targetURL: URL(fileURLWithPath: targetPath),
                mode: mode,
                amfiMode: amfiMode,
                payloadURL: optionalPayload,
                sealSSV: parsed.flags.contains("--seal-ssv"),
                installMode: installMode,
                keepFsSipUnlockedForInstall: parsed.flags.contains("--keep-fs-sip-unlocked"),
                expectedRootAnchor: allowUntrusted ? nil : GarnetBuildTrustAnchor.pinnedRoot,
                env: env
            )
        }
        if parsed.flags.contains("--json") {
            try emitJSON(result)
        } else {
            print("Configured OpenCore: \(result.configPath) (mode=\(result.mode.rawValue), installMode=\(result.installMode.rawValue), amfi=\(result.amfiMode.rawValue), valid=\(result.report.valid))")
            print("  Backup: \(result.backupPath)")
            if let base = result.baselineBackupPath {
                print("  Baseline: \(base)")
            }
            if let kextPath = result.kextInstalledPath {
                print("  Kext: \(kextPath)")
            }
            if let gPath = result.bootKCGarnetInstalledPath {
                print("  BootKC Garnet.kext: \(gPath)")
            }
            if let hPath = result.bootKCHdauInstalledPath {
                print("  BootKC GarnetHDAU.kext: \(hPath)")
            }
            if let aPath = result.bootKCAccelInstalledPath {
                print("  BootKC GarnetAccel.kext: \(aPath)")
            }
            if let sPath = result.smcGarnetInstalledPath {
                print("  SMCGarnetGPU.kext: \(sPath)")
            }
            if let recPath = result.recoverToolInstalledPath {
                print("  Recovery Tool: \(recPath)")
            }
            if let injPath = result.anchorInjectorInstalledPath {
                print("  Anchor Injector: \(injPath)")
            }
            if let amfiPath = result.amfiAnchorInstalledPath {
                print("  AMFIAnchor: \(amfiPath)")
            }
            for f in result.report.findings where f.severity == .warn {
                print("  [WARN] \(f.keyPath): \(f.message)")
            }
        }
        return result.report.valid ? 0 : 5
    }

    private static func cmdRestoreOC(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--config", "--backup"], boolFlags: ["--strip-only", "--json"])
        guard let targetPath = parsed.options["--config"] ?? parsed.positional.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "restore-oc requires --config <EFI-or-config.plist>"])
        }
        let backupURL = parsed.options["--backup"].map { URL(fileURLWithPath: $0) }
        let res = try OpenCoreValidator.restore(
            targetURL: URL(fileURLWithPath: targetPath),
            backupURL: backupURL,
            stripOnly: parsed.flags.contains("--strip-only")
        )
        if parsed.flags.contains("--json") {
            try emitJSON(res)
        } else {
            print("Restored OpenCore: \(res.configPath) (stripOnly=\(res.stripOnly))")
            print("  Pre-restore backup: \(res.preRestoreBackupPath)")
            if let from = res.restoredFromBackupPath {
                print("  Restored from: \(from)")
            }
            if let archived = res.archivedBaselinePath {
                print("  Baseline archived as: \(archived)")
            }
            for name in res.disabledKexts {
                print("  WARNING: disabled \(name): its files are not in EFI/OC/Kexts/")
            }
            for setting in res.remainingSecuritySettings {
                print("  NOTE: \(setting) is still set. Garnet may have added it: remove it in config.plist if nothing else on this Mac needs it.")
            }
            print("  Removed Garnet EFI artifacts: \(res.removedArtifacts.count)")
            for item in res.removedArtifacts {
                print("    - \(item)")
            }
        }
        return 0
    }

    private static func cmdMultiDisplay(_ args: [String]) throws -> Int32 {
        guard let sub = args.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "multi-display requires a subcommand: status, enable, or disable"
            ])
        }
        let parsed = try parse(Array(args.dropFirst()), valueFlags: ["--config", "--sysroot"], boolFlags: ["--json"])
        switch sub {
        case "status":
            let env = buildEnv(sysRoot: parsed.options["--sysroot"])
            let rep = DiagnosticsManager.collectStatus(env: env)
            var configPath: String?
            var configEnabled: Bool?
            if let cfg = parsed.options["--config"] ?? parsed.positional.first {
                let resolved = try OpenCoreValidator.resolveConfigURL(from: URL(fileURLWithPath: cfg))
                configPath = resolved.path
                configEnabled = try OpenCoreValidator.readMultiDisplay(configURL: resolved)
            }
            if parsed.flags.contains("--json") {
                struct MultiDisplayStatusJSON: Encodable {
                    let runtime: MultiDisplayStatus
                    let configPath: String?
                    let configEnabled: Bool?
                }
                try emitJSON(MultiDisplayStatusJSON(runtime: rep.multiDisplay, configPath: configPath, configEnabled: configEnabled))
            } else {
                print("Multi-Display (DP / HDMI): \(rep.multiDisplay.summary)")
                if let activeCount = rep.multiDisplay.activeCount, let slotCount = rep.multiDisplay.slotCount {
                    print("  Active Secondary Displays: \(activeCount) / \(slotCount) persistent slots")
                }
                if let configPath, let configEnabled {
                    print("OpenCore config (\(configPath)): garnet-multi-display=\(configEnabled ? "1 (enabled)" : "0 (disabled)")")
                }
            }
            return 0
        case "enable", "disable":
            let wantEnabled = (sub == "enable")
            guard let targetPath = parsed.options["--config"] ?? parsed.positional.first else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [
                    NSLocalizedDescriptionKey: "multi-display \(sub) requires --config <EFI-or-config.plist>"
                ])
            }
            let res = try OpenCoreValidator.setMultiDisplay(
                targetURL: URL(fileURLWithPath: targetPath),
                enabled: wantEnabled
            )
            if parsed.flags.contains("--json") {
                try emitJSON(res)
            } else {
                print("Multi-Display (DP / HDMI) \(res.enabled ? "ENABLED (default)" : "DISABLED (garnet-multi-display=0)"): \(res.configPath)")
                print("  Backup: \(res.backupPath)")
                if !res.removedLegacyTokens.isEmpty {
                    print("  Cleaned legacy boot-args: \(res.removedLegacyTokens.joined(separator: " "))")
                }
                print("  Reboot required for changes to take effect. Primary display remains isolated if no secondary display is attached or supported.")
            }
            return 0
        default:
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Unknown multi-display subcommand '\(sub)' (expected status, enable, or disable)"
            ])
        }
    }

    private static func parseOnOff(_ value: String, flag: String) throws -> Bool {
        switch value.lowercased() {
        case "on", "1", "true", "yes", "enable", "enabled":
            return true
        case "off", "0", "false", "no", "disable", "disabled":
            return false
        default:
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Invalid value '\(value)' for \(flag) (expected on or off)"
            ])
        }
    }

    private static func cmdDisplayOptions(_ args: [String]) throws -> Int32 {
        guard let sub = args.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "display-options requires a subcommand: status or set"
            ])
        }
        let parsed = try parse(
            Array(args.dropFirst()),
            valueFlags: [
                "--config", "--sysroot", "--hdr", "--link-bpc", "--high-refresh-synth",
                "--scaler", "--uhbr", "--dp-dsc", "--vrr", "--hdmi-frl",
                "--hdr-refwhite", "--hdr-slider", "--display",
            ],
            boolFlags: ["--json", "--defaults", "--live"]
        )
        switch sub {
        case "status":
            let env = buildEnv(sysRoot: parsed.options["--sysroot"])
            let rep = DiagnosticsManager.collectStatus(env: env)
            let liveOpts = OpenCoreValidator.DisplayFeatureOptions.from(bootArgs: rep.bootArgs ?? "")
            let ioregHdr = GarnetHdrRefWhiteControl.collectIoregSnapshot(env: env)
            let liveHdrState = HdrRefWhiteCLI.queryLiveState(silent: true)
            var configPath: String?
            var configOpts: OpenCoreValidator.DisplayFeatureOptions?
            if let target = parsed.options["--config"] ?? parsed.positional.first {
                let resolved = try OpenCoreValidator.resolveConfigURL(from: URL(fileURLWithPath: target))
                configPath = resolved.path
                configOpts = try OpenCoreValidator.readDisplayOptions(configURL: resolved)
            }
            if parsed.flags.contains("--json") {
                struct DisplayOptionsStatusJSON: Codable {
                    let live: OpenCoreValidator.DisplayFeatureOptions
                    let configPath: String?
                    let config: OpenCoreValidator.DisplayFeatureOptions?
                    let ioregHdrRefWhite: GarnetHdrRefWhiteIoregSnapshot
                    let liveHdrRefWhite: RDNA4HdrRefWhiteStateSnapshot?
                }
                try emitJSON(DisplayOptionsStatusJSON(
                    live: liveOpts,
                    configPath: configPath,
                    config: configOpts,
                    ioregHdrRefWhite: ioregHdr,
                    liveHdrRefWhite: liveHdrState
                ))
            } else {
                let show = configOpts ?? liveOpts
                let source = configPath != nil ? "OpenCore config (\(configPath!))" : "Live boot-args"
                print("Display, High-Refresh & HDR (\(source)):")
                print("  HDR10 & 10-bit:           \(show.hdrEnabled ? "ON (default)" : "OFF")")
                let rwLabel = show.hdrRefWhiteNits == 0
                    ? "Auto (203 nits hardware bypass)"
                    : "\(show.hdrRefWhiteNits) nits"
                print("  HDR SDR reference white:  \(rwLabel)")
                let sliderStr = show.hdrSliderMode == 0
                    ? "OFF (garnet-hdr-slider=0)"
                    : (show.hdrSliderMode == 2 ? "FORCE in HDR10 (garnet-hdr-slider=2)" : "AUTO (default, locked HDR10 only)")
                print("  HDR brightness slider:    \(sliderStr)")
                print("  Link color depth cap:     \(show.linkBpcCap) bpc")
                print("  High-refresh synthesis:   \(show.highRefreshSynth ? "ON (default)" : "OFF")")
                print("  HiDPI scaler:             \(show.hidpiScaler ? "ON (default)" : "OFF")")
                print("  DisplayPort UHBR:         \(show.dpUhbr ? "ON (default)" : "OFF")")
                print("  DisplayPort DSC:          \(show.dpDsc ? "ON (default)" : "OFF (garnet-dp-dsc=0)")")
                let vrrStr = show.vrrMode == 0 ? "off" : (show.vrrMode == 2 ? "force" : "standby (default)")
                print("  Adaptive Sync / VRR:      \(vrrStr)")
                print("  HDMI 2.1 FRL:             \(show.hdmiFrlOptIn ? "ON (default)" : "OFF (garnet-hdmi-frl=0)")")
                if let st = liveHdrState {
                    let onlineHeads = st.heads.filter { $0.online }
                    let summaryHeads = onlineHeads.isEmpty ? Array(st.heads.prefix(1)) : onlineHeads
                    print("  Live driver HDR refwhite:")
                    for h in summaryHeads {
                        let modeStr = h.hdrActive ? (h.lutActive ? "HDR10 LUT" : "HDR10 bypass") : "SDR"
                        let lockStr: String
                        if h.hdrActive && h.sliderLocked {
                            lockStr = " slider-bridged(locked, max \(h.sliderMaxNits) nits)"
                        } else if h.hdrActive && h.sliderForced {
                            lockStr = " slider-bridged(forced, max \(h.sliderMaxNits) nits)"
                        } else {
                            lockStr = ""
                        }
                        print("    Display \(h.displayIndex): \(h.effectiveNits) nits [\(h.source), \(modeStr), peak \(h.peakNits) nits\(lockStr)]")
                    }
                } else if ioregHdr.available {
                    print("  Live driver HDR refwhite: \(ioregHdr.effectiveNits) nits (IORegistry)")
                }
            }
            return 0
        case "set":
            let wantLive = parsed.flags.contains("--live")
            let targetPath = parsed.options["--config"] ?? parsed.positional.first
            guard targetPath != nil || wantLive else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [
                    NSLocalizedDescriptionKey: "display-options set requires --config <EFI-or-config.plist> or --live"
                ])
            }
            let parsedRefWhite: Int? = try parsed.options["--hdr-refwhite"].map {
                try GarnetHdrRefWhiteControl.parseRefWhiteArg($0)
            }
            let targetDisplay: UInt32 = try parsed.options["--display"].map {
                try GarnetHdrRefWhiteControl.parseDisplayTarget($0)
            } ?? GarnetHdrRefWhiteControl.displayAll
            if parsed.options["--display"] != nil && !wantLive {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [
                    NSLocalizedDescriptionKey: "--display applies only with --live"
                ])
            }
            if wantLive && parsedRefWhite == nil && !parsed.flags.contains("--defaults") {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [
                    NSLocalizedDescriptionKey: "--live requires --hdr-refwhite <80..1000|auto> or --defaults"
                ])
            }

            var configResult: DisplayOptionsUpdateResult?
            if let targetPath {
                let targetURL = URL(fileURLWithPath: targetPath)
                var opts = parsed.flags.contains("--defaults")
                    ? OpenCoreValidator.DisplayFeatureOptions()
                    : try OpenCoreValidator.readDisplayOptions(configURL: targetURL)
                if let bpcRaw = parsed.options["--link-bpc"] {
                    guard let bpc = Int(bpcRaw), bpc == 8 || bpc == 10 || bpc == 12 else {
                        throw NSError(domain: "garnetctl", code: 2, userInfo: [
                            NSLocalizedDescriptionKey: "Invalid --link-bpc '\(bpcRaw)' (expected 8, 10, or 12)"
                        ])
                    }
                    opts.linkBpcCap = bpc
                    if bpc < 10 { opts.hdrEnabled = false }
                }
                if let hdrRaw = parsed.options["--hdr"] {
                    let on = try parseOnOff(hdrRaw, flag: "--hdr")
                    opts.hdrEnabled = on
                    if on && opts.linkBpcCap < 10 { opts.linkBpcCap = 10 }
                }
                if let synthRaw = parsed.options["--high-refresh-synth"] {
                    opts.highRefreshSynth = try parseOnOff(synthRaw, flag: "--high-refresh-synth")
                }
                if let scalerRaw = parsed.options["--scaler"] {
                    opts.hidpiScaler = try parseOnOff(scalerRaw, flag: "--scaler")
                }
                if let uhbrRaw = parsed.options["--uhbr"] {
                    opts.dpUhbr = try parseOnOff(uhbrRaw, flag: "--uhbr")
                }
                if let dscRaw = parsed.options["--dp-dsc"] {
                    opts.dpDsc = try parseOnOff(dscRaw, flag: "--dp-dsc")
                }
                if let vrrRaw = parsed.options["--vrr"] {
                    switch vrrRaw.lowercased() {
                    case "off", "0": opts.vrrMode = 0
                    case "standby", "1", "default": opts.vrrMode = 1
                    case "force", "2": opts.vrrMode = 2
                    default:
                        throw NSError(domain: "garnetctl", code: 2, userInfo: [
                            NSLocalizedDescriptionKey: "Invalid --vrr '\(vrrRaw)' (expected off, standby, or force)"
                        ])
                    }
                }
                if let frlRaw = parsed.options["--hdmi-frl"] {
                    opts.hdmiFrlOptIn = try parseOnOff(frlRaw, flag: "--hdmi-frl")
                }
                if let rw = parsedRefWhite {
                    opts.hdrRefWhiteNits = rw
                }
                if let sliderRaw = parsed.options["--hdr-slider"] {
                    switch sliderRaw.lowercased() {
                    case "off", "0", "false", "no": opts.hdrSliderMode = 0
                    case "auto", "on", "1", "default", "true", "yes": opts.hdrSliderMode = 1
                    case "force", "2": opts.hdrSliderMode = 2
                    default:
                        throw NSError(domain: "garnetctl", code: 2, userInfo: [
                            NSLocalizedDescriptionKey: "Invalid --hdr-slider '\(sliderRaw)' (expected off, auto, or force)"
                        ])
                    }
                }
                configResult = try OpenCoreValidator.setDisplayOptions(targetURL: targetURL, displayOptions: opts)
            }

            var liveState: RDNA4HdrRefWhiteStateSnapshot?
            if wantLive {
                let liveNits = parsedRefWhite ?? 0
                liveState = try HdrRefWhiteCLI.applyLive(displayIndex: targetDisplay, refWhiteNits: liveNits)
            }

            if parsed.flags.contains("--json") {
                if let res = configResult, liveState == nil {
                    try emitJSON(res)
                } else {
                    struct DisplayOptionsSetJSON: Codable {
                        let config: DisplayOptionsUpdateResult?
                        let liveHdrRefWhite: RDNA4HdrRefWhiteStateSnapshot?
                    }
                    try emitJSON(DisplayOptionsSetJSON(config: configResult, liveHdrRefWhite: liveState))
                }
            } else {
                if let st = liveState {
                    let dispLabel = (targetDisplay == GarnetHdrRefWhiteControl.displayAll) ? "all displays" : "display \(targetDisplay)"
                    let reqNits = parsedRefWhite ?? 0
                    let effLabel = (reqNits == 0 || reqNits == GarnetHdrRefWhiteControl.defaultNits)
                        ? "203 nits (hardware bypass)"
                        : "\(reqNits) nits"
                    print("Applied live HDR SDR reference white on \(dispLabel): \(effLabel)")
                    for h in st.heads where h.online || (targetDisplay != GarnetHdrRefWhiteControl.displayAll && UInt32(h.displayIndex) == targetDisplay) {
                        let stateStr = h.hdrActive ? (h.lutActive ? "HDR10 LUT active" : "HDR10 bypass") : "SDR (staged for next HDR10 session)"
                        print("  Display \(h.displayIndex): \(h.effectiveNits) nits (\(stateStr), peak \(h.peakNits) nits)")
                    }
                }
                if let res = configResult {
                    print("Updated display/HDR settings in \(res.configPath)")
                    print("  Backup:    \(res.backupPath)")
                    print("  boot-args: \(res.bootArgs)")
                    print("  Reboot required for config.plist boot-arg changes to take effect.")
                }
            }
            return 0
        default:
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Unknown display-options subcommand '\(sub)' (expected status or set)"
            ])
        }
    }

    private static func cmdSIP(_ args: [String]) throws -> Int32 {
        guard let sub = args.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "sip requires a subcommand: status, unlock-fs, or lock"
            ])
        }
        if sub == "-h" || sub == "--help" || sub == "help" {
            print("""
            Usage: garnetctl sip <subcommand> [options]
              status [--config <EFI-or-config.plist>] [--sysroot <dir>] [--json]
                Show live SIP status and optional OpenCore csr-active-config value.
              unlock-fs --config <EFI-or-config.plist> [--json]
                Surgically set OpenCore csr-active-config to 0x0002 (unlock Filesystem Protections for /Library/GPUBundles maintenance).
              lock --config <EFI-or-config.plist> [--json]
                Surgically re-lock OpenCore csr-active-config to 0x00000000 (Full SIP ON for daily BootKC runtime).
            """)
            return 0
        }
        let parsed = try parse(Array(args.dropFirst()), valueFlags: ["--config", "--sysroot"], boolFlags: ["--json"])
        switch sub {
        case "status":
            let env = buildEnv(sysRoot: parsed.options["--sysroot"])
            let sip = env.readSIPStatus()
            var configPath: String?
            var configCsrHex: String?
            if let cfg = parsed.options["--config"] ?? parsed.positional.first {
                let resolved = try OpenCoreValidator.resolveConfigURL(from: URL(fileURLWithPath: cfg))
                configPath = resolved.path
                if let val = try OpenCoreValidator.readCsrActiveConfig(configURL: resolved) {
                    configCsrHex = String(format: "0x%08x", val)
                }
            }
            if parsed.flags.contains("--json") {
                struct SIPStatusJSON: Encodable {
                    let sip: SIPStatusInfo
                    let configPath: String?
                    let configCsrActiveConfigHex: String?
                }
                try emitJSON(SIPStatusJSON(sip: sip, configPath: configPath, configCsrActiveConfigHex: configCsrHex))
            } else {
                print("Live SIP: \(sip.csrActiveConfigHex ?? "unknown") (filesystemProtectionsDisabled=\(sip.filesystemProtectionsDisabled), readyForAuxKC=\(sip.readyForAuxKC))")
                print("  Detail: \(sip.detail)")
                if let configPath {
                    print("  OpenCore config (\(configPath)): csr-active-config = \(configCsrHex ?? "unset")")
                }
            }
            return 0
        case "unlock-fs", "lock":
            let unlockFs = (sub == "unlock-fs")
            guard let targetPath = parsed.options["--config"] ?? parsed.positional.first else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [
                    NSLocalizedDescriptionKey: "sip \(sub) requires --config <EFI-or-config.plist>"
                ])
            }
            let res = try OpenCoreValidator.setBootKCSipFsMode(
                targetURL: URL(fileURLWithPath: targetPath),
                unlockFs: unlockFs
            )
            if parsed.flags.contains("--json") {
                try emitJSON(res)
            } else {
                print(res.message)
                print("  Config: \(res.configPath)")
                print("  Backup: \(res.backupPath)")
                print("  csr-active-config: \(res.csrActiveConfigHex)")
            }
            return 0
        default:
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Unknown sip subcommand '\(sub)' (expected status, unlock-fs, or lock)"
            ])
        }
    }

    private static func cmdInstall(_ args: [String]) throws -> Int32 {
        if args.first == "swap-dir" {
            let swapArgs = Array(args.dropFirst())
            guard swapArgs.count == 2 else {
                throw NSError(
                    domain: "garnetctl",
                    code: 2,
                    userInfo: [NSLocalizedDescriptionKey: "Usage: garnetctl install swap-dir <dirA> <dirB>"]
                )
            }
            try SystemDiskInstaller.swapDirectories(at: swapArgs[0], with: swapArgs[1])
            return 0
        }
        let parsed = try parse(
            args,
            valueFlags: ["--payload", "--dmg", "--sync-oc", "--sysroot", "--mode"],
            boolFlags: ["--with-vulkan", "--without-vulkan", "--dry-run", "--json", "--no-codesign-verify", "--allow-untrusted-payload", "--allow-nonroot-sandbox", "--experimental-navi48"]
        )
        guard let installVulkanICD = InstallOptions.resolveInstallVulkanICD(
            withVulkan: parsed.flags.contains("--with-vulkan"),
            withoutVulkan: parsed.flags.contains("--without-vulkan")
        ) else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "Cannot pass both --with-vulkan and --without-vulkan"])
        }
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        guard let resolvedMode = SystemDiskInstaller.resolveCLIInstallMode(
            explicitModeArg: parsed.options["--mode"],
            env: env
        ) else {
            let modeStr = parsed.options["--mode"] ?? ""
            throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "Invalid --mode '\(modeStr)' (expected auxkc or bootkc)"])
        }
        let installMode = resolvedMode.mode
        let verifySig = try resolveSigVerify(noCodesignVerify: parsed.flags.contains("--no-codesign-verify"), env: env)
        let allowSandbox = try resolveAllowNonRootSandbox(parsed.flags.contains("--allow-nonroot-sandbox"), env: env)
        let isDryRun = parsed.flags.contains("--dry-run")
        let allowUntrusted = parsed.flags.contains("--allow-untrusted-payload")
        if allowUntrusted {
            fputs("WARNING: --allow-untrusted-payload disables pinned Root CA payload trust verification\n", stderr)
        }

        return try withCLIResolvedPayload(
            explicitPayload: parsed.options["--payload"],
            explicitDMG: parsed.options["--dmg"],
            env: env
        ) { payloadURL in
            if resolvedMode.autoDetected && !parsed.flags.contains("--json") {
                print("Auto-detected BootKC installation; using --mode bootkc (pass --mode auxkc to override).")
            }
            if let warning = ChannelReleaseManager.downgradeWarning(payloadURL: payloadURL, env: env) {
                fputs("WARNING: \(warning)\n", stderr)
            }

            let opts = InstallOptions(
                installVulkanICD: installVulkanICD,
                dryRun: isDryRun,
                verifyCodeSignatures: verifySig,
                allowNonRootSandbox: allowSandbox,
                allowExperimentalNavi48: parsed.flags.contains("--experimental-navi48"),
                installMode: installMode,
                allowUntrustedPayload: allowUntrusted
            )
            let res = try SystemDiskInstaller.install(payloadURL: payloadURL, options: opts, env: env)
            var ocSyncedPath: String?
            if let syncOCPath = parsed.options["--sync-oc"], !syncOCPath.isEmpty, !isDryRun {
                let targetURL = URL(fileURLWithPath: syncOCPath)
                let barMode = inferExistingOCBarMode(configURL: targetURL, env: env, payloadURL: payloadURL, installMode: installMode)
                let keepFs = (installMode == .bootkc) && env.readSIPStatus().filesystemProtectionsDisabled
                let ocRes = try OpenCoreValidator.configure(
                    targetURL: targetURL,
                    mode: barMode,
                    amfiMode: nil,
                    payloadURL: payloadURL,
                    installMode: installMode,
                    keepFsSipUnlockedForInstall: keepFs,
                    expectedRootAnchor: allowUntrusted ? nil : GarnetBuildTrustAnchor.pinnedRoot,
                    env: env
                )
                ocSyncedPath = ocRes.configPath
            }
            if parsed.flags.contains("--json") {
                try emitJSON(res)
            } else {
                print(res.message)
                print("  Install Mode: \(res.installMode.rawValue)")
                print("  Layout: \(res.matchedShortId) (\(res.matchedLayoutId))")
                if let ocSyncedPath {
                    print("  Synced OpenCore EFI: \(ocSyncedPath)")
                }
                if res.firmwareStagedCount > 0 {
                    print("  Externalized Firmware Files: \(res.firmwareStagedCount) (\(GarnetPaths.firmwareDir))")
                }
                if res.legacyAuxKCKextsDetected {
                    print(res.dryRun
                        ? "  Legacy AuxKC Cleanup: /Library/Extensions/Garnet*.kext or AuxKC entries detected; will be automatically removed during BootKC install."
                        : "  Legacy AuxKC Cleanup: automatically removed legacy /Library/Extensions/Garnet*.kext and stripped Garnet entries from AuxKC.")
                }
                print("  VA-GVA Driver: \(res.vaDriverInstalled ? "installed (\(GarnetPaths.vaDriverBundlePath))" : "not bundled")")
                let mediaExt = res.mediaExtension ?? DiagnosticsManager.collectMediaExtensionStatus(env: env)
                print("  MediaExtension (AV1/VP9): \(mediaExt.summary)")
                if mediaExt.needsUserAction, let guidance = mediaExt.actionGuidance {
                    print("  MediaExtension Action: \(guidance)")
                    print("  Open Settings Command: open \(GarnetPaths.mediaExtensionSettingsURL)")
                }
                print("  Vulkan ICD: \(res.vulkanICDInstalled ? "enabled (default)" : "disabled")")
                print("  Foreign AuxKC kexts preserved: \(res.preservedForeignAuxKexts.count)")
                for fk in res.preservedForeignAuxKexts {
                    print("    - \(fk.bundleID): \(fk.bundlePath)")
                }
                if let bak = res.backupDirectory {
                    print("  Backup: \(bak)")
                }
            }
            return 0
        }
    }

    private static func cmdPrepareDowngrade(_ args: [String]) throws -> Int32 {
        let parsed = try parse(
            args,
            valueFlags: ["--sysroot"],
            boolFlags: ["--dry-run", "--json", "--allow-nonroot-sandbox"]
        )
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let allowSandbox = try resolveAllowNonRootSandbox(parsed.flags.contains("--allow-nonroot-sandbox"), env: env)
        let res = try DowngradeAndUpgradeBridge.prepareForLegacyDowngrade(
            dryRun: parsed.flags.contains("--dry-run"),
            allowNonRootSandbox: allowSandbox,
            env: env
        )
        if parsed.flags.contains("--json") {
            try emitJSON(res)
        } else {
            print(res.message)
            for path in res.removedPaths {
                print("  - \(res.dryRun ? "planned" : "removed"): \(path)")
            }
            for key in res.clearedNVRAMKeys {
                print("  - nvram: \(key)")
            }
        }
        return 0
    }

    private static func cmdInspectPayload(_ args: [String]) throws -> Int32 {
        let parsed = try parse(
            args,
            valueFlags: ["--payload", "--dmg", "--sysroot"],
            boolFlags: ["--json", "--no-codesign-verify"]
        )
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let verifySig = try resolveSigVerify(noCodesignVerify: parsed.flags.contains("--no-codesign-verify"), env: env)
        guard let rawPath = parsed.options["--dmg"] ?? parsed.options["--payload"] ?? parsed.positional.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "inspect-payload requires --dmg <file> or --payload <dir-or-app>"])
        }
        let info = try DowngradeAndUpgradeBridge.inspectExternalPayload(
            from: URL(fileURLWithPath: rawPath),
            verifyCodeSignatures: verifySig,
            env: env
        )
        if parsed.flags.contains("--json") {
            try emitJSON(info)
        } else {
            print("External Payload: Garnet \(info.garnetVersion) (\(info.sourceKind), chip=\(info.targetSilicon) [\(info.targetPCIIDs)])")
            print("  Pre-0.4.0 Layout: \(info.isPre040Layout ? "yes" : "no")")
            print("  Trust Anchor: \(info.trustAnchorEnabled ? (info.trustAnchorSKID ?? "enabled") : "ad-hoc")")
            if let warn = info.downgradeWarning {
                print("  Notice: \(warn)")
            }
        }
        return 0
    }

    private static func cmdRebuildAux(_ args: [String]) throws -> Int32 {
        let parsed = try parse(
            args,
            valueFlags: ["--sysroot"],
            boolFlags: ["--dry-run", "--json", "--allow-nonroot-sandbox"]
        )
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let allowSandbox = try resolveAllowNonRootSandbox(parsed.flags.contains("--allow-nonroot-sandbox"), env: env)
        let opts = RebuildAuxOptions(
            dryRun: parsed.flags.contains("--dry-run"),
            allowNonRootSandbox: allowSandbox
        )
        let res = try SystemDiskInstaller.rebuildAuxKC(options: opts, env: env)
        if parsed.flags.contains("--json") {
            try emitJSON(res)
        } else {
            print(res.message)
            for line in res.diagnostics {
                print("  - \(line)")
            }
            if let bak = res.backupDirectory {
                print("  Backup: \(bak)")
            }
        }
        return 0
    }

    private static func cmdUninstall(_ args: [String]) throws -> Int32 {
        let parsed = try parse(
            args,
            valueFlags: ["--sysroot"],
            boolFlags: ["--remove-denylist", "--dry-run", "--json", "--allow-nonroot-sandbox"]
        )
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let allowSandbox = try resolveAllowNonRootSandbox(parsed.flags.contains("--allow-nonroot-sandbox"), env: env)
        let opts = UninstallOptions(
            removeDenylist: parsed.flags.contains("--remove-denylist"),
            dryRun: parsed.flags.contains("--dry-run"),
            allowNonRootSandbox: allowSandbox,
            skipRestrictedBundles: ProcessInfo.processInfo.environment["GARNET_RECOVERY_DAEMON"] == "1"
        )
        let res = try SystemDiskInstaller.uninstall(options: opts, env: env)
        if parsed.flags.contains("--json") {
            try emitJSON(res)
        } else {
            print(res.message)
            print("  Denylist preserved: \(res.preservedDenylist)")
            print("  Foreign AuxKC kexts preserved: \(res.preservedForeignAuxKexts.count)")
            print("  Paths removed/planned: \(res.removedPaths.count)")
            for path in res.residualPaths {
                print("  RESIDUAL (SIP protected): \(path)")
            }
        }
        // 3 tells the recovery script that protected bundles are still there.
        return res.residualPaths.isEmpty || res.dryRun ? 0 : 3
    }

    private static func cmdStatus(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--sysroot"], boolFlags: ["--json"])
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let rep = DiagnosticsManager.collectStatus(env: env)
        if parsed.flags.contains("--json") {
            try emitJSON(rep)
        } else {
            let garnetState = rep.driverAttached ? "true" : (rep.driverLoaded ? "true (parked/not attached)" : "false")
            let hdauStateSuffix = rep.hdauState.map { " (\($0))" } ?? ""
            print("Kexts Loaded: Garnet=\(garnetState), GarnetHDAU=\(rep.hdauLoaded)\(hdauStateSuffix), GarnetAccel=\(rep.accelLoaded), GarnetPCIBarCompat=\(rep.pciBarCompatLoaded), SMCGarnetGPU=\(rep.smcLoaded)")
            print("Installed Version: \(rep.installedVersion ?? "none")")
            if let runningVer = rep.loadedDriverVersion {
                let buildSuffix = rep.loadedDriverBuild.map { " (build \($0))" } ?? ""
                print("Running Kext Version: \(runningVer)\(buildSuffix)")
                if rep.runningKextVersionMismatch {
                    print("WARNING: Running kext version (\(runningVer)) differs from installed Data-volume payload (\(rep.installedVersion ?? "none")); update EFI/OC/Kexts/ or AuxKC and reboot so kernel and userspace versions match.")
                }
            }
            if let bs = rep.bootState {
                let br = rep.bootReason.map { " (reason=\($0))" } ?? ""
                let bt = rep.bootTimings.map { " | Timings: \($0)" } ?? ""
                print("Boot State: \(bs)\(br)\(bt)")
            }
            print("BAR0 Size: \(rep.bar0CurrentMB.map { "\($0) MB" } ?? "unknown") | Display: \(rep.displayPrimaryStatus ?? "unknown")")
            print("Multi-Display (DP / HDMI): \(rep.multiDisplay.summary)")
            print("GarnetPCIBarCompat: mode=\(rep.iopciCompatMatchMode ?? "none"), IOPCIFamilyUUID=\(rep.iopciCompatUUID ?? "unknown")")
            print("SIP Ready For AuxKC: \(rep.sipReadyForAuxKC) | Vulkan ICD: \(rep.vulkanInstalled ? "installed" : "not installed") | VideoToolbox Bridge: \(rep.videoToolboxBridgeInstalled ? "installed" : "not installed") | VA-GVA Driver: \(rep.vaDriverInstalled ? "installed" : "not installed") | Denylist Entries: \(rep.denylistCount)")
            print("MediaExtension: \(rep.mediaExtension.summary)")
            if let guidance = rep.mediaExtension.actionGuidance {
                print("MediaExtension Action: \(guidance)")
                print("Open Settings Command: open \(GarnetPaths.mediaExtensionSettingsURL)")
            }
            print("Hardware Video: \(rep.hardwareVideo.summary)")
            if rep.s3Telemetry.isAvailable {
                print("S3 Deep Sleep: \(rep.s3Telemetry.badge) — \(rep.s3Telemetry.summary)")
            }
            if rep.runPmTelemetry.isAvailable {
                print("Runtime PM (BACO/BAMACO): \(rep.runPmTelemetry.badge) — \(rep.runPmTelemetry.summary)")
            }
            if let pat = rep.patStatus {
                print("IA32_PAT WC: \(pat)")
            }
            if let thermal = rep.thermalStatus {
                print("Thermal: \(thermal)")
            }
            let amfiSummary: String
            if rep.garnetAnchorLoaded && rep.amfiDisabledByBootArg {
                amfiSummary = "Disabled by amfi=0x80 (AMFIAnchor InstallStatus=\(rep.amfiAnchorInstallStatus.map(String.init) ?? "1") is ready — remove amfi=0x80 to re-enable AMFI)"
            } else if rep.garnetAnchorLoaded {
                amfiSummary = "AMFIAnchor active (InstallStatus=\(rep.amfiAnchorInstallStatus.map(String.init) ?? "1"), org.garnet.code-signing loaded)"
            } else if rep.amfiDisabledByBootArg {
                amfiSummary = "Legacy amfi=0x80"
            } else if rep.amfiAnchorLoaded {
                amfiSummary = "AMFIAnchor present (InstallStatus=\(rep.amfiAnchorInstallStatus.map(String.init) ?? "?"), org.garnet.code-signing NOT loaded)"
            } else {
                amfiSummary = "Not configured"
            }
            print("AMFI Trust Mode: \(amfiSummary)")
            print("Security Posture: \(rep.securityPosture.summary)")
            print("Watchdog: \(rep.bootWatchdog.summary)")
            if let notice = rep.recoveryCompleteNotice {
                print("Recovery Notice: \(notice.replacingOccurrences(of: "\n", with: " | "))")
            }
            let smuTag: String = {
                switch rep.smuTelemetryState {
                case .verified: return "verified"
                case .unverified: return "UNVERIFIED"
                case .unavailable: return "unavailable"
                }
            }()
            let smuRange = rep.smuMetricsPlausible.map { $0 ? ", rangeCheck=passed" : ", rangeCheck=FAILED" } ?? ""
            print("SMU Telemetry: \(smuTag) (if=\(rep.smuDriverIfVersion ?? "unknown")\(smuRange))")
            if let vram = rep.vramStatSummary {
                print("VRAM Summary: \(vram)")
            }
            print("macOS Update Warning: \(PreflightChecker.macOSUpdateWarning)")
        }
        return 0
    }

    private static func cmdVerify(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--sysroot"], boolFlags: ["--vm-load-only", "--video", "--json"])
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let rep = VerifyManager.run(
            vmLoadOnly: parsed.flags.contains("--vm-load-only"),
            videoOnly: parsed.flags.contains("--video"),
            env: env
        )
        if parsed.flags.contains("--json") {
            try emitJSON(rep)
        } else {
            print("Garnet Verify (\(rep.mode)): \(rep.passed ? "PASS" : "FAIL")")
            if let bs = rep.bootState {
                let br = rep.bootReason.map { " reason=\($0)" } ?? ""
                let bt = rep.bootTimings.map { " timings=\($0)" } ?? ""
                print("  BootState: \(bs)\(br)\(bt)")
            }
            for c in rep.checks {
                print("  [\(c.passed ? "PASS" : "FAIL")] \(c.name): \(c.detail)")
            }
            if rep.mode == "native", let video = rep.videoSelfcheck {
                for item in video.checks {
                    print("    [\(item.status.rawValue.uppercased())] \(item.name): \(item.detail)")
                }
            }
            for r in rep.remedies {
                print("  Remedy: \(r)")
            }
        }
        return rep.passed ? 0 : 1
    }

    private static func cmdWatchdog(_ args: [String]) throws -> Int32 {
        guard let sub = args.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "watchdog requires subcommand: status | reset"])
        }
        let parsed = try parse(Array(args.dropFirst()), valueFlags: [], boolFlags: ["--json"])
        let env = buildEnv(sysRoot: nil)

        switch sub {
        case "status":
            let report = DiagnosticsManager.collectStatus(env: env)
            if parsed.flags.contains("--json") {
                try emitJSON(report.bootWatchdog)
            } else {
                print("Watchdog: \(report.bootWatchdog.summary)")
            }
            return 0
        case "reset":
            guard env.effectiveUID == 0 else {
                throw NSError(domain: "garnetctl", code: 1, userInfo: [NSLocalizedDescriptionKey: "watchdog reset requires root; use sudo or Garnet.app"])
            }
            let result = DiagnosticsManager.resetBootWatchdog(env: env)
            if parsed.flags.contains("--json") {
                try emitJSON(WatchdogResetJSON(ok: result.ok, message: result.message))
            } else {
                print(result.message)
            }
            return result.ok ? 0 : 1
        default:
            throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "Unknown watchdog subcommand '\(sub)'"])
        }
    }

    private static func cmdDenylist(_ args: [String]) throws -> Int32 {
        guard let sub = args.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "denylist requires subcommand: list | add-app | add-bundle | add-proc | remove-bundle | remove-proc | clear | sync"])
        }
        let parsed = try parse(
            Array(args.dropFirst()),
            valueFlags: ["--sysroot"],
            boolFlags: ["--json", "--no-proc-fallback", "--no-sync"]
        )
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let syncLive = !parsed.flags.contains("--no-sync")

        switch sub {
        case "list":
            let list = try DenylistManager.load(env: env)
            if parsed.flags.contains("--json") {
                try emitJSON(list)
            } else {
                for e in list { print(e.rawLine) }
            }
            return 0
        case "add-app":
            guard let appPath = parsed.positional.first else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "denylist add-app requires <path/to/App.app>"])
            }
            let res = try DenylistManager.addAppBundle(
                at: URL(fileURLWithPath: appPath),
                env: env,
                includeProcFallback: !parsed.flags.contains("--no-proc-fallback"),
                syncLiveKernel: syncLive
            )
            if parsed.flags.contains("--json") {
                struct AddAppOut: Encodable {
                    let metadata: AppBundleMetadata
                    let entries: [DenylistEntry]
                }
                try emitJSON(AddAppOut(metadata: res.metadata, entries: res.entries))
            } else {
                print("Added app \(res.metadata.appPath) (bundle=\(res.metadata.bundleIdentifier ?? "none"), proc=\(res.metadata.executableName ?? "none"))")
            }
            return 0
        case "add-bundle":
            guard let bid = parsed.positional.first else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "denylist add-bundle requires <CFBundleIdentifier>"])
            }
            let entries = try DenylistManager.add(kind: .bundle, value: bid, env: env, syncLiveKernel: syncLive)
            if parsed.flags.contains("--json") { try emitJSON(entries) } else { print("Added bundle:\(bid)") }
            return 0
        case "add-proc":
            guard let proc = parsed.positional.first else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "denylist add-proc requires <process-name>"])
            }
            let entries = try DenylistManager.add(kind: .proc, value: proc, env: env, syncLiveKernel: syncLive)
            if parsed.flags.contains("--json") { try emitJSON(entries) } else { print("Added proc:\(proc)") }
            return 0
        case "remove-bundle":
            guard let bid = parsed.positional.first else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "denylist remove-bundle requires <CFBundleIdentifier>"])
            }
            let entries = try DenylistManager.remove(kind: .bundle, value: bid, env: env, syncLiveKernel: syncLive)
            if parsed.flags.contains("--json") { try emitJSON(entries) } else { print("Removed bundle:\(bid)") }
            return 0
        case "remove-proc":
            guard let proc = parsed.positional.first else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "denylist remove-proc requires <process-name>"])
            }
            let entries = try DenylistManager.remove(kind: .proc, value: proc, env: env, syncLiveKernel: syncLive)
            if parsed.flags.contains("--json") { try emitJSON(entries) } else { print("Removed proc:\(proc)") }
            return 0
        case "clear":
            try DenylistManager.clear(env: env, syncLiveKernel: syncLive)
            if parsed.flags.contains("--json") { try emitJSON([DenylistEntry]()) } else { print("Cleared denylist") }
            return 0
        case "sync":
            DenylistManager.syncAllToLiveKernel(env: env)
            let entries = try DenylistManager.load(env: env)
            if parsed.flags.contains("--json") { try emitJSON(entries) } else { print("Synced proc entries to live kernel") }
            return 0
        default:
            throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "Unknown denylist subcommand '\(sub)'"])
        }
    }

    private static func resolveProfileStoreURL(_ storePath: String?) -> URL {
        if let storePath, !storePath.isEmpty {
            return URL(fileURLWithPath: storePath).standardizedFileURL
        }
        return AppColdCacheConfig.defaultStoreURL()
    }

    private static func formatProfileSummary(_ p: AppPerformanceProfile) -> String {
        var flags: [String] = [
            "async-pso=\(p.asyncPSO ? "on" : "off")",
            "afmf=\(p.experimentalAFMF ? "on" : "off")"
        ]
        if p.experimentalAFMF || !p.afmfStrict {
            flags.append("afmf-strict=\(p.afmfStrict ? "on" : "off")")
        }
        if let cap = AppColdCacheConfig.normalizeFpsCap(p.fpsCap) {
            flags.append("fps-cap=\(cap)")
        }
        if p.gameMode == true {
            flags.append("game-mode=on")
        }
        if p.disableAsyncPrewarm { flags.append("no-async-prewarm=on") }
        if p.disableGPL { flags.append("no-gpl=on") }
        if p.disableDiskCache { flags.append("no-disk-cache=on") }
        let pathSuffix = p.appPath.map { " (\($0))" } ?? ""
        return "\(p.id) [\(flags.joined(separator: ", "))]\(pathSuffix)"
    }

    private static func cmdAppProfile(_ args: [String]) throws -> Int32 {
        let parsed = try AppColdCacheConfig.parseAppProfileCLIArgs(args)
        switch parsed {
        case .list(let storePath, let json):
            let storeURL = resolveProfileStoreURL(storePath)
            let profiles = try AppColdCacheConfig.load(from: storeURL)
            if json {
                try emitJSON(profiles)
            } else if profiles.isEmpty {
                print("No per-app performance profiles configured (\(storeURL.path)).")
            } else {
                for p in profiles {
                    print(formatProfileSummary(p))
                }
            }
            return 0
        case .show(let target, let storePath, let json):
            let storeURL = resolveProfileStoreURL(storePath)
            guard let profile = try AppColdCacheConfig.find(target: target, in: storeURL) else {
                throw AppColdCacheError.targetNotFound("No profile matched '\(target)'")
            }
            if json {
                try emitJSON(profile)
            } else {
                print("Profile: \(formatProfileSummary(profile))")
                print("  Display Name: \(profile.displayName)")
                print("  Experimental AFMF: \(profile.experimentalAFMF ? "on" : "off") (adaptive guard: \(profile.afmfStrict ? "on" : "off"))")
                if let cap = AppColdCacheConfig.normalizeFpsCap(profile.fpsCap) {
                    print("  Frame Rate Cap: \(cap) FPS")
                }
                if profile.gameMode == true {
                    print("  Game Mode: on")
                }
                let overrides = AppColdCacheConfig.profileEnvironmentOverrides(for: profile, baseEnv: [:])
                if overrides.isEmpty {
                    print("  Scoped overrides: none (default synchronous rendering)")
                } else {
                    let rendered = overrides.keys.sorted().map { "\($0)=\(overrides[$0] ?? "")" }.joined(separator: " ")
                    print("  Scoped overrides: \(rendered)")
                }
            }
            return 0
        case .set(let target, let patch, let storePath, let json):
            let storeURL = resolveProfileStoreURL(storePath)
            let res = try AppColdCacheConfig.upsertTarget(target, patch: patch, in: storeURL)
            if json {
                try emitJSON(res.profile)
            } else {
                print("Saved profile: \(formatProfileSummary(res.profile))")
                let overrides = AppColdCacheConfig.profileEnvironmentOverrides(for: res.profile, baseEnv: [:])
                if overrides.isEmpty {
                    print("  Scoped overrides: none (default synchronous rendering)")
                } else {
                    let rendered = overrides.keys.sorted().map { "\($0)=\(overrides[$0] ?? "")" }.joined(separator: " ")
                    print("  Scoped overrides: \(rendered)")
                }
            }
            return 0
        case .remove(let target, let storePath, let json):
            let storeURL = resolveProfileStoreURL(storePath)
            let res = try AppColdCacheConfig.remove(target: target, in: storeURL)
            if json {
                struct RemoveOut: Encodable {
                    let removed: Bool
                    let profiles: [AppPerformanceProfile]
                }
                try emitJSON(RemoveOut(removed: res.removed, profiles: res.profiles))
            } else if res.removed {
                print("Removed profile for '\(target)'.")
            } else {
                print("No profile matched '\(target)'.")
            }
            return 0
        }
    }

    private static func cmdLaunch(_ args: [String]) throws -> Int32 {
        let opts = try AppColdCacheConfig.parseLaunchCLIArgs(args)
        let storeURL = resolveProfileStoreURL(opts.storePath)
        let plan = try AppColdCacheConfig.prepareLaunch(
            target: opts.target,
            extraArgs: opts.extraArgs,
            forceAsyncPSO: opts.forceAsyncPSO,
            storeURL: storeURL,
            baseEnv: ProcessInfo.processInfo.environment
        )
        struct LaunchSummaryJSON: Encodable {
            let targetKind: AppLaunchTargetKind
            let resolvedTarget: String
            let executablePath: String
            let arguments: [String]
            let overrides: [String: String]
            let profile: AppPerformanceProfile?
            let dryRun: Bool
        }
        if opts.dryRun {
            if opts.json {
                try emitJSON(LaunchSummaryJSON(
                    targetKind: plan.targetKind,
                    resolvedTarget: plan.resolvedTarget,
                    executablePath: plan.executablePath,
                    arguments: plan.arguments,
                    overrides: plan.overrides,
                    profile: plan.profile,
                    dryRun: true
                ))
            } else {
                let envText = plan.overrides.isEmpty
                    ? "none (default synchronous rendering)"
                    : plan.overrides.keys.sorted().map { "\($0)=\(plan.overrides[$0] ?? "")" }.joined(separator: " ")
                print("Dry-run launch: \(plan.executablePath) \(plan.arguments.joined(separator: " "))")
                print("  Scoped overrides: \(envText)")
            }
            return 0
        }

        let code = try AppColdCacheConfig.executeLaunch(plan)
        if opts.json && code == 0 {
            try emitJSON(LaunchSummaryJSON(
                targetKind: plan.targetKind,
                resolvedTarget: plan.resolvedTarget,
                executablePath: plan.executablePath,
                arguments: plan.arguments,
                overrides: plan.overrides,
                profile: plan.profile,
                dryRun: false
            ))
        }
        return code
    }

    private static func cmdExportPCIBarCompat(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--payload", "--out"], boolFlags: ["--json"])
        guard let outPath = parsed.options["--out"] ?? parsed.positional.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "export-pcibarcompat requires --out <dest-dir>"])
        }
        let payloadURL = try resolvePayloadURL(explicit: parsed.options["--payload"])
        let dst = try SystemDiskInstaller.exportPCIBarCompat(
            fromPayload: payloadURL,
            toDestination: URL(fileURLWithPath: outPath)
        )
        if parsed.flags.contains("--json") {
            try emitJSON(["exportedPath": dst.path])
        } else {
            print("Exported GarnetPCIBarCompat.kext to: \(dst.path)")
            print("Place into OpenCore EFI/OC/Kexts/ manually; do not copy to /Library/Extensions/.")
        }
        return 0
    }

    private static func cmdExportRecoveryTool(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--payload", "--out"], boolFlags: ["--json", "--allow-untrusted-payload"])
        guard let outPath = parsed.options["--out"] ?? parsed.positional.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "export-recovery-tool requires --out <dest-dir>"])
        }
        let allowUntrusted = parsed.flags.contains("--allow-untrusted-payload")
        if allowUntrusted {
            fputs("WARNING: --allow-untrusted-payload disables pinned Root CA payload trust verification\n", stderr)
        }
        let payloadURL = try resolvePayloadURL(explicit: parsed.options["--payload"])
        let dst = try SystemDiskInstaller.exportRecoverEFI(
            fromPayload: payloadURL,
            toDestination: URL(fileURLWithPath: outPath),
            allowUntrustedPayload: allowUntrusted
        )
        if parsed.flags.contains("--json") {
            try emitJSON(["exportedPath": dst.path])
        } else {
            print("Exported GarnetRecover.efi to: \(dst.path)")
            print("Place into OpenCore EFI/OC/Tools/ and enable under Misc -> Tools.")
        }
        return 0
    }

    private static func cmdExportAnchorInjector(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--payload", "--out"], boolFlags: ["--json", "--allow-untrusted-payload"])
        guard let outPath = parsed.options["--out"] ?? parsed.positional.first else {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "export-anchor-injector requires --out <dest-dir>"])
        }
        let allowUntrusted = parsed.flags.contains("--allow-untrusted-payload")
        if allowUntrusted {
            fputs("WARNING: --allow-untrusted-payload disables pinned Root CA payload trust verification\n", stderr)
        }
        let payloadURL = try resolvePayloadURL(explicit: parsed.options["--payload"])
        let dst = try SystemDiskInstaller.exportAnchorInjector(
            fromPayload: payloadURL,
            toDestination: URL(fileURLWithPath: outPath),
            allowUntrustedPayload: allowUntrusted
        )
        if parsed.flags.contains("--json") {
            try emitJSON(["exportedPath": dst.path])
        } else {
            print("Exported GarnetAnchorInjector.kext to: \(dst.path)")
            print("Place into OpenCore EFI/OC/Kexts/ after Lilu.kext and AMFIAnchor.kext.")
        }
        return 0
    }

    private static func cmdExportDiag(_ args: [String]) throws -> Int32 {
        let parsed = try parse(args, valueFlags: ["--out", "--payload", "--sysroot"], boolFlags: ["--json"])
        let outPath = parsed.options["--out"] ?? parsed.positional.first ?? DiagnosticsManager.defaultDiagnosticsArchiveURL().path
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        let payloadURL: URL?
        if let explicitPayload = parsed.options["--payload"], !explicitPayload.isEmpty {
            payloadURL = URL(fileURLWithPath: explicitPayload)
        } else {
            payloadURL = try? resolvePayloadURL(explicit: nil)
        }
        let archiveURL = try DiagnosticsManager.exportSanitizedDiagnostics(
            toArchive: URL(fileURLWithPath: outPath),
            env: env,
            payloadURL: payloadURL
        )
        if parsed.flags.contains("--json") {
            try emitJSON(["archivePath": archiveURL.path])
        } else {
            print("Exported sanitized diagnostics bundle to: \(archiveURL.path)")
        }
        return 0
    }

    private static func cmdPrewarmShaders(_ args: [String]) throws -> Int32 {
        let parsed = try parse(
            args,
            valueFlags: ["--cache-dir", "--max-seconds", "--max-memory-mb", "--category", "--sysroot"],
            boolFlags: ["--dry-run", "--json"]
        )
        let env = buildEnv(sysRoot: parsed.options["--sysroot"])
        var maxSec: Int? = nil
        if let raw = parsed.options["--max-seconds"] {
            guard let v = Int(raw), v > 0 else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [
                    NSLocalizedDescriptionKey: "Invalid --max-seconds '\(raw)' (expected positive integer)"
                ])
            }
            maxSec = v
        }
        var maxMem: Int? = nil
        if let raw = parsed.options["--max-memory-mb"] {
            guard let v = Int(raw), v > 0 else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [
                    NSLocalizedDescriptionKey: "Invalid --max-memory-mb '\(raw)' (expected positive integer)"
                ])
            }
            maxMem = v
        }
        let category = parsed.options["--category"]
        if let category, !["all", "meta", "ui", "compute"].contains(category) {
            throw NSError(domain: "garnetctl", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Invalid --category '\(category)' (expected all, meta, ui, or compute)"
            ])
        }
        let res = SystemDiskInstaller.runShaderPrewarmBestEffort(
            env: env,
            cacheDir: parsed.options["--cache-dir"],
            maxSeconds: maxSec,
            maxMemoryMB: maxMem,
            category: category,
            dryRun: parsed.flags.contains("--dry-run")
        )
        if parsed.flags.contains("--json") {
            try emitJSON(res)
        } else {
            print("Shader prewarm: status=\(res.status) cacheDir=\(res.cacheDir) detail=\(res.detail)")
        }
        return res.exitCode
    }

    private static func printUsage() {
        print("""
        Usage: garnetctl <command> [options]
          preflight [--payload <dir>] [--mode auxkc|bootkc] [--sysroot <dir>] [--json]
          validate-oc --config <config.plist> [--mode full|small|auxkc|bootkc] [--bar full|small] [--install-mode auxkc|bootkc] [--amfi anchor|legacy] [--json]
          configure-oc --config <EFI-or-config.plist> [--mode full|small|auxkc|bootkc] [--bar full|small] [--install-mode auxkc|bootkc] [--amfi anchor|legacy] [--seal-ssv] [--payload <dir>|--dmg <file>] [--allow-untrusted-payload] [--json]
          restore-oc --config <EFI-or-config.plist> [--backup <path>] [--strip-only] [--json]
          multi-display <status|enable|disable> [--config <EFI-or-config.plist>] [--json]
            Toggle automatic DP / HDMI multi-display for up to 4 displays (enabled by default; sets garnet-multi-display=0 to disable, reboot required; alias: dual-display).
          display-options <status|set> [--config <EFI-or-config.plist>] [--hdr on|off] [--hdr-refwhite <80..1000|auto>] [--hdr-slider off|auto|force] [--live] [--display <0..3|all>] [--link-bpc 8|10|12] [--high-refresh-synth on|off] [--scaler on|off] [--uhbr on|off] [--dp-dsc on|off] [--vrr off|standby|force] [--hdmi-frl on|off] [--defaults] [--json]
            Inspect or update display, high-refresh, HiDPI, DSC, and HDR10 options (pass --live with --hdr-refwhite to update active HDR10 displays immediately without rebooting).
          display-rotate <status|list|set> [<0|90|180|270>] [--display <index|0xHEX|main>] [--json]
            Inspect online displays or rotate a display (0, 90, 180, or 270 degrees) via IOKit framebuffer transform.
          sip <status|unlock-fs|lock> [--config <EFI-or-config.plist>] [--json]
            Inspect SIP status or surgically toggle OpenCore csr-active-config between 0x0002 (unlock-fs for /Library/GPUBundles) and 0x00000000 (lock Full SIP).
          migrate-bootkc <status|stage|purge-legacy|tighten-sip|reset-state> [--config <EFI-or-config.plist>] [--payload <dir>] [--dry-run] [--sysroot <dir>] [--json]
            Guided three-step Pure BootKC migration with reboot-verified SIP tightening (Darwin 24/25).
          channel <status|set|check> [stable|cutting-edge] [--candidate <dir-or-file>] [--releases-url <https-url>] [--force-channel] [--config <path>] [--json]
            Inspect or change release channel (default stable) and check for verified updates.
          install [--payload <dir>|--dmg <file>] [--sync-oc <EFI-or-config.plist>] [--mode auxkc|bootkc] [--with-vulkan|--without-vulkan] [--experimental-navi48] [--allow-untrusted-payload] [--dry-run] [--json]
            Auto-detects active BootKC installations when --mode is omitted; pass --dmg <file> (with optional --sync-oc) to install or downgrade from an external release image.
          prepare-downgrade [--dry-run] [--sysroot <dir>] [--json]
            Remove 0.4.0-exclusive system-disk bundles, caches, helper registration, and OverDrive V2 NVRAM state before running a standalone 0.3.x installer.
          rebuild-aux [--dry-run] [--sysroot <dir>] [--json]
            Re-verify installed kexts & host KC layout and atomically rebuild AuxiliaryKernelExtensions.kc after macOS point updates.
          uninstall [--remove-denylist] [--dry-run] [--json]
          status [--json]
          verify [--vm-load-only] [--video] [--sysroot <dir>] [--json]
          watchdog status [--json]
          watchdog reset
          vt-run -- <command> [args...]
          app-profile list [--store <path>] [--json]
          app-profile show <app-or-id> [--store <path>] [--json]
          app-profile set <app-or-id> [--async-pso=on|off] [--afmf=on|off] [--afmf-strict=on|off] [--fps-cap=<N|off>] [--game-mode=on|off] [--mps-fp32-exact=on|off] [--smu-profile=<name|none>] [--no-async-prewarm=on|off] [--no-gpl=on|off] [--no-disk-cache=on|off] [--store <path>] [--json]
          app-profile remove <app-or-id> [--store <path>] [--json]
          launch [--async-pso] [--store <path>] [--dry-run] [--json] <app-or-bundle-id> [-- args...]
          denylist <list|add-app|add-bundle|add-proc|remove-bundle|remove-proc|clear|sync> [...]
          vulkan status [--sysroot <dir>] [--json]
          vulkan enable [--wsi-mode auto|metal|iosurface|vram-shadow] [--sysroot <dir>] [--json]
          vulkan disable [--sysroot <dir>] [--json]
          vulkan apply-session-env [--sysroot <dir>] [--json]
          vulkan wsi-mode <auto|metal|iosurface|vram-shadow> [--sysroot <dir>] [--json]
          vulkan deny <add|remove|list> [target] [--scope system|user|merged] [--sysroot <dir>] [--json]
          vulkan scan [--sysroot <dir>] [--json]
          vulkan steam <override|clear> <appid> [--vdf <path>] [--wsi-mode auto|metal|iosurface|vram-shadow] [--sysroot <dir>] [--json]
          vulkan bottle <list|enable|undo|run> [name] [--opengl46] [--crossover-app <path>] [--dry-run] [--sysroot <dir>] [--json] [-- args...]
          opengl status [--sysroot <dir>] [--json]
          opengl enable [--sysroot <dir>] [--json]
          opengl disable [--sysroot <dir>] [--json]
          opengl apply-session-env [--sysroot <dir>] [--json]
          opengl global-lwjgl <on|off> [--sysroot <dir>] [--json]
          opengl mode <whitelist|denylist> [--scope system|user|merged] [--sysroot <dir>] [--json]
          opengl allow <add|remove|list> [target] [--scope system|user|merged] [--sysroot <dir>] [--json]
          opengl deny <add|remove|list> [target] [--scope system|user|merged] [--sysroot <dir>] [--json]
          opengl minecraft-args [--json]
          opengl test [--onscreen] [--sysroot <dir>] [--json]
          cache status [--root <dir>] [--budget-mib <N>] [--ttl-days <N>] [--json]
          cache prune [--dry-run] [--background] [--budget-mib <N>] [--ttl-days <N>] [--root <dir>] [--json]
          cache clear --yes [--root <dir>] [--json]
          cache janitor <status|install|uninstall> [--cli-path <path>] [--json]
          prewarm-shaders [--cache-dir <dir>] [--max-seconds <N>] [--max-memory-mb <N>] [--category <all|meta|ui|compute>] [--dry-run] [--sysroot <dir>] [--json]
            Compile the local high-value first-launch shader corpus into the read-only system GRBA v4 prewarm cache (respects GARNET_SKIP_SHADER_PREWARM=1).
          plugin list [--plugins-dir <dir>] [--json]
          plugin probe <path-to-bundle-or-dylib> [--json]
          plugin install <path-to-bundle-or-dylib> [--trust-quarantine] [--plugins-dir <dir>] [--json]
          plugin remove <plugin-id> [--plugins-dir <dir>] [--json]
          fx status [--app <bundle-id-or-exec>] [--config <path>] [--json]
          fx set [--upscaler auto|fsr3|apple|off] [--framegen auto|fsr3|mlfg|plugin|off] [--plugin <id>] [--app <id>] [--clear-app <id>] [--config <path>] [--json]
          trace [--duration <seconds>] [--out <file.pftrace>]
          fan status [--gpu <index>] [--json]
          fan set <0-100>% [--lease] [--save] [--gpu <index>]
          fan curve <t1:p1,t2:p2,t3:p3,t4:p4,t5:p5> [--zero-rpm on|off] [--stop-temp <C>] [--hysteresis <C>] [--lease] [--save] [--gpu <index>]
          fan zero-rpm <on|off> [--stop-temp <C>] [--hysteresis <C>] [--save] [--gpu <index>]
          fan ppt <signed-pct>% | reset [--save] [--gpu <index>]
          fan auto [--save] [--gpu <index>]
          fan reset [--gpu <index>]
          fan saved-status [--profile-path <path>] [--json]
          fan apply-saved [--gpu <index>] [--wait-seconds <0-120>] [--dry-run] [--profile-path <path>]
          fan clear-saved [--gpu <index>] [--profile-path <path>] [--json]
          tuning <status|set|curve|zero-rpm|ppt|auto|reset|saved-status|apply-saved|clear-saved> [...]
          ppt status [--json] | <signed-pct>% | reset [--save] [--gpu <index>]
          umq-status [--json]
          export-pcibarcompat [--payload <dir>] --out <dest-dir> [--json]
          export-recovery-tool [--payload <dir>] --out <dest-dir> [--json]
          export-anchor-injector [--payload <dir>] --out <dest-dir> [--json]
          export-diag [--out <archive.tar.gz>] [--payload <dir>] [--json]
        """)
    }
}
