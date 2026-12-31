#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "garnet_vt_av1.h"
#include "garnet_vt_av1_decode.h"
#include "garnet_vt_av1_encode.h"
#include "garnet_vt_h264.h"
#include "garnet_vt_h264_encode.h"
#include "garnet_vt_h265.h"
#include "garnet_vt_h265_encode.h"
#include "garnet_vt_images.h"
#include "garnet_vt_jpeg.h"
#include "garnet_vt_level_pure.h"
#include "garnet_vt_nal.h"
#include "garnet_vt_reorder.h"
#include "garnet_vt_session.h"
#include "garnet_vt_surface_layout.h"
#include "garnet_vt_vp9.h"

/* ---------- Bitstream writer helpers ---------- */

struct bit_writer {
    uint8_t data[1024];
    size_t bits;
};

static void bw_put(struct bit_writer *w, uint32_t value, unsigned count) {
    assert(w->bits + count <= sizeof(w->data) * 8);
    for (unsigned i = 0; i < count; ++i) {
        const unsigned bit = (value >> (count - 1u - i)) & 1u;
        const size_t pos = w->bits++;
        if (bit) w->data[pos >> 3] |= (uint8_t)(1u << (7u - (pos & 7u)));
    }
}

static void bw_ue(struct bit_writer *w, uint32_t value) {
    const uint32_t codeNum = value + 1u;
    unsigned bits = 0;
    for (uint32_t v = codeNum; v; v >>= 1) ++bits;
    bw_put(w, 0, bits - 1u);
    bw_put(w, codeNum, bits);
}

static void bw_se(struct bit_writer *w, int32_t value) {
    const uint32_t mapped = value <= 0 ? (uint32_t)(-2 * value) : (uint32_t)(2 * value - 1);
    bw_ue(w, mapped);
}

static void bw_rbsp_trailing(struct bit_writer *w) {
    bw_put(w, 1, 1);
    while (w->bits & 7u) bw_put(w, 0, 1);
}

static size_t rbsp_to_ebsp(const uint8_t *rbsp, size_t rbspBytes, uint8_t *ebsp, size_t cap,
                           const uint8_t *header, size_t headerBytes) {
    size_t out = 0;
    assert(headerBytes <= cap);
    memcpy(ebsp, header, headerBytes);
    out += headerBytes;
    unsigned zeros = 0;
    for (size_t i = 0; i < rbspBytes; ++i) {
        if (zeros == 2 && rbsp[i] <= 3) {
            assert(out < cap);
            ebsp[out++] = 3;
            zeros = 0;
        }
        assert(out < cap);
        ebsp[out++] = rbsp[i];
        zeros = rbsp[i] == 0 ? zeros + 1u : 0;
    }
    return out;
}

/* ---------- Shared Vulkan Mock Fixture ---------- */

static struct {
    uint64_t nextHandle;
    unsigned liveSessions, liveParams, liveMemories, liveImages, liveViews;
    unsigned createImageCalls, failCreateImageAt;
    unsigned createSessionCalls, failCreateSessionAt;
    unsigned createParamsCalls, failCreateParamsAt;
    VkVideoSessionKHR lastParamsSession;
    uint32_t lastParamsSpsCount, lastParamsPpsCount, lastParamsSps0Width;
    VkExtent2D lastSessionExtent;
    uint32_t lastSessionDpbSlots;
    unsigned beginCount, controlCount, decodeCount, encodeCount, endCount;
    VkVideoCodingControlFlagsKHR lastControlFlags;
    const void *lastBeginPNext;
    const void *lastControlPNext;
    VkExtent2D lastDstExtent;
    VkExtent2D lastSetupExtent;
    VkExtent2D lastRefExtents[16];
    int32_t lastRefSlots[16];
    uint32_t lastRefCount;
    StdVideoDecodeH264PictureInfo lastH264Pic;
    StdVideoDecodeH265PictureInfo lastH265Pic;
    StdVideoDecodeH265ReferenceInfo lastH265RefInfos[16];
    bool hasLastH264Pic, hasLastH265Pic;
    VkResult submitResult;
    VkResult waitResult;
    uint64_t lastWaitTimeout;
    unsigned waitCalls;
    uint32_t lastBeginRefCount;
    bool hasLastEncSetup;
    int32_t lastEncSetupSlot;
    uint32_t lastEncRefCount;
    int32_t lastEncRefSlots[4];
    bool hasLastEncH264;
    StdVideoEncodeH264PictureInfo lastEncH264Pic;
    StdVideoH264SliceType lastEncH264SliceType;
    uint8_t lastEncH264L0;
    uint8_t lastEncH264L1;
    bool lastEncH264RplmL0;
    uint8_t lastEncH264RplmL0Count;
    StdVideoEncodeH264RefListModEntry lastEncH264RplmL0Ops[2];
    uint8_t lastEncH264MmcoCount;
    StdVideoEncodeH264RefPicMarkingEntry lastEncH264MmcoOps[4];
    bool hasLastEncH265;
    StdVideoEncodeH265PictureInfo lastEncH265Pic;
    StdVideoH265ShortTermRefPicSet lastEncH265StRps;
    StdVideoH265SliceType lastEncH265SliceType;
    uint8_t lastEncH265L0;
    uint8_t lastEncH265L1;
    bool hasLastEncAv1;
    StdVideoEncodeAV1PictureInfo lastEncAv1Pic;
    VkVideoEncodeAV1PredictionModeKHR lastEncAv1PredMode;
    VkVideoEncodeAV1RateControlGroupKHR lastEncAv1RateGroup;
    int32_t lastEncAv1RefSlots[VK_MAX_VIDEO_AV1_REFERENCES_PER_FRAME_KHR];
    bool reject444Caps;
} mock;

