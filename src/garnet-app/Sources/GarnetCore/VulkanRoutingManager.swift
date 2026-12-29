import Foundation
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif

public enum VulkanWSIPresentMode: String, Codable, CaseIterable, Equatable, Sendable {
    case auto = "auto"
    case metal = "metal"
    case iosurface = "iosurface"
    case vramShadow = "vram-shadow"

    public var isExperimental: Bool {
        false
    }

    public var displayName: String {
        switch self {
        case .auto: return "Auto (Recommended)"
        case .iosurface: return "Direct IOSurface (Zero-Copy Fallback)"
        case .metal: return "Metal Blit (Safe Fallback)"
        case .vramShadow: return "VRAM Shadow (Retired Alias)"
        }
    }

    public var shortDescription: String {
        switch self {
        case .auto:
            return "Uses Direct IOSurface zero-copy presentation on Full-BAR with automatic fallback to Metal blit."
        case .iosurface:
            return "Direct GPU DMA into CAMetalDrawable IOSurface with async present thread (default on Full-BAR)."
        case .metal:
            return "Legacy Metal blit baseline fallback (also forced by GARNET_WSI_ZERO_COPY=0)."
        case .vramShadow:
            return "Retired alias for Direct IOSurface zero-copy presentation on Full-BAR (keeps iosurface and metal fallbacks)."
        }
    }
}

public enum VulkanDenylistScope: String, Codable, Equatable, Sendable {
    case system
    case user
    case merged
}

/// Exact JSON schema consumed by libvulkan_radeon.dylib's in-driver self-delegating denylist.
public struct VulkanDenylistEntry: Codable, Equatable, Identifiable, Sendable {
    public let bundleId: String
    public let executablePath: String
    public let basename: String
    public let addedAt: String

    public var id: String {
        "\(bundleId)|\(executablePath)|\(basename)"
    }

    public var displayLabel: String {
        if !bundleId.isEmpty { return bundleId }
        if !basename.isEmpty { return basename }
        return executablePath
    }

    public init(bundleId: String, executablePath: String, basename: String, addedAt: String) {
        self.bundleId = bundleId
        self.executablePath = executablePath
        self.basename = basename
        self.addedAt = addedAt
    }
}

public struct VulkanDenylistDocument: Codable, Equatable, Sendable {
    public let version: Int
    public let denied: [VulkanDenylistEntry]

    public init(version: Int = 1, denied: [VulkanDenylistEntry]) {
        self.version = version
        self.denied = denied
    }
}

public struct VulkanRoutingConfig: Codable, Equatable, Sendable {
    public var version: Int
    public var globalRoutingEnabled: Bool
    public var wsiPresentMode: VulkanWSIPresentMode

    public init(
        version: Int = 1,
        globalRoutingEnabled: Bool = false,
        wsiPresentMode: VulkanWSIPresentMode = .auto
    ) {
        self.version = version
        self.globalRoutingEnabled = globalRoutingEnabled
        self.wsiPresentMode = wsiPresentMode
    }
}

public struct VulkanSessionEnvironment: Codable, Equatable, Sendable {
    public let vkDriverFiles: String?
    public let vkIcdFilenames: String?
    public let libVulkanPath: String?
    public let wsiPresentMode: String?
    public let vkAddImplicitLayerPath: String?

    public init(
        vkDriverFiles: String?,
        vkIcdFilenames: String?,
        libVulkanPath: String?,
        wsiPresentMode: String?,
        vkAddImplicitLayerPath: String? = nil
    ) {
        self.vkDriverFiles = vkDriverFiles
        self.vkIcdFilenames = vkIcdFilenames
        self.libVulkanPath = libVulkanPath
        self.wsiPresentMode = wsiPresentMode
        self.vkAddImplicitLayerPath = vkAddImplicitLayerPath
    }

    public var isRoutingActive: Bool {
        vkDriverFiles == GarnetPaths.vulkanICDPath
            && vkIcdFilenames == GarnetPaths.vulkanICDPath
    }
}

public struct VulkanRoutingStatus: Codable, Equatable, Sendable {
    public let globalRoutingEnabled: Bool
    public let launchAgentInstalled: Bool
    public let wsiPresentMode: VulkanWSIPresentMode
    public let icdManifestInstalled: Bool
    public let icdManifestValid: Bool
    public let icdManifestAPIVersion: String?
    public let loaderInstalled: Bool
    public let mvkBridgeInstalled: Bool
    public let usrLocalICDSymlinkOwned: Bool
    public let usrLocalLoaderSymlinkOwned: Bool
    public let sessionEnv: VulkanSessionEnvironment
    public let steamRunning: Bool
    public let steamRestartAdvisory: String?
    public let denylistEntries: [VulkanDenylistEntry]
    public let bottles: [VulkanBottleInfo]

