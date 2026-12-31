#include "garnet_vt_session.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define DeviceProc(name) ((PFN_##name)device->getDeviceProcAddr(device->device, #name))

static bool is_encode(VkVideoCodecOperationFlagsKHR operation) {
    return (operation & (VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR | VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR |
                         VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR)) != 0;
}

void garnet_vt_destroy_commands(const struct garnet_video_device *device, struct garnet_vt_commands *commands) {
    if (commands->timeline) DeviceProc(vkDestroySemaphore)(device->device, commands->timeline, NULL);
    if (commands->transferPool) DeviceProc(vkDestroyCommandPool)(device->device, commands->transferPool, NULL);
    if (commands->videoPool) DeviceProc(vkDestroyCommandPool)(device->device, commands->videoPool, NULL);
    *commands = (struct garnet_vt_commands){0};
}

VkResult garnet_vt_begin_selected_commands(const struct garnet_video_device *device, const struct garnet_vt_commands *commands,
                                           bool video, bool transfer) {
    VkResult result = VK_SUCCESS;
    const VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    if (video) {
        result = DeviceProc(vkResetCommandPool)(device->device, commands->videoPool, 0);
        if (result == VK_SUCCESS) result = DeviceProc(vkBeginCommandBuffer)(commands->video, &begin);
    }
    if (result == VK_SUCCESS && transfer && commands->transferPool && commands->transfer) {
        result = DeviceProc(vkResetCommandPool)(device->device, commands->transferPool, 0);
        if (result == VK_SUCCESS) result = DeviceProc(vkBeginCommandBuffer)(commands->transfer, &begin);
    }
    return result;
}

VkResult garnet_vt_end_selected_commands(const struct garnet_video_device *device, const struct garnet_vt_commands *commands,
                                         bool video, bool transfer) {
    VkResult result = VK_SUCCESS;
    if (transfer && commands->transfer) result = DeviceProc(vkEndCommandBuffer)(commands->transfer);
    if (result == VK_SUCCESS && video) result = DeviceProc(vkEndCommandBuffer)(commands->video);
    return result;
}

VkResult garnet_vt_init_profile(struct garnet_vt_profile *profile, uint32_t fourcc, VkQueueFlagBits direction,
                               VkVideoChromaSubsamplingFlagsKHR chroma, uint32_t bitDepth,
                               StdVideoH264ProfileIdc avcProfile, bool protectedContent) {
    *profile = (struct garnet_vt_profile){0};
    if (direction != VK_QUEUE_VIDEO_DECODE_BIT_KHR && direction != VK_QUEUE_VIDEO_ENCODE_BIT_KHR)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    const bool encode = direction == VK_QUEUE_VIDEO_ENCODE_BIT_KHR;
    const bool allow12Bit = (fourcc == 'av01' && !encode);
    const bool is420 = chroma == VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    const bool is444 = chroma == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR;
    if (protectedContent || (!is420 && !is444) ||
        (bitDepth != 8 && bitDepth != 10 && (!allow12Bit || bitDepth != 12)))
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;

    VkVideoCodecOperationFlagBitsKHR operation;
    switch (fourcc) {
    case 'avc1':
        if (bitDepth != 8)
            return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
        if (is444) {
            if (avcProfile != STD_VIDEO_H264_PROFILE_IDC_HIGH_444_PREDICTIVE)
                return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
        } else if (avcProfile != STD_VIDEO_H264_PROFILE_IDC_BASELINE &&
                   avcProfile != STD_VIDEO_H264_PROFILE_IDC_MAIN &&
                   avcProfile != STD_VIDEO_H264_PROFILE_IDC_HIGH) {
            return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
        }
        if (encode) {
            operation = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
            profile->codec.encodeH264 = (VkVideoEncodeH264ProfileInfoKHR){
                .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR, .stdProfileIdc = avcProfile };
        } else {
            operation = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
            profile->codec.decodeH264 = (VkVideoDecodeH264ProfileInfoKHR){
                .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR, .stdProfileIdc = avcProfile,
                .pictureLayout = VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR };
        }
        break;
    case 'hvc1': {
        const StdVideoH265ProfileIdc hevcProfile = is444
            ? STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS
            : (bitDepth == 8 ? STD_VIDEO_H265_PROFILE_IDC_MAIN : STD_VIDEO_H265_PROFILE_IDC_MAIN_10);
        if (encode) {
            operation = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
            profile->codec.encodeH265 = (VkVideoEncodeH265ProfileInfoKHR){
                .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PROFILE_INFO_KHR, .stdProfileIdc = hevcProfile };
        } else {
            operation = VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
            profile->codec.decodeH265 = (VkVideoDecodeH265ProfileInfoKHR){
                .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR, .stdProfileIdc = hevcProfile };
        }
        break;
    }
    case 'av01':
        if (encode) {
            operation = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
            profile->codec.encodeAV1 = (VkVideoEncodeAV1ProfileInfoKHR){
                .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PROFILE_INFO_KHR,
                .stdProfile = is444 ? STD_VIDEO_AV1_PROFILE_HIGH : STD_VIDEO_AV1_PROFILE_MAIN };
        } else {
            operation = VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
            profile->codec.decodeAV1 = (VkVideoDecodeAV1ProfileInfoKHR){
                .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR,
                .stdProfile = bitDepth == 12 ? STD_VIDEO_AV1_PROFILE_PROFESSIONAL
                            : is444          ? STD_VIDEO_AV1_PROFILE_HIGH
                                             : STD_VIDEO_AV1_PROFILE_MAIN };
        }
        break;
    case 'vp09':
        if (encode || is444) return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
        operation = VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
        profile->codec.decodeVP9 = (VkVideoDecodeVP9ProfileInfoKHR){
            .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PROFILE_INFO_KHR,
            .stdProfile = bitDepth == 8 ? STD_VIDEO_VP9_PROFILE_0 : STD_VIDEO_VP9_PROFILE_2 };
        break;
    default:
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    }

    const VkVideoComponentBitDepthFlagsKHR depth =
        bitDepth == 8  ? VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR  :
        bitDepth == 10 ? VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR :
                         VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR;
    profile->info = (VkVideoProfileInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR, .pNext = &profile->codec,
        .videoCodecOperation = operation, .chromaSubsampling = chroma, .lumaBitDepth = depth, .chromaBitDepth = depth };
    return VK_SUCCESS;
}

static bool match_prefix(const char *str, const char *prefix, const char **rest) {
    const size_t len = strlen(prefix);
    if (strncmp(str, prefix, len) != 0) return false;
    *rest = str + len;
    return true;
}

