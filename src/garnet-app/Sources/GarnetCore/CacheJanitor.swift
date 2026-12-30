// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import Foundation
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif

// MARK: - Types & Configuration

public enum CacheTierKind: String, Codable, Equatable, Sendable {
    case userCaches = "user-caches"
    case darwinUserCache = "darwin-user-cache"
    case sharedPipeCache = "shared-pipecache"
    case customRoot = "custom-root"
}

public enum CacheJanitorError: Error, Equatable, CustomStringConvertible, Sendable {
    case invalidArgument(String)
    case forbiddenContainerPath(String)
    case symlinkRefused(String)
    case fileError(String)
    case commandFailed(String)

    public var description: String {
        switch self {
        case .invalidArgument(let msg):
            return "Invalid cache argument: \(msg)"
        case .forbiddenContainerPath(let path):
            return "Refusing to access sandboxed app container path (TCC protected): \(path)"
        case .symlinkRefused(let path):
            return "Refusing symbolic-link path: \(path)"
        case .fileError(let msg):
            return "Cache filesystem error: \(msg)"
        case .commandFailed(let msg):
            return "Cache janitor command failed: \(msg)"
        }
    }
}

public struct CacheJanitorOptions: Equatable, Sendable {
    public var customRoot: String?
    public var homeDirectory: String?
    public var darwinUserCacheDir: String?
    public var sharedPipeCacheDir: String?
    public var budgetBytes: UInt64
    public var ttlDays: Int
    public var dryRun: Bool
    public var background: Bool
    public var nowEpochSeconds: UInt64?
    public var freeDiskBytesOverride: UInt64?
    public var activeXlateKey: String?
    public var activeXlateUUID: String?
    public var activeOSVersion: String?
    public var activeRadvUUID8: String?

    public init(
        customRoot: String? = nil,
        homeDirectory: String? = nil,
        darwinUserCacheDir: String? = nil,
        sharedPipeCacheDir: String? = nil,
        budgetBytes: UInt64 = CacheJanitor.defaultBudgetBytes,
        ttlDays: Int = CacheJanitor.defaultTTLDays,
        dryRun: Bool = false,
        background: Bool = false,
        nowEpochSeconds: UInt64? = nil,
        freeDiskBytesOverride: UInt64? = nil,
        activeXlateKey: String? = nil,
        activeXlateUUID: String? = nil,
        activeOSVersion: String? = nil,
        activeRadvUUID8: String? = nil
    ) {
        self.customRoot = customRoot
        self.homeDirectory = homeDirectory
        self.darwinUserCacheDir = darwinUserCacheDir
        self.sharedPipeCacheDir = sharedPipeCacheDir
        self.budgetBytes = budgetBytes
        self.ttlDays = ttlDays
        self.dryRun = dryRun
        self.background = background
        self.nowEpochSeconds = nowEpochSeconds
        self.freeDiskBytesOverride = freeDiskBytesOverride
        self.activeXlateKey = activeXlateKey
        self.activeXlateUUID = activeXlateUUID
        self.activeOSVersion = activeOSVersion
        self.activeRadvUUID8 = activeRadvUUID8
    }
}

public struct CacheKeyMeta: Codable, Equatable, Sendable {
    public let xlUUID: String
    public let osVersion: String

    public init(xlUUID: String, osVersion: String) {
        self.xlUUID = xlUUID
        self.osVersion = osVersion
    }

    public var generationID: String {
        "\(xlUUID)|\(osVersion)"
    }
}

public struct CacheTierStatus: Codable, Equatable, Identifiable, Sendable {
    public var id: String { "\(kind.rawValue):\(path)" }
    public let kind: CacheTierKind
    public let label: String
    public let path: String
    public let exists: Bool
    public let isSymlink: Bool
    public let totalBytes: UInt64
    public let reclaimableBytes: UInt64
    public let fileCount: Int
    public let xlateGenerationCount: Int
    public let radvGenerationCount: Int
    public let xlateBytes: UInt64
    public let mslBytes: UInt64
    public let pipecacheBytes: UInt64
    public let radvBytes: UInt64
    public let otherBytes: UInt64
    public let skippedSymlinks: Int

    public init(
        kind: CacheTierKind,
        label: String,
        path: String,
        exists: Bool,
        isSymlink: Bool,
        totalBytes: UInt64,
        reclaimableBytes: UInt64,
        fileCount: Int,
        xlateGenerationCount: Int,
        radvGenerationCount: Int,
        xlateBytes: UInt64,
        mslBytes: UInt64,
        pipecacheBytes: UInt64,
        radvBytes: UInt64,
        otherBytes: UInt64,
        skippedSymlinks: Int
    ) {
        self.kind = kind
        self.label = label
        self.path = path
        self.exists = exists
        self.isSymlink = isSymlink
        self.totalBytes = totalBytes
        self.reclaimableBytes = reclaimableBytes
        self.fileCount = fileCount
        self.xlateGenerationCount = xlateGenerationCount
        self.radvGenerationCount = radvGenerationCount
        self.xlateBytes = xlateBytes
        self.mslBytes = mslBytes
        self.pipecacheBytes = pipecacheBytes
        self.radvBytes = radvBytes
        self.otherBytes = otherBytes
        self.skippedSymlinks = skippedSymlinks
    }
}

public struct CacheJanitorAgentStatus: Codable, Equatable, Sendable {
    public let label: String
    public let plistPath: String
    public let installed: Bool
    public let loaded: Bool
    public let isSymlink: Bool
    public let startIntervalSeconds: Int?
    public let processType: String?
    public let lowPriorityIO: Bool?
    public let runAtLoad: Bool?
    public let programArguments: [String]

    public init(
        label: String,
        plistPath: String,
        installed: Bool,
        loaded: Bool,
        isSymlink: Bool,
        startIntervalSeconds: Int?,
        processType: String?,
        lowPriorityIO: Bool?,
        runAtLoad: Bool?,
        programArguments: [String]
    ) {
        self.label = label
        self.plistPath = plistPath
        self.installed = installed
        self.loaded = loaded
        self.isSymlink = isSymlink
        self.startIntervalSeconds = startIntervalSeconds
        self.processType = processType
        self.lowPriorityIO = lowPriorityIO
        self.runAtLoad = runAtLoad
        self.programArguments = programArguments
    }
}

public struct CacheJanitorAgentActionResult: Codable, Equatable, Sendable {
    public let installed: Bool
    public let status: CacheJanitorAgentStatus
    public let message: String

    public init(installed: Bool, status: CacheJanitorAgentStatus, message: String) {
        self.installed = installed
        self.status = status
        self.message = message
    }
}

public struct CacheStatusReport: Codable, Equatable, Sendable {
    public let tiers: [CacheTierStatus]
    public let totalBytes: UInt64
    public let reclaimableBytes: UInt64
    public let configuredBudgetBytes: UInt64
    public let effectiveBudgetBytes: UInt64
    public let ttlDays: Int
    public let freeDiskBytes: UInt64?
    public let lowDiskPressure: Bool
    public let janitor: CacheJanitorAgentStatus

    public init(
        tiers: [CacheTierStatus],
        totalBytes: UInt64,
        reclaimableBytes: UInt64,
        configuredBudgetBytes: UInt64,
        effectiveBudgetBytes: UInt64,
        ttlDays: Int,
        freeDiskBytes: UInt64?,
        lowDiskPressure: Bool,
        janitor: CacheJanitorAgentStatus
    ) {
        self.tiers = tiers
        self.totalBytes = totalBytes
        self.reclaimableBytes = reclaimableBytes
        self.configuredBudgetBytes = configuredBudgetBytes
        self.effectiveBudgetBytes = effectiveBudgetBytes
        self.ttlDays = ttlDays
        self.freeDiskBytes = freeDiskBytes
        self.lowDiskPressure = lowDiskPressure
        self.janitor = janitor
    }
}

public struct CacheTierPruneResult: Codable, Equatable, Sendable {
    public let kind: CacheTierKind
    public let label: String
    public let path: String
    public let exists: Bool
    public let lockBusy: Bool
    public let bytesBefore: UInt64
    public let bytesAfter: UInt64
    public let bytesReclaimed: UInt64
    public let prunedXlateDirs: Int
    public let prunedRadvDirs: Int
    public let reapedTmpFiles: Int
    public let reapedLoadingSentinels: Int
    public let ttlEvictedFiles: Int
    public let lruEvictedFiles: Int
    public let skippedActiveFiles: Int
    public let skippedSymlinks: Int

    public init(
        kind: CacheTierKind,
        label: String,
        path: String,
        exists: Bool,
        lockBusy: Bool,
        bytesBefore: UInt64,
        bytesAfter: UInt64,
        bytesReclaimed: UInt64,
        prunedXlateDirs: Int,
        prunedRadvDirs: Int,
        reapedTmpFiles: Int,
        reapedLoadingSentinels: Int,
        ttlEvictedFiles: Int,
        lruEvictedFiles: Int,
        skippedActiveFiles: Int,
        skippedSymlinks: Int
    ) {
        self.kind = kind
        self.label = label
        self.path = path
        self.exists = exists
        self.lockBusy = lockBusy
        self.bytesBefore = bytesBefore
        self.bytesAfter = bytesAfter
        self.bytesReclaimed = bytesReclaimed
        self.prunedXlateDirs = prunedXlateDirs
        self.prunedRadvDirs = prunedRadvDirs
        self.reapedTmpFiles = reapedTmpFiles
        self.reapedLoadingSentinels = reapedLoadingSentinels
        self.ttlEvictedFiles = ttlEvictedFiles
        self.lruEvictedFiles = lruEvictedFiles
        self.skippedActiveFiles = skippedActiveFiles
        self.skippedSymlinks = skippedSymlinks
    }
}

