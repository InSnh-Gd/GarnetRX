import Foundation
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif

public struct AppPerformanceProfile: Codable, Equatable, Identifiable, Sendable {
    public var id: String
    public var displayName: String
    public var bundleIdentifier: String?
    public var executableName: String?
    public var appPath: String?
    public var asyncPSO: Bool
    public var disableAsyncPrewarm: Bool
    public var disableGPL: Bool
    public var disableDiskCache: Bool
    public var experimentalAFMF: Bool
    public var afmfStrict: Bool
    public var fpsCap: Int?
    public var gameMode: Bool?
    public var mpsFP32Exact: Bool
    public var smuProfileName: String?

    public init(
        id: String,
        displayName: String,
        bundleIdentifier: String? = nil,
        executableName: String? = nil,
        appPath: String? = nil,
        asyncPSO: Bool = false,
        disableAsyncPrewarm: Bool = false,
        disableGPL: Bool = false,
        disableDiskCache: Bool = false,
        experimentalAFMF: Bool = false,
        afmfStrict: Bool = true,
        fpsCap: Int? = nil,
        gameMode: Bool? = nil,
        mpsFP32Exact: Bool = false,
        smuProfileName: String? = nil
    ) {
        self.id = id
        self.displayName = displayName
        self.bundleIdentifier = bundleIdentifier
        self.executableName = executableName
        self.appPath = appPath
        self.asyncPSO = asyncPSO
        self.disableAsyncPrewarm = disableAsyncPrewarm
        self.disableGPL = disableGPL
        self.disableDiskCache = disableDiskCache
        self.experimentalAFMF = experimentalAFMF
        self.afmfStrict = afmfStrict
        self.fpsCap = AppColdCacheConfig.normalizeFpsCap(fpsCap)
        self.gameMode = gameMode
        self.mpsFP32Exact = mpsFP32Exact
        self.smuProfileName = smuProfileName
    }

    private enum CodingKeys: String, CodingKey {
        case id
        case displayName
        case bundleIdentifier
        case executableName
        case appPath
        case asyncPSO
        case disableAsyncPrewarm
        case disableGPL
        case disableDiskCache
        case experimentalAFMF
        case afmfStrict
        case fpsCap
        case gameMode
        case mpsFP32Exact
        case smuProfileName
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        let id = try c.decode(String.self, forKey: .id)
        self.id = id
        self.displayName = try c.decodeIfPresent(String.self, forKey: .displayName) ?? id
        self.bundleIdentifier = try c.decodeIfPresent(String.self, forKey: .bundleIdentifier)
        self.executableName = try c.decodeIfPresent(String.self, forKey: .executableName)
        self.appPath = try c.decodeIfPresent(String.self, forKey: .appPath)
        self.asyncPSO = try c.decodeIfPresent(Bool.self, forKey: .asyncPSO) ?? false
        self.disableAsyncPrewarm = try c.decodeIfPresent(Bool.self, forKey: .disableAsyncPrewarm) ?? false
        self.disableGPL = try c.decodeIfPresent(Bool.self, forKey: .disableGPL) ?? false
        self.disableDiskCache = try c.decodeIfPresent(Bool.self, forKey: .disableDiskCache) ?? false
        self.experimentalAFMF = try c.decodeIfPresent(Bool.self, forKey: .experimentalAFMF) ?? false
        self.afmfStrict = try c.decodeIfPresent(Bool.self, forKey: .afmfStrict) ?? true
        let decodedFps = try c.decodeIfPresent(Int.self, forKey: .fpsCap)
        self.fpsCap = AppColdCacheConfig.normalizeFpsCap(decodedFps)
        self.gameMode = try c.decodeIfPresent(Bool.self, forKey: .gameMode)
        self.mpsFP32Exact = try c.decodeIfPresent(Bool.self, forKey: .mpsFP32Exact) ?? false
        self.smuProfileName = try c.decodeIfPresent(String.self, forKey: .smuProfileName)
    }
}

public struct AppProfilePatch: Equatable, Sendable {
    public var asyncPSO: Bool?
    public var disableAsyncPrewarm: Bool?
    public var disableGPL: Bool?
    public var disableDiskCache: Bool?
    public var experimentalAFMF: Bool?
    public var afmfStrict: Bool?
    public var fpsCap: Int?
    public var gameMode: Bool?
    public var mpsFP32Exact: Bool?
    public var smuProfileName: String?

    public init(
        asyncPSO: Bool? = nil,
        disableAsyncPrewarm: Bool? = nil,
        disableGPL: Bool? = nil,
        disableDiskCache: Bool? = nil,
        experimentalAFMF: Bool? = nil,
        afmfStrict: Bool? = nil,
        fpsCap: Int? = nil,
        gameMode: Bool? = nil,
        mpsFP32Exact: Bool? = nil,
        smuProfileName: String? = nil
    ) {
        self.asyncPSO = asyncPSO
        self.disableAsyncPrewarm = disableAsyncPrewarm
        self.disableGPL = disableGPL
        self.disableDiskCache = disableDiskCache
        self.experimentalAFMF = experimentalAFMF
        self.afmfStrict = afmfStrict
        self.fpsCap = fpsCap
        self.gameMode = gameMode
        self.mpsFP32Exact = mpsFP32Exact
        self.smuProfileName = smuProfileName
    }
}

public enum AppLaunchTargetKind: String, Codable, Equatable, Sendable {
    case appBundle
    case bundleIdentifier
    case executable
}

