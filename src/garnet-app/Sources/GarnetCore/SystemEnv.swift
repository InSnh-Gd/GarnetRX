import Foundation
import Dispatch
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif

/// Runs the app's garnetctl as root. The app bundle is writable without a password, so the root
/// shell copies the binary into a directory only root can write and runs that copy, and only if it
/// still has the digest taken when the app started.
public enum ElevatedCLI {
    public static func shellCommand(
        cliPath: String,
        expectedSHA256: String,
        arguments: [String],
        stagingParent: String = "/private/tmp"
    ) -> String {
        func quote(_ s: String) -> String { "'" + s.replacingOccurrences(of: "'", with: "'\\''") + "'" }
        return [
            "PATH=/usr/bin:/bin:$PATH",
            "d=$(mktemp -d \(quote(stagingParent + "/garnetctl.XXXXXX"))) || exit 1",
            "trap 'rm -rf \"$d\"' EXIT",
            "cp \(quote(cliPath)) \"$d/garnetctl\" || exit 1",
            "xattr -d com.apple.quarantine \"$d/garnetctl\" 2>/dev/null || true",
            "chmod 500 \"$d/garnetctl\" || exit 1",
            "set -- $(shasum -a 256 \"$d/garnetctl\")",
            "[ \"$1\" = \(quote(expectedSHA256)) ] || { echo 'garnetctl changed since Garnet.app started; nothing was run. Reinstall Garnet.app.' >&2; exit 1; }",
            "\"$d/garnetctl\" " + arguments.map(quote).joined(separator: " ")
        ].joined(separator: "; ")
    }
}

public struct CommandResult: Sendable {
    public let exitCode: Int32
    public let stdout: String
    public let stderr: String
    public let timedOut: Bool

    public init(exitCode: Int32, stdout: String, stderr: String, timedOut: Bool = false) {
        self.exitCode = exitCode
        self.stdout = stdout
        self.stderr = stderr
        self.timedOut = timedOut
    }
}

public protocol CommandRunning: Sendable {
    func run(_ executable: String, arguments: [String], environment: [String: String]?) -> CommandResult
    func run(
        _ executable: String,
        arguments: [String],
        environment: [String: String]?,
        timeoutSeconds: TimeInterval?,
        maxOutputBytes: Int?
    ) -> CommandResult
    func run(
        _ executable: String,
        arguments: [String],
        environment: [String: String]?,
        timeoutSeconds: TimeInterval?,
        maxOutputBytes: Int?,
        retainTail: Bool
    ) -> CommandResult
}

public extension CommandRunning {
    func run(_ executable: String, _ arguments: [String]) -> CommandResult {
        run(executable, arguments: arguments, environment: nil)
    }

    func run(
        _ executable: String,
        _ arguments: [String],
        timeoutSeconds: TimeInterval?,
        maxOutputBytes: Int? = nil,
        retainTail: Bool = false
    ) -> CommandResult {
        run(
            executable,
            arguments: arguments,
            environment: nil,
            timeoutSeconds: timeoutSeconds,
            maxOutputBytes: maxOutputBytes,
            retainTail: retainTail
        )
    }

    func run(
        _ executable: String,
        arguments: [String],
        environment: [String: String]?,
        timeoutSeconds: TimeInterval?,
        maxOutputBytes: Int? = nil
    ) -> CommandResult {
        run(executable, arguments: arguments, environment: environment)
    }

    func run(
        _ executable: String,
        arguments: [String],
        environment: [String: String]?,
        timeoutSeconds: TimeInterval?,
        maxOutputBytes: Int? = nil,
        retainTail: Bool
    ) -> CommandResult {
        run(
            executable,
            arguments: arguments,
            environment: environment,
            timeoutSeconds: timeoutSeconds,
            maxOutputBytes: maxOutputBytes
        )
    }
}

private final class PipeDataBox: @unchecked Sendable {
    private let lock = NSLock()
    private let maxBytes: Int?
    private let retainTail: Bool
    private var data = Data()
    private var stopRequested = false

    init(maxBytes: Int? = nil, retainTail: Bool = false) {
        self.maxBytes = maxBytes
        self.retainTail = retainTail
    }

    func requestStop() {
        lock.lock()
        stopRequested = true
        lock.unlock()
    }

    var shouldStop: Bool {
        lock.lock()
        let v = stopRequested
        lock.unlock()
        return v
    }

    func append(_ bytes: UnsafeRawPointer, count: Int) {
        guard count > 0 else { return }
        let ptr = bytes.assumingMemoryBound(to: UInt8.self)
        lock.lock()
        defer { lock.unlock() }
        guard let maxBytes else {
            data.append(ptr, count: count)
            return
        }
        guard maxBytes > 0 else { return }
        if !retainTail {
            if data.count < maxBytes {
                let take = min(count, maxBytes - data.count)
                data.append(ptr, count: take)
            }
            return
        }
        if count >= maxBytes {
            data = Data(bytes: ptr.advanced(by: count - maxBytes), count: maxBytes)
            return
        }
        data.append(ptr, count: count)
        // Compact once buffer reaches 2x cap so peak memory stays bounded while keeping amortized O(1) appends.
        if data.count >= maxBytes && data.count - maxBytes >= maxBytes {
            let dropCount = data.count - maxBytes
            data = data.withUnsafeBytes { raw -> Data in
                guard let base = raw.baseAddress else { return Data() }
                return Data(bytes: base.advanced(by: dropCount), count: maxBytes)
            }
        }
    }

    func snapshotData() -> Data {
        lock.lock()
        defer { lock.unlock() }
        if retainTail, let maxBytes, maxBytes > 0, data.count > maxBytes {
            let dropCount = data.count - maxBytes
            return data.withUnsafeBytes { raw -> Data in
                guard let base = raw.baseAddress else { return Data() }
                return Data(bytes: base.advanced(by: dropCount), count: maxBytes)
            }
        }
        return data
    }
}

public final class ProcessCommandRunner: CommandRunning, @unchecked Sendable {
    public init() {}

    private static func drainPipe(
        _ handle: FileHandle,
        into box: PipeDataBox,
        pollEnabled: Bool
    ) {
        let fd = handle.fileDescriptor
        guard fd >= 0 else { return }
        var buffer = [UInt8](repeating: 0, count: 16384)
        while !box.shouldStop {
            if pollEnabled {
                var pfd = pollfd(fd: fd, events: Int16(POLLIN), revents: 0)
                let pr = poll(&pfd, 1, 100)
                if pr == 0 {
                    continue
                }
                if pr < 0 {
                    if errno == EINTR { continue }
                    break
                }
                if (pfd.revents & Int16(POLLNVAL)) != 0 {
                    break
                }
            }
            let n = buffer.withUnsafeMutableBytes { rawBuf -> Int in
                guard let base = rawBuf.baseAddress else { return 0 }
                return read(fd, base, rawBuf.count)
            }
            if n > 0 {
                buffer.withUnsafeBytes { rawBuf in
                    if let base = rawBuf.baseAddress {
                        box.append(base, count: n)
                    }
                }
            } else if n == 0 {
                break
            } else {
                if errno == EINTR { continue }
                break
            }
        }
    }

