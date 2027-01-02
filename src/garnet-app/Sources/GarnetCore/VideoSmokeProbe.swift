import CoreMedia
import Foundation
import Metal
import VideoToolbox

/// Encodes and decodes a short generated clip on the video hardware and compares the pictures.
/// `garnetctl video-smoke` runs it in its own process for the hardware video self-check.
public enum VideoSmokeProbe {
    static let width = 1280
    static let height = 720
    static let frameCount = 30
    static let minimumPSNR = 35.0

    struct Failure: Error { let text: String }

    public static func run() -> Int32 {
        // The Metal driver brings the Garnet codecs into this process.
        guard !MTLCopyAllDevices().isEmpty else {
            print("FAIL encode no Metal device")
            return 1
        }
        var failed = false
        for (name, codec) in [("H.264", kCMVideoCodecType_H264), ("HEVC", kCMVideoCodecType_HEVC)] {
            var stage = "encode"
            do {
                let (samples, encoder) = try encode(codec)
                print("PASS encode \(name) \(samples.count) frames by \(encoder)")
                stage = "decode"
                let psnr = try decode(samples)
                guard psnr >= minimumPSNR else {
                    throw Failure(text: String(format: "pictures differ, PSNR %.1f dB", psnr))
                }
                print("PASS decode \(name) \(samples.count) frames, PSNR \(String(format: "%.1f", psnr)) dB")
            } catch {
                print("FAIL \(stage) \(name) \((error as? Failure)?.text ?? "\(error)")")
                failed = true
            }
        }
        return failed ? 1 : 0
    }

    static func luma(_ x: Int, _ y: Int, _ frame: Int) -> UInt8 { UInt8(16 + (x + y + frame * 4) / 8 % 200) }

    private static func check(_ status: OSStatus, _ what: String) throws {
        guard status == noErr else { throw Failure(text: "\(what) failed (\(status))") }
    }

    private static func makeFrame(_ index: Int) throws -> CVPixelBuffer {
        var buffer: CVPixelBuffer?
        let attributes = [kCVPixelBufferIOSurfacePropertiesKey: [:] as CFDictionary] as CFDictionary
        try check(CVPixelBufferCreate(nil, width, height, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, attributes, &buffer),
                  "pixel buffer")
        guard let frame = buffer else { throw Failure(text: "pixel buffer missing") }
        CVPixelBufferLockBaseAddress(frame, [])
        defer { CVPixelBufferUnlockBaseAddress(frame, []) }
        guard let y = CVPixelBufferGetBaseAddressOfPlane(frame, 0), let c = CVPixelBufferGetBaseAddressOfPlane(frame, 1) else {
            throw Failure(text: "pixel buffer has no memory")
        }
        let stride = CVPixelBufferGetBytesPerRowOfPlane(frame, 0)
        for row in 0..<height {
            let line = y.advanced(by: row * stride).assumingMemoryBound(to: UInt8.self)
            for x in 0..<width { line[x] = luma(x, row, index) }
        }
        memset(c, 128, CVPixelBufferGetBytesPerRowOfPlane(frame, 1) * (height / 2))
        return frame
    }

