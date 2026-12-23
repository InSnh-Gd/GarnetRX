#include "garnet_vt_av1.h"
#include "garnet_vt_av1_bits.h"

#include <string.h>

static unsigned av1_uvlc(struct av1_bits *reader) {
    unsigned leading = 0;
    while (!av1_read(reader, 1)) {
        if (reader->invalid || ++leading == 32) {
            reader->invalid = true;
            return 0;
        }
    }
    return (1u << leading) - 1 + av1_read(reader, leading);
}

static VkResult read_sequence(struct garnet_vt_av1_parameters *parameters, const uint8_t *data, size_t bytes,
                              const uint8_t config[4]) {
    struct av1_bits reader = { .data = data, .bits = bytes * 8 };
    StdVideoAV1SequenceHeader *seq = &parameters->sequence;
    StdVideoAV1ColorConfig *color = &parameters->color;
    StdVideoAV1TimingInfo *timing = &parameters->timing;
    seq->seq_profile = av1_read(&reader, 3);
    if (seq->seq_profile != STD_VIDEO_AV1_PROFILE_MAIN &&
        seq->seq_profile != STD_VIDEO_AV1_PROFILE_PROFESSIONAL)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    seq->flags.still_picture = av1_read(&reader, 1);
    seq->flags.reduced_still_picture_header = av1_read(&reader, 1);
    const bool reduced = seq->flags.reduced_still_picture_header;
    if (reduced && !seq->flags.still_picture) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    unsigned delayBits = 0;
    if (!reduced) {
        seq->flags.timing_info_present_flag = av1_read(&reader, 1);
        if (seq->flags.timing_info_present_flag) {
            timing->num_units_in_display_tick = av1_read(&reader, 32);
            timing->time_scale = av1_read(&reader, 32);
            timing->flags.equal_picture_interval = av1_read(&reader, 1);
            if (timing->flags.equal_picture_interval) timing->num_ticks_per_picture_minus_1 = av1_uvlc(&reader);
            if (!timing->num_units_in_display_tick || !timing->time_scale) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            seq->pTimingInfo = timing;
            if (av1_read(&reader, 1)) {
                parameters->decoderModel = true;
                delayBits = av1_read(&reader, 5) + 1;
                av1_read(&reader, 32);
                parameters->bufferRemovalTimeLengthMinus1 = (uint8_t)av1_read(&reader, 5);
                parameters->framePresentationTimeLengthMinus1 = (uint8_t)av1_read(&reader, 5);
            }
        }
        seq->flags.initial_display_delay_present_flag = av1_read(&reader, 1);
        const unsigned opCount = av1_read(&reader, 5) + 1u;
        parameters->operatingPointsCntMinus1 = (uint8_t)(opCount - 1u);
        for (unsigned op = 0; op < opCount; ++op) {
            parameters->operatingPointIdc[op] = (uint16_t)av1_read(&reader, 12);
            const unsigned level = av1_read(&reader, 5);
            const unsigned tier = level > 7 ? av1_read(&reader, 1) : 0;
            if (op == 0 && ((level > 23 && level != 31) || (config && (level != (config[1] & 31u) || tier != config[2] >> 7))))
                return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            if (delayBits && av1_read(&reader, 1)) {
                parameters->opDecoderModelMask |= 1u << op;
                av1_read(&reader, delayBits);
                av1_read(&reader, delayBits);
                av1_read(&reader, 1);
            }
            if (seq->flags.initial_display_delay_present_flag && av1_read(&reader, 1)) av1_read(&reader, 4);
        }
    } else {
        const unsigned level = av1_read(&reader, 5);
        if ((level > 23 && level != 31) || (config && (level != (config[1] & 31u) || (config[2] >> 7))))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    }
    seq->frame_width_bits_minus_1 = av1_read(&reader, 4);
    seq->frame_height_bits_minus_1 = av1_read(&reader, 4);
    seq->max_frame_width_minus_1 = av1_read(&reader, seq->frame_width_bits_minus_1 + 1);
    seq->max_frame_height_minus_1 = av1_read(&reader, seq->frame_height_bits_minus_1 + 1);
    if (!reduced) seq->flags.frame_id_numbers_present_flag = av1_read(&reader, 1);
    if (seq->flags.frame_id_numbers_present_flag) {
        seq->delta_frame_id_length_minus_2 = av1_read(&reader, 4);
        seq->additional_frame_id_length_minus_1 = av1_read(&reader, 3);
        if (seq->delta_frame_id_length_minus_2 + seq->additional_frame_id_length_minus_1 > 13)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    }

    seq->flags.use_128x128_superblock = av1_read(&reader, 1);
    seq->flags.enable_filter_intra = av1_read(&reader, 1);
    seq->flags.enable_intra_edge_filter = av1_read(&reader, 1);
    seq->seq_force_screen_content_tools = seq->seq_force_integer_mv = 2;
    if (!reduced) {
        seq->flags.enable_interintra_compound = av1_read(&reader, 1);
        seq->flags.enable_masked_compound = av1_read(&reader, 1);
        seq->flags.enable_warped_motion = av1_read(&reader, 1);
        seq->flags.enable_dual_filter = av1_read(&reader, 1);
        seq->flags.enable_order_hint = av1_read(&reader, 1);
        if (seq->flags.enable_order_hint) {
            seq->flags.enable_jnt_comp = av1_read(&reader, 1);
            seq->flags.enable_ref_frame_mvs = av1_read(&reader, 1);
        }
        if (!av1_read(&reader, 1)) seq->seq_force_screen_content_tools = av1_read(&reader, 1);
        if (seq->seq_force_screen_content_tools && !av1_read(&reader, 1)) seq->seq_force_integer_mv = av1_read(&reader, 1);
        if (seq->flags.enable_order_hint) seq->order_hint_bits_minus_1 = av1_read(&reader, 3);
    }
    seq->flags.enable_superres = av1_read(&reader, 1);
    seq->flags.enable_cdef = av1_read(&reader, 1);
    seq->flags.enable_restoration = av1_read(&reader, 1);
    const unsigned highBitdepth = av1_read(&reader, 1);
    if (seq->seq_profile == STD_VIDEO_AV1_PROFILE_PROFESSIONAL) {
        if (!highBitdepth) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
        color->BitDepth = av1_read(&reader, 1) ? 12 : 10;
    } else {
        color->BitDepth = highBitdepth ? 10 : 8;
    }
    if (av1_read(&reader, 1)) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    color->flags.color_description_present_flag = av1_read(&reader, 1);
    if (color->flags.color_description_present_flag) {
        color->color_primaries = av1_read(&reader, 8);
        color->transfer_characteristics = av1_read(&reader, 8);
        color->matrix_coefficients = av1_read(&reader, 8);
    } else {
        color->color_primaries = STD_VIDEO_AV1_COLOR_PRIMARIES_UNSPECIFIED;
        color->transfer_characteristics = STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_UNSPECIFIED;
        color->matrix_coefficients = STD_VIDEO_AV1_MATRIX_COEFFICIENTS_UNSPECIFIED;
    }
    if (color->matrix_coefficients == STD_VIDEO_AV1_MATRIX_COEFFICIENTS_IDENTITY)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    color->flags.color_range = av1_read(&reader, 1);
    if (seq->seq_profile == STD_VIDEO_AV1_PROFILE_PROFESSIONAL) {
        if (color->BitDepth != 12) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
        color->subsampling_x = av1_read(&reader, 1);
        color->subsampling_y = color->subsampling_x ? av1_read(&reader, 1) : 0;
        if (!color->subsampling_x || !color->subsampling_y)
            return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    } else {
        color->subsampling_x = color->subsampling_y = 1;
    }
    color->chroma_sample_position = av1_read(&reader, 2);
    color->flags.separate_uv_delta_q = av1_read(&reader, 1);
    seq->flags.film_grain_params_present = av1_read(&reader, 1);
    if (color->chroma_sample_position == STD_VIDEO_AV1_CHROMA_SAMPLE_POSITION_RESERVED ||
        (config && ((seq->seq_profile != (config[1] >> 5)) ||
                    color->chroma_sample_position != (config[2] & 3u) ||
                    (color->BitDepth >= 10) != !!(config[2] & 0x40u) ||
                    (color->BitDepth == 12) != !!(config[2] & 0x20u))) ||
        av1_read(&reader, 1) != 1 || reader.bits - reader.index > 7 || av1_read(&reader, reader.bits - reader.index) || reader.invalid)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    seq->pColorConfig = color;
    return VK_SUCCESS;
}