bool garnet_vt_parse_profile_level(uint32_t fourcc, uint32_t bitDepth, const char *value,
                                   struct garnet_vt_profile_level *out) {
    if (!value || !out) return false;
    *out = (struct garnet_vt_profile_level){
        .h264Profile = STD_VIDEO_H264_PROFILE_IDC_INVALID,
        .h264Level = STD_VIDEO_H264_LEVEL_IDC_INVALID,
        .h265Profile = STD_VIDEO_H265_PROFILE_IDC_INVALID,
        .h265Level = STD_VIDEO_H265_LEVEL_IDC_INVALID,
        .av1Profile = STD_VIDEO_AV1_PROFILE_INVALID,
        .av1Level = STD_VIDEO_AV1_LEVEL_INVALID,
        .chroma = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR,
    };
    const char *levelStr = NULL;
    if (fourcc == 'avc1') {
        if (bitDepth != 8) return false;
        if (match_prefix(value, "H264_Baseline_", &levelStr)) {
            out->h264Profile = STD_VIDEO_H264_PROFILE_IDC_BASELINE;
        } else if (match_prefix(value, "H264_ConstrainedBaseline_", &levelStr)) {
            out->h264Profile = STD_VIDEO_H264_PROFILE_IDC_BASELINE;
            out->h264Constrained = true;
        } else if (match_prefix(value, "H264_Main_", &levelStr)) {
            out->h264Profile = STD_VIDEO_H264_PROFILE_IDC_MAIN;
        } else if (match_prefix(value, "H264_High444_", &levelStr)) {
            out->h264Profile = STD_VIDEO_H264_PROFILE_IDC_HIGH_444_PREDICTIVE;
            out->chroma = VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR;
        } else if (match_prefix(value, "H264_High_", &levelStr)) {
            out->h264Profile = STD_VIDEO_H264_PROFILE_IDC_HIGH;
        } else if (match_prefix(value, "H264_ConstrainedHigh_", &levelStr)) {
            out->h264Profile = STD_VIDEO_H264_PROFILE_IDC_HIGH;
            out->h264Constrained = true;
        } else {
            return false;
        }
        if (strcmp(levelStr, "AutoLevel") == 0) {
            out->autoLevel = true;
            return true;
        }
        static const struct { const char *name; StdVideoH264LevelIdc idc; } levels[] = {
            {"1_0", STD_VIDEO_H264_LEVEL_IDC_1_0}, {"1_1", STD_VIDEO_H264_LEVEL_IDC_1_1},
            {"1_2", STD_VIDEO_H264_LEVEL_IDC_1_2}, {"1_3", STD_VIDEO_H264_LEVEL_IDC_1_3},
            {"2_0", STD_VIDEO_H264_LEVEL_IDC_2_0}, {"2_1", STD_VIDEO_H264_LEVEL_IDC_2_1},
            {"2_2", STD_VIDEO_H264_LEVEL_IDC_2_2}, {"3_0", STD_VIDEO_H264_LEVEL_IDC_3_0},
            {"3_1", STD_VIDEO_H264_LEVEL_IDC_3_1}, {"3_2", STD_VIDEO_H264_LEVEL_IDC_3_2},
            {"4_0", STD_VIDEO_H264_LEVEL_IDC_4_0}, {"4_1", STD_VIDEO_H264_LEVEL_IDC_4_1},
            {"4_2", STD_VIDEO_H264_LEVEL_IDC_4_2}, {"5_0", STD_VIDEO_H264_LEVEL_IDC_5_0},
            {"5_1", STD_VIDEO_H264_LEVEL_IDC_5_1}, {"5_2", STD_VIDEO_H264_LEVEL_IDC_5_2},
            {"6_0", STD_VIDEO_H264_LEVEL_IDC_6_0}, {"6_1", STD_VIDEO_H264_LEVEL_IDC_6_1},
            {"6_2", STD_VIDEO_H264_LEVEL_IDC_6_2},
        };
        for (size_t i = 0; i < sizeof(levels) / sizeof(levels[0]); ++i) {
            if (strcmp(levelStr, levels[i].name) == 0) {
                out->h264Level = levels[i].idc;
                return true;
            }
        }
        return false;
    }
    if (fourcc == 'hvc1') {
        if (match_prefix(value, "HEVC_Main44410_", &levelStr)) {
            if (bitDepth != 10) return false;
            out->h265Profile = STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS;
            out->chroma = VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR;
        } else if (match_prefix(value, "HEVC_Main444_", &levelStr)) {
            if (bitDepth != 8) return false;
            out->h265Profile = STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS;
            out->chroma = VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR;
        } else if (match_prefix(value, "HEVC_Main_", &levelStr)) {
            if (bitDepth != 8) return false;
            out->h265Profile = STD_VIDEO_H265_PROFILE_IDC_MAIN;
        } else if (match_prefix(value, "HEVC_Main10_", &levelStr)) {
            if (bitDepth != 10) return false;
            out->h265Profile = STD_VIDEO_H265_PROFILE_IDC_MAIN_10;
        } else {
            return false;
        }
        if (strcmp(levelStr, "AutoLevel") == 0) {
            out->autoLevel = true;
            return true;
        }
        static const struct { const char *name; StdVideoH265LevelIdc idc; } levels[] = {
            {"1_0", STD_VIDEO_H265_LEVEL_IDC_1_0}, {"2_0", STD_VIDEO_H265_LEVEL_IDC_2_0},
            {"2_1", STD_VIDEO_H265_LEVEL_IDC_2_1}, {"3_0", STD_VIDEO_H265_LEVEL_IDC_3_0},
            {"3_1", STD_VIDEO_H265_LEVEL_IDC_3_1}, {"4_0", STD_VIDEO_H265_LEVEL_IDC_4_0},
            {"4_1", STD_VIDEO_H265_LEVEL_IDC_4_1}, {"5_0", STD_VIDEO_H265_LEVEL_IDC_5_0},
            {"5_1", STD_VIDEO_H265_LEVEL_IDC_5_1}, {"5_2", STD_VIDEO_H265_LEVEL_IDC_5_2},
            {"6_0", STD_VIDEO_H265_LEVEL_IDC_6_0}, {"6_1", STD_VIDEO_H265_LEVEL_IDC_6_1},
            {"6_2", STD_VIDEO_H265_LEVEL_IDC_6_2},
        };
        for (size_t i = 0; i < sizeof(levels) / sizeof(levels[0]); ++i) {
            const char *suffix = NULL;
            if (match_prefix(levelStr, levels[i].name, &suffix) &&
                (*suffix == '\0' || strcmp(suffix, "_MainTier") == 0)) {
                out->h265Level = levels[i].idc;
                return true;
            }
        }
        return false;
    }
    if (fourcc == 'av01') {
        if (bitDepth != 8 && bitDepth != 10) return false;
        if (match_prefix(value, "AV1_Main_", &levelStr)) {
            out->av1Profile = STD_VIDEO_AV1_PROFILE_MAIN;
        } else if (match_prefix(value, "AV1_Main8_", &levelStr)) {
            if (bitDepth != 8) return false;
            out->av1Profile = STD_VIDEO_AV1_PROFILE_MAIN;
        } else if (match_prefix(value, "AV1_Main10_", &levelStr)) {
            if (bitDepth != 10) return false;
            out->av1Profile = STD_VIDEO_AV1_PROFILE_MAIN;
        } else if (match_prefix(value, "AV1_High_", &levelStr)) {
            out->av1Profile = STD_VIDEO_AV1_PROFILE_HIGH;
            out->chroma = VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR;
        } else {
            return false;
        }
        if (strcmp(levelStr, "AutoLevel") == 0) {
            out->autoLevel = true;
            return true;
        }
        static const struct { const char *name; StdVideoAV1Level idc; } levels[] = {
            {"2_0", STD_VIDEO_AV1_LEVEL_2_0}, {"2_1", STD_VIDEO_AV1_LEVEL_2_1},
            {"2_2", STD_VIDEO_AV1_LEVEL_2_2}, {"2_3", STD_VIDEO_AV1_LEVEL_2_3},
            {"3_0", STD_VIDEO_AV1_LEVEL_3_0}, {"3_1", STD_VIDEO_AV1_LEVEL_3_1},
            {"3_2", STD_VIDEO_AV1_LEVEL_3_2}, {"3_3", STD_VIDEO_AV1_LEVEL_3_3},
            {"4_0", STD_VIDEO_AV1_LEVEL_4_0}, {"4_1", STD_VIDEO_AV1_LEVEL_4_1},
            {"4_2", STD_VIDEO_AV1_LEVEL_4_2}, {"4_3", STD_VIDEO_AV1_LEVEL_4_3},
            {"5_0", STD_VIDEO_AV1_LEVEL_5_0}, {"5_1", STD_VIDEO_AV1_LEVEL_5_1},
            {"5_2", STD_VIDEO_AV1_LEVEL_5_2}, {"5_3", STD_VIDEO_AV1_LEVEL_5_3},
            {"6_0", STD_VIDEO_AV1_LEVEL_6_0}, {"6_1", STD_VIDEO_AV1_LEVEL_6_1},
            {"6_2", STD_VIDEO_AV1_LEVEL_6_2}, {"6_3", STD_VIDEO_AV1_LEVEL_6_3},
            {"7_0", STD_VIDEO_AV1_LEVEL_7_0}, {"7_1", STD_VIDEO_AV1_LEVEL_7_1},
            {"7_2", STD_VIDEO_AV1_LEVEL_7_2}, {"7_3", STD_VIDEO_AV1_LEVEL_7_3},
        };
        for (size_t i = 0; i < sizeof(levels) / sizeof(levels[0]); ++i) {
            if (strcmp(levelStr, levels[i].name) == 0) {
                out->av1Level = levels[i].idc;
                return true;
            }
        }
        return false;
    }
    return false;
}