    public func run(_ executable: String, arguments: [String], environment: [String: String]? = nil) -> CommandResult {
        run(
            executable,
            arguments: arguments,
            environment: environment,
            timeoutSeconds: nil,
            maxOutputBytes: nil,
            retainTail: false
        )
    }

    public func run(
        _ executable: String,
        arguments: [String],
        environment: [String: String]? = nil,
        timeoutSeconds: TimeInterval?,
        maxOutputBytes: Int? = nil
    ) -> CommandResult {
        run(
            executable,
            arguments: arguments,
            environment: environment,
            timeoutSeconds: timeoutSeconds,
            maxOutputBytes: maxOutputBytes,
            retainTail: false
        )
    }

    public func run(
        _ executable: String,
        arguments: [String],
        environment: [String: String]? = nil,
        timeoutSeconds: TimeInterval?,
        maxOutputBytes: Int? = nil,
        retainTail: Bool
    ) -> CommandResult {
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: executable)
        proc.arguments = arguments
        if let environment {
            var merged = ProcessInfo.processInfo.environment
            for (k, v) in environment { merged[k] = v }
            proc.environment = merged
        }
        let outPipe = Pipe()
        let errPipe = Pipe()
        proc.standardOutput = outPipe
        proc.standardError = errPipe

        let done = DispatchSemaphore(value: 0)
        proc.terminationHandler = { _ in done.signal() }

        do {
            try proc.run()
        } catch {
            return CommandResult(exitCode: 127, stdout: "", stderr: error.localizedDescription)
        }

        // Drain stdout and stderr concurrently so >64 KiB output never deadlocks termination,
        // while polling when timeout-bounded so inherited grandchild FDs cannot block forever.
        let pollEnabled = timeoutSeconds != nil
        let outBox = PipeDataBox(maxBytes: maxOutputBytes, retainTail: retainTail)
        let errBox = PipeDataBox(maxBytes: maxOutputBytes, retainTail: retainTail)
        let ioGroup = DispatchGroup()
        ioGroup.enter()
        DispatchQueue.global(qos: .userInitiated).async {
            Self.drainPipe(outPipe.fileHandleForReading, into: outBox, pollEnabled: pollEnabled)
            ioGroup.leave()
        }
        ioGroup.enter()
        DispatchQueue.global(qos: .userInitiated).async {
            Self.drainPipe(errPipe.fileHandleForReading, into: errBox, pollEnabled: pollEnabled)
            ioGroup.leave()
        }

        if let timeoutSeconds {
            let clampedTimeout = max(timeoutSeconds, 0.01)
            if done.wait(timeout: .now() + clampedTimeout) == .timedOut {
                let pid = proc.processIdentifier
                proc.terminate()
                if done.wait(timeout: .now() + 0.5) == .timedOut && proc.isRunning {
                    #if canImport(Darwin) || canImport(Glibc)
                    if pid > 0 {
                        _ = kill(pid, SIGKILL)
                    }
                    _ = done.wait(timeout: .now() + 0.5)
                    #endif
                }
                if ioGroup.wait(timeout: .now() + 0.5) == .timedOut {
                    outBox.requestStop()
                    errBox.requestStop()
                    _ = ioGroup.wait(timeout: .now() + 0.25)
                }
                let outStr = String(decoding: outBox.snapshotData(), as: UTF8.self)
                let rawErr = String(decoding: errBox.snapshotData(), as: UTF8.self)
                let limitDesc = clampedTimeout >= 1.0
                    ? "\(Int(clampedTimeout.rounded(.up)))s"
                    : "\(Int((clampedTimeout * 1000.0).rounded(.up)))ms"
                let note = "command timed out after \(limitDesc)"
                let errStr = rawErr.isEmpty ? note : "\(rawErr)\n\(note)"
                return CommandResult(exitCode: 124, stdout: outStr, stderr: errStr, timedOut: true)
            }
            if ioGroup.wait(timeout: .now() + 1.0) == .timedOut {
                outBox.requestStop()
                errBox.requestStop()
                _ = ioGroup.wait(timeout: .now() + 0.25)
            }
        } else {
            done.wait()
            ioGroup.wait()
        }

        return CommandResult(
            exitCode: proc.terminationStatus,
            stdout: String(decoding: outBox.snapshotData(), as: UTF8.self),
            stderr: String(decoding: errBox.snapshotData(), as: UTF8.self),
            timedOut: false
        )
    }
}

public struct PCIGPUInfo: Codable, Equatable, Sendable {
    public let vendorID: UInt32
    public let deviceID: UInt32
    public let revisionID: UInt32?
    public let classCode: UInt32
    public let model: String
    public let hasAssignedAddresses: Bool
    public let maxAssignedBarSizeBytes: UInt64

    public init(
        vendorID: UInt32,
        deviceID: UInt32,
        revisionID: UInt32? = nil,
        classCode: UInt32,
        model: String,
        hasAssignedAddresses: Bool,
        maxAssignedBarSizeBytes: UInt64
    ) {
        self.vendorID = vendorID
        self.deviceID = deviceID
        self.revisionID = revisionID
        self.classCode = classCode
        self.model = model
        self.hasAssignedAddresses = hasAssignedAddresses
        self.maxAssignedBarSizeBytes = maxAssignedBarSizeBytes
    }

    public var pciIDString: String {
        String(format: "%04x:%04x", vendorID & 0xFFFF, deviceID & 0xFFFF)
    }

    public var isNavi44: Bool {
        vendorID == 0x1002 && deviceID == 0x7590
    }

    public var isNavi48RX9070: Bool {
        vendorID == 0x1002 && deviceID == 0x7550
    }

    public var isNavi48R9700: Bool {
        vendorID == 0x1002 && deviceID == 0x7551
    }

    public var isNavi48Kicker: Bool {
        guard isNavi48R9700 else { return false }
        // Fail closed when revision-id is unavailable on 1002:7551 (could be unsupported R9600D rev 0xC8).
        guard let rev = revisionID else { return true }
        return (rev & 0xFF) == 0xC8
    }

