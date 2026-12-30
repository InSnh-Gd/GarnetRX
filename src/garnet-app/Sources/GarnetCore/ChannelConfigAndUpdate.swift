import Foundation
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif

public enum ChannelConfigError: Error, CustomStringConvertible, Equatable, Sendable {
    case invalidConfig(String)
    case symlinkRefused(String)
    case invalidURL(String)
    case networkFailed(String)
    case noReleaseAvailable(String)
    case invalidCLIArgs(String)

    public var description: String {
        switch self {
        case .invalidConfig(let msg): return "Channel config error: \(msg)"
        case .symlinkRefused(let path): return "Refusing symbolic-link path: \(path)"
        case .invalidURL(let msg): return "Invalid release feed URL: \(msg)"
        case .networkFailed(let msg): return "Update check failed: \(msg)"
        case .noReleaseAvailable(let msg): return "No matching release found: \(msg)"
        case .invalidCLIArgs(let msg): return msg
        }
    }
}

public struct GarnetChannelConfig: Codable, Equatable, Sendable {
    public static let currentSchemaVersion = 1

    public let schemaVersion: Int
    public let channel: ReleaseChannel
    public let lastCheckedISO8601: String?
    public let lastKnownLatestVersion: String?
    public let lastKnownLatestChannel: ReleaseChannel?
    public let lastKnownReleaseURL: String?

    public init(
        schemaVersion: Int = GarnetChannelConfig.currentSchemaVersion,
        channel: ReleaseChannel = .stable,
        lastCheckedISO8601: String? = nil,
        lastKnownLatestVersion: String? = nil,
        lastKnownLatestChannel: ReleaseChannel? = nil,
        lastKnownReleaseURL: String? = nil
    ) {
        self.schemaVersion = schemaVersion
        self.channel = channel
        self.lastCheckedISO8601 = lastCheckedISO8601
        self.lastKnownLatestVersion = lastKnownLatestVersion
        self.lastKnownLatestChannel = lastKnownLatestChannel
        self.lastKnownReleaseURL = lastKnownReleaseURL
    }
}

public struct GitHubReleaseEntry: Codable, Equatable, Sendable {
    public let tagName: String
    public let name: String?
    public let prerelease: Bool
    public let draft: Bool
    public let htmlURL: String?
    public let publishedAt: String?

    public init(
        tagName: String,
        name: String? = nil,
        prerelease: Bool = false,
        draft: Bool = false,
        htmlURL: String? = nil,
        publishedAt: String? = nil
    ) {
        self.tagName = tagName
        self.name = name
        self.prerelease = prerelease
        self.draft = draft
        self.htmlURL = htmlURL
        self.publishedAt = publishedAt
    }

    enum CodingKeys: String, CodingKey {
        case tagName = "tag_name"
        case name
        case prerelease
        case draft
        case htmlURL = "html_url"
        case publishedAt = "published_at"
    }
}

public struct SelectedReleaseCandidate: Codable, Equatable, Sendable {
    public let descriptor: ChannelReleaseDescriptor
    public let tagName: String
    public let releaseName: String?
    public let releaseURL: String?
    public let publishedAt: String?

    public init(
        descriptor: ChannelReleaseDescriptor,
        tagName: String,
        releaseName: String? = nil,
        releaseURL: String? = nil,
        publishedAt: String? = nil
    ) {
        self.descriptor = descriptor
        self.tagName = tagName
        self.releaseName = releaseName
        self.releaseURL = releaseURL
        self.publishedAt = publishedAt
    }
}

public struct ChannelStatusReport: Codable, Equatable, Sendable {
    public let selectedChannel: ReleaseChannel
    public let configPath: String
    public let configExists: Bool
    public let installed: ChannelReleaseDescriptor?
    public let bundled: ChannelReleaseDescriptor?
    public let bundledTransition: ChannelTransitionDecision?
    public let lastCheckedISO8601: String?
    public let lastKnownLatestVersion: String?
    public let lastKnownReleaseURL: String?
    public let configLoadError: String?

    public init(
        selectedChannel: ReleaseChannel,
        configPath: String,
        configExists: Bool,
        installed: ChannelReleaseDescriptor?,
        bundled: ChannelReleaseDescriptor?,
        bundledTransition: ChannelTransitionDecision?,
        lastCheckedISO8601: String?,
        lastKnownLatestVersion: String?,
        lastKnownReleaseURL: String?,
        configLoadError: String? = nil
    ) {
        self.selectedChannel = selectedChannel
        self.configPath = configPath
        self.configExists = configExists
        self.installed = installed
        self.bundled = bundled
        self.bundledTransition = bundledTransition
        self.lastCheckedISO8601 = lastCheckedISO8601
        self.lastKnownLatestVersion = lastKnownLatestVersion
        self.lastKnownReleaseURL = lastKnownReleaseURL
        self.configLoadError = configLoadError
    }
}