void garnet_vt_av1_rebind_parameters(struct garnet_vt_av1_parameters *parameters) {
    parameters->sequence.pColorConfig = &parameters->color;
    parameters->sequence.pTimingInfo = parameters->sequence.flags.timing_info_present_flag ? &parameters->timing : NULL;
    parameters->info = (VkVideoDecodeAV1SessionParametersCreateInfoKHR){
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_SESSION_PARAMETERS_CREATE_INFO_KHR,
        .pStdSequenceHeader = &parameters->sequence,
    };
}

VkResult garnet_vt_av1_parse_sequence(struct garnet_vt_av1_parameters *parameters, const uint8_t *payload, size_t bytes) {
    *parameters = (struct garnet_vt_av1_parameters){0};
    if (!payload || !bytes || bytes > sizeof(parameters->sequencePayload))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const VkResult result = read_sequence(parameters, payload, bytes, NULL);
    if (result != VK_SUCCESS) return result;
    memcpy(parameters->sequencePayload, payload, bytes);
    parameters->sequenceBytes = (uint16_t)bytes;
    garnet_vt_av1_rebind_parameters(parameters);
    return VK_SUCCESS;
}

VkResult garnet_vt_av1_replace_parameters(const struct garnet_video_device *device, struct garnet_vt_session *session,
                                          struct garnet_vt_av1_parameters *parameters, const uint8_t *payload, size_t bytes) {
    if (!device || !device->device || !device->getDeviceProcAddr || !session || !session->handle ||
        session->operation != VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR || !parameters)
        return VK_ERROR_INITIALIZATION_FAILED;
    struct garnet_vt_av1_parameters next;
    const VkResult parsed = garnet_vt_av1_parse_sequence(&next, payload, bytes);
    if (parsed != VK_SUCCESS) return parsed;
    PFN_vkCreateVideoSessionParametersKHR createParameters = (PFN_vkCreateVideoSessionParametersKHR)
        device->getDeviceProcAddr(device->device, "vkCreateVideoSessionParametersKHR");
    PFN_vkDestroyVideoSessionParametersKHR destroyParameters = (PFN_vkDestroyVideoSessionParametersKHR)
        device->getDeviceProcAddr(device->device, "vkDestroyVideoSessionParametersKHR");
    if (!createParameters || !destroyParameters) return VK_ERROR_FEATURE_NOT_PRESENT;
    const VkVideoSessionParametersCreateInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR,
        .pNext = &next.info,
        .videoSession = session->handle,
    };
    VkVideoSessionParametersKHR handle = VK_NULL_HANDLE;
    const VkResult created = createParameters(device->device, &info, NULL, &handle);
    if (created != VK_SUCCESS) return created;
    if (session->parameters) destroyParameters(device->device, session->parameters, NULL);
    session->parameters = handle;
    *parameters = next;
    garnet_vt_av1_rebind_parameters(parameters);
    return VK_SUCCESS;
}