public struct AppLaunchPlan: Codable, Equatable, Sendable {
    public let targetKind: AppLaunchTargetKind
    public let resolvedTarget: String
    public let executablePath: String
    public let arguments: [String]
    public let environment: [String: String]
    public let overrides: [String: String]
    public let profile: AppPerformanceProfile?

    public init(
        targetKind: AppLaunchTargetKind,
        resolvedTarget: String,
        executablePath: String,
        arguments: [String],
        environment: [String: String],
        overrides: [String: String],
        profile: AppPerformanceProfile?
    ) {
        self.targetKind = targetKind
        self.resolvedTarget = resolvedTarget
        self.executablePath = executablePath
        self.arguments = arguments
        self.environment = environment
        self.overrides = overrides
        self.profile = profile
    }
}

public enum AppColdCacheError: Error, CustomStringConvertible, Equatable, Sendable {
    case invalidIdentifier(String)
    case invalidArgument(String)
    case symlinkRefused(String)
    case targetNotFound(String)
    case fileError(String)
    case launchFailed(String)

    public var description: String {
        switch self {
        case .invalidIdentifier(let m): return "Invalid app profile identifier: \(m)"
        case .invalidArgument(let m): return "Invalid argument: \(m)"
        case .symlinkRefused(let p): return "Refusing symbolic-link profile path: \(p)"
        case .targetNotFound(let m): return "Application target not found: \(m)"
        case .fileError(let m): return "App profile store error: \(m)"
        case .launchFailed(let m): return "Failed to launch application: \(m)"
        }
    }
}

public enum AppProfileCLICommand: Equatable, Sendable {
    case list(storePath: String?, json: Bool)
    case show(target: String, storePath: String?, json: Bool)
    case set(target: String, patch: AppProfilePatch, storePath: String?, json: Bool)
    case remove(target: String, storePath: String?, json: Bool)
}

public struct AppLaunchCLIOptions: Equatable, Sendable {
    public let target: String
    public let extraArgs: [String]
    public let forceAsyncPSO: Bool
    public let storePath: String?
    public let dryRun: Bool
    public let json: Bool

    public init(
        target: String,
        extraArgs: [String] = [],
        forceAsyncPSO: Bool = false,
        storePath: String? = nil,
        dryRun: Bool = false,
        json: Bool = false
    ) {
        self.target = target
        self.extraArgs = extraArgs
        self.forceAsyncPSO = forceAsyncPSO
        self.storePath = storePath
        self.dryRun = dryRun
        self.json = json
    }
}

public enum AppColdCacheConfig {
    public static let schemaVersion = 1
    public static let envAsyncPSO = "GARNET_APP_ASYNC_PSO"
    public static let envAsyncPrewarm = "GARNET_ASYNC_PREWARM"
    public static let envGPL = "GARNET_GPL"
    public static let envNoDiskCache = "GARNET_NO_DISK_CACHE"
    public static let envAFMF = "GARNET_AFMF"
    public static let envAFMFStrict = "GARNET_AFMF_STRICT"
    public static let envFpsCap = "GARNET_FPS_CAP"
    public static let envGameMode = "GARNET_GAME_MODE"
    public static let envMpsFP32Mode = "GARNET_MPS_FP32_MODE"
    public static let minFpsCap = 15
    public static let maxFpsCap = 1000

    public static func normalizeFpsCap(_ raw: Int?) -> Int? {
        guard let v = raw, v > 0 else { return nil }
        return min(max(v, minFpsCap), maxFpsCap)
    }

    private static let maxStoreFileBytes: Int64 = 4 * 1024 * 1024

    private struct StoreFile: Codable {
        let schemaVersion: Int
        let profiles: [AppPerformanceProfile]
    }

    public static func defaultStoreURL(
        homeDirectory: URL = FileManager.default.homeDirectoryForCurrentUser
    ) -> URL {
        homeDirectory.appendingPathComponent(GarnetPaths.userAppProfilesRelPath)
    }

    public static func validateIdentifier(_ raw: String) throws -> String {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty, trimmed.utf8.count <= 255 else {
            throw AppColdCacheError.invalidIdentifier("Identifier must be 1..255 UTF-8 bytes")
        }
        for scalar in trimmed.unicodeScalars where scalar.value < 0x20 || scalar.value == 0x7F {
            throw AppColdCacheError.invalidIdentifier("Control characters are not allowed")
        }
        return trimmed
    }

