#include "garnet_vt_av1_decode.h"
#include "garnet_vt_av1_bits.h"

#include <string.h>

enum {
    maxTiles = 256,
    gmIdentity = 0,
    gmTranslation = 1,
    gmRotZoom = 2,
    gmAffine = 3,
    warpedModelPrecBits = 16,
    gmAbsAlphaBits = 12,
    gmAlphaPrecBits = 15,
    gmAbsTransOnlyBits = 9,
    gmTransOnlyPrecBits = 3,
    gmAbsTransBits = 12,
    gmTransPrecBits = 6,
};

struct av1_frame {
    StdVideoDecodeAV1PictureInfo standard;
    StdVideoAV1TileInfo tiles;
    StdVideoAV1Quantization quant;
    StdVideoAV1CDEF cdef;
    StdVideoAV1LoopRestoration restoration;
    struct garnet_vt_av1_reference reference;
    VkVideoDecodeAV1PictureInfoKHR info;
    uint16_t colStarts[STD_VIDEO_AV1_MAX_TILE_COLS + 1], rowStarts[STD_VIDEO_AV1_MAX_TILE_ROWS + 1];
    uint16_t colWidths[STD_VIDEO_AV1_MAX_TILE_COLS], rowHeights[STD_VIDEO_AV1_MAX_TILE_ROWS];
    uint32_t tileOffsets[maxTiles], tileSizes[maxTiles];
    uint32_t width, height;
    unsigned colBits, rowBits, tileCount, validLogical;
    uint8_t showExistingIdx;
    bool key, showFrame, showableFrame, showExisting;
};

static int av1_signed(struct av1_bits *reader, unsigned width) {
    const unsigned value = av1_read(reader, width);
    return (int)value - ((value & (1u << (width - 1))) ? (1 << width) : 0);
}

static unsigned av1_log2(unsigned block, unsigned target) {
    unsigned count = 0;
    while (block < target) {
        block *= 2;
        ++count;
    }
    return count;
}

static unsigned av1_ns(struct av1_bits *reader, unsigned maximum) {
    if (maximum <= 1) return 0;
    const unsigned width = av1_log2(1, maximum);
    const unsigned split = (1u << width) - maximum;
    const unsigned prefix = av1_read(reader, width - 1);
    return prefix < split ? prefix : prefix * 2 - split + av1_read(reader, 1);
}

static int32_t av1_asr32(int32_t value, unsigned shift) {
    if (value >= 0) return value >> shift;
    return -((-(value + 1)) >> shift) - 1;
}

static int32_t av1_shl32(int32_t value, unsigned shift) {
    return (int32_t)((uint32_t)value << shift);
}

static int av1_decode_subexp(struct av1_bits *reader, int numSyms) {
    int i = 0;
    int mk = 0;
    const int k = 3;
    while (!reader->invalid) {
        const int b2 = i ? k + i - 1 : k;
        const int a = 1 << b2;
        if (numSyms <= mk + 3 * a)
            return (int)av1_ns(reader, (unsigned)(numSyms - mk)) + mk;
        if (av1_read(reader, 1)) {
            ++i;
            mk += a;
        } else {
            return (int)av1_read(reader, (unsigned)b2) + mk;
        }
    }
    return 0;
}

static int av1_inverse_recenter(int r, int v) {
    if (v > 2 * r) return v;
    if (v & 1) return r - ((v + 1) >> 1);
    return r + (v >> 1);
}

static int av1_decode_unsigned_subexp_with_ref(struct av1_bits *reader, int mx, int r) {
    const int v = av1_decode_subexp(reader, mx);
    if ((r << 1) <= mx) return av1_inverse_recenter(r, v);
    return mx - 1 - av1_inverse_recenter(mx - 1 - r, v);
}

static int av1_decode_signed_subexp_with_ref(struct av1_bits *reader, int low, int high, int r) {
    return av1_decode_unsigned_subexp_with_ref(reader, high - low, r - low) + low;
}

static void init_identity_global_motion(StdVideoAV1GlobalMotion *gm) {
    *gm = (StdVideoAV1GlobalMotion){0};
    for (unsigned ref = 0; ref < STD_VIDEO_AV1_NUM_REF_FRAMES; ++ref) {
        gm->GmType[ref] = gmIdentity;
        gm->gm_params[ref][2] = 1 << warpedModelPrecBits;
        gm->gm_params[ref][5] = 1 << warpedModelPrecBits;
    }
}

static void read_global_param(struct av1_bits *reader, StdVideoAV1GlobalMotion *gm,
                              const StdVideoAV1GlobalMotion *prev, unsigned type, unsigned ref,
                              unsigned idx, bool highPrecision) {
    unsigned absBits = gmAbsAlphaBits;
    unsigned precBits = gmAlphaPrecBits;
    if (idx < 2) {
        if (type == gmTranslation) {
            absBits = gmAbsTransOnlyBits - !highPrecision;
            precBits = gmTransOnlyPrecBits - !highPrecision;
        } else {
            absBits = gmAbsTransBits;
            precBits = gmTransPrecBits;
        }
    }
    const unsigned precDiff = warpedModelPrecBits - precBits;
    const int32_t round = (idx % 3) == 2 ? (1 << warpedModelPrecBits) : 0;
    const int32_t sub = (idx % 3) == 2 ? (1 << precBits) : 0;
    const int mx = 1 << absBits;
    int r = av1_asr32(prev->gm_params[ref][idx], precDiff) - sub;
    if (r < -mx) r = -mx;
    if (r > mx) r = mx;
    const int decoded = av1_decode_signed_subexp_with_ref(reader, -mx, mx + 1, r);
    gm->gm_params[ref][idx] = av1_shl32(decoded, precDiff) + round;
}

static void av1_global_motion(struct av1_bits *reader, struct av1_frame *frame,
                              const StdVideoAV1GlobalMotion *prev, bool intra) {
    StdVideoAV1GlobalMotion *gm = &frame->reference.globalMotion;
    init_identity_global_motion(gm);
    frame->standard.pGlobalMotion = gm;
    if (intra) return;
    const bool hp = frame->standard.flags.allow_high_precision_mv != 0;
    for (unsigned ref = STD_VIDEO_AV1_REFERENCE_NAME_LAST_FRAME;
         ref <= STD_VIDEO_AV1_REFERENCE_NAME_ALTREF_FRAME; ++ref) {
        unsigned type = gmIdentity;
        if (av1_read(reader, 1)) {
            if (av1_read(reader, 1)) type = gmRotZoom;
            else type = av1_read(reader, 1) ? gmTranslation : gmAffine;
        }
        gm->GmType[ref] = (uint8_t)type;
        if (type >= gmRotZoom) {
            read_global_param(reader, gm, prev, type, ref, 2, hp);
            read_global_param(reader, gm, prev, type, ref, 3, hp);
            if (type == gmAffine) {
                read_global_param(reader, gm, prev, type, ref, 4, hp);
                read_global_param(reader, gm, prev, type, ref, 5, hp);
            } else {
                gm->gm_params[ref][4] = -gm->gm_params[ref][3];
                gm->gm_params[ref][5] = gm->gm_params[ref][2];
            }
        }
        if (type >= gmTranslation) {
            read_global_param(reader, gm, prev, type, ref, 0, hp);
            read_global_param(reader, gm, prev, type, ref, 1, hp);
        }
    }
}

static unsigned tile_axis(struct av1_bits *reader, bool uniform, unsigned blocks, unsigned step, unsigned maximum,
                          unsigned miPerBlock, uint16_t *starts, uint16_t *sizes) {
    unsigned count = 0;
    for (unsigned start = 0; start < blocks; ++count) {
        if (count == 64) return 0;
        const unsigned remaining = blocks - start;
        const unsigned run = uniform ? (step < remaining ? step : remaining) :
            1 + av1_ns(reader, maximum < remaining ? maximum : remaining);
        starts[count] = start * miPerBlock;
        sizes[count] = run - 1;
        start += run;
    }
    starts[count] = blocks * miPerBlock;
    return count;
}

static bool av1_tiles(struct av1_bits *reader, struct av1_frame *frame, bool largeBlocks) {
    const unsigned block = largeBlocks ? 128 : 64;
    const unsigned across = (frame->width + block - 1) / block, down = (frame->height + block - 1) / block;
    const unsigned maxWidth = 4096 / block, maxArea = (4096 * 2304) / (block * block);
    const unsigned minCols = av1_log2(maxWidth, across);
    const unsigned maxCols = av1_log2(1, across < 64 ? across : 64), maxRows = av1_log2(1, down < 64 ? down : 64);
    const unsigned minTiles = av1_log2(maxArea, across * down);
    const unsigned minimum = minTiles > minCols ? minTiles : minCols;
    StdVideoAV1TileInfo *tiles = &frame->tiles;
    const bool uniform = (tiles->flags.uniform_tile_spacing_flag = av1_read(reader, 1));
    unsigned rows, columns;
    if (uniform) {
        frame->colBits = minCols;
        while (frame->colBits < maxCols && av1_read(reader, 1)) ++frame->colBits;
        frame->rowBits = minimum > frame->colBits ? minimum - frame->colBits : 0;
        if (frame->rowBits > maxRows) return false;
        while (frame->rowBits < maxRows && av1_read(reader, 1)) ++frame->rowBits;
        const unsigned colStep = (across + (1u << frame->colBits) - 1) >> frame->colBits;
        const unsigned rowStep = (down + (1u << frame->rowBits) - 1) >> frame->rowBits;
        columns = tile_axis(reader, true, across, colStep, 0, block / 4, frame->colStarts, frame->colWidths);
        rows = tile_axis(reader, true, down, rowStep, 0, block / 4, frame->rowStarts, frame->rowHeights);
    } else {
        columns = tile_axis(reader, false, across, 0, maxWidth, block / 4, frame->colStarts, frame->colWidths);
        if (!columns) return false;
        unsigned widest = 1;
        for (unsigned col = 0; col < columns; ++col) if (frame->colWidths[col] >= widest) widest = frame->colWidths[col] + 1;
        const unsigned area = minimum ? (across * down) >> (minimum + 1) : across * down;
        unsigned maxHeight = area / widest;
        if (!maxHeight) maxHeight = 1;
        rows = tile_axis(reader, false, down, 0, maxHeight, block / 4, frame->rowStarts, frame->rowHeights);
        frame->colBits = av1_log2(1, columns);
        frame->rowBits = av1_log2(1, rows);
    }
    if (!columns || !rows || columns * rows > maxTiles) return false;
    tiles->TileCols = columns;
    tiles->TileRows = rows;
    tiles->pMiColStarts = frame->colStarts;
    tiles->pMiRowStarts = frame->rowStarts;
    tiles->pWidthInSbsMinus1 = frame->colWidths;
    tiles->pHeightInSbsMinus1 = frame->rowHeights;
    if (frame->colBits || frame->rowBits) {
        tiles->context_update_tile_id = av1_read(reader, frame->colBits + frame->rowBits);
        tiles->tile_size_bytes_minus_1 = av1_read(reader, 2);
    }
    return tiles->context_update_tile_id < columns * rows && !reader->invalid;
}

static int8_t read_delta(struct av1_bits *reader) {
    return av1_read(reader, 1) ? av1_signed(reader, 7) : 0;
}

static void av1_default_loop_filter_deltas(StdVideoAV1LoopFilter *filter) {
    static const int8_t defaults[STD_VIDEO_AV1_TOTAL_REFS_PER_FRAME] = {1, 0, 0, 0, -1, 0, -1, -1};
    memcpy(filter->loop_filter_ref_deltas, defaults, sizeof(defaults));
    memset(filter->loop_filter_mode_deltas, 0, sizeof(filter->loop_filter_mode_deltas));
}

