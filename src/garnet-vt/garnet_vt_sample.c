#include "garnet_vt_sample.h"
#include "garnet_vt_gate.h"
#include "garnet_vt_nal.h"

#include <stdlib.h>
#include <string.h>

static bool read_sample_block(const void *sample, size_t offset, void *output, size_t length) {
    return CMBlockBufferCopyDataBytes((CMBlockBufferRef)sample, offset, length, output) == noErr;
}

VkResult garnet_vt_vp9_format(CMVideoFormatDescriptionRef format, struct garnet_vt_profile *profile,
                              VkExtent2D *extent, bool *fullRange) {
    if (!format || CMFormatDescriptionGetMediaType(format) != kCMMediaType_Video ||
        CMFormatDescriptionGetMediaSubType(format) != kCMVideoCodecType_VP9)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_ProtectedContentOriginalFormat))
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    const CFTypeRef atoms = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    if (!atoms || CFGetTypeID(atoms) != CFDictionaryGetTypeID()) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const CFTypeRef config = CFDictionaryGetValue(atoms, CFSTR("vpcC"));
    if (!config || CFGetTypeID(config) != CFDataGetTypeID()) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const CFIndex size = CFDataGetLength(config);
    const uint8_t *data = CFDataGetBytePtr(config);
    if (size == 12 && data[0] == 1 && !data[1] && !data[2] && !data[3]) data += 4;
    else if (size != 8) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (data[6] || data[7]) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const uint32_t depth = data[2] >> 4;
    const uint32_t chroma = (data[2] >> 1) & 7u;
    if (!((data[0] == 0 && depth == 8) || (data[0] == 2 && depth == 10)) || chroma > 1)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    const CMVideoDimensions dimensions = CMVideoFormatDescriptionGetDimensions(format);
    if (dimensions.width <= 0 || dimensions.height <= 0 || dimensions.width > 8192 || dimensions.height > 4352)
        return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    *extent = (VkExtent2D){ (uint32_t)dimensions.width, (uint32_t)dimensions.height };
    *fullRange = (data[2] & 1u) != 0;
    return garnet_vt_init_profile(profile, 'vp09', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                  VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, depth, STD_VIDEO_H264_PROFILE_IDC_INVALID, false);
}

VkResult garnet_vt_create_av1_decode_session(const struct garnet_video_device *device, CMVideoFormatDescriptionRef format,
                                             struct garnet_vt_av1_parameters *parameters, struct garnet_vt_session *session) {
    *session = (struct garnet_vt_session){0};
    if (!format || CMFormatDescriptionGetMediaType(format) != kCMMediaType_Video ||
        CMFormatDescriptionGetMediaSubType(format) != kCMVideoCodecType_AV1)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_ProtectedContentOriginalFormat))
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    const CFTypeRef atoms = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    if (!atoms || CFGetTypeID(atoms) != CFDictionaryGetTypeID()) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const CFTypeRef config = CFDictionaryGetValue(atoms, CFSTR("av1C"));
    if (!config || CFGetTypeID(config) != CFDataGetTypeID()) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const VkResult result = garnet_vt_av1_config(parameters, CFDataGetBytePtr(config), CFDataGetLength(config));
    return result == VK_SUCCESS ? garnet_vt_av1_decode_session(device, parameters, session) : result;
}

VkResult garnet_vt_parse_h264_format_parameters(CMVideoFormatDescriptionRef format,
                                                struct garnet_vt_h264_parameters *parameters) {
    if (!format || !parameters || CMFormatDescriptionGetMediaType(format) != kCMMediaType_Video ||
        CMFormatDescriptionGetMediaSubType(format) != kCMVideoCodecType_H264)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_ProtectedContentOriginalFormat))
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    size_t parameterCount = 0;
    if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, 0, NULL, NULL, &parameterCount, NULL) ||
        parameterCount < 2)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const uint8_t *spsNals[GARNET_VT_H264_MAX_SPS];
    size_t spsSizes[GARNET_VT_H264_MAX_SPS];
    const uint8_t *ppsNals[GARNET_VT_H264_MAX_PPS];
    size_t ppsSizes[GARNET_VT_H264_MAX_PPS];
    size_t spsCount = 0, ppsCount = 0;
    for (size_t index = 0; index < parameterCount; ++index) {
        const uint8_t *nal = NULL;
        size_t bytes = 0;
        if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, index, &nal, &bytes, NULL, NULL) ||
            !nal || bytes < 2)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        const unsigned type = nal[0] & 31u;
        if (type == 6) continue;
        if (type == 7) {
            if (spsCount == GARNET_VT_H264_MAX_SPS) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            spsNals[spsCount] = nal;
            spsSizes[spsCount++] = bytes;
        } else if (type == 8) {
            if (ppsCount == GARNET_VT_H264_MAX_PPS) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            ppsNals[ppsCount] = nal;
            ppsSizes[ppsCount++] = bytes;
        } else {
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        }
    }
    if (!spsCount || !ppsCount) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    return garnet_vt_h264_parameters_init_many(parameters, spsNals, spsSizes, spsCount,
                                               ppsNals, ppsSizes, ppsCount);
}

