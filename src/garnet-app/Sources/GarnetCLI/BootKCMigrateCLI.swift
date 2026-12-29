import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

private struct BootKCResetStateJSON: Encodable {
    let removed: Bool
    let stateFilePath: String
}

extension GarnetCLI {
    static func cmdMigrateBootKC(_ args: [String]) throws -> Int32 {
        let action: BootKCMigrateCLIAction
        do {
            action = try BootKCMigrateCLIArgs.parse(args)
        } catch {
            fputs("garnetctl migrate-bootkc: \(error)\n", stderr)
            printMigrateBootKCUsage()
            return 2
        }

        switch action {
        case .help:
            printMigrateBootKCUsage()
            return 0

        case .status(let configPath, let sysRoot, let json):
            let env = buildEnv(sysRoot: sysRoot)
            let cfgURL = configPath.map { URL(fileURLWithPath: $0) }
            let report = BootKCMigrationRunner.collectHostStatus(env: env, configURL: cfgURL)
            if json {
                try emitJSON(report)
            } else {
                print("BootKC Migration State: \(report.state.rawValue)")
                print("  State File: \(report.stateFilePath)")
                if let err = report.stateLoadError {
                    print("  State Load Error: \(err)")
                }
                print("  Host Darwin: \(report.darwinRelease) (\(report.macOSLabel ?? "unsupported"))")
                if let warn = report.darwin24Warning {
                    print("  WARNING: \(warn)")
                }
                print("  Live SIP: \(report.currentCSRHex ?? "unknown") (fsProtectionsDisabled=\(report.fsProtectionsDisabled))")
                print("  Live BootKC: Garnet,BootKCLateBind=\(report.liveVerification.bootKCLateBindStatus) | GarnetAccel=\(report.liveVerification.accelVerdict) | Garnet,Tier=\(report.liveVerification.garnetTier)")
                print("  Legacy AuxKC Present: \(report.liveVerification.legacyAuxKCPresent) (extensions=\(report.legacyAuxKCPathsPresent.count), auxKC=\(report.staleAuxKCPresent))")
                if let esp = report.espRecovery {
                    print("  ESP Recovery (\(report.configPath ?? "")): GarnetRecover.efi=\(esp.recoverEFIPresent), rollbackBackup=\(esp.dualSlotRollbackBackupPresent) (\(esp.rollbackSlotPath))")
                }
                print("  Next Action (\(report.nextAction.rawValue)): \(report.nextActionSummary)")
            }
            return report.stateLoadError == nil ? 0 : 1

        case .stage(let configPath, let payloadPath, let useAMFIAnchor, let includeHDAU, let dryRun, let sysRoot, let noCodesignVerify, let allowUntrustedPayload, let allowSandboxFlag, let json):
            let env = buildEnv(sysRoot: sysRoot)
            let allowSandbox = try resolveMigrateAllowNonRootSandbox(allowSandboxFlag, env: env)
            let verifySig: Bool
            if noCodesignVerify {
                guard env.sysRoot.path != "/" else {
                    throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "--no-codesign-verify is forbidden against real / sysroot"])
                }
                verifySig = false
            } else {
                verifySig = true
            }
            if allowUntrustedPayload {
                fputs("WARNING: --allow-untrusted-payload disables pinned Root CA payload trust verification\n", stderr)
            }
            let payloadURL = try resolveMigratePayloadURL(explicit: payloadPath)
            let res = try BootKCMigrationRunner.stageBootKC(
                configURL: URL(fileURLWithPath: configPath),
                payloadURL: payloadURL,
                useAMFIAnchor: useAMFIAnchor,
                includeOptionalHDAUKext: includeHDAU,
                dryRun: dryRun,
                verifyCodeSignatures: verifySig,
                allowNonRootSandbox: allowSandbox,
                allowUntrustedPayload: allowUntrustedPayload,
                env: env
            )
            try emitMigrateResult(res, json: json)
            return 0