static bool av1_filters(struct av1_bits *reader, struct av1_frame *frame, const struct garnet_vt_av1_parameters *parameters) {
    StdVideoDecodeAV1PictureInfo *standard = &frame->standard;
    StdVideoAV1Quantization *quant = &frame->quant;
    quant->base_q_idx = av1_read(reader, 8);
    quant->DeltaQYDc = read_delta(reader);
    quant->flags.diff_uv_delta = parameters->color.flags.separate_uv_delta_q && av1_read(reader, 1);
    quant->DeltaQUDc = read_delta(reader);
    quant->DeltaQUAc = read_delta(reader);
    quant->DeltaQVDc = quant->flags.diff_uv_delta ? read_delta(reader) : quant->DeltaQUDc;
    quant->DeltaQVAc = quant->flags.diff_uv_delta ? read_delta(reader) : quant->DeltaQUAc;
    if ((quant->flags.using_qmatrix = av1_read(reader, 1))) {
        quant->qm_y = av1_read(reader, 4);
        quant->qm_u = av1_read(reader, 4);
        quant->qm_v = parameters->color.flags.separate_uv_delta_q ? av1_read(reader, 4) : quant->qm_u;
    }
    StdVideoAV1Segmentation *seg = &frame->reference.segmentation;
    if ((standard->flags.segmentation_enabled = av1_read(reader, 1))) {
        const bool independent = standard->primary_ref_frame == STD_VIDEO_AV1_PRIMARY_REF_NONE;
        standard->flags.segmentation_update_map = independent || av1_read(reader, 1);
        standard->flags.segmentation_temporal_update = !independent && standard->flags.segmentation_update_map && av1_read(reader, 1);
        standard->flags.segmentation_update_data = independent || av1_read(reader, 1);
        if (standard->flags.segmentation_update_data) {
            *seg = (StdVideoAV1Segmentation){0};
            static const uint8_t bits[] = {8, 6, 6, 6, 6, 3, 0, 0};
            for (unsigned index = 0; index < STD_VIDEO_AV1_MAX_SEGMENTS; ++index) {
                for (unsigned feature = 0; feature < sizeof(bits); ++feature) {
                    if (!av1_read(reader, 1)) continue;
                    seg->FeatureEnabled[index] |= 1u << feature;
                    int value = feature < 5 ? av1_signed(reader, bits[feature] + 1) : (int)av1_read(reader, bits[feature]);
                    if (feature < 5 && value == -(1 << bits[feature])) ++value;
                    seg->FeatureData[index][feature] = value;
                }
            }
        }
    } else {
        *seg = (StdVideoAV1Segmentation){0};
    }
    bool codedLossless = !quant->DeltaQYDc && !quant->DeltaQUDc && !quant->DeltaQUAc && !quant->DeltaQVDc && !quant->DeltaQVAc;
    for (unsigned index = 0; codedLossless && index < STD_VIDEO_AV1_MAX_SEGMENTS; ++index) {
        const int indexQ = quant->base_q_idx + ((seg->FeatureEnabled[index] & 1u) ? seg->FeatureData[index][0] : 0);
        codedLossless = indexQ <= 0;
    }
    if (quant->base_q_idx && (standard->flags.delta_q_present = av1_read(reader, 1))) {
        standard->delta_q_res = av1_read(reader, 2);
        if (!standard->flags.allow_intrabc && (standard->flags.delta_lf_present = av1_read(reader, 1))) {
            standard->delta_lf_res = av1_read(reader, 2);
            standard->flags.delta_lf_multi = av1_read(reader, 1);
        }
    }
    StdVideoAV1LoopFilter *filter = &frame->reference.filter;
    if (!codedLossless && !standard->flags.allow_intrabc) {
        filter->loop_filter_level[0] = av1_read(reader, 6);
        filter->loop_filter_level[1] = av1_read(reader, 6);
        filter->loop_filter_level[2] = filter->loop_filter_level[3] = 0;
        if (filter->loop_filter_level[0] || filter->loop_filter_level[1]) {
            filter->loop_filter_level[2] = av1_read(reader, 6);
            filter->loop_filter_level[3] = av1_read(reader, 6);
        }
        filter->loop_filter_sharpness = av1_read(reader, 3);
        filter->flags.loop_filter_delta_enabled = av1_read(reader, 1);
        filter->flags.loop_filter_delta_update = filter->flags.loop_filter_delta_enabled && av1_read(reader, 1);
        filter->update_ref_delta = filter->update_mode_delta = 0;
        if (filter->flags.loop_filter_delta_update) {
            for (unsigned index = 0; index < STD_VIDEO_AV1_TOTAL_REFS_PER_FRAME; ++index) {
                if (!av1_read(reader, 1)) continue;
                filter->update_ref_delta |= 1u << index;
                filter->loop_filter_ref_deltas[index] = av1_signed(reader, 7);
            }
            for (unsigned index = 0; index < STD_VIDEO_AV1_LOOP_FILTER_ADJUSTMENTS; ++index) {
                if (!av1_read(reader, 1)) continue;
                filter->update_mode_delta |= 1u << index;
                filter->loop_filter_mode_deltas[index] = av1_signed(reader, 7);
            }
        }
    } else {
        memset(filter->loop_filter_level, 0, sizeof(filter->loop_filter_level));
        filter->flags = (StdVideoAV1LoopFilterFlags){0};
        /* Later frames inherit the deltas, so a frame that codes none must store the defaults. */
        av1_default_loop_filter_deltas(filter);
    }
    if (!codedLossless && !standard->flags.allow_intrabc && parameters->sequence.flags.enable_cdef) {
        frame->cdef.cdef_damping_minus_3 = av1_read(reader, 2);
        frame->cdef.cdef_bits = av1_read(reader, 2);
        for (unsigned index = 0; index < (1u << frame->cdef.cdef_bits); ++index) {
            frame->cdef.cdef_y_pri_strength[index] = av1_read(reader, 4);
            frame->cdef.cdef_y_sec_strength[index] = av1_read(reader, 2);
            frame->cdef.cdef_uv_pri_strength[index] = av1_read(reader, 4);
            frame->cdef.cdef_uv_sec_strength[index] = av1_read(reader, 2);
        }
        standard->pCDEF = &frame->cdef;
    }
    if (!(codedLossless && !standard->flags.use_superres) && !standard->flags.allow_intrabc && parameters->sequence.flags.enable_restoration) {
        static const StdVideoAV1FrameRestorationType types[] = {STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_NONE,
            STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_SWITCHABLE, STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_WIENER,
            STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_SGRPROJ};
        for (unsigned plane = 0; plane < STD_VIDEO_AV1_MAX_NUM_PLANES; ++plane) {
            const StdVideoAV1FrameRestorationType type = types[av1_read(reader, 2)];
            frame->restoration.FrameRestorationType[plane] = type;
            standard->flags.UsesLr |= type != STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_NONE;
            if (plane) standard->flags.usesChromaLr |= type != STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_NONE;
        }
        if (standard->flags.UsesLr) {
            unsigned shift = av1_read(reader, 1);
            if (parameters->sequence.flags.use_128x128_superblock) ++shift;
            else if (shift) shift += av1_read(reader, 1);
            const unsigned uvShift = standard->flags.usesChromaLr ? av1_read(reader, 1) : 0;
            frame->restoration.LoopRestorationSize[0] = 1 + shift;
            frame->restoration.LoopRestorationSize[1] = frame->restoration.LoopRestorationSize[2] = 1 + shift - uvShift;
            standard->pLoopRestoration = &frame->restoration;
        }
    }
    standard->TxMode = codedLossless ? STD_VIDEO_AV1_TX_MODE_ONLY_4X4 :
        av1_read(reader, 1) ? STD_VIDEO_AV1_TX_MODE_SELECT : STD_VIDEO_AV1_TX_MODE_LARGEST;
    standard->pLoopFilter = filter;
    standard->pSegmentation = seg;
    standard->pQuantization = quant;
    return !reader->invalid;
}

static bool grain_points(struct av1_bits *reader, uint8_t *count, uint8_t *values, uint8_t *scaling, unsigned maximum) {
    *count = av1_read(reader, 4);
    if (*count > maximum) return false;
    for (unsigned index = 0; index < *count; ++index) {
        values[index] = av1_read(reader, 8);
        scaling[index] = av1_read(reader, 8);
        if (index && values[index] <= values[index - 1]) return false;
    }
    return !reader->invalid;
}

static bool av1_grain(struct av1_bits *reader, struct av1_frame *frame, const struct garnet_vt_av1_dpb *state, unsigned validSlots) {
    StdVideoAV1FilmGrain *grain = &frame->reference.grain;
    frame->reference.applyGrain = frame->standard.flags.apply_grain = av1_read(reader, 1);
    if (!frame->reference.applyGrain) return !reader->invalid;
    const uint16_t seed = av1_read(reader, 16);
    /* update_grain is coded for INTER frames only; a SWITCH frame always carries new parameters. */
    const bool canReuse = frame->standard.frame_type == STD_VIDEO_AV1_FRAME_TYPE_INTER;
    if (canReuse && !av1_read(reader, 1)) {
        const unsigned logical = av1_read(reader, 3);
        const unsigned slot = state->map[logical];
        if (!(validSlots & (1u << logical)) || !state->slots[slot].applyGrain) return false;
        *grain = state->slots[slot].grain;
        grain->flags.update_grain = 0;
        grain->film_grain_params_ref_idx = logical;
    } else {
        grain->flags.update_grain = 1;
        if (!grain_points(reader, &grain->num_y_points, grain->point_y_value, grain->point_y_scaling, STD_VIDEO_AV1_MAX_NUM_Y_POINTS)) return false;
        grain->flags.chroma_scaling_from_luma = av1_read(reader, 1);
        if (!grain->flags.chroma_scaling_from_luma && grain->num_y_points) {
            if (!grain_points(reader, &grain->num_cb_points, grain->point_cb_value, grain->point_cb_scaling, STD_VIDEO_AV1_MAX_NUM_CB_POINTS) ||
                !grain_points(reader, &grain->num_cr_points, grain->point_cr_value, grain->point_cr_scaling, STD_VIDEO_AV1_MAX_NUM_CR_POINTS)) return false;
        }
        grain->grain_scaling_minus_8 = av1_read(reader, 2);
        grain->ar_coeff_lag = av1_read(reader, 2);
        const unsigned luma = 2u * grain->ar_coeff_lag * (grain->ar_coeff_lag + 1u);
        if (grain->num_y_points)
            for (unsigned index = 0; index < luma; ++index) grain->ar_coeffs_y_plus_128[index] = (int8_t)av1_read(reader, 8);
        const unsigned chroma = luma + (grain->num_y_points != 0);
        if (grain->flags.chroma_scaling_from_luma || grain->num_cb_points)
            for (unsigned index = 0; index < chroma; ++index) grain->ar_coeffs_cb_plus_128[index] = (int8_t)av1_read(reader, 8);
        if (grain->flags.chroma_scaling_from_luma || grain->num_cr_points)
            for (unsigned index = 0; index < chroma; ++index) grain->ar_coeffs_cr_plus_128[index] = (int8_t)av1_read(reader, 8);
        grain->ar_coeff_shift_minus_6 = av1_read(reader, 2);
        grain->grain_scale_shift = av1_read(reader, 2);
        if (grain->num_cb_points) {
            grain->cb_mult = av1_read(reader, 8);
            grain->cb_luma_mult = av1_read(reader, 8);
            grain->cb_offset = av1_read(reader, 9);
        }
        if (grain->num_cr_points) {
            grain->cr_mult = av1_read(reader, 8);
            grain->cr_luma_mult = av1_read(reader, 8);
            grain->cr_offset = av1_read(reader, 9);
        }
        grain->flags.overlap_flag = av1_read(reader, 1);
        grain->flags.clip_to_restricted_range = av1_read(reader, 1);
    }
    grain->grain_seed = seed;
    frame->standard.pFilmGrain = grain;
    return !reader->invalid;
}

static int order_distance(unsigned left, unsigned right, unsigned bits) {
    const unsigned mask = (1u << bits) - 1;
    const unsigned difference = (left - right) & mask;
    return (int)difference - ((difference & (1u << (bits - 1))) ? (int)(mask + 1) : 0);
}

