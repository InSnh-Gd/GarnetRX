#pragma once

#include <stddef.h>
#include "garnet_vt_images.h"
#include "garnet_vt_nal.h"
#include "garnet_vt_session.h"

#define GARNET_VT_H264_MAX_SPS 16u
#define GARNET_VT_H264_MAX_PPS 32u
#define GARNET_VT_H264_MAX_SCALING 32u
#define GARNET_VT_H264_MAX_REF_OFFSETS 512u

struct garnet_vt_h264_parameters {
    VkVideoDecodeH264SessionParametersCreateInfoKHR info;
    VkVideoDecodeH264SessionParametersAddInfoKHR add;
    union {
        StdVideoH264SequenceParameterSet sps;
        StdVideoH264SequenceParameterSet spsList[GARNET_VT_H264_MAX_SPS];
    };
    union {
        StdVideoH264PictureParameterSet pps;
        StdVideoH264PictureParameterSet ppsList[GARNET_VT_H264_MAX_PPS];
    };
    union {
        StdVideoH264SequenceParameterSetVui vui;
        StdVideoH264SequenceParameterSetVui vuiList[GARNET_VT_H264_MAX_SPS];
    };
    StdVideoH264ScalingLists scalingLists[GARNET_VT_H264_MAX_SCALING];
    int32_t refOffsets[GARNET_VT_H264_MAX_REF_OFFSETS];
    uint32_t spsCount, ppsCount, scalingListCount, refOffsetCount;
};

struct garnet_vt_h264_order {
    uint32_t frameNumOffset, picOrderLsb;
    uint16_t frameNum;
    int32_t picOrderMsb;
    bool initialized;
};

/* One memory_management_control_operation of 7.4.3.3. "target" is the frame_num (1, 3), LongTermFrameIdx (2)
 * or max_long_term_frame_idx_plus1 (4) it acts on; "longTermIndex" is the index that 3 and 6 assign. */
struct garnet_vt_h264_marking {
    uint16_t operation, target, longTermIndex;
};

struct garnet_vt_h264_picture {
    VkVideoDecodeH264PictureInfoKHR picture;
    VkVideoDecodeH264DpbSlotInfoKHR dpb;
    StdVideoDecodeH264PictureInfo std;
    StdVideoDecodeH264ReferenceInfo reference;
    struct garnet_vt_h264_order order;
    struct garnet_vt_h264_marking markings[36];
    uint32_t markingCount;
    bool hasAdaptiveMarking;
    bool noPriorOutput;
};

struct garnet_vt_h264_dpb {
    struct garnet_vt_h264_order order;
    StdVideoDecodeH264ReferenceInfo references[17];
    uint32_t active;
    uint16_t lastReference;
    bool hasLastSetupSlot;
    uint8_t lastSetupSlot;
};

void garnet_vt_h264_dpb_clear_slot(struct garnet_vt_h264_dpb *dpb, int32_t slot);

VkResult garnet_vt_h264_parameters_init(struct garnet_vt_h264_parameters *parameters,
                                      const uint8_t *sps, size_t spsBytes, const uint8_t *pps, size_t ppsBytes);
VkResult garnet_vt_h264_parameters_init_many(struct garnet_vt_h264_parameters *parameters,
                                             const uint8_t *const *spsNals, const size_t *spsSizes, size_t spsCount,
                                             const uint8_t *const *ppsNals, const size_t *ppsSizes, size_t ppsCount);
const StdVideoH264SequenceParameterSet *garnet_vt_h264_find_sps(
    const struct garnet_vt_h264_parameters *parameters, uint8_t spsId);
const StdVideoH264PictureParameterSet *garnet_vt_h264_find_pps(
    const struct garnet_vt_h264_parameters *parameters, uint8_t ppsId);
VkResult garnet_vt_h264_decode_session(const struct garnet_video_device *device,
                                       const struct garnet_vt_h264_parameters *parameters, struct garnet_vt_session *session);