    public init(
        globalRoutingEnabled: Bool,
        launchAgentInstalled: Bool,
        wsiPresentMode: VulkanWSIPresentMode,
        icdManifestInstalled: Bool,
        icdManifestValid: Bool,
        icdManifestAPIVersion: String?,
        loaderInstalled: Bool,
        mvkBridgeInstalled: Bool,
        usrLocalICDSymlinkOwned: Bool,
        usrLocalLoaderSymlinkOwned: Bool,
        sessionEnv: VulkanSessionEnvironment,
        steamRunning: Bool,
        steamRestartAdvisory: String?,
        denylistEntries: [VulkanDenylistEntry],
        bottles: [VulkanBottleInfo]
    ) {
        self.globalRoutingEnabled = globalRoutingEnabled
        self.launchAgentInstalled = launchAgentInstalled
        self.wsiPresentMode = wsiPresentMode
        self.icdManifestInstalled = icdManifestInstalled
        self.icdManifestValid = icdManifestValid
        self.icdManifestAPIVersion = icdManifestAPIVersion
        self.loaderInstalled = loaderInstalled
        self.mvkBridgeInstalled = mvkBridgeInstalled
        self.usrLocalICDSymlinkOwned = usrLocalICDSymlinkOwned
        self.usrLocalLoaderSymlinkOwned = usrLocalLoaderSymlinkOwned
        self.sessionEnv = sessionEnv
        self.steamRunning = steamRunning
        self.steamRestartAdvisory = steamRestartAdvisory
        self.denylistEntries = denylistEntries
        self.bottles = bottles
    }
}

public struct VulkanToggleResult: Codable, Equatable, Sendable {
    public let enabled: Bool
    public let wsiPresentMode: VulkanWSIPresentMode
    public let launchAgentPath: String
    public let steamRunning: Bool
    public let steamRestartAdvisory: String?
    public let message: String
}

public enum ManagedSymlinkOutcome: Equatable, Sendable {
    case created
    case updated
    case preservedForeign(String)
}

public enum VulkanRoutingError: Error, CustomStringConvertible {
    case invalidInput(String)
    case protectedTarget(String)
    case symlinkRefused(String)
    case permissionDenied(String)
    case steamRunning(String)
    case notFound(String)
    case fileError(String)
    case commandFailed(String)

    public var description: String {
        switch self {
        case .invalidInput(let m): return "Invalid Vulkan routing argument: \(m)"
        case .protectedTarget(let m): return "Protected system component cannot be denylisted: \(m)"
        case .symlinkRefused(let m): return "Refusing symbolic-link target path: \(m)"
        case .permissionDenied(let m): return "Administrator privileges required: \(m)"
        case .steamRunning(let m): return "Steam is currently running: \(m)"
        case .notFound(let m): return "Not found: \(m)"
        case .fileError(let m): return "File operation failed: \(m)"
        case .commandFailed(let m): return "Command failed: \(m)"
        }
    }
}

public enum VulkanRoutingManager {
    public static let sessionEnvKeys: [String] = [
        "VK_DRIVER_FILES",
        "VK_ICD_FILENAMES",
        "LIBVULKAN_PATH",
        "VK_ADD_IMPLICIT_LAYER_PATH",
        "GARNET_WSI_PRESENT_MODE"
    ]

    public static let steamRestartAdvisoryText =
        "Steam (steam_osx) is currently running. Restart Steam once so games inherit the updated Vulkan session environment."

    // MARK: - Symlink Safety Helpers (Shared With Installer/Uninstaller)