static int find_latest_backward(const int shifted[STD_VIDEO_AV1_NUM_REF_FRAMES], const bool used[STD_VIDEO_AV1_NUM_REF_FRAMES],
                                unsigned validSlots, int curFrameHint) {
    int ref = -1, latest = 0;
    for (unsigned i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; ++i) {
        if (used[i] || !(validSlots & (1u << i))) continue;
        const int hint = shifted[i];
        if (hint >= curFrameHint && (ref < 0 || hint >= latest)) {
            ref = (int)i;
            latest = hint;
        }
    }
    return ref;
}

static int find_earliest_backward(const int shifted[STD_VIDEO_AV1_NUM_REF_FRAMES], const bool used[STD_VIDEO_AV1_NUM_REF_FRAMES],
                                  unsigned validSlots, int curFrameHint) {
    int ref = -1, earliest = 0;
    for (unsigned i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; ++i) {
        if (used[i] || !(validSlots & (1u << i))) continue;
        const int hint = shifted[i];
        if (hint >= curFrameHint && (ref < 0 || hint < earliest)) {
            ref = (int)i;
            earliest = hint;
        }
    }
    return ref;
}

static int find_latest_forward(const int shifted[STD_VIDEO_AV1_NUM_REF_FRAMES], const bool used[STD_VIDEO_AV1_NUM_REF_FRAMES],
                               unsigned validSlots, int curFrameHint) {
    int ref = -1, latest = 0;
    for (unsigned i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; ++i) {
        if (used[i] || !(validSlots & (1u << i))) continue;
        const int hint = shifted[i];
        if (hint < curFrameHint && (ref < 0 || hint >= latest)) {
            ref = (int)i;
            latest = hint;
        }
    }
    return ref;
}

/* AV1 specification 7.8 set_frame_refs(). */
static bool av1_set_frame_refs(const struct garnet_vt_av1_dpb *state, unsigned validSlots,
                               unsigned orderHint, unsigned orderBits, unsigned lastIdx, unsigned goldIdx,
                               unsigned outRefIdx[STD_VIDEO_AV1_REFS_PER_FRAME]) {
    if (!orderBits || !(validSlots & (1u << lastIdx)) || !(validSlots & (1u << goldIdx))) return false;
    int refIdx[STD_VIDEO_AV1_REFS_PER_FRAME];
    for (unsigned i = 0; i < STD_VIDEO_AV1_REFS_PER_FRAME; ++i) refIdx[i] = -1;
    refIdx[STD_VIDEO_AV1_REFERENCE_NAME_LAST_FRAME - 1] = (int)lastIdx;
    refIdx[STD_VIDEO_AV1_REFERENCE_NAME_GOLDEN_FRAME - 1] = (int)goldIdx;

    bool used[STD_VIDEO_AV1_NUM_REF_FRAMES] = {false};
    used[lastIdx] = true;
    used[goldIdx] = true;

    const int curFrameHint = 1 << (orderBits - 1);
    int shifted[STD_VIDEO_AV1_NUM_REF_FRAMES] = {0};
    for (unsigned i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; ++i) {
        if (!(validSlots & (1u << i))) continue;
        shifted[i] = curFrameHint + order_distance(state->slots[state->map[i]].info.OrderHint, orderHint, orderBits);
    }

    if (shifted[lastIdx] >= curFrameHint || shifted[goldIdx] >= curFrameHint) return false;

    int ref = find_latest_backward(shifted, used, validSlots, curFrameHint);
    if (ref >= 0) {
        refIdx[STD_VIDEO_AV1_REFERENCE_NAME_ALTREF_FRAME - 1] = ref;
        used[ref] = true;
    }
    ref = find_earliest_backward(shifted, used, validSlots, curFrameHint);
    if (ref >= 0) {
        refIdx[STD_VIDEO_AV1_REFERENCE_NAME_BWDREF_FRAME - 1] = ref;
        used[ref] = true;
    }
    ref = find_earliest_backward(shifted, used, validSlots, curFrameHint);
    if (ref >= 0) {
        refIdx[STD_VIDEO_AV1_REFERENCE_NAME_ALTREF2_FRAME - 1] = ref;
        used[ref] = true;
    }

    static const unsigned forwardOrder[5] = {
        STD_VIDEO_AV1_REFERENCE_NAME_LAST2_FRAME,
        STD_VIDEO_AV1_REFERENCE_NAME_LAST3_FRAME,
        STD_VIDEO_AV1_REFERENCE_NAME_BWDREF_FRAME,
        STD_VIDEO_AV1_REFERENCE_NAME_ALTREF2_FRAME,
        STD_VIDEO_AV1_REFERENCE_NAME_ALTREF_FRAME,
    };
    for (unsigned i = 0; i < 5; ++i) {
        const unsigned name = forwardOrder[i] - 1u;
        if (refIdx[name] < 0) {
            ref = find_latest_forward(shifted, used, validSlots, curFrameHint);
            if (ref >= 0) {
                refIdx[name] = ref;
                used[ref] = true;
            }
        }
    }

    ref = -1;
    int earliest = 0;
    for (unsigned i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; ++i) {
        if (!(validSlots & (1u << i))) continue;
        if (ref < 0 || shifted[i] < earliest) {
            ref = (int)i;
            earliest = shifted[i];
        }
    }
    if (ref < 0) return false;
    for (unsigned i = 0; i < STD_VIDEO_AV1_REFS_PER_FRAME; ++i)
        outRefIdx[i] = (unsigned)(refIdx[i] < 0 ? ref : refIdx[i]);
    return true;
}

static void av1_skip_mode(struct av1_bits *reader, struct av1_frame *frame, unsigned bits) {
    StdVideoDecodeAV1PictureInfo *standard = &frame->standard;
    if (!standard->flags.reference_select) return;
    int earlier = 0, later = 0;
    unsigned forward = 0, backward = 0;
    for (unsigned name = 1; name <= STD_VIDEO_AV1_REFS_PER_FRAME; ++name) {
        const int difference = order_distance(standard->OrderHints[name], standard->OrderHint, bits);
        if (difference < 0 && (!forward || difference > earlier)) {
            forward = name;
            earlier = difference;
        } else if (difference > 0 && (!backward || difference < later)) {
            backward = name;
            later = difference;
        }
    }
    if (!forward) return;
    if (!backward) {
        for (unsigned name = 1; name <= STD_VIDEO_AV1_REFS_PER_FRAME; ++name) {
            const int difference = order_distance(standard->OrderHints[name], standard->OrderHint, bits);
            if (difference < earlier && (!backward || difference > later)) {
                backward = name;
                later = difference;
            }
        }
    }
    if (!backward) return;
    standard->SkipModeFrame[0] = forward < backward ? forward : backward;
    standard->SkipModeFrame[1] = forward < backward ? backward : forward;
    standard->flags.skip_mode_present = av1_read(reader, 1);
}

