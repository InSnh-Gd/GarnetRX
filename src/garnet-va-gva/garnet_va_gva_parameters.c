#include "garnet_va_gva_parameters.h"
#include "../garnet-vt/garnet_vt_rbsp_writer.h"

/* Offsets are relative to AppleGVA's active sequence and picture parameter records. */
enum {
    hevcSpsRecordBytes           = 0x8e82u,
    hevcPpsRecordBytes           = 0x19e5u,
    hevcSpsPocLsbMinus4Off       = 0x0e34u,
    hevcSpsScalingListEnabledOff = 0x1154u,
    hevcSpsScalingListPresentOff = 0x1155u,
    hevcSpsScalingListDataOff    = 0x1158u,
    hevcPpsScalingListPresentOff = 0x00fcu,
    hevcPpsScalingListDataOff    = 0x0100u,
    hevcScalingListDataBytes     = 0x18dcu,
    hevcSlPredModeFlagOff        = 0x0000u,
    hevcSlPredMatrixDeltaOff     = 0x0018u,
    hevcSlDcCoefMinus8Off        = 0x0078u,
    hevcSlMatrixDataOff          = 0x00acu,
    hevcSlDcCoefOff              = 0x18acu,
    /* pcm_enabled_flag; then at +2 four 32-bit values (two bit depths minus 1, block size minimum minus 3 and
     * range) and at +18 pcm_loop_filter_disabled_flag. */
    hevcSpsPcmOff                = 0x2a36u,
    hevcSpsLtrPresentFlagOff     = 0x8dd8u,
    hevcSpsLtrCountOff           = 0x8ddcu,
    hevcSpsLtrPocLsbOff          = 0x8de0u,
    hevcSpsLtrUsedFlagOff        = 0x8e60u,
    hevcSpsMaxLtrPics            = 32u,

    avcSpsScalingOff             = 0x0040u,
    avcPpsScalingOff             = 0x00bcu,
    /* Relative to one of the two above, all 32-bit: matrix_present_flag, eight list_present_flags, six 4x4 and
     * two 8x8 lists in coded (zig-zag) order, eight use_default flags. */
    avcScalingPresentOff         = 0x0004u,
    avcScalingListsOff           = 0x0024u,
    avcScalingDefaultOff         = 0x03a4u,
    avcScalingBytes              = 0x03c4u,
};

_Static_assert(hevcSpsScalingListPresentOff == hevcSpsScalingListEnabledOff + 1u &&
               hevcSpsScalingListDataOff + hevcScalingListDataBytes == 0x2a34u,
               "HEVC SPS scaling_list_data must meet amp_enabled_flag in AppleGVA SPS record");
_Static_assert(hevcPpsScalingListDataOff + hevcScalingListDataBytes == 0x19dcu,
               "HEVC PPS scaling_list_data must meet lists_modification_present_flag in AppleGVA PPS record");
_Static_assert(hevcSlMatrixDataOff + 4u * 6u * 64u * sizeof(uint32_t) == hevcSlDcCoefOff &&
               hevcSlDcCoefOff + 2u * 6u * sizeof(uint32_t) == hevcScalingListDataBytes,
               "HEVC scaling_list_data internal layout must match AppleGVA 0x18dc-byte record");
_Static_assert(hevcSpsLtrPocLsbOff + hevcSpsMaxLtrPics * sizeof(uint32_t) == hevcSpsLtrUsedFlagOff,
               "HEVC LTR POC LSB table must meet used_by_curr_pic_lt_sps_flag");
_Static_assert(hevcSpsLtrUsedFlagOff + hevcSpsMaxLtrPics <= hevcSpsRecordBytes,
               "HEVC LTR tables must fit inside AppleGVA SPS record");
_Static_assert(avcScalingListsOff + (6u * 16u + 2u * 64u) * sizeof(uint32_t) == avcScalingDefaultOff &&
               avcSpsScalingOff + avcScalingBytes == 0x404u && avcPpsScalingOff + avcScalingBytes == 0x480u,
               "H.264 scaling lists must end at log2_max_frame_num_minus4 (SPS) and second_chroma_qp_index_offset (PPS)");

static uint32_t word(const uint8_t *record, size_t offset) {
    uint32_t result;
    memcpy(&result, record + offset, sizeof(result));
    return result;
}