public struct ChannelUpdateCheckResult: Codable, Equatable, Sendable {
    public let selectedChannel: ReleaseChannel
    public let installed: ChannelReleaseDescriptor?
    public let candidate: ChannelReleaseDescriptor
    public let decision: ChannelTransitionDecision?
    public let releaseURL: String?
    public let releaseName: String?
    public let publishedAt: String?
    public let updateAvailable: Bool
    public let sourceDescription: String
    public let summary: String

    public init(
        selectedChannel: ReleaseChannel,
        installed: ChannelReleaseDescriptor?,
        candidate: ChannelReleaseDescriptor,
        decision: ChannelTransitionDecision?,
        releaseURL: String?,
        releaseName: String?,
        publishedAt: String?,
        updateAvailable: Bool,
        sourceDescription: String,
        summary: String
    ) {
        self.selectedChannel = selectedChannel
        self.installed = installed
        self.candidate = candidate
        self.decision = decision
        self.releaseURL = releaseURL
        self.releaseName = releaseName
        self.publishedAt = publishedAt
        self.updateAvailable = updateAvailable
        self.sourceDescription = sourceDescription
        self.summary = summary
    }
}

public enum ChannelCLIAction: Equatable, Sendable {
    case help
    case status(configPath: String?, sysRoot: String?, payloadPath: String?, json: Bool)
    case set(channel: ReleaseChannel, configPath: String?, sysRoot: String?, json: Bool)
    case check(
        channelOverride: ReleaseChannel?,
        candidatePath: String?,
        releasesJSONPath: String?,
        releasesURL: String?,
        forceChannel: Bool,
        configPath: String?,
        sysRoot: String?,
        json: Bool
    )
}