static bool av1_frame_header(struct av1_bits *reader, struct av1_frame *frame, const struct garnet_vt_av1_parameters *parameters,
                             const struct garnet_vt_av1_dpb *state, VkExtent2D extent,
                             unsigned temporalId, unsigned spatialId) {
    const StdVideoAV1SequenceHeader *sequence = &parameters->sequence;
    StdVideoDecodeAV1PictureInfo *standard = &frame->standard;
    const bool reduced = sequence->flags.reduced_still_picture_header;
    const unsigned idLen = sequence->flags.frame_id_numbers_present_flag ?
        (unsigned)sequence->delta_frame_id_length_minus_2 + (unsigned)sequence->additional_frame_id_length_minus_1 + 3u : 0u;
    const bool hasPresTime = parameters->decoderModel && !parameters->timing.flags.equal_picture_interval;

    if (!reduced) {
        frame->showExisting = av1_read(reader, 1) != 0;
        if (frame->showExisting) {
            frame->showExistingIdx = (uint8_t)av1_read(reader, 3);
            if (hasPresTime) av1_read(reader, parameters->framePresentationTimeLengthMinus1 + 1u);
            if (idLen) av1_read(reader, idLen);
            if (reader->invalid || !state->initialized) return false;
            const unsigned slot = state->map[frame->showExistingIdx];
            if (slot >= STD_VIDEO_AV1_NUM_REF_FRAMES + 1 || !state->slots[slot].valid) return false;
            frame->showFrame = true;
            return true;
        }
        standard->frame_type = av1_read(reader, 2);
        frame->showFrame = av1_read(reader, 1) != 0;
        if (frame->showFrame && hasPresTime)
            av1_read(reader, parameters->framePresentationTimeLengthMinus1 + 1u);
        frame->showableFrame = frame->showFrame ? (standard->frame_type != STD_VIDEO_AV1_FRAME_TYPE_KEY) : (av1_read(reader, 1) != 0);
    } else {
        standard->frame_type = STD_VIDEO_AV1_FRAME_TYPE_KEY;
        frame->showFrame = true;
        frame->showableFrame = false;
    }

    frame->key = standard->frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY;
    const bool intra = frame->key || standard->frame_type == STD_VIDEO_AV1_FRAME_TYPE_INTRA_ONLY;
    const bool switchFrame = standard->frame_type == STD_VIDEO_AV1_FRAME_TYPE_SWITCH;
    const bool keyShow = frame->key && frame->showFrame;
    if (!frame->key && !state->initialized) return false;

    standard->flags.error_resilient_mode = keyShow || switchFrame || av1_read(reader, 1);
    standard->flags.disable_cdf_update = av1_read(reader, 1);
    standard->flags.allow_screen_content_tools = sequence->seq_force_screen_content_tools == STD_VIDEO_AV1_SELECT_SCREEN_CONTENT_TOOLS ?
        av1_read(reader, 1) : sequence->seq_force_screen_content_tools;
    if (standard->flags.allow_screen_content_tools)
        standard->flags.force_integer_mv = sequence->seq_force_integer_mv == STD_VIDEO_AV1_SELECT_INTEGER_MV ?
            av1_read(reader, 1) : sequence->seq_force_integer_mv;
    if (intra) standard->flags.force_integer_mv = 1;

    unsigned validSlots = 0;
    if (state->initialized && !keyShow) {
        for (unsigned index = 0; index < STD_VIDEO_AV1_NUM_REF_FRAMES; ++index) {
            if (state->map[index] < STD_VIDEO_AV1_NUM_REF_FRAMES + 1 && state->slots[state->map[index]].valid)
                validSlots |= 1u << index;
        }
    }

    if (idLen) {
        standard->current_frame_id = av1_read(reader, idLen);
        frame->reference.frameId = standard->current_frame_id;
        if (!keyShow) {
            const uint32_t idMask = (1u << idLen) - 1u;
            const uint32_t diffMax = 1u << (sequence->delta_frame_id_length_minus_2 + 2u);
            for (unsigned index = 0; index < STD_VIDEO_AV1_NUM_REF_FRAMES; ++index) {
                if (!(validSlots & (1u << index))) continue;
                const uint32_t diff = (standard->current_frame_id - state->slots[state->map[index]].frameId) & idMask;
                if (!diff || diff >= diffMax) validSlots &= ~(1u << index);
            }
        }
    }

    standard->flags.frame_size_override_flag = switchFrame || (!reduced && av1_read(reader, 1));
    const unsigned orderBits = sequence->flags.enable_order_hint ? sequence->order_hint_bits_minus_1 + 1u : 0;
    standard->OrderHint = av1_read(reader, orderBits);
    standard->primary_ref_frame = intra || standard->flags.error_resilient_mode ? STD_VIDEO_AV1_PRIMARY_REF_NONE : av1_read(reader, 3);

    if (parameters->decoderModel) {
        standard->flags.buffer_removal_time_present_flag = av1_read(reader, 1);
        if (standard->flags.buffer_removal_time_present_flag) {
            for (unsigned op = 0; op <= parameters->operatingPointsCntMinus1; ++op) {
                if (!(parameters->opDecoderModelMask & (1u << op))) continue;
                const unsigned idc = parameters->operatingPointIdc[op];
                const bool inTemporal = ((idc >> temporalId) & 1u) != 0;
                const bool inSpatial = ((idc >> (spatialId + 8u)) & 1u) != 0;
                if (!idc || (inTemporal && inSpatial))
                    av1_read(reader, parameters->bufferRemovalTimeLengthMinus1 + 1u);
            }
        }
    }

    standard->refresh_frame_flags = keyShow || switchFrame ? 255 : av1_read(reader, 8);
    if (!frame->key && standard->refresh_frame_flags == 255 && intra) return false;
    if ((!intra || standard->refresh_frame_flags != 255) && standard->flags.error_resilient_mode && orderBits) {
        for (unsigned index = 0; index < STD_VIDEO_AV1_NUM_REF_FRAMES; ++index) {
            const unsigned hint = av1_read(reader, orderBits);
            if ((validSlots & (1u << index)) && state->slots[state->map[index]].info.OrderHint != hint)
                validSlots &= ~(1u << index);
        }
    }

    for (unsigned name = 0; name < VK_MAX_VIDEO_AV1_REFERENCES_PER_FRAME_KHR; ++name)
        frame->info.referenceNameSlotIndices[name] = -1;
    if (!intra) {
        unsigned refIndices[STD_VIDEO_AV1_REFS_PER_FRAME] = {0};
        if (orderBits && (standard->flags.frame_refs_short_signaling = av1_read(reader, 1))) {
            const unsigned lastIdx = av1_read(reader, 3);
            const unsigned goldIdx = av1_read(reader, 3);
            if (!av1_set_frame_refs(state, validSlots, standard->OrderHint, orderBits, lastIdx, goldIdx, refIndices))
                return false;
        }
        for (unsigned name = 0; name < STD_VIDEO_AV1_REFS_PER_FRAME; ++name) {
            const unsigned index = standard->flags.frame_refs_short_signaling ? refIndices[name] : av1_read(reader, 3);
            if (idLen) {
                const unsigned deltaBits = sequence->delta_frame_id_length_minus_2 + 2u;
                const uint32_t deltaMinus1 = av1_read(reader, deltaBits);
                standard->expectedFrameId[name] = (standard->current_frame_id - (deltaMinus1 + 1u)) & ((1u << idLen) - 1u);
            }
            if (!(validSlots & (1u << index))) return false;
            const unsigned slot = state->map[index];
            frame->info.referenceNameSlotIndices[name] = slot;
            standard->OrderHints[name + 1] = state->slots[slot].info.OrderHint;
            if (orderBits && order_distance(standard->OrderHints[name + 1], standard->OrderHint, orderBits) > 0)
                frame->reference.info.RefFrameSignBias |= 1u << (name + 1);
        }
    }

    unsigned upscaledWidth = 0;
    bool foundRefSize = false;
    if (!intra && standard->flags.frame_size_override_flag && !standard->flags.error_resilient_mode) {
        for (unsigned name = 0; name < STD_VIDEO_AV1_REFS_PER_FRAME; ++name) {
            if (av1_read(reader, 1)) {
                const struct garnet_vt_av1_reference *ref = &state->slots[frame->info.referenceNameSlotIndices[name]];
                upscaledWidth = ref->upscaledWidth;
                frame->height = ref->height;
                foundRefSize = true;
                break;
            }
        }
    }
    if (!foundRefSize) {
        upscaledWidth = (standard->flags.frame_size_override_flag ? av1_read(reader, sequence->frame_width_bits_minus_1 + 1u) :
            sequence->max_frame_width_minus_1) + 1;
        frame->height = (standard->flags.frame_size_override_flag ? av1_read(reader, sequence->frame_height_bits_minus_1 + 1u) :
            sequence->max_frame_height_minus_1) + 1;
    }
    const unsigned seqMaxW = sequence->max_frame_width_minus_1 + 1u;
    const unsigned seqMaxH = sequence->max_frame_height_minus_1 + 1u;
    const unsigned maxW = seqMaxW < extent.width ? seqMaxW : extent.width;
    const unsigned maxH = seqMaxH < extent.height ? seqMaxH : extent.height;
    if (!upscaledWidth || !frame->height || upscaledWidth > maxW || frame->height > maxH ||
        upscaledWidth > 8192 || frame->height > 4352)
        return false;
    frame->reference.upscaledWidth = upscaledWidth;
    frame->reference.height = frame->height;
    standard->flags.use_superres = sequence->flags.enable_superres && av1_read(reader, 1);
    standard->coded_denom = standard->flags.use_superres ? av1_read(reader, 3) : 0;
    const unsigned denom = standard->flags.use_superres ? 9u + standard->coded_denom : 8u;
    frame->width = (upscaledWidth * 8 + denom / 2) / denom;
    if (!foundRefSize && (standard->flags.render_and_frame_size_different = av1_read(reader, 1))) av1_read(reader, 32);

    if (intra) {
        standard->flags.allow_intrabc = standard->flags.allow_screen_content_tools && !standard->flags.use_superres && av1_read(reader, 1);
    } else {
        standard->flags.allow_high_precision_mv = !standard->flags.force_integer_mv && av1_read(reader, 1);
        standard->flags.is_filter_switchable = av1_read(reader, 1);
        standard->interpolation_filter = standard->flags.is_filter_switchable ? STD_VIDEO_AV1_INTERPOLATION_FILTER_SWITCHABLE : av1_read(reader, 2);
        standard->flags.is_motion_mode_switchable = av1_read(reader, 1);
        standard->flags.use_ref_frame_mvs = !standard->flags.error_resilient_mode && sequence->flags.enable_ref_frame_mvs && av1_read(reader, 1);
    }
    standard->flags.disable_frame_end_update_cdf = reduced || standard->flags.disable_cdf_update || av1_read(reader, 1);

    StdVideoAV1GlobalMotion defaultGm;
    init_identity_global_motion(&defaultGm);
    const StdVideoAV1GlobalMotion *prevGm = &defaultGm;
    if (standard->primary_ref_frame != STD_VIDEO_AV1_PRIMARY_REF_NONE) {
        const struct garnet_vt_av1_reference *primary = &state->slots[frame->info.referenceNameSlotIndices[standard->primary_ref_frame]];
        frame->reference.segmentation = primary->segmentation;
        frame->reference.filter = primary->filter;
        prevGm = &primary->globalMotion;
    } else {
        av1_default_loop_filter_deltas(&frame->reference.filter);
    }
    if (!av1_tiles(reader, frame, sequence->flags.use_128x128_superblock) || !av1_filters(reader, frame, parameters)) return false;
    standard->pTileInfo = &frame->tiles;
    standard->flags.reference_select = !intra && av1_read(reader, 1);
    if (!intra && orderBits) av1_skip_mode(reader, frame, orderBits);
    standard->flags.allow_warped_motion = !intra && !standard->flags.error_resilient_mode && sequence->flags.enable_warped_motion && av1_read(reader, 1);
    standard->flags.reduced_tx_set = av1_read(reader, 1);
    av1_global_motion(reader, frame, prevGm, intra);
    if (sequence->flags.film_grain_params_present && (frame->showFrame || frame->showableFrame)) {
        if (!av1_grain(reader, frame, state, validSlots)) return false;
    }
    frame->validLogical = validSlots;
    frame->reference.info.flags.disable_frame_end_update_cdf = standard->flags.disable_frame_end_update_cdf;
    frame->reference.info.flags.segmentation_enabled = standard->flags.segmentation_enabled;
    frame->reference.info.frame_type = standard->frame_type;
    frame->reference.info.OrderHint = standard->OrderHint;
    memcpy(frame->reference.info.SavedOrderHints, standard->OrderHints, sizeof(standard->OrderHints));
    frame->reference.valid = true;
    return !reader->invalid;
}

static bool av1_tile_group(struct av1_frame *frame, const uint8_t *sample, size_t start, size_t end) {
    const unsigned total = frame->tiles.TileCols * frame->tiles.TileRows;
    struct av1_bits reader = { .data = sample + start, .bits = (end - start) * 8 };
    unsigned first = 0, last = total - 1;
    if (total > 1 && av1_read(&reader, 1)) {
        first = av1_read(&reader, frame->colBits + frame->rowBits);
        last = av1_read(&reader, frame->colBits + frame->rowBits);
    }
    if (reader.invalid || av1_read(&reader, (8 - reader.index % 8) % 8) || first != frame->tileCount || first > last || last >= total)
        return false;
    size_t cursor = start + reader.index / 8;
    if (reader.invalid || cursor >= end) return false;
    for (unsigned index = first; index <= last; ++index) {
        size_t bytes = end - cursor;
        if (index != last) {
            const unsigned prefix = frame->tiles.tile_size_bytes_minus_1 + 1;
            if (bytes <= prefix) return false;
            uint32_t encoded = 0;
            for (unsigned field = 0; field < prefix; ++field) encoded |= (uint32_t)sample[cursor++] << (field * 8);
            if (encoded >= end - cursor) return false;
            bytes = (size_t)encoded + 1;
        }
        if (!bytes) return false;
        frame->tileOffsets[index] = (uint32_t)cursor;
        frame->tileSizes[index] = (uint32_t)bytes;
        cursor += bytes;
    }
    frame->tileCount = last + 1;
    return cursor == end;
}

static uint8_t pick_mirror_slot(const struct garnet_vt_av1_dpb *working, unsigned validLogical,
                                uint8_t refreshFlags, int8_t protectedMirror) {
    unsigned usedMirrors = 0;
    for (unsigned index = 0; index < STD_VIDEO_AV1_NUM_REF_FRAMES; ++index) {
        if (refreshFlags & (1u << index)) continue;
        if (!(validLogical & (1u << index))) continue;
        if (working->mirrorMap[index] < STD_VIDEO_AV1_NUM_REF_FRAMES)
            usedMirrors |= 1u << working->mirrorMap[index];
    }
    if (protectedMirror >= 0 && (unsigned)protectedMirror < STD_VIDEO_AV1_NUM_REF_FRAMES)
        usedMirrors |= 1u << (unsigned)protectedMirror;
    const unsigned freeMask = (~usedMirrors) & ((1u << STD_VIDEO_AV1_NUM_REF_FRAMES) - 1u);
    return freeMask ? (uint8_t)__builtin_ctz(freeMask) : UINT8_MAX;
}

static VkResult emit_dpb_decode_barrier(const struct garnet_video_device *device, VkCommandBuffer commands) {
    PFN_vkCmdPipelineBarrier2 barrier = (PFN_vkCmdPipelineBarrier2)
        device->getDeviceProcAddr(device->device, "vkCmdPipelineBarrier2");
    if (!barrier) return VK_SUCCESS;
    const VkMemoryBarrier2 mem = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR,
        .srcAccessMask = VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR,
        .dstStageMask = VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR,
        .dstAccessMask = VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR,
    };
    const VkDependencyInfo dependency = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &mem,
    };
    barrier(commands, &dependency);
    return VK_SUCCESS;
}

