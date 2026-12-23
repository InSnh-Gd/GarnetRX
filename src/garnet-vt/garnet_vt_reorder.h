#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GARNET_VT_REORDER_MAX_B     3u
#define GARNET_VT_REORDER_MAX_EMIT  5u
#define GARNET_VT_REORDER_DPB_SLOTS 4u
#define GARNET_VT_REORDER_PTS_RING  8u

enum garnet_vt_enc_pic_type {
    GARNET_VT_ENC_PIC_IDR = 0,
    GARNET_VT_ENC_PIC_P   = 1,
    GARNET_VT_ENC_PIC_B   = 2,
};

struct garnet_vt_timestamp {
    int64_t value;
    int32_t timescale;
};

struct garnet_vt_reorder_input {
    void *frame;
    void *image;
    struct garnet_vt_timestamp pts;
    struct garnet_vt_timestamp duration;
    bool forceKey;
};

struct garnet_vt_reorder_job {
    struct garnet_vt_reorder_input input;
    struct garnet_vt_timestamp dts;
    enum garnet_vt_enc_pic_type picType;
    bool isReference;
    bool av1HiddenAltref;
    bool av1EmitShowExisting;
    uint8_t setupSlot;
    int8_t l0Slot;
    int8_t l1Slot;
    bool hasKeepPosRef;
    uint8_t keepPosRefSlot;
    uint8_t temporalId;
    uint32_t displayOrder;
    uint32_t h264FrameNum;
    uint16_t h264IdrId;
    uint32_t h264UnmarkCount;
    uint32_t h264UnmarkFrameNums[2];
    uint8_t showExistingMapIdx;
};

struct garnet_vt_reorder_queue {
    uint32_t codec;
    uint32_t maxBFrames;
    bool enabled;
    bool hasAnchor;
    uint8_t currAnchorSlot;
    uint8_t prevAnchorSlot;
    uint32_t currAnchorFrameNum;
    uint32_t prevAnchorFrameNum;
    bool hasPrevAnchor;
    uint32_t midRefFrameNum;
    bool hasMidRef;
    uint32_t gopDisplay;
    uint32_t nextFrameNum;
    uint16_t nextIdrId;
    bool hasIdr;
    uint32_t pendingCount;
    struct garnet_vt_reorder_input pending[GARNET_VT_REORDER_MAX_B];

    /* Arrival-order PTS FIFO for monotonic DTS <= PTS assignment. */
    struct garnet_vt_timestamp ptsRing[GARNET_VT_REORDER_PTS_RING];
    uint32_t ptsHead;
    uint32_t ptsCount;
    uint64_t arrivalCount;
    uint64_t emitDecodeIndex;
    struct garnet_vt_timestamp firstPts;
    struct garnet_vt_timestamp firstDur;
    bool hasFirstPts;
};

bool garnet_vt_reorder_codec_supported(uint32_t fourcc);
uint32_t garnet_vt_reorder_dpb_slots_for_max_b(uint32_t maxBFrames);
bool garnet_vt_reorder_init(struct garnet_vt_reorder_queue *q, uint32_t fourcc, uint32_t maxBFrames);

/*
 * Push one input frame in display order. Writes 0..GARNET_VT_REORDER_MAX_EMIT
 * encode/emit jobs into `jobs` and sets `*jobCount`.
 */
bool garnet_vt_reorder_push(struct garnet_vt_reorder_queue *q,
                            const struct garnet_vt_reorder_input *input,
                            struct garnet_vt_reorder_job jobs[GARNET_VT_REORDER_MAX_EMIT],
                            uint32_t *jobCount);

/*
 * Flush all pending buffered frames (e.g. EOS or mid-stream reset).
 */
void garnet_vt_reorder_flush(struct garnet_vt_reorder_queue *q,
                             struct garnet_vt_reorder_job jobs[GARNET_VT_REORDER_MAX_EMIT],
                             uint32_t *jobCount);

#define GARNET_VT_REORDER_MAX_ABANDON (GARNET_VT_REORDER_MAX_EMIT + GARNET_VT_REORDER_MAX_B)

/*
 * After jobs[firstJob] failed, list the frames still owed a callback: those of the remaining jobs in decode order,
 * then the queued inputs, each once. Frames of earlier jobs are delivered by those jobs, except an AV1 hidden
 * frame, which its later show_existing job stands for. The queue itself is not changed.
 */
uint32_t garnet_vt_reorder_abandon(const struct garnet_vt_reorder_queue *q,
                                   const struct garnet_vt_reorder_job *jobs, uint32_t firstJob, uint32_t jobCount,
                                   void *frames[GARNET_VT_REORDER_MAX_ABANDON]);

/*
 * Compare two timestamps (<0, 0, >0) using exact 128-bit cross-multiplication.
 */
int garnet_vt_timestamp_compare(struct garnet_vt_timestamp a, struct garnet_vt_timestamp b);

/*
 * Encode a 3-byte AV1 OBU_FRAME_HEADER with show_existing_frame=1 for `mapIdx` (0..7).
 */
size_t garnet_vt_av1_write_show_existing_obu(uint8_t mapIdx, uint8_t out[3]);