uint64_t garnet_vt_max_pixels_per_second(VkExtent2D maxCodedExtent, uint32_t fourcc, bool isEncode) {
    if (!maxCodedExtent.width || !maxCodedExtent.height) return 0ull;
    if (isEncode) {
        if (fourcc != 'avc1' && fourcc != 'hvc1' && fourcc != 'av01') return 0ull;
    } else {
        if (fourcc != 'avc1' && fourcc != 'hvc1' && fourcc != 'av01' && fourcc != 'vp09') return 0ull;
    }
    const uint64_t framePixels = (uint64_t)maxCodedExtent.width * (uint64_t)maxCodedExtent.height;
    /* Up to 4K max coded extent rates at 60 fps; 8K-class extents rate at 30 fps. */
    const uint64_t refFps = (framePixels <= (4096ull * 2304ull)) ? 60ull : 30ull;
    if (framePixels > UINT64_MAX / refFps) return UINT64_MAX;
    return framePixels * refFps;
}

VkResult garnet_vt_query_video_capabilities(const struct garnet_video_device *device,
                                            const VkVideoProfileInfoKHR *profile,
                                            VkVideoCapabilitiesKHR *capsOut) {
    if (!device || !device->instance || !device->physicalDevice || !device->getInstanceProcAddr ||
        !profile || !capsOut) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR query =
        (PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR)device->getInstanceProcAddr(
            device->instance, "vkGetPhysicalDeviceVideoCapabilitiesKHR");
    if (!query) return VK_ERROR_FEATURE_NOT_PRESENT;

    VkVideoDecodeH264CapabilitiesKHR decH264 = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR,
    };
    VkVideoDecodeH265CapabilitiesKHR decH265 = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR,
    };
    VkVideoDecodeAV1CapabilitiesKHR decAv1 = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR,
    };
    VkVideoDecodeVP9CapabilitiesKHR decVp9 = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR,
    };
    VkVideoEncodeH264CapabilitiesKHR encH264 = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR,
    };
    VkVideoEncodeH265CapabilitiesKHR encH265 = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR,
    };
    VkVideoEncodeAV1CapabilitiesKHR encAv1 = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR,
    };
    VkVideoDecodeCapabilitiesKHR decCaps = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR,
    };
    VkVideoEncodeCapabilitiesKHR encCaps = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR,
    };
    VkVideoCapabilitiesKHR caps = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR,
    };

    switch (profile->videoCodecOperation) {
    case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
        decCaps.pNext = &decH264;
        caps.pNext = &decCaps;
        break;
    case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
        decCaps.pNext = &decH265;
        caps.pNext = &decCaps;
        break;
    case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
        decCaps.pNext = &decAv1;
        caps.pNext = &decCaps;
        break;
    case VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR:
        decCaps.pNext = &decVp9;
        caps.pNext = &decCaps;
        break;
    case VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR:
        encCaps.pNext = &encH264;
        caps.pNext = &encCaps;
        break;
    case VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR:
        encCaps.pNext = &encH265;
        caps.pNext = &encCaps;
        break;
    case VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR:
        encCaps.pNext = &encAv1;
        caps.pNext = &encCaps;
        break;
    default:
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    }

    const VkResult res = query(device->physicalDevice, profile, &caps);
    if (res != VK_SUCCESS) return res;
    caps.pNext = NULL;
    *capsOut = caps;
    return VK_SUCCESS;
}

bool garnet_vt_probe_encode_444_support(const struct garnet_video_device *device, uint32_t fourcc,
                                        uint32_t bitDepth) {
    const StdVideoH264ProfileIdc avcProfile = (fourcc == 'avc1')
        ? STD_VIDEO_H264_PROFILE_IDC_HIGH_444_PREDICTIVE
        : STD_VIDEO_H264_PROFILE_IDC_INVALID;
    struct garnet_vt_profile profile;
    if (garnet_vt_init_profile(&profile, fourcc, VK_QUEUE_VIDEO_ENCODE_BIT_KHR,
                               VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR, bitDepth,
                               avcProfile, false) != VK_SUCCESS) {
        return false;
    }
    VkVideoCapabilitiesKHR caps = {0};
    if (garnet_vt_query_video_capabilities(device, &profile.info, &caps) != VK_SUCCESS)
        return false;
    return caps.maxCodedExtent.width > 0u && caps.maxCodedExtent.height > 0u;
}

int32_t garnet_vt_quality_to_qp(double quality, int32_t minQp, int32_t maxQp) {
    if (!(quality >= 0.0 && quality <= 1.0) || minQp < 0 || minQp > maxQp) return -1;
    const double scaled = (double)maxQp - quality * (double)(maxQp - minQp);
    int32_t qp = (int32_t)(scaled + 0.5);
    if (qp < minQp) qp = minQp;
    if (qp > maxQp) qp = maxQp;
    return qp;
}

bool garnet_vt_encode_should_keyframe(bool forceKey, bool hasPriorKey, uint32_t framesSinceKey,
                                      double elapsedSec, uint32_t maxKeyInterval, double maxKeyDurationSec) {
    if (forceKey || !hasPriorKey) return true;
    if (maxKeyInterval && framesSinceKey >= maxKeyInterval) return true;
    if (maxKeyDurationSec > 0.0 && elapsedSec >= maxKeyDurationSec) return true;
    return false;
}

bool garnet_vt_double_to_exact_int64(double value, int64_t *out) {
    if (!out || !isfinite(value) || value < -0x1p63 || value >= 0x1p63 || trunc(value) != value)
        return false;
    *out = (int64_t)value;
    return true;
}

bool garnet_vt_fps_to_duration(double fps, int64_t *valueOut, int32_t *timescaleOut) {
    if (!valueOut || !timescaleOut || !isfinite(fps) || fps < 0.001 || fps > 1000.0)
        return false;
    const int32_t rounded = (int32_t)(fps + 0.5);
    if (fabs(fps - (double)rounded) < 1e-6 && rounded > 0) {
        *valueOut = 1;
        *timescaleOut = rounded;
    } else {
        *valueOut = 1000;
        *timescaleOut = (int32_t)(fps * 1000.0 + 0.5);
    }
    return *timescaleOut > 0;
}