static void profile(struct vcn5_rbsp_writer *w, const uint8_t *sps, unsigned layers) {
    rw_hevc_ptl(w, word(sps, 0x14), word(sps, 0x40));
    if (layers) rw_put_bits(w, 0, 16);
}

static void ordering(struct vcn5_rbsp_writer *w, const uint8_t *sps, unsigned layers) {
    rw_put_bits(w, 1, 1);
    for (unsigned i = 0; i <= layers; i++) {
        rw_put_ue(w, word(sps, 0xe3c + 4 * i));
        rw_put_ue(w, word(sps, 0xf3c + 4 * i));
        rw_put_ue(w, word(sps, 0x103c + 4 * i));
    }
}

static bool short_term_sets(struct vcn5_rbsp_writer *w, const uint8_t *sps) {
    uint32_t count = word(sps, 0x2a4c);
    if (count > 64) return false;
    rw_put_ue(w, count);
    for (unsigned i = 0; i < count; i++) {
        const uint8_t *rps = sps + 0x2b2c + i * 0x188;
        uint32_t neg = word(rps, 0), pos = word(rps, 4);
        if (neg > 15 || pos > 15 - neg || word(rps, 8) != neg + pos) return false;
        /* The parser has already expanded inter-RPS prediction. */
        if (i) rw_put_bits(w, 0, 1);
        rw_put_ue(w, neg);
        rw_put_ue(w, pos);
        for (unsigned direction = 0; direction < 2; direction++) {
            int64_t previous = 0;
            for (unsigned j = 0; j < (direction ? pos : neg); j++) {
                int64_t poc = (int32_t)word(rps, 0x2c + direction * 64 + j * 4);
                int64_t delta = direction ? poc - previous : previous - poc;
                if (delta < 1 || delta > 32768) return false;
                rw_put_ue(w, (uint32_t)delta - 1);
                rw_put_bits(w, rps[12 + direction * 16 + j], 1);
                previous = poc;
            }
        }
    }
    return true;
}

static bool long_term_sets(struct vcn5_rbsp_writer *w, const uint8_t *sps) {
    const uint8_t present = sps[hevcSpsLtrPresentFlagOff];
    if (present > 1u) return false;
    rw_put_bits(w, present, 1);
    if (!present) return true;
    const uint32_t pocLsbMinus4 = word(sps, hevcSpsPocLsbMinus4Off);
    const uint32_t count = word(sps, hevcSpsLtrCountOff);
    if (pocLsbMinus4 > 12u || count > hevcSpsMaxLtrPics) return false;
    const uint32_t bits = pocLsbMinus4 + 4u;
    const uint32_t limit = 1u << bits;
    rw_put_ue(w, count);
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t pocLsb = word(sps, hevcSpsLtrPocLsbOff + i * sizeof(uint32_t));
        const uint8_t used = sps[hevcSpsLtrUsedFlagOff + i];
        if (pocLsb >= limit || used > 1u) return false;
        rw_put_bits(w, pocLsb, bits);
        rw_put_bits(w, used, 1);
    }
    return true;
}

