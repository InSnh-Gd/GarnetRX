#include "garnet_vt_reorder.h"

#include <string.h>

/* Keep POC (2*displayOrder) and AV1 8-bit OrderHint well below wrap inside any mini-GOP. */
#define GARNET_VT_REORDER_MAX_GOP_DISPLAY 248u

bool garnet_vt_reorder_codec_supported(uint32_t fourcc) {
    return fourcc == 'avc1' || fourcc == 'hvc1' || fourcc == 'av01';
}

uint32_t garnet_vt_reorder_dpb_slots_for_max_b(uint32_t maxBFrames) {
    if (maxBFrames == 0u) return 2u;
    if (maxBFrames <= 2u) return 3u;
    return GARNET_VT_REORDER_DPB_SLOTS;
}

bool garnet_vt_reorder_init(struct garnet_vt_reorder_queue *q, uint32_t fourcc, uint32_t maxBFrames) {
    if (!q) return false;
    *q = (struct garnet_vt_reorder_queue){0};
    if (maxBFrames == 0u) {
        q->codec = fourcc;
        return true;
    }
    if (!garnet_vt_reorder_codec_supported(fourcc)) return false;
    const uint32_t codecMaxB = (fourcc == 'av01') ? 2u : GARNET_VT_REORDER_MAX_B;
    if (maxBFrames > codecMaxB) maxBFrames = codecMaxB;
    q->codec = fourcc;
    q->maxBFrames = maxBFrames;
    q->enabled = true;
    return true;
}

int garnet_vt_timestamp_compare(struct garnet_vt_timestamp a, struct garnet_vt_timestamp b) {
    if (a.timescale <= 0 || b.timescale <= 0) return 0;
    const __int128 lhs = (__int128)a.value * (__int128)b.timescale;
    const __int128 rhs = (__int128)b.value * (__int128)a.timescale;
    return lhs < rhs ? -1 : (lhs > rhs ? 1 : 0);
}

size_t garnet_vt_av1_write_show_existing_obu(uint8_t mapIdx, uint8_t out[3]) {
    /* OBU_FRAME_HEADER (type=3, has_size_field=1 -> (3<<3)|2 = 0x1A), size=1, show_existing_frame=1 + mapIdx + trailing_one_bit. */
    out[0] = 0x1Au;
    out[1] = 0x01u;
    out[2] = (uint8_t)(0x88u | ((mapIdx & 7u) << 4));
    return 3u;
}

static struct garnet_vt_timestamp shift_back_ts(struct garnet_vt_timestamp base,
                                                struct garnet_vt_timestamp dur,
                                                uint64_t steps) {
    if (steps == 0u || base.timescale <= 0) return base;
    int64_t stepTicks = 1;
    if (dur.timescale > 0 && dur.value > 0) {
        if (dur.timescale == base.timescale) {
            stepTicks = dur.value;
        } else {
            const __int128 scaled = ((__int128)dur.value * (__int128)base.timescale) / (__int128)dur.timescale;
            stepTicks = scaled > 0 ? (int64_t)scaled : 1;
        }
    }
    return (struct garnet_vt_timestamp){
        .value = base.value - (int64_t)steps * stepTicks,
        .timescale = base.timescale,
    };
}

static void record_arrival_pts(struct garnet_vt_reorder_queue *q,
                               struct garnet_vt_timestamp pts,
                               struct garnet_vt_timestamp dur) {
    if (!q->hasFirstPts) {
        q->firstPts = pts;
        q->firstDur = dur;
        q->hasFirstPts = true;
    }
    const uint32_t tail = (q->ptsHead + q->ptsCount) % GARNET_VT_REORDER_PTS_RING;
    q->ptsRing[tail] = pts;
    if (q->ptsCount < GARNET_VT_REORDER_PTS_RING) {
        ++q->ptsCount;
    } else {
        q->ptsHead = (q->ptsHead + 1u) % GARNET_VT_REORDER_PTS_RING;
    }
    ++q->arrivalCount;
}

