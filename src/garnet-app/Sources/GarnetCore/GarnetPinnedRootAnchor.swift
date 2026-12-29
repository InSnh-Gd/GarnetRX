import Foundation
import CryptoKit

/// Build-time or test-injected Root CA trust anchor used to cryptographically pin
/// payload code signatures and `GarnetAnchorInjector.kext` SPKI/SKID material.
public struct GarnetPinnedRootAnchor: Equatable, Sendable {
    public let rootCertDER: Data
    public let rootCertDERSHA256Hex: String
    public let rootSPKIDER: Data
    public let rootSPKISHA256Hex: String
    public let rootSKIDHex: String
    public let anchorID: String

    public init(
        rootCertDER: Data,
        rootCertDERSHA256Hex: String? = nil,
        rootSPKIDER: Data,
        rootSPKISHA256Hex: String? = nil,
        rootSKIDHex: String,
        anchorID: String = "org.garnet.code-signing"
    ) {
        self.rootCertDER = rootCertDER
        self.rootCertDERSHA256Hex = (rootCertDERSHA256Hex ?? Self.sha256Hex(rootCertDER)).lowercased()
        self.rootSPKIDER = rootSPKIDER
        self.rootSPKISHA256Hex = (rootSPKISHA256Hex ?? Self.sha256Hex(rootSPKIDER)).lowercased()
        self.rootSKIDHex = rootSKIDHex.lowercased()
        self.anchorID = anchorID
    }

    public static func sha256Hex(_ data: Data) -> String {
        SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
    }

    public var isWellFormed: Bool {
        guard !rootCertDER.isEmpty,
              rootCertDERSHA256Hex.count == 64,
              Self.sha256Hex(rootCertDER) == rootCertDERSHA256Hex,
              (64...1024).contains(rootSPKIDER.count),
              rootSPKISHA256Hex.count == 64,
              Self.sha256Hex(rootSPKIDER) == rootSPKISHA256Hex,
              rootSKIDHex.count == 40,
              rootSKIDHex.utf8.allSatisfy({ ($0 >= 48 && $0 <= 57) || ($0 >= 97 && $0 <= 102) }),
              rootSKIDHex != String(repeating: "0", count: 40),
              !anchorID.isEmpty else {
            return false
        }
        return true
    }
}

/// Exposes the compile-time Root CA anchor generated from `GARNET_SIGN_CA_DIR/root.cert.pem`.
/// Returns `nil` in ad-hoc dev/CI builds and default `GarnetCoreTests`.
public enum GarnetBuildTrustAnchor {
    public static var pinnedRoot: GarnetPinnedRootAnchor? {
        #if GARNET_HAS_PINNED_ROOT_ANCHOR
        return _garnetGeneratedPinnedRootAnchor()
        #else
        return nil
        #endif
    }
}

/// Minimal bounds-checked ASN.1 DER X.509 v3 certificate inspector used to extract
/// exact SubjectPublicKeyInfo (SPKI) TLV bytes and the 20-byte SubjectKeyIdentifier
/// extension (OID 2.5.29.14) without external dependencies.
public enum X509CertificateDERInspector {
    public struct ExtractedFields: Equatable, Sendable {
        public let spkiDER: Data
        public let skidHex: String?
        public let hasCodeSigningEKU: Bool
    }

    private struct DERElement {
        let tag: UInt8
        let totalRange: Range<Int>
        let contentRange: Range<Int>
    }

    private static let skidOIDBytes: [UInt8] = [0x55, 0x1D, 0x0E] // 2.5.29.14
    private static let ekuOIDBytes: [UInt8] = [0x55, 0x1D, 0x25] // 2.5.29.37
    private static let codeSigningEKUOIDBytes: [UInt8] = [0x2B, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x03] // 1.3.6.1.5.5.7.3.3

    public static func inspect(_ certDER: Data) -> ExtractedFields? {
        let bytes = [UInt8](certDER)
        guard let certSeq = readElement(bytes, at: 0, limit: bytes.count),
              certSeq.tag == 0x30,
              certSeq.totalRange.upperBound == bytes.count else {
            return nil
        }
        guard let tbsSeq = readElement(bytes, at: certSeq.contentRange.lowerBound, limit: certSeq.contentRange.upperBound),
              tbsSeq.tag == 0x30 else {
            return nil
        }

        var cursor = tbsSeq.contentRange.lowerBound
        let tbsEnd = tbsSeq.contentRange.upperBound

        // Optional [0] EXPLICIT version (present in X.509 v2/v3)
        if let first = readElement(bytes, at: cursor, limit: tbsEnd), first.tag == 0xA0 {
            cursor = first.totalRange.upperBound
        }

        // serialNumber (INTEGER), signature (SEQUENCE), issuer (SEQUENCE),
        // validity (SEQUENCE), subject (SEQUENCE)
        let expectedTags: [UInt8] = [0x02, 0x30, 0x30, 0x30, 0x30]
        for expectedTag in expectedTags {
            guard let elem = readElement(bytes, at: cursor, limit: tbsEnd),
                  elem.tag == expectedTag else {
                return nil
            }
            cursor = elem.totalRange.upperBound
        }

        // subjectPublicKeyInfo (SEQUENCE) — capture full DER TLV bytes
        guard let spkiElem = readElement(bytes, at: cursor, limit: tbsEnd),
              spkiElem.tag == 0x30 else {
            return nil
        }
        let spkiDER = Data(bytes[spkiElem.totalRange])
        cursor = spkiElem.totalRange.upperBound

        // Scan optional fields ([1] issuerUniqueID, [2] subjectUniqueID, [3] extensions)
        var skidHex: String?
        var hasCodeSigningEKU = false
        while cursor < tbsEnd {
            guard let elem = readElement(bytes, at: cursor, limit: tbsEnd) else { break }
            if elem.tag == 0xA3 {
                let extInfo = parseExtensionsWrapper(bytes, range: elem.contentRange)
                skidHex = extInfo.skidHex
                hasCodeSigningEKU = extInfo.hasCodeSigningEKU
                break
            }
            cursor = elem.totalRange.upperBound
        }

        return ExtractedFields(spkiDER: spkiDER, skidHex: skidHex, hasCodeSigningEKU: hasCodeSigningEKU)
    }

