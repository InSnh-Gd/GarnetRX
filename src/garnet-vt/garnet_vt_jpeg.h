#pragma once

#include "garnet_vt_jpeg_pure.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Standard ITU-T T.81 Annex K DHT segment size (2-byte marker + 2-byte length
 * + DC luma + DC chroma + AC luma + AC chroma tables = 420 bytes).
 */
#define GARNET_VT_JPEG_ANNEX_K_DHT_BYTES 420u

struct garnet_vt_jpeg_submit_plan {
    struct garnet_vt_jpeg_info info;
    struct garnet_vt_jpeg_plan plan;
    uint32_t ibWords[GARNET_VT_JPEG_MAX_IB_DWORDS];
    size_t ibDwords;
};

/*
 * Inject standard ITU-T T.81 Annex K Huffman tables immediately before SOS for
 * baseline MJPEG frames that omit DHT. Writes the complete JPEG into `dst`.
 */
enum garnet_vt_jpeg_status garnet_vt_jpeg_inject_default_huffman(
    const uint8_t *src, size_t srcBytes,
    uint8_t *dst, size_t dstCapacity, size_t *outBytes);

/*
 * Parse a baseline JPEG bitstream, plan its VCN 5.0 output surface layout, and
 * build the corresponding JPEG 5.0 JRBC indirect buffer.
 */
enum garnet_vt_jpeg_status garnet_vt_jpeg_prepare_decode(
    const uint8_t *bitstream, size_t bitstreamBytes,
    bool allowDefaultHuffman,
    enum garnet_vt_jpeg_output_format outFmt,
    uint32_t swizzleMode,
    const struct garnet_vt_jpeg_roi *crop,
    uint64_t bitstreamVa,
    uint64_t outputVa,
    struct garnet_vt_jpeg_submit_plan *outSubmit);

/* Kernel RDNA4N_HW_IP_VCN_JPEG submit/wait transport callbacks for libgarnetvt / GarnetVADriver. */
#define GARNET_VT_JPEG_HW_IP 4u /* matches RDNA4N_HW_IP_VCN_JPEG */

struct garnet_vt_jpeg_hw_ops {
    void *ctx;
    bool (*is_available)(void *ctx);
    bool (*upload_bitstream)(void *ctx, const uint8_t *data, size_t bytes, uint64_t *outVa);
    bool (*submit_ib)(void *ctx, uint32_t hwIp, const uint32_t *ibWords, size_t ibDwords, uint64_t *outSeq);
    bool (*wait_seq)(void *ctx, uint64_t seq, uint64_t timeoutNs);
};

struct garnet_vt_jpeg_session {
    struct garnet_vt_jpeg_hw_ops ops;
    uint64_t timeoutNs;
    uint64_t submittedFrames;
    uint64_t completedFrames;
    uint64_t rejectedFrames;
    uint64_t huffmanInjectedFrames;
};

void garnet_vt_jpeg_session_init(struct garnet_vt_jpeg_session *sess,
                                 const struct garnet_vt_jpeg_hw_ops *ops,
                                 uint64_t timeoutNs);

/*
 * End-to-end fail-closed JPEG 5.0 hardware decode dispatch: validates the
 * bitstream, injects ITU-T T.81 Annex K Huffman tables for MJPEG frames that
 * omit DHT, plans output layout, builds the JRBC IB, submits to
 * RDNA4N_HW_IP_VCN_JPEG, and waits for completion.
 */
enum garnet_vt_jpeg_status garnet_vt_jpeg_session_decode(
    struct garnet_vt_jpeg_session *sess,
    const uint8_t *bitstream, size_t bitstreamBytes,
    bool allowDefaultHuffman,
    enum garnet_vt_jpeg_output_format outFmt,
    uint32_t swizzleMode,
    const struct garnet_vt_jpeg_roi *crop,
    uint64_t outputVa,
    uint8_t *scratchBuf, size_t scratchCap,
    struct garnet_vt_jpeg_submit_plan *outPlan);

#ifdef __cplusplus
}
#endif
