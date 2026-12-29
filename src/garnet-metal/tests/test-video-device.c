#include <assert.h>
#include <string.h>

#include "../../garnet-vt/garnet_vt_av1.h"
#include "../../garnet-vt/garnet_vt_import.h"
#include "../../garnet-vt/garnet_vt_images.h"
#include "../../garnet-vt/garnet_vt_device.h"
#include "../../garnet-vt/garnet_vt_h264.h"
#include "../../garnet-vt/garnet_vt_h264_encode.h"
#include "../../garnet-vt/garnet_vt_h265_encode.h"
#include "../../garnet-vt/garnet_vt_h265.h"
#include "../../garnet-vt/garnet_vt_av1_encode.h"
#include "../../garnet-vt/garnet_vt_av1_decode.h"
#include "../../garnet-vt/garnet_vt_nal.h"
#include "../../garnet-vt/garnet_vt_session.h"
#include "../../garnet-vt/garnet_vt_vp9.h"
#include "garnet_video_plan.h"

static bool read_nal_sample(const void *sample, size_t offset, void *output, size_t length) {
    memcpy(output, (const uint8_t *)sample + offset, length);
    return true;
}

static bool read_oversized_slice(const void *sample, size_t offset, void *output, size_t length) {
    assert(offset <= 5 && length <= 5 - offset);
    return read_nal_sample(sample, offset, output, length);
}

static void test_nal_sample(void) {
    const uint8_t avc[] = {0, 2, 0x09, 0xf0, 0, 2, 0x65, 0x88, 0, 3, 0x65, 0x11, 0x22};
    const uint8_t expected[] = {0, 0, 0, 1, 0x65, 0x88, 0, 0, 0, 1, 0x65, 0x11, 0x22};
    uint8_t bitstream[sizeof(expected)];
    uint32_t offsets[2] = {0};
    uint32_t slices;
    size_t bytes;
    assert(garnet_vt_pack_nal_sample('avc1', 2, read_nal_sample, avc, sizeof(avc), bitstream, sizeof(bitstream), offsets, 2,
                                     &bytes, &slices) == VK_SUCCESS);
    assert(bytes == sizeof(expected) && slices == 2 && offsets[0] == 0 && offsets[1] == 6 &&
           !memcmp(bitstream, expected, sizeof(expected)));

    assert(garnet_vt_pack_nal_sample('avc1', 2, read_nal_sample, avc, sizeof(avc) - 1, bitstream, sizeof(bitstream), offsets, 2,
                                     &bytes, &slices) != VK_SUCCESS && !bytes && !slices);
    assert(garnet_vt_pack_nal_sample('avc1', 2, read_nal_sample, avc, sizeof(avc), bitstream, sizeof(bitstream), offsets, 1,
                                     &bytes, &slices) == VK_INCOMPLETE && !bytes && !slices);
    assert(garnet_vt_pack_nal_sample('avc1', 2, read_nal_sample, avc, sizeof(avc), bitstream, sizeof(bitstream) - 1, offsets, 2,
                                     &bytes, &slices) == VK_INCOMPLETE && !bytes && !slices);
    const uint8_t largeSlice[] = {0x40, 0, 0, 0, 0x65};
    assert(garnet_vt_pack_nal_sample('avc1', 4, read_oversized_slice, largeSlice, 4 + (1u << 30), bitstream,
                                     sizeof(bitstream), offsets, 2, &bytes, &slices) == VK_INCOMPLETE && !bytes && !slices);

    const uint8_t hevc[] = {0, 0, 0, 3, 0x26, 1, 0x80};
    assert(garnet_vt_pack_nal_sample('hvc1', 4, read_nal_sample, hevc, sizeof(hevc), bitstream, sizeof(bitstream), offsets, 2,
                                     &bytes, &slices) == VK_SUCCESS);
    assert(bytes == sizeof(hevc) && slices == 1 && offsets[0] == 0 && bitstream[3] == 1 && bitstream[4] == 0x26);
    const uint8_t inBandVps[] = {3, 0x40, 1, 0x80};
    assert(garnet_vt_pack_nal_sample('hvc1', 1, read_nal_sample, inBandVps, sizeof(inBandVps), bitstream, sizeof(bitstream), offsets, 2,
                                     &bytes, &slices) != VK_SUCCESS && !bytes && !slices);

    const uint8_t annexB[] = {0, 0, 0, 1, 0x09, 0xf0, 0, 0, 1, 0x65, 0x88, 0x99, 0, 0};
    const uint8_t lengthPrefixed[] = {0, 0, 0, 2, 0x09, 0xf0, 0, 0, 0, 3, 0x65, 0x88, 0x99};
    assert(garnet_vt_pack_encoded_nals('avc1', annexB, sizeof(annexB), NULL, 0, &bytes) == VK_SUCCESS &&
           bytes == sizeof(lengthPrefixed));
    assert(garnet_vt_pack_encoded_nals('avc1', annexB, sizeof(annexB), bitstream, sizeof(bitstream), &bytes) == VK_SUCCESS &&
           bytes == sizeof(lengthPrefixed) && !memcmp(bitstream, lengthPrefixed, bytes));
    assert(garnet_vt_pack_encoded_nals('avc1', annexB, sizeof(annexB), bitstream, sizeof(bitstream) - 1, &bytes) == VK_INCOMPLETE && !bytes);
    assert(garnet_vt_pack_encoded_nals('avc1', annexB, 9, bitstream, sizeof(bitstream), &bytes) != VK_SUCCESS && !bytes);
}

static const uint8_t sampleSps[] = {0x67, 0x64, 0x00, 0x0d, 0xac, 0xd9, 0x41, 0x41, 0x9f, 0x9f, 0x01, 0x10, 0x00,
                                    0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03, 0x03, 0xc0, 0xf1, 0x42, 0x99, 0x60};
static const uint8_t samplePps[] = {0x68, 0xeb, 0xe3, 0xcb, 0x22, 0xc0};

static const uint8_t sampleIdr[] = {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x00, 0x27, 0xff, 0xfe, 0xf5,
                                0xb1, 0x7c, 0x0a, 0x6a, 0xe9, 0xea, 0x8a, 0x0c, 0xe8, 0x32, 0x2e, 0xe1,
                                0x97, 0x24, 0xc9, 0xae, 0xb6, 0x22, 0xe2, 0x6d, 0x00, 0xc0, 0x00, 0x45,
                                0xc7, 0x37, 0x2a, 0x58, 0xa1, 0x9a, 0x85, 0x36, 0xa8, 0x05, 0xc4, 0x00,
                                0x00, 0xc5, 0x8a, 0xe0, 0x09, 0x5c, 0x16, 0x52, 0x08, 0x0e, 0xc9};

static void test_h264_idr(void) {
    struct garnet_vt_h264_parameters parameters;
    assert(garnet_vt_h264_parameters_init(&parameters, sampleSps, sizeof(sampleSps), samplePps, sizeof(samplePps)) == VK_SUCCESS);
    struct garnet_vt_h264_picture picture;
    const uint32_t offsets[] = {0, 4};
    assert(garnet_vt_h264_picture_init(&parameters, sampleIdr, sizeof(sampleIdr), offsets, 1, NULL, &picture) == VK_SUCCESS);
    assert(picture.std.flags.IdrPicFlag && picture.std.flags.is_intra && picture.std.flags.is_reference &&
           !picture.std.idr_pic_id && !picture.std.frame_num && !picture.std.PicOrderCnt[0] && !picture.std.PicOrderCnt[1]);
    assert(picture.picture.pStdPictureInfo == &picture.std && picture.picture.pSliceOffsets == offsets &&
           picture.picture.sliceCount == 1 && picture.dpb.pStdReferenceInfo == &picture.reference &&
           !picture.reference.flags.used_for_long_term_reference && !picture.noPriorOutput);
    assert(garnet_vt_h264_picture_init(&parameters, sampleIdr, sizeof(sampleIdr), offsets, 2, NULL, &picture) != VK_SUCCESS);
    assert(garnet_vt_h264_picture_init(&parameters, sampleIdr, 7, offsets, 1, NULL, &picture) != VK_SUCCESS);
}

static void test_h264_inter_pictures(void) {
    const uint8_t sps[] = {0x67, 0x64, 0x00, 0x0a, 0xac, 0xec, 0x42, 0x6c, 0x04, 0x40, 0x00, 0x00,
                           0x03, 0x00, 0x40, 0x00, 0x00, 0x0f, 0x03, 0xc4, 0x89, 0x4e};
    const uint8_t pps[] = {0x68, 0xee, 0x0f, 0x2c, 0x8b};
    const uint8_t predicted[] = {0, 0, 0, 1, 0x41, 0x9a, 0x28, 0x21, 0x5f, 0xfe, 0x38, 0x8d, 0xc0};
    const uint8_t bidirectional[] = {0, 0, 0, 1, 0x01, 0x9e, 0x45, 0x10, 0x9f, 0x0e, 0x49};
    const uint32_t offsets[] = {0};
    struct garnet_vt_h264_parameters parameters;
    assert(garnet_vt_h264_parameters_init(&parameters, sps, sizeof(sps), pps, sizeof(pps)) == VK_SUCCESS);
    const struct garnet_vt_h264_order idr = {.initialized = true};
    struct garnet_vt_h264_picture reference, reordered;
    assert(garnet_vt_h264_picture_init(&parameters, predicted, sizeof(predicted), offsets, 1, NULL, &reference) != VK_SUCCESS);
    assert(garnet_vt_h264_picture_init(&parameters, predicted, sizeof(predicted), offsets, 1, &idr, &reference) == VK_SUCCESS);
    assert(!reference.std.flags.IdrPicFlag && !reference.std.flags.is_intra && reference.std.flags.is_reference &&
           reference.reference.FrameNum == 1 && reference.std.PicOrderCnt[0] == 4 && reference.order.picOrderLsb == 4);
    assert(garnet_vt_h264_picture_init(&parameters, bidirectional, sizeof(bidirectional), offsets, 1, &reference.order, &reordered) == VK_SUCCESS);
    assert(!reordered.std.flags.is_reference && reordered.std.frame_num == 2 && reordered.std.PicOrderCnt[0] == 2 &&
           reordered.order.picOrderLsb == 4);
    struct garnet_vt_h264_order wrapped = reference.order;
    wrapped.picOrderLsb = 14;
    assert(garnet_vt_h264_picture_init(&parameters, predicted, sizeof(predicted), offsets, 1, &wrapped, &reference) == VK_SUCCESS);
    assert(reference.std.PicOrderCnt[0] == 20);
    uint8_t adaptive[sizeof(predicted)];
    memcpy(adaptive, predicted, sizeof(adaptive));
    adaptive[7] = (uint8_t)((adaptive[7] & ~0x7eu) | 0x5eu); /* adaptive=1, op=2 (011b), long_term_pic_num=0 (1b), end (1b) */
    assert(garnet_vt_h264_picture_init(&parameters, adaptive, sizeof(adaptive), offsets, 1, &idr, &reference) == VK_SUCCESS);
    assert(reference.hasAdaptiveMarking && reference.markingCount == 1u && reference.markings[0].operation == 2u);
}

static void test_h264_parameters(void) {
    struct garnet_vt_h264_parameters parameters;
    assert(garnet_vt_h264_parameters_init(&parameters, sampleSps, sizeof(sampleSps), samplePps, sizeof(samplePps)) == VK_SUCCESS);
    assert(parameters.info.pParametersAddInfo == &parameters.add && parameters.add.pStdSPSs == &parameters.sps &&
           parameters.add.pStdPPSs == &parameters.pps);
    assert(parameters.sps.profile_idc == STD_VIDEO_H264_PROFILE_IDC_HIGH &&
           parameters.sps.level_idc == STD_VIDEO_H264_LEVEL_IDC_1_3 &&
           parameters.sps.pic_width_in_mbs_minus1 == 19 && parameters.sps.pic_height_in_map_units_minus1 == 11 &&
           parameters.sps.frame_crop_bottom_offset == 6 && parameters.sps.log2_max_pic_order_cnt_lsb_minus4 == 2);
    assert(parameters.sps.pSequenceParameterSetVui == &parameters.vui && parameters.vui.time_scale == 60 &&
           parameters.vui.max_dec_frame_buffering == 4 && parameters.vui.max_num_reorder_frames == 2);
    assert(parameters.pps.flags.entropy_coding_mode_flag && parameters.pps.flags.transform_8x8_mode_flag &&
           parameters.pps.num_ref_idx_l0_default_active_minus1 == 2 && parameters.pps.second_chroma_qp_index_offset == -2);
    for (size_t size = 1; size < sizeof(sampleSps); ++size)
        assert(garnet_vt_h264_parameters_init(&parameters, sampleSps, size, samplePps, sizeof(samplePps)) != VK_SUCCESS);
    for (size_t size = 1; size < sizeof(samplePps); ++size)
        assert(garnet_vt_h264_parameters_init(&parameters, sampleSps, sizeof(sampleSps), samplePps, size) != VK_SUCCESS);
    uint8_t unsupported[sizeof(sampleSps)];
    memcpy(unsupported, sampleSps, sizeof(sampleSps));
    unsupported[1] = STD_VIDEO_H264_PROFILE_IDC_HIGH_422;
    assert(garnet_vt_h264_parameters_init(&parameters, unsupported, sizeof(unsupported), samplePps, sizeof(samplePps)) ==
           VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR);
}

