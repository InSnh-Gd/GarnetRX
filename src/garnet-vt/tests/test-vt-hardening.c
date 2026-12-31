#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "garnet_vt_rbsp_writer.h"
#include "garnet_vt_av1.h"
#include "garnet_vt_av1_decode.h"
#include "garnet_vt_decoder_policy.h"
#include "garnet_vt_device.h"
#include "garnet_vt_engine.h"
#include "garnet_vt_gate.h"
#include "garnet_vt_h264.h"
#include "garnet_vt_h265.h"
#include "garnet_vt_images.h"
#include "garnet_vt_import.h"
#include "garnet_vt_nal.h"
#include "garnet_vt_pipeline.h"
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

/* ---------- Mock Vulkan Environment with Concurrency & Timeline Tracking ---------- */

static struct {
    _Atomic uint64_t nextHandle;
    _Atomic unsigned createdInstances;
    _Atomic unsigned destroyedInstances;
    _Atomic unsigned createdDevices;
    _Atomic unsigned destroyedDevices;
    _Atomic unsigned liveSessions;
    _Atomic unsigned liveParams;
    _Atomic unsigned liveImages;
    _Atomic unsigned liveViews;
    _Atomic unsigned liveBuffers;
    _Atomic unsigned liveMemories;
    _Atomic unsigned liveCmdPools;
    _Atomic unsigned liveSemaphores;
    _Atomic unsigned liveQueryPools;

    _Atomic int videoQueueActive;
    _Atomic int transferQueueActive;
    _Atomic unsigned videoSubmitCount;
    _Atomic unsigned transferSubmitCount;
    _Atomic unsigned waitIdleCount;
    _Atomic bool raceDetected;

    _Atomic uint64_t completedTimeline;
    _Atomic bool manualTimeline;
    _Atomic VkResult forcedSubmitResult;
    _Atomic VkResult forcedWaitResult;
    _Atomic unsigned waitPollCount;
    _Atomic unsigned timeoutPollsRemaining;
    _Atomic bool offer12BitFormat;
    _Atomic unsigned encodeSubmitCount;
    _Atomic unsigned decodeSubmitCount;
    _Atomic uintptr_t completedSingleSem;
    _Atomic uint64_t completedSingleVal;
    _Atomic uintptr_t lastSignaledSem;

    uint8_t encodePayload[64];
    size_t encodePayloadLen;
    uint32_t lastEncodeRefCount;
    uint32_t lastDecodeRefCount;
} m;

static void mock_init(void) {
    memset(&m, 0, sizeof(m));
    atomic_store(&m.nextHandle, 1000);
    atomic_store(&m.forcedSubmitResult, VK_SUCCESS);
    atomic_store(&m.forcedWaitResult, VK_SUCCESS);
    atomic_store(&m.offer12BitFormat, true);
    static const uint8_t sampleAnnexB[] = {0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21, 0x43, 0x65};
    memcpy(m.encodePayload, sampleAnnexB, sizeof(sampleAnnexB));
    m.encodePayloadLen = sizeof(sampleAnnexB);
}

static uint64_t next_id(void) {
    return atomic_fetch_add(&m.nextHandle, 1) + 1;
}