static void mock_reset(void) {
    memset(&mock, 0, sizeof(mock));
    mock.nextHandle = 100;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_get_video_caps(VkPhysicalDevice pd, const VkVideoProfileInfoKHR *profile,
                                                          VkVideoCapabilitiesKHR *caps) {
    (void)pd;
    assert(profile != NULL && caps != NULL);
    if (mock.reject444Caps && profile->chromaSubsampling == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    caps->minBitstreamBufferOffsetAlignment = 128;
    caps->minBitstreamBufferSizeAlignment = 256;
    caps->pictureAccessGranularity = (VkExtent2D){16, 16};
    caps->minCodedExtent = (VkExtent2D){16, 16};
    caps->maxCodedExtent = (VkExtent2D){8192, 4352};
    caps->maxDpbSlots = 17;
    caps->maxActiveReferencePictures = 16;
    VkStructureType needDir = VK_STRUCTURE_TYPE_MAX_ENUM;
    VkStructureType needCodec = VK_STRUCTURE_TYPE_MAX_ENUM;
    switch (profile->videoCodecOperation) {
    case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
        needDir = VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR;
        needCodec = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR;
        break;
    case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
        needDir = VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR;
        needCodec = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR;
        break;
    case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
        needDir = VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR;
        needCodec = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR;
        break;
    case VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR:
        needDir = VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR;
        needCodec = VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR;
        break;
    case VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR:
        needDir = VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR;
        needCodec = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR;
        break;
    case VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR:
        needDir = VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR;
        needCodec = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR;
        break;
    case VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR:
        needDir = VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR;
        needCodec = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR;
        break;
    default:
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    }
    bool sawDir = false;
    bool sawCodec = false;
    for (VkBaseOutStructure *n = caps->pNext; n; n = n->pNext) {
        if (n->sType == needDir) sawDir = true;
        if (n->sType == needCodec) sawCodec = true;
        if (n->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR) {
            ((VkVideoDecodeCapabilitiesKHR *)n)->flags = VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR;
        } else if (n->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR) {
            VkVideoEncodeCapabilitiesKHR *e = (VkVideoEncodeCapabilitiesKHR *)n;
            e->rateControlModes = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR |
                                  VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR |
                                  VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR;
            e->maxRateControlLayers = 1;
            e->maxBitrate = 100000000;
        }
    }
    /* Match RADV radv_GetPhysicalDeviceVideoCapabilitiesKHR: codec-specific caps struct is mandatory. */
    assert(sawDir && sawCodec);
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_get_video_formats(VkPhysicalDevice pd,
                                                             const VkPhysicalDeviceVideoFormatInfoKHR *info,
                                                             uint32_t *count, VkVideoFormatPropertiesKHR *props) {
    (void)pd;
    (void)info;
    const VkFormat fmts[] = {
        VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
        VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16,
    };
    if (!props) {
        *count = 2;
        return VK_SUCCESS;
    }
    for (uint32_t i = 0; i < *count && i < 2; ++i) props[i].format = fmts[i];
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_get_mem_props(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties *props) {
    (void)pd;
    *props = (VkPhysicalDeviceMemoryProperties){
        .memoryTypeCount = 1,
        .memoryTypes = {{ .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT }},
    };
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_create_session(VkDevice dev, const VkVideoSessionCreateInfoKHR *info,
                                                         const VkAllocationCallbacks *alloc, VkVideoSessionKHR *out) {
    (void)dev;
    (void)alloc;
    ++mock.createSessionCalls;
    if (mock.failCreateSessionAt && mock.createSessionCalls == mock.failCreateSessionAt)
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    mock.lastSessionExtent = info->maxCodedExtent;
    mock.lastSessionDpbSlots = info->maxDpbSlots;
    *out = (VkVideoSessionKHR)(uintptr_t)(++mock.nextHandle);
    ++mock.liveSessions;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_destroy_session(VkDevice dev, VkVideoSessionKHR s, const VkAllocationCallbacks *alloc) {
    (void)dev;
    (void)alloc;
    if (s) {
        assert(mock.liveSessions > 0);
        --mock.liveSessions;
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_session_mem_reqs(VkDevice dev, VkVideoSessionKHR s, uint32_t *count,
                                                            VkVideoSessionMemoryRequirementsKHR *reqs) {
    (void)dev;
    (void)s;
    if (!reqs) {
        *count = 1;
        return VK_SUCCESS;
    }
    reqs[0].memoryBindIndex = 0;
    reqs[0].memoryRequirements.size = 4096;
    reqs[0].memoryRequirements.memoryTypeBits = 1;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_bind_session_mem(VkDevice dev, VkVideoSessionKHR s, uint32_t count,
                                                            const VkBindVideoSessionMemoryInfoKHR *infos) {
    (void)dev;
    (void)s;
    (void)count;
    (void)infos;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_create_params(VkDevice dev, const VkVideoSessionParametersCreateInfoKHR *info,
                                                        const VkAllocationCallbacks *alloc,
                                                        VkVideoSessionParametersKHR *out) {
    (void)dev;
    (void)alloc;
    ++mock.createParamsCalls;
    if (mock.failCreateParamsAt && mock.createParamsCalls == mock.failCreateParamsAt)
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    mock.lastParamsSession = info ? info->videoSession : VK_NULL_HANDLE;
    mock.lastParamsSpsCount = 0;
    mock.lastParamsPpsCount = 0;
    mock.lastParamsSps0Width = 0;
    if (info && info->pNext) {
        const VkBaseInStructure *base = info->pNext;
        if (base->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR) {
            const VkVideoDecodeH264SessionParametersCreateInfoKHR *h264 = (const void *)base;
            if (h264->pParametersAddInfo) {
                mock.lastParamsSpsCount = h264->pParametersAddInfo->stdSPSCount;
                mock.lastParamsPpsCount = h264->pParametersAddInfo->stdPPSCount;
                if (h264->pParametersAddInfo->stdSPSCount && h264->pParametersAddInfo->pStdSPSs) {
                    mock.lastParamsSps0Width =
                        (h264->pParametersAddInfo->pStdSPSs[0].pic_width_in_mbs_minus1 + 1u) * 16u;
                }
            }
        }
    }
    *out = (VkVideoSessionParametersKHR)(uintptr_t)(++mock.nextHandle);
    ++mock.liveParams;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_destroy_params(VkDevice dev, VkVideoSessionParametersKHR p,
                                                      const VkAllocationCallbacks *alloc) {
    (void)dev;
    (void)alloc;
    if (p) {
        assert(mock.liveParams > 0);
        --mock.liveParams;
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_alloc_mem(VkDevice dev, const VkMemoryAllocateInfo *info,
                                                     const VkAllocationCallbacks *alloc, VkDeviceMemory *out) {
    (void)dev;
    (void)info;
    (void)alloc;
    *out = (VkDeviceMemory)(uintptr_t)(++mock.nextHandle);
    ++mock.liveMemories;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_free_mem(VkDevice dev, VkDeviceMemory m, const VkAllocationCallbacks *alloc) {
    (void)dev;
    (void)alloc;
    if (m) {
        assert(mock.liveMemories > 0);
        --mock.liveMemories;
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_create_image(VkDevice dev, const VkImageCreateInfo *info,
                                                        const VkAllocationCallbacks *alloc, VkImage *out) {
    (void)dev;
    (void)info;
    (void)alloc;
    ++mock.createImageCalls;
    if (mock.failCreateImageAt && mock.createImageCalls == mock.failCreateImageAt)
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    *out = (VkImage)(uintptr_t)(++mock.nextHandle);
    ++mock.liveImages;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_destroy_image(VkDevice dev, VkImage img, const VkAllocationCallbacks *alloc) {
    (void)dev;
    (void)alloc;
    if (img) {
        assert(mock.liveImages > 0);
        --mock.liveImages;
    }
}

static VKAPI_ATTR void VKAPI_CALL mock_img_mem_reqs(VkDevice dev, const VkImageMemoryRequirementsInfo2 *info,
                                                    VkMemoryRequirements2 *reqs) {
    (void)dev;
    (void)info;
    reqs->memoryRequirements.size = 4096;
    reqs->memoryRequirements.memoryTypeBits = 1;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_bind_image(VkDevice dev, VkImage img, VkDeviceMemory mem, VkDeviceSize off) {
    (void)dev;
    (void)img;
    (void)mem;
    (void)off;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_create_view(VkDevice dev, const VkImageViewCreateInfo *info,
                                                       const VkAllocationCallbacks *alloc, VkImageView *out) {
    (void)dev;
    (void)info;
    (void)alloc;
    *out = (VkImageView)(uintptr_t)(++mock.nextHandle);
    ++mock.liveViews;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_destroy_view(VkDevice dev, VkImageView v, const VkAllocationCallbacks *alloc) {
    (void)dev;
    (void)alloc;
    if (v) {
        assert(mock.liveViews > 0);
        --mock.liveViews;
    }
}

static VKAPI_ATTR void VKAPI_CALL mock_barrier2(VkCommandBuffer cmd, const VkDependencyInfo *dep) {
    (void)cmd;
    (void)dep;
}

static VKAPI_ATTR void VKAPI_CALL mock_begin_coding(VkCommandBuffer cmd, const VkVideoBeginCodingInfoKHR *info) {
    (void)cmd;
    ++mock.beginCount;
    mock.lastBeginPNext = info->pNext;
    mock.lastBeginRefCount = info->referenceSlotCount;
}

static VKAPI_ATTR void VKAPI_CALL mock_control_coding(VkCommandBuffer cmd, const VkVideoCodingControlInfoKHR *info) {
    (void)cmd;
    ++mock.controlCount;
    mock.lastControlFlags = info->flags;
    mock.lastControlPNext = info->pNext;
}

static VKAPI_ATTR void VKAPI_CALL mock_decode_video(VkCommandBuffer cmd, const VkVideoDecodeInfoKHR *info) {
    (void)cmd;
    ++mock.decodeCount;
    mock.lastDstExtent = info->dstPictureResource.codedExtent;
    if (info->pSetupReferenceSlot && info->pSetupReferenceSlot->pPictureResource)
        mock.lastSetupExtent = info->pSetupReferenceSlot->pPictureResource->codedExtent;
    mock.lastRefCount = info->referenceSlotCount;
    for (uint32_t i = 0; i < info->referenceSlotCount && i < 16; ++i) {
        mock.lastRefSlots[i] = info->pReferenceSlots[i].slotIndex;
        mock.lastRefExtents[i] = info->pReferenceSlots[i].pPictureResource->codedExtent;
        for (const VkBaseInStructure *n = info->pReferenceSlots[i].pNext; n; n = n->pNext) {
            if (n->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR) {
                const VkVideoDecodeH265DpbSlotInfoKHR *slot = (const void *)n;
                if (slot->pStdReferenceInfo) mock.lastH265RefInfos[i] = *slot->pStdReferenceInfo;
            }
        }
    }
    for (const VkBaseInStructure *n = info->pNext; n; n = n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR) {
            const VkVideoDecodeH264PictureInfoKHR *p = (const void *)n;
            mock.lastH264Pic = *p->pStdPictureInfo;
            mock.hasLastH264Pic = true;
        } else if (n->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR) {
            const VkVideoDecodeH265PictureInfoKHR *p = (const void *)n;
            mock.lastH265Pic = *p->pStdPictureInfo;
            mock.hasLastH265Pic = true;
        }
    }
}

static VKAPI_ATTR void VKAPI_CALL mock_encode_video(VkCommandBuffer cmd, const VkVideoEncodeInfoKHR *info) {
    (void)cmd;
    ++mock.encodeCount;
    mock.hasLastEncSetup = info->pSetupReferenceSlot != NULL;
    mock.lastEncSetupSlot = info->pSetupReferenceSlot ? info->pSetupReferenceSlot->slotIndex : -1;
    mock.lastEncRefCount = info->referenceSlotCount;
    for (uint32_t i = 0; i < info->referenceSlotCount && i < 4; ++i)
        mock.lastEncRefSlots[i] = info->pReferenceSlots[i].slotIndex;
    mock.hasLastEncH264 = false;
    mock.hasLastEncH265 = false;
    mock.hasLastEncAv1 = false;
    for (const VkBaseInStructure *n = info->pNext; n; n = n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PICTURE_INFO_KHR) {
            const VkVideoEncodeH264PictureInfoKHR *p = (const void *)n;
            mock.lastEncH264Pic = *p->pStdPictureInfo;
            mock.lastEncH264SliceType = p->pNaluSliceEntries[0].pStdSliceHeader->slice_type;
            mock.lastEncH264L0 = p->pStdPictureInfo->pRefLists
                ? p->pStdPictureInfo->pRefLists->RefPicList0[0] : STD_VIDEO_H264_NO_REFERENCE_PICTURE;
            mock.lastEncH264L1 = p->pStdPictureInfo->pRefLists
                ? p->pStdPictureInfo->pRefLists->RefPicList1[0] : STD_VIDEO_H264_NO_REFERENCE_PICTURE;
            mock.lastEncH264RplmL0 = p->pStdPictureInfo->pRefLists &&
                p->pStdPictureInfo->pRefLists->flags.ref_pic_list_modification_flag_l0;
            mock.lastEncH264RplmL0Count = p->pStdPictureInfo->pRefLists
                ? p->pStdPictureInfo->pRefLists->refList0ModOpCount : 0u;
            memset(mock.lastEncH264RplmL0Ops, 0, sizeof(mock.lastEncH264RplmL0Ops));
            if (p->pStdPictureInfo->pRefLists && p->pStdPictureInfo->pRefLists->pRefList0ModOperations) {
                for (uint8_t k = 0; k < mock.lastEncH264RplmL0Count && k < 2; ++k)
                    mock.lastEncH264RplmL0Ops[k] = p->pStdPictureInfo->pRefLists->pRefList0ModOperations[k];
            }
            mock.lastEncH264MmcoCount = p->pStdPictureInfo->pRefLists
                ? p->pStdPictureInfo->pRefLists->refPicMarkingOpCount : 0u;
            memset(mock.lastEncH264MmcoOps, 0, sizeof(mock.lastEncH264MmcoOps));
            if (p->pStdPictureInfo->pRefLists && p->pStdPictureInfo->pRefLists->pRefPicMarkingOperations) {
                for (uint8_t k = 0; k < mock.lastEncH264MmcoCount && k < 4; ++k)
                    mock.lastEncH264MmcoOps[k] = p->pStdPictureInfo->pRefLists->pRefPicMarkingOperations[k];
            }
            mock.hasLastEncH264 = true;
        } else if (n->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PICTURE_INFO_KHR) {
            const VkVideoEncodeH265PictureInfoKHR *p = (const void *)n;
            mock.lastEncH265Pic = *p->pStdPictureInfo;
            if (p->pStdPictureInfo->pShortTermRefPicSet) {
                mock.lastEncH265StRps = *p->pStdPictureInfo->pShortTermRefPicSet;
            } else {
                memset(&mock.lastEncH265StRps, 0, sizeof(mock.lastEncH265StRps));
            }
            mock.lastEncH265SliceType = p->pNaluSliceSegmentEntries[0].pStdSliceSegmentHeader->slice_type;
            mock.lastEncH265L0 = p->pStdPictureInfo->pRefLists
                ? p->pStdPictureInfo->pRefLists->RefPicList0[0] : STD_VIDEO_H265_NO_REFERENCE_PICTURE;
            mock.lastEncH265L1 = p->pStdPictureInfo->pRefLists
                ? p->pStdPictureInfo->pRefLists->RefPicList1[0] : STD_VIDEO_H265_NO_REFERENCE_PICTURE;
            mock.hasLastEncH265 = true;
        } else if (n->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PICTURE_INFO_KHR) {
            const VkVideoEncodeAV1PictureInfoKHR *p = (const void *)n;
            mock.lastEncAv1Pic = *p->pStdPictureInfo;
            mock.lastEncAv1PredMode = p->predictionMode;
            mock.lastEncAv1RateGroup = p->rateControlGroup;
            memcpy(mock.lastEncAv1RefSlots, p->referenceNameSlotIndices, sizeof(mock.lastEncAv1RefSlots));
            mock.hasLastEncAv1 = true;
        }
    }
}

static VKAPI_ATTR void VKAPI_CALL mock_begin_query(VkCommandBuffer cmd, VkQueryPool qp, uint32_t q, VkQueryControlFlags f) {
    (void)cmd; (void)qp; (void)q; (void)f;
}

static VKAPI_ATTR void VKAPI_CALL mock_end_query(VkCommandBuffer cmd, VkQueryPool qp, uint32_t q) {
    (void)cmd; (void)qp; (void)q;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_wait_semaphores(VkDevice dev, const VkSemaphoreWaitInfo *info,
                                                            uint64_t timeout) {
    (void)dev;
    (void)info;
    ++mock.waitCalls;
    mock.lastWaitTimeout = timeout;
    return mock.waitResult;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_queue_submit(VkQueue queue, uint32_t count, const VkSubmitInfo *submits,
                                                        VkFence fence) {
    (void)queue;
    (void)count;
    (void)submits;
    (void)fence;
    return mock.submitResult;
}

static VKAPI_ATTR void VKAPI_CALL mock_end_coding(VkCommandBuffer cmd, const VkVideoEndCodingInfoKHR *info) {
    (void)cmd;
    (void)info;
    ++mock.endCount;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_inst_proc(VkInstance inst, const char *name) {
    (void)inst;
    if (!strcmp(name, "vkGetPhysicalDeviceVideoCapabilitiesKHR")) return (PFN_vkVoidFunction)mock_get_video_caps;
    if (!strcmp(name, "vkGetPhysicalDeviceVideoFormatPropertiesKHR")) return (PFN_vkVoidFunction)mock_get_video_formats;
    if (!strcmp(name, "vkGetPhysicalDeviceMemoryProperties")) return (PFN_vkVoidFunction)mock_get_mem_props;
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_dev_proc(VkDevice dev, const char *name) {
    (void)dev;
    if (!strcmp(name, "vkCreateVideoSessionKHR")) return (PFN_vkVoidFunction)mock_create_session;
    if (!strcmp(name, "vkDestroyVideoSessionKHR")) return (PFN_vkVoidFunction)mock_destroy_session;
    if (!strcmp(name, "vkGetVideoSessionMemoryRequirementsKHR")) return (PFN_vkVoidFunction)mock_session_mem_reqs;
    if (!strcmp(name, "vkBindVideoSessionMemoryKHR")) return (PFN_vkVoidFunction)mock_bind_session_mem;
    if (!strcmp(name, "vkCreateVideoSessionParametersKHR")) return (PFN_vkVoidFunction)mock_create_params;
    if (!strcmp(name, "vkDestroyVideoSessionParametersKHR")) return (PFN_vkVoidFunction)mock_destroy_params;
    if (!strcmp(name, "vkAllocateMemory")) return (PFN_vkVoidFunction)mock_alloc_mem;
    if (!strcmp(name, "vkFreeMemory")) return (PFN_vkVoidFunction)mock_free_mem;
    if (!strcmp(name, "vkCreateImage")) return (PFN_vkVoidFunction)mock_create_image;
    if (!strcmp(name, "vkDestroyImage")) return (PFN_vkVoidFunction)mock_destroy_image;
    if (!strcmp(name, "vkGetImageMemoryRequirements2")) return (PFN_vkVoidFunction)mock_img_mem_reqs;
    if (!strcmp(name, "vkBindImageMemory")) return (PFN_vkVoidFunction)mock_bind_image;
    if (!strcmp(name, "vkCreateImageView")) return (PFN_vkVoidFunction)mock_create_view;
    if (!strcmp(name, "vkDestroyImageView")) return (PFN_vkVoidFunction)mock_destroy_view;
    if (!strcmp(name, "vkCmdPipelineBarrier2")) return (PFN_vkVoidFunction)mock_barrier2;
    if (!strcmp(name, "vkCmdBeginVideoCodingKHR")) return (PFN_vkVoidFunction)mock_begin_coding;
    if (!strcmp(name, "vkCmdControlVideoCodingKHR")) return (PFN_vkVoidFunction)mock_control_coding;
    if (!strcmp(name, "vkCmdDecodeVideoKHR")) return (PFN_vkVoidFunction)mock_decode_video;
    if (!strcmp(name, "vkCmdEncodeVideoKHR")) return (PFN_vkVoidFunction)mock_encode_video;
    if (!strcmp(name, "vkCmdBeginQuery")) return (PFN_vkVoidFunction)mock_begin_query;
    if (!strcmp(name, "vkCmdEndQuery")) return (PFN_vkVoidFunction)mock_end_query;
    if (!strcmp(name, "vkCmdEndVideoCodingKHR")) return (PFN_vkVoidFunction)mock_end_coding;
    if (!strcmp(name, "vkWaitSemaphores")) return (PFN_vkVoidFunction)mock_wait_semaphores;
    return NULL;
}

static struct garnet_video_device make_mock_device(void) {
    return (struct garnet_video_device){
        .instance = (VkInstance)(uintptr_t)1,
        .physicalDevice = (VkPhysicalDevice)(uintptr_t)2,
        .device = (VkDevice)(uintptr_t)3,
        .videoQueue = (VkQueue)(uintptr_t)4,
        .graphicsQueue = (VkQueue)(uintptr_t)5,
        .videoFamily = 1,
        .graphicsFamily = 0,
        .submit = mock_queue_submit,
        .getInstanceProcAddr = mock_inst_proc,
        .getDeviceProcAddr = mock_dev_proc,
    };
}

/* ---------- 1. H.264 VUI HRD, Scaling Lists, Multi-SPS/PPS ---------- */

static void write_h264_hrd(struct bit_writer *w, uint32_t cpbCntMinus1) {
    bw_ue(w, cpbCntMinus1);
    bw_put(w, 4, 4); /* bit_rate_scale */
    bw_put(w, 3, 4); /* cpb_size_scale */
    for (uint32_t i = 0; i <= cpbCntMinus1; ++i) {
        bw_ue(w, 1000u + i); /* bit_rate_value_minus1 */
        bw_ue(w, 2000u + i); /* cpb_size_value_minus1 */
        bw_put(w, i & 1u, 1); /* cbr_flag */
    }
    bw_put(w, 23, 5); /* initial_cpb_removal_delay_length_minus1 */
    bw_put(w, 23, 5); /* cpb_removal_delay_length_minus1 */
    bw_put(w, 23, 5); /* dpb_output_delay_length_minus1 */
    bw_put(w, 24, 5); /* time_offset_length */
}

static size_t build_h264_sps(uint8_t *out, size_t cap, uint32_t spsId, uint32_t widthMbs, uint32_t heightMbs,
                             uint32_t maxRefs, bool withScaling, bool withHrd) {
    struct bit_writer w = {0};
    bw_put(&w, 100, 8); /* High profile */
    bw_put(&w, 0, 8);   /* constraint flags */
    bw_put(&w, 40, 8);  /* level 4.0 */
    bw_ue(&w, spsId);
    bw_ue(&w, 1); /* chroma_format_idc = 4:2:0 */
    bw_ue(&w, 0); /* bit_depth_luma_minus8 */
    bw_ue(&w, 0); /* bit_depth_chroma_minus8 */
    bw_put(&w, 0, 1); /* qpprime_y_zero_transform_bypass_flag */
    bw_put(&w, withScaling ? 1 : 0, 1); /* seq_scaling_matrix_present_flag */
    if (withScaling) {
        /* List 0 (4x4 Intra): custom [10, 12, 12, ...], delta = +2, +2, 0..0 */
        bw_put(&w, 1, 1);
        bw_se(&w, 2);  /* 8 + 2 = 10 */
        bw_se(&w, 2);  /* 10 + 2 = 12 */
        for (int j = 2; j < 16; ++j) bw_se(&w, 0);
        /* List 1 (4x4 Intra): absent -> Rule A copies List 0 */
        bw_put(&w, 0, 1);
        /* List 2 (4x4 Intra): absent -> Rule A copies List 1 (= List 0) */
        bw_put(&w, 0, 1);
        /* List 3 (4x4 Inter): present with useDefault (delta = -8 -> 0 at j=0) */
        bw_put(&w, 1, 1);
        bw_se(&w, -8);
        /* List 4 (4x4 Inter): absent -> Rule A copies List 3 (Default_4x4_Inter) */
        bw_put(&w, 0, 1);
        /* List 5 (4x4 Inter): absent -> Rule A copies List 4 */
        bw_put(&w, 0, 1);
        /* List 6 (8x8 Intra): custom [20, 21, 21, ...] */
        bw_put(&w, 1, 1);
        bw_se(&w, 12); /* 8 + 12 = 20 */
        bw_se(&w, 1);  /* 20 + 1 = 21 */
        for (int j = 2; j < 64; ++j) bw_se(&w, 0);
        /* List 7 (8x8 Inter): absent -> Rule A uses Default_8x8_Inter */
        bw_put(&w, 0, 1);
    }
    bw_ue(&w, 0); /* log2_max_frame_num_minus4 */
    bw_ue(&w, 0); /* pic_order_cnt_type */
    bw_ue(&w, 0); /* log2_max_pic_order_cnt_lsb_minus4 */
    bw_ue(&w, maxRefs);
    bw_put(&w, 0, 1); /* gaps_in_frame_num_value_allowed_flag */
    bw_ue(&w, widthMbs - 1u);
    bw_ue(&w, heightMbs - 1u);
    bw_put(&w, 1, 1); /* frame_mbs_only_flag */
    bw_put(&w, 1, 1); /* direct_8x8_inference_flag */
    bw_put(&w, 0, 1); /* frame_cropping_flag */
    bw_put(&w, withHrd ? 1 : 0, 1); /* vui_parameters_present_flag */
    if (withHrd) {
        bw_put(&w, 0, 1); /* aspect_ratio_info_present_flag */
        bw_put(&w, 0, 1); /* overscan_info_present_flag */
        bw_put(&w, 1, 1); /* video_signal_type_present_flag */
        bw_put(&w, 5, 3); /* video_format = Unspecified */
        bw_put(&w, 1, 1); /* video_full_range_flag = 1 */
        bw_put(&w, 1, 1); /* colour_description_present_flag */
        bw_put(&w, 1, 8); /* colour_primaries = BT.709 */
        bw_put(&w, 1, 8); /* transfer_characteristics = BT.709 */
        bw_put(&w, 1, 8); /* matrix_coefficients = BT.709 */
        bw_put(&w, 0, 1); /* chroma_loc_info_present_flag */
        bw_put(&w, 1, 1); /* timing_info_present_flag */
        bw_put(&w, 1001, 32);
        bw_put(&w, 60000, 32);
        bw_put(&w, 1, 1); /* fixed_frame_rate_flag */
        bw_put(&w, 1, 1); /* nal_hrd_parameters_present_flag */
        write_h264_hrd(&w, 1);
        bw_put(&w, 1, 1); /* vcl_hrd_parameters_present_flag */
        write_h264_hrd(&w, 0);
        bw_put(&w, 1, 1); /* low_delay_hrd_flag */
        bw_put(&w, 1, 1); /* pic_struct_present_flag */
        bw_put(&w, 1, 1); /* bitstream_restriction_flag */
        bw_put(&w, 1, 1); /* motion_vectors_over_pic_boundaries_flag */
        bw_ue(&w, 0); /* max_bytes_per_pic_denom */
        bw_ue(&w, 0); /* max_bits_per_mb_denom */
        bw_ue(&w, 11); /* log2_max_mv_length_horizontal */
        bw_ue(&w, 11); /* log2_max_mv_length_vertical */
        bw_ue(&w, 2); /* max_num_reorder_frames */
        bw_ue(&w, 4); /* max_dec_frame_buffering */
    }
    bw_rbsp_trailing(&w);
    const uint8_t hdr = 0x67;
    return rbsp_to_ebsp(w.data, w.bits / 8, out, cap, &hdr, 1);
}

static size_t build_h264_pps(uint8_t *out, size_t cap, uint32_t ppsId, uint32_t spsId, bool withScaling) {
    struct bit_writer w = {0};
    bw_ue(&w, ppsId);
    bw_ue(&w, spsId);
    bw_put(&w, 1, 1); /* entropy_coding_mode_flag (CABAC) */
    bw_put(&w, 0, 1); /* bottom_field_pic_order_in_frame_present_flag */
    bw_ue(&w, 0); /* num_slice_groups_minus1 */
    bw_ue(&w, 0); /* num_ref_idx_l0_default_active_minus1 */
    bw_ue(&w, 0); /* num_ref_idx_l1_default_active_minus1 */
    bw_put(&w, 0, 1); /* weighted_pred_flag */
    bw_put(&w, 0, 2); /* weighted_bipred_idc */
    bw_se(&w, 0); /* pic_init_qp_minus26 */
    bw_se(&w, 0); /* pic_init_qs_minus26 */
    bw_se(&w, 0); /* chroma_qp_index_offset */
    bw_put(&w, 1, 1); /* deblocking_filter_control_present_flag */
    bw_put(&w, 0, 1); /* constrained_intra_pred_flag */
    bw_put(&w, 0, 1); /* redundant_pic_cnt_present_flag */
    if (withScaling) {
        bw_put(&w, 1, 1); /* transform_8x8_mode_flag */
        bw_put(&w, 1, 1); /* pic_scaling_matrix_present_flag */
        /* List 0 absent -> Rule B copies SPS List 0 ([10, 12, ...]) */
        bw_put(&w, 0, 1);
        /* List 1 present -> custom [30, 30, ...] */
        bw_put(&w, 1, 1);
        bw_se(&w, 22);
        for (int j = 1; j < 16; ++j) bw_se(&w, 0);
        /* Lists 2..5 absent */
        for (int i = 2; i < 6; ++i) bw_put(&w, 0, 1);
        /* List 6 (8x8 Intra) absent -> Rule B copies SPS List 6 ([20, 21, ...]) */
        bw_put(&w, 0, 1);
        /* List 7 (8x8 Inter) present -> custom [40, 40, ...] */
        bw_put(&w, 1, 1);
        bw_se(&w, 32);
        for (int j = 1; j < 64; ++j) bw_se(&w, 0);
        bw_se(&w, 0); /* second_chroma_qp_index_offset */
    }
    bw_rbsp_trailing(&w);
    const uint8_t hdr = 0x68;
    return rbsp_to_ebsp(w.data, w.bits / 8, out, cap, &hdr, 1);
}

static size_t build_h264_idr_slice(uint8_t *out, size_t cap, uint32_t ppsId, uint32_t idrPicId) {
    struct bit_writer w = {0};
    bw_ue(&w, 0); /* first_mb_in_slice */
    bw_ue(&w, 7); /* slice_type = I (7) */
    bw_ue(&w, ppsId);
    bw_put(&w, 0, 4); /* frame_num */
    bw_ue(&w, idrPicId);
    bw_put(&w, 0, 4); /* pic_order_cnt_lsb */
    bw_put(&w, 0, 1); /* no_output_of_prior_pics_flag */
    bw_put(&w, 0, 1); /* long_term_reference_flag */
    bw_se(&w, 0); /* slice_qp_delta */
    bw_rbsp_trailing(&w);
    const uint8_t hdr = 0x65;
    return rbsp_to_ebsp(w.data, w.bits / 8, out, cap, &hdr, 1);
}

static void test_h264_vui_hrd_and_scaling(void) {
    uint8_t sps[512], pps[512];
    const size_t spsLen = build_h264_sps(sps, sizeof(sps), 0, 40, 23, 2, true, true);
    const size_t ppsLen = build_h264_pps(pps, sizeof(pps), 0, 0, true);

    struct garnet_vt_h264_parameters params;
    assert(garnet_vt_h264_parameters_init(&params, sps, spsLen, pps, ppsLen) == VK_SUCCESS);

    /* VUI HRD + bitstream_restriction parsed accurately */
    assert(params.sps.flags.vui_parameters_present_flag == 1);
    assert(params.vui.flags.video_full_range_flag == 1);
    assert(params.vui.flags.bitstream_restriction_flag == 1);
    assert(params.vui.max_num_reorder_frames == 2);
    assert(params.vui.max_dec_frame_buffering == 4);

    /* SPS scaling lists + Rule A fallbacks */
    assert(params.sps.flags.seq_scaling_matrix_present_flag == 1);
    assert(params.sps.pScalingLists != NULL);
    assert(params.sps.pScalingLists->ScalingList4x4[0][0] == 10);
    assert(params.sps.pScalingLists->ScalingList4x4[0][1] == 12);
    assert(params.sps.pScalingLists->ScalingList4x4[1][0] == 10); /* Rule A: copy list 0 */
    assert(params.sps.pScalingLists->ScalingList4x4[3][0] == 10); /* Table 7-3 Default_4x4_Inter[0] == 10 */
    assert(params.sps.pScalingLists->ScalingList4x4[3][15] == 34); /* Table 7-3 Default_4x4_Inter[15] == 34 */
    assert(params.sps.pScalingLists->ScalingList4x4[4][15] == 34); /* Rule A: copy list 3 */
    assert(params.sps.pScalingLists->ScalingList8x8[0][0] == 20);
    assert(params.sps.pScalingLists->ScalingList8x8[0][1] == 21);
    assert(params.sps.pScalingLists->ScalingList8x8[1][0] == 9);  /* Table 7-4 Default_8x8_Inter[0] == 9 */

    /* PPS scaling lists + Rule B fallbacks */
    assert(params.pps.flags.pic_scaling_matrix_present_flag == 1);
    assert(params.pps.pScalingLists != NULL);
    assert(params.pps.pScalingLists->ScalingList4x4[0][0] == 10); /* Rule B: from SPS list 0 */
    assert(params.pps.pScalingLists->ScalingList4x4[1][0] == 30); /* Custom PPS list 1 */
    assert(params.pps.pScalingLists->ScalingList4x4[2][0] == 30); /* Rule B: copy PPS list 1 */
    assert(params.pps.pScalingLists->ScalingList8x8[0][0] == 20); /* Rule B: from SPS list 6 */
    assert(params.pps.pScalingLists->ScalingList8x8[1][0] == 40); /* Custom PPS list 7 */

    /* Truncated HRD SPS fails closed */
    assert(garnet_vt_h264_parameters_init(&params, sps, spsLen - 6, pps, ppsLen) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
    /* Truncated PPS scaling list fails closed */
    assert(garnet_vt_h264_parameters_init(&params, sps, spsLen, pps, ppsLen - 4) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
}

static void test_h264_multi_sps_pps(void) {
    uint8_t sps0[256], sps3[256], pps1[256], pps5[256], ppsBad[256];
    const size_t sps0Len = build_h264_sps(sps0, sizeof(sps0), 0, 40, 23, 2, false, false);
    const size_t sps3Len = build_h264_sps(sps3, sizeof(sps3), 3, 80, 45, 4, false, false);
    const size_t pps1Len = build_h264_pps(pps1, sizeof(pps1), 1, 0, false);
    const size_t pps5Len = build_h264_pps(pps5, sizeof(pps5), 5, 3, false);
    const size_t ppsBadLen = build_h264_pps(ppsBad, sizeof(ppsBad), 6, 9, false);

    const uint8_t *spsNals[] = { sps0, sps3 };
    const size_t spsSizes[] = { sps0Len, sps3Len };
    const uint8_t *ppsNals[] = { pps1, pps5 };
    const size_t ppsSizes[] = { pps1Len, pps5Len };

    struct garnet_vt_h264_parameters params;
    assert(garnet_vt_h264_parameters_init_many(&params, spsNals, spsSizes, 2, ppsNals, ppsSizes, 2) == VK_SUCCESS);
    assert(params.spsCount == 2 && params.ppsCount == 2);
    assert(garnet_vt_h264_find_sps(&params, 3) != NULL &&
           garnet_vt_h264_find_sps(&params, 3)->pic_width_in_mbs_minus1 == 79);
    assert(garnet_vt_h264_find_pps(&params, 5) != NULL &&
           garnet_vt_h264_find_pps(&params, 5)->seq_parameter_set_id == 3);
    assert(garnet_vt_h264_find_sps(&params, 9) == NULL);

    /* Duplicate SPS ID rejected fail-closed */
    const uint8_t *dupSps[] = { sps0, sps0 };
    const size_t dupSpsSizes[] = { sps0Len, sps0Len };
    assert(garnet_vt_h264_parameters_init_many(&params, dupSps, dupSpsSizes, 2, ppsNals, ppsSizes, 1) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
    /* PPS referencing missing SPS rejected fail-closed */
    const uint8_t *badPps[] = { ppsBad };
    const size_t badPpsSizes[] = { ppsBadLen };
    assert(garnet_vt_h264_parameters_init_many(&params, spsNals, spsSizes, 2, badPps, badPpsSizes, 1) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    /* Session takes max extent (1280x720) and max DPB slots (4+1=5) across SPSes */
    assert(garnet_vt_h264_parameters_init_many(&params, spsNals, spsSizes, 2, ppsNals, ppsSizes, 2) == VK_SUCCESS);
    mock_reset();
    const struct garnet_video_device dev = make_mock_device();
    struct garnet_vt_session session;
    assert(garnet_vt_h264_decode_session(&dev, &params, &session) == VK_SUCCESS);
    assert(mock.lastSessionExtent.width == 1280 && mock.lastSessionExtent.height == 720 &&
           mock.lastSessionDpbSlots == 5);

    /* Decode slice selecting pps_id=5 -> sps_id=3 */
    uint8_t slice[256] = {0};
    slice[0] = 0; slice[1] = 0; slice[2] = 0; slice[3] = 1;
    const size_t nalLen = build_h264_idr_slice(slice + 4, sizeof(slice) - 4, 5, 1);
    uint8_t bsBuf[512] = {0};
    memcpy(bsBuf, slice, 4 + nalLen);
    const struct garnet_vt_bitstream bs = { .buffer = (VkBuffer)(uintptr_t)9, .mapping = bsBuf, .bytes = sizeof(bsBuf) };
    const VkVideoPictureResourceInfoKHR dst = { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
        .codedExtent = {1280, 720}, .imageViewBinding = (VkImageView)(uintptr_t)10 };
    VkVideoPictureResourceInfoKHR slots[17];
    for (int i = 0; i < 17; ++i) slots[i] = dst;
    struct garnet_vt_h264_dpb dpb = {0}, next = {0};
    const uint32_t offset = 0;
    assert(garnet_vt_record_h264(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)11, &bs, 4 + nalLen,
                                 &offset, 1, &dst, slots, &dpb, &next) == VK_SUCCESS);
    assert(mock.hasLastH264Pic && mock.lastH264Pic.seq_parameter_set_id == 3 &&
           mock.lastH264Pic.pic_parameter_set_id == 5);

    /* Slice referencing unknown PPS ID fails closed */
    const size_t badNalLen = build_h264_idr_slice(slice + 4, sizeof(slice) - 4, 7, 2);
    memcpy(bsBuf, slice, 4 + badNalLen);
    assert(garnet_vt_record_h264(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)11, &bs, 4 + badNalLen,
                                 &offset, 1, &dst, slots, &dpb, &next) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    garnet_vt_destroy_session(&dev, &session);
    assert(!mock.liveSessions && !mock.liveParams && !mock.liveMemories);
}

/* ---------- 2. HEVC HRD, Scaling Lists, LTR, Multi-VPS/SPS/PPS ---------- */

static void write_hevc_ptl(struct bit_writer *w, uint32_t profileIdc) {
    bw_put(w, 0, 2); /* general_profile_space */
    bw_put(w, 0, 1); /* general_tier_flag */
    bw_put(w, profileIdc, 5);
    bw_put(w, 1u << (31u - profileIdc), 32); /* compatibility flags */
    bw_put(w, 1, 1); /* progressive */
    bw_put(w, 0, 1); /* interlaced */
    bw_put(w, 1, 1); /* non_packed */
    bw_put(w, 1, 1); /* frame_only */
    bw_put(w, 0, 32);
    bw_put(w, 0, 12); /* 44 reserved zero bits */
    bw_put(w, 120, 8); /* level 4.0 */
}

static void write_hevc_hrd(struct bit_writer *w, bool commonInfPresent, uint32_t maxSubLayersMinus1) {
    bool nalPresent = false, vclPresent = false, subPic = false;
    if (commonInfPresent) {
        nalPresent = true;
        vclPresent = true;
        subPic = true;
        bw_put(w, 1, 1); /* nal_hrd_parameters_present_flag */
        bw_put(w, 1, 1); /* vcl_hrd_parameters_present_flag */
        bw_put(w, 1, 1); /* sub_pic_hrd_params_present_flag */
        bw_put(w, 1, 8); /* tick_divisor_minus2 */
        bw_put(w, 4, 5); /* du_cpb_removal_delay_increment_length_minus1 */
        bw_put(w, 0, 1); /* sub_pic_cpb_params_in_pic_timing_sei_flag */
        bw_put(w, 4, 5); /* dpb_output_delay_du_length_minus1 */
        bw_put(w, 2, 4); /* bit_rate_scale */
        bw_put(w, 3, 4); /* cpb_size_scale */
        bw_put(w, 1, 4); /* cpb_size_du_scale */
        bw_put(w, 23, 5); /* initial_cpb_removal_delay_length_minus1 */
        bw_put(w, 23, 5); /* au_cpb_removal_delay_length_minus1 */
        bw_put(w, 23, 5); /* dpb_output_delay_length_minus1 */
    }
    for (uint32_t i = 0; i <= maxSubLayersMinus1; ++i) {
        bw_put(w, 1, 1); /* fixed_pic_rate_general_flag */
        bw_ue(w, 0);     /* elemental_duration_in_tc_minus1 */
        bw_ue(w, 1);     /* cpb_cnt_minus1 = 1 (2 entries) */
        for (int which = 0; which < 2; ++which) {
            if ((which == 0 && !nalPresent) || (which == 1 && !vclPresent)) continue;
            for (int c = 0; c <= 1; ++c) {
                bw_ue(w, 500u + (uint32_t)c);
                bw_ue(w, 1000u + (uint32_t)c);
                if (subPic) {
                    bw_ue(w, 250u + (uint32_t)c);
                    bw_ue(w, 500u + (uint32_t)c);
                }
                bw_put(w, 0, 1); /* cbr_flag */
            }
        }
    }
}

static size_t build_hevc_vps(uint8_t *out, size_t cap, uint32_t vpsId, bool withHrd) {
    struct bit_writer w = {0};
    bw_put(&w, vpsId, 4);
    bw_put(&w, 3, 2); /* base_layer_internal + available */
    bw_put(&w, 0, 6); /* max_layers_minus1 */
    bw_put(&w, 0, 3); /* max_sub_layers_minus1 */
    bw_put(&w, 1, 1); /* temporal_id_nesting */
    bw_put(&w, 0xffff, 16);
    write_hevc_ptl(&w, 1);
    bw_put(&w, 0, 1); /* sub_layer_ordering_info_present */
    bw_ue(&w, 3); /* max_dec_pic_buffering_minus1 */
    bw_ue(&w, 0); /* max_num_reorder_pics */
    bw_ue(&w, 0); /* max_latency_increase_plus1 */
    bw_put(&w, 0, 6); /* max_layer_id */
    bw_ue(&w, 0); /* num_layer_sets_minus1 */
    bw_put(&w, withHrd ? 1 : 0, 1); /* vps_timing_info_present_flag */
    if (withHrd) {
        bw_put(&w, 1001, 32);
        bw_put(&w, 60000, 32);
        bw_put(&w, 0, 1); /* vps_poc_proportional_to_timing_flag */
        bw_ue(&w, 1); /* vps_num_hrd_parameters */
        bw_ue(&w, 0); /* hrd_layer_set_idx[0] */
        write_hevc_hrd(&w, true, 0);
    }
    bw_put(&w, 0, 1); /* vps_extension_flag */
    bw_rbsp_trailing(&w);
    const uint8_t hdr[2] = { (32u << 1), 1 };
    return rbsp_to_ebsp(w.data, w.bits / 8, out, cap, hdr, 2);
}

static void write_hevc_scaling_data(struct bit_writer *w, bool badZeroCoef, bool isPps) {
    for (unsigned sizeId = 0; sizeId < 4; ++sizeId) {
        const unsigned step = sizeId == 3 ? 3 : 1;
        for (unsigned matrixId = 0; matrixId < 6; matrixId += step) {
            if (sizeId == 0 && matrixId == 0) {
                bw_put(w, 1, 1); /* pred_mode = explicit */
                bw_se(w, badZeroCoef ? -8 : (isPps ? 17 : 12)); /* 8 + 12 = 20 (or 8 + 17 = 25, or 8 - 8 = 0) */
                for (int i = 1; i < 16; ++i) bw_se(w, 0);
            } else if (sizeId == 0 && matrixId == 1) {
                bw_put(w, 0, 1); /* pred_mode = copy */
                bw_ue(w, 1);     /* delta = 1 -> copy matrix 0 */
            } else if (sizeId == 2 && matrixId == 0) {
                bw_put(w, 1, 1);
                bw_se(w, 12); /* dc_coef_minus8 = 12 -> DC = 20 */
                bw_se(w, 3);  /* first coef = 8 + 3 = 11 */
                for (int i = 1; i < 64; ++i) bw_se(w, 0);
            } else if (sizeId == 3 && matrixId == 3) {
                bw_put(w, 1, 1);
                bw_se(w, 24); /* dc_coef_minus8 = 24 -> DC = 32 */
                bw_se(w, 7);  /* first coef = 8 + 7 = 15 */
                for (int i = 1; i < 64; ++i) bw_se(w, 0);
            } else {
                bw_put(w, 0, 1); /* pred_mode = copy */
                bw_ue(w, 0);     /* delta = 0 -> default */
            }
        }
    }
}

static size_t build_hevc_sps(uint8_t *out, size_t cap, uint32_t vpsId, uint32_t spsId, uint32_t width, uint32_t height,
                             uint32_t bitDepth, bool withScaling, bool badZeroCoef, bool withLtr, bool withVuiHrd) {
    struct bit_writer w = {0};
    bw_put(&w, vpsId, 4);
    bw_put(&w, 0, 3); /* max_sub_layers_minus1 */
    bw_put(&w, 1, 1); /* temporal_id_nesting */
    write_hevc_ptl(&w, bitDepth == 10 ? 2 : 1);
    bw_ue(&w, spsId);
    bw_ue(&w, 1); /* chroma_format_idc = 4:2:0 */
    bw_ue(&w, width);
    bw_ue(&w, height);
    bw_put(&w, 0, 1); /* conformance_window_flag */
    bw_ue(&w, bitDepth - 8u);
    bw_ue(&w, bitDepth - 8u);
    bw_ue(&w, 4); /* log2_max_pic_order_cnt_lsb_minus4 -> MaxPicOrderCntLsb = 256 */
    bw_put(&w, 0, 1); /* sub_layer_ordering_info_present */
    bw_ue(&w, 3); /* max_dec_pic_buffering_minus1 */
    bw_ue(&w, 0);
    bw_ue(&w, 0);
    bw_ue(&w, 0); /* log2_min_luma_coding_block_size_minus3 */
    bw_ue(&w, 3); /* log2_diff_max_min_luma_coding_block_size */
    bw_ue(&w, 0); /* log2_min_luma_transform_block_size_minus2 */
    bw_ue(&w, 3); /* log2_diff_max_min_luma_transform_block_size */
    bw_ue(&w, 2); /* max_transform_hierarchy_depth_inter */
    bw_ue(&w, 2); /* max_transform_hierarchy_depth_intra */
    bw_put(&w, withScaling ? 1 : 0, 1); /* scaling_list_enabled_flag */
    if (withScaling) {
        bw_put(&w, 1, 1); /* sps_scaling_list_data_present_flag */
        write_hevc_scaling_data(&w, badZeroCoef, false);
    }
    bw_put(&w, 1, 1); /* amp_enabled_flag */
    bw_put(&w, 0, 1); /* sample_adaptive_offset_enabled_flag */
    bw_put(&w, 0, 1); /* pcm_enabled_flag */
    bw_ue(&w, 1); /* num_short_term_ref_pic_sets = 1 */
    /* ST RPS[0]: 1 negative pic (-1, used=1) */
    bw_ue(&w, 1); /* num_negative_pics */
    bw_ue(&w, 0); /* num_positive_pics */
    bw_ue(&w, 0); /* delta_poc_s0_minus1[0] = 0 -> -1 */
    bw_put(&w, 1, 1); /* used_by_curr_pic_s0_flag[0] = 1 */
    bw_put(&w, withLtr ? 1 : 0, 1); /* long_term_ref_pics_present_flag */
    if (withLtr) {
        bw_ue(&w, 2); /* num_long_term_ref_pics_sps = 2 */
        bw_put(&w, 0, 8);  /* lt_ref_pic_poc_lsb_sps[0] = 0 */
        bw_put(&w, 1, 1);  /* used_by_curr_pic_lt_sps_flag[0] = 1 */
        bw_put(&w, 10, 8); /* lt_ref_pic_poc_lsb_sps[1] = 10 */
        bw_put(&w, 0, 1);  /* used_by_curr_pic_lt_sps_flag[1] = 0 */
    }
    bw_put(&w, 0, 1); /* sps_temporal_mvp_enabled_flag */
    bw_put(&w, 1, 1); /* strong_intra_smoothing_enabled_flag */
    bw_put(&w, withVuiHrd ? 1 : 0, 1); /* vui_parameters_present_flag */
    if (withVuiHrd) {
        bw_put(&w, 0, 1); /* aspect_ratio */
        bw_put(&w, 0, 1); /* overscan */
        bw_put(&w, 1, 1); /* video_signal_type_present_flag */
        bw_put(&w, 5, 3); /* video_format */
        bw_put(&w, 1, 1); /* video_full_range_flag = 1 */
        bw_put(&w, 0, 1); /* colour_description_present_flag */
        bw_put(&w, 0, 1); /* chroma_loc */
        bw_put(&w, 0, 1); /* neutral_chroma */
        bw_put(&w, 0, 1); /* field_seq */
        bw_put(&w, 0, 1); /* frame_field_info */
        bw_put(&w, 0, 1); /* default_display_window */
        bw_put(&w, 1, 1); /* vui_timing_info_present_flag */
        bw_put(&w, 1001, 32);
        bw_put(&w, 60000, 32);
        bw_put(&w, 0, 1); /* vui_poc_proportional_to_timing_flag */
        bw_put(&w, 1, 1); /* vui_hrd_parameters_present_flag */
        write_hevc_hrd(&w, true, 0);
        bw_put(&w, 1, 1); /* bitstream_restriction_flag */
        bw_put(&w, 0, 1); /* tiles_fixed_structure_flag */
        bw_put(&w, 1, 1); /* motion_vectors_over_pic_boundaries_flag */
        bw_put(&w, 0, 1); /* restricted_ref_pic_lists_flag */
        bw_ue(&w, 0); /* min_spatial_segmentation_idc */
        bw_ue(&w, 0);
        bw_ue(&w, 0);
        bw_ue(&w, 11);
        bw_ue(&w, 11);
    }
    bw_put(&w, 0, 1); /* sps_extension_present_flag */
    bw_rbsp_trailing(&w);
    const uint8_t hdr[2] = { (33u << 1), 1 };
    return rbsp_to_ebsp(w.data, w.bits / 8, out, cap, hdr, 2);
}

static size_t build_hevc_pps(uint8_t *out, size_t cap, uint32_t ppsId, uint32_t spsId, bool withScaling) {
    struct bit_writer w = {0};
    bw_ue(&w, ppsId);
    bw_ue(&w, spsId);
    bw_put(&w, 0, 1); /* dependent_slice_segments_enabled_flag */
    bw_put(&w, 0, 1); /* output_flag_present_flag */
    bw_put(&w, 0, 3); /* num_extra_slice_header_bits */
    bw_put(&w, 0, 1); /* sign_data_hiding_enabled_flag */
    bw_put(&w, 0, 1); /* cabac_init_present_flag */
    bw_ue(&w, 0); /* num_ref_idx_l0_default_active_minus1 */
    bw_ue(&w, 0); /* num_ref_idx_l1_default_active_minus1 */
    bw_se(&w, 0); /* init_qp_minus26 */
    bw_put(&w, 0, 1); /* constrained_intra_pred_flag */
    bw_put(&w, 0, 1); /* transform_skip_enabled_flag */
    bw_put(&w, 0, 1); /* cu_qp_delta_enabled_flag */
    bw_se(&w, 0); /* pps_cb_qp_offset */
    bw_se(&w, 0); /* pps_cr_qp_offset */
    bw_put(&w, 0, 1); /* pps_slice_chroma_qp_offsets_present_flag */
    bw_put(&w, 0, 1); /* weighted_pred_flag */
    bw_put(&w, 0, 1); /* weighted_bipred_flag */
    bw_put(&w, 0, 1); /* transquant_bypass_enabled_flag */
    bw_put(&w, 0, 1); /* tiles_enabled_flag */
    bw_put(&w, 0, 1); /* entropy_coding_sync_enabled_flag */
    bw_put(&w, 1, 1); /* pps_loop_filter_across_slices_enabled_flag */
    bw_put(&w, 0, 1); /* deblocking_filter_control_present_flag */
    bw_put(&w, withScaling ? 1 : 0, 1); /* pps_scaling_list_data_present_flag */
    if (withScaling) write_hevc_scaling_data(&w, false, true);
    bw_put(&w, 0, 1); /* lists_modification_present_flag */
    bw_ue(&w, 0); /* log2_parallel_merge_level_minus2 */
    bw_put(&w, 0, 1); /* slice_segment_header_extension_present_flag */
    bw_put(&w, 0, 1); /* pps_extension_present_flag */
    bw_rbsp_trailing(&w);
    const uint8_t hdr[2] = { (34u << 1), 1 };
    return rbsp_to_ebsp(w.data, w.bits / 8, out, cap, hdr, 2);
}

static size_t build_hevc_slice(uint8_t *out, size_t cap, uint8_t nalType, uint32_t ppsId, uint32_t sliceType,
                               uint32_t pocLsb, bool useStRps0, bool hasLtrFields, uint32_t numLtSps,
                               uint32_t ltSpsIdx0, uint32_t numLtPics, uint32_t ltPicPocLsb0,
                               bool ltPicUsed0, bool ltPicMsbPresent0, uint32_t ltPicMsbCycle0) {
    struct bit_writer w = {0};
    bw_put(&w, 1, 1); /* first_slice_segment_in_pic_flag */
    if (nalType >= 16 && nalType <= 23) bw_put(&w, 0, 1); /* no_output_of_prior_pics_flag */
    bw_ue(&w, ppsId);
    bw_ue(&w, sliceType); /* 2=I, 1=P */
    if (nalType != 19 && nalType != 20) {
        bw_put(&w, pocLsb, 8);
        if (useStRps0) {
            bw_put(&w, 1, 1); /* short_term_ref_pic_set_sps_flag = 1 (uses ST RPS[0], num_st=1 so 0 idx bits) */
        } else {
            bw_put(&w, 0, 1); /* short_term_ref_pic_set_sps_flag = 0 -> inline empty ST RPS */
            bw_put(&w, 0, 1); /* inter_ref_pic_set_prediction_flag = 0 */
            bw_ue(&w, 0);     /* num_negative_pics = 0 */
            bw_ue(&w, 0);     /* num_positive_pics = 0 */
        }
        if (hasLtrFields) {
            bw_ue(&w, numLtSps);
            bw_ue(&w, numLtPics);
            for (uint32_t i = 0; i < numLtSps; ++i) {
                bw_put(&w, ltSpsIdx0, 1); /* log2(2)=1 bit for 2 SPS LTRs */
                bw_put(&w, 0, 1); /* delta_poc_msb_present_flag */
            }
            for (uint32_t i = 0; i < numLtPics; ++i) {
                bw_put(&w, ltPicPocLsb0, 8);
                bw_put(&w, ltPicUsed0 ? 1 : 0, 1);
                bw_put(&w, ltPicMsbPresent0 ? 1 : 0, 1);
                if (ltPicMsbPresent0) bw_ue(&w, ltPicMsbCycle0);
            }
        }
    }
    bw_rbsp_trailing(&w);
    const uint8_t hdr[2] = { (uint8_t)(nalType << 1), 1 };
    return rbsp_to_ebsp(w.data, w.bits / 8, out, cap, hdr, 2);
}

static void test_hevc_hrd_and_scaling(void) {
    uint8_t vps[512], sps[512], pps[512], spsBad[512], spsNoScale[512];
    const size_t vpsLen = build_hevc_vps(vps, sizeof(vps), 0, true);
    const size_t spsLen = build_hevc_sps(sps, sizeof(sps), 0, 0, 640, 360, 8, true, false, false, true);
    const size_t ppsLen = build_hevc_pps(pps, sizeof(pps), 0, 0, true);
    const size_t spsBadLen = build_hevc_sps(spsBad, sizeof(spsBad), 0, 0, 640, 360, 8, true, true, false, false);
    const size_t spsNoScaleLen = build_hevc_sps(spsNoScale, sizeof(spsNoScale), 0, 0, 640, 360, 8, false, false, false, false);

    const uint8_t *nals[3] = { vps, sps, pps };
    const size_t sizes[3] = { vpsLen, spsLen, ppsLen };
    struct garnet_vt_h265_parameters params;
    assert(garnet_vt_h265_parameters_init(&params, nals, sizes) == VK_SUCCESS);
    assert(params.fullRange);
    assert(params.sps.flags.scaling_list_enabled_flag == 1);
    assert(params.sps.flags.sps_scaling_list_data_present_flag == 1);
    assert(params.sps.pScalingLists != NULL);
    assert(params.sps.pScalingLists->ScalingList4x4[0][0] == 20);
    assert(params.sps.pScalingLists->ScalingList4x4[1][0] == 20); /* delta=1 copied matrix 0 */
    assert(params.sps.pScalingLists->ScalingList4x4[2][0] == 16); /* default 4x4 = 16 */
    assert(params.sps.pScalingLists->ScalingListDCCoef16x16[0] == 20);
    assert(params.sps.pScalingLists->ScalingList16x16[0][0] == 23); /* nextCoef starts at dc_coef (20) + 3 = 23 */
    assert(params.sps.pScalingLists->ScalingListDCCoef32x32[0] == 16); /* default DC */
    assert(params.sps.pScalingLists->ScalingList32x32[0][0] == 16);    /* Table 7-6 Default 8x8 Intra[0] */
    assert(params.sps.pScalingLists->ScalingListDCCoef32x32[1] == 32); /* matrixId=3 -> slot 1 */
    assert(params.sps.pScalingLists->ScalingList32x32[1][0] == 39);    /* nextCoef starts at dc_coef (32) + 7 = 39 */
    assert(params.pps.flags.pps_scaling_list_data_present_flag == 1);
    assert(params.pps.pScalingLists != NULL);
    assert(params.pps.pScalingLists->ScalingList4x4[0][0] == 25);

    /* Zero scaling coef (out of 1..255) rejected fail-closed */
    const uint8_t *badZero[3] = { vps, spsBad, pps };
    const size_t badZeroSz[3] = { vpsLen, spsBadLen, ppsLen };
    assert(garnet_vt_h265_parameters_init(&params, badZero, badZeroSz) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    /* PPS scaling list when SPS has scaling_list_enabled_flag==0 rejected fail-closed */
    const uint8_t *badPpsScale[3] = { vps, spsNoScale, pps };
    const size_t badPpsScaleSz[3] = { vpsLen, spsNoScaleLen, ppsLen };
    assert(garnet_vt_h265_parameters_init(&params, badPpsScale, badPpsScaleSz) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    /* Truncated VPS HRD and SPS VUI HRD fail closed */
    const size_t truncVpsSz[3] = { vpsLen - 5, spsLen, ppsLen };
    assert(garnet_vt_h265_parameters_init(&params, nals, truncVpsSz) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
    const size_t truncSpsSz[3] = { vpsLen, spsLen - 5, ppsLen };
    assert(garnet_vt_h265_parameters_init(&params, nals, truncSpsSz) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    /* HEVC Main Still Picture (profile_idc = 3) with default Table 7-6 scaling lists (HEIC thumbnail path). */
    static const uint8_t stillVps[] = {
        0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x03, 0x70, 0x00, 0x00, 0x03, 0x00,
        0xb0, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x3f, 0x70, 0x24,
    };
    static const uint8_t stillSps[] = {
        0x42, 0x01, 0x01, 0x03, 0x70, 0x00, 0x00, 0x03, 0x00, 0xb0, 0x00, 0x00,
        0x03, 0x00, 0x00, 0x03, 0x00, 0x3f, 0xa0, 0x0b, 0x88, 0x05, 0xc7, 0x3c,
        0xf8, 0x87, 0xb9, 0x16, 0x55, 0x37, 0x02, 0x02, 0x06, 0x00, 0x80,
    };
    static const uint8_t stillPps[] = {
        0x44, 0x01, 0xc0, 0x60, 0xac, 0xb2, 0x11, 0x14, 0xd9,
    };
    const uint8_t *stillNals[3] = { stillVps, stillSps, stillPps };
    const size_t stillSizes[3] = { sizeof(stillVps), sizeof(stillSps), sizeof(stillPps) };
    assert(garnet_vt_h265_parameters_init(&params, stillNals, stillSizes) == VK_SUCCESS);
    assert(params.spsProfiles[0].general_profile_idc == STD_VIDEO_H265_PROFILE_IDC_MAIN_STILL_PICTURE);
    assert(params.sps.flags.scaling_list_enabled_flag == 1 &&
           params.sps.flags.sps_scaling_list_data_present_flag == 0 &&
           params.sps.pScalingLists == NULL);
    assert(params.sps.pic_width_in_luma_samples == 368 && params.sps.pic_height_in_luma_samples == 368);
    mock_reset();
    const struct garnet_video_device stillDev = make_mock_device();
    struct garnet_vt_session stillSession = {0};
    assert(garnet_vt_h265_decode_session(&stillDev, &params, &stillSession) == VK_SUCCESS);
    assert(mock.lastSessionExtent.width == 368 && mock.lastSessionExtent.height == 368);
    garnet_vt_destroy_session(&stillDev, &stillSession);

    /* Fail closed: Main Still Picture (profile_idc = 3) with 10-bit depth is invalid per ITU-T H.265. */
    struct bit_writer badStillW = {0};
    bw_put(&badStillW, 0, 4);
    bw_put(&badStillW, 0, 3);
    bw_put(&badStillW, 1, 1);
    write_hevc_ptl(&badStillW, 3);
    bw_ue(&badStillW, 0);
    bw_ue(&badStillW, 1);
    bw_ue(&badStillW, 368);
    bw_ue(&badStillW, 368);
    bw_put(&badStillW, 0, 1);
    bw_ue(&badStillW, 2); /* 10-bit luma */
    bw_ue(&badStillW, 2); /* 10-bit chroma */
    bw_rbsp_trailing(&badStillW);
    uint8_t badStillSps[256];
    const uint8_t spsHdr[2] = { (33u << 1), 1 };
    const size_t badStillLen = rbsp_to_ebsp(badStillW.data, badStillW.bits / 8, badStillSps, sizeof(badStillSps), spsHdr, 2);
    const uint8_t *badStillNals[3] = { stillVps, badStillSps, stillPps };
    const size_t badStillSz[3] = { sizeof(stillVps), badStillLen, sizeof(stillPps) };
    assert(garnet_vt_h265_parameters_init(&params, badStillNals, badStillSz) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
}

static void test_hevc_ltr_and_multi_param_sets(void) {
    uint8_t vps0[256], vps1[256], sps0[256], sps2[256], sps10[256], pps0[256], pps4[256];
    const size_t vps0Len = build_hevc_vps(vps0, sizeof(vps0), 0, false);
    const size_t vps1Len = build_hevc_vps(vps1, sizeof(vps1), 1, false);
    const size_t sps0Len = build_hevc_sps(sps0, sizeof(sps0), 0, 0, 640, 360, 8, false, false, true, false);
    const size_t sps2Len = build_hevc_sps(sps2, sizeof(sps2), 1, 2, 1920, 1080, 8, false, false, true, false);
    const size_t sps10Len = build_hevc_sps(sps10, sizeof(sps10), 1, 3, 1920, 1080, 10, false, false, false, false);
    const size_t pps0Len = build_hevc_pps(pps0, sizeof(pps0), 0, 0, false);
    const size_t pps4Len = build_hevc_pps(pps4, sizeof(pps4), 4, 2, false);

    const uint8_t *vpsNals[] = { vps0, vps1 };
    const size_t vpsSizes[] = { vps0Len, vps1Len };
    const uint8_t *spsNals[] = { sps0, sps2 };
    const size_t spsSizes[] = { sps0Len, sps2Len };
    const uint8_t *ppsNals[] = { pps0, pps4 };
    const size_t ppsSizes[] = { pps0Len, pps4Len };

    /* Mixed bit depth across SPSes rejected fail-closed */
    struct garnet_vt_h265_parameters params;
    const uint8_t *mixSps[] = { sps0, sps10 };
    const size_t mixSpsSz[] = { sps0Len, sps10Len };
    assert(garnet_vt_h265_parameters_init_many(&params, vpsNals, vpsSizes, 2, mixSps, mixSpsSz, 2, ppsNals, ppsSizes, 1) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    /* Multi VPS/SPS/PPS with LTR */
    assert(garnet_vt_h265_parameters_init_many(&params, vpsNals, vpsSizes, 2, spsNals, spsSizes, 2, ppsNals, ppsSizes, 2) ==
           VK_SUCCESS);
    assert(params.vpsCount == 2 && params.spsCount == 2 && params.ppsCount == 2);
    const StdVideoH265SequenceParameterSet *foundSps2 = garnet_vt_h265_find_sps(&params, 2);
    assert(foundSps2 && foundSps2->flags.long_term_ref_pics_present_flag == 1 && foundSps2->pLongTermRefPicsSps != NULL);
    assert(foundSps2->num_long_term_ref_pics_sps == 2 &&
           foundSps2->pLongTermRefPicsSps->lt_ref_pic_poc_lsb_sps[0] == 0 &&
           foundSps2->pLongTermRefPicsSps->lt_ref_pic_poc_lsb_sps[1] == 10 &&
           foundSps2->pLongTermRefPicsSps->used_by_curr_pic_lt_sps_flag == 1);

    mock_reset();
    const struct garnet_video_device dev = make_mock_device();
    struct garnet_vt_session session;
    assert(garnet_vt_h265_decode_session(&dev, &params, &session) == VK_SUCCESS);
    assert(mock.lastSessionExtent.width == 1920 && mock.lastSessionExtent.height == 1080);

    uint8_t bsBuf[512] = {0};
    const struct garnet_vt_bitstream bs = { .buffer = (VkBuffer)(uintptr_t)9, .mapping = bsBuf, .bytes = sizeof(bsBuf) };
    const VkVideoPictureResourceInfoKHR dst = { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
        .codedExtent = {1920, 1080}, .imageViewBinding = (VkImageView)(uintptr_t)10 };
    VkVideoPictureResourceInfoKHR slots[16];
    for (int i = 0; i < 16; ++i) slots[i] = dst;
    struct garnet_vt_h265_dpb dpb = {0}, next = {0};
    const uint32_t off = 0;

    /* Frame 0: IDR (POC=0) on pps_id=4 -> sps_id=2 -> vps_id=1 -> slot 0 */
    bsBuf[0] = 0; bsBuf[1] = 0; bsBuf[2] = 0; bsBuf[3] = 1;
    size_t len = build_hevc_slice(bsBuf + 4, sizeof(bsBuf) - 4, 19, 4, 2, 0, false, false, 0, 0, 0, 0, false, false, 0);
    assert(garnet_vt_record_h265(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)12, &bs, 4 + len,
                                 &off, 1, &dst, slots, &dpb, &next) == VK_SUCCESS);
    assert(mock.hasLastH265Pic && mock.lastH265Pic.sps_video_parameter_set_id == 1 &&
           mock.lastH265Pic.pps_seq_parameter_set_id == 2 && mock.lastH265Pic.pps_pic_parameter_set_id == 4);
    dpb = next;

    /* Frame 1: P-slice (POC=1, ST ref to POC=0) -> slot 1 */
    len = build_hevc_slice(bsBuf + 4, sizeof(bsBuf) - 4, 1, 4, 1, 1, true, true, 0, 0, 0, 0, false, false, 0);
    assert(garnet_vt_record_h265(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)12, &bs, 4 + len,
                                 &off, 1, &dst, slots, &dpb, &next) == VK_SUCCESS);
    dpb = next;

    /* Frame 2: P-slice (POC=2, LT-only: SPS LTR idx 0 (POC=0, slot 0) + inline LT (POC=1, slot 1, msb_present=1, cycle=0)) */
    len = build_hevc_slice(bsBuf + 4, sizeof(bsBuf) - 4, 1, 4, 1, 2, false, true, 1, 0, 1, 1, true, true, 0);
    assert(garnet_vt_record_h265(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)12, &bs, 4 + len,
                                 &off, 1, &dst, slots, &dpb, &next) == VK_SUCCESS);
    assert(mock.lastH265Pic.RefPicSetStCurrBefore[0] == 255);
    assert(mock.lastH265Pic.RefPicSetLtCurr[0] == 0 && mock.lastH265Pic.RefPicSetLtCurr[1] == 1 &&
           mock.lastH265Pic.RefPicSetLtCurr[2] == 255);
    assert(mock.lastRefCount == 2);
    assert(mock.lastH265RefInfos[0].flags.used_for_long_term_reference == 1);
    assert(mock.lastH265RefInfos[1].flags.used_for_long_term_reference == 1);

    /* Collision: referencing slot 1 in BOTH ST (POC 2-1=1) and LT (POC=1) fails closed */
    len = build_hevc_slice(bsBuf + 4, sizeof(bsBuf) - 4, 1, 4, 1, 2, true, true, 0, 0, 1, 1, true, false, 0);
    assert(garnet_vt_record_h265(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)12, &bs, 4 + len,
                                 &off, 1, &dst, slots, &dpb, &next) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    /* Missing LT POC (POC=99) fails closed */
    len = build_hevc_slice(bsBuf + 4, sizeof(bsBuf) - 4, 1, 4, 1, 2, false, true, 0, 0, 1, 99, true, false, 0);
    assert(garnet_vt_record_h265(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)12, &bs, 4 + len,
                                 &off, 1, &dst, slots, &dpb, &next) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    /* A BLA picture (type 16) drops the references and reaches the hardware as a CRA slice. */
    len = build_hevc_slice(bsBuf + 4, sizeof(bsBuf) - 4, 16, 4, 2, 9, false, true, 0, 0, 0, 0, false, false, 0);
    assert(garnet_vt_record_h265(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)12, &bs, 4 + len,
                                 &off, 1, &dst, slots, &dpb, &next) == VK_SUCCESS);
    assert(mock.lastRefCount == 0 && next.active == 1u && !next.lastHidden);
    assert(bsBuf[4] == 21u << 1 && bsBuf[5] == 1u);

    garnet_vt_destroy_session(&dev, &session);
    assert(!mock.liveSessions && !mock.liveParams && !mock.liveMemories);
}

/* ---------- 3. VP9 Dynamic Resolution Change ---------- */

static size_t build_vp9_frame(uint8_t *out, size_t cap, bool keyFrame, uint32_t width, uint32_t height,
                              bool showFrame, uint8_t refreshMask, uint8_t ref0, uint8_t ref1, uint8_t ref2) {
    struct bit_writer w = {0};
    bw_put(&w, 2, 2); /* frame_marker = 2 */
    bw_put(&w, 0, 1); /* profile_low_bit */
    bw_put(&w, 0, 1); /* profile_high_bit -> Profile 0 */
    bw_put(&w, 0, 1); /* show_existing_frame = 0 */
    bw_put(&w, keyFrame ? 0 : 1, 1);
    bw_put(&w, showFrame ? 1 : 0, 1);
    bw_put(&w, 0, 1); /* error_resilient_mode */
    if (keyFrame) {
        bw_put(&w, 0x498342, 24);
        bw_put(&w, 1, 3); /* BT_601 */
        bw_put(&w, 0, 1); /* color_range = studio */
        bw_put(&w, width - 1u, 16);
        bw_put(&w, height - 1u, 16);
        bw_put(&w, 0, 1); /* render_and_frame_size_different */
    } else {
        bw_put(&w, 0, 2); /* reset_frame_context */
        bw_put(&w, refreshMask, 8);
        bw_put(&w, ref0, 3); bw_put(&w, 0, 1);
        bw_put(&w, ref1, 3); bw_put(&w, 0, 1);
        bw_put(&w, ref2, 3); bw_put(&w, 0, 1);
        /* frame_size_with_refs: none found -> explicit width/height */
        bw_put(&w, 0, 1); bw_put(&w, 0, 1); bw_put(&w, 0, 1);
        bw_put(&w, width - 1u, 16);
        bw_put(&w, height - 1u, 16);
        bw_put(&w, 0, 1); /* render_and_frame_size_different */
        bw_put(&w, 0, 1); /* allow_high_precision_mv */
        bw_put(&w, 1, 1); /* switchable filter */
    }
    bw_put(&w, 0, 1); /* refresh_frame_context */
    bw_put(&w, 1, 1); /* frame_parallel_decoding_mode */
    bw_put(&w, 0, 2); /* frame_context_idx */
    bw_put(&w, 0, 6); /* loop_filter_level */
    bw_put(&w, 0, 3); /* loop_filter_sharpness */
    bw_put(&w, 0, 1); /* loop_filter_delta_enabled */
    bw_put(&w, 100, 8); /* base_q_idx */
    bw_put(&w, 0, 1); bw_put(&w, 0, 1); bw_put(&w, 0, 1); /* delta_q */
    bw_put(&w, 0, 1); /* segmentation_enabled */
    /* tile_cols_log2: stop immediately at minimum (0) */
    const unsigned sbCols = (width + 63u) / 64u;
    unsigned minC = 0, maxC = 0;
    while ((64u << minC) < sbCols) ++minC;
    while ((sbCols >> (maxC + 1u)) >= 4u) ++maxC;
    if (minC < maxC) bw_put(&w, 0, 1);
    bw_put(&w, 0, 1); /* tile_rows_log2 = 0 */
    bw_put(&w, 2, 16); /* header_size_in_bytes = 2 */
    while (w.bits & 7u) bw_put(&w, 0, 1);
    bw_put(&w, 0xaa, 8); bw_put(&w, 0xbb, 8); /* 2 compressed header bytes */
    bw_put(&w, 0xcc, 8); /* 1 tile byte */
    const size_t bytes = w.bits / 8;
    assert(bytes <= cap);
    memcpy(out, w.data, bytes);
    return bytes;
}

static void test_vp9_dynamic_resize(void) {
    mock_reset();
    const struct garnet_video_device dev = make_mock_device();
    struct garnet_vt_profile profile;
    assert(garnet_vt_init_profile(&profile, 'vp09', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                  VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8, STD_VIDEO_H264_PROFILE_IDC_INVALID, false) ==
           VK_SUCCESS);

    VkExtent2D coded = {640, 360};
    const VkFormat pixel = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    const VkVideoSessionCreateInfoKHR sinfo = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR,
        .queueFamilyIndex = dev.videoFamily, .pVideoProfile = &profile.info,
        .maxCodedExtent = coded, .pictureFormat = pixel, .referencePictureFormat = pixel,
        .maxDpbSlots = STD_VIDEO_VP9_NUM_REF_FRAMES + 1, .maxActiveReferencePictures = 3,
    };
    struct garnet_vt_session session = {0};
    assert(garnet_vt_create_session(&dev, &sinfo, NULL, &session) == VK_SUCCESS);
    session.bitDepth = 8;
    struct garnet_vt_dpb_image dpbImg = {0};
    assert(garnet_vt_create_dpb(&dev, &profile.info, coded, pixel, STD_VIDEO_VP9_NUM_REF_FRAMES + 1, false, &dpbImg) == VK_SUCCESS);
    struct garnet_vt_optimal_image slotImages[STD_VIDEO_VP9_NUM_REF_FRAMES + 1] = {0};
    struct garnet_vt_output_pool outputPool = {0};
    struct garnet_vt_vp9_dpb vp9Dpb = {0}, pending = {0};
    bool initializedDpb = true;

    /* Keyframe upscales from 640x360 -> 1280x720 */
    uint8_t kf1280[128];
    const size_t kf1280Len = build_vp9_frame(kf1280, sizeof(kf1280), true, 1280, 720, true, 0xff, 0, 0, 0);
    struct garnet_vt_vp9_tu_result summary = {0};
    assert(garnet_vt_inspect_vp9_tu(kf1280, kf1280Len, coded, 8, false, &vp9Dpb, &summary) == VK_SUCCESS);
    assert(summary.requiresSessionResize && summary.keyReset &&
           summary.maxFrameExtent.width == 1280 && summary.maxFrameExtent.height == 720 &&
           summary.outputExtent.width == 1280 && summary.outputExtent.height == 720);

    /* OOM during DPB creation rolls back cleanly with zero leaks */
    const VkVideoSessionKHR oldSession = session.handle;
    const VkImage oldDpb = dpbImg.image;
    const unsigned oldMem = mock.liveMemories;
    mock.createImageCalls = 0;
    mock.failCreateImageAt = 1;
    assert(garnet_vt_vp9_resize_session(&dev, &profile, summary.maxFrameExtent, pixel, &session, &dpbImg,
                                        slotImages, &outputPool, &vp9Dpb, &coded, &initializedDpb) ==
           VK_ERROR_OUT_OF_DEVICE_MEMORY);
    assert(session.handle == oldSession && dpbImg.image == oldDpb && coded.width == 640 &&
           initializedDpb && mock.liveMemories == oldMem && mock.liveSessions == 1);
    mock.failCreateImageAt = 0;

    /* Resize succeeds atomically */
    assert(garnet_vt_vp9_resize_session(&dev, &profile, summary.maxFrameExtent, pixel, &session, &dpbImg,
                                        slotImages, &outputPool, &vp9Dpb, &coded, &initializedDpb) == VK_SUCCESS);
    assert(session.handle != oldSession && dpbImg.image != oldDpb && coded.width == 1280 && coded.height == 720 &&
           !initializedDpb && mock.liveSessions == 1 && mock.liveImages == 1);

    /* Allocate slot 0 and 1 at 1280x720, decode keyframe 1280x720 */
    assert(garnet_vt_create_optimal_image(&dev, &profile.info, coded, pixel, true, &slotImages[0]) == VK_SUCCESS);
    assert(garnet_vt_create_optimal_image(&dev, &profile.info, coded, pixel, true, &slotImages[1]) == VK_SUCCESS);
    uint8_t bsBuf[512] = {0};
    const struct garnet_vt_bitstream bs = { .buffer = (VkBuffer)(uintptr_t)9, .mapping = bsBuf, .bytes = sizeof(bsBuf) };
    struct garnet_vt_vp9_tu_result rec = {0};
    assert(garnet_vt_record_vp9_tu(&dev, &session, (VkCommandBuffer)(uintptr_t)12, &bs, kf1280, kf1280Len,
                                   coded, NULL, slotImages, dpbImg.pictures, &vp9Dpb, &pending, NULL, NULL, &rec) == VK_SUCCESS);
    assert(mock.lastDstExtent.width == 1280 && mock.lastDstExtent.height == 720);
    garnet_vt_vp9_dpb_copy(&vp9Dpb, &pending);

    /* Inter-frame dynamic downscale (640x360 <= 1280x720) without session recreate */
    uint8_t inter640[128];
    const size_t inter640Len = build_vp9_frame(inter640, sizeof(inter640), false, 640, 360, true, 1, 0, 0, 0);
    assert(garnet_vt_inspect_vp9_tu(inter640, inter640Len, coded, 8, false, &vp9Dpb, &summary) == VK_SUCCESS);
    assert(!summary.requiresSessionResize && !summary.keyReset &&
           summary.outputExtent.width == 640 && summary.outputExtent.height == 360);
    assert(garnet_vt_record_vp9_tu(&dev, &session, (VkCommandBuffer)(uintptr_t)12, &bs, inter640, inter640Len,
                                   coded, NULL, slotImages, dpbImg.pictures, &vp9Dpb, &pending, NULL, NULL, &rec) == VK_SUCCESS);
    assert(mock.lastDstExtent.width == 640 && mock.lastDstExtent.height == 360 &&
           mock.lastSetupExtent.width == 640 && mock.lastSetupExtent.height == 360 &&
           mock.lastRefCount == 1 && mock.lastRefExtents[0].width == 1280 && mock.lastRefExtents[0].height == 720);

    /* Non-keyframe growth > codedExtent (1920x1080 > 1280x720) fails closed */
    uint8_t inter1920[128];
    const size_t inter1920Len = build_vp9_frame(inter1920, sizeof(inter1920), false, 1920, 1080, true, 1, 0, 0, 0);
    assert(garnet_vt_inspect_vp9_tu(inter1920, inter1920Len, coded, 8, false, &vp9Dpb, &summary) ==
           VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR);

    /* Oversized keyframe > 8192x4352 fails closed */
    uint8_t kfHuge[128];
    const size_t kfHugeLen = build_vp9_frame(kfHuge, sizeof(kfHuge), true, 8200, 4352, true, 0xff, 0, 0, 0);
    assert(garnet_vt_inspect_vp9_tu(kfHuge, kfHugeLen, coded, 8, false, &vp9Dpb, &summary) ==
           VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR);

    /* Keyframe downscale 1280x720 -> 640x360 requests resize */
    uint8_t kf640[128];
    const size_t kf640Len = build_vp9_frame(kf640, sizeof(kf640), true, 640, 360, true, 0xff, 0, 0, 0);
    assert(garnet_vt_inspect_vp9_tu(kf640, kf640Len, coded, 8, false, &vp9Dpb, &summary) == VK_SUCCESS);
    assert(summary.requiresSessionResize && summary.maxFrameExtent.width == 640 && summary.maxFrameExtent.height == 360);

    for (unsigned s = 0; s < STD_VIDEO_VP9_NUM_REF_FRAMES + 1; ++s) garnet_vt_destroy_optimal_image(&dev, &slotImages[s]);
    garnet_vt_destroy_output_pool(&dev, &outputPool);
    garnet_vt_destroy_dpb(&dev, &dpbImg);
    garnet_vt_destroy_session(&dev, &session);
    assert(!mock.liveSessions && !mock.liveImages && !mock.liveViews && !mock.liveMemories);
}

/* ---------- 4. AV1 Dynamic Resolution Change ---------- */

static size_t build_av1_seq_obu(uint8_t *out, size_t cap, uint32_t width, uint32_t height, uint8_t *payloadOut, size_t *payloadLenOut) {
    struct bit_writer w = {0};
    bw_put(&w, 0, 3); /* Main profile */
    bw_put(&w, 0, 1); /* still_picture */
    bw_put(&w, 0, 1); /* reduced_still_picture_header */
    bw_put(&w, 0, 1); /* timing_info_present_flag */
    bw_put(&w, 0, 1); /* initial_display_delay_present_flag */
    bw_put(&w, 0, 5); /* operating_points_cnt_minus_1 */
    bw_put(&w, 0, 12); /* operating_point_idc[0] */
    bw_put(&w, 8, 5); /* seq_level_idx = 4.0 (8) */
    bw_put(&w, 0, 1); /* seq_tier = 0 */
    bw_put(&w, 13, 4); /* frame_width_bits_minus_1 = 13 (14 bits, up to 16384) */
    bw_put(&w, 12, 4); /* frame_height_bits_minus_1 = 12 (13 bits, up to 8192) */
    bw_put(&w, width - 1u, 14);
    bw_put(&w, height - 1u, 13);
    bw_put(&w, 0, 1); /* frame_id_numbers_present_flag */
    bw_put(&w, 0, 1); /* use_128x128_superblock */
    bw_put(&w, 0, 1); /* enable_filter_intra */
    bw_put(&w, 0, 1); /* enable_intra_edge_filter */
    bw_put(&w, 0, 1); /* enable_interintra_compound */
    bw_put(&w, 0, 1); /* enable_masked_compound */
    bw_put(&w, 0, 1); /* enable_warped_motion */
    bw_put(&w, 0, 1); /* enable_dual_filter */
    bw_put(&w, 1, 1); /* enable_order_hint */
    bw_put(&w, 0, 1); /* enable_jnt_comp */
    bw_put(&w, 0, 1); /* enable_ref_frame_mvs */
    bw_put(&w, 1, 1); /* seq_choose_screen_content_tools */
    bw_put(&w, 1, 1); /* seq_choose_integer_mv */
    bw_put(&w, 7, 3); /* order_hint_bits_minus_1 = 7 */
    bw_put(&w, 0, 1); /* enable_superres */
    bw_put(&w, 0, 1); /* enable_cdef */
    bw_put(&w, 0, 1); /* enable_restoration */
    bw_put(&w, 0, 1); /* high_bitdepth = 0 (8-bit) */
    bw_put(&w, 0, 1); /* mono_chrome = 0 */
    bw_put(&w, 0, 1); /* color_description_present_flag = 0 */
    bw_put(&w, 0, 1); /* color_range = 0 */
    bw_put(&w, 0, 2); /* chroma_sample_position = 0 */
    bw_put(&w, 0, 1); /* separate_uv_delta_q = 0 */
    bw_put(&w, 0, 1); /* film_grain_params_present = 0 */
    bw_rbsp_trailing(&w);
    const size_t pLen = w.bits / 8;
    assert(pLen < 128 && pLen + 2 <= cap);
    out[0] = (1u << 3) | 0x02u; /* OBU_SEQUENCE_HEADER + has_size */
    out[1] = (uint8_t)pLen;
    memcpy(out + 2, w.data, pLen);
    if (payloadOut) memcpy(payloadOut, w.data, pLen);
    if (payloadLenOut) *payloadLenOut = pLen;
    return pLen + 2;
}

static size_t build_av1_frame_obu(uint8_t *out, size_t cap, bool keyFrame, uint8_t orderHint,
                                  bool overrideSize, uint32_t width, uint32_t height) {
    struct bit_writer w = {0};
    bw_put(&w, 0, 1); /* show_existing_frame = 0 */
    bw_put(&w, keyFrame ? 0 : 1, 2); /* KEY or INTER */
    bw_put(&w, 1, 1); /* show_frame = 1 */
    if (!keyFrame) bw_put(&w, 1, 1); /* error_resilient_mode = 1 (avoids ref_size lookup & primary_ref) */
    bw_put(&w, 0, 1); /* disable_cdf_update */
    bw_put(&w, 0, 1); /* allow_screen_content_tools */
    bw_put(&w, overrideSize ? 1 : 0, 1); /* frame_size_override_flag */
    bw_put(&w, orderHint, 8);
    if (!keyFrame) {
        bw_put(&w, 1, 8); /* refresh_frame_flags = 1 */
        for (int i = 0; i < 8; ++i) bw_put(&w, 0, 8); /* saved ref order_hints (all 0) */
        bw_put(&w, 0, 1); /* frame_refs_short_signaling = 0 */
        for (int r = 0; r < 7; ++r) bw_put(&w, 0, 3); /* all 7 refs -> logical 0 */
    }
    if (overrideSize) {
        bw_put(&w, width - 1u, 14);
        bw_put(&w, height - 1u, 13);
    }
    bw_put(&w, 0, 1); /* render_and_frame_size_different */
    if (!keyFrame) {
        bw_put(&w, 0, 1); /* allow_high_precision_mv */
        bw_put(&w, 1, 1); /* is_filter_switchable */
        bw_put(&w, 0, 1); /* is_motion_mode_switchable */
    }
    bw_put(&w, 0, 1); /* disable_frame_end_update_cdf */
    /* tiles: uniform = 1, 1x1 */
    bw_put(&w, 1, 1);
    const unsigned across = (width + 63u) / 64u, down = (height + 63u) / 64u;
    if (across > 1) bw_put(&w, 0, 1);
    if (down > 1) bw_put(&w, 0, 1);
    /* quant */
    bw_put(&w, 100, 8);
    bw_put(&w, 0, 1); bw_put(&w, 0, 1); bw_put(&w, 0, 1); /* deltas */
    bw_put(&w, 0, 1); /* using_qmatrix */
    bw_put(&w, 0, 1); /* segmentation_enabled */
    bw_put(&w, 0, 1); /* delta_q_present */
    /* loop filter */
    bw_put(&w, 0, 6); bw_put(&w, 0, 6); /* level 0, 1 */
    bw_put(&w, 0, 3); /* sharpness */
    bw_put(&w, 0, 1); /* loop_filter_delta_enabled */
    bw_put(&w, 0, 1); /* tx_mode = largest */
    if (!keyFrame) {
        bw_put(&w, 0, 1); /* reference_select = 0 */
    }
    bw_put(&w, 0, 1); /* reduced_tx_set */
    if (!keyFrame) {
        for (int r = 0; r < 7; ++r) bw_put(&w, 0, 1); /* global motion: all identity */
    }
    while (w.bits & 7u) bw_put(&w, 0, 1);
    /* append 2 tile bytes */
    bw_put(&w, 0xaa, 8);
    bw_put(&w, 0xbb, 8);
    const size_t pLen = w.bits / 8;
    assert(pLen < 128 && pLen + 2 <= cap);
    out[0] = (6u << 3) | 0x02u; /* OBU_FRAME + has_size */
    out[1] = (uint8_t)pLen;
    memcpy(out + 2, w.data, pLen);
    return pLen + 2;
}

static void test_av1_dynamic_resize(void) {
    mock_reset();
    const struct garnet_video_device dev = make_mock_device();
    uint8_t seq640Obu[64], seq640Payload[64];
    size_t seq640PLen = 0;
    build_av1_seq_obu(seq640Obu, sizeof(seq640Obu), 640, 360, seq640Payload, &seq640PLen);

    struct garnet_vt_av1_parameters params;
    assert(garnet_vt_av1_parse_sequence(&params, seq640Payload, seq640PLen) == VK_SUCCESS);
    struct garnet_vt_profile profile;
    assert(garnet_vt_init_profile(&profile, 'av01', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                  VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8, STD_VIDEO_H264_PROFILE_IDC_INVALID, false) ==
           VK_SUCCESS);
    struct garnet_vt_session session = {0};
    assert(garnet_vt_av1_decode_session(&dev, &params, &session) == VK_SUCCESS);
    VkExtent2D coded = {640, 360};
    const VkFormat pixel = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    struct garnet_vt_optimal_image slots[STD_VIDEO_AV1_NUM_REF_FRAMES + 1] = {0};
    struct garnet_vt_optimal_image mirrors[STD_VIDEO_AV1_NUM_REF_FRAMES] = {0};
    struct garnet_vt_output_pool outputPool = {0};
    for (unsigned s = 0; s < STD_VIDEO_AV1_NUM_REF_FRAMES + 1; ++s)
        assert(garnet_vt_create_optimal_image(&dev, &profile.info, coded, pixel, true, &slots[s]) == VK_SUCCESS);
    struct garnet_vt_av1_dpb dpb = {0}, pending = {0};
    bool initializedDpb = true;

    /* In-band OBU_SEQUENCE_HEADER upscaling 640x360 -> 1280x720 + KEY frame */
    uint8_t tu[256], seq1280Payload[64];
    size_t seq1280PLen = 0;
    size_t n = build_av1_seq_obu(tu, sizeof(tu), 1280, 720, seq1280Payload, &seq1280PLen);
    n += build_av1_frame_obu(tu + n, sizeof(tu) - n, true, 0, false, 1280, 720);
    struct garnet_vt_av1_tu_result summary = {0};
    assert(garnet_vt_inspect_av1_tu(&params, tu, n, coded, &dpb, &summary) == VK_SUCCESS);
    assert(summary.requiresSessionResize && summary.keyReset &&
           summary.sequenceExtent.width == 1280 && summary.sequenceExtent.height == 720 &&
           summary.outputExtent.width == 1280 && summary.outputExtent.height == 720);

    /* Resizing sequence header followed by INTER (non-keyframe) rejected fail-closed */
    uint8_t badInterTu[256];
    size_t badN = build_av1_seq_obu(badInterTu, sizeof(badInterTu), 1280, 720, NULL, NULL);
    badN += build_av1_frame_obu(badInterTu + badN, sizeof(badInterTu) - badN, false, 1, false, 1280, 720);
    assert(garnet_vt_inspect_av1_tu(&params, badInterTu, badN, coded, &dpb, &summary) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    /* Sequence header > 8192x4352 rejected fail-closed */
    uint8_t hugeTu[256];
    size_t hugeN = build_av1_seq_obu(hugeTu, sizeof(hugeTu), 8200, 4352, NULL, NULL);
    hugeN += build_av1_frame_obu(hugeTu + hugeN, sizeof(hugeTu) - hugeN, true, 0, false, 8200, 4352);
    assert(garnet_vt_inspect_av1_tu(&params, hugeTu, hugeN, coded, &dpb, &summary) ==
           VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR);

    /* OOM on slot image #4 during resize rolls back with zero leaks */
    const VkVideoSessionKHR oldSess = session.handle;
    const unsigned oldMem = mock.liveMemories, oldImgs = mock.liveImages;
    mock.createImageCalls = 0;
    mock.failCreateImageAt = 4;
    assert(garnet_vt_av1_resize_session(&dev, &profile, seq1280Payload, seq1280PLen, pixel, &params, &session,
                                        slots, mirrors, &outputPool, &dpb, &coded, &initializedDpb) ==
           VK_ERROR_OUT_OF_DEVICE_MEMORY);
    assert(session.handle == oldSess && coded.width == 640 && initializedDpb &&
           mock.liveMemories == oldMem && mock.liveImages == oldImgs && mock.liveSessions == 1);
    mock.failCreateImageAt = 0;

    /* Resize succeeds atomically */
    assert(garnet_vt_av1_resize_session(&dev, &profile, seq1280Payload, seq1280PLen, pixel, &params, &session,
                                        slots, mirrors, &outputPool, &dpb, &coded, &initializedDpb) == VK_SUCCESS);
    assert(session.handle != oldSess && coded.width == 1280 && coded.height == 720 && !initializedDpb &&
           mock.liveSessions == 1 && mock.liveImages == STD_VIDEO_AV1_NUM_REF_FRAMES + 1);

    /* Record 1280x720 keyframe */
    uint8_t bsBuf[512] = {0};
    memcpy(bsBuf, tu, n);
    const struct garnet_vt_bitstream bs = { .buffer = (VkBuffer)(uintptr_t)9, .mapping = bsBuf, .bytes = sizeof(bsBuf) };
    struct garnet_vt_av1_tu_result rec = {0};
    assert(garnet_vt_record_av1_tu(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)12, &bs, n, coded,
                                   NULL, mirrors, slots, &dpb, &pending, NULL, NULL, &rec) == VK_SUCCESS);
    assert(mock.lastDstExtent.width == 1280 && mock.lastDstExtent.height == 720);
    dpb = pending;

    /* Per-frame RPR (frame_size_override_flag=1 at 640x360 referencing 1280x720 slot 0) */
    uint8_t rprTu[256];
    const size_t rprN = build_av1_frame_obu(rprTu, sizeof(rprTu), false, 1, true, 640, 360);
    assert(garnet_vt_inspect_av1_tu(&params, rprTu, rprN, coded, &dpb, &summary) == VK_SUCCESS);
    assert(!summary.requiresSessionResize && summary.outputExtent.width == 640 && summary.outputExtent.height == 360);
    memcpy(bsBuf, rprTu, rprN);
    assert(garnet_vt_record_av1_tu(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)12, &bs, rprN, coded,
                                   NULL, mirrors, slots, &dpb, &pending, NULL, NULL, &rec) == VK_SUCCESS);
    assert(mock.lastDstExtent.width == 640 && mock.lastDstExtent.height == 360 &&
           mock.lastSetupExtent.width == 640 && mock.lastSetupExtent.height == 360 &&
           mock.lastRefCount == 1 && mock.lastRefExtents[0].width == 1280 && mock.lastRefExtents[0].height == 720);

    for (unsigned s = 0; s < STD_VIDEO_AV1_NUM_REF_FRAMES + 1; ++s) garnet_vt_destroy_optimal_image(&dev, &slots[s]);
    for (unsigned m = 0; m < STD_VIDEO_AV1_NUM_REF_FRAMES; ++m) garnet_vt_destroy_optimal_image(&dev, &mirrors[m]);
    garnet_vt_destroy_output_pool(&dev, &outputPool);
    garnet_vt_destroy_session(&dev, &session);
    assert(!mock.liveSessions && !mock.liveParams && !mock.liveImages && !mock.liveViews && !mock.liveMemories);
}

/* AV1 8K (7680x4320) sits just inside the 8192x4352 MediaExtension admit limit, so its sequence
 * header must resolve to full geometry and its superblock grid must be derived from the real
 * dimensions.  multi-tile 8K layouts are covered against real libaom/SVT-AV1 streams, verified by
 * running this same parser over them; the tile_info derivation is pinned to AV1 5.9.15. */
static void test_av1_8k_sequence_geometry(void) {
    const uint32_t width = 7680, height = 4320;
    uint8_t seqObu[64], seqPayload[64];
    size_t seqLen = 0;
    build_av1_seq_obu(seqObu, sizeof(seqObu), width, height, seqPayload, &seqLen);
    struct garnet_vt_av1_parameters params;
    assert(garnet_vt_av1_parse_sequence(&params, seqPayload, seqLen) == VK_SUCCESS);
    assert(params.sequence.max_frame_width_minus_1 + 1u == width &&
           params.sequence.max_frame_height_minus_1 + 1u == height);
    assert(!params.sequence.flags.use_128x128_superblock);

    /* MAX_TILE_WIDTH (4096) at 64x64 superblocks forces at least one column bit at 8K, so an 8K frame
     * can never legally be a single tile: the parser must demand the tile_info the encoder wrote. */
    const unsigned across = (width + 63u) / 64u, down = (height + 63u) / 64u;
    assert(across == 120 && down == 68);
    assert(4096u / 64u < across); /* >64 superblocks wide -> minCols >= 1 */

    /* The 8192x4352 admit limit is enforced before any DPB geometry is derived. */
    uint8_t bigObu[64], bigPayload[64];
    size_t bigLen = 0;
    build_av1_seq_obu(bigObu, sizeof(bigObu), 8192, 4352, bigPayload, &bigLen);
    struct garnet_vt_av1_parameters bigParams;
    const VkResult big = garnet_vt_av1_parse_sequence(&bigParams, bigPayload, bigLen);
    assert(big == VK_SUCCESS &&
           bigParams.sequence.max_frame_width_minus_1 + 1u == 8192u &&
           bigParams.sequence.max_frame_height_minus_1 + 1u == 4352u);
}

static void test_av1_resize_requires_keyframe(void) {
    mock_reset();
    const struct garnet_video_device dev = make_mock_device();
    uint8_t seq640Obu[64], seq640Payload[64];
    size_t seq640PLen = 0;
    build_av1_seq_obu(seq640Obu, sizeof(seq640Obu), 640, 360, seq640Payload, &seq640PLen);
    struct garnet_vt_av1_parameters params;
    assert(garnet_vt_av1_parse_sequence(&params, seq640Payload, seq640PLen) == VK_SUCCESS);
    struct garnet_vt_profile profile;
    assert(garnet_vt_init_profile(&profile, 'av01', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                  VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8,
                                  STD_VIDEO_H264_PROFILE_IDC_INVALID, false) == VK_SUCCESS);
    struct garnet_vt_session session = {0};
    assert(garnet_vt_av1_decode_session(&dev, &params, &session) == VK_SUCCESS);
    const VkFormat pixel = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    VkExtent2D coded = {640, 360};
    struct garnet_vt_optimal_image slots[STD_VIDEO_AV1_NUM_REF_FRAMES + 1] = {0};
    struct garnet_vt_optimal_image mirrors[STD_VIDEO_AV1_NUM_REF_FRAMES] = {0};
    struct garnet_vt_output_pool outputPool = {0};
    struct garnet_vt_av1_dpb dpb = {0}, pending = {0};

    /* Establish a live 640x360 DPB from a keyframe. */
    uint8_t tu[256];
    const size_t keyN = build_av1_frame_obu(tu, sizeof(tu), true, 0, false, 640, 360);
    uint8_t bsBuf[512] = {0};
    memcpy(bsBuf, tu, keyN);
    const struct garnet_vt_bitstream bs = {.buffer = (VkBuffer)(uintptr_t)9, .mapping = bsBuf, .bytes = sizeof(bsBuf)};
    for (unsigned s = 0; s < STD_VIDEO_AV1_NUM_REF_FRAMES + 1; ++s)
        assert(garnet_vt_create_optimal_image(&dev, &profile.info, coded, pixel, true, &slots[s]) == VK_SUCCESS);
    struct garnet_vt_av1_tu_result rec = {0};
    assert(garnet_vt_record_av1_tu(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)12, &bs, keyN, coded,
                                   NULL, mirrors, slots, &dpb, &pending, NULL, NULL, &rec) == VK_SUCCESS);
    dpb = pending;
    assert(dpb.initialized);

    /* A mid-GOP (non-keyframe) resize is refused rather than silently wiping the DPB and then
     * poisoning every following inter frame; the caller keeps its old DPB until a keyframe. */
    uint8_t shrinkTu[256];
    size_t shrinkN = build_av1_seq_obu(shrinkTu, sizeof(shrinkTu), 320, 180, NULL, NULL);
    shrinkN += build_av1_frame_obu(shrinkTu + shrinkN, sizeof(shrinkTu) - shrinkN, false, 1, false, 320, 180);
    struct garnet_vt_av1_tu_result summary = {0};
    assert(garnet_vt_inspect_av1_tu(&params, shrinkTu, shrinkN, coded, &dpb, &summary) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
    /* Nothing was committed: the DPB still describes the old keyframe. */
    assert(dpb.initialized && dpb.slots[0].valid);

    /* Recovery: the same resize arriving on a keyframe decodes cleanly and wipes the DPB. */
    uint8_t keyTu[256];
    size_t keyResizeN = build_av1_seq_obu(keyTu, sizeof(keyTu), 320, 180, NULL, NULL);
    keyResizeN += build_av1_frame_obu(keyTu + keyResizeN, sizeof(keyTu) - keyResizeN, true, 0, false, 320, 180);
    assert(garnet_vt_inspect_av1_tu(&params, keyTu, keyResizeN, coded, &dpb, &summary) == VK_SUCCESS);
    assert(summary.requiresSessionResize && summary.keyReset &&
           summary.sequenceExtent.width == 320 && summary.sequenceExtent.height == 180);

    for (unsigned s = 0; s < STD_VIDEO_AV1_NUM_REF_FRAMES + 1; ++s) garnet_vt_destroy_optimal_image(&dev, &slots[s]);
    for (unsigned m = 0; m < STD_VIDEO_AV1_NUM_REF_FRAMES; ++m) garnet_vt_destroy_optimal_image(&dev, &mirrors[m]);
    garnet_vt_destroy_output_pool(&dev, &outputPool);
    garnet_vt_destroy_session(&dev, &session);
    assert(!mock.liveSessions && !mock.liveParams && !mock.liveImages && !mock.liveViews && !mock.liveMemories);
}

/* ---------- 5. Encoder Properties, Dynamic Rate Control, Color/VUI, Staging ---------- */
static void test_encoder_profile_level_and_helpers(void) {
    struct garnet_vt_profile_level pl;

    /* H.264 explicit & AutoLevel */
    assert(garnet_vt_parse_profile_level('avc1', 8, "H264_Baseline_3_1", &pl) &&
           !pl.autoLevel && !pl.h264Constrained && pl.h264Profile == STD_VIDEO_H264_PROFILE_IDC_BASELINE &&
           pl.h264Level == STD_VIDEO_H264_LEVEL_IDC_3_1);
    assert(garnet_vt_parse_profile_level('avc1', 8, "H264_ConstrainedBaseline_AutoLevel", &pl) &&
           pl.autoLevel && pl.h264Constrained && pl.h264Profile == STD_VIDEO_H264_PROFILE_IDC_BASELINE);
    assert(garnet_vt_parse_profile_level('avc1', 8, "H264_Main_4_1", &pl) &&
           !pl.autoLevel && !pl.h264Constrained && pl.h264Profile == STD_VIDEO_H264_PROFILE_IDC_MAIN &&
           pl.h264Level == STD_VIDEO_H264_LEVEL_IDC_4_1);
    assert(garnet_vt_parse_profile_level('avc1', 8, "H264_High_5_2", &pl) &&
           !pl.autoLevel && !pl.h264Constrained && pl.h264Profile == STD_VIDEO_H264_PROFILE_IDC_HIGH &&
           pl.h264Level == STD_VIDEO_H264_LEVEL_IDC_5_2);
    assert(garnet_vt_parse_profile_level('avc1', 8, "H264_ConstrainedHigh_5_1", &pl) &&
           !pl.autoLevel && pl.h264Constrained && pl.h264Profile == STD_VIDEO_H264_PROFILE_IDC_HIGH &&
           pl.h264Level == STD_VIDEO_H264_LEVEL_IDC_5_1);
    assert(!garnet_vt_parse_profile_level('avc1', 10, "H264_High_4_0", &pl));
    assert(!garnet_vt_parse_profile_level('avc1', 8, "H264_Extended_5_0", &pl));
    assert(!garnet_vt_parse_profile_level('avc1', 8, "H264_High_9_9", &pl));

    /* HEVC explicit & AutoLevel + bit-depth enforcement */
    assert(garnet_vt_parse_profile_level('hvc1', 8, "HEVC_Main_4_1", &pl) &&
           !pl.autoLevel && pl.h265Profile == STD_VIDEO_H265_PROFILE_IDC_MAIN &&
           pl.h265Level == STD_VIDEO_H265_LEVEL_IDC_4_1);
    assert(garnet_vt_parse_profile_level('hvc1', 10, "HEVC_Main10_5_1_MainTier", &pl) &&
           !pl.autoLevel && pl.h265Profile == STD_VIDEO_H265_PROFILE_IDC_MAIN_10 &&
           pl.h265Level == STD_VIDEO_H265_LEVEL_IDC_5_1);
    assert(garnet_vt_parse_profile_level('hvc1', 10, "HEVC_Main10_AutoLevel", &pl) && pl.autoLevel);
    assert(!garnet_vt_parse_profile_level('hvc1', 10, "HEVC_Main_4_1", &pl));
    assert(!garnet_vt_parse_profile_level('hvc1', 8, "HEVC_Main10_5_1", &pl));
    assert(!garnet_vt_parse_profile_level('hvc1', 10, "HEVC_Main10_5_1_HighTier", &pl));

    /* AV1 explicit & AutoLevel */
    assert(garnet_vt_parse_profile_level('av01', 8, "AV1_Main_AutoLevel", &pl) && pl.autoLevel);
    assert(garnet_vt_parse_profile_level('av01', 10, "AV1_Main_5_1", &pl) &&
           !pl.autoLevel && pl.av1Profile == STD_VIDEO_AV1_PROFILE_MAIN &&
           pl.av1Level == STD_VIDEO_AV1_LEVEL_5_1);
    assert(garnet_vt_parse_profile_level('av01', 10, "AV1_Main10_4_0", &pl) &&
           pl.av1Level == STD_VIDEO_AV1_LEVEL_4_0);
    assert(!garnet_vt_parse_profile_level('av01', 8, "AV1_Main10_4_0", &pl));
    assert(!garnet_vt_parse_profile_level('av01', 8, "AV1_Main_1_0", &pl));

    /* Quality -> QP/QIndex */
    assert(garnet_vt_quality_to_qp(1.0, 0, 51) == 0);
    assert(garnet_vt_quality_to_qp(0.0, 0, 51) == 51);
    assert(garnet_vt_quality_to_qp(0.5, 0, 51) == 26);
    assert(garnet_vt_quality_to_qp(1.0, 10, 255) == 10);
    assert(garnet_vt_quality_to_qp(0.0, 10, 255) == 255);
    assert(garnet_vt_quality_to_qp(0.5, 0, 255) == 128);
    assert(garnet_vt_quality_to_qp(-0.01, 0, 51) == -1);
    assert(garnet_vt_quality_to_qp(1.01, 0, 51) == -1);
    assert(garnet_vt_quality_to_qp(NAN, 0, 51) == -1);
    assert(garnet_vt_quality_to_qp(0.5, 30, 20) == -1);

    /* GOP / MaxKeyFrameInterval + Duration */
    assert(garnet_vt_encode_should_keyframe(false, false, 0, 0.0, 0, 0.0));
    assert(garnet_vt_encode_should_keyframe(true, true, 1, 0.03, 60, 2.0));
    assert(!garnet_vt_encode_should_keyframe(false, true, 29, 0.96, 30, 2.0));
    assert(garnet_vt_encode_should_keyframe(false, true, 30, 1.0, 30, 2.0));
    assert(garnet_vt_encode_should_keyframe(false, true, 1, 0.01, 1, 0.0)); /* all-intra */
    assert(garnet_vt_encode_should_keyframe(false, true, 10, 2.0, 0, 2.0));
    assert(!garnet_vt_encode_should_keyframe(false, true, 10, 1.99, 0, 2.0));
    assert(!garnet_vt_encode_should_keyframe(false, true, 10, NAN, 0, 2.0));

    /* 420f / xf20 surface format range helper & legacy preservation */
    uint32_t depth = 0;
    bool fullRange = false;
    assert(garnet_vt_encode_surface_format('420f', &depth) == VK_FORMAT_UNDEFINED);
    assert(garnet_vt_encode_surface_format('xf20', &depth) == VK_FORMAT_UNDEFINED);
    assert(garnet_vt_encode_surface_format_range('420f', &depth, &fullRange) == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM &&
           depth == 8 && fullRange);
    assert(garnet_vt_encode_surface_format_range('xf20', &depth, &fullRange) ==
               VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 && depth == 10 && fullRange);
    assert(garnet_vt_encode_surface_format_range('420v', &depth, &fullRange) == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM &&
           depth == 8 && !fullRange);
    assert(garnet_vt_encode_surface_format_range('x420', &depth, &fullRange) ==
               VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 && depth == 10 && !fullRange);

    /* Plane staging row copy */
    uint8_t src[4 * 10], dst[4 * 16];
    memset(dst, 0xee, sizeof(dst));
    for (uint32_t r = 0; r < 4; ++r)
        for (uint32_t c = 0; c < 10; ++c) src[r * 10 + c] = (uint8_t)(r * 16 + c);
    assert(garnet_vt_copy_plane_rows(dst, 16, src, 10, 8, 4));
    for (uint32_t r = 0; r < 4; ++r) {
        assert(memcmp(dst + r * 16, src + r * 10, 8) == 0);
        assert(dst[r * 16 + 8] == 0xee);
    }
    assert(!garnet_vt_copy_plane_rows(dst, 6, src, 10, 8, 4));
    assert(!garnet_vt_copy_plane_rows(dst, 16, src, 6, 8, 4));
    assert(!garnet_vt_copy_plane_rows(NULL, 16, src, 10, 8, 4));
    /* Strided offset overflow guard */
    assert(!garnet_vt_copy_plane_rows(dst, (SIZE_MAX / 2u) + 16u, src, 16, 8, 3));
    assert(!garnet_vt_copy_plane_rows(dst, 16, src, (SIZE_MAX / 2u) + 16u, 8, 3));

    /* Exact-integer float conversion */
    int64_t exactInt = 0;
    assert(garnet_vt_double_to_exact_int64(4000000.0, &exactInt) && exactInt == 4000000);
    assert(garnet_vt_double_to_exact_int64(0.0, &exactInt) && exactInt == 0);
    assert(garnet_vt_double_to_exact_int64((double)UINT32_MAX, &exactInt) && exactInt == (int64_t)UINT32_MAX);
    assert(!garnet_vt_double_to_exact_int64(4000000.5, &exactInt));
    assert(!garnet_vt_double_to_exact_int64(NAN, &exactInt));
    assert(!garnet_vt_double_to_exact_int64(INFINITY, &exactInt));
    assert(!garnet_vt_double_to_exact_int64(-INFINITY, &exactInt));
    assert(!garnet_vt_double_to_exact_int64(0x1p63, &exactInt));

    /* ExpectedFrameRate bounds (fps >= 0.001) */
    int64_t durVal = 0;
    int32_t durScale = 0;
    assert(!garnet_vt_fps_to_duration(0.0, &durVal, &durScale));
    assert(!garnet_vt_fps_to_duration(-1.0, &durVal, &durScale));
    assert(!garnet_vt_fps_to_duration(0.0001, &durVal, &durScale));
    assert(!garnet_vt_fps_to_duration(0.0009, &durVal, &durScale));
    assert(!garnet_vt_fps_to_duration(1000.1, &durVal, &durScale));
    assert(!garnet_vt_fps_to_duration(NAN, &durVal, &durScale));
    assert(garnet_vt_fps_to_duration(0.001, &durVal, &durScale) && durVal == 1000 && durScale == 1);
    assert(garnet_vt_fps_to_duration(29.97, &durVal, &durScale) && durVal == 1000 && durScale == 29970);
    assert(garnet_vt_fps_to_duration(60.0, &durVal, &durScale) && durVal == 1 && durScale == 60);
    assert(garnet_vt_fps_to_duration(1000.0, &durVal, &durScale) && durVal == 1 && durScale == 1000);

    /* >4.29s NSEC_PER_SEC duration rescaling */
    uint32_t fpsNum = 0, fpsDen = 0;
    assert(garnet_vt_frame_rate_from_duration(1001, 60000, &fpsNum, &fpsDen) && fpsNum == 60000 && fpsDen == 1001);
    assert(garnet_vt_frame_rate_from_duration(5000000000LL, 1000000000, &fpsNum, &fpsDen) &&
           fpsNum == 1 && fpsDen == 5);
    assert(garnet_vt_frame_rate_from_duration(5000000001LL, 1000000000, &fpsNum, &fpsDen) &&
           fpsNum > 0 && fpsDen > 0 && fabs((double)fpsNum / (double)fpsDen - 0.2) < 1e-6);
    assert(!garnet_vt_frame_rate_from_duration(INT64_MAX, 1, &fpsNum, &fpsDen));
    assert(!garnet_vt_frame_rate_from_duration(0, 1000, &fpsNum, &fpsDen));

    /* RGB encode YCbCrMatrix capability gate */
    const VkVideoEncodeRgbModelConversionFlagsVALVE allModels =
        VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_709_BIT_VALVE |
        VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_601_BIT_VALVE |
        VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_2020_BIT_VALVE;
    const VkVideoEncodeRgbModelConversionFlagsVALVE only709 =
        VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_709_BIT_VALVE;
    VkVideoEncodeRgbModelConversionFlagBitsVALVE chosenModel = 0;
    uint8_t matrix = 6; /* BT.601 */
    assert(garnet_vt_select_rgb_model(allModels, &matrix, &chosenModel) &&
           chosenModel == VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_601_BIT_VALVE && matrix == 6);
    matrix = 9; /* BT.2020 */
    assert(garnet_vt_select_rgb_model(allModels, &matrix, &chosenModel) &&
           chosenModel == VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_2020_BIT_VALVE && matrix == 9);
    matrix = 6;
    assert(garnet_vt_select_rgb_model(only709, &matrix, &chosenModel) &&
           chosenModel == VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_709_BIT_VALVE && matrix == 1);
    matrix = 9;
    assert(garnet_vt_select_rgb_model(only709, &matrix, &chosenModel) &&
           chosenModel == VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_709_BIT_VALVE && matrix == 1);
    matrix = 2; /* Unspecified */
    assert(garnet_vt_select_rgb_model(only709, &matrix, &chosenModel) &&
           chosenModel == VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_709_BIT_VALVE && matrix == 2);
    matrix = 6;
    assert(!garnet_vt_select_rgb_model(0, &matrix, &chosenModel));

    /* Encoder min/max coded extent capability gate */
    assert(!garnet_vt_encode_extent_supported('hvc1', (VkExtent2D){320, 180}, (VkExtent2D){384, 128}, (VkExtent2D){8192, 4352}));
    assert(garnet_vt_encode_extent_supported('hvc1', (VkExtent2D){384, 128}, (VkExtent2D){384, 128}, (VkExtent2D){8192, 4352}));
    assert(garnet_vt_encode_extent_supported('hvc1', (VkExtent2D){8192, 4352}, (VkExtent2D){384, 128}, (VkExtent2D){8192, 4352}));
    assert(garnet_vt_encode_extent_supported('av01', (VkExtent2D){8192, 4352}, (VkExtent2D){64, 64}, (VkExtent2D){8192, 4352}));
    assert(!garnet_vt_encode_extent_supported('avc1', (VkExtent2D){8192, 4352}, (VkExtent2D){16, 16}, (VkExtent2D){8192, 4352}));
    assert(garnet_vt_encode_extent_supported('avc1', (VkExtent2D){4096, 2160}, (VkExtent2D){16, 16}, (VkExtent2D){4096, 4096}));
    assert(!garnet_vt_encode_extent_supported('av01', (VkExtent2D){1921, 1080}, (VkExtent2D){64, 64}, (VkExtent2D){8192, 4352}));
    assert(!garnet_vt_encode_extent_supported('hvc1', (VkExtent2D){1920, 1080}, (VkExtent2D){64, 64}, (VkExtent2D){0, 0}));
}

static void test_encoder_vui_entropy_and_dynamic_rate(void) {
    /* Bitstream VUI / ColorConfig + H.264 Entropy */
    const struct garnet_vt_encode_color full709 = {
        .fullRange = true, .hasColorDescription = true,
        .colorPrimaries = 1, .transferCharacteristics = 1, .matrixCoefficients = 1,
    };
    const struct garnet_vt_encode_color badIdentity = {
        .fullRange = true, .hasColorDescription = true,
        .colorPrimaries = 1, .transferCharacteristics = 1, .matrixCoefficients = 0,
    };
    struct garnet_vt_h264_encoder h264Enc;
    assert(garnet_vt_h264_encode_parameters_ex(&h264Enc, (VkExtent2D){1920, 1080},
                                               STD_VIDEO_H264_PROFILE_IDC_BASELINE, STD_VIDEO_H264_LEVEL_IDC_4_0,
                                               true, false, &full709) == VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR);
    assert(garnet_vt_h264_encode_parameters_ex(&h264Enc, (VkExtent2D){1920, 1080},
                                               STD_VIDEO_H264_PROFILE_IDC_BASELINE, STD_VIDEO_H264_LEVEL_IDC_4_0,
                                               false, false, NULL) == VK_SUCCESS);
    assert(h264Enc.sps.flags.constraint_set0_flag == 1 && h264Enc.sps.flags.constraint_set1_flag == 1 &&
           h264Enc.sps.flags.constraint_set4_flag == 0 && h264Enc.sps.flags.constraint_set5_flag == 0);
    assert(garnet_vt_h264_encode_parameters_ex(&h264Enc, (VkExtent2D){1920, 1080},
                                               STD_VIDEO_H264_PROFILE_IDC_HIGH, STD_VIDEO_H264_LEVEL_IDC_5_1,
                                               true, true, NULL) == VK_SUCCESS);
    assert(h264Enc.sps.flags.constraint_set0_flag == 0 && h264Enc.sps.flags.constraint_set1_flag == 0 &&
           h264Enc.sps.flags.constraint_set4_flag == 1 && h264Enc.sps.flags.constraint_set5_flag == 1);
    assert(garnet_vt_h264_encode_parameters_ex(&h264Enc, (VkExtent2D){1920, 1080},
                                               STD_VIDEO_H264_PROFILE_IDC_HIGH, STD_VIDEO_H264_LEVEL_IDC_5_1,
                                               true, false, NULL) == VK_SUCCESS);
    assert(h264Enc.sps.flags.constraint_set4_flag == 0 && h264Enc.sps.flags.constraint_set5_flag == 0);
    assert(garnet_vt_h264_encode_parameters_ex(&h264Enc, (VkExtent2D){1920, 1080},
                                               STD_VIDEO_H264_PROFILE_IDC_MAIN, STD_VIDEO_H264_LEVEL_IDC_4_1,
                                               false, false, &full709) == VK_SUCCESS);
    assert(h264Enc.pps.flags.entropy_coding_mode_flag == 0 &&
           h264Enc.sps.flags.vui_parameters_present_flag == 1 &&
           h264Enc.sps.pSequenceParameterSetVui == &h264Enc.vui &&
           h264Enc.vui.flags.video_full_range_flag == 1 &&
           h264Enc.vui.flags.color_description_present_flag == 1 &&
           h264Enc.vui.colour_primaries == 1 && h264Enc.vui.matrix_coefficients == 1);
    assert(garnet_vt_h264_encode_parameters_ex(&h264Enc, (VkExtent2D){1920, 1080},
                                               STD_VIDEO_H264_PROFILE_IDC_HIGH, STD_VIDEO_H264_LEVEL_IDC_4_1,
                                               true, false, &badIdentity) == VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR);

    const struct garnet_vt_encode_color hdr2020 = {
        .fullRange = true, .hasColorDescription = true,
        .colorPrimaries = 9, .transferCharacteristics = 16, .matrixCoefficients = 9,
    };
    struct garnet_vt_h265_encoder h265Enc;
    assert(garnet_vt_h265_encode_parameters_ex(&h265Enc, (VkExtent2D){1920, 1080}, 10,
                                               STD_VIDEO_H265_LEVEL_IDC_5_1, &hdr2020) == VK_SUCCESS);
    assert(h265Enc.sps.flags.vui_parameters_present_flag == 1 &&
           h265Enc.vui.flags.video_full_range_flag == 1 &&
           h265Enc.vui.flags.colour_description_present_flag == 1 &&
           h265Enc.vui.colour_primaries == 9 && h265Enc.vui.transfer_characteristics == 16 &&
           h265Enc.vui.matrix_coeffs == 9);
    assert(garnet_vt_h265_encode_parameters_ex(&h265Enc, (VkExtent2D){1920, 1080}, 10,
                                               STD_VIDEO_H265_LEVEL_IDC_5_1, &badIdentity) ==
           VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR);

    struct garnet_vt_av1_encoder av1Enc;
    assert(garnet_vt_av1_encode_parameters_ex(&av1Enc, (VkExtent2D){1920, 1080}, 10,
                                              STD_VIDEO_AV1_LEVEL_5_1, &hdr2020) == VK_SUCCESS);
    assert(av1Enc.color.flags.color_range == 1 && av1Enc.color.flags.color_description_present_flag == 1 &&
           av1Enc.color.color_primaries == STD_VIDEO_AV1_COLOR_PRIMARIES_BT_2020 &&
           av1Enc.color.transfer_characteristics == STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_SMPTE_2084 &&
           av1Enc.color.matrix_coefficients == STD_VIDEO_AV1_MATRIX_COEFFICIENTS_BT_2020_NCL);
    assert(garnet_vt_av1_encode_parameters_ex(&av1Enc, (VkExtent2D){8192, 4352}, 10,
                                              STD_VIDEO_AV1_LEVEL_6_1, NULL) == VK_SUCCESS);
    assert(av1Enc.sequence.frame_width_bits_minus_1 == 12 && av1Enc.sequence.max_frame_width_minus_1 == 8191 &&
           av1Enc.sequence.max_frame_height_minus_1 == 4351);
    assert(garnet_vt_av1_encode_parameters_ex(&av1Enc, (VkExtent2D){8194, 4352}, 8,
                                              STD_VIDEO_AV1_LEVEL_6_1, NULL) ==
           VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR);
    assert(garnet_vt_av1_encode_parameters_ex(&av1Enc, (VkExtent2D){1920, 1080}, 10,
                                              STD_VIDEO_AV1_LEVEL_5_1, &badIdentity) ==
           VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR);

    /* ConstantBitRate mode & VBV bufferMs clamp in garnet_vt_init_rate_control */
    const VkVideoEncodeCapabilitiesKHR caps = {
        .rateControlModes = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR |
                            VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR |
                            VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR,
        .maxRateControlLayers = 1, .maxBitrate = 100000000,
    };
    struct garnet_vt_rate_request req1 = {
        .averageBitrate = 4000000, .maximumBitrate = 8000000, .frameRate = {30, 1}, .constantBitrate = true,
    };
    struct garnet_vt_rate_control rate1, rateCbr2, rateVbr, rateDisabled;
    assert(garnet_vt_init_rate_control(&rate1, &req1, &caps) == VK_SUCCESS);
    assert(rate1.info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR &&
           rate1.layer.averageBitrate == 4000000 && rate1.layer.maxBitrate == 4000000);
    struct garnet_vt_rate_request reqClamp = {
        .averageBitrate = 50000000, .maximumBitrate = 50000000, .peakWindowMs = 600000,
        .frameRate = {30, 1}, .constantBitrate = true,
    };
    assert(garnet_vt_init_rate_control(&rateCbr2, &reqClamp, &caps) == VK_SUCCESS);
    assert(rateCbr2.info.virtualBufferSizeInMs == 85899u &&
           ((double)rateCbr2.info.virtualBufferSizeInMs / 1000.0) * (double)reqClamp.averageBitrate <= (double)UINT32_MAX);
    req1.averageBitrate = 0;
    assert(garnet_vt_init_rate_control(&rate1, &req1, &caps) == VK_ERROR_FEATURE_NOT_PRESENT);

    /* Dynamic rate-control updates across H.264, H.265, AV1:
     * - Same-mode CBR->CBR emits ENCODE_RATE_CONTROL_BIT without RESET_BIT and preserves P-frame.
     * - Mode transition CBR->VBR and DISABLED mode OR RESET_BIT_KHR and force IDR/keyframe. */
    req1.averageBitrate = 4000000;
    req1.maximumBitrate = 4000000;
    req1.constantBitrate = true;
    assert(garnet_vt_init_rate_control(&rate1, &req1, &caps) == VK_SUCCESS);
    struct garnet_vt_rate_request reqCbr2 = {
        .averageBitrate = 6000000, .maximumBitrate = 6000000, .frameRate = {60, 1}, .constantBitrate = true,
    };
    assert(garnet_vt_init_rate_control(&rateCbr2, &reqCbr2, &caps) == VK_SUCCESS);
    rateCbr2.pendingUpdate = true;
    rateCbr2.previousInfo = &rate1.info;

    struct garnet_vt_rate_request reqVbr = {
        .averageBitrate = 6000000, .maximumBitrate = 10000000, .frameRate = {60, 1},
    };
    assert(garnet_vt_init_rate_control(&rateVbr, &reqVbr, &caps) == VK_SUCCESS);
    rateVbr.pendingUpdate = true;
    rateVbr.previousInfo = &rateCbr2.info;

    struct garnet_vt_rate_request reqDisabled = { .frameRate = {30, 1} };
    assert(garnet_vt_init_rate_control(&rateDisabled, &reqDisabled, &caps) == VK_SUCCESS);
    rateDisabled.pendingUpdate = true;
    rateDisabled.previousInfo = &rateDisabled.info;

    /* AverageBitRate alone (no ConstantBitRate, no DataRateLimits) uses VBR with 1.5x peak headroom
     * instead of CBR filler-stuffing; falls back to CBR when at maxBitrate or VBR is unavailable. */
    struct garnet_vt_rate_control rateAvgOnly;
    struct garnet_vt_rate_request reqAvgOnly = { .averageBitrate = 12000000, .frameRate = {24000, 1001} };
    assert(garnet_vt_init_rate_control(&rateAvgOnly, &reqAvgOnly, &caps) == VK_SUCCESS);
    assert(rateAvgOnly.info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR &&
           rateAvgOnly.layer.averageBitrate == 12000000 && rateAvgOnly.layer.maxBitrate == 18000000);
    struct garnet_vt_rate_request reqAvgCap = { .averageBitrate = 80000000, .frameRate = {30, 1} };
    assert(garnet_vt_init_rate_control(&rateAvgOnly, &reqAvgCap, &caps) == VK_SUCCESS);
    assert(rateAvgOnly.info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR &&
           rateAvgOnly.layer.maxBitrate == caps.maxBitrate);
    struct garnet_vt_rate_request reqAvgMax = { .averageBitrate = caps.maxBitrate, .frameRate = {30, 1} };
    assert(garnet_vt_init_rate_control(&rateAvgOnly, &reqAvgMax, &caps) == VK_SUCCESS);
    assert(rateAvgOnly.info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR &&
           rateAvgOnly.layer.maxBitrate == caps.maxBitrate);
    VkVideoEncodeCapabilitiesKHR cbrOnlyCaps = caps;
    cbrOnlyCaps.rateControlModes = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR;
    assert(garnet_vt_init_rate_control(&rateAvgOnly, &reqAvgOnly, &cbrOnlyCaps) == VK_SUCCESS);
    assert(rateAvgOnly.info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR &&
           rateAvgOnly.layer.maxBitrate == 12000000);

    const struct garnet_video_device dev = make_mock_device();
    const VkVideoPictureResourceInfoKHR src = { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
        .codedExtent = {1920, 1080}, .imageViewBinding = (VkImageView)(uintptr_t)1 };
    const VkVideoPictureResourceInfoKHR src8k = { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
        .codedExtent = {8192, 4352}, .imageViewBinding = (VkImageView)(uintptr_t)1 };
    const VkVideoPictureResourceInfoKHR slots[2] = {
        { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = {1920, 1080}, .imageViewBinding = (VkImageView)(uintptr_t)2 },
        { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = {1920, 1080}, .imageViewBinding = (VkImageView)(uintptr_t)3 },
    };
    uint8_t outBuf[512];
    const struct garnet_vt_bitstream output = { .buffer = (VkBuffer)(uintptr_t)4, .mapping = outBuf, .bytes = sizeof(outBuf) };
    const VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)5;
    const VkQueryPool qp = (VkQueryPool)(uintptr_t)6;
    const VkVideoCodingControlFlagsKHR resetRc =
        VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR | VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR;

    /* H.264 */
    mock_reset();
    struct garnet_vt_session sess = { .handle = (VkVideoSessionKHR)(uintptr_t)7,
        .parameters = (VkVideoSessionParametersKHR)(uintptr_t)8,
        .operation = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR,
        .bitstreamOffsetAlignment = 128, .bitstreamSizeAlignment = 256 };
    struct garnet_vt_h264_encode_state s264 = {0}, n264 = {0};
    assert(garnet_vt_record_h264_encode(&dev, &sess, cmd, &output, &src, slots, &s264, false, 24, &rate1, qp, &n264) == VK_SUCCESS);
    assert(mock.controlCount == 1 && mock.lastControlFlags == resetRc);
    s264 = n264;
    mock.controlCount = 0;
    assert(garnet_vt_record_h264_encode(&dev, &sess, cmd, &output, &src, slots, &s264, false, 24, &rate1, qp, &n264) == VK_SUCCESS);
    assert(mock.controlCount == 0 && mock.lastBeginPNext == &rate1.info && n264.reference.FrameNum == 1);
    s264 = n264;
    /* Same-mode CBR -> CBR: no RESET_BIT, continues P-frame */
    assert(garnet_vt_record_h264_encode(&dev, &sess, cmd, &output, &src, slots, &s264, false, 24, &rateCbr2, qp, &n264) == VK_SUCCESS);
    assert(mock.controlCount == 1 && mock.lastBeginPNext == &rate1.info &&
           mock.lastControlFlags == VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR &&
           mock.lastControlPNext == &rateCbr2.info && n264.reference.FrameNum == 2);
    s264 = n264;
    mock.controlCount = 0;
    /* Mode change CBR -> VBR: ORs RESET_BIT and forces IDR */
    assert(garnet_vt_record_h264_encode(&dev, &sess, cmd, &output, &src, slots, &s264, false, 24, &rateVbr, qp, &n264) == VK_SUCCESS);
    assert(mock.controlCount == 1 && mock.lastBeginPNext == &rateCbr2.info &&
           mock.lastControlFlags == resetRc && mock.lastControlPNext == &rateVbr.info && n264.reference.FrameNum == 0);
    s264 = n264;
    mock.controlCount = 0;
    /* DISABLED with pendingUpdate: always ORs RESET_BIT */
    assert(garnet_vt_record_h264_encode(&dev, &sess, cmd, &output, &src, slots, &s264, false, 24, &rateDisabled, qp, &n264) == VK_SUCCESS);
    assert(mock.controlCount == 1 && mock.lastControlFlags == resetRc && n264.reference.FrameNum == 0);

    /* H.265 */
    mock_reset();
    sess.operation = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
    struct garnet_vt_h265_encode_state s265 = {0}, n265 = {0};
    assert(garnet_vt_record_h265_encode(&dev, &sess, cmd, &output, &src, slots, &s265, false, 24, &rate1, qp, &n265) == VK_SUCCESS);
    s265 = n265;
    mock.controlCount = 0;
    assert(garnet_vt_record_h265_encode(&dev, &sess, cmd, &output, &src, slots, &s265, false, 24, &rateCbr2, qp, &n265) == VK_SUCCESS);
    assert(mock.controlCount == 1 && mock.lastBeginPNext == &rate1.info &&
           mock.lastControlFlags == VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR &&
           mock.lastControlPNext == &rateCbr2.info && n265.reference.PicOrderCntVal == 1);
    s265 = n265;
    mock.controlCount = 0;
    assert(garnet_vt_record_h265_encode(&dev, &sess, cmd, &output, &src, slots, &s265, false, 24, &rateVbr, qp, &n265) == VK_SUCCESS);
    assert(mock.controlCount == 1 && mock.lastControlFlags == resetRc && n265.reference.PicOrderCntVal == 0);
    s265 = n265;
    mock.controlCount = 0;
    assert(garnet_vt_record_h265_encode(&dev, &sess, cmd, &output, &src, slots, &s265, false, 24, &rateDisabled, qp, &n265) == VK_SUCCESS);
    assert(mock.controlCount == 1 && mock.lastControlFlags == resetRc && n265.reference.PicOrderCntVal == 0);

    /* AV1 (including 8192x4352 encode record) */
    mock_reset();
    sess.operation = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
    struct garnet_vt_av1_encode_state sAv1 = {0}, nAv1 = {0};
    assert(garnet_vt_record_av1_encode(&dev, &sess, cmd, &output, &src8k, slots, &sAv1, false, false, 128, &rate1, qp, &nAv1) == VK_SUCCESS);
    sAv1 = nAv1;
    mock.controlCount = 0;
    assert(garnet_vt_record_av1_encode(&dev, &sess, cmd, &output, &src, slots, &sAv1, false, false, 128, &rateCbr2, qp, &nAv1) == VK_SUCCESS);
    assert(mock.controlCount == 1 && mock.lastBeginPNext == &rate1.info &&
           mock.lastControlFlags == VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR &&
           mock.lastControlPNext == &rateCbr2.info && nAv1.reference.OrderHint == 1);
    sAv1 = nAv1;
    mock.controlCount = 0;
    assert(garnet_vt_record_av1_encode(&dev, &sess, cmd, &output, &src, slots, &sAv1, false, false, 128, &rateVbr, qp, &nAv1) == VK_SUCCESS);
    assert(mock.controlCount == 1 && mock.lastControlFlags == resetRc && nAv1.reference.OrderHint == 0);
    sAv1 = nAv1;
    mock.controlCount = 0;
    assert(garnet_vt_record_av1_encode(&dev, &sess, cmd, &output, &src, slots, &sAv1, false, false, 128, &rateDisabled, qp, &nAv1) == VK_SUCCESS);
    assert(mock.controlCount == 1 && mock.lastControlFlags == resetRc && nAv1.reference.OrderHint == 0);

    /* Step-level GPU hang quarantine: unretired pendingStep keeps timeline non-NULL across timeout/DEVICE_LOST */
    mock_reset();
    struct garnet_vt_import_device imports = { .device = dev.device, .proc = mock_dev_proc };
    struct garnet_vt_surface_image pendingStep = {0};
    const VkSemaphore timeline = (VkSemaphore)(uintptr_t)42;
    mock.submitResult = VK_SUCCESS;
    mock.waitResult = VK_TIMEOUT;
    assert(garnet_vt_submit_frame(&dev, &pendingStep.frame, cmd, timeline, 1) == VK_SUCCESS);
    assert(garnet_vt_retire_surface_image(&imports, &pendingStep, 2000000000ull) == VK_TIMEOUT);
    assert(pendingStep.frame.timeline == timeline && pendingStep.frame.value == 1);
    /* Teardown non-blocking poll (timeout=0) must still refuse to free while GPU is hung */
    assert(garnet_vt_retire_surface_image(&imports, &pendingStep, 0) == VK_TIMEOUT && mock.lastWaitTimeout == 0);
    assert(pendingStep.frame.timeline == timeline);
    /* Once GPU completes, retirement clears quarantine */
    mock.waitResult = VK_SUCCESS;
    assert(garnet_vt_retire_surface_image(&imports, &pendingStep, 0) == VK_SUCCESS);
    assert(pendingStep.frame.timeline == VK_NULL_HANDLE);
    /* DEVICE_LOST on submit also arms quarantine timeline */
    mock.submitResult = VK_ERROR_DEVICE_LOST;
    mock.waitResult = VK_ERROR_DEVICE_LOST;
    assert(garnet_vt_submit_frame(&dev, &pendingStep.frame, cmd, timeline, 2) == VK_ERROR_DEVICE_LOST);
    assert(pendingStep.frame.timeline == timeline && pendingStep.frame.value == 2);
    assert(garnet_vt_retire_surface_image(&imports, &pendingStep, 0) == VK_ERROR_DEVICE_LOST);
    assert(pendingStep.frame.timeline == timeline);
}

static void test_encoder_min_extent_rgba_and_bframe_reorder(void) {
    /* Sub-minCodedExtent HEVC padding (320x180 -> 384x180) with SPS conformance window cropping */
    VkExtent2D coded = {0, 0};
    assert(garnet_vt_encode_coded_extent('hvc1', (VkExtent2D){320, 180}, (VkExtent2D){384, 128},
                                         (VkExtent2D){8192, 4352}, &coded));
    assert(coded.width == 384 && coded.height == 180);
    assert(garnet_vt_encode_coded_extent('hvc1', (VkExtent2D){320, 96}, (VkExtent2D){384, 128},
                                         (VkExtent2D){8192, 4352}, &coded));
    assert(coded.width == 384 && coded.height == 128);
    assert(!garnet_vt_encode_coded_extent('hvc1', (VkExtent2D){321, 180}, (VkExtent2D){384, 128},
                                          (VkExtent2D){8192, 4352}, &coded));
    assert(!garnet_vt_encode_coded_extent('hvc1', (VkExtent2D){8194, 180}, (VkExtent2D){384, 128},
                                          (VkExtent2D){8192, 4352}, &coded));
    assert(!garnet_vt_encode_coded_extent('hvc1', (VkExtent2D){320, 180}, (VkExtent2D){384, 128},
                                          (VkExtent2D){256, 4352}, &coded));

    struct garnet_vt_h265_encoder h265Cropped;
    assert(garnet_vt_h265_encode_parameters_cropped(&h265Cropped, (VkExtent2D){384, 180}, (VkExtent2D){320, 180},
                                                    8, STD_VIDEO_H265_LEVEL_IDC_4_0, NULL) == VK_SUCCESS);
    assert(h265Cropped.sps.pic_width_in_luma_samples == 384 &&
           h265Cropped.sps.pic_height_in_luma_samples == 180 &&
           h265Cropped.sps.flags.conformance_window_flag == 1 &&
           h265Cropped.sps.conf_win_left_offset == 0 &&
           h265Cropped.sps.conf_win_right_offset == 32 &&
           h265Cropped.sps.conf_win_top_offset == 0 &&
           h265Cropped.sps.conf_win_bottom_offset == 0);
    assert(garnet_vt_h265_encode_parameters_cropped(&h265Cropped, (VkExtent2D){384, 180}, (VkExtent2D){386, 180},
                                                    8, STD_VIDEO_H265_LEVEL_IDC_4_0, NULL) ==
           VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR);

    struct garnet_vt_h264_encoder h264Cropped;
    assert(garnet_vt_h264_encode_parameters_cropped(&h264Cropped, (VkExtent2D){384, 180}, (VkExtent2D){320, 180},
                                                    STD_VIDEO_H264_PROFILE_IDC_HIGH, STD_VIDEO_H264_LEVEL_IDC_4_0,
                                                    true, false, 2, NULL) == VK_SUCCESS);
    assert(h264Cropped.sps.max_num_ref_frames == 2 &&
           h264Cropped.sps.flags.frame_cropping_flag == 1 &&
           h264Cropped.sps.frame_crop_right_offset == 32 &&
           h264Cropped.sps.frame_crop_bottom_offset == 6);

    /* Packed 32-bit RGBA IOSurface staging pitch and Vulkan format mapping */
    assert(garnet_vt_packed_surface_pitch(320, 4, 256) == 1280);
    assert(garnet_vt_packed_surface_pitch(64, 4, 256) == 256);
    assert(garnet_vt_packed_surface_pitch(65, 4, 256) == 512);
    assert(garnet_vt_packed_surface_pitch(0, 4, 256) == 0);
    assert(garnet_vt_packed_surface_pitch(320, 0, 256) == 0);
    assert(garnet_vt_packed_surface_pitch(320, 4, 0) == 0);
    uint32_t rgbaDepth = 0;
    bool rgbaFull = false;
    assert(garnet_vt_encode_surface_format_range('RGBA', &rgbaDepth, &rgbaFull) == VK_FORMAT_R8G8B8A8_UNORM &&
           rgbaDepth == 8 && !rgbaFull);
    assert(garnet_vt_encode_surface_format_range('BGRA', &rgbaDepth, &rgbaFull) == VK_FORMAT_B8G8R8A8_UNORM &&
           rgbaDepth == 8 && !rgbaFull);

    /* Codec support & DPB slot sizing across H.264, HEVC, AV1, and unsupported fourcc. */
    struct garnet_vt_reorder_queue q;
    assert(garnet_vt_reorder_codec_supported('hvc1'));
    assert(garnet_vt_reorder_codec_supported('avc1'));
    assert(garnet_vt_reorder_codec_supported('av01'));
    assert(!garnet_vt_reorder_codec_supported('vp09'));
    assert(!garnet_vt_reorder_init(&q, 'vp09', 1));
    assert(garnet_vt_reorder_init(&q, 'hvc1', 0) && !q.enabled && q.maxBFrames == 0);
    assert(garnet_vt_reorder_init(&q, 'hvc1', 1) && q.enabled && q.maxBFrames == 1);
    assert(garnet_vt_reorder_init(&q, 'hvc1', 3) && q.enabled && q.maxBFrames == GARNET_VT_REORDER_MAX_B);
    assert(garnet_vt_reorder_init(&q, 'av01', 3) && q.enabled && q.maxBFrames == 2);
    assert(garnet_vt_reorder_init(&q, 'avc1', 5) && q.enabled && q.maxBFrames == GARNET_VT_REORDER_MAX_B);
    assert(garnet_vt_reorder_dpb_slots_for_max_b(0) == 2 &&
           garnet_vt_reorder_dpb_slots_for_max_b(1) == 3 &&
           garnet_vt_reorder_dpb_slots_for_max_b(2) == 3 &&
           garnet_vt_reorder_dpb_slots_for_max_b(3) == 4);
    assert(!garnet_vt_reorder_init(NULL, 'avc1', 1));

    /* H.264 B-frame reorder queue (maxB=2): DTS monotonicity, DTS<=PTS, DPB slot disjointness, forced IDR & EOS flush */
    assert(garnet_vt_reorder_init(&q, 'avc1', 2) && q.enabled && q.maxBFrames == 2);
    const int64_t ptsSeq[] = { 0, 1000, 2000, 3500, 5000, 6000, 7000, 8000, 9000, 10000 };
    const size_t nFrames = sizeof(ptsSeq) / sizeof(ptsSeq[0]);
    struct garnet_vt_reorder_job emitted[16];
    uint32_t totalEmitted = 0;
    for (size_t i = 0; i < nFrames; ++i) {
        const struct garnet_vt_reorder_input in = {
            .frame = (void *)(uintptr_t)(i + 1),
            .image = (void *)(uintptr_t)(0x100 + i),
            .pts = { .value = ptsSeq[i], .timescale = 30000 },
            .duration = { .value = 1000, .timescale = 30000 },
            .forceKey = (i == 5), /* mid-GOP forced IDR with 1 pending B-frame */
        };
        struct garnet_vt_reorder_job batch[GARNET_VT_REORDER_MAX_EMIT];
        uint32_t count = 0;
        assert(garnet_vt_reorder_push(&q, &in, batch, &count));
        assert(totalEmitted + count <= 16);
        memcpy(&emitted[totalEmitted], batch, count * sizeof(batch[0]));
        totalEmitted += count;
    }
    /* Flush remaining 1 pending frame at EOS */
    {
        struct garnet_vt_reorder_job batch[GARNET_VT_REORDER_MAX_EMIT];
        uint32_t count = 0;
        garnet_vt_reorder_flush(&q, batch, &count);
        assert(count == 1);
        memcpy(&emitted[totalEmitted], batch, count * sizeof(batch[0]));
        totalEmitted += count;
    }
    assert(totalEmitted == nFrames);
    /* Verify decode order:
     * 0: IDR(pts 0), 1: P(pts 3500), 2: B(pts 1000), 3: B(pts 2000),
     * 4: flushed P(pts 5000), 5: forced IDR(pts 6000),
     * 6: P(pts 9000), 7: B(pts 7000), 8: B(pts 8000), 9: EOS flushed P(pts 10000) */
    assert(emitted[0].picType == GARNET_VT_ENC_PIC_IDR && emitted[0].input.pts.value == 0 && emitted[0].h264FrameNum == 0);
    assert(emitted[1].picType == GARNET_VT_ENC_PIC_P && emitted[1].input.pts.value == 3500 && emitted[1].h264FrameNum == 1);
    assert(emitted[2].picType == GARNET_VT_ENC_PIC_B && emitted[2].input.pts.value == 1000 && emitted[2].h264FrameNum == 2);
    assert(emitted[3].picType == GARNET_VT_ENC_PIC_B && emitted[3].input.pts.value == 2000 && emitted[3].h264FrameNum == 2);
    assert(emitted[4].picType == GARNET_VT_ENC_PIC_P && emitted[4].input.pts.value == 5000 && emitted[4].h264FrameNum == 2);
    assert(emitted[5].picType == GARNET_VT_ENC_PIC_IDR && emitted[5].input.pts.value == 6000 &&
           emitted[5].h264FrameNum == 0 && emitted[5].h264IdrId == 1);
    assert(emitted[6].picType == GARNET_VT_ENC_PIC_P && emitted[6].input.pts.value == 9000);
    assert(emitted[7].picType == GARNET_VT_ENC_PIC_B && emitted[7].input.pts.value == 7000);
    assert(emitted[8].picType == GARNET_VT_ENC_PIC_B && emitted[8].input.pts.value == 8000);
    assert(emitted[9].picType == GARNET_VT_ENC_PIC_P && emitted[9].input.pts.value == 10000);

    for (uint32_t i = 0; i < totalEmitted; ++i) {
        assert(garnet_vt_timestamp_compare(emitted[i].dts, emitted[i].input.pts) <= 0);
        if (i > 0) assert(garnet_vt_timestamp_compare(emitted[i].dts, emitted[i - 1].dts) > 0);
        if (emitted[i].picType == GARNET_VT_ENC_PIC_B) {
            assert(!emitted[i].isReference);
            assert(emitted[i].setupSlot == 2 && emitted[i].l0Slot >= 0 && emitted[i].l1Slot >= 0);
            assert(emitted[i].l0Slot != emitted[i].l1Slot &&
                   emitted[i].setupSlot != (uint8_t)emitted[i].l0Slot &&
                   emitted[i].setupSlot != (uint8_t)emitted[i].l1Slot);
        }
    }

    /* H.264 EOS flush with 2 pending frames (promotes last to P, keeps first as B) */
    assert(garnet_vt_reorder_init(&q, 'avc1', 2));
    struct garnet_vt_reorder_job flushBatch[GARNET_VT_REORDER_MAX_EMIT];
    uint32_t flushCount = 0;
    for (int i = 0; i < 3; ++i) {
        const struct garnet_vt_reorder_input in = {
            .frame = (void *)(uintptr_t)(i + 1), .image = (void *)(uintptr_t)(i + 1),
            .pts = { .value = i * 1000, .timescale = 30000 }, .duration = { .value = 1000, .timescale = 30000 },
        };
        assert(garnet_vt_reorder_push(&q, &in, flushBatch, &flushCount));
    }
    garnet_vt_reorder_flush(&q, flushBatch, &flushCount);
    assert(flushCount == 2 && flushBatch[0].picType == GARNET_VT_ENC_PIC_P && flushBatch[0].input.pts.value == 2000 &&
           flushBatch[1].picType == GARNET_VT_ENC_PIC_B && flushBatch[1].input.pts.value == 1000);

    /* AV1 B-frame reorder queue: hidden ALTREF P + 2 compound B + show_existing_frame OBU */
    assert(garnet_vt_reorder_init(&q, 'av01', 2) && q.enabled);
    struct garnet_vt_reorder_job av1Batch[GARNET_VT_REORDER_MAX_EMIT];
    uint32_t av1Count = 0;
    for (int i = 0; i < 4; ++i) {
        const struct garnet_vt_reorder_input in = {
            .frame = (void *)(uintptr_t)(i + 1), .image = (void *)(uintptr_t)(0x200 + i),
            .pts = { .value = i * 1000, .timescale = 30000 }, .duration = { .value = 1000, .timescale = 30000 },
        };
        assert(garnet_vt_reorder_push(&q, &in, av1Batch, &av1Count));
        if (i == 0) {
            assert(av1Count == 1 && av1Batch[0].picType == GARNET_VT_ENC_PIC_IDR && !av1Batch[0].av1HiddenAltref);
        } else if (i == 1 || i == 2) {
            assert(av1Count == 0);
        } else {
            assert(av1Count == 4);
            assert(av1Batch[0].picType == GARNET_VT_ENC_PIC_P && av1Batch[0].av1HiddenAltref &&
                   av1Batch[0].setupSlot == 1 && av1Batch[0].l0Slot == 0 && av1Batch[0].input.pts.value == 3000);
            assert(av1Batch[1].picType == GARNET_VT_ENC_PIC_B && !av1Batch[1].isReference &&
                   av1Batch[1].setupSlot == 2 && av1Batch[1].l0Slot == 0 && av1Batch[1].l1Slot == 1 &&
                   av1Batch[1].input.pts.value == 1000);
            assert(av1Batch[2].picType == GARNET_VT_ENC_PIC_B && !av1Batch[2].isReference &&
                   av1Batch[2].setupSlot == 2 && av1Batch[2].l0Slot == 0 && av1Batch[2].l1Slot == 1 &&
                   av1Batch[2].input.pts.value == 2000);
            assert(av1Batch[3].av1EmitShowExisting && av1Batch[3].showExistingMapIdx == 1 &&
                   av1Batch[3].input.image == NULL && av1Batch[3].input.frame == (void *)(uintptr_t)4 &&
                   av1Batch[3].input.pts.value == 3000);
        }
    }
    uint8_t showObu[3];
    assert(garnet_vt_av1_write_show_existing_obu(1, showObu) == 3);
    assert(showObu[0] == 0x1Au && showObu[1] == 0x01u && showObu[2] == 0x98u);
    assert(garnet_vt_av1_write_show_existing_obu(0, showObu) == 3 && showObu[0] == 0x1Au && showObu[2] == 0x88u);

    /* Mock Vulkan H.264 B-slice and AV1 bidirectional compound command recording */
    const struct garnet_video_device dev = make_mock_device();
    const VkVideoPictureResourceInfoKHR src = { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
        .codedExtent = {384, 180}, .imageViewBinding = (VkImageView)(uintptr_t)1 };
    const VkVideoPictureResourceInfoKHR slots3[3] = {
        { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = {384, 180}, .imageViewBinding = (VkImageView)(uintptr_t)2 },
        { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = {384, 180}, .imageViewBinding = (VkImageView)(uintptr_t)3 },
        { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = {384, 180}, .imageViewBinding = (VkImageView)(uintptr_t)4 },
    };
    uint8_t outBuf[512];
    const struct garnet_vt_bitstream output = { .buffer = (VkBuffer)(uintptr_t)5, .mapping = outBuf, .bytes = sizeof(outBuf) };
    const VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)6;
    const VkQueryPool qp = (VkQueryPool)(uintptr_t)7;

    mock_reset();
    struct garnet_vt_session sess = { .handle = (VkVideoSessionKHR)(uintptr_t)8,
        .parameters = (VkVideoSessionParametersKHR)(uintptr_t)9,
        .operation = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR,
        .bitstreamOffsetAlignment = 128, .bitstreamSizeAlignment = 256 };
    StdVideoEncodeH264ReferenceInfo h264Refs[3] = {0};
    struct garnet_vt_h264_encode_pic h264Pic = {
        .dpbSlotCount = 3, .setupSlot = 0, .l0Slot = -1, .l1Slot = -1,
        .pictureType = STD_VIDEO_H264_PICTURE_TYPE_IDR, .isReference = true,
        .frameNum = 0, .poc = 0, .idrId = 0, .initialized = false, .dpbRefs = h264Refs,
    };
    assert(garnet_vt_record_h264_encode_pic(&dev, &sess, cmd, &output, &src, slots3, &h264Pic, 24, NULL, qp, &h264Refs[0]) == VK_SUCCESS);
    h264Pic = (struct garnet_vt_h264_encode_pic){
        .dpbSlotCount = 3, .setupSlot = 1, .l0Slot = 0, .l1Slot = -1,
        .pictureType = STD_VIDEO_H264_PICTURE_TYPE_P, .isReference = true,
        .frameNum = 1, .poc = 6, .idrId = 0, .initialized = true, .dpbRefs = h264Refs,
    };
    assert(garnet_vt_record_h264_encode_pic(&dev, &sess, cmd, &output, &src, slots3, &h264Pic, 24, NULL, qp, &h264Refs[1]) == VK_SUCCESS);
    h264Pic = (struct garnet_vt_h264_encode_pic){
        .dpbSlotCount = 3, .setupSlot = 2, .l0Slot = 0, .l1Slot = 1,
        .pictureType = STD_VIDEO_H264_PICTURE_TYPE_B, .isReference = false,
        .frameNum = 2, .poc = 2, .idrId = 0, .initialized = true, .dpbRefs = h264Refs,
    };
    assert(garnet_vt_record_h264_encode_pic(&dev, &sess, cmd, &output, &src, slots3, &h264Pic, 24, NULL, qp, &h264Refs[2]) == VK_SUCCESS);
    assert(mock.hasLastEncH264 && mock.hasLastEncSetup && mock.lastEncSetupSlot == 2);
    assert(mock.lastBeginRefCount == 3 && mock.lastEncRefCount == 2);
    assert(mock.lastEncRefSlots[0] == 0 && mock.lastEncRefSlots[1] == 1);
    assert(mock.lastEncH264Pic.primary_pic_type == STD_VIDEO_H264_PICTURE_TYPE_B &&
           mock.lastEncH264Pic.flags.is_reference == 0 &&
           mock.lastEncH264SliceType == STD_VIDEO_H264_SLICE_TYPE_B &&
           mock.lastEncH264L0 == 0 && mock.lastEncH264L1 == 1);
    /* Reject B-frame when setupSlot collides with L0 or dpbSlotCount < 3 */
    h264Pic.setupSlot = 0;
    assert(garnet_vt_record_h264_encode_pic(&dev, &sess, cmd, &output, &src, slots3, &h264Pic, 24, NULL, qp, &h264Refs[2]) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
    h264Pic.setupSlot = 2;
    h264Pic.dpbSlotCount = 2;
    assert(garnet_vt_record_h264_encode_pic(&dev, &sess, cmd, &output, &src, slots3, &h264Pic, 24, NULL, qp, &h264Refs[2]) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    /* H.264 3-B hierarchical pyramid: SPS VUI bitstream_restriction_flag + P-anchor RPLM L0 & MMCO unmarking */
    struct garnet_vt_h264_encoder h264PyrEnc;
    assert(garnet_vt_h264_encode_parameters_cropped(&h264PyrEnc, (VkExtent2D){1920, 1080}, (VkExtent2D){1920, 1080},
                                                    STD_VIDEO_H264_PROFILE_IDC_HIGH, STD_VIDEO_H264_LEVEL_IDC_4_1,
                                                    true, false, 3, NULL) == VK_SUCCESS);
    assert(h264PyrEnc.sps.flags.vui_parameters_present_flag == 1 &&
           h264PyrEnc.vui.flags.bitstream_restriction_flag == 1 &&
           h264PyrEnc.vui.max_num_reorder_frames == 2 &&
           h264PyrEnc.vui.max_dec_frame_buffering == 3);
    assert(garnet_vt_reorder_init(&q, 'avc1', 3) && q.enabled && q.maxBFrames == 3);
    struct garnet_vt_reorder_job avcPyr[16];
    uint32_t avcPyrCount = 0;
    for (int i = 0; i < 9; ++i) {
        const struct garnet_vt_reorder_input in = {
            .frame = (void *)(uintptr_t)(i + 1), .image = (void *)(uintptr_t)(0x400 + i),
            .pts = { .value = i * 1001, .timescale = 24000 }, .duration = { .value = 1001, .timescale = 24000 },
        };
        struct garnet_vt_reorder_job batch[GARNET_VT_REORDER_MAX_EMIT];
        uint32_t count = 0;
        assert(garnet_vt_reorder_push(&q, &in, batch, &count));
        memcpy(&avcPyr[avcPyrCount], batch, count * sizeof(batch[0]));
        avcPyrCount += count;
    }
    assert(avcPyrCount == 9);
    /* Mini-GOP 0 anchor P (index 1, fn=1): no prior midRef or prevAnchor to unmark. */
    assert(avcPyr[1].picType == GARNET_VT_ENC_PIC_P && avcPyr[1].h264FrameNum == 1 && avcPyr[1].h264UnmarkCount == 0);
    /* Mini-GOP 1 anchor P (index 5, fn=3, l0=slot1 fn=1): must unmark midRef(fn=2) and oldAnchor(fn=0). */
    assert(avcPyr[5].picType == GARNET_VT_ENC_PIC_P && avcPyr[5].h264FrameNum == 3 &&
           avcPyr[5].l0Slot == 1 && avcPyr[5].h264UnmarkCount == 2 &&
           avcPyr[5].h264UnmarkFrameNums[0] == 2 && avcPyr[5].h264UnmarkFrameNums[1] == 0);
    const VkVideoPictureResourceInfoKHR slots4Avc[4] = {
        { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = {384, 180}, .imageViewBinding = (VkImageView)(uintptr_t)2 },
        { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = {384, 180}, .imageViewBinding = (VkImageView)(uintptr_t)3 },
        { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = {384, 180}, .imageViewBinding = (VkImageView)(uintptr_t)4 },
        { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = {384, 180}, .imageViewBinding = (VkImageView)(uintptr_t)5 },
    };
    StdVideoEncodeH264ReferenceInfo h264PyrRefs[4] = {0};
    for (uint32_t j = 0; j <= 5; ++j) {
        const StdVideoH264PictureType pt =
            avcPyr[j].picType == GARNET_VT_ENC_PIC_IDR ? STD_VIDEO_H264_PICTURE_TYPE_IDR :
            avcPyr[j].picType == GARNET_VT_ENC_PIC_B ? STD_VIDEO_H264_PICTURE_TYPE_B :
            STD_VIDEO_H264_PICTURE_TYPE_P;
        const struct garnet_vt_h264_encode_pic p = {
            .dpbSlotCount = 4, .setupSlot = avcPyr[j].setupSlot,
            .l0Slot = avcPyr[j].l0Slot, .l1Slot = avcPyr[j].l1Slot,
            .pictureType = pt, .isReference = avcPyr[j].isReference,
            .frameNum = avcPyr[j].h264FrameNum, .poc = (int32_t)(avcPyr[j].displayOrder * 2u),
            .idrId = avcPyr[j].h264IdrId,
            .unmarkCount = avcPyr[j].h264UnmarkCount,
            .unmarkFrameNums = { avcPyr[j].h264UnmarkFrameNums[0], avcPyr[j].h264UnmarkFrameNums[1] },
            .initialized = (j > 0), .dpbRefs = h264PyrRefs,
        };
        assert(garnet_vt_record_h264_encode_pic(&dev, &sess, cmd, &output, &src, slots4Avc, &p, 24, NULL, qp,
                                                &h264PyrRefs[p.setupSlot]) == VK_SUCCESS);
    }
    assert(mock.hasLastEncH264 && mock.lastEncH264RplmL0 && mock.lastEncH264RplmL0Count == 1 &&
           mock.lastEncH264RplmL0Ops[0].modification_of_pic_nums_idc ==
               STD_VIDEO_H264_MODIFICATION_OF_PIC_NUMS_IDC_SHORT_TERM_SUBTRACT &&
           mock.lastEncH264RplmL0Ops[0].abs_diff_pic_num_minus1 == 1);
    assert(mock.lastEncH264MmcoCount == 3 &&
           mock.lastEncH264MmcoOps[0].memory_management_control_operation ==
               STD_VIDEO_H264_MEM_MGMT_CONTROL_OP_UNMARK_SHORT_TERM &&
           mock.lastEncH264MmcoOps[0].difference_of_pic_nums_minus1 == 0 &&
           mock.lastEncH264MmcoOps[1].memory_management_control_operation ==
               STD_VIDEO_H264_MEM_MGMT_CONTROL_OP_UNMARK_SHORT_TERM &&
           mock.lastEncH264MmcoOps[1].difference_of_pic_nums_minus1 == 2 &&
           mock.lastEncH264MmcoOps[2].memory_management_control_operation ==
               STD_VIDEO_H264_MEM_MGMT_CONTROL_OP_END);

    mock_reset();
    sess.operation = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
    StdVideoEncodeAV1ReferenceInfo av1Refs[3] = {0};
    struct garnet_vt_av1_encode_pic av1Pic = {
        .dpbSlotCount = 3, .setupSlot = 0, .l0Slot = -1, .l1Slot = -1,
        .keyframe = true, .showFrame = true, .showableFrame = false, .isReference = true,
        .orderHint = 0, .displayExtent = {320, 180}, .initialized = false, .dpbRefs = av1Refs,
    };
    assert(garnet_vt_record_av1_encode_pic(&dev, &sess, cmd, &output, &src, slots3, &av1Pic, 128, NULL, qp, &av1Refs[0]) == VK_SUCCESS);
    /* Hidden ALTREF P into slot 1 */
    av1Pic = (struct garnet_vt_av1_encode_pic){
        .dpbSlotCount = 3, .setupSlot = 1, .l0Slot = 0, .l1Slot = -1,
        .keyframe = false, .showFrame = false, .showableFrame = true, .isReference = true,
        .orderHint = 3, .displayExtent = {320, 180}, .initialized = true, .dpbRefs = av1Refs,
    };
    assert(garnet_vt_record_av1_encode_pic(&dev, &sess, cmd, &output, &src, slots3, &av1Pic, 128, NULL, qp, &av1Refs[1]) == VK_SUCCESS);
    assert(mock.hasLastEncAv1 && mock.lastEncAv1Pic.flags.show_frame == 0 &&
           mock.lastEncAv1Pic.flags.showable_frame == 1 && mock.lastEncAv1Pic.refresh_frame_flags == (1u << 1) &&
           mock.lastEncAv1Pic.flags.render_and_frame_size_different == 1 &&
           mock.lastEncAv1Pic.render_width_minus_1 == 319 && mock.lastEncAv1Pic.render_height_minus_1 == 179);
    /* Bidirectional compound B into slot 2 referencing LAST=0, ALTREF=1 */
    av1Pic = (struct garnet_vt_av1_encode_pic){
        .dpbSlotCount = 3, .setupSlot = 2, .l0Slot = 0, .l1Slot = 1,
        .keyframe = false, .showFrame = true, .showableFrame = false, .isReference = false,
        .orderHint = 1, .displayExtent = {320, 180}, .initialized = true, .dpbRefs = av1Refs,
    };
    assert(garnet_vt_record_av1_encode_pic(&dev, &sess, cmd, &output, &src, slots3, &av1Pic, 128, NULL, qp, &av1Refs[2]) == VK_SUCCESS);
    assert(mock.hasLastEncAv1 && mock.hasLastEncSetup && mock.lastEncSetupSlot == 2);
    assert(mock.lastBeginRefCount == 3 && mock.lastEncRefCount == 2);
    assert(mock.lastEncAv1PredMode == VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_BIDIRECTIONAL_COMPOUND_KHR &&
           mock.lastEncAv1RateGroup == VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_BIPREDICTIVE_KHR &&
           mock.lastEncAv1RefSlots[0] == 0 && mock.lastEncAv1RefSlots[6] == 1 &&
           mock.lastEncAv1RefSlots[1] == -1 && mock.lastEncAv1RefSlots[5] == -1 &&
           mock.lastEncAv1Pic.ref_frame_idx[0] == 0 && mock.lastEncAv1Pic.ref_frame_idx[6] == 1 &&
           mock.lastEncAv1Pic.flags.show_frame == 1 && mock.lastEncAv1Pic.refresh_frame_flags == 0);

    /* HEVC hierarchical 3-B pyramid reorder queue (I P B_ref(Tid=1) B(Tid=2) B(Tid=2)) + Vulkan H.265 B-slice recording */
    assert(garnet_vt_reorder_init(&q, 'hvc1', 3) && q.enabled && q.maxBFrames == 3);
    struct garnet_vt_reorder_job hevcEmitted[16];
    uint32_t hevcTotal = 0;
    for (int i = 0; i < 9; ++i) {
        const struct garnet_vt_reorder_input in = {
            .frame = (void *)(uintptr_t)(i + 1),
            .image = (void *)(uintptr_t)(0x300 + i),
            .pts = { .value = i * 1000, .timescale = 30000 },
            .duration = { .value = 1000, .timescale = 30000 },
            .forceKey = false,
        };
        struct garnet_vt_reorder_job batch[GARNET_VT_REORDER_MAX_EMIT];
        uint32_t count = 0;
        assert(garnet_vt_reorder_push(&q, &in, batch, &count));
        memcpy(&hevcEmitted[hevcTotal], batch, count * sizeof(batch[0]));
        hevcTotal += count;
    }
    assert(hevcTotal == 9);
    /* Mini-GOP 0 decode order: IDR(0), P(4,Tid=0,slot=1), B_ref(2,Tid=1,slot=2), B(1,Tid=2,slot=3), B(3,Tid=2,slot=3) */
    assert(hevcEmitted[0].picType == GARNET_VT_ENC_PIC_IDR && hevcEmitted[0].displayOrder == 0 &&
           hevcEmitted[0].temporalId == 0 && hevcEmitted[0].setupSlot == 0 && hevcEmitted[0].isReference);
    assert(hevcEmitted[1].picType == GARNET_VT_ENC_PIC_P && hevcEmitted[1].displayOrder == 4 &&
           hevcEmitted[1].temporalId == 0 && hevcEmitted[1].setupSlot == 1 &&
           hevcEmitted[1].l0Slot == 0 && hevcEmitted[1].l1Slot == -1 && hevcEmitted[1].isReference);
    assert(hevcEmitted[2].picType == GARNET_VT_ENC_PIC_B && hevcEmitted[2].displayOrder == 2 &&
           hevcEmitted[2].temporalId == 1 && hevcEmitted[2].setupSlot == 2 &&
           hevcEmitted[2].l0Slot == 0 && hevcEmitted[2].l1Slot == 1 && hevcEmitted[2].isReference);
    assert(hevcEmitted[3].picType == GARNET_VT_ENC_PIC_B && hevcEmitted[3].displayOrder == 1 &&
           hevcEmitted[3].temporalId == 2 && hevcEmitted[3].setupSlot == 3 &&
           hevcEmitted[3].l0Slot == 0 && hevcEmitted[3].l1Slot == 2 && !hevcEmitted[3].isReference);
    assert(hevcEmitted[4].picType == GARNET_VT_ENC_PIC_B && hevcEmitted[4].displayOrder == 3 &&
           hevcEmitted[4].temporalId == 2 && hevcEmitted[4].setupSlot == 3 &&
           hevcEmitted[4].l0Slot == 2 && hevcEmitted[4].l1Slot == 1 && !hevcEmitted[4].isReference);
    for (uint32_t i = 0; i < hevcTotal; ++i) {
        assert(garnet_vt_timestamp_compare(hevcEmitted[i].dts, hevcEmitted[i].input.pts) <= 0);
        if (i > 0) assert(garnet_vt_timestamp_compare(hevcEmitted[i].dts, hevcEmitted[i - 1].dts) > 0);
    }

    /* HEVC GOP parameter generation (VPS/SPS DPB buffering, reorder pics, sub-layers) */
    struct garnet_vt_h265_encoder hevcEnc;
    assert(garnet_vt_h265_encode_parameters_gop(&hevcEnc, (VkExtent2D){1920, 1088}, (VkExtent2D){1920, 1080},
                                                10, STD_VIDEO_H265_LEVEL_IDC_5_1, 4, 2, 3, NULL) == VK_SUCCESS);
    assert(hevcEnc.vps.vps_max_sub_layers_minus1 == 2 && hevcEnc.sps.sps_max_sub_layers_minus1 == 2);
    assert(hevcEnc.manager.max_dec_pic_buffering_minus1[0] == 3 && hevcEnc.manager.max_num_reorder_pics[0] == 2);
    assert(hevcEnc.manager.max_dec_pic_buffering_minus1[2] == 3 && hevcEnc.manager.max_num_reorder_pics[2] == 2);
    /* Reject maxNumReorderPics >= maxDecPicBuffering and maxSubLayers > 4 */
    assert(garnet_vt_h265_encode_parameters_gop(&hevcEnc, (VkExtent2D){1920, 1088}, (VkExtent2D){1920, 1080},
                                                10, STD_VIDEO_H265_LEVEL_IDC_5_1, 3, 3, 2, NULL) ==
           VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR);
    assert(garnet_vt_h265_encode_parameters_gop(&hevcEnc, (VkExtent2D){1920, 1088}, (VkExtent2D){1920, 1080},
                                                10, STD_VIDEO_H265_LEVEL_IDC_5_1, 4, 2, 5, NULL) ==
           VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR);

    /* Record full HEVC hierarchical 3-B pyramid (IDR -> P -> B_ref -> B_left -> B_right) */
    const VkVideoPictureResourceInfoKHR slots4[4] = {
        { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = {384, 180}, .imageViewBinding = (VkImageView)(uintptr_t)2 },
        { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = {384, 180}, .imageViewBinding = (VkImageView)(uintptr_t)3 },
        { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = {384, 180}, .imageViewBinding = (VkImageView)(uintptr_t)4 },
        { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = {384, 180}, .imageViewBinding = (VkImageView)(uintptr_t)5 },
    };
    mock_reset();
    sess.operation = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
    StdVideoEncodeH265ReferenceInfo hevcRefs[4] = {0};
    for (uint32_t i = 0; i < 5; ++i) {
        const struct garnet_vt_reorder_job *j = &hevcEmitted[i];
        const StdVideoH265PictureType pt =
            j->picType == GARNET_VT_ENC_PIC_IDR ? STD_VIDEO_H265_PICTURE_TYPE_IDR :
            j->picType == GARNET_VT_ENC_PIC_B ? STD_VIDEO_H265_PICTURE_TYPE_B :
            STD_VIDEO_H265_PICTURE_TYPE_P;
        const struct garnet_vt_h265_encode_pic hp = {
            .dpbSlotCount = 4, .setupSlot = j->setupSlot, .l0Slot = j->l0Slot, .l1Slot = j->l1Slot,
            .hasKeepPosRef = j->hasKeepPosRef, .keepPosRefSlot = j->keepPosRefSlot,
            .pictureType = pt, .isReference = j->isReference, .temporalId = j->temporalId,
            .poc = (int32_t)j->displayOrder, .initialized = (i > 0), .dpbRefs = hevcRefs,
        };
        assert(garnet_vt_record_h265_encode_pic(&dev, &sess, cmd, &output, &src, slots4, &hp, 26, NULL, qp,
                                                &hevcRefs[j->setupSlot]) == VK_SUCCESS);
        if (i == 1) {
            /* Anchor P(4) referencing IDR(0): delta_poc_s0 = 4 -> delta_poc_s0_minus1 = 3 */
            assert(mock.hasLastEncH265 && mock.lastEncH265SliceType == STD_VIDEO_H265_SLICE_TYPE_P &&
                   mock.lastEncH265StRps.num_negative_pics == 1 && mock.lastEncH265StRps.num_positive_pics == 0 &&
                   mock.lastEncH265StRps.delta_poc_s0_minus1[0] == 3 && mock.lastEncH265L0 == 0);
        } else if (i == 2) {
            /* Mid B_ref(2) referencing L0=IDR(0), L1=P(4): delta_s0=2 (-1->1), delta_s1=2 (-1->1), is_ref=1, Tid=1 */
            assert(mock.hasLastEncH265 && mock.lastEncH265SliceType == STD_VIDEO_H265_SLICE_TYPE_B &&
                   mock.lastEncH265Pic.flags.is_reference == 1 && mock.lastEncH265Pic.TemporalId == 1 &&
                   mock.lastEncH265StRps.num_negative_pics == 1 && mock.lastEncH265StRps.num_positive_pics == 1 &&
                   mock.lastEncH265StRps.delta_poc_s0_minus1[0] == 1 && mock.lastEncH265StRps.delta_poc_s1_minus1[0] == 1 &&
                   mock.lastEncH265L0 == 0 && mock.lastEncH265L1 == 1 && mock.lastEncSetupSlot == 2);
        } else if (i == 3) {
            /* Left leaf B(1): L0=IDR(0), L1=B_ref(2), and retains P(4) as unused positive ref (bit 1 = 0). */
            assert(j->hasKeepPosRef && j->keepPosRefSlot == 1);
            assert(mock.hasLastEncH265 && mock.lastEncH265SliceType == STD_VIDEO_H265_SLICE_TYPE_B &&
                   mock.lastEncH265Pic.flags.is_reference == 0 && mock.lastEncH265Pic.TemporalId == 2 &&
                   mock.lastEncH265StRps.num_negative_pics == 1 && mock.lastEncH265StRps.num_positive_pics == 2 &&
                   mock.lastEncH265StRps.delta_poc_s0_minus1[0] == 0 &&
                   mock.lastEncH265StRps.delta_poc_s1_minus1[0] == 0 &&
                   mock.lastEncH265StRps.delta_poc_s1_minus1[1] == 1 &&
                   mock.lastEncH265StRps.used_by_curr_pic_s1_flag == 1u &&
                   mock.lastEncH265L0 == 0 && mock.lastEncH265L1 == 2 && mock.lastEncSetupSlot == 3);
        } else if (i == 4) {
            /* Right leaf B(3) referencing L0=B_ref(2), L1=P(4): delta_s0=1 (-1->0), delta_s1=1 (-1->0), is_ref=0, Tid=2 */
            assert(mock.hasLastEncH265 && mock.lastEncH265SliceType == STD_VIDEO_H265_SLICE_TYPE_B &&
                   mock.lastEncH265Pic.flags.is_reference == 0 && mock.lastEncH265Pic.TemporalId == 2 &&
                   mock.lastEncH265StRps.delta_poc_s0_minus1[0] == 0 && mock.lastEncH265StRps.delta_poc_s1_minus1[0] == 0 &&
                   mock.lastEncH265L0 == 2 && mock.lastEncH265L1 == 1 && mock.lastEncSetupSlot == 3);
        }
    }
    /* Negative HEVC B-frame checks: setup/ref alias, inverted POC order, dpbSlotCount < 3, invalid Tid */
    struct garnet_vt_h265_encode_pic badHp = {
        .dpbSlotCount = 4, .setupSlot = 1, .l0Slot = 0, .l1Slot = 1,
        .pictureType = STD_VIDEO_H265_PICTURE_TYPE_B, .isReference = false, .temporalId = 1,
        .poc = 2, .initialized = true, .dpbRefs = hevcRefs,
    };
    assert(garnet_vt_record_h265_encode_pic(&dev, &sess, cmd, &output, &src, slots4, &badHp, 26, NULL, qp, &hevcRefs[3]) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
    badHp.setupSlot = 3;
    badHp.poc = 5; /* poc > L1(4) -> invalid positive delta */
    assert(garnet_vt_record_h265_encode_pic(&dev, &sess, cmd, &output, &src, slots4, &badHp, 26, NULL, qp, &hevcRefs[3]) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
    badHp.poc = 2;
    badHp.dpbSlotCount = 2;
    assert(garnet_vt_record_h265_encode_pic(&dev, &sess, cmd, &output, &src, slots4, &badHp, 26, NULL, qp, &hevcRefs[3]) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
    badHp.dpbSlotCount = 4;
    badHp.temporalId = 4;
    assert(garnet_vt_record_h265_encode_pic(&dev, &sess, cmd, &output, &src, slots4, &badHp, 26, NULL, qp, &hevcRefs[3]) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
}

static size_t build_synthetic_jpeg(uint8_t *buf, size_t cap,
                                   uint16_t width, uint16_t height,
                                   uint8_t nf, uint8_t h0, uint8_t v0,
                                   bool includeDht, bool includeDri, bool includeRst) {
    size_t p = 0;
    assert(cap >= 512);
    /* SOI */
    buf[p++] = 0xFFu; buf[p++] = 0xD8u;
    /* APP0 JFIF stub */
    buf[p++] = 0xFFu; buf[p++] = 0xE0u; buf[p++] = 0x00u; buf[p++] = 0x08u;
    buf[p++] = 'J'; buf[p++] = 'F'; buf[p++] = 'I'; buf[p++] = 'F'; buf[p++] = 0u; buf[p++] = 1u;
    /* DQT: table 0 (and table 1 if nf == 3) */
    const uint16_t dqtLen = (uint16_t)(2u + (nf == 3u ? 2u : 1u) * 65u);
    buf[p++] = 0xFFu; buf[p++] = 0xDBu;
    buf[p++] = (uint8_t)(dqtLen >> 8); buf[p++] = (uint8_t)(dqtLen & 0xFFu);
    buf[p++] = 0x00u;
    for (int i = 0; i < 64; ++i) buf[p++] = 16u;
    if (nf == 3u) {
        buf[p++] = 0x01u;
        for (int i = 0; i < 64; ++i) buf[p++] = 24u;
    }
    if (includeDri) {
        buf[p++] = 0xFFu; buf[p++] = 0xDDu; buf[p++] = 0x00u; buf[p++] = 0x04u;
        buf[p++] = 0x00u; buf[p++] = 0x04u; /* restart interval = 4 */
    }
    /* SOF0 */
    const uint16_t sofLen = (uint16_t)(8u + nf * 3u);
    buf[p++] = 0xFFu; buf[p++] = 0xC0u;
    buf[p++] = (uint8_t)(sofLen >> 8); buf[p++] = (uint8_t)(sofLen & 0xFFu);
    buf[p++] = 8u; /* 8-bit precision */
    buf[p++] = (uint8_t)(height >> 8); buf[p++] = (uint8_t)(height & 0xFFu);
    buf[p++] = (uint8_t)(width >> 8); buf[p++] = (uint8_t)(width & 0xFFu);
    buf[p++] = nf;
    buf[p++] = 1u; buf[p++] = (uint8_t)((h0 << 4) | v0); buf[p++] = 0u;
    if (nf == 3u) {
        buf[p++] = 2u; buf[p++] = 0x11u; buf[p++] = 1u;
        buf[p++] = 3u; buf[p++] = 0x11u; buf[p++] = 1u;
    }
    if (includeDht) {
        /* Minimal valid DC0 + AC0 (+ DC1/AC1 for 3-comp) DHT */
        const uint8_t tables = (nf == 3u) ? 4u : 2u;
        const uint16_t dhtLen = (uint16_t)(2u + tables * (17u + 2u));
        buf[p++] = 0xFFu; buf[p++] = 0xC4u;
        buf[p++] = (uint8_t)(dhtLen >> 8); buf[p++] = (uint8_t)(dhtLen & 0xFFu);
        const uint8_t hdrs[4] = { 0x00u, 0x10u, 0x01u, 0x11u };
        for (uint8_t t = 0; t < tables; ++t) {
            buf[p++] = hdrs[t];
            buf[p++] = 2u; /* 2 codes of length 1 (complete 2-symbol prefix tree) */
            for (int b = 1; b < 16; ++b) buf[p++] = 0u;
            buf[p++] = 0x00u; buf[p++] = 0x01u;
        }
    }
    /* SOS */
    const uint16_t sosLen = (uint16_t)(6u + nf * 2u);
    buf[p++] = 0xFFu; buf[p++] = 0xDAu;
    buf[p++] = (uint8_t)(sosLen >> 8); buf[p++] = (uint8_t)(sosLen & 0xFFu);
    buf[p++] = nf;
    buf[p++] = 1u; buf[p++] = 0x00u;
    if (nf == 3u) {
        buf[p++] = 2u; buf[p++] = 0x11u;
        buf[p++] = 3u; buf[p++] = 0x11u;
    }
    buf[p++] = 0u; buf[p++] = 63u; buf[p++] = 0u;
    /* Entropy-coded scan data with 0xFF00 byte stuffing and optional RST0/RST1 */
    buf[p++] = 0xAAu; buf[p++] = 0xFFu; buf[p++] = 0x00u; buf[p++] = 0x55u;
    if (includeRst) {
        buf[p++] = 0xFFu; buf[p++] = 0xD0u;
        buf[p++] = 0x12u; buf[p++] = 0x34u;
        buf[p++] = 0xFFu; buf[p++] = 0xD1u;
        buf[p++] = 0x56u;
    }
    /* EOI */
    buf[p++] = 0xFFu; buf[p++] = 0xD9u;
    assert(p <= cap);
    return p;
}

struct mock_jpeg_hw_ctx {
    bool available;
    bool submitOk;
    bool waitOk;
    uint32_t lastHwIp;
    size_t lastIbDwords;
    size_t lastUploadBytes;
    uint64_t nextSeq;
    uint64_t lastWaitedSeq;
};

static bool mock_jpeg_is_available(void *ctx) {
    return ((struct mock_jpeg_hw_ctx *)ctx)->available;
}

static bool mock_jpeg_upload(void *ctx, const uint8_t *data, size_t bytes, uint64_t *outVa) {
    struct mock_jpeg_hw_ctx *hw = (struct mock_jpeg_hw_ctx *)ctx;
    if (!data || bytes == 0u || !outVa) return false;
    hw->lastUploadBytes = bytes;
    *outVa = 0x100000ull;
    return true;
}

static bool mock_jpeg_submit(void *ctx, uint32_t hwIp, const uint32_t *ibWords,
                             size_t ibDwords, uint64_t *outSeq) {
    struct mock_jpeg_hw_ctx *hw = (struct mock_jpeg_hw_ctx *)ctx;
    if (!ibWords || ibDwords == 0u || !outSeq || !hw->submitOk) return false;
    hw->lastHwIp = hwIp;
    hw->lastIbDwords = ibDwords;
    *outSeq = ++hw->nextSeq;
    return true;
}

static bool mock_jpeg_wait(void *ctx, uint64_t seq, uint64_t timeoutNs) {
    struct mock_jpeg_hw_ctx *hw = (struct mock_jpeg_hw_ctx *)ctx;
    (void)timeoutNs;
    hw->lastWaitedSeq = seq;
    return hw->waitOk;
}

static void test_vcn5_jpeg_parser_planner_and_fuzz(void) {
    uint8_t jpg[1024];
    struct garnet_vt_jpeg_submit_plan sub;

    /* 1. Valid 4:2:0 baseline JPEG (1920x1080) -> NV12 2-plane layout + VCN 5.0 IB */
    size_t len = build_synthetic_jpeg(jpg, sizeof(jpg), 1920, 1080, 3, 2, 2, true, true, true);
    assert(garnet_vt_jpeg_prepare_decode(jpg, len, false, GARNET_VT_JPEG_FMT_NATIVE_YUV,
                                         GARNET_JPEG5_SWIZZLE_LINEAR, NULL,
                                         0x100000ull, 0x200000ull, &sub) == GARNET_VT_JPEG_OK);
    assert(sub.info.subsampling == GARNET_VT_JPEG_SUBSAMPLING_420 && sub.info.hasDri && sub.info.restartInterval == 4);
    assert(sub.plan.codedWidth == 1920 && sub.plan.codedHeight == 1088 && sub.plan.planeCount == 2);
    assert(sub.plan.planePitch[0] == 2048 && sub.plan.planePitch[1] == 2048);
    assert(sub.plan.planeOffset[0] == 0 && sub.plan.planeOffset[1] == 2048u * 1088u);
    assert(sub.ibDwords >= 40 && sub.ibDwords <= GARNET_VT_JPEG_MAX_IB_DWORDS && (sub.ibDwords & 1u) == 0);

    /* 2. Valid 4:2:2H, 4:2:2V, 4:4:4 (3-plane planar) and 4:0:0 grayscale (1-plane) */
    len = build_synthetic_jpeg(jpg, sizeof(jpg), 640, 480, 3, 2, 1, true, false, false);
    assert(garnet_vt_jpeg_prepare_decode(jpg, len, false, GARNET_VT_JPEG_FMT_NATIVE_YUV,
                                         GARNET_JPEG5_SWIZZLE_LINEAR, NULL,
                                         0x100000ull, 0x200000ull, &sub) == GARNET_VT_JPEG_OK);
    assert(sub.info.subsampling == GARNET_VT_JPEG_SUBSAMPLING_422_H && sub.plan.planeCount == 3 &&
           sub.plan.planeWidth[1] == 320 && sub.plan.planeHeight[1] == 480 && sub.plan.planePitch[1] == 512);

    len = build_synthetic_jpeg(jpg, sizeof(jpg), 640, 480, 3, 1, 2, true, false, false);
    assert(garnet_vt_jpeg_prepare_decode(jpg, len, false, GARNET_VT_JPEG_FMT_NATIVE_YUV,
                                         GARNET_JPEG5_SWIZZLE_LINEAR, NULL,
                                         0x100000ull, 0x200000ull, &sub) == GARNET_VT_JPEG_OK);
    assert(sub.info.subsampling == GARNET_VT_JPEG_SUBSAMPLING_422_V && sub.plan.planeCount == 3 &&
           sub.plan.planeWidth[1] == 640 && sub.plan.planeHeight[1] == 240);

    len = build_synthetic_jpeg(jpg, sizeof(jpg), 512, 512, 3, 1, 1, true, false, false);
    assert(garnet_vt_jpeg_prepare_decode(jpg, len, false, GARNET_VT_JPEG_FMT_NATIVE_YUV,
                                         GARNET_JPEG5_SWIZZLE_4KB_2D, NULL,
                                         0x100000ull, 0x200000ull, &sub) == GARNET_VT_JPEG_OK);
    assert(sub.info.subsampling == GARNET_VT_JPEG_SUBSAMPLING_444 && sub.plan.planeCount == 3 &&
           sub.plan.addrMode == GARNET_JPEG5_TILE_8X8 && sub.plan.planePitch[0] == 512 &&
           sub.plan.planeOffset[2] == 512u * 512u * 2u);

    len = build_synthetic_jpeg(jpg, sizeof(jpg), 256, 256, 1, 1, 1, true, false, false);
    assert(garnet_vt_jpeg_prepare_decode(jpg, len, false, GARNET_VT_JPEG_FMT_NATIVE_YUV,
                                         GARNET_JPEG5_SWIZZLE_LINEAR, NULL,
                                         0x100000ull, 0x200000ull, &sub) == GARNET_VT_JPEG_OK);
    assert(sub.info.subsampling == GARNET_VT_JPEG_SUBSAMPLING_400 && sub.plan.planeCount == 1);

    /* 3. MJPEG without DHT: rejected when allowDefaultHuffman=false; accepted + Annex K injected when true */
    len = build_synthetic_jpeg(jpg, sizeof(jpg), 1280, 720, 3, 2, 2, false, false, false);
    struct garnet_vt_jpeg_info info;
    assert(garnet_vt_jpeg_parse(jpg, len, false, &info) == GARNET_VT_JPEG_ERR_MISSING_TABLE);
    assert(garnet_vt_jpeg_parse(jpg, len, true, &info) == GARNET_VT_JPEG_OK && info.usesDefaultHuffman);
    uint8_t withDht[2048];
    size_t withDhtLen = 0;
    assert(garnet_vt_jpeg_inject_default_huffman(jpg, len, withDht, sizeof(withDht), &withDhtLen) == GARNET_VT_JPEG_OK);
    assert(withDhtLen == len + GARNET_VT_JPEG_ANNEX_K_DHT_BYTES);
    assert(garnet_vt_jpeg_parse(withDht, withDhtLen, false, &info) == GARNET_VT_JPEG_OK && !info.usesDefaultHuffman);

    /* 4. Hardware Format Converter (RGBA8) + 16-pixel-aligned ROI crop */
    const struct garnet_vt_jpeg_roi roi = { .x = 64, .y = 32, .width = 320, .height = 240 };
    assert(garnet_vt_jpeg_prepare_decode(withDht, withDhtLen, false, GARNET_VT_JPEG_FMT_RGBA8,
                                         GARNET_JPEG5_SWIZZLE_LINEAR, &roi,
                                         0x100000ull, 0x200000ull, &sub) == GARNET_VT_JPEG_OK);
    assert(sub.plan.hasCrop && sub.plan.fcSpsInfo != 0 && sub.plan.planeCount == 1 &&
           sub.plan.planePitch[0] == 1280 && sub.plan.planeHeight[0] == 240);
    /* Unaligned / OOB ROI crop rejected fail-closed */
    const struct garnet_vt_jpeg_roi badRoi = { .x = 8, .y = 0, .width = 320, .height = 240 };
    assert(garnet_vt_jpeg_prepare_decode(withDht, withDhtLen, false, GARNET_VT_JPEG_FMT_RGBA8,
                                         GARNET_JPEG5_SWIZZLE_LINEAR, &badRoi,
                                         0x100000ull, 0x200000ull, &sub) == GARNET_VT_JPEG_ERR_BAD_DIMENSIONS);

    /* 5. Malformed & unsupported bitstreams fail closed */
    uint8_t bad[1024];
    len = build_synthetic_jpeg(jpg, sizeof(jpg), 320, 240, 3, 2, 2, true, false, false);

    /* Progressive SOF2 rejected */
    memcpy(bad, jpg, len);
    for (size_t i = 2; i + 1 < len; ++i) {
        if (bad[i] == 0xFFu && bad[i + 1] == 0xC0u) { bad[i + 1] = 0xC2u; break; }
    }
    assert(garnet_vt_jpeg_parse(bad, len, false, &info) == GARNET_VT_JPEG_ERR_UNSUPPORTED_SOF);

    /* 12-bit SOF0 precision rejected */
    memcpy(bad, jpg, len);
    for (size_t i = 2; i + 4 < len; ++i) {
        if (bad[i] == 0xFFu && bad[i + 1] == 0xC0u) { bad[i + 4] = 12u; break; }
    }
    assert(garnet_vt_jpeg_parse(bad, len, false, &info) == GARNET_VT_JPEG_ERR_UNSUPPORTED_SOF);

    /* Oversized >16384 dimensions rejected */
    len = build_synthetic_jpeg(bad, sizeof(bad), 20000, 1080, 3, 2, 2, true, false, false);
    assert(garnet_vt_jpeg_parse(bad, len, false, &info) == GARNET_VT_JPEG_ERR_BAD_DIMENSIONS);

    /* Unsupported 4:1:1 subsampling (H=4, V=1) rejected */
    len = build_synthetic_jpeg(bad, sizeof(bad), 320, 240, 3, 4, 1, true, false, false);
    assert(garnet_vt_jpeg_parse(bad, len, false, &info) == GARNET_VT_JPEG_ERR_UNSUPPORTED_SUBSAMPLING);

    /* RST marker without DRI rejected */
    len = build_synthetic_jpeg(bad, sizeof(bad), 320, 240, 3, 2, 2, true, false, true);
    assert(garnet_vt_jpeg_parse(bad, len, false, &info) == GARNET_VT_JPEG_ERR_BAD_SCAN);

    /* Kraft-McMillan DHT prefix-code overflow (3 codes of bit-length 1) rejected */
    len = build_synthetic_jpeg(bad, sizeof(bad), 320, 240, 3, 2, 2, true, false, false);
    for (size_t i = 2; i + 6 < len; ++i) {
        if (bad[i] == 0xFFu && bad[i + 1] == 0xC4u) { bad[i + 5] = 3u; break; }
    }
    assert(garnet_vt_jpeg_parse(bad, len, false, &info) == GARNET_VT_JPEG_ERR_BAD_DHT);

    /* Truncation at every prefix length must never crash/OOB under ASan and must reject */
    len = build_synthetic_jpeg(jpg, sizeof(jpg), 320, 240, 3, 2, 2, true, true, true);
    for (size_t trunc = 0; trunc < len; ++trunc) {
        assert(garnet_vt_jpeg_parse(jpg, trunc, true, &info) != GARNET_VT_JPEG_OK);
    }

    /* Deterministic fuzz/mutation sweep: corrupting marker bytes & segment lengths never triggers UB/ASan */
    uint32_t rng = 0xC0FFEE42u;
    for (unsigned iter = 0; iter < 512; ++iter) {
        memcpy(bad, jpg, len);
        for (unsigned flips = 0; flips < 4; ++flips) {
            rng = rng * 1664525u + 1013904223u;
            const size_t idx = rng % len;
            bad[idx] ^= (uint8_t)((rng >> 16) & 0xFFu);
        }
        struct garnet_vt_jpeg_info fuzzInfo;
        const enum garnet_vt_jpeg_status fst = garnet_vt_jpeg_parse(bad, len, true, &fuzzInfo);
        if (fst == GARNET_VT_JPEG_OK) {
            assert(fuzzInfo.width >= GARNET_VT_JPEG_MIN_DIM && fuzzInfo.width <= GARNET_VT_JPEG_MAX_DIM);
            assert(fuzzInfo.height >= GARNET_VT_JPEG_MIN_DIM && fuzzInfo.height <= GARNET_VT_JPEG_MAX_DIM);
            assert(fuzzInfo.totalFrameBytes <= len);
        }
    }

    /* 5. End-to-end session decode dispatch targeting RDNA4N_HW_IP_VCN_JPEG */
    struct mock_jpeg_hw_ctx hw = { true, true, true, 0u, 0u, 0u, 10ull, 0ull };
    const struct garnet_vt_jpeg_hw_ops ops = {
        .ctx = &hw,
        .is_available = mock_jpeg_is_available,
        .upload_bitstream = mock_jpeg_upload,
        .submit_ib = mock_jpeg_submit,
        .wait_seq = mock_jpeg_wait,
    };
    struct garnet_vt_jpeg_session sess;
    garnet_vt_jpeg_session_init(&sess, &ops, 500000000ull);

    /* Valid 4:2:0 frame dispatches to GARNET_VT_JPEG_HW_IP and waits on seq */
    len = build_synthetic_jpeg(jpg, sizeof(jpg), 1920, 1080, 3, 2, 2, true, false, false);
    assert(garnet_vt_jpeg_session_decode(&sess, jpg, len, false, GARNET_VT_JPEG_FMT_NATIVE_YUV,
                                         GARNET_JPEG5_SWIZZLE_LINEAR, NULL, 0x400000ull,
                                         NULL, 0u, &sub) == GARNET_VT_JPEG_OK);
    assert(hw.lastHwIp == GARNET_VT_JPEG_HW_IP && hw.lastIbDwords == sub.ibDwords &&
           hw.lastWaitedSeq == 11ull && sess.submittedFrames == 1ull && sess.completedFrames == 1ull);

    /* MJPEG without DHT injects Annex K into scratch buffer before upload */
    len = build_synthetic_jpeg(jpg, sizeof(jpg), 1280, 720, 3, 2, 2, false, false, false);
    uint8_t scratch[2048];
    assert(garnet_vt_jpeg_session_decode(&sess, jpg, len, true, GARNET_VT_JPEG_FMT_NATIVE_YUV,
                                         GARNET_JPEG5_SWIZZLE_LINEAR, NULL, 0x400000ull,
                                         scratch, sizeof(scratch), &sub) == GARNET_VT_JPEG_OK);
    assert(hw.lastUploadBytes == len + GARNET_VT_JPEG_ANNEX_K_DHT_BYTES &&
           sess.huffmanInjectedFrames == 1ull && sess.completedFrames == 2ull);

    /* Fail closed on unaligned output VA, unavailable hardware, or submit error */
    assert(garnet_vt_jpeg_session_decode(&sess, jpg, len, true, GARNET_VT_JPEG_FMT_NATIVE_YUV,
                                         GARNET_JPEG5_SWIZZLE_LINEAR, NULL, 0x400004ull,
                                         scratch, sizeof(scratch), &sub) == GARNET_VT_JPEG_ERR_INVALID_ARG);
    hw.available = false;
    assert(garnet_vt_jpeg_session_decode(&sess, jpg, len, true, GARNET_VT_JPEG_FMT_NATIVE_YUV,
                                         GARNET_JPEG5_SWIZZLE_LINEAR, NULL, 0x400000ull,
                                         scratch, sizeof(scratch), &sub) == GARNET_VT_JPEG_ERR_HW_UNAVAILABLE);
    hw.available = true;
    hw.submitOk = false;
    assert(garnet_vt_jpeg_session_decode(&sess, jpg, len, true, GARNET_VT_JPEG_FMT_NATIVE_YUV,
                                         GARNET_JPEG5_SWIZZLE_LINEAR, NULL, 0x400000ull,
                                         scratch, sizeof(scratch), &sub) == GARNET_VT_JPEG_ERR_HW_UNAVAILABLE);
    assert(sess.rejectedFrames == 3ull && sess.completedFrames == 2ull);
}

static size_t build_av1_frame_obu_hidden(uint8_t *out, size_t cap, bool keyFrame, bool showFrame,
                                         uint8_t orderHint, uint8_t refreshMask, uint8_t refIdx,
                                         uint32_t width, uint32_t height) {
    struct bit_writer w = {0};
    bw_put(&w, 0, 1); /* show_existing_frame = 0 */
    bw_put(&w, keyFrame ? 0 : 1, 2); /* KEY or INTER */
    bw_put(&w, showFrame ? 1 : 0, 1);
    if (!showFrame) bw_put(&w, 1, 1); /* showable_frame = 1 */
    if (!keyFrame || !showFrame) bw_put(&w, 0, 1); /* error_resilient_mode = 0 */
    bw_put(&w, 0, 1); /* disable_cdf_update */
    bw_put(&w, 0, 1); /* allow_screen_content_tools */
    bw_put(&w, 0, 1); /* frame_size_override_flag */
    bw_put(&w, orderHint, 8);
    if (!keyFrame) bw_put(&w, 7, 3); /* primary_ref_frame = NONE */
    if (!(keyFrame && showFrame)) bw_put(&w, refreshMask, 8);
    if (!keyFrame) {
        bw_put(&w, 0, 1); /* frame_refs_short_signaling */
        for (int r = 0; r < 7; ++r) bw_put(&w, refIdx & 7u, 3);
    }
    bw_put(&w, 0, 1); /* render_and_frame_size_different */
    if (!keyFrame) {
        bw_put(&w, 0, 1); /* allow_high_precision_mv */
        bw_put(&w, 1, 1); /* is_filter_switchable */
        bw_put(&w, 0, 1); /* is_motion_mode_switchable */
    }
    bw_put(&w, 0, 1); /* disable_frame_end_update_cdf */
    bw_put(&w, 1, 1); /* uniform tiles */
    const unsigned across = (width + 63u) / 64u, down = (height + 63u) / 64u;
    if (across > 1) bw_put(&w, 0, 1);
    if (down > 1) bw_put(&w, 0, 1);
    bw_put(&w, 100, 8);
    bw_put(&w, 0, 1); bw_put(&w, 0, 1); bw_put(&w, 0, 1);
    bw_put(&w, 0, 1); bw_put(&w, 0, 1); bw_put(&w, 0, 1);
    bw_put(&w, 0, 6); bw_put(&w, 0, 6); bw_put(&w, 0, 3); bw_put(&w, 0, 1);
    bw_put(&w, 0, 1);
    if (!keyFrame) bw_put(&w, 0, 1);
    bw_put(&w, 0, 1);
    if (!keyFrame) {
        for (int r = 0; r < 7; ++r) bw_put(&w, 0, 1);
    }
    while (w.bits & 7u) bw_put(&w, 0, 1);
    bw_put(&w, 0xaa, 8); bw_put(&w, 0xbb, 8);
    const size_t pLen = w.bits / 8;
    assert(pLen < 128 && pLen + 2 <= cap);
    out[0] = (6u << 3) | 0x02u;
    out[1] = (uint8_t)pLen;
    memcpy(out + 2, w.data, pLen);
    return pLen + 2;
}

static size_t build_av1_show_existing(uint8_t *out, size_t cap, uint8_t idx) {
    struct bit_writer w = {0};
    bw_put(&w, 1, 1); /* show_existing_frame = 1 */
    bw_put(&w, idx & 7u, 3);
    bw_rbsp_trailing(&w);
    const size_t pLen = w.bits / 8;
    assert(pLen < 128 && pLen + 2 <= cap);
    out[0] = (3u << 3) | 0x02u;
    out[1] = (uint8_t)pLen;
    memcpy(out + 2, w.data, pLen);
    return pLen + 2;
}

static size_t build_h264_slice_local(uint8_t *out, size_t cap, uint8_t nalRefIdc, uint8_t nalType,
                                     uint32_t sliceType, uint32_t ppsId, uint32_t frameNum,
                                     uint32_t idrPicId, uint32_t pocLsb) {
    struct bit_writer w = {0};
    bw_ue(&w, 0); /* first_mb_in_slice */
    bw_ue(&w, sliceType);
    bw_ue(&w, ppsId);
    bw_put(&w, frameNum, 4); /* log2_max_frame_num_minus4 = 0 -> 4 bits */
    if (nalType == 5) bw_ue(&w, idrPicId);
    bw_put(&w, pocLsb, 4);   /* log2_max_pic_order_cnt_lsb_minus4 = 0 -> 4 bits */
    if (sliceType == 0 || sliceType == 1) {
        if (sliceType == 1) bw_put(&w, 0, 1);
        bw_put(&w, 0, 1); /* num_ref_idx_active_override_flag */
        bw_put(&w, 0, 1); /* ref_pic_list_modification_flag_l0 */
        if (sliceType == 1) bw_put(&w, 0, 1);
    }
    if (nalRefIdc != 0) {
        if (nalType == 5) {
            bw_put(&w, 0, 1); /* no_output_of_prior_pics_flag */
            bw_put(&w, 0, 1); /* long_term_reference_flag */
        } else {
            bw_put(&w, 0, 1); /* adaptive_ref_pic_marking_mode_flag */
        }
    }
    bw_rbsp_trailing(&w);
    const size_t len = w.bits / 8;
    assert(1 + len <= cap);
    out[0] = (uint8_t)(((nalRefIdc & 3u) << 5) | (nalType & 0x1Fu));
    memcpy(out + 1, w.data, len);
    return 1 + len;
}

static void test_native_dpb_planners_multi_idr_and_show_existing(void) {
    /* 1. AV1 native TU planner: delayed hidden KEY -> show_existing_frame refreshes all 8 slots (spec 7.21),
     *    multi-frame TU (hidden + shown), multi-IDR stale slot zeroing, and in-band sequence resize! */
    uint8_t seq320[64], seq320P[64], seq640[64], seq640P[64];
    size_t seq320PLen = 0, seq640PLen = 0;
    build_av1_seq_obu(seq320, sizeof(seq320), 320, 180, seq320P, &seq320PLen);
    const size_t seq640Len = build_av1_seq_obu(seq640, sizeof(seq640), 640, 360, seq640P, &seq640PLen);

    struct garnet_vt_av1_parameters params, updated;
    assert(garnet_vt_av1_parse_sequence(&params, seq320P, seq320PLen) == VK_SUCCESS);
    struct garnet_vt_av1_dpb dpb = {0};
    struct garnet_vt_av1_native_plan plans[4];
    uint32_t planCount = 0;
    uint8_t tu[256];

    /* IDR1 -> slot 0 */
    size_t len = build_av1_frame_obu_hidden(tu, sizeof(tu), true, true, 0, 0xff, 0, 320, 180);
    assert(garnet_vt_av1_plan_tu(&params, tu, len, (VkExtent2D){320, 180}, &dpb, plans, 4, &planCount, &updated) == VK_SUCCESS);
    assert(planCount == 1 && plans[0].setupSlot == 0 && plans[0].showFrame && !plans[0].showExisting && plans[0].reset);
    dpb = plans[0].nextDpb;

    /* Hidden KEY in logical slot 5 (physical slot 1), followed by show_existing_frame(5) in same TU! */
    size_t p1 = build_av1_frame_obu_hidden(tu, sizeof(tu), true, false, 2, 1u << 5, 0, 320, 180);
    size_t p2 = build_av1_show_existing(tu + p1, sizeof(tu) - p1, 5);
    assert(garnet_vt_av1_plan_tu(&params, tu, p1 + p2, (VkExtent2D){320, 180}, &dpb, plans, 4, &planCount, &updated) == VK_SUCCESS);
    assert(planCount == 2);
    assert(!plans[0].showFrame && !plans[0].showExisting && plans[0].setupSlot == 1);
    assert(plans[1].showExisting && plans[1].showFrame && plans[1].showExistingIdx == 5 && plans[1].showExistingSlot == 1);
    /* Spec 7.21: showing an existing KEY frame refreshes all 8 logical slots to physical slot 1 and prunes slot 0! */
    for (unsigned i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; ++i)
        assert(plans[1].nextDpb.map[i] == 1u);
    assert(plans[1].nextDpb.slots[1].valid && !plans[1].nextDpb.slots[0].valid);
    dpb = plans[1].nextDpb;

    /* In-band sequence resize 320x180 -> 640x360 + KEY frame */
    memcpy(tu, seq640, seq640Len);
    size_t k640 = build_av1_frame_obu_hidden(tu + seq640Len, sizeof(tu) - seq640Len, true, true, 0, 0xff, 0, 640, 360);
    assert(garnet_vt_av1_plan_tu(&params, tu, seq640Len + k640, (VkExtent2D){320, 180}, &dpb, plans, 4, &planCount, &updated) == VK_SUCCESS);
    assert(planCount == 1 && plans[0].sequenceChanged && plans[0].requiresSessionResize &&
           plans[0].sequenceWidth == 640 && plans[0].sequenceHeight == 360 && plans[0].setupSlot == 0);
    assert(plans[0].nextDpb.slots[0].valid && !plans[0].nextDpb.slots[1].valid);

    /* 2. H.264 native planner: IDR -> P -> IDR2 zeroes stale slots cleanly */
    uint8_t sps[128], pps[64];
    const size_t spsLen = build_h264_sps(sps, sizeof(sps), 0, 20, 12, 4, false, false);
    const size_t ppsLen = build_h264_pps(pps, sizeof(pps), 0, 0, false);
    struct garnet_vt_h264_parameters h264Params;
    assert(garnet_vt_h264_parameters_init(&h264Params, sps, spsLen, pps, ppsLen) == VK_SUCCESS);
    struct garnet_vt_h264_dpb h264Dpb = {0};
    struct garnet_vt_h264_native_plan h264Plan;
    uint8_t sb[128];
    const uint32_t off = 0;

    sb[0] = 0; sb[1] = 0; sb[2] = 0; sb[3] = 1;
    size_t slen = build_h264_slice_local(sb + 4, sizeof(sb) - 4, 3, 5, 2, 0, 0, 0, 0);
    assert(garnet_vt_h264_plan_frame(&h264Params, sb, 4 + slen, &off, 1, &h264Dpb, &h264Plan) == VK_SUCCESS);
    assert(h264Plan.setupSlot == 0 && h264Plan.reset);
    h264Dpb = h264Plan.nextDpb;

    slen = build_h264_slice_local(sb + 4, sizeof(sb) - 4, 2, 1, 0, 0, 1, 0, 4);
    assert(garnet_vt_h264_plan_frame(&h264Params, sb, 4 + slen, &off, 1, &h264Dpb, &h264Plan) == VK_SUCCESS);
    assert(h264Plan.setupSlot == 1 && h264Plan.refCount == 1);
    h264Dpb = h264Plan.nextDpb;

    /* IDR2 must zero slot 1 cleanly */
    slen = build_h264_slice_local(sb + 4, sizeof(sb) - 4, 3, 5, 2, 0, 0, 1, 0);
    assert(garnet_vt_h264_plan_frame(&h264Params, sb, 4 + slen, &off, 1, &h264Dpb, &h264Plan) == VK_SUCCESS);
    assert(h264Plan.setupSlot == 0 && h264Plan.reset && h264Plan.refCount == 0);
    assert(h264Plan.nextDpb.active == 1u &&
           h264Plan.nextDpb.references[1].FrameNum == 0u &&
           h264Plan.nextDpb.references[1].PicOrderCnt[0] == 0);
}

static bool test_mem_sample_reader(const void *sample, size_t offset, void *destination, size_t bytes) {
    memcpy(destination, (const uint8_t *)sample + offset, bytes);
    return true;
}

static size_t append_avcc_nal(uint8_t *dst, size_t pos, size_t cap, const uint8_t *nal, size_t len) {
    assert(pos + 4u + len <= cap);
    dst[pos] = (uint8_t)(len >> 24);
    dst[pos + 1] = (uint8_t)(len >> 16);
    dst[pos + 2] = (uint8_t)(len >> 8);
    dst[pos + 3] = (uint8_t)len;
    memcpy(dst + pos + 4u, nal, len);
    return pos + 4u + len;
}

static size_t build_h264_slice_mmco(uint8_t *out, size_t cap, uint8_t nalRefIdc, uint8_t nalType,
                                    uint32_t sliceType, uint32_t ppsId, uint32_t frameNum,
                                    uint32_t pocLsb, bool adaptive, const uint32_t *unmarkDistances,
                                    size_t unmarkCount) {
    struct bit_writer w = {0};
    bw_ue(&w, 0);
    bw_ue(&w, sliceType);
    bw_ue(&w, ppsId);
    bw_put(&w, frameNum, 4);
    if (nalType == 5) bw_ue(&w, 0);
    bw_put(&w, pocLsb, 4);
    if (sliceType == 0 || sliceType == 1) {
        if (sliceType == 1) bw_put(&w, 0, 1);
        bw_put(&w, 0, 1); /* num_ref_idx_active_override_flag */
        bw_put(&w, 0, 1); /* ref_pic_list_modification_flag_l0 */
        if (sliceType == 1) bw_put(&w, 0, 1);
    }
    if (nalRefIdc != 0) {
        if (nalType == 5) {
            bw_put(&w, 0, 1);
            bw_put(&w, 0, 1);
        } else {
            bw_put(&w, adaptive ? 1u : 0u, 1);
            if (adaptive) {
                for (size_t i = 0; i < unmarkCount; ++i) {
                    bw_ue(&w, 1); /* MMCO op=1: mark short-term ref unused */
                    assert(unmarkDistances[i] >= 1u);
                    bw_ue(&w, unmarkDistances[i] - 1u);
                }
                bw_ue(&w, 0); /* MMCO END */
            }
        }
    }
    bw_rbsp_trailing(&w);
    const size_t len = w.bits / 8;
    assert(1 + len <= cap);
    out[0] = (uint8_t)(((nalRefIdc & 3u) << 5) | (nalType & 0x1Fu));
    memcpy(out + 1, w.data, len);
    return 1 + len;
}

static void test_inband_param_sets_and_h264_mmco_dpb(void) {
    /* 1. H.264 AVCC sample with in-band SPS(7) + PPS(8) + SEI(6) + IDR(5) (e.g. Premiere Pro MP4). */
    const uint8_t h264Sps[] = { 0x67, 0x4d, 0x00, 0x29, 0x95 };
    const uint8_t h264Pps[] = { 0x68, 0xee, 0x3c, 0x80 };
    const uint8_t h264Sei[] = { 0x06, 0x05, 0x02, 0xaa, 0xbb };
    const uint8_t h264Idr[] = { 0x65, 0x88, 0x84, 0x21, 0x43 };
    uint8_t sample[128], out[128];
    uint32_t offsets[4];
    size_t written = 0;
    uint32_t slices = 0;

    size_t pos = 0;
    pos = append_avcc_nal(sample, pos, sizeof(sample), h264Sps, sizeof(h264Sps));
    pos = append_avcc_nal(sample, pos, sizeof(sample), h264Pps, sizeof(h264Pps));
    pos = append_avcc_nal(sample, pos, sizeof(sample), h264Sei, sizeof(h264Sei));
    pos = append_avcc_nal(sample, pos, sizeof(sample), h264Idr, sizeof(h264Idr));
    assert(garnet_vt_pack_nal_sample('avc1', 4, test_mem_sample_reader, sample, pos,
                                     out, sizeof(out), offsets, 4, &written, &slices) == VK_SUCCESS);
    assert(slices == 1 && offsets[0] == 0 && written == 4u + sizeof(h264Idr));
    assert(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 1 &&
           memcmp(out + 4, h264Idr, sizeof(h264Idr)) == 0);

    /* Parameter-set-only sample (no VCL slices) must still fail closed. */
    pos = 0;
    pos = append_avcc_nal(sample, pos, sizeof(sample), h264Sps, sizeof(h264Sps));
    pos = append_avcc_nal(sample, pos, sizeof(sample), h264Pps, sizeof(h264Pps));
    assert(garnet_vt_pack_nal_sample('avc1', 4, test_mem_sample_reader, sample, pos,
                                     out, sizeof(out), offsets, 4, &written, &slices) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    /* 2. HEVC HVCC sample with in-band VPS(32) + SPS(33) + PPS(34) + PREFIX_SEI(39) + IDR_W_RADL(19). */
    const uint8_t hevcVps[] = { (uint8_t)(32u << 1), 0x01, 0x0c, 0x01 };
    const uint8_t hevcSps[] = { (uint8_t)(33u << 1), 0x01, 0x01, 0x60 };
    const uint8_t hevcPps[] = { (uint8_t)(34u << 1), 0x01, 0xc1, 0x72 };
    const uint8_t hevcSei[] = { (uint8_t)(39u << 1), 0x01, 0x00, 0x80 };
    const uint8_t hevcIdr[] = { (uint8_t)(19u << 1), 0x01, 0xaf, 0x08, 0x11 };
    pos = 0;
    pos = append_avcc_nal(sample, pos, sizeof(sample), hevcVps, sizeof(hevcVps));
    pos = append_avcc_nal(sample, pos, sizeof(sample), hevcSps, sizeof(hevcSps));
    pos = append_avcc_nal(sample, pos, sizeof(sample), hevcPps, sizeof(hevcPps));
    pos = append_avcc_nal(sample, pos, sizeof(sample), hevcSei, sizeof(hevcSei));
    pos = append_avcc_nal(sample, pos, sizeof(sample), hevcIdr, sizeof(hevcIdr));
    assert(garnet_vt_pack_nal_sample('hvc1', 4, test_mem_sample_reader, sample, pos,
                                     out, sizeof(out), offsets, 4, &written, &slices) == VK_SUCCESS);
    assert(slices == 1 && offsets[0] == 0 && written == 4u + sizeof(hevcIdr));
    assert(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 1 &&
           memcmp(out + 4, hevcIdr, sizeof(hevcIdr)) == 0);

    /* 3. H.264 8.2.5.1: adaptive MMCO replaces sliding-window eviction when DPB is full.
     *    With max_num_ref_frames = 3 and active {fn=0, fn=1, fn=2}, frame fn=3 unmarks ONLY fn=2
     *    via MMCO op=1 (distance=1). Oldest anchor fn=0 MUST stay active; fn=2 MUST be evicted. */
    uint8_t sps[128], pps[64];
    const size_t spsLen = build_h264_sps(sps, sizeof(sps), 0, 20, 12, 3, false, false);
    const size_t ppsLen = build_h264_pps(pps, sizeof(pps), 0, 0, false);
    struct garnet_vt_h264_parameters h264Params;
    assert(garnet_vt_h264_parameters_init(&h264Params, sps, spsLen, pps, ppsLen) == VK_SUCCESS);
    struct garnet_vt_h264_dpb dpb = {0};
    struct garnet_vt_h264_native_plan plan;
    uint8_t sb[128];
    const uint32_t off = 0;
    sb[0] = 0; sb[1] = 0; sb[2] = 0; sb[3] = 1;

    /* IDR fn=0 -> slot 0 */
    size_t slen = build_h264_slice_mmco(sb + 4, sizeof(sb) - 4, 3, 5, 2, 0, 0, 0, false, NULL, 0);
    assert(garnet_vt_h264_plan_frame(&h264Params, sb, 4 + slen, &off, 1, &dpb, &plan) == VK_SUCCESS);
    dpb = plan.nextDpb;
    /* P fn=1 -> slot 1 */
    slen = build_h264_slice_mmco(sb + 4, sizeof(sb) - 4, 2, 1, 0, 0, 1, 8, false, NULL, 0);
    assert(garnet_vt_h264_plan_frame(&h264Params, sb, 4 + slen, &off, 1, &dpb, &plan) == VK_SUCCESS);
    dpb = plan.nextDpb;
    /* B-ref fn=2 -> slot 2 (DPB now full: 3/3 active = {0, 1, 2}) */
    slen = build_h264_slice_mmco(sb + 4, sizeof(sb) - 4, 2, 1, 1, 0, 2, 4, false, NULL, 0);
    assert(garnet_vt_h264_plan_frame(&h264Params, sb, 4 + slen, &off, 1, &dpb, &plan) == VK_SUCCESS);
    dpb = plan.nextDpb;
    assert(dpb.active == 0x7u);

    /* P fn=3 with adaptive MMCO op=1 unmarking distance=1 (fn=2) ONLY -> fn=0 must survive! */
    const uint32_t unmarkDist[] = { 1u };
    slen = build_h264_slice_mmco(sb + 4, sizeof(sb) - 4, 2, 1, 0, 0, 3, 12, true, unmarkDist, 1);
    assert(garnet_vt_h264_plan_frame(&h264Params, sb, 4 + slen, &off, 1, &dpb, &plan) == VK_SUCCESS);
    assert(plan.picture.hasAdaptiveMarking && plan.picture.markingCount == 1 &&
           plan.picture.markings[0].operation == 1u && plan.picture.markings[0].target == 2u);
    assert(plan.setupSlot == 3u);
    assert((plan.nextDpb.active & (1u << 0)) != 0 && plan.nextDpb.references[0].FrameNum == 0u);
    assert((plan.nextDpb.active & (1u << 1)) != 0 && plan.nextDpb.references[1].FrameNum == 1u);
    assert((plan.nextDpb.active & (1u << 2)) == 0);
    assert((plan.nextDpb.active & (1u << 3)) != 0 && plan.nextDpb.references[3].FrameNum == 3u);

    /* Adaptive marking with zero unmarked on a full DPB must fail closed instead of overflowing maxRefs. */
    slen = build_h264_slice_mmco(sb + 4, sizeof(sb) - 4, 2, 1, 0, 0, 3, 12, true, NULL, 0);
    assert(garnet_vt_h264_plan_frame(&h264Params, sb, 4 + slen, &off, 1, &dpb, &plan) ==
           VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR);
}

struct test_mark { uint32_t operation, first, second; };

/* A P reference slice with the given memory management operations; "first" is coded as in the bitstream. */
static size_t build_h264_marked_slice(uint8_t *out, size_t cap, uint32_t frameNum, uint32_t pocLsb,
                                      const struct test_mark *marks, size_t count) {
    struct bit_writer w = {0};
    bw_ue(&w, 0); bw_ue(&w, 0); bw_ue(&w, 0); /* first_mb, P slice, PPS 0 */
    bw_put(&w, frameNum, 4);
    bw_put(&w, pocLsb, 4);
    bw_put(&w, 0, 2); /* no override, no list modification */
    bw_put(&w, count ? 1u : 0u, 1);
    for (size_t i = 0; i < count; ++i) {
        bw_ue(&w, marks[i].operation);
        if (marks[i].operation != 5u) bw_ue(&w, marks[i].first);
        if (marks[i].operation == 3u) bw_ue(&w, marks[i].second);
    }
    if (count) bw_ue(&w, 0);
    bw_rbsp_trailing(&w);
    const size_t len = w.bits / 8;
    assert(1 + len <= cap);
    out[0] = (2u << 5) | 1u;
    memcpy(out + 1, w.data, len);
    return 1 + len;
}

static void test_h264_long_term_marking_and_frame_num_gaps(void) {
    uint8_t sps[128], pps[64], sb[128] = { 0, 0, 0, 1 };
    const size_t spsLen = build_h264_sps(sps, sizeof(sps), 0, 20, 12, 3, false, false);
    const size_t ppsLen = build_h264_pps(pps, sizeof(pps), 0, 0, false);
    struct garnet_vt_h264_parameters params;
    assert(garnet_vt_h264_parameters_init(&params, sps, spsLen, pps, ppsLen) == VK_SUCCESS);
    struct garnet_vt_h264_native_plan plan;
    struct garnet_vt_h264_dpb idr = {0}, dpb;
    const uint32_t off = 0;
    size_t len = build_h264_slice_mmco(sb + 4, sizeof(sb) - 4, 3, 5, 2, 0, 0, 0, false, NULL, 0);
    assert(garnet_vt_h264_plan_frame(&params, sb, 4 + len, &off, 1, &idr, &plan) == VK_SUCCESS);
    idr = plan.nextDpb;

    /* fn=1 turns fn=0 into long-term index 1 and becomes index 0 itself. */
    const struct test_mark assign[] = { { 4u, 2u, 0u }, { 3u, 0u, 1u }, { 6u, 0u, 0u } };
    len = build_h264_marked_slice(sb + 4, sizeof(sb) - 4, 1, 2, assign, 3);
    assert(garnet_vt_h264_plan_frame(&params, sb, 4 + len, &off, 1, &idr, &plan) == VK_SUCCESS);
    dpb = plan.nextDpb;
    assert(dpb.active == 3u && dpb.references[0].flags.used_for_long_term_reference && dpb.references[0].FrameNum == 1u);
    assert(dpb.references[1].flags.used_for_long_term_reference && dpb.references[1].FrameNum == 0u);

    /* The sliding window drops short-term frames only. */
    for (uint32_t fn = 2; fn < 5u; ++fn) {
        len = build_h264_marked_slice(sb + 4, sizeof(sb) - 4, fn, fn * 2u, NULL, 0);
        assert(garnet_vt_h264_plan_frame(&params, sb, 4 + len, &off, 1, &dpb, &plan) == VK_SUCCESS);
        dpb = plan.nextDpb;
        assert(__builtin_popcount(dpb.active) == 3 && (dpb.active & 3u) == 3u);
        assert(dpb.references[plan.setupSlot].FrameNum == fn);
    }

    /* Drop long-term index 1; reuse of index 0 replaces its owner. */
    const struct test_mark drop[] = { { 2u, 1u, 0u }, { 6u, 0u, 0u } };
    len = build_h264_marked_slice(sb + 4, sizeof(sb) - 4, 5, 10, drop, 2);
    assert(garnet_vt_h264_plan_frame(&params, sb, 4 + len, &off, 1, &dpb, &plan) == VK_SUCCESS);
    assert((plan.nextDpb.active & 3u) == 0u && __builtin_popcount(plan.nextDpb.active) == 2);
    assert(plan.nextDpb.references[plan.setupSlot].flags.used_for_long_term_reference);

    /* A lower long-term limit frees the indices at or above it. */
    const struct test_mark limit[] = { { 4u, 1u, 0u } };
    len = build_h264_marked_slice(sb + 4, sizeof(sb) - 4, 5, 10, limit, 1);
    assert(garnet_vt_h264_plan_frame(&params, sb, 4 + len, &off, 1, &dpb, &plan) == VK_SUCCESS);
    assert((plan.nextDpb.active & 3u) == 2u);

    /* Operation 5 acts like an IDR for every later frame. */
    const struct test_mark clear[] = { { 5u, 0u, 0u } };
    len = build_h264_marked_slice(sb + 4, sizeof(sb) - 4, 5, 10, clear, 1);
    assert(garnet_vt_h264_plan_frame(&params, sb, 4 + len, &off, 1, &dpb, &plan) == VK_SUCCESS);
    assert(plan.refCount == 3u && plan.picture.std.frame_num == 5u && plan.picture.std.PicOrderCnt[0] == 10);
    dpb = plan.nextDpb;
    assert(dpb.active == 1u << plan.setupSlot && dpb.references[plan.setupSlot].FrameNum == 0u &&
           dpb.references[plan.setupSlot].PicOrderCnt[0] == 0);
    len = build_h264_marked_slice(sb + 4, sizeof(sb) - 4, 1, 2, NULL, 0);
    assert(garnet_vt_h264_plan_frame(&params, sb, 4 + len, &off, 1, &dpb, &plan) == VK_SUCCESS);
    assert(plan.picture.std.PicOrderCnt[0] == 2);

    /* A gap is an error unless the SPS allows it; then the missing frames take part in the window. */
    len = build_h264_marked_slice(sb + 4, sizeof(sb) - 4, 3, 6, NULL, 0);
    assert(garnet_vt_h264_plan_frame(&params, sb, 4 + len, &off, 1, &idr, &plan) != VK_SUCCESS);
    params.spsList[0].flags.gaps_in_frame_num_value_allowed_flag = 1;
    assert(garnet_vt_h264_plan_frame(&params, sb, 4 + len, &off, 1, &idr, &plan) == VK_SUCCESS);
    assert(plan.refCount == 3u && plan.setupSlot == 3u);
    assert(!plan.refInfos[0].flags.is_non_existing && plan.refInfos[1].flags.is_non_existing &&
           plan.refInfos[1].FrameNum == 1u && plan.refInfos[2].flags.is_non_existing && plan.refInfos[2].FrameNum == 2u);
    assert(plan.nextDpb.active == 0xeu && plan.nextDpb.lastReference == 3u);

    /* A gap longer than the window, across the frame_num wrap, leaves only missing frames. */
    dpb = plan.nextDpb;
    len = build_h264_marked_slice(sb + 4, sizeof(sb) - 4, 1, 2, NULL, 0);
    assert(garnet_vt_h264_plan_frame(&params, sb, 4 + len, &off, 1, &dpb, &plan) == VK_SUCCESS);
    assert(plan.refCount == 3u);
    uint32_t seen = 0;
    for (uint32_t i = 0; i < 3u; ++i) {
        assert(plan.refInfos[i].flags.is_non_existing);
        seen |= 1u << plan.refInfos[i].FrameNum;
    }
    assert(seen == ((1u << 14) | (1u << 15) | 1u));
}

static void test_presubmit_failure_dpb_mutation_matrix(void) {
    /* HEVC: IRAP (16..21) and regular refs (1, 3, 5) mutate DPB; SLNR (0, 2, 4), RADL/RASL (6..9),
     * and non-VCL (32..40) preserve DPB; malformed/truncated fail closed (true). */
    const uint8_t hevcIdr[] = { 0, 0, 0, 1, (uint8_t)(19u << 1), 1u, 0xAA };
    const uint8_t hevcCra[] = { 0, 0, 0, 1, (uint8_t)(21u << 1), 1u, 0xAA };
    const uint8_t hevcTrailR[] = { 0, 0, 0, 1, (uint8_t)(1u << 1), 1u, 0xAA };
    const uint8_t hevcTrailN[] = { 0, 0, 0, 1, (uint8_t)(0u << 1), 1u, 0xAA };
    const uint8_t hevcRaslR[] = { 0, 0, 0, 1, (uint8_t)(9u << 1), 1u, 0xAA };
    const uint8_t hevcRadlN[] = { 0, 0, 0, 1, (uint8_t)(6u << 1), 1u, 0xAA };
    const uint8_t hevcSeiOnly[] = { 0, 0, 0, 1, (uint8_t)(39u << 1), 1u, 0xAA };
    const uint8_t hevcTrunc[] = { 0, 0, 0, 1, (uint8_t)(1u << 1) };

    assert(garnet_vt_annexb_mutates_dpb('hvc1', hevcIdr, sizeof(hevcIdr), 0u));
    assert(garnet_vt_annexb_mutates_dpb('hvc1', hevcCra, sizeof(hevcCra), 0u));
    assert(garnet_vt_annexb_mutates_dpb('hvc1', hevcTrailR, sizeof(hevcTrailR), 0u));
    assert(!garnet_vt_annexb_mutates_dpb('hvc1', hevcTrailN, sizeof(hevcTrailN), 0u));
    assert(!garnet_vt_annexb_mutates_dpb('hvc1', hevcRaslR, sizeof(hevcRaslR), 0u));
    assert(!garnet_vt_annexb_mutates_dpb('hvc1', hevcRadlN, sizeof(hevcRadlN), 0u));
    assert(!garnet_vt_annexb_mutates_dpb('hvc1', hevcSeiOnly, sizeof(hevcSeiOnly), 0u));
    assert(garnet_vt_annexb_mutates_dpb('hvc1', hevcTrunc, sizeof(hevcTrunc), 0u));

    /* HVCC length-prefixed (2-byte and 4-byte) */
    const uint8_t hvccTrailR2[] = { 0, 3, (uint8_t)(1u << 1), 1u, 0xAA };
    const uint8_t hvccTrailN4[] = { 0, 0, 0, 3, (uint8_t)(0u << 1), 1u, 0xAA };
    assert(garnet_vt_annexb_mutates_dpb('hvc1', hvccTrailR2, sizeof(hvccTrailR2), 2u));
    assert(!garnet_vt_annexb_mutates_dpb('hvc1', hvccTrailN4, sizeof(hvccTrailN4), 4u));

    /* H.264: IDR (5) and ref slice (nri != 0) mutate DPB; non-ref (nri == 0) preserves DPB. */
    const uint8_t avcIdr[] = { 0, 0, 1, 0x65, 0x88 };
    const uint8_t avcRefP[] = { 0, 0, 1, 0x41, 0x9A };
    const uint8_t avcNonRefB[] = { 0, 0, 1, 0x01, 0x9A };
    const uint8_t avcBad[] = { 0, 0, 1, 0x81, 0x9A }; /* forbidden_zero_bit set */
    assert(garnet_vt_annexb_mutates_dpb('avc1', avcIdr, sizeof(avcIdr), 0u));
    assert(garnet_vt_annexb_mutates_dpb('avc1', avcRefP, sizeof(avcRefP), 0u));
    assert(!garnet_vt_annexb_mutates_dpb('avc1', avcNonRefB, sizeof(avcNonRefB), 0u));
    assert(garnet_vt_annexb_mutates_dpb('avc1', avcBad, sizeof(avcBad), 0u));

    /* VP9 pre-submit failure decision and full DPB reset. */
    struct garnet_vt_vp9_tu_result vp9NonRef = { .outputSlot = -1 };
    assert(!garnet_vt_vp9_failure_mutates_dpb(&vp9NonRef, true, false));
    assert(garnet_vt_vp9_failure_mutates_dpb(&vp9NonRef, false, false));
    assert(garnet_vt_vp9_failure_mutates_dpb(&vp9NonRef, true, true));
    struct garnet_vt_vp9_tu_result vp9Ref = { .dpbWrittenMask = 1u << 2, .outputSlot = 2 };
    assert(garnet_vt_vp9_failure_mutates_dpb(&vp9Ref, true, false));
    struct garnet_vt_vp9_dpb vp9Dpb;
    memset(&vp9Dpb, 0x11, sizeof(vp9Dpb));
    garnet_vt_vp9_dpb_reset(&vp9Dpb);
    assert(!vp9Dpb.initialized && vp9Dpb.previous.slot == -1);
    for (unsigned i = 0; i < STD_VIDEO_VP9_NUM_REF_FRAMES; ++i)
        assert(vp9Dpb.references[i].slot == -1);

    /* AV1 pre-submit failure decision and full DPB reset. */
    struct garnet_vt_av1_tu_result av1ShowExisting = { .outputMirrorIndex = -1, .outputDpbSlot = -1 };
    assert(!garnet_vt_av1_failure_mutates_dpb(&av1ShowExisting, true, false));
    assert(garnet_vt_av1_failure_mutates_dpb(&av1ShowExisting, false, false));
    assert(garnet_vt_av1_failure_mutates_dpb(&av1ShowExisting, true, true));
    struct garnet_vt_av1_tu_result av1SeqChange = { .sequenceBytes = 12u, .outputMirrorIndex = -1, .outputDpbSlot = -1 };
    assert(garnet_vt_av1_failure_mutates_dpb(&av1SeqChange, true, false));
    struct garnet_vt_av1_dpb av1Dpb;
    memset(&av1Dpb, 0x22, sizeof(av1Dpb));
    garnet_vt_av1_dpb_reset(&av1Dpb);
    assert(!av1Dpb.initialized);
    for (unsigned i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; ++i)
        assert(av1Dpb.map[i] == UINT8_MAX && av1Dpb.mirrorMap[i] == UINT8_MAX);
}

static size_t build_av1_seq_obu_fg(uint8_t *out, size_t cap, uint32_t width, uint32_t height,
                                   bool filmGrainPresent, uint8_t *payloadOut, size_t *payloadLenOut) {
    struct bit_writer w = {0};
    bw_put(&w, 0, 3); /* Main profile */
    bw_put(&w, 0, 1); /* still_picture */
    bw_put(&w, 0, 1); /* reduced_still_picture_header */
    bw_put(&w, 0, 1); /* timing_info_present_flag */
    bw_put(&w, 0, 1); /* initial_display_delay_present_flag */
    bw_put(&w, 0, 5); /* operating_points_cnt_minus_1 */
    bw_put(&w, 0, 12); /* operating_point_idc[0] */
    bw_put(&w, 8, 5); /* seq_level_idx = 4.0 */
    bw_put(&w, 0, 1); /* seq_tier = 0 */
    bw_put(&w, 13, 4); /* frame_width_bits_minus_1 = 13 */
    bw_put(&w, 12, 4); /* frame_height_bits_minus_1 = 12 */
    bw_put(&w, width - 1u, 14);
    bw_put(&w, height - 1u, 13);
    bw_put(&w, 0, 1); /* frame_id_numbers_present_flag */
    bw_put(&w, 0, 1); /* use_128x128_superblock */
    bw_put(&w, 0, 1); /* enable_filter_intra */
    bw_put(&w, 0, 1); /* enable_intra_edge_filter */
    bw_put(&w, 0, 1); /* enable_interintra_compound */
    bw_put(&w, 0, 1); /* enable_masked_compound */
    bw_put(&w, 0, 1); /* enable_warped_motion */
    bw_put(&w, 0, 1); /* enable_dual_filter */
    bw_put(&w, 1, 1); /* enable_order_hint */
    bw_put(&w, 0, 1); /* enable_jnt_comp */
    bw_put(&w, 0, 1); /* enable_ref_frame_mvs */
    bw_put(&w, 1, 1); /* seq_choose_screen_content_tools */
    bw_put(&w, 1, 1); /* seq_choose_integer_mv */
    bw_put(&w, 7, 3); /* order_hint_bits_minus_1 = 7 */
    bw_put(&w, 0, 1); /* enable_superres */
    bw_put(&w, 0, 1); /* enable_cdef */
    bw_put(&w, 0, 1); /* enable_restoration */
    bw_put(&w, 0, 1); /* high_bitdepth = 0 */
    bw_put(&w, 0, 1); /* mono_chrome = 0 */
    bw_put(&w, 0, 1); /* color_description_present_flag = 0 */
    bw_put(&w, 0, 1); /* color_range = 0 */
    bw_put(&w, 0, 2); /* chroma_sample_position = 0 */
    bw_put(&w, 0, 1); /* separate_uv_delta_q = 0 */
    bw_put(&w, filmGrainPresent ? 1u : 0u, 1); /* film_grain_params_present */
    bw_rbsp_trailing(&w);
    const size_t pLen = w.bits / 8;
    assert(pLen < 128 && pLen + 2 <= cap);
    out[0] = (1u << 3) | 0x02u;
    out[1] = (uint8_t)pLen;
    memcpy(out + 2, w.data, pLen);
    if (payloadOut) memcpy(payloadOut, w.data, pLen);
    if (payloadLenOut) *payloadLenOut = pLen;
    return pLen + 2;
}

static size_t build_av1_keyframe_obu_with_grain(uint8_t *out, size_t cap, uint32_t width, uint32_t height,
                                                uint16_t seed) {
    struct bit_writer w = {0};
    bw_put(&w, 0, 1); /* show_existing_frame = 0 */
    bw_put(&w, 0, 2); /* KEY_FRAME */
    bw_put(&w, 1, 1); /* show_frame = 1 */
    bw_put(&w, 0, 1); /* disable_cdf_update */
    bw_put(&w, 0, 1); /* allow_screen_content_tools */
    bw_put(&w, 0, 1); /* frame_size_override_flag */
    bw_put(&w, 0, 8); /* order_hint */
    bw_put(&w, 0, 1); /* render_and_frame_size_different */
    bw_put(&w, 0, 1); /* disable_frame_end_update_cdf */
    /* tiles: uniform = 1, 1x1 */
    bw_put(&w, 1, 1);
    const unsigned across = (width + 63u) / 64u, down = (height + 63u) / 64u;
    if (across > 1) bw_put(&w, 0, 1);
    if (down > 1) bw_put(&w, 0, 1);
    /* quant */
    bw_put(&w, 100, 8);
    bw_put(&w, 0, 1); bw_put(&w, 0, 1); bw_put(&w, 0, 1);
    bw_put(&w, 0, 1); /* using_qmatrix */
    bw_put(&w, 0, 1); /* segmentation_enabled */
    bw_put(&w, 0, 1); /* delta_q_present */
    /* loop filter */
    bw_put(&w, 0, 6); bw_put(&w, 0, 6);
    bw_put(&w, 0, 3); /* sharpness */
    bw_put(&w, 0, 1); /* loop_filter_delta_enabled */
    bw_put(&w, 0, 1); /* tx_mode */
    bw_put(&w, 0, 1); /* reduced_tx_set */
    /* film_grain_params() */
    bw_put(&w, 1, 1); /* apply_grain = 1 */
    bw_put(&w, seed, 16); /* grain_seed */
    /* update_grain is implicitly 1 for KEY_FRAME */
    bw_put(&w, 2, 4); /* num_y_points = 2 */
    bw_put(&w, 16, 8); bw_put(&w, 40, 8); /* point_y[0] */
    bw_put(&w, 128, 8); bw_put(&w, 96, 8); /* point_y[1] */
    bw_put(&w, 1, 1); /* chroma_scaling_from_luma = 1 */
    bw_put(&w, 2, 2); /* grain_scaling_minus_8 = 2 */
    bw_put(&w, 1, 2); /* ar_coeff_lag = 1 (2*1*(1+1) = 4 luma coeffs, 5 chroma coeffs each) */
    for (unsigned i = 0; i < 4; ++i) bw_put(&w, 10u + i, 8); /* ar_coeffs_y_plus_128 */
    for (unsigned i = 0; i < 5; ++i) bw_put(&w, 20u + i, 8); /* ar_coeffs_cb_plus_128 */
    for (unsigned i = 0; i < 5; ++i) bw_put(&w, 30u + i, 8); /* ar_coeffs_cr_plus_128 */
    bw_put(&w, 1, 2); /* ar_coeff_shift_minus_6 = 1 */
    bw_put(&w, 2, 2); /* grain_scale_shift = 2 */
    bw_put(&w, 1, 1); /* overlap_flag = 1 */
    bw_put(&w, 1, 1); /* clip_to_restricted_range = 1 */
    while (w.bits & 7u) bw_put(&w, 0, 1);
    /* append 2 tile bytes */
    bw_put(&w, 0xaa, 8);
    bw_put(&w, 0xbb, 8);
    const size_t pLen = w.bits / 8;
    assert(pLen < 128 && pLen + 2 <= cap);
    out[0] = (6u << 3) | 0x02u; /* OBU_FRAME + has_size */
    out[1] = (uint8_t)pLen;
    memcpy(out + 2, w.data, pLen);
    return pLen + 2;
}

/* A shown INTER or SWITCH frame without loop filter deltas. SWITCH carries no update_grain bit. */
static size_t build_av1_inter_obu_with_grain(uint8_t *out, size_t cap, const struct garnet_vt_av1_parameters *params,
                                             uint32_t width, uint32_t height, bool switchFrame, bool lossless,
                                             uint16_t seed) {
    struct bit_writer w = {0};
    bw_put(&w, 0, 1); /* show_existing_frame */
    bw_put(&w, switchFrame ? 3 : 1, 2);
    bw_put(&w, 1, 1); /* show_frame */
    if (!switchFrame) bw_put(&w, 0, 1); /* error_resilient_mode, implied by SWITCH */
    bw_put(&w, 0, 1); /* disable_cdf_update */
    bw_put(&w, 0, 1); /* allow_screen_content_tools */
    if (!switchFrame) bw_put(&w, 0, 1); /* frame_size_override_flag, implied by SWITCH */
    bw_put(&w, 0, 8); /* order_hint */
    if (!switchFrame) {
        bw_put(&w, 0, 3); /* primary_ref_frame */
        bw_put(&w, 0xff, 8); /* refresh_frame_flags */
    } else {
        for (int r = 0; r < 8; ++r) bw_put(&w, 0, 8); /* ref_order_hint */
    }
    bw_put(&w, 0, 1); /* frame_refs_short_signaling */
    for (int r = 0; r < 7; ++r) bw_put(&w, 0, 3);
    if (switchFrame) {
        bw_put(&w, width - 1u, params->sequence.frame_width_bits_minus_1 + 1u);
        bw_put(&w, height - 1u, params->sequence.frame_height_bits_minus_1 + 1u);
    }
    bw_put(&w, 0, 1); /* render_and_frame_size_different */
    bw_put(&w, 0, 1); /* allow_high_precision_mv */
    bw_put(&w, 1, 1); /* is_filter_switchable */
    bw_put(&w, 0, 1); /* is_motion_mode_switchable */
    bw_put(&w, 0, 1); /* disable_frame_end_update_cdf */
    bw_put(&w, 1, 1); /* uniform tiles */
    if (width > 64u) bw_put(&w, 0, 1);
    if (height > 64u) bw_put(&w, 0, 1);
    bw_put(&w, lossless ? 0u : 100u, 8); /* base_q_idx */
    bw_put(&w, 0, 3); /* delta_coded */
    bw_put(&w, 0, 1); /* using_qmatrix */
    bw_put(&w, 0, 1); /* segmentation_enabled */
    if (!lossless) {
        bw_put(&w, 0, 1); /* delta_q_present */
        bw_put(&w, 0, 12); /* loop_filter_level */
        bw_put(&w, 0, 3); /* sharpness */
        bw_put(&w, 0, 1); /* loop_filter_delta_enabled */
        bw_put(&w, 0, 1); /* tx_mode_select */
    }
    bw_put(&w, 0, 1); /* reference_select */
    bw_put(&w, 0, 1); /* reduced_tx_set */
    bw_put(&w, 0, 7); /* is_global */
    bw_put(&w, 1, 1); /* apply_grain */
    bw_put(&w, seed, 16);
    if (!switchFrame) bw_put(&w, 1, 1); /* update_grain */
    bw_put(&w, 1, 4); /* num_y_points */
    bw_put(&w, 33, 8); bw_put(&w, 77, 8);
    bw_put(&w, 1, 1); /* chroma_scaling_from_luma */
    bw_put(&w, 1, 2); /* grain_scaling_minus_8 */
    bw_put(&w, 0, 2); /* ar_coeff_lag */
    bw_put(&w, 90, 8); bw_put(&w, 91, 8); /* cb and cr coefficients */
    bw_put(&w, 1, 2); /* ar_coeff_shift_minus_6 */
    bw_put(&w, 0, 2); /* grain_scale_shift */
    bw_put(&w, 1, 1); /* overlap_flag */
    bw_put(&w, 0, 1); /* clip_to_restricted_range */
    while (w.bits & 7u) bw_put(&w, 0, 1);
    bw_put(&w, 0xaabb, 16);
    const size_t pLen = w.bits / 8;
    assert(pLen < 128 && pLen + 2 <= cap);
    out[0] = (6u << 3) | 0x02u;
    out[1] = (uint8_t)pLen;
    memcpy(out + 2, w.data, pLen);
    return pLen + 2;
}

static void test_av1_switch_grain_and_lossless_filter_deltas(void) {
    uint8_t obu[128], seqPayload[64];
    size_t seqLen = 0;
    struct garnet_vt_av1_parameters params;
    build_av1_seq_obu_fg(obu, sizeof(obu), 640, 360, true, seqPayload, &seqLen);
    assert(garnet_vt_av1_parse_sequence(&params, seqPayload, seqLen) == VK_SUCCESS);
    struct garnet_vt_av1_dpb dpb = {0};
    struct garnet_vt_av1_native_plan plans[2];
    uint32_t count = 0;
    size_t len = build_av1_keyframe_obu_with_grain(obu, sizeof(obu), 640, 360, 0x5A3Cu);
    assert(garnet_vt_av1_plan_tu(&params, obu, len, (VkExtent2D){640, 360}, &dpb, plans, 2, &count, NULL) == VK_SUCCESS);
    dpb = plans[0].nextDpb;

    len = build_av1_inter_obu_with_grain(obu, sizeof(obu), &params, 640, 360, true, false, 0x7123u);
    assert(garnet_vt_av1_plan_tu(&params, obu, len, (VkExtent2D){640, 360}, &dpb, plans, 2, &count, NULL) == VK_SUCCESS);
    assert(count == 1u && plans[0].hasFilmGrain && plans[0].filmGrain.flags.update_grain);
    assert(plans[0].filmGrain.grain_seed == 0x7123u && plans[0].filmGrain.num_y_points == 1u &&
           plans[0].filmGrain.point_y_value[0] == 33u && plans[0].filmGrain.point_y_scaling[0] == 77u);

    /* A lossless frame codes no deltas, so it must not pass on those of its primary reference. */
    const unsigned ref = dpb.map[0];
    dpb.slots[ref].filter.loop_filter_ref_deltas[1] = 7;
    dpb.slots[ref].filter.loop_filter_mode_deltas[0] = 3;
    len = build_av1_inter_obu_with_grain(obu, sizeof(obu), &params, 640, 360, false, false, 1u);
    assert(garnet_vt_av1_plan_tu(&params, obu, len, (VkExtent2D){640, 360}, &dpb, plans, 2, &count, NULL) == VK_SUCCESS);
    const StdVideoAV1LoopFilter *kept = &plans[0].nextDpb.slots[plans[0].setupSlot].filter;
    assert(kept->loop_filter_ref_deltas[1] == 7 && kept->loop_filter_mode_deltas[0] == 3);
    len = build_av1_inter_obu_with_grain(obu, sizeof(obu), &params, 640, 360, false, true, 1u);
    assert(garnet_vt_av1_plan_tu(&params, obu, len, (VkExtent2D){640, 360}, &dpb, plans, 2, &count, NULL) == VK_SUCCESS);
    const StdVideoAV1LoopFilter *reset = &plans[0].nextDpb.slots[plans[0].setupSlot].filter;
    assert(reset->loop_filter_ref_deltas[0] == 1 && reset->loop_filter_ref_deltas[1] == 0 &&
           reset->loop_filter_ref_deltas[4] == -1 && reset->loop_filter_mode_deltas[0] == 0);
}

static bool read_flat_sample(const void *sample, size_t offset, void *output, size_t length) {
    memcpy(output, (const uint8_t *)sample + offset, length);
    return true;
}

static void test_hevc_rasl_sample(void) {
    /* SEI, then RASL_R and RASL_N slices, then an enhancement-layer TRAIL_R that does not count. */
    const uint8_t rasl[] = { 0, 3, 39u << 1, 1u, 0xAA, 0, 3, 9u << 1, 1u, 0xAA, 0, 3, 8u << 1, 1u, 0xAA,
                             0, 3, 1u << 1, (1u << 3) | 1u, 0xAA };
    const uint8_t mixed[] = { 0, 3, 9u << 1, 1u, 0xAA, 0, 3, 1u << 1, 1u, 0xAA };
    const uint8_t radl[] = { 0, 3, 7u << 1, 1u, 0xAA };
    assert(garnet_vt_nal_sample_is_rasl(2u, read_flat_sample, rasl, sizeof(rasl)));
    assert(!garnet_vt_nal_sample_is_rasl(2u, read_flat_sample, mixed, sizeof(mixed)));
    assert(!garnet_vt_nal_sample_is_rasl(2u, read_flat_sample, radl, sizeof(radl)));
    assert(!garnet_vt_nal_sample_is_rasl(2u, read_flat_sample, rasl, 5u)); /* SEI only */
    assert(!garnet_vt_nal_sample_is_rasl(2u, read_flat_sample, rasl, sizeof(rasl) - 1u)); /* truncated */
    assert(!garnet_vt_nal_sample_is_rasl(3u, read_flat_sample, rasl, sizeof(rasl)));
}

static void test_screen_sharing_444_av1_grain_and_hevc_resize(void) {
    /* 1. Screen Sharing pixel-rate query helper. */
    const uint64_t dec8k = garnet_vt_max_pixels_per_second((VkExtent2D){8192, 4352}, 'hvc1', false);
    assert(dec8k == 8192ull * 4352ull * 30ull);
    const uint64_t enc4k = garnet_vt_max_pixels_per_second((VkExtent2D){3840, 2160}, 'hvc1', true);
    assert(enc4k == 3840ull * 2160ull * 60ull);
    assert(garnet_vt_max_pixels_per_second((VkExtent2D){0, 0}, 'avc1', false) == 0ull);
    assert(garnet_vt_max_pixels_per_second((VkExtent2D){0, 0}, 'av01', true) == 0ull);
    assert(garnet_vt_max_pixels_per_second((VkExtent2D){1920, 1080}, 'XXXX', false) == 0ull);
    assert(garnet_vt_max_pixels_per_second((VkExtent2D){1920, 1080}, 'vp09', false) == 1920ull * 1080ull * 60ull);
    assert(garnet_vt_max_pixels_per_second((VkExtent2D){1920, 1080}, 'vp09', true) == 0ull);

    /* 2. 4:4:4 encode profile parsing + honest hardware-gated capability probe. */
    struct garnet_vt_profile_level lvl = {0};
    assert(garnet_vt_parse_profile_level('avc1', 8, "H264_High444_AutoLevel", &lvl));
    assert(lvl.chroma == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR &&
           lvl.h264Profile == STD_VIDEO_H264_PROFILE_IDC_HIGH_444_PREDICTIVE && lvl.autoLevel);
    assert(garnet_vt_parse_profile_level('avc1', 8, "H264_High444_4_1", &lvl));
    assert(lvl.chroma == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR &&
           lvl.h264Level == STD_VIDEO_H264_LEVEL_IDC_4_1 && !lvl.autoLevel);
    assert(!garnet_vt_parse_profile_level('avc1', 10, "H264_High444_AutoLevel", &lvl));

    assert(garnet_vt_parse_profile_level('hvc1', 8, "HEVC_Main444_AutoLevel", &lvl));
    assert(lvl.chroma == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR &&
           lvl.h265Profile == STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS);
    assert(!garnet_vt_parse_profile_level('hvc1', 10, "HEVC_Main444_AutoLevel", &lvl));
    assert(garnet_vt_parse_profile_level('hvc1', 10, "HEVC_Main44410_AutoLevel", &lvl));
    assert(lvl.chroma == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR &&
           lvl.h265Profile == STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS);
    assert(!garnet_vt_parse_profile_level('hvc1', 8, "HEVC_Main44410_AutoLevel", &lvl));

    assert(garnet_vt_parse_profile_level('av01', 8, "AV1_High_AutoLevel", &lvl));
    assert(lvl.chroma == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR &&
           lvl.av1Profile == STD_VIDEO_AV1_PROFILE_HIGH);
    assert(garnet_vt_parse_profile_level('av01', 10, "AV1_High_5_1", &lvl));
    assert(lvl.chroma == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR &&
           lvl.av1Level == STD_VIDEO_AV1_LEVEL_5_1);

    struct garnet_vt_profile prof444 = {0};
    assert(garnet_vt_init_profile(&prof444, 'hvc1', VK_QUEUE_VIDEO_ENCODE_BIT_KHR,
                                  VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR, 10,
                                  STD_VIDEO_H264_PROFILE_IDC_INVALID, false) == VK_SUCCESS);
    assert(prof444.info.chromaSubsampling == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR &&
           prof444.codec.encodeH265.stdProfileIdc == STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS);

    mock_reset();
    const struct garnet_video_device dev = make_mock_device();
    /* Fail closed when hardware reports 4:4:4 profile unsupported. */
    mock.reject444Caps = true;
    assert(!garnet_vt_probe_encode_444_support(&dev, 'avc1', 8));
    assert(!garnet_vt_probe_encode_444_support(&dev, 'hvc1', 8));
    assert(!garnet_vt_probe_encode_444_support(&dev, 'hvc1', 10));
    assert(!garnet_vt_probe_encode_444_support(&dev, 'av01', 10));
    /* Succeeds only when hardware caps query accepts the 4:4:4 profile. */
    mock.reject444Caps = false;
    assert(garnet_vt_probe_encode_444_support(&dev, 'avc1', 8));
    assert(!garnet_vt_probe_encode_444_support(&dev, 'avc1', 10));
    assert(garnet_vt_probe_encode_444_support(&dev, 'hvc1', 10));
    assert(garnet_vt_probe_encode_444_support(&dev, 'av01', 8));
    assert(!garnet_vt_probe_encode_444_support(NULL, 'hvc1', 8));

    /* 2b. Video capabilities queries must chain the codec-specific caps struct for every codec/direction. */
    const uint32_t decFourccs[4] = { 'avc1', 'hvc1', 'av01', 'vp09' };
    for (size_t i = 0; i < 4; ++i) {
        struct garnet_vt_profile dp = {0};
        assert(garnet_vt_init_profile(&dp, decFourccs[i], VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                      VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8,
                                      STD_VIDEO_H264_PROFILE_IDC_HIGH, false) == VK_SUCCESS);
        VkVideoCapabilitiesKHR dc = {0};
        assert(garnet_vt_query_video_capabilities(&dev, &dp.info, &dc) == VK_SUCCESS);
        assert(dc.pNext == NULL && dc.maxCodedExtent.width == 8192u && dc.maxCodedExtent.height == 4352u);
    }
    const uint32_t encFourccs[3] = { 'avc1', 'hvc1', 'av01' };
    for (size_t i = 0; i < 3; ++i) {
        struct garnet_vt_profile ep = {0};
        assert(garnet_vt_init_profile(&ep, encFourccs[i], VK_QUEUE_VIDEO_ENCODE_BIT_KHR,
                                      VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8,
                                      STD_VIDEO_H264_PROFILE_IDC_HIGH, false) == VK_SUCCESS);
        VkVideoCapabilitiesKHR ec = {0};
        assert(garnet_vt_query_video_capabilities(&dev, &ep.info, &ec) == VK_SUCCESS);
        assert(ec.pNext == NULL && ec.maxCodedExtent.width == 8192u && ec.maxCodedExtent.height == 4352u);
    }
    VkVideoProfileInfoKHR badOp = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR,
        .videoCodecOperation = VK_VIDEO_CODEC_OPERATION_NONE_KHR,
    };
    VkVideoCapabilitiesKHR badCaps = {0};
    assert(garnet_vt_query_video_capabilities(&dev, &badOp, &badCaps) ==
           VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR);

    /* 3. AV1 film grain synthesis metadata plumbing (inspect + native planner + binary packing). */
    uint8_t seqObu[64], seqPayload[64], fgFrameObu[128];
    size_t seqPayloadLen = 0;
    build_av1_seq_obu_fg(seqObu, sizeof(seqObu), 640, 360, true, seqPayload, &seqPayloadLen);
    const size_t fgFrameLen = build_av1_keyframe_obu_with_grain(fgFrameObu, sizeof(fgFrameObu), 640, 360, 0x5A3Cu);
    struct garnet_vt_av1_parameters av1Params;
    assert(garnet_vt_av1_parse_sequence(&av1Params, seqPayload, seqPayloadLen) == VK_SUCCESS);
    assert(av1Params.sequence.flags.film_grain_params_present == 1);

    struct garnet_vt_av1_dpb av1Dpb = {0};
    struct garnet_vt_av1_tu_result tuSummary = { .outputMirrorIndex = -1, .outputDpbSlot = -1 };
    assert(garnet_vt_inspect_av1_tu(&av1Params, fgFrameObu, fgFrameLen, (VkExtent2D){640, 360},
                                    &av1Dpb, &tuSummary) == VK_SUCCESS);
    assert(tuSummary.hasFilmGrain);
    assert(tuSummary.filmGrain.grain_seed == 0x5A3Cu);
    assert(tuSummary.filmGrain.num_y_points == 2u);
    assert(tuSummary.filmGrain.point_y_value[0] == 16u && tuSummary.filmGrain.point_y_scaling[0] == 40u);
    assert(tuSummary.filmGrain.point_y_value[1] == 128u && tuSummary.filmGrain.point_y_scaling[1] == 96u);
    assert(tuSummary.filmGrain.flags.chroma_scaling_from_luma == 1u);
    assert(tuSummary.filmGrain.flags.overlap_flag == 1u);
    assert(tuSummary.filmGrain.flags.clip_to_restricted_range == 1u);
    assert(tuSummary.filmGrain.ar_coeff_lag == 1u && tuSummary.filmGrain.ar_coeffs_y_plus_128[3] == 13);

    struct garnet_vt_av1_native_plan plans[2];
    uint32_t planCount = 0;
    assert(garnet_vt_av1_plan_tu(&av1Params, fgFrameObu, fgFrameLen, (VkExtent2D){640, 360},
                                 &av1Dpb, plans, 2, &planCount, NULL) == VK_SUCCESS);
    assert(planCount == 1u && plans[0].hasFilmGrain && plans[0].filmGrain.grain_seed == 0x5A3Cu);

    uint8_t packedGrain[GARNET_VT_AV1_FILM_GRAIN_META_BYTES];
    size_t packedBytes = 0;
    assert(garnet_vt_av1_pack_film_grain_meta(&tuSummary.filmGrain, packedGrain, &packedBytes));
    assert(packedBytes == GARNET_VT_AV1_FILM_GRAIN_META_BYTES);
    assert(memcmp(packedGrain, "GFG1", 4) == 0);
    assert(packedGrain[4] == (0x01u | 0x02u | 0x04u | 0x08u));
    assert(packedGrain[5] == 0x3Cu && packedGrain[6] == 0x5Au);
    assert(packedGrain[20] == 2u); /* num_y_points */
    StdVideoAV1FilmGrain badGrain = tuSummary.filmGrain;
    badGrain.num_y_points = STD_VIDEO_AV1_MAX_NUM_Y_POINTS + 1u;
    assert(!garnet_vt_av1_pack_film_grain_meta(&badGrain, packedGrain, &packedBytes));

    /* 4. HEVC BLA IRAP reset + LTR + mid-stream atomic resolution change with OOM rollback. */
    mock_reset();
    uint8_t vps0[128], spsSmall[256], ppsSmall[128];
    const size_t vps0Len = build_hevc_vps(vps0, sizeof(vps0), 0, false);
    const size_t spsSmallLen = build_hevc_sps(spsSmall, sizeof(spsSmall), 0, 0, 640, 360, 8, false, false, true, false);
    const size_t ppsSmallLen = build_hevc_pps(ppsSmall, sizeof(ppsSmall), 0, 0, false);
    const uint8_t *smallNals[3] = { vps0, spsSmall, ppsSmall };
    const size_t smallLens[3] = { vps0Len, spsSmallLen, ppsSmallLen };

    uint8_t spsBig[256], ppsBig[128], spsBig10[256];
    const size_t spsBigLen = build_hevc_sps(spsBig, sizeof(spsBig), 0, 0, 1920, 1080, 8, false, false, true, false);
    const size_t ppsBigLen = build_hevc_pps(ppsBig, sizeof(ppsBig), 0, 0, false);
    const size_t spsBig10Len = build_hevc_sps(spsBig10, sizeof(spsBig10), 0, 0, 1920, 1080, 10, false, false, true, false);
    const uint8_t *bigNals[3] = { vps0, spsBig, ppsBig };
    const size_t bigLens[3] = { vps0Len, spsBigLen, ppsBigLen };
    const uint8_t *big10Nals[3] = { vps0, spsBig10, ppsBig };
    const size_t big10Lens[3] = { vps0Len, spsBig10Len, ppsBigLen };

    struct garnet_vt_h265_parameters smallParams = {0}, bigParams = {0}, big10Params = {0};
    assert(garnet_vt_h265_parameters_init(&smallParams, smallNals, smallLens) == VK_SUCCESS);
    assert(garnet_vt_h265_parameters_init(&bigParams, bigNals, bigLens) == VK_SUCCESS);
    assert(garnet_vt_h265_parameters_init(&big10Params, big10Nals, big10Lens) == VK_SUCCESS);

    VkExtent2D nextCoded = {0}, nextVis = {0};
    uint32_t nextLayers = 0;
    assert(!garnet_vt_h265_needs_session_resize((VkExtent2D){640, 360}, 8, &smallParams, &nextCoded, &nextVis, &nextLayers));
    assert(!garnet_vt_h265_needs_session_resize((VkExtent2D){640, 360}, 8, &big10Params, &nextCoded, &nextVis, &nextLayers));
    assert(garnet_vt_h265_needs_session_resize((VkExtent2D){640, 360}, 8, &bigParams, &nextCoded, &nextVis, &nextLayers));
    assert(nextCoded.width == 1920 && nextCoded.height == 1080 && nextVis.width == 1920 && nextVis.height == 1080);

    struct garnet_vt_profile hevcProf = {0};
    assert(garnet_vt_init_profile(&hevcProf, 'hvc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                  VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8,
                                  STD_VIDEO_H264_PROFILE_IDC_INVALID, false) == VK_SUCCESS);
    struct garnet_vt_session hevcSession = {0};
    struct garnet_vt_dpb_image hevcDpbImg = {0};
    struct garnet_vt_h265_dpb hevcDpb = {0};
    VkExtent2D activeCoded = {640, 360};
    bool initDpb = true;
    assert(garnet_vt_h265_decode_session(&dev, &smallParams, &hevcSession) == VK_SUCCESS);
    assert(garnet_vt_create_dpb(&dev, &hevcProf.info, activeCoded, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
                                4, false, &hevcDpbImg) == VK_SUCCESS);

    /* Verify BLA_W_LP (nalType=16) resets DPB cleanly after an IDR + P frame. */
    uint8_t sliceBuf[128] = {0, 0, 0, 1};
    const uint32_t off0 = 0;
    struct garnet_vt_h265_native_plan hevcPlan = {0};
    size_t slen = build_hevc_slice(sliceBuf + 4, sizeof(sliceBuf) - 4, 19, 0, 2, 0, false, false, 0, 0, 0, 0, false, false, 0);
    assert(garnet_vt_h265_plan_frame(&smallParams, sliceBuf, 4 + slen, &off0, 1, &hevcDpb, &hevcPlan) == VK_SUCCESS);
    hevcDpb = hevcPlan.nextDpb;
    slen = build_hevc_slice(sliceBuf + 4, sizeof(sliceBuf) - 4, 1, 0, 1, 1, true, true, 0, 0, 0, 0, false, false, 0);
    assert(garnet_vt_h265_plan_frame(&smallParams, sliceBuf, 4 + slen, &off0, 1, &hevcDpb, &hevcPlan) == VK_SUCCESS);
    hevcDpb = hevcPlan.nextDpb;
    assert(hevcDpb.active == 0x3u);
    slen = build_hevc_slice(sliceBuf + 4, sizeof(sliceBuf) - 4, 16, 0, 2, 0, false, true, 0, 0, 0, 0, false, false, 0);
    assert(garnet_vt_h265_plan_frame(&smallParams, sliceBuf, 4 + slen, &off0, 1, &hevcDpb, &hevcPlan) == VK_SUCCESS);
    assert(hevcPlan.reset && hevcPlan.nextDpb.active == 0x1u);
    hevcDpb = hevcPlan.nextDpb;

    /* A sub-layer non-reference picture (TRAIL_N) stays in the DPB: a higher sub-layer may refer to it. */
    struct garnet_vt_h265_dpb layeredDpb = {0};
    static const uint8_t layeredTypes[3] = {19, 0, 1};
    for (uint32_t i = 0; i < 3u; ++i) {
        slen = build_hevc_slice(sliceBuf + 4, sizeof(sliceBuf) - 4, layeredTypes[i], 0, i ? 1 : 2, i, i != 0, i != 0,
                                0, 0, 0, 0, false, false, 0);
        assert(garnet_vt_h265_plan_frame(&smallParams, sliceBuf, 4 + slen, &off0, 1, &layeredDpb, &hevcPlan) == VK_SUCCESS);
        layeredDpb = hevcPlan.nextDpb;
        assert(layeredDpb.active & (1u << hevcPlan.setupSlot));
    }
    assert(hevcPlan.refCount == 1 && hevcPlan.refInfos[0].PicOrderCntVal == 1);

    /* Inject DPB image OOM during mid-stream resize: old session/DPB must stay intact with zero leaks. */
    const VkVideoSessionKHR origSession = hevcSession.handle;
    const VkImage origDpbImg = hevcDpbImg.image;
    mock.failCreateImageAt = mock.createImageCalls + 1;
    assert(garnet_vt_h265_resize_session(&dev, &hevcProf, &bigParams, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
                                         &smallParams, &hevcSession, &hevcDpbImg, &hevcDpb,
                                         &activeCoded, &initDpb) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
    assert(hevcSession.handle == origSession && hevcDpbImg.image == origDpbImg);
    assert(activeCoded.width == 640 && activeCoded.height == 360 && initDpb == true && hevcDpb.active == 0x1u);
    assert(mock.liveSessions == 1 && mock.liveParams == 1 && mock.liveImages == 1);

    /* Now allow resize to succeed: 640x360 -> 1920x1080 atomically. */
    mock.failCreateImageAt = 0;
    assert(garnet_vt_h265_resize_session(&dev, &hevcProf, &bigParams, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
                                         &smallParams, &hevcSession, &hevcDpbImg, &hevcDpb,
                                         &activeCoded, &initDpb) == VK_SUCCESS);
    assert(hevcSession.handle != origSession && hevcDpbImg.image != origDpbImg);
    assert(activeCoded.width == 1920 && activeCoded.height == 1080 && !initDpb && !hevcDpb.initialized);
    assert(mock.lastSessionExtent.width == 1920 && mock.lastSessionExtent.height == 1080);
    assert(mock.liveSessions == 1 && mock.liveParams == 1 && mock.liveImages == 1);

    /* Decode IDR + LTR P-frame on the resized 1920x1080 parameter set. */
    slen = build_hevc_slice(sliceBuf + 4, sizeof(sliceBuf) - 4, 19, 0, 2, 0, false, false, 0, 0, 0, 0, false, false, 0);
    assert(garnet_vt_h265_plan_frame(&smallParams, sliceBuf, 4 + slen, &off0, 1, &hevcDpb, &hevcPlan) == VK_SUCCESS);
    hevcDpb = hevcPlan.nextDpb;
    slen = build_hevc_slice(sliceBuf + 4, sizeof(sliceBuf) - 4, 1, 0, 1, 1, false, true, 0, 0, 1, 0, true, false, 0);
    assert(garnet_vt_h265_plan_frame(&smallParams, sliceBuf, 4 + slen, &off0, 1, &hevcDpb, &hevcPlan) == VK_SUCCESS);
    assert(hevcPlan.refCount == 1 && hevcPlan.refSlots[0] == 0);

    garnet_vt_destroy_dpb(&dev, &hevcDpbImg);
    garnet_vt_destroy_session(&dev, &hevcSession);
    assert(mock.liveSessions == 0 && mock.liveParams == 0 && mock.liveImages == 0 &&
           mock.liveViews == 0 && mock.liveMemories == 0);
}

static void test_h264_idr_resize_and_inband_sps_pps(void) {
    mock_reset();
    const struct garnet_video_device dev = make_mock_device();

    uint8_t sps360[512], sps360Vui[512], sps720[512], ppsBase[512], ppsScale[512];
    const size_t sps360Len = build_h264_sps(sps360, sizeof(sps360), 0, 40, 23, 2, false, false);
    const size_t sps360VuiLen = build_h264_sps(sps360Vui, sizeof(sps360Vui), 0, 40, 23, 2, true, true);
    const size_t sps720Len = build_h264_sps(sps720, sizeof(sps720), 0, 80, 45, 4, false, false);
    const size_t ppsBaseLen = build_h264_pps(ppsBase, sizeof(ppsBase), 0, 0, false);
    const size_t ppsScaleLen = build_h264_pps(ppsScale, sizeof(ppsScale), 0, 0, true);

    uint8_t idrSlice[128], pSlice[128];
    const size_t idrLen = build_h264_slice_mmco(idrSlice, sizeof(idrSlice), 3, 5, 2, 0, 0, 0, false, NULL, 0);
    const size_t pLen = build_h264_slice_mmco(pSlice, sizeof(pSlice), 2, 1, 0, 0, 1, 2, false, NULL, 0);

    struct garnet_vt_h264_parameters params = {0};
    assert(garnet_vt_h264_parameters_init(&params, sps360, sps360Len, ppsBase, ppsBaseLen) == VK_SUCCESS);

    struct garnet_vt_profile profile = {0};
    assert(garnet_vt_init_profile(&profile, 'avc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                  VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8,
                                  STD_VIDEO_H264_PROFILE_IDC_HIGH, false) == VK_SUCCESS);
    struct garnet_vt_session session = {0};
    struct garnet_vt_dpb_image dpbImg = {0};
    struct garnet_vt_h264_dpb h264Dpb = {0}, pending = {0};
    VkExtent2D coded = {640, 368};
    bool initializedDpb = true;
    assert(garnet_vt_h264_decode_session(&dev, &params, &session) == VK_SUCCESS);
    assert(session.maxCodedExtent.width == 640 && session.maxCodedExtent.height == 368 &&
           session.maxDpbSlots == 3 && session.bitDepth == 8 && !session.fullRange);
    assert(garnet_vt_create_dpb(&dev, &profile.info, coded, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
                                3, false, &dpbImg) == VK_SUCCESS);

    uint8_t sampleBuf[2048], bsBuf[2048];
    uint32_t offsets[4];
    size_t packedBytes = 0;
    uint32_t sliceCount = 0;
    const struct garnet_vt_bitstream bs = { .buffer = (VkBuffer)(uintptr_t)9, .mapping = bsBuf, .bytes = sizeof(bsBuf) };
    VkVideoPictureResourceInfoKHR dst = { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
        .codedExtent = coded, .imageViewBinding = (VkImageView)(uintptr_t)10 };
    VkVideoPictureResourceInfoKHR slots[17];
    for (int i = 0; i < 17; ++i) slots[i] = dst;

    /* 1. Initial 360p IDR + P decode; identical repeated in-band SPS/PPS on IDR is a zero-rebuild no-op. */
    size_t pos = 0;
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), sps360, sps360Len);
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), sps360, sps360Len); /* identical dup */
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), ppsBase, ppsBaseLen);
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), idrSlice, idrLen);

    struct garnet_vt_h264_inband_update *inband = malloc(sizeof(*inband));
    assert(inband != NULL);
    assert(garnet_vt_h264_inspect_inband_sample(&params, 4, test_mem_sample_reader, sampleBuf, pos, inband) == VK_SUCCESS);
    assert(inband->hasParamSets && inband->hasIdr && !inband->changed && inband->activeSpsValid && inband->activeSpsId == 0);
    assert(garnet_vt_pack_nal_sample('avc1', 4, test_mem_sample_reader, sampleBuf, pos,
                                     bsBuf, sizeof(bsBuf), offsets, 4, &packedBytes, &sliceCount) == VK_SUCCESS);
    assert(sliceCount == 1);
    assert(garnet_vt_record_h264(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)11, &bs, packedBytes,
                                 offsets, sliceCount, &dst, slots, &h264Dpb, &pending) == VK_SUCCESS);
    h264Dpb = pending;

    /* Fast path: P-slice with no in-band SPS/PPS. */
    pos = append_avcc_nal(sampleBuf, 0, sizeof(sampleBuf), pSlice, pLen);
    assert(garnet_vt_h264_inspect_inband_sample(&params, 4, test_mem_sample_reader, sampleBuf, pos, inband) == VK_SUCCESS);
    assert(!inband->hasParamSets && !inband->hasIdr && !inband->changed);
    assert(garnet_vt_pack_nal_sample('avc1', 4, test_mem_sample_reader, sampleBuf, pos,
                                     bsBuf, sizeof(bsBuf), offsets, 4, &packedBytes, &sliceCount) == VK_SUCCESS);
    assert(garnet_vt_record_h264(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)11, &bs, packedBytes,
                                 offsets, sliceCount, &dst, slots, &h264Dpb, &pending) == VK_SUCCESS);
    h264Dpb = pending;
    assert(h264Dpb.active == 0x3u);

    /* 2. Fail-closed checks: changed SPS on non-IDR, conflicting same-ID SPS in one AU, param-set-only AU. */
    pos = 0;
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), sps720, sps720Len);
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), ppsBase, ppsBaseLen);
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), pSlice, pLen);
    assert(garnet_vt_h264_inspect_inband_sample(&params, 4, test_mem_sample_reader, sampleBuf, pos, inband) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    pos = 0;
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), sps360, sps360Len);
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), sps720, sps720Len);
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), ppsBase, ppsBaseLen);
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), idrSlice, idrLen);
    assert(garnet_vt_h264_inspect_inband_sample(&params, 4, test_mem_sample_reader, sampleBuf, pos, inband) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    pos = 0;
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), sps720, sps720Len);
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), ppsBase, ppsBaseLen);
    assert(garnet_vt_h264_inspect_inband_sample(&params, 4, test_mem_sample_reader, sampleBuf, pos, inband) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    /* 3. 360p -> 720p growth via same-ID (sps_id=0, pps_id=0) in-band IDR sample. */
    pos = 0;
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), sps720, sps720Len);
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), ppsBase, ppsBaseLen);
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), idrSlice, idrLen);
    assert(garnet_vt_h264_inspect_inband_sample(&params, 4, test_mem_sample_reader, sampleBuf, pos, inband) == VK_SUCCESS);
    assert(inband->hasParamSets && inband->hasIdr && inband->changed && inband->activeSpsValid && inband->activeSpsId == 0);
    VkExtent2D nextCoded = {0}, nextVis = {0};
    uint32_t nextLayers = 0;
    StdVideoH264ProfileIdc nextProf = STD_VIDEO_H264_PROFILE_IDC_INVALID;
    assert(garnet_vt_h264_needs_session_resize(coded, &inband->params, &nextCoded, &nextVis, &nextLayers, &nextProf));
    assert(nextCoded.width == 1280 && nextCoded.height == 720 && nextVis.width == 1280 && nextVis.height == 720 &&
           nextLayers == 5 && nextProf == STD_VIDEO_H264_PROFILE_IDC_HIGH);

    /* OOM during DPB creation on growth must leave old 360p session/params/DPB intact with zero leaks. */
    const VkVideoSessionKHR sess360 = session.handle;
    const VkVideoSessionParametersKHR params360 = session.parameters;
    const VkImage dpb360 = dpbImg.image;
    mock.failCreateImageAt = mock.createImageCalls + 1;
    assert(garnet_vt_h264_resize_session(&dev, &profile, &inband->params, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
                                         &params, &session, &dpbImg, &h264Dpb, &coded, &initializedDpb) ==
           VK_ERROR_OUT_OF_DEVICE_MEMORY);
    assert(session.handle == sess360 && session.parameters == params360 && dpbImg.image == dpb360);
    assert(coded.width == 640 && coded.height == 368 && initializedDpb && h264Dpb.active == 0x3u);
    assert(mock.liveSessions == 1 && mock.liveParams == 1 && mock.liveImages == 1);

    /* Growth succeeds atomically: rebuilds VkVideoSessionKHR, VkVideoSessionParametersKHR, and DPB. */
    mock.failCreateImageAt = 0;
    assert(garnet_vt_h264_resize_session(&dev, &profile, &inband->params, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
                                         &params, &session, &dpbImg, &h264Dpb, &coded, &initializedDpb) == VK_SUCCESS);
    assert(session.handle != sess360 && session.parameters != params360 && dpbImg.image != dpb360);
    assert(session.maxCodedExtent.width == 1280 && session.maxCodedExtent.height == 720 && session.maxDpbSlots == 5);
    assert(coded.width == 1280 && coded.height == 720 && !initializedDpb && h264Dpb.active == 0);
    assert(mock.lastParamsSps0Width == 1280 && mock.liveSessions == 1 && mock.liveParams == 1 && mock.liveImages == 1);

    /* Decode 720p IDR + P frame (packer skips in-band SPS/PPS unchanged). */
    dst.codedExtent = coded;
    for (int i = 0; i < 17; ++i) slots[i] = dst;
    assert(garnet_vt_pack_nal_sample('avc1', 4, test_mem_sample_reader, sampleBuf, pos,
                                     bsBuf, sizeof(bsBuf), offsets, 4, &packedBytes, &sliceCount) == VK_SUCCESS);
    assert(sliceCount == 1);
    assert(garnet_vt_record_h264(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)11, &bs, packedBytes,
                                 offsets, sliceCount, &dst, slots, &h264Dpb, &pending) == VK_SUCCESS);
    h264Dpb = pending;
    initializedDpb = true;
    pos = append_avcc_nal(sampleBuf, 0, sizeof(sampleBuf), pSlice, pLen);
    assert(garnet_vt_pack_nal_sample('avc1', 4, test_mem_sample_reader, sampleBuf, pos,
                                     bsBuf, sizeof(bsBuf), offsets, 4, &packedBytes, &sliceCount) == VK_SUCCESS);
    assert(garnet_vt_record_h264(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)11, &bs, packedBytes,
                                 offsets, sliceCount, &dst, slots, &h264Dpb, &pending) == VK_SUCCESS);
    h264Dpb = pending;
    assert(h264Dpb.active == 0x3u);

    /* 4. 720p -> 360p shrink via same-ID (sps_id=0, pps_id=0) in-band IDR sample. */
    pos = 0;
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), sps360, sps360Len);
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), ppsBase, ppsBaseLen);
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), idrSlice, idrLen);
    assert(garnet_vt_h264_inspect_inband_sample(&params, 4, test_mem_sample_reader, sampleBuf, pos, inband) == VK_SUCCESS);
    assert(inband->hasParamSets && inband->hasIdr && inband->changed && inband->activeSpsValid && inband->activeSpsId == 0);

    const VkVideoSessionKHR sess720 = session.handle;
    const VkVideoSessionParametersKHR params720 = session.parameters;
    const VkImage dpb720 = dpbImg.image;

    /* OOM on VkVideoSessionParametersKHR creation during shrink rolls back cleanly. */
    mock.failCreateParamsAt = mock.createParamsCalls + 1;
    assert(garnet_vt_h264_resize_session(&dev, &profile, &inband->params, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
                                         &params, &session, &dpbImg, &h264Dpb, &coded, &initializedDpb) ==
           VK_ERROR_OUT_OF_DEVICE_MEMORY);
    assert(session.handle == sess720 && session.parameters == params720 && dpbImg.image == dpb720);
    assert(coded.width == 1280 && coded.height == 720 && initializedDpb && mock.liveParams == 1);

    /* OOM on DPB creation during shrink frees the new VkVideoSessionParametersKHR and rolls back cleanly. */
    mock.failCreateParamsAt = 0;
    mock.failCreateImageAt = mock.createImageCalls + 1;
    assert(garnet_vt_h264_resize_session(&dev, &profile, &inband->params, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
                                         &params, &session, &dpbImg, &h264Dpb, &coded, &initializedDpb) ==
           VK_ERROR_OUT_OF_DEVICE_MEMORY);
    assert(session.handle == sess720 && session.parameters == params720 && dpbImg.image == dpb720);
    assert(coded.width == 1280 && coded.height == 720 && initializedDpb &&
           mock.liveSessions == 1 && mock.liveParams == 1 && mock.liveImages == 1);

    /* Shrink succeeds: reuses VkVideoSessionKHR (maxCodedExtent stays 1280x720), creates a NEW
     * VkVideoSessionParametersKHR (never vkUpdateVideoSessionParametersKHR), and rebuilds DPB to 640x368. */
    mock.failCreateImageAt = 0;
    assert(garnet_vt_h264_resize_session(&dev, &profile, &inband->params, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
                                         &params, &session, &dpbImg, &h264Dpb, &coded, &initializedDpb) == VK_SUCCESS);
    assert(session.handle == sess720);
    assert(session.parameters != params720 && mock.lastParamsSession == sess720 && mock.lastParamsSps0Width == 640);
    assert(dpbImg.image != dpb720 && coded.width == 640 && coded.height == 368 && !initializedDpb && h264Dpb.active == 0);
    assert(mock.liveSessions == 1 && mock.liveParams == 1 && mock.liveImages == 1);

    /* Decode 360p IDR + P after shrink. */
    dst.codedExtent = coded;
    for (int i = 0; i < 17; ++i) slots[i] = dst;
    assert(garnet_vt_pack_nal_sample('avc1', 4, test_mem_sample_reader, sampleBuf, pos,
                                     bsBuf, sizeof(bsBuf), offsets, 4, &packedBytes, &sliceCount) == VK_SUCCESS);
    assert(garnet_vt_record_h264(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)11, &bs, packedBytes,
                                 offsets, sliceCount, &dst, slots, &h264Dpb, &pending) == VK_SUCCESS);
    h264Dpb = pending;
    initializedDpb = true;
    pos = append_avcc_nal(sampleBuf, 0, sizeof(sampleBuf), pSlice, pLen);
    assert(garnet_vt_pack_nal_sample('avc1', 4, test_mem_sample_reader, sampleBuf, pos,
                                     bsBuf, sizeof(bsBuf), offsets, 4, &packedBytes, &sliceCount) == VK_SUCCESS);
    assert(garnet_vt_record_h264(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)11, &bs, packedBytes,
                                 offsets, sliceCount, &dst, slots, &h264Dpb, &pending) == VK_SUCCESS);
    h264Dpb = pending;
    assert(h264Dpb.active == 0x3u);

    /* 5. Same-size (360p -> 360p) same-ID SPS-only update (VUI fullRange + scaling) on IDR:
     *    reuses BOTH VkVideoSessionKHR AND DPB (preserving initializedDpb==true), rebuilds VkVideoSessionParametersKHR. */
    const VkVideoSessionParametersKHR params360Plain = session.parameters;
    const VkImage dpb360Shrink = dpbImg.image;
    pos = 0;
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), sps360Vui, sps360VuiLen);
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), idrSlice, idrLen);
    assert(garnet_vt_h264_inspect_inband_sample(&params, 4, test_mem_sample_reader, sampleBuf, pos, inband) == VK_SUCCESS);
    assert(inband->hasParamSets && inband->hasIdr && inband->changed && inband->params.ppsCount == 1);
    assert(garnet_vt_h264_resize_session(&dev, &profile, &inband->params, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
                                         &params, &session, &dpbImg, &h264Dpb, &coded, &initializedDpb) == VK_SUCCESS);
    assert(session.handle == sess720 && dpbImg.image == dpb360Shrink && initializedDpb == true);
    assert(session.parameters != params360Plain && session.fullRange == true && h264Dpb.active == 0);
    assert(params.sps.flags.seq_scaling_matrix_present_flag == 1 && params.sps.pScalingLists != NULL);

    /* 6. Same-size (360p -> 360p) same-ID PPS-only update (custom scaling lists) on IDR. */
    const VkVideoSessionParametersKHR params360Vui = session.parameters;
    pos = 0;
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), ppsScale, ppsScaleLen);
    pos = append_avcc_nal(sampleBuf, pos, sizeof(sampleBuf), idrSlice, idrLen);
    assert(garnet_vt_h264_inspect_inband_sample(&params, 4, test_mem_sample_reader, sampleBuf, pos, inband) == VK_SUCCESS);
    assert(inband->hasParamSets && inband->hasIdr && inband->changed && inband->params.spsCount == 1);
    assert(garnet_vt_h264_resize_session(&dev, &profile, &inband->params, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
                                         &params, &session, &dpbImg, &h264Dpb, &coded, &initializedDpb) == VK_SUCCESS);
    assert(session.handle == sess720 && dpbImg.image == dpb360Shrink && initializedDpb == true);
    assert(session.parameters != params360Vui && params.pps.flags.pic_scaling_matrix_present_flag == 1 &&
           params.pps.pScalingLists != NULL && params.pps.pScalingLists->ScalingList4x4[1][0] == 30);

    assert(garnet_vt_pack_nal_sample('avc1', 4, test_mem_sample_reader, sampleBuf, pos,
                                     bsBuf, sizeof(bsBuf), offsets, 4, &packedBytes, &sliceCount) == VK_SUCCESS);
    assert(garnet_vt_record_h264(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)11, &bs, packedBytes,
                                 offsets, sliceCount, &dst, slots, &h264Dpb, &pending) == VK_SUCCESS);

    free(inband);
    garnet_vt_destroy_dpb(&dev, &dpbImg);
    garnet_vt_destroy_session(&dev, &session);
    assert(mock.liveSessions == 0 && mock.liveParams == 0 && mock.liveImages == 0 &&
           mock.liveViews == 0 && mock.liveMemories == 0);
}