public enum ChannelCLIArgs {
    public static func parse(_ args: [String]) throws -> ChannelCLIAction {
        guard let sub = args.first else {
            throw ChannelConfigError.invalidCLIArgs("channel requires a subcommand: status, set, or check")
        }
        if sub == "-h" || sub == "--help" || sub == "help" {
            return .help
        }
        let rest = Array(args.dropFirst())
        switch sub {
        case "status":
            var configPath: String?
            var sysRoot: String?
            var payloadPath: String?
            var json = false
            var i = 0
            while i < rest.count {
                let a = rest[i]
                if a == "-h" || a == "--help" { return .help }
                else if a == "--json" { json = true; i += 1 }
                else if a == "--config" {
                    guard i + 1 < rest.count else { throw ChannelConfigError.invalidCLIArgs("Missing value for --config") }
                    configPath = rest[i + 1]; i += 2
                } else if a == "--sysroot" {
                    guard i + 1 < rest.count else { throw ChannelConfigError.invalidCLIArgs("Missing value for --sysroot") }
                    sysRoot = rest[i + 1]; i += 2
                } else if a == "--payload" {
                    guard i + 1 < rest.count else { throw ChannelConfigError.invalidCLIArgs("Missing value for --payload") }
                    payloadPath = rest[i + 1]; i += 2
                } else {
                    throw ChannelConfigError.invalidCLIArgs("channel status: unexpected argument '\(a)'")
                }
            }
            return .status(configPath: configPath, sysRoot: sysRoot, payloadPath: payloadPath, json: json)

        case "set":
            var rawChannel: String?
            var configPath: String?
            var sysRoot: String?
            var json = false
            var i = 0
            while i < rest.count {
                let a = rest[i]
                if a == "-h" || a == "--help" { return .help }
                else if a == "--json" { json = true; i += 1 }
                else if a == "--config" {
                    guard i + 1 < rest.count else { throw ChannelConfigError.invalidCLIArgs("Missing value for --config") }
                    configPath = rest[i + 1]; i += 2
                } else if a == "--sysroot" {
                    guard i + 1 < rest.count else { throw ChannelConfigError.invalidCLIArgs("Missing value for --sysroot") }
                    sysRoot = rest[i + 1]; i += 2
                } else if a.hasPrefix("--") {
                    throw ChannelConfigError.invalidCLIArgs("channel set: unknown flag '\(a)'")
                } else if rawChannel == nil {
                    rawChannel = a; i += 1
                } else {
                    throw ChannelConfigError.invalidCLIArgs("channel set: unexpected argument '\(a)'")
                }
            }
            guard let raw = rawChannel else {
                throw ChannelConfigError.invalidCLIArgs("channel set requires stable, beta, or cutting-edge")
            }
            guard let parsed = ReleaseChannel(rawValue: raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()) else {
                throw ChannelConfigError.invalidCLIArgs("Invalid release channel '\(raw)' (expected stable, beta, or cutting-edge)")
            }
            return .set(channel: parsed, configPath: configPath, sysRoot: sysRoot, json: json)

        case "check":
            var channelOverride: ReleaseChannel?
            var candidatePath: String?
            var releasesJSONPath: String?
            var releasesURL: String?
            var forceChannel = false
            var configPath: String?
            var sysRoot: String?
            var json = false
            var i = 0
            while i < rest.count {
                let a = rest[i]
                if a == "-h" || a == "--help" { return .help }
                else if a == "--json" { json = true; i += 1 }
                else if a == "--force-channel" { forceChannel = true; i += 1 }
                else if a == "--channel" {
                    guard i + 1 < rest.count else { throw ChannelConfigError.invalidCLIArgs("Missing value for --channel") }
                    let raw = rest[i + 1].trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
                    guard let ch = ReleaseChannel(rawValue: raw) else {
                        throw ChannelConfigError.invalidCLIArgs("Invalid --channel '\(rest[i + 1])' (expected stable, beta, or cutting-edge)")
                    }
                    channelOverride = ch; i += 2
                } else if a == "--candidate" {
                    guard i + 1 < rest.count else { throw ChannelConfigError.invalidCLIArgs("Missing value for --candidate") }
                    candidatePath = rest[i + 1]; i += 2
                } else if a == "--releases-json" {
                    guard i + 1 < rest.count else { throw ChannelConfigError.invalidCLIArgs("Missing value for --releases-json") }
                    releasesJSONPath = rest[i + 1]; i += 2
                } else if a == "--releases-url" {
                    guard i + 1 < rest.count else { throw ChannelConfigError.invalidCLIArgs("Missing value for --releases-url") }
                    releasesURL = rest[i + 1]; i += 2
                } else if a == "--config" {
                    guard i + 1 < rest.count else { throw ChannelConfigError.invalidCLIArgs("Missing value for --config") }
                    configPath = rest[i + 1]; i += 2
                } else if a == "--sysroot" {
                    guard i + 1 < rest.count else { throw ChannelConfigError.invalidCLIArgs("Missing value for --sysroot") }
                    sysRoot = rest[i + 1]; i += 2
                } else {
                    throw ChannelConfigError.invalidCLIArgs("channel check: unexpected argument '\(a)'")
                }
            }
            if candidatePath != nil && (releasesJSONPath != nil || releasesURL != nil) {
                throw ChannelConfigError.invalidCLIArgs("channel check: --candidate cannot be combined with --releases-json or --releases-url")
            }
            if releasesJSONPath != nil && releasesURL != nil {
                throw ChannelConfigError.invalidCLIArgs("channel check: --releases-json cannot be combined with --releases-url")
            }
            return .check(
                channelOverride: channelOverride,
                candidatePath: candidatePath,
                releasesJSONPath: releasesJSONPath,
                releasesURL: releasesURL,
                forceChannel: forceChannel,
                configPath: configPath,
                sysRoot: sysRoot,
                json: json
            )

        default:
            throw ChannelConfigError.invalidCLIArgs("Unknown channel subcommand '\(sub)' (expected status, set, or check)")
        }
    }
}

public extension ChannelReleaseManager {
    static let defaultGitHubReleasesAPIURL = "https://api.github.com/repos/InSnh-Gd/GarnetRX/releases"
    static let maxChannelConfigBytes = 32768

    static func resolveChannelConfigURL(
        explicitPath: String? = nil,
        env: HostEnvironment = HostEnvironment(),
        homeDirectory: String? = nil
    ) -> URL {
        if let explicitPath, !explicitPath.isEmpty {
            return URL(fileURLWithPath: explicitPath).standardizedFileURL
        }
        if env.sysRoot.path != "/" {
            return env.url(forSystemPath: GarnetPaths.channelConfigPath)
        }
        if let homeDirectory, !homeDirectory.isEmpty {
            return URL(fileURLWithPath: homeDirectory)
                .appendingPathComponent(GarnetPaths.userChannelConfigRelPath)
                .standardizedFileURL
        }
        if env.effectiveUID == 0 {
            return env.url(forSystemPath: GarnetPaths.channelConfigPath)
        }
        return FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent(GarnetPaths.userChannelConfigRelPath)
            .standardizedFileURL
    }