    public static func assertNotSymlink(url: URL) throws {
        var st = stat()
        if lstat(url.path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFLNK {
            throw VulkanRoutingError.symlinkRefused(url.path)
        }
    }

    public static func readSymlinkTarget(at url: URL) -> String? {
        var st = stat()
        guard lstat(url.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFLNK else {
            return nil
        }
        var buf = [CChar](repeating: 0, count: 4096)
        let n = readlink(url.path, &buf, buf.count - 1)
        guard n > 0 else { return nil }
        buf[n] = 0
        return String(cString: buf)
    }

    public static func isGarnetOwnedVulkanSymlink(at url: URL) -> Bool {
        guard let target = readSymlinkTarget(at: url) else { return false }
        return target == GarnetPaths.vulkanRootDir
            || target.hasPrefix(GarnetPaths.vulkanRootDir + "/")
    }

    /// Creates or updates a symlink at `linkURL` -> `targetPath` ONLY if `linkURL`
    /// does not exist or is already a symlink targeting `/Library/Vulkan/...`.
    /// Existing third-party files (e.g. LunarG Vulkan SDK or Homebrew) are preserved untouched.
    @discardableResult
    public static func installManagedSymlinkIfSafe(linkURL: URL, targetPath: String) throws -> ManagedSymlinkOutcome {
        let fm = FileManager.default
        var st = stat()
        if lstat(linkURL.path, &st) == 0 {
            if (st.st_mode & S_IFMT) == S_IFLNK {
                if let existing = readSymlinkTarget(at: linkURL),
                   (existing == GarnetPaths.vulkanRootDir || existing.hasPrefix(GarnetPaths.vulkanRootDir + "/")) {
                    try fm.removeItem(at: linkURL)
                    try fm.createSymbolicLink(atPath: linkURL.path, withDestinationPath: targetPath)
                    return .updated
                }
                return .preservedForeign(readSymlinkTarget(at: linkURL) ?? "foreign-symlink")
            }
            return .preservedForeign("existing-non-symlink")
        }
        try fm.createDirectory(at: linkURL.deletingLastPathComponent(), withIntermediateDirectories: true)
        try fm.createSymbolicLink(atPath: linkURL.path, withDestinationPath: targetPath)
        return .created
    }

    /// Removes `linkURL` ONLY if `lstat`/`readlink` proves it is a symlink pointing into `/Library/Vulkan/...`.
    @discardableResult
    public static func removeManagedSymlinkIfOwned(at linkURL: URL) throws -> Bool {
        guard isGarnetOwnedVulkanSymlink(at: linkURL) else {
            return false
        }
        try FileManager.default.removeItem(at: linkURL)
        return true
    }

    // MARK: - Routing Config & LaunchAgent

    public static func generateLaunchAgentPlist(cliPath: String = GarnetPaths.selfContainedCLIPath) throws -> Data {
        let dict: [String: Any] = [
            "Label": GarnetPaths.vulkanEnvAgentLabel,
            "ProgramArguments": [cliPath, "vulkan", "apply-session-env"],
            "RunAtLoad": true,
            "LimitLoadToSessionType": "Aqua"
        ]
        return try PropertyListSerialization.data(fromPropertyList: dict, format: .xml, options: 0)
    }

    public static func configURL(scope: VulkanDenylistScope, env: HostEnvironment) -> URL {
        switch scope {
        case .system, .merged:
            return env.url(forSystemPath: GarnetPaths.vulkanRoutingConfigPath)
        case .user:
            let home = env.candidateUserHomeURLs().first ?? URL(fileURLWithPath: NSHomeDirectory())
            return home.appendingPathComponent(GarnetPaths.userVulkanRoutingConfigRelPath)
        }
    }

    public static func loadConfig(env: HostEnvironment) -> VulkanRoutingConfig {
        let userURL = configURL(scope: .user, env: env)
        let sysURL = configURL(scope: .system, env: env)
        let decoder = JSONDecoder()

        let userCfg: VulkanRoutingConfig? = {
            guard let data = try? Data(contentsOf: userURL) else { return nil }
            return try? decoder.decode(VulkanRoutingConfig.self, from: data)
        }()
        let sysCfg: VulkanRoutingConfig? = {
            guard let data = try? Data(contentsOf: sysURL) else { return nil }
            return try? decoder.decode(VulkanRoutingConfig.self, from: data)
        }()

        // Merge user wsiPresentMode preference over system globalRoutingEnabled so non-root
        // Garnet.app WSI changes are never shadowed by /Library/Application Support/Garnet/vulkan-routing.json.
        if let sysCfg, let userCfg {
            return VulkanRoutingConfig(
                globalRoutingEnabled: sysCfg.globalRoutingEnabled,
                wsiPresentMode: userCfg.wsiPresentMode
            )
        }
        if let userCfg {
            return userCfg
        }
        if let sysCfg {
            return sysCfg
        }
        let agentInstalled = FileManager.default.fileExists(atPath: env.url(forSystemPath: GarnetPaths.vulkanEnvAgentPath).path)
        return VulkanRoutingConfig(globalRoutingEnabled: agentInstalled, wsiPresentMode: .auto)
    }

    public static func saveConfig(_ config: VulkanRoutingConfig, env: HostEnvironment, scope: VulkanDenylistScope? = nil) throws {
        let chosenScope: VulkanDenylistScope
        if let scope, scope != .merged {
            chosenScope = scope
        } else {
            let isSandbox = env.sysRoot.path != "/"
            chosenScope = (isSandbox || env.effectiveUID == 0) ? .system : .user
        }
        let url = configURL(scope: chosenScope, env: env)
        try assertNotSymlink(url: url)
        let dir = url.deletingLastPathComponent()
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        let data = try enc.encode(config)
        try data.write(to: url, options: .atomic)
        try? FileManager.default.setAttributes([.posixPermissions: 0o644], ofItemAtPath: url.path)
    }

    public static func isSteamRunning(env: HostEnvironment) -> Bool {
        let res = env.runner.run("/usr/bin/pgrep", ["-x", "steam_osx"])
        return res.exitCode == 0
    }

    public static func readSessionEnv(env: HostEnvironment) -> VulkanSessionEnvironment {
        func getenv(_ key: String) -> String? {
            let res = env.runner.run("/bin/launchctl", ["getenv", key])
            guard res.exitCode == 0 else { return nil }
            let trimmed = res.stdout.trimmingCharacters(in: .whitespacesAndNewlines)
            return trimmed.isEmpty ? nil : trimmed
        }
        return VulkanSessionEnvironment(
            vkDriverFiles: getenv("VK_DRIVER_FILES"),
            vkIcdFilenames: getenv("VK_ICD_FILENAMES"),
            libVulkanPath: getenv("LIBVULKAN_PATH"),
            wsiPresentMode: getenv("GARNET_WSI_PRESENT_MODE"),
            vkAddImplicitLayerPath: getenv("VK_ADD_IMPLICIT_LAYER_PATH")
        )
    }

    private static func runLaunchctlSessionEnv(_ args: [String], env: HostEnvironment) {
        let isSandbox = env.sysRoot.path != "/"
        if !isSandbox && env.effectiveUID == 0, let guiUID = activeConsoleUID(env: env) {
            _ = env.runner.run("/bin/launchctl", ["asuser", "\(guiUID)", "/bin/launchctl"] + args)
        }
        _ = env.runner.run("/bin/launchctl", args)
    }

    @discardableResult
    public static func applySessionEnv(env: HostEnvironment) -> VulkanToggleResult {
        let cfg = loadConfig(env: env)
        let steamRunning = isSteamRunning(env: env)
        let advisory = steamRunning ? steamRestartAdvisoryText : nil

        if cfg.globalRoutingEnabled {
            runLaunchctlSessionEnv(["setenv", "VK_DRIVER_FILES", GarnetPaths.vulkanICDPath], env: env)
            runLaunchctlSessionEnv(["setenv", "VK_ICD_FILENAMES", GarnetPaths.vulkanICDPath], env: env)
            runLaunchctlSessionEnv(["setenv", "LIBVULKAN_PATH", GarnetPaths.vulkanLoaderDylibPath], env: env)
            runLaunchctlSessionEnv(["setenv", "VK_ADD_IMPLICIT_LAYER_PATH", GarnetPaths.vulkanImplicitLayerDir], env: env)
            runLaunchctlSessionEnv(["setenv", "GARNET_WSI_PRESENT_MODE", cfg.wsiPresentMode.rawValue], env: env)
            return VulkanToggleResult(
                enabled: true,
                wsiPresentMode: cfg.wsiPresentMode,
                launchAgentPath: GarnetPaths.vulkanEnvAgentPath,
                steamRunning: steamRunning,
                steamRestartAdvisory: advisory,
                message: "Applied Garnet Vulkan session environment (WSI mode: \(cfg.wsiPresentMode.rawValue))."
            )
        } else {
            unsetSessionEnv(env: env)
            return VulkanToggleResult(
                enabled: false,
                wsiPresentMode: cfg.wsiPresentMode,
                launchAgentPath: GarnetPaths.vulkanEnvAgentPath,
                steamRunning: steamRunning,
                steamRestartAdvisory: advisory,
                message: "Cleared Garnet Vulkan session environment (global routing disabled)."
            )
        }
    }

    public static func unsetSessionEnv(env: HostEnvironment) {
        for key in sessionEnvKeys {
            runLaunchctlSessionEnv(["unsetenv", key], env: env)
        }
    }

    @discardableResult
    public static func enableGlobalRouting(
        env: HostEnvironment,
        wsiMode: VulkanWSIPresentMode? = nil
    ) throws -> VulkanToggleResult {
        let isSandbox = env.sysRoot.path != "/"
        if !isSandbox && env.effectiveUID != 0 {
            throw VulkanRoutingError.permissionDenied(
                "Writing \(GarnetPaths.vulkanEnvAgentPath) requires root privileges (use sudo garnetctl vulkan enable or Garnet.app)."
            )
        }

        var cfg = loadConfig(env: env)
        cfg.globalRoutingEnabled = true
        if let wsiMode {
            cfg.wsiPresentMode = wsiMode
        }
        try saveConfig(cfg, env: env, scope: .system)

        let agentURL = env.url(forSystemPath: GarnetPaths.vulkanEnvAgentPath)
        try assertNotSymlink(url: agentURL)
        let fm = FileManager.default
        try fm.createDirectory(at: agentURL.deletingLastPathComponent(), withIntermediateDirectories: true)
        let plistData = try generateLaunchAgentPlist()
        try plistData.write(to: agentURL, options: .atomic)
        try? fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: agentURL.path)

        if !isSandbox {
            if let guiUID = activeConsoleUID(env: env) {
                _ = env.runner.run("/bin/launchctl", ["bootout", "gui/\(guiUID)/\(GarnetPaths.vulkanEnvAgentLabel)"])
                _ = env.runner.run("/bin/launchctl", ["bootstrap", "gui/\(guiUID)", GarnetPaths.vulkanEnvAgentPath])
            }
        }

        let applied = applySessionEnv(env: env)
        return VulkanToggleResult(
            enabled: true,
            wsiPresentMode: cfg.wsiPresentMode,
            launchAgentPath: GarnetPaths.vulkanEnvAgentPath,
            steamRunning: applied.steamRunning,
            steamRestartAdvisory: applied.steamRestartAdvisory,
            message: "Enabled Garnet global native Vulkan routing (WSI mode: \(cfg.wsiPresentMode.rawValue))."
        )
    }

    @discardableResult
    public static func disableGlobalRouting(env: HostEnvironment) throws -> VulkanToggleResult {
        let isSandbox = env.sysRoot.path != "/"
        if !isSandbox && env.effectiveUID != 0 {
            throw VulkanRoutingError.permissionDenied(
                "Removing \(GarnetPaths.vulkanEnvAgentPath) requires root privileges (use sudo garnetctl vulkan disable or Garnet.app)."
            )
        }

        var cfg = loadConfig(env: env)
        cfg.globalRoutingEnabled = false
        try saveConfig(cfg, env: env, scope: .system)

        if !isSandbox, let guiUID = activeConsoleUID(env: env) {
            _ = env.runner.run("/bin/launchctl", ["bootout", "gui/\(guiUID)/\(GarnetPaths.vulkanEnvAgentLabel)"])
        }

        let agentURL = env.url(forSystemPath: GarnetPaths.vulkanEnvAgentPath)
        let fm = FileManager.default
        if fm.fileExists(atPath: agentURL.path) {
            try assertNotSymlink(url: agentURL)
            try fm.removeItem(at: agentURL)
        }

        unsetSessionEnv(env: env)
        let steamRunning = isSteamRunning(env: env)
        return VulkanToggleResult(
            enabled: false,
            wsiPresentMode: cfg.wsiPresentMode,
            launchAgentPath: GarnetPaths.vulkanEnvAgentPath,
            steamRunning: steamRunning,
            steamRestartAdvisory: steamRunning ? steamRestartAdvisoryText : nil,
            message: "Disabled Garnet global native Vulkan routing and cleared session environment variables."
        )
    }

    @discardableResult
    public static func setWSIPresentMode(
        _ mode: VulkanWSIPresentMode,
        env: HostEnvironment
    ) throws -> VulkanToggleResult {
        var cfg = loadConfig(env: env)
        cfg.wsiPresentMode = mode
        let isSandbox = env.sysRoot.path != "/"
        let scope: VulkanDenylistScope = (isSandbox || env.effectiveUID == 0) ? .system : .user
        try saveConfig(cfg, env: env, scope: scope)

        if cfg.globalRoutingEnabled {
            runLaunchctlSessionEnv(["setenv", "GARNET_WSI_PRESENT_MODE", mode.rawValue], env: env)
        }
        let steamRunning = isSteamRunning(env: env)
        let expNote = mode.isExperimental ? " [EXPERIMENTAL]" : ""
        return VulkanToggleResult(
            enabled: cfg.globalRoutingEnabled,
            wsiPresentMode: mode,
            launchAgentPath: GarnetPaths.vulkanEnvAgentPath,
            steamRunning: steamRunning,
            steamRestartAdvisory: steamRunning ? steamRestartAdvisoryText : nil,
            message: "Set Garnet WSI present mode to \(mode.rawValue)\(expNote)."
        )
    }

    internal static func activeConsoleUID(env: HostEnvironment) -> UInt32? {
        if env.effectiveUID != 0 {
            return env.effectiveUID
        }
        var st = stat()
        if stat("/dev/console", &st) == 0 && st.st_uid != 0 {
            return st.st_uid
        }
        if let raw = ProcessInfo.processInfo.environment["SUDO_UID"], let uid = UInt32(raw), uid != 0 {
            return uid
        }
        return nil
    }

    // MARK: - Per-App Vulkan Denylist (vulkan-denylist.json)

    public static func denylistURL(scope: VulkanDenylistScope, env: HostEnvironment) -> URL {
        switch scope {
        case .system, .merged:
            return env.url(forSystemPath: GarnetPaths.vulkanDenylistPath)
        case .user:
            let home = env.candidateUserHomeURLs().first ?? URL(fileURLWithPath: NSHomeDirectory())
            return home.appendingPathComponent(GarnetPaths.userVulkanDenylistRelPath)
        }
    }

    public static func defaultWriteScope(env: HostEnvironment) -> VulkanDenylistScope {
        let isSandbox = env.sysRoot.path != "/"
        return (isSandbox || env.effectiveUID == 0) ? .system : .user
    }

    public static func loadDenylist(scope: VulkanDenylistScope = .merged, env: HostEnvironment) throws -> [VulkanDenylistEntry] {
        func readFile(at url: URL) throws -> [VulkanDenylistEntry] {
            guard FileManager.default.fileExists(atPath: url.path) else {
                return []
            }
            try assertNotSymlink(url: url)
            let data = try Data(contentsOf: url)
            let doc = try JSONDecoder().decode(VulkanDenylistDocument.self, from: data)
            return doc.denied
        }

        switch scope {
        case .system:
            return try readFile(at: denylistURL(scope: .system, env: env))
        case .user:
            return try readFile(at: denylistURL(scope: .user, env: env))
        case .merged:
            var merged: [VulkanDenylistEntry] = []
            var seen: Set<String> = []
            for s in [VulkanDenylistScope.system, VulkanDenylistScope.user] {
                let items = (try? readFile(at: denylistURL(scope: s, env: env))) ?? []
                for item in items {
                    if seen.insert(item.id).inserted {
                        merged.append(item)
                    }
                }
            }
            return merged
        }
    }

    public static func saveDenylist(_ entries: [VulkanDenylistEntry], scope: VulkanDenylistScope, env: HostEnvironment) throws {
        let targetScope = (scope == .merged) ? defaultWriteScope(env: env) : scope
        let url = denylistURL(scope: targetScope, env: env)
        try assertNotSymlink(url: url)
        let dir = url.deletingLastPathComponent()
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let doc = VulkanDenylistDocument(version: 1, denied: entries)
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        let data = try enc.encode(doc)
        try data.write(to: url, options: .atomic)
        try? FileManager.default.setAttributes([.posixPermissions: 0o644], ofItemAtPath: url.path)
    }

    private static func validateDenylistToken(_ value: String) throws {
        guard value.utf8.count <= 1024 else {
            throw VulkanRoutingError.invalidInput("Denylist identifier exceeds 1024 bytes")
        }
        for scalar in value.unicodeScalars where scalar.value < 0x20 || scalar.value == 0x7F {
            throw VulkanRoutingError.invalidInput("Control characters are not allowed in denylist entries")
        }
        if value == "WindowServer" || value == "com.apple.WindowServer" {
            throw VulkanRoutingError.protectedTarget(value)
        }
    }

    public static func resolveDenylistEntry(
        forTarget rawTarget: String,
        timestamp: String? = nil
    ) throws -> VulkanDenylistEntry {
        let trimmed = rawTarget.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else {
            throw VulkanRoutingError.invalidInput("Target bundle ID, app path, or process name cannot be empty")
        }
        try validateDenylistToken(trimmed)
        let addedAt = timestamp ?? ISO8601DateFormatter().string(from: Date())
        let fm = FileManager.default

        var isDir: ObjCBool = false
        let targetURL = URL(fileURLWithPath: trimmed).standardizedFileURL
        let exists = fm.fileExists(atPath: targetURL.path, isDirectory: &isDir)

        if trimmed.hasSuffix(".app") || (exists && isDir.boolValue && fm.fileExists(atPath: targetURL.appendingPathComponent("Contents/Info.plist").path)) {
            let plistURL = targetURL.appendingPathComponent("Contents/Info.plist")
            guard fm.fileExists(atPath: plistURL.path) else {
                throw VulkanRoutingError.notFound("Missing Contents/Info.plist inside \(targetURL.path)")
            }
            let data = try Data(contentsOf: plistURL)
            let obj = try PropertyListSerialization.propertyList(from: data, options: [], format: nil)
            guard let dict = obj as? [String: Any] else {
                throw VulkanRoutingError.invalidInput("Cannot parse Info.plist in \(targetURL.path)")
            }
            let bid = (dict["CFBundleIdentifier"] as? String)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
            var execName = (dict["CFBundleExecutable"] as? String)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
            if execName.isEmpty {
                execName = targetURL.deletingPathExtension().lastPathComponent
            }
            try validateDenylistToken(bid)
            try validateDenylistToken(execName)
            let execPath = targetURL.appendingPathComponent("Contents/MacOS").appendingPathComponent(execName).path
            return VulkanDenylistEntry(
                bundleId: bid,
                executablePath: execPath,
                basename: execName,
                addedAt: addedAt
            )
        }

        if trimmed.hasPrefix("/") {
            let basename = targetURL.lastPathComponent
            try validateDenylistToken(basename)
            var bid = ""
            if let appRange = targetURL.path.range(of: ".app/Contents/MacOS/") {
                let appRoot = String(targetURL.path[..<appRange.lowerBound]) + ".app"
                let plistURL = URL(fileURLWithPath: appRoot).appendingPathComponent("Contents/Info.plist")
                if let data = try? Data(contentsOf: plistURL),
                   let dict = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any],
                   let parsedID = dict["CFBundleIdentifier"] as? String {
                    bid = parsedID.trimmingCharacters(in: .whitespacesAndNewlines)
                    try validateDenylistToken(bid)
                }
            }
            return VulkanDenylistEntry(
                bundleId: bid,
                executablePath: targetURL.path,
                basename: basename,
                addedAt: addedAt
            )
        }

        if trimmed.contains(".") && !trimmed.contains("/") {
            return VulkanDenylistEntry(
                bundleId: trimmed,
                executablePath: "",
                basename: "",
                addedAt: addedAt
            )
        }

        return VulkanDenylistEntry(
            bundleId: "",
            executablePath: "",
            basename: trimmed,
            addedAt: addedAt
        )
    }