/* Decoders ignore NAL types they do not know: Dolby Vision RPU (62), SVC/MVC extensions, enhancement layers. */
static void test_unknown_nal_units_are_ignored(void) {
    uint8_t slice[256], sample[1024], out[1024];
    uint32_t offsets[8], slices = 0;
    size_t written = 0;
    const size_t hevcBytes = build_hevc_slice(slice, sizeof(slice), 19, 0, 2, 0, false, false, 0, 0, 0, 0, false, false, 0);
    static const uint8_t hevcTypes[] = {10, 22, 31, 41, 47, 48, 62, 63};
    for (size_t i = 0; i < sizeof(hevcTypes); ++i) {
        const uint8_t extra[8] = {(uint8_t)(hevcTypes[i] << 1), 1, 0x5a, 0x5a, 0x5a, 0x5a, 0x5a, 0x5a};
        size_t pos = append_avcc_nal(sample, 0, sizeof(sample), slice, hevcBytes);
        pos = append_avcc_nal(sample, pos, sizeof(sample), extra, sizeof(extra));
        assert(garnet_vt_pack_nal_sample('hvc1', 4, test_mem_sample_reader, sample, pos, out, sizeof(out), offsets, 8,
                                         &written, &slices) == VK_SUCCESS);
        assert(slices == 1 && written == hevcBytes + 4);
        pos = append_avcc_nal(sample, 0, sizeof(sample), extra, sizeof(extra));
        assert(!garnet_vt_nal_sample_mutates_dpb('hvc1', 4, test_mem_sample_reader, sample, pos));
        assert(garnet_vt_pack_nal_sample('hvc1', 4, test_mem_sample_reader, sample, pos, out, sizeof(out), offsets, 8,
                                         &written, &slices) != VK_SUCCESS);
    }
    const uint8_t layerOne[8] = {1u << 1, (1u << 3) | 1u, 0x5a, 0x5a, 0x5a, 0x5a, 0x5a, 0x5a};
    size_t pos = append_avcc_nal(sample, 0, sizeof(sample), slice, hevcBytes);
    pos = append_avcc_nal(sample, pos, sizeof(sample), layerOne, sizeof(layerOne));
    assert(garnet_vt_pack_nal_sample('hvc1', 4, test_mem_sample_reader, sample, pos, out, sizeof(out), offsets, 8,
                                     &written, &slices) == VK_SUCCESS);
    assert(slices == 1 && written == hevcBytes + 4);

    const size_t avcBytes = build_h264_slice_local(slice, sizeof(slice), 3, 5, 2, 0, 0, 0, 0);
    static const uint8_t avcTypes[] = {0, 14, 15, 19, 20, 24};
    for (size_t i = 0; i < sizeof(avcTypes); ++i) {
        const uint8_t extra[4] = {(uint8_t)(0x60u | avcTypes[i]), 1, 2, 3};
        pos = append_avcc_nal(sample, 0, sizeof(sample), extra, sizeof(extra));
        pos = append_avcc_nal(sample, pos, sizeof(sample), slice, avcBytes);
        assert(garnet_vt_pack_nal_sample('avc1', 4, test_mem_sample_reader, sample, pos, out, sizeof(out), offsets, 8,
                                         &written, &slices) == VK_SUCCESS);
        assert(slices == 1 && written == avcBytes + 4);
        struct garnet_vt_h264_parameters *current = calloc(1, sizeof(*current));
        struct garnet_vt_h264_inband_update *inband = calloc(1, sizeof(*inband));
        assert(current && inband);
        const VkResult inspected =
            garnet_vt_h264_inspect_inband_sample(current, 4, test_mem_sample_reader, sample, pos, inband);
        assert(inspected == VK_SUCCESS && !inband->hasParamSets && inband->hasIdr);
        free(inband);
        free(current);
    }
    const uint8_t partition[4] = {0x62u, 1, 2, 3};
    pos = append_avcc_nal(sample, 0, sizeof(sample), partition, sizeof(partition));
    assert(garnet_vt_pack_nal_sample('avc1', 4, test_mem_sample_reader, sample, pos, out, sizeof(out), offsets, 8,
                                     &written, &slices) != VK_SUCCESS);
}