    public var isSupportedNavi48: Bool {
        isNavi48RX9070 || (isNavi48R9700 && !isNavi48Kicker)
    }

    public var isVerifiedNavi48: Bool {
        // RX 9070 XT (1002:7550 rev 0xC0), RX 9070 GRE (rev 0xC2), and RX 9070 (rev 0xC3) are formally supported; missing or unknown revision-id fails closed to experimental.
        guard isNavi48RX9070, let rev = revisionID else { return false }
        let revByte = rev & 0xFF
        return revByte == 0xC0 || revByte == 0xC2 || revByte == 0xC3
    }

    public var verifiedNavi48DisplayName: String? {
        guard isNavi48RX9070, let rev = revisionID else { return nil }
        switch rev & 0xFF {
        case 0xC0: return "RX 9070 XT (1002:7550 rev 0xC0)"
        case 0xC2: return "RX 9070 GRE (1002:7550 rev 0xC2)"
        case 0xC3: return "RX 9070 (1002:7550 rev 0xC3)"
        default: return nil
        }
    }

    public var isExperimentalNavi48: Bool {
        isSupportedNavi48 && !isVerifiedNavi48
    }

    public var isNavi48: Bool {
        isNavi48RX9070 || isNavi48R9700
    }

    public var isRDNA4: Bool {
        isNavi44 || isNavi48
    }

    public static func fallbackDisplayName(vendorID: UInt32, deviceID: UInt32, revisionID: UInt32?) -> String? {
        guard vendorID == 0x1002 else { return nil }
        let rev = revisionID.map { $0 & 0xFF }
        switch deviceID {
        case 0x7590:
            switch rev {
            case 0xC0: return "AMD Radeon RX 9060 XT"
            case 0xC1: return "AMD Radeon RX 9060 XT LP"
            case 0xC7: return "AMD Radeon RX 9060"
            default:   return "AMD Radeon RX 9060 XT"
            }
        case 0x7550:
            switch rev {
            case 0xC0: return "AMD Radeon RX 9070 XT"
            case 0xC2: return "AMD Radeon RX 9070 GRE"
            case 0xC3: return "AMD Radeon RX 9070"
            default:   return "AMD Radeon RX 9070/XT"
            }
        case 0x7551:
            switch rev {
            case 0xC0: return "AMD Radeon AI PRO R9700"
            case 0xC1: return "AMD Radeon AI PRO R9700S"
            case 0xC8: return "AMD Radeon AI PRO R9600D"
            default:   return "AMD Radeon AI PRO R9700"
            }
        default:
            return nil
        }
    }
}

public struct SIPStatusInfo: Codable, Equatable, Sendable {
    public let csrActiveConfigHex: String?
    public let csrValue: UInt32?
    public let kextSigningDisabled: Bool
    public let fsProtectionsDisabled: Bool
    public let readyForAuxKC: Bool
    public let authenticatedRootSealed: Bool?
    public let bootArgs: String?
    public let detail: String

    public init(
        csrActiveConfigHex: String?,
        csrValue: UInt32?,
        kextSigningDisabled: Bool,
        fsProtectionsDisabled: Bool,
        readyForAuxKC: Bool,
        authenticatedRootSealed: Bool? = nil,
        bootArgs: String?,
        detail: String
    ) {
        self.csrActiveConfigHex = csrActiveConfigHex
        self.csrValue = csrValue
        self.kextSigningDisabled = kextSigningDisabled
        self.fsProtectionsDisabled = fsProtectionsDisabled
        self.readyForAuxKC = readyForAuxKC
        self.authenticatedRootSealed = authenticatedRootSealed
        self.bootArgs = bootArgs
        self.detail = detail
    }

    public var filesystemProtectionsDisabled: Bool {
        fsProtectionsDisabled
    }
}

public enum AMFISecurityState: String, Codable, Equatable, Sendable {
    case enabledViaAMFIAnchor = "enabled-via-amfianchor"
    case disabledViaBootArg = "disabled-via-boot-arg"
    case enabledWithoutAnchor = "enabled-without-anchor"

    public var displayName: String {
        switch self {
        case .enabledViaAMFIAnchor: return "Enabled (AMFIAnchor)"
        case .disabledViaBootArg: return "Disabled (amfi=0x80)"
        case .enabledWithoutAnchor: return "Enabled (No Anchor)"
        }
    }
}

public enum AuthenticatedRootState: String, Codable, Equatable, Sendable {
    case sealed = "sealed"
    case unauthenticated = "unauthenticated"
    case unknown = "unknown"

    public var displayName: String {
        switch self {
        case .sealed: return "Sealed (SSV Enabled)"
        case .unauthenticated: return "Unauthenticated (0x0800 set)"
        case .unknown: return "Unknown"
        }
    }
}

public enum SIPKextFsState: String, Codable, Equatable, Sendable {
    case fullSIP = "full-sip"
    case minimalAuxKC = "minimal-auxkc"
    case legacyAuxKC = "legacy-auxkc"
    case custom = "custom"
    case unknown = "unknown"

    public func displayName(csrHex: String?) -> String {
        switch self {
        case .fullSIP: return "0x0000 Full SIP"
        case .minimalAuxKC: return "0x0003 Minimal AuxKC"
        case .legacyAuxKC: return "0x0803 Legacy AuxKC"
        case .custom: return "\(csrHex ?? "custom") Custom SIP"
        case .unknown: return "Unknown"
        }
    }
}

public struct SecurityPostureInfo: Codable, Equatable, Sendable {
    public let amfiState: AMFISecurityState
    public let authenticatedRootState: AuthenticatedRootState
    public let sipKextFsState: SIPKextFsState
    public let csrActiveConfigHex: String?
    public let csrValue: UInt32?
    public let summary: String

    public init(
        amfiState: AMFISecurityState,
        authenticatedRootState: AuthenticatedRootState,
        sipKextFsState: SIPKextFsState,
        csrActiveConfigHex: String?,
        csrValue: UInt32?,
        summary: String
    ) {
        self.amfiState = amfiState
        self.authenticatedRootState = authenticatedRootState
        self.sipKextFsState = sipKextFsState
        self.csrActiveConfigHex = csrActiveConfigHex
        self.csrValue = csrValue
        self.summary = summary
    }

    public static func parseAuthenticatedRootOutput(_ stdout: String?) -> AuthenticatedRootState {
        guard let stdout else { return .unknown }
        let lower = stdout.lowercased()
        if lower.contains("authenticated root status: enabled") {
            return .sealed
        }
        if lower.contains("authenticated root status: disabled") {
            return .unauthenticated
        }
        return .unknown
    }

