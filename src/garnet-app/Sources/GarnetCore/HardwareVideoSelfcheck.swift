import Foundation
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif

public enum VideoCheckStatus: String, Codable, Equatable, Sendable {
    case pass
    case warn
    case fail
    case skipped
}

public struct VideoSelfcheckItem: Identifiable, Codable, Equatable, Sendable {
    public let id: String
    public let name: String
    public let status: VideoCheckStatus
    public let detail: String
    public let remedy: String?

    public init(id: String, name: String, status: VideoCheckStatus, detail: String, remedy: String? = nil) {
        self.id = id
        self.name = name
        self.status = status
        self.detail = detail
        self.remedy = remedy
    }
}

public struct VcnCtlParsedStatus: Codable, Equatable, Sendable {
    public let probeMask: UInt64?
    public let dpgEnabled: Bool?
    public let vtEnabled: Bool?
    public let vtXpcMmapEnabled: Bool?
    public let mmapAllows: UInt64?
    public let mmapVtXpcAllows: UInt64?

    public init(
        probeMask: UInt64? = nil,
        dpgEnabled: Bool? = nil,
        vtEnabled: Bool? = nil,
        vtXpcMmapEnabled: Bool? = nil,
        mmapAllows: UInt64? = nil,
        mmapVtXpcAllows: UInt64? = nil
    ) {
        self.probeMask = probeMask
        self.dpgEnabled = dpgEnabled
        self.vtEnabled = vtEnabled
        self.vtXpcMmapEnabled = vtXpcMmapEnabled
        self.mmapAllows = mmapAllows
        self.mmapVtXpcAllows = mmapVtXpcAllows
    }
}

public struct VideoSmokeParseResult: Codable, Equatable, Sendable {
    public let passed: Bool
    public let decodePassed: Bool
    public let encodePassed: Bool
    public let summary: String

    public init(passed: Bool, decodePassed: Bool, encodePassed: Bool, summary: String) {
        self.passed = passed
        self.decodePassed = decodePassed
        self.encodePassed = encodePassed
        self.summary = summary
    }
}

public struct HardwareVideoSelfcheckReport: Codable, Equatable, Sendable {
    public let passed: Bool
    public let degraded: Bool
    public let summary: String
    public let vcnActive: Bool
    public let mmhubActive: Bool
    public let gvaActive: Bool
    public let gvaDisabledByBootArg: Bool
    public let vcnDisabledByBootArg: Bool
    public let macfAllowlistActive: Bool
    public let macfStatus: String?
    public let vaDriverInstalled: Bool
    public let vaDriverOwnershipModeOK: Bool
    public let mediaExtension: MediaExtensionStatus
    public let smokeTestStatus: VideoCheckStatus
    public let irqFaultsBefore: Int?
    public let irqFaultsAfter: Int?
    public let checks: [VideoSelfcheckItem]
    public let remedies: [String]

    public init(
        passed: Bool,
        degraded: Bool,
        summary: String,
        vcnActive: Bool,
        mmhubActive: Bool,
        gvaActive: Bool,
        gvaDisabledByBootArg: Bool,
        vcnDisabledByBootArg: Bool,
        macfAllowlistActive: Bool,
        macfStatus: String?,
        vaDriverInstalled: Bool,
        vaDriverOwnershipModeOK: Bool,
        mediaExtension: MediaExtensionStatus,
        smokeTestStatus: VideoCheckStatus,
        irqFaultsBefore: Int?,
        irqFaultsAfter: Int?,
        checks: [VideoSelfcheckItem],
        remedies: [String]
    ) {
        self.passed = passed
        self.degraded = degraded
        self.summary = summary
        self.vcnActive = vcnActive
        self.mmhubActive = mmhubActive
        self.gvaActive = gvaActive
        self.gvaDisabledByBootArg = gvaDisabledByBootArg
        self.vcnDisabledByBootArg = vcnDisabledByBootArg
        self.macfAllowlistActive = macfAllowlistActive
        self.macfStatus = macfStatus
        self.vaDriverInstalled = vaDriverInstalled
        self.vaDriverOwnershipModeOK = vaDriverOwnershipModeOK
        self.mediaExtension = mediaExtension
        self.smokeTestStatus = smokeTestStatus
        self.irqFaultsBefore = irqFaultsBefore
        self.irqFaultsAfter = irqFaultsAfter
        self.checks = checks
        self.remedies = remedies
    }
}

