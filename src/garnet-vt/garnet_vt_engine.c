#include "garnet_vt_engine.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "garnet_vt_gate.h"
#include "garnet_vt_h264.h"
#include "garnet_vt_h264_encode.h"
#include "garnet_vt_h265.h"
#include "garnet_vt_h265_encode.h"
#include "garnet_vt_nal.h"
#include "garnet_vt_pipeline.h"

#define GARNET_VT_ENGINE_MAX_SLICES 4096u
#define GARNET_VT_ENGINE_MAX_SAMPLE (32u << 20)
#define GARNET_VT_ENGINE_ENC_BS_MIN (4u << 20)

/* ---------- Shared Decode Engine (H.264 / HEVC, Vulkan Video) ---------- */

struct garnet_vt_decode_engine {
    struct garnet_vt_shared_device *sharedOwner;
    struct garnet_video_device handles;
    uint32_t fourcc;
    uint32_t bitDepth;
    bool fullRange;
    VkExtent2D coded;
    VkFormat pixelFormat;
    uint64_t defaultBudgetNs;
    struct garnet_vt_profile profile;
    struct garnet_vt_session video;
    struct garnet_vt_h264_parameters h264;
    struct garnet_vt_h264_dpb h264Dpb;
    struct garnet_vt_h265_parameters h265;
    struct garnet_vt_h265_dpb h265Dpb;
    struct garnet_vt_dpb_image dpb;
    struct garnet_vt_import_device imports;
    struct garnet_vt_ring ring;
    pthread_mutex_t lock;
    bool lockInit;
    bool importLockInit;
    bool sessionReady;
    bool dpbInitialized;
    bool poisoned;
    bool h264HeaderKnown;
    uint64_t h264HeaderHash;
    bool h265HeaderKnown;
    uint64_t h265HeaderHash;
    uint64_t lastRetiredFence;
    uint64_t failedFence;
    uint32_t sliceOffsets[GARNET_VT_ENGINE_MAX_SLICES];
};

static bool init_import_device_from_handles(const struct garnet_video_device *handles,
                                            const struct garnet_vt_surface_ops *ops,
                                            struct garnet_vt_import_device *imports) {
    memset(imports, 0, sizeof(*imports));
    PFN_vkGetPhysicalDeviceProperties2 query = (PFN_vkGetPhysicalDeviceProperties2)
        handles->getInstanceProcAddr(handles->instance, "vkGetPhysicalDeviceProperties2");
    if (!query) return false;
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT,
    };
    VkPhysicalDeviceProperties2 props = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &host,
    };
    query(handles->physicalDevice, &props);
    if (!garnet_vt_import_size(1, host.minImportedHostPointerAlignment)) return false;

    imports->instance = handles->instance;
    imports->physicalDevice = handles->physicalDevice;
    imports->device = handles->device;
    imports->instanceProc = handles->getInstanceProcAddr;
    imports->proc = handles->getDeviceProcAddr;
    imports->alignment = host.minImportedHostPointerAlignment;
    if (ops) {
        imports->retain = ops->retain;
        imports->release = ops->release;
        imports->lockSurface = ops->lockSurface;
        imports->unlockSurface = ops->unlockSurface;
    }
    return pthread_mutex_init(&imports->lock, NULL) == 0;
}

static void decode_slot_completed(void *ctx, struct garnet_vt_ring_slot *slot, VkResult retireResult) {
    struct garnet_vt_decode_engine *eng = ctx;
    if (retireResult == VK_SUCCESS) {
        if (slot->fenceId > eng->lastRetiredFence)
            eng->lastRetiredFence = slot->fenceId;
        return;
    }
    eng->poisoned = true;
    if (!eng->failedFence || slot->fenceId < eng->failedFence)
        eng->failedFence = slot->fenceId;
    if (slot->targetDpbSlot >= 0) {
        if (eng->fourcc == 'avc1') garnet_vt_h264_dpb_clear_slot(&eng->h264Dpb, slot->targetDpbSlot);
        else garnet_vt_h265_dpb_clear_slot(&eng->h265Dpb, slot->targetDpbSlot);
    }
}

static bool decode_engine_poll_wedged(void *session) {
    struct garnet_vt_decode_engine *eng = session;
    return garnet_vt_ring_try_retire_all(&eng->ring, &eng->imports, decode_slot_completed, eng);
}

static void decode_engine_free_now(void *session) {
    struct garnet_vt_decode_engine *eng = session;
    if (!eng) return;
    const struct garnet_video_device *dev = &eng->handles;
    if (dev->device) {
        garnet_vt_ring_destroy(dev, &eng->ring);
        garnet_vt_destroy_dpb(dev, &eng->dpb);
        garnet_vt_destroy_session(dev, &eng->video);
    }
    if (eng->importLockInit) {
        garnet_vt_import_purge(&eng->imports);
        pthread_mutex_destroy(&eng->imports.lock);
    }
    if (eng->lockInit) pthread_mutex_destroy(&eng->lock);
    struct garnet_vt_shared_device *owner = eng->sharedOwner;
    free(eng);
    garnet_vt_release_shared_device(owner);
}