public struct CachePruneReport: Codable, Equatable, Sendable {
    public let dryRun: Bool
    public let background: Bool
    public let configuredBudgetBytes: UInt64
    public let effectiveBudgetBytes: UInt64
    public let ttlDays: Int
    public let freeDiskBytes: UInt64?
    public let lowDiskPressure: Bool
    public let tiers: [CacheTierPruneResult]
    public let totalBytesBefore: UInt64
    public let totalBytesAfter: UInt64
    public let totalBytesReclaimed: UInt64
    public let totalPrunedXlateDirs: Int
    public let totalPrunedRadvDirs: Int
    public let totalEvictedFiles: Int
    public let totalSkippedActiveFiles: Int
    public let totalSkippedSymlinks: Int
    public let anyLockBusy: Bool
    public let message: String

    public init(
        dryRun: Bool,
        background: Bool,
        configuredBudgetBytes: UInt64,
        effectiveBudgetBytes: UInt64,
        ttlDays: Int,
        freeDiskBytes: UInt64?,
        lowDiskPressure: Bool,
        tiers: [CacheTierPruneResult],
        totalBytesBefore: UInt64,
        totalBytesAfter: UInt64,
        totalBytesReclaimed: UInt64,
        totalPrunedXlateDirs: Int,
        totalPrunedRadvDirs: Int,
        totalEvictedFiles: Int,
        totalSkippedActiveFiles: Int,
        totalSkippedSymlinks: Int,
        anyLockBusy: Bool,
        message: String
    ) {
        self.dryRun = dryRun
        self.background = background
        self.configuredBudgetBytes = configuredBudgetBytes
        self.effectiveBudgetBytes = effectiveBudgetBytes
        self.ttlDays = ttlDays
        self.freeDiskBytes = freeDiskBytes
        self.lowDiskPressure = lowDiskPressure
        self.tiers = tiers
        self.totalBytesBefore = totalBytesBefore
        self.totalBytesAfter = totalBytesAfter
        self.totalBytesReclaimed = totalBytesReclaimed
        self.totalPrunedXlateDirs = totalPrunedXlateDirs
        self.totalPrunedRadvDirs = totalPrunedRadvDirs
        self.totalEvictedFiles = totalEvictedFiles
        self.totalSkippedActiveFiles = totalSkippedActiveFiles
        self.totalSkippedSymlinks = totalSkippedSymlinks
        self.anyLockBusy = anyLockBusy
        self.message = message
    }
}

public struct CacheTierClearResult: Codable, Equatable, Sendable {
    public let kind: CacheTierKind
    public let label: String
    public let path: String
    public let existed: Bool
    public let cleared: Bool
    public let bytesFreed: UInt64
    public let atomicTrashPath: String?
    public let skippedUnownedFiles: Int
    public let skippedSymlinks: Int

    public init(
        kind: CacheTierKind,
        label: String,
        path: String,
        existed: Bool,
        cleared: Bool,
        bytesFreed: UInt64,
        atomicTrashPath: String?,
        skippedUnownedFiles: Int,
        skippedSymlinks: Int
    ) {
        self.kind = kind
        self.label = label
        self.path = path
        self.existed = existed
        self.cleared = cleared
        self.bytesFreed = bytesFreed
        self.atomicTrashPath = atomicTrashPath
        self.skippedUnownedFiles = skippedUnownedFiles
        self.skippedSymlinks = skippedSymlinks
    }
}

public struct CacheClearReport: Codable, Equatable, Sendable {
    public let tiers: [CacheTierClearResult]
    public let totalBytesFreed: UInt64
    public let clearedTierCount: Int
    public let message: String

    public init(
        tiers: [CacheTierClearResult],
        totalBytesFreed: UInt64,
        clearedTierCount: Int,
        message: String
    ) {
        self.tiers = tiers
        self.totalBytesFreed = totalBytesFreed
        self.clearedTierCount = clearedTierCount
        self.message = message
    }
}

// MARK: - Zero-TCC Persistent Cache Janitor

public enum CacheJanitor {
    public static let defaultBudgetBytes: UInt64 = 4 * 1024 * 1024 * 1024
    public static let emergencyFreeBytes: UInt64 = 4 * 1024 * 1024 * 1024
    public static let emergencyBudgetClampBytes: UInt64 = 256 * 1024 * 1024
    public static let defaultTTLDays: Int = 60
    public static let n1GraceSeconds: UInt64 = 7 * 86_400
    public static let activeSkipSeconds: UInt64 = 60
    public static let tmpReapSeconds: UInt64 = 3_600
    public static let janitorStartIntervalSeconds: Int = 86_400

    private static let trashPrefix = ".garnet-trash."
    private static let maxKeyMetaBytes = 4096

    // MARK: - Path & TCC Boundary Guards

    /// Returns true if `path` traverses a sandboxed app container (`.../Library/Containers/...`),
    /// which must never be scanned or stat'd by out-of-process tools to avoid macOS TCC prompts.
    public static func isForbiddenTCCContainerPath(_ path: String) -> Bool {
        let components = path
            .split(separator: "/", omittingEmptySubsequences: true)
            .map { $0.lowercased() }
        guard components.count >= 2 else { return false }
        for i in 0..<(components.count - 1) {
            if components[i] == "library" && components[i + 1] == "containers" {
                return true
            }
        }
        return false
    }

    public static func defaultDarwinUserCacheDir() -> String? {
        #if canImport(Darwin)
        let len = confstr(_CS_DARWIN_USER_CACHE_DIR, nil, 0)
        guard len > 1, len <= 4096 else { return nil }
        var buf = [CChar](repeating: 0, count: len)
        let written = confstr(_CS_DARWIN_USER_CACHE_DIR, &buf, buf.count)
        guard written > 1, written <= buf.count else { return nil }
        let raw = String(cString: buf)
        let normalized = normalizeAbsolutePath(raw)
        if let normalized, !isForbiddenTCCContainerPath(normalized) {
            return normalized
        }
        return nil
        #else
        return nil
        #endif
    }

