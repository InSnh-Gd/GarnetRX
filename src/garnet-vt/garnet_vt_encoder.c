#include "garnet_vt_device.h"
#include "garnet_vt_av1_encode.h"
#include "garnet_vt_debug.h"
#include "garnet_vt_gate.h"
#include "garnet_vt_h264_encode.h"
#include "garnet_vt_h265_encode.h"
#include "garnet_vt_images.h"
#include "garnet_vt_iosurface.h"
#include "garnet_vt_level_pure.h"
#include "garnet_vt_pipeline.h"
#include "garnet_vt_rate.h"
#include "garnet_vt_reorder.h"
#include "garnet_vt_sample.h"
#include "spi/CMBaseObjectSPI.h"

#include <VideoToolbox/VideoToolbox.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(GARNET_VT_STATUS_ENC_MALFUNCTION == kVTVideoEncoderMalfunctionErr, "Encoder malfunction status mismatch");
_Static_assert(GARNET_VT_PROP_OK == noErr, "VT property OK status mismatch");
_Static_assert(GARNET_VT_PROP_NOT_SUPPORTED == kVTPropertyNotSupportedErr, "VT property not-supported status mismatch");
_Static_assert(GARNET_VT_PROP_PARAMETER_ERR == kVTParameterErr, "VT property parameter status mismatch");

#define GARNET_VT_ENCODE_SLOT_BITSTREAM_BYTES (16u << 20)

typedef struct OpaqueVTEncoderSession *encoder_session;
typedef struct OpaqueVTEncoderFrame *encoder_frame;
typedef OSStatus (*encoder_factory)(FourCharCode, CFAllocatorRef, CMBaseObjectRef *);
static CMBaseClassID (*encoder_class_id)(void);
static OSStatus (*emit_encoded)(encoder_session, encoder_frame, OSStatus, VTEncodeInfoFlags, CMSampleBufferRef);
static OSStatus (*set_pixel_attributes)(encoder_session, CFDictionaryRef);

struct pending_encode_slot {
    bool active;
    encoder_frame frame;
    CVPixelBufferRef activePixel;
    CMTime pts;
    CMTime duration;
    CMTime dts;
    bool sync;
    bool isReference;
    bool earlierDisplayAllowed;
    bool av1HiddenAltref;
};

struct encode_emit_item {
    bool valid;
    encoder_frame frame;
    CMSampleBufferRef sample;
    OSStatus status;
};

struct encoder {
    struct garnet_vt_device owner;
    struct garnet_vt_session video;
    struct garnet_vt_profile profile;
    VkVideoEncodeUsageInfoKHR usage;
    VkVideoEncodeProfileRgbConversionInfoVALVE rgbProfile;
    VkVideoEncodeCapabilitiesKHR encodeCaps;
    struct garnet_vt_rate_control rate;
    struct garnet_vt_rate_control appliedRate;
    struct garnet_vt_h264_encode_state reference;
    struct garnet_vt_h265_encode_state hevcReference;
    struct garnet_vt_av1_encode_state av1Reference;
    struct garnet_vt_reorder_queue reorder;
    StdVideoEncodeH264ReferenceInfo h264Slots[GARNET_VT_REORDER_DPB_SLOTS];
    StdVideoEncodeH265ReferenceInfo hevcSlots[GARNET_VT_REORDER_DPB_SLOTS];
    StdVideoEncodeAV1ReferenceInfo av1Slots[GARNET_VT_REORDER_DPB_SLOTS];
    uint32_t dpbSlots;
    bool dpbInitialized;
    bool sessionInitialized;
    uint8_t *av1AltrefObu;
    size_t av1AltrefObuSize;
    size_t av1AltrefObuCap;
    struct garnet_vt_dpb_image dpb;
    struct garnet_vt_import_device imports;
    struct garnet_vt_ring ring;
    struct pending_encode_slot pendingSlots[GARNET_VT_INFLIGHT_SLOTS];
    CVPixelBufferRef quarantinedPixels[GARNET_VT_INFLIGHT_SLOTS];
    VkExtent2D extent;
    VkExtent2D codedExtent;
    VkExtent2D maxCodedExtent;
    VkFormat inputFormat;
    CMTime frameDuration;
    CMTime lastKeyPts;
    uint32_t framesSinceKey;
    uint32_t maxKeyInterval;
    double maxKeyDurationSec;
    double quality;
    int64_t maxFrameDelayCount;
    int32_t minQp, maxQp;
    int32_t qp;
    FourCharCode codec;
    bool hasQuality;
    bool hasMaxFrameDelay;
    bool hasLastKeyPts;
    bool fullRange;
    bool supports444_8;
    bool supports444_10;
    bool emitting;
    bool padded;
    bool poisoned;
    bool invalidated;
    encoder_session output;
    CMVideoFormatDescriptionRef format;
    CFMutableDictionaryRef properties;
    CVPixelBufferRef stagingPixel;
    dispatch_queue_t retireQueue;
    pthread_mutex_t lock;
    pthread_cond_t emitCond;
    pthread_t emitThread;
    atomic_uint refs;
    uint32_t pendingAsyncTasks;
};

struct encode_retire_ctx {
    struct encoder *state;
    struct encode_emit_item *emit;
};

static bool query_encoder_capabilities(const struct garnet_video_device *device, FourCharCode codec,
                                       VkVideoCapabilitiesKHR *capsOut) {
    VkVideoEncodeH264CapabilitiesKHR avc = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR };
    VkVideoEncodeH265CapabilitiesKHR hevc = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR };
    VkVideoEncodeAV1CapabilitiesKHR av1 = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR };
    VkVideoEncodeCapabilitiesKHR encode = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR,
        .pNext = codec == kCMVideoCodecType_AV1 ? (void *)&av1 : codec == kCMVideoCodecType_HEVC ? (void *)&hevc : (void *)&avc };
    VkVideoCapabilitiesKHR caps = { .sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR, .pNext = &encode };
    struct garnet_vt_profile profile;
    PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR query = (PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR)
        device->getInstanceProcAddr(device->instance, "vkGetPhysicalDeviceVideoCapabilitiesKHR");
    if (!query || garnet_vt_init_profile(&profile, codec, VK_QUEUE_VIDEO_ENCODE_BIT_KHR,
                                         VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8,
                                         STD_VIDEO_H264_PROFILE_IDC_HIGH, false) != VK_SUCCESS ||
        query(device->physicalDevice, &profile.info, &caps) != VK_SUCCESS ||
        caps.maxDpbSlots < 2 || caps.maxActiveReferencePictures < 1)
        return false;
    if (capsOut) {
        caps.pNext = NULL;
        *capsOut = caps;
    }
    return true;
}

static struct encoder **encoder_storage(CMBaseObjectRef object) {
    return CMBaseObjectGetDerivedStorage(object);
}

static CFStringRef encoder_identifier(FourCharCode codec) {
    if (codec == kCMVideoCodecType_AV1) return CFSTR("org.garnet.vt.encoder.av1");
    return codec == kCMVideoCodecType_HEVC ? CFSTR("org.garnet.vt.encoder.hevc") : CFSTR("org.garnet.vt.encoder.avc");
}

static uint64_t cmtime_frame_budget_ns(CMTime duration, CMTime fallback) {
    const CMTime use = (CMTIME_IS_NUMERIC(duration) && duration.value > 0 && duration.timescale > 0)
        ? duration : fallback;
    if (CMTIME_IS_NUMERIC(use) && use.value > 0 && use.timescale > 0)
        return garnet_vt_frame_budget_ns(use.value, use.timescale);
    return GARNET_VT_DEFAULT_FRAME_DUR_NS;
}

static bool parse_expected_fps(CFTypeRef value, CMTime *out) {
    if (!value || !out || CFGetTypeID(value) != CFNumberGetTypeID()) return false;
    double fps = 0.0;
    int64_t durationValue = 0;
    int32_t timescale = 0;
    if (!CFNumberGetValue(value, kCFNumberDoubleType, &fps) ||
        !garnet_vt_fps_to_duration(fps, &durationValue, &timescale))
        return false;
    *out = CMTimeMake(durationValue, timescale);
    return true;
}

static bool parse_cf_profile_level(FourCharCode codec, uint32_t depth, CFTypeRef value,
                                   struct garnet_vt_profile_level *out) {
    if (!value || CFGetTypeID(value) != CFStringGetTypeID()) return false;
    char text[64];
    if (!CFStringGetCString((CFStringRef)value, text, sizeof(text), kCFStringEncodingASCII)) return false;
    return garnet_vt_parse_profile_level(codec, depth, text, out);
}

static bool read_color_code_point(CFStringRef key, CFTypeRef value, uint8_t *codeOut, bool *specifiedOut) {
    if (!value || CFGetTypeID(value) != CFStringGetTypeID()) return false;
    int32_t code = 0;
    if (CFEqual(key, kVTCompressionPropertyKey_ColorPrimaries))
        code = CVColorPrimariesGetIntegerCodePointForString((CFStringRef)value);
    else if (CFEqual(key, kVTCompressionPropertyKey_TransferFunction))
        code = CVTransferFunctionGetIntegerCodePointForString((CFStringRef)value);
    else if (CFEqual(key, kVTCompressionPropertyKey_YCbCrMatrix))
        code = CVYCbCrMatrixGetIntegerCodePointForString((CFStringRef)value);
    else
        return false;
    return garnet_vt_color_code_policy(code, specifiedOut, codeOut);
}

static OSStatus encode_error_status(VkResult result, bool malfunction) {
    if (malfunction) return kVTVideoEncoderMalfunctionErr;
    switch (result) {
    case VK_ERROR_FORMAT_NOT_SUPPORTED:
    case VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR:
    case VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR:
    case VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR:
    case VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR:
    case VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR:
        return kVTParameterErr;
    case VK_ERROR_OUT_OF_HOST_MEMORY:
    case VK_ERROR_OUT_OF_DEVICE_MEMORY:
        return kVTAllocationFailedErr;
    default:
        return kVTVideoEncoderMalfunctionErr;
    }
}

static bool store_av1_altref_obu(struct encoder *state, const uint8_t *payload, size_t bytes) {
    if (!payload || !bytes) return false;
    if (bytes > state->av1AltrefObuCap) {
        uint8_t *buf = realloc(state->av1AltrefObu, bytes);
        if (!buf) return false;
        state->av1AltrefObu = buf;
        state->av1AltrefObuCap = bytes;
    }
    memcpy(state->av1AltrefObu, payload, bytes);
    state->av1AltrefObuSize = bytes;
    return true;
}

static void quarantine_encode_pixel(struct encoder *state, uint32_t slotIdx, CVPixelBufferRef pixel) {
    if (!pixel || slotIdx >= GARNET_VT_INFLIGHT_SLOTS) return;
    if (pixel == state->stagingPixel) {
        CVPixelBufferRelease(state->stagingPixel);
        state->stagingPixel = NULL;
    }
    if (state->quarantinedPixels[slotIdx] && state->quarantinedPixels[slotIdx] != pixel)
        CVPixelBufferRelease(state->quarantinedPixels[slotIdx]);
    state->quarantinedPixels[slotIdx] = pixel;
}