    public static func evaluate(
        sip: SIPStatusInfo,
        amfi: AMFIAnchorStatusInfo,
        authenticatedRootOutput: String? = nil
    ) -> SecurityPostureInfo {
        let amfiState: AMFISecurityState
        // amfi=0x80 disables AMFI globally even when AMFIAnchor is also loaded.
        if amfi.amfiDisabledByBootArg {
            amfiState = .disabledViaBootArg
        } else if amfi.garnetAnchorLoaded {
            amfiState = .enabledViaAMFIAnchor
        } else {
            amfiState = .enabledWithoutAnchor
        }

        let parsedAR = parseAuthenticatedRootOutput(authenticatedRootOutput)
        let authRootState: AuthenticatedRootState
        if parsedAR != .unknown {
            authRootState = parsedAR
        } else if let sealed = sip.authenticatedRootSealed {
            authRootState = sealed ? .sealed : .unauthenticated
        } else if let val = sip.csrValue {
            authRootState = ((val & 0x0800) == 0) ? .sealed : .unauthenticated
        } else {
            authRootState = .unknown
        }

        let sipState: SIPKextFsState
        if let val = sip.csrValue {
            switch val {
            case 0x0000: sipState = .fullSIP
            case 0x0003: sipState = .minimalAuxKC
            case 0x0803: sipState = .legacyAuxKC
            default: sipState = .custom
            }
        } else if sip.readyForAuxKC {
            sipState = .custom
        } else {
            sipState = .unknown
        }

        let summary = "AMFI: \(amfiState.displayName) | Authenticated Root (SSV): \(authRootState.displayName) | SIP: \(sipState.displayName(csrHex: sip.csrActiveConfigHex))"
        return SecurityPostureInfo(
            amfiState: amfiState,
            authenticatedRootState: authRootState,
            sipKextFsState: sipState,
            csrActiveConfigHex: sip.csrActiveConfigHex,
            csrValue: sip.csrValue,
            summary: summary
        )
    }
}

public struct AMFIAnchorStatusInfo: Codable, Equatable, Sendable {
    public let servicePresent: Bool
    public let installStatus: Int?
    public let anchorReady: Bool
    public let loadedAnchors: [String]
    public let garnetAnchorLoaded: Bool
    public let amfiDisabledByBootArg: Bool
    public let detail: String

    public init(
        servicePresent: Bool,
        installStatus: Int?,
        anchorReady: Bool,
        loadedAnchors: [String],
        garnetAnchorLoaded: Bool,
        amfiDisabledByBootArg: Bool,
        detail: String
    ) {
        self.servicePresent = servicePresent
        self.installStatus = installStatus
        self.anchorReady = anchorReady
        self.loadedAnchors = loadedAnchors
        self.garnetAnchorLoaded = garnetAnchorLoaded
        self.amfiDisabledByBootArg = amfiDisabledByBootArg
        self.detail = detail
    }
}

public struct HostEnvironment: Sendable {
    public let sysRoot: URL
    public let bootKCPath: String
    public let systemKCPath: String
    public let runner: CommandRunning
    public let effectiveUID: UInt32
    public let userHomeDirectories: [String]?

    public init(
        sysRoot: URL = URL(fileURLWithPath: "/"),
        bootKCPath: String = "/System/Library/KernelCollections/BootKernelExtensions.kc",
        systemKCPath: String = "/System/Library/KernelCollections/SystemKernelExtensions.kc",
        runner: CommandRunning = ProcessCommandRunner(),
        effectiveUID: UInt32 = geteuid(),
        userHomeDirectories: [String]? = nil
    ) {
        self.sysRoot = sysRoot
        self.bootKCPath = bootKCPath
        self.systemKCPath = systemKCPath
        self.runner = runner
        self.effectiveUID = effectiveUID
        self.userHomeDirectories = userHomeDirectories
    }

    public func url(forSystemPath absPath: String) -> URL {
        if sysRoot.path == "/" {
            return URL(fileURLWithPath: absPath)
        }
        let trimmed = absPath.hasPrefix("/") ? String(absPath.dropFirst()) : absPath
        return sysRoot.appendingPathComponent(trimmed)
    }

    public static func isValidUsername(_ username: String) -> Bool {
        guard !username.isEmpty,
              username.count <= 64,
              username != ".",
              username != ".." else {
            return false
        }
        return username.allSatisfy {
            $0.isASCII && ($0.isLetter || $0.isNumber || $0 == "_" || $0 == "-" || $0 == ".")
        }
    }

    public static func resolveCandidateUserHomes(
        effectiveUID: UInt32,
        environment: [String: String],
        currentHome: String,
        effectiveUIDHome: String? = nil,
        lookupUserHome: (String) -> String?,
        consoleUserHome: () -> String?
    ) -> [String] {
        var result: [String] = []
        var seen: Set<String> = []

        func appendHome(_ raw: String?) {
            guard let raw else { return }
            let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
            guard trimmed.hasPrefix("/"),
                  trimmed.count > 1,
                  !trimmed.contains("\0"),
                  !trimmed.split(separator: "/").contains("..") else {
                return
            }
            let normalized = URL(fileURLWithPath: trimmed).standardizedFileURL.path
            if seen.insert(normalized).inserted {
                result.append(normalized)
            }
        }

        if effectiveUID == 0 {
            if let sudoUser = environment["SUDO_USER"]?.trimmingCharacters(in: .whitespacesAndNewlines),
               sudoUser != "root",
               isValidUsername(sudoUser) {
                appendHome(lookupUserHome(sudoUser))
            }
            appendHome(consoleUserHome())
            appendHome(currentHome)
            appendHome(effectiveUIDHome)
        } else {
            appendHome(currentHome)
            appendHome(effectiveUIDHome)
        }
        return result
    }

    public func candidateUserHomeURLs() -> [URL] {
        if let explicit = userHomeDirectories {
            var seen: Set<String> = []
            var urls: [URL] = []
            for raw in explicit {
                let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
                guard trimmed.hasPrefix("/"),
                      trimmed.count > 1,
                      !trimmed.contains("\0"),
                      !trimmed.split(separator: "/").contains("..") else {
                    continue
                }
                let normalized = URL(fileURLWithPath: trimmed).standardizedFileURL.path
                if seen.insert(normalized).inserted {
                    urls.append(url(forSystemPath: normalized))
                }
            }
            return urls
        }
        let isLiveRoot = sysRoot.path == "/"
        let homes = Self.resolveCandidateUserHomes(
            effectiveUID: effectiveUID,
            environment: ProcessInfo.processInfo.environment,
            currentHome: NSHomeDirectory(),
            effectiveUIDHome: isLiveRoot ? Self.homeDirectory(forUID: effectiveUID) : nil,
            lookupUserHome: { Self.homeDirectory(forUsername: $0) },
            consoleUserHome: { isLiveRoot ? Self.consoleUserHomeDirectory() : nil }
        )
        return homes.map { url(forSystemPath: $0) }
    }