    public static func load(from storeURL: URL = defaultStoreURL()) throws -> [AppPerformanceProfile] {
        let dirURL = storeURL.deletingLastPathComponent()
        var dirStat = stat()
        if lstat(dirURL.path, &dirStat) != 0 {
            if errno == ENOENT {
                return []
            }
            throw AppColdCacheError.fileError("Cannot stat \(dirURL.path): \(posixMessage(errno))")
        }
        let dirType = dirStat.st_mode & S_IFMT
        if dirType == S_IFLNK {
            throw AppColdCacheError.symlinkRefused(dirURL.path)
        }
        guard dirType == S_IFDIR else {
            throw AppColdCacheError.fileError("Parent path is not a directory: \(dirURL.path)")
        }

        // Open parent with O_NOFOLLOW to reject symlink swaps between lstat and open.
        let dirFd = open(dirURL.path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
        if dirFd < 0 {
            let err = errno
            if err == ENOENT { return [] }
            if err == ELOOP || err == ENOTDIR {
                throw AppColdCacheError.symlinkRefused(dirURL.path)
            }
            throw AppColdCacheError.fileError("Cannot open parent directory \(dirURL.path): \(posixMessage(err))")
        }
        defer { close(dirFd) }

        let fd = open(storeURL.path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)
        if fd < 0 {
            let err = errno
            if err == ENOENT { return [] }
            if err == ELOOP {
                throw AppColdCacheError.symlinkRefused(storeURL.path)
            }
            throw AppColdCacheError.fileError("Cannot open \(storeURL.path): \(posixMessage(err))")
        }
        defer { close(fd) }

        var fileStat = stat()
        guard fstat(fd, &fileStat) == 0 else {
            throw AppColdCacheError.fileError("Cannot fstat \(storeURL.path): \(posixMessage(errno))")
        }
        guard (fileStat.st_mode & S_IFMT) == S_IFREG else {
            throw AppColdCacheError.fileError("Profile store is not a regular file: \(storeURL.path)")
        }
        guard fileStat.st_size <= maxStoreFileBytes else {
            throw AppColdCacheError.fileError("Profile store exceeds maximum allowed size (\(maxStoreFileBytes) bytes)")
        }

        let data = try readAllBytes(from: fd, path: storeURL.path)
        let decoded: StoreFile
        do {
            decoded = try JSONDecoder().decode(StoreFile.self, from: data)
        } catch {
            throw AppColdCacheError.fileError("Cannot decode JSON in \(storeURL.path): \(error)")
        }
        guard decoded.schemaVersion == schemaVersion else {
            throw AppColdCacheError.fileError("Unsupported app-profiles schemaVersion \(decoded.schemaVersion)")
        }

        var result: [AppPerformanceProfile] = []
        var seen: Set<String> = []
        for var profile in decoded.profiles {
            profile.id = try validateIdentifier(profile.id)
            if seen.insert(profile.id).inserted {
                result.append(profile)
            }
        }
        return result
    }

    public static func save(
        _ profiles: [AppPerformanceProfile],
        to storeURL: URL = defaultStoreURL()
    ) throws {
        var sanitized: [AppPerformanceProfile] = []
        var seen: Set<String> = []
        for var profile in profiles {
            profile.id = try validateIdentifier(profile.id)
            profile.fpsCap = normalizeFpsCap(profile.fpsCap)
            if profile.displayName.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
                profile.displayName = profile.id
            }
            if seen.insert(profile.id).inserted {
                sanitized.append(profile)
            }
        }
        sanitized.sort { $0.id.localizedStandardCompare($1.id) == .orderedAscending }

        let dirURL = storeURL.deletingLastPathComponent()
        try ensureSafeDirectory(at: dirURL)

        let dirFd = open(dirURL.path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
        if dirFd < 0 {
            let err = errno
            if err == ELOOP || err == ENOTDIR {
                throw AppColdCacheError.symlinkRefused(dirURL.path)
            }
            throw AppColdCacheError.fileError("Cannot open parent directory \(dirURL.path): \(posixMessage(err))")
        }
        defer { close(dirFd) }

        try assertTargetRegularOrAbsent(at: storeURL)

        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        var data = try encoder.encode(StoreFile(schemaVersion: schemaVersion, profiles: sanitized))
        data.append(0x0A)

        let tmpName = ".\(storeURL.lastPathComponent).tmp.\(UUID().uuidString)"
        let tmpURL = dirURL.appendingPathComponent(tmpName)
        let tmpFd = open(
            tmpURL.path,
            O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
            mode_t(0o600)
        )
        if tmpFd < 0 {
            let err = errno
            if err == ELOOP {
                throw AppColdCacheError.symlinkRefused(tmpURL.path)
            }
            throw AppColdCacheError.fileError("Cannot create temp file \(tmpURL.path): \(posixMessage(err))")
        }

        var tmpFdOpen = true
        do {
            try writeAllBytes(data, to: tmpFd, path: tmpURL.path)
            _ = fsync(tmpFd)
            tmpFdOpen = false
            if close(tmpFd) != 0 {
                throw AppColdCacheError.fileError("Failed closing \(tmpURL.path): \(posixMessage(errno))")
            }
            try assertTargetRegularOrAbsent(at: storeURL)
            if rename(tmpURL.path, storeURL.path) != 0 {
                let err = errno
                _ = unlink(tmpURL.path)
                throw AppColdCacheError.fileError("Atomic rename to \(storeURL.path) failed: \(posixMessage(err))")
            }
        } catch {
            if tmpFdOpen {
                _ = close(tmpFd)
            }
            _ = unlink(tmpURL.path)
            throw error
        }
    }

    public static func profileFromAppBundle(
        at appURL: URL,
        existing: AppPerformanceProfile? = nil,
        patch: AppProfilePatch = AppProfilePatch()
    ) throws -> AppPerformanceProfile {
        let meta = try DenylistManager.inspectAppBundle(at: appURL)
        let bundleName = URL(fileURLWithPath: meta.appPath).deletingPathExtension().lastPathComponent
        let rawId = nonEmpty(meta.bundleIdentifier) ?? nonEmpty(meta.executableName) ?? bundleName
        let id = try validateIdentifier(rawId)
        let display = nonEmpty(bundleName) ?? nonEmpty(meta.executableName) ?? id
        var profile = existing ?? AppPerformanceProfile(
            id: id,
            displayName: display,
            bundleIdentifier: nonEmpty(meta.bundleIdentifier),
            executableName: nonEmpty(meta.executableName),
            appPath: meta.appPath
        )
        profile.id = id
        profile.displayName = display
        profile.bundleIdentifier = nonEmpty(meta.bundleIdentifier) ?? profile.bundleIdentifier
        profile.executableName = nonEmpty(meta.executableName) ?? profile.executableName
        profile.appPath = meta.appPath
        apply(patch, to: &profile)
        return profile
    }

    @discardableResult
    public static func upsert(
        _ profile: AppPerformanceProfile,
        in storeURL: URL = defaultStoreURL()
    ) throws -> [AppPerformanceProfile] {
        var normalized = profile
        normalized.id = try validateIdentifier(profile.id)
        var profiles = try load(from: storeURL)
        if let idx = profiles.firstIndex(where: { $0.id == normalized.id }) {
            profiles[idx] = normalized
        } else {
            profiles.append(normalized)
        }
        try save(profiles, to: storeURL)
        return try load(from: storeURL)
    }

    @discardableResult
    public static func upsertTarget(
        _ target: String,
        patch: AppProfilePatch = AppProfilePatch(),
        in storeURL: URL = defaultStoreURL()
    ) throws -> (profile: AppPerformanceProfile, profiles: [AppPerformanceProfile]) {
        let trimmed = target.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else {
            throw AppColdCacheError.invalidIdentifier("Target cannot be empty")
        }
        var profiles = try load(from: storeURL)

        let updated: AppPerformanceProfile
        var replacedId: String?
        if isExistingAppBundle(atPath: trimmed) {
            let appURL = URL(fileURLWithPath: trimmed)
            let meta = try DenylistManager.inspectAppBundle(at: appURL)
            let existing = findMatchingProfile(
                in: profiles,
                target: trimmed,
                bundleIdentifier: meta.bundleIdentifier,
                executableName: meta.executableName,
                appPath: meta.appPath
            )
            replacedId = existing?.id
            updated = try profileFromAppBundle(at: appURL, existing: existing, patch: patch)
        } else if isExistingExecutableFile(atPath: trimmed) {
            let resolved = URL(fileURLWithPath: trimmed).standardizedFileURL.resolvingSymlinksInPath()
            let execName = try validateIdentifier(resolved.lastPathComponent)
            let existing = findMatchingProfile(
                in: profiles,
                target: execName,
                bundleIdentifier: nil,
                executableName: execName,
                appPath: resolved.path
            )
            replacedId = existing?.id
            var profile = existing ?? AppPerformanceProfile(
                id: execName,
                displayName: execName,
                bundleIdentifier: nil,
                executableName: execName,
                appPath: resolved.path
            )
            profile.executableName = execName
            profile.appPath = resolved.path
            apply(patch, to: &profile)
            updated = profile
        } else if trimmed.hasSuffix(".app") || trimmed.contains("/") {
            throw AppColdCacheError.targetNotFound("App bundle or executable not found at \(trimmed)")
        } else {
            let cleanId = try validateIdentifier(trimmed)
            let existing = findMatchingProfile(
                in: profiles,
                target: cleanId,
                bundleIdentifier: cleanId,
                executableName: cleanId,
                appPath: nil
            )
            replacedId = existing?.id
            var profile = existing ?? AppPerformanceProfile(
                id: cleanId,
                displayName: cleanId,
                bundleIdentifier: cleanId.contains(".") ? cleanId : nil,
                executableName: cleanId.contains(".") ? nil : cleanId,
                appPath: nil
            )
            apply(patch, to: &profile)
            updated = profile
        }

        if let idx = profiles.firstIndex(where: { $0.id == updated.id || (replacedId != nil && $0.id == replacedId) }) {
            profiles[idx] = updated
        } else {
            profiles.append(updated)
        }
        try save(profiles, to: storeURL)
        let saved = try load(from: storeURL)
        return (updated, saved)
    }

    @discardableResult
    public static func remove(
        target: String,
        in storeURL: URL = defaultStoreURL()
    ) throws -> (removed: Bool, profiles: [AppPerformanceProfile]) {
        let trimmed = target.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else {
            throw AppColdCacheError.invalidIdentifier("Target cannot be empty")
        }
        var profiles = try load(from: storeURL)
        var matchKeys: Set<String> = [trimmed]
        var matchPath: String?
        if isExistingAppBundle(atPath: trimmed),
           let meta = try? DenylistManager.inspectAppBundle(at: URL(fileURLWithPath: trimmed)) {
            if let bid = nonEmpty(meta.bundleIdentifier) { matchKeys.insert(bid) }
            if let exec = nonEmpty(meta.executableName) { matchKeys.insert(exec) }
            matchPath = meta.appPath
        } else if trimmed.contains("/") {
            matchPath = URL(fileURLWithPath: trimmed).standardizedFileURL.resolvingSymlinksInPath().path
        }

        let before = profiles.count
        profiles.removeAll { p in
            if matchKeys.contains(p.id) { return true }
            if let bid = p.bundleIdentifier, matchKeys.contains(bid) { return true }
            if let exec = p.executableName, matchKeys.contains(exec) { return true }
            if let mp = matchPath, let ap = p.appPath, ap == mp { return true }
            return false
        }
        let removed = profiles.count != before
        if removed {
            try save(profiles, to: storeURL)
        }
        return (removed, profiles)
    }

    public static func find(
        target: String,
        in storeURL: URL = defaultStoreURL()
    ) throws -> AppPerformanceProfile? {
        let trimmed = target.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else {
            throw AppColdCacheError.invalidIdentifier("Target cannot be empty")
        }
        let profiles = try load(from: storeURL)
        var bundleId: String?
        var execName: String?
        var appPath: String?
        if isExistingAppBundle(atPath: trimmed),
           let meta = try? DenylistManager.inspectAppBundle(at: URL(fileURLWithPath: trimmed)) {
            bundleId = meta.bundleIdentifier
            execName = meta.executableName
            appPath = meta.appPath
        } else if trimmed.contains("/") {
            let resolved = URL(fileURLWithPath: trimmed).standardizedFileURL.resolvingSymlinksInPath()
            execName = resolved.lastPathComponent
            appPath = resolved.path
        } else {
            bundleId = trimmed
            execName = trimmed
        }
        return findMatchingProfile(
            in: profiles,
            target: trimmed,
            bundleIdentifier: bundleId,
            executableName: execName,
            appPath: appPath
        )
    }

    /// Computes only the scoped Garnet environment variables to inject for a single launch.
    /// Explicit `GARNET_APP_ASYNC_PSO=0` and `GARNET_AFMF=0` in `baseEnv` always take precedence.
    public static func profileEnvironmentOverrides(
        for profile: AppPerformanceProfile?,
        baseEnv: [String: String] = ProcessInfo.processInfo.environment,
        forceAsyncPSO: Bool = false
    ) -> [String: String] {
        var overrides: [String: String] = [:]

        if baseEnv[envAsyncPSO] == "0" {
            overrides[envAsyncPSO] = "0"
        } else if profile?.asyncPSO == true || forceAsyncPSO {
            overrides[envAsyncPSO] = "1"
        }

        if profile?.disableAsyncPrewarm == true {
            overrides[envAsyncPrewarm] = "0"
        }
        if profile?.disableGPL == true {
            overrides[envGPL] = "0"
        }
        if profile?.disableDiskCache == true {
            overrides[envNoDiskCache] = "1"
        }

        if baseEnv[envAFMF] == "0" {
            overrides[envAFMF] = "0"
        } else if profile?.experimentalAFMF == true {
            overrides[envAFMF] = "1"
            if profile?.afmfStrict == false {
                overrides[envAFMFStrict] = "0"
            }
        }

        if baseEnv[envFpsCap] == "0" {
            overrides[envFpsCap] = "0"
        } else if let cap = normalizeFpsCap(profile?.fpsCap) {
            overrides[envFpsCap] = "\(cap)"
        }

        if baseEnv[envGameMode] == "0" {
            overrides[envGameMode] = "0"
        } else if profile?.gameMode == true {
            overrides[envGameMode] = "1"
        }

        if let explicitMps = baseEnv[envMpsFP32Mode], !explicitMps.isEmpty {
            overrides[envMpsFP32Mode] = explicitMps
        } else if profile?.mpsFP32Exact == true {
            overrides[envMpsFP32Mode] = "exact"
        }
        return overrides
    }

    /// Builds the full launch environment strictly for the launched process.
    /// Never writes global `launchctl`, ESP, or Seatbelt state.
    public static func launchEnvironment(
        for profile: AppPerformanceProfile?,
        baseEnv: [String: String] = ProcessInfo.processInfo.environment,
        forceAsyncPSO: Bool = false
    ) -> [String: String] {
        var env = baseEnv
        let overrides = profileEnvironmentOverrides(
            for: profile,
            baseEnv: baseEnv,
            forceAsyncPSO: forceAsyncPSO
        )
        for (k, v) in overrides {
            env[k] = v
        }
        return env
    }

    public static func prepareLaunch(
        target: String,
        extraArgs: [String] = [],
        forceAsyncPSO: Bool = false,
        storeURL: URL = defaultStoreURL(),
        baseEnv: [String: String] = ProcessInfo.processInfo.environment
    ) throws -> AppLaunchPlan {
        let trimmed = target.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else {
            throw AppColdCacheError.invalidArgument("Launch target cannot be empty")
        }
        let profiles = try load(from: storeURL)

        let targetKind: AppLaunchTargetKind
        let resolvedTarget: String
        let matchedProfile: AppPerformanceProfile?

        if isExistingAppBundle(atPath: trimmed) {
            let appURL = URL(fileURLWithPath: trimmed)
            let meta = try DenylistManager.inspectAppBundle(at: appURL)
            targetKind = .appBundle
            resolvedTarget = meta.appPath
            matchedProfile = findMatchingProfile(
                in: profiles,
                target: trimmed,
                bundleIdentifier: meta.bundleIdentifier,
                executableName: meta.executableName,
                appPath: meta.appPath
            )
        } else if isExistingExecutableFile(atPath: trimmed) {
            let resolved = URL(fileURLWithPath: trimmed).standardizedFileURL.resolvingSymlinksInPath()
            targetKind = .executable
            resolvedTarget = resolved.path
            matchedProfile = findMatchingProfile(
                in: profiles,
                target: resolved.lastPathComponent,
                bundleIdentifier: nil,
                executableName: resolved.lastPathComponent,
                appPath: resolved.path
            )
        } else if trimmed.hasSuffix(".app") || trimmed.contains("/") {
            throw AppColdCacheError.targetNotFound("Target path does not exist or is not launchable: \(trimmed)")
        } else {
            let cleanId = try validateIdentifier(trimmed)
            let existing = findMatchingProfile(
                in: profiles,
                target: cleanId,
                bundleIdentifier: cleanId,
                executableName: cleanId,
                appPath: nil
            )
            matchedProfile = existing
            if let path = existing?.appPath, isExistingAppBundle(atPath: path) {
                targetKind = .appBundle
                resolvedTarget = URL(fileURLWithPath: path).standardizedFileURL.resolvingSymlinksInPath().path
            } else if let path = existing?.appPath, isExistingExecutableFile(atPath: path) {
                targetKind = .executable
                resolvedTarget = URL(fileURLWithPath: path).standardizedFileURL.resolvingSymlinksInPath().path
            } else if let bid = nonEmpty(existing?.bundleIdentifier) {
                targetKind = .bundleIdentifier
                resolvedTarget = bid
            } else if cleanId.contains(".") {
                targetKind = .bundleIdentifier
                resolvedTarget = cleanId
            } else {
                throw AppColdCacheError.targetNotFound("Cannot resolve '\(cleanId)': pass a .app bundle, executable path, or bundle identifier")
            }
        }

        let overrides = profileEnvironmentOverrides(
            for: matchedProfile,
            baseEnv: baseEnv,
            forceAsyncPSO: forceAsyncPSO
        )
        let launchEnv = launchEnvironment(
            for: matchedProfile,
            baseEnv: baseEnv,
            forceAsyncPSO: forceAsyncPSO
        )

        let executablePath: String
        let arguments: [String]
        switch targetKind {
        case .appBundle:
            executablePath = "/usr/bin/open"
            var openArgs = ["-n", "-a", resolvedTarget]
            if !extraArgs.isEmpty {
                openArgs.append("--args")
                openArgs.append(contentsOf: extraArgs)
            }
            arguments = openArgs
        case .bundleIdentifier:
            executablePath = "/usr/bin/open"
            var openArgs = ["-n", "-b", resolvedTarget]
            if !extraArgs.isEmpty {
                openArgs.append("--args")
                openArgs.append(contentsOf: extraArgs)
            }
            arguments = openArgs
        case .executable:
            executablePath = resolvedTarget
            arguments = extraArgs
        }

        return AppLaunchPlan(
            targetKind: targetKind,
            resolvedTarget: resolvedTarget,
            executablePath: executablePath,
            arguments: arguments,
            environment: launchEnv,
            overrides: overrides,
            profile: matchedProfile
        )
    }

    public static func executeLaunch(_ plan: AppLaunchPlan) throws -> Int32 {
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: plan.executablePath)
        proc.arguments = plan.arguments
        proc.environment = plan.environment
        do {
            try proc.run()
        } catch {
            throw AppColdCacheError.launchFailed("Cannot launch \(plan.resolvedTarget): \(error.localizedDescription)")
        }
        proc.waitUntilExit()
        return proc.terminationStatus
    }

