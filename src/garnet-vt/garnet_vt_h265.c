#include "garnet_vt_h265.h"
#include "garnet_vt_rbsp.h"

#include <string.h>

static bool hevc_profile(struct rbsp *reader, StdVideoH265ProfileTierLevel *profile, unsigned layers) {
    if (read_bits(reader, 2)) return false;
    profile->flags.general_tier_flag = read_bits(reader, 1);
    profile->general_profile_idc = read_bits(reader, 5);
    if (profile->general_profile_idc != STD_VIDEO_H265_PROFILE_IDC_MAIN &&
        profile->general_profile_idc != STD_VIDEO_H265_PROFILE_IDC_MAIN_10 &&
        profile->general_profile_idc != STD_VIDEO_H265_PROFILE_IDC_MAIN_STILL_PICTURE) return false;
    read_bits(reader, 32);
    profile->flags.general_progressive_source_flag = read_bits(reader, 1);
    profile->flags.general_interlaced_source_flag = read_bits(reader, 1);
    profile->flags.general_non_packed_constraint_flag = read_bits(reader, 1);
    profile->flags.general_frame_only_constraint_flag = read_bits(reader, 1);
    if (profile->flags.general_interlaced_source_flag && !profile->flags.general_progressive_source_flag) return false;
    read_bits(reader, 32);
    read_bits(reader, 12);
    const uint32_t level = read_bits(reader, 8);
    const uint8_t levels[] = {30, 60, 63, 90, 93, 120, 123, 150, 153, 156, 180, 183, 186};
    profile->general_level_idc = STD_VIDEO_H265_LEVEL_IDC_INVALID;
    for (size_t index = 0; index < sizeof(levels); ++index) {
        if (level == levels[index]) profile->general_level_idc = (StdVideoH265LevelIdc)index;
    }
    if (profile->general_level_idc == STD_VIDEO_H265_LEVEL_IDC_INVALID) return false;
    unsigned sublayer[STD_VIDEO_H265_SUBLAYERS_LIST_SIZE];
    for (unsigned layer = 0; layer < layers; ++layer) sublayer[layer] = read_bits(reader, 2);
    if (layers && read_bits(reader, 2 * (8 - layers))) return false;
    for (unsigned layer = 0; layer < layers; ++layer) {
        if (sublayer[layer] & 2u) for (unsigned word = 0; word < 3; ++word) read_bits(reader, word == 2 ? 24 : 32);
        if (sublayer[layer] & 1u) read_bits(reader, 8);
    }
    return !reader->invalid;
}

static void hevc_ordering(struct rbsp *reader, StdVideoH265DecPicBufMgr *manager, unsigned layers, bool present) {
    for (unsigned layer = present ? 0 : layers; layer <= layers; ++layer) {
        manager->max_dec_pic_buffering_minus1[layer] = read_ue(reader, 15);
        manager->max_num_reorder_pics[layer] = read_ue(reader, manager->max_dec_pic_buffering_minus1[layer]);
        manager->max_latency_increase_plus1[layer] = read_ue(reader, UINT32_MAX - 1);
    }
    if (!present) {
        for (unsigned layer = 0; layer < layers; ++layer) {
            manager->max_dec_pic_buffering_minus1[layer] = manager->max_dec_pic_buffering_minus1[layers];
            manager->max_num_reorder_pics[layer] = manager->max_num_reorder_pics[layers];
            manager->max_latency_increase_plus1[layer] = manager->max_latency_increase_plus1[layers];
        }
    }
}

/* ITU-T H.265 Table 7-6 default 8x8/16x16/32x32 scaling lists in up-right diagonal scan order. */
static const uint8_t hevcDefaultIntra8x8[64] = {
    16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 16, 17, 16, 17, 18,
    17, 18, 18, 17, 18, 21, 19, 20, 21, 20, 19, 21, 24, 22, 22, 24,
    24, 22, 22, 24, 25, 25, 27, 30, 27, 25, 25, 29, 31, 35, 35, 31,
    29, 36, 41, 44, 41, 36, 47, 54, 54, 47, 65, 70, 65, 88, 88, 115,
};
static const uint8_t hevcDefaultInter8x8[64] = {
    16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 17, 17, 17, 17, 18,
    18, 18, 18, 18, 18, 20, 20, 20, 20, 20, 20, 20, 24, 24, 24, 24,
    24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 28, 28, 28, 28, 28,
    28, 33, 33, 33, 33, 33, 41, 41, 41, 41, 54, 54, 54, 71, 71, 91,
};

static uint8_t *hevc_scaling_row(StdVideoH265ScalingLists *sl, unsigned sizeId, unsigned idx) {
    switch (sizeId) {
    case 0: return sl->ScalingList4x4[idx];
    case 1: return sl->ScalingList8x8[idx];
    case 2: return sl->ScalingList16x16[idx];
    default: return sl->ScalingList32x32[idx];
    }
}

static bool hevc_scaling_list_data(struct rbsp *reader, StdVideoH265ScalingLists *sl) {
    *sl = (StdVideoH265ScalingLists){0};
    for (unsigned sizeId = 0; sizeId < 4; ++sizeId) {
        const unsigned step = sizeId == 3 ? 3u : 1u;
        const unsigned coefNum = sizeId == 0 ? 16u : 64u;
        for (unsigned matrixId = 0; matrixId < 6; matrixId += step) {
            const unsigned idx = sizeId == 3 ? matrixId / 3u : matrixId;
            uint8_t *dst = hevc_scaling_row(sl, sizeId, idx);
            if (!read_bits(reader, 1)) {
                const uint32_t delta = read_ue(reader, idx);
                if (reader->invalid) return false;
                if (!delta) {
                    if (sizeId == 0) memset(dst, 16, 16);
                    else memcpy(dst, matrixId < 3 ? hevcDefaultIntra8x8 : hevcDefaultInter8x8, 64);
                    if (sizeId == 2) sl->ScalingListDCCoef16x16[idx] = 16;
                    else if (sizeId == 3) sl->ScalingListDCCoef32x32[idx] = 16;
                } else {
                    const unsigned refIdx = idx - delta;
                    memcpy(dst, hevc_scaling_row(sl, sizeId, refIdx), coefNum);
                    if (sizeId == 2) sl->ScalingListDCCoef16x16[idx] = sl->ScalingListDCCoef16x16[refIdx];
                    else if (sizeId == 3) sl->ScalingListDCCoef32x32[idx] = sl->ScalingListDCCoef32x32[refIdx];
                }
            } else {
                int32_t nextCoef = 8;
                if (sizeId >= 2) {
                    const int32_t dcMinus8 = read_se(reader, -7, 247);
                    if (reader->invalid) return false;
                    nextCoef = dcMinus8 + 8;
                    if (sizeId == 2) sl->ScalingListDCCoef16x16[idx] = (uint8_t)nextCoef;
                    else sl->ScalingListDCCoef32x32[idx] = (uint8_t)nextCoef;
                }
                for (unsigned i = 0; i < coefNum; ++i) {
                    const int32_t deltaCoef = read_se(reader, -128, 127);
                    nextCoef = (nextCoef + deltaCoef + 256) % 256;
                    if (reader->invalid || !nextCoef) return false;
                    dst[i] = (uint8_t)nextCoef;
                }
            }
        }
    }
    return !reader->invalid;
}

static bool skip_hevc_sub_layer_hrd(struct rbsp *reader, unsigned cpbCntMinus1, bool subPicHrd) {
    for (unsigned i = 0; i <= cpbCntMinus1 && !reader->invalid; ++i) {
        read_ue(reader, UINT32_MAX - 1u); /* bit_rate_value_minus1[i] */
        read_ue(reader, UINT32_MAX - 1u); /* cpb_size_value_minus1[i] */
        if (subPicHrd) {
            read_ue(reader, UINT32_MAX - 1u); /* cpb_size_du_value_minus1[i] */
            read_ue(reader, UINT32_MAX - 1u); /* bit_rate_du_value_minus1[i] */
        }
        read_bits(reader, 1); /* cbr_flag[i] */
    }
    return !reader->invalid;
}

static bool skip_hevc_hrd(struct rbsp *reader, bool commonInfPresent, unsigned maxSubLayersMinus1) {
    bool nalHrd = false, vclHrd = false, subPicHrd = false;
    if (commonInfPresent) {
        nalHrd = read_bits(reader, 1) != 0;
        vclHrd = read_bits(reader, 1) != 0;
        if (nalHrd || vclHrd) {
            subPicHrd = read_bits(reader, 1) != 0;
            if (subPicHrd) {
                read_bits(reader, 8); /* tick_divisor_minus2 */
                read_bits(reader, 5); /* du_cpb_removal_delay_increment_length_minus1 */
                read_bits(reader, 1); /* sub_pic_cpb_params_in_pic_timing_sei_flag */
                read_bits(reader, 5); /* dpb_output_delay_du_length_minus1 */
            }
            read_bits(reader, 4); /* bit_rate_scale */
            read_bits(reader, 4); /* cpb_size_scale */
            if (subPicHrd) read_bits(reader, 4); /* cpb_size_du_scale */
            read_bits(reader, 5); /* initial_cpb_removal_delay_length_minus1 */
            read_bits(reader, 5); /* au_cpb_removal_delay_length_minus1 */
            read_bits(reader, 5); /* dpb_output_delay_length_minus1 */
        }
    }
    for (unsigned i = 0; i <= maxSubLayersMinus1 && !reader->invalid; ++i) {
        const bool fixedGeneral = read_bits(reader, 1) != 0;
        const bool fixedCvs = fixedGeneral ? true : (read_bits(reader, 1) != 0);
        bool lowDelay = false;
        unsigned cpbCntMinus1 = 0;
        if (fixedCvs) {
            read_ue(reader, 2047); /* elemental_duration_in_tc_minus1[i] */
        } else {
            lowDelay = read_bits(reader, 1) != 0;
        }
        if (!lowDelay) cpbCntMinus1 = read_ue(reader, STD_VIDEO_H265_CPB_CNT_LIST_SIZE - 1u);
        if (nalHrd && !skip_hevc_sub_layer_hrd(reader, cpbCntMinus1, subPicHrd)) return false;
        if (vclHrd && !skip_hevc_sub_layer_hrd(reader, cpbCntMinus1, subPicHrd)) return false;
    }
    return !reader->invalid;
}