static uint64_t gcd_u64(uint64_t a, uint64_t b) {
    while (b) {
        const uint64_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

bool garnet_vt_frame_rate_from_duration(int64_t value, int32_t timescale, uint32_t *numOut, uint32_t *denOut) {
    if (!numOut || !denOut || value <= 0 || timescale <= 0) return false;
    uint64_t num = (uint64_t)timescale;
    uint64_t den = (uint64_t)value;
    const uint64_t g = gcd_u64(num, den);
    num /= g;
    den /= g;
    if (den > UINT32_MAX) {
        const uint64_t scale = (den - 1u) / UINT32_MAX + 1u;
        num /= scale;
        den /= scale;
        if (!num || !den) return false;
    }
    if (num > UINT32_MAX || den > UINT32_MAX) return false;
    *numOut = (uint32_t)num;
    *denOut = (uint32_t)den;
    return true;
}

bool garnet_vt_select_rgb_model(VkVideoEncodeRgbModelConversionFlagsVALVE supportedModels,
                                uint8_t *matrixCoefficients,
                                VkVideoEncodeRgbModelConversionFlagBitsVALVE *modelOut) {
    if (!modelOut) return false;
    const uint8_t matrix = matrixCoefficients ? *matrixCoefficients : 2u;
    VkVideoEncodeRgbModelConversionFlagBitsVALVE desired = VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_709_BIT_VALVE;
    if (matrix == 5u || matrix == 6u)
        desired = VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_601_BIT_VALVE;
    else if (matrix == 9u || matrix == 10u)
        desired = VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_2020_BIT_VALVE;
    if (supportedModels & desired) {
        *modelOut = desired;
        return true;
    }
    if (supportedModels & VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_709_BIT_VALVE) {
        *modelOut = VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_709_BIT_VALVE;
        if (matrixCoefficients && *matrixCoefficients != 2u) *matrixCoefficients = 1u;
        return true;
    }
    return false;
}

bool garnet_vt_encode_extent_supported(uint32_t fourcc, VkExtent2D extent,
                                       VkExtent2D minCoded, VkExtent2D maxCoded) {
    if (!extent.width || !extent.height || ((extent.width | extent.height) & 1u)) return false;
    if (extent.width < minCoded.width || extent.height < minCoded.height ||
        extent.width > maxCoded.width || extent.height > maxCoded.height)
        return false;
    if (fourcc == 'avc1') return extent.width <= 4096u && extent.height <= 4096u;
    if (fourcc == 'hvc1' || fourcc == 'av01')
        return extent.width >= 64u && extent.height >= 64u &&
               extent.width <= 8192u && extent.height <= 4352u;
    return false;
}

bool garnet_vt_encode_coded_extent(uint32_t fourcc, VkExtent2D displayExtent,
                                   VkExtent2D minCoded, VkExtent2D maxCoded,
                                   VkExtent2D *codedOut) {
    if (!codedOut || !displayExtent.width || !displayExtent.height ||
        ((displayExtent.width | displayExtent.height) & 1u))
        return false;
    const uint32_t minDisplay = fourcc == 'avc1' ? 16u : 64u;
    if (displayExtent.width < minDisplay || displayExtent.height < minDisplay) return false;
    VkExtent2D coded = {
        .width = displayExtent.width < minCoded.width ? minCoded.width : displayExtent.width,
        .height = displayExtent.height < minCoded.height ? minCoded.height : displayExtent.height,
    };
    if (coded.width & 1u) {
        if (coded.width == UINT32_MAX) return false;
        ++coded.width;
    }
    if (coded.height & 1u) {
        if (coded.height == UINT32_MAX) return false;
        ++coded.height;
    }
    if (!garnet_vt_encode_extent_supported(fourcc, coded, minCoded, maxCoded)) return false;
    *codedOut = coded;
    return true;
}

VkResult garnet_vt_init_rate_control(struct garnet_vt_rate_control *control, const struct garnet_vt_rate_request *request,
                                    const VkVideoEncodeCapabilitiesKHR *capabilities) {
    *control = (struct garnet_vt_rate_control){0};
    const uint64_t average = request->averageBitrate;
    if (request->constantBitrate && !average) return VK_ERROR_FEATURE_NOT_PRESENT;
    uint64_t peak = 0;
    if (request->constantBitrate) {
        peak = average;
    } else if (request->maximumBitrate) {
        peak = request->maximumBitrate;
    } else if (average) {
        /* VideoToolbox AverageBitRate without ConstantBitRate/DataRateLimits is a soft VBR target;
         * give VBR 1.5x peak headroom when supported so VCN 5.0 does not stuff frames with CBR filler NALs. */
        if ((capabilities->rateControlModes & VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR) &&
            average < capabilities->maxBitrate) {
            const uint64_t headroom = average / 2u;
            const uint64_t vbrPeak = (UINT64_MAX - average < headroom) ? capabilities->maxBitrate : average + headroom;
            peak = vbrPeak <= capabilities->maxBitrate ? vbrPeak : capabilities->maxBitrate;
            if (peak <= average) peak = average + 1u;
        } else {
            peak = average;
        }
    }
    const uint32_t fpsNumerator = request->frameRate.numerator, fpsDenominator = request->frameRate.denominator;
    if (peak && (!average || !fpsNumerator || !fpsDenominator || average > peak || peak > capabilities->maxBitrate ||
                 !capabilities->maxRateControlLayers)) return VK_ERROR_FEATURE_NOT_PRESENT;

    VkVideoEncodeRateControlModeFlagBitsKHR mode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
    if (peak) mode = peak == average ? VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR :
                                      VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR;
    if (!(capabilities->rateControlModes & mode)) return VK_ERROR_FEATURE_NOT_PRESENT;

    uint64_t bufferMs = 0;
    if (peak) {
        bufferMs = request->peakWindowMs ? request->peakWindowMs : 1000;
        if (request->lowLatency || request->realTime) {
            const uint64_t frameMs = (1000ull * fpsDenominator + fpsNumerator - 1) / fpsNumerator;
            if (!request->peakWindowMs || frameMs < bufferMs) bufferMs = frameMs;
        }
        /* Keep VBV buffer bit budget within VCN 5.0's 32-bit firmware field. */
        const uint64_t maxBufferMs = ((uint64_t)UINT32_MAX * 1000ull) / average;
        if (!maxBufferMs) return VK_ERROR_FEATURE_NOT_PRESENT;
        if (bufferMs > maxBufferMs) bufferMs = maxBufferMs;
        if (bufferMs > UINT32_MAX) bufferMs = UINT32_MAX;
        if (bufferMs > 1 && ((double)bufferMs / 1000.0) * (double)average > (double)UINT32_MAX)
            --bufferMs;
        control->layer = (VkVideoEncodeRateControlLayerInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_LAYER_INFO_KHR,
            .averageBitrate = average, .maxBitrate = peak, .frameRateNumerator = fpsNumerator,
            .frameRateDenominator = fpsDenominator };
    }
    control->info = (VkVideoEncodeRateControlInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR,
        .rateControlMode = mode, .layerCount = peak != 0, .pLayers = peak ? &control->layer : NULL,
        .virtualBufferSizeInMs = (uint32_t)bufferMs, .initialVirtualBufferSizeInMs = (uint32_t)bufferMs };
    return VK_SUCCESS;
}

void garnet_vt_destroy_session(const struct garnet_video_device *device, struct garnet_vt_session *session) {
    if (!session->handle) return;
    if (session->parameters) DeviceProc(vkDestroyVideoSessionParametersKHR)(device->device, session->parameters, NULL);
    DeviceProc(vkDestroyVideoSessionKHR)(device->device, session->handle, NULL);
    PFN_vkFreeMemory freeMemory = DeviceProc(vkFreeMemory);
    for (uint32_t index = 0; index < session->bindingCount; ++index)
        freeMemory(device->device, session->bindings[index].memory, NULL);
    free(session->bindings);
    *session = (struct garnet_vt_session){0};
}

VkResult garnet_vt_replace_session_parameters(const struct garnet_video_device *device,
                                              struct garnet_vt_session *session, const void *codecParameters) {
    if (!device->device || !device->getDeviceProcAddr || !session->handle) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkCreateVideoSessionParametersKHR create = DeviceProc(vkCreateVideoSessionParametersKHR);
    PFN_vkDestroyVideoSessionParametersKHR destroy = DeviceProc(vkDestroyVideoSessionParametersKHR);
    if (!create || !destroy) return VK_ERROR_FEATURE_NOT_PRESENT;
    const VkVideoSessionParametersCreateInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR, .pNext = codecParameters,
        .videoSession = session->handle,
    };
    VkVideoSessionParametersKHR next = VK_NULL_HANDLE;
    const VkResult result = create(device->device, &info, NULL, &next);
    if (result != VK_SUCCESS) return result;
    if (session->parameters) destroy(device->device, session->parameters, NULL);
    session->parameters = next;
    return VK_SUCCESS;
}

static VkResult check_video_format(const struct garnet_video_device *device, const VkVideoProfileInfoKHR *profile,
                                  VkImageUsageFlagBits usage, VkFormat format) {
    if (format == VK_FORMAT_UNDEFINED) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    PFN_vkGetPhysicalDeviceVideoFormatPropertiesKHR query = (PFN_vkGetPhysicalDeviceVideoFormatPropertiesKHR)
        device->getInstanceProcAddr(device->instance, "vkGetPhysicalDeviceVideoFormatPropertiesKHR");
    if (!query) return VK_ERROR_FEATURE_NOT_PRESENT;
    const VkVideoProfileListInfoKHR profiles = { .sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR,
        .profileCount = 1, .pProfiles = profile };
    const VkPhysicalDeviceVideoFormatInfoKHR info = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR,
        .pNext = &profiles, .imageUsage = usage };
    uint32_t count = 0;
    VkResult result = query(device->physicalDevice, &info, &count, NULL);
    if (result != VK_SUCCESS) return result;
    if (!count) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    VkVideoFormatPropertiesKHR *formats = calloc(count, sizeof(*formats));
    if (!formats) return VK_ERROR_OUT_OF_HOST_MEMORY;
    for (uint32_t index = 0; index < count; ++index)
        formats[index].sType = VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR;
    result = query(device->physicalDevice, &info, &count, formats);
    if (result == VK_SUCCESS) {
        result = VK_ERROR_FORMAT_NOT_SUPPORTED;
        for (uint32_t index = 0; index < count; ++index) {
            if (formats[index].format != format) continue;
            result = VK_SUCCESS;
            break;
        }
    }
    free(formats);
    return result;
}