    // MARK: - CLI Argument Parsing (shared with garnetctl and unit tests)

    public static func parseAppProfileCLIArgs(_ args: [String]) throws -> AppProfileCLICommand {
        guard let sub = args.first else {
            throw AppColdCacheError.invalidArgument("app-profile requires a subcommand: list | show | set | remove")
        }
        let rest = Array(args.dropFirst())
        var storePath: String?
        var json = false
        var patch = AppProfilePatch()
        var positional: [String] = []

        var i = 0
        while i < rest.count {
            let tok = rest[i]
            if tok == "--json" {
                json = true
                i += 1
            } else if tok == "--store" {
                guard i + 1 < rest.count else {
                    throw AppColdCacheError.invalidArgument("Missing value for --store")
                }
                storePath = rest[i + 1]
                i += 2
            } else if tok.hasPrefix("--store=") {
                storePath = String(tok.dropFirst("--store=".count))
                i += 1
            } else if tok == "--fps-cap" || tok.hasPrefix("--fps-cap=") {
                guard sub == "set" else {
                    throw AppColdCacheError.invalidArgument("Flag --fps-cap is only valid for 'app-profile set'")
                }
                let rawVal: String
                let consumed: Int
                if tok.hasPrefix("--fps-cap=") {
                    rawVal = String(tok.dropFirst("--fps-cap=".count))
                    consumed = 1
                } else {
                    guard i + 1 < rest.count else {
                        throw AppColdCacheError.invalidArgument("Missing value for --fps-cap")
                    }
                    rawVal = rest[i + 1]
                    consumed = 2
                }
                patch.fpsCap = try parseFpsCap(rawVal)
                i += consumed
            } else if tok == "--smu-profile" || tok.hasPrefix("--smu-profile=") {
                guard sub == "set" else {
                    throw AppColdCacheError.invalidArgument("Flag --smu-profile is only valid for 'app-profile set'")
                }
                let rawVal: String
                let consumed: Int
                if tok.hasPrefix("--smu-profile=") {
                    rawVal = String(tok.dropFirst("--smu-profile=".count))
                    consumed = 1
                } else {
                    guard i + 1 < rest.count else {
                        throw AppColdCacheError.invalidArgument("Missing value for --smu-profile")
                    }
                    rawVal = rest[i + 1]
                    consumed = 2
                }
                patch.smuProfileName = try parseSmuProfileOption(rawVal)
                i += consumed
            } else if let (flagName, rawVal, consumed) = splitBoolOption(rest, at: i) {
                guard sub == "set" else {
                    throw AppColdCacheError.invalidArgument("Flag \(flagName) is only valid for 'app-profile set'")
                }
                let parsed = try parseOnOff(rawVal, flag: flagName)
                switch flagName {
                case "--async-pso": patch.asyncPSO = parsed
                case "--no-async-prewarm": patch.disableAsyncPrewarm = parsed
                case "--no-gpl": patch.disableGPL = parsed
                case "--no-disk-cache": patch.disableDiskCache = parsed
                case "--afmf": patch.experimentalAFMF = parsed
                case "--afmf-strict": patch.afmfStrict = parsed
                case "--game-mode": patch.gameMode = parsed
                case "--mps-fp32-exact": patch.mpsFP32Exact = parsed
                default:
                    throw AppColdCacheError.invalidArgument("Unknown flag \(flagName)")
                }
                i += consumed
            } else if tok.hasPrefix("--") {
                throw AppColdCacheError.invalidArgument("Unknown flag \(tok)")
            } else {
                positional.append(tok)
                i += 1
            }
        }

        switch sub {
        case "list":
            guard positional.isEmpty else {
                throw AppColdCacheError.invalidArgument("Unexpected argument for app-profile list: \(positional[0])")
            }
            return .list(storePath: storePath, json: json)
        case "show":
            guard let target = positional.first, positional.count == 1 else {
                throw AppColdCacheError.invalidArgument("app-profile show requires <app-or-id>")
            }
            return .show(target: target, storePath: storePath, json: json)
        case "set":
            guard let target = positional.first, positional.count == 1 else {
                throw AppColdCacheError.invalidArgument("app-profile set requires <app-or-id>")
            }
            return .set(target: target, patch: patch, storePath: storePath, json: json)
        case "remove":
            guard let target = positional.first, positional.count == 1 else {
                throw AppColdCacheError.invalidArgument("app-profile remove requires <app-or-id>")
            }
            return .remove(target: target, storePath: storePath, json: json)
        default:
            throw AppColdCacheError.invalidArgument("Unknown app-profile subcommand '\(sub)' (expected list, show, set, or remove)")
        }
    }

