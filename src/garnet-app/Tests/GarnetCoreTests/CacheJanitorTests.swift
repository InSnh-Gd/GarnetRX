// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import Foundation
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif
#if canImport(GarnetCore)
import GarnetCore
#endif

private final class CacheJanitorMockRunner: CommandRunning, @unchecked Sendable {
    var calls: [(exe: String, args: [String])] = []
    var loadedServices: Set<String> = []

    func run(_ executable: String, arguments: [String], environment: [String: String]? = nil) -> CommandResult {
        calls.append((executable, arguments))
        guard executable == "/bin/launchctl", let sub = arguments.first else {
            return CommandResult(exitCode: 0, stdout: "", stderr: "")
        }
        switch sub {
        case "bootstrap" where arguments.count >= 3:
            let domain = arguments[1]
            loadedServices.insert("\(domain)/\(GarnetPaths.cacheJanitorAgentLabel)")
            return CommandResult(exitCode: 0, stdout: "", stderr: "")
        case "bootout" where arguments.count >= 2:
            loadedServices.remove(arguments[1])
            return CommandResult(exitCode: 0, stdout: "", stderr: "")
        case "print" where arguments.count >= 2:
            if loadedServices.contains(arguments[1]) {
                return CommandResult(exitCode: 0, stdout: "state = waiting\n", stderr: "")
            }
            return CommandResult(exitCode: 113, stdout: "", stderr: "Could not find service")
        default:
            return CommandResult(exitCode: 0, stdout: "", stderr: "")
        }
    }
}

private func writeFileWithMtime(at path: String, byteCount: Int, mtimeEpoch: UInt64, byte: UInt8 = 0x5A) throws {
    let url = URL(fileURLWithPath: path)
    try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
    try Data(repeating: byte, count: byteCount).write(to: url)
    try FileManager.default.setAttributes(
        [.modificationDate: Date(timeIntervalSince1970: Double(mtimeEpoch))],
        ofItemAtPath: path
    )
}

private func writeKeyMeta(inDir dirPath: String, xlUUID: String, osVer: String) throws {
    try FileManager.default.createDirectory(atPath: dirPath, withIntermediateDirectories: true)
    let body = "xl_uuid=\(xlUUID)\nos_ver=\(osVer)\n"
    try Data(body.utf8).write(to: URL(fileURLWithPath: dirPath + "/.keymeta"))
}

private func setDirMtime(_ dirPath: String, mtimeEpoch: UInt64) throws {
    try FileManager.default.setAttributes(
        [.modificationDate: Date(timeIntervalSince1970: Double(mtimeEpoch))],
        ofItemAtPath: dirPath
    )
}