const StdVideoH265VideoParameterSet *garnet_vt_h265_find_vps(
    const struct garnet_vt_h265_parameters *parameters, uint8_t vpsId) {
    const uint32_t count = parameters->vpsCount ? parameters->vpsCount : 1u;
    for (uint32_t i = 0; i < count && i < GARNET_VT_H265_MAX_VPS; ++i)
        if (parameters->vpsList[i].vps_video_parameter_set_id == vpsId)
            return &parameters->vpsList[i];
    return NULL;
}

const StdVideoH265SequenceParameterSet *garnet_vt_h265_find_sps(
    const struct garnet_vt_h265_parameters *parameters, uint8_t spsId) {
    const uint32_t count = parameters->spsCount ? parameters->spsCount : 1u;
    for (uint32_t i = 0; i < count && i < GARNET_VT_H265_MAX_SPS; ++i)
        if (parameters->spsList[i].sps_seq_parameter_set_id == spsId)
            return &parameters->spsList[i];
    return NULL;
}

const StdVideoH265PictureParameterSet *garnet_vt_h265_find_pps(
    const struct garnet_vt_h265_parameters *parameters, uint8_t ppsId) {
    const uint32_t count = parameters->ppsCount ? parameters->ppsCount : 1u;
    for (uint32_t i = 0; i < count && i < GARNET_VT_H265_MAX_PPS; ++i)
        if (parameters->ppsList[i].pps_pic_parameter_set_id == ppsId)
            return &parameters->ppsList[i];
    return NULL;
}

static bool hevc_vps(struct rbsp *reader, struct garnet_vt_h265_parameters *parameters, uint32_t slot) {
    StdVideoH265VideoParameterSet *vps = &parameters->vpsList[slot];
    vps->vps_video_parameter_set_id = read_bits(reader, 4);
    for (uint32_t prev = 0; prev < slot; ++prev)
        if (parameters->vpsList[prev].vps_video_parameter_set_id == vps->vps_video_parameter_set_id) return false;
    read_bits(reader, 2);
    if (read_bits(reader, 6)) return false;
    const unsigned layers = read_bits(reader, 3);
    vps->vps_max_sub_layers_minus1 = layers;
    vps->flags.vps_temporal_id_nesting_flag = read_bits(reader, 1);
    if (layers >= STD_VIDEO_H265_SUBLAYERS_LIST_SIZE || read_bits(reader, 16) != UINT16_MAX ||
        !hevc_profile(reader, &parameters->vpsProfiles[slot], layers)) return false;
    vps->pProfileTierLevel = &parameters->vpsProfiles[slot];
    vps->pDecPicBufMgr = &parameters->vpsBufferings[slot];
    vps->flags.vps_sub_layer_ordering_info_present_flag = read_bits(reader, 1);
    hevc_ordering(reader, &parameters->vpsBufferings[slot], layers, vps->flags.vps_sub_layer_ordering_info_present_flag);
    if (read_bits(reader, 6) || read_ue(reader, 0)) return false;
    if ((vps->flags.vps_timing_info_present_flag = read_bits(reader, 1))) {
        vps->vps_num_units_in_tick = read_bits(reader, 32);
        vps->vps_time_scale = read_bits(reader, 32);
        if (!vps->vps_num_units_in_tick || !vps->vps_time_scale) return false;
        if ((vps->flags.vps_poc_proportional_to_timing_flag = read_bits(reader, 1)))
            vps->vps_num_ticks_poc_diff_one_minus1 = read_ue(reader, UINT32_MAX - 1);
        const uint32_t numHrd = read_ue(reader, 1);
        for (uint32_t i = 0; i < numHrd; ++i) {
            if (read_ue(reader, 0)) return false;
            const bool cprms = i ? (read_bits(reader, 1) != 0) : true;
            if (!skip_hevc_hrd(reader, cprms, layers)) return false;
        }
    }
    return !read_bits(reader, 1) && rbsp_finished(*reader);
}

static bool hevc_vui(struct rbsp *reader, struct garnet_vt_h265_parameters *parameters, unsigned maxSubLayersMinus1) {
    if (read_bits(reader, 1) && read_bits(reader, 8) == 255) read_bits(reader, 32);
    if (read_bits(reader, 1)) read_bits(reader, 1);
    if (read_bits(reader, 1)) {
        read_bits(reader, 3);
        parameters->fullRange = read_bits(reader, 1);
        if (read_bits(reader, 1)) {
            parameters->colorDescriptionPresent = true;
            parameters->colourPrimaries = (uint8_t)read_bits(reader, 8);
            parameters->transferCharacteristics = (uint8_t)read_bits(reader, 8);
            parameters->matrixCoeffs = (uint8_t)read_bits(reader, 8);
        }
    }
    if (read_bits(reader, 1)) {
        read_ue(reader, 5);
        read_ue(reader, 5);
    }
    read_bits(reader, 1);
    if (read_bits(reader, 1)) return false;
    read_bits(reader, 1);
    if (read_bits(reader, 1)) for (unsigned side = 0; side < 4; ++side) read_ue(reader, UINT16_MAX);
    if (read_bits(reader, 1)) {
        const uint32_t numUnits = read_bits(reader, 32);
        const uint32_t timeScale = read_bits(reader, 32);
        if (!numUnits || !timeScale) return false;
        parameters->vuiNumUnitsInTick = numUnits;
        parameters->vuiTimeScale = timeScale;
        if (read_bits(reader, 1)) read_ue(reader, UINT32_MAX - 1);
        if (read_bits(reader, 1) && !skip_hevc_hrd(reader, true, maxSubLayersMinus1)) return false;
    }
    if (read_bits(reader, 1)) {
        read_bits(reader, 3);
        read_ue(reader, 4095);
        for (unsigned field = 0; field < 4; ++field) read_ue(reader, 16);
    }
    return !reader->invalid;
}

static bool hevc_predicted_rps(struct rbsp *reader, StdVideoH265ShortTermRefPicSet *set,
                               const StdVideoH265ShortTermRefPicSet *reference) {
    set->flags.delta_rps_sign = read_bits(reader, 1);
    set->abs_delta_rps_minus1 = read_ue(reader, INT16_MAX);
    const int32_t shift = (set->flags.delta_rps_sign ? -1 : 1) * (set->abs_delta_rps_minus1 + 1);
    const unsigned negatives = reference->num_negative_pics;
    const unsigned references = negatives + reference->num_positive_pics;
    struct { int32_t delta; bool used; } selected[15];
    unsigned count = 0;
    int32_t delta = shift;
    for (unsigned index = 0; index <= references; ++index) {
        if (index == negatives || index == references) delta = shift;
        if (index < negatives) delta -= reference->delta_poc_s0_minus1[index] + 1;
        else if (index < references) delta += reference->delta_poc_s1_minus1[index - negatives] + 1;
        const bool used = read_bits(reader, 1);
        const bool keep = used || read_bits(reader, 1);
        set->used_by_curr_pic_flag |= (unsigned)used << index;
        set->use_delta_flag |= (unsigned)keep << index;
        if (!keep || !delta) continue;
        if (count == sizeof(selected) / sizeof(selected[0])) return false;
        unsigned position = count++;
        while (position && selected[position - 1].delta > delta) {
            selected[position] = selected[position - 1];
            --position;
        }
        selected[position].delta = delta;
        selected[position].used = used;
        if (delta < 0) ++set->num_negative_pics;
        else ++set->num_positive_pics;
    }

    int32_t previous = 0;
    for (unsigned index = 0; index < set->num_negative_pics; ++index) {
        const unsigned position = set->num_negative_pics - 1 - index;
        const int32_t distance = previous - selected[position].delta - 1;
        if (distance < 0 || distance > UINT16_MAX) return false;
        set->delta_poc_s0_minus1[index] = (uint16_t)distance;
        set->used_by_curr_pic_s0_flag |= (unsigned)selected[position].used << index;
        previous = selected[position].delta;
    }
    previous = 0;
    for (unsigned index = 0; index < set->num_positive_pics; ++index) {
        const unsigned position = set->num_negative_pics + index;
        const int32_t distance = selected[position].delta - previous - 1;
        if (distance < 0 || distance > UINT16_MAX) return false;
        set->delta_poc_s1_minus1[index] = (uint16_t)distance;
        set->used_by_curr_pic_s1_flag |= (unsigned)selected[position].used << index;
        previous = selected[position].delta;
    }
    return !reader->invalid;
}