VkResult garnet_vt_create_h264_decode_session(const struct garnet_video_device *device, CMVideoFormatDescriptionRef format,
                                              struct garnet_vt_h264_parameters *parameters, struct garnet_vt_session *session) {
    *session = (struct garnet_vt_session){0};
    const VkResult result = garnet_vt_parse_h264_format_parameters(format, parameters);
    return result == VK_SUCCESS ? garnet_vt_h264_decode_session(device, parameters, session) : result;
}

VkResult garnet_vt_parse_h265_format_parameters(CMVideoFormatDescriptionRef format,
                                                struct garnet_vt_h265_parameters *parameters) {
    if (!format || !parameters || CMFormatDescriptionGetMediaType(format) != kCMMediaType_Video ||
        CMFormatDescriptionGetMediaSubType(format) != kCMVideoCodecType_HEVC)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_ProtectedContentOriginalFormat))
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    size_t count = 0;
    if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, 0, NULL, NULL, &count, NULL) || count < 3)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const uint8_t *vpsNals[GARNET_VT_H265_MAX_VPS];
    size_t vpsSizes[GARNET_VT_H265_MAX_VPS];
    const uint8_t *spsNals[GARNET_VT_H265_MAX_SPS];
    size_t spsSizes[GARNET_VT_H265_MAX_SPS];
    const uint8_t *ppsNals[GARNET_VT_H265_MAX_PPS];
    size_t ppsSizes[GARNET_VT_H265_MAX_PPS];
    size_t vpsCount = 0, spsCount = 0, ppsCount = 0;
    for (size_t index = 0; index < count; ++index) {
        const uint8_t *nal = NULL;
        size_t bytes = 0;
        if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, index, &nal, &bytes, NULL, NULL) || !nal || bytes < 2)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        const unsigned type = (nal[0] >> 1) & 0x3f;
        if (type == 39 || type == 40) continue;
        if (type == 32) {
            if (vpsCount == GARNET_VT_H265_MAX_VPS) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            vpsNals[vpsCount] = nal;
            vpsSizes[vpsCount++] = bytes;
        } else if (type == 33) {
            if (spsCount == GARNET_VT_H265_MAX_SPS) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            spsNals[spsCount] = nal;
            spsSizes[spsCount++] = bytes;
        } else if (type == 34) {
            if (ppsCount == GARNET_VT_H265_MAX_PPS) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            ppsNals[ppsCount] = nal;
            ppsSizes[ppsCount++] = bytes;
        } else {
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        }
    }
    if (!vpsCount || !spsCount || !ppsCount) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    return garnet_vt_h265_parameters_init_many(parameters, vpsNals, vpsSizes, vpsCount,
                                               spsNals, spsSizes, spsCount,
                                               ppsNals, ppsSizes, ppsCount);
}

VkResult garnet_vt_create_h265_decode_session(const struct garnet_video_device *device, CMVideoFormatDescriptionRef format,
                                              struct garnet_vt_h265_parameters *parameters, struct garnet_vt_session *session) {
    *session = (struct garnet_vt_session){0};
    const VkResult result = garnet_vt_parse_h265_format_parameters(format, parameters);
    return result == VK_SUCCESS ? garnet_vt_h265_decode_session(device, parameters, session) : result;
}