func runCacheJanitorTests(tempRoot: URL, check: (String, Bool) -> Void) throws {
    let fm = FileManager.default
    let workDir = tempRoot.appendingPathComponent("cache-janitor")
    try fm.createDirectory(at: workDir, withIntermediateDirectories: true)

    let nowSec: UInt64 = 1_800_000_000
    let freeOK: UInt64 = 20 * 1024 * 1024 * 1024
    let freeLow: UInt64 = 2 * 1024 * 1024 * 1024

    // 1. Hard TCC redline: never scan/stat ~/Library/Containers/* and fail closed if passed directly.
    let fakeHome = workDir.appendingPathComponent("home")
    let fakeDarwinCache = workDir.appendingPathComponent("darwin-cache")
    let fakeVarTmp = workDir.appendingPathComponent("var-tmp")
    let forbiddenContainerCache = fakeHome.appendingPathComponent("Library/Containers/com.example.Sandboxed/Data/Library/Caches/org.garnet")
    try fm.createDirectory(at: forbiddenContainerCache, withIntermediateDirectories: true)
    try writeFileWithMtime(
        at: forbiddenContainerCache.appendingPathComponent("do-not-touch.spv").path,
        byteCount: 256,
        mtimeEpoch: nowSec - 90 * 86_400
    )

    let resolvedTiers = try CacheJanitor.resolveManagedTiers(
        options: CacheJanitorOptions(
            homeDirectory: fakeHome.path,
            darwinUserCacheDir: fakeDarwinCache.path,
            sharedPipeCacheDir: fakeVarTmp.path
        )
    )
    let resolvedPaths = resolvedTiers.map(\.path)
    check("resolveManagedTiers includes user caches, NativeMetal caches, Darwin user caches, and shared pipecache (zero Containers)",
          resolvedTiers.count == 5
          && resolvedPaths.contains(fakeHome.appendingPathComponent(GarnetPaths.userPersistentCacheRelPath).path)
          && resolvedPaths.contains(fakeHome.appendingPathComponent(GarnetPaths.userNativeMetalCacheRelPath).path)
          && resolvedPaths.contains(fakeDarwinCache.appendingPathComponent("org.garnet").path)
          && resolvedPaths.contains(fakeDarwinCache.appendingPathComponent("org.garnet.metal.native").path)
          && resolvedTiers.allSatisfy { !CacheJanitor.isForbiddenTCCContainerPath($0.path) }
          && resolvedTiers.allSatisfy { !$0.path.contains("/Library/Containers") })

    var containerRefusedOnPrune = false
    do {
        _ = try CacheJanitor.prune(options: CacheJanitorOptions(customRoot: forbiddenContainerCache.path))
    } catch CacheJanitorError.forbiddenContainerPath(_) {
        containerRefusedOnPrune = true
    }
    var containerRefusedOnClear = false
    do {
        _ = try CacheJanitor.clear(options: CacheJanitorOptions(customRoot: forbiddenContainerCache.path))
    } catch CacheJanitorError.forbiddenContainerPath(_) {
        containerRefusedOnClear = true
    }
    check("CacheJanitor fails closed on ~/Library/Containers paths without touching sandboxed files",
          containerRefusedOnPrune
          && containerRefusedOnClear
          && fm.fileExists(atPath: forbiddenContainerCache.appendingPathComponent("do-not-touch.spv").path))

    // 2. Symlink rejection: root symlink, child symlinks, and .trim.lock symlink.
    let outsideDir = workDir.appendingPathComponent("outside-secret")
    let outsideFile = outsideDir.appendingPathComponent("secret.dat")
    try writeFileWithMtime(at: outsideFile.path, byteCount: 128, mtimeEpoch: nowSec - 100 * 86_400)

    let symRoot = workDir.appendingPathComponent("symlink-root")
    try fm.createSymbolicLink(at: symRoot, withDestinationURL: outsideDir)
    var symRootPruneRefused = false
    do {
        _ = try CacheJanitor.prune(options: CacheJanitorOptions(customRoot: symRoot.path, nowEpochSeconds: nowSec, freeDiskBytesOverride: freeOK))
    } catch CacheJanitorError.symlinkRefused(_) {
        symRootPruneRefused = true
    }
    var symRootClearRefused = false
    do {
        _ = try CacheJanitor.clear(options: CacheJanitorOptions(customRoot: symRoot.path, nowEpochSeconds: nowSec))
    } catch CacheJanitorError.symlinkRefused(_) {
        symRootClearRefused = true
    }
    check("CacheJanitor refuses symlink cache root on both prune and clear without harming target",
          symRootPruneRefused && symRootClearRefused && fm.fileExists(atPath: outsideFile.path))

    let lockSymRoot = workDir.appendingPathComponent("lock-sym-root")
    try fm.createDirectory(at: lockSymRoot, withIntermediateDirectories: true)
    try fm.createSymbolicLink(
        at: lockSymRoot.appendingPathComponent(".trim.lock"),
        withDestinationURL: outsideFile
    )
    var lockSymRefused = false
    do {
        _ = try CacheJanitor.prune(options: CacheJanitorOptions(customRoot: lockSymRoot.path, nowEpochSeconds: nowSec, freeDiskBytesOverride: freeOK))
    } catch CacheJanitorError.symlinkRefused(_) {
        lockSymRefused = true
    }
    check("CacheJanitor refuses symlink .trim.lock via O_NOFOLLOW",
          lockSymRefused && fm.fileExists(atPath: outsideFile.path))

    // 3. .keymeta sibling preservation + N-1 7-day grace vs N-2 immediate eviction + < 4 GiB emergency reclaim.
    let genRoot = workDir.appendingPathComponent("gen-root")
    let xlateParent = genRoot.appendingPathComponent("xlate-v4")
    let radvParent = genRoot.appendingPathComponent("radv-cache")
    let kActiveDefault = xlateParent.appendingPathComponent("aaaa1111aaaa1111")
    let kActiveMetal4 = xlateParent.appendingPathComponent("bbbb2222bbbb2222")
    let kPrevN1 = xlateParent.appendingPathComponent("cccc3333cccc3333")
    let kPrevN2 = xlateParent.appendingPathComponent("dddd4444dddd4444")
    try writeKeyMeta(inDir: kActiveDefault.path, xlUUID: "xl-uuid-cur", osVer: "26.7")
    try writeKeyMeta(inDir: kActiveMetal4.path, xlUUID: "xl-uuid-cur", osVer: "26.7")
    try writeKeyMeta(inDir: kPrevN1.path, xlUUID: "xl-uuid-prev1", osVer: "26.6")
    try writeKeyMeta(inDir: kPrevN2.path, xlUUID: "xl-uuid-prev2", osVer: "26.5")
    try writeFileWithMtime(at: kActiveDefault.appendingPathComponent("s1.spv").path, byteCount: 200, mtimeEpoch: nowSec - 1000)
    try writeFileWithMtime(at: kActiveMetal4.appendingPathComponent("s2.spv").path, byteCount: 200, mtimeEpoch: nowSec - 1000)
    try writeFileWithMtime(at: kPrevN1.appendingPathComponent("old1.spv").path, byteCount: 200, mtimeEpoch: nowSec - 2 * 86_400)
    try writeFileWithMtime(at: kPrevN2.appendingPathComponent("old2.spv").path, byteCount: 200, mtimeEpoch: nowSec - 3 * 86_400)
    try setDirMtime(kActiveDefault.path, mtimeEpoch: nowSec - 100)
    try setDirMtime(kActiveMetal4.path, mtimeEpoch: nowSec - 500)
    try setDirMtime(kPrevN1.path, mtimeEpoch: nowSec - 2 * 86_400)
    try setDirMtime(kPrevN2.path, mtimeEpoch: nowSec - 3 * 86_400)

    // Also attach child symlinks inside xlate-v4 and radv-cache pointing to outsideFile/outsideDir.
    try fm.createSymbolicLink(at: xlateParent.appendingPathComponent("evil-xlate-sym"), withDestinationURL: outsideDir)

    let radvActive = radvParent.appendingPathComponent("radvcur1")
    let radvN1 = radvParent.appendingPathComponent("radvold1")
    let radvN2 = radvParent.appendingPathComponent("radvold2")
    let radvActiveIdx = radvActive.appendingPathComponent("index")
    try writeFileWithMtime(at: radvActiveIdx.path, byteCount: 4096, mtimeEpoch: nowSec - 90 * 86_400)
    try writeFileWithMtime(at: radvN1.appendingPathComponent("index").path, byteCount: 1024, mtimeEpoch: nowSec - 2 * 86_400)
    try writeFileWithMtime(at: radvN2.appendingPathComponent("index").path, byteCount: 1024, mtimeEpoch: nowSec - 4 * 86_400)
    try setDirMtime(radvActive.path, mtimeEpoch: nowSec - 100)
    try setDirMtime(radvN1.path, mtimeEpoch: nowSec - 2 * 86_400)
    try setDirMtime(radvN2.path, mtimeEpoch: nowSec - 4 * 86_400)
    try fm.createSymbolicLink(at: radvParent.appendingPathComponent("evil-radv-sym"), withDestinationURL: outsideDir)

    // Dry-run status must estimate reclaimable accurately without deleting anything.
    let statusBefore = try CacheJanitor.collectStatus(
        options: CacheJanitorOptions(customRoot: genRoot.path, nowEpochSeconds: nowSec, freeDiskBytesOverride: freeOK)
    )
    check("collectStatus dry-run estimates N-2 reclaimable without mutating disk",
          statusBefore.reclaimableBytes >= 1224
          && fm.fileExists(atPath: kPrevN2.path)
          && fm.fileExists(atPath: radvN2.path))

    let genPruneNormal = try CacheJanitor.prune(
        options: CacheJanitorOptions(customRoot: genRoot.path, nowEpochSeconds: nowSec, freeDiskBytesOverride: freeOK)
    )
    check("prune preserves active sibling .keymeta dirs, keeps N-1 inside 7d grace, evicts N-2 immediately, skips symlinks, and never deletes active radv-cache/index",
          genPruneNormal.totalPrunedXlateDirs == 1
          && genPruneNormal.totalPrunedRadvDirs == 1
          && genPruneNormal.totalSkippedSymlinks >= 2
          && fm.fileExists(atPath: kActiveDefault.path)
          && fm.fileExists(atPath: kActiveMetal4.path)
          && fm.fileExists(atPath: kPrevN1.path)
          && !fm.fileExists(atPath: kPrevN2.path)
          && fm.fileExists(atPath: radvActiveIdx.path)
          && fm.fileExists(atPath: radvN1.path)
          && !fm.fileExists(atPath: radvN2.path)
          && fm.fileExists(atPath: outsideFile.path))

    // Past 7d grace (dry-run at +8d with plenty of free disk): N-1 becomes eligible while active siblings stay protected.
    let genPruneExpiredN1Dry = try CacheJanitor.prune(
        options: CacheJanitorOptions(
            customRoot: genRoot.path,
            dryRun: true,
            nowEpochSeconds: nowSec + 8 * 86_400,
            freeDiskBytesOverride: freeOK
        )
    )
    check("N-1 expires after 7-day grace window even with ample free disk space",
          genPruneExpiredN1Dry.totalPrunedXlateDirs == 1
          && genPruneExpiredN1Dry.totalPrunedRadvDirs == 1
          && fm.fileExists(atPath: kPrevN1.path)
          && fm.fileExists(atPath: radvN1.path))

    // Emergency < 4 GiB free disk space immediately reclaims N-1 in both xlate-v4 and radv-cache and clamps budget to 256 MiB.
    let genPruneEmergency = try CacheJanitor.prune(
        options: CacheJanitorOptions(customRoot: genRoot.path, nowEpochSeconds: nowSec, freeDiskBytesOverride: freeLow)
    )
    check("< 4 GiB free disk emergency mode drops N-1 grace immediately, clamps budget to 256 MiB, and keeps active siblings",
          genPruneEmergency.lowDiskPressure
          && genPruneEmergency.effectiveBudgetBytes == CacheJanitor.emergencyBudgetClampBytes
          && genPruneEmergency.totalPrunedXlateDirs == 1
          && genPruneEmergency.totalPrunedRadvDirs == 1
          && !fm.fileExists(atPath: kPrevN1.path)
          && !fm.fileExists(atPath: radvN1.path)
          && fm.fileExists(atPath: kActiveDefault.path)
          && fm.fileExists(atPath: kActiveMetal4.path)
          && fm.fileExists(atPath: radvActiveIdx.path))

    // 4. mtime < 60s skip, orphan .tmp > 1h reap, dead .loading.<pid> reap, 60d TTL, 90%->70% LRU, and flock busy skip.
    let trimRoot = workDir.appendingPathComponent("trim-root")
    let mslDir = trimRoot.appendingPathComponent("msl-cache")
    let pcDir = trimRoot.appendingPathComponent("pipecache")
    let fTmpOld = mslDir.appendingPathComponent("orphan.tmp.123")
    let fTmpNew = mslDir.appendingPathComponent("active.tmp.456")
    let fLoadDead = pcDir.appendingPathComponent("app.bin.loading.99999")
    let fLoadLive = pcDir.appendingPathComponent("app.bin.loading.1001")
    let fTTLOld = mslDir.appendingPathComponent("ancient.msl")
    let fFresh = mslDir.appendingPathComponent("fresh.msl")
    let fA = mslDir.appendingPathComponent("a.msl")
    let fB = mslDir.appendingPathComponent("b.msl")
    let fC = mslDir.appendingPathComponent("c.msl")
    let fD = mslDir.appendingPathComponent("d.msl")

    try writeFileWithMtime(at: fTmpOld.path, byteCount: 100, mtimeEpoch: nowSec - 7200)
    try writeFileWithMtime(at: fTmpNew.path, byteCount: 100, mtimeEpoch: nowSec - 120)
    try writeFileWithMtime(at: fLoadDead.path, byteCount: 16, mtimeEpoch: nowSec - 300)
    try writeFileWithMtime(at: fLoadLive.path, byteCount: 16, mtimeEpoch: nowSec - 300)
    try writeFileWithMtime(at: fTTLOld.path, byteCount: 100, mtimeEpoch: nowSec - 65 * 86_400)
    try writeFileWithMtime(at: fFresh.path, byteCount: 100, mtimeEpoch: nowSec - 10)
    try writeFileWithMtime(at: fA.path, byteCount: 300, mtimeEpoch: nowSec - 5000)
    try writeFileWithMtime(at: fB.path, byteCount: 300, mtimeEpoch: nowSec - 4000)
    try writeFileWithMtime(at: fC.path, byteCount: 300, mtimeEpoch: nowSec - 3000)
    try writeFileWithMtime(at: fD.path, byteCount: 100, mtimeEpoch: nowSec - 2000)
    // Remaining after tmpOld(100)+loadDead(16)+ttlOld(100): tmpNew(100)+loadLive(16)+fresh(100)+a(300)+b(300)+c(300)+d(100) = 1216 > 900 -> trims to <= 700 (evicts a & b).

    let trimRes = try CacheJanitor.prune(
        options: CacheJanitorOptions(
            customRoot: trimRoot.path,
            budgetBytes: 1000,
            ttlDays: 60,
            nowEpochSeconds: nowSec,
            freeDiskBytesOverride: freeOK
        ),
        pidAlive: { $0 == 1001 }
    )
    let tTier = trimRes.tiers[0]
    check("prune skips mtime < 60s, reaps >1h .tmp and dead .loading.<pid>, evicts >60d TTL, and enforces 90%->70% mtime LRU",
          !tTier.lockBusy
          && tTier.reapedTmpFiles == 1
          && tTier.reapedLoadingSentinels == 1
          && tTier.ttlEvictedFiles == 1
          && tTier.skippedActiveFiles == 1
          && tTier.lruEvictedFiles == 2
          && !fm.fileExists(atPath: fTmpOld.path)
          && fm.fileExists(atPath: fTmpNew.path)
          && !fm.fileExists(atPath: fLoadDead.path)
          && fm.fileExists(atPath: fLoadLive.path)
          && !fm.fileExists(atPath: fTTLOld.path)
          && fm.fileExists(atPath: fFresh.path)
          && !fm.fileExists(atPath: fA.path)
          && !fm.fileExists(atPath: fB.path)
          && fm.fileExists(atPath: fC.path)
          && fm.fileExists(atPath: fD.path))

    // Second pass below 90% watermark must evict 0 LRU files (hysteresis).
    let trimRes2 = try CacheJanitor.prune(
        options: CacheJanitorOptions(
            customRoot: trimRoot.path,
            budgetBytes: 1000,
            ttlDays: 60,
            nowEpochSeconds: nowSec,
            freeDiskBytesOverride: freeOK
        ),
        pidAlive: { $0 == 1001 }
    )
    check("90%->70% LRU hysteresis evicts 0 files on second pass below high-water mark",
          trimRes2.tiers[0].lruEvictedFiles == 0)

    // .trim.lock contention check.
    let lockPath = trimRoot.appendingPathComponent(".trim.lock").path
    let heldFd = open(lockPath, O_RDWR | O_CREAT, mode_t(0o600))
    let lockAcquired = heldFd >= 0 && flock(heldFd, LOCK_EX | LOCK_NB) == 0
    let busyRes = try CacheJanitor.prune(
        options: CacheJanitorOptions(
            customRoot: trimRoot.path,
            budgetBytes: 100,
            nowEpochSeconds: nowSec,
            freeDiskBytesOverride: freeOK
        )
    )
    if heldFd >= 0 {
        _ = flock(heldFd, LOCK_UN)
        close(heldFd)
    }
    check("prune respects .trim.lock via flock(LOCK_EX|LOCK_NB) and skips non-blocking when busy",
          lockAcquired && busyRes.anyLockBusy && busyRes.tiers[0].lockBusy && fm.fileExists(atPath: fC.path))

    // 5. Atomic rename-then-delete clear keeps open mmap/fd inodes valid (zero SIGBUS) and never follows child symlinks.
    let clearRoot = workDir.appendingPathComponent("clear-root")
    let clearRadvIdx = clearRoot.appendingPathComponent("radv-cache/uuidcur1/index")
    try writeFileWithMtime(at: clearRadvIdx.path, byteCount: 64, mtimeEpoch: nowSec, byte: 0x42)
    try fm.createSymbolicLink(at: clearRoot.appendingPathComponent("child-sym"), withDestinationURL: outsideDir)

    let openIdxFd = open(clearRadvIdx.path, O_RDONLY)
    let clearRes = try CacheJanitor.clear(
        options: CacheJanitorOptions(customRoot: clearRoot.path, nowEpochSeconds: nowSec)
    )
    var readBack = [UInt8](repeating: 0, count: 64)
    let nRead = openIdxFd >= 0 ? read(openIdxFd, &readBack, 64) : -1
    if openIdxFd >= 0 { close(openIdxFd) }

    let trashPath = clearRes.tiers.first?.atomicTrashPath ?? ""
    check("atomic clear renames root to sibling .garnet-trash.<pid>.<ts> before unlinking, keeping open fd valid and outside symlink target intact",
          clearRes.clearedTierCount == 1
          && !fm.fileExists(atPath: clearRoot.path)
          && trashPath.contains("/.garnet-trash.")
          && !fm.fileExists(atPath: trashPath)
          && nRead == 64
          && readBack.allSatisfy { $0 == 0x42 }
          && fm.fileExists(atPath: outsideFile.path))

    // 6. LaunchAgent plist generation and zero-sudo install/status/uninstall lifecycle.
    let plistData = try CacheJanitor.generateLaunchAgentPlist(cliPath: "/Library/Application Support/Garnet/native/garnetctl")
    let plistObj = try PropertyListSerialization.propertyList(from: plistData, options: [], format: nil) as? [String: Any]
    check("LaunchAgent plist enforces StartInterval=86400, ProcessType=Background, LowPriorityIO=true, RunAtLoad=false, and zero Containers paths",
          (plistObj?["Label"] as? String) == "org.garnet.cache-janitor"
          && (plistObj?["StartInterval"] as? Int) == 86_400
          && (plistObj?["ProcessType"] as? String) == "Background"
          && (plistObj?["LowPriorityIO"] as? Bool) == true
          && (plistObj?["RunAtLoad"] as? Bool) == false
          && (plistObj?["ProgramArguments"] as? [String]) == [
              "/Library/Application Support/Garnet/native/garnetctl", "cache", "prune", "--background"
          ])

    let mockRunner = CacheJanitorMockRunner()
    let sandboxEnv = HostEnvironment(
        sysRoot: workDir.appendingPathComponent("sandbox-sysroot"),
        runner: mockRunner,
        effectiveUID: 501,
        userHomeDirectories: [fakeHome.path]
    )
    let installRes = try CacheJanitor.installLaunchAgent(
        cliPath: "/Library/Application Support/Garnet/native/garnetctl",
        env: sandboxEnv,
        homeDirectory: fakeHome.path
    )
    let expectedPlist = fakeHome.appendingPathComponent("Library/LaunchAgents/org.garnet.cache-janitor.plist").path
    let bootstrapCalled = mockRunner.calls.contains {
        $0.exe == "/bin/launchctl" && $0.args == ["bootstrap", "gui/501", expectedPlist]
    }
    check("installLaunchAgent writes user ~/Library/LaunchAgents plist without sudo and bootstraps gui/<uid>",
          installRes.installed
          && installRes.status.installed
          && installRes.status.loaded
          && installRes.status.plistPath == expectedPlist
          && !installRes.status.plistPath.hasPrefix("/Library/LaunchAgents/")
          && !CacheJanitor.isForbiddenTCCContainerPath(installRes.status.plistPath)
          && fm.fileExists(atPath: expectedPlist)
          && bootstrapCalled)

    let uninstallRes = try CacheJanitor.uninstallLaunchAgent(env: sandboxEnv, homeDirectory: fakeHome.path)
    check("uninstallLaunchAgent boots out and removes ~/Library/LaunchAgents/org.garnet.cache-janitor.plist",
          !uninstallRes.installed
          && !uninstallRes.status.installed
          && !uninstallRes.status.loaded
          && !fm.fileExists(atPath: expectedPlist))

    // 7. NativeMetal disk cache (org.garnet.metal.native / grba-v3): status, tmp/active protection, TTL, LRU, atomic clear.
    let nativeHome = workDir.appendingPathComponent("native-metal-home")
    let nativeGrbaDir = nativeHome.appendingPathComponent(GarnetPaths.userNativeMetalCacheRelPath + "/grba-v3")
    let grbaFreshTmp = nativeGrbaDir.appendingPathComponent("shader.tmp.1234")
    let grbaStaleTmp = nativeGrbaDir.appendingPathComponent("stale.tmp.5678")
    let grbaActive = nativeGrbaDir.appendingPathComponent("active.grba")
    let grbaOldTTL = nativeGrbaDir.appendingPathComponent("expired.grba")
    let grbaOldLRU = nativeGrbaDir.appendingPathComponent("old-lru.grba")
    let grbaNewLRU = nativeGrbaDir.appendingPathComponent("new-lru.grba")
    try writeFileWithMtime(at: grbaFreshTmp.path, byteCount: 256, mtimeEpoch: nowSec - 600)
    try writeFileWithMtime(at: grbaStaleTmp.path, byteCount: 256, mtimeEpoch: nowSec - 7_200)
    try writeFileWithMtime(at: grbaActive.path, byteCount: 512, mtimeEpoch: nowSec - 15)
    try writeFileWithMtime(at: grbaOldTTL.path, byteCount: 512, mtimeEpoch: nowSec - 90 * 86_400)
    try writeFileWithMtime(at: grbaOldLRU.path, byteCount: 1_024, mtimeEpoch: nowSec - 10 * 86_400)
    try writeFileWithMtime(at: grbaNewLRU.path, byteCount: 1_024, mtimeEpoch: nowSec - 2 * 86_400)

    let nativeOpts = CacheJanitorOptions(
        homeDirectory: nativeHome.path,
        darwinUserCacheDir: "",
        sharedPipeCacheDir: workDir.appendingPathComponent("empty-shared").path,
        budgetBytes: 2_600,
        ttlDays: 60,
        dryRun: false,
        nowEpochSeconds: nowSec,
        freeDiskBytesOverride: freeOK
    )
    let nativeStatus = try CacheJanitor.collectStatus(options: nativeOpts, env: sandboxEnv)
    let nativeTierStatus = nativeStatus.tiers.first(where: { $0.path.hasSuffix("/org.garnet.metal.native") })
    check("CacheJanitor status accounts for org.garnet.metal.native grba-v3 bytes",
          nativeTierStatus != nil
          && nativeTierStatus?.exists == true
          && nativeTierStatus?.pipecacheBytes == 3_584
          && nativeTierStatus?.totalBytes == 3_584)

    let nativePrune = try CacheJanitor.prune(options: nativeOpts, env: sandboxEnv)
    let nativeTierPrune = nativePrune.tiers.first(where: { $0.path.hasSuffix("/org.garnet.metal.native") })
    check("CacheJanitor prune preserves young .tmp.* and <60s active grba-v3 files while evicting stale tmp, TTL, and oldest LRU",
          nativeTierPrune != nil
          && nativeTierPrune?.reapedTmpFiles == 1
          && nativeTierPrune?.ttlEvictedFiles == 1
          && nativeTierPrune?.lruEvictedFiles == 1
          && nativeTierPrune?.skippedActiveFiles == 1
          && fm.fileExists(atPath: grbaFreshTmp.path)
          && !fm.fileExists(atPath: grbaStaleTmp.path)
          && fm.fileExists(atPath: grbaActive.path)
          && !fm.fileExists(atPath: grbaOldTTL.path)
          && !fm.fileExists(atPath: grbaOldLRU.path)
          && fm.fileExists(atPath: grbaNewLRU.path))

    let nativeClear = try CacheJanitor.clear(options: nativeOpts, env: sandboxEnv)
    let nativeTierClear = nativeClear.tiers.first(where: { $0.path.hasSuffix("/org.garnet.metal.native") })
    check("CacheJanitor clear atomically removes org.garnet.metal.native tier",
          nativeTierClear?.cleared == true
          && !fm.fileExists(atPath: nativeHome.appendingPathComponent(GarnetPaths.userNativeMetalCacheRelPath).path))
}
