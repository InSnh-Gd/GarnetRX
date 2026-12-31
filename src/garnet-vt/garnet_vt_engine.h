#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "garnet_vt_device.h"
#include "garnet_vt_import.h"
#include "garnet_vt_session.h"

enum garnet_vt_fence_status {
    GARNET_VT_FENCE_PENDING  = 0,
    GARNET_VT_FENCE_COMPLETE = 1,
    GARNET_VT_FENCE_ERROR    = 2,
};

struct garnet_vt_surface_ops {
    void (*retain)(const void *owner);
    void (*release)(const void *owner);
    void *(*lockSurface)(const void *owner, bool readOnly);
    void (*unlockSurface)(const void *owner, bool readOnly);
};

struct garnet_vt_decode_config {
    uint32_t fourcc;                  /* 'avc1' or 'hvc1' */
    uint32_t width;
    uint32_t height;
    uint32_t bitDepth;                /* 8 (H.264/HEVC) or 10 (HEVC Main10) */
    bool fullRange;
    const uint8_t *const *vpsNals;    /* optional out-of-band raw NALs (no start codes) */
    const size_t *vpsSizes;
    size_t vpsCount;
    const uint8_t *const *spsNals;
    const size_t *spsSizes;
    size_t spsCount;
    const uint8_t *const *ppsNals;
    const size_t *ppsSizes;
    size_t ppsCount;
    struct garnet_vt_surface_ops surfaceOps;
    uint64_t frameBudgetNs;           /* optional stream 1/fps in ns (0 = default) */
};

struct garnet_vt_decode_submit {
    const uint8_t *bitstream;         /* Annex B (nalLengthSize == 0) or length-prefixed NALs */
    size_t bitstreamBytes;
    uint8_t nalLengthSize;            /* 0 = Annex B, else 1/2/4-byte AVCC/HVCC lengths */
    const uint32_t *sliceOffsets;     /* optional pre-split Annex B slice offsets */
    uint32_t sliceCount;              /* 0 when sliceOffsets == NULL */
    const struct garnet_vt_surface *outputSurface;
    uint64_t frameBudgetNs;           /* optional per-frame override (0 = session default) */
};

struct garnet_vt_encode_config {
    uint32_t fourcc;                  /* 'avc1' or 'hvc1' */
    uint32_t width;
    uint32_t height;
    uint32_t bitDepth;                /* 8 (H.264/HEVC) or 10 (HEVC) */
    VkFormat inputFormat;             /* NV12 / P010 / BGRA / RGBA / A2R10G10B10 */
    bool fullRange;
    uint32_t fpsNumerator;
    uint32_t fpsDenominator;
    uint64_t averageBitrate;          /* 0 = CQP using qp */
    uint64_t maxBitrate;
    bool constantBitrate;
    bool lowLatency;
    int32_t qp;                       /* <= 0 uses codec default (24) */
    StdVideoH264ProfileIdc h264Profile; /* 0 = High */
    struct garnet_vt_encode_color color;
    struct garnet_vt_surface_ops surfaceOps;
    bool inBandParameterSets;         /* put SPS/PPS (and VPS) in front of every keyframe */
    bool ringBitstream;               /* outBitstream is a ring: each frame follows the previous one and may wrap */
};

struct garnet_vt_encode_submit {
    const struct garnet_vt_surface *inputSurface;
    bool forceKeyframe;
    uint8_t *outBitstream;            /* optional destination filled upon fence completion */
    size_t outBitstreamCapacity;
    int32_t qp;                       /* <= 0 uses the configured QP; ignored under bitrate control */
};

struct garnet_vt_decode_engine;
struct garnet_vt_encode_engine;

VkResult garnet_vt_decode_engine_create(struct garnet_vt_device *device,
                                        const struct garnet_vt_decode_config *config,
                                        struct garnet_vt_decode_engine **outEngine);
VkResult garnet_vt_decode_engine_submit(struct garnet_vt_decode_engine *engine,
                                        const struct garnet_vt_decode_submit *req,
                                        uint64_t *outFence);
VkResult garnet_vt_decode_engine_query_fence(struct garnet_vt_decode_engine *engine,
                                             uint64_t fence, bool wait, uint64_t timeoutNs,
                                             enum garnet_vt_fence_status *outStatus);
VkResult garnet_vt_decode_engine_flush(struct garnet_vt_decode_engine *engine, uint64_t timeoutNs);
VkResult garnet_vt_decode_engine_reset_session(struct garnet_vt_decode_engine *engine);
void garnet_vt_decode_engine_destroy(struct garnet_vt_decode_engine *engine);

VkResult garnet_vt_encode_engine_create(struct garnet_vt_device *device,
                                        const struct garnet_vt_encode_config *config,
                                        struct garnet_vt_encode_engine **outEngine);
VkResult garnet_vt_encode_engine_submit(struct garnet_vt_encode_engine *engine,
                                        const struct garnet_vt_encode_submit *req,
                                        uint64_t *outFence);
VkResult garnet_vt_encode_engine_query_fence(struct garnet_vt_encode_engine *engine,
                                             uint64_t fence, bool wait, uint64_t timeoutNs,
                                             enum garnet_vt_fence_status *outStatus,
                                             size_t *outEncodedBytes,
                                             size_t *outBitstreamOffset); /* start of the frame in outBitstream */
VkResult garnet_vt_encode_engine_flush(struct garnet_vt_encode_engine *engine, uint64_t timeoutNs);
void garnet_vt_encode_engine_destroy(struct garnet_vt_encode_engine *engine);