static void encoder_slot_complete(void *ctxPtr, struct garnet_vt_ring_slot *slot, VkResult retired) {
    struct encode_retire_ctx *ctx = ctxPtr;
    struct encoder *state = ctx->state;
    struct pending_encode_slot *ps = &state->pendingSlots[slot->index];

    if (retired != VK_SUCCESS) {
        state->poisoned = true;
        if (ps->active) {
            quarantine_encode_pixel(state, slot->index, ps->activePixel);
            if (ctx->emit && !ps->av1HiddenAltref && ps->frame) {
                *ctx->emit = (struct encode_emit_item){
                    .valid = true,
                    .frame = ps->frame,
                    .sample = NULL,
                    .status = kVTVideoEncoderMalfunctionErr,
                };
            }
            *ps = (struct pending_encode_slot){0};
        }
        return;
    }

    if (state->ring.telemetry.lastDecodeNs > state->ring.telemetry.frameBudgetNs) {
        VT_LOG("GARNET_VT slow encode: %llu ns > budget %llu ns (slow=%llu/%llu)\n",
               (unsigned long long)state->ring.telemetry.lastDecodeNs,
               (unsigned long long)state->ring.telemetry.frameBudgetNs,
               (unsigned long long)state->ring.telemetry.slowFrames,
               (unsigned long long)state->ring.telemetry.totalFrames);
    }

    if (!ps->active) return;

    struct pending_encode_slot cur = *ps;
    *ps = (struct pending_encode_slot){0};
    if (cur.activePixel) CVPixelBufferRelease(cur.activePixel);

    if (!ctx->emit) return;

    const struct garnet_video_device *device = &state->owner.handles;
    const VkVideoEncodeInfoKHR region = {
        .dstBuffer = slot->bitstream.buffer,
        .dstBufferRange = slot->bitstream.bytes,
    };
    const uint8_t *payload = NULL;
    size_t bytes = 0;
    VkResult fb = garnet_vt_read_encode_feedback(device, slot->feedback, &region,
                                                 &slot->bitstream, &payload, &bytes);
    if (fb != VK_SUCCESS) {
        state->poisoned = true;
        if (!cur.av1HiddenAltref && cur.frame) {
            *ctx->emit = (struct encode_emit_item){
                .valid = true,
                .frame = cur.frame,
                .sample = NULL,
                .status = encode_error_status(fb, true),
            };
        }
        return;
    }

    if (cur.av1HiddenAltref) {
        if (!store_av1_altref_obu(state, payload, bytes)) state->poisoned = true;
        return;
    }

    const bool av1 = state->codec == kCMVideoCodecType_AV1;
    uint8_t *combined = NULL;
    const uint8_t *sampleBytesPtr = payload;
    size_t sampleBytesLen = bytes;
    if (av1 && state->av1AltrefObuSize > 0) {
        const uint8_t *tail = payload;
        size_t tailLen = bytes;
        /* Avoid embedding a second OBU_TEMPORAL_DELIMITER inside the same Temporal Unit. */
        if (tailLen >= 2 && tail[0] == 0x12u && tail[1] == 0x00u) {
            tail += 2;
            tailLen -= 2;
        }
        combined = malloc(state->av1AltrefObuSize + tailLen);
        if (!combined) {
            state->poisoned = true;
            *ctx->emit = (struct encode_emit_item){
                .valid = true,
                .frame = cur.frame,
                .sample = NULL,
                .status = kVTAllocationFailedErr,
            };
            return;
        }
        memcpy(combined, state->av1AltrefObu, state->av1AltrefObuSize);
        memcpy(combined + state->av1AltrefObuSize, tail, tailLen);
        sampleBytesPtr = combined;
        sampleBytesLen = state->av1AltrefObuSize + tailLen;
        state->av1AltrefObuSize = 0;
    }

    const CMSampleTimingInfo timing = {
        .duration = cur.duration,
        .presentationTimeStamp = cur.pts,
        .decodeTimeStamp = cur.dts,
    };
    CMSampleBufferRef sample = NULL;
    const VkResult sres = garnet_vt_create_encoded_sample(state->format, sampleBytesPtr, sampleBytesLen,
                                                          &timing, cur.sync, cur.isReference,
                                                          cur.earlierDisplayAllowed, &sample);
    free(combined);
    if (sres != VK_SUCCESS || !sample) {
        state->poisoned = true;
        *ctx->emit = (struct encode_emit_item){
            .valid = true,
            .frame = cur.frame,
            .sample = NULL,
            .status = encode_error_status(sres, true),
        };
        return;
    }

    *ctx->emit = (struct encode_emit_item){
        .valid = true,
        .frame = cur.frame,
        .sample = sample,
        .status = noErr,
    };
}

static void release_pending_reorder(struct encoder *state) {
    for (uint32_t i = 0; i < state->reorder.pendingCount; ++i) {
        if (state->reorder.pending[i].image) {
            CVPixelBufferRelease((CVPixelBufferRef)state->reorder.pending[i].image);
            state->reorder.pending[i].image = NULL;
        }
    }
    state->reorder.pendingCount = 0;
    state->av1AltrefObuSize = 0;
}

static void destroy_encode_resources(struct encoder *state) {
    const struct garnet_video_device *device = &state->owner.handles;
    for (uint32_t i = 0; i < GARNET_VT_INFLIGHT_SLOTS; ++i) {
        if (state->pendingSlots[i].active && state->pendingSlots[i].activePixel)
            CVPixelBufferRelease(state->pendingSlots[i].activePixel);
        state->pendingSlots[i] = (struct pending_encode_slot){0};
        if (state->quarantinedPixels[i]) {
            CVPixelBufferRelease(state->quarantinedPixels[i]);
            state->quarantinedPixels[i] = NULL;
        }
    }
    garnet_vt_ring_destroy(device, &state->ring);
    garnet_vt_destroy_dpb(device, &state->dpb);
    garnet_vt_destroy_session(device, &state->video);
    if (state->format) CFRelease(state->format);
    state->format = NULL;
    free(state->av1AltrefObu);
    state->av1AltrefObu = NULL;
    state->av1AltrefObuSize = 0;
    state->av1AltrefObuCap = 0;
    state->dpbInitialized = false;
    state->sessionInitialized = false;
}

static void destroy_encoder_now(void *session) {
    struct encoder *state = session;
    if (!state) return;
    release_pending_reorder(state);
    destroy_encode_resources(state);
    garnet_vt_import_purge(&state->imports);
    garnet_vt_release_device(&state->owner);
    if (state->stagingPixel) CVPixelBufferRelease(state->stagingPixel);
    if (state->properties) CFRelease(state->properties);
    if (state->retireQueue) dispatch_release(state->retireQueue);
    pthread_mutex_destroy(&state->imports.lock);
    pthread_cond_destroy(&state->emitCond);
    pthread_mutex_destroy(&state->lock);
    free(state);
}

static bool encoder_poll_wedged(void *session) {
    struct encoder *state = session;
    struct encode_retire_ctx ctx = { .state = state, .emit = NULL };
    return garnet_vt_ring_try_retire_all(&state->ring, &state->imports, encoder_slot_complete, &ctx);
}

static void close_encoder_or_offload(struct encoder *state) {
    if (!state) return;
    if (encoder_poll_wedged(state)) {
        destroy_encoder_now(state);
        return;
    }
    /* Offload wedged/timed-out Vulkan encoder session to async retirement queue so Invalidate/Finalize never deadlock. */
    (void)garnet_vt_retire_queue_enqueue(garnet_vt_global_retire_queue(), state,
                                         encoder_poll_wedged, destroy_encoder_now);
}

static void encoder_retain(struct encoder *state) {
    atomic_fetch_add_explicit(&state->refs, 1u, memory_order_relaxed);
}

static void encoder_release(struct encoder *state) {
    if (!state) return;
    if (atomic_fetch_sub_explicit(&state->refs, 1u, memory_order_acq_rel) == 1u)
        close_encoder_or_offload(state);
}

static void retire_one_encode_async(void *arg) {
    struct encoder *state = arg;
    pthread_mutex_lock(&state->lock);
    if (state->ring.inFlight == 0) {
        if (state->pendingAsyncTasks > 0) --state->pendingAsyncTasks;
        pthread_cond_broadcast(&state->emitCond);
        pthread_mutex_unlock(&state->lock);
        encoder_release(state);
        return;
    }

    struct garnet_vt_ring_slot *head = &state->ring.slots[state->ring.head];
    const bool alreadyWedged = head->state == GARNET_VT_SLOT_WEDGED;
    const VkSemaphore timeline = head->picture.frame.timeline;
    const uint64_t waitVal = head->picture.frame.value;
    const VkDevice vkDev = state->owner.handles.device;
    PFN_vkWaitSemaphores waitFn = (PFN_vkWaitSemaphores)
        state->owner.handles.getDeviceProcAddr(vkDev, "vkWaitSemaphores");
    const bool fastFail = state->poisoned || state->invalidated;
    pthread_mutex_unlock(&state->lock);

    VkResult waitRes = VK_SUCCESS;
    if (!alreadyWedged && timeline && waitFn) {
        const VkSemaphoreWaitInfo waitInfo = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = 1,
            .pSemaphores = &timeline,
            .pValues = &waitVal,
        };
        waitRes = waitFn(vkDev, &waitInfo, fastFail ? 0ull : GARNET_VT_DEFAULT_TIMEOUT_NS);
    }

    pthread_mutex_lock(&state->lock);
    struct encode_emit_item item = {0};
    struct encode_retire_ctx ctx = { .state = state, .emit = &item };
    if (!alreadyWedged && state->ring.inFlight > 0) {
        const uint64_t retireTimeout = waitRes == VK_SUCCESS ? GARNET_VT_DEFAULT_TIMEOUT_NS : 1ull;
        (void)garnet_vt_ring_retire_oldest(&state->ring, &state->imports, retireTimeout,
                                           encoder_slot_complete, &ctx);
    }
    if (!item.valid && state->poisoned) {
        for (uint32_t step = 0; step < state->ring.inFlight; ++step) {
            const uint32_t idx = (state->ring.head + step) % GARNET_VT_INFLIGHT_SLOTS;
            struct pending_encode_slot *ps = &state->pendingSlots[idx];
            if (ps->active) {
                quarantine_encode_pixel(state, idx, ps->activePixel);
                if (!ps->av1HiddenAltref && ps->frame) {
                    item = (struct encode_emit_item){
                        .valid = true,
                        .frame = ps->frame,
                        .sample = NULL,
                        .status = kVTVideoEncoderMalfunctionErr,
                    };
                }
                *ps = (struct pending_encode_slot){0};
                if (item.valid) break;
            }
        }
    }

    const bool shouldEmit = item.valid && !state->invalidated && state->output != NULL;
    const encoder_session output = state->output;
    if (shouldEmit) {
        state->emitting = true;
        state->emitThread = pthread_self();
    }
    pthread_cond_broadcast(&state->emitCond);
    pthread_mutex_unlock(&state->lock);

    OSStatus emitStatus = noErr;
    if (shouldEmit) {
        emitStatus = emit_encoded(output, item.frame, item.status, 0, item.status ? NULL : item.sample);
        if (emitStatus != noErr || item.status != noErr || waitRes != VK_SUCCESS) {
            VT_LOG("GARNET_VT enc retire: waitRes=%d itemSt=%d emitSt=%d poisoned=%d\n",
                   (int)waitRes, (int)item.status, (int)emitStatus, (int)state->poisoned);
        }
    } else if (waitRes != VK_SUCCESS || state->poisoned) {
        VT_LOG("GARNET_VT enc retire(no-emit): waitRes=%d valid=%d inv=%d poisoned=%d\n",
               (int)waitRes, (int)item.valid, (int)state->invalidated, (int)state->poisoned);
    }
    if (item.sample) CFRelease(item.sample);

    pthread_mutex_lock(&state->lock);
    if (emitStatus) state->poisoned = true;
    if (shouldEmit) state->emitting = false;
    if (state->pendingAsyncTasks > 0) --state->pendingAsyncTasks;
    pthread_cond_broadcast(&state->emitCond);
    pthread_mutex_unlock(&state->lock);

    encoder_release(state);
}

static bool wait_encode_ring_locked(struct encoder *state, bool requireEmpty) {
    const bool onEmitThread = state->emitting && pthread_equal(state->emitThread, pthread_self());
    while (!state->poisoned && !state->invalidated) {
        const bool ready = requireEmpty
            ? (state->ring.inFlight == 0 && (onEmitThread || state->pendingAsyncTasks == 0))
            : (state->ring.inFlight < GARNET_VT_INFLIGHT_SLOTS);
        if (ready) return true;
        if (state->pendingAsyncTasks == 0 && state->ring.inFlight > 0) {
            struct encode_retire_ctx ctx = { .state = state, .emit = NULL };
            if (garnet_vt_ring_drain(&state->ring, &state->imports, GARNET_VT_DEFAULT_TIMEOUT_NS,
                                     encoder_slot_complete, &ctx) != VK_SUCCESS) {
                state->poisoned = true;
                return false;
            }
            continue;
        }
        pthread_cond_wait(&state->emitCond, &state->lock);
    }
    return false;
}

static OSStatus invalidate_encoder(CMBaseObjectRef object) {
    struct encoder *state = *encoder_storage(object);
    if (!state) return noErr;
    pthread_mutex_lock(&state->lock);
    state->invalidated = true;
    pthread_cond_broadcast(&state->emitCond);
    pthread_mutex_unlock(&state->lock);
    return noErr;
}

static void finalize_encoder(CMBaseObjectRef object) {
    struct encoder *state = *encoder_storage(object);
    *encoder_storage(object) = NULL;
    if (!state) return;
    pthread_mutex_lock(&state->lock);
    state->invalidated = true;
    pthread_cond_broadcast(&state->emitCond);
    pthread_mutex_unlock(&state->lock);
    encoder_release(state);
}

static uint32_t required_profile_depth(FourCharCode codec, CFTypeRef profileLevel) {
    if (!profileLevel) return 0u;
    struct garnet_vt_profile_level parsed;
    const bool ok8 = parse_cf_profile_level(codec, 8u, profileLevel, &parsed);
    const bool ok10 = codec != kCMVideoCodecType_H264 &&
                      parse_cf_profile_level(codec, 10u, profileLevel, &parsed);
    if (ok8 && !ok10) return 8u;
    if (ok10 && !ok8) return 10u;
    return 0u;
}