static VkResult clear_video_sample(CMSampleBufferRef sample, CMFormatDescriptionRef *formatOut, CMBlockBufferRef *dataOut,
                                    size_t *bytesOut) {
    if (!sample || !CMSampleBufferDataIsReady(sample) || CMSampleBufferGetNumSamples(sample) != 1)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample);
    if (!format || CMFormatDescriptionGetMediaType(format) != kCMMediaType_Video)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_ProtectedContentOriginalFormat))
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
    if (attachments && CFArrayGetCount(attachments)) {
        CFDictionaryRef entry = CFArrayGetValueAtIndex(attachments, 0);
        if (CFDictionaryContainsKey(entry, kCMSampleAttachmentKey_CryptorSubsampleAuxiliaryData))
            return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    }
    CMBlockBufferRef data = CMSampleBufferGetDataBuffer(sample);
    const size_t bytes = garnet_vt_sample_length(sample);
    if (!data || !bytes || bytes > UINT32_MAX || CMBlockBufferGetDataLength(data) < bytes)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    *formatOut = format;
    *dataOut = data;
    *bytesOut = bytes;
    return VK_SUCCESS;
}

/* External VT clients (ffmpeg's videotoolbox hwaccel) leave the sample size table empty and
 * describe the bitstream only through the block buffer, so the block length is the fallback. */
size_t garnet_vt_sample_length(CMSampleBufferRef sample) {
    if (!sample) return 0;
    CMBlockBufferRef data = CMSampleBufferGetDataBuffer(sample);
    if (!data) return 0;
    const size_t available = CMBlockBufferGetDataLength(data);
    size_t bytes = CMSampleBufferGetSampleSize(sample, 0);
    if (!bytes || bytes > available) bytes = available;
    return bytes;
}

size_t garnet_vt_sample_bitstream_bytes(CMSampleBufferRef sample, VkDeviceSize alignment) {
    const size_t bytes = garnet_vt_sample_length(sample);
    if (!bytes) return 0;
    CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample);
    int lengthBytes = 4;
    if (format) {
        const FourCharCode codec = CMFormatDescriptionGetMediaSubType(format);
        if (codec == kCMVideoCodecType_H264) {
            if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, 0, NULL, NULL, NULL, &lengthBytes))
                lengthBytes = 0;
        } else if (codec == kCMVideoCodecType_HEVC) {
            if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, 0, NULL, NULL, NULL, &lengthBytes))
                lengthBytes = 0;
        }
    }
    return garnet_vt_h26x_max_packed_bytes(bytes, lengthBytes > 0 ? (uint32_t)lengthBytes : 0u, alignment);
}

bool garnet_vt_h26x_sample_mutates_dpb(CMSampleBufferRef sample) {
    CMFormatDescriptionRef format = NULL;
    CMBlockBufferRef data = NULL;
    size_t sampleBytes = 0;
    if (clear_video_sample(sample, &format, &data, &sampleBytes) != VK_SUCCESS)
        return true;
    const FourCharCode codec = CMFormatDescriptionGetMediaSubType(format);
    int lengthBytes = 0;
    OSStatus status;
    if (codec == kCMVideoCodecType_H264) {
        status = CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, 0, NULL, NULL, NULL, &lengthBytes);
    } else if (codec == kCMVideoCodecType_HEVC) {
        status = CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, 0, NULL, NULL, NULL, &lengthBytes);
    } else {
        return true;
    }
    if (status || lengthBytes <= 0) return true;
    return garnet_vt_nal_sample_mutates_dpb(codec, (uint32_t)lengthBytes, read_sample_block, data, sampleBytes);
}

bool garnet_vt_hevc_sample_is_rasl(CMSampleBufferRef sample) {
    CMFormatDescriptionRef format = NULL;
    CMBlockBufferRef data = NULL;
    size_t sampleBytes = 0;
    int lengthBytes = 0;
    if (clear_video_sample(sample, &format, &data, &sampleBytes) != VK_SUCCESS ||
        CMFormatDescriptionGetMediaSubType(format) != kCMVideoCodecType_HEVC ||
        CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, 0, NULL, NULL, NULL, &lengthBytes) ||
        lengthBytes <= 0)
        return false;
    return garnet_vt_nal_sample_is_rasl((uint32_t)lengthBytes, read_sample_block, data, sampleBytes);
}

