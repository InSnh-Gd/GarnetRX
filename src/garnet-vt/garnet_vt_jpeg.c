#include "garnet_vt_jpeg.h"

/* ITU-T T.81 Annex K standard Huffman tables (DC0, DC1, AC0, AC1) packed as one DHT segment. */
static const uint8_t kAnnexKDhtSegment[GARNET_VT_JPEG_ANNEX_K_DHT_BYTES] = {
    0xFFu, 0xC4u, 0x01u, 0xA2u,
    /* DC Luma (Tc=0, Th=0) */
    0x00u,
    0x00u, 0x01u, 0x05u, 0x01u, 0x01u, 0x01u, 0x01u, 0x01u,
    0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x00u, 0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0x06u, 0x07u, 0x08u, 0x09u, 0x0Au, 0x0Bu,
    /* DC Chroma (Tc=0, Th=1) */
    0x01u,
    0x00u, 0x03u, 0x01u, 0x01u, 0x01u, 0x01u, 0x01u, 0x01u,
    0x01u, 0x01u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x00u, 0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0x06u, 0x07u, 0x08u, 0x09u, 0x0Au, 0x0Bu,
    /* AC Luma (Tc=1, Th=0) */
    0x10u,
    0x00u, 0x02u, 0x01u, 0x03u, 0x03u, 0x02u, 0x04u, 0x03u,
    0x05u, 0x05u, 0x04u, 0x04u, 0x00u, 0x00u, 0x01u, 0x7Du,
    0x01u, 0x02u, 0x03u, 0x00u, 0x04u, 0x11u, 0x05u, 0x12u, 0x21u, 0x31u, 0x41u, 0x06u, 0x13u, 0x51u, 0x61u, 0x07u,
    0x22u, 0x71u, 0x14u, 0x32u, 0x81u, 0x91u, 0xA1u, 0x08u, 0x23u, 0x42u, 0xB1u, 0xC1u, 0x15u, 0x52u, 0xD1u, 0xF0u,
    0x24u, 0x33u, 0x62u, 0x72u, 0x82u, 0x09u, 0x0Au, 0x16u, 0x17u, 0x18u, 0x19u, 0x1Au, 0x25u, 0x26u, 0x27u, 0x28u,
    0x29u, 0x2Au, 0x34u, 0x35u, 0x36u, 0x37u, 0x38u, 0x39u, 0x3Au, 0x43u, 0x44u, 0x45u, 0x46u, 0x47u, 0x48u, 0x49u,
    0x4Au, 0x53u, 0x54u, 0x55u, 0x56u, 0x57u, 0x58u, 0x59u, 0x5Au, 0x63u, 0x64u, 0x65u, 0x66u, 0x67u, 0x68u, 0x69u,
    0x6Au, 0x73u, 0x74u, 0x75u, 0x76u, 0x77u, 0x78u, 0x79u, 0x7Au, 0x83u, 0x84u, 0x85u, 0x86u, 0x87u, 0x88u, 0x89u,
    0x8Au, 0x92u, 0x93u, 0x94u, 0x95u, 0x96u, 0x97u, 0x98u, 0x99u, 0x9Au, 0xA2u, 0xA3u, 0xA4u, 0xA5u, 0xA6u, 0xA7u,
    0xA8u, 0xA9u, 0xAAu, 0xB2u, 0xB3u, 0xB4u, 0xB5u, 0xB6u, 0xB7u, 0xB8u, 0xB9u, 0xBAu, 0xC2u, 0xC3u, 0xC4u, 0xC5u,
    0xC6u, 0xC7u, 0xC8u, 0xC9u, 0xCAu, 0xD2u, 0xD3u, 0xD4u, 0xD5u, 0xD6u, 0xD7u, 0xD8u, 0xD9u, 0xDAu, 0xE1u, 0xE2u,
    0xE3u, 0xE4u, 0xE5u, 0xE6u, 0xE7u, 0xE8u, 0xE9u, 0xEAu, 0xF1u, 0xF2u, 0xF3u, 0xF4u, 0xF5u, 0xF6u, 0xF7u, 0xF8u,
    0xF9u, 0xFAu,
    /* AC Chroma (Tc=1, Th=1) */
    0x11u,
    0x00u, 0x02u, 0x01u, 0x02u, 0x04u, 0x04u, 0x03u, 0x04u,
    0x07u, 0x05u, 0x04u, 0x04u, 0x00u, 0x01u, 0x02u, 0x77u,
    0x00u, 0x01u, 0x02u, 0x03u, 0x11u, 0x04u, 0x05u, 0x21u, 0x31u, 0x06u, 0x12u, 0x41u, 0x51u, 0x07u, 0x61u, 0x71u,
    0x13u, 0x22u, 0x32u, 0x81u, 0x08u, 0x14u, 0x42u, 0x91u, 0xA1u, 0xB1u, 0xC1u, 0x09u, 0x23u, 0x33u, 0x52u, 0xF0u,
    0x15u, 0x62u, 0x72u, 0xD1u, 0x0Au, 0x16u, 0x24u, 0x34u, 0xE1u, 0x25u, 0xF1u, 0x17u, 0x18u, 0x19u, 0x1Au, 0x26u,
    0x27u, 0x28u, 0x29u, 0x2Au, 0x35u, 0x36u, 0x37u, 0x38u, 0x39u, 0x3Au, 0x43u, 0x44u, 0x45u, 0x46u, 0x47u, 0x48u,
    0x49u, 0x4Au, 0x53u, 0x54u, 0x55u, 0x56u, 0x57u, 0x58u, 0x59u, 0x5Au, 0x63u, 0x64u, 0x65u, 0x66u, 0x67u, 0x68u,
    0x69u, 0x6Au, 0x73u, 0x74u, 0x75u, 0x76u, 0x77u, 0x78u, 0x79u, 0x7Au, 0x82u, 0x83u, 0x84u, 0x85u, 0x86u, 0x87u,
    0x88u, 0x89u, 0x8Au, 0x92u, 0x93u, 0x94u, 0x95u, 0x96u, 0x97u, 0x98u, 0x99u, 0x9Au, 0xA2u, 0xA3u, 0xA4u, 0xA5u,
    0xA6u, 0xA7u, 0xA8u, 0xA9u, 0xAAu, 0xB2u, 0xB3u, 0xB4u, 0xB5u, 0xB6u, 0xB7u, 0xB8u, 0xB9u, 0xBAu, 0xC2u, 0xC3u,
    0xC4u, 0xC5u, 0xC6u, 0xC7u, 0xC8u, 0xC9u, 0xCAu, 0xD2u, 0xD3u, 0xD4u, 0xD5u, 0xD6u, 0xD7u, 0xD8u, 0xD9u, 0xDAu,
    0xE2u, 0xE3u, 0xE4u, 0xE5u, 0xE6u, 0xE7u, 0xE8u, 0xE9u, 0xEAu, 0xF2u, 0xF3u, 0xF4u, 0xF5u, 0xF6u, 0xF7u, 0xF8u,
    0xF9u, 0xFAu,
};