static VkResult setup_h264_decode_session_from_params(struct garnet_vt_decode_engine *eng) {
    VkResult res = garnet_vt_h264_decode_session(&eng->handles, &eng->h264, &eng->video);
    if (res != VK_SUCCESS) return res;
    const uint32_t count = eng->h264.spsCount ? eng->h264.spsCount : 1u;
    StdVideoH264ProfileIdc profileIdc = eng->h264.spsList[0].profile_idc;
    VkExtent2D extent = {0, 0};
    uint32_t layers = 2u;
    for (uint32_t i = 0; i < count; ++i) {
        const StdVideoH264SequenceParameterSet *cur = &eng->h264.spsList[i];
        if (cur->profile_idc > profileIdc) profileIdc = cur->profile_idc;
        const uint32_t cw = (cur->pic_width_in_mbs_minus1 + 1u) * 16u;
        const uint32_t ch = (cur->pic_height_in_map_units_minus1 + 1u) * 16u;
        if (cw > extent.width) extent.width = cw;
        if (ch > extent.height) extent.height = ch;
        const uint32_t dpbSlots = cur->max_num_ref_frames + 1u;
        if (dpbSlots > layers) layers = dpbSlots;
    }
    if (layers > 17u) layers = 17u;
    res = garnet_vt_init_profile(&eng->profile, 'avc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                 VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8, profileIdc, false);
    if (res == VK_SUCCESS)
        res = garnet_vt_create_dpb(&eng->handles, &eng->profile.info, extent, eng->pixelFormat, layers, false, &eng->dpb);
    if (res != VK_SUCCESS) {
        garnet_vt_destroy_dpb(&eng->handles, &eng->dpb);
        garnet_vt_destroy_session(&eng->handles, &eng->video);
        return res;
    }
    eng->coded = extent;
    eng->sessionReady = true;
    eng->dpbInitialized = false;
    return VK_SUCCESS;
}

static VkResult setup_h264_decode_session(struct garnet_vt_decode_engine *eng,
                                          const uint8_t *const *spsNals, const size_t *spsSizes, size_t spsCount,
                                          const uint8_t *const *ppsNals, const size_t *ppsSizes, size_t ppsCount) {
    VkResult res = garnet_vt_h264_parameters_init_many(&eng->h264, spsNals, spsSizes, spsCount,
                                                       ppsNals, ppsSizes, ppsCount);
    if (res != VK_SUCCESS) return res;
    return setup_h264_decode_session_from_params(eng);
}

static VkResult setup_h265_decode_session_from_params(struct garnet_vt_decode_engine *eng) {
    VkResult res = garnet_vt_h265_decode_session(&eng->handles, &eng->h265, &eng->video);
    if (res != VK_SUCCESS) return res;
    const uint32_t count = eng->h265.spsCount ? eng->h265.spsCount : 1u;
    VkExtent2D extent = {0, 0};
    uint32_t layers = 2u;
    for (uint32_t i = 0; i < count; ++i) {
        const StdVideoH265SequenceParameterSet *cur = &eng->h265.spsList[i];
        if (cur->pic_width_in_luma_samples > extent.width) extent.width = cur->pic_width_in_luma_samples;
        if (cur->pic_height_in_luma_samples > extent.height) extent.height = cur->pic_height_in_luma_samples;
        const uint32_t dpbSlots = 1u + eng->h265.spsBufferings[i].max_dec_pic_buffering_minus1[cur->sps_max_sub_layers_minus1];
        if (dpbSlots > layers) layers = dpbSlots;
    }
    if (layers > 17u) layers = 17u;
    eng->bitDepth = eng->video.bitDepth ? eng->video.bitDepth : eng->bitDepth;
    eng->pixelFormat = eng->bitDepth == 10u ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16
                                            : VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    res = garnet_vt_init_profile(&eng->profile, 'hvc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                 VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, eng->bitDepth,
                                 STD_VIDEO_H264_PROFILE_IDC_INVALID, false);
    if (res == VK_SUCCESS)
        res = garnet_vt_create_dpb(&eng->handles, &eng->profile.info, extent, eng->pixelFormat, layers, false, &eng->dpb);
    if (res != VK_SUCCESS) {
        garnet_vt_destroy_dpb(&eng->handles, &eng->dpb);
        garnet_vt_destroy_session(&eng->handles, &eng->video);
        return res;
    }
    eng->coded = extent;
    eng->sessionReady = true;
    eng->dpbInitialized = false;
    return VK_SUCCESS;
}

static VkResult setup_h265_decode_session(struct garnet_vt_decode_engine *eng,
                                          const uint8_t *const *vpsNals, const size_t *vpsSizes, size_t vpsCount,
                                          const uint8_t *const *spsNals, const size_t *spsSizes, size_t spsCount,
                                          const uint8_t *const *ppsNals, const size_t *ppsSizes, size_t ppsCount) {
    VkResult res = garnet_vt_h265_parameters_init_many(&eng->h265, vpsNals, vpsSizes, vpsCount,
                                                       spsNals, spsSizes, spsCount, ppsNals, ppsSizes, ppsCount);
    if (res != VK_SUCCESS) return res;
    return setup_h265_decode_session_from_params(eng);
}

static bool find_annex_b_start(const uint8_t *data, size_t bytes, size_t from,
                               size_t *startPos, size_t *prefixLen) {
    for (size_t i = from; i + 2 < bytes; ++i) {
        if (data[i] == 0 && data[i + 1] == 0) {
            if (data[i + 2] == 1) {
                *startPos = i;
                *prefixLen = 3;
                return true;
            }
            if (i + 3 < bytes && data[i + 2] == 0 && data[i + 3] == 1) {
                *startPos = i;
                *prefixLen = 4;
                return true;
            }
        }
    }
    return false;
}

struct nal_scan_result {
    const uint8_t *vps[GARNET_VT_H265_MAX_VPS];
    size_t vpsSz[GARNET_VT_H265_MAX_VPS];
    size_t vpsCnt;
    const uint8_t *sps[GARNET_VT_H264_MAX_SPS];
    size_t spsSz[GARNET_VT_H264_MAX_SPS];
    size_t spsCnt;
    const uint8_t *pps[GARNET_VT_H264_MAX_PPS];
    size_t ppsSz[GARNET_VT_H264_MAX_PPS];
    size_t ppsCnt;
    const uint8_t *slices[GARNET_VT_ENGINE_MAX_SLICES];
    size_t sliceSz[GARNET_VT_ENGINE_MAX_SLICES];
    uint32_t sliceCnt;
    size_t packedBytes;
};

static VkResult scan_nals(uint32_t fourcc, const uint8_t *data, size_t bytes, uint8_t nalLengthSize,
                          struct nal_scan_result *out) {
    memset(out, 0, sizeof(*out));
    if (!data || !bytes || bytes > GARNET_VT_ENGINE_MAX_SAMPLE)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    size_t cursor = 0;
    while (cursor < bytes) {
        const uint8_t *nal = NULL;
        size_t nalLen = 0;
        if (nalLengthSize == 0) {
            size_t scPos = 0, scLen = 0;
            if (!find_annex_b_start(data, bytes, cursor, &scPos, &scLen)) break;
            const size_t body = scPos + scLen;
            size_t nextPos = 0, nextLen = 0;
            const size_t end = find_annex_b_start(data, bytes, body, &nextPos, &nextLen) ? nextPos : bytes;
            nal = data + body;
            nalLen = end - body;
            cursor = end;
        } else {
            if (nalLengthSize != 1 && nalLengthSize != 2 && nalLengthSize != 4)
                return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            if (bytes - cursor < nalLengthSize) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            uint32_t n = 0;
            for (uint8_t b = 0; b < nalLengthSize; ++b) n = (n << 8) | data[cursor++];
            if (n > bytes - cursor) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            nal = data + cursor;
            nalLen = n;
            cursor += n;
        }
        if (!nalLen) continue;
        if (fourcc == 'avc1') {
            const uint8_t t = nal[0] & 0x1fu;
            if (t == 7u) {
                if (out->spsCnt < GARNET_VT_H264_MAX_SPS) {
                    out->sps[out->spsCnt] = nal;
                    out->spsSz[out->spsCnt++] = nalLen;
                }
            } else if (t == 8u) {
                if (out->ppsCnt < GARNET_VT_H264_MAX_PPS) {
                    out->pps[out->ppsCnt] = nal;
                    out->ppsSz[out->ppsCnt++] = nalLen;
                }
            } else if (t >= 1u && t <= 5u) {
                if (out->sliceCnt >= GARNET_VT_ENGINE_MAX_SLICES) return VK_INCOMPLETE;
                out->slices[out->sliceCnt] = nal;
                out->sliceSz[out->sliceCnt++] = nalLen;
                out->packedBytes += 4u + nalLen;
            }
        } else {
            if (nalLen < 2u) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            /* H.265 7.4.2.2: enhancement layers are ignored, as are reserved types (no branch below takes them). */
            if ((nal[0] & 1u) || (nal[1] >> 3)) continue;
            const uint8_t t = (nal[0] >> 1) & 0x3fu;
            if (t == 32u) {
                if (out->vpsCnt < GARNET_VT_H265_MAX_VPS) {
                    out->vps[out->vpsCnt] = nal;
                    out->vpsSz[out->vpsCnt++] = nalLen;
                }
            } else if (t == 33u) {
                if (out->spsCnt < GARNET_VT_H265_MAX_SPS) {
                    out->sps[out->spsCnt] = nal;
                    out->spsSz[out->spsCnt++] = nalLen;
                }
            } else if (t == 34u) {
                if (out->ppsCnt < GARNET_VT_H265_MAX_PPS) {
                    out->pps[out->ppsCnt] = nal;
                    out->ppsSz[out->ppsCnt++] = nalLen;
                }
            } else if (t <= 9u || (t >= 16u && t <= 21u)) {
                if (out->sliceCnt >= GARNET_VT_ENGINE_MAX_SLICES) return VK_INCOMPLETE;
                out->slices[out->sliceCnt] = nal;
                out->sliceSz[out->sliceCnt++] = nalLen;
                out->packedBytes += 4u + nalLen;
            }
        }
    }
    return out->sliceCnt ? VK_SUCCESS : VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
}

static uint64_t hash_nals(const uint8_t *const *nals, const size_t *sizes, size_t count);

VkResult garnet_vt_decode_engine_create(struct garnet_vt_device *device,
                                        const struct garnet_vt_decode_config *config,
                                        struct garnet_vt_decode_engine **outEngine) {
    if (!config || !outEngine) return VK_ERROR_INITIALIZATION_FAILED;
    *outEngine = NULL;
    if (!device || !device->handles.device || !device->handles.videoQueue ||
        !device->handles.graphicsQueue || !device->handles.submit)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (config->fourcc != 'avc1' && config->fourcc != 'hvc1')
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (!config->width || !config->height || config->width > 8192u || config->height > 4352u)
        return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    if (config->fourcc == 'avc1' && config->bitDepth != 8u)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    if (config->fourcc == 'hvc1' && config->bitDepth != 8u && config->bitDepth != 10u)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;

    struct garnet_vt_decode_engine *eng = calloc(1, sizeof(*eng));
    if (!eng) return VK_ERROR_OUT_OF_HOST_MEMORY;
    eng->fourcc = config->fourcc;
    eng->bitDepth = config->bitDepth;
    eng->fullRange = config->fullRange;
    eng->coded = (VkExtent2D){ config->width, config->height };
    eng->pixelFormat = config->bitDepth == 10u ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16
                                               : VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    eng->defaultBudgetNs = config->frameBudgetNs ? config->frameBudgetNs : GARNET_VT_DEFAULT_FRAME_DUR_NS;

    VkResult res = VK_ERROR_OUT_OF_HOST_MEMORY;
    if (pthread_mutex_init(&eng->lock, NULL) != 0) goto fail;
    eng->lockInit = true;

    eng->sharedOwner = garnet_vt_retain_shared_for_device(device);
    eng->handles = device->handles;
    if (!init_import_device_from_handles(&eng->handles, &config->surfaceOps, &eng->imports)) {
        res = VK_ERROR_INITIALIZATION_FAILED;
        goto fail;
    }
    eng->importLockInit = true;

    res = garnet_vt_ring_init(&eng->handles, false, NULL, &eng->ring);
    if (res != VK_SUCCESS) goto fail;
    garnet_vt_telemetry_init(&eng->ring.telemetry, eng->defaultBudgetNs);

    if (config->fourcc == 'avc1' && config->spsCount && config->ppsCount) {
        res = setup_h264_decode_session(eng, config->spsNals, config->spsSizes, config->spsCount,
                                        config->ppsNals, config->ppsSizes, config->ppsCount);
        if (res != VK_SUCCESS) goto fail;
        eng->h264HeaderKnown = true;
        eng->h264HeaderHash = hash_nals(config->spsNals, config->spsSizes, config->spsCount) ^
                              (hash_nals(config->ppsNals, config->ppsSizes, config->ppsCount) << 1);
    } else if (config->fourcc == 'hvc1' && config->vpsCount && config->spsCount && config->ppsCount) {
        res = setup_h265_decode_session(eng, config->vpsNals, config->vpsSizes, config->vpsCount,
                                        config->spsNals, config->spsSizes, config->spsCount,
                                        config->ppsNals, config->ppsSizes, config->ppsCount);
        if (res != VK_SUCCESS) goto fail;
        eng->h265HeaderKnown = true;
        eng->h265HeaderHash = hash_nals(config->vpsNals, config->vpsSizes, config->vpsCount) ^
                              (hash_nals(config->spsNals, config->spsSizes, config->spsCount) << 1) ^
                              (hash_nals(config->ppsNals, config->ppsSizes, config->ppsCount) << 2);
    }

    *outEngine = eng;
    return VK_SUCCESS;

fail:
    decode_engine_free_now(eng);
    return res;
}

static void engine_invalidate_dpb_on_presubmit_failure(struct garnet_vt_decode_engine *engine,
                                                       const struct garnet_vt_decode_submit *req) {
    if (!engine || !engine->sessionReady) return;
    const uint32_t nalLenSize = (req && req->sliceOffsets && req->sliceCount) ? 0u
                                                                              : (req ? req->nalLengthSize : 0u);
    if (!req || garnet_vt_annexb_mutates_dpb(engine->fourcc, req->bitstream, req->bitstreamBytes, nalLenSize)) {
        if (engine->fourcc == 'avc1') engine->h264Dpb = (struct garnet_vt_h264_dpb){0};
        else engine->h265Dpb = (struct garnet_vt_h265_dpb){0};
    }
}

static uint64_t hash_nals(const uint8_t *const *nals, const size_t *sizes, size_t count) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < count; ++i) {
        const uint8_t *p = nals[i];
        const size_t n = sizes[i];
        if (!p) return 0ull;
        for (size_t j = 0; j < n; ++j) {
            h ^= p[j];
            h *= 1099511628211ull;
        }
        h ^= 0xffu;
        h *= 1099511628211ull;
    }
    return h ? h : 1ull;
}