VkResult garnet_vt_inspect_h264_sample(const struct garnet_vt_h264_parameters *current,
                                       CMSampleBufferRef sample,
                                       struct garnet_vt_h264_inband_update *out) {
    if (!out) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    out->hasParamSets = false;
    out->hasIdr = false;
    out->changed = false;
    out->activeSpsValid = false;
    out->activeSpsId = 0;
    CMFormatDescriptionRef format = NULL;
    CMBlockBufferRef data = NULL;
    size_t sampleBytes = 0;
    const VkResult clearRes = clear_video_sample(sample, &format, &data, &sampleBytes);
    if (clearRes != VK_SUCCESS) return clearRes;
    if (CMFormatDescriptionGetMediaSubType(format) != kCMVideoCodecType_H264)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    int lengthBytes = 0;
    if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, 0, NULL, NULL, NULL, &lengthBytes) ||
        lengthBytes <= 0)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    return garnet_vt_h264_inspect_inband_sample(current, (uint32_t)lengthBytes, read_sample_block,
                                                data, sampleBytes, out);
}

VkResult garnet_vt_pack_h26x_sample(CMSampleBufferRef sample, uint8_t *bitstream, size_t capacity,
                                    uint32_t *sliceOffsets, uint32_t maxSlices, size_t *bytesWritten,
                                    uint32_t *sliceCount) {
    *bytesWritten = 0;
    *sliceCount = 0;
    CMFormatDescriptionRef format;
    CMBlockBufferRef data;
    size_t sampleBytes;
    const VkResult result = clear_video_sample(sample, &format, &data, &sampleBytes);
    if (result != VK_SUCCESS) return result;
    const FourCharCode codec = CMFormatDescriptionGetMediaSubType(format);
    int lengthBytes = 0;
    OSStatus status;
    switch (codec) {
    case kCMVideoCodecType_H264:
        status = CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, 0, NULL, NULL, NULL, &lengthBytes);
        break;
    case kCMVideoCodecType_HEVC:
        status = CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, 0, NULL, NULL, NULL, &lengthBytes);
        break;
    default:
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    }
    if (status) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    return garnet_vt_pack_nal_sample(codec, (uint32_t)lengthBytes, read_sample_block, data, sampleBytes,
                                     bitstream, capacity, sliceOffsets, maxSlices, bytesWritten, sliceCount);
}