    static func loadChannelConfig(
        explicitPath: String? = nil,
        env: HostEnvironment = HostEnvironment(),
        homeDirectory: String? = nil
    ) throws -> (config: GarnetChannelConfig, path: String, exists: Bool) {
        let primaryURL = resolveChannelConfigURL(explicitPath: explicitPath, env: env, homeDirectory: homeDirectory)
        if let cfg = try readChannelConfigIfExists(at: primaryURL) {
            return (cfg, primaryURL.path, true)
        }
        // When running unprivileged with no user override yet, honor system-wide channel config if present.
        if explicitPath == nil && env.sysRoot.path == "/" && env.effectiveUID != 0 {
            let sysURL = env.url(forSystemPath: GarnetPaths.channelConfigPath)
            if sysURL.path != primaryURL.path,
               let sysCfg = try readChannelConfigIfExists(at: sysURL) {
                return (sysCfg, sysURL.path, true)
            }
        }
        return (GarnetChannelConfig(channel: .stable), primaryURL.path, false)
    }

    @discardableResult
    static func saveChannelConfig(
        _ config: GarnetChannelConfig,
        explicitPath: String? = nil,
        env: HostEnvironment = HostEnvironment(),
        homeDirectory: String? = nil
    ) throws -> String {
        guard config.schemaVersion == GarnetChannelConfig.currentSchemaVersion else {
            throw ChannelConfigError.invalidConfig("Unsupported channel config schemaVersion \(config.schemaVersion)")
        }
        let targetURL = resolveChannelConfigURL(explicitPath: explicitPath, env: env, homeDirectory: homeDirectory)
        let parentURL = targetURL.deletingLastPathComponent()

        var parentSt = stat()
        if lstat(parentURL.path, &parentSt) == 0 {
            if (parentSt.st_mode & S_IFMT) == S_IFLNK {
                throw ChannelConfigError.symlinkRefused(parentURL.path)
            }
            guard (parentSt.st_mode & S_IFMT) == S_IFDIR else {
                throw ChannelConfigError.invalidConfig("Parent path is not a directory: \(parentURL.path)")
            }
        } else {
            do {
                try FileManager.default.createDirectory(at: parentURL, withIntermediateDirectories: true)
            } catch {
                throw ChannelConfigError.invalidConfig("Cannot create channel config directory \(parentURL.path): \(error)")
            }
        }

        var existingSt = stat()
        if lstat(targetURL.path, &existingSt) == 0 {
            if (existingSt.st_mode & S_IFMT) == S_IFLNK {
                throw ChannelConfigError.symlinkRefused(targetURL.path)
            }
            guard (existingSt.st_mode & S_IFMT) == S_IFREG else {
                throw ChannelConfigError.invalidConfig("Refusing to overwrite non-regular file: \(targetURL.path)")
            }
        }

        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        let data: Data
        do {
            data = try encoder.encode(config)
        } catch {
            throw ChannelConfigError.invalidConfig("Failed encoding channel config: \(error)")
        }

        let tmpPath = targetURL.path + ".tmp.\(UUID().uuidString)"
        let fd = open(tmpPath, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode_t(0o644))
        guard fd >= 0 else {
            throw ChannelConfigError.invalidConfig("Cannot create temp channel config \(tmpPath): errno \(errno)")
        }
        var committed = false
        defer {
            _ = close(fd)
            if !committed {
                _ = unlink(tmpPath)
            }
        }

        try data.withUnsafeBytes { rawBuf in
            guard let base = rawBuf.baseAddress else { return }
            var written = 0
            while written < rawBuf.count {
                let n = write(fd, base.advanced(by: written), rawBuf.count - written)
                if n < 0 {
                    if errno == EINTR { continue }
                    throw ChannelConfigError.invalidConfig("Write failed on \(tmpPath): errno \(errno)")
                }
                written += n
            }
        }
        _ = fsync(fd)
        guard rename(tmpPath, targetURL.path) == 0 else {
            throw ChannelConfigError.invalidConfig("Atomic rename to \(targetURL.path) failed: errno \(errno)")
        }
        committed = true
        return targetURL.path
    }