static void garnet_vt_decode_engine_reset_session_locked(struct garnet_vt_decode_engine *engine) {
    if (!engine || !engine->handles.device) return;
    (void)garnet_vt_ring_drain(&engine->ring, &engine->imports,
                               GARNET_VT_DEFAULT_TIMEOUT_NS, decode_slot_completed, engine);
    const uint64_t nextFence = engine->ring.nextFence;
    garnet_vt_ring_destroy(&engine->handles, &engine->ring);
    garnet_vt_destroy_dpb(&engine->handles, &engine->dpb);
    garnet_vt_destroy_session(&engine->handles, &engine->video);
    memset(&engine->profile, 0, sizeof(engine->profile));
    memset(&engine->h264, 0, sizeof(engine->h264));
    memset(&engine->h264Dpb, 0, sizeof(engine->h264Dpb));
    memset(&engine->h265, 0, sizeof(engine->h265));
    memset(&engine->h265Dpb, 0, sizeof(engine->h265Dpb));
    engine->sessionReady = false;
    engine->dpbInitialized = false;
    engine->h264HeaderKnown = false;
    engine->h264HeaderHash = 0ull;
    engine->h265HeaderKnown = false;
    engine->h265HeaderHash = 0ull;
    const VkResult res = garnet_vt_ring_init(&engine->handles, false, NULL, &engine->ring);
    if (res != VK_SUCCESS) {
        engine->poisoned = true;
        return;
    }
    engine->ring.nextFence = nextFence ? nextFence : 1ull;
    garnet_vt_telemetry_init(&engine->ring.telemetry, engine->defaultBudgetNs);
}