        case .purgeLegacy(let payloadPath, let dryRun, let sysRoot, let noCodesignVerify, let allowUntrustedPayload, let allowSandboxFlag, let json):
            let env = buildEnv(sysRoot: sysRoot)
            let allowSandbox = try resolveMigrateAllowNonRootSandbox(allowSandboxFlag, env: env)
            let verifySig: Bool
            if noCodesignVerify {
                guard env.sysRoot.path != "/" else {
                    throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "--no-codesign-verify is forbidden against real / sysroot"])
                }
                verifySig = false
            } else {
                verifySig = true
            }
            if allowUntrustedPayload {
                fputs("WARNING: --allow-untrusted-payload disables pinned Root CA payload trust verification\n", stderr)
            }
            let payloadURL = payloadPath.map { URL(fileURLWithPath: $0).standardizedFileURL }
            let res = try BootKCMigrationRunner.verifyAndPurgeLegacy(
                payloadURL: payloadURL,
                dryRun: dryRun,
                verifyCodeSignatures: verifySig,
                allowNonRootSandbox: allowSandbox,
                allowUntrustedPayload: allowUntrustedPayload,
                env: env
            )
            try emitMigrateResult(res, json: json)
            return 0

        case .tightenSip(let configPath, let dryRun, let sysRoot, let allowSandboxFlag, let json):
            let env = buildEnv(sysRoot: sysRoot)
            let allowSandbox = try resolveMigrateAllowNonRootSandbox(allowSandboxFlag, env: env)
            let res = try BootKCMigrationRunner.tightenFullSIP(
                configURL: URL(fileURLWithPath: configPath),
                dryRun: dryRun,
                allowNonRootSandbox: allowSandbox,
                env: env
            )
            try emitMigrateResult(res, json: json)
            return 0

        case .resetState(let sysRoot, let allowSandboxFlag, let json):
            let env = buildEnv(sysRoot: sysRoot)
            let allowSandbox = try resolveMigrateAllowNonRootSandbox(allowSandboxFlag, env: env)
            let removed = try BootKCMigrationRunner.resetPersistedState(
                allowNonRootSandbox: allowSandbox,
                env: env
            )
            let path = BootKCMigrationRunner.resolvedStatePath(env: env)
            if json {
                try emitJSON(BootKCResetStateJSON(removed: removed, stateFilePath: path))
            } else {
                print(removed
                    ? "Cleared BootKC migration state at \(path). Migration is reset to not-started."
                    : "No BootKC migration state file found at \(path).")
            }
            return 0
        }
    }

    private static func resolveMigrateAllowNonRootSandbox(_ flag: Bool, env: HostEnvironment) throws -> Bool {
        if flag {
            guard env.sysRoot.path != "/" else {
                throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "--allow-nonroot-sandbox is forbidden against real / sysroot"])
            }
            return true
        }
        return false
    }

    private static func resolveMigratePayloadURL(explicit: String?) throws -> URL {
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
            if FileManager.default.fileExists(atPath: c.appendingPathComponent("SHA256SUMS").path) {
                return c
            }
        }
        if let resURL = Bundle.main.resourceURL?.appendingPathComponent("Payload"),
           FileManager.default.fileExists(atPath: resURL.appendingPathComponent("SHA256SUMS").path) {
            return resURL
        }
        throw NSError(domain: "garnetctl", code: 2, userInfo: [NSLocalizedDescriptionKey: "Cannot locate embedded Payload; pass --payload <dir>"])
    }

    private static func emitMigrateResult(_ res: BootKCMigrationExecutionResult, json: Bool) throws {
        if json {
            try emitJSON(res)
            return
        }
        print(res.message)
        print("  Transition: \(res.fromState.rawValue) -> \(res.nextState.state.rawValue) (Darwin \(res.darwinMajor), \(res.macOSLabel))")
        if let warn = res.darwin24Warning {
            print("  WARNING: \(warn)")
        }
        if let cfg = res.configPath {
            print("  OpenCore Config: \(cfg)")
        }
        if let bak = res.backupPath {
            print("  Backup: \(bak)")
        }
        for step in res.steps {
            print("  [\(step.kind.rawValue)] \(step.summary)")
        }
        for diff in res.diffSummary {
            print("  Diff: \(diff)")
        }
        if res.requiresReboot {
            print("  Reboot required before proceeding to the next step.")
        }
    }

    private static func printMigrateBootKCUsage() {
        print("Usage: garnetctl migrate-bootkc <subcommand> [options]")
        print("  status [--config <EFI-or-config.plist>] [--sysroot <dir>] [--json]")
        print("  stage --config <EFI-or-config.plist> [--payload <dir>] [--no-amfi-anchor] [--with-hdau|--without-hdau] [--allow-untrusted-payload] [--dry-run] [--sysroot <dir>] [--json]")
        print("  purge-legacy [--payload <dir>] [--allow-untrusted-payload] [--dry-run] [--sysroot <dir>] [--json]")
        print("  tighten-sip --config <EFI-or-config.plist> [--dry-run] [--sysroot <dir>] [--json]")
        print("  reset-state [--sysroot <dir>] [--json]")
    }
}
