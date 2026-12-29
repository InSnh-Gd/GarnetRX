#pragma once

#include <CoreMedia/CoreMedia.h>
#include "garnet_vt_av1.h"
#include "garnet_vt_av1_decode.h"
#include "garnet_vt_h264.h"
#include "garnet_vt_h265.h"
#include "garnet_vt_vp9.h"

VkResult garnet_vt_parse_h264_format_parameters(CMVideoFormatDescriptionRef format,
                                                struct garnet_vt_h264_parameters *parameters);
VkResult garnet_vt_create_h264_decode_session(const struct garnet_video_device *device, CMVideoFormatDescriptionRef format,
                                              struct garnet_vt_h264_parameters *parameters, struct garnet_vt_session *session);
VkResult garnet_vt_parse_h265_format_parameters(CMVideoFormatDescriptionRef format,
                                                struct garnet_vt_h265_parameters *parameters);
VkResult garnet_vt_create_h265_decode_session(const struct garnet_video_device *device, CMVideoFormatDescriptionRef format,
                                              struct garnet_vt_h265_parameters *parameters, struct garnet_vt_session *session);
VkResult garnet_vt_create_av1_decode_session(const struct garnet_video_device *device, CMVideoFormatDescriptionRef format,
                                             struct garnet_vt_av1_parameters *parameters, struct garnet_vt_session *session);
VkResult garnet_vt_vp9_format(CMVideoFormatDescriptionRef format, struct garnet_vt_profile *profile,
                              VkExtent2D *extent, bool *fullRange);
VkResult garnet_vt_create_h26x_encode_format(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                             uint32_t vpsId, uint32_t spsId, uint32_t ppsId, CMVideoFormatDescriptionRef *format);
VkResult garnet_vt_create_av1_encode_format(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                            VkExtent2D extent, uint32_t depth, uint8_t level, CMVideoFormatDescriptionRef *format);

size_t garnet_vt_sample_length(CMSampleBufferRef sample);
size_t garnet_vt_sample_bitstream_bytes(CMSampleBufferRef sample, VkDeviceSize alignment);
bool garnet_vt_h26x_sample_mutates_dpb(CMSampleBufferRef sample);
bool garnet_vt_hevc_sample_is_rasl(CMSampleBufferRef sample);
VkResult garnet_vt_inspect_h264_sample(const struct garnet_vt_h264_parameters *current,
                                       CMSampleBufferRef sample,
                                       struct garnet_vt_h264_inband_update *out);
VkResult garnet_vt_pack_h26x_sample(CMSampleBufferRef sample, uint8_t *bitstream, size_t capacity,
                                    uint32_t *sliceOffsets, uint32_t maxSlices, size_t *bytesWritten,
                                    uint32_t *sliceCount);
VkResult garnet_vt_record_h264_sample(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                         const struct garnet_vt_h264_parameters *parameters, VkCommandBuffer commands,
                                         const struct garnet_vt_bitstream *bitstream, CMSampleBufferRef sample,
                                         uint32_t *offsets, uint32_t maxSlices, const VkVideoPictureResourceInfoKHR *destination,
                                         const VkVideoPictureResourceInfoKHR *slots, const struct garnet_vt_h264_dpb *state,
                                         struct garnet_vt_h264_dpb *pending);
VkResult garnet_vt_copy_vp9_sample(CMSampleBufferRef sample, uint8_t *destination, size_t capacity, size_t *bytesOut);
VkResult garnet_vt_record_vp9_sample(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                     VkCommandBuffer commands, const struct garnet_vt_bitstream *bitstream,
                                     CMSampleBufferRef sample, const VkVideoPictureResourceInfoKHR *output,
                                     const VkVideoPictureResourceInfoKHR slots[STD_VIDEO_VP9_NUM_REF_FRAMES + 1],
                                     const struct garnet_vt_vp9_dpb *dpb, struct garnet_vt_vp9_frame *pending);
VkResult garnet_vt_record_h265_sample(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                     const struct garnet_vt_h265_parameters *parameters, VkCommandBuffer commands,
                                     const struct garnet_vt_bitstream *bitstream, CMSampleBufferRef sample,
                                     uint32_t *offsets, uint32_t maxSlices, const VkVideoPictureResourceInfoKHR *destination,
                                     const VkVideoPictureResourceInfoKHR *slots, const struct garnet_vt_h265_dpb *state,
                                     struct garnet_vt_h265_dpb *pending);
VkResult garnet_vt_copy_av1_sample(CMSampleBufferRef sample, const struct garnet_vt_bitstream *bitstream,
                                   size_t *bytesOut);
VkResult garnet_vt_create_encoded_sample(CMVideoFormatDescriptionRef format, const uint8_t *bitstream, size_t bytes,
                                         const CMSampleTimingInfo *timing, bool sync, bool isReference,
                                         bool earlierDisplayAllowed, CMSampleBufferRef *sample);