    public static func parseLaunchCLIArgs(_ args: [String]) throws -> AppLaunchCLIOptions {
        var forceAsyncPSO = false
        var storePath: String?
        var dryRun = false
        var json = false
        var positional: [String] = []
        var extraArgs: [String] = []

        var i = 0
        while i < args.count {
            let tok = args[i]
            if tok == "--" {
                extraArgs = Array(args[(i + 1)...])
                break
            }
            if tok == "--async-pso" {
                forceAsyncPSO = true
                i += 1
            } else if tok == "--dry-run" {
                dryRun = true
                i += 1
            } else if tok == "--json" {
                json = true
                i += 1
            } else if tok == "--store" {
                guard i + 1 < args.count else {
                    throw AppColdCacheError.invalidArgument("Missing value for --store")
                }
                storePath = args[i + 1]
                i += 2
            } else if tok.hasPrefix("--store=") {
                storePath = String(tok.dropFirst("--store=".count))
                i += 1
            } else if tok.hasPrefix("--") {
                throw AppColdCacheError.invalidArgument("Unknown flag \(tok) (pass target arguments after '--')")
            } else {
                positional.append(tok)
                i += 1
            }
        }

        guard let target = positional.first, positional.count == 1 else {
            throw AppColdCacheError.invalidArgument("Usage: garnetctl launch [--async-pso] <app-or-bundle-id> [-- args...]")
        }
        return AppLaunchCLIOptions(
            target: target,
            extraArgs: extraArgs,
            forceAsyncPSO: forceAsyncPSO,
            storePath: storePath,
            dryRun: dryRun,
            json: json
        )
    }

