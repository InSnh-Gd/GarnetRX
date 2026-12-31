#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "garnet_video_device.h"

struct garnet_vt_profile {
    VkVideoProfileInfoKHR info;
    union {
        VkVideoDecodeH264ProfileInfoKHR decodeH264;
        VkVideoDecodeH265ProfileInfoKHR decodeH265;
        VkVideoDecodeAV1ProfileInfoKHR decodeAV1;
        VkVideoDecodeVP9ProfileInfoKHR decodeVP9;
        VkVideoEncodeH264ProfileInfoKHR encodeH264;
        VkVideoEncodeH265ProfileInfoKHR encodeH265;
        VkVideoEncodeAV1ProfileInfoKHR encodeAV1;
    } codec;
};

VkResult garnet_vt_init_profile(struct garnet_vt_profile *profile, uint32_t fourcc, VkQueueFlagBits direction,
                               VkVideoChromaSubsamplingFlagsKHR chroma, uint32_t bitDepth,
                               StdVideoH264ProfileIdc avcProfile, bool protectedContent);

struct garnet_vt_rate_request {
    uint64_t averageBitrate, maximumBitrate;
    uint32_t peakWindowMs;
    struct { uint32_t numerator, denominator; } frameRate;
    bool realTime, lowLatency, constantBitrate;
};

struct garnet_vt_rate_control {
    VkVideoEncodeRateControlInfoKHR info;
    VkVideoEncodeRateControlLayerInfoKHR layer;
    bool pendingUpdate;
    const VkVideoEncodeRateControlInfoKHR *previousInfo;
};

static inline void garnet_vt_rate_control_rebind(struct garnet_vt_rate_control *control) {
    control->info.pLayers = control->info.layerCount ? &control->layer : NULL;
}

struct garnet_vt_encode_color {
    bool fullRange;
    bool hasColorDescription;
    uint8_t colorPrimaries;
    uint8_t transferCharacteristics;
    uint8_t matrixCoefficients;
};

struct garnet_vt_profile_level {
    StdVideoH264ProfileIdc h264Profile;
    StdVideoH264LevelIdc h264Level;
    StdVideoH265ProfileIdc h265Profile;
    StdVideoH265LevelIdc h265Level;
    StdVideoAV1Profile av1Profile;
    StdVideoAV1Level av1Level;
    VkVideoChromaSubsamplingFlagsKHR chroma;
    bool autoLevel;
    bool h264Constrained;
};

bool garnet_vt_parse_profile_level(uint32_t fourcc, uint32_t bitDepth, const char *value,
                                   struct garnet_vt_profile_level *out);
uint64_t garnet_vt_max_pixels_per_second(VkExtent2D maxCodedExtent, uint32_t fourcc, bool isEncode);
VkResult garnet_vt_query_video_capabilities(const struct garnet_video_device *device,
                                            const VkVideoProfileInfoKHR *profile,
                                            VkVideoCapabilitiesKHR *capsOut);
bool garnet_vt_probe_encode_444_support(const struct garnet_video_device *device, uint32_t fourcc,
                                        uint32_t bitDepth);
int32_t garnet_vt_quality_to_qp(double quality, int32_t minQp, int32_t maxQp);
bool garnet_vt_encode_should_keyframe(bool forceKey, bool hasPriorKey, uint32_t framesSinceKey,
                                      double elapsedSec, uint32_t maxKeyInterval, double maxKeyDurationSec);
bool garnet_vt_double_to_exact_int64(double value, int64_t *out);
bool garnet_vt_fps_to_duration(double fps, int64_t *valueOut, int32_t *timescaleOut);
bool garnet_vt_frame_rate_from_duration(int64_t value, int32_t timescale, uint32_t *numOut, uint32_t *denOut);
bool garnet_vt_select_rgb_model(VkVideoEncodeRgbModelConversionFlagsVALVE supportedModels,
                                uint8_t *matrixCoefficients,
                                VkVideoEncodeRgbModelConversionFlagBitsVALVE *modelOut);