static OSStatus apply_encoder_pixel_attributes(FourCharCode codec, bool encodeRgb,
                                               uint32_t requiredDepth, encoder_session output) {
    const int32_t alignment = 256;
    CFNumberRef pitch = CFNumberCreate(NULL, kCFNumberSInt32Type, &alignment);
    CFDictionaryRef surface = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks,
                                                 &kCFTypeDictionaryValueCallBacks);
    uint32_t fmtCodes[7];
    const uint32_t fmtCount = garnet_vt_encoder_pixel_formats_for_depth(
        (uint32_t)codec, encodeRgb, requiredDepth, fmtCodes, 7u);
    CFNumberRef fmtNums[7] = { NULL, NULL, NULL, NULL, NULL, NULL, NULL };
    bool fmtOk = true;
    for (uint32_t i = 0u; i < fmtCount; ++i) {
        const int32_t f = (int32_t)fmtCodes[i];
        fmtNums[i] = CFNumberCreate(NULL, kCFNumberSInt32Type, &f);
        if (!fmtNums[i]) fmtOk = false;
    }
    CFArrayRef pixelFormats = fmtOk
        ? CFArrayCreate(NULL, (const void **)fmtNums, (CFIndex)fmtCount, &kCFTypeArrayCallBacks)
        : NULL;
    for (uint32_t i = 0u; i < fmtCount; ++i) {
        if (fmtNums[i]) CFRelease(fmtNums[i]);
    }
    const void *keys[] = {
        kCVPixelBufferPixelFormatTypeKey,
        kCVPixelBufferBytesPerRowAlignmentKey,
        kCVPixelBufferIOSurfacePropertiesKey,
    };
    const void *values[] = { pixelFormats, pitch, surface };
    CFDictionaryRef attributes = (pixelFormats && pitch && surface)
        ? CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
                             &kCFTypeDictionaryValueCallBacks)
        : NULL;
    const OSStatus status = attributes ? set_pixel_attributes(output, attributes) : kVTAllocationFailedErr;
    if (attributes) CFRelease(attributes);
    if (pixelFormats) CFRelease(pixelFormats);
    if (surface) CFRelease(surface);
    if (pitch) CFRelease(pitch);
    return status;
}

static OSStatus start_encoder(CMBaseObjectRef object, encoder_session output, CMVideoDimensions dimensions) {
    struct encoder *state = *encoder_storage(object);
    if (!state || state->output || !output || dimensions.width <= 0 || dimensions.height <= 0)
        return kVTParameterErr;
    if (!garnet_vt_video_allowed_refresh()) return kVTVideoEncoderNotAvailableNowErr;
    VkVideoCapabilitiesKHR caps;
    const VkExtent2D extent = { (uint32_t)dimensions.width, (uint32_t)dimensions.height };
    VkExtent2D codedExtent = extent;
    if (!query_encoder_capabilities(&state->owner.handles, state->codec, &caps) ||
        !garnet_vt_encode_coded_extent(state->codec, extent, caps.minCodedExtent, caps.maxCodedExtent, &codedExtent))
        return kVTVideoEncoderNotAvailableNowErr;
    const CFTypeRef profileLevel = CFDictionaryGetValue(state->properties, kVTCompressionPropertyKey_ProfileLevel);
    const OSStatus status = apply_encoder_pixel_attributes(
        state->codec, state->owner.handles.encodeRgb, required_profile_depth(state->codec, profileLevel), output);
    VT_LOG("GARNET_VT enc start: codec=0x%08x %dx%d coded=%ux%u rgb=%d st=%d\n",
           (unsigned)state->codec, (int)dimensions.width, (int)dimensions.height,
           codedExtent.width, codedExtent.height, (int)state->owner.handles.encodeRgb, (int)status);
    if (status) return status;
    state->extent = extent;
    state->codedExtent = codedExtent;
    state->output = output;
    return noErr;
}

static void store_rate_property(CFMutableDictionaryRef dict, CFStringRef key, CFTypeRef value) {
    if (CFEqual(key, CFSTR("ConstantBitRate"))) {
        CFDictionaryRemoveValue(dict, kVTCompressionPropertyKey_AverageBitRate);
        CFDictionaryRemoveValue(dict, kVTCompressionPropertyKey_DataRateLimits);
    } else if (CFEqual(key, kVTCompressionPropertyKey_AverageBitRate) ||
               CFEqual(key, kVTCompressionPropertyKey_DataRateLimits)) {
        CFDictionaryRemoveValue(dict, CFSTR("ConstantBitRate"));
    }
    CFDictionarySetValue(dict, key, value);
}

static CFStringRef preserve_alpha_property_key(void) {
    const CFStringRef *sym = dlsym(RTLD_DEFAULT, "kVTCompressionPropertyKey_PreserveAlphaChannel");
    return (sym && *sym) ? *sym : CFSTR("kVTCodecPropertyKey_PreserveAlphaChannel");
}

static OSStatus set_encoder_property(CMBaseObjectRef object, CFStringRef key, CFTypeRef value) {
    struct encoder *state = *encoder_storage(object);
    if (!state || !key || !value) return kVTParameterErr;
    if (CFEqual(key, kVTCompressionPropertyKey_EncoderID) ||
        CFEqual(key, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder) ||
        CFEqual(key, CFSTR("MaxPixelsPerSecond")) ||
        CFEqual(key, CFSTR("SupportedMaxPixelsPerSecond")) ||
        CFEqual(key, CFSTR("Supports444Encode")))
        return kVTPropertyReadOnlyErr;

    const bool isAvg = CFEqual(key, kVTCompressionPropertyKey_AverageBitRate);
    const bool isLimits = CFEqual(key, kVTCompressionPropertyKey_DataRateLimits);
    const bool isCbr = CFEqual(key, CFSTR("ConstantBitRate"));
    const bool isFps = CFEqual(key, kVTCompressionPropertyKey_ExpectedFrameRate);
    const bool isMaxKey = CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameInterval);
    const bool isMaxKeyDur = CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration);
    const bool isQuality = CFEqual(key, kVTCompressionPropertyKey_Quality);
    const bool isRealTime = CFEqual(key, kVTCompressionPropertyKey_RealTime);
    const bool isReorder = CFEqual(key, kVTCompressionPropertyKey_AllowFrameReordering);
    const bool isProfile = CFEqual(key, kVTCompressionPropertyKey_ProfileLevel);
    const bool isLowLat = CFEqual(key, kVTVideoEncoderSpecification_EnableLowLatencyRateControl);
    const bool isMaxDelay = CFEqual(key, kVTCompressionPropertyKey_MaxFrameDelayCount);
    const bool isSpeed = CFEqual(key, CFSTR("PrioritizeEncodingSpeedOverQuality"));
    const bool isEntropy = CFEqual(key, kVTCompressionPropertyKey_H264EntropyMode);
    const bool isColor = CFEqual(key, kVTCompressionPropertyKey_ColorPrimaries) ||
                         CFEqual(key, kVTCompressionPropertyKey_TransferFunction) ||
                         CFEqual(key, kVTCompressionPropertyKey_YCbCrMatrix);
    const bool isFieldCount = CFEqual(key, CFSTR("FieldCount"));
    char keyBuf[64];
    const bool keyIsAscii = CFStringGetCString(key, keyBuf, sizeof(keyBuf), kCFStringEncodingASCII);
    const bool isPreserveAlpha = CFEqual(key, preserve_alpha_property_key()) ||
                                 (keyIsAscii && garnet_vt_is_preserve_alpha_property_key(keyBuf));
    const bool isBenignPrProp = keyIsAscii && garnet_vt_is_benign_encoder_property_key(keyBuf);

    if (isEntropy && state->codec != kCMVideoCodecType_H264) return kVTPropertyNotSupportedErr;
    if (!isAvg && !isLimits && !isCbr && !isFps && !isMaxKey && !isMaxKeyDur && !isQuality &&
        !isRealTime && !isReorder && !isProfile && !isLowLat && !isMaxDelay && !isSpeed &&
        !isEntropy && !isColor && !isPreserveAlpha && !isBenignPrProp) {
        VT_LOG("GARNET_VT enc setProp UNSUPPORTED key=%s\n", keyIsAscii ? keyBuf : "<non-ascii>");
        return kVTPropertyNotSupportedErr;
    }

    /* Fail closed on PreserveAlphaChannel=true (VCN 5.0 H.264/HEVC/AV1 do not encode alpha);
     * accept explicit false and reject non-boolean values. */
    if (isPreserveAlpha) {
        const bool isBool = (CFGetTypeID(value) == CFBooleanGetTypeID());
        const OSStatus alphaSt = garnet_vt_preserve_alpha_policy(
            (uint32_t)state->codec, isBool, isBool && CFEqual(value, kCFBooleanTrue));
        if (alphaSt != noErr) return alphaSt;
    }
    /* Progressive-only VCN 5.0 encoder: accept FieldCount=1 and fail closed on interlaced FieldCount > 1. */
    if (isFieldCount) {
        int64_t fieldCount = 0;
        const bool exactInt = garnet_vt_read_exact_int64(value, &fieldCount);
        const OSStatus fcSt = garnet_vt_field_count_policy(exactInt, fieldCount);
        if (fcSt != noErr) return fcSt;
    }

    /* Validate AllowFrameReordering against supported B-frame codecs (H.264, HEVC, AV1). */
    if (isReorder) {
        if (CFGetTypeID(value) != CFBooleanGetTypeID()) return kVTParameterErr;
        if (CFEqual(value, kCFBooleanTrue) && !garnet_vt_reorder_codec_supported(state->codec))
            return kVTParameterErr;
    }
    if ((isRealTime || isLowLat || isSpeed) && CFGetTypeID(value) != CFBooleanGetTypeID()) return kVTParameterErr;

    uint32_t maxKeyVal = 0;
    int64_t maxDelayVal = 0;
    double maxKeyDurVal = 0.0, qualityVal = 0.0;
    CMTime fpsDuration = kCMTimeInvalid;
    if (isAvg || isCbr) {
        int64_t bitrate = 0;
        if (!garnet_vt_read_exact_int64(value, &bitrate) || bitrate <= 0)
            return kVTParameterErr;
    } else if (isLimits) {
        if (!garnet_vt_validate_data_rate_limits(value, NULL, NULL)) return kVTParameterErr;
    } else if (isFps) {
        if (!parse_expected_fps(value, &fpsDuration)) return kVTParameterErr;
    } else if (isMaxKey) {
        int64_t interval = 0;
        if (!garnet_vt_read_exact_int64(value, &interval) || interval < 0 || interval > UINT32_MAX)
            return kVTParameterErr;
        maxKeyVal = (uint32_t)interval;
    } else if (isMaxDelay) {
        if (!garnet_vt_read_exact_int64(value, &maxDelayVal) || maxDelayVal < kVTUnlimitedFrameDelayCount)
            return kVTParameterErr;
    } else if (isMaxKeyDur) {
        if (CFGetTypeID(value) != CFNumberGetTypeID() ||
            !CFNumberGetValue(value, kCFNumberDoubleType, &maxKeyDurVal) ||
            !isfinite(maxKeyDurVal) || maxKeyDurVal < 0.0)
            return kVTParameterErr;
    } else if (isQuality) {
        if (CFGetTypeID(value) != CFNumberGetTypeID() ||
            !CFNumberGetValue(value, kCFNumberDoubleType, &qualityVal) ||
            !isfinite(qualityVal) || qualityVal < 0.0 || qualityVal > 1.0)
            return kVTParameterErr;
    } else if (isEntropy) {
        if (CFGetTypeID(value) != CFStringGetTypeID() ||
            (!CFEqual(value, kVTH264EntropyMode_CABAC) && !CFEqual(value, kVTH264EntropyMode_CAVLC)))
            return kVTParameterErr;
    } else if (isProfile) {
        struct garnet_vt_profile_level parsed8 = {0};
        struct garnet_vt_profile_level parsed10 = {0};
        const bool ok8 = parse_cf_profile_level(state->codec, 8, value, &parsed8);
        const bool ok10 = state->codec != kCMVideoCodecType_H264 &&
                          parse_cf_profile_level(state->codec, 10, value, &parsed10);
        if (!ok8 && !ok10) return kVTParameterErr;
        const bool wants444_8 = ok8 && parsed8.chroma == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR;
        const bool wants444_10 = ok10 && parsed10.chroma == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR;
        if ((wants444_8 || wants444_10) &&
            !((wants444_8 && state->supports444_8) || (wants444_10 && state->supports444_10))) {
            return kVTPropertyNotSupportedErr;
        }
    } else if (isColor) {
        if (!read_color_code_point(key, value, NULL, NULL)) return kVTParameterErr;
    }

    pthread_mutex_lock(&state->lock);
    OSStatus status = noErr;
    encoder_session refreshOutput = NULL;
    uint32_t refreshDepth = 0u;
    if (!state->video.handle) {
        store_rate_property(state->properties, key, value);
        if (isMaxKey) state->maxKeyInterval = maxKeyVal;
        else if (isMaxKeyDur) state->maxKeyDurationSec = maxKeyDurVal;
        else if (isMaxDelay) {
            state->hasMaxFrameDelay = true;
            state->maxFrameDelayCount = maxDelayVal;
        } else if (isQuality) {
            state->hasQuality = true;
            state->quality = qualityVal;
        } else if (isProfile && state->output) {
            refreshOutput = state->output;
            refreshDepth = required_profile_depth(state->codec, value);
        }
    } else if (isMaxKey) {
        CFDictionarySetValue(state->properties, key, value);
        state->maxKeyInterval = maxKeyVal;
    } else if (isMaxKeyDur) {
        CFDictionarySetValue(state->properties, key, value);
        state->maxKeyDurationSec = maxKeyDurVal;
    } else if (isQuality) {
        const int32_t nextQp = garnet_vt_quality_to_qp(qualityVal, state->minQp, state->maxQp);
        if (nextQp < 0) {
            status = kVTParameterErr;
        } else {
            CFDictionarySetValue(state->properties, key, value);
            state->hasQuality = true;
            state->quality = qualityVal;
            state->qp = nextQp;
        }
    } else if (isAvg || isLimits || isCbr || isFps) {
        CFMutableDictionaryRef candidate = CFDictionaryCreateMutableCopy(NULL, 0, state->properties);
        if (!candidate) {
            status = kVTAllocationFailedErr;
        } else {
            store_rate_property(candidate, key, value);
            const CMTime duration = isFps ? fpsDuration : state->frameDuration;
            struct garnet_vt_rate_control nextRate;
            bool reordering = false;
            if (garnet_vt_rate_from_properties(candidate, candidate, duration, &state->encodeCaps,
                                               &nextRate, &reordering) != VK_SUCCESS) {
                CFRelease(candidate);
                status = kVTParameterErr;
            } else {
                const bool modeChanged = nextRate.info.rateControlMode != state->appliedRate.info.rateControlMode;
                const bool needsUpdate = modeChanged ||
                    nextRate.info.rateControlMode != VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
                CFRelease(state->properties);
                state->properties = candidate;
                state->frameDuration = duration;
                garnet_vt_telemetry_update_budget(&state->ring.telemetry,
                                                  cmtime_frame_budget_ns(duration, state->frameDuration));
                state->rate = nextRate;
                garnet_vt_rate_control_rebind(&state->rate);
                if (needsUpdate) {
                    state->rate.pendingUpdate = true;
                    state->rate.previousInfo = &state->appliedRate.info;
                }
            }
        }
    } else if (keyIsAscii && garnet_vt_encoder_prop_mutable_post_init(keyBuf)) {
        CFDictionarySetValue(state->properties, key, value);
    } else {
        status = kVTPropertyReadOnlyErr;
    }
    const bool encodeRgb = state->owner.handles.encodeRgb;
    const FourCharCode codec = state->codec;
    pthread_mutex_unlock(&state->lock);
    if (status == noErr && refreshOutput) {
        status = apply_encoder_pixel_attributes(codec, encodeRgb, refreshDepth, refreshOutput);
    }
    if (status != noErr) {
        VT_LOG("GARNET_VT enc setProp FAIL key=%s st=%d\n", keyIsAscii ? keyBuf : "<non-ascii>", (int)status);
    }
    return status;
}