static bool hevc_st_rps(struct rbsp *reader, StdVideoH265ShortTermRefPicSet *set,
                        const StdVideoH265ShortTermRefPicSet *spsSets, unsigned index, uint8_t *predictionSize) {
    if ((set->flags.inter_ref_pic_set_prediction_flag = index && read_bits(reader, 1))) {
        if (predictionSize) set->delta_idx_minus1 = read_ue(reader, index - 1);
        const StdVideoH265ShortTermRefPicSet *reference = &spsSets[index - 1 - set->delta_idx_minus1];
        if (predictionSize) *predictionSize = reference->num_negative_pics + reference->num_positive_pics;
        return hevc_predicted_rps(reader, set, reference);
    }
    set->num_negative_pics = read_ue(reader, 15);
    set->num_positive_pics = read_ue(reader, 15 - set->num_negative_pics);
    for (unsigned ref = 0; ref < set->num_negative_pics; ++ref) {
        set->delta_poc_s0_minus1[ref] = read_ue(reader, INT16_MAX);
        set->used_by_curr_pic_s0_flag |= read_bits(reader, 1) << ref;
    }
    for (unsigned ref = 0; ref < set->num_positive_pics; ++ref) {
        set->delta_poc_s1_minus1[ref] = read_ue(reader, INT16_MAX);
        set->used_by_curr_pic_s1_flag |= read_bits(reader, 1) << ref;
    }
    return !reader->invalid;
}

static bool hevc_sps(struct rbsp *reader, struct garnet_vt_h265_parameters *parameters, uint32_t slot) {
    StdVideoH265SequenceParameterSet *sps = &parameters->spsList[slot];
    sps->sps_video_parameter_set_id = read_bits(reader, 4);
    const StdVideoH265VideoParameterSet *vps = garnet_vt_h265_find_vps(parameters, sps->sps_video_parameter_set_id);
    const unsigned layers = read_bits(reader, 3);
    sps->sps_max_sub_layers_minus1 = layers;
    sps->flags.sps_temporal_id_nesting_flag = read_bits(reader, 1);
    if (!vps || layers > vps->vps_max_sub_layers_minus1 ||
        !hevc_profile(reader, &parameters->spsProfiles[slot], layers)) return false;
    sps->pProfileTierLevel = &parameters->spsProfiles[slot];
    sps->sps_seq_parameter_set_id = read_ue(reader, 15);
    for (uint32_t prev = 0; prev < slot; ++prev)
        if (parameters->spsList[prev].sps_seq_parameter_set_id == sps->sps_seq_parameter_set_id) return false;
    sps->chroma_format_idc = read_ue(reader, 3);
    if (sps->chroma_format_idc != STD_VIDEO_H265_CHROMA_FORMAT_IDC_420) return false;
    sps->pic_width_in_luma_samples = read_ue(reader, 8192);
    sps->pic_height_in_luma_samples = read_ue(reader, 4352);
    if (sps->pic_width_in_luma_samples < 64 || sps->pic_height_in_luma_samples < 64 ||
        ((sps->pic_width_in_luma_samples | sps->pic_height_in_luma_samples) & 1u)) return false;
    if ((sps->flags.conformance_window_flag = read_bits(reader, 1))) {
        sps->conf_win_left_offset = read_ue(reader, sps->pic_width_in_luma_samples / 2 - 1);
        sps->conf_win_right_offset = read_ue(reader, sps->pic_width_in_luma_samples / 2 - 1 - sps->conf_win_left_offset);
        sps->conf_win_top_offset = read_ue(reader, sps->pic_height_in_luma_samples / 2 - 1);
        sps->conf_win_bottom_offset = read_ue(reader, sps->pic_height_in_luma_samples / 2 - 1 - sps->conf_win_top_offset);
    }
    sps->bit_depth_luma_minus8 = read_ue(reader, 2);
    sps->bit_depth_chroma_minus8 = read_ue(reader, 2);
    if (sps->bit_depth_luma_minus8 != sps->bit_depth_chroma_minus8 ||
        (sps->bit_depth_luma_minus8 != 0 && (sps->bit_depth_luma_minus8 != 2 ||
         parameters->spsProfiles[slot].general_profile_idc != STD_VIDEO_H265_PROFILE_IDC_MAIN_10))) return false;
    if (slot && (sps->bit_depth_luma_minus8 != parameters->spsList[0].bit_depth_luma_minus8 ||
                 parameters->spsProfiles[slot].general_profile_idc != parameters->spsProfiles[0].general_profile_idc))
        return false;
    sps->log2_max_pic_order_cnt_lsb_minus4 = read_ue(reader, 12);
    sps->flags.sps_sub_layer_ordering_info_present_flag = read_bits(reader, 1);
    sps->pDecPicBufMgr = &parameters->spsBufferings[slot];
    hevc_ordering(reader, &parameters->spsBufferings[slot], layers, sps->flags.sps_sub_layer_ordering_info_present_flag);
    sps->log2_min_luma_coding_block_size_minus3 = read_ue(reader, 3);
    sps->log2_diff_max_min_luma_coding_block_size = read_ue(reader, 3 - sps->log2_min_luma_coding_block_size_minus3);
    sps->log2_min_luma_transform_block_size_minus2 = read_ue(reader, 3);
    sps->log2_diff_max_min_luma_transform_block_size = read_ue(reader, 3 - sps->log2_min_luma_transform_block_size_minus2);
    sps->max_transform_hierarchy_depth_inter = read_ue(reader, 4);
    sps->max_transform_hierarchy_depth_intra = read_ue(reader, 4);
    sps->flags.scaling_list_enabled_flag = read_bits(reader, 1);
    if (sps->flags.scaling_list_enabled_flag) {
        sps->flags.sps_scaling_list_data_present_flag = read_bits(reader, 1);
        if (sps->flags.sps_scaling_list_data_present_flag) {
            if (parameters->scalingListCount >= GARNET_VT_H265_MAX_SCALING) return false;
            StdVideoH265ScalingLists *sl = &parameters->scalingLists[parameters->scalingListCount++];
            if (!hevc_scaling_list_data(reader, sl)) return false;
            sps->pScalingLists = sl;
        }
    }
    sps->flags.amp_enabled_flag = read_bits(reader, 1);
    sps->flags.sample_adaptive_offset_enabled_flag = read_bits(reader, 1);
    sps->flags.pcm_enabled_flag = read_bits(reader, 1);
    if (sps->flags.pcm_enabled_flag) {
        sps->pcm_sample_bit_depth_luma_minus1 = read_bits(reader, 4);
        sps->pcm_sample_bit_depth_chroma_minus1 = read_bits(reader, 4);
        sps->log2_min_pcm_luma_coding_block_size_minus3 = read_ue(reader, 2);
        sps->log2_diff_max_min_pcm_luma_coding_block_size = read_ue(reader, 2);
        sps->flags.pcm_loop_filter_disabled_flag = read_bits(reader, 1);
        if (sps->pcm_sample_bit_depth_luma_minus1 >= 8u + sps->bit_depth_luma_minus8 ||
            sps->pcm_sample_bit_depth_chroma_minus1 >= 8u + sps->bit_depth_chroma_minus8) return false;
    }
    sps->num_short_term_ref_pic_sets = read_ue(reader, STD_VIDEO_H265_MAX_SHORT_TERM_REF_PIC_SETS);
    if (sps->num_short_term_ref_pic_sets > GARNET_VT_H265_MAX_SHORT_TERM_POOL - parameters->shortTermCount)
        return false;
    StdVideoH265ShortTermRefPicSet *stBase = &parameters->shortTermPool[parameters->shortTermCount];
    for (unsigned index = 0; index < sps->num_short_term_ref_pic_sets; ++index) {
        if (!hevc_st_rps(reader, &stBase[index], stBase, index, NULL)) return false;
    }
    if (sps->num_short_term_ref_pic_sets) {
        sps->pShortTermRefPicSet = stBase;
        parameters->shortTermCount += sps->num_short_term_ref_pic_sets;
    }
    sps->flags.long_term_ref_pics_present_flag = read_bits(reader, 1);
    if (sps->flags.long_term_ref_pics_present_flag) {
        sps->num_long_term_ref_pics_sps = read_ue(reader, STD_VIDEO_H265_MAX_LONG_TERM_REF_PICS_SPS);
        StdVideoH265LongTermRefPicsSps *ltr = &parameters->longTerm[slot];
        *ltr = (StdVideoH265LongTermRefPicsSps){0};
        const unsigned pocBits = sps->log2_max_pic_order_cnt_lsb_minus4 + 4u;
        for (unsigned i = 0; i < sps->num_long_term_ref_pics_sps; ++i) {
            ltr->lt_ref_pic_poc_lsb_sps[i] = read_bits(reader, pocBits);
            if (read_bits(reader, 1)) ltr->used_by_curr_pic_lt_sps_flag |= 1u << i;
        }
        sps->pLongTermRefPicsSps = ltr;
    }
    sps->flags.sps_temporal_mvp_enabled_flag = read_bits(reader, 1);
    sps->flags.strong_intra_smoothing_enabled_flag = read_bits(reader, 1);
    if ((sps->flags.vui_parameters_present_flag = read_bits(reader, 1)) && !hevc_vui(reader, parameters, layers)) return false;
    sps->flags.vui_parameters_present_flag = 0;
    return !read_bits(reader, 1) && rbsp_finished(*reader);
}