static bool scaling_list_data(struct vcn5_rbsp_writer *w, const uint8_t *sl) {
    /* ITU-T H.265 up-right diagonal scan order (matches AppleGVA's raster scatter table). */
    static const uint8_t scan4x4[16] = {
        0, 4, 1, 8, 5, 2, 12, 9, 6, 3, 13, 10, 7, 14, 11, 15,
    };
    static const uint8_t scan8x8[64] = {
        0, 8, 1, 16, 9, 2, 24, 17, 10, 3, 32, 25, 18, 11, 4, 40,
        33, 26, 19, 12, 5, 48, 41, 34, 27, 20, 13, 6, 56, 49, 42, 35,
        28, 21, 14, 7, 57, 50, 43, 36, 29, 22, 15, 58, 51, 44, 37, 30,
        23, 59, 52, 45, 38, 31, 60, 53, 46, 39, 61, 54, 47, 62, 55, 63,
    };
    for (unsigned sizeId = 0; sizeId < 4u; ++sizeId) {
        const unsigned matrices = (sizeId == 3u) ? 2u : 6u;
        const unsigned coefs = (sizeId == 0u) ? 16u : 64u;
        const uint8_t *scan = (sizeId == 0u) ? scan4x4 : scan8x8;
        for (unsigned idx = 0; idx < matrices; ++idx) {
            const uint8_t predMode = sl[hevcSlPredModeFlagOff + sizeId * 6u + idx];
            if (predMode > 1u) return false;
            rw_put_bits(w, predMode, 1);
            if (!predMode) {
                const uint32_t delta = word(sl, hevcSlPredMatrixDeltaOff + (sizeId * 6u + idx) * sizeof(uint32_t));
                if (delta > idx) return false;
                rw_put_ue(w, delta);
            } else {
                int32_t nextCoef = 8;
                if (sizeId >= 2u) {
                    const int32_t dcMinus8 = (int32_t)word(sl,
                        hevcSlDcCoefMinus8Off + ((sizeId - 2u) * 6u + idx) * sizeof(int32_t));
                    if (dcMinus8 < -7 || dcMinus8 > 247) return false;
                    rw_put_se(w, dcMinus8);
                    nextCoef = dcMinus8 + 8;
                }
                const size_t matOff = hevcSlMatrixDataOff + sizeId * 0x600u + idx * 0x100u;
                for (unsigned i = 0; i < coefs; ++i) {
                    const uint32_t val = word(sl, matOff + (size_t)scan[i] * sizeof(uint32_t));
                    if (val < 1u || val > 255u) return false;
                    int32_t deltaCoef = (int32_t)val - nextCoef;
                    if (deltaCoef > 127) deltaCoef -= 256;
                    else if (deltaCoef < -128) deltaCoef += 256;
                    rw_put_se(w, deltaCoef);
                    nextCoef = (int32_t)val;
                }
            }
        }
    }
    return !w->overflow;
}

static size_t emit(struct vcn5_rbsp_writer *w, uint8_t type, struct garnet_avd_headers *out, size_t offset) {
    const uint8_t header[] = {(uint8_t)(type << 1), 1};
    rw_trailing_bits(w);
    return rw_emit_annex_b_nal(header, sizeof(header), w, out->bytes + offset, sizeof(out->bytes) - offset);
}