static OSStatus copy_encoder_property(CMBaseObjectRef object, CFStringRef key, CFAllocatorRef allocator, void *out) {
    (void)allocator;
    struct encoder *state = *encoder_storage(object);
    if (!state || !key) return kVTParameterErr;
    pthread_mutex_lock(&state->lock);
    CFTypeRef value = CFDictionaryGetValue(state->properties, key);
    bool owned = false;
    if (CFEqual(key, kVTCompressionPropertyKey_EncoderID)) value = encoder_identifier(state->codec);
    else if (CFEqual(key, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder)) value = kCFBooleanTrue;
    else if (CFEqual(key, CFSTR("MaxPixelsPerSecond")) || CFEqual(key, CFSTR("SupportedMaxPixelsPerSecond"))) {
        const int64_t rate = (int64_t)garnet_vt_max_pixels_per_second(state->maxCodedExtent, (uint32_t)state->codec, true);
        if (rate > 0) {
            value = CFNumberCreate(NULL, kCFNumberSInt64Type, &rate);
            owned = (value != NULL);
        }
    } else if (CFEqual(key, CFSTR("Supports444Encode"))) {
        value = (state->supports444_8 || state->supports444_10) ? kCFBooleanTrue : kCFBooleanFalse;
    } else if (!value && CFEqual(key, kVTCompressionPropertyKey_AllowFrameReordering)) {
        const bool enabled = state->video.handle ? state->reorder.enabled
                                                 : garnet_vt_reorder_codec_supported(state->codec);
        value = enabled ? kCFBooleanTrue : kCFBooleanFalse;
    } else if (!value && (CFEqual(key, preserve_alpha_property_key()) ||
                          CFEqual(key, CFSTR("PreserveAlphaChannel")))) {
        value = garnet_vt_preserve_alpha_default(false, false) ? kCFBooleanTrue : kCFBooleanFalse;
    }
    if (value && out) *(CFTypeRef *)out = owned ? value : CFRetain(value);
    else if (value && owned) CFRelease(value);
    pthread_mutex_unlock(&state->lock);
    return value ? noErr : kVTPropertyNotSupportedErr;
}

