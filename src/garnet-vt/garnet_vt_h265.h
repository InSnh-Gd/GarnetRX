#pragma once

#include "garnet_vt_images.h"
#include "garnet_vt_session.h"

#define GARNET_VT_H265_MAX_VPS 8u
#define GARNET_VT_H265_MAX_SPS 8u
#define GARNET_VT_H265_MAX_PPS 16u
#define GARNET_VT_H265_MAX_SCALING 16u
#define GARNET_VT_H265_MAX_SHORT_TERM_POOL 128u

struct garnet_vt_h265_parameters {
    VkVideoDecodeH265SessionParametersCreateInfoKHR info;
    VkVideoDecodeH265SessionParametersAddInfoKHR add;
    union {
        StdVideoH265VideoParameterSet vps;
        StdVideoH265VideoParameterSet vpsList[GARNET_VT_H265_MAX_VPS];
    };
    union {
        StdVideoH265SequenceParameterSet sps;
        StdVideoH265SequenceParameterSet spsList[GARNET_VT_H265_MAX_SPS];
    };
    union {
        StdVideoH265PictureParameterSet pps;
        StdVideoH265PictureParameterSet ppsList[GARNET_VT_H265_MAX_PPS];
    };
    union {
        StdVideoH265ProfileTierLevel vpsProfile;
        StdVideoH265ProfileTierLevel vpsProfiles[GARNET_VT_H265_MAX_VPS];
    };
    union {
        StdVideoH265ProfileTierLevel spsProfile;
        StdVideoH265ProfileTierLevel spsProfiles[GARNET_VT_H265_MAX_SPS];
    };
    union {
        StdVideoH265DecPicBufMgr vpsBuffering;
        StdVideoH265DecPicBufMgr vpsBufferings[GARNET_VT_H265_MAX_VPS];
    };
    union {
        StdVideoH265DecPicBufMgr spsBuffering;
        StdVideoH265DecPicBufMgr spsBufferings[GARNET_VT_H265_MAX_SPS];
    };
    union {
        StdVideoH265ShortTermRefPicSet shortTerm[64];
        StdVideoH265ShortTermRefPicSet shortTermPool[GARNET_VT_H265_MAX_SHORT_TERM_POOL];
    };
    StdVideoH265LongTermRefPicsSps longTerm[GARNET_VT_H265_MAX_SPS];
    StdVideoH265ScalingLists scalingLists[GARNET_VT_H265_MAX_SCALING];
    uint32_t vpsCount, spsCount, ppsCount, shortTermCount, scalingListCount;
    bool fullRange;
    bool colorDescriptionPresent;
    uint8_t colourPrimaries;
    uint8_t transferCharacteristics;
    uint8_t matrixCoeffs;
    uint32_t vuiNumUnitsInTick;
    uint32_t vuiTimeScale;
};

struct garnet_vt_h265_dpb {
    StdVideoDecodeH265ReferenceInfo references[16];
    int32_t previousPoc;
    uint16_t active;
    bool initialized;
    bool hasLastSetupSlot;
    uint8_t lastSetupSlot;
    bool lastHidden; /* pic_output_flag = 0: decoded for reference only */
};

void garnet_vt_h265_dpb_clear_slot(struct garnet_vt_h265_dpb *dpb, int32_t slot);

VkResult garnet_vt_h265_parameters_init(struct garnet_vt_h265_parameters *parameters, const uint8_t *const nals[3],
                                       const size_t bytes[3]);
VkResult garnet_vt_h265_parameters_init_many(struct garnet_vt_h265_parameters *parameters,
                                             const uint8_t *const *vpsNals, const size_t *vpsSizes, size_t vpsCount,
                                             const uint8_t *const *spsNals, const size_t *spsSizes, size_t spsCount,
                                             const uint8_t *const *ppsNals, const size_t *ppsSizes, size_t ppsCount);
const StdVideoH265VideoParameterSet *garnet_vt_h265_find_vps(
    const struct garnet_vt_h265_parameters *parameters, uint8_t vpsId);
const StdVideoH265SequenceParameterSet *garnet_vt_h265_find_sps(
    const struct garnet_vt_h265_parameters *parameters, uint8_t spsId);
const StdVideoH265PictureParameterSet *garnet_vt_h265_find_pps(
    const struct garnet_vt_h265_parameters *parameters, uint8_t ppsId);
VkResult garnet_vt_h265_decode_session(const struct garnet_video_device *device,
                                      const struct garnet_vt_h265_parameters *parameters, struct garnet_vt_session *session);
void garnet_vt_h265_copy_parameters(struct garnet_vt_h265_parameters *dst,
                                    const struct garnet_vt_h265_parameters *src);
VkExtent2D garnet_vt_h265_sps_coded_extent(const StdVideoH265SequenceParameterSet *sps);
VkExtent2D garnet_vt_h265_sps_visible_extent(const StdVideoH265SequenceParameterSet *sps);
bool garnet_vt_h265_needs_session_resize(VkExtent2D currentCoded, uint32_t currentBitDepth,
                                         const struct garnet_vt_h265_parameters *nextParams,
                                         VkExtent2D *outCoded, VkExtent2D *outVisible,
                                         uint32_t *outLayers);
VkResult garnet_vt_h265_resize_session(const struct garnet_video_device *device,
                                       const struct garnet_vt_profile *profile,
                                       const struct garnet_vt_h265_parameters *nextParams,
                                       VkFormat pixelFormat,
                                       struct garnet_vt_h265_parameters *parameters,
                                       struct garnet_vt_session *session,
                                       struct garnet_vt_dpb_image *dpb,
                                       struct garnet_vt_h265_dpb *hevcDpb,
                                       VkExtent2D *codedOut,
                                       bool *initializedDpb);
struct garnet_vt_h265_native_plan {
    const StdVideoH265SequenceParameterSet *sps;
    const StdVideoH265PictureParameterSet *pps;
    StdVideoDecodeH265PictureInfo picture;
    uint32_t setupSlot;
    uint32_t refSlots[16];
    StdVideoDecodeH265ReferenceInfo refInfos[16];
    uint32_t refCount;
    uint32_t maxDecPicBufferingMinus1;
    StdVideoH265ScalingLists scalingLists;
    bool hasScalingLists;
    bool reset;
    struct garnet_vt_h265_dpb nextDpb;
};

VkResult garnet_vt_h265_plan_frame(const struct garnet_vt_h265_parameters *parameters,
                                   const uint8_t *bitstream, size_t bytes,
                                   const uint32_t *offsets, uint32_t count,
                                   const struct garnet_vt_h265_dpb *state,
                                   struct garnet_vt_h265_native_plan *plan);

VkResult garnet_vt_record_h265(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                              const struct garnet_vt_h265_parameters *parameters, VkCommandBuffer commands,
                              const struct garnet_vt_bitstream *bitstream, size_t bytes, const uint32_t *offsets,
                              uint32_t count, const VkVideoPictureResourceInfoKHR *destination,
                              const VkVideoPictureResourceInfoKHR *slots, const struct garnet_vt_h265_dpb *state,
                              struct garnet_vt_h265_dpb *pending);