    static func defaultReleasesAPIURL(
        env: HostEnvironment = HostEnvironment(),
        environment: [String: String] = ProcessInfo.processInfo.environment
    ) -> String {
        if let override = environment["GARNET_RELEASES_URL"]?.trimmingCharacters(in: .whitespacesAndNewlines),
           !override.isEmpty,
           (try? validateHTTPSURL(override)) != nil {
            return override
        }
        let manifestURL = env.url(forSystemPath: GarnetPaths.manifestPath)
        if let text = try? String(contentsOf: manifestURL, encoding: .utf8),
           let info = try? parseManifest(text),
           let repo = info.fields["REPOSITORY"]?.trimmingCharacters(in: .whitespacesAndNewlines),
           let derived = githubReleasesAPIURL(fromRepositoryURL: repo) {
            return derived
        }
        return defaultGitHubReleasesAPIURL
    }

    /// GitHub returns 30 releases a page, which enough previews can fill and hide the last stable one.
    static func releaseFeedPageURL(_ url: URL) -> URL {
        guard url.host?.lowercased() == "api.github.com",
              var parts = URLComponents(url: url, resolvingAgainstBaseURL: false),
              parts.query == nil else {
            return url
        }
        parts.query = "per_page=100"
        return parts.url ?? url
    }

    /// A warning when `payloadURL` is older than the installed release, or nil.
    static func downgradeWarning(payloadURL: URL, env: HostEnvironment = HostEnvironment()) -> String? {
        guard let installed = readInstalledDescriptor(env: env),
              let candidate = try? readCandidateDescriptor(at: payloadURL, verifySHA256: false).descriptor,
              candidate.version < installed.version else {
            return nil
        }
        return "Garnet \(candidate.version.canonicalString) is older than the installed \(installed.version.canonicalString); this install is a downgrade."
    }

    static func githubReleasesAPIURL(fromRepositoryURL raw: String) -> String? {
        guard let url = URL(string: raw),
              url.scheme?.lowercased() == "https",
              url.host?.lowercased() == "github.com" else {
            return nil
        }
        var parts = url.path.split(separator: "/").map(String.init)
        guard parts.count >= 2 else { return nil }
        if parts[1].hasSuffix(".git") {
            parts[1] = String(parts[1].dropLast(4))
        }
        guard !parts[0].isEmpty, !parts[1].isEmpty else { return nil }
        return "https://api.github.com/repos/\(parts[0])/\(parts[1])/releases"
    }

    static func readInstalledDescriptor(env: HostEnvironment = HostEnvironment()) -> ChannelReleaseDescriptor? {
        let primaryURL = env.url(forSystemPath: GarnetPaths.manifestPath)
        let legacyURL = env.url(forSystemPath: GarnetPaths.legacyManifestPath)
        let manifestURL = FileManager.default.fileExists(atPath: primaryURL.path) ? primaryURL : legacyURL
        guard FileManager.default.fileExists(atPath: manifestURL.path),
              let text = try? String(contentsOf: manifestURL, encoding: .utf8),
              let manifest = try? parseManifest(text),
              let rawVer = manifest.displayVersion,
              let ver = try? GarnetReleaseVersion.parse(rawVer) else {
            return nil
        }
        let channel = manifest.channel ?? (ver.prerelease.isEmpty ? .stable : .cuttingEdge)
        return ChannelReleaseDescriptor(version: ver, channel: channel)
    }