/* AV1 decoders ignore reserved OBU types (0 and 9..14), in av1C and in temporal units. */
static void test_av1_reserved_obus_are_ignored(void) {
    static const uint8_t types[] = {0, 9, 10, 11, 12, 13, 14};
    uint8_t seqObu[64], seqPayload[64];
    size_t seqLen = 0;
    const size_t seqObuLen = build_av1_seq_obu(seqObu, sizeof(seqObu), 320, 180, seqPayload, &seqLen);
    struct garnet_vt_av1_parameters params, updated;
    assert(garnet_vt_av1_parse_sequence(&params, seqPayload, seqLen) == VK_SUCCESS);
    for (size_t i = 0; i < sizeof(types); ++i) {
        const uint8_t reserved[] = {(uint8_t)((types[i] << 3) | 0x02u), 2, 0x5a, 0x5a};

        uint8_t config[128] = {0x81, 0x08, 0x0c, 0x00};
        size_t n = 4;
        memcpy(config + n, reserved, sizeof(reserved));
        n += sizeof(reserved);
        memcpy(config + n, seqObu, seqObuLen);
        n += seqObuLen;
        struct garnet_vt_av1_parameters fromConfig;
        const VkResult configResult = garnet_vt_av1_config(&fromConfig, config, n);
        assert(configResult == VK_SUCCESS);

        uint8_t tu[256];
        size_t len = 0;
        memcpy(tu + len, reserved, sizeof(reserved));
        len += sizeof(reserved);
        len += build_av1_frame_obu(tu + len, sizeof(tu) - len, true, 0, false, 320, 180);
        memcpy(tu + len, reserved, sizeof(reserved));
        len += sizeof(reserved);

        const struct garnet_vt_av1_dpb dpb = {0};
        struct garnet_vt_av1_tu_result summary = {0};
        assert(garnet_vt_inspect_av1_tu(&params, tu, len, (VkExtent2D){320, 180}, &dpb, &summary) == VK_SUCCESS);
        assert(summary.frameCount == 1);
        struct garnet_vt_av1_native_plan plan;
        uint32_t planCount = 0;
        assert(garnet_vt_av1_plan_tu(&params, tu, len, (VkExtent2D){320, 180}, &dpb, &plan, 1, &planCount,
                                     &updated) == VK_SUCCESS);
        assert(planCount == 1);
    }
}

