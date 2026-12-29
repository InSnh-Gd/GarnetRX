import Foundation
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif

public enum VulkanAppCategory: String, Codable, Equatable, Sendable {
    case cat1LibVulkan = "cat1-libvulkan"
    case cat15LibVulkanPath = "cat1.5-libvulkan-path"
    case cat2DirectMoltenVK = "cat2-direct-moltenvk"
    case cat3WineCrossOver = "cat3-wine-crossover"

    public var displayName: String {
        switch self {
        case .cat1LibVulkan: return "Cat 1 (libvulkan)"
        case .cat15LibVulkanPath: return "Cat 1.5 (LIBVULKAN_PATH)"
        case .cat2DirectMoltenVK: return "Cat 2 (direct libMoltenVK -> GarnetMetal)"
        case .cat3WineCrossOver: return "Cat 3 (Wine/CrossOver)"
        }
    }

    public var routesDirectlyToRADV: Bool {
        self != .cat2DirectMoltenVK
    }
}

public struct ScannedVulkanApp: Codable, Equatable, Identifiable, Sendable {
    public var id: String { appPath }
    public let name: String
    public let source: String
    public let appPath: String
    public let bundleId: String?
    public let executablePath: String?
    public let category: VulkanAppCategory
    public let evidence: [String]
    public let isDenylisted: Bool
    public let routingSummary: String

    public init(
        name: String,
        source: String,
        appPath: String,
        bundleId: String?,
        executablePath: String?,
        category: VulkanAppCategory,
        evidence: [String],
        isDenylisted: Bool,
        routingSummary: String
    ) {
        self.name = name
        self.source = source
        self.appPath = appPath
        self.bundleId = bundleId
        self.executablePath = executablePath
        self.category = category
        self.evidence = evidence
        self.isDenylisted = isDenylisted
        self.routingSummary = routingSummary
    }
}

public struct VulkanScanReport: Codable, Equatable, Sendable {
    public let steamLibraryPaths: [String]
    public let apps: [ScannedVulkanApp]
    public let bottles: [VulkanBottleInfo]

    public init(
        steamLibraryPaths: [String],
        apps: [ScannedVulkanApp],
        bottles: [VulkanBottleInfo]
    ) {
        self.steamLibraryPaths = steamLibraryPaths
        self.apps = apps
        self.bottles = bottles
    }
}

public struct SteamOverrideResult: Codable, Equatable, Sendable {
    public let appId: String
    public let vdfPath: String
    public let backupPath: String?
    public let action: String
    public let previousLaunchOptions: String
    public let updatedLaunchOptions: String
    public let changed: Bool
}

public enum WineEngineKind: String, Codable, Equatable, Sendable {
    case crossover
    case sikarugir
    case kegworks
    case whisky
    case homebrewWine = "homebrew-wine"
}

public enum WineBridgeStrategy: String, Codable, Equatable, Sendable {
    case t1LibVulkan = "T1"
    case t2CxBottleDyld = "T2"
    case t4bCxRootMirror = "T4b"

    public var displayName: String {
        switch self {
        case .t1LibVulkan: return "T1 (Pure VK_DRIVER_FILES)"
        case .t2CxBottleDyld: return "T2 (cxbottle.conf DYLD_LIBRARY_PATH)"
        case .t4bCxRootMirror: return "T4b (External CX_ROOT Mirror)"
        }
    }
}

public struct CrossOverEntitlementProbe: Codable, Equatable, Sendable {
    public let crossOverAppPath: String
    public let wineloaderPath: String
    public let hardenedRuntime: Bool
    public let allowDyldEnvVars: Bool
    public let selectedStrategy: WineBridgeStrategy
    public let detail: String
}

public struct VulkanBottleInfo: Codable, Equatable, Identifiable, Sendable {
    public var id: String { bottlePath }
    public let name: String
    public let engine: WineEngineKind
    public let bottlePath: String
    public let enabled: Bool
    public let opengl46Enabled: Bool
    public let activeStrategy: WineBridgeStrategy?
    public let recommendedStrategy: WineBridgeStrategy
    public let cxRootMirrorPath: String?
    public let detail: String

    public init(
        name: String,
        engine: WineEngineKind,
        bottlePath: String,
        enabled: Bool,
        opengl46Enabled: Bool = false,
        activeStrategy: WineBridgeStrategy?,
        recommendedStrategy: WineBridgeStrategy,
        cxRootMirrorPath: String?,
        detail: String
    ) {
        self.name = name
        self.engine = engine
        self.bottlePath = bottlePath
        self.enabled = enabled
        self.opengl46Enabled = opengl46Enabled
        self.activeStrategy = activeStrategy
        self.recommendedStrategy = recommendedStrategy
        self.cxRootMirrorPath = cxRootMirrorPath
        self.detail = detail
    }
}

public struct BottleActionResult: Codable, Equatable, Sendable {
    public let bottleName: String
    public let bottlePath: String
    public let engine: WineEngineKind
    public let strategy: WineBridgeStrategy?
    public let action: String
    public let cxRootMirrorPath: String?
    public let backupPath: String?
    public let opengl46Enabled: Bool
    public let message: String

    public init(
        bottleName: String,
        bottlePath: String,
        engine: WineEngineKind,
        strategy: WineBridgeStrategy?,
        action: String,
        cxRootMirrorPath: String?,
        backupPath: String?,
        opengl46Enabled: Bool = false,
        message: String
    ) {
        self.bottleName = bottleName
        self.bottlePath = bottlePath
        self.engine = engine
        self.strategy = strategy
        self.action = action
        self.cxRootMirrorPath = cxRootMirrorPath
        self.backupPath = backupPath
        self.opengl46Enabled = opengl46Enabled
        self.message = message
    }
}

public struct BottleRunPlan: Codable, Equatable, Sendable {
    public let bottleName: String
    public let bottlePath: String
    public let strategy: WineBridgeStrategy
    public let executablePath: String
    public let arguments: [String]
    public let environment: [String: String]
}

private struct ManagedBottleState: Codable, Equatable {
    let version: Int
    let bottleName: String
    let engine: WineEngineKind
    let strategy: WineBridgeStrategy
    let cxRootMirrorPath: String?
    let crossOverAppPath: String?
    let opengl46Enabled: Bool?
    let opengl32HadBackup: Bool?
    let updatedAt: String
}

extension VulkanRoutingManager {
    private static let garnetSteamLaunchMarker = "--env GARNET_VULKAN_LAUNCH=1"
    private static let managedBottleStateFile = ".garnet-vulkan-state.json"
    private static let cxBottleBackupSuffix = ".garnet-orig"

    // MARK: - Pure Swift Mach-O LC_LOAD_DYLIB Inspector (Read-Only)

    /// Parses `LC_LOAD_DYLIB` / `LC_LOAD_WEAK_DYLIB` / `LC_REEXPORT_DYLIB` / `LC_LOAD_UPWARD_DYLIB`
    /// install names from a thin 64-bit or Fat/Universal Mach-O binary without spawning external tools.
    public static func inspectMachOLoadedDylibs(at binaryURL: URL) -> [String] {
        guard let data = try? Data(contentsOf: binaryURL, options: [.mappedIfSafe]),
              data.count >= 32 else {
            return []
        }

        func readU32LE(_ offset: Int) -> UInt32? {
            guard offset >= 0, offset + 4 <= data.count else { return nil }
            return UInt32(data[offset])
                | (UInt32(data[offset + 1]) << 8)
                | (UInt32(data[offset + 2]) << 16)
                | (UInt32(data[offset + 3]) << 24)
        }

        func readU32BE(_ offset: Int) -> UInt32? {
            guard offset >= 0, offset + 4 <= data.count else { return nil }
            return (UInt32(data[offset]) << 24)
                | (UInt32(data[offset + 1]) << 16)
                | (UInt32(data[offset + 2]) << 8)
                | UInt32(data[offset + 3])
        }

        func parseMachO64Slice(sliceOffset: Int, sliceSize: Int) -> [String] {
            guard sliceOffset >= 0, sliceSize >= 32, sliceOffset + sliceSize <= data.count else {
                return []
            }
            guard let magic = readU32LE(sliceOffset), magic == 0xFEEDFACF else {
                return []
            }
            guard let ncmds = readU32LE(sliceOffset + 16),
                  let sizeofcmds = readU32LE(sliceOffset + 20) else {
                return []
            }
            let cmdsEnd = sliceOffset + 32 + Int(sizeofcmds)
            guard cmdsEnd <= sliceOffset + sliceSize else { return [] }

            let dylibCmds: Set<UInt32> = [
                0x0000000C, // LC_LOAD_DYLIB
                0x80000018, // LC_LOAD_WEAK_DYLIB
                0x8000001F, // LC_REEXPORT_DYLIB
                0x00000020, // LC_LAZY_LOAD_DYLIB
                0x80000023  // LC_LOAD_UPWARD_DYLIB
            ]

            var cursor = sliceOffset + 32
            var libs: [String] = []
            for _ in 0..<Int(min(ncmds, 4096)) {
                guard cursor + 8 <= cmdsEnd,
                      let cmd = readU32LE(cursor),
                      let cmdSize = readU32LE(cursor + 4),
                      cmdSize >= 8,
                      cursor + Int(cmdSize) <= cmdsEnd else {
                    break
                }
                if dylibCmds.contains(cmd), cmdSize >= 24,
                   let strOffset = readU32LE(cursor + 8) {
                    let start = cursor + Int(strOffset)
                    let end = cursor + Int(cmdSize)
                    if start >= cursor + 24 && start < end {
                        var nullIdx = start
                        while nullIdx < end && data[nullIdx] != 0 {
                            nullIdx += 1
                        }
                        if nullIdx > start,
                           let path = String(data: data[start..<nullIdx], encoding: .utf8),
                           !libs.contains(path) {
                            libs.append(path)
                        }
                    }
                }
                cursor += Int(cmdSize)
            }
            return libs
        }

        let firstBE = readU32BE(0) ?? 0
        if firstBE == 0xCAFEBABE {
            // Fat binary (32-bit offsets)
            guard let nfat = readU32BE(4) else { return [] }
            var merged: [String] = []
            var seen: Set<String> = []
            for idx in 0..<Int(min(nfat, 16)) {
                let archOff = 8 + idx * 20
                guard let sliceOff = readU32BE(archOff + 8),
                      let sliceSize = readU32BE(archOff + 12) else { continue }
                for lib in parseMachO64Slice(sliceOffset: Int(sliceOff), sliceSize: Int(sliceSize)) {
                    if seen.insert(lib).inserted {
                        merged.append(lib)
                    }
                }
            }
            return merged
        }
        return parseMachO64Slice(sliceOffset: 0, sliceSize: data.count)
    }