VkResult garnet_vt_decode_engine_submit(struct garnet_vt_decode_engine *engine,
                                        const struct garnet_vt_decode_submit *req,
                                        uint64_t *outFence) {
    if (!engine || !req || !req->bitstream || !req->bitstreamBytes || !req->outputSurface || !outFence)
        return VK_ERROR_INITIALIZATION_FAILED;
    *outFence = 0;

    pthread_mutex_lock(&engine->lock);
    if (engine->poisoned || engine->ring.poisoned) {
        pthread_mutex_unlock(&engine->lock);
        return VK_ERROR_DEVICE_LOST;
    }

    struct nal_scan_result scan;
    const bool preSplit = engine->sessionReady && req->sliceOffsets && req->sliceCount;
    VkResult res = VK_SUCCESS;
    if (!preSplit) {
        res = scan_nals(engine->fourcc, req->bitstream, req->bitstreamBytes, req->nalLengthSize, &scan);
        if (res != VK_SUCCESS) {
            engine_invalidate_dpb_on_presubmit_failure(engine, req);
            pthread_mutex_unlock(&engine->lock);
            return res;
        }
        if (!engine->sessionReady) {
            if (engine->fourcc == 'avc1') {
                if (!scan.spsCnt || !scan.ppsCnt) {
                    pthread_mutex_unlock(&engine->lock);
                    return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                }
                res = setup_h264_decode_session(engine, scan.sps, scan.spsSz, scan.spsCnt,
                                                scan.pps, scan.ppsSz, scan.ppsCnt);
            } else {
                if (!scan.vpsCnt || !scan.spsCnt || !scan.ppsCnt) {
                    pthread_mutex_unlock(&engine->lock);
                    return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                }
                res = setup_h265_decode_session(engine, scan.vps, scan.vpsSz, scan.vpsCnt,
                                                scan.sps, scan.spsSz, scan.spsCnt,
                                                scan.pps, scan.ppsSz, scan.ppsCnt);
            }
            if (res != VK_SUCCESS) {
                pthread_mutex_unlock(&engine->lock);
                return res;
            }
            if (engine->fourcc == 'avc1' && scan.spsCnt && scan.ppsCnt) {
                engine->h264HeaderKnown = true;
                engine->h264HeaderHash = hash_nals(scan.sps, scan.spsSz, scan.spsCnt) ^
                                         (hash_nals(scan.pps, scan.ppsSz, scan.ppsCnt) << 1);
            } else if (engine->fourcc == 'hvc1' && scan.vpsCnt && scan.spsCnt && scan.ppsCnt) {
                engine->h265HeaderKnown = true;
                engine->h265HeaderHash = hash_nals(scan.vps, scan.vpsSz, scan.vpsCnt) ^
                                         (hash_nals(scan.sps, scan.spsSz, scan.spsCnt) << 1) ^
                                         (hash_nals(scan.pps, scan.ppsSz, scan.ppsCnt) << 2);
            }
        } else if (engine->fourcc == 'avc1' && scan.spsCnt && scan.ppsCnt) {
            const uint64_t hash = hash_nals(scan.sps, scan.spsSz, scan.spsCnt) ^
                                  (hash_nals(scan.pps, scan.ppsSz, scan.ppsCnt) << 1);
            if (!engine->h264HeaderKnown || hash != engine->h264HeaderHash) {
                struct garnet_vt_h264_parameters *next = calloc(1, sizeof(*next));
                if (!next) {
                    pthread_mutex_unlock(&engine->lock);
                    return VK_ERROR_OUT_OF_HOST_MEMORY;
                }
                res = garnet_vt_h264_parameters_init_many(next,
                                                          scan.sps, scan.spsSz, scan.spsCnt,
                                                          scan.pps, scan.ppsSz, scan.ppsCnt);
                if (res == VK_SUCCESS) {
                    garnet_vt_decode_engine_reset_session_locked(engine);
                    if (!engine->poisoned) {
                        memcpy(&engine->h264, next, sizeof(engine->h264));
                        res = setup_h264_decode_session_from_params(engine);
                        if (res == VK_SUCCESS) {
                            engine->h264HeaderKnown = true;
                            engine->h264HeaderHash = hash;
                        }
                    }
                }
                free(next);
                if (res != VK_SUCCESS) {
                    pthread_mutex_unlock(&engine->lock);
                    return res;
                }
            }
        } else if (engine->fourcc == 'hvc1' && scan.vpsCnt && scan.spsCnt && scan.ppsCnt) {
            const uint64_t hash = hash_nals(scan.vps, scan.vpsSz, scan.vpsCnt) ^
                                  (hash_nals(scan.sps, scan.spsSz, scan.spsCnt) << 1) ^
                                  (hash_nals(scan.pps, scan.ppsSz, scan.ppsCnt) << 2);
            if (!engine->h265HeaderKnown || hash != engine->h265HeaderHash) {
                struct garnet_vt_h265_parameters *next = calloc(1, sizeof(*next));
                if (!next) {
                    pthread_mutex_unlock(&engine->lock);
                    return VK_ERROR_OUT_OF_HOST_MEMORY;
                }
                res = garnet_vt_h265_parameters_init_many(next,
                                                          scan.vps, scan.vpsSz, scan.vpsCnt,
                                                          scan.sps, scan.spsSz, scan.spsCnt,
                                                          scan.pps, scan.ppsSz, scan.ppsCnt);
                if (res == VK_SUCCESS) {
                    garnet_vt_decode_engine_reset_session_locked(engine);
                    if (!engine->poisoned) {
                        memcpy(&engine->h265, next, sizeof(engine->h265));
                        res = setup_h265_decode_session_from_params(engine);
                        if (res == VK_SUCCESS) {
                            engine->h265HeaderKnown = true;
                            engine->h265HeaderHash = hash;
                        }
                    }
                }
                free(next);
                if (res != VK_SUCCESS) {
                    pthread_mutex_unlock(&engine->lock);
                    return res;
                }
            }
        }
    }

    /* Serialize if a prior in-flight frame fell back to shared CPU staging. */
    if (garnet_vt_ring_has_inflight_staging(&engine->ring)) {
        res = garnet_vt_ring_drain(&engine->ring, &engine->imports, GARNET_VT_DEFAULT_TIMEOUT_NS,
                                   decode_slot_completed, engine);
        if (res != VK_SUCCESS) {
            engine_invalidate_dpb_on_presubmit_failure(engine, req);
            pthread_mutex_unlock(&engine->lock);
            return res;
        }
    }

    struct garnet_vt_ring_slot *slot = NULL;
    res = garnet_vt_ring_acquire_slot(&engine->handles, &engine->ring, &engine->imports, true, true,
                                      GARNET_VT_DEFAULT_TIMEOUT_NS, decode_slot_completed, engine, &slot);
    if (res != VK_SUCCESS) {
        engine_invalidate_dpb_on_presubmit_failure(engine, req);
        pthread_mutex_unlock(&engine->lock);
        return res;
    }

    const size_t payloadBytes = preSplit ? req->bitstreamBytes : scan.packedBytes;
    const size_t needBytes = payloadBytes + (size_t)engine->video.bitstreamSizeAlignment;
    res = garnet_vt_ring_ensure_bitstream(&engine->handles, &engine->video, &engine->profile.info,
                                          slot, needBytes, GARNET_VT_ENGINE_MAX_SAMPLE);
    if (res == VK_SUCCESS) {
        if (preSplit) {
            memcpy(slot->bitstream.mapping, req->bitstream, req->bitstreamBytes);
        } else {
            uint8_t *dst = slot->bitstream.mapping;
            size_t off = 0;
            for (uint32_t i = 0; i < scan.sliceCnt; ++i) {
                engine->sliceOffsets[i] = (uint32_t)off;
                dst[off++] = 0; dst[off++] = 0; dst[off++] = 0; dst[off++] = 1;
                memcpy(dst + off, scan.slices[i], scan.sliceSz[i]);
                off += scan.sliceSz[i];
            }
        }
    }
    if (res == VK_SUCCESS && !engine->dpbInitialized)
        res = garnet_vt_record_dpb(&engine->handles, &engine->dpb, slot->videoCmd);
    if (res == VK_SUCCESS)
        res = garnet_vt_ring_prepare_surface(&engine->handles, &engine->imports, slot, req->outputSurface,
                                             engine->coded, &engine->profile.info, true);

    struct garnet_vt_h264_dpb pending264 = {0};
    struct garnet_vt_h265_dpb pending265 = {0};
    int32_t targetSlot = -1;
    if (res == VK_SUCCESS) {
        const uint32_t *offs = preSplit ? req->sliceOffsets : engine->sliceOffsets;
        const uint32_t cnt = preSplit ? req->sliceCount : scan.sliceCnt;
        if (engine->fourcc == 'avc1') {
            res = garnet_vt_record_h264(&engine->handles, &engine->video, &engine->h264, slot->videoCmd,
                                        &slot->bitstream, payloadBytes, offs, cnt,
                                        &slot->picture.resource, engine->dpb.pictures,
                                        &engine->h264Dpb, &pending264);
            if (res == VK_SUCCESS && pending264.hasLastSetupSlot)
                targetSlot = (int32_t)pending264.lastSetupSlot;
        } else {
            res = garnet_vt_record_h265(&engine->handles, &engine->video, &engine->h265, slot->videoCmd,
                                        &slot->bitstream, payloadBytes, offs, cnt,
                                        &slot->picture.resource, engine->dpb.pictures,
                                        &engine->h265Dpb, &pending265);
            if (res == VK_SUCCESS && pending265.hasLastSetupSlot)
                targetSlot = (int32_t)pending265.lastSetupSlot;
        }
    }

    if (res != VK_SUCCESS) {
        engine_invalidate_dpb_on_presubmit_failure(engine, req);
        garnet_vt_ring_abort_slot(&engine->ring, &engine->imports, slot);
        pthread_mutex_unlock(&engine->lock);
        return res;
    }

    const uint64_t budget = req->frameBudgetNs ? req->frameBudgetNs : engine->defaultBudgetNs;
    res = garnet_vt_ring_submit_slot_deferred(&engine->handles, &engine->ring, slot, true, true,
                                              budget, targetSlot, 0, NULL);
    if (res != VK_SUCCESS) {
        engine->poisoned = true;
        if (targetSlot >= 0) {
            if (engine->fourcc == 'avc1') garnet_vt_h264_dpb_clear_slot(&engine->h264Dpb, targetSlot);
            else garnet_vt_h265_dpb_clear_slot(&engine->h265Dpb, targetSlot);
        }
        if (slot->state == GARNET_VT_SLOT_RECORDING)
            garnet_vt_ring_abort_slot(&engine->ring, &engine->imports, slot);
        pthread_mutex_unlock(&engine->lock);
        return res;
    }

    engine->dpbInitialized = true;
    if (engine->fourcc == 'avc1') engine->h264Dpb = pending264;
    else engine->h265Dpb = pending265;
    *outFence = slot->fenceId;
    pthread_mutex_unlock(&engine->lock);
    return VK_SUCCESS;
}