    private static func encode(_ codec: CMVideoCodecType) throws -> ([CMSampleBuffer], String) {
        var created: VTCompressionSession?
        let hardware = [kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: true] as CFDictionary
        try check(VTCompressionSessionCreate(allocator: nil, width: Int32(width), height: Int32(height), codecType: codec,
                                             encoderSpecification: hardware, imageBufferAttributes: nil,
                                             compressedDataAllocator: nil, outputCallback: nil, refcon: nil,
                                             compressionSessionOut: &created), "encoder")
        guard let session = created else { throw Failure(text: "encoder missing") }
        defer { VTCompressionSessionInvalidate(session) }
        VTSessionSetProperty(session, key: kVTCompressionPropertyKey_AllowFrameReordering, value: kCFBooleanFalse)
        VTSessionSetProperty(session, key: kVTCompressionPropertyKey_AverageBitRate, value: 20_000_000 as CFNumber)
        var encoderID: CFTypeRef?
        VTSessionCopyProperty(session, key: kVTCompressionPropertyKey_EncoderID, allocator: nil, valueOut: &encoderID)

        let lock = NSLock()
        var samples: [CMSampleBuffer] = []
        var firstError: OSStatus = noErr
        for index in 0..<frameCount {
            let status = VTCompressionSessionEncodeFrame(
                session, imageBuffer: try makeFrame(index), presentationTimeStamp: CMTime(value: Int64(index), timescale: 30),
                duration: .invalid, frameProperties: nil, infoFlagsOut: nil
            ) { status, _, sample in
                lock.lock()
                defer { lock.unlock() }
                if let sample, status == noErr { samples.append(sample) } else if firstError == noErr { firstError = status }
            }
            try check(status, "frame \(index)")
        }
        try check(VTCompressionSessionCompleteFrames(session, untilPresentationTimeStamp: .invalid), "encoder flush")
        lock.lock()
        defer { lock.unlock() }
        try check(firstError, "encoding")
        guard samples.count == frameCount else { throw Failure(text: "\(samples.count) of \(frameCount) frames") }
        return (samples, encoderID as? String ?? "an unnamed encoder")
    }

    /// Returns the lowest luma PSNR of all frames.
    private static func decode(_ samples: [CMSampleBuffer]) throws -> Double {
        guard let format = samples.first.flatMap(CMSampleBufferGetFormatDescription) else {
            throw Failure(text: "stream has no format")
        }
        var created: VTDecompressionSession?
        let hardware = [kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: true] as CFDictionary
        let output = [kCVPixelBufferPixelFormatTypeKey: kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange] as CFDictionary
        try check(VTDecompressionSessionCreate(allocator: nil, formatDescription: format, decoderSpecification: hardware,
                                               imageBufferAttributes: output, outputCallback: nil,
                                               decompressionSessionOut: &created), "decoder")
        guard let session = created else { throw Failure(text: "decoder missing") }
        defer { VTDecompressionSessionInvalidate(session) }

        let lock = NSLock()
        var decoded = 0
        var lowest = Double.infinity
        var firstError: OSStatus = noErr
        for sample in samples {
            let status = VTDecompressionSessionDecodeFrame(session, sampleBuffer: sample, flags: [], infoFlagsOut: nil) {
                status, _, image, time, _ in
                lock.lock()
                defer { lock.unlock() }
                guard status == noErr, let image else {
                    if firstError == noErr { firstError = status }
                    return
                }
                decoded += 1
                lowest = min(lowest, psnr(image, frame: Int(time.value)))
            }
            try check(status, "frame")
        }
        try check(VTDecompressionSessionWaitForAsynchronousFrames(session), "decoder flush")
        lock.lock()
        defer { lock.unlock() }
        try check(firstError, "decoding")
        guard decoded == samples.count else { throw Failure(text: "\(decoded) of \(samples.count) frames") }
        return lowest
    }

    private static func psnr(_ image: CVImageBuffer, frame: Int) -> Double {
        CVPixelBufferLockBaseAddress(image, .readOnly)
        defer { CVPixelBufferUnlockBaseAddress(image, .readOnly) }
        guard CVPixelBufferGetWidth(image) == width, CVPixelBufferGetHeight(image) == height,
              let base = CVPixelBufferGetBaseAddressOfPlane(image, 0) else { return 0 }
        let stride = CVPixelBufferGetBytesPerRowOfPlane(image, 0)
        var squares = 0
        var count = 0
        for y in Swift.stride(from: 0, to: height, by: 4) {
            let row = base.advanced(by: y * stride).assumingMemoryBound(to: UInt8.self)
            for x in Swift.stride(from: 0, to: width, by: 4) {
                let difference = Int(row[x]) - Int(luma(x, y, frame))
                squares += difference * difference
                count += 1
            }
        }
        return squares == 0 ? 99 : 10 * log10(255 * 255 * Double(count) / Double(squares))
    }
}