    // MARK: - Internal Helpers

    private static let toggleFlags: Set<String> = [
        "--async-pso",
        "--no-async-prewarm",
        "--no-gpl",
        "--no-disk-cache",
        "--afmf",
        "--afmf-strict",
        "--game-mode",
        "--mps-fp32-exact"
    ]

    private static func parseSmuProfileOption(_ raw: String) throws -> String {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        let lower = trimmed.lowercased()
        if lower.isEmpty || lower == "none" || lower == "off" {
            return ""
        }
        guard GarnetURLRoute.isValidProfileName(trimmed) else {
            throw AppColdCacheError.invalidArgument("Invalid --smu-profile name '\(raw)'")
        }
        return trimmed
    }

    private static func parseFpsCap(_ raw: String) throws -> Int {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if trimmed == "0" || trimmed == "off" || trimmed == "none" || trimmed == "unlimited" {
            return 0
        }
        guard let v = Int(trimmed), v >= minFpsCap, v <= maxFpsCap else {
            throw AppColdCacheError.invalidArgument(
                "Expected 0/off or \(minFpsCap)...\(maxFpsCap) for --fps-cap, got '\(raw)'"
            )
        }
        return v
    }

    private static func splitBoolOption(
        _ args: [String],
        at index: Int
    ) -> (flag: String, value: String, consumed: Int)? {
        let tok = args[index]
        if let eq = tok.firstIndex(of: "=") {
            let flag = String(tok[..<eq])
            guard toggleFlags.contains(flag) else { return nil }
            let val = String(tok[tok.index(after: eq)...])
            return (flag, val, 1)
        }
        guard toggleFlags.contains(tok) else { return nil }
        if index + 1 < args.count {
            return (tok, args[index + 1], 2)
        }
        return (tok, "", 1)
    }