static bool hevc_pps(struct rbsp *reader, struct garnet_vt_h265_parameters *parameters, uint32_t slot) {
    StdVideoH265PictureParameterSet *pps = &parameters->ppsList[slot];
    pps->pps_pic_parameter_set_id = read_ue(reader, 63);
    for (uint32_t prev = 0; prev < slot; ++prev)
        if (parameters->ppsList[prev].pps_pic_parameter_set_id == pps->pps_pic_parameter_set_id) return false;
    pps->pps_seq_parameter_set_id = read_ue(reader, 15);
    const StdVideoH265SequenceParameterSet *sps = garnet_vt_h265_find_sps(parameters, pps->pps_seq_parameter_set_id);
    if (!sps) return false;
    pps->sps_video_parameter_set_id = sps->sps_video_parameter_set_id;
    pps->flags.dependent_slice_segments_enabled_flag = read_bits(reader, 1);
    pps->flags.output_flag_present_flag = read_bits(reader, 1);
    pps->num_extra_slice_header_bits = read_bits(reader, 3);
    pps->flags.sign_data_hiding_enabled_flag = read_bits(reader, 1);
    pps->flags.cabac_init_present_flag = read_bits(reader, 1);
    pps->num_ref_idx_l0_default_active_minus1 = read_ue(reader, 14);
    pps->num_ref_idx_l1_default_active_minus1 = read_ue(reader, 14);
    pps->init_qp_minus26 = read_se(reader, -26 - 6 * sps->bit_depth_luma_minus8, 25);
    pps->flags.constrained_intra_pred_flag = read_bits(reader, 1);
    pps->flags.transform_skip_enabled_flag = read_bits(reader, 1);
    if ((pps->flags.cu_qp_delta_enabled_flag = read_bits(reader, 1)))
        pps->diff_cu_qp_delta_depth = read_ue(reader, sps->log2_diff_max_min_luma_coding_block_size);
    pps->pps_cb_qp_offset = read_se(reader, -12, 12);
    pps->pps_cr_qp_offset = read_se(reader, -12, 12);
    pps->flags.pps_slice_chroma_qp_offsets_present_flag = read_bits(reader, 1);
    pps->flags.weighted_pred_flag = read_bits(reader, 1);
    pps->flags.weighted_bipred_flag = read_bits(reader, 1);
    pps->flags.transquant_bypass_enabled_flag = read_bits(reader, 1);
    pps->flags.tiles_enabled_flag = read_bits(reader, 1);
    pps->flags.entropy_coding_sync_enabled_flag = read_bits(reader, 1);
    if (pps->flags.tiles_enabled_flag) {
        const uint32_t ctb = 8u << (sps->log2_min_luma_coding_block_size_minus3 + sps->log2_diff_max_min_luma_coding_block_size);
        uint32_t width = (sps->pic_width_in_luma_samples + ctb - 1) / ctb;
        uint32_t height = (sps->pic_height_in_luma_samples + ctb - 1) / ctb;
        pps->num_tile_columns_minus1 = read_ue(reader, STD_VIDEO_H265_CHROMA_QP_OFFSET_TILE_COLS_LIST_SIZE);
        pps->num_tile_rows_minus1 = read_ue(reader, STD_VIDEO_H265_CHROMA_QP_OFFSET_TILE_ROWS_LIST_SIZE);
        if (pps->num_tile_columns_minus1 >= width || pps->num_tile_rows_minus1 >= height) return false;
        if (!(pps->flags.uniform_spacing_flag = read_bits(reader, 1))) {
            for (unsigned col = 0; col < pps->num_tile_columns_minus1; ++col) {
                if (width < 2) return false;
                pps->column_width_minus1[col] = read_ue(reader, width - 2);
                width -= 1 + pps->column_width_minus1[col];
            }
            for (unsigned row = 0; row < pps->num_tile_rows_minus1; ++row) {
                if (height < 2) return false;
                pps->row_height_minus1[row] = read_ue(reader, height - 2);
                height -= 1 + pps->row_height_minus1[row];
            }
        }
        pps->flags.loop_filter_across_tiles_enabled_flag = read_bits(reader, 1);
    }
    pps->flags.pps_loop_filter_across_slices_enabled_flag = read_bits(reader, 1);
    if ((pps->flags.deblocking_filter_control_present_flag = read_bits(reader, 1))) {
        pps->flags.deblocking_filter_override_enabled_flag = read_bits(reader, 1);
        if (!(pps->flags.pps_deblocking_filter_disabled_flag = read_bits(reader, 1))) {
            pps->pps_beta_offset_div2 = read_se(reader, -6, 6);
            pps->pps_tc_offset_div2 = read_se(reader, -6, 6);
        }
    }
    pps->flags.pps_scaling_list_data_present_flag = read_bits(reader, 1);
    if (pps->flags.pps_scaling_list_data_present_flag) {
        if (!sps->flags.scaling_list_enabled_flag || parameters->scalingListCount >= GARNET_VT_H265_MAX_SCALING)
            return false;
        StdVideoH265ScalingLists *sl = &parameters->scalingLists[parameters->scalingListCount++];
        if (!hevc_scaling_list_data(reader, sl)) return false;
        pps->pScalingLists = sl;
    }
    pps->flags.lists_modification_present_flag = read_bits(reader, 1);
    pps->log2_parallel_merge_level_minus2 = read_ue(reader, 4);
    pps->flags.slice_segment_header_extension_present_flag = read_bits(reader, 1);
    return !read_bits(reader, 1) && rbsp_finished(*reader);
}