VkResult garnet_vt_decode_engine_query_fence(struct garnet_vt_decode_engine *engine,
                                             uint64_t fence, bool wait, uint64_t timeoutNs,
                                             enum garnet_vt_fence_status *outStatus) {
    if (!engine || !outStatus) return VK_ERROR_INITIALIZATION_FAILED;
    *outStatus = GARNET_VT_FENCE_ERROR;
    if (!fence) {
        *outStatus = GARNET_VT_FENCE_COMPLETE;
        return VK_SUCCESS;
    }

    pthread_mutex_lock(&engine->lock);
    VkResult res = garnet_vt_ring_poll_completed(&engine->ring, &engine->imports, decode_slot_completed, engine);
    if (res != VK_SUCCESS) {
        *outStatus = GARNET_VT_FENCE_ERROR;
        pthread_mutex_unlock(&engine->lock);
        return res;
    }
    if (engine->failedFence && fence >= engine->failedFence) {
        *outStatus = GARNET_VT_FENCE_ERROR;
        pthread_mutex_unlock(&engine->lock);
        return VK_ERROR_DEVICE_LOST;
    }
    if (fence <= engine->lastRetiredFence) {
        *outStatus = GARNET_VT_FENCE_COMPLETE;
        pthread_mutex_unlock(&engine->lock);
        return VK_SUCCESS;
    }
    if (!wait) {
        *outStatus = engine->ring.inFlight ? GARNET_VT_FENCE_PENDING : GARNET_VT_FENCE_COMPLETE;
        pthread_mutex_unlock(&engine->lock);
        return VK_SUCCESS;
    }

    const uint64_t waitNs = timeoutNs ? timeoutNs : GARNET_VT_DEFAULT_TIMEOUT_NS;
    while (engine->ring.inFlight > 0 && engine->lastRetiredFence < fence) {
        res = garnet_vt_ring_retire_oldest(&engine->ring, &engine->imports, waitNs,
                                           decode_slot_completed, engine);
        if (res != VK_SUCCESS) {
            *outStatus = GARNET_VT_FENCE_ERROR;
            pthread_mutex_unlock(&engine->lock);
            return res;
        }
    }
    *outStatus = engine->lastRetiredFence >= fence ? GARNET_VT_FENCE_COMPLETE : GARNET_VT_FENCE_ERROR;
    pthread_mutex_unlock(&engine->lock);
    return *outStatus == GARNET_VT_FENCE_COMPLETE ? VK_SUCCESS : VK_ERROR_DEVICE_LOST;
}

VkResult garnet_vt_decode_engine_flush(struct garnet_vt_decode_engine *engine, uint64_t timeoutNs) {
    if (!engine) return VK_ERROR_INITIALIZATION_FAILED;
    pthread_mutex_lock(&engine->lock);
    const VkResult res = garnet_vt_ring_drain(&engine->ring, &engine->imports,
                                              timeoutNs ? timeoutNs : GARNET_VT_DEFAULT_TIMEOUT_NS,
                                              decode_slot_completed, engine);
    pthread_mutex_unlock(&engine->lock);
    return res;
}

VkResult garnet_vt_decode_engine_reset_session(struct garnet_vt_decode_engine *engine) {
    if (!engine) return VK_ERROR_INITIALIZATION_FAILED;
    pthread_mutex_lock(&engine->lock);
    if (engine->poisoned || engine->ring.poisoned) {
        pthread_mutex_unlock(&engine->lock);
        return VK_ERROR_DEVICE_LOST;
    }
    VkResult res = garnet_vt_ring_drain(&engine->ring, &engine->imports,
                                        GARNET_VT_DEFAULT_TIMEOUT_NS,
                                        decode_slot_completed, engine);
    if (res != VK_SUCCESS || engine->ring.inFlight > 0u || engine->poisoned || engine->ring.poisoned) {
        pthread_mutex_unlock(&engine->lock);
        return (res != VK_SUCCESS) ? res : VK_ERROR_DEVICE_LOST;
    }
    const uint64_t nextFence = engine->ring.nextFence;
    if (engine->handles.device) {
        garnet_vt_ring_destroy(&engine->handles, &engine->ring);
        garnet_vt_destroy_dpb(&engine->handles, &engine->dpb);
        garnet_vt_destroy_session(&engine->handles, &engine->video);
    }
    memset(&engine->profile, 0, sizeof(engine->profile));
    memset(&engine->h264, 0, sizeof(engine->h264));
    memset(&engine->h264Dpb, 0, sizeof(engine->h264Dpb));
    memset(&engine->h265, 0, sizeof(engine->h265));
    memset(&engine->h265Dpb, 0, sizeof(engine->h265Dpb));
    engine->sessionReady = false;
    engine->dpbInitialized = false;
    engine->h264HeaderKnown = false;
    engine->h264HeaderHash = 0ull;
    engine->h265HeaderKnown = false;
    engine->h265HeaderHash = 0ull;
    if (engine->handles.device) {
        res = garnet_vt_ring_init(&engine->handles, false, NULL, &engine->ring);
        if (res != VK_SUCCESS) {
            engine->poisoned = true;
            pthread_mutex_unlock(&engine->lock);
            return res;
        }
        engine->ring.nextFence = nextFence ? nextFence : 1ull;
        garnet_vt_telemetry_init(&engine->ring.telemetry, engine->defaultBudgetNs);
    }
    pthread_mutex_unlock(&engine->lock);
    return VK_SUCCESS;
}

void garnet_vt_decode_engine_destroy(struct garnet_vt_decode_engine *engine) {
    if (!engine) return;
    pthread_mutex_lock(&engine->lock);
    const bool idle = garnet_vt_ring_try_retire_all(&engine->ring, &engine->imports,
                                                    decode_slot_completed, engine);
    pthread_mutex_unlock(&engine->lock);
    if (idle) {
        decode_engine_free_now(engine);
        return;
    }
    /* Offload wedged/timed-out Vulkan session to async retirement queue so destroy never deadlocks. */
    (void)garnet_vt_retire_queue_enqueue(garnet_vt_global_retire_queue(), engine,
                                         decode_engine_poll_wedged, decode_engine_free_now);
}

/* ---------- Shared Encode Engine (H.264 / HEVC, Vulkan Video) ---------- */

struct encode_slot_record {
    uint64_t fence;
    uint8_t *outBitstream;
    size_t outCapacity;
    size_t encodedBytes;
    size_t outOffset;
    VkResult status;
    bool keyframe;
    bool completed;
};

#define GARNET_VT_ENC_HISTORY 16u

struct garnet_vt_encode_engine {
    struct garnet_vt_shared_device *sharedOwner;
    struct garnet_video_device handles;
    uint32_t fourcc;
    uint32_t bitDepth;
    VkFormat inputFormat;
    VkExtent2D extent;
    VkExtent2D codedExtent;
    int32_t qp;
    int32_t minQp;
    int32_t maxQp;
    uint64_t frameBudgetNs;
    struct garnet_vt_profile profile;
    VkVideoEncodeProfileRgbConversionInfoVALVE rgbProfile;
    struct garnet_vt_rate_control rate;
    struct garnet_vt_session video;
    struct garnet_vt_dpb_image dpb;
    struct garnet_vt_h264_encode_state h264Ref;
    struct garnet_vt_h265_encode_state h265Ref;
    struct garnet_vt_import_device imports;
    struct garnet_vt_ring ring;
    struct encode_slot_record slotRecs[GARNET_VT_INFLIGHT_SLOTS];
    struct encode_slot_record history[GARNET_VT_ENC_HISTORY];
    uint32_t historyCursor;
    uint8_t *parameterSets;           /* Annex B, NULL unless inBandParameterSets */
    size_t parameterSetBytes;
    bool ringBitstream;
    const uint8_t *ringBase;
    size_t ringCapacity;
    size_t ringCursor;
    pthread_mutex_t lock;
    bool lockInit;
    bool importLockInit;
    bool dpbInitialized;
    bool poisoned;
    uint64_t lastRetiredFence;
};