bool garnet_vt_encode_extent_supported(uint32_t fourcc, VkExtent2D extent,
                                       VkExtent2D minCoded, VkExtent2D maxCoded);
bool garnet_vt_encode_coded_extent(uint32_t fourcc, VkExtent2D displayExtent,
                                   VkExtent2D minCoded, VkExtent2D maxCoded,
                                   VkExtent2D *codedOut);

VkResult garnet_vt_init_rate_control(struct garnet_vt_rate_control *control, const struct garnet_vt_rate_request *request,
                                    const VkVideoEncodeCapabilitiesKHR *capabilities);

struct garnet_vt_session {
    VkVideoSessionKHR handle;
    VkVideoSessionParametersKHR parameters;
    VkBindVideoSessionMemoryInfoKHR *bindings;
    uint32_t bindingCount;
    VkVideoCodecOperationFlagBitsKHR operation;
    VkFormat pictureFormat;
    VkExtent2D maxCodedExtent;
    uint32_t maxDpbSlots;
    uint32_t maxActiveReferencePictures;
    uint8_t bitDepth;
    bool fullRange;
    VkDeviceSize bitstreamOffsetAlignment, bitstreamSizeAlignment;
};

struct garnet_vt_bitstream {
    VkBuffer buffer;
    VkDeviceMemory memory;
    void *mapping;
    VkDeviceSize bytes;
};

struct garnet_vt_commands {
    VkCommandPool videoPool, transferPool;
    VkCommandBuffer video, transfer;
    VkSemaphore timeline;
    uint64_t nextSignal;
};

VkResult garnet_vt_begin_selected_commands(const struct garnet_video_device *device, const struct garnet_vt_commands *commands,
                                           bool video, bool transfer);
VkResult garnet_vt_end_selected_commands(const struct garnet_video_device *device, const struct garnet_vt_commands *commands,
                                         bool video, bool transfer);
void garnet_vt_destroy_commands(const struct garnet_video_device *device, struct garnet_vt_commands *commands);

VkResult garnet_vt_create_session(const struct garnet_video_device *device, const VkVideoSessionCreateInfoKHR *info,
                                 const void *codecParameters, struct garnet_vt_session *session);
void garnet_vt_destroy_session(const struct garnet_video_device *device, struct garnet_vt_session *session);
/* Vulkan cannot change a parameter set that a parameters object already holds, so this makes a new object.
 * The caller makes sure that no pending command buffer uses the old one. Keeps the old one on failure. */
VkResult garnet_vt_replace_session_parameters(const struct garnet_video_device *device,
                                              struct garnet_vt_session *session, const void *codecParameters);
uint32_t garnet_vt_rank_host_memory_types(const VkPhysicalDeviceMemoryProperties *props,
                                          uint32_t memoryTypeBits, bool preferDeviceLocal,
                                          uint32_t outTypes[VK_MAX_MEMORY_TYPES]);
uint32_t garnet_vt_rank_session_memory_types(const VkPhysicalDeviceMemoryProperties *props,
                                             uint32_t memoryTypeBits,
                                             uint32_t outTypes[VK_MAX_MEMORY_TYPES]);
VkResult garnet_vt_create_bitstream(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                    const VkVideoProfileInfoKHR *profile, size_t bytes, struct garnet_vt_bitstream *bitstream);
void garnet_vt_destroy_bitstream(const struct garnet_video_device *device, struct garnet_vt_bitstream *bitstream);
VkResult garnet_vt_create_encode_feedback(const struct garnet_video_device *device,
                                          const VkVideoProfileInfoKHR *profile, VkQueryPool *pool);
VkResult garnet_vt_read_encode_feedback(const struct garnet_video_device *device, VkQueryPool pool,
                                        const VkVideoEncodeInfoKHR *encode, const struct garnet_vt_bitstream *bitstream,
                                        const uint8_t **payload, size_t *bytes);
VkResult garnet_vt_record_picture(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                 VkCommandBuffer commands, const VkVideoBeginCodingInfoKHR *begin,
                                 const VkVideoCodingControlInfoKHR *control, const void *picture, VkQueryPool feedback);