    private static func parseExtensionsWrapper(
        _ bytes: [UInt8],
        range: Range<Int>
    ) -> (skidHex: String?, hasCodeSigningEKU: Bool) {
        guard let extSeq = readElement(bytes, at: range.lowerBound, limit: range.upperBound),
              extSeq.tag == 0x30 else {
            return (nil, false)
        }
        var skidHex: String?
        var hasCodeSigningEKU = false
        var cursor = extSeq.contentRange.lowerBound
        let end = extSeq.contentRange.upperBound
        while cursor < end {
            guard let ext = readElement(bytes, at: cursor, limit: end) else { break }
            cursor = ext.totalRange.upperBound
            guard ext.tag == 0x30 else { continue }

            var inner = ext.contentRange.lowerBound
            let innerEnd = ext.contentRange.upperBound
            guard let oidElem = readElement(bytes, at: inner, limit: innerEnd),
                  oidElem.tag == 0x06 else {
                continue
            }
            inner = oidElem.totalRange.upperBound
            let oidBytes = Array(bytes[oidElem.contentRange])
            guard var nextElem = readElement(bytes, at: inner, limit: innerEnd) else {
                continue
            }
            if nextElem.tag == 0x01 { // optional critical BOOLEAN
                inner = nextElem.totalRange.upperBound
                guard let octElem = readElement(bytes, at: inner, limit: innerEnd) else {
                    continue
                }
                nextElem = octElem
            }
            guard nextElem.tag == 0x04 else { continue }

            if oidBytes == skidOIDBytes {
                if let innerOct = readElement(bytes, at: nextElem.contentRange.lowerBound, limit: nextElem.contentRange.upperBound),
                   innerOct.tag == 0x04,
                   innerOct.totalRange.upperBound == nextElem.contentRange.upperBound {
                    let skidBytes = bytes[innerOct.contentRange]
                    if skidBytes.count == 20 && skidBytes.contains(where: { $0 != 0 }) {
                        skidHex = skidBytes.map { String(format: "%02x", $0) }.joined()
                    }
                }
            } else if oidBytes == ekuOIDBytes {
                if let ekuSeq = readElement(bytes, at: nextElem.contentRange.lowerBound, limit: nextElem.contentRange.upperBound),
                   ekuSeq.tag == 0x30 {
                    var ekuCursor = ekuSeq.contentRange.lowerBound
                    let ekuEnd = ekuSeq.contentRange.upperBound
                    while ekuCursor < ekuEnd {
                        guard let item = readElement(bytes, at: ekuCursor, limit: ekuEnd) else { break }
                        ekuCursor = item.totalRange.upperBound
                        if item.tag == 0x06 && Array(bytes[item.contentRange]) == codeSigningEKUOIDBytes {
                            hasCodeSigningEKU = true
                            break
                        }
                    }
                }
            }
        }
        return (skidHex, hasCodeSigningEKU)
    }

    private static func readElement(_ bytes: [UInt8], at offset: Int, limit: Int) -> DERElement? {
        guard offset >= 0, offset + 2 <= limit else { return nil }
        let tag = bytes[offset]
        let lenByte = bytes[offset + 1]
        let length: Int
        let contentStart: Int
        if (lenByte & 0x80) == 0 {
            length = Int(lenByte)
            contentStart = offset + 2
        } else {
            let numLenBytes = Int(lenByte & 0x7F)
            guard numLenBytes >= 1, numLenBytes <= 4, offset + 2 + numLenBytes <= limit else {
                return nil
            }
            var acc = 0
            for i in 0..<numLenBytes {
                acc = (acc << 8) | Int(bytes[offset + 2 + i])
            }
            length = acc
            contentStart = offset + 2 + numLenBytes
        }
        let contentEnd = contentStart + length
        guard contentEnd >= contentStart, contentEnd <= limit else { return nil }
        return DERElement(
            tag: tag,
            totalRange: offset..<contentEnd,
            contentRange: contentStart..<contentEnd
        )
    }
}