VkResult garnet_vt_copy_av1_sample(CMSampleBufferRef sample, const struct garnet_vt_bitstream *bitstream, size_t *bytesOut) {
    *bytesOut = 0;
    CMFormatDescriptionRef format;
    CMBlockBufferRef data;
    size_t bytes;
    const VkResult result = clear_video_sample(sample, &format, &data, &bytes);
    if (result != VK_SUCCESS) return result;
    if (CMFormatDescriptionGetMediaSubType(format) != kCMVideoCodecType_AV1 || !bitstream->mapping || bytes > bitstream->bytes ||
        !read_sample_block(data, 0, bitstream->mapping, bytes)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    *bytesOut = bytes;
    return VK_SUCCESS;
}

VkResult garnet_vt_record_h265_sample(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                     const struct garnet_vt_h265_parameters *parameters, VkCommandBuffer commands,
                                     const struct garnet_vt_bitstream *bitstream, CMSampleBufferRef sample,
                                     uint32_t *offsets, uint32_t maxSlices, const VkVideoPictureResourceInfoKHR *destination,
                                     const VkVideoPictureResourceInfoKHR *slots, const struct garnet_vt_h265_dpb *state,
                                     struct garnet_vt_h265_dpb *pending) {
    size_t bytes;
    uint32_t slices;
    const VkResult result = garnet_vt_pack_h26x_sample(sample, bitstream->mapping, bitstream->bytes,
                                                      offsets, maxSlices, &bytes, &slices);
    return result == VK_SUCCESS ? garnet_vt_record_h265(device, session, parameters, commands, bitstream,
                                                       bytes, offsets, slices, destination, slots, state, pending) : result;
}

VkResult garnet_vt_create_h26x_encode_format(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                             uint32_t vpsId, uint32_t spsId, uint32_t ppsId, CMVideoFormatDescriptionRef *format) {
    *format = NULL;
    const bool hevc = session->operation == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
    if (!hevc && session->operation != VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (!device->device || !device->getDeviceProcAddr || !session->parameters) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetEncodedVideoSessionParametersKHR getParameters = (PFN_vkGetEncodedVideoSessionParametersKHR)
        device->getDeviceProcAddr(device->device, "vkGetEncodedVideoSessionParametersKHR");
    if (!getParameters) return VK_ERROR_EXTENSION_NOT_PRESENT;

    VkVideoEncodeH264SessionParametersGetInfoKHR h264 = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_GET_INFO_KHR, .stdSPSId = spsId, .stdPPSId = ppsId,
    };
    VkVideoEncodeH265SessionParametersGetInfoKHR h265 = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_GET_INFO_KHR, .stdVPSId = vpsId,
        .stdSPSId = spsId, .stdPPSId = ppsId,
    };
    const VkVideoEncodeSessionParametersGetInfoKHR info = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_PARAMETERS_GET_INFO_KHR,
        .pNext = hevc ? (const void *)&h265 : &h264, .videoSessionParameters = session->parameters };
    VkVideoEncodeSessionParametersFeedbackInfoKHR feedback = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_PARAMETERS_FEEDBACK_INFO_KHR };
    uint8_t *storage[3] = {0};
    const uint8_t *nals[3];
    size_t lengths[3];
    const size_t count = hevc ? 3 : 2;
    VkResult result;
    for (size_t index = 0; index < count; ++index) {
        h264.writeStdSPS = index == 0;
        h264.writeStdPPS = index == 1;
        h265.writeStdVPS = index == 0;
        h265.writeStdSPS = index == 1;
        h265.writeStdPPS = index == 2;
        size_t bytes = 0;
        result = getParameters(device->device, &info, &feedback, &bytes, NULL);
        if (result != VK_SUCCESS) goto done;
        if (bytes < 5 || bytes > UINT16_MAX + 4u) goto invalid;
        storage[index] = malloc(bytes);
        if (!storage[index]) {
            result = VK_ERROR_OUT_OF_HOST_MEMORY;
            goto done;
        }
        const size_t capacity = bytes;
        result = getParameters(device->device, &info, &feedback, &bytes, storage[index]);
        if (result != VK_SUCCESS) goto done;
        if (bytes < 5 || bytes > capacity) goto invalid;

        const uint8_t *data = storage[index];
        const size_t prefix = data[2] ? 3 : 4;
        const size_t header = hevc ? 2 : 1;
        if (data[0] || data[1] || data[prefix - 1] != 1 || bytes <= prefix + header) goto invalid;
        const uint8_t *nal = data + prefix;
        while (data[bytes - 1] == 0 && bytes > prefix + header) --bytes;
        const size_t length = bytes - prefix;
        if (length <= header || length > UINT16_MAX || (nal[0] & 0x80u)) goto invalid;
        if (hevc ? (nal[0] != (32u + index) << 1 || nal[1] != 1) : ((nal[0] & 31u) != 7u + index)) goto invalid;
        for (size_t offset = header; offset + 2 < length; ++offset) {
            if (!nal[offset] && !nal[offset + 1] && nal[offset + 2] <= 2) goto invalid;
        }
        nals[index] = nal;
        lengths[index] = length;
    }
    if (hevc ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, count, nals, lengths, 4, NULL, format) :
               CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, count, nals, lengths, 4, format)) goto invalid;
    result = VK_SUCCESS;
    goto done;

invalid:
    result = VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
done:
    for (size_t index = 0; index < count; ++index) free(storage[index]);
    return result;
}