static struct garnet_vt_timestamp next_h264_dts(struct garnet_vt_reorder_queue *q,
                                                struct garnet_vt_timestamp fallbackPts) {
    if (!q->enabled) return fallbackPts;
    const uint64_t idx = q->emitDecodeIndex++;
    if (idx < q->maxBFrames) {
        return shift_back_ts(q->firstPts, q->firstDur, q->maxBFrames - idx);
    }
    if (q->ptsCount > 0u) {
        const struct garnet_vt_timestamp ts = q->ptsRing[q->ptsHead];
        q->ptsHead = (q->ptsHead + 1u) % GARNET_VT_REORDER_PTS_RING;
        --q->ptsCount;
        return ts;
    }
    return fallbackPts;
}

static void emit_idr(struct garnet_vt_reorder_queue *q,
                     const struct garnet_vt_reorder_input *input,
                     struct garnet_vt_reorder_job *jobs,
                     uint32_t *jobCount) {
    const uint16_t idrId = q->hasIdr ? (uint16_t)(q->nextIdrId + 1u) : 0u;
    q->hasIdr = true;
    q->nextIdrId = idrId;
    q->hasAnchor = true;
    q->prevAnchorSlot = 0u;
    q->currAnchorSlot = 0u;
    q->currAnchorFrameNum = 0u;
    q->prevAnchorFrameNum = 0u;
    q->hasPrevAnchor = false;
    q->midRefFrameNum = 0u;
    q->hasMidRef = false;
    q->gopDisplay = 1u;
    q->nextFrameNum = 1u;

    struct garnet_vt_reorder_job *job = &jobs[(*jobCount)++];
    *job = (struct garnet_vt_reorder_job){
        .input = *input,
        .dts = q->codec == 'av01' ? input->pts : next_h264_dts(q, input->pts),
        .picType = GARNET_VT_ENC_PIC_IDR,
        .isReference = true,
        .setupSlot = 0u,
        .l0Slot = -1,
        .l1Slot = -1,
        .displayOrder = 0u,
        .h264FrameNum = 0u,
        .h264IdrId = idrId,
    };
}