VkResult garnet_vt_create_session(const struct garnet_video_device *device, const VkVideoSessionCreateInfoKHR *info,
                                 const void *codecParameters, struct garnet_vt_session *session) {
    *session = (struct garnet_vt_session){0};
    if (!device->device || !device->getDeviceProcAddr || !device->getInstanceProcAddr || !info ||
        !info->pVideoProfile || info->queueFamilyIndex != device->videoFamily)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (info->flags & VK_VIDEO_SESSION_CREATE_PROTECTED_CONTENT_BIT_KHR) return VK_ERROR_FEATURE_NOT_PRESENT;
    PFN_vkCreateVideoSessionKHR create = DeviceProc(vkCreateVideoSessionKHR);
    PFN_vkGetVideoSessionMemoryRequirementsKHR requirements = DeviceProc(vkGetVideoSessionMemoryRequirementsKHR);
    PFN_vkBindVideoSessionMemoryKHR bind = DeviceProc(vkBindVideoSessionMemoryKHR);
    PFN_vkAllocateMemory allocate = DeviceProc(vkAllocateMemory);
    if (!create || !requirements || !bind || !allocate || !DeviceProc(vkFreeMemory) || !DeviceProc(vkDestroyVideoSessionKHR))
        return VK_ERROR_FEATURE_NOT_PRESENT;

    VkVideoSessionCreateInfoKHR sessionInfo = *info;
    VkVideoProfileInfoKHR rgbProfile;
    VkVideoEncodeProfileRgbConversionInfoVALVE rgbProfileInfo = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_PROFILE_RGB_CONVERSION_INFO_VALVE, .performEncodeRgbConversion = VK_TRUE,
    };
    VkVideoCapabilitiesKHR videoCapabilities = { .sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR };
    VkVideoDecodeCapabilitiesKHR decodeCapabilities = { .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR };
    VkVideoEncodeCapabilitiesKHR encodeCapabilities = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR };
    VkVideoEncodeRgbConversionCapabilitiesVALVE rgbCapabilities = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_RGB_CONVERSION_CAPABILITIES_VALVE,
    };
    VkVideoEncodeH264CapabilitiesKHR h264 = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR };
    VkVideoEncodeH265CapabilitiesKHR h265 = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR };
    VkVideoEncodeAV1CapabilitiesKHR av1 = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR };
    VkVideoDecodeH264CapabilitiesKHR decodeH264 = { .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR };
    VkVideoDecodeH265CapabilitiesKHR decodeH265 = { .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR };
    VkVideoDecodeAV1CapabilitiesKHR decodeAv1 = { .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR };
    VkVideoDecodeVP9CapabilitiesKHR decodeVp9 = { .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR };
    VkStructureType parametersType = VK_STRUCTURE_TYPE_MAX_ENUM;
    switch (info->pVideoProfile->videoCodecOperation) {
    case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
        decodeCapabilities.pNext = &decodeH264;
        parametersType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR;
        break;
    case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
        decodeCapabilities.pNext = &decodeH265;
        parametersType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR;
        break;
    case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
        decodeCapabilities.pNext = &decodeAv1;
        parametersType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_SESSION_PARAMETERS_CREATE_INFO_KHR;
        break;
    case VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR: decodeCapabilities.pNext = &decodeVp9; break;
    case VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR:
        encodeCapabilities.pNext = &h264;
        parametersType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR;
        break;
    case VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR:
        encodeCapabilities.pNext = &h265;
        parametersType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR;
        break;
    case VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR:
        encodeCapabilities.pNext = &av1;
        parametersType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_SESSION_PARAMETERS_CREATE_INFO_KHR;
        break;
    default: return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    }
    PFN_vkCreateVideoSessionParametersKHR createParameters = NULL;
    if (codecParameters) {
        if (parametersType == VK_STRUCTURE_TYPE_MAX_ENUM || ((const VkBaseInStructure *)codecParameters)->sType != parametersType)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        createParameters = DeviceProc(vkCreateVideoSessionParametersKHR);
        if (!createParameters || !DeviceProc(vkDestroyVideoSessionParametersKHR)) return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    videoCapabilities.pNext = encodeCapabilities.pNext ? (void *)&encodeCapabilities : (void *)&decodeCapabilities;
    const VkVideoEncodeProfileRgbConversionInfoVALVE *rgbProfileRequested = NULL;
    for (const VkBaseInStructure *next = info->pVideoProfile->pNext; next; next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_PROFILE_RGB_CONVERSION_INFO_VALVE) {
            rgbProfileRequested = (const void *)next;
            break;
        }
    }
    const VkVideoEncodeSessionRgbConversionCreateInfoVALVE *conversion = NULL;
    for (const VkBaseInStructure *next = info->pNext; next; next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_RGB_CONVERSION_CREATE_INFO_VALVE) {
            conversion = (const void *)next;
            break;
        }
    }
    if (rgbProfileRequested || conversion) {
        if (!device->encodeRgb || !encodeCapabilities.pNext)
            return VK_ERROR_FEATURE_NOT_PRESENT;
        if (rgbProfileRequested && (bool)rgbProfileRequested->performEncodeRgbConversion != (conversion != NULL))
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    if (conversion) {
        switch (info->pictureFormat) {
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
            break;
        default:
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
        if (!rgbProfileRequested) {
            rgbProfile = *info->pVideoProfile;
            rgbProfileInfo.pNext = rgbProfile.pNext;
            rgbProfile.pNext = &rgbProfileInfo;
            sessionInfo.pVideoProfile = &rgbProfile;
        }
        videoCapabilities.pNext = &rgbCapabilities;
        rgbCapabilities.pNext = &encodeCapabilities;
    }

    PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR query = (PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR)
        device->getInstanceProcAddr(device->instance, "vkGetPhysicalDeviceVideoCapabilitiesKHR");
    if (!query) return VK_ERROR_FEATURE_NOT_PRESENT;
    const VkResult supported = query(device->physicalDevice, sessionInfo.pVideoProfile, &videoCapabilities);
    if (supported != VK_SUCCESS) return supported;
    if (!videoCapabilities.minBitstreamBufferOffsetAlignment || !videoCapabilities.minBitstreamBufferSizeAlignment)
        return VK_ERROR_INITIALIZATION_FAILED;
    const VkExtent2D extent = info->maxCodedExtent;
    if (extent.width < videoCapabilities.minCodedExtent.width || extent.height < videoCapabilities.minCodedExtent.height ||
        extent.width > videoCapabilities.maxCodedExtent.width || extent.height > videoCapabilities.maxCodedExtent.height)
        return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    if ((info->maxDpbSlots == 0) != (info->maxActiveReferencePictures == 0) ||
        info->maxDpbSlots > videoCapabilities.maxDpbSlots || info->maxActiveReferencePictures > info->maxDpbSlots ||
        info->maxActiveReferencePictures > videoCapabilities.maxActiveReferencePictures) return VK_ERROR_FEATURE_NOT_PRESENT;
    sessionInfo.pStdHeaderVersion = &videoCapabilities.stdHeaderVersion;
    if (conversion) {
        const uint32_t requested[] = {conversion->rgbModel, conversion->rgbRange, conversion->xChromaOffset,
                                      conversion->yChromaOffset};
        const uint32_t offered[] = {rgbCapabilities.rgbModels, rgbCapabilities.rgbRanges,
                                    rgbCapabilities.xChromaOffsets, rgbCapabilities.yChromaOffsets};
        for (size_t field = 0; field < sizeof(requested) / sizeof(requested[0]); ++field) {
            const uint32_t bits = requested[field];
            if (!(bits & offered[field]) || (bits & (bits - 1))) return VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
    }
    const bool encode = encodeCapabilities.pNext != NULL;
    VkResult result = check_video_format(device, sessionInfo.pVideoProfile,
        encode ? VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR : VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR, info->pictureFormat);
    if (result != VK_SUCCESS) return result;
    if (info->maxDpbSlots) {
        result = check_video_format(device, sessionInfo.pVideoProfile,
            encode ? VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR : VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR,
            info->referencePictureFormat);
        if (result != VK_SUCCESS) return result;
    }

    VkVideoSessionKHR handle = VK_NULL_HANDLE;
    const VkDevice logical = device->device;
    result = create(logical, &sessionInfo, NULL, &handle);
    if (result != VK_SUCCESS) return result;
    session->handle = handle;
    session->operation = info->pVideoProfile->videoCodecOperation;
    session->pictureFormat = info->pictureFormat;
    session->maxCodedExtent = info->maxCodedExtent;
    session->maxDpbSlots = info->maxDpbSlots;
    session->maxActiveReferencePictures = info->maxActiveReferencePictures;
    session->bitstreamOffsetAlignment = videoCapabilities.minBitstreamBufferOffsetAlignment;
    session->bitstreamSizeAlignment = videoCapabilities.minBitstreamBufferSizeAlignment;

    VkVideoSessionMemoryRequirementsKHR *memory = NULL;
    uint32_t count = 0;
    result = requirements(logical, handle, &count, NULL);
    if (result != VK_SUCCESS) goto done;
    if (!count) goto parameters;
    memory = calloc(count, sizeof(*memory));
    session->bindings = calloc(count, sizeof(*session->bindings));
    if (!memory || !session->bindings) {
        result = VK_ERROR_OUT_OF_HOST_MEMORY;
        goto done;
    }
    for (uint32_t index = 0; index < count; ++index)
        memory[index].sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_MEMORY_REQUIREMENTS_KHR;
    result = requirements(logical, handle, &count, memory);
    if (result != VK_SUCCESS) goto done;
    PFN_vkGetPhysicalDeviceMemoryProperties getTypes = device->getInstanceProcAddr
        ? (PFN_vkGetPhysicalDeviceMemoryProperties)device->getInstanceProcAddr(
              device->instance, "vkGetPhysicalDeviceMemoryProperties")
        : NULL;
    VkPhysicalDeviceMemoryProperties memProps;
    const bool haveProps = getTypes && device->physicalDevice;
    if (haveProps) getTypes(device->physicalDevice, &memProps);
    for (uint32_t index = 0; index < count; ++index) {
        const VkMemoryRequirements *need = &memory[index].memoryRequirements;
        if (!need->memoryTypeBits || !need->size) {
            result = VK_ERROR_INITIALIZATION_FAILED;
            goto done;
        }
        uint32_t ranked[VK_MAX_MEMORY_TYPES];
        uint32_t rankedCount = 0;
        if (haveProps) {
            rankedCount = garnet_vt_rank_session_memory_types(&memProps, need->memoryTypeBits, ranked);
        } else {
            for (uint32_t bit = 0; bit < VK_MAX_MEMORY_TYPES; ++bit) {
                if (need->memoryTypeBits & (1u << bit)) ranked[rankedCount++] = bit;
            }
        }
        if (!rankedCount) {
            result = VK_ERROR_FEATURE_NOT_PRESENT;
            goto done;
        }
        VkBindVideoSessionMemoryInfoKHR *binding = &session->bindings[index];
        *binding = (VkBindVideoSessionMemoryInfoKHR){ .sType = VK_STRUCTURE_TYPE_BIND_VIDEO_SESSION_MEMORY_INFO_KHR,
            .memoryBindIndex = memory[index].memoryBindIndex, .memorySize = need->size };
        result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        for (uint32_t attempt = 0; attempt < rankedCount; ++attempt) {
            const VkMemoryAllocateInfo allocation = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                .allocationSize = need->size,
                .memoryTypeIndex = ranked[attempt],
            };
            result = allocate(logical, &allocation, NULL, &binding->memory);
            if (result == VK_SUCCESS) break;
        }
        if (result != VK_SUCCESS) goto done;
        ++session->bindingCount;
    }
    if (count) {
        result = bind(logical, handle, count, session->bindings);
        if (result != VK_SUCCESS) goto done;
    }

parameters:
    if (createParameters) {
        const VkVideoSessionParametersCreateInfoKHR parametersInfo = {
            .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR, .pNext = codecParameters,
            .videoSession = handle,
        };
        result = createParameters(logical, &parametersInfo, NULL, &session->parameters);
    }

done:
    free(memory);
    if (result != VK_SUCCESS) garnet_vt_destroy_session(device, session);
    return result;
}

static bool has_codec_picture(const VkBaseInStructure *chain, VkVideoCodecOperationFlagBitsKHR operation) {
    for (const VkBaseInStructure *node = chain; node; node = node->pNext) {
        switch (node->sType) {
        case VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR: {
            const VkVideoDecodeH264PictureInfoKHR *info = (const void *)node;
            return operation == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR && info->pStdPictureInfo &&
                   info->sliceCount && info->pSliceOffsets;
        }
        case VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR: {
            const VkVideoDecodeH265PictureInfoKHR *info = (const void *)node;
            return operation == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR && info->pStdPictureInfo &&
                   info->sliceSegmentCount && info->pSliceSegmentOffsets;
        }
        case VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PICTURE_INFO_KHR: {
            const VkVideoDecodeAV1PictureInfoKHR *info = (const void *)node;
            return operation == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR && info->pStdPictureInfo &&
                   info->tileCount && info->pTileOffsets && info->pTileSizes;
        }
        case VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PICTURE_INFO_KHR: {
            const VkVideoDecodeVP9PictureInfoKHR *info = (const void *)node;
            return operation == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR && info->pStdPictureInfo;
        }
        case VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PICTURE_INFO_KHR: {
            const VkVideoEncodeH264PictureInfoKHR *info = (const void *)node;
            return operation == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR && info->pStdPictureInfo &&
                   info->naluSliceEntryCount && info->pNaluSliceEntries;
        }
        case VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PICTURE_INFO_KHR: {
            const VkVideoEncodeH265PictureInfoKHR *info = (const void *)node;
            return operation == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR && info->pStdPictureInfo &&
                   info->naluSliceSegmentEntryCount && info->pNaluSliceSegmentEntries;
        }
        case VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PICTURE_INFO_KHR: {
            const VkVideoEncodeAV1PictureInfoKHR *info = (const void *)node;
            return operation == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR && info->pStdPictureInfo;
        }
        default: break;
        }
    }
    return false;
}

static bool props_have_full_bar_visible_vram(const VkPhysicalDeviceMemoryProperties *props) {
    if (!props) return false;
    const VkMemoryPropertyFlags visVram = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    const uint32_t typeCount = props->memoryTypeCount < VK_MAX_MEMORY_TYPES ? props->memoryTypeCount : VK_MAX_MEMORY_TYPES;
    const uint32_t heapCount = props->memoryHeapCount < VK_MAX_MEMORY_HEAPS ? props->memoryHeapCount : VK_MAX_MEMORY_HEAPS;
    for (uint32_t i = 0; i < typeCount; ++i) {
        const VkMemoryType t = props->memoryTypes[i];
        if ((t.propertyFlags & visVram) == visVram && t.heapIndex < heapCount &&
            props->memoryHeaps[t.heapIndex].size > (1ull << 30)) {
            return true;
        }
    }
    return false;
}

uint32_t garnet_vt_rank_host_memory_types(const VkPhysicalDeviceMemoryProperties *props,
                                          uint32_t memoryTypeBits, bool preferDeviceLocal,
                                          uint32_t outTypes[VK_MAX_MEMORY_TYPES]) {
    if (!props || !outTypes || !memoryTypeBits) return 0;
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const uint32_t typeCount = props->memoryTypeCount < VK_MAX_MEMORY_TYPES ? props->memoryTypeCount : VK_MAX_MEMORY_TYPES;
    const bool useVisVramFirst = preferDeviceLocal && props_have_full_bar_visible_vram(props);
    uint32_t out = 0;
    for (uint32_t tier = 0; tier < 3u; ++tier) {
        for (uint32_t i = 0; i < typeCount; ++i) {
            if (!(memoryTypeBits & (1u << i))) continue;
            const VkMemoryPropertyFlags flags = props->memoryTypes[i].propertyFlags;
            if ((flags & host) != host) continue;
            const bool isDevLocal = (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
            const bool isCached = (flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
            uint32_t matchTier;
            if (useVisVramFirst) {
                matchTier = isDevLocal ? 0u : (!isCached ? 1u : 2u);
            } else {
                matchTier = (!isDevLocal && isCached) ? 0u : (!isDevLocal ? 1u : 2u);
            }
            if (matchTier == tier) outTypes[out++] = i;
        }
    }
    return out;
}

uint32_t garnet_vt_rank_session_memory_types(const VkPhysicalDeviceMemoryProperties *props,
                                             uint32_t memoryTypeBits,
                                             uint32_t outTypes[VK_MAX_MEMORY_TYPES]) {
    if (!props || !outTypes || !memoryTypeBits) return 0;
    const uint32_t typeCount = props->memoryTypeCount < VK_MAX_MEMORY_TYPES ? props->memoryTypeCount : VK_MAX_MEMORY_TYPES;
    const bool fullBar = props_have_full_bar_visible_vram(props);
    uint32_t out = 0;
    for (uint32_t tier = 0; tier < 3u; ++tier) {
        for (uint32_t i = 0; i < typeCount; ++i) {
            if (!(memoryTypeBits & (1u << i))) continue;
            const VkMemoryPropertyFlags flags = props->memoryTypes[i].propertyFlags;
            const bool isDevLocal = (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
            const bool isHostVis = (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
            uint32_t matchTier;
            if (isDevLocal && !isHostVis) matchTier = 0u;
            else if (isDevLocal) matchTier = fullBar ? 1u : 2u;
            else matchTier = fullBar ? 2u : 1u;
            if (matchTier == tier) outTypes[out++] = i;
        }
    }
    return out;
}

void garnet_vt_destroy_bitstream(const struct garnet_video_device *device, struct garnet_vt_bitstream *bitstream) {
    if (bitstream->mapping) DeviceProc(vkUnmapMemory)(device->device, bitstream->memory);
    if (bitstream->buffer) DeviceProc(vkDestroyBuffer)(device->device, bitstream->buffer, NULL);
    if (bitstream->memory) DeviceProc(vkFreeMemory)(device->device, bitstream->memory, NULL);
    *bitstream = (struct garnet_vt_bitstream){0};
}

VkResult garnet_vt_create_bitstream(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                    const VkVideoProfileInfoKHR *profile, size_t bytes, struct garnet_vt_bitstream *bitstream) {
    *bitstream = (struct garnet_vt_bitstream){0};
    const VkDeviceSize alignment = session->bitstreamSizeAlignment;
    if (!session->handle || !profile || profile->videoCodecOperation != session->operation || !bytes ||
        bytes > UINT32_MAX || !alignment || alignment > UINT32_MAX) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const VkDeviceSize size = (((VkDeviceSize)bytes + alignment - 1) / alignment) * alignment;
    if (size > UINT32_MAX) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    PFN_vkCreateBuffer create = DeviceProc(vkCreateBuffer);
    PFN_vkGetBufferMemoryRequirements2 requirements = DeviceProc(vkGetBufferMemoryRequirements2);
    PFN_vkAllocateMemory allocate = DeviceProc(vkAllocateMemory);
    PFN_vkBindBufferMemory bind = DeviceProc(vkBindBufferMemory);
    PFN_vkMapMemory map = DeviceProc(vkMapMemory);
    PFN_vkGetPhysicalDeviceMemoryProperties getTypes = (PFN_vkGetPhysicalDeviceMemoryProperties)
        device->getInstanceProcAddr(device->instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!create || !requirements || !allocate || !bind || !map || !getTypes || !DeviceProc(vkDestroyBuffer) ||
        !DeviceProc(vkUnmapMemory) || !DeviceProc(vkFreeMemory)) return VK_ERROR_FEATURE_NOT_PRESENT;

    const bool encode = is_encode(session->operation);
    const VkVideoProfileListInfoKHR profiles = { .sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR,
        .profileCount = 1, .pProfiles = profile };
    const VkBufferCreateInfo info = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &profiles, .size = size,
        .usage = encode ? VK_BUFFER_USAGE_VIDEO_ENCODE_DST_BIT_KHR : VK_BUFFER_USAGE_VIDEO_DECODE_SRC_BIT_KHR };
    VkResult result = create(device->device, &info, NULL, &bitstream->buffer);
    if (result != VK_SUCCESS) return result;
    const VkBufferMemoryRequirementsInfo2 query = { .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2,
        .buffer = bitstream->buffer };
    VkMemoryDedicatedRequirements dedicated = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS };
    VkMemoryRequirements2 req = { .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, .pNext = &dedicated };
    requirements(device->device, &query, &req);
    VkPhysicalDeviceMemoryProperties types;
    getTypes(device->physicalDevice, &types);
    uint32_t ranked[VK_MAX_MEMORY_TYPES];
    const uint32_t rankedCount = garnet_vt_rank_host_memory_types(
        &types, req.memoryRequirements.memoryTypeBits, !encode, ranked);
    if (!rankedCount || req.memoryRequirements.size < size) {
        result = VK_ERROR_FEATURE_NOT_PRESENT;
    } else {
        const VkMemoryDedicatedAllocateInfo target = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
            .buffer = bitstream->buffer };
        result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        for (uint32_t attempt = 0; attempt < rankedCount; ++attempt) {
            const VkMemoryAllocateInfo allocation = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                .pNext = dedicated.requiresDedicatedAllocation ? &target : NULL,
                .allocationSize = req.memoryRequirements.size, .memoryTypeIndex = ranked[attempt] };
            result = allocate(device->device, &allocation, NULL, &bitstream->memory);
            if (result == VK_SUCCESS) break;
        }
        if (result == VK_SUCCESS) result = bind(device->device, bitstream->buffer, bitstream->memory, 0);
        if (result == VK_SUCCESS) result = map(device->device, bitstream->memory, 0, size, 0, &bitstream->mapping);
    }
    if (result == VK_SUCCESS) bitstream->bytes = size;
    else garnet_vt_destroy_bitstream(device, bitstream);
    return result;
}

VkResult garnet_vt_create_encode_feedback(const struct garnet_video_device *device,
                                          const VkVideoProfileInfoKHR *profile, VkQueryPool *pool) {
    *pool = VK_NULL_HANDLE;
    if (!is_encode(profile->videoCodecOperation)) return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    PFN_vkCreateQueryPool create = DeviceProc(vkCreateQueryPool);
    PFN_vkResetQueryPool reset = DeviceProc(vkResetQueryPool);
    if (!create || !reset) return VK_ERROR_FEATURE_NOT_PRESENT;
    const VkQueryPoolVideoEncodeFeedbackCreateInfoKHR feedback = {
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_VIDEO_ENCODE_FEEDBACK_CREATE_INFO_KHR, .pNext = profile,
        .encodeFeedbackFlags = VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BUFFER_OFFSET_BIT_KHR |
                               VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BYTES_WRITTEN_BIT_KHR,
    };
    const VkQueryPoolCreateInfo info = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .pNext = &feedback,
        .queryType = VK_QUERY_TYPE_VIDEO_ENCODE_FEEDBACK_KHR, .queryCount = 1 };
    const VkResult result = create(device->device, &info, NULL, pool);
    if (result == VK_SUCCESS) reset(device->device, *pool, 0, 1);
    return result;
}