VkResult garnet_vt_create_av1_encode_format(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                            VkExtent2D extent, uint32_t depth, uint8_t level, CMVideoFormatDescriptionRef *format) {
    *format = NULL;
    if (session->operation != VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR || !session->parameters || (depth != 8 && depth != 10) ||
        level > STD_VIDEO_AV1_LEVEL_7_3 || !extent.width || !extent.height || extent.width > INT32_MAX || extent.height > INT32_MAX)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    PFN_vkGetEncodedVideoSessionParametersKHR get = (PFN_vkGetEncodedVideoSessionParametersKHR)
        device->getDeviceProcAddr(device->device, "vkGetEncodedVideoSessionParametersKHR");
    if (!get) return VK_ERROR_EXTENSION_NOT_PRESENT;
    const VkVideoEncodeSessionParametersGetInfoKHR request = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_PARAMETERS_GET_INFO_KHR,
        .videoSessionParameters = session->parameters };
    size_t bytes = 0;
    VkResult result = get(device->device, &request, NULL, &bytes, NULL);
    if (result != VK_SUCCESS) return result;
    uint8_t configuration[260] = { 0x81, level, depth == 10 ? 0x4c : 0x0c, 0 };
    if (!bytes || bytes > sizeof(configuration) - 4) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const size_t capacity = bytes;
    result = get(device->device, &request, NULL, &bytes, configuration + 4);
    if (result != VK_SUCCESS) return result;
    struct garnet_vt_av1_parameters parsed;
    if (bytes > capacity || garnet_vt_av1_config(&parsed, configuration, bytes + 4) != VK_SUCCESS ||
        parsed.sequence.max_frame_width_minus_1 + 1u < extent.width || parsed.sequence.max_frame_height_minus_1 + 1u < extent.height)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    CFDataRef config = CFDataCreate(NULL, configuration, bytes + 4);
    const void *atomKeys[] = { CFSTR("av1C") }, *atomValues[] = { config };
    CFDictionaryRef atoms = config ? CFDictionaryCreate(NULL, atomKeys, atomValues, 1, &kCFTypeDictionaryKeyCallBacks,
        &kCFTypeDictionaryValueCallBacks) : NULL;
    const void *keys[] = { kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms }, *values[] = { atoms };
    CFDictionaryRef extensions = atoms ? CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
        &kCFTypeDictionaryValueCallBacks) : NULL;
    result = extensions ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
    if (extensions && CMVideoFormatDescriptionCreate(NULL, kCMVideoCodecType_AV1, extent.width, extent.height, extensions, format))
        result = VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (extensions) CFRelease(extensions);
    if (atoms) CFRelease(atoms);
    if (config) CFRelease(config);
    return result;
}