enum garnet_vt_jpeg_status garnet_vt_jpeg_inject_default_huffman(
    const uint8_t *src, size_t srcBytes,
    uint8_t *dst, size_t dstCapacity, size_t *outBytes) {
    if (!src || !dst || !outBytes) return GARNET_VT_JPEG_ERR_INVALID_ARG;
    struct garnet_vt_jpeg_info info;
    const enum garnet_vt_jpeg_status st = garnet_vt_jpeg_parse(src, srcBytes, true, &info);
    if (st != GARNET_VT_JPEG_OK) return st;
    if (!info.usesDefaultHuffman) {
        if (info.totalFrameBytes > dstCapacity) return GARNET_VT_JPEG_ERR_OVERFLOW;
        memcpy(dst, src, info.totalFrameBytes);
        *outBytes = info.totalFrameBytes;
        return GARNET_VT_JPEG_OK;
    }
    if (info.sosMarkerOffset > info.totalFrameBytes ||
        info.totalFrameBytes > SIZE_MAX - sizeof(kAnnexKDhtSegment)) {
        return GARNET_VT_JPEG_ERR_OVERFLOW;
    }
    const size_t needed = info.totalFrameBytes + sizeof(kAnnexKDhtSegment);
    if (needed > dstCapacity || needed > GARNET_VT_JPEG_MAX_BITSTREAM_BYTES) {
        return GARNET_VT_JPEG_ERR_OVERFLOW;
    }
    memcpy(dst, src, info.sosMarkerOffset);
    memcpy(dst + info.sosMarkerOffset, kAnnexKDhtSegment, sizeof(kAnnexKDhtSegment));
    memcpy(dst + info.sosMarkerOffset + sizeof(kAnnexKDhtSegment),
           src + info.sosMarkerOffset,
           info.totalFrameBytes - info.sosMarkerOffset);
    *outBytes = needed;
    return GARNET_VT_JPEG_OK;
}

enum garnet_vt_jpeg_status garnet_vt_jpeg_prepare_decode(
    const uint8_t *bitstream, size_t bitstreamBytes,
    bool allowDefaultHuffman,
    enum garnet_vt_jpeg_output_format outFmt,
    uint32_t swizzleMode,
    const struct garnet_vt_jpeg_roi *crop,
    uint64_t bitstreamVa,
    uint64_t outputVa,
    struct garnet_vt_jpeg_submit_plan *outSubmit) {
    if (!bitstream || !outSubmit) return GARNET_VT_JPEG_ERR_INVALID_ARG;
    memset(outSubmit, 0, sizeof(*outSubmit));

    enum garnet_vt_jpeg_status st =
        garnet_vt_jpeg_parse(bitstream, bitstreamBytes, allowDefaultHuffman, &outSubmit->info);
    if (st != GARNET_VT_JPEG_OK) return st;

    st = garnet_vt_jpeg_plan_decode(&outSubmit->info, outFmt, swizzleMode, crop, &outSubmit->plan);
    if (st != GARNET_VT_JPEG_OK) return st;

    return garnet_vt_jpeg_build_ib(&outSubmit->plan,
                                   bitstreamVa,
                                   (uint32_t)outSubmit->info.totalFrameBytes,
                                   outputVa,
                                   outSubmit->ibWords,
                                   GARNET_VT_JPEG_MAX_IB_DWORDS,
                                   &outSubmit->ibDwords);
}