bool garnet_avd_hevc_headers(const void *cp, uint32_t width, uint32_t height, uint32_t depth,
                             struct garnet_avd_headers *out) {
    const void *seq, *pic;
    uint8_t s[hevcSpsRecordBytes], p[hevcPpsRecordBytes];
    if (!garnet_avd_safe_read_at(cp, GARNET_AVD_HEVC_DEC_PIC_PARAMS_OFF, &seq, sizeof(seq)) ||
        !garnet_avd_safe_read_at(cp, GARNET_AVD_HEVC_DEC_PPS_OFF, &pic, sizeof(pic)) ||
        !garnet_avd_safe_read(seq, s, sizeof(s)) || !garnet_avd_safe_read(pic, p, sizeof(p))) return false;

    uint32_t layers = word(s, 4), vps = word(s, 0), sps = word(s, 0xe04);
    uint32_t profileId = word(s, 0x14), lumaDepth = word(s, 0xe2c);
    const uint8_t scalingListEnabled = s[hevcSpsScalingListEnabledOff];
    const uint8_t spsScalingListPresent = scalingListEnabled ? s[hevcSpsScalingListPresentOff] : 0u;
    const uint8_t ppsScalingListPresent = p[hevcPpsScalingListPresentOff];
    if (layers > 6 || vps > 15 || sps > 15 || word(p, 0) > 63 || word(p, 4) != sps ||
        (profileId != 1 && profileId != 2 && profileId != 3) ||
        (profileId != 2 && lumaDepth != 0) ||
        word(s, 0xe08) != 1 || s[0xe0c] ||
        lumaDepth != word(s, 0xe30) || (lumaDepth != 0 && lumaDepth != 2) || depth != 8 + lumaDepth ||
        word(s, hevcSpsPocLsbMinus4Off) > 12u ||
        width != word(s, 0xe10) || height != word(s, 0xe14) ||
        scalingListEnabled > 1u || spsScalingListPresent > 1u || ppsScalingListPresent > 1u ||
        (ppsScalingListPresent && !scalingListEnabled) ||
        s[hevcSpsPcmOff] > 1u || (s[hevcSpsPcmOff] &&
         (word(s, hevcSpsPcmOff + 2u) > 7u + lumaDepth || word(s, hevcSpsPcmOff + 6u) > 7u + lumaDepth ||
          word(s, hevcSpsPcmOff + 10u) > 2u || word(s, hevcSpsPcmOff + 14u) > 2u)) ||
        word(p, 0x38) > 19 || word(p, 0x3c) > 21) return false;

    uint8_t rbsp[4096];
    struct vcn5_rbsp_writer w;
    rw_init(&w, rbsp, sizeof(rbsp));
    rw_put_bits(&w, vps, 4);
    rw_put_bits(&w, 3, 2);
    rw_put_bits(&w, 0, 6);
    rw_put_bits(&w, layers, 3);
    rw_put_bits(&w, s[8], 1);
    rw_put_bits(&w, 0xffff, 16);
    profile(&w, s, layers);
    ordering(&w, s, layers);
    rw_put_bits(&w, 0, 6);
    rw_put_ue(&w, 0);
    rw_put_bits(&w, 0, 2);
    out->length[0] = emit(&w, 32, out, 0);
    if (!out->length[0]) return false;

    rw_init(&w, rbsp, sizeof(rbsp));
    rw_put_bits(&w, vps, 4);
    rw_put_bits(&w, layers, 3);
    rw_put_bits(&w, s[8], 1);
    profile(&w, s, layers);
    rw_put_ue(&w, sps);
    rw_put_ue(&w, 1); /* chroma_format_idc */
    rw_put_ue(&w, width);
    rw_put_ue(&w, height);
    rw_put_bits(&w, s[0xe18], 1);
    if (s[0xe18]) {
        for (unsigned i = 0; i < 4; i++) rw_put_ue(&w, word(s, 0xe1c + 4*i));
    }
    rw_put_ue(&w, lumaDepth);
    rw_put_ue(&w, lumaDepth);
    rw_put_ue(&w, word(s, 0xe34));
    ordering(&w, s, layers);
    for (unsigned i = 0; i < 6; i++) rw_put_ue(&w, word(s, 0x113c + i * 4));
    rw_put_bits(&w, scalingListEnabled, 1); /* scaling_list_enabled_flag */
    if (scalingListEnabled) {
        rw_put_bits(&w, spsScalingListPresent, 1); /* sps_scaling_list_data_present_flag */
        if (spsScalingListPresent && !scaling_list_data(&w, s + hevcSpsScalingListDataOff)) return false;
    }
    rw_put_bits(&w, s[0x2a34], 1);
    rw_put_bits(&w, s[0x2a35], 1);
    rw_put_bits(&w, s[hevcSpsPcmOff], 1);
    if (s[hevcSpsPcmOff]) {
        rw_put_bits(&w, word(s, hevcSpsPcmOff + 2u), 4); /* sample bit depths minus 1 */
        rw_put_bits(&w, word(s, hevcSpsPcmOff + 6u), 4);
        rw_put_ue(&w, word(s, hevcSpsPcmOff + 10u)); /* log2 of the smallest PCM block minus 3 */
        rw_put_ue(&w, word(s, hevcSpsPcmOff + 14u)); /* and its distance to the largest */
        rw_put_bits(&w, s[hevcSpsPcmOff + 18u], 1); /* pcm_loop_filter_disabled_flag */
    }
    if (!short_term_sets(&w, s)) return false;
    if (!long_term_sets(&w, s)) return false;
    rw_put_bits(&w, s[0x8e80], 1);
    rw_put_bits(&w, s[0x8e81], 1);
    rw_put_bits(&w, 0, 2); /* VUI and SPS extensions */
    out->length[1] = emit(&w, 33, out, out->length[0]);
    if (!out->length[1]) return false;

    rw_init(&w, rbsp, sizeof(rbsp));
    rw_put_ue(&w, word(p, 0));
    rw_put_ue(&w, word(p, 4));
    rw_put_bits(&w, p[8], 1);
    rw_put_bits(&w, p[9], 1);
    rw_put_bits(&w, word(p, 0xc), 3);
    rw_put_bits(&w, p[0x10], 1);
    rw_put_bits(&w, p[0x11], 1);
    rw_put_ue(&w, word(p, 0x14));
    rw_put_ue(&w, word(p, 0x18));
    rw_put_se(&w, (int32_t)word(p, 0x1c));
    for (unsigned i = 0x20; i <= 0x22; i++) rw_put_bits(&w, p[i], 1);
    if (p[0x22]) rw_put_ue(&w, word(p, 0x24));
    rw_put_se(&w, (int32_t)word(p, 0x28));
    rw_put_se(&w, (int32_t)word(p, 0x2c));
    for (unsigned i = 0x30; i <= 0x35; i++) rw_put_bits(&w, p[i], 1);
    if (p[0x34]) {
        rw_put_ue(&w, word(p, 0x38));
        rw_put_ue(&w, word(p, 0x3c));
        rw_put_bits(&w, p[0x40], 1);
        if (!p[0x40]) {
            for (unsigned i = 0; i < word(p, 0x38); i++) rw_put_ue(&w, word(p, 0x44 + i*4));
            for (unsigned i = 0; i < word(p, 0x3c); i++) rw_put_ue(&w, word(p, 0x94 + i*4));
        }
        rw_put_bits(&w, p[0xec], 1);
    }
    rw_put_bits(&w, p[0xed], 1);
    rw_put_bits(&w, p[0xee], 1);
    if (p[0xee]) {
        rw_put_bits(&w, p[0xef], 1);
        rw_put_bits(&w, p[0xf0], 1);
        if (!p[0xf0]) {
            rw_put_se(&w, (int32_t)word(p, 0xf4));
            rw_put_se(&w, (int32_t)word(p, 0xf8));
        }
    }
    rw_put_bits(&w, ppsScalingListPresent, 1); /* pps_scaling_list_data_present_flag */
    if (ppsScalingListPresent && !scaling_list_data(&w, p + hevcPpsScalingListDataOff)) return false;
    rw_put_bits(&w, p[0x19dc], 1);
    rw_put_ue(&w, word(p, 0x19e0));
    rw_put_bits(&w, p[0x19e4], 1);
    rw_put_bits(&w, 0, 1); /* pps_extension_present_flag */
    out->length[2] = emit(&w, 34, out, out->length[0] + out->length[1]);
    return out->length[2] != 0;
}