public enum HardwareVideoSelfcheck {
    public static func parseVcnCtlStatus(_ stdout: String) -> VcnCtlParsedStatus {
        var probeMask: UInt64?
        var dpgEnabled: Bool?
        var vtEnabled: Bool?
        var vtXpcMmapEnabled: Bool?
        var mmapAllows: UInt64?
        var mmapVtXpcAllows: UInt64?

        for rawLine in stdout.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            guard let colon = line.firstIndex(of: ":") else { continue }
            let lhs = line[..<colon].trimmingCharacters(in: .whitespaces)
            let rhs = line[line.index(after: colon)...].trimmingCharacters(in: .whitespaces)
            if lhs == "S_vt_enable" {
                if let first = rhs.split(whereSeparator: { $0.isWhitespace }).first, let v = UInt64(first) {
                    vtEnabled = (v != 0)
                }
            } else if lhs == "S_vt_xpc_mmap" {
                if let first = rhs.split(whereSeparator: { $0.isWhitespace }).first, let v = UInt64(first) {
                    vtXpcMmapEnabled = (v != 0)
                }
            } else if lhs == "VCN probe mask / DPG" {
                let parts = rhs.split(separator: "/").map { $0.trimmingCharacters(in: .whitespaces) }
                if parts.count >= 1, let mask = parseUInt64Token(parts[0]) {
                    probeMask = mask
                }
                if parts.count >= 2, let dpg = parseUInt64Token(parts[1]) {
                    dpgEnabled = (dpg != 0)
                }
            } else if lhs == "mmap hook allows/vtxpc" {
                let parts = rhs.split(separator: "/").map { $0.trimmingCharacters(in: .whitespaces) }
                if parts.count >= 1, let a = parseUInt64Token(parts[0]) {
                    mmapAllows = a
                }
                if parts.count >= 2, let b = parseUInt64Token(parts[1]) {
                    mmapVtXpcAllows = b
                }
            }
        }