static VKAPI_ATTR VkResult VKAPI_CALL mk_create_instance(const VkInstanceCreateInfo *info,
                                                        const VkAllocationCallbacks *alloc,
                                                        VkInstance *out) {
    (void)info; (void)alloc;
    atomic_fetch_add(&m.createdInstances, 1);
    *out = (VkInstance)(uintptr_t)next_id();
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mk_destroy_instance(VkInstance inst, const VkAllocationCallbacks *alloc) {
    (void)alloc;
    if (inst) atomic_fetch_add(&m.destroyedInstances, 1);
}

static VKAPI_ATTR VkResult VKAPI_CALL mk_enum_physical(VkInstance inst, uint32_t *count, VkPhysicalDevice *out) {
    (void)inst;
    if (!out) { *count = 1; return VK_SUCCESS; }
    *count = 1;
    out[0] = (VkPhysicalDevice)(uintptr_t)0x1111;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mk_enum_dev_exts(VkPhysicalDevice pd, const char *layer,
                                                      uint32_t *count, VkExtensionProperties *props) {
    (void)pd; (void)layer;
    static const char *const exts[] = {
        VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
        VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME,
        VK_VALVE_VIDEO_ENCODE_RGB_CONVERSION_EXTENSION_NAME,
    };
    const uint32_t n = (uint32_t)(sizeof(exts) / sizeof(exts[0]));
    if (!props) { *count = n; return VK_SUCCESS; }
    for (uint32_t i = 0; i < *count && i < n; ++i) {
        memset(&props[i], 0, sizeof(props[i]));
        strncpy(props[i].extensionName, exts[i], VK_MAX_EXTENSION_NAME_SIZE - 1);
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mk_queue_families(VkPhysicalDevice pd, uint32_t *count,
                                                    VkQueueFamilyProperties *props) {
    (void)pd;
    static const VkQueueFamilyProperties fams[] = {
        { .queueFlags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT, .queueCount = 1 },
        { .queueFlags = VK_QUEUE_VIDEO_DECODE_BIT_KHR, .queueCount = 1 },
        { .queueFlags = VK_QUEUE_VIDEO_ENCODE_BIT_KHR, .queueCount = 1 },
        { .queueFlags = VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT, .queueCount = 1 },
    };
    const uint32_t n = (uint32_t)(sizeof(fams) / sizeof(fams[0]));
    if (!props) { *count = n; return; }
    for (uint32_t i = 0; i < *count && i < n; ++i) props[i] = fams[i];
}

static VKAPI_ATTR void VKAPI_CALL mk_get_features2(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2 *features) {
    (void)pd;
    for (VkBaseOutStructure *n = features->pNext; n; n = n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
            VkPhysicalDeviceVulkan12Features *f = (VkPhysicalDeviceVulkan12Features *)n;
            f->timelineSemaphore = VK_TRUE;
            f->hostQueryReset = VK_TRUE;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES) {
            ((VkPhysicalDeviceVulkan13Features *)n)->synchronization2 = VK_TRUE;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_DECODE_VP9_FEATURES_KHR) {
            ((VkPhysicalDeviceVideoDecodeVP9FeaturesKHR *)n)->videoDecodeVP9 = VK_TRUE;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_ENCODE_AV1_FEATURES_KHR) {
            ((VkPhysicalDeviceVideoEncodeAV1FeaturesKHR *)n)->videoEncodeAV1 = VK_TRUE;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_ENCODE_RGB_CONVERSION_FEATURES_VALVE) {
            ((VkPhysicalDeviceVideoEncodeRgbConversionFeaturesVALVE *)n)->videoEncodeRgbConversion = VK_TRUE;
        }
    }
}

static VKAPI_ATTR void VKAPI_CALL mk_get_props2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *props) {
    (void)pd;
    for (VkBaseOutStructure *n = props->pNext; n; n = n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT) {
            ((VkPhysicalDeviceExternalMemoryHostPropertiesEXT *)n)->minImportedHostPointerAlignment = 4096;
        }
    }
}

static VKAPI_ATTR void VKAPI_CALL mk_get_mem_props(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties *props) {
    (void)pd;
    *props = (VkPhysicalDeviceMemoryProperties){
        .memoryTypeCount = 1,
        .memoryTypes = {{
            .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        }},
    };
}

static VKAPI_ATTR VkResult VKAPI_CALL mk_get_video_caps(VkPhysicalDevice pd, const VkVideoProfileInfoKHR *profile,
                                                        VkVideoCapabilitiesKHR *caps) {
    (void)pd;
    assert(profile != NULL && caps != NULL);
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
        } else if (n->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR) {
            VkVideoEncodeH264CapabilitiesKHR *h = (VkVideoEncodeH264CapabilitiesKHR *)n;
            h->maxLevelIdc = STD_VIDEO_H264_LEVEL_IDC_5_2;
            h->maxSliceCount = 1;
            h->maxPPictureL0ReferenceCount = 1;
            h->minQp = 0;
            h->maxQp = 51;
        } else if (n->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR) {
            VkVideoEncodeH265CapabilitiesKHR *h = (VkVideoEncodeH265CapabilitiesKHR *)n;
            h->maxLevelIdc = STD_VIDEO_H265_LEVEL_IDC_5_2;
            h->maxSliceSegmentCount = 1;
            h->maxPPictureL0ReferenceCount = 1;
            h->minQp = 0;
            h->maxQp = 51;
        }
    }
    assert(sawDir && sawCodec);
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mk_get_video_formats(VkPhysicalDevice pd,
                                                           const VkPhysicalDeviceVideoFormatInfoKHR *info,
                                                           uint32_t *count, VkVideoFormatPropertiesKHR *props) {
    (void)pd; (void)info;
    VkFormat fmts[4];
    uint32_t n = 0;
    fmts[n++] = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    fmts[n++] = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
    if (atomic_load(&m.offer12BitFormat))
        fmts[n++] = VK_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16;
    if (!props) { *count = n; return VK_SUCCESS; }
    for (uint32_t i = 0; i < *count && i < n; ++i) props[i].format = fmts[i];
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mk_create_device(VkPhysicalDevice pd, const VkDeviceCreateInfo *info,
                                                       const VkAllocationCallbacks *alloc, VkDevice *out) {
    (void)pd; (void)info; (void)alloc;
    atomic_fetch_add(&m.createdDevices, 1);
    *out = (VkDevice)(uintptr_t)next_id();
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mk_destroy_device(VkDevice dev, const VkAllocationCallbacks *alloc) {
    (void)alloc;
    if (dev) atomic_fetch_add(&m.destroyedDevices, 1);
}

static VKAPI_ATTR void VKAPI_CALL mk_get_queue(VkDevice dev, uint32_t family, uint32_t idx, VkQueue *out) {
    (void)dev; (void)idx;
    /* Encode family (1=decode, 2=encode, 3=transfer) in low bits of unique queue handle. */
    *out = (VkQueue)(uintptr_t)((next_id() << 4) | (family & 0xFu));
}

static VKAPI_ATTR VkResult VKAPI_CALL mk_queue_submit(VkQueue queue, uint32_t count,
                                                      const VkSubmitInfo *submits, VkFence fence) {
    (void)fence;
    const uint32_t fam = (uint32_t)((uintptr_t)queue & 0xFu);
    const bool isTransfer = (fam == 3u || fam == 0u);
    _Atomic int *guard = isTransfer ? &m.transferQueueActive : &m.videoQueueActive;
    if (atomic_fetch_add(guard, 1) != 0) atomic_store(&m.raceDetected, true);
    /* Short hold to expose unlocked concurrent submissions deterministically. */
    for (volatile int spin = 0; spin < 200; ++spin) {}
    if (isTransfer) atomic_fetch_add(&m.transferSubmitCount, 1);
    else atomic_fetch_add(&m.videoSubmitCount, 1);
    const VkResult forced = atomic_load(&m.forcedSubmitResult);
    if (forced == VK_SUCCESS) {
        for (uint32_t i = 0; i < count; ++i) {
            if (submits[i].signalSemaphoreCount > 0 && submits[i].pSignalSemaphores)
                atomic_store(&m.lastSignaledSem, (uintptr_t)submits[i].pSignalSemaphores[0]);
            if (atomic_load(&m.manualTimeline)) continue;
            for (const VkBaseInStructure *n = submits[i].pNext; n; n = n->pNext) {
                if (n->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) {
                    const VkTimelineSemaphoreSubmitInfo *tl = (const void *)n;
                    for (uint32_t s = 0; s < tl->signalSemaphoreValueCount; ++s) {
                        uint64_t cur = atomic_load(&m.completedTimeline);
                        while (tl->pSignalSemaphoreValues[s] > cur &&
                               !atomic_compare_exchange_weak(&m.completedTimeline, &cur,
                                                             tl->pSignalSemaphoreValues[s])) {}
                    }
                }
            }
        }
    }
    atomic_fetch_sub(guard, 1);
    return forced;
}

static VKAPI_ATTR VkResult VKAPI_CALL mk_queue_wait_idle(VkQueue queue) {
    const uint32_t fam = (uint32_t)((uintptr_t)queue & 0xFu);
    const bool isTransfer = (fam == 3u || fam == 0u);
    _Atomic int *guard = isTransfer ? &m.transferQueueActive : &m.videoQueueActive;
    if (atomic_fetch_add(guard, 1) != 0) atomic_store(&m.raceDetected, true);
    for (volatile int spin = 0; spin < 200; ++spin) {}
    atomic_fetch_add(&m.waitIdleCount, 1);
    atomic_fetch_sub(guard, 1);
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mk_create_cmd_pool(VkDevice d, const VkCommandPoolCreateInfo *i,
                                                         const VkAllocationCallbacks *a, VkCommandPool *o) {
    (void)d; (void)i; (void)a;
    *o = (VkCommandPool)(uintptr_t)next_id();
    atomic_fetch_add(&m.liveCmdPools, 1);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mk_destroy_cmd_pool(VkDevice d, VkCommandPool p, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    if (p) { assert(atomic_load(&m.liveCmdPools) > 0); atomic_fetch_sub(&m.liveCmdPools, 1); }
}
static VKAPI_ATTR VkResult VKAPI_CALL mk_reset_cmd_pool(VkDevice d, VkCommandPool p, VkCommandPoolResetFlags f) {
    (void)d; (void)p; (void)f; return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL mk_alloc_cmds(VkDevice d, const VkCommandBufferAllocateInfo *i,
                                                    VkCommandBuffer *o) {
    (void)d;
    for (uint32_t k = 0; k < i->commandBufferCount; ++k) o[k] = (VkCommandBuffer)(uintptr_t)next_id();
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL mk_begin_cmd(VkCommandBuffer c, const VkCommandBufferBeginInfo *i) {
    (void)c; (void)i; return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL mk_end_cmd(VkCommandBuffer c) { (void)c; return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL mk_create_sem(VkDevice d, const VkSemaphoreCreateInfo *i,
                                                    const VkAllocationCallbacks *a, VkSemaphore *o) {
    (void)d; (void)i; (void)a;
    *o = (VkSemaphore)(uintptr_t)next_id();
    atomic_fetch_add(&m.liveSemaphores, 1);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mk_destroy_sem(VkDevice d, VkSemaphore s, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    if (s) { assert(atomic_load(&m.liveSemaphores) > 0); atomic_fetch_sub(&m.liveSemaphores, 1); }
}
static VKAPI_ATTR VkResult VKAPI_CALL mk_wait_sems(VkDevice d, const VkSemaphoreWaitInfo *info, uint64_t timeout) {
    (void)d; (void)timeout;
    atomic_fetch_add(&m.waitPollCount, 1);
    const VkResult forced = atomic_load(&m.forcedWaitResult);
    if (forced != VK_SUCCESS) return forced;
    unsigned rem = atomic_load(&m.timeoutPollsRemaining);
    while (rem > 0) {
        if (atomic_compare_exchange_weak(&m.timeoutPollsRemaining, &rem, rem - 1))
            return VK_TIMEOUT;
    }
    if (atomic_load(&m.manualTimeline)) {
        const uint64_t cur = atomic_load(&m.completedTimeline);
        const uintptr_t singleSem = atomic_load(&m.completedSingleSem);
        const uint64_t singleVal = atomic_load(&m.completedSingleVal);
        for (uint32_t i = 0; i < info->semaphoreCount; ++i) {
            const uint64_t doneVal = ((uintptr_t)info->pSemaphores[i] == singleSem && singleVal > cur) ? singleVal : cur;
            if (doneVal < info->pValues[i]) return VK_TIMEOUT;
        }
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mk_create_buf(VkDevice d, const VkBufferCreateInfo *i,
                                                    const VkAllocationCallbacks *a, VkBuffer *o) {
    (void)d; (void)a;
    uint64_t *meta = calloc(3, sizeof(uint64_t)); /* size, memory, offset */
    assert(meta != NULL);
    *meta = i->size;
    *o = (VkBuffer)(uintptr_t)meta;
    atomic_fetch_add(&m.liveBuffers, 1);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mk_destroy_buf(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    if (b) {
        assert(atomic_load(&m.liveBuffers) > 0);
        atomic_fetch_sub(&m.liveBuffers, 1);
        free((void *)(uintptr_t)b);
    }
}
static VKAPI_ATTR void VKAPI_CALL mk_buf_mem_reqs2(VkDevice d, const VkBufferMemoryRequirementsInfo2 *q,
                                                   VkMemoryRequirements2 *o) {
    (void)d;
    const uint64_t sz = *(const uint64_t *)(uintptr_t)q->buffer;
    o->memoryRequirements = (VkMemoryRequirements){ .size = sz, .alignment = 4096, .memoryTypeBits = 1 };
}
static VKAPI_ATTR VkResult VKAPI_CALL mk_bind_buf(VkDevice d, VkBuffer b, VkDeviceMemory mem, VkDeviceSize off) {
    (void)d;
    uint64_t *meta = (uint64_t *)(uintptr_t)b;
    meta[1] = (uint64_t)(uintptr_t)mem;
    meta[2] = off;
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL mk_host_ptr_props(VkDevice d, VkExternalMemoryHandleTypeFlagBits h,
                                                        const void *ptr, VkMemoryHostPointerPropertiesEXT *o) {
    (void)d; (void)h; (void)ptr;
    o->memoryTypeBits = 1;
    return VK_SUCCESS;
}

struct mock_mem {
    void *buf;
    bool external;
    size_t bytes;
};

static VKAPI_ATTR VkResult VKAPI_CALL mk_alloc_mem(VkDevice d, const VkMemoryAllocateInfo *info,
                                                   const VkAllocationCallbacks *a, VkDeviceMemory *o) {
    (void)d; (void)a;
    struct mock_mem *mm = calloc(1, sizeof(*mm));
    assert(mm != NULL);
    mm->bytes = (size_t)info->allocationSize;
    for (const VkBaseInStructure *n = info->pNext; n; n = n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT) {
            mm->buf = ((const VkImportMemoryHostPointerInfoEXT *)n)->pHostPointer;
            mm->external = true;
        }
    }
    if (!mm->external && mm->bytes > 0) {
        mm->buf = calloc(1, mm->bytes);
        assert(mm->buf != NULL);
    }
    *o = (VkDeviceMemory)(uintptr_t)mm;
    atomic_fetch_add(&m.liveMemories, 1);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mk_free_mem(VkDevice d, VkDeviceMemory mem, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    if (mem) {
        assert(atomic_load(&m.liveMemories) > 0);
        atomic_fetch_sub(&m.liveMemories, 1);
        struct mock_mem *mm = (struct mock_mem *)(uintptr_t)mem;
        if (!mm->external) free(mm->buf);
        free(mm);
    }
}
static VKAPI_ATTR VkResult VKAPI_CALL mk_map_mem(VkDevice d, VkDeviceMemory mem, VkDeviceSize off,
                                                 VkDeviceSize sz, VkMemoryMapFlags f, void **out) {
    (void)d; (void)sz; (void)f;
    struct mock_mem *mm = (struct mock_mem *)(uintptr_t)mem;
    *out = (uint8_t *)mm->buf + off;
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mk_unmap_mem(VkDevice d, VkDeviceMemory mem) { (void)d; (void)mem; }

static VKAPI_ATTR VkResult VKAPI_CALL mk_create_img(VkDevice d, const VkImageCreateInfo *i,
                                                    const VkAllocationCallbacks *a, VkImage *o) {
    (void)d; (void)i; (void)a;
    *o = (VkImage)(uintptr_t)next_id();
    atomic_fetch_add(&m.liveImages, 1);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mk_destroy_img(VkDevice d, VkImage img, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    if (img) { assert(atomic_load(&m.liveImages) > 0); atomic_fetch_sub(&m.liveImages, 1); }
}
static VKAPI_ATTR void VKAPI_CALL mk_img_mem_reqs2(VkDevice d, const VkImageMemoryRequirementsInfo2 *q,
                                                   VkMemoryRequirements2 *o) {
    (void)d; (void)q;
    o->memoryRequirements = (VkMemoryRequirements){ .size = 4096, .alignment = 4096, .memoryTypeBits = 1 };
}
static VKAPI_ATTR VkResult VKAPI_CALL mk_bind_img(VkDevice d, VkImage img, VkDeviceMemory mem, VkDeviceSize off) {
    (void)d; (void)img; (void)mem; (void)off; return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL mk_create_view(VkDevice d, const VkImageViewCreateInfo *i,
                                                     const VkAllocationCallbacks *a, VkImageView *o) {
    (void)d; (void)i; (void)a;
    *o = (VkImageView)(uintptr_t)next_id();
    atomic_fetch_add(&m.liveViews, 1);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mk_destroy_view(VkDevice d, VkImageView v, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    if (v) { assert(atomic_load(&m.liveViews) > 0); atomic_fetch_sub(&m.liveViews, 1); }
}
static VKAPI_ATTR VkResult VKAPI_CALL mk_create_session(VkDevice d, const VkVideoSessionCreateInfoKHR *i,
                                                        const VkAllocationCallbacks *a, VkVideoSessionKHR *o) {
    (void)d; (void)i; (void)a;
    *o = (VkVideoSessionKHR)(uintptr_t)next_id();
    atomic_fetch_add(&m.liveSessions, 1);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mk_destroy_session(VkDevice d, VkVideoSessionKHR s, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    if (s) { assert(atomic_load(&m.liveSessions) > 0); atomic_fetch_sub(&m.liveSessions, 1); }
}
static VKAPI_ATTR VkResult VKAPI_CALL mk_session_reqs(VkDevice d, VkVideoSessionKHR s, uint32_t *c,
                                                      VkVideoSessionMemoryRequirementsKHR *r) {
    (void)d; (void)s;
    if (!r) { *c = 1; return VK_SUCCESS; }
    r[0].memoryBindIndex = 0;
    r[0].memoryRequirements.size = 4096;
    r[0].memoryRequirements.memoryTypeBits = 1;
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL mk_bind_session(VkDevice d, VkVideoSessionKHR s, uint32_t c,
                                                      const VkBindVideoSessionMemoryInfoKHR *i) {
    (void)d; (void)s; (void)c; (void)i; return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL mk_create_params(VkDevice d, const VkVideoSessionParametersCreateInfoKHR *i,
                                                       const VkAllocationCallbacks *a,
                                                       VkVideoSessionParametersKHR *o) {
    (void)d; (void)i; (void)a;
    *o = (VkVideoSessionParametersKHR)(uintptr_t)next_id();
    atomic_fetch_add(&m.liveParams, 1);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mk_destroy_params(VkDevice d, VkVideoSessionParametersKHR p,
                                                    const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    if (p) { assert(atomic_load(&m.liveParams) > 0); atomic_fetch_sub(&m.liveParams, 1); }
}
static VKAPI_ATTR VkResult VKAPI_CALL mk_create_qpool(VkDevice d, const VkQueryPoolCreateInfo *i,
                                                      const VkAllocationCallbacks *a, VkQueryPool *o) {
    (void)d; (void)i; (void)a;
    *o = (VkQueryPool)(uintptr_t)next_id();
    atomic_fetch_add(&m.liveQueryPools, 1);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mk_destroy_qpool(VkDevice d, VkQueryPool q, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    if (q) { assert(atomic_load(&m.liveQueryPools) > 0); atomic_fetch_sub(&m.liveQueryPools, 1); }
}
static VKAPI_ATTR void VKAPI_CALL mk_reset_qpool(VkDevice d, VkQueryPool q, uint32_t f, uint32_t c) {
    (void)d; (void)q; (void)f; (void)c;
}
static const uint8_t mk_parameter_sets[] = { 0, 0, 0, 1, 0x67, 0x64, 0x00, 0x1f, 0, 0, 0, 1, 0x68, 0xee, 0x3c };
static VKAPI_ATTR VkResult VKAPI_CALL mk_get_encoded_params(VkDevice d,
                                                            const VkVideoEncodeSessionParametersGetInfoKHR *info,
                                                            VkVideoEncodeSessionParametersFeedbackInfoKHR *feedback,
                                                            size_t *bytes, void *data) {
    (void)d; (void)feedback;
    const VkVideoEncodeH264SessionParametersGetInfoKHR *h264 = info->pNext;
    assert(h264->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_GET_INFO_KHR);
    assert(h264->writeStdSPS && h264->writeStdPPS);
    if (data) memcpy(data, mk_parameter_sets, sizeof(mk_parameter_sets));
    *bytes = sizeof(mk_parameter_sets);
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mk_get_qpool(VkDevice d, VkQueryPool q, uint32_t first, uint32_t count,
                                                   size_t dataSize, void *data, VkDeviceSize stride,
                                                   VkQueryResultFlags flags) {
    (void)d; (void)q; (void)first; (void)count; (void)stride; (void)flags;
    assert(dataSize >= 3 * sizeof(uint32_t));
    uint32_t *v = (uint32_t *)data;
    v[0] = 0;
    v[1] = (uint32_t)m.encodePayloadLen;
    v[2] = VK_QUERY_RESULT_STATUS_COMPLETE_KHR;
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mk_barrier2(VkCommandBuffer c, const VkDependencyInfo *d) { (void)c; (void)d; }
static VKAPI_ATTR void VKAPI_CALL mk_copy_img_to_buf(VkCommandBuffer c, VkImage img, VkImageLayout l,
                                                     VkBuffer b, uint32_t n, const VkBufferImageCopy *r) {
    (void)c; (void)img; (void)l; (void)b; (void)n; (void)r;
}
static VKAPI_ATTR void VKAPI_CALL mk_copy_buf_to_img(VkCommandBuffer c, VkBuffer b, VkImage img, VkImageLayout l,
                                                     uint32_t n, const VkBufferImageCopy *r) {
    (void)c; (void)b; (void)img; (void)l; (void)n; (void)r;
}
static VKAPI_ATTR void VKAPI_CALL mk_begin_coding(VkCommandBuffer c, const VkVideoBeginCodingInfoKHR *i) {
    (void)c; (void)i;
}
static VKAPI_ATTR void VKAPI_CALL mk_control_coding(VkCommandBuffer c, const VkVideoCodingControlInfoKHR *i) {
    (void)c; (void)i;
}
static VKAPI_ATTR void VKAPI_CALL mk_decode_video(VkCommandBuffer c, const VkVideoDecodeInfoKHR *i) {
    (void)c;
    atomic_fetch_add(&m.decodeSubmitCount, 1);
    m.lastDecodeRefCount = i->referenceSlotCount;
}
static VKAPI_ATTR void VKAPI_CALL mk_encode_video(VkCommandBuffer c, const VkVideoEncodeInfoKHR *i) {
    (void)c;
    atomic_fetch_add(&m.encodeSubmitCount, 1);
    /* An IDR picture references nothing; a P picture references one slot. */
    m.lastEncodeRefCount = i->referenceSlotCount;
    const uint64_t *meta = (const uint64_t *)(uintptr_t)i->dstBuffer;
    const struct mock_mem *mm = (const struct mock_mem *)(uintptr_t)meta[1];
    assert(mm && meta[2] + i->dstBufferOffset + m.encodePayloadLen <= mm->bytes);
    memcpy((uint8_t *)mm->buf + meta[2] + i->dstBufferOffset, m.encodePayload, m.encodePayloadLen);
}
static VKAPI_ATTR void VKAPI_CALL mk_begin_query(VkCommandBuffer c, VkQueryPool q, uint32_t idx, VkQueryControlFlags f) {
    (void)c; (void)q; (void)idx; (void)f;
}
static VKAPI_ATTR void VKAPI_CALL mk_end_query(VkCommandBuffer c, VkQueryPool q, uint32_t idx) {
    (void)c; (void)q; (void)idx;
}
static VKAPI_ATTR void VKAPI_CALL mk_end_coding(VkCommandBuffer c, const VkVideoEndCodingInfoKHR *i) {
    (void)c; (void)i;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mk_dev_proc(VkDevice dev, const char *name) {
    (void)dev;
    if (!strcmp(name, "vkGetDeviceQueue")) return (PFN_vkVoidFunction)mk_get_queue;
    if (!strcmp(name, "vkQueueSubmit")) return (PFN_vkVoidFunction)mk_queue_submit;
    if (!strcmp(name, "vkQueueWaitIdle")) return (PFN_vkVoidFunction)mk_queue_wait_idle;
    if (!strcmp(name, "vkCreateCommandPool")) return (PFN_vkVoidFunction)mk_create_cmd_pool;
    if (!strcmp(name, "vkDestroyCommandPool")) return (PFN_vkVoidFunction)mk_destroy_cmd_pool;
    if (!strcmp(name, "vkResetCommandPool")) return (PFN_vkVoidFunction)mk_reset_cmd_pool;
    if (!strcmp(name, "vkAllocateCommandBuffers")) return (PFN_vkVoidFunction)mk_alloc_cmds;
    if (!strcmp(name, "vkBeginCommandBuffer")) return (PFN_vkVoidFunction)mk_begin_cmd;
    if (!strcmp(name, "vkEndCommandBuffer")) return (PFN_vkVoidFunction)mk_end_cmd;
    if (!strcmp(name, "vkCreateSemaphore")) return (PFN_vkVoidFunction)mk_create_sem;
    if (!strcmp(name, "vkDestroySemaphore")) return (PFN_vkVoidFunction)mk_destroy_sem;
    if (!strcmp(name, "vkWaitSemaphores")) return (PFN_vkVoidFunction)mk_wait_sems;
    if (!strcmp(name, "vkCreateBuffer")) return (PFN_vkVoidFunction)mk_create_buf;
    if (!strcmp(name, "vkDestroyBuffer")) return (PFN_vkVoidFunction)mk_destroy_buf;
    if (!strcmp(name, "vkGetBufferMemoryRequirements2")) return (PFN_vkVoidFunction)mk_buf_mem_reqs2;
    if (!strcmp(name, "vkBindBufferMemory")) return (PFN_vkVoidFunction)mk_bind_buf;
    if (!strcmp(name, "vkGetMemoryHostPointerPropertiesEXT")) return (PFN_vkVoidFunction)mk_host_ptr_props;
    if (!strcmp(name, "vkAllocateMemory")) return (PFN_vkVoidFunction)mk_alloc_mem;
    if (!strcmp(name, "vkFreeMemory")) return (PFN_vkVoidFunction)mk_free_mem;
    if (!strcmp(name, "vkMapMemory")) return (PFN_vkVoidFunction)mk_map_mem;
    if (!strcmp(name, "vkUnmapMemory")) return (PFN_vkVoidFunction)mk_unmap_mem;
    if (!strcmp(name, "vkCreateImage")) return (PFN_vkVoidFunction)mk_create_img;
    if (!strcmp(name, "vkDestroyImage")) return (PFN_vkVoidFunction)mk_destroy_img;
    if (!strcmp(name, "vkGetImageMemoryRequirements2")) return (PFN_vkVoidFunction)mk_img_mem_reqs2;
    if (!strcmp(name, "vkBindImageMemory")) return (PFN_vkVoidFunction)mk_bind_img;
    if (!strcmp(name, "vkCreateImageView")) return (PFN_vkVoidFunction)mk_create_view;
    if (!strcmp(name, "vkDestroyImageView")) return (PFN_vkVoidFunction)mk_destroy_view;
    if (!strcmp(name, "vkCreateVideoSessionKHR")) return (PFN_vkVoidFunction)mk_create_session;
    if (!strcmp(name, "vkDestroyVideoSessionKHR")) return (PFN_vkVoidFunction)mk_destroy_session;
    if (!strcmp(name, "vkGetVideoSessionMemoryRequirementsKHR")) return (PFN_vkVoidFunction)mk_session_reqs;
    if (!strcmp(name, "vkBindVideoSessionMemoryKHR")) return (PFN_vkVoidFunction)mk_bind_session;
    if (!strcmp(name, "vkCreateVideoSessionParametersKHR")) return (PFN_vkVoidFunction)mk_create_params;
    if (!strcmp(name, "vkDestroyVideoSessionParametersKHR")) return (PFN_vkVoidFunction)mk_destroy_params;
    if (!strcmp(name, "vkCreateQueryPool")) return (PFN_vkVoidFunction)mk_create_qpool;
    if (!strcmp(name, "vkDestroyQueryPool")) return (PFN_vkVoidFunction)mk_destroy_qpool;
    if (!strcmp(name, "vkResetQueryPool")) return (PFN_vkVoidFunction)mk_reset_qpool;
    if (!strcmp(name, "vkGetQueryPoolResults")) return (PFN_vkVoidFunction)mk_get_qpool;
    if (!strcmp(name, "vkGetEncodedVideoSessionParametersKHR")) return (PFN_vkVoidFunction)mk_get_encoded_params;
    if (!strcmp(name, "vkCmdPipelineBarrier2")) return (PFN_vkVoidFunction)mk_barrier2;
    if (!strcmp(name, "vkCmdCopyImageToBuffer")) return (PFN_vkVoidFunction)mk_copy_img_to_buf;
    if (!strcmp(name, "vkCmdCopyBufferToImage")) return (PFN_vkVoidFunction)mk_copy_buf_to_img;
    if (!strcmp(name, "vkCmdBeginVideoCodingKHR")) return (PFN_vkVoidFunction)mk_begin_coding;
    if (!strcmp(name, "vkCmdControlVideoCodingKHR")) return (PFN_vkVoidFunction)mk_control_coding;
    if (!strcmp(name, "vkCmdDecodeVideoKHR")) return (PFN_vkVoidFunction)mk_decode_video;
    if (!strcmp(name, "vkCmdEncodeVideoKHR")) return (PFN_vkVoidFunction)mk_encode_video;
    if (!strcmp(name, "vkCmdBeginQuery")) return (PFN_vkVoidFunction)mk_begin_query;
    if (!strcmp(name, "vkCmdEndQuery")) return (PFN_vkVoidFunction)mk_end_query;
    if (!strcmp(name, "vkCmdEndVideoCodingKHR")) return (PFN_vkVoidFunction)mk_end_coding;
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mk_inst_proc(VkInstance inst, const char *name) {
    (void)inst;
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)mk_create_instance;
    if (!strcmp(name, "vkDestroyInstance")) return (PFN_vkVoidFunction)mk_destroy_instance;
    if (!strcmp(name, "vkEnumeratePhysicalDevices")) return (PFN_vkVoidFunction)mk_enum_physical;
    if (!strcmp(name, "vkEnumerateDeviceExtensionProperties")) return (PFN_vkVoidFunction)mk_enum_dev_exts;
    if (!strcmp(name, "vkGetPhysicalDeviceQueueFamilyProperties")) return (PFN_vkVoidFunction)mk_queue_families;
    if (!strcmp(name, "vkGetPhysicalDeviceFeatures2")) return (PFN_vkVoidFunction)mk_get_features2;
    if (!strcmp(name, "vkGetPhysicalDeviceProperties2")) return (PFN_vkVoidFunction)mk_get_props2;
    if (!strcmp(name, "vkGetPhysicalDeviceMemoryProperties")) return (PFN_vkVoidFunction)mk_get_mem_props;
    if (!strcmp(name, "vkGetPhysicalDeviceVideoCapabilitiesKHR")) return (PFN_vkVoidFunction)mk_get_video_caps;
    if (!strcmp(name, "vkGetPhysicalDeviceVideoFormatPropertiesKHR")) return (PFN_vkVoidFunction)mk_get_video_formats;
    if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)mk_create_device;
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)mk_destroy_device;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)mk_dev_proc;
    return NULL;
}

/* Mock surface owner refcount */
static _Atomic int mockOwnerRefs;
static void mock_retain(const void *owner) { (void)owner; atomic_fetch_add(&mockOwnerRefs, 1); }
static void mock_release(const void *owner) {
    (void)owner;
    const int prev = atomic_fetch_sub(&mockOwnerRefs, 1);
    assert(prev > 0);
}
static _Atomic int mockWriteLocks;
static _Atomic int mockWriteUnlocks;
static void *mock_lock(const void *owner, bool ro) {
    if (!ro) atomic_fetch_add(&mockWriteLocks, 1);
    return (void *)owner;
}
static void mock_unlock(const void *owner, bool ro) {
    (void)owner;
    if (!ro) atomic_fetch_add(&mockWriteUnlocks, 1);
}

static struct garnet_vt_surface_ops make_surface_ops(void) {
    return (struct garnet_vt_surface_ops){
        .retain = mock_retain,
        .release = mock_release,
        .lockSurface = mock_lock,
        .unlockSurface = mock_unlock,
    };
}

static void init_mock_imports(const struct garnet_video_device *dev, struct garnet_vt_import_device *imp) {
    memset(imp, 0, sizeof(*imp));
    imp->instance = dev->instance;
    imp->physicalDevice = dev->physicalDevice;
    imp->device = dev->device;
    imp->instanceProc = dev->getInstanceProcAddr;
    imp->proc = dev->getDeviceProcAddr;
    imp->alignment = 4096;
    imp->retain = mock_retain;
    imp->release = mock_release;
    imp->lockSurface = mock_lock;
    imp->unlockSurface = mock_unlock;
    assert(pthread_mutex_init(&imp->lock, NULL) == 0);
}

/* ---------- 1. Per-Queue VkQueue Locking & Refcounted Shared Device ---------- */

struct submit_worker_arg {
    struct garnet_vt_device *dev;
    bool useTransfer;
    bool useHandleFn;
    unsigned iters;
};

static void *submit_worker_fn(void *arg) {
    const struct submit_worker_arg *w = arg;
    const VkQueue q = w->useTransfer ? w->dev->handles.graphicsQueue : w->dev->handles.videoQueue;
    const VkSubmitInfo req = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
    for (unsigned i = 0; i < w->iters; ++i) {
        if (w->useHandleFn) {
            assert(w->dev->handles.submit(q, 1, &req, VK_NULL_HANDLE) == VK_SUCCESS);
        } else {
            assert(garnet_vt_queue_submit(w->dev, q, 1, &req, VK_NULL_HANDLE) == VK_SUCCESS);
        }
        if ((i & 7u) == 0) {
            assert(garnet_vt_queue_wait_idle(w->dev, q) == VK_SUCCESS);
        }
    }
    return NULL;
}

static void test_queue_locking_and_shared_device(void) {
    mock_init();

    /* RADV path resolution supports standalone primary path with legacy sibling fallback. */
    char path[256];
    char primary[256];
    char fallback[256];
    assert(garnet_vt_radv_path("/Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/libgarnetvt.dylib",
                               path, sizeof(path)) &&
           !strcmp(path, "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib"));
    assert(garnet_vt_radv_path("/Library/GPUBundles/GarnetVADriver.bundle/Contents/MacOS/GarnetVADriver",
                               path, sizeof(path)) &&
           !strcmp(path, "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib"));
    assert(garnet_vt_radv_candidates("/Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/libgarnetvt.dylib",
                                     primary, sizeof(primary), fallback, sizeof(fallback)) == 2u &&
           !strcmp(primary, "/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib") &&
           !strcmp(fallback, "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib"));
    assert(garnet_vt_radv_candidates("/Library/GPUBundles/GarnetVADriver.bundle/Contents/MacOS/GarnetVADriver",
                                     primary, sizeof(primary), fallback, sizeof(fallback)) == 2u &&
           !strcmp(primary, "/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib") &&
           !strcmp(fallback, "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib"));
    assert(garnet_vt_radv_candidates("/Library/GPUBundles/Other.bundle/Contents/MacOS/GarnetVADriver",
                                     primary, sizeof(primary), fallback, sizeof(fallback)) == 0u);
    assert(!garnet_vt_radv_path("/Library/GPUBundles/GarnetVADriver.bundle/Contents/MacOS/GarnetVADriver",
                                path, 16));
    assert(!garnet_vt_radv_path("/Library/GPUBundles/Other.bundle/Contents/MacOS/GarnetVADriver",
                                path, sizeof(path)));

    /* Standalone device (share == NULL) must serialize concurrent submits & wait-idle per queue. */
    struct garnet_vt_device dev;
    assert(garnet_vt_acquire_device(&dev, NULL, mk_inst_proc, VK_QUEUE_VIDEO_DECODE_BIT_KHR, true) == VK_SUCCESS);
    assert(dev.queueLocksInitialized);
    /* Unknown queue rejected fail-closed. */
    assert(garnet_vt_queue_submit(&dev, (VkQueue)(uintptr_t)0xdeadbeef, 0, NULL, VK_NULL_HANDLE) ==
           VK_ERROR_INITIALIZATION_FAILED);
    assert(garnet_vt_queue_wait_idle(&dev, (VkQueue)(uintptr_t)0xdeadbeef) ==
           VK_ERROR_INITIALIZATION_FAILED);

    /* Holding decodeQueueLock must NOT block transferQueueLock (independent per-queue locks). */
    assert(pthread_mutex_lock(&dev.decodeQueueLock) == 0);
    assert(garnet_vt_queue_submit(&dev, dev.handles.graphicsQueue, 0, NULL, VK_NULL_HANDLE) == VK_SUCCESS);
    assert(garnet_vt_queue_wait_idle(&dev, dev.handles.graphicsQueue) == VK_SUCCESS);
    assert(pthread_mutex_unlock(&dev.decodeQueueLock) == 0);

    pthread_t threads[8];
    struct submit_worker_arg args[8];
    for (unsigned t = 0; t < 8; ++t) {
        args[t] = (struct submit_worker_arg){
            .dev = &dev,
            .useTransfer = (t >= 4),
            .useHandleFn = ((t & 1u) != 0),
            .iters = 64,
        };
        assert(pthread_create(&threads[t], NULL, submit_worker_fn, &args[t]) == 0);
    }
    for (unsigned t = 0; t < 8; ++t) assert(pthread_join(threads[t], NULL) == 0);
    assert(!atomic_load(&m.raceDetected));
    assert(atomic_load(&m.videoSubmitCount) == 4 * 64);
    assert(atomic_load(&m.transferSubmitCount) == 4 * 64 + 1);
    assert(atomic_load(&m.waitIdleCount) == 8 * 8 + 1);
    garnet_vt_release_device(&dev);
    assert(atomic_load(&m.destroyedDevices) == 1 && atomic_load(&m.destroyedInstances) == 1);

    /* Encode device uses encodeQueueLock independently from decodeQueueLock/transferQueueLock. */
    assert(garnet_vt_acquire_device(&dev, NULL, mk_inst_proc, VK_QUEUE_VIDEO_ENCODE_BIT_KHR, true) == VK_SUCCESS);
    assert(pthread_mutex_lock(&dev.decodeQueueLock) == 0);
    assert(garnet_vt_queue_submit(&dev, dev.handles.videoQueue, 0, NULL, VK_NULL_HANDLE) == VK_SUCCESS);
    assert(pthread_mutex_unlock(&dev.decodeQueueLock) == 0);
    garnet_vt_release_device(&dev);
    assert(atomic_load(&m.destroyedDevices) == 2 && atomic_load(&m.destroyedInstances) == 2);

    /* Refcounted shared device: 3 acquires share 1 VkDevice, closes only on final release. */
    struct garnet_vt_shared_device *s1 = NULL, *s2 = NULL, *s3 = NULL;
    assert(garnet_vt_acquire_shared_device(VK_QUEUE_VIDEO_DECODE_BIT_KHR, true, NULL, mk_inst_proc, &s1) == VK_SUCCESS);
    assert(garnet_vt_shared_device_refcount(s1) == 1 && atomic_load(&m.createdDevices) == 3);
    assert(garnet_vt_acquire_shared_device(VK_QUEUE_VIDEO_DECODE_BIT_KHR, true, NULL, mk_inst_proc, &s2) == VK_SUCCESS);
    assert(s2 == s1 && garnet_vt_shared_device_refcount(s1) == 2 && atomic_load(&m.createdDevices) == 3);
    garnet_vt_retain_shared_device(s1);
    s3 = s1;
    assert(garnet_vt_shared_device_refcount(s1) == 3);
    assert(garnet_vt_shared_device_get(s1) != NULL);

    garnet_vt_release_shared_device(s3);
    assert(garnet_vt_shared_device_refcount(s1) == 2 && atomic_load(&m.destroyedDevices) == 2);
    garnet_vt_release_shared_device(s2);
    assert(garnet_vt_shared_device_refcount(s1) == 1 && atomic_load(&m.destroyedDevices) == 2);
    garnet_vt_release_shared_device(s1);
    assert(atomic_load(&m.destroyedDevices) == 3 && atomic_load(&m.destroyedInstances) == 3);
}

/* ---------- 2. Bounded 3-Slot Async Decode & Encode Ring Pipeline ---------- */

struct ring_complete_log {
    unsigned count;
    uintptr_t cookies[16];
    VkResult results[16];
};

static void on_ring_complete(void *ctx, struct garnet_vt_ring_slot *slot, VkResult res) {
    struct ring_complete_log *log = ctx;
    assert(log->count < 16);
    log->cookies[log->count] = (uintptr_t)slot->userData;
    log->results[log->count] = res;
    ++log->count;
}

static void test_async_3slot_ring_pipeline(void) {
    mock_init();
    atomic_store(&mockOwnerRefs, 0);
    atomic_store(&m.manualTimeline, true);

    struct garnet_vt_device owner;
    assert(garnet_vt_acquire_device(&owner, NULL, mk_inst_proc, VK_QUEUE_VIDEO_DECODE_BIT_KHR, true) == VK_SUCCESS);
    const struct garnet_video_device *dev = &owner.handles;
    struct garnet_vt_import_device imports;
    init_mock_imports(dev, &imports);

    struct garnet_vt_profile profile;
    assert(garnet_vt_init_profile(&profile, 'avc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                  VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8,
                                  STD_VIDEO_H264_PROFILE_IDC_HIGH, false) == VK_SUCCESS);
    const struct garnet_vt_session sess = {
        .handle = (VkVideoSessionKHR)(uintptr_t)77,
        .operation = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR,
        .bitstreamOffsetAlignment = 128,
        .bitstreamSizeAlignment = 256,
    };

    struct garnet_vt_ring ring = {0};
    assert(GARNET_VT_INFLIGHT_SLOTS == 3u);
    assert(garnet_vt_ring_init(dev, false, NULL, &ring) == VK_SUCCESS);

    /* Allocate 4 page-aligned mock IOSurface backings (256-byte row-aligned NV12). */
    void *backings[4] = {0};
    struct garnet_vt_surface surfaces[4] = {0};
    for (unsigned i = 0; i < 4; ++i) {
        assert(posix_memalign(&backings[i], 4096, 65536) == 0);
        memset(backings[i], 0, 65536);
        surfaces[i] = (struct garnet_vt_surface){
            .id = 500u + i,
            .base = (uintptr_t)backings[i],
            .owner = backings[i],
            .layout = {
                .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
                .width = 256, .height = 64, .bytes = 256u * 96u,
                .offset = {0, 256u * 64u}, .pitch = {256, 256},
            },
        };
    }

    struct ring_complete_log log = {0};
    VkCommandBuffer seenVideo[3] = {0};
    VkBuffer seenBs[3] = {0};
    VkImage seenOpt[3] = {0};
    VkSemaphore seenSem[3] = {0};
    uint64_t signals[3] = {0};

    /* Submit 3 frames WITHOUT waiting: all 3 must stay in flight with distinct resources. */
    for (unsigned f = 0; f < 3; ++f) {
        struct garnet_vt_ring_slot *slot = NULL;
        assert(garnet_vt_ring_acquire_slot(dev, &ring, &imports, true, true,
                                           GARNET_VT_DEFAULT_TIMEOUT_NS, on_ring_complete, &log, &slot) == VK_SUCCESS);
        assert(garnet_vt_ring_ensure_bitstream(dev, &sess, &profile.info, slot, 512, 1u << 20) == VK_SUCCESS);
        assert(garnet_vt_ring_prepare_surface(dev, &imports, slot, &surfaces[f], (VkExtent2D){256, 64},
                                              &profile.info, true) == VK_SUCCESS);
        assert(!slot->usedStaging);
        seenVideo[f] = slot->videoCmd;
        seenBs[f] = slot->bitstream.buffer;
        seenOpt[f] = slot->optimal.image;
        seenSem[f] = slot->timeline;
        assert(garnet_vt_ring_submit_slot(dev, &ring, slot, true, true, 16666667ull, (int32_t)f, 0,
                                          (void *)(uintptr_t)(f + 1)) == VK_SUCCESS);
        signals[f] = slot->signalValue;
        assert(ring.inFlight == f + 1);
    }
    assert(log.count == 0);
    assert(seenVideo[0] != seenVideo[1] && seenVideo[1] != seenVideo[2] && seenVideo[0] != seenVideo[2]);
    assert(seenBs[0] != seenBs[1] && seenBs[1] != seenBs[2] && seenBs[0] != seenBs[2]);
    assert(seenOpt[0] != seenOpt[1] && seenOpt[1] != seenOpt[2] && seenOpt[0] != seenOpt[2]);
    assert(seenSem[0] != seenSem[1] && seenSem[1] != seenSem[2] && seenSem[0] != seenSem[2]);
    assert(signals[0] == 2 && signals[1] == 2 && signals[2] == 2);
    assert(imports.stagingFallbacks == 0);

    /* Non-blocking poll when GPU hasn't completed frame 0 retires nothing. */
    assert(garnet_vt_ring_poll_completed(&ring, &imports, on_ring_complete, &log) == VK_SUCCESS);
    assert(log.count == 0 && ring.inFlight == 3);

    /* Complete frame 0 only -> poll retires slot 0 in FIFO order, leaves 1 & 2 in flight. */
    atomic_store(&m.completedSingleSem, (uintptr_t)seenSem[0]);
    atomic_store(&m.completedSingleVal, signals[0]);
    assert(garnet_vt_ring_poll_completed(&ring, &imports, on_ring_complete, &log) == VK_SUCCESS);
    assert(log.count == 1 && log.cookies[0] == 1 && log.results[0] == VK_SUCCESS && ring.inFlight == 2);

    /* Submit frame 3 into freed slot 0 (signalValue advances monotonically on slot 0's timeline). */
    struct garnet_vt_ring_slot *slot3 = NULL;
    assert(garnet_vt_ring_acquire_slot(dev, &ring, &imports, true, true,
                                       GARNET_VT_DEFAULT_TIMEOUT_NS, on_ring_complete, &log, &slot3) == VK_SUCCESS);
    assert(slot3->index == 0);
    assert(garnet_vt_ring_prepare_surface(dev, &imports, slot3, &surfaces[3], (VkExtent2D){256, 64},
                                          &profile.info, true) == VK_SUCCESS);
    assert(garnet_vt_ring_submit_slot(dev, &ring, slot3, true, true, 16666667ull, 3, 0,
                                      (void *)(uintptr_t)4) == VK_SUCCESS);
    assert(slot3->signalValue == 4);
    assert(ring.inFlight == 3);

    /* Complete all remaining frames and verify clean FIFO drain on Flush. */
    atomic_store(&m.completedTimeline, UINT64_MAX);
    assert(garnet_vt_ring_drain(&ring, &imports, GARNET_VT_DEFAULT_TIMEOUT_NS, on_ring_complete, &log) == VK_SUCCESS);
    assert(ring.inFlight == 0 && log.count == 4);
    assert(log.cookies[0] == 1 && log.cookies[1] == 2 && log.cookies[2] == 3 && log.cookies[3] == 4);

    garnet_vt_ring_destroy(dev, &ring);
    assert(garnet_vt_import_purge(&imports));
    pthread_mutex_destroy(&imports.lock);
    garnet_vt_release_device(&owner);
    for (unsigned i = 0; i < 4; ++i) free(backings[i]);
    assert(atomic_load(&mockOwnerRefs) == 0);
    assert(atomic_load(&m.liveCmdPools) == 0 && atomic_load(&m.liveSemaphores) == 0 &&
           atomic_load(&m.liveBuffers) == 0 && atomic_load(&m.liveImages) == 0 &&
           atomic_load(&m.liveMemories) == 0);

    /* Encode ring allocates 3 distinct per-slot VkQueryPool feedback pools. */
    assert(garnet_vt_acquire_device(&owner, NULL, mk_inst_proc, VK_QUEUE_VIDEO_ENCODE_BIT_KHR, true) == VK_SUCCESS);
    struct garnet_vt_profile encProfile;
    assert(garnet_vt_init_profile(&encProfile, 'avc1', VK_QUEUE_VIDEO_ENCODE_BIT_KHR,
                                  VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8,
                                  STD_VIDEO_H264_PROFILE_IDC_HIGH, false) == VK_SUCCESS);
    struct garnet_vt_ring encRing = {0};
    assert(garnet_vt_ring_init(&owner.handles, true, &encProfile.info, &encRing) == VK_SUCCESS);
    assert(encRing.slots[0].feedback && encRing.slots[1].feedback && encRing.slots[2].feedback);
    assert(encRing.slots[0].feedback != encRing.slots[1].feedback &&
           encRing.slots[1].feedback != encRing.slots[2].feedback);
    garnet_vt_ring_destroy(&owner.handles, &encRing);
    garnet_vt_release_device(&owner);
    assert(atomic_load(&m.liveQueryPools) == 0 && atomic_load(&m.liveCmdPools) == 0);
}

/* ---------- 3. Fault Recovery, DPB Slot Clear & Async Wedged-Session Teardown ---------- */

struct wedged_dummy {
    _Atomic int pollsBeforeReady;
    _Atomic int pollCalls;
    _Atomic int destroyed;
};

static bool wedged_poll_fn(void *s) {
    struct wedged_dummy *d = s;
    atomic_fetch_add(&d->pollCalls, 1);
    int left = atomic_load(&d->pollsBeforeReady);
    if (left < 0) return false; /* permanently hung */
    if (left == 0) return true;
    atomic_fetch_sub(&d->pollsBeforeReady, 1);
    return false;
}

static void wedged_destroy_fn(void *s) {
    struct wedged_dummy *d = s;
    atomic_fetch_add(&d->destroyed, 1);
}

struct mock_sandbox_state {
    bool denyRead;
    bool denyMeta;
    unsigned readChecks;
    unsigned metaChecks;
    unsigned statCalls;
};

static int mock_vt_sandbox_check(void *ctx, const char *op, const char *path) {
    struct mock_sandbox_state *s = ctx;
    assert(path && path[0]);
    if (strcmp(op, "file-read-data") == 0) {
        s->readChecks++;
        return s->denyRead ? 1 : 0;
    }
    if (strcmp(op, "file-read-metadata") == 0) {
        s->metaChecks++;
        return s->denyMeta ? 1 : 0;
    }
    return 0;
}

static int mock_vt_stat_present(const char *path, void *ctx) {
    struct mock_sandbox_state *s = ctx;
    (void)path;
    s->statCalls++;
    return 0;
}

static void test_fault_recovery_and_async_teardown(void) {
    mock_init();

    /* VideoToolbox VTErrors.h numeric parity (verified against macOS 26.7.2 SDK). */
    assert(GARNET_VT_STATUS_OK == 0);
    assert(GARNET_VT_STATUS_PARAMETER == -12902);
    assert(GARNET_VT_STATUS_ALLOC_FAILED == -12904);
    assert(GARNET_VT_STATUS_BAD_DATA == -12909);
    assert(GARNET_VT_STATUS_MALFUNCTION == -12911);
    assert(GARNET_VT_STATUS_ENC_MALFUNCTION == -12912);

    /* Error mapping: GPU/driver/unsupported-SVC errors map to MalfunctionErr (never BadDataErr). */
    assert(garnet_vt_decode_error_status(VK_SUCCESS, VK_SUCCESS, true, false) == GARNET_VT_STATUS_OK);
    assert(garnet_vt_decode_error_status(VK_ERROR_OUT_OF_HOST_MEMORY, VK_SUCCESS, false, false) ==
           GARNET_VT_STATUS_ALLOC_FAILED);
    assert(garnet_vt_decode_error_status(VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR, VK_SUCCESS, false, false) ==
           GARNET_VT_STATUS_BAD_DATA);
    assert(garnet_vt_decode_error_status(VK_INCOMPLETE, VK_SUCCESS, false, false) == GARNET_VT_STATUS_BAD_DATA);
    assert(garnet_vt_decode_error_status(VK_ERROR_DEVICE_LOST, VK_SUCCESS, true, true) == GARNET_VT_STATUS_MALFUNCTION);
    assert(garnet_vt_decode_error_status(VK_SUCCESS, VK_TIMEOUT, true, true) == GARNET_VT_STATUS_MALFUNCTION);
    assert(garnet_vt_decode_error_status(VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_SUCCESS, false, false) ==
           GARNET_VT_STATUS_MALFUNCTION);
    assert(garnet_vt_decode_error_status(VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR, VK_SUCCESS, false, false) ==
           GARNET_VT_STATUS_MALFUNCTION);
    assert(garnet_vt_decode_error_status(VK_ERROR_FORMAT_NOT_SUPPORTED, VK_SUCCESS, false, false) ==
           GARNET_VT_STATUS_MALFUNCTION);

    /* M9 pure-Garnet video gate policy checks (process class, kill file, denylist, probe flags). */
    assert(garnet_vt_classify_process("WindowServer", 88u) == GM_PROC_WS);
    assert(garnet_vt_classify_process("launchd", 0u) == GM_PROC_ROOT);
    assert(garnet_vt_classify_process("vtdecoder", 501u) == GM_PROC_OTHER);
    assert(strcmp(garnet_vt_mesa_service_for_class(GM_PROC_OTHER), GARNET_VT_SVC_ACCEL) == 0);
    assert(garnet_vt_mesa_service_for_class(GM_PROC_WS) == NULL);
    assert(garnet_vt_probe_retry(GARNET_VT_KR_EXCLUSIVE, 0));
    assert(!garnet_vt_probe_retry(GARNET_VT_KR_EXCLUSIVE, GARNET_VT_PROBE_RETRIES));
    assert(!garnet_vt_probe_retry(0u, 0));
    bool usedLegacy = false;
    assert(garnet_vt_kill_state_pair(-1, ENOENT, -1, ENOENT, &usedLegacy) == GM_KILL_ABSENT && !usedLegacy);
    assert(garnet_vt_kill_state_pair(-1, ENOENT, 0, 0, &usedLegacy) == GM_KILL_PRESENT && usedLegacy);
    assert(garnet_vt_kill_state_pair(-1, EPERM, -1, ENOENT, &usedLegacy) == GM_KILL_UNREADABLE && !usedLegacy);
    assert(garnet_vt_denylist_builtin_match("com.apple.MTLCompilerService", "foo"));
    assert(garnet_vt_denylist_builtin_match(NULL, "MTLCompilerService"));
    assert(!garnet_vt_denylist_builtin_match("com.example.player", "player"));
    assert(garnet_vt_denylist_line_matches("bundle: com.example.bad\n", "com.example.bad", "p") == GM_DENY_BUNDLE);
    assert(garnet_vt_denylist_line_matches("proc: badproc\n", "com.example.ok", "badproc") == GM_DENY_PROC);
    assert(garnet_vt_denylist_line_matches("# comment\n", "com.example.bad", "badproc") == GM_DENY_NONE);
    const uint32_t vtOkFlags = GM_GRNT_INFO_FLAG_VIDEO | GM_GRNT_INFO_FLAG_READY | GARNET_VT_INFO_FLAG_VT_ENABLED;
    assert(garnet_vt_gate_allows(GM_PROC_OTHER, NULL, NULL, GM_KILL_ABSENT, ENOENT, GM_DENY_NONE, 0, true, 15u, vtOkFlags));
    assert(garnet_vt_gate_allows(GM_PROC_OTHER, "1", "0", GM_KILL_UNREADABLE, EPERM, GM_DENY_NONE, EACCES, true, 15u,
                                 GM_GRNT_INFO_FLAG_VIDEO | GM_GRNT_INFO_FLAG_READY));
    assert(!garnet_vt_gate_allows(GM_PROC_WS, "1", NULL, GM_KILL_ABSENT, ENOENT, GM_DENY_NONE, 0, true, 15u, vtOkFlags));
    assert(!garnet_vt_gate_allows(GM_PROC_ROOT, "1", NULL, GM_KILL_ABSENT, ENOENT, GM_DENY_NONE, 0, true, 15u, vtOkFlags));
    assert(!garnet_vt_gate_allows(GM_PROC_OTHER, "1", "1", GM_KILL_ABSENT, ENOENT, GM_DENY_NONE, 0, true, 15u, vtOkFlags));
    assert(!garnet_vt_gate_allows(GM_PROC_OTHER, "1", NULL, GM_KILL_PRESENT, 0, GM_DENY_NONE, 0, true, 15u, vtOkFlags));
    assert(!garnet_vt_gate_allows(GM_PROC_OTHER, "1", NULL, GM_KILL_UNREADABLE, EIO, GM_DENY_NONE, 0, true, 15u, vtOkFlags));
    assert(!garnet_vt_gate_allows(GM_PROC_OTHER, "1", NULL, GM_KILL_ABSENT, ENOENT, GM_DENY_PROC, 0, true, 15u, vtOkFlags));
    assert(!garnet_vt_gate_allows(GM_PROC_OTHER, "1", NULL, GM_KILL_ABSENT, ENOENT, GM_DENY_NONE, EIO, true, 15u, vtOkFlags));
    assert(!garnet_vt_gate_allows(GM_PROC_OTHER, "1", NULL, GM_KILL_ABSENT, ENOENT, GM_DENY_NONE, 0, false, 15u, vtOkFlags));
    assert(!garnet_vt_gate_allows(GM_PROC_OTHER, "1", NULL, GM_KILL_ABSENT, ENOENT, GM_DENY_NONE, 0, true, 14u, vtOkFlags));
    assert(!garnet_vt_gate_allows(GM_PROC_OTHER, "1", NULL, GM_KILL_ABSENT, ENOENT, GM_DENY_NONE, 0, true, 15u,
                                  vtOkFlags | GARNET_VT_INFO_FLAG_KILL_SWITCH));
    assert(!garnet_vt_gate_allows(GM_PROC_OTHER, "1", NULL, GM_KILL_ABSENT, ENOENT, GM_DENY_NONE, 0, true, 15u,
                                  vtOkFlags | GARNET_VT_INFO_FLAG_VT_DENIED));

    /* Seatbelt pre-check skips denylist/kill-file filesystem probes when denied while
     * preserving full denylist and kill-file enforcement when readable. */
    {
        const char *tmpDir = getenv("TMPDIR");
        if (!tmpDir || !tmpDir[0]) tmpDir = "/tmp";
        char denyPath[512];
        const int n = snprintf(denyPath, sizeof(denyPath), "%s/garnet-vt-deny-test-%d.txt",
                               tmpDir, (int)getpid());
        assert(n > 0 && (size_t)n < sizeof(denyPath));
        FILE *fp = fopen(denyPath, "w");
        assert(fp != NULL);
        fputs("proc: blockedapp\nbundle: com.example.blocked\n", fp);
        fclose(fp);

        struct mock_sandbox_state sb = { .denyRead = true, .denyMeta = true };
        int openErr = 0;
        assert(garnet_vt_denylist_eval_checked(GM_PROC_OTHER, denyPath, "com.example.blocked", "blockedapp",
                                               mock_vt_sandbox_check, &sb, &openErr) == GM_DENY_NONE);
        assert(openErr == EPERM && sb.readChecks == 1u);
        assert(garnet_vt_gate_allows(GM_PROC_OTHER, NULL, NULL, GM_KILL_UNREADABLE, EPERM,
                                     GM_DENY_NONE, openErr, true, 15u, vtOkFlags));
        assert(garnet_vt_denylist_eval_checked(GM_PROC_OTHER, denyPath, "com.apple.MTLCompilerService",
                                               "MTLCompilerService", mock_vt_sandbox_check, &sb, &openErr) ==
               GM_DENY_BUILTIN);

        int statErr = 0;
        assert(garnet_vt_probe_path_checked(denyPath, mock_vt_sandbox_check, &sb,
                                            mock_vt_stat_present, &sb, &statErr) == -1);
        assert(statErr == EPERM && sb.metaChecks == 1u && sb.statCalls == 0u);

        sb.denyRead = false;
        sb.denyMeta = false;
        openErr = 0;
        assert(garnet_vt_denylist_eval_checked(GM_PROC_OTHER, denyPath, "com.example.ok", "blockedapp",
                                               mock_vt_sandbox_check, &sb, &openErr) == GM_DENY_PROC);
        assert(openErr == 0 && sb.readChecks == 2u);
        assert(garnet_vt_denylist_eval_checked(GM_PROC_OTHER, denyPath, "com.example.blocked", "okapp",
                                               mock_vt_sandbox_check, &sb, &openErr) == GM_DENY_BUNDLE);
        assert(garnet_vt_probe_path_checked(denyPath, mock_vt_sandbox_check, &sb,
                                            mock_vt_stat_present, &sb, &statErr) == 0);
        assert(statErr == 0 && sb.metaChecks == 2u && sb.statCalls == 1u);

        (void)unlink(denyPath);
    }

    /* DPB slot clearing removes target reference slots across H.264, H.265, AV1, VP9. */
    struct garnet_vt_h264_dpb h264Dpb = { .active = (1u << 0) | (1u << 2), .hasLastSetupSlot = true, .lastSetupSlot = 2 };
    h264Dpb.references[2].FrameNum = 7;
    garnet_vt_h264_dpb_clear_slot(&h264Dpb, 2);
    assert(h264Dpb.active == (1u << 0) && h264Dpb.references[2].FrameNum == 0);

    struct garnet_vt_h265_dpb h265Dpb = { .active = (1u << 1) | (1u << 3), .initialized = true };
    h265Dpb.references[3].PicOrderCntVal = 42;
    garnet_vt_h265_dpb_clear_slot(&h265Dpb, 3);
    assert(h265Dpb.active == (1u << 1) && h265Dpb.references[3].PicOrderCntVal == 0);

    struct garnet_vt_av1_dpb av1Dpb = { .initialized = true };
    av1Dpb.slots[1].valid = true;
    av1Dpb.slots[2].valid = true;
    av1Dpb.map[0] = 1;
    av1Dpb.map[1] = 2;
    av1Dpb.mirrorMap[1] = 3;
    garnet_vt_av1_dpb_clear_mask(&av1Dpb, (uint16_t)(1u << 2));
    assert(av1Dpb.slots[1].valid && !av1Dpb.slots[2].valid &&
           av1Dpb.map[0] == 1 && av1Dpb.map[1] == UINT8_MAX && av1Dpb.mirrorMap[1] == UINT8_MAX);

    struct garnet_vt_vp9_dpb vp9Dpb = { .initialized = true };
    vp9Dpb.references[0] = (struct garnet_vt_vp9_reference){ .extent = {640, 360}, .slot = 0 };
    vp9Dpb.references[1] = (struct garnet_vt_vp9_reference){ .extent = {640, 360}, .slot = 4 };
    garnet_vt_vp9_dpb_clear_mask(&vp9Dpb, (uint16_t)(1u << 4));
    assert(vp9Dpb.references[0].slot == 0 && vp9Dpb.references[1].slot == -1 &&
           vp9Dpb.references[1].extent.width == 0);

    /* Async wedged-session retirement queue never blocks enqueue and destroys once GPU retires. */
    struct garnet_vt_retire_queue q;
    assert(garnet_vt_retire_queue_init(&q, 1000)); /* 1 ms poll interval for fast test */

    struct wedged_dummy recovering = {0};
    atomic_store(&recovering.pollsBeforeReady, 3);
    const uint64_t t0 = garnet_vt_monotonic_ns();
    assert(garnet_vt_retire_queue_enqueue(&q, &recovering, wedged_poll_fn, wedged_destroy_fn));
    const uint64_t enqueueElapsedNs = garnet_vt_monotonic_ns() - t0;
    assert(enqueueElapsedNs < 50000000ull); /* must return non-blocking (<50 ms) */

    for (unsigned tries = 0; tries < 200 && atomic_load(&recovering.destroyed) == 0; ++tries)
        usleep(2000);
    assert(atomic_load(&recovering.destroyed) == 1);
    assert(atomic_load(&recovering.pollCalls) >= 4);
    assert(garnet_vt_retire_queue_retired(&q) == 1);
    assert(garnet_vt_retire_queue_pending(&q) == 0);

    /* Permanently hung GPU session stays quarantined (destroy NOT called while hung). */
    struct wedged_dummy hung = {0};
    atomic_store(&hung.pollsBeforeReady, -1);
    assert(garnet_vt_retire_queue_enqueue(&q, &hung, wedged_poll_fn, wedged_destroy_fn));
    usleep(15000);
    assert(atomic_load(&hung.pollCalls) >= 2);
    assert(atomic_load(&hung.destroyed) == 0);
    assert(garnet_vt_retire_queue_pending(&q) == 1);

    garnet_vt_retire_queue_shutdown(&q, false);
    assert(atomic_load(&hung.destroyed) == 0);
}

/* ---------- 4. Portrait, Zero-Copy, VP9 SVC >2x, AV1 10/12-bit + Grain, HEVC HDR, Telemetry ---------- */

static size_t build_vp9_frame(uint8_t *out, size_t cap, bool keyFrame, uint32_t w, uint32_t h,
                              uint8_t refreshMask, uint8_t ref0, uint8_t ref1, uint8_t ref2) {
    struct bit_writer bw = {0};
    bw_put(&bw, 2, 2); /* frame_marker */
    bw_put(&bw, 0, 1); /* profile_low */
    bw_put(&bw, 0, 1); /* profile_high */
    bw_put(&bw, 0, 1); /* show_existing_frame = 0 */
    bw_put(&bw, keyFrame ? 0 : 1, 1);
    bw_put(&bw, 1, 1); /* show_frame = 1 */
    bw_put(&bw, 1, 1); /* error_resilient_mode = 1 */
    if (keyFrame) {
        bw_put(&bw, 0x498342u, 24);
        bw_put(&bw, 2, 3); /* BT_709 */
        bw_put(&bw, 0, 1); /* limited range */
        bw_put(&bw, w - 1u, 16);
        bw_put(&bw, h - 1u, 16);
    } else {
        bw_put(&bw, refreshMask, 8);
        bw_put(&bw, ref0, 3); bw_put(&bw, 0, 1);
        bw_put(&bw, ref1, 3); bw_put(&bw, 0, 1);
        bw_put(&bw, ref2, 3); bw_put(&bw, 0, 1);
        bw_put(&bw, 0, 1); bw_put(&bw, 0, 1); bw_put(&bw, 0, 1); /* explicit frame_size */
        bw_put(&bw, w - 1u, 16);
        bw_put(&bw, h - 1u, 16);
    }
    bw_put(&bw, 0, 1); /* render_and_frame_size_different = 0 */
    if (!keyFrame) {
        bw_put(&bw, 0, 1); /* allow_high_precision_mv */
        bw_put(&bw, 0, 1); /* is_filter_switchable */
        bw_put(&bw, 0, 2); /* filter */
    }
    bw_put(&bw, 0, 2); /* frame_context_idx */
    bw_put(&bw, 0, 6); /* lf level */
    bw_put(&bw, 0, 3); /* lf sharpness */
    bw_put(&bw, 0, 1); /* lf delta enabled */
    bw_put(&bw, 40, 8); /* base_q_idx */
    bw_put(&bw, 0, 1); bw_put(&bw, 0, 1); bw_put(&bw, 0, 1); /* delta_q */
    bw_put(&bw, 0, 1); /* segmentation_enabled */
    const unsigned sbCols = (w + 63u) / 64u;
    unsigned minC = 0, maxC = 0;
    while ((64u << minC) < sbCols) ++minC;
    while ((sbCols >> (maxC + 1u)) >= 4u) ++maxC;
    if (minC < maxC) bw_put(&bw, 0, 1);
    bw_put(&bw, 0, 1); /* tile_rows_log2 */
    bw_put(&bw, 2, 16); /* header_size_in_bytes = 2 */
    while (bw.bits & 7u) bw_put(&bw, 0, 1);
    bw_put(&bw, 0xaa, 8); bw_put(&bw, 0xbb, 8); bw_put(&bw, 0xcc, 8);
    const size_t bytes = bw.bits / 8;
    assert(bytes <= cap);
    memcpy(out, bw.data, bytes);
    return bytes;
}

static size_t build_av1_seq_payload(uint8_t *out, size_t cap, unsigned profile, unsigned bitDepth,
                                    bool subX, bool subY, bool filmGrain, uint32_t w, uint32_t h) {
    struct bit_writer bw = {0};
    bw_put(&bw, profile, 3);
    bw_put(&bw, 0, 1); /* still_picture */
    bw_put(&bw, 0, 1); /* reduced_still_picture_header */
    bw_put(&bw, 0, 1); /* timing_info_present_flag */
    bw_put(&bw, 0, 1); /* initial_display_delay_present_flag */
    bw_put(&bw, 0, 5); /* operating_points_cnt_minus_1 */
    bw_put(&bw, 0, 12); /* operating_point_idc[0] */
    bw_put(&bw, 8, 5); /* seq_level_idx = 4.0 */
    bw_put(&bw, 0, 1); /* seq_tier = 0 */
    bw_put(&bw, 13, 4); /* frame_width_bits_minus_1 */
    bw_put(&bw, 12, 4); /* frame_height_bits_minus_1 */
    bw_put(&bw, w - 1u, 14);
    bw_put(&bw, h - 1u, 13);
    bw_put(&bw, 0, 1); /* frame_id_numbers_present_flag */
    bw_put(&bw, 0, 1); /* use_128x128_superblock */
    bw_put(&bw, 0, 1); /* enable_filter_intra */
    bw_put(&bw, 0, 1); /* enable_intra_edge_filter */
    bw_put(&bw, 0, 1); /* enable_interintra_compound */
    bw_put(&bw, 0, 1); /* enable_masked_compound */
    bw_put(&bw, 0, 1); /* enable_warped_motion */
    bw_put(&bw, 0, 1); /* enable_dual_filter */
    bw_put(&bw, 1, 1); /* enable_order_hint */
    bw_put(&bw, 0, 1); /* enable_jnt_comp */
    bw_put(&bw, 0, 1); /* enable_ref_frame_mvs */
    bw_put(&bw, 1, 1); /* seq_choose_screen_content_tools */
    bw_put(&bw, 1, 1); /* seq_choose_integer_mv */
    bw_put(&bw, 7, 3); /* order_hint_bits_minus_1 */
    bw_put(&bw, 0, 1); /* enable_superres */
    bw_put(&bw, 0, 1); /* enable_cdef */
    bw_put(&bw, 0, 1); /* enable_restoration */
    /* color_config (AV1 spec 5.5.2) */
    const unsigned highBd = bitDepth >= 10 ? 1u : 0u;
    bw_put(&bw, highBd, 1);
    if (profile == 2 && highBd) bw_put(&bw, bitDepth == 12 ? 1u : 0u, 1);
    bw_put(&bw, 0, 1); /* mono_chrome = 0 */
    bw_put(&bw, 1, 1); /* color_description_present_flag = 1 */
    bw_put(&bw, 9, 8); /* BT.2020 primaries */
    bw_put(&bw, 16, 8); /* SMPTE 2084 PQ transfer */
    bw_put(&bw, 9, 8); /* BT.2020 NCL matrix */
    bw_put(&bw, 0, 1); /* color_range = limited */
    if (profile == 2 && bitDepth == 12) {
        bw_put(&bw, subX ? 1u : 0u, 1);
        if (subX) bw_put(&bw, subY ? 1u : 0u, 1);
    }
    if ((profile == 0) || (profile == 2 && bitDepth == 12 && subX && subY))
        bw_put(&bw, 0, 2); /* chroma_sample_position */
    bw_put(&bw, 0, 1); /* separate_uv_delta_q */
    bw_put(&bw, filmGrain ? 1u : 0u, 1);
    bw_rbsp_trailing(&bw);
    const size_t bytes = bw.bits / 8;
    assert(bytes <= cap);
    memcpy(out, bw.data, bytes);
    return bytes;
}

static size_t build_av1_grain_keyframe_obu(uint8_t *out, size_t cap, uint32_t w, uint32_t h, uint16_t seed) {
    struct bit_writer bw = {0};
    bw_put(&bw, 0, 1); /* show_existing_frame */
    bw_put(&bw, 0, 2); /* KEY */
    bw_put(&bw, 1, 1); /* show_frame */
    bw_put(&bw, 0, 1); /* disable_cdf_update */
    bw_put(&bw, 0, 1); /* allow_screen_content_tools */
    bw_put(&bw, 0, 1); /* frame_size_override_flag */
    bw_put(&bw, 0, 8); /* order_hint */
    bw_put(&bw, 0, 1); /* render_and_frame_size_different */
    bw_put(&bw, 0, 1); /* disable_frame_end_update_cdf */
    /* tiles: uniform 1x1 */
    bw_put(&bw, 1, 1);
    const unsigned across = (w + 63u) / 64u, down = (h + 63u) / 64u;
    if (across > 1) bw_put(&bw, 0, 1);
    if (down > 1) bw_put(&bw, 0, 1);
    /* quant + loop filter */
    bw_put(&bw, 100, 8);
    bw_put(&bw, 0, 1); bw_put(&bw, 0, 1); bw_put(&bw, 0, 1);
    bw_put(&bw, 0, 1); /* using_qmatrix */
    bw_put(&bw, 0, 1); /* segmentation_enabled */
    bw_put(&bw, 0, 1); /* delta_q_present */
    bw_put(&bw, 0, 6); bw_put(&bw, 0, 6); bw_put(&bw, 0, 3); bw_put(&bw, 0, 1);
    bw_put(&bw, 0, 1); /* tx_mode */
    bw_put(&bw, 0, 1); /* reduced_tx_set */
    /* film_grain_params: apply_grain = 1, 1 y point, chroma_scaling_from_luma = 1, ar_coeff_lag = 0 */
    bw_put(&bw, 1, 1); /* apply_grain */
    bw_put(&bw, seed, 16);
    bw_put(&bw, 1, 4); /* num_y_points = 1 */
    bw_put(&bw, 16, 8); bw_put(&bw, 32, 8);
    bw_put(&bw, 1, 1); /* chroma_scaling_from_luma = 1 */
    bw_put(&bw, 0, 2); /* grain_scaling_minus_8 */
    bw_put(&bw, 0, 2); /* ar_coeff_lag = 0 (luma=0, chroma=1) */
    bw_put(&bw, 128, 8); /* ar_coeffs_cb_plus_128[0] */
    bw_put(&bw, 128, 8); /* ar_coeffs_cr_plus_128[0] */
    bw_put(&bw, 0, 2); /* ar_coeff_shift_minus_6 */
    bw_put(&bw, 0, 2); /* grain_scale_shift */
    bw_put(&bw, 1, 1); /* overlap_flag */
    bw_put(&bw, 1, 1); /* clip_to_restricted_range */
    while (bw.bits & 7u) bw_put(&bw, 0, 1);
    bw_put(&bw, 0xaa, 8); bw_put(&bw, 0xbb, 8);
    const size_t pLen = bw.bits / 8;
    assert(pLen < 128 && pLen + 2 <= cap);
    out[0] = (6u << 3) | 0x02u; /* OBU_FRAME + has_size */
    out[1] = (uint8_t)pLen;
    memcpy(out + 2, bw.data, pLen);
    return pLen + 2;
}

static size_t build_hevc_sps_hdr(uint8_t *out, size_t cap, uint8_t primaries, uint8_t transfer,
                                 uint8_t matrix, uint32_t numUnits, uint32_t timeScale) {
    struct bit_writer w = {0};
    bw_put(&w, 0, 4); /* sps_video_parameter_set_id */
    bw_put(&w, 0, 3); /* sps_max_sub_layers_minus1 */
    bw_put(&w, 1, 1); /* sps_temporal_id_nesting_flag */
    /* profile_tier_level */
    bw_put(&w, 0, 2); bw_put(&w, 0, 1); bw_put(&w, 2, 5); /* Main 10 */
    bw_put(&w, 0x20000000u, 32);
    bw_put(&w, 0x80000000u, 32); bw_put(&w, 0, 16);
    bw_put(&w, 153, 8); /* level 5.1 */
    bw_ue(&w, 0); /* sps_id */
    bw_ue(&w, 1); /* 4:2:0 */
    bw_ue(&w, 3840);
    bw_ue(&w, 2160);
    bw_put(&w, 0, 1); /* conformance_window_flag */
    bw_ue(&w, 2); /* bit_depth_luma_minus8 = 2 (10-bit) */
    bw_ue(&w, 2); /* bit_depth_chroma_minus8 = 2 */
    bw_ue(&w, 4); /* log2_max_pic_order_cnt_lsb_minus4 */
    bw_put(&w, 0, 1);
    bw_ue(&w, 2); bw_ue(&w, 0); bw_ue(&w, 0);
    bw_ue(&w, 0); bw_ue(&w, 3); bw_ue(&w, 0); bw_ue(&w, 3); bw_ue(&w, 0); bw_ue(&w, 0);
    bw_put(&w, 0, 1); /* scaling_list_enabled */
    bw_put(&w, 0, 1); /* amp_enabled */
    bw_put(&w, 0, 1); /* sao_enabled */
    bw_put(&w, 0, 1); /* pcm_enabled */
    bw_ue(&w, 0); /* num_short_term_ref_pic_sets */
    bw_put(&w, 0, 1); /* long_term_ref_pics_present */
    bw_put(&w, 0, 1); /* sps_temporal_mvp_enabled */
    bw_put(&w, 0, 1); /* strong_intra_smoothing_enabled */
    bw_put(&w, 1, 1); /* vui_parameters_present_flag = 1 */
    bw_put(&w, 0, 1); /* aspect_ratio_info_present */
    bw_put(&w, 0, 1); /* overscan_info_present */
    bw_put(&w, 1, 1); /* video_signal_type_present_flag = 1 */
    bw_put(&w, 5, 3); /* video_format = unspecified */
    bw_put(&w, 0, 1); /* video_full_range_flag = 0 */
    bw_put(&w, 1, 1); /* colour_description_present_flag = 1 */
    bw_put(&w, primaries, 8);
    bw_put(&w, transfer, 8);
    bw_put(&w, matrix, 8);
    bw_put(&w, 0, 1); /* chroma_loc_info_present */
    bw_put(&w, 0, 1); /* neutral_chroma_indication */
    bw_put(&w, 0, 1); /* field_seq_flag */
    bw_put(&w, 0, 1); /* frame_field_info_present */
    bw_put(&w, 0, 1); /* default_display_window */
    bw_put(&w, 1, 1); /* vui_timing_info_present_flag = 1 */
    bw_put(&w, numUnits, 32);
    bw_put(&w, timeScale, 32);
    bw_put(&w, 0, 1); /* poc_proportional */
    bw_put(&w, 0, 1); /* hrd_parameters_present */
    bw_put(&w, 0, 1); /* bitstream_restriction */
    bw_put(&w, 0, 1); /* sps_extension_flag */
    bw_rbsp_trailing(&w);
    const uint8_t hdr[2] = { 0x42, 0x01 };
    return rbsp_to_ebsp(w.data, w.bits / 8, out, cap, hdr, sizeof(hdr));
}

static void test_edge_cases_and_telemetry(void) {
    mock_init();
    atomic_store(&mockOwnerRefs, 0);

    /* 1. Zero-copy IOSurface (420v/420f/x420/xf20) + Portrait (height > pitch) with 256-byte row alignment. */
    struct garnet_vt_device owner;
    assert(garnet_vt_acquire_device(&owner, NULL, mk_inst_proc, VK_QUEUE_VIDEO_DECODE_BIT_KHR, true) == VK_SUCCESS);
    struct garnet_vt_import_device imports;
    init_mock_imports(&owner.handles, &imports);

    const struct {
        uint32_t fourcc;
        uint32_t width;
        uint32_t height;
        uint32_t elemBytes;
    } cases[] = {
        { '420v', 1080, 1920, 1 }, /* portrait NV12: pitch=1280 < height=1920 */
        { '420f',  720, 1280, 1 }, /* portrait full-range NV12: pitch=768 < height=1280 */
        { '420v',  256, 2048, 1 }, /* extreme portrait: height = 8 * pitch */
        { 'x420',  256, 2048, 2 }, /* portrait 10-bit P010: pitch=512 < height=2048 */
        { 'xf20', 1080, 3840, 2 }, /* tall portrait 10-bit full-range: pitch=2304 < height=3840 */
        { 'x420', 3840, 2160, 2 }, /* 4K landscape P010 */
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const VkFormat fmt = garnet_vt_surface_format(cases[i].fourcc);
        assert(fmt != VK_FORMAT_UNDEFINED);
        const uint32_t pitch = garnet_vt_packed_surface_pitch(cases[i].width, cases[i].elemBytes, 256u);
        assert(pitch >= cases[i].width * cases[i].elemBytes && (pitch % 256u) == 0);
        if (i < 5) assert(cases[i].height > pitch); /* portrait height > pitch */
        const uint64_t yBytes = (uint64_t)pitch * cases[i].height;
        const uint64_t uvOffset = (yBytes + 4095ull) & ~4095ull;
        const uint32_t uvHeight = (cases[i].height + 1u) / 2u;
        const uint64_t totalBytes = uvOffset + (uint64_t)pitch * uvHeight;
        const uint64_t alignedBytes = garnet_vt_import_size(totalBytes, 4096);
        assert(alignedBytes > 0);
        void *backing = NULL;
        assert(posix_memalign(&backing, 4096, (size_t)alignedBytes) == 0);
        const struct garnet_vt_surface surf = {
            .id = (uint32_t)(900 + i),
            .base = (uintptr_t)backing,
            .owner = backing,
            .layout = {
                .format = fmt, .width = cases[i].width, .height = cases[i].height,
                .bytes = totalBytes, .offset = {0, uvOffset}, .pitch = {pitch, pitch},
            },
        };
        uint64_t importBytes = 0;
        VkBufferImageCopy copies[2] = {0};
        uint32_t copyCount = 0;
        assert(garnet_vt_whole_surface_copies(&surf.layout, 4096, &importBytes, copies, &copyCount));
        assert(copyCount == 2 && importBytes == alignedBytes);
        assert(copies[0].bufferRowLength == pitch / cases[i].elemBytes &&
               copies[0].imageExtent.width == cases[i].width &&
               copies[0].imageExtent.height == cases[i].height);
        assert(copies[1].bufferOffset == uvOffset &&
               copies[1].imageExtent.width == (cases[i].width + 1u) / 2u &&
               copies[1].imageExtent.height == uvHeight);

        /* Unsubmitted (aborted) direct transfer must NOT bump surface seed, only release ref. */
        atomic_store(&mockWriteLocks, 0);
        atomic_store(&mockWriteUnlocks, 0);
        struct garnet_vt_frame frame = {0};
        assert(garnet_vt_prepare_frame(&imports, &surf, (VkImage)(uintptr_t)33,
                                       (VkCommandBuffer)(uintptr_t)44, true, &frame) == VK_SUCCESS);
        assert(!frame.transfers.usesStaging && imports.stagingFallbacks == 0);
        assert(garnet_vt_retire_frame(&imports, &frame, 0) == VK_SUCCESS);
        assert(atomic_load(&mockWriteLocks) == 0 && atomic_load(&mockWriteUnlocks) == 0);

        /* Completed direct transfer (transferSubmitted=true) must lock/unlock writable once to bump IOSurface seed. */
        assert(garnet_vt_prepare_frame(&imports, &surf, (VkImage)(uintptr_t)33,
                                       (VkCommandBuffer)(uintptr_t)44, true, &frame) == VK_SUCCESS);
        assert(!frame.transfers.usesStaging && imports.stagingFallbacks == 0);
        frame.transferSubmitted = true;
        assert(garnet_vt_retire_frame(&imports, &frame, 0) == VK_SUCCESS);
        assert(atomic_load(&mockWriteLocks) == 1 && atomic_load(&mockWriteUnlocks) == 1);
        assert(garnet_vt_import_purge(&imports));
        free(backing);
    }
    pthread_mutex_destroy(&imports.lock);
    assert(atomic_load(&mockOwnerRefs) == 0);

    /* 2. VP9 spatial SVC >2x reference scaling fails closed -> MalfunctionErr. */
    uint8_t kf[128], inter[128];
    const size_t kfLen = build_vp9_frame(kf, sizeof(kf), true, 640, 360, 0xff, 0, 0, 0);
    struct garnet_vt_vp9_dpb vp9Dpb = {0};
    struct garnet_vt_vp9_frame vp9Kf;
    assert(garnet_vt_vp9_frame_init(&vp9Kf, kf, kfLen, NULL, NULL) == VK_SUCCESS);
    vp9Kf.slot = 0;
    garnet_vt_commit_vp9(&vp9Dpb, &vp9Kf);

    /* 2x upscale (1280x720 from 640x360) and 0.5x downscale (320x180 from 640x360) are supported. */
    struct garnet_vt_vp9_tu_result vp9Sum = {0};
    size_t interLen = build_vp9_frame(inter, sizeof(inter), false, 1280, 720, 1, 0, 0, 0);
    assert(garnet_vt_inspect_vp9_tu(inter, interLen, (VkExtent2D){1920, 1080}, 8, false, &vp9Dpb, &vp9Sum) == VK_SUCCESS);
    interLen = build_vp9_frame(inter, sizeof(inter), false, 320, 180, 1, 0, 0, 0);
    assert(garnet_vt_inspect_vp9_tu(inter, interLen, (VkExtent2D){1920, 1080}, 8, false, &vp9Dpb, &vp9Sum) == VK_SUCCESS);

    /* >2x upscale (1920x1080 = 3x, and 1282x720 > 2x width) fails closed with LAYOUT_NOT_SUPPORTED -> MalfunctionErr. */
    interLen = build_vp9_frame(inter, sizeof(inter), false, 1920, 1080, 1, 0, 0, 0);
    VkResult svcRes = garnet_vt_inspect_vp9_tu(inter, interLen, (VkExtent2D){1920, 1080}, 8, false, &vp9Dpb, &vp9Sum);
    assert(svcRes == VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR);
    assert(garnet_vt_decode_error_status(svcRes, VK_SUCCESS, false, false) == GARNET_VT_STATUS_MALFUNCTION);

    interLen = build_vp9_frame(inter, sizeof(inter), false, 1282, 720, 1, 0, 0, 0);
    svcRes = garnet_vt_inspect_vp9_tu(inter, interLen, (VkExtent2D){1920, 1080}, 8, false, &vp9Dpb, &vp9Sum);
    assert(svcRes == VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR);

    /* >2x downscale (256x144 = 2.5x down from 640x360) also fails closed -> MalfunctionErr. */
    interLen = build_vp9_frame(inter, sizeof(inter), false, 256, 144, 1, 0, 0, 0);
    svcRes = garnet_vt_inspect_vp9_tu(inter, interLen, (VkExtent2D){1920, 1080}, 8, false, &vp9Dpb, &vp9Sum);
    assert(svcRes == VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR);
    assert(garnet_vt_decode_error_status(svcRes, VK_SUCCESS, false, false) == GARNET_VT_STATUS_MALFUNCTION);

    /* 3. AV1 10-bit & 12-bit + film grain path. */
    uint8_t seqPayload[128], av1c[128];
    struct garnet_vt_av1_parameters av1Params;

    /* AV1 10-bit Main + film grain + BT.2020 PQ. */
    size_t seqLen = build_av1_seq_payload(seqPayload, sizeof(seqPayload), 0, 10, true, true, true, 320, 180);
    av1c[0] = 0x81; av1c[1] = 0x08; av1c[2] = 0x4c; av1c[3] = 0x00;
    av1c[4] = (1u << 3) | 0x02u; av1c[5] = (uint8_t)seqLen;
    memcpy(av1c + 6, seqPayload, seqLen);
    assert(garnet_vt_av1_config(&av1Params, av1c, 6 + seqLen) == VK_SUCCESS);
    assert(av1Params.color.BitDepth == 10 && av1Params.sequence.flags.film_grain_params_present &&
           av1Params.color.color_primaries == STD_VIDEO_AV1_COLOR_PRIMARIES_BT_2020 &&
           av1Params.color.transfer_characteristics == STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_SMPTE_2084);

    /* AV1 12-bit Professional 4:2:0 + film grain. */
    seqLen = build_av1_seq_payload(seqPayload, sizeof(seqPayload), 2, 12, true, true, true, 320, 180);
    av1c[0] = 0x81; av1c[1] = (2u << 5) | 0x08u; av1c[2] = 0x6cu; av1c[3] = 0x00;
    av1c[4] = (1u << 3) | 0x02u; av1c[5] = (uint8_t)seqLen;
    memcpy(av1c + 6, seqPayload, seqLen);
    assert(garnet_vt_av1_config(&av1Params, av1c, 6 + seqLen) == VK_SUCCESS);
    assert(av1Params.sequence.seq_profile == STD_VIDEO_AV1_PROFILE_PROFESSIONAL &&
           av1Params.color.BitDepth == 12 && av1Params.sequence.flags.film_grain_params_present);

    /* AV1 12-bit 4:2:2 rejected fail-closed. */
    uint8_t seq422[128];
    const size_t seq422Len = build_av1_seq_payload(seq422, sizeof(seq422), 2, 12, true, false, false, 320, 180);
    struct garnet_vt_av1_parameters badParams;
    assert(garnet_vt_av1_parse_sequence(&badParams, seq422, seq422Len) == VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR);

    /* Profile + session creation for AV1 12-bit + film grain. */
    struct garnet_vt_profile av1Prof12;
    assert(garnet_vt_init_profile(&av1Prof12, 'av01', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                  VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 12,
                                  STD_VIDEO_H264_PROFILE_IDC_INVALID, false) == VK_SUCCESS);
    assert(av1Prof12.codec.decodeAV1.stdProfile == STD_VIDEO_AV1_PROFILE_PROFESSIONAL &&
           av1Prof12.info.lumaBitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR);
    /* Non-AV1 12-bit stays rejected. */
    assert(garnet_vt_init_profile(&av1Prof12, 'hvc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                  VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 12,
                                  STD_VIDEO_H264_PROFILE_IDC_INVALID, false) == VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR);

    struct garnet_vt_session av1Sess12 = {0};
    assert(garnet_vt_av1_decode_session(&owner.handles, &av1Params, &av1Sess12) == VK_SUCCESS);
    assert(av1Sess12.bitDepth == 12 && av1Sess12.pictureFormat == VK_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16);

    /* Record 12-bit AV1 keyframe with film grain: separates ungrained DPB slot from grained mirror slot. */
    uint8_t grainTu[256];
    const size_t grainTuLen = build_av1_grain_keyframe_obu(grainTu, sizeof(grainTu), 320, 180, 0x1234);
    struct garnet_vt_av1_dpb av1Dpb = {0};
    struct garnet_vt_av1_tu_result av1Sum = {0};
    assert(garnet_vt_inspect_av1_tu(&av1Params, grainTu, grainTuLen, (VkExtent2D){320, 180}, &av1Dpb, &av1Sum) == VK_SUCCESS);
    assert(av1Sum.hasOutput && av1Sum.outputIsMirror && av1Sum.outputMirrorIndex >= 0 && av1Sum.mirrorAllocMask != 0);
    garnet_vt_destroy_session(&owner.handles, &av1Sess12);

    /* When hardware does NOT advertise 12-bit format, av1_decode_session fails cleanly -> SW fallback. */
    atomic_store(&m.offer12BitFormat, false);
    assert(garnet_vt_av1_decode_session(&owner.handles, &av1Params, &av1Sess12) == VK_ERROR_FORMAT_NOT_SUPPORTED);
    atomic_store(&m.offer12BitFormat, true);

    /* 4. HEVC VUI BT.2020 PQ (16) and HLG (18) + timing info preservation. */
    const uint8_t vps[] = {0x40, 1, 0x0c, 1, 0xff, 0xff, 2, 0x20, 0, 0, 3, 0, 0x90, 0, 0, 3, 0, 0, 3, 0, 0x1e, 0x92, 0x80, 0x90};
    const uint8_t pps[] = {0x44, 1, 0xc1, 0x72, 0xb4, 0x22, 0x40};
    uint8_t spsPq[256], spsHlg[256];
    const size_t spsPqLen = build_hevc_sps_hdr(spsPq, sizeof(spsPq), 9, 16, 9, 1001, 24000);
    const size_t spsHlgLen = build_hevc_sps_hdr(spsHlg, sizeof(spsHlg), 9, 18, 9, 1, 60);
    const uint8_t *nalsPq[3] = { vps, spsPq, pps };
    const size_t sizesPq[3] = { sizeof(vps), spsPqLen, sizeof(pps) };
    struct garnet_vt_h265_parameters h265Pq;
    assert(garnet_vt_h265_parameters_init(&h265Pq, nalsPq, sizesPq) == VK_SUCCESS);
    assert(h265Pq.colorDescriptionPresent && h265Pq.colourPrimaries == 9 &&
           h265Pq.transferCharacteristics == 16 && h265Pq.matrixCoeffs == 9 &&
           h265Pq.vuiNumUnitsInTick == 1001 && h265Pq.vuiTimeScale == 24000);
    const uint8_t *nalsHlg[3] = { vps, spsHlg, pps };
    const size_t sizesHlg[3] = { sizeof(vps), spsHlgLen, sizeof(pps) };
    struct garnet_vt_h265_parameters h265Hlg;
    assert(garnet_vt_h265_parameters_init(&h265Hlg, nalsHlg, sizesHlg) == VK_SUCCESS);
    assert(h265Hlg.colorDescriptionPresent && h265Hlg.colourPrimaries == 9 &&
           h265Hlg.transferCharacteristics == 18 && h265Hlg.matrixCoeffs == 9 &&
           h265Hlg.vuiNumUnitsInTick == 1 && h265Hlg.vuiTimeScale == 60);

    /* 5. Slow-frame telemetry measured against stream frame duration (1/fps), not hardcoded 16.7ms. */
    const uint64_t dur24 = garnet_vt_frame_budget_ns(1001, 24000);
    assert(dur24 >= 41700000ull && dur24 <= 41720000ull);
    struct garnet_vt_telemetry tel;
    garnet_vt_telemetry_init(&tel, dur24);
    assert(!garnet_vt_telemetry_record(&tel, 25000000ull)); /* 25 ms < 41.7 ms -> NOT slow at 24 fps */
    assert(garnet_vt_telemetry_record(&tel, 45000000ull));  /* 45 ms > 41.7 ms -> slow */
    assert(tel.totalFrames == 2 && tel.slowFrames == 1 && tel.maxDecodeNs == 45000000ull);

    const uint64_t dur120 = garnet_vt_frame_budget_from_fps_ns(120, 1);
    assert(dur120 >= 8330000ull && dur120 <= 8340000ull);
    garnet_vt_telemetry_init(&tel, dur120);
    assert(!garnet_vt_telemetry_record(&tel, 6000000ull));  /* 6 ms < 8.33 ms -> NOT slow */
    assert(garnet_vt_telemetry_record(&tel, 10000000ull));  /* 10 ms > 8.33 ms -> slow at 120 fps */
    assert(tel.totalFrames == 2 && tel.slowFrames == 1);
    assert(garnet_vt_frame_budget_ns(0, 0) == GARNET_VT_DEFAULT_FRAME_DUR_NS);

    garnet_vt_release_device(&owner);
    assert(atomic_load(&m.liveSessions) == 0 && atomic_load(&m.liveParams) == 0 &&
           atomic_load(&m.liveMemories) == 0 && atomic_load(&m.destroyedDevices) == 1);
}

/* ---------- 5. Shared C Engine Interface (H.264/HEVC Decode + H.264 Encode) ---------- */

static const uint8_t g_h264Sps[] = {
    0x67, 0x64, 0x00, 0x0d, 0xac, 0xd9, 0x41, 0x41, 0x9f, 0x9f, 0x01, 0x10, 0x00,
    0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03, 0x03, 0xc0, 0xf1, 0x42, 0x99, 0x60
};
static const uint8_t g_h264Pps[] = { 0x68, 0xeb, 0xe3, 0xcb, 0x22, 0xc0 };
static const uint8_t g_h264Idr[] = {
    0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x00, 0x27, 0xff, 0xfe, 0xf5,
    0xb1, 0x7c, 0x0a, 0x6a, 0xe9, 0xea, 0x8a, 0x0c, 0xe8, 0x32, 0x2e, 0xe1,
    0x97, 0x24, 0xc9, 0xae, 0xb6, 0x22, 0xe2, 0x6d, 0x00, 0xc0, 0x00, 0x45,
    0xc7, 0x37, 0x2a, 0x58, 0xa1, 0x9a, 0x85, 0x36, 0xa8, 0x05, 0xc4, 0x00,
    0x00, 0xc5, 0x8a, 0xe0, 0x09, 0x5c, 0x16, 0x52, 0x08, 0x0e, 0xc9
};

struct heic_tile_worker_arg {
    struct garnet_vt_device *dev;
    uint32_t tileIdx;
    const uint8_t *annexB;
    size_t annexBLen;
};

static void *heic_tile_worker(void *arg) {
    const struct heic_tile_worker_arg *w = arg;
    const struct garnet_vt_decode_config cfg = {
        .fourcc = 'avc1',
        .width = 320, .height = 180, .bitDepth = 8,
        .surfaceOps = make_surface_ops(),
        .frameBudgetNs = garnet_vt_frame_budget_from_fps_ns(60, 1),
    };
    struct garnet_vt_decode_engine *eng = NULL;
    assert(garnet_vt_decode_engine_create(w->dev, &cfg, &eng) == VK_SUCCESS);

    void *backing = NULL;
    assert(posix_memalign(&backing, 4096, 256u * 512u) == 0);
    const struct garnet_vt_surface surf = {
        .id = 1200u + w->tileIdx,
        .base = (uintptr_t)backing,
        .owner = backing,
        .layout = {
            .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
            .width = 320, .height = 180, .bytes = 512u * 270u,
            .offset = {0, 512u * 180u}, .pitch = {512, 512},
        },
    };
    const struct garnet_vt_decode_submit sub = {
        .bitstream = w->annexB,
        .bitstreamBytes = w->annexBLen,
        .outputSurface = &surf,
    };
    for (unsigned k = 0; k < 6; ++k) {
        uint64_t fence = 0;
        assert(garnet_vt_decode_engine_submit(eng, &sub, &fence) == VK_SUCCESS && fence > 0);
        enum garnet_vt_fence_status st = GARNET_VT_FENCE_PENDING;
        assert(garnet_vt_decode_engine_query_fence(eng, fence, true, GARNET_VT_DEFAULT_TIMEOUT_NS, &st) == VK_SUCCESS);
        assert(st == GARNET_VT_FENCE_COMPLETE);
    }
    assert(garnet_vt_decode_engine_flush(eng, GARNET_VT_DEFAULT_TIMEOUT_NS) == VK_SUCCESS);
    garnet_vt_decode_engine_destroy(eng);
    free(backing);
    return NULL;
}

static const uint8_t g_hevcVps[] = {
    0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x40, 0x00, 0x00, 0x03, 0x00,
    0xb0, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0x13, 0x02, 0x40,
};
static const uint8_t g_hevcSps[] = {
    0x42, 0x01, 0x01, 0x01, 0x40, 0x00, 0x00, 0x03, 0x00, 0xb0, 0x00, 0x00,
    0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0xa0, 0x0a, 0x08, 0x0b, 0x16, 0x51,
    0x39, 0x24, 0x6d, 0x12, 0xf6, 0x01, 0x0a, 0x24,
};
static const uint8_t g_hevcPps[] = {
    0x44, 0x01, 0xc0, 0x71, 0x81, 0x12,
};
static const uint8_t g_hevcIdr[] = {
    0x26, 0x01, 0xae,
};

static size_t append_annexb(uint8_t *out, size_t pos, const uint8_t *nal, size_t len) {
    static const uint8_t sc[4] = {0, 0, 0, 1};
    memcpy(out + pos, sc, sizeof(sc));
    memcpy(out + pos + sizeof(sc), nal, len);
    return pos + sizeof(sc) + len;
}

/* The VA/GVA engine must not treat enhancement-layer or reserved HEVC NAL units as parameter sets or slices. */
static void test_engine_ignores_hevc_extension_nals(void) {
    mock_init();
    atomic_store(&mockOwnerRefs, 0);
    struct garnet_vt_shared_device *sharedDec = NULL;
    assert(garnet_vt_acquire_shared_device(VK_QUEUE_VIDEO_DECODE_BIT_KHR, true, NULL, mk_inst_proc, &sharedDec) ==
           VK_SUCCESS);
    struct garnet_vt_device *decDev = garnet_vt_shared_device_get(sharedDec);
    static const uint8_t layerSps[] = {0x42, 0x09, 0x5a, 0x5a};
    static const uint8_t layerSlice[] = {0x26, 0x09, 0x5a, 0x5a};
    static const uint8_t reservedSlice[] = {22u << 1, 0x01, 0x5a, 0x5a};
    uint8_t annexB[256];
    size_t len = append_annexb(annexB, 0, g_hevcVps, sizeof(g_hevcVps));
    len = append_annexb(annexB, len, g_hevcSps, sizeof(g_hevcSps));
    len = append_annexb(annexB, len, layerSps, sizeof(layerSps));
    len = append_annexb(annexB, len, g_hevcPps, sizeof(g_hevcPps));
    len = append_annexb(annexB, len, g_hevcIdr, sizeof(g_hevcIdr));
    len = append_annexb(annexB, len, reservedSlice, sizeof(reservedSlice));
    len = append_annexb(annexB, len, layerSlice, sizeof(layerSlice));

    const struct garnet_vt_decode_config cfg = {
        .fourcc = 'hvc1', .width = 320, .height = 176, .bitDepth = 8, .surfaceOps = make_surface_ops(),
    };
    struct garnet_vt_decode_engine *eng = NULL;
    assert(garnet_vt_decode_engine_create(decDev, &cfg, &eng) == VK_SUCCESS);
    void *backing = NULL;
    assert(posix_memalign(&backing, 4096, 512u * 300u) == 0);
    const struct garnet_vt_surface surf = {
        .id = 2101, .base = (uintptr_t)backing, .owner = backing,
        .layout = { .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, .width = 320, .height = 176,
                    .bytes = 512u * 270u, .offset = {0, 512u * 180u}, .pitch = {512, 512} },
    };
    const struct garnet_vt_decode_submit req = {.bitstream = annexB, .bitstreamBytes = len, .outputSurface = &surf};
    uint64_t fence = 0;
    const VkResult submitted = garnet_vt_decode_engine_submit(eng, &req, &fence);
    assert(submitted == VK_SUCCESS && fence > 0);
    assert(garnet_vt_decode_engine_flush(eng, GARNET_VT_DEFAULT_TIMEOUT_NS) == VK_SUCCESS);
    garnet_vt_decode_engine_destroy(eng);
    free(backing);
    garnet_vt_release_shared_device(sharedDec);
}

/* One access unit of a 320x176 Main stream: parameter sets if ppsId >= 0, then an IDR or P slice. */
static size_t build_h264_unit(uint8_t *out, size_t capacity, unsigned maxRefs, int ppsId, int qp,
                              unsigned slicePps, unsigned frameNum) {
    uint8_t rbsp[64];
    struct vcn5_rbsp_writer w;
    size_t len = 0;
    if (ppsId >= 0) {
        rw_init(&w, rbsp, sizeof(rbsp));
        rw_put_bits(&w, 77, 8);
        rw_put_bits(&w, 0, 8);
        rw_put_bits(&w, 30, 8);
        rw_put_ue(&w, 0);
        rw_put_ue(&w, 0); /* log2_max_frame_num_minus4 */
        rw_put_ue(&w, 2); /* pic_order_cnt_type */
        rw_put_ue(&w, maxRefs);
        rw_put_bits(&w, 0, 1);
        rw_put_ue(&w, 19);
        rw_put_ue(&w, 10);
        rw_put_bits(&w, 1, 1); /* frame_mbs_only_flag */
        rw_put_bits(&w, 1, 1);
        rw_put_bits(&w, 0, 2); /* no cropping, no VUI */
        rw_trailing_bits(&w);
        const uint8_t spsHeader = 0x67, ppsHeader = 0x68;
        len += rw_emit_annex_b_nal(&spsHeader, 1, &w, out + len, capacity - len);
        rw_init(&w, rbsp, sizeof(rbsp));
        rw_put_ue(&w, (uint32_t)ppsId);
        rw_put_ue(&w, 0);
        rw_put_bits(&w, 0, 2);
        rw_put_ue(&w, 0);
        rw_put_ue(&w, 0);
        rw_put_ue(&w, 0);
        rw_put_bits(&w, 0, 3);
        rw_put_se(&w, qp);
        rw_put_se(&w, 0);
        rw_put_se(&w, 0);
        rw_put_bits(&w, 0, 3);
        rw_trailing_bits(&w);
        len += rw_emit_annex_b_nal(&ppsHeader, 1, &w, out + len, capacity - len);
    }
    const uint8_t sliceHeader = frameNum ? 0x61 : 0x65;
    rw_init(&w, rbsp, sizeof(rbsp));
    rw_put_ue(&w, 0);
    rw_put_ue(&w, frameNum ? 0 : 2);
    rw_put_ue(&w, slicePps);
    rw_put_bits(&w, frameNum, 4);
    if (!frameNum) rw_put_ue(&w, 0);
    rw_put_bits(&w, 0, 2); /* P: no override, no reordering. IDR: the two marking flags. */
    if (frameNum) rw_put_bits(&w, 0, 1); /* sliding window */
    rw_put_bits(&w, 0x5a5a5a, 24);
    rw_trailing_bits(&w);
    return len + rw_emit_annex_b_nal(&sliceHeader, 1, &w, out + len, capacity - len);
}

/* A stream may bring a new PPS at any picture. The pictures after it still use the earlier references. */
static void test_engine_keeps_references_across_new_pps(void) {
    mock_init();
    atomic_store(&mockOwnerRefs, 0);
    struct garnet_vt_shared_device *shared = NULL;
    assert(garnet_vt_acquire_shared_device(VK_QUEUE_VIDEO_DECODE_BIT_KHR, true, NULL, mk_inst_proc, &shared) ==
           VK_SUCCESS);
    const struct garnet_vt_decode_config cfg = {
        .fourcc = 'avc1', .width = 320, .height = 176, .bitDepth = 8, .surfaceOps = make_surface_ops(),
    };
    struct garnet_vt_decode_engine *eng = NULL;
    assert(garnet_vt_decode_engine_create(garnet_vt_shared_device_get(shared), &cfg, &eng) == VK_SUCCESS);
    void *backing = NULL;
    assert(posix_memalign(&backing, 4096, 512u * 300u) == 0);
    const struct garnet_vt_surface surf = {
        .id = 2102, .base = (uintptr_t)backing, .owner = backing,
        .layout = { .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, .width = 320, .height = 176,
                    .bytes = 512u * 270u, .offset = {0, 512u * 180u}, .pitch = {512, 512} },
    };
    const struct { unsigned maxRefs; int ppsId, qp; unsigned slicePps, frameNum, references; } units[] = {
        { 4, 0, 0, 0, 0, 0 },  /* IDR */
        { 4, -1, 0, 0, 1, 1 }, /* P without parameter sets */
        { 4, 0, 5, 0, 2, 2 },  /* the same PPS id with other contents */
        { 4, 3, 7, 3, 3, 3 },  /* a second PPS id */
        { 4, 0, 5, 0, 4, 4 },  /* back to the first one */
        { 2, 0, 5, 0, 0, 0 },  /* a new SPS starts over */
    };
    uint64_t last = 0;
    for (size_t i = 0; i < sizeof(units) / sizeof(units[0]); ++i) {
        uint8_t unit[256];
        const struct garnet_vt_decode_submit req = {
            .bitstream = unit, .outputSurface = &surf,
            .bitstreamBytes = build_h264_unit(unit, sizeof(unit), units[i].maxRefs, units[i].ppsId, units[i].qp,
                                              units[i].slicePps, units[i].frameNum),
        };
        uint64_t fence = 0;
        const VkResult submitted = garnet_vt_decode_engine_submit(eng, &req, &fence);
        assert(submitted == VK_SUCCESS && fence > last);
        assert(m.lastDecodeRefCount == units[i].references);
        assert(atomic_load(&m.liveSessions) == 1 && atomic_load(&m.liveParams) == 1);
        last = fence;
    }
    assert(garnet_vt_decode_engine_flush(eng, GARNET_VT_DEFAULT_TIMEOUT_NS) == VK_SUCCESS);
    garnet_vt_decode_engine_destroy(eng);
    free(backing);
    garnet_vt_release_shared_device(shared);
}

static void test_shared_va_gva_engine(void) {
    mock_init();
    atomic_store(&mockOwnerRefs, 0);

    /* Build combined Annex B IDR containing in-band SPS + PPS + IDR slice. */
    uint8_t annexB[256];
    size_t len = 0;
    const uint8_t sc[4] = {0, 0, 0, 1};
    memcpy(annexB + len, sc, 4); len += 4;
    memcpy(annexB + len, g_h264Sps, sizeof(g_h264Sps)); len += sizeof(g_h264Sps);
    memcpy(annexB + len, sc, 4); len += 4;
    memcpy(annexB + len, g_h264Pps, sizeof(g_h264Pps)); len += sizeof(g_h264Pps);
    memcpy(annexB + len, g_h264Idr, sizeof(g_h264Idr)); len += sizeof(g_h264Idr);

    struct garnet_vt_shared_device *sharedDec = NULL;
    assert(garnet_vt_acquire_shared_device(VK_QUEUE_VIDEO_DECODE_BIT_KHR, true, NULL, mk_inst_proc, &sharedDec) ==
           VK_SUCCESS);
    struct garnet_vt_device *decDev = garnet_vt_shared_device_get(sharedDec);
    /* Manual timeline: submit 2 async decode frames, verify PENDING -> COMPLETE transitions. */
    atomic_store(&m.manualTimeline, true);
    const struct garnet_vt_decode_config decCfg = {
        .fourcc = 'avc1', .width = 320, .height = 180, .bitDepth = 8,
        .surfaceOps = make_surface_ops(),
    };
    struct garnet_vt_decode_engine *dec = NULL;
    assert(garnet_vt_decode_engine_create(decDev, &decCfg, &dec) == VK_SUCCESS);
    void *decBacking = NULL;
    assert(posix_memalign(&decBacking, 4096, 512u * 300u) == 0);
    const struct garnet_vt_surface decSurf = {
        .id = 2001, .base = (uintptr_t)decBacking, .owner = decBacking,
        .layout = { .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, .width = 320, .height = 180,
                    .bytes = 512u * 270u, .offset = {0, 512u * 180u}, .pitch = {512, 512} },
    };
    const struct garnet_vt_decode_submit decReq = {
        .bitstream = annexB, .bitstreamBytes = len, .outputSurface = &decSurf,
    };
    uint64_t f1 = 0, f2 = 0;
    assert(garnet_vt_decode_engine_submit(dec, &decReq, &f1) == VK_SUCCESS && f1 > 0);
    const uintptr_t sem1 = atomic_load(&m.lastSignaledSem);
    assert(garnet_vt_decode_engine_submit(dec, &decReq, &f2) == VK_SUCCESS && f2 > f1);
    const uintptr_t sem2 = atomic_load(&m.lastSignaledSem);
    assert(sem1 != 0 && sem2 != 0 && sem1 != sem2);
    enum garnet_vt_fence_status st = GARNET_VT_FENCE_COMPLETE;
    assert(garnet_vt_decode_engine_query_fence(dec, f1, false, 0, &st) == VK_SUCCESS && st == GARNET_VT_FENCE_PENDING);
    atomic_store(&m.completedSingleSem, sem1);
    atomic_store(&m.completedSingleVal, 2);
    assert(garnet_vt_decode_engine_query_fence(dec, f1, false, 0, &st) == VK_SUCCESS && st == GARNET_VT_FENCE_COMPLETE);
    assert(garnet_vt_decode_engine_query_fence(dec, f2, false, 0, &st) == VK_SUCCESS && st == GARNET_VT_FENCE_PENDING);
    atomic_store(&m.completedTimeline, UINT64_MAX);
    assert(garnet_vt_decode_engine_query_fence(dec, f2, true, GARNET_VT_DEFAULT_TIMEOUT_NS, &st) == VK_SUCCESS &&
           st == GARNET_VT_FENCE_COMPLETE);
    assert(garnet_vt_decode_engine_flush(dec, GARNET_VT_DEFAULT_TIMEOUT_NS) == VK_SUCCESS);
    garnet_vt_decode_engine_destroy(dec);
    free(decBacking);

    /* Concurrent 4-context decode stress on shared device (mirrors concurrent HEIC tiles). */
    atomic_store(&m.manualTimeline, false);
    pthread_t workers[4];
    struct heic_tile_worker_arg wargs[4];
    for (unsigned t = 0; t < 4; ++t) {
        wargs[t] = (struct heic_tile_worker_arg){ .dev = decDev, .tileIdx = t, .annexB = annexB, .annexBLen = len };
        assert(pthread_create(&workers[t], NULL, heic_tile_worker, &wargs[t]) == 0);
    }
    for (unsigned t = 0; t < 4; ++t) assert(pthread_join(workers[t], NULL) == 0);
    assert(!atomic_load(&m.raceDetected));
    garnet_vt_release_shared_device(sharedDec);

    /* Shared H.264 encode engine round-trip with 3-slot pipelining & feedback query. */
    struct garnet_vt_shared_device *sharedEnc = NULL;
    assert(garnet_vt_acquire_shared_device(VK_QUEUE_VIDEO_ENCODE_BIT_KHR, true, NULL, mk_inst_proc, &sharedEnc) ==
           VK_SUCCESS);
    struct garnet_vt_device *encDev = garnet_vt_shared_device_get(sharedEnc);
    const struct garnet_vt_encode_config encCfg = {
        .fourcc = 'avc1', .width = 320, .height = 180, .bitDepth = 8,
        .inputFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
        .fpsNumerator = 60, .fpsDenominator = 1, .qp = 24,
        .surfaceOps = make_surface_ops(),
    };
    struct garnet_vt_encode_engine *enc = NULL;
    assert(garnet_vt_encode_engine_create(encDev, &encCfg, &enc) == VK_SUCCESS);
    void *encBacking = NULL;
    assert(posix_memalign(&encBacking, 4096, 512u * 300u) == 0);
    const struct garnet_vt_surface encSurf = {
        .id = 3001, .base = (uintptr_t)encBacking, .owner = encBacking,
        .layout = { .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, .width = 320, .height = 180,
                    .bytes = 512u * 270u, .offset = {0, 512u * 180u}, .pitch = {512, 512} },
    };
    uint8_t outBs[3][128];
    uint64_t encFences[3] = {0};
    for (unsigned f = 0; f < 3; ++f) {
        const struct garnet_vt_encode_submit sub = {
            .inputSurface = &encSurf,
            .forceKeyframe = (f == 0),
            .outBitstream = outBs[f],
            .outBitstreamCapacity = sizeof(outBs[f]),
        };
        assert(garnet_vt_encode_engine_submit(enc, &sub, &encFences[f]) == VK_SUCCESS && encFences[f] > 0);
    }
    for (unsigned f = 0; f < 3; ++f) {
        size_t bytesOut = 0;
        assert(garnet_vt_encode_engine_query_fence(enc, encFences[f], true, GARNET_VT_DEFAULT_TIMEOUT_NS,
                                                   &st, &bytesOut, NULL) == VK_SUCCESS);
        assert(st == GARNET_VT_FENCE_COMPLETE && bytesOut == m.encodePayloadLen);
    }
    assert(m.lastEncodeRefCount == 1);

    /* A frame that does not fit fails without a partial copy, and the next frame restarts the reference chain. */
    uint8_t small[8];
    memset(small, 0xa5, sizeof(small));
    struct garnet_vt_encode_submit overflow = {
        .inputSurface = &encSurf, .outBitstream = small, .outBitstreamCapacity = 4,
    };
    assert(m.encodePayloadLen > 4);
    uint64_t overflowFence = 0;
    assert(garnet_vt_encode_engine_submit(enc, &overflow, &overflowFence) == VK_SUCCESS);
    size_t overflowBytes = 1;
    const VkResult overflowResult = garnet_vt_encode_engine_query_fence(enc, overflowFence, true,
                                                                        GARNET_VT_DEFAULT_TIMEOUT_NS, &st, &overflowBytes, NULL);
    assert(overflowResult != VK_SUCCESS && st == GARNET_VT_FENCE_ERROR && overflowBytes == 0);
    for (size_t i = 0; i < sizeof(small); ++i) assert(small[i] == 0xa5);
    overflow.outBitstream = outBs[0];
    overflow.outBitstreamCapacity = sizeof(outBs[0]);
    assert(garnet_vt_encode_engine_submit(enc, &overflow, &overflowFence) == VK_SUCCESS);
    assert(m.lastEncodeRefCount == 0);
    assert(garnet_vt_encode_engine_flush(enc, GARNET_VT_DEFAULT_TIMEOUT_NS) == VK_SUCCESS);
    garnet_vt_encode_engine_destroy(enc);

    /* A ring reader sees each frame right behind the previous one, wrapped at the end, with SPS/PPS on keyframes. */
    struct garnet_vt_encode_config ringCfg = encCfg;
    ringCfg.inBandParameterSets = true;
    ringCfg.ringBitstream = true;
    assert(garnet_vt_encode_engine_create(encDev, &ringCfg, &enc) == VK_SUCCESS);
    uint8_t ring[160];
    const size_t headerLen = sizeof(mk_parameter_sets);
    assert(headerLen + m.encodePayloadLen < sizeof(ring));
    size_t cursor = 0;
    unsigned wraps = 0;
    for (unsigned f = 0; f < 12; ++f) {
        const bool key = f % 5 == 0;
        const struct garnet_vt_encode_submit sub = {
            .inputSurface = &encSurf, .forceKeyframe = key,
            .outBitstream = ring, .outBitstreamCapacity = sizeof(ring),
        };
        uint64_t fence = 0;
        size_t bytesOut = 0, at = SIZE_MAX;
        assert(garnet_vt_encode_engine_submit(enc, &sub, &fence) == VK_SUCCESS);
        assert(garnet_vt_encode_engine_query_fence(enc, fence, true, GARNET_VT_DEFAULT_TIMEOUT_NS,
                                                   &st, &bytesOut, &at) == VK_SUCCESS);
        const size_t skip = key ? headerLen : 0;
        assert(st == GARNET_VT_FENCE_COMPLETE && at == cursor && bytesOut == skip + m.encodePayloadLen);
        for (size_t i = 0; i < bytesOut; ++i)
            assert(ring[(at + i) % sizeof(ring)] == (i < skip ? mk_parameter_sets[i] : m.encodePayload[i - skip]));
        wraps += at + bytesOut > sizeof(ring);
        cursor = (at + bytesOut) % sizeof(ring);
    }
    assert(wraps > 0);
    struct garnet_vt_encode_submit full = {
        .inputSurface = &encSurf, .outBitstream = ring, .outBitstreamCapacity = m.encodePayloadLen,
    };
    uint64_t fullFence = 0;
    assert(garnet_vt_encode_engine_submit(enc, &full, &fullFence) == VK_SUCCESS);
    assert(garnet_vt_encode_engine_query_fence(enc, fullFence, true, GARNET_VT_DEFAULT_TIMEOUT_NS,
                                               &st, NULL, NULL) != VK_SUCCESS);
    garnet_vt_encode_engine_destroy(enc);
    free(encBacking);
    garnet_vt_release_shared_device(sharedEnc);

    /* Frame-0 Annex-B decode with non-NULL sliceOffsets hints must still auto-init VPS/SPS/PPS. */
    struct garnet_vt_shared_device *sharedHint = NULL;
    assert(garnet_vt_acquire_shared_device(VK_QUEUE_VIDEO_DECODE_BIT_KHR, true, NULL, mk_inst_proc, &sharedHint) ==
           VK_SUCCESS);
    struct garnet_vt_device *hintDev = garnet_vt_shared_device_get(sharedHint);
    struct garnet_vt_decode_engine *hintDec = NULL;
    assert(garnet_vt_decode_engine_create(hintDev, &decCfg, &hintDec) == VK_SUCCESS);
    assert(garnet_vt_shared_device_refcount(sharedHint) == 2);
    void *hintBacking = NULL;
    assert(posix_memalign(&hintBacking, 4096, 512u * 300u) == 0);
    const struct garnet_vt_surface hintSurf = {
        .id = 4001, .base = (uintptr_t)hintBacking, .owner = hintBacking,
        .layout = { .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, .width = 320, .height = 180,
                    .bytes = 512u * 270u, .offset = {0, 512u * 180u}, .pitch = {512, 512} },
    };
    const uint32_t hintSliceOffs[1] = {0};
    const struct garnet_vt_decode_submit hintReq = {
        .bitstream = annexB, .bitstreamBytes = len, .nalLengthSize = 0,
        .sliceOffsets = hintSliceOffs, .sliceCount = 1,
        .outputSurface = &hintSurf,
    };
    uint64_t fHint = 0;
    assert(garnet_vt_decode_engine_submit(hintDec, &hintReq, &fHint) == VK_SUCCESS && fHint > 0);
    assert(garnet_vt_decode_engine_flush(hintDec, GARNET_VT_DEFAULT_TIMEOUT_NS) == VK_SUCCESS);
    garnet_vt_decode_engine_destroy(hintDec);
    assert(garnet_vt_shared_device_refcount(sharedHint) == 1);
    garnet_vt_release_shared_device(sharedHint);
    free(hintBacking);

    /* Wedged decode engine teardown: caller releases shared device immediately, VkDevice stays alive
     * until background retire queue finishes retiring the wedged frame (zero UAF). */
    struct garnet_vt_shared_device *sharedWedgeDec = NULL;
    assert(garnet_vt_acquire_shared_device(VK_QUEUE_VIDEO_DECODE_BIT_KHR, true, NULL, mk_inst_proc,
                                           &sharedWedgeDec) == VK_SUCCESS);
    struct garnet_vt_device *wDecDev = garnet_vt_shared_device_get(sharedWedgeDec);
    struct garnet_vt_decode_engine *wDec = NULL;
    assert(garnet_vt_decode_engine_create(wDecDev, &decCfg, &wDec) == VK_SUCCESS);
    assert(garnet_vt_shared_device_refcount(sharedWedgeDec) == 2);
    void *wDecBacking = NULL;
    assert(posix_memalign(&wDecBacking, 4096, 512u * 300u) == 0);
    const struct garnet_vt_surface wDecSurf = {
        .id = 4002, .base = (uintptr_t)wDecBacking, .owner = wDecBacking,
        .layout = { .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, .width = 320, .height = 180,
                    .bytes = 512u * 270u, .offset = {0, 512u * 180u}, .pitch = {512, 512} },
    };
    const struct garnet_vt_decode_submit wDecReq = {
        .bitstream = annexB, .bitstreamBytes = len, .outputSurface = &wDecSurf,
    };
    atomic_store(&m.manualTimeline, true);
    atomic_store(&m.completedTimeline, 0);
    atomic_store(&m.completedSingleSem, 0);
    atomic_store(&m.completedSingleVal, 0);
    uint64_t fWedge = 0;
    assert(garnet_vt_decode_engine_submit(wDec, &wDecReq, &fWedge) == VK_SUCCESS && fWedge > 0);
    const unsigned devDestBeforeDec = atomic_load(&m.destroyedDevices);
    const unsigned instDestBeforeDec = atomic_load(&m.destroyedInstances);
    garnet_vt_decode_engine_destroy(wDec);
    garnet_vt_release_shared_device(sharedWedgeDec);
    /* Shared device must stay alive while wedged engine is still in background retirement queue. */
    assert(garnet_vt_retire_queue_pending(garnet_vt_global_retire_queue()) >= 1);
    assert(atomic_load(&m.destroyedDevices) == devDestBeforeDec);
    assert(atomic_load(&m.destroyedInstances) == instDestBeforeDec);
    /* Unblock wedged semaphore and wait for async retire worker to complete cleanup & release device. */
    atomic_store(&m.completedTimeline, UINT64_MAX);
    for (unsigned i = 0; i < 400 && garnet_vt_retire_queue_pending(garnet_vt_global_retire_queue()) > 0; ++i)
        usleep(5000);
    assert(garnet_vt_retire_queue_pending(garnet_vt_global_retire_queue()) == 0);
    assert(atomic_load(&m.destroyedDevices) == devDestBeforeDec + 1);
    assert(atomic_load(&m.destroyedInstances) == instDestBeforeDec + 1);
    free(wDecBacking);

    /* Same wedged-teardown lifetime guarantee for encode engine. */
    struct garnet_vt_shared_device *sharedWedgeEnc = NULL;
    assert(garnet_vt_acquire_shared_device(VK_QUEUE_VIDEO_ENCODE_BIT_KHR, true, NULL, mk_inst_proc,
                                           &sharedWedgeEnc) == VK_SUCCESS);
    struct garnet_vt_device *wEncDev = garnet_vt_shared_device_get(sharedWedgeEnc);
    struct garnet_vt_encode_engine *wEnc = NULL;
    assert(garnet_vt_encode_engine_create(wEncDev, &encCfg, &wEnc) == VK_SUCCESS);
    assert(garnet_vt_shared_device_refcount(sharedWedgeEnc) == 2);
    void *wEncBacking = NULL;
    assert(posix_memalign(&wEncBacking, 4096, 512u * 300u) == 0);
    const struct garnet_vt_surface wEncSurf = {
        .id = 4003, .base = (uintptr_t)wEncBacking, .owner = wEncBacking,
        .layout = { .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, .width = 320, .height = 180,
                    .bytes = 512u * 270u, .offset = {0, 512u * 180u}, .pitch = {512, 512} },
    };
    uint8_t wOutBs[128];
    const struct garnet_vt_encode_submit wEncSub = {
        .inputSurface = &wEncSurf, .forceKeyframe = true,
        .outBitstream = wOutBs, .outBitstreamCapacity = sizeof(wOutBs),
    };
    atomic_store(&m.completedTimeline, 0);
    uint64_t fWedgeEnc = 0;
    assert(garnet_vt_encode_engine_submit(wEnc, &wEncSub, &fWedgeEnc) == VK_SUCCESS && fWedgeEnc > 0);
    const unsigned devDestBeforeEnc = atomic_load(&m.destroyedDevices);
    const unsigned instDestBeforeEnc = atomic_load(&m.destroyedInstances);
    garnet_vt_encode_engine_destroy(wEnc);
    garnet_vt_release_shared_device(sharedWedgeEnc);
    assert(garnet_vt_retire_queue_pending(garnet_vt_global_retire_queue()) >= 1);
    assert(atomic_load(&m.destroyedDevices) == devDestBeforeEnc);
    assert(atomic_load(&m.destroyedInstances) == instDestBeforeEnc);
    atomic_store(&m.completedTimeline, UINT64_MAX);
    for (unsigned i = 0; i < 400 && garnet_vt_retire_queue_pending(garnet_vt_global_retire_queue()) > 0; ++i)
        usleep(5000);
    assert(garnet_vt_retire_queue_pending(garnet_vt_global_retire_queue()) == 0);
    assert(atomic_load(&m.destroyedDevices) == devDestBeforeEnc + 1);
    assert(atomic_load(&m.destroyedInstances) == instDestBeforeEnc + 1);
    atomic_store(&m.manualTimeline, false);
    free(wEncBacking);

    assert(atomic_load(&mockOwnerRefs) == 0);
    assert(atomic_load(&m.liveSessions) == 0 && atomic_load(&m.liveParams) == 0 &&
           atomic_load(&m.liveImages) == 0 && atomic_load(&m.liveViews) == 0 &&
           atomic_load(&m.liveBuffers) == 0 && atomic_load(&m.liveMemories) == 0 &&
           atomic_load(&m.liveCmdPools) == 0 && atomic_load(&m.liveSemaphores) == 0 &&
           atomic_load(&m.liveQueryPools) == 0);
}

static void enc_slot_count_cb(void *ctx, struct garnet_vt_ring_slot *slot, VkResult retired) {
    (void)slot;
    if (retired == VK_SUCCESS) ++(*(uint32_t *)ctx);
}

static void test_pr_encoder_pixel_formats_color_and_props(void) {
    uint32_t fmts[7] = { 0 };
    /* H.264 without encodeRgb: only 420v, 420f (forces VT auto-convert from 2vuy/v210/BGRA). */
    assert(garnet_vt_encoder_pixel_formats(GARNET_VT_CODEC_FOURCC_H264, false, fmts, 7u) == 2u);
    assert(fmts[0] == GARNET_VT_PIXFMT_420V && fmts[1] == GARNET_VT_PIXFMT_420F);

    /* H.264 with encodeRgb: 420v, 420f, BGRA (omit synthetic 'RGBA' from VT attrs). */
    assert(garnet_vt_encoder_pixel_formats(GARNET_VT_CODEC_FOURCC_H264, true, fmts, 7u) == 3u);
    assert(fmts[2] == GARNET_VT_PIXFMT_BGRA);

    /* HEVC & AV1 without encodeRgb: 420v, 420f, x420, xf20. */
    assert(garnet_vt_encoder_pixel_formats(GARNET_VT_CODEC_FOURCC_HEVC, false, fmts, 7u) == 4u);
    assert(fmts[2] == GARNET_VT_PIXFMT_X420 && fmts[3] == GARNET_VT_PIXFMT_XF20);
    /* HEVC & AV1 with encodeRgb & unset profile depth: 420v, 420f, x420, xf20, BGRA. */
    assert(garnet_vt_encoder_pixel_formats(GARNET_VT_CODEC_FOURCC_HEVC, true, fmts, 7u) == 5u);
    assert(fmts[4] == GARNET_VT_PIXFMT_BGRA);
    assert(garnet_vt_encoder_pixel_formats(GARNET_VT_CODEC_FOURCC_AV1, true, fmts, 7u) == 5u);
    assert(fmts[4] == GARNET_VT_PIXFMT_BGRA);
    /* Depth-filtered formats for HEVC ProfileLevel matching (Main 8-bit vs Main10 10-bit). */
    assert(garnet_vt_encoder_pixel_formats_for_depth(GARNET_VT_CODEC_FOURCC_HEVC, false, 10u, fmts, 7u) == 2u);
    assert(fmts[0] == GARNET_VT_PIXFMT_X420 && fmts[1] == GARNET_VT_PIXFMT_XF20);
    assert(garnet_vt_encoder_pixel_formats_for_depth(GARNET_VT_CODEC_FOURCC_HEVC, true, 10u, fmts, 7u) == 3u);
    assert(fmts[2] == GARNET_VT_PIXFMT_L10R);
    assert(garnet_vt_encoder_pixel_formats_for_depth(GARNET_VT_CODEC_FOURCC_HEVC, true, 8u, fmts, 7u) == 3u);
    assert(fmts[2] == GARNET_VT_PIXFMT_BGRA);

    /* Color code point policy: Unspecified (2) is valid with specified=false; Rec.709 (1) has specified=true; 0/>255 fail. */
    bool spec = true;
    uint8_t code = 0u;
    assert(garnet_vt_color_code_policy(2, &spec, &code) && !spec && code == 2u);
    assert(garnet_vt_color_code_policy(1, &spec, &code) && spec && code == 1u);
    assert(!garnet_vt_color_code_policy(0, &spec, &code));
    assert(!garnet_vt_color_code_policy(-1, &spec, &code));
    assert(!garnet_vt_color_code_policy(256, &spec, &code));

    /* Benign Premiere Pro VT properties are accepted; unknown keys stay rejected. */
    assert(garnet_vt_is_benign_encoder_property_key("CleanAperture"));
    assert(garnet_vt_is_benign_encoder_property_key("PixelAspectRatio"));
    assert(garnet_vt_is_benign_encoder_property_key("FieldCount"));
    assert(garnet_vt_is_benign_encoder_property_key("SourceFrameCount"));
    assert(garnet_vt_is_benign_encoder_property_key("ExpectedDuration"));
    assert(garnet_vt_is_benign_encoder_property_key("AllowOpenGOP"));
    assert(garnet_vt_is_benign_encoder_property_key("MoreFramesBeforeStart"));
    assert(garnet_vt_is_benign_encoder_property_key("MoreFramesAfterEnd"));
    assert(garnet_vt_is_benign_encoder_property_key("BaseLayerFrameRate"));
    assert(!garnet_vt_is_benign_encoder_property_key("PreserveAlphaChannel"));
    assert(!garnet_vt_is_benign_encoder_property_key("kVTCodecPropertyKey_PreserveAlphaChannel"));
    assert(garnet_vt_is_preserve_alpha_property_key("kVTCodecPropertyKey_PreserveAlphaChannel"));
    assert(garnet_vt_is_preserve_alpha_property_key("PreserveAlphaChannel"));
    assert(!garnet_vt_is_preserve_alpha_property_key("FieldDetail"));
    assert(!garnet_vt_is_preserve_alpha_property_key(NULL));
    assert(!garnet_vt_is_benign_encoder_property_key("FieldDetail"));
    assert(!garnet_vt_is_benign_encoder_property_key("BogusUnknownKey"));
    assert(!garnet_vt_is_benign_encoder_property_key(NULL));

    /* PreserveAlphaChannel: accept explicit false (pre- and post-init across H.264/HEVC/AV1),
     * default copy to false, fail closed with kVTPropertyNotSupportedErr on true, and return
     * kVTParameterErr on non-boolean values (e.g. CFNumber / CFString). */
    const uint32_t encCodecs[3] = {
        GARNET_VT_CODEC_FOURCC_H264,
        GARNET_VT_CODEC_FOURCC_HEVC,
        GARNET_VT_CODEC_FOURCC_AV1,
    };
    assert(garnet_vt_encoder_prop_mutable_post_init("kVTCodecPropertyKey_PreserveAlphaChannel"));
    assert(garnet_vt_encoder_prop_mutable_post_init("PreserveAlphaChannel"));
    assert(garnet_vt_encoder_prop_mutable_post_init("FieldCount"));
    assert(!garnet_vt_encoder_prop_mutable_post_init("FieldDetail"));
    assert(!garnet_vt_encoder_prop_mutable_post_init("ProfileLevel"));
    assert(!garnet_vt_preserve_alpha_default(false, false));
    assert(!garnet_vt_preserve_alpha_default(true, false));
    for (size_t i = 0u; i < 3u; ++i) {
        assert(garnet_vt_preserve_alpha_policy(encCodecs[i], true, false) == GARNET_VT_PROP_OK);
        assert(garnet_vt_preserve_alpha_policy(encCodecs[i], true, true) == GARNET_VT_PROP_NOT_SUPPORTED);
        assert(garnet_vt_preserve_alpha_policy(encCodecs[i], false, false) == GARNET_VT_PROP_PARAMETER_ERR);
        assert(garnet_vt_preserve_alpha_policy(encCodecs[i], false, true) == GARNET_VT_PROP_PARAMETER_ERR);
    }
    assert(garnet_vt_preserve_alpha_policy(0x76703039u /* 'vp09' */, true, false) == GARNET_VT_PROP_NOT_SUPPORTED);

    /* FieldCount: progressive (1) succeeds; interlaced (> 1) fails closed; <= 0 / non-int fail kVTParameterErr. */
    assert(garnet_vt_field_count_policy(true, 1) == GARNET_VT_PROP_OK);
    assert(garnet_vt_field_count_policy(true, 2) == GARNET_VT_PROP_NOT_SUPPORTED);
    assert(garnet_vt_field_count_policy(true, 0) == GARNET_VT_PROP_PARAMETER_ERR);
    assert(garnet_vt_field_count_policy(true, -1) == GARNET_VT_PROP_PARAMETER_ERR);
    assert(garnet_vt_field_count_policy(false, 1) == GARNET_VT_PROP_PARAMETER_ERR);

    /* Encoded sample attachments: IDR keyframes omit NotSync while populating DependsOnOthers=false
     * and EarlierDisplayTimesAllowed=false so CMSampleBufferGetSampleAttachmentsArray(..., false)
     * is non-NULL; inter frames mirror Apple VideoToolbox's ref vs non-ref attachment keys. */
    const struct garnet_vt_sample_attachments idrAtt = garnet_vt_encoded_sample_attachments(true, true, true);
    assert(!idrAtt.setNotSync && !idrAtt.dependsOnOthers && !idrAtt.setIsDependedOnByOthers &&
           !idrAtt.earlierDisplayTimesAllowed);
    const struct garnet_vt_sample_attachments pNoReorder = garnet_vt_encoded_sample_attachments(false, true, false);
    assert(pNoReorder.setNotSync && pNoReorder.dependsOnOthers && !pNoReorder.setIsDependedOnByOthers &&
           !pNoReorder.earlierDisplayTimesAllowed);
    const struct garnet_vt_sample_attachments pReorder = garnet_vt_encoded_sample_attachments(false, true, true);
    assert(pReorder.setNotSync && pReorder.dependsOnOthers && !pReorder.setIsDependedOnByOthers &&
           pReorder.earlierDisplayTimesAllowed);
    const struct garnet_vt_sample_attachments bNonRef = garnet_vt_encoded_sample_attachments(false, false, true);
    assert(bNonRef.setNotSync && bNonRef.dependsOnOthers && bNonRef.setIsDependedOnByOthers &&
           !bNonRef.isDependedOnByOthers && !bNonRef.earlierDisplayTimesAllowed);

    /* Dedicated async encode retirement: acquiring slot 1 via garnet_vt_ring_begin_free_slot
     * after slot 0 already finished on the GPU must NOT silently retire/drop slot 0 before
     * the async retire worker runs. */
    mock_init();
    atomic_store(&m.manualTimeline, true);
    struct garnet_vt_device encDev;
    assert(garnet_vt_acquire_device(&encDev, NULL, mk_inst_proc, VK_QUEUE_VIDEO_ENCODE_BIT_KHR, true) == VK_SUCCESS);
    struct garnet_vt_import_device encImp;
    init_mock_imports(&encDev.handles, &encImp);
    struct garnet_vt_ring encRing;
    assert(garnet_vt_ring_init(&encDev.handles, true, NULL, &encRing) == VK_SUCCESS);

    struct garnet_vt_ring_slot *es0 = NULL, *es1 = NULL;
    assert(garnet_vt_ring_begin_free_slot(&encDev.handles, &encRing, true, true, &es0) == VK_SUCCESS);
    assert(garnet_vt_ring_submit_slot(&encDev.handles, &encRing, es0, true, true,
                                      GARNET_VT_DEFAULT_FRAME_DUR_NS, -1, 0, NULL) == VK_SUCCESS);
    assert(encRing.inFlight == 1u);

    /* Simulate GPU completing slot 0 before retireQueue wakes up. */
    atomic_store(&m.completedTimeline, es0->signalValue);
    assert(garnet_vt_ring_begin_free_slot(&encDev.handles, &encRing, true, true, &es1) == VK_SUCCESS);
    assert(es1 != es0 && encRing.inFlight == 1u);
    assert(garnet_vt_ring_submit_slot(&encDev.handles, &encRing, es1, true, true,
                                      GARNET_VT_DEFAULT_FRAME_DUR_NS, -1, 0, NULL) == VK_SUCCESS);
    assert(encRing.inFlight == 2u);
    atomic_store(&m.completedTimeline, es1->signalValue);

    uint32_t retiredFrames = 0u;
    assert(garnet_vt_ring_retire_oldest(&encRing, &encImp, GARNET_VT_DEFAULT_TIMEOUT_NS,
                                        enc_slot_count_cb, &retiredFrames) == VK_SUCCESS);
    assert(garnet_vt_ring_retire_oldest(&encRing, &encImp, GARNET_VT_DEFAULT_TIMEOUT_NS,
                                        enc_slot_count_cb, &retiredFrames) == VK_SUCCESS);
    assert(retiredFrames == 2u && encRing.inFlight == 0u);
    garnet_vt_ring_destroy(&encDev.handles, &encRing);
    garnet_vt_import_purge(&encImp);
    pthread_mutex_destroy(&encImp.lock);
    garnet_vt_release_device(&encDev);
}

/* ---------- 7. Invalidated Async Emit, AV1/VP9 Conflict Narrowing, Pixel Alloc & Deferred VCN0->KCQ ---------- */

struct mock_pixbuf {
    struct garnet_vt_surface surface;
    uint32_t fourcc;
    bool released;
};

struct mock_pixalloc_ctx {
    VkFormat expectedFormat;
    VkExtent2D visible;
    VkExtent2D coded;
    uint32_t expectedFourcc;
    unsigned sessionPoolCalls;
    unsigned fallbackPoolCalls;
    unsigned liveBuffers;
    int32_t sessionPoolStatus;
    int32_t fallbackPoolStatus;
    struct mock_pixbuf sessionPoolProto;
    struct mock_pixbuf fallbackPoolProto;
    struct garnet_vt_surface lastValidated;
};

static int32_t mock_alloc_from_proto(struct mock_pixalloc_ctx *ctx, int32_t status,
                                     const struct mock_pixbuf *proto, void **outBuffer) {
    if (status != GARNET_VT_STATUS_OK) return status;
    struct mock_pixbuf *buf = calloc(1, sizeof(*buf));
    assert(buf != NULL);
    *buf = *proto;
    ++ctx->liveBuffers;
    *outBuffer = buf;
    return GARNET_VT_STATUS_OK;
}

static int32_t mock_session_pool_pb(void *ctxPtr, void **outBuffer) {
    struct mock_pixalloc_ctx *ctx = ctxPtr;
    ++ctx->sessionPoolCalls;
    return mock_alloc_from_proto(ctx, ctx->sessionPoolStatus, &ctx->sessionPoolProto, outBuffer);
}

static int32_t mock_fallback_pool_pb(void *ctxPtr, void **outBuffer) {
    struct mock_pixalloc_ctx *ctx = ctxPtr;
    ++ctx->fallbackPoolCalls;
    return mock_alloc_from_proto(ctx, ctx->fallbackPoolStatus, &ctx->fallbackPoolProto, outBuffer);
}

static bool mock_validate_pb(void *ctxPtr, void *bufPtr) {
    struct mock_pixalloc_ctx *ctx = ctxPtr;
    const struct mock_pixbuf *buf = bufPtr;
    if (!buf) return false;
    if (!garnet_vt_surface_matches_output(&buf->surface, ctx->expectedFormat,
                                          ctx->visible, ctx->coded,
                                          buf->fourcc, ctx->expectedFourcc))
        return false;
    ctx->lastValidated = buf->surface;
    return true;
}

static void mock_release_pb(void *ctxPtr, void *bufPtr) {
    struct mock_pixalloc_ctx *ctx = ctxPtr;
    struct mock_pixbuf *buf = bufPtr;
    if (!buf) return;
    assert(!buf->released);
    assert(ctx->liveBuffers > 0);
    buf->released = true;
    --ctx->liveBuffers;
    free(buf);
}

struct inval_retire_ctx {
    bool pendingActive[GARNET_VT_INFLIGHT_SLOTS];
    uint32_t pendingFrameId[GARNET_VT_INFLIGHT_SLOTS];
    bool itemValid;
    uint32_t itemFrameId;
    int32_t itemStatus;
    bool itemHasBuffer;
};

static void inval_slot_complete_cb(void *ctxPtr, struct garnet_vt_ring_slot *slot, VkResult retired) {
    struct inval_retire_ctx *c = ctxPtr;
    if (!c->pendingActive[slot->index]) return;
    c->itemValid = true;
    c->itemFrameId = c->pendingFrameId[slot->index];
    c->itemStatus = (retired == VK_SUCCESS) ? GARNET_VT_STATUS_OK : GARNET_VT_STATUS_MALFUNCTION;
    c->itemHasBuffer = (retired == VK_SUCCESS);
    c->pendingActive[slot->index] = false;
}

static void test_decoder_lag_fixes_and_deferred_pipeline(void) {
    /* (a) Emit decision policy & invalidated async retire without deadlock. */
    struct garnet_vt_emit_decision dec = garnet_vt_decide_decode_emit(
        true, true, false, false, GARNET_VT_STATUS_OK, false, true);
    assert(dec.shouldEmit && dec.status == GARNET_VT_STATUS_OK && !dec.drop && dec.emitBuffer);

    dec = garnet_vt_decide_decode_emit(true, true, false, false, GARNET_VT_STATUS_OK, true, true);
    assert(dec.shouldEmit && dec.status == GARNET_VT_STATUS_OK && dec.drop && !dec.emitBuffer);

    /* Invalidated sessions MUST still emit dropped/error frames so VideoToolbox never deadlocks. */
    dec = garnet_vt_decide_decode_emit(true, true, false, true, GARNET_VT_STATUS_OK, false, true);
    assert(dec.shouldEmit && dec.status == GARNET_VT_STATUS_OK && dec.drop && !dec.emitBuffer);

    dec = garnet_vt_decide_decode_emit(true, true, false, true, GARNET_VT_STATUS_MALFUNCTION, false, false);
    assert(dec.shouldEmit && dec.status == GARNET_VT_STATUS_MALFUNCTION && !dec.drop && !dec.emitBuffer);

    /* Finalized or missing session output suppresses emission. */
    dec = garnet_vt_decide_decode_emit(true, true, true, true, GARNET_VT_STATUS_OK, false, true);
    assert(!dec.shouldEmit);
    dec = garnet_vt_decide_decode_emit(true, false, false, true, GARNET_VT_STATUS_OK, false, true);
    assert(!dec.shouldEmit);
    dec = garnet_vt_decide_decode_emit(false, true, false, true, GARNET_VT_STATUS_OK, false, true);
    assert(!dec.shouldEmit);

    /* End-to-end 3-slot invalidated async drain with deferred VCN0->KCQ ring. */
    mock_init();
    atomic_store(&mockOwnerRefs, 0);
    atomic_store(&m.manualTimeline, true);

    struct garnet_vt_device dev;
    assert(garnet_vt_acquire_device(&dev, NULL, mk_inst_proc, VK_QUEUE_VIDEO_DECODE_BIT_KHR, true) == VK_SUCCESS);
    struct garnet_vt_import_device imp;
    init_mock_imports(&dev.handles, &imp);
    struct garnet_vt_profile prof;
    assert(garnet_vt_init_profile(&prof, 'avc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                  VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8,
                                  STD_VIDEO_H264_PROFILE_IDC_HIGH, false) == VK_SUCCESS);
    struct garnet_vt_ring ring;
    assert(garnet_vt_ring_init(&dev.handles, false, NULL, &ring) == VK_SUCCESS);

    void *backings[GARNET_VT_INFLIGHT_SLOTS] = {0};
    struct garnet_vt_surface surfs[GARNET_VT_INFLIGHT_SLOTS];
    uintptr_t slotSems[GARNET_VT_INFLIGHT_SLOTS] = {0};
    struct inval_retire_ctx rctx = {0};
    const VkExtent2D coded = { 320, 180 };

    for (uint32_t k = 0; k < GARNET_VT_INFLIGHT_SLOTS; ++k) {
        assert(posix_memalign(&backings[k], 4096, 512u * 300u) == 0);
        surfs[k] = (struct garnet_vt_surface){
            .id = 9000u + k, .base = (uintptr_t)backings[k], .owner = backings[k],
            .layout = { .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, .width = 320, .height = 180,
                        .bytes = 512u * 270u, .offset = {0, 512u * 180u}, .pitch = {512, 512} },
        };
        struct garnet_vt_ring_slot *slot = NULL;
        assert(garnet_vt_ring_begin_free_slot(&dev.handles, &ring, true, true, &slot) == VK_SUCCESS);
        assert(garnet_vt_ring_prepare_surface(&dev.handles, &imp, slot, &surfs[k], coded, &prof.info, true) ==
               VK_SUCCESS);
        assert(garnet_vt_ring_submit_slot_deferred(&dev.handles, &ring, slot, true, true,
                                                   GARNET_VT_DEFAULT_FRAME_DUR_NS, (int32_t)k, 0, NULL) == VK_SUCCESS);
        assert(slot->transferPending);
        assert(slot->vcnSignalValue == 1ull && slot->signalValue == 2ull);
        slotSems[k] = (uintptr_t)slot->timeline;
        rctx.pendingActive[slot->index] = true;
        rctx.pendingFrameId[slot->index] = 100u + k;
    }
    /* Deferred submit MUST submit VCN0 only and ZERO KCQ transfers during submit. */
    assert(atomic_load(&m.videoSubmitCount) == GARNET_VT_INFLIGHT_SLOTS);
    assert(atomic_load(&m.transferSubmitCount) == 0u);
    assert(ring.inFlight == GARNET_VT_INFLIGHT_SLOTS);

    /* Invalidate while slot 0 finished VCN0 and slots 1-2 are still running on VCN0. */
    atomic_store(&m.completedSingleSem, slotSems[0]);
    atomic_store(&m.completedSingleVal, 1ull);
    uint32_t emittedIds[GARNET_VT_INFLIGHT_SLOTS] = {0};
    int32_t emittedStatus[GARNET_VT_INFLIGHT_SLOTS] = {0};
    bool emittedDrop[GARNET_VT_INFLIGHT_SLOTS] = {0};
    bool emittedBuf[GARNET_VT_INFLIGHT_SLOTS] = {0};
    uint32_t emittedCount = 0;

    for (uint32_t pass = 0; pass < GARNET_VT_INFLIGHT_SLOTS; ++pass) {
        rctx.itemValid = false;
        rctx.itemFrameId = 0;
        rctx.itemStatus = 0;
        rctx.itemHasBuffer = false;
        struct garnet_vt_ring_slot *head = &ring.slots[ring.head];
        if (head->state != GARNET_VT_SLOT_WEDGED) {
            if (head->transferPending) garnet_vt_ring_cancel_deferred_transfer(head);
            assert(head->signalValue == head->vcnSignalValue);
            (void)garnet_vt_ring_retire_oldest(&ring, &imp, 1ull, inval_slot_complete_cb, &rctx);
        }
        if (!rctx.itemValid) {
            for (uint32_t step = 0; step < ring.inFlight; ++step) {
                const uint32_t idx = (ring.head + step) % GARNET_VT_INFLIGHT_SLOTS;
                if (rctx.pendingActive[idx]) {
                    rctx.itemValid = true;
                    rctx.itemFrameId = rctx.pendingFrameId[idx];
                    rctx.itemStatus = GARNET_VT_STATUS_MALFUNCTION;
                    rctx.itemHasBuffer = false;
                    rctx.pendingActive[idx] = false;
                    break;
                }
            }
        }
        const struct garnet_vt_emit_decision d = garnet_vt_decide_decode_emit(
            rctx.itemValid, true, false, true, rctx.itemStatus, false, rctx.itemHasBuffer);
        assert(d.shouldEmit);
        emittedIds[emittedCount] = rctx.itemFrameId;
        emittedStatus[emittedCount] = d.status;
        emittedDrop[emittedCount] = d.drop;
        emittedBuf[emittedCount] = d.emitBuffer;
        ++emittedCount;
    }
    assert(emittedCount == 3u);
    assert(emittedIds[0] == 100u && emittedStatus[0] == GARNET_VT_STATUS_OK && emittedDrop[0] && !emittedBuf[0]);
    assert(emittedIds[1] == 101u && emittedStatus[1] == GARNET_VT_STATUS_MALFUNCTION && !emittedBuf[1]);
    assert(emittedIds[2] == 102u && emittedStatus[2] == GARNET_VT_STATUS_MALFUNCTION && !emittedBuf[2]);
    assert(!rctx.pendingActive[0] && !rctx.pendingActive[1] && !rctx.pendingActive[2]);
    /* Cancelled transfers on invalidation must NOT have submitted any KCQ work. */
    assert(atomic_load(&m.transferSubmitCount) == 0u);
    /* Remaining wedged slots retire cleanly once VCN0 signals value 1. */
    assert(!garnet_vt_ring_try_retire_all(&ring, &imp, NULL, NULL));
    atomic_store(&m.completedTimeline, 1ull);
    assert(garnet_vt_ring_try_retire_all(&ring, &imp, NULL, NULL));
    assert(ring.inFlight == 0u);
    assert(atomic_load(&m.transferSubmitCount) == 0u);

    garnet_vt_ring_destroy(&dev.handles, &ring);
    assert(garnet_vt_import_purge(&imp));
    pthread_mutex_destroy(&imp.lock);
    garnet_vt_release_device(&dev);
    for (uint32_t k = 0; k < GARNET_VT_INFLIGHT_SLOTS; ++k) free(backings[k]);

    /* (b) AV1/VP9 write-conflict narrowing: drain ONLY on overwritten in-flight slot, NOT read-only refs. */
    mock_init();
    atomic_store(&mockOwnerRefs, 0);
    atomic_store(&m.manualTimeline, true);

    assert(garnet_vt_acquire_device(&dev, NULL, mk_inst_proc, VK_QUEUE_VIDEO_DECODE_BIT_KHR, true) == VK_SUCCESS);
    init_mock_imports(&dev.handles, &imp);
    assert(garnet_vt_ring_init(&dev.handles, false, NULL, &ring) == VK_SUCCESS);

    struct garnet_vt_optimal_image slotImgs[4] = {0};
    struct garnet_vt_optimal_image mirrorImgs[2] = {0};
    for (uint32_t i = 0; i < 4u; ++i)
        assert(garnet_vt_create_optimal_image(&dev.handles, &prof.info, coded,
                                              VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, true, &slotImgs[i]) == VK_SUCCESS);
    for (uint32_t i = 0; i < 2u; ++i)
        assert(garnet_vt_create_optimal_image(&dev.handles, &prof.info, coded,
                                              VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, true, &mirrorImgs[i]) == VK_SUCCESS);

    /* Empty ring never reports a conflict even if forceDrain or writtenMask are set. */
    assert(!garnet_vt_ring_has_write_conflict(&ring, true, 0xFu, slotImgs, 4u));

    void *cBacking0 = NULL, *cBacking1 = NULL;
    assert(posix_memalign(&cBacking0, 4096, 512u * 300u) == 0);
    assert(posix_memalign(&cBacking1, 4096, 512u * 300u) == 0);
    const struct garnet_vt_surface cSurf0 = {
        .id = 9100u, .base = (uintptr_t)cBacking0, .owner = cBacking0,
        .layout = { .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, .width = 320, .height = 180,
                    .bytes = 512u * 270u, .offset = {0, 512u * 180u}, .pitch = {512, 512} },
    };
    const struct garnet_vt_surface cSurf1 = {
        .id = 9101u, .base = (uintptr_t)cBacking1, .owner = cBacking1,
        .layout = { .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, .width = 320, .height = 180,
                    .bytes = 512u * 270u, .offset = {0, 512u * 180u}, .pitch = {512, 512} },
    };
    struct garnet_vt_ring_slot *s0 = NULL, *s1 = NULL;
    assert(garnet_vt_ring_begin_free_slot(&dev.handles, &ring, true, true, &s0) == VK_SUCCESS);
    assert(garnet_vt_prepare_optimal_download(&dev.handles, &imp, &slotImgs[0], &cSurf0,
                                              s0->transferCmd, VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR,
                                              &s0->picture) == VK_SUCCESS);
    s0->downloadImage = slotImgs[0].image;
    assert(garnet_vt_ring_submit_slot_deferred(&dev.handles, &ring, s0, true, true,
                                               GARNET_VT_DEFAULT_FRAME_DUR_NS, 0, 1u << 0, NULL) == VK_SUCCESS);

    /* VP9 write-only check: reading valid slot 0 while writing slot 1/2/3 must NOT drain. */
    assert(!garnet_vt_ring_has_write_conflict(&ring, false, 1u << 1, slotImgs, 4u));
    assert(!garnet_vt_ring_has_write_conflict(&ring, false, (1u << 1) | (1u << 2) | (1u << 3), slotImgs, 4u));
    assert(!garnet_vt_ring_has_write_conflict(&ring, false, 0u, slotImgs, 4u));
    /* Overwriting in-flight slot 0 MUST drain. */
    assert(garnet_vt_ring_has_write_conflict(&ring, false, 1u << 0, slotImgs, 4u));
    assert(garnet_vt_ring_has_write_conflict(&ring, false, (1u << 0) | (1u << 2), slotImgs, 4u));
    /* Force-drain conditions (e.g., show_existing_frame / resize / staging) MUST drain. */
    assert(garnet_vt_ring_has_write_conflict(&ring, true, 0u, slotImgs, 4u));

    /* AV1 Tier-3 coincide DPB conflict policy: protect live mapped DPB slots against VCN0/KCQ layout races,
     * while letting shown keyframe resets, dead/unmapped DPB slots, hidden frames, and grain mirrors pipeline. */
    struct garnet_vt_av1_dpb av1Dpb = { .initialized = true };
    memset(av1Dpb.map, UINT8_MAX, sizeof(av1Dpb.map));
    memset(av1Dpb.mirrorMap, UINT8_MAX, sizeof(av1Dpb.mirrorMap));
    av1Dpb.slots[0].valid = true;
    av1Dpb.map[0] = 0u; /* slot 0 is live and in-flight on KCQ */
    av1Dpb.slots[2].valid = true; /* slot 2 is dead/unmapped */

    /* Inter frame writing slot 1 while live coincide slot 0 is in-flight MUST drain. */
    const struct garnet_vt_av1_tu_result av1Inter = {
        .frameCount = 1u, .decodeCount = 1u, .dpbWrittenMask = 1u << 1, .hasOutput = true, .keyReset = false,
    };
    const uint32_t interMask = garnet_vt_av1_conflict_dpb_mask(&av1Dpb, &av1Inter);
    assert((interMask & (1u << 0)) != 0u && (interMask & (1u << 1)) != 0u && (interMask & (1u << 2)) == 0u);
    assert(garnet_vt_ring_has_write_conflict(&ring, false, interMask, slotImgs, 4u));

    /* Shown keyframe resets DPB: only checks dpbWrittenMask, so writing slot 1 does NOT drain slot 0. */
    const struct garnet_vt_av1_tu_result av1ShownKey = {
        .frameCount = 1u, .decodeCount = 1u, .dpbWrittenMask = 1u << 1, .hasOutput = true, .keyReset = true,
    };
    const uint32_t shownKeyMask = garnet_vt_av1_conflict_dpb_mask(&av1Dpb, &av1ShownKey);
    assert(shownKeyMask == (1u << 1));
    assert(!garnet_vt_ring_has_write_conflict(&ring, false, shownKeyMask, slotImgs, 4u));

    /* Hidden keyframe does NOT reset DPB (matches commit_or_record_frame): live slot 0 MUST drain. */
    const struct garnet_vt_av1_tu_result av1HiddenKey = {
        .frameCount = 1u, .decodeCount = 1u, .dpbWrittenMask = 1u << 1, .hasOutput = false, .keyReset = true,
    };
    const uint32_t hiddenKeyMask = garnet_vt_av1_conflict_dpb_mask(&av1Dpb, &av1HiddenKey);
    assert((hiddenKeyMask & (1u << 0)) != 0u);
    assert(garnet_vt_ring_has_write_conflict(&ring, false, hiddenKeyMask, slotImgs, 4u));

    /* Dead/unmapped in-flight DPB slot (unmap slot 0 so only slot 3 is live): inter frame pipelines cleanly. */
    av1Dpb.map[0] = 3u;
    av1Dpb.slots[3].valid = true;
    const uint32_t unmappedMask = garnet_vt_av1_conflict_dpb_mask(&av1Dpb, &av1Inter);
    assert((unmappedMask & (1u << 0)) == 0u && (unmappedMask & (1u << 3)) != 0u);
    assert(!garnet_vt_ring_has_write_conflict(&ring, false, unmappedMask, slotImgs, 4u));

    /* Mirror conflict check: in-flight mirror[1] only conflicts when mirror[1] is written. */
    assert(garnet_vt_ring_begin_free_slot(&dev.handles, &ring, true, true, &s1) == VK_SUCCESS);
    assert(garnet_vt_prepare_optimal_download(&dev.handles, &imp, &mirrorImgs[1], &cSurf1,
                                              s1->transferCmd, VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR,
                                              &s1->picture) == VK_SUCCESS);
    s1->downloadImage = mirrorImgs[1].image;
    assert(garnet_vt_ring_submit_slot_deferred(&dev.handles, &ring, s1, true, true,
                                               GARNET_VT_DEFAULT_FRAME_DUR_NS, -1, 0, NULL) == VK_SUCCESS);
    assert(!garnet_vt_ring_has_write_conflict(&ring, false, 1u << 0, mirrorImgs, 2u));
    assert(garnet_vt_ring_has_write_conflict(&ring, false, 1u << 1, mirrorImgs, 2u));

    /* (d) Deferred VCN0 -> KCQ two-stage promotion via poll_completed. */
    assert(atomic_load(&m.videoSubmitCount) == 2u);
    assert(atomic_load(&m.transferSubmitCount) == 0u);
    assert(garnet_vt_ring_poll_completed(&ring, &imp, NULL, NULL) == VK_SUCCESS);
    assert(atomic_load(&m.transferSubmitCount) == 0u);
    assert(ring.inFlight == 2u);

    /* Complete slot 0 VCN0 only (value 1): poll promotes slot 0 KCQ transfer, keeps slot 0 in-flight until value 2. */
    atomic_store(&m.completedSingleSem, (uintptr_t)s0->timeline);
    atomic_store(&m.completedSingleVal, 1ull);
    assert(garnet_vt_ring_poll_completed(&ring, &imp, NULL, NULL) == VK_SUCCESS);
    assert(atomic_load(&m.transferSubmitCount) == 1u);
    assert(!s0->transferPending && s1->transferPending);
    assert(ring.inFlight == 2u);

    /* Complete slot 0 KCQ (value 2): slot 0 retires while slot 1 stays pending on VCN0. */
    atomic_store(&m.completedSingleVal, 2ull);
    assert(garnet_vt_ring_poll_completed(&ring, &imp, NULL, NULL) == VK_SUCCESS);
    assert(ring.inFlight == 1u);
    assert(s1->transferPending);

    /* Complete slot 1 VCN0 + KCQ and drain cleanly. */
    atomic_store(&m.completedTimeline, UINT64_MAX);
    assert(garnet_vt_ring_drain(&ring, &imp, GARNET_VT_DEFAULT_TIMEOUT_NS, NULL, NULL) == VK_SUCCESS);
    assert(ring.inFlight == 0u);
    assert(atomic_load(&m.transferSubmitCount) == 2u);

    for (uint32_t i = 0; i < 4u; ++i) garnet_vt_destroy_optimal_image(&dev.handles, &slotImgs[i]);
    for (uint32_t i = 0; i < 2u; ++i) garnet_vt_destroy_optimal_image(&dev.handles, &mirrorImgs[i]);
    garnet_vt_ring_destroy(&dev.handles, &ring);
    assert(garnet_vt_import_purge(&imp));
    pthread_mutex_destroy(&imp.lock);
    garnet_vt_release_device(&dev);
    free(cBacking0);
    free(cBacking1);

    /* Verify decode engine submit defers KCQ transfer off submit path (VCN0 pipelining). */
    mock_init();
    atomic_store(&mockOwnerRefs, 0);
    atomic_store(&m.manualTimeline, true);
    uint8_t annexB[256];
    size_t annexLen = 0;
    const uint8_t sc[4] = {0, 0, 0, 1};
    memcpy(annexB + annexLen, sc, 4); annexLen += 4;
    memcpy(annexB + annexLen, g_h264Sps, sizeof(g_h264Sps)); annexLen += sizeof(g_h264Sps);
    memcpy(annexB + annexLen, sc, 4); annexLen += 4;
    memcpy(annexB + annexLen, g_h264Pps, sizeof(g_h264Pps)); annexLen += sizeof(g_h264Pps);
    memcpy(annexB + annexLen, g_h264Idr, sizeof(g_h264Idr)); annexLen += sizeof(g_h264Idr);

    struct garnet_vt_shared_device *shDec = NULL;
    assert(garnet_vt_acquire_shared_device(VK_QUEUE_VIDEO_DECODE_BIT_KHR, true, NULL, mk_inst_proc, &shDec) ==
           VK_SUCCESS);
    struct garnet_vt_decode_engine *eng = NULL;
    const struct garnet_vt_decode_config dCfg = {
        .fourcc = 'avc1', .width = 320, .height = 180, .bitDepth = 8,
        .surfaceOps = make_surface_ops(),
    };
    assert(garnet_vt_decode_engine_create(garnet_vt_shared_device_get(shDec), &dCfg, &eng) == VK_SUCCESS);
    void *engBacking = NULL;
    assert(posix_memalign(&engBacking, 4096, 512u * 300u) == 0);
    const struct garnet_vt_surface engSurf = {
        .id = 9200u, .base = (uintptr_t)engBacking, .owner = engBacking,
        .layout = { .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, .width = 320, .height = 180,
                    .bytes = 512u * 270u, .offset = {0, 512u * 180u}, .pitch = {512, 512} },
    };
    const struct garnet_vt_decode_submit engSub = {
        .bitstream = annexB, .bitstreamBytes = annexLen, .outputSurface = &engSurf,
    };
    uint64_t ef1 = 0, ef2 = 0;
    assert(garnet_vt_decode_engine_submit(eng, &engSub, &ef1) == VK_SUCCESS && ef1 > 0);
    assert(garnet_vt_decode_engine_submit(eng, &engSub, &ef2) == VK_SUCCESS && ef2 > ef1);
    assert(atomic_load(&m.videoSubmitCount) == 2u);
    assert(atomic_load(&m.transferSubmitCount) == 0u);
    atomic_store(&m.completedTimeline, UINT64_MAX);
    assert(garnet_vt_decode_engine_flush(eng, GARNET_VT_DEFAULT_TIMEOUT_NS) == VK_SUCCESS);
    assert(atomic_load(&m.transferSubmitCount) == 2u);
    garnet_vt_decode_engine_destroy(eng);
    garnet_vt_release_shared_device(shDec);
    free(engBacking);

    /* (c) VTDecoderSessionGetPixelBufferPool preference, compatibility validation, and clean fallback. */
    const struct garnet_vt_surface nv12Surf = {
        .id = 77u, .base = 0x10000u, .owner = (void *)0x10000u,
        .layout = { .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, .width = 1920, .height = 1080,
                    .bytes = 1920u * 1620u, .offset = {0, 1920u * 1080u}, .pitch = {1920, 1920} },
    };
    const VkExtent2D vis1080 = { 1920, 1080 };
    const VkExtent2D coded1088 = { 1920, 1088 };
    assert(garnet_vt_surface_matches_output(&nv12Surf, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
                                            vis1080, coded1088, GARNET_VT_PIXFMT_420V, GARNET_VT_PIXFMT_420V));
    assert(!garnet_vt_surface_matches_output(&nv12Surf, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
                                             vis1080, coded1088, GARNET_VT_PIXFMT_420F, GARNET_VT_PIXFMT_420V));
    assert(!garnet_vt_surface_matches_output(&nv12Surf, VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16,
                                             vis1080, coded1088, GARNET_VT_PIXFMT_X420, GARNET_VT_PIXFMT_X420));
    assert(!garnet_vt_surface_matches_output(&nv12Surf, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
                                             (VkExtent2D){ 960, 540 }, coded1088,
                                             GARNET_VT_PIXFMT_420V, GARNET_VT_PIXFMT_420V));
    assert(!garnet_vt_surface_matches_output(&nv12Surf, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
                                             vis1080, (VkExtent2D){ 1920, 1000 },
                                             GARNET_VT_PIXFMT_420V, GARNET_VT_PIXFMT_420V));

    const struct mock_pixbuf goodPb = { .surface = nv12Surf, .fourcc = GARNET_VT_PIXFMT_420V };
    struct mock_pixbuf badBgraPb = { .surface = nv12Surf, .fourcc = GARNET_VT_PIXFMT_BGRA };
    badBgraPb.surface.layout.format = VK_FORMAT_B8G8R8A8_UNORM;

    const struct garnet_vt_pixel_alloc_ops fullOps = {
        .sessionPoolCreate = mock_session_pool_pb,
        .fallbackPoolCreate = mock_fallback_pool_pb,
        .validateBuffer = mock_validate_pb,
        .releaseBuffer = mock_release_pb,
    };

    /* Case 1: Prefer VTDecoderSessionGetPixelBufferPool when available & compatible. */
    struct mock_pixalloc_ctx pctx = {
        .expectedFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
        .visible = vis1080, .coded = coded1088, .expectedFourcc = GARNET_VT_PIXFMT_420V,
        .sessionPoolStatus = GARNET_VT_STATUS_OK, .sessionPoolProto = goodPb,
        .fallbackPoolStatus = GARNET_VT_STATUS_OK, .fallbackPoolProto = goodPb,
    };
    struct garnet_vt_pixel_alloc_state astate = {0};
    void *chosen = NULL;
    enum garnet_vt_pixel_source src = GARNET_VT_PIXEL_SOURCE_NONE;
    assert(garnet_vt_select_pixel_buffer(&fullOps, &pctx, &astate, &chosen, &src) == GARNET_VT_STATUS_OK);
    assert(src == GARNET_VT_PIXEL_SOURCE_SESSION_POOL && chosen != NULL);
    assert(pctx.sessionPoolCalls == 1u && pctx.fallbackPoolCalls == 0u);
    mock_release_pb(&pctx, chosen);

    /* Transient failure after prior success falls back for 1 frame without permanently disabling sessionPool. */
    pctx.sessionPoolStatus = GARNET_VT_STATUS_ALLOC_FAILED;
    assert(garnet_vt_select_pixel_buffer(&fullOps, &pctx, &astate, &chosen, &src) == GARNET_VT_STATUS_OK);
    assert(src == GARNET_VT_PIXEL_SOURCE_FALLBACK_POOL && !astate.sessionDisabled);
    mock_release_pb(&pctx, chosen);
    pctx.sessionPoolStatus = GARNET_VT_STATUS_OK;
    assert(garnet_vt_select_pixel_buffer(&fullOps, &pctx, &astate, &chosen, &src) == GARNET_VT_STATUS_OK);
    assert(src == GARNET_VT_PIXEL_SOURCE_SESSION_POOL);
    mock_release_pb(&pctx, chosen);
    assert(pctx.liveBuffers == 0u);

    /* Case 2: Initial sessionPool failure latches sessionDisabled and uses fallbackPool directly thereafter. */
    pctx = (struct mock_pixalloc_ctx){
        .expectedFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
        .visible = vis1080, .coded = coded1088, .expectedFourcc = GARNET_VT_PIXFMT_420V,
        .sessionPoolStatus = GARNET_VT_STATUS_ALLOC_FAILED, .sessionPoolProto = goodPb,
        .fallbackPoolStatus = GARNET_VT_STATUS_OK, .fallbackPoolProto = goodPb,
    };
    astate = (struct garnet_vt_pixel_alloc_state){0};
    assert(garnet_vt_select_pixel_buffer(&fullOps, &pctx, &astate, &chosen, &src) == GARNET_VT_STATUS_OK);
    assert(src == GARNET_VT_PIXEL_SOURCE_FALLBACK_POOL && astate.sessionDisabled);
    mock_release_pb(&pctx, chosen);
    assert(garnet_vt_select_pixel_buffer(&fullOps, &pctx, &astate, &chosen, &src) == GARNET_VT_STATUS_OK);
    assert(src == GARNET_VT_PIXEL_SOURCE_FALLBACK_POOL && pctx.sessionPoolCalls == 1u && pctx.fallbackPoolCalls == 2u);
    mock_release_pb(&pctx, chosen);
    assert(pctx.liveBuffers == 0u);

    /* Case 3: Incompatible session pool pixel buffer (BGRA) falls back cleanly and latches sessionDisabled. */
    pctx = (struct mock_pixalloc_ctx){
        .expectedFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
        .visible = vis1080, .coded = coded1088, .expectedFourcc = GARNET_VT_PIXFMT_420V,
        .sessionPoolStatus = GARNET_VT_STATUS_OK, .sessionPoolProto = badBgraPb,
        .fallbackPoolStatus = GARNET_VT_STATUS_OK, .fallbackPoolProto = goodPb,
    };
    astate = (struct garnet_vt_pixel_alloc_state){0};
    assert(garnet_vt_select_pixel_buffer(&fullOps, &pctx, &astate, &chosen, &src) == GARNET_VT_STATUS_OK);
    assert(src == GARNET_VT_PIXEL_SOURCE_FALLBACK_POOL && astate.sessionDisabled);
    assert(pctx.sessionPoolCalls == 1u && pctx.fallbackPoolCalls == 1u);
    mock_release_pb(&pctx, chosen);
    assert(garnet_vt_select_pixel_buffer(&fullOps, &pctx, &astate, &chosen, &src) == GARNET_VT_STATUS_OK);
    assert(src == GARNET_VT_PIXEL_SOURCE_FALLBACK_POOL && pctx.sessionPoolCalls == 1u && pctx.fallbackPoolCalls == 2u);
    mock_release_pb(&pctx, chosen);
    assert(pctx.liveBuffers == 0u);

    /* Case 4: Incompatible fallback buffer releases and fails closed. */
    pctx.fallbackPoolProto = badBgraPb;
    assert(garnet_vt_select_pixel_buffer(&fullOps, &pctx, &astate, &chosen, &src) == GARNET_VT_STATUS_MALFUNCTION);
    assert(chosen == NULL && src == GARNET_VT_PIXEL_SOURCE_NONE && pctx.liveBuffers == 0u);

    assert(atomic_load(&mockOwnerRefs) == 0);
    assert(atomic_load(&m.liveSessions) == 0 && atomic_load(&m.liveParams) == 0 &&
           atomic_load(&m.liveImages) == 0 && atomic_load(&m.liveViews) == 0 &&
           atomic_load(&m.liveBuffers) == 0 && atomic_load(&m.liveMemories) == 0 &&
           atomic_load(&m.liveCmdPools) == 0 && atomic_load(&m.liveSemaphores) == 0 &&
           atomic_load(&m.liveQueryPools) == 0);
}

/* ---------- 8. Async BO Eviction Cleanup & Monotonic TTL Video-Allowed Cache ---------- */

static struct {
    pthread_t callerThread;
    pthread_mutex_t lock;
    pthread_cond_t enteredCond;
    pthread_cond_t releaseCond;
    bool gateHold;
    bool workerBlocked;
    _Atomic unsigned otherThreadFrees;
    _Atomic bool destroyReturned;
} g_asyncEvict = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .enteredCond = PTHREAD_COND_INITIALIZER,
    .releaseCond = PTHREAD_COND_INITIALIZER,
};

static VKAPI_ATTR void VKAPI_CALL async_evict_free_mem(VkDevice d, VkDeviceMemory mem,
                                                       const VkAllocationCallbacks *a) {
    assert(atomic_load(&m.destroyedDevices) == 0u);
    const bool onOtherThread = !pthread_equal(pthread_self(), g_asyncEvict.callerThread);
    if (onOtherThread) {
        atomic_fetch_add(&g_asyncEvict.otherThreadFrees, 1u);
        pthread_mutex_lock(&g_asyncEvict.lock);
        if (g_asyncEvict.gateHold) {
            g_asyncEvict.workerBlocked = true;
            pthread_cond_broadcast(&g_asyncEvict.enteredCond);
            while (g_asyncEvict.gateHold)
                pthread_cond_wait(&g_asyncEvict.releaseCond, &g_asyncEvict.lock);
        }
        pthread_mutex_unlock(&g_asyncEvict.lock);
    }
    mk_free_mem(d, mem, a);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL async_evict_dev_proc(VkDevice dev, const char *name) {
    if (!strcmp(name, "vkFreeMemory")) return (PFN_vkVoidFunction)async_evict_free_mem;
    return mk_dev_proc(dev, name);
}

static void *release_async_evict_gate_thread(void *arg) {
    (void)arg;
    usleep(5000);
    /* cache_destroy MUST still be blocked waiting for the in-flight worker vkFreeMemory. */
    assert(!atomic_load(&g_asyncEvict.destroyReturned));
    pthread_mutex_lock(&g_asyncEvict.lock);
    g_asyncEvict.gateHold = false;
    pthread_cond_broadcast(&g_asyncEvict.releaseCond);
    pthread_mutex_unlock(&g_asyncEvict.lock);
    return NULL;
}

struct mock_allowed_ctx {
    _Atomic bool allow;
    _Atomic unsigned evalCount;
    _Atomic unsigned forceRefreshCount;
};

static bool mock_allowed_eval(bool forceRefresh, void *ctxPtr) {
    struct mock_allowed_ctx *ctx = ctxPtr;
    atomic_fetch_add(&ctx->evalCount, 1u);
    if (forceRefresh) atomic_fetch_add(&ctx->forceRefreshCount, 1u);
    return atomic_load(&ctx->allow);
}

struct allowed_stress_arg {
    struct garnet_vt_allowed_cache *cache;
    struct mock_allowed_ctx *ctx;
    _Atomic uint64_t *clockNs;
    uint32_t threadIdx;
};

static void *allowed_cache_stress_worker(void *argPtr) {
    struct allowed_stress_arg *arg = argPtr;
    for (uint32_t i = 0; i < 1000u; ++i) {
        const uint64_t now = atomic_fetch_add(arg->clockNs, 5000000ull);
        const bool force = (arg->threadIdx == 0u && (i % 128u) == 0u);
        const bool ok = garnet_vt_allowed_cache_eval(arg->cache, now, GARNET_VT_ALLOWED_CACHE_TTL_NS,
                                                     force, mock_allowed_eval, arg->ctx);
        assert(ok);
    }
    return NULL;
}

static void test_async_import_eviction_and_allowed_ttl_cache(void) {
    /* (a) Async off-critical-path BO eviction + synchronous drain barrier on cache destroy. */
    mock_init();
    atomic_store(&mockOwnerRefs, 0);
    atomic_store(&m.manualTimeline, false);

    g_asyncEvict.callerThread = pthread_self();
    pthread_mutex_lock(&g_asyncEvict.lock);
    g_asyncEvict.gateHold = true;
    g_asyncEvict.workerBlocked = false;
    pthread_mutex_unlock(&g_asyncEvict.lock);
    atomic_store(&g_asyncEvict.otherThreadFrees, 0u);
    atomic_store(&g_asyncEvict.destroyReturned, false);

    struct garnet_vt_device dev;
    assert(garnet_vt_acquire_device(&dev, NULL, mk_inst_proc, VK_QUEUE_VIDEO_DECODE_BIT_KHR, true) == VK_SUCCESS);
    struct garnet_vt_import_device imp;
    init_mock_imports(&dev.handles, &imp);
    imp.proc = async_evict_dev_proc;
    assert(garnet_vt_import_async_init(&imp));

    const uint32_t totalSurfaces = GARNET_VT_IMPORT_SLOTS + 4u;
    void *backings[GARNET_VT_IMPORT_SLOTS + 4u] = {0};
    struct garnet_vt_surface surfs[GARNET_VT_IMPORT_SLOTS + 4u];
    const VkImage img = (VkImage)(uintptr_t)0x5555;
    const VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0x6666;
    for (uint32_t i = 0; i < totalSurfaces; ++i) {
        assert(posix_memalign(&backings[i], 4096, 65536u) == 0);
        surfs[i] = (struct garnet_vt_surface){
            .id = 5000u + i,
            .base = (uintptr_t)backings[i],
            .owner = backings[i],
            .layout = { .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, .width = 128, .height = 64,
                        .bytes = 128u * 96u, .offset = {0, 128u * 64u}, .pitch = {128, 128} },
        };
    }

    /* Warm all 24 slots: zero evictions, background thread stays unspawned. */
    for (uint32_t i = 0; i < GARNET_VT_IMPORT_SLOTS; ++i) {
        struct garnet_vt_frame frame;
        assert(garnet_vt_prepare_frame(&imp, &surfs[i], img, cmd, true, &frame) == VK_SUCCESS);
        assert(garnet_vt_retire_frame(&imp, &frame, 0) == VK_SUCCESS);
    }
    assert(imp.evictions == 0u && !imp.cleanup.threadStarted);
    assert(atomic_load(&m.liveBuffers) == GARNET_VT_IMPORT_SLOTS);
    assert(atomic_load(&m.liveMemories) == GARNET_VT_IMPORT_SLOTS);
    assert(atomic_load(&mockOwnerRefs) == (int)GARNET_VT_IMPORT_SLOTS);

    /* Evict 4 entries while worker is gated inside vkFreeMemory: caller MUST NOT block! */
    for (uint32_t i = GARNET_VT_IMPORT_SLOTS; i < totalSurfaces; ++i) {
        struct garnet_vt_frame frame;
        assert(garnet_vt_prepare_frame(&imp, &surfs[i], img, cmd, true, &frame) == VK_SUCCESS);
        assert(frame.transfers.evictedCount == 1u);
        assert(garnet_vt_retire_frame(&imp, &frame, 0) == VK_SUCCESS);
    }
    assert(imp.evictions == 4u);

    /* Confirm worker thread picked up the first eviction on a non-caller thread. */
    pthread_mutex_lock(&g_asyncEvict.lock);
    while (!g_asyncEvict.workerBlocked)
        pthread_cond_wait(&g_asyncEvict.enteredCond, &g_asyncEvict.lock);
    pthread_mutex_unlock(&g_asyncEvict.lock);
    assert(atomic_load(&g_asyncEvict.otherThreadFrees) >= 1u);

    /* Release gate shortly after entering cache_destroy to prove synchronous teardown barrier. */
    pthread_t releaser;
    assert(pthread_create(&releaser, NULL, release_async_evict_gate_thread, NULL) == 0);
    assert(garnet_vt_import_cache_destroy(&imp));
    atomic_store(&g_asyncEvict.destroyReturned, true);
    assert(pthread_join(releaser, NULL) == 0);

    /* All 4 evicted BOs freed on background worker; all 24 remaining freed on purge; zero leaks before vkDestroyDevice. */
    assert(atomic_load(&g_asyncEvict.otherThreadFrees) == 4u);
    assert(imp.cleanup.asyncEnqueued == 4u && imp.cleanup.asyncDestroyed == 4u);
    assert(!imp.cleanup.initialized && !imp.cleanup.threadStarted);
    assert(atomic_load(&m.liveBuffers) == 0u && atomic_load(&m.liveMemories) == 0u);
    assert(atomic_load(&mockOwnerRefs) == 0);
    /* Double destroy is a safe no-op. */
    assert(garnet_vt_import_cache_destroy(&imp));

    pthread_mutex_destroy(&imp.lock);
    garnet_vt_release_device(&dev);
    assert(atomic_load(&m.destroyedDevices) == 1u);
    for (uint32_t i = 0; i < totalSurfaces; ++i) free(backings[i]);

    /* (b) garnet_vt_allowed_cache_eval() 2 s monotonic TTL caching, expiry, forceRefresh, and MT safety. */
    struct garnet_vt_allowed_cache cache = GARNET_VT_ALLOWED_CACHE_INIT;
    struct mock_allowed_ctx actx = { .allow = true, .evalCount = 0u, .forceRefreshCount = 0u };
    const uint64_t t0 = 10000000000ull; /* 10.0 s */
    assert(garnet_vt_allowed_cache_eval(&cache, t0, GARNET_VT_ALLOWED_CACHE_TTL_NS,
                                        false, mock_allowed_eval, &actx) == true);
    assert(atomic_load(&actx.evalCount) == 1u);

    /* 120 frames across [10.0 s, 11.999999 s] hit cache with zero re-evaluations. */
    for (uint64_t f = 0; f < 120u; ++f) {
        const uint64_t ts = t0 + f * 16666666ull;
        assert(garnet_vt_allowed_cache_eval(&cache, ts, GARNET_VT_ALLOWED_CACHE_TTL_NS,
                                            false, mock_allowed_eval, &actx) == true);
    }
    assert(atomic_load(&actx.evalCount) == 1u);

    /* Kill-file toggle stays cached until TTL boundary, then re-evaluates at t0 + 2.0 s. */
    atomic_store(&actx.allow, false);
    assert(garnet_vt_allowed_cache_eval(&cache, t0 + GARNET_VT_ALLOWED_CACHE_TTL_NS - 4ull,
                                        GARNET_VT_ALLOWED_CACHE_TTL_NS,
                                        false, mock_allowed_eval, &actx) == true);
    assert(atomic_load(&actx.evalCount) == 1u);
    assert(garnet_vt_allowed_cache_eval(&cache, t0 + GARNET_VT_ALLOWED_CACHE_TTL_NS,
                                        GARNET_VT_ALLOWED_CACHE_TTL_NS,
                                        false, mock_allowed_eval, &actx) == false);
    assert(atomic_load(&actx.evalCount) == 2u);
    assert(garnet_vt_allowed_cache_eval(&cache, t0 + GARNET_VT_ALLOWED_CACHE_TTL_NS + 500000000ull,
                                        GARNET_VT_ALLOWED_CACHE_TTL_NS,
                                        false, mock_allowed_eval, &actx) == false);
    assert(atomic_load(&actx.evalCount) == 2u);

    /* forceRefresh bypasses TTL immediately and advances the cached timestamp. */
    atomic_store(&actx.allow, true);
    const uint64_t tRefresh = t0 + GARNET_VT_ALLOWED_CACHE_TTL_NS + 500000000ull;
    assert(garnet_vt_allowed_cache_eval(&cache, tRefresh, GARNET_VT_ALLOWED_CACHE_TTL_NS,
                                        true, mock_allowed_eval, &actx) == true);
    assert(atomic_load(&actx.evalCount) == 3u && atomic_load(&actx.forceRefreshCount) == 1u);
    assert(garnet_vt_allowed_cache_eval(&cache, tRefresh + 1500000000ull, GARNET_VT_ALLOWED_CACHE_TTL_NS,
                                        false, mock_allowed_eval, &actx) == true);
    assert(atomic_load(&actx.evalCount) == 3u);
    assert(garnet_vt_allowed_cache_eval(&cache, tRefresh + GARNET_VT_ALLOWED_CACHE_TTL_NS,
                                        GARNET_VT_ALLOWED_CACHE_TTL_NS,
                                        false, mock_allowed_eval, &actx) == true);
    assert(atomic_load(&actx.evalCount) == 4u);

    /* Backward clock edge case fails open to re-evaluation without unsigned underflow. */
    assert(garnet_vt_allowed_cache_eval(&cache, 0ull, GARNET_VT_ALLOWED_CACHE_TTL_NS,
                                        false, mock_allowed_eval, &actx) == true);
    assert(atomic_load(&actx.evalCount) == 5u);
    /* Timestamp 0 itself is valid and cached within TTL. */
    assert(garnet_vt_allowed_cache_eval(&cache, 1000000ull, GARNET_VT_ALLOWED_CACHE_TTL_NS,
                                        false, mock_allowed_eval, &actx) == true);
    assert(atomic_load(&actx.evalCount) == 5u);

    /* Concurrent multi-thread stress across TTL expiry and forceRefresh under ASan+UBSan. */
    struct garnet_vt_allowed_cache mtCache = GARNET_VT_ALLOWED_CACHE_INIT;
    struct mock_allowed_ctx mtCtx = { .allow = true, .evalCount = 0u, .forceRefreshCount = 0u };
    _Atomic uint64_t mtClock = 1000000000ull;
    pthread_t workers[4];
    struct allowed_stress_arg args[4];
    for (uint32_t i = 0; i < 4u; ++i) {
        args[i] = (struct allowed_stress_arg){
            .cache = &mtCache, .ctx = &mtCtx, .clockNs = &mtClock, .threadIdx = i,
        };
        assert(pthread_create(&workers[i], NULL, allowed_cache_stress_worker, &args[i]) == 0);
    }
    for (uint32_t i = 0; i < 4u; ++i) assert(pthread_join(workers[i], NULL) == 0);
    /* 4000 calls spanning ~20 s + ~8 forced refreshes: far fewer than 4000 evals! */
    assert(atomic_load(&mtCtx.evalCount) >= 8u && atomic_load(&mtCtx.evalCount) < 100u);
    pthread_mutex_destroy(&mtCache.lock);
    pthread_mutex_destroy(&cache.lock);
}

/* ---------- Suite 9: Adaptive memory placement, non-destructive ring growth, process import budget ---------- */

static struct {
    VkResult failAboveSize;
    VkDeviceSize failThreshold;
    VkDeviceSize lastBufferSize;
    uint32_t allocCalls;
    uint32_t failOnceErr;
    uint32_t failOnceRemaining;
    uint64_t nextHandle;
    uint64_t liveMemories;
    uint32_t lastMemType;
} g_budget_mock;

static VkResult VKAPI_CALL budget_mock_create_buffer(VkDevice d, const VkBufferCreateInfo *ci,
                                                     const VkAllocationCallbacks *ac, VkBuffer *out) {
    (void)d; (void)ac;
    g_budget_mock.lastBufferSize = ci ? ci->size : 4096u;
    *out = (VkBuffer)(uintptr_t)(++g_budget_mock.nextHandle);
    return VK_SUCCESS;
}

static void VKAPI_CALL budget_mock_destroy_buffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks *ac) {
    (void)d; (void)b; (void)ac;
}

static void VKAPI_CALL budget_mock_get_buf_reqs2(VkDevice d, const VkBufferMemoryRequirementsInfo2 *info,
                                                 VkMemoryRequirements2 *reqs) {
    (void)d; (void)info;
    reqs->memoryRequirements.size = g_budget_mock.lastBufferSize ? g_budget_mock.lastBufferSize : 4096u;
    reqs->memoryRequirements.alignment = 4096;
    reqs->memoryRequirements.memoryTypeBits = 0x7fu;
}

static VkResult VKAPI_CALL budget_mock_get_host_props(VkDevice d, VkExternalMemoryHandleTypeFlagBits ht,
                                                      const void *ptr, VkMemoryHostPointerPropertiesEXT *props) {
    (void)d; (void)ht; (void)ptr;
    props->memoryTypeBits = (1u << 2);
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL budget_mock_alloc_memory(VkDevice d, const VkMemoryAllocateInfo *ai,
                                                    const VkAllocationCallbacks *ac, VkDeviceMemory *out) {
    (void)d; (void)ac;
    ++g_budget_mock.allocCalls;
    g_budget_mock.lastMemType = ai->memoryTypeIndex;
    if (g_budget_mock.failOnceRemaining > 0u) {
        --g_budget_mock.failOnceRemaining;
        return (VkResult)g_budget_mock.failOnceErr;
    }
    if (g_budget_mock.failThreshold && ai->allocationSize > g_budget_mock.failThreshold)
        return g_budget_mock.failAboveSize;
    ++g_budget_mock.liveMemories;
    *out = (VkDeviceMemory)(uintptr_t)(++g_budget_mock.nextHandle);
    return VK_SUCCESS;
}

static void VKAPI_CALL budget_mock_free_memory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *ac) {
    (void)d; (void)ac;
    if (m && g_budget_mock.liveMemories > 0u) --g_budget_mock.liveMemories;
}

static VkResult VKAPI_CALL budget_mock_bind_buffer(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize off) {
    (void)d; (void)b; (void)m; (void)off;
    return VK_SUCCESS;
}

static uint8_t g_budget_map_buf[64];
static VkResult VKAPI_CALL budget_mock_map_memory(VkDevice d, VkDeviceMemory m, VkDeviceSize off, VkDeviceSize sz,
                                                  VkMemoryMapFlags flags, void **pp) {
    (void)d; (void)m; (void)off; (void)sz; (void)flags;
    *pp = g_budget_map_buf;
    return VK_SUCCESS;
}

static void VKAPI_CALL budget_mock_unmap_memory(VkDevice d, VkDeviceMemory m) { (void)d; (void)m; }

static void VKAPI_CALL budget_mock_cmd_copy_img_to_buf(VkCommandBuffer cb, VkImage img, VkImageLayout l,
                                                       VkBuffer buf, uint32_t cnt, const VkBufferImageCopy *r) {
    (void)cb; (void)img; (void)l; (void)buf; (void)cnt; (void)r;
}

static VkPhysicalDeviceMemoryProperties g_budget_mem_props;
static void VKAPI_CALL budget_mock_get_mem_props(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties *out) {
    (void)pd;
    *out = g_budget_mem_props;
}

static PFN_vkVoidFunction VKAPI_CALL budget_mock_dev_proc(VkDevice d, const char *name) {
    (void)d;
    if (strcmp(name, "vkCreateBuffer") == 0) return (PFN_vkVoidFunction)budget_mock_create_buffer;
    if (strcmp(name, "vkDestroyBuffer") == 0) return (PFN_vkVoidFunction)budget_mock_destroy_buffer;
    if (strcmp(name, "vkGetBufferMemoryRequirements2") == 0) return (PFN_vkVoidFunction)budget_mock_get_buf_reqs2;
    if (strcmp(name, "vkGetMemoryHostPointerPropertiesEXT") == 0) return (PFN_vkVoidFunction)budget_mock_get_host_props;
    if (strcmp(name, "vkAllocateMemory") == 0) return (PFN_vkVoidFunction)budget_mock_alloc_memory;
    if (strcmp(name, "vkFreeMemory") == 0) return (PFN_vkVoidFunction)budget_mock_free_memory;
    if (strcmp(name, "vkBindBufferMemory") == 0) return (PFN_vkVoidFunction)budget_mock_bind_buffer;
    if (strcmp(name, "vkMapMemory") == 0) return (PFN_vkVoidFunction)budget_mock_map_memory;
    if (strcmp(name, "vkUnmapMemory") == 0) return (PFN_vkVoidFunction)budget_mock_unmap_memory;
    if (strcmp(name, "vkCmdCopyImageToBuffer") == 0) return (PFN_vkVoidFunction)budget_mock_cmd_copy_img_to_buf;
    return NULL;
}

static PFN_vkVoidFunction VKAPI_CALL budget_mock_inst_proc(VkInstance inst, const char *name) {
    (void)inst;
    if (strcmp(name, "vkGetPhysicalDeviceMemoryProperties") == 0) return (PFN_vkVoidFunction)budget_mock_get_mem_props;
    return NULL;
}

static void budget_noop_retain(const void *p) { (void)p; }
static void budget_noop_release(const void *p) { (void)p; }

static VkPhysicalDeviceMemoryProperties make_radv_mem_props(uint64_t visVramBytes) {
    VkPhysicalDeviceMemoryProperties p = {0};
    p.memoryHeapCount = 3;
    p.memoryHeaps[0].size = 16ull << 30; /* VRAM */
    p.memoryHeaps[0].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
    p.memoryHeaps[1].size = 3584ull << 20; /* GTT */
    p.memoryHeaps[2].size = visVramBytes; /* Visible VRAM */
    p.memoryHeaps[2].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;

    p.memoryTypeCount = 7;
    p.memoryTypes[0] = (VkMemoryType){ VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0 };
    p.memoryTypes[1] = (VkMemoryType){ VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0 };
    p.memoryTypes[2] = (VkMemoryType){ VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1 };
    p.memoryTypes[3] = (VkMemoryType){ VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 2 };
    p.memoryTypes[4] = (VkMemoryType){ VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 2 };
    p.memoryTypes[5] = (VkMemoryType){ VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                       VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 1 };
    p.memoryTypes[6] = (VkMemoryType){ VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                       VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 1 };
    return p;
}

static void test_memory_ranking_ring_growth_and_process_import_budget(void) {
    /* 1. Full-BAR vs Small-BAR host & session memory ranking. */
    const VkPhysicalDeviceMemoryProperties fullBar = make_radv_mem_props(16ull << 30);
    const VkPhysicalDeviceMemoryProperties smallBar = make_radv_mem_props(256ull << 20);
    uint32_t ranked[VK_MAX_MEMORY_TYPES];

    uint32_t n = garnet_vt_rank_host_memory_types(&fullBar, 0x7fu, true, ranked);
    assert(n == 5u && ranked[0] == 3u && ranked[1] == 4u && ranked[2] == 2u && ranked[3] == 5u && ranked[4] == 6u);

    n = garnet_vt_rank_host_memory_types(&fullBar, 0x7fu, false, ranked);
    assert(n == 5u && ranked[0] == 5u && ranked[1] == 6u && ranked[2] == 2u && ranked[3] == 3u && ranked[4] == 4u);

    n = garnet_vt_rank_host_memory_types(&smallBar, 0x7fu, true, ranked);
    assert(n == 5u && ranked[0] == 5u && ranked[1] == 6u && ranked[2] == 2u && ranked[3] == 3u && ranked[4] == 4u);

    n = garnet_vt_rank_session_memory_types(&fullBar, 0x7fu, ranked);
    assert(n == 7u && ranked[0] == 0u && ranked[1] == 1u && ranked[2] == 3u && ranked[3] == 4u);

    n = garnet_vt_rank_session_memory_types(&smallBar, 0x7fu, ranked);
    assert(n == 7u && ranked[0] == 0u && ranked[1] == 1u && ranked[2] == 2u && ranked[5] == 3u && ranked[6] == 4u);

    /* 2. Short NAL prefix expansion bound. */
    assert(garnet_vt_h26x_max_packed_bytes(1000u, 4u, 256u) == 1024u);
    assert(garnet_vt_h26x_max_packed_bytes(1000u, 2u, 256u) >= 1668u);
    assert(garnet_vt_h26x_max_packed_bytes(1000u, 1u, 256u) >= 2500u);

    /* 3. Non-destructive ring bitstream growth, reuse, and 2x->exact OOM downgrade. */
    memset(&g_budget_mock, 0, sizeof(g_budget_mock));
    g_budget_mem_props = fullBar;
    struct garnet_video_device vdev = {
        .instance = (VkInstance)(uintptr_t)0x11,
        .physicalDevice = (VkPhysicalDevice)(uintptr_t)0x22,
        .device = (VkDevice)(uintptr_t)0x33,
        .getInstanceProcAddr = budget_mock_inst_proc,
        .getDeviceProcAddr = budget_mock_dev_proc,
    };
    struct garnet_vt_session sess = {
        .handle = (VkVideoSessionKHR)(uintptr_t)0x44,
        .operation = VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR,
        .bitstreamSizeAlignment = 4096u,
    };
    VkVideoProfileInfoKHR prof = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR,
        .videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR,
    };
    struct garnet_vt_ring_slot slot = {0};
    assert(garnet_vt_ring_ensure_bitstream(&vdev, &sess, &prof, &slot, 8192u, 1u << 20) == VK_SUCCESS);
    assert(g_budget_mock.lastMemType == 3u); /* Full-BAR decode picks visible VRAM first! */
    const VkBuffer firstBuf = slot.bitstream.buffer;
    const uint32_t allocsAfterFirst = g_budget_mock.allocCalls;
    /* Request 12 KiB: 2x would be 24 KiB > 16 KiB, but 12 KiB fits in 16 KiB -> zero realloc! */
    assert(garnet_vt_ring_ensure_bitstream(&vdev, &sess, &prof, &slot, 12288u, 1u << 20) == VK_SUCCESS);
    assert(slot.bitstream.buffer == firstBuf && g_budget_mock.allocCalls == allocsAfterFirst);

    /* 2x OOM downgrades to exact minAligned size and succeeds. */
    g_budget_mock.failThreshold = 32768u;
    g_budget_mock.failAboveSize = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    assert(garnet_vt_ring_ensure_bitstream(&vdev, &sess, &prof, &slot, 32768u, 1u << 20) == VK_SUCCESS);
    assert(slot.bitstream.bytes == 32768u);
    const VkBuffer secondBuf = slot.bitstream.buffer;
    /* Total OOM on grow keeps existing bitstream buffer intact. */
    g_budget_mock.failThreshold = 32768u;
    assert(garnet_vt_ring_ensure_bitstream(&vdev, &sess, &prof, &slot, 65536u, 1u << 20) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
    assert(slot.bitstream.buffer == secondBuf && slot.bitstream.bytes == 32768u);
    g_budget_mock.failThreshold = 0;
    garnet_vt_destroy_bitstream(&vdev, &slot.bitstream);

    /* 4. Process-wide 768 MiB import budget, cross-session LRU eviction, and OOM self-reclaim. */
    assert(garnet_vt_import_process_held_bytes() == 0u);
    struct garnet_vt_import_device devA = {
        .instance = vdev.instance, .physicalDevice = vdev.physicalDevice, .device = vdev.device,
        .instanceProc = budget_mock_inst_proc, .proc = budget_mock_dev_proc,
        .alignment = 4096u, .retain = budget_noop_retain, .release = budget_noop_release,
    };
    struct garnet_vt_import_device devB = devA;
    assert(pthread_mutex_init(&devA.lock, NULL) == 0);
    assert(pthread_mutex_init(&devB.lock, NULL) == 0);

    /* 4K 10-bit P010 surface ~24.88 MiB (3840*2160*3 bytes aligned). Use 3840x2160 P010 -> ~25 MiB. */
    struct garnet_vt_surface surf = {
        .layout = {
            .width = 3840u, .height = 2160u,
            .format = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16,
            .offset = { 0u, 3840u * 2u * 2160u },
            .pitch = { 3840u * 2u, 3840u * 2u },
            .bytes = 3840u * 2u * 2160u * 3u / 2u,
        },
        .owner = (const void *)(uintptr_t)0x9001,
    };
    const VkCommandBuffer dummyCmd = (VkCommandBuffer)(uintptr_t)0x55;
    const VkImage dummyImg = (VkImage)(uintptr_t)0x66;

    /* Fill devA with 20 idle 4K surfaces (~475 MiB). */
    for (uint32_t i = 0; i < 20u; ++i) {
        surf.id = 100u + i;
        surf.base = 0x10000000ull + (uint64_t)i * 0x2000000ull;
        struct garnet_vt_transfer_batch batch = {0};
        assert(garnet_vt_record_transfer(&devA, &surf, dummyCmd, dummyImg,
                                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, true, &batch) == VK_SUCCESS);
        garnet_vt_release_memory(&devA, batch.memory);
        assert(garnet_vt_import_process_held_bytes() <= GARNET_VT_PROCESS_IMPORT_BUDGET);
    }
    const uint64_t evictionsBeforeB = devA.evictions;
    /* Now fill devB with 20 4K surfaces (~475 MiB -> combined 950 MiB > 768 MiB).
     * Process budget must evict devA's idle surfaces first so total stays <= 768 MiB. */
    for (uint32_t i = 0; i < 20u; ++i) {
        surf.id = 200u + i;
        surf.base = 0x50000000ull + (uint64_t)i * 0x2000000ull;
        struct garnet_vt_transfer_batch batch = {0};
        assert(garnet_vt_record_transfer(&devB, &surf, dummyCmd, dummyImg,
                                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, true, &batch) == VK_SUCCESS);
        garnet_vt_release_memory(&devB, batch.memory);
        assert(garnet_vt_import_process_held_bytes() <= GARNET_VT_PROCESS_IMPORT_BUDGET);
    }
    assert(devA.evictions > evictionsBeforeB);

    /* OOM self-reclaim retry: inject one RADV -ENOMEM (VK_ERROR_INVALID_EXTERNAL_HANDLE) on alloc. */
    g_budget_mock.failOnceErr = (uint32_t)VK_ERROR_INVALID_EXTERNAL_HANDLE;
    g_budget_mock.failOnceRemaining = 1u;
    surf.id = 300u;
    surf.base = 0x90000000ull;
    struct garnet_vt_transfer_batch retryBatch = {0};
    assert(garnet_vt_record_transfer(&devB, &surf, dummyCmd, dummyImg,
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, true, &retryBatch) == VK_SUCCESS);
    garnet_vt_release_memory(&devB, retryBatch.memory);
    assert(g_budget_mock.failOnceRemaining == 0u);

    assert(garnet_vt_import_purge(&devA));
    assert(garnet_vt_import_purge(&devB));
    g_budget_mock.failOnceErr = (uint32_t)VK_ERROR_OUT_OF_HOST_MEMORY;
    g_budget_mock.failOnceRemaining = 2u;
    for (uint32_t attempt = 0; attempt < 2u; ++attempt) {
        struct garnet_vt_transfer_batch failed = {0};
        assert(garnet_vt_record_transfer(&devA, &surf, dummyCmd, dummyImg,
                                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, true, &failed) == VK_ERROR_OUT_OF_HOST_MEMORY);
        assert(garnet_vt_import_process_held_bytes() == 0u);
    }
    VkDeviceMemory pinned[32];
    for (uint32_t index = 0; index <= 32u; ++index) {
        surf.id = 400u + index;
        surf.base = 0x10000000ull + (uint64_t)index * 0x2000000ull;
        struct garnet_vt_transfer_batch batch = {0};
        const VkResult result = garnet_vt_record_transfer(index % 2u ? &devA : &devB, &surf, dummyCmd, dummyImg,
                                                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, true, &batch);
        assert(garnet_vt_import_process_held_bytes() <= GARNET_VT_PROCESS_IMPORT_BUDGET);
        if (index < 32u) {
            assert(result == VK_SUCCESS && batch.memory && !batch.usesStaging);
            pinned[index] = batch.memory;
        } else {
            assert(result == VK_ERROR_OUT_OF_DEVICE_MEMORY && !batch.memory);
        }
    }
    for (uint32_t index = 0; index < 32u; ++index)
        garnet_vt_release_memory(index % 2u ? &devA : &devB, pinned[index]);

    assert(garnet_vt_import_purge(&devA));
    assert(garnet_vt_import_purge(&devB));
    assert(garnet_vt_import_process_held_bytes() == 0u);
    assert(g_budget_mock.liveMemories == 0u);
    pthread_mutex_destroy(&devA.lock);
    pthread_mutex_destroy(&devB.lock);
}

static void test_vt_wine_denylist_and_garnet_vt_zero(void) {
    const uint32_t enabledFlags = GM_GRNT_INFO_FLAG_VIDEO | GARNET_VT_INFO_FLAG_VT_ENABLED;

    /* Kernel-enabled default-ON VT allows normal apps unless explicitly opted out. */
    assert(garnet_vt_video_sharing(GM_PROC_OTHER, NULL, NULL, 200u, enabledFlags));
    assert(garnet_vt_gate_allows(GM_PROC_OTHER, NULL, NULL, GM_KILL_ABSENT, 0,
                                 GM_DENY_NONE, 0, true, 200u, enabledFlags));

    /* GARNET_VT=0 disables VT symmetrically with GARNET_NO_VT=1 even when kernel VT is enabled. */
    assert(!garnet_vt_video_sharing(GM_PROC_OTHER, "0", NULL, 200u, enabledFlags));
    assert(!garnet_vt_video_sharing(GM_PROC_OTHER, NULL, "1", 200u, enabledFlags));
    assert(!garnet_vt_gate_allows(GM_PROC_OTHER, "0", NULL, GM_KILL_ABSENT, 0,
                                  GM_DENY_NONE, 0, true, 200u, enabledFlags));
    assert(!garnet_vt_gate_allows(GM_PROC_OTHER, "1", "1", GM_KILL_ABSENT, 0,
                                  GM_DENY_NONE, 0, true, 200u, enabledFlags));

    /* Wine/CrossOver host executables are denied in the built-in VT denylist. */
    static const char *const kWineProcs[] = {
        "wineloader",
        "wineloader64",
        "wine64-preloader",
        "wine-preloader",
        "wine64",
        "wine",
        "wineserver",
        "/Applications/CrossOver.app/Contents/SharedSupport/CrossOver/bin/wineloader",
    };
    for (size_t i = 0u; i < sizeof(kWineProcs) / sizeof(kWineProcs[0]); ++i) {
        assert(garnet_vt_denylist_builtin_match(NULL, kWineProcs[i]));
        int openErr = -1;
        assert(garnet_vt_denylist_eval(GM_PROC_OTHER, NULL, NULL, kWineProcs[i], &openErr) == GM_DENY_BUILTIN);
        assert(openErr == 0);
    }
    assert(!garnet_vt_denylist_builtin_match("com.apple.Safari", "Safari"));
}

int main(void) {
    test_queue_locking_and_shared_device();
    puts("PASS 1/10 Per-queue VkQueue locking, RADV bundle path, and refcounted shared device");
    test_async_3slot_ring_pipeline();
    puts("PASS 2/10 Bounded 3-slot async decode/encode ring pipeline and clean Flush drain");
    test_fault_recovery_and_async_teardown();
    puts("PASS 3/10 Fault recovery, MalfunctionErr mapping, DPB clear, and async wedged-session teardown");
    test_edge_cases_and_telemetry();
    puts("PASS 4/10 Portrait zero-copy IOSurface, VP9 SVC >2x fail-closed, AV1 10/12-bit + grain, HEVC HDR, 1/fps telemetry");
    test_engine_ignores_hevc_extension_nals();
    test_engine_keeps_references_across_new_pps();
    test_shared_va_gva_engine();
    puts("PASS 5/10 Shared C H.264/HEVC decode & H.264 encode engine interface with concurrent stress");
    test_pr_encoder_pixel_formats_color_and_props();
    puts("PASS 6/10 PR encoder pixel formats, Unspecified color VUI omit, and benign NLE property allowlist");
    test_decoder_lag_fixes_and_deferred_pipeline();
    puts("PASS 7/10 Invalidated async emit, AV1/VP9 write-conflict narrowing, session pixel buffer fallback, deferred VCN0->KCQ");
    test_async_import_eviction_and_allowed_ttl_cache();
    puts("PASS 8/10 Async off-critical-path BO eviction drain and 2 s monotonic TTL video-allowed cache");
    test_memory_ranking_ring_growth_and_process_import_budget();
    puts("PASS 9/10 Adaptive Full/Small-BAR memory ranking, non-destructive ring growth, and process-wide 768 MiB import budget");
    test_vt_wine_denylist_and_garnet_vt_zero();
    puts("PASS 10/10 Wine/CrossOver built-in VT denylist and symmetric GARNET_VT=0 disable");
    puts("ALL 10/10 GARNET-VT CORE HARDENING SUITES PASSED");
    return 0;
}