static void ring_write(uint8_t *ring, size_t capacity, size_t at, const uint8_t *src, size_t bytes) {
    const size_t start = at % capacity;
    const size_t tail = capacity - start;
    const size_t head = bytes < tail ? bytes : tail;
    memcpy(ring + start, src, head);
    memcpy(ring, src + head, bytes - head);
}

/* Slots retire in submission order, so the ring cursor always follows the previous frame. */
static bool deliver_encoded_frame(struct garnet_vt_encode_engine *eng, struct encode_slot_record *rec,
                                  const uint8_t *payload, size_t bytes) {
    const size_t headerBytes = rec->keyframe ? eng->parameterSetBytes : 0;
    const size_t total = headerBytes + bytes;
    rec->outOffset = 0;
    if (rec->outBitstream) {
        /* A full ring would leave the reader with equal start and end offsets, which means "empty". */
        if (eng->ringBitstream ? total >= rec->outCapacity : total > rec->outCapacity) return false;
        if (eng->ringBitstream) {
            if (eng->ringBase != rec->outBitstream || eng->ringCapacity != rec->outCapacity) {
                eng->ringBase = rec->outBitstream;
                eng->ringCapacity = rec->outCapacity;
                eng->ringCursor = 0;
            }
            rec->outOffset = eng->ringCursor;
            eng->ringCursor = (eng->ringCursor + total) % rec->outCapacity;
        }
        if (headerBytes)
            ring_write(rec->outBitstream, rec->outCapacity, rec->outOffset, eng->parameterSets, headerBytes);
        ring_write(rec->outBitstream, rec->outCapacity, rec->outOffset + headerBytes, payload, bytes);
    }
    rec->encodedBytes = total;
    return true;
}

static VkResult fetch_parameter_sets(struct garnet_vt_encode_engine *eng) {
    PFN_vkGetEncodedVideoSessionParametersKHR get = (PFN_vkGetEncodedVideoSessionParametersKHR)
        eng->handles.getDeviceProcAddr(eng->handles.device, "vkGetEncodedVideoSessionParametersKHR");
    if (!get) return VK_ERROR_EXTENSION_NOT_PRESENT;
    const VkVideoEncodeH264SessionParametersGetInfoKHR h264 = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_GET_INFO_KHR,
        .writeStdSPS = VK_TRUE, .writeStdPPS = VK_TRUE,
    };
    const VkVideoEncodeH265SessionParametersGetInfoKHR h265 = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_GET_INFO_KHR,
        .writeStdVPS = VK_TRUE, .writeStdSPS = VK_TRUE, .writeStdPPS = VK_TRUE,
    };
    const VkVideoEncodeSessionParametersGetInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_PARAMETERS_GET_INFO_KHR,
        .pNext = eng->fourcc == 'hvc1' ? (const void *)&h265 : (const void *)&h264,
        .videoSessionParameters = eng->video.parameters,
    };
    size_t bytes = 0;
    VkResult res = get(eng->handles.device, &info, NULL, &bytes, NULL);
    if (res != VK_SUCCESS) return res;
    if (!bytes || bytes > UINT16_MAX) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    eng->parameterSets = malloc(bytes);
    if (!eng->parameterSets) return VK_ERROR_OUT_OF_HOST_MEMORY;
    res = get(eng->handles.device, &info, NULL, &bytes, eng->parameterSets);
    if (res == VK_SUCCESS) eng->parameterSetBytes = bytes;
    return res;
}

static void encode_slot_completed(void *ctx, struct garnet_vt_ring_slot *slot, VkResult retireResult) {
    struct garnet_vt_encode_engine *eng = ctx;
    struct encode_slot_record *rec = &eng->slotRecs[slot->index];
    rec->status = retireResult;
    rec->encodedBytes = 0;
    if (retireResult == VK_SUCCESS) {
        const VkVideoEncodeInfoKHR region = {
            .dstBuffer = slot->bitstream.buffer,
            .dstBufferRange = slot->bitstream.bytes,
        };
        const uint8_t *payload = NULL;
        size_t bytes = 0;
        const VkResult fb = garnet_vt_read_encode_feedback(&eng->handles, slot->feedback, &region,
                                                           &slot->bitstream, &payload, &bytes);
        if (fb != VK_SUCCESS) {
            rec->status = fb;
            eng->poisoned = true;
        } else {
            if (!deliver_encoded_frame(eng, rec, payload, bytes)) {
                /* A truncated picture is not decodable. Drop it, and do not predict from it. */
                rec->status = VK_ERROR_OUT_OF_HOST_MEMORY;
                eng->h264Ref.valid = false;
                eng->h265Ref.valid = false;
            }
            if (slot->fenceId > eng->lastRetiredFence)
                eng->lastRetiredFence = slot->fenceId;
        }
    } else {
        eng->poisoned = true;
    }
    rec->completed = true;
    eng->history[eng->historyCursor % GARNET_VT_ENC_HISTORY] = *rec;
    ++eng->historyCursor;
}

static bool encode_engine_poll_wedged(void *session) {
    struct garnet_vt_encode_engine *eng = session;
    return garnet_vt_ring_try_retire_all(&eng->ring, &eng->imports, encode_slot_completed, eng);
}

static void encode_engine_free_now(void *session) {
    struct garnet_vt_encode_engine *eng = session;
    if (!eng) return;
    const struct garnet_video_device *dev = &eng->handles;
    if (dev->device) {
        garnet_vt_ring_destroy(dev, &eng->ring);
        garnet_vt_destroy_dpb(dev, &eng->dpb);
        garnet_vt_destroy_session(dev, &eng->video);
    }
    if (eng->importLockInit) {
        garnet_vt_import_purge(&eng->imports);
        pthread_mutex_destroy(&eng->imports.lock);
    }
    if (eng->lockInit) pthread_mutex_destroy(&eng->lock);
    struct garnet_vt_shared_device *owner = eng->sharedOwner;
    free(eng->parameterSets);
    free(eng);
    garnet_vt_release_shared_device(owner);
}