    private static func homeDirectory(forUsername username: String) -> String? {
        guard isValidUsername(username) else { return nil }
        var pwd = passwd()
        var result: UnsafeMutablePointer<passwd>?
        var buf = [CChar](repeating: 0, count: 4096)
        return username.withCString { cName in
            buf.withUnsafeMutableBufferPointer { ptr -> String? in
                let rc = getpwnam_r(cName, &pwd, ptr.baseAddress, ptr.count, &result)
                guard rc == 0, let pw = result, let dirPtr = pw.pointee.pw_dir else {
                    return nil
                }
                let dir = String(cString: dirPtr)
                return dir.isEmpty ? nil : dir
            }
        }
    }

    private static func homeDirectory(forUID uid: uid_t) -> String? {
        var pwd = passwd()
        var result: UnsafeMutablePointer<passwd>?
        var buf = [CChar](repeating: 0, count: 4096)
        return buf.withUnsafeMutableBufferPointer { ptr -> String? in
            let rc = getpwuid_r(uid, &pwd, ptr.baseAddress, ptr.count, &result)
            guard rc == 0, let pw = result, let dirPtr = pw.pointee.pw_dir else {
                return nil
            }
            let dir = String(cString: dirPtr)
            return dir.isEmpty ? nil : dir
        }
    }

    private static func consoleUserHomeDirectory() -> String? {
        var st = stat()
        guard stat("/dev/console", &st) == 0, st.st_uid != 0 else {
            return nil
        }
        return homeDirectory(forUID: st.st_uid)
    }