static VkResult commit_or_record_frame(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                       VkCommandBuffer commands, const struct garnet_vt_bitstream *bitstream,
                                       VkDeviceSize paddedRange, const VkVideoPictureResourceInfoKHR *fallbackDst,
                                       struct garnet_vt_optimal_image *scratchOutput,
                                       struct garnet_vt_optimal_image mirrors[STD_VIDEO_AV1_NUM_REF_FRAMES],
                                       struct garnet_vt_optimal_image dpbImages[STD_VIDEO_AV1_NUM_REF_FRAMES + 1],
                                       const VkVideoPictureResourceInfoKHR *legacySlots,
                                       garnet_vt_av1_flush_fn flushVideo, void *flushContext,
                                       struct av1_frame *frame, struct garnet_vt_av1_dpb *working,
                                       struct garnet_vt_av1_tu_result *summary, bool record) {
    if (frame->showExisting) {
        const unsigned refSlot = working->map[frame->showExistingIdx];
        const uint8_t mirrorIdx = working->mirrorMap[frame->showExistingIdx];
        if (refSlot >= STD_VIDEO_AV1_NUM_REF_FRAMES + 1 || !working->slots[refSlot].valid)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        const bool isMirror = working->slots[refSlot].applyGrain;
        if (isMirror && mirrorIdx >= STD_VIDEO_AV1_NUM_REF_FRAMES)
            return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        if (working->slots[refSlot].info.frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY) {
            for (unsigned index = 0; index < STD_VIDEO_AV1_NUM_REF_FRAMES; ++index) {
                working->map[index] = (uint8_t)refSlot;
                working->mirrorMap[index] = mirrorIdx;
            }
        }
        if (summary->hasOutput) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        summary->hasOutput = true;
        summary->outputIsMirror = isMirror;
        summary->outputMirrorIndex = isMirror ? (int8_t)mirrorIdx : -1;
        summary->outputDpbSlot = isMirror ? -1 : (int8_t)refSlot;
        summary->outputWasWritten = isMirror
            ? (summary->mirrorWrittenMask & (1u << mirrorIdx)) != 0
            : (summary->dpbWrittenMask & (1u << refSlot)) != 0;
        summary->outputExtent = (VkExtent2D){
            working->slots[refSlot].upscaledWidth, working->slots[refSlot].height
        };
        summary->hasFilmGrain = working->slots[refSlot].applyGrain;
        if (summary->hasFilmGrain) summary->filmGrain = working->slots[refSlot].grain;
        ++summary->frameCount;
        return VK_SUCCESS;
    }

    if (frame->tileCount != frame->tiles.TileCols * frame->tiles.TileRows)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    frame->info.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PICTURE_INFO_KHR;
    frame->info.pStdPictureInfo = &frame->standard;
    frame->info.tileCount = frame->tileCount;
    frame->info.pTileOffsets = frame->tileOffsets;
    frame->info.pTileSizes = frame->tileSizes;

    unsigned used = 0, live = 0;
    const bool reset = !working->initialized || (frame->key && frame->showFrame);
    if (!reset) {
        for (unsigned index = 0; index < STD_VIDEO_AV1_NUM_REF_FRAMES; ++index) {
            if (working->map[index] < STD_VIDEO_AV1_NUM_REF_FRAMES + 1 && working->slots[working->map[index]].valid)
                live |= 1u << working->map[index];
        }
    }
    for (unsigned name = 0; name < STD_VIDEO_AV1_REFS_PER_FRAME; ++name) {
        const int32_t index = frame->info.referenceNameSlotIndices[name];
        if (index >= 0) used |= 1u << index;
    }
    if (used & ~live) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const unsigned slot = (unsigned)__builtin_ctz(~live);

    const bool isRef = frame->standard.refresh_frame_flags != 0;
    const bool applyGrain = frame->standard.flags.apply_grain != 0;
    /* VCN 5.0 Tier 3 (UNIFIED_DT) writes non-grain references directly to decode target (coincide),
     * and only separates un-grained DPB vs grained output when apply_grain == 1. */
    const bool useMirror = isRef && applyGrain;
    uint8_t mirrorIdx = UINT8_MAX;
    if (useMirror) {
        const int8_t protectedMirror = (summary->hasOutput && summary->outputIsMirror) ? summary->outputMirrorIndex : -1;
        mirrorIdx = pick_mirror_slot(working, frame->validLogical, frame->standard.refresh_frame_flags, protectedMirror);
        if (mirrorIdx >= STD_VIDEO_AV1_NUM_REF_FRAMES)
            return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        summary->mirrorAllocMask |= (uint8_t)(1u << mirrorIdx);
        summary->mirrorWrittenMask |= (uint8_t)(1u << mirrorIdx);
    } else if (!isRef) {
        summary->needsScratchOutput = true;
    }
    if (isRef || applyGrain)
        summary->dpbWrittenMask |= (uint16_t)(1u << slot);

    struct garnet_vt_av1_dpb next = *working;
    next.initialized = true;
    next.slots[slot] = frame->reference;
    for (unsigned index = 0; index < STD_VIDEO_AV1_NUM_REF_FRAMES; ++index) {
        if (frame->standard.refresh_frame_flags & (1u << index)) {
            next.map[index] = (uint8_t)slot;
            next.mirrorMap[index] = mirrorIdx;
        } else if (!(frame->validLogical & (1u << index))) {
            next.map[index] = UINT8_MAX;
            next.mirrorMap[index] = UINT8_MAX;
        }
    }

    if (frame->showFrame) {
        if (summary->hasOutput) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        summary->hasOutput = true;
        summary->outputIsMirror = useMirror;
        summary->outputMirrorIndex = useMirror ? (int8_t)mirrorIdx : -1;
        summary->outputDpbSlot = (isRef && !applyGrain) ? (int8_t)slot : -1;
        summary->outputWasWritten = true;
        summary->outputExtent = (VkExtent2D){ frame->reference.upscaledWidth, frame->reference.height };
        summary->hasFilmGrain = applyGrain;
        if (applyGrain) summary->filmGrain = frame->reference.grain;
    }

    if (record) {
        if (summary->decodeCount > 0) {
            if (flushVideo) {
                const VkResult fl = flushVideo(flushContext);
                if (fl != VK_SUCCESS) return fl;
            } else {
                const VkResult bar = emit_dpb_decode_barrier(device, commands);
                if (bar != VK_SUCCESS) return bar;
            }
        }
        const VkVideoPictureResourceInfoKHR *dstResource = fallbackDst;
        const VkVideoPictureResourceInfoKHR *setupResource = legacySlots ? &legacySlots[slot] : NULL;
        if (dpbImages) {
            for (unsigned r = live; r;) {
                const unsigned idx = (unsigned)__builtin_ctz(r);
                r &= r - 1;
                if (!dpbImages[idx].image || !dpbImages[idx].resource.imageViewBinding)
                    return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
                if (dpbImages[idx].layout != VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR) {
                    const VkResult tr = garnet_vt_record_image_transition(
                        device, commands, dpbImages[idx].image, dpbImages[idx].layout,
                        VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                        VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR, VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR);
                    if (tr != VK_SUCCESS) return tr;
                    dpbImages[idx].layout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR;
                }
            }
            if (!dpbImages[slot].image || !dpbImages[slot].resource.imageViewBinding)
                return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
            const VkPipelineStageFlags2 priorStage =
                (summary->decodeCount && !flushVideo) ? VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR : VK_PIPELINE_STAGE_2_NONE;
            const VkAccessFlags2 priorAccess =
                (summary->decodeCount && !flushVideo) ? VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR : VK_ACCESS_2_NONE;
            if (isRef && !applyGrain) {
                setupResource = &dpbImages[slot].resource;
                dstResource = &dpbImages[slot].resource;
                const VkResult tr = garnet_vt_record_image_transition(
                    device, commands, dpbImages[slot].image, VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR, priorStage, priorAccess,
                    VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR, VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR);
                if (tr != VK_SUCCESS) return tr;
                dpbImages[slot].layout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR;
            } else if (applyGrain) {
                setupResource = &dpbImages[slot].resource;
                const VkResult trDpb = garnet_vt_record_image_transition(
                    device, commands, dpbImages[slot].image, VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR, priorStage, priorAccess,
                    VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR, VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR);
                if (trDpb != VK_SUCCESS) return trDpb;
                dpbImages[slot].layout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR;
                struct garnet_vt_optimal_image *outImg = useMirror ? &mirrors[mirrorIdx] : scratchOutput;
                if (!outImg || !outImg->image || !outImg->resource.imageViewBinding)
                    return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
                dstResource = &outImg->resource;
                const VkResult trDst = garnet_vt_record_image_transition(
                    device, commands, outImg->image, VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR, priorStage, priorAccess,
                    VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR, VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR);
                if (trDst != VK_SUCCESS) return trDst;
                outImg->layout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR;
            } else {
                if (!scratchOutput || !scratchOutput->image || !scratchOutput->resource.imageViewBinding)
                    return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
                setupResource = &scratchOutput->resource;
                dstResource = &scratchOutput->resource;
                const VkResult tr = garnet_vt_record_image_transition(
                    device, commands, scratchOutput->image, VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR, priorStage, priorAccess,
                    VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR, VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR);
                if (tr != VK_SUCCESS) return tr;
                scratchOutput->layout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR;
            }
        } else {
            if (!setupResource || !setupResource->imageViewBinding)
                return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        }
        if (!dstResource || !dstResource->imageViewBinding || !setupResource || !setupResource->imageViewBinding)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        const VkExtent2D frameExtent = { frame->reference.upscaledWidth, frame->reference.height };
        if (dstResource->codedExtent.width < frameExtent.width || dstResource->codedExtent.height < frameExtent.height ||
            setupResource->codedExtent.width < frameExtent.width || setupResource->codedExtent.height < frameExtent.height)
            return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        VkVideoPictureResourceInfoKHR dstRes = *dstResource;
        dstRes.codedExtent = frameExtent;
        VkVideoPictureResourceInfoKHR setupRes = *setupResource;
        setupRes.codedExtent = frameExtent;

        VkVideoPictureResourceInfoKHR refResources[STD_VIDEO_AV1_NUM_REF_FRAMES + 1];
        VkVideoDecodeAV1DpbSlotInfoKHR codecSlots[STD_VIDEO_AV1_NUM_REF_FRAMES + 1];
        VkVideoReferenceSlotInfoKHR referenceSlots[STD_VIDEO_AV1_NUM_REF_FRAMES + 1];
        unsigned boundCount = 0, activeCount = 0;
        for (unsigned pass = 0; pass < 2; ++pass) {
            unsigned selected = pass ? live & ~used : used;
            while (selected) {
                const unsigned index = (unsigned)__builtin_ctz(selected);
                selected &= selected - 1;
                const VkVideoPictureResourceInfoKHR *refRes = dpbImages ? &dpbImages[index].resource : &legacySlots[index];
                if (!refRes->imageViewBinding) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
                if (!working->slots[index].upscaledWidth || !working->slots[index].height ||
                    working->slots[index].upscaledWidth > refRes->codedExtent.width ||
                    working->slots[index].height > refRes->codedExtent.height)
                    return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
                refResources[boundCount] = *refRes;
                refResources[boundCount].codedExtent = (VkExtent2D){
                    working->slots[index].upscaledWidth, working->slots[index].height
                };
                codecSlots[boundCount] = (VkVideoDecodeAV1DpbSlotInfoKHR){
                    .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_DPB_SLOT_INFO_KHR,
                    .pStdReferenceInfo = &working->slots[index].info,
                };
                referenceSlots[boundCount] = (VkVideoReferenceSlotInfoKHR){
                    .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
                    .pNext = &codecSlots[boundCount],
                    .slotIndex = (int32_t)index,
                    .pPictureResource = &refResources[boundCount],
                };
                ++boundCount;
            }
            if (!pass) activeCount = boundCount;
        }
        codecSlots[boundCount] = (VkVideoDecodeAV1DpbSlotInfoKHR){
            .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_DPB_SLOT_INFO_KHR,
            .pStdReferenceInfo = &next.slots[slot].info,
        };
        const VkVideoReferenceSlotInfoKHR setup = {
            .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
            .pNext = &codecSlots[boundCount],
            .slotIndex = (int32_t)slot,
            .pPictureResource = &setupRes,
        };
        referenceSlots[boundCount] = (VkVideoReferenceSlotInfoKHR){
            .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
            .slotIndex = -1,
            .pPictureResource = &setupRes,
        };
        const VkVideoBeginCodingInfoKHR begin = {
            .sType = VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR,
            .referenceSlotCount = boundCount + 1,
            .pReferenceSlots = referenceSlots,
        };
        const VkVideoCodingControlInfoKHR control = {
            .sType = VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR,
            .flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR,
        };
        const VkVideoDecodeInfoKHR decode = {
            .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR,
            .pNext = &frame->info,
            .srcBuffer = bitstream->buffer,
            .srcBufferRange = paddedRange,
            .dstPictureResource = dstRes,
            .pSetupReferenceSlot = &setup,
            .referenceSlotCount = activeCount,
            .pReferenceSlots = activeCount ? referenceSlots : NULL,
        };
        const VkResult rec = garnet_vt_record_picture(device, session, commands, &begin,
                                                      reset ? &control : NULL, &decode, VK_NULL_HANDLE);
        if (rec != VK_SUCCESS) return rec;
    }

    *working = next;
    ++summary->frameCount;
    ++summary->decodeCount;
    return VK_SUCCESS;
}