VkResult garnet_vt_encode_engine_create(struct garnet_vt_device *device,
                                        const struct garnet_vt_encode_config *config,
                                        struct garnet_vt_encode_engine **outEngine) {
    if (!config || !outEngine) return VK_ERROR_INITIALIZATION_FAILED;
    *outEngine = NULL;
    if (!device || !device->handles.device || !device->handles.videoQueue ||
        !device->handles.graphicsQueue || !device->handles.submit)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (config->fourcc != 'avc1' && config->fourcc != 'hvc1')
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    const bool hevc = config->fourcc == 'hvc1';
    const uint32_t depth = config->bitDepth ? config->bitDepth : 8u;
    if ((!hevc && depth != 8u) || (hevc && depth != 8u && depth != 10u))
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    const VkFormat nv12 = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    const VkFormat p010 = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
    const VkFormat inputFmt = config->inputFormat != VK_FORMAT_UNDEFINED ? config->inputFormat
                                                                         : (depth == 10u ? p010 : nv12);
    const bool rgb = inputFmt != nv12 && inputFmt != p010;
    if (rgb && !device->handles.encodeRgb) return VK_ERROR_FORMAT_NOT_SUPPORTED;

    struct garnet_vt_encode_engine *eng = calloc(1, sizeof(*eng));
    if (!eng) return VK_ERROR_OUT_OF_HOST_MEMORY;
    eng->fourcc = config->fourcc;
    eng->bitDepth = depth;
    eng->inputFormat = inputFmt;
    eng->extent = (VkExtent2D){ config->width, config->height };
    eng->codedExtent = eng->extent;
    eng->qp = config->qp > 0 ? config->qp : 24;
    eng->frameBudgetNs = garnet_vt_frame_budget_from_fps_ns(config->fpsNumerator ? config->fpsNumerator : 30u,
                                                            config->fpsDenominator ? config->fpsDenominator : 1u);

    VkResult res = VK_ERROR_OUT_OF_HOST_MEMORY;
    if (pthread_mutex_init(&eng->lock, NULL) != 0) goto fail;
    eng->lockInit = true;

    eng->sharedOwner = garnet_vt_retain_shared_for_device(device);
    eng->handles = device->handles;
    if (!init_import_device_from_handles(&eng->handles, &config->surfaceOps, &eng->imports)) {
        res = VK_ERROR_INITIALIZATION_FAILED;
        goto fail;
    }
    eng->importLockInit = true;

    const StdVideoH264ProfileIdc avcProf = config->h264Profile ? config->h264Profile : STD_VIDEO_H264_PROFILE_IDC_HIGH;
    res = garnet_vt_init_profile(&eng->profile, config->fourcc, VK_QUEUE_VIDEO_ENCODE_BIT_KHR,
                                 VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, depth, avcProf, false);
    if (res != VK_SUCCESS) goto fail;
    if (rgb) {
        eng->rgbProfile = (VkVideoEncodeProfileRgbConversionInfoVALVE){
            .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_PROFILE_RGB_CONVERSION_INFO_VALVE,
            .pNext = eng->profile.info.pNext,
            .performEncodeRgbConversion = VK_TRUE,
        };
        eng->profile.info.pNext = &eng->rgbProfile;
    }

    VkVideoEncodeH264CapabilitiesKHR avcCaps = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR };
    VkVideoEncodeH265CapabilitiesKHR h265Caps = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR };
    VkVideoEncodeCapabilitiesKHR encCaps = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR,
        .pNext = hevc ? (void *)&h265Caps : (void *)&avcCaps,
    };
    VkVideoEncodeRgbConversionCapabilitiesVALVE rgbCaps = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_RGB_CONVERSION_CAPABILITIES_VALVE,
        .pNext = &encCaps,
    };
    VkVideoCapabilitiesKHR caps = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR,
        .pNext = rgb ? (void *)&rgbCaps : (void *)&encCaps,
    };
    PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR query = (PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR)
        eng->handles.getInstanceProcAddr(eng->handles.instance, "vkGetPhysicalDeviceVideoCapabilitiesKHR");
    res = query ? query(eng->handles.physicalDevice, &eng->profile.info, &caps) : VK_ERROR_FEATURE_NOT_PRESENT;
    if (res != VK_SUCCESS) goto fail;

    struct garnet_vt_encode_color color = config->color;
    color.fullRange = config->fullRange;
    VkVideoEncodeRgbModelConversionFlagBitsVALVE rgbModel = VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_709_BIT_VALVE;
    if (rgb && !garnet_vt_select_rgb_model(rgbCaps.rgbModels, &color.matrixCoefficients, &rgbModel)) {
        res = VK_ERROR_FORMAT_NOT_SUPPORTED;
        goto fail;
    }
    const VkVideoEncodeSessionRgbConversionCreateInfoVALVE conversion = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_RGB_CONVERSION_CREATE_INFO_VALVE,
        .rgbModel = rgbModel,
        .rgbRange = VK_VIDEO_ENCODE_RGB_RANGE_COMPRESSION_NARROW_RANGE_BIT_VALVE,
        .xChromaOffset = VK_VIDEO_ENCODE_RGB_CHROMA_OFFSET_COSITED_EVEN_BIT_VALVE,
        .yChromaOffset = VK_VIDEO_ENCODE_RGB_CHROMA_OFFSET_COSITED_EVEN_BIT_VALVE,
    };

    if (!garnet_vt_encode_coded_extent(config->fourcc, eng->extent, caps.minCodedExtent, caps.maxCodedExtent,
                                       &eng->codedExtent)) {
        res = VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        goto fail;
    }

    const int32_t minQp = hevc ? h265Caps.minQp : avcCaps.minQp;
    const int32_t maxQp = hevc ? h265Caps.maxQp : avcCaps.maxQp;
    eng->qp = config->qp > 0 ? config->qp : 24;
    if (eng->qp < minQp) eng->qp = minQp;
    if (eng->qp > maxQp) eng->qp = maxQp;
    eng->minQp = minQp;
    eng->maxQp = maxQp;

    const struct garnet_vt_rate_request rateReq = {
        .averageBitrate = config->averageBitrate,
        .maximumBitrate = config->maxBitrate,
        .frameRate = { config->fpsNumerator ? config->fpsNumerator : 30u,
                       config->fpsDenominator ? config->fpsDenominator : 1u },
        .lowLatency = config->lowLatency,
        .constantBitrate = config->constantBitrate,
    };
    res = garnet_vt_init_rate_control(&eng->rate, &rateReq, &encCaps);
    if (res != VK_SUCCESS) goto fail;
    garnet_vt_rate_control_rebind(&eng->rate);

    struct garnet_vt_h264_encoder h264Params;
    struct garnet_vt_h265_encoder h265Params;
    const void *codecParams = NULL;
    if (hevc) {
        res = garnet_vt_h265_encode_parameters_gop(&h265Params, eng->codedExtent, eng->extent, depth,
                                                   h265Caps.maxLevelIdc, 2u, 0u, 1u, &color);
        codecParams = &h265Params.info;
    } else {
        res = garnet_vt_h264_encode_parameters_cropped(&h264Params, eng->codedExtent, eng->extent, avcProf,
                                                       avcCaps.maxLevelIdc, avcProf != STD_VIDEO_H264_PROFILE_IDC_BASELINE,
                                                       false, 1u, &color);
        codecParams = &h264Params.info;
    }
    if (res != VK_SUCCESS) goto fail;

    const VkFormat dpbFmt = depth == 10u ? p010 : nv12;
    const VkVideoSessionCreateInfoKHR sinfo = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR,
        .pNext = rgb ? &conversion : NULL,
        .queueFamilyIndex = eng->handles.videoFamily,
        .pVideoProfile = &eng->profile.info,
        .maxCodedExtent = eng->codedExtent,
        .pictureFormat = inputFmt,
        .referencePictureFormat = dpbFmt,
        .maxDpbSlots = 2u,
        .maxActiveReferencePictures = 1u,
    };
    res = garnet_vt_create_session(&eng->handles, &sinfo, codecParams, &eng->video);
    eng->ringBitstream = config->ringBitstream;
    if (res == VK_SUCCESS && config->inBandParameterSets) res = fetch_parameter_sets(eng);
    if (res == VK_SUCCESS)
        res = garnet_vt_create_dpb(&eng->handles, &eng->profile.info, eng->codedExtent, dpbFmt, 2u, true, &eng->dpb);
    if (res == VK_SUCCESS)
        res = garnet_vt_ring_init(&eng->handles, true, &eng->profile.info, &eng->ring);
    if (res != VK_SUCCESS) goto fail;

    garnet_vt_telemetry_init(&eng->ring.telemetry, eng->frameBudgetNs);
    for (uint32_t i = 0; i < GARNET_VT_INFLIGHT_SLOTS; ++i) {
        res = garnet_vt_create_bitstream(&eng->handles, &eng->video, &eng->profile.info,
                                         GARNET_VT_ENGINE_ENC_BS_MIN, &eng->ring.slots[i].bitstream);
        if (res != VK_SUCCESS) goto fail;
    }

    *outEngine = eng;
    return VK_SUCCESS;

fail:
    encode_engine_free_now(eng);
    return res;
}