    // MARK: - Read-Only App / Steam / Emulator Classification

    private static let cat15KnownIdentifiers: Set<String> = [
        "org.dolphin-emu.dolphin",
        "net.pcsx2.pcsx2",
        "org.duckstation.duckstation"
    ]

    private static let cat15KnownNames: Set<String> = [
        "dolphin",
        "pcsx2",
        "duckstation"
    ]

    private static let cat1KnownNames: Set<String> = [
        "rpcs3",
        "retroarch",
        "blender",
        "godot"
    ]

    private static let cat2KnownNames: Set<String> = [
        "ppsspp",
        "ppssppsdl",
        "cemu",
        "ryujinx",
        "ryubing"
    ]

    private static let cat3KnownNames: Set<String> = [
        "crossover",
        "sikarugir",
        "kegworks",
        "whisky"
    ]

    public static func classifyAppBundle(
        at appURL: URL,
        source: String,
        denylist: [VulkanDenylistEntry] = []
    ) -> ScannedVulkanApp? {
        let fm = FileManager.default
        let resolved = appURL.standardizedFileURL
        let plistURL = resolved.appendingPathComponent("Contents/Info.plist")
        guard fm.fileExists(atPath: plistURL.path),
              let data = try? Data(contentsOf: plistURL),
              let dict = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any] else {
            return nil
        }

        let displayName = (dict["CFBundleDisplayName"] as? String)
            ?? (dict["CFBundleName"] as? String)
            ?? resolved.deletingPathExtension().lastPathComponent
        let bid = (dict["CFBundleIdentifier"] as? String)?.trimmingCharacters(in: .whitespacesAndNewlines)
        let execName = ((dict["CFBundleExecutable"] as? String)?.trimmingCharacters(in: .whitespacesAndNewlines)).flatMap { $0.isEmpty ? nil : $0 }
            ?? resolved.deletingPathExtension().lastPathComponent
        let execURL = resolved.appendingPathComponent("Contents/MacOS").appendingPathComponent(execName)
        let execPath = fm.fileExists(atPath: execURL.path) ? execURL.path : nil

        let lowerName = displayName.lowercased()
        let lowerStem = resolved.deletingPathExtension().lastPathComponent.lowercased()
        let lowerBid = (bid ?? "").lowercased()

        let dylibs = execPath.map { inspectMachOLoadedDylibs(at: URL(fileURLWithPath: $0)) } ?? []
        let icdDir = resolved.appendingPathComponent("Contents/Resources/vulkan/icd.d")
        let bundledICDs = ((try? fm.contentsOfDirectory(atPath: icdDir.path)) ?? []).filter { $0.hasSuffix(".json") }
        let frameworksDir = resolved.appendingPathComponent("Contents/Frameworks")
        let frameworks = (try? fm.contentsOfDirectory(atPath: frameworksDir.path)) ?? []

        let linksLibVulkan = dylibs.contains { $0.lowercased().contains("libvulkan") }
        let linksMoltenVK = dylibs.contains { $0.lowercased().contains("libmoltenvk") || $0.lowercased().contains("moltenvk.framework") }
        let hasBundledLibVulkan = frameworks.contains { $0.lowercased().hasPrefix("libvulkan") && $0.lowercased().hasSuffix(".dylib") }
        let hasBundledMoltenVK = frameworks.contains { $0.lowercased().contains("moltenvk") }

        var evidence: [String] = []
        if linksLibVulkan { evidence.append("Mach-O LC_LOAD_DYLIB links libvulkan") }
        if linksMoltenVK { evidence.append("Mach-O LC_LOAD_DYLIB links libMoltenVK") }
        if !bundledICDs.isEmpty { evidence.append("Bundled ICD manifest(s): \(bundledICDs.sorted().joined(separator: ", "))") }
        if hasBundledLibVulkan { evidence.append("Contents/Frameworks contains libvulkan") }
        if hasBundledMoltenVK { evidence.append("Contents/Frameworks contains MoltenVK") }

        let category: VulkanAppCategory
        if cat3KnownNames.contains(where: { lowerName.contains($0) || lowerStem.contains($0) || lowerBid.contains($0) }) {
            category = .cat3WineCrossOver
            evidence.append("Recognized Wine/CrossOver runtime bundle")
        } else if cat15KnownIdentifiers.contains(lowerBid) || cat15KnownNames.contains(where: { lowerName.contains($0) || lowerStem.contains($0) }) {
            category = .cat15LibVulkanPath
            evidence.append("Supports official LIBVULKAN_PATH loader override")
        } else if linksLibVulkan || hasBundledLibVulkan || !bundledICDs.isEmpty
            || cat1KnownNames.contains(where: { lowerName.contains($0) || lowerStem.contains($0) }) {
            category = .cat1LibVulkan
        } else if linksMoltenVK || hasBundledMoltenVK
            || cat2KnownNames.contains(where: { lowerName.contains($0) || lowerStem.contains($0) }) {
            category = .cat2DirectMoltenVK
        } else {
            return nil
        }

        let isDenied = denylist.contains { item in
            if let bid, !bid.isEmpty, item.bundleId == bid { return true }
            if let execPath, !execPath.isEmpty, item.executablePath == execPath { return true }
            if !item.basename.isEmpty && item.basename == execName { return true }
            return false
        }

        let summary: String
        if isDenied && category != .cat2DirectMoltenVK {
            summary = "Opted out via vulkan-denylist.json -> RADV delegates to bundled MoltenVK -> GarnetMetal."
        } else {
            switch category {
            case .cat1LibVulkan:
                summary = "Zero-mod direct RADV via VK_DRIVER_FILES + VK_ICD_FILENAMES."
            case .cat15LibVulkanPath:
                summary = "Zero-mod direct RADV via LIBVULKAN_PATH=/Library/Vulkan/lib/libvulkan.1.dylib."
            case .cat2DirectMoltenVK:
                summary = "Direct libMoltenVK.dylib without loader escape hatch; stays unmodified and runs safely via MoltenVK -> GarnetMetal."
            case .cat3WineCrossOver:
                summary = "Wine/CrossOver runtime; manage bottles via garnetctl vulkan bottle (zero .app mutation)."
            }
        }