/* H.264 7.3.2.1.1.1. A scale of 0 ends a list early: the rest repeats the last one, or at the start the default
 * list applies. */
static bool avc_scaling_lists(struct vcn5_rbsp_writer *w, const uint8_t *record, unsigned count) {
    const uint8_t *list = record + avcScalingListsOff;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned scales = i < 6 ? 16 : 64;
        const bool present = word(record, avcScalingPresentOff + 4 * i) != 0;
        const bool useDefault = word(record, avcScalingDefaultOff + 4 * i) != 0;
        rw_put_bits(w, present, 1);
        int32_t last = 8;
        for (unsigned j = 0; present && j < scales; ++j) {
            const uint32_t scale = useDefault ? 0 : word(list, 4 * j);
            if (scale > 255) return false;
            int32_t delta = (int32_t)scale - last;
            if (delta > 127) delta -= 256;
            else if (delta < -128) delta += 256;
            rw_put_se(w, delta);
            if (!scale) break;
            last = (int32_t)scale;
        }
        list += 4 * scales;
    }
    return true;
}

bool garnet_avd_avc_headers(const void *cp, uint32_t width, uint32_t height, struct garnet_avd_headers *out) {
    const void *seq, *pic;
    uint8_t s[0x850], p[0x484];
    if (!garnet_avd_safe_read_at(cp, GARNET_AVD_H264_DEC_PIC_PARAMS_OFF, &seq, sizeof(seq)) ||
        !garnet_avd_safe_read_at(cp, GARNET_AVD_H264_DEC_PPS_OFF, &pic, sizeof(pic)) ||
        !garnet_avd_safe_read(seq, s, sizeof(s)) || !garnet_avd_safe_read(pic, p, sizeof(p))) return false;
    const uint32_t profileId = word(s, 4), seqId = word(s, 0x28), pocType = word(s, 0x408);
    if ((profileId != 66 && profileId != 77 && profileId != 100) || seqId > 31 || word(p, 8) != seqId ||
        word(p, 4) > 255 || word(s, avcSpsScalingOff) > 1 || word(p, avcPpsScalingOff) > 1 ||
        (profileId != 100 && (word(s, avcSpsScalingOff) || word(p, avcPpsScalingOff))) ||
        word(p, 0x14) || pocType > 2 ||
        word(s, 0x830) != 1 || word(s, 0x828) != (width - 1) / 16 || word(s, 0x82c) != (height - 1) / 16 ||
        (profileId == 100 && (word(s, 0x2c) != 1 || word(s, 0x34) || word(s, 0x38)))) return false;

    uint8_t rbsp[2048];
    struct vcn5_rbsp_writer w;
    rw_init(&w, rbsp, sizeof(rbsp));
    rw_put_bits(&w, profileId, 8);
    for (unsigned i = 0; i < 6; i++) rw_put_bits(&w, word(s, 8 + 4*i), 1);
    rw_put_bits(&w, 0, 2);
    rw_put_bits(&w, word(s, 0x24), 8);
    rw_put_ue(&w, seqId);
    if (profileId == 100) {
        rw_put_ue(&w, 1);
        rw_put_ue(&w, 0);
        rw_put_ue(&w, 0);
        rw_put_bits(&w, word(s, 0x3c), 1);
        rw_put_bits(&w, word(s, avcSpsScalingOff), 1);
        if (word(s, avcSpsScalingOff) && !avc_scaling_lists(&w, s + avcSpsScalingOff, 8)) return false;
    }
    rw_put_ue(&w, word(s, 0x404));
    rw_put_ue(&w, pocType);
    if (pocType == 0) rw_put_ue(&w, word(s, 0x40c));
    if (pocType == 1) {
        rw_put_bits(&w, word(s, 0x410), 1);
        rw_put_se(&w, (int32_t)word(s, 0x414));
        rw_put_se(&w, (int32_t)word(s, 0x418));
        uint32_t count = word(s, 0x41c);
        if (count > 255) return false;
        rw_put_ue(&w, count);
        for (unsigned i = 0; i < count; i++) rw_put_se(&w, (int32_t)word(s, 0x420 + i*4));
    }
    rw_put_ue(&w, word(s, 0x820));
    rw_put_bits(&w, word(s, 0x824), 1);
    rw_put_ue(&w, word(s, 0x828));
    rw_put_ue(&w, word(s, 0x82c));
    rw_put_bits(&w, 1, 1);
    rw_put_bits(&w, word(s, 0x838), 1);
    rw_put_bits(&w, word(s, 0x83c), 1);
    if (word(s, 0x83c)) {
        for (unsigned i = 0; i < 4; i++) rw_put_ue(&w, word(s, 0x840 + i*4));
    }
    rw_put_bits(&w, 0, 1); /* VUI */
    rw_trailing_bits(&w);
    const uint8_t seqHeader = 0x67, picHeader = 0x68;
    out->length[0] = rw_emit_annex_b_nal(&seqHeader, 1, &w, out->bytes, sizeof(out->bytes));
    if (!out->length[0]) return false;
    rw_init(&w, rbsp, sizeof(rbsp));
    rw_put_ue(&w, word(p, 4));
    rw_put_ue(&w, seqId);
    rw_put_bits(&w, word(p, 0x0c), 1);
    rw_put_bits(&w, word(p, 0x10), 1);
    rw_put_ue(&w, 0); /* num_slice_groups_minus1 */
    rw_put_ue(&w, word(p, 0x90));
    rw_put_ue(&w, word(p, 0x94));
    rw_put_bits(&w, word(p, 0x98), 1);
    rw_put_bits(&w, word(p, 0x9c), 2);
    rw_put_se(&w, (int32_t)word(p, 0xa0));
    rw_put_se(&w, (int32_t)word(p, 0xa4));
    rw_put_se(&w, (int32_t)word(p, 0xa8));
    for (unsigned i = 0xac; i <= 0xb4; i += 4) rw_put_bits(&w, word(p, i), 1);
    if (profileId == 100) {
        const uint32_t transform8x8 = word(p, 0xb8) != 0;
        rw_put_bits(&w, transform8x8, 1);
        rw_put_bits(&w, word(p, avcPpsScalingOff), 1);
        if (word(p, avcPpsScalingOff) && !avc_scaling_lists(&w, p + avcPpsScalingOff, 6 + 2 * transform8x8))
            return false;
        rw_put_se(&w, (int32_t)word(p, 0x480));
    }
    rw_trailing_bits(&w);
    out->length[1] = rw_emit_annex_b_nal(&picHeader, 1, &w, out->bytes + out->length[0],
                                          sizeof(out->bytes) - out->length[0]);
    out->length[2] = 0;
    return out->length[1] != 0;
}