static void test_av1_config(void) {
    const uint8_t av1C[] = {0x81, 0x00, 0x4c, 0x00, 0x0a, 0x0b, 0x00, 0x00, 0x00,
                           0x04, 0x3c, 0xfe, 0xfc, 0xda, 0xf9, 0x40, 0x40};
    struct garnet_vt_av1_parameters parameters;
    assert(garnet_vt_av1_config(&parameters, av1C, sizeof(av1C)) == VK_SUCCESS);
    assert(parameters.info.pStdSequenceHeader == &parameters.sequence && parameters.sequence.pColorConfig == &parameters.color &&
           parameters.sequence.max_frame_width_minus_1 == 319 && parameters.sequence.max_frame_height_minus_1 == 191 &&
           parameters.sequence.order_hint_bits_minus_1 == 6 && parameters.sequence.flags.enable_cdef &&
           parameters.color.BitDepth == 10 && parameters.color.subsampling_x && parameters.color.subsampling_y);
    for (size_t bytes = 0; bytes < sizeof(av1C); ++bytes)
        assert(garnet_vt_av1_config(&parameters, av1C, bytes) != VK_SUCCESS);
    uint8_t mismatch[sizeof(av1C)];
    memcpy(mismatch, av1C, sizeof(mismatch));
    mismatch[2] ^= 0x40;
    assert(garnet_vt_av1_config(&parameters, mismatch, sizeof(mismatch)) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
    mismatch[15] ^= 0x40;
    assert(garnet_vt_av1_config(&parameters, mismatch, sizeof(mismatch)) == VK_SUCCESS && parameters.color.BitDepth == 8);
}

static void test_hevc_parameters(void) {
    const uint8_t vps[] = {0x40, 1, 0x0c, 1, 0xff, 0xff, 2, 0x20, 0, 0, 3, 0, 0x90, 0, 0, 3, 0, 0, 3, 0, 0x1e, 0x92, 0x80, 0x90};
    const uint8_t sps[] = {0x42, 1, 1, 2, 0x20, 0, 0, 3, 0, 0x90, 0, 0, 3, 0, 0, 3, 0, 0x1e, 0xa0, 0x10, 0x20, 0x61,
                           0x36, 0x59, 0x2a, 0x49, 0x32, 0xbc, 5, 0xa0, 0x20, 0, 0, 3, 0, 0x20, 0, 0, 3, 3, 0xc1};
    const uint8_t pps[] = {0x44, 1, 0xc1, 0x72, 0xb4, 0x22, 0x40};
    const uint8_t *nals[] = {vps, sps, pps};
    size_t sizes[] = {sizeof(vps), sizeof(sps), sizeof(pps)};
    struct garnet_vt_h265_parameters parameters;
    assert(garnet_vt_h265_parameters_init(&parameters, nals, sizes) == VK_SUCCESS);
    assert(parameters.sps.pic_width_in_luma_samples == 128 && parameters.sps.pic_height_in_luma_samples == 96 &&
           parameters.sps.bit_depth_luma_minus8 == 2 && parameters.spsProfile.general_profile_idc == STD_VIDEO_H265_PROFILE_IDC_MAIN_10 &&
           parameters.info.pParametersAddInfo->pStdSPSs == &parameters.sps && parameters.pps.flags.weighted_pred_flag);
    for (size_t nal = 0; nal < 3; ++nal) {
        const size_t complete = sizes[nal];
        for (sizes[nal] = 0; sizes[nal] < complete; ++sizes[nal])
            assert(garnet_vt_h265_parameters_init(&parameters, nals, sizes) != VK_SUCCESS);
        sizes[nal] = complete;
    }
    const uint8_t predictedSps[] = {0x42, 1, 1, 2, 0x20, 0, 0, 3, 0, 0x90, 0, 0, 3, 0, 0, 3, 0, 0x1e, 0xa0, 0x10,
                                    0x20, 0x61, 0x36, 0x59, 0x2a, 0x49, 0x32, 0x69, 0x2f, 0x68, 0xf0, 0x16, 0x80, 0x80,
                                    0, 0, 3, 0, 0x80, 0, 0, 0x0f, 4};
    nals[1] = predictedSps;
    sizes[1] = sizeof(predictedSps);
    assert(garnet_vt_h265_parameters_init(&parameters, nals, sizes) == VK_SUCCESS &&
           parameters.sps.num_short_term_ref_pic_sets == 2);
    const StdVideoH265ShortTermRefPicSet *predicted = &parameters.shortTerm[1];
    assert(predicted->flags.inter_ref_pic_set_prediction_flag && predicted->num_negative_pics == 1 &&
           predicted->num_positive_pics == 1 && predicted->delta_poc_s0_minus1[0] == 0 &&
           predicted->delta_poc_s1_minus1[0] == 1 && predicted->used_by_curr_pic_s0_flag == 1 && !predicted->used_by_curr_pic_s1_flag);
}

static void test_vp9_keyframes(void) {
    const uint8_t profile0[] = {0x82, 0x49, 0x83, 0x42, 0x00, 0x03, 0xf0, 0x03, 0xf6, 0x00, 0x38, 0x24,
                                0x1c, 0x18, 0x4a, 0x00, 0x00, 0x30, 0x60, 0x00, 0x00, 0x67, 0x3f, 0xff,
                                0xff, 0x56, 0x45, 0x64, 0xee, 0xcc, 0x00};
    const uint8_t profile2[] = {0x92, 0x49, 0x83, 0x42, 0x00, 0x01, 0xf8, 0x01, 0xfb, 0x00, 0x1c, 0x12,
                                0x0e, 0x0c, 0x2c, 0x00, 0x00, 0x18, 0x60, 0x00, 0x00, 0x1c, 0xdf, 0xff,
                                0xfe, 0x49, 0xd6, 0x80, 0x00, 0x88, 0x38, 0x80, 0x00};
    struct garnet_vt_vp9_frame frame;
    assert(garnet_vt_vp9_frame_init(&frame, profile0, sizeof(profile0), NULL, NULL) == VK_SUCCESS);
    assert(frame.std.profile == STD_VIDEO_VP9_PROFILE_0 && frame.color.BitDepth == 8 && frame.std.base_q_idx == 37 &&
           frame.extent.width == 64 && frame.extent.height == 64 && frame.picture.compressedHeaderOffset == 18 &&
           frame.picture.tilesOffset == 21 && frame.picture.pStdPictureInfo == &frame.std && frame.std.pLoopFilter == &frame.filter);
    const uint8_t inter[] = {0x86, 0x00, 0x40, 0x92, 0x9c, 0x00, 0x50, 0x00, 0x00, 0x03, 0x20, 0x00, 0x00, 0x54, 0x70};
    const struct garnet_vt_vp9_reference references[8] = {
        { .extent = {64, 64}, .slot = 5 }, { .extent = {64, 64}, .slot = 5 }, { .extent = {64, 64}, .slot = 5 },
    };
    struct garnet_vt_vp9_frame next;
    assert(garnet_vt_vp9_frame_init(&next, inter, sizeof(inter), &frame, references) == VK_SUCCESS);
    assert(next.std.frame_type == STD_VIDEO_VP9_FRAME_TYPE_NON_KEY && next.std.refresh_frame_flags == 1 &&
           next.std.base_q_idx == 128 && next.std.flags.allow_high_precision_mv && !next.std.flags.UsePrevFrameMvs &&
           next.std.interpolation_filter == STD_VIDEO_VP9_INTERPOLATION_FILTER_EIGHTTAP &&
           next.picture.referenceNameSlotIndices[0] == 5 && next.picture.referenceNameSlotIndices[2] == 5 &&
           next.picture.compressedHeaderOffset == 10 && next.picture.tilesOffset == 13);
    assert(garnet_vt_vp9_frame_init(&next, inter, sizeof(inter), &frame, (const struct garnet_vt_vp9_reference[8]){0}) != VK_SUCCESS);
    assert(garnet_vt_vp9_frame_init(&frame, profile2, sizeof(profile2), NULL, NULL) == VK_SUCCESS);
    assert(frame.std.profile == STD_VIDEO_VP9_PROFILE_2 && frame.color.BitDepth == 10 && frame.std.base_q_idx == 44 &&
           frame.std.refresh_frame_flags == 255 && frame.picture.compressedHeaderOffset == 18 && frame.picture.tilesOffset == 21);
    for (size_t bytes = 0; bytes <= 21; ++bytes)
        assert(garnet_vt_vp9_frame_init(&frame, profile0, bytes, NULL, NULL) != VK_SUCCESS);
    uint8_t unsupported[sizeof(profile2)];
    memcpy(unsupported, profile2, sizeof(unsupported));
    unsupported[4] |= 0x80;
    assert(garnet_vt_vp9_frame_init(&frame, unsupported, sizeof(unsupported), NULL, NULL) == VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR);
}

static VKAPI_ATTR void VKAPI_CALL query_features(VkPhysicalDevice device, VkPhysicalDeviceFeatures2 *features) {
    (void)device;
    for (VkBaseOutStructure *feature = features->pNext; feature; feature = feature->pNext) {
        if (feature->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_DECODE_VP9_FEATURES_KHR)
            ((VkPhysicalDeviceVideoDecodeVP9FeaturesKHR *)feature)->videoDecodeVP9 = VK_TRUE;
        if (feature->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_ENCODE_RGB_CONVERSION_FEATURES_VALVE)
            ((VkPhysicalDeviceVideoEncodeRgbConversionFeaturesVALVE *)feature)->videoEncodeRgbConversion = VK_TRUE;
        if (feature->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES)
            ((VkPhysicalDeviceVulkan12Features *)feature)->timelineSemaphore = VK_TRUE;
        if (feature->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES)
            ((VkPhysicalDeviceVulkan13Features *)feature)->synchronization2 = VK_TRUE;
    }
}

static int has_extension(const struct garnet_video_plan *plan, const char *name) {
    for (uint32_t index = 0; index < plan->extensionCount; ++index)
        if (strcmp(plan->extensions[index], name) == 0) return 1;
    return 0;
}

static struct garnet_vt_import_device *activeImportDevice;
static uintptr_t importedBase;
static size_t allocationCount, bindCount, freeCount;
static int retainedOwners;
static VkResult bindResult = VK_SUCCESS;
static VkResult hostAllocResult = VK_SUCCESS;
static size_t copiedRegions, createdBuffers, destroyedBuffers, createdImages;
static unsigned transferBinds, failTransferBind;
static VkBufferUsageFlags transferUsage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
static uint64_t completedTransfer;
static VkResult transferSubmitResult;
static unsigned submittedSteps, rejectStep;
static bool submitDownload, submitVideoOnly, submitTransferOnly;
static VkDeviceSize lastBufferSize;
static uint8_t stagingBacking[65536];
static bool stagingNonCoherent;
static unsigned stagingFlushes, stagingInvalidates, surfaceLocks, surfaceUnlocks;
static uint8_t *mockSurfacePtr;
static unsigned nextHandleId = 100;

static void assert_import_lock_not_held(void) {
    if (!activeImportDevice) return;
    assert(pthread_mutex_trylock(&activeImportDevice->lock) == 0);
    pthread_mutex_unlock(&activeImportDevice->lock);
}

static VKAPI_ATTR void VKAPI_CALL get_requirements(VkDevice device, const VkImageMemoryRequirementsInfo2 *query,
                                                   VkMemoryRequirements2 *out) {
    (void)device;
    assert(query->image);
    out->memoryRequirements = (VkMemoryRequirements){ .size = 4096, .alignment = 4096, .memoryTypeBits = 6 };
}

static VKAPI_ATTR VkResult VKAPI_CALL get_host_properties(VkDevice device, VkExternalMemoryHandleTypeFlagBits type,
                                                          const void *base, VkMemoryHostPointerPropertiesEXT *out) {
    (void)device;
    assert_import_lock_not_held();
    assert(type == VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT && base != NULL);
    out->memoryTypeBits = 5;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL allocate_host(VkDevice device, const VkMemoryAllocateInfo *info,
                                                    const VkAllocationCallbacks *allocator, VkDeviceMemory *out) {
    (void)device;
    (void)allocator;
    assert_import_lock_not_held();
    const VkImportMemoryHostPointerInfoEXT *import = info->pNext;
    assert(import->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT && info->memoryTypeIndex == 2);
    if (hostAllocResult != VK_SUCCESS) return hostAllocResult;
    importedBase = (uintptr_t)import->pHostPointer;
    ++allocationCount;
    *out = (VkDeviceMemory)(uintptr_t)(++nextHandleId);
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL bind_image(VkDevice device, VkImage image, VkDeviceMemory memory, VkDeviceSize offset) {
    (void)device;
    assert(image && memory && !offset);
    ++bindCount;
    return bindResult;
}

static VKAPI_ATTR VkResult VKAPI_CALL new_video_image(VkDevice device, const VkImageCreateInfo *info,
        const VkAllocationCallbacks *allocator, VkImage *image) {
    (void)device;
    assert(!allocator && info->tiling == VK_IMAGE_TILING_OPTIMAL);
    const VkVideoProfileListInfoKHR *profiles = info->pNext;
    assert(profiles && profiles->sType == VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR && profiles->profileCount == 1);
    if (info->arrayLayers == 3) {
        if (profiles->pProfiles->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR)
            assert(info->usage == VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR);
        else
            assert(info->usage == VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR);
        assert(info->sharingMode == VK_SHARING_MODE_EXCLUSIVE);
    } else {
        const bool isDecode = (info->usage & VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR) != 0;
        VkImageUsageFlags expected = isDecode
            ? (VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
            : (VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        if (isDecode && profiles->pProfiles->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR)
            expected |= VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR;
        assert(info->usage == expected && info->sharingMode == VK_SHARING_MODE_CONCURRENT &&
               info->queueFamilyIndexCount == 2 && info->pQueueFamilyIndices[0] == 1 && info->pQueueFamilyIndices[1] == 2);
    }
    ++createdImages;
    *image = (VkImage)(uintptr_t)(++nextHandleId);
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL new_video_view(VkDevice device, const VkImageViewCreateInfo *info,
        const VkAllocationCallbacks *allocator, VkImageView *view) {
    (void)device;
    assert(!allocator && info->image && info->subresourceRange.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT);
    if (info->viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY)
        assert(info->format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM && info->subresourceRange.layerCount == 3);
    else
        assert(info->subresourceRange.layerCount == 1);
    *view = (VkImageView)(uintptr_t)(++nextHandleId);
    return VK_SUCCESS;
}

static unsigned destroyedPictures, destroyedViews;
static unsigned pictureBarriers, bufferBarriers;

static VKAPI_ATTR void VKAPI_CALL transition_picture(VkCommandBuffer commands, const VkDependencyInfo *info) {
    assert(commands);
    if (info->bufferMemoryBarrierCount) {
        assert(info->bufferMemoryBarrierCount == 1 && !info->imageMemoryBarrierCount);
        const VkBufferMemoryBarrier2 *b = info->pBufferMemoryBarriers;
        assert(b->srcStageMask == VK_PIPELINE_STAGE_2_TRANSFER_BIT &&
               b->dstStageMask == VK_PIPELINE_STAGE_2_HOST_BIT &&
               b->dstAccessMask == VK_ACCESS_2_HOST_READ_BIT);
        ++bufferBarriers;
        return;
    }
    assert(info->imageMemoryBarrierCount == 1);
    const VkImageMemoryBarrier2 *barrier = info->pImageMemoryBarriers;
    assert(barrier->image && barrier->subresourceRange.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT &&
           barrier->srcQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED && barrier->dstQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED);
    ++pictureBarriers;
}

static VKAPI_ATTR void VKAPI_CALL destroy_video_view(VkDevice device, VkImageView view, const VkAllocationCallbacks *allocator) {
    (void)device;
    assert(!allocator && view);
    ++destroyedViews;
}

static VKAPI_ATTR void VKAPI_CALL destroy_video_image(VkDevice device, VkImage image, const VkAllocationCallbacks *allocator) {
    (void)device;
    assert(!allocator && image);
    ++destroyedPictures;
}

static VKAPI_ATTR void VKAPI_CALL free_memory(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks *allocator) {
    (void)device;
    (void)allocator;
    assert_import_lock_not_held();
    assert(memory);
    ++freeCount;
}

static VKAPI_ATTR VkResult VKAPI_CALL allocate_picture(VkDevice device, const VkMemoryAllocateInfo *info,
        const VkAllocationCallbacks *allocator, VkDeviceMemory *out) {
    if (info->pNext) {
        const VkBaseInStructure *next = info->pNext;
        if (next->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT)
            return allocate_host(device, info, allocator, out);
    }
    assert(!allocator && info->allocationSize >= 4096);
    *out = (VkDeviceMemory)(uintptr_t)(++nextHandleId);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL picture_memory_types(VkPhysicalDevice physical, VkPhysicalDeviceMemoryProperties *types) {
    assert(physical);
    *types = (VkPhysicalDeviceMemoryProperties){ .memoryTypeCount = 4, .memoryTypes = {
        {0, 0},
        {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0},
        {VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0},
        {VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT |
         (stagingNonCoherent ? 0 : VK_MEMORY_PROPERTY_HOST_COHERENT_BIT), 0},
    } };
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL picture_instance_proc(VkInstance instance, const char *name) {
    assert(instance);
    return strcmp(name, "vkGetPhysicalDeviceMemoryProperties") ? NULL : (PFN_vkVoidFunction)&picture_memory_types;
}

static VKAPI_ATTR VkResult VKAPI_CALL create_transfer_buffer(VkDevice device, const VkBufferCreateInfo *info,
                                                             const VkAllocationCallbacks *allocator, VkBuffer *out) {
    (void)device;
    (void)allocator;
    assert_import_lock_not_held();
    assert(info->size >= 4096);
    if (info->pNext) assert(info->usage == transferUsage);
    else assert(info->usage == (VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT));
    lastBufferSize = info->size;
    ++createdBuffers;
    *out = (VkBuffer)(uintptr_t)(++nextHandleId);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL transfer_requirements(VkDevice device, const VkBufferMemoryRequirementsInfo2 *query,
                                                        VkMemoryRequirements2 *out) {
    (void)device;
    assert(query->buffer);
    out->memoryRequirements = (VkMemoryRequirements){ .size = lastBufferSize, .alignment = 4096, .memoryTypeBits = 0xCu };
}

static VKAPI_ATTR VkResult VKAPI_CALL bind_transfer_buffer(VkDevice device, VkBuffer buffer, VkDeviceMemory memory,
                                                           VkDeviceSize offset) {
    (void)device;
    assert_import_lock_not_held();
    assert(buffer && memory && !offset);
    if (++transferBinds == failTransferBind) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL destroy_transfer_buffer(VkDevice device, VkBuffer buffer,
                                                          const VkAllocationCallbacks *allocator) {
    (void)device;
    (void)allocator;
    assert_import_lock_not_held();
    assert(buffer);
    ++destroyedBuffers;
}

static VKAPI_ATTR VkResult VKAPI_CALL map_staging_memory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset,
                                                         VkDeviceSize size, VkMemoryMapFlags flags, void **out) {
    (void)device;
    (void)flags;
    assert(memory && !offset && size == VK_WHOLE_SIZE);
    *out = stagingBacking;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL unmap_staging_memory(VkDevice device, VkDeviceMemory memory) {
    (void)device;
    assert(memory);
}

static VKAPI_ATTR VkResult VKAPI_CALL flush_staging_memory(VkDevice device, uint32_t count, const VkMappedMemoryRange *ranges) {
    (void)device;
    assert(count == 1 && ranges[0].memory && ranges[0].size == VK_WHOLE_SIZE);
    ++stagingFlushes;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL invalidate_staging_memory(VkDevice device, uint32_t count, const VkMappedMemoryRange *ranges) {
    (void)device;
    assert(count == 1 && ranges[0].memory && ranges[0].size == VK_WHOLE_SIZE);
    ++stagingInvalidates;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL copy_to_surface(VkCommandBuffer cmd, VkImage image, VkImageLayout layout,
                                                  VkBuffer buffer, uint32_t count, const VkBufferImageCopy *regions) {
    assert(cmd && image && layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL && buffer && count >= 1 && count <= 2 && regions);
    copiedRegions += count;
}

static VKAPI_ATTR void VKAPI_CALL copy_from_surface(VkCommandBuffer cmd, VkBuffer buffer, VkImage image,
                                                    VkImageLayout layout, uint32_t count, const VkBufferImageCopy *regions) {
    assert(cmd && image && layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL && buffer && count >= 1 && count <= 2 && regions);
    copiedRegions += count;
}

static VKAPI_ATTR VkResult VKAPI_CALL wait_transfers(VkDevice device, const VkSemaphoreWaitInfo *info, uint64_t timeout) {
    (void)device;
    assert(!timeout && info->semaphoreCount == 1 && info->pSemaphores[0] == (VkSemaphore)(uintptr_t)3);
    return completedTransfer >= info->pValues[0] ? VK_SUCCESS : VK_TIMEOUT;
}

static VKAPI_ATTR VkResult VKAPI_CALL submit_frame_step(VkQueue queue, uint32_t count, const VkSubmitInfo *info, VkFence fence) {
    const unsigned step = submittedSteps++;
    const bool transfer = submitTransferOnly ? true : submitVideoOnly ? false : (submitDownload == (step == 1));
    assert(queue == (VkQueue)(uintptr_t)(transfer ? 8 : 9) && count == 1 && !fence && info->commandBufferCount == 1 &&
           *info->pCommandBuffers == (VkCommandBuffer)(uintptr_t)(transfer ? 7 : 8));
    assert(info->signalSemaphoreCount == 1 && *info->pSignalSemaphores == (VkSemaphore)(uintptr_t)3);
    const VkTimelineSemaphoreSubmitInfo *timeline = info->pNext;
    assert(timeline->signalSemaphoreValueCount == 1 && *timeline->pSignalSemaphoreValues == 6 + step);
    assert(info->waitSemaphoreCount == step && timeline->waitSemaphoreValueCount == step);
    if (step) {
        assert(*info->pWaitSemaphores == (VkSemaphore)(uintptr_t)3 && *timeline->pWaitSemaphoreValues == 6 &&
               *info->pWaitDstStageMask == (transfer ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT));
    }
    return step == rejectStep ? transferSubmitResult : VK_SUCCESS;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL get_proc(VkDevice device, const char *name) {
    (void)device;
    if (!strcmp(name, "vkGetImageMemoryRequirements2")) return (PFN_vkVoidFunction)&get_requirements;
    if (!strcmp(name, "vkGetMemoryHostPointerPropertiesEXT")) return (PFN_vkVoidFunction)&get_host_properties;
    if (!strcmp(name, "vkAllocateMemory")) return (PFN_vkVoidFunction)&allocate_picture;
    if (!strcmp(name, "vkBindImageMemory")) return (PFN_vkVoidFunction)&bind_image;
    if (!strcmp(name, "vkFreeMemory")) return (PFN_vkVoidFunction)&free_memory;
    if (!strcmp(name, "vkCreateBuffer")) return (PFN_vkVoidFunction)&create_transfer_buffer;
    if (!strcmp(name, "vkGetBufferMemoryRequirements2")) return (PFN_vkVoidFunction)&transfer_requirements;
    if (!strcmp(name, "vkBindBufferMemory")) return (PFN_vkVoidFunction)&bind_transfer_buffer;
    if (!strcmp(name, "vkDestroyBuffer")) return (PFN_vkVoidFunction)&destroy_transfer_buffer;
    if (!strcmp(name, "vkMapMemory")) return (PFN_vkVoidFunction)&map_staging_memory;
    if (!strcmp(name, "vkUnmapMemory")) return (PFN_vkVoidFunction)&unmap_staging_memory;
    if (!strcmp(name, "vkFlushMappedMemoryRanges")) return (PFN_vkVoidFunction)&flush_staging_memory;
    if (!strcmp(name, "vkInvalidateMappedMemoryRanges")) return (PFN_vkVoidFunction)&invalidate_staging_memory;
    if (!strcmp(name, "vkCmdCopyImageToBuffer")) return (PFN_vkVoidFunction)&copy_to_surface;
    if (!strcmp(name, "vkCmdCopyBufferToImage")) return (PFN_vkVoidFunction)&copy_from_surface;
    if (!strcmp(name, "vkWaitSemaphores")) return (PFN_vkVoidFunction)&wait_transfers;
    if (!strcmp(name, "vkCreateImage")) return (PFN_vkVoidFunction)&new_video_image;
    if (!strcmp(name, "vkDestroyImage")) return (PFN_vkVoidFunction)&destroy_video_image;
    if (!strcmp(name, "vkCreateImageView")) return (PFN_vkVoidFunction)&new_video_view;
    if (!strcmp(name, "vkDestroyImageView")) return (PFN_vkVoidFunction)&destroy_video_view;
    if (!strcmp(name, "vkCmdPipelineBarrier2")) return (PFN_vkVoidFunction)&transition_picture;
    return NULL;
}

static void retain_owner(const void *owner) {
    assert(owner);
    assert_import_lock_not_held();
    ++retainedOwners;
}

static void release_owner(const void *owner) {
    assert(owner && retainedOwners > 0);
    assert_import_lock_not_held();
    --retainedOwners;
}

static void *lock_mock_surface(const void *owner, bool readOnly) {
    (void)readOnly;
    assert(owner && mockSurfacePtr);
    ++surfaceLocks;
    return mockSurfacePtr;
}

static void unlock_mock_surface(const void *owner, bool readOnly) {
    (void)readOnly;
    assert(owner);
    ++surfaceUnlocks;
}

static void test_surface_image(void) {
    struct garnet_vt_import_device device = {
        .instance = (VkInstance)(uintptr_t)1, .physicalDevice = (VkPhysicalDevice)(uintptr_t)2,
        .instanceProc = &picture_instance_proc, .proc = &get_proc, .alignment = 4096,
        .lock = PTHREAD_MUTEX_INITIALIZER, .retain = &retain_owner, .release = &release_owner,
        .lockSurface = &lock_mock_surface, .unlockSurface = &unlock_mock_surface,
    };
    activeImportDevice = &device;
    const struct garnet_video_device video = {
        .getDeviceProcAddr = &get_proc, .getInstanceProcAddr = &picture_instance_proc,
        .instance = (VkInstance)(uintptr_t)1, .physicalDevice = (VkPhysicalDevice)(uintptr_t)2,
        .videoFamily = 1, .graphicsFamily = 2, .graphicsQueue = (VkQueue)(uintptr_t)8,
    };
    const VkVideoProfileInfoKHR decodeProfile = { .videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR };
    const VkVideoProfileInfoKHR encodeProfile = { .videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR };
    const VkCommandBuffer videoCommands = (VkCommandBuffer)(uintptr_t)8;
    const VkCommandBuffer transferCommands = (VkCommandBuffer)(uintptr_t)7;

    struct garnet_vt_surface nv12 = {
        .id = 10, .base = 0x8000, .owner = &device,
        .layout = { .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, .width = 64, .height = 16,
                    .offset = {0, 1024}, .pitch = {64, 64}, .bytes = 4096 },
    };
    struct garnet_vt_output_pool pool = {0};
    struct garnet_vt_surface_image picture = {0};
    transferUsage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    createdImages = 0;
    createdBuffers = 0;
    allocationCount = 0;
    destroyedPictures = 0;
    destroyedViews = 0;
    pictureBarriers = 0;

    /* 4 decode frames reuse the 2 persistent OPTIMAL pool images and 1 cached whole-surface VkBuffer. */
    VkImage seenImages[4] = {0};
    for (unsigned frame = 0; frame < 4; ++frame) {
        assert(garnet_vt_prepare_pooled_surface(&video, &device, &pool, &nv12, (VkExtent2D){64, 16},
                                                &decodeProfile, videoCommands, transferCommands, true, &picture) == VK_SUCCESS);
        assert(picture.resource.imageViewBinding && picture.optimal && picture.frame.transfers.count == 2 &&
               !picture.frame.transfers.usesStaging);
        seenImages[frame] = picture.optimal->image;
        assert(garnet_vt_retire_surface_image(&device, &picture, 0) == VK_SUCCESS);
    }
    assert(createdImages == 2 && destroyedPictures == 0 && destroyedViews == 0);
    assert(seenImages[0] != seenImages[1] && seenImages[2] == seenImages[0] && seenImages[3] == seenImages[1]);
    assert(createdBuffers == 1 && allocationCount == 1 && device.misses == 1 && device.hits == 3);

    /* Coded extent change recreates the pool cleanly without leaking old slots. */
    assert(garnet_vt_prepare_pooled_surface(&video, &device, &pool, &nv12, (VkExtent2D){128, 16},
                                            &decodeProfile, videoCommands, transferCommands, true, &picture) == VK_SUCCESS);
    assert(destroyedPictures == 2 && destroyedViews == 2 && createdImages == 3);
    assert(garnet_vt_retire_surface_image(&device, &picture, 0) == VK_SUCCESS);

    /* Direct mirror download transitions VIDEO_DECODE_DST_KHR once, skips redundant barrier when already TRANSFER_SRC_OPTIMAL. */
    struct garnet_vt_optimal_image mirror = {0};
    assert(garnet_vt_create_optimal_image(&video, &decodeProfile, (VkExtent2D){64, 16},
                                          VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, true, &mirror) == VK_SUCCESS);
    const unsigned barriersBefore = pictureBarriers;
    assert(garnet_vt_prepare_optimal_download(&video, &device, &mirror, &nv12, transferCommands,
                                              VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR, &picture) == VK_SUCCESS);
    assert(pictureBarriers == barriersBefore + 1 && picture.optimal == &mirror);
    assert(garnet_vt_retire_surface_image(&device, &picture, 0) == VK_SUCCESS);
    assert(garnet_vt_prepare_optimal_download(&video, &device, &mirror, &nv12, transferCommands,
                                              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, &picture) == VK_SUCCESS);
    assert(pictureBarriers == barriersBefore + 1); /* already TRANSFER_SRC_OPTIMAL: no extra barrier */
    assert(garnet_vt_retire_surface_image(&device, &picture, 0) == VK_SUCCESS);
    garnet_vt_destroy_optimal_image(&video, &mirror);

    /* AV1 decode optimal mirrors/scratch carry DECODE_DPB_BIT_KHR so VCN 5.0 selects Tier 3. */
    const VkVideoProfileInfoKHR av1DecodeProfile = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR,
        .videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR,
    };
    assert(garnet_vt_create_optimal_image(&video, &av1DecodeProfile, (VkExtent2D){64, 16},
                                          VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, true, &mirror) == VK_SUCCESS);
    garnet_vt_destroy_optimal_image(&video, &mirror);

    garnet_vt_destroy_output_pool(&video, &pool);
    assert(destroyedPictures == 5 && destroyedViews == 5);
    assert(garnet_vt_import_purge(&device) && !retainedOwners);

    /* Native DPB creation stays EXCLUSIVE and untouched by transfer usage. */
    struct garnet_vt_dpb_image dpb;
    assert(garnet_vt_create_dpb(&video, &decodeProfile, (VkExtent2D){64, 16}, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
                                3, false, &dpb) == VK_SUCCESS);
    assert(dpb.pictures[2].imageViewBinding == dpb.view && dpb.pictures[2].baseArrayLayer == 2 && dpb.pictures[2].codedExtent.width == 64);
    assert(garnet_vt_record_dpb(&video, &dpb, videoCommands) == VK_SUCCESS);
    garnet_vt_destroy_dpb(&video, &dpb);
    assert(garnet_vt_create_dpb(&video, &encodeProfile, (VkExtent2D){64, 16}, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
                                3, true, &dpb) == VK_SUCCESS);
    assert(garnet_vt_record_dpb(&video, &dpb, videoCommands) == VK_SUCCESS);
    garnet_vt_destroy_dpb(&video, &dpb);
    activeImportDevice = NULL;
}

static void test_gpu_transfer(void) {
    struct garnet_vt_import_device device = {
        .instance = (VkInstance)(uintptr_t)1, .physicalDevice = (VkPhysicalDevice)(uintptr_t)2,
        .instanceProc = &picture_instance_proc, .proc = &get_proc, .alignment = 4096,
        .lock = PTHREAD_MUTEX_INITIALIZER, .retain = &retain_owner, .release = &release_owner,
        .lockSurface = &lock_mock_surface, .unlockSurface = &unlock_mock_surface,
    };
    activeImportDevice = &device;
    const struct garnet_vt_surface surface = {
        .id = 6, .base = 0x8000, .owner = &device,
        .layout = { .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, .width = 64, .height = 16,
                    .offset = {0, 1024}, .pitch = {64, 64}, .bytes = 4096 },
    };
    const VkSemaphore timeline = (VkSemaphore)(uintptr_t)3;
    const VkCommandBuffer commands = (VkCommandBuffer)(uintptr_t)7;
    const VkImage image = (VkImage)(uintptr_t)2;
    const VkCommandBuffer videoCommands = (VkCommandBuffer)(uintptr_t)8;
    const struct garnet_video_device video = {
        .graphicsQueue = (VkQueue)(uintptr_t)8, .videoQueue = (VkQueue)(uintptr_t)9,
        .submit = &submit_frame_step,
    };

    /* Whole-surface decode transfer caches 1 VkBuffer for both planes and retries until semaphore completes. */
    uint8_t dummyDirectSurf[16] = {0};
    mockSurfacePtr = dummyDirectSurf;
    surfaceLocks = 0;
    surfaceUnlocks = 0;
    transferUsage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    copiedRegions = 0;
    destroyedBuffers = 0;
    freeCount = 0;
    struct garnet_vt_frame prepared;
    assert(garnet_vt_prepare_frame(&device, &surface, image, commands, true, &prepared) == VK_SUCCESS);
    assert(copiedRegions == 2 && prepared.transfers.count == 2 && !prepared.transfers.usesStaging && retainedOwners == 2);
    submitDownload = true;
    submitVideoOnly = false;
    submitTransferOnly = false;
    submittedSteps = 0;
    rejectStep = 1;
    transferSubmitResult = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    assert(garnet_vt_submit_frame(&video, &prepared, videoCommands, timeline, 6) == transferSubmitResult);
    assert(submittedSteps == 2 && prepared.value == 6 && !prepared.transferSubmitted);
    completedTransfer = 5;
    assert(garnet_vt_retire_frame(&device, &prepared, 0) == VK_TIMEOUT && !destroyedBuffers);
    assert(!garnet_vt_import_purge(&device));
    completedTransfer = 6;
    assert(garnet_vt_retire_frame(&device, &prepared, 0) == VK_SUCCESS);
    assert(!destroyedBuffers && !freeCount && retainedOwners == 1 && surfaceLocks == 0 && surfaceUnlocks == 0); /* transfer never submitted: no seed bump */
    assert(garnet_vt_import_purge(&device) && destroyedBuffers == 1 && freeCount == 1 && !retainedOwners);

    /* Deferred eviction: fill all 24 slots, unref, then import 25th; victim must stay alive until retire_frame(). */
    const size_t freedBefore = freeCount, destroyedBefore = destroyedBuffers;
    struct garnet_vt_frame hold[GARNET_VT_IMPORT_SLOTS];
    for (uint32_t i = 0; i < GARNET_VT_IMPORT_SLOTS; ++i) {
        struct garnet_vt_surface s = surface;
        s.id = 100 + i;
        s.base = 0x10000 + (uintptr_t)i * 4096u;
        assert(garnet_vt_prepare_frame(&device, &s, image, commands, true, &hold[i]) == VK_SUCCESS);
        assert(garnet_vt_retire_frame(&device, &hold[i], 0) == VK_SUCCESS);
    }
    assert(freeCount == freedBefore && destroyedBuffers == destroyedBefore && device.evictions == 0);
    struct garnet_vt_surface s25 = surface;
    s25.id = 200;
    s25.base = 0x90000;
    assert(garnet_vt_prepare_frame(&device, &s25, image, commands, true, &prepared) == VK_SUCCESS);
    assert(device.evictions == 1 && prepared.transfers.evictedCount == 1);
    assert(freeCount == freedBefore && destroyedBuffers == destroyedBefore); /* NOT destroyed during prepare/lock */
    submitDownload = true;
    rejectStep = 9;
    submittedSteps = 0;
    assert(garnet_vt_submit_frame(&video, &prepared, videoCommands, timeline, 6) == VK_SUCCESS);
    completedTransfer = 6;
    assert(garnet_vt_retire_frame(&device, &prepared, 0) == VK_TIMEOUT);
    assert(freeCount == freedBefore && destroyedBuffers == destroyedBefore); /* STILL not destroyed while in flight */
    completedTransfer = 7;
    assert(garnet_vt_retire_frame(&device, &prepared, 0) == VK_SUCCESS);
    assert(freeCount == freedBefore + 1 && destroyedBuffers == destroyedBefore + 1 && surfaceLocks == 1 && surfaceUnlocks == 1); /* destroyed outside lock at retire + direct seed bump */
    assert(garnet_vt_import_purge(&device) && !retainedOwners);

    /* GTT staging fallback when BoImportHost fails (decode download with non-coherent invalidate + row-strided memcpy). */
    uint8_t targetSurface[8192];
    memset(targetSurface, 0xaa, sizeof(targetSurface));
    memset(stagingBacking, 0, sizeof(stagingBacking));
    mockSurfacePtr = targetSurface;
    stagingNonCoherent = true;
    stagingInvalidates = 0;
    surfaceLocks = 0;
    surfaceUnlocks = 0;
    hostAllocResult = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    struct garnet_vt_surface strided = {
        .id = 300, .base = 0x8000, .owner = &device,
        .layout = { .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, .width = 16, .height = 4,
                    .offset = {0, 128}, .pitch = {32, 32}, .bytes = 4096 },
    };
    const uint64_t fallbacksBefore = device.stagingFallbacks;
    assert(garnet_vt_prepare_frame(&device, &strided, image, commands, true, &prepared) == VK_SUCCESS);
    assert(prepared.transfers.usesStaging && device.stagingFallbacks == fallbacksBefore + 1 && retainedOwners == 1);
    /* Simulate GPU writing distinct Y and UV rows into staging buffer (256-byte staging pitch). */
    for (uint32_t row = 0; row < 4; ++row)
        memset(stagingBacking + (size_t)row * 256u, (int)(0x10 + row), 16);
    for (uint32_t row = 0; row < 2; ++row)
        memset(stagingBacking + prepared.transfers.stagingOffsets[1] + (size_t)row * 256u, (int)(0x80 + row), 16);
    /* Transfer-only submit (mirrors AV1 show_existing_frame: videoCommands == VK_NULL_HANDLE). */
    submitTransferOnly = true;
    submittedSteps = 0;
    rejectStep = 9;
    assert(garnet_vt_submit_frame(&video, &prepared, VK_NULL_HANDLE, timeline, 6) == VK_SUCCESS);
    assert(submittedSteps == 1 && prepared.transferSubmitted);
    completedTransfer = 6;
    assert(garnet_vt_retire_frame(&device, &prepared, 0) == VK_SUCCESS);
    assert(stagingInvalidates == 1 && surfaceLocks == 1 && surfaceUnlocks == 1 && !retainedOwners);
    for (uint32_t row = 0; row < 4; ++row) {
        for (uint32_t col = 0; col < 16; ++col) assert(targetSurface[row * 32u + col] == (uint8_t)(0x10 + row));
        assert(targetSurface[row * 32u + 16] == 0xaa); /* stride padding untouched */
    }
    for (uint32_t row = 0; row < 2; ++row) {
        for (uint32_t col = 0; col < 16; ++col) assert(targetSurface[128u + row * 32u + col] == (uint8_t)(0x80 + row));
    }

    /* Cancelled staging decode (never submitted) must release owner WITHOUT overwriting targetSurface. */
    memset(targetSurface, 0x55, sizeof(targetSurface));
    assert(garnet_vt_prepare_frame(&device, &strided, image, commands, true, &prepared) == VK_SUCCESS);
    assert(garnet_vt_retire_frame(&device, &prepared, 0) == VK_SUCCESS);
    assert(targetSurface[0] == 0x55 && !retainedOwners);

    /* Encode staging upload (toSurface == false) flushes non-coherent staging and copies surface -> staging. */
    transferUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    stagingFlushes = 0;
    memset(targetSurface, 0x3c, sizeof(targetSurface));
    memset(stagingBacking, 0, sizeof(stagingBacking));
    assert(garnet_vt_prepare_frame(&device, &strided, image, commands, false, &prepared) == VK_SUCCESS);
    assert(prepared.transfers.usesStaging && stagingFlushes == 1 && stagingBacking[0] == 0x3c &&
           stagingBacking[prepared.transfers.stagingOffsets[1]] == 0x3c);
    assert(garnet_vt_retire_frame(&device, &prepared, 0) == VK_SUCCESS);

    /* Video-only submit (mirrors AV1 hidden-only TU: transfers.count == 0, videoCommands != VK_NULL_HANDLE). */
    struct garnet_vt_frame hiddenOnly = { .toSurface = true };
    submitTransferOnly = false;
    submitVideoOnly = true;
    submittedSteps = 0;
    assert(garnet_vt_submit_frame(&video, &hiddenOnly, videoCommands, timeline, 6) == VK_SUCCESS);
    assert(submittedSteps == 1 && !hiddenOnly.transferSubmitted && hiddenOnly.value == 6);
    completedTransfer = 6;
    assert(garnet_vt_retire_frame(&device, &hiddenOnly, 0) == VK_SUCCESS);

    hostAllocResult = VK_SUCCESS;
    stagingNonCoherent = false;
    submitVideoOnly = false;
    assert(garnet_vt_import_purge(&device) && !retainedOwners);
    activeImportDevice = NULL;
}

static void test_import_cache(void) {
    struct garnet_vt_import_device device = { .lock = PTHREAD_MUTEX_INITIALIZER, .alignment = 4096 };
    const uint64_t frameSize = 24883200; /* 4K P010 ~23.7 MiB */
    const uint64_t imported = garnet_vt_import_size(frameSize, device.alignment);
    uint32_t maxFrames = (uint32_t)(GARNET_VT_IMPORT_BUDGET / imported);
    assert(maxFrames >= GARNET_VT_IMPORT_SLOTS && GARNET_VT_IMPORT_SLOTS == 24u);
    maxFrames = GARNET_VT_IMPORT_SLOTS;
    const struct garnet_vt_import_key surface = { .id = 17, .base = 0x100000, .bytes = imported };
    struct garnet_vt_import_entry evicted = {0};
    for (uint32_t index = 0; index < maxFrames; ++index) {
        struct garnet_vt_import_key key = surface;
        key.id += index;
        key.base += index * imported;
        struct garnet_vt_import_entry *slot = garnet_vt_cache_reserve(&device, key.bytes, &evicted);
        assert(slot && !evicted.memory);
        *slot = (struct garnet_vt_import_entry){ .key = key, .memory = (VkDeviceMemory)(uintptr_t)(index + 1),
            .type = 2, .refs = 1, .age = ++device.age };
    }
    assert(!garnet_vt_cache_reserve(&device, imported, &evicted));
    garnet_vt_cache_unref(&device, (VkDeviceMemory)(uintptr_t)2);
    garnet_vt_cache_unref(&device, (VkDeviceMemory)(uintptr_t)1);
    assert(garnet_vt_cache_acquire(&device, surface, 4) == (VkDeviceMemory)(uintptr_t)1);
    assert(!garnet_vt_cache_acquire(&device, surface, 2));
    garnet_vt_cache_unref(&device, (VkDeviceMemory)(uintptr_t)1);
    assert(garnet_vt_cache_reserve(&device, imported, &evicted) && evicted.memory == (VkDeviceMemory)(uintptr_t)2);
    assert(!garnet_vt_cache_reserve(&device, GARNET_VT_IMPORT_BUDGET + 4096u, &evicted) && !evicted.memory);

    /* Also exercise byte-budget exhaustion independently of the 24-slot cap. */
    struct garnet_vt_import_device budgetDev = { .lock = PTHREAD_MUTEX_INITIALIZER, .alignment = 4096 };
    const uint64_t largeImported = garnet_vt_import_size(96ull << 20, budgetDev.alignment);
    const uint32_t budgetFrames = (uint32_t)(GARNET_VT_IMPORT_BUDGET / largeImported);
    assert(budgetFrames > 0u && budgetFrames < GARNET_VT_IMPORT_SLOTS);
    for (uint32_t index = 0; index < budgetFrames; ++index) {
        struct garnet_vt_import_entry *slot = garnet_vt_cache_reserve(&budgetDev, largeImported, &evicted);
        assert(slot && !evicted.memory);
        *slot = (struct garnet_vt_import_entry){
            .key = { .id = 100u + index, .base = 0x100000ull + index * largeImported, .bytes = largeImported },
            .memory = (VkDeviceMemory)(uintptr_t)(index + 1), .type = 2, .refs = 1, .age = ++budgetDev.age };
    }
    assert(!garnet_vt_cache_reserve(&budgetDev, largeImported, &evicted));
}

static void test_surface_layout(void) {
    uint32_t depth;
    assert(garnet_vt_encode_surface_format('RGBA', &depth) == VK_FORMAT_R8G8B8A8_UNORM && depth == 8);
    assert(garnet_vt_encode_surface_format('l10r', &depth) == VK_FORMAT_A2R10G10B10_UNORM_PACK32 && depth == 10);
    assert(garnet_vt_encode_surface_format('x420', &depth) == VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 && depth == 10);
    assert(garnet_vt_encode_surface_format('420f', &depth) == VK_FORMAT_UNDEFINED);
    assert(garnet_vt_encode_surface_format('xf20', &depth) == VK_FORMAT_UNDEFINED);
    assert(garnet_vt_surface_format(0x6c313072u) == VK_FORMAT_A2R10G10B10_UNORM_PACK32);
    assert(garnet_vt_surface_format(0x76323130u) == VK_FORMAT_UNDEFINED);
    struct garnet_vt_layout layout = {
        .format = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16,
        .width = 3840, .height = 2160, .offset = {0, 16588800},
        .pitch = {7680, 7680}, .bytes = 24883200,
    };
    uint64_t importBytes = 0;
    VkBufferImageCopy copies[2] = {0};
    uint32_t copyCount = 0;
    assert(garnet_vt_whole_surface_copies(&layout, 4096, &importBytes, copies, &copyCount) &&
           copyCount == 2 && importBytes == garnet_vt_import_size(layout.bytes, 4096) &&
           copies[0].bufferOffset == 0 && copies[0].imageSubresource.aspectMask == VK_IMAGE_ASPECT_PLANE_0_BIT &&
           copies[1].bufferOffset == 16588800 && copies[1].imageSubresource.aspectMask == VK_IMAGE_ASPECT_PLANE_1_BIT);

    struct garnet_vt_transfer transfer;
    assert(garnet_vt_transfer_rows(&layout, 4096, 1, 0, &transfer) &&
           transfer.copy.imageSubresource.aspectMask == VK_IMAGE_ASPECT_PLANE_1_BIT);
    struct garnet_vt_layout shifted = layout;
    shifted.offset[1] += 4;
    shifted.bytes += 4096;
    assert(garnet_vt_whole_surface_copies(&shifted, 4096, &importBytes, copies, &copyCount) &&
           copies[1].bufferOffset == 16588804);
    shifted = layout;
    --shifted.bytes;
    shifted.width -= 2;
    assert(garnet_vt_whole_surface_copies(&shifted, 4096, &importBytes, copies, &copyCount) &&
           importBytes == garnet_vt_import_size(shifted.bytes, 4096));
    assert(garnet_vt_transfer_rows(&shifted, 4096, 1, 0, &transfer));
    shifted = layout;
    --shifted.bytes;
    assert(!garnet_vt_whole_surface_copies(&shifted, 4096, &importBytes, copies, &copyCount));
    assert(!garnet_vt_transfer_rows(&shifted, 4096, 1, 0, &transfer));
    shifted = layout;
    shifted.offset[1] += 2;
    shifted.bytes += 4096;
    assert(!garnet_vt_whole_surface_copies(&shifted, 4096, &importBytes, copies, &copyCount));

    /* 8K and 16K P010 fit inside the 4 GiB RDNA4N_IMPORT_MAX_BO for whole-surface import. */
    layout.width = 7680;
    layout.height = 4320;
    layout.pitch[0] = layout.pitch[1] = 16384;
    layout.offset[1] = (uint64_t)layout.pitch[0] * layout.height;
    layout.bytes = layout.offset[1] + (uint64_t)layout.pitch[1] * (layout.height / 2);
    assert(garnet_vt_whole_surface_copies(&layout, 4096, &importBytes, copies, &copyCount) &&
           copyCount == 2 && importBytes == layout.bytes && importBytes <= RDNA4N_IMPORT_MAX_BO);

    layout.width = 15360;
    layout.height = 8640;
    layout.pitch[0] = layout.pitch[1] = 32768;
    layout.offset[1] = (uint64_t)layout.pitch[0] * layout.height;
    layout.bytes = layout.offset[1] + (uint64_t)layout.pitch[1] * (layout.height / 2);
    assert(garnet_vt_whole_surface_copies(&layout, 4096, &importBytes, copies, &copyCount) &&
           copyCount == 2 && importBytes == layout.bytes && importBytes <= RDNA4N_IMPORT_MAX_BO);

    /* A synthetic >4 GiB surface exceeds RDNA4N_IMPORT_MAX_BO: whole-surface rejects, chunking succeeds. */
    layout.width = 65536;
    layout.height = 33280;
    layout.pitch[0] = layout.pitch[1] = 131072;
    layout.offset[1] = (uint64_t)layout.pitch[0] * layout.height;
    layout.bytes = layout.offset[1] + (uint64_t)layout.pitch[1] * (layout.height / 2);
    assert(!garnet_vt_whole_surface_copies(&layout, 4096, &importBytes, copies, &copyCount));
    uint64_t stagingBytes = 0, stagingOffsets[2] = {0};
    uint32_t stagingPitches[2] = {0};
    assert(garnet_vt_staging_copies(&layout, &stagingBytes, stagingOffsets, stagingPitches, copies, &copyCount) &&
           copyCount == 2 && stagingBytes > RDNA4N_IMPORT_MAX_BO && stagingOffsets[0] == 0 && stagingOffsets[1] > 0);
    assert(garnet_vt_transfer_rows(&layout, 4096, 0, 0, &transfer));
    const uint32_t firstRows = transfer.copy.imageExtent.height;
    assert(firstRows == 32768 && transfer.importSize == RDNA4N_IMPORT_MAX_BO);
    assert(garnet_vt_transfer_rows(&layout, 4096, 0, firstRows, &transfer));
    assert(transfer.copy.imageOffset.y == (int32_t)firstRows && transfer.copy.imageExtent.height == 512 &&
           transfer.importOffset == RDNA4N_IMPORT_MAX_BO);
    layout.offset[1] -= layout.pitch[0];
    assert(!garnet_vt_transfer_rows(&layout, 4096, 1, 0, &transfer));
}

static unsigned instancesDestroyed, devicesDestroyed;
static unsigned queuesCreated;
static bool offerVideo;
static bool hideComputeFamily;

static VKAPI_ATTR VkResult VKAPI_CALL create_instance(const VkInstanceCreateInfo *info,
        const VkAllocationCallbacks *allocator, VkInstance *instance) {
    (void)allocator;
    assert(!info->enabledExtensionCount && info->pApplicationInfo->apiVersion == VK_API_VERSION_1_3);
    *instance = (VkInstance)(uintptr_t)1;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL destroy_instance(VkInstance instance, const VkAllocationCallbacks *allocator) {
    (void)allocator;
    assert(instance);
    ++instancesDestroyed;
}

static VKAPI_ATTR VkResult VKAPI_CALL enumerate_devices(VkInstance instance, uint32_t *count, VkPhysicalDevice *devices) {
    assert(instance);
    if (devices) devices[0] = (VkPhysicalDevice)(uintptr_t)2;
    *count = 1;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL enumerate_extensions(VkPhysicalDevice physical, const char *layer,
        uint32_t *count, VkExtensionProperties *extensions) {
    assert(physical && !layer);
    const VkExtensionProperties supported[] = {
        {VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME, 1}, {VK_KHR_VIDEO_QUEUE_EXTENSION_NAME, 1},
        {VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME, 1}, {VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME, 1},
    };
    *count = offerVideo ? sizeof(supported) / sizeof(supported[0]) : 1;
    if (extensions) memcpy(extensions, supported, *count * sizeof(*extensions));
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL query_families(VkPhysicalDevice physical, uint32_t *count, VkQueueFamilyProperties *families) {
    assert(physical);
    const VkQueueFamilyProperties available[] = {
        { .queueFlags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT, .queueCount = 1 },
        { .queueFlags = VK_QUEUE_VIDEO_DECODE_BIT_KHR, .queueCount = 1 },
        { .queueFlags = VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT, .queueCount = 1 },
    };
    *count = hideComputeFamily ? 2u : (uint32_t)(sizeof(available) / sizeof(available[0]));
    if (families) memcpy(families, available, *count * sizeof(*available));
}

static VKAPI_ATTR VkResult VKAPI_CALL create_device(VkPhysicalDevice physical, const VkDeviceCreateInfo *info,
        const VkAllocationCallbacks *allocator, VkDevice *device) {
    (void)allocator;
    assert(physical && info->enabledExtensionCount == 4);
    assert(info->pQueueCreateInfos[0].queueFamilyIndex == 1);
    if (info->queueCreateInfoCount == 2)
        assert(info->pQueueCreateInfos[1].queueFamilyIndex == (hideComputeFamily ? 0u : 2u));
    const VkPhysicalDeviceVulkan12Features *features = info->pNext;
    assert(features->timelineSemaphore && ((const VkPhysicalDeviceVulkan13Features *)features->pNext)->synchronization2);
    queuesCreated = info->queueCreateInfoCount;
    *device = (VkDevice)(uintptr_t)3;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL destroy_device(VkDevice device, const VkAllocationCallbacks *allocator) {
    (void)allocator;
    assert(device);
    ++devicesDestroyed;
}

static VKAPI_ATTR void VKAPI_CALL get_queue(VkDevice device, uint32_t family, uint32_t index, VkQueue *queue) {
    assert(device && !index && (family == 0 || family == 1 || family == 2));
    *queue = (VkQueue)(uintptr_t)(family + 1);
}

static VKAPI_ATTR VkResult VKAPI_CALL queue_submit(VkQueue queue, uint32_t count, const VkSubmitInfo *infos, VkFence fence) {
    (void)infos;
    (void)fence;
    assert(queue && !count);
    return VK_SUCCESS;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL device_proc(VkDevice device, const char *name) {
    assert(device);
    if (!strcmp(name, "vkGetDeviceQueue")) return (PFN_vkVoidFunction)&get_queue;
    if (!strcmp(name, "vkQueueSubmit")) return (PFN_vkVoidFunction)&queue_submit;
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL instance_proc(VkInstance instance, const char *name) {
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)&create_instance;
    assert(instance);
    if (!strcmp(name, "vkDestroyInstance")) return (PFN_vkVoidFunction)&destroy_instance;
    if (!strcmp(name, "vkEnumeratePhysicalDevices")) return (PFN_vkVoidFunction)&enumerate_devices;
    if (!strcmp(name, "vkEnumerateDeviceExtensionProperties")) return (PFN_vkVoidFunction)&enumerate_extensions;
    if (!strcmp(name, "vkGetPhysicalDeviceQueueFamilyProperties")) return (PFN_vkVoidFunction)&query_families;
    if (!strcmp(name, "vkGetPhysicalDeviceFeatures2")) return (PFN_vkVoidFunction)&query_features;
    if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)&create_device;
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)&destroy_device;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)&device_proc;
    return NULL;
}

static void test_standalone_device(void) {
    char path[128];
    assert(garnet_vt_radv_path("/bundle/Contents/MacOS/libgarnetvt.dylib", path, sizeof(path)) &&
           !strcmp(path, "/bundle/Contents/Resources/libvulkan_radeon.dylib"));
    assert(!garnet_vt_radv_path("/bundle/Contents/MacOS/libgarnetvt.dylib", path, 8));
    assert(!garnet_vt_radv_path("/bundle/Contents/Other/libgarnetvt.dylib", path, sizeof(path)));
    struct garnet_vt_device standalone;
    assert(garnet_vt_acquire_device(&standalone, NULL, &instance_proc, VK_QUEUE_VIDEO_DECODE_BIT_KHR, false) ==
           VK_ERROR_FEATURE_NOT_PRESENT);
    assert(!standalone.handles.device && instancesDestroyed == 1 && !queuesCreated);
    offerVideo = true;
    assert(garnet_vt_acquire_device(&standalone, NULL, &instance_proc, VK_QUEUE_VIDEO_DECODE_BIT_KHR, false) == VK_SUCCESS);
    assert(queuesCreated == 1 && standalone.handles.videoFamily == 1 && !standalone.handles.graphicsQueue);
    garnet_vt_close_device(&standalone);
    assert(garnet_vt_acquire_device(&standalone, NULL, &instance_proc, VK_QUEUE_VIDEO_DECODE_BIT_KHR, true) == VK_SUCCESS);
    assert(queuesCreated == 2 && standalone.handles.videoFamily == 1 && standalone.handles.graphicsFamily == 2 &&
           standalone.handles.submit(standalone.handles.graphicsQueue, 0, NULL, VK_NULL_HANDLE) == VK_SUCCESS);
    garnet_vt_close_device(&standalone);
    assert(instancesDestroyed == 3 && devicesDestroyed == 2);
}

static int share_video_device(VkQueueFlagBits direction, struct garnet_video_device *out) {
    if (direction != VK_QUEUE_VIDEO_DECODE_BIT_KHR) return 0;
    *out = (struct garnet_video_device){ .device = (VkDevice)(uintptr_t)3, .videoQueue = (VkQueue)(uintptr_t)2,
        .videoFamily = 1, .submit = &queue_submit };
    return 1;
}

static int share_metal_video_device(VkQueueFlagBits direction, struct garnet_video_device *out) {
    if (direction != VK_QUEUE_VIDEO_DECODE_BIT_KHR) return 0;
    *out = (struct garnet_video_device){
        .instance = (VkInstance)(uintptr_t)1,
        .physicalDevice = (VkPhysicalDevice)(uintptr_t)2,
        .device = (VkDevice)(uintptr_t)99,
        .graphicsQueue = (VkQueue)(uintptr_t)98,
        .videoQueue = (VkQueue)(uintptr_t)97,
        .graphicsFamily = 0,
        .videoFamily = 1,
        .getInstanceProcAddr = &instance_proc,
        .getDeviceProcAddr = &device_proc,
        .submit = &queue_submit,
    };
    return 1;
}

static void test_shared_device(void) {
    struct garnet_vt_device device;
    assert(garnet_vt_acquire_device(&device, &share_video_device, &instance_proc,
                                    VK_QUEUE_VIDEO_DECODE_BIT_KHR, false) == VK_SUCCESS);
    assert(device.handles.submit(device.handles.videoQueue, 0, NULL, VK_NULL_HANDLE) == VK_SUCCESS);
    garnet_vt_close_device(&device);
    assert(instancesDestroyed == 3 && devicesDestroyed == 2);
    assert(garnet_vt_acquire_device(&device, &share_video_device, &instance_proc,
                                    VK_QUEUE_VIDEO_DECODE_BIT_KHR, true) == VK_ERROR_FEATURE_NOT_PRESENT);
    assert(garnet_vt_acquire_device(&device, &share_video_device, &instance_proc,
                                    VK_QUEUE_VIDEO_ENCODE_BIT_KHR, false) == VK_ERROR_FEATURE_NOT_PRESENT);
    assert(!device.handles.device && instancesDestroyed == 3 && devicesDestroyed == 2);
    garnet_vt_attach_metal_v2(&share_video_device);
    assert(garnet_vt_acquire_device(&device, NULL, &instance_proc, VK_QUEUE_VIDEO_DECODE_BIT_KHR, false) == VK_SUCCESS);
    assert(device.handles.videoQueue == (VkQueue)(uintptr_t)2);
    garnet_vt_close_device(&device);
    assert(instancesDestroyed == 3 && devicesDestroyed == 2);

    /* When Metal provides instance + physicalDevice + GIPA, VT must isolate onto a dedicated
     * VkDevice so a VCN submit failure cannot call radv_queue_set_lost() on Metal's VkDevice. */
    assert(garnet_vt_acquire_device(&device, &share_metal_video_device, NULL,
                                    VK_QUEUE_VIDEO_DECODE_BIT_KHR, true) == VK_SUCCESS);
    assert(device.handles.instance == (VkInstance)(uintptr_t)1 &&
           device.handles.physicalDevice == (VkPhysicalDevice)(uintptr_t)2 &&
           device.handles.device == (VkDevice)(uintptr_t)3 &&
           device.handles.videoFamily == 1 && device.handles.graphicsFamily == 2 &&
           device.destroyDevice == &destroy_device && !device.destroyInstance);
    garnet_vt_close_device(&device);
    assert(instancesDestroyed == 3 && devicesDestroyed == 3);

    /* Verify transfer-queue fallback to graphics+compute+transfer family 0 when async compute is off. */
    hideComputeFamily = true;
    assert(garnet_vt_acquire_device(&device, &share_metal_video_device, NULL,
                                    VK_QUEUE_VIDEO_DECODE_BIT_KHR, true) == VK_SUCCESS);
    assert(device.handles.device == (VkDevice)(uintptr_t)3 &&
           device.handles.videoFamily == 1 && device.handles.graphicsFamily == 0 &&
           device.handles.graphicsQueue == (VkQueue)(uintptr_t)1);
    garnet_vt_close_device(&device);
    hideComputeFamily = false;
    assert(instancesDestroyed == 3 && devicesDestroyed == 4);
}

static unsigned sessionAllocations, freedSessionMemory;
static bool videoSessionAlive, bindingsCompleted, failSecondAllocation, parametersAlive, failParameters;
static const void *expectedParameters;
static unsigned codingStep;
static bool expectParsedH264;
static const VkVideoPictureResourceInfoKHR *expectedIdrReference;
static const VkVideoPictureResourceInfoKHR *expectedInterReference;
static unsigned vp9Frame;
static unsigned hevcFrame;
static bool hevcPredictedRps;
static unsigned av1Frame;
static bool av1NoRefresh;
static VkQueryPool feedbackPool;
static uint32_t feedbackResults[3];
static VkResult feedbackResult;
static bool feedbackReset;
static bool expectH264Encode;
static bool expectH265Encode;
static bool expectAV1Encode;
static bool expectedIdr;
static bool encodeHostVisible;

static bool encoding_fixture(void) {
    return expectH264Encode || expectH265Encode || expectAV1Encode;
}

static VKAPI_ATTR void VKAPI_CALL begin_coding(VkCommandBuffer commands, const VkVideoBeginCodingInfoKHR *info) {
    assert(commands && codingStep == 0 && info->sType == VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR &&
           info->videoSession == (VkVideoSessionKHR)(uintptr_t)4);
    if (vp9Frame) {
        assert(!info->videoSessionParameters && info->referenceSlotCount == vp9Frame);
        assert(info->pReferenceSlots[vp9Frame - 1].slotIndex == -1 &&
               info->pReferenceSlots[vp9Frame - 1].pPictureResource->imageViewBinding == (VkImageView)(uintptr_t)vp9Frame);
    } else {
        assert(info->videoSessionParameters == (VkVideoSessionParametersKHR)(uintptr_t)5 && parametersAlive);
    }
    if (expectedIdrReference)
        assert(info->referenceSlotCount == 1 && info->pReferenceSlots->slotIndex == -1 &&
               info->pReferenceSlots->pPictureResource == expectedIdrReference);
    if (expectedInterReference)
        assert(info->referenceSlotCount == 2 && info->pReferenceSlots[0].slotIndex == 0 &&
               info->pReferenceSlots[1].slotIndex == -1 && info->pReferenceSlots[1].pPictureResource == expectedInterReference);
    if (encoding_fixture() && !expectedIdr) {
        const VkVideoEncodeRateControlInfoKHR *rate = info->pNext;
        assert(rate && rate->rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR);
    }
    ++codingStep;
}

static VKAPI_ATTR void VKAPI_CALL reset_coding(VkCommandBuffer commands, const VkVideoCodingControlInfoKHR *info) {
    const VkVideoCodingControlFlagsKHR flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR |
        (encoding_fixture() ? VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR : 0);
    assert(commands && codingStep == 1 && info->flags == flags);
    if (encoding_fixture()) {
        const VkVideoEncodeRateControlInfoKHR *rate = info->pNext;
        assert(rate && rate->rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR);
    }
    ++codingStep;
}

static VKAPI_ATTR void VKAPI_CALL decode_picture(VkCommandBuffer commands, const VkVideoDecodeInfoKHR *info) {
    if (av1Frame) {
        const VkVideoDecodeAV1PictureInfoKHR *picture = info->pNext;
        const StdVideoDecodeAV1PictureInfo *standard = picture->pStdPictureInfo;
        if (av1Frame == 3) {
            assert(commands && codingStep == 2 && picture->tileCount == 2 && standard->pTileInfo->TileCols == 2 &&
                   standard->pTileInfo->TileRows == 1 && standard->pTileInfo->pMiColStarts[1] == 32 &&
                   picture->pTileOffsets[0] == 140 && picture->pTileOffsets[1] == 148 &&
                   picture->pTileSizes[0] == 8 && picture->pTileSizes[1] == 8 && standard->flags.apply_grain &&
                   standard->pFilmGrain->grain_seed == 45231 && standard->pFilmGrain->num_y_points == 14 &&
                   standard->pFilmGrain->flags.clip_to_restricted_range);
            const StdVideoAV1FilmGrain *grain = standard->pFilmGrain;
            assert(grain->ar_coeff_lag == 2 &&
                   (uint8_t)grain->ar_coeffs_y_plus_128[0] == 128 && (uint8_t)grain->ar_coeffs_y_plus_128[2] == 70 &&
                   (uint8_t)grain->ar_coeffs_cb_plus_128[0] == 128 && (uint8_t)grain->ar_coeffs_cb_plus_128[2] == 79 &&
                   (uint8_t)grain->ar_coeffs_cr_plus_128[0] == 128 && (uint8_t)grain->ar_coeffs_cr_plus_128[2] == 81);
            ++codingStep;
            return;
        }
        assert(commands && codingStep == (av1Frame == 1 ? 2u : 1u) && picture->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PICTURE_INFO_KHR &&
               picture->tileCount == 1 && standard->pTileInfo->TileCols == 1 && standard->pTileInfo->TileRows == 1 &&
               standard->OrderHint == av1Frame - 1 && info->referenceSlotCount == av1Frame - 1 &&
               info->pSetupReferenceSlot && info->pSetupReferenceSlot->slotIndex == (int32_t)av1Frame - 1 &&
               standard->pQuantization->base_q_idx == (av1Frame == 1 ? 32 : 128));
        if (av1Frame == 1) {
            assert(standard->frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY && picture->frameHeaderOffset == 14 &&
                   picture->pTileOffsets[0] == 26 && picture->pTileSizes[0] == 7 && picture->referenceNameSlotIndices[0] == -1);
        } else {
            assert(standard->frame_type == STD_VIDEO_AV1_FRAME_TYPE_INTER && picture->frameHeaderOffset == 2 &&
                   picture->pTileOffsets[0] == 20 && picture->pTileSizes[0] == 2 && picture->referenceNameSlotIndices[6] == 0);
            assert(standard->refresh_frame_flags == (av1NoRefresh ? 0 : 2));
        }
        ++codingStep;
        return;
    }
    if (hevcFrame) {
        const VkVideoDecodeH265PictureInfoKHR *picture = info->pNext;
        const StdVideoDecodeH265PictureInfo *standard = picture->pStdPictureInfo;
        assert(commands && codingStep == (hevcFrame == 1 ? 2u : 1u) && picture->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR &&
               picture->sliceSegmentCount == 1 && picture->pSliceSegmentOffsets[0] == 0 && standard->flags.IsReference &&
               standard->flags.IdrPicFlag == (hevcFrame == 1) && standard->PicOrderCntVal == (int32_t)hevcFrame - 1 &&
               info->referenceSlotCount == hevcFrame - 1 && info->pSetupReferenceSlot->slotIndex == (int32_t)hevcFrame - 1);
        if (hevcFrame == 1) assert(standard->RefPicSetStCurrBefore[0] == 255 && !standard->NumBitsForSTRefPicSetInSlice);
        else assert(standard->RefPicSetStCurrBefore[0] == 0 && standard->RefPicSetStCurrBefore[1] == 255 &&
                    standard->RefPicSetStCurrAfter[0] == 255 && info->pReferenceSlots->slotIndex == 0 &&
                    (hevcPredictedRps ? standard->NumBitsForSTRefPicSetInSlice == 7 && standard->NumDeltaPocsOfRefRpsIdx == 1 :
                     standard->NumBitsForSTRefPicSetInSlice && !standard->NumDeltaPocsOfRefRpsIdx));
        ++codingStep;
        return;
    }
    if (vp9Frame) {
        const VkVideoDecodeVP9PictureInfoKHR *picture = info->pNext;
        assert(commands && codingStep == 3 - vp9Frame && picture->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PICTURE_INFO_KHR &&
               info->srcBufferRange == 256 && info->pSetupReferenceSlot->slotIndex == (int32_t)vp9Frame - 1 &&
               info->pSetupReferenceSlot->pPictureResource->imageViewBinding == (VkImageView)(uintptr_t)vp9Frame);
        assert(info->referenceSlotCount == vp9Frame - 1);
        if (vp9Frame == 2) {
            assert(info->pReferenceSlots[0].slotIndex == 0 && picture->referenceNameSlotIndices[0] == 0 &&
                   picture->referenceNameSlotIndices[1] == 0 && picture->referenceNameSlotIndices[2] == 0);
        }
        ++codingStep;
        return;
    }
    const VkVideoDecodeH264PictureInfoKHR *picture = info->pNext;
    assert(commands && codingStep == (expectedInterReference ? 1u : 2u) && picture);
    if (expectedIdrReference) {
        assert(picture->sliceCount == 1 && picture->pSliceOffsets[0] == 0 && picture->pStdPictureInfo->flags.IdrPicFlag);
        assert(info->srcBuffer && !info->srcBufferOffset && info->srcBufferRange == 256 && !info->referenceSlotCount &&
               info->pSetupReferenceSlot && info->pSetupReferenceSlot->slotIndex == 0 &&
               info->pSetupReferenceSlot->pPictureResource == expectedIdrReference && info->dstPictureResource.imageViewBinding);
        const VkVideoDecodeH264DpbSlotInfoKHR *dpb = info->pSetupReferenceSlot->pNext;
        assert(dpb->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR &&
               dpb->pStdReferenceInfo->FrameNum == 0);
    } else if (expectedInterReference) {
        assert(!picture->pStdPictureInfo->flags.IdrPicFlag && picture->pStdPictureInfo->PicOrderCnt[0] == 4 &&
               info->referenceSlotCount == 1 && info->pReferenceSlots[0].slotIndex == 0 && info->pSetupReferenceSlot->slotIndex == 1);
        const VkVideoDecodeH264DpbSlotInfoKHR *dpb = info->pReferenceSlots[0].pNext;
        assert(dpb->pStdReferenceInfo->FrameNum == 0);
    } else {
        assert(picture->sliceCount == 2 && picture->pSliceOffsets[1] == 6);
    }
    ++codingStep;
}

static VKAPI_ATTR void VKAPI_CALL encode_picture(VkCommandBuffer commands, const VkVideoEncodeInfoKHR *info) {
    if (expectAV1Encode) {
        const VkVideoEncodeAV1PictureInfoKHR *picture = info->pNext;
        const StdVideoEncodeAV1PictureInfo *standard = picture->pStdPictureInfo;
        assert(commands && codingStep == (expectedIdr ? 3u : 2u) && picture->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PICTURE_INFO_KHR &&
               picture->constantQIndex == 128 && standard->flags.show_frame && standard->flags.render_and_frame_size_different &&
               standard->render_height_minus_1 == 1079 && info->pSetupReferenceSlot->slotIndex == !expectedIdr);
        if (expectedIdr) assert(!info->referenceSlotCount && picture->referenceNameSlotIndices[0] == -1 &&
            picture->predictionMode == VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_INTRA_ONLY_KHR && standard->refresh_frame_flags == 255);
        else assert(info->referenceSlotCount == 1 && info->pReferenceSlots->slotIndex == 0 && picture->referenceNameSlotIndices[0] == 0 &&
            picture->referenceNameSlotIndices[1] == -1 && standard->frame_type == STD_VIDEO_AV1_FRAME_TYPE_INTER &&
            picture->predictionMode == VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_SINGLE_REFERENCE_KHR && standard->refresh_frame_flags == 1);
        ++codingStep;
        return;
    }
    if (expectH265Encode) {
        const VkVideoEncodeH265PictureInfoKHR *picture = info->pNext;
        const StdVideoEncodeH265PictureInfo *standard = picture->pStdPictureInfo;
        assert(commands && codingStep == (expectedIdr ? 3u : 2u) &&
               picture->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PICTURE_INFO_KHR && picture->naluSliceSegmentEntryCount == 1 &&
               picture->pNaluSliceSegmentEntries->constantQp == 24 && info->pSetupReferenceSlot->slotIndex == !expectedIdr &&
               standard->flags.IrapPicFlag == expectedIdr && standard->PicOrderCntVal == !expectedIdr);
        if (expectedIdr) assert(!info->referenceSlotCount && standard->pic_type == STD_VIDEO_H265_PICTURE_TYPE_IDR);
        else assert(info->referenceSlotCount == 1 && info->pReferenceSlots->slotIndex == 0 &&
                    standard->pic_type == STD_VIDEO_H265_PICTURE_TYPE_P && standard->pRefLists->RefPicList0[0] == 0 &&
                    standard->pShortTermRefPicSet->num_negative_pics == 1 && standard->pShortTermRefPicSet->used_by_curr_pic_s0_flag == 1 &&
                    standard->pShortTermRefPicSet->delta_poc_s0_minus1[0] == 0);
        ++codingStep;
        return;
    }
    const VkVideoEncodeH264PictureInfoKHR *picture = info->pNext;
    assert(commands && codingStep == (expectH264Encode && !expectedIdr ? 2u : 3u) && picture &&
           picture->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PICTURE_INFO_KHR);
    if (expectH264Encode) {
        assert(picture->pStdPictureInfo->flags.IdrPicFlag == expectedIdr && picture->pStdPictureInfo->flags.is_reference &&
               picture->pStdPictureInfo->frame_num == (expectedIdr ? 0u : 1u) && picture->naluSliceEntryCount == 1 &&
               picture->pNaluSliceEntries->constantQp == 24 && info->pSetupReferenceSlot->slotIndex == (expectedIdr ? 0 : 1));
        if (expectedIdr) assert(!info->referenceSlotCount && picture->pStdPictureInfo->primary_pic_type == STD_VIDEO_H264_PICTURE_TYPE_IDR);
        else assert(info->referenceSlotCount == 1 && info->pReferenceSlots->slotIndex == 0 &&
                    picture->pStdPictureInfo->pRefLists->RefPicList0[0] == 0);
    }
    ++codingStep;
}

static VKAPI_ATTR void VKAPI_CALL end_coding(VkCommandBuffer commands, const VkVideoEndCodingInfoKHR *info) {
    const unsigned querySteps = encoding_fixture() && !expectedIdr ? 4 : 5;
    assert(commands && codingStep == (feedbackPool ? querySteps : expectedInterReference || vp9Frame == 2 || hevcFrame == 2 || av1Frame == 2 ? 2u : 3u) &&
           info->sType == VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR);
    ++codingStep;
}

static VKAPI_ATTR void VKAPI_CALL encode_host_barrier(VkCommandBuffer commands, const VkDependencyInfo *info) {
    assert(commands && info->bufferMemoryBarrierCount == 1 && !info->imageMemoryBarrierCount);
    const VkBufferMemoryBarrier2 *barrier = info->pBufferMemoryBarriers;
    assert(codingStep == (encoding_fixture() && !expectedIdr ? 5u : 6u) &&
           barrier->buffer == (VkBuffer)(uintptr_t)7 && barrier->offset == 0 &&
           barrier->size == (encoding_fixture() ? 512u : 256u) &&
           barrier->srcStageMask == VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR &&
           barrier->srcAccessMask == VK_ACCESS_2_VIDEO_ENCODE_WRITE_BIT_KHR &&
           barrier->dstStageMask == VK_PIPELINE_STAGE_2_HOST_BIT && barrier->dstAccessMask == VK_ACCESS_2_HOST_READ_BIT &&
           barrier->srcQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED && barrier->dstQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED);
    encodeHostVisible = true;
}

static VKAPI_ATTR void VKAPI_CALL begin_feedback(VkCommandBuffer commands, VkQueryPool pool, uint32_t query, VkQueryControlFlags flags) {
    assert(commands && pool == feedbackPool && !query && !flags && codingStep == (encoding_fixture() && !expectedIdr ? 1u : 2u));
    ++codingStep;
}

static VKAPI_ATTR void VKAPI_CALL end_feedback(VkCommandBuffer commands, VkQueryPool pool, uint32_t query) {
    assert(commands && pool == feedbackPool && !query && codingStep == (encoding_fixture() && !expectedIdr ? 3u : 4u));
    ++codingStep;
}

static VKAPI_ATTR VkResult VKAPI_CALL read_feedback(VkDevice device, VkQueryPool pool, uint32_t first, uint32_t count,
        size_t size, void *data, VkDeviceSize stride, VkQueryResultFlags flags) {
    assert(device && pool == feedbackPool && !first && count == 1 && size == sizeof(feedbackResults) &&
           stride == size && flags == VK_QUERY_RESULT_WITH_STATUS_BIT_KHR);
    if (feedbackResult == VK_SUCCESS) memcpy(data, feedbackResults, size);
    return feedbackResult;
}

static VKAPI_ATTR VkResult VKAPI_CALL create_feedback(VkDevice device, const VkQueryPoolCreateInfo *info,
        const VkAllocationCallbacks *allocator, VkQueryPool *pool) {
    const VkQueryPoolVideoEncodeFeedbackCreateInfoKHR *feedback = info->pNext;
    const VkVideoProfileInfoKHR *profile = feedback->pNext;
    assert(device && !allocator && info->queryType == VK_QUERY_TYPE_VIDEO_ENCODE_FEEDBACK_KHR && info->queryCount == 1 &&
           feedback->sType == VK_STRUCTURE_TYPE_QUERY_POOL_VIDEO_ENCODE_FEEDBACK_CREATE_INFO_KHR &&
           feedback->encodeFeedbackFlags == (VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BUFFER_OFFSET_BIT_KHR |
                                              VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BYTES_WRITTEN_BIT_KHR) &&
           profile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR);
    *pool = (VkQueryPool)(uintptr_t)9;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL reset_feedback(VkDevice device, VkQueryPool pool, uint32_t first, uint32_t count) {
    assert(device && pool == (VkQueryPool)(uintptr_t)9 && !first && count == 1);
    feedbackReset = true;
}

static VKAPI_ATTR VkResult VKAPI_CALL create_video_session(VkDevice device, const VkVideoSessionCreateInfoKHR *info,
        const VkAllocationCallbacks *allocator, VkVideoSessionKHR *session) {
    assert(device && !allocator && info->queueFamilyIndex == 1);
    if (expectParsedH264) {
        assert(info->maxCodedExtent.width == 320 && info->maxCodedExtent.height == 192 &&
               info->maxDpbSlots == 5 && info->maxActiveReferencePictures == 4 &&
               info->pVideoProfile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR);
    }
    if (info->pVideoProfile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR)
        assert(info->maxDpbSlots == 9 && info->maxActiveReferencePictures == 7);
    videoSessionAlive = true;
    bindingsCompleted = false;
    *session = (VkVideoSessionKHR)(uintptr_t)4;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL destroy_video_session(VkDevice device, VkVideoSessionKHR session,
        const VkAllocationCallbacks *allocator) {
    assert(device && session && !allocator && videoSessionAlive && !parametersAlive);
    videoSessionAlive = false;
}

static VKAPI_ATTR VkResult VKAPI_CALL get_session_memory(VkDevice device, VkVideoSessionKHR session,
        uint32_t *count, VkVideoSessionMemoryRequirementsKHR *requirements) {
    assert(device && session && videoSessionAlive);
    if (requirements) {
        assert(*count == 2);
        for (uint32_t index = 0; index < *count; ++index) {
            assert(requirements[index].sType == VK_STRUCTURE_TYPE_VIDEO_SESSION_MEMORY_REQUIREMENTS_KHR);
            requirements[index].memoryBindIndex = index * 4;
            requirements[index].memoryRequirements = (VkMemoryRequirements){ .size = 4096u << index,
                .alignment = 4096, .memoryTypeBits = 2u << index };
        }
    }
    *count = 2;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL allocate_session_memory(VkDevice device, const VkMemoryAllocateInfo *info,
        const VkAllocationCallbacks *allocator, VkDeviceMemory *memory) {
    assert(device && info && !allocator && videoSessionAlive);
    ++sessionAllocations;
    if (failSecondAllocation && info->memoryTypeIndex == 2) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    assert(info->allocationSize == (info->memoryTypeIndex == 1 ? 4096u : 8192u));
    *memory = (VkDeviceMemory)(uintptr_t)info->memoryTypeIndex;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL free_session_memory(VkDevice device, VkDeviceMemory memory,
        const VkAllocationCallbacks *allocator) {
    assert(device && memory && !allocator && !videoSessionAlive);
    ++freedSessionMemory;
}

static VKAPI_ATTR VkResult VKAPI_CALL bind_video_session(VkDevice device, VkVideoSessionKHR session, uint32_t count,
        const VkBindVideoSessionMemoryInfoKHR *binds) {
    assert(device && session && videoSessionAlive && count == 2);
    assert(binds[0].memoryBindIndex == 0 && binds[1].memoryBindIndex == 4 &&
           binds[0].memorySize == 4096 && binds[1].memorySize == 8192);
    bindingsCompleted = true;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL create_video_parameters(VkDevice device, const VkVideoSessionParametersCreateInfoKHR *info,
        const VkAllocationCallbacks *allocator, VkVideoSessionParametersKHR *parameters) {
    assert(device && !allocator && info->videoSession == (VkVideoSessionKHR)(uintptr_t)4 && bindingsCompleted &&
           info->sType == VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR && info->pNext == expectedParameters);
    if (failParameters) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    parametersAlive = true;
    *parameters = (VkVideoSessionParametersKHR)(uintptr_t)5;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL destroy_video_parameters(VkDevice device, VkVideoSessionParametersKHR parameters,
        const VkAllocationCallbacks *allocator) {
    assert(device && !allocator && videoSessionAlive && parametersAlive && parameters == (VkVideoSessionParametersKHR)(uintptr_t)5);
    parametersAlive = false;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL session_proc(VkDevice device, const char *name) {
    assert(device);
    if (!strcmp(name, "vkCreateVideoSessionKHR")) return (PFN_vkVoidFunction)&create_video_session;
    if (!strcmp(name, "vkDestroyVideoSessionKHR")) return (PFN_vkVoidFunction)&destroy_video_session;
    if (!strcmp(name, "vkGetVideoSessionMemoryRequirementsKHR")) return (PFN_vkVoidFunction)&get_session_memory;
    if (!strcmp(name, "vkBindVideoSessionMemoryKHR")) return (PFN_vkVoidFunction)&bind_video_session;
    if (!strcmp(name, "vkCreateVideoSessionParametersKHR")) return (PFN_vkVoidFunction)&create_video_parameters;
    if (!strcmp(name, "vkDestroyVideoSessionParametersKHR")) return (PFN_vkVoidFunction)&destroy_video_parameters;
    if (!strcmp(name, "vkCmdBeginVideoCodingKHR")) return (PFN_vkVoidFunction)&begin_coding;
    if (!strcmp(name, "vkCmdControlVideoCodingKHR")) return (PFN_vkVoidFunction)&reset_coding;
    if (!strcmp(name, "vkCmdDecodeVideoKHR")) return (PFN_vkVoidFunction)&decode_picture;
    if (!strcmp(name, "vkCmdEncodeVideoKHR")) return (PFN_vkVoidFunction)&encode_picture;
    if (!strcmp(name, "vkCmdEndVideoCodingKHR")) return (PFN_vkVoidFunction)&end_coding;
    if (!strcmp(name, "vkCmdPipelineBarrier2")) return (PFN_vkVoidFunction)&encode_host_barrier;
    if (!strcmp(name, "vkCmdBeginQuery")) return (PFN_vkVoidFunction)&begin_feedback;
    if (!strcmp(name, "vkCmdEndQuery")) return (PFN_vkVoidFunction)&end_feedback;
    if (!strcmp(name, "vkGetQueryPoolResults")) return (PFN_vkVoidFunction)&read_feedback;
    if (!strcmp(name, "vkCreateQueryPool")) return (PFN_vkVoidFunction)&create_feedback;
    if (!strcmp(name, "vkResetQueryPool")) return (PFN_vkVoidFunction)&reset_feedback;
    if (!strcmp(name, "vkAllocateMemory")) return (PFN_vkVoidFunction)&allocate_session_memory;
    if (!strcmp(name, "vkFreeMemory")) return (PFN_vkVoidFunction)&free_session_memory;
    return NULL;
}

static VKAPI_ATTR VkResult VKAPI_CALL session_video_capabilities(VkPhysicalDevice physical,
        const VkVideoProfileInfoKHR *profile, VkVideoCapabilitiesKHR *capabilities) {
    assert(physical);
    capabilities->minCodedExtent = (VkExtent2D){64, 64};
    capabilities->maxCodedExtent = (VkExtent2D){4096, 4096};
    capabilities->maxDpbSlots = 17;
    capabilities->maxActiveReferencePictures = 16;
    capabilities->minBitstreamBufferOffsetAlignment = 128;
    capabilities->minBitstreamBufferSizeAlignment = 256;
    if (profile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) {
        capabilities->maxDpbSlots = 9;
        capabilities->maxActiveReferencePictures = 7;
        return VK_SUCCESS;
    }
    if (profile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) {
        const VkVideoDecodeCapabilitiesKHR *decode = capabilities->pNext;
        assert(decode && decode->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR);
        const VkVideoDecodeH264CapabilitiesKHR *h264 = decode->pNext;
        assert(h264 && h264->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR);
        return profile->lumaBitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR ?
            VK_SUCCESS : VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    }
    assert(profile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR);
    const VkVideoEncodeProfileRgbConversionInfoVALVE *rgb = profile->pNext;
    assert(rgb->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_PROFILE_RGB_CONVERSION_INFO_VALVE && rgb->performEncodeRgbConversion);
    VkVideoEncodeRgbConversionCapabilitiesVALVE *conversion = capabilities->pNext;
    assert(conversion && conversion->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_RGB_CONVERSION_CAPABILITIES_VALVE);
    conversion->rgbModels = VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_709_BIT_VALVE;
    conversion->rgbRanges = VK_VIDEO_ENCODE_RGB_RANGE_COMPRESSION_NARROW_RANGE_BIT_VALVE;
    conversion->xChromaOffsets = conversion->yChromaOffsets = VK_VIDEO_ENCODE_RGB_CHROMA_OFFSET_COSITED_EVEN_BIT_VALVE;
    return VK_SUCCESS;
}

static bool offerRgbFormat;

static VKAPI_ATTR VkResult VKAPI_CALL session_video_formats(VkPhysicalDevice physical,
        const VkPhysicalDeviceVideoFormatInfoKHR *info, uint32_t *count, VkVideoFormatPropertiesKHR *formats) {
    assert(physical);
    const VkVideoProfileListInfoKHR *profiles = info->pNext;
    assert(profiles->profileCount == 1 && profiles->pProfiles->pNext);
    VkFormat format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    if (info->imageUsage == VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR)
        format = offerRgbFormat ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
    else
        assert(info->imageUsage == VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR ||
               info->imageUsage == VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR ||
               info->imageUsage == VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR);
    if (formats) {
        assert(*count == 1 && formats[0].sType == VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR);
        formats[0].format = format;
    }
    *count = 1;
    return VK_SUCCESS;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL session_instance_proc(VkInstance instance, const char *name) {
    assert(instance);
    if (!strcmp(name, "vkGetPhysicalDeviceVideoCapabilitiesKHR")) return (PFN_vkVoidFunction)&session_video_capabilities;
    if (!strcmp(name, "vkGetPhysicalDeviceVideoFormatPropertiesKHR")) return (PFN_vkVoidFunction)&session_video_formats;
    return NULL;
}

static void test_video_session(void) {
    struct garnet_video_device device = { .device = (VkDevice)(uintptr_t)2, .videoFamily = 1,
        .instance = (VkInstance)(uintptr_t)1, .physicalDevice = (VkPhysicalDevice)(uintptr_t)2,
        .getDeviceProcAddr = &session_proc, .getInstanceProcAddr = &session_instance_proc };
    struct garnet_vt_profile profile;
    assert(garnet_vt_init_profile(&profile, 'avc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
           VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8, STD_VIDEO_H264_PROFILE_IDC_HIGH, false) == VK_SUCCESS);
    VkVideoSessionCreateInfoKHR info = { .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR,
        .queueFamilyIndex = 1, .pVideoProfile = &profile.info, .maxCodedExtent = {1920, 1080},
        .pictureFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
        .referencePictureFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM };
    struct garnet_vt_session session;
    info.maxDpbSlots = 17;
    assert(garnet_vt_create_session(&device, &info, NULL, &session) == VK_ERROR_FEATURE_NOT_PRESENT);
    assert(!session.handle && !sessionAllocations);
    info.maxActiveReferencePictures = 17;
    assert(garnet_vt_create_session(&device, &info, NULL, &session) == VK_ERROR_FEATURE_NOT_PRESENT);
    assert(!session.handle && !sessionAllocations);
    info.maxActiveReferencePictures = 16;
    info.maxCodedExtent.width = 4097;
    assert(garnet_vt_create_session(&device, &info, NULL, &session) == VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR);
    assert(!session.handle && !sessionAllocations);
    info.maxCodedExtent.width = 1920;
    profile.info.lumaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR;
    assert(garnet_vt_create_session(&device, &info, NULL, &session) == VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR);
    assert(!session.handle && !sessionAllocations);
    profile.info.lumaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    info.pictureFormat = VK_FORMAT_UNDEFINED;
    assert(garnet_vt_create_session(&device, &info, NULL, &session) == VK_ERROR_FORMAT_NOT_SUPPORTED);
    info.pictureFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    info.referencePictureFormat = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
    assert(garnet_vt_create_session(&device, &info, NULL, &session) == VK_ERROR_FORMAT_NOT_SUPPORTED);
    assert(!session.handle && !sessionAllocations);
    info.referencePictureFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    failSecondAllocation = true;
    assert(garnet_vt_create_session(&device, &info, NULL, &session) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
    assert(!session.handle && !videoSessionAlive && !bindingsCompleted && sessionAllocations == 2 && freedSessionMemory == 1);
    failSecondAllocation = false;
    assert(garnet_vt_create_session(&device, &info, NULL, &session) == VK_SUCCESS);
    assert(session.handle && videoSessionAlive && bindingsCompleted && freedSessionMemory == 1);
    garnet_vt_destroy_session(&device, &session);
    assert(!session.handle && !videoSessionAlive && freedSessionMemory == 3);
    const VkVideoDecodeH264SessionParametersCreateInfoKHR decodeParameters = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR, .maxStdSPSCount = 1, .maxStdPPSCount = 1,
    };
    expectedParameters = &decodeParameters;
    failParameters = true;
    assert(garnet_vt_create_session(&device, &info, &decodeParameters, &session) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
    assert(!session.handle && !session.parameters && !parametersAlive && !videoSessionAlive && freedSessionMemory == 5);
    failParameters = false;
    assert(garnet_vt_create_session(&device, &info, &decodeParameters, &session) == VK_SUCCESS);
    assert(session.handle && session.parameters && parametersAlive && videoSessionAlive);
    const VkCommandBuffer commands = (VkCommandBuffer)(uintptr_t)6;
    const VkVideoBeginCodingInfoKHR begin = { .sType = VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR };
    const VkVideoCodingControlInfoKHR reset = { .sType = VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR,
        .flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR };
    const VkVideoEncodeInfoKHR wrongDirection = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_INFO_KHR };
    assert(garnet_vt_record_picture(&device, &session, commands, &begin, &reset, &wrongDirection, VK_NULL_HANDLE) ==
           VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR && !codingStep);
    const uint32_t sliceOffsets[] = {0, 6};
    VkVideoDecodeH264PictureInfoKHR picture = { .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR,
        .sliceCount = 2, .pSliceOffsets = sliceOffsets };
    const VkVideoDecodeH265PictureInfoKHR wrongCodec = { .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR };
    VkVideoDecodeInfoKHR decode = { .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR, .pNext = &wrongCodec,
        .srcBuffer = (VkBuffer)(uintptr_t)7, .srcBufferOffset = 128, .srcBufferRange = 256 };
    assert(garnet_vt_record_picture(&device, &session, commands, &begin, &reset, &decode, VK_NULL_HANDLE) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR && !codingStep);
    decode.pNext = &picture;
    assert(garnet_vt_record_picture(&device, &session, commands, &begin, &reset, &decode, VK_NULL_HANDLE) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR && !codingStep);
    const StdVideoDecodeH264PictureInfo stdPicture = {0};
    picture.pStdPictureInfo = &stdPicture;
    decode.srcBufferOffset = 127;
    assert(garnet_vt_record_picture(&device, &session, commands, &begin, &reset, &decode, VK_NULL_HANDLE) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR && !codingStep);
    decode.srcBufferOffset = 128;
    decode.srcBufferRange = 255;
    assert(garnet_vt_record_picture(&device, &session, commands, &begin, &reset, &decode, VK_NULL_HANDLE) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR && !codingStep);
    decode.srcBufferRange = 256;
    assert(garnet_vt_record_picture(&device, &session, commands, &begin, &reset, &decode, VK_NULL_HANDLE) ==
           VK_SUCCESS && codingStep == 4);
    garnet_vt_destroy_session(&device, &session);
    assert(!parametersAlive && !videoSessionAlive && freedSessionMemory == 7);

    assert(garnet_vt_init_profile(&profile, 'avc1', VK_QUEUE_VIDEO_ENCODE_BIT_KHR,
           VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8, STD_VIDEO_H264_PROFILE_IDC_HIGH, false) == VK_SUCCESS);
    VkVideoEncodeSessionRgbConversionCreateInfoVALVE conversion = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_RGB_CONVERSION_CREATE_INFO_VALVE,
        .rgbModel = VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_2020_BIT_VALVE,
        .rgbRange = VK_VIDEO_ENCODE_RGB_RANGE_COMPRESSION_NARROW_RANGE_BIT_VALVE,
        .xChromaOffset = VK_VIDEO_ENCODE_RGB_CHROMA_OFFSET_COSITED_EVEN_BIT_VALVE,
        .yChromaOffset = VK_VIDEO_ENCODE_RGB_CHROMA_OFFSET_COSITED_EVEN_BIT_VALVE,
    };
    info.pictureFormat = VK_FORMAT_B8G8R8A8_UNORM;
    info.pVideoProfile = &profile.info;
    info.pNext = &conversion;
    device.encodeRgb = VK_TRUE;
    assert(garnet_vt_create_session(&device, &info, &decodeParameters, &session) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
    assert(!session.handle && !videoSessionAlive);
    assert(garnet_vt_create_session(&device, &info, NULL, &session) == VK_ERROR_FORMAT_NOT_SUPPORTED);
    assert(!session.handle && !videoSessionAlive);
    conversion.rgbModel = VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_709_BIT_VALVE;
    device.encodeRgb = VK_FALSE;
    assert(garnet_vt_create_session(&device, &info, NULL, &session) == VK_ERROR_FEATURE_NOT_PRESENT);
    assert(!session.handle);
    device.encodeRgb = VK_TRUE;
    assert(garnet_vt_create_session(&device, &info, NULL, &session) == VK_ERROR_FORMAT_NOT_SUPPORTED);
    assert(!session.handle);
    offerRgbFormat = true;
    const VkVideoEncodeH264SessionParametersCreateInfoKHR encodeParameters = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR, .maxStdSPSCount = 1, .maxStdPPSCount = 1,
    };
    expectedParameters = &encodeParameters;
    assert(garnet_vt_create_session(&device, &info, &encodeParameters, &session) == VK_SUCCESS);
    codingStep = 0;
    const StdVideoEncodeH264PictureInfo stdEncodePicture = {0};
    const StdVideoEncodeH264SliceHeader stdSlice = {0};
    const VkVideoEncodeH264NaluSliceInfoKHR slice = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_NALU_SLICE_INFO_KHR,
        .pStdSliceHeader = &stdSlice };
    const VkVideoEncodeH264PictureInfoKHR encodePicture = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PICTURE_INFO_KHR,
        .naluSliceEntryCount = 1, .pNaluSliceEntries = &slice, .pStdPictureInfo = &stdEncodePicture };
    const VkVideoEncodeInfoKHR encode = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_INFO_KHR, .pNext = &encodePicture,
        .dstBuffer = (VkBuffer)(uintptr_t)7, .dstBufferRange = 256 };
    assert(garnet_vt_record_picture(&device, &session, commands, &begin, &reset, &encode, VK_NULL_HANDLE) ==
           VK_ERROR_INITIALIZATION_FAILED && !codingStep);
    assert(garnet_vt_create_encode_feedback(&device, &profile.info, &feedbackPool) == VK_SUCCESS && feedbackPool && feedbackReset);
    assert(garnet_vt_record_picture(&device, &session, commands, &begin, &reset, &encode, feedbackPool) ==
           VK_SUCCESS && codingStep == 6 && encodeHostVisible);
    uint8_t encoded[512];
    const struct garnet_vt_bitstream output = { .buffer = encode.dstBuffer, .mapping = encoded, .bytes = sizeof(encoded) };
    const uint8_t *payload;
    size_t bytes;
    feedbackResults[0] = 8;
    feedbackResults[1] = 72;
    feedbackResults[2] = VK_QUERY_RESULT_STATUS_COMPLETE_KHR;
    VkVideoEncodeInfoKHR atOffset = encode;
    atOffset.dstBufferOffset = 128;
    assert(garnet_vt_read_encode_feedback(&device, feedbackPool, &atOffset, &output, &payload, &bytes) == VK_SUCCESS);
    assert(payload == encoded + 136 && bytes == 72);
    feedbackResults[1] = 249;
    assert(garnet_vt_read_encode_feedback(&device, feedbackPool, &atOffset, &output, &payload, &bytes) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR && !payload && !bytes);
    feedbackResult = VK_NOT_READY;
    assert(garnet_vt_read_encode_feedback(&device, feedbackPool, &atOffset, &output, &payload, &bytes) ==
           VK_NOT_READY && !payload && !bytes);
    struct garnet_vt_h264_encoder encoder;
    assert(garnet_vt_h264_encode_parameters(&encoder, (VkExtent2D){1920, 1080}, STD_VIDEO_H264_PROFILE_IDC_HIGH,
                                            STD_VIDEO_H264_LEVEL_IDC_4_0) == VK_SUCCESS);
    assert(encoder.sps.pic_height_in_map_units_minus1 == 67 && encoder.sps.frame_crop_bottom_offset == 4 &&
           encoder.sps.max_num_ref_frames == 1 && encoder.info.pParametersAddInfo->pStdPPSs == &encoder.pps);
    const VkVideoPictureResourceInfoKHR source = { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
        .codedExtent = {1920, 1080}, .imageViewBinding = (VkImageView)(uintptr_t)1 };
    VkVideoPictureResourceInfoKHR encSlots[] = {source, source};
    encSlots[0].imageViewBinding = (VkImageView)(uintptr_t)2;
    encSlots[1].imageViewBinding = (VkImageView)(uintptr_t)3;
    struct garnet_vt_h264_encode_state state = {0}, next;
    expectH264Encode = expectedIdr = true;
    codingStep = 0;
    assert(garnet_vt_record_h264_encode(&device, &session, commands, &output, &source, encSlots, &state, false, 24,
                                       NULL, feedbackPool, &next) == VK_SUCCESS);
    assert(codingStep == 6 && next.valid && next.slot == 0 && !state.valid);
    state = next;
    expectedIdr = false;
    codingStep = 0;
    assert(garnet_vt_record_h264_encode(&device, &session, commands, &output, &source, encSlots, &state, false, 24,
                                       NULL, feedbackPool, &next) == VK_SUCCESS);
    assert(codingStep == 5 && state.slot == 0 && next.slot == 1 && next.reference.FrameNum == 1);
    expectH264Encode = false;

    struct garnet_vt_h265_encoder hevc;
    assert(garnet_vt_h265_encode_parameters(&hevc, source.codedExtent, 10, STD_VIDEO_H265_LEVEL_IDC_5_1) == VK_SUCCESS);
    assert(hevc.sps.bit_depth_luma_minus8 == 2 && hevc.sps.bit_depth_chroma_minus8 == 2 &&
           hevc.vps.pProfileTierLevel->general_profile_idc == STD_VIDEO_H265_PROFILE_IDC_MAIN_10 &&
           hevc.info.pParametersAddInfo->pStdVPSs == &hevc.vps && hevc.info.pParametersAddInfo->pStdPPSs == &hevc.pps);
    session.operation = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
    struct garnet_vt_h265_encode_state hevcState = {0}, hevcNext;
    expectH265Encode = expectedIdr = true;
    codingStep = 0;
    assert(garnet_vt_record_h265_encode(&device, &session, commands, &output, &source, encSlots, &hevcState, false, 24,
                                       NULL, feedbackPool, &hevcNext) == VK_SUCCESS);
    assert(codingStep == 6 && hevcNext.valid && hevcNext.slot == 0 && !hevcState.valid);
    hevcState = hevcNext;
    expectedIdr = false;
    codingStep = 0;
    assert(garnet_vt_record_h265_encode(&device, &session, commands, &output, &source, encSlots, &hevcState, false, 24,
                                       NULL, feedbackPool, &hevcNext) == VK_SUCCESS);
    assert(codingStep == 5 && hevcState.slot == 0 && hevcNext.slot == 1 && hevcNext.reference.PicOrderCntVal == 1);
    expectH265Encode = false;

    struct garnet_vt_av1_encoder av1;
    assert(garnet_vt_av1_encode_parameters(&av1, source.codedExtent, 10, STD_VIDEO_AV1_LEVEL_5_1) == VK_SUCCESS);
    assert(av1.color.BitDepth == 10 && av1.sequence.pColorConfig == &av1.color && av1.sequence.frame_width_bits_minus_1 == 10 &&
           av1.info.pStdOperatingPoints->seq_level_idx == STD_VIDEO_AV1_LEVEL_5_1);
    session.operation = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
    struct garnet_vt_av1_encode_state av1State = {0}, av1Next;
    expectAV1Encode = expectedIdr = true;
    codingStep = 0;
    assert(garnet_vt_record_av1_encode(&device, &session, commands, &output, &source, encSlots, &av1State, false, true, 128,
                                      NULL, feedbackPool, &av1Next) == VK_SUCCESS);
    assert(codingStep == 6 && av1Next.valid && av1Next.slot == 0 && !av1State.valid);
    av1State = av1Next;
    expectedIdr = false;
    codingStep = 0;
    assert(garnet_vt_record_av1_encode(&device, &session, commands, &output, &source, encSlots, &av1State, false, true, 128,
                                      NULL, feedbackPool, &av1Next) == VK_SUCCESS);
    assert(codingStep == 5 && av1State.slot == 0 && av1Next.slot == 1 && av1Next.reference.OrderHint == 1);
    expectAV1Encode = false;
    feedbackPool = VK_NULL_HANDLE;
    garnet_vt_destroy_session(&device, &session);

    VkVideoEncodeProfileRgbConversionInfoVALVE rgb = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_PROFILE_RGB_CONVERSION_INFO_VALVE,
        .pNext = profile.info.pNext,
        .performEncodeRgbConversion = VK_TRUE,
    };
    profile.info.pNext = &rgb;
    info.pNext = NULL;
    assert(garnet_vt_create_session(&device, &info, NULL, &session) == VK_ERROR_FORMAT_NOT_SUPPORTED);
    assert(!session.handle && !videoSessionAlive);
    info.pNext = &conversion;
    assert(garnet_vt_create_session(&device, &info, NULL, &session) == VK_SUCCESS);
    garnet_vt_destroy_session(&device, &session);

    struct garnet_vt_h264_parameters parsed;
    assert(garnet_vt_h264_parameters_init(&parsed, sampleSps, sizeof(sampleSps), samplePps, sizeof(samplePps)) == VK_SUCCESS);
    expectedParameters = &parsed.info;
    expectParsedH264 = true;
    assert(garnet_vt_h264_decode_session(&device, &parsed, &session) == VK_SUCCESS && parametersAlive);
    uint8_t mapping[256];
    memset(mapping, 0xff, sizeof(mapping));
    memcpy(mapping, sampleIdr, sizeof(sampleIdr));
    const struct garnet_vt_bitstream bitstream = { .buffer = (VkBuffer)(uintptr_t)7, .mapping = mapping, .bytes = sizeof(mapping) };
    const VkVideoPictureResourceInfoKHR images[18] = {
        { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = {320, 192}, .imageViewBinding = (VkImageView)(uintptr_t)8 },
        { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = {320, 192}, .imageViewBinding = (VkImageView)(uintptr_t)9 },
        { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = {320, 192}, .imageViewBinding = (VkImageView)(uintptr_t)10 },
    };
    struct garnet_vt_h264_dpb dpb = {0}, pending;
    expectedIdrReference = &images[1];
    codingStep = 0;
    assert(garnet_vt_record_h264(&device, &session, &parsed, commands, &bitstream, sizeof(sampleIdr),
                                 sliceOffsets, 1, &images[0], &images[1], &dpb, &pending) == VK_SUCCESS && codingStep == 4);
    assert(!dpb.active && pending.active == 1);
    for (size_t index = sizeof(sampleIdr); index < sizeof(mapping); ++index) assert(!mapping[index]);
    expectedIdrReference = NULL;
    dpb = pending;
    const uint8_t predicted[] = {0, 0, 0, 1, 0x41, 0x9a, 0x28, 0x21, 0x5f, 0xfe, 0x38, 0x8d, 0xc0};
    parsed.sps.log2_max_pic_order_cnt_lsb_minus4 = 0;
    parsed.sps.max_num_ref_frames = 1;
    parsed.pps.num_ref_idx_l0_default_active_minus1 = 0;
    parsed.pps.flags.weighted_pred_flag = 0;
    memcpy(mapping, predicted, sizeof(predicted));
    expectedInterReference = &images[2];
    codingStep = 0;
    assert(garnet_vt_record_h264(&device, &session, &parsed, commands, &bitstream, sizeof(predicted),
                                 sliceOffsets, 1, &images[0], &images[1], &dpb, &pending) == VK_SUCCESS && codingStep == 3);
    assert(dpb.active == 1 && pending.active == 2 && pending.references[1].FrameNum == 1);
    expectedInterReference = NULL;
    garnet_vt_destroy_session(&device, &session);
    expectParsedH264 = false;
}

static void test_vp9_dpb(void) {
    const uint8_t key[] = {0x82, 0x49, 0x83, 0x42, 0x00, 0x03, 0xf0, 0x03, 0xf6, 0x00, 0x38, 0x24,
                           0x1c, 0x18, 0x4a, 0x00, 0x00, 0x30, 0x60, 0x00, 0x00, 0x67, 0x3f, 0xff,
                           0xff, 0x56, 0x45, 0x64, 0xee, 0xcc, 0x00};
    const uint8_t inter[] = {0x86, 0x00, 0x40, 0x92, 0x9c, 0x00, 0x50, 0x00, 0x00, 0x03, 0x20, 0x00, 0x00, 0x54, 0x70};
    const struct garnet_video_device device = { .device = (VkDevice)(uintptr_t)2, .getDeviceProcAddr = &session_proc };
    struct garnet_vt_session session = { .handle = (VkVideoSessionKHR)(uintptr_t)4, .bitDepth = 10,
        .operation = VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR, .bitstreamOffsetAlignment = 128, .bitstreamSizeAlignment = 256 };
    uint8_t mapping[256];
    const struct garnet_vt_bitstream bitstream = { .buffer = (VkBuffer)(uintptr_t)7, .mapping = mapping, .bytes = sizeof(mapping) };
    VkVideoPictureResourceInfoKHR slots[9] = {
        { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = {64, 64}, .imageViewBinding = (VkImageView)(uintptr_t)1 },
        { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = {64, 64}, .imageViewBinding = (VkImageView)(uintptr_t)2 },
    };
    const VkVideoPictureResourceInfoKHR output = { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
        .codedExtent = {64, 64}, .imageViewBinding = (VkImageView)(uintptr_t)12 };
    const VkCommandBuffer commands = (VkCommandBuffer)(uintptr_t)6;
    struct garnet_vt_vp9_dpb dpb = {0};
    struct garnet_vt_vp9_frame pending;

    memcpy(mapping, key, sizeof(key));
    vp9Frame = 1;
    codingStep = 0;
    assert(garnet_vt_record_vp9(&device, &session, commands, &bitstream, sizeof(key), &output, slots, &dpb, &pending) ==
           VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR && !codingStep);
    session.bitDepth = 8;
    assert(garnet_vt_record_vp9(&device, &session, commands, &bitstream, sizeof(key), &output, slots, &dpb, &pending) == VK_SUCCESS);
    assert(codingStep == 4 && !dpb.previous.extent.width && pending.slot == 0);
    garnet_vt_commit_vp9(&dpb, &pending);
    for (size_t index = 0; index < 8; ++index) assert(dpb.references[index].extent.width == 64 && dpb.references[index].slot == 0);

    memcpy(mapping, inter, sizeof(inter));
    vp9Frame = 2;
    codingStep = 0;
    const VkImageView view = slots[1].imageViewBinding;
    slots[1].imageViewBinding = VK_NULL_HANDLE;
    assert(garnet_vt_record_vp9(&device, &session, commands, &bitstream, sizeof(inter), &output, slots, &dpb, &pending) != VK_SUCCESS);
    assert(!codingStep && dpb.references[0].slot == 0);
    slots[1].imageViewBinding = view;
    assert(garnet_vt_record_vp9(&device, &session, commands, &bitstream, sizeof(inter), &output, slots, &dpb, &pending) == VK_SUCCESS);
    assert(codingStep == 3 && dpb.references[0].slot == 0 && pending.slot == 1);
    garnet_vt_commit_vp9(&dpb, &pending);
    assert(dpb.references[0].slot == 1 && dpb.references[1].slot == 0 && dpb.previous.picture.pStdPictureInfo == &dpb.previous.std);
    vp9Frame = 0;
    codingStep = 0;
}

static void test_codec_profiles(void) {
    const struct {
        uint32_t fourcc;
        VkQueueFlagBits direction;
        uint32_t bitDepth;
        VkVideoCodecOperationFlagBitsKHR operation;
        VkStructureType profileType;
    } cases[] = {
        {'avc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR, 8, VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR,
         VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR},
        {'hvc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR, 10, VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR,
         VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR},
        {'av01', VK_QUEUE_VIDEO_DECODE_BIT_KHR, 10, VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR,
         VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR},
        {'vp09', VK_QUEUE_VIDEO_DECODE_BIT_KHR, 10, VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR,
         VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PROFILE_INFO_KHR},
        {'avc1', VK_QUEUE_VIDEO_ENCODE_BIT_KHR, 8, VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR,
         VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR},
        {'hvc1', VK_QUEUE_VIDEO_ENCODE_BIT_KHR, 8, VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR,
         VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PROFILE_INFO_KHR},
        {'av01', VK_QUEUE_VIDEO_ENCODE_BIT_KHR, 10, VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR,
         VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PROFILE_INFO_KHR},
    };
    struct garnet_vt_profile profile;
    for (size_t index = 0; index < sizeof(cases) / sizeof(cases[0]); ++index) {
        const VkResult result = garnet_vt_init_profile(&profile, cases[index].fourcc, cases[index].direction,
            VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, cases[index].bitDepth, STD_VIDEO_H264_PROFILE_IDC_HIGH, false);
        assert(result == VK_SUCCESS && profile.info.videoCodecOperation == cases[index].operation);
        assert(((const VkBaseInStructure *)profile.info.pNext)->sType == cases[index].profileType);
        assert(profile.info.lumaBitDepth == (cases[index].bitDepth == 8 ? VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR :
                                                                         VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR));
    }
    assert(garnet_vt_init_profile(&profile, 'hvc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
           VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR, 10, 0, false) == VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR);
    assert(garnet_vt_init_profile(&profile, 'vp09', VK_QUEUE_VIDEO_ENCODE_BIT_KHR,
           VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 10, 0, false) == VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR);
    assert(garnet_vt_init_profile(&profile, 'apcn', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
           VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8, 0, false) == VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR);
}

static void test_av1_session_limits(void) {
    const struct garnet_video_device device = { .device = (VkDevice)(uintptr_t)2, .videoFamily = 1,
        .instance = (VkInstance)(uintptr_t)1, .physicalDevice = (VkPhysicalDevice)(uintptr_t)2,
        .getDeviceProcAddr = &session_proc, .getInstanceProcAddr = &session_instance_proc };
    const uint8_t configuration[] = {0x81, 0x00, 0x0c, 0x00, 0x0a, 0x0b, 0x00, 0x00, 0x00,
                                     0x04, 0x3c, 0xfe, 0xfc, 0xda, 0xf9, 0x00, 0x40};
    struct garnet_vt_av1_parameters parameters;
    assert(garnet_vt_av1_config(&parameters, configuration, sizeof(configuration)) == VK_SUCCESS);
    expectedParameters = &parameters.info;
    struct garnet_vt_session session;
    assert(garnet_vt_av1_decode_session(&device, &parameters, &session) == VK_SUCCESS);
    assert(session.parameters && session.operation == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR && session.bitDepth == 8);
    garnet_vt_destroy_session(&device, &session);
    expectedParameters = NULL;
}

static void test_hevc_decode(void) {
    const struct garnet_video_device device = { .device = (VkDevice)(uintptr_t)2, .getDeviceProcAddr = &session_proc };
    const struct garnet_vt_session session = { .handle = (VkVideoSessionKHR)(uintptr_t)4, .parameters = (VkVideoSessionParametersKHR)(uintptr_t)5,
        .operation = VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, .bitstreamSizeAlignment = 256, .bitstreamOffsetAlignment = 128 };
    struct garnet_vt_h265_parameters parameters = { .sps = { .pic_width_in_luma_samples = 128, .pic_height_in_luma_samples = 96,
        .log2_max_pic_order_cnt_lsb_minus4 = 4, .log2_diff_max_min_luma_coding_block_size = 3 },
        .spsBuffering.max_dec_pic_buffering_minus1 = {3} };
    const uint8_t idr[] = {0, 0, 0, 1, 0x28, 1, 0xaf, 8, 0x60, 0x0e, 0x1b, 0x44, 0xb0, 0xff, 0xff, 0x1f,
                           0xd9, 0x57, 0xfd, 0x0d, 0x4e, 0x4a, 0xb4, 0x40};
    const uint8_t inter[] = {0, 0, 0, 1, 2, 1, 0xd0, 9, 0x7e, 0x10, 0xc6, 0x10, 0xc0, 0xfa, 0x92, 0x74};
    uint8_t staging[256];
    const struct garnet_vt_bitstream bitstream = { .mapping = staging, .bytes = sizeof(staging), .buffer = (VkBuffer)(uintptr_t)7 };
    const VkVideoPictureResourceInfoKHR picture = { .codedExtent = {128, 96}, .imageViewBinding = (VkImageView)(uintptr_t)1 };
    const VkVideoPictureResourceInfoKHR slots[] = {picture, picture, picture, picture};
    const uint32_t offsets[] = {0};
    struct garnet_vt_h265_dpb state = {0}, pending;
    const VkCommandBuffer commands = (VkCommandBuffer)(uintptr_t)6;
    parametersAlive = true;
    hevcFrame = 1;
    codingStep = 0;
    memcpy(staging, idr, sizeof(idr));
    assert(garnet_vt_record_h265(&device, &session, &parameters, commands, &bitstream, sizeof(idr), offsets, 1, &picture,
                                slots, &state, &pending) == VK_SUCCESS);
    assert(codingStep == 4 && pending.active == 1 && !state.active && pending.previousPoc == 0);
    state = pending;
    hevcFrame = 2;
    codingStep = 0;
    memcpy(staging, inter, sizeof(inter));
    state.references[0].PicOrderCntVal = -1;
    assert(garnet_vt_record_h265(&device, &session, &parameters, commands, &bitstream, sizeof(inter), offsets, 1, &picture,
                                slots, &state, &pending) != VK_SUCCESS && !codingStep);
    state.references[0].PicOrderCntVal = 0;
    assert(garnet_vt_record_h265(&device, &session, &parameters, commands, &bitstream, sizeof(inter), offsets, 1, &picture,
                                slots, &state, &pending) == VK_SUCCESS);
    assert(codingStep == 3 && pending.active == 3 && state.active == 1 && pending.previousPoc == 1);
    const uint8_t predicted[] = {0, 0, 0, 1, 2, 1, 0xd0, 0x0b, 0x64};
    parameters.sps.num_short_term_ref_pic_sets = 1;
    parameters.shortTerm[0] = (StdVideoH265ShortTermRefPicSet){ .num_negative_pics = 1, .delta_poc_s0_minus1 = {1} };
    hevcPredictedRps = true;
    codingStep = 0;
    memcpy(staging, predicted, sizeof(predicted));
    assert(garnet_vt_record_h265(&device, &session, &parameters, commands, &bitstream, sizeof(predicted) - 1, offsets, 1,
                                &picture, slots, &state, &pending) != VK_SUCCESS && !codingStep);
    assert(garnet_vt_record_h265(&device, &session, &parameters, commands, &bitstream, sizeof(predicted), offsets, 1,
                                &picture, slots, &state, &pending) == VK_SUCCESS);
    assert(codingStep == 3 && pending.active == 3 && pending.previousPoc == 1);
    hevcPredictedRps = false;
    hevcFrame = 0;
    parametersAlive = false;
}

static void test_av1_decode(void) {
    const struct garnet_video_device device = { .device = (VkDevice)(uintptr_t)2, .getDeviceProcAddr = &session_proc };
    const struct garnet_vt_session session = { .handle = (VkVideoSessionKHR)(uintptr_t)4, .parameters = (VkVideoSessionParametersKHR)(uintptr_t)5,
        .operation = VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, .bitstreamSizeAlignment = 256, .bitstreamOffsetAlignment = 128 };
    const uint8_t configuration[] = {0x81, 0, 0x0c, 0, 0x0a, 0x0a, 0, 0, 0, 2, 0xaf, 0xff, 0x9b, 0x5f, 0x20, 8};
    struct garnet_vt_av1_parameters parameters;
    assert(garnet_vt_av1_config(&parameters, configuration, sizeof(configuration)) == VK_SUCCESS);
    const uint8_t key[] = {0x12, 0, 0x0a, 0x0a, 0, 0, 0, 2, 0xaf, 0xff, 0x9b, 0x5f, 0x20, 8, 0x32, 0x11,
                           0x10, 0, 0x90, 0, 8, 0x20, 0x82, 0x20, 0, 0, 0xb4, 0x55, 0x54, 0xea, 0xa7, 0xd1, 0x2f};
    const uint8_t inter[] = {0x12, 0, 0x32, 0x12, 0x30, 3, 0x80, 0x80, 0xfd, 0xf8, 6, 0xc0, 0, 0x59, 0x65, 0x96,
                             0x28, 0x10, 0x42, 0, 0x95, 0x30};
    uint8_t staging[256];
    const struct garnet_vt_bitstream bitstream = { .mapping = staging, .bytes = sizeof(staging), .buffer = (VkBuffer)(uintptr_t)7 };
    const VkVideoPictureResourceInfoKHR picture = { .codedExtent = {64, 64}, .imageViewBinding = (VkImageView)(uintptr_t)1 };
    const VkVideoPictureResourceInfoKHR slots[] = {picture, picture};
    struct garnet_vt_av1_dpb state = {0}, pending;
    const VkCommandBuffer commands = (VkCommandBuffer)(uintptr_t)6;
    parametersAlive = true;
    av1Frame = 1;
    codingStep = 0;
    memcpy(staging, key, sizeof(key));
    assert(garnet_vt_record_av1_decode(&device, &session, &parameters, commands, &bitstream, sizeof(key) - 1, &picture,
                                      slots, &state, &pending) != VK_SUCCESS && !codingStep);
    assert(garnet_vt_record_av1_decode(&device, &session, &parameters, commands, &bitstream, sizeof(key), &picture,
                                      slots, &state, &pending) == VK_SUCCESS);
    assert(codingStep == 4 && pending.initialized && pending.slots[0].valid && !state.initialized);
    state = pending;
    av1Frame = 2;
    codingStep = 0;
    memcpy(staging, inter, sizeof(inter));
    assert(garnet_vt_record_av1_decode(&device, &session, &parameters, commands, &bitstream, sizeof(inter), &picture,
                                      slots, &state, &pending) == VK_SUCCESS);
    assert(codingStep == 3 && pending.map[1] == 1 && pending.map[7] == 0 && state.map[1] == 0);
    av1NoRefresh = true;
    codingStep = 0;
    memcpy(staging, inter, sizeof(inter));
    staging[7] &= ~0x80u;
    assert(garnet_vt_record_av1_decode(&device, &session, &parameters, commands, &bitstream, sizeof(inter), &picture,
                                      slots, &state, &pending) == VK_SUCCESS);
    assert(codingStep == 3 && !memcmp(pending.map, state.map, sizeof(state.map)));
    av1NoRefresh = false;

    const uint8_t grain[] = {
        0x12, 0x00, 0x0a, 0x0a, 0x00, 0x00, 0x00, 0x03, 0xb7, 0xff, 0xf3, 0x6b, 0xe7, 0x03, 0x32, 0x8b,
        0x01, 0x10, 0x00, 0xc0, 0x4e, 0x00, 0x00, 0x08, 0x00, 0x00, 0x03, 0x61, 0x5f, 0xc2, 0x00, 0x03,
        0x31, 0x04, 0x32, 0x05, 0x34, 0x06, 0x15, 0x07, 0x11, 0x08, 0x70, 0x0a, 0x52, 0x0c, 0x33, 0x0e,
        0x32, 0x10, 0x16, 0x11, 0xf5, 0x13, 0xd6, 0x16, 0x57, 0x08, 0x10, 0x00, 0x14, 0x40, 0x1c, 0x58,
        0x3c, 0x68, 0x5a, 0x88, 0x69, 0xa0, 0x86, 0xa8, 0xa8, 0xd0, 0x91, 0x00, 0x01, 0xc6, 0x03, 0x85,
        0x04, 0x26, 0x05, 0x06, 0x86, 0xc6, 0x07, 0xa7, 0x08, 0x97, 0x0a, 0x9b, 0x0e, 0x80, 0x80, 0x46,
        0x80, 0x80, 0x80, 0x34, 0xe4, 0x55, 0x80, 0x4d, 0xd2, 0x80, 0x80, 0x4f, 0x80, 0x80, 0x80, 0x5c,
        0x96, 0x62, 0x80, 0x5a, 0x87, 0xa7, 0x80, 0x80, 0x51, 0x80, 0x80, 0x80, 0x61, 0x9f, 0x67, 0x80,
        0x60, 0x8d, 0x1c, 0x8f, 0x7c, 0x00, 0x97, 0x2e, 0x00, 0xd9, 0x00, 0x07, 0x00, 0xeb, 0xc7, 0x10,
        0x47, 0xf8, 0xbd, 0x48, 0x00, 0xeb, 0xc7, 0x10, 0x47, 0xf8, 0xbd, 0x48,
    };
    uint8_t grainConfig[16] = {0x81, 0, 0x4c, 0};
    memcpy(grainConfig + 4, grain + 2, sizeof(grainConfig) - 4);
    assert(garnet_vt_av1_config(&parameters, grainConfig, sizeof(grainConfig)) == VK_SUCCESS &&
           parameters.color.BitDepth == 10 && parameters.sequence.flags.film_grain_params_present);
    VkVideoPictureResourceInfoKHR grainPicture = picture;
    grainPicture.codedExtent = (VkExtent2D){256, 128};
    av1Frame = 3;
    codingStep = 0;
    state = (struct garnet_vt_av1_dpb){0};
    memcpy(staging, grain, sizeof(grain));
    staging[139] = 255;
    assert(garnet_vt_record_av1_decode(&device, &session, &parameters, commands, &bitstream, sizeof(grain), &grainPicture,
                                      &grainPicture, &state, &pending) != VK_SUCCESS && !codingStep);
    staging[139] = grain[139];
    assert(garnet_vt_record_av1_decode(&device, &session, &parameters, commands, &bitstream, sizeof(grain), &grainPicture,
                                      &grainPicture, &state, &pending) == VK_SUCCESS);
    assert(codingStep == 4 && pending.slots[0].applyGrain);
    av1Frame = 0;
    parametersAlive = false;
}

struct av1_writer {
    uint8_t data[512];
    size_t bits;
};

static void av1_w_bits(struct av1_writer *w, uint32_t value, unsigned count) {
    for (unsigned i = 0; i < count; ++i) {
        const size_t pos = w->bits++;
        if ((pos & 7u) == 0) w->data[pos >> 3] = 0;
        if ((value >> (count - 1u - i)) & 1u)
            w->data[pos >> 3] |= (uint8_t)(1u << (7u - (pos & 7u)));
    }
}

static void av1_w_trailing(struct av1_writer *w) {
    av1_w_bits(w, 1, 1);
    while (w->bits & 7u) av1_w_bits(w, 0, 1);
}

static void av1_w_align(struct av1_writer *w) {
    while (w->bits & 7u) av1_w_bits(w, 0, 1);
}

static void av1_w_ns(struct av1_writer *w, uint32_t v, uint32_t n) {
    unsigned bits = 0;
    for (uint32_t t = n; t; t >>= 1) ++bits;
    const uint32_t m = (1u << bits) - n;
    if (v < m) {
        av1_w_bits(w, v, bits - 1u);
    } else {
        const uint32_t extra = v - m;
        av1_w_bits(w, m + (extra >> 1), bits - 1u);
        av1_w_bits(w, extra & 1u, 1);
    }
}

static void av1_w_subexp(struct av1_writer *w, uint32_t v, uint32_t numSyms) {
    uint32_t i = 0, mk = 0;
    for (;;) {
        const unsigned b2 = i ? 3u + i - 1u : 3u;
        const uint32_t a = 1u << b2;
        if (numSyms <= mk + 3u * a) {
            av1_w_ns(w, v - mk, numSyms - mk);
            return;
        }
        if (v < mk + a) {
            av1_w_bits(w, 0, 1);
            av1_w_bits(w, v - mk, b2);
            return;
        }
        av1_w_bits(w, 1, 1);
        mk += a;
        ++i;
    }
}

static void av1_w_signed_subexp_ref(struct av1_writer *w, int32_t v, int32_t low, int32_t high, int32_t r) {
    const uint32_t n = (uint32_t)(high - low);
    const uint32_t ref = (uint32_t)(r - low);
    const uint32_t val = (uint32_t)(v - low);
    uint32_t u = 0;
    if ((ref << 1) <= n) {
        if (val <= (ref << 1)) {
            u = val >= ref ? (val - ref) * 2u : (ref - val) * 2u - 1u;
        } else {
            u = val;
        }
    } else {
        const uint32_t invRef = n - 1u - ref;
        const uint32_t invVal = n - 1u - val;
        if (invVal <= (invRef << 1)) {
            u = invVal >= invRef ? (invVal - invRef) * 2u : (invRef - invVal) * 2u - 1u;
        } else {
            u = invVal;
        }
    }
    av1_w_subexp(w, u, n);
}

static size_t av1_append_obu(uint8_t *dst, size_t offset, unsigned type, const uint8_t *payload, size_t payloadBytes) {
    dst[offset++] = (uint8_t)((type << 3) | 0x02u);
    size_t n = payloadBytes;
    do {
        uint8_t b = (uint8_t)(n & 0x7fu);
        n >>= 7;
        if (n) b |= 0x80u;
        dst[offset++] = b;
    } while (n);
    if (payloadBytes) memcpy(dst + offset, payload, payloadBytes);
    return offset + payloadBytes;
}

/* Build a minimal 64x64 8-bit 4:2:0 AV1 sequence header with configurable decoder model, frame IDs, and film grain. */
static size_t av1_build_seq_config(uint8_t *out, bool decoderModel, bool frameIds, bool filmGrain) {
    struct av1_writer w = {0};
    av1_w_bits(&w, 0, 3); /* seq_profile = 0 */
    av1_w_bits(&w, 0, 1); /* still_picture */
    av1_w_bits(&w, 0, 1); /* reduced_still_picture_header */
    av1_w_bits(&w, decoderModel ? 1u : 0u, 1); /* timing_info_present_flag */
    if (decoderModel) {
        av1_w_bits(&w, 1001, 32); /* num_units_in_display_tick */
        av1_w_bits(&w, 30000, 32); /* time_scale */
        av1_w_bits(&w, 0, 1); /* equal_picture_interval = 0 */
        av1_w_bits(&w, 1, 1); /* decoder_model_info_present_flag */
        av1_w_bits(&w, 4, 5); /* buffer_delay_length_minus_1 */
        av1_w_bits(&w, 1, 32); /* num_units_in_decoding_tick */
        av1_w_bits(&w, 3, 5); /* buffer_removal_time_length_minus_1 = 3 (4 bits) */
        av1_w_bits(&w, 5, 5); /* frame_presentation_time_length_minus_1 = 5 (6 bits) */
    }
    av1_w_bits(&w, 0, 1); /* initial_display_delay_present_flag */
    av1_w_bits(&w, 0, 5); /* operating_points_cnt_minus_1 = 0 */
    av1_w_bits(&w, 0, 12); /* operating_point_idc[0] */
    av1_w_bits(&w, 0, 5); /* seq_level_idx[0] = 0 */
    if (decoderModel) {
        av1_w_bits(&w, 1, 1); /* decoder_model_present_for_this_op[0] */
        av1_w_bits(&w, 0, 5); /* decoder_buffer_delay (5 bits) */
        av1_w_bits(&w, 0, 5); /* encoder_buffer_delay (5 bits) */
        av1_w_bits(&w, 0, 1); /* low_delay_mode_flag */
    }
    av1_w_bits(&w, 6, 4); /* frame_width_bits_minus_1 = 6 (7 bits -> max 128) */
    av1_w_bits(&w, 6, 4); /* frame_height_bits_minus_1 = 6 */
    av1_w_bits(&w, 63, 7); /* max_frame_width_minus_1 = 63 (64px) */
    av1_w_bits(&w, 63, 7); /* max_frame_height_minus_1 = 63 (64px) */
    av1_w_bits(&w, frameIds ? 1u : 0u, 1); /* frame_id_numbers_present_flag */
    if (frameIds) {
        av1_w_bits(&w, 2, 4); /* delta_frame_id_length_minus_2 = 2 (4 bits) */
        av1_w_bits(&w, 1, 3); /* additional_frame_id_length_minus_1 = 1 (idLen = 6) */
    }
    av1_w_bits(&w, 0, 1); /* use_128x128_superblock */
    av1_w_bits(&w, 0, 1); /* enable_filter_intra */
    av1_w_bits(&w, 0, 1); /* enable_intra_edge_filter */
    av1_w_bits(&w, 0, 1); /* enable_interintra_compound */
    av1_w_bits(&w, 0, 1); /* enable_masked_compound */
    av1_w_bits(&w, 0, 1); /* enable_warped_motion */
    av1_w_bits(&w, 0, 1); /* enable_dual_filter */
    av1_w_bits(&w, 1, 1); /* enable_order_hint */
    av1_w_bits(&w, 0, 1); /* enable_jnt_comp */
    av1_w_bits(&w, 0, 1); /* enable_ref_frame_mvs */
    av1_w_bits(&w, 1, 1); /* seq_choose_screen_content_tools */
    av1_w_bits(&w, 1, 1); /* seq_choose_integer_mv */
    av1_w_bits(&w, 7, 3); /* order_hint_bits_minus_1 = 7 (8 bits) */
    av1_w_bits(&w, 0, 1); /* enable_superres */
    av1_w_bits(&w, 0, 1); /* enable_cdef */
    av1_w_bits(&w, 0, 1); /* enable_restoration */
    av1_w_bits(&w, 0, 1); /* high_bitdepth = 0 (8-bit) */
    av1_w_bits(&w, 0, 1); /* mono_chrome */
    av1_w_bits(&w, 0, 1); /* color_description_present_flag */
    av1_w_bits(&w, 0, 1); /* color_range */
    av1_w_bits(&w, 0, 2); /* chroma_sample_position */
    av1_w_bits(&w, 0, 1); /* separate_uv_delta_q */
    av1_w_bits(&w, filmGrain ? 1u : 0u, 1); /* film_grain_params_present */
    av1_w_trailing(&w);
    out[0] = 0x81; out[1] = 0x00; out[2] = 0x0c; out[3] = 0x00;
    return av1_append_obu(out, 4, 1, w.data, w.bits / 8);
}

struct av1_test_frame_spec {
    bool showExisting;
    uint8_t showExistingIdx;
    uint8_t frameType; /* 0=KEY, 1=INTER */
    bool showFrame;
    bool showableFrame;
    uint8_t orderHint;
    uint8_t primaryRef; /* 0..7 */
    uint8_t refreshFlags;
    bool shortSignaling;
    uint8_t lastIdx, goldIdx;
    uint8_t refIdx[7];
    bool decoderModel;
    bool frameIds;
    uint8_t frameId;
    uint8_t deltaFrameIdMinus1[7];
    bool allowHighPrecMv;
    /* Global motion override for LAST_FRAME (ref=1). */
    bool gmEnabled;
    uint8_t gmType; /* 1=TRANSLATION, 2=ROTZOOM, 3=AFFINE */
    int32_t gmParams[6];
    int32_t prevGmParams[6];
    /* Film grain */
    bool seqFilmGrain;
    bool applyGrain;
    uint16_t grainSeed;
};

static size_t av1_append_test_frame_obu(uint8_t *dst, size_t offset, const struct av1_test_frame_spec *s) {
    struct av1_writer w = {0};
    av1_w_bits(&w, s->showExisting ? 1u : 0u, 1);
    if (s->showExisting) {
        av1_w_bits(&w, s->showExistingIdx, 3);
        if (s->decoderModel) av1_w_bits(&w, 12, 6); /* frame_presentation_time */
        if (s->frameIds) av1_w_bits(&w, s->frameId, 6); /* display_frame_id */
        av1_w_trailing(&w);
        return av1_append_obu(dst, offset, 3, w.data, w.bits / 8);
    }
    av1_w_bits(&w, s->frameType, 2);
    av1_w_bits(&w, s->showFrame ? 1u : 0u, 1);
    if (s->showFrame && s->decoderModel) av1_w_bits(&w, 19, 6); /* frame_presentation_time */
    if (!s->showFrame) av1_w_bits(&w, s->showableFrame ? 1u : 0u, 1);

    const bool keyShow = s->frameType == 0 && s->showFrame;
    const bool intra = s->frameType == 0 || s->frameType == 2;
    if (!keyShow) av1_w_bits(&w, 0, 1); /* error_resilient_mode = 0 */
    av1_w_bits(&w, 0, 1); /* disable_cdf_update */
    av1_w_bits(&w, 0, 1); /* allow_screen_content_tools */
    if (s->frameIds) av1_w_bits(&w, s->frameId, 6); /* current_frame_id */
    av1_w_bits(&w, 0, 1); /* frame_size_override_flag = 0 */
    av1_w_bits(&w, s->orderHint, 8); /* order_hint */
    if (!intra) av1_w_bits(&w, s->primaryRef, 3); /* primary_ref_frame */
    if (s->decoderModel) {
        av1_w_bits(&w, 1, 1); /* buffer_removal_time_present_flag */
        av1_w_bits(&w, 7, 4); /* buffer_removal_time[0] */
    }
    if (!keyShow) av1_w_bits(&w, s->refreshFlags, 8);
    if (!intra) {
        av1_w_bits(&w, s->shortSignaling ? 1u : 0u, 1);
        if (s->shortSignaling) {
            av1_w_bits(&w, s->lastIdx, 3);
            av1_w_bits(&w, s->goldIdx, 3);
        }
        for (unsigned i = 0; i < 7; ++i) {
            if (!s->shortSignaling) av1_w_bits(&w, s->refIdx[i], 3);
            if (s->frameIds) av1_w_bits(&w, s->deltaFrameIdMinus1[i], 4);
        }
    }
    av1_w_bits(&w, 0, 1); /* render_and_frame_size_different */
    if (!intra) {
        av1_w_bits(&w, s->allowHighPrecMv ? 1u : 0u, 1); /* allow_high_precision_mv */
        av1_w_bits(&w, 1, 1); /* is_filter_switchable */
        av1_w_bits(&w, 0, 1); /* is_motion_mode_switchable */
    }
    av1_w_bits(&w, 0, 1); /* disable_frame_end_update_cdf */
    /* tile_info: uniform_tile_spacing_flag=1, 64x64 is 1x1 SB so no increment bits */
    av1_w_bits(&w, 1, 1);
    /* quantization_params */
    av1_w_bits(&w, 64, 8); /* base_q_idx */
    av1_w_bits(&w, 0, 1); /* DeltaQYDc */
    av1_w_bits(&w, 0, 1); /* DeltaQUDc */
    av1_w_bits(&w, 0, 1); /* DeltaQUAc */
    av1_w_bits(&w, 0, 1); /* using_qmatrix */
    /* segmentation_params */
    av1_w_bits(&w, 0, 1); /* segmentation_enabled */
    /* delta_q_params */
    av1_w_bits(&w, 0, 1); /* delta_q_present */
    /* loop_filter_params */
    av1_w_bits(&w, 0, 6); /* level[0] = 0 */
    av1_w_bits(&w, 0, 6); /* level[1] = 0 */
    av1_w_bits(&w, 0, 3); /* sharpness */
    av1_w_bits(&w, 0, 1); /* loop_filter_delta_enabled */
    /* tx_mode */
    av1_w_bits(&w, 0, 1); /* tx_mode_select */
    if (!intra) av1_w_bits(&w, 0, 1); /* reference_select */
    av1_w_bits(&w, 0, 1); /* reduced_tx_set */
    /* global_motion_params */
    if (!intra) {
        for (unsigned ref = 1; ref <= 7; ++ref) {
            if (ref == 1 && s->gmEnabled) {
                av1_w_bits(&w, 1, 1); /* is_global */
                if (s->gmType == 1) {
                    av1_w_bits(&w, 0, 1); /* is_rot_zoom */
                    av1_w_bits(&w, 1, 1); /* is_translation */
                    const int absBits = 9 - !s->allowHighPrecMv;
                    const int precBits = 3 - !s->allowHighPrecMv;
                    const int shift = 16 - precBits;
                    const int low = -(1 << absBits);
                    const int high = (1 << absBits) + 1;
                    for (unsigned idx = 0; idx < 2; ++idx) {
                        const int32_t prev = s->prevGmParams[idx] >> shift;
                        const int32_t target = s->gmParams[idx] >> shift;
                        av1_w_signed_subexp_ref(&w, target, low, high, prev);
                    }
                } else {
                    const bool affine = s->gmType == 3;
                    av1_w_bits(&w, affine ? 0u : 1u, 1); /* is_rot_zoom */
                    if (affine) av1_w_bits(&w, 0, 1); /* is_translation = 0 */
                    /* alpha/beta (params 2..3, and 4..5 if affine): absBits=12, precBits=15 -> precDiff=1 */
                    const int mLow = -(1 << 12), mHigh = (1 << 12) + 1;
                    const int32_t p2 = (s->prevGmParams[2] - (1 << 16)) >> 1;
                    const int32_t t2 = (s->gmParams[2] - (1 << 16)) >> 1;
                    av1_w_signed_subexp_ref(&w, t2, mLow, mHigh, p2);
                    av1_w_signed_subexp_ref(&w, s->gmParams[3] >> 1, mLow, mHigh, s->prevGmParams[3] >> 1);
                    if (affine) {
                        av1_w_signed_subexp_ref(&w, s->gmParams[4] >> 1, mLow, mHigh, s->prevGmParams[4] >> 1);
                        const int32_t p5 = (s->prevGmParams[5] - (1 << 16)) >> 1;
                        const int32_t t5 = (s->gmParams[5] - (1 << 16)) >> 1;
                        av1_w_signed_subexp_ref(&w, t5, mLow, mHigh, p5);
                    }
                    /* translation params 0..1: absBits=12, precBits=6 -> precDiff=10 */
                    const int tLow = -(1 << 12), tHigh = (1 << 12) + 1;
                    av1_w_signed_subexp_ref(&w, s->gmParams[0] >> 10, tLow, tHigh, s->prevGmParams[0] >> 10);
                    av1_w_signed_subexp_ref(&w, s->gmParams[1] >> 10, tLow, tHigh, s->prevGmParams[1] >> 10);
                }
            } else {
                av1_w_bits(&w, 0, 1); /* is_global = 0 (IDENTITY) */
            }
        }
    }
    /* film_grain_params (AV1 spec 5.9.30: only when show_frame || showable_frame) */
    if (s->seqFilmGrain && (s->showFrame || s->showableFrame)) {
        av1_w_bits(&w, s->applyGrain ? 1u : 0u, 1);
        if (s->applyGrain) {
            av1_w_bits(&w, s->grainSeed, 16);
            if (!intra) av1_w_bits(&w, 1, 1); /* update_grain = 1 */
            av1_w_bits(&w, 0, 4); /* num_y_points = 0 */
            av1_w_bits(&w, 0, 1); /* chroma_scaling_from_luma = 0 */
            av1_w_bits(&w, 0, 2); /* grain_scaling_minus_8 */
            av1_w_bits(&w, 0, 2); /* ar_coeff_lag = 0 */
            av1_w_bits(&w, 0, 2); /* ar_coeff_shift_minus_6 */
            av1_w_bits(&w, 0, 2); /* grain_scale_shift */
            av1_w_bits(&w, 1, 1); /* overlap_flag */
            av1_w_bits(&w, 0, 1); /* clip_to_restricted_range */
        }
    }
    /* Byte align frame header then append 4-byte dummy tile data for OBU_FRAME (type=6). */
    av1_w_align(&w);
    av1_w_bits(&w, 0xaa55aa55u, 32);
    return av1_append_obu(dst, offset, 6, w.data, w.bits / 8);
}

struct av1_tu_capture {
    unsigned beginCount;
    unsigned resetCount;
    unsigned decodeCount;
    unsigned endCount;
    unsigned dpbBarriers;
    unsigned imageBarriers;
    VkImageView dstViews[4];
    int32_t setupSlots[4];
    int32_t refSlots[4][7];
    uint32_t orderHints[4];
    uint32_t frameIds[4];
    uint32_t expectedFrameIds[4][7];
    StdVideoAV1GlobalMotion gm[4];
    bool hasGrain[4];
    uint16_t grainSeed[4];
};
static struct av1_tu_capture av1Cap;

static VKAPI_ATTR void VKAPI_CALL av1_tu_begin(VkCommandBuffer cmd, const VkVideoBeginCodingInfoKHR *info) {
    assert(cmd && info && info->sType == VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR);
    ++av1Cap.beginCount;
}
static VKAPI_ATTR void VKAPI_CALL av1_tu_control(VkCommandBuffer cmd, const VkVideoCodingControlInfoKHR *info) {
    assert(cmd && info && (info->flags & VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR));
    ++av1Cap.resetCount;
}
static VKAPI_ATTR void VKAPI_CALL av1_tu_decode(VkCommandBuffer cmd, const VkVideoDecodeInfoKHR *info) {
    assert(cmd && info && av1Cap.decodeCount < 4);
    const unsigned idx = av1Cap.decodeCount++;
    const VkVideoDecodeAV1PictureInfoKHR *pic = info->pNext;
    assert(pic && pic->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PICTURE_INFO_KHR);
    const StdVideoDecodeAV1PictureInfo *std = pic->pStdPictureInfo;
    av1Cap.dstViews[idx] = info->dstPictureResource.imageViewBinding;
    av1Cap.setupSlots[idx] = info->pSetupReferenceSlot->slotIndex;
    memcpy(av1Cap.refSlots[idx], pic->referenceNameSlotIndices, sizeof(av1Cap.refSlots[idx]));
    av1Cap.orderHints[idx] = std->OrderHint;
    av1Cap.frameIds[idx] = std->current_frame_id;
    memcpy(av1Cap.expectedFrameIds[idx], std->expectedFrameId, sizeof(av1Cap.expectedFrameIds[idx]));
    assert(std->pGlobalMotion);
    av1Cap.gm[idx] = *std->pGlobalMotion;
    av1Cap.hasGrain[idx] = std->pFilmGrain != NULL;
    av1Cap.grainSeed[idx] = std->pFilmGrain ? std->pFilmGrain->grain_seed : 0;
}
static VKAPI_ATTR void VKAPI_CALL av1_tu_end(VkCommandBuffer cmd, const VkVideoEndCodingInfoKHR *info) {
    assert(cmd && info && info->sType == VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR);
    ++av1Cap.endCount;
}
static VKAPI_ATTR void VKAPI_CALL av1_tu_barrier(VkCommandBuffer cmd, const VkDependencyInfo *info) {
    assert(cmd && info);
    if (info->memoryBarrierCount) {
        assert(info->pMemoryBarriers[0].srcStageMask == VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR &&
               info->pMemoryBarriers[0].dstStageMask == VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR);
        ++av1Cap.dpbBarriers;
    }
    if (info->imageMemoryBarrierCount) ++av1Cap.imageBarriers;
}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL av1_tu_proc(VkDevice device, const char *name) {
    assert(device);
    if (!strcmp(name, "vkCmdBeginVideoCodingKHR")) return (PFN_vkVoidFunction)&av1_tu_begin;
    if (!strcmp(name, "vkCmdControlVideoCodingKHR")) return (PFN_vkVoidFunction)&av1_tu_control;
    if (!strcmp(name, "vkCmdDecodeVideoKHR")) return (PFN_vkVoidFunction)&av1_tu_decode;
    if (!strcmp(name, "vkCmdEndVideoCodingKHR")) return (PFN_vkVoidFunction)&av1_tu_end;
    if (!strcmp(name, "vkCmdPipelineBarrier2")) return (PFN_vkVoidFunction)&av1_tu_barrier;
    return NULL;
}

static unsigned replaceCreateCalls, replaceDestroyCalls;
static bool replaceFailCreate;
static VkVideoSessionParametersKHR replaceDestroyedHandle;

static VKAPI_ATTR VkResult VKAPI_CALL replace_create_params(VkDevice device,
        const VkVideoSessionParametersCreateInfoKHR *info,
        const VkAllocationCallbacks *allocator, VkVideoSessionParametersKHR *out) {
    assert(device && !allocator && info->sType == VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR &&
           info->videoSession == (VkVideoSessionKHR)(uintptr_t)4 && info->pNext);
    const VkVideoDecodeAV1SessionParametersCreateInfoKHR *av1 = info->pNext;
    assert(av1->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_SESSION_PARAMETERS_CREATE_INFO_KHR && av1->pStdSequenceHeader);
    ++replaceCreateCalls;
    if (replaceFailCreate) return VK_ERROR_OUT_OF_HOST_MEMORY;
    *out = (VkVideoSessionParametersKHR)(uintptr_t)(100 + replaceCreateCalls);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL replace_destroy_params(VkDevice device, VkVideoSessionParametersKHR handle,
        const VkAllocationCallbacks *allocator) {
    assert(device && !allocator && handle);
    ++replaceDestroyCalls;
    replaceDestroyedHandle = handle;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL replace_params_proc(VkDevice device, const char *name) {
    assert(device);
    if (!strcmp(name, "vkCreateVideoSessionParametersKHR")) return (PFN_vkVoidFunction)&replace_create_params;
    if (!strcmp(name, "vkDestroyVideoSessionParametersKHR")) return (PFN_vkVoidFunction)&replace_destroy_params;
    return NULL;
}

static VkResult test_av1_flush_cb(void *context) {
    ++(*(unsigned *)context);
    return VK_SUCCESS;
}

struct vp9_bit_writer {
    uint8_t *buf;
    size_t cap, byte;
    unsigned bit;
};

static void vp9_put(struct vp9_bit_writer *w, unsigned val, unsigned width) {
    for (unsigned i = width; i-- > 0;) {
        assert(w->byte < w->cap);
        if (!w->bit) w->buf[w->byte] = 0;
        w->buf[w->byte] |= (uint8_t)(((val >> i) & 1u) << (7u - w->bit));
        if (++w->bit == 8) { w->bit = 0; ++w->byte; }
    }
}

static size_t vp9_finish(struct vp9_bit_writer *w) {
    if (w->bit) { w->bit = 0; ++w->byte; }
    return w->byte;
}

static size_t vp9_build_test_frame(uint8_t *out, size_t cap, unsigned profile, bool inter, bool showFrame,
                                   bool intraOnly, uint8_t refreshFlags, unsigned width, unsigned height) {
    struct vp9_bit_writer w = { .buf = out, .cap = cap };
    vp9_put(&w, 2, 2); /* frame_marker */
    vp9_put(&w, profile & 1u, 1);
    vp9_put(&w, (profile >> 1) & 1u, 1);
    vp9_put(&w, 0, 1); /* show_existing_frame */
    vp9_put(&w, inter ? 1 : 0, 1);
    vp9_put(&w, showFrame ? 1 : 0, 1);
    vp9_put(&w, 0, 1); /* error_resilient_mode */
    if (!inter) {
        vp9_put(&w, 0x498342, 24);
        if (profile == 2) vp9_put(&w, 0, 1); /* 10-bit */
        vp9_put(&w, 1, 3); /* BT.601 */
        vp9_put(&w, 0, 1); /* limited range */
        vp9_put(&w, width - 1, 16);
        vp9_put(&w, height - 1, 16);
    } else {
        if (!showFrame) vp9_put(&w, intraOnly ? 1 : 0, 1);
        vp9_put(&w, 0, 2); /* reset_frame_context */
        if (intraOnly) {
            vp9_put(&w, 0x498342, 24);
            if (profile == 2) {
                vp9_put(&w, 0, 1); /* 10-bit */
                vp9_put(&w, 1, 3); /* BT.601 */
                vp9_put(&w, 0, 1); /* limited range */
            }
            vp9_put(&w, refreshFlags, 8);
            vp9_put(&w, width - 1, 16);
            vp9_put(&w, height - 1, 16);
        } else {
            vp9_put(&w, refreshFlags, 8);
            for (unsigned i = 0; i < 3; ++i) { vp9_put(&w, i, 3); vp9_put(&w, 0, 1); }
            vp9_put(&w, 1, 1); /* found_ref = 0 */
        }
    }
    vp9_put(&w, 0, 1); /* render_and_frame_size_different */
    if (inter && !intraOnly) {
        vp9_put(&w, 1, 1); /* allow_high_precision_mv */
        vp9_put(&w, 0, 1); /* not switchable */
        vp9_put(&w, 1, 2); /* EIGHTTAP */
    }
    vp9_put(&w, 1, 1); /* refresh_frame_context */
    vp9_put(&w, 1, 1); /* frame_parallel_decoding_mode */
    vp9_put(&w, 0, 2); /* frame_context_idx */
    vp9_put(&w, 0, 6); /* lf_level */
    vp9_put(&w, 0, 3); /* lf_sharpness */
    vp9_put(&w, 0, 1); /* lf_delta_enabled */
    vp9_put(&w, 64, 8); /* base_q_idx */
    vp9_put(&w, 0, 3); /* delta_q flags */
    vp9_put(&w, 0, 1); /* segmentation_enabled */
    vp9_put(&w, 0, 1); /* tile_rows_log2 = 0 */
    vp9_put(&w, 3, 16); /* header_size_in_bytes */
    const size_t hdr = vp9_finish(&w);
    assert(hdr + 5 <= cap);
    out[hdr + 0] = 0x60; out[hdr + 1] = 0x00; out[hdr + 2] = 0x00;
    out[hdr + 3] = 0x54; out[hdr + 4] = 0x70;
    return hdr + 5;
}

static struct {
    unsigned decodeCount;
    VkImageView dstViews[4];
    int32_t setupSlots[4];
    int32_t refSlots[4][3];
    bool usePrevMvs[4];
    bool intraOnly[4];
} vp9TuCap;

static VKAPI_ATTR void VKAPI_CALL vp9_tu_decode(VkCommandBuffer cmd, const VkVideoDecodeInfoKHR *info) {
    assert(cmd && info && vp9TuCap.decodeCount < 4);
    const unsigned idx = vp9TuCap.decodeCount++;
    const VkVideoDecodeVP9PictureInfoKHR *pic = info->pNext;
    assert(pic && pic->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PICTURE_INFO_KHR);
    const StdVideoDecodeVP9PictureInfo *std = pic->pStdPictureInfo;
    vp9TuCap.dstViews[idx] = info->dstPictureResource.imageViewBinding;
    vp9TuCap.setupSlots[idx] = info->pSetupReferenceSlot->slotIndex;
    memcpy(vp9TuCap.refSlots[idx], pic->referenceNameSlotIndices, sizeof(vp9TuCap.refSlots[idx]));
    vp9TuCap.usePrevMvs[idx] = std->flags.UsePrevFrameMvs != 0;
    vp9TuCap.intraOnly[idx] = std->flags.intra_only != 0;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vp9_tu_proc(VkDevice device, const char *name) {
    assert(device);
    if (!strcmp(name, "vkCmdDecodeVideoKHR")) return (PFN_vkVoidFunction)&vp9_tu_decode;
    return av1_tu_proc(device, name);
}

static void test_vp9_tu_and_features(void) {
    uint8_t kf[64], altref[64], visInter[64], nonRef[64], intraP0[64], intraP2[64];
    const size_t kfLen = vp9_build_test_frame(kf, sizeof(kf), 0, false, true, false, 0xff, 64, 64);
    const size_t altLen = vp9_build_test_frame(altref, sizeof(altref), 0, true, false, false, 0x04, 64, 64);
    const size_t visLen = vp9_build_test_frame(visInter, sizeof(visInter), 0, true, true, false, 0x01, 64, 64);
    const size_t nonRefLen = vp9_build_test_frame(nonRef, sizeof(nonRef), 0, true, true, false, 0x00, 64, 64);
    const size_t intraP0Len = vp9_build_test_frame(intraP0, sizeof(intraP0), 0, true, false, true, 0x08, 64, 64);
    const size_t intraP2Len = vp9_build_test_frame(intraP2, sizeof(intraP2), 2, true, false, true, 0x08, 64, 64);

    /* Superframe index parsing: 1-byte and 2-byte LE sizes, fallback on mismatched marker, reject bad lengths. */
    struct garnet_vt_vp9_slice slices[GARNET_VT_VP9_MAX_SUPERFRAME_FRAMES];
    uint32_t count = 0;
    assert(garnet_vt_vp9_parse_superframe(kf, kfLen, slices, &count) == VK_SUCCESS && count == 1 &&
           slices[0].offset == 0 && slices[0].size == kfLen);

    uint8_t sf[256];
    memcpy(sf, altref, altLen);
    memcpy(sf + altLen, visInter, visLen);
    const size_t sfPayload = altLen + visLen;
    sf[sfPayload + 0] = 0xc9; /* marker: bpl=2 (bits 4:3 = 1), count=2 (bits 2:0 = 1) */
    sf[sfPayload + 1] = (uint8_t)(altLen & 0xffu);
    sf[sfPayload + 2] = (uint8_t)(altLen >> 8);
    sf[sfPayload + 3] = (uint8_t)(visLen & 0xffu);
    sf[sfPayload + 4] = (uint8_t)(visLen >> 8);
    sf[sfPayload + 5] = 0xc9;
    const size_t sfLen = sfPayload + 6;
    assert(garnet_vt_vp9_parse_superframe(sf, sfLen, slices, &count) == VK_SUCCESS && count == 2 &&
           slices[0].offset == 0 && slices[0].size == altLen &&
           slices[1].offset == altLen && slices[1].size == visLen);
    sf[sfPayload + 0] = 0x00; /* mismatched leading marker -> plain single frame */
    assert(garnet_vt_vp9_parse_superframe(sf, sfLen, slices, &count) == VK_SUCCESS && count == 1 &&
           slices[0].size == sfLen);
    sf[sfPayload + 0] = 0xc9;
    sf[sfPayload + 1] = 0; sf[sfPayload + 2] = 0; /* zero-length subframe -> invalid */
    assert(garnet_vt_vp9_parse_superframe(sf, sfLen, slices, &count) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
    sf[sfPayload + 1] = (uint8_t)(altLen & 0xffu); sf[sfPayload + 2] = (uint8_t)(altLen >> 8);

    /* intra_only parsing for Profile 0 (8-bit default BT.601) and Profile 2 (10-bit color config). */
    struct garnet_vt_vp9_frame parsed;
    assert(garnet_vt_vp9_frame_init(&parsed, intraP0, intraP0Len, NULL, NULL) == VK_SUCCESS);
    assert(parsed.std.flags.intra_only && !parsed.std.flags.show_frame && parsed.color.BitDepth == 8 &&
           parsed.color.color_space == STD_VIDEO_VP9_COLOR_SPACE_BT_601 && parsed.std.refresh_frame_flags == 0x08);
    assert(garnet_vt_vp9_frame_init(&parsed, intraP2, intraP2Len, NULL, NULL) == VK_SUCCESS);
    assert(parsed.std.flags.intra_only && !parsed.std.flags.show_frame && parsed.color.BitDepth == 10 &&
           parsed.std.profile == STD_VIDEO_VP9_PROFILE_2 && parsed.std.refresh_frame_flags == 0x08);

    /* End-to-end TU flow: keyframe -> superframe [hidden altref, visible inter] -> show_existing_frame -> non-ref -> intra_only. */
    const struct garnet_video_device device = {
        .device = (VkDevice)(uintptr_t)2,
        .getDeviceProcAddr = &vp9_tu_proc,
    };
    const struct garnet_vt_session session = {
        .handle = (VkVideoSessionKHR)(uintptr_t)4,
        .operation = VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR,
        .bitDepth = 8,
        .bitstreamOffsetAlignment = 128,
        .bitstreamSizeAlignment = 256,
    };
    const VkExtent2D extent = {64, 64};
    struct garnet_vt_optimal_image slotImages[9];
    VkVideoPictureResourceInfoKHR dpbSlots[9];
    for (unsigned i = 0; i < 9; ++i) {
        slotImages[i] = (struct garnet_vt_optimal_image){
            .image = (VkImage)(uintptr_t)(50 + i),
            .view = (VkImageView)(uintptr_t)(100 + i),
            .resource = {
                .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
                .codedExtent = extent,
                .imageViewBinding = (VkImageView)(uintptr_t)(100 + i),
            },
            .layout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        dpbSlots[i] = (VkVideoPictureResourceInfoKHR){
            .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
            .codedExtent = extent,
            .baseArrayLayer = i,
            .imageViewBinding = (VkImageView)(uintptr_t)(400 + i),
        };
    }
    struct garnet_vt_optimal_image scratch = {
        .image = (VkImage)(uintptr_t)299,
        .view = (VkImageView)(uintptr_t)399,
        .resource = {
            .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
            .codedExtent = extent,
            .imageViewBinding = (VkImageView)(uintptr_t)399,
        },
        .layout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    uint8_t bsBuf[512];
    const struct garnet_vt_bitstream bitstream = { .buffer = (VkBuffer)(uintptr_t)7, .mapping = bsBuf, .bytes = sizeof(bsBuf) };
    const VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)6;
    struct garnet_vt_vp9_dpb dpb = {0}, pending = {0};
    struct garnet_vt_vp9_tu_result summary = {0}, rec = {0};
    unsigned flushes = 0;

    /* 1. Keyframe into slot 0 */
    memset(&av1Cap, 0, sizeof(av1Cap));
    memset(&vp9TuCap, 0, sizeof(vp9TuCap));
    assert(garnet_vt_inspect_vp9_tu(kf, kfLen, extent, 8, false, &dpb, &summary) == VK_SUCCESS);
    assert(summary.frameCount == 1 && summary.decodeCount == 1 && summary.hasOutput && summary.outputSlot == 0 &&
           summary.slotAllocMask == (1u << 0) && !summary.needsScratchOutput);
    assert(garnet_vt_record_vp9_tu(&device, &session, cmd, &bitstream, kf, kfLen, extent, &scratch, slotImages,
                                   dpbSlots, &dpb, &pending, test_av1_flush_cb, &flushes, &rec) == VK_SUCCESS);
    assert(rec.decodeCount == 1 && vp9TuCap.decodeCount == 1 && vp9TuCap.setupSlots[0] == 0 &&
           vp9TuCap.dstViews[0] == slotImages[0].view && av1Cap.resetCount == 1 && flushes == 0);
    garnet_vt_vp9_dpb_copy(&dpb, &pending);
    assert(dpb.initialized && dpb.previous.picture.pStdPictureInfo == &dpb.previous.std);

    /* 2. Superframe [hidden altref -> slot 1 (ref 2), visible inter -> slot 2 (ref 0)] */
    memset(&av1Cap, 0, sizeof(av1Cap));
    memset(&vp9TuCap, 0, sizeof(vp9TuCap));
    assert(garnet_vt_inspect_vp9_tu(sf, sfLen, extent, 8, false, &dpb, &summary) == VK_SUCCESS);
    assert(summary.frameCount == 2 && summary.decodeCount == 2 && summary.hasOutput && summary.outputSlot == 2 &&
           summary.slotAllocMask == ((1u << 1) | (1u << 2)));
    assert(garnet_vt_record_vp9_tu(&device, &session, cmd, &bitstream, sf, sfLen, extent, &scratch, slotImages,
                                   dpbSlots, &dpb, &pending, test_av1_flush_cb, &flushes, &rec) == VK_SUCCESS);
    assert(flushes == 1 && vp9TuCap.decodeCount == 2 && vp9TuCap.setupSlots[0] == 1 && vp9TuCap.setupSlots[1] == 2 &&
           !vp9TuCap.usePrevMvs[0] && !vp9TuCap.usePrevMvs[1] && vp9TuCap.refSlots[1][2] == 1 &&
           vp9TuCap.dstViews[0] == slotImages[1].view && vp9TuCap.dstViews[1] == slotImages[2].view);
    garnet_vt_vp9_dpb_copy(&dpb, &pending);
    assert(dpb.references[2].slot == 1 && dpb.references[0].slot == 2 && dpb.references[1].slot == 0);

    /* 3. show_existing_frame for ref 2 (altref in slot 1) -> zero decodes, emits slot 1, leaves DPB untouched */
    const uint8_t showExistingAlt = 0x8au; /* marker=2, prof=0, sef=1, idx=2 */
    memset(&av1Cap, 0, sizeof(av1Cap));
    memset(&vp9TuCap, 0, sizeof(vp9TuCap));
    assert(garnet_vt_inspect_vp9_tu(&showExistingAlt, 1, extent, 8, false, &dpb, &summary) == VK_SUCCESS);
    assert(summary.frameCount == 1 && summary.decodeCount == 0 && summary.hasOutput && summary.outputSlot == 1);
    assert(garnet_vt_record_vp9_tu(&device, &session, VK_NULL_HANDLE, &bitstream, &showExistingAlt, 1, extent, &scratch,
                                   slotImages, dpbSlots, &dpb, &pending, test_av1_flush_cb, &flushes, &rec) == VK_SUCCESS);
    assert(rec.decodeCount == 0 && vp9TuCap.decodeCount == 0 && rec.hasOutput && rec.outputSlot == 1);
    garnet_vt_vp9_dpb_copy(&dpb, &pending);
    assert(dpb.references[0].slot == 2 && dpb.references[2].slot == 1);

    /* 4. Non-reference visible inter -> uses scratchOutput (outputSlot == -1) and UsePrevFrameMvs == true */
    memset(&av1Cap, 0, sizeof(av1Cap));
    memset(&vp9TuCap, 0, sizeof(vp9TuCap));
    assert(garnet_vt_inspect_vp9_tu(nonRef, nonRefLen, extent, 8, false, &dpb, &summary) == VK_SUCCESS);
    assert(summary.decodeCount == 1 && summary.hasOutput && summary.outputSlot == -1 && summary.needsScratchOutput);
    assert(garnet_vt_record_vp9_tu(&device, &session, cmd, &bitstream, nonRef, nonRefLen, extent, &scratch, slotImages,
                                   dpbSlots, &dpb, &pending, test_av1_flush_cb, &flushes, &rec) == VK_SUCCESS);
    assert(vp9TuCap.decodeCount == 1 && vp9TuCap.usePrevMvs[0] && vp9TuCap.dstViews[0] == scratch.view);
    garnet_vt_vp9_dpb_copy(&dpb, &pending);

    /* 5. Standalone hidden intra_only -> decodeCount == 1, hasOutput == false, next inter has UsePrevFrameMvs == false */
    memset(&av1Cap, 0, sizeof(av1Cap));
    memset(&vp9TuCap, 0, sizeof(vp9TuCap));
    assert(garnet_vt_inspect_vp9_tu(intraP0, intraP0Len, extent, 8, false, &dpb, &summary) == VK_SUCCESS);
    assert(summary.decodeCount == 1 && !summary.hasOutput && summary.outputSlot == -1);
    assert(garnet_vt_record_vp9_tu(&device, &session, cmd, &bitstream, intraP0, intraP0Len, extent, &scratch, slotImages,
                                   dpbSlots, &dpb, &pending, test_av1_flush_cb, &flushes, &rec) == VK_SUCCESS);
    assert(vp9TuCap.decodeCount == 1 && vp9TuCap.intraOnly[0] && !av1Cap.resetCount);
    garnet_vt_vp9_dpb_copy(&dpb, &pending);
    assert(garnet_vt_vp9_frame_init(&parsed, visInter, visLen, &dpb.previous, dpb.references) == VK_SUCCESS &&
           !parsed.std.flags.UsePrevFrameMvs);

    /* 6. Superframe with two visible frames must be rejected fail-closed. */
    uint8_t twoVis[128];
    memcpy(twoVis, visInter, visLen);
    memcpy(twoVis + visLen, visInter, visLen);
    twoVis[2 * visLen + 0] = 0xc1; /* bpl=1, count=2 */
    twoVis[2 * visLen + 1] = (uint8_t)visLen;
    twoVis[2 * visLen + 2] = (uint8_t)visLen;
    twoVis[2 * visLen + 3] = 0xc1;
    assert(garnet_vt_inspect_vp9_tu(twoVis, 2 * visLen + 4, extent, 8, false, &dpb, &summary) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
}

static void test_av1_tu_and_mirrors(void) {
    const struct garnet_video_device device = {
        .device = (VkDevice)(uintptr_t)2,
        .getDeviceProcAddr = &av1_tu_proc,
    };
    const struct garnet_vt_session session = {
        .handle = (VkVideoSessionKHR)(uintptr_t)4,
        .parameters = (VkVideoSessionParametersKHR)(uintptr_t)5,
        .operation = VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR,
        .bitstreamSizeAlignment = 256,
        .bitstreamOffsetAlignment = 128,
    };
    const VkExtent2D extent = {64, 64};
    struct garnet_vt_optimal_image dpbImages[9];
    for (unsigned i = 0; i < 9; ++i) {
        dpbImages[i] = (struct garnet_vt_optimal_image){
            .image = (VkImage)(uintptr_t)(50 + i),
            .view = (VkImageView)(uintptr_t)(100 + i),
            .resource = {
                .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
                .codedExtent = extent,
                .imageViewBinding = (VkImageView)(uintptr_t)(100 + i),
            },
            .layout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
    }
    struct garnet_vt_optimal_image mirrors[8];
    for (unsigned i = 0; i < 8; ++i) {
        mirrors[i] = (struct garnet_vt_optimal_image){
            .image = (VkImage)(uintptr_t)(200 + i),
            .view = (VkImageView)(uintptr_t)(300 + i),
            .resource = {
                .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
                .codedExtent = extent,
                .imageViewBinding = (VkImageView)(uintptr_t)(300 + i),
            },
            .layout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
    }
    struct garnet_vt_optimal_image scratch = {
        .image = (VkImage)(uintptr_t)299,
        .view = (VkImageView)(uintptr_t)399,
        .resource = {
            .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
            .codedExtent = extent,
            .imageViewBinding = (VkImageView)(uintptr_t)399,
        },
        .layout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    uint8_t staging[2048];
    const struct garnet_vt_bitstream bitstream = { .mapping = staging, .bytes = sizeof(staging), .buffer = (VkBuffer)(uintptr_t)7 };
    const VkCommandBuffer commands = (VkCommandBuffer)(uintptr_t)6;

    /* 1. Sequence header with decoder_model_info=1, equal_picture_interval=0, frame_id_numbers=1, film_grain=1. */
    uint8_t cfg[128];
    const size_t cfgLen = av1_build_seq_config(cfg, true, true, true);
    struct garnet_vt_av1_parameters params;
    assert(garnet_vt_av1_config(&params, cfg, cfgLen) == VK_SUCCESS);
    assert(params.decoderModel && !params.timing.flags.equal_picture_interval &&
           params.sequence.flags.frame_id_numbers_present_flag &&
           params.sequence.flags.film_grain_params_present &&
           params.bufferRemovalTimeLengthMinus1 == 3 &&
           params.framePresentationTimeLengthMinus1 == 5);

    /* 2. Keyframe (OH=0, id=1, refresh=0xFF, grain=0) -> Tier-3 COINCIDE directly on dpbImages[0], no mirror allocated. */
    struct garnet_vt_av1_dpb dpb = {0}, next = {0};
    struct garnet_vt_av1_tu_result summary = {0}, tuRes = {0};
    struct av1_test_frame_spec fKey = {
        .frameType = 0, .showFrame = true, .orderHint = 0, .refreshFlags = 0xff,
        .decoderModel = true, .frameIds = true, .frameId = 1,
        .seqFilmGrain = true, .applyGrain = false,
    };
    size_t len = av1_append_test_frame_obu(staging, 0, &fKey);
    assert(garnet_vt_inspect_av1_tu(&params, staging, len, extent, &dpb, &summary) == VK_SUCCESS);
    assert(summary.frameCount == 1 && summary.decodeCount == 1 && !summary.mirrorAllocMask &&
           !summary.needsScratchOutput && summary.hasOutput && !summary.outputIsMirror &&
           summary.outputDpbSlot == 0 && summary.outputWasWritten);
    av1Cap = (struct av1_tu_capture){0};
    assert(garnet_vt_record_av1_tu(&device, &session, &params, commands, &bitstream, len, extent,
                                   &scratch, mirrors, dpbImages, &dpb, &next, NULL, NULL, &tuRes) == VK_SUCCESS);
    assert(av1Cap.decodeCount == 1 && av1Cap.resetCount == 1 && av1Cap.frameIds[0] == 1 &&
           av1Cap.dstViews[0] == dpbImages[0].view && !av1Cap.hasGrain[0] &&
           dpbImages[0].layout == VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR);
    dpbImages[0].layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; /* simulate transfer download */
    dpb = next;

    /* 3. Hidden-only TU with showable_frame=1 & apply_grain=1 (OH=8, id=2, refresh slot 1, ROTZOOM global motion):
     *    DISTINCT: un-grained ref in dpbImages[1], grained output in mirrors[0]; transitions dpbImages[0] back to DPB. */
    struct av1_test_frame_spec fHiddenGrain = {
        .frameType = 1, .showFrame = false, .showableFrame = true, .orderHint = 8,
        .primaryRef = 7, .refreshFlags = 0x02, .refIdx = {0, 0, 0, 0, 0, 0, 0},
        .decoderModel = true, .frameIds = true, .frameId = 2, .deltaFrameIdMinus1 = {0, 0, 0, 0, 0, 0, 0},
        .allowHighPrecMv = true,
        .gmEnabled = true, .gmType = 2, /* ROTZOOM */
        .gmParams = { 4 << 10, -3 << 10, (1 << 16) + (5 << 4), 2 << 4, -2 << 4, (1 << 16) + (5 << 4) },
        .prevGmParams = { 0, 0, 1 << 16, 0, 0, 1 << 16 },
        .seqFilmGrain = true, .applyGrain = true, .grainSeed = 0x4321,
    };
    len = av1_append_test_frame_obu(staging, 0, &fHiddenGrain);
    assert(garnet_vt_inspect_av1_tu(&params, staging, len, extent, &dpb, &summary) == VK_SUCCESS);
    assert(summary.frameCount == 1 && summary.decodeCount == 1 && !summary.hasOutput &&
           summary.mirrorAllocMask == (1u << 0) && !summary.needsScratchOutput);
    av1Cap = (struct av1_tu_capture){0};
    assert(garnet_vt_record_av1_tu(&device, &session, &params, commands, &bitstream, len, extent,
                                   &scratch, mirrors, dpbImages, &dpb, &next, NULL, NULL, &tuRes) == VK_SUCCESS);
    assert(av1Cap.decodeCount == 1 && !av1Cap.resetCount && !tuRes.hasOutput &&
           av1Cap.dstViews[0] == mirrors[0].view && av1Cap.hasGrain[0] && av1Cap.grainSeed[0] == 0x4321 &&
           dpbImages[0].layout == VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR &&
           dpbImages[1].layout == VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR &&
           mirrors[0].layout == VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR &&
           av1Cap.expectedFrameIds[0][0] == 1 &&
           av1Cap.gm[0].GmType[1] == 2 /* ROTZOOM */ &&
           av1Cap.gm[0].gm_params[1][0] == (4 << 10) && av1Cap.gm[0].gm_params[1][1] == (-3 << 10) &&
           av1Cap.gm[0].gm_params[1][2] == ((1 << 16) + (5 << 4)) && av1Cap.gm[0].gm_params[1][3] == (2 << 4) &&
           av1Cap.gm[0].gm_params[1][4] == (-2 << 4) && av1Cap.gm[0].gm_params[1][5] == ((1 << 16) + (5 << 4)));
    dpb = next;

    /* 4. Multi-Frame OBU TU with flushVideo callback (1 flush between 2 frames):
     *    Frame A: hidden non-showable (OH=4, id=3, refresh slot 2, AFFINE GM delta-predicted from slot 1) -> dpbImages[2]
     *    Frame B: shown inter (OH=2, id=4, refresh slot 3, short_signaling=1, TRANSLATION GM) -> dpbImages[3] */
    struct av1_test_frame_spec fHiddenAffine = {
        .frameType = 1, .showFrame = false, .showableFrame = false, .orderHint = 4,
        .primaryRef = 0, .refreshFlags = 0x04, .refIdx = {1, 0, 0, 0, 0, 0, 0},
        .decoderModel = true, .frameIds = true, .frameId = 3, .deltaFrameIdMinus1 = {0, 1, 1, 1, 1, 1, 1},
        .allowHighPrecMv = false,
        .gmEnabled = true, .gmType = 3, /* AFFINE delta-predicted from slot 1's ROTZOOM */
        .gmParams = { 6 << 10, -2 << 10, (1 << 16) + (7 << 4), 3 << 4, -1 << 4, (1 << 16) + (4 << 4) },
        .prevGmParams = { 4 << 10, -3 << 10, (1 << 16) + (5 << 4), 2 << 4, -2 << 4, (1 << 16) + (5 << 4) },
        .seqFilmGrain = true, .applyGrain = true, .grainSeed = 0x9999, /* must NOT be written since !show && !showable */
    };
    struct av1_test_frame_spec fShownShort = {
        .frameType = 1, .showFrame = true, .showableFrame = true, .orderHint = 2,
        .primaryRef = 7, .refreshFlags = 0x08, .shortSignaling = true, .lastIdx = 0, .goldIdx = 3,
        .decoderModel = true, .frameIds = true, .frameId = 4, .deltaFrameIdMinus1 = {2, 2, 2, 2, 0, 2, 1},
        .allowHighPrecMv = false, /* low-prec translation (shift=14) */
        .gmEnabled = true, .gmType = 1, /* TRANSLATION */
        .gmParams = { -5 << 14, 7 << 14, 1 << 16, 0, 0, 1 << 16 },
        .prevGmParams = { 0, 0, 1 << 16, 0, 0, 1 << 16 },
        .seqFilmGrain = true, .applyGrain = false,
    };
    len = av1_append_test_frame_obu(staging, 0, &fHiddenAffine);
    len = av1_append_test_frame_obu(staging, len, &fShownShort);
    assert(garnet_vt_inspect_av1_tu(&params, staging, len, extent, &dpb, &summary) == VK_SUCCESS);
    assert(summary.frameCount == 2 && summary.decodeCount == 2 && summary.hasOutput &&
           !summary.outputIsMirror && summary.outputDpbSlot == 3 && summary.outputWasWritten &&
           !summary.mirrorAllocMask);
    av1Cap = (struct av1_tu_capture){0};
    unsigned flushes = 0;
    assert(garnet_vt_record_av1_tu(&device, &session, &params, commands, &bitstream, len, extent,
                                   &scratch, mirrors, dpbImages, &dpb, &next, &test_av1_flush_cb, &flushes, &tuRes) == VK_SUCCESS);
    assert(flushes == 1 && av1Cap.decodeCount == 2 && av1Cap.beginCount == 2 && av1Cap.endCount == 2 &&
           av1Cap.dpbBarriers == 0 && av1Cap.imageBarriers == 2 &&
           av1Cap.dstViews[0] == dpbImages[2].view && av1Cap.dstViews[1] == dpbImages[3].view &&
           !av1Cap.hasGrain[0] && !av1Cap.hasGrain[1]);
    /* Verify AFFINE global motion delta-prediction on frame 0. */
    assert(av1Cap.gm[0].GmType[1] == 3 /* AFFINE */ &&
           av1Cap.gm[0].gm_params[1][0] == (6 << 10) && av1Cap.gm[0].gm_params[1][1] == (-2 << 10) &&
           av1Cap.gm[0].gm_params[1][2] == ((1 << 16) + (7 << 4)) && av1Cap.gm[0].gm_params[1][3] == (3 << 4) &&
           av1Cap.gm[0].gm_params[1][4] == (-1 << 4) && av1Cap.gm[0].gm_params[1][5] == ((1 << 16) + (4 << 4)));
    /* Verify AV1 7.8 set_frame_refs() derived slots + TRANSLATION GM on frame 1. */
    assert(av1Cap.refSlots[1][0] == 0 && av1Cap.refSlots[1][3] == 0 &&
           av1Cap.refSlots[1][4] == 2 && av1Cap.refSlots[1][6] == 1 &&
           av1Cap.gm[1].GmType[1] == 1 /* TRANSLATION */ &&
           av1Cap.gm[1].gm_params[1][0] == (-5 << 14) && av1Cap.gm[1].gm_params[1][1] == (7 << 14));
    dpb = next;

    /* 5. show_existing_frame == 1 for apply_grain==1 hidden frame (slot 1 -> mirror 0): 0 VCN decodes! */
    struct av1_test_frame_spec fShowGrain1 = {
        .showExisting = true, .showExistingIdx = 1, .decoderModel = true, .frameIds = true, .frameId = 2,
    };
    len = av1_append_test_frame_obu(staging, 0, &fShowGrain1);
    assert(garnet_vt_inspect_av1_tu(&params, staging, len, extent, &dpb, &summary) == VK_SUCCESS);
    assert(summary.frameCount == 1 && summary.decodeCount == 0 && summary.hasOutput &&
           summary.outputIsMirror && summary.outputMirrorIndex == 0 && !summary.outputWasWritten);
    av1Cap = (struct av1_tu_capture){0};
    assert(garnet_vt_record_av1_tu(&device, &session, &params, VK_NULL_HANDLE, &bitstream, len, extent,
                                   NULL, mirrors, dpbImages, &dpb, &next, NULL, NULL, &tuRes) == VK_SUCCESS);
    assert(av1Cap.decodeCount == 0 && av1Cap.beginCount == 0 && av1Cap.endCount == 0 &&
           tuRes.decodeCount == 0 && tuRes.hasOutput && tuRes.outputIsMirror &&
           tuRes.outputMirrorIndex == 0 && !tuRes.outputWasWritten);
    dpb = next;

    /* 6. show_existing_frame == 1 for apply_grain==0 keyframe (slot 0 -> dpbImages[0]):
     *    0 VCN decodes AND refreshes all 8 logical ref slots (AV1 spec 5.9.2 KEY_FRAME rule)! */
    struct av1_test_frame_spec fShowGrain0Key = {
        .showExisting = true, .showExistingIdx = 0, .decoderModel = true, .frameIds = true, .frameId = 1,
    };
    len = av1_append_test_frame_obu(staging, 0, &fShowGrain0Key);
    av1Cap = (struct av1_tu_capture){0};
    assert(garnet_vt_record_av1_tu(&device, &session, &params, VK_NULL_HANDLE, &bitstream, len, extent,
                                   NULL, mirrors, dpbImages, &dpb, &next, NULL, NULL, &tuRes) == VK_SUCCESS);
    assert(av1Cap.decodeCount == 0 && tuRes.hasOutput && !tuRes.outputIsMirror &&
           tuRes.outputDpbSlot == 0 && !tuRes.outputWasWritten);
    for (unsigned i = 0; i < 8; ++i) assert(next.map[i] == 0 && next.mirrorMap[i] == UINT8_MAX);
    dpb = next;

    /* 7. Non-reference shown frame (refresh_frame_flags=0): COINCIDE on scratchOutput, preserves all DPB slots. */
    struct av1_test_frame_spec fNoRef = {
        .frameType = 1, .showFrame = true, .orderHint = 10, .primaryRef = 7, .refreshFlags = 0x00,
        .refIdx = {0, 0, 0, 0, 0, 0, 0},
        .decoderModel = true, .frameIds = true, .frameId = 5, .deltaFrameIdMinus1 = {3, 3, 3, 3, 3, 3, 3},
        .seqFilmGrain = true, .applyGrain = false,
    };
    len = av1_append_test_frame_obu(staging, 0, &fNoRef);
    assert(garnet_vt_inspect_av1_tu(&params, staging, len, extent, &dpb, &summary) == VK_SUCCESS);
    assert(summary.needsScratchOutput && !summary.mirrorAllocMask && summary.hasOutput &&
           !summary.outputIsMirror && summary.outputMirrorIndex == -1 && summary.outputDpbSlot == -1);
    av1Cap = (struct av1_tu_capture){0};
    assert(garnet_vt_record_av1_tu(&device, &session, &params, commands, &bitstream, len, extent,
                                   &scratch, mirrors, dpbImages, &dpb, &next, NULL, NULL, &tuRes) == VK_SUCCESS);
    assert(av1Cap.decodeCount == 1 && av1Cap.dstViews[0] == scratch.view &&
           !memcmp(next.mirrorMap, dpb.mirrorMap, sizeof(dpb.mirrorMap)));
    dpb = next;

    /* 8. 8-slot pigeonhole mirror allocation with apply_grain==1: fill slots 0..7, overwrite slot 0 -> reuses mirror 0! */
    const size_t grainSimpleCfgLen = av1_build_seq_config(cfg, false, false, true);
    assert(garnet_vt_av1_config(&params, cfg, grainSimpleCfgLen) == VK_SUCCESS);
    dpb = (struct garnet_vt_av1_dpb){0};
    struct av1_test_frame_spec fSimple = {
        .frameType = 0, .showFrame = true, .orderHint = 250, .refreshFlags = 0xff,
        .seqFilmGrain = true, .applyGrain = true, .grainSeed = 1,
    };
    len = av1_append_test_frame_obu(staging, 0, &fSimple);
    av1Cap = (struct av1_tu_capture){0};
    assert(garnet_vt_record_av1_tu(&device, &session, &params, commands, &bitstream, len, extent,
                                   &scratch, mirrors, dpbImages, &dpb, &next, NULL, NULL, &tuRes) == VK_SUCCESS);
    dpb = next;
    for (unsigned slot = 1; slot < 8; ++slot) {
        struct av1_test_frame_spec fFill = {
            .frameType = 1, .showFrame = false, .showableFrame = true, .orderHint = (uint8_t)(250u + slot),
            .primaryRef = 7, .refreshFlags = (uint8_t)(1u << slot), .refIdx = {0, 0, 0, 0, 0, 0, 0},
            .seqFilmGrain = true, .applyGrain = true, .grainSeed = (uint16_t)(10 + slot),
        };
        len = av1_append_test_frame_obu(staging, 0, &fFill);
        av1Cap = (struct av1_tu_capture){0};
        assert(garnet_vt_record_av1_tu(&device, &session, &params, commands, &bitstream, len, extent,
                                       &scratch, mirrors, dpbImages, &dpb, &next, NULL, NULL, &tuRes) == VK_SUCCESS);
        assert(next.mirrorMap[slot] == slot);
        dpb = next;
    }
    /* Refreshing slot 0 with short_signaling across OH wrap-around reuses mirror 0 and resolves wrapped ALTREF. */
    struct av1_test_frame_spec fWrap = {
        .frameType = 1, .showFrame = true, .orderHint = 254, .primaryRef = 7, .refreshFlags = 0x01,
        .shortSignaling = true, .lastIdx = 3, .goldIdx = 0,
        .seqFilmGrain = true, .applyGrain = true, .grainSeed = 99,
    };
    len = av1_append_test_frame_obu(staging, 0, &fWrap);
    av1Cap = (struct av1_tu_capture){0};
    assert(garnet_vt_record_av1_tu(&device, &session, &params, commands, &bitstream, len, extent,
                                   &scratch, mirrors, dpbImages, &dpb, &next, NULL, NULL, &tuRes) == VK_SUCCESS);
    assert(tuRes.outputIsMirror && tuRes.outputMirrorIndex == 0 && next.mirrorMap[0] == 0 &&
           av1Cap.dstViews[0] == mirrors[0].view &&
           av1Cap.refSlots[0][0] == dpb.map[3] &&
           av1Cap.refSlots[0][1] == dpb.map[2] &&
           av1Cap.refSlots[0][2] == dpb.map[1] &&
           av1Cap.refSlots[0][3] == dpb.map[0] &&
           av1Cap.refSlots[0][4] == dpb.map[4] &&
           av1Cap.refSlots[0][5] == dpb.map[5] &&
           av1Cap.refSlots[0][6] == dpb.map[7]);
    for (unsigned slot = 1; slot < 8; ++slot) assert(next.mirrorMap[slot] == slot);

    /* 9. In-band OBU_SEQUENCE_HEADER differing in coding tools from av1C (e.g. SVT-AV1):
     *    inspect accepts & exposes payload, replace_parameters updates session params, record succeeds;
     *    turning film_grain_params_present from 0->1 mid-session is rejected fail-closed. */
    uint8_t svtCfg[128];
    const size_t svtCfgLen = av1_build_seq_config(svtCfg, true, false, false);
    assert(garnet_vt_av1_config(&params, svtCfg, svtCfgLen) == VK_SUCCESS);
    assert(!params.sequence.flags.film_grain_params_present);
    uint8_t altSeqCfg[128];
    const size_t altSeqCfgLen = av1_build_seq_config(altSeqCfg, false, false, false);
    const size_t seqObuLen = altSeqCfgLen - 4;
    memcpy(staging, altSeqCfg + 4, seqObuLen);
    struct av1_test_frame_spec fInBand = { .frameType = 0, .showFrame = true, .orderHint = 0, .refreshFlags = 0xff };
    len = av1_append_test_frame_obu(staging, seqObuLen, &fInBand);
    dpb = (struct garnet_vt_av1_dpb){0};
    assert(garnet_vt_inspect_av1_tu(&params, staging, len, extent, &dpb, &summary) == VK_SUCCESS);
    assert(summary.sequenceBytes == seqObuLen - 2 && summary.sequencePayload == staging + 2 && summary.decodeCount == 1);
    assert(garnet_vt_record_av1_tu(&device, &session, &params, commands, &bitstream, len, extent,
                                   &scratch, mirrors, dpbImages, &dpb, &next, NULL, NULL, &tuRes) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
    uint8_t grainCfg[128];
    const size_t grainCfgLen = av1_build_seq_config(grainCfg, false, false, true);
    memcpy(staging, grainCfg + 4, grainCfgLen - 4);
    const size_t badLen = av1_append_test_frame_obu(staging, grainCfgLen - 4, &fInBand);
    assert(garnet_vt_inspect_av1_tu(&params, staging, badLen, extent, &dpb, &summary) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
    struct garnet_vt_session replaceSession = {
        .handle = (VkVideoSessionKHR)(uintptr_t)4,
        .parameters = (VkVideoSessionParametersKHR)(uintptr_t)5,
        .operation = VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR,
        .bitstreamSizeAlignment = 256,
        .bitstreamOffsetAlignment = 128,
    };
    const struct garnet_video_device replaceDevice = {
        .device = (VkDevice)(uintptr_t)2,
        .getDeviceProcAddr = &replace_params_proc,
    };
    replaceCreateCalls = replaceDestroyCalls = 0;
    replaceDestroyedHandle = VK_NULL_HANDLE;
    replaceFailCreate = true;
    assert(garnet_vt_av1_replace_parameters(&replaceDevice, &replaceSession, &params,
                                            altSeqCfg + 6, seqObuLen - 2) == VK_ERROR_OUT_OF_HOST_MEMORY);
    assert(replaceSession.parameters == (VkVideoSessionParametersKHR)(uintptr_t)5 &&
           replaceDestroyCalls == 0 && params.decoderModel);
    replaceFailCreate = false;
    assert(garnet_vt_av1_replace_parameters(&replaceDevice, &replaceSession, &params,
                                            altSeqCfg + 6, seqObuLen - 2) == VK_SUCCESS);
    assert(replaceDestroyCalls == 1 && replaceDestroyedHandle == (VkVideoSessionParametersKHR)(uintptr_t)5 &&
           replaceSession.parameters == (VkVideoSessionParametersKHR)(uintptr_t)102 &&
           params.sequenceBytes == seqObuLen - 2 && !params.decoderModel &&
           params.sequence.pColorConfig == &params.color && params.info.pStdSequenceHeader == &params.sequence);
    memcpy(staging, altSeqCfg + 4, seqObuLen);
    len = av1_append_test_frame_obu(staging, seqObuLen, &fInBand);
    av1Cap = (struct av1_tu_capture){0};
    assert(garnet_vt_record_av1_tu(&device, &session, &params, commands, &bitstream, len, extent,
                                   &scratch, mirrors, dpbImages, &dpb, &next, NULL, NULL, &tuRes) == VK_SUCCESS);
    assert(av1Cap.decodeCount == 1 && !tuRes.outputIsMirror && tuRes.outputDpbSlot == 0);
}

static void test_rate_control(void) {
    const VkVideoEncodeCapabilitiesKHR capabilities = {
        .rateControlModes = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR |
                            VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR |
                            VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR,
        .maxRateControlLayers = 1, .maxBitrate = 10000000,
    };
    struct garnet_vt_rate_request request = { .frameRate = {60, 1}, .realTime = true, .lowLatency = true };
    struct garnet_vt_rate_control control;
    assert(garnet_vt_init_rate_control(&control, &request, &capabilities) == VK_SUCCESS);
    assert(control.info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR && !control.info.layerCount);
    request.averageBitrate = 4000000;
    assert(garnet_vt_init_rate_control(&control, &request, &capabilities) == VK_SUCCESS);
    assert(control.info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR);
    assert(control.info.pLayers->maxBitrate == 4000000 && control.info.virtualBufferSizeInMs == 17);
    request.maximumBitrate = 8000000;
    assert(garnet_vt_init_rate_control(&control, &request, &capabilities) == VK_SUCCESS);
    assert(control.info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR);
    assert(control.info.pLayers->averageBitrate == 4000000 && control.info.pLayers->maxBitrate == 8000000);
    request.realTime = request.lowLatency = false;
    request.peakWindowMs = 250;
    assert(garnet_vt_init_rate_control(&control, &request, &capabilities) == VK_SUCCESS);
    assert(control.info.virtualBufferSizeInMs == 250 && control.info.initialVirtualBufferSizeInMs == 250);
    request.lowLatency = true;
    assert(garnet_vt_init_rate_control(&control, &request, &capabilities) == VK_SUCCESS);
    assert(control.info.virtualBufferSizeInMs == 17);
    request.maximumBitrate = 3000000;
    assert(garnet_vt_init_rate_control(&control, &request, &capabilities) == VK_ERROR_FEATURE_NOT_PRESENT);
}

static unsigned packetResources;
static bool failPacketMap;
static uint8_t packetMap[1024];

static VKAPI_ATTR VkResult VKAPI_CALL create_packet(VkDevice device, const VkBufferCreateInfo *info,
                                                    const VkAllocationCallbacks *allocator, VkBuffer *out) {
    const VkVideoProfileListInfoKHR *profiles = info->pNext;
    assert(device && !allocator && !packetResources && info->size == 512 &&
           info->usage == VK_BUFFER_USAGE_VIDEO_DECODE_SRC_BIT_KHR && profiles->profileCount == 1 &&
           profiles->pProfiles->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR);
    ++packetResources;
    *out = (VkBuffer)(uintptr_t)9;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL packet_requirements(VkDevice device, const VkBufferMemoryRequirementsInfo2 *info,
                                                      VkMemoryRequirements2 *out) {
    assert(device && info->buffer && packetResources == 1);
    out->memoryRequirements = (VkMemoryRequirements){ .size = 1024, .alignment = 256, .memoryTypeBits = 7 };
}

static VKAPI_ATTR void VKAPI_CALL packet_memory_types(VkPhysicalDevice device, VkPhysicalDeviceMemoryProperties *types) {
    assert(device);
    *types = (VkPhysicalDeviceMemoryProperties){ .memoryTypeCount = 3, .memoryTypes = {
        { .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT },
        { .propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT },
        { .propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT },
    } };
}

static VKAPI_ATTR VkResult VKAPI_CALL allocate_packet(VkDevice device, const VkMemoryAllocateInfo *info,
                                                      const VkAllocationCallbacks *allocator, VkDeviceMemory *out) {
    assert(device && !allocator && packetResources == 1 && info->allocationSize == 1024 && info->memoryTypeIndex == 2);
    ++packetResources;
    *out = (VkDeviceMemory)(uintptr_t)4;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL bind_packet(VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset) {
    assert(device && buffer && memory && !offset && packetResources == 2);
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL map_packet(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset,
                                                 VkDeviceSize size, VkMemoryMapFlags flags, void **out) {
    assert(device && memory && !offset && !flags && size == 512 && packetResources == 2);
    if (failPacketMap) return VK_ERROR_MEMORY_MAP_FAILED;
    ++packetResources;
    *out = packetMap;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL unmap_packet(VkDevice device, VkDeviceMemory memory) {
    assert(device && memory && packetResources == 3);
    --packetResources;
}

static VKAPI_ATTR void VKAPI_CALL destroy_packet(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks *allocator) {
    assert(device && buffer && !allocator && packetResources == 2);
    --packetResources;
}

static VKAPI_ATTR void VKAPI_CALL free_packet(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks *allocator) {
    assert(device && memory && !allocator && packetResources == 1);
    --packetResources;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL packet_device_proc(VkDevice device, const char *name) {
    assert(device);
    if (!strcmp(name, "vkCreateBuffer")) return (PFN_vkVoidFunction)&create_packet;
    if (!strcmp(name, "vkGetBufferMemoryRequirements2")) return (PFN_vkVoidFunction)&packet_requirements;
    if (!strcmp(name, "vkAllocateMemory")) return (PFN_vkVoidFunction)&allocate_packet;
    if (!strcmp(name, "vkBindBufferMemory")) return (PFN_vkVoidFunction)&bind_packet;
    if (!strcmp(name, "vkMapMemory")) return (PFN_vkVoidFunction)&map_packet;
    if (!strcmp(name, "vkUnmapMemory")) return (PFN_vkVoidFunction)&unmap_packet;
    if (!strcmp(name, "vkDestroyBuffer")) return (PFN_vkVoidFunction)&destroy_packet;
    if (!strcmp(name, "vkFreeMemory")) return (PFN_vkVoidFunction)&free_packet;
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL packet_instance_proc(VkInstance instance, const char *name) {
    assert(instance);
    return !strcmp(name, "vkGetPhysicalDeviceMemoryProperties") ? (PFN_vkVoidFunction)&packet_memory_types : NULL;
}

static void test_bitstream_buffer(void) {
    struct garnet_vt_profile profile;
    assert(garnet_vt_init_profile(&profile, 'avc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
           VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8, STD_VIDEO_H264_PROFILE_IDC_HIGH, false) == VK_SUCCESS);
    const struct garnet_video_device device = { .device = (VkDevice)(uintptr_t)2, .instance = (VkInstance)(uintptr_t)1,
        .physicalDevice = (VkPhysicalDevice)(uintptr_t)3, .getDeviceProcAddr = &packet_device_proc,
        .getInstanceProcAddr = &packet_instance_proc };
    const struct garnet_vt_session session = { .handle = (VkVideoSessionKHR)(uintptr_t)4,
        .operation = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, .bitstreamSizeAlignment = 256 };
    struct garnet_vt_bitstream bitstream;
    assert(garnet_vt_create_bitstream(&device, &session, &profile.info, UINT32_MAX, &bitstream) != VK_SUCCESS && !packetResources);
    failPacketMap = true;
    assert(garnet_vt_create_bitstream(&device, &session, &profile.info, 257, &bitstream) == VK_ERROR_MEMORY_MAP_FAILED);
    assert(!packetResources && !bitstream.buffer && !bitstream.memory && !bitstream.mapping);
    failPacketMap = false;
    assert(garnet_vt_create_bitstream(&device, &session, &profile.info, 257, &bitstream) == VK_SUCCESS);
    assert(packetResources == 3 && bitstream.mapping == packetMap && bitstream.bytes == 512);
    garnet_vt_destroy_bitstream(&device, &bitstream);
    assert(!packetResources && !bitstream.mapping && !bitstream.bytes);
}

int main(void) {
    test_h264_inter_pictures();
    test_vp9_dpb();
    test_nal_sample();
    test_h264_parameters();
    test_h264_idr();
    test_av1_config();
    test_vp9_keyframes();
    const VkExtensionProperties extensions[] = {
        {VK_KHR_VIDEO_QUEUE_EXTENSION_NAME, 1},
        {VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME, 1},
        {VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME, 1},
        {VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME, 1},
        {VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME, 1},
        {VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME, 1},
        {VK_VALVE_VIDEO_ENCODE_RGB_CONVERSION_EXTENSION_NAME, 1},
    };
    const uint32_t extensionCount = sizeof extensions / sizeof extensions[0];
    const VkQueueFamilyProperties families[] = {
        { .queueFlags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_VIDEO_DECODE_BIT_KHR, .queueCount = 1 },
        { .queueFlags = VK_QUEUE_VIDEO_DECODE_BIT_KHR | VK_QUEUE_VIDEO_ENCODE_BIT_KHR, .queueCount = 1 },
    };
    struct garnet_video_plan plan = {0};
    garnet_video_plan_init(&plan, NULL, &query_features, extensions, extensionCount, families, 2);
    assert(plan.family[0] == 1 && plan.family[1] == 1);
    assert(has_extension(&plan, VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME));
    assert(has_extension(&plan, VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME));
    assert(!has_extension(&plan, VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME));
    assert(has_extension(&plan, VK_VALVE_VIDEO_ENCODE_RGB_CONVERSION_EXTENSION_NAME));

    VkPhysicalDeviceVulkan13Features enabled = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    garnet_video_plan_enable(&plan, &enabled);
    assert(enabled.synchronization2 && enabled.pNext == &plan.rgbEncode && plan.rgbEncode.pNext == &plan.vp9 &&
           !plan.vp9.pNext);

    garnet_video_plan_init(&plan, NULL, &query_features, extensions, extensionCount, families, 1);
    assert(!plan.extensionCount && plan.family[0] == UINT32_MAX && plan.family[1] == UINT32_MAX);
    test_surface_layout();
    test_import_cache();
    test_video_session();
    test_codec_profiles();
    test_av1_session_limits();
    test_hevc_parameters();
    test_hevc_decode();
    test_av1_decode();
    test_av1_tu_and_mirrors();
    test_vp9_tu_and_features();
    test_rate_control();
    test_bitstream_buffer();
    test_gpu_transfer();
    test_surface_image();
    test_standalone_device();
    test_shared_device();
    return 0;
}