VkResult garnet_vt_encode_engine_submit(struct garnet_vt_encode_engine *engine,
                                        const struct garnet_vt_encode_submit *req,
                                        uint64_t *outFence) {
    if (!engine || !req || !req->inputSurface || !outFence) return VK_ERROR_INITIALIZATION_FAILED;
    *outFence = 0;

    pthread_mutex_lock(&engine->lock);
    if (engine->poisoned || engine->ring.poisoned) {
        pthread_mutex_unlock(&engine->lock);
        return VK_ERROR_DEVICE_LOST;
    }
    if (garnet_vt_ring_has_inflight_staging(&engine->ring)) {
        const VkResult dr = garnet_vt_ring_drain(&engine->ring, &engine->imports, GARNET_VT_DEFAULT_TIMEOUT_NS,
                                                 encode_slot_completed, engine);
        if (dr != VK_SUCCESS) {
            pthread_mutex_unlock(&engine->lock);
            return dr;
        }
    }

    struct garnet_vt_ring_slot *slot = NULL;
    VkResult res = garnet_vt_ring_acquire_slot(&engine->handles, &engine->ring, &engine->imports, true, true,
                                               GARNET_VT_DEFAULT_TIMEOUT_NS, encode_slot_completed, engine, &slot);
    if (res != VK_SUCCESS) {
        pthread_mutex_unlock(&engine->lock);
        return res;
    }

    if (!engine->dpbInitialized)
        res = garnet_vt_record_dpb(&engine->handles, &engine->dpb, slot->videoCmd);
    if (res == VK_SUCCESS)
        res = garnet_vt_ring_prepare_surface(&engine->handles, &engine->imports, slot, req->inputSurface,
                                             engine->codedExtent, &engine->profile.info, false);

    struct garnet_vt_h264_encode_state h264Pending = {0};
    struct garnet_vt_h265_encode_state h265Pending = {0};
    const bool keyframe = req->forceKeyframe ||
                          !(engine->fourcc == 'hvc1' ? engine->h265Ref.valid : engine->h264Ref.valid);
    int32_t qp = req->qp > 0 ? req->qp : engine->qp;
    if (qp < engine->minQp) qp = engine->minQp;
    if (qp > engine->maxQp) qp = engine->maxQp;
    if (res == VK_SUCCESS) {
        PFN_vkResetQueryPool reset = (PFN_vkResetQueryPool)
            engine->handles.getDeviceProcAddr(engine->handles.device, "vkResetQueryPool");
        if (reset && slot->feedback) reset(engine->handles.device, slot->feedback, 0, 1);
        if (engine->fourcc == 'hvc1') {
            res = garnet_vt_record_h265_encode(&engine->handles, &engine->video, slot->videoCmd, &slot->bitstream,
                                               &slot->picture.resource, engine->dpb.pictures, &engine->h265Ref,
                                               keyframe,
                                               qp, &engine->rate, slot->feedback, &h265Pending);
        } else {
            res = garnet_vt_record_h264_encode(&engine->handles, &engine->video, slot->videoCmd, &slot->bitstream,
                                               &slot->picture.resource, engine->dpb.pictures, &engine->h264Ref,
                                               keyframe,
                                               qp, &engine->rate, slot->feedback, &h264Pending);
        }
    }

    if (res != VK_SUCCESS) {
        garnet_vt_ring_abort_slot(&engine->ring, &engine->imports, slot);
        pthread_mutex_unlock(&engine->lock);
        return res;
    }

    struct encode_slot_record *rec = &engine->slotRecs[slot->index];
    *rec = (struct encode_slot_record){
        .outBitstream = req->outBitstream,
        .outCapacity = req->outBitstreamCapacity,
        .keyframe = keyframe,
    };

    res = garnet_vt_ring_submit_slot(&engine->handles, &engine->ring, slot, true, true,
                                     engine->frameBudgetNs, -1, 0, rec);
    if (res != VK_SUCCESS) {
        engine->poisoned = true;
        if (slot->state == GARNET_VT_SLOT_RECORDING)
            garnet_vt_ring_abort_slot(&engine->ring, &engine->imports, slot);
        pthread_mutex_unlock(&engine->lock);
        return res;
    }

    rec->fence = slot->fenceId;
    engine->dpbInitialized = true;
    if (engine->fourcc == 'hvc1') engine->h265Ref = h265Pending;
    else engine->h264Ref = h264Pending;
    *outFence = slot->fenceId;
    pthread_mutex_unlock(&engine->lock);
    return VK_SUCCESS;
}

static bool find_encode_history(const struct garnet_vt_encode_engine *eng, uint64_t fence,
                                struct encode_slot_record *out) {
    for (uint32_t i = 0; i < GARNET_VT_ENC_HISTORY; ++i) {
        if (eng->history[i].completed && eng->history[i].fence == fence) {
            *out = eng->history[i];
            return true;
        }
    }
    return false;
}

VkResult garnet_vt_encode_engine_query_fence(struct garnet_vt_encode_engine *engine,
                                             uint64_t fence, bool wait, uint64_t timeoutNs,
                                             enum garnet_vt_fence_status *outStatus,
                                             size_t *outEncodedBytes,
                                             size_t *outBitstreamOffset) {
    if (!engine || !outStatus) return VK_ERROR_INITIALIZATION_FAILED;
    *outStatus = GARNET_VT_FENCE_ERROR;
    if (outEncodedBytes) *outEncodedBytes = 0;
    if (outBitstreamOffset) *outBitstreamOffset = 0;
    if (!fence) {
        *outStatus = GARNET_VT_FENCE_COMPLETE;
        return VK_SUCCESS;
    }

    pthread_mutex_lock(&engine->lock);
    VkResult res = garnet_vt_ring_poll_completed(&engine->ring, &engine->imports, encode_slot_completed, engine);
    if (res != VK_SUCCESS) {
        *outStatus = GARNET_VT_FENCE_ERROR;
        pthread_mutex_unlock(&engine->lock);
        return res;
    }

    struct encode_slot_record rec = {0};
    if (find_encode_history(engine, fence, &rec)) {
        if (outEncodedBytes) *outEncodedBytes = rec.encodedBytes;
        if (outBitstreamOffset) *outBitstreamOffset = rec.outOffset;
        *outStatus = rec.status == VK_SUCCESS ? GARNET_VT_FENCE_COMPLETE : GARNET_VT_FENCE_ERROR;
        pthread_mutex_unlock(&engine->lock);
        return rec.status;
    }
    if (!wait) {
        *outStatus = engine->ring.inFlight ? GARNET_VT_FENCE_PENDING : GARNET_VT_FENCE_COMPLETE;
        pthread_mutex_unlock(&engine->lock);
        return VK_SUCCESS;
    }

    const uint64_t waitNs = timeoutNs ? timeoutNs : GARNET_VT_DEFAULT_TIMEOUT_NS;
    while (engine->ring.inFlight > 0 && !find_encode_history(engine, fence, &rec)) {
        res = garnet_vt_ring_retire_oldest(&engine->ring, &engine->imports, waitNs,
                                           encode_slot_completed, engine);
        if (res != VK_SUCCESS) {
            *outStatus = GARNET_VT_FENCE_ERROR;
            pthread_mutex_unlock(&engine->lock);
            return res;
        }
    }
    if (find_encode_history(engine, fence, &rec)) {
        if (outEncodedBytes) *outEncodedBytes = rec.encodedBytes;
        if (outBitstreamOffset) *outBitstreamOffset = rec.outOffset;
        *outStatus = rec.status == VK_SUCCESS ? GARNET_VT_FENCE_COMPLETE : GARNET_VT_FENCE_ERROR;
        pthread_mutex_unlock(&engine->lock);
        return rec.status;
    }
    *outStatus = GARNET_VT_FENCE_COMPLETE;
    pthread_mutex_unlock(&engine->lock);
    return VK_SUCCESS;
}

VkResult garnet_vt_encode_engine_flush(struct garnet_vt_encode_engine *engine, uint64_t timeoutNs) {
    if (!engine) return VK_ERROR_INITIALIZATION_FAILED;
    pthread_mutex_lock(&engine->lock);
    const VkResult res = garnet_vt_ring_drain(&engine->ring, &engine->imports,
                                              timeoutNs ? timeoutNs : GARNET_VT_DEFAULT_TIMEOUT_NS,
                                              encode_slot_completed, engine);
    pthread_mutex_unlock(&engine->lock);
    return res;
}

void garnet_vt_encode_engine_destroy(struct garnet_vt_encode_engine *engine) {
    if (!engine) return;
    pthread_mutex_lock(&engine->lock);
    const bool idle = garnet_vt_ring_try_retire_all(&engine->ring, &engine->imports,
                                                    encode_slot_completed, engine);
    pthread_mutex_unlock(&engine->lock);
    if (idle) {
        encode_engine_free_now(engine);
        return;
    }
    (void)garnet_vt_retire_queue_enqueue(garnet_vt_global_retire_queue(), engine,
                                         encode_engine_poll_wedged, encode_engine_free_now);
}
