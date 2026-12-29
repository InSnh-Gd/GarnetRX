#include "garnet_vt_h264.h"
#include "garnet_vt_rbsp.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* ITU-T H.264 Tables 7-3 / 7-4 default scaling lists in zig-zag scan order. */
static const uint8_t h264Default4x4Intra[16] = {
    6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42,
};
static const uint8_t h264Default4x4Inter[16] = {
    10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34,
};
static const uint8_t h264Default8x8Intra[64] = {
    6, 10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23,
    23, 23, 23, 23, 23, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27,
    27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31, 31, 31, 31, 31,
    31, 33, 33, 33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42,
};
static const uint8_t h264Default8x8Inter[64] = {
    9, 13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21,
    21, 21, 21, 21, 21, 22, 22, 22, 22, 22, 22, 22, 24, 24, 24, 24,
    24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27,
    27, 28, 28, 28, 28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35,
};

static bool read_h264_scaling_list(struct rbsp *reader, uint8_t *dst, unsigned size, bool *useDefault) {
    int32_t lastScale = 8, nextScale = 8;
    *useDefault = false;
    for (unsigned j = 0; j < size; ++j) {
        if (nextScale != 0) {
            const int32_t delta = read_se(reader, -128, 127);
            if (reader->invalid) return false;
            nextScale = (lastScale + delta + 256) % 256;
            if (j == 0 && nextScale == 0) *useDefault = true;
        }
        dst[j] = (uint8_t)(nextScale == 0 ? lastScale : nextScale);
        lastScale = dst[j];
    }
    return !reader->invalid;
}

static bool read_h264_scaling_lists(struct rbsp *reader, unsigned count,
                                    const StdVideoH264ScalingLists *spsFallback,
                                    StdVideoH264ScalingLists *out) {
    *out = (StdVideoH264ScalingLists){0};
    for (unsigned i = 0; i < count; ++i) {
        const bool is8x8 = i >= 6;
        uint8_t *dst = is8x8 ? out->ScalingList8x8[i - 6] : out->ScalingList4x4[i];
        const unsigned size = is8x8 ? 64u : 16u;
        const uint8_t *def = is8x8 ? (i == 6 ? h264Default8x8Intra : h264Default8x8Inter)
                                   : (i < 3 ? h264Default4x4Intra : h264Default4x4Inter);
        if (read_bits(reader, 1)) {
            bool useDefault = false;
            if (!read_h264_scaling_list(reader, dst, size, &useDefault)) return false;
            out->scaling_list_present_mask |= (uint16_t)(1u << i);
            if (useDefault) {
                memcpy(dst, def, size);
                out->use_default_scaling_matrix_mask |= (uint16_t)(1u << i);
            }
        } else if (i == 0 || i == 3 || i == 6 || i == 7) {
            /* Table 7-2 fallback rule A (default) or B (inherit SPS list). */
            const uint8_t *src = def;
            if (spsFallback)
                src = is8x8 ? spsFallback->ScalingList8x8[i - 6] : spsFallback->ScalingList4x4[i];
            memcpy(dst, src, size);
        } else {
            memcpy(dst, out->ScalingList4x4[i - 1], size);
        }
    }
    if (count == 6) {
        memcpy(out->ScalingList8x8[0], spsFallback ? spsFallback->ScalingList8x8[0] : h264Default8x8Intra, 64);
        memcpy(out->ScalingList8x8[1], spsFallback ? spsFallback->ScalingList8x8[1] : h264Default8x8Inter, 64);
    }
    return !reader->invalid;
}

static bool skip_h264_hrd(struct rbsp *reader) {
    const uint32_t cpbCntMinus1 = read_ue(reader, STD_VIDEO_H264_CPB_CNT_LIST_SIZE - 1u);
    read_bits(reader, 4); /* bit_rate_scale */
    read_bits(reader, 4); /* cpb_size_scale */
    for (uint32_t i = 0; i <= cpbCntMinus1 && !reader->invalid; ++i) {
        read_ue(reader, UINT32_MAX - 1u); /* bit_rate_value_minus1[i] */
        read_ue(reader, UINT32_MAX - 1u); /* cpb_size_value_minus1[i] */
        read_bits(reader, 1);             /* cbr_flag[i] */
    }
    read_bits(reader, 5); /* initial_cpb_removal_delay_length_minus1 */
    read_bits(reader, 5); /* cpb_removal_delay_length_minus1 */
    read_bits(reader, 5); /* dpb_output_delay_length_minus1 */
    read_bits(reader, 5); /* time_offset_length */
    return !reader->invalid;
}

