import Foundation

/// A private copy of an installer payload. The payload usually sits in a folder the user can write,
/// so a file verified there can be replaced before root copies it. Verify and install only the copy.
enum PayloadSnapshot {
    private static let namePrefix = ".garnet-payload-"

    /// Runs `body` with the copy and removes it afterwards. The copy is a clone when it stays on one APFS volume.
    static func with<T>(_ payloadURL: URL, env: HostEnvironment, _ body: (URL) throws -> T) throws -> T {
        let fm = FileManager.default
        // Only root can enter root's home, so nobody else can reach or rename the copy.
        let privileged = env.effectiveUID == 0 && env.sysRoot.path == "/"
        let base = privileged ? URL(fileURLWithPath: "/private/var/root", isDirectory: true) : fm.temporaryDirectory
        removeStale(in: base)

        var template = Array(base.appendingPathComponent("\(namePrefix)XXXXXX").path.utf8CString)
        guard mkdtemp(&template) != nil else {
            throw SystemInstallError.transactionFailed("Cannot create a private folder in \(base.path): errno \(errno)")
        }
        let folder = URL(fileURLWithPath: String(cString: template), isDirectory: true)
        defer { remove(folder) }

        let copy = folder.appendingPathComponent("Payload", isDirectory: true)
        do {
            try fm.copyItem(at: payloadURL.standardizedFileURL.resolvingSymlinksInPath(), to: copy)
        } catch {
            throw SystemInstallError.payloadInvalid("Cannot copy the payload \(payloadURL.path): \(error.localizedDescription)")
        }
        return try body(copy)
    }

    /// An installer that was killed leaves its copy behind.
    private static func removeStale(in base: URL) {
        let fm = FileManager.default
        for name in (try? fm.contentsOfDirectory(atPath: base.path)) ?? [] where name.hasPrefix(namePrefix) {
            let url = base.appendingPathComponent(name)
            let modified = (try? fm.attributesOfItem(atPath: url.path))?[.modificationDate] as? Date
            if let modified, modified < Date(timeIntervalSinceNow: -86_400) { remove(url) }
        }
    }

    /// A payload may hold read-only folders, which only root could empty.
    private static func remove(_ folder: URL) {
        let fm = FileManager.default
        for case let name as String in fm.enumerator(atPath: folder.path) ?? .init() {
            let path = folder.appendingPathComponent(name).path
            var st = stat()
            if lstat(path, &st) == 0, st.st_mode & S_IFMT == S_IFDIR { chmod(path, 0o700) }
        }
        try? fm.removeItem(at: folder)
    }
}