    static func readCandidateDescriptor(
        at url: URL,
        verifySHA256: Bool = true
    ) throws -> (descriptor: ChannelReleaseDescriptor, sourceDescription: String) {
        let resolved = url.standardizedFileURL
        var st = stat()
        guard lstat(resolved.path, &st) == 0 else {
            throw ChannelReleaseError.missingFile(resolved.path)
        }
        if (st.st_mode & S_IFMT) == S_IFLNK {
            throw ChannelReleaseError.symlinkRefused(resolved.path)
        }

        if (st.st_mode & S_IFMT) == S_IFDIR {
            let sumsURL = resolved.appendingPathComponent("SHA256SUMS")
            if verifySHA256 && FileManager.default.fileExists(atPath: sumsURL.path) {
                _ = try verifySHA256Sums(in: resolved, requireCompleteCoverage: false)
            }
            let versionJSON = resolved.appendingPathComponent("VERSION.json")
            if FileManager.default.fileExists(atPath: versionJSON.path) {
                let data = try Data(contentsOf: versionJSON)
                let manifest = try parseVersionJSON(data)
                let ver = try manifest.releaseVersion()
                return (ChannelReleaseDescriptor(version: ver, channel: manifest.channel), versionJSON.path)
            }
            let manifestTxt = resolved.appendingPathComponent("MANIFEST.txt")
            guard FileManager.default.fileExists(atPath: manifestTxt.path) else {
                throw ChannelReleaseError.missingFile(manifestTxt.path)
            }
            let text = try String(contentsOf: manifestTxt, encoding: .utf8)
            let manifest = try parseManifest(text)
            guard let rawVer = manifest.displayVersion else {
                throw ChannelReleaseError.invalidManifest("MANIFEST.txt missing GARNET_DISPLAY_VERSION / GARNET_VERSION")
            }
            let ver = try GarnetReleaseVersion.parse(rawVer)
            let channel = manifest.channel ?? (ver.prerelease.isEmpty ? .stable : .cuttingEdge)
            return (ChannelReleaseDescriptor(version: ver, channel: channel), manifestTxt.path)
        }

        if resolved.lastPathComponent.lowercased().hasSuffix(".json") {
            let data = try Data(contentsOf: resolved)
            let manifest = try parseVersionJSON(data)
            let ver = try manifest.releaseVersion()
            return (ChannelReleaseDescriptor(version: ver, channel: manifest.channel), resolved.path)
        }

        let text = try String(contentsOf: resolved, encoding: .utf8)
        let manifest = try parseManifest(text)
        guard let rawVer = manifest.displayVersion else {
            throw ChannelReleaseError.invalidManifest("MANIFEST.txt missing GARNET_DISPLAY_VERSION / GARNET_VERSION")
        }
        let ver = try GarnetReleaseVersion.parse(rawVer)
        let channel = manifest.channel ?? (ver.prerelease.isEmpty ? .stable : .cuttingEdge)
        return (ChannelReleaseDescriptor(version: ver, channel: channel), resolved.path)
    }

    static func parseGitHubReleasesJSON(
        _ data: Data,
        for targetChannel: ReleaseChannel
    ) throws -> SelectedReleaseCandidate {
        let entries: [GitHubReleaseEntry]
        do {
            entries = try JSONDecoder().decode([GitHubReleaseEntry].self, from: data)
        } catch {
            throw ChannelConfigError.networkFailed("Failed to decode release feed JSON: \(error)")
        }

        var best: SelectedReleaseCandidate?
        for entry in entries {
            if entry.draft { continue }
            guard let version = try? GarnetReleaseVersion.parse(entry.tagName) else {
                continue
            }
            let isPrerelease = entry.prerelease || !version.prerelease.isEmpty
            let entryChannel: ReleaseChannel
            if !isPrerelease {
                entryChannel = .stable
            } else {
                let preLower = version.prerelease.lowercased()
                if preLower.hasPrefix("beta") || preLower.hasPrefix("rc") {
                    entryChannel = .beta
                } else {
                    entryChannel = .cuttingEdge
                }
            }

            switch targetChannel {
            case .stable:
                guard entryChannel == .stable else { continue }
            case .beta:
                // Beta tracks beta/rc prereleases and newer GA builds that supersede them.
                guard entryChannel == .beta || entryChannel == .stable else { continue }
            case .cuttingEdge:
                // Cutting-edge tracks all prereleases and newer GA builds that supersede them.
                break
            }

            let safeURL: String? = entry.htmlURL.flatMap { raw in
                (try? validateHTTPSURL(raw)) != nil ? raw : nil
            }
            let candidate = SelectedReleaseCandidate(
                descriptor: ChannelReleaseDescriptor(version: version, channel: entryChannel),
                tagName: entry.tagName,
                releaseName: entry.name,
                releaseURL: safeURL,
                publishedAt: entry.publishedAt
            )
            if let currentBest = best {
                if candidate.descriptor.version > currentBest.descriptor.version {
                    best = candidate
                }
            } else {
                best = candidate
            }
        }

        guard let chosen = best else {
            throw ChannelConfigError.noReleaseAvailable("No published \(targetChannel.displayName) release found in feed")
        }
        return chosen
    }