static VkResult create_encode_session(struct encoder *state, VkFormat input, uint32_t depth, bool fullRange, CMTime duration) {
    const VkFormat nv12 = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    const VkFormat p010 = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
    const bool hevc = state->codec == kCMVideoCodecType_HEVC;
    const bool av1 = state->codec == kCMVideoCodecType_AV1;
    const bool rgb = input != nv12 && input != p010;
    const struct garnet_video_device *device = &state->owner.handles;
    if ((rgb && !device->encodeRgb) || (depth == 10 && !hevc && !av1)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    const CFTypeRef profileLevel = CFDictionaryGetValue(state->properties, kVTCompressionPropertyKey_ProfileLevel);
    struct garnet_vt_profile_level parsedLevel = {
        .h264Profile = STD_VIDEO_H264_PROFILE_IDC_HIGH,
        .h264Level = STD_VIDEO_H264_LEVEL_IDC_INVALID,
        .h265Profile = depth == 10 ? STD_VIDEO_H265_PROFILE_IDC_MAIN_10 : STD_VIDEO_H265_PROFILE_IDC_MAIN,
        .h265Level = STD_VIDEO_H265_LEVEL_IDC_INVALID,
        .av1Profile = STD_VIDEO_AV1_PROFILE_MAIN,
        .av1Level = STD_VIDEO_AV1_LEVEL_INVALID,
        .chroma = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR,
        .autoLevel = true,
    };
    if (profileLevel && !parse_cf_profile_level(state->codec, depth, profileLevel, &parsedLevel)) {
        const uint32_t altDepth = (depth == 10u) ? 8u : 10u;
        if (rgb && (hevc || av1) && parse_cf_profile_level(state->codec, altDepth, profileLevel, &parsedLevel)) {
            depth = altDepth;
        } else {
            return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
        }
    }
    const VkVideoChromaSubsamplingFlagsKHR chroma =
        parsedLevel.chroma ? parsedLevel.chroma : VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    if (chroma == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR) {
        const bool hwSupports444 = (depth == 10u) ? state->supports444_10 : state->supports444_8;
        if (!hwSupports444) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    }
    const StdVideoH264ProfileIdc profileId = av1 || hevc ? STD_VIDEO_H264_PROFILE_IDC_HIGH : parsedLevel.h264Profile;
    VkResult result = garnet_vt_init_profile(&state->profile, state->codec, VK_QUEUE_VIDEO_ENCODE_BIT_KHR,
                                            chroma, depth, profileId, false);
    if (result != VK_SUCCESS) return result;
    const CFTypeRef lowLatency = CFDictionaryGetValue(state->properties, kVTVideoEncoderSpecification_EnableLowLatencyRateControl);
    const CFTypeRef realTime = CFDictionaryGetValue(state->properties, kVTCompressionPropertyKey_RealTime);
    state->usage = (VkVideoEncodeUsageInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_USAGE_INFO_KHR,
        .pNext = state->profile.info.pNext,
        .tuningMode = lowLatency == kCFBooleanTrue ? VK_VIDEO_ENCODE_TUNING_MODE_ULTRA_LOW_LATENCY_KHR :
                      realTime == kCFBooleanTrue ? VK_VIDEO_ENCODE_TUNING_MODE_LOW_LATENCY_KHR : VK_VIDEO_ENCODE_TUNING_MODE_DEFAULT_KHR };
    state->profile.info.pNext = &state->usage;

    struct garnet_vt_encode_color color = {
        .fullRange = fullRange,
        .colorPrimaries = 2,
        .transferCharacteristics = 2,
        .matrixCoefficients = 2,
    };
    const CFTypeRef primariesVal = CFDictionaryGetValue(state->properties, kVTCompressionPropertyKey_ColorPrimaries);
    const CFTypeRef transferVal = CFDictionaryGetValue(state->properties, kVTCompressionPropertyKey_TransferFunction);
    const CFTypeRef matrixVal = CFDictionaryGetValue(state->properties, kVTCompressionPropertyKey_YCbCrMatrix);
    if (primariesVal) {
        bool specified = false;
        if (!read_color_code_point(kVTCompressionPropertyKey_ColorPrimaries, primariesVal,
                                   &color.colorPrimaries, &specified))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        if (specified) color.hasColorDescription = true;
    }
    if (transferVal) {
        bool specified = false;
        if (!read_color_code_point(kVTCompressionPropertyKey_TransferFunction, transferVal,
                                   &color.transferCharacteristics, &specified))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        if (specified) color.hasColorDescription = true;
    }
    if (matrixVal) {
        bool specified = false;
        if (!read_color_code_point(kVTCompressionPropertyKey_YCbCrMatrix, matrixVal,
                                   &color.matrixCoefficients, &specified))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        if (specified) color.hasColorDescription = true;
    }

    if (rgb) {
        state->rgbProfile = (VkVideoEncodeProfileRgbConversionInfoVALVE){
            .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_PROFILE_RGB_CONVERSION_INFO_VALVE,
            .pNext = state->profile.info.pNext, .performEncodeRgbConversion = VK_TRUE };
        state->profile.info.pNext = &state->rgbProfile;
    }
    VkVideoEncodeH264CapabilitiesKHR avc = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR };
    VkVideoEncodeH265CapabilitiesKHR h265 = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR };
    VkVideoEncodeAV1CapabilitiesKHR av1Caps = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR };
    VkVideoEncodeCapabilitiesKHR encode = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR,
        .pNext = av1 ? (void *)&av1Caps : hevc ? (void *)&h265 : (void *)&avc };
    VkVideoEncodeRgbConversionCapabilitiesVALVE rgbCaps = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_RGB_CONVERSION_CAPABILITIES_VALVE, .pNext = &encode };
    VkVideoCapabilitiesKHR caps = { .sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR,
        .pNext = rgb ? (void *)&rgbCaps : (void *)&encode };
    PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR query = (PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR)
        device->getInstanceProcAddr(device->instance, "vkGetPhysicalDeviceVideoCapabilitiesKHR");
    result = query ? query(device->physicalDevice, &state->profile.info, &caps) : VK_ERROR_FEATURE_NOT_PRESENT;
    if (result != VK_SUCCESS) return result;
    VkVideoEncodeRgbModelConversionFlagBitsVALVE rgbModel = VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_709_BIT_VALVE;
    if (rgb && !garnet_vt_select_rgb_model(rgbCaps.rgbModels, &color.matrixCoefficients, &rgbModel))
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    const VkVideoEncodeSessionRgbConversionCreateInfoVALVE conversion = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_RGB_CONVERSION_CREATE_INFO_VALVE,
        .rgbModel = rgbModel,
        .rgbRange = VK_VIDEO_ENCODE_RGB_RANGE_COMPRESSION_NARROW_RANGE_BIT_VALVE,
        .xChromaOffset = VK_VIDEO_ENCODE_RGB_CHROMA_OFFSET_COSITED_EVEN_BIT_VALVE,
        .yChromaOffset = VK_VIDEO_ENCODE_RGB_CHROMA_OFFSET_COSITED_EVEN_BIT_VALVE };
    const VkExtent2D coded = (state->codedExtent.width && state->codedExtent.height) ? state->codedExtent : state->extent;
    if (av1) {
        const VkExtent2D align = av1Caps.codedPictureAlignment;
        if (!av1Caps.maxSingleReferenceCount || !(av1Caps.singleReferenceNameMask & 1u) || !av1Caps.maxOperatingPoints ||
            av1Caps.requiresGopRemainingFrames || av1Caps.maxQIndex > 255 || av1Caps.minQIndex > av1Caps.maxQIndex ||
            !align.width || !align.height) return VK_ERROR_FEATURE_NOT_PRESENT;
        state->padded = coded.width % align.width || coded.height % align.height ||
                        coded.width != state->extent.width || coded.height != state->extent.height;
        state->minQp = (int32_t)av1Caps.minQIndex;
        state->maxQp = (int32_t)av1Caps.maxQIndex;
        state->qp = state->hasQuality ? garnet_vt_quality_to_qp(state->quality, state->minQp, state->maxQp)
                                      : (state->minQp > 128 ? state->minQp : state->maxQp < 128 ? state->maxQp : 128);
    } else {
        const int minQp = hevc ? h265.minQp : avc.minQp, maxQp = hevc ? h265.maxQp : avc.maxQp;
        if (!(hevc ? h265.maxPPictureL0ReferenceCount && h265.maxSliceSegmentCount : avc.maxPPictureL0ReferenceCount && avc.maxSliceCount) ||
            minQp < 0 || maxQp > 51 || minQp > maxQp) return VK_ERROR_FEATURE_NOT_PRESENT;
        state->minQp = minQp;
        state->maxQp = maxQp;
        state->qp = state->hasQuality ? garnet_vt_quality_to_qp(state->quality, state->minQp, state->maxQp)
                                      : (minQp > 24 ? minQp : maxQp < 24 ? maxQp : 24);
    }
    if (state->qp < 0) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    const CFTypeRef frameRate = CFDictionaryGetValue(state->properties, kVTCompressionPropertyKey_ExpectedFrameRate);
    const bool frameRateKnown = frameRate || (CMTIME_IS_NUMERIC(duration) && duration.value > 0 && duration.timescale > 0);
    if (frameRate) {
        if (!parse_expected_fps(frameRate, &duration)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    } else if (!CMTIME_IS_NUMERIC(duration) || duration.value <= 0 || duration.timescale <= 0) {
        duration = CMTimeMake(1, 30);
    }
    bool reordering;
    result = garnet_vt_rate_from_properties(state->properties, state->properties, duration, &encode, &state->rate, &reordering);
    if (result != VK_SUCCESS) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    garnet_vt_rate_control_rebind(&state->rate);
    state->appliedRate = state->rate;
    garnet_vt_rate_control_rebind(&state->appliedRate);
    state->encodeCaps = encode;
    state->encodeCaps.pNext = NULL;
    state->frameDuration = duration;

    const bool allowReorder =
        garnet_vt_reorder_codec_supported(state->codec) &&
        reordering &&
        realTime != kCFBooleanTrue &&
        lowLatency != kCFBooleanTrue &&
        (!state->hasMaxFrameDelay || state->maxFrameDelayCount < 0 || state->maxFrameDelayCount >= 2) &&
        caps.maxDpbSlots >= 3u &&
        caps.maxActiveReferencePictures >= 2u &&
        (av1
            ? (av1Caps.maxBidirectionalCompoundReferenceCount >= 2u &&
               (av1Caps.bidirectionalCompoundReferenceNameMask & (1u | (1u << 6))) == (1u | (1u << 6)))
            : hevc
                ? (h265.maxBPictureL0ReferenceCount >= 1u &&
                   h265.maxL1ReferenceCount >= 1u)
                : (profileId != STD_VIDEO_H264_PROFILE_IDC_BASELINE &&
                   avc.maxBPictureL0ReferenceCount >= 1u &&
                   avc.maxL1ReferenceCount >= 1u));
    uint32_t maxB = 0u;
    if (allowReorder) {
        if (state->hasMaxFrameDelay && state->maxFrameDelayCount == 2) {
            maxB = 1u;
        } else if (hevc && caps.maxDpbSlots >= GARNET_VT_REORDER_DPB_SLOTS &&
                   (!state->hasMaxFrameDelay || state->maxFrameDelayCount < 0 || state->maxFrameDelayCount >= 4) &&
                   h265.maxSubLayerCount >= 3u) {
            maxB = GARNET_VT_REORDER_MAX_B;
        } else {
            /* H.264 defaults to flat 2-B (no reference B-frames, reorder depth 1) matching Apple VT;
             * MainConcept MP4 muxer (Premiere Pro) mis-tags H.264 B_ref as sdtp is_depended_on=NO. */
            maxB = 2u;
        }
    }
    if (!garnet_vt_reorder_init(&state->reorder, state->codec, maxB))
        return VK_ERROR_FEATURE_NOT_PRESENT;
    const uint32_t dpbSlots = garnet_vt_reorder_dpb_slots_for_max_b(state->reorder.maxBFrames);
    const uint32_t maxActiveRefs = state->reorder.enabled ? 2u : 1u;

    struct garnet_vt_level_need levelNeed = {
        .width = coded.width,
        .height = coded.height,
        .bitrate = state->rate.info.layerCount ? state->rate.layer.maxBitrate : 0u,
        .bFrames = state->reorder.enabled ? state->reorder.maxBFrames : 0u,
    };
    if (frameRateKnown && duration.value <= UINT32_MAX) {
        levelNeed.fpsNumerator = (uint32_t)duration.timescale;
        levelNeed.fpsDenominator = (uint32_t)duration.value;
    }

    struct garnet_vt_h264_encoder parameters;
    struct garnet_vt_h265_encoder hevcParameters;
    struct garnet_vt_av1_encoder av1Parameters;
    const void *codecParameters;
    StdVideoAV1Level av1Level = av1Caps.maxLevel;
    if (av1) {
        if (parsedLevel.autoLevel) {
            av1Level = garnet_vt_av1_auto_level(&levelNeed, av1Caps.maxLevel);
        } else {
            if (parsedLevel.av1Level > av1Caps.maxLevel) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
            av1Level = parsedLevel.av1Level;
        }
        result = garnet_vt_av1_encode_parameters_ex(&av1Parameters, coded, depth, av1Level, &color);
        codecParameters = &av1Parameters.info;
    } else if (hevc) {
        levelNeed.dpbFrames = dpbSlots;
        StdVideoH265LevelIdc hevcLevel = h265.maxLevelIdc;
        if (parsedLevel.autoLevel) {
            hevcLevel = garnet_vt_h265_auto_level(&levelNeed, h265.maxLevelIdc);
        } else {
            if (parsedLevel.h265Level > h265.maxLevelIdc) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
            hevcLevel = parsedLevel.h265Level;
        }
        const uint8_t hevcMaxReorder = state->reorder.enabled
            ? (uint8_t)(state->reorder.maxBFrames >= 3u ? 2u : 1u)
            : 0u;
        const uint8_t hevcSubLayers = state->reorder.enabled
            ? (uint8_t)(state->reorder.maxBFrames >= 3u ? 3u : 2u)
            : 1u;
        result = garnet_vt_h265_encode_parameters_gop(&hevcParameters, coded, state->extent, depth, hevcLevel,
                                                      (uint8_t)dpbSlots, hevcMaxReorder, hevcSubLayers, &color);
        codecParameters = &hevcParameters.info;
    } else {
        const CFTypeRef entropy = CFDictionaryGetValue(state->properties, kVTCompressionPropertyKey_H264EntropyMode);
        const bool cabac = entropy ? CFEqual(entropy, kVTH264EntropyMode_CABAC)
                                   : (profileId != STD_VIDEO_H264_PROFILE_IDC_BASELINE);
        const uint8_t h264MaxRefs = state->reorder.enabled
            ? (uint8_t)(state->reorder.maxBFrames >= 3u ? 3u : 2u)
            : 1u;
        levelNeed.dpbFrames = h264MaxRefs;
        StdVideoH264LevelIdc h264Level = avc.maxLevelIdc;
        if (parsedLevel.autoLevel) {
            h264Level = garnet_vt_h264_auto_level(&levelNeed, profileId == STD_VIDEO_H264_PROFILE_IDC_HIGH,
                                                  avc.maxLevelIdc);
        } else {
            if (parsedLevel.h264Level > avc.maxLevelIdc) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
            h264Level = parsedLevel.h264Level;
        }
        result = garnet_vt_h264_encode_parameters_cropped(&parameters, coded, state->extent, profileId, h264Level, cabac,
                                                          parsedLevel.h264Constrained,
                                                          h264MaxRefs, &color);
        codecParameters = &parameters.info;
    }
    if (result != VK_SUCCESS) return result;
    const VkFormat dpb = depth == 10 ? p010 : nv12;
    const VkVideoSessionCreateInfoKHR session = { .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR,
        .pNext = rgb ? &conversion : NULL, .queueFamilyIndex = device->videoFamily, .pVideoProfile = &state->profile.info,
        .maxCodedExtent = coded, .pictureFormat = input, .referencePictureFormat = dpb,
        .maxDpbSlots = dpbSlots, .maxActiveReferencePictures = maxActiveRefs };
    result = garnet_vt_create_session(device, &session, codecParameters, &state->video);
    if (result == VK_SUCCESS) {
        if (av1) result = garnet_vt_create_av1_encode_format(device, &state->video, state->extent, depth, av1Level, &state->format);
        else result = garnet_vt_create_h26x_encode_format(device, &state->video, 0, 0, 0, &state->format);
    }
    if (result == VK_SUCCESS) result = garnet_vt_create_dpb(device, &state->profile.info, coded, dpb, dpbSlots, true, &state->dpb);
    if (result == VK_SUCCESS) result = garnet_vt_ring_init(device, true, &state->profile.info, &state->ring);
    if (result == VK_SUCCESS) {
        garnet_vt_telemetry_init(&state->ring.telemetry, cmtime_frame_budget_ns(duration, duration));
        for (uint32_t i = 0; result == VK_SUCCESS && i < GARNET_VT_INFLIGHT_SLOTS; ++i) {
            result = garnet_vt_create_bitstream(device, &state->video, &state->profile.info,
                                                GARNET_VT_ENCODE_SLOT_BITSTREAM_BYTES, &state->ring.slots[i].bitstream);
        }
    }
    if (result == VK_SUCCESS) {
        state->dpbSlots = dpbSlots;
        state->dpbInitialized = false;
        state->sessionInitialized = false;
        state->inputFormat = input;
        state->fullRange = fullRange;
    } else {
        destroy_encode_resources(state);
    }
    VT_LOG("GARNET_VT enc session: codec=0x%08x fmt=%d depth=%u full=%d coded=%ux%u reorder=%d(maxB=%u) res=%d\n",
           (unsigned)state->codec, (int)input, depth, (int)fullRange, coded.width, coded.height,
           (int)state->reorder.enabled, state->reorder.maxBFrames, (int)result);
    return result;
}

static bool describe_encode_pixel_locked(struct encoder *state, CVPixelBufferRef image, OSType pixel, VkFormat input,
                                         struct garnet_vt_surface *surface, CVPixelBufferRef *activePixelOut) {
    CVPixelBufferRef activePixel = image;
    IOSurfaceRef io = CVPixelBufferGetIOSurface(image);
    bool described = false;
    if (io) {
        described = garnet_vt_describe_iosurface(io, surface) &&
                    surface->layout.width == state->extent.width &&
                    surface->layout.height == state->extent.height &&
                    surface->layout.format == input;
    }
    if (!described) {
        /* Drain in-flight ring before overwriting shared CPU stagingPixel. */
        if (!wait_encode_ring_locked(state, true)) return false;
        described = garnet_vt_stage_pixel_buffer(image, &state->stagingPixel, state->extent.width,
                                                 state->extent.height, pixel, surface);
        activePixel = state->stagingPixel;
    }
    if (activePixelOut) *activePixelOut = activePixel;
    return described;
}

/*
 * Called with the lock held after a failure. Gives every frame the reorder path still owes its one callback, after
 * the frames already on the hardware, and drops the lock around each call. An invalidated session gets none.
 */
static void abandon_reorder_locked(struct encoder *state, const struct garnet_vt_reorder_job *jobs, uint32_t firstJob,
                                   uint32_t jobCount, OSStatus error) {
    void *frames[GARNET_VT_REORDER_MAX_ABANDON];
    const uint32_t count = garnet_vt_reorder_abandon(&state->reorder, jobs, firstJob, jobCount, frames);
    state->poisoned = true; /* The queue assumed these pictures exist; nothing later can predict from them. */
    release_pending_reorder(state);
    if (!count) return;

    const bool onEmitThread = state->emitting && pthread_equal(state->emitThread, pthread_self());
    while (!onEmitThread && state->pendingAsyncTasks > 0 && !state->invalidated)
        pthread_cond_wait(&state->emitCond, &state->lock);

    for (uint32_t i = 0; i < count && !state->invalidated && state->output; ++i) {
        const encoder_session output = state->output;
        state->emitting = true;
        state->emitThread = pthread_self();
        pthread_mutex_unlock(&state->lock);
        (void)emit_encoded(output, (encoder_frame)frames[i], error, 0, NULL);
        pthread_mutex_lock(&state->lock);
        state->emitting = onEmitThread;
        pthread_cond_broadcast(&state->emitCond);
    }
}