VkResult garnet_vt_av1_config(struct garnet_vt_av1_parameters *parameters, const uint8_t *configuration, size_t bytes) {
    *parameters = (struct garnet_vt_av1_parameters){0};
    if (!configuration || bytes < 6 || bytes > UINT32_MAX || configuration[0] != 0x81 || (configuration[3] & 0xe0u))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const unsigned cfgProfile = configuration[1] >> 5;
    const bool validMain420 = cfgProfile == STD_VIDEO_AV1_PROFILE_MAIN && (configuration[2] & 0x3cu) == 0x0c;
    const bool validProf12 = cfgProfile == STD_VIDEO_AV1_PROFILE_PROFESSIONAL && (configuration[2] & 0x7cu) == 0x6c;
    if (!validMain420 && !validProf12)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    size_t cursor = 4;
    bool haveSequence = false;
    while (cursor < bytes) {
        const unsigned header = configuration[cursor++];
        if ((header & 0x81u) || !(header & 0x02u)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        const unsigned type = (header >> 3) & 15u;
        if (header & 0x04u) {
            if (cursor == bytes) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            ++cursor;
        }
        uint64_t payload = 0;
        for (unsigned shift = 0;; shift += 7) {
            if (cursor == bytes || shift == 56) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            const unsigned byte = configuration[cursor++];
            payload |= (uint64_t)(byte & 127u) << shift;
            if (!(byte & 128u)) break;
        }
        if (payload > bytes - cursor) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        if (type == 1 && !haveSequence && payload <= 256) {
            const VkResult result = read_sequence(parameters, configuration + cursor, payload, configuration);
            if (result != VK_SUCCESS) return result;
            memcpy(parameters->sequencePayload, configuration + cursor, payload);
            parameters->sequenceBytes = payload;
            haveSequence = true;
        } else if (type != 5 && type != 15 && !garnet_vt_av1_obu_reserved(type)) {
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        }
        cursor += payload;
    }
    if (!haveSequence) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    parameters->info = (VkVideoDecodeAV1SessionParametersCreateInfoKHR){
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_SESSION_PARAMETERS_CREATE_INFO_KHR,
        .pStdSequenceHeader = &parameters->sequence,
    };
    return VK_SUCCESS;
}

VkResult garnet_vt_av1_decode_session(const struct garnet_video_device *device,
                                     const struct garnet_vt_av1_parameters *parameters, struct garnet_vt_session *session) {
    *session = (struct garnet_vt_session){0};
    struct garnet_vt_profile profile;
    VkResult result = garnet_vt_init_profile(&profile, 'av01', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
        VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, parameters->color.BitDepth, STD_VIDEO_H264_PROFILE_IDC_INVALID, false);
    if (result != VK_SUCCESS) return result;
    profile.codec.decodeAV1.filmGrainSupport = parameters->sequence.flags.film_grain_params_present;
    const VkFormat primaryPixel =
        parameters->color.BitDepth == 12 ? VK_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16 :
        parameters->color.BitDepth == 10 ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 :
                                           VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    VkVideoSessionCreateInfoKHR info = { .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR,
        .queueFamilyIndex = device->videoFamily, .pVideoProfile = &profile.info,
        .pictureFormat = primaryPixel, .referencePictureFormat = primaryPixel,
        .maxCodedExtent = {parameters->sequence.max_frame_width_minus_1 + 1u, parameters->sequence.max_frame_height_minus_1 + 1u},
        .maxDpbSlots = STD_VIDEO_AV1_NUM_REF_FRAMES + 1, .maxActiveReferencePictures = STD_VIDEO_AV1_REFS_PER_FRAME,
    };
    result = garnet_vt_create_session(device, &info, &parameters->info, session);
    if (result == VK_ERROR_FORMAT_NOT_SUPPORTED && parameters->color.BitDepth == 12) {
        info.pictureFormat = VK_FORMAT_G16_B16R16_2PLANE_420_UNORM;
        info.referencePictureFormat = VK_FORMAT_G16_B16R16_2PLANE_420_UNORM;
        result = garnet_vt_create_session(device, &info, &parameters->info, session);
    }
    if (result == VK_SUCCESS) {
        session->bitDepth = parameters->color.BitDepth;
        session->fullRange = parameters->color.flags.color_range;
    }
    return result;
}