    @discardableResult
    public static func addDenylistTarget(
        _ target: String,
        scope: VulkanDenylistScope? = nil,
        env: HostEnvironment,
        timestamp: String? = nil
    ) throws -> (entry: VulkanDenylistEntry, entries: [VulkanDenylistEntry]) {
        let targetScope = scope ?? defaultWriteScope(env: env)
        let entry = try resolveDenylistEntry(forTarget: target, timestamp: timestamp)
        var current = try loadDenylist(scope: targetScope, env: env)
        if !current.contains(where: { $0.id == entry.id }) {
            current.append(entry)
            try saveDenylist(current, scope: targetScope, env: env)
        }
        return (entry, current)
    }

    @discardableResult
    public static func removeDenylistTarget(
        _ target: String,
        scope: VulkanDenylistScope? = nil,
        env: HostEnvironment
    ) throws -> (removed: Int, entries: [VulkanDenylistEntry]) {
        let clean = target.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !clean.isEmpty else {
            throw VulkanRoutingError.invalidInput("Target to remove cannot be empty")
        }
        let targetScope = scope ?? defaultWriteScope(env: env)
        let resolvedApp = try? resolveDenylistEntry(forTarget: clean)
        var current = try loadDenylist(scope: targetScope, env: env)
        let before = current.count
        current.removeAll { item in
            if item.bundleId == clean || item.executablePath == clean || item.basename == clean || item.id == clean {
                return true
            }
            if let r = resolvedApp {
                if !r.bundleId.isEmpty && item.bundleId == r.bundleId { return true }
                if !r.executablePath.isEmpty && item.executablePath == r.executablePath { return true }
                if !r.basename.isEmpty && item.basename == r.basename && item.bundleId.isEmpty && item.executablePath.isEmpty {
                    return true
                }
            }
            return false
        }
        let removed = before - current.count
        if removed > 0 {
            try saveDenylist(current, scope: targetScope, env: env)
        }
        return (removed, current)
    }