/* Called with state->lock held, !state->poisoned; returns with state->lock unlocked. */
static OSStatus run_reorder_jobs(CMBaseObjectRef object, struct encoder *state,
                                 struct garnet_vt_reorder_job *jobs, uint32_t jobCount) {
    const struct garnet_video_device *device = &state->owner.handles;
    const bool av1 = state->codec == kCMVideoCodecType_AV1;
    const bool hevc = state->codec == kCMVideoCodecType_HEVC;
    const encoder_session output = state->output;
    CFRetain((CFTypeRef)object);

    OSStatus status = noErr;
    uint32_t i = 0; /* On a break, the first job whose frame has not been delivered. */
    for (; i < jobCount; ++i) {
        struct garnet_vt_reorder_job *job = &jobs[i];
        const CMTime jobPts = CMTimeMake(job->input.pts.value, job->input.pts.timescale);
        const CMTime jobDur = job->input.duration.timescale > 0
            ? CMTimeMake(job->input.duration.value, job->input.duration.timescale)
            : state->frameDuration;
        const uint64_t budgetNs = cmtime_frame_budget_ns(jobDur, state->frameDuration);

        if (job->av1EmitShowExisting) {
            /* Drain prior in-flight frames so show_existing OBU emits in strict FIFO order. */
            if (!wait_encode_ring_locked(state, true)) {
                status = kVTVideoEncoderMalfunctionErr;
                break;
            }
            uint8_t obu[3];
            const size_t obuBytes = garnet_vt_av1_write_show_existing_obu(job->showExistingMapIdx, obu);
            const CMSampleTimingInfo timing = {
                .duration = jobDur,
                .presentationTimeStamp = jobPts,
                .decodeTimeStamp = kCMTimeInvalid,
            };
            CMSampleBufferRef sample = NULL;
            const VkResult sampleRes = garnet_vt_create_encoded_sample(state->format, obu, obuBytes, &timing,
                                                                       false, false, false, &sample);
            if (sampleRes != VK_SUCCESS || !sample) {
                state->poisoned = true;
                status = encode_error_status(sampleRes, true);
                break;
            }
            state->emitting = true;
            state->emitThread = pthread_self();
            pthread_mutex_unlock(&state->lock);
            const OSStatus emitStatus = emit_encoded(output, (encoder_frame)job->input.frame, noErr, 0, sample);
            CFRelease(sample);
            pthread_mutex_lock(&state->lock);
            state->emitting = false;
            pthread_cond_broadcast(&state->emitCond);
            if (emitStatus) {
                state->poisoned = true;
                status = emitStatus;
                ++i;
                break;
            }
            ++state->framesSinceKey;
            continue;
        }

        CVPixelBufferRef jobPixel = (CVPixelBufferRef)job->input.image;
        if (!jobPixel) {
            state->poisoned = true;
            status = kVTVideoEncoderMalfunctionErr;
            break;
        }
        const bool needEmpty = garnet_vt_ring_has_inflight_staging(&state->ring);
        if (!wait_encode_ring_locked(state, needEmpty)) {
            status = kVTVideoEncoderMalfunctionErr;
            break;
        }
        const OSType pixel = CVPixelBufferGetPixelFormatType(jobPixel);
        struct garnet_vt_surface surface;
        CVPixelBufferRef activePixel = NULL;
        if (!describe_encode_pixel_locked(state, jobPixel, pixel, state->inputFormat, &surface, &activePixel)) {
            CVPixelBufferRelease(jobPixel);
            job->input.image = NULL;
            state->poisoned = true;
            status = kVTParameterErr;
            break;
        }

        struct garnet_vt_ring_slot *slot = NULL;
        VkResult result = garnet_vt_ring_begin_free_slot(device, &state->ring, true, true, &slot);
        if (result == VK_SUCCESS && !state->dpbInitialized)
            result = garnet_vt_record_dpb(device, &state->dpb, slot->videoCmd);
        if (result == VK_SUCCESS)
            result = garnet_vt_ring_prepare_surface(device, &state->imports, slot, &surface,
                                                    state->codedExtent, &state->profile.info, false);

        const bool pendingReset = state->rate.pendingUpdate &&
            (!state->rate.previousInfo ||
             state->rate.previousInfo->rateControlMode != state->rate.info.rateControlMode ||
             state->rate.info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR);
        const struct garnet_vt_rate_control *jobRate =
            (pendingReset && job->picType != GARNET_VT_ENC_PIC_IDR) ? &state->appliedRate : &state->rate;

        StdVideoEncodeH264ReferenceInfo h264Out = {0};
        StdVideoEncodeH265ReferenceInfo hevcOut = {0};
        StdVideoEncodeAV1ReferenceInfo av1Out = {0};
        if (result == VK_SUCCESS) {
            PFN_vkResetQueryPool reset = (PFN_vkResetQueryPool)device->getDeviceProcAddr(device->device, "vkResetQueryPool");
            reset(device->device, slot->feedback, 0, 1);
            if (av1) {
                const struct garnet_vt_av1_encode_pic pic = {
                    .dpbSlotCount = state->dpbSlots,
                    .setupSlot = job->setupSlot,
                    .l0Slot = job->l0Slot,
                    .l1Slot = job->l1Slot,
                    .keyframe = job->picType == GARNET_VT_ENC_PIC_IDR,
                    .showFrame = !job->av1HiddenAltref,
                    .showableFrame = job->av1HiddenAltref,
                    .isReference = job->isReference,
                    .orderHint = (uint8_t)(job->displayOrder & 0xFFu),
                    .displayExtent = state->extent,
                    .padded = state->padded,
                    .initialized = state->sessionInitialized,
                    .dpbRefs = state->av1Slots,
                };
                result = garnet_vt_record_av1_encode_pic(device, &state->video, slot->videoCmd, &slot->bitstream,
                                                         &slot->picture.resource, state->dpb.pictures, &pic,
                                                         (uint32_t)state->qp, jobRate, slot->feedback, &av1Out);
            } else if (hevc) {
                const StdVideoH265PictureType picType =
                    job->picType == GARNET_VT_ENC_PIC_IDR ? STD_VIDEO_H265_PICTURE_TYPE_IDR :
                    job->picType == GARNET_VT_ENC_PIC_B ? STD_VIDEO_H265_PICTURE_TYPE_B :
                    STD_VIDEO_H265_PICTURE_TYPE_P;
                const struct garnet_vt_h265_encode_pic pic = {
                    .dpbSlotCount = state->dpbSlots,
                    .setupSlot = job->setupSlot,
                    .l0Slot = job->l0Slot,
                    .l1Slot = job->l1Slot,
                    .hasKeepPosRef = job->hasKeepPosRef,
                    .keepPosRefSlot = job->keepPosRefSlot,
                    .pictureType = picType,
                    .isReference = job->isReference,
                    .temporalId = job->temporalId,
                    .poc = (int32_t)job->displayOrder,
                    .initialized = state->sessionInitialized,
                    .dpbRefs = state->hevcSlots,
                };
                result = garnet_vt_record_h265_encode_pic(device, &state->video, slot->videoCmd, &slot->bitstream,
                                                          &slot->picture.resource, state->dpb.pictures, &pic,
                                                          state->qp, jobRate, slot->feedback, &hevcOut);
            } else {
                const StdVideoH264PictureType picType =
                    job->picType == GARNET_VT_ENC_PIC_IDR ? STD_VIDEO_H264_PICTURE_TYPE_IDR :
                    job->picType == GARNET_VT_ENC_PIC_B ? STD_VIDEO_H264_PICTURE_TYPE_B :
                    STD_VIDEO_H264_PICTURE_TYPE_P;
                const struct garnet_vt_h264_encode_pic pic = {
                    .dpbSlotCount = state->dpbSlots,
                    .setupSlot = job->setupSlot,
                    .l0Slot = job->l0Slot,
                    .l1Slot = job->l1Slot,
                    .pictureType = picType,
                    .isReference = job->isReference,
                    .frameNum = job->h264FrameNum,
                    .poc = (int32_t)(job->displayOrder * 2u),
                    .idrId = job->h264IdrId,
                    .unmarkCount = job->h264UnmarkCount,
                    .unmarkFrameNums = { job->h264UnmarkFrameNums[0], job->h264UnmarkFrameNums[1] },
                    .initialized = state->sessionInitialized,
                    .dpbRefs = state->h264Slots,
                };
                result = garnet_vt_record_h264_encode_pic(device, &state->video, slot->videoCmd, &slot->bitstream,
                                                          &slot->picture.resource, state->dpb.pictures, &pic,
                                                          state->qp, jobRate, slot->feedback, &h264Out);
            }
        }

        if (result == VK_SUCCESS) {
            CVPixelBufferRef retainedActive = CVPixelBufferRetain(activePixel);
            result = garnet_vt_ring_submit_slot(device, &state->ring, slot, true, true, budgetNs, -1, 0, NULL);
            if (result == VK_SUCCESS) {
                const bool sync = (job->picType == GARNET_VT_ENC_PIC_IDR);
                state->dpbInitialized = true;
                state->sessionInitialized = true;
                if (av1) state->av1Slots[job->setupSlot] = av1Out;
                else if (hevc) state->hevcSlots[job->setupSlot] = hevcOut;
                else state->h264Slots[job->setupSlot] = h264Out;
                if (jobRate == &state->rate) {
                    state->appliedRate = state->rate;
                    state->appliedRate.pendingUpdate = false;
                    state->appliedRate.previousInfo = NULL;
                    garnet_vt_rate_control_rebind(&state->appliedRate);
                    state->rate.pendingUpdate = false;
                    state->rate.previousInfo = NULL;
                }
                if (!job->av1HiddenAltref) {
                    if (sync) {
                        state->framesSinceKey = 1;
                        state->lastKeyPts = jobPts;
                        state->hasLastKeyPts = true;
                    } else {
                        ++state->framesSinceKey;
                    }
                }
                state->pendingSlots[slot->index] = (struct pending_encode_slot){
                    .active = true,
                    .frame = (encoder_frame)job->input.frame,
                    .activePixel = retainedActive,
                    .pts = jobPts,
                    .duration = jobDur,
                    .dts = av1 ? kCMTimeInvalid : CMTimeMake(job->dts.value, job->dts.timescale),
                    .sync = sync,
                    .isReference = job->isReference,
                    .earlierDisplayAllowed = !sync && job->isReference,
                    .av1HiddenAltref = job->av1HiddenAltref,
                };
                ++state->pendingAsyncTasks;
                encoder_retain(state);
                CVPixelBufferRelease(jobPixel);
                job->input.image = NULL;
                dispatch_async_f(state->retireQueue, state, retire_one_encode_async);
                continue;
            }
            state->poisoned = true;
            if (slot->state == GARNET_VT_SLOT_WEDGED) {
                quarantine_encode_pixel(state, slot->index, retainedActive);
            } else {
                CVPixelBufferRelease(retainedActive);
                garnet_vt_ring_abort_slot(&state->ring, &state->imports, slot);
            }
            CVPixelBufferRelease(jobPixel);
            job->input.image = NULL;
            status = encode_error_status(result, true);
            break;
        }

        if (slot) garnet_vt_ring_abort_slot(&state->ring, &state->imports, slot);
        CVPixelBufferRelease(jobPixel);
        job->input.image = NULL;
        status = encode_error_status(result, state->poisoned);
        break;
    }

    for (uint32_t j = 0; j < jobCount; ++j) {
        if (jobs[j].input.image) {
            CVPixelBufferRelease((CVPixelBufferRef)jobs[j].input.image);
            jobs[j].input.image = NULL;
        }
    }
    if (status != noErr || state->poisoned)
        abandon_reorder_locked(state, jobs, i, jobCount, status != noErr ? status : kVTVideoEncoderMalfunctionErr);
    if (status != noErr) VT_LOG("GARNET_VT enc reorder fail st=%d poisoned=%d\n", (int)status, (int)state->poisoned);
    pthread_mutex_unlock(&state->lock);
    CFRelease((CFTypeRef)object);
    return status;
}