    public func readProductVersion() -> String {
        runner.run("/usr/bin/sw_vers", ["-productVersion"], timeoutSeconds: 10).stdout.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    public func readBuildVersion() -> String {
        runner.run("/usr/bin/sw_vers", ["-buildVersion"], timeoutSeconds: 10).stdout.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    public func readArch() -> String {
        runner.run("/usr/bin/uname", ["-m"], timeoutSeconds: 10).stdout.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    public func readIsVM() -> Bool {
        let out = runner.run("/usr/sbin/sysctl", ["-n", "machdep.cpu.features"], timeoutSeconds: 10).stdout
        return out.split(whereSeparator: { $0.isWhitespace }).contains("VMM")
    }

    public struct CPUX86_64V3Status: Codable, Equatable, Sendable {
        public let supported: Bool
        public let missingFeatures: [String]
        public let detail: String

        public init(supported: Bool, missingFeatures: [String], detail: String) {
            self.supported = supported
            self.missingFeatures = missingFeatures
            self.detail = detail
        }
    }

    public static func evaluateX86_64V3Support(
        features: String,
        leaf7Features: String,
        extFeatures: String,
        hwOptional: [String: String] = [:]
    ) -> CPUX86_64V3Status {
        let featTokens = Set(features.split(whereSeparator: { $0.isWhitespace }).map(String.init))
        let leaf7Tokens = Set(leaf7Features.split(whereSeparator: { $0.isWhitespace }).map(String.init))
        let extTokens = Set(extFeatures.split(whereSeparator: { $0.isWhitespace }).map(String.init))

        var missing: [String] = []
        for req in ["AVX1.0", "FMA", "F16C", "MOVBE", "POPCNT", "OSXSAVE"] {
            if !featTokens.contains(req) { missing.append(req) }
        }
        for req in ["AVX2", "BMI1", "BMI2"] {
            if !leaf7Tokens.contains(req) { missing.append(req) }
        }
        if !extTokens.contains("LZCNT") {
            missing.append("LZCNT")
        }
        for key in ["hw.optional.avx1_0", "hw.optional.avx2_0", "hw.optional.bmi1", "hw.optional.bmi2", "hw.optional.fma", "hw.optional.f16c"] {
            if let raw = hwOptional[key] {
                let val = raw.trimmingCharacters(in: .whitespacesAndNewlines)
                if !val.isEmpty && val != "1" {
                    missing.append("\(key)=\(val)")
                }
            }
        }
        if missing.isEmpty {
            return CPUX86_64V3Status(
                supported: true,
                missingFeatures: [],
                detail: "x86_64_v3 verified (AVX1.0, AVX2, FMA, F16C, BMI1, BMI2, MOVBE, POPCNT, LZCNT, OSXSAVE)"
            )
        }
        let joined = missing.joined(separator: ", ")
        return CPUX86_64V3Status(
            supported: false,
            missingFeatures: missing,
            detail: "Missing x86_64_v3 CPU feature(s): \(joined). Requires Intel Haswell (4th gen)+ or AMD Zen 1+ CPU."
        )
    }

    public func readX86_64V3Support() -> CPUX86_64V3Status {
        let features = runner.run("/usr/sbin/sysctl", ["-n", "machdep.cpu.features"]).stdout
        let leaf7 = runner.run("/usr/sbin/sysctl", ["-n", "machdep.cpu.leaf7_features"]).stdout
        let ext = runner.run("/usr/sbin/sysctl", ["-n", "machdep.cpu.extfeatures"]).stdout
        var hwOptional: [String: String] = [:]
        // Cross-check only real XNU hw.optional keys (never nonexistent lzcnt/movbe/popcnt).
        for key in ["hw.optional.avx1_0", "hw.optional.avx2_0", "hw.optional.bmi1", "hw.optional.bmi2", "hw.optional.fma", "hw.optional.f16c"] {
            let res = runner.run("/usr/sbin/sysctl", ["-n", key])
            if res.exitCode == 0 {
                let trimmed = res.stdout.trimmingCharacters(in: .whitespacesAndNewlines)
                if !trimmed.isEmpty {
                    hwOptional[key] = trimmed
                }
            }
        }
        return Self.evaluateX86_64V3Support(
            features: features,
            leaf7Features: leaf7,
            extFeatures: ext,
            hwOptional: hwOptional
        )
    }

    public static func isSupportedMacOSVersion(_ version: String) -> Bool {
        version == "15" || version.hasPrefix("15.") || version == "26" || version.hasPrefix("26.")
    }

    public static func isMacOS26Version(_ version: String) -> Bool {
        isSupportedMacOSVersion(version)
    }

    public func readSIPStatus() -> SIPStatusInfo {
        let ioregOut = runner.run("/usr/sbin/ioreg", ["-rd1", "-p", "IODeviceTree", "-n", "options"], timeoutSeconds: 10).stdout
        let csrutilOut = runner.run("/usr/bin/csrutil", ["status"], timeoutSeconds: 10).stdout

        var csrVal: UInt32?
        var csrHex: String?
        var bootArgs: String?

        for rawLine in ioregOut.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            if line.contains("\"csr-active-config\""), let lt = line.firstIndex(of: "<"), let gt = line.firstIndex(of: ">"), lt < gt {
                let rawHex = String(line[line.index(after: lt)..<gt]).replacingOccurrences(of: " ", with: "")
                if rawHex.count == 8, let be = UInt32(rawHex, radix: 16) {
                    let le = be.byteSwapped
                    csrVal = le
                    csrHex = String(format: "0x%04x", le)
                }
            } else if line.contains("\"boot-args\""), let eq = line.range(of: "=") {
                var rhs = String(line[eq.upperBound...]).trimmingCharacters(in: .whitespaces)
                if rhs.hasPrefix("\"") && rhs.hasSuffix("\"") && rhs.count >= 2 {
                    rhs = String(rhs.dropFirst().dropLast())
                }
                bootArgs = rhs
            }
        }

        let trimmedCsrutil = csrutilOut.trimmingCharacters(in: .whitespacesAndNewlines)
        if csrVal == nil && trimmedCsrutil == "System Integrity Protection status: enabled." {
            csrVal = 0
        }
        let sipFullyDisabledByUtil = trimmedCsrutil == "System Integrity Protection status: disabled."
        let kextOffByUtil = sipFullyDisabledByUtil || csrutilOut.contains("Kext Signing: disabled")
        let fsOffByUtil = sipFullyDisabledByUtil || csrutilOut.contains("Filesystem Protections: disabled")
        let csrKextBit = ((csrVal ?? 0) & 0x001) != 0
        let csrFsBit = ((csrVal ?? 0) & 0x002) != 0
        let kextOff = kextOffByUtil || csrKextBit
        let fsOff = fsOffByUtil || csrFsBit
        let ready = kextOff && fsOff
        let authRootOut = runner.run("/usr/bin/csrutil", ["authenticated-root", "status"], timeoutSeconds: 10).stdout
        let parsedAR = SecurityPostureInfo.parseAuthenticatedRootOutput(authRootOut)
        let authRootSealed: Bool?
        switch parsedAR {
        case .sealed:
            authRootSealed = true
        case .unauthenticated:
            authRootSealed = false
        case .unknown:
            authRootSealed = csrVal.map { ($0 & 0x0800) == 0 }
        }
        let detail: String
        let ssvNote = authRootSealed.map { $0 ? ", SSV sealed" : ", SSV unauthenticated" } ?? ""
        if ready {
            detail = "Kext Signing & Filesystem Protections disabled (csr-active-config \(csrHex ?? "custom")\(ssvNote))"
        } else if fsOff {
            detail = "Filesystem Protections disabled, Kext Signing enabled (csr-active-config \(csrHex ?? "custom")\(ssvNote); AuxKC requires 0x0003)"
        } else {
            detail = "SIP blocks /Library/Extensions & AuxKC rebuild (need OpenCore csr-active-config = 03000000)"
        }
        return SIPStatusInfo(
            csrActiveConfigHex: csrHex,
            csrValue: csrVal,
            kextSigningDisabled: kextOff,
            fsProtectionsDisabled: fsOff,
            readyForAuxKC: ready,
            authenticatedRootSealed: authRootSealed,
            bootArgs: bootArgs,
            detail: detail
        )
    }

    public func readSecurityPosture(
        sip: SIPStatusInfo? = nil,
        amfi: AMFIAnchorStatusInfo? = nil
    ) -> SecurityPostureInfo {
        let effectiveSIP = sip ?? readSIPStatus()
        let effectiveAMFI = amfi ?? readAMFIAnchorStatus(bootArgs: effectiveSIP.bootArgs)
        let authRootOut = runner.run("/usr/bin/csrutil", ["authenticated-root", "status"], timeoutSeconds: 10).stdout
        return SecurityPostureInfo.evaluate(
            sip: effectiveSIP,
            amfi: effectiveAMFI,
            authenticatedRootOutput: authRootOut
        )
    }

    public func readAMFIAnchorStatus(bootArgs: String? = nil) -> AMFIAnchorStatusInfo {
        let effectiveArgs = bootArgs ?? readSIPStatus().bootArgs ?? ""
        let argTokens = Set(effectiveArgs.split(whereSeparator: { $0.isWhitespace }).map(String.init))
        let amfiOff = argTokens.contains("amfi=0x80")

        let ioregOut = runner.run("/usr/sbin/ioreg", ["-r", "-c", "AMFIAnchor", "-l"], timeoutSeconds: 10).stdout
        let servicePresent = ioregOut.contains("AMFIAnchor")
        var installStatus: Int?
        var anchorReady = false
        var loadedAnchors: [String] = []
        var inLoadedAnchors = false
        var anchorDepth = 0

        func recordAnchorID(_ raw: String) {
            var cleaned = raw.trimmingCharacters(in: .whitespacesAndNewlines)
            while cleaned.hasSuffix(",") || cleaned.hasSuffix(";") || cleaned.hasSuffix(")") || cleaned.hasSuffix("}") {
                cleaned = String(cleaned.dropLast()).trimmingCharacters(in: .whitespacesAndNewlines)
            }
            if cleaned.hasPrefix("\"") && cleaned.hasSuffix("\"") && cleaned.count >= 2 {
                cleaned = String(cleaned.dropFirst().dropLast())
            }
            if !cleaned.isEmpty && !cleaned.hasPrefix("{") && !cleaned.hasPrefix("(") && !loadedAnchors.contains(cleaned) {
                loadedAnchors.append(cleaned)
            }
        }

        for rawLine in ioregOut.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            if line.contains("\"InstallStatus\""), let eq = line.range(of: "=") {
                installStatus = Int(line[eq.upperBound...].trimmingCharacters(in: .whitespacesAndNewlines))
            } else if line.contains("\"AnchorReady\""), let eq = line.range(of: "=") {
                let rhs = line[eq.upperBound...].trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
                anchorReady = (rhs == "yes" || rhs == "true" || rhs == "1")
            } else if line.contains("\"LoadedAnchors\"") {
                inLoadedAnchors = true
                anchorDepth = 0
                if line.contains("\"org.garnet.code-signing\"") {
                    recordAnchorID("org.garnet.code-signing")
                }
                for ch in line {
                    if ch == "(" || ch == "{" { anchorDepth += 1 }
                    else if ch == ")" || ch == "}" { anchorDepth -= 1 }
                }
                if anchorDepth <= 0 && (line.contains(")") || line.contains("}")) {
                    inLoadedAnchors = false
                }
            } else if inLoadedAnchors {
                if line.contains("\"org.garnet.code-signing\"") {
                    recordAnchorID("org.garnet.code-signing")
                }
                if (line.contains("\"ID\"") || line.contains("\"AnchorID\"")), let eq = line.range(of: "=") {
                    recordAnchorID(String(line[eq.upperBound...]))
                }
                for ch in line {
                    if ch == "(" || ch == "{" { anchorDepth += 1 }
                    else if ch == ")" || ch == "}" { anchorDepth -= 1 }
                }
                if anchorDepth <= 0 {
                    inLoadedAnchors = false
                }
            }
        }

        let garnetLoaded = (installStatus == 1) && anchorReady && loadedAnchors.contains("org.garnet.code-signing")
        let detail: String
        if garnetLoaded && amfiOff {
            detail = "AMFIAnchor installed (InstallStatus=1) with org.garnet.code-signing loaded, but amfi=0x80 is still disabling AMFI — remove amfi=0x80 from OpenCore boot-args to re-enable AMFI"
        } else if garnetLoaded {
            detail = "AMFIAnchor installed (InstallStatus=1) with org.garnet.code-signing active (AMFI enabled)"
        } else if servicePresent {
            detail = "AMFIAnchor present (InstallStatus=\(installStatus.map(String.init) ?? "?"), AnchorReady=\(anchorReady)), but org.garnet.code-signing is not loaded"
        } else if amfiOff {
            detail = "Legacy amfi=0x80 active (AMFIAnchor not loaded)"
        } else {
            detail = "Neither AMFIAnchor (org.garnet.code-signing) nor amfi=0x80 is active"
        }

        return AMFIAnchorStatusInfo(
            servicePresent: servicePresent,
            installStatus: installStatus,
            anchorReady: anchorReady,
            loadedAnchors: loadedAnchors,
            garnetAnchorLoaded: garnetLoaded,
            amfiDisabledByBootArg: amfiOff,
            detail: detail
        )
    }

    public static func parseBootKCLateBindArmed(fromDriverIoreg output: String) -> Bool {
        for rawLine in output.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            guard line.contains("\"Garnet,BootKCLateBind\""),
                  let eq = line.range(of: "=") else {
                continue
            }
            var rhs = String(line[eq.upperBound...]).trimmingCharacters(in: .whitespacesAndNewlines)
            if rhs.hasPrefix("\"") && rhs.hasSuffix("\"") && rhs.count >= 2 {
                rhs = String(rhs.dropFirst().dropLast())
            }
            switch rhs.lowercased() {
            case "armed", "true", "yes":
                return true
            default:
                return false
            }
        }
        return false
    }