    public static func enableBackgroundIOPriority() {
        #if canImport(Darwin)
        _ = setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS, IOPOL_THROTTLE)
        _ = setpriority(PRIO_PROCESS, 0, 10)
        #endif
    }

    public static func effectiveBudget(
        configuredBudgetBytes: UInt64,
        freeDiskBytes: UInt64?
    ) -> (budgetBytes: UInt64, dropN1Grace: Bool) {
        guard let free = freeDiskBytes, free < emergencyFreeBytes else {
            return (configuredBudgetBytes, false)
        }
        let clamped = Swift.min(configuredBudgetBytes, emergencyBudgetClampBytes)
        return (clamped, true)
    }

    public static func formatByteCount(_ bytes: UInt64) -> String {
        let units = ["B", "KiB", "MiB", "GiB", "TiB"]
        var value = Double(bytes)
        var idx = 0
        while value >= 1024.0 && idx < units.count - 1 {
            value /= 1024.0
            idx += 1
        }
        if idx == 0 {
            return "\(bytes) B"
        }
        return String(format: "%.1f %@", value, units[idx])
    }

    // MARK: - Managed Tier Resolution

    public struct ManagedTier: Equatable, Sendable {
        public let kind: CacheTierKind
        public let label: String
        public let path: String

        public init(kind: CacheTierKind, label: String, path: String) {
            self.kind = kind
            self.label = label
            self.path = path
        }
    }

    public static func resolveManagedTiers(
        options: CacheJanitorOptions,
        env: HostEnvironment = HostEnvironment()
    ) throws -> [ManagedTier] {
        if let rawCustom = options.customRoot, !rawCustom.isEmpty {
            guard let normalized = normalizeAbsolutePath(rawCustom) else {
                throw CacheJanitorError.invalidArgument("Cache root must be a clean absolute path: \(rawCustom)")
            }
            if isForbiddenTCCContainerPath(normalized) {
                throw CacheJanitorError.forbiddenContainerPath(normalized)
            }
            return [ManagedTier(kind: .customRoot, label: "Custom Cache Root", path: normalized)]
        }

        var tiers: [ManagedTier] = []
        var seenPaths: Set<String> = []

        let homePath = resolveUserHomePath(override: options.homeDirectory, env: env)
        if let userCaches = normalizeAbsolutePath(homePath + "/" + GarnetPaths.userPersistentCacheRelPath) {
            if isForbiddenTCCContainerPath(userCaches) {
                throw CacheJanitorError.forbiddenContainerPath(userCaches)
            }
            if seenPaths.insert(userCaches).inserted {
                tiers.append(ManagedTier(kind: .userCaches, label: "User Persistent Cache", path: userCaches))
            }
        }
        if let nativeUserCaches = normalizeAbsolutePath(homePath + "/" + GarnetPaths.userNativeMetalCacheRelPath) {
            if isForbiddenTCCContainerPath(nativeUserCaches) {
                throw CacheJanitorError.forbiddenContainerPath(nativeUserCaches)
            }
            if seenPaths.insert(nativeUserCaches).inserted {
                tiers.append(ManagedTier(kind: .userCaches, label: "User NativeMetal Cache", path: nativeUserCaches))
            }
        }

        let darwinDir: String?
        if let explicitDarwin = options.darwinUserCacheDir {
            darwinDir = explicitDarwin.isEmpty ? nil : explicitDarwin
        } else {
            darwinDir = defaultDarwinUserCacheDir()
        }
        if let darwinDir, let normDarwin = normalizeAbsolutePath(darwinDir) {
            if isForbiddenTCCContainerPath(normDarwin) {
                throw CacheJanitorError.forbiddenContainerPath(normDarwin)
            }
            let darwinGarnet = normDarwin + "/org.garnet"
            if !isForbiddenTCCContainerPath(darwinGarnet) && seenPaths.insert(darwinGarnet).inserted {
                tiers.append(ManagedTier(kind: .darwinUserCache, label: "Darwin User Cache", path: darwinGarnet))
            }
            let darwinNativeMetal = normDarwin + "/org.garnet.metal.native"
            if !isForbiddenTCCContainerPath(darwinNativeMetal) && seenPaths.insert(darwinNativeMetal).inserted {
                tiers.append(ManagedTier(kind: .darwinUserCache, label: "Darwin NativeMetal Cache", path: darwinNativeMetal))
            }
        }

        let sharedDirRaw = options.sharedPipeCacheDir
            ?? env.url(forSystemPath: GarnetPaths.sharedPipeCacheDir).path
        if let normShared = normalizeAbsolutePath(sharedDirRaw) {
            if isForbiddenTCCContainerPath(normShared) {
                throw CacheJanitorError.forbiddenContainerPath(normShared)
            }
            if seenPaths.insert(normShared).inserted {
                tiers.append(ManagedTier(kind: .sharedPipeCache, label: "Shared Pipeline Cache", path: normShared))
            }
        }

        return tiers
    }

    // MARK: - Status

    public static func collectStatus(
        options: CacheJanitorOptions = CacheJanitorOptions(),
        env: HostEnvironment = HostEnvironment(),
        pidAlive: @Sendable (Int32) -> Bool = { CacheJanitor.defaultPidAlive($0) }
    ) throws -> CacheStatusReport {
        try validateOptions(options)
        let tiers = try resolveManagedTiers(options: options, env: env)
        let nowSec = options.nowEpochSeconds ?? currentEpochSeconds()
        let freeBytes = options.freeDiskBytesOverride ?? queryFreeDiskBytes(tiers: tiers)
        let (effBudget, lowPressure) = effectiveBudget(
            configuredBudgetBytes: options.budgetBytes,
            freeDiskBytes: freeBytes
        )

        var dryOpts = options
        dryOpts.dryRun = true
        dryOpts.nowEpochSeconds = nowSec
        dryOpts.freeDiskBytesOverride = freeBytes

        var tierStatuses: [CacheTierStatus] = []
        var totalBytes: UInt64 = 0
        var totalReclaimable: UInt64 = 0

        for tier in tiers {
            let status = try inspectTierStatus(
                tier: tier,
                options: dryOpts,
                nowSec: nowSec,
                effectiveBudgetBytes: effBudget,
                dropN1Grace: lowPressure,
                pidAlive: pidAlive
            )
            tierStatuses.append(status)
            totalBytes = totalBytes &+ status.totalBytes
            totalReclaimable = totalReclaimable &+ status.reclaimableBytes
        }

        let agentStatus = janitorStatus(env: env, homeDirectory: options.homeDirectory)
        return CacheStatusReport(
            tiers: tierStatuses,
            totalBytes: totalBytes,
            reclaimableBytes: totalReclaimable,
            configuredBudgetBytes: options.budgetBytes,
            effectiveBudgetBytes: effBudget,
            ttlDays: options.ttlDays,
            freeDiskBytes: freeBytes,
            lowDiskPressure: lowPressure,
            janitor: agentStatus
        )
    }

    // MARK: - Prune

    public static func prune(
        options: CacheJanitorOptions = CacheJanitorOptions(),
        env: HostEnvironment = HostEnvironment(),
        pidAlive: @Sendable (Int32) -> Bool = { CacheJanitor.defaultPidAlive($0) }
    ) throws -> CachePruneReport {
        try validateOptions(options)
        if options.background {
            enableBackgroundIOPriority()
        }
        let tiers = try resolveManagedTiers(options: options, env: env)
        let nowSec = options.nowEpochSeconds ?? currentEpochSeconds()
        let freeBytes = options.freeDiskBytesOverride ?? queryFreeDiskBytes(tiers: tiers)
        let (effBudget, lowPressure) = effectiveBudget(
            configuredBudgetBytes: options.budgetBytes,
            freeDiskBytes: freeBytes
        )

        var results: [CacheTierPruneResult] = []
        var totalBefore: UInt64 = 0
        var totalAfter: UInt64 = 0
        var totalReclaimed: UInt64 = 0
        var totalXlateDirs = 0
        var totalRadvDirs = 0
        var totalEvicted = 0
        var totalSkippedActive = 0
        var totalSkippedSymlinks = 0
        var anyLockBusy = false

        for tier in tiers {
            let res: CacheTierPruneResult
            if tier.kind == .sharedPipeCache {
                res = try pruneSharedPipeCacheTier(
                    tier: tier,
                    options: options,
                    nowSec: nowSec,
                    pidAlive: pidAlive
                )
            } else {
                res = try pruneDirectoryTier(
                    tier: tier,
                    options: options,
                    nowSec: nowSec,
                    effectiveBudgetBytes: effBudget,
                    dropN1Grace: lowPressure,
                    pidAlive: pidAlive
                )
            }
            results.append(res)
            totalBefore = totalBefore &+ res.bytesBefore
            totalAfter = totalAfter &+ res.bytesAfter
            totalReclaimed = totalReclaimed &+ res.bytesReclaimed
            totalXlateDirs += res.prunedXlateDirs
            totalRadvDirs += res.prunedRadvDirs
            totalEvicted += res.reapedTmpFiles + res.reapedLoadingSentinels + res.ttlEvictedFiles + res.lruEvictedFiles
            totalSkippedActive += res.skippedActiveFiles
            totalSkippedSymlinks += res.skippedSymlinks
            if res.lockBusy { anyLockBusy = true }
        }

        let verb = options.dryRun ? "Would reclaim" : "Reclaimed"
        let msg = "\(verb) \(formatByteCount(totalReclaimed)) across \(results.count) cache tier(s) "
            + "(retired xlate dirs: \(totalXlateDirs), retired radv dirs: \(totalRadvDirs), evicted files: \(totalEvicted))."

        return CachePruneReport(
            dryRun: options.dryRun,
            background: options.background,
            configuredBudgetBytes: options.budgetBytes,
            effectiveBudgetBytes: effBudget,
            ttlDays: options.ttlDays,
            freeDiskBytes: freeBytes,
            lowDiskPressure: lowPressure,
            tiers: results,
            totalBytesBefore: totalBefore,
            totalBytesAfter: totalAfter,
            totalBytesReclaimed: totalReclaimed,
            totalPrunedXlateDirs: totalXlateDirs,
            totalPrunedRadvDirs: totalRadvDirs,
            totalEvictedFiles: totalEvicted,
            totalSkippedActiveFiles: totalSkippedActive,
            totalSkippedSymlinks: totalSkippedSymlinks,
            anyLockBusy: anyLockBusy,
            message: msg
        )
    }

    // MARK: - Atomic Clear

    /// Clears managed caches using atomic rename to a sibling `.garnet-trash.<pid>.<ts>` before unlinking
    /// so running processes with mmap'd `radv-cache` files keep their open inodes and never receive SIGBUS.
    public static func clear(
        options: CacheJanitorOptions = CacheJanitorOptions(),
        env: HostEnvironment = HostEnvironment()
    ) throws -> CacheClearReport {
        try validateOptions(options)
        let tiers = try resolveManagedTiers(options: options, env: env)
        let nowSec = options.nowEpochSeconds ?? currentEpochSeconds()
        let pid = getpid()

        var results: [CacheTierClearResult] = []
        var totalFreed: UInt64 = 0
        var clearedCount = 0

        for tier in tiers {
            if tier.kind == .sharedPipeCache {
                let res = try clearSharedPipeCacheTier(tier: tier, pid: pid, nowSec: nowSec)
                results.append(res)
                totalFreed = totalFreed &+ res.bytesFreed
                if res.cleared { clearedCount += 1 }
            } else {
                let res = try clearDirectoryTierAtomically(tier: tier, pid: pid, nowSec: nowSec)
                results.append(res)
                totalFreed = totalFreed &+ res.bytesFreed
                if res.cleared { clearedCount += 1 }
            }
        }

        let msg = clearedCount > 0
            ? "Atomically cleared \(clearedCount) cache tier(s), freeing \(formatByteCount(totalFreed))."
            : "No active cache files needed clearing."

        return CacheClearReport(
            tiers: results,
            totalBytesFreed: totalFreed,
            clearedTierCount: clearedCount,
            message: msg
        )
    }

    // MARK: - 24h Background LaunchAgent Management (Zero Sudo)

    public static func defaultLaunchAgentURL(
        homeDirectory: String? = nil,
        env: HostEnvironment = HostEnvironment()
    ) -> URL {
        let home = resolveUserHomePath(override: homeDirectory, env: env)
        return URL(fileURLWithPath: home).appendingPathComponent(GarnetPaths.userCacheJanitorAgentRelPath)
    }

    public static func defaultCLIPath(env: HostEnvironment = HostEnvironment()) -> String {
        let fm = FileManager.default
        let selfContained = env.url(forSystemPath: GarnetPaths.selfContainedCLIPath).path
        if fm.isExecutableFile(atPath: selfContained) {
            return GarnetPaths.selfContainedCLIPath
        }
        let appBundled = "\(GarnetPaths.appInstallPath)/Contents/Resources/garnetctl"
        if fm.isExecutableFile(atPath: env.url(forSystemPath: appBundled).path) {
            return appBundled
        }
        return GarnetPaths.selfContainedCLIPath
    }

    public static func generateLaunchAgentPlist(cliPath: String = GarnetPaths.selfContainedCLIPath) throws -> Data {
        guard let normCLI = normalizeAbsolutePath(cliPath) else {
            throw CacheJanitorError.invalidArgument("CLI path for LaunchAgent must be an absolute path: \(cliPath)")
        }
        let dict: [String: Any] = [
            "Label": GarnetPaths.cacheJanitorAgentLabel,
            "ProgramArguments": [normCLI, "cache", "prune", "--background"],
            "StartInterval": janitorStartIntervalSeconds,
            "ProcessType": "Background",
            "LowPriorityIO": true,
            "RunAtLoad": false,
            "LimitLoadToSessionType": "Aqua"
        ]
        return try PropertyListSerialization.data(fromPropertyList: dict, format: .xml, options: 0)
    }

    public static func janitorStatus(
        env: HostEnvironment = HostEnvironment(),
        homeDirectory: String? = nil
    ) -> CacheJanitorAgentStatus {
        let plistURL = defaultLaunchAgentURL(homeDirectory: homeDirectory, env: env)
        let label = GarnetPaths.cacheJanitorAgentLabel
        let uid = env.effectiveUID

        var isSym = false
        var installed = false
        var interval: Int?
        var procType: String?
        var lowIO: Bool?
        var runAtLoad: Bool?
        var progArgs: [String] = []

        if let st = lstatPath(plistURL.path) {
            if isSymlink(st) {
                isSym = true
            } else if isRegularFile(st) {
                installed = true
                if let data = readFileNoFollow(atPath: plistURL.path, maxBytes: 65_536),
                   let plist = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any] {
                    interval = plist["StartInterval"] as? Int
                    procType = plist["ProcessType"] as? String
                    lowIO = plist["LowPriorityIO"] as? Bool
                    runAtLoad = plist["RunAtLoad"] as? Bool
                    progArgs = plist["ProgramArguments"] as? [String] ?? []
                }
            }
        }

        let loaded: Bool
        if installed && !isSym {
            let res = env.runner.run("/bin/launchctl", ["print", "gui/\(uid)/\(label)"])
            loaded = (res.exitCode == 0)
        } else {
            loaded = false
        }

        return CacheJanitorAgentStatus(
            label: label,
            plistPath: plistURL.path,
            installed: installed,
            loaded: loaded,
            isSymlink: isSym,
            startIntervalSeconds: interval,
            processType: procType,
            lowPriorityIO: lowIO,
            runAtLoad: runAtLoad,
            programArguments: progArgs
        )
    }

    @discardableResult
    public static func installLaunchAgent(
        cliPath: String? = nil,
        env: HostEnvironment = HostEnvironment(),
        homeDirectory: String? = nil
    ) throws -> CacheJanitorAgentActionResult {
        let plistURL = defaultLaunchAgentURL(homeDirectory: homeDirectory, env: env)
        if isForbiddenTCCContainerPath(plistURL.path) {
            throw CacheJanitorError.forbiddenContainerPath(plistURL.path)
        }
        let dirURL = plistURL.deletingLastPathComponent()
        try ensureSafeDirectory(atPath: dirURL.path)
        if let st = lstatPath(plistURL.path), isSymlink(st) {
            throw CacheJanitorError.symlinkRefused(plistURL.path)
        }

        let resolvedCLI = cliPath ?? defaultCLIPath(env: env)
        let data = try generateLaunchAgentPlist(cliPath: resolvedCLI)
        try writeFileAtomicallyNoFollow(data, to: plistURL, mode: 0o644)

        let uid = env.effectiveUID
        let label = GarnetPaths.cacheJanitorAgentLabel
        _ = env.runner.run("/bin/launchctl", ["bootout", "gui/\(uid)/\(label)"])
        let bootRes = env.runner.run("/bin/launchctl", ["bootstrap", "gui/\(uid)", plistURL.path])
        if bootRes.exitCode != 0 && env.sysRoot.path == "/" {
            // If launchd already has the service enabled or bootstrap fails, still surface status clearly.
            let st = janitorStatus(env: env, homeDirectory: homeDirectory)
            if !st.loaded {
                throw CacheJanitorError.commandFailed(
                    "launchctl bootstrap failed (exit \(bootRes.exitCode)): \(bootRes.stderr.trimmingCharacters(in: .whitespacesAndNewlines))"
                )
            }
        }

        let status = janitorStatus(env: env, homeDirectory: homeDirectory)
        return CacheJanitorAgentActionResult(
            installed: true,
            status: status,
            message: "Installed 24h background cache janitor LaunchAgent at \(plistURL.path)."
        )
    }

    @discardableResult
    public static func uninstallLaunchAgent(
        env: HostEnvironment = HostEnvironment(),
        homeDirectory: String? = nil
    ) throws -> CacheJanitorAgentActionResult {
        let plistURL = defaultLaunchAgentURL(homeDirectory: homeDirectory, env: env)
        if isForbiddenTCCContainerPath(plistURL.path) {
            throw CacheJanitorError.forbiddenContainerPath(plistURL.path)
        }
        let uid = env.effectiveUID
        let label = GarnetPaths.cacheJanitorAgentLabel
        _ = env.runner.run("/bin/launchctl", ["bootout", "gui/\(uid)/\(label)"])

        if let st = lstatPath(plistURL.path) {
            if isSymlink(st) {
                throw CacheJanitorError.symlinkRefused(plistURL.path)
            }
            if unlink(plistURL.path) != 0 && errno != ENOENT {
                throw CacheJanitorError.fileError("Cannot remove \(plistURL.path): \(posixMessage(errno))")
            }
        }

        let status = janitorStatus(env: env, homeDirectory: homeDirectory)
        return CacheJanitorAgentActionResult(
            installed: false,
            status: status,
            message: "Uninstalled 24h background cache janitor LaunchAgent (\(plistURL.path))."
        )
    }

    // MARK: - KeyMeta Helpers

    public static func readKeyMeta(inKeyDir dirPath: String) -> CacheKeyMeta? {
        let metaPath = dirPath + "/.keymeta"
        guard let data = readFileNoFollow(atPath: metaPath, maxBytes: maxKeyMetaBytes),
              let text = String(data: data, encoding: .utf8) else {
            return nil
        }
        var xlUUID = ""
        var osVer = ""
        for rawLine in text.split(separator: "\n", omittingEmptySubsequences: false) {
            let line = rawLine.trimmingCharacters(in: CharacterSet(charactersIn: "\r"))
            if line.hasPrefix("xl_uuid=") {
                xlUUID = String(line.dropFirst("xl_uuid=".count))
            } else if line.hasPrefix("os_ver=") {
                osVer = String(line.dropFirst("os_ver=".count))
            }
        }
        guard !xlUUID.isEmpty else { return nil }
        return CacheKeyMeta(xlUUID: xlUUID, osVersion: osVer)
    }

    // MARK: - Internal Tier Status & Pruning

    private struct CandidateFile {
        let path: String
        let name: String
        let size: UInt64
        let mtime: UInt64
        let isTmp: Bool
        let isLoadingSentinel: Bool
    }

    private struct XlateDirEntry {
        let name: String
        let path: String
        let genID: String
        let hasMeta: Bool
        let mtime: UInt64
    }

    private struct RadvDirEntry {
        let name: String
        let path: String
        let mtime: UInt64
    }

    private static func inspectTierStatus(
        tier: ManagedTier,
        options: CacheJanitorOptions,
        nowSec: UInt64,
        effectiveBudgetBytes: UInt64,
        dropN1Grace: Bool,
        pidAlive: @Sendable (Int32) -> Bool
    ) throws -> CacheTierStatus {
        guard let rootSt = lstatPath(tier.path) else {
            return CacheTierStatus(
                kind: tier.kind, label: tier.label, path: tier.path,
                exists: false, isSymlink: false, totalBytes: 0, reclaimableBytes: 0,
                fileCount: 0, xlateGenerationCount: 0, radvGenerationCount: 0,
                xlateBytes: 0, mslBytes: 0, pipecacheBytes: 0, radvBytes: 0,
                otherBytes: 0, skippedSymlinks: 0
            )
        }
        if isSymlink(rootSt) {
            return CacheTierStatus(
                kind: tier.kind, label: tier.label, path: tier.path,
                exists: true, isSymlink: true, totalBytes: 0, reclaimableBytes: 0,
                fileCount: 0, xlateGenerationCount: 0, radvGenerationCount: 0,
                xlateBytes: 0, mslBytes: 0, pipecacheBytes: 0, radvBytes: 0,
                otherBytes: 0, skippedSymlinks: 1
            )
        }
        guard isDirectory(rootSt) else {
            return CacheTierStatus(
                kind: tier.kind, label: tier.label, path: tier.path,
                exists: true, isSymlink: false, totalBytes: 0, reclaimableBytes: 0,
                fileCount: 0, xlateGenerationCount: 0, radvGenerationCount: 0,
                xlateBytes: 0, mslBytes: 0, pipecacheBytes: 0, radvBytes: 0,
                otherBytes: 0, skippedSymlinks: 0
            )
        }

        if tier.kind == .sharedPipeCache {
            var totalBytes: UInt64 = 0
            var fileCount = 0
            var skippedSym = 0
            for name in listDirectoryNoFollow(atPath: tier.path) ?? [] where isSharedPipeCacheName(name) {
                let child = tier.path + "/" + name
                guard let st = lstatPath(child) else { continue }
                if isSymlink(st) {
                    skippedSym += 1
                    continue
                }
                if isRegularFile(st) {
                    totalBytes = totalBytes &+ fileSize(st)
                    fileCount += 1
                }
            }
            let dryRes = try pruneSharedPipeCacheTier(tier: tier, options: options, nowSec: nowSec, pidAlive: pidAlive)
            return CacheTierStatus(
                kind: tier.kind, label: tier.label, path: tier.path,
                exists: true, isSymlink: false, totalBytes: totalBytes,
                reclaimableBytes: dryRes.bytesReclaimed, fileCount: fileCount,
                xlateGenerationCount: 0, radvGenerationCount: 0,
                xlateBytes: 0, mslBytes: 0, pipecacheBytes: totalBytes,
                radvBytes: 0, otherBytes: 0, skippedSymlinks: skippedSym
            )
        }

        var xlateBytes: UInt64 = 0
        var mslBytes: UInt64 = 0
        var pipecacheBytes: UInt64 = 0
        var radvBytes: UInt64 = 0
        var otherBytes: UInt64 = 0
        var fileCount = 0
        var skippedSym = 0
        var xlateGens: Set<String> = []
        var radvGenCount = 0

        for topName in listDirectoryNoFollow(atPath: tier.path) ?? [] {
            if topName == ".trim.lock" || topName == ".metadata_never_index" {
                continue
            }
            let topPath = tier.path + "/" + topName
            guard let st = lstatPath(topPath) else { continue }
            if isSymlink(st) {
                skippedSym += 1
                continue
            }
            let (b, fc, sym) = measureTreeNoFollow(atPath: topPath)
            fileCount += fc
            skippedSym += sym
            switch topName {
            case "xlate-v4":
                xlateBytes = xlateBytes &+ b
                if isDirectory(st) {
                    for subName in listDirectoryNoFollow(atPath: topPath) ?? [] where !subName.hasPrefix(".") {
                        let subPath = topPath + "/" + subName
                        if let subSt = lstatPath(subPath), isDirectory(subSt) {
                            if let meta = readKeyMeta(inKeyDir: subPath) {
                                xlateGens.insert(meta.generationID)
                            } else {
                                xlateGens.insert("legacy|\(subName)")
                            }
                        }
                    }
                }
            case "msl-cache":
                mslBytes = mslBytes &+ b
            case "pipecache", "grba-v3", "grba-v4":
                pipecacheBytes = pipecacheBytes &+ b
            case "radv-cache":
                radvBytes = radvBytes &+ b
                if isDirectory(st) {
                    for subName in listDirectoryNoFollow(atPath: topPath) ?? [] where !subName.hasPrefix(".") {
                        let subPath = topPath + "/" + subName
                        if let subSt = lstatPath(subPath), isDirectory(subSt) {
                            radvGenCount += 1
                        }
                    }
                }
            default:
                otherBytes = otherBytes &+ b
            }
        }

        let totalBytes = xlateBytes &+ mslBytes &+ pipecacheBytes &+ radvBytes &+ otherBytes
        let dryRes = try pruneDirectoryTier(
            tier: tier,
            options: options,
            nowSec: nowSec,
            effectiveBudgetBytes: effectiveBudgetBytes,
            dropN1Grace: dropN1Grace,
            pidAlive: pidAlive
        )
        return CacheTierStatus(
            kind: tier.kind, label: tier.label, path: tier.path,
            exists: true, isSymlink: false, totalBytes: totalBytes,
            reclaimableBytes: dryRes.bytesReclaimed, fileCount: fileCount,
            xlateGenerationCount: xlateGens.count, radvGenerationCount: radvGenCount,
            xlateBytes: xlateBytes, mslBytes: mslBytes, pipecacheBytes: pipecacheBytes,
            radvBytes: radvBytes, otherBytes: otherBytes, skippedSymlinks: skippedSym
        )
    }

    private static func pruneDirectoryTier(
        tier: ManagedTier,
        options: CacheJanitorOptions,
        nowSec: UInt64,
        effectiveBudgetBytes: UInt64,
        dropN1Grace: Bool,
        pidAlive: @Sendable (Int32) -> Bool
    ) throws -> CacheTierPruneResult {
        guard let rootSt = lstatPath(tier.path) else {
            return emptyPruneResult(tier: tier, exists: false, lockBusy: false)
        }
        if isSymlink(rootSt) {
            throw CacheJanitorError.symlinkRefused(tier.path)
        }
        guard isDirectory(rootSt) else {
            return emptyPruneResult(tier: tier, exists: true, lockBusy: false)
        }

        // Respect cross-process .trim.lock via flock(LOCK_EX | LOCK_NB).
        let lockPath = tier.path + "/.trim.lock"
        var lockFd: Int32 = -1
        if options.dryRun {
            if let lst = lstatPath(lockPath) {
                if isSymlink(lst) {
                    throw CacheJanitorError.symlinkRefused(lockPath)
                }
                let fd = open(lockPath, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)
                if fd >= 0 {
                    if flock(fd, LOCK_EX | LOCK_NB) != 0 {
                        close(fd)
                        return emptyPruneResult(tier: tier, exists: true, lockBusy: true)
                    }
                    _ = flock(fd, LOCK_UN)
                    close(fd)
                }
            }
        } else {
            lockFd = open(lockPath, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, mode_t(0o600))
            if lockFd < 0 {
                let err = errno
                if err == ELOOP {
                    throw CacheJanitorError.symlinkRefused(lockPath)
                }
                throw CacheJanitorError.fileError("Cannot open trim lock \(lockPath): \(posixMessage(err))")
            }
            if flock(lockFd, LOCK_EX | LOCK_NB) != 0 {
                close(lockFd)
                return emptyPruneResult(tier: tier, exists: true, lockBusy: true)
            }
        }
        defer {
            if lockFd >= 0 {
                _ = flock(lockFd, LOCK_UN)
                close(lockFd)
            }
        }

        let (bytesBefore, _, _) = measureTreeNoFollow(atPath: tier.path)
        var bytesReclaimed: UInt64 = 0
        var prunedXlateDirs = 0
        var prunedRadvDirs = 0
        var reapedTmp = 0
        var reapedLoading = 0
        var ttlEvicted = 0
        var lruEvicted = 0
        var skippedActive = 0
        var skippedSymlinks = 0

        // Pass A: UUID-aware xlate-v4 generation pruning (preserve sibling profileFp dirs, 7d N-1 grace, immediate N-2).
        var dryRemovedDirPaths: Set<String> = []
        let xlateParent = tier.path + "/xlate-v4"
        if let xst = lstatPath(xlateParent) {
            if isSymlink(xst) {
                skippedSymlinks += 1
            } else if isDirectory(xst) {
                let xRes = pruneXlateGenerations(
                    xlateParent: xlateParent,
                    options: options,
                    nowSec: nowSec,
                    dropN1Grace: dropN1Grace
                )
                prunedXlateDirs += xRes.prunedDirs
                bytesReclaimed = bytesReclaimed &+ xRes.bytesReclaimed
                skippedSymlinks += xRes.skippedSymlinks
                dryRemovedDirPaths.formUnion(xRes.removedPaths)
            }
        }

        // Pass B: Whole-directory radv-cache/<radvUuid8> generation pruning (never delete individual files inside active dir).
        let radvParent = tier.path + "/radv-cache"
        if let rst = lstatPath(radvParent) {
            if isSymlink(rst) {
                skippedSymlinks += 1
            } else if isDirectory(rst) {
                let rRes = pruneRadvGenerations(
                    radvParent: radvParent,
                    options: options,
                    nowSec: nowSec,
                    dropN1Grace: dropN1Grace
                )
                prunedRadvDirs += rRes.prunedDirs
                bytesReclaimed = bytesReclaimed &+ rRes.bytesReclaimed
                skippedSymlinks += rRes.skippedSymlinks
                dryRemovedDirPaths.formUnion(rRes.removedPaths)
            }
        }

        // Pass C: Collect non-radv-cache regular files for tmp/loading reap, TTL eviction, and mtime LRU.
        var files: [CandidateFile] = []
        collectPrunableFiles(
            inDir: tier.path,
            skipDirPrefixes: [radvParent] + Array(dryRemovedDirPaths),
            outFiles: &files,
            skippedSymlinks: &skippedSymlinks
        )

        var managedTotal: UInt64 = 0
        for f in files { managedTotal = managedTotal &+ f.size }

        let ttlSec: UInt64 = options.ttlDays > 0 ? UInt64(options.ttlDays) * 86_400 : 0
        var lruCandidates: [CandidateFile] = []

        for f in files {
            let age: UInt64 = nowSec >= f.mtime ? (nowSec - f.mtime) : 0
            if f.isLoadingSentinel {
                if let deadPID = parseLoadingSentinelPID(name: f.name), !pidAlive(deadPID) {
                    if options.dryRun || unlink(f.path) == 0 {
                        reapedLoading += 1
                        bytesReclaimed = bytesReclaimed &+ f.size
                        managedTotal = managedTotal >= f.size ? (managedTotal - f.size) : 0
                    }
                }
                continue
            }
            if f.isTmp {
                if age > tmpReapSeconds {
                    if options.dryRun || unlink(f.path) == 0 {
                        reapedTmp += 1
                        bytesReclaimed = bytesReclaimed &+ f.size
                        managedTotal = managedTotal >= f.size ? (managedTotal - f.size) : 0
                    }
                }
                continue
            }
            if age < activeSkipSeconds {
                skippedActive += 1
                continue
            }
            if ttlSec > 0 && age > ttlSec {
                if options.dryRun || unlink(f.path) == 0 {
                    ttlEvicted += 1
                    bytesReclaimed = bytesReclaimed &+ f.size
                    managedTotal = managedTotal >= f.size ? (managedTotal - f.size) : 0
                    continue
                }
            }
            lruCandidates.append(f)
        }

        // Pass D: 90% -> 70% hysteresis LRU based on mtime (APFS-safe).
        let highWater = (effectiveBudgetBytes / 10) * 9
        let lowWater = (effectiveBudgetBytes / 10) * 7
        if effectiveBudgetBytes > 0 && managedTotal > highWater && !lruCandidates.isEmpty {
            lruCandidates.sort { lhs, rhs in
                if lhs.mtime != rhs.mtime { return lhs.mtime < rhs.mtime }
                return lhs.path < rhs.path
            }
            for f in lruCandidates where managedTotal > lowWater {
                if options.dryRun || unlink(f.path) == 0 {
                    lruEvicted += 1
                    bytesReclaimed = bytesReclaimed &+ f.size
                    managedTotal = managedTotal >= f.size ? (managedTotal - f.size) : 0
                }
            }
        }

        // Best-effort cleanup of stale sibling .garnet-trash.* left by interrupted clears (> 1h old).
        if !options.dryRun {
            reapStaleSiblingTrash(forTierPath: tier.path, nowSec: nowSec)
        }

        let bytesAfter: UInt64
        if options.dryRun {
            bytesAfter = bytesBefore >= bytesReclaimed ? (bytesBefore - bytesReclaimed) : 0
        } else {
            let (measured, _, _) = measureTreeNoFollow(atPath: tier.path)
            bytesAfter = measured
        }

        return CacheTierPruneResult(
            kind: tier.kind,
            label: tier.label,
            path: tier.path,
            exists: true,
            lockBusy: false,
            bytesBefore: bytesBefore,
            bytesAfter: bytesAfter,
            bytesReclaimed: bytesReclaimed,
            prunedXlateDirs: prunedXlateDirs,
            prunedRadvDirs: prunedRadvDirs,
            reapedTmpFiles: reapedTmp,
            reapedLoadingSentinels: reapedLoading,
            ttlEvictedFiles: ttlEvicted,
            lruEvictedFiles: lruEvicted,
            skippedActiveFiles: skippedActive,
            skippedSymlinks: skippedSymlinks
        )
    }

    private static func pruneXlateGenerations(
        xlateParent: String,
        options: CacheJanitorOptions,
        nowSec: UInt64,
        dropN1Grace: Bool
    ) -> (prunedDirs: Int, bytesReclaimed: UInt64, skippedSymlinks: Int, removedPaths: [String]) {
        var entries: [XlateDirEntry] = []
        var skippedSym = 0

        for name in listDirectoryNoFollow(atPath: xlateParent) ?? [] {
            if name.hasPrefix(".") { continue }
            let sub = xlateParent + "/" + name
            guard let st = lstatPath(sub) else { continue }
            if isSymlink(st) {
                skippedSym += 1
                continue
            }
            guard isDirectory(st) else { continue }
            if let meta = readKeyMeta(inKeyDir: sub) {
                entries.append(XlateDirEntry(
                    name: name, path: sub, genID: meta.generationID,
                    hasMeta: true, mtime: mtimeSeconds(st)
                ))
            } else {
                entries.append(XlateDirEntry(
                    name: name, path: sub, genID: "legacy|\(name)",
                    hasMeta: false, mtime: mtimeSeconds(st)
                ))
            }
        }

        guard !entries.isEmpty else {
            return (0, 0, skippedSym, [])
        }

        // Group sibling profileFp dirs by (xl_uuid, os_ver) generation.
        var groups: [String: (maxMtime: UInt64, dirs: [XlateDirEntry])] = [:]
        for e in entries {
            if var existing = groups[e.genID] {
                existing.maxMtime = Swift.max(existing.maxMtime, e.mtime)
                existing.dirs.append(e)
                groups[e.genID] = existing
            } else {
                groups[e.genID] = (e.mtime, [e])
            }
        }

        let explicitActiveGenID: String?
        if let xl = options.activeXlateUUID, !xl.isEmpty, let ov = options.activeOSVersion {
            explicitActiveGenID = "\(xl)|\(ov)"
        } else {
            explicitActiveGenID = nil
        }

        // Sort generations newest first.
        let sortedGenIDs = groups.keys.sorted { lhs, rhs in
            let lm = groups[lhs]!.maxMtime
            let rm = groups[rhs]!.maxMtime
            if lm != rm { return lm > rm }
            return lhs < rhs
        }

        let activeGenID: String
        if let explicit = explicitActiveGenID {
            activeGenID = explicit
        } else if let activeKey = options.activeXlateKey,
                  let match = entries.first(where: { $0.name == activeKey }) {
            activeGenID = match.genID
        } else {
            activeGenID = sortedGenIDs[0]
        }

        var retiredGenIDs: [String] = []
        for genID in sortedGenIDs {
            if genID == activeGenID { continue }
            if let activeKey = options.activeXlateKey,
               groups[genID]!.dirs.contains(where: { $0.name == activeKey }) {
                continue
            }
            retiredGenIDs.append(genID)
        }

        var prunedDirs = 0
        var reclaimed: UInt64 = 0
        var removedPaths: [String] = []

        for (idx, genID) in retiredGenIDs.enumerated() {
            let grp = groups[genID]!
            let age: UInt64 = nowSec >= grp.maxMtime ? (nowSec - grp.maxMtime) : 0
            // Keep N-1 (most recent retired generation) for 7 days unless free space < 4 GiB.
            let keepN1 = (idx == 0) && !dropN1Grace && (age <= n1GraceSeconds)
            if keepN1 { continue }

            for d in grp.dirs {
                let (b, _, sym) = measureTreeNoFollow(atPath: d.path)
                skippedSym += sym
                if !options.dryRun {
                    removeTreeNoSymlinks(atPath: d.path, unlinkSymlinks: false)
                }
                prunedDirs += 1
                reclaimed = reclaimed &+ b
                removedPaths.append(d.path)
            }
        }

        return (prunedDirs, reclaimed, skippedSym, removedPaths)
    }

    private static func pruneRadvGenerations(
        radvParent: String,
        options: CacheJanitorOptions,
        nowSec: UInt64,
        dropN1Grace: Bool
    ) -> (prunedDirs: Int, bytesReclaimed: UInt64, skippedSymlinks: Int, removedPaths: [String]) {
        var entries: [RadvDirEntry] = []
        var skippedSym = 0

        for name in listDirectoryNoFollow(atPath: radvParent) ?? [] {
            if name.hasPrefix(".") { continue }
            let sub = radvParent + "/" + name
            guard let st = lstatPath(sub) else { continue }
            if isSymlink(st) {
                skippedSym += 1
                continue
            }
            guard isDirectory(st) else { continue }
            entries.append(RadvDirEntry(name: name, path: sub, mtime: mtimeSeconds(st)))
        }

        guard !entries.isEmpty else {
            return (0, 0, skippedSym, [])
        }

        entries.sort { lhs, rhs in
            if lhs.mtime != rhs.mtime { return lhs.mtime > rhs.mtime }
            return lhs.name < rhs.name
        }

        let activeName: String
        if let explicit = options.activeRadvUUID8, !explicit.isEmpty {
            activeName = explicit
        } else {
            activeName = entries[0].name
        }

        let retired = entries.filter { $0.name != activeName }
        var prunedDirs = 0
        var reclaimed: UInt64 = 0
        var removedPaths: [String] = []

        for (idx, entry) in retired.enumerated() {
            let age: UInt64 = nowSec >= entry.mtime ? (nowSec - entry.mtime) : 0
            let keepN1 = (idx == 0) && !dropN1Grace && (age <= n1GraceSeconds)
            if keepN1 { continue }

            let (b, _, sym) = measureTreeNoFollow(atPath: entry.path)
            skippedSym += sym
            if !options.dryRun {
                removeTreeNoSymlinks(atPath: entry.path, unlinkSymlinks: false)
            }
            prunedDirs += 1
            reclaimed = reclaimed &+ b
            removedPaths.append(entry.path)
        }

        return (prunedDirs, reclaimed, skippedSym, removedPaths)
    }

    private static func pruneSharedPipeCacheTier(
        tier: ManagedTier,
        options: CacheJanitorOptions,
        nowSec: UInt64,
        pidAlive: @Sendable (Int32) -> Bool
    ) throws -> CacheTierPruneResult {
        guard let rootSt = lstatPath(tier.path) else {
            return emptyPruneResult(tier: tier, exists: false, lockBusy: false)
        }
        if isSymlink(rootSt) {
            throw CacheJanitorError.symlinkRefused(tier.path)
        }
        guard isDirectory(rootSt) else {
            return emptyPruneResult(tier: tier, exists: true, lockBusy: false)
        }

        let ttlSec: UInt64 = options.ttlDays > 0 ? UInt64(options.ttlDays) * 86_400 : 0
        var bytesBefore: UInt64 = 0
        var bytesReclaimed: UInt64 = 0
        var reapedTmp = 0
        var reapedLoading = 0
        var ttlEvicted = 0
        var skippedActive = 0
        var skippedSym = 0

        for name in listDirectoryNoFollow(atPath: tier.path) ?? [] where isSharedPipeCacheName(name) {
            let child = tier.path + "/" + name
            guard let st = lstatPath(child) else { continue }
            if isSymlink(st) {
                skippedSym += 1
                continue
            }
            guard isRegularFile(st) else { continue }
            let sz = fileSize(st)
            let mt = mtimeSeconds(st)
            bytesBefore = bytesBefore &+ sz
            let age: UInt64 = nowSec >= mt ? (nowSec - mt) : 0

            if let deadPID = parseLoadingSentinelPID(name: name) {
                if !pidAlive(deadPID) {
                    if options.dryRun || unlink(child) == 0 {
                        reapedLoading += 1
                        bytesReclaimed = bytesReclaimed &+ sz
                    }
                }
                continue
            }
            if name.contains(".tmp") {
                if age > tmpReapSeconds {
                    if options.dryRun || unlink(child) == 0 {
                        reapedTmp += 1
                        bytesReclaimed = bytesReclaimed &+ sz
                    }
                }
                continue
            }
            if age < activeSkipSeconds {
                skippedActive += 1
                continue
            }
            if ttlSec > 0 && age > ttlSec {
                if options.dryRun {
                    if access(child, W_OK) == 0 {
                        ttlEvicted += 1
                        bytesReclaimed = bytesReclaimed &+ sz
                    }
                } else if unlink(child) == 0 {
                    ttlEvicted += 1
                    bytesReclaimed = bytesReclaimed &+ sz
                }
            }
        }

        let bytesAfter = bytesBefore >= bytesReclaimed ? (bytesBefore - bytesReclaimed) : 0
        return CacheTierPruneResult(
            kind: tier.kind,
            label: tier.label,
            path: tier.path,
            exists: true,
            lockBusy: false,
            bytesBefore: bytesBefore,
            bytesAfter: bytesAfter,
            bytesReclaimed: bytesReclaimed,
            prunedXlateDirs: 0,
            prunedRadvDirs: 0,
            reapedTmpFiles: reapedTmp,
            reapedLoadingSentinels: reapedLoading,
            ttlEvictedFiles: ttlEvicted,
            lruEvictedFiles: 0,
            skippedActiveFiles: skippedActive,
            skippedSymlinks: skippedSym
        )
    }

    private static func clearDirectoryTierAtomically(
        tier: ManagedTier,
        pid: pid_t,
        nowSec: UInt64
    ) throws -> CacheTierClearResult {
        guard let rootSt = lstatPath(tier.path) else {
            return CacheTierClearResult(
                kind: tier.kind, label: tier.label, path: tier.path,
                existed: false, cleared: false, bytesFreed: 0,
                atomicTrashPath: nil, skippedUnownedFiles: 0, skippedSymlinks: 0
            )
        }
        if isSymlink(rootSt) {
            throw CacheJanitorError.symlinkRefused(tier.path)
        }
        guard isDirectory(rootSt) else {
            throw CacheJanitorError.fileError("Expected cache directory at \(tier.path)")
        }

        let (bytesBefore, _, symCount) = measureTreeNoFollow(atPath: tier.path)
        let parentDir = URL(fileURLWithPath: tier.path).deletingLastPathComponent().path
        let trashPath = try allocateUniqueTrashPath(inParentDir: parentDir, pid: pid, nowSec: nowSec)

        if rename(tier.path, trashPath) != 0 {
            throw CacheJanitorError.fileError("Atomic rename \(tier.path) -> \(trashPath) failed: \(posixMessage(errno))")
        }

        // Remove staged trash tree without ever following symlinks (unlink removes only symlink entries).
        removeTreeNoSymlinks(atPath: trashPath, unlinkSymlinks: true)

        return CacheTierClearResult(
            kind: tier.kind,
            label: tier.label,
            path: tier.path,
            existed: true,
            cleared: true,
            bytesFreed: bytesBefore,
            atomicTrashPath: trashPath,
            skippedUnownedFiles: 0,
            skippedSymlinks: symCount
        )
    }

    private static func clearSharedPipeCacheTier(
        tier: ManagedTier,
        pid: pid_t,
        nowSec: UInt64
    ) throws -> CacheTierClearResult {
        guard let rootSt = lstatPath(tier.path) else {
            return CacheTierClearResult(
                kind: tier.kind, label: tier.label, path: tier.path,
                existed: false, cleared: false, bytesFreed: 0,
                atomicTrashPath: nil, skippedUnownedFiles: 0, skippedSymlinks: 0
            )
        }
        if isSymlink(rootSt) {
            throw CacheJanitorError.symlinkRefused(tier.path)
        }
        guard isDirectory(rootSt) else {
            return CacheTierClearResult(
                kind: tier.kind, label: tier.label, path: tier.path,
                existed: true, cleared: false, bytesFreed: 0,
                atomicTrashPath: nil, skippedUnownedFiles: 0, skippedSymlinks: 0
            )
        }

        var existed = false
        var clearedAny = false
        var bytesFreed: UInt64 = 0
        var lastTrash: String?
        var skippedUnowned = 0
        var skippedSym = 0

        for name in listDirectoryNoFollow(atPath: tier.path) ?? [] where isSharedPipeCacheName(name) {
            let child = tier.path + "/" + name
            guard let st = lstatPath(child) else { continue }
            if isSymlink(st) {
                skippedSym += 1
                continue
            }
            guard isRegularFile(st) else { continue }
            existed = true
            let sz = fileSize(st)
            let trashPath = try allocateUniqueTrashPath(inParentDir: tier.path, pid: pid, nowSec: nowSec)
            if rename(child, trashPath) == 0 {
                _ = unlink(trashPath)
                bytesFreed = bytesFreed &+ sz
                clearedAny = true
                lastTrash = trashPath
            } else {
                let err = errno
                if err == EACCES || err == EPERM {
                    skippedUnowned += 1
                } else if err != ENOENT {
                    throw CacheJanitorError.fileError("Atomic clear failed for \(child): \(posixMessage(err))")
                }
            }
        }

        return CacheTierClearResult(
            kind: tier.kind,
            label: tier.label,
            path: tier.path,
            existed: existed,
            cleared: clearedAny,
            bytesFreed: bytesFreed,
            atomicTrashPath: lastTrash,
            skippedUnownedFiles: skippedUnowned,
            skippedSymlinks: skippedSym
        )
    }

    // MARK: - Low-Level POSIX & Filesystem Helpers

    private static func validateOptions(_ options: CacheJanitorOptions) throws {
        if options.budgetBytes == 0 {
            throw CacheJanitorError.invalidArgument("Budget must be greater than 0 bytes")
        }
        if options.ttlDays < 0 {
            throw CacheJanitorError.invalidArgument("TTL days must be non-negative")
        }
    }

    private static func emptyPruneResult(tier: ManagedTier, exists: Bool, lockBusy: Bool) -> CacheTierPruneResult {
        CacheTierPruneResult(
            kind: tier.kind, label: tier.label, path: tier.path,
            exists: exists, lockBusy: lockBusy,
            bytesBefore: 0, bytesAfter: 0, bytesReclaimed: 0,
            prunedXlateDirs: 0, prunedRadvDirs: 0, reapedTmpFiles: 0,
            reapedLoadingSentinels: 0, ttlEvictedFiles: 0, lruEvictedFiles: 0,
            skippedActiveFiles: 0, skippedSymlinks: 0
        )
    }

    private static func isSharedPipeCacheName(_ name: String) -> Bool {
        name == GarnetPaths.sharedPipeCachePrefix
            || name.hasPrefix(GarnetPaths.sharedPipeCachePrefix + ".")
    }

    private static func parseLoadingSentinelPID(name: String) -> Int32? {
        guard let range = name.range(of: ".loading.", options: .backwards) else {
            return nil
        }
        let pidPart = String(name[range.upperBound...])
        guard !pidPart.isEmpty, pidPart.allSatisfy({ $0.isASCII && $0.isNumber }),
              let pid = Int32(pidPart), pid > 0 else {
            return nil
        }
        return pid
    }

    public static func defaultPidAlive(_ pid: Int32) -> Bool {
        guard pid > 0 else { return false }
        if kill(pid_t(pid), 0) == 0 { return true }
        return errno != ESRCH
    }

    private static func resolveUserHomePath(override: String?, env: HostEnvironment) -> String {
        if let override, !override.isEmpty, let norm = normalizeAbsolutePath(override) {
            return norm
        }
        if let candidate = env.candidateUserHomeURLs().first {
            return candidate.path
        }
        return NSHomeDirectory()
    }

    private static func normalizeAbsolutePath(_ raw: String) -> String? {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard trimmed.hasPrefix("/"),
              !trimmed.contains("\0") else {
            return nil
        }
        let parts = trimmed.split(separator: "/", omittingEmptySubsequences: true)
        if parts.contains("..") {
            return nil
        }
        let norm = "/" + parts.joined(separator: "/")
        return norm
    }

    private static func currentEpochSeconds() -> UInt64 {
        let s = Date().timeIntervalSince1970
        return s > 0 ? UInt64(s) : 0
    }

    private static func queryFreeDiskBytes(tiers: [ManagedTier]) -> UInt64? {
        for tier in tiers {
            if let bytes = availableDiskBytes(forPathOrAncestor: tier.path) {
                return bytes
            }
        }
        return availableDiskBytes(forPathOrAncestor: "/")
    }

    private static func availableDiskBytes(forPathOrAncestor path: String) -> UInt64? {
        var cursor = URL(fileURLWithPath: path)
        for _ in 0..<16 {
            if let attrs = try? FileManager.default.attributesOfFileSystem(forPath: cursor.path),
               let freeNum = attrs[.systemFreeSize] as? NSNumber {
                return freeNum.uint64Value
            }
            let parent = cursor.deletingLastPathComponent()
            if parent.path == cursor.path { break }
            cursor = parent
        }
        return nil
    }

    private static func lstatPath(_ path: String) -> stat? {
        var st = stat()
        guard lstat(path, &st) == 0 else { return nil }
        return st
    }

    private static func isSymlink(_ st: stat) -> Bool {
        (st.st_mode & S_IFMT) == S_IFLNK
    }

    private static func isDirectory(_ st: stat) -> Bool {
        (st.st_mode & S_IFMT) == S_IFDIR
    }

    private static func isRegularFile(_ st: stat) -> Bool {
        (st.st_mode & S_IFMT) == S_IFREG
    }

    private static func fileSize(_ st: stat) -> UInt64 {
        st.st_size > 0 ? UInt64(st.st_size) : 0
    }

    private static func mtimeSeconds(_ st: stat) -> UInt64 {
        #if canImport(Darwin)
        let sec = st.st_mtimespec.tv_sec
        #elseif canImport(Glibc)
        let sec = st.st_mtim.tv_sec
        #else
        let sec = st.st_mtime
        #endif
        return sec > 0 ? UInt64(sec) : 0
    }

    private static func listDirectoryNoFollow(atPath path: String) -> [String]? {
        let fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
        guard fd >= 0 else { return nil }
        guard let dp = fdopendir(fd) else {
            close(fd)
            return nil
        }
        defer { closedir(dp) }
        var names: [String] = []
        while let ent = readdir(dp) {
            let cap = MemoryLayout.size(ofValue: ent.pointee.d_name)
            let name: String = withUnsafePointer(to: &ent.pointee.d_name) { ptr in
                ptr.withMemoryRebound(to: CChar.self, capacity: cap) { cstr in
                    String(cString: cstr)
                }
            }
            if name != "." && name != ".." {
                names.append(name)
            }
        }
        names.sort()
        return names
    }

    private static func readFileNoFollow(atPath path: String, maxBytes: Int) -> Data? {
        let fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)
        guard fd >= 0 else { return nil }
        defer { close(fd) }
        var st = stat()
        guard fstat(fd, &st) == 0, isRegularFile(st), st.st_size <= Int64(maxBytes) else {
            return nil
        }
        var data = Data()
        var buf = [UInt8](repeating: 0, count: 4096)
        while data.count < maxBytes {
            let toRead = Swift.min(buf.count, maxBytes - data.count)
            let n = read(fd, &buf, toRead)
            if n < 0 {
                if errno == EINTR { continue }
                return nil
            }
            if n == 0 { break }
            data.append(buf, count: n)
        }
        return data
    }

    private static func measureTreeNoFollow(atPath path: String) -> (bytes: UInt64, files: Int, symlinks: Int) {
        guard let st = lstatPath(path) else { return (0, 0, 0) }
        if isSymlink(st) { return (0, 0, 1) }
        if isRegularFile(st) { return (fileSize(st), 1, 0) }
        guard isDirectory(st) else { return (0, 0, 0) }

        var totalBytes: UInt64 = 0
        var totalFiles = 0
        var totalSym = 0
        for name in listDirectoryNoFollow(atPath: path) ?? [] {
            if name == ".trim.lock" || name == ".metadata_never_index" { continue }
            let child = path + "/" + name
            let (b, f, s) = measureTreeNoFollow(atPath: child)
            totalBytes = totalBytes &+ b
            totalFiles += f
            totalSym += s
        }
        return (totalBytes, totalFiles, totalSym)
    }

    private static func collectPrunableFiles(
        inDir dir: String,
        skipDirPrefixes: [String],
        outFiles: inout [CandidateFile],
        skippedSymlinks: inout Int
    ) {
        for prefix in skipDirPrefixes where !prefix.isEmpty {
            if dir == prefix || dir.hasPrefix(prefix + "/") {
                return
            }
        }
        for name in listDirectoryNoFollow(atPath: dir) ?? [] {
            if name == ".trim.lock" || name == ".metadata_never_index" || name == ".keymeta" {
                continue
            }
            if name.hasPrefix(trashPrefix) {
                continue
            }
            let child = dir + "/" + name
            guard let st = lstatPath(child) else { continue }
            if isSymlink(st) {
                skippedSymlinks += 1
                continue
            }
            if isDirectory(st) {
                collectPrunableFiles(
                    inDir: child,
                    skipDirPrefixes: skipDirPrefixes,
                    outFiles: &outFiles,
                    skippedSymlinks: &skippedSymlinks
                )
                continue
            }
            guard isRegularFile(st) else { continue }
            outFiles.append(CandidateFile(
                path: child,
                name: name,
                size: fileSize(st),
                mtime: mtimeSeconds(st),
                isTmp: name.contains(".tmp"),
                isLoadingSentinel: name.contains(".loading.")
            ))
        }
    }

    private static func removeTreeNoSymlinks(atPath path: String, unlinkSymlinks: Bool) {
        guard let st = lstatPath(path) else { return }
        if isSymlink(st) {
            if unlinkSymlinks {
                // POSIX unlink removes only the symlink entry itself without touching its target.
                _ = unlink(path)
            }
            return
        }
        if !isDirectory(st) {
            _ = unlink(path)
            return
        }
        for name in listDirectoryNoFollow(atPath: path) ?? [] {
            let child = path + "/" + name
            guard let cst = lstatPath(child) else { continue }
            if isSymlink(cst) {
                if unlinkSymlinks {
                    _ = unlink(child)
                }
                continue
            }
            if isDirectory(cst) {
                removeTreeNoSymlinks(atPath: child, unlinkSymlinks: unlinkSymlinks)
            } else {
                _ = unlink(child)
            }
        }
        _ = rmdir(path)
    }

    private static func allocateUniqueTrashPath(inParentDir parentDir: String, pid: pid_t, nowSec: UInt64) throws -> String {
        let base = "\(parentDir)/\(trashPrefix)\(pid).\(nowSec)"
        if lstatPath(base) == nil {
            return base
        }
        for seq in 1...1024 {
            let cand = "\(base).\(seq)"
            if lstatPath(cand) == nil {
                return cand
            }
        }
        throw CacheJanitorError.fileError("Unable to allocate unique sibling trash path in \(parentDir)")
    }

    private static func reapStaleSiblingTrash(forTierPath tierPath: String, nowSec: UInt64) {
        let parentDir = URL(fileURLWithPath: tierPath).deletingLastPathComponent().path
        for name in listDirectoryNoFollow(atPath: parentDir) ?? [] where name.hasPrefix(trashPrefix) {
            let child = parentDir + "/" + name
            guard let st = lstatPath(child), !isSymlink(st) else { continue }
            let mt = mtimeSeconds(st)
            let age: UInt64 = nowSec >= mt ? (nowSec - mt) : 0
            if age > tmpReapSeconds {
                removeTreeNoSymlinks(atPath: child, unlinkSymlinks: true)
            }
        }
    }

    private static func ensureSafeDirectory(atPath dirPath: String) throws {
        var missing: [String] = []
        var cursor = URL(fileURLWithPath: dirPath).standardizedFileURL

        while true {
            var st = stat()
            if lstat(cursor.path, &st) == 0 {
                if isSymlink(st) {
                    throw CacheJanitorError.symlinkRefused(cursor.path)
                }
                guard isDirectory(st) else {
                    throw CacheJanitorError.fileError("Path exists and is not a directory: \(cursor.path)")
                }
                break
            }
            let err = errno
            guard err == ENOENT else {
                throw CacheJanitorError.fileError("Cannot stat \(cursor.path): \(posixMessage(err))")
            }
            missing.append(cursor.path)
            let parent = cursor.deletingLastPathComponent()
            if parent.path == cursor.path {
                break
            }
            cursor = parent
        }

        for dir in missing.reversed() {
            if mkdir(dir, mode_t(0o755)) != 0 && errno != EEXIST {
                throw CacheJanitorError.fileError("Cannot create directory \(dir): \(posixMessage(errno))")
            }
            guard let st = lstatPath(dir), !isSymlink(st), isDirectory(st) else {
                throw CacheJanitorError.symlinkRefused(dir)
            }
        }
    }

    private static func writeFileAtomicallyNoFollow(_ data: Data, to url: URL, mode: mode_t) throws {
        let dirURL = url.deletingLastPathComponent()
        let tmpName = ".\(url.lastPathComponent).tmp.\(getpid()).\(UUID().uuidString.prefix(8))"
        let tmpURL = dirURL.appendingPathComponent(tmpName)
        let fd = open(tmpURL.path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode)
        if fd < 0 {
            let err = errno
            if err == ELOOP {
                throw CacheJanitorError.symlinkRefused(tmpURL.path)
            }
            throw CacheJanitorError.fileError("Cannot create temp file \(tmpURL.path): \(posixMessage(err))")
        }
        var fdOpen = true
        do {
            try data.withUnsafeBytes { rawBuf in
                guard let base = rawBuf.baseAddress else { return }
                var written = 0
                while written < rawBuf.count {
                    let n = write(fd, base.advanced(by: written), rawBuf.count - written)
                    if n < 0 {
                        if errno == EINTR { continue }
                        throw CacheJanitorError.fileError("Write failed for \(tmpURL.path): \(posixMessage(errno))")
                    }
                    written += n
                }
            }
            _ = fsync(fd)
            fdOpen = false
            if close(fd) != 0 {
                throw CacheJanitorError.fileError("Close failed for \(tmpURL.path): \(posixMessage(errno))")
            }
            if let st = lstatPath(url.path), isSymlink(st) {
                throw CacheJanitorError.symlinkRefused(url.path)
            }
            if rename(tmpURL.path, url.path) != 0 {
                let err = errno
                _ = unlink(tmpURL.path)
                throw CacheJanitorError.fileError("Atomic rename to \(url.path) failed: \(posixMessage(err))")
            }
        } catch {
            if fdOpen { _ = close(fd) }
            _ = unlink(tmpURL.path)
            throw error
        }
    }

    private static func posixMessage(_ code: Int32) -> String {
        if let cstr = strerror(code) {
            return String(cString: cstr)
        }
        return "errno \(code)"
    }
}
