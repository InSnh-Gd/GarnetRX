import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

private struct ChannelSetOutputJSON: Encodable {
    let channel: ReleaseChannel
    let configPath: String
    let message: String
}

extension GarnetCLI {
    static func cmdChannel(_ args: [String]) throws -> Int32 {
        let action: ChannelCLIAction
        do {
            action = try ChannelCLIArgs.parse(args)
        } catch {
            fputs("garnetctl channel: \(error)\n", stderr)
            printChannelUsage()
            return 2
        }

        switch action {
        case .help:
            printChannelUsage()
            return 0

        case .status(let configPath, let sysRoot, let payloadPath, let json):
            let env = buildEnv(sysRoot: sysRoot)
            let payloadURL = payloadPath.map { URL(fileURLWithPath: $0).standardizedFileURL }
            let report = ChannelReleaseManager.collectChannelStatus(
                env: env,
                payloadURL: payloadURL,
                configPath: configPath
            )
            if json {
                try emitJSON(report)
            } else {
                print("Release Channel: \(report.selectedChannel.rawValue) (\(report.selectedChannel.displayName))")
                print("  Config File: \(report.configPath) (\(report.configExists ? "saved" : "default"))")
                if let err = report.configLoadError {
                    print("  Config Load Error: \(err)")
                }
                if let inst = report.installed {
                    print("  Installed Release: \(inst.version.canonicalString) (\(inst.channel.rawValue))")
                } else {
                    print("  Installed Release: none")
                }
                if let bundled = report.bundled {
                    print("  Payload Release: \(bundled.version.canonicalString) (\(bundled.channel.rawValue))")
                }
                if let tr = report.bundledTransition {
                    print("  Payload Policy: \(tr.kind.rawValue) (allowed=\(tr.allowed)) — \(tr.reason)")
                }
                if let lastVer = report.lastKnownLatestVersion {
                    let when = report.lastCheckedISO8601 ?? "unknown"
                    print("  Last Update Check: \(lastVer) (checked \(when))")
                }
            }
            return report.configLoadError == nil ? 0 : 1

        case .set(let channel, let configPath, let sysRoot, let json):
            let env = buildEnv(sysRoot: sysRoot)
            let existing = (try? ChannelReleaseManager.loadChannelConfig(explicitPath: configPath, env: env).config)
                ?? GarnetChannelConfig(channel: channel)
            let updated = GarnetChannelConfig(
                schemaVersion: GarnetChannelConfig.currentSchemaVersion,
                channel: channel,
                lastCheckedISO8601: existing.lastCheckedISO8601,
                lastKnownLatestVersion: existing.lastKnownLatestVersion,
                lastKnownLatestChannel: existing.lastKnownLatestChannel,
                lastKnownReleaseURL: existing.lastKnownReleaseURL
            )
            let savedPath = try ChannelReleaseManager.saveChannelConfig(
                updated,
                explicitPath: configPath,
                env: env
            )
            let msg = "Set Garnet release channel to \(channel.rawValue) (\(channel.displayName))."
            if json {
                try emitJSON(ChannelSetOutputJSON(channel: channel, configPath: savedPath, message: msg))
            } else {
                print(msg)
                print("  Config File: \(savedPath)")
            }
            return 0

        case .check(let channelOverride, let candidatePath, let releasesJSONPath, let releasesURL, let forceChannel, let configPath, let sysRoot, let json):
            let env = buildEnv(sysRoot: sysRoot)
            let result = try ChannelReleaseManager.checkForUpdates(
                channelOverride: channelOverride,
                candidateURL: candidatePath.map { URL(fileURLWithPath: $0) },
                releasesJSONFileURL: releasesJSONPath.map { URL(fileURLWithPath: $0) },
                releasesAPIURL: releasesURL,
                forceChannel: forceChannel,
                persistCheckMetadata: (candidatePath == nil && releasesJSONPath == nil),
                env: env,
                configPath: configPath
            )
            if json {
                try emitJSON(result)
            } else {
                print("Release Channel: \(result.selectedChannel.rawValue) (\(result.selectedChannel.displayName))")
                if let inst = result.installed {
                    print("  Installed: \(inst.version.canonicalString) (\(inst.channel.rawValue))")
                } else {
                    print("  Installed: none")
                }
                print("  Candidate: \(result.candidate.version.canonicalString) (\(result.candidate.channel.rawValue))")
                print("  Source: \(result.sourceDescription)")
                if let d = result.decision {
                    print("  Verdict: \(d.kind.rawValue) (allowed=\(d.allowed))")
                }
                print("  Summary: \(result.summary)")
                if let url = result.releaseURL {
                    print("  Release URL: \(url)")
                }
            }
            if let d = result.decision, !d.allowed {
                return 3
            }
            return 0
        }
    }

    private static func printChannelUsage() {
        print("Usage: garnetctl channel <subcommand> [options]")
        print("  status [--config <path>] [--payload <dir>] [--sysroot <dir>] [--json]")
        print("  set <stable|beta|cutting-edge> [--config <path>] [--sysroot <dir>] [--json]")
        print("  check [--channel <stable|beta|cutting-edge>] [--candidate <dir-or-file>] [--releases-json <file>] [--releases-url <https-url>] [--force-channel] [--config <path>] [--sysroot <dir>] [--json]")
    }
}