/* Whichever job fails, every accepted frame is delivered exactly once: encoded, or abandoned with an error. */
static void test_reorder_failure_delivers_every_frame_once(void) {
    static const uint32_t codecs[] = {'avc1', 'hvc1', 'av01'};
    for (size_t c = 0; c < 3; ++c) {
        for (uint32_t maxB = 1; maxB <= GARNET_VT_REORDER_MAX_B; ++maxB) {
            for (unsigned failAt = 0; failAt < 24; ++failAt) {
                struct garnet_vt_reorder_queue q;
                assert(garnet_vt_reorder_init(&q, codecs[c], maxB));
                unsigned delivered[13] = {0}, pushed = 0, jobIndex = 0;
                bool failed = false;
                for (unsigned step = 1; step <= 13 && !failed; ++step) {
                    struct garnet_vt_reorder_job jobs[GARNET_VT_REORDER_MAX_EMIT];
                    uint32_t jobCount = 0;
                    if (step <= 12) {
                        const struct garnet_vt_reorder_input input = {
                            .frame = (void *)(uintptr_t)step,
                            .pts = {step, 60}, .duration = {1, 60}, .forceKey = step == 8,
                        };
                        assert(garnet_vt_reorder_push(&q, &input, jobs, &jobCount));
                        pushed = step;
                    } else {
                        garnet_vt_reorder_flush(&q, jobs, &jobCount);
                    }
                    for (uint32_t i = 0; i < jobCount && !failed; ++i, ++jobIndex) {
                        if (jobIndex == failAt) {
                            void *frames[GARNET_VT_REORDER_MAX_ABANDON];
                            const uint32_t count = garnet_vt_reorder_abandon(&q, jobs, i, jobCount, frames);
                            for (uint32_t k = 0; k < count; ++k) ++delivered[(uintptr_t)frames[k]];
                            failed = true;
                        } else if (!jobs[i].av1HiddenAltref) {
                            ++delivered[(uintptr_t)jobs[i].input.frame];
                        }
                    }
                }
                for (unsigned frame = 1; frame <= pushed; ++frame) assert(delivered[frame] == 1);
            }
        }
    }
}