VkResult garnet_vt_create_encoded_sample(CMVideoFormatDescriptionRef format, const uint8_t *bitstream, size_t bytes,
                                         const CMSampleTimingInfo *timing, bool sync, bool isReference,
                                         bool earlierDisplayAllowed, CMSampleBufferRef *sample) {
    *sample = NULL;
    if (!format || CMFormatDescriptionGetMediaType(format) != kCMMediaType_Video || !bitstream || !bytes ||
        bytes > UINT32_MAX || !timing) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const FourCharCode codec = CMFormatDescriptionGetMediaSubType(format);
    const bool nals = codec == kCMVideoCodecType_H264 || codec == kCMVideoCodecType_HEVC;
    size_t sampleBytes = bytes;
    if (nals) {
        int lengthBytes = 0;
        const OSStatus status = codec == kCMVideoCodecType_H264 ?
            CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, 0, NULL, NULL, NULL, &lengthBytes) :
            CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, 0, NULL, NULL, NULL, &lengthBytes);
        if (status || lengthBytes != 4) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        const VkResult result = garnet_vt_pack_encoded_nals(codec, bitstream, bytes, NULL, 0, &sampleBytes);
        if (result != VK_SUCCESS) return result;
    } else if (codec != kCMVideoCodecType_AV1) {
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    }

    CMBlockBufferRef data = NULL;
    if (CMBlockBufferCreateWithMemoryBlock(NULL, NULL, sampleBytes, NULL, NULL, 0, sampleBytes,
                                           kCMBlockBufferAssureMemoryNowFlag, &data)) return VK_ERROR_OUT_OF_HOST_MEMORY;
    char *payload = NULL;
    size_t contiguous = 0;
    VkResult result = VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (!CMBlockBufferGetDataPointer(data, 0, &contiguous, NULL, &payload) && contiguous >= sampleBytes) {
        if (nals) result = garnet_vt_pack_encoded_nals(codec, bitstream, bytes, (uint8_t *)payload, sampleBytes, &sampleBytes);
        else {
            memcpy(payload, bitstream, bytes);
            result = VK_SUCCESS;
        }
        if (result == VK_SUCCESS && CMSampleBufferCreateReady(NULL, data, format, 1, 1, timing, 1, &sampleBytes, sample))
            result = VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    }
    CFRelease(data);
    if (result == VK_SUCCESS) {
        CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(*sample, true);
        if (!attachments || CFArrayGetCount(attachments) < 1) {
            CFRelease(*sample);
            *sample = NULL;
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        const struct garnet_vt_sample_attachments att =
            garnet_vt_encoded_sample_attachments(sync, isReference, earlierDisplayAllowed);
        CFMutableDictionaryRef entry = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
        if (att.setNotSync)
            CFDictionarySetValue(entry, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
        CFDictionarySetValue(entry, kCMSampleAttachmentKey_DependsOnOthers,
                             att.dependsOnOthers ? kCFBooleanTrue : kCFBooleanFalse);
        if (att.setIsDependedOnByOthers)
            CFDictionarySetValue(entry, kCMSampleAttachmentKey_IsDependedOnByOthers,
                                 att.isDependedOnByOthers ? kCFBooleanTrue : kCFBooleanFalse);
        CFDictionarySetValue(entry, kCMSampleAttachmentKey_EarlierDisplayTimesAllowed,
                             att.earlierDisplayTimesAllowed ? kCFBooleanTrue : kCFBooleanFalse);
    }
    return result;
}

VkResult garnet_vt_record_h264_sample(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                         const struct garnet_vt_h264_parameters *parameters, VkCommandBuffer commands,
                                         const struct garnet_vt_bitstream *bitstream, CMSampleBufferRef sample,
                                         uint32_t *offsets, uint32_t maxSlices, const VkVideoPictureResourceInfoKHR *destination,
                                         const VkVideoPictureResourceInfoKHR *slots, const struct garnet_vt_h264_dpb *state,
                                         struct garnet_vt_h264_dpb *pending) {
    CMFormatDescriptionRef format = sample ? CMSampleBufferGetFormatDescription(sample) : NULL;
    if (!format || CMFormatDescriptionGetMediaSubType(format) != kCMVideoCodecType_H264)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (!bitstream->mapping || bitstream->bytes > SIZE_MAX) return VK_ERROR_INITIALIZATION_FAILED;
    size_t bytes = 0;
    uint32_t slices = 0;
    const VkResult packed = garnet_vt_pack_h26x_sample(sample, bitstream->mapping, bitstream->bytes, offsets, maxSlices, &bytes, &slices);
    if (packed != VK_SUCCESS) return packed;
    return garnet_vt_record_h264(device, session, parameters, commands, bitstream, bytes, offsets, slices, destination, slots, state, pending);
}

VkResult garnet_vt_copy_vp9_sample(CMSampleBufferRef sample, uint8_t *destination, size_t capacity, size_t *bytesOut) {
    *bytesOut = 0;
    CMFormatDescriptionRef format;
    CMBlockBufferRef data;
    size_t bytes;
    const VkResult result = clear_video_sample(sample, &format, &data, &bytes);
    if (result != VK_SUCCESS) return result;
    if (CMFormatDescriptionGetMediaSubType(format) != kCMVideoCodecType_VP9)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (!destination) return VK_ERROR_INITIALIZATION_FAILED;
    if (bytes > capacity) return VK_INCOMPLETE;
    if (!read_sample_block(data, 0, destination, bytes)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    *bytesOut = bytes;
    return VK_SUCCESS;
}

VkResult garnet_vt_record_vp9_sample(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                     VkCommandBuffer commands, const struct garnet_vt_bitstream *bitstream,
                                     CMSampleBufferRef sample, const VkVideoPictureResourceInfoKHR *output,
                                     const VkVideoPictureResourceInfoKHR slots[STD_VIDEO_VP9_NUM_REF_FRAMES + 1],
                                     const struct garnet_vt_vp9_dpb *dpb, struct garnet_vt_vp9_frame *pending) {
    if (session->operation != VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    size_t bytes = 0;
    const VkResult result = garnet_vt_copy_vp9_sample(sample, bitstream->mapping, bitstream->bytes, &bytes);
    if (result != VK_SUCCESS) return result;
    return garnet_vt_record_vp9(device, session, commands, bitstream, bytes, output, slots, dpb, pending);
}