    private static func parseOnOff(_ raw: String, flag: String) throws -> Bool {
        switch raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() {
        case "on", "true", "1":
            return true
        case "off", "false", "0":
            return false
        default:
            throw AppColdCacheError.invalidArgument("Expected on|off for \(flag), got '\(raw)'")
        }
    }

    private static func apply(_ patch: AppProfilePatch, to profile: inout AppPerformanceProfile) {
        if let v = patch.asyncPSO { profile.asyncPSO = v }
        if let v = patch.disableAsyncPrewarm { profile.disableAsyncPrewarm = v }
        if let v = patch.disableGPL { profile.disableGPL = v }
        if let v = patch.disableDiskCache { profile.disableDiskCache = v }
        if let v = patch.experimentalAFMF { profile.experimentalAFMF = v }
        if let v = patch.afmfStrict { profile.afmfStrict = v }
        if let v = patch.fpsCap { profile.fpsCap = normalizeFpsCap(v) }
        if let v = patch.gameMode { profile.gameMode = v }
        if let v = patch.mpsFP32Exact { profile.mpsFP32Exact = v }
        if let v = patch.smuProfileName {
            profile.smuProfileName = v.isEmpty ? nil : v
        }
    }

    private static func nonEmpty(_ s: String?) -> String? {
        guard let trimmed = s?.trimmingCharacters(in: .whitespacesAndNewlines), !trimmed.isEmpty else {
            return nil
        }
        return trimmed
    }