void garnet_vt_h264_copy_parameters(struct garnet_vt_h264_parameters *dst,
                                    const struct garnet_vt_h264_parameters *src);
bool garnet_vt_h264_parameters_equal(const struct garnet_vt_h264_parameters *a,
                                     const struct garnet_vt_h264_parameters *b);
VkExtent2D garnet_vt_h264_sps_coded_extent(const StdVideoH264SequenceParameterSet *sps);
VkExtent2D garnet_vt_h264_sps_visible_extent(const StdVideoH264SequenceParameterSet *sps);
bool garnet_vt_h264_needs_session_resize(VkExtent2D currentCoded,
                                         const struct garnet_vt_h264_parameters *nextParams,
                                         VkExtent2D *outCoded, VkExtent2D *outVisible,
                                         uint32_t *outLayers, StdVideoH264ProfileIdc *outProfile);
VkResult garnet_vt_h264_merge_parameters(const struct garnet_vt_h264_parameters *current,
                                         const uint8_t *const *spsNals, const size_t *spsSizes, size_t spsCount,
                                         const uint8_t *const *ppsNals, const size_t *ppsSizes, size_t ppsCount,
                                         struct garnet_vt_h264_parameters *mergedOut, bool *changedOut);
struct garnet_vt_h264_inband_update {
    bool hasParamSets;
    bool hasIdr;
    bool changed;
    bool activeSpsValid;
    uint8_t activeSpsId;
    struct garnet_vt_h264_parameters params;
};
VkResult garnet_vt_h264_inspect_inband_sample(const struct garnet_vt_h264_parameters *current,
                                              uint32_t lengthBytes,
                                              garnet_vt_sample_reader readSample,
                                              const void *sample, size_t sampleBytes,
                                              struct garnet_vt_h264_inband_update *out);
VkResult garnet_vt_h264_resize_session(const struct garnet_video_device *device,
                                       struct garnet_vt_profile *profile,
                                       const struct garnet_vt_h264_parameters *nextParams,
                                       VkFormat pixelFormat,
                                       struct garnet_vt_h264_parameters *parameters,
                                       struct garnet_vt_session *session,
                                       struct garnet_vt_dpb_image *dpb,
                                       struct garnet_vt_h264_dpb *h264Dpb,
                                       VkExtent2D *codedOut,
                                       bool *initializedDpb);
VkResult garnet_vt_h264_picture_init(const struct garnet_vt_h264_parameters *parameters, const uint8_t *bitstream,
                                    size_t bytes, const uint32_t *offsets, uint32_t slices,
                                    const struct garnet_vt_h264_order *previous, struct garnet_vt_h264_picture *picture);
struct garnet_vt_h264_native_plan {
    const StdVideoH264SequenceParameterSet *sps;
    const StdVideoH264PictureParameterSet *pps;
    struct garnet_vt_h264_picture picture;
    uint32_t setupSlot;
    uint32_t refSlots[16];
    StdVideoDecodeH264ReferenceInfo refInfos[16];
    uint32_t refCount;
    uint8_t scaling4x4[6][16];
    uint8_t scaling8x8[2][64];
    bool reset;
    struct garnet_vt_h264_dpb nextDpb;
};

VkResult garnet_vt_h264_plan_frame(const struct garnet_vt_h264_parameters *parameters,
                                   const uint8_t *bitstream, size_t bytes,
                                   const uint32_t *offsets, uint32_t slices,
                                   const struct garnet_vt_h264_dpb *state,
                                   struct garnet_vt_h264_native_plan *plan);

VkResult garnet_vt_record_h264(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                              const struct garnet_vt_h264_parameters *parameters, VkCommandBuffer commands,
                              const struct garnet_vt_bitstream *bitstream, size_t bytes, const uint32_t *offsets,
                              uint32_t slices, const VkVideoPictureResourceInfoKHR *destination,
                              const VkVideoPictureResourceInfoKHR *slots, const struct garnet_vt_h264_dpb *state,
                              struct garnet_vt_h264_dpb *pending);