static OSStatus encode_frame(CMBaseObjectRef object, encoder_frame frame, CVImageBufferRef image, CMTime pts, CMTime duration,
                             CFDictionaryRef properties, VTEncodeInfoFlags *info) {
    struct encoder *state = *encoder_storage(object);
    if (!state || !state->output || !frame || !image || !CMTIME_IS_NUMERIC(pts)) return kVTParameterErr;
    if (!garnet_vt_video_allowed()) return kVTVideoEncoderNotAvailableNowErr;
    const OSType pixel = CVPixelBufferGetPixelFormatType(image);
    uint32_t depth = 0;
    bool fullRange = false;
    const VkFormat input = garnet_vt_encode_surface_format_range(pixel, &depth, &fullRange);
    if (input == VK_FORMAT_UNDEFINED) {
        VT_LOG("GARNET_VT enc frame: unsupported pixel=0x%08x\n", (unsigned)pixel);
        return kVTParameterErr;
    }
    pthread_mutex_lock(&state->lock);
    if (state->emitting && pthread_equal(state->emitThread, pthread_self())) {
        pthread_mutex_unlock(&state->lock);
        return kVTVideoEncoderMalfunctionErr;
    }
    if (state->poisoned || state->invalidated) {
        /* A hardware failure can poison the session while frames still wait in the reorder queue. */
        if (state->poisoned) abandon_reorder_locked(state, NULL, 0, 0, kVTVideoEncoderMalfunctionErr);
        pthread_mutex_unlock(&state->lock);
        return kVTVideoEncoderMalfunctionErr;
    }
    if (CVPixelBufferGetWidth(image) != state->extent.width ||
        CVPixelBufferGetHeight(image) != state->extent.height) {
        pthread_mutex_unlock(&state->lock);
        return kVTParameterErr;
    }
    const struct garnet_video_device *device = &state->owner.handles;
    const bool hevc = state->codec == kCMVideoCodecType_HEVC;
    const bool av1 = state->codec == kCMVideoCodecType_AV1;
    VkResult result = VK_SUCCESS;
    if (!state->video.handle) result = create_encode_session(state, input, depth, fullRange, duration);
    else if (state->inputFormat != input || state->fullRange != fullRange) result = VK_ERROR_FORMAT_NOT_SUPPORTED;
    if (result != VK_SUCCESS) {
        VT_LOG("GARNET_VT enc frame: create/fmt fail res=%d pixel=0x%08x\n", (int)result, (unsigned)pixel);
        pthread_mutex_unlock(&state->lock);
        return encode_error_status(result, false);
    }

    const void *forceKeyProp = properties ? CFDictionaryGetValue(properties, kVTEncodeFrameOptionKey_ForceKeyFrame) : NULL;
    if (state->reorder.enabled) {
        const bool pendingReset = state->rate.pendingUpdate &&
            (!state->rate.previousInfo ||
             state->rate.previousInfo->rateControlMode != state->rate.info.rateControlMode ||
             state->rate.info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR);
        const double elapsedSec = state->hasLastKeyPts ? CMTimeGetSeconds(CMTimeSubtract(pts, state->lastKeyPts)) : 0.0;
        const bool keyframe = pendingReset || garnet_vt_encode_should_keyframe(
            forceKeyProp == kCFBooleanTrue, state->reorder.hasAnchor,
            state->framesSinceKey + state->reorder.pendingCount,
            elapsedSec, state->maxKeyInterval, state->maxKeyDurationSec);
        const struct garnet_vt_reorder_input item = {
            .frame = (void *)frame,
            .image = (void *)CVPixelBufferRetain(image),
            .pts = { .value = pts.value, .timescale = pts.timescale },
            .duration = {
                .value = CMTIME_IS_NUMERIC(duration) ? duration.value : state->frameDuration.value,
                .timescale = CMTIME_IS_NUMERIC(duration) && duration.timescale > 0
                    ? duration.timescale : state->frameDuration.timescale,
            },
            .forceKey = keyframe,
        };
        struct garnet_vt_reorder_job jobs[GARNET_VT_REORDER_MAX_EMIT];
        uint32_t jobCount = 0;
        if (!garnet_vt_reorder_push(&state->reorder, &item, jobs, &jobCount)) {
            CVPixelBufferRelease(image);
            pthread_mutex_unlock(&state->lock);
            return kVTParameterErr;
        }
        if (info) *info = kVTEncodeInfo_Asynchronous;
        if (jobCount == 0) {
            pthread_mutex_unlock(&state->lock);
            return noErr;
        }
        /* The queue has taken the frame, so its outcome arrives through the callback only. */
        (void)run_reorder_jobs(object, state, jobs, jobCount);
        return noErr;
    }

    const bool needEmpty = garnet_vt_ring_has_inflight_staging(&state->ring);
    if (!wait_encode_ring_locked(state, needEmpty)) {
        pthread_mutex_unlock(&state->lock);
        return kVTVideoEncoderMalfunctionErr;
    }

    struct garnet_vt_surface surface;
    CVPixelBufferRef activePixel = NULL;
    if (!describe_encode_pixel_locked(state, image, pixel, input, &surface, &activePixel)) {
        pthread_mutex_unlock(&state->lock);
        return state->poisoned ? kVTVideoEncoderMalfunctionErr : kVTParameterErr;
    }

    const bool hasPrior = av1 ? state->av1Reference.valid : hevc ? state->hevcReference.valid : state->reference.valid;
    const double elapsedSec = state->hasLastKeyPts ? CMTimeGetSeconds(CMTimeSubtract(pts, state->lastKeyPts)) : 0.0;
    const bool keyframe = garnet_vt_encode_should_keyframe(
        forceKeyProp == kCFBooleanTrue, hasPrior, state->framesSinceKey,
        elapsedSec, state->maxKeyInterval, state->maxKeyDurationSec);

    struct garnet_vt_ring_slot *slot = NULL;
    result = garnet_vt_ring_begin_free_slot(device, &state->ring, true, true, &slot);
    if (result == VK_SUCCESS && !state->dpbInitialized)
        result = garnet_vt_record_dpb(device, &state->dpb, slot->videoCmd);
    if (result == VK_SUCCESS)
        result = garnet_vt_ring_prepare_surface(device, &state->imports, slot, &surface,
                                                state->codedExtent, &state->profile.info, false);
    struct garnet_vt_h264_encode_state pending = {0};
    struct garnet_vt_h265_encode_state hevcPending = {0};
    struct garnet_vt_av1_encode_state av1Pending = {0};
    if (result == VK_SUCCESS) {
        PFN_vkResetQueryPool reset = (PFN_vkResetQueryPool)device->getDeviceProcAddr(device->device, "vkResetQueryPool");
        reset(device->device, slot->feedback, 0, 1);
        if (av1)
            result = garnet_vt_record_av1_encode(device, &state->video, slot->videoCmd, &slot->bitstream,
                &slot->picture.resource, state->dpb.pictures, &state->av1Reference, keyframe,
                state->padded, state->qp, &state->rate, slot->feedback, &av1Pending);
        else if (hevc)
            result = garnet_vt_record_h265_encode(device, &state->video, slot->videoCmd, &slot->bitstream,
                &slot->picture.resource, state->dpb.pictures, &state->hevcReference, keyframe,
                state->qp, &state->rate, slot->feedback, &hevcPending);
        else
            result = garnet_vt_record_h264_encode(device, &state->video, slot->videoCmd, &slot->bitstream,
                &slot->picture.resource, state->dpb.pictures, &state->reference, keyframe,
                state->qp, &state->rate, slot->feedback, &pending);
    }

    if (result == VK_SUCCESS) {
        const uint64_t budgetNs = cmtime_frame_budget_ns(duration, state->frameDuration);
        CVPixelBufferRef retainedActive = CVPixelBufferRetain(activePixel);
        result = garnet_vt_ring_submit_slot(device, &state->ring, slot, true, true, budgetNs, -1, 0, NULL);
        if (result == VK_SUCCESS) {
            const bool sync = av1 ? av1Pending.reference.frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY :
                hevc ? hevcPending.reference.PicOrderCntVal == 0 : pending.reference.FrameNum == 0;
            state->dpbInitialized = true;
            state->sessionInitialized = true;
            state->appliedRate = state->rate;
            state->appliedRate.pendingUpdate = false;
            state->appliedRate.previousInfo = NULL;
            garnet_vt_rate_control_rebind(&state->appliedRate);
            state->rate.pendingUpdate = false;
            state->rate.previousInfo = NULL;
            if (av1) state->av1Reference = av1Pending;
            else if (hevc) state->hevcReference = hevcPending;
            else state->reference = pending;
            if (sync) {
                state->framesSinceKey = 1;
                state->lastKeyPts = pts;
                state->hasLastKeyPts = true;
            } else {
                ++state->framesSinceKey;
            }
            state->pendingSlots[slot->index] = (struct pending_encode_slot){
                .active = true,
                .frame = frame,
                .activePixel = retainedActive,
                .pts = pts,
                .duration = duration,
                .dts = kCMTimeInvalid,
                .sync = sync,
                .isReference = true,
                .earlierDisplayAllowed = false,
                .av1HiddenAltref = false,
            };
            ++state->pendingAsyncTasks;
            encoder_retain(state);
            pthread_mutex_unlock(&state->lock);
            if (info) *info = kVTEncodeInfo_Asynchronous;
            dispatch_async_f(state->retireQueue, state, retire_one_encode_async);
            return noErr;
        }
        state->poisoned = true;
        if (slot->state == GARNET_VT_SLOT_WEDGED) {
            quarantine_encode_pixel(state, slot->index, retainedActive);
        } else {
            CVPixelBufferRelease(retainedActive);
            garnet_vt_ring_abort_slot(&state->ring, &state->imports, slot);
        }
        pthread_mutex_unlock(&state->lock);
        return encode_error_status(result, true);
    }

    if (slot) garnet_vt_ring_abort_slot(&state->ring, &state->imports, slot);
    const bool poisoned = state->poisoned;
    VT_LOG("GARNET_VT enc submit fail res=%d poisoned=%d\n", (int)result, (int)poisoned);
    pthread_mutex_unlock(&state->lock);
    return encode_error_status(result, poisoned);
}

static OSStatus complete_encoder(CMBaseObjectRef object, CMTime time) {
    (void)time;
    struct encoder *state = *encoder_storage(object);
    if (!state) return kVTParameterErr;
    pthread_mutex_lock(&state->lock);
    if (state->poisoned) {
        abandon_reorder_locked(state, NULL, 0, 0, kVTVideoEncoderMalfunctionErr);
        pthread_mutex_unlock(&state->lock);
        return kVTVideoEncoderMalfunctionErr;
    }
    if (state->reorder.enabled && state->reorder.pendingCount > 0) {
        struct garnet_vt_reorder_job jobs[GARNET_VT_REORDER_MAX_EMIT];
        uint32_t jobCount = 0;
        garnet_vt_reorder_flush(&state->reorder, jobs, &jobCount);
        if (jobCount > 0) {
            const OSStatus rstatus = run_reorder_jobs(object, state, jobs, jobCount);
            if (rstatus != noErr) return rstatus;
            pthread_mutex_lock(&state->lock);
        }
    }
    const bool ok = wait_encode_ring_locked(state, true);
    const OSStatus status = (ok && !state->poisoned) ? noErr : kVTVideoEncoderMalfunctionErr;
    VT_LOG("GARNET_VT enc complete: ok=%d poisoned=%d st=%d\n", (int)ok, (int)state->poisoned, (int)status);
    pthread_mutex_unlock(&state->lock);
    return status;
}