    private static func isExistingAppBundle(atPath path: String) -> Bool {
        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: path, isDirectory: &isDir), isDir.boolValue else {
            return false
        }
        let infoPlist = URL(fileURLWithPath: path).appendingPathComponent("Contents/Info.plist").path
        return FileManager.default.fileExists(atPath: infoPlist)
    }

    private static func isExistingExecutableFile(atPath path: String) -> Bool {
        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: path, isDirectory: &isDir), !isDir.boolValue else {
            return false
        }
        return FileManager.default.isExecutableFile(atPath: path)
    }

    private static func findMatchingProfile(
        in profiles: [AppPerformanceProfile],
        target: String,
        bundleIdentifier: String?,
        executableName: String?,
        appPath: String?
    ) -> AppPerformanceProfile? {
        if let bid = nonEmpty(bundleIdentifier),
           let match = profiles.first(where: { $0.id == bid || $0.bundleIdentifier == bid }) {
            return match
        }
        if let match = profiles.first(where: { $0.id == target }) {
            return match
        }
        if let exec = nonEmpty(executableName),
           let match = profiles.first(where: { $0.id == exec || $0.executableName == exec }) {
            return match
        }
        if let path = nonEmpty(appPath),
           let match = profiles.first(where: { $0.appPath == path }) {
            return match
        }
        return nil
    }

    private static func ensureSafeDirectory(at dirURL: URL) throws {
        var missing: [URL] = []
        var cursor = dirURL.standardizedFileURL

        while true {
            var st = stat()
            if lstat(cursor.path, &st) == 0 {
                let ftype = st.st_mode & S_IFMT
                if ftype == S_IFLNK {
                    throw AppColdCacheError.symlinkRefused(cursor.path)
                }
                guard ftype == S_IFDIR else {
                    throw AppColdCacheError.fileError("Expected directory at \(cursor.path)")
                }
                break
            }
            let err = errno
            guard err == ENOENT else {
                throw AppColdCacheError.fileError("Cannot stat \(cursor.path): \(posixMessage(err))")
            }
            missing.append(cursor)
            let parent = cursor.deletingLastPathComponent()
            if parent.path == cursor.path {
                break
            }
            cursor = parent
        }

        for dir in missing.reversed() {
            if mkdir(dir.path, mode_t(0o700)) != 0 {
                let err = errno
                if err == EEXIST {
                    var st = stat()
                    guard lstat(dir.path, &st) == 0 else {
                        throw AppColdCacheError.fileError("Cannot stat \(dir.path): \(posixMessage(errno))")
                    }
                    let ftype = st.st_mode & S_IFMT
                    if ftype == S_IFLNK {
                        throw AppColdCacheError.symlinkRefused(dir.path)
                    }
                    guard ftype == S_IFDIR else {
                        throw AppColdCacheError.fileError("Path is not a directory: \(dir.path)")
                    }
                } else {
                    throw AppColdCacheError.fileError("Cannot create directory \(dir.path): \(posixMessage(err))")
                }
            }
        }
    }

    private static func assertTargetRegularOrAbsent(at url: URL) throws {
        var st = stat()
        if lstat(url.path, &st) != 0 {
            if errno == ENOENT { return }
            throw AppColdCacheError.fileError("Cannot stat \(url.path): \(posixMessage(errno))")
        }
        let ftype = st.st_mode & S_IFMT
        if ftype == S_IFLNK {
            throw AppColdCacheError.symlinkRefused(url.path)
        }
        guard ftype == S_IFREG else {
            throw AppColdCacheError.fileError("Target path is not a regular file: \(url.path)")
        }
    }

    private static func readAllBytes(from fd: Int32, path: String) throws -> Data {
        var data = Data()
        var buf = [UInt8](repeating: 0, count: 16 * 1024)
        while true {
            let n = buf.withUnsafeMutableBytes { raw -> Int in
                guard let base = raw.baseAddress else { return -1 }
                return read(fd, base, raw.count)
            }
            if n > 0 {
                if Int64(data.count + n) > maxStoreFileBytes {
                    throw AppColdCacheError.fileError("Profile store exceeds maximum allowed size (\(maxStoreFileBytes) bytes)")
                }
                data.append(contentsOf: buf[0..<n])
            } else if n == 0 {
                return data
            } else if errno == EINTR {
                continue
            } else {
                throw AppColdCacheError.fileError("Read error on \(path): \(posixMessage(errno))")
            }
        }
    }

    private static func writeAllBytes(_ data: Data, to fd: Int32, path: String) throws {
        try data.withUnsafeBytes { raw in
            guard let base = raw.baseAddress else { return }
            var written = 0
            while written < raw.count {
                let n = write(fd, base.advanced(by: written), raw.count - written)
                if n > 0 {
                    written += n
                } else if n < 0 && errno == EINTR {
                    continue
                } else {
                    throw AppColdCacheError.fileError("Write error on \(path): \(posixMessage(errno))")
                }
            }
        }
    }

    private static func posixMessage(_ code: Int32) -> String {
        String(cString: strerror(code))
    }
}