static struct garnet_vt_level_need level_need(uint32_t width, uint32_t height, uint32_t fps, uint32_t mbps,
                                              uint32_t dpbFrames) {
    return (struct garnet_vt_level_need){.width = width, .height = height, .fpsNumerator = fps, .fpsDenominator = 1,
                                         .bitrate = (uint64_t)mbps * 1000000u, .dpbFrames = dpbFrames};
}

static void test_encoder_auto_level_is_the_lowest_sufficient(void) {
    static const struct {
        uint32_t width, height, fps, mbps, dpb;
        StdVideoH264LevelIdc h264;
        StdVideoH265LevelIdc h265;
        StdVideoAV1Level av1;
    } cases[] = {
        {1280, 720, 30, 4, 2, STD_VIDEO_H264_LEVEL_IDC_3_1, STD_VIDEO_H265_LEVEL_IDC_3_1, STD_VIDEO_AV1_LEVEL_3_1},
        {1920, 1080, 30, 8, 2, STD_VIDEO_H264_LEVEL_IDC_4_0, STD_VIDEO_H265_LEVEL_IDC_4_0, STD_VIDEO_AV1_LEVEL_4_0},
        {1920, 1080, 60, 8, 2, STD_VIDEO_H264_LEVEL_IDC_4_2, STD_VIDEO_H265_LEVEL_IDC_4_1, STD_VIDEO_AV1_LEVEL_4_1},
        {3840, 2160, 30, 20, 2, STD_VIDEO_H264_LEVEL_IDC_5_1, STD_VIDEO_H265_LEVEL_IDC_5_0, STD_VIDEO_AV1_LEVEL_5_0},
        {3840, 2160, 60, 40, 2, STD_VIDEO_H264_LEVEL_IDC_5_2, STD_VIDEO_H265_LEVEL_IDC_5_1, STD_VIDEO_AV1_LEVEL_5_1},
        /* Bitrate raises the level. */
        {1920, 1080, 30, 30, 2, STD_VIDEO_H264_LEVEL_IDC_4_1, STD_VIDEO_H265_LEVEL_IDC_5_1, STD_VIDEO_AV1_LEVEL_5_0},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const struct garnet_vt_level_need need =
            level_need(cases[i].width, cases[i].height, cases[i].fps, cases[i].mbps, cases[i].dpb);
        assert(garnet_vt_h264_auto_level(&need, true, STD_VIDEO_H264_LEVEL_IDC_6_2) == cases[i].h264);
        assert(garnet_vt_h265_auto_level(&need, STD_VIDEO_H265_LEVEL_IDC_6_2) == cases[i].h265);
        assert(garnet_vt_av1_auto_level(&need, STD_VIDEO_AV1_LEVEL_7_3) == cases[i].av1);
    }
    /* The High profile allows a quarter more bitrate than Main and Baseline. */
    struct garnet_vt_level_need need = level_need(1920, 1080, 30, 22, 2);
    assert(garnet_vt_h264_auto_level(&need, true, STD_VIDEO_H264_LEVEL_IDC_6_2) == STD_VIDEO_H264_LEVEL_IDC_4_0);
    assert(garnet_vt_h264_auto_level(&need, false, STD_VIDEO_H264_LEVEL_IDC_6_2) == STD_VIDEO_H264_LEVEL_IDC_4_1);
    /* The decoded picture buffer raises the level. */
    need = level_need(1280, 720, 30, 4, 9);
    assert(garnet_vt_h264_auto_level(&need, true, STD_VIDEO_H264_LEVEL_IDC_6_2) == STD_VIDEO_H264_LEVEL_IDC_4_0);
    need = level_need(1920, 1080, 30, 8, 7);
    assert(garnet_vt_h265_auto_level(&need, STD_VIDEO_H265_LEVEL_IDC_6_2) == STD_VIDEO_H265_LEVEL_IDC_5_0);
    /* AV1 header rate counts the extra show_existing header of each reordered group. */
    need = level_need(640, 360, 120, 2, 2);
    assert(garnet_vt_av1_auto_level(&need, STD_VIDEO_AV1_LEVEL_7_3) == STD_VIDEO_AV1_LEVEL_3_1);
    need.bFrames = 2;
    assert(garnet_vt_av1_auto_level(&need, STD_VIDEO_AV1_LEVEL_7_3) == STD_VIDEO_AV1_LEVEL_4_0);
    /* Unknown frame rate, or more than the device can signal: the device maximum. */
    need = level_need(1280, 720, 0, 4, 2);
    assert(garnet_vt_h264_auto_level(&need, true, STD_VIDEO_H264_LEVEL_IDC_5_2) == STD_VIDEO_H264_LEVEL_IDC_5_2);
    assert(garnet_vt_h265_auto_level(&need, STD_VIDEO_H265_LEVEL_IDC_6_0) == STD_VIDEO_H265_LEVEL_IDC_6_0);
    assert(garnet_vt_av1_auto_level(&need, STD_VIDEO_AV1_LEVEL_6_0) == STD_VIDEO_AV1_LEVEL_6_0);
    need = level_need(3840, 2160, 60, 40, 2);
    assert(garnet_vt_h264_auto_level(&need, true, STD_VIDEO_H264_LEVEL_IDC_4_1) == STD_VIDEO_H264_LEVEL_IDC_4_1);
    assert(garnet_vt_h265_auto_level(&need, STD_VIDEO_H265_LEVEL_IDC_4_1) == STD_VIDEO_H265_LEVEL_IDC_4_1);
    assert(garnet_vt_av1_auto_level(&need, STD_VIDEO_AV1_LEVEL_4_1) == STD_VIDEO_AV1_LEVEL_4_1);
}