static VkResult walk_av1_tu(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                            const struct garnet_vt_av1_parameters *parameters, VkCommandBuffer commands,
                            const struct garnet_vt_bitstream *bitstream, const uint8_t *sample, size_t bytes,
                            VkDeviceSize paddedRange, VkExtent2D codedExtent,
                            const VkVideoPictureResourceInfoKHR *fallbackDst,
                            struct garnet_vt_optimal_image *scratchOutput,
                            struct garnet_vt_optimal_image mirrors[STD_VIDEO_AV1_NUM_REF_FRAMES],
                            struct garnet_vt_optimal_image dpbImages[STD_VIDEO_AV1_NUM_REF_FRAMES + 1],
                            const VkVideoPictureResourceInfoKHR *legacySlots,
                            garnet_vt_av1_flush_fn flushVideo, void *flushContext,
                            const struct garnet_vt_av1_dpb *state, struct garnet_vt_av1_dpb *pending,
                            struct garnet_vt_av1_tu_result *summary, bool record, bool allowSequenceUpdate) {
    *summary = (struct garnet_vt_av1_tu_result){
        .outputMirrorIndex = -1,
        .outputDpbSlot = -1,
        .sequenceExtent = {
            parameters->sequence.max_frame_width_minus_1 + 1u,
            parameters->sequence.max_frame_height_minus_1 + 1u,
        },
    };
    struct garnet_vt_av1_parameters active = *parameters;
    garnet_vt_av1_rebind_parameters(&active);
    struct garnet_vt_av1_dpb working = *state;
    VkExtent2D activeCodedExtent = codedExtent;
    struct av1_frame current = {0};
    bool openFrame = false;

    for (size_t cursor = 0; cursor < bytes;) {
        const size_t start = cursor;
        const unsigned header = sample[cursor++];
        if ((header & 0x81u) || !(header & 0x02u)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        unsigned temporalId = 0, spatialId = 0;
        if (header & 0x04u) {
            if (cursor == bytes) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            const unsigned ext = sample[cursor++];
            temporalId = (ext >> 5) & 7u;
            spatialId = (ext >> 3) & 3u;
        }
        uint64_t size = 0;
        for (unsigned shift = 0;; shift += 7) {
            if (cursor == bytes || shift == 56) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            const unsigned value = sample[cursor++];
            size |= (uint64_t)(value & 127u) << shift;
            if (!(value & 128u)) break;
        }
        if (size > bytes - cursor) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        const unsigned type = (header >> 3) & 15u;
        const size_t end = cursor + (size_t)size;

        if (type == 1) {
            if (openFrame) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            if (size != active.sequenceBytes || memcmp(sample + cursor, active.sequencePayload, size)) {
                if (!allowSequenceUpdate || record || summary->frameCount)
                    return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                struct garnet_vt_av1_parameters candidate;
                const VkResult parsed = garnet_vt_av1_parse_sequence(&candidate, sample + cursor, (size_t)size);
                if (parsed != VK_SUCCESS) return parsed;
                const VkExtent2D seqExtent = {
                    candidate.sequence.max_frame_width_minus_1 + 1u,
                    candidate.sequence.max_frame_height_minus_1 + 1u,
                };
                if (!seqExtent.width || !seqExtent.height || seqExtent.width > 8192 || seqExtent.height > 4352)
                    return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
                if (candidate.color.BitDepth != parameters->color.BitDepth ||
                    candidate.color.flags.color_range != parameters->color.flags.color_range ||
                    (candidate.sequence.flags.film_grain_params_present && !parameters->sequence.flags.film_grain_params_present))
                    return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                active = candidate;
                garnet_vt_av1_rebind_parameters(&active);
                summary->sequencePayload = sample + cursor;
                summary->sequenceBytes = (uint16_t)size;
                summary->sequenceExtent = seqExtent;
                if (seqExtent.width != codedExtent.width || seqExtent.height != codedExtent.height) {
                    summary->requiresSessionResize = true;
                    activeCodedExtent = seqExtent;
                    /* A session-resizing CVS change wipes DPB slots, so frame 0 must be a keyframe. */
                    working = (struct garnet_vt_av1_dpb){0};
                }
            }
        } else if (type == 3 || type == 6) {
            if (openFrame) {
                const VkResult fl = commit_or_record_frame(device, session, commands, bitstream, paddedRange,
                                                           fallbackDst, scratchOutput, mirrors, dpbImages,
                                                           legacySlots, flushVideo, flushContext,
                                                           &current, &working, summary, record);
                if (fl != VK_SUCCESS) return fl;
                openFrame = false;
            }
            if (!size) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            current = (struct av1_frame){0};
            struct av1_bits reader = { .data = sample + cursor, .bits = (size_t)size * 8 };
            if (!av1_frame_header(&reader, &current, &active, &working, activeCodedExtent, temporalId, spatialId))
                return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            if (!summary->frameCount && !current.showExisting && current.key)
                summary->keyReset = true;
            current.info.frameHeaderOffset = (uint32_t)start;
            if (type == 3 || current.showExisting) {
                if (av1_read(&reader, 1) != 1) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                if (av1_read(&reader, (8 - reader.index % 8) % 8) || reader.invalid)
                    return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                cursor += reader.index / 8;
                if (cursor != end) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            } else {
                if (av1_read(&reader, (8 - reader.index % 8) % 8) || reader.invalid)
                    return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                cursor += reader.index / 8;
                if (!av1_tile_group(&current, sample, cursor, end))
                    return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            }
            openFrame = true;
            if (current.showExisting || current.tileCount == current.tiles.TileCols * current.tiles.TileRows) {
                const VkResult fl = commit_or_record_frame(device, session, commands, bitstream, paddedRange,
                                                           fallbackDst, scratchOutput, mirrors, dpbImages,
                                                           legacySlots, flushVideo, flushContext,
                                                           &current, &working, summary, record);
                if (fl != VK_SUCCESS) return fl;
                openFrame = false;
            }
        } else if (type == 4) {
            if (!openFrame || current.showExisting || !av1_tile_group(&current, sample, cursor, end))
                return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            if (current.tileCount == current.tiles.TileCols * current.tiles.TileRows) {
                const VkResult fl = commit_or_record_frame(device, session, commands, bitstream, paddedRange,
                                                           fallbackDst, scratchOutput, mirrors, dpbImages,
                                                           legacySlots, flushVideo, flushContext,
                                                           &current, &working, summary, record);
                if (fl != VK_SUCCESS) return fl;
                openFrame = false;
            }
        } else if (type != 2 && type != 5 && type != 7 && type != 15 && !garnet_vt_av1_obu_reserved(type)) {
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        }
        cursor = end;
    }

    if (openFrame || !summary->frameCount) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (pending) *pending = working;
    return VK_SUCCESS;
}

void garnet_vt_av1_dpb_clear_slot(struct garnet_vt_av1_dpb *dpb, int32_t slot) {
    if (!dpb || slot < 0 || (uint32_t)slot > STD_VIDEO_AV1_NUM_REF_FRAMES) return;
    dpb->slots[slot] = (struct garnet_vt_av1_reference){0};
    for (unsigned idx = 0; idx < STD_VIDEO_AV1_NUM_REF_FRAMES; ++idx) {
        if (dpb->map[idx] == (uint8_t)slot) {
            dpb->map[idx] = UINT8_MAX;
            dpb->mirrorMap[idx] = UINT8_MAX;
        }
    }
}

void garnet_vt_av1_dpb_clear_mask(struct garnet_vt_av1_dpb *dpb, uint16_t slotMask) {
    if (!dpb || !slotMask) return;
    for (uint32_t slot = 0; slot <= STD_VIDEO_AV1_NUM_REF_FRAMES; ++slot) {
        if (slotMask & (1u << slot))
            garnet_vt_av1_dpb_clear_slot(dpb, (int32_t)slot);
    }
}

void garnet_vt_av1_dpb_reset(struct garnet_vt_av1_dpb *dpb) {
    if (!dpb) return;
    *dpb = (struct garnet_vt_av1_dpb){0};
    memset(dpb->map, 0xFF, sizeof(dpb->map));
    memset(dpb->mirrorMap, 0xFF, sizeof(dpb->mirrorMap));
}

bool garnet_vt_av1_failure_mutates_dpb(const struct garnet_vt_av1_tu_result *summary, bool inspected, bool partialFlushed) {
    if (!inspected || partialFlushed || !summary) return true;
    return summary->keyReset || summary->dpbWrittenMask != 0u || summary->requiresSessionResize ||
           summary->sequenceBytes != 0u;
}

static VkResult av1_finalize_native_plan(const struct garnet_vt_av1_parameters *active,
                                         const struct av1_frame *current,
                                         struct garnet_vt_av1_dpb *working,
                                         bool seqChanged,
                                         bool requiresResize,
                                         VkExtent2D seqExtent,
                                         struct garnet_vt_av1_native_plan *plan) {
    memset(plan, 0, sizeof(*plan));
    plan->sequence = active->sequence;
    plan->color = active->color;
    plan->sequenceChanged = seqChanged;
    plan->requiresSessionResize = requiresResize;
    plan->sequenceWidth = seqExtent.width;
    plan->sequenceHeight = seqExtent.height;

    if (current->showExisting) {
        if (!working->initialized || current->showExistingIdx >= STD_VIDEO_AV1_NUM_REF_FRAMES)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        const unsigned refSlot = working->map[current->showExistingIdx];
        if (refSlot >= STD_VIDEO_AV1_NUM_REF_FRAMES + 1u || !working->slots[refSlot].valid)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

        struct garnet_vt_av1_dpb next = *working;
        /* AV1 spec 7.21: showing an existing KEY frame refreshes all 8 logical reference slots. */
        if (working->slots[refSlot].info.frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY) {
            for (unsigned idx = 0; idx < STD_VIDEO_AV1_NUM_REF_FRAMES; ++idx) {
                next.map[idx] = (uint8_t)refSlot;
                next.mirrorMap[idx] = UINT8_MAX;
            }
            for (unsigned s = 0; s <= STD_VIDEO_AV1_NUM_REF_FRAMES; ++s) {
                if (s != refSlot)
                    next.slots[s] = (struct garnet_vt_av1_reference){0};
            }
        }
        plan->showExisting = true;
        plan->showExistingIdx = current->showExistingIdx;
        plan->showExistingSlot = refSlot;
        plan->showFrame = true;
        plan->setupSlot = refSlot;
        plan->codedWidth = working->slots[refSlot].upscaledWidth;
        plan->upscaledWidth = working->slots[refSlot].upscaledWidth;
        plan->height = working->slots[refSlot].height;
        plan->hasFilmGrain = working->slots[refSlot].applyGrain;
        if (plan->hasFilmGrain) {
            plan->filmGrain = working->slots[refSlot].grain;
            plan->standard.pFilmGrain = &plan->filmGrain;
        }
        for (unsigned name = 0; name < STD_VIDEO_AV1_REFS_PER_FRAME; ++name)
            plan->referenceNameSlotIndices[name] = -1;
        plan->nextDpb = next;
        *working = next;
        return VK_SUCCESS;
    }

    if (!current->tileCount || current->tileCount > maxTiles ||
        current->tileCount != current->tiles.TileCols * current->tiles.TileRows)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    unsigned used = 0, live = 0;
    const bool reset = !working->initialized || (current->key && current->showFrame);
    if (!reset) {
        for (unsigned index = 0; index < STD_VIDEO_AV1_NUM_REF_FRAMES; ++index) {
            if (working->map[index] < STD_VIDEO_AV1_NUM_REF_FRAMES + 1u &&
                working->slots[working->map[index]].valid)
                live |= 1u << working->map[index];
        }
    }
    for (unsigned name = 0; name < STD_VIDEO_AV1_REFS_PER_FRAME; ++name) {
        const int32_t idx = current->info.referenceNameSlotIndices[name];
        if (idx >= 0) used |= 1u << (unsigned)idx;
    }
    if (used & ~live) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const unsigned slot = (unsigned)__builtin_ctz(~live);
    if (slot >= STD_VIDEO_AV1_NUM_REF_FRAMES + 1u)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    /* Cleanly clear all stale slots on key/IDR reset and prune unreferenced slots after map update. */
    struct garnet_vt_av1_dpb next;
    if (reset) {
        memset(&next, 0, sizeof(next));
        memset(next.map, UINT8_MAX, sizeof(next.map));
        memset(next.mirrorMap, UINT8_MAX, sizeof(next.mirrorMap));
    } else {
        next = *working;
    }
    next.initialized = true;
    if (current->standard.refresh_frame_flags != 0u) {
        next.slots[slot] = current->reference;
    }
    for (unsigned index = 0; index < STD_VIDEO_AV1_NUM_REF_FRAMES; ++index) {
        if (current->standard.refresh_frame_flags & (1u << index)) {
            next.map[index] = (uint8_t)slot;
            next.mirrorMap[index] = UINT8_MAX;
        } else if (reset || !(current->validLogical & (1u << index))) {
            next.map[index] = UINT8_MAX;
            next.mirrorMap[index] = UINT8_MAX;
        }
    }
    unsigned nextLive = 0u;
    for (unsigned index = 0; index < STD_VIDEO_AV1_NUM_REF_FRAMES; ++index) {
        if (next.map[index] < STD_VIDEO_AV1_NUM_REF_FRAMES + 1u)
            nextLive |= 1u << next.map[index];
    }
    for (unsigned s = 0; s <= STD_VIDEO_AV1_NUM_REF_FRAMES; ++s) {
        if (!(nextLive & (1u << s)))
            next.slots[s] = (struct garnet_vt_av1_reference){0};
    }

    plan->standard = current->standard;
    plan->tiles = current->tiles;
    plan->quant = current->quant;
    plan->cdef = current->cdef;
    plan->restoration = current->restoration;
    plan->loopFilter = current->reference.filter;
    plan->segmentation = current->reference.segmentation;
    plan->globalMotion = current->reference.globalMotion;
    memcpy(plan->colStarts, current->colStarts, sizeof(plan->colStarts));
    memcpy(plan->rowStarts, current->rowStarts, sizeof(plan->rowStarts));
    memcpy(plan->colWidths, current->colWidths, sizeof(plan->colWidths));
    memcpy(plan->rowHeights, current->rowHeights, sizeof(plan->rowHeights));
    memcpy(plan->tileOffsets, current->tileOffsets, current->tileCount * sizeof(plan->tileOffsets[0]));
    memcpy(plan->tileSizes, current->tileSizes, current->tileCount * sizeof(plan->tileSizes[0]));
    plan->tileCount = current->tileCount;
    plan->codedWidth = current->width;
    plan->upscaledWidth = current->reference.upscaledWidth;
    plan->height = current->height;
    plan->setupSlot = slot;
    for (unsigned name = 0; name < STD_VIDEO_AV1_REFS_PER_FRAME; ++name) {
        const int32_t rslot = current->info.referenceNameSlotIndices[name];
        plan->referenceNameSlotIndices[name] = rslot;
        plan->refSlotSignBias[name] = (rslot >= 0 && (uint32_t)rslot <= STD_VIDEO_AV1_NUM_REF_FRAMES)
            ? working->slots[rslot].info.RefFrameSignBias : 0u;
    }
    plan->liveSlotMask = live;
    plan->reset = reset;
    plan->showFrame = current->showFrame;
    plan->hasCdef = current->standard.pCDEF != NULL;
    plan->hasRestoration = current->standard.pLoopRestoration != NULL;
    plan->hasFilmGrain = current->reference.applyGrain;
    if (plan->hasFilmGrain) {
        plan->filmGrain = current->reference.grain;
        plan->standard.pFilmGrain = &plan->filmGrain;
    } else {
        plan->standard.pFilmGrain = NULL;
    }
    plan->nextDpb = next;
    *working = next;
    return VK_SUCCESS;
}

VkResult garnet_vt_av1_plan_tu(const struct garnet_vt_av1_parameters *parameters,
                               const uint8_t *sample, size_t bytes,
                               VkExtent2D codedExtent,
                               const struct garnet_vt_av1_dpb *state,
                               struct garnet_vt_av1_native_plan *plans,
                               uint32_t maxPlans,
                               uint32_t *outPlanCount,
                               struct garnet_vt_av1_parameters *outUpdatedParams) {
    if (outPlanCount) *outPlanCount = 0u;
    if (!parameters || !sample || !bytes || bytes > UINT32_MAX / 8u || !state || !plans || !maxPlans || !outPlanCount)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (parameters->color.BitDepth > 10u ||
        !parameters->color.subsampling_x || !parameters->color.subsampling_y)
        return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;

    struct garnet_vt_av1_parameters active = *parameters;
    garnet_vt_av1_rebind_parameters(&active);
    struct garnet_vt_av1_dpb working = *state;
    VkExtent2D activeExtent = codedExtent;
    VkExtent2D seqExtent = {
        active.sequence.max_frame_width_minus_1 + 1u,
        active.sequence.max_frame_height_minus_1 + 1u,
    };
    bool seqChanged = false;
    bool requiresResize = false;
    struct av1_frame current = {0};
    bool openFrame = false;
    uint32_t count = 0u;
    uint32_t shownCount = 0u;

    size_t cursor = 0;
    while (cursor < bytes) {
        const size_t start = cursor;
        const uint8_t header = sample[cursor++];
        if (header & 128u) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        unsigned temporalId = 0, spatialId = 0;
        if (header & 4u) {
            if (cursor >= bytes) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            const uint8_t ext = sample[cursor++];
            temporalId = (ext >> 5) & 7u;
            spatialId = (ext >> 3) & 3u;
        }
        uint64_t size = bytes - cursor;
        if (header & 2u) {
            size = 0;
            unsigned shift = 0;
            for (unsigned i = 0;; ++i) {
                if (i == 8 || cursor >= bytes) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                const uint8_t value = sample[cursor++];
                size |= (uint64_t)(value & 127u) << shift;
                shift += 7;
                if (!(value & 128u)) break;
            }
        }
        if (size > bytes - cursor) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        const unsigned type = (header >> 3) & 15u;
        const size_t end = cursor + (size_t)size;

        if (type == 1) {
            if (openFrame || count > 0u) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            if (size != active.sequenceBytes || memcmp(sample + cursor, active.sequencePayload, (size_t)size)) {
                struct garnet_vt_av1_parameters candidate;
                const VkResult parsed = garnet_vt_av1_parse_sequence(&candidate, sample + cursor, (size_t)size);
                if (parsed != VK_SUCCESS) return parsed;
                const VkExtent2D nextSeqExtent = {
                    candidate.sequence.max_frame_width_minus_1 + 1u,
                    candidate.sequence.max_frame_height_minus_1 + 1u,
                };
                if (!nextSeqExtent.width || !nextSeqExtent.height ||
                    nextSeqExtent.width > 8192u || nextSeqExtent.height > 4352u)
                    return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
                if (candidate.color.BitDepth != parameters->color.BitDepth ||
                    candidate.color.flags.color_range != parameters->color.flags.color_range ||
                    !candidate.color.subsampling_x || !candidate.color.subsampling_y)
                    return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
                active = candidate;
                garnet_vt_av1_rebind_parameters(&active);
                seqChanged = true;
                seqExtent = nextSeqExtent;
                if (nextSeqExtent.width != codedExtent.width || nextSeqExtent.height != codedExtent.height) {
                    requiresResize = true;
                    activeExtent = nextSeqExtent;
                    working = (struct garnet_vt_av1_dpb){0};
                }
            }
        } else if (type == 3 || type == 6) {
            if (openFrame) {
                if (count >= maxPlans) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
                const VkResult fr = av1_finalize_native_plan(&active, &current, &working,
                                                             count == 0u ? seqChanged : false,
                                                             count == 0u ? requiresResize : false,
                                                             seqExtent, &plans[count]);
                if (fr != VK_SUCCESS) return fr;
                if (plans[count].showFrame) shownCount++;
                count++;
                openFrame = false;
            }
            if (!size) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            current = (struct av1_frame){0};
            struct av1_bits reader = { .data = sample + cursor, .bits = (size_t)size * 8u };
            if (!av1_frame_header(&reader, &current, &active, &working, activeExtent, temporalId, spatialId))
                return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            current.info.frameHeaderOffset = (uint32_t)start;
            if (type == 3 || current.showExisting) {
                if (av1_read(&reader, 1) != 1) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                if (av1_read(&reader, (8u - reader.index % 8u) % 8u) || reader.invalid)
                    return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                cursor += reader.index / 8u;
                if (cursor != end) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            } else {
                if (av1_read(&reader, (8u - reader.index % 8u) % 8u) || reader.invalid)
                    return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                cursor += reader.index / 8u;
                if (!av1_tile_group(&current, sample, cursor, end))
                    return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            }
            openFrame = true;
            if (current.showExisting || current.tileCount == current.tiles.TileCols * current.tiles.TileRows) {
                if (count >= maxPlans) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
                const VkResult fr = av1_finalize_native_plan(&active, &current, &working,
                                                             count == 0u ? seqChanged : false,
                                                             count == 0u ? requiresResize : false,
                                                             seqExtent, &plans[count]);
                if (fr != VK_SUCCESS) return fr;
                if (plans[count].showFrame) shownCount++;
                count++;
                openFrame = false;
            }
        } else if (type == 4) {
            if (!openFrame || current.showExisting || !av1_tile_group(&current, sample, cursor, end))
                return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            if (current.tileCount == current.tiles.TileCols * current.tiles.TileRows) {
                if (count >= maxPlans) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
                const VkResult fr = av1_finalize_native_plan(&active, &current, &working,
                                                             count == 0u ? seqChanged : false,
                                                             count == 0u ? requiresResize : false,
                                                             seqExtent, &plans[count]);
                if (fr != VK_SUCCESS) return fr;
                if (plans[count].showFrame) shownCount++;
                count++;
                openFrame = false;
            }
        } else if (type != 2 && type != 5 && type != 7 && type != 15 && !garnet_vt_av1_obu_reserved(type)) {
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        }
        cursor = end;
    }

    if (openFrame || count == 0u || shownCount > 1u)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (outUpdatedParams) {
        *outUpdatedParams = active;
        garnet_vt_av1_rebind_parameters(outUpdatedParams);
    }
    *outPlanCount = count;
    return VK_SUCCESS;
}

VkResult garnet_vt_av1_plan_frame(const struct garnet_vt_av1_parameters *parameters,
                                  const uint8_t *sample, size_t bytes,
                                  VkExtent2D codedExtent,
                                  const struct garnet_vt_av1_dpb *state,
                                  struct garnet_vt_av1_native_plan *plan) {
    uint32_t count = 0u;
    const VkResult res = garnet_vt_av1_plan_tu(parameters, sample, bytes, codedExtent, state,
                                               plan, 1u, &count, NULL);
    if (res != VK_SUCCESS) return res;
    return count == 1u ? VK_SUCCESS : VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
}

VkResult garnet_vt_inspect_av1_tu(const struct garnet_vt_av1_parameters *parameters, const uint8_t *sample, size_t bytes,
                                  VkExtent2D codedExtent, const struct garnet_vt_av1_dpb *state,
                                  struct garnet_vt_av1_tu_result *summary) {
    if (!parameters || !sample || !bytes || bytes > UINT32_MAX / 8 || !state || !summary)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    return walk_av1_tu(NULL, NULL, parameters, VK_NULL_HANDLE, NULL, sample, bytes, 0, codedExtent,
                       NULL, NULL, NULL, NULL, NULL, NULL, NULL, state, NULL, summary, false, true);
}

VkResult garnet_vt_av1_resize_session(const struct garnet_video_device *device, struct garnet_vt_profile *profile,
                                      const uint8_t *sequencePayload, size_t sequenceBytes, VkFormat pixelFormat,
                                      struct garnet_vt_av1_parameters *parameters, struct garnet_vt_session *session,
                                      struct garnet_vt_optimal_image slotImages[STD_VIDEO_AV1_NUM_REF_FRAMES + 1],
                                      struct garnet_vt_optimal_image mirrors[STD_VIDEO_AV1_NUM_REF_FRAMES],
                                      struct garnet_vt_output_pool *outputPool, struct garnet_vt_av1_dpb *dpb,
                                      VkExtent2D *codedOut, bool *initializedDpb) {
    if (!device || !profile || !sequencePayload || !sequenceBytes || pixelFormat == VK_FORMAT_UNDEFINED ||
        !parameters || !session || !slotImages || !mirrors || !outputPool || !dpb || !codedOut || !initializedDpb)
        return VK_ERROR_INITIALIZATION_FAILED;

    struct garnet_vt_av1_parameters nextParams;
    VkResult result = garnet_vt_av1_parse_sequence(&nextParams, sequencePayload, sequenceBytes);
    if (result != VK_SUCCESS) return result;
    const VkExtent2D newExtent = {
        nextParams.sequence.max_frame_width_minus_1 + 1u,
        nextParams.sequence.max_frame_height_minus_1 + 1u,
    };
    if (!newExtent.width || !newExtent.height || newExtent.width > 8192 || newExtent.height > 4352)
        return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    if (nextParams.color.BitDepth != parameters->color.BitDepth ||
        nextParams.color.flags.color_range != parameters->color.flags.color_range ||
        (nextParams.sequence.flags.film_grain_params_present && !parameters->sequence.flags.film_grain_params_present))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    struct garnet_vt_profile nextProfile = *profile;
    nextProfile.info.pNext = &nextProfile.codec;
    nextProfile.codec.decodeAV1.filmGrainSupport = nextParams.sequence.flags.film_grain_params_present;

    struct garnet_vt_session nextSession = {0};
    result = garnet_vt_av1_decode_session(device, &nextParams, &nextSession);
    if (result != VK_SUCCESS) return result;

    struct garnet_vt_optimal_image nextSlots[STD_VIDEO_AV1_NUM_REF_FRAMES + 1] = {0};
    for (unsigned s = 0; s < STD_VIDEO_AV1_NUM_REF_FRAMES + 1u; ++s) {
        result = garnet_vt_create_optimal_image(device, &nextProfile.info, newExtent, pixelFormat, true, &nextSlots[s]);
        if (result != VK_SUCCESS) {
            for (unsigned j = 0; j < s; ++j) garnet_vt_destroy_optimal_image(device, &nextSlots[j]);
            garnet_vt_destroy_session(device, &nextSession);
            return result;
        }
    }

    for (unsigned s = 0; s < STD_VIDEO_AV1_NUM_REF_FRAMES + 1u; ++s) {
        garnet_vt_destroy_optimal_image(device, &slotImages[s]);
        slotImages[s] = nextSlots[s];
    }
    for (unsigned m = 0; m < STD_VIDEO_AV1_NUM_REF_FRAMES; ++m)
        garnet_vt_destroy_optimal_image(device, &mirrors[m]);
    garnet_vt_destroy_output_pool(device, outputPool);
    garnet_vt_destroy_session(device, session);

    *session = nextSession;
    *parameters = nextParams;
    garnet_vt_av1_rebind_parameters(parameters);
    profile->codec.decodeAV1.filmGrainSupport = nextParams.sequence.flags.film_grain_params_present;
    profile->info.pNext = &profile->codec;
    *dpb = (struct garnet_vt_av1_dpb){0};
    *codedOut = newExtent;
    *initializedDpb = false;
    return VK_SUCCESS;
}

VkResult garnet_vt_record_av1_tu(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                 const struct garnet_vt_av1_parameters *parameters, VkCommandBuffer commands,
                                 const struct garnet_vt_bitstream *bitstream, size_t bytes, VkExtent2D codedExtent,
                                 struct garnet_vt_optimal_image *scratchOutput,
                                 struct garnet_vt_optimal_image mirrors[STD_VIDEO_AV1_NUM_REF_FRAMES],
                                 struct garnet_vt_optimal_image dpbImages[STD_VIDEO_AV1_NUM_REF_FRAMES + 1],
                                 const struct garnet_vt_av1_dpb *state, struct garnet_vt_av1_dpb *pending,
                                 garnet_vt_av1_flush_fn flushVideo, void *flushContext,
                                 struct garnet_vt_av1_tu_result *resultOut) {
    if (session->operation != VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    const VkDeviceSize alignment = session->bitstreamSizeAlignment;
    if (!alignment || !bytes || bytes > bitstream->bytes || bytes > UINT32_MAX / 8 ||
        !bitstream->mapping || !bitstream->buffer || !dpbImages || !state || !pending || state == pending)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const VkDeviceSize padding = (alignment - bytes % alignment) % alignment;
    if (padding > bitstream->bytes - bytes) return VK_INCOMPLETE;

    struct garnet_vt_av1_tu_result summary;
    const VkResult valid = walk_av1_tu(NULL, NULL, parameters, VK_NULL_HANDLE, NULL, bitstream->mapping, bytes,
                                       0, codedExtent, NULL, NULL, mirrors, dpbImages, NULL, NULL, NULL,
                                       state, NULL, &summary, false, false);
    if (valid != VK_SUCCESS) return valid;

    memset((uint8_t *)bitstream->mapping + bytes, 0, padding);
    struct garnet_vt_av1_tu_result recorded;
    const VkResult result = walk_av1_tu(device, session, parameters, commands, bitstream, bitstream->mapping, bytes,
                                        bytes + padding, codedExtent, NULL, scratchOutput, mirrors, dpbImages,
                                        NULL, flushVideo, flushContext, state, pending, &recorded, true, false);
    if (result == VK_SUCCESS && resultOut) *resultOut = recorded;
    return result;
}

VkResult garnet_vt_record_av1_decode(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                     const struct garnet_vt_av1_parameters *parameters, VkCommandBuffer commands,
                                     const struct garnet_vt_bitstream *bitstream, size_t bytes,
                                     const VkVideoPictureResourceInfoKHR *destination, const VkVideoPictureResourceInfoKHR *slots,
                                     const struct garnet_vt_av1_dpb *state, struct garnet_vt_av1_dpb *pending) {
    if (session->operation != VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    const VkDeviceSize alignment = session->bitstreamSizeAlignment;
    if (!alignment || !bytes || bytes > bitstream->bytes || bytes > UINT32_MAX / 8 || !bitstream->mapping ||
        !bitstream->buffer || !destination || !destination->imageViewBinding || state == pending)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const VkDeviceSize padding = (alignment - bytes % alignment) % alignment;
    if (padding > bitstream->bytes - bytes) return VK_INCOMPLETE;

    struct garnet_vt_av1_tu_result summary;
    const VkResult valid = walk_av1_tu(NULL, NULL, parameters, VK_NULL_HANDLE, NULL, bitstream->mapping, bytes,
                                       0, destination->codedExtent, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
                                       state, NULL, &summary, false, false);
    if (valid != VK_SUCCESS) return valid;

    memset((uint8_t *)bitstream->mapping + bytes, 0, padding);
    return walk_av1_tu(device, session, parameters, commands, bitstream, bitstream->mapping, bytes,
                       bytes + padding, destination->codedExtent, destination, NULL, NULL, NULL, slots,
                       NULL, NULL, state, pending, &summary, true, false);
}

bool garnet_vt_av1_pack_film_grain_meta(const StdVideoAV1FilmGrain *grain,
                                        uint8_t out[GARNET_VT_AV1_FILM_GRAIN_META_BYTES],
                                        size_t *outBytes) {
    if (!grain || !out) return false;
    if (grain->num_y_points > STD_VIDEO_AV1_MAX_NUM_Y_POINTS ||
        grain->num_cb_points > STD_VIDEO_AV1_MAX_NUM_CB_POINTS ||
        grain->num_cr_points > STD_VIDEO_AV1_MAX_NUM_CR_POINTS ||
        grain->ar_coeff_lag > 3u)
        return false;

    memset(out, 0, GARNET_VT_AV1_FILM_GRAIN_META_BYTES);
    size_t pos = 0u;
    /* Header: magic "GFG1" (4 bytes), flags (1), grain_seed LE16 (2), ref_idx (1). */
    out[pos++] = 'G';
    out[pos++] = 'F';
    out[pos++] = 'G';
    out[pos++] = '1';
    out[pos++] = (uint8_t)((grain->flags.chroma_scaling_from_luma ? 0x01u : 0u) |
                           (grain->flags.overlap_flag ? 0x02u : 0u) |
                           (grain->flags.clip_to_restricted_range ? 0x04u : 0u) |
                           (grain->flags.update_grain ? 0x08u : 0u));
    out[pos++] = (uint8_t)(grain->grain_seed & 0xFFu);
    out[pos++] = (uint8_t)((grain->grain_seed >> 8) & 0xFFu);
    out[pos++] = grain->film_grain_params_ref_idx;

    /* Scaling / AR parameters (4 bytes). */
    out[pos++] = grain->grain_scaling_minus_8;
    out[pos++] = grain->ar_coeff_lag;
    out[pos++] = grain->ar_coeff_shift_minus_6;
    out[pos++] = grain->grain_scale_shift;

    /* Chroma luma/offset parameters (8 bytes). */
    out[pos++] = grain->cb_mult;
    out[pos++] = grain->cb_luma_mult;
    out[pos++] = (uint8_t)(grain->cb_offset & 0xFFu);
    out[pos++] = (uint8_t)((grain->cb_offset >> 8) & 0xFFu);
    out[pos++] = grain->cr_mult;
    out[pos++] = grain->cr_luma_mult;
    out[pos++] = (uint8_t)(grain->cr_offset & 0xFFu);
    out[pos++] = (uint8_t)((grain->cr_offset >> 8) & 0xFFu);

    /* Point counts (4 bytes). */
    out[pos++] = grain->num_y_points;
    out[pos++] = grain->num_cb_points;
    out[pos++] = grain->num_cr_points;
    out[pos++] = 0u;

    /* Piecewise-linear scaling LUT points (68 bytes). */
    memcpy(out + pos, grain->point_y_value, STD_VIDEO_AV1_MAX_NUM_Y_POINTS);
    pos += STD_VIDEO_AV1_MAX_NUM_Y_POINTS;
    memcpy(out + pos, grain->point_y_scaling, STD_VIDEO_AV1_MAX_NUM_Y_POINTS);
    pos += STD_VIDEO_AV1_MAX_NUM_Y_POINTS;
    memcpy(out + pos, grain->point_cb_value, STD_VIDEO_AV1_MAX_NUM_CB_POINTS);
    pos += STD_VIDEO_AV1_MAX_NUM_CB_POINTS;
    memcpy(out + pos, grain->point_cb_scaling, STD_VIDEO_AV1_MAX_NUM_CB_POINTS);
    pos += STD_VIDEO_AV1_MAX_NUM_CB_POINTS;
    memcpy(out + pos, grain->point_cr_value, STD_VIDEO_AV1_MAX_NUM_CR_POINTS);
    pos += STD_VIDEO_AV1_MAX_NUM_CR_POINTS;
    memcpy(out + pos, grain->point_cr_scaling, STD_VIDEO_AV1_MAX_NUM_CR_POINTS);
    pos += STD_VIDEO_AV1_MAX_NUM_CR_POINTS;

    /* Autoregressive coefficients (24 + 25 + 25 = 74 bytes; total = 166 bytes, 2 reserved). */
    memcpy(out + pos, grain->ar_coeffs_y_plus_128, STD_VIDEO_AV1_MAX_NUM_POS_LUMA);
    pos += STD_VIDEO_AV1_MAX_NUM_POS_LUMA;
    memcpy(out + pos, grain->ar_coeffs_cb_plus_128, STD_VIDEO_AV1_MAX_NUM_POS_CHROMA);
    pos += STD_VIDEO_AV1_MAX_NUM_POS_CHROMA;
    memcpy(out + pos, grain->ar_coeffs_cr_plus_128, STD_VIDEO_AV1_MAX_NUM_POS_CHROMA);
    pos += STD_VIDEO_AV1_MAX_NUM_POS_CHROMA;

    if (outBytes) *outBytes = GARNET_VT_AV1_FILM_GRAIN_META_BYTES;
    return pos <= GARNET_VT_AV1_FILM_GRAIN_META_BYTES;
}