    public func readBootKCLateBindArmed() -> Bool {
        let out = runner.run("/usr/sbin/ioreg", ["-rc", "GarnetDriver", "-d", "2"]).stdout
        return Self.parseBootKCLateBindArmed(fromDriverIoreg: out)
    }

    public func readPCIGPUs() -> [PCIGPUInfo] {
        let out = runner.run("/usr/sbin/ioreg", ["-r", "-c", "IOPCIDevice", "-d", "1", "-l"]).stdout
        var gpus: [PCIGPUInfo] = []

        var curVendor: UInt32?
        var curDevice: UInt32?
        var curRevision: UInt32?
        var curClass: UInt32?
        var curModel: String = ""
        var curMaxBar: UInt64 = 0
        var curHasAssigned = false

        func flushCurrent() {
            if let v = curVendor, let d = curDevice, let c = curClass {
                // PCI display controller base class is 0x03 (little-endian raw dword: byte 2 == 0x03 -> 0x030000..0x03ffff)
                if (c >> 16) == 0x03 {
                    let resolvedModel = curModel.isEmpty
                        ? (PCIGPUInfo.fallbackDisplayName(vendorID: v, deviceID: d, revisionID: curRevision) ?? "Unknown GPU")
                        : curModel
                    gpus.append(PCIGPUInfo(
                        vendorID: v,
                        deviceID: d,
                        revisionID: curRevision,
                        classCode: c,
                        model: resolvedModel,
                        hasAssignedAddresses: curHasAssigned,
                        maxAssignedBarSizeBytes: curMaxBar
                    ))
                }
            }
            curVendor = nil
            curDevice = nil
            curRevision = nil
            curClass = nil
            curModel = ""
            curMaxBar = 0
            curHasAssigned = false
        }

        for rawLine in out.components(separatedBy: .newlines) {
            let trimmed = rawLine.trimmingCharacters(in: .whitespaces)
            if trimmed.hasPrefix("+-o ") {
                flushCurrent()
                continue
            }
            if trimmed.contains("\"vendor-id\""), let val = parseLEDWord(from: trimmed) {
                curVendor = val
            } else if trimmed.contains("\"device-id\""), let val = parseLEDWord(from: trimmed) {
                curDevice = val
            } else if trimmed.contains("\"revision-id\""), let val = parseLERevisionByte(from: trimmed) {
                curRevision = val
            } else if trimmed.contains("\"class-code\""), let val = parseLEDWord(from: trimmed) {
                curClass = val
            } else if trimmed.contains("\"model\""), let eq = trimmed.range(of: "=") {
                var rhs = String(trimmed[eq.upperBound...]).trimmingCharacters(in: .whitespaces)
                if rhs.hasPrefix("\"") && rhs.hasSuffix("\"") && rhs.count >= 2 {
                    rhs = String(rhs.dropFirst().dropLast())
                } else if let lt = rhs.firstIndex(of: "<"), let gt = rhs.firstIndex(of: ">"), lt < gt {
                    let inner = String(rhs[rhs.index(after: lt)..<gt]).trimmingCharacters(in: .whitespaces)
                    if inner.hasPrefix("\"") && inner.hasSuffix("\"") && inner.count >= 2 {
                        rhs = String(inner.dropFirst().dropLast())
                    } else if let decoded = decodeASCIIHexData(inner) {
                        rhs = decoded
                    } else {
                        rhs = inner
                    }
                }
                curModel = rhs
            } else if trimmed.contains("\"assigned-addresses\""), let lt = trimmed.firstIndex(of: "<"), let gt = trimmed.firstIndex(of: ">"), lt < gt {
                curHasAssigned = true
                let hexStr = String(trimmed[trimmed.index(after: lt)..<gt]).replacingOccurrences(of: " ", with: "")
                // Each assigned-addresses tuple is 5 little-endian uint32 words (20 bytes = 40 hex chars); words 3,4 form 64-bit size (hi, lo).
                var idx = hexStr.startIndex
                while hexStr.distance(from: idx, to: hexStr.endIndex) >= 40 {
                    let s3Start = hexStr.index(idx, offsetBy: 24)
                    let s3End = hexStr.index(idx, offsetBy: 32)
                    let s4End = hexStr.index(idx, offsetBy: 40)
                    if let hiLE = UInt32(hexStr[s3Start..<s3End], radix: 16)?.byteSwapped,
                       let loLE = UInt32(hexStr[s3End..<s4End], radix: 16)?.byteSwapped {
                        let sz = (UInt64(hiLE) << 32) | UInt64(loLE)
                        if sz > curMaxBar { curMaxBar = sz }
                    }
                    idx = s4End
                }
            }
        }
        flushCurrent()
        return gpus
    }