VkResult garnet_vt_h265_parameters_init_many(struct garnet_vt_h265_parameters *parameters,
                                             const uint8_t *const *vpsNals, const size_t *vpsSizes, size_t vpsCount,
                                             const uint8_t *const *spsNals, const size_t *spsSizes, size_t spsCount,
                                             const uint8_t *const *ppsNals, const size_t *ppsSizes, size_t ppsCount) {
    *parameters = (struct garnet_vt_h265_parameters){0};
    if (!vpsNals || !vpsSizes || !spsNals || !spsSizes || !ppsNals || !ppsSizes ||
        !vpsCount || !spsCount || !ppsCount ||
        vpsCount > GARNET_VT_H265_MAX_VPS || spsCount > GARNET_VT_H265_MAX_SPS || ppsCount > GARNET_VT_H265_MAX_PPS)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    for (size_t i = 0; i < vpsCount; ++i) {
        if (!vpsNals[i] || vpsSizes[i] < 3 || vpsSizes[i] > UINT16_MAX ||
            vpsNals[i][0] != (32u << 1) || vpsNals[i][1] != 1)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        struct rbsp reader = { .next = vpsNals[i] + 2, .remaining = vpsSizes[i] - 2 };
        if (!hevc_vps(&reader, parameters, (uint32_t)i)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        parameters->vpsCount = (uint32_t)(i + 1u);
    }
    for (size_t i = 0; i < spsCount; ++i) {
        if (!spsNals[i] || spsSizes[i] < 3 || spsSizes[i] > UINT16_MAX ||
            spsNals[i][0] != (33u << 1) || spsNals[i][1] != 1)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        struct rbsp reader = { .next = spsNals[i] + 2, .remaining = spsSizes[i] - 2 };
        if (!hevc_sps(&reader, parameters, (uint32_t)i)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        parameters->spsCount = (uint32_t)(i + 1u);
    }
    for (size_t i = 0; i < ppsCount; ++i) {
        if (!ppsNals[i] || ppsSizes[i] < 3 || ppsSizes[i] > UINT16_MAX ||
            ppsNals[i][0] != (34u << 1) || ppsNals[i][1] != 1)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        struct rbsp reader = { .next = ppsNals[i] + 2, .remaining = ppsSizes[i] - 2 };
        if (!hevc_pps(&reader, parameters, (uint32_t)i)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        parameters->ppsCount = (uint32_t)(i + 1u);
    }
    parameters->add = (VkVideoDecodeH265SessionParametersAddInfoKHR){
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_ADD_INFO_KHR,
        .stdVPSCount = parameters->vpsCount, .pStdVPSs = parameters->vpsList,
        .stdSPSCount = parameters->spsCount, .pStdSPSs = parameters->spsList,
        .stdPPSCount = parameters->ppsCount, .pStdPPSs = parameters->ppsList };
    parameters->info = (VkVideoDecodeH265SessionParametersCreateInfoKHR){
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR,
        .maxStdVPSCount = parameters->vpsCount, .maxStdSPSCount = parameters->spsCount,
        .maxStdPPSCount = parameters->ppsCount, .pParametersAddInfo = &parameters->add };
    return VK_SUCCESS;
}

VkResult garnet_vt_h265_parameters_init(struct garnet_vt_h265_parameters *parameters, const uint8_t *const nals[3],
                                       const size_t bytes[3]) {
    return garnet_vt_h265_parameters_init_many(parameters, &nals[0], &bytes[0], 1,
                                               &nals[1], &bytes[1], 1, &nals[2], &bytes[2], 1);
}

VkResult garnet_vt_h265_decode_session(const struct garnet_video_device *device,
                                      const struct garnet_vt_h265_parameters *parameters, struct garnet_vt_session *session) {
    const uint32_t spsCount = parameters->spsCount ? parameters->spsCount : 1u;
    if (spsCount > GARNET_VT_H265_MAX_SPS) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const StdVideoH265SequenceParameterSet *firstSps = &parameters->spsList[0];
    const uint32_t depth = 8u + firstSps->bit_depth_luma_minus8;
    struct garnet_vt_profile profile;
    VkResult result = garnet_vt_init_profile(&profile, 'hvc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR, VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR,
        depth, STD_VIDEO_H264_PROFILE_IDC_INVALID, false);
    if (result != VK_SUCCESS) return result;
    const StdVideoH265ProfileIdc spsProfile = parameters->spsProfiles[0].general_profile_idc;
    /* ITU-T H.265 Main Still Picture (3) is a strict 8-bit 4:2:0 subset of Main (1). */
    const StdVideoH265ProfileIdc sessionProfile =
        (spsProfile == STD_VIDEO_H265_PROFILE_IDC_MAIN_STILL_PICTURE)
            ? STD_VIDEO_H265_PROFILE_IDC_MAIN
            : spsProfile;
    if (sessionProfile != profile.codec.decodeH265.stdProfileIdc)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    uint32_t maxWidth = 0, maxHeight = 0, maxRefs = 1;
    for (uint32_t i = 0; i < spsCount; ++i) {
        const StdVideoH265SequenceParameterSet *sps = &parameters->spsList[i];
        if (sps->pic_width_in_luma_samples > maxWidth) maxWidth = sps->pic_width_in_luma_samples;
        if (sps->pic_height_in_luma_samples > maxHeight) maxHeight = sps->pic_height_in_luma_samples;
        const StdVideoH265DecPicBufMgr *mgr = sps->pDecPicBufMgr ? sps->pDecPicBufMgr : &parameters->spsBufferings[i];
        const uint32_t refs = mgr->max_dec_pic_buffering_minus1[sps->sps_max_sub_layers_minus1];
        if (refs > maxRefs) maxRefs = refs;
    }
    const VkFormat pixel = depth == 10 ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 : VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    const VkVideoSessionCreateInfoKHR info = { .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR,
        .queueFamilyIndex = device->videoFamily, .pVideoProfile = &profile.info,
        .maxCodedExtent = {maxWidth, maxHeight},
        .pictureFormat = pixel, .referencePictureFormat = pixel,
        .maxDpbSlots = maxRefs + 1, .maxActiveReferencePictures = maxRefs };
    result = garnet_vt_create_session(device, &info, &parameters->info, session);
    if (result == VK_SUCCESS) {
        session->bitDepth = depth;
        session->fullRange = parameters->fullRange;
    }
    return result;
}

void garnet_vt_h265_copy_parameters(struct garnet_vt_h265_parameters *dst,
                                    const struct garnet_vt_h265_parameters *src) {
    if (!dst || !src) return;
    if (dst != src) *dst = *src;
    for (uint32_t i = 0; i < dst->vpsCount && i < GARNET_VT_H265_MAX_VPS; ++i) {
        dst->vpsList[i].pDecPicBufMgr = &dst->vpsBufferings[i];
        dst->vpsList[i].pProfileTierLevel = &dst->vpsProfiles[i];
    }
    for (uint32_t i = 0; i < dst->spsCount && i < GARNET_VT_H265_MAX_SPS; ++i) {
        dst->spsList[i].pProfileTierLevel = &dst->spsProfiles[i];
        dst->spsList[i].pDecPicBufMgr = &dst->spsBufferings[i];
        if (src->spsList[i].pShortTermRefPicSet) {
            const ptrdiff_t off = src->spsList[i].pShortTermRefPicSet - src->shortTermPool;
            dst->spsList[i].pShortTermRefPicSet =
                (off >= 0 && (size_t)off < GARNET_VT_H265_MAX_SHORT_TERM_POOL)
                    ? &dst->shortTermPool[off]
                    : NULL;
        }
        if (src->spsList[i].pLongTermRefPicsSps) {
            dst->spsList[i].pLongTermRefPicsSps = &dst->longTerm[i];
        }
        if (src->spsList[i].pScalingLists) {
            const ptrdiff_t off = src->spsList[i].pScalingLists - src->scalingLists;
            dst->spsList[i].pScalingLists =
                (off >= 0 && (size_t)off < GARNET_VT_H265_MAX_SCALING)
                    ? &dst->scalingLists[off]
                    : NULL;
        }
    }
    for (uint32_t i = 0; i < dst->ppsCount && i < GARNET_VT_H265_MAX_PPS; ++i) {
        if (src->ppsList[i].pScalingLists) {
            const ptrdiff_t off = src->ppsList[i].pScalingLists - src->scalingLists;
            dst->ppsList[i].pScalingLists =
                (off >= 0 && (size_t)off < GARNET_VT_H265_MAX_SCALING)
                    ? &dst->scalingLists[off]
                    : NULL;
        }
    }
    dst->add.pStdVPSs = dst->vpsList;
    dst->add.pStdSPSs = dst->spsList;
    dst->add.pStdPPSs = dst->ppsList;
    dst->info.pParametersAddInfo = &dst->add;
}

VkExtent2D garnet_vt_h265_sps_coded_extent(const StdVideoH265SequenceParameterSet *sps) {
    if (!sps) return (VkExtent2D){0, 0};
    return (VkExtent2D){ sps->pic_width_in_luma_samples, sps->pic_height_in_luma_samples };
}

VkExtent2D garnet_vt_h265_sps_visible_extent(const StdVideoH265SequenceParameterSet *sps) {
    if (!sps) return (VkExtent2D){0, 0};
    const uint32_t cw = sps->pic_width_in_luma_samples;
    const uint32_t ch = sps->pic_height_in_luma_samples;
    const uint32_t cropX = 2u * (sps->conf_win_left_offset + sps->conf_win_right_offset);
    const uint32_t cropY = 2u * (sps->conf_win_top_offset + sps->conf_win_bottom_offset);
    if (cropX >= cw || cropY >= ch) return (VkExtent2D){0, 0};
    return (VkExtent2D){ cw - cropX, ch - cropY };
}

bool garnet_vt_h265_needs_session_resize(VkExtent2D currentCoded, uint32_t currentBitDepth,
                                         const struct garnet_vt_h265_parameters *nextParams,
                                         VkExtent2D *outCoded, VkExtent2D *outVisible,
                                         uint32_t *outLayers) {
    if (!nextParams || nextParams->spsCount == 0u || nextParams->spsCount > GARNET_VT_H265_MAX_SPS)
        return false;
    const StdVideoH265SequenceParameterSet *first = &nextParams->spsList[0];
    const uint32_t nextDepth = 8u + first->bit_depth_luma_minus8;
    if (currentBitDepth && nextDepth != currentBitDepth) return false;
    VkExtent2D maxCoded = {0, 0};
    uint32_t layers = 2u;
    for (uint32_t i = 0; i < nextParams->spsCount; ++i) {
        const StdVideoH265SequenceParameterSet *sps = &nextParams->spsList[i];
        if (!sps->pic_width_in_luma_samples || !sps->pic_height_in_luma_samples) return false;
        if (sps->pic_width_in_luma_samples > maxCoded.width) maxCoded.width = sps->pic_width_in_luma_samples;
        if (sps->pic_height_in_luma_samples > maxCoded.height) maxCoded.height = sps->pic_height_in_luma_samples;
        const StdVideoH265DecPicBufMgr *mgr = sps->pDecPicBufMgr ? sps->pDecPicBufMgr : &nextParams->spsBufferings[i];
        const uint32_t dpbSlots = 1u + mgr->max_dec_pic_buffering_minus1[sps->sps_max_sub_layers_minus1];
        if (dpbSlots > layers) layers = dpbSlots;
    }
    if (layers > 17u) layers = 17u;
    const uint32_t longEdge = maxCoded.width >= maxCoded.height ? maxCoded.width : maxCoded.height;
    const uint32_t shortEdge = maxCoded.width >= maxCoded.height ? maxCoded.height : maxCoded.width;
    if (longEdge > 8192u || shortEdge > 4352u) return false;
    if (outCoded) *outCoded = maxCoded;
    if (outVisible) *outVisible = garnet_vt_h265_sps_visible_extent(first);
    if (outLayers) *outLayers = layers;
    return maxCoded.width != currentCoded.width || maxCoded.height != currentCoded.height;
}

VkResult garnet_vt_h265_resize_session(const struct garnet_video_device *device,
                                       const struct garnet_vt_profile *profile,
                                       const struct garnet_vt_h265_parameters *nextParams,
                                       VkFormat pixelFormat,
                                       struct garnet_vt_h265_parameters *parameters,
                                       struct garnet_vt_session *session,
                                       struct garnet_vt_dpb_image *dpb,
                                       struct garnet_vt_h265_dpb *hevcDpb,
                                       VkExtent2D *codedOut,
                                       bool *initializedDpb) {
    if (!device || !profile || !nextParams || !parameters || !session || !dpb || !hevcDpb || !codedOut)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    VkExtent2D nextCoded = {0, 0};
    VkExtent2D nextVisible = {0, 0};
    uint32_t layers = 2u;
    (void)garnet_vt_h265_needs_session_resize(*codedOut, session->bitDepth, nextParams,
                                              &nextCoded, &nextVisible, &layers);
    if (!nextCoded.width || !nextCoded.height || !nextVisible.width || !nextVisible.height)
        return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;

    struct garnet_vt_h265_parameters rebound;
    garnet_vt_h265_copy_parameters(&rebound, nextParams);

    struct garnet_vt_session nextSession = {0};
    VkResult result = garnet_vt_h265_decode_session(device, &rebound, &nextSession);
    if (result != VK_SUCCESS) return result;

    struct garnet_vt_dpb_image nextDpb = {0};
    result = garnet_vt_create_dpb(device, &profile->info, nextCoded, pixelFormat, layers, false, &nextDpb);
    if (result != VK_SUCCESS) {
        garnet_vt_destroy_session(device, &nextSession);
        return result;
    }

    garnet_vt_destroy_dpb(device, dpb);
    garnet_vt_destroy_session(device, session);
    *session = nextSession;
    *dpb = nextDpb;
    garnet_vt_h265_copy_parameters(parameters, &rebound);
    *hevcDpb = (struct garnet_vt_h265_dpb){0};
    *codedOut = nextCoded;
    if (initializedDpb) *initializedDpb = false;
    return VK_SUCCESS;
}

struct hevc_lt_ref {
    uint32_t pocLsb;
    uint32_t deltaPocMsbCycle;
    bool deltaPocMsbPresent;
    bool usedByCurr;
};

struct hevc_slice {
    StdVideoDecodeH265PictureInfo picture;
    StdVideoH265ShortTermRefPicSet inlineRefs;
    const StdVideoH265ShortTermRefPicSet *refs;
    struct hevc_lt_ref ltRefs[STD_VIDEO_H265_MAX_LONG_TERM_PICS];
    uint8_t ltCount;
    bool updatePoc, dependent, isBla, hidden;
    unsigned address;
};

static bool hevc_slice(struct hevc_slice *slice, const struct garnet_vt_h265_parameters *parameters,
                       const struct garnet_vt_h265_dpb *state, const uint8_t *data, size_t bytes) {
    if (bytes < 7 || data[0] || data[1] || data[2] || data[3] != 1 || (data[4] & 0x81u) || (data[5] & 0xf8u)) return false;
    const uint8_t type = data[4] >> 1, temporal = data[5] & 7u;
    if (!temporal || (type > 9 && (type < 16 || type > 21))) return false;
    struct rbsp reader = { .next = data + 6, .remaining = bytes - 6 };
    const bool first = read_bits(&reader, 1), irap = type >= 16 && type <= 21;
    const bool isBla = type >= 16 && type <= 18;
    if (irap) read_bits(&reader, 1);
    const uint32_t ppsId = read_ue(&reader, 63);
    if (reader.invalid) return false;
    const StdVideoH265PictureParameterSet *pps = garnet_vt_h265_find_pps(parameters, (uint8_t)ppsId);
    const StdVideoH265SequenceParameterSet *sps = pps ? garnet_vt_h265_find_sps(parameters, pps->pps_seq_parameter_set_id) : NULL;
    if (!pps || !sps || temporal > 1u + sps->sps_max_sub_layers_minus1) return false;
    if (!first) {
        const uint32_t block = 8u << (sps->log2_min_luma_coding_block_size_minus3 + sps->log2_diff_max_min_luma_coding_block_size);
        const uint32_t blocks = ((sps->pic_width_in_luma_samples + block - 1) / block) *
                                ((sps->pic_height_in_luma_samples + block - 1) / block);
        if (blocks <= 1) return false;
        slice->dependent = pps->flags.dependent_slice_segments_enabled_flag && read_bits(&reader, 1);
        slice->address = read_bits(&reader, 32u - __builtin_clz(blocks - 1));
        if (!slice->address || slice->address >= blocks) return false;
    }
    if (slice->dependent) return !reader.invalid;
    read_bits(&reader, pps->num_extra_slice_header_bits);
    const uint32_t sliceType = read_ue(&reader, 2);
    if (irap && sliceType != STD_VIDEO_H265_SLICE_TYPE_I) return false;
    slice->hidden = pps->flags.output_flag_present_flag && !read_bits(&reader, 1);
    StdVideoDecodeH265PictureInfo *picture = &slice->picture;
    picture->flags.IrapPicFlag = irap;
    picture->flags.IdrPicFlag = type == 19 || type == 20;
    picture->flags.IsReference = irap || (type & 1u);
    slice->isBla = isBla;
    picture->sps_video_parameter_set_id = sps->sps_video_parameter_set_id;
    picture->pps_seq_parameter_set_id = sps->sps_seq_parameter_set_id;
    picture->pps_pic_parameter_set_id = pps->pps_pic_parameter_set_id;
    slice->updatePoc = temporal == 1 && (type < 6 || irap) && picture->flags.IsReference;
    if (!picture->flags.IdrPicFlag) {
        const uint32_t width = sps->log2_max_pic_order_cnt_lsb_minus4 + 4u;
        const uint32_t limit = 1u << width;
        const uint32_t current = read_bits(&reader, width);
        const uint32_t previous = (uint32_t)state->previousPoc & (limit - 1);
        int64_t base = state->initialized ? (int64_t)state->previousPoc - previous : 0;
        if (state->initialized && current < previous && previous - current >= limit / 2) base += limit;
        if (state->initialized && current > previous && current - previous > limit / 2) base -= limit;
        if (base + current < INT32_MIN || base + current > INT32_MAX) return false;
        picture->PicOrderCntVal = (int32_t)(base + current);
        picture->flags.short_term_ref_pic_set_sps_flag = read_bits(&reader, 1);
        const uint32_t sets = sps->num_short_term_ref_pic_sets;
        const StdVideoH265ShortTermRefPicSet *spsShortTerm =
            sps->pShortTermRefPicSet ? sps->pShortTermRefPicSet : parameters->shortTerm;
        if (picture->flags.short_term_ref_pic_set_sps_flag) {
            if (!sets) return false;
            const uint32_t index = sets == 1 ? 0 : read_bits(&reader, 32u - __builtin_clz(sets - 1));
            if (index >= sets) return false;
            slice->refs = &spsShortTerm[index];
        } else {
            const size_t start = reader.consumed;
            if (!hevc_st_rps(&reader, &slice->inlineRefs, spsShortTerm, sets,
                             &picture->NumDeltaPocsOfRefRpsIdx)) return false;
            picture->NumBitsForSTRefPicSetInSlice = (uint16_t)(reader.consumed - start);
            slice->refs = &slice->inlineRefs;
        }
        bool hasUsedLt = false;
        if (sps->flags.long_term_ref_pics_present_flag) {
            const uint32_t spsLtCount = sps->num_long_term_ref_pics_sps;
            if (spsLtCount > STD_VIDEO_H265_MAX_LONG_TERM_REF_PICS_SPS ||
                (spsLtCount && !sps->pLongTermRefPicsSps)) return false;
            const uint32_t numLtSps = spsLtCount ? read_ue(&reader, STD_VIDEO_H265_MAX_LONG_TERM_PICS) : 0;
            if (numLtSps > spsLtCount) return false;
            const uint32_t numLtPics = read_ue(&reader, STD_VIDEO_H265_MAX_LONG_TERM_PICS - numLtSps);
            const uint32_t totalLt = numLtSps + numLtPics;
            if (reader.invalid || totalLt > STD_VIDEO_H265_MAX_LONG_TERM_PICS) return false;
            uint32_t prevCycle = 0;
            for (uint32_t i = 0; i < totalLt; ++i) {
                struct hevc_lt_ref *lt = &slice->ltRefs[i];
                if (i < numLtSps) {
                    const uint32_t idx = spsLtCount > 1 ? read_bits(&reader, 32u - (unsigned)__builtin_clz(spsLtCount - 1u)) : 0;
                    if (reader.invalid || idx >= spsLtCount) return false;
                    lt->pocLsb = sps->pLongTermRefPicsSps->lt_ref_pic_poc_lsb_sps[idx];
                    lt->usedByCurr = ((sps->pLongTermRefPicsSps->used_by_curr_pic_lt_sps_flag >> idx) & 1u) != 0;
                } else {
                    lt->pocLsb = read_bits(&reader, width);
                    lt->usedByCurr = read_bits(&reader, 1) != 0;
                }
                lt->deltaPocMsbPresent = read_bits(&reader, 1) != 0;
                const uint32_t baseCycle = (i == 0 || i == numLtSps) ? 0u : prevCycle;
                if (lt->deltaPocMsbPresent) {
                    const uint32_t maxCycle = (uint32_t)(INT32_MAX / limit);
                    const uint32_t delta = read_ue(&reader, maxCycle);
                    if (reader.invalid || delta > maxCycle - baseCycle) return false;
                    lt->deltaPocMsbCycle = baseCycle + delta;
                    prevCycle = lt->deltaPocMsbCycle;
                } else {
                    prevCycle = baseCycle;
                }
                hasUsedLt |= lt->usedByCurr;
            }
            slice->ltCount = (uint8_t)totalLt;
        }
        if (sliceType != STD_VIDEO_H265_SLICE_TYPE_I &&
            !(slice->refs->used_by_curr_pic_s0_flag | slice->refs->used_by_curr_pic_s1_flag) && !hasUsedLt) return false;
    }
    return !reader.invalid;
}

VkResult garnet_vt_record_h265(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                              const struct garnet_vt_h265_parameters *parameters, VkCommandBuffer commands,
                              const struct garnet_vt_bitstream *bitstream, size_t bytes, const uint32_t *offsets,
                              uint32_t count, const VkVideoPictureResourceInfoKHR *destination,
                              const VkVideoPictureResourceInfoKHR *slots, const struct garnet_vt_h265_dpb *state,
                              struct garnet_vt_h265_dpb *pending) {
    if (session->operation != VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    const VkDeviceSize alignment = session->bitstreamSizeAlignment;
    if (!alignment || !bytes || bytes > bitstream->bytes || !bitstream->mapping || !bitstream->buffer || !count || !offsets ||
        offsets[0] || !destination->imageViewBinding || state == pending) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const VkDeviceSize padding = (alignment - bytes % alignment) % alignment;
    if (padding > bitstream->bytes - bytes) return VK_INCOMPLETE;
    struct hevc_slice first = {0};
    unsigned address = 0;
    for (uint32_t index = 0; index < count; ++index) {
        const size_t start = offsets[index], end = index + 1 == count ? bytes : offsets[index + 1];
        if (start >= end || end > bytes) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        struct hevc_slice subsequent = {0};
        struct hevc_slice *slice = index ? &subsequent : &first;
        if (!hevc_slice(slice, parameters, state, (const uint8_t *)bitstream->mapping + start, end - start) ||
            (index ? slice->address <= address : slice->address != 0)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        if (index && !slice->dependent && (memcmp(&first.picture, &slice->picture, sizeof(first.picture)) ||
            first.ltCount != slice->ltCount ||
            (first.ltCount && memcmp(first.ltRefs, slice->ltRefs, first.ltCount * sizeof(first.ltRefs[0]))) ||
            (first.refs != slice->refs && (!first.refs || !slice->refs || memcmp(first.refs, slice->refs, sizeof(*first.refs))))))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        address = slice->address;
    }
    const StdVideoH265SequenceParameterSet *activeSps =
        garnet_vt_h265_find_sps(parameters, first.picture.pps_seq_parameter_set_id);
    if (!activeSps) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (!state->initialized && !first.picture.flags.IrapPicFlag) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const bool reset = !state->initialized || first.picture.flags.IdrPicFlag || first.isBla;
    const StdVideoH265DecPicBufMgr *activeBuffering =
        activeSps->pDecPicBufMgr ? activeSps->pDecPicBufMgr : &parameters->spsBuffering;
    uint32_t maxRefs = activeBuffering->max_dec_pic_buffering_minus1[activeSps->sps_max_sub_layers_minus1];
    if (!maxRefs) maxRefs = 1;
    const uint32_t available = reset ? 0 : state->active;
    if (available >> (maxRefs + 1)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    memset(first.picture.RefPicSetStCurrBefore, 255, sizeof(first.picture.RefPicSetStCurrBefore));
    memset(first.picture.RefPicSetStCurrAfter, 255, sizeof(first.picture.RefPicSetStCurrAfter));
    memset(first.picture.RefPicSetLtCurr, 255, sizeof(first.picture.RefPicSetLtCurr));
    uint32_t retained = 0, used = 0, ltMask = 0;
    if (first.refs) {
        for (size_t direction = 0; direction < 2; ++direction) {
            const uint8_t entries = direction ? first.refs->num_positive_pics : first.refs->num_negative_pics;
            const uint16_t *deltas = direction ? first.refs->delta_poc_s1_minus1 : first.refs->delta_poc_s0_minus1;
            const uint16_t usedByCurrent = direction ? first.refs->used_by_curr_pic_s1_flag : first.refs->used_by_curr_pic_s0_flag;
            uint8_t *current = direction ? first.picture.RefPicSetStCurrAfter : first.picture.RefPicSetStCurrBefore;
            unsigned currentCount = 0;
            int64_t poc = first.picture.PicOrderCntVal;
            for (uint32_t index = 0; index < entries; ++index) {
                const int32_t delta = deltas[index] + 1;
                poc += direction ? delta : -delta;
                uint32_t slot = 0;
                while (slot <= maxRefs && (!(available & (1u << slot)) || state->references[slot].PicOrderCntVal != poc)) ++slot;
                if (slot > maxRefs) {
                    if (usedByCurrent & (1u << index)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                    continue;
                }
                retained |= 1u << slot;
                if (usedByCurrent & (1u << index)) {
                    if (currentCount == STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                    current[currentCount++] = slot;
                    used |= 1u << slot;
                }
            }
        }
    }
    if (first.ltCount) {
        const uint32_t pocLimit = 1u << (activeSps->log2_max_pic_order_cnt_lsb_minus4 + 4u);
        const int64_t picPocMsb = (int64_t)first.picture.PicOrderCntVal -
                                  (int64_t)((uint32_t)first.picture.PicOrderCntVal & (pocLimit - 1u));
        unsigned ltCurrCount = 0;
        for (uint32_t i = 0; i < first.ltCount; ++i) {
            const struct hevc_lt_ref *lt = &first.ltRefs[i];
            int64_t targetPoc = 0;
            if (lt->deltaPocMsbPresent) {
                targetPoc = picPocMsb - (int64_t)lt->deltaPocMsbCycle * (int64_t)pocLimit + (int64_t)lt->pocLsb;
                if (targetPoc < INT32_MIN || targetPoc > INT32_MAX)
                    return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            }
            uint32_t ltSlot = 0;
            while (ltSlot <= maxRefs) {
                if (available & (1u << ltSlot)) {
                    const int32_t refPoc = state->references[ltSlot].PicOrderCntVal;
                    const bool match = lt->deltaPocMsbPresent
                        ? (refPoc == (int32_t)targetPoc)
                        : (((uint32_t)refPoc & (pocLimit - 1u)) == lt->pocLsb);
                    if (match) break;
                }
                ++ltSlot;
            }
            if (ltSlot > maxRefs) {
                if (lt->usedByCurr) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                continue;
            }
            if (retained & (1u << ltSlot)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            retained |= 1u << ltSlot;
            ltMask |= 1u << ltSlot;
            if (lt->usedByCurr) {
                if (ltCurrCount == STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE)
                    return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                first.picture.RefPicSetLtCurr[ltCurrCount++] = (uint8_t)ltSlot;
                used |= 1u << ltSlot;
            }
        }
    }
    if ((uint32_t)__builtin_popcount(retained) > maxRefs)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const uint32_t slot = (uint32_t)__builtin_ctz(~retained);
    if (!slots[slot].imageViewBinding) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    struct garnet_vt_h265_dpb next = *state;
    next.initialized = true;
    if (first.updatePoc || reset) next.previousPoc = first.picture.PicOrderCntVal;
    /* Keep a sub-layer non-reference picture too: a higher temporal sub-layer may refer to it. */
    next.active = retained | 1u << slot;
    next.references[slot] = (StdVideoDecodeH265ReferenceInfo){ .PicOrderCntVal = first.picture.PicOrderCntVal };

    StdVideoDecodeH265ReferenceInfo refInfos[16];
    VkVideoDecodeH265DpbSlotInfoKHR codecSlots[17];
    VkVideoReferenceSlotInfoKHR referenceSlots[17];
    uint32_t boundCount = 0;
    for (size_t includeUsed = 0; includeUsed < 2; ++includeUsed) {
        uint32_t selected = includeUsed ? retained & ~used : used;
        while (selected) {
            const uint32_t index = (uint32_t)__builtin_ctz(selected);
            selected &= selected - 1;
            if (!slots[index].imageViewBinding) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
            const bool isLt = (ltMask & (1u << index)) != 0;
            refInfos[boundCount] = (StdVideoDecodeH265ReferenceInfo){
                .flags = { .used_for_long_term_reference = isLt },
                .PicOrderCntVal = state->references[index].PicOrderCntVal,
            };
            next.references[index].flags.used_for_long_term_reference = isLt;
            codecSlots[boundCount] = (VkVideoDecodeH265DpbSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR,
                .pStdReferenceInfo = &refInfos[boundCount] };
            referenceSlots[boundCount] = (VkVideoReferenceSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
                .pNext = &codecSlots[boundCount], .slotIndex = (int32_t)index, .pPictureResource = &slots[index] };
            ++boundCount;
        }
    }
    codecSlots[boundCount] = (VkVideoDecodeH265DpbSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR,
        .pStdReferenceInfo = &next.references[slot] };
    const VkVideoReferenceSlotInfoKHR setup = { .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
        .pNext = &codecSlots[boundCount], .slotIndex = (int32_t)slot, .pPictureResource = &slots[slot] };
    referenceSlots[boundCount] = (VkVideoReferenceSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
        .slotIndex = -1, .pPictureResource = &slots[slot] };
    const VkVideoDecodeH265PictureInfoKHR codec = { .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR,
        .pStdPictureInfo = &first.picture, .sliceSegmentCount = count, .pSliceSegmentOffsets = offsets };
    const VkVideoBeginCodingInfoKHR begin = { .sType = VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR,
        .referenceSlotCount = boundCount + 1, .pReferenceSlots = referenceSlots };
    const VkVideoCodingControlInfoKHR control = { .sType = VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR, .flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR };
    const VkVideoDecodeInfoKHR decode = { .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR, .pNext = &codec,
        .srcBuffer = bitstream->buffer, .srcBufferRange = bytes + padding, .dstPictureResource = *destination,
        .pSetupReferenceSlot = &setup, .referenceSlotCount = boundCount,
        .pReferenceSlots = boundCount ? referenceSlots : NULL };
    memset((uint8_t *)bitstream->mapping + bytes, 0, padding);
    /* After a session reset the VCN firmware shows a BLA picture and all that follow it black. A CRA slice has the
     * same syntax, and the reset already did what BLA asks for. */
    if (first.isBla)
        for (uint32_t index = 0; index < count; ++index)
            ((uint8_t *)bitstream->mapping)[offsets[index] + 4u] = 21u << 1;
    next.hasLastSetupSlot = true;
    next.lastSetupSlot = (uint8_t)slot;
    next.lastHidden = first.hidden;
    const VkResult result = garnet_vt_record_picture(device, session, commands, &begin, reset ? &control : NULL, &decode, VK_NULL_HANDLE);
    if (result == VK_SUCCESS) *pending = next;
    return result;
}

void garnet_vt_h265_dpb_clear_slot(struct garnet_vt_h265_dpb *dpb, int32_t slot) {
    if (!dpb || slot < 0 || slot >= 16) return;
    dpb->active &= (uint16_t)~(1u << (unsigned)slot);
    dpb->references[slot] = (StdVideoDecodeH265ReferenceInfo){0};
    if (dpb->hasLastSetupSlot && dpb->lastSetupSlot == (uint8_t)slot)
        dpb->hasLastSetupSlot = false;
}

static void garnet_vt_h265_fill_default_scaling(StdVideoH265ScalingLists *sl) {
    memset(sl, 0, sizeof(*sl));
    memset(sl->ScalingList4x4, 16, sizeof(sl->ScalingList4x4));
    for (unsigned i = 0; i < 6u; ++i) {
        memcpy(sl->ScalingList8x8[i], i < 3u ? hevcDefaultIntra8x8 : hevcDefaultInter8x8, 64u);
        memcpy(sl->ScalingList16x16[i], i < 3u ? hevcDefaultIntra8x8 : hevcDefaultInter8x8, 64u);
        sl->ScalingListDCCoef16x16[i] = 16u;
    }
    memcpy(sl->ScalingList32x32[0], hevcDefaultIntra8x8, 64u);
    memcpy(sl->ScalingList32x32[1], hevcDefaultInter8x8, 64u);
    sl->ScalingListDCCoef32x32[0] = 16u;
    sl->ScalingListDCCoef32x32[1] = 16u;
}

VkResult garnet_vt_h265_plan_frame(const struct garnet_vt_h265_parameters *parameters,
                                   const uint8_t *bitstream, size_t bytes,
                                   const uint32_t *offsets, uint32_t count,
                                   const struct garnet_vt_h265_dpb *state,
                                   struct garnet_vt_h265_native_plan *plan) {
    if (!parameters || !bitstream || !bytes || !count || !offsets || offsets[0] || !state || !plan)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    memset(plan, 0, sizeof(*plan));
    struct hevc_slice first = {0};
    unsigned address = 0;
    for (uint32_t index = 0; index < count; ++index) {
        const size_t start = offsets[index], end = index + 1 == count ? bytes : offsets[index + 1];
        if (start >= end || end > bytes) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        struct hevc_slice subsequent = {0};
        struct hevc_slice *slice = index ? &subsequent : &first;
        if (!hevc_slice(slice, parameters, state, bitstream + start, end - start) ||
            (index ? slice->address <= address : slice->address != 0))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        if (index && !slice->dependent && (memcmp(&first.picture, &slice->picture, sizeof(first.picture)) ||
            first.ltCount != slice->ltCount ||
            (first.ltCount && memcmp(first.ltRefs, slice->ltRefs, first.ltCount * sizeof(first.ltRefs[0]))) ||
            (first.refs != slice->refs && (!first.refs || !slice->refs || memcmp(first.refs, slice->refs, sizeof(*first.refs))))))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        address = slice->address;
    }
    const StdVideoH265SequenceParameterSet *activeSps =
        garnet_vt_h265_find_sps(parameters, first.picture.pps_seq_parameter_set_id);
    const StdVideoH265PictureParameterSet *activePps =
        garnet_vt_h265_find_pps(parameters, first.picture.pps_pic_parameter_set_id);
    if (!activeSps || !activePps) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (!state->initialized && !first.picture.flags.IrapPicFlag)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const bool reset = !state->initialized || first.picture.flags.IdrPicFlag || first.isBla;
    const StdVideoH265DecPicBufMgr *activeBuffering =
        activeSps->pDecPicBufMgr ? activeSps->pDecPicBufMgr : &parameters->spsBuffering;
    const uint32_t spsMaxDecPicBufMinus1 = activeBuffering->max_dec_pic_buffering_minus1[activeSps->sps_max_sub_layers_minus1];
    uint32_t maxRefs = spsMaxDecPicBufMinus1;
    if (!maxRefs) maxRefs = 1u;
    if (maxRefs > 15u) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const uint32_t available = reset ? 0u : state->active;
    if (available >> (maxRefs + 1u)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    memset(first.picture.RefPicSetStCurrBefore, 255, sizeof(first.picture.RefPicSetStCurrBefore));
    memset(first.picture.RefPicSetStCurrAfter, 255, sizeof(first.picture.RefPicSetStCurrAfter));
    memset(first.picture.RefPicSetLtCurr, 255, sizeof(first.picture.RefPicSetLtCurr));
    uint32_t retained = 0, used = 0, ltMask = 0;
    if (first.refs) {
        for (size_t direction = 0; direction < 2; ++direction) {
            const uint8_t entries = direction ? first.refs->num_positive_pics : first.refs->num_negative_pics;
            const uint16_t *deltas = direction ? first.refs->delta_poc_s1_minus1 : first.refs->delta_poc_s0_minus1;
            const uint16_t usedByCurrent = direction ? first.refs->used_by_curr_pic_s1_flag : first.refs->used_by_curr_pic_s0_flag;
            uint8_t *current = direction ? first.picture.RefPicSetStCurrAfter : first.picture.RefPicSetStCurrBefore;
            unsigned currentCount = 0;
            int64_t poc = first.picture.PicOrderCntVal;
            for (uint32_t index = 0; index < entries; ++index) {
                const int32_t delta = deltas[index] + 1;
                poc += direction ? delta : -delta;
                uint32_t slot = 0;
                while (slot <= maxRefs && (!(available & (1u << slot)) || state->references[slot].PicOrderCntVal != poc)) ++slot;
                if (slot > maxRefs) {
                    if (usedByCurrent & (1u << index)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                    continue;
                }
                retained |= 1u << slot;
                if (usedByCurrent & (1u << index)) {
                    if (currentCount == STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE)
                        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                    current[currentCount++] = (uint8_t)slot;
                    used |= 1u << slot;
                }
            }
        }
    }
    if (first.ltCount) {
        const uint32_t pocLimit = 1u << (activeSps->log2_max_pic_order_cnt_lsb_minus4 + 4u);
        const int64_t picPocMsb = (int64_t)first.picture.PicOrderCntVal -
                                  (int64_t)((uint32_t)first.picture.PicOrderCntVal & (pocLimit - 1u));
        unsigned ltCurrCount = 0;
        for (uint32_t i = 0; i < first.ltCount; ++i) {
            const struct hevc_lt_ref *lt = &first.ltRefs[i];
            int64_t targetPoc = 0;
            if (lt->deltaPocMsbPresent) {
                targetPoc = picPocMsb - (int64_t)lt->deltaPocMsbCycle * (int64_t)pocLimit + (int64_t)lt->pocLsb;
                if (targetPoc < INT32_MIN || targetPoc > INT32_MAX)
                    return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            }
            uint32_t ltSlot = 0;
            while (ltSlot <= maxRefs) {
                if (available & (1u << ltSlot)) {
                    const int32_t refPoc = state->references[ltSlot].PicOrderCntVal;
                    const bool match = lt->deltaPocMsbPresent
                        ? (refPoc == (int32_t)targetPoc)
                        : (((uint32_t)refPoc & (pocLimit - 1u)) == lt->pocLsb);
                    if (match) break;
                }
                ++ltSlot;
            }
            if (ltSlot > maxRefs) {
                if (lt->usedByCurr) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                continue;
            }
            if (retained & (1u << ltSlot)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            retained |= 1u << ltSlot;
            ltMask |= 1u << ltSlot;
            if (lt->usedByCurr) {
                if (ltCurrCount == STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE)
                    return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                first.picture.RefPicSetLtCurr[ltCurrCount++] = (uint8_t)ltSlot;
                used |= 1u << ltSlot;
            }
        }
    }
    if ((uint32_t)__builtin_popcount(retained) > maxRefs)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const uint32_t slot = (uint32_t)__builtin_ctz(~retained);
    if (slot >= 16u) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    struct garnet_vt_h265_dpb next;
    if (reset) {
        memset(&next, 0, sizeof(next));
    } else {
        next = *state;
    }
    next.initialized = true;
    if (first.updatePoc || reset) next.previousPoc = first.picture.PicOrderCntVal;
    /* Keep a sub-layer non-reference picture too: a higher temporal sub-layer may refer to it. */
    next.active = (uint16_t)(retained | 1u << slot);
    next.references[slot] = (StdVideoDecodeH265ReferenceInfo){ .PicOrderCntVal = first.picture.PicOrderCntVal };
    for (uint32_t s = 0; s < 16u; ++s) {
        if (!(next.active & (1u << s)))
            next.references[s] = (StdVideoDecodeH265ReferenceInfo){0};
    }

    uint32_t boundCount = 0;
    for (size_t includeUsed = 0; includeUsed < 2; ++includeUsed) {
        uint32_t selected = includeUsed ? (retained & ~used) : used;
        while (selected) {
            const uint32_t index = (uint32_t)__builtin_ctz(selected);
            selected &= selected - 1u;
            if (boundCount >= 16u) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            const bool isLt = (ltMask & (1u << index)) != 0;
            plan->refSlots[boundCount] = index;
            plan->refInfos[boundCount] = (StdVideoDecodeH265ReferenceInfo){
                .flags = { .used_for_long_term_reference = isLt },
                .PicOrderCntVal = state->references[index].PicOrderCntVal,
            };
            next.references[index].flags.used_for_long_term_reference = isLt;
            ++boundCount;
        }
    }
    next.hasLastSetupSlot = true;
    next.lastSetupSlot = (uint8_t)slot;
    next.lastHidden = first.hidden;

    plan->sps = activeSps;
    plan->pps = activePps;
    plan->picture = first.picture;
    plan->setupSlot = slot;
    plan->refCount = boundCount;
    plan->maxDecPicBufferingMinus1 = spsMaxDecPicBufMinus1;
    plan->reset = reset;
    plan->nextDpb = next;
    if (activePps->flags.pps_scaling_list_data_present_flag && activePps->pScalingLists) {
        plan->scalingLists = *activePps->pScalingLists;
        plan->hasScalingLists = true;
    } else if (activeSps->flags.sps_scaling_list_data_present_flag && activeSps->pScalingLists) {
        plan->scalingLists = *activeSps->pScalingLists;
        plan->hasScalingLists = true;
    } else if (activeSps->flags.scaling_list_enabled_flag) {
        garnet_vt_h265_fill_default_scaling(&plan->scalingLists);
        plan->hasScalingLists = true;
    } else {
        garnet_vt_h265_fill_default_scaling(&plan->scalingLists);
        plan->hasScalingLists = false;
    }
    return VK_SUCCESS;
}
