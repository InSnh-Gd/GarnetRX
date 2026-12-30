import Foundation
import CryptoKit
#if canImport(GarnetCore)
import GarnetCore
#endif

private final class ChannelTestMockRunner: CommandRunning, @unchecked Sendable {
    var curlExitCode: Int32 = 0
    var curlStdout: String = "[]"
    var curlStderr: String = ""
    var calls: [(exe: String, args: [String])] = []

    func run(_ executable: String, arguments: [String], environment: [String: String]? = nil) -> CommandResult {
        calls.append((executable, arguments))
        if executable == "/usr/bin/curl" {
            return CommandResult(exitCode: curlExitCode, stdout: curlStdout, stderr: curlStderr)
        }
        return CommandResult(exitCode: 0, stdout: "", stderr: "")
    }
}

func runChannelReleaseManagerTests(tempRoot: URL, check: (String, Bool) -> Void) throws {
    let fm = FileManager.default
    let workDir = tempRoot.appendingPathComponent("channel-release-manager")
    try fm.createDirectory(at: workDir, withIntermediateDirectories: true)

    // 1. VERSION.json parsing against real garnet-version-v1 schema (cutting-edge & stable, m2vrt_abi + legacy xlate_v4 fallback).
    let realCEVersionJSON = """
    {
      "schema": "garnet-version-v1",
      "semver": {
        "major": 0,
        "minor": 3,
        "patch": 0
      },
      "channel": "cutting-edge",
      "prerelease": "alpha.0",
      "bundle_build": 30000,
      "abi": {
        "native_grnt": "2.0",
        "metal_ops": 6,
        "display_ops": 3,
        "m2vrt_abi": 2,
        "fx_plugin": 1
      },
      "min_darwin_kernel": "24.0.0",
      "max_darwin_kernel": "25.99.99"
    }
    """
    let parsedCE = try ChannelReleaseManager.parseVersionJSON(Data(realCEVersionJSON.utf8))
    check("VERSION.json parser decodes real garnet-version-v1 cutting-edge schema with m2vrt_abi",
          parsedCE.schema == "garnet-version-v1"
          && parsedCE.semver == GarnetSemVerTriplet(major: 0, minor: 3, patch: 0)
          && parsedCE.channel == .cuttingEdge
          && parsedCE.prerelease == "alpha.0"
          && parsedCE.displayVersion == "0.3.0-alpha.0"
          && parsedCE.bundleBuild == 30000
          && parsedCE.abi.nativeGrnt == "2.0"
          && parsedCE.abi.metalOps == 6
          && parsedCE.abi.m2vrtAbi == 2
          && parsedCE.minDarwinKernel == "24.0.0"
          && parsedCE.maxDarwinKernel == "25.99.99")

    let stableVersionJSON = """
    {
      "schema": "garnet-version-v1",
      "semver": { "major": 0, "minor": 3, "patch": 0 },
      "channel": "stable",
      "prerelease": "",
      "bundle_build": 30100,
      "abi": {
        "native_grnt": "2.0",
        "metal_ops": 7,
        "display_ops": 3,
        "m2vrt_abi": 2,
        "fx_plugin": 1,
        "core_hw_ops": 1
      },
      "min_darwin_kernel": "24.0.0",
      "max_darwin_kernel": "25.99.99"
    }
    """
    let parsedStable = try ChannelReleaseManager.parseVersionJSON(Data(stableVersionJSON.utf8))
    let reEncodedStable = String(decoding: try JSONEncoder().encode(parsedStable), as: UTF8.self)
    check("VERSION.json parser decodes stable schema with m2vrt_abi and optional core_hw_ops",
          parsedStable.channel == .stable
          && parsedStable.displayVersion == "0.3.0"
          && parsedStable.abi.m2vrtAbi == 2
          && parsedStable.abi.coreHwOps == 1
          && reEncodedStable.contains("\"m2vrt_abi\":2")
          && !reEncodedStable.contains("\"xlate_v4\""))

    let legacyV02VersionJSON = """
    {
      "schema": "garnet-version-v1",
      "semver": { "major": 0, "minor": 2, "patch": 7 },
      "channel": "stable",
      "prerelease": "",
      "bundle_build": 208,
      "abi": {
        "native_grnt": "2.0",
        "metal_ops": 6,
        "display_ops": 3,
        "xlate_v4": 4,
        "fx_plugin": 1
      },
      "min_darwin_kernel": "25.0.0",
      "max_darwin_kernel": "25.99.99"
    }
    """
    let parsedLegacyV02 = try ChannelReleaseManager.parseVersionJSON(Data(legacyV02VersionJSON.utf8))
    let missingAbiFieldJSON = stableVersionJSON.replacingOccurrences(of: "\"m2vrt_abi\": 2,", with: "")
    let zeroAbiFieldJSON = stableVersionJSON.replacingOccurrences(of: "\"m2vrt_abi\": 2,", with: "\"m2vrt_abi\": 0,")
    var rejectedMissingAbi = false
    do { _ = try ChannelReleaseManager.parseVersionJSON(Data(missingAbiFieldJSON.utf8)) }
    catch ChannelReleaseError.invalidVersionJSON(_) { rejectedMissingAbi = true }
    var rejectedZeroAbi = false
    do { _ = try ChannelReleaseManager.parseVersionJSON(Data(zeroAbiFieldJSON.utf8)) }
    catch ChannelReleaseError.invalidVersionJSON(_) { rejectedZeroAbi = true }
    check("VERSION.json parser supports legacy v0.2 xlate_v4 fallback and rejects missing or zero m2vrt_abi",
          parsedLegacyV02.abi.m2vrtAbi == 4
          && parsedLegacyV02.displayVersion == "0.2.7"
          && rejectedMissingAbi && rejectedZeroAbi)

    let v036BetaVersionJSON = """
    {
      "schema": "garnet-version-v1",
      "semver": { "major": 0, "minor": 3, "patch": 6 },
      "channel": "beta",
      "prerelease": "b1",
      "bundle_build": 30601,
      "abi": {
        "native_grnt": "2.2",
        "metal_ops": 8,
        "m2vrt_abi": 2,
        "fx_plugin": 1
      },
      "min_darwin_kernel": "24.0.0",
      "max_darwin_kernel": "25.99.99"
    }
    """
    let parsedV036Beta = try ChannelReleaseManager.parseVersionJSON(Data(v036BetaVersionJSON.utf8))
    let badBetaEmptyPre = v036BetaVersionJSON.replacingOccurrences(of: "\"prerelease\": \"b1\"", with: "\"prerelease\": \"\"")
    let badZeroDisplayOps = stableVersionJSON.replacingOccurrences(of: "\"display_ops\": 3,", with: "\"display_ops\": 0,")
    var rejectedBetaEmptyPre = false
    do { _ = try ChannelReleaseManager.parseVersionJSON(Data(badBetaEmptyPre.utf8)) }
    catch ChannelReleaseError.invalidVersionJSON(_) { rejectedBetaEmptyPre = true }
    var rejectedZeroDisplayOps = false
    do { _ = try ChannelReleaseManager.parseVersionJSON(Data(badZeroDisplayOps.utf8)) }
    catch ChannelReleaseError.invalidVersionJSON(_) { rejectedZeroDisplayOps = true }
    check("VERSION.json parser decodes 0.3.6 beta schema without display_ops and rejects empty beta prerelease or zero display_ops",
          parsedV036Beta.channel == .beta
          && parsedV036Beta.prerelease == "b1"
          && parsedV036Beta.displayVersion == "0.3.6-b1"
          && parsedV036Beta.abi.displayOps == nil
          && parsedV036Beta.abi.metalOps == 8
          && rejectedBetaEmptyPre
          && rejectedZeroDisplayOps)

    let badStableWithPre = stableVersionJSON.replacingOccurrences(of: "\"prerelease\": \"\"", with: "\"prerelease\": \"beta.1\"")
    let badInvertedKernel = stableVersionJSON.replacingOccurrences(of: "\"min_darwin_kernel\": \"24.0.0\"", with: "\"min_darwin_kernel\": \"26.0.0\"")
    var rejectedBadStable = false
    do { _ = try ChannelReleaseManager.parseVersionJSON(Data(badStableWithPre.utf8)) }
    catch ChannelReleaseError.invalidVersionJSON(_) { rejectedBadStable = true }
    var rejectedInvertedKernel = false
    do { _ = try ChannelReleaseManager.parseVersionJSON(Data(badInvertedKernel.utf8)) }
    catch ChannelReleaseError.invalidVersionJSON(_) { rejectedInvertedKernel = true }
    check("VERSION.json parser rejects stable prerelease and inverted Darwin kernel range",
          rejectedBadStable && rejectedInvertedKernel)

    // 2. MANIFEST.txt parsing.
    let manifestText = """
    # Garnet release manifest
    FORMAT=garnet-delivery-v1
    GARNET_CHANNEL=cutting-edge
    GARNET_DISPLAY_VERSION=0.3.0-ce.20261203.3481c18
    TARGET_SILICON=rdna4
    """
    let parsedManifest = try ChannelReleaseManager.parseManifest(manifestText)
    let betaManifestText = """
    FORMAT=garnet-delivery-v1
    GARNET_CHANNEL=beta
    GARNET_VERSION=0.3.2b3
    TARGET_SILICON=rdna4

    SHA256 content files (SHA256SUMS also covers MANIFEST.txt):
    0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef  ./Garnet.kext/Contents/Info.plist
    """
    let rcManifestText = """
    FORMAT=garnet-delivery-v1
    CHANNEL=rc
    GARNET_VERSION=0.3.2rc1
    TARGET_SILICON=rdna4
    """
    let parsedBetaManifest = try ChannelReleaseManager.parseManifest(betaManifestText)
    let parsedRCManifest = try ChannelReleaseManager.parseManifest(rcManifestText)
    var rejectedUnknownChannel = false
    do { _ = try ChannelReleaseManager.parseManifest("GARNET_CHANNEL=nightly\nGARNET_VERSION=0.3.2\n") }
    catch ChannelReleaseError.invalidManifest(_) { rejectedUnknownChannel = true }
    check("MANIFEST.txt parser extracts format, channel (including beta/rc and trailing SHA256 section), display version, and rejects unknown channels",
          parsedManifest.format == "garnet-delivery-v1"
          && parsedManifest.channel == .cuttingEdge
          && parsedManifest.displayVersion == "0.3.0-ce.20261203.3481c18"
          && parsedManifest.targetSilicon == "rdna4"
          && parsedBetaManifest.channel == .beta
          && parsedBetaManifest.displayVersion == "0.3.2b3"
          && parsedRCManifest.channel == .beta
          && parsedRCManifest.displayVersion == "0.3.2rc1"
          && rejectedUnknownChannel)

    // 3. SHA256SUMS verification, tamper detection, path traversal rejection, and symlink rejection.
    let bundleDir = workDir.appendingPathComponent("release-bundle")
    let nestedDir = bundleDir.appendingPathComponent("kexts")
    try fm.createDirectory(at: nestedDir, withIntermediateDirectories: true)
    let fileAData = Data("garnet-manifest-bytes\n".utf8)
    let fileBData = Data("garnet-kext-payload-bytes\n".utf8)
    try fileAData.write(to: bundleDir.appendingPathComponent("MANIFEST.txt"))
    try fileBData.write(to: nestedDir.appendingPathComponent("Garnet.bin"))
    let hashA = ChannelReleaseManager.sha256Hex(of: fileAData)
    let hashB = ChannelReleaseManager.sha256Hex(of: fileBData)
    let validSums = "\(hashA)  ./MANIFEST.txt\n\(hashB)  kexts/Garnet.bin\n"
    try Data(validSums.utf8).write(to: bundleDir.appendingPathComponent("SHA256SUMS"))

    let verifyReport = try ChannelReleaseManager.verifySHA256Sums(in: bundleDir, requireCompleteCoverage: true)
    check("SHA256SUMS verifier validates all regular files with complete coverage",
          verifyReport.fileCount == 2 && verifyReport.verifiedFiles == ["MANIFEST.txt", "kexts/Garnet.bin"])

    let tamperedSums = "\(String(repeating: "0", count: 64))  ./MANIFEST.txt\n\(hashB)  kexts/Garnet.bin\n"
    var rejectedTamper = false
    do { _ = try ChannelReleaseManager.verifySHA256Sums(in: bundleDir, sumsText: tamperedSums) }
    catch ChannelReleaseError.digestMismatch(path: "MANIFEST.txt", expected: _, actual: _) { rejectedTamper = true }

    var rejectedDotDot = false
    do { _ = try ChannelReleaseManager.parseSHA256Sums("\(hashA)  ../escape.txt\n") }
    catch ChannelReleaseError.pathTraversalRefused(_) { rejectedDotDot = true }

    var rejectedNestedDotDot = false
    do { _ = try ChannelReleaseManager.parseSHA256Sums("\(hashA)  ./kexts/../../escape.txt\n") }
    catch ChannelReleaseError.pathTraversalRefused(_) { rejectedNestedDotDot = true }

    var rejectedAbsPath = false
    do { _ = try ChannelReleaseManager.parseSHA256Sums("\(hashA)  /etc/passwd\n") }
    catch ChannelReleaseError.pathTraversalRefused(_) { rejectedAbsPath = true }

    let outsideSecret = workDir.appendingPathComponent("outside-secret.bin")
    try Data("outside".utf8).write(to: outsideSecret)
    let secretHash = ChannelReleaseManager.sha256Hex(of: Data("outside".utf8))
    let symlinkFile = bundleDir.appendingPathComponent("escape-link.bin")
    try fm.createSymbolicLink(at: symlinkFile, withDestinationURL: outsideSecret)
    var rejectedSymlinkFile = false
    do { _ = try ChannelReleaseManager.verifySHA256Sums(in: bundleDir, sumsText: "\(secretHash)  escape-link.bin\n") }
    catch ChannelReleaseError.symlinkRefused("escape-link.bin") { rejectedSymlinkFile = true }
    try fm.removeItem(at: symlinkFile)

    let outsideDir = workDir.appendingPathComponent("outside-dir")
    try fm.createDirectory(at: outsideDir, withIntermediateDirectories: true)
    try Data("outside".utf8).write(to: outsideDir.appendingPathComponent("payload.bin"))
    let symlinkDir = bundleDir.appendingPathComponent("symdir")
    try fm.createSymbolicLink(at: symlinkDir, withDestinationURL: outsideDir)
    var rejectedSymlinkDir = false
    do { _ = try ChannelReleaseManager.verifySHA256Sums(in: bundleDir, sumsText: "\(secretHash)  symdir/payload.bin\n") }
    catch ChannelReleaseError.symlinkRefused("symdir/payload.bin") { rejectedSymlinkDir = true }
    try fm.removeItem(at: symlinkDir)

    check("SHA256SUMS verifier rejects hash tampering, .. traversal, absolute paths, and file/dir symlinks",
          rejectedTamper && rejectedDotDot && rejectedNestedDotDot && rejectedAbsPath
          && rejectedSymlinkFile && rejectedSymlinkDir)

    // 4. SemVer + ce.YYYYMMDD.<sha> comparison and channel upgrade/downgrade policy.
    let v025 = try GarnetReleaseVersion.parse("0.2.5")
    let v030Alpha0 = try GarnetReleaseVersion.parse("0.3.0-alpha.0")
    let v030CE1 = try GarnetReleaseVersion.parse("0.3.0-ce.20261203.3481c18")
    let v030CE2 = try GarnetReleaseVersion.parse("v0.3.0-ce.20261204.1111111")
    let v030RC1 = try GarnetReleaseVersion.parse("0.3.0-rc.1")
    let v030GA = try GarnetReleaseVersion.parse("0.3.0")

    var rejectedBadCE = false
    do { _ = try GarnetReleaseVersion.parse("0.3.0-ce.20261301.3481c18") }
    catch ChannelReleaseError.invalidVersionString(_) { rejectedBadCE = true }
    var rejectedUpperCESha = false
    do { _ = try GarnetReleaseVersion.parse("0.3.0-ce.20261203.3481C18") }
    catch ChannelReleaseError.invalidVersionString(_) { rejectedUpperCESha = true }

    check("SemVer + ce.YYYYMMDD.<sha> ordering ranks alpha < CE dates < rc < GA and rejects malformed CE stamps",
          v025 < v030Alpha0
          && v030Alpha0 < v030CE1
          && v030CE1 < v030CE2
          && v030CE2 < v030RC1
          && v030RC1 < v030GA
          && v030CE1.ceStamp == CuttingEdgeStamp(dateYYYYMMDD: 20261203, gitSha: "3481c18")
          && rejectedBadCE && rejectedUpperCESha)

    // 4b. Compact Apple-style prerelease suffixes (0.3.2b3, 0.3.2a1, 0.3.2rc1, 0.3.2d1) and downgradeWarning.
    let v032a1 = try GarnetReleaseVersion.parse("0.3.2a1")
    let v032b2 = try GarnetReleaseVersion.parse("0.3.2b2")
    let v032b3 = try GarnetReleaseVersion.parse("0.3.2b3")
    let v032b3Tag = try GarnetReleaseVersion.parse("v0.3.2b3")
    let v032b10 = try GarnetReleaseVersion.parse("0.3.2b10")
    let v032d1 = try GarnetReleaseVersion.parse("0.3.2d1")
    let v032rc1 = try GarnetReleaseVersion.parse("0.3.2rc1")
    let v032GA = try GarnetReleaseVersion.parse("0.3.2")

    var rejectedCompactBad = true
    for badRaw in ["0.3.2b", "0.3.2x1", "0.3.02b3", "0.3.2b01", "0.3.2b3-rc.1"] {
        do {
            _ = try GarnetReleaseVersion.parse(badRaw)
            rejectedCompactBad = false
        } catch ChannelReleaseError.invalidVersionString(_) {}
    }
    check("GarnetReleaseVersion parses compact Apple-style prereleases (a/b/rc/d), orders 0.3.2b2 < 0.3.2b3 < 0.3.2b10 < 0.3.2rc1 < 0.3.2, and rejects malformed suffixes",
          v032b3 == v032b3Tag
          && v032b3.canonicalString == "0.3.2-beta.3"
          && v032a1 < v032b2
          && v032b2 < v032b3
          && v032b3 < v032b10
          && v032b10 < v032rc1
          && v032d1 < v032GA
          && v032rc1 < v032GA
          && v032b3 < v032GA
          && rejectedCompactBad)

    let betaFeedJSON = """
    [
      {
        "tag_name": "v0.3.2b2",
        "name": "Garnet 0.3.2b2",
        "prerelease": true,
        "draft": false,
        "html_url": "https://github.com/InSnh-Gd/GarnetRX/releases/tag/v0.3.2b2",
        "published_at": "2026-12-20T10:00:00Z"
      },
      {
        "tag_name": "v0.3.2b3",
        "name": "Garnet 0.3.2b3",
        "prerelease": true,
        "draft": false,
        "html_url": "https://github.com/InSnh-Gd/GarnetRX/releases/tag/v0.3.2b3",
        "published_at": "2026-12-22T10:00:00Z"
      }
    ]
    """
    let bestBetaTag = try ChannelReleaseManager.parseGitHubReleasesJSON(Data(betaFeedJSON.utf8), for: .cuttingEdge)
    check("GitHub release feed parses v0.3.2b3 compact beta tags cleanly",
          bestBetaTag.tagName == "v0.3.2b3"
          && bestBetaTag.descriptor.version == v032b3
          && bestBetaTag.descriptor.channel == .beta)

    // Downgrade warning behavior for 0.3.2b2 / 0.3.2b3 <-> 0.3.2 using beta/stable manifests.
    let dgSysRoot = workDir.appendingPathComponent("downgrade-sysroot")
    let dgEnv = HostEnvironment(sysRoot: dgSysRoot, runner: ChannelTestMockRunner(), effectiveUID: 501)
    let dgInstalledManifest = dgEnv.url(forSystemPath: GarnetPaths.manifestPath)
    try fm.createDirectory(at: dgInstalledManifest.deletingLastPathComponent(), withIntermediateDirectories: true)

    let payload032b2 = workDir.appendingPathComponent("payload-032b2")
    let payload032b3 = workDir.appendingPathComponent("payload-032b3")
    let payload032GA = workDir.appendingPathComponent("payload-032ga")
    try fm.createDirectory(at: payload032b2, withIntermediateDirectories: true)
    try fm.createDirectory(at: payload032b3, withIntermediateDirectories: true)
    try fm.createDirectory(at: payload032GA, withIntermediateDirectories: true)
    try Data("FORMAT=garnet-delivery-v1\nGARNET_CHANNEL=beta\nGARNET_VERSION=0.3.2b2\n".utf8)
        .write(to: payload032b2.appendingPathComponent("MANIFEST.txt"))
    try Data("FORMAT=garnet-delivery-v1\nGARNET_CHANNEL=beta\nGARNET_VERSION=0.3.2b3\n".utf8)
        .write(to: payload032b3.appendingPathComponent("MANIFEST.txt"))
    try Data("FORMAT=garnet-delivery-v1\nGARNET_CHANNEL=stable\nGARNET_VERSION=0.3.2\n".utf8)
        .write(to: payload032GA.appendingPathComponent("MANIFEST.txt"))

    // Installed 0.3.2b3 -> candidate 0.3.2 (upgrade, no warning); candidate 0.3.2b2 (downgrade, warns).
    try Data("FORMAT=garnet-delivery-v1\nGARNET_CHANNEL=beta\nGARNET_VERSION=0.3.2b3\n\nSHA256 content files (SHA256SUMS also covers MANIFEST.txt):\n".utf8)
        .write(to: dgInstalledManifest)
    let warnB3toGA = ChannelReleaseManager.downgradeWarning(payloadURL: payload032GA, env: dgEnv)
    let warnB3toB2 = ChannelReleaseManager.downgradeWarning(payloadURL: payload032b2, env: dgEnv)

    // Installed 0.3.2 -> candidate 0.3.2b3 (downgrade, warns); candidate 0.3.2 (same version, no warning).
    try Data("FORMAT=garnet-delivery-v1\nGARNET_CHANNEL=stable\nGARNET_VERSION=0.3.2\n".utf8)
        .write(to: dgInstalledManifest)
    let warnGAtoB3 = ChannelReleaseManager.downgradeWarning(payloadURL: payload032b3, env: dgEnv)
    let warnGAtoGA = ChannelReleaseManager.downgradeWarning(payloadURL: payload032GA, env: dgEnv)

    check("downgradeWarning handles 0.3.2b3 -> 0.3.2 upgrades silently and warns on 0.3.2 -> 0.3.2b3 and 0.3.2b3 -> 0.3.2b2 downgrades",
          warnB3toGA == nil
          && (warnB3toB2?.contains("downgrade") ?? false)
          && (warnGAtoB3?.contains("downgrade") ?? false)
          && warnGAtoGA == nil)

    let instStable025 = ChannelReleaseDescriptor(version: v025, channel: .stable)
    let instCE1 = ChannelReleaseDescriptor(version: v030CE1, channel: .cuttingEdge)
    let candCE2 = ChannelReleaseDescriptor(version: v030CE2, channel: .cuttingEdge)
    let candStable030 = ChannelReleaseDescriptor(version: v030GA, channel: .stable)

    let upCE = ChannelReleaseManager.evaluateTransition(installed: instCE1, candidate: candCE2, targetChannel: .cuttingEdge)
    let switchToCE = ChannelReleaseManager.evaluateTransition(installed: instStable025, candidate: instCE1, targetChannel: .cuttingEdge)
    let graduateToStable = ChannelReleaseManager.evaluateTransition(installed: instCE1, candidate: candStable030, targetChannel: .stable)
    let blockedMismatch = ChannelReleaseManager.evaluateTransition(installed: instStable025, candidate: instCE1, targetChannel: .stable, forceChannel: false)
    let blockedDowngrade = ChannelReleaseManager.evaluateTransition(installed: instCE1, candidate: instStable025, targetChannel: .stable, forceChannel: false)
    let forcedDowngrade = ChannelReleaseManager.evaluateTransition(installed: instCE1, candidate: instStable025, targetChannel: .stable, forceChannel: true)

    check("Channel policy allows upgrades/channel switches and blocks downgrades or channel mismatch unless forceChannel is true",
          upCE.allowed && upCE.kind == .upgrade
          && switchToCE.allowed && switchToCE.kind == .channelSwitch
          && graduateToStable.allowed && graduateToStable.kind == .channelSwitch
          && !blockedMismatch.allowed && blockedMismatch.kind == .blockedChannelMismatch
          && !blockedDowngrade.allowed && blockedDowngrade.kind == .blockedDowngrade
          && forcedDowngrade.allowed && forcedDowngrade.kind == .forcedDowngrade)

    // 5. Local CA self-signing planner (garnetctl sign init-local-ca) target completeness & key isolation.
    let caOutPath = workDir.appendingPathComponent("local-ca").path
    let repoPath = workDir.appendingPathComponent("repo").path
    let caPlan = try ChannelReleaseManager.planInitLocalCA(LocalCAInitRequest(
        caDirectoryPath: caOutPath,
        commonNamePrefix: "Garnet Mac Local",
        repositoryRootPath: repoPath
    ))
    let targetNames = caPlan.signableTargets.map(\.name)
    let requiredNames = [
        "Garnet.app",
        "garnetctl",
        "garnet-shader-prewarm",
        "GarnetDisplayAudio.driver",
        "GarnetVulkan.bundle",
        "GarnetZinkGLDriver.bundle",
        "libgarnetopencl.dylib",
        "clspv",
        "libgarnet_afmf_layer.dylib"
    ]
    let allRequiredPresent = requiredNames.allSatisfy { targetNames.contains($0) }
    let afmfTarget = caPlan.signableTargets.first(where: { $0.name == "libgarnet_afmf_layer.dylib" })
    let prewarmTarget = caPlan.signableTargets.first(where: { $0.name == "garnet-shader-prewarm" })
    let vkBundleTarget = caPlan.signableTargets.first(where: { $0.name == "GarnetVulkan.bundle" })
    let zinkBundleTarget = caPlan.signableTargets.first(where: { $0.name == "GarnetZinkGLDriver.bundle" })
    let afmfIdx = targetNames.firstIndex(of: "libgarnet_afmf_layer.dylib") ?? Int.max
    let metalIdx = targetNames.firstIndex(of: "GarnetMetal.bundle") ?? -1
    let cliIdx = targetNames.firstIndex(of: "garnetctl") ?? Int.max
    let appIdx = targetNames.firstIndex(of: "Garnet.app") ?? -1

    check("Local CA planner covers all required Full-AMFI targets in inner-to-outer order using local offline keys only",
          caPlan.command == "garnetctl sign init-local-ca"
          && caPlan.keySource == .localOfflineOnly
          && caPlan.applePlatformMarkerOID == "1.2.840.113635.100.6.22"
          && caPlan.privateKeyPaths.count == 3
          && caPlan.certificatePaths.count == 3
          && caPlan.anchorInjectorPath.hasSuffix("/GarnetAnchorInjector.kext")
          && allRequiredPresent
          && ChannelReleaseManager.afmfLayerDylibPath == SystemDiskInstaller.afmfDylibPath
          && afmfTarget?.installPath == "/usr/local/lib/libgarnet_afmf_layer.dylib"
          && prewarmTarget?.installPath == GarnetPaths.shaderPrewarmBinPath
          && vkBundleTarget?.installPath == GarnetPaths.vulkanBundlePath
          && zinkBundleTarget?.installPath == GarnetPaths.zinkGLBundlePath
          && afmfIdx < metalIdx
          && cliIdx < appIdx)

    // Omitting each required Full-AMFI target must fail closed.
    var allOmissionsRejected = true
    for omitName in requiredNames {
        let incomplete = ChannelReleaseManager.defaultSignableTargets.filter { $0.name != omitName }
        do {
            _ = try ChannelReleaseManager.planInitLocalCA(LocalCAInitRequest(caDirectoryPath: caOutPath, targets: incomplete))
            allOmissionsRejected = false
        } catch ChannelReleaseError.missingRequiredSignableTargets(let missing) {
            if !missing.contains(omitName) { allOmissionsRejected = false }
        }
    }

    var rejectedCloudURI = false
    do {
        _ = try ChannelReleaseManager.planInitLocalCA(LocalCAInitRequest(
            caDirectoryPath: caOutPath,
            keySourceURI: "kms://cloud-provider/garnet-root-key"
        ))
    } catch ChannelReleaseError.cloudKeyForbidden(_) { rejectedCloudURI = true }

    var rejectedCloudDir = false
    do {
        _ = try ChannelReleaseManager.planInitLocalCA(LocalCAInitRequest(
            caDirectoryPath: "/var/tmp/Mobile Documents/garnet-ca"
        ))
    } catch ChannelReleaseError.cloudKeyForbidden(_) { rejectedCloudDir = true }

    var rejectedInsideRepo = false
    do {
        _ = try ChannelReleaseManager.planInitLocalCA(LocalCAInitRequest(
            caDirectoryPath: repoPath + "/keys",
            repositoryRootPath: repoPath
        ))
    } catch ChannelReleaseError.unsafeCADirectory(_) { rejectedInsideRepo = true }

    check("Local CA planner rejects missing required Full-AMFI targets, cloud key URIs, cloud-synced dirs, and repo paths",
          allOmissionsRejected && rejectedCloudURI && rejectedCloudDir && rejectedInsideRepo)

    // 6. Channel configuration persistence (default stable, round-trip, corrupt JSON & symlink fail-closed).
    let sysRoot = workDir.appendingPathComponent("channel-sysroot")
    try fm.createDirectory(at: sysRoot, withIntermediateDirectories: true)
    let mockRunner = ChannelTestMockRunner()
    let chEnv = HostEnvironment(sysRoot: sysRoot, runner: mockRunner, effectiveUID: 501)

    let defaultLoaded = try ChannelReleaseManager.loadChannelConfig(env: chEnv)
    check("Channel config defaults to stable when absent",
          defaultLoaded.config.channel == .stable && !defaultLoaded.exists)

    let savedCfg = GarnetChannelConfig(
        channel: .cuttingEdge,
        lastCheckedISO8601: "2026-12-17T18:00:00Z",
        lastKnownLatestVersion: "0.3.0-ce.20261217.abcdef0",
        lastKnownLatestChannel: .cuttingEdge,
        lastKnownReleaseURL: "https://github.com/InSnh-Gd/GarnetRX/releases/tag/v0.3.0-ce.20261217.abcdef0"
    )
    let savedCfgPath = try ChannelReleaseManager.saveChannelConfig(savedCfg, env: chEnv)
    let roundTrippedCfg = try ChannelReleaseManager.loadChannelConfig(env: chEnv)
    check("Channel config persists and reloads cutting-edge selection + metadata cleanly",
          roundTrippedCfg.exists
          && roundTrippedCfg.path == savedCfgPath
          && roundTrippedCfg.config == savedCfg)

    let corruptCfgPath = workDir.appendingPathComponent("corrupt-channel.json").path
    try Data("{bad json".utf8).write(to: URL(fileURLWithPath: corruptCfgPath))
    var rejectedCorruptCfg = false
    do { _ = try ChannelReleaseManager.loadChannelConfig(explicitPath: corruptCfgPath, env: chEnv) }
    catch ChannelConfigError.invalidConfig(_) { rejectedCorruptCfg = true }

    let badSchemaCfgPath = workDir.appendingPathComponent("bad-schema-channel.json").path
    try Data("{\"schemaVersion\":99,\"channel\":\"stable\"}".utf8).write(to: URL(fileURLWithPath: badSchemaCfgPath))
    var rejectedBadSchemaCfg = false
    do { _ = try ChannelReleaseManager.loadChannelConfig(explicitPath: badSchemaCfgPath, env: chEnv) }
    catch ChannelConfigError.invalidConfig(_) { rejectedBadSchemaCfg = true }

    let symCfgPath = workDir.appendingPathComponent("symlink-channel.json").path
    try fm.createSymbolicLink(atPath: symCfgPath, withDestinationPath: savedCfgPath)
    var rejectedSymCfgLoad = false
    do { _ = try ChannelReleaseManager.loadChannelConfig(explicitPath: symCfgPath, env: chEnv) }
    catch ChannelConfigError.symlinkRefused(_) { rejectedSymCfgLoad = true }
    var rejectedSymCfgSave = false
    do { _ = try ChannelReleaseManager.saveChannelConfig(savedCfg, explicitPath: symCfgPath, env: chEnv) }
    catch ChannelConfigError.symlinkRefused(_) { rejectedSymCfgSave = true }
    check("Channel config fails closed on corrupt JSON, unsupported schemaVersion, and symlink paths",
          rejectedCorruptCfg && rejectedBadSchemaCfg && rejectedSymCfgLoad && rejectedSymCfgSave)

    // 7. GitHub release feed parsing + update checks (local candidate, release feed file, mocked curl).
    let releasesFeedJSON = """
    [
      {
        "tag_name": "v0.3.1-ce.20261218.deadbee",
        "name": "Draft CE",
        "prerelease": true,
        "draft": true,
        "html_url": "https://github.com/InSnh-Gd/GarnetRX/releases/tag/v0.3.1-ce.20261218.deadbee",
        "published_at": "2026-12-18T00:00:00Z"
      },
      {
        "tag_name": "v0.2.7",
        "name": "Garnet 0.2.7",
        "prerelease": false,
        "draft": false,
        "html_url": "https://github.com/InSnh-Gd/GarnetRX/releases/tag/v0.2.7",
        "published_at": "2026-12-17T10:00:00Z"
      },
      {
        "tag_name": "v0.3.0-ce.20261217.1234abc",
        "name": "Garnet 0.3.0 CE",
        "prerelease": true,
        "draft": false,
        "html_url": "https://github.com/InSnh-Gd/GarnetRX/releases/tag/v0.3.0-ce.20261217.1234abc",
        "published_at": "2026-12-17T12:00:00Z"
      },
      {
        "tag_name": "v0.2.6",
        "name": "Garnet 0.2.6",
        "prerelease": false,
        "draft": false,
        "html_url": "http://insecure.example.com/tag/v0.2.6",
        "published_at": "2026-12-10T10:00:00Z"
      }
    ]
    """
    let bestStable = try ChannelReleaseManager.parseGitHubReleasesJSON(Data(releasesFeedJSON.utf8), for: .stable)
    let bestCE = try ChannelReleaseManager.parseGitHubReleasesJSON(Data(releasesFeedJSON.utf8), for: .cuttingEdge)
    check("GitHub release feed parser selects latest non-draft stable and cutting-edge candidates",
          bestStable.descriptor.version.canonicalString == "0.2.7"
          && bestStable.descriptor.channel == .stable
          && bestStable.releaseURL == "https://github.com/InSnh-Gd/GarnetRX/releases/tag/v0.2.7"
          && bestCE.descriptor.version.canonicalString == "0.3.0-ce.20261217.1234abc"
          && bestCE.descriptor.channel == .cuttingEdge)

    // Install a 0.2.6 stable manifest in sandbox sysRoot and verify update checks.
    let installedManifestURL = chEnv.url(forSystemPath: GarnetPaths.manifestPath)
    try fm.createDirectory(at: installedManifestURL.deletingLastPathComponent(), withIntermediateDirectories: true)
    let installedManifestText = """
    FORMAT=garnet-delivery-v1
    GARNET_CHANNEL=stable
    GARNET_DISPLAY_VERSION=0.2.6
    GARNET_VERSION=0.2.6
    """
    try Data(installedManifestText.utf8).write(to: installedManifestURL)

    let feedFileURL = workDir.appendingPathComponent("releases-feed.json")
    try Data(releasesFeedJSON.utf8).write(to: feedFileURL)

    let stableUpdate = try ChannelReleaseManager.checkForUpdates(
        channelOverride: .stable,
        releasesJSONFileURL: feedFileURL,
        persistCheckMetadata: true,
        env: chEnv
    )
    let ceUpdate = try ChannelReleaseManager.checkForUpdates(
        channelOverride: .cuttingEdge,
        releasesJSONFileURL: feedFileURL,
        persistCheckMetadata: false,
        env: chEnv
    )
    mockRunner.curlStdout = releasesFeedJSON
    let curlUpdate = try ChannelReleaseManager.checkForUpdates(
        channelOverride: .stable,
        releasesAPIURL: "https://api.github.com/repos/InSnh-Gd/GarnetRX/releases",
        env: chEnv
    )
    var rejectedHTTPFeed = false
    do {
        _ = try ChannelReleaseManager.checkForUpdates(
            channelOverride: .stable,
            releasesAPIURL: "http://api.github.com/repos/InSnh-Gd/GarnetRX/releases",
            env: chEnv
        )
    } catch ChannelConfigError.invalidURL(_) { rejectedHTTPFeed = true }

    // Candidate directory check with valid SHA256SUMS + tampered SHA256SUMS rejection.
    let candDir = workDir.appendingPathComponent("cand-030")
    try fm.createDirectory(at: candDir, withIntermediateDirectories: true)
    let candVerData = Data(stableVersionJSON.utf8)
    try candVerData.write(to: candDir.appendingPathComponent("VERSION.json"))
    let candVerHash = ChannelReleaseManager.sha256Hex(of: candVerData)
    try Data("\(candVerHash)  ./VERSION.json\n".utf8).write(to: candDir.appendingPathComponent("SHA256SUMS"))
    let candUpdate = try ChannelReleaseManager.checkForUpdates(
        channelOverride: .stable,
        candidateURL: candDir,
        env: chEnv
    )
    try Data("\(String(repeating: "0", count: 64))  ./VERSION.json\n".utf8).write(to: candDir.appendingPathComponent("SHA256SUMS"))
    var rejectedTamperedCandidate = false
    do {
        _ = try ChannelReleaseManager.checkForUpdates(channelOverride: .stable, candidateURL: candDir, env: chEnv)
    } catch ChannelReleaseError.digestMismatch(path: "VERSION.json", expected: _, actual: _) {
        rejectedTamperedCandidate = true
    }

    let statusReport = ChannelReleaseManager.collectChannelStatus(env: chEnv)
    check("Channel update checks evaluate local feed, local verified candidate, mocked HTTPS curl, and reject HTTP or tampered candidate",
          stableUpdate.updateAvailable && stableUpdate.candidate.version.canonicalString == "0.2.7"
          && ceUpdate.updateAvailable && ceUpdate.decision?.kind == .channelSwitch
          && curlUpdate.updateAvailable && mockRunner.calls.contains(where: { $0.exe == "/usr/bin/curl" })
          && rejectedHTTPFeed
          && candUpdate.updateAvailable && candUpdate.candidate.version.canonicalString == "0.3.0"
          && rejectedTamperedCandidate
          && statusReport.installed?.version.canonicalString == "0.2.6"
          && statusReport.lastKnownLatestVersion == "0.2.7")

    // 8. ChannelCLIArgs parsing.
    let cliStatus = try ChannelCLIArgs.parse(["status", "--json", "--sysroot", "/tmp/sr"])
    let cliSet = try ChannelCLIArgs.parse(["set", "cutting-edge", "--json"])
    let cliSetBeta = try ChannelCLIArgs.parse(["set", "beta", "--json"])
    let cliCheckBeta = try ChannelCLIArgs.parse(["check", "--channel", "beta"])
    let betaCliFeedJSON = """
    [
      { "tag_name": "v0.3.5", "prerelease": false, "draft": false },
      { "tag_name": "v0.3.6b1", "prerelease": true, "draft": false },
      { "tag_name": "v0.4.0-alpha", "prerelease": true, "draft": false }
    ]
    """
    let betaPick = try ChannelReleaseManager.parseGitHubReleasesJSON(Data(betaCliFeedJSON.utf8), for: .beta)
    let cePick = try ChannelReleaseManager.parseGitHubReleasesJSON(Data(betaCliFeedJSON.utf8), for: .cuttingEdge)
    let stablePick = try ChannelReleaseManager.parseGitHubReleasesJSON(Data(betaCliFeedJSON.utf8), for: .stable)
    let betaSavedCfg = GarnetChannelConfig(channel: .beta)
    _ = try ChannelReleaseManager.saveChannelConfig(betaSavedCfg, env: chEnv)
    let betaLoadedCfg = try ChannelReleaseManager.loadChannelConfig(env: chEnv)
    check("beta channel persists, selects beta over stable while excluding alpha, and parses via CLI",
          cliSetBeta == .set(channel: .beta, configPath: nil, sysRoot: nil, json: true)
          && cliCheckBeta == .check(
              channelOverride: .beta,
              candidatePath: nil,
              releasesJSONPath: nil,
              releasesURL: nil,
              forceChannel: false,
              configPath: nil,
              sysRoot: nil,
              json: false
          )
          && betaPick.descriptor.channel == .beta
          && betaPick.descriptor.version.canonicalString == "0.3.6-beta.1"
          && cePick.descriptor.version.canonicalString == "0.4.0-alpha"
          && stablePick.descriptor.version.canonicalString == "0.3.5"
          && betaLoadedCfg.config.channel == .beta)
    let feedPage = URL(string: "https://api.github.com/repos/InSnh-Gd/GarnetRX/releases")!
    let customFeed = URL(string: "https://example.com/feed.json")!
    check("Release feed asks GitHub for 100 entries and leaves other feeds alone",
          ChannelReleaseManager.releaseFeedPageURL(feedPage).absoluteString == feedPage.absoluteString + "?per_page=100"
          && ChannelReleaseManager.releaseFeedPageURL(customFeed) == customFeed)

    let cliCheck = try ChannelCLIArgs.parse(["check", "--channel", "stable", "--releases-json", "/tmp/r.json", "--force-channel"])
    var rejectedBadChannel = false
    do { _ = try ChannelCLIArgs.parse(["set", "nightly"]) }
    catch ChannelConfigError.invalidCLIArgs(_) { rejectedBadChannel = true }
    var rejectedConflict = false
    do { _ = try ChannelCLIArgs.parse(["check", "--candidate", "/tmp/a", "--releases-url", "https://example.com"]) }
    catch ChannelConfigError.invalidCLIArgs(_) { rejectedConflict = true }
    check("ChannelCLIArgs parses status/set/check and rejects invalid channel names or conflicting feed flags",
          cliStatus == .status(configPath: nil, sysRoot: "/tmp/sr", payloadPath: nil, json: true)
          && cliSet == .set(channel: .cuttingEdge, configPath: nil, sysRoot: nil, json: true)
          && cliCheck == .check(
              channelOverride: .stable,
              candidatePath: nil,
              releasesJSONPath: "/tmp/r.json",
              releasesURL: nil,
              forceChannel: true,
              configPath: nil,
              sysRoot: nil,
              json: false
          )
          && rejectedBadChannel && rejectedConflict)
}