    private func decodeASCIIHexData(_ raw: String) -> String? {
        let hex = raw.replacingOccurrences(of: " ", with: "")
        guard !hex.isEmpty, hex.count % 2 == 0 else { return nil }
        var bytes: [UInt8] = []
        var idx = hex.startIndex
        while idx < hex.endIndex {
            let next = hex.index(idx, offsetBy: 2)
            guard let b = UInt8(hex[idx..<next], radix: 16) else { return nil }
            if b == 0 { break }
            bytes.append(b)
            idx = next
        }
        guard !bytes.isEmpty, let s = String(bytes: bytes, encoding: .utf8) else { return nil }
        return s.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    private func parseLERevisionByte(from line: String) -> UInt32? {
        guard let lt = line.firstIndex(of: "<"), let gt = line.firstIndex(of: ">"), lt < gt else {
            return nil
        }
        let hex = String(line[line.index(after: lt)..<gt]).replacingOccurrences(of: " ", with: "")
        guard (hex.count == 2 || hex.count == 4 || hex.count == 8),
              UInt32(hex, radix: 16) != nil,
              let firstByte = UInt32(hex.prefix(2), radix: 16) else {
            return nil
        }
        return firstByte
    }

    private func parseLEDWord(from line: String) -> UInt32? {
        guard let lt = line.firstIndex(of: "<"), let gt = line.firstIndex(of: ">"), lt < gt else {
            return nil
        }
        let hex = String(line[line.index(after: lt)..<gt]).replacingOccurrences(of: " ", with: "")
        guard hex.count == 8, let be = UInt32(hex, radix: 16) else { return nil }
        return be.byteSwapped
    }

    public func discoverEFIPartitions() -> [EFIPartitionInfo] {
        let res = runner.run("/usr/sbin/diskutil", ["list", "-plist"])
        guard res.exitCode == 0, let data = res.stdout.data(using: .utf8) else {
            return []
        }
        return EFIPartitionInfo.parse(diskutilListPlist: data)
    }
}

public struct EFIPartitionInfo: Identifiable, Equatable, Sendable {
    public var id: String { deviceIdentifier }
    public let deviceIdentifier: String
    public let volumeName: String
    public let sizeBytes: Int64
    public let mountPoint: String?
    public let openCoreConfigPath: String?

    public var isMounted: Bool { mountPoint != nil }

    public var displayLabel: String {
        let mb = max(1, Int((sizeBytes + 500_000) / 1_000_000))
        let state = mountPoint.map { "Mounted: \($0)" } ?? "Not mounted"
        return "\(deviceIdentifier) — \(volumeName) (\(mb) MB) [\(state)]"
    }

    public init(
        deviceIdentifier: String,
        volumeName: String,
        sizeBytes: Int64,
        mountPoint: String?,
        openCoreConfigPath: String?
    ) {
        self.deviceIdentifier = deviceIdentifier
        self.volumeName = volumeName
        self.sizeBytes = sizeBytes
        self.mountPoint = mountPoint
        self.openCoreConfigPath = openCoreConfigPath
    }

    /// Strict trust-boundary check: only plain BSD partition nodes (`disk<N>s<M>`).
    public static func isValidBSDPartition(_ identifier: String) -> Bool {
        guard identifier.hasPrefix("disk"), identifier.count <= 16 else { return false }
        let rest = identifier.dropFirst(4)
        guard let sIdx = rest.firstIndex(of: "s") else { return false }
        let diskPart = rest[..<sIdx]
        let slicePart = rest[rest.index(after: sIdx)...]
        guard !diskPart.isEmpty, !slicePart.isEmpty else { return false }
        return diskPart.allSatisfy { $0.isASCII && $0.isNumber }
            && slicePart.allSatisfy { $0.isASCII && $0.isNumber }
    }

    public static func parse(
        diskutilListPlist data: Data,
        fileManager: FileManager = .default
    ) -> [EFIPartitionInfo] {
        guard let root = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any],
              let disks = root["AllDisksAndPartitions"] as? [[String: Any]] else {
            return []
        }
        var result: [EFIPartitionInfo] = []
        for disk in disks {
            let partitions = (disk["Partitions"] as? [[String: Any]]) ?? []
            for part in partitions {
                let content = (part["Content"] as? String) ?? ""
                guard content == "EFI" || content.caseInsensitiveCompare("C12A7328-F81F-11D2-BA4B-00A0C93EC93B") == .orderedSame else {
                    continue
                }
                guard let devID = part["DeviceIdentifier"] as? String,
                      isValidBSDPartition(devID) else {
                    continue
                }
                let rawName = (part["VolumeName"] as? String)?.trimmingCharacters(in: .whitespacesAndNewlines)
                let volName = (rawName?.isEmpty == false) ? rawName! : "EFI"
                let sizeBytes = (part["Size"] as? Int64) ?? Int64((part["Size"] as? Int) ?? 0)
                let rawMount = (part["MountPoint"] as? String)?.trimmingCharacters(in: .whitespacesAndNewlines)
                let mountPoint = (rawMount?.isEmpty == false) ? rawMount : nil
                var ocConfig: String? = nil
                if let mp = mountPoint {
                    let candidate = URL(fileURLWithPath: mp)
                        .appendingPathComponent("EFI/OC/config.plist").path
                    if fileManager.fileExists(atPath: candidate) {
                        ocConfig = candidate
                    }
                }
                result.append(EFIPartitionInfo(
                    deviceIdentifier: devID,
                    volumeName: volName,
                    sizeBytes: sizeBytes,
                    mountPoint: mountPoint,
                    openCoreConfigPath: ocConfig
                ))
            }
        }
        return result
    }
}