static void emit_minigop(struct garnet_vt_reorder_queue *q,
                         const struct garnet_vt_reorder_input *anchor,
                         const struct garnet_vt_reorder_input *bFrames,
                         uint32_t bCount,
                         struct garnet_vt_reorder_job *jobs,
                         uint32_t *jobCount) {
    const uint8_t l0 = q->currAnchorSlot;
    const uint8_t setupAnchor = (uint8_t)(l0 ^ 1u);
    const uint32_t baseDisplay = q->gopDisplay;
    const uint32_t anchorDisplay = baseDisplay + bCount;
    const uint32_t anchorFrameNum = q->nextFrameNum;
    const bool isAv1 = q->codec == 'av01';
    const bool av1Hidden = isAv1 && bCount > 0u;

    /* 1. Encode the anchor P-frame referencing previous anchor `l0`. */
    struct garnet_vt_reorder_job *pJob = &jobs[(*jobCount)++];
    *pJob = (struct garnet_vt_reorder_job){
        .input = *anchor,
        .dts = isAv1 ? anchor->pts : next_h264_dts(q, anchor->pts),
        .picType = GARNET_VT_ENC_PIC_P,
        .isReference = true,
        .av1HiddenAltref = av1Hidden,
        .setupSlot = setupAnchor,
        .l0Slot = (int8_t)l0,
        .l1Slot = -1,
        .displayOrder = anchorDisplay,
        .h264FrameNum = anchorFrameNum,
        .h264IdrId = q->nextIdrId,
    };
    if (!isAv1 && q->hasMidRef) {
        pJob->h264UnmarkFrameNums[pJob->h264UnmarkCount++] = q->midRefFrameNum;
        if (q->hasPrevAnchor)
            pJob->h264UnmarkFrameNums[pJob->h264UnmarkCount++] = q->prevAnchorFrameNum;
    }

    /* H.264 frame_num increments once after the reference P; non-ref B-frames share the next value. */
    const uint32_t bFrameNum = anchorFrameNum + 1u;
    q->prevAnchorSlot = l0;
    q->currAnchorSlot = setupAnchor;
    q->prevAnchorFrameNum = q->currAnchorFrameNum;
    q->hasPrevAnchor = true;
    q->currAnchorFrameNum = anchorFrameNum;
    q->hasMidRef = false;
    q->gopDisplay = anchorDisplay + 1u;
    q->nextFrameNum = bFrameNum;

    /* 2. Emit buffered B-frames: flat mini-GOP for 1..2 B-frames, 2-level hierarchical pyramid for 3 B-frames. */
    if (!isAv1 && bCount == 3u) {
        /* Middle reference B (Tid=1, slot=2) predicts from (L0=prevAnchor, L1=currAnchor). */
        struct garnet_vt_reorder_job *midJob = &jobs[(*jobCount)++];
        *midJob = (struct garnet_vt_reorder_job){
            .input = bFrames[1],
            .dts = next_h264_dts(q, bFrames[1].pts),
            .picType = GARNET_VT_ENC_PIC_B,
            .isReference = true,
            .setupSlot = 2u,
            .l0Slot = (int8_t)l0,
            .l1Slot = (int8_t)setupAnchor,
            .temporalId = 1u,
            .displayOrder = baseDisplay + 1u,
            .h264FrameNum = bFrameNum,
            .h264IdrId = q->nextIdrId,
        };
        q->midRefFrameNum = bFrameNum;
        q->hasMidRef = true;
        const uint32_t leafFrameNum = bFrameNum + 1u;
        q->nextFrameNum = leafFrameNum;

        /* Left leaf B (Tid=2, slot=3) predicts from (L0=prevAnchor, L1=midRefSlot 2) and retains currAnchor in RPS. */
        struct garnet_vt_reorder_job *leftJob = &jobs[(*jobCount)++];
        *leftJob = (struct garnet_vt_reorder_job){
            .input = bFrames[0],
            .dts = next_h264_dts(q, bFrames[0].pts),
            .picType = GARNET_VT_ENC_PIC_B,
            .isReference = false,
            .setupSlot = 3u,
            .l0Slot = (int8_t)l0,
            .l1Slot = 2,
            .hasKeepPosRef = true,
            .keepPosRefSlot = setupAnchor,
            .temporalId = 2u,
            .displayOrder = baseDisplay,
            .h264FrameNum = leafFrameNum,
            .h264IdrId = q->nextIdrId,
        };

        /* Right leaf B (Tid=2, slot=3) predicts from (L0=midRefSlot 2, L1=currAnchor). */
        struct garnet_vt_reorder_job *rightJob = &jobs[(*jobCount)++];
        *rightJob = (struct garnet_vt_reorder_job){
            .input = bFrames[2],
            .dts = next_h264_dts(q, bFrames[2].pts),
            .picType = GARNET_VT_ENC_PIC_B,
            .isReference = false,
            .setupSlot = 3u,
            .l0Slot = 2,
            .l1Slot = (int8_t)setupAnchor,
            .temporalId = 2u,
            .displayOrder = baseDisplay + 2u,
            .h264FrameNum = leafFrameNum,
            .h264IdrId = q->nextIdrId,
        };
    } else {
        for (uint32_t i = 0u; i < bCount; ++i) {
            struct garnet_vt_reorder_job *bJob = &jobs[(*jobCount)++];
            *bJob = (struct garnet_vt_reorder_job){
                .input = bFrames[i],
                .dts = isAv1 ? bFrames[i].pts : next_h264_dts(q, bFrames[i].pts),
                .picType = GARNET_VT_ENC_PIC_B,
                .isReference = false,
                .setupSlot = 2u,
                .l0Slot = (int8_t)l0,
                .l1Slot = (int8_t)setupAnchor,
                .temporalId = 1u,
                .displayOrder = baseDisplay + i,
                .h264FrameNum = bFrameNum,
                .h264IdrId = q->nextIdrId,
            };
        }
    }

    /* 3. For AV1 hidden ALTREF, emit show_existing_frame for the anchor at its display PTS. */
    if (av1Hidden) {
        struct garnet_vt_reorder_input showInput = *anchor;
        showInput.image = NULL; /* Pixel buffer already consumed & released by the hidden anchor job. */
        struct garnet_vt_reorder_job *showJob = &jobs[(*jobCount)++];
        *showJob = (struct garnet_vt_reorder_job){
            .input = showInput,
            .dts = anchor->pts,
            .picType = GARNET_VT_ENC_PIC_P,
            .isReference = false,
            .av1EmitShowExisting = true,
            .setupSlot = setupAnchor,
            .l0Slot = -1,
            .l1Slot = -1,
            .displayOrder = anchorDisplay,
            .showExistingMapIdx = setupAnchor,
        };
    }
}