VkResult garnet_vt_read_encode_feedback(const struct garnet_video_device *device, VkQueryPool pool,
                                        const VkVideoEncodeInfoKHR *encode, const struct garnet_vt_bitstream *bitstream,
                                        const uint8_t **payload, size_t *bytes) {
    *payload = NULL;
    *bytes = 0;
    if (!pool || !bitstream->mapping || encode->dstBuffer != bitstream->buffer || bitstream->bytes > SIZE_MAX ||
        encode->dstBufferOffset > bitstream->bytes || encode->dstBufferRange > bitstream->bytes - encode->dstBufferOffset)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    PFN_vkGetQueryPoolResults read = DeviceProc(vkGetQueryPoolResults);
    if (!read) return VK_ERROR_FEATURE_NOT_PRESENT;
    uint32_t values[3] = {0};
    const VkResult result = read(device->device, pool, 0, 1, sizeof(values), values, sizeof(values), VK_QUERY_RESULT_WITH_STATUS_BIT_KHR);
    if (result != VK_SUCCESS) return result;
    if (values[2] == VK_QUERY_RESULT_STATUS_NOT_READY_KHR) return VK_NOT_READY;
    if (values[2] != VK_QUERY_RESULT_STATUS_COMPLETE_KHR) return VK_ERROR_UNKNOWN;
    const VkDeviceSize offset = values[0], length = values[1];
    if (!length || offset > encode->dstBufferRange || length > encode->dstBufferRange - offset)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    *payload = (const uint8_t *)bitstream->mapping + encode->dstBufferOffset + offset;
    *bytes = (size_t)length;
    return VK_SUCCESS;
}