static VkResult read_vui(struct rbsp *reader, StdVideoH264SequenceParameterSet *sps,
                         StdVideoH264SequenceParameterSetVui *vui) {
    if ((vui->flags.aspect_ratio_info_present_flag = read_bits(reader, 1))) {
        const uint32_t aspect = read_bits(reader, 8);
        if (aspect > STD_VIDEO_H264_ASPECT_RATIO_IDC_2_1 && aspect != STD_VIDEO_H264_ASPECT_RATIO_IDC_EXTENDED_SAR)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        vui->aspect_ratio_idc = aspect;
        if (aspect == STD_VIDEO_H264_ASPECT_RATIO_IDC_EXTENDED_SAR) {
            vui->sar_width = read_bits(reader, 16);
            vui->sar_height = read_bits(reader, 16);
        }
    }
    if ((vui->flags.overscan_info_present_flag = read_bits(reader, 1)))
        vui->flags.overscan_appropriate_flag = read_bits(reader, 1);
    if ((vui->flags.video_signal_type_present_flag = read_bits(reader, 1))) {
        vui->video_format = read_bits(reader, 3);
        vui->flags.video_full_range_flag = read_bits(reader, 1);
        if ((vui->flags.color_description_present_flag = read_bits(reader, 1))) {
            vui->colour_primaries = read_bits(reader, 8);
            vui->transfer_characteristics = read_bits(reader, 8);
            vui->matrix_coefficients = read_bits(reader, 8);
        }
    }
    if ((vui->flags.chroma_loc_info_present_flag = read_bits(reader, 1))) {
        vui->chroma_sample_loc_type_top_field = read_ue(reader, 5);
        vui->chroma_sample_loc_type_bottom_field = read_ue(reader, 5);
    }
    if ((vui->flags.timing_info_present_flag = read_bits(reader, 1))) {
        vui->num_units_in_tick = read_bits(reader, 32);
        vui->time_scale = read_bits(reader, 32);
        vui->flags.fixed_frame_rate_flag = read_bits(reader, 1);
        if (!vui->num_units_in_tick || !vui->time_scale) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    }
    const bool nalHrd = read_bits(reader, 1) != 0;
    if (nalHrd && !skip_h264_hrd(reader)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const bool vclHrd = read_bits(reader, 1) != 0;
    if (vclHrd && !skip_h264_hrd(reader)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (nalHrd || vclHrd) (void)read_bits(reader, 1); /* low_delay_hrd_flag */
    (void)read_bits(reader, 1); /* pic_struct_present_flag */
    if ((vui->flags.bitstream_restriction_flag = read_bits(reader, 1))) {
        read_bits(reader, 1);
        for (unsigned limit = 0; limit < 4; ++limit) read_ue(reader, 16);
        vui->max_num_reorder_frames = read_ue(reader, 16);
        vui->max_dec_frame_buffering = read_ue(reader, 16);
        if (vui->max_num_reorder_frames > vui->max_dec_frame_buffering ||
            vui->max_dec_frame_buffering < sps->max_num_ref_frames)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    }
    if (reader->invalid) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    sps->pSequenceParameterSetVui = vui;
    return VK_SUCCESS;
}

const StdVideoH264SequenceParameterSet *garnet_vt_h264_find_sps(
    const struct garnet_vt_h264_parameters *parameters, uint8_t spsId) {
    const uint32_t count = parameters->spsCount ? parameters->spsCount : 1u;
    for (uint32_t i = 0; i < count && i < GARNET_VT_H264_MAX_SPS; ++i)
        if (parameters->spsList[i].seq_parameter_set_id == spsId)
            return &parameters->spsList[i];
    return NULL;
}

const StdVideoH264PictureParameterSet *garnet_vt_h264_find_pps(
    const struct garnet_vt_h264_parameters *parameters, uint8_t ppsId) {
    const uint32_t count = parameters->ppsCount ? parameters->ppsCount : 1u;
    for (uint32_t i = 0; i < count && i < GARNET_VT_H264_MAX_PPS; ++i)
        if (parameters->ppsList[i].pic_parameter_set_id == ppsId)
            return &parameters->ppsList[i];
    return NULL;
}

VkResult garnet_vt_h264_decode_session(const struct garnet_video_device *device,
                                       const struct garnet_vt_h264_parameters *parameters, struct garnet_vt_session *session) {
    const uint32_t spsCount = parameters->spsCount ? parameters->spsCount : 1u;
    if (spsCount > GARNET_VT_H264_MAX_SPS) {
        *session = (struct garnet_vt_session){0};
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    }
    StdVideoH264ProfileIdc profileIdc = parameters->spsList[0].profile_idc;
    uint32_t maxWidth = 0, maxHeight = 0, references = 0;
    for (uint32_t i = 0; i < spsCount; ++i) {
        const StdVideoH264SequenceParameterSet *sps = &parameters->spsList[i];
        if (sps->profile_idc > profileIdc) profileIdc = sps->profile_idc;
        const uint32_t width = (sps->pic_width_in_mbs_minus1 + 1u) * 16u;
        const uint32_t height = (sps->pic_height_in_map_units_minus1 + 1u) * 16u;
        if (width > maxWidth) maxWidth = width;
        if (height > maxHeight) maxHeight = height;
        if (sps->max_num_ref_frames > references) references = sps->max_num_ref_frames;
    }
    struct garnet_vt_profile profile;
    VkResult result = garnet_vt_init_profile(&profile, 'avc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                             VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8, profileIdc, false);
    if (result != VK_SUCCESS) {
        *session = (struct garnet_vt_session){0};
        return result;
    }
    const VkVideoSessionCreateInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR, .queueFamilyIndex = device->videoFamily,
        .pVideoProfile = &profile.info, .pictureFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
        .maxCodedExtent = { maxWidth, maxHeight },
        .referencePictureFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
        .maxDpbSlots = references + 1, .maxActiveReferencePictures = references ? references : 1,
    };
    result = garnet_vt_create_session(device, &info, &parameters->info, session);
    if (result == VK_SUCCESS) {
        session->bitDepth = 8;
        session->fullRange = parameters->spsList[0].pSequenceParameterSetVui &&
                             parameters->spsList[0].pSequenceParameterSetVui->flags.video_full_range_flag != 0;
    }
    return result;
}

static VkResult read_sps(struct rbsp *reader, struct garnet_vt_h264_parameters *parameters, uint32_t slot) {
    StdVideoH264SequenceParameterSet *sps = &parameters->spsList[slot];
    sps->profile_idc = read_bits(reader, 8);
    if (sps->profile_idc != STD_VIDEO_H264_PROFILE_IDC_BASELINE && sps->profile_idc != STD_VIDEO_H264_PROFILE_IDC_MAIN &&
        sps->profile_idc != STD_VIDEO_H264_PROFILE_IDC_HIGH) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    sps->flags.constraint_set0_flag = read_bits(reader, 1);
    sps->flags.constraint_set1_flag = read_bits(reader, 1);
    sps->flags.constraint_set2_flag = read_bits(reader, 1);
    sps->flags.constraint_set3_flag = read_bits(reader, 1);
    sps->flags.constraint_set4_flag = read_bits(reader, 1);
    sps->flags.constraint_set5_flag = read_bits(reader, 1);
    if (read_bits(reader, 2)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const uint32_t level = read_bits(reader, 8);
    const uint8_t levels[] = {10, 11, 12, 13, 20, 21, 22, 30, 31, 32, 40, 41, 42, 50, 51, 52, 60, 61, 62};
    sps->level_idc = STD_VIDEO_H264_LEVEL_IDC_INVALID;
    for (unsigned index = 0; index < sizeof(levels); ++index)
        if (level == levels[index]) sps->level_idc = index;
    if (sps->level_idc == STD_VIDEO_H264_LEVEL_IDC_INVALID || (level == 11 && sps->flags.constraint_set3_flag))
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    sps->seq_parameter_set_id = read_ue(reader, 31);
    for (uint32_t prev = 0; prev < slot; ++prev)
        if (parameters->spsList[prev].seq_parameter_set_id == sps->seq_parameter_set_id)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    sps->chroma_format_idc = STD_VIDEO_H264_CHROMA_FORMAT_IDC_420;
    if (sps->profile_idc == STD_VIDEO_H264_PROFILE_IDC_HIGH) {
        if (read_ue(reader, 3) != STD_VIDEO_H264_CHROMA_FORMAT_IDC_420 || read_ue(reader, 6) || read_ue(reader, 6) ||
            read_bits(reader, 1)) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
        if ((sps->flags.seq_scaling_matrix_present_flag = read_bits(reader, 1))) {
            if (parameters->scalingListCount >= GARNET_VT_H264_MAX_SCALING)
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            StdVideoH264ScalingLists *lists = &parameters->scalingLists[parameters->scalingListCount++];
            if (!read_h264_scaling_lists(reader, 8, NULL, lists))
                return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            sps->pScalingLists = lists;
        }
    }
    sps->log2_max_frame_num_minus4 = read_ue(reader, 12);
    sps->pic_order_cnt_type = read_ue(reader, 2);
    if (sps->pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_0) {
        sps->log2_max_pic_order_cnt_lsb_minus4 = read_ue(reader, 12);
    } else if (sps->pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_1) {
        sps->flags.delta_pic_order_always_zero_flag = read_bits(reader, 1);
        sps->offset_for_non_ref_pic = read_se(reader, INT32_MIN, INT32_MAX);
        sps->offset_for_top_to_bottom_field = read_se(reader, INT32_MIN, INT32_MAX);
        sps->num_ref_frames_in_pic_order_cnt_cycle = read_ue(reader, UINT8_MAX);
        if (sps->num_ref_frames_in_pic_order_cnt_cycle > GARNET_VT_H264_MAX_REF_OFFSETS - parameters->refOffsetCount)
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        int32_t *dst = &parameters->refOffsets[parameters->refOffsetCount];
        for (unsigned index = 0; index < sps->num_ref_frames_in_pic_order_cnt_cycle; ++index)
            dst[index] = read_se(reader, INT32_MIN, INT32_MAX);
        if (sps->num_ref_frames_in_pic_order_cnt_cycle) {
            sps->pOffsetForRefFrame = dst;
            parameters->refOffsetCount += sps->num_ref_frames_in_pic_order_cnt_cycle;
        }
    }
    sps->max_num_ref_frames = read_ue(reader, 16);
    sps->flags.gaps_in_frame_num_value_allowed_flag = read_bits(reader, 1);
    sps->pic_width_in_mbs_minus1 = read_ue(reader, UINT16_MAX);
    sps->pic_height_in_map_units_minus1 = read_ue(reader, UINT16_MAX);
    sps->flags.frame_mbs_only_flag = read_bits(reader, 1);
    if (!sps->flags.frame_mbs_only_flag) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    sps->flags.direct_8x8_inference_flag = read_bits(reader, 1);
    if ((sps->flags.frame_cropping_flag = read_bits(reader, 1))) {
        const uint32_t halfWidth = (sps->pic_width_in_mbs_minus1 + 1) * 8;
        const uint32_t halfHeight = (sps->pic_height_in_map_units_minus1 + 1) * 8;
        sps->frame_crop_left_offset = read_ue(reader, halfWidth - 1);
        sps->frame_crop_right_offset = read_ue(reader, halfWidth - 1 - sps->frame_crop_left_offset);
        sps->frame_crop_top_offset = read_ue(reader, halfHeight - 1);
        sps->frame_crop_bottom_offset = read_ue(reader, halfHeight - 1 - sps->frame_crop_top_offset);
    }
    if ((sps->flags.vui_parameters_present_flag = read_bits(reader, 1))) {
        const VkResult result = read_vui(reader, sps, &parameters->vuiList[slot]);
        if (result != VK_SUCCESS) return result;
    }
    return rbsp_finished(*reader) ? VK_SUCCESS : VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
}

static VkResult read_pps(struct rbsp *reader, const struct garnet_vt_h264_parameters *spsOwner,
                         struct garnet_vt_h264_parameters *parameters, uint32_t slot) {
    StdVideoH264PictureParameterSet *pps = &parameters->ppsList[slot];
    pps->pic_parameter_set_id = read_ue(reader, UINT8_MAX);
    for (uint32_t prev = 0; prev < slot; ++prev)
        if (parameters->ppsList[prev].pic_parameter_set_id == pps->pic_parameter_set_id)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    pps->seq_parameter_set_id = read_ue(reader, 31);
    const StdVideoH264SequenceParameterSet *sps = garnet_vt_h264_find_sps(spsOwner, pps->seq_parameter_set_id);
    if (!sps) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    pps->flags.entropy_coding_mode_flag = read_bits(reader, 1);
    pps->flags.bottom_field_pic_order_in_frame_present_flag = read_bits(reader, 1);
    if (read_ue(reader, 7)) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    pps->num_ref_idx_l0_default_active_minus1 = read_ue(reader, 31);
    pps->num_ref_idx_l1_default_active_minus1 = read_ue(reader, 31);
    pps->flags.weighted_pred_flag = read_bits(reader, 1);
    pps->weighted_bipred_idc = read_bits(reader, 2);
    if (pps->weighted_bipred_idc > STD_VIDEO_H264_WEIGHTED_BIPRED_IDC_IMPLICIT)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    pps->pic_init_qp_minus26 = read_se(reader, -26, 25);
    pps->pic_init_qs_minus26 = read_se(reader, -26, 25);
    pps->chroma_qp_index_offset = read_se(reader, -12, 12);
    pps->flags.deblocking_filter_control_present_flag = read_bits(reader, 1);
    pps->flags.constrained_intra_pred_flag = read_bits(reader, 1);
    pps->flags.redundant_pic_cnt_present_flag = read_bits(reader, 1);
    pps->second_chroma_qp_index_offset = pps->chroma_qp_index_offset;
    if (!rbsp_finished(*reader) && !reader->invalid) {
        if (sps->profile_idc != STD_VIDEO_H264_PROFILE_IDC_HIGH)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        pps->flags.transform_8x8_mode_flag = read_bits(reader, 1);
        if ((pps->flags.pic_scaling_matrix_present_flag = read_bits(reader, 1))) {
            if (parameters->scalingListCount >= GARNET_VT_H264_MAX_SCALING)
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            StdVideoH264ScalingLists *lists = &parameters->scalingLists[parameters->scalingListCount++];
            const unsigned listCount = pps->flags.transform_8x8_mode_flag ? 8u : 6u;
            const StdVideoH264ScalingLists *spsFallback =
                sps->flags.seq_scaling_matrix_present_flag ? sps->pScalingLists : NULL;
            if (!read_h264_scaling_lists(reader, listCount, spsFallback, lists))
                return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            pps->pScalingLists = lists;
        }
        pps->second_chroma_qp_index_offset = read_se(reader, -12, 12);
    }
    return rbsp_finished(*reader) ? VK_SUCCESS : VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
}

VkResult garnet_vt_h264_parameters_init_many(struct garnet_vt_h264_parameters *parameters,
                                             const uint8_t *const *spsNals, const size_t *spsSizes, size_t spsCount,
                                             const uint8_t *const *ppsNals, const size_t *ppsSizes, size_t ppsCount) {
    *parameters = (struct garnet_vt_h264_parameters){0};
    if (!spsNals || !spsSizes || !ppsNals || !ppsSizes || !spsCount || !ppsCount ||
        spsCount > GARNET_VT_H264_MAX_SPS || ppsCount > GARNET_VT_H264_MAX_PPS)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    for (size_t i = 0; i < spsCount; ++i) {
        const uint8_t *sps = spsNals[i];
        const size_t spsBytes = spsSizes[i];
        if (!sps || spsBytes < 2 || (sps[0] & 0x9fu) != 7u || !(sps[0] & 0x60u))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        struct rbsp spsReader = { .next = sps + 1, .remaining = spsBytes - 1 };
        const VkResult result = read_sps(&spsReader, parameters, (uint32_t)i);
        if (result != VK_SUCCESS) return result;
        parameters->spsCount = (uint32_t)(i + 1u);
    }
    for (size_t i = 0; i < ppsCount; ++i) {
        const uint8_t *pps = ppsNals[i];
        const size_t ppsBytes = ppsSizes[i];
        if (!pps || ppsBytes < 2 || (pps[0] & 0x9fu) != 8u || !(pps[0] & 0x60u))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        struct rbsp ppsReader = { .next = pps + 1, .remaining = ppsBytes - 1 };
        const VkResult result = read_pps(&ppsReader, parameters, parameters, (uint32_t)i);
        if (result != VK_SUCCESS) return result;
        parameters->ppsCount = (uint32_t)(i + 1u);
    }
    parameters->add = (VkVideoDecodeH264SessionParametersAddInfoKHR){
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR,
        .stdSPSCount = parameters->spsCount, .pStdSPSs = parameters->spsList,
        .stdPPSCount = parameters->ppsCount, .pStdPPSs = parameters->ppsList,
    };
    parameters->info = (VkVideoDecodeH264SessionParametersCreateInfoKHR){
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR,
        .maxStdSPSCount = parameters->spsCount, .maxStdPPSCount = parameters->ppsCount,
        .pParametersAddInfo = &parameters->add,
    };
    return VK_SUCCESS;
}

VkResult garnet_vt_h264_parameters_init(struct garnet_vt_h264_parameters *parameters,
                                      const uint8_t *sps, size_t spsBytes, const uint8_t *pps, size_t ppsBytes) {
    return garnet_vt_h264_parameters_init_many(parameters, &sps, &spsBytes, 1, &pps, &ppsBytes, 1);
}

static const StdVideoH264SequenceParameterSet *find_sps_exact(
    const struct garnet_vt_h264_parameters *parameters, uint8_t spsId) {
    for (uint32_t i = 0; i < parameters->spsCount && i < GARNET_VT_H264_MAX_SPS; ++i)
        if (parameters->spsList[i].seq_parameter_set_id == spsId)
            return &parameters->spsList[i];
    return NULL;
}

static const StdVideoH264PictureParameterSet *find_pps_exact(
    const struct garnet_vt_h264_parameters *parameters, uint8_t ppsId) {
    for (uint32_t i = 0; i < parameters->ppsCount && i < GARNET_VT_H264_MAX_PPS; ++i)
        if (parameters->ppsList[i].pic_parameter_set_id == ppsId)
            return &parameters->ppsList[i];
    return NULL;
}

void garnet_vt_h264_copy_parameters(struct garnet_vt_h264_parameters *dst,
                                    const struct garnet_vt_h264_parameters *src) {
    if (!dst || !src) return;
    const uint32_t spsCount = src->spsCount <= GARNET_VT_H264_MAX_SPS ? src->spsCount : GARNET_VT_H264_MAX_SPS;
    const uint32_t ppsCount = src->ppsCount <= GARNET_VT_H264_MAX_PPS ? src->ppsCount : GARNET_VT_H264_MAX_PPS;
    const struct garnet_vt_h264_parameters *orig = src;
    if (dst != src) *dst = *src;
    for (uint32_t i = 0; i < spsCount; ++i) {
        dst->spsList[i].pSequenceParameterSetVui =
            dst->spsList[i].flags.vui_parameters_present_flag ? &dst->vuiList[i] : NULL;
        if (orig->spsList[i].pScalingLists) {
            const ptrdiff_t off = orig->spsList[i].pScalingLists - orig->scalingLists;
            dst->spsList[i].pScalingLists =
                (off >= 0 && (size_t)off < GARNET_VT_H264_MAX_SCALING) ? &dst->scalingLists[off] : NULL;
        }
        if (orig->spsList[i].pOffsetForRefFrame) {
            const ptrdiff_t off = orig->spsList[i].pOffsetForRefFrame - orig->refOffsets;
            dst->spsList[i].pOffsetForRefFrame =
                (off >= 0 && (size_t)off < GARNET_VT_H264_MAX_REF_OFFSETS) ? &dst->refOffsets[off] : NULL;
        }
    }
    for (uint32_t i = 0; i < ppsCount; ++i) {
        if (orig->ppsList[i].pScalingLists) {
            const ptrdiff_t off = orig->ppsList[i].pScalingLists - orig->scalingLists;
            dst->ppsList[i].pScalingLists =
                (off >= 0 && (size_t)off < GARNET_VT_H264_MAX_SCALING) ? &dst->scalingLists[off] : NULL;
        }
    }
    dst->add = (VkVideoDecodeH264SessionParametersAddInfoKHR){
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR,
        .stdSPSCount = dst->spsCount, .pStdSPSs = dst->spsList,
        .stdPPSCount = dst->ppsCount, .pStdPPSs = dst->ppsList,
    };
    dst->info = (VkVideoDecodeH264SessionParametersCreateInfoKHR){
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR,
        .maxStdSPSCount = dst->spsCount, .maxStdPPSCount = dst->ppsCount,
        .pParametersAddInfo = &dst->add,
    };
}

static bool h264_scaling_lists_equal(const StdVideoH264ScalingLists *a, const StdVideoH264ScalingLists *b) {
    if (!a || !b) return a == b;
    return a->scaling_list_present_mask == b->scaling_list_present_mask &&
           a->use_default_scaling_matrix_mask == b->use_default_scaling_matrix_mask &&
           memcmp(a->ScalingList4x4, b->ScalingList4x4, sizeof(a->ScalingList4x4)) == 0 &&
           memcmp(a->ScalingList8x8, b->ScalingList8x8, sizeof(a->ScalingList8x8)) == 0;
}

static bool h264_vui_equal(const StdVideoH264SequenceParameterSetVui *a,
                           const StdVideoH264SequenceParameterSetVui *b) {
    if (!a || !b) return a == b;
    return a->flags.aspect_ratio_info_present_flag == b->flags.aspect_ratio_info_present_flag &&
           a->flags.overscan_info_present_flag == b->flags.overscan_info_present_flag &&
           a->flags.overscan_appropriate_flag == b->flags.overscan_appropriate_flag &&
           a->flags.video_signal_type_present_flag == b->flags.video_signal_type_present_flag &&
           a->flags.video_full_range_flag == b->flags.video_full_range_flag &&
           a->flags.color_description_present_flag == b->flags.color_description_present_flag &&
           a->flags.chroma_loc_info_present_flag == b->flags.chroma_loc_info_present_flag &&
           a->flags.timing_info_present_flag == b->flags.timing_info_present_flag &&
           a->flags.fixed_frame_rate_flag == b->flags.fixed_frame_rate_flag &&
           a->flags.bitstream_restriction_flag == b->flags.bitstream_restriction_flag &&
           a->flags.nal_hrd_parameters_present_flag == b->flags.nal_hrd_parameters_present_flag &&
           a->flags.vcl_hrd_parameters_present_flag == b->flags.vcl_hrd_parameters_present_flag &&
           a->aspect_ratio_idc == b->aspect_ratio_idc &&
           a->sar_width == b->sar_width &&
           a->sar_height == b->sar_height &&
           a->video_format == b->video_format &&
           a->colour_primaries == b->colour_primaries &&
           a->transfer_characteristics == b->transfer_characteristics &&
           a->matrix_coefficients == b->matrix_coefficients &&
           a->num_units_in_tick == b->num_units_in_tick &&
           a->time_scale == b->time_scale &&
           a->max_num_reorder_frames == b->max_num_reorder_frames &&
           a->max_dec_frame_buffering == b->max_dec_frame_buffering &&
           a->chroma_sample_loc_type_top_field == b->chroma_sample_loc_type_top_field &&
           a->chroma_sample_loc_type_bottom_field == b->chroma_sample_loc_type_bottom_field;
}

static bool h264_sps_equal(const StdVideoH264SequenceParameterSet *a,
                           const StdVideoH264SequenceParameterSet *b) {
    if (!a || !b) return a == b;
    if (a->flags.constraint_set0_flag != b->flags.constraint_set0_flag ||
        a->flags.constraint_set1_flag != b->flags.constraint_set1_flag ||
        a->flags.constraint_set2_flag != b->flags.constraint_set2_flag ||
        a->flags.constraint_set3_flag != b->flags.constraint_set3_flag ||
        a->flags.constraint_set4_flag != b->flags.constraint_set4_flag ||
        a->flags.constraint_set5_flag != b->flags.constraint_set5_flag ||
        a->flags.direct_8x8_inference_flag != b->flags.direct_8x8_inference_flag ||
        a->flags.mb_adaptive_frame_field_flag != b->flags.mb_adaptive_frame_field_flag ||
        a->flags.frame_mbs_only_flag != b->flags.frame_mbs_only_flag ||
        a->flags.delta_pic_order_always_zero_flag != b->flags.delta_pic_order_always_zero_flag ||
        a->flags.separate_colour_plane_flag != b->flags.separate_colour_plane_flag ||
        a->flags.gaps_in_frame_num_value_allowed_flag != b->flags.gaps_in_frame_num_value_allowed_flag ||
        a->flags.qpprime_y_zero_transform_bypass_flag != b->flags.qpprime_y_zero_transform_bypass_flag ||
        a->flags.frame_cropping_flag != b->flags.frame_cropping_flag ||
        a->flags.seq_scaling_matrix_present_flag != b->flags.seq_scaling_matrix_present_flag ||
        a->flags.vui_parameters_present_flag != b->flags.vui_parameters_present_flag ||
        a->profile_idc != b->profile_idc ||
        a->level_idc != b->level_idc ||
        a->chroma_format_idc != b->chroma_format_idc ||
        a->seq_parameter_set_id != b->seq_parameter_set_id ||
        a->bit_depth_luma_minus8 != b->bit_depth_luma_minus8 ||
        a->bit_depth_chroma_minus8 != b->bit_depth_chroma_minus8 ||
        a->log2_max_frame_num_minus4 != b->log2_max_frame_num_minus4 ||
        a->pic_order_cnt_type != b->pic_order_cnt_type ||
        a->offset_for_non_ref_pic != b->offset_for_non_ref_pic ||
        a->offset_for_top_to_bottom_field != b->offset_for_top_to_bottom_field ||
        a->log2_max_pic_order_cnt_lsb_minus4 != b->log2_max_pic_order_cnt_lsb_minus4 ||
        a->num_ref_frames_in_pic_order_cnt_cycle != b->num_ref_frames_in_pic_order_cnt_cycle ||
        a->max_num_ref_frames != b->max_num_ref_frames ||
        a->pic_width_in_mbs_minus1 != b->pic_width_in_mbs_minus1 ||
        a->pic_height_in_map_units_minus1 != b->pic_height_in_map_units_minus1 ||
        a->frame_crop_left_offset != b->frame_crop_left_offset ||
        a->frame_crop_right_offset != b->frame_crop_right_offset ||
        a->frame_crop_top_offset != b->frame_crop_top_offset ||
        a->frame_crop_bottom_offset != b->frame_crop_bottom_offset)
        return false;
    if (a->num_ref_frames_in_pic_order_cnt_cycle) {
        if (!a->pOffsetForRefFrame || !b->pOffsetForRefFrame ||
            memcmp(a->pOffsetForRefFrame, b->pOffsetForRefFrame,
                   (size_t)a->num_ref_frames_in_pic_order_cnt_cycle * sizeof(int32_t)) != 0)
            return false;
    }
    return h264_scaling_lists_equal(a->pScalingLists, b->pScalingLists) &&
           h264_vui_equal(a->pSequenceParameterSetVui, b->pSequenceParameterSetVui);
}

static bool h264_pps_equal(const StdVideoH264PictureParameterSet *a,
                           const StdVideoH264PictureParameterSet *b) {
    if (!a || !b) return a == b;
    if (a->flags.transform_8x8_mode_flag != b->flags.transform_8x8_mode_flag ||
        a->flags.redundant_pic_cnt_present_flag != b->flags.redundant_pic_cnt_present_flag ||
        a->flags.constrained_intra_pred_flag != b->flags.constrained_intra_pred_flag ||
        a->flags.deblocking_filter_control_present_flag != b->flags.deblocking_filter_control_present_flag ||
        a->flags.weighted_pred_flag != b->flags.weighted_pred_flag ||
        a->flags.bottom_field_pic_order_in_frame_present_flag != b->flags.bottom_field_pic_order_in_frame_present_flag ||
        a->flags.entropy_coding_mode_flag != b->flags.entropy_coding_mode_flag ||
        a->flags.pic_scaling_matrix_present_flag != b->flags.pic_scaling_matrix_present_flag ||
        a->seq_parameter_set_id != b->seq_parameter_set_id ||
        a->pic_parameter_set_id != b->pic_parameter_set_id ||
        a->num_ref_idx_l0_default_active_minus1 != b->num_ref_idx_l0_default_active_minus1 ||
        a->num_ref_idx_l1_default_active_minus1 != b->num_ref_idx_l1_default_active_minus1 ||
        a->weighted_bipred_idc != b->weighted_bipred_idc ||
        a->pic_init_qp_minus26 != b->pic_init_qp_minus26 ||
        a->pic_init_qs_minus26 != b->pic_init_qs_minus26 ||
        a->chroma_qp_index_offset != b->chroma_qp_index_offset ||
        a->second_chroma_qp_index_offset != b->second_chroma_qp_index_offset)
        return false;
    return h264_scaling_lists_equal(a->pScalingLists, b->pScalingLists);
}

bool garnet_vt_h264_parameters_equal(const struct garnet_vt_h264_parameters *a,
                                     const struct garnet_vt_h264_parameters *b) {
    if (!a || !b) return a == b;
    if (a->spsCount != b->spsCount || a->ppsCount != b->ppsCount ||
        a->spsCount > GARNET_VT_H264_MAX_SPS || a->ppsCount > GARNET_VT_H264_MAX_PPS)
        return false;
    for (uint32_t i = 0; i < a->spsCount; ++i) {
        const StdVideoH264SequenceParameterSet *other = find_sps_exact(b, a->spsList[i].seq_parameter_set_id);
        if (!other || !h264_sps_equal(&a->spsList[i], other)) return false;
    }
    for (uint32_t i = 0; i < a->ppsCount; ++i) {
        const StdVideoH264PictureParameterSet *other = find_pps_exact(b, a->ppsList[i].pic_parameter_set_id);
        if (!other || !h264_pps_equal(&a->ppsList[i], other)) return false;
    }
    return true;
}

VkExtent2D garnet_vt_h264_sps_coded_extent(const StdVideoH264SequenceParameterSet *sps) {
    if (!sps || sps->pic_width_in_mbs_minus1 >= (UINT32_MAX / 16u) ||
        sps->pic_height_in_map_units_minus1 >= (UINT32_MAX / 16u))
        return (VkExtent2D){0, 0};
    return (VkExtent2D){
        (sps->pic_width_in_mbs_minus1 + 1u) * 16u,
        (sps->pic_height_in_map_units_minus1 + 1u) * 16u,
    };
}

VkExtent2D garnet_vt_h264_sps_visible_extent(const StdVideoH264SequenceParameterSet *sps) {
    if (!sps) return (VkExtent2D){0, 0};
    const VkExtent2D coded = garnet_vt_h264_sps_coded_extent(sps);
    if (!coded.width || !coded.height) return (VkExtent2D){0, 0};
    if (!sps->flags.frame_cropping_flag) return coded;
    const uint32_t cropX = 2u * (sps->frame_crop_left_offset + sps->frame_crop_right_offset);
    const uint32_t cropY = 2u * (sps->frame_crop_top_offset + sps->frame_crop_bottom_offset);
    if (cropX >= coded.width || cropY >= coded.height) return (VkExtent2D){0, 0};
    return (VkExtent2D){ coded.width - cropX, coded.height - cropY };
}

bool garnet_vt_h264_needs_session_resize(VkExtent2D currentCoded,
                                         const struct garnet_vt_h264_parameters *nextParams,
                                         VkExtent2D *outCoded, VkExtent2D *outVisible,
                                         uint32_t *outLayers, StdVideoH264ProfileIdc *outProfile) {
    if (!nextParams || nextParams->spsCount == 0u || nextParams->spsCount > GARNET_VT_H264_MAX_SPS)
        return false;
    VkExtent2D maxCoded = {0, 0};
    uint32_t layers = 2u;
    StdVideoH264ProfileIdc profileIdc = nextParams->spsList[0].profile_idc;
    for (uint32_t i = 0; i < nextParams->spsCount; ++i) {
        const StdVideoH264SequenceParameterSet *sps = &nextParams->spsList[i];
        const VkExtent2D coded = garnet_vt_h264_sps_coded_extent(sps);
        const VkExtent2D vis = garnet_vt_h264_sps_visible_extent(sps);
        if (!coded.width || !coded.height || !vis.width || !vis.height) return false;
        if (coded.width > maxCoded.width) maxCoded.width = coded.width;
        if (coded.height > maxCoded.height) maxCoded.height = coded.height;
        const uint32_t dpbSlots = sps->max_num_ref_frames + 1u;
        if (dpbSlots > layers) layers = dpbSlots;
        if (sps->profile_idc > profileIdc) profileIdc = sps->profile_idc;
    }
    if (layers > 17u) layers = 17u;
    const uint32_t longEdge = maxCoded.width >= maxCoded.height ? maxCoded.width : maxCoded.height;
    const uint32_t shortEdge = maxCoded.width >= maxCoded.height ? maxCoded.height : maxCoded.width;
    if (longEdge > 8192u || shortEdge > 4352u) return false;
    if (outCoded) *outCoded = maxCoded;
    if (outVisible) *outVisible = garnet_vt_h264_sps_visible_extent(&nextParams->spsList[0]);
    if (outLayers) *outLayers = layers;
    if (outProfile) *outProfile = profileIdc;
    return maxCoded.width != currentCoded.width || maxCoded.height != currentCoded.height;
}

static VkResult h264_append_sps(struct garnet_vt_h264_parameters *dst,
                                const StdVideoH264SequenceParameterSet *src) {
    if (dst->spsCount >= GARNET_VT_H264_MAX_SPS)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const uint32_t slot = dst->spsCount;
    dst->spsList[slot] = *src;
    dst->spsList[slot].pSequenceParameterSetVui = NULL;
    dst->spsList[slot].pScalingLists = NULL;
    dst->spsList[slot].pOffsetForRefFrame = NULL;
    if (src->flags.vui_parameters_present_flag && src->pSequenceParameterSetVui) {
        dst->vuiList[slot] = *src->pSequenceParameterSetVui;
        dst->spsList[slot].pSequenceParameterSetVui = &dst->vuiList[slot];
    }
    if (src->flags.seq_scaling_matrix_present_flag && src->pScalingLists) {
        if (dst->scalingListCount >= GARNET_VT_H264_MAX_SCALING)
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        dst->scalingLists[dst->scalingListCount] = *src->pScalingLists;
        dst->spsList[slot].pScalingLists = &dst->scalingLists[dst->scalingListCount++];
    }
    if (src->pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_1 && src->num_ref_frames_in_pic_order_cnt_cycle) {
        if (!src->pOffsetForRefFrame)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        if (src->num_ref_frames_in_pic_order_cnt_cycle > GARNET_VT_H264_MAX_REF_OFFSETS - dst->refOffsetCount)
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        int32_t *offDst = &dst->refOffsets[dst->refOffsetCount];
        memcpy(offDst, src->pOffsetForRefFrame,
               (size_t)src->num_ref_frames_in_pic_order_cnt_cycle * sizeof(int32_t));
        dst->spsList[slot].pOffsetForRefFrame = offDst;
        dst->refOffsetCount += src->num_ref_frames_in_pic_order_cnt_cycle;
    }
    ++dst->spsCount;
    return VK_SUCCESS;
}

static VkResult h264_append_pps(struct garnet_vt_h264_parameters *dst,
                                const StdVideoH264PictureParameterSet *src) {
    if (dst->ppsCount >= GARNET_VT_H264_MAX_PPS)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const uint32_t slot = dst->ppsCount;
    dst->ppsList[slot] = *src;
    dst->ppsList[slot].pScalingLists = NULL;
    if (src->flags.pic_scaling_matrix_present_flag && src->pScalingLists) {
        if (dst->scalingListCount >= GARNET_VT_H264_MAX_SCALING)
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        dst->scalingLists[dst->scalingListCount] = *src->pScalingLists;
        dst->ppsList[slot].pScalingLists = &dst->scalingLists[dst->scalingListCount++];
    }
    ++dst->ppsCount;
    return VK_SUCCESS;
}

VkResult garnet_vt_h264_merge_parameters(const struct garnet_vt_h264_parameters *current,
                                         const uint8_t *const *spsNals, const size_t *spsSizes, size_t spsCount,
                                         const uint8_t *const *ppsNals, const size_t *ppsSizes, size_t ppsCount,
                                         struct garnet_vt_h264_parameters *mergedOut, bool *changedOut) {
    if (changedOut) *changedOut = false;
    if (!current || !mergedOut || (!spsCount && !ppsCount) ||
        current->spsCount == 0u || current->spsCount > GARNET_VT_H264_MAX_SPS ||
        current->ppsCount == 0u || current->ppsCount > GARNET_VT_H264_MAX_PPS ||
        (spsCount && (!spsNals || !spsSizes)) || (ppsCount && (!ppsNals || !ppsSizes)))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    struct garnet_vt_h264_parameters *scratch = calloc(4u, sizeof(*scratch));
    if (!scratch) return VK_ERROR_OUT_OF_HOST_MEMORY;
    struct garnet_vt_h264_parameters *incomingSps = &scratch[0];
    struct garnet_vt_h264_parameters *incomingPps = &scratch[1];
    struct garnet_vt_h264_parameters *merged = &scratch[2];
    struct garnet_vt_h264_parameters *single = &scratch[3];

    VkResult result = VK_SUCCESS;
    for (size_t i = 0; i < spsCount; ++i) {
        const uint8_t *sps = spsNals[i];
        const size_t spsBytes = spsSizes[i];
        if (!sps || spsBytes < 2u || (sps[0] & 0x9fu) != 7u || !(sps[0] & 0x60u)) {
            result = VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            goto done;
        }
        *single = (struct garnet_vt_h264_parameters){0};
        struct rbsp reader = { .next = sps + 1, .remaining = spsBytes - 1u };
        result = read_sps(&reader, single, 0u);
        if (result != VK_SUCCESS) goto done;
        single->spsCount = 1u;
        const StdVideoH264SequenceParameterSet *dup =
            find_sps_exact(incomingSps, single->spsList[0].seq_parameter_set_id);
        if (dup) {
            if (!h264_sps_equal(dup, &single->spsList[0])) {
                result = VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                goto done;
            }
            continue;
        }
        result = h264_append_sps(incomingSps, &single->spsList[0]);
        if (result != VK_SUCCESS) goto done;
    }

    for (uint32_t i = 0; i < current->spsCount; ++i) {
        const StdVideoH264SequenceParameterSet *cur = &current->spsList[i];
        const StdVideoH264SequenceParameterSet *repl = find_sps_exact(incomingSps, cur->seq_parameter_set_id);
        result = h264_append_sps(merged, repl ? repl : cur);
        if (result != VK_SUCCESS) goto done;
    }
    for (uint32_t i = 0; i < incomingSps->spsCount; ++i) {
        const StdVideoH264SequenceParameterSet *inc = &incomingSps->spsList[i];
        if (find_sps_exact(current, inc->seq_parameter_set_id)) continue;
        result = h264_append_sps(merged, inc);
        if (result != VK_SUCCESS) goto done;
    }

    for (size_t i = 0; i < ppsCount; ++i) {
        const uint8_t *pps = ppsNals[i];
        const size_t ppsBytes = ppsSizes[i];
        if (!pps || ppsBytes < 2u || (pps[0] & 0x9fu) != 8u || !(pps[0] & 0x60u)) {
            result = VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            goto done;
        }
        *single = (struct garnet_vt_h264_parameters){0};
        struct rbsp reader = { .next = pps + 1, .remaining = ppsBytes - 1u };
        result = read_pps(&reader, merged, single, 0u);
        if (result != VK_SUCCESS) goto done;
        single->ppsCount = 1u;
        const StdVideoH264PictureParameterSet *dup =
            find_pps_exact(incomingPps, single->ppsList[0].pic_parameter_set_id);
        if (dup) {
            if (!h264_pps_equal(dup, &single->ppsList[0])) {
                result = VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                goto done;
            }
            continue;
        }
        result = h264_append_pps(incomingPps, &single->ppsList[0]);
        if (result != VK_SUCCESS) goto done;
    }

    for (uint32_t i = 0; i < current->ppsCount; ++i) {
        const StdVideoH264PictureParameterSet *cur = &current->ppsList[i];
        const StdVideoH264PictureParameterSet *repl = find_pps_exact(incomingPps, cur->pic_parameter_set_id);
        const StdVideoH264PictureParameterSet *chosen = repl ? repl : cur;
        const StdVideoH264SequenceParameterSet *refSps = find_sps_exact(merged, chosen->seq_parameter_set_id);
        if (!refSps ||
            ((chosen->flags.transform_8x8_mode_flag || chosen->flags.pic_scaling_matrix_present_flag) &&
             refSps->profile_idc != STD_VIDEO_H264_PROFILE_IDC_HIGH)) {
            result = VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            goto done;
        }
        result = h264_append_pps(merged, chosen);
        if (result != VK_SUCCESS) goto done;
    }
    for (uint32_t i = 0; i < incomingPps->ppsCount; ++i) {
        const StdVideoH264PictureParameterSet *inc = &incomingPps->ppsList[i];
        if (find_pps_exact(current, inc->pic_parameter_set_id)) continue;
        result = h264_append_pps(merged, inc);
        if (result != VK_SUCCESS) goto done;
    }

    const bool changed = !garnet_vt_h264_parameters_equal(current, merged);
    garnet_vt_h264_copy_parameters(mergedOut, merged);
    if (changedOut) *changedOut = changed;

done:
    free(scratch);
    return result;
}

VkResult garnet_vt_h264_inspect_inband_sample(const struct garnet_vt_h264_parameters *current,
                                              uint32_t lengthBytes,
                                              garnet_vt_sample_reader readSample,
                                              const void *sample, size_t sampleBytes,
                                              struct garnet_vt_h264_inband_update *out) {
    if (!out) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    out->hasParamSets = false;
    out->hasIdr = false;
    out->changed = false;
    out->activeSpsValid = false;
    out->activeSpsId = 0;
    if (!current || !readSample || !sample || !sampleBytes ||
        (lengthBytes != 1u && lengthBytes != 2u && lengthBytes != 4u))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    struct nal_span { size_t offset; size_t length; };
    struct nal_span spsSpans[GARNET_VT_H264_MAX_SPS * 2u];
    struct nal_span ppsSpans[GARNET_VT_H264_MAX_PPS * 2u];
    size_t spsCount = 0, ppsCount = 0;
    size_t totalParamBytes = 0;
    bool sawIdr = false, sawNonIdr = false, haveFirstSlice = false;
    size_t firstSliceOffset = 0, firstSliceLen = 0;

    for (size_t offset = 0; offset < sampleBytes;) {
        uint8_t prefix[4];
        if (sampleBytes - offset < lengthBytes || !readSample(sample, offset, prefix, lengthBytes))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        uint32_t length = 0;
        for (uint32_t i = 0; i < lengthBytes; ++i)
            length = (length << 8) | prefix[i];
        offset += lengthBytes;
        uint8_t header = 0;
        if (!length || length > sampleBytes - offset || !readSample(sample, offset, &header, 1u))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        const size_t nalOffset = offset;
        offset += length;
        if (header & 0x80u) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        const uint8_t nalType = header & 31u;
        if (nalType == 7u) {
            if (spsCount >= sizeof(spsSpans) / sizeof(spsSpans[0]) ||
                length > (4u << 20) || totalParamBytes > (4u << 20) - length)
                return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            spsSpans[spsCount++] = (struct nal_span){ .offset = nalOffset, .length = length };
            totalParamBytes += length;
        } else if (nalType == 8u) {
            if (ppsCount >= sizeof(ppsSpans) / sizeof(ppsSpans[0]) ||
                length > (4u << 20) || totalParamBytes > (4u << 20) - length)
                return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            ppsSpans[ppsCount++] = (struct nal_span){ .offset = nalOffset, .length = length };
            totalParamBytes += length;
        } else if (nalType == 5u || nalType == 1u) {
            if (length < 2u || (nalType == 5u && !(header & 0x60u)))
                return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            if (nalType == 5u) sawIdr = true;
            else sawNonIdr = true;
            if (!haveFirstSlice) {
                haveFirstSlice = true;
                firstSliceOffset = nalOffset;
                firstSliceLen = length;
            }
        } else if (nalType == 0u || nalType >= 6u) {
            /* H.264 7.4.1: extensions and reserved or unspecified types do not describe the primary picture. */
            continue;
        } else {
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        }
    }

    if (!spsCount && !ppsCount) {
        out->hasIdr = sawIdr && !sawNonIdr;
        return VK_SUCCESS;
    }

    out->hasParamSets = true;
    if (!haveFirstSlice || (sawIdr && sawNonIdr))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    out->hasIdr = sawIdr;

    uint8_t stackBuf[4096];
    uint8_t *heapBuf = NULL;
    uint8_t *buf = stackBuf;
    if (totalParamBytes > sizeof(stackBuf)) {
        heapBuf = malloc(totalParamBytes);
        if (!heapBuf) return VK_ERROR_OUT_OF_HOST_MEMORY;
        buf = heapBuf;
    }

    const uint8_t *spsPtrs[GARNET_VT_H264_MAX_SPS * 2u];
    size_t spsLens[GARNET_VT_H264_MAX_SPS * 2u];
    const uint8_t *ppsPtrs[GARNET_VT_H264_MAX_PPS * 2u];
    size_t ppsLens[GARNET_VT_H264_MAX_PPS * 2u];
    size_t cursor = 0;
    for (size_t i = 0; i < spsCount; ++i) {
        if (!readSample(sample, spsSpans[i].offset, buf + cursor, spsSpans[i].length)) {
            free(heapBuf);
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        }
        spsPtrs[i] = buf + cursor;
        spsLens[i] = spsSpans[i].length;
        cursor += spsSpans[i].length;
    }
    for (size_t i = 0; i < ppsCount; ++i) {
        if (!readSample(sample, ppsSpans[i].offset, buf + cursor, ppsSpans[i].length)) {
            free(heapBuf);
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        }
        ppsPtrs[i] = buf + cursor;
        ppsLens[i] = ppsSpans[i].length;
        cursor += ppsSpans[i].length;
    }

    const VkResult merged = garnet_vt_h264_merge_parameters(
        current, spsCount ? spsPtrs : NULL, spsCount ? spsLens : NULL, spsCount,
        ppsCount ? ppsPtrs : NULL, ppsCount ? ppsLens : NULL, ppsCount,
        &out->params, &out->changed);
    free(heapBuf);
    if (merged != VK_SUCCESS) return merged;

    /* Only IDR access units may apply changed in-band SPS/PPS updates. */
    if (out->changed && !out->hasIdr)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    uint8_t slicePrefix[32];
    const size_t prefixLen = firstSliceLen < sizeof(slicePrefix) ? firstSliceLen : sizeof(slicePrefix);
    if (!readSample(sample, firstSliceOffset, slicePrefix, prefixLen))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    struct rbsp sliceReader = { .next = slicePrefix + 1u, .remaining = prefixLen - 1u };
    (void)read_ue(&sliceReader, UINT32_MAX);         /* first_mb_in_slice */
    const uint32_t sliceType = read_ue(&sliceReader, 9u) % 5u;
    const uint32_t ppsId = read_ue(&sliceReader, UINT8_MAX);
    if (sliceReader.invalid || sliceType > 2u || (out->hasIdr && sliceType != 2u))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const StdVideoH264PictureParameterSet *pps = find_pps_exact(&out->params, (uint8_t)ppsId);
    if (!pps || !find_sps_exact(&out->params, pps->seq_parameter_set_id))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    out->activeSpsValid = true;
    out->activeSpsId = pps->seq_parameter_set_id;
    return VK_SUCCESS;
}

VkResult garnet_vt_h264_resize_session(const struct garnet_video_device *device,
                                       struct garnet_vt_profile *profile,
                                       const struct garnet_vt_h264_parameters *nextParams,
                                       VkFormat pixelFormat,
                                       struct garnet_vt_h264_parameters *parameters,
                                       struct garnet_vt_session *session,
                                       struct garnet_vt_dpb_image *dpb,
                                       struct garnet_vt_h264_dpb *h264Dpb,
                                       VkExtent2D *codedOut,
                                       bool *initializedDpb) {
    if (!device || !profile || !nextParams || !parameters || !session || !dpb || !h264Dpb || !codedOut)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    VkExtent2D nextCoded = {0, 0};
    VkExtent2D nextVisible = {0, 0};
    uint32_t layers = 2u;
    StdVideoH264ProfileIdc nextProfileIdc = STD_VIDEO_H264_PROFILE_IDC_INVALID;
    (void)garnet_vt_h264_needs_session_resize(*codedOut, nextParams, &nextCoded, &nextVisible,
                                              &layers, &nextProfileIdc);
    if (!nextCoded.width || !nextCoded.height || !nextVisible.width || !nextVisible.height ||
        nextProfileIdc == STD_VIDEO_H264_PROFILE_IDC_INVALID)
        return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;

    uint32_t maxRefs = 0;
    for (uint32_t i = 0; i < nextParams->spsCount; ++i)
        if (nextParams->spsList[i].max_num_ref_frames > maxRefs)
            maxRefs = nextParams->spsList[i].max_num_ref_frames;
    const uint32_t needDpbSlots = maxRefs + 1u;
    const uint32_t needActiveRefs = maxRefs ? maxRefs : 1u;

    struct garnet_vt_h264_parameters *rebound = malloc(sizeof(*rebound));
    if (!rebound) return VK_ERROR_OUT_OF_HOST_MEMORY;
    garnet_vt_h264_copy_parameters(rebound, nextParams);

    struct garnet_vt_profile nextProfile = {0};
    VkResult result = garnet_vt_init_profile(&nextProfile, 'avc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                             VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8, nextProfileIdc, false);
    if (result != VK_SUCCESS) {
        free(rebound);
        return result;
    }

    const bool needSessionRebuild =
        !session->handle ||
        session->operation != VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR ||
        nextCoded.width > session->maxCodedExtent.width ||
        nextCoded.height > session->maxCodedExtent.height ||
        needDpbSlots > session->maxDpbSlots ||
        needActiveRefs > session->maxActiveReferencePictures ||
        profile->info.videoCodecOperation != VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR ||
        nextProfileIdc != profile->codec.decodeH264.stdProfileIdc;

    const bool needDpbRebuild =
        needSessionRebuild || !dpb->image ||
        nextCoded.width != codedOut->width || nextCoded.height != codedOut->height ||
        layers > dpb->layers;

    const bool needParamsRebuild =
        !needSessionRebuild &&
        (!session->parameters || !garnet_vt_h264_parameters_equal(parameters, rebound));

    if (needSessionRebuild) {
        struct garnet_vt_session nextSession = {0};
        result = garnet_vt_h264_decode_session(device, rebound, &nextSession);
        if (result != VK_SUCCESS) {
            free(rebound);
            return result;
        }
        struct garnet_vt_dpb_image nextDpb = {0};
        result = garnet_vt_create_dpb(device, &nextProfile.info, nextCoded, pixelFormat, layers, false, &nextDpb);
        if (result != VK_SUCCESS) {
            garnet_vt_destroy_session(device, &nextSession);
            free(rebound);
            return result;
        }
        garnet_vt_destroy_dpb(device, dpb);
        garnet_vt_destroy_session(device, session);
        *session = nextSession;
        *dpb = nextDpb;
        *profile = nextProfile;
        profile->info.pNext = &profile->codec;
        garnet_vt_h264_copy_parameters(parameters, rebound);
        *h264Dpb = (struct garnet_vt_h264_dpb){0};
        *codedOut = nextCoded;
        if (initializedDpb) *initializedDpb = false;
        free(rebound);
        return VK_SUCCESS;
    }

    /* Reuse VkVideoSessionKHR when maxCodedExtent/DPB/profile fit; rebuild VkVideoSessionParametersKHR
     * directly because vkUpdateVideoSessionParametersKHR cannot replace an existing SPS/PPS ID. */
    VkVideoSessionParametersKHR nextParamsHandle = VK_NULL_HANDLE;
    PFN_vkDestroyVideoSessionParametersKHR destroyParams = NULL;
    if (needParamsRebuild) {
        PFN_vkCreateVideoSessionParametersKHR createParams =
            device->device && device->getDeviceProcAddr
                ? (PFN_vkCreateVideoSessionParametersKHR)device->getDeviceProcAddr(
                      device->device, "vkCreateVideoSessionParametersKHR")
                : NULL;
        destroyParams =
            device->device && device->getDeviceProcAddr
                ? (PFN_vkDestroyVideoSessionParametersKHR)device->getDeviceProcAddr(
                      device->device, "vkDestroyVideoSessionParametersKHR")
                : NULL;
        if (!createParams || !destroyParams) {
            free(rebound);
            return VK_ERROR_FEATURE_NOT_PRESENT;
        }
        const VkVideoSessionParametersCreateInfoKHR paramsInfo = {
            .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR,
            .pNext = &rebound->info,
            .videoSession = session->handle,
        };
        result = createParams(device->device, &paramsInfo, NULL, &nextParamsHandle);
        if (result != VK_SUCCESS) {
            free(rebound);
            return result;
        }
    }

    struct garnet_vt_dpb_image nextDpb = {0};
    if (needDpbRebuild) {
        result = garnet_vt_create_dpb(device, &nextProfile.info, nextCoded, pixelFormat, layers, false, &nextDpb);
        if (result != VK_SUCCESS) {
            if (nextParamsHandle) destroyParams(device->device, nextParamsHandle, NULL);
            free(rebound);
            return result;
        }
    }

    if (needParamsRebuild) {
        if (session->parameters) destroyParams(device->device, session->parameters, NULL);
        session->parameters = nextParamsHandle;
    }
    if (needDpbRebuild) {
        garnet_vt_destroy_dpb(device, dpb);
        *dpb = nextDpb;
        if (initializedDpb) *initializedDpb = false;
    }
    session->fullRange = rebound->spsList[0].pSequenceParameterSetVui &&
                         rebound->spsList[0].pSequenceParameterSetVui->flags.video_full_range_flag != 0;
    garnet_vt_h264_copy_parameters(parameters, rebound);
    if (needParamsRebuild || needDpbRebuild)
        *h264Dpb = (struct garnet_vt_h264_dpb){0};
    *codedOut = nextCoded;
    free(rebound);
    return VK_SUCCESS;
}

static void read_ref_list(struct rbsp *reader, uint32_t count) {
    if (!read_bits(reader, 1)) return;
    for (uint32_t index = 0; index <= count && !reader->invalid; ++index) {
        if (read_ue(reader, 3) == 3) return;
        read_ue(reader, UINT16_MAX);
    }
    reader->invalid = true;
}

static void read_weight_list(struct rbsp *reader, uint32_t count) {
    for (uint32_t index = 0; index < count; ++index) {
        if (read_bits(reader, 1)) {
            read_se(reader, -128, 127);
            read_se(reader, -128, 127);
        }
        if (read_bits(reader, 1)) {
            for (unsigned component = 0; component < 4; ++component) read_se(reader, -128, 127);
        }
    }
}

VkResult garnet_vt_h264_picture_init(const struct garnet_vt_h264_parameters *parameters, const uint8_t *bitstream,
                                    size_t bytes, const uint32_t *offsets, uint32_t slices,
                                    const struct garnet_vt_h264_order *previous, struct garnet_vt_h264_picture *picture) {
    *picture = (struct garnet_vt_h264_picture){0};
    if (!parameters || !bitstream || !offsets || !slices || offsets[0]) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const StdVideoH264SequenceParameterSet *sps = NULL;
    const StdVideoH264PictureParameterSet *pps = NULL;
    uint64_t macroblocks = 0;
    uint32_t previousMb = 0;
    for (uint32_t index = 0; index < slices; ++index) {
        const size_t start = offsets[index];
        const size_t end = index + 1 < slices ? offsets[index + 1] : bytes;
        if (end > bytes || end <= start || end - start < 6) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        const uint8_t *nal = bitstream + start;
        const unsigned nalType = nal[4] & 31u;
        const bool idr = nalType == 5, reference = (nal[4] & 0x60u) != 0;
        if (nal[0] || nal[1] || nal[2] || nal[3] != 1 || (nal[4] & 0x80u) || (nalType != 1 && !idr) || (idr && !reference))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        if (!idr && (!previous || !previous->initialized)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        struct rbsp reader = { .next = nal + 5, .remaining = end - start - 5 };
        const uint32_t firstMb = read_ue(&reader, UINT32_MAX);
        const uint32_t type = read_ue(&reader, 9) % 5;
        const uint32_t ppsId = read_ue(&reader, UINT8_MAX);
        if (reader.invalid) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        if (!index) {
            pps = garnet_vt_h264_find_pps(parameters, (uint8_t)ppsId);
            sps = pps ? garnet_vt_h264_find_sps(parameters, pps->seq_parameter_set_id) : NULL;
            if (!pps || !sps) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            macroblocks = (uint64_t)(sps->pic_width_in_mbs_minus1 + 1) * (sps->pic_height_in_map_units_minus1 + 1);
        } else if (ppsId != pps->pic_parameter_set_id) {
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        }
        const uint32_t frameNum = read_bits(&reader, sps->log2_max_frame_num_minus4 + 4);
        const uint32_t idrId = idr ? read_ue(&reader, UINT16_MAX) : 0;
        if ((index ? firstMb <= previousMb : firstMb != 0) || firstMb >= macroblocks || type > 2 ||
            (idr && (type != 2 || frameNum))) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        previousMb = firstMb;

        struct garnet_vt_h264_order order = idr ? (struct garnet_vt_h264_order){0} : *previous;
        const uint32_t maxFrameNum = 1u << (sps->log2_max_frame_num_minus4 + 4);
        if (!idr && frameNum < order.frameNum) {
            if (order.frameNumOffset > INT32_MAX - maxFrameNum) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            order.frameNumOffset += maxFrameNum;
        }
        order.frameNum = (uint16_t)frameNum;
        order.initialized = true;
        int64_t top = 0, bottom = 0;
        if (sps->pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_0) {
            const uint32_t pocBits = sps->log2_max_pic_order_cnt_lsb_minus4 + 4;
            const uint32_t lsb = read_bits(&reader, pocBits);
            const uint32_t maxLsb = 1u << pocBits;
            int64_t msb = order.picOrderMsb;
            if (!idr) {
                const int64_t delta = (int64_t)lsb - order.picOrderLsb;
                if (delta <= -(int64_t)(maxLsb / 2)) msb += maxLsb;
                if (delta > maxLsb / 2) msb -= maxLsb;
            }
            if (msb < INT32_MIN || msb > INT32_MAX) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            if (reference) {
                order.picOrderMsb = (int32_t)msb;
                order.picOrderLsb = lsb;
            }
            top = msb + lsb;
            bottom = top;
            if (pps->flags.bottom_field_pic_order_in_frame_present_flag) bottom += read_se(&reader, INT32_MIN, INT32_MAX);
        } else if (sps->pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_1) {
            const uint32_t cycle = sps->num_ref_frames_in_pic_order_cnt_cycle;
            if (cycle && !sps->pOffsetForRefFrame) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            uint32_t absoluteFrame = cycle ? order.frameNumOffset + frameNum : 0;
            if (absoluteFrame && !reference) --absoluteFrame;
            if (absoluteFrame) {
                const uint32_t repeat = (absoluteFrame - 1) / cycle;
                const uint32_t within = (absoluteFrame - 1) % cycle;
                for (uint32_t position = 0; position < cycle; ++position) {
                    const int64_t occurrences = repeat + (position <= within);
                    top += occurrences * sps->pOffsetForRefFrame[position];
                }
            }
            if (!reference) top += sps->offset_for_non_ref_pic;
            if (!sps->flags.delta_pic_order_always_zero_flag) top += read_se(&reader, INT32_MIN, INT32_MAX);
            bottom = top + sps->offset_for_top_to_bottom_field;
            if (!sps->flags.delta_pic_order_always_zero_flag && pps->flags.bottom_field_pic_order_in_frame_present_flag)
                bottom += read_se(&reader, INT32_MIN, INT32_MAX);
        } else if (!idr) {
            top = bottom = 2 * ((int64_t)order.frameNumOffset + frameNum) - !reference;
        }
        if (pps->flags.redundant_pic_cnt_present_flag && read_ue(&reader, 127))
            return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        if (type < 2) {
            const bool bidirectional = type == 1;
            if (bidirectional) read_bits(&reader, 1);
            uint32_t countL0 = pps->num_ref_idx_l0_default_active_minus1 + 1;
            uint32_t countL1 = pps->num_ref_idx_l1_default_active_minus1 + 1;
            if (read_bits(&reader, 1)) {
                countL0 = read_ue(&reader, 31) + 1;
                if (bidirectional) countL1 = read_ue(&reader, 31) + 1;
            }
            read_ref_list(&reader, countL0);
            if (bidirectional) read_ref_list(&reader, countL1);
            if (bidirectional ? pps->weighted_bipred_idc == STD_VIDEO_H264_WEIGHTED_BIPRED_IDC_EXPLICIT : pps->flags.weighted_pred_flag) {
                read_ue(&reader, 7);
                read_ue(&reader, 7);
                read_weight_list(&reader, countL0);
                if (bidirectional) read_weight_list(&reader, countL1);
            }
        }
        const bool adaptiveMarking = !idr && reference && read_bits(&reader, 1);
        struct garnet_vt_h264_marking marks[sizeof(picture->markings) / sizeof(picture->markings[0])];
        uint32_t markCount = 0;
        if (adaptiveMarking) {
            for (;;) {
                const uint32_t operation = read_ue(&reader, 6);
                if (!operation) break;
                if (markCount == sizeof(marks) / sizeof(marks[0])) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                struct garnet_vt_h264_marking mark = { .operation = (uint16_t)operation };
                if (operation == 1 || operation == 3) {
                    const uint32_t distance = read_ue(&reader, UINT16_MAX) + 1u;
                    mark.target = (uint16_t)((frameNum + maxFrameNum - distance % maxFrameNum) % maxFrameNum);
                } else if (operation == 2) {
                    mark.target = (uint16_t)read_ue(&reader, 15);
                } else if (operation == 4) {
                    mark.target = (uint16_t)read_ue(&reader, 16);
                }
                if (operation == 3 || operation == 6) mark.longTermIndex = (uint16_t)read_ue(&reader, 15);
                marks[markCount++] = mark;
            }
        }
        const bool noPriorOutput = idr && read_bits(&reader, 1);
        const bool longTermReference = idr && read_bits(&reader, 1);
        if (reader.invalid || top < INT32_MIN || top > INT32_MAX || bottom < INT32_MIN || bottom > INT32_MAX)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        if (index && (picture->std.flags.IdrPicFlag != idr || picture->std.flags.is_reference != reference ||
                      picture->std.frame_num != frameNum || picture->std.idr_pic_id != idrId || picture->std.PicOrderCnt[0] != top ||
                      picture->std.PicOrderCnt[1] != bottom || picture->noPriorOutput != noPriorOutput ||
                      picture->reference.flags.used_for_long_term_reference != longTermReference ||
                      picture->hasAdaptiveMarking != adaptiveMarking ||
                      picture->markingCount != markCount ||
                      (markCount && memcmp(picture->markings, marks, markCount * sizeof(marks[0])) != 0))) {
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        }
        if (!index) {
            picture->hasAdaptiveMarking = adaptiveMarking;
            picture->markingCount = markCount;
            if (markCount) memcpy(picture->markings, marks, markCount * sizeof(marks[0]));
        }
        picture->std.flags = (StdVideoDecodeH264PictureInfoFlags){ .is_intra = type == 2 && (!index || picture->std.flags.is_intra),
            .IdrPicFlag = idr, .is_reference = reference };
        picture->std.frame_num = (uint16_t)frameNum;
        picture->std.idr_pic_id = (uint16_t)idrId;
        picture->std.PicOrderCnt[0] = (int32_t)top;
        picture->std.PicOrderCnt[1] = (int32_t)bottom;
        picture->noPriorOutput = noPriorOutput;
        picture->reference.flags.used_for_long_term_reference = longTermReference;
        picture->order = order;
    }
    picture->std.seq_parameter_set_id = sps->seq_parameter_set_id;
    picture->std.pic_parameter_set_id = pps->pic_parameter_set_id;
    picture->reference.FrameNum = picture->std.frame_num;
    picture->reference.PicOrderCnt[0] = picture->std.PicOrderCnt[0];
    picture->reference.PicOrderCnt[1] = picture->std.PicOrderCnt[1];
    picture->picture = (VkVideoDecodeH264PictureInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR,
        .pStdPictureInfo = &picture->std, .sliceCount = slices, .pSliceOffsets = offsets };
    picture->dpb = (VkVideoDecodeH264DpbSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR,
        .pStdReferenceInfo = &picture->reference };
    return VK_SUCCESS;
}

static void h264_unmark(struct garnet_vt_h264_dpb *dpb, uint32_t slot) {
    dpb->active &= ~(1u << slot);
    dpb->references[slot] = (StdVideoDecodeH264ReferenceInfo){0};
}

/* The active slot that holds a short-term frame_num or a LongTermFrameIdx, or UINT32_MAX. */
static uint32_t h264_find_reference(const struct garnet_vt_h264_dpb *dpb, uint32_t maxRefs, bool longTerm,
                                    uint32_t number) {
    for (uint32_t slot = 0; slot <= maxRefs; ++slot)
        if ((dpb->active & (1u << slot)) &&
            (dpb->references[slot].flags.used_for_long_term_reference != 0) == longTerm &&
            dpb->references[slot].FrameNum == number)
            return slot;
    return UINT32_MAX;
}

/* H.264 8.2.5.3: when the DPB is full, drop the short-term reference with the oldest frame_num. */
static bool h264_slide_window(struct garnet_vt_h264_dpb *dpb, uint32_t maxRefs, uint32_t frameNum,
                              uint32_t maxFrameNum) {
    if ((uint32_t)__builtin_popcount(dpb->active) < maxRefs) return true;
    uint32_t oldest = UINT32_MAX;
    uint32_t age = 0;
    for (uint32_t index = 0; index <= maxRefs; ++index) {
        if (!(dpb->active & (1u << index)) || dpb->references[index].flags.used_for_long_term_reference) continue;
        const uint32_t difference = (frameNum + maxFrameNum - dpb->references[index].FrameNum) % maxFrameNum;
        if (difference > age) {
            oldest = index;
            age = difference;
        }
    }
    if (oldest == UINT32_MAX) return false;
    h264_unmark(dpb, oldest);
    return true;
}

/* H.264 8.2.5.2: a stream that allows gaps in frame_num may leave out frames, for example a dropped temporal
 * layer. Each missing frame still takes its place in the DPB, marked "non-existing", so that reference
 * numbering and the sliding window stay in step with the encoder. */
static bool h264_fill_frame_num_gap(const StdVideoH264SequenceParameterSet *sps,
                                    const struct garnet_vt_h264_picture *frame, struct garnet_vt_h264_dpb *dpb) {
    const uint32_t maxRefs = sps->max_num_ref_frames;
    if (!sps->flags.gaps_in_frame_num_value_allowed_flag || !maxRefs || frame->std.flags.IdrPicFlag) return true;
    const uint32_t maxFrameNum = 1u << (sps->log2_max_frame_num_minus4 + 4u);
    const uint32_t frameNum = frame->std.frame_num;
    const uint32_t step = (frameNum + maxFrameNum - dpb->lastReference) % maxFrameNum;
    if (step <= 1u) return true;
    /* Only the last maxRefs missing frames can still be in the window. */
    for (uint32_t back = step - 1u < maxRefs ? step - 1u : maxRefs; back; --back) {
        const uint32_t missing = (frameNum + maxFrameNum - back) % maxFrameNum;
        if (!h264_slide_window(dpb, maxRefs, missing, maxFrameNum)) return false;
        const uint32_t slot = (uint32_t)__builtin_ctz(~dpb->active);
        dpb->active |= 1u << slot;
        dpb->references[slot] = (StdVideoDecodeH264ReferenceInfo){
            .flags = { .is_non_existing = 1 }, .FrameNum = (uint16_t)missing,
        };
        dpb->lastReference = (uint16_t)missing;
    }
    return true;
}

/* H.264 8.2.5.4: adaptive marking replaces the sliding window. */
static void h264_adaptive_marking(struct garnet_vt_h264_dpb *next, uint32_t maxRefs, uint32_t slot,
                                  const struct garnet_vt_h264_picture *frame) {
    StdVideoDecodeH264ReferenceInfo current = frame->reference;
    for (uint32_t index = 0; index < frame->markingCount; ++index) {
        const struct garnet_vt_h264_marking *mark = &frame->markings[index];
        const bool assigns = mark->operation == 3 || mark->operation == 6;
        uint32_t found = UINT32_MAX;
        if (mark->operation == 1 || mark->operation == 3) found = h264_find_reference(next, maxRefs, false, mark->target);
        if (mark->operation == 2) found = h264_find_reference(next, maxRefs, true, mark->target);
        if (assigns) {
            const uint32_t owner = h264_find_reference(next, maxRefs, true, mark->longTermIndex);
            if (owner != UINT32_MAX) h264_unmark(next, owner);
        }
        switch (mark->operation) {
        case 1:
        case 2:
            if (found != UINT32_MAX) h264_unmark(next, found);
            break;
        case 3:
            if (found == UINT32_MAX) break;
            next->references[found].flags.used_for_long_term_reference = 1;
            next->references[found].FrameNum = mark->longTermIndex;
            break;
        case 4:
            for (uint32_t other = 0; other <= maxRefs; ++other)
                if ((next->active & (1u << other)) && next->references[other].flags.used_for_long_term_reference &&
                    next->references[other].FrameNum >= mark->target)
                    h264_unmark(next, other);
            break;
        case 5: {
            /* Everything before this frame is gone, and it counts as frame_num 0 from here on. */
            const int32_t base = current.PicOrderCnt[0] < current.PicOrderCnt[1] ? current.PicOrderCnt[0]
                                                                                 : current.PicOrderCnt[1];
            for (uint32_t other = 0; other <= maxRefs; ++other) h264_unmark(next, other);
            current.FrameNum = 0;
            current.PicOrderCnt[0] = (int32_t)((int64_t)current.PicOrderCnt[0] - base);
            current.PicOrderCnt[1] = (int32_t)((int64_t)current.PicOrderCnt[1] - base);
            next->order = (struct garnet_vt_h264_order){
                .picOrderLsb = (uint32_t)current.PicOrderCnt[0], .initialized = true,
            };
            next->lastReference = 0;
            break;
        }
        case 6:
            current.flags.used_for_long_term_reference = 1;
            current.FrameNum = mark->longTermIndex;
            break;
        }
    }
    next->references[slot] = current;
}

/* "state" already holds the frames that a gap in frame_num left out. */
static VkResult h264_update_dpb(const StdVideoH264SequenceParameterSet *activeSps,
                                const struct garnet_vt_h264_picture *frame,
                                const struct garnet_vt_h264_dpb *state,
                                bool reset, uint32_t active, uint32_t slot,
                                struct garnet_vt_h264_dpb *nextOut) {
    const uint32_t maxRefs = activeSps->max_num_ref_frames;
    struct garnet_vt_h264_dpb next;
    if (reset) memset(&next, 0, sizeof(next));
    else next = *state;
    next.order = frame->order;
    next.active = active;
    if (maxRefs && frame->std.flags.is_reference) {
        const uint32_t maxFrameNum = 1u << (activeSps->log2_max_frame_num_minus4 + 4u);
        const uint32_t frameNum = frame->std.frame_num;
        if (!reset && frameNum != (state->lastReference + 1u) % maxFrameNum)
            return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        next.references[slot] = frame->reference;
        next.lastReference = frame->std.frame_num;
        if (frame->hasAdaptiveMarking) {
            h264_adaptive_marking(&next, maxRefs, slot, frame);
            if ((uint32_t)__builtin_popcount(next.active) >= maxRefs)
                return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        } else if (!h264_slide_window(&next, maxRefs, frameNum, maxFrameNum)) {
            return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        }
        next.active |= 1u << slot;
    }
    next.hasLastSetupSlot = true;
    next.lastSetupSlot = (uint8_t)slot;
    *nextOut = next;
    return VK_SUCCESS;
}

VkResult garnet_vt_record_h264(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                              const struct garnet_vt_h264_parameters *parameters, VkCommandBuffer commands,
                              const struct garnet_vt_bitstream *bitstream, size_t bytes, const uint32_t *offsets,
                              uint32_t slices, const VkVideoPictureResourceInfoKHR *destination,
                              const VkVideoPictureResourceInfoKHR *slots, const struct garnet_vt_h264_dpb *state,
                              struct garnet_vt_h264_dpb *pending) {
    if (session->operation != VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    const VkDeviceSize alignment = session->bitstreamSizeAlignment;
    if (!alignment || !bitstream->buffer || !bytes || bytes > bitstream->bytes || !bitstream->mapping ||
        !destination || !destination->imageViewBinding || !slots || state == pending)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const VkDeviceSize remainder = bytes % alignment;
    const VkDeviceSize padding = remainder ? alignment - remainder : 0;
    if (padding > SIZE_MAX - bytes || padding > bitstream->bytes - bytes) return VK_INCOMPLETE;
    struct garnet_vt_h264_picture frame;
    const VkResult parsed = garnet_vt_h264_picture_init(parameters, bitstream->mapping, bytes, offsets, slices, &state->order, &frame);
    if (parsed != VK_SUCCESS) return parsed;
    const StdVideoH264SequenceParameterSet *activeSps = garnet_vt_h264_find_sps(parameters, frame.std.seq_parameter_set_id);
    if (!activeSps) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const uint32_t maxRefs = activeSps->max_num_ref_frames;
    const bool reset = frame.std.flags.IdrPicFlag;
    struct garnet_vt_h264_dpb filled = *state;
    if (!h264_fill_frame_num_gap(activeSps, &frame, &filled)) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    state = &filled;
    const uint32_t active = reset ? 0 : state->active;
    if (active >> (maxRefs + 1) || (uint32_t)__builtin_popcount(active) > maxRefs || (!frame.std.flags.is_intra && !active))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const uint32_t slot = (uint32_t)__builtin_ctz(~active);
    if (!slots[slot].imageViewBinding) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    struct garnet_vt_h264_dpb next;
    const VkResult dpbRes = h264_update_dpb(activeSps, &frame, state, reset, active, slot, &next);
    if (dpbRes != VK_SUCCESS) return dpbRes;

    VkVideoDecodeH264DpbSlotInfoKHR h264Refs[16];
    VkVideoReferenceSlotInfoKHR references[17];
    uint32_t count = 0;
    for (uint32_t index = 0; index <= maxRefs; ++index) {
        if (!(active & (1u << index))) continue;
        if (!slots[index].imageViewBinding) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        h264Refs[count] = (VkVideoDecodeH264DpbSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR,
            .pStdReferenceInfo = &state->references[index] };
        references[count] = (VkVideoReferenceSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
            .pNext = &h264Refs[count], .slotIndex = (int32_t)index, .pPictureResource = &slots[index] };
        ++count;
    }
    const VkVideoReferenceSlotInfoKHR setup = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, .pNext = &frame.dpb, .slotIndex = (int32_t)slot,
        .pPictureResource = &slots[slot],
    };
    references[count] = (VkVideoReferenceSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
        .slotIndex = -1, .pPictureResource = &slots[slot] };
    const VkVideoBeginCodingInfoKHR begin = { .sType = VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR,
        .referenceSlotCount = count + 1, .pReferenceSlots = references };
    const VkVideoCodingControlInfoKHR control = { .sType = VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR,
        .flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR };
    const VkVideoDecodeInfoKHR picture = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR, .pNext = &frame.picture, .srcBuffer = bitstream->buffer,
        .srcBufferRange = bytes + padding, .dstPictureResource = *destination, .pSetupReferenceSlot = &setup,
        .referenceSlotCount = count, .pReferenceSlots = count ? references : NULL,
    };
    memset((uint8_t *)bitstream->mapping + bytes, 0, padding);
    const VkResult result = garnet_vt_record_picture(device, session, commands, &begin, reset ? &control : NULL, &picture, VK_NULL_HANDLE);
    if (result == VK_SUCCESS) *pending = next;
    return result;
}

void garnet_vt_h264_dpb_clear_slot(struct garnet_vt_h264_dpb *dpb, int32_t slot) {
    if (!dpb || slot < 0 || slot >= 17) return;
    dpb->active &= ~(1u << (unsigned)slot);
    dpb->references[slot] = (StdVideoDecodeH264ReferenceInfo){0};
    if (dpb->hasLastSetupSlot && dpb->lastSetupSlot == (uint8_t)slot)
        dpb->hasLastSetupSlot = false;
}

static void garnet_vt_h264_derive_scaling(const StdVideoH264SequenceParameterSet *sps,
                                          const StdVideoH264PictureParameterSet *pps,
                                          uint8_t out4x4[6][16], uint8_t out8x8[2][64]) {
    const StdVideoH264ScalingLists *lists = NULL;
    if (pps->flags.pic_scaling_matrix_present_flag && pps->pScalingLists)
        lists = pps->pScalingLists;
    else if (sps->flags.seq_scaling_matrix_present_flag && sps->pScalingLists)
        lists = sps->pScalingLists;

    if (!lists) {
        memset(out4x4, 16, 6u * 16u);
        memset(out8x8, 16, 2u * 64u);
        return;
    }

    for (unsigned i = 0; i < 6u; ++i) {
        if (lists->use_default_scaling_matrix_mask & (1u << i))
            memcpy(out4x4[i], i < 3u ? h264Default4x4Intra : h264Default4x4Inter, 16u);
        else
            memcpy(out4x4[i], lists->ScalingList4x4[i], 16u);
    }
    for (unsigned i = 0; i < 2u; ++i) {
        if (lists->use_default_scaling_matrix_mask & (1u << (6u + i)))
            memcpy(out8x8[i], i == 0u ? h264Default8x8Intra : h264Default8x8Inter, 64u);
        else
            memcpy(out8x8[i], lists->ScalingList8x8[i], 64u);
    }
}

VkResult garnet_vt_h264_plan_frame(const struct garnet_vt_h264_parameters *parameters,
                                   const uint8_t *bitstream, size_t bytes,
                                   const uint32_t *offsets, uint32_t slices,
                                   const struct garnet_vt_h264_dpb *state,
                                   struct garnet_vt_h264_native_plan *plan) {
    if (!parameters || !bitstream || !bytes || !offsets || !slices || !state || !plan)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    memset(plan, 0, sizeof(*plan));
    const VkResult parsed = garnet_vt_h264_picture_init(parameters, bitstream, bytes, offsets, slices,
                                                        &state->order, &plan->picture);
    if (parsed != VK_SUCCESS) return parsed;
    const StdVideoH264SequenceParameterSet *activeSps =
        garnet_vt_h264_find_sps(parameters, plan->picture.std.seq_parameter_set_id);
    const StdVideoH264PictureParameterSet *activePps =
        garnet_vt_h264_find_pps(parameters, plan->picture.std.pic_parameter_set_id);
    if (!activeSps || !activePps) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const uint32_t maxRefs = activeSps->max_num_ref_frames;
    if (maxRefs > 16u) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const bool reset = plan->picture.std.flags.IdrPicFlag != 0;
    struct garnet_vt_h264_dpb filled = *state;
    if (!h264_fill_frame_num_gap(activeSps, &plan->picture, &filled))
        return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    state = &filled;
    const uint32_t active = reset ? 0u : state->active;
    if ((active >> (maxRefs + 1u)) || (uint32_t)__builtin_popcount(active) > maxRefs ||
        (!plan->picture.std.flags.is_intra && !active))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const uint32_t slot = (uint32_t)__builtin_ctz(~active);
    if (slot > maxRefs || slot >= 17u) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    struct garnet_vt_h264_dpb next;
    const VkResult dpbRes = h264_update_dpb(activeSps, &plan->picture, state, reset, active, slot, &next);
    if (dpbRes != VK_SUCCESS) return dpbRes;

    uint32_t refCount = 0;
    for (uint32_t index = 0; index <= maxRefs; ++index) {
        if (!(active & (1u << index))) continue;
        if (refCount >= 16u) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        plan->refSlots[refCount] = index;
        plan->refInfos[refCount] = state->references[index];
        ++refCount;
    }

    plan->sps = activeSps;
    plan->pps = activePps;
    plan->setupSlot = slot;
    plan->refCount = refCount;
    plan->reset = reset;
    plan->nextDpb = next;
    garnet_vt_h264_derive_scaling(activeSps, activePps, plan->scaling4x4, plan->scaling8x8);
    return VK_SUCCESS;
}