void garnet_vt_reorder_flush(struct garnet_vt_reorder_queue *q,
                             struct garnet_vt_reorder_job jobs[GARNET_VT_REORDER_MAX_EMIT],
                             uint32_t *jobCount) {
    if (jobCount) *jobCount = 0u;
    if (!q || !jobs || !jobCount || q->pendingCount == 0u) return;

    const uint32_t count = q->pendingCount;
    struct garnet_vt_reorder_input saved[GARNET_VT_REORDER_MAX_B];
    memcpy(saved, q->pending, count * sizeof(saved[0]));
    q->pendingCount = 0u;

    /* Promote the last buffered frame to a P anchor; any earlier frames remain B-frames. */
    emit_minigop(q, &saved[count - 1u], saved, count - 1u, jobs, jobCount);
}

static void add_owed_frame(void *frames[GARNET_VT_REORDER_MAX_ABANDON], uint32_t *count, void *frame) {
    for (uint32_t i = 0; i < *count; ++i)
        if (frames[i] == frame) return;
    if (*count < GARNET_VT_REORDER_MAX_ABANDON) frames[(*count)++] = frame;
}

uint32_t garnet_vt_reorder_abandon(const struct garnet_vt_reorder_queue *q,
                                   const struct garnet_vt_reorder_job *jobs, uint32_t firstJob, uint32_t jobCount,
                                   void *frames[GARNET_VT_REORDER_MAX_ABANDON]) {
    uint32_t count = 0;
    for (uint32_t i = firstJob; i < jobCount; ++i) add_owed_frame(frames, &count, jobs[i].input.frame);
    for (uint32_t i = 0; i < q->pendingCount; ++i) add_owed_frame(frames, &count, q->pending[i].frame);
    return count;
}

bool garnet_vt_reorder_push(struct garnet_vt_reorder_queue *q,
                            const struct garnet_vt_reorder_input *input,
                            struct garnet_vt_reorder_job jobs[GARNET_VT_REORDER_MAX_EMIT],
                            uint32_t *jobCount) {
    if (!q || !input || !jobs || !jobCount) return false;
    *jobCount = 0u;

    record_arrival_pts(q, input->pts, input->duration);

    if (!q->enabled) {
        const bool needIdr = input->forceKey || !q->hasAnchor ||
                             q->gopDisplay >= GARNET_VT_REORDER_MAX_GOP_DISPLAY;
        if (needIdr) emit_idr(q, input, jobs, jobCount);
        else emit_minigop(q, input, NULL, 0u, jobs, jobCount);
        return true;
    }

    const bool willWrap = q->hasAnchor &&
                          (q->gopDisplay + q->pendingCount + 1u > GARNET_VT_REORDER_MAX_GOP_DISPLAY);
    const bool needIdr = input->forceKey || !q->hasAnchor || willWrap;
    if (needIdr) {
        if (q->pendingCount > 0u) {
            garnet_vt_reorder_flush(q, jobs, jobCount);
        }
        emit_idr(q, input, jobs, jobCount);
        return true;
    }

    if (q->pendingCount < q->maxBFrames) {
        q->pending[q->pendingCount++] = *input;
        return true;
    }

    const uint32_t bCount = q->pendingCount;
    struct garnet_vt_reorder_input saved[GARNET_VT_REORDER_MAX_B];
    memcpy(saved, q->pending, bCount * sizeof(saved[0]));
    q->pendingCount = 0u;
    emit_minigop(q, input, saved, bCount, jobs, jobCount);
    return true;
}