int main(void) {
    test_h264_vui_hrd_and_scaling();
    puts("PASS 1/12 H.264 VUI HRD and custom scaling matrices");
    test_h264_multi_sps_pps();
    puts("PASS 2/12 H.264 multi-SPS/PPS and slice selection");
    test_hevc_hrd_and_scaling();
    puts("PASS 3/12 HEVC VPS/VUI HRD and custom scaling lists");
    test_hevc_ltr_and_multi_param_sets();
    puts("PASS 4/12 HEVC LTR and multi-VPS/SPS/PPS");
    test_vp9_dynamic_resize();
    puts("PASS 5/12 VP9 dynamic resolution change and atomic session resize");
    test_av1_dynamic_resize();
    test_av1_8k_sequence_geometry();
    test_av1_resize_requires_keyframe();
    puts("PASS 6/12 AV1 dynamic resolution change, RPR, and atomic session resize");
    test_encoder_profile_level_and_helpers();
    test_encoder_vui_entropy_and_dynamic_rate();
    puts("PASS 7/12 Encoder ProfileLevel, GOP, Quality, dynamic rate control, VUI/color, 420f/xf20, staging");
    test_encoder_min_extent_rgba_and_bframe_reorder();
    puts("PASS 8/12 Encoder minCodedExtent crop, RGBA pitch, H.264/HEVC/AV1 B-frame & pyramid reorder");
    test_vcn5_jpeg_parser_planner_and_fuzz();
    puts("PASS 9/12 VCN 5.0 JPEG baseline parser, chroma layouts, Annex K DHT, IB planner, and fuzz sweep");
    test_native_dpb_planners_multi_idr_and_show_existing();
    puts("PASS 10/12 Native DPB planners: multi-IDR reset, AV1 hidden/show_existing_frame/resize, H.264 stale-slot pruning");
    test_inband_param_sets_and_h264_mmco_dpb();
    test_h264_long_term_marking_and_frame_num_gaps();
    puts("PASS 11/12 In-band H.264/HEVC parameter set skipping and H.264 adaptive MMCO vs sliding-window DPB");
    test_presubmit_failure_dpb_mutation_matrix();
    puts("PASS 12/13 Pre-submit failure DPB mutation matrix and reset invariants across H.264/HEVC/VP9/AV1");
    test_av1_switch_grain_and_lossless_filter_deltas();
    test_hevc_rasl_sample();
    test_screen_sharing_444_av1_grain_and_hevc_resize();
    puts("PASS 13/14 Screen Sharing pixel-rate, 4:4:4 probe, AV1 film grain meta, HEVC BLA+LTR & mid-stream resize");
    test_h264_idr_resize_and_inband_sps_pps();
    puts("PASS 14/14 H.264 IDR 360p->720p->360p resize, same-ID in-band SPS/PPS updates, and OOM rollback");
    test_unknown_nal_units_are_ignored();
    puts("PASS 15/15 Reserved, unspecified and enhancement-layer NAL units are ignored");
    test_av1_reserved_obus_are_ignored();
    puts("PASS 16/16 Reserved AV1 OBU types are ignored");
    test_reorder_failure_delivers_every_frame_once();
    puts("PASS 17/17 A failed reorder job delivers every accepted frame exactly once");
    test_encoder_auto_level_is_the_lowest_sufficient();
    puts("PASS 18/18 Automatic encoder level is the lowest that holds the stream");
    puts("ALL 18/18 GARNET-VT CODEC, ENCODER, DPB & JPEG SUITES PASSED");
    return 0;
}