        return ScannedVulkanApp(
            name: displayName,
            source: source,
            appPath: resolved.path,
            bundleId: bid,
            executablePath: execPath,
            category: category,
            evidence: evidence,
            isDenylisted: isDenied,
            routingSummary: summary
        )
    }

    public static func parseSteamLibraryFoldersVDF(_ content: String) -> [String] {
        var paths: [String] = []
        var seen: Set<String> = []
        let lines = content.components(separatedBy: .newlines)
        for line in lines {
            guard let pair = parseVDFKeyValueLine(line) else { continue }
            let keyLower = pair.key.lowercased()
            if keyLower == "path" {
                let normalized = URL(fileURLWithPath: pair.value).standardizedFileURL.path
                if !normalized.isEmpty && seen.insert(normalized).inserted {
                    paths.append(normalized)
                }
            }
        }
        return paths
    }

    public static func scanInstalledApps(env: HostEnvironment) -> VulkanScanReport {
        let fm = FileManager.default
        let denylist = (try? loadDenylist(scope: .merged, env: env)) ?? []
        var steamLibraries: [String] = []
        var seenLibs: Set<String> = []
        var foundApps: [ScannedVulkanApp] = []
        var seenAppPaths: Set<String> = []

        func appendApp(_ app: ScannedVulkanApp?) {
            guard let app, seenAppPaths.insert(app.appPath).inserted else { return }
            foundApps.append(app)
        }

        // 1. Discover Steam libraries from libraryfolders.vdf (read-only)
        for homeURL in env.candidateUserHomeURLs() {
            let steamBase = homeURL.appendingPathComponent("Library/Application Support/Steam")
            let vdfCandidates = [
                steamBase.appendingPathComponent("steamapps/libraryfolders.vdf"),
                steamBase.appendingPathComponent("config/libraryfolders.vdf")
            ]
            for vdf in vdfCandidates {
                guard let content = try? String(contentsOf: vdf, encoding: .utf8) else { continue }
                for libPath in parseSteamLibraryFoldersVDF(content) {
                    let mapped = env.url(forSystemPath: libPath).standardizedFileURL.path
                    if seenLibs.insert(mapped).inserted {
                        steamLibraries.append(mapped)
                    }
                }
            }
            if fm.fileExists(atPath: steamBase.appendingPathComponent("steamapps/common").path) {
                if seenLibs.insert(steamBase.path).inserted {
                    steamLibraries.append(steamBase.path)
                }
            }
        }

        for lib in steamLibraries {
            let commonURL = URL(fileURLWithPath: lib).appendingPathComponent("steamapps/common")
            guard let games = try? fm.contentsOfDirectory(atPath: commonURL.path) else { continue }
            for gameDir in games.sorted() {
                let gameURL = commonURL.appendingPathComponent(gameDir)
                if gameDir.hasSuffix(".app") {
                    appendApp(classifyAppBundle(at: gameURL, source: "Steam", denylist: denylist))
                    continue
                }
                if let subItems = try? fm.contentsOfDirectory(atPath: gameURL.path) {
                    for sub in subItems.sorted() where sub.hasSuffix(".app") {
                        appendApp(classifyAppBundle(at: gameURL.appendingPathComponent(sub), source: "Steam", denylist: denylist))
                    }
                }
            }
        }

        // 2. Scan /Applications and ~/Applications for emulators, native Vulkan apps, and Wine/CrossOver apps
        var appDirs: [URL] = [env.url(forSystemPath: "/Applications")]
        for home in env.candidateUserHomeURLs() {
            appDirs.append(home.appendingPathComponent("Applications"))
        }
        let knownWatchlist = cat15KnownNames.union(cat1KnownNames).union(cat2KnownNames).union(cat3KnownNames)
        for dir in appDirs {
            guard let items = try? fm.contentsOfDirectory(atPath: dir.path) else { continue }
            for item in items.sorted() where item.hasSuffix(".app") {
                let appURL = dir.appendingPathComponent(item)
                let stemLower = appURL.deletingPathExtension().lastPathComponent.lowercased()
                let isWatchlist = knownWatchlist.contains(where: { stemLower.contains($0) })
                if isWatchlist {
                    appendApp(classifyAppBundle(at: appURL, source: "Applications", denylist: denylist))
                } else {
                    // Only include non-watchlist apps if they explicitly bundle Vulkan ICD or link libvulkan/libMoltenVK.
                    if let classified = classifyAppBundle(at: appURL, source: "Applications", denylist: denylist),
                       !classified.evidence.isEmpty {
                        appendApp(classified)
                    }
                }
            }
        }

        let bottles = discoverBottles(env: env)
        return VulkanScanReport(
            steamLibraryPaths: steamLibraries,
            apps: foundApps.sorted { $0.name.localizedCaseInsensitiveCompare($1.name) == .orderedAscending },
            bottles: bottles
        )
    }

    // MARK: - Steam localconfig.vdf Optional Per-Game Override & Precision Strip

    public static func unescapeVDFString(_ raw: String) -> String {
        var out = ""
        var iter = raw.makeIterator()
        while let ch = iter.next() {
            if ch == "\\", let next = iter.next() {
                switch next {
                case "\"": out.append("\"")
                case "\\": out.append("\\")
                case "n": out.append("\n")
                case "t": out.append("\t")
                default:
                    out.append("\\")
                    out.append(next)
                }
            } else {
                out.append(ch)
            }
        }
        return out
    }

    public static func escapeVDFString(_ raw: String) -> String {
        var out = ""
        for ch in raw {
            switch ch {
            case "\\": out.append("\\\\")
            case "\"": out.append("\\\"")
            case "\n": out.append("\\n")
            case "\t": out.append("\\t")
            default: out.append(ch)
            }
        }
        return out
    }

    private static func parseVDFKeyValueLine(_ line: String) -> (indent: String, key: String, separator: String, value: String)? {
        let chars = Array(line)
        var i = 0
        while i < chars.count && (chars[i] == " " || chars[i] == "\t") {
            i += 1
        }
        let indent = String(chars[0..<i])
        guard i < chars.count && chars[i] == "\"" else { return nil }

        func readQuoted(from start: Int) -> (raw: String, nextIdx: Int)? {
            var idx = start + 1
            var raw = ""
            while idx < chars.count {
                let c = chars[idx]
                if c == "\\" && idx + 1 < chars.count {
                    raw.append(c)
                    raw.append(chars[idx + 1])
                    idx += 2
                    continue
                }
                if c == "\"" {
                    return (raw, idx + 1)
                }
                raw.append(c)
                idx += 1
            }
            return nil
        }

        guard let keyParsed = readQuoted(from: i) else { return nil }
        let sepStart = keyParsed.nextIdx
        var j = sepStart
        while j < chars.count && (chars[j] == " " || chars[j] == "\t") {
            j += 1
        }
        guard j > sepStart, j < chars.count, chars[j] == "\"" else { return nil }
        let separator = String(chars[sepStart..<j])
        guard let valParsed = readQuoted(from: j) else { return nil }
        // Ensure only whitespace remains after value
        var k = valParsed.nextIdx
        while k < chars.count && (chars[k] == " " || chars[k] == "\t" || chars[k] == "\r") {
            k += 1
        }
        guard k == chars.count else { return nil }
        return (indent, unescapeVDFString(keyParsed.raw), separator, unescapeVDFString(valParsed.raw))
    }

    private static func parseVDFSectionKeyLine(_ line: String) -> String? {
        let trimmed = line.trimmingCharacters(in: .whitespacesAndNewlines)
        guard trimmed.hasPrefix("\""), trimmed.hasSuffix("\""), trimmed.count >= 2 else {
            return nil
        }
        // Reject key-value lines containing an unescaped interior quote
        let inner = trimmed.dropFirst().dropLast()
        var escaped = false
        for ch in inner {
            if escaped {
                escaped = false
                continue
            }
            if ch == "\\" {
                escaped = true
                continue
            }
            if ch == "\"" {
                return nil
            }
        }
        return unescapeVDFString(String(inner))
    }

    /// Wraps or injects the macOS-valid Garnet Vulkan `open --env` launch command while
    /// preserving any user launch options verbatim for lossless round-trip stripping.
    public static func injectGarnetSteamLaunchOptions(
        existing: String,
        wsiMode: VulkanWSIPresentMode? = nil
    ) -> String {
        let base = stripGarnetSteamLaunchOptions(existing).stripped.trimmingCharacters(in: .whitespacesAndNewlines)
        var envParts = [
            garnetSteamLaunchMarker,
            "--env VK_DRIVER_FILES=\(GarnetPaths.vulkanICDPath)",
            "--env VK_ICD_FILENAMES=\(GarnetPaths.vulkanICDPath)"
        ]
        if let wsiMode, wsiMode != .auto {
            envParts.append("--env GARNET_WSI_PRESENT_MODE=\(wsiMode.rawValue)")
        }
        let envClause = envParts.joined(separator: " ")

        if base.isEmpty {
            return "/bin/sh -c 'open \(envClause) -nW \"$@\"' _ %command%"
        }
        if base.contains("%command%") {
            let garnetSegment = "/bin/sh -c 'open \(envClause) -nW \"$@\"' _ %command%"
            if let range = base.range(of: "%command%") {
                var out = base
                out.replaceSubrange(range, with: garnetSegment)
                return out
            }
        }
        return "/bin/sh -c 'open \(envClause) -nW \"$@\"' _ %command% --args \(base)"
    }

    /// Strips ONLY the Garnet Vulkan segment from a Steam `LaunchOptions` string,
    /// leaving all user-provided environment variables and flags intact.
    public static func stripGarnetSteamLaunchOptions(_ raw: String) -> (stripped: String, changed: Bool) {
        // 1. Current space- and quote-safe wrapper: /bin/sh -c 'open --env GARNET_VULKAN_LAUNCH=1 ... -nW "$@"' _ %command%
        let safePrefix = "/bin/sh -c 'open \(garnetSteamLaunchMarker) "
        let safeSuffix = " -nW \"$@\"' _ %command%"
        if let startRange = raw.range(of: safePrefix),
           let endRange = raw.range(of: safeSuffix, range: startRange.upperBound..<raw.endIndex) {
            let before = String(raw[..<startRange.lowerBound])
            let after = String(raw[endRange.upperBound...])
            let trimBefore = before.trimmingCharacters(in: .whitespaces)
            let trimAfter = after.trimmingCharacters(in: .whitespaces)

            if trimBefore.isEmpty && trimAfter.hasPrefix("--args ") {
                let userArgs = String(trimAfter.dropFirst("--args ".count)).trimmingCharacters(in: .whitespaces)
                return (userArgs, true)
            }
            if trimBefore.isEmpty && trimAfter.isEmpty {
                return ("", true)
            }
            var rebuilt = ""
            if !trimBefore.isEmpty { rebuilt += trimBefore + " " }
            rebuilt += "%command%"
            if !trimAfter.isEmpty { rebuilt += " " + trimAfter }
            return (rebuilt, true)
        }

        // 2. Legacy double-quoted wrapper fallback (pre-v0.2.1 configs)
        let prefix = "/bin/sh -c \"open \(garnetSteamLaunchMarker) "
        guard let startRange = raw.range(of: prefix) else {
            return (raw, false)
        }
        guard let closeQuote = raw.range(of: "\"", options: .backwards, range: startRange.upperBound..<raw.endIndex) else {
            return (raw, false)
        }
        let inside = String(raw[startRange.upperBound..<closeQuote.lowerBound])
        let before = String(raw[..<startRange.lowerBound])
        let after = String(raw[closeQuote.upperBound...])

        if let argsRange = inside.range(of: " -nW %command% --args ") {
            let userArgs = String(inside[argsRange.upperBound...]).trimmingCharacters(in: .whitespaces)
            let combined = [before.trimmingCharacters(in: .whitespaces), userArgs, after.trimmingCharacters(in: .whitespaces)]
                .filter { !$0.isEmpty }
                .joined(separator: " ")
            return (combined, true)
        }

        if inside.hasSuffix(" -nW %command%") {
            let trimBefore = before.trimmingCharacters(in: .whitespaces)
            let trimAfter = after.trimmingCharacters(in: .whitespaces)
            if trimBefore.isEmpty && trimAfter.isEmpty {
                return ("", true)
            }
            var rebuilt = ""
            if !trimBefore.isEmpty { rebuilt += trimBefore + " " }
            rebuilt += "%command%"
            if !trimAfter.isEmpty { rebuilt += " " + trimAfter }
            return (rebuilt, true)
        }

        return (raw, false)
    }

    public static func discoverSteamLocalConfigFiles(env: HostEnvironment) -> [URL] {
        let fm = FileManager.default
        var results: [URL] = []
        var seen: Set<String> = []
        for home in env.candidateUserHomeURLs() {
            let userdata = home.appendingPathComponent("Library/Application Support/Steam/userdata")
            guard let users = try? fm.contentsOfDirectory(atPath: userdata.path) else { continue }
            for uid in users.sorted() {
                let vdf = userdata.appendingPathComponent(uid).appendingPathComponent("config/localconfig.vdf")
                if fm.fileExists(atPath: vdf.path), seen.insert(vdf.path).inserted {
                    results.append(vdf)
                }
            }
        }
        return results
    }

    public static func updateSteamLocalConfig(
        vdfURL: URL,
        appId: String,
        overrideEnabled: Bool,
        wsiMode: VulkanWSIPresentMode? = nil,
        env: HostEnvironment
    ) throws -> SteamOverrideResult {
        guard !appId.isEmpty, appId.allSatisfy({ $0.isNumber }) else {
            throw VulkanRoutingError.invalidInput("Steam AppID must be numeric (got '\(appId)')")
        }
        if isSteamRunning(env: env) {
            throw VulkanRoutingError.steamRunning(
                "Quit Steam completely before editing localconfig.vdf so Steam does not overwrite changes on exit."
            )
        }
        try assertNotSymlink(url: vdfURL)
        guard FileManager.default.fileExists(atPath: vdfURL.path) else {
            throw VulkanRoutingError.notFound("Steam localconfig.vdf not found at \(vdfURL.path)")
        }

        let original = try String(contentsOf: vdfURL, encoding: .utf8)
        let edit = editLocalConfigVDFContent(
            original,
            targetAppId: appId,
            overrideEnabled: overrideEnabled,
            wsiMode: wsiMode
        )
        guard edit.foundApp else {
            throw VulkanRoutingError.notFound("Steam AppID \(appId) not found under apps section in \(vdfURL.path)")
        }
        guard edit.changed else {
            return SteamOverrideResult(
                appId: appId,
                vdfPath: vdfURL.path,
                backupPath: nil,
                action: overrideEnabled ? "override" : "clear",
                previousLaunchOptions: edit.previousOptions,
                updatedLaunchOptions: edit.updatedOptions,
                changed: false
            )
        }

        let timestamp = ISO8601DateFormatter().string(from: Date()).replacingOccurrences(of: ":", with: "")
        let backupURL = URL(fileURLWithPath: vdfURL.path + ".garnet-backup-\(timestamp)-\(UUID().uuidString.prefix(6))")
        try FileManager.default.copyItem(at: vdfURL, to: backupURL)
        try edit.updatedContent.write(to: vdfURL, atomically: true, encoding: .utf8)

        return SteamOverrideResult(
            appId: appId,
            vdfPath: vdfURL.path,
            backupPath: backupURL.path,
            action: overrideEnabled ? "override" : "clear",
            previousLaunchOptions: edit.previousOptions,
            updatedLaunchOptions: edit.updatedOptions,
            changed: true
        )
    }

    public static func editLocalConfigVDFContent(
        _ content: String,
        targetAppId: String?,
        overrideEnabled: Bool,
        wsiMode: VulkanWSIPresentMode? = nil
    ) -> (updatedContent: String, foundApp: Bool, changed: Bool, previousOptions: String, updatedOptions: String) {
        let lines = content.components(separatedBy: "\n")
        var stack: [String] = []
        var pendingSection: String?
        var inTargetApp = false
        var targetAppDepth = -1
        var targetIndent = "\t\t\t\t\t\t"
        var sawLaunchOptionsInTarget = false
        var foundApp = false
        var changed = false
        var prevOpts = ""
        var newOpts = ""

        var out: [String] = []
        out.reserveCapacity(lines.count + 2)

        for rawLine in lines {
            let trimmed = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)

            if trimmed == "{" {
                let sec = pendingSection ?? ""
                pendingSection = nil
                stack.append(sec)
                if stack.count >= 2 && stack[stack.count - 2].lowercased() == "apps" {
                    let currentApp = sec
                    if targetAppId == nil || currentApp == targetAppId {
                        inTargetApp = true
                        targetAppDepth = stack.count
                        sawLaunchOptionsInTarget = false
                        if currentApp == targetAppId {
                            foundApp = true
                        }
                    }
                }
                out.append(rawLine)
                continue
            }

            if trimmed == "}" {
                if inTargetApp && stack.count == targetAppDepth {
                    if overrideEnabled, let targetAppId, stack.last == targetAppId, !sawLaunchOptionsInTarget {
                        let injected = injectGarnetSteamLaunchOptions(existing: "", wsiMode: wsiMode)
                        out.append("\(targetIndent)\"LaunchOptions\"\t\t\"\(escapeVDFString(injected))\"")
                        prevOpts = ""
                        newOpts = injected
                        changed = true
                    }
                    inTargetApp = false
                    targetAppDepth = -1
                }
                if !stack.isEmpty {
                    stack.removeLast()
                }
                pendingSection = nil
                out.append(rawLine)
                continue
            }

            if inTargetApp && stack.count == targetAppDepth,
               let kv = parseVDFKeyValueLine(rawLine) {
                targetIndent = kv.indent
                if kv.key == "LaunchOptions" {
                    sawLaunchOptionsInTarget = true
                    let currentVal = kv.value
                    let nextVal: String
                    if overrideEnabled {
                        nextVal = injectGarnetSteamLaunchOptions(existing: currentVal, wsiMode: wsiMode)
                    } else {
                        nextVal = stripGarnetSteamLaunchOptions(currentVal).stripped
                    }
                    if nextVal != currentVal {
                        changed = true
                    }
                    prevOpts = currentVal
                    newOpts = nextVal
                    out.append("\(kv.indent)\"LaunchOptions\"\(kv.separator)\"\(escapeVDFString(nextVal))\"")
                    continue
                }
            }

            if let secName = parseVDFSectionKeyLine(rawLine) {
                pendingSection = secName
            } else if !trimmed.isEmpty {
                pendingSection = nil
            }
            out.append(rawLine)
        }

        return (out.joined(separator: "\n"), foundApp, changed, prevOpts, newOpts)
    }

    public static func stripAllGarnetSteamOverrides(env: HostEnvironment, dryRun: Bool = false) -> [String] {
        let vdfs = discoverSteamLocalConfigFiles(env: env)
        guard !vdfs.isEmpty else { return [] }
        if !dryRun && isSteamRunning(env: env) {
            return []
        }
        var cleaned: [String] = []
        for vdfURL in vdfs {
            guard (try? assertNotSymlink(url: vdfURL)) != nil,
                  let content = try? String(contentsOf: vdfURL, encoding: .utf8) else {
                continue
            }
            let edit = editLocalConfigVDFContent(content, targetAppId: nil, overrideEnabled: false)
            if edit.changed {
                if !dryRun {
                    let timestamp = ISO8601DateFormatter().string(from: Date()).replacingOccurrences(of: ":", with: "")
                    let backupURL = URL(fileURLWithPath: vdfURL.path + ".garnet-uninstall-backup-\(timestamp)-\(UUID().uuidString.prefix(6))")
                    try? FileManager.default.copyItem(at: vdfURL, to: backupURL)
                    try? edit.updatedContent.write(to: vdfURL, atomically: true, encoding: .utf8)
                }
                cleaned.append(vdfURL.path)
            }
        }
        return cleaned
    }

    // MARK: - Zero-Mod CrossOver / Wine Bottle Manager (T1 / T2 / T4b)

    public static func locateCrossOverApp(explicitPath: String? = nil, env: HostEnvironment) -> URL? {
        let fm = FileManager.default
        var candidates: [URL] = []
        if let explicitPath, !explicitPath.isEmpty {
            candidates.append(URL(fileURLWithPath: explicitPath).standardizedFileURL)
        }
        candidates.append(env.url(forSystemPath: "/Applications/CrossOver.app"))
        for home in env.candidateUserHomeURLs() {
            candidates.append(home.appendingPathComponent("Applications/CrossOver.app"))
        }
        for c in candidates {
            let shared = c.appendingPathComponent("Contents/SharedSupport/CrossOver")
            if fm.fileExists(atPath: shared.path) {
                return c
            }
        }
        return nil
    }

    public static func parseCodesignEntitlementsAllowDyld(_ output: String) -> Bool {
        guard let xmlStart = output.range(of: "<?xml") ?? output.range(of: "<plist") else {
            return false
        }
        let xmlSlice: Substring
        if let xmlEnd = output.range(of: "</plist>", options: .backwards, range: xmlStart.lowerBound..<output.endIndex) {
            xmlSlice = output[xmlStart.lowerBound..<xmlEnd.upperBound]
        } else {
            xmlSlice = output[xmlStart.lowerBound...]
        }
        guard let data = String(xmlSlice).data(using: .utf8),
              let obj = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil),
              let dict = obj as? [String: Any] else {
            return false
        }
        return (dict["com.apple.security.cs.allow-dyld-environment-variables"] as? Bool) == true
    }

    public static func probeCrossOverEntitlements(
        crossOverAppURL: URL,
        env: HostEnvironment
    ) -> CrossOverEntitlementProbe {
        let shared = crossOverAppURL.appendingPathComponent("Contents/SharedSupport/CrossOver")
        let fm = FileManager.default
        let wineloaderCandidates = [
            shared.appendingPathComponent("bin/wineloader"),
            shared.appendingPathComponent("bin/wineloader64"),
            shared.appendingPathComponent("CrossOver-Hosted Application/wineloader")
        ]
        let loaderURL = wineloaderCandidates.first(where: { fm.fileExists(atPath: $0.path) })
            ?? shared.appendingPathComponent("bin/wineloader")

        let entRes = env.runner.run("/usr/bin/codesign", ["-d", "--entitlements", ":-", loaderURL.path])
        let combinedEnt = entRes.stdout + "\n" + entRes.stderr
        let allowDyld = parseCodesignEntitlementsAllowDyld(combinedEnt)

        let infoRes = env.runner.run("/usr/bin/codesign", ["-dvv", loaderURL.path])
        let combinedInfo = (infoRes.stdout + "\n" + infoRes.stderr).lowercased()
        let isUnsigned = infoRes.exitCode != 0 && combinedInfo.contains("not signed")
        let hardenedRuntime = !isUnsigned && (combinedInfo.contains("(runtime)") || combinedInfo.contains("flags=0x10000") || entRes.exitCode == 0)

        let strategy: WineBridgeStrategy
        let detail: String
        if allowDyld {
            strategy = .t2CxBottleDyld
            detail = "wineloader carries com.apple.security.cs.allow-dyld-environment-variables=true; T2 cxbottle.conf DYLD_LIBRARY_PATH is permitted."
        } else if isUnsigned {
            strategy = .t2CxBottleDyld
            detail = "wineloader is unsigned without Hardened Runtime; T2 cxbottle.conf DYLD_LIBRARY_PATH is permitted."
        } else {
            strategy = .t4bCxRootMirror
            detail = "wineloader enforces Hardened Runtime without allow-dyld-environment-variables; auto-selecting T4b external CX_ROOT symlink mirror (zero CrossOver.app edits, zero DYLD_*)."
        }

        return CrossOverEntitlementProbe(
            crossOverAppPath: crossOverAppURL.path,
            wineloaderPath: loaderURL.path,
            hardenedRuntime: hardenedRuntime,
            allowDyldEnvVars: allowDyld,
            selectedStrategy: strategy,
            detail: detail
        )
    }

    public static func discoverBottles(env: HostEnvironment, crossOverAppPath: String? = nil) -> [VulkanBottleInfo] {
        let fm = FileManager.default
        let decoder = JSONDecoder()
        let cxApp = locateCrossOverApp(explicitPath: crossOverAppPath, env: env)
        let cxProbe = cxApp.map { probeCrossOverEntitlements(crossOverAppURL: $0, env: env) }
        let cxRecommended = cxProbe?.selectedStrategy ?? .t4bCxRootMirror

        var bottles: [VulkanBottleInfo] = []
        var seen: Set<String> = []

        func loadState(in bottleURL: URL) -> ManagedBottleState? {
            let stateURL = bottleURL.appendingPathComponent(managedBottleStateFile)
            guard let data = try? Data(contentsOf: stateURL) else { return nil }
            return try? decoder.decode(ManagedBottleState.self, from: data)
        }

        for home in env.candidateUserHomeURLs() {
            // 1. CrossOver bottles
            let cxBottlesDir = home.appendingPathComponent("Library/Application Support/CrossOver/Bottles")
            if let names = try? fm.contentsOfDirectory(atPath: cxBottlesDir.path) {
                for name in names.sorted() {
                    let bURL = cxBottlesDir.appendingPathComponent(name)
                    let confURL = bURL.appendingPathComponent("cxbottle.conf")
                    guard fm.fileExists(atPath: confURL.path), seen.insert(bURL.path).inserted else { continue }
                    let state = loadState(in: bURL)
                    let glActive = state?.opengl46Enabled == true
                    let detail = state.map {
                        let glSuffix = ($0.opengl46Enabled == true) ? " + OpenGL 4.6 WGL Zink" : ""
                        return "Active strategy: \($0.strategy.displayName)\(glSuffix)"
                    } ?? (cxProbe?.detail ?? "CrossOver bottle; defaults to T4b external CX_ROOT mirror.")
                    bottles.append(VulkanBottleInfo(
                        name: name,
                        engine: .crossover,
                        bottlePath: bURL.path,
                        enabled: state != nil,
                        opengl46Enabled: glActive,
                        activeStrategy: state?.strategy,
                        recommendedStrategy: cxRecommended,
                        cxRootMirrorPath: state?.cxRootMirrorPath,
                        detail: detail
                    ))
                }
            }

            // 2. Sikarugir / Kegworks bottles
            let sikarugirRoots: [(URL, WineEngineKind)] = [
                (home.appendingPathComponent("Library/Application Support/Sikarugir/Bottles"), .sikarugir),
                (home.appendingPathComponent("Applications/Sikarugir"), .sikarugir),
                (home.appendingPathComponent("Applications/Kegworks"), .kegworks)
            ]
            for (dir, kind) in sikarugirRoots {
                guard let names = try? fm.contentsOfDirectory(atPath: dir.path) else { continue }
                for name in names.sorted() {
                    let bURL = dir.appendingPathComponent(name)
                    var isDir: ObjCBool = false
                    guard fm.fileExists(atPath: bURL.path, isDirectory: &isDir), isDir.boolValue else { continue }
                    let hasPrefix = fm.fileExists(atPath: bURL.appendingPathComponent("drive_c").path)
                        || fm.fileExists(atPath: bURL.appendingPathComponent("Contents/SharedSupport/prefix/drive_c").path)
                    guard hasPrefix, seen.insert(bURL.path).inserted else { continue }
                    let state = loadState(in: bURL)
                    let glActive = state?.opengl46Enabled == true
                    bottles.append(VulkanBottleInfo(
                        name: bURL.deletingPathExtension().lastPathComponent,
                        engine: kind,
                        bottlePath: bURL.path,
                        enabled: state != nil,
                        opengl46Enabled: glActive,
                        activeStrategy: state?.strategy,
                        recommendedStrategy: .t1LibVulkan,
                        cxRootMirrorPath: nil,
                        detail: glActive
                            ? "Uses libvulkan.1.dylib engine; T1 direct RADV + OpenGL 4.6 WGL Zink."
                            : "Uses libvulkan.1.dylib engine; T1 pure VK_DRIVER_FILES + VK_ICD_FILENAMES."
                    ))
                }
            }

            // 3. Whisky bottles
            let whiskyDir = home.appendingPathComponent("Library/Containers/com.isaacmarovitz.Whisky/Bottles")
            if let names = try? fm.contentsOfDirectory(atPath: whiskyDir.path) {
                for name in names.sorted() {
                    let bURL = whiskyDir.appendingPathComponent(name)
                    guard fm.fileExists(atPath: bURL.appendingPathComponent("drive_c").path),
                          seen.insert(bURL.path).inserted else { continue }
                    let state = loadState(in: bURL)
                    let glActive = state?.opengl46Enabled == true
                    bottles.append(VulkanBottleInfo(
                        name: name,
                        engine: .whisky,
                        bottlePath: bURL.path,
                        enabled: state != nil,
                        opengl46Enabled: glActive,
                        activeStrategy: state?.strategy,
                        recommendedStrategy: .t1LibVulkan,
                        cxRootMirrorPath: nil,
                        detail: glActive
                            ? "Whisky bottle; T1 direct RADV + OpenGL 4.6 WGL Zink."
                            : "Whisky bottle; configure with T1 pure VK_DRIVER_FILES + VK_ICD_FILENAMES."
                    ))
                }
            }
        }

        return bottles.sorted { $0.name.localizedCaseInsensitiveCompare($1.name) == .orderedAscending }
    }

    /// Updates a CrossOver `cxbottle.conf` `[EnvironmentVariables]` section cleanly:
    /// removes `CX_GRAPHICS_BACKEND = "wine"` (which caps OpenGL 4.1), sets requested vars,
    /// and never injects `DYLD_INSERT_LIBRARIES`.
    public static func editCxBottleConf(
        _ content: String,
        setEnv: [String: String],
        removeKeys: Set<String>
    ) -> String {
        let lines = content.components(separatedBy: "\n")
        var out: [String] = []
        var inEnvSection = false
        var sawEnvSection = false
        var writtenKeys: Set<String> = []

        func flushPendingEnv() {
            for key in setEnv.keys.sorted() where !writtenKeys.contains(key) {
                if let val = setEnv[key] {
                    out.append("\"\(key)\" = \"\(val)\"")
                    writtenKeys.insert(key)
                }
            }
        }

        for line in lines {
            let trimmed = line.trimmingCharacters(in: .whitespaces)
            if trimmed.hasPrefix("[") && trimmed.hasSuffix("]") {
                if inEnvSection {
                    flushPendingEnv()
                }
                inEnvSection = (trimmed == "[EnvironmentVariables]")
                if inEnvSection {
                    sawEnvSection = true
                }
                out.append(line)
                continue
            }

            if inEnvSection, let eqIdx = trimmed.firstIndex(of: "=") {
                var rawKey = String(trimmed[..<eqIdx]).trimmingCharacters(in: .whitespaces)
                if rawKey.hasPrefix("\"") && rawKey.hasSuffix("\"") && rawKey.count >= 2 {
                    rawKey = String(rawKey.dropFirst().dropLast())
                }
                if removeKeys.contains(rawKey) {
                    continue
                }
                if let newVal = setEnv[rawKey] {
                    out.append("\"\(rawKey)\" = \"\(newVal)\"")
                    writtenKeys.insert(rawKey)
                    continue
                }
            }

            out.append(line)
        }

        if inEnvSection {
            flushPendingEnv()
        } else if !sawEnvSection && !setEnv.isEmpty {
            if let last = out.last, !last.isEmpty {
                out.append("")
            }
            out.append("[EnvironmentVariables]")
            flushPendingEnv()
        }

        var joined = out.joined(separator: "\n")
        if !joined.hasSuffix("\n") {
            joined.append("\n")
        }
        return joined
    }

    /// Takes Garnet's changes out of `current` and keeps what was changed since in CrossOver itself.
    /// With no such change the result is `original`, byte for byte.
    public static func restoredCxBottleConf(current: String, original: String) -> String {
        let written = [
            "VK_DRIVER_FILES": GarnetPaths.vulkanICDPath,
            "VK_ICD_FILENAMES": GarnetPaths.vulkanICDPath,
            "DYLD_LIBRARY_PATH": GarnetPaths.vulkanMvkBridgeDir
        ]
        let removed = ["CX_GRAPHICS_BACKEND", "DYLD_INSERT_LIBRARIES", "DYLD_LIBRARY_PATH"]
        var setEnv: [String: String] = [:]
        var removeKeys: Set<String> = []
        func putBack(_ key: String) {
            if let value = readCxBottleEnvValue(original, key: key) {
                setEnv[key] = value
            } else {
                removeKeys.insert(key)
            }
        }
        // A key that no longer has the value Garnet left it with was changed by the user.
        for (key, value) in written where readCxBottleEnvValue(current, key: key) == value {
            putBack(key)
        }
        for key in removed where readCxBottleEnvValue(current, key: key) == nil {
            putBack(key)
        }

        let overridesKey = "WINEDLLOVERRIDES"
        let overrides = readCxBottleEnvValue(current, key: overridesKey)
        let originalOverrides = readCxBottleEnvValue(original, key: overridesKey)
        func entries(_ value: String?) -> [String] {
            (value ?? "").split(separator: ";").map { $0.trimmingCharacters(in: .whitespaces) }.filter { !$0.isEmpty }
        }
        if entries(overrides).contains("opengl32=n,b") {
            var kept = stripWineDllOverrides(overrides, dllName: "opengl32")
            if let originalEntry = entries(originalOverrides).first(where: { $0.lowercased().hasPrefix("opengl32=") }) {
                kept = mergeWineDllOverrides(kept, entry: originalEntry)
            }
            if entries(kept).sorted() == entries(originalOverrides).sorted() {
                kept = originalOverrides
            }
            if let kept {
                setEnv[overridesKey] = kept
            } else {
                removeKeys.insert(overridesKey)
            }
        }

        let restored = editCxBottleConf(current, setEnv: setEnv, removeKeys: removeKeys)
        func content(_ text: String) -> [String] {
            text.components(separatedBy: "\n")
                .map { $0.trimmingCharacters(in: .whitespaces) }
                .filter { !$0.isEmpty && $0 != "[EnvironmentVariables]" }
                .sorted()
        }
        return content(restored) == content(original) ? original : restored
    }

    /// Space-free, user-writable path for the CrossOver T4b CX_ROOT symlink mirror so non-root
    /// Garnet.app can build and remove it without failing EACCES inside root-owned /Library/Vulkan.
    public static func cxRootMirrorURL(env: HostEnvironment) -> URL {
        let uid = activeConsoleUID(env: env) ?? env.effectiveUID
        return env.url(forSystemPath: "/Users/Shared/Garnet/cxroot-\(uid)")
    }

    /// Builds an external space-free `CX_ROOT` symlink mirror in a user-writable directory
    /// mirroring every entry of `CrossOver.app/Contents/SharedSupport/CrossOver/*` EXCEPT
    /// `lib64/libMoltenVK.dylib` (and `lib/libMoltenVK.dylib` if present), which point to
    /// `/Library/Vulkan/garnet-mvk-bridge/libMoltenVK.dylib`. Zero `CrossOver.app` edits, zero `DYLD_*`.
    @discardableResult
    public static func buildCXRootMirror(
        crossOverAppURL: URL,
        env: HostEnvironment
    ) throws -> URL {
        let fm = FileManager.default
        let sourceRoot = crossOverAppURL
            .appendingPathComponent("Contents/SharedSupport/CrossOver")
            .standardizedFileURL
        guard fm.fileExists(atPath: sourceRoot.path) else {
            throw VulkanRoutingError.notFound("CrossOver SharedSupport root missing at \(sourceRoot.path)")
        }

        let bridgeTarget = GarnetPaths.vulkanMvkBridgeDylibPath
        let bridgeCheckURL = env.url(forSystemPath: bridgeTarget)
        var bridgeIsDir: ObjCBool = false
        guard fm.fileExists(atPath: bridgeCheckURL.path, isDirectory: &bridgeIsDir), !bridgeIsDir.boolValue else {
            throw VulkanRoutingError.notFound(
                "Garnet MoltenVK bridge missing at \(bridgeTarget); reinstall Garnet to install the Vulkan bridge before enabling CrossOver mirror routing"
            )
        }

        let mirrorURL = cxRootMirrorURL(env: env)
        try assertNotSymlink(url: mirrorURL)
        if fm.fileExists(atPath: mirrorURL.path) {
            try fm.removeItem(at: mirrorURL)
        }
        try fm.createDirectory(at: mirrorURL, withIntermediateDirectories: true)

        let topEntries = try fm.contentsOfDirectory(atPath: sourceRoot.path).sorted()
        for entry in topEntries {
            let srcEntry = sourceRoot.appendingPathComponent(entry)
            let dstEntry = mirrorURL.appendingPathComponent(entry)

            if entry == "lib64" || entry == "lib" {
                var isDir: ObjCBool = false
                if fm.fileExists(atPath: srcEntry.path, isDirectory: &isDir), isDir.boolValue {
                    try fm.createDirectory(at: dstEntry, withIntermediateDirectories: true)
                    let subEntries = try fm.contentsOfDirectory(atPath: srcEntry.path).sorted()
                    var swappedMvk = false
                    for sub in subEntries {
                        let dstSub = dstEntry.appendingPathComponent(sub)
                        if sub == "libMoltenVK.dylib" {
                            try fm.createSymbolicLink(atPath: dstSub.path, withDestinationPath: bridgeTarget)
                            swappedMvk = true
                        } else {
                            let srcSub = srcEntry.appendingPathComponent(sub)
                            try fm.createSymbolicLink(atPath: dstSub.path, withDestinationPath: srcSub.path)
                        }
                    }
                    if entry == "lib64" && !swappedMvk {
                        try fm.createSymbolicLink(
                            atPath: dstEntry.appendingPathComponent("libMoltenVK.dylib").path,
                            withDestinationPath: bridgeTarget
                        )
                    }
                    continue
                }
            }

            try fm.createSymbolicLink(atPath: dstEntry.path, withDestinationPath: srcEntry.path)
        }

        return mirrorURL
    }

    /// Reads a single environment value from the `[EnvironmentVariables]` section of a CrossOver `cxbottle.conf`.
    public static func readCxBottleEnvValue(_ content: String, key targetKey: String) -> String? {
        var inEnvSection = false
        for line in content.components(separatedBy: "\n") {
            let trimmed = line.trimmingCharacters(in: .whitespaces)
            if trimmed.hasPrefix("[") && trimmed.hasSuffix("]") {
                inEnvSection = (trimmed == "[EnvironmentVariables]")
                continue
            }
            if inEnvSection, let eqIdx = trimmed.firstIndex(of: "=") {
                var rawKey = String(trimmed[..<eqIdx]).trimmingCharacters(in: .whitespaces)
                if rawKey.hasPrefix("\"") && rawKey.hasSuffix("\"") && rawKey.count >= 2 {
                    rawKey = String(rawKey.dropFirst().dropLast())
                }
                if rawKey == targetKey {
                    var rawVal = String(trimmed[trimmed.index(after: eqIdx)...]).trimmingCharacters(in: .whitespaces)
                    if rawVal.hasPrefix("\"") && rawVal.hasSuffix("\"") && rawVal.count >= 2 {
                        rawVal = String(rawVal.dropFirst().dropLast())
                    }
                    return rawVal
                }
            }
        }
        return nil
    }

    /// Merges a `dll=mode` override into a semicolon-separated `WINEDLLOVERRIDES` string while preserving all unrelated entries.
    public static func mergeWineDllOverrides(_ existing: String?, entry: String = "opengl32=n,b") -> String {
        let entryKey = entry.split(separator: "=", maxSplits: 1).first.map { String($0).lowercased() } ?? entry.lowercased()
        let rawItems = (existing ?? "")
            .split(separator: ";")
            .map { $0.trimmingCharacters(in: .whitespaces) }
            .filter { !$0.isEmpty }
        var kept: [String] = []
        for item in rawItems {
            let k = item.split(separator: "=", maxSplits: 1).first.map { String($0).lowercased() } ?? item.lowercased()
            if k != entryKey {
                kept.append(item)
            }
        }
        kept.append(entry)
        return kept.joined(separator: ";")
    }

    /// Removes a specific `dll=...` override from `WINEDLLOVERRIDES`, preserving all other entries.
    public static func stripWineDllOverrides(_ existing: String?, dllName: String = "opengl32") -> String? {
        guard let existing, !existing.isEmpty else { return nil }
        let targetKey = dllName.lowercased()
        let kept = existing
            .split(separator: ";")
            .map { $0.trimmingCharacters(in: .whitespaces) }
            .filter { item in
                guard !item.isEmpty else { return false }
                let k = item.split(separator: "=", maxSplits: 1).first.map { String($0).lowercased() } ?? item.lowercased()
                return k != targetKey
            }
        return kept.isEmpty ? nil : kept.joined(separator: ";")
    }

    private static func resolveBottleSystem32Dir(bottleURL: URL) throws -> URL {
        let fm = FileManager.default
        let directDriveC = bottleURL.appendingPathComponent("drive_c")
        let prefixedDriveC = bottleURL.appendingPathComponent("Contents/SharedSupport/prefix/drive_c")
        let driveC: URL
        if fm.fileExists(atPath: directDriveC.path) {
            driveC = directDriveC
        } else if fm.fileExists(atPath: prefixedDriveC.path) {
            driveC = prefixedDriveC
        } else {
            throw VulkanRoutingError.notFound("Bottle drive_c missing inside \(bottleURL.path)")
        }
        try assertNotSymlink(url: driveC)
        let windowsDir = driveC.appendingPathComponent("windows")
        try assertNotSymlink(url: windowsDir)
        let sys32Dir = windowsDir.appendingPathComponent("system32")
        try assertNotSymlink(url: sys32Dir)
        try fm.createDirectory(at: sys32Dir, withIntermediateDirectories: true)
        return sys32Dir
    }

    private static func stageWin64OpenGL46(
        intoBottleURL bottleURL: URL,
        env: HostEnvironment
    ) throws -> (hadOriginalBackup: Bool, backupPath: String?) {
        // Fail closed on any hash mismatch, missing manifest entry, or symlink in /Library/Vulkan/gl/win64.
        let verified = try OpenGLRoutingManager.verifyWin64Manifest(env: env)
        let sys32Dir = try resolveBottleSystem32Dir(bottleURL: bottleURL)
        let fm = FileManager.default

        let dstOpengl32 = sys32Dir.appendingPathComponent("opengl32.dll")
        let bakOpengl32 = sys32Dir.appendingPathComponent("opengl32.dll" + cxBottleBackupSuffix)
        let dstGallium = sys32Dir.appendingPathComponent("libgallium_wgl.dll")

        try assertNotSymlink(url: dstOpengl32)
        try assertNotSymlink(url: bakOpengl32)
        try assertNotSymlink(url: dstGallium)

        var hadBackup = fm.fileExists(atPath: bakOpengl32.path)
        if !hadBackup && fm.fileExists(atPath: dstOpengl32.path) {
            try fm.copyItem(at: dstOpengl32, to: bakOpengl32)
            hadBackup = true
        }

        let srcOpengl32 = URL(fileURLWithPath: verified.opengl32Path)
        let srcGallium = URL(fileURLWithPath: verified.galliumWglPath)
        let opengl32Data = try Data(contentsOf: srcOpengl32)
        let galliumData = try Data(contentsOf: srcGallium)
        try opengl32Data.write(to: dstOpengl32, options: .atomic)
        try galliumData.write(to: dstGallium, options: .atomic)
        return (hadBackup, hadBackup ? bakOpengl32.path : nil)
    }

    private static func restoreWin64OpenGL46(
        inBottleURL bottleURL: URL,
        wasOpenGL46Managed: Bool
    ) throws {
        let fm = FileManager.default
        let candidates = [
            bottleURL.appendingPathComponent("drive_c/windows/system32"),
            bottleURL.appendingPathComponent("Contents/SharedSupport/prefix/drive_c/windows/system32")
        ]
        guard let sys32Dir = candidates.first(where: { fm.fileExists(atPath: $0.path) }) else {
            return
        }
        try assertNotSymlink(url: sys32Dir)
        let dstOpengl32 = sys32Dir.appendingPathComponent("opengl32.dll")
        let bakOpengl32 = sys32Dir.appendingPathComponent("opengl32.dll" + cxBottleBackupSuffix)
        let dstGallium = sys32Dir.appendingPathComponent("libgallium_wgl.dll")

        if fm.fileExists(atPath: bakOpengl32.path) {
            try assertNotSymlink(url: bakOpengl32)
            try assertNotSymlink(url: dstOpengl32)
            let orig = try Data(contentsOf: bakOpengl32)
            try orig.write(to: dstOpengl32, options: .atomic)
            try fm.removeItem(at: bakOpengl32)
        } else if wasOpenGL46Managed && fm.fileExists(atPath: dstOpengl32.path) {
            try assertNotSymlink(url: dstOpengl32)
            try fm.removeItem(at: dstOpengl32)
        }

        if wasOpenGL46Managed && fm.fileExists(atPath: dstGallium.path) {
            try assertNotSymlink(url: dstGallium)
            try fm.removeItem(at: dstGallium)
        }
    }

    public static func enableBottle(
        nameOrPath: String,
        crossOverAppPath: String? = nil,
        enableOpenGL46: Bool = false,
        env: HostEnvironment
    ) throws -> BottleActionResult {
        let bottles = discoverBottles(env: env, crossOverAppPath: crossOverAppPath)
        guard let bottle = bottles.first(where: { $0.name == nameOrPath || $0.bottlePath == nameOrPath }) else {
            throw VulkanRoutingError.notFound("Bottle '\(nameOrPath)' not found")
        }

        let fm = FileManager.default
        let bottleURL = URL(fileURLWithPath: bottle.bottlePath)
        let nowISO = ISO8601DateFormatter().string(from: Date())
        let stateURL = bottleURL.appendingPathComponent(managedBottleStateFile)
        try assertNotSymlink(url: stateURL)

        let existingState: ManagedBottleState? = (try? Data(contentsOf: stateURL))
            .flatMap { try? JSONDecoder().decode(ManagedBottleState.self, from: $0) }
        var glHadBackup = existingState?.opengl32HadBackup ?? false
        let finalOpenGL46 = enableOpenGL46 || (existingState?.opengl46Enabled == true)

        if enableOpenGL46 {
            let staged = try stageWin64OpenGL46(intoBottleURL: bottleURL, env: env)
            glHadBackup = staged.hadOriginalBackup
        }

        switch bottle.engine {
        case .sikarugir, .kegworks, .whisky, .homebrewWine:
            let state = ManagedBottleState(
                version: 1,
                bottleName: bottle.name,
                engine: bottle.engine,
                strategy: .t1LibVulkan,
                cxRootMirrorPath: nil,
                crossOverAppPath: nil,
                opengl46Enabled: finalOpenGL46,
                opengl32HadBackup: glHadBackup,
                updatedAt: nowISO
            )
            let data = try JSONEncoder().encode(state)
            try data.write(to: stateURL, options: .atomic)
            let glNote = finalOpenGL46 ? " + OpenGL 4.6 WGL Zink (opengl32=n,b)" : ""
            return BottleActionResult(
                bottleName: bottle.name,
                bottlePath: bottle.bottlePath,
                engine: bottle.engine,
                strategy: .t1LibVulkan,
                action: "enable",
                cxRootMirrorPath: nil,
                backupPath: nil,
                opengl46Enabled: finalOpenGL46,
                message: "Enabled T1 (pure VK_DRIVER_FILES + VK_ICD_FILENAMES)\(glNote) for \(bottle.name) with zero .app mutation."
            )

        case .crossover:
            let confURL = bottleURL.appendingPathComponent("cxbottle.conf")
            try assertNotSymlink(url: confURL)
            guard fm.fileExists(atPath: confURL.path) else {
                throw VulkanRoutingError.notFound("Missing cxbottle.conf in \(bottleURL.path)")
            }
            let backupURL = URL(fileURLWithPath: confURL.path + cxBottleBackupSuffix)
            try assertNotSymlink(url: backupURL)
            if !fm.fileExists(atPath: backupURL.path) {
                try fm.copyItem(at: confURL, to: backupURL)
            }

            let cxApp = locateCrossOverApp(explicitPath: crossOverAppPath, env: env)
            let probe = cxApp.map { probeCrossOverEntitlements(crossOverAppURL: $0, env: env) }
            let strategy = probe?.selectedStrategy ?? .t4bCxRootMirror

            let originalConf = try String(contentsOf: confURL, encoding: .utf8)
            var envToSet: [String: String] = [
                "VK_DRIVER_FILES": GarnetPaths.vulkanICDPath,
                "VK_ICD_FILENAMES": GarnetPaths.vulkanICDPath
            ]
            var keysToRemove: Set<String> = ["CX_GRAPHICS_BACKEND", "DYLD_INSERT_LIBRARIES"]
            var mirrorPath: String? = nil

            if finalOpenGL46 {
                let existingOverrides = readCxBottleEnvValue(originalConf, key: "WINEDLLOVERRIDES")
                envToSet["WINEDLLOVERRIDES"] = mergeWineDllOverrides(existingOverrides, entry: "opengl32=n,b")
            }

            if strategy == .t2CxBottleDyld {
                envToSet["DYLD_LIBRARY_PATH"] = GarnetPaths.vulkanMvkBridgeDir
            } else {
                // T4b: build external space-free CX_ROOT symlink mirror; never inject DYLD_* into cxbottle.conf.
                keysToRemove.insert("DYLD_LIBRARY_PATH")
                guard let cxApp else {
                    throw VulkanRoutingError.notFound("CrossOver.app not found; pass --crossover-app <path> to build T4b CX_ROOT mirror")
                }
                let mirror = try buildCXRootMirror(crossOverAppURL: cxApp, env: env)
                mirrorPath = mirror.path
            }

            let updatedConf = editCxBottleConf(originalConf, setEnv: envToSet, removeKeys: keysToRemove)
            try updatedConf.write(to: confURL, atomically: true, encoding: .utf8)

            let state = ManagedBottleState(
                version: 1,
                bottleName: bottle.name,
                engine: .crossover,
                strategy: strategy,
                cxRootMirrorPath: mirrorPath,
                crossOverAppPath: cxApp?.path,
                opengl46Enabled: finalOpenGL46,
                opengl32HadBackup: glHadBackup,
                updatedAt: nowISO
            )
            let data = try JSONEncoder().encode(state)
            try data.write(to: stateURL, options: .atomic)

            let glNote = finalOpenGL46 ? " + OpenGL 4.6 WGL Zink (opengl32=n,b)" : ""
            let msg: String
            if strategy == .t2CxBottleDyld {
                msg = "Enabled T2 (cxbottle.conf DYLD_LIBRARY_PATH=\(GarnetPaths.vulkanMvkBridgeDir), stripped CX_GRAPHICS_BACKEND)\(glNote) for \(bottle.name)."
            } else {
                msg = "Enabled T4b external CX_ROOT symlink mirror at \(mirrorPath ?? cxRootMirrorURL(env: env).path)\(glNote) for \(bottle.name) (CrossOver.app untouched, zero DYLD_*). Launch via garnetctl vulkan bottle run \(bottle.name)."
            }
            return BottleActionResult(
                bottleName: bottle.name,
                bottlePath: bottle.bottlePath,
                engine: .crossover,
                strategy: strategy,
                action: "enable",
                cxRootMirrorPath: mirrorPath,
                backupPath: backupURL.path,
                opengl46Enabled: finalOpenGL46,
                message: msg
            )
        }
    }

    public static func setBottleOpenGL46(
        nameOrPath: String,
        enabled: Bool,
        crossOverAppPath: String? = nil,
        env: HostEnvironment
    ) throws -> BottleActionResult {
        if enabled {
            return try enableBottle(
                nameOrPath: nameOrPath,
                crossOverAppPath: crossOverAppPath,
                enableOpenGL46: true,
                env: env
            )
        }
        let bottles = discoverBottles(env: env, crossOverAppPath: crossOverAppPath)
        guard let bottle = bottles.first(where: { $0.name == nameOrPath || $0.bottlePath == nameOrPath }) else {
            throw VulkanRoutingError.notFound("Bottle '\(nameOrPath)' not found")
        }

        let fm = FileManager.default
        let bottleURL = URL(fileURLWithPath: bottle.bottlePath)
        let stateURL = bottleURL.appendingPathComponent(managedBottleStateFile)
        let existingState: ManagedBottleState? = (try? Data(contentsOf: stateURL))
            .flatMap { try? JSONDecoder().decode(ManagedBottleState.self, from: $0) }

        try restoreWin64OpenGL46(inBottleURL: bottleURL, wasOpenGL46Managed: existingState?.opengl46Enabled == true || bottle.opengl46Enabled)

        if bottle.engine == .crossover {
            let confURL = bottleURL.appendingPathComponent("cxbottle.conf")
            if fm.fileExists(atPath: confURL.path) {
                try assertNotSymlink(url: confURL)
                let current = try String(contentsOf: confURL, encoding: .utf8)
                let existingOverrides = readCxBottleEnvValue(current, key: "WINEDLLOVERRIDES")
                var setEnv: [String: String] = [:]
                var removeKeys: Set<String> = []
                if let remaining = stripWineDllOverrides(existingOverrides, dllName: "opengl32") {
                    setEnv["WINEDLLOVERRIDES"] = remaining
                } else {
                    removeKeys.insert("WINEDLLOVERRIDES")
                }
                let updated = editCxBottleConf(current, setEnv: setEnv, removeKeys: removeKeys)
                try updated.write(to: confURL, atomically: true, encoding: .utf8)
            }
        }

        if let st = existingState {
            let nextState = ManagedBottleState(
                version: st.version,
                bottleName: st.bottleName,
                engine: st.engine,
                strategy: st.strategy,
                cxRootMirrorPath: st.cxRootMirrorPath,
                crossOverAppPath: st.crossOverAppPath,
                opengl46Enabled: false,
                opengl32HadBackup: false,
                updatedAt: ISO8601DateFormatter().string(from: Date())
            )
            try assertNotSymlink(url: stateURL)
            let data = try JSONEncoder().encode(nextState)
            try data.write(to: stateURL, options: .atomic)
        }

        return BottleActionResult(
            bottleName: bottle.name,
            bottlePath: bottle.bottlePath,
            engine: bottle.engine,
            strategy: bottle.activeStrategy,
            action: "disable-opengl46",
            cxRootMirrorPath: bottle.cxRootMirrorPath,
            backupPath: nil,
            opengl46Enabled: false,
            message: "Disabled OpenGL 4.6 WGL Zink and restored original opengl32.dll for \(bottle.name)."
        )
    }

    public static func undoBottle(
        nameOrPath: String,
        env: HostEnvironment
    ) throws -> BottleActionResult {
        let bottles = discoverBottles(env: env)
        guard let bottle = bottles.first(where: { $0.name == nameOrPath || $0.bottlePath == nameOrPath }) else {
            throw VulkanRoutingError.notFound("Bottle '\(nameOrPath)' not found")
        }

        let fm = FileManager.default
        let bottleURL = URL(fileURLWithPath: bottle.bottlePath)
        let stateURL = bottleURL.appendingPathComponent(managedBottleStateFile)
        let confURL = bottleURL.appendingPathComponent("cxbottle.conf")
        let backupURL = URL(fileURLWithPath: confURL.path + cxBottleBackupSuffix)
        let existingState: ManagedBottleState? = (try? Data(contentsOf: stateURL))
            .flatMap { try? JSONDecoder().decode(ManagedBottleState.self, from: $0) }

        try restoreWin64OpenGL46(
            inBottleURL: bottleURL,
            wasOpenGL46Managed: existingState?.opengl46Enabled == true || bottle.opengl46Enabled
        )

        if bottle.engine == .crossover {
            if fm.fileExists(atPath: backupURL.path) {
                try assertNotSymlink(url: backupURL)
                try assertNotSymlink(url: confURL)
                let original = try String(contentsOf: backupURL, encoding: .utf8)
                let current = (try? String(contentsOf: confURL, encoding: .utf8)) ?? original
                try restoredCxBottleConf(current: current, original: original)
                    .write(to: confURL, atomically: true, encoding: .utf8)
                try fm.removeItem(at: backupURL)
            } else if fm.fileExists(atPath: confURL.path) {
                try assertNotSymlink(url: confURL)
                let current = try String(contentsOf: confURL, encoding: .utf8)
                let existingOverrides = readCxBottleEnvValue(current, key: "WINEDLLOVERRIDES")
                var setEnv: [String: String] = [:]
                var removeKeys: Set<String> = ["DYLD_LIBRARY_PATH", "VK_DRIVER_FILES", "VK_ICD_FILENAMES"]
                if let remaining = stripWineDllOverrides(existingOverrides, dllName: "opengl32") {
                    setEnv["WINEDLLOVERRIDES"] = remaining
                } else {
                    removeKeys.insert("WINEDLLOVERRIDES")
                }
                let cleaned = editCxBottleConf(
                    current,
                    setEnv: setEnv,
                    removeKeys: removeKeys
                )
                try cleaned.write(to: confURL, atomically: true, encoding: .utf8)
            }
        }

        if fm.fileExists(atPath: stateURL.path) {
            try assertNotSymlink(url: stateURL)
            try fm.removeItem(at: stateURL)
        }

        // Remove CX_ROOT mirror if no other managed bottles still reference it
        let remaining = discoverBottles(env: env)
        let stillNeedsMirror = remaining.contains { $0.enabled && $0.activeStrategy == .t4bCxRootMirror }
        let userMirrorURL = cxRootMirrorURL(env: env)
        if !stillNeedsMirror && fm.fileExists(atPath: userMirrorURL.path) {
            try assertNotSymlink(url: userMirrorURL)
            try fm.removeItem(at: userMirrorURL)
        }
        let legacyMirrorURL = env.url(forSystemPath: GarnetPaths.vulkanCXRootMirrorDir)
        if !stillNeedsMirror && legacyMirrorURL.path != userMirrorURL.path && fm.fileExists(atPath: legacyMirrorURL.path) {
            try? assertNotSymlink(url: legacyMirrorURL)
            try? fm.removeItem(at: legacyMirrorURL)
        }

        return BottleActionResult(
            bottleName: bottle.name,
            bottlePath: bottle.bottlePath,
            engine: bottle.engine,
            strategy: bottle.activeStrategy,
            action: "undo",
            cxRootMirrorPath: nil,
            backupPath: nil,
            opengl46Enabled: false,
            message: "Restored \(bottle.name) to its original pre-Garnet configuration."
        )
    }

    public static func prepareBottleRun(
        nameOrPath: String,
        commandArgs: [String],
        crossOverAppPath: String? = nil,
        env: HostEnvironment
    ) throws -> BottleRunPlan {
        let bottles = discoverBottles(env: env, crossOverAppPath: crossOverAppPath)
        guard let bottle = bottles.first(where: { $0.name == nameOrPath || $0.bottlePath == nameOrPath }) else {
            throw VulkanRoutingError.notFound("Bottle '\(nameOrPath)' not found")
        }

        let cfg = loadConfig(env: env)
        let strategy = bottle.activeStrategy ?? bottle.recommendedStrategy
        var launchEnv: [String: String] = [
            "VK_DRIVER_FILES": GarnetPaths.vulkanICDPath,
            "VK_ICD_FILENAMES": GarnetPaths.vulkanICDPath,
            "GARNET_WSI_PRESENT_MODE": cfg.wsiPresentMode.rawValue
        ]
        if bottle.opengl46Enabled {
            launchEnv["WINEDLLOVERRIDES"] = mergeWineDllOverrides(launchEnv["WINEDLLOVERRIDES"], entry: "opengl32=n,b")
        }

        switch strategy {
        case .t4bCxRootMirror:
            let mirrorURL = cxRootMirrorURL(env: env)
            let wineBin = mirrorURL.appendingPathComponent("bin/wine").path
            launchEnv["CX_ROOT"] = mirrorURL.path
            var args = ["--bottle", bottle.name]
            args.append(contentsOf: commandArgs)
            return BottleRunPlan(
                bottleName: bottle.name,
                bottlePath: bottle.bottlePath,
                strategy: .t4bCxRootMirror,
                executablePath: wineBin,
                arguments: args,
                environment: launchEnv
            )

        case .t2CxBottleDyld:
            let cxApp = locateCrossOverApp(explicitPath: crossOverAppPath, env: env)
                ?? env.url(forSystemPath: "/Applications/CrossOver.app")
            let wineBin = cxApp.appendingPathComponent("Contents/SharedSupport/CrossOver/bin/wine").path
            var args = ["--bottle", bottle.name]
            args.append(contentsOf: commandArgs)
            return BottleRunPlan(
                bottleName: bottle.name,
                bottlePath: bottle.bottlePath,
                strategy: .t2CxBottleDyld,
                executablePath: wineBin,
                arguments: args,
                environment: launchEnv
            )

        case .t1LibVulkan:
            launchEnv["WINEPREFIX"] = bottle.bottlePath
            launchEnv["LIBVULKAN_PATH"] = GarnetPaths.vulkanLoaderDylibPath
            let wineExe = "/usr/bin/env"
            let args = ["wine"] + commandArgs
            return BottleRunPlan(
                bottleName: bottle.name,
                bottlePath: bottle.bottlePath,
                strategy: .t1LibVulkan,
                executablePath: wineExe,
                arguments: args,
                environment: launchEnv
            )
        }
    }

    public static func undoAllManagedBottles(env: HostEnvironment, dryRun: Bool = false) -> [String] {
        let managed = discoverBottles(env: env).filter { $0.enabled }
        var undone: [String] = []
        for b in managed {
            if !dryRun {
                _ = try? undoBottle(nameOrPath: b.bottlePath, env: env)
            }
            undone.append(b.name)
        }
        for mirrorURL in [cxRootMirrorURL(env: env), env.url(forSystemPath: GarnetPaths.vulkanCXRootMirrorDir)] {
            if FileManager.default.fileExists(atPath: mirrorURL.path) {
                if !dryRun {
                    try? assertNotSymlink(url: mirrorURL)
                    try? FileManager.default.removeItem(at: mirrorURL)
                }
                if undone.isEmpty {
                    undone.append("garnet-cxroot")
                }
            }
        }
        return undone
    }
}