void garnet_vt_jpeg_session_init(struct garnet_vt_jpeg_session *sess,
                                 const struct garnet_vt_jpeg_hw_ops *ops,
                                 uint64_t timeoutNs) {
    if (!sess) return;
    memset(sess, 0, sizeof(*sess));
    if (ops) sess->ops = *ops;
    sess->timeoutNs = (timeoutNs != 0ull) ? timeoutNs : 2000000000ull;
}

enum garnet_vt_jpeg_status garnet_vt_jpeg_session_decode(
    struct garnet_vt_jpeg_session *sess,
    const uint8_t *bitstream, size_t bitstreamBytes,
    bool allowDefaultHuffman,
    enum garnet_vt_jpeg_output_format outFmt,
    uint32_t swizzleMode,
    const struct garnet_vt_jpeg_roi *crop,
    uint64_t outputVa,
    uint8_t *scratchBuf, size_t scratchCap,
    struct garnet_vt_jpeg_submit_plan *outPlan) {
    if (!sess || !bitstream || bitstreamBytes == 0u || outputVa == 0ull || (outputVa & 255ull) != 0ull) {
        if (sess) ++sess->rejectedFrames;
        return GARNET_VT_JPEG_ERR_INVALID_ARG;
    }
    if (!sess->ops.is_available || !sess->ops.upload_bitstream ||
        !sess->ops.submit_ib || !sess->ops.wait_seq ||
        !sess->ops.is_available(sess->ops.ctx)) {
        ++sess->rejectedFrames;
        return GARNET_VT_JPEG_ERR_HW_UNAVAILABLE;
    }

    struct garnet_vt_jpeg_info parsed;
    enum garnet_vt_jpeg_status st =
        garnet_vt_jpeg_parse(bitstream, bitstreamBytes, allowDefaultHuffman, &parsed);
    if (st != GARNET_VT_JPEG_OK) {
        ++sess->rejectedFrames;
        return st;
    }

    const uint8_t *uploadSrc = bitstream;
    size_t uploadBytes = parsed.totalFrameBytes;
    if (parsed.usesDefaultHuffman) {
        if (!scratchBuf || scratchCap < parsed.totalFrameBytes + GARNET_VT_JPEG_ANNEX_K_DHT_BYTES) {
            ++sess->rejectedFrames;
            return GARNET_VT_JPEG_ERR_OVERFLOW;
        }
        st = garnet_vt_jpeg_inject_default_huffman(
            bitstream, bitstreamBytes, scratchBuf, scratchCap, &uploadBytes);
        if (st != GARNET_VT_JPEG_OK) {
            ++sess->rejectedFrames;
            return st;
        }
        uploadSrc = scratchBuf;
        ++sess->huffmanInjectedFrames;
    }

    uint64_t bsVa = 0ull;
    if (!sess->ops.upload_bitstream(sess->ops.ctx, uploadSrc, uploadBytes, &bsVa) ||
        bsVa == 0ull || (bsVa & 3ull) != 0ull) {
        ++sess->rejectedFrames;
        return GARNET_VT_JPEG_ERR_INVALID_ARG;
    }

    struct garnet_vt_jpeg_submit_plan localPlan;
    struct garnet_vt_jpeg_submit_plan *plan = outPlan ? outPlan : &localPlan;
    st = garnet_vt_jpeg_prepare_decode(uploadSrc, uploadBytes, false, outFmt,
                                       swizzleMode, crop, bsVa, outputVa, plan);
    if (st != GARNET_VT_JPEG_OK) {
        ++sess->rejectedFrames;
        return st;
    }

    uint64_t seq = 0ull;
    if (!sess->ops.submit_ib(sess->ops.ctx, GARNET_VT_JPEG_HW_IP,
                             plan->ibWords, plan->ibDwords, &seq)) {
        ++sess->rejectedFrames;
        return GARNET_VT_JPEG_ERR_HW_UNAVAILABLE;
    }
    ++sess->submittedFrames;

    if (!sess->ops.wait_seq(sess->ops.ctx, seq, sess->timeoutNs)) {
        return GARNET_VT_JPEG_ERR_HW_UNAVAILABLE;
    }
    ++sess->completedFrames;
    return GARNET_VT_JPEG_OK;
}
