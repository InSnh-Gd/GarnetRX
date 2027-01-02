import Foundation
import CryptoKit
#if canImport(GarnetCore)
import GarnetCore
#endif

@main
struct GarnetCoreTestsRunner {
    private static var passed = 0
    private static var failed = 0

    static func check(_ name: String, _ cond: @autoclosure () -> Bool, detail: String = "") {
        if cond() {
            passed += 1
        } else {
            failed += 1
            fputs("FAIL: \(name)\(detail.isEmpty ? "" : " (\(detail))")\n", stderr)
        }
    }

    static func runDevelopmentMetalBundleTests(tempRoot: URL) throws {
        let fm = FileManager.default
        let bundle = tempRoot.appendingPathComponent("dev-bundle/GarnetMetal.bundle")
        let macOS = bundle.appendingPathComponent("Contents/MacOS")
        try fm.createDirectory(at: macOS, withIntermediateDirectories: true)
        let executable = macOS.appendingPathComponent("GarnetMetal")
        func accepted(_ environment: [String: String]) -> Bool {
            (try? SystemDiskInstaller.requireReleaseMetalBundle(at: bundle, environment: environment)) != nil
        }
        try Data("release build".utf8).write(to: executable)
        check("Release GarnetMetal.bundle is accepted", accepted([:]))
        try Data("\0GARNET LOCK ORDER VIOLATION: fixture\0".utf8).write(to: executable)
        check("Development GarnetMetal.bundle is refused", !accepted([:]))
        check("GARNET_ALLOW_DEV_BUNDLE=1 accepts a development bundle",
              accepted(["GARNET_ALLOW_DEV_BUNDLE": "1"]))
    }

    static func sha256Hex(_ data: Data) -> String {
        SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
    }

    private static func runSystemTar(_ args: [String]) -> CommandResult {
        if FileManager.default.isExecutableFile(atPath: "/usr/bin/tar") {
            return ProcessCommandRunner().run("/usr/bin/tar", args)
        }
        return ProcessCommandRunner().run("/usr/bin/env", ["tar"] + args)
    }

    private static func makeSyntheticPE32PlusEFI(subsystem: UInt16 = 10, machine: UInt16 = 0x8664) -> Data {
        var d = Data(count: 0x200)
        // DOS MZ header + e_lfanew = 0x80
        d[0] = 0x4D; d[1] = 0x5A
        d[0x3C] = 0x80
        // PE\0\0
        let pe = 0x80
        d[pe] = 0x50; d[pe + 1] = 0x45; d[pe + 2] = 0x00; d[pe + 3] = 0x00
        // COFF Machine
        d[pe + 4] = UInt8(machine & 0xFF)
        d[pe + 5] = UInt8((machine >> 8) & 0xFF)
        // Optional header magic = PE32+ (0x020B) at pe + 24
        let opt = pe + 24
        d[opt] = 0x0B; d[opt + 1] = 0x02
        // Subsystem at opt + 68 (10 = EFI application)
        d[opt + 68] = UInt8(subsystem & 0xFF)
        d[opt + 69] = UInt8((subsystem >> 8) & 0xFF)
        return d
    }

    private static func hexToData(_ hex: String) -> Data {
        var b = Data()
        var idx = hex.startIndex
        while hex.distance(from: idx, to: hex.endIndex) >= 2 {
            let nxt = hex.index(idx, offsetBy: 2)
            b.append(UInt8(hex[idx..<nxt], radix: 16) ?? 0)
            idx = nxt
        }
        return b
    }

    private static func writeDummyAnchorInjector(
        at dir: URL,
        skidHex: String = "0102030405060708090a0b0c0d0e0f1011121314",
        anchorID: String = "org.garnet.code-signing"
    ) throws {
        let fm = FileManager.default
        try fm.createDirectory(at: dir.appendingPathComponent("Contents"), withIntermediateDirectories: true)
        let spkiB64 = Data(repeating: 0x30, count: 96).base64EncodedString()
        let skidB64 = hexToData(skidHex).base64EncodedString()
        let plist = """
        <?xml version="1.0" encoding="UTF-8"?>
        <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
        <plist version="1.0"><dict>
        <key>CFBundleIdentifier</key><string>org.garnet.anchor-injector</string>
        <key>CFBundleVersion</key><string>1.0.0</string>
        <key>OSBundleRequired</key><string>Root</string>
        <key>OSBundleLibraries</key><dict><key>org.b00t0x.AMFIAnchor</key><string>0.1.0</string></dict>
        <key>IOKitPersonalities</key><dict>
            <key>org.garnet.anchor-injector</key><dict>
                <key>CFBundleIdentifier</key><string>org.b00t0x.AMFIAnchor</string>
                <key>IOClass</key><string>AMFIAnchorProvider</string>
                <key>IOProviderClass</key><string>IOResources</string>
                <key>AMFIAnchorConfig</key><dict>
                    <key>SchemaVersion</key><integer>1</integer>
                    <key>Anchors</key><dict>
                        <key>\(anchorID)</key><dict>
                            <key>SPKI</key><data>\(spkiB64)</data>
                            <key>SKID</key><data>\(skidB64)</data>
                        </dict>
                    </dict>
                </dict>
            </dict>
        </dict>
        </dict></plist>
        """
        try plist.write(to: dir.appendingPathComponent("Contents/Info.plist"), atomically: true, encoding: .utf8)
    }

    private static func writeDummyLiluKext(at dir: URL, shortVersion: String? = "1.7.2") throws {
        let fm = FileManager.default
        let macosDir = dir.appendingPathComponent("Contents/MacOS")
        try fm.createDirectory(at: macosDir, withIntermediateDirectories: true)
        try Data("lilu-fixture".utf8).write(to: macosDir.appendingPathComponent("Lilu"))
        let plistURL = dir.appendingPathComponent("Contents/Info.plist")
        if let ver = shortVersion {
            let plist: [String: Any] = [
                "CFBundleIdentifier": "as.vit9696.Lilu",
                "CFBundleExecutable": "Lilu",
                "CFBundleShortVersionString": ver,
                "CFBundleVersion": ver
            ]
            try writePlist(plist, to: plistURL)
        } else if fm.fileExists(atPath: plistURL.path) {
            try fm.removeItem(at: plistURL)
        }
    }

    // MARK: - Little-Endian Binary Builders for Synthetic Mach-O / KC Tests

    private static func appendLE32(_ d: inout Data, _ v: UInt32) {
        var le = v.littleEndian
        withUnsafeBytes(of: &le) { d.append(contentsOf: $0) }
    }

    private static func appendLE64(_ d: inout Data, _ v: UInt64) {
        var le = v.littleEndian
        withUnsafeBytes(of: &le) { d.append(contentsOf: $0) }
    }

    private static func appendFixed16(_ d: inout Data, _ s: String) {
        var bytes = Array(s.utf8.prefix(16))
        while bytes.count < 16 { bytes.append(0) }
        d.append(contentsOf: bytes)
    }

    private static func makeIOPCIMachO(uuid: [UInt8], textSize: Int = 0x50000, textBodyPatch: (inout [UInt8], Int) -> Void) -> Data {
        // Build a valid MH_KEXT_BUNDLE with LC_UUID + LC_SEGMENT_64(__TEXT -> __text)
        let hdrSize = 32
        let lcUuidSize = 24
        let lcSegSize = 72 + 80
        let cmdsSize = lcUuidSize + lcSegSize
        let textRel = 0x1000
        let totalSize = textRel + textSize

        var data = Data(count: totalSize)
        func writeLE32(at off: Int, _ v: UInt32) {
            var le = v.littleEndian
            withUnsafeBytes(of: &le) { data.replaceSubrange(off..<(off + 4), with: $0) }
        }
        func writeLE64(at off: Int, _ v: UInt64) {
            var le = v.littleEndian
            withUnsafeBytes(of: &le) { data.replaceSubrange(off..<(off + 8), with: $0) }
        }
        func writeFixed16(at off: Int, _ s: String) {
            var b = Array(s.utf8.prefix(16))
            while b.count < 16 { b.append(0) }
            data.replaceSubrange(off..<(off + 16), with: b)
        }

        // mach_header_64
        writeLE32(at: 0, 0xFEEDFACF)
        writeLE32(at: 4, 0x01000007)
        writeLE32(at: 8, 3)
        writeLE32(at: 12, 11) // MH_KEXT_BUNDLE
        writeLE32(at: 16, 2)  // ncmds
        writeLE32(at: 20, UInt32(cmdsSize))

        // LC_UUID
        writeLE32(at: hdrSize, 0x1B)
        writeLE32(at: hdrSize + 4, UInt32(lcUuidSize))
        data.replaceSubrange((hdrSize + 8)..<(hdrSize + 24), with: uuid)

        // LC_SEGMENT_64 __TEXT + __text
        let segOff = hdrSize + lcUuidSize
        let vmBase: UInt64 = 0x100000
        writeLE32(at: segOff, 0x19)
        writeLE32(at: segOff + 4, UInt32(lcSegSize))
        writeFixed16(at: segOff + 8, "__TEXT")
        writeLE64(at: segOff + 24, vmBase)
        writeLE64(at: segOff + 32, UInt64(totalSize))
        writeLE64(at: segOff + 40, 0)
        writeLE64(at: segOff + 48, UInt64(totalSize))
        writeLE32(at: segOff + 64, 1)

        let sectOff = segOff + 72
        writeFixed16(at: sectOff, "__text")
        writeFixed16(at: sectOff + 16, "__TEXT")
        writeLE64(at: sectOff + 32, vmBase + UInt64(textRel))
        writeLE64(at: sectOff + 40, UInt64(textSize))
        writeLE32(at: sectOff + 48, UInt32(textRel))

        var body = [UInt8](repeating: 0x90, count: textSize)
        textBodyPatch(&body, textRel)
        data.replaceSubrange(textRel..<(textRel + textSize), with: body)
        return data
    }

    private static func populateValidIOPCIFunc(bytes: inout [UInt8], textRel: Int, entryHdrOff: Int) {
        let e = entryHdrOff - textRel
        let prologue: [UInt8] = [
            0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56,
            0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xEC,
            0x58, 0x89, 0x4D, 0xB4, 0x41, 0x89, 0xD6, 0x49,
            0x89, 0xF5, 0x48, 0x89
        ]
        let site1: [UInt8] = [0x48, 0x3D, 0x01, 0x00, 0x00, 0x40, 0x44, 0x8B, 0x75, 0xD4, 0x41, 0x83, 0xD6, 0xFF]
        let site2: [UInt8] = [0x48, 0x3D, 0x01, 0x00, 0x00, 0x40, 0x89, 0xC1, 0x48, 0x0F, 0x42, 0xC8, 0x0F, 0x92, 0xC0, 0x20, 0xC2]
        let ctxR16: [UInt8] = [0xBA, 0x04, 0x00, 0x00, 0x00, 0x31, 0xC9]
        let ctxW16: [UInt8] = [0xBA, 0x04, 0x00, 0x00, 0x00, 0x45, 0x31, 0xC0]
        let ctxR32: [UInt8] = [0x4C, 0x89, 0xEE, 0x44, 0x89, 0xFA, 0x31, 0xC9]
        let ctxW32: [UInt8] = [0xB9, 0xFF, 0xFF, 0xFF, 0xFF, 0x45, 0x31, 0xC0]
        let anchorClass: [UInt8] = [0x41, 0x0F, 0xB7, 0x45, 0x2E, 0xC1, 0xE0, 0x10, 0x3D, 0x00, 0x00, 0x03, 0x00]
        let anchorBus: [UInt8] = [0x48, 0x8B, 0x45, 0xC8, 0x80, 0x78, 0x32, 0x00]
        let anchorInit: [UInt8] = [0x48, 0x8B, 0x55, 0xC8, 0x4C, 0x8B, 0x74, 0xC2, 0x60, 0x4C, 0x89, 0xF7, 0x44, 0x89, 0xEE, 0x4C, 0x89, 0xFA, 0x49, 0x89, 0xC8]
        let anchorFin: [UInt8] = [0x49, 0x89, 0x46, 0x40, 0x41, 0x80, 0xFC, 0x01, 0x75, 0x1A, 0x41, 0x80, 0x4E, 0x54, 0x80, 0x48, 0x8B, 0x45, 0xC0, 0xF6, 0x80, 0x91, 0x00, 0x00, 0x00, 0x20, 0x74, 0x08, 0x49, 0xC7, 0x46, 0x48, 0xFF, 0xFF, 0xFF, 0xFF]

        func put(_ off: Int, _ pat: [UInt8]) {
            for i in 0..<pat.count { bytes[e + off + i] = pat[i] }
        }
        put(0, prologue)
        put(0x1D, ctxR16)
        put(0x3E, ctxW16)
        put(0xBF, anchorClass)
        put(0x11C, ctxR32)
        put(0x134, ctxW32)
        put(0x197, anchorBus)
        put(0x2B2, site1)
        put(0x3B7, site2)
        put(0x3CE, anchorInit)
        put(0x3F6, anchorFin)

        let helpers: [(Int, Int)] = [
            (0x24, 0x306D8 - textRel),
            (0x46, 0x32AE6 - textRel),
            (0x124, 0x2F9E0 - textRel),
            (0x13C, 0x32B6A - textRel),
            (0x3E3, 0x3EEBF - textRel)
        ]
        for (site, helperTextOff) in helpers {
            bytes[helperTextOff] = 0x55
            bytes[helperTextOff + 1] = 0x48
            bytes[helperTextOff + 2] = 0x89
            bytes[helperTextOff + 3] = 0xE5
            let rel = Int32(helperTextOff - (e + site + 5))
            bytes[e + site] = 0xE8
            var le = rel.littleEndian
            withUnsafeBytes(of: &le) { raw in
                for k in 0..<4 { bytes[e + site + 1 + k] = raw[k] }
            }
        }
    }

    private struct SyntheticKCFixture {
        let dir: URL
        let bootKC: URL
        let sysKC: URL
        let payloadDir: URL
        let layoutId: String
        let shortId: String
    }

    private static func buildSyntheticKCsAndPayload(
        root: URL,
        iopciData: Data,
        bootBase: UInt64 = StreamingKCImage.bootKernelChainedBase,
        includeExtraBootSegments: Bool = false,
        lastClassSlots: Int = 320,
        bootInheritedSlot: Bool = false
    ) throws -> SyntheticKCFixture {
        let fm = FileManager.default
        let kcDir = root.appendingPathComponent("kcs")
        try fm.createDirectory(at: kcDir, withIntermediateDirectories: true)

        // Build BootKC as MH_FILESET containing com.apple.iokit.IOPCIFamily + ___cxa_pure_virtual sym
        let iopciFileOff: UInt64 = 0x4000
        let bootSymFileOff: UInt64 = UInt64(0x4000 + iopciData.count)
        let pureVirtualVA: UInt64 = bootBase + 0x2000
        let bootHelperOff: UInt64 = 0x2100
        let bootHelperVA: UInt64 = bootBase + bootHelperOff
        let bootHelperSymName = "__ZN8OSObject10bootHelperEv"

        var bootStr = Data([0])
        let pureStrOff = UInt32(bootStr.count)
        bootStr.append(contentsOf: "___cxa_pure_virtual\0".utf8)
        let helperStrOff = UInt32(bootStr.count)
        if bootInheritedSlot {
            bootStr.append(contentsOf: "\(bootHelperSymName)\0".utf8)
        }
        let bootSymCount = bootInheritedSlot ? 2 : 1
        let bootSymSize = bootSymCount * 16
        let bootStrFileOff = bootSymFileOff + UInt64(bootSymSize)
        let bootTotalSize = Int(bootStrFileOff) + bootStr.count

        // Top header: segCount * LC_SEGMENT_64 (72) + LC_FILESET_ENTRY (32+32=64) + LC_SYMTAB (24)
        let segCount = includeExtraBootSegments ? 3 : 1
        let fsCmdSize = 32 + 32
        let bootCmdsSize = segCount * 72 + fsCmdSize + 24
        var bootKCData = Data(count: bootTotalSize)
        func bootLE32(_ off: Int, _ v: UInt32) {
            var le = v.littleEndian; withUnsafeBytes(of: &le) { bootKCData.replaceSubrange(off..<(off+4), with: $0) }
        }
        func bootLE64(_ off: Int, _ v: UInt64) {
            var le = v.littleEndian; withUnsafeBytes(of: &le) { bootKCData.replaceSubrange(off..<(off+8), with: $0) }
        }
        func bootStr16(_ off: Int, _ s: String) {
            var b = Array(s.utf8.prefix(16)); while b.count < 16 { b.append(0) }
            bootKCData.replaceSubrange(off..<(off+16), with: b)
        }
        bootLE32(0, 0xFEEDFACF); bootLE32(4, 0x01000007); bootLE32(8, 3); bootLE32(12, 12)
        bootLE32(16, UInt32(segCount + 2)); bootLE32(20, UInt32(bootCmdsSize))
        var cmdOff = 32
        if includeExtraBootSegments {
            // Unmapped zero-vmaddr placeholder segment + higher __TEXT + lowest non-zero __HIB
            bootLE32(cmdOff, 0x19); bootLE32(cmdOff + 4, 72); bootStr16(cmdOff + 8, "__PAGEZERO")
            bootLE64(cmdOff + 24, 0); bootLE64(cmdOff + 32, 0)
            bootLE64(cmdOff + 40, 0); bootLE64(cmdOff + 48, 0)
            cmdOff += 72

            bootLE32(cmdOff, 0x19); bootLE32(cmdOff + 4, 72); bootStr16(cmdOff + 8, "__TEXT")
            bootLE64(cmdOff + 24, bootBase + 0x100000); bootLE64(cmdOff + 32, 0x1000)
            bootLE64(cmdOff + 40, 0); bootLE64(cmdOff + 48, 0)
            cmdOff += 72

            bootLE32(cmdOff, 0x19); bootLE32(cmdOff + 4, 72); bootStr16(cmdOff + 8, "__HIB")
            bootLE64(cmdOff + 24, bootBase); bootLE64(cmdOff + 32, UInt64(bootTotalSize))
            bootLE64(cmdOff + 40, 0); bootLE64(cmdOff + 48, UInt64(bootTotalSize))
            cmdOff += 72
        } else {
            // LC_SEGMENT_64 __TEXT mapping entire bootKC at bootBase
            bootLE32(cmdOff, 0x19); bootLE32(cmdOff + 4, 72); bootStr16(cmdOff + 8, "__TEXT")
            bootLE64(cmdOff + 24, bootBase); bootLE64(cmdOff + 32, UInt64(bootTotalSize))
            bootLE64(cmdOff + 40, 0); bootLE64(cmdOff + 48, UInt64(bootTotalSize))
            cmdOff += 72
        }
        // LC_FILESET_ENTRY for com.apple.iokit.IOPCIFamily
        let bfsOff = cmdOff
        bootLE32(bfsOff, 0x80000035); bootLE32(bfsOff + 4, UInt32(fsCmdSize))
        bootLE64(bfsOff + 8, bootBase + iopciFileOff); bootLE64(bfsOff + 16, iopciFileOff)
        bootLE32(bfsOff + 24, 32)
        bootKCData.replaceSubrange((bfsOff + 32)..<(bfsOff + 32 + "com.apple.iokit.IOPCIFamily\0".utf8.count), with: "com.apple.iokit.IOPCIFamily\0".utf8)
        // LC_SYMTAB
        let bsOff = bfsOff + fsCmdSize
        bootLE32(bsOff, 0x2); bootLE32(bsOff + 4, 24)
        bootLE32(bsOff + 8, UInt32(bootSymFileOff)); bootLE32(bsOff + 12, UInt32(bootSymCount))
        bootLE32(bsOff + 16, UInt32(bootStrFileOff)); bootLE32(bsOff + 20, UInt32(bootStr.count))

        // Patch iopciData's __TEXT.__text fileoff relative to bootKC before embedding
        var adjustedIopci = iopciData
        let textFileOffInSlice = 0x1000
        var adjustedOffLE = UInt32(Int(iopciFileOff) + textFileOffInSlice).littleEndian
        withUnsafeBytes(of: &adjustedOffLE) { adjustedIopci.replaceSubrange((32 + 24 + 72 + 48)..<(32 + 24 + 72 + 52), with: $0) }
        bootKCData.replaceSubrange(Int(iopciFileOff)..<(Int(iopciFileOff) + adjustedIopci.count), with: adjustedIopci)

        bootLE32(Int(bootSymFileOff), pureStrOff)
        bootKCData[Int(bootSymFileOff) + 4] = 0x0F
        bootLE64(Int(bootSymFileOff) + 8, pureVirtualVA)
        if bootInheritedSlot {
            let sym1 = Int(bootSymFileOff) + 16
            bootLE32(sym1, helperStrOff)
            bootKCData[sym1 + 4] = 0x0F
            bootLE64(sym1 + 8, bootHelperVA)
        }
        bootKCData.replaceSubrange(Int(bootStrFileOff)..<(Int(bootStrFileOff) + bootStr.count), with: bootStr)

        let bootKCURL = kcDir.appendingPathComponent("BootKernelExtensions.kc")
        try bootKCData.write(to: bootKCURL)

        // Build SystemKC as MH_FILESET containing 13 classes with total 12*200 + lastClassSlots slots
        // SystemKC single segment __TEXT at vmBase = 0x100000
        let sysVMBase: UInt64 = 0x100000
        let dataStart = 0x4000
        var bodyData = Data()
        var symEntries: [(name: String, va: UInt64)] = []
        var fpClasses: [FPClassEntry] = []

        func currentVA() -> UInt64 { sysVMBase + UInt64(dataStart + bodyData.count) }
        let inheritedSymName = "__ZN11SharedBase3fooEv"
        let inheritedSymVA = currentVA()
        bodyData.append(contentsOf: [0xC3, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90])
        symEntries.append((inheritedSymName, inheritedSymVA))

        for i in 0..<13 {
            let parent = "GarnetBase\(i)"
            let leaf = "GarnetLeaf\(i)"
            let nslots = (i < 12) ? 200 : lastClassSlots
            let instSize = 128 + i * 16

            // Class name cstring
            let cstrVA = currentVA()
            bodyData.append(contentsOf: "\(parent)\0".utf8)
            while bodyData.count % 8 != 0 { bodyData.append(0) }

            // MetaClass::MetaClass() stub matching MachOKCParser.extractClassInstanceSize
            // 48 8D 35 <rel32 to cstrVA>; 31 D2; B9 <uint32 instSize>; C3
            let ctorVA = currentVA()
            let leaRel = Int32(Int64(cstrVA) - Int64(ctorVA + 7))
            bodyData.append(contentsOf: [0x48, 0x8D, 0x35])
            appendLE32(&bodyData, UInt32(bitPattern: leaRel))
            bodyData.append(contentsOf: [0x31, 0xD2, 0xB9])
            appendLE32(&bodyData, UInt32(instSize))
            bodyData.append(0xC3)
            while bodyData.count % 8 != 0 { bodyData.append(0) }
            symEntries.append(("__ZN\(MachOKCVerifier.mangleClass(parent))9MetaClassC2Ev", ctorVA))

            // Vtable: 16B header + nslots*8 + 8B sentinel + 8B next symbol marker
            let vtVA = currentVA()
            appendLE64(&bodyData, 0); appendLE64(&bodyData, 0)
            var overrides: [Int] = []
            var inherited: [FPInheritedBinding] = [FPInheritedBinding(slot: 2, syms: [inheritedSymName])]
            if bootInheritedSlot {
                inherited.append(FPInheritedBinding(slot: 3, syms: [bootHelperSymName]))
            }
            for slot in 0..<nslots {
                if slot == 2 {
                    // Inherited slot pointing to systemKC sym via lvl=1 chained fixup
                    let fixup = (UInt64(1) << 30) | (inheritedSymVA & 0x3FFFFFFF)
                    appendLE64(&bodyData, fixup)
                } else if bootInheritedSlot && slot == 3 {
                    // Inherited slot pointing to BootKC sym via lvl=0 chained fixup
                    let bootFixup = bootHelperOff & 0x3FFFFFFF
                    appendLE64(&bodyData, bootFixup)
                } else {
                    overrides.append(slot)
                    // Non-pure slot (any non-zero value that isn't pureVA)
                    let ownFixup = (UInt64(1) << 30) | (ctorVA & 0x3FFFFFFF)
                    appendLE64(&bodyData, ownFixup)
                }
            }
            let afterVtVA = currentVA()
            appendLE64(&bodyData, 0)
            symEntries.append(("__ZTV\(MachOKCVerifier.mangleClass(parent))", vtVA))
            symEntries.append(("__Z_after_\(i)", afterVtVA))

            fpClasses.append(FPClassEntry(
                leaf: leaf,
                parent: parent,
                instanceSize: instSize,
                nslots: nslots,
                overrideSlots: overrides,
                inheritedBindings: inherited
            ))
        }

        // Build LC_SYMTAB tables for SystemKC
        var sysStrTab = Data([0])
        var sysSymTab = Data()
        for (nm, va) in symEntries {
            let off = UInt32(sysStrTab.count)
            sysStrTab.append(contentsOf: "\(nm)\0".utf8)
            appendLE32(&sysSymTab, off)
            sysSymTab.append(0x0F)
            sysSymTab.append(1)
            sysSymTab.append(contentsOf: [0, 0])
            appendLE64(&sysSymTab, va)
        }
        let sysSymOff = dataStart + bodyData.count
        let sysStrOff = sysSymOff + sysSymTab.count
        let sysTotalSize = sysStrOff + sysStrTab.count
        let sysCmdsSize = 72 + 24

        var sysKCData = Data(count: sysTotalSize)
        func sysLE32(_ off: Int, _ v: UInt32) {
            var le = v.littleEndian; withUnsafeBytes(of: &le) { sysKCData.replaceSubrange(off..<(off+4), with: $0) }
        }
        func sysLE64(_ off: Int, _ v: UInt64) {
            var le = v.littleEndian; withUnsafeBytes(of: &le) { sysKCData.replaceSubrange(off..<(off+8), with: $0) }
        }
        func sysStr16(_ off: Int, _ s: String) {
            var b = Array(s.utf8.prefix(16)); while b.count < 16 { b.append(0) }
            sysKCData.replaceSubrange(off..<(off+16), with: b)
        }
        sysLE32(0, 0xFEEDFACF); sysLE32(4, 0x01000007); sysLE32(8, 3); sysLE32(12, 12)
        sysLE32(16, 2); sysLE32(20, UInt32(sysCmdsSize))
        sysLE32(32, 0x19); sysLE32(36, 72); sysStr16(40, "__TEXT")
        sysLE64(56, sysVMBase); sysLE64(64, UInt64(sysTotalSize))
        sysLE64(72, 0); sysLE64(80, UInt64(sysTotalSize))
        sysLE32(104, 0x2); sysLE32(108, 24)
        sysLE32(112, UInt32(sysSymOff)); sysLE32(116, UInt32(symEntries.count))
        sysLE32(120, UInt32(sysStrOff)); sysLE32(124, UInt32(sysStrTab.count))

        sysKCData.replaceSubrange(dataStart..<(dataStart + bodyData.count), with: bodyData)
        sysKCData.replaceSubrange(sysSymOff..<(sysSymOff + sysSymTab.count), with: sysSymTab)
        sysKCData.replaceSubrange(sysStrOff..<(sysStrOff + sysStrTab.count), with: sysStrTab)
        let sysKCURL = kcDir.appendingPathComponent("SystemKernelExtensions.kc")
        try sysKCData.write(to: sysKCURL)

        // Compute layout fingerprint and assemble full synthetic release payload
        let totalSlots = 12 * 200 + lastClassSlots
        let tempFP = LayoutFingerprint(
            schema: "garnet-layout-fingerprint-v1",
            arch: "x86_64",
            expectClasses: 13,
            expectSlots: totalSlots,
            layoutId: "",
            shortId: "",
            classes: fpClasses
        )
        let lid = try MachOKCVerifier.canonicalLayoutID(for: tempFP)
        let sid = String(lid.prefix(16))
        let fp = LayoutFingerprint(
            schema: "garnet-layout-fingerprint-v1",
            arch: "x86_64",
            expectClasses: 13,
            expectSlots: totalSlots,
            layoutId: lid,
            shortId: sid,
            classes: fpClasses
        )

        let payloadDir = root.appendingPathComponent("payload")
        try makeCompleteReleasePayload(at: payloadDir, fingerprint: fp)

        return SyntheticKCFixture(
            dir: kcDir, bootKC: bootKCURL, sysKC: sysKCURL,
            payloadDir: payloadDir, layoutId: lid, shortId: sid
        )
    }

    private static func makeCompleteReleasePayload(
        at payload: URL,
        fingerprint: LayoutFingerprint,
        includeRecoverEFI: Bool = true,
        trustAnchorSKID: String? = nil,
        includeAMFIAnchor: Bool = false,
        includeVADriver: Bool = false,
        version: String = "0.2.0"
    ) throws {
        let fm = FileManager.default
        try? fm.removeItem(at: payload)
        try fm.createDirectory(at: payload, withIntermediateDirectories: true)

        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        let fpData = try enc.encode(fingerprint)
        try fpData.write(to: payload.appendingPathComponent("layout-fingerprint.json"))

        let variantRel = "variants/\(fingerprint.shortId)/GarnetAccel.kext"
        let variantFP = "variants/\(fingerprint.shortId)/layout-fingerprint.json"
        let vDir = payload.appendingPathComponent("variants/\(fingerprint.shortId)")
        try fm.createDirectory(at: vDir, withIntermediateDirectories: true)
        try fpData.write(to: payload.appendingPathComponent(variantFP))

        let idx = VariantsIndex(
            schema: "garnet-accel-variants-v2",
            defaultVariant: fingerprint.layoutId,
            variants: [
                VariantIndexEntry(
                    layoutId: fingerprint.layoutId,
                    shortId: fingerprint.shortId,
                    metalAbi: 4,
                    accelBundleRelPath: variantRel,
                    fingerprintRelPath: variantFP,
                    verifiedBuilds: ["25G332"]
                )
            ]
        )
        try enc.encode(idx).write(to: payload.appendingPathComponent("variants/index.json"))

        func writeDummyBundle(at dir: URL, bid: String, exec: String, ver: String, extraDictXML: String = "") throws {
            try fm.createDirectory(at: dir.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
            let plist = """
            <?xml version="1.0" encoding="UTF-8"?>
            <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
            <plist version="1.0"><dict>
            <key>CFBundleIdentifier</key><string>\(bid)</string>
            <key>CFBundleExecutable</key><string>\(exec)</string>
            <key>CFBundleVersion</key><string>\(ver)</string>
            \(extraDictXML)
            </dict></plist>
            """
            try plist.write(to: dir.appendingPathComponent("Contents/Info.plist"), atomically: true, encoding: .utf8)
            try Data("dummy-macho-\(exec)".utf8).write(to: dir.appendingPathComponent("Contents/MacOS/\(exec)"))
        }

        let accelPersonalities = """
        <key>IOKitPersonalities</key><dict>
          <key>GarnetAccelerator</key><dict>
            <key>IOProviderClass</key><string>IOPCIDevice</string>
          </dict>
        </dict>
        """
        try writeDummyBundle(at: payload.appendingPathComponent("Garnet.kext"), bid: "org.garnet.driver", exec: "Garnet", ver: version)
        try writeDummyBundle(at: payload.appendingPathComponent("GarnetHDAU.kext"), bid: "org.garnet.hdau", exec: "GarnetHDAU", ver: version)
        try writeDummyBundle(at: vDir.appendingPathComponent("GarnetAccel.kext"), bid: "org.garnet.accel", exec: "GarnetAccel", ver: version, extraDictXML: accelPersonalities)
        try writeDummyBundle(at: payload.appendingPathComponent("optional/GarnetPCIBarCompat.kext"), bid: "org.garnet.pcibarcompat", exec: "GarnetPCIBarCompat", ver: "1.0.0")

        // Create real GarnetMetal.bundle.tar using system tar so SystemDiskInstaller extraction works
        let tmpBundleRoot = payload.appendingPathComponent(".metal-stage")
        try fm.createDirectory(at: tmpBundleRoot.appendingPathComponent("GarnetMetal.bundle/Contents/MacOS"), withIntermediateDirectories: true)
        try fm.createDirectory(at: tmpBundleRoot.appendingPathComponent("GarnetMetal.bundle/Contents/Resources"), withIntermediateDirectories: true)
        try Data("metal-info-\(version)".utf8).write(to: tmpBundleRoot.appendingPathComponent("GarnetMetal.bundle/Contents/Info.plist"))
        try Data("metal-bin-\(version)".utf8).write(to: tmpBundleRoot.appendingPathComponent("GarnetMetal.bundle/Contents/MacOS/GarnetMetal"))
        let tarRes = runSystemTar([
            "-cf", payload.appendingPathComponent("GarnetMetal.bundle.tar").path,
            "-C", tmpBundleRoot.path, "GarnetMetal.bundle"
        ])
        guard tarRes.exitCode == 0 else {
            throw NSError(domain: "GarnetTests", code: 1, userInfo: [NSLocalizedDescriptionKey: "tar build failed: \(tarRes.stderr)"])
        }
        try fm.removeItem(at: tmpBundleRoot)

        if includeRecoverEFI {
            try makeSyntheticPE32PlusEFI().write(to: payload.appendingPathComponent("optional/GarnetRecover.efi"))
        }
        if let skid = trustAnchorSKID {
            try writeDummyAnchorInjector(at: payload.appendingPathComponent("optional/GarnetAnchorInjector.kext"), skidHex: skid)
            if includeAMFIAnchor {
                try writeDummyBundle(at: payload.appendingPathComponent("optional/AMFIAnchor.kext"), bid: "org.b00t0x.AMFIAnchor", exec: "AMFIAnchor", ver: "0.1.0")
            }
        }
        var vaManifestLines = "VA_GVA_BUNDLED=0"
        if includeVADriver {
            let vaDir = payload.appendingPathComponent("optional/GarnetVADriver.bundle")
            try writeDummyBundle(at: vaDir, bid: "org.garnet.GarnetVADriver", exec: "GarnetVADriver", ver: version)
            try fm.createDirectory(at: vaDir.appendingPathComponent("Contents/Resources"), withIntermediateDirectories: true)
            let vaExeSha = try PayloadVerifier.sha256Hex(fileURL: vaDir.appendingPathComponent("Contents/MacOS/GarnetVADriver"))
            let vaInfoSha = try PayloadVerifier.sha256Hex(fileURL: vaDir.appendingPathComponent("Contents/Info.plist"))
            vaManifestLines = """
            VA_GVA_BUNDLED=1
            VA_GVA_BUNDLE_ID=org.garnet.GarnetVADriver
            VA_GVA_VERSION=\(version)
            VA_GVA_EXECUTABLE_SHA256=\(vaExeSha)
            VA_GVA_INFO_SHA256=\(vaInfoSha)
            """
        }

        try fm.createDirectory(at: payload.appendingPathComponent("optional/vulkan"), withIntermediateDirectories: true)
        try Data("{\"file_format_version\":\"1.0.1\",\"ICD\":{\"library_path\":\"/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib\",\"api_version\":\"1.4.305\",\"is_portability_driver\":false}}\n".utf8)
            .write(to: payload.appendingPathComponent("optional/vulkan/radeon_icd.x86_64.json"))
        try Data("radv-bin-\(version)".utf8).write(to: payload.appendingPathComponent("optional/vulkan/libvulkan_radeon.dylib"))
        try Data("#!/bin/bash\nexit 0\n".utf8).write(to: payload.appendingPathComponent("optional/vulkan/radv-app.sh"))
        try Data("AMD firmware redistribution license fixture\n".utf8).write(to: payload.appendingPathComponent("LICENSE.amdgpu"))
        try Data("# default denylist\nproc:DefaultBlockedApp\n".utf8).write(to: payload.appendingPathComponent("default-app-denylist.txt"))

        for rel in [
            "recover-uninstall.sh", "deploy-common.sh", "garnettest",
            "native-bundle-check", "mtlprobe-direct",
            "com.garnet.recovery.plist"
        ] {
            try Data("fixture-\(rel)-\(version)\n".utf8).write(to: payload.appendingPathComponent(rel))
        }

        let trustLines: String
        if let skid = trustAnchorSKID {
            trustLines = """
            TRUST_ANCHOR_ENABLED=1
            TRUST_ANCHOR_ID=org.garnet.code-signing
            TRUST_ANCHOR_SKID=\(skid)
            AMFIANCHOR_BUNDLED=\(includeAMFIAnchor ? "1" : "0")
            """
        } else {
            trustLines = """
            TRUST_ANCHOR_ENABLED=0
            AMFIANCHOR_BUNDLED=0
            """
        }

        let manifestText = """
        FORMAT=garnet-delivery-v1
        RELEASE_MODE=1
        TARGET_SILICON=navi44
        TARGET_PCI_IDS=1002:7590
        CHIPS=navi44
        DEFAULT_LAYOUT_ID=\(fingerprint.layoutId)
        AMD_FIRMWARE_LICENSE=LICENSE.amdgpu
        GARNET_BUNDLE_ID=org.garnet.driver
        GARNET_VERSION=\(version)
        ACCEL_BUNDLE_ID=org.garnet.accel
        ACCEL_VERSION=\(version)
        PCIBARCOMPAT_BUNDLE_ID=org.garnet.pcibarcompat
        PCIBARCOMPAT_VERSION=1.0.0
        \(trustLines)
        \(vaManifestLines)
        #
        # Payload files

        SHA256 content files (SHA256SUMS also covers MANIFEST.txt):
        """
        try manifestText.write(to: payload.appendingPathComponent("MANIFEST.txt"), atomically: true, encoding: .utf8)
        try regenerateSHA256SUMS(at: payload)
    }

    private static func regenerateSHA256SUMS(at payload: URL) throws {
        let fm = FileManager.default
        let resolvedRoot = payload.standardizedFileURL.resolvingSymlinksInPath()
        var relPaths: [String] = []
        if let e = fm.enumerator(atPath: resolvedRoot.path) {
            while let rel = e.nextObject() as? String {
                let u = resolvedRoot.appendingPathComponent(rel)
                var st = stat()
                if lstat(u.path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG && rel != "SHA256SUMS" {
                    relPaths.append(rel)
                }
            }
        }
        relPaths.sort()
        var lines: [String] = []
        for r in relPaths {
            let h = try PayloadVerifier.sha256Hex(fileURL: resolvedRoot.appendingPathComponent(r))
            lines.append("\(h)  ./\(r)")
        }
        try (lines.joined(separator: "\n") + "\n").write(to: resolvedRoot.appendingPathComponent("SHA256SUMS"), atomically: true, encoding: .utf8)
    }

    // MARK: - Mock Command Runner

    private final class MockCommandRunner: CommandRunning, @unchecked Sendable {
        var productVersion = "26.7.2"
        var buildVersion = "25G332"
        var arch = "x86_64"
        var cpuFeatures = "FPU VME DE PSE AVX1.0 FMA F16C MOVBE POPCNT OSXSAVE"
        var cpuLeaf7Features = "SMEP BMI1 AVX2 BMI2"
        var cpuExtFeatures = "SYSCALL XD LZCNT LM"
        var hwOptionalSysctl: [String: String] = [
            "hw.optional.avx1_0": "1",
            "hw.optional.avx2_0": "1",
            "hw.optional.bmi1": "1",
            "hw.optional.bmi2": "1",
            "hw.optional.fma": "1",
            "hw.optional.f16c": "1",
        ]
        var csrutilStatus = "System Integrity Protection status: unknown (Custom Configuration).\n\tKext Signing: disabled\n\tFilesystem Protections: disabled"
        var csrutilAuthRootStatus = "Authenticated Root status: enabled\n"
        var optionsIoreg = "\"csr-active-config\" = <03000000>\n\"boot-args\" = \"garnet=1\""
        var pciGPUsIoreg = """
        +-o PEG0@1  <class IOPCIDevice>
            "vendor-id" = <02100000>
            "device-id" = <90750000>
            "class-code" = <00000300>
            "model" = "AMD Radeon RX 9060 XT"
            "assigned-addresses" = <00000000 00000000 00000000 00000004 00000000>
        """
        var garnetDriverIoreg = "\"ReBAR,BAR0,CurrentMB\" = 16384\n\"Garnet,DisplayPrimaryStatus\" = \"enabled\"\n\"Garnet,BootState\" = \"ARMED\"\n\"Garnet,BootReason\" = \"ok\"\n\"Garnet,BootTimings\" = \"hold=45ms\"\n\"SMU,DriverIfVersion\" = 51\n\"SMU,MetricsLayoutVerified\" = Yes\n\"Garnet,GfxOff\" = \"armed\"\n\"Garnet,DalDmub\" = \"active\"\n\"Garnet,DalDmubFams2Ver\" = 65\n\"Garnet,SubVP\" = \"active\""
        var pciTreeIoreg = "+-o GFX0@0  <class IOPCIDevice, id 0x100000100>\n  +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>\n"
        var agdcIoreg = "+-o GarnetAGDC  <class AppleGraphicsDeviceControl, id 0x100000102>\n"
        var accelIoreg = "+-o GarnetAccelerator  <class GarnetAccelerator>\n  \"Garnet,DisplayActive\" = 1\n"
        var nativeClientIoreg = ""
        var driverUserClientIoreg = ""
        var psStdout: String?
        var psByPid: [String: String] = [:]
        var bootArgsSysctl = "amfi=0x80\n"
        var bundleCheckExit: Int32 = 0
        var kmutilLoadExit: Int32 = 0
        var selfcheckExit: Int32 = 0
        var selfcheckStdout = "PASS compute 12\nPASS quad 14\nPASS sysdraw 11\nPASS windowserver-lut 15\nTOTAL 52\n"
        var garnetTestMetricsStdout = "clocks  gfx 3200 MHz  soc 1200 MHz  mem 1250 MHz  fclk 1800 MHz\n"
        var pciCompatIoreg = "\"GarnetPCIBarCompat,MatchMode\" = \"exact-uuid\"\n\"GarnetPCIBarCompat,IOPCIFamilyUUID\" = \"227771C6-ADC2-30C7-8408-263F723CF81C\""
        var amfiAnchorIoreg = ""
        var kmutilLoaded = "org.garnet.driver\norg.garnet.hdau\norg.garnet.accel\norg.garnet.pcibarcompat\norg.garnet.smc"
        var foreignAuxKexts: [(bundleID: String, bundlePath: String)] = []
        var failKmutilCreate = false
        var onKmutilCreate: (() -> Void)?
        var omitBundleIDsInKmutilCreate: Set<String> = []
        var failChmodPathSuffix: String? = nil
        var failGarnetTest = false
        var nvramWatchdogValue: String?
        var nvramRecoverActionValue: String?
        var nvramRecoverEspStatusValue: String?
        var nvramDeleteNoop = false
        var nvramWriteFail = false
        var nvramWriteNoop = false
        var hdauIoreg = "+-o GarnetHDAU  <class GarnetHDAU>\n  {\n    \"Garnet,HDAUState\" = \"ready\"\n  }\n"
        var bootFbHoldIoreg = "+-o GarnetBootFramebufferHold  <class GarnetBootFramebufferHold>\n"
        var dmesgStdout = "Garnet: early boot msgbuf for /Users/alice/test\n"
        var unameAllStdout: String?
        var scutilValues: [String: String] = [:]
        var logUnified30mStdout: String?
        var logBootHistory24hStdout: String?
        var pmsetAssertionsStdout = "Assertion status system-wide:\n   PreventUserIdleDisplaySleep 0\n"
        var pmsetCustomStdout = "AC Power:\n sleep 10\n"
        var pmsetLogStdout = "2026-12-17 11:00:00 +0800 Wake  Wake from Deep Idle [CDNVA]\n"
        var pluginkitStdout = ""
        var pluginkitByIdStdout = ""
        var lsregisterExitCode: Int32 = 0
        var pluginkitAddExitCode: Int32 = 0
        var pluginkitUseExitCode: Int32 = 0
        var pluginkitStdoutAfterRegister: String?
        var pluginkitStdoutAfterUse: String?
        var sqliteElectionStdout = ""
        var sqliteLegacyElectionStdout = ""
        var sqliteElectionByPath: [String: String] = [:]
        var sqliteLegacyElectionByPath: [String: String] = [:]
        var sqliteExitCode: Int32 = 0
        var calls: [(exe: String, args: [String])] = []
        var recordedTimeouts: [(exe: String, args: [String], timeout: TimeInterval?)] = []
        var timeoutPredicate: ((String, [String]) -> Bool)? = nil

        func run(
            _ executable: String,
            arguments: [String],
            environment: [String: String]?,
            timeoutSeconds: TimeInterval?,
            maxOutputBytes: Int?
        ) -> CommandResult {
            recordedTimeouts.append((executable, arguments, timeoutSeconds))
            if let pred = timeoutPredicate, pred(executable, arguments) {
                calls.append((executable, arguments))
                let desc = timeoutSeconds.map { "\(Int($0.rounded(.up)))s" } ?? "0s"
                return CommandResult(
                    exitCode: 124,
                    stdout: "",
                    stderr: "command timed out after \(desc)",
                    timedOut: true
                )
            }
            return run(executable, arguments: arguments, environment: environment)
        }

        func run(_ executable: String, arguments: [String], environment: [String: String]?) -> CommandResult {
            calls.append((executable, arguments))
            if executable == "/usr/bin/tar" {
                return runSystemTar(arguments)
            }
            if executable == "/usr/sbin/chown" {
                return ProcessCommandRunner().run(executable, arguments: arguments, environment: environment)
            }
            if executable == "/bin/chmod" {
                if let suffix = failChmodPathSuffix, arguments.contains(where: { $0.hasSuffix(suffix) }) {
                    return CommandResult(exitCode: 1, stdout: "", stderr: "injected chmod failure for \(suffix)")
                }
                return CommandResult(exitCode: 0, stdout: "", stderr: "")
            }
            if executable == "/usr/bin/sw_vers" {
                if arguments == ["-productVersion"] { return CommandResult(exitCode: 0, stdout: productVersion, stderr: "") }
                if arguments == ["-buildVersion"] { return CommandResult(exitCode: 0, stdout: buildVersion, stderr: "") }
            }
            if executable == "/usr/sbin/nvram" {
                if arguments.first == "-d" {
                    if !nvramDeleteNoop {
                        let key = arguments.count > 1 ? arguments[1] : DiagnosticsManager.bootWatchdogNVRAMKey
                        if key == DiagnosticsManager.bootWatchdogNVRAMKey {
                            nvramWatchdogValue = nil
                        } else if key == DiagnosticsManager.recoverActionNVRAMKey {
                            nvramRecoverActionValue = nil
                        } else if key == DiagnosticsManager.recoverEspStatusNVRAMKey {
                            nvramRecoverEspStatusValue = nil
                        }
                    }
                    return CommandResult(exitCode: 0, stdout: "", stderr: "")
                }
                if let first = arguments.first, let eqIdx = first.firstIndex(of: "=") {
                    if nvramWriteFail {
                        return CommandResult(exitCode: 1, stdout: "", stderr: "nvram: write unsupported")
                    }
                    if !nvramWriteNoop {
                        let key = String(first[..<eqIdx])
                        let val = String(first[first.index(after: eqIdx)...])
                        if key == DiagnosticsManager.bootWatchdogNVRAMKey {
                            nvramWatchdogValue = val
                        } else if key == DiagnosticsManager.recoverActionNVRAMKey {
                            nvramRecoverActionValue = val
                        } else if key == DiagnosticsManager.recoverEspStatusNVRAMKey {
                            nvramRecoverEspStatusValue = val
                        }
                    }
                    return CommandResult(exitCode: 0, stdout: "", stderr: "")
                }
                if let key = arguments.first {
                    let value: String?
                    if key == DiagnosticsManager.bootWatchdogNVRAMKey {
                        value = nvramWatchdogValue
                    } else if key == DiagnosticsManager.recoverActionNVRAMKey {
                        value = nvramRecoverActionValue
                    } else if key == DiagnosticsManager.recoverEspStatusNVRAMKey {
                        value = nvramRecoverEspStatusValue
                    } else {
                        value = nil
                    }
                    if let value {
                        return CommandResult(
                            exitCode: 0,
                            stdout: "\(key)\t\(value)\n",
                            stderr: ""
                        )
                    }
                }
                return CommandResult(exitCode: 1, stdout: "", stderr: "nvram: Error getting variable")
            }
            if executable == "/usr/bin/uname" {
                if arguments == ["-a"], let out = unameAllStdout {
                    return CommandResult(exitCode: 0, stdout: out, stderr: "")
                }
                return CommandResult(exitCode: 0, stdout: arch, stderr: "")
            }
            if executable == "/usr/sbin/scutil" {
                if arguments.count == 2 && arguments[0] == "--get", let val = scutilValues[arguments[1]] {
                    return CommandResult(exitCode: 0, stdout: val + "\n", stderr: "")
                }
                return CommandResult(exitCode: 1, stdout: "", stderr: "scutil: not set")
            }
            if executable == "/usr/sbin/sysctl" {
                if arguments.contains("kern.bootargs") {
                    return CommandResult(exitCode: 0, stdout: bootArgsSysctl, stderr: "")
                }
                if arguments.contains("kern.osversion") {
                    return CommandResult(exitCode: 0, stdout: "25G332\n", stderr: "")
                }
                if arguments.contains("kern.boottime") {
                    return CommandResult(exitCode: 0, stdout: "{ sec = 1764000000, usec = 0 }\n", stderr: "")
                }
                if arguments.contains("machdep.cpu.leaf7_features") {
                    return CommandResult(exitCode: 0, stdout: cpuLeaf7Features, stderr: "")
                }
                if arguments.contains("machdep.cpu.extfeatures") {
                    return CommandResult(exitCode: 0, stdout: cpuExtFeatures, stderr: "")
                }
                if let key = arguments.last, key.hasPrefix("hw.optional.") {
                    if let val = hwOptionalSysctl[key] {
                        return CommandResult(exitCode: 0, stdout: val + "\n", stderr: "")
                    }
                    return CommandResult(exitCode: 1, stdout: "", stderr: "sysctl: unknown oid '\(key)'")
                }
                return CommandResult(exitCode: 0, stdout: cpuFeatures, stderr: "")
            }
            if executable == "/usr/bin/csrutil" {
                if arguments == ["authenticated-root", "status"] {
                    return CommandResult(exitCode: 0, stdout: csrutilAuthRootStatus, stderr: "")
                }
                return CommandResult(exitCode: 0, stdout: csrutilStatus, stderr: "")
            }
            if executable == "/usr/sbin/ioreg" {
                if arguments.contains("options") { return CommandResult(exitCode: 0, stdout: optionsIoreg, stderr: "") }
                if arguments.contains("IOPCIDevice") {
                    return CommandResult(exitCode: 0, stdout: arguments.contains("-l") ? pciGPUsIoreg : pciTreeIoreg, stderr: "")
                }
                if arguments.contains("GarnetDriver") { return CommandResult(exitCode: 0, stdout: garnetDriverIoreg, stderr: "") }
                if arguments.contains("GarnetPCIBarCompat") { return CommandResult(exitCode: 0, stdout: pciCompatIoreg, stderr: "") }
                if arguments.contains("GarnetAGDC") { return CommandResult(exitCode: 0, stdout: agdcIoreg, stderr: "") }
                if arguments.contains("GarnetAccelerator") { return CommandResult(exitCode: 0, stdout: accelIoreg, stderr: "") }
                if arguments.contains("IOAccelGarnetNativeClient") { return CommandResult(exitCode: 0, stdout: nativeClientIoreg, stderr: "") }
                if arguments.contains("GarnetUserClient") { return CommandResult(exitCode: 0, stdout: driverUserClientIoreg, stderr: "") }
                if arguments.contains("AMDGarnetPrimaryFramebuffer") { return CommandResult(exitCode: 0, stdout: "+-o AMDGarnetPrimaryFramebuffer\n", stderr: "") }
                if arguments.contains("GarnetHDAU") { return CommandResult(exitCode: 0, stdout: hdauIoreg, stderr: "") }
                if arguments.contains("GarnetBootFramebufferHold") { return CommandResult(exitCode: 0, stdout: bootFbHoldIoreg, stderr: "") }
                if arguments.contains("AMFIAnchor") { return CommandResult(exitCode: 0, stdout: amfiAnchorIoreg, stderr: "") }
            }
            if executable == "/sbin/dmesg" {
                return CommandResult(exitCode: 0, stdout: dmesgStdout, stderr: "")
            }
            if executable.hasSuffix("native-bundle-check") {
                return CommandResult(exitCode: bundleCheckExit, stdout: bundleCheckExit == 0 ? "ok\n" : "", stderr: bundleCheckExit == 0 ? "" : "bundle check failed")
            }
            if executable.hasSuffix("mtlprobe-direct") {
                return CommandResult(exitCode: selfcheckExit, stdout: selfcheckStdout, stderr: selfcheckExit == 0 ? "" : "selfcheck failed")
            }
            if executable == "/bin/launchctl" {
                return CommandResult(exitCode: 0, stdout: "system/com.garnet.native-translate = {\n\tstate = running\n}\n", stderr: "")
            }
            if executable == "/usr/sbin/system_profiler" {
                return CommandResult(exitCode: 0, stdout: "Graphics/Displays:\n  AMD Radeon RX 9060 XT:\n    Metal Support: Metal 3\n    Hardware UUID: 11111111-2222-3333-4444-555555555555\n", stderr: "")
            }
            if executable == "/bin/ps" {
                if let pIdx = arguments.firstIndex(of: "-p"), pIdx + 1 < arguments.count {
                    let pidKey = arguments[pIdx + 1]
                    if let comm = psByPid[pidKey] {
                        return CommandResult(exitCode: 0, stdout: comm + "\n", stderr: "")
                    }
                    return CommandResult(exitCode: 1, stdout: "", stderr: "")
                }
                if let psStdout {
                    return CommandResult(exitCode: 0, stdout: psStdout, stderr: "")
                }
                if arguments.contains("pid=,comm=") {
                    return CommandResult(
                        exitCode: 0,
                        stdout: "  123 /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer\n  456 /usr/sbin/unrelated\n",
                        stderr: ""
                    )
                }
                return CommandResult(
                    exitCode: 0,
                    stdout: "  PID  PPID  %CPU %MEM      ETIME COMM\n  123     1   2.5  1.2      01:00 /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer\n  456     1   0.0  0.1      01:00 /usr/sbin/unrelated\n",
                    stderr: ""
                )
            }
            if arguments == ["video-smoke"] { return CommandResult(exitCode: 0, stdout: "PASS encode 30 frames\nPASS decode 30 frames\n", stderr: "") }
            if executable.hasSuffix("garnettest") {
                if failGarnetTest { return CommandResult(exitCode: 1, stdout: "", stderr: "mock fail") }
                if arguments.contains("vramstat") { return CommandResult(exitCode: 0, stdout: "vram=16384MB used=512MB", stderr: "") }
                if arguments == ["metrics"] { return CommandResult(exitCode: 0, stdout: garnetTestMetricsStdout, stderr: "") }
                if arguments == ["info"] { return CommandResult(exitCode: 0, stdout: "gc=12.0.0\n", stderr: "") }
                if arguments == ["log"] { return CommandResult(exitCode: 0, stdout: "ring ok\n", stderr: "") }
                if arguments == ["counters"] { return CommandResult(exitCode: 0, stdout: "submits=42\n", stderr: "") }
                if arguments == ["accel", "pipestat"] { return CommandResult(exitCode: 0, stdout: "agdc=PUBLISHED\n", stderr: "") }
                if arguments == ["accel", "vcnctl", "status"] { return CommandResult(exitCode: 0, stdout: "vcnctl status: prefix=0 workload=1 vt=1\n", stderr: "") }
                return CommandResult(exitCode: 0, stdout: "ok\n", stderr: "")
            }
            if executable == "/usr/bin/kmutil" {
                if arguments.first == "load" {
                    return CommandResult(exitCode: kmutilLoadExit, stdout: "", stderr: kmutilLoadExit == 0 ? "" : "mock kmutil load failed")
                }
                if arguments.first == "showloaded" {
                    return CommandResult(exitCode: 0, stdout: kmutilLoaded, stderr: "")
                }
                if arguments.first == "create" {
                    onKmutilCreate?()
                    if failKmutilCreate {
                        return CommandResult(exitCode: 1, stdout: "", stderr: "injected kmutil create error")
                    }
                    if let aIdx = arguments.firstIndex(of: "-A"), aIdx + 1 < arguments.count {
                        let outPath = arguments[aIdx + 1]
                        var pListEntries: [String] = []
                        for (idx, arg) in arguments.enumerated() where arg == "-p" && idx + 1 < arguments.count {
                            let kPath = arguments[idx + 1]
                            let bid: String
                            if kPath.hasSuffix("/Garnet.kext") { bid = "org.garnet.driver" }
                            else if kPath.hasSuffix("/GarnetHDAU.kext") { bid = "org.garnet.hdau" }
                            else if kPath.hasSuffix("/GarnetAccel.kext") { bid = "org.garnet.accel" }
                            else if let fk = foreignAuxKexts.first(where: { kPath.hasSuffix($0.bundlePath) }) { bid = fk.bundleID }
                            else { bid = "org.unknown.\(idx)" }
                            if omitBundleIDsInKmutilCreate.contains(bid) { continue }
                            pListEntries.append("<dict><key>CFBundleIdentifier</key><string>\(bid)</string><key>_PrelinkBundlePath</key><string>\(kPath)</string></dict>")
                        }
                        let xml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><plist version=\"1.0\"><dict><key>_PrelinkInfoDictionary</key><array>\(pListEntries.joined())</array></dict></plist>\n"
                        try? xml.write(toFile: outPath, atomically: true, encoding: .utf8)
                    }
                    return CommandResult(exitCode: 0, stdout: "", stderr: "")
                }
                if arguments.first == "inspect" {
                    if let aIdx = arguments.firstIndex(of: "-A"), aIdx + 1 < arguments.count {
                        let kcPath = arguments[aIdx + 1]
                        if let raw = try? String(contentsOfFile: kcPath, encoding: .utf8), raw.contains("_PrelinkInfoDictionary") {
                            return CommandResult(exitCode: 0, stdout: "No variant specified\n" + raw, stderr: "")
                        }
                        let entries = foreignAuxKexts.map {
                            "<dict><key>CFBundleIdentifier</key><string>\($0.bundleID)</string><key>_PrelinkBundlePath</key><string>\($0.bundlePath)</string></dict>"
                        }.joined()
                        let xml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><plist version=\"1.0\"><dict><key>_PrelinkInfoDictionary</key><array>\(entries)</array></dict></plist>\n"
                        return CommandResult(exitCode: 0, stdout: xml, stderr: "")
                    }
                }
            }
            if executable == "/usr/bin/log" {
                if arguments.contains("24h"), let hist = logBootHistory24hStdout {
                    return CommandResult(exitCode: 0, stdout: hist, stderr: "")
                }
                if arguments.contains("30m"), let unified = logUnified30mStdout {
                    return CommandResult(exitCode: 0, stdout: unified, stderr: "")
                }
                return CommandResult(exitCode: 0, stdout: "2026-11-23 Garnet: init ok for /Users/\(NSUserName())\n", stderr: "")
            }
            if executable == "/usr/bin/pmset" {
                if arguments == ["-g", "assertions"] {
                    return CommandResult(exitCode: 0, stdout: pmsetAssertionsStdout, stderr: "")
                }
                if arguments == ["-g", "custom"] {
                    return CommandResult(exitCode: 0, stdout: pmsetCustomStdout, stderr: "")
                }
                if arguments == ["-g", "log"] {
                    return CommandResult(exitCode: 0, stdout: pmsetLogStdout, stderr: "")
                }
                return CommandResult(exitCode: 0, stdout: "", stderr: "")
            }
            if executable == GarnetPaths.lsregisterPath {
                if lsregisterExitCode == 0, let after = pluginkitStdoutAfterRegister {
                    pluginkitStdout = after
                }
                return CommandResult(exitCode: lsregisterExitCode, stdout: "", stderr: "")
            }
            if executable == "/usr/bin/pluginkit" {
                if arguments.first == "-a" {
                    if pluginkitAddExitCode == 0, let after = pluginkitStdoutAfterRegister {
                        pluginkitStdout = after
                    }
                    return CommandResult(exitCode: pluginkitAddExitCode, stdout: "", stderr: "")
                }
                if arguments.first == "-e" {
                    if pluginkitUseExitCode == 0, let after = pluginkitStdoutAfterUse {
                        pluginkitStdout = after
                    }
                    return CommandResult(exitCode: pluginkitUseExitCode, stdout: "", stderr: "")
                }
                let out = arguments.contains("-i") ? pluginkitByIdStdout : pluginkitStdout
                return CommandResult(exitCode: 0, stdout: out, stderr: "")
            }
            if executable == "/usr/bin/sqlite3" {
                guard arguments.count >= 3, arguments[0] == "-readonly" else {
                    return CommandResult(exitCode: 2, stdout: "", stderr: "sqlite3 must be invoked with -readonly")
                }
                let dbPath = arguments[1]
                let sql = arguments[2]
                if sqliteExitCode != 0 {
                    return CommandResult(exitCode: sqliteExitCode, stdout: "", stderr: "mock sqlite3 error")
                }
                if sql.contains("FROM LegacyElection") {
                    let out = sqliteLegacyElectionByPath[dbPath] ?? sqliteLegacyElectionStdout
                    return CommandResult(exitCode: 0, stdout: out, stderr: "")
                }
                if sql.contains("FROM Election") {
                    let out = sqliteElectionByPath[dbPath] ?? sqliteElectionStdout
                    return CommandResult(exitCode: 0, stdout: out, stderr: "")
                }
                return CommandResult(exitCode: 0, stdout: "", stderr: "")
            }
            return CommandResult(exitCode: 0, stdout: "", stderr: "")
        }
    }

    // MARK: - OpenCore Config Plist Helper

    private static func makeOCPlist(
        exts: [(path: String, enabled: Bool)] = [
            ("Lilu.kext", true),
            ("VirtualSMC.kext", true),
            ("GarnetPCIBarCompat.kext", true)
        ],
        codelessKexts: Set<String> = ["GarnetAnchorInjector.kext"],
        tools: [[String: Any]] = [],
        resizeApple: Int = -1,
        resizeUefi: Int = -1,
        increasePciBar: Bool = false,
        uefiResolution: String? = "Max",
        secureBoot: String = "Disabled",
        csrHex: String? = "03080000",
        bootArgs: String = "-v keepsyms=1 amfi=0x80",
        deleteKeys: [String] = ["csr-active-config", "boot-args"]
    ) -> [String: Any] {
        let kEntries: [[String: Any]] = exts.map { item in
            let base = (item.path as NSString).lastPathComponent
            let stem = (base as NSString).deletingPathExtension
            let execPath = codelessKexts.contains(base) ? "" : "Contents/MacOS/\(stem)"
            return [
                "BundlePath": item.path,
                "Enabled": item.enabled,
                "ExecutablePath": execPath,
                "PlistPath": "Contents/Info.plist"
            ]
        }
        var nvramAddDict: [String: Any] = ["boot-args": bootArgs]
        if let ch = csrHex {
            nvramAddDict["csr-active-config"] = hexToData(ch)
        }
        var miscDict: [String: Any] = ["Security": ["SecureBootModel": secureBoot]]
        if !tools.isEmpty {
            miscDict["Tools"] = tools
        }
        var uefiDict: [String: Any] = ["Quirks": ["ResizeGpuBars": resizeUefi]]
        if let uefiResolution {
            uefiDict["Output"] = ["Resolution": uefiResolution]
        }
        return [
            "Kernel": [
                "Add": kEntries,
                "Quirks": ["IncreasePciBarSize": increasePciBar]
            ],
            "Booter": ["Quirks": ["ResizeAppleGpuBars": resizeApple]],
            "UEFI": uefiDict,
            "Misc": miscDict,
            "NVRAM": [
                "Add": [OpenCoreValidator.nvramBootGUID: nvramAddDict],
                "Delete": [OpenCoreValidator.nvramBootGUID: deleteKeys]
            ]
        ]
    }

    private static func writePlist(_ dict: [String: Any], to url: URL) throws {
        let d = try PropertyListSerialization.data(fromPropertyList: dict, format: .xml, options: 0)
        try d.write(to: url)
    }

    // MARK: - Test Groups

    static func runPCIBarCompatTests() {
        let verifiedRecord = PCIBarCompatCheck.verifiedIOPCIFamilyUUIDs[0]
        let unknownUUID: [UInt8] = [0xAA, 0xBB, 0xCC, 0xDD, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0x00, 0xAB, 0xCD]
        check("PCIBar verifiedIOPCIFamilyUUIDs lookup matches known build and rejects unknown UUID",
              !PCIBarCompatCheck.verifiedIOPCIFamilyUUIDs.isEmpty
              && PCIBarCompatCheck.verifiedIOPCIFamilyRecord(forUUID: verifiedRecord.uuid)?.iopciVersion == "726.100.6"
              && PCIBarCompatCheck.verifiedIOPCIFamilyRecord(forUUID: verifiedRecord.uuid)?.entryHdrOffset == 0x3712E
              && PCIBarCompatCheck.verifiedIOPCIFamilyRecord(forUUID: unknownUUID) == nil)

        let exact = makeIOPCIMachO(uuid: verifiedRecord.uuid) { body, rel in
            populateValidIOPCIFunc(bytes: &body, textRel: rel, entryHdrOff: 0x3712E)
        }
        let r1 = PCIBarCompatCheck.inspectMachOBytes(exact)
        check("PCIBar exact-uuid passes", r1.compatible && r1.mode == .exactUUID && r1.entryHdrOffsetHex == "0x3712e")

        // Different UUID & shifted prologue (+0x1000) -> structural pass
        let otherUUID: [UInt8] = [0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x01]
        let shifted = makeIOPCIMachO(uuid: otherUUID) { body, rel in
            populateValidIOPCIFunc(bytes: &body, textRel: rel, entryHdrOff: 0x3812E)
        }
        let r2 = PCIBarCompatCheck.inspectMachOBytes(shifted)
        check("PCIBar structural shifted passes", r2.compatible && r2.mode == .structural && r2.entryHdrOffsetHex == "0x3812e")

        // Negative 1: all-zero UUID
        let zeroUUID = makeIOPCIMachO(uuid: [UInt8](repeating: 0, count: 16)) { body, rel in
            populateValidIOPCIFunc(bytes: &body, textRel: rel, entryHdrOff: 0x3712E)
        }
        check("PCIBar all-zero UUID rejected", !PCIBarCompatCheck.inspectMachOBytes(zeroUUID).compatible)

        // Negative 2: corrupted struct anchor byte in structural mode
        let badAnchor = makeIOPCIMachO(uuid: otherUUID) { body, rel in
            populateValidIOPCIFunc(bytes: &body, textRel: rel, entryHdrOff: 0x3812E)
            body[(0x3812E - rel) + 0xBF] ^= 0xFF
        }
        let r3 = PCIBarCompatCheck.inspectMachOBytes(badAnchor)
        check("PCIBar bad struct anchor rejected", !r3.compatible && r3.status == "struct-layout-mismatch")

        // Negative 3: duplicate prologue pattern
        let dupPrologue = makeIOPCIMachO(uuid: otherUUID) { body, rel in
            populateValidIOPCIFunc(bytes: &body, textRel: rel, entryHdrOff: 0x3812E)
            for k in 0..<28 { body[0x100 + k] = body[(0x3812E - rel) + k] }
        }
        let r4 = PCIBarCompatCheck.inspectMachOBytes(dupPrologue)
        check("PCIBar duplicate prologue rejected", !r4.compatible && r4.status == "pattern-duplicate")
    }

    static func runMachOAndPreflightTests(tempRoot: URL) throws {
        let iopci = makeIOPCIMachO(uuid: PCIBarCompatCheck.verifiedIOPCIFamilyUUIDs[0].uuid) { body, rel in
            populateValidIOPCIFunc(bytes: &body, textRel: rel, entryHdrOff: 0x3712E)
        }
        let fix = try buildSyntheticKCsAndPayload(root: tempRoot, iopciData: iopci)

        // Synthetic KC match
        let match = try MachOKCVerifier.matchVariant(variantsDirPayload: fix.payloadDir, bootKCPath: fix.bootKC.path, systemKCPath: fix.sysKC.path)
        check("MachOKC synthetic match", match.matched && match.matchedLayoutId == fix.layoutId && match.observations.count == 13)

        // Tamper fingerprint layoutId -> fails
        let tamperDir = tempRoot.appendingPathComponent("tamper-fp")
        try FileManager.default.copyItem(at: fix.payloadDir, to: tamperDir)
        let fpURL = tamperDir.appendingPathComponent("variants/\(fix.shortId)/layout-fingerprint.json")
        var fpText = try String(contentsOf: fpURL, encoding: .utf8)
        fpText = fpText.replacingOccurrences(of: "\"instanceSize\" : 128", with: "\"instanceSize\" : 136")
        try fpText.write(to: fpURL, atomically: true, encoding: .utf8)
        let mismatch = try MachOKCVerifier.matchVariant(variantsDirPayload: tamperDir, bootKCPath: fix.bootKC.path, systemKCPath: fix.sysKC.path)
        check("MachOKC tampered fingerprint rejected", !mismatch.matched)

        // Non-2720 slot count (2744 slots) + non-default BootKC segment base with zero-vmaddr placeholder
        let altRoot = tempRoot.appendingPathComponent("alt-26x-layout")
        let altBase: UInt64 = 0xFFFFFF8000300000
        let altFix = try buildSyntheticKCsAndPayload(
            root: altRoot,
            iopciData: iopci,
            bootBase: altBase,
            includeExtraBootSegments: true,
            lastClassSlots: 344,
            bootInheritedSlot: true
        )
        let altBootImage = try StreamingKCImage(path: altFix.bootKC.path)
        check("StreamingKCImage derives lowest non-zero segment vmaddr as BootKC base",
              altBootImage.chainedFixupBase == altBase)
        let decodedBoot = MachOKCVerifier.decodeChainedFixup(0x2100, bootKernelBase: altBase)
        check("MachOKC decodeChainedFixup uses custom BootKC base",
              decodedBoot.level == 0 && decodedBoot.va == altBase + 0x2100)
        let altMatch = try MachOKCVerifier.matchVariant(
            variantsDirPayload: altFix.payloadDir,
            bootKCPath: altFix.bootKC.path,
            systemKCPath: altFix.sysKC.path
        )
        check("MachOKC matches non-2720 variant with shifted BootKC base",
              altMatch.matched && altMatch.matchedLayoutId == altFix.layoutId
              && altMatch.observations.count == 13
              && altMatch.summary.contains("(13 classes / 2744 slots)"),
              detail: altMatch.summary)

        // Matching shifted-BootKC SystemKC against default-base BootKC must fail (lvl=0 fixup resolves to wrong VA)
        let wrongBaseMatch = try MachOKCVerifier.matchVariant(
            variantsDirPayload: altFix.payloadDir,
            bootKCPath: fix.bootKC.path,
            systemKCPath: altFix.sysKC.path
        )
        check("MachOKC rejects mismatched BootKC base for lvl=0 fixup", !wrongBaseMatch.matched)

        // Self-inconsistent expectSlots (sum(nslots) != expectSlots, even with valid layoutId hash) must be rejected
        let badSumDir = tempRoot.appendingPathComponent("bad-slot-sum")
        let altFPData = try Data(contentsOf: altFix.payloadDir.appendingPathComponent("layout-fingerprint.json"))
        let altFP = try JSONDecoder().decode(LayoutFingerprint.self, from: altFPData)
        let badSumTemp = LayoutFingerprint(
            schema: altFP.schema,
            arch: altFP.arch,
            expectClasses: altFP.expectClasses,
            expectSlots: altFP.expectSlots + 1,
            layoutId: "",
            shortId: "",
            classes: altFP.classes
        )
        let badSumLid = try MachOKCVerifier.canonicalLayoutID(for: badSumTemp)
        let badSumFP = LayoutFingerprint(
            schema: altFP.schema,
            arch: altFP.arch,
            expectClasses: altFP.expectClasses,
            expectSlots: altFP.expectSlots + 1,
            layoutId: badSumLid,
            shortId: String(badSumLid.prefix(16)),
            classes: altFP.classes
        )
        try makeCompleteReleasePayload(at: badSumDir, fingerprint: badSumFP)
        let badSumMatch = try MachOKCVerifier.matchVariant(
            variantsDirPayload: badSumDir,
            bootKCPath: altFix.bootKC.path,
            systemKCPath: altFix.sysKC.path
        )
        check("MachOKC rejects expectSlots != sum(nslots)", !badSumMatch.matched)

        // Preflight ready
        let mock = MockCommandRunner()
        let env = HostEnvironment(sysRoot: tempRoot, bootKCPath: "/kcs/BootKernelExtensions.kc", systemKCPath: "/kcs/SystemKernelExtensions.kc", runner: mock, effectiveUID: 0)
        // Copy synthetic kcs under tempRoot/kcs already in fix.dir! Notice fix.dir IS tempRoot/kcs!
        let readyRep = PreflightChecker.run(env: env, payloadURL: fix.payloadDir)
        check("Preflight ready Navi 44", readyRep.overallStatus == .ready && readyRep.canInstall && readyRep.barRecommendation == .fullBar)
        check("Preflight includes explicit macOS Software Update warning",
              readyRep.macOSUpdateWarning.contains("Software Update")
              && readyRep.macOSUpdateWarning.contains("garnet=0")
              && readyRep.macOSUpdateWarning.contains("IOPCIFamily"))

        // Preflight SIP required
        mock.csrutilStatus = "System Integrity Protection status: enabled."
        mock.optionsIoreg = "\"csr-active-config\" = <00000000>\n\"boot-args\" = \"garnet=1\""
        let sipRep = PreflightChecker.run(env: env, payloadURL: fix.payloadDir)
        check("Preflight sipSetupRequired", sipRep.overallStatus == .sipSetupRequired && !sipRep.canInstall)
        mock.csrutilStatus = "System Integrity Protection status: unknown (Custom Configuration).\n\tKext Signing: disabled\n\tFilesystem Protections: disabled"
        mock.optionsIoreg = "\"csr-active-config\" = <03080000>\n\"boot-args\" = \"garnet=1\""

        // Blocked: Navi 48 (1002:7550)
        mock.pciGPUsIoreg = "\"vendor-id\" = <02100000>\n\"device-id\" = <50750000>\n\"class-code\" = <00000300>\n\"model\" = \"Radeon RX 9070 XT\""
        check("Preflight blocks Navi 48", PreflightChecker.run(env: env, payloadURL: fix.payloadDir).overallStatus == .blocked)
        mock.pciGPUsIoreg = """
        +-o PEG0@1  <class IOPCIDevice>
            "vendor-id" = <02100000>
            "device-id" = <90750000>
            "class-code" = <00000300>
            "model" = <"AMD Radeon RX 9060 XT">
        """
        check("SystemEnv decodes quoted OSData model", env.readPCIGPUs().first?.model == "AMD Radeon RX 9060 XT")
        mock.pciGPUsIoreg = """
        +-o PEG0@1  <class IOPCIDevice>
            "vendor-id" = <02100000>
            "device-id" = <90750000>
            "class-code" = <00000300>
            "model" = <414d4420 52616465 6f6e2052 58203930 36302058 5400>
        """
        check("SystemEnv decodes hex OSData model", env.readPCIGPUs().first?.model == "AMD Radeon RX 9060 XT")

        // macOS 14.x blocked; macOS 15.x accepted alongside 26.x
        mock.productVersion = "14.7.1"
        check("Preflight blocks macOS 14", PreflightChecker.run(env: env, payloadURL: fix.payloadDir).overallStatus == .blocked)
        mock.productVersion = "15.7.1"
        check("Preflight accepts macOS 15", PreflightChecker.run(env: env, payloadURL: fix.payloadDir).checks.first(where: { $0.name == "macOS Version" })?.passed == true)
        mock.productVersion = "26.8.0"

        mock.arch = "arm64"
        check("Preflight blocks arm64", PreflightChecker.run(env: env, payloadURL: fix.payloadDir).overallStatus == .blocked)
        mock.arch = "x86_64"

        mock.cpuFeatures = "FPU VME VMM AVX1.0 FMA F16C MOVBE POPCNT OSXSAVE"
        check("Preflight blocks VM", PreflightChecker.run(env: env, payloadURL: fix.payloadDir).overallStatus == .blocked)
        mock.cpuFeatures = "FPU VME DE PSE AVX1.0 FMA F16C MOVBE POPCNT OSXSAVE"

        // Blocked: missing x86_64_v3 CPU features (AVX2, OSXSAVE, LZCNT, hw.optional mismatch)
        mock.calls.removeAll()
        mock.cpuLeaf7Features = "SMEP BMI1 BMI2"
        let noAvx2Rep = PreflightChecker.run(env: env, payloadURL: fix.payloadDir)
        check("Preflight blocks CPU missing AVX2",
              noAvx2Rep.overallStatus == .blocked
              && noAvx2Rep.checks.contains(where: { $0.name == "CPU Instruction Set (x86_64_v3)" && !$0.passed && $0.detail.contains("AVX2") }))
        mock.cpuLeaf7Features = "SMEP BMI1 AVX2 BMI2"

        mock.cpuFeatures = "FPU VME DE PSE AVX1.0 FMA F16C MOVBE POPCNT"
        let noOsxsaveRep = PreflightChecker.run(env: env, payloadURL: fix.payloadDir)
        check("Preflight blocks CPU missing OSXSAVE",
              noOsxsaveRep.overallStatus == .blocked
              && noOsxsaveRep.checks.contains(where: { $0.name == "CPU Instruction Set (x86_64_v3)" && !$0.passed && $0.detail.contains("OSXSAVE") }))
        mock.cpuFeatures = "FPU VME DE PSE AVX1.0 FMA F16C MOVBE POPCNT OSXSAVE"

        mock.cpuExtFeatures = "SYSCALL XD LM"
        let noLzcntRep = PreflightChecker.run(env: env, payloadURL: fix.payloadDir)
        check("Preflight blocks CPU missing LZCNT",
              noLzcntRep.overallStatus == .blocked
              && noLzcntRep.checks.contains(where: { $0.name == "CPU Instruction Set (x86_64_v3)" && !$0.passed && $0.detail.contains("LZCNT") }))
        mock.cpuExtFeatures = "SYSCALL XD LZCNT LM"

        mock.hwOptionalSysctl["hw.optional.avx2_0"] = "0"
        let badHwOptRep = PreflightChecker.run(env: env, payloadURL: fix.payloadDir)
        check("Preflight blocks CPU when hw.optional.avx2_0 == 0",
              badHwOptRep.overallStatus == .blocked
              && badHwOptRep.checks.contains(where: { $0.name == "CPU Instruction Set (x86_64_v3)" && !$0.passed && $0.detail.contains("hw.optional.avx2_0=0") }))
        mock.hwOptionalSysctl["hw.optional.avx2_0"] = "1"

        let queriedBogusSysctl = mock.calls.contains(where: { call in
            call.exe == "/usr/sbin/sysctl" && call.args.contains(where: {
                $0 == "hw.optional.lzcnt" || $0 == "hw.optional.movbe" || $0 == "hw.optional.popcnt"
            })
        })
        check("Preflight never queries nonexistent hw.optional.{lzcnt,movbe,popcnt}", !queriedBogusSysctl)

        // Small-BAR fallback when GarnetPCIBarCompat,RefusedBridgeCount > 0 (and not when 0 or legacy dead string)
        mock.pciCompatIoreg = "\"GarnetPCIBarCompat,MatchMode\" = \"exact-uuid\"\n\"GarnetPCIBarCompat,RefusedBridgeCount\" = 0"
        let fullRecZero = PreflightChecker.run(env: env, payloadURL: fix.payloadDir)
        check("Preflight keeps full-bar when RefusedBridgeCount == 0", fullRecZero.barRecommendation == .fullBar)

        mock.pciCompatIoreg = "\"PFM64Insufficient\" = Yes"
        let fullRecDead = PreflightChecker.run(env: env, payloadURL: fix.payloadDir)
        check("Preflight ignores dead PFM64Insufficient string", fullRecDead.barRecommendation == .fullBar)

        mock.pciCompatIoreg = "\"GarnetPCIBarCompat,MatchMode\" = \"exact-uuid\"\n\"GarnetPCIBarCompat,RefusedBridgeCount\" = 2"
        let smallRec = PreflightChecker.run(env: env, payloadURL: fix.payloadDir)
        check("Preflight recommends 256M fallback when RefusedBridgeCount > 0",
              smallRec.barRecommendation == .small256M && smallRec.barReason.contains("RefusedBridgeCount = 2"))
        mock.pciCompatIoreg = "\"GarnetPCIBarCompat,MatchMode\" = \"exact-uuid\""

        // PayloadVerifier + SystemDiskInstaller GarnetVADriver.bundle packaging, staging, mode hardening & uninstall
        let vaFM = FileManager.default
        let vaRoot = tempRoot.appendingPathComponent("vadriver-packaging")
        try vaFM.createDirectory(at: vaRoot, withIntermediateDirectories: true)
        let vaPayload = vaRoot.appendingPathComponent("payload-va")
        let vaFPData = try Data(contentsOf: fix.payloadDir.appendingPathComponent("layout-fingerprint.json"))
        let vaFP = try JSONDecoder().decode(LayoutFingerprint.self, from: vaFPData)
        try makeCompleteReleasePayload(at: vaPayload, fingerprint: vaFP, includeVADriver: true, version: "0.2.1")
        let pvVA = try PayloadVerifier.verify(payloadURL: vaPayload, runner: mock, verifyCodeSignatures: false)
        check("PayloadVerifier accepts valid thin GarnetVADriver.bundle payload", pvVA.vaDriverBundled)

        // Duplicate bundled libvulkan_radeon.dylib inside GarnetVADriver.bundle must be rejected.
        let dupPayload = vaRoot.appendingPathComponent("payload-va-dup")
        try vaFM.copyItem(at: vaPayload, to: dupPayload)
        try Data("dup-radv".utf8).write(
            to: dupPayload.appendingPathComponent("optional/GarnetVADriver.bundle/Contents/Resources/libvulkan_radeon.dylib")
        )
        try regenerateSHA256SUMS(at: dupPayload)
        var threwDupVA = false
        do { _ = try PayloadVerifier.verify(payloadURL: dupPayload, runner: mock, verifyCodeSignatures: false) } catch { threwDupVA = true }
        check("PayloadVerifier rejects duplicate libvulkan_radeon.dylib inside GarnetVADriver.bundle", threwDupVA)

        // Stray GarnetVADriver.bundle when VA_GVA_BUNDLED=0 must be rejected.
        let strayVAPayload = vaRoot.appendingPathComponent("payload-va-stray")
        try vaFM.copyItem(at: vaPayload, to: strayVAPayload)
        let strayManifest = try String(contentsOf: strayVAPayload.appendingPathComponent("MANIFEST.txt"), encoding: .utf8)
            .replacingOccurrences(of: "VA_GVA_BUNDLED=1", with: "VA_GVA_BUNDLED=0")
        try strayManifest.write(to: strayVAPayload.appendingPathComponent("MANIFEST.txt"), atomically: true, encoding: .utf8)
        try regenerateSHA256SUMS(at: strayVAPayload)
        var threwStrayVA = false
        do { _ = try PayloadVerifier.verify(payloadURL: strayVAPayload, runner: mock, verifyCodeSignatures: false) } catch { threwStrayVA = true }
        check("PayloadVerifier rejects stray GarnetVADriver.bundle when VA_GVA_BUNDLED=0", threwStrayVA)

        // SystemDiskInstaller stages GarnetVADriver.bundle with 0755/0644 non-group/world-writable modes and removes it on uninstall.
        let vaSysRoot = vaRoot.appendingPathComponent("sysroot-va")
        try vaFM.createDirectory(at: vaSysRoot, withIntermediateDirectories: true)
        let vaKCFix = try buildSyntheticKCsAndPayload(root: vaSysRoot, iopciData: iopci)
        let vaEnv = HostEnvironment(
            sysRoot: vaSysRoot,
            bootKCPath: "/kcs/BootKernelExtensions.kc",
            systemKCPath: "/kcs/SystemKernelExtensions.kc",
            runner: mock,
            effectiveUID: 501
        )
        let vaInstFPData = try Data(contentsOf: vaKCFix.payloadDir.appendingPathComponent("layout-fingerprint.json"))
        let vaInstFP = try JSONDecoder().decode(LayoutFingerprint.self, from: vaInstFPData)
        let vaInstPayload = vaRoot.appendingPathComponent("payload-va-install")
        try makeCompleteReleasePayload(at: vaInstPayload, fingerprint: vaInstFP, includeVADriver: true, version: "0.2.1")
        let vaInstRes = try SystemDiskInstaller.install(
            payloadURL: vaInstPayload,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true),
            env: vaEnv
        )
        let installedVABundle = vaSysRoot.appendingPathComponent("Library/GPUBundles/GarnetVADriver.bundle")
        let installedVAExe = installedVABundle.appendingPathComponent("Contents/MacOS/GarnetVADriver")
        let installedVAPlist = installedVABundle.appendingPathComponent("Contents/Info.plist")
        let vaExeMode = (try? vaFM.attributesOfItem(atPath: installedVAExe.path)[.posixPermissions] as? NSNumber)?.intValue
        let vaPlistMode = (try? vaFM.attributesOfItem(atPath: installedVAPlist.path)[.posixPermissions] as? NSNumber)?.intValue
        check("SystemDiskInstaller stages GarnetVADriver.bundle with 0755/0644 modes and no duplicate RADV",
              vaInstRes.vaDriverInstalled
              && vaFM.fileExists(atPath: installedVAExe.path)
              && !vaFM.fileExists(atPath: installedVABundle.appendingPathComponent("Contents/Resources/libvulkan_radeon.dylib").path)
              && vaExeMode == 0o755 && vaPlistMode == 0o644)
        let vaUnRes = try SystemDiskInstaller.uninstall(
            options: UninstallOptions(removeDenylist: false, dryRun: false, allowNonRootSandbox: true),
            env: vaEnv
        )
        check("SystemDiskInstaller uninstall removes GarnetVADriver.bundle cleanly",
              vaUnRes.executed && !vaFM.fileExists(atPath: installedVABundle.path))

        // PayloadVerifier tests (valid, tamper, extra file, symlink, missing license, navi48 manifest, EFI, variants v2 & trust anchor)
        let pv = try PayloadVerifier.verify(payloadURL: fix.payloadDir, runner: mock, verifyCodeSignatures: false)
        check("PayloadVerifier passes valid release payload with GarnetRecover.efi",
              pv.targetSilicon == "navi44" && pv.targetPCIIDs == "1002:7590" && pv.recoverEFIPresent && !pv.trustAnchorEnabled)

        // Reject pre-v2 variants schema, wrong metalAbi, and non-IOPCIDevice GarnetAccelerator provider
        let badAbiDir = tempRoot.appendingPathComponent("pv-badabi")
        try FileManager.default.copyItem(at: fix.payloadDir, to: badAbiDir)
        let badAbiIdx = try String(contentsOf: badAbiDir.appendingPathComponent("variants/index.json"), encoding: .utf8)
            .replacingOccurrences(of: "\"metalAbi\" : 4", with: "\"metalAbi\" : 3")
        try badAbiIdx.write(to: badAbiDir.appendingPathComponent("variants/index.json"), atomically: true, encoding: .utf8)
        try regenerateSHA256SUMS(at: badAbiDir)
        var threwAbi = false
        do { _ = try PayloadVerifier.verify(payloadURL: badAbiDir, runner: mock, verifyCodeSignatures: false) } catch { threwAbi = true }
        check("PayloadVerifier rejects variant with metalAbi != 4", threwAbi)

        let badProvDir = tempRoot.appendingPathComponent("pv-badprov")
        try FileManager.default.copyItem(at: fix.payloadDir, to: badProvDir)
        let badProvPlist = badProvDir.appendingPathComponent("variants/\(fix.shortId)/GarnetAccel.kext/Contents/Info.plist")
        let badProvText = try String(contentsOf: badProvPlist, encoding: .utf8)
            .replacingOccurrences(of: "IOPCIDevice", with: "IOService")
        try badProvText.write(to: badProvPlist, atomically: true, encoding: .utf8)
        try regenerateSHA256SUMS(at: badProvDir)
        var threwProv = false
        do { _ = try PayloadVerifier.verify(payloadURL: badProvDir, runner: mock, verifyCodeSignatures: false) } catch { threwProv = true }
        check("PayloadVerifier rejects GarnetAccel.kext with non-IOPCIDevice provider", threwProv)

        // Corrupt GarnetRecover.efi subsystem -> rejected
        let badEFIDir = tempRoot.appendingPathComponent("pv-badefi")
        try FileManager.default.copyItem(at: fix.payloadDir, to: badEFIDir)
        try makeSyntheticPE32PlusEFI(subsystem: 3).write(to: badEFIDir.appendingPathComponent("optional/GarnetRecover.efi"))
        try regenerateSHA256SUMS(at: badEFIDir)
        var threw = false
        do { _ = try PayloadVerifier.verify(payloadURL: badEFIDir, runner: mock, verifyCodeSignatures: false) } catch { threw = true }
        check("PayloadVerifier rejects non-EFI subsystem GarnetRecover.efi", threw)

        // Trust-anchor payload (TRUST_ANCHOR_ENABLED=1 + AMFIANCHOR_BUNDLED=1)
        let fpLoaded = try JSONDecoder().decode(LayoutFingerprint.self, from: Data(contentsOf: fix.payloadDir.appendingPathComponent("layout-fingerprint.json")))
        let anchorSKID = "0102030405060708090a0b0c0d0e0f1011121314"
        let anchorPayload = tempRoot.appendingPathComponent("pv-anchor")
        try makeCompleteReleasePayload(at: anchorPayload, fingerprint: fpLoaded, includeRecoverEFI: true, trustAnchorSKID: anchorSKID, includeAMFIAnchor: true)
        let pvAnchor = try PayloadVerifier.verify(payloadURL: anchorPayload, runner: mock, verifyCodeSignatures: false)
        check("PayloadVerifier validates TRUST_ANCHOR_ENABLED=1 payload",
              pvAnchor.trustAnchorEnabled && pvAnchor.trustAnchorID == "org.garnet.code-signing"
              && pvAnchor.trustAnchorSKID == anchorSKID && pvAnchor.amfiAnchorBundled && pvAnchor.recoverEFIPresent)

        // Trust-anchor SKID mismatch -> rejected
        let badSkidDir = tempRoot.appendingPathComponent("pv-badskid")
        try FileManager.default.copyItem(at: anchorPayload, to: badSkidDir)
        let badSkidM = try String(contentsOf: badSkidDir.appendingPathComponent("MANIFEST.txt"), encoding: .utf8)
            .replacingOccurrences(of: anchorSKID, with: "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa")
        try badSkidM.write(to: badSkidDir.appendingPathComponent("MANIFEST.txt"), atomically: true, encoding: .utf8)
        try regenerateSHA256SUMS(at: badSkidDir)
        threw = false
        do { _ = try PayloadVerifier.verify(payloadURL: badSkidDir, runner: mock, verifyCodeSignatures: false) } catch { threw = true }
        check("PayloadVerifier rejects TRUST_ANCHOR_SKID mismatch", threw)

        // Stray GarnetAnchorInjector.kext when TRUST_ANCHOR_ENABLED=0 -> rejected
        let strayInjDir = tempRoot.appendingPathComponent("pv-strayinj")
        try FileManager.default.copyItem(at: fix.payloadDir, to: strayInjDir)
        try writeDummyAnchorInjector(at: strayInjDir.appendingPathComponent("optional/GarnetAnchorInjector.kext"))
        try regenerateSHA256SUMS(at: strayInjDir)
        threw = false
        do { _ = try PayloadVerifier.verify(payloadURL: strayInjDir, runner: mock, verifyCodeSignatures: false) } catch { threw = true }
        check("PayloadVerifier rejects stray GarnetAnchorInjector when TRUST_ANCHOR_ENABLED=0", threw)

        // Private key marker inside GarnetAnchorInjector.kext -> rejected
        let privInjDir = tempRoot.appendingPathComponent("pv-privkey")
        try FileManager.default.copyItem(at: anchorPayload, to: privInjDir)
        let injPlistURL = privInjDir.appendingPathComponent("optional/GarnetAnchorInjector.kext/Contents/Info.plist")
        let privPlist = try String(contentsOf: injPlistURL, encoding: .utf8) + "\n<!-- BEGIN PRIVATE KEY -->\n"
        try privPlist.write(to: injPlistURL, atomically: true, encoding: .utf8)
        try regenerateSHA256SUMS(at: privInjDir)
        threw = false
        do { _ = try PayloadVerifier.verify(payloadURL: privInjDir, runner: mock, verifyCodeSignatures: false) } catch { threw = true }
        check("PayloadVerifier rejects PRIVATE KEY material in GarnetAnchorInjector", threw)

        // PreflightChecker live AMFIAnchor ioreg detection (both array and dict shapes, without amfi=0x80)
        mock.optionsIoreg = "\"csr-active-config\" = <03080000>\n\"boot-args\" = \"garnet=1\""
        mock.amfiAnchorIoreg = """
        +-o AMFIAnchor  <class AMFIAnchor>
          {
            "InstallStatus" = 1
            "AnchorReady" = Yes
            "LoadedAnchors" = ({"ID"="org.garnet.code-signing"})
          }
        """
        let amfiArrRep = PreflightChecker.run(env: env, payloadURL: anchorPayload)
        let amfiArrCheck = amfiArrRep.checks.first(where: { $0.name == "AMFI / Trust Anchor" })
        let bootArgReadyCheck = amfiArrRep.checks.first(where: { $0.name == "Boot-Arg Readiness" })
        check("Preflight detects live AMFIAnchor (array shape) without amfi=0x80 and passes Boot-Arg Readiness",
              amfiArrRep.amfi.garnetAnchorLoaded && !amfiArrRep.amfi.amfiDisabledByBootArg
              && amfiArrRep.amfiReady
              && (amfiArrCheck?.passed == true) && (bootArgReadyCheck?.passed == true))

        mock.optionsIoreg = "\"csr-active-config\" = <03080000>\n\"boot-args\" = \"garnet-metal=0\""
        let killSwitchPreflight = PreflightChecker.run(env: env, payloadURL: anchorPayload)
        let killSwitchBootCheck = killSwitchPreflight.checks.first(where: { $0.name == "Boot-Arg Readiness" })
        check("Preflight warns in Boot-Arg Readiness when a production kill-switch is active",
              killSwitchBootCheck?.passed == false && killSwitchBootCheck?.level == "WARN")
        mock.optionsIoreg = "\"csr-active-config\" = <03080000>\n\"boot-args\" = \"\""

        mock.amfiAnchorIoreg = """
        +-o AMFIAnchor  <class AMFIAnchor>
          {
            "InstallStatus" = 1
            "AnchorReady" = Yes
            "LoadedAnchors" = {
              "org.garnet.code-signing" = {
                "SKID" = <01020304>
              }
            }
          }
        """
        let amfiDictRep = PreflightChecker.run(env: env, payloadURL: anchorPayload)
        check("Preflight detects live AMFIAnchor (dict shape)", amfiDictRep.amfi.garnetAnchorLoaded && amfiDictRep.amfi.installStatus == 1 && amfiDictRep.amfiReady)

        mock.amfiAnchorIoreg = ""
        let amfiMissingRep = PreflightChecker.run(env: env, payloadURL: anchorPayload)
        let amfiMissingCheck = amfiMissingRep.checks.first(where: { $0.name == "AMFI / Trust Anchor" })
        let amfiAdhocMissingRep = PreflightChecker.run(env: env, payloadURL: fix.payloadDir)
        let amfiAdhocMissingCheck = amfiAdhocMissingRep.checks.first(where: { $0.name == "AMFI / Trust Anchor" })
        check("Preflight warns when neither AMFIAnchor nor amfi=0x80 is active while keeping install allowed and amfiReady=false",
              !amfiMissingRep.amfi.garnetAnchorLoaded
              && !amfiMissingRep.amfiReady
              && amfiMissingRep.overallStatus == .ready
              && amfiMissingRep.canInstall
              && (amfiMissingCheck?.passed == false)
              && (amfiMissingCheck?.level == "WARN")
              && (amfiMissingCheck?.detail.contains("AMFIPass.kext") ?? false)
              && (amfiMissingCheck?.detail.contains("GarnetMetal.bundle") ?? false)
              && !(amfiMissingCheck?.detail.contains("`") ?? true)
              && (amfiAdhocMissingCheck?.passed == false)
              && (amfiAdhocMissingCheck?.detail.contains("AMFIPass.kext") ?? false)
              && (amfiAdhocMissingCheck?.detail.contains("GarnetMetal.bundle") ?? false)
              && !(amfiAdhocMissingCheck?.detail.contains("`") ?? true))

        let badHashDir = tempRoot.appendingPathComponent("pv-tamper")
        try FileManager.default.copyItem(at: fix.payloadDir, to: badHashDir)
        try Data("tampered".utf8).write(to: badHashDir.appendingPathComponent("default-app-denylist.txt"))
        threw = false
        do { _ = try PayloadVerifier.verify(payloadURL: badHashDir, runner: mock, verifyCodeSignatures: false) } catch { threw = true }
        check("PayloadVerifier rejects tampered SHA", threw)

        let extraDir = tempRoot.appendingPathComponent("pv-extra")
        try FileManager.default.copyItem(at: fix.payloadDir, to: extraDir)
        try Data("unlisted".utf8).write(to: extraDir.appendingPathComponent("rogue.txt"))
        threw = false
        do { _ = try PayloadVerifier.verify(payloadURL: extraDir, runner: mock, verifyCodeSignatures: false) } catch { threw = true }
        check("PayloadVerifier rejects unlisted file", threw)

        let symDir = tempRoot.appendingPathComponent("pv-sym")
        try FileManager.default.copyItem(at: fix.payloadDir, to: symDir)
        try FileManager.default.createSymbolicLink(atPath: symDir.appendingPathComponent("badlink").path, withDestinationPath: "/etc/passwd")
        threw = false
        do { _ = try PayloadVerifier.verify(payloadURL: symDir, runner: mock, verifyCodeSignatures: false) } catch { threw = true }
        check("PayloadVerifier rejects symlink", threw)

        let noLicDir = tempRoot.appendingPathComponent("pv-nolic")
        try FileManager.default.copyItem(at: fix.payloadDir, to: noLicDir)
        try Data().write(to: noLicDir.appendingPathComponent("LICENSE.amdgpu"))
        try regenerateSHA256SUMS(at: noLicDir)
        threw = false
        do { _ = try PayloadVerifier.verify(payloadURL: noLicDir, runner: mock, verifyCodeSignatures: false) } catch { threw = true }
        check("PayloadVerifier rejects empty LICENSE.amdgpu", threw)

        let n48Dir = tempRoot.appendingPathComponent("pv-n48")
        try FileManager.default.copyItem(at: fix.payloadDir, to: n48Dir)
        let mTxt = try String(contentsOf: n48Dir.appendingPathComponent("MANIFEST.txt"), encoding: .utf8)
            .replacingOccurrences(of: "CHIPS=navi44", with: "CHIPS=navi48")
        try mTxt.write(to: n48Dir.appendingPathComponent("MANIFEST.txt"), atomically: true, encoding: .utf8)
        try regenerateSHA256SUMS(at: n48Dir)
        threw = false
        do { _ = try PayloadVerifier.verify(payloadURL: n48Dir, runner: mock, verifyCodeSignatures: false) } catch { threw = true }
        check("PayloadVerifier rejects mismatched CHIPS=navi48", threw)

        // Full single-chip Navi 48 payload passes PayloadVerifier and bidirectional Preflight checks
        let n48FullDir = tempRoot.appendingPathComponent("pv-n48-full")
        try FileManager.default.copyItem(at: fix.payloadDir, to: n48FullDir)
        let n48Manifest = try String(contentsOf: n48FullDir.appendingPathComponent("MANIFEST.txt"), encoding: .utf8)
            .replacingOccurrences(of: "TARGET_SILICON=navi44", with: "TARGET_SILICON=navi48")
            .replacingOccurrences(of: "TARGET_PCI_IDS=1002:7590", with: "TARGET_PCI_IDS=1002:7550,1002:7551")
            .replacingOccurrences(of: "CHIPS=navi44", with: "CHIPS=navi48")
        try n48Manifest.write(to: n48FullDir.appendingPathComponent("MANIFEST.txt"), atomically: true, encoding: .utf8)
        try regenerateSHA256SUMS(at: n48FullDir)
        let pv48 = try PayloadVerifier.verify(payloadURL: n48FullDir, runner: mock, verifyCodeSignatures: false)
        check("PayloadVerifier passes valid Navi 48 payload", pv48.targetSilicon == "navi48" && pv48.targetPCIIDs == "1002:7550,1002:7551")

        // Navi 48 payload against Navi 44 (0x7590) GPU -> blocked
        let n48On44 = PreflightChecker.run(env: env, payloadURL: n48FullDir)
        check("Preflight blocks Navi 48 payload on Navi 44 GPU", n48On44.overallStatus == .blocked && !n48On44.canInstall)

        // Navi 48 payload against non-kicker R9700 (0x7551 rev 0xC0) -> ready + GPU WARN + requiresExperimentalNavi48Ack
        mock.pciGPUsIoreg = "\"vendor-id\" = <02100000>\n\"device-id\" = <51750000>\n\"revision-id\" = <c0000000>\n\"class-code\" = <00000300>\n\"model\" = \"AMD Radeon AI PRO R9700\""
        let n48OnR9700 = PreflightChecker.run(env: env, payloadURL: n48FullDir)
        let r9700GpuCheck = n48OnR9700.checks.first(where: { $0.name == "GPU Hardware" })
        check("Preflight passes Navi 48 payload on non-kicker 1002:7551 (R9700) with WARN and ack flag",
              n48OnR9700.overallStatus == .ready && n48OnR9700.canInstall && n48OnR9700.requiresExperimentalNavi48Ack
              && r9700GpuCheck?.passed == true && r9700GpuCheck?.level == "WARN")

        // Navi 48 payload against kicker R9600D (0x7551 rev 0xC8) -> blocked
        mock.pciGPUsIoreg = "\"vendor-id\" = <02100000>\n\"device-id\" = <51750000>\n\"revision-id\" = <c8000000>\n\"class-code\" = <00000300>\n\"model\" = \"AMD Radeon AI PRO R9600D\""
        let n48OnR9600D = PreflightChecker.run(env: env, payloadURL: n48FullDir)
        check("Preflight blocks Navi 48 payload on kicker 1002:7551 rev 0xC8 (R9600D)",
              n48OnR9600D.overallStatus == .blocked && !n48OnR9600D.canInstall)

        // Navi 48 payload against 0x7551 with missing revision-id -> fail closed (blocked)
        let unknownRev7551 = PCIGPUInfo(
            vendorID: 0x1002, deviceID: 0x7551, revisionID: nil,
            classCode: 0x030000, model: "AMD Radeon AI PRO", hasAssignedAddresses: true, maxAssignedBarSizeBytes: 0
        )
        check("PCIGPUInfo fails closed on 1002:7551 with nil revisionID",
              unknownRev7551.isNavi48Kicker && !unknownRev7551.isSupportedNavi48)
        mock.pciGPUsIoreg = "\"vendor-id\" = <02100000>\n\"device-id\" = <51750000>\n\"class-code\" = <00000300>\n\"model\" = \"AMD Radeon AI PRO\""
        let n48On7551NoRev = PreflightChecker.run(env: env, payloadURL: n48FullDir)
        check("Preflight blocks Navi 48 payload on 1002:7551 when revision-id is missing",
              n48On7551NoRev.overallStatus == .blocked && !n48On7551NoRev.canInstall)

        // Dual Navi 44 (2x RX 9060 XT) -> blocked; single Navi 44 + Intel iGPU -> ready
        mock.pciGPUsIoreg = """
        +-o PEG0@1  <class IOPCIDevice>
            "vendor-id" = <02100000>
            "device-id" = <90750000>
            "class-code" = <00000300>
            "model" = "AMD Radeon RX 9060 XT"
        +-o PEG1@1  <class IOPCIDevice>
            "vendor-id" = <02100000>
            "device-id" = <90750000>
            "class-code" = <00000300>
            "model" = "AMD Radeon RX 9060 XT"
        """
        let dualN44 = PreflightChecker.run(env: env, payloadURL: fix.payloadDir)
        check("Preflight blocks dual RDNA 4 GPUs (2x RX 9060 XT)", dualN44.overallStatus == .blocked && !dualN44.canInstall)

        mock.pciGPUsIoreg = """
        +-o PEG0@1  <class IOPCIDevice>
            "vendor-id" = <02100000>
            "device-id" = <90750000>
            "class-code" = <00000300>
            "model" = "AMD Radeon RX 9060 XT"
        +-o IGPU@2  <class IOPCIDevice>
            "vendor-id" = <86800000>
            "device-id" = <80460000>
            "class-code" = <00000300>
            "model" = "Intel UHD Graphics 770"
        """
        let n44WithIntelIGPU = PreflightChecker.run(env: env, payloadURL: fix.payloadDir)
        check("Preflight allows single RDNA 4 GPU alongside Intel iGPU",
              n44WithIntelIGPU.overallStatus == .ready
              && n44WithIntelIGPU.canInstall
              && n44WithIntelIGPU.barReason.contains("Full-BAR (8/16/32 GiB"))

        // Missing Navi 44 GPU reports generic Navi 44 copy instead of single-SKU label
        mock.pciGPUsIoreg = "\"vendor-id\" = <86800000>\n\"device-id\" = <80460000>\n\"class-code\" = <00000300>\n\"model\" = \"Intel UHD Graphics 770\""
        let n44Missing = PreflightChecker.run(env: env, payloadURL: fix.payloadDir)
        let n44MissingDetail = n44Missing.checks.first(where: { $0.name == "GPU Hardware" })?.detail ?? ""
        check("Preflight missing Navi 44 detail uses generic Navi 44 wording",
              n44Missing.overallStatus == .blocked
              && n44MissingDetail.contains("No Navi 44 GPU (1002:7590) found")
              && !n44MissingDetail.contains("RX 9060 XT"))

        // PCIGPUInfo verified vs experimental Navi 48 classification (fail-closed when revision-id is nil)
        let rx9070xtInfo = PCIGPUInfo(
            vendorID: 0x1002, deviceID: 0x7550, revisionID: 0xC0,
            classCode: 0x030000, model: "AMD Radeon RX 9070 XT", hasAssignedAddresses: true, maxAssignedBarSizeBytes: 0
        )
        let rx9070greInfo = PCIGPUInfo(
            vendorID: 0x1002, deviceID: 0x7550, revisionID: 0xC2,
            classCode: 0x030000, model: "AMD Radeon RX 9070 GRE", hasAssignedAddresses: true, maxAssignedBarSizeBytes: 0
        )
        let rx9060xt8gInfo = PCIGPUInfo(
            vendorID: 0x1002, deviceID: 0x7590, revisionID: 0xC0,
            classCode: 0x030000, model: "AMD Radeon RX 9060 XT", hasAssignedAddresses: true, maxAssignedBarSizeBytes: 8 * 1024 * 1024 * 1024
        )
        let rx9070Info = PCIGPUInfo(
            vendorID: 0x1002, deviceID: 0x7550, revisionID: 0xC3,
            classCode: 0x030000, model: "AMD Radeon RX 9070", hasAssignedAddresses: true, maxAssignedBarSizeBytes: 0
        )
        let rx9070UnknownRevInfo = PCIGPUInfo(
            vendorID: 0x1002, deviceID: 0x7550, revisionID: 0xCF,
            classCode: 0x030000, model: "AMD Radeon RX 9070 Series", hasAssignedAddresses: true, maxAssignedBarSizeBytes: 0
        )
        let rx9070NoRevInfo = PCIGPUInfo(
            vendorID: 0x1002, deviceID: 0x7550, revisionID: nil,
            classCode: 0x030000, model: "AMD Radeon RX 9070 Series", hasAssignedAddresses: true, maxAssignedBarSizeBytes: 0
        )
        let r9700Info = PCIGPUInfo(
            vendorID: 0x1002, deviceID: 0x7551, revisionID: 0xC0,
            classCode: 0x030000, model: "AMD Radeon AI PRO R9700", hasAssignedAddresses: true, maxAssignedBarSizeBytes: 0
        )
        check("PCIGPUInfo classifies 1002:7550 rev 0xC0/0xC2/0xC3 as verified Navi 48, 1002:7590 as non-experimental Navi 44, and non-0xC0/0xC2/0xC3/nil/R9700 as experimental",
              rx9070xtInfo.isVerifiedNavi48 && !rx9070xtInfo.isExperimentalNavi48 && rx9070xtInfo.isSupportedNavi48
              && rx9070xtInfo.verifiedNavi48DisplayName == "RX 9070 XT (1002:7550 rev 0xC0)"
              && rx9070greInfo.isVerifiedNavi48 && !rx9070greInfo.isExperimentalNavi48 && rx9070greInfo.isSupportedNavi48
              && rx9070greInfo.verifiedNavi48DisplayName == "RX 9070 GRE (1002:7550 rev 0xC2)"
              && rx9070Info.isVerifiedNavi48 && !rx9070Info.isExperimentalNavi48 && rx9070Info.isSupportedNavi48
              && rx9070Info.verifiedNavi48DisplayName == "RX 9070 (1002:7550 rev 0xC3)"
              && rx9060xt8gInfo.isNavi44 && !rx9060xt8gInfo.isExperimentalNavi48
              && !rx9070UnknownRevInfo.isVerifiedNavi48 && rx9070UnknownRevInfo.isExperimentalNavi48 && rx9070UnknownRevInfo.isSupportedNavi48
              && rx9070UnknownRevInfo.verifiedNavi48DisplayName == nil
              && !rx9070NoRevInfo.isVerifiedNavi48 && rx9070NoRevInfo.isExperimentalNavi48 && rx9070NoRevInfo.isSupportedNavi48
              && !r9700Info.isVerifiedNavi48 && r9700Info.isExperimentalNavi48 && r9700Info.isSupportedNavi48)

        // Navi 48 payload against verified RX 9070 XT (0x7550 rev 0xC0) -> ready + GPU PASS + no experimental ack
        mock.pciGPUsIoreg = "\"vendor-id\" = <02100000>\n\"device-id\" = <50750000>\n\"revision-id\" = <c0000000>\n\"class-code\" = <00000300>\n\"model\" = \"AMD Radeon RX 9070 XT\""
        let n48VerifiedXT = PreflightChecker.run(env: env, payloadURL: n48FullDir)
        let n48VerifiedXTGpuCheck = n48VerifiedXT.checks.first(where: { $0.name == "GPU Hardware" })
        check("Preflight passes Navi 48 payload on verified 1002:7550 rev 0xC0 with PASS and no experimental ack",
              n48VerifiedXT.overallStatus == .ready && n48VerifiedXT.canInstall && !n48VerifiedXT.requiresExperimentalNavi48Ack
              && n48VerifiedXTGpuCheck?.passed == true && n48VerifiedXTGpuCheck?.level == "PASS"
              && n48VerifiedXTGpuCheck?.detail.contains("RX 9070 XT (1002:7550 rev 0xC0)") == true)

        // Navi 48 payload against verified RX 9070 GRE (0x7550 rev 0xC2, both 4-byte and 1-byte ioreg revision-id) -> ready + GPU PASS + no experimental ack
        mock.pciGPUsIoreg = "\"vendor-id\" = <02100000>\n\"device-id\" = <50750000>\n\"revision-id\" = <c2000000>\n\"class-code\" = <00000300>\n\"model\" = \"AMD Radeon RX 9070 GRE\""
        let n48VerifiedGRE = PreflightChecker.run(env: env, payloadURL: n48FullDir)
        let n48VerifiedGREGpuCheck = n48VerifiedGRE.checks.first(where: { $0.name == "GPU Hardware" })
        check("Preflight passes Navi 48 payload on verified 1002:7550 rev 0xC2 (RX 9070 GRE) with PASS and no experimental ack",
              n48VerifiedGRE.overallStatus == .ready && n48VerifiedGRE.canInstall && !n48VerifiedGRE.requiresExperimentalNavi48Ack
              && n48VerifiedGREGpuCheck?.passed == true && n48VerifiedGREGpuCheck?.level == "PASS"
              && n48VerifiedGREGpuCheck?.detail.contains("RX 9070 GRE (1002:7550 rev 0xC2)") == true)

        mock.pciGPUsIoreg = "\"vendor-id\" = <02100000>\n\"device-id\" = <50750000>\n\"revision-id\" = <c2>\n\"class-code\" = <00000300>\n\"model\" = \"AMD Radeon RX 9070 GRE\""
        let n48VerifiedGREShortRev = PreflightChecker.run(env: env, payloadURL: n48FullDir)
        let n48VerifiedGREShortRevCheck = n48VerifiedGREShortRev.checks.first(where: { $0.name == "GPU Hardware" })
        check("Preflight parses 1-byte revision-id <c2> for RX 9070 GRE with PASS and no experimental ack",
              n48VerifiedGREShortRev.overallStatus == .ready && n48VerifiedGREShortRev.canInstall && !n48VerifiedGREShortRev.requiresExperimentalNavi48Ack
              && n48VerifiedGREShortRevCheck?.passed == true && n48VerifiedGREShortRevCheck?.level == "PASS")

        // Navi 44 payload against RX 9060 XT 8 GB (1002:7590 rev 0xC0) -> ready + GPU PASS + no experimental ack
        mock.pciGPUsIoreg = "\"vendor-id\" = <02100000>\n\"device-id\" = <90750000>\n\"revision-id\" = <c0000000>\n\"class-code\" = <00000300>\n\"model\" = \"AMD Radeon RX 9060 XT\""
        let n44Verified9060XT = PreflightChecker.run(env: env, payloadURL: fix.payloadDir)
        let n44Verified9060XTCheck = n44Verified9060XT.checks.first(where: { $0.name == "GPU Hardware" })
        check("Preflight passes Navi 44 payload on RX 9060 XT (1002:7590 rev 0xC0) with PASS and no experimental ack",
              n44Verified9060XT.overallStatus == .ready && n44Verified9060XT.canInstall && !n44Verified9060XT.requiresExperimentalNavi48Ack
              && n44Verified9060XTCheck?.passed == true && n44Verified9060XTCheck?.level == "PASS")

        // Navi 48 payload against verified RX 9070 (0x7550 rev 0xC3, both 4-byte and 1-byte ioreg revision-id) -> ready + GPU PASS + no experimental ack
        mock.pciGPUsIoreg = "\"vendor-id\" = <02100000>\n\"device-id\" = <50750000>\n\"revision-id\" = <c3000000>\n\"class-code\" = <00000300>\n\"model\" = \"AMD Radeon RX 9070\""
        let n48Verified9070 = PreflightChecker.run(env: env, payloadURL: n48FullDir)
        let n48Verified9070Check = n48Verified9070.checks.first(where: { $0.name == "GPU Hardware" })
        check("Preflight passes Navi 48 payload on verified 1002:7550 rev 0xC3 (RX 9070) with PASS and no experimental ack",
              n48Verified9070.overallStatus == .ready && n48Verified9070.canInstall && !n48Verified9070.requiresExperimentalNavi48Ack
              && n48Verified9070Check?.passed == true && n48Verified9070Check?.level == "PASS"
              && n48Verified9070Check?.detail.contains("RX 9070 (1002:7550 rev 0xC3)") == true)

        mock.pciGPUsIoreg = "\"vendor-id\" = <02100000>\n\"device-id\" = <50750000>\n\"revision-id\" = <c3>\n\"class-code\" = <00000300>\n\"model\" = \"AMD Radeon RX 9070\""
        let n48Verified9070ShortRev = PreflightChecker.run(env: env, payloadURL: n48FullDir)
        let n48Verified9070ShortRevCheck = n48Verified9070ShortRev.checks.first(where: { $0.name == "GPU Hardware" })
        check("Preflight parses 1-byte revision-id <c3> for RX 9070 with PASS and no experimental ack",
              n48Verified9070ShortRev.overallStatus == .ready && n48Verified9070ShortRev.canInstall && !n48Verified9070ShortRev.requiresExperimentalNavi48Ack
              && n48Verified9070ShortRevCheck?.passed == true && n48Verified9070ShortRevCheck?.level == "PASS")

        // Navi 48 payload against unknown 0x7550 revision (rev 0xCF) -> fail closed to GPU WARN + requiresExperimentalNavi48Ack
        mock.pciGPUsIoreg = "\"vendor-id\" = <02100000>\n\"device-id\" = <50750000>\n\"revision-id\" = <cf000000>\n\"class-code\" = <00000300>\n\"model\" = \"AMD Radeon RX 9070 Series\""
        let n48ExpUnknownRev = PreflightChecker.run(env: env, payloadURL: n48FullDir)
        let n48ExpUnknownRevCheck = n48ExpUnknownRev.checks.first(where: { $0.name == "GPU Hardware" })
        check("Preflight passes Navi 48 payload on unknown 1002:7550 rev 0xCF with WARN and ack flag",
              n48ExpUnknownRev.overallStatus == .ready && n48ExpUnknownRev.canInstall && n48ExpUnknownRev.requiresExperimentalNavi48Ack
              && n48ExpUnknownRevCheck?.passed == true && n48ExpUnknownRevCheck?.level == "WARN")

        // Navi 48 payload against 0x7550 with missing revision-id -> fail closed to GPU WARN + requiresExperimentalNavi48Ack
        mock.pciGPUsIoreg = "\"vendor-id\" = <02100000>\n\"device-id\" = <50750000>\n\"class-code\" = <00000300>\n\"model\" = \"AMD Radeon RX 9070 XT\""
        let n48Ready = PreflightChecker.run(env: env, payloadURL: n48FullDir)
        let n48GpuCheck = n48Ready.checks.first(where: { $0.name == "GPU Hardware" })
        check("Preflight fails closed on Navi 48 payload for 1002:7550 with nil revision-id (WARN + ack flag)",
              n48Ready.overallStatus == .ready && n48Ready.canInstall && n48Ready.requiresExperimentalNavi48Ack
              && n48GpuCheck?.passed == true && n48GpuCheck?.level == "WARN")
        mock.pciGPUsIoreg = """
        +-o PEG0@1  <class IOPCIDevice>
            "vendor-id" = <02100000>
            "device-id" = <90750000>
            "class-code" = <00000300>
            "model" = "AMD Radeon RX 9060 XT"
        """
    }

    static func runOpenCoreValidatorTests(tempRoot: URL) throws {
        let ocDir = tempRoot.appendingPathComponent("oc")
        try FileManager.default.createDirectory(at: ocDir, withIntermediateDirectories: true)

        @discardableResult
        func verifyCase(_ name: String, _ plist: [String: Any], mode: OpenCoreMode, amfiMode: OpenCoreAMFIMode = .legacy, expectValid: Bool, expectWarn: Bool? = nil) throws -> OpenCoreReport {
            let u = ocDir.appendingPathComponent("\(name).plist")
            try writePlist(plist, to: u)
            let preSHA = try PayloadVerifier.sha256Hex(fileURL: u)
            let rep = try OpenCoreValidator.validate(configURL: u, mode: mode, amfiMode: amfiMode)
            let postSHA = try PayloadVerifier.sha256Hex(fileURL: u)
            check("OC read-only invariance (\(name))", preSHA == postSHA && rep.readOnlyVerified)
            check("OC valid state (\(name))", rep.valid == expectValid, detail: rep.findings.map { "[\($0.severity.rawValue)] \($0.keyPath): \($0.message)" }.joined(separator: " | "))
            if let ew = expectWarn {
                check("OC warn state (\(name))", (rep.warnCount > 0) == ew)
            }
            return rep
        }

        check("OpenCoreMode rejects legacy '16g'", OpenCoreMode(rawValue: "16g") == nil)
        check("OpenCoreMode accepts 'full'", OpenCoreMode(rawValue: "full") == .full)
        check("BARRecommendation rejects legacy '16g-full-bar'", BARRecommendation(rawValue: "16g-full-bar") == nil)
        check("BARRecommendation accepts 'full-bar'", BARRecommendation(rawValue: "full-bar") == .fullBar)

        try verifyCase("valid-full", makeOCPlist(), mode: .full, expectValid: true, expectWarn: false)
        let videoBootArgs = "-v keepsyms=1 amfi=0x80"
        let vcnOff = try verifyCase("vcn-off", makeOCPlist(bootArgs: videoBootArgs + " garnet-vcn=0 garnet-vcn-dpg=0"), mode: .full, expectValid: true, expectWarn: true)
        check("OC reports the VCN master switch without reporting static gating", vcnOff.findings.filter { $0.keyPath.contains("[garnet-vcn") }.map(\.keyPath) == ["NVRAM.boot-args[garnet-vcn]"])
        let dpgOff = try verifyCase("vcn-static", makeOCPlist(bootArgs: videoBootArgs + " garnet-vcn-dpg=0"), mode: .full, expectValid: true, expectWarn: true)
        check("OC reports static gating with VCN enabled", dpgOff.findings.contains { $0.keyPath == "NVRAM.boot-args[garnet-vcn-dpg]" && $0.severity == .warn })
        try verifyCase("valid-small", makeOCPlist(
            exts: [("Lilu.kext", true), ("GarnetPCIBarCompat.kext", false)],
            resizeApple: 0, resizeUefi: -1,
            bootArgs: "-v keepsyms=1 amfi=0x80"
        ), mode: .modeSmall, expectValid: true, expectWarn: false)
        try verifyCase("valid-small-explicit-zero", makeOCPlist(
            exts: [("Lilu.kext", true), ("GarnetPCIBarCompat.kext", false)],
            resizeApple: 0, resizeUefi: -1,
            bootArgs: "-v keepsyms=1 amfi=0x80 garnet-full-bar=0"
        ), mode: .modeSmall, expectValid: true, expectWarn: false)
        let warnSmallNpci = try verifyCase("warn-small-npci", makeOCPlist(
            exts: [("Lilu.kext", true), ("GarnetPCIBarCompat.kext", false)],
            resizeApple: 0, resizeUefi: 0,
            bootArgs: "-v keepsyms=1 npci=0x2000 amfi=0x80"
        ), mode: .modeSmall, expectValid: true, expectWarn: true)
        check("OC warns on npci=0x2000 in Small-BAR mode",
              warnSmallNpci.findings.contains { $0.keyPath == "NVRAM.boot-args[npci]" && $0.severity == .warn })
        let redundantRep = try verifyCase("info-redundant-ones", makeOCPlist(bootArgs: "-v keepsyms=1 garnet=1 garnet-stage=17 garnet-full-bar=1 amfi=0x80"), mode: .full, expectValid: true, expectWarn: false)
        check("OC reports redundant default-ON tokens as INFO", redundantRep.findings.contains { $0.severity == .info && $0.message.contains("redundant (default ON)") })
        let killSwitchRep = try verifyCase("warn-kill-switch", makeOCPlist(bootArgs: "-v keepsyms=1 garnet-metal=0 amfi=0x80"), mode: .full, expectValid: true, expectWarn: true)
        check("OC warns on production kill-switch", killSwitchRep.findings.contains { $0.severity == .warn && $0.message.contains("disabled") })
        let retiredAppsAllRep = try verifyCase("warn-retired-apps-all", makeOCPlist(bootArgs: "-v keepsyms=1 garnet-apps-all=1 amfi=0x80"), mode: .full, expectValid: true, expectWarn: true)
        check("OC warns on retired garnet-apps-all", retiredAppsAllRep.findings.contains { $0.severity == .warn && $0.message.contains("garnet-apps-allowlist=1") })
        try verifyCase("valid-csr-0003-ssv-sealed", makeOCPlist(csrHex: "03000000"), mode: .full, expectValid: true, expectWarn: false)
        let csr0803Rep = try verifyCase("valid-csr-0803-with-ssv-info", makeOCPlist(csrHex: "03080000"), mode: .full, expectValid: true, expectWarn: false)
        check("OC validate emits INFO advisory when legacy 0x0800 bit is still set",
              csr0803Rep.findings.contains { $0.severity == .info && $0.keyPath.hasSuffix("csr-active-config[ssv]") })
        try verifyCase("valid-csr-0807", makeOCPlist(csrHex: "07080000"), mode: .full, expectValid: true, expectWarn: false)
        try verifyCase("valid-csr-087f", makeOCPlist(csrHex: "7f080000"), mode: .full, expectValid: true, expectWarn: false)
        try verifyCase("bad-csr-missing-0002", makeOCPlist(csrHex: "01000000"), mode: .full, expectValid: false)
        try verifyCase("bad-csr-missing-0001", makeOCPlist(csrHex: "02000000"), mode: .full, expectValid: false)
        try verifyCase("valid-uefi-resolution-max", makeOCPlist(uefiResolution: "Max"), mode: .full, expectValid: true, expectWarn: false)
        let warnRes = try verifyCase("warn-uefi-resolution-1080p", makeOCPlist(uefiResolution: "1920x1080"), mode: .full, expectValid: true, expectWarn: true)
        check("OC warns when UEFI.Output.Resolution is not Max",
              warnRes.findings.contains { $0.keyPath == "UEFI.Output.Resolution" && $0.severity == .warn })
        let warnResEmpty = try verifyCase("warn-uefi-resolution-empty", makeOCPlist(uefiResolution: ""), mode: .full, expectValid: true, expectWarn: true)
        check("OC warns when UEFI.Output.Resolution is empty string",
              warnResEmpty.findings.contains { $0.keyPath == "UEFI.Output.Resolution" && $0.severity == .warn })
        let warnResMissing = try verifyCase("warn-uefi-resolution-missing", makeOCPlist(uefiResolution: nil), mode: .full, expectValid: true, expectWarn: true)
        check("OC warns when UEFI.Output.Resolution is missing",
              warnResMissing.findings.contains { $0.keyPath == "UEFI.Output.Resolution" && $0.severity == .warn })

        // Invalid config cases
        try verifyCase("bad-garnet-in-oc", makeOCPlist(exts: [("GarnetPCIBarCompat.kext", true), ("Garnet.kext", true)]), mode: .full, expectValid: false)
        try verifyCase("bad-accel-in-oc", makeOCPlist(exts: [("GarnetPCIBarCompat.kext", true), ("GarnetAccel.kext", true)]), mode: .full, expectValid: false)
        try verifyCase("bad-legacy-kext", makeOCPlist(exts: [("GarnetPCIBarCompat.kext", true), ("RDNA4FB.kext", true)]), mode: .full, expectValid: false)
        try verifyCase("bad-missing-pcibar-16g", makeOCPlist(exts: [("Lilu.kext", true)]), mode: .full, expectValid: false)
        try verifyCase("bad-pcibar-enabled-small", makeOCPlist(
            exts: [("GarnetPCIBarCompat.kext", true)],
            resizeApple: 0, resizeUefi: 0,
            bootArgs: "-v npci=0x2000 amfi=0x80"
        ), mode: .modeSmall, expectValid: false)
        try verifyCase("valid-secureboot-default", makeOCPlist(secureBoot: "Default"), mode: .full, expectValid: true)
        try verifyCase("bad-csr-config", makeOCPlist(csrHex: "00000000"), mode: .full, expectValid: false)
        try verifyCase("bad-missing-delete", makeOCPlist(deleteKeys: ["boot-args"]), mode: .full, expectValid: false)
        try verifyCase("bad-missing-legacy-amfi", makeOCPlist(bootArgs: "-v keepsyms=1"), mode: .full, amfiMode: .legacy, expectValid: false)
        try verifyCase("bad-npci-with-16g", makeOCPlist(bootArgs: "npci=0x2000 amfi=0x80"), mode: .full, expectValid: false)
        try verifyCase("bad-resize-apple-16g", makeOCPlist(resizeApple: 0), mode: .full, expectValid: false)
        try verifyCase("bad-increase-pci-bar", makeOCPlist(increasePciBar: true), mode: .full, expectValid: false)

        // AMFIAnchor validation & load-order cases + Misc.Tools GarnetRecover.efi (zero Garnet tokens)
        let anchorBootArgs = "-v keepsyms=1"
        let validAnchorExts: [(String, Bool)] = [
            ("Lilu.kext", true),
            ("AMFIAnchor.kext", true),
            ("GarnetAnchorInjector.kext", true),
            ("AMFIPass.kext", true),
            ("GarnetPCIBarCompat.kext", true)
        ]
        try verifyCase(
            "valid-anchor-mode",
            makeOCPlist(
                exts: validAnchorExts,
                tools: [["Path": "GarnetRecover.efi", "Enabled": true, "FullNvramAccess": true, "TextMode": true]],
                bootArgs: anchorBootArgs
            ),
            mode: .full,
            amfiMode: .anchor,
            expectValid: true,
            expectWarn: false
        )
        try verifyCase(
            "warn-anchor-leftover-amfi0x80",
            makeOCPlist(exts: validAnchorExts, bootArgs: anchorBootArgs + " amfi=0x80"),
            mode: .full,
            amfiMode: .anchor,
            expectValid: true,
            expectWarn: true
        )
        try verifyCase(
            "bad-anchor-missing-lilu",
            makeOCPlist(exts: [("AMFIAnchor.kext", true), ("GarnetAnchorInjector.kext", true), ("GarnetPCIBarCompat.kext", true)], bootArgs: anchorBootArgs),
            mode: .full,
            amfiMode: .anchor,
            expectValid: false
        )
        try verifyCase(
            "bad-anchor-amfi-before-lilu",
            makeOCPlist(exts: [("AMFIAnchor.kext", true), ("Lilu.kext", true), ("GarnetAnchorInjector.kext", true), ("GarnetPCIBarCompat.kext", true)], bootArgs: anchorBootArgs),
            mode: .full,
            amfiMode: .anchor,
            expectValid: false
        )
        try verifyCase(
            "bad-anchor-injector-before-amfi",
            makeOCPlist(exts: [("Lilu.kext", true), ("GarnetAnchorInjector.kext", true), ("AMFIAnchor.kext", true), ("GarnetPCIBarCompat.kext", true)], bootArgs: anchorBootArgs),
            mode: .full,
            amfiMode: .anchor,
            expectValid: false
        )
        try verifyCase(
            "bad-anchor-amfipass-before-injector",
            makeOCPlist(exts: [("Lilu.kext", true), ("AMFIAnchor.kext", true), ("AMFIPass.kext", true), ("GarnetAnchorInjector.kext", true), ("GarnetPCIBarCompat.kext", true)], bootArgs: anchorBootArgs),
            mode: .full,
            amfiMode: .anchor,
            expectValid: false
        )
        try verifyCase(
            "bad-anchor-noncodeless-injector",
            makeOCPlist(exts: validAnchorExts, codelessKexts: [], bootArgs: anchorBootArgs),
            mode: .full,
            amfiMode: .anchor,
            expectValid: false
        )
        try verifyCase(
            "bad-recover-tool-path",
            makeOCPlist(tools: [["Path": "EFI/OC/Tools/GarnetRecover.efi", "Enabled": true]]),
            mode: .full,
            expectValid: false
        )
    }

    static func runOpenCoreConfigureTests(tempRoot: URL) throws {
        let fm = FileManager.default
        let payloadDir = tempRoot.appendingPathComponent("dummy-oc-payload")
        let compatSrc = payloadDir.appendingPathComponent("optional/GarnetPCIBarCompat.kext/Contents/MacOS")
        try fm.createDirectory(at: compatSrc, withIntermediateDirectories: true)
        try Data("<plist version=\"1.0\"><dict><key>CFBundleIdentifier</key><string>org.garnet.pcibarcompat</string></dict></plist>".utf8)
            .write(to: payloadDir.appendingPathComponent("optional/GarnetPCIBarCompat.kext/Contents/Info.plist"))
        try Data("dummy-pcibar".utf8).write(to: compatSrc.appendingPathComponent("GarnetPCIBarCompat"))
        try makeSyntheticPE32PlusEFI().write(to: payloadDir.appendingPathComponent("optional/GarnetRecover.efi"))

        // 1. 16G directory auto-configure
        let efi16 = tempRoot.appendingPathComponent("efi16")
        let ocDir = efi16.appendingPathComponent("EFI/OC")
        try fm.createDirectory(at: ocDir, withIntermediateDirectories: true)
        let cfgURL = ocDir.appendingPathComponent("config.plist")
        let initialPlist = makeOCPlist(
            exts: [("Lilu.kext", true), ("VirtualSMC.kext", true), ("Garnet.kext", true)],
            resizeApple: 0,
            resizeUefi: 0,
            increasePciBar: true,
            secureBoot: "Default",
            csrHex: "00000000",
            bootArgs: "-v alcid=11 -radvesa npci=0x2000 rdna4-foo=1",
            deleteKeys: []
        )
        try writePlist(initialPlist, to: cfgURL)
        let origSHA = try PayloadVerifier.sha256Hex(fileURL: cfgURL)

        let res16 = try OpenCoreValidator.configure(targetURL: efi16, mode: .full, payloadURL: payloadDir)
        let backupSHA = try PayloadVerifier.sha256Hex(fileURL: URL(fileURLWithPath: res16.backupPath))
        let baselineURL = ocDir.appendingPathComponent(OpenCoreValidator.baselineBackupFilename)
        let baselineSHA = try PayloadVerifier.sha256Hex(fileURL: baselineURL)
        check("OC configure 16g backup + baseline backup preserve original SHA",
              fm.fileExists(atPath: res16.backupPath) && backupSHA == origSHA
              && res16.baselineBackupPath == baselineURL.path && baselineSHA == origSHA)
        check("OC configure 16g copied GarnetPCIBarCompat.kext and GarnetRecover.efi",
              fm.fileExists(atPath: ocDir.appendingPathComponent("Kexts/GarnetPCIBarCompat.kext/Contents/MacOS/GarnetPCIBarCompat").path)
              && fm.fileExists(atPath: ocDir.appendingPathComponent("Tools/GarnetRecover.efi").path)
              && res16.recoverToolInstalledPath != nil)
        check("OC configure 16g valid with 0 warnings", res16.report.valid && res16.report.warnCount == 0)

        let configuredData = try Data(contentsOf: cfgURL)
        let configuredRoot = try PropertyListSerialization.propertyList(from: configuredData, options: [], format: nil) as? [String: Any] ?? [:]
        let preservedSecModel = ((configuredRoot["Misc"] as? [String: Any])?["Security"] as? [String: Any])?["SecureBootModel"] as? String
        check("OC configure preserves existing SecureBootModel without forcing Disabled", preservedSecModel == "Default")
        let miscTools = ((configuredRoot["Misc"] as? [String: Any])?["Tools"] as? [[String: Any]]) ?? []
        let recEntry = miscTools.first { (($0["Path"] as? String) ?? "") == OpenCoreValidator.recoverToolFilename }
        check("OC configure registers GarnetRecover.efi in Misc.Tools",
              (recEntry?["Enabled"] as? Bool) == true && (recEntry?["FullNvramAccess"] as? Bool) == true && (recEntry?["TextMode"] as? Bool) == true)
        let kernelAdd = ((configuredRoot["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
        let compatEntries = kernelAdd.filter { (($0["BundlePath"] as? String) ?? "") == "GarnetPCIBarCompat.kext" }
        let garnetEntry = kernelAdd.first { (($0["BundlePath"] as? String) ?? "") == "Garnet.kext" }
        let liluEnabled = (kernelAdd.first { (($0["BundlePath"] as? String) ?? "") == "Lilu.kext" }?["Enabled"] as? Bool) ?? false
        let smcEnabled = (kernelAdd.first { (($0["BundlePath"] as? String) ?? "") == "VirtualSMC.kext" }?["Enabled"] as? Bool) ?? false
        let nvramAdd = (((configuredRoot["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any]) ?? [:]
        let argsTokens = ((nvramAdd["boot-args"] as? String) ?? "").split(whereSeparator: { $0.isWhitespace }).map(String.init)
        check(
            "OC configure 16g preserves user flags/kexts, disables Garnet.kext, and writes zero Garnet boot-args",
            compatEntries.count == 1 && liluEnabled && smcEnabled && ((garnetEntry?["Enabled"] as? Bool) == false)
                && argsTokens.contains("-v") && argsTokens.contains("alcid=11") && argsTokens.contains("amfi=0x80")
                && !argsTokens.contains(where: { $0.hasPrefix("garnet") })
                && !argsTokens.contains("-radvesa") && !argsTokens.contains("npci=0x2000") && !argsTokens.contains("rdna4-foo=1")
        )

        // 2. Idempotency + baseline backup immutability
        let res16Again = try OpenCoreValidator.configure(targetURL: cfgURL, mode: .full, payloadURL: payloadDir)
        let againRoot = try PropertyListSerialization.propertyList(from: Data(contentsOf: cfgURL), options: [], format: nil) as? [String: Any] ?? [:]
        let againAdd = ((againRoot["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
        let againCompatCount = againAdd.filter { (($0["BundlePath"] as? String) ?? "") == "GarnetPCIBarCompat.kext" }.count
        let againArgs = ((((againRoot["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any])?["boot-args"] as? String ?? "").split(whereSeparator: { $0.isWhitespace }).map(String.init)
        let baselineSHAAfter = try PayloadVerifier.sha256Hex(fileURL: baselineURL)
        check("OC configure 16g is idempotent and preserves pre-Garnet baseline",
              res16Again.report.valid && againCompatCount == 1 && Set(againArgs).count == againArgs.count && baselineSHAAfter == origSHA)

        // 3. Switch to 256 MiB Small-BAR (does not auto-inject npci=0x2000; leaves UEFI.Quirks.ResizeGpuBars untouched)
        let resSmall = try OpenCoreValidator.configure(targetURL: cfgURL, mode: .modeSmall, payloadURL: nil)
        let smallRoot = try PropertyListSerialization.propertyList(from: Data(contentsOf: cfgURL), options: [], format: nil) as? [String: Any] ?? [:]
        let smallAdd = ((smallRoot["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
        let smallCompatEnabled = (smallAdd.first { (($0["BundlePath"] as? String) ?? "") == "GarnetPCIBarCompat.kext" }?["Enabled"] as? Bool) ?? true
        let smallArgs = ((((smallRoot["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any])?["boot-args"] as? String ?? "").split(whereSeparator: { $0.isWhitespace }).map(String.init)
        let smallResizeApple = ((smallRoot["Booter"] as? [String: Any])?["Quirks"] as? [String: Any])?["ResizeAppleGpuBars"] as? Int
        let smallResizeUefi = ((smallRoot["UEFI"] as? [String: Any])?["Quirks"] as? [String: Any])?["ResizeGpuBars"] as? Int
        check(
            "OC configure switches cleanly to small-bar without injecting npci or clobbering UEFI ResizeGpuBars",
            resSmall.report.valid && resSmall.report.warnCount == 0 && !smallCompatEnabled && !smallArgs.contains("garnet-full-bar=1")
                && !smallArgs.contains("npci=0x2000") && smallResizeApple == 0 && smallResizeUefi == -1
        )

        // 3b. Configure bitwise-ORs 0x0003 into csr-active-config, preserving extra user SIP bits (and keeping SSV sealed from 0x0000)
        let csrDir = tempRoot.appendingPathComponent("efi-csr/EFI/OC")
        try fm.createDirectory(at: csrDir, withIntermediateDirectories: true)
        let csrCfgURL = csrDir.appendingPathComponent("config.plist")
        try writePlist(makeOCPlist(resizeApple: 0, resizeUefi: -1, csrHex: "67000000"), to: csrCfgURL)
        let csrRes = try OpenCoreValidator.configure(targetURL: csrCfgURL, mode: .modeSmall, payloadURL: nil)
        let csrRoot = try PropertyListSerialization.propertyList(from: Data(contentsOf: csrCfgURL), options: [], format: nil) as? [String: Any] ?? [:]
        let csrOut = ((((csrRoot["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any])?["csr-active-config"] as? Data)
        check("OC configure preserves existing user CSR bits via bitwise OR 0x0003 (keeps SSV sealed)",
              csrRes.report.valid && csrOut == Data([0x67, 0x00, 0x00, 0x00]))

        // 3c. Existing 0x0803 stays preserved by default, and --seal-ssv clears bit 0x0800 back to 0x0003
        let csrLegacyURL = csrDir.appendingPathComponent("config-legacy-csr.plist")
        try writePlist(makeOCPlist(resizeApple: 0, resizeUefi: -1, csrHex: "67080000"), to: csrLegacyURL)
        let csrLegacyRes = try OpenCoreValidator.configure(targetURL: csrLegacyURL, mode: .modeSmall, payloadURL: nil)
        let csrLegacyRoot = try PropertyListSerialization.propertyList(from: Data(contentsOf: csrLegacyURL), options: [], format: nil) as? [String: Any] ?? [:]
        let csrLegacyOut = ((((csrLegacyRoot["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any])?["csr-active-config"] as? Data)
        check("OC configure preserves existing 0x0867 user bits when sealSSV=false",
              csrLegacyRes.report.valid && csrLegacyOut == Data([0x67, 0x08, 0x00, 0x00]))

        let csrSealRes = try OpenCoreValidator.configure(targetURL: csrLegacyURL, mode: .modeSmall, payloadURL: nil, sealSSV: true)
        let csrSealRoot = try PropertyListSerialization.propertyList(from: Data(contentsOf: csrLegacyURL), options: [], format: nil) as? [String: Any] ?? [:]
        let csrSealOut = ((((csrSealRoot["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any])?["csr-active-config"] as? Data)
        check("OC configure with sealSSV=true clears 0x0800 while preserving remaining user SIP bits",
              csrSealRes.report.valid && csrSealOut == Data([0x67, 0x00, 0x00, 0x00]))

        // 4. Symlink refusal
        let symTarget = tempRoot.appendingPathComponent("real-target.plist")
        try writePlist(makeOCPlist(), to: symTarget)
        let targetPreSHA = try PayloadVerifier.sha256Hex(fileURL: symTarget)
        let symLink = tempRoot.appendingPathComponent("link-config.plist")
        try fm.createSymbolicLink(at: symLink, withDestinationURL: symTarget)
        var refusedSym = false
        do { _ = try OpenCoreValidator.configure(targetURL: symLink, mode: .full, payloadURL: payloadDir) } catch { refusedSym = true }
        let targetPostSHA = try PayloadVerifier.sha256Hex(fileURL: symTarget)
        check("OC configure refuses symlink and leaves target untouched", refusedSym && targetPreSHA == targetPostSHA)

        // 5. Restore from baseline backup + strip-only + preserve Lilu/AMFIAnchor
        let liluDir = ocDir.appendingPathComponent("Kexts/Lilu.kext/Contents/MacOS")
        let amfiDir = ocDir.appendingPathComponent("Kexts/AMFIAnchor.kext/Contents/MacOS")
        try fm.createDirectory(at: liluDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: amfiDir, withIntermediateDirectories: true)
        try Data("lilu".utf8).write(to: liluDir.appendingPathComponent("Lilu"))
        try Data("amfi".utf8).write(to: amfiDir.appendingPathComponent("AMFIAnchor"))
        // The baseline enables these, so they have to exist for it to come back unchanged.
        for name in ["Lilu.kext", "VirtualSMC.kext", "Garnet.kext"] {
            try writeESPKext(name, in: ocDir)
        }

        let restRes = try OpenCoreValidator.restore(targetURL: efi16, backupURL: nil, stripOnly: false)
        let restoredSHA = try PayloadVerifier.sha256Hex(fileURL: cfgURL)
        check("OC restore restores exact baseline SHA and preserves Lilu/AMFIAnchor",
              restoredSHA == origSHA && restRes.restoredFromBackupPath == baselineURL.path
              && !restRes.stripOnly && fm.fileExists(atPath: restRes.preRestoreBackupPath)
              && !fm.fileExists(atPath: ocDir.appendingPathComponent("Kexts/GarnetPCIBarCompat.kext").path)
              && !fm.fileExists(atPath: ocDir.appendingPathComponent("Tools/GarnetRecover.efi").path)
              && fm.fileExists(atPath: ocDir.appendingPathComponent("Kexts/Lilu.kext").path)
              && fm.fileExists(atPath: ocDir.appendingPathComponent("Kexts/AMFIAnchor.kext").path))

        // 5b. Retired legacy *RDNA4*.kext / Navi48*.kext validation, ESP cleanup on configure, and baseline sanitization
        let legacyEFI = tempRoot.appendingPathComponent("efi-legacy-clean")
        let legacyOC = legacyEFI.appendingPathComponent("EFI/OC")
        let legacyKexts = legacyOC.appendingPathComponent("Kexts")
        try fm.createDirectory(at: legacyKexts.appendingPathComponent("LegacyRDNA4.kext/Contents"), withIntermediateDirectories: true)
        try fm.createDirectory(at: legacyKexts.appendingPathComponent("Navi48Accel.kext/Contents"), withIntermediateDirectories: true)
        try Data("<plist version=\"1.0\"><dict><key>CFBundleIdentifier</key><string>com.rdna4.legacy</string></dict></plist>".utf8)
            .write(to: legacyKexts.appendingPathComponent("LegacyRDNA4.kext/Contents/Info.plist"))
        try Data("<plist version=\"1.0\"><dict><key>CFBundleIdentifier</key><string>com.navi48.accelprobe</string></dict></plist>".utf8)
            .write(to: legacyKexts.appendingPathComponent("Navi48Accel.kext/Contents/Info.plist"))
        let legacyCfgURL = legacyOC.appendingPathComponent("config.plist")
        let legacyBaselineURL = legacyOC.appendingPathComponent(OpenCoreValidator.baselineBackupFilename)
        let staleLegacyPlist = makeOCPlist(
            exts: [("Lilu.kext", true), ("LegacyRDNA4.kext", true), ("Navi48Accel.kext", true), ("VirtualSMC.kext", true)],
            resizeApple: -1, resizeUefi: -1, bootArgs: "-v amfi=0x80"
        )
        try writePlist(staleLegacyPlist, to: legacyCfgURL)
        try writePlist(staleLegacyPlist, to: legacyBaselineURL)
        let legacyVal = try OpenCoreValidator.validate(configURL: legacyCfgURL, mode: .full)
        check("OC validate rejects arbitrary enabled *RDNA4*.kext and Navi48*.kext",
              !legacyVal.valid
              && legacyVal.findings.contains { $0.keyPath == "Kernel.Add[LegacyRDNA4.kext]" && $0.severity == .error }
              && legacyVal.findings.contains { $0.keyPath == "Kernel.Add[Navi48Accel.kext]" && $0.severity == .error })
        _ = try OpenCoreValidator.configure(targetURL: legacyEFI, mode: .full, payloadURL: payloadDir)
        let sanitizedBase = try PropertyListSerialization.propertyList(from: Data(contentsOf: legacyBaselineURL), options: [], format: nil) as? [String: Any] ?? [:]
        let sanitizedBaseNames = (((sanitizedBase["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []).map { ($0["BundlePath"] as? String) ?? "" }
        check("OC configure removes retired legacy ESP kexts and sanitizes stale pre-garnet baseline",
              !fm.fileExists(atPath: legacyKexts.appendingPathComponent("LegacyRDNA4.kext").path)
              && !fm.fileExists(atPath: legacyKexts.appendingPathComponent("Navi48Accel.kext").path)
              && !sanitizedBaseNames.contains("LegacyRDNA4.kext")
              && !sanitizedBaseNames.contains("Navi48Accel.kext")
              && sanitizedBaseNames.contains("Lilu.kext")
              && sanitizedBaseNames.contains("VirtualSMC.kext"))

        // Reconfigure then test --strip-only
        _ = try OpenCoreValidator.configure(targetURL: efi16, mode: .full, payloadURL: payloadDir)
        let reconfRoot = try PropertyListSerialization.propertyList(from: Data(contentsOf: cfgURL), options: [], format: nil) as? [String: Any] ?? [:]
        let reconfTools = ((reconfRoot["Misc"] as? [String: Any])?["Tools"] as? [[String: Any]]) ?? []
        let recoverEntry = reconfTools.first(where: { (($0["Path"] as? String) ?? "").contains("GarnetRecover.efi") })
        check("OC configure sets RealPath=true on GarnetRecover.efi so [2] can open the booted ESP",
              (recoverEntry?["RealPath"] as? Bool) == true && (recoverEntry?["FullNvramAccess"] as? Bool) == true)
        let extraGarnetTokens = [
            "garnet-vcn=0", "garnet-vcn-dpg=0", "garnet-vt=0", "garnet-gva=1",
            "garnet-cold-post=1", "garnet-pcie-atomic=0", "garnet-fams2=0", "garnet-mall=0",
            "garnet-dpms=0", "garnet-irq-wait=0", "garnet-vbl-irq=0", "garnet-gfx-cg=0",
            "garnet-det0=0", "garnet-synth-modes=0", "garnet-dcc=0", "garnet-async-compute=0",
            "garnet-watchdog=0", "garnet-webkitgpu=0", "garnet-hpd-recover=0",
            "garnet-idle-dpm=0", "garnet-uclk-pin=1",
            "garnet-vrr=0", "garnet-pat-wc=0", "garnet-jpeg=0", "garnet-mst=0",
            "garnet-dmcub-fw=0", "garnet-gfxoff=0", "garnet-dispclk-lower=0",
            "garnet-multi-display=0", "garnet-mes-umq=0", "garnet-dmubcmd=0"
        ]
        var seededRoot = reconfRoot
        if var nv = seededRoot["NVRAM"] as? [String: Any],
           var nvAdd = nv["Add"] as? [String: Any],
           var boot = nvAdd[OpenCoreValidator.nvramBootGUID] as? [String: Any],
           let curArgs = boot["boot-args"] as? String {
            boot["boot-args"] = curArgs + " " + extraGarnetTokens.joined(separator: " ")
            nvAdd[OpenCoreValidator.nvramBootGUID] = boot
            nv["Add"] = nvAdd
            seededRoot["NVRAM"] = nv
            try writePlist(seededRoot, to: cfgURL)
        }
        let syncedRep = try OpenCoreValidator.validate(configURL: cfgURL, mode: .full)
        check("OC validate reports synced runtime boot-arg warnings and info findings",
              syncedRep.valid
              && syncedRep.findings.contains(where: { $0.severity == .warn && $0.keyPath == "NVRAM.boot-args[garnet-vt]" })
              && syncedRep.findings.contains(where: { $0.severity == .warn && $0.keyPath == "NVRAM.boot-args[garnet-synth-modes]" })
              && syncedRep.findings.contains(where: { $0.severity == .warn && $0.keyPath == "NVRAM.boot-args[garnet-dpms]" })
              && syncedRep.findings.contains(where: { $0.severity == .warn && $0.keyPath == "NVRAM.boot-args[garnet-pcie-atomic]" })
              && syncedRep.findings.contains(where: { $0.severity == .warn && $0.keyPath == "NVRAM.boot-args[garnet-vrr]" })
              && syncedRep.findings.contains(where: { $0.severity == .warn && $0.keyPath == "NVRAM.boot-args[garnet-pat-wc]" })
              && syncedRep.findings.contains(where: { $0.severity == .warn && $0.keyPath == "NVRAM.boot-args[garnet-jpeg]" })
              && syncedRep.findings.contains(where: { $0.severity == .warn && $0.keyPath == "NVRAM.boot-args[garnet-mst]" })
              && syncedRep.findings.contains(where: { $0.severity == .warn && $0.keyPath == "NVRAM.boot-args[garnet-dmcub-fw]" })
              && syncedRep.findings.contains(where: { $0.severity == .warn && $0.keyPath == "NVRAM.boot-args[garnet-gfxoff]" })
              && syncedRep.findings.contains(where: { $0.severity == .warn && $0.keyPath == "NVRAM.boot-args[garnet-dispclk-lower]" })
              && syncedRep.findings.contains(where: { $0.severity == .warn && $0.keyPath == "NVRAM.boot-args[garnet-multi-display]" })
              && syncedRep.findings.contains(where: { $0.severity == .warn && $0.keyPath == "NVRAM.boot-args[garnet-mes-umq]" })
              && syncedRep.findings.contains(where: { $0.severity == .info && $0.keyPath == "NVRAM.boot-args[garnet-dmubcmd]" })
              && syncedRep.findings.contains(where: { $0.severity == .info && $0.keyPath == "NVRAM.boot-args[garnet-gva]" })
              && syncedRep.findings.contains(where: { $0.severity == .info && $0.keyPath == "NVRAM.boot-args[garnet-cold-post]" }))
        if var nv = seededRoot["NVRAM"] as? [String: Any],
           var nvAdd = nv["Add"] as? [String: Any],
           var boot = nvAdd[OpenCoreValidator.nvramBootGUID] as? [String: Any],
           let curArgs = boot["boot-args"] as? String {
            boot["boot-args"] = curArgs.replacingOccurrences(of: "garnet-gva=1", with: "garnet-gva=0")
            nvAdd[OpenCoreValidator.nvramBootGUID] = boot
            nv["Add"] = nvAdd
            var gvaOffRoot = seededRoot
            gvaOffRoot["NVRAM"] = nv
            try writePlist(gvaOffRoot, to: cfgURL)
            let gvaOffRep = try OpenCoreValidator.validate(configURL: cfgURL, mode: .full)
            check("OC validate warns when garnet-gva=0 disables default-ON AppleGVA",
                  gvaOffRep.valid && gvaOffRep.findings.contains(where: { $0.severity == .warn && $0.keyPath == "NVRAM.boot-args[garnet-gva]" }))
            try writePlist(seededRoot, to: cfgURL)
        }
        let killText = OpenCoreValidator.emergencyKillSwitchesText()
        let requiredKillTokens = [
            "garnet-vt=0", "garnet-gva=1", "garnet-cold-post=1", "garnet-pcie-atomic=0",
            "garnet-fams2=0", "garnet-mall=0", "garnet-dpms=0", "garnet-irq-wait=0",
            "garnet-vbl-irq=0", "garnet-gfx-cg=0", "garnet-det0=0", "garnet-synth-modes=0",
            "garnet-gfxoff=0", "garnet-dispclk-lower=0", "garnet-s3=0"
        ]
        check("OC emergencyKillSwitchesText lists all current runtime kill-switches",
              requiredKillTokens.allSatisfy { killText.contains($0) })
        let stripRes = try OpenCoreValidator.restore(targetURL: efi16, backupURL: nil, stripOnly: true)
        let strippedRoot = try PropertyListSerialization.propertyList(from: Data(contentsOf: cfgURL), options: [], format: nil) as? [String: Any] ?? [:]
        let strippedAdd = ((strippedRoot["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
        let strippedTools = ((strippedRoot["Misc"] as? [String: Any])?["Tools"] as? [[String: Any]]) ?? []
        let strippedArgs = ((((strippedRoot["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any])?["boot-args"] as? String ?? "")
        let strippedTokens = Set(strippedArgs.split(whereSeparator: { $0.isWhitespace }).map(String.init))
        let strippedResizeApple = ((strippedRoot["Booter"] as? [String: Any])?["Quirks"] as? [String: Any])?["ResizeAppleGpuBars"] as? Int
        let strippedResizeUefi = ((strippedRoot["UEFI"] as? [String: Any])?["Quirks"] as? [String: Any])?["ResizeGpuBars"] as? Int
        check("OC restore --strip-only removes Garnet kexts/tool/boot-args while keeping user flags, clamping Apple BAR to 256M, and leaving UEFI ResizeGpuBars untouched",
              stripRes.stripOnly
              && !strippedAdd.contains(where: {
                  let b = (($0["BundlePath"] as? String) ?? "")
                  return b == "GarnetPCIBarCompat.kext" || b == "GarnetAnchorInjector.kext"
              })
              && !strippedTools.contains(where: { (($0["Path"] as? String) ?? "").contains("GarnetRecover.efi") })
              && strippedTokens.contains("alcid=11") && !strippedTokens.contains("garnet=1")
              && extraGarnetTokens.allSatisfy { !strippedTokens.contains($0) }
              && strippedResizeApple == 0 && strippedResizeUefi == -1)
        let strippedVars = ((strippedRoot["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any]
        let strippedCSR = (strippedVars?["csr-active-config"] as? Data).map(Array.init) ?? []
        check("OC restore --strip-only names the relaxed security settings it leaves",
              strippedTokens.contains("amfi=0x80") == stripRes.remainingSecuritySettings.contains("amfi=0x80")
              && strippedCSR.contains(where: { $0 != 0 })
                  == stripRes.remainingSecuritySettings.contains(where: { $0.hasPrefix("csr-active-config = ") }),
              detail: "\(stripRes.remainingSecuritySettings)")

        var refusedRestoreSym = false
        do { _ = try OpenCoreValidator.restore(targetURL: symLink) } catch { refusedRestoreSym = true }
        check("OC restore refuses symlink", refusedRestoreSym)

        // 6. AMFIAnchor configure: fail-closed when Lilu.kext missing, then succeed with exact load ordering before AMFIPass
        try writeDummyAnchorInjector(at: payloadDir.appendingPathComponent("optional/GarnetAnchorInjector.kext"))
        let amfiPayloadDir = payloadDir.appendingPathComponent("optional/AMFIAnchor.kext/Contents/MacOS")
        try fm.createDirectory(at: amfiPayloadDir, withIntermediateDirectories: true)
        try Data("<plist version=\"1.0\"><dict><key>CFBundleIdentifier</key><string>org.b00t0x.AMFIAnchor</string><key>CFBundleExecutable</key><string>AMFIAnchor</string><key>CFBundleVersion</key><string>0.1.0</string></dict></plist>".utf8)
            .write(to: payloadDir.appendingPathComponent("optional/AMFIAnchor.kext/Contents/Info.plist"))
        try Data("amfianchor-bin".utf8).write(to: amfiPayloadDir.appendingPathComponent("AMFIAnchor"))

        let efiAnchor = tempRoot.appendingPathComponent("efi-anchor")
        let ocAnchorDir = efiAnchor.appendingPathComponent("EFI/OC")
        try fm.createDirectory(at: ocAnchorDir.appendingPathComponent("Kexts"), withIntermediateDirectories: true)
        let cfgAnchorURL = ocAnchorDir.appendingPathComponent("config.plist")
        try writePlist(
            makeOCPlist(
                exts: [("AMFIPass.kext", true), ("Lilu.kext", true), ("VirtualSMC.kext", true)],
                bootArgs: "-v alcid=11 amfi=0x80"
            ),
            to: cfgAnchorURL
        )
        let preFailSHA = try PayloadVerifier.sha256Hex(fileURL: cfgAnchorURL)
        var failedNoLilu = false
        do { _ = try OpenCoreValidator.configure(targetURL: efiAnchor, mode: .full, amfiMode: .anchor, payloadURL: payloadDir) } catch { failedNoLilu = true }
        let postFailSHA = try PayloadVerifier.sha256Hex(fileURL: cfgAnchorURL)
        check("OC configure --amfi anchor fails closed when Lilu.kext missing on EFI", failedNoLilu && preFailSHA == postFailSHA)

        // Auto-mode without Lilu.kext falls back to .legacy
        let autoLegacyRes = try OpenCoreValidator.configure(targetURL: efiAnchor, mode: .full, amfiMode: nil, payloadURL: payloadDir)
        check("OC configure auto-mode selects legacy when Lilu.kext absent", autoLegacyRes.amfiMode == .legacy && autoLegacyRes.report.valid)

        // Place Lilu.kext (>= 1.7.2) in EFI/OC/Kexts/ and configure in anchor mode (auto-detects .anchor)
        try writeDummyLiluKext(at: ocAnchorDir.appendingPathComponent("Kexts/Lilu.kext"), shortVersion: "1.7.2")
        let anchorRes = try OpenCoreValidator.configure(targetURL: efiAnchor, mode: .full, amfiMode: nil, payloadURL: payloadDir)
        let anchorRoot = try PropertyListSerialization.propertyList(from: Data(contentsOf: cfgAnchorURL), options: [], format: nil) as? [String: Any] ?? [:]
        let anchorAdd = ((anchorRoot["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
        let names = anchorAdd.map { ($0["BundlePath"] as? String) ?? "" }
        let idxLilu = names.firstIndex(of: "Lilu.kext") ?? -1
        let idxAmfi = names.firstIndex(of: "AMFIAnchor.kext") ?? -1
        let idxInj = names.firstIndex(of: "GarnetAnchorInjector.kext") ?? -1
        let idxPass = names.firstIndex(of: "AMFIPass.kext") ?? -1
        let anchorArgs = ((((anchorRoot["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any])?["boot-args"] as? String ?? "")
        check("OC configure AMFIAnchor enforces Lilu -> AMFIAnchor -> GarnetAnchorInjector < AMFIPass and drops amfi=0x80",
              anchorRes.amfiMode == .anchor && anchorRes.report.valid && anchorRes.report.warnCount == 0
              && idxLilu >= 0 && idxLilu < idxAmfi && idxAmfi < idxInj && idxInj < idxPass
              && !anchorArgs.contains("amfi=0x80") && anchorArgs.contains("alcid=11")
              && fm.fileExists(atPath: ocAnchorDir.appendingPathComponent("Kexts/GarnetAnchorInjector.kext/Contents/Info.plist").path)
              && fm.fileExists(atPath: ocAnchorDir.appendingPathComponent("Kexts/AMFIAnchor.kext/Contents/MacOS/AMFIAnchor").path))

        // Restore --strip-only after AMFIAnchor configure removes GarnetAnchorInjector.kext + GarnetPCIBarCompat.kext but preserves Lilu.kext + AMFIAnchor.kext
        let anchorStripRes = try OpenCoreValidator.restore(targetURL: efiAnchor, backupURL: nil, stripOnly: true)
        let anchorStrippedRoot = try PropertyListSerialization.propertyList(from: Data(contentsOf: cfgAnchorURL), options: [], format: nil) as? [String: Any] ?? [:]
        let anchorStrippedAdd = ((anchorStrippedRoot["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
        let anchorStrippedNames = anchorStrippedAdd.map { ($0["BundlePath"] as? String) ?? "" }
        check("OC restore --strip-only on AMFIAnchor EFI removes GarnetAnchorInjector/PCIBarCompat and preserves Lilu/AMFIAnchor",
              anchorStripRes.stripOnly
              && !anchorStrippedNames.contains("GarnetAnchorInjector.kext")
              && !anchorStrippedNames.contains("GarnetPCIBarCompat.kext")
              && anchorStrippedNames.contains("Lilu.kext")
              && anchorStrippedNames.contains("AMFIAnchor.kext")
              && !fm.fileExists(atPath: ocAnchorDir.appendingPathComponent("Kexts/GarnetAnchorInjector.kext").path)
              && fm.fileExists(atPath: ocAnchorDir.appendingPathComponent("Kexts/Lilu.kext").path)
              && fm.fileExists(atPath: ocAnchorDir.appendingPathComponent("Kexts/AMFIAnchor.kext").path))
    }

    static func runDenylistInstallerDiagTests(tempRoot: URL) throws {
        let fm = FileManager.default
        let sysRoot = tempRoot.appendingPathComponent("sysroot")
        try fm.createDirectory(at: sysRoot, withIntermediateDirectories: true)

        // Reuse already-created synthetic payload & kcs by linking or building fresh in subdir
        let iopci = makeIOPCIMachO(uuid: PCIBarCompatCheck.verifiedIOPCIFamilyUUIDs[0].uuid) { body, rel in
            populateValidIOPCIFunc(bytes: &body, textRel: rel, entryHdrOff: 0x3712E)
        }
        let fix = try buildSyntheticKCsAndPayload(root: sysRoot, iopciData: iopci)
        let mock = MockCommandRunner()

        // Create a foreign kext & garnettest binary in sysRoot
        let foreignPath = "/Library/Extensions/VirtualSMC.kext"
        try fm.createDirectory(at: sysRoot.appendingPathComponent("Library/Extensions/VirtualSMC.kext"), withIntermediateDirectories: true)
        mock.foreignAuxKexts = [("as.vit9696.VirtualSMC", foreignPath)]
        try fm.createDirectory(at: sysRoot.appendingPathComponent("Library/KernelCollections"), withIntermediateDirectories: true)
        try Data("preexisting-aux".utf8).write(to: sysRoot.appendingPathComponent("Library/KernelCollections/AuxiliaryKernelExtensions.kc"))

        let env = HostEnvironment(sysRoot: sysRoot, bootKCPath: "/kcs/BootKernelExtensions.kc", systemKCPath: "/kcs/SystemKernelExtensions.kc", runner: mock, effectiveUID: 501)

        // Dry run install (seed icon caches first and confirm dry-run leaves them untouched)
        let iconStoreURL = sysRoot.appendingPathComponent("Library/Caches/com.apple.iconservices.store")
        let iconUserC = sysRoot.appendingPathComponent("private/var/folders/ab/cdef01/C")
        let iconSvcURL = iconUserC.appendingPathComponent("com.apple.iconservices")
        let dockCacheURL = iconUserC.appendingPathComponent("com.apple.dock.iconcache")
        let keepOtherURL = iconUserC.appendingPathComponent("com.apple.keep.other")
        try fm.createDirectory(at: iconStoreURL, withIntermediateDirectories: true)
        try Data("stale-store".utf8).write(to: iconStoreURL.appendingPathComponent("store.bin"))
        try fm.createDirectory(at: iconSvcURL, withIntermediateDirectories: true)
        try Data("stale-user-icon".utf8).write(to: iconSvcURL.appendingPathComponent("icon.bin"))
        try Data("stale-dock-icon".utf8).write(to: dockCacheURL)
        try Data("unrelated-cache".utf8).write(to: keepOtherURL)

        let dryPlan = try SystemDiskInstaller.install(
            payloadURL: fix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: true, verifyCodeSignatures: false, allowNonRootSandbox: true),
            env: env
        )
        check("Installer dryRun=true does not write Garnet.kext", dryPlan.dryRun && !fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/Extensions/Garnet.kext").path))
        check("Installer dryRun preserves foreign kext list", dryPlan.preservedForeignAuxKexts.count == 1)
        check("Installer dryRun leaves icon caches intact", fm.fileExists(atPath: iconStoreURL.path) && fm.fileExists(atPath: iconSvcURL.path) && fm.fileExists(atPath: dockCacheURL.path))

        // Seed retired com.garnet.native / activate-native.sh / publish-metal to confirm upgrade cleanup
        try fm.createDirectory(at: sysRoot.appendingPathComponent("Library/LaunchDaemons"), withIntermediateDirectories: true)
        try fm.createDirectory(at: sysRoot.appendingPathComponent("Library/Application Support/Garnet/native"), withIntermediateDirectories: true)
        try Data("retired-plist\n".utf8).write(to: sysRoot.appendingPathComponent("Library/LaunchDaemons/com.garnet.native.plist"))
        try Data("retired-act\n".utf8).write(to: sysRoot.appendingPathComponent("Library/Application Support/Garnet/native/activate-native.sh"))
        try Data("retired-pub\n".utf8).write(to: sysRoot.appendingPathComponent("Library/Application Support/Garnet/native/publish-metal"))

        let defaultInstallOpts = InstallOptions()
        check("InstallOptions defaults installVulkanICD to true", defaultInstallOpts.installVulkanICD)
        check("InstallOptions.resolveInstallVulkanICD defaults true, honors --without-vulkan, accepts --with-vulkan, rejects conflict",
              InstallOptions.resolveInstallVulkanICD(withVulkan: false, withoutVulkan: false) == true
              && InstallOptions.resolveInstallVulkanICD(withVulkan: true, withoutVulkan: false) == true
              && InstallOptions.resolveInstallVulkanICD(withVulkan: false, withoutVulkan: true) == false
              && InstallOptions.resolveInstallVulkanICD(withVulkan: true, withoutVulkan: true) == nil)

        // Real sandbox install (explicitly disabling Vulkan ICD, with self-contained garnetctl binary)
        let mockSelfCLI = tempRoot.appendingPathComponent("garnetctl")
        try Data("#!/bin/sh\nexit 0\n".utf8).write(to: mockSelfCLI)
        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: mockSelfCLI.path)
        let strikeURL = sysRoot.appendingPathComponent(DiagnosticsManager.bootWatchdogDiskStrikeRelPath)
        try Data("2\n".utf8).write(to: strikeURL)
        // A read-only folder in the payload must not keep the private copy from being removed.
        let readOnlyFolder = fix.payloadDir.appendingPathComponent("variants").path
        try fm.setAttributes([.posixPermissions: 0o555], ofItemAtPath: readOnlyFolder)
        // The payload folder belongs to the user: files changed there after the verification must not be installed.
        let rootRunFiles = ["com.garnet.recovery.plist": "Library/LaunchDaemons/com.garnet.recovery.plist",
                            "recover-uninstall.sh": "Library/Application Support/Garnet/native/recover-uninstall.sh"]
        var verifiedFiles: [String: Data] = [:]
        for name in rootRunFiles.keys {
            verifiedFiles[name] = try Data(contentsOf: fix.payloadDir.appendingPathComponent(name))
        }
        let logsDirURL = sysRoot.appendingPathComponent(String(GarnetPaths.logsDir.dropFirst()))
        try fm.createDirectory(at: logsDirURL, withIntermediateDirectories: true)
        try fm.setAttributes([.posixPermissions: 0o744], ofItemAtPath: logsDirURL.path) // as launchd creates it
        var changedDuringInstall = false
        mock.onKmutilCreate = {
            for name in rootRunFiles.keys {
                try? Data("attacker".utf8).write(to: fix.payloadDir.appendingPathComponent(name))
            }
            changedDuringInstall = true
        }
        let instRes = try SystemDiskInstaller.install(
            payloadURL: fix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true, selfContainedCLIURL: mockSelfCLI),
            env: env
        )
        mock.onKmutilCreate = nil
        check("Installer ignores payload files changed after verification", changedDuringInstall
              && rootRunFiles.allSatisfy { (try? Data(contentsOf: sysRoot.appendingPathComponent($1))) == verifiedFiles[$0] })
        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: readOnlyFolder)
        let leftBehind = try fm.contentsOfDirectory(atPath: fm.temporaryDirectory.path).filter { $0.hasPrefix(".garnet-payload-") }
        check("Installer removes its private payload copy", leftBehind.isEmpty)
        for (name, data) in verifiedFiles { try data.write(to: fix.payloadDir.appendingPathComponent(name)) }
        check("Installer executed", instRes.executed && !instRes.vulkanICDInstalled)
        let logsDirMode = try fm.attributesOfItem(atPath: logsDirURL.path)[.posixPermissions] as? Int
        check("Installer lets normal users reach the logs", logsDirMode == 0o755)
        check("Installer clears the disk watchdog strikes of the previous install",
              !fm.fileExists(atPath: strikeURL.path))
        check("Installer removes retired com.garnet.native.plist, activate-native.sh, and publish-metal on upgrade",
              !fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/LaunchDaemons/com.garnet.native.plist").path)
              && !fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/Application Support/Garnet/native/activate-native.sh").path)
              && !fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/Application Support/Garnet/native/publish-metal").path))
        check("Installer stages com.garnet.recovery.plist, recover-uninstall.sh, and self-contained garnetctl",
              fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/LaunchDaemons/com.garnet.recovery.plist").path)
              && fm.isExecutableFile(atPath: sysRoot.appendingPathComponent("Library/Application Support/Garnet/native/recover-uninstall.sh").path)
              && fm.isExecutableFile(atPath: sysRoot.appendingPathComponent("Library/Application Support/Garnet/native/garnetctl").path))
        check("Installer clears macOS icon caches and preserves unrelated files",
              !fm.fileExists(atPath: iconStoreURL.path)
              && !fm.fileExists(atPath: iconSvcURL.path)
              && !fm.fileExists(atPath: dockCacheURL.path)
              && fm.fileExists(atPath: keepOtherURL.path)
              && instRes.message.contains("cleared 3 macOS icon cache"))
        check("Garnet.kext & GarnetAccel.kext installed", fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/Extensions/Garnet.kext/Contents/Info.plist").path) && fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/Extensions/GarnetAccel.kext/Contents/Info.plist").path))
        check("GarnetPCIBarCompat.kext NEVER placed in /Library/Extensions", !fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/Extensions/GarnetPCIBarCompat.kext").path))
        check("Vulkan ICD omitted when installVulkanICD=false", !fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/Vulkan/icd.d/radeon_icd.x86_64.json").path))
        check("GarnetMetal.bundle extracted without bundled Vulkan and standalone RADV installed",
              fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/GarnetMetal").path)
              && !fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib").path)
              && fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib").path))
        let kextChmodIdx = mock.calls.firstIndex(where: {
            $0.exe == "/bin/chmod"
            && $0.args.count == 5
            && $0.args[0] == "-R" && $0.args[1] == "go-w,a+rX"
            && $0.args[2].hasSuffix("/Library/Extensions/Garnet.kext")
            && $0.args[3].hasSuffix("/Library/Extensions/GarnetHDAU.kext")
            && $0.args[4].hasSuffix("/Library/Extensions/GarnetAccel.kext")
        })
        let kmCreateIdx = mock.calls.firstIndex(where: {
            $0.exe == "/usr/bin/kmutil" && $0.args.first == "create"
        })
        let metalChmodIdx = mock.calls.firstIndex(where: {
            $0.exe == "/bin/chmod"
            && $0.args.count == 3
            && $0.args[0] == "-R" && $0.args[1] == "go-w,a+rX"
            && $0.args[2].hasSuffix("/Library/GPUBundles/GarnetMetal.bundle")
        })
        check("Installer enforces go-w,a+rX (o+r) permissions on kexts before kmutil create and on GarnetMetal.bundle after kmutil create",
              kextChmodIdx != nil && kmCreateIdx != nil && metalChmodIdx != nil
              && (kextChmodIdx ?? Int.max) < (kmCreateIdx ?? -1)
              && (kmCreateIdx ?? Int.max) < (metalChmodIdx ?? -1))

        // Denylist persistence + upgrade test
        let mockApp = tempRoot.appendingPathComponent("MockHeavyApp.app")
        try fm.createDirectory(at: mockApp.appendingPathComponent("Contents"), withIntermediateDirectories: true)
        try """
        <?xml version="1.0" encoding="UTF-8"?>
        <plist version="1.0"><dict>
        <key>CFBundleIdentifier</key><string>com.example.VeryLongAppIdentifierBeyondSixteenChars</string>
        <key>CFBundleExecutable</key><string>HeavyProc</string>
        </dict></plist>
        """.write(to: mockApp.appendingPathComponent("Contents/Info.plist"), atomically: true, encoding: .utf8)

        let (meta, _) = try DenylistManager.addAppBundle(at: mockApp, env: env)
        check("Denylist extracted long bundle id", meta.bundleIdentifier == "com.example.VeryLongAppIdentifierBeyondSixteenChars")
        check("Denylist called live garnettest appdeny add", mock.calls.contains(where: { $0.exe.hasSuffix("garnettest") && $0.args == ["accel", "appdeny", "add", "HeavyProc"] }))

        // Refuses WindowServer & control chars
        var refusedWS = false
        do { _ = try DenylistManager.add(kind: .proc, value: "WindowServer", env: env) } catch DenylistError.protectedTarget { refusedWS = true } catch {}
        check("Denylist refuses WindowServer", refusedWS)
        var refusedNL = false
        do { _ = try DenylistManager.add(kind: .proc, value: "Bad\nName", env: env) } catch DenylistError.invalidEntry { refusedNL = true } catch {}
        check("Denylist refuses newline in proc name", refusedNL)

        // Upgrade preserving custom denylist & enabling optional Vulkan ICD
        let upgRes = try SystemDiskInstaller.install(
            payloadURL: fix.payloadDir,
            options: InstallOptions(installVulkanICD: true, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true),
            env: env
        )
        check("Upgrade preserves denylist", upgRes.denylistPreservedOnUpgrade && upgRes.vulkanICDInstalled)
        let loadedAfterUpg = try DenylistManager.load(env: env)
        check("Custom bundle entry survived upgrade", loadedAfterUpg.contains(where: { $0.kind == .bundle && $0.value == "com.example.VeryLongAppIdentifierBeyondSixteenChars" }))
        check("Vulkan ICD & radv-app installed when enabled", fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/Vulkan/icd.d/radeon_icd.x86_64.json").path) && fm.isExecutableFile(atPath: sysRoot.appendingPathComponent("usr/local/bin/radv-app").path))

        // Rollback test on injected kmutil failure (mark manifest temporarily to confirm restore!)
        let manifestSysURL = sysRoot.appendingPathComponent("Library/Application Support/Garnet/native/MANIFEST.txt")
        let sentinelText = try String(contentsOf: manifestSysURL, encoding: .utf8) + "# SENTINEL_PRE_ROLLBACK\n"
        try sentinelText.write(to: manifestSysURL, atomically: true, encoding: .utf8)
        mock.failKmutilCreate = true
        var rolledBackErr = false
        do {
            _ = try SystemDiskInstaller.install(
                payloadURL: fix.payloadDir,
                options: InstallOptions(installVulkanICD: true, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true),
                env: env
            )
        } catch SystemInstallError.kmutilFailed {
            rolledBackErr = true
        }
        mock.failKmutilCreate = false
        let postRollbackText = try String(contentsOf: manifestSysURL, encoding: .utf8)
        check("Transactional rollback triggered and restored MANIFEST", rolledBackErr && postRollbackText.contains("# SENTINEL_PRE_ROLLBACK"))

        // Export GarnetPCIBarCompat & GarnetRecover.efi & AMFIAnchor artifacts
        let expDir = tempRoot.appendingPathComponent("exported-oc")
        let expKext = try SystemDiskInstaller.exportPCIBarCompat(fromPayload: fix.payloadDir, toDestination: expDir)
        let expEFI = try SystemDiskInstaller.exportRecoverEFI(fromPayload: fix.payloadDir, toDestination: expDir)
        check("Exported GarnetPCIBarCompat.kext and GarnetRecover.efi",
              fm.fileExists(atPath: expKext.appendingPathComponent("Contents/Info.plist").path)
              && fm.fileExists(atPath: expEFI.path))

        // Status & sanitized diagnostics export (including AMFIAnchor ioreg and recovery-complete notice)
        mock.amfiAnchorIoreg = """
        +-o AMFIAnchor  <class AMFIAnchor>
          {
            "InstallStatus" = 1
            "AnchorReady" = Yes
            "LoadedAnchors" = ("org.garnet.code-signing")
          }
        """
        let recNoticeURL = sysRoot.appendingPathComponent("Library/Logs/Garnet/recovery-complete.txt")
        try Data("Recovery uninstall succeeded at 2026-11-26T17:00:00Z\n".utf8).write(to: recNoticeURL)
        let st = DiagnosticsManager.collectStatus(env: env)
        check("Status parses driver/BAR/compat/denylist/BootState/SMU verified + AMFIAnchor + recovery notice",
              st.driverLoaded && st.accelLoaded && st.pciBarCompatLoaded && st.bar0CurrentMB == 16384
              && st.bootState == "ARMED" && st.bootReason == "ok" && st.bootTimings == "hold=45ms"
              && st.iopciCompatMatchMode == "exact-uuid" && st.vulkanInstalled && !st.videoToolboxBridgeInstalled && st.denylistCount >= 2
              && st.smuDriverIfVersion == "0x33" && st.smuTelemetryState == .verified
              && st.amfiAnchorLoaded && st.amfiAnchorInstallStatus == 1 && st.amfiAnchorReady && st.garnetAnchorLoaded
              && (st.recoveryCompleteNotice?.contains("Recovery uninstall succeeded") == true))
        try? fm.removeItem(at: recNoticeURL)
        mock.amfiAnchorIoreg = ""

        // SMU UNVERIFIED detection via ioreg (non-root Garnet.app path)
        mock.garnetDriverIoreg = "\"ReBAR,BAR0,CurrentMB\" = 16384\n\"Garnet,DisplayPrimaryStatus\" = \"enabled\"\n\"SMU,DriverIfVersion\" = 52\n\"SMU,MetricsLayoutVerified\" = No\n\"SMU,MetricsValuesPlausible\" = No"
        let stUnver = DiagnosticsManager.collectStatus(env: env)
        check("Non-root status detects SMU UNVERIFIED and failed range check from ioreg", stUnver.smuDriverIfVersion == "0x34" && stUnver.smuTelemetryState == .unverified && stUnver.smuMetricsPlausible == false)

        // SMU UNVERIFIED detection via garnettest metrics output (root CLI path)
        mock.garnetDriverIoreg = "\"ReBAR,BAR0,CurrentMB\" = 16384\n\"Garnet,DisplayPrimaryStatus\" = \"enabled\""
        mock.garnetTestMetricsStdout = """
        !! firmware driver-interface version 0x35 is newer than the layout this
        !! build decodes; values are UNVERIFIED (range check: passed)
        clocks  gfx 1000 MHz  soc 1000 MHz  mem 1250 MHz  fclk 1800 MHz
        """
        let rootEnv = HostEnvironment(sysRoot: sysRoot, bootKCPath: "/kcs/BootKernelExtensions.kc", systemKCPath: "/kcs/SystemKernelExtensions.kc", runner: mock, effectiveUID: 0)
        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: sysRoot.appendingPathComponent("Library/Application Support/Garnet/native/garnettest").path)
        let stRootUnver = DiagnosticsManager.collectStatus(env: rootEnv)
        check("Root status detects SMU UNVERIFIED from garnettest metrics", stRootUnver.smuDriverIfVersion == "0x35" && stRootUnver.smuTelemetryState == .unverified && stRootUnver.smuMetricsPlausible == true)

        let parsedFail = DiagnosticsManager.parseSmuMetricsOutput("!! firmware driver-interface version 0x36 is newer than the layout this\n!! build decodes; values are UNVERIFIED (range check: FAILED)\n")
        check("parseSmuMetricsOutput detects UNVERIFIED with FAILED range check", parsedFail.driverIfVersion == "0x36" && parsedFail.layoutVerified == false && parsedFail.valuesPlausible == false)

        // Root garnetctl status must preserve ioreg SMU,MetricsValuesPlausible = No even when garnettest metrics prints no UNVERIFIED banner
        mock.garnetDriverIoreg = "\"ReBAR,BAR0,CurrentMB\" = 16384\n\"Garnet,DisplayPrimaryStatus\" = \"enabled\"\n\"SMU,DriverIfVersion\" = 51\n\"SMU,MetricsLayoutVerified\" = Yes\n\"SMU,MetricsValuesPlausible\" = No"
        mock.garnetTestMetricsStdout = "clocks  gfx 3200 MHz  soc 1200 MHz  mem 1250 MHz  fclk 1800 MHz\n"
        let stRootImplaus = DiagnosticsManager.collectStatus(env: rootEnv)
        check("Root status preserves ioreg SMU,MetricsValuesPlausible = No", stRootImplaus.smuTelemetryState == .unverified && stRootImplaus.smuMetricsPlausible == false)

        mock.garnetDriverIoreg = "\"ReBAR,BAR0,CurrentMB\" = 8192\n\"Garnet,DisplayPrimaryStatus\" = \"enabled\""
        let st8g = DiagnosticsManager.collectStatus(env: env)
        check("Status parses 8 GiB BAR0 CurrentMB and unavailable SMU", st8g.bar0CurrentMB == 8192 && st8g.smuTelemetryState == .unavailable && st8g.smuDriverIfVersion == nil)
        mock.garnetDriverIoreg = "\"ReBAR,BAR0,CurrentMB\" = 16384\n\"Garnet,DisplayPrimaryStatus\" = \"enabled\"\n\"Garnet,BootState\" = \"ARMED\"\n\"Garnet,BootReason\" = \"ok\"\n\"Garnet,BootTimings\" = \"hold=45ms\"\n\"SMU,DriverIfVersion\" = 51\n\"SMU,MetricsLayoutVerified\" = Yes"
        try fm.createDirectory(at: sysRoot.appendingPathComponent("Library/Logs/Garnet"), withIntermediateDirectories: true)
        try fm.createDirectory(at: sysRoot.appendingPathComponent("Library/Logs/GarnetTranslate"), withIntermediateDirectories: true)
        try fm.createDirectory(at: sysRoot.appendingPathComponent("Library/Logs/RDNA4"), withIntermediateDirectories: true)
        try fm.createDirectory(at: sysRoot.appendingPathComponent("Library/Logs/RDNA4Translate"), withIntermediateDirectories: true)
        try Data("native\n".utf8).write(to: sysRoot.appendingPathComponent("Library/Application Support/Garnet/native/profile"))
        try Data("translate stderr ok\n".utf8).write(to: sysRoot.appendingPathComponent("Library/Logs/GarnetTranslate/translate.stderr"))
        let diagSecretTarget = tempRoot.appendingPathComponent("diag-secret.txt")
        try Data("DO_NOT_LEAK_SYMLINK\n".utf8).write(to: diagSecretTarget)
        try fm.createSymbolicLink(at: sysRoot.appendingPathComponent("Library/Logs/RDNA4Translate/translate.stderr"), withDestinationURL: diagSecretTarget)
        let vtBridgeSysURL = sysRoot.appendingPathComponent("Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/libgarnetvt.dylib")
        try Data("dummy-vt-dylib".utf8).write(to: vtBridgeSysURL)
        check("Status detects installed VideoToolbox bridge regular file", DiagnosticsManager.collectStatus(env: env).videoToolboxBridgeInstalled)

        // VerifyManager checks: native ARMED pass (integer 1 and boolean Yes/true), headless pass/fail, FAILED/SKIPPED remedies, --vm-load-only
        let verOk = VerifyManager.run(vmLoadOnly: false, env: env)
        check("VerifyManager passes on healthy ARMED direct-PCI desktop", verOk.passed && verOk.bootState == "ARMED" && verOk.remedies.isEmpty)

        mock.accelIoreg = "+-o GarnetAccelerator  <class GarnetAccelerator>\n  \"Garnet,DisplayActive\" = Yes\n"
        let verBoolYes = VerifyManager.run(vmLoadOnly: false, env: env)
        let dispCheckYes = verBoolYes.checks.first(where: { $0.name == "Accelerator DisplayActive" })
        check("VerifyManager passes when Garnet,DisplayActive is OSBoolean Yes",
              verBoolYes.passed && dispCheckYes?.passed == true && dispCheckYes?.detail == "Garnet,DisplayActive=Yes")

        mock.accelIoreg = "+-o GarnetAccelerator  <class GarnetAccelerator>\n  \"Garnet,DisplayActive\" = true\n"
        let verBoolTrue = VerifyManager.run(vmLoadOnly: false, env: env)
        check("VerifyManager passes when Garnet,DisplayActive is boolean true", verBoolTrue.passed)

        mock.accelIoreg = "+-o GarnetAccelerator  <class GarnetAccelerator>\n  \"Garnet,DisplayActive\" = No\n"
        let verBoolNoArmed = VerifyManager.run(vmLoadOnly: false, env: env)
        check("VerifyManager fails ARMED when Garnet,DisplayActive is No",
              !verBoolNoArmed.passed
              && verBoolNoArmed.checks.first(where: { $0.name == "Accelerator DisplayActive" })?.passed == false)

        mock.garnetDriverIoreg = "\"Garnet,BootState\" = \"READY_HEADLESS\"\n\"Garnet,BootReason\" = \"disp-off\""
        mock.accelIoreg = "+-o GarnetAccelerator  <class GarnetAccelerator>\n  \"Garnet,DisplayActive\" = No\n"
        mock.agdcIoreg = ""
        mock.bootArgsSysctl = "amfi=0x80 garnet-metal-disp=0\n"
        let verHeadlessBoolNo = VerifyManager.run(vmLoadOnly: false, env: env)
        check("VerifyManager passes READY_HEADLESS with OSBoolean No DisplayActive", verHeadlessBoolNo.passed)

        mock.accelIoreg = "+-o GarnetAccelerator  <class GarnetAccelerator>\n  \"Garnet,DisplayActive\" = 0\n"
        let verHeadlessOk = VerifyManager.run(vmLoadOnly: false, env: env)
        check("VerifyManager passes READY_HEADLESS when garnet-metal-disp=0 is set", verHeadlessOk.passed)
        mock.bootArgsSysctl = "amfi=0x80\n"
        let verHeadlessFail = VerifyManager.run(vmLoadOnly: false, env: env)
        check("VerifyManager fails READY_HEADLESS without garnet-metal-disp=0", !verHeadlessFail.passed)

        mock.garnetDriverIoreg = "\"Garnet,BootState\" = \"FAILED\"\n\"Garnet,BootReason\" = \"accel\""
        let verFailAccel = VerifyManager.run(vmLoadOnly: false, env: env)
        check("VerifyManager emits layout-variant remedy for FAILED:accel", !verFailAccel.passed && verFailAccel.remedies.contains(where: { $0.contains("IOAcceleratorFamily2") }))

        mock.garnetDriverIoreg = "\"Garnet,BootState\" = \"FAILED\"\n\"Garnet,BootReason\" = \"hold-timeout\""
        let verFailHold = VerifyManager.run(vmLoadOnly: false, env: env)
        check("VerifyManager emits hold-timeout remedy", !verFailHold.passed && verFailHold.remedies.contains(where: { $0.contains("timed out") }))

        mock.garnetDriverIoreg = "\"Garnet,BootState\" = \"SKIPPED\"\n\"Garnet,BootReason\" = \"metal\""
        let verSkipped = VerifyManager.run(vmLoadOnly: false, env: env)
        check("VerifyManager emits boot-arg/watchdog remedy for SKIPPED", !verSkipped.passed && verSkipped.remedies.contains(where: { $0.contains("watchdog") }))

        check("VerifyManager rejects nested non-direct-PCI GarnetAccelerator", !VerifyManager.hasDirectPCIAccelerator(pciIoreg: "+-o GFX0@0 <class IOPCIDevice>\n  +-o GarnetDriver <class GarnetDriver>\n    +-o GarnetAccelerator <class GarnetAccelerator>\n"))

        mock.cpuFeatures = "FPU VME VMM AVX1.0 FMA F16C MOVBE POPCNT OSXSAVE"
        let verVmOk = VerifyManager.run(vmLoadOnly: true, env: env)
        check("VerifyManager --vm-load-only passes in VM with kmutil + bundle-check", verVmOk.passed && verVmOk.mode == "vm-load-only")
        mock.cpuFeatures = "FPU VME DE PSE AVX1.0 FMA F16C MOVBE POPCNT OSXSAVE"
        let verVmBare = VerifyManager.run(vmLoadOnly: true, env: env)
        check("VerifyManager --vm-load-only fails on bare metal", !verVmBare.passed)

        // Restore healthy mock state before diagnostics capture
        mock.garnetDriverIoreg = "\"ReBAR,BAR0,CurrentMB\" = 16384\n\"Garnet,DisplayPrimaryStatus\" = \"enabled\"\n\"Garnet,BootState\" = \"ARMED\"\n\"SMU,DriverIfVersion\" = 51\n\"SMU,MetricsLayoutVerified\" = Yes"
        mock.accelIoreg = "+-o GarnetAccelerator  <class GarnetAccelerator>\n  \"Garnet,DisplayActive\" = 1\n"
        mock.agdcIoreg = "+-o GarnetAGDC  <class AppleGraphicsDeviceControl, id 0x100000102>\n"

        let diagOut = tempRoot.appendingPathComponent("diag.tar.gz")
        _ = try DiagnosticsManager.exportSanitizedDiagnostics(
            toArchive: diagOut,
            env: env,
            payloadURL: fix.payloadDir,
            appActionLog: "UI action log /Users/\(NSUserName())/test\n"
        )
        check("Diagnostics archive created", fm.fileExists(atPath: diagOut.path))
        let diagExtract = tempRoot.appendingPathComponent("diag-extract")
        try fm.createDirectory(at: diagExtract, withIntermediateDirectories: true)
        let untarDiag = ProcessCommandRunner().run("/usr/bin/tar", ["-xzf", diagOut.path, "-C", diagExtract.path])
        let expectedDiagFiles = [
            "capture-summary.txt", "system-info.txt", "activation-state.txt",
            "translate.stderr", "launchctl-com.garnet.native-translate.txt",
            "ioreg-accel-display.txt", "displays.txt", "processes.txt", "power-sleep.txt",
            "kernel-logs-15m.txt", "unified-logs-30m.txt", "boot-history-24h.txt",
            "garnet-nvram.txt", "diagnostic-reports.txt", "app-action-log.txt"
        ]
        let allDiagFilesPresent = expectedDiagFiles.allSatisfy { fm.fileExists(atPath: diagExtract.appendingPathComponent($0).path) }
        let noRetiredDiagFiles = !fm.fileExists(atPath: diagExtract.appendingPathComponent("native-activation.stdout").path)
            && !fm.fileExists(atPath: diagExtract.appendingPathComponent("launchctl-com.garnet.native.txt").path)
        let noSymlinkLog = !fm.fileExists(atPath: diagExtract.appendingPathComponent("legacy-translate.stderr").path)
        let activationText = (try? String(contentsOf: diagExtract.appendingPathComponent("activation-state.txt"), encoding: .utf8)) ?? ""
        let actionLogText = (try? String(contentsOf: diagExtract.appendingPathComponent("app-action-log.txt"), encoding: .utf8)) ?? ""
        let displaysText = (try? String(contentsOf: diagExtract.appendingPathComponent("displays.txt"), encoding: .utf8)) ?? ""
        let psText = (try? String(contentsOf: diagExtract.appendingPathComponent("processes.txt"), encoding: .utf8)) ?? ""
        check("Diagnostics bundle captures expanded logs, omits retired activation artifacts, and skips symlinked logs",
              untarDiag.exitCode == 0 && allDiagFilesPresent && noRetiredDiagFiles && noSymlinkLog
              && activationText.contains("\(GarnetPaths.videoToolboxBridgePath): file")
              && !actionLogText.contains("/Users/\(NSUserName())/")
              && !displaysText.contains("11111111-2222-3333-4444-555555555555")
              && psText.contains("WindowServer") && !psText.contains("unrelated"))

        let rootDiagOut = tempRoot.appendingPathComponent("diag-root.tar.gz")
        _ = try DiagnosticsManager.exportSanitizedDiagnostics(toArchive: rootDiagOut, env: rootEnv, payloadURL: fix.payloadDir)
        let rootDiagExtract = tempRoot.appendingPathComponent("diag-root-extract")
        try fm.createDirectory(at: rootDiagExtract, withIntermediateDirectories: true)
        _ = ProcessCommandRunner().run("/usr/bin/tar", ["-xzf", rootDiagOut.path, "-C", rootDiagExtract.path])
        check("Root diagnostics bundle captures garnettest outputs",
              fm.fileExists(atPath: rootDiagExtract.appendingPathComponent("garnettest-info.txt").path)
              && fm.fileExists(atPath: rootDiagExtract.appendingPathComponent("garnettest-log.txt").path)
              && fm.fileExists(atPath: rootDiagExtract.appendingPathComponent("garnettest-metrics.txt").path)
              && fm.fileExists(atPath: rootDiagExtract.appendingPathComponent("garnettest-pipestat.txt").path)
              && fm.fileExists(atPath: rootDiagExtract.appendingPathComponent("garnettest-vcnctl-status.txt").path))

        let defaultDiagName = DiagnosticsManager.defaultDiagnosticsArchiveURL(in: tempRoot).lastPathComponent
        check("Default diagnostics filename matches garnet-diagnostics-*.tar.gz",
              defaultDiagName.hasPrefix("garnet-diagnostics-") && defaultDiagName.hasSuffix(".tar.gz"))

        let scrubbed = DiagnosticsManager.sanitizeText("IOPlatformSerialNumber = \"C02FAKE12345\"\nHardware UUID: 11111111-2222-3333-4444-555555555555\nSerial Number (system): C02FAKE999\npath=/Users/\(NSUserName())/foo\nsudo=/Users/alice/bar\nshared=/Users/Shared/Garnet/cxroot-501\n")
        check("Sanitizer strips serial, hardware UUID, username & sudo user paths while preserving /Users/Shared",
              !scrubbed.contains("C02FAKE12345") && !scrubbed.contains("C02FAKE999")
              && !scrubbed.contains("11111111-2222-3333-4444-555555555555")
              && scrubbed.contains("REDACTED HARDWARE IDENTIFIER")
              && !scrubbed.contains("/Users/\(NSUserName())/")
              && !scrubbed.contains("/Users/alice/")
              && scrubbed.contains("/Users/Shared/Garnet/cxroot-501"))

        // Re-seed icon caches + a symlinked icon cache target before uninstall to verify cleanup & symlink safety
        try fm.createDirectory(at: iconStoreURL, withIntermediateDirectories: true)
        try fm.createDirectory(at: iconSvcURL, withIntermediateDirectories: true)
        try Data("stale-dock-before-uninstall".utf8).write(to: dockCacheURL)
        let symRealTarget = tempRoot.appendingPathComponent("do-not-delete-via-symlink.txt")
        try Data("protected".utf8).write(to: symRealTarget)
        let symIconDir = sysRoot.appendingPathComponent("private/var/folders/zz/yy/C")
        try fm.createDirectory(at: symIconDir, withIntermediateDirectories: true)
        try fm.createSymbolicLink(at: symIconDir.appendingPathComponent("com.apple.dock.iconcache"), withDestinationURL: symRealTarget)

        // Uninstall preserving foreign kext & denylist + self-bootout guard check
        let defaultBootouts = SystemDiskInstaller.bootoutLabelsForUninstall(skipRecoveryDaemonBootout: false, environment: [:])
        let skipFlagBootouts = SystemDiskInstaller.bootoutLabelsForUninstall(skipRecoveryDaemonBootout: true, environment: [:])
        let skipEnvBootouts = SystemDiskInstaller.bootoutLabelsForUninstall(skipRecoveryDaemonBootout: false, environment: ["GARNET_RECOVERY_DAEMON": "1"])
        check("Uninstall bootout filter protects com.garnet.recovery during recovery daemon run",
              defaultBootouts.contains("com.garnet.recovery")
              && !skipFlagBootouts.contains("com.garnet.recovery") && skipFlagBootouts.contains("com.garnet.native")
              && !skipEnvBootouts.contains("com.garnet.recovery") && skipEnvBootouts.contains("com.garnet.native-translate"))

        let foreignICDURL = sysRoot.appendingPathComponent("Library/Vulkan/icd.d/other_icd.json")
        try fm.createDirectory(at: foreignICDURL.deletingLastPathComponent(), withIntermediateDirectories: true)
        try Data("{}".utf8).write(to: foreignICDURL)
        let unRes = try SystemDiskInstaller.uninstall(
            options: UninstallOptions(removeDenylist: false, dryRun: false, allowNonRootSandbox: true, skipRecoveryDaemonBootout: true),
            env: env
        )
        check("Uninstall keeps another vendor's Vulkan driver file and removes the empty directories",
              fm.fileExists(atPath: foreignICDURL.path)
              && !fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/Vulkan/icd.d/radeon_icd.x86_64.json").path)
              && !fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/Vulkan/lib").path))
        try fm.removeItem(at: sysRoot.appendingPathComponent("Library/Vulkan"))
        check("Uninstall removed Garnet.kext, recovery daemon, self-contained garnetctl & preserved foreign AuxKC",
              unRes.executed && !unRes.auxKCRemoved && unRes.preservedForeignAuxKexts.count == 1
              && !fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/Extensions/Garnet.kext").path)
              && !fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/LaunchDaemons/com.garnet.recovery.plist").path)
              && !fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/Application Support/Garnet/native/recover-uninstall.sh").path)
              && !fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/Application Support/Garnet/native/garnetctl").path))
        check("Uninstall clears macOS icon caches and never deletes symlink targets",
              !fm.fileExists(atPath: iconStoreURL.path)
              && !fm.fileExists(atPath: iconSvcURL.path)
              && !fm.fileExists(atPath: dockCacheURL.path)
              && fm.fileExists(atPath: symRealTarget.path)
              && unRes.message.contains("cleared 3 macOS icon cache"))
        check("Uninstall preserved custom denylist", fm.fileExists(atPath: sysRoot.appendingPathComponent(DenylistManager.denylistPath.dropFirst().description).path))

        // Uninstall with 0 foreign kexts when AuxKC contains NO Garnet kexts leaves AuxKC untouched (Full SIP BootKC safe)
        mock.foreignAuxKexts = []
        let auxKCFile = sysRoot.appendingPathComponent("Library/KernelCollections/AuxiliaryKernelExtensions.kc")
        try Data("empty-aux".utf8).write(to: auxKCFile)
        let unResSkipAux = try SystemDiskInstaller.uninstall(
            options: UninstallOptions(removeDenylist: false, dryRun: false, allowNonRootSandbox: true),
            env: env
        )
        check("Uninstall skips AuxKC mutation when no Garnet kexts exist in AuxKC or /Library/Extensions",
              !unResSkipAux.auxKCRemoved && fm.fileExists(atPath: auxKCFile.path))

        // Uninstall with 0 foreign kexts when AuxKC DOES contain Garnet removes AuxKC cleanly
        let garnetOnlyAuxXML = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><plist version=\"1.0\"><dict><key>_PrelinkInfoDictionary</key><array><dict><key>CFBundleIdentifier</key><string>org.garnet.driver</string><key>_PrelinkBundlePath</key><string>/Library/Extensions/Garnet.kext</string></dict></array></dict></plist>\n"
        try Data(garnetOnlyAuxXML.utf8).write(to: auxKCFile)
        let unResEmpty = try SystemDiskInstaller.uninstall(
            options: UninstallOptions(removeDenylist: true, dryRun: false, allowNonRootSandbox: true),
            env: env
        )
        check("Uninstall removes AuxKC when Garnet was in AuxKC and zero foreign kexts", unResEmpty.auxKCRemoved && !fm.fileExists(atPath: auxKCFile.path))
        check("No ESP/diskutil calls emitted", !mock.calls.contains(where: { $0.exe.contains("diskutil") }))

        let nulPaddedXML = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><plist version=\"1.0\"><dict><key>_PrelinkInfoDictionary</key><array><dict><key>CFBundleIdentifier</key><string>com.apple.driver.AppleMobileDevice</string><key>_PrelinkBundlePath</key><string>/Library/Apple/System/Library/Extensions/AppleMobileDevice.kext</string></dict></array></dict></plist>" + String(repeating: "\0", count: 512)
        let parsedNul = try SystemDiskInstaller.parsePrelinkInfoEntries(from: nulPaddedXML)
        check("Prelink plist parser handles trailing NUL padding", parsedNul.count == 1 && parsedNul[0].bundleID == "com.apple.driver.AppleMobileDevice")

        // v0.1.0 -> Garnet idempotent migration & legacy runtime cleanup (preserving RDNA4/hardware-test/backups/)
        let migRoot = tempRoot.appendingPathComponent("sysroot-v010-mig")
        try fm.createDirectory(at: migRoot, withIntermediateDirectories: true)
        let migFix = try buildSyntheticKCsAndPayload(root: migRoot, iopciData: iopci)
        let legacyNativeDir = migRoot.appendingPathComponent("Library/Application Support/RDNA4/native")
        let hwBackupDir = migRoot.appendingPathComponent("Library/Application Support/RDNA4/hardware-test/backups/20261125T000000Z")
        let legacyXlate = migRoot.appendingPathComponent("private/tmp/rdna4m")
        try fm.createDirectory(at: legacyNativeDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: hwBackupDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: legacyXlate, withIntermediateDirectories: true)
        try Data("# v0.1.0 custom denylist\nbundle:com.example.MigratedApp\nproc:MigratedTool\n".utf8)
            .write(to: legacyNativeDir.appendingPathComponent("app-denylist.txt"))
        try Data("hardware-test-backup-sentinel\n".utf8)
            .write(to: hwBackupDir.appendingPathComponent("sentinel.txt"))
        try Data("stale-air\n".utf8).write(to: legacyXlate.appendingPathComponent("old.air"))

        let migMock = MockCommandRunner()
        let migEnv = HostEnvironment(sysRoot: migRoot, bootKCPath: "/kcs/BootKernelExtensions.kc", systemKCPath: "/kcs/SystemKernelExtensions.kc", runner: migMock, effectiveUID: 501)
        let preEntries = try DenylistManager.load(env: migEnv)
        check("DenylistManager falls back to reading legacy v0.1.0 denylist before migration", preEntries.contains(where: { $0.kind == .bundle && $0.value == "com.example.MigratedApp" }))

        let migRes1 = try SystemDiskInstaller.install(
            payloadURL: migFix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true),
            env: migEnv
        )
        check("v0.1.0 migration reports denylist preserved", migRes1.executed && migRes1.denylistPreservedOnUpgrade)
        let postEntries = try DenylistManager.load(env: migEnv)
        check("v0.1.0 custom denylist migrated to Garnet/native",
              fm.fileExists(atPath: migRoot.appendingPathComponent("Library/Application Support/Garnet/native/app-denylist.txt").path)
              && postEntries.contains(where: { $0.kind == .bundle && $0.value == "com.example.MigratedApp" })
              && postEntries.contains(where: { $0.kind == .proc && $0.value == "MigratedTool" }))
        check("v0.1.0 legacy runtime dirs removed",
              !fm.fileExists(atPath: legacyNativeDir.path)
              && !fm.fileExists(atPath: legacyXlate.path))
        check("RDNA4 hardware-test backup preserved untouched",
              (try? String(contentsOf: hwBackupDir.appendingPathComponent("sentinel.txt"), encoding: .utf8)) == "hardware-test-backup-sentinel\n")
        check("New Garnet runtime dirs created",
              fm.fileExists(atPath: migRoot.appendingPathComponent("private/tmp/garnet-xlate").path)
              && fm.fileExists(atPath: migRoot.appendingPathComponent("private/var/tmp/garnet-spv").path)
              && fm.fileExists(atPath: migRoot.appendingPathComponent("Library/Logs/Garnet").path)
              && fm.fileExists(atPath: migRoot.appendingPathComponent("Library/Logs/GarnetTranslate").path))

        // Idempotent second install: preserve edits to new Garnet denylist even if legacy dir reappears
        _ = try DenylistManager.add(kind: .proc, value: "PostMigrationTool", env: migEnv, syncLiveKernel: false)
        try fm.createDirectory(at: legacyNativeDir, withIntermediateDirectories: true)
        try Data("proc:StaleShouldNotOverwrite\n".utf8).write(to: legacyNativeDir.appendingPathComponent("app-denylist.txt"))
        _ = try SystemDiskInstaller.install(
            payloadURL: migFix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true),
            env: migEnv
        )
        let postEntries2 = try DenylistManager.load(env: migEnv)
        check("Repeated install idempotently preserves new Garnet denylist",
              postEntries2.contains(where: { $0.kind == .proc && $0.value == "PostMigrationTool" })
              && !postEntries2.contains(where: { $0.kind == .proc && $0.value == "StaleShouldNotOverwrite" })
              && !fm.fileExists(atPath: legacyNativeDir.path))
        check("Hardware-test backup survives repeated install and uninstall",
              (try? String(contentsOf: hwBackupDir.appendingPathComponent("sentinel.txt"), encoding: .utf8)) == "hardware-test-backup-sentinel\n")
        let xlatePerms = (try? fm.attributesOfItem(atPath: migRoot.appendingPathComponent("private/tmp/garnet-xlate").path)[.posixPermissions] as? Int) ?? 0
        let spvPerms = (try? fm.attributesOfItem(atPath: migRoot.appendingPathComponent("private/var/tmp/garnet-spv").path)[.posixPermissions] as? Int) ?? 0
        check("Garnet xlate (01777) and spv (0755) runtime permissions applied",
              (xlatePerms & 0o7777) == 0o1777 && (spvPerms & 0o777) == 0o755)
        let profilePath = migRoot.appendingPathComponent("Library/Application Support/Garnet/native/profile")
        check("SystemDiskInstaller writes native activation profile",
              (try? String(contentsOf: profilePath, encoding: .utf8)) == "native\n")

        // Critical #2 + Important #1 regression: uninstalling an unmigrated v0.1.0 host with
        // removeDenylist=false preserves app-denylist.txt by migrating it to Garnet/native and
        // removes stale /private/tmp/garnet-* and /private/var/tmp/garnet-* markers.
        let unmigRoot = tempRoot.appendingPathComponent("v010-uninstall-root")
        try fm.createDirectory(at: unmigRoot.appendingPathComponent("Library/Application Support/RDNA4/native"), withIntermediateDirectories: true)
        try fm.createDirectory(at: unmigRoot.appendingPathComponent("Library/Application Support/Garnet/native"), withIntermediateDirectories: true)
        try Data("native\n".utf8).write(to: unmigRoot.appendingPathComponent("Library/Application Support/Garnet/native/profile"))
        try fm.createDirectory(at: unmigRoot.appendingPathComponent("Library/Application Support/RDNA4/hardware-test/backups/keep"), withIntermediateDirectories: true)
        try fm.createDirectory(at: unmigRoot.appendingPathComponent("private/tmp"), withIntermediateDirectories: true)
        try fm.createDirectory(at: unmigRoot.appendingPathComponent("private/var/tmp"), withIntermediateDirectories: true)
        try Data("bundle:com.example.KeepOnUninstall\n".utf8).write(
            to: unmigRoot.appendingPathComponent("Library/Application Support/RDNA4/native/app-denylist.txt")
        )
        try Data("keep-hw-bak\n".utf8).write(
            to: unmigRoot.appendingPathComponent("Library/Application Support/RDNA4/hardware-test/backups/keep/sentinel.txt")
        )
        let markerGarnetOff = unmigRoot.appendingPathComponent("private/tmp/garnet-off")
        let markerPcache = unmigRoot.appendingPathComponent("private/var/tmp/garnet-pipecache.bin")
        try Data("1\n".utf8).write(to: markerGarnetOff)
        try Data("pc\n".utf8).write(to: markerPcache)
        let unmigEnv = HostEnvironment(sysRoot: unmigRoot, bootKCPath: "/kcs/BootKernelExtensions.kc", systemKCPath: "/kcs/SystemKernelExtensions.kc", runner: migMock, effectiveUID: 501)
        let unmigRes = try SystemDiskInstaller.uninstall(
            options: UninstallOptions(removeDenylist: false, dryRun: false, allowNonRootSandbox: true),
            env: unmigEnv
        )
        check("v0.1.0 uninstall with removeDenylist=false migrates and preserves custom denylist",
              unmigRes.executed && unmigRes.preservedDenylist
              && !fm.fileExists(atPath: unmigRoot.appendingPathComponent("Library/Application Support/RDNA4/native").path)
              && fm.fileExists(atPath: unmigRoot.appendingPathComponent("Library/Application Support/Garnet/native/app-denylist.txt").path)
              && ((try? String(contentsOf: unmigRoot.appendingPathComponent("Library/Application Support/Garnet/native/app-denylist.txt"), encoding: .utf8)) ?? "").contains("com.example.KeepOnUninstall"))
        check("Uninstall cleans /private/tmp and /private/var/tmp garnet-* markers while preserving hardware-test backups",
              !fm.fileExists(atPath: unmigRoot.appendingPathComponent("Library/Application Support/Garnet/native/profile").path)
              && !fm.fileExists(atPath: markerGarnetOff.path)
              && !fm.fileExists(atPath: markerPcache.path)
              && (try? String(contentsOf: unmigRoot.appendingPathComponent("Library/Application Support/RDNA4/hardware-test/backups/keep/sentinel.txt"), encoding: .utf8)) == "keep-hw-bak\n")

        // v0.1.2 -> v0.2.0 sandbox upgrade verification (kexts, Metal bundle, MANIFEST, LaunchDaemons, AuxKC, denylist, foreign kexts, Vulkan ICD)
        let upg020Root = tempRoot.appendingPathComponent("sysroot-v012-to-v020")
        try fm.createDirectory(at: upg020Root, withIntermediateDirectories: true)
        let upg020Fix = try buildSyntheticKCsAndPayload(root: upg020Root, iopciData: iopci)
        let upg020FPData = try Data(contentsOf: upg020Fix.payloadDir.appendingPathComponent("layout-fingerprint.json"))
        let upg020FP = try JSONDecoder().decode(LayoutFingerprint.self, from: upg020FPData)
        let v012Payload = tempRoot.appendingPathComponent("payload-v012")
        let v020Payload = tempRoot.appendingPathComponent("payload-v020")
        try makeCompleteReleasePayload(at: v012Payload, fingerprint: upg020FP, version: "0.1.2")
        try makeCompleteReleasePayload(at: v020Payload, fingerprint: upg020FP, version: "0.2.0")

        let upgForeignKext = upg020Root.appendingPathComponent("Library/Extensions/ThirdPartyAudio.kext")
        try fm.createDirectory(at: upgForeignKext.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
        try Data("foreign-audio".utf8).write(to: upgForeignKext.appendingPathComponent("Contents/MacOS/ThirdPartyAudio"))
        let upgAuxURL = upg020Root.appendingPathComponent("Library/KernelCollections/AuxiliaryKernelExtensions.kc")
        try fm.createDirectory(at: upgAuxURL.deletingLastPathComponent(), withIntermediateDirectories: true)
        try Data("initial-auxkc".utf8).write(to: upgAuxURL)

        let upg020Mock = MockCommandRunner()
        upg020Mock.foreignAuxKexts = [
            (bundleID: "com.thirdparty.Audio", bundlePath: "/Library/Extensions/ThirdPartyAudio.kext")
        ]
        let upg020Env = HostEnvironment(
            sysRoot: upg020Root,
            bootKCPath: "/kcs/BootKernelExtensions.kc",
            systemKCPath: "/kcs/SystemKernelExtensions.kc",
            runner: upg020Mock,
            effectiveUID: 501
        )
        let v012Res = try SystemDiskInstaller.install(
            payloadURL: v012Payload,
            options: InstallOptions(installVulkanICD: true, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true),
            env: upg020Env
        )
        check("v0.1.2 baseline install succeeded with Vulkan ICD and foreign kext",
              v012Res.executed && v012Res.payloadVersion == "0.1.2" && v012Res.vulkanICDInstalled
              && v012Res.preservedForeignAuxKexts.map(\.bundleID) == ["com.thirdparty.Audio"])
        _ = try DenylistManager.add(kind: .bundle, value: "com.example.KeepAcross020Upgrade", env: upg020Env, syncLiveKernel: false)
        let preStatus012 = DiagnosticsManager.collectStatus(env: upg020Env)
        check("v0.1.2 baseline status reports installedVersion 0.1.2 and Vulkan ICD installed",
              preStatus012.installedVersion == "0.1.2" && preStatus012.vulkanInstalled)

        // Upgrade from v0.1.2 -> v0.2.0 using default installVulkanICD=false (must still preserve existing Vulkan ICD!)
        let v020Res = try SystemDiskInstaller.install(
            payloadURL: v020Payload,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true),
            env: upg020Env
        )
        let garnetPlist020 = (try? String(contentsOf: upg020Root.appendingPathComponent("Library/Extensions/Garnet.kext/Contents/Info.plist"), encoding: .utf8)) ?? ""
        let accelPlist020 = (try? String(contentsOf: upg020Root.appendingPathComponent("Library/Extensions/GarnetAccel.kext/Contents/Info.plist"), encoding: .utf8)) ?? ""
        let metalInfo020 = (try? String(contentsOf: upg020Root.appendingPathComponent("Library/GPUBundles/GarnetMetal.bundle/Contents/Info.plist"), encoding: .utf8)) ?? ""
        let manifest020 = (try? PayloadVerifier.parseKVFile(at: upg020Root.appendingPathComponent("Library/Application Support/Garnet/native/MANIFEST.txt"))) ?? [:]
        let translatePlist020Exists = fm.fileExists(atPath: upg020Root.appendingPathComponent("Library/LaunchDaemons/com.garnet.native-translate.plist").path)
        let recoveryPlist020 = (try? String(contentsOf: upg020Root.appendingPathComponent("Library/LaunchDaemons/com.garnet.recovery.plist"), encoding: .utf8)) ?? ""
        let auxKC020 = (try? String(contentsOf: upgAuxURL, encoding: .utf8)) ?? ""
        let deny020 = try DenylistManager.load(env: upg020Env)
        let postStatus020 = DiagnosticsManager.collectStatus(env: upg020Env)
        check("v0.1.2 -> v0.2.0 upgrade updates Garnet.kext, GarnetAccel.kext, GarnetMetal.bundle, MANIFEST, and LaunchDaemons",
              v020Res.executed
              && v020Res.payloadVersion == "0.2.0"
              && v020Res.denylistPreservedOnUpgrade
              && garnetPlist020.contains("<string>0.2.0</string>")
              && accelPlist020.contains("<string>0.2.0</string>")
              && metalInfo020 == "metal-info-0.2.0"
              && manifest020["GARNET_VERSION"] == "0.2.0"
              && manifest020["ACCEL_VERSION"] == "0.2.0"
              && !translatePlist020Exists
              && recoveryPlist020.contains("0.2.0")
              && postStatus020.installedVersion == "0.2.0")
        check("v0.1.2 -> v0.2.0 upgrade preserves user app-denylist.txt, foreign AuxKC kexts, and existing Vulkan ICD",
              v020Res.preservedForeignAuxKexts.map(\.bundleID) == ["com.thirdparty.Audio"]
              && auxKC020.contains("org.garnet.driver")
              && auxKC020.contains("org.garnet.accel")
              && auxKC020.contains("com.thirdparty.Audio")
              && deny020.contains(where: { $0.kind == .bundle && $0.value == "com.example.KeepAcross020Upgrade" })
              && fm.fileExists(atPath: upg020Root.appendingPathComponent("Library/Vulkan/icd.d/radeon_icd.x86_64.json").path)
              && fm.isExecutableFile(atPath: upg020Root.appendingPathComponent("usr/local/bin/radv-app").path)
              && postStatus020.vulkanInstalled)

        // End-to-end installer check: legacy com.garnet.native-translate plist, binary, and sockets are retired on install.
        let onDemandRoot = tempRoot.appendingPathComponent("sysroot-retire-xlate")
        try fm.createDirectory(at: onDemandRoot, withIntermediateDirectories: true)
        let onDemandFix = try buildSyntheticKCsAndPayload(root: onDemandRoot, iopciData: iopci)
        let legacyLD = onDemandRoot.appendingPathComponent("Library/LaunchDaemons")
        let legacyBinDir = onDemandRoot.appendingPathComponent("Library/Application Support/Garnet/native")
        let legacyTmpDir = onDemandRoot.appendingPathComponent("private/tmp")
        try fm.createDirectory(at: legacyLD, withIntermediateDirectories: true)
        try fm.createDirectory(at: legacyBinDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: legacyTmpDir, withIntermediateDirectories: true)
        try Data("legacy-plist\n".utf8).write(to: legacyLD.appendingPathComponent("com.garnet.native-translate.plist"))
        try Data("legacy-bin\n".utf8).write(to: legacyBinDir.appendingPathComponent("native-translate"))
        try Data("legacy-sock\n".utf8).write(to: legacyTmpDir.appendingPathComponent("garnet-translate.sock"))
        let onDemandMock = MockCommandRunner()
        let onDemandEnv = HostEnvironment(
            sysRoot: onDemandRoot,
            bootKCPath: "/kcs/BootKernelExtensions.kc",
            systemKCPath: "/kcs/SystemKernelExtensions.kc",
            runner: onDemandMock,
            effectiveUID: 501
        )
        let onDemandRes = try SystemDiskInstaller.install(
            payloadURL: onDemandFix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true),
            env: onDemandEnv
        )
        let launchctlBootstrapCalled = onDemandMock.calls.contains {
            $0.exe == "/bin/launchctl" && ($0.args.first == "bootstrap" || $0.args.first == "load")
        }
        check("SystemDiskInstaller retires legacy com.garnet.native-translate plist, binary, and sockets without launchctl bootstrap",
              onDemandRes.executed
              && !fm.fileExists(atPath: legacyLD.appendingPathComponent("com.garnet.native-translate.plist").path)
              && !fm.fileExists(atPath: legacyBinDir.appendingPathComponent("native-translate").path)
              && !fm.fileExists(atPath: legacyTmpDir.appendingPathComponent("garnet-translate.sock").path)
              && !launchctlBootstrapCalled)

        check("OpenCoreMode and OpenCoreInstallMode displayName and CLI parsing use standardized labels",
              OpenCoreMode.full.displayName == "Full-BAR (8/16/32 GiB)"
              && OpenCoreMode.modeSmall.displayName == "256 MiB Small-BAR"
              && OpenCoreInstallMode.auxkc.displayName == "AuxKC (SSV-Sealed, SIP 0x0003)"
              && OpenCoreInstallMode.bootkc.displayName == "Full SIP BootKC (0x00000000)"
              && OpenCoreInstallMode.parseCLI("auxkc") == .auxkc
              && OpenCoreInstallMode.parseCLI("bootkc") == .bootkc
              && OpenCoreInstallMode.parseCLI("bootkc-experimental") == .bootkc
              && OpenCoreInstallMode.parseCLI("bogus") == nil)

        let auxSnippetFull = OpenCoreValidator.sampleConfigSnippet(mode: .full, amfiMode: .anchor, installMode: .auxkc)
        let auxSnippetSmall = OpenCoreValidator.sampleConfigSnippet(mode: .modeSmall, amfiMode: .legacy, installMode: .auxkc)
        let bootKCSnippetFull = OpenCoreValidator.sampleConfigSnippet(mode: .full, amfiMode: .anchor, installMode: .bootkc)
        let bootKCSnippetSmall = OpenCoreValidator.sampleConfigSnippet(mode: .modeSmall, amfiMode: .legacy, installMode: .bootkc)
        check("OpenCoreValidator.sampleConfigSnippet matches AuxKC vs BootKC modes with zero raw backticks",
              auxSnippetFull.contains("Full-BAR (8/16/32 GiB)")
              && auxSnippetFull.contains("csr-active-config = <03000000>")
              && auxSnippetFull.contains("NEVER put Garnet.kext, GarnetHDAU.kext, or GarnetAccel.kext inside EFI/OC/Kexts/")
              && !auxSnippetFull.contains("<00000000>")
              && !auxSnippetFull.contains("`")
              && auxSnippetSmall.contains("csr-active-config = <03000000>")
              && !auxSnippetSmall.contains("<00000000>")
              && !auxSnippetSmall.contains("`")
              && bootKCSnippetFull.contains("Full-BAR (8/16/32 GiB)")
              && bootKCSnippetFull.contains("csr-active-config = <00000000>")
              && bootKCSnippetFull.contains("GarnetBootKCLateBind=true")
              && bootKCSnippetFull.contains("EFI/OC/Kexts/")
              && !bootKCSnippetFull.contains("<03000000>")
              && !bootKCSnippetFull.contains("NEVER put Garnet.kext")
              && !bootKCSnippetFull.contains("`")
              && bootKCSnippetSmall.contains("csr-active-config = <00000000>")
              && bootKCSnippetSmall.contains("GarnetBootKCLateBind=true")
              && !bootKCSnippetSmall.contains("<03000000>")
              && !bootKCSnippetSmall.contains("`"))

        let killText = OpenCoreValidator.emergencyKillSwitchesText()
        check("OpenCoreValidator documents all interrupt, display, recovery, and power kill-switches with zero raw backticks",
              !killText.contains("`")
              && killText.contains("garnet-irq-wait=0")
              && killText.contains("garnet-vbl-irq=0")
              && killText.contains("garnet-dpms=0")
              && killText.contains("garnet-gfx-cg=0")
              && killText.contains("garnet-det0=0")
              && killText.contains("garnet-uclk-pin=1")
              && killText.contains("garnet-webkitgpu=0")
              && killText.contains("garnet-hpd-recover=0")
              && killText.contains("garnet-idle-dpm=0")
              && killText.contains("garnet-gfxoff=0")
              && killText.contains("garnet-dispclk-lower=0")
              && killText.contains("garnet-dmcub-fw=0")
              && killText.contains("garnet-fams2=0")
              && killText.contains("garnet-subvp=1")
              && killText.contains("garnet-mall=0")
              && killText.contains("garnet-vcn=0")
              && killText.contains("garnet-vcn-dpg=0")
              && killText.contains("garnet-jpeg=0")
              && killText.contains("garnet-mes-umq=0")
              && killText.contains("garnet-s3=0")
              && killText.contains("garnet-runpm=1")
              && killText.contains("garnet-pat-wc=0")
              && killText.contains("garnet-linkbpc=")
              && killText.contains("garnet-fb30=")
              && killText.contains("garnet-hdradv=")
              && killText.contains("garnet-hdr10=")
              && killText.contains("garnet-audio=1")
              && killText.contains("garnet-vrr=0")
              && killText.contains("garnet-mst=0")
              && killText.contains("garnet-hdmi-frl=0")
              && killText.contains("garnet-multi-display=0")
              && killText.contains("garnet-dmubcmd=0")
              && killText.contains("garnet-watchdog=0")
              && killText.contains("garnetctl watchdog reset")
              && killText.contains("config.plist.garnet-pre-garnet"))

        // Experimental Navi 48 install opt-in gate (blocks without allowExperimentalNavi48, succeeds with it)
        let n48InstRoot = tempRoot.appendingPathComponent("sysroot-n48-gate")
        try fm.createDirectory(at: n48InstRoot, withIntermediateDirectories: true)
        let n48InstFix = try buildSyntheticKCsAndPayload(root: n48InstRoot, iopciData: iopci)
        let n48ManifestInst = try String(contentsOf: n48InstFix.payloadDir.appendingPathComponent("MANIFEST.txt"), encoding: .utf8)
            .replacingOccurrences(of: "TARGET_SILICON=navi44", with: "TARGET_SILICON=navi48")
            .replacingOccurrences(of: "TARGET_PCI_IDS=1002:7590", with: "TARGET_PCI_IDS=1002:7550,1002:7551")
            .replacingOccurrences(of: "CHIPS=navi44", with: "CHIPS=navi48")
        try n48ManifestInst.write(to: n48InstFix.payloadDir.appendingPathComponent("MANIFEST.txt"), atomically: true, encoding: .utf8)
        try regenerateSHA256SUMS(at: n48InstFix.payloadDir)

        let n48Mock = MockCommandRunner()
        n48Mock.pciGPUsIoreg = "\"vendor-id\" = <02100000>\n\"device-id\" = <50750000>\n\"class-code\" = <00000300>\n\"model\" = \"AMD Radeon RX 9070 XT\""
        let n48Env = HostEnvironment(sysRoot: n48InstRoot, bootKCPath: "/kcs/BootKernelExtensions.kc", systemKCPath: "/kcs/SystemKernelExtensions.kc", runner: n48Mock, effectiveUID: 501)

        var refusedN48Dry = false
        do {
            _ = try SystemDiskInstaller.install(
                payloadURL: n48InstFix.payloadDir,
                options: InstallOptions(installVulkanICD: false, dryRun: true, verifyCodeSignatures: false, allowNonRootSandbox: true, allowExperimentalNavi48: false),
                env: n48Env
            )
        } catch SystemInstallError.preflightFailed {
            refusedN48Dry = true
        }
        check("Navi 48 dry-run blocks without allowExperimentalNavi48", refusedN48Dry)

        var refusedN48Exec = false
        do {
            _ = try SystemDiskInstaller.install(
                payloadURL: n48InstFix.payloadDir,
                options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true, allowExperimentalNavi48: false),
                env: n48Env
            )
        } catch SystemInstallError.preflightFailed {
            refusedN48Exec = true
        }
        check("Navi 48 install blocks without allowExperimentalNavi48", refusedN48Exec)

        let okN48Dry = try SystemDiskInstaller.install(
            payloadURL: n48InstFix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: true, verifyCodeSignatures: false, allowNonRootSandbox: true, allowExperimentalNavi48: true),
            env: n48Env
        )
        let okN48Exec = try SystemDiskInstaller.install(
            payloadURL: n48InstFix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true, allowExperimentalNavi48: true),
            env: n48Env
        )
        check("Navi 48 dry-run and sandbox install succeed with allowExperimentalNavi48", okN48Dry.dryRun && okN48Exec.executed)

        // Verified RX 9070 XT (1002:7550 rev 0xC0) succeeds on navi48 payload WITHOUT allowExperimentalNavi48
        n48Mock.pciGPUsIoreg = "\"vendor-id\" = <02100000>\n\"device-id\" = <50750000>\n\"revision-id\" = <c0000000>\n\"class-code\" = <00000300>\n\"model\" = \"AMD Radeon RX 9070 XT\""
        let ok9070XTDry = try SystemDiskInstaller.install(
            payloadURL: n48InstFix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: true, verifyCodeSignatures: false, allowNonRootSandbox: true, allowExperimentalNavi48: false),
            env: n48Env
        )
        let ok9070XTExec = try SystemDiskInstaller.install(
            payloadURL: n48InstFix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true, allowExperimentalNavi48: false),
            env: n48Env
        )
        check("Verified RX 9070 XT (1002:7550 rev 0xC0) installs on navi48 payload without experimental ack",
              ok9070XTDry.dryRun && ok9070XTExec.executed)

        // Verified RX 9070 GRE (1002:7550 rev 0xC2) succeeds on navi48 payload WITHOUT allowExperimentalNavi48
        n48Mock.pciGPUsIoreg = "\"vendor-id\" = <02100000>\n\"device-id\" = <50750000>\n\"revision-id\" = <c2000000>\n\"class-code\" = <00000300>\n\"model\" = \"AMD Radeon RX 9070 GRE\""
        let ok9070GREDry = try SystemDiskInstaller.install(
            payloadURL: n48InstFix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: true, verifyCodeSignatures: false, allowNonRootSandbox: true, allowExperimentalNavi48: false),
            env: n48Env
        )
        let ok9070GREExec = try SystemDiskInstaller.install(
            payloadURL: n48InstFix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true, allowExperimentalNavi48: false),
            env: n48Env
        )
        check("Verified RX 9070 GRE (1002:7550 rev 0xC2) installs on navi48 payload without experimental ack",
              ok9070GREDry.dryRun && ok9070GREExec.executed)

        // Verified RX 9070 (1002:7550 rev 0xC3) succeeds on navi48 payload WITHOUT allowExperimentalNavi48
        n48Mock.pciGPUsIoreg = "\"vendor-id\" = <02100000>\n\"device-id\" = <50750000>\n\"revision-id\" = <c3000000>\n\"class-code\" = <00000300>\n\"model\" = \"AMD Radeon RX 9070\""
        let ok9070Dry = try SystemDiskInstaller.install(
            payloadURL: n48InstFix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: true, verifyCodeSignatures: false, allowNonRootSandbox: true, allowExperimentalNavi48: false),
            env: n48Env
        )
        let ok9070Exec = try SystemDiskInstaller.install(
            payloadURL: n48InstFix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true, allowExperimentalNavi48: false),
            env: n48Env
        )
        check("Verified RX 9070 (1002:7550 rev 0xC3) installs on navi48 payload without experimental ack",
              ok9070Dry.dryRun && ok9070Exec.executed)

        let unifiedManifest = n48ManifestInst
            .replacingOccurrences(of: "TARGET_SILICON=navi48", with: "TARGET_SILICON=rdna4")
            .replacingOccurrences(of: "TARGET_PCI_IDS=1002:7550,1002:7551", with: "TARGET_PCI_IDS=1002:7590,1002:7550,1002:7551")
            .replacingOccurrences(of: "CHIPS=navi48", with: "CHIPS=navi48 navi44")
        try unifiedManifest.write(to: n48InstFix.payloadDir.appendingPathComponent("MANIFEST.txt"), atomically: true, encoding: .utf8)
        try regenerateSHA256SUMS(at: n48InstFix.payloadDir)
        let unifiedPayload = try PayloadVerifier.verify(payloadURL: n48InstFix.payloadDir, runner: n48Mock, verifyCodeSignatures: false)
        check("PayloadVerifier accepts unified RDNA 4 targets", unifiedPayload.targetSilicon == "rdna4" && unifiedPayload.targetPCIIDs == "1002:7590,1002:7550,1002:7551")

        func gpu(_ device: String, vendor: String = "02100000", rev: String? = nil) -> String {
            let revLine = rev.map { "\n\"revision-id\" = <\($0)>" } ?? ""
            return "+-o GPU <class IOPCIDevice>\n\"vendor-id\" = <\(vendor)>\n\"device-id\" = <\(device)>\(revLine)\n\"class-code\" = <00000300>"
        }
        let unifiedCases: [(label: String, ioreg: String, level: String, needsAck: Bool)] = [
            ("single-n44", gpu("90750000"), "PASS", false),
            ("single-n44-9060xt-c0", gpu("90750000", rev: "c0000000"), "PASS", false),
            ("n44+amd-igpu", [gpu("90750000"), gpu("4e160000")].joined(separator: "\n"), "PASS", false),
            ("n44+intel-igpu", [gpu("90750000"), gpu("80460000", vendor: "86800000")].joined(separator: "\n"), "PASS", false),
            ("single-n48-9070xt-c0", gpu("50750000", rev: "c0000000"), "PASS", false),
            ("n48-9070xt-c0+amd-igpu", [gpu("50750000", rev: "c0000000"), gpu("4e160000")].joined(separator: "\n"), "PASS", false),
            ("single-n48-9070gre-c2", gpu("50750000", rev: "c2000000"), "PASS", false),
            ("single-n48-9070gre-c2-shortrev", gpu("50750000", rev: "c2"), "PASS", false),
            ("n48-9070gre-c2+amd-igpu", [gpu("50750000", rev: "c2000000"), gpu("4e160000")].joined(separator: "\n"), "PASS", false),
            ("single-n48-9070-c3", gpu("50750000", rev: "c3000000"), "PASS", false),
            ("single-n48-9070-c3-shortrev", gpu("50750000", rev: "c3"), "PASS", false),
            ("n48-9070-c3+amd-igpu", [gpu("50750000", rev: "c3000000"), gpu("4e160000")].joined(separator: "\n"), "PASS", false),
            ("single-n48-9070-unknown-cf", gpu("50750000", rev: "cf000000"), "WARN", true),
            ("single-n48-9070-norev", gpu("50750000"), "WARN", true),
            ("n48-9070-norev+amd-igpu", [gpu("50750000"), gpu("4e160000")].joined(separator: "\n"), "WARN", true),
            ("single-n48-r9700-c0", gpu("51750000", rev: "c0000000"), "WARN", true),
            ("single-n48-r9600d-kicker-c8", gpu("51750000", rev: "c8000000"), "ERROR", false),
            ("single-n48-7551-norev", gpu("51750000"), "ERROR", false),
            ("dual-n44", [gpu("90750000"), gpu("90750000")].joined(separator: "\n"), "ERROR", false),
            ("dual-n48-9070xt-c0", [gpu("50750000", rev: "c0000000"), gpu("50750000", rev: "c0000000")].joined(separator: "\n"), "ERROR", false),
            ("dual-n48-9070gre-c2", [gpu("50750000", rev: "c2000000"), gpu("50750000", rev: "c2000000")].joined(separator: "\n"), "ERROR", false),
            ("dual-n48-9070-c3", [gpu("50750000", rev: "c3000000"), gpu("50750000", rev: "c3000000")].joined(separator: "\n"), "ERROR", false),
            ("dual-n48", [gpu("50750000"), gpu("50750000")].joined(separator: "\n"), "ERROR", false),
            ("mixed-n44-n48-9070xt-c0", [gpu("90750000"), gpu("50750000", rev: "c0000000")].joined(separator: "\n"), "ERROR", false),
            ("mixed-n44-n48-9070gre-c2", [gpu("90750000"), gpu("50750000", rev: "c2000000")].joined(separator: "\n"), "ERROR", false),
            ("mixed-n44-n48-9070-c3", [gpu("90750000"), gpu("50750000", rev: "c3000000")].joined(separator: "\n"), "ERROR", false),
            ("mixed-n44-n48", [gpu("90750000"), gpu("50750000")].joined(separator: "\n"), "ERROR", false),
            ("mixed-n44-r9700", [gpu("90750000"), gpu("51750000", rev: "c0000000")].joined(separator: "\n"), "ERROR", false),
            ("non-rdna4-only", gpu("80740000"), "ERROR", false),
        ]
        for tc in unifiedCases {
            n48Mock.pciGPUsIoreg = tc.ioreg
            let report = PreflightChecker.run(env: n48Env, payloadURL: n48InstFix.payloadDir)
            let gpuItem = report.checks.first(where: { $0.name == "GPU Hardware" })
            check("Unified GPU preflight \(tc.label) reports \(tc.level)",
                  gpuItem?.level == tc.level
                  && report.canInstall == (tc.level != "ERROR") && report.requiresExperimentalNavi48Ack == tc.needsAck)
            if tc.label == "single-n48-9070gre-c2" {
                check("Unified GPU preflight detail identifies RX 9070 GRE rev 0xC2",
                      gpuItem?.detail.contains("RX 9070 GRE (1002:7550 rev 0xC2)") == true)
            } else if tc.label == "single-n48-9070xt-c0" {
                check("Unified GPU preflight detail identifies RX 9070 XT rev 0xC0",
                      gpuItem?.detail.contains("RX 9070 XT (1002:7550 rev 0xC0)") == true)
            } else if tc.label == "single-n48-9070-c3" {
                check("Unified GPU preflight detail identifies RX 9070 rev 0xC3",
                      gpuItem?.detail.contains("RX 9070 (1002:7550 rev 0xC3)") == true)
            }
        }

        let installCases: [(label: String, ioreg: String, ack: Bool, allowed: Bool)] = [
            ("90750000", gpu("90750000"), false, true),
            ("90750000-c0", gpu("90750000", rev: "c0000000"), false, true),
            ("50750000-c0", gpu("50750000", rev: "c0000000"), false, true),
            ("50750000-c2", gpu("50750000", rev: "c2000000"), false, true),
            ("50750000-c3", gpu("50750000", rev: "c3000000"), false, true),
            ("50750000-cf", gpu("50750000", rev: "cf000000"), false, false),
            ("50750000-cf", gpu("50750000", rev: "cf000000"), true, true),
            ("50750000-norev", gpu("50750000"), false, false),
            ("50750000-norev", gpu("50750000"), true, true),
            ("51750000-c0", gpu("51750000", rev: "c0000000"), false, false),
            ("51750000-c0", gpu("51750000", rev: "c0000000"), true, true),
            ("51750000-c8-kicker", gpu("51750000", rev: "c8000000"), true, false),
            ("51750000-norev", gpu("51750000"), true, false),
        ]
        for ic in installCases {
            n48Mock.pciGPUsIoreg = ic.ioreg
            for dryRun in [true, false] {
                do {
                    let result = try SystemDiskInstaller.install(
                        payloadURL: n48InstFix.payloadDir,
                        options: InstallOptions(installVulkanICD: false, dryRun: dryRun, verifyCodeSignatures: false,
                                                allowNonRootSandbox: true, allowExperimentalNavi48: ic.ack),
                        env: n48Env
                    )
                    check("Unified install \(ic.label) ack=\(ic.ack) dryRun=\(dryRun)", ic.allowed && result.executed == !dryRun)
                } catch SystemInstallError.preflightFailed(let msg) {
                    let expectedCopyOk = ((ic.label != "50750000-cf" && ic.label != "50750000-norev") || ic.ack || msg.contains("non-0xC0/0xC2/0xC3"))
                    check("Unified install \(ic.label) ack=\(ic.ack) dryRun=\(dryRun) blocked", !ic.allowed && expectedCopyOk)
                }
            }
        }

        // AFMF optional/afmf delivery + hoisted /usr/local symlink guards + default installVulkanICD=true
        let afmfRoot = tempRoot.appendingPathComponent("sysroot-afmf-delivery")
        try fm.createDirectory(at: afmfRoot, withIntermediateDirectories: true)
        let afmfFix = try buildSyntheticKCsAndPayload(root: afmfRoot, iopciData: iopci)
        let afmfPayloadDir = afmfFix.payloadDir.appendingPathComponent("optional/afmf")
        try fm.createDirectory(at: afmfPayloadDir, withIntermediateDirectories: true)
        let afmfDylibBytes = Data("afmf-dylib-v1\n".utf8)
        let afmfValidManifest = """
        {
          "file_format_version": "1.2.0",
          "layer": {
            "name": "VK_LAYER_GARNET_afmf",
            "type": "GLOBAL",
            "library_path": "/usr/local/lib/libgarnet_afmf_layer.dylib",
            "api_version": "1.4.304",
            "implementation_version": "1",
            "disable_environment": {
              "GARNET_AFMF": "0"
            }
          }
        }
        """
        try afmfDylibBytes.write(to: afmfPayloadDir.appendingPathComponent("libgarnet_afmf_layer.dylib"))
        try Data(afmfValidManifest.utf8).write(to: afmfPayloadDir.appendingPathComponent("garnet_afmf_layer.json"))
        try regenerateSHA256SUMS(at: afmfFix.payloadDir)

        let afmfMock = MockCommandRunner()
        let afmfEnv = HostEnvironment(sysRoot: afmfRoot, bootKCPath: "/kcs/BootKernelExtensions.kc", systemKCPath: "/kcs/SystemKernelExtensions.kc", runner: afmfMock, effectiveUID: 501)

        // 1. Symlinked /Library/Vulkan/implicit_layer.d still fails closed even when installVulkanICD=false
        let afmfOutside = tempRoot.appendingPathComponent("afmf-outside-dir")
        try fm.createDirectory(at: afmfOutside, withIntermediateDirectories: true)
        let afmfPrimaryVulkanRoot = afmfRoot.appendingPathComponent("Library/Vulkan")
        try fm.createDirectory(at: afmfPrimaryVulkanRoot, withIntermediateDirectories: true)
        let afmfPrimaryImplicitLink = afmfPrimaryVulkanRoot.appendingPathComponent("implicit_layer.d")
        try fm.createSymbolicLink(at: afmfPrimaryImplicitLink, withDestinationURL: afmfOutside)
        var refusedAFMFPrimaryDirSymlink = false
        do {
            _ = try SystemDiskInstaller.install(
                payloadURL: afmfFix.payloadDir,
                options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true),
                env: afmfEnv
            )
        } catch SystemInstallError.symlinkRefused {
            refusedAFMFPrimaryDirSymlink = true
        }
        check("Installer refuses symlinked /Library/Vulkan/implicit_layer.d even when installVulkanICD=false", refusedAFMFPrimaryDirSymlink)
        try fm.removeItem(at: afmfPrimaryImplicitLink)

        // 1b. With optional/afmf present, symlinked /usr/local/share/vulkan (Homebrew/VulkanSDK) skips /usr/local mirror cleanly
        let afmfVulkanShare = afmfRoot.appendingPathComponent("usr/local/share/vulkan")
        try fm.createDirectory(at: afmfVulkanShare.deletingLastPathComponent(), withIntermediateDirectories: true)
        try fm.createSymbolicLink(at: afmfVulkanShare, withDestinationURL: afmfOutside)
        let afmfSymRes = try SystemDiskInstaller.install(
            payloadURL: afmfFix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true),
            env: afmfEnv
        )
        let primaryAFMFJson = afmfRoot.appendingPathComponent("Library/Vulkan/implicit_layer.d/garnet_afmf_layer.json")
        check("Installer with optional/afmf tolerates symlinked /usr/local/share/vulkan, writes /Library/Vulkan/implicit_layer.d, and leaves symlink target untouched",
              afmfSymRes.executed
              && fm.fileExists(atPath: primaryAFMFJson.path)
              && afmfSymRes.message.contains("skipped optional /usr/local/share/vulkan/implicit_layer.d AFMF mirror")
              && !fm.fileExists(atPath: afmfOutside.appendingPathComponent("implicit_layer.d/garnet_afmf_layer.json").path))
        try fm.removeItem(at: afmfVulkanShare)

        // 2. With installVulkanICD=false, optional/afmf is STILL planned and installed atomically (0755/0644) and codesign-verified
        let afmfDry = try SystemDiskInstaller.install(
            payloadURL: afmfFix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: true, verifyCodeSignatures: true, allowNonRootSandbox: true),
            env: afmfEnv
        )
        check("Dry-run plans AFMF paths even when installVulkanICD=false and invokes strict codesign verify",
              !afmfDry.vulkanICDInstalled
              && afmfDry.plannedPaths.contains(SystemDiskInstaller.afmfDylibPath)
              && afmfDry.plannedPaths.contains(SystemDiskInstaller.afmfLayerManifestPath)
              && afmfDry.plannedPaths.contains(SystemDiskInstaller.usrLocalAFMFLayerManifestPath)
              && afmfMock.calls.contains(where: { $0.exe == "/usr/bin/codesign" && $0.args.contains("--strict") && $0.args.last?.hasSuffix("optional/afmf/libgarnet_afmf_layer.dylib") == true }))

        let afmfNoVkInst = try SystemDiskInstaller.install(
            payloadURL: afmfFix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true),
            env: afmfEnv
        )
        let installedAFMFLib = afmfRoot.appendingPathComponent("usr/local/lib/libgarnet_afmf_layer.dylib")
        let installedAFMFJson = afmfRoot.appendingPathComponent("usr/local/share/vulkan/implicit_layer.d/garnet_afmf_layer.json")
        let afmfLibMode = (try? fm.attributesOfItem(atPath: installedAFMFLib.path)[.posixPermissions] as? Int) ?? 0
        let afmfPrimaryJsonMode = (try? fm.attributesOfItem(atPath: primaryAFMFJson.path)[.posixPermissions] as? Int) ?? 0
        let afmfJsonMode = (try? fm.attributesOfItem(atPath: installedAFMFJson.path)[.posixPermissions] as? Int) ?? 0
        check("AFMF installs primary and /usr/local mirror with 0755/0644 when installVulkanICD=false while Vulkan ICD stays omitted",
              afmfNoVkInst.executed
              && !afmfNoVkInst.vulkanICDInstalled
              && !fm.fileExists(atPath: afmfRoot.appendingPathComponent("Library/Vulkan/icd.d/radeon_icd.x86_64.json").path)
              && (try? Data(contentsOf: installedAFMFLib)) == afmfDylibBytes
              && (try? String(contentsOf: primaryAFMFJson, encoding: .utf8)) == afmfValidManifest
              && (try? String(contentsOf: installedAFMFJson, encoding: .utf8)) == afmfValidManifest
              && (afmfLibMode & 0o777) == 0o755
              && (afmfPrimaryJsonMode & 0o777) == 0o644
              && (afmfJsonMode & 0o777) == 0o644)

        // 3. Rollback on kmutil failure restores previous AFMF dylib bytes
        try Data("afmf-dylib-v2\n".utf8).write(to: afmfPayloadDir.appendingPathComponent("libgarnet_afmf_layer.dylib"))
        try regenerateSHA256SUMS(at: afmfFix.payloadDir)
        afmfMock.failKmutilCreate = true
        var afmfRolledBack = false
        do {
            _ = try SystemDiskInstaller.install(
                payloadURL: afmfFix.payloadDir,
                options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true),
                env: afmfEnv
            )
        } catch SystemInstallError.kmutilFailed {
            afmfRolledBack = true
        }
        afmfMock.failKmutilCreate = false
        check("AFMF upgrade rollback restores previous dylib on kmutil failure",
              afmfRolledBack && (try? Data(contentsOf: installedAFMFLib)) == afmfDylibBytes)

        // 4. Default InstallOptions installs BOTH Vulkan ICD (default true) and AFMF; uninstall removes both
        let defaultInstRes = try SystemDiskInstaller.install(
            payloadURL: afmfFix.payloadDir,
            options: InstallOptions(dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true),
            env: afmfEnv
        )
        check("Default InstallOptions installs both Vulkan ICD and AFMF layer",
              defaultInstRes.executed
              && defaultInstRes.vulkanICDInstalled
              && fm.fileExists(atPath: afmfRoot.appendingPathComponent("Library/Vulkan/icd.d/radeon_icd.x86_64.json").path)
              && fm.fileExists(atPath: installedAFMFLib.path)
              && fm.fileExists(atPath: installedAFMFJson.path))

        let afmfUninst = try SystemDiskInstaller.uninstall(
            options: UninstallOptions(removeDenylist: true, dryRun: false, allowNonRootSandbox: true),
            env: afmfEnv
        )
        check("Uninstall removes both installed AFMF files and Vulkan ICD",
              afmfUninst.executed
              && !fm.fileExists(atPath: installedAFMFLib.path)
              && !fm.fileExists(atPath: installedAFMFJson.path)
              && !fm.fileExists(atPath: afmfRoot.appendingPathComponent("Library/Vulkan/icd.d/radeon_icd.x86_64.json").path))

        // 5. Invalid AFMF manifest (wrong library_path) fails closed before touching disk
        let badAFMFManifest = afmfValidManifest.replacingOccurrences(
            of: "/usr/local/lib/libgarnet_afmf_layer.dylib",
            with: "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libgarnet_afmf_layer.dylib"
        )
        try Data(badAFMFManifest.utf8).write(to: afmfPayloadDir.appendingPathComponent("garnet_afmf_layer.json"))
        try regenerateSHA256SUMS(at: afmfFix.payloadDir)
        var rejectedBadAFMF = false
        do {
            _ = try SystemDiskInstaller.install(
                payloadURL: afmfFix.payloadDir,
                options: InstallOptions(dryRun: true, verifyCodeSignatures: false, allowNonRootSandbox: true),
                env: afmfEnv
            )
        } catch SystemInstallError.payloadInvalid {
            rejectedBadAFMF = true
        }
        check("Installer rejects optional/afmf manifest with wrong library_path", rejectedBadAFMF)

        // 6. Without optional/afmf, foreign symlinked /usr/local/share/vulkan is tolerated cleanly
        let noAfmfRoot = tempRoot.appendingPathComponent("sysroot-vulkan-share-symlink")
        try fm.createDirectory(at: noAfmfRoot, withIntermediateDirectories: true)
        let noAfmfFix = try buildSyntheticKCsAndPayload(root: noAfmfRoot, iopciData: iopci)
        let noAfmfMock = MockCommandRunner()
        let noAfmfEnv = HostEnvironment(
            sysRoot: noAfmfRoot,
            bootKCPath: "/kcs/BootKernelExtensions.kc",
            systemKCPath: "/kcs/SystemKernelExtensions.kc",
            runner: noAfmfMock,
            effectiveUID: 501
        )
        let foreignVulkanOutside = tempRoot.appendingPathComponent("foreign-vulkan-share-outside")
        try fm.createDirectory(at: foreignVulkanOutside, withIntermediateDirectories: true)
        let noAfmfUsrLocalShare = noAfmfRoot.appendingPathComponent("usr/local/share")
        try fm.createDirectory(at: noAfmfUsrLocalShare, withIntermediateDirectories: true)
        let noAfmfVulkanShareLink = noAfmfUsrLocalShare.appendingPathComponent("vulkan")
        try fm.createSymbolicLink(at: noAfmfVulkanShareLink, withDestinationURL: foreignVulkanOutside)

        let noVkSymRes = try SystemDiskInstaller.install(
            payloadURL: noAfmfFix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true),
            env: noAfmfEnv
        )
        let outsideAfterNoVk = (try? fm.contentsOfDirectory(atPath: foreignVulkanOutside.path)) ?? ["<err>"]
        check("Installer without AFMF succeeds with installVulkanICD=false when /usr/local/share/vulkan is a symlink",
              noVkSymRes.executed
              && !noVkSymRes.vulkanICDInstalled
              && outsideAfterNoVk.isEmpty)

        let withVkSymRes = try SystemDiskInstaller.install(
            payloadURL: noAfmfFix.payloadDir,
            options: InstallOptions(installVulkanICD: true, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true),
            env: noAfmfEnv
        )
        let outsideAfterWithVk = (try? fm.contentsOfDirectory(atPath: foreignVulkanOutside.path)) ?? ["<err>"]
        check("Installer without AFMF succeeds with installVulkanICD=true when /usr/local/share/vulkan is a symlink without writing through it",
              withVkSymRes.executed
              && withVkSymRes.vulkanICDInstalled
              && fm.fileExists(atPath: noAfmfEnv.url(forSystemPath: GarnetPaths.vulkanICDPath).path)
              && fm.fileExists(atPath: noAfmfEnv.url(forSystemPath: GarnetPaths.vulkanEnvAgentPath).path)
              && outsideAfterWithVk.isEmpty
              && withVkSymRes.message.contains("skipped optional /usr/local/share/vulkan/icd.d"))
    }

    static func runPowerFeatureTests(tempRoot: URL) throws {
        // 1. PowerFeatureOptions defaults: idleGpuSleep, displayPowerFirmware & acpiS3Sleep ON, opt-ins (subvp, runpm) OFF, zero boot-arg tokens
        let defaults = OpenCoreValidator.PowerFeatureOptions()
        check("PowerFeatureOptions defaults: gfxoff, dmcub-fw & s3 ON, opt-ins OFF",
              defaults.idleGpuSleep && defaults.displayPowerFirmware && !defaults.highRefreshMemorySaving
              && defaults.acpiS3Sleep && !defaults.runtimePM)
        check("PowerFeatureOptions defaults produce no boot-arg tokens",
              defaults.bootArgTokens.isEmpty)

        // 2. Read power features from existing boot-args
        let parsed = OpenCoreValidator.PowerFeatureOptions.from(bootArgs: "garnet=1 garnet-gfxoff=1 garnet-dmcub-fw=1 garnet-subvp=1 garnet-subvp-stage=4")
        check("PowerFeatureOptions.from reads gfxoff", parsed.idleGpuSleep)
        check("PowerFeatureOptions.from reads dmcub-fw", parsed.displayPowerFirmware)
        check("PowerFeatureOptions.from reads subvp", parsed.highRefreshMemorySaving)

        // 3. Absent power tokens parse as default-ON gfxoff, dmcub-fw & s3 and opt-ins OFF; explicit =0 disables each
        let parsedDefault = OpenCoreValidator.PowerFeatureOptions.from(bootArgs: "garnet=1 garnet-stage=17")
        check("PowerFeatureOptions.from absent tokens leave gfxoff, dmcub-fw & s3 ON and opt-ins OFF",
              parsedDefault.idleGpuSleep && parsedDefault.displayPowerFirmware && parsedDefault.acpiS3Sleep && !parsedDefault.highRefreshMemorySaving)
        let parsedDmubOff = OpenCoreValidator.PowerFeatureOptions.from(bootArgs: "garnet=1 garnet-gfxoff=0 garnet-dmcub-fw=0 garnet-s3=0")
        check("PowerFeatureOptions.from honors garnet-gfxoff=0, garnet-dmcub-fw=0 and garnet-s3=0 kill-switches",
              !parsedDmubOff.idleGpuSleep && !parsedDmubOff.displayPowerFirmware && !parsedDmubOff.highRefreshMemorySaving && !parsedDmubOff.acpiS3Sleep)

        // 4. Enabling highRefreshMemorySaving auto-enables displayPowerFirmware (without emitting redundant =1)
        var opts = OpenCoreValidator.PowerFeatureOptions(displayPowerFirmware: false, highRefreshMemorySaving: true)
        let resolved = opts.resolved()
        check("PowerFeatureOptions resolved: subvp enables dmcub-fw", resolved.displayPowerFirmware && resolved.highRefreshMemorySaving)
        let tokens = resolved.bootArgTokens
        check("PowerFeatureOptions resolved tokens emit subvp+subvp-stage without redundant dmcub-fw=1",
              !tokens.contains("garnet-dmcub-fw=1") && !tokens.contains("garnet-dmcub-fw=0")
              && tokens.contains("garnet-subvp=1") && tokens.contains("garnet-subvp-stage=4"))

        // 5. Disabling displayPowerFirmware writes garnet-dmcub-fw=0 when subvp is off
        opts = OpenCoreValidator.PowerFeatureOptions(displayPowerFirmware: false, highRefreshMemorySaving: true)
        let r2 = opts.resolved()
        check("PowerFeatureOptions resolved: subvp forces dmcub-fw on", r2.displayPowerFirmware)
        let r3 = OpenCoreValidator.PowerFeatureOptions(displayPowerFirmware: false, highRefreshMemorySaving: false).resolved()
        check("PowerFeatureOptions resolved: disabling dmcub-fw emits garnet-dmcub-fw=0",
              !r3.displayPowerFirmware && !r3.highRefreshMemorySaving && r3.bootArgTokens == ["garnet-dmcub-fw=0"])

        // 6. Toggle on/off round-trips through boot-args (both default-ON and disabled dmcub-fw/gfxoff)
        let allOn = OpenCoreValidator.PowerFeatureOptions(idleGpuSleep: true, displayPowerFirmware: true, highRefreshMemorySaving: true)
        let allOnTokens = allOn.resolved().bootArgTokens
        let roundTrip = OpenCoreValidator.PowerFeatureOptions.from(bootArgs: allOnTokens.joined(separator: " "))
        check("PowerFeatureOptions round-trips through boot-args",
              roundTrip.idleGpuSleep && roundTrip.displayPowerFirmware && roundTrip.highRefreshMemorySaving)
        let dmubOffRoundTrip = OpenCoreValidator.PowerFeatureOptions.from(bootArgs: r3.bootArgTokens.joined(separator: " "))
        check("PowerFeatureOptions round-trips disabled dmcub-fw through garnet-dmcub-fw=0",
              !dmubOffRoundTrip.displayPowerFirmware && !dmubOffRoundTrip.highRefreshMemorySaving)

        // 7. Only gfxoff kill-switch toggle (default ON, =0 disables)
        let gfxOff = OpenCoreValidator.PowerFeatureOptions(idleGpuSleep: false)
        check("PowerFeatureOptions emits garnet-gfxoff=0 when gfxoff disabled",
              gfxOff.bootArgTokens == ["garnet-gfxoff=0"])
        let gfxOffRoundTrip = OpenCoreValidator.PowerFeatureOptions.from(bootArgs: gfxOff.bootArgTokens.joined(separator: " "))
        check("PowerFeatureOptions round-trips disabled gfxoff through garnet-gfxoff=0",
              !gfxOffRoundTrip.idleGpuSleep && gfxOffRoundTrip.displayPowerFirmware && gfxOffRoundTrip.acpiS3Sleep)
        let gfxOn = OpenCoreValidator.PowerFeatureOptions(idleGpuSleep: true)
        check("PowerFeatureOptions omits redundant garnet-gfxoff=1 when gfxoff enabled",
              gfxOn.bootArgTokens.isEmpty)

        // 7b. S3 (default ON, =0 kill-switch) / RunPM power options round-trip and garnet-mall=0 override on SubVP
        let s3OffRunPmOpts = OpenCoreValidator.PowerFeatureOptions(acpiS3Sleep: false, runtimePM: true)
        check("PowerFeatureOptions emits garnet-s3=0 when S3 disabled and garnet-runpm=1 when RunPM enabled",
              s3OffRunPmOpts.bootArgTokens == ["garnet-s3=0", "garnet-runpm=1"])
        let parsedS3RunPm = OpenCoreValidator.PowerFeatureOptions.from(bootArgs: "garnet-s3=1 garnet-runpm=1 garnet-subvp=1 garnet-mall=0")
        let parsedS3Off = OpenCoreValidator.PowerFeatureOptions.from(bootArgs: "garnet-s3=0 garnet-runpm=1")
        check("PowerFeatureOptions.from parses S3/RunPM and honors garnet-s3=0 and garnet-mall=0 kill-switches",
              parsedS3RunPm.acpiS3Sleep && parsedS3RunPm.runtimePM && !parsedS3RunPm.highRefreshMemorySaving
              && !parsedS3Off.acpiS3Sleep && parsedS3Off.runtimePM)

        // 8. Validate with power tokens should PASS (not flagged as errors)
        let withPowerPlist = makeOCPlist(
            bootArgs: "-v garnet=1 garnet-interrupts=1 garnet-stage=17 garnet-native=1 garnet-metal=1 garnet-metal-disp=1 garnet-metal-ws=1 garnet-multisession=1 garnet-apps=1 garnet-apps-all=1 amfi=0x80 garnet-full-bar=1 garnet-gfxoff=1 garnet-dmcub-fw=1 garnet-subvp=1 garnet-subvp-stage=4"
        )
        let ocDir = tempRoot.appendingPathComponent("oc-power")
        try FileManager.default.createDirectory(at: ocDir, withIntermediateDirectories: true)
        let pwrURL = ocDir.appendingPathComponent("config-power.plist")
        try writePlist(withPowerPlist, to: pwrURL)
        let pwrReport = try OpenCoreValidator.validate(configURL: pwrURL, mode: .full)
        check("OC validate passes with valid power boot-args", pwrReport.valid)

        // 9. StatusAndDiagnostics PowerFeatureStatus parsing and badge labels
        let pfs1 = PowerFeatureStatus(gfxOff: "armed", dalDmub: "active", dalDmubFams2Ver: nil, subVP: "active")
        check("PowerFeatureStatus badges active", pfs1.gfxOffBadge == "Active" && pfs1.dalDmubBadge == "Active" && pfs1.subVPBadge == "Active")

        let pfs2 = PowerFeatureStatus(gfxOff: nil, dalDmub: nil, dalDmubFams2Ver: nil, subVP: nil)
        check("PowerFeatureStatus badges off for nil", pfs2.gfxOffBadge == "Off" && pfs2.dalDmubBadge == "Off" && pfs2.subVPBadge == "Off")

        let pfs3 = PowerFeatureStatus(gfxOff: "refused:thermal", dalDmub: "vbios:unsupported", dalDmubFams2Ver: "FAMS2 2.1", subVP: "not-needed")
        check("PowerFeatureStatus badges special states",
              pfs3.gfxOffBadge == "Refused" && pfs3.dalDmubBadge == "Off" && pfs3.subVPBadge == "Not needed")

        let pfs4 = PowerFeatureStatus(gfxOff: "faulted", dalDmub: nil, dalDmubFams2Ver: nil, subVP: "fallback:timeout")
        check("PowerFeatureStatus badges faulted/fallback", pfs4.gfxOffBadge == "Faulted" && pfs4.subVPBadge == "Fallback")

        let pfs5 = PowerFeatureStatus(gfxOff: "off", dalDmub: "handoff-timeout", dalDmubFams2Ver: nil, subVP: "staged:3")
        check("PowerFeatureStatus staged subvp is Active and dalDmub failure is Fallback",
              pfs5.subVPBadge == "Active" && pfs5.dalDmubBadge == "Fallback")
        let pfs6 = PowerFeatureStatus(gfxOff: "disabled", dalDmub: nil, dalDmubFams2Ver: nil, subVP: nil)
        let pfs7 = PowerFeatureStatus(gfxOff: "disabled-late-allow", dalDmub: nil, dalDmubFams2Ver: nil, subVP: nil)
        let pfs8 = PowerFeatureStatus(gfxOff: "blocked", dalDmub: nil, dalDmubFams2Ver: nil, subVP: nil)
        check("PowerFeatureStatus maps disabled to Off and blocked/late-allow to Refused",
              pfs6.gfxOffBadge == "Off" && pfs7.gfxOffBadge == "Refused" && pfs8.gfxOffBadge == "Refused")

        // 10. DiagnosticsManager.collectStatus parses live IORegistry power properties (active, zero FAMS2, failure, absent)
        let mock = MockCommandRunner()
        let statusEnv = HostEnvironment(sysRoot: tempRoot, runner: mock, effectiveUID: 501)
        let liveStatus = DiagnosticsManager.collectStatus(env: statusEnv)
        check("collectStatus parses active power IORegistry keys and FAMS2 2.1",
              liveStatus.powerFeatures.gfxOff == "armed"
              && liveStatus.powerFeatures.gfxOffBadge == "Active"
              && liveStatus.powerFeatures.dalDmub == "active"
              && liveStatus.powerFeatures.dalDmubBadge == "Active"
              && liveStatus.powerFeatures.dalDmubFams2Ver == "FAMS2 2.1"
              && liveStatus.powerFeatures.subVP == "active"
              && liveStatus.powerFeatures.subVPBadge == "Active")

        mock.garnetDriverIoreg = "\"Garnet,GfxOff\" = \"off\"\n\"Garnet,DalDmub\" = \"stage2-timeout\"\n\"Garnet,DalDmubFams2Ver\" = 0\n\"Garnet,SubVP\" = \"not-needed\""
        let edgeStatus = DiagnosticsManager.collectStatus(env: statusEnv)
        check("collectStatus guards FAMS2=0 as nil and maps DMUB failure stage to Fallback",
              edgeStatus.powerFeatures.dalDmubFams2Ver == nil
              && edgeStatus.powerFeatures.dalDmubBadge == "Fallback"
              && edgeStatus.powerFeatures.subVPBadge == "Not needed")

        mock.garnetDriverIoreg = "\"ReBAR,BAR0,CurrentMB\" = 16384"
        let absentStatus = DiagnosticsManager.collectStatus(env: statusEnv)
        check("collectStatus handles absent power keys gracefully",
              absentStatus.powerFeatures.gfxOff == nil && absentStatus.powerFeatures.gfxOffBadge == "Off"
              && absentStatus.powerFeatures.dalDmub == nil && absentStatus.powerFeatures.dalDmubBadge == "Off"
              && absentStatus.powerFeatures.dalDmubFams2Ver == nil
              && absentStatus.powerFeatures.subVP == nil && absentStatus.powerFeatures.subVPBadge == "Off")

        // 11. End-to-end OpenCoreValidator.configure + readPowerOptions round-trip
        let roundTripDir = tempRoot.appendingPathComponent("oc-power-roundtrip/EFI/OC")
        try FileManager.default.createDirectory(at: roundTripDir, withIntermediateDirectories: true)
        let rtConfigURL = roundTripDir.appendingPathComponent("config.plist")
        let initialPlist = makeOCPlist(
            exts: [("Lilu.kext", true), ("VirtualSMC.kext", true)],
            resizeApple: 0,
            resizeUefi: 0,
            bootArgs: "-v keepsyms=1 alcid=11"
        )
        try writePlist(initialPlist, to: rtConfigURL)

        func readBootArgs(_ url: URL) throws -> Set<String> {
            let d = try Data(contentsOf: url)
            let root = try PropertyListSerialization.propertyList(from: d, options: [], format: nil) as? [String: Any]
            let nvAdd = (((root?["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any]) ?? [:]
            let s = (nvAdd["boot-args"] as? String) ?? ""
            return Set(s.split(whereSeparator: { $0.isWhitespace }).map(String.init))
        }

        // 11a. Default options leave all power args absent (gfxoff, dmcub-fw & s3 default ON, opt-ins OFF) while preserving unrelated args
        let resOff = try OpenCoreValidator.configure(targetURL: rtConfigURL, mode: .modeSmall, payloadURL: nil)
        let argsOff = try readBootArgs(rtConfigURL)
        check("OC configure defaults leave power args absent and keep keepsyms=1",
              resOff.report.valid
              && argsOff.contains("keepsyms=1") && argsOff.contains("alcid=11")
              && !argsOff.contains(where: { $0.hasPrefix("garnet-gfxoff=") || $0.hasPrefix("garnet-dmcub-fw=") || $0.hasPrefix("garnet-subvp=") || $0.hasPrefix("garnet-subvp-stage=") }))
        let readOff = try OpenCoreValidator.readPowerOptions(configURL: rtConfigURL)
        check("OC readPowerOptions returns default PowerFeatureOptions after default configure",
              readOff == OpenCoreValidator.PowerFeatureOptions())

        // 11b. Enabling subvp + runpm auto-enables dmcub-fw & keeps default-ON gfxoff/S3 without redundant =1
        let enableOpts = OpenCoreValidator.PowerFeatureOptions(idleGpuSleep: true, displayPowerFirmware: false, highRefreshMemorySaving: true, acpiS3Sleep: true, runtimePM: true)
        let resOn = try OpenCoreValidator.configure(targetURL: rtConfigURL, mode: .modeSmall, payloadURL: nil, powerOptions: enableOpts)
        let argsOn = try readBootArgs(rtConfigURL)
        check("OC configure with power options writes opt-in tokens without redundant gfxoff=1, dmcub-fw=1, or garnet-s3=1",
              resOn.report.valid
              && argsOn.contains("keepsyms=1") && argsOn.contains("alcid=11")
              && !argsOn.contains("garnet-gfxoff=1") && !argsOn.contains("garnet-gfxoff=0")
              && !argsOn.contains("garnet-dmcub-fw=1") && !argsOn.contains("garnet-dmcub-fw=0")
              && argsOn.contains("garnet-subvp=1") && argsOn.contains("garnet-subvp-stage=4")
              && !argsOn.contains("garnet-s3=1") && !argsOn.contains("garnet-s3=0")
              && argsOn.contains("garnet-runpm=1"))
        let readOn = try OpenCoreValidator.readPowerOptions(configURL: rtConfigURL)
        check("OC readPowerOptions reads enabled power options back accurately",
              readOn.idleGpuSleep && readOn.displayPowerFirmware && readOn.highRefreshMemorySaving
              && readOn.acpiS3Sleep && readOn.runtimePM)

        // 11b2. Disabling idleGpuSleep, displayPowerFirmware, and acpiS3Sleep explicitly writes =0 kill-switches
        let disableDmubOpts = OpenCoreValidator.PowerFeatureOptions(idleGpuSleep: false, displayPowerFirmware: false, acpiS3Sleep: false)
        let resDmubOff = try OpenCoreValidator.configure(targetURL: rtConfigURL, mode: .modeSmall, payloadURL: nil, powerOptions: disableDmubOpts)
        let argsDmubOff = try readBootArgs(rtConfigURL)
        let readDmubOff = try OpenCoreValidator.readPowerOptions(configURL: rtConfigURL)
        check("OC configure disabling idleGpuSleep, displayPowerFirmware & acpiS3Sleep writes =0 kill-switches and reads back false",
              resDmubOff.report.valid
              && argsDmubOff.contains("garnet-gfxoff=0") && !readDmubOff.idleGpuSleep
              && argsDmubOff.contains("garnet-dmcub-fw=0") && !readDmubOff.displayPowerFirmware
              && argsDmubOff.contains("garnet-s3=0") && !readDmubOff.acpiS3Sleep)

        // 11c. Re-configuring with defaults strips garnet-gfxoff=0, garnet-dmcub-fw=0, garnet-s3=0, and all opt-in tokens while keeping keepsyms=1
        let resReset = try OpenCoreValidator.configure(targetURL: rtConfigURL, mode: .modeSmall, payloadURL: nil, powerOptions: OpenCoreValidator.PowerFeatureOptions())
        let argsReset = try readBootArgs(rtConfigURL)
        check("OC configure resetting to defaults strips power args and keeps keepsyms=1",
              resReset.report.valid
              && argsReset.contains("keepsyms=1") && argsReset.contains("alcid=11")
              && !argsReset.contains("garnet-gfxoff=1") && !argsReset.contains("garnet-gfxoff=0")
              && !argsReset.contains("garnet-dmcub-fw=1") && !argsReset.contains("garnet-dmcub-fw=0")
              && !argsReset.contains("garnet-subvp=1") && !argsReset.contains("garnet-subvp-stage=4")
              && !argsReset.contains("garnet-s3=1") && !argsReset.contains("garnet-s3=0") && !argsReset.contains("garnet-runpm=1"))
        let readReset = try OpenCoreValidator.readPowerOptions(configURL: rtConfigURL)
        check("OC readPowerOptions returns default options after reset",
              readReset == OpenCoreValidator.PowerFeatureOptions())

        // 12. S3 / RunPM / PAT-WC / display color boot-arg guidance and strip-only cleanup
        let s3Dir = tempRoot.appendingPathComponent("oc-s3-display/EFI/OC")
        try FileManager.default.createDirectory(at: s3Dir, withIntermediateDirectories: true)
        let s3ConfigURL = s3Dir.appendingPathComponent("config.plist")
        let s3Plist = makeOCPlist(
            bootArgs: "-v keepsyms=1 amfi=0x80 garnet-s3=1 garnet-runpm=1 garnet-pat-wc=1 garnet-linkbpc=10 garnet-fb30=1 garnet-hdradv=1 garnet-hdr10=1"
        )
        try writePlist(s3Plist, to: s3ConfigURL)
        let s3Report = try OpenCoreValidator.validate(configURL: s3ConfigURL, mode: .full)
        check("OC validate accepts S3, RunPM, PAT-WC, and 10-bit/HDR boot-args with info guidance",
              s3Report.valid
              && s3Report.warnCount == 0
              && s3Report.findings.contains(where: { $0.severity == .info && $0.keyPath == "NVRAM.boot-args[garnet-s3]" })
              && s3Report.findings.contains(where: { $0.severity == .info && $0.keyPath == "NVRAM.boot-args[garnet-runpm]" })
              && s3Report.findings.contains(where: { $0.severity == .info && $0.keyPath == "NVRAM.boot-args[garnet-pat-wc]" }))

        let badColorURL = s3Dir.appendingPathComponent("config-bad-color.plist")
        try writePlist(makeOCPlist(bootArgs: "-v amfi=0x80 garnet-linkbpc=99 garnet-fb30=2"), to: badColorURL)
        let badColorReport = try OpenCoreValidator.validate(configURL: badColorURL, mode: .full)
        check("OC validate warns on unexpected garnet-linkbpc / garnet-fb30 values",
              badColorReport.valid
              && badColorReport.findings.contains(where: { $0.severity == .warn && $0.keyPath == "NVRAM.boot-args[garnet-linkbpc]" })
              && badColorReport.findings.contains(where: { $0.severity == .warn && $0.keyPath == "NVRAM.boot-args[garnet-fb30]" }))

        _ = try OpenCoreValidator.restore(targetURL: s3ConfigURL, stripOnly: true)
        let strippedArgs = try readBootArgs(s3ConfigURL)
        check("OC restore --strip-only strips S3, RunPM, PAT-WC, and 10-bit/HDR boot-args while keeping keepsyms=1",
              strippedArgs.contains("keepsyms=1")
              && !strippedArgs.contains(where: {
                  $0.hasPrefix("garnet-s3=") || $0.hasPrefix("garnet-runpm=") || $0.hasPrefix("garnet-pat-wc=")
                  || $0.hasPrefix("garnet-linkbpc=") || $0.hasPrefix("garnet-fb30=")
                  || $0.hasPrefix("garnet-hdradv=") || $0.hasPrefix("garnet-hdr10=")
              }))

        // 13. StatusAndDiagnostics S3 / RunPM / PAT / Thermal IORegistry parsing and absent tolerance
        let diagMock = MockCommandRunner()
        diagMock.garnetDriverIoreg = """
            "ReBAR,BAR0,CurrentMB" = 16384
            "Garnet,S3Status" = "armed (cycles=2 lastEvict=1024MiB rebar=restored)"
            "Garnet,RunPmStatus" = "BAMACO D0 (blocker=active-display)"
            "Garnet,PatStatus" = "pa6=wc (16/16 cores verified)"
            "Garnet,Thermal" = "edge=41C hotspot=46C mem=48C fan=0rpm"
            """
        let diagSysRoot = tempRoot.appendingPathComponent("diag-mediaext-root")
        let diagEnv = HostEnvironment(sysRoot: diagSysRoot, runner: diagMock, effectiveUID: 501)
        let diagRep = DiagnosticsManager.collectStatus(env: diagEnv)
        check("collectStatus parses Garnet,S3Status, RunPmStatus, PatStatus, and Thermal",
              diagRep.s3Status == "armed (cycles=2 lastEvict=1024MiB rebar=restored)"
              && diagRep.runPmStatus == "BAMACO D0 (blocker=active-display)"
              && diagRep.patStatus == "pa6=wc (16/16 cores verified)"
              && diagRep.thermalStatus == "edge=41C hotspot=46C mem=48C fan=0rpm"
              && !diagRep.mediaExtension.embedded
              && !diagRep.mediaExtension.registered)

        diagMock.garnetDriverIoreg = "\"ReBAR,BAR0,CurrentMB\" = 256"
        let olderKextRep = DiagnosticsManager.collectStatus(env: diagEnv)
        check("collectStatus leaves S3/RunPM/PAT/Thermal nil on older kexts without failing",
              olderKextRep.s3OptIn == nil
              && olderKextRep.s3State == nil
              && olderKextRep.s3Status == nil
              && olderKextRep.runPmStatus == nil
              && olderKextRep.patStatus == nil
              && olderKextRep.thermalStatus == nil
              && !olderKextRep.s3Telemetry.isAvailable
              && !olderKextRep.runPmTelemetry.isAvailable)

        // 13b. Structured Garnet,S3OptIn / Garnet,S3State / Garnet,S3Status / Garnet,RunPmStatus parsing
        diagMock.garnetDriverIoreg = """
            "ReBAR,BAR0,CurrentMB" = 16384
            "Garnet,S3OptIn" = Yes
            "Garnet,S3State" = "running"
            "Garnet,S3Status" = "ok"
            "Garnet,RunPmStatus" = "armed:mode=bamaco,caps=0x3,enters=4,wakes=4,audio=1,audio_d3=1"
            """
        let s3ActiveRep = DiagnosticsManager.collectStatus(env: diagEnv)
        check("collectStatus parses structured S3OptIn/S3State/S3Status and RunPmStatus (armed BAMACO)",
              s3ActiveRep.s3OptIn == true
              && s3ActiveRep.s3State == "running"
              && s3ActiveRep.s3Status == "ok"
              && s3ActiveRep.s3Telemetry.isAvailable
              && s3ActiveRep.s3Telemetry.badge == "Active"
              && s3ActiveRep.s3Telemetry.summary == "state=running | ok"
              && !s3ActiveRep.s3Telemetry.isQuarantined
              && s3ActiveRep.runPmTelemetry.isAvailable
              && s3ActiveRep.runPmTelemetry.detail == "armed"
              && s3ActiveRep.runPmTelemetry.mode == "bamaco"
              && s3ActiveRep.runPmTelemetry.caps == "0x3"
              && s3ActiveRep.runPmTelemetry.enters == 4
              && s3ActiveRep.runPmTelemetry.wakes == 4
              && s3ActiveRep.runPmTelemetry.audioPresent == true
              && s3ActiveRep.runPmTelemetry.audioInD3 == true
              && s3ActiveRep.runPmTelemetry.badge == "Active"
              && s3ActiveRep.runPmTelemetry.summary == "armed, mode=bamaco, cycles=4/4, audio=D3, caps=0x3")

        diagMock.garnetDriverIoreg = """
            "Garnet,S3OptIn" = Yes
            "Garnet,S3State" = "wake-quarantined"
            "Garnet,S3Status" = "quarantined-hw-resume"
            "Garnet,RunPmStatus" = "quarantined:hw-resume-failed:mode=baco,caps=0x1,enters=1,wakes=0,audio=1,audio_d3=0"
            """
        let s3QuarRep = DiagnosticsManager.collectStatus(env: diagEnv)
        check("collectStatus classifies quarantined S3State and colon-prefixed quarantined RunPmStatus",
              s3QuarRep.s3State == "wake-quarantined"
              && s3QuarRep.s3Telemetry.isQuarantined
              && s3QuarRep.s3Telemetry.badge == "Quarantined"
              && s3QuarRep.runPmTelemetry.isQuarantined
              && s3QuarRep.runPmTelemetry.detail == "quarantined:hw-resume-failed"
              && s3QuarRep.runPmTelemetry.mode == "baco"
              && s3QuarRep.runPmTelemetry.audioPresent == true
              && s3QuarRep.runPmTelemetry.audioInD3 == false
              && s3QuarRep.runPmTelemetry.badge == "Quarantined")

        let s3Refused = S3Telemetry(optIn: true, state: "running", status: "refused-oom-budget")
        let s3Disabled = S3Telemetry(optIn: false, state: "running", status: "disabled")
        let runPmBlocked = RunPmTelemetry.parse("audio-active:mode=bamaco,caps=0x3,enters=0,wakes=0,audio=1,audio_d3=0")
        let runPmSuspended = RunPmTelemetry.parse("suspended-bamaco:mode=bamaco,caps=0x3,enters=2,wakes=1,audio=1,audio_d3=1")
        let runPmDisabled = RunPmTelemetry.parse("disabled:mode=off,caps=0x0,enters=0,wakes=0,audio=0,audio_d3=0")
        let runPmLegacy = RunPmTelemetry.parse("BAMACO D0 (blocker=active-display)")
        check("S3Telemetry and RunPmTelemetry classify refused, disabled, blocked, suspended, and legacy values",
              s3Refused.isRefused && s3Refused.badge == "Refused"
              && s3Disabled.badge == "Off"
              && runPmBlocked.badge == "Blocked" && runPmBlocked.summary == "audio-active, mode=bamaco, cycles=0/0, audio=D0, caps=0x3"
              && runPmSuspended.badge == "Suspended"
              && runPmDisabled.badge == "Off" && runPmDisabled.summary == "disabled, mode=off, cycles=0/0, audio=none, caps=0x0"
              && runPmLegacy.badge == "Blocked" && runPmLegacy.summary == "BAMACO D0 (blocker=active-display)")

        // 14. MediaExtension path constant, pluginkit parser, LaunchServices SettingsStore Election, and embedded bundle detection
        check("GarnetPaths.mediaExtensionBundleRelPath matches Contents/PlugIns/GarnetVideoDecoder.appex",
              GarnetPaths.mediaExtensionBundleRelPath == "Contents/PlugIns/GarnetVideoDecoder.appex")
        check("GarnetPaths.launchServicesSettingsStoreRelPath matches macOS LaunchServices SettingsStore",
              GarnetPaths.launchServicesSettingsStoreRelPath == "Library/Preferences/com.apple.LaunchServices/com.apple.LaunchServices.SettingsStore.sql")

        let pkEnabled = MediaExtensionStatus.parsePluginkitOutput(
            "+    org.garnet.app.videodecoder(0.2.0)\t11111111-2222-3333-4444-555555555555\t/Applications/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex\n"
        )
        let pkUnelected = MediaExtensionStatus.parsePluginkitOutput(
            "     org.garnet.app.videodecoder(0.2.0)\t11111111-2222-3333-4444-555555555555\t/Applications/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex\n"
        )
        let pkDisabled = MediaExtensionStatus.parsePluginkitOutput(
            "-    org.garnet.app.videodecoder(0.2.0)\t11111111-2222-3333-4444-555555555555\t/Applications/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex\n"
        )
        let pkEmpty = MediaExtensionStatus.parsePluginkitOutput("     com.other.decoder(1.0)\n")
        check("MediaExtensionStatus.parsePluginkitOutput classifies enabled, unelected, disabled, and absent",
              pkEnabled.registered && pkEnabled.enabled
              && pkUnelected.registered && !pkUnelected.enabled
              && pkDisabled.registered && !pkDisabled.enabled
              && !pkEmpty.registered && !pkEmpty.enabled)

        check("MediaExtensionStatus.parseLaunchServicesElectionOutput handles 1, 257 (enabled), 2, 258 (disabled), and 0/empty/invalid (nil)",
              MediaExtensionStatus.parseLaunchServicesElectionOutput("1\n") == true
              && MediaExtensionStatus.parseLaunchServicesElectionOutput("  257 \n") == true
              && MediaExtensionStatus.parseLaunchServicesElectionOutput("2\n") == false
              && MediaExtensionStatus.parseLaunchServicesElectionOutput("258\n") == false
              && MediaExtensionStatus.parseLaunchServicesElectionOutput("0\n") == nil
              && MediaExtensionStatus.parseLaunchServicesElectionOutput("") == nil
              && MediaExtensionStatus.parseLaunchServicesElectionOutput("Error: no such table\n") == nil)

        check("MediaExtensionStatus.resolveEnabled prefers explicit SettingsStore election over pluginkit prefix",
              MediaExtensionStatus.resolveEnabled(pluginkitEnabled: false, electionEnabled: true) == true
              && MediaExtensionStatus.resolveEnabled(pluginkitEnabled: true, electionEnabled: false) == false
              && MediaExtensionStatus.resolveEnabled(pluginkitEnabled: true, electionEnabled: nil) == true
              && MediaExtensionStatus.resolveEnabled(pluginkitEnabled: false, electionEnabled: nil) == false)

        let sudoHomes = HostEnvironment.resolveCandidateUserHomes(
            effectiveUID: 0,
            environment: ["SUDO_USER": "alice"],
            currentHome: "/var/root",
            lookupUserHome: { $0 == "alice" ? "/Users/alice" : nil },
            consoleUserHome: { "/Users/console" }
        )
        let badSudoHomes = HostEnvironment.resolveCandidateUserHomes(
            effectiveUID: 0,
            environment: ["SUDO_USER": "../etc"],
            currentHome: "/var/root",
            lookupUserHome: { _ in "/etc" },
            consoleUserHome: { "/Users/console" }
        )
        let normalUserHomes = HostEnvironment.resolveCandidateUserHomes(
            effectiveUID: 501,
            environment: ["SUDO_USER": "ignored"],
            currentHome: "/Users/bob",
            lookupUserHome: { _ in "/Users/ignored" },
            consoleUserHome: { "/Users/console" }
        )
        check("HostEnvironment.resolveCandidateUserHomes prioritizes SUDO_USER/console homes when root and rejects invalid usernames",
              sudoHomes == ["/Users/alice", "/Users/console", "/var/root"]
              && badSudoHomes == ["/Users/console", "/var/root"]
              && normalUserHomes == ["/Users/bob"])

        let extDir = diagSysRoot
            .appendingPathComponent("Applications/Garnet.app")
            .appendingPathComponent(GarnetPaths.mediaExtensionBundleRelPath)
        try FileManager.default.createDirectory(at: extDir, withIntermediateDirectories: true)

        // Missing SettingsStore DB falls back to legacy pluginkit '+' prefix.
        let missingDbEnv = HostEnvironment(
            sysRoot: diagSysRoot,
            runner: diagMock,
            effectiveUID: 501,
            userHomeDirectories: ["/Users/missingdb"]
        )
        diagMock.pluginkitStdout = "+    org.garnet.app.videodecoder(0.2.0)\tUUID\t/Applications/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex\n"
        let embeddedRep = DiagnosticsManager.collectStatus(env: missingDbEnv)
        check("collectStatus falls back to pluginkit '+' when SettingsStore DB is missing",
              embeddedRep.mediaExtension.embedded
              && embeddedRep.mediaExtension.registered
              && embeddedRep.mediaExtension.enabled
              && embeddedRep.mediaExtension.bundlePath == extDir.path)

        // macOS 26 ExtensionKit: pluginkit prints leading spaces (no '+'), Election row = 1 or 257 -> enabled!
        let lsDbURL = diagSysRoot
            .appendingPathComponent("Users/tester")
            .appendingPathComponent(GarnetPaths.launchServicesSettingsStoreRelPath)
        try FileManager.default.createDirectory(at: lsDbURL.deletingLastPathComponent(), withIntermediateDirectories: true)
        try Data("sqlite-fixture".utf8).write(to: lsDbURL)
        let lsEnv = HostEnvironment(
            sysRoot: diagSysRoot,
            runner: diagMock,
            effectiveUID: 501,
            userHomeDirectories: ["/Users/tester"]
        )
        diagMock.pluginkitStdout = "     org.garnet.app.videodecoder(0.2.0)\tUUID\t/Applications/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex\n"
        diagMock.sqliteElectionStdout = "1\n"
        diagMock.sqliteLegacyElectionStdout = ""
        let mac26EnabledRep = DiagnosticsManager.collectStatus(env: lsEnv)
        check("collectStatus detects enabled MediaExtension from SettingsStore Election=1 even without pluginkit '+'",
              mac26EnabledRep.mediaExtension.embedded
              && mac26EnabledRep.mediaExtension.registered
              && mac26EnabledRep.mediaExtension.enabled)

        diagMock.sqliteElectionStdout = "257\n"
        let mac26Enabled257Rep = DiagnosticsManager.collectStatus(env: lsEnv)
        check("collectStatus detects enabled MediaExtension from SettingsStore Election=257 ((val & 0xFF) == 1)",
              mac26Enabled257Rep.mediaExtension.registered && mac26Enabled257Rep.mediaExtension.enabled)

        // Explicit Election=2 overrides pluginkit '+' prefix -> disabled.
        diagMock.pluginkitStdout = "+    org.garnet.app.videodecoder(0.2.0)\tUUID\t/Applications/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex\n"
        diagMock.sqliteElectionStdout = "2\n"
        let mac26DisabledRep = DiagnosticsManager.collectStatus(env: lsEnv)
        check("collectStatus trusts explicit SettingsStore Election=2 as disabled even when pluginkit has '+'",
              mac26DisabledRep.mediaExtension.registered && !mac26DisabledRep.mediaExtension.enabled)

        // Empty Election falls back to LegacyElection=1.
        diagMock.pluginkitStdout = "     org.garnet.app.videodecoder(0.2.0)\tUUID\t/Applications/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex\n"
        diagMock.sqliteElectionStdout = ""
        diagMock.sqliteLegacyElectionStdout = "1\n"
        let legacyElectionRep = DiagnosticsManager.collectStatus(env: lsEnv)
        check("collectStatus falls back to LegacyElection when Election table has no row",
              legacyElectionRep.mediaExtension.registered && legacyElectionRep.mediaExtension.enabled)

        // Registered-but-not-enabled: leading spaces in pluginkit and no Election/LegacyElection row.
        diagMock.sqliteElectionStdout = ""
        diagMock.sqliteLegacyElectionStdout = ""
        let regNotEnabledRep = DiagnosticsManager.collectStatus(env: lsEnv)
        check("collectStatus reports registered-but-not-enabled when both pluginkit and SettingsStore have no election",
              regNotEnabledRep.mediaExtension.embedded
              && regNotEnabledRep.mediaExtension.registered
              && !regNotEnabledRep.mediaExtension.enabled)

        // Root / sudo multi-home check: skips missing /var/root DB and reads /Users/tester DB.
        let rootMultiHomeEnv = HostEnvironment(
            sysRoot: diagSysRoot,
            runner: diagMock,
            effectiveUID: 0,
            userHomeDirectories: ["/var/root", "/Users/tester"]
        )
        diagMock.sqliteElectionStdout = "1\n"
        let sudoStatusRep = DiagnosticsManager.collectStatus(env: rootMultiHomeEnv)
        check("collectStatus checks SUDO_USER/console user SettingsStore DB when running as root",
              sudoStatusRep.mediaExtension.registered && sudoStatusRep.mediaExtension.enabled)

        // Symlinked SettingsStore.sql must be refused (must not invoke sqlite3 on symlink).
        let symDbURL = diagSysRoot
            .appendingPathComponent("Users/symuser")
            .appendingPathComponent(GarnetPaths.launchServicesSettingsStoreRelPath)
        try FileManager.default.createDirectory(at: symDbURL.deletingLastPathComponent(), withIntermediateDirectories: true)
        try FileManager.default.createSymbolicLink(at: symDbURL, withDestinationURL: lsDbURL)
        let symDbEnv = HostEnvironment(
            sysRoot: diagSysRoot,
            runner: diagMock,
            effectiveUID: 501,
            userHomeDirectories: ["/Users/symuser"]
        )
        diagMock.calls.removeAll()
        diagMock.pluginkitStdout = "     org.garnet.app.videodecoder(0.2.0)\tUUID\t/Applications/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex\n"
        diagMock.sqliteElectionStdout = "1\n"
        let symDbRep = DiagnosticsManager.collectStatus(env: symDbEnv)
        check("collectStatus refuses symlinked LaunchServices SettingsStore.sql without invoking sqlite3",
              symDbRep.mediaExtension.registered
              && !symDbRep.mediaExtension.enabled
              && !diagMock.calls.contains(where: { $0.exe == "/usr/bin/sqlite3" }))

        // Symlink at PlugIns/GarnetVideoDecoder.appex must be rejected.
        let symApp = tempRoot.appendingPathComponent("SymlinkGarnet.app")
        try FileManager.default.createDirectory(at: symApp.appendingPathComponent("Contents/PlugIns"), withIntermediateDirectories: true)
        try FileManager.default.createSymbolicLink(
            at: symApp.appendingPathComponent(GarnetPaths.mediaExtensionBundleRelPath),
            withDestinationURL: extDir
        )
        let emptyRoot = tempRoot.appendingPathComponent("diag-symlink-root")
        let symEnv = HostEnvironment(sysRoot: emptyRoot, runner: diagMock, effectiveUID: 501)
        let symRep = DiagnosticsManager.collectStatus(env: symEnv, appBundleURL: symApp)
        check("collectStatus rejects symlinked GarnetVideoDecoder.appex",
              !symRep.mediaExtension.embedded && symRep.mediaExtension.bundlePath == nil)

        // Detailed pluginkit parsing: '-', '!', multi-line stale+enabled precedence, and -i fallback.
        check("GarnetPaths.mediaExtensionSettingsURL targets Login Items & Extensions",
              GarnetPaths.mediaExtensionSettingsURL == "x-apple.systempreferences:com.apple.LoginItems-Settings.extension")
        let pkDetDisabledDash = MediaExtensionStatus.parsePluginkitDetails(
            "-    org.garnet.app.videodecoder(0.2.5)\tUUID\t/Applications/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex\n"
        )
        let pkDetDisabledBang = MediaExtensionStatus.parsePluginkitDetails(
            "!    org.garnet.app.videodecoder(0.2.5)\tUUID\t/Applications/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex\n"
        )
        let pkDetMulti = MediaExtensionStatus.parsePluginkitDetails(
            "     org.garnet.app.videodecoder(0.2.4)\tUUID-OLD\t/Volumes/Old/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex\n"
            + "+    org.garnet.app.videodecoder(0.2.5)\tUUID-NEW\t/Applications/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex\n"
        )
        check("MediaExtensionStatus.parsePluginkitDetails classifies disabled ('-'/'!') and multi-entry enabled precedence",
              pkDetDisabledDash.registered && !pkDetDisabledDash.enabled && pkDetDisabledDash.explicitlyDisabled
              && pkDetDisabledBang.registered && !pkDetDisabledBang.enabled && pkDetDisabledBang.explicitlyDisabled
              && pkDetMulti.registered && pkDetMulti.enabled && !pkDetMulti.explicitlyDisabled)

        // Election=2 sets state == .disabled, needsUserAction == true, and plain-text actionGuidance.
        check("Disabled MediaExtensionStatus surfaces .disabled state and actionable guidance",
              mac26DisabledRep.mediaExtension.state == .disabled
              && mac26DisabledRep.mediaExtension.explicitlyDisabled
              && mac26DisabledRep.mediaExtension.needsUserAction
              && (mac26DisabledRep.mediaExtension.actionGuidance?.contains("Login Items & Extensions") == true)
              && !(mac26DisabledRep.mediaExtension.actionGuidance?.contains("`") ?? true)
              && regNotEnabledRep.mediaExtension.state == .registeredNotEnabled
              && regNotEnabledRep.mediaExtension.needsUserAction
              && !mac26EnabledRep.mediaExtension.needsUserAction
              && mac26EnabledRep.mediaExtension.actionGuidance == nil)

        // Fallback to `pluginkit -m -v -i org.garnet.app.videodecoder` when `-p` output is empty.
        diagMock.pluginkitStdout = ""
        diagMock.pluginkitByIdStdout = "-    org.garnet.app.videodecoder(0.2.5)\tUUID\t/Applications/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex\n"
        diagMock.sqliteElectionStdout = ""
        diagMock.sqliteLegacyElectionStdout = ""
        let byIdRep = DiagnosticsManager.collectStatus(env: lsEnv)
        check("collectStatus falls back to pluginkit -i lookup and detects explicitly disabled extension",
              byIdRep.mediaExtension.registered
              && !byIdRep.mediaExtension.enabled
              && byIdRep.mediaExtension.explicitlyDisabled
              && byIdRep.mediaExtension.state == .disabled
              && byIdRep.mediaExtension.needsUserAction)
        diagMock.pluginkitByIdStdout = ""

        // Backwards-compatible JSON decoding without explicitlyDisabled key.
        let legacyJson = Data("{\"embedded\":true,\"registered\":true,\"enabled\":false,\"bundlePath\":\"/Applications/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex\"}".utf8)
        let decodedLegacy = try JSONDecoder().decode(MediaExtensionStatus.self, from: legacyJson)
        check("MediaExtensionStatus decodes legacy JSON without explicitlyDisabled",
              decodedLegacy.embedded && decodedLegacy.registered && !decodedLegacy.enabled
              && !decodedLegacy.explicitlyDisabled && decodedLegacy.state == .registeredNotEnabled)

        // 15. Proactive LaunchServices / PlugInKit MediaExtension registration helper.
        // 15a. Embedded & unregistered -> calls lsregister -f, pluginkit -a, and best-effort pluginkit -e use; non-fatal under SIP.
        let regAppURL = diagSysRoot.appendingPathComponent("Applications/Garnet.app")
        diagMock.calls.removeAll()
        diagMock.pluginkitStdout = ""
        diagMock.pluginkitByIdStdout = ""
        diagMock.sqliteElectionStdout = ""
        diagMock.sqliteLegacyElectionStdout = ""
        diagMock.lsregisterExitCode = 0
        diagMock.pluginkitAddExitCode = 0
        diagMock.pluginkitUseExitCode = 1
        diagMock.pluginkitStdoutAfterRegister = "     org.garnet.app.videodecoder(0.2.5)\tUUID\t/Applications/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex\n"
        diagMock.pluginkitStdoutAfterUse = nil
        let sipReg = DiagnosticsManager.registerMediaExtension(
            env: lsEnv,
            forceRegister: false,
            attemptEnable: true,
            overrideExplicitDisable: false
        )
        check("registerMediaExtension registers unregistered appex with lsregister -f and pluginkit -a and stays non-fatal when SIP blocks pluginkit -e use",
              sipReg.attempted
              && sipReg.lsregisterSucceeded
              && sipReg.pluginkitAddSucceeded
              && sipReg.pluginkitUseAttempted
              && !sipReg.pluginkitUseSucceeded
              && sipReg.appBundlePath == regAppURL.path
              && sipReg.status.registered
              && !sipReg.status.enabled
              && sipReg.status.state == .registeredNotEnabled
              && !sipReg.message.contains("`")
              && diagMock.calls.contains(where: { $0.exe == GarnetPaths.lsregisterPath && $0.args == ["-f", regAppURL.path] })
              && diagMock.calls.contains(where: { $0.exe == "/usr/bin/pluginkit" && $0.args == ["-a", extDir.path] })
              && diagMock.calls.contains(where: { $0.exe == "/usr/bin/pluginkit" && $0.args == ["-e", "use", "-i", GarnetPaths.mediaExtensionBundleID] }))

        // 15b. Already registered with forceRegister=false -> skips redundant lsregister/pluginkit spawns.
        diagMock.calls.removeAll()
        let skipReg = DiagnosticsManager.registerMediaExtension(
            env: lsEnv,
            forceRegister: false,
            attemptEnable: true,
            overrideExplicitDisable: false
        )
        check("registerMediaExtension skips redundant spawns when already registered and forceRegister is false",
              !skipReg.attempted
              && !diagMock.calls.contains(where: { $0.exe == GarnetPaths.lsregisterPath })
              && !diagMock.calls.contains(where: { $0.exe == "/usr/bin/pluginkit" && ($0.args.first == "-a" || $0.args.first == "-e") }))

        // 15c. Explicitly disabled extension respects user choice unless overrideExplicitDisable=true.
        diagMock.calls.removeAll()
        diagMock.pluginkitStdout = "-    org.garnet.app.videodecoder(0.2.5)\tUUID\t/Applications/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex\n"
        diagMock.pluginkitUseExitCode = 0
        diagMock.pluginkitStdoutAfterRegister = nil
        diagMock.pluginkitStdoutAfterUse = "+    org.garnet.app.videodecoder(0.2.5)\tUUID\t/Applications/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex\n"
        let keepDisabledReg = DiagnosticsManager.registerMediaExtension(
            env: lsEnv,
            forceRegister: true,
            attemptEnable: true,
            overrideExplicitDisable: false
        )
        check("registerMediaExtension refreshes registration without overriding explicit user disable",
              keepDisabledReg.attempted
              && !keepDisabledReg.pluginkitUseAttempted
              && keepDisabledReg.status.state == .disabled)

        let overrideDisabledReg = DiagnosticsManager.registerMediaExtension(
            env: lsEnv,
            forceRegister: true,
            attemptEnable: true,
            overrideExplicitDisable: true
        )
        check("registerMediaExtension attempts pluginkit -e use when user explicitly triggers override",
              overrideDisabledReg.attempted
              && overrideDisabledReg.pluginkitUseAttempted
              && overrideDisabledReg.pluginkitUseSucceeded
              && overrideDisabledReg.status.enabled)
        diagMock.pluginkitStdoutAfterRegister = nil
        diagMock.pluginkitStdoutAfterUse = nil
    }

    static func runOptionalRealKCChecks() throws {
        let envMap = ProcessInfo.processInfo.environment
        guard let kcDir = envMap["GARNET_REAL_KC_DIR"], !kcDir.isEmpty,
              let payloadPath = envMap["GARNET_TEST_PAYLOAD"], !payloadPath.isEmpty else {
            return
        }
        let bootKC = URL(fileURLWithPath: kcDir).appendingPathComponent("BootKernelExtensions.kc").path
        let sysKC = URL(fileURLWithPath: kcDir).appendingPathComponent("SystemKernelExtensions.kc").path
        let payloadURL = URL(fileURLWithPath: payloadPath)

        print("Running real KC verification against \(kcDir) & \(payloadPath)...")
        let match = try MachOKCVerifier.matchVariant(variantsDirPayload: payloadURL, bootKCPath: bootKC, systemKCPath: sysKC)
        check("Real KC layout matches payload variant", match.matched && match.observations.count == 13, detail: match.summary)

        let barCompat = PCIBarCompatCheck.checkBootKC(path: bootKC)
        check("Real BootKC IOPCIFamily exact-uuid matches", barCompat.compatible && barCompat.mode == .exactUUID && barCompat.entryHdrOffsetHex == "0x3712e", detail: "\(barCompat.status) \(barCompat.iopciFamilyUUID ?? "nil")")
    }

    static func runWatchdogTests(tempRoot: URL) {
        let healthyAbsent = BootWatchdogStatus.parse(
            nvramValue: nil,
            ioregWatchdog: nil,
            ioregFailCount: nil,
            driverLoaded: true,
            bypassed: false
        )
        check("BootWatchdogStatus absent NVRAM is healthy", healthyAbsent.state == .healthy && healthyAbsent.failCount == 0)

        let healthyZero = BootWatchdogStatus.parse(
            nvramValue: "0",
            ioregWatchdog: "healthy",
            ioregFailCount: 0,
            driverLoaded: true,
            bypassed: false
        )
        check("BootWatchdogStatus zero count is healthy", healthyZero.state == .healthy)

        let armed = BootWatchdogStatus.parse(
            nvramValue: "1",
            ioregWatchdog: "armed",
            ioregFailCount: 1,
            driverLoaded: true,
            bypassed: false
        )
        check("BootWatchdogStatus one failed boot with driver loaded is armed",
              armed.state == .armed && armed.failCount == 1)

        let parked = BootWatchdogStatus.parse(
            nvramValue: "2",
            ioregWatchdog: nil,
            ioregFailCount: nil,
            driverLoaded: false,
            bypassed: false
        )
        check("BootWatchdogStatus two failed boots with driver unloaded is parked",
              parked.state == .parked && parked.failCount == 2)

        let bypassed = BootWatchdogStatus.parse(
            nvramValue: "2",
            ioregWatchdog: nil,
            ioregFailCount: nil,
            driverLoaded: false,
            bypassed: true
        )
        check("BootWatchdogStatus garnet-watchdog=0 is bypassed", bypassed.state == .bypassed)

        let corrupt = BootWatchdogStatus.parse(
            nvramValue: "2x",
            ioregWatchdog: nil,
            ioregFailCount: nil,
            driverLoaded: false,
            bypassed: false
        )
        check("BootWatchdogStatus corrupt NVRAM fails open as healthy", corrupt.state == .healthy)

        let unavailable = BootWatchdogStatus.parse(
            nvramValue: nil,
            ioregWatchdog: "unavailable",
            ioregFailCount: nil,
            driverLoaded: true,
            bypassed: false
        )
        check("BootWatchdogStatus reports unavailable IODTNVRAM", unavailable.state == .unavailable)
        check("BootWatchdogStatus parser rejects overflow and garbage",
              BootWatchdogStatus.parseFailCount("100") == 0
              && BootWatchdogStatus.parseFailCount("-1") == 0
              && BootWatchdogStatus.parseFailCount(" 7%00 ") == 7)

        let nvramOutput = "\(DiagnosticsManager.bootWatchdogNVRAMKey)\t3%00\n"
        check("DiagnosticsManager extracts watchdog value from nvram output",
              DiagnosticsManager.nvramValue(from: nvramOutput, key: DiagnosticsManager.bootWatchdogNVRAMKey) == "3")

        let mock = MockCommandRunner()
        mock.nvramWatchdogValue = "2"
        mock.kmutilLoaded = "com.apple.kpi.bsd"
        let env = HostEnvironment(sysRoot: tempRoot, runner: mock, effectiveUID: 501)
        check("collectStatus reports a parked watchdog from live NVRAM",
              DiagnosticsManager.collectStatus(env: env).bootWatchdog.state == .parked)

        mock.kmutilLoaded = "org.garnet.driver\norg.garnet.accel"
        mock.garnetDriverIoreg = ""
        check("collectStatus reports parked when AuxKC loaded kexts but GarnetDriver did not attach",
              DiagnosticsManager.collectStatus(env: env).bootWatchdog.state == .parked
              && DiagnosticsManager.collectStatus(env: env).bootWatchdog.failCount == 2)

        mock.nvramWatchdogValue = "1"
        mock.kmutilLoaded = "org.garnet.driver\norg.garnet.accel"
        mock.garnetDriverIoreg = "\"Garnet,Watchdog\" = \"armed\"\n\"Garnet,WatchdogFailCount\" = 1"
        check("collectStatus reports an armed watchdog when the driver is loaded",
              DiagnosticsManager.collectStatus(env: env).bootWatchdog.state == .armed)

        mock.nvramWatchdogValue = nil
        check("collectStatus treats stale armed ioreg as healthy after NVRAM clear",
              DiagnosticsManager.collectStatus(env: env).bootWatchdog.state == .healthy)

        mock.nvramWatchdogValue = "2"
        mock.kmutilLoaded = "com.apple.kpi.bsd"
        mock.optionsIoreg = "\"boot-args\" = \"garnet=1 garnet-watchdog=0\""
        check("collectStatus honors garnet-watchdog=0 as bypassed",
              DiagnosticsManager.collectStatus(env: env).bootWatchdog.state == .bypassed)

        mock.optionsIoreg = "\"boot-args\" = \"garnet=1\""
        mock.nvramWatchdogValue = "2"
        mock.nvramDeleteNoop = false
        let resetOK = DiagnosticsManager.resetBootWatchdog(env: env)
        check("resetBootWatchdog deletes NVRAM and verifies clearance",
              resetOK.ok && mock.nvramWatchdogValue == nil)

        mock.nvramWatchdogValue = "2"
        mock.nvramDeleteNoop = true
        let resetFail = DiagnosticsManager.resetBootWatchdog(env: env)
        check("resetBootWatchdog fails when read-back is not clear",
              !resetFail.ok && mock.nvramWatchdogValue == "2")

        // EFI partition discovery & strict BSD identifier validation
        check("EFIPartitionInfo accepts valid BSD partition identifiers",
              EFIPartitionInfo.isValidBSDPartition("disk0s1")
              && EFIPartitionInfo.isValidBSDPartition("disk12s1"))
        check("EFIPartitionInfo rejects shell injection and malformed identifiers",
              !EFIPartitionInfo.isValidBSDPartition("disk0s1; rm -rf /")
              && !EFIPartitionInfo.isValidBSDPartition("../disk0s1")
              && !EFIPartitionInfo.isValidBSDPartition("disk0")
              && !EFIPartitionInfo.isValidBSDPartition(""))

        let mountedESP = tempRoot.appendingPathComponent("esp-mounted")
        try? FileManager.default.createDirectory(
            at: mountedESP.appendingPathComponent("EFI/OC"),
            withIntermediateDirectories: true
        )
        try? Data("<plist></plist>".utf8).write(
            to: mountedESP.appendingPathComponent("EFI/OC/config.plist")
        )
        let diskutilPlistObj: [String: Any] = [
            "AllDisksAndPartitions": [
                [
                    "DeviceIdentifier": "disk0",
                    "Partitions": [
                        [
                            "Content": "EFI",
                            "DeviceIdentifier": "disk0s1",
                            "VolumeName": "EFI",
                            "Size": Int64(209_715_200),
                            "MountPoint": mountedESP.path
                        ],
                        [
                            "Content": "Apple_APFS",
                            "DeviceIdentifier": "disk0s2",
                            "Size": Int64(500_000_000_000)
                        ]
                    ]
                ],
                [
                    "DeviceIdentifier": "disk1",
                    "Partitions": [
                        [
                            "Content": "C12A7328-F81F-11D2-BA4B-00A0C93EC93B",
                            "DeviceIdentifier": "disk1s1",
                            "Size": Int64(314_572_800)
                        ],
                        [
                            "Content": "EFI",
                            "DeviceIdentifier": "disk2s1;id",
                            "Size": Int64(209_715_200)
                        ]
                    ]
                ]
            ]
        ]
        let diskutilData = (try? PropertyListSerialization.data(fromPropertyList: diskutilPlistObj, format: .xml, options: 0)) ?? Data()
        let parsedEFIs = EFIPartitionInfo.parse(diskutilListPlist: diskutilData)
        check("EFIPartitionInfo parses mounted + unmounted ESPs, detects config.plist, and drops invalid/non-EFI entries",
              parsedEFIs.count == 2
              && parsedEFIs[0].deviceIdentifier == "disk0s1"
              && parsedEFIs[0].isMounted
              && parsedEFIs[0].openCoreConfigPath == mountedESP.appendingPathComponent("EFI/OC/config.plist").path
              && parsedEFIs[1].deviceIdentifier == "disk1s1"
              && !parsedEFIs[1].isMounted
              && parsedEFIs[1].openCoreConfigPath == nil)
    }

    static func runMultiDisplayTests(tempRoot: URL) throws {
        // 1. Default-ON multi-display: absent token reads true; enable strips redundant =1, legacy garnet-dual-display=*, and legacy manual tokens while preserving user args.
        let mdDir = tempRoot.appendingPathComponent("oc-multi-display/EFI/OC")
        try FileManager.default.createDirectory(at: mdDir, withIntermediateDirectories: true)
        let cfgURL = mdDir.appendingPathComponent("config.plist")
        let initialPlist = makeOCPlist(
            bootArgs: "-v keepsyms=1 amfi=0x80 alcid=11 garnet-multi-display=1 garnet-dual-display=0 garnet-disp2=1 garnet-fb2=1 garnet-m6=1 garnet-m6flip=1 garnet-m6flip1=1 garnet-dmubcmd=1"
        )
        try writePlist(initialPlist, to: cfgURL)

        let absentURL = mdDir.appendingPathComponent("config-md-absent.plist")
        try writePlist(makeOCPlist(bootArgs: "-v keepsyms=1 amfi=0x80"), to: absentURL)
        let beforeAbsent = try OpenCoreValidator.readMultiDisplay(configURL: absentURL)
        check("Multi-display defaults ON when garnet-multi-display is absent", beforeAbsent)

        // Legacy alias compat: garnet-dual-display=0 disables when garnet-multi-display= is absent,
        // while garnet-multi-display=1 takes precedence over legacy garnet-dual-display=0.
        check("Legacy garnet-dual-display=0 disables multi-display when canonical arg is absent",
              !OpenCoreValidator.multiDisplayEnabled(in: "-v garnet-dual-display=0"))
        check("Canonical garnet-multi-display=1 overrides legacy garnet-dual-display=0",
              OpenCoreValidator.multiDisplayEnabled(in: "-v garnet-dual-display=0 garnet-multi-display=1"))

        let enableRes = try OpenCoreValidator.setMultiDisplay(targetURL: cfgURL, enabled: true)
        let afterEnable = try OpenCoreValidator.readMultiDisplay(configURL: cfgURL)
        let enableTokens = Set(enableRes.bootArgs.split(whereSeparator: { $0.isWhitespace }).map(String.init))
        check("One-click enable strips redundant garnet-multi-display=1, legacy garnet-dual-display=*, and all 6 legacy tokens while preserving user args",
              enableRes.enabled
              && afterEnable
              && FileManager.default.fileExists(atPath: enableRes.backupPath)
              && !enableTokens.contains(where: { $0.hasPrefix("garnet-multi-display") })
              && !enableTokens.contains(where: { $0.hasPrefix("garnet-dual-display") })
              && enableTokens.contains("keepsyms=1")
              && enableTokens.contains("alcid=11")
              && enableRes.removedLegacyTokens.count == 6
              && !enableTokens.contains(where: {
                  $0.hasPrefix("garnet-disp2=") || $0.hasPrefix("garnet-fb2=") || $0.hasPrefix("garnet-m6=")
                  || $0.hasPrefix("garnet-m6flip=") || $0.hasPrefix("garnet-m6flip1=") || $0.hasPrefix("garnet-dmubcmd=")
              })
              && enableRes.report.valid)

        // 2. One-click disable writes garnet-multi-display=0 while preserving user args and explicit garnet-dmubcmd=0.
        let dmubOffKeep = OpenCoreValidator.applyMultiDisplayBootArgs(to: "-v garnet-dmubcmd=0 garnet-disp2=1", enabled: true)
        check("applyMultiDisplayBootArgs preserves independent garnet-dmubcmd=0 override",
              dmubOffKeep.bootArgs.contains("garnet-dmubcmd=0") && dmubOffKeep.removedLegacy == ["garnet-disp2=1"])

        let disableRes = try OpenCoreValidator.setMultiDisplay(targetURL: cfgURL, enabled: false)
        let afterDisable = try OpenCoreValidator.readMultiDisplay(configURL: cfgURL)
        let disableTokens = Set(disableRes.bootArgs.split(whereSeparator: { $0.isWhitespace }).map(String.init))
        check("One-click disable writes garnet-multi-display=0 and preserves user args",
              !disableRes.enabled
              && !afterDisable
              && disableTokens.contains("garnet-multi-display=0")
              && !disableTokens.contains("garnet-multi-display=1")
              && !disableTokens.contains(where: { $0.hasPrefix("garnet-dual-display") })
              && disableTokens.contains("keepsyms=1")
              && disableTokens.contains("alcid=11")
              && disableRes.report.findings.contains(where: { $0.severity == .warn && $0.keyPath == "NVRAM.boot-args[garnet-multi-display]" }))

        // 3. OpenCoreValidator.validate flags invalid values, redundant =1 info, legacy alias, and redundant legacy tokens.
        let warnURL = mdDir.appendingPathComponent("config-md-warn.plist")
        try writePlist(makeOCPlist(bootArgs: "-v amfi=0x80 garnet-multi-display=1 garnet-disp2=1 garnet-m6=1"), to: warnURL)
        let warnRep = try OpenCoreValidator.validate(configURL: warnURL, mode: .full)
        check("OC validate warns when legacy manual multi-display args coexist and marks garnet-multi-display=1 redundant info",
              warnRep.valid
              && warnRep.findings.contains(where: { $0.severity == .info && $0.keyPath == "NVRAM.boot-args[garnet-multi-display]" })
              && warnRep.findings.contains(where: { $0.severity == .warn && $0.keyPath == "NVRAM.boot-args[garnet-multi-display-legacy]" }))

        let legacyAliasURL = mdDir.appendingPathComponent("config-md-legacy-alias.plist")
        try writePlist(makeOCPlist(bootArgs: "-v amfi=0x80 garnet-dual-display=0"), to: legacyAliasURL)
        let legacyAliasRep = try OpenCoreValidator.validate(configURL: legacyAliasURL, mode: .full)
        check("OC validate warns on legacy garnet-dual-display=0 alias",
              legacyAliasRep.valid
              && legacyAliasRep.findings.contains(where: { $0.severity == .warn && $0.keyPath == "NVRAM.boot-args[garnet-dual-display]" }))

        let dmubOverrideURL = mdDir.appendingPathComponent("config-md-dmuboff.plist")
        try writePlist(makeOCPlist(bootArgs: "-v amfi=0x80 garnet-dmubcmd=0"), to: dmubOverrideURL)
        let dmubOverrideRep = try OpenCoreValidator.validate(configURL: dmubOverrideURL, mode: .full)
        check("OC validate does not warn on independent garnet-dmubcmd=0 as redundant legacy arg",
              dmubOverrideRep.valid
              && !dmubOverrideRep.findings.contains(where: { $0.keyPath == "NVRAM.boot-args[garnet-multi-display-legacy]" })
              && dmubOverrideRep.findings.contains(where: { $0.severity == .info && $0.keyPath == "NVRAM.boot-args[garnet-dmubcmd]" }))

        let badValURL = mdDir.appendingPathComponent("config-md-badval.plist")
        try writePlist(makeOCPlist(bootArgs: "-v amfi=0x80 garnet-multi-display=2"), to: badValURL)
        let badValRep = try OpenCoreValidator.validate(configURL: badValURL, mode: .full)
        check("OC validate warns on unexpected garnet-multi-display=2 value",
              badValRep.valid
              && badValRep.findings.contains(where: { $0.severity == .warn && $0.keyPath == "NVRAM.boot-args[garnet-multi-display]" }))

        // 4. restore-oc --strip-only removes garnet-multi-display=*, legacy garnet-dual-display=*, and legacy manual tokens.
        _ = try OpenCoreValidator.restore(targetURL: cfgURL, stripOnly: true)
        let strippedRoot = try PropertyListSerialization.propertyList(from: Data(contentsOf: cfgURL), options: [], format: nil) as? [String: Any] ?? [:]
        let strippedArgs = ((((strippedRoot["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any])?["boot-args"] as? String ?? "")
        let multiAfterStrip = try OpenCoreValidator.readMultiDisplay(configURL: cfgURL)
        check("restore --strip-only strips garnet-multi-display=0 and restores default-ON reading",
              !strippedArgs.contains("garnet-multi-display") && !strippedArgs.contains("garnet-dual-display") && multiAfterStrip)

        // 5. DiagnosticsManager.collectStatus parses Garnet,MultiDisplay* telemetry cleanly (and falls back to legacy Garnet,DualDisplay*).
        let mock = MockCommandRunner()
        mock.garnetDriverIoreg = """
            "ReBAR,BAR0,CurrentMB" = 16384
            "Garnet,MultiDisplayEnabled" = Yes
            "Garnet,MultiDisplayState" = "active"
            "Garnet,MultiDisplayMode" = "3 displays (2560x1440@120Hz DP, 1920x1080@120Hz HDMI)"
            "Garnet,MultiDisplayReason" = "ok"
            "Garnet,MultiDisplayActiveCount" = 2
            "Garnet,MultiDisplaySlotCount" = 3
            """
        let env = HostEnvironment(sysRoot: tempRoot, runner: mock, effectiveUID: 501)
        let activeRep = DiagnosticsManager.collectStatus(env: env)
        check("collectStatus parses active Garnet,MultiDisplay* IORegistry telemetry with counts",
              activeRep.multiDisplay.enabled == true
              && activeRep.multiDisplay.state == "active"
              && activeRep.multiDisplay.mode == "3 displays (2560x1440@120Hz DP, 1920x1080@120Hz HDMI)"
              && activeRep.multiDisplay.reason == "ok"
              && activeRep.multiDisplay.activeCount == 2
              && activeRep.multiDisplay.slotCount == 3
              && activeRep.multiDisplay.badge == "Active"
              && activeRep.multiDisplay.summary.contains("3 displays"))

        mock.garnetDriverIoreg = """
            "ReBAR,BAR0,CurrentMB" = 16384
            "Garnet,MultiDisplayEnabled" = Yes
            "Garnet,MultiDisplayState" = "unplugged"
            "Garnet,MultiDisplayMode" = "none"
            "Garnet,MultiDisplayReason" = "ok"
            "Garnet,MultiDisplayActiveCount" = 0
            "Garnet,MultiDisplaySlotCount" = 2
            """
        let unpluggedRep = DiagnosticsManager.collectStatus(env: env)
        check("collectStatus summarizes ready secondary slots when unplugged",
              unpluggedRep.multiDisplay.badge == "Unplugged"
              && unpluggedRep.multiDisplay.slotCount == 2
              && unpluggedRep.multiDisplay.summary.contains("2 secondary slots ready"))

        mock.garnetDriverIoreg = """
            "ReBAR,BAR0,CurrentMB" = 16384
            "Garnet,DualDisplayEnabled" = Yes
            "Garnet,DualDisplayState" = "faulted"
            "Garnet,DualDisplayMode" = "none"
            "Garnet,DualDisplayReason" = "crb-budget"
            """
        let faultRep = DiagnosticsManager.collectStatus(env: env)
        check("collectStatus falls back to legacy Garnet,DualDisplay* telemetry on older kexts",
              faultRep.multiDisplay.enabled == true
              && faultRep.multiDisplay.badge == "Faulted"
              && faultRep.multiDisplay.summary.contains("reason=crb-budget"))

        mock.garnetDriverIoreg = "\"ReBAR,BAR0,CurrentMB\" = 16384"
        let absentRep = DiagnosticsManager.collectStatus(env: env)
        check("collectStatus handles absent Garnet,MultiDisplay* keys gracefully on older kexts",
              absentRep.multiDisplay.enabled == nil
              && absentRep.multiDisplay.state == nil
              && absentRep.multiDisplay.badge == "Off")

        // 6. OpenCoreValidator multi-display copy uses DP / HDMI (not DP + HDMI)
        let mdWarnFinding = disableRes.report.findings.first(where: { $0.keyPath == "NVRAM.boot-args[garnet-multi-display]" })
        let mdKillSwitches = OpenCoreValidator.emergencyKillSwitchesText()
        let mdSampleSnippet = OpenCoreValidator.sampleConfigSnippet(mode: .full)
        check("OpenCoreValidator multi-display findings and kill-switch copy advertise DP / HDMI",
              (mdWarnFinding?.message.contains("DP / HDMI") ?? false)
              && !(mdWarnFinding?.message.contains("DP + HDMI") ?? true)
              && mdKillSwitches.contains("DP / HDMI")
              && !mdKillSwitches.contains("DP + HDMI")
              && !mdSampleSnippet.contains("DP + HDMI"))
    }

    static func runDiagnosticsProcessAndTraceTests(tempRoot: URL) throws {
        let fm = FileManager.default

        // 1. IORegistry GPU user client parsing + object-ID deduplication across overlapping dumps.
        let accelDump = """
        +-o GarnetAccelerator  <class GarnetAccelerator, id 0x1000004f9, registered, matched, active>
          | {
          |   "Garnet,DisplayActive" = Yes
          | }
          +-o IOAccelDevice2  <class IOAccelDevice2, id 0x100000801, !registered, !matched, active>
          |   {
          |     "IOUserClientCreator" = "pid 204, WindowServer"
          |   }
          +-o IOAccelDevice2  <class IOAccelDevice2, id 0x100000802, !registered, !matched, active>
          |   {
          |     "IOUserClientCreator" = "pid 901, SampleApp Helpe"
          |   }
          +-o IOAccelGarnetNativeClient  <class IOAccelGarnetNativeClient, id 0x100000803, !registered, !matched, active>
          |   {
          |     "IOUserClientCreator" = "pid 901, SampleApp Helpe"
          |   }
        """
        let nativeDump = """
        +-o IOAccelGarnetNativeClient  <class IOAccelGarnetNativeClient, id 0x100000803, !registered, !matched, active>
          {
            "IOUserClientCreator" = "pid 901, SampleApp Helpe"
          }
        +-o IOAccelGarnetNativeClient  <class IOAccelGarnetNativeClient, id 0x100000804, !registered, !matched, active>
          {
            "IOUserClientCreator" = "pid 789, my-metal-tool"
          }
        """
        let driverClientDump = """
        +-o GarnetUserClient  <class GarnetUserClient, id 0x100000805, !registered, !matched, active>
          {
            "IOUserClientCreator" = "pid 9999, exited-tool"
          }
        """

        let parsedClients = DiagnosticsManager.parseGPUUserClients(fromIoregOutputs: [
            accelDump, nativeDump, driverClientDump
        ])
        check("parseGPUUserClients deduplicates shared registry IDs and aggregates classes per PID",
              parsedClients.count == 4
              && parsedClients[204]?.totalClients == 1
              && parsedClients[204]?.clientClassCounts["IOAccelDevice2"] == 1
              && parsedClients[901]?.totalClients == 2
              && parsedClients[901]?.clientClassCounts["IOAccelDevice2"] == 1
              && parsedClients[901]?.clientClassCounts["IOAccelGarnetNativeClient"] == 1
              && parsedClients[789]?.clientClassCounts["IOAccelGarnetNativeClient"] == 1
              && parsedClients[9999]?.creatorName == "exited-tool")

        // 2. exportSanitizedDiagnostics includes GPU clients, core, top CPU, and active GUI rows without path/arg leaks.
        let diagRoot = tempRoot.appendingPathComponent("diag-proc-vis")
        try fm.createDirectory(at: diagRoot, withIntermediateDirectories: true)
        let mock = MockCommandRunner()
        mock.accelIoreg = accelDump
        mock.nativeClientIoreg = nativeDump
        mock.driverUserClientIoreg = driverClientDump
        mock.psStdout = """
          PID  PPID  %CPU %MEM      ETIME COMM
          204     1   4.5  1.8   01:23:45 /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer
          456     1   0.0  0.1   01:00:00 /usr/sbin/unrelated
          789     1   0.0  0.8   00:05:00 /Users/alice/private-folder/my-metal-tool
          901   871   8.4  2.1   00:15:09 /Applications/SampleApp.app/Contents/Frameworks/SampleApp Helper (GPU).app/Contents/MacOS/SampleApp Helper (GPU)
          950     1  14.2  0.4   00:02:00 /usr/local/bin/busy-worker
          960     1   0.0  0.6   00:30:00 /Applications/DesktopViewer.app/Contents/MacOS/DesktopViewer
        """
        let env = HostEnvironment(sysRoot: diagRoot, runner: mock, effectiveUID: 501)
        let archiveURL = diagRoot.appendingPathComponent("proc-diag.tar.gz")
        _ = try DiagnosticsManager.exportSanitizedDiagnostics(toArchive: archiveURL, env: env)
        let extractDir = diagRoot.appendingPathComponent("extract")
        try fm.createDirectory(at: extractDir, withIntermediateDirectories: true)
        let untarRes = runSystemTar(["-xzf", archiveURL.path, "-C", extractDir.path])
        let psText = (try? String(contentsOf: extractDir.appendingPathComponent("processes.txt"), encoding: .utf8)) ?? ""

        let usedAccelLongFlag = mock.calls.contains {
            $0.exe == "/usr/sbin/ioreg" && $0.args.contains("GarnetAccelerator") && $0.args.contains("-l")
        }
        let usedSafePsCols = mock.calls.contains {
            $0.exe == "/bin/ps"
            && $0.args.contains("-axww")
            && $0.args.contains("pid,ppid,pcpu,pmem,etime,comm")
            && !$0.args.contains(where: { $0.contains("args") || $0.contains("command") })
        }
        check("export-diag processes.txt exposes GPU clients, core, top CPU, and GUI apps without leaking paths/args",
              untarRes.exitCode == 0
              && usedAccelLongFlag
              && usedSafePsCols
              && psText.contains("WindowServer")
              && psText.contains("SampleApp Helper (GPU)")
              && psText.contains("my-metal-tool")
              && psText.contains("busy-worker")
              && psText.contains("DesktopViewer")
              && psText.contains("exited-tool (exited)")
              && psText.contains("IOAccelDevice2(1)")
              && psText.contains("IOAccelGarnetNativeClient(1)")
              && !psText.contains("unrelated")
              && !psText.contains("/Users/alice")
              && !psText.contains("private-folder")
              && !psText.contains("/Applications/SampleApp.app"))

        // 3. GarnetTracePerfetto 64-byte record decode + Perfetto wire verification for pid==0 and non-zero pid.
        var rawRec = Data()
        appendLE64(&rawRec, 2_000_000)  // gpu_tsc_ticks
        appendLE64(&rawRec, 5_000_000)  // host_abs_ns
        appendLE64(&rawRec, 42)         // seqno
        appendLE64(&rawRec, 12)         // arg0 (vmid)
        appendLE64(&rawRec, 2)          // arg1 (nIbs)
        appendLE32(&rawRec, 1)          // event_type = GFX_SUBMIT
        appendLE32(&rawRec, 0)          // engine_id
        appendLE32(&rawRec, 52)         // session_id
        appendLE32(&rawRec, 901)        // pid
        appendLE32(&rawRec, 0)          // flags
        appendLE32(&rawRec, 0)          // reserved
        let decoded = GarnetTracePerfetto.decodeTraceRecord(Array(rawRec), offset: 0)
        let truncated = GarnetTracePerfetto.decodeTraceRecord(Array(rawRec.prefix(63)), offset: 0)
        check("GarnetTracePerfetto decodes 64-byte record with non-zero pid and rejects short buffer",
              decoded?.seqno == 42
              && decoded?.sessionId == 52
              && decoded?.pid == 901
              && decoded?.eventType == 1
              && truncated == nil)

        // Minimal protobuf wire scanner for verifying emitted TracePackets.
        func readVarint(_ bytes: [UInt8], _ pos: inout Int) -> UInt64? {
            var val: UInt64 = 0
            var shift: UInt64 = 0
            while pos < bytes.count {
                let b = bytes[pos]
                pos += 1
                val |= UInt64(b & 0x7F) << shift
                if (b & 0x80) == 0 { return val }
                shift += 7
                if shift >= 64 { return nil }
            }
            return nil
        }

        struct RawProtoField {
            let field: UInt64
            let wire: UInt64
            let varint: UInt64
            let data: [UInt8]
        }

        func parseFields(_ bytes: [UInt8]) -> [RawProtoField] {
            var out: [RawProtoField] = []
            var pos = 0
            while pos < bytes.count {
                guard let tag = readVarint(bytes, &pos) else { break }
                let field = tag >> 3
                let wire = tag & 0x7
                if wire == 0 {
                    guard let v = readVarint(bytes, &pos) else { break }
                    out.append(RawProtoField(field: field, wire: wire, varint: v, data: []))
                } else if wire == 2 {
                    guard let len = readVarint(bytes, &pos) else { break }
                    let n = Int(len)
                    guard n >= 0, pos + n <= bytes.count else { break }
                    let slice = Array(bytes[pos..<(pos + n)])
                    pos += n
                    out.append(RawProtoField(field: field, wire: wire, varint: 0, data: slice))
                } else {
                    break
                }
            }
            return out
        }

        struct DecodedTrackDesc {
            let uuid: UInt64
            let name: String?
        }

        struct DecodedProcDesc {
            let uuid: UInt64
            let pid: UInt64
            let name: String?
        }

        struct DecodedTraceSummary {
            var trackDescriptors: [DecodedTrackDesc] = []
            var processDescriptors: [DecodedProcDesc] = []
            var eventAnnotations: [[String: String]] = []
        }

        func decodeTrace(_ data: Data) -> DecodedTraceSummary {
            var summary = DecodedTraceSummary()
            for top in parseFields(Array(data)) where top.field == 1 && top.wire == 2 {
                for pktField in parseFields(top.data) {
                    if pktField.field == 60 && pktField.wire == 2 {
                        let tdFields = parseFields(pktField.data)
                        let uuid = tdFields.first(where: { $0.field == 1 && $0.wire == 0 })?.varint ?? 0
                        if let procField = tdFields.first(where: { $0.field == 3 && $0.wire == 2 }) {
                            let pdFields = parseFields(procField.data)
                            let pid = pdFields.first(where: { $0.field == 1 && $0.wire == 0 })?.varint ?? 0
                            let pname = pdFields.first(where: { $0.field == 6 && $0.wire == 2 })
                                .map { String(decoding: $0.data, as: UTF8.self) }
                            summary.processDescriptors.append(DecodedProcDesc(uuid: uuid, pid: pid, name: pname))
                        } else {
                            let tname = tdFields.first(where: { $0.field == 2 && $0.wire == 2 })
                                .map { String(decoding: $0.data, as: UTF8.self) }
                            summary.trackDescriptors.append(DecodedTrackDesc(uuid: uuid, name: tname))
                        }
                    } else if pktField.field == 11 && pktField.wire == 2 {
                        var anns: [String: String] = [:]
                        for evField in parseFields(pktField.data) where evField.field == 4 && evField.wire == 2 {
                            let daFields = parseFields(evField.data)
                            guard let nameBytes = daFields.first(where: { $0.field == 10 && $0.wire == 2 })?.data else {
                                continue
                            }
                            let key = String(decoding: nameBytes, as: UTF8.self)
                            if let u = daFields.first(where: { $0.field == 3 && $0.wire == 0 })?.varint {
                                anns[key] = String(u)
                            } else if let s = daFields.first(where: { $0.field == 6 && $0.wire == 2 })?.data {
                                anns[key] = String(decoding: s, as: UTF8.self)
                            }
                        }
                        summary.eventAnnotations.append(anns)
                    }
                }
            }
            return summary
        }

        // 3a. pid == 0 stays backward-compatible (no ProcessDescriptor, no process_name annotation).
        var legacySession = GarnetTracePerfettoSession(initialProcessNames: [204: "WindowServer"])
        var legacyOut = Data()
        let legacyRec = GarnetTraceRecord(seqno: 1, arg0: 8, arg1: 2, eventType: 1, engineId: 0, sessionId: 1, pid: 0)
        legacySession.emit(record: legacyRec, tsNs: 1_000, dropped: false, into: &legacyOut)
        let legacyDecoded = decodeTrace(legacyOut)
        check("GarnetTracePerfetto keeps pid==0 backward-compatible with zero ProcessDescriptors",
              legacyDecoded.trackDescriptors.count == 1
              && legacyDecoded.trackDescriptors[0].uuid == 0x1000
              && legacyDecoded.processDescriptors.isEmpty
              && legacyDecoded.eventAnnotations.count == 1
              && legacyDecoded.eventAnnotations[0]["pid"] == "0"
              && legacyDecoded.eventAnnotations[0]["process_name"] == nil)

        // 3b. Non-zero pid emits deduplicated ProcessDescriptors + process_name annotations + cached dynamic lookup.
        let traceMock = MockCommandRunner()
        traceMock.psStdout = "  204 /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer\n"
        traceMock.psByPid["901"] = "/Applications/SampleApp.app/Contents/Frameworks/SampleApp Helper (GPU).app/Contents/MacOS/SampleApp Helper (GPU)"
        let initialMap = GarnetTracePerfetto.collectProcessNameMap(runner: traceMock)
        var activeSession = GarnetTracePerfettoSession(initialProcessNames: initialMap)
        var activeOut = Data()

        let recWs1 = GarnetTraceRecord(seqno: 10, arg0: 8, arg1: 2, eventType: 1, engineId: 0, sessionId: 1, pid: 204)
        let recWs2 = GarnetTraceRecord(seqno: 11, arg0: 8, arg1: 2, eventType: 1, engineId: 0, sessionId: 1, pid: 204)
        let recDyn = GarnetTraceRecord(seqno: 12, arg0: 12, arg1: 3, eventType: 1, engineId: 0, sessionId: 52, pid: 901)
        let recGone1 = GarnetTraceRecord(seqno: 13, arg0: 13, arg1: 1, eventType: 1, engineId: 0, sessionId: 53, pid: 4242)
        let recGone2 = GarnetTraceRecord(seqno: 14, arg0: 13, arg1: 1, eventType: 1, engineId: 0, sessionId: 53, pid: 4242)

        activeSession.emit(record: recWs1, tsNs: 10_000, dropped: false, into: &activeOut, runner: traceMock)
        activeSession.emit(record: recWs2, tsNs: 20_000, dropped: false, into: &activeOut, runner: traceMock)
        activeSession.emit(record: recDyn, tsNs: 30_000, dropped: false, into: &activeOut, runner: traceMock)
        activeSession.emit(record: recGone1, tsNs: 40_000, dropped: false, into: &activeOut, runner: traceMock)
        activeSession.emit(record: recGone2, tsNs: 50_000, dropped: false, into: &activeOut, runner: traceMock)

        let activeDecoded = decodeTrace(activeOut)
        let goneLookupCount = traceMock.calls.filter { $0.exe == "/bin/ps" && $0.args.contains("4242") }.count
        check("GarnetTracePerfetto emits ProcessDescriptors, process_name annotations, and caches dynamic lookups",
              activeDecoded.trackDescriptors.count == 1
              && activeDecoded.processDescriptors.count == 3
              && activeDecoded.processDescriptors.contains(where: { $0.pid == 204 && $0.name == "WindowServer" && $0.uuid == GarnetTracePerfetto.processTrackUuid(forPid: 204) })
              && activeDecoded.processDescriptors.contains(where: { $0.pid == 901 && $0.name == "SampleApp Helper (GPU)" })
              && activeDecoded.processDescriptors.contains(where: { $0.pid == 4242 && $0.name == "pid-4242" })
              && activeDecoded.eventAnnotations.count == 5
              && activeDecoded.eventAnnotations[0]["pid"] == "204"
              && activeDecoded.eventAnnotations[0]["process_name"] == "WindowServer"
              && activeDecoded.eventAnnotations[1]["process_name"] == "WindowServer"
              && activeDecoded.eventAnnotations[2]["pid"] == "901"
              && activeDecoded.eventAnnotations[2]["process_name"] == "SampleApp Helper (GPU)"
              && activeDecoded.eventAnnotations[3]["pid"] == "4242"
              && activeDecoded.eventAnnotations[3]["process_name"] == nil
              && goneLookupCount == 1)
    }

    static func runDiagnosticsProvenanceAndRecoveryTests(tempRoot: URL) throws {
        let fm = FileManager.default
        let root = tempRoot.appendingPathComponent("diag-prov-recovery")
        let nativeDir = root.appendingPathComponent("Library/Application Support/Garnet/native")
        let logsDir = root.appendingPathComponent("Library/Logs/Garnet")
        let reportsDir = root.appendingPathComponent("Library/Logs/DiagnosticReports")
        try fm.createDirectory(at: nativeDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: logsDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: reportsDir, withIntermediateDirectories: true)

        let manifestURL = nativeDir.appendingPathComponent("MANIFEST.txt")
        let mock = MockCommandRunner()
        let env = HostEnvironment(sysRoot: root, runner: mock, effectiveUID: 501)

        // 1. MANIFEST.txt build provenance parsing (unbundled vs bundled vs legacy manifest) + status.json round-trip
        let alphaManifest = """
        FORMAT=garnet-delivery-v1
        GARNET_VERSION=0.2.5
        AMFIANCHOR_BUNDLED=0
        #
        # Payload and build provenance
        REPOSITORY=ef9233e
        BUILD_UTC=2026-12-05T10:45:05Z
        """
        try alphaManifest.write(to: manifestURL, atomically: true, encoding: .utf8)
        let alphaStatus = DiagnosticsManager.collectStatus(env: env)
        check("collectStatus parses REPOSITORY, BUILD_UTC, and AMFIANCHOR_BUNDLED=0 from installed MANIFEST.txt",
              alphaStatus.installedVersion == "0.2.5"
              && alphaStatus.installedRepository == "ef9233e"
              && alphaStatus.installedBuildUTC == "2026-12-05T10:45:05Z"
              && alphaStatus.installedAmfiAnchorBundled == false)

        let legacyManifest = """
        FORMAT=garnet-delivery-v1
        GARNET_VERSION=0.2.0
        """
        try legacyManifest.write(to: manifestURL, atomically: true, encoding: .utf8)
        let legacyManifestStatus = DiagnosticsManager.collectStatus(env: env)
        check("collectStatus leaves provenance fields nil on older manifests lacking REPOSITORY/BUILD_UTC/AMFIANCHOR_BUNDLED",
              legacyManifestStatus.installedVersion == "0.2.0"
              && legacyManifestStatus.installedRepository == nil
              && legacyManifestStatus.installedBuildUTC == nil
              && legacyManifestStatus.installedAmfiAnchorBundled == nil)

        let bundledManifest = """
        FORMAT=garnet-delivery-v1
        GARNET_VERSION=0.2.5
        AMFIANCHOR_BUNDLED=1
        REPOSITORY=73c3cb7
        BUILD_UTC=2026-12-08T05:17:00Z
        """
        try bundledManifest.write(to: manifestURL, atomically: true, encoding: .utf8)
        let bundledStatus = DiagnosticsManager.collectStatus(env: env)
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys]
        let statusData = try enc.encode(bundledStatus)
        let statusObj = (try JSONSerialization.jsonObject(with: statusData) as? [String: Any]) ?? [:]
        var strippedObj = statusObj
        strippedObj.removeValue(forKey: "installedRepository")
        strippedObj.removeValue(forKey: "installedBuildUTC")
        strippedObj.removeValue(forKey: "installedAmfiAnchorBundled")
        let strippedData = try JSONSerialization.data(withJSONObject: strippedObj)
        let decodedLegacy = try JSONDecoder().decode(RuntimeStatusReport.self, from: strippedData)
        check("status.json exposes additive provenance fields while staying backward-compatible with older schemas",
              bundledStatus.installedRepository == "73c3cb7"
              && bundledStatus.installedBuildUTC == "2026-12-08T05:17:00Z"
              && bundledStatus.installedAmfiAnchorBundled == true
              && (statusObj["installedVersion"] as? String) == "0.2.5"
              && (statusObj["installedRepository"] as? String) == "73c3cb7"
              && (statusObj["installedBuildUTC"] as? String) == "2026-12-08T05:17:00Z"
              && (statusObj["installedAmfiAnchorBundled"] as? Bool) == true
              && decodedLegacy.installedVersion == "0.2.5"
              && decodedLegacy.installedRepository == nil
              && decodedLegacy.installedBuildUTC == nil
              && decodedLegacy.installedAmfiAnchorBundled == nil)

        // 2. Failed-boot diagnostics capture: 24h log history (1 MiB cap + sanitization),
        //    kernel-logs-15m kernel predicate, recovery stdout/stderr (symlink-safe),
        //    Garnet NVRAM keys, and sanitized recent DiagnosticReports.
        try "hang: gfx-poll-expired\n".write(
            to: logsDir.appendingPathComponent("driver-failed-boot.log"),
            atomically: true,
            encoding: .utf8
        )
        try "recovery stdout for /Users/alice/secret\n".write(
            to: logsDir.appendingPathComponent("recovery.stdout"),
            atomically: true,
            encoding: .utf8
        )
        let symRecoveryTarget = tempRoot.appendingPathComponent("recovery-symlink-target.txt")
        try "must-not-follow-symlink\n".write(to: symRecoveryTarget, atomically: true, encoding: .utf8)
        try fm.createSymbolicLink(
            at: logsDir.appendingPathComponent("recovery.stderr"),
            withDestinationURL: symRecoveryTarget
        )

        let wsReport = reportsDir.appendingPathComponent("WindowServer-2026-12-08-120102.ips")
        let panicReport = reportsDir.appendingPathComponent("panic-full-2026-12-08-115900.ips")
        let garnetReport = reportsDir.appendingPathComponent("Garnet-2026-12-08-115800.crash")
        let safariReport = reportsDir.appendingPathComponent("Safari-2026-12-08-120500.ips")
        let symReport = reportsDir.appendingPathComponent("WindowServer-symlink.ips")

        try #"{"app_name":"WindowServer","bug_type":"309","crashReporterKey":"DEADBEEF-1111-2222-3333-444444444444","procPath":"\/Users\/alice\/MyApp","shared":"\/Users\/Shared\/Garnet"}"#
            .appending("\nTermination Reason: Namespace CODESIGNING, Code 2\n")
            .write(to: wsReport, atomically: true, encoding: .utf8)
        try """
        panic(cpu 0 caller 0xffffff8000123456): AMFI violation
        Anonymous UUID: 99999999-AAAA-BBBB-CCCC-DDDDDDDDDDDD
        Path: /Users/bob/private/tool
        """.write(to: panicReport, atomically: true, encoding: .utf8)
        try """
        Process: Garnet [1184]
        Exception Type: EXC_BAD_ACCESS
        """.write(to: garnetReport, atomically: true, encoding: .utf8)
        try "unrelated safari report\n".write(to: safariReport, atomically: true, encoding: .utf8)
        try fm.createSymbolicLink(at: symReport, withDestinationURL: symRecoveryTarget)

        try fm.setAttributes([.modificationDate: Date(timeIntervalSince1970: 1_796_731_262)], ofItemAtPath: wsReport.path)
        try fm.setAttributes([.modificationDate: Date(timeIntervalSince1970: 1_796_731_140)], ofItemAtPath: panicReport.path)
        try fm.setAttributes([.modificationDate: Date(timeIntervalSince1970: 1_796_731_080)], ofItemAtPath: garnetReport.path)
        try fm.setAttributes([.modificationDate: Date(timeIntervalSince1970: 1_796_731_500)], ofItemAtPath: safariReport.path)

        mock.nvramWatchdogValue = "2%00"
        mock.nvramRecoverActionValue = "safe-uninstall%00"
        mock.nvramRecoverEspStatusValue = nil
        mock.logBootHistory24hStdout = "EARLY-SENTINEL-LINE\n"
            + String(repeating: "A", count: 1_150_000)
            + "\n2026-12-08 AMFIAnchor loaded for /Users/alice/test\n"
        mock.calls.removeAll()

        let archiveURL = root.appendingPathComponent("recovery-diag.tar.gz")
        _ = try DiagnosticsManager.exportSanitizedDiagnostics(toArchive: archiveURL, env: env)
        let extractDir = root.appendingPathComponent("extract")
        try fm.createDirectory(at: extractDir, withIntermediateDirectories: true)
        let untarRes = runSystemTar(["-xzf", archiveURL.path, "-C", extractDir.path])

        let kernel15mCall = mock.calls.first(where: { $0.exe == "/usr/bin/log" && $0.args.contains("15m") })
        let boot24hCall = mock.calls.first(where: { $0.exe == "/usr/bin/log" && $0.args.contains("24h") })
        let boot24hPred = boot24hCall?.args.last ?? ""
        let bootHistoryText = (try? String(contentsOf: extractDir.appendingPathComponent("boot-history-24h.txt"), encoding: .utf8)) ?? ""
        let recStdoutText = (try? String(contentsOf: extractDir.appendingPathComponent("recovery.stdout"), encoding: .utf8)) ?? ""
        let driverLogText = (try? String(contentsOf: extractDir.appendingPathComponent("driver-failed-boot.log"), encoding: .utf8)) ?? ""
        check("exportSanitizedDiagnostics includes the driver log of a failed boot",
              driverLogText.contains("hang: gfx-poll-expired"))
        let recStderrAbsent = !fm.fileExists(atPath: extractDir.appendingPathComponent("recovery.stderr").path)
        let nvramText = (try? String(contentsOf: extractDir.appendingPathComponent("garnet-nvram.txt"), encoding: .utf8)) ?? ""
        let diagReportsText = (try? String(contentsOf: extractDir.appendingPathComponent("diagnostic-reports.txt"), encoding: .utf8)) ?? ""
        let archivedStatusData = try Data(contentsOf: extractDir.appendingPathComponent("status.json"))
        let archivedStatus = try JSONDecoder().decode(RuntimeStatusReport.self, from: archivedStatusData)

        check("exportSanitizedDiagnostics captures 24h boot history capped to 1 MiB, kernel-filtered 15m logs, and status.json provenance",
              untarRes.exitCode == 0
              && (kernel15mCall?.args.last?.contains("process == \"kernel\"") ?? false)
              && (boot24hCall?.args.contains("--style") ?? false)
              && (boot24hCall?.args.contains("compact") ?? false)
              && !(boot24hCall?.args.contains("--info") ?? true)
              && boot24hPred.contains("process == \"kernel\"")
              && boot24hPred.contains("displaypipe")
              && boot24hPred.contains("process == \"amfid\"")
              && boot24hPred.contains("process == \"WindowServer\"")
              && boot24hPred.contains("signature")
              && bootHistoryText.hasPrefix("[truncated to last 1048576 bytes]\n")
              && !bootHistoryText.contains("EARLY-SENTINEL-LINE")
              && bootHistoryText.contains("AMFIAnchor loaded for /Users/<USER>/test")
              && !bootHistoryText.contains("/Users/alice")
              && bootHistoryText.utf8.count <= (1024 * 1024 + 128)
              && archivedStatus.installedRepository == "73c3cb7"
              && archivedStatus.installedBuildUTC == "2026-12-08T05:17:00Z"
              && archivedStatus.installedAmfiAnchorBundled == true)

        let wsIdx = diagReportsText.range(of: "WindowServer-2026-12-08-120102.ips")?.lowerBound
        let panicIdx = diagReportsText.range(of: "panic-full-2026-12-08-115900.ips")?.lowerBound
        let garnetIdx = diagReportsText.range(of: "Garnet-2026-12-08-115800.crash")?.lowerBound
        let orderedNewestFirst: Bool
        if let wsIdx, let panicIdx, let garnetIdx {
            orderedNewestFirst = wsIdx < panicIdx && panicIdx < garnetIdx
        } else {
            orderedNewestFirst = false
        }

        check("exportSanitizedDiagnostics captures recovery logs (symlink-safe), Garnet NVRAM keys, and sanitized DiagnosticReports",
              recStdoutText.contains("/Users/<USER>/secret")
              && !recStdoutText.contains("/Users/alice")
              && recStderrAbsent
              && nvramText.contains(DiagnosticsManager.bootWatchdogNVRAMKey)
              && nvramText.contains("2%00")
              && nvramText.contains(DiagnosticsManager.recoverActionNVRAMKey)
              && nvramText.contains("safe-uninstall%00")
              && nvramText.contains(DiagnosticsManager.recoverEspStatusNVRAMKey)
              && nvramText.contains("exit=1")
              && orderedNewestFirst
              && !diagReportsText.contains("Safari-2026-12-08-120500.ips")
              && !diagReportsText.contains("WindowServer-symlink.ips")
              && !diagReportsText.contains("must-not-follow-symlink")
              && diagReportsText.contains("Namespace CODESIGNING")
              && diagReportsText.contains("panic(cpu 0")
              && diagReportsText.contains("EXC_BAD_ACCESS")
              && diagReportsText.contains(#"\/Users\/Shared\/Garnet"#)
              && diagReportsText.contains(#"\/Users\/<USER>\/MyApp"#)
              && !diagReportsText.contains("alice")
              && !diagReportsText.contains("/Users/bob")
              && !diagReportsText.contains("DEADBEEF-1111-2222-3333-444444444444")
              && !diagReportsText.contains("99999999-AAAA-BBBB-CCCC-DDDDDDDDDDDD"))

        // 3. Per-user ~/Library/Logs/DiagnosticReports (*.ips, *.crash) collection:
        //    bounded recency/count, symlink-safe (both file and directory), deduplicated, privacy-sanitized.
        let userReportsDir = root.appendingPathComponent("Users/alice/Library/Logs/DiagnosticReports")
        try fm.createDirectory(at: userReportsDir, withIntermediateDirectories: true)

        let fixedNow = Date(timeIntervalSince1970: 1_796_800_000)
        let userIps1 = userReportsDir.appendingPathComponent("LauncherApp-2026-12-09-120000.ips")
        let userCrash2 = userReportsDir.appendingPathComponent("java-2026-12-08-180000.crash")
        let userIps3 = userReportsDir.appendingPathComponent("RendererHelper-2026-12-07-090000.ips")
        let staleUserIps = userReportsDir.appendingPathComponent("StaleApp-2026-11-20-090000.ips")
        let nonCrashFile = userReportsDir.appendingPathComponent("SystemStats-2026-12-09.diag")
        let hiddenIps = userReportsDir.appendingPathComponent(".hidden-2026-12-09.ips")
        let symUserIps = userReportsDir.appendingPathComponent("SymlinkedApp-2026-12-09.ips")

        try #"{"app_name":"LauncherApp","bug_type":"309","crashReporterKey":"AAAABBBB-1111-2222-3333-444444444444","deviceId":"DEV-SECRET-01","procPath":"\/Users\/alice\/Apps\/LauncherApp"}"#
            .appending("\nException Type: EXC_BAD_ACCESS (SIGSEGV)\nPath: /Users/alice/Apps/LauncherApp\n")
            .write(to: userIps1, atomically: true, encoding: .utf8)
        try """
        Process: java [4210]
        Path: /Users/alice/Library/Application Support/runtime/bin/java
        Anonymous UUID: 11112222-3333-4444-5555-666666666666
        Exception Type: EXC_CRASH (SIGABRT)
        """.write(to: userCrash2, atomically: true, encoding: .utf8)
        try "Process: RendererHelper [4220]\nException Type: EXC_BAD_INSTRUCTION\n"
            .write(to: userIps3, atomically: true, encoding: .utf8)
        try "Process: StaleApp [100]\n"
            .write(to: staleUserIps, atomically: true, encoding: .utf8)
        try "non-crash diagnostic payload\n"
            .write(to: nonCrashFile, atomically: true, encoding: .utf8)
        try "hidden crash payload\n"
            .write(to: hiddenIps, atomically: true, encoding: .utf8)
        try fm.createSymbolicLink(at: symUserIps, withDestinationURL: symRecoveryTarget)

        try fm.setAttributes([.modificationDate: fixedNow.addingTimeInterval(-3600)], ofItemAtPath: userIps1.path)
        try fm.setAttributes([.modificationDate: fixedNow.addingTimeInterval(-86_400)], ofItemAtPath: userCrash2.path)
        try fm.setAttributes([.modificationDate: fixedNow.addingTimeInterval(-2 * 86_400)], ofItemAtPath: userIps3.path)
        try fm.setAttributes([.modificationDate: fixedNow.addingTimeInterval(-10 * 86_400)], ofItemAtPath: staleUserIps.path)
        try fm.setAttributes([.modificationDate: fixedNow.addingTimeInterval(-1800)], ofItemAtPath: nonCrashFile.path)
        try fm.setAttributes([.modificationDate: fixedNow.addingTimeInterval(-1800)], ofItemAtPath: hiddenIps.path)

        let userDiagEnv = HostEnvironment(
            sysRoot: root,
            runner: mock,
            effectiveUID: 501,
            userHomeDirectories: ["/Users/alice", "/Users/alice/"]
        )
        let userSummary = DiagnosticsManager.collectDiagnosticReportsSummary(
            env: userDiagEnv,
            userMaxListed: 2,
            userMaxHeaders: 1,
            userMaxAgeDays: 7,
            now: fixedNow
        )

        let u1Idx = userSummary.range(of: "LauncherApp-2026-12-09-120000.ips")?.lowerBound
        let u2Idx = userSummary.range(of: "java-2026-12-08-180000.crash")?.lowerBound
        let userOrderedNewestFirst = (u1Idx != nil && u2Idx != nil && u1Idx! < u2Idx!)
        check("collectDiagnosticReportsSummary captures bounded recent user ~/Library/Logs/DiagnosticReports (*.ips, *.crash, *.hang, *.spin) with sanitization and symlink safety",
              userSummary.contains("=== /Library/Logs/DiagnosticReports (WindowServer*, panic-*, Garnet*, Desktop/Watchdog/GPU, *.hang, *.spin) ===")
              && userSummary.contains("=== ~/Library/Logs/DiagnosticReports (*.ips, *.crash, *.hang, *.spin, last 7d) ===")
              && userSummary.contains("matched=3 listed=2")
              && userOrderedNewestFirst
              && !userSummary.contains("RendererHelper-2026-12-07-090000.ips")
              && !userSummary.contains("StaleApp-2026-11-20-090000.ips")
              && !userSummary.contains("SystemStats-2026-12-09.diag")
              && !userSummary.contains(".hidden-2026-12-09.ips")
              && !userSummary.contains("SymlinkedApp-2026-12-09.ips")
              && !userSummary.contains("must-not-follow-symlink")
              && userSummary.contains("EXC_BAD_ACCESS (SIGSEGV)")
              && !userSummary.contains("EXC_CRASH (SIGABRT)") // userMaxHeaders == 1 skips 2nd report body
              && userSummary.contains(#"\/Users\/<USER>\/Apps\/LauncherApp"#)
              && userSummary.contains("/Users/<USER>/Apps/LauncherApp")
              && !userSummary.contains("alice")
              && !userSummary.contains("AAAABBBB-1111-2222-3333-444444444444")
              && !userSummary.contains("DEV-SECRET-01"))

        // Symlinked ~/Library/Logs/DiagnosticReports directory must be refused fail-closed.
        let symUserLogsDir = root.appendingPathComponent("Users/mallory/Library/Logs")
        try fm.createDirectory(at: symUserLogsDir, withIntermediateDirectories: true)
        try fm.createSymbolicLink(
            at: symUserLogsDir.appendingPathComponent("DiagnosticReports"),
            withDestinationURL: userReportsDir
        )
        let symDirEnv = HostEnvironment(
            sysRoot: root,
            runner: mock,
            effectiveUID: 501,
            userHomeDirectories: ["/Users/mallory"]
        )
        let symDirSummary = DiagnosticsManager.collectDiagnosticReportsSummary(
            env: symDirEnv,
            userMaxAgeDays: 7,
            now: fixedNow
        )
        check("collectDiagnosticReportsSummary refuses symlinked user DiagnosticReports directory fail-closed",
              symDirSummary.contains("=== ~/Library/Logs/DiagnosticReports (*.ips, *.crash, *.hang, *.spin, last 7d) ===\n(directory absent or unreadable)")
              && !symDirSummary.contains("LauncherApp-2026-12-09-120000.ips"))
    }

    static func runSIP0003AndRebuildAuxTests(tempRoot: URL) throws {
        let fm = FileManager.default

        // 1. AMFIAnchor auto-recommendation: CA payload + Lilu.kext (+ AMFIAnchor.kext) -> .anchor; missing Lilu or ad-hoc -> .legacy
        let recRoot = tempRoot.appendingPathComponent("amfi-rec")
        let ocDir = recRoot.appendingPathComponent("EFI/OC")
        let kextsDir = ocDir.appendingPathComponent("Kexts")
        try fm.createDirectory(at: kextsDir, withIntermediateDirectories: true)
        let cfgURL = ocDir.appendingPathComponent("config.plist")
        try writePlist(makeOCPlist(csrHex: "03000000"), to: cfgURL)

        let caPayload = recRoot.appendingPathComponent("ca-payload")
        try fm.createDirectory(at: caPayload.appendingPathComponent("optional/GarnetAnchorInjector.kext/Contents"), withIntermediateDirectories: true)
        try fm.createDirectory(at: caPayload.appendingPathComponent("optional/AMFIAnchor.kext/Contents"), withIntermediateDirectories: true)

        let recNoLilu = OpenCoreValidator.recommendedAMFIMode(configURL: cfgURL, payloadURL: caPayload, trustAnchorEnabled: true)
        check("AMFIAnchor auto-rec falls back to legacy when Lilu.kext is absent", recNoLilu.mode == .legacy)

        try writeDummyLiluKext(at: kextsDir.appendingPathComponent("Lilu.kext"), shortVersion: "1.7.2")
        let recWithLilu = OpenCoreValidator.recommendedAMFIMode(configURL: cfgURL, payloadURL: caPayload, trustAnchorEnabled: true, hostBuildVersion: "25G332")
        check("AMFIAnchor auto-rec selects .anchor when CA payload + Lilu.kext >= 1.7.2 + AMFIAnchor.kext are present", recWithLilu.mode == .anchor)

        let recAdHoc = OpenCoreValidator.recommendedAMFIMode(configURL: cfgURL, payloadURL: nil, trustAnchorEnabled: false)
        check("AMFIAnchor auto-rec selects .legacy for ad-hoc payload even when Lilu.kext is present", recAdHoc.mode == .legacy)

        // 2. Three-axis SecurityPostureInfo evaluation across all states
        let sip0003 = SIPStatusInfo(csrActiveConfigHex: "0x0003", csrValue: 0x0003, kextSigningDisabled: true, fsProtectionsDisabled: true, readyForAuxKC: true, authenticatedRootSealed: true, bootArgs: "-v", detail: "ok")
        let sip0803 = SIPStatusInfo(csrActiveConfigHex: "0x0803", csrValue: 0x0803, kextSigningDisabled: true, fsProtectionsDisabled: true, readyForAuxKC: true, authenticatedRootSealed: false, bootArgs: "-v amfi=0x80", detail: "ok")
        let sip0000 = SIPStatusInfo(csrActiveConfigHex: "0x0000", csrValue: 0x0000, kextSigningDisabled: false, fsProtectionsDisabled: false, readyForAuxKC: false, authenticatedRootSealed: true, bootArgs: "-v", detail: "full sip")
        let sip0067 = SIPStatusInfo(csrActiveConfigHex: "0x0067", csrValue: 0x0067, kextSigningDisabled: true, fsProtectionsDisabled: true, readyForAuxKC: true, authenticatedRootSealed: true, bootArgs: "-v", detail: "custom")

        let amfiAnchorOn = AMFIAnchorStatusInfo(servicePresent: true, installStatus: 1, anchorReady: true, loadedAnchors: ["org.garnet.code-signing"], garnetAnchorLoaded: true, amfiDisabledByBootArg: false, detail: "anchor")
        let amfiAnchorOverridden = AMFIAnchorStatusInfo(servicePresent: true, installStatus: 1, anchorReady: true, loadedAnchors: ["org.garnet.code-signing"], garnetAnchorLoaded: true, amfiDisabledByBootArg: true, detail: "overridden")
        let amfiLegacy = AMFIAnchorStatusInfo(servicePresent: false, installStatus: nil, anchorReady: false, loadedAnchors: [], garnetAnchorLoaded: false, amfiDisabledByBootArg: true, detail: "legacy")
        let amfiNoAnchor = AMFIAnchorStatusInfo(servicePresent: false, installStatus: nil, anchorReady: false, loadedAnchors: [], garnetAnchorLoaded: false, amfiDisabledByBootArg: false, detail: "none")

        let pMinAnchor = SecurityPostureInfo.evaluate(sip: sip0003, amfi: amfiAnchorOn, authenticatedRootOutput: "Authenticated Root status: enabled\n")
        check("3-axis posture: AMFIAnchor + SSV Sealed + 0x0003 Minimal AuxKC",
              pMinAnchor.amfiState == .enabledViaAMFIAnchor
              && pMinAnchor.authenticatedRootState == .sealed
              && pMinAnchor.sipKextFsState == .minimalAuxKC)

        let pOverridden = SecurityPostureInfo.evaluate(sip: sip0803, amfi: amfiAnchorOverridden, authenticatedRootOutput: "Authenticated Root status: disabled\n")
        check("3-axis posture: amfi=0x80 overrides loaded AMFIAnchor to disabledViaBootArg",
              pOverridden.amfiState == .disabledViaBootArg
              && pOverridden.authenticatedRootState == .unauthenticated
              && pOverridden.sipKextFsState == .legacyAuxKC)

        let pLeg = SecurityPostureInfo.evaluate(sip: sip0803, amfi: amfiLegacy, authenticatedRootOutput: "Authenticated Root status: disabled\n")
        check("3-axis posture: Legacy amfi=0x80 + Unauthenticated Root + 0x0803 Legacy AuxKC",
              pLeg.amfiState == .disabledViaBootArg
              && pLeg.authenticatedRootState == .unauthenticated
              && pLeg.sipKextFsState == .legacyAuxKC)

        let pFull = SecurityPostureInfo.evaluate(sip: sip0000, amfi: amfiAnchorOn, authenticatedRootOutput: "Authenticated Root status: enabled\n")
        check("3-axis posture: AMFIAnchor + SSV Sealed + 0x0000 Full SIP",
              pFull.amfiState == .enabledViaAMFIAnchor
              && pFull.authenticatedRootState == .sealed
              && pFull.sipKextFsState == .fullSIP)

        let pCustom = SecurityPostureInfo.evaluate(sip: sip0067, amfi: amfiNoAnchor, authenticatedRootOutput: nil)
        check("3-axis posture: Enabled without anchor + custom SIP mask",
              pCustom.amfiState == .enabledWithoutAnchor
              && pCustom.authenticatedRootState == .sealed
              && pCustom.sipKextFsState == .custom)

        // 3. SystemDiskInstaller.rebuildAuxKC: dry-run, real rebuild, layout-mismatch refusal, symlink refusal, rollback
        let rebuildRoot = tempRoot.appendingPathComponent("rebuild-aux-sysroot")
        try fm.createDirectory(at: rebuildRoot, withIntermediateDirectories: true)
        let iopci = makeIOPCIMachO(uuid: PCIBarCompatCheck.verifiedIOPCIFamilyUUIDs[0].uuid) { body, rel in
            populateValidIOPCIFunc(bytes: &body, textRel: rel, entryHdrOff: 0x3712E)
        }
        let fix = try buildSyntheticKCsAndPayload(root: rebuildRoot, iopciData: iopci)
        let mock = MockCommandRunner()
        mock.optionsIoreg = "\"csr-active-config\" = <03000000>\n\"boot-args\" = \"-v\""
        mock.csrutilAuthRootStatus = "Authenticated Root status: enabled\n"

        let foreignPath = "/Library/Extensions/VirtualSMC.kext"
        try fm.createDirectory(at: rebuildRoot.appendingPathComponent("Library/Extensions/VirtualSMC.kext"), withIntermediateDirectories: true)
        mock.foreignAuxKexts = [("as.vit9696.VirtualSMC", foreignPath)]
        try fm.createDirectory(at: rebuildRoot.appendingPathComponent("Library/KernelCollections"), withIntermediateDirectories: true)
        let origAuxData = Data("preexisting-auxkc-bytes".utf8)
        let auxFileURL = rebuildRoot.appendingPathComponent("Library/KernelCollections/AuxiliaryKernelExtensions.kc")
        try origAuxData.write(to: auxFileURL)

        let env = HostEnvironment(sysRoot: rebuildRoot, bootKCPath: "/kcs/BootKernelExtensions.kc", systemKCPath: "/kcs/SystemKernelExtensions.kc", runner: mock, effectiveUID: 501)

        // First install cleanly so /Library/Extensions/Garnet*.kext + layout-fingerprint.json exist
        _ = try SystemDiskInstaller.install(
            payloadURL: fix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true),
            env: env
        )
        let metalMarkerURL = rebuildRoot.appendingPathComponent("Library/GPUBundles/GarnetMetal.bundle/marker.txt")
        try Data("untouched".utf8).write(to: metalMarkerURL)

        // 3a. Dry-run rebuild-aux succeeds and reports verified layout + preserved foreign kext
        let dryRebuild = try SystemDiskInstaller.rebuildAuxKC(
            options: RebuildAuxOptions(dryRun: true, allowNonRootSandbox: true),
            env: env
        )
        check("rebuild-aux dry-run passes with matching KC layout and preserves foreign kexts",
              dryRebuild.dryRun && !dryRebuild.executed
              && dryRebuild.verifiedShortId != nil
              && dryRebuild.preservedForeignAuxKexts.count == 1)

        // 3b. Real rebuild-aux executes atomically, backs up previous AuxKC, leaves userspace bundles untouched
        let realRebuild = try SystemDiskInstaller.rebuildAuxKC(
            options: RebuildAuxOptions(dryRun: false, allowNonRootSandbox: true),
            env: env
        )
        check("rebuild-aux executes atomically, creates backup, and leaves GarnetMetal.bundle untouched",
              realRebuild.executed && !realRebuild.dryRun
              && realRebuild.backupDirectory != nil
              && fm.fileExists(atPath: metalMarkerURL.path)
              && realRebuild.preservedForeignAuxKexts.count == 1)

        // 3c. Rollback on kmutil create failure leaves previous AuxKC completely untouched (same inode & bytes)
        let preFailAux = try Data(contentsOf: auxFileURL)
        let preFailAuxInode = (try? fm.attributesOfItem(atPath: auxFileURL.path)[.systemFileNumber] as? NSNumber)?.uint64Value
        mock.failKmutilCreate = true
        var rebuildFailed = false
        do {
            _ = try SystemDiskInstaller.rebuildAuxKC(options: RebuildAuxOptions(dryRun: false, allowNonRootSandbox: true), env: env)
        } catch {
            rebuildFailed = true
        }
        mock.failKmutilCreate = false
        let postFailAux = try Data(contentsOf: auxFileURL)
        let postFailAuxInode = (try? fm.attributesOfItem(atPath: auxFileURL.path)[.systemFileNumber] as? NSNumber)?.uint64Value
        check("rebuild-aux leaves existing AuxKC untouched (same inode & bytes) on kmutil create failure",
              rebuildFailed && preFailAux == postFailAux && preFailAuxInode != nil && preFailAuxInode == postFailAuxInode)

        // 3d. SIP-blocked refusal under 0x00000000
        mock.optionsIoreg = "\"csr-active-config\" = <00000000>\n\"boot-args\" = \"-v\""
        mock.csrutilStatus = "System Integrity Protection status: enabled."
        var sipRefused = false
        do {
            _ = try SystemDiskInstaller.rebuildAuxKC(options: RebuildAuxOptions(dryRun: true, allowNonRootSandbox: true), env: env)
        } catch {
            sipRefused = true
        }
        mock.optionsIoreg = "\"csr-active-config\" = <03000000>\n\"boot-args\" = \"-v\""
        mock.csrutilStatus = "System Integrity Protection status: unknown (Custom Configuration).\n\tKext Signing: disabled\n\tFilesystem Protections: disabled"
        check("rebuild-aux refuses when SIP blocks AuxKC writes (0x00000000)", sipRefused)

        // 3e. Layout-mismatch fail-closed refusal (tamper installed layout-fingerprint.json class size)
        let installedFP = rebuildRoot.appendingPathComponent("Library/Application Support/Garnet/native/layout-fingerprint.json")
        let origFPData = try Data(contentsOf: installedFP)
        var badFP = try JSONDecoder().decode(LayoutFingerprint.self, from: origFPData)
        if let first = badFP.classes.first {
            let shifted = FPClassEntry(
                leaf: first.leaf,
                parent: first.parent,
                instanceSize: first.instanceSize + 8,
                nslots: first.nslots,
                overrideSlots: first.overrideSlots,
                inheritedBindings: first.inheritedBindings
            )
            var shiftedClasses = badFP.classes
            shiftedClasses[0] = shifted
            let tmpFP = LayoutFingerprint(
                schema: badFP.schema,
                arch: badFP.arch,
                expectClasses: badFP.expectClasses,
                expectSlots: badFP.expectSlots,
                layoutId: badFP.layoutId,
                shortId: badFP.shortId,
                classes: shiftedClasses
            )
            let newID = try MachOKCVerifier.canonicalLayoutID(for: tmpFP)
            badFP = LayoutFingerprint(
                schema: tmpFP.schema,
                arch: tmpFP.arch,
                expectClasses: tmpFP.expectClasses,
                expectSlots: tmpFP.expectSlots,
                layoutId: newID,
                shortId: String(newID.prefix(16)),
                classes: shiftedClasses
            )
            try JSONEncoder().encode(badFP).write(to: installedFP)
        }
        var layoutRefused = false
        do {
            _ = try SystemDiskInstaller.rebuildAuxKC(options: RebuildAuxOptions(dryRun: true, allowNonRootSandbox: true), env: env)
        } catch {
            layoutRefused = true
        }
        try origFPData.write(to: installedFP)
        check("rebuild-aux fails closed on host KC layout mismatch", layoutRefused)

        // 3f. Symlink rejection on /Library/Extensions/Garnet.kext
        let garnetKextURL = rebuildRoot.appendingPathComponent("Library/Extensions/Garnet.kext")
        let movedKext = tempRoot.appendingPathComponent("Garnet-real.kext")
        try fm.moveItem(at: garnetKextURL, to: movedKext)
        try fm.createSymbolicLink(at: garnetKextURL, withDestinationURL: movedKext)
        var symRefused = false
        do {
            _ = try SystemDiskInstaller.rebuildAuxKC(options: RebuildAuxOptions(dryRun: true, allowNonRootSandbox: true), env: env)
        } catch {
            symRefused = true
        }
        try fm.removeItem(at: garnetKextURL)
        try fm.moveItem(at: movedKext, to: garnetKextURL)
        check("rebuild-aux refuses symbolic link at /Library/Extensions/Garnet.kext", symRefused)
    }

    static func runBootKCFullSIPTests(tempRoot: URL) throws {
        let fm = FileManager.default
        let root = tempRoot.appendingPathComponent("bootkc-full-sip")
        let ocDir = root.appendingPathComponent("EFI/OC")
        let kextsDir = ocDir.appendingPathComponent("Kexts")
        try fm.createDirectory(at: kextsDir, withIntermediateDirectories: true)
        try writeDummyLiluKext(at: kextsDir.appendingPathComponent("Lilu.kext"), shortVersion: "1.7.2")

        let cfgURL = ocDir.appendingPathComponent("config.plist")
        try writePlist(makeOCPlist(exts: [("GarnetPCIBarCompat.kext", true), ("Lilu.kext", true), ("VirtualSMC.kext", true)], csrHex: "03000000", bootArgs: "-v keepsyms=1 amfi=0x80"), to: cfgURL)

        let payload = root.appendingPathComponent("bootkc-payload")
        let bootkcDir = payload.appendingPathComponent("optional/bootkc")
        let compatDir = payload.appendingPathComponent("optional/GarnetPCIBarCompat.kext/Contents/MacOS")
        let injDir = payload.appendingPathComponent("optional/GarnetAnchorInjector.kext/Contents")
        let amfiDir = payload.appendingPathComponent("optional/AMFIAnchor.kext/Contents/MacOS")
        try fm.createDirectory(at: compatDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: injDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: amfiDir, withIntermediateDirectories: true)
        try writePlist(["CFBundleIdentifier": "org.garnet.pcibarcompat"], to: payload.appendingPathComponent("optional/GarnetPCIBarCompat.kext/Contents/Info.plist"))
        try Data("compat".utf8).write(to: compatDir.appendingPathComponent("GarnetPCIBarCompat"))
        try writePlist(["CFBundleIdentifier": "org.garnet.anchor-injector"], to: injDir.appendingPathComponent("Info.plist"))
        try writePlist(["CFBundleIdentifier": "org.b00t0x.AMFIAnchor", "CFBundleExecutable": "AMFIAnchor", "CFBundleVersion": "0.1.0"], to: payload.appendingPathComponent("optional/AMFIAnchor.kext/Contents/Info.plist"))
        try Data("amfi".utf8).write(to: amfiDir.appendingPathComponent("AMFIAnchor"))

        // 1. Refuses AuxKC kext lacking GarnetBootKCLateBind=true or linking SysKC IOGraphicsFamily / IOAcceleratorFamily2 / Lilu
        let badAuxKext = root.appendingPathComponent("bad-aux/Garnet.kext")
        try fm.createDirectory(at: badAuxKext.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
        try writePlist([
            "CFBundleIdentifier": "org.garnet.driver",
            "OSBundleLibraries": ["com.apple.iokit.IOGraphicsFamily": "1.0"]
        ], to: badAuxKext.appendingPathComponent("Contents/Info.plist"))
        var refusedAux = false
        do { try OpenCoreValidator.verifyBootKCLateBindKext(at: badAuxKext, expectedBundleID: "org.garnet.driver") } catch { refusedAux = true }
        check("BootKC gate refuses AuxKC kext lacking GarnetBootKCLateBind=true", refusedAux)

        let badSysKCLinkKext = root.appendingPathComponent("bad-syskc/Garnet.kext")
        try fm.createDirectory(at: badSysKCLinkKext.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
        try writePlist([
            "CFBundleIdentifier": "org.garnet.driver",
            "GarnetBootKCLateBind": true,
            "OSBundleLibraries": ["com.apple.iokit.IOGraphicsFamily": "1.0"]
        ], to: badSysKCLinkKext.appendingPathComponent("Contents/Info.plist"))
        var refusedSysKC = false
        do { try OpenCoreValidator.verifyBootKCLateBindKext(at: badSysKCLinkKext, expectedBundleID: "org.garnet.driver") } catch { refusedSysKC = true }
        check("BootKC gate refuses kext still linking com.apple.iokit.IOGraphicsFamily", refusedSysKC)

        let badAccelSysKCLinkKext = root.appendingPathComponent("bad-accel-syskc/GarnetAccel.kext")
        try fm.createDirectory(at: badAccelSysKCLinkKext.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
        try writePlist([
            "CFBundleIdentifier": "org.garnet.accel",
            "GarnetBootKCLateBind": true,
            "OSBundleLibraries": ["com.apple.iokit.IOAcceleratorFamily2": "1.0"]
        ], to: badAccelSysKCLinkKext.appendingPathComponent("Contents/Info.plist"))
        var refusedAccelSysKC = false
        do { try OpenCoreValidator.verifyBootKCLateBindKext(at: badAccelSysKCLinkKext, expectedBundleID: "org.garnet.accel") } catch { refusedAccelSysKC = true }
        check("BootKC gate refuses GarnetAccel.kext still linking com.apple.iokit.IOAcceleratorFamily2", refusedAccelSysKC)

        let badLiluLinkKext = root.appendingPathComponent("bad-lilu-link/Garnet.kext")
        try fm.createDirectory(at: badLiluLinkKext.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
        try Data("garnet".utf8).write(to: badLiluLinkKext.appendingPathComponent("Contents/MacOS/Garnet"))
        try writePlist([
            "CFBundleIdentifier": "org.garnet.driver",
            "GarnetBootKCLateBind": true,
            "OSBundleLibraries": ["as.vit9696.Lilu": "1.7.2"]
        ], to: badLiluLinkKext.appendingPathComponent("Contents/Info.plist"))
        var refusedLiluLink = false
        do { try OpenCoreValidator.verifyBootKCLateBindKext(at: badLiluLinkKext, expectedBundleID: "org.garnet.driver", expectedExecutable: "Garnet") } catch { refusedLiluLink = true }
        check("BootKC gate refuses core kext linking as.vit9696.Lilu", refusedLiluLink)

        // 2. Valid BootKC late-bind Garnet.kext + GarnetHDAU.kext + GarnetAccel.kext pass configure & validate with csr-active-config = 0x00000000
        let gKext = bootkcDir.appendingPathComponent("Garnet.kext")
        let hKext = bootkcDir.appendingPathComponent("GarnetHDAU.kext")
        let aKext = bootkcDir.appendingPathComponent("GarnetAccel.kext")
        try fm.createDirectory(at: gKext.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
        try fm.createDirectory(at: hKext.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
        try fm.createDirectory(at: aKext.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
        let bootKCBuildUUID = "0123456789abcdef0123456789abcdef"
        try writePlist([
            "CFBundleIdentifier": "org.garnet.driver",
            "CFBundleExecutable": "Garnet",
            "GarnetBootKCLateBind": true,
            "GarnetBuildUUID": bootKCBuildUUID,
            "OSBundleLibraries": ["com.apple.iokit.IOPCIFamily": "1.0", "com.apple.kpi.iokit": "20.0.0"]
        ], to: gKext.appendingPathComponent("Contents/Info.plist"))
        try Data("garnet-bootkc".utf8).write(to: gKext.appendingPathComponent("Contents/MacOS/Garnet"))
        try writePlist([
            "CFBundleIdentifier": "org.garnet.hdau",
            "CFBundleExecutable": "GarnetHDAU",
            "GarnetBootKCLateBind": true,
            "GarnetBuildUUID": bootKCBuildUUID,
            "OSBundleLibraries": ["com.apple.iokit.IOPCIFamily": "1.0", "com.apple.kpi.iokit": "20.0.0"]
        ], to: hKext.appendingPathComponent("Contents/Info.plist"))
        try Data("hdau-bootkc".utf8).write(to: hKext.appendingPathComponent("Contents/MacOS/GarnetHDAU"))
        try writePlist([
            "CFBundleIdentifier": "org.garnet.accel",
            "CFBundleExecutable": "GarnetAccel",
            "GarnetBootKCLateBind": true,
            "GarnetBuildUUID": bootKCBuildUUID,
            "OSBundleLibraries": ["com.apple.kpi.iokit": "20.0.0", "com.apple.kpi.libkern": "20.0.0"]
        ], to: aKext.appendingPathComponent("Contents/Info.plist"))
        try Data("accel-bootkc".utf8).write(to: aKext.appendingPathComponent("Contents/MacOS/GarnetAccel"))

        let cfgRes = try OpenCoreValidator.configure(
            targetURL: cfgURL,
            mode: .full,
            amfiMode: .anchor,
            payloadURL: payload,
            installMode: .bootkc
        )
        let cfgRoot = try PropertyListSerialization.propertyList(from: Data(contentsOf: cfgURL), options: [], format: nil) as? [String: Any] ?? [:]
        let nvramAddBoot = ((cfgRoot["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any]
        let csrOut = nvramAddBoot?["csr-active-config"] as? Data
        let bootArgsOut = (nvramAddBoot?["boot-args"] as? String) ?? ""
        let kAdd = ((cfgRoot["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
        let enabledEntries = kAdd.filter { ($0["Enabled"] as? Bool) == true }
        let enabledNames = enabledEntries.compactMap { $0["BundlePath"] as? String }
        let garnetEntry = enabledEntries.first { ($0["BundlePath"] as? String) == "Garnet.kext" }
        let hdauEntry = enabledEntries.first { ($0["BundlePath"] as? String) == "GarnetHDAU.kext" }
        let accelEntry = enabledEntries.first { ($0["BundlePath"] as? String) == "GarnetAccel.kext" }
        check("BootKC configure stages Garnet + GarnetHDAU + GarnetAccel in exact order with kernel bounds, strips amfi=0x80, and sets csr-active-config = 0x00000000",
              cfgRes.report.valid
              && cfgRes.installMode == .bootkc
              && cfgRes.bootKCGarnetInstalledPath != nil
              && cfgRes.bootKCAccelInstalledPath != nil
              && csrOut == Data([0x00, 0x00, 0x00, 0x00])
              && !bootArgsOut.contains("amfi=0x80")
              && (garnetEntry?["MinKernel"] as? String) == "24.0.0"
              && (garnetEntry?["MaxKernel"] as? String) == "25.99.99"
              && (hdauEntry?["MinKernel"] as? String) == "24.0.0"
              && (hdauEntry?["MaxKernel"] as? String) == "25.99.99"
              && (accelEntry?["MinKernel"] as? String) == "24.0.0"
              && (accelEntry?["MaxKernel"] as? String) == "25.99.99"
              && enabledNames == [
                  "Lilu.kext",
                  "AMFIAnchor.kext",
                  "GarnetAnchorInjector.kext",
                  "VirtualSMC.kext",
                  "GarnetPCIBarCompat.kext",
                  "Garnet.kext",
                  "GarnetHDAU.kext",
                  "GarnetAccel.kext"
              ])

        // 2b. Power-only mutator updates only power boot-args without altering Kernel.Add or csr-active-config
        let powerRes = try OpenCoreValidator.setPowerOptions(
            targetURL: cfgURL,
            powerOptions: OpenCoreValidator.PowerFeatureOptions(idleGpuSleep: false, acpiS3Sleep: false)
        )
        let afterPowerRoot = try PropertyListSerialization.propertyList(from: Data(contentsOf: cfgURL), options: [], format: nil) as? [String: Any] ?? [:]
        let afterPowerCSR = ((((afterPowerRoot["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any])?["csr-active-config"] as? Data)
        let afterPowerKexts = (((afterPowerRoot["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []).compactMap { $0["BundlePath"] as? String }
        check("OpenCoreValidator.setPowerOptions mutates only power boot-args and preserves BootKC kexts & CSR",
              !powerRes.powerOptions.idleGpuSleep
              && !powerRes.powerOptions.acpiS3Sleep
              && powerRes.bootArgs.contains("garnet-gfxoff=0")
              && powerRes.bootArgs.contains("garnet-s3=0")
              && afterPowerCSR == Data([0x00, 0x00, 0x00, 0x00])
              && afterPowerKexts == enabledNames)

        // 3. Restore removes verified BootKC Garnet.kext + GarnetHDAU.kext + GarnetAccel.kext while preserving Lilu + AMFIAnchor
        let restRes = try OpenCoreValidator.restore(targetURL: cfgURL, stripOnly: true)
        check("OC restore removes BootKC Garnet.kext, GarnetHDAU.kext & GarnetAccel.kext while preserving Lilu/AMFIAnchor",
              restRes.stripOnly
              && !fm.fileExists(atPath: kextsDir.appendingPathComponent("Garnet.kext").path)
              && !fm.fileExists(atPath: kextsDir.appendingPathComponent("GarnetHDAU.kext").path)
              && !fm.fileExists(atPath: kextsDir.appendingPathComponent("GarnetAccel.kext").path)
              && fm.fileExists(atPath: kextsDir.appendingPathComponent("Lilu.kext").path)
              && fm.fileExists(atPath: kextsDir.appendingPathComponent("AMFIAnchor.kext").path))

        // 4. Data-volume BootKC install succeeds under Full SIP 0x00000000, stages firmware, and NEVER runs kmutil create
        let sysRoot = root.appendingPathComponent("sysroot-fullsip")
        try fm.createDirectory(at: sysRoot, withIntermediateDirectories: true)
        let iopci = makeIOPCIMachO(uuid: PCIBarCompatCheck.verifiedIOPCIFamilyUUIDs[0].uuid) { body, rel in
            populateValidIOPCIFunc(bytes: &body, textRel: rel, entryHdrOff: 0x3712E)
        }
        let fix = try buildSyntheticKCsAndPayload(root: sysRoot, iopciData: iopci)

        // 4a. Embedded-firmware BootKC succeeds without payload/firmware/, whereas
        // GarnetExternalFirmware=true fails closed when payload/firmware/ is absent.
        let mock = MockCommandRunner()
        mock.optionsIoreg = "\"csr-active-config\" = <00000000>\n\"boot-args\" = \"-v\""
        mock.csrutilStatus = "System Integrity Protection status: enabled."
        mock.csrutilAuthRootStatus = "Authenticated Root status: enabled\n"
        let env = HostEnvironment(sysRoot: sysRoot, bootKCPath: "/kcs/BootKernelExtensions.kc", systemKCPath: "/kcs/SystemKernelExtensions.kc", runner: mock, effectiveUID: 501)
        mock.optionsIoreg = "\"boot-args\" = \"-v\""
        check("Status reports Full SIP without an NVRAM override",
              env.readSecurityPosture().sipKextFsState == .fullSIP)
        mock.optionsIoreg = "\"csr-active-config\" = <00000000>\n\"boot-args\" = \"-v\""

        let embeddedDry = try SystemDiskInstaller.install(
            payloadURL: fix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: true, verifyCodeSignatures: false, allowNonRootSandbox: true, installMode: .bootkc),
            env: env
        )
        check("BootKC embedded-firmware dry-run succeeds without payload/firmware/",
              embeddedDry.dryRun && embeddedDry.firmwareStagedCount == 0)

        let garnetPlistURL = fix.payloadDir.appendingPathComponent("Garnet.kext/Contents/Info.plist")
        var garnetPlistObj = try PropertyListSerialization.propertyList(from: Data(contentsOf: garnetPlistURL), options: [], format: nil) as! [String: Any]
        garnetPlistObj["GarnetExternalFirmware"] = true
        try PropertyListSerialization.data(fromPropertyList: garnetPlistObj, format: .xml, options: 0).write(to: garnetPlistURL)
        try regenerateSHA256SUMS(at: fix.payloadDir)

        var refusedMissingFw = false
        do {
            _ = try SystemDiskInstaller.install(
                payloadURL: fix.payloadDir,
                options: InstallOptions(installVulkanICD: false, dryRun: true, verifyCodeSignatures: false, allowNonRootSandbox: true, installMode: .bootkc),
                env: env
            )
        } catch {
            refusedMissingFw = true
        }
        check("BootKC install fails closed when GarnetExternalFirmware=true and payload/firmware/ is absent", refusedMissingFw)

        let fwDir = fix.payloadDir.appendingPathComponent("firmware")
        try fm.createDirectory(at: fwDir, withIntermediateDirectories: true)
        try Data("fw-blob-bytes".utf8).write(to: fwDir.appendingPathComponent("psp_14_0_2_sos.bin"))
        try Data("deadbeef  psp_14_0_2_sos.bin\n".utf8).write(to: fwDir.appendingPathComponent("manifest.sha256"))
        try regenerateSHA256SUMS(at: fix.payloadDir)

        // 4b. Seed legacy /Library/Extensions/Garnet.kext to verify dry-run emits pre-flip advisory without mutating it
        let legacyExtURL = sysRoot.appendingPathComponent("Library/Extensions/Garnet.kext")
        try fm.createDirectory(at: legacyExtURL, withIntermediateDirectories: true)
        let dryWithLegacy = try SystemDiskInstaller.install(
            payloadURL: fix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: true, verifyCodeSignatures: false, allowNonRootSandbox: true, installMode: .bootkc),
            env: env
        )
        check("BootKC dry-run detects legacy /Library/Extensions/Garnet*.kext and plans automatic AuxKC cleanup",
              dryWithLegacy.dryRun
              && dryWithLegacy.legacyAuxKCKextsDetected
              && dryWithLegacy.message.contains("automatically removed"))
        try fm.removeItem(at: legacyExtURL)

        let res = try SystemDiskInstaller.install(
            payloadURL: fix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true, installMode: .bootkc),
            env: env
        )
        let kmCreateCalled = mock.calls.contains { $0.exe == "/usr/bin/kmutil" && $0.args.first == "create" }
        check("BootKC Data-volume install succeeds on test sysroot, stages firmware, and never touches AuxKC or /Library/Extensions",
              res.executed
              && res.installMode == .bootkc
              && !res.legacyAuxKCKextsDetected
              && res.firmwareStagedCount == 2
              && !kmCreateCalled
              && fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/Application Support/Garnet/firmware/psp_14_0_2_sos.bin").path)
              && fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/Application Support/Garnet/firmware/manifest.sha256").path)
              && !fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/Extensions/Garnet.kext").path)
              && !fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/KernelCollections/AuxiliaryKernelExtensions.kc").path))

        // 4c. Uninstall on test sysroot under Full SIP 0x00000000 removes Data-volume artifacts & firmware without calling kmutil
        mock.calls.removeAll()
        let unRes = try SystemDiskInstaller.uninstall(
            options: UninstallOptions(removeDenylist: true, dryRun: false, allowNonRootSandbox: true),
            env: env
        )
        let kmCalledOnUninstall = mock.calls.contains { $0.exe == "/usr/bin/kmutil" }
        check("BootKC uninstall on test sysroot removes firmware & bundles without calling kmutil",
              unRes.executed
              && !kmCalledOnUninstall
              && !fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/Application Support/Garnet/firmware").path)
              && !fm.fileExists(atPath: sysRoot.appendingPathComponent("Library/GPUBundles/GarnetMetal.bundle").path))

        // 4d. Live-root Full SIP (0x00000000) fails closed for BootKC preflight, install, and /Library/GPUBundles uninstall
        mock.optionsIoreg = "\"csr-active-config\" = <00000000>\n\"boot-args\" = \"-v\""
        mock.csrutilStatus = "System Integrity Protection status: enabled."
        let liveFullSIPEnv = HostEnvironment(
            sysRoot: URL(fileURLWithPath: "/"),
            bootKCPath: fix.bootKC.path,
            systemKCPath: fix.sysKC.path,
            runner: mock,
            effectiveUID: 0
        )
        let fullSipInfo = liveFullSIPEnv.readSIPStatus()
        let fullSipBootPF = PreflightChecker.run(env: liveFullSIPEnv, payloadURL: fix.payloadDir, installMode: .bootkc)
        let fullSipBootCheck = fullSipBootPF.checks.first(where: { $0.name == "SIP / AuxKC Policy" })
        check("BootKC + Full SIP 0x00000000 reports sipSetupRequired and warns about /Library/GPUBundles SF_RESTRICTED",
              !fullSipInfo.filesystemProtectionsDisabled
              && !fullSipInfo.readyForAuxKC
              && fullSipBootPF.overallStatus == .sipSetupRequired
              && !fullSipBootPF.canInstall
              && fullSipBootCheck?.passed == false
              && fullSipBootCheck?.level == "WARN"
              && (fullSipBootCheck?.detail.contains("SF_RESTRICTED") ?? false)
              && (fullSipBootCheck?.detail.contains("0x0002") ?? false)
              && !(fullSipBootCheck?.detail.contains("`") ?? true))

        var liveInstallBlockedMsg = ""
        do {
            _ = try SystemDiskInstaller.install(
                payloadURL: fix.payloadDir,
                options: InstallOptions(installVulkanICD: false, dryRun: true, verifyCodeSignatures: false, allowNonRootSandbox: false, installMode: .bootkc),
                env: liveFullSIPEnv
            )
        } catch let err as SystemInstallError {
            liveInstallBlockedMsg = err.description
        }
        check("BootKC live-root install fails closed under Full SIP 0x00000000 with actionable guidance",
              liveInstallBlockedMsg.contains("/Library/GPUBundles")
              && liveInstallBlockedMsg.contains("0x0002")
              && liveInstallBlockedMsg.contains("0x00000000"))

        var liveUninstallBlockedMsg = ""
        do {
            try SystemDiskInstaller.checkGPUBundlesSIPWritable(
                env: liveFullSIPEnv,
                targetPaths: ["/Library/GPUBundles/GarnetMetal.bundle", "/Library/GPUBundles/GarnetVADriver.bundle"],
                operation: "uninstall"
            )
        } catch let err as SystemInstallError {
            liveUninstallBlockedMsg = err.description
        }
        check("Live-root uninstall fails closed under Full SIP 0x00000000 when /Library/GPUBundles bundles exist",
              liveUninstallBlockedMsg.contains("SF_RESTRICTED")
              && liveUninstallBlockedMsg.contains("GarnetMetal.bundle")
              && liveUninstallBlockedMsg.contains("0x0002")
              && liveUninstallBlockedMsg.contains("0x0003"))

        var liveUninstallNoGPUBundlesOK = true
        do {
            try SystemDiskInstaller.checkGPUBundlesSIPWritable(
                env: liveFullSIPEnv,
                targetPaths: ["/Library/Application Support/Garnet/firmware"],
                operation: "uninstall"
            )
        } catch {
            liveUninstallNoGPUBundlesOK = false
        }
        check("Live-root uninstall allows Full SIP when no /Library/GPUBundles targets exist",
              liveUninstallNoGPUBundlesOK)

        // 4e. FS-only unlock (0x0002) passes BootKC preflight + install, while AuxKC still requires 0x0003
        mock.optionsIoreg = "\"csr-active-config\" = <02000000>\n\"boot-args\" = \"-v\""
        mock.csrutilStatus = ""
        let fs0002Info = env.readSIPStatus()
        let fs0002BootPF = PreflightChecker.run(env: env, payloadURL: fix.payloadDir, installMode: .bootkc)
        let fs0002BootCheck = fs0002BootPF.checks.first(where: { $0.name == "SIP / AuxKC Policy" })
        check("BootKC + FS-only unlock 0x0002 sets filesystemProtectionsDisabled=true and passes preflight",
              fs0002Info.filesystemProtectionsDisabled
              && !fs0002Info.kextSigningDisabled
              && !fs0002Info.readyForAuxKC
              && fs0002BootPF.overallStatus == .ready
              && fs0002BootPF.canInstall
              && fs0002BootCheck?.passed == true
              && fs0002BootCheck?.level == "PASS"
              && (fs0002BootCheck?.detail.contains("/Library/GPUBundles") ?? false)
              && !(fs0002BootCheck?.detail.contains("`") ?? true))

        var live0002GPUBundlesOK = true
        do {
            try SystemDiskInstaller.checkGPUBundlesSIPWritable(
                env: liveFullSIPEnv,
                targetPaths: ["/Library/GPUBundles/GarnetMetal.bundle"],
                operation: "uninstall"
            )
        } catch {
            live0002GPUBundlesOK = false
        }
        check("Live-root /Library/GPUBundles SIP check allows 0x0002 FS-only unlock", live0002GPUBundlesOK)

        // 4f. OpenCoreValidator rejects mismatched GarnetBuildUUID between EFI/OC/Kexts/{Garnet,GarnetAccel}.kext
        let ocUuidRoot = root.appendingPathComponent("oc-uuid-check/EFI/OC")
        let ocUuidKexts = ocUuidRoot.appendingPathComponent("Kexts")
        try fm.createDirectory(at: ocUuidKexts.appendingPathComponent("Garnet.kext/Contents"), withIntermediateDirectories: true)
        try fm.createDirectory(at: ocUuidKexts.appendingPathComponent("GarnetAccel.kext/Contents"), withIntermediateDirectories: true)
        let writeBuildUUIDPlist: (URL, String, String) throws -> Void = { url, bid, uuid in
            let dict: [String: Any] = [
                "CFBundleIdentifier": bid,
                "GarnetBootKCLateBind": true,
                "GarnetBuildUUID": uuid
            ]
            try PropertyListSerialization.data(fromPropertyList: dict, format: .xml, options: 0).write(to: url)
        }
        try writeBuildUUIDPlist(
            ocUuidKexts.appendingPathComponent("Garnet.kext/Contents/Info.plist"),
            "org.garnet.driver",
            "0123456789abcdef0123456789abcdef"
        )
        try writeBuildUUIDPlist(
            ocUuidKexts.appendingPathComponent("GarnetAccel.kext/Contents/Info.plist"),
            "org.garnet.accel",
            "fedcba9876543210fedcba9876543210"
        )
        let ocUuidConfig = ocUuidRoot.appendingPathComponent("config.plist")
        let ocUuidPlist: [String: Any] = [
            "Kernel": ["Add": [
                ["BundlePath": "GarnetPCIBarCompat.kext", "Enabled": true, "ExecutablePath": "Contents/MacOS/GarnetPCIBarCompat", "PlistPath": "Contents/Info.plist", "MinKernel": "24.0.0", "MaxKernel": "25.99.99"],
                ["BundlePath": "Garnet.kext", "Enabled": true, "ExecutablePath": "Contents/MacOS/Garnet", "PlistPath": "Contents/Info.plist", "MinKernel": "24.0.0", "MaxKernel": "25.99.99"],
                ["BundlePath": "GarnetAccel.kext", "Enabled": true, "ExecutablePath": "Contents/MacOS/GarnetAccel", "PlistPath": "Contents/Info.plist", "MinKernel": "24.0.0", "MaxKernel": "25.99.99"]
            ]],
            "NVRAM": [
                "Add": ["7C436110-AB2A-4BBB-A880-FE41995C9F82": ["boot-args": "-v", "csr-active-config": Data([0, 0, 0, 0])]],
                "Delete": ["7C436110-AB2A-4BBB-A880-FE41995C9F82": ["boot-args", "csr-active-config"]]
            ]
        ]
        try PropertyListSerialization.data(fromPropertyList: ocUuidPlist, format: .xml, options: 0).write(to: ocUuidConfig)
        let uuidMismatchReport = try OpenCoreValidator.validate(
            configURL: ocUuidConfig,
            mode: .full,
            amfiMode: .legacy,
            installMode: .bootkc
        )
        check("OpenCoreValidator emits error when BootKC Garnet.kext and GarnetAccel.kext GarnetBuildUUID differ",
              !uuidMismatchReport.valid
              && uuidMismatchReport.findings.contains { $0.severity == .error && $0.message.contains("GarnetBuildUUID mismatch") })

        let fs0002BootInstall = try SystemDiskInstaller.install(
            payloadURL: fix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true, installMode: .bootkc),
            env: env
        )
        check("BootKC install succeeds under 0x0002 FS-only unlock",
              fs0002BootInstall.executed && fs0002BootInstall.installMode == .bootkc)

        let fs0002AuxPF = PreflightChecker.run(env: env, payloadURL: fix.payloadDir, installMode: .auxkc)
        var auxBlockedUnder0002 = false
        do {
            _ = try SystemDiskInstaller.install(
                payloadURL: fix.payloadDir,
                options: InstallOptions(installVulkanICD: false, dryRun: true, verifyCodeSignatures: false, allowNonRootSandbox: true, installMode: .auxkc),
                env: env
            )
        } catch {
            auxBlockedUnder0002 = true
        }
        check("AuxKC still requires 0x0003 and blocks install under 0x0002 FS-only unlock",
              fs0002AuxPF.overallStatus == .sipSetupRequired
              && !fs0002AuxPF.canInstall
              && auxBlockedUnder0002)

        // 5. Guided BootKC SIP FS-unlock / Full-SIP re-lock & self-lockout prevention
        let sipOCDir = root.appendingPathComponent("sip-guided-oc/EFI/OC")
        let sipKextsDir = sipOCDir.appendingPathComponent("Kexts")
        try fm.createDirectory(at: sipKextsDir, withIntermediateDirectories: true)
        try writeDummyLiluKext(at: sipKextsDir.appendingPathComponent("Lilu.kext"), shortVersion: "1.7.2")
        let sipCfgURL = sipOCDir.appendingPathComponent("config.plist")
        var sipPlist = makeOCPlist(
            exts: [("Lilu.kext", true), ("VirtualSMC.kext", true), ("GarnetPCIBarCompat.kext", true)],
            csrHex: "00000000",
            bootArgs: "-v keepsyms=1 custom-flag=42"
        )
        sipPlist["Misc"] = ["Security": ["SecureBootModel": "j160"]]
        if var nvram = sipPlist["NVRAM"] as? [String: Any],
           var nvAdd = nvram["Add"] as? [String: Any],
           var nvDel = nvram["Delete"] as? [String: Any] {
            nvAdd["4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14"] = ["UIScale": Data([0x02])]
            nvDel[OpenCoreValidator.nvramBootGUID] = ["boot-args"]
            nvram["Add"] = nvAdd
            nvram["Delete"] = nvDel
            sipPlist["NVRAM"] = nvram
        }
        try writePlist(sipPlist, to: sipCfgURL)
        let baselineURL = sipOCDir.appendingPathComponent(OpenCoreValidator.baselineBackupFilename)
        try Data("pre-garnet-baseline-sentinel".utf8).write(to: baselineURL)

        let unlockRes = try OpenCoreValidator.setBootKCSipFsMode(targetURL: sipCfgURL, unlockFs: true)
        let unlockedRoot = try PropertyListSerialization.propertyList(from: Data(contentsOf: sipCfgURL), options: [], format: nil) as? [String: Any] ?? [:]
        let unlockedNvram = (unlockedRoot["NVRAM"] as? [String: Any]) ?? [:]
        let unlockedAdd = ((unlockedNvram["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any]) ?? [:]
        let unlockedDel = ((unlockedNvram["Delete"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String]) ?? []
        let unlockedOtherGuid = ((unlockedNvram["Add"] as? [String: Any])?["4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14"] as? [String: Any]) ?? [:]
        let unlockedSecModel = ((unlockedRoot["Misc"] as? [String: Any])?["Security"] as? [String: Any])?["SecureBootModel"] as? String
        let unlockedKexts = (((unlockedRoot["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []).compactMap { $0["BundlePath"] as? String }
        check("OpenCoreValidator.setBootKCSipFsMode(unlockFs: true) writes 0x0002, adds NVRAM.Delete, and preserves SecureBootModel, kexts, boot-args, and baseline backup",
              unlockRes.csrValue == 0x0002
              && unlockRes.filesystemProtectionsUnlocked
              && !unlockRes.message.contains("`")
              && (unlockedAdd["csr-active-config"] as? Data) == Data([0x02, 0x00, 0x00, 0x00])
              && (unlockedAdd["boot-args"] as? String) == "-v keepsyms=1 custom-flag=42"
              && unlockedDel.contains("boot-args")
              && unlockedDel.contains("csr-active-config")
              && (unlockedOtherGuid["UIScale"] as? Data) == Data([0x02])
              && unlockedSecModel == "j160"
              && unlockedKexts == ["Lilu.kext", "VirtualSMC.kext", "GarnetPCIBarCompat.kext"]
              && (try? Data(contentsOf: baselineURL)) == Data("pre-garnet-baseline-sentinel".utf8)
              && fm.fileExists(atPath: unlockRes.backupPath)
              && (try? OpenCoreValidator.readCsrActiveConfig(configURL: sipCfgURL)) == 0x0002)

        let lockRes = try OpenCoreValidator.setBootKCSipFsMode(targetURL: sipCfgURL, unlockFs: false)
        let lockedRoot = try PropertyListSerialization.propertyList(from: Data(contentsOf: sipCfgURL), options: [], format: nil) as? [String: Any] ?? [:]
        let lockedAdd = (((lockedRoot["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any]) ?? [:]
        let lockedDel = (((lockedRoot["NVRAM"] as? [String: Any])?["Delete"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String]) ?? []
        let lockedSecModel = ((lockedRoot["Misc"] as? [String: Any])?["Security"] as? [String: Any])?["SecureBootModel"] as? String
        check("OpenCoreValidator.setBootKCSipFsMode(unlockFs: false) re-locks Full SIP 0x00000000 and preserves SecureBootModel & NVRAM.Delete",
              lockRes.csrValue == 0x0000
              && !lockRes.filesystemProtectionsUnlocked
              && !lockRes.message.contains("`")
              && (lockedAdd["csr-active-config"] as? Data) == Data([0x00, 0x00, 0x00, 0x00])
              && lockedDel.contains("boot-args")
              && lockedDel.contains("csr-active-config")
              && lockedSecModel == "j160"
              && (try? OpenCoreValidator.readCsrActiveConfig(configURL: sipCfgURL)) == 0x0000)

        // BootKC configure with keepFsSipUnlockedForInstall=true writes 0x0002 and stays valid
        let keepUnlockRes = try OpenCoreValidator.configure(
            targetURL: sipCfgURL,
            mode: .full,
            amfiMode: .anchor,
            payloadURL: payload,
            installMode: .bootkc,
            keepFsSipUnlockedForInstall: true
        )
        check("BootKC configure with keepFsSipUnlockedForInstall=true stages kexts with csr-active-config = 0x0002 and passes validation",
              keepUnlockRes.report.valid
              && (try? OpenCoreValidator.readCsrActiveConfig(configURL: sipCfgURL)) == 0x0002)

        // Self-lockout detection across missing, outdated, current, and already-locked host states
        let bundleCheckRoot = root.appendingPathComponent("bundle-state-check")
        try fm.createDirectory(at: bundleCheckRoot, withIntermediateDirectories: true)
        let bundleCheckEnv = HostEnvironment(sysRoot: bundleCheckRoot, runner: mock, effectiveUID: 501)
        let stateMissing = DiagnosticsManager.inspectInstalledGPUBundleState(env: bundleCheckEnv, payloadURL: fix.payloadDir)
        check("Self-lockout warning triggers when GarnetMetal.bundle is missing on an unlocked host, and not when already on Full SIP or AuxKC",
              !stateMissing.metalBundlePresent
              && !stateMissing.matchesCurrentPayload
              && OpenCoreValidator.shouldWarnBootKCSelfLockout(installMode: .bootkc, bundleState: stateMissing, sip: fs0002Info)
              && !OpenCoreValidator.shouldWarnBootKCSelfLockout(installMode: .bootkc, bundleState: stateMissing, sip: fullSipInfo)
              && !OpenCoreValidator.shouldWarnBootKCSelfLockout(installMode: .auxkc, bundleState: stateMissing, sip: fs0002Info))

        // Outdated version installed -> still warns before locking Full SIP
        let installedMetalDir = bundleCheckEnv.url(forSystemPath: "\(GarnetPaths.gpuBundlesDir)/GarnetMetal.bundle")
        let installedManifest = bundleCheckEnv.url(forSystemPath: GarnetPaths.manifestPath)
        try fm.createDirectory(at: installedMetalDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: installedManifest.deletingLastPathComponent(), withIntermediateDirectories: true)
        try Data("GARNET_VERSION=0.1.9\n".utf8).write(to: installedManifest)
        let stateOutdated = DiagnosticsManager.inspectInstalledGPUBundleState(env: bundleCheckEnv, payloadURL: fix.payloadDir)
        check("Self-lockout warning triggers when installed GarnetMetal.bundle version is outdated vs current payload",
              stateOutdated.metalBundlePresent
              && stateOutdated.anyProtectedBundlePresent
              && !stateOutdated.matchesCurrentPayload
              && OpenCoreValidator.shouldWarnBootKCSelfLockout(installMode: .bootkc, bundleState: stateOutdated, sip: fs0002Info))

        // Matching version installed, but missing GarnetVulkan.bundle (present in payload) -> still not current
        try fm.removeItem(at: installedManifest)
        try fm.copyItem(at: fix.payloadDir.appendingPathComponent("MANIFEST.txt"), to: installedManifest)
        let stateMissingVulkan = DiagnosticsManager.inspectInstalledGPUBundleState(env: bundleCheckEnv, payloadURL: fix.payloadDir)
        check("inspectInstalledGPUBundleState requires GarnetVulkan.bundle to match payload standalone RADV",
              stateMissingVulkan.metalBundlePresent
              && !stateMissingVulkan.vulkanBundlePresent
              && !stateMissingVulkan.matchesCurrentPayload)

        // Matching GarnetVulkan.bundle installed -> clears self-lockout warning
        let installedRadvURL = bundleCheckEnv.url(forSystemPath: GarnetPaths.sharedRadvDylibPath)
        try fm.createDirectory(at: installedRadvURL.deletingLastPathComponent(), withIntermediateDirectories: true)
        try fm.copyItem(at: fix.payloadDir.appendingPathComponent("optional/vulkan/libvulkan_radeon.dylib"), to: installedRadvURL)
        let stateCurrent = DiagnosticsManager.inspectInstalledGPUBundleState(env: bundleCheckEnv, payloadURL: fix.payloadDir)
        check("Self-lockout warning clears once installed GarnetMetal.bundle and GarnetVulkan.bundle match current payload",
              stateCurrent.metalBundlePresent
              && stateCurrent.vulkanBundlePresent
              && stateCurrent.matchesCurrentPayload
              && !OpenCoreValidator.shouldWarnBootKCSelfLockout(installMode: .bootkc, bundleState: stateCurrent, sip: fs0002Info))

        // Standalone GarnetVulkan.bundle or GarnetZinkGLDriver.bundle counts in anyProtectedBundlePresent
        let zinkOnlyRoot = root.appendingPathComponent("bundle-state-zink-only")
        try fm.createDirectory(at: zinkOnlyRoot, withIntermediateDirectories: true)
        let zinkOnlyEnv = HostEnvironment(sysRoot: zinkOnlyRoot, runner: mock, effectiveUID: 501)
        try fm.createDirectory(at: zinkOnlyEnv.url(forSystemPath: GarnetPaths.zinkGLBundlePath), withIntermediateDirectories: true)
        let zinkOnlyState = DiagnosticsManager.inspectInstalledGPUBundleState(env: zinkOnlyEnv)
        check("inspectInstalledGPUBundleState counts GarnetZinkGLDriver.bundle in anyProtectedBundlePresent",
              !zinkOnlyState.metalBundlePresent
              && zinkOnlyState.zinkGLBundlePresent
              && zinkOnlyState.anyProtectedBundlePresent)
    }

    static func runAMFIGuardAndWatchdogArmingTests(tempRoot: URL) throws {
        let fm = FileManager.default
        let root = tempRoot.appendingPathComponent("amfi-lilu-watchdog-tests")
        try fm.createDirectory(at: root, withIntermediateDirectories: true)

        // 1. Semantic version parser & >= 1.7.2 check
        let v169 = OpenCoreValidator.parseSemanticVersion("1.6.9")
        let v171 = OpenCoreValidator.parseSemanticVersion("1.7.1")
        let v172Pre = OpenCoreValidator.parseSemanticVersion("1.7.2-beta1")
        let v172 = OpenCoreValidator.parseSemanticVersion("1.7.2")
        let v173 = OpenCoreValidator.parseSemanticVersion("1.7.3")
        let v1710 = OpenCoreValidator.parseSemanticVersion("1.7.10")
        let v18 = OpenCoreValidator.parseSemanticVersion("1.8")
        let v200 = OpenCoreValidator.parseSemanticVersion("2.0.0")
        let vBad = OpenCoreValidator.parseSemanticVersion("not-a-version")
        check("Lilu semantic version parser enforces >= 1.7.2 strictly",
              v169?.meetsMinimumForAMFIAnchor == false
              && v171?.meetsMinimumForAMFIAnchor == false
              && v172Pre?.meetsMinimumForAMFIAnchor == false
              && v172?.meetsMinimumForAMFIAnchor == true
              && v173?.meetsMinimumForAMFIAnchor == true
              && v1710?.meetsMinimumForAMFIAnchor == true
              && v18?.meetsMinimumForAMFIAnchor == true
              && v200?.meetsMinimumForAMFIAnchor == true
              && vBad == nil)

        // 2. macOS beta build detection
        check("OpenCoreValidator.isMacOSBetaBuild distinguishes release vs beta seed builds",
              !OpenCoreValidator.isMacOSBetaBuild("25G332")
              && !OpenCoreValidator.isMacOSBetaBuild("25G83")
              && !OpenCoreValidator.isMacOSBetaBuild(nil)
              && !OpenCoreValidator.isMacOSBetaBuild("")
              && OpenCoreValidator.isMacOSBetaBuild("25A5279m")
              && OpenCoreValidator.isMacOSBetaBuild("25G5042a")
              && OpenCoreValidator.isMacOSBetaBuild("26.0 Beta 1"))

        // 3. Build EFI + CA payload fixtures
        let efiDir = root.appendingPathComponent("EFI/OC")
        let kextsDir = efiDir.appendingPathComponent("Kexts")
        try fm.createDirectory(at: kextsDir, withIntermediateDirectories: true)
        let cfgURL = efiDir.appendingPathComponent("config.plist")
        try writePlist(
            makeOCPlist(
                exts: [("Lilu.kext", true), ("VirtualSMC.kext", true)],
                csrHex: "03000000",
                bootArgs: "-v keepsyms=1 amfi=0x80"
            ),
            to: cfgURL
        )

        let payload = root.appendingPathComponent("ca-payload")
        let compatDir = payload.appendingPathComponent("optional/GarnetPCIBarCompat.kext/Contents/MacOS")
        let amfiDir = payload.appendingPathComponent("optional/AMFIAnchor.kext/Contents/MacOS")
        let bootkcDir = payload.appendingPathComponent("optional/bootkc")
        try fm.createDirectory(at: compatDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: amfiDir, withIntermediateDirectories: true)
        try writePlist(["CFBundleIdentifier": "org.garnet.pcibarcompat"], to: payload.appendingPathComponent("optional/GarnetPCIBarCompat.kext/Contents/Info.plist"))
        try Data("compat".utf8).write(to: compatDir.appendingPathComponent("GarnetPCIBarCompat"))
        try writePlist(["CFBundleIdentifier": "org.b00t0x.AMFIAnchor", "CFBundleExecutable": "AMFIAnchor", "CFBundleVersion": "0.1.0"], to: payload.appendingPathComponent("optional/AMFIAnchor.kext/Contents/Info.plist"))
        try Data("amfi".utf8).write(to: amfiDir.appendingPathComponent("AMFIAnchor"))
        let freshSKID = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
        try writeDummyAnchorInjector(at: payload.appendingPathComponent("optional/GarnetAnchorInjector.kext"), skidHex: freshSKID)

        let gKext = bootkcDir.appendingPathComponent("Garnet.kext")
        let hKext = bootkcDir.appendingPathComponent("GarnetHDAU.kext")
        let aKext = bootkcDir.appendingPathComponent("GarnetAccel.kext")
        try fm.createDirectory(at: gKext.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
        try fm.createDirectory(at: hKext.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
        try fm.createDirectory(at: aKext.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
        let bootKCBuildUUID = "0123456789abcdef0123456789abcdef"
        try writePlist([
            "CFBundleIdentifier": "org.garnet.driver",
            "CFBundleExecutable": "Garnet",
            "CFBundleVersion": "0.2.6",
            "GarnetBootKCLateBind": true,
            "GarnetBuildUUID": bootKCBuildUUID,
            "OSBundleLibraries": ["com.apple.iokit.IOPCIFamily": "1.0", "com.apple.kpi.iokit": "20.0.0"]
        ], to: gKext.appendingPathComponent("Contents/Info.plist"))
        try Data("garnet-bootkc".utf8).write(to: gKext.appendingPathComponent("Contents/MacOS/Garnet"))
        try writePlist([
            "CFBundleIdentifier": "org.garnet.hdau",
            "CFBundleExecutable": "GarnetHDAU",
            "CFBundleVersion": "0.2.6",
            "GarnetBootKCLateBind": true,
            "GarnetBuildUUID": bootKCBuildUUID,
            "OSBundleLibraries": ["com.apple.iokit.IOPCIFamily": "1.0", "com.apple.kpi.iokit": "20.0.0"]
        ], to: hKext.appendingPathComponent("Contents/Info.plist"))
        try Data("hdau-bootkc".utf8).write(to: hKext.appendingPathComponent("Contents/MacOS/GarnetHDAU"))
        try writePlist([
            "CFBundleIdentifier": "org.garnet.accel",
            "CFBundleExecutable": "GarnetAccel",
            "CFBundleVersion": "0.2.6",
            "GarnetBootKCLateBind": true,
            "GarnetBuildUUID": bootKCBuildUUID,
            "OSBundleLibraries": ["com.apple.kpi.iokit": "20.0.0", "com.apple.kpi.libkern": "20.0.0"]
        ], to: aKext.appendingPathComponent("Contents/Info.plist"))
        try Data("accel-bootkc".utf8).write(to: aKext.appendingPathComponent("Contents/MacOS/GarnetAccel"))

        // 4. Lilu missing Info.plist -> recommendedAMFIMode & auto-configure fall back to .legacy (preserve amfi=0x80)
        let liluURL = kextsDir.appendingPathComponent("Lilu.kext")
        try writeDummyLiluKext(at: liluURL, shortVersion: nil)
        let recNoPlist = OpenCoreValidator.recommendedAMFIMode(configURL: cfgURL, payloadURL: payload, trustAnchorEnabled: true, hostBuildVersion: "25G332")
        check("recommendedAMFIMode falls back to .legacy when Lilu Info.plist is missing",
              recNoPlist.mode == .legacy && recNoPlist.reason.contains("1.7.2"))

        // 5. Lilu 1.7.1 -> recommendedAMFIMode & auto-configure fall back to .legacy and DO NOT strip amfi=0x80
        try writeDummyLiluKext(at: liluURL, shortVersion: "1.7.1")
        let recOldLilu = OpenCoreValidator.recommendedAMFIMode(configURL: cfgURL, payloadURL: payload, trustAnchorEnabled: true, hostBuildVersion: "25G332")
        check("recommendedAMFIMode falls back to .legacy when Lilu.kext is 1.7.1 (< 1.7.2)",
              recOldLilu.mode == .legacy && recOldLilu.reason.contains("1.7.1") && recOldLilu.reason.contains("1.7.2"))

        let autoOldLiluRes = try OpenCoreValidator.configure(targetURL: cfgURL, mode: .full, amfiMode: nil, payloadURL: payload)
        let oldLiluRoot = try PropertyListSerialization.propertyList(from: Data(contentsOf: cfgURL), options: [], format: nil) as? [String: Any] ?? [:]
        let oldLiluArgs = ((((oldLiluRoot["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any])?["boot-args"] as? String) ?? ""
        check("OC configure auto-select keeps .legacy and amfi=0x80 when Lilu.kext is 1.7.1",
              autoOldLiluRes.amfiMode == .legacy && oldLiluArgs.contains("amfi=0x80"))

        let preOldAnchorSHA = try PayloadVerifier.sha256Hex(fileURL: cfgURL)
        var failedOldExplicitAnchor = false
        do {
            _ = try OpenCoreValidator.configure(targetURL: cfgURL, mode: .full, amfiMode: .anchor, payloadURL: payload)
        } catch {
            failedOldExplicitAnchor = true
        }
        let postOldAnchorSHA = try PayloadVerifier.sha256Hex(fileURL: cfgURL)
        check("OC configure explicit .anchor rejects Lilu.kext 1.7.1 without modifying config.plist",
              failedOldExplicitAnchor && preOldAnchorSHA == postOldAnchorSHA)

        var failedBootKCOldLilu = false
        do {
            _ = try OpenCoreValidator.configure(targetURL: cfgURL, mode: .full, amfiMode: nil, payloadURL: payload, installMode: .bootkc)
        } catch {
            failedBootKCOldLilu = true
        }
        check("OC configure BootKC rejects Lilu.kext 1.7.1 instead of falling back to legacy amfi=0x80",
              failedBootKCOldLilu)

        // 6. Upgrade Lilu to 1.7.2 -> beta advisory & Full SIP BootKC + legacy rejection
        try writeDummyLiluKext(at: liluURL, shortVersion: "1.7.2")
        let recBetaNoArg = OpenCoreValidator.recommendedAMFIMode(configURL: cfgURL, payloadURL: payload, trustAnchorEnabled: true, hostBuildVersion: "25G5042a")
        check("recommendedAMFIMode selects .anchor on Lilu 1.7.2 and includes -lilubetaall advisory on macOS beta",
              recBetaNoArg.mode == .anchor && recBetaNoArg.reason.contains("-lilubetaall"))
        let recRelease = OpenCoreValidator.recommendedAMFIMode(configURL: cfgURL, payloadURL: payload, trustAnchorEnabled: true, hostBuildVersion: "25G332")
        check("recommendedAMFIMode omits -lilubetaall advisory on release macOS build",
              recRelease.mode == .anchor && !recRelease.reason.contains("-lilubetaall"))

        let betaCfgURL = efiDir.appendingPathComponent("config-beta.plist")
        try writePlist(
            makeOCPlist(
                exts: [("Lilu.kext", true), ("VirtualSMC.kext", true)],
                csrHex: "03000000",
                bootArgs: "-v keepsyms=1 -lilubetaall"
            ),
            to: betaCfgURL
        )
        let recBetaWithArg = OpenCoreValidator.recommendedAMFIMode(configURL: betaCfgURL, payloadURL: payload, trustAnchorEnabled: true, hostBuildVersion: "25G5042a")
        check("recommendedAMFIMode omits -lilubetaall advisory when -lilubetaall is already in boot-args",
              recBetaWithArg.mode == .anchor && !recBetaWithArg.reason.contains("-lilubetaall"))

        let preBootKCLegacySHA = try PayloadVerifier.sha256Hex(fileURL: cfgURL)
        var failedBootKCLegacy = false
        do {
            _ = try OpenCoreValidator.configure(targetURL: cfgURL, mode: .full, amfiMode: .legacy, payloadURL: payload, installMode: .bootkc)
        } catch {
            failedBootKCLegacy = true
        }
        let postBootKCLegacySHA = try PayloadVerifier.sha256Hex(fileURL: cfgURL)
        check("OC configure rejects Full SIP BootKC + legacy amfi=0x80 without modifying config.plist",
              failedBootKCLegacy && preBootKCLegacySHA == postBootKCLegacySHA)

        let valBootKCLegacy = try OpenCoreValidator.validate(configURL: cfgURL, mode: .full, amfiMode: .legacy, installMode: .bootkc, hostBuildVersion: "25G332")
        check("OC validate rejects Full SIP BootKC + legacy amfi=0x80 with error",
              !valBootKCLegacy.valid
              && valBootKCLegacy.findings.contains { $0.severity == .error && $0.message.contains("amfi=0x80") })

        // 7. Always refresh GarnetAnchorInjector.kext from payload (never reuse stale EFI CA SKID)
        let staleSKID = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
        let efiInjURL = kextsDir.appendingPathComponent("GarnetAnchorInjector.kext")
        try writeDummyAnchorInjector(at: efiInjURL, skidHex: staleSKID)
        let stalePlistBefore = try String(contentsOf: efiInjURL.appendingPathComponent("Contents/Info.plist"), encoding: .utf8)
        let staleB64 = hexToData(staleSKID).base64EncodedString()
        let freshB64 = hexToData(freshSKID).base64EncodedString()

        let refreshedBootKC = try OpenCoreValidator.configure(targetURL: cfgURL, mode: .full, amfiMode: .anchor, payloadURL: payload, installMode: .bootkc)
        let freshPlistAfter = try String(contentsOf: efiInjURL.appendingPathComponent("Contents/Info.plist"), encoding: .utf8)
        check("OC configure always refreshes GarnetAnchorInjector.kext from payload, replacing stale CA SKID",
              refreshedBootKC.report.valid
              && stalePlistBefore.contains(staleB64)
              && freshPlistAfter.contains(freshB64)
              && !freshPlistAfter.contains(staleB64))

        // Validate catches beta missing -lilubetaall as INFO advisory and catches Lilu 1.7.1 on disk as ERROR
        let valBetaInfo = try OpenCoreValidator.validate(configURL: cfgURL, mode: .full, amfiMode: .anchor, installMode: .bootkc, hostBuildVersion: "25G5042a")
        check("OC validate emits -lilubetaall advisory on macOS beta without breaking valid status",
              valBetaInfo.valid
              && valBetaInfo.findings.contains { $0.severity == .info && $0.message.contains("-lilubetaall") })

        try writeDummyLiluKext(at: liluURL, shortVersion: "1.7.1")
        let valOldLiluDisk = try OpenCoreValidator.validate(configURL: cfgURL, mode: .full, amfiMode: .anchor, installMode: .bootkc, hostBuildVersion: "25G332")
        check("OC validate fails when sibling EFI/OC/Kexts/Lilu.kext is 1.7.1 (< 1.7.2)",
              !valOldLiluDisk.valid
              && valOldLiluDisk.findings.contains { $0.severity == .error && $0.keyPath == "Kernel.Add[Lilu.kext]" && $0.message.contains("1.7.1") })
        try writeDummyLiluKext(at: liluURL, shortVersion: "1.7.2")

        // Payload lacking optional/GarnetAnchorInjector.kext refuses stale EFI injector in anchor mode
        let noInjPayload = root.appendingPathComponent("no-inj-payload")
        try fm.copyItem(at: payload, to: noInjPayload)
        try fm.removeItem(at: noInjPayload.appendingPathComponent("optional/GarnetAnchorInjector.kext"))
        var refusedStaleInj = false
        do {
            _ = try OpenCoreValidator.configure(targetURL: cfgURL, mode: .full, amfiMode: .anchor, payloadURL: noInjPayload, installMode: .auxkc)
        } catch {
            refusedStaleInj = true
        }
        check("OC configure refuses stale EFI GarnetAnchorInjector.kext when payload omits it", refusedStaleInj)

        // 8. One-shot post-install boot watchdog NVRAM arming
        let wdMock = MockCommandRunner()
        let realRootEnv = HostEnvironment(sysRoot: URL(fileURLWithPath: "/"), runner: wdMock, effectiveUID: 0)
        let armOK = SystemDiskInstaller.armPostInstallBootWatchdog(env: realRootEnv)
        check("SystemDiskInstaller.armPostInstallBootWatchdog writes GarnetBootWatchdog=1 on live root",
              armOK.armed
              && armOK.warning == nil
              && wdMock.nvramWatchdogValue == "1"
              && wdMock.calls.contains { $0.exe == "/usr/sbin/nvram" && $0.args == ["\(DiagnosticsManager.bootWatchdogNVRAMKey)=1"] })

        wdMock.calls.removeAll()
        wdMock.nvramWriteFail = true
        let armFail = SystemDiskInstaller.armPostInstallBootWatchdog(env: realRootEnv)
        check("SystemDiskInstaller.armPostInstallBootWatchdog returns non-fatal warning when nvram write fails",
              !armFail.armed && armFail.warning != nil)

        wdMock.calls.removeAll()
        wdMock.nvramWriteFail = false
        let sandboxEnv = HostEnvironment(sysRoot: root, runner: wdMock, effectiveUID: 501)
        let armSandbox = SystemDiskInstaller.armPostInstallBootWatchdog(env: sandboxEnv)
        check("SystemDiskInstaller.armPostInstallBootWatchdog skips live host NVRAM on test sysroot",
              !armSandbox.armed
              && armSandbox.warning != nil
              && !wdMock.calls.contains { $0.exe == "/usr/sbin/nvram" })

        // 8b. armPostInstallBootWatchdog verifies readback and alerts loudly when parked (>= 2) fails
        wdMock.calls.removeAll()
        wdMock.nvramWatchdogValue = "2"
        wdMock.nvramWriteFail = false
        wdMock.nvramWriteNoop = false
        let armUnparkOK = SystemDiskInstaller.armPostInstallBootWatchdog(env: realRootEnv)
        check("armPostInstallBootWatchdog clears parked count 2 -> 1 and verifies readback",
              armUnparkOK.armed && armUnparkOK.warning == nil && wdMock.nvramWatchdogValue == "1")

        wdMock.calls.removeAll()
        wdMock.nvramWatchdogValue = "2"
        wdMock.nvramWriteFail = true
        let armParkedWriteFail = SystemDiskInstaller.armPostInstallBootWatchdog(env: realRootEnv)
        check("armPostInstallBootWatchdog emits ACTION REQUIRED with watchdog reset hint when write fails while parked",
              !armParkedWriteFail.armed
              && (armParkedWriteFail.warning?.contains("ACTION REQUIRED") ?? false)
              && (armParkedWriteFail.warning?.contains("sudo garnetctl watchdog reset") ?? false))

        wdMock.calls.removeAll()
        wdMock.nvramWatchdogValue = "2"
        wdMock.nvramWriteFail = false
        wdMock.nvramWriteNoop = true
        let armParkedReadbackFail = SystemDiskInstaller.armPostInstallBootWatchdog(env: realRootEnv)
        check("armPostInstallBootWatchdog catches silent write no-op via readback when parked",
              !armParkedReadbackFail.armed
              && (armParkedReadbackFail.warning?.contains("ACTION REQUIRED") ?? false)
              && (armParkedReadbackFail.warning?.contains("readback returned 2") ?? false)
              && (armParkedReadbackFail.warning?.contains("sudo garnetctl watchdog reset") ?? false))
        wdMock.nvramWriteNoop = false

        // 8c. Uninstall clears GarnetBootWatchdog and recovery NVRAM keys on live root only
        wdMock.calls.removeAll()
        wdMock.nvramWatchdogValue = "2"
        wdMock.nvramRecoverActionValue = "uninstall"
        wdMock.nvramRecoverEspStatusValue = "ok"
        let clearedLive = SystemDiskInstaller.clearBootWatchdogAndRecoveryNVRAMBestEffort(env: realRootEnv)
        check("clearBootWatchdogAndRecoveryNVRAMBestEffort clears all 4 keys on live root",
              clearedLive.count == 4
              && clearedLive.contains(DowngradeAndUpgradeBridge.odRollbackNVRAMKey)
              && wdMock.nvramWatchdogValue == nil
              && wdMock.nvramRecoverActionValue == nil
              && wdMock.nvramRecoverEspStatusValue == nil)

        wdMock.calls.removeAll()
        wdMock.nvramWatchdogValue = "2"
        let clearedSandbox = SystemDiskInstaller.clearBootWatchdogAndRecoveryNVRAMBestEffort(env: sandboxEnv)
        check("clearBootWatchdogAndRecoveryNVRAMBestEffort never touches host NVRAM on test sysroot",
              clearedSandbox.isEmpty
              && wdMock.nvramWatchdogValue == "2"
              && !wdMock.calls.contains { $0.exe == "/usr/sbin/nvram" })
    }

    static func runWatchdogHdauAndDiagGapTests(tempRoot: URL) throws {
        let fm = FileManager.default
        let root = tempRoot.appendingPathComponent("watchdog-hdau-diag-gaps")
        try fm.createDirectory(at: root, withIntermediateDirectories: true)

        // 1. RuntimeStatusReport exposes driverAttached distinct from driverLoaded
        let mock = MockCommandRunner()
        let env = HostEnvironment(sysRoot: root, runner: mock, effectiveUID: 501)
        mock.kmutilLoaded = "org.garnet.driver\norg.garnet.pcibarcompat"
        mock.garnetDriverIoreg = ""
        mock.nvramWatchdogValue = "2"
        let parkedStatus = DiagnosticsManager.collectStatus(env: env)
        check("collectStatus reports driverLoaded=true, driverAttached=false when kext loaded but GarnetDriver parked",
              parkedStatus.driverLoaded && !parkedStatus.driverAttached && parkedStatus.bootWatchdog.state == .parked)

        mock.garnetDriverIoreg = "\"Garnet,BootState\" = \"ARMED\"\n\"Garnet,Watchdog\" = \"healthy\""
        mock.nvramWatchdogValue = nil
        let attachedStatus = DiagnosticsManager.collectStatus(env: env)
        check("collectStatus reports driverLoaded=true, driverAttached=true when GarnetDriver is attached",
              attachedStatus.driverLoaded && attachedStatus.driverAttached && attachedStatus.bootWatchdog.state == .healthy)

        // 2. PCI GPU fallback display names when IOPCIDevice has no model property
        let noModelCases: [(String, String, String, String)] = [
            ("02100000", "90750000", "c0000000", "AMD Radeon RX 9060 XT"),
            ("02100000", "90750000", "c1000000", "AMD Radeon RX 9060 XT LP"),
            ("02100000", "90750000", "c7000000", "AMD Radeon RX 9060"),
            ("02100000", "50750000", "c0000000", "AMD Radeon RX 9070 XT"),
            ("02100000", "50750000", "c2000000", "AMD Radeon RX 9070 GRE"),
            ("02100000", "50750000", "c3000000", "AMD Radeon RX 9070"),
            ("02100000", "51750000", "c0000000", "AMD Radeon AI PRO R9700"),
            ("02100000", "51750000", "c1000000", "AMD Radeon AI PRO R9700S"),
            ("02100000", "51750000", "c8000000", "AMD Radeon AI PRO R9600D")
        ]
        var allFallbackMatched = true
        for (vHex, dHex, rHex, expectedName) in noModelCases {
            mock.pciGPUsIoreg = """
            +-o GFX0@0  <class IOPCIDevice>
                "vendor-id" = <\(vHex)>
                "device-id" = <\(dHex)>
                "revision-id" = <\(rHex)>
                "class-code" = <00000300>
            """
            let parsed = env.readPCIGPUs()
            if parsed.first?.model != expectedName {
                allFallbackMatched = false
            }
        }
        check("readPCIGPUs resolves Navi 44 and Navi 48 fallback display names when IOPCIDevice omits model",
              allFallbackMatched)

        // Restore Navi 44 RX 9060 XT (no model property) for preflight + Full SIP BootKC checks
        mock.pciGPUsIoreg = """
        +-o GFX0@0  <class IOPCIDevice>
            "vendor-id" = <02100000>
            "device-id" = <90750000>
            "revision-id" = <c0000000>
            "class-code" = <00000300>
            "assigned-addresses" = <00000000 00000000 00000000 00000004 00000000>
        """
        let iopci = makeIOPCIMachO(uuid: PCIBarCompatCheck.verifiedIOPCIFamilyUUIDs[0].uuid) { body, rel in
            populateValidIOPCIFunc(bytes: &body, textRel: rel, entryHdrOff: 0x3712E)
        }
        let fix = try buildSyntheticKCsAndPayload(root: root, iopciData: iopci)
        let kcEnv = HostEnvironment(
            sysRoot: root,
            bootKCPath: "/kcs/BootKernelExtensions.kc",
            systemKCPath: "/kcs/SystemKernelExtensions.kc",
            runner: mock,
            effectiveUID: 501
        )

        // 3. Full SIP BootKC preflight requires Filesystem Protections unlock (0x0002/0x0003) and warns on parked watchdog
        mock.csrutilStatus = "System Integrity Protection status: enabled."
        mock.optionsIoreg = "\"csr-active-config\" = <00000000>\n\"boot-args\" = \"-v\""
        mock.nvramWatchdogValue = "2"
        let fullSipBootKCPreflight = PreflightChecker.run(env: kcEnv, payloadURL: fix.payloadDir, installMode: .bootkc)
        let sipItem = fullSipBootKCPreflight.checks.first(where: { $0.name == "SIP / AuxKC Policy" })
        let wdItem = fullSipBootKCPreflight.checks.first(where: { $0.name == "Boot Watchdog" })
        let gpuItem = fullSipBootKCPreflight.checks.first(where: { $0.name == "GPU Hardware" })
        check("PreflightChecker requires FS unlock under Full SIP 0x00000000 in BootKC mode, resolves RX 9060 XT name, and warns on parked watchdog",
              fullSipBootKCPreflight.overallStatus == .sipSetupRequired
              && !fullSipBootKCPreflight.canInstall
              && sipItem?.passed == false
              && sipItem?.level == "WARN"
              && (sipItem?.detail.contains("SF_RESTRICTED") ?? false)
              && (gpuItem?.detail.contains("AMD Radeon RX 9060 XT") ?? false)
              && wdItem?.passed == false
              && wdItem?.level == "WARN"
              && (wdItem?.detail.contains("garnetctl watchdog reset") ?? false))

        mock.nvramWatchdogValue = nil
        let standbyPreflight = PreflightChecker.run(env: kcEnv, payloadURL: fix.payloadDir, installMode: .bootkc)
        let wdStandbyItem = standbyPreflight.checks.first(where: { $0.name == "Boot Watchdog" })
        check("PreflightChecker reports Boot Watchdog PASS when standby",
              wdStandbyItem?.passed == true && wdStandbyItem?.level == "PASS")

        // 4. DiagnosticsManager.inferredInstallMode infers .bootkc under Full SIP when /L/E/Garnet.kext is absent
        check("inferredInstallMode returns .bootkc on Full SIP host without /L/E/Garnet.kext",
              DiagnosticsManager.inferredInstallMode(env: kcEnv) == .bootkc)

        // 5. Diagnostics export fixes: sandbox filter, dmesg (root vs non-root), firmware/recovery paths, HDAU/Hold ioreg, recovery.log summary, BootKC preflight
        let rootEnv = HostEnvironment(
            sysRoot: root,
            bootKCPath: "/kcs/BootKernelExtensions.kc",
            systemKCPath: "/kcs/SystemKernelExtensions.kc",
            runner: mock,
            effectiveUID: 0
        )
        try fm.createDirectory(at: rootEnv.url(forSystemPath: GarnetPaths.firmwareDir), withIntermediateDirectories: true)
        try "sha256  psp_14_0_2_sos.bin\n".write(
            to: rootEnv.url(forSystemPath: GarnetPaths.firmwareManifestPath),
            atomically: true,
            encoding: .utf8
        )
        try fm.createDirectory(at: rootEnv.url(forSystemPath: GarnetPaths.launchDaemonsDir), withIntermediateDirectories: true)
        try "<plist/>".write(
            to: rootEnv.url(forSystemPath: GarnetPaths.recoveryDaemonPath),
            atomically: true,
            encoding: .utf8
        )
        mock.calls.removeAll()
        mock.kmutilLoaded = "org.garnet.driver\norg.garnet.hdau\norg.garnet.accel\norg.garnet.pcibarcompat\norg.garnet.smc"

        let statusCheck = DiagnosticsManager.collectStatus(env: rootEnv)
        check("DiagnosticsManager.collectStatus reports GarnetHDAU, Garnet,HDAUState, and SMCGarnetGPU",
              statusCheck.hdauLoaded && statusCheck.hdauState == "ready" && statusCheck.smcLoaded)

        let rootArchive = root.appendingPathComponent("root-diag.tar.gz")
        _ = try DiagnosticsManager.exportSanitizedDiagnostics(toArchive: rootArchive, env: rootEnv, payloadURL: fix.payloadDir)
        let rootExtract = root.appendingPathComponent("root-extract")
        try fm.createDirectory(at: rootExtract, withIntermediateDirectories: true)
        _ = runSystemTar(["-xzf", rootArchive.path, "-C", rootExtract.path])

        let k15Pred = mock.calls.first(where: { $0.exe == "/usr/bin/log" && $0.args.contains("15m") })?.args.last ?? ""
        let b24Pred = mock.calls.first(where: { $0.exe == "/usr/bin/log" && $0.args.contains("24h") })?.args.last ?? ""
        let dmesgText = (try? String(contentsOf: rootExtract.appendingPathComponent("dmesg.txt"), encoding: .utf8)) ?? ""
        let actText = (try? String(contentsOf: rootExtract.appendingPathComponent("activation-state.txt"), encoding: .utf8)) ?? ""
        let accelDispText = (try? String(contentsOf: rootExtract.appendingPathComponent("ioreg-accel-display.txt"), encoding: .utf8)) ?? ""
        let summaryText = (try? String(contentsOf: rootExtract.appendingPathComponent("capture-summary.txt"), encoding: .utf8)) ?? ""
        let exportedPreflight = try JSONDecoder().decode(
            PreflightReport.self,
            from: try Data(contentsOf: rootExtract.appendingPathComponent("preflight.json"))
        )

        check("exportSanitizedDiagnostics filters sandbox.reporting, captures root dmesg, HDAU/Hold ioreg, BootKC activation paths, recovery.log summary, and inferred BootKC preflight",
              k15Pred.contains("subsystem != \"com.apple.sandbox.reporting\"")
              && b24Pred.contains("subsystem != \"com.apple.sandbox.reporting\"")
              && dmesgText.contains("Garnet: early boot msgbuf for /Users/<USER>/test")
              && !dmesgText.contains("/Users/alice")
              && actText.contains(GarnetPaths.firmwareDir)
              && actText.contains(GarnetPaths.firmwareManifestPath)
              && actText.contains(GarnetPaths.recoveryDaemonPath)
              && accelDispText.contains("GarnetHDAU")
              && accelDispText.contains("GarnetBootFramebufferHold")
              && summaryText.contains("artifact.recovery.log=absent_or_nonregular")
              && summaryText.contains("artifact.preflight.json=written(mode=bootkc)")
              && exportedPreflight.overallStatus == .sipSetupRequired
              && !exportedPreflight.canInstall)

        if geteuid() != 0 {
            let hiddenLog = rootEnv.url(forSystemPath: GarnetPaths.failedBootDriverLogPath)
            try fm.createDirectory(at: hiddenLog.deletingLastPathComponent(), withIntermediateDirectories: true)
            try Data("hang\n".utf8).write(to: hiddenLog)
            try fm.setAttributes([.posixPermissions: 0], ofItemAtPath: hiddenLog.path)
            let hiddenArchive = root.appendingPathComponent("hidden-diag.tar.gz")
            _ = try DiagnosticsManager.exportSanitizedDiagnostics(toArchive: hiddenArchive, env: rootEnv, payloadURL: fix.payloadDir)
            let hiddenExtract = root.appendingPathComponent("hidden-extract")
            try fm.createDirectory(at: hiddenExtract, withIntermediateDirectories: true)
            _ = runSystemTar(["-xzf", hiddenArchive.path, "-C", hiddenExtract.path])
            let hiddenSummary = (try? String(contentsOf: hiddenExtract.appendingPathComponent("capture-summary.txt"), encoding: .utf8)) ?? ""
            check("exportSanitizedDiagnostics tells a log it may not read from a missing one",
                  hiddenSummary.contains("artifact.driver-failed-boot.log=permission_denied"))
        }

        // Non-root export skips /sbin/dmesg and records skip line
        mock.calls.removeAll()
        let userArchive = root.appendingPathComponent("user-diag.tar.gz")
        _ = try DiagnosticsManager.exportSanitizedDiagnostics(toArchive: userArchive, env: kcEnv)
        let userExtract = root.appendingPathComponent("user-extract")
        try fm.createDirectory(at: userExtract, withIntermediateDirectories: true)
        _ = runSystemTar(["-xzf", userArchive.path, "-C", userExtract.path])
        let userSummary = (try? String(contentsOf: userExtract.appendingPathComponent("capture-summary.txt"), encoding: .utf8)) ?? ""
        check("exportSanitizedDiagnostics skips /sbin/dmesg when non-root",
              !mock.calls.contains(where: { $0.exe == "/sbin/dmesg" })
              && !fm.fileExists(atPath: userExtract.appendingPathComponent("dmesg.txt").path)
              && userSummary.contains("artifact.dmesg.txt=skipped(uid=501)"))
    }

    static func runInstallerAtomicityRollbackAndModeDetectionTests(tempRoot: URL) throws {
        let fm = FileManager.default
        let root = tempRoot.appendingPathComponent("installer-atomicity-and-mode")
        try fm.createDirectory(at: root, withIntermediateDirectories: true)

        func inodeOf(_ url: URL) -> UInt64? {
            (try? fm.attributesOfItem(atPath: url.path)[.systemFileNumber] as? NSNumber)?.uint64Value
        }

        let iopci = makeIOPCIMachO(uuid: PCIBarCompatCheck.verifiedIOPCIFamilyUUIDs[0].uuid) { body, rel in
            populateValidIOPCIFunc(bytes: &body, textRel: rel, entryHdrOff: 0x3712E)
        }
        let sysRoot = root.appendingPathComponent("sysroot")
        try fm.createDirectory(at: sysRoot, withIntermediateDirectories: true)
        let kcFix = try buildSyntheticKCsAndPayload(root: sysRoot, iopciData: iopci)
        let fpData = try Data(contentsOf: kcFix.payloadDir.appendingPathComponent("layout-fingerprint.json"))
        let fp = try JSONDecoder().decode(LayoutFingerprint.self, from: fpData)

        // Build v1 and v2 payloads with GarnetMetal.bundle, GarnetVADriver.bundle, and externalized firmware/.
        func markExternalFirmware(at payloadRoot: URL) throws {
            for rel in ["Garnet.kext/Contents/Info.plist", "optional/bootkc/Garnet.kext/Contents/Info.plist"] {
                let plistURL = payloadRoot.appendingPathComponent(rel)
                guard fm.fileExists(atPath: plistURL.path) else { continue }
                var plistObj = try PropertyListSerialization.propertyList(from: Data(contentsOf: plistURL), options: [], format: nil) as! [String: Any]
                plistObj["GarnetExternalFirmware"] = true
                try PropertyListSerialization.data(fromPropertyList: plistObj, format: .xml, options: 0).write(to: plistURL)
            }
        }

        let payloadV1 = root.appendingPathComponent("payload-v1")
        try makeCompleteReleasePayload(at: payloadV1, fingerprint: fp, includeVADriver: true, version: "0.2.6-b1")
        try markExternalFirmware(at: payloadV1)
        let fwV1Dir = payloadV1.appendingPathComponent("firmware")
        try fm.createDirectory(at: fwV1Dir, withIntermediateDirectories: true)
        let fwV1Blob = Data("v1-psp-firmware-blob".utf8)
        let fwV1Manifest = Data("11111111  psp_14_0_2_sos.bin\n".utf8)
        try fwV1Blob.write(to: fwV1Dir.appendingPathComponent("psp_14_0_2_sos.bin"))
        try fwV1Manifest.write(to: fwV1Dir.appendingPathComponent("manifest.sha256"))
        try regenerateSHA256SUMS(at: payloadV1)

        let payloadV2 = root.appendingPathComponent("payload-v2")
        try makeCompleteReleasePayload(at: payloadV2, fingerprint: fp, includeVADriver: true, version: "0.2.6-b2")
        try markExternalFirmware(at: payloadV2)
        let fwV2Dir = payloadV2.appendingPathComponent("firmware")
        try fm.createDirectory(at: fwV2Dir, withIntermediateDirectories: true)
        let fwV2Blob = Data("v2-psp-firmware-blob".utf8)
        let fwV2Manifest = Data("22222222  psp_14_0_2_sos.bin\n".utf8)
        try fwV2Blob.write(to: fwV2Dir.appendingPathComponent("psp_14_0_2_sos.bin"))
        try fwV2Manifest.write(to: fwV2Dir.appendingPathComponent("manifest.sha256"))
        try regenerateSHA256SUMS(at: payloadV2)

        let mock = MockCommandRunner()
        mock.optionsIoreg = "\"csr-active-config\" = <03000000>\n\"boot-args\" = \"-v\""
        mock.csrutilStatus = "System Integrity Protection status: unknown (Custom Configuration).\n\tKext Signing: disabled\n\tFilesystem Protections: disabled"
        mock.csrutilAuthRootStatus = "Authenticated Root status: enabled\n"
        let env = HostEnvironment(
            sysRoot: sysRoot,
            bootKCPath: "/kcs/BootKernelExtensions.kc",
            systemKCPath: "/kcs/SystemKernelExtensions.kc",
            runner: mock,
            effectiveUID: 501
        )

        // Seed a working v1 BootKC Data-volume installation + an unrelated preexisting AuxKC (no /L/E/Garnet*.kext).
        _ = try SystemDiskInstaller.install(
            payloadURL: payloadV1,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true, installMode: .bootkc),
            env: env
        )
        let metalBundleURL = sysRoot.appendingPathComponent("Library/GPUBundles/GarnetMetal.bundle")
        let metalSentinelURL = metalBundleURL.appendingPathComponent("v1-sentinel.txt")
        let metalSentinelBytes = Data("garnet-metal-v1-intact\n".utf8)
        try metalSentinelBytes.write(to: metalSentinelURL)

        let vaBundleURL = sysRoot.appendingPathComponent("Library/GPUBundles/GarnetVADriver.bundle")
        let vaSentinelURL = vaBundleURL.appendingPathComponent("v1-va-sentinel.txt")
        let vaSentinelBytes = Data("garnet-va-v1-intact\n".utf8)
        try vaSentinelBytes.write(to: vaSentinelURL)

        let fwManifestURL = sysRoot.appendingPathComponent("Library/Application Support/Garnet/firmware/manifest.sha256")
        let auxKCURL = sysRoot.appendingPathComponent("Library/KernelCollections/AuxiliaryKernelExtensions.kc")
        try fm.createDirectory(at: auxKCURL.deletingLastPathComponent(), withIntermediateDirectories: true)
        let auxKCBytes = Data("preexisting-foreign-only-auxkc\n".utf8)
        try auxKCBytes.write(to: auxKCURL)

        let garnetKextURL = sysRoot.appendingPathComponent("Library/Extensions/Garnet.kext")
        let accelKextURL = sysRoot.appendingPathComponent("Library/Extensions/GarnetAccel.kext")

        // 1a. AuxKC kmutil create failure when /L/E/Garnet*.kext were ABSENT prior:
        //     shared Data-volume assets & AuxKC must NEVER be unlinked or replaced (identical inodes + bytes),
        //     and newly staged /L/E/Garnet*.kext must be removed on rollback.
        let metalInodeBefore = inodeOf(metalBundleURL)
        let metalSentinelInodeBefore = inodeOf(metalSentinelURL)
        let vaInodeBefore = inodeOf(vaBundleURL)
        let fwManifestInodeBefore = inodeOf(fwManifestURL)
        let auxKCInodeBefore = inodeOf(auxKCURL)

        mock.failKmutilCreate = true
        var threwKmutilAbsent = false
        do {
            _ = try SystemDiskInstaller.install(
                payloadURL: payloadV2,
                options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true, installMode: .auxkc),
                env: env
            )
        } catch SystemInstallError.kmutilFailed {
            threwKmutilAbsent = true
        }
        mock.failKmutilCreate = false

        check("AuxKC kmutil create failure never touches GarnetMetal.bundle, GarnetVADriver.bundle, firmware, or AuxKC and removes newly staged kexts",
              threwKmutilAbsent
              && metalInodeBefore != nil && inodeOf(metalBundleURL) == metalInodeBefore
              && metalSentinelInodeBefore != nil && inodeOf(metalSentinelURL) == metalSentinelInodeBefore
              && (try? Data(contentsOf: metalSentinelURL)) == metalSentinelBytes
              && vaInodeBefore != nil && inodeOf(vaBundleURL) == vaInodeBefore
              && (try? Data(contentsOf: vaSentinelURL)) == vaSentinelBytes
              && fwManifestInodeBefore != nil && inodeOf(fwManifestURL) == fwManifestInodeBefore
              && (try? Data(contentsOf: fwManifestURL)) == fwV1Manifest
              && auxKCInodeBefore != nil && inodeOf(auxKCURL) == auxKCInodeBefore
              && (try? Data(contentsOf: auxKCURL)) == auxKCBytes
              && !fm.fileExists(atPath: garnetKextURL.path)
              && !fm.fileExists(atPath: accelKextURL.path))

        // 1b. AuxKC kmutil create failure when /L/E/Garnet*.kext WERE present prior:
        //     pre-existing kexts must be restored intact while Data-volume assets & AuxKC stay untouched.
        try fm.createDirectory(at: garnetKextURL.appendingPathComponent("Contents"), withIntermediateDirectories: true)
        try fm.createDirectory(at: accelKextURL.appendingPathComponent("Contents"), withIntermediateDirectories: true)
        let oldGarnetMarker = Data("old-garnet-kext-v1".utf8)
        let oldAccelMarker = Data("old-accel-kext-v1".utf8)
        try oldGarnetMarker.write(to: garnetKextURL.appendingPathComponent("Contents/v1.marker"))
        try oldAccelMarker.write(to: accelKextURL.appendingPathComponent("Contents/v1.marker"))

        mock.failKmutilCreate = true
        var threwKmutilPresent = false
        do {
            _ = try SystemDiskInstaller.install(
                payloadURL: payloadV2,
                options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true, installMode: .auxkc),
                env: env
            )
        } catch SystemInstallError.kmutilFailed {
            threwKmutilPresent = true
        }
        mock.failKmutilCreate = false

        check("AuxKC kmutil create failure restores pre-existing /L/E/Garnet*.kext while leaving Data-volume assets & AuxKC untouched",
              threwKmutilPresent
              && (try? Data(contentsOf: garnetKextURL.appendingPathComponent("Contents/v1.marker"))) == oldGarnetMarker
              && (try? Data(contentsOf: accelKextURL.appendingPathComponent("Contents/v1.marker"))) == oldAccelMarker
              && inodeOf(metalBundleURL) == metalInodeBefore
              && inodeOf(vaBundleURL) == vaInodeBefore
              && inodeOf(fwManifestURL) == fwManifestInodeBefore
              && inodeOf(auxKCURL) == auxKCInodeBefore)

        // 2a. Failure AFTER Data-volume mutation begins (injected chmod failure on GarnetMetal.bundle):
        //     pre-existing GarnetMetal.bundle, GarnetVADriver.bundle, firmware/manifest.sha256, and kexts are
        //     atomically restored intact (never left missing!), while untouched AuxKC retains its exact inode.
        mock.failChmodPathSuffix = "/Library/GPUBundles/GarnetMetal.bundle"
        var threwPostDataMutationAux = false
        do {
            _ = try SystemDiskInstaller.install(
                payloadURL: payloadV2,
                options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true, installMode: .auxkc),
                env: env
            )
        } catch SystemInstallError.transactionFailed {
            threwPostDataMutationAux = true
        }
        mock.failChmodPathSuffix = nil

        check("Post-Data-volume mutation failure atomically restores GarnetMetal.bundle, GarnetVADriver.bundle, firmware, and kexts without unlinking AuxKC",
              threwPostDataMutationAux
              && fm.fileExists(atPath: metalSentinelURL.path)
              && (try? Data(contentsOf: metalSentinelURL)) == metalSentinelBytes
              && fm.fileExists(atPath: vaSentinelURL.path)
              && (try? Data(contentsOf: vaSentinelURL)) == vaSentinelBytes
              && fm.fileExists(atPath: fwManifestURL.path)
              && (try? Data(contentsOf: fwManifestURL)) == fwV1Manifest
              && (try? Data(contentsOf: garnetKextURL.appendingPathComponent("Contents/v1.marker"))) == oldGarnetMarker
              && (try? Data(contentsOf: accelKextURL.appendingPathComponent("Contents/v1.marker"))) == oldAccelMarker
              && inodeOf(auxKCURL) == auxKCInodeBefore
              && (try? Data(contentsOf: auxKCURL)) == auxKCBytes)

        // 2b. BootKC mode failure AFTER Data-volume mutation begins also restores GarnetMetal.bundle & firmware intact.
        mock.failChmodPathSuffix = "/Library/GPUBundles/GarnetMetal.bundle"
        var threwPostDataMutationBootKC = false
        do {
            _ = try SystemDiskInstaller.install(
                payloadURL: payloadV2,
                options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true, installMode: .bootkc),
                env: env
            )
        } catch SystemInstallError.transactionFailed {
            threwPostDataMutationBootKC = true
        }
        mock.failChmodPathSuffix = nil

        check("BootKC post-Data-volume failure atomically restores GarnetMetal.bundle and firmware/manifest.sha256",
              threwPostDataMutationBootKC
              && (try? Data(contentsOf: metalSentinelURL)) == metalSentinelBytes
              && (try? Data(contentsOf: fwManifestURL)) == fwV1Manifest)

        // 3. Pure & sandbox BootKC mode detection, CLI override semantics, and preflight cross-mode warning.
        check("HostEnvironment.parseBootKCLateBindArmed handles armed/Yes/true vs disabled/diagnostic-ok/absent",
              HostEnvironment.parseBootKCLateBindArmed(fromDriverIoreg: "\"Garnet,BootKCLateBind\" = \"armed\"\n")
              && HostEnvironment.parseBootKCLateBindArmed(fromDriverIoreg: "\"Garnet,BootKCLateBind\" = Yes\n")
              && HostEnvironment.parseBootKCLateBindArmed(fromDriverIoreg: "\"Garnet,BootKCLateBind\" = true\n")
              && !HostEnvironment.parseBootKCLateBindArmed(fromDriverIoreg: "\"Garnet,BootKCLateBind\" = \"disabled\"\n")
              && !HostEnvironment.parseBootKCLateBindArmed(fromDriverIoreg: "\"Garnet,BootKCLateBind\" = \"diagnostic-ok\"\n")
              && !HostEnvironment.parseBootKCLateBindArmed(fromDriverIoreg: "\"Garnet,BootState\" = \"ARMED\"\n"))

        check("Pure SystemDiskInstaller.detectInstalledMode covers armed IORegistry, firmware marker, /L/E kexts, and AuxKC",
              SystemDiskInstaller.detectInstalledMode(bootKCLateBindArmed: true, hasLEGarnetKext: true, hasLEAccelKext: true, hasExternalFirmwareManifest: false, hasGarnetInAuxKC: true) == .bootkc
              && SystemDiskInstaller.detectInstalledMode(bootKCLateBindArmed: false, hasLEGarnetKext: false, hasLEAccelKext: false, hasExternalFirmwareManifest: true, hasGarnetInAuxKC: false) == .bootkc
              && SystemDiskInstaller.detectInstalledMode(bootKCLateBindArmed: false, hasLEGarnetKext: true, hasLEAccelKext: false, hasExternalFirmwareManifest: true, hasGarnetInAuxKC: false) == .auxkc
              && SystemDiskInstaller.detectInstalledMode(bootKCLateBindArmed: false, hasLEGarnetKext: false, hasLEAccelKext: true, hasExternalFirmwareManifest: true, hasGarnetInAuxKC: false) == .auxkc
              && SystemDiskInstaller.detectInstalledMode(bootKCLateBindArmed: false, hasLEGarnetKext: false, hasLEAccelKext: false, hasExternalFirmwareManifest: true, hasGarnetInAuxKC: true) == .auxkc
              && SystemDiskInstaller.detectInstalledMode(bootKCLateBindArmed: false, hasLEGarnetKext: false, hasLEAccelKext: false, hasExternalFirmwareManifest: false, hasGarnetInAuxKC: false) == .auxkc)

        // Sandbox detection: armed BootKCLateBind wins even while /L/E/Garnet.kext exists
        let savedDriverIoreg = mock.garnetDriverIoreg
        mock.garnetDriverIoreg = "\"Garnet,BootState\" = \"ARMED\"\n\"Garnet,BootKCLateBind\" = \"armed\""
        let cliAutoBootKC = SystemDiskInstaller.resolveCLIInstallMode(explicitModeArg: nil, env: env)
        let cliExplicitAux = SystemDiskInstaller.resolveCLIInstallMode(explicitModeArg: "auxkc", env: env)
        let cliExplicitBoot = SystemDiskInstaller.resolveCLIInstallMode(explicitModeArg: "bootkc", env: env)
        let cliInvalidMode = SystemDiskInstaller.resolveCLIInstallMode(explicitModeArg: "bogus", env: env)
        check("Sandbox detectInstalledMode & resolveCLIInstallMode detect armed BootKC while honoring explicit --mode overrides",
              SystemDiskInstaller.detectInstalledMode(env: env) == .bootkc
              && cliAutoBootKC?.mode == .bootkc && cliAutoBootKC?.autoDetected == true
              && cliExplicitAux?.mode == .auxkc && cliExplicitAux?.autoDetected == false
              && cliExplicitBoot?.mode == .bootkc && cliExplicitBoot?.autoDetected == false
              && cliInvalidMode == nil)

        // Preflight cross-mode guard blocks when installMode=.auxkc while live BootKCLateBind="armed"
        let crossModeAuxPF = PreflightChecker.run(env: env, payloadURL: payloadV2, installMode: .auxkc)
        let crossModeItem = crossModeAuxPF.checks.first(where: { $0.name == "Install Mode" })
        let matchedBootKCPF = PreflightChecker.run(env: env, payloadURL: payloadV2, installMode: .bootkc)
        check("PreflightChecker blocks AuxKC install on a live BootKC host to prevent double-loading and stays quiet in BootKC mode",
              crossModeAuxPF.overallStatus == .blocked
              && !crossModeAuxPF.canInstall
              && crossModeItem?.level == "ERROR"
              && crossModeItem?.passed == false
              && (crossModeItem?.detail.contains("BootKC") ?? false)
              && (crossModeItem?.detail.contains("--mode bootkc") ?? false)
              && !(crossModeItem?.detail.contains("`") ?? true)
              && !matchedBootKCPF.checks.contains(where: { $0.name == "Install Mode" }))

        // Sandbox filesystem fallback detection (without live BootKCLateBind)
        mock.garnetDriverIoreg = savedDriverIoreg
        check("Sandbox detectInstalledMode returns .auxkc when /L/E/Garnet*.kext exist and BootKCLateBind is not armed",
              SystemDiskInstaller.detectInstalledMode(env: env) == .auxkc)

        try fm.removeItem(at: garnetKextURL)
        try fm.removeItem(at: accelKextURL)
        check("Sandbox detectInstalledMode returns .bootkc when /L/E/Garnet*.kext are absent, firmware/manifest.sha256 exists, and AuxKC has no Garnet kexts",
              SystemDiskInstaller.detectInstalledMode(env: env) == .bootkc)

        // If AuxKC DOES contain org.garnet.driver, filesystem fallback returns .auxkc
        let garnetInAuxXML = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><plist version=\"1.0\"><dict><key>_PrelinkInfoDictionary</key><array><dict><key>CFBundleIdentifier</key><string>org.garnet.driver</string><key>_PrelinkBundlePath</key><string>/Library/Extensions/Garnet.kext</string></dict></array></dict></plist>\n"
        try Data(garnetInAuxXML.utf8).write(to: auxKCURL)
        check("Sandbox detectInstalledMode returns .auxkc when AuxKC contains org.garnet.driver",
              SystemDiskInstaller.detectInstalledMode(env: env) == .auxkc)

        try fm.removeItem(at: auxKCURL)
        try fm.removeItem(at: fwManifestURL)
        let cliDefaultFresh = SystemDiskInstaller.resolveCLIInstallMode(explicitModeArg: nil, env: env)
        check("Sandbox detectInstalledMode defaults to .auxkc on a clean host without BootKC markers",
              SystemDiskInstaller.detectInstalledMode(env: env) == .auxkc
              && cliDefaultFresh?.mode == .auxkc && cliDefaultFresh?.autoDetected == false)
    }

    static func runProcessCommandRunnerTests() {
        // Writing >64 KiB to stderr before stdout deadlocks sequential pipe draining.
        let res = ProcessCommandRunner().run(
            "/bin/sh",
            ["-c", "dd if=/dev/zero bs=1024 count=128 2>/dev/null | LC_ALL=C tr '\\000' 'E' >&2; printf 'STDOUT_OK\\n'"]
        )
        check("ProcessCommandRunner drains >64 KiB stderr concurrently with stdout without deadlock",
              res.exitCode == 0 && !res.timedOut && res.stdout == "STDOUT_OK\n" && res.stderr.utf8.count == 131_072,
              detail: "exit=\(res.exitCode) stdoutBytes=\(res.stdout.utf8.count) stderrBytes=\(res.stderr.utf8.count)")

        // Bounded timeout terminates a stalled child instead of blocking indefinitely.
        let hangStart = Date()
        let hangRes = ProcessCommandRunner().run("/bin/sleep", ["30"], timeoutSeconds: 0.3)
        let hangElapsed = Date().timeIntervalSince(hangStart)
        check("ProcessCommandRunner kills stalled child on timeout and returns timedOut=true",
              hangRes.timedOut && hangRes.exitCode == 124 && hangElapsed < 4.0,
              detail: "timedOut=\(hangRes.timedOut) exit=\(hangRes.exitCode) elapsed=\(hangElapsed)")

        // Inherited stdout/stderr in a sleeping grandchild must not block bounded return.
        let gcStart = Date()
        let gcRes = ProcessCommandRunner().run(
            "/bin/sh",
            ["-c", "(sleep 10) & printf 'CHILD_OK\\n'"],
            timeoutSeconds: 3.0
        )
        let gcElapsed = Date().timeIntervalSince(gcStart)
        check("ProcessCommandRunner returns promptly when a grandchild holds stdout/stderr open",
              !gcRes.timedOut && gcRes.exitCode == 0 && gcRes.stdout.contains("CHILD_OK") && gcElapsed < 4.0,
              detail: "timedOut=\(gcRes.timedOut) exit=\(gcRes.exitCode) elapsed=\(gcElapsed)")

        // Bounded output cap limits buffered stdout cleanly without deadlocking the child.
        let capRes = ProcessCommandRunner().run(
            "/bin/sh",
            ["-c", "dd if=/dev/zero bs=1024 count=64 2>/dev/null | LC_ALL=C tr '\\000' 'X'"],
            timeoutSeconds: 5.0,
            maxOutputBytes: 4096
        )
        check("ProcessCommandRunner enforces maxOutputBytes cap without stalling child",
              !capRes.timedOut && capRes.exitCode == 0 && capRes.stdout.utf8.count == 4096,
              detail: "exit=\(capRes.exitCode) stdoutBytes=\(capRes.stdout.utf8.count)")

        // retainTail: true retains the newest tail bytes and drops early prefix without stalling the child.
        let tailSmallRes = ProcessCommandRunner().run(
            "/bin/sh",
            ["-c", "printf 'HEAD_SENTINEL\\n'; dd if=/dev/zero bs=1024 count=64 2>/dev/null | LC_ALL=C tr '\\000' 'A'; printf 'TAIL_SENTINEL\\n'"],
            timeoutSeconds: 5.0,
            maxOutputBytes: 4096,
            retainTail: true
        )
        check("ProcessCommandRunner retainTail: true retains tail sentinel and drops prefix (cap < read chunk)",
              !tailSmallRes.timedOut
              && tailSmallRes.exitCode == 0
              && tailSmallRes.stdout.utf8.count == 4096
              && tailSmallRes.stdout.hasSuffix("TAIL_SENTINEL\n")
              && !tailSmallRes.stdout.contains("HEAD_SENTINEL"),
              detail: "exit=\(tailSmallRes.exitCode) stdoutBytes=\(tailSmallRes.stdout.utf8.count)")

        // Exercise the 2x rolling compaction path (cap > 16 KiB read chunk, stream > 2 * cap).
        let tailCompactRes = ProcessCommandRunner().run(
            "/bin/sh",
            ["-c", "printf 'HEAD_COMPACT\\n'; dd if=/dev/zero bs=1024 count=64 2>/dev/null | LC_ALL=C tr '\\000' 'B'; printf 'TAIL_COMPACT\\n'"],
            timeoutSeconds: 5.0,
            maxOutputBytes: 20_000,
            retainTail: true
        )
        check("ProcessCommandRunner retainTail: true compacts rolling buffer cleanly and retains exact tail (cap > read chunk)",
              !tailCompactRes.timedOut
              && tailCompactRes.exitCode == 0
              && tailCompactRes.stdout.utf8.count == 20_000
              && tailCompactRes.stdout.hasSuffix("TAIL_COMPACT\n")
              && !tailCompactRes.stdout.contains("HEAD_COMPACT"),
              detail: "exit=\(tailCompactRes.exitCode) stdoutBytes=\(tailCompactRes.stdout.utf8.count)")
    }

    private final class TailRecordingRunner: CommandRunning, @unchecked Sendable {
        let base: MockCommandRunner
        var recorded: [(exe: String, args: [String], timeout: TimeInterval?, maxBytes: Int?, retainTail: Bool)] = []

        init(base: MockCommandRunner) {
            self.base = base
        }

        func run(_ executable: String, arguments: [String], environment: [String: String]?) -> CommandResult {
            recorded.append((executable, arguments, nil, nil, false))
            return base.run(executable, arguments: arguments, environment: environment)
        }

        func run(
            _ executable: String,
            arguments: [String],
            environment: [String: String]?,
            timeoutSeconds: TimeInterval?,
            maxOutputBytes: Int?
        ) -> CommandResult {
            recorded.append((executable, arguments, timeoutSeconds, maxOutputBytes, false))
            return base.run(
                executable,
                arguments: arguments,
                environment: environment,
                timeoutSeconds: timeoutSeconds,
                maxOutputBytes: maxOutputBytes
            )
        }

        func run(
            _ executable: String,
            arguments: [String],
            environment: [String: String]?,
            timeoutSeconds: TimeInterval?,
            maxOutputBytes: Int?,
            retainTail: Bool
        ) -> CommandResult {
            recorded.append((executable, arguments, timeoutSeconds, maxOutputBytes, retainTail))
            return base.run(
                executable,
                arguments: arguments,
                environment: environment,
                timeoutSeconds: timeoutSeconds,
                maxOutputBytes: maxOutputBytes
            )
        }
    }

    static func runDiagnosticsCaptureUpgradeTests(tempRoot: URL) throws {
        let fm = FileManager.default
        let root = tempRoot.appendingPathComponent("diag-capture-upgrade")
        try fm.createDirectory(at: root, withIntermediateDirectories: true)

        func hasBalancedParens(_ text: String) -> Bool {
            var depth = 0
            for ch in text {
                if ch == "(" {
                    depth += 1
                } else if ch == ")" {
                    depth -= 1
                    if depth < 0 { return false }
                }
            }
            return depth == 0
        }

        // 1. Validate upgraded log predicates: noise exclusions, expanded captures, balanced parens, no magic ints.
        let k15 = DiagnosticsManager.kernelLogs15mPredicate
        let u30 = DiagnosticsManager.unifiedLogs30mPredicate
        let b24 = DiagnosticsManager.bootHistory24hPredicate

        check("kernelLogs15mPredicate filters sandbox/amfi noise and captures display/watchdog/panic/PMRD",
              hasBalancedParens(k15)
              && k15.contains("process == \"kernel\"")
              && k15.contains("subsystem != \"com.apple.sandbox.reporting\"")
              && k15.contains("NOT (eventMessage CONTAINS \"unable to accelerate context\")")
              && k15.contains("IOAccel")
              && k15.contains("IOFramebuffer")
              && k15.contains("AGDC")
              && k15.contains("watchdog")
              && k15.contains("panic")
              && k15.contains("shutdownstall")
              && k15.contains("PMRD"))

        check("unifiedLogs30mPredicate excludes WindowServer HID/BackBoard/Multitouch/amfi spam and captures desktop/watchdog/crash signals",
              hasBalancedParens(u30)
              && u30.contains("subsystem != \"com.apple.Multitouch\"")
              && u30.contains("subsystem != \"com.apple.BackBoard\"")
              && u30.contains("subsystem != \"com.apple.iohid\"")
              && u30.contains("subsystem != \"com.apple.runningboard\"")
              && u30.contains("subsystem != \"com.apple.FuseBoard\"")
              && u30.contains("subsystem != \"com.apple.SkyLight.processes\"")
              && u30.contains("category == \"packages\"")
              && u30.contains("category == \"KeyboardEvent\"")
              && u30.contains("category == \"RemoteViewEvent\"")
              && u30.contains("Clearing datagram buffer")
              && u30.contains("NOT (eventMessage CONTAINS \"unable to accelerate context\")")
              && u30.contains("process == \"kernelmanagerd\"")
              && u30.contains("process == \"watchdogd\"")
              && u30.contains("category != \"service-monitoring-thread\"")
              && u30.contains("process == \"ReportCrash\"")
              && u30.contains("Saved crash report")
              && u30.contains("process == \"spindump\"")
              && u30.contains("process == \"Finder\"")
              && u30.contains("process == \"Dock\"")
              && u30.contains("process == \"WallpaperAerialsExtension\"")
              && u30.contains("process == \"loginwindow\"")
              && u30.contains("messageType == error")
              && u30.contains("messageType == fault")
              && !u30.contains("messageType >= 16")
              && u30.contains("subsystem == \"org.garnet.metal\"")
              && u30.contains("IOAccelerator")
              && u30.contains("IOAccelDisplayPipe")
              && u30.contains("IOAccelResource2")
              && u30.contains("IOAccelMemoryMap")
              && u30.contains("IOFramebuffer")
              && u30.contains("userspace_watchdog"))

        check("bootHistory24hPredicate filters amfi/BackBoard noise and adds watchdog/ReportCrash/panic/shutdownstall",
              hasBalancedParens(b24)
              && b24.contains("NOT (eventMessage CONTAINS \"unable to accelerate context\")")
              && b24.contains("subsystem != \"com.apple.BackBoard\"")
              && b24.contains("subsystem != \"com.apple.SkyLight.processes\"")
              && b24.contains("process == \"watchdogd\"")
              && b24.contains("category != \"service-monitoring-thread\"")
              && b24.contains("process == \"ReportCrash\"")
              && b24.contains("Saved crash report")
              && b24.contains("IOAccelDisplayPipe")
              && b24.contains("IOAccelResource2")
              && b24.contains("IOAccelMemoryMap")
              && b24.contains("watchdog")
              && b24.contains("panic")
              && b24.contains("shutdownstall")
              && b24.contains("process == \"amfid\"")
              && b24.contains("SecTrustCopyAppleTrustAnchors")
              && b24.contains("displaypipe")
              && b24.contains("signature"))

        // 2. Structured .ips JSON extraction (2-part crash, panicString, single-object faultingThread==0, symlink refusal).
        let sysReportsDir = root.appendingPathComponent("Library/Logs/DiagnosticReports")
        let userReportsDir = root.appendingPathComponent("Users/alice/Library/Logs/DiagnosticReports")
        try fm.createDirectory(at: sysReportsDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: userReportsDir, withIntermediateDirectories: true)

        let ipsHeaderObj: [String: Any] = [
            "app_name": "WindowServer",
            "bundleID": "com.apple.WindowServer",
            "bug_type": "309",
            "os_version": "macOS 26.7.3 (25G342)",
            "timestamp": "2026-12-17 11:20:00.00 +0800"
        ]
        var crashedFrames: [[String: Any]] = [
            ["imageIndex": 0, "symbol": "garnet_encode_present", "symbolLocation": 148, "imageOffset": 0x1a204],
            ["imageIndex": 1, "symbol": "WSDisplayPresent", "symbolLocation": 84, "imageOffset": 0x44120]
        ]
        for i in 2..<45 {
            crashedFrames.append(["imageIndex": 2, "symbol": "frame_\(i)", "symbolLocation": i * 4, "imageOffset": i * 16])
        }
        let mainFrames: [[String: Any]] = [
            ["imageIndex": 2, "symbol": "mach_msg2_trap", "symbolLocation": 8, "imageOffset": 0x10a8],
            ["imageIndex": 1, "symbol": "CGXRunOneServicesPass", "symbolLocation": 312, "imageOffset": 0x22010]
        ]
        let ipsBodyObj: [String: Any] = [
            "procName": "WindowServer",
            "pid": 182,
            "procPath": "/Users/alice/Debug/WindowServer",
            "captureTime": "2026-12-17 11:20:00.0000 +0800",
            "uptime": 1840,
            "osVersion": ["train": "macOS 26.7.3", "build": "25G342"],
            "exception": [
                "type": "EXC_BAD_ACCESS",
                "signal": "SIGSEGV",
                "subtype": "KERN_INVALID_ADDRESS at 0x18",
                "codes": "0x0000000000000001, 0x0000000000000018"
            ],
            "termination": [
                "namespace": "SIGNAL",
                "code": 11,
                "indicator": "Segmentation fault: 11",
                "byProc": "exc handler",
                "reasons": ["Segmentation fault: 11"]
            ],
            "asi": [
                "GarnetMetal": ["Unexpected command buffer fault for /Users/alice/app"]
            ],
            "faultingThread": 1,
            "threads": [
                ["name": "com.apple.main-thread", "frames": mainFrames],
                ["name": "com.apple.SkyLight.render", "triggered": true, "frames": crashedFrames]
            ],
            "usedImages": [
                ["name": "GarnetMetal", "path": "/Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/GarnetMetal"],
                ["name": "SkyLight", "path": "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/SkyLight"],
                ["name": "libunrelated.dylib", "path": "/usr/lib/system/libunrelated.dylib"],
                ["name": "libvulkan_radeon.dylib", "path": "/Users/alice/dev/radv/libvulkan_radeon.dylib"]
            ]
        ]
        var wsIpsData = try JSONSerialization.data(withJSONObject: ipsHeaderObj, options: [.sortedKeys])
        wsIpsData.append(0x0A)
        wsIpsData.append(try JSONSerialization.data(withJSONObject: ipsBodyObj, options: [.sortedKeys]))
        let wsIpsURL = sysReportsDir.appendingPathComponent("WindowServer-2026-12-17-112000.ips")
        try wsIpsData.write(to: wsIpsURL)

        let redactCtx = DiagnosticRedactionContext(homeDirectories: ["/Users/alice"], usernames: ["alice"], hostnames: ["lab-pro.local"])
        let wsDigest = DiagnosticsManager.extractDiagnosticReportDigest(
            at: wsIpsURL,
            name: wsIpsURL.lastPathComponent,
            redactionContext: redactCtx
        ) ?? ""
        check("extractDiagnosticReportDigest parses 2-part .ips JSON with faulting thread, main thread, graphics images, and redaction",
              wsDigest.contains("app=WindowServer")
              && wsDigest.contains("bundleID=com.apple.WindowServer")
              && wsDigest.contains("os=macOS 26.7.3 (25G342)")
              && wsDigest.contains("uptime=1840")
              && wsDigest.contains("procPath: /Users/<USER>/Debug/WindowServer")
              && wsDigest.contains("exception: type=EXC_BAD_ACCESS, signal=SIGSEGV")
              && wsDigest.contains("termination: namespace=SIGNAL, code=11")
              && wsDigest.contains("Unexpected command buffer fault for /Users/<USER>/app")
              && wsDigest.contains("faultingThread 1 (name=com.apple.SkyLight.render):")
              && wsDigest.contains("#0  GarnetMetal  garnet_encode_present + 148 (0x1a204)")
              && wsDigest.contains("#1  SkyLight  WSDisplayPresent + 84 (0x44120)")
              && wsDigest.contains("... (5 more frames)")
              && wsDigest.contains("thread 0 (main) (name=com.apple.main-thread):")
              && wsDigest.contains("CGXRunOneServicesPass + 312 (0x22010)")
              && wsDigest.contains("loaded graphics images (3):")
              && wsDigest.contains("GarnetMetal  /Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/GarnetMetal")
              && wsDigest.contains("libvulkan_radeon.dylib  /Users/<USER>/dev/radv/libvulkan_radeon.dylib")
              && !wsDigest.contains("libunrelated.dylib  /usr/lib/system/libunrelated.dylib")
              && !wsDigest.contains("alice"))

        // Panic .ips JSON with >40 lines of panicString
        var panicTextLines = ["panic(cpu 0 caller 0xffffff8000112233): Garnet watchdog timeout", "Anonymous UUID: AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE"]
        for i in 1...45 { panicTextLines.append("frame \(i): /Users/alice/kext") }
        let panicHeaderBytes = try JSONSerialization.data(withJSONObject: ["bug_type": "210", "os_version": "macOS 26.7.3 (25G342)"], options: [.sortedKeys])
        let panicBodyBytes = try JSONSerialization.data(withJSONObject: ["panicString": panicTextLines.joined(separator: "\n")], options: [.sortedKeys])
        var panicIpsData = Data(panicHeaderBytes)
        panicIpsData.append(0x0A)
        panicIpsData.append(panicBodyBytes)
        let panicIpsURL = sysReportsDir.appendingPathComponent("panic-full-2026-12-17-111900.ips")
        try panicIpsData.write(to: panicIpsURL)
        let panicDigest = DiagnosticsManager.extractDiagnosticReportDigest(
            at: panicIpsURL,
            name: panicIpsURL.lastPathComponent,
            redactionContext: redactCtx
        ) ?? ""
        check("extractDiagnosticReportDigest extracts bounded redacted panicString from panic-*.ips",
              panicDigest.contains("panicString:")
              && panicDigest.contains("Garnet watchdog timeout")
              && panicDigest.contains("Anonymous UUID: [REDACTED]")
              && panicDigest.contains("... (7 more panic lines)")
              && !panicDigest.contains("AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE")
              && !panicDigest.contains("alice"))

        // Single-JSON .ips with faultingThread == 0 does not duplicate thread 0 (main)
        let singleObj: [String: Any] = [
            "procName": "Finder",
            "faultingThread": 0,
            "threads": [["frames": [["imageIndex": 0, "symbol": "finder_draw", "symbolLocation": 12, "imageOffset": 0x100]]]],
            "usedImages": [["name": "Finder", "path": "/System/Library/CoreServices/Finder.app/Contents/MacOS/Finder"]]
        ]
        let finderIpsURL = sysReportsDir.appendingPathComponent("Finder-2026-12-17-111800.ips")
        try JSONSerialization.data(withJSONObject: singleObj).write(to: finderIpsURL)
        let finderDigest = DiagnosticsManager.extractDiagnosticReportDigest(
            at: finderIpsURL,
            name: finderIpsURL.lastPathComponent,
            redactionContext: redactCtx
        ) ?? ""
        check("extractDiagnosticReportDigest parses single-object .ips and does not duplicate thread 0 when faultingThread == 0",
              finderDigest.contains("faultingThread 0:")
              && finderDigest.contains("finder_draw + 12 (0x100)")
              && !finderDigest.contains("thread 0 (main)"))

        // Symlinked .ips refused via O_NOFOLLOW
        let symIpsURL = sysReportsDir.appendingPathComponent("Dock-symlink.ips")
        try fm.createSymbolicLink(at: symIpsURL, withDestinationURL: finderIpsURL)
        check("extractDiagnosticReportDigest refuses symlinked report file via O_NOFOLLOW",
              DiagnosticsManager.extractDiagnosticReportDigest(at: symIpsURL, name: symIpsURL.lastPathComponent, redactionContext: redactCtx) == nil)

        // 3. Plain-text .hang and .crash reports preserve header + deep key marker excerpts beyond line 80.
        var hangLines = [
            "Event:            hang",
            "Duration:         12.50s",
            "Action taken:     none",
            "Path:             /Users/alice/Apps/Dock"
        ]
        for i in 1...95 { hangLines.append("metadata line \(i)") }
        hangLines.append("Heaviest stack for the main thread of the target process:")
        hangLines.append("  1000  garnet_present + 42 (/Users/alice/libGarnet.dylib)")
        hangLines.append("  1000  CFRunLoopRunSpecific + 100")
        let dockHangURL = sysReportsDir.appendingPathComponent("Dock_2026-12-17-111700.hang")
        try hangLines.joined(separator: "\n").write(to: dockHangURL, atomically: true, encoding: .utf8)

        var crashLines = ["Process: WallpaperAerialsExtension [510]", "Crashed Thread: 3"]
        for i in 1...95 { crashLines.append("thread0 frame \(i)") }
        crashLines.append("Thread 3 Crashed:: Dispatch queue: com.apple.metal")
        crashLines.append("0   GarnetMetal   0x1234 garnet_submit + 64")
        let wallpaperCrashURL = sysReportsDir.appendingPathComponent("WallpaperAerialsExtension-2026-12-17-111600.crash")
        try crashLines.joined(separator: "\n").write(to: wallpaperCrashURL, atomically: true, encoding: .utf8)

        let anySpinURL = sysReportsDir.appendingPathComponent("CustomApp_2026-12-17-111500.spin")
        try "Event: spin\nDuration: 5.0s\n".write(to: anySpinURL, atomically: true, encoding: .utf8)
        let unrelatedSafariURL = sysReportsDir.appendingPathComponent("Safari-2026-12-17-112100.ips")
        try "unrelated safari\n".write(to: unrelatedSafariURL, atomically: true, encoding: .utf8)

        let userHangURL = userReportsDir.appendingPathComponent("UserApp_2026-12-17-111900.hang")
        let userSpinURL = userReportsDir.appendingPathComponent("UserApp_2026-12-17-111800.spin")
        let userDiagURL = userReportsDir.appendingPathComponent("SystemStats-2026-12-17.diag")
        try "Event: user hang\n".write(to: userHangURL, atomically: true, encoding: .utf8)
        try "Event: user spin\n".write(to: userSpinURL, atomically: true, encoding: .utf8)
        try "excluded diag\n".write(to: userDiagURL, atomically: true, encoding: .utf8)

        let baseMock = MockCommandRunner()
        let recRunner = TailRecordingRunner(base: baseMock)
        let diagEnv = HostEnvironment(
            sysRoot: root,
            runner: recRunner,
            effectiveUID: 0,
            userHomeDirectories: ["/Users/alice"]
        )
        let summary = DiagnosticsManager.collectDiagnosticReportsSummary(
            env: diagEnv,
            now: Date(),
            redactionContext: redactCtx
        )
        check("collectDiagnosticReportsSummary matches Finder/Dock/Wallpaper/*.hang/*.spin, excludes Safari.ips & user *.diag, and preserves deep stacks",
              summary.contains("Finder-2026-12-17-111800.ips")
              && summary.contains("Dock_2026-12-17-111700.hang")
              && summary.contains("WallpaperAerialsExtension-2026-12-17-111600.crash")
              && summary.contains("CustomApp_2026-12-17-111500.spin")
              && !summary.contains("Safari-2026-12-17-112100.ips")
              && summary.contains("UserApp_2026-12-17-111900.hang")
              && summary.contains("UserApp_2026-12-17-111800.spin")
              && !summary.contains("SystemStats-2026-12-17.diag")
              && summary.contains("Event:            hang")
              && summary.contains("Heaviest stack for the main thread of the target process:")
              && summary.contains("garnet_present + 42 (/Users/<USER>/libGarnet.dylib)")
              && summary.contains("Thread 3 Crashed:: Dispatch queue: com.apple.metal")
              && summary.contains("garnet_submit + 64")
              && !summary.contains("alice"))

        // 4. End-to-end exportSanitizedDiagnostics wires retainTail=true, 4 MiB unified cap, and power-sleep.txt.
        baseMock.pmsetAssertionsStdout = "Assertion status system-wide:\n   PreventUserIdleDisplaySleep 1 (/Users/alice/app)\n"
        baseMock.pmsetCustomStdout = "AC Power:\n displaysleep 15\n"
        baseMock.pmsetLogStdout = "EARLY_PMSET_SENTINEL\n"
            + String(repeating: "P", count: 160_000)
            + "\nLATE_PMSET_SENTINEL /Users/alice/wake\n"
        baseMock.logUnified30mStdout = "EARLY_UNIFIED_SENTINEL\n"
            + String(repeating: "U", count: 4_300_000)
            + "\nLATE_UNIFIED_SENTINEL\n"
        recRunner.recorded.removeAll()

        let archiveURL = root.appendingPathComponent("upgrade-diag.tar.gz")
        _ = try DiagnosticsManager.exportSanitizedDiagnostics(toArchive: archiveURL, env: diagEnv)
        let extractDir = root.appendingPathComponent("upgrade-extract")
        try fm.createDirectory(at: extractDir, withIntermediateDirectories: true)
        let untarRes = runSystemTar(["-xzf", archiveURL.path, "-C", extractDir.path])

        let powerText = (try? String(contentsOf: extractDir.appendingPathComponent("power-sleep.txt"), encoding: .utf8)) ?? ""
        let unifiedText = (try? String(contentsOf: extractDir.appendingPathComponent("unified-logs-30m.txt"), encoding: .utf8)) ?? ""

        let dmesgRec = recRunner.recorded.first(where: { $0.exe == "/sbin/dmesg" })
        let k15Rec = recRunner.recorded.first(where: { $0.exe == "/usr/bin/log" && $0.args.contains("15m") })
        let u30Rec = recRunner.recorded.first(where: { $0.exe == "/usr/bin/log" && $0.args.contains("30m") })
        let b24Rec = recRunner.recorded.first(where: { $0.exe == "/usr/bin/log" && $0.args.contains("24h") })
        let pmsetLogRec = recRunner.recorded.first(where: { $0.exe == "/usr/bin/pmset" && $0.args == ["-g", "log"] })

        check("exportSanitizedDiagnostics wires retainTail=true, upgraded log caps, and redacted tail-capped power-sleep.txt",
              untarRes.exitCode == 0
              && dmesgRec?.retainTail == true && dmesgRec?.maxBytes == 2 * 1024 * 1024
              && k15Rec?.retainTail == true && k15Rec?.maxBytes == 4 * 1024 * 1024
              && u30Rec?.retainTail == true && u30Rec?.maxBytes == 12 * 1024 * 1024
              && u30Rec?.args.last == DiagnosticsManager.unifiedLogs30mPredicate
              && (u30Rec?.args.contains("--info") ?? false)
              && b24Rec?.retainTail == true && b24Rec?.maxBytes == 8 * 1024 * 1024
              && pmsetLogRec?.retainTail == true && pmsetLogRec?.maxBytes == 512 * 1024
              && powerText.contains("=== pmset -g assertions (exit=0) ===")
              && powerText.contains("PreventUserIdleDisplaySleep 1 (/Users/<USER>/app)")
              && powerText.contains("=== pmset -g custom (exit=0) ===")
              && powerText.contains("displaysleep 15")
              && powerText.contains("=== pmset -g log (exit=0) ===")
              && powerText.contains("[truncated to last 131072 bytes]")
              && powerText.contains("LATE_PMSET_SENTINEL /Users/<USER>/wake")
              && !powerText.contains("EARLY_PMSET_SENTINEL")
              && !powerText.contains("alice")
              && unifiedText.hasPrefix("[truncated to last 4194304 bytes]\n")
              && unifiedText.contains("LATE_UNIFIED_SENTINEL")
              && !unifiedText.contains("EARLY_UNIFIED_SENTINEL"))

        // 5. Total export size budget defaults to 200 MiB and trims oversized logs tail-first while preserving core files.
        check("DiagnosticsManager.maxExportArchiveBytes defaults to 200 MiB",
              DiagnosticsManager.maxExportArchiveBytes == 200 * 1024 * 1024)

        let defaultSummary = (try? String(contentsOf: extractDir.appendingPathComponent("capture-summary.txt"), encoding: .utf8)) ?? ""
        check("exportSanitizedDiagnostics records 200 MiB budget metadata when under limit",
              defaultSummary.contains("budget.max_bytes=209715200")
              && defaultSummary.contains("budget.enforced=false")
              && defaultSummary.contains("budget.staged_bytes="))

        let tightLimit = 32 * 1024
        let cappedArchiveURL = root.appendingPathComponent("capped-diag.tar.gz")
        baseMock.logUnified30mStdout = "OLD_UNIFIED_BUDGET_SENTINEL\n"
            + String(repeating: "X", count: 80_000)
            + "\nNEWEST_UNIFIED_BUDGET_SENTINEL\n"
        baseMock.logBootHistory24hStdout = "OLD_BOOT24_BUDGET_SENTINEL\n"
            + String(repeating: "B", count: 40_000)
            + "\nNEWEST_BOOT24_BUDGET_SENTINEL\n"
        _ = try DiagnosticsManager.exportSanitizedDiagnostics(
            toArchive: cappedArchiveURL,
            env: diagEnv,
            maxArchiveBytes: tightLimit
        )
        let cappedArchiveSize = ((try? fm.attributesOfItem(atPath: cappedArchiveURL.path)[.size]) as? NSNumber)?.intValue ?? -1
        let cappedExtract = root.appendingPathComponent("capped-extract")
        try fm.createDirectory(at: cappedExtract, withIntermediateDirectories: true)
        let cappedUntar = runSystemTar(["-xzf", cappedArchiveURL.path, "-C", cappedExtract.path])
        let cappedSummary = (try? String(contentsOf: cappedExtract.appendingPathComponent("capture-summary.txt"), encoding: .utf8)) ?? ""
        let cappedUnified = (try? String(contentsOf: cappedExtract.appendingPathComponent("unified-logs-30m.txt"), encoding: .utf8)) ?? ""
        let cappedBoot24 = (try? String(contentsOf: cappedExtract.appendingPathComponent("boot-history-24h.txt"), encoding: .utf8)) ?? ""
        let cappedStatus = (try? String(contentsOf: cappedExtract.appendingPathComponent("status.json"), encoding: .utf8)) ?? ""
        let extractedNames = (try? fm.contentsOfDirectory(atPath: cappedExtract.path)) ?? []
        let extractedTotalBytes = extractedNames.reduce(0) { acc, name in
            let p = cappedExtract.appendingPathComponent(name).path
            let sz = ((try? fm.attributesOfItem(atPath: p)[.size]) as? NSNumber)?.intValue ?? 0
            return acc + sz
        }

        check("exportSanitizedDiagnostics enforces total size cap, preserves newest log tails & core status.json",
              cappedUntar.exitCode == 0
              && cappedArchiveSize > 0
              && cappedArchiveSize <= tightLimit
              && extractedTotalBytes <= tightLimit
              && cappedSummary.contains("budget.max_bytes=\(tightLimit)")
              && cappedSummary.contains("budget.enforced=true")
              && cappedSummary.contains("budget.trimmed_files=")
              && cappedSummary.contains("unified-logs-30m.txt")
              && cappedUnified.contains("NEWEST_UNIFIED_BUDGET_SENTINEL")
              && !cappedUnified.contains("OLD_UNIFIED_BUDGET_SENTINEL")
              && cappedBoot24.contains("NEWEST_BOOT24_BUDGET_SENTINEL")
              && !cappedBoot24.contains("OLD_BOOT24_BUDGET_SENTINEL")
              && cappedStatus.contains("\"driverLoaded\""))

        var rejectedZeroLimit = false
        do {
            _ = try DiagnosticsManager.exportSanitizedDiagnostics(
                toArchive: root.appendingPathComponent("invalid-cap.tar.gz"),
                env: diagEnv,
                maxArchiveBytes: 0
            )
        } catch {
            rejectedZeroLimit = true
        }
        check("exportSanitizedDiagnostics fails closed on non-positive maxArchiveBytes", rejectedZeroLimit)
    }

    static func runDiagnosticsTimeoutTests(tempRoot: URL) throws {
        let fm = FileManager.default
        let root = tempRoot.appendingPathComponent("diag-timeout-root")
        try fm.createDirectory(at: root, withIntermediateDirectories: true)

        let mock = MockCommandRunner()
        mock.timeoutPredicate = { exe, args in
            (exe == "/usr/bin/log" && args.contains("24h")) || exe == "/usr/sbin/system_profiler"
        }
        let env = HostEnvironment(sysRoot: root, runner: mock, effectiveUID: 501)

        let archiveURL = root.appendingPathComponent("diag-timeout.tar.gz")
        _ = try DiagnosticsManager.exportSanitizedDiagnostics(toArchive: archiveURL, env: env)

        let extractDir = root.appendingPathComponent("diag-timeout-extract")
        try fm.createDirectory(at: extractDir, withIntermediateDirectories: true)
        let untarRes = runSystemTar(["-xzf", archiveURL.path, "-C", extractDir.path])

        let summaryText = (try? String(contentsOf: extractDir.appendingPathComponent("capture-summary.txt"), encoding: .utf8)) ?? ""
        let boot24Text = (try? String(contentsOf: extractDir.appendingPathComponent("boot-history-24h.txt"), encoding: .utf8)) ?? ""
        let displaysText = (try? String(contentsOf: extractDir.appendingPathComponent("displays.txt"), encoding: .utf8)) ?? ""
        let allTimed = !mock.calls.isEmpty
            && mock.recordedTimeouts.count == mock.calls.count
            && mock.recordedTimeouts.allSatisfy {
                if let t = $0.timeout { return t > 0 }
                return false
            }

        check("exportSanitizedDiagnostics bounds all child commands and records timeouts without aborting export",
              untarRes.exitCode == 0
              && allTimed
              && summaryText.contains("timeout.log-show-24h=timed_out(25s)")
              && summaryText.contains("timeout.system_profiler-displays=timed_out(20s)")
              && summaryText.contains("timeouts.count=2")
              && boot24Text.contains("timed_out=true")
              && displaysText.contains("timed_out=true"))
    }

    static func makeMinimalMachOWithUUID(_ uuidBytes: [UInt8]) -> Data {
        precondition(uuidBytes.count == 16)
        var data = Data()
        func appendLE32(_ v: UInt32) {
            data.append(UInt8(v & 0xFF))
            data.append(UInt8((v >> 8) & 0xFF))
            data.append(UInt8((v >> 16) & 0xFF))
            data.append(UInt8((v >> 24) & 0xFF))
        }
        appendLE32(0xFEEDFACF) // MH_MAGIC_64
        appendLE32(0x01000007) // CPU_TYPE_X86_64
        appendLE32(3)          // CPU_SUBTYPE_X86_64_ALL
        appendLE32(11)         // MH_KEXT_BUNDLE
        appendLE32(1)          // ncmds
        appendLE32(24)         // sizeofcmds
        appendLE32(0)          // flags
        appendLE32(0)          // reserved
        appendLE32(0x1B)       // LC_UUID
        appendLE32(24)         // cmdsize
        data.append(contentsOf: uuidBytes)
        return data
    }

    static func runBootKCUpgradeGuardTests(tempRoot: URL) throws {
        let fm = FileManager.default
        let root = tempRoot.appendingPathComponent("bootkc-upgrade-guards")
        try fm.createDirectory(at: root, withIntermediateDirectories: true)

        let staleUUIDBytes: [UInt8] = [0x59, 0x6D, 0x56, 0xA4, 0x5D, 0xE5, 0x32, 0xAF, 0x8A, 0x6B, 0x8D, 0xB2, 0x1E, 0xCE, 0xD2, 0xD4]
        let staleUUID = "596D56A4-5DE5-32AF-8A6B-8DB21ECED2D4"
        let currentUUIDBytes: [UInt8] = [0x6B, 0x7E, 0x34, 0x06, 0x0A, 0x7C, 0x35, 0x2D, 0xAE, 0x57, 0xC2, 0x0E, 0xD2, 0x1C, 0x1E, 0x0B]
        let currentUUID = "6B7E3406-0A7C-352D-AE57-C20ED21C1E0B"
        let hdauUUIDBytes: [UInt8] = [0x98, 0x62, 0xFF, 0x22, 0xE6, 0x56, 0x38, 0x8F, 0x8F, 0x2D, 0x2E, 0xF4, 0x20, 0x6A, 0x20, 0x14]
        let accelUUIDBytes: [UInt8] = [0xF5, 0x78, 0xD4, 0xE0, 0x37, 0x2A, 0x39, 0x39, 0xA6, 0x0E, 0xCE, 0x2C, 0xB5, 0x28, 0x9C, 0xA3]

        // 1. kmutil showloaded UUID parsing
        let kmSample = """
          122    1 0xffffff7f95a00000 0x12000    0x12000    org.garnet.pcibarcompat (1.0.0) 631A7DA5-4CB3-3831-B82C-D87A42EA4E6B <10 9>
          123    1 0xffffff7f95c00000 0x311000   0x311000   org.garnet.driver (0.2.6) 596d56a4-5de5-32af-8a6b-8db21eced2d4 <44 21>
        """
        check("parseLoadedKextUUID extracts uppercased UUID for matching bundle ID",
              DiagnosticsManager.parseLoadedKextUUID(fromKmutilOutput: kmSample, bundleID: "org.garnet.driver") == staleUUID
              && DiagnosticsManager.parseLoadedKextUUID(fromKmutilOutput: kmSample, bundleID: "org.garnet.accel") == nil)

        // 2. Mach-O LC_UUID reader
        let goodBin = root.appendingPathComponent("good-macho")
        let badBin = root.appendingPathComponent("not-macho")
        try makeMinimalMachOWithUUID(currentUUIDBytes).write(to: goodBin)
        try Data("not a macho".utf8).write(to: badBin)
        check("readMachOUUID parses 64-bit LC_UUID and rejects non-Mach-O files",
              DiagnosticsManager.readMachOUUID(at: goodBin) == currentUUID
              && DiagnosticsManager.readMachOUUID(at: badBin) == nil)

        // 3. efiBootKCKextsMatchPayload matches and detects stale EFI kexts
        let iopci = makeIOPCIMachO(uuid: PCIBarCompatCheck.verifiedIOPCIFamilyUUIDs[0].uuid) { body, rel in
            populateValidIOPCIFunc(bytes: &body, textRel: rel, entryHdrOff: 0x3712E)
        }
        let fix = try buildSyntheticKCsAndPayload(root: root, iopciData: iopci)

        func writeKextExec(baseDir: URL, bundle: String, exec: String, uuidBytes: [UInt8]) throws {
            let macOSDir = baseDir.appendingPathComponent("\(bundle)/Contents/MacOS")
            try fm.createDirectory(at: macOSDir, withIntermediateDirectories: true)
            try makeMinimalMachOWithUUID(uuidBytes).write(to: macOSDir.appendingPathComponent(exec))
        }

        let bootKCPayloadDir = fix.payloadDir.appendingPathComponent("optional/bootkc")
        try writeKextExec(baseDir: bootKCPayloadDir, bundle: "Garnet.kext", exec: "Garnet", uuidBytes: currentUUIDBytes)
        try writeKextExec(baseDir: bootKCPayloadDir, bundle: "GarnetHDAU.kext", exec: "GarnetHDAU", uuidBytes: hdauUUIDBytes)
        try writeKextExec(baseDir: bootKCPayloadDir, bundle: "GarnetAccel.kext", exec: "GarnetAccel", uuidBytes: accelUUIDBytes)

        let ocDir = root.appendingPathComponent("EFI/OC")
        let efiKextsDir = ocDir.appendingPathComponent("Kexts")
        let cfgURL = ocDir.appendingPathComponent("config.plist")
        try fm.createDirectory(at: efiKextsDir, withIntermediateDirectories: true)
        try "<plist/>".write(to: cfgURL, atomically: true, encoding: .utf8)

        check("efiBootKCKextsMatchPayload returns false when EFI kexts are missing",
              DiagnosticsManager.efiBootKCKextsMatchPayload(configURL: cfgURL, payloadURL: fix.payloadDir) == false)

        try writeKextExec(baseDir: efiKextsDir, bundle: "Garnet.kext", exec: "Garnet", uuidBytes: staleUUIDBytes)
        try writeKextExec(baseDir: efiKextsDir, bundle: "GarnetHDAU.kext", exec: "GarnetHDAU", uuidBytes: hdauUUIDBytes)
        try writeKextExec(baseDir: efiKextsDir, bundle: "GarnetAccel.kext", exec: "GarnetAccel", uuidBytes: accelUUIDBytes)
        check("efiBootKCKextsMatchPayload returns false when EFI Garnet.kext has stale UUID",
              DiagnosticsManager.efiBootKCKextsMatchPayload(configURL: cfgURL, payloadURL: fix.payloadDir) == false)

        try writeKextExec(baseDir: efiKextsDir, bundle: "Garnet.kext", exec: "Garnet", uuidBytes: currentUUIDBytes)
        check("efiBootKCKextsMatchPayload returns true when all 3 BootKC EFI kexts match payload UUIDs",
              DiagnosticsManager.efiBootKCKextsMatchPayload(configURL: cfgURL, payloadURL: fix.payloadDir) == true)

        // 3b. efiBootKCKextsMatchPayload detects stale or missing GarnetAnchorInjector.kext / AMFIAnchor.kext
        let payloadAnchorPlist = fix.payloadDir.appendingPathComponent("optional/GarnetAnchorInjector.kext/Contents/Info.plist")
        let efiAnchorPlist = efiKextsDir.appendingPathComponent("GarnetAnchorInjector.kext/Contents/Info.plist")
        try fm.createDirectory(at: payloadAnchorPlist.deletingLastPathComponent(), withIntermediateDirectories: true)
        try "<plist>new-ca-skid</plist>".write(to: payloadAnchorPlist, atomically: true, encoding: .utf8)
        check("efiBootKCKextsMatchPayload returns false when payload has GarnetAnchorInjector.kext missing from EFI",
              DiagnosticsManager.efiBootKCKextsMatchPayload(configURL: cfgURL, payloadURL: fix.payloadDir) == false)

        try fm.createDirectory(at: efiAnchorPlist.deletingLastPathComponent(), withIntermediateDirectories: true)
        try "<plist>old-ca-skid</plist>".write(to: efiAnchorPlist, atomically: true, encoding: .utf8)
        check("efiBootKCKextsMatchPayload returns false when EFI GarnetAnchorInjector.kext differs from payload",
              DiagnosticsManager.efiBootKCKextsMatchPayload(configURL: cfgURL, payloadURL: fix.payloadDir) == false)

        try "<plist>new-ca-skid</plist>".write(to: efiAnchorPlist, atomically: true, encoding: .utf8)
        check("efiBootKCKextsMatchPayload returns true when EFI GarnetAnchorInjector.kext matches payload",
              DiagnosticsManager.efiBootKCKextsMatchPayload(configURL: cfgURL, payloadURL: fix.payloadDir) == true)

        let amfiUUIDBytes: [UInt8] = [0xAA, 0xBB, 0xCC, 0xDD, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0x00, 0xAB, 0xCD]
        let staleAmfiUUIDBytes: [UInt8] = [0xAA, 0xBB, 0xCC, 0xDD, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0x00, 0xAB, 0xCE]
        try writeKextExec(baseDir: fix.payloadDir.appendingPathComponent("optional"), bundle: "AMFIAnchor.kext", exec: "AMFIAnchor", uuidBytes: amfiUUIDBytes)
        try writeKextExec(baseDir: efiKextsDir, bundle: "AMFIAnchor.kext", exec: "AMFIAnchor", uuidBytes: staleAmfiUUIDBytes)
        check("efiBootKCKextsMatchPayload returns false when EFI AMFIAnchor.kext UUID is stale",
              DiagnosticsManager.efiBootKCKextsMatchPayload(configURL: cfgURL, payloadURL: fix.payloadDir) == false)

        try writeKextExec(baseDir: efiKextsDir, bundle: "AMFIAnchor.kext", exec: "AMFIAnchor", uuidBytes: amfiUUIDBytes)
        check("efiBootKCKextsMatchPayload returns true when EFI AMFIAnchor.kext UUID matches payload",
              DiagnosticsManager.efiBootKCKextsMatchPayload(configURL: cfgURL, payloadURL: fix.payloadDir) == true)
        try fm.removeItem(at: fix.payloadDir.appendingPathComponent("optional/GarnetAnchorInjector.kext"))
        try fm.removeItem(at: fix.payloadDir.appendingPathComponent("optional/AMFIAnchor.kext"))

        // 4. PreflightChecker BootKC warnings: legacy /L/E residue + stale loaded Garnet.kext UUID
        let mock = MockCommandRunner()
        mock.csrutilStatus = "System Integrity Protection status: enabled (Custom Configuration)."
        mock.optionsIoreg = "\"csr-active-config\" = <e7030000>\n\"boot-args\" = \"-v\""
        mock.pciGPUsIoreg = """
        +-o GFX0@0  <class IOPCIDevice>
            "vendor-id" = <02100000>
            "device-id" = <90750000>
            "revision-id" = <c0000000>
            "class-code" = <00000300>
            "assigned-addresses" = <00000000 00000000 00000000 00000004 00000000>
        """
        mock.kmutilLoaded = kmSample
        let kcEnv = HostEnvironment(
            sysRoot: root,
            bootKCPath: "/kcs/BootKernelExtensions.kc",
            systemKCPath: "/kcs/SystemKernelExtensions.kc",
            runner: mock,
            effectiveUID: 501
        )

        let leGarnetDir = kcEnv.url(forSystemPath: "\(GarnetPaths.extensionsDir)/Garnet.kext")
        try fm.createDirectory(at: leGarnetDir, withIntermediateDirectories: true)

        let stalePF = PreflightChecker.run(env: kcEnv, payloadURL: fix.payloadDir, installMode: .bootkc)
        let legacyItem = stalePF.checks.first(where: { $0.name == "Legacy AuxKC Kexts" })
        let loadedDrvItem = stalePF.checks.first(where: { $0.name == "Loaded Kernel Driver" })
        check("BootKC Preflight warns on legacy /L/E residue and stale loaded Garnet.kext UUID without blocking install",
              stalePF.canInstall
              && legacyItem?.level == "WARN" && legacyItem?.passed == false
              && loadedDrvItem?.level == "WARN" && loadedDrvItem?.passed == false
              && (loadedDrvItem?.detail.contains(staleUUID) ?? false)
              && (loadedDrvItem?.detail.contains(currentUUID) ?? false))

        let staleBundleState = DiagnosticsManager.inspectInstalledGPUBundleState(
            env: kcEnv,
            payloadURL: fix.payloadDir,
            installMode: .bootkc
        )
        check("inspectInstalledGPUBundleState flags mismatched loaded Garnet.kext UUID",
              staleBundleState.loadedDriverUUID == staleUUID
              && staleBundleState.expectedDriverUUID == currentUUID
              && staleBundleState.driverKextMatchesPayload == false)

        // Remove /L/E residue and match loaded UUID -> both warnings clear
        try fm.removeItem(at: leGarnetDir)
        mock.kmutilLoaded = "  123    1 0xffffff7f95c00000 0x322000   0x322000   org.garnet.driver (0.2.6) \(currentUUID) <44 21>\n"
        let cleanPF = PreflightChecker.run(env: kcEnv, payloadURL: fix.payloadDir, installMode: .bootkc)
        let cleanBundleState = DiagnosticsManager.inspectInstalledGPUBundleState(
            env: kcEnv,
            payloadURL: fix.payloadDir,
            installMode: .bootkc
        )
        check("BootKC Preflight clears legacy AuxKC and loaded kext warnings once residue is removed and UUID matches",
              cleanPF.checks.first(where: { $0.name == "Legacy AuxKC Kexts" }) == nil
              && cleanPF.checks.first(where: { $0.name == "Loaded Kernel Driver" }) == nil
              && cleanBundleState.driverKextMatchesPayload == true)
    }

    static func runDisplayOptionsTests(tempRoot: URL) throws {
        let dir = tempRoot.appendingPathComponent("oc-display-opts/EFI/OC")
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let cfgURL = dir.appendingPathComponent("config.plist")
        try writePlist(makeOCPlist(bootArgs: "-v keepsyms=1 alcid=11 garnet-gfxoff=0"), to: cfgURL)

        let initial = try OpenCoreValidator.readDisplayOptions(configURL: cfgURL)
        check("DisplayFeatureOptions defaults ON (HDR10, 10 bpc, synth, scaler, UHBR, VRR standby, HDMI 2.1 FRL ON, HDR refWhite Auto, HDR slider Auto)",
              initial.hdrEnabled && initial.linkBpcCap == 10 && initial.highRefreshSynth
              && initial.hidpiScaler && initial.dpUhbr && initial.vrrMode == 1 && initial.hdmiFrlOptIn
              && initial.hdrRefWhiteNits == 0 && initial.hdrSliderMode == 1 && initial.hdrBrightnessSlider
              && initial.bootArgTokens.isEmpty)

        // Disable HDR + cap 8 bpc + disable synth + force VRR + disable FRL + set refWhite + disable HDR slider.
        let custom = OpenCoreValidator.DisplayFeatureOptions(
            hdrEnabled: true, // resolved() must drop hdrEnabled when linkBpcCap == 8
            linkBpcCap: 8,
            highRefreshSynth: false,
            hidpiScaler: false,
            dpUhbr: false,
            vrrMode: 2,
            hdmiFrlOptIn: false,
            hdrRefWhiteNits: 350,
            hdrSliderMode: 0
        )
        let res = try OpenCoreValidator.setDisplayOptions(targetURL: cfgURL, displayOptions: custom)
        let readBack = try OpenCoreValidator.readDisplayOptions(configURL: cfgURL)
        let toks = Set(res.bootArgs.split(whereSeparator: { $0.isWhitespace }).map(String.init))
        check("setDisplayOptions resolves 8-bpc->HDR off, writes overrides (including garnet-hdr-refwhite & garnet-hdr-slider=0), and preserves unrelated boot-args",
              !res.displayOptions.hdrEnabled
              && !res.displayOptions.hdmiFrlOptIn
              && res.displayOptions.hdrRefWhiteNits == 350
              && res.displayOptions.hdrSliderMode == 0
              && !res.displayOptions.hdrBrightnessSlider
              && readBack == res.displayOptions
              && FileManager.default.fileExists(atPath: res.backupPath)
              && toks.contains("alcid=11")
              && toks.contains("garnet-gfxoff=0")
              && toks.contains("garnet-linkbpc=8")
              && toks.contains("garnet-synth-modes=0")
              && toks.contains("garnet-scaler=0")
              && toks.contains("garnet-uhbr=0")
              && toks.contains("garnet-vrr=2")
              && toks.contains("garnet-hdmi-frl=0")
              && toks.contains("garnet-hdr-refwhite=350")
              && toks.contains("garnet-hdr-slider=0"))

        // Force HDR slider mode (garnet-hdr-slider=2) round-trips cleanly through config.plist.
        let forceSliderOpts = OpenCoreValidator.DisplayFeatureOptions(hdrSliderMode: 2)
        let forceRes = try OpenCoreValidator.setDisplayOptions(targetURL: cfgURL, displayOptions: forceSliderOpts)
        let forceReadBack = try OpenCoreValidator.readDisplayOptions(configURL: cfgURL)
        let forceToks = Set(forceRes.bootArgs.split(whereSeparator: { $0.isWhitespace }).map(String.init))
        check("setDisplayOptions round-trips garnet-hdr-slider=2 force mode",
              forceRes.displayOptions.hdrSliderMode == 2
              && forceRes.displayOptions.hdrBrightnessSlider
              && forceReadBack == forceRes.displayOptions
              && forceToks.contains("garnet-hdr-slider=2"))

        // 203 nits normalizes cleanly to 0 (Auto / hardware bypass) and emits no redundant boot-arg.
        let bypassOpts = OpenCoreValidator.DisplayFeatureOptions(hdrRefWhiteNits: 203).resolved()
        check("HDR refWhite 203 normalizes to Auto (0) without redundant boot-arg token",
              bypassOpts.hdrRefWhiteNits == 0 && bypassOpts.bootArgTokens.isEmpty)

        // Reset back to defaults: strips all display tokens cleanly.
        let resetRes = try OpenCoreValidator.setDisplayOptions(targetURL: cfgURL, displayOptions: .init())
        let resetToks = Set(resetRes.bootArgs.split(whereSeparator: { $0.isWhitespace }).map(String.init))
        check("setDisplayOptions defaults strip display tokens while keeping power and user args",
              resetRes.displayOptions == OpenCoreValidator.DisplayFeatureOptions()
              && resetToks.contains("alcid=11")
              && resetToks.contains("garnet-gfxoff=0")
              && !resetToks.contains(where: {
                  $0.hasPrefix("garnet-hdr") || $0.hasPrefix("garnet-linkbpc=")
                  || $0.hasPrefix("garnet-synth-modes=") || $0.hasPrefix("garnet-scaler=")
                  || $0.hasPrefix("garnet-uhbr=") || $0.hasPrefix("garnet-vrr=")
                  || $0.hasPrefix("garnet-hdmi-frl=")
              }))

        // GarnetHdrRefWhiteControl parser, binary ABI codec, and IORegistry parser.
        check("GarnetHdrRefWhiteControl parses auto/0/valid nits and rejects out-of-range inputs",
              (try? GarnetHdrRefWhiteControl.parseRefWhiteArg("auto")) == 0
              && (try? GarnetHdrRefWhiteControl.parseRefWhiteArg("0")) == 0
              && (try? GarnetHdrRefWhiteControl.parseRefWhiteArg("350nits")) == 350
              && (try? GarnetHdrRefWhiteControl.parseRefWhiteArg("80")) == 80
              && (try? GarnetHdrRefWhiteControl.parseRefWhiteArg("1000")) == 1000
              && (try? GarnetHdrRefWhiteControl.parseRefWhiteArg("79")) == nil
              && (try? GarnetHdrRefWhiteControl.parseRefWhiteArg("1001")) == nil
              && (try? GarnetHdrRefWhiteControl.parseRefWhiteArg("abc")) == nil)

        check("GarnetHdrRefWhiteControl display target parsing accepts 0..3 and all, rejects others",
              (try? GarnetHdrRefWhiteControl.parseDisplayTarget("all")) == GarnetHdrRefWhiteControl.displayAll
              && (try? GarnetHdrRefWhiteControl.parseDisplayTarget("0")) == 0
              && (try? GarnetHdrRefWhiteControl.parseDisplayTarget("3")) == 3
              && (try? GarnetHdrRefWhiteControl.parseDisplayTarget("4")) == nil)

        let reqBytes = GarnetHdrRefWhiteControl.encodeRequest(
            displayIndex: GarnetHdrRefWhiteControl.displayAll,
            refWhiteNits: 350
        )
        check("GarnetHdrRefWhiteControl request encoding matches 16-byte LE ABI",
              reqBytes.count == GarnetHdrRefWhiteControl.requestStructSize
              && reqBytes[0] == 1 && reqBytes[4] == 0xFF
              && (UInt32(reqBytes[8]) | (UInt32(reqBytes[9]) << 8)) == 350
              && reqBytes[12] == 0)

        var rawState = [UInt8](repeating: 0, count: GarnetHdrRefWhiteControl.stateStructSize)
        func put32(_ off: Int, _ v: UInt32) {
            rawState[off] = UInt8(v & 0xFF)
            rawState[off + 1] = UInt8((v >> 8) & 0xFF)
            rawState[off + 2] = UInt8((v >> 16) & 0xFF)
            rawState[off + 3] = UInt8((v >> 24) & 0xFF)
        }
        put32(0, 1); put32(4, 300); put32(8, 2); put32(12, 4)
        // Head 0 at offset 16: online, HDR active, 350 nits live, peak 1000, sliderMax 600,
        // C ABI bit positions: HDR_ACTIVE(0x01) | SLIDER_ENABLED(0x02) | ONLINE(0x08) | LUT_ACTIVE(0x10) | SLIDER_FORCED(0x20)
        put32(16 + 0, 0); put32(16 + 4, 1); put32(16 + 8, 1); put32(16 + 12, 350)
        put32(16 + 16, 350); put32(16 + 20, 1000); put32(16 + 24, 600); put32(16 + 28, 2)
        put32(16 + 32, 0x01 | 0x02 | 0x08 | 0x10 | 0x20)
        let decodedState = GarnetHdrRefWhiteControl.decodeState(rawState)
        check("GarnetHdrRefWhiteControl decodes 176-byte state snapshot and C ABI flag bits accurately",
              decodedState != nil
              && decodedState!.bootArgNits == 300
              && decodedState!.sliderAllowed
              && decodedState!.sliderMode == 2
              && decodedState!.heads.count == 4
              && decodedState!.heads[0].online
              && decodedState!.heads[0].hdrActive
              && decodedState!.heads[0].effectiveNits == 350
              && decodedState!.heads[0].peakNits == 1000
              && decodedState!.heads[0].sliderMaxNits == 600
              && decodedState!.heads[0].source == "live"
              && decodedState!.heads[0].lutActive
              && decodedState!.heads[0].sliderEnabled
              && !decodedState!.heads[0].sliderLocked
              && decodedState!.heads[0].sliderForced)

        let fakeIoreg = """
        "Garnet,HdrRefWhiteNits" = 350
        "Garnet,HdrRefWhiteBootArgNits" = 300
        "Garnet,HdrSliderEnabled" = Yes
        "Garnet,HdrSliderMode" = 2
        """
        let ioregSnap = GarnetHdrRefWhiteControl.parseIoregSnapshot(driverIoreg: fakeIoreg)
        check("GarnetHdrRefWhiteControl parses unprivileged IORegistry telemetry",
              ioregSnap.available && ioregSnap.effectiveNits == 350
              && ioregSnap.bootArgNits == 300 && ioregSnap.sliderEnabled && ioregSnap.sliderMode == 2)
    }

    static func runESPFreeSpacePreflightTests(tempRoot: URL) throws {
        let fm = FileManager.default
        let root = tempRoot.appendingPathComponent("esp-free-space-tests")
        let payloadDir = root.appendingPathComponent("payload")
        let compatMacOS = payloadDir.appendingPathComponent("optional/GarnetPCIBarCompat.kext/Contents/MacOS")
        let compatRes = payloadDir.appendingPathComponent("optional/GarnetPCIBarCompat.kext/Contents/Resources")
        try fm.createDirectory(at: compatMacOS, withIntermediateDirectories: true)
        try fm.createDirectory(at: compatRes, withIntermediateDirectories: true)
        try Data("<plist version=\"1.0\"><dict><key>CFBundleIdentifier</key><string>org.garnet.pcibarcompat</string></dict></plist>".utf8)
            .write(to: payloadDir.appendingPathComponent("optional/GarnetPCIBarCompat.kext/Contents/Info.plist"))
        try Data("dummy-pcibar".utf8).write(to: compatMacOS.appendingPathComponent("GarnetPCIBarCompat"))
        let twoMiB = 2 * 1024 * 1024
        try Data(repeating: 0x5A, count: twoMiB).write(to: compatRes.appendingPathComponent("pad.bin"))
        try makeSyntheticPE32PlusEFI().write(to: payloadDir.appendingPathComponent("optional/GarnetRecover.efi"))

        let efiRoot = root.appendingPathComponent("ESP")
        let ocDir = efiRoot.appendingPathComponent("EFI/OC")
        let kextsDir = ocDir.appendingPathComponent("Kexts")
        try fm.createDirectory(at: kextsDir, withIntermediateDirectories: true)
        let cfgURL = ocDir.appendingPathComponent("config.plist")
        let initialPlist = makeOCPlist(
            exts: [("Lilu.kext", true)],
            resizeApple: 0,
            resizeUefi: 0,
            increasePciBar: true,
            secureBoot: "Default",
            csrHex: "00000000",
            bootArgs: "-v",
            deleteKeys: []
        )
        try writePlist(initialPlist, to: cfgURL)
        let origSHA = try PayloadVerifier.sha256Hex(fileURL: cfgURL)

        // 1. Direct checkESPFreeSpace: fresh 2 MiB artifact + 4 MiB margin fails at 5 MiB, passes at 7 MiB.
        let compatSrc = payloadDir.appendingPathComponent("optional/GarnetPCIBarCompat.kext")
        let compatDst = kextsDir.appendingPathComponent("GarnetPCIBarCompat.kext")
        var tightDirectFailed = false
        do {
            _ = try OpenCoreValidator.checkESPFreeSpace(
                volumeURL: ocDir,
                artifactPairs: [(compatSrc, compatDst)],
                availableCapacityOverrideBytes: 5 * 1024 * 1024
            )
        } catch {
            tightDirectFailed = "\(error)".contains("Insufficient free space on ESP")
        }
        check("checkESPFreeSpace rejects fresh 2 MiB kext when only 5 MiB available (< 2 MiB + 4 MiB margin)",
              tightDirectFailed)

        let directOk = try OpenCoreValidator.checkESPFreeSpace(
            volumeURL: ocDir,
            artifactPairs: [(compatSrc, compatDst)],
            availableCapacityOverrideBytes: 7 * 1024 * 1024
        )
        check("checkESPFreeSpace computes exact staged/replaced/required bytes for fresh install",
              directOk.stagedBytes >= Int64(twoMiB) && directOk.replacedBytes == 0
              && directOk.requiredBytes == directOk.stagedBytes + OpenCoreValidator.espSpaceMarginBytes)

        // 2. End-to-end configure: tight ESP (5 MiB) fails closed with zero ESP mutations.
        var tightConfigureFailed = false
        do {
            _ = try OpenCoreValidator.configure(
                targetURL: efiRoot,
                mode: .full,
                payloadURL: payloadDir,
                espAvailableCapacityOverrideBytes: 5 * 1024 * 1024
            )
        } catch {
            tightConfigureFailed = "\(error)".contains("Insufficient free space on ESP")
        }
        let ocEntriesAfterFail = try fm.contentsOfDirectory(atPath: ocDir.path).sorted()
        let shaAfterFail = try PayloadVerifier.sha256Hex(fileURL: cfgURL)
        check("OpenCoreValidator.configure fails closed on tight ESP with zero mutations (no backups or kexts written)",
              tightConfigureFailed && shaAfterFail == origSHA
              && !fm.fileExists(atPath: compatDst.path)
              && ocEntriesAfterFail == ["Kexts", "config.plist"])

        // 3. Sufficient capacity (8 MiB) succeeds and stages the 2 MiB kext.
        let freshRes = try OpenCoreValidator.configure(
            targetURL: efiRoot,
            mode: .full,
            payloadURL: payloadDir,
            espAvailableCapacityOverrideBytes: 8 * 1024 * 1024
        )
        check("OpenCoreValidator.configure succeeds when ESP free space covers staged + 4 MiB margin",
              freshRes.report.valid && fm.fileExists(atPath: compatDst.path))

        // 4. In-place upgrade replacement credit: 5 MiB (which failed fresh!) now succeeds, while
        //    below-margin capacity (4095 KiB) still fails closed.
        let upgradeRes = try OpenCoreValidator.configure(
            targetURL: efiRoot,
            mode: .full,
            payloadURL: payloadDir,
            espAvailableCapacityOverrideBytes: 5 * 1024 * 1024
        )
        check("OpenCoreValidator.configure credits replaced ESP kexts on in-place upgrade",
              upgradeRes.report.valid)

        var belowMarginFailed = false
        do {
            _ = try OpenCoreValidator.configure(
                targetURL: efiRoot,
                mode: .full,
                payloadURL: payloadDir,
                espAvailableCapacityOverrideBytes: 4095 * 1024
            )
        } catch {
            belowMarginFailed = "\(error)".contains("Insufficient free space on ESP")
        }
        check("OpenCoreValidator.configure still enforces >= 4096 KiB margin clamp on in-place upgrade",
              belowMarginFailed)
    }

    static func runCrashReportRedactionTests(tempRoot: URL) throws {
        let ctx = DiagnosticRedactionContext(
            homeDirectories: ["/Users/alice"],
            usernames: ["alice", "builder"],
            hostnames: ["studio-workstation.local"]
        )

        // 1. Usernames, /Users/<name> (raw + JSON-escaped), hostnames, serials/UUIDs, and private LAN IPs.
        let samplePayload = """
        Darwin studio-workstation.local 24.6.0 Darwin Kernel Version 24.6.0: root:xnu-11417/RELEASE_X86_64 x86_64
        Host: studio-workstation.local
        Computer Name: Alice's Workstation
        Local Host Name: workstation-lab.lan
        user=alice email=alice@studio-workstation.local peer=builder host=studio-workstation
        path=/Users/alice/Projects/demo other=/Users/bob/Desktop shared=/Users/Shared/Garnet/cache
        {"procPath":"\\/Users\\/alice\\/App","hostName":"studio-workstation.local","crashReporterKey":"AAAA-1111","deviceId":"DEV-999","serialNumber":"C02TESTSERIAL","hardwareUUID":"11111111-2222-3333-4444-555555555555"}
        IOPlatformSerialNumber = "C02FAKE0001"
        IOPlatformUUID = "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE"
        System UUID: 22222222-3333-4444-5555-666666666666
        Anonymous UUID: 33333333-4444-5555-6666-777777777777
        lan1=192.168.42.15 lan2=10.12.34.56 lan3=172.20.1.9 linklocal=169.254.12.34 cgnat=100.64.10.20
        v6ll=fe80::1a2b:3c4d%en0 v6ula=fd12:3456:789a::1
        keep_loopback=127.0.0.1 keep_pub=8.8.8.8 keep_ver3=10.15.7 keep_ver4=14.5.1.0 keep_localhost=localhost.local
        """

        let redacted = DiagnosticsManager.sanitizeText(samplePayload, context: ctx)
        check("DiagnosticRedaction strips local usernames, /Users paths, and JSON-escaped user paths while preserving /Users/Shared",
              !redacted.contains("alice")
              && !redacted.contains("builder")
              && !redacted.contains("/Users/bob")
              && redacted.contains("/Users/<USER>/Projects/demo")
              && redacted.contains("/Users/<USER>/Desktop")
              && redacted.contains(#"\/Users\/<USER>\/App"#)
              && redacted.contains("user=<USER>")
              && redacted.contains("peer=<USER>")
              && redacted.contains("/Users/Shared/Garnet/cache"))

        check("DiagnosticRedaction strips uname/header/JSON/mDNS hostnames while preserving localhost.local",
              !redacted.contains("studio-workstation")
              && !redacted.contains("workstation-lab.lan")
              && !redacted.contains("Alice's Workstation")
              && redacted.contains("Darwin <HOST> 24.6.0")
              && redacted.contains("Host: <HOST>")
              && redacted.contains("Computer Name: <HOST>")
              && redacted.contains("Local Host Name: <HOST>")
              && redacted.contains("\"hostName\":\"<HOST>\"")
              && redacted.contains("keep_localhost=localhost.local"))

        check("DiagnosticRedaction strips hardware serials, UUIDs, and crash keys in both text and JSON",
              !redacted.contains("C02TESTSERIAL")
              && !redacted.contains("C02FAKE0001")
              && !redacted.contains("11111111-2222-3333-4444-555555555555")
              && !redacted.contains("AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE")
              && !redacted.contains("22222222-3333-4444-5555-666666666666")
              && !redacted.contains("33333333-4444-5555-6666-777777777777")
              && !redacted.contains("AAAA-1111")
              && !redacted.contains("DEV-999")
              && redacted.contains("\"serialNumber\":\"[REDACTED]\"")
              && redacted.contains("\"hardwareUUID\":\"[REDACTED]\"")
              && redacted.contains("Anonymous UUID: [REDACTED]"))

        check("DiagnosticRedaction strips private LAN IPv4/IPv6 while preserving loopback, public IPs, and version strings",
              !redacted.contains("192.168.42.15")
              && !redacted.contains("10.12.34.56")
              && !redacted.contains("172.20.1.9")
              && !redacted.contains("169.254.12.34")
              && !redacted.contains("100.64.10.20")
              && !redacted.contains("fe80::1a2b:3c4d")
              && !redacted.contains("fd12:3456:789a::1")
              && redacted.contains("lan1=<PRIVATE_IP>")
              && redacted.contains("lan2=<PRIVATE_IP>")
              && redacted.contains("lan3=<PRIVATE_IP>")
              && redacted.contains("linklocal=<PRIVATE_IP>")
              && redacted.contains("cgnat=<PRIVATE_IP>")
              && redacted.contains("v6ll=<PRIVATE_IP>")
              && redacted.contains("v6ula=<PRIVATE_IP>")
              && redacted.contains("keep_loopback=127.0.0.1")
              && redacted.contains("keep_pub=8.8.8.8")
              && redacted.contains("keep_ver3=10.15.7")
              && redacted.contains("keep_ver4=14.5.1.0"))

        // 2. Verify JSON payload remains valid JSON after redaction.
        let jsonLine = redacted.components(separatedBy: .newlines).first { $0.hasPrefix("{\"procPath\"") } ?? ""
        let parsedJson = (try? JSONSerialization.jsonObject(with: Data(jsonLine.utf8))) as? [String: Any]
        check("DiagnosticRedaction preserves valid JSON structure for crash-report JSON headers",
              parsedJson?["hostName"] as? String == "<HOST>"
              && parsedJson?["serialNumber"] as? String == "[REDACTED]"
              && parsedJson?["hardwareUUID"] as? String == "[REDACTED]"
              && parsedJson?["crashReporterKey"] as? String == "[REDACTED]")

        // 2b. Verify mixed-case LocalHostName, Bonjour apostrophe ComputerName variants, and crash/spin filenames.
        let spinCtx = DiagnosticRedactionContext(
            homeDirectories: [],
            usernames: [],
            hostnames: ["MyDev-Box\u{2019}s Mac Pro", "myDev-Boxs-Mac-Pro.local"]
        )
        let spinSample = """
        2026-12-13T08:27:01Z  size=1024  WindowServer_2026-12-13-082701_myDev-Boxs-Mac-Pro.userspace_watchdog_timeout.spin
        --- WindowServer_2026-12-13-082701_MYDEV-BOXS-MAC-PRO.userspace_watchdog_timeout.spin (2026-12-13T08:27:01Z, size=1024) ---
        2026-12-13T09:15:00Z  size=512   Garnet_2026-12-13-091500_Old-Lab-Pro.ips
        2026-12-13T09:16:00Z  size=512   WindowServer-2026-12-13-091600.ips
        note: mydev-boxs-mac-pro / MyDev-Box\u{2019}s Mac Pro
        """
        let spinRedacted = DiagnosticsManager.sanitizeText(spinSample, context: spinCtx)
        check("DiagnosticRedaction redacts mixed-case LocalHostName, Bonjour ComputerName variants, and .spin/.ips filename host segments",
              !spinRedacted.lowercased().contains("mydev-boxs-mac-pro")
              && !spinRedacted.contains("MyDev-Box")
              && !spinRedacted.contains("Old-Lab-Pro")
              && spinRedacted.contains("WindowServer_2026-12-13-082701_<HOST>.userspace_watchdog_timeout.spin")
              && spinRedacted.contains("Garnet_2026-12-13-091500_<HOST>.ips")
              && spinRedacted.contains("WindowServer-2026-12-13-091600.ips"))

        // 3. End-to-end exportSanitizedDiagnostics redacts hostnames, scutil names, .spin filenames, & private LAN IPs.
        let fm = FileManager.default
        let root = tempRoot.appendingPathComponent("redaction-bundle-\(UUID().uuidString)")
        try fm.createDirectory(at: root, withIntermediateDirectories: true)
        let reportsDir = root.appendingPathComponent("Library/Logs/DiagnosticReports")
        try fm.createDirectory(at: reportsDir, withIntermediateDirectories: true)
        let spinFile = reportsDir.appendingPathComponent(
            "WindowServer_2026-12-13-082701_myDev-Boxs-Mac-Pro.userspace_watchdog_timeout.spin"
        )
        try "Date/Time: 2026-12-13\nHost: myDev-Boxs-Mac-Pro\nNote: from MyDev-Boxs-Mac-Pro\n"
            .write(to: spinFile, atomically: true, encoding: .utf8)
        let mock = MockCommandRunner()
        mock.unameAllStdout = "Darwin studio-box.local 24.6.0 Darwin Kernel Version 24.6.0 x86_64\n"
        mock.scutilValues["LocalHostName"] = "myDev-Boxs-Mac-Pro"
        mock.scutilValues["ComputerName"] = "MyDev-Box\u{2019}s Mac Pro"
        mock.logUnified30mStdout = "2026-12-14 10:00:00 studio-box.local WindowServer: Garnet connected from 192.168.10.25 user /Users/charlie/Desktop host=MYDEV-BOXS-MAC-PRO\n"
        let env = HostEnvironment(sysRoot: root, runner: mock, effectiveUID: 501)
        let archiveURL = root.appendingPathComponent("redacted-bundle.tar.gz")
        _ = try DiagnosticsManager.exportSanitizedDiagnostics(toArchive: archiveURL, env: env)
        let extractDir = root.appendingPathComponent("extracted")
        try fm.createDirectory(at: extractDir, withIntermediateDirectories: true)
        _ = runSystemTar(["-xzf", archiveURL.path, "-C", extractDir.path])

        let sysInfo = (try? String(contentsOf: extractDir.appendingPathComponent("system-info.txt"), encoding: .utf8)) ?? ""
        let unified = (try? String(contentsOf: extractDir.appendingPathComponent("unified-logs-30m.txt"), encoding: .utf8)) ?? ""
        let diagReports = (try? String(contentsOf: extractDir.appendingPathComponent("diagnostic-reports.txt"), encoding: .utf8)) ?? ""
        let statusJsonData = (try? Data(contentsOf: extractDir.appendingPathComponent("status.json"))) ?? Data()
        let statusValidJson = (try? JSONSerialization.jsonObject(with: statusJsonData)) != nil

        check("exportSanitizedDiagnostics automatically redacts hostnames, scutil names, .spin filenames, user paths, and LAN IPs across bundle artifacts while keeping valid status.json",
              sysInfo.contains("Darwin <HOST> 24.6.0")
              && !sysInfo.contains("studio-box.local")
              && unified.contains("<PRIVATE_IP>")
              && unified.contains("/Users/<USER>/Desktop")
              && !unified.contains("192.168.10.25")
              && !unified.contains("charlie")
              && !unified.contains("studio-box.local")
              && !unified.lowercased().contains("mydev-boxs-mac-pro")
              && diagReports.contains("WindowServer_2026-12-13-082701_<HOST>.userspace_watchdog_timeout.spin")
              && !diagReports.lowercased().contains("mydev-boxs-mac-pro")
              && statusValidJson)
    }

    static func runUpgradeAndHardeningTests(tempRoot: URL) throws {
        let fm = FileManager.default
        let iopci = makeIOPCIMachO(uuid: PCIBarCompatCheck.verifiedIOPCIFamilyUUIDs[0].uuid) { body, rel in
            populateValidIOPCIFunc(bytes: &body, textRel: rel, entryHdrOff: 0x3712E)
        }

        // 1. AuxKC upgrade: GarnetHDAU.kext, OpenCL under simulated macOS /etc -> private/etc symlink,
        //    AFMF, payload/garnetctl self-upgrade, retired remnant cleanup, rebuildAuxKC HDAU omission fail-closed,
        //    and complete uninstall including /Users/Shared/Garnet/cxroot-*.
        let auxRoot = tempRoot.appendingPathComponent("upgrade-auxkc-sysroot")
        try fm.createDirectory(at: auxRoot.appendingPathComponent("private/etc"), withIntermediateDirectories: true)
        try fm.createSymbolicLink(
            atPath: auxRoot.appendingPathComponent("etc").path,
            withDestinationPath: "private/etc"
        )
        let auxFix = try buildSyntheticKCsAndPayload(root: auxRoot, iopciData: iopci)

        let oclPayloadDir = auxFix.payloadDir.appendingPathComponent("optional/opencl")
        try fm.createDirectory(at: oclPayloadDir, withIntermediateDirectories: true)
        let oclDylibBytes = Data("opencl-runtime-v027\n".utf8)
        let oclICDText = "/usr/local/lib/libgarnetopencl.dylib\n"
        try oclDylibBytes.write(to: oclPayloadDir.appendingPathComponent("libgarnetopencl.dylib"))
        try Data(oclICDText.utf8).write(to: oclPayloadDir.appendingPathComponent("garnet.icd"))
        let oclCompilerBytes = Data("clspv\n".utf8)
        try oclCompilerBytes.write(to: oclPayloadDir.appendingPathComponent("clspv"))

        let afmfPayloadDir = auxFix.payloadDir.appendingPathComponent("optional/afmf")
        try fm.createDirectory(at: afmfPayloadDir, withIntermediateDirectories: true)
        let afmfManifest = """
        {"file_format_version":"1.0.0","layer":{"name":"VK_LAYER_GARNET_afmf","library_path":"/usr/local/lib/libgarnet_afmf_layer.dylib","disable_environment":{"GARNET_AFMF":"0"}}}
        """
        try Data("afmf-dylib-v027\n".utf8).write(to: afmfPayloadDir.appendingPathComponent("libgarnet_afmf_layer.dylib"))
        try Data(afmfManifest.utf8).write(to: afmfPayloadDir.appendingPathComponent("garnet_afmf_layer.json"))

        let payloadCLIBin = auxFix.payloadDir.appendingPathComponent("garnetctl")
        let payloadCLIBytes = Data("#!/bin/sh\necho payload-garnetctl-0.2.7\n".utf8)
        try payloadCLIBytes.write(to: payloadCLIBin)
        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: payloadCLIBin.path)
        try regenerateSHA256SUMS(at: auxFix.payloadDir)

        // Seed retired remnants from older releases across HAL, AFMF, OpenCL, MediaExt, and Navi44/RDNA4.
        let legacyRemnants: [(path: String, isDir: Bool)] = [
            ("/Library/Audio/Plug-Ins/HAL/GarnetDisplayAudioPlugIn.driver", true),
            ("/usr/local/share/vulkan/implicit_layer.d/VkLayer_garnet_afmf.json", false),
            ("/usr/local/lib/libVkLayer_garnet_afmf.dylib", false),
            ("/Library/Vulkan/implicit_layer.d/VkLayer_garnet_afmf.json", false),
            ("/Library/Vulkan/lib/libgarnet_afmf_layer.dylib", false),
            ("/Library/GPUBundles/GarnetOpenCL.dylib", false),
            ("/usr/local/lib/GarnetOpenCL.dylib", false),
            ("/Library/GPUBundles/GarnetMediaExtension.appex", true),
            ("/Library/Application Support/Garnet/GarnetMediaExtension.appex", true),
            ("/Library/Application Support/Garnet/GarnetVideoDecoder.appex", true),
            ("/usr/local/navi48", true),
            ("/usr/local/rdna4", true),
            ("/Library/Application Support/Navi44/native", true),
            ("/Library/LaunchDaemons/com.navi44.native.plist", false),
            ("/Library/LaunchDaemons/com.navi44.translate.plist", false),
            ("/Library/LaunchDaemons/com.navi44.desktop-test.plist", false),
            ("/Library/LaunchDaemons/com.rdna4.translate.plist", false),
            ("/Library/LaunchDaemons/com.navi48.translate.plist", false)
        ]
        for rem in legacyRemnants {
            let u = auxRoot.appendingPathComponent(String(rem.path.dropFirst()))
            if rem.isDir {
                try fm.createDirectory(at: u, withIntermediateDirectories: true)
                try Data("legacy".utf8).write(to: u.appendingPathComponent("marker"))
            } else {
                try fm.createDirectory(at: u.deletingLastPathComponent(), withIntermediateDirectories: true)
                try Data("legacy".utf8).write(to: u)
            }
        }
        let cxRootMirror = auxRoot.appendingPathComponent("Users/Shared/Garnet/cxroot-game1")
        try fm.createDirectory(at: cxRootMirror, withIntermediateDirectories: true)
        try Data("cx".utf8).write(to: cxRootMirror.appendingPathComponent("bottle.txt"))

        let auxMock = MockCommandRunner()
        let auxEnv = HostEnvironment(
            sysRoot: auxRoot,
            bootKCPath: "/kcs/BootKernelExtensions.kc",
            systemKCPath: "/kcs/SystemKernelExtensions.kc",
            runner: auxMock,
            effectiveUID: 501
        )
        let auxInstRes = try SystemDiskInstaller.install(
            payloadURL: auxFix.payloadDir,
            options: InstallOptions(installVulkanICD: true, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true, installMode: .auxkc),
            env: auxEnv
        )
        let installedHdau = auxRoot.appendingPathComponent("Library/Extensions/GarnetHDAU.kext/Contents/Info.plist")
        let installedAuxKC = auxRoot.appendingPathComponent("Library/KernelCollections/AuxiliaryKernelExtensions.kc")
        let auxKCRaw = (try? String(contentsOf: installedAuxKC, encoding: .utf8)) ?? ""
        let installedOclLib = auxRoot.appendingPathComponent("usr/local/lib/libgarnetopencl.dylib")
        let installedOclICD = auxRoot.appendingPathComponent("private/etc/OpenCL/vendors/garnet.icd")
        let installedOclCompiler = auxRoot.appendingPathComponent("Library/Application Support/Garnet/bin/clspv")
        let oclCompilerMode = (try? fm.attributesOfItem(atPath: installedOclCompiler.path))?[.posixPermissions] as? Int
        let installedSelfCLI = auxRoot.appendingPathComponent("Library/Application Support/Garnet/native/garnetctl")
        let activeAFMFPrimary = auxRoot.appendingPathComponent("Library/Vulkan/implicit_layer.d/garnet_afmf_layer.json")
        let allLegacyRemoved = legacyRemnants.allSatisfy {
            !fm.fileExists(atPath: auxRoot.appendingPathComponent(String($0.path.dropFirst())).path)
        }
        check("AuxKC upgrade installs GarnetHDAU.kext into /L/E & AuxKC, installs OpenCL via /private/etc symlink guard, self-upgrades payload/garnetctl, and cleans all legacy remnants while keeping active AFMF",
              auxInstRes.executed
              && fm.fileExists(atPath: installedHdau.path)
              && auxKCRaw.contains("org.garnet.driver")
              && auxKCRaw.contains("org.garnet.hdau")
              && auxKCRaw.contains("org.garnet.accel")
              && (try? Data(contentsOf: installedOclLib)) == oclDylibBytes
              && (try? String(contentsOf: installedOclICD, encoding: .utf8)) == oclICDText
              && (try? Data(contentsOf: installedOclCompiler)) == oclCompilerBytes
              && oclCompilerMode == 0o755
              && (try? Data(contentsOf: installedSelfCLI)) == payloadCLIBytes
              && fm.fileExists(atPath: activeAFMFPrimary.path)
              && allLegacyRemoved)

        // 1b. rebuildAuxKC requires org.garnet.hdau and fails closed when kmutil inspect omits it.
        let auxBeforeFail = try Data(contentsOf: installedAuxKC)
        auxMock.omitBundleIDsInKmutilCreate = ["org.garnet.hdau"]
        var rebuildFailedOnMissingHdau = false
        do {
            _ = try SystemDiskInstaller.rebuildAuxKC(
                options: RebuildAuxOptions(dryRun: false, allowNonRootSandbox: true),
                env: auxEnv
            )
        } catch SystemInstallError.kmutilFailed {
            rebuildFailedOnMissingHdau = true
        }
        auxMock.omitBundleIDsInKmutilCreate = []
        let auxAfterFail = try Data(contentsOf: installedAuxKC)
        check("rebuildAuxKC fails closed and leaves existing AuxKC untouched when kmutil inspect omits org.garnet.hdau",
              rebuildFailedOnMissingHdau && auxBeforeFail == auxAfterFail)

        // 1c. Uninstall cleans GarnetHDAU.kext, OpenCL via /private/etc, AFMF, /Users/Shared/Garnet/cxroot-*, and empty /Library/Vulkan/implicit_layer.d
        let auxUninst = try SystemDiskInstaller.uninstall(
            options: UninstallOptions(removeDenylist: true, dryRun: false, allowNonRootSandbox: true),
            env: auxEnv
        )
        check("Uninstall removes GarnetHDAU.kext, OpenCL (/private/etc), AFMF manifests, cxroot-* mirrors, and AuxKC",
              auxUninst.executed
              && auxUninst.auxKCRemoved
              && !fm.fileExists(atPath: auxRoot.appendingPathComponent("Library/Extensions/GarnetHDAU.kext").path)
              && !fm.fileExists(atPath: installedOclLib.path)
              && !fm.fileExists(atPath: installedOclICD.path)
              && !fm.fileExists(atPath: installedOclCompiler.path)
              && !fm.fileExists(atPath: activeAFMFPrimary.path)
              && !fm.fileExists(atPath: auxRoot.appendingPathComponent("Library/Vulkan/implicit_layer.d").path)
              && !fm.fileExists(atPath: cxRootMirror.path)
              && !fm.fileExists(atPath: installedAuxKC.path))

        // 2. Cross-mode AuxKC -> BootKC upgrade: auto-removes legacy /L/E/Garnet*.kext, strips AuxKC (with & without foreign kexts), and prunes obsolete firmware blobs.
        let crossRoot = tempRoot.appendingPathComponent("cross-mode-bootkc-sysroot")
        try fm.createDirectory(at: crossRoot, withIntermediateDirectories: true)
        let crossFix = try buildSyntheticKCsAndPayload(root: crossRoot, iopciData: iopci)
        let crossGarnetPlistURL = crossFix.payloadDir.appendingPathComponent("Garnet.kext/Contents/Info.plist")
        var crossGarnetPlistObj = try PropertyListSerialization.propertyList(from: Data(contentsOf: crossGarnetPlistURL), options: [], format: nil) as! [String: Any]
        crossGarnetPlistObj["GarnetExternalFirmware"] = true
        try PropertyListSerialization.data(fromPropertyList: crossGarnetPlistObj, format: .xml, options: 0).write(to: crossGarnetPlistURL)
        let crossFwDir = crossFix.payloadDir.appendingPathComponent("firmware")
        try fm.createDirectory(at: crossFwDir, withIntermediateDirectories: true)
        try Data("fw-new-blob".utf8).write(to: crossFwDir.appendingPathComponent("psp_new.bin"))
        try Data("abcd  psp_new.bin\n".utf8).write(to: crossFwDir.appendingPathComponent("manifest.sha256"))
        try regenerateSHA256SUMS(at: crossFix.payloadDir)

        let crossMock = MockCommandRunner()
        let crossEnv = HostEnvironment(
            sysRoot: crossRoot,
            bootKCPath: "/kcs/BootKernelExtensions.kc",
            systemKCPath: "/kcs/SystemKernelExtensions.kc",
            runner: crossMock,
            effectiveUID: 501
        )
        // First install in AuxKC mode, seed obsolete firmware blob, then upgrade to BootKC mode (no foreign kexts).
        _ = try SystemDiskInstaller.install(
            payloadURL: crossFix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true, installMode: .auxkc),
            env: crossEnv
        )
        let staleFwDst = crossRoot.appendingPathComponent("Library/Application Support/Garnet/firmware/obsolete_v026.bin")
        try Data("stale-fw".utf8).write(to: staleFwDst)
        let crossBootResA = try SystemDiskInstaller.install(
            payloadURL: crossFix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true, installMode: .bootkc),
            env: crossEnv
        )
        check("AuxKC -> BootKC upgrade auto-removes legacy /L/E/Garnet{,HDAU,Accel}.kext, deletes Garnet-only AuxKC, and prunes obsolete firmware .bin",
              crossBootResA.executed
              && crossBootResA.legacyAuxKCKextsDetected
              && !fm.fileExists(atPath: crossRoot.appendingPathComponent("Library/Extensions/Garnet.kext").path)
              && !fm.fileExists(atPath: crossRoot.appendingPathComponent("Library/Extensions/GarnetHDAU.kext").path)
              && !fm.fileExists(atPath: crossRoot.appendingPathComponent("Library/Extensions/GarnetAccel.kext").path)
              && !fm.fileExists(atPath: crossRoot.appendingPathComponent("Library/KernelCollections/AuxiliaryKernelExtensions.kc").path)
              && !fm.fileExists(atPath: staleFwDst.path)
              && fm.fileExists(atPath: crossRoot.appendingPathComponent("Library/Application Support/Garnet/firmware/psp_new.bin").path))

        // Case B: AuxKC -> BootKC upgrade WITH a foreign AuxKC kext preserves foreign kext and strips Garnet bundle IDs.
        let foreignExtURL = crossRoot.appendingPathComponent("Library/Extensions/VirtualSMC.kext")
        try fm.createDirectory(at: foreignExtURL, withIntermediateDirectories: true)
        let crossAuxKCURL = crossRoot.appendingPathComponent("Library/KernelCollections/AuxiliaryKernelExtensions.kc")
        try fm.createDirectory(at: crossAuxKCURL.deletingLastPathComponent(), withIntermediateDirectories: true)
        try Data("seed-foreign-auxkc".utf8).write(to: crossAuxKCURL)
        crossMock.foreignAuxKexts = [("as.vit9696.VirtualSMC", "/Library/Extensions/VirtualSMC.kext")]
        _ = try SystemDiskInstaller.install(
            payloadURL: crossFix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true, installMode: .auxkc),
            env: crossEnv
        )
        let crossBootResB = try SystemDiskInstaller.install(
            payloadURL: crossFix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true, installMode: .bootkc),
            env: crossEnv
        )
        let strippedAuxRaw = (try? String(contentsOf: crossRoot.appendingPathComponent("Library/KernelCollections/AuxiliaryKernelExtensions.kc"), encoding: .utf8)) ?? ""
        check("AuxKC -> BootKC upgrade with foreign AuxKC kext strips Garnet IDs and preserves foreign kext",
              crossBootResB.executed
              && crossBootResB.legacyAuxKCKextsDetected
              && crossBootResB.preservedForeignAuxKexts.count == 1
              && !fm.fileExists(atPath: crossRoot.appendingPathComponent("Library/Extensions/GarnetHDAU.kext").path)
              && strippedAuxRaw.contains("as.vit9696.VirtualSMC")
              && !strippedAuxRaw.contains("org.garnet.driver")
              && !strippedAuxRaw.contains("org.garnet.hdau")
              && !strippedAuxRaw.contains("org.garnet.accel"))

        // 3. OpenCoreValidator: SMCGarnetGPU auto-stage/upgrade, bootKCHdauInstalledPath, BootKC->AuxKC kext removal,
        //    updatedBootArgs kill-switch preservation, restore --strip-only wildcard & legacy kexts, rollback safety,
        //    and BootKC mixed-generation / un-installed Data-volume guard.
        let ocPayload = tempRoot.appendingPathComponent("oc-hardening-payload")
        func writeKextBundle(at url: URL, bid: String, exec: String, ver: String = "0.2.7b1", extraXML: String = "", body: String = "bin") throws {
            try fm.createDirectory(at: url.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
            let plist = """
            <?xml version="1.0" encoding="UTF-8"?>
            <plist version="1.0"><dict>
            <key>CFBundleIdentifier</key><string>\(bid)</string>
            <key>CFBundleExecutable</key><string>\(exec)</string>
            <key>CFBundleVersion</key><string>\(ver)</string>
            <key>CFBundleShortVersionString</key><string>\(ver)</string>
            \(extraXML)
            </dict></plist>
            """
            try Data(plist.utf8).write(to: url.appendingPathComponent("Contents/Info.plist"))
            try Data(body.utf8).write(to: url.appendingPathComponent("Contents/MacOS/\(exec)"))
        }
        try writeKextBundle(at: ocPayload.appendingPathComponent("optional/GarnetPCIBarCompat.kext"), bid: "org.garnet.pcibarcompat", exec: "GarnetPCIBarCompat")
        try writeKextBundle(at: ocPayload.appendingPathComponent("optional/AMFIAnchor.kext"), bid: "org.b00t0x.AMFIAnchor", exec: "AMFIAnchor", ver: "0.1.0")
        try writeDummyAnchorInjector(at: ocPayload.appendingPathComponent("optional/GarnetAnchorInjector.kext"), skidHex: "11223344556677889900aabbccddeeff00112233")
        try makeSyntheticPE32PlusEFI().write(to: ocPayload.appendingPathComponent("optional/GarnetRecover.efi"))
        let bootKCXML = "<key>GarnetBootKCLateBind</key><true/><key>GarnetBuildUUID</key><string>0123456789abcdef0123456789abcdef</string>"
        try writeKextBundle(at: ocPayload.appendingPathComponent("optional/bootkc/Garnet.kext"), bid: "org.garnet.driver", exec: "Garnet", extraXML: bootKCXML)
        try writeKextBundle(at: ocPayload.appendingPathComponent("optional/bootkc/GarnetHDAU.kext"), bid: "org.garnet.hdau", exec: "GarnetHDAU", extraXML: bootKCXML)
        try writeKextBundle(at: ocPayload.appendingPathComponent("optional/bootkc/GarnetAccel.kext"), bid: "org.garnet.accel", exec: "GarnetAccel", extraXML: bootKCXML)
        let smcLibsXML = "<key>OSBundleLibraries</key><dict><key>as.vit9696.Lilu</key><string>1.6.0</string><key>as.vit9696.VirtualSMC</key><string>1.3.0</string></dict>"
        try writeKextBundle(at: ocPayload.appendingPathComponent("optional/SMCGarnetGPU.kext"), bid: "org.garnet.smc", exec: "SMCGarnetGPU", extraXML: smcLibsXML, body: "smc-v027")
        try Data("GARNET_VERSION=0.2.7b1\nBUILD_UTC=2026-12-16T00:00:00Z\n".utf8).write(to: ocPayload.appendingPathComponent("MANIFEST.txt"))

        let efiA = tempRoot.appendingPathComponent("efi-hardening-a")
        let ocDirA = efiA.appendingPathComponent("EFI/OC")
        let kextsDirA = ocDirA.appendingPathComponent("Kexts")
        try fm.createDirectory(at: kextsDirA, withIntermediateDirectories: true)
        try writeKextBundle(at: kextsDirA.appendingPathComponent("Lilu.kext"), bid: "as.vit9696.Lilu", exec: "Lilu", ver: "1.7.2")
        let cfgA = ocDirA.appendingPathComponent("config.plist")
        try writePlist(makeOCPlist(
            exts: [("Lilu.kext", true), ("VirtualSMC.kext", true)],
            bootArgs: "-v keepsyms=1 garnet-apps-all garnet-dual-display=1 garnet-multi-display=1 garnet-hdmi-frl=1 garnet-vrr=0 garnet-metal-disp=0"
        ), to: cfgA)

        // 3a. BootKC configure with Lilu+VirtualSMC auto-stages SMCGarnetGPU after VirtualSMC, populates bootKCHdauInstalledPath & smcGarnetInstalledPath,
        //     preserves user kill-switches, strips retired/redundant flags, and emits BootKC Data-volume guard warning when env has no GarnetMetal.bundle.
        let guardRoot = tempRoot.appendingPathComponent("bootkc-guard-sysroot")
        try fm.createDirectory(at: guardRoot, withIntermediateDirectories: true)
        let guardEnv = HostEnvironment(sysRoot: guardRoot, runner: MockCommandRunner(), effectiveUID: 501)
        let bootCfgRes = try OpenCoreValidator.configure(
            targetURL: efiA,
            mode: .full,
            amfiMode: .anchor,
            payloadURL: ocPayload,
            installMode: .bootkc,
            keepFsSipUnlockedForInstall: false,
            env: guardEnv
        )
        let bootRootPlist = try PropertyListSerialization.propertyList(from: Data(contentsOf: cfgA), options: [], format: nil) as? [String: Any] ?? [:]
        let bootKernelAdd = ((bootRootPlist["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
        let vsmcIdx = bootKernelAdd.firstIndex(where: { ($0["BundlePath"] as? String) == "VirtualSMC.kext" })
        let smcIdx = bootKernelAdd.firstIndex(where: { ($0["BundlePath"] as? String) == "SMCGarnetGPU.kext" && ($0["Enabled"] as? Bool) == true })
        let bootArgsOut = ((((bootRootPlist["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any])?["boot-args"] as? String) ?? ""
        let bootToks = Set(bootArgsOut.split(whereSeparator: { $0.isWhitespace }).map(String.init))
        check("BootKC configure auto-stages SMCGarnetGPU after VirtualSMC, reports bootKCHdauInstalledPath + smcGarnetInstalledPath, preserves kill-switches, strips retired tokens, and warns on missing Data-volume install",
              bootCfgRes.report.valid
              && bootCfgRes.bootKCHdauInstalledPath == kextsDirA.appendingPathComponent("GarnetHDAU.kext").path
              && bootCfgRes.smcGarnetInstalledPath == kextsDirA.appendingPathComponent("SMCGarnetGPU.kext").path
              && vsmcIdx != nil && smcIdx == vsmcIdx! + 1
              && fm.fileExists(atPath: kextsDirA.appendingPathComponent("SMCGarnetGPU.kext/Contents/MacOS/SMCGarnetGPU").path)
              && bootToks.contains("garnet-vrr=0")
              && bootToks.contains("garnet-metal-disp=0")
              && !bootToks.contains("garnet-apps-all")
              && !bootToks.contains("garnet-dual-display=1")
              && !bootToks.contains("garnet-multi-display=1")
              && !bootToks.contains("garnet-hdmi-frl=1")
              && bootCfgRes.report.findings.contains(where: { $0.severity == .warn && $0.keyPath == "System.BootKC[DataVolume]" }))

        // 3b. Mixed-generation version mismatch + legacy /L/E/GarnetHDAU.kext warnings in BootKC configure guard.
        try fm.createDirectory(at: guardRoot.appendingPathComponent("Library/GPUBundles/GarnetMetal.bundle"), withIntermediateDirectories: true)
        try fm.createDirectory(at: guardRoot.appendingPathComponent("Library/Application Support/Garnet/native"), withIntermediateDirectories: true)
        try Data("GARNET_VERSION=0.2.6b3\nBUILD_UTC=2026-12-01T00:00:00Z\n".utf8)
            .write(to: guardRoot.appendingPathComponent("Library/Application Support/Garnet/native/MANIFEST.txt"))
        try fm.createDirectory(at: guardRoot.appendingPathComponent("Library/Extensions/GarnetHDAU.kext"), withIntermediateDirectories: true)
        let mixedRes = try OpenCoreValidator.configure(
            targetURL: efiA,
            mode: .full,
            amfiMode: .anchor,
            payloadURL: ocPayload,
            installMode: .bootkc,
            keepFsSipUnlockedForInstall: false,
            env: guardEnv
        )
        check("BootKC configure guard warns on mixed-generation Data-volume version mismatch and legacy /L/E/GarnetHDAU.kext",
              mixedRes.report.findings.contains(where: { $0.severity == .warn && $0.keyPath == "System.BootKC[VersionMismatch]" })
              && mixedRes.report.findings.contains(where: { $0.severity == .warn && $0.keyPath == "System.BootKC[LegacyAuxKC]" }))

        // 3c. Switching BootKC -> AuxKC deletes orphaned EFI/OC/Kexts/{Garnet,GarnetHDAU,GarnetAccel}.kext from ESP.
        let auxSwitchRes = try OpenCoreValidator.configure(
            targetURL: efiA,
            mode: .full,
            amfiMode: .anchor,
            payloadURL: ocPayload,
            installMode: .auxkc
        )
        check("Switching BootKC -> AuxKC removes orphaned BootKC kext bundles from EFI/OC/Kexts/",
              auxSwitchRes.report.valid
              && !fm.fileExists(atPath: kextsDirA.appendingPathComponent("Garnet.kext").path)
              && !fm.fileExists(atPath: kextsDirA.appendingPathComponent("GarnetHDAU.kext").path)
              && !fm.fileExists(atPath: kextsDirA.appendingPathComponent("GarnetAccel.kext").path))

        // 3d. SMCGarnetGPU upgrade without VirtualSMC replaces ESP bundle and keeps Enabled = false.
        let efiB = tempRoot.appendingPathComponent("efi-hardening-smc-upgrade")
        let ocDirB = efiB.appendingPathComponent("EFI/OC")
        let kextsDirB = ocDirB.appendingPathComponent("Kexts")
        try fm.createDirectory(at: kextsDirB, withIntermediateDirectories: true)
        try writeKextBundle(at: kextsDirB.appendingPathComponent("SMCGarnetGPU.kext"), bid: "org.garnet.smc", exec: "SMCGarnetGPU", ver: "0.2.6b3", extraXML: smcLibsXML, body: "smc-old-026")
        let cfgB = ocDirB.appendingPathComponent("config.plist")
        try writePlist(makeOCPlist(exts: [("SMCGarnetGPU.kext", true)]), to: cfgB)
        let smcUpgRes = try OpenCoreValidator.configure(
            targetURL: efiB,
            mode: .full,
            amfiMode: .legacy,
            payloadURL: ocPayload,
            installMode: .auxkc
        )
        let smcBRoot = try PropertyListSerialization.propertyList(from: Data(contentsOf: cfgB), options: [], format: nil) as? [String: Any] ?? [:]
        let smcBAdd = ((smcBRoot["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
        let smcBEntry = smcBAdd.first(where: { ($0["BundlePath"] as? String) == "SMCGarnetGPU.kext" })
        let upgradedSMCBody = try String(contentsOf: kextsDirB.appendingPathComponent("SMCGarnetGPU.kext/Contents/MacOS/SMCGarnetGPU"), encoding: .utf8)
        check("Pre-existing SMCGarnetGPU.kext without Lilu+VirtualSMC is upgraded on ESP and forced Enabled=false",
              smcUpgRes.report.valid
              && smcUpgRes.smcGarnetInstalledPath != nil
              && upgradedSMCBody == "smc-v027"
              && (smcBEntry?["Enabled"] as? Bool) == false)

        // 3e. restore --strip-only strips ALL garnet* tokens and removes legacy RDNA4*/Navi48*.kext entries & dirs.
        let efiStrip = tempRoot.appendingPathComponent("efi-strip-legacy")
        let ocDirStrip = efiStrip.appendingPathComponent("EFI/OC")
        let kextsDirStrip = ocDirStrip.appendingPathComponent("Kexts")
        try fm.createDirectory(at: kextsDirStrip, withIntermediateDirectories: true)
        try writeKextBundle(at: kextsDirStrip.appendingPathComponent("RDNA4Bringup.kext"), bid: "com.rdna4.bringup", exec: "RDNA4Bringup")
        try writeKextBundle(at: kextsDirStrip.appendingPathComponent("Navi48Accel.kext"), bid: "com.navi48.accelprobe", exec: "Navi48Accel")
        let cfgStrip = ocDirStrip.appendingPathComponent("config.plist")
        try writePlist(makeOCPlist(
            exts: [("Lilu.kext", true), ("RDNA4Bringup.kext", true), ("Navi48Accel.kext", true)],
            bootArgs: "-v alcid=11 garnet garnet=0 garnet-future-flag=1 garnet-hdmi-frl=0 rdna4-old=1"
        ), to: cfgStrip)
        let stripLegacyRes = try OpenCoreValidator.restore(targetURL: efiStrip, stripOnly: true)
        let strippedPlist = try PropertyListSerialization.propertyList(from: Data(contentsOf: cfgStrip), options: [], format: nil) as? [String: Any] ?? [:]
        let strippedAdd = ((strippedPlist["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
        let strippedArgs = ((((strippedPlist["NVRAM"] as? [String: Any])?["Add"] as? [String: Any])?[OpenCoreValidator.nvramBootGUID] as? [String: Any])?["boot-args"] as? String) ?? ""
        let strippedToks = Set(strippedArgs.split(whereSeparator: { $0.isWhitespace }).map(String.init))
        check("OC restore --strip-only strips all garnet* tokens and removes legacy RDNA4*/Navi48*.kext entries & bundles",
              stripLegacyRes.stripOnly
              && strippedToks == Set(["-v", "alcid=11"])
              && strippedAdd.count == 1 && (strippedAdd[0]["BundlePath"] as? String) == "Lilu.kext"
              && !fm.fileExists(atPath: kextsDirStrip.appendingPathComponent("RDNA4Bringup.kext").path)
              && !fm.fileExists(atPath: kextsDirStrip.appendingPathComponent("Navi48Accel.kext").path))

        // 3f. EFI rollback safety: if rollback fails to remove a read-only staged kext dir, configure surfaces INCOMPLETE ROLLBACK and preserves stageBackupDir.
        let roPayload = tempRoot.appendingPathComponent("oc-ro-rollback-payload")
        let roCompatDir = roPayload.appendingPathComponent("optional/GarnetPCIBarCompat.kext")
        try writeKextBundle(at: roCompatDir, bid: "org.garnet.pcibarcompat", exec: "GarnetPCIBarCompat")
        try Data("not-an-efi-binary".utf8).write(to: roPayload.appendingPathComponent("optional/GarnetRecover.efi"))
        let roCompatContents = roCompatDir.appendingPathComponent("Contents")
        try fm.setAttributes([.posixPermissions: 0o555], ofItemAtPath: roCompatContents.path)
        let efiRO = tempRoot.appendingPathComponent("efi-ro-rollback")
        let ocDirRO = efiRO.appendingPathComponent("EFI/OC")
        let kextsDirRO = ocDirRO.appendingPathComponent("Kexts")
        try fm.createDirectory(at: kextsDirRO, withIntermediateDirectories: true)
        try writeKextBundle(at: kextsDirRO.appendingPathComponent("GarnetPCIBarCompat.kext"), bid: "org.garnet.pcibarcompat", exec: "GarnetPCIBarCompat", body: "orig-compat")
        let cfgRO = ocDirRO.appendingPathComponent("config.plist")
        try writePlist(makeOCPlist(), to: cfgRO)
        var rollbackErrText = ""
        do {
            _ = try OpenCoreValidator.configure(
                targetURL: efiRO,
                mode: .full,
                amfiMode: .legacy,
                payloadURL: roPayload,
                installMode: .auxkc
            )
        } catch {
            rollbackErrText = "\(error)"
        }
        // Restore writable perms so tempRoot cleanup succeeds cleanly
        let stagedROContents = kextsDirRO.appendingPathComponent("GarnetPCIBarCompat.kext/Contents")
        try? fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: stagedROContents.path)
        try? fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: roCompatContents.path)
        var preservedBackupDirExists = false
        if let start = rollbackErrText.range(of: "preserved original EFI artifact backups at "),
           let end = rollbackErrText.range(of: "; rollback errors:", range: start.upperBound..<rollbackErrText.endIndex) {
            let bakPath = String(rollbackErrText[start.upperBound..<end.lowerBound])
            preservedBackupDirExists = fm.fileExists(atPath: bakPath)
            try? fm.removeItem(atPath: bakPath)
        }
        if geteuid() != 0 {
            check("OpenCoreValidator.configure surfaces INCOMPLETE ROLLBACK and preserves backup dir when rollback cannot restore an EFI artifact",
                  rollbackErrText.contains("INCOMPLETE ROLLBACK")
                  && !rollbackErrText.contains("restored original EFI files")
                  && preservedBackupDirExists)
        }

        // 4. Loaded kext UUID mismatch covers org.garnet.hdau and org.garnet.accel in addition to org.garnet.driver.
        let uuidRoot = tempRoot.appendingPathComponent("uuid-hdau-accel-root")
        try fm.createDirectory(at: uuidRoot, withIntermediateDirectories: true)
        let uuidFix = try buildSyntheticKCsAndPayload(root: uuidRoot, iopciData: iopci)
        let drvBytes: [UInt8] = [0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x47, 0x00, 0x80, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07]
        let hdauExpectedBytes: [UInt8] = [0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x47, 0x00, 0x80, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17]
        let accelExpectedBytes: [UInt8] = [0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x47, 0x00, 0x80, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27]
        let bootKCUUIDDir = uuidFix.payloadDir.appendingPathComponent("optional/bootkc")
        for (b, e, bytes) in [
            ("Garnet.kext", "Garnet", drvBytes),
            ("GarnetHDAU.kext", "GarnetHDAU", hdauExpectedBytes),
            ("GarnetAccel.kext", "GarnetAccel", accelExpectedBytes)
        ] {
            let mDir = bootKCUUIDDir.appendingPathComponent("\(b)/Contents/MacOS")
            try fm.createDirectory(at: mDir, withIntermediateDirectories: true)
            try makeMinimalMachOWithUUID(bytes).write(to: mDir.appendingPathComponent(e))
        }
        let drvUUID = "10203040-5060-4700-8001-020304050607"
        let staleHdauUUID = "AAAAAAAA-BBBB-4CCC-8DDD-EEEEEEEEEEEE"
        let staleAccelUUID = "FFFFFFFF-1111-4222-8333-444444444444"
        let uuidMock = MockCommandRunner()
        uuidMock.kmutilLoaded = """
          101 1 0xffffff7f95c00000 0x1000 0x1000 org.garnet.driver (0.2.7) \(drvUUID) <1>
          102 1 0xffffff7f95d00000 0x1000 0x1000 org.garnet.hdau (0.2.7) \(staleHdauUUID) <1>
          103 1 0xffffff7f95e00000 0x1000 0x1000 org.garnet.accel (0.2.7) \(staleAccelUUID) <1>
        """
        let uuidEnv = HostEnvironment(
            sysRoot: uuidRoot,
            bootKCPath: "/kcs/BootKernelExtensions.kc",
            systemKCPath: "/kcs/SystemKernelExtensions.kc",
            runner: uuidMock,
            effectiveUID: 501
        )
        let uuidPF = PreflightChecker.run(env: uuidEnv, payloadURL: uuidFix.payloadDir, installMode: .bootkc)
        let uuidCheckItem = uuidPF.checks.first(where: { $0.name == "Loaded Kernel Driver" })
        let uuidState = DiagnosticsManager.inspectInstalledGPUBundleState(env: uuidEnv, payloadURL: uuidFix.payloadDir, installMode: .bootkc)
        check("Loaded kext UUID mismatch check detects stale org.garnet.hdau and org.garnet.accel even when org.garnet.driver matches",
              uuidCheckItem?.level == "WARN"
              && (uuidCheckItem?.detail.contains("GarnetHDAU.kext") ?? false)
              && (uuidCheckItem?.detail.contains("GarnetAccel.kext") ?? false)
              && uuidState.driverKextMatchesPayload == false
              && uuidState.mismatchedLoadedKexts.count == 2)

        // 7. CLI parseOCModes auto-detects BootKC on a BootKC host, honors explicit overrides, and rejects conflicts.
        let ocModeRoot = tempRoot.appendingPathComponent("oc-cli-mode-autodetect")
        try fm.createDirectory(at: ocModeRoot, withIntermediateDirectories: true)
        let ocModeMock = MockCommandRunner()
        ocModeMock.garnetDriverIoreg = "\"Garnet,BootState\" = \"ARMED\"\n\"Garnet,BootKCLateBind\" = \"armed\""
        let ocModeEnv = HostEnvironment(sysRoot: ocModeRoot, runner: ocModeMock, effectiveUID: 501)
        let ocDefaultOnBootKC = try SystemDiskInstaller.resolveCLIOCModes(
            rawMode: nil, rawBar: nil, rawInstallMode: nil, env: ocModeEnv
        )
        let ocExplicitAuxOnBootKC = try SystemDiskInstaller.resolveCLIOCModes(
            rawMode: nil, rawBar: "small", rawInstallMode: nil, explicitAuxKC: true, env: ocModeEnv
        )
        var ocConflictThrew = false
        do {
            _ = try SystemDiskInstaller.resolveCLIOCModes(
                rawMode: nil, rawBar: nil, rawInstallMode: nil, explicitBootKC: true, explicitAuxKC: true, env: ocModeEnv
            )
        } catch { ocConflictThrew = true }
        check("resolveCLIOCModes auto-detects BootKC on a BootKC host, honors explicit overrides, and rejects conflicting flags",
              ocDefaultOnBootKC.installMode == .bootkc
              && ocDefaultOnBootKC.autoDetectedInstallMode
              && ocDefaultOnBootKC.mode == .full
              && ocExplicitAuxOnBootKC.installMode == .auxkc
              && !ocExplicitAuxOnBootKC.autoDetectedInstallMode
              && ocExplicitAuxOnBootKC.mode == .modeSmall
              && ocConflictThrew)

        // 8. Quarantine xattr stripping on installed files & backup pruning (keep 3 most recent install-* snapshots).
        let qRoot = tempRoot.appendingPathComponent("quarantine-and-prune-sysroot")
        try fm.createDirectory(at: qRoot, withIntermediateDirectories: true)
        let qFix = try buildSyntheticKCsAndPayload(root: qRoot, iopciData: iopci)
        let qOclDir = qFix.payloadDir.appendingPathComponent("optional/opencl")
        try fm.createDirectory(at: qOclDir, withIntermediateDirectories: true)
        let qOclLib = qOclDir.appendingPathComponent("libgarnetopencl.dylib")
        let qOclICD = qOclDir.appendingPathComponent("garnet.icd")
        try Data("ocl-dylib".utf8).write(to: qOclLib)
        try Data("/usr/local/lib/libgarnetopencl.dylib\n".utf8).write(to: qOclICD)
        let qAfmfDir = qFix.payloadDir.appendingPathComponent("optional/afmf")
        try fm.createDirectory(at: qAfmfDir, withIntermediateDirectories: true)
        let qAfmfLib = qAfmfDir.appendingPathComponent("libgarnet_afmf_layer.dylib")
        let qAfmfJson = qAfmfDir.appendingPathComponent("garnet_afmf_layer.json")
        try Data("afmf-dylib".utf8).write(to: qAfmfLib)
        try Data("{\"file_format_version\":\"1.0.0\",\"layer\":{\"name\":\"VK_LAYER_GARNET_afmf\",\"type\":\"GLOBAL\",\"library_path\":\"/usr/local/lib/libgarnet_afmf_layer.dylib\",\"api_version\":\"1.3.0\",\"implementation_version\":\"1\",\"description\":\"Garnet AFMF\",\"disable_environment\":{\"GARNET_AFMF\":\"0\"}}}\n".utf8).write(to: qAfmfJson)
        try regenerateSHA256SUMS(at: qFix.payloadDir)

        #if canImport(Darwin)
        let qVal = "0081;65a00000;Safari;12345678-1234-1234-1234-1234567890AB"
        qVal.withCString { cstr in
            let len = strlen(cstr)
            _ = setxattr(qOclLib.path, "com.apple.quarantine", cstr, len, 0, XATTR_NOFOLLOW)
            _ = setxattr(qOclICD.path, "com.apple.quarantine", cstr, len, 0, XATTR_NOFOLLOW)
            _ = setxattr(qAfmfJson.path, "com.apple.quarantine", cstr, len, 0, XATTR_NOFOLLOW)
        }
        #endif
        let qBackupsRoot = qRoot.appendingPathComponent("Library/Application Support/Garnet/backups")
        try fm.createDirectory(at: qBackupsRoot, withIntermediateDirectories: true)
        for oldName in [
            "install-2026-01-01T000001Z-aaa001",
            "install-2026-01-02T000002Z-aaa002",
            "install-2026-01-03T000003Z-aaa003",
            "install-2026-01-04T000004Z-aaa004",
            "uninstall-2026-01-01T000000Z-keep01"
        ] {
            try fm.createDirectory(at: qBackupsRoot.appendingPathComponent(oldName), withIntermediateDirectories: true)
        }
        let qMock = MockCommandRunner()
        let qEnv = HostEnvironment(
            sysRoot: qRoot,
            bootKCPath: "/kcs/BootKernelExtensions.kc",
            systemKCPath: "/kcs/SystemKernelExtensions.kc",
            runner: qMock,
            effectiveUID: 501
        )
        _ = try SystemDiskInstaller.install(
            payloadURL: qFix.payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true, installMode: .auxkc),
            env: qEnv
        )
        #if canImport(Darwin)
        let installedQOclLib = qRoot.appendingPathComponent("usr/local/lib/libgarnetopencl.dylib").path
        let installedQOclICD = qRoot.appendingPathComponent("etc/OpenCL/vendors/garnet.icd").path
        let installedQAfmf = qRoot.appendingPathComponent("Library/Vulkan/implicit_layer.d/garnet_afmf_layer.json").path
        let quarantineCleared = (getxattr(installedQOclLib, "com.apple.quarantine", nil, 0, 0, XATTR_NOFOLLOW) == -1)
            && (getxattr(installedQOclICD, "com.apple.quarantine", nil, 0, 0, XATTR_NOFOLLOW) == -1)
            && (getxattr(installedQAfmf, "com.apple.quarantine", nil, 0, 0, XATTR_NOFOLLOW) == -1)
        #else
        let quarantineCleared = true
        #endif
        let remainingBackups = (try? fm.contentsOfDirectory(atPath: qBackupsRoot.path)) ?? []
        let remainingInstallBackups = remainingBackups.filter { $0.hasPrefix("install-") }
        check("Installer strips com.apple.quarantine xattr on installed outputs and prunes old install-* backups keeping 3 newest",
              quarantineCleared
              && remainingInstallBackups.count == 3
              && !remainingInstallBackups.contains("install-2026-01-01T000001Z-aaa001")
              && !remainingInstallBackups.contains("install-2026-01-02T000002Z-aaa002")
              && remainingInstallBackups.contains("install-2026-01-03T000003Z-aaa003")
              && remainingInstallBackups.contains("install-2026-01-04T000004Z-aaa004")
              && remainingBackups.contains("uninstall-2026-01-01T000000Z-keep01"))

        // 9. Full-BAR macOS Software Update warning mentions ResizeAppleGpuBars=-1, --bar small, and GarnetRecover.efi.
        check("PreflightChecker.macOSUpdateWarning warns Full-BAR users to switch to Small-BAR before macOS updates",
              PreflightChecker.macOSUpdateWarning.contains("ResizeAppleGpuBars=-1")
              && PreflightChecker.macOSUpdateWarning.contains("--bar small")
              && PreflightChecker.macOSUpdateWarning.contains("GarnetRecover.efi"))

        // 10. SMCGarnetGPU version guard refuses to auto-enable when VirtualSMC.kext on ESP is below 1.3.8.
        let oldSmcESP = tempRoot.appendingPathComponent("oc-old-vsmc-esp")
        let oldSmcOC = oldSmcESP.appendingPathComponent("EFI/OC")
        let oldSmcKexts = oldSmcOC.appendingPathComponent("Kexts")
        try fm.createDirectory(at: oldSmcKexts, withIntermediateDirectories: true)
        try writeKextBundle(at: oldSmcKexts.appendingPathComponent("Lilu.kext"), bid: "as.vit9696.Lilu", exec: "Lilu", ver: "1.7.2")
        try writeKextBundle(at: oldSmcKexts.appendingPathComponent("VirtualSMC.kext"), bid: "as.vit9696.VirtualSMC", exec: "VirtualSMC", ver: "1.3.5")
        let oldSmcCfg = oldSmcOC.appendingPathComponent("config.plist")
        try writePlist(makeOCPlist(
            exts: [("Lilu.kext", true), ("VirtualSMC.kext", true)],
            bootArgs: "-v keepsyms=1"
        ), to: oldSmcCfg)
        let oldSmcRes = try OpenCoreValidator.configure(
            targetURL: oldSmcESP,
            mode: .full,
            amfiMode: .anchor,
            payloadURL: ocPayload,
            installMode: .bootkc,
            keepFsSipUnlockedForInstall: true
        )
        let oldSmcRoot = try PropertyListSerialization.propertyList(from: Data(contentsOf: oldSmcCfg), options: [], format: nil) as? [String: Any]
        let oldSmcAdd = ((oldSmcRoot?["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
        let oldSmcEnabled = oldSmcAdd.first(where: { ($0["BundlePath"] as? String) == "SMCGarnetGPU.kext" })?["Enabled"] as? Bool
        let hasOldVsmcWarn = oldSmcRes.report.findings.contains(where: {
            $0.severity == .warn && $0.keyPath == "Kernel.Add[SMCGarnetGPU]" && $0.message.contains("VirtualSMC.kext 1.3.5")
        })
        check("OpenCoreValidator.configure refuses to auto-enable SMCGarnetGPU.kext when VirtualSMC.kext < 1.3.8 and emits warning",
              oldSmcEnabled != true && hasOldVsmcWarn)

        // 11. StatusAndDiagnostics parses Garnet,Version / Garnet,Build and flags mismatch against installed MANIFEST.txt.
        let verRoot = tempRoot.appendingPathComponent("running-version-mismatch-sysroot")
        let verManifestDir = verRoot.appendingPathComponent("Library/Application Support/Garnet/native")
        try fm.createDirectory(at: verManifestDir, withIntermediateDirectories: true)
        try Data("FORMAT=garnet-delivery-v1\nGARNET_VERSION=0.2.7b1\n".utf8)
            .write(to: verManifestDir.appendingPathComponent("MANIFEST.txt"))
        let verMock = MockCommandRunner()
        verMock.garnetDriverIoreg = "\"Garnet,Version\" = \"0.2.6\"\n\"Garnet,Build\" = 206\n\"Garnet,BootState\" = \"ARMED\""
        let verEnv = HostEnvironment(sysRoot: verRoot, runner: verMock, effectiveUID: 501)
        let verMismatchRep = DiagnosticsManager.collectStatus(env: verEnv)
        verMock.garnetDriverIoreg = "\"Garnet,Version\" = \"0.2.7b1\"\n\"Garnet,Build\" = 207\n\"Garnet,BootState\" = \"ARMED\""
        let verMatchRep = DiagnosticsManager.collectStatus(env: verEnv)
        check("DiagnosticsManager.collectStatus parses Garnet,Version/Build and detects mismatch against installed MANIFEST.txt",
              verMismatchRep.loadedDriverVersion == "0.2.6"
              && verMismatchRep.loadedDriverBuild == 206
              && verMismatchRep.runningKextVersionMismatch
              && verMatchRep.loadedDriverVersion == "0.2.7b1"
              && verMatchRep.loadedDriverBuild == 207
              && !verMatchRep.runningKextVersionMismatch)
    }

    private static func writeSyntheticZinkGLBundle(
        at bundleURL: URL,
        bundleId: String = GarnetPaths.zinkGLBundleID,
        execName: String = GarnetPaths.zinkGLExecutableName,
        galliumName: String = "libgallium-27.0.0-devel.dylib"
    ) throws {
        let fm = FileManager.default
        let macOSDir = bundleURL.appendingPathComponent("Contents/MacOS")
        let resDir = bundleURL.appendingPathComponent("Contents/Resources")
        try fm.createDirectory(at: macOSDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: resDir, withIntermediateDirectories: true)
        let plist = """
        <?xml version="1.0" encoding="UTF-8"?>
        <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
        <plist version="1.0"><dict>
        <key>CFBundleIdentifier</key><string>\(bundleId)</string>
        <key>CFBundleExecutable</key><string>\(execName)</string>
        <key>CFBundleName</key><string>\(execName)</string>
        <key>CFBundlePackageType</key><string>BNDL</string>
        <key>CFBundleShortVersionString</key><string>0.3.0</string>
        </dict></plist>
        """
        try plist.write(to: bundleURL.appendingPathComponent("Contents/Info.plist"), atomically: true, encoding: .utf8)
        try Data("zink-gl-driver-exec\n".utf8).write(to: macOSDir.appendingPathComponent(execName))
        for resLib in ["libEGL.1.dylib", "libGLESv2.2.dylib", "libglfw.3.dylib", galliumName] {
            try Data("\(resLib)-fixture\n".utf8).write(to: resDir.appendingPathComponent(resLib))
        }
    }

    private static func runZinkGLBundleAndWhitelistTests(tempRoot: URL) throws {
        let fm = FileManager.default
        let root = tempRoot.appendingPathComponent("zink-gl-v2-bundle-tests")
        let fakeHome = root.appendingPathComponent("Users/tester")
        try fm.createDirectory(at: fakeHome, withIntermediateDirectories: true)

        // 1. Canonical GarnetPaths constants
        check("GarnetPaths defines canonical zinkGLBundlePath and openGLRoutingConfigPath",
              GarnetPaths.zinkGLBundlePath == "/Library/GPUBundles/GarnetZinkGLDriver.bundle"
              && GarnetPaths.openGLRoutingConfigPath == "/Library/Application Support/Garnet/opengl-routing.json")

        let mock = MockCommandRunner()
        mock.pciCompatIoreg = "\"GarnetPCIBarCompat,MatchMode\" = \"exact-uuid\""
        let env = HostEnvironment(
            sysRoot: root,
            runner: mock,
            effectiveUID: 501,
            userHomeDirectories: ["/Users/tester"]
        )

        // 2. Default whitelist mode without any config files on disk
        check("OpenGLRoutingManager defaults to whitelist mode when no config exists",
              OpenGLRoutingManager.effectiveRoutingMode(env: env) == .whitelist)
        check("Built-in whitelist allows PrismLauncher, Minecraft, Blender, and explicit LWJGL Java while falling back others",
              OpenGLRoutingManager.shouldUseZink(bundleId: "org.prismlauncher.PrismLauncher", env: env)
              && OpenGLRoutingManager.shouldUseZink(bundleId: "net.minecraft.client", env: env)
              && OpenGLRoutingManager.shouldUseZink(bundleId: "com.mojang.minecraftlauncher", env: env)
              && OpenGLRoutingManager.shouldUseZink(bundleId: "org.blenderfoundation.blender", env: env)
              && OpenGLRoutingManager.shouldUseZink(basename: "java", explicitLWJGLZink: true, env: env)
              && !OpenGLRoutingManager.shouldUseZink(basename: "java", explicitLWJGLZink: false, env: env)
              && !OpenGLRoutingManager.shouldUseZink(bundleId: "com.example.RandomOpenGLApp", env: env))

        // 3. Legacy v1 opengl-routing.json decoding & legacy opengl-denylist.json fallback
        let legacyV1Data = Data("{\"version\":1,\"enabled\":true,\"globalLWJGLEnabled\":false}".utf8)
        let decodedV1 = try JSONDecoder().decode(OpenGLRoutingConfig.self, from: legacyV1Data)
        check("OpenGLRoutingConfig decodes legacy v1 JSON with whitelist default and empty allowed/denied",
              decodedV1.version == 1 && decodedV1.enabled && !decodedV1.globalLWJGLEnabled
              && decodedV1.mode == .whitelist && decodedV1.allowed.isEmpty && decodedV1.denied.isEmpty)

        _ = try OpenGLRoutingManager.addDenylistTarget(
            "com.example.LegacyBrokenGL",
            scope: .system,
            env: env,
            timestamp: "2026-12-15T00:00:00Z"
        )
        check("Without v2 opengl-routing.json, legacy opengl-denylist.json engages backwards-compatible denylist mode",
              OpenGLRoutingManager.effectiveRoutingMode(env: env) == .denylist
              && !OpenGLRoutingManager.shouldUseZink(bundleId: "com.example.LegacyBrokenGL", env: env)
              && OpenGLRoutingManager.shouldUseZink(bundleId: "com.example.RandomOpenGLApp", env: env))

        // 4. Adding a custom whitelist entry upgrades opengl-routing.json to v2 whitelist mode
        let addWL = try OpenGLRoutingManager.addWhitelistTarget(
            "com.example.CustomOpenGLCAD",
            scope: .system,
            env: env,
            timestamp: "2026-12-15T00:01:00Z"
        )
        let cfgRaw = try Data(contentsOf: env.url(forSystemPath: GarnetPaths.openGLRoutingConfigPath))
        let cfgJSON = try JSONSerialization.jsonObject(with: cfgRaw) as? [String: Any]
        check("addWhitelistTarget persists v2 whitelist config and enables custom app while non-whitelisted apps fall back",
              (cfgJSON?["version"] as? Int) == 2
              && (cfgJSON?["mode"] as? String) == "whitelist"
              && addWL.entry.bundleId == "com.example.CustomOpenGLCAD"
              && OpenGLRoutingManager.effectiveRoutingMode(env: env) == .whitelist
              && OpenGLRoutingManager.shouldUseZink(bundleId: "com.example.CustomOpenGLCAD", env: env)
              && !OpenGLRoutingManager.shouldUseZink(bundleId: "com.example.RandomOpenGLApp", env: env))

        let remWL = try OpenGLRoutingManager.removeWhitelistTarget("com.example.CustomOpenGLCAD", scope: .system, env: env)
        check("removeWhitelistTarget removes custom whitelist entry cleanly",
              remWL.removed == 1
              && remWL.entries.isEmpty
              && !OpenGLRoutingManager.shouldUseZink(bundleId: "com.example.CustomOpenGLCAD", env: env))

        _ = try OpenGLRoutingManager.setRoutingMode(.denylist, scope: .system, env: env)
        check("setRoutingMode(.denylist) switches v2 routing config to denylist mode",
              OpenGLRoutingManager.effectiveRoutingMode(env: env) == .denylist
              && OpenGLRoutingManager.shouldUseZink(bundleId: "com.example.RandomOpenGLApp", env: env))
        _ = try OpenGLRoutingManager.setRoutingMode(.whitelist, scope: .system, env: env)

        // 4b. Explicit disabled opengl-routing.json stays disabled across setRoutingMode/addWhitelistTarget
        let disabledCfg = OpenGLRoutingConfig(version: 2, enabled: false, globalLWJGLEnabled: false, mode: .whitelist)
        try OpenGLRoutingManager.saveConfig(disabledCfg, env: env, scope: .system)
        _ = try OpenGLRoutingManager.addWhitelistTarget(
            "com.example.DisabledHostApp",
            scope: .system,
            env: env,
            timestamp: "2026-12-15T00:02:00Z"
        )
        let afterDisabledMode = try OpenGLRoutingManager.setRoutingMode(.denylist, scope: .system, env: env)
        check("addWhitelistTarget and setRoutingMode preserve explicit enabled=false on an existing config",
              !afterDisabledMode.enabled
              && !OpenGLRoutingManager.shouldUseZink(bundleId: "com.example.DisabledHostApp", env: env)
              && !OpenGLRoutingManager.shouldUseZink(bundleId: "com.example.RandomOpenGLApp", env: env))

        // 5. SystemDiskInstaller installs, hardens, verifies, and uninstalls GarnetZinkGLDriver.bundle
        let instRoot = root.appendingPathComponent("installer-sandbox")
        try fm.createDirectory(at: instRoot, withIntermediateDirectories: true)
        let iopci = makeIOPCIMachO(uuid: PCIBarCompatCheck.verifiedIOPCIFamilyUUIDs[0].uuid) { body, rel in
            populateValidIOPCIFunc(bytes: &body, textRel: rel, entryHdrOff: 0x3712E)
        }
        let kcFix = try buildSyntheticKCsAndPayload(root: instRoot, iopciData: iopci)
        let fpData = try Data(contentsOf: kcFix.payloadDir.appendingPathComponent("layout-fingerprint.json"))
        let fp = try JSONDecoder().decode(LayoutFingerprint.self, from: fpData)
        let payloadDir = root.appendingPathComponent("payload-zink-bundle")
        try makeCompleteReleasePayload(at: payloadDir, fingerprint: fp, version: "0.3.0")
        let zinkPayloadURL = payloadDir.appendingPathComponent(GarnetPaths.zinkGLPayloadRelPath)
        try writeSyntheticZinkGLBundle(at: zinkPayloadURL)
        try regenerateSHA256SUMS(at: payloadDir)

        let instEnv = HostEnvironment(
            sysRoot: instRoot,
            bootKCPath: "/kcs/BootKernelExtensions.kc",
            systemKCPath: "/kcs/SystemKernelExtensions.kc",
            runner: mock,
            effectiveUID: 501
        )
        let instRes = try SystemDiskInstaller.install(
            payloadURL: payloadDir,
            options: InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false, allowNonRootSandbox: true),
            env: instEnv
        )
        let installedBundle = instEnv.url(forSystemPath: GarnetPaths.zinkGLBundlePath)
        let installedExec = installedBundle.appendingPathComponent("Contents/MacOS/\(GarnetPaths.zinkGLExecutableName)")
        let installedPlist = installedBundle.appendingPathComponent("Contents/Info.plist")
        let execMode = (try? fm.attributesOfItem(atPath: installedExec.path)[.posixPermissions] as? NSNumber)?.intValue
        let plistMode = (try? fm.attributesOfItem(atPath: installedPlist.path)[.posixPermissions] as? NSNumber)?.intValue
        let compatLink = instEnv.url(forSystemPath: GarnetPaths.openglZinkShimDylibPath)
        let compatTarget = try? fm.destinationOfSymbolicLink(atPath: compatLink.path)
        let instStatus = OpenGLRoutingManager.collectStatus(env: instEnv)
        check("SystemDiskInstaller installs GarnetZinkGLDriver.bundle with 0755/0644 modes, /Library/Vulkan/gl compat symlinks, and v2 whitelist config",
              instRes.zinkGLBundleInstalled
              && fm.fileExists(atPath: installedExec.path)
              && execMode == 0o755 && plistMode == 0o644
              && compatTarget == GarnetPaths.zinkGLExecutablePath
              && instStatus.zinkBundleInstalled
              && instStatus.routingMode == .whitelist
              && instStatus.nativeRuntimeComplete)

        // 5b. Symlink inside payload GarnetZinkGLDriver.bundle is refused
        let badLinkPayload = root.appendingPathComponent("payload-zink-symlink")
        try fm.copyItem(at: payloadDir, to: badLinkPayload)
        try fm.createSymbolicLink(
            atPath: badLinkPayload.appendingPathComponent("\(GarnetPaths.zinkGLPayloadRelPath)/Contents/Resources/libEGL.dylib").path,
            withDestinationPath: "libEGL.1.dylib"
        )
        var threwBundleLink = false
        do {
            _ = try SystemDiskInstaller.install(
                payloadURL: badLinkPayload,
                options: InstallOptions(installVulkanICD: false, dryRun: true, verifyCodeSignatures: false, allowNonRootSandbox: true),
                env: instEnv
            )
        } catch {
            threwBundleLink = true
        }
        check("SystemDiskInstaller refuses symlinks inside GarnetZinkGLDriver.bundle payload", threwBundleLink)

        // 5c. Clean uninstall removes GarnetZinkGLDriver.bundle
        let unRes = try SystemDiskInstaller.uninstall(
            options: UninstallOptions(removeDenylist: false, dryRun: false, allowNonRootSandbox: true),
            env: instEnv
        )
        check("SystemDiskInstaller uninstall removes GarnetZinkGLDriver.bundle cleanly",
              unRes.executed && !fm.fileExists(atPath: installedBundle.path))

        // 5d. Symlinked destination /Library/GPUBundles/GarnetZinkGLDriver.bundle is refused on uninstall/install
        try fm.createDirectory(at: installedBundle.deletingLastPathComponent(), withIntermediateDirectories: true)
        try fm.createSymbolicLink(atPath: installedBundle.path, withDestinationPath: "/tmp")
        var threwDstSymlink = false
        do {
            _ = try SystemDiskInstaller.uninstall(
                options: UninstallOptions(removeDenylist: false, dryRun: true, allowNonRootSandbox: true),
                env: instEnv
            )
        } catch {
            threwDstSymlink = true
        }
        check("SystemDiskInstaller refuses symlinked destination GarnetZinkGLDriver.bundle", threwDstSymlink)
    }

    static func runBaselineRotationTests(tempRoot: URL) throws {
        let fm = FileManager.default
        func readRoot(_ url: URL) throws -> [String: Any] {
            try PropertyListSerialization.propertyList(from: Data(contentsOf: url), options: [], format: nil) as? [String: Any] ?? [:]
        }
        func serial(_ url: URL) throws -> String? {
            ((try readRoot(url))["PlatformInfo"] as? [String: String])?["SystemSerialNumber"]
        }
        func setSerial(_ value: String, _ url: URL) throws {
            var root = try readRoot(url)
            root["PlatformInfo"] = ["SystemSerialNumber": value]
            try writePlist(root, to: url)
        }
        func archives(_ dir: URL) -> [String] {
            ((try? fm.contentsOfDirectory(atPath: dir.path)) ?? [])
                .filter { $0.hasPrefix(OpenCoreValidator.baselineBackupFilename + ".") }.sorted()
        }
        func makeEFI(_ name: String) throws -> (oc: URL, cfg: URL, base: URL) {
            let oc = tempRoot.appendingPathComponent(name + "/EFI/OC")
            try fm.createDirectory(at: oc, withIntermediateDirectories: true)
            let cfg = oc.appendingPathComponent("config.plist")
            try writePlist(makeOCPlist(exts: [("Lilu.kext", true)], resizeApple: 0, resizeUefi: -1), to: cfg)
            try setSerial("ORIGINAL", cfg)
            return (oc, cfg, oc.appendingPathComponent(OpenCoreValidator.baselineBackupFilename))
        }

        // configure -> restore -> user edit -> configure -> restore keeps the edit.
        let a = try makeEFI("efi-baseline-refresh")
        _ = try OpenCoreValidator.configure(targetURL: a.cfg, mode: .modeSmall, payloadURL: nil)
        _ = try OpenCoreValidator.restore(targetURL: a.cfg)
        check("OC restore archives the baseline it used",
              !fm.fileExists(atPath: a.base.path) && archives(a.oc).count == 1)
        try setSerial("EDITED", a.cfg)
        let edited = try Data(contentsOf: a.cfg)
        _ = try OpenCoreValidator.configure(targetURL: a.cfg, mode: .modeSmall, payloadURL: nil)
        _ = try OpenCoreValidator.restore(targetURL: a.cfg)
        check("OC second configure/restore cycle returns to the user-edited config",
              (try? Data(contentsOf: a.cfg)) == edited)

        // Restored by other means (baseline left behind), then edited: baseline is rotated.
        let b = try makeEFI("efi-baseline-stale")
        let original = try Data(contentsOf: b.cfg)
        _ = try OpenCoreValidator.configure(targetURL: b.cfg, mode: .modeSmall, payloadURL: nil)
        try original.write(to: b.cfg)
        try setSerial("EDITED", b.cfg)
        let editedB = try Data(contentsOf: b.cfg)
        _ = try OpenCoreValidator.configure(targetURL: b.cfg, mode: .modeSmall, payloadURL: nil)
        check("OC configure refreshes a stale baseline and archives the old one",
              (try? Data(contentsOf: b.base)) == editedB && archives(b.oc).count == 1
              && (try? Data(contentsOf: b.oc.appendingPathComponent(archives(b.oc)[0]))) == original)

        // Reconfiguring a configured install keeps the baseline, even when no
        // Garnet kext or recovery tool entry was written (Small-BAR, no payload).
        try setSerial("CONFIGURED-EDIT", b.cfg)
        _ = try OpenCoreValidator.configure(targetURL: b.cfg, mode: .modeSmall, payloadURL: nil)
        check("OC reconfigure of a configured install leaves the baseline unchanged",
              (try? Data(contentsOf: b.base)) == editedB && archives(b.oc).count == 1)

        // At most 3 archives.
        for i in 0..<5 {
            try original.write(to: b.cfg)
            try setSerial("CYCLE-\(i)", b.cfg)
            _ = try OpenCoreValidator.configure(targetURL: b.cfg, mode: .modeSmall, payloadURL: nil)
        }
        check("OC keeps at most 3 archived baselines",
              archives(b.oc).count == 3 && (try? serial(b.base)) == "CYCLE-4")
        check("OC strip-only removes the configured marker",
              (try? { _ = try OpenCoreValidator.restore(targetURL: b.cfg, stripOnly: true)
                    return try readRoot(b.cfg)["#Garnet"] == nil }()) == true)

        // The migrator must not record a Garnet config as the baseline.
        let m = try makeEFI("efi-baseline-migrator")
        try writePlist(makeOCPlist(exts: [("Lilu.kext", true), ("Garnet.kext", true), ("GarnetPCIBarCompat.kext", true)]), to: m.cfg)
        _ = try BootKCMigrationRunner.prepareESPRecoverySlot(configURL: m.cfg, payloadURL: nil)
        let recorded = (((try readRoot(m.base))["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
        check("migrator strips Garnet entries before recording a baseline",
              recorded.map { ($0["BundlePath"] as? String) ?? "" } == ["Lilu.kext"])

        // A config that cannot be stripped is not recorded at all.
        let u = try makeEFI("efi-baseline-migrator-bad")
        try Data("not a plist".utf8).write(to: u.cfg)
        let unparsed = try BootKCMigrationRunner.prepareESPRecoverySlot(configURL: u.cfg, payloadURL: nil)
        check("migrator records no baseline when the config cannot be checked and says so",
              !fm.fileExists(atPath: u.base.path) && unparsed.baselineNote?.contains("No pre-Garnet baseline") == true)

    }

    static func runRestoreMissingKextTests(tempRoot: URL) throws {
        let fm = FileManager.default
        func enabled(_ url: URL) throws -> [String: Bool] {
            let root = try PropertyListSerialization.propertyList(from: Data(contentsOf: url), options: [], format: nil) as? [String: Any] ?? [:]
            let add = ((root["Kernel"] as? [String: Any])?["Add"] as? [[String: Any]]) ?? []
            return Dictionary(add.map { (($0["BundlePath"] as? String) ?? "", ($0["Enabled"] as? Bool) ?? false) },
                              uniquingKeysWith: { a, _ in a })
        }
        let oc = tempRoot.appendingPathComponent("efi-restore-missing/EFI/OC")
        try fm.createDirectory(at: oc, withIntermediateDirectories: true)
        let cfg = oc.appendingPathComponent("config.plist")
        let base = oc.appendingPathComponent(OpenCoreValidator.baselineBackupFilename)
        try writeESPKext("Lilu.kext", in: oc)
        try writeESPKext("NoExec.kext", in: oc, executable: false)
        try writeESPKext("Codeless.kext", in: oc, executable: false)
        try writePlist(makeOCPlist(
            exts: [("Lilu.kext", true), ("Foo.kext", true), ("NoExec.kext", true), ("Codeless.kext", true), ("GarnetPCIBarCompat.kext", true)],
            codelessKexts: ["Codeless.kext"], resizeApple: 0
        ), to: base)
        // Restore deletes this one, so the restored config must not enable it either.
        try writeESPKext("GarnetPCIBarCompat.kext", in: oc, bundleID: "org.garnet.pcibarcompat")
        try writePlist(makeOCPlist(), to: cfg)

        let res = try OpenCoreValidator.restore(targetURL: cfg)
        let state = try enabled(cfg)
        check("OC restore disables baseline kexts that are absent from the ESP and reports them",
              state == ["Lilu.kext": true, "Foo.kext": false, "NoExec.kext": false, "Codeless.kext": true, "GarnetPCIBarCompat.kext": false]
              && res.disabledKexts == ["Foo.kext", "NoExec.kext", "GarnetPCIBarCompat.kext"],
              detail: "\(state) \(res.disabledKexts)")

        let explicit = oc.appendingPathComponent("mine.plist")
        try writePlist(makeOCPlist(exts: [("Foo.kext", true)], resizeApple: 0), to: explicit)
        let explicitRes = try OpenCoreValidator.restore(targetURL: cfg, backupURL: explicit)
        check("OC restore applies the same check to an explicit backup",
              explicitRes.disabledKexts == ["Foo.kext"] && (try? enabled(cfg)) == ["Foo.kext": false])

        // A failure while deleting Garnet files puts the files and the config back.
        guard geteuid() != 0 else { return }
        let tools = oc.appendingPathComponent("Tools")
        try fm.createDirectory(at: tools, withIntermediateDirectories: true)
        try makeSyntheticPE32PlusEFI().write(to: tools.appendingPathComponent(OpenCoreValidator.recoverToolFilename))
        try writeESPKext("GarnetPCIBarCompat.kext", in: oc, bundleID: "org.garnet.pcibarcompat")
        try writePlist(makeOCPlist(), to: cfg)
        let before = try Data(contentsOf: cfg)
        try fm.setAttributes([.posixPermissions: 0o555], ofItemAtPath: tools.path)
        defer { try? fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: tools.path) }
        var message = ""
        do { _ = try OpenCoreValidator.restore(targetURL: cfg, backupURL: explicit) } catch { message = "\(error)" }
        check("OC restore rolls back config and EFI files when a removal fails",
              message.contains("restored original") && !message.contains("INCOMPLETE")
              && (try? Data(contentsOf: cfg)) == before
              && fm.fileExists(atPath: oc.appendingPathComponent("Kexts/GarnetPCIBarCompat.kext/Contents/MacOS/GarnetPCIBarCompat").path),
              detail: message)
    }

    private static func writeESPKext(
        _ name: String, in oc: URL, bundleID: String = "test.kext", executable: Bool = true
    ) throws {
        let fm = FileManager.default
        let contents = oc.appendingPathComponent("Kexts/\(name)/Contents")
        try fm.createDirectory(at: contents.appendingPathComponent("MacOS"), withIntermediateDirectories: true)
        try writePlist(["CFBundleIdentifier": bundleID], to: contents.appendingPathComponent("Info.plist"))
        if executable {
            let stem = (name as NSString).deletingPathExtension
            try Data("x".utf8).write(to: contents.appendingPathComponent("MacOS/\(stem)"))
        }
    }

    static func runVaultRefusalTests(tempRoot: URL) throws {
        let fm = FileManager.default
        let root = tempRoot.appendingPathComponent("efi-vault")
        let oc = root.appendingPathComponent("EFI/OC")
        try fm.createDirectory(at: oc, withIntermediateDirectories: true)
        let cfg = oc.appendingPathComponent("config.plist")
        try writePlist(makeOCPlist(), to: cfg)
        try writePlist(makeOCPlist(), to: oc.appendingPathComponent(OpenCoreValidator.baselineBackupFilename))
        try writeESPKext("GarnetPCIBarCompat.kext", in: oc, bundleID: "org.garnet.pcibarcompat")
        try Data("vault".utf8).write(to: oc.appendingPathComponent("vault.plist"))
        let payload = tempRoot.appendingPathComponent("vault-payload")
        try fm.createDirectory(at: payload.appendingPathComponent("optional"), withIntermediateDirectories: true)
        try makeSyntheticPE32PlusEFI().write(to: payload.appendingPathComponent("optional/GarnetRecover.efi"))

        func snapshot() -> [String: Data] {
            var files: [String: Data] = [:]
            for case let rel as String in fm.enumerator(atPath: oc.path)! {
                files[rel] = (try? Data(contentsOf: oc.appendingPathComponent(rel))) ?? Data()
            }
            return files
        }
        let before = snapshot()
        let env = HostEnvironment(sysRoot: tempRoot.appendingPathComponent("vault-sysroot"))
        let entries: [(String, () throws -> Void)] = [
            ("power options", { _ = try OpenCoreValidator.setPowerOptions(targetURL: cfg, powerOptions: .init()) }),
            ("display options", { _ = try OpenCoreValidator.setDisplayOptions(targetURL: cfg, displayOptions: .init()) }),
            ("multi-display", { _ = try OpenCoreValidator.setMultiDisplay(targetURL: cfg, enabled: false) }),
            ("BootKC SIP", { _ = try OpenCoreValidator.setBootKCSipFsMode(targetURL: cfg, unlockFs: true) }),
            ("configure", { _ = try OpenCoreValidator.configure(targetURL: cfg, mode: .modeSmall, payloadURL: nil) }),
            ("restore", { _ = try OpenCoreValidator.restore(targetURL: cfg) }),
            ("strip-only restore", { _ = try OpenCoreValidator.restore(targetURL: cfg, stripOnly: true) }),
            ("recovery slot", { _ = try BootKCMigrationRunner.prepareESPRecoverySlot(configURL: cfg, payloadURL: payload) }),
            ("stage BootKC", { _ = try BootKCMigrationRunner.stageBootKC(configURL: cfg, payloadURL: payload, allowNonRootSandbox: true, env: env) }),
            ("tighten SIP", { _ = try BootKCMigrationRunner.tightenFullSIP(configURL: cfg, allowNonRootSandbox: true, env: env) }),
            ("export recovery tool", { _ = try SystemDiskInstaller.exportRecoverEFI(fromPayload: payload, toDestination: oc.appendingPathComponent("Tools")) })
        ]
        for (name, entry) in entries {
            var message = ""
            do { try entry() } catch { message = "\(error)" }
            check("vaulted OpenCore: \(name) refuses and changes nothing",
                  message.contains("vault.plist") && snapshot() == before, detail: message)
        }
        let report = try OpenCoreValidator.validate(configURL: cfg, mode: .full)
        check("vaulted OpenCore: validate reports an error",
              !report.valid && report.findings.contains { $0.keyPath == "EFI/OC/vault.plist" && $0.severity == .error })
    }

    static func runRecoveryUninstallSIPTests(tempRoot: URL) throws {
        let fm = FileManager.default
        let sysRoot = tempRoot.appendingPathComponent("recovery-uninstall-sip")
        let bundle = sysRoot.appendingPathComponent("Library/GPUBundles/GarnetMetal.bundle/Contents")
        let support = sysRoot.appendingPathComponent("Library/Application Support/Garnet/native")
        try fm.createDirectory(at: bundle, withIntermediateDirectories: true)
        try fm.createDirectory(at: support, withIntermediateDirectories: true)
        try Data("m".utf8).write(to: bundle.appendingPathComponent("Info.plist"))
        try Data("m".utf8).write(to: support.appendingPathComponent("MANIFEST.txt"))
        let fullSIP = SIPStatusInfo(
            csrActiveConfigHex: "00000000", csrValue: 0, kextSigningDisabled: false,
            fsProtectionsDisabled: false, readyForAuxKC: false, bootArgs: nil, detail: "full SIP")
        let env = HostEnvironment(sysRoot: sysRoot)
        func options(dryRun: Bool) -> UninstallOptions {
            UninstallOptions(dryRun: dryRun, allowNonRootSandbox: true, skipRecoveryDaemonBootout: true,
                             skipRestrictedBundles: true, sipStatus: fullSIP)
        }
        let plan = try SystemDiskInstaller.uninstall(options: options(dryRun: true), env: env)
        check("recovery uninstall under Full SIP plans around protected bundles",
              plan.residualPaths == ["/Library/GPUBundles/GarnetMetal.bundle"]
              && !plan.removedPaths.contains("/Library/GPUBundles/GarnetMetal.bundle"))
        let res = try SystemDiskInstaller.uninstall(options: options(dryRun: false), env: env)
        check("recovery uninstall under Full SIP removes the rest and lists what stays",
              res.residualPaths == ["/Library/GPUBundles/GarnetMetal.bundle"]
              && fm.fileExists(atPath: bundle.appendingPathComponent("Info.plist").path)
              && !fm.fileExists(atPath: support.appendingPathComponent("MANIFEST.txt").path)
              && res.message.contains("/Library/GPUBundles/GarnetMetal.bundle"))
    }

    static func runMissingForeignKextTests(tempRoot: URL) throws {
        let fm = FileManager.default
        let sysRoot = tempRoot.appendingPathComponent("missing-foreign")
        try fm.createDirectory(at: sysRoot, withIntermediateDirectories: true)
        let iopci = makeIOPCIMachO(uuid: PCIBarCompatCheck.verifiedIOPCIFamilyUUIDs[0].uuid) { body, rel in
            populateValidIOPCIFunc(bytes: &body, textRel: rel, entryHdrOff: 0x3712E)
        }
        let fix = try buildSyntheticKCsAndPayload(root: sysRoot, iopciData: iopci)
        let mock = MockCommandRunner()
        mock.foreignAuxKexts = [("com.example.gone", "/Library/Extensions/Gone.kext")]
        let env = HostEnvironment(sysRoot: sysRoot, bootKCPath: "/kcs/BootKernelExtensions.kc", systemKCPath: "/kcs/SystemKernelExtensions.kc", runner: mock, effectiveUID: 501)

        var installError = ""
        let kcDir = sysRoot.appendingPathComponent("Library/KernelCollections")
        try fm.createDirectory(at: kcDir, withIntermediateDirectories: true)
        try Data("aux".utf8).write(to: kcDir.appendingPathComponent("AuxiliaryKernelExtensions.kc"))
        do {
            _ = try SystemDiskInstaller.install(
                payloadURL: fix.payloadDir,
                options: InstallOptions(installVulkanICD: false, dryRun: true, verifyCodeSignatures: false, allowNonRootSandbox: true),
                env: env)
        } catch { installError = "\(error)" }
        check("install names a missing third-party AuxKC kext and what to do",
              installError.contains("com.example.gone") && installError.contains("/Library/Extensions/Gone.kext")
              && installError.contains("Reinstall"))

        // BootKC install with zero /Library/Extensions/Garnet*.kext and zero Garnet in AuxKC must NOT abort
        // on a broken/missing third-party AuxKC kext because AuxKC is never touched.
        var bootKCError = ""
        do {
            _ = try SystemDiskInstaller.install(
                payloadURL: fix.payloadDir,
                options: InstallOptions(installVulkanICD: false, dryRun: true, verifyCodeSignatures: false, allowNonRootSandbox: true, installMode: .bootkc),
                env: env)
        } catch { bootKCError = "\(error)" }
        check("BootKC install skips missing third-party AuxKC kexts when AuxKC has no Garnet kexts",
              bootKCError.isEmpty)

        let garnetKext = sysRoot.appendingPathComponent("Library/Extensions/Garnet.kext/Contents")
        try fm.createDirectory(at: garnetKext, withIntermediateDirectories: true)
        try Data("k".utf8).write(to: garnetKext.appendingPathComponent("Info.plist"))

        // BootKC install WITH legacy /Library/Extensions/Garnet.kext present must still fail closed on missing foreign AuxKC kext.
        var bootKCLegacyError = ""
        do {
            _ = try SystemDiskInstaller.install(
                payloadURL: fix.payloadDir,
                options: InstallOptions(installVulkanICD: false, dryRun: true, verifyCodeSignatures: false, allowNonRootSandbox: true, installMode: .bootkc),
                env: env)
        } catch { bootKCLegacyError = "\(error)" }
        check("BootKC install still fails closed on missing foreign AuxKC kext when legacy Garnet.kext exists in /Library/Extensions",
              bootKCLegacyError.contains("com.example.gone"))
        var message = ""
        do {
            message = try SystemDiskInstaller.uninstall(
                options: UninstallOptions(dryRun: false, allowNonRootSandbox: true), env: env).message
        } catch { message = "threw: \(error)" }
        check("uninstall goes ahead past a missing third-party AuxKC kext and says so",
              !message.hasPrefix("threw") && message.contains("com.example.gone")
              && !fm.fileExists(atPath: garnetKext.path))
    }

    static func runIncompleteRollbackTests(tempRoot: URL) throws {
        let fm = FileManager.default
        let sysRoot = tempRoot.appendingPathComponent("incomplete-rollback")
        try fm.createDirectory(at: sysRoot, withIntermediateDirectories: true)
        let iopci = makeIOPCIMachO(uuid: PCIBarCompatCheck.verifiedIOPCIFamilyUUIDs[0].uuid) { body, rel in
            populateValidIOPCIFunc(bytes: &body, textRel: rel, entryHdrOff: 0x3712E)
        }
        let fix = try buildSyntheticKCsAndPayload(root: sysRoot, iopciData: iopci)
        let mock = MockCommandRunner()
        let env = HostEnvironment(sysRoot: sysRoot, bootKCPath: "/kcs/BootKernelExtensions.kc", systemKCPath: "/kcs/SystemKernelExtensions.kc", runner: mock, effectiveUID: 501)
        func options(free: Int64? = nil) -> InstallOptions {
            InstallOptions(installVulkanICD: false, dryRun: false, verifyCodeSignatures: false,
                           allowNonRootSandbox: true, availableBytes: free)
        }
        let installedKext = sysRoot.appendingPathComponent("Library/Extensions/Garnet.kext")

        var spaceError = ""
        do { _ = try SystemDiskInstaller.install(payloadURL: fix.payloadDir, options: options(free: 1024), env: env) }
        catch { spaceError = "\(error)" }
        check("install refuses when backups and new files do not fit",
              spaceError.contains("free space") && !fm.fileExists(atPath: installedKext.path))

        // Make one installed item impossible to restore, then fail the AuxKC build.
        mock.failKmutilCreate = true
        mock.onKmutilCreate = {
            try? fm.removeItem(at: installedKext)
            try? fm.createSymbolicLink(at: installedKext, withDestinationURL: tempRoot)
        }
        var failure = ""
        do { _ = try SystemDiskInstaller.install(payloadURL: fix.payloadDir, options: options(), env: env) }
        catch { failure = "\(error)" }
        let backups = (try? fm.contentsOfDirectory(atPath: sysRoot.appendingPathComponent(String(GarnetPaths.backupsDir.dropFirst())).path)) ?? []
        check("failed rollback is reported as incomplete, with the path and the backup directory",
              failure.contains("INCOMPLETE ROLLBACK") && !failure.contains("rolled back")
              && failure.contains("Garnet.kext") && failure.contains("injected kmutil create error")
              && backups.contains { $0.hasPrefix("keep-install-") && failure.contains($0) })
    }

    static func runElevatedCLITests(tempRoot: URL) throws {
        let fm = FileManager.default
        let dir = tempRoot.appendingPathComponent("elevated cli")
        let staging = dir.appendingPathComponent("staging")
        try fm.createDirectory(at: staging, withIntermediateDirectories: true)
        let cli = dir.appendingPathComponent("garnetctl")
        try Data("#!/bin/sh\necho \"ran $0 [$1] [$2]\"\nexit 7\n".utf8).write(to: cli)
        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: cli.path)
        let digest = try PayloadVerifier.sha256Hex(fileURL: cli)
        let cmd = ElevatedCLI.shellCommand(
            cliPath: cli.path, expectedSHA256: digest,
            arguments: ["it's", "$(echo no)"], stagingParent: staging.path)
        let cpRange = cmd.range(of: "cp ")
        let xattrRange = cmd.range(of: "xattr -d com.apple.quarantine \"$d/garnetctl\" 2>/dev/null || true")
        let chmodRange = cmd.range(of: "chmod 500 \"$d/garnetctl\"")
        check("elevated CLI strips com.apple.quarantine between cp and chmod 500",
              cpRange != nil && xattrRange != nil && chmodRange != nil
              && cpRange!.upperBound < xattrRange!.lowerBound
              && xattrRange!.upperBound < chmodRange!.lowerBound)

        func run(_ expected: String) -> CommandResult {
            ProcessCommandRunner().run("/bin/sh", arguments: ["-c", ElevatedCLI.shellCommand(
                cliPath: cli.path, expectedSHA256: expected,
                arguments: ["it's", "$(echo no)"], stagingParent: staging.path)])
        }
        func leftovers() -> Int { (try? fm.contentsOfDirectory(atPath: staging.path).count) ?? -1 }

        let ok = run(digest)
        check("elevated CLI runs a private copy with its arguments intact and removes it",
              ok.exitCode == 7 && ok.stdout.contains("ran \(staging.path)/garnetctl.")
              && ok.stdout.contains("[it's] [$(echo no)]") && leftovers() == 0)

        if fm.isExecutableFile(atPath: "/usr/bin/xattr") {
            let qCli = dir.appendingPathComponent("garnetctl-quarantined")
            try Data("#!/bin/sh\nif /usr/bin/xattr -p com.apple.quarantine \"$0\" >/dev/null 2>&1; then echo STILL_QUARANTINED; exit 9; fi\necho CLEAN_COPY\n".utf8).write(to: qCli)
            try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: qCli.path)
            _ = ProcessCommandRunner().run("/usr/bin/xattr", arguments: ["-w", "com.apple.quarantine", "0081;00000000;Safari;", qCli.path])
            let qDigest = try PayloadVerifier.sha256Hex(fileURL: qCli)
            let qRes = ProcessCommandRunner().run("/bin/sh", arguments: ["-c", ElevatedCLI.shellCommand(
                cliPath: qCli.path, expectedSHA256: qDigest,
                arguments: [], stagingParent: staging.path)])
            check("elevated CLI removes com.apple.quarantine from the staged root copy",
                  qRes.exitCode == 0 && qRes.stdout.contains("CLEAN_COPY") && !qRes.stdout.contains("STILL_QUARANTINED") && leftovers() == 0)
        }

        try Data("#!/bin/sh\necho swapped\n".utf8).write(to: cli)
        let swapped = run(digest)
        check("elevated CLI refuses a garnetctl that no longer matches its digest",
              swapped.exitCode != 0 && !swapped.stdout.contains("swapped")
              && swapped.stderr.contains("changed since") && leftovers() == 0)
    }

    static func runInstallerHardeningAndPrewarmTests(tempRoot: URL) throws {
        let fm = FileManager.default
        let root = tempRoot.appendingPathComponent("inst-hardening-prewarm")
        try fm.createDirectory(at: root, withIntermediateDirectories: true)

        // 1. GarnetVulkan.bundle chmod + uninstall removes pso-prewarm cache dir
        let sysRoot = root.appendingPathComponent("sysroot")
        try fm.createDirectory(at: sysRoot, withIntermediateDirectories: true)
        let iopci = makeIOPCIMachO(uuid: PCIBarCompatCheck.verifiedIOPCIFamilyUUIDs[0].uuid) { body, rel in
            populateValidIOPCIFunc(bytes: &body, textRel: rel, entryHdrOff: 0x3712E)
        }
        let fix = try buildSyntheticKCsAndPayload(root: sysRoot, iopciData: iopci)
        let mock = MockCommandRunner()
        let env = HostEnvironment(
            sysRoot: sysRoot,
            bootKCPath: "/kcs/BootKernelExtensions.kc",
            systemKCPath: "/kcs/SystemKernelExtensions.kc",
            runner: mock,
            effectiveUID: 501
        )
        let instRes = try SystemDiskInstaller.install(
            payloadURL: fix.payloadDir,
            options: InstallOptions(
                installVulkanICD: true,
                dryRun: false,
                verifyCodeSignatures: false,
                allowNonRootSandbox: true,
                installMode: .bootkc
            ),
            env: env
        )
        let vkBundlePath = env.url(forSystemPath: GarnetPaths.vulkanBundlePath).path
        let ranVkChmod = mock.calls.contains {
            $0.exe == "/bin/chmod" && $0.args == ["-R", "go-w,a+rX", vkBundlePath]
        }
        check("SystemDiskInstaller install runs chmod -R go-w,a+rX on GarnetVulkan.bundle",
              instRes.executed && ranVkChmod && fm.fileExists(atPath: vkBundlePath))

        let prewarmCacheURL = env.url(forSystemPath: GarnetPaths.psoPrewarmCacheDir)
        try fm.createDirectory(at: prewarmCacheURL, withIntermediateDirectories: true)
        try Data("prewarm-entry".utf8).write(to: prewarmCacheURL.appendingPathComponent("entry.grba"))
        let uninstRes = try SystemDiskInstaller.uninstall(
            options: UninstallOptions(dryRun: false, allowNonRootSandbox: true),
            env: env
        )
        check("SystemDiskInstaller uninstall removes pso-prewarm cache directory",
              uninstRes.executed
              && uninstRes.removedPaths.contains(GarnetPaths.psoPrewarmCacheDir)
              && !fm.fileExists(atPath: prewarmCacheURL.path))

        // 2. runShaderPrewarmBestEffort passes timeoutSeconds=(maxSeconds ?? 120)+30 and reports timed-out cleanly
        let prewarmBin = env.url(forSystemPath: GarnetPaths.shaderPrewarmBinPath)
        try fm.createDirectory(at: prewarmBin.deletingLastPathComponent(), withIntermediateDirectories: true)
        try Data("#!/bin/sh\nexit 0\n".utf8).write(to: prewarmBin)
        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: prewarmBin.path)
        let prewarmMock = MockCommandRunner()
        prewarmMock.timeoutPredicate = { exe, _ in exe == prewarmBin.path }
        let prewarmEnv = HostEnvironment(sysRoot: sysRoot, runner: prewarmMock, effectiveUID: 501)
        let prewarmRes = SystemDiskInstaller.runShaderPrewarmBestEffort(
            env: prewarmEnv,
            cacheDir: prewarmCacheURL.path,
            maxSeconds: 45,
            dryRun: true
        )
        let recordedPrewarmTimeout = prewarmMock.recordedTimeouts.first(where: { $0.exe == prewarmBin.path })?.timeout
        check("runShaderPrewarmBestEffort passes (maxSeconds+30) timeout and returns status=timed-out on timeout",
              prewarmRes.status == "timed-out"
              && recordedPrewarmTimeout == 75)

        // 3. OpenCoreValidator.configure uses injected expectedRootAnchor, commandRunner, and signerChainVerifier for SMCGarnetGPU.kext
        let ocDir = root.appendingPathComponent("smc-anchor-efi/EFI/OC")
        let kextsDir = ocDir.appendingPathComponent("Kexts")
        try fm.createDirectory(at: kextsDir, withIntermediateDirectories: true)
        let cfgURL = ocDir.appendingPathComponent("config.plist")
        let smcPayload = root.appendingPathComponent("smc-anchor-payload")
        try fm.createDirectory(at: smcPayload, withIntermediateDirectories: true)
        let smcKextContents = smcPayload.appendingPathComponent("optional/SMCGarnetGPU.kext/Contents")
        try fm.createDirectory(at: smcKextContents.appendingPathComponent("MacOS"), withIntermediateDirectories: true)
        let smcPlist: [String: Any] = [
            "CFBundleIdentifier": "org.garnet.smc",
            "CFBundleExecutable": "SMCGarnetGPU",
            "OSBundleLibraries": [
                "as.vit9696.Lilu": "1.7.2",
                "as.vit9696.VirtualSMC": "1.3.8"
            ]
        ]
        try PropertyListSerialization.data(fromPropertyList: smcPlist, format: .xml, options: 0)
            .write(to: smcKextContents.appendingPathComponent("Info.plist"))
        try Data("smc-bin".utf8).write(to: smcKextContents.appendingPathComponent("MacOS/SMCGarnetGPU"))

        // Write config.plist with Lilu.kext and VirtualSMC.kext enabled (legacy AMFI + auxkc so only SMCGarnetGPU.kext is signed-verified).
        let ocPlistDict = makeOCPlist(
            exts: [("Lilu.kext", true), ("VirtualSMC.kext", true)],
            resizeApple: 0,
            resizeUefi: 0,
            secureBoot: "Disabled",
            csrHex: "03000000",
            bootArgs: "-v keepsyms=1 amfi=0x80"
        )
        try writePlist(ocPlistDict, to: cfgURL)

        let injectedAnchor = GarnetPinnedRootAnchor(
            rootCertDER: Data(repeating: 0x30, count: 128),
            rootSPKIDER: Data(repeating: 0x55, count: 294),
            rootSKIDHex: "0102030405060708090a0b0c0d0e0f1011121314"
        )
        let smcMock = MockCommandRunner()
        var verifiedSMCBundle: String?
        var verifiedAnchorSKID: String?
        let smcCfgRes = try OpenCoreValidator.configure(
            targetURL: cfgURL,
            mode: .modeSmall,
            amfiMode: .legacy,
            payloadURL: smcPayload,
            installMode: .auxkc,
            expectedRootAnchor: injectedAnchor,
            signerChainVerifier: { url, anchor in
                verifiedSMCBundle = url.lastPathComponent
                verifiedAnchorSKID = anchor.rootSKIDHex
            },
            commandRunner: smcMock
        )
        check("OpenCoreValidator.configure uses injected expectedRootAnchor, commandRunner, and signerChainVerifier for SMCGarnetGPU.kext",
              smcCfgRes.smcGarnetInstalledPath != nil
              && verifiedSMCBundle == "SMCGarnetGPU.kext"
              && verifiedAnchorSKID == injectedAnchor.rootSKIDHex
              && smcMock.calls.contains(where: { $0.exe == "/usr/bin/codesign" }))
    }

    static func main() {
        let fm = FileManager.default
        let tempRoot = fm.temporaryDirectory.appendingPathComponent("garnet-core-tests-\(UUID().uuidString)")
        do {
            try runVideoToolboxLaunchChildIfRequested()
            try fm.createDirectory(at: tempRoot, withIntermediateDirectories: true)
            defer { try? fm.removeItem(at: tempRoot) }

            runProcessCommandRunnerTests()
            runPCIBarCompatTests()
            try runMachOAndPreflightTests(tempRoot: tempRoot)
            try runOpenCoreValidatorTests(tempRoot: tempRoot)
            try runOpenCoreConfigureTests(tempRoot: tempRoot)
            try runBaselineRotationTests(tempRoot: tempRoot)
            try runRestoreMissingKextTests(tempRoot: tempRoot)
            try runVaultRefusalTests(tempRoot: tempRoot)
            try runRecoveryUninstallSIPTests(tempRoot: tempRoot)
            try runMissingForeignKextTests(tempRoot: tempRoot)
            try runInstallerHardeningAndPrewarmTests(tempRoot: tempRoot)
            try runIncompleteRollbackTests(tempRoot: tempRoot)
            try runElevatedCLITests(tempRoot: tempRoot)
            try runDenylistInstallerDiagTests(tempRoot: tempRoot)
            try runSIP0003AndRebuildAuxTests(tempRoot: tempRoot)
            try runBootKCFullSIPTests(tempRoot: tempRoot)
            try runAMFIGuardAndWatchdogArmingTests(tempRoot: tempRoot)
            try runPowerFeatureTests(tempRoot: tempRoot)
            try runMultiDisplayTests(tempRoot: tempRoot)
            try runDisplayOptionsTests(tempRoot: tempRoot)
            try runDevelopmentMetalBundleTests(tempRoot: tempRoot)
            try runDiagnosticsProcessAndTraceTests(tempRoot: tempRoot)
            try runDiagnosticsProvenanceAndRecoveryTests(tempRoot: tempRoot)
            try runDiagnosticsTimeoutTests(tempRoot: tempRoot)
            try runDiagnosticsCaptureUpgradeTests(tempRoot: tempRoot)
            try runWatchdogHdauAndDiagGapTests(tempRoot: tempRoot)
            try runInstallerAtomicityRollbackAndModeDetectionTests(tempRoot: tempRoot)
            try runBootKCUpgradeGuardTests(tempRoot: tempRoot)
            try runESPFreeSpacePreflightTests(tempRoot: tempRoot)
            try runCrashReportRedactionTests(tempRoot: tempRoot)
            try runUpgradeAndHardeningTests(tempRoot: tempRoot)
            runWatchdogTests(tempRoot: tempRoot)
            try runVideoToolboxLaunchTests(tempRoot: tempRoot) { name, result in check(name, result) }
            try runHardwareVideoSelfcheckTests(tempRoot: tempRoot) { name, result in check(name, result) }
            try runAppColdCacheTests(tempRoot: tempRoot) { name, result in check(name, result) }
            try runVulkanRoutingTests(tempRoot: tempRoot) { name, result in check(name, result) }
            try runOpenGLRoutingTests(tempRoot: tempRoot) { name, result in check(name, result) }
            try runZinkGLBundleAndWhitelistTests(tempRoot: tempRoot)
            try runCacheJanitorTests(tempRoot: tempRoot) { name, result in check(name, result) }
            try runFXPluginManagerTests(tempRoot: tempRoot)
            try runBootKCMigratorTests(tempRoot: tempRoot) { name, result in check(name, result) }
            try runPayloadRootPinTests(tempRoot: tempRoot) { name, result in check(name, result) }
            try runChannelReleaseManagerTests(tempRoot: tempRoot) { name, result in check(name, result) }
            try runFanControlTests(tempRoot: tempRoot) { name, result in check(name, result) }
            try runTuningProfileStoreTests(tempRoot: tempRoot) { name, result in check(name, result) }
            runDisplayRotationTests { name, ok in check(name, ok) }
            runAppLanguagePreferenceTests { name, ok in check(name, ok) }
            runOdV2AndRouteTests { name, ok in check(name, ok) }
            try runDowngradeAndUpgradeBridgeTests(tempRoot: tempRoot) { name, ok in check(name, ok) }
            try runOptionalRealKCChecks()
        } catch {
            failed += 1
            fputs("UNCAUGHT TEST EXCEPTION: \(error)\n", stderr)
        }

        print("GarnetCoreTests: \(passed) checks passed, \(failed) failed")
        Foundation.exit(failed == 0 ? 0 : 1)
    }
}