        return VcnCtlParsedStatus(
            probeMask: probeMask,
            dpgEnabled: dpgEnabled,
            vtEnabled: vtEnabled,
            vtXpcMmapEnabled: vtXpcMmapEnabled,
            mmapAllows: mmapAllows,
            mmapVtXpcAllows: mmapVtXpcAllows
        )
    }

    /// Evaluates ownership and POSIX mode invariants required by the kernel MACF root-only check
    /// (root:wheel on live `/`, non-group/world-writable `(mode & 0022) == 0`, world-readable/traversable).
    public static func evaluateBundleEntryMode(
        uid: UInt32,
        gid: UInt32,
        mode: UInt32,
        isDirectory: Bool,
        isExecutable: Bool,
        requireRoot: Bool
    ) -> (ok: Bool, detail: String) {
        let perms = mode & 0o7777
        let permStr = String(format: "%04o", perms)
        if requireRoot && (uid != 0 || gid != 0) {
            return (false, "uid=\(uid) gid=\(gid) (expected root:wheel 0:0)")
        }
        if (perms & 0o022) != 0 {
            return (false, "mode=\(permStr) is group/world-writable (MACF requires (mode & 0022) == 0)")
        }
        if isDirectory || isExecutable {
            if (perms & 0o555) != 0o555 {
                return (false, "mode=\(permStr) lacks world read/execute bits (expected 0755)")
            }
        } else {
            if (perms & 0o444) != 0o444 {
                return (false, "mode=\(permStr) lacks world read bits (expected 0644)")
            }
        }
        return (true, "uid=\(uid) gid=\(gid) mode=\(permStr)")
    }

    public static func parseVideoSmokeOutput(_ stdout: String) -> VideoSmokeParseResult {
        var decodePassed = false
        var encodePassed = false
        var failedItems: [String] = []
        var passDetails: [String] = []

        for rawLine in stdout.components(separatedBy: .newlines) {
            let trimmed = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !trimmed.isEmpty else { continue }
            let parts = trimmed.split(whereSeparator: { $0.isWhitespace }).map(String.init)
            guard parts.count >= 2 else { continue }
            let verdict = parts[0].uppercased()
            let kind = parts[1].lowercased()
            if verdict == "PASS" {
                if kind == "decode" || kind.hasPrefix("decode") {
                    decodePassed = true
                    passDetails.append(trimmed)
                } else if kind == "encode" || kind.hasPrefix("encode") {
                    encodePassed = true
                    passDetails.append(trimmed)
                }
            } else if verdict == "FAIL" {
                failedItems.append(trimmed)
            }
        }

        if !failedItems.isEmpty {
            return VideoSmokeParseResult(
                passed: false,
                decodePassed: decodePassed,
                encodePassed: encodePassed,
                summary: failedItems.joined(separator: "; ")
            )
        }
        if decodePassed && encodePassed {
            return VideoSmokeParseResult(
                passed: true,
                decodePassed: true,
                encodePassed: true,
                summary: passDetails.joined(separator: " | ")
            )
        }
        var missing: [String] = []
        if !decodePassed { missing.append("decode") }
        if !encodePassed { missing.append("encode") }
        return VideoSmokeParseResult(
            passed: false,
            decodePassed: decodePassed,
            encodePassed: encodePassed,
            summary: "missing PASS markers for: \(missing.joined(separator: ", "))"
        )
    }

    public static func inspectVADriverBundle(
        env: HostEnvironment,
        requireRoot: Bool? = nil
    ) -> (installed: Bool, ownershipModeOK: Bool, item: VideoSelfcheckItem) {
        let enforceRoot = requireRoot ?? (env.sysRoot.path == "/")
        let bundleURL = env.url(forSystemPath: GarnetPaths.vaDriverBundlePath)
        let contentsURL = bundleURL.appendingPathComponent("Contents")
        let plistURL = contentsURL.appendingPathComponent("Info.plist")
        let macosURL = contentsURL.appendingPathComponent("MacOS")
        let exeURL = macosURL.appendingPathComponent(GarnetPaths.vaDriverExecutableName)
        let sharedRadvURL = env.url(forSystemPath: GarnetPaths.sharedRadvDylibPath)
        let legacyRadvURL = env.url(forSystemPath: GarnetPaths.legacyBundledRadvDylibPath)

        var rootSt = stat()
        if lstat(bundleURL.path, &rootSt) != 0 {
            return (
                false,
                false,
                VideoSelfcheckItem(
                    id: "vadriver-bundle",
                    name: "GarnetVADriver.bundle",
                    status: .fail,
                    detail: "Missing \(GarnetPaths.vaDriverBundlePath)",
                    remedy: "Install or upgrade Garnet with a payload containing \(GarnetPaths.vaDriverBundleName)."
                )
            )
        }
        if (rootSt.st_mode & S_IFMT) == S_IFLNK || (rootSt.st_mode & S_IFMT) != S_IFDIR {
            return (
                true,
                false,
                VideoSelfcheckItem(
                    id: "vadriver-bundle",
                    name: "GarnetVADriver.bundle",
                    status: .fail,
                    detail: "\(GarnetPaths.vaDriverBundlePath) is a symlink or non-directory",
                    remedy: "Remove the invalid entry and reinstall Garnet."
                )
            )
        }

        let entriesToCheck: [(label: String, url: URL, isDir: Bool, isExec: Bool)] = [
            ("bundle", bundleURL, true, false),
            ("Contents", contentsURL, true, false),
            ("Contents/MacOS", macosURL, true, false),
            ("Contents/Info.plist", plistURL, false, false),
            ("Contents/MacOS/\(GarnetPaths.vaDriverExecutableName)", exeURL, false, true)
        ]
        var issues: [String] = []
        for entry in entriesToCheck {
            var st = stat()
            guard lstat(entry.url.path, &st) == 0 else {
                issues.append("\(entry.label) missing")
                continue
            }
            let kind = st.st_mode & S_IFMT
            if kind == S_IFLNK {
                issues.append("\(entry.label) is a symlink")
                continue
            }
            if entry.isDir ? (kind != S_IFDIR) : (kind != S_IFREG) {
                issues.append("\(entry.label) has wrong file type")
                continue
            }
            let eval = evaluateBundleEntryMode(
                uid: st.st_uid,
                gid: st.st_gid,
                mode: UInt32(st.st_mode),
                isDirectory: entry.isDir,
                isExecutable: entry.isExec,
                requireRoot: enforceRoot
            )
            if !eval.ok {
                issues.append("\(entry.label): \(eval.detail)")
            }
        }

        if let data = try? Data(contentsOf: plistURL),
           let obj = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil),
           let info = obj as? [String: Any] {
            let bid = info["CFBundleIdentifier"] as? String
            let exec = info["CFBundleExecutable"] as? String
            if bid != GarnetPaths.vaDriverBundleID || exec != GarnetPaths.vaDriverExecutableName {
                issues.append("unexpected Info.plist identity (\(bid ?? "nil") / \(exec ?? "nil"))")
            }
        } else {
            issues.append("unreadable Contents/Info.plist")
        }

        // Refuse duplicate libvulkan_radeon.dylib or symlinks inside GarnetVADriver.bundle.
        let fm = FileManager.default
        if let enumr = fm.enumerator(atPath: bundleURL.path) {
            while let rel = enumr.nextObject() as? String {
                let itemURL = bundleURL.appendingPathComponent(rel)
                var st = stat()
                if lstat(itemURL.path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFLNK {
                    issues.append("symlink inside bundle: \(rel)")
                }
                let name = itemURL.lastPathComponent
                if name == "libvulkan_radeon.dylib" || name == "libgarnet_m2vrt.dylib" || name == "libgarnetxlate.dylib" {
                    issues.append("duplicate \(rel) bundled instead of using shared \(GarnetPaths.sharedRadvDylibPath)")
                }
            }
        }

        // Confirm the shared standalone RADV dylib (or legacy bundled fallback) is present as a regular file.
        var radvSt = stat()
        let hasStandaloneRadv = (lstat(sharedRadvURL.path, &radvSt) == 0 && (radvSt.st_mode & S_IFMT) == S_IFREG)
        var legacyRadvSt = stat()
        let hasLegacyRadv = (lstat(legacyRadvURL.path, &legacyRadvSt) == 0 && (legacyRadvSt.st_mode & S_IFMT) == S_IFREG)
        if !hasStandaloneRadv && !hasLegacyRadv {
            issues.append("shared \(GarnetPaths.sharedRadvDylibPath) missing or not a regular file")
        }

        if !issues.isEmpty {
            return (
                true,
                false,
                VideoSelfcheckItem(
                    id: "vadriver-bundle",
                    name: "GarnetVADriver.bundle",
                    status: .fail,
                    detail: issues.joined(separator: "; "),
                    remedy: "Reinstall Garnet or repair ownership/permissions: sudo chown -R root:wheel \(GarnetPaths.vaDriverBundlePath) && sudo chmod -R u=rwX,go=rX \(GarnetPaths.vaDriverBundlePath)."
                )
            )
        }

        return (
            true,
            true,
            VideoSelfcheckItem(
                id: "vadriver-bundle",
                name: "GarnetVADriver.bundle",
                status: .pass,
                detail: "Installed at \(GarnetPaths.vaDriverBundlePath) (root-safe 0755/0644, shared RADV verified)"
            )
        )
    }

    public static func evaluateKernelVideoPolicy(
        bootArgs: String?,
        driverIoreg: String,
        accelIoreg: String,
        vcnCtl: VcnCtlParsedStatus?,
        requireFullStack: Bool
    ) -> (
        vcnCheck: VideoSelfcheckItem,
        gvaMacfCheck: VideoSelfcheckItem,
        vcnActive: Bool,
        mmhubActive: Bool,
        gvaActive: Bool,
        gvaDisabledByBootArg: Bool,
        vcnDisabledByBootArg: Bool,
        macfActive: Bool,
        macfStatus: String?
    ) {
        let tokens = Set((bootArgs ?? "").split(whereSeparator: { $0.isWhitespace }).map(String.init))
        let vcnDisabled = tokens.contains("garnet-vcn=0")
        let gvaDisabled = tokens.contains("garnet-gva=0")
        let webkitMmapDisabled = tokens.contains("garnet-webkitgpu=0")

        let dvdBundle = parseStringProp("IODVDBundleName", in: accelIoreg)
        let gvaCodec = parseStringProp("IOGVACodec", in: accelIoreg)
        let hevcDecodeRaw = parseStringProp("IOGVAHEVCDecode", in: accelIoreg)
        let hevcEncodeRaw = parseStringProp("IOGVAHEVCEncode", in: accelIoreg)
        let hevcDecode = isTruthyPropValue(hevcDecodeRaw)
        let hevcEncode = isTruthyPropValue(hevcEncodeRaw)
        let macfStatus = parseStringProp("Garnet,WebKitMmapStatus", in: driverIoreg)
        let bootState = parseStringProp("Garnet,BootState", in: driverIoreg)

        let macfActive = (macfStatus == "installed")
        let gvaDecodeActive = (dvdBundle == "GarnetVADriver") && hevcDecode
        let gvaActive = gvaDecodeActive && hevcEncode

        // Kernel publishes IODVDBundleName/IOGVA* only when VCN 5.0 boot probe succeeded on MMHUB 4.1.0.
        let vcnConfirmedByCtl = (vcnCtl?.probeMask ?? 0) != 0
        let vcnDeadByCtl = (vcnCtl?.probeMask == 0)
        let vcnConfirmedByIoreg = (dvdBundle == "GarnetVADriver") || (gvaCodec != nil)
        let vcnActive = !vcnDisabled && (vcnConfirmedByCtl || vcnConfirmedByIoreg)
        let mmhubActive = vcnActive

        let vcnCheck: VideoSelfcheckItem
        if vcnDisabled {
            vcnCheck = VideoSelfcheckItem(
                id: "kernel-vcn-mmhub",
                name: "Kernel VCN 5.0 + MMHUB 4.1.0",
                status: .skipped,
                detail: "VCN 5.0 disabled by garnet-vcn=0 boot-arg"
            )
        } else if vcnDeadByCtl {
            vcnCheck = VideoSelfcheckItem(
                id: "kernel-vcn-mmhub",
                name: "Kernel VCN 5.0 + MMHUB 4.1.0",
                status: .fail,
                detail: "VCN 5.0 probe mask is 0x0 (ring inactive on MMHUB 4.1.0)",
                remedy: "Check kernel logs via garnetctl export-diag and verify VCN 5.0 firmware loaded cleanly."
            )
        } else if vcnActive {
            let detail: String
            if let ctl = vcnCtl, let mask = ctl.probeMask {
                let dpg = ctl.dpgEnabled.map { $0 ? "on" : "off" } ?? "?"
                let vt = ctl.vtEnabled.map { $0 ? "on" : "off" } ?? "?"
                detail = "VCN 5.0 + MMHUB 4.1.0 active (probeMask=0x\(String(mask, radix: 16)), DPG=\(dpg), VT=\(vt))"
            } else {
                detail = "VCN 5.0 + MMHUB 4.1.0 active (IODVDBundleName=\(dvdBundle ?? "none"), IOGVACodec=\(gvaCodec ?? "none"))"
            }
            vcnCheck = VideoSelfcheckItem(
                id: "kernel-vcn-mmhub",
                name: "Kernel VCN 5.0 + MMHUB 4.1.0",
                status: .pass,
                detail: detail
            )
        } else if gvaDisabled && (bootState == "ARMED" || bootState == "READY_HEADLESS") {
            vcnCheck = VideoSelfcheckItem(
                id: "kernel-vcn-mmhub",
                name: "Kernel VCN 5.0 + MMHUB 4.1.0",
                status: .warn,
                detail: "Driver is \(bootState ?? "active") with garnet-gva=0; run with sudo for vcnctl VCN 5.0 ring counters"
            )
        } else if !requireFullStack && (bootState == "ARMED" || bootState == "READY_HEADLESS") {
            vcnCheck = VideoSelfcheckItem(
                id: "kernel-vcn-mmhub",
                name: "Kernel VCN 5.0 + MMHUB 4.1.0",
                status: .warn,
                detail: "VCN 5.0 IORegistry keys not present (run with sudo or enable garnet-gva)"
            )
        } else {
            vcnCheck = VideoSelfcheckItem(
                id: "kernel-vcn-mmhub",
                name: "Kernel VCN 5.0 + MMHUB 4.1.0",
                status: .fail,
                detail: "VCN 5.0 + MMHUB 4.1.0 not confirmed active in IORegistry or vcnctl",
                remedy: "Confirm Garnet.kext and GarnetAccel.kext are loaded without garnet-vcn=0."
            )
        }

        let gvaMacfCheck: VideoSelfcheckItem
        if vcnDisabled || gvaDisabled {
            let reason = vcnDisabled ? "garnet-vcn=0" : "garnet-gva=0"
            gvaMacfCheck = VideoSelfcheckItem(
                id: "kernel-gva-macf",
                name: "AppleGVA & MACF Policy",
                status: .skipped,
                detail: "Disabled by boot-arg (\(reason))"
            )
        } else if webkitMmapDisabled {
            gvaMacfCheck = VideoSelfcheckItem(
                id: "kernel-gva-macf",
                name: "AppleGVA & MACF Policy",
                status: .warn,
                detail: "MACF mmap hook disabled by garnet-webkitgpu=0 (sandboxed client Garnet bundle mmap blocked)",
                remedy: "Remove garnet-webkitgpu=0 from OpenCore boot-args to re-enable the MACF mmap hook."
            )
        } else if let status = macfStatus, status != "installed" {
            gvaMacfCheck = VideoSelfcheckItem(
                id: "kernel-gva-macf",
                name: "AppleGVA & MACF Policy",
                status: .fail,
                detail: "Garnet,WebKitMmapStatus=\(status) (expected installed)",
                remedy: "Inspect kernel logs via garnetctl export-diag to verify _mac_file_check_mmap hook installation."
            )
        } else if gvaActive && macfActive {
            gvaMacfCheck = VideoSelfcheckItem(
                id: "kernel-gva-macf",
                name: "AppleGVA & MACF Policy",
                status: .pass,
                detail: "IODVDBundleName=GarnetVADriver, IOGVAHEVCDecode=\(hevcDecodeRaw ?? "1"), IOGVAHEVCEncode=\(hevcEncodeRaw ?? "1"), Garnet,WebKitMmapStatus=installed"
            )
        } else if gvaDecodeActive && macfActive && !hevcEncode {
            gvaMacfCheck = VideoSelfcheckItem(
                id: "kernel-gva-macf",
                name: "AppleGVA & MACF Policy",
                status: .warn,
                detail: "Decode active (IODVDBundleName=GarnetVADriver, IOGVAHEVCDecode=\(hevcDecodeRaw ?? "1"), MACF=installed), IOGVAHEVCEncode absent",
                remedy: "Verify Garnet.kext publishes IOGVAHEVCEncode or use libgarnetvt for hardware HEVC encode."
            )
        } else if !requireFullStack && dvdBundle == nil {
            let detail = macfActive
                ? "Garnet,WebKitMmapStatus=installed; AppleGVA IORegistry keys not published"
                : "AppleGVA IORegistry keys and MACF status not published"
            gvaMacfCheck = VideoSelfcheckItem(
                id: "kernel-gva-macf",
                name: "AppleGVA & MACF Policy",
                status: .warn,
                detail: detail
            )
        } else {
            var missing: [String] = []
            if dvdBundle != "GarnetVADriver" { missing.append("IODVDBundleName=GarnetVADriver") }
            if !hevcDecode { missing.append("IOGVAHEVCDecode=1") }
            if !hevcEncode { missing.append("IOGVAHEVCEncode=1") }
            if !macfActive { missing.append("Garnet,WebKitMmapStatus=installed (got \(macfStatus ?? "absent"))") }
            gvaMacfCheck = VideoSelfcheckItem(
                id: "kernel-gva-macf",
                name: "AppleGVA & MACF Policy",
                status: .fail,
                detail: "Missing/inactive: \(missing.joined(separator: ", "))",
                remedy: "Confirm garnet-gva is enabled (no garnet-gva=0) and Garnet.kext MACF hook installed cleanly."
            )
        }

        return (
            vcnCheck: vcnCheck,
            gvaMacfCheck: gvaMacfCheck,
            vcnActive: vcnActive,
            mmhubActive: mmhubActive,
            gvaActive: gvaActive,
            gvaDisabledByBootArg: gvaDisabled,
            vcnDisabledByBootArg: vcnDisabled,
            macfActive: macfActive,
            macfStatus: macfStatus
        )
    }

    public static func run(
        env: HostEnvironment,
        appBundleURL: URL? = nil,
        runLiveSmoke: Bool = true,
        requireFullStack: Bool = true,
        environment: [String: String] = ProcessInfo.processInfo.environment,
        prefetchedBootArgs: String? = nil,
        prefetchedDriverIoreg: String? = nil,
        prefetchedAccelIoreg: String? = nil,
        prefetchedMediaExtension: MediaExtensionStatus? = nil
    ) -> HardwareVideoSelfcheckReport {
        let bootArgs = prefetchedBootArgs ?? env.runner.run("/usr/sbin/sysctl", ["-n", "kern.bootargs"], timeoutSeconds: 10).stdout
        let driverIoreg = prefetchedDriverIoreg ?? env.runner.run("/usr/sbin/ioreg", ["-rc", "GarnetDriver", "-d", "2"], timeoutSeconds: 10).stdout
        let accelIoreg = prefetchedAccelIoreg ?? env.runner.run("/usr/sbin/ioreg", ["-rc", "GarnetAccelerator", "-d", "1"], timeoutSeconds: 10).stdout

        var parsedVcnCtl: VcnCtlParsedStatus?
        let garnettestURL = env.url(forSystemPath: GarnetPaths.garnetTestPath)
        var gtStat = stat()
        if env.effectiveUID == 0,
           lstat(garnettestURL.path, &gtStat) == 0,
           (gtStat.st_mode & S_IFMT) == S_IFREG,
           FileManager.default.isExecutableFile(atPath: garnettestURL.path) {
            let res = env.runner.run(garnettestURL.path, ["accel", "vcnctl", "status"], timeoutSeconds: 15)
            if res.exitCode == 0 && !res.stdout.isEmpty {
                parsedVcnCtl = parseVcnCtlStatus(res.stdout)
            }
        }

        let kernelEval = evaluateKernelVideoPolicy(
            bootArgs: bootArgs,
            driverIoreg: driverIoreg,
            accelIoreg: accelIoreg,
            vcnCtl: parsedVcnCtl,
            requireFullStack: requireFullStack
        )

        var vaInspect = inspectVADriverBundle(env: env)
        if !vaInspect.installed {
            if kernelEval.vcnDisabledByBootArg || kernelEval.gvaDisabledByBootArg {
                vaInspect.item = VideoSelfcheckItem(
                    id: "vadriver-bundle",
                    name: "GarnetVADriver.bundle",
                    status: .skipped,
                    detail: "Not installed (disabled by boot-arg)"
                )
            } else if !requireFullStack {
                vaInspect.item = VideoSelfcheckItem(
                    id: "vadriver-bundle",
                    name: "GarnetVADriver.bundle",
                    status: .warn,
                    detail: "Not installed at \(GarnetPaths.vaDriverBundlePath)"
                )
            }
        }

        let mediaExt = prefetchedMediaExtension ?? DiagnosticsManager.collectMediaExtensionStatus(env: env, appBundleURL: appBundleURL)
        let mediaExtItem: VideoSelfcheckItem
        if mediaExt.enabled {
            mediaExtItem = VideoSelfcheckItem(
                id: "media-extension",
                name: "MediaExtension (AV1/VP9)",
                status: .pass,
                detail: mediaExt.summary
            )
        } else {
            mediaExtItem = VideoSelfcheckItem(
                id: "media-extension",
                name: "MediaExtension (AV1/VP9)",
                status: .warn,
                detail: mediaExt.summary,
                remedy: mediaExt.actionGuidance
                    ?? "Open /Applications/Garnet.app once and enable Garnet Video Decoder in \(GarnetPaths.mediaExtensionSettingsPath)."
            )
        }

        let irqBefore = parseIntProp("Garnet,IRQFaults", in: driverIoreg)
        var irqAfter = irqBefore
        let smokeItem: VideoSelfcheckItem
        let tokens = Set(bootArgs.split(whereSeparator: { $0.isWhitespace }).map(String.init))
        let vtDisabled = tokens.contains("garnet-vt=0")

        if kernelEval.vcnDisabledByBootArg || vtDisabled {
            smokeItem = VideoSelfcheckItem(
                id: "vt-smoke",
                name: "Live VideoToolbox Decode/Encode Smoke",
                status: .skipped,
                detail: "Skipped (disabled by boot-arg)"
            )
        } else if !runLiveSmoke {
            smokeItem = VideoSelfcheckItem(
                id: "vt-smoke",
                name: "Live VideoToolbox Decode/Encode Smoke",
                status: .skipped,
                detail: "Not run during status refresh (use Run Video Selfcheck or garnetctl verify)"
            )
        } else {
            let smokeResolution = resolveSmokeBinary(env: env, environment: environment)
            switch smokeResolution {
            case .symlinkRefused(let badPath):
                smokeItem = VideoSelfcheckItem(
                    id: "vt-smoke",
                    name: "Live VideoToolbox Decode/Encode Smoke",
                    status: .fail,
                    detail: "Refusing symbolic-link video smoke binary: \(badPath)",
                    remedy: "Point GARNET_VIDEO_SMOKE_BIN to a regular executable binary."
                )
            case .absent(let expectedPath):
                smokeItem = VideoSelfcheckItem(
                    id: "vt-smoke",
                    name: "Live VideoToolbox Decode/Encode Smoke",
                    status: .skipped,
                    detail: "Test binary unavailable at \(expectedPath); skipped live decode/encode smoke"
                )
            case .present(let smokeURL):
                let bridgeURL = env.url(forSystemPath: GarnetPaths.videoToolboxBridgePath)
                do {
                    let plan = try VideoToolboxLaunch.prepare(
                        ["--", smokeURL.path] + smokeArguments,
                        environment: environment,
                        bridgePath: bridgeURL.path
                    )
                    var smokeEnv = environment
                    if let libs = plan.insertLibraries {
                        smokeEnv["DYLD_INSERT_LIBRARIES"] = libs
                    }
                    smokeEnv["GARNET_VT"] = plan.optIn ? "1" : "0"
                    smokeEnv["GARNET_ALLOW"] = "1"
                    let res = env.runner.run(smokeURL.path, arguments: smokeArguments, environment: smokeEnv)
                    let afterIoreg = env.runner.run("/usr/sbin/ioreg", ["-rc", "GarnetDriver", "-d", "2"]).stdout
                    irqAfter = parseIntProp("Garnet,IRQFaults", in: afterIoreg) ?? irqBefore
                    let parsed = parseVideoSmokeOutput(res.stdout)
                    let faults = irqAfter ?? 0
                    if res.exitCode == 0 && parsed.passed && faults == 0 {
                        smokeItem = VideoSelfcheckItem(
                            id: "vt-smoke",
                            name: "Live VideoToolbox Decode/Encode Smoke",
                            status: .pass,
                            detail: "\(parsed.summary) (IRQFaults=0)"
                        )
                    } else {
                        var reasons: [String] = []
                        if res.exitCode != 0 {
                            let errText = res.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
                            reasons.append("exit=\(res.exitCode)\(errText.isEmpty ? "" : " (\(errText))")")
                        }
                        if !parsed.passed {
                            reasons.append(parsed.summary)
                        }
                        if faults != 0 {
                            reasons.append("Garnet,IRQFaults=\(faults) (expected 0)")
                        }
                        smokeItem = VideoSelfcheckItem(
                            id: "vt-smoke",
                            name: "Live VideoToolbox Decode/Encode Smoke",
                            status: .fail,
                            detail: reasons.joined(separator: "; "),
                            remedy: "Inspect VCN/VideoToolbox logs with garnetctl export-diag; pass garnet-gva=0 to fall back to software GVA."
                        )
                    }
                } catch {
                    smokeItem = VideoSelfcheckItem(
                        id: "vt-smoke",
                        name: "Live VideoToolbox Decode/Encode Smoke",
                        status: .fail,
                        detail: "Cannot prepare vt-run launch: \(error.localizedDescription)",
                        remedy: "Ensure \(GarnetPaths.videoToolboxBridgePath) is installed and readable."
                    )
                }
            }
        }

        let checks = [
            kernelEval.vcnCheck,
            kernelEval.gvaMacfCheck,
            vaInspect.item,
            mediaExtItem,
            smokeItem
        ]
        var remedies: [String] = []
        for item in checks where item.status == .fail || item.status == .warn {
            if let r = item.remedy, !remedies.contains(r) {
                remedies.append(r)
            }
        }
        let failCount = checks.filter { $0.status == .fail }.count
        let warnCount = checks.filter { $0.status == .warn }.count
        let passCount = checks.filter { $0.status == .pass }.count
        let passed = (failCount == 0)
        let degraded = passed && warnCount > 0
        let summary: String
        if !passed {
            summary = "FAIL (\(failCount) failed, \(warnCount) warnings, \(passCount) passed)"
        } else if degraded {
            summary = "DEGRADED (\(passCount) passed, \(warnCount) warnings)"
        } else {
            summary = "PASS (\(passCount) passed)"
        }

        return HardwareVideoSelfcheckReport(
            passed: passed,
            degraded: degraded,
            summary: summary,
            vcnActive: kernelEval.vcnActive,
            mmhubActive: kernelEval.mmhubActive,
            gvaActive: kernelEval.gvaActive,
            gvaDisabledByBootArg: kernelEval.gvaDisabledByBootArg,
            vcnDisabledByBootArg: kernelEval.vcnDisabledByBootArg,
            macfAllowlistActive: kernelEval.macfActive,
            macfStatus: kernelEval.macfStatus,
            vaDriverInstalled: vaInspect.installed,
            vaDriverOwnershipModeOK: vaInspect.ownershipModeOK,
            mediaExtension: mediaExt,
            smokeTestStatus: smokeItem.status,
            irqFaultsBefore: irqBefore,
            irqFaultsAfter: irqAfter,
            checks: checks,
            remedies: remedies
        )
    }

    private enum SmokeBinaryResolution {
        case present(URL)
        case absent(String)
        case symlinkRefused(String)
    }

    static let smokeArguments = ["video-smoke"]

    /// The `garnetctl` that runs now, or the one inside the running Garnet.app. Its version matches this code.
    private static func runningCLI() -> URL? {
        guard let executable = Bundle.main.executableURL?.resolvingSymlinksInPath() else { return nil }
        if executable.lastPathComponent == "garnetctl" { return executable }
        return Bundle.main.url(forResource: "garnetctl", withExtension: nil)
    }

    private static func resolveSmokeBinary(
        env: HostEnvironment,
        environment: [String: String]
    ) -> SmokeBinaryResolution {
        let candidateURL: URL
        if let overridePath = environment["GARNET_VIDEO_SMOKE_BIN"], !overridePath.isEmpty {
            candidateURL = URL(fileURLWithPath: overridePath)
        } else {
            candidateURL = runningCLI() ?? env.url(forSystemPath: GarnetPaths.selfContainedCLIPath)
        }
        var st = stat()
        guard lstat(candidateURL.path, &st) == 0 else {
            return .absent(candidateURL.path)
        }
        let kind = st.st_mode & S_IFMT
        if kind == S_IFLNK {
            return .symlinkRefused(candidateURL.path)
        }
        guard kind == S_IFREG, FileManager.default.isExecutableFile(atPath: candidateURL.path) else {
            return .absent(candidateURL.path)
        }
        return .present(candidateURL)
    }

    private static func parseUInt64Token(_ raw: String) -> UInt64? {
        let tok = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if tok.hasPrefix("0x") || tok.hasPrefix("0X") {
            return UInt64(tok.dropFirst(2), radix: 16)
        }
        return UInt64(tok, radix: 10)
    }

    private static func parseStringProp(_ key: String, in ioreg: String) -> String? {
        let needle = "\"\(key)\""
        for rawLine in ioreg.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            guard line.contains(needle), let eq = line.range(of: "=") else { continue }
            var rhs = String(line[eq.upperBound...]).trimmingCharacters(in: .whitespacesAndNewlines)
            if rhs.hasPrefix("\"") && rhs.hasSuffix("\"") && rhs.count >= 2 {
                rhs = String(rhs.dropFirst().dropLast())
            }
            return rhs
        }
        return nil
    }

    private static func parseIntProp(_ key: String, in ioreg: String) -> Int? {
        guard let raw = parseStringProp(key, in: ioreg) else { return nil }
        return Int(raw)
    }

    private static func isTruthyPropValue(_ raw: String?) -> Bool {
        guard let raw else { return false }
        switch raw.lowercased() {
        case "1", "yes", "true":
            return true
        default:
            return (Int(raw) ?? 0) > 0
        }
    }
}