    static func collectChannelStatus(
        env: HostEnvironment = HostEnvironment(),
        payloadURL: URL? = nil,
        configPath: String? = nil,
        homeDirectory: String? = nil
    ) -> ChannelStatusReport {
        var loadedConfig = GarnetChannelConfig(channel: .stable)
        var resolvedPath = resolveChannelConfigURL(explicitPath: configPath, env: env, homeDirectory: homeDirectory).path
        var exists = false
        var loadErr: String?

        do {
            let loaded = try loadChannelConfig(explicitPath: configPath, env: env, homeDirectory: homeDirectory)
            loadedConfig = loaded.config
            resolvedPath = loaded.path
            exists = loaded.exists
        } catch {
            loadErr = "\(error)"
        }

        let installed = readInstalledDescriptor(env: env)
        let bundled: ChannelReleaseDescriptor? = payloadURL.flatMap {
            try? readCandidateDescriptor(at: $0, verifySHA256: false).descriptor
        }
        let bundledTransition: ChannelTransitionDecision?
        if let installed, let bundled {
            bundledTransition = evaluateTransition(
                installed: installed,
                candidate: bundled,
                targetChannel: loadedConfig.channel,
                forceChannel: false
            )
        } else {
            bundledTransition = nil
        }

        return ChannelStatusReport(
            selectedChannel: loadedConfig.channel,
            configPath: resolvedPath,
            configExists: exists,
            installed: installed,
            bundled: bundled,
            bundledTransition: bundledTransition,
            lastCheckedISO8601: loadedConfig.lastCheckedISO8601,
            lastKnownLatestVersion: loadedConfig.lastKnownLatestVersion,
            lastKnownReleaseURL: loadedConfig.lastKnownReleaseURL,
            configLoadError: loadErr
        )
    }

    static func checkForUpdates(
        channelOverride: ReleaseChannel? = nil,
        candidateURL: URL? = nil,
        releasesJSONFileURL: URL? = nil,
        releasesAPIURL: String? = nil,
        forceChannel: Bool = false,
        persistCheckMetadata: Bool = false,
        env: HostEnvironment = HostEnvironment(),
        configPath: String? = nil,
        homeDirectory: String? = nil
    ) throws -> ChannelUpdateCheckResult {
        let loaded = try loadChannelConfig(explicitPath: configPath, env: env, homeDirectory: homeDirectory)
        let targetChannel = channelOverride ?? loaded.config.channel
        let installed = readInstalledDescriptor(env: env)

        let candidate: ChannelReleaseDescriptor
        let releaseURL: String?
        let releaseName: String?
        let publishedAt: String?
        let sourceDesc: String

        if let candidateURL {
            let parsed = try readCandidateDescriptor(at: candidateURL, verifySHA256: true)
            candidate = parsed.descriptor
            releaseURL = nil
            releaseName = nil
            publishedAt = nil
            sourceDesc = "local candidate (\(parsed.sourceDescription))"
        } else if let releasesJSONFileURL {
            var st = stat()
            guard lstat(releasesJSONFileURL.path, &st) == 0 else {
                throw ChannelReleaseError.missingFile(releasesJSONFileURL.path)
            }
            if (st.st_mode & S_IFMT) == S_IFLNK {
                throw ChannelConfigError.symlinkRefused(releasesJSONFileURL.path)
            }
            let data = try Data(contentsOf: releasesJSONFileURL)
            let chosen = try parseGitHubReleasesJSON(data, for: targetChannel)
            candidate = chosen.descriptor
            releaseURL = chosen.releaseURL
            releaseName = chosen.releaseName
            publishedAt = chosen.publishedAt
            sourceDesc = "release feed file (\(releasesJSONFileURL.path))"
        } else {
            let urlString = releasesAPIURL ?? defaultReleasesAPIURL(env: env)
            let validatedURL = releaseFeedPageURL(try validateHTTPSURL(urlString))
            let res = env.runner.run(
                "/usr/bin/curl",
                arguments: [
                    "-fsSL",
                    "--max-time", "15",
                    "--proto", "=https",
                    "-H", "Accept: application/vnd.github+json",
                    "-H", "User-Agent: Garnet",
                    validatedURL.absoluteString
                ],
                environment: nil,
                timeoutSeconds: 20,
                maxOutputBytes: 8 * 1024 * 1024
            )
            guard res.exitCode == 0 else {
                let errDetail = res.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
                throw ChannelConfigError.networkFailed(
                    errDetail.isEmpty ? "curl exited with code \(res.exitCode)" : errDetail
                )
            }
            let chosen = try parseGitHubReleasesJSON(Data(res.stdout.utf8), for: targetChannel)
            candidate = chosen.descriptor
            releaseURL = chosen.releaseURL
            releaseName = chosen.releaseName
            publishedAt = chosen.publishedAt
            sourceDesc = validatedURL.absoluteString
        }

        let decision: ChannelTransitionDecision?
        let updateAvailable: Bool
        let summary: String
        if let installed {
            // Allow forward graduation across channels (beta -> stable, cutting-edge -> beta/stable).
            let effectiveTargetChannel: ReleaseChannel
            if targetChannel == .cuttingEdge
                && (candidate.channel == .beta || candidate.channel == .stable)
                && candidate.version >= installed.version {
                effectiveTargetChannel = candidate.channel
            } else if targetChannel == .beta
                && candidate.channel == .stable
                && candidate.version >= installed.version {
                effectiveTargetChannel = .stable
            } else {
                effectiveTargetChannel = targetChannel
            }
            let d = evaluateTransition(
                installed: installed,
                candidate: candidate,
                targetChannel: effectiveTargetChannel,
                forceChannel: forceChannel
            )
            decision = d
            updateAvailable = d.allowed && (d.kind == .upgrade || d.kind == .channelSwitch || d.kind == .forcedDowngrade)
            summary = d.reason
        } else {
            decision = nil
            updateAvailable = true
            summary = "Latest \(targetChannel.displayName) release is \(candidate.version.canonicalString) (\(candidate.channel.rawValue)); Garnet is not currently installed on this Mac."
        }

        if persistCheckMetadata {
            let updatedConfig = GarnetChannelConfig(
                schemaVersion: GarnetChannelConfig.currentSchemaVersion,
                channel: targetChannel,
                lastCheckedISO8601: ISO8601DateFormatter().string(from: Date()),
                lastKnownLatestVersion: candidate.version.canonicalString,
                lastKnownLatestChannel: candidate.channel,
                lastKnownReleaseURL: releaseURL
            )
            _ = try? saveChannelConfig(
                updatedConfig,
                explicitPath: configPath,
                env: env,
                homeDirectory: homeDirectory
            )
        }

        return ChannelUpdateCheckResult(
            selectedChannel: targetChannel,
            installed: installed,
            candidate: candidate,
            decision: decision,
            releaseURL: releaseURL,
            releaseName: releaseName,
            publishedAt: publishedAt,
            updateAvailable: updateAvailable,
            sourceDescription: sourceDesc,
            summary: summary
        )
    }