    // MARK: - Unified Status Collection

    public static func collectStatus(env: HostEnvironment) -> VulkanRoutingStatus {
        let fm = FileManager.default
        let cfg = loadConfig(env: env)
        let agentInstalled = fm.fileExists(atPath: env.url(forSystemPath: GarnetPaths.vulkanEnvAgentPath).path)
        let icdURL = env.url(forSystemPath: GarnetPaths.vulkanICDPath)
        let icdInstalled = fm.fileExists(atPath: icdURL.path)
        var icdValid = false
        var icdAPIVer: String?
        if icdInstalled,
           let data = try? Data(contentsOf: icdURL),
           let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
           let icd = obj["ICD"] as? [String: Any],
           let libPath = icd["library_path"] as? String,
           !libPath.isEmpty {
            icdValid = (libPath == GarnetPaths.sharedRadvDylibPath)
            icdAPIVer = icd["api_version"] as? String
        }
        let loaderInstalled = fm.fileExists(atPath: env.url(forSystemPath: GarnetPaths.vulkanLoaderDylibPath).path)
        let mvkBridgeInstalled = fm.fileExists(atPath: env.url(forSystemPath: GarnetPaths.vulkanMvkBridgeDylibPath).path)
        let usrLocalICDOwned = isGarnetOwnedVulkanSymlink(at: env.url(forSystemPath: GarnetPaths.usrLocalVulkanICDPath))
        let usrLocalLoaderOwned = isGarnetOwnedVulkanSymlink(at: env.url(forSystemPath: GarnetPaths.usrLocalLibVulkan1Path))
        let sessionEnv = readSessionEnv(env: env)
        let steamRunning = isSteamRunning(env: env)
        let denylist = (try? loadDenylist(scope: .merged, env: env)) ?? []
        let bottles = discoverBottles(env: env)

        return VulkanRoutingStatus(
            globalRoutingEnabled: cfg.globalRoutingEnabled || agentInstalled,
            launchAgentInstalled: agentInstalled,
            wsiPresentMode: cfg.wsiPresentMode,
            icdManifestInstalled: icdInstalled,
            icdManifestValid: icdValid,
            icdManifestAPIVersion: icdAPIVer,
            loaderInstalled: loaderInstalled,
            mvkBridgeInstalled: mvkBridgeInstalled,
            usrLocalICDSymlinkOwned: usrLocalICDOwned,
            usrLocalLoaderSymlinkOwned: usrLocalLoaderOwned,
            sessionEnv: sessionEnv,
            steamRunning: steamRunning,
            steamRestartAdvisory: steamRunning ? steamRestartAdvisoryText : nil,
            denylistEntries: denylist,
            bottles: bottles
        )
    }