static OSStatus encoder_properties(CMBaseObjectRef object, CFDictionaryRef *properties) {
    struct encoder *state = *encoder_storage(object);
    if (!state || !properties) return kVTParameterErr;
    *properties = NULL;
    pthread_mutex_lock(&state->lock);
    const bool started = state->video.handle != VK_NULL_HANDLE;
    const bool isH264 = state->codec == kCMVideoCodecType_H264;
    pthread_mutex_unlock(&state->lock);
    const void *rwKey[] = { kVTPropertyReadWriteStatusKey };
    const void *rwVal[] = { kVTPropertyReadWriteStatus_ReadWrite };
    const void *roVal[] = { kVTPropertyReadWriteStatus_ReadOnly };
    CFDictionaryRef rwEntry = CFDictionaryCreate(NULL, rwKey, rwVal, 1, &kCFTypeDictionaryKeyCallBacks,
                                                 &kCFTypeDictionaryValueCallBacks);
    CFDictionaryRef roEntry = CFDictionaryCreate(NULL, rwKey, roVal, 1, &kCFTypeDictionaryKeyCallBacks,
                                                 &kCFTypeDictionaryValueCallBacks);
    if (!rwEntry || !roEntry) {
        if (rwEntry) CFRelease(rwEntry);
        if (roEntry) CFRelease(roEntry);
        return kVTAllocationFailedErr;
    }
    CFDictionaryRef createEntry = started ? roEntry : rwEntry;
    const void *keys[] = {
        kVTCompressionPropertyKey_AverageBitRate,
        kVTCompressionPropertyKey_DataRateLimits,
        CFSTR("ConstantBitRate"),
        kVTCompressionPropertyKey_ExpectedFrameRate,
        kVTCompressionPropertyKey_MaxKeyFrameInterval,
        kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration,
        kVTCompressionPropertyKey_Quality,
        preserve_alpha_property_key(),
        CFSTR("CleanAperture"),
        CFSTR("PixelAspectRatio"),
        CFSTR("FieldCount"),
        CFSTR("SourceFrameCount"),
        CFSTR("ExpectedDuration"),
        CFSTR("AllowOpenGOP"),
        CFSTR("MoreFramesBeforeStart"),
        CFSTR("MoreFramesAfterEnd"),
        CFSTR("BaseLayerFrameRate"),
        kVTCompressionPropertyKey_EncoderID,
        kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
        CFSTR("MaxPixelsPerSecond"),
        CFSTR("SupportedMaxPixelsPerSecond"),
        CFSTR("Supports444Encode"),
        kVTCompressionPropertyKey_RealTime,
        kVTCompressionPropertyKey_AllowFrameReordering,
        kVTCompressionPropertyKey_ProfileLevel,
        kVTVideoEncoderSpecification_EnableLowLatencyRateControl,
        kVTCompressionPropertyKey_MaxFrameDelayCount,
        CFSTR("PrioritizeEncodingSpeedOverQuality"),
        kVTCompressionPropertyKey_ColorPrimaries,
        kVTCompressionPropertyKey_TransferFunction,
        kVTCompressionPropertyKey_YCbCrMatrix,
        kVTCompressionPropertyKey_H264EntropyMode,
    };
    const void *values[] = {
        rwEntry, rwEntry, rwEntry, rwEntry, rwEntry, rwEntry, rwEntry,
        rwEntry, rwEntry, rwEntry, rwEntry, rwEntry, rwEntry, rwEntry, rwEntry, rwEntry, rwEntry,
        roEntry, roEntry, roEntry, roEntry, roEntry,
        createEntry, createEntry, createEntry, createEntry, createEntry, createEntry, createEntry, createEntry,
        createEntry, createEntry,
    };
    _Static_assert(sizeof(keys) / sizeof(keys[0]) == sizeof(values) / sizeof(values[0]),
                   "encoder property keys and values must stay aligned");
    const size_t total = sizeof(keys) / sizeof(keys[0]);
    const size_t count = isH264 ? total : total - 1u;
    *properties = CFDictionaryCreate(NULL, keys, values, (CFIndex)count, &kCFTypeDictionaryKeyCallBacks,
                                     &kCFTypeDictionaryValueCallBacks);
    CFRelease(rwEntry);
    CFRelease(roEntry);
    return *properties ? noErr : kVTAllocationFailedErr;
}

#pragma pack(push, 4)
struct encoder_class {
    CMBaseClassVersion version;
    OSStatus (*start)(CMBaseObjectRef, encoder_session, CMVideoDimensions);
    OSStatus (*encode)(CMBaseObjectRef, encoder_frame, CVImageBufferRef, CMTime, CMTime, CFDictionaryRef, VTEncodeInfoFlags *);
    OSStatus (*complete)(CMBaseObjectRef, CMTime);
    OSStatus (*properties)(CMBaseObjectRef, CFDictionaryRef *);
    void *reserved[8];
};
#pragma pack(pop)

_Alignas(8) static const struct {
#if !COREMEDIA_CMBASECLASS_VERSION_IS_POINTER_ALIGNED
    uint32_t padding;
#endif
    CMBaseClass value;
} baseClass = { .value = { .version = 1, .derivedStorageSize = sizeof(struct encoder *),
                          .invalidate = invalidate_encoder, .finalize = finalize_encoder,
                          .copyProperty = copy_encoder_property, .setProperty = set_encoder_property } };
_Alignas(8) static const struct {
#if !COREMEDIA_CMBASECLASS_VERSION_IS_POINTER_ALIGNED
    uint32_t padding;
#endif
    struct encoder_class value;
} encoderClass = { .value = {
    .version = 1, .start = start_encoder, .encode = encode_frame, .complete = complete_encoder, .properties = encoder_properties } };
static const struct { CMBaseVTable base; const struct encoder_class *encoder; } encoderTable = {
    .base.baseClass = &baseClass.value, .encoder = &encoderClass.value };

static OSStatus create_encoder(FourCharCode codec, CFAllocatorRef allocator, CMBaseObjectRef *object) {
    if (codec != kCMVideoCodecType_H264 && codec != kCMVideoCodecType_HEVC && codec != kCMVideoCodecType_AV1) return kVTParameterErr;
    if (!garnet_vt_video_allowed_refresh()) return kVTVideoEncoderNotAvailableNowErr;
    struct encoder *state = calloc(1, sizeof(*state));
    if (!state) return kVTAllocationFailedErr;
    state->codec = codec;
    atomic_init(&state->refs, 1u);
    OSStatus status = kVTAllocationFailedErr;
    if (pthread_mutex_init(&state->lock, NULL)) goto release_state;
    if (pthread_cond_init(&state->emitCond, NULL)) goto release_lock;
    if (pthread_mutex_init(&state->imports.lock, NULL)) goto release_cond;
    state->retireQueue = dispatch_queue_create("org.garnet.vt.encoder.retire", DISPATCH_QUEUE_SERIAL);
    if (!state->retireQueue) goto release_import_lock;
    state->properties = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!state->properties) goto release_queue;
    status = kVTVideoEncoderNotAvailableNowErr;
    if (garnet_vt_acquire_device(&state->owner, NULL, NULL, VK_QUEUE_VIDEO_ENCODE_BIT_KHR, true) != VK_SUCCESS) goto release_properties;
    const struct garnet_video_device *device = &state->owner.handles;
    PFN_vkGetPhysicalDeviceProperties2 query = (PFN_vkGetPhysicalDeviceProperties2)
        device->getInstanceProcAddr(device->instance, "vkGetPhysicalDeviceProperties2");
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT };
    VkPhysicalDeviceProperties2 properties = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &host };
    if (query) query(device->physicalDevice, &properties);
    VkVideoCapabilitiesKHR encCaps = {0};
    if (query_encoder_capabilities(device, codec, &encCaps) &&
        garnet_vt_import_size(1, host.minImportedHostPointerAlignment) &&
        device->getDeviceProcAddr(device->device, "vkDestroyQueryPool")) {
        state->maxCodedExtent = encCaps.maxCodedExtent;
        state->supports444_8 = garnet_vt_probe_encode_444_support(device, (uint32_t)codec, 8u);
        state->supports444_10 = (codec != kCMVideoCodecType_H264) &&
                                garnet_vt_probe_encode_444_support(device, (uint32_t)codec, 10u);
        state->imports.instance = device->instance;
        state->imports.physicalDevice = device->physicalDevice;
        state->imports.device = device->device;
        state->imports.instanceProc = device->getInstanceProcAddr;
        state->imports.proc = device->getDeviceProcAddr;
        state->imports.alignment = host.minImportedHostPointerAlignment;
        state->imports.retain = garnet_vt_retain_iosurface;
        state->imports.release = garnet_vt_release_iosurface;
        state->imports.lockSurface = garnet_vt_lock_iosurface;
        state->imports.unlockSurface = garnet_vt_unlock_iosurface;
        status = CMDerivedObjectCreate(allocator, &encoderTable.base, encoder_class_id(), object);
        if (!status) {
            *encoder_storage(*object) = state;
            VT_LOG("GARNET_VT enc create ok codec=0x%08x\n", (unsigned)codec);
            return noErr;
        }
    }
    VT_LOG("GARNET_VT enc create FAIL codec=0x%08x st=%d\n", (unsigned)codec, (int)status);
    garnet_vt_release_device(&state->owner);
release_properties:
    CFRelease(state->properties);
release_queue:
    dispatch_release(state->retireQueue);
release_import_lock:
    pthread_mutex_destroy(&state->imports.lock);
release_cond:
    pthread_cond_destroy(&state->emitCond);
release_lock:
    pthread_mutex_destroy(&state->lock);
release_state:
    free(state);
    return status;
}

__attribute__((visibility("default")))
OSStatus garnet_vt_register_encoders_v1(void) {
    if (!garnet_vt_video_allowed_refresh()) return kVTVideoEncoderNotAvailableNowErr;
    if (!garnet_vt_videotoolbox_loaded()) return noErr;
    garnet_vt_ensure_rgba_pixel_format_description();
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static bool registered[3];
    pthread_mutex_lock(&lock);
    OSStatus status = noErr;
    if (!registered[0] || !registered[1] || !registered[2]) {
        OSStatus (*registerEncoder)(FourCharCode, CFDictionaryRef, encoder_factory) =
            (OSStatus (*)(FourCharCode, CFDictionaryRef, encoder_factory))dlsym(RTLD_DEFAULT, "VTRegisterVideoEncoderWithInfo");
        if (!encoder_class_id) encoder_class_id = (CMBaseClassID (*)(void))dlsym(RTLD_DEFAULT, "VTVideoEncoderGetClassID");
        if (!emit_encoded) emit_encoded = (OSStatus (*)(encoder_session, encoder_frame, OSStatus, VTEncodeInfoFlags, CMSampleBufferRef))
            dlsym(RTLD_DEFAULT, "VTEncoderSessionEmitEncodedFrame");
        if (!set_pixel_attributes)
            set_pixel_attributes = (OSStatus (*)(encoder_session, CFDictionaryRef))dlsym(RTLD_DEFAULT, "VTEncoderSessionSetPixelBufferAttributes");
        const CFStringRef *hardware = dlsym(RTLD_DEFAULT, "kVTVideoEncoder_IsHardwareAccelerated");
        const CFStringRef hardwareKey = (hardware && *hardware) ? *hardware : CFSTR("VTIsHardwareAccelerated");
        const CFStringRef *ratingSym = dlsym(RTLD_DEFAULT, "kVTVideoEncoder_Rating");
        const CFStringRef ratingKey = (ratingSym && *ratingSym) ? *ratingSym : CFSTR("VTRating");
        const CFStringRef *lowLatSym = dlsym(RTLD_DEFAULT, "kVTVideoEncoder_SupportsLowLatencyRateControl");
        const CFStringRef lowLatKey = (lowLatSym && *lowLatSym) ? *lowLatSym : CFSTR("SupportsLowLatencyRateControl");
        const CFStringRef *reorderSym = dlsym(RTLD_DEFAULT, "kVTVideoEncoderList_SupportsFrameReordering");
        const CFStringRef reorderKey = (reorderSym && *reorderSym) ? *reorderSym : CFSTR("SupportsFrameReordering");
        const bool distinctLowLatSpec = !CFEqual(lowLatKey, kVTVideoEncoderSpecification_EnableLowLatencyRateControl);
        status = kVTVideoEncoderNotAvailableNowErr;
        if (registerEncoder && encoder_class_id && emit_encoded && set_pixel_attributes) {
            const int score = 1000;
            CFNumberRef rating = CFNumberCreate(NULL, kCFNumberIntType, &score);
            const FourCharCode codecs[] = { kCMVideoCodecType_H264, kCMVideoCodecType_HEVC, kCMVideoCodecType_AV1 };
            const CFStringRef names[] = { CFSTR("Garnet H.264"), CFSTR("Garnet HEVC"), CFSTR("Garnet AV1") };
            for (size_t index = 0; index < sizeof(codecs) / sizeof(codecs[0]); ++index) {
                if (registered[index]) continue;
                const void *keys[7];
                const void *values[7];
                CFIndex count = 0;
                keys[count] = CFSTR("CMClassImplementationID"); values[count++] = encoder_identifier(codecs[index]);
                keys[count] = CFSTR("CMClassImplementationName"); values[count++] = names[index];
                keys[count] = ratingKey; values[count++] = rating;
                keys[count] = hardwareKey; values[count++] = kCFBooleanTrue;
                keys[count] = lowLatKey; values[count++] = kCFBooleanTrue;
                if (distinctLowLatSpec) {
                    keys[count] = kVTVideoEncoderSpecification_EnableLowLatencyRateControl;
                    values[count++] = kCFBooleanTrue;
                }
                keys[count] = reorderKey;
                values[count++] = garnet_vt_reorder_codec_supported(codecs[index]) ? kCFBooleanTrue : kCFBooleanFalse;
                CFDictionaryRef info = rating ? CFDictionaryCreate(NULL, keys, values, count, &kCFTypeDictionaryKeyCallBacks,
                    &kCFTypeDictionaryValueCallBacks) : NULL;
                const OSStatus result = info ? registerEncoder(codecs[index], info, create_encoder) : kVTAllocationFailedErr;
                if (info) CFRelease(info);
                registered[index] = result == noErr;
                if (status) status = result;
            }
            if (rating) CFRelease(rating);
        }
    }
    pthread_mutex_unlock(&lock);
    return status;
}