    private static func validateHTTPSURL(_ raw: String) throws -> URL {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard let url = URL(string: trimmed),
              url.scheme?.lowercased() == "https",
              let host = url.host, !host.isEmpty else {
            throw ChannelConfigError.invalidURL("Release feed URL must use https:// with a valid host (got '\(raw)')")
        }
        return url
    }

    private static func readChannelConfigIfExists(at url: URL) throws -> GarnetChannelConfig? {
        let parentPath = url.deletingLastPathComponent().path
        var parentSt = stat()
        if !parentPath.isEmpty, lstat(parentPath, &parentSt) == 0, (parentSt.st_mode & S_IFMT) == S_IFLNK {
            throw ChannelConfigError.symlinkRefused(parentPath)
        }

        let fd = open(url.path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)
        if fd < 0 {
            let err = errno
            if err == ENOENT { return nil }
            if err == ELOOP { throw ChannelConfigError.symlinkRefused(url.path) }
            throw ChannelConfigError.invalidConfig("Cannot open \(url.path): errno \(err)")
        }
        defer { _ = close(fd) }

        var st = stat()
        guard fstat(fd, &st) == 0 else {
            throw ChannelConfigError.invalidConfig("fstat failed on \(url.path): errno \(errno)")
        }
        guard (st.st_mode & S_IFMT) == S_IFREG else {
            throw ChannelConfigError.invalidConfig("Channel config is not a regular file: \(url.path)")
        }
        guard st.st_size >= 0 && st.st_size <= maxChannelConfigBytes else {
            throw ChannelConfigError.invalidConfig("Channel config size out of range: \(st.st_size)")
        }

        var data = Data()
        var buf = [UInt8](repeating: 0, count: 4096)
        while true {
            let n = read(fd, &buf, buf.count)
            if n < 0 {
                if errno == EINTR { continue }
                throw ChannelConfigError.invalidConfig("Read failed on \(url.path): errno \(errno)")
            }
            if n == 0 { break }
            data.append(contentsOf: buf[0..<n])
        }

        let decoded: GarnetChannelConfig
        do {
            decoded = try JSONDecoder().decode(GarnetChannelConfig.self, from: data)
        } catch {
            throw ChannelConfigError.invalidConfig("Malformed channel config JSON at \(url.path): \(error)")
        }
        guard decoded.schemaVersion == GarnetChannelConfig.currentSchemaVersion else {
            throw ChannelConfigError.invalidConfig("Unsupported channel config schemaVersion \(decoded.schemaVersion) at \(url.path)")
        }
        return decoded
    }
}