VkResult garnet_vt_record_picture(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                 VkCommandBuffer commands, const VkVideoBeginCodingInfoKHR *begin,
                                 const VkVideoCodingControlInfoKHR *control, const void *picture, VkQueryPool feedback) {
    if (!session->handle || !commands || !begin || !picture) return VK_ERROR_INITIALIZATION_FAILED;
    if (!session->parameters && session->operation != VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    const bool encode = is_encode(session->operation);
    const VkBaseInStructure *frame = picture;
    const VkStructureType pictureType = encode ? VK_STRUCTURE_TYPE_VIDEO_ENCODE_INFO_KHR : VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR;
    if (frame->sType != pictureType) return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (!has_codec_picture(frame->pNext, session->operation)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (encode != (feedback != VK_NULL_HANDLE)) return VK_ERROR_INITIALIZATION_FAILED;

    VkBuffer bitstream;
    VkDeviceSize offset, range;
    if (encode) {
        const VkVideoEncodeInfoKHR *info = picture;
        bitstream = info->dstBuffer;
        offset = info->dstBufferOffset;
        range = info->dstBufferRange;
    } else {
        const VkVideoDecodeInfoKHR *info = picture;
        bitstream = info->srcBuffer;
        offset = info->srcBufferOffset;
        range = info->srcBufferRange;
    }
    if (!bitstream || !range || range == VK_WHOLE_SIZE || range > UINT64_MAX - offset ||
        offset % session->bitstreamOffsetAlignment || range % session->bitstreamSizeAlignment)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    PFN_vkCmdBeginVideoCodingKHR start = DeviceProc(vkCmdBeginVideoCodingKHR);
    PFN_vkCmdEndVideoCodingKHR end = DeviceProc(vkCmdEndVideoCodingKHR);
    PFN_vkCmdControlVideoCodingKHR configure = control ? DeviceProc(vkCmdControlVideoCodingKHR) : NULL;
    PFN_vkCmdEncodeVideoKHR encodeFrame = encode ? DeviceProc(vkCmdEncodeVideoKHR) : NULL;
    PFN_vkCmdDecodeVideoKHR decodeFrame = encode ? NULL : DeviceProc(vkCmdDecodeVideoKHR);
    PFN_vkCmdBeginQuery beginQuery = encode ? DeviceProc(vkCmdBeginQuery) : NULL;
    PFN_vkCmdEndQuery endQuery = encode ? DeviceProc(vkCmdEndQuery) : NULL;
    PFN_vkCmdPipelineBarrier2 barrier = encode ? DeviceProc(vkCmdPipelineBarrier2) : NULL;
    if (!start || !end || (control && !configure) || (encode ? (!encodeFrame || !beginQuery || !endQuery || !barrier) : !decodeFrame))
        return VK_ERROR_FEATURE_NOT_PRESENT;

    VkVideoBeginCodingInfoKHR coding = *begin;
    coding.videoSession = session->handle;
    coding.videoSessionParameters = session->parameters;
    const VkVideoEndCodingInfoKHR finish = { .sType = VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR };
    start(commands, &coding);
    if (configure) configure(commands, control);
    if (encode) {
        beginQuery(commands, feedback, 0, 0);
        encodeFrame(commands, picture);
        endQuery(commands, feedback, 0);
    } else {
        decodeFrame(commands, picture);
    }
    end(commands, &finish);
    if (encode) {
        const VkBufferMemoryBarrier2 hostRead = { .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR, .srcAccessMask = VK_ACCESS_2_VIDEO_ENCODE_WRITE_BIT_KHR,
            .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = bitstream, .offset = offset, .size = range };
        const VkDependencyInfo dependency = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &hostRead };
        barrier(commands, &dependency);
    }
    return VK_SUCCESS;
}