    // MARK: - Uninstall Auto-Cleanup Hook

    /// Reported by `performUninstallCleanup` when Steam runs and its launch options still name Garnet.
    public static let steamCleanupSkippedAction = "skipped-steam-running"

    /// Performs safe Vulkan routing teardown during Garnet uninstall:
    /// boots out LaunchAgent, clears session env, removes owned `/usr/local/...` symlinks ONLY,
    /// strips Garnet Steam launch fragments, and restores managed CrossOver/Wine bottles.
    public static func performUninstallCleanup(env: HostEnvironment, dryRun: Bool = false) -> [String] {
        var actions: [String] = []
        let isSandbox = env.sysRoot.path != "/"

        if !dryRun {
            if !isSandbox, let guiUID = activeConsoleUID(env: env) {
                _ = env.runner.run("/bin/launchctl", ["bootout", "gui/\(guiUID)/\(GarnetPaths.vulkanEnvAgentLabel)"])
            }
            unsetSessionEnv(env: env)
        }
        actions.append("launchctl unsetenv VK_DRIVER_FILES/VK_ICD_FILENAMES/LIBVULKAN_PATH/VK_ADD_IMPLICIT_LAYER_PATH/GARNET_WSI_PRESENT_MODE")

        for symlinkAbs in [
            GarnetPaths.usrLocalVulkanICDPath,
            GarnetPaths.usrLocalLibVulkan1Path,
            GarnetPaths.usrLocalLibVulkanPath
        ] {
            let linkURL = env.url(forSystemPath: symlinkAbs)
            if isGarnetOwnedVulkanSymlink(at: linkURL) {
                if !dryRun {
                    _ = try? removeManagedSymlinkIfOwned(at: linkURL)
                }
                actions.append("remove-owned-symlink:\(symlinkAbs)")
            }
        }

        // Steam rewrites localconfig.vdf when it quits, so an edit made while it runs is lost.
        if !dryRun && isSteamRunning(env: env) && !stripAllGarnetSteamOverrides(env: env, dryRun: true).isEmpty {
            actions.append(steamCleanupSkippedAction)
        }
        let steamCleaned = stripAllGarnetSteamOverrides(env: env, dryRun: dryRun)
        for path in steamCleaned {
            actions.append("strip-steam-override:\(path)")
        }

        let bottlesRestored = undoAllManagedBottles(env: env, dryRun: dryRun)
        for name in bottlesRestored {
            actions.append("undo-bottle:\(name)")
        }

        return actions
    }
}
