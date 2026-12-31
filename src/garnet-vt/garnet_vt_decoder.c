#define COREVIDEO_SILENCE_GL_DEPRECATION 1

#include "garnet_vt_device.h"
#include "garnet_vt_debug.h"
#include "garnet_vt_decoder_policy.h"
#include "garnet_vt_images.h"
#include "garnet_vt_iosurface.h"
#include "garnet_vt_pipeline.h"
#include "garnet_vt_sample.h"
#include "spi/VTVideoDecoderSPI.h"

#include <CoreVideo/CoreVideo.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(STD_VIDEO_VP9_NUM_REF_FRAMES == STD_VIDEO_AV1_NUM_REF_FRAMES, "VP9 and AV1 share 8 reference slots");
_Static_assert(GARNET_VT_STATUS_OK == noErr, "OK status mismatch");
_Static_assert(GARNET_VT_STATUS_PARAMETER == kVTParameterErr, "ParameterErr mismatch");
_Static_assert(GARNET_VT_STATUS_ALLOC_FAILED == kVTAllocationFailedErr, "AllocationFailedErr mismatch");
_Static_assert(GARNET_VT_STATUS_BAD_DATA == kVTVideoDecoderBadDataErr, "BadDataErr mismatch");
_Static_assert(GARNET_VT_STATUS_MALFUNCTION == kVTVideoDecoderMalfunctionErr, "MalfunctionErr mismatch");

struct pending_decode_frame {
    bool active;
    VTVideoDecoderFrame frame;
    CVPixelBufferRef buffer;
    bool drop;
};

struct decode_emit_item {
    bool valid;
    VTVideoDecoderFrame frame;
    CVPixelBufferRef buffer;
    OSStatus status;
    VTDecodeInfoFlags flags;
    bool drop;
    bool releaseBuffer;
};

struct decoder {
    struct garnet_vt_device owner;
    struct garnet_vt_session video;
    struct garnet_vt_profile profile;
    struct garnet_vt_h264_parameters h264;
    struct garnet_vt_h264_dpb references;
    struct garnet_vt_h265_parameters h265;
    struct garnet_vt_h265_dpb hevc;
    struct garnet_vt_av1_parameters av1Parameters;
    struct garnet_vt_av1_dpb av1;
    struct garnet_vt_vp9_dpb vp9;
    struct garnet_vt_dpb_image dpb;
    struct garnet_vt_output_pool outputPool;
    struct garnet_vt_optimal_image slotImages[STD_VIDEO_AV1_NUM_REF_FRAMES + 1];
    struct garnet_vt_optimal_image av1Mirrors[STD_VIDEO_AV1_NUM_REF_FRAMES];
    struct garnet_vt_import_device imports;
    struct garnet_vt_ring ring;
    struct garnet_vt_surface_image pendingStep;
    struct garnet_vt_ring_slot *activeFlushSlot;
    bool stepFlushed;
    struct pending_decode_frame pendingFrames[GARNET_VT_INFLIGHT_SLOTS];
    CVPixelBufferRef quarantinedPixels[GARNET_VT_INFLIGHT_SLOTS];
    uint8_t *vp9Sample;
    size_t vp9SampleCapacity;
    FourCharCode codec;
    VkFormat pixelFormat;
    VTVideoDecoderSession output;
    CMVideoFormatDescriptionRef format;
    CFDictionaryRef aperture;
    CVPixelBufferPoolRef pixels;
    struct garnet_vt_pixel_alloc_state pixelAlloc;
    dispatch_queue_t retireQueue;
    pthread_mutex_t frameLock;
    pthread_cond_t ringCond;
    pthread_t emitThread;
    atomic_uint refs;
    uint32_t pendingAsyncTasks;
    uint64_t defaultFrameBudgetNs;
    bool initializedFrameLock, initializedRingCond, importLock;
    bool poisoned, invalidated, finalized, emitActive, initializedDpb;
    bool av1FilmGrainHwSupported;
    VkExtent2D coded;
    VkExtent2D maxCodedExtent;
    VkExtent2D pixelPoolExtent;
    uint32_t offsets[4096];
};

static pthread_once_t vt_session_spi_once = PTHREAD_ONCE_INIT;
static VTVideoDecoderSessionFunction_SetPixelBufferAttributes vt_set_pixel_attributes;
static VTVideoDecoderSessionFunction_GetPixelBufferPool vt_get_pixel_pool;

static void resolve_vt_session_spi(void) {
    vt_set_pixel_attributes = (VTVideoDecoderSessionFunction_SetPixelBufferAttributes)
        dlsym(RTLD_DEFAULT, "VTDecoderSessionSetPixelBufferAttributes");
    vt_get_pixel_pool = (VTVideoDecoderSessionFunction_GetPixelBufferPool)
        dlsym(RTLD_DEFAULT, "VTDecoderSessionGetPixelBufferPool");
}

struct decode_retire_ctx {
    struct decoder *state;
    struct decode_emit_item *emit;
};

static struct decoder **decoder_storage(VTVideoDecoderRef object) {
    return CMBaseObjectGetDerivedStorage((CMBaseObjectRef)object);
}

static bool decoder_extent_valid(VkExtent2D extent) {
    if (!extent.width || !extent.height) return false;
    const uint32_t longEdge = extent.width >= extent.height ? extent.width : extent.height;
    const uint32_t shortEdge = extent.width >= extent.height ? extent.height : extent.width;
    return longEdge <= 8192u && shortEdge <= 4352u;
}

static void clear_decoder_dpb_slot(struct decoder *state, int32_t slot, uint16_t mask) {
    if (state->codec == kCMVideoCodecType_H264) {
        if (slot >= 0) garnet_vt_h264_dpb_clear_slot(&state->references, slot);
    } else if (state->codec == kCMVideoCodecType_HEVC) {
        if (slot >= 0) garnet_vt_h265_dpb_clear_slot(&state->hevc, slot);
    } else if (state->codec == kCMVideoCodecType_AV1) {
        if (mask) garnet_vt_av1_dpb_clear_mask(&state->av1, mask);
        else if (slot >= 0) garnet_vt_av1_dpb_clear_slot(&state->av1, slot);
    } else if (state->codec == kCMVideoCodecType_VP9) {
        if (mask) garnet_vt_vp9_dpb_clear_mask(&state->vp9, mask);
        else if (slot >= 0) garnet_vt_vp9_dpb_clear_slot(&state->vp9, slot);
    }
}

static void quarantine_slot_pixel(struct decoder *state, uint32_t slotIdx, CVPixelBufferRef buffer) {
    if (!buffer || slotIdx >= GARNET_VT_INFLIGHT_SLOTS) return;
    if (state->quarantinedPixels[slotIdx] && state->quarantinedPixels[slotIdx] != buffer)
        CVPixelBufferRelease(state->quarantinedPixels[slotIdx]);
    state->quarantinedPixels[slotIdx] = buffer;
}

static void decoder_slot_complete(void *ctxPtr, struct garnet_vt_ring_slot *slot, VkResult retired) {
    struct decode_retire_ctx *ctx = ctxPtr;
    struct decoder *state = ctx->state;
    struct pending_decode_frame *pf = &state->pendingFrames[slot->index];

    if (retired != VK_SUCCESS) {
        state->poisoned = true;
        clear_decoder_dpb_slot(state, slot->targetDpbSlot, slot->targetDpbMask);
        if (pf->active) {
            quarantine_slot_pixel(state, slot->index, pf->buffer);
            if (ctx->emit) {
                *ctx->emit = (struct decode_emit_item){
                    .valid = true,
                    .frame = pf->frame,
                    .buffer = NULL,
                    .status = kVTVideoDecoderMalfunctionErr,
                    .flags = 0,
                    .drop = false,
                    .releaseBuffer = false,
                };
            }
            *pf = (struct pending_decode_frame){0};
        }
        return;
    }

    if (state->ring.telemetry.lastDecodeNs > state->ring.telemetry.frameBudgetNs) {
        VT_LOG("GARNET_VT slow frame: %llu ns > budget %llu ns (slow=%llu/%llu)\n",
               (unsigned long long)state->ring.telemetry.lastDecodeNs,
               (unsigned long long)state->ring.telemetry.frameBudgetNs,
               (unsigned long long)state->ring.telemetry.slowFrames,
               (unsigned long long)state->ring.telemetry.totalFrames);
    }

    if (pf->active) {
        if (ctx->emit) {
            *ctx->emit = (struct decode_emit_item){
                .valid = true,
                .frame = pf->frame,
                .buffer = pf->buffer,
                .status = noErr,
                .flags = pf->drop ? kVTDecodeInfo_FrameDropped : 0,
                .drop = pf->drop,
                .releaseBuffer = pf->buffer != NULL,
            };
        } else if (pf->buffer) {
            CVPixelBufferRelease(pf->buffer);
        }
        *pf = (struct pending_decode_frame){0};
    }
}

static void destroy_decoder_now(void *session) {
    struct decoder *state = session;
    if (!state) return;
    const struct garnet_video_device *device = &state->owner.handles;
    for (uint32_t i = 0; i < GARNET_VT_INFLIGHT_SLOTS; ++i) {
        if (state->pendingFrames[i].active && state->pendingFrames[i].buffer)
            CVPixelBufferRelease(state->pendingFrames[i].buffer);
        state->pendingFrames[i] = (struct pending_decode_frame){0};
        if (state->quarantinedPixels[i]) {
            CVPixelBufferRelease(state->quarantinedPixels[i]);
            state->quarantinedPixels[i] = NULL;
        }
    }
    garnet_vt_ring_destroy(device, &state->ring);
    for (unsigned s = 0; s < STD_VIDEO_AV1_NUM_REF_FRAMES + 1; ++s)
        garnet_vt_destroy_optimal_image(device, &state->slotImages[s]);
    for (unsigned m = 0; m < STD_VIDEO_AV1_NUM_REF_FRAMES; ++m)
        garnet_vt_destroy_optimal_image(device, &state->av1Mirrors[m]);
    garnet_vt_destroy_output_pool(device, &state->outputPool);
    garnet_vt_destroy_dpb(device, &state->dpb);
    garnet_vt_destroy_session(device, &state->video);
    free(state->vp9Sample);
    if (state->importLock) {
        garnet_vt_import_cache_destroy(&state->imports);
        pthread_mutex_destroy(&state->imports.lock);
    }
    garnet_vt_release_device(&state->owner);
    if (state->pixels) CVPixelBufferPoolRelease(state->pixels);
    if (state->format) CFRelease(state->format);
    if (state->aperture) CFRelease(state->aperture);
    if (state->retireQueue) dispatch_release(state->retireQueue);
    if (state->initializedRingCond) pthread_cond_destroy(&state->ringCond);
    if (state->initializedFrameLock) pthread_mutex_destroy(&state->frameLock);
    free(state);
}

static bool decoder_poll_wedged(void *session) {
    struct decoder *state = session;
    if (state->pendingStep.frame.timeline &&
        garnet_vt_retire_surface_image(&state->imports, &state->pendingStep, 0) != VK_SUCCESS)
        return false;
    struct decode_retire_ctx ctx = { .state = state, .emit = NULL };
    return garnet_vt_ring_try_retire_all(&state->ring, &state->imports, decoder_slot_complete, &ctx);
}

static void close_decoder_or_offload(struct decoder *state) {
    if (!state) return;
    if (decoder_poll_wedged(state)) {
        destroy_decoder_now(state);
        return;
    }
    /* Offload wedged/timed-out Vulkan session to async retirement queue so Invalidate/Finalize never deadlock. */
    (void)garnet_vt_retire_queue_enqueue(garnet_vt_global_retire_queue(), state,
                                         decoder_poll_wedged, destroy_decoder_now);
}

static void decoder_retain(struct decoder *state) {
    atomic_fetch_add_explicit(&state->refs, 1u, memory_order_relaxed);
}

static void decoder_release(struct decoder *state) {
    if (!state) return;
    if (atomic_fetch_sub_explicit(&state->refs, 1u, memory_order_acq_rel) == 1u)
        close_decoder_or_offload(state);
}

static bool claim_pending_frame_for_fail_locked(struct decoder *state, struct decode_emit_item *out) {
    *out = (struct decode_emit_item){0};
    for (uint32_t step = 0; step < state->ring.inFlight; ++step) {
        const uint32_t idx = (state->ring.head + step) % GARNET_VT_INFLIGHT_SLOTS;
        struct pending_decode_frame *pf = &state->pendingFrames[idx];
        if (pf->active) {
            clear_decoder_dpb_slot(state, state->ring.slots[idx].targetDpbSlot,
                                   state->ring.slots[idx].targetDpbMask);
            quarantine_slot_pixel(state, idx, pf->buffer);
            *out = (struct decode_emit_item){
                .valid = true,
                .frame = pf->frame,
                .buffer = NULL,
                .status = kVTVideoDecoderMalfunctionErr,
                .flags = 0,
                .drop = false,
                .releaseBuffer = false,
            };
            *pf = (struct pending_decode_frame){0};
            return true;
        }
    }
    for (uint32_t idx = 0; idx < GARNET_VT_INFLIGHT_SLOTS; ++idx) {
        struct pending_decode_frame *pf = &state->pendingFrames[idx];
        if (pf->active) {
            quarantine_slot_pixel(state, idx, pf->buffer);
            *out = (struct decode_emit_item){
                .valid = true,
                .frame = pf->frame,
                .buffer = NULL,
                .status = kVTVideoDecoderMalfunctionErr,
                .flags = 0,
                .drop = false,
                .releaseBuffer = false,
            };
            *pf = (struct pending_decode_frame){0};
            return true;
        }
    }
    return false;
}

static void emit_decode_item_locked(struct decoder *state, const struct decode_emit_item *item,
                                    bool decrementAsyncTask) {
    const struct garnet_vt_emit_decision dec = garnet_vt_decide_decode_emit(
        item->valid, state->output != NULL, state->finalized, state->invalidated,
        (int32_t)item->status, item->drop, item->buffer != NULL);
    const VTVideoDecoderSession output = state->output;
    const bool prevEmitActive = state->emitActive;
    const pthread_t prevEmitThread = state->emitThread;
    if (dec.shouldEmit) {
        state->emitActive = true;
        state->emitThread = pthread_self();
    }
    if (!dec.shouldEmit && !(item->buffer && item->releaseBuffer)) {
        if (decrementAsyncTask && state->pendingAsyncTasks > 0) --state->pendingAsyncTasks;
        pthread_cond_broadcast(&state->ringCond);
        return;
    }
    pthread_cond_broadcast(&state->ringCond);
    pthread_mutex_unlock(&state->frameLock);

    if (dec.shouldEmit) {
        const VTDecodeInfoFlags emitFlags = item->flags | (dec.drop ? kVTDecodeInfo_FrameDropped : 0);
        (void)VTDecoderSessionEmitDecodedFrame(output, item->frame, (OSStatus)dec.status, emitFlags,
                                               dec.emitBuffer ? item->buffer : NULL);
    }
    if (item->buffer && item->releaseBuffer) CVPixelBufferRelease(item->buffer);

    pthread_mutex_lock(&state->frameLock);
    if (dec.shouldEmit) {
        state->emitActive = prevEmitActive;
        state->emitThread = prevEmitThread;
    }
    if (decrementAsyncTask && state->pendingAsyncTasks > 0) --state->pendingAsyncTasks;
    pthread_cond_broadcast(&state->ringCond);
}

static void retire_one_async(void *arg) {
    struct decoder *state = arg;
    pthread_mutex_lock(&state->frameLock);
    if (state->ring.inFlight == 0) {
        struct decode_emit_item stranded = {0};
        (void)claim_pending_frame_for_fail_locked(state, &stranded);
        emit_decode_item_locked(state, &stranded, true);
        pthread_mutex_unlock(&state->frameLock);
        decoder_release(state);
        return;
    }

    struct garnet_vt_ring_slot *head = &state->ring.slots[state->ring.head];
    const uint32_t headIdx = state->ring.head;
    const bool alreadyWedged = head->state == GARNET_VT_SLOT_WEDGED;
    const bool transferPending = head->transferPending;
    const VkSemaphore timeline = head->picture.frame.timeline;
    const uint64_t waitVal = head->picture.frame.value;
    const uint64_t transferSignal = head->signalValue;
    const VkCommandBuffer transferCmd = head->picture.frame.transfers.commands;
    const struct garnet_video_device submitDev = state->owner.handles;
    const VkDevice vkDev = submitDev.device;
    PFN_vkWaitSemaphores waitFn = (PFN_vkWaitSemaphores)
        submitDev.getDeviceProcAddr(vkDev, "vkWaitSemaphores");
    const bool fastFail = state->poisoned || state->invalidated;
    pthread_mutex_unlock(&state->frameLock);

    VkResult waitRes = VK_SUCCESS;
    VkResult transferSubmitRes = VK_SUCCESS;
    bool transferSubmittedOffLock = false;
    bool transferSkipped = false;
    if (!alreadyWedged && timeline && waitFn) {
        const VkSemaphoreWaitInfo waitInfo = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = 1,
            .pSemaphores = &timeline,
            .pValues = &waitVal,
        };
        waitRes = waitFn(vkDev, &waitInfo, fastFail ? 0ull : GARNET_VT_DEFAULT_TIMEOUT_NS);
        if (transferPending) {
            if (waitRes != VK_SUCCESS) {
                transferSkipped = true;
            } else {
                pthread_mutex_lock(&state->frameLock);
                const bool skipNow = state->poisoned || state->invalidated || state->finalized;
                pthread_mutex_unlock(&state->frameLock);
                if (skipNow) {
                    transferSkipped = true;
                } else {
                    transferSubmitRes = garnet_vt_submit_transfer_cmd(
                        &submitDev, transferCmd, timeline, waitVal, transferSignal);
                    transferSubmittedOffLock = true;
                    if (transferSubmitRes == VK_SUCCESS) {
                        const VkSemaphoreWaitInfo xferWait = {
                            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
                            .semaphoreCount = 1,
                            .pSemaphores = &timeline,
                            .pValues = &transferSignal,
                        };
                        waitRes = waitFn(vkDev, &xferWait, GARNET_VT_DEFAULT_TIMEOUT_NS);
                    } else {
                        waitRes = transferSubmitRes;
                    }
                }
            }
        }
    }

    pthread_mutex_lock(&state->frameLock);
    if (!alreadyWedged && state->ring.inFlight > 0 && state->ring.head == headIdx) {
        struct garnet_vt_ring_slot *curHead = &state->ring.slots[headIdx];
        if (curHead->transferPending) {
            if (transferSubmittedOffLock) {
                garnet_vt_ring_commit_deferred_transfer(&state->ring, curHead, transferSubmitRes);
                if (transferSubmitRes != VK_SUCCESS) state->poisoned = true;
            } else if (transferSkipped) {
                garnet_vt_ring_cancel_deferred_transfer(curHead);
            }
        }
    }

    struct decode_emit_item item = {0};
    struct decode_retire_ctx ctx = { .state = state, .emit = &item };
    const bool headNowWedged = state->ring.inFlight > 0 &&
                               state->ring.slots[state->ring.head].state == GARNET_VT_SLOT_WEDGED;
    if (!alreadyWedged && !headNowWedged && state->ring.inFlight > 0) {
        const int32_t savedDpbSlot = state->ring.slots[state->ring.head].targetDpbSlot;
        const uint16_t savedDpbMask = state->ring.slots[state->ring.head].targetDpbMask;
        const uint64_t retireTimeout =
            (waitRes == VK_SUCCESS && transferSubmitRes == VK_SUCCESS) ? GARNET_VT_DEFAULT_TIMEOUT_NS : 1ull;
        (void)garnet_vt_ring_retire_oldest(&state->ring, &state->imports, retireTimeout,
                                           decoder_slot_complete, &ctx);
        if ((transferSubmitRes != VK_SUCCESS || transferSkipped) && item.valid) {
            if (transferSubmitRes != VK_SUCCESS)
                clear_decoder_dpb_slot(state, savedDpbSlot, savedDpbMask);
            if (transferSubmitRes != VK_SUCCESS || state->poisoned) {
                item.status = kVTVideoDecoderMalfunctionErr;
                item.flags = 0;
                item.drop = false;
            } else {
                item.drop = true;
                item.flags |= kVTDecodeInfo_FrameDropped;
            }
        }
    }
    if (!item.valid && (state->poisoned || state->invalidated)) {
        /* Head slot is wedged: fail-emit the next queued frame in FIFO order so VideoToolbox never stalls. */
        (void)claim_pending_frame_for_fail_locked(state, &item);
    }

    emit_decode_item_locked(state, &item, true);
    pthread_mutex_unlock(&state->frameLock);
    decoder_release(state);
}

static bool wait_ring_slot_available_locked(struct decoder *state, bool requireEmpty) {
    const bool onEmitThread = state->emitActive && pthread_equal(state->emitThread, pthread_self());
    while (!state->poisoned && !state->invalidated) {
        const bool ready = requireEmpty
            ? (state->ring.inFlight == 0 && (onEmitThread || state->pendingAsyncTasks == 0))
            : (state->ring.inFlight < GARNET_VT_INFLIGHT_SLOTS);
        if (ready) return true;
        if (state->pendingAsyncTasks == 0 && state->ring.inFlight > 0) {
            struct decode_retire_ctx ctx = { .state = state, .emit = NULL };
            const VkResult dr = garnet_vt_ring_drain(&state->ring, &state->imports,
                                                     GARNET_VT_DEFAULT_TIMEOUT_NS,
                                                     decoder_slot_complete, &ctx);
            if (dr != VK_SUCCESS) {
                state->poisoned = true;
                return false;
            }
            continue;
        }
        pthread_cond_wait(&state->ringCond, &state->frameLock);
    }
    return false;
}

static OSType decoder_cv_pixel_format(VkFormat pixelFormat, bool fullRange) {
    return pixelFormat == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM
        ? (fullRange ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)
        : (fullRange ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
}

static CFDictionaryRef make_pixel_buffer_attributes(VkExtent2D extent, OSType pixelFormat,
                                                    bool metalCompat, bool openGLCompat) {
    const int32_t width = (int32_t)extent.width, height = (int32_t)extent.height;
    const int32_t pixel = (int32_t)pixelFormat, align = 256;
    CFNumberRef wNum = CFNumberCreate(NULL, kCFNumberSInt32Type, &width);
    CFNumberRef hNum = CFNumberCreate(NULL, kCFNumberSInt32Type, &height);
    CFNumberRef pNum = CFNumberCreate(NULL, kCFNumberSInt32Type, &pixel);
    CFNumberRef aNum = CFNumberCreate(NULL, kCFNumberSInt32Type, &align);
    CFDictionaryRef ioProps = CFDictionaryCreate(NULL, NULL, NULL, 0,
                                                 &kCFTypeDictionaryKeyCallBacks,
                                                 &kCFTypeDictionaryValueCallBacks);
    CFDictionaryRef attributes = NULL;
    if (wNum && hNum && pNum && aNum && ioProps) {
        const void *keys[7];
        const void *values[7];
        CFIndex count = 0;
        keys[count] = kCVPixelBufferWidthKey;                values[count++] = wNum;
        keys[count] = kCVPixelBufferHeightKey;               values[count++] = hNum;
        keys[count] = kCVPixelBufferPixelFormatTypeKey;      values[count++] = pNum;
        keys[count] = kCVPixelBufferBytesPerRowAlignmentKey; values[count++] = aNum;
        keys[count] = kCVPixelBufferIOSurfacePropertiesKey;  values[count++] = ioProps;
        if (metalCompat) {
            keys[count] = kCVPixelBufferMetalCompatibilityKey;
            values[count++] = kCFBooleanTrue;
        }
        if (openGLCompat) {
            keys[count] = kCVPixelBufferOpenGLCompatibilityKey;
            values[count++] = kCFBooleanTrue;
        }
        attributes = CFDictionaryCreate(NULL, keys, values, count,
                                        &kCFTypeDictionaryKeyCallBacks,
                                        &kCFTypeDictionaryValueCallBacks);
    }
    if (ioProps) CFRelease(ioProps);
    if (aNum) CFRelease(aNum);
    if (pNum) CFRelease(pNum);
    if (hNum) CFRelease(hNum);
    if (wNum) CFRelease(wNum);
    return attributes;
}

static CVReturn make_pixel_pool(VkExtent2D extent, OSType pixelFormat, CVPixelBufferPoolRef *pool) {
    const struct { bool metal; bool opengl; } attempts[] = {
        { true, true },
        { true, false },
        { false, false },
    };
    CVReturn status = kCVReturnAllocationFailed;
    for (size_t i = 0; i < sizeof(attempts) / sizeof(attempts[0]); ++i) {
        CFDictionaryRef attributes = make_pixel_buffer_attributes(
            extent, pixelFormat, attempts[i].metal, attempts[i].opengl);
        if (!attributes) return kCVReturnAllocationFailed;
        status = CVPixelBufferPoolCreate(NULL, NULL, attributes, pool);
        CFRelease(attributes);
        if (status == kCVReturnSuccess) return status;
    }
    return status;
}

static void configure_session_pixel_attributes(struct decoder *state, VkExtent2D extent) {
    if (!state || !state->output || !vt_set_pixel_attributes || !decoder_extent_valid(extent)) return;
    const OSType pixelFormat = decoder_cv_pixel_format(state->pixelFormat, state->video.fullRange);
    const struct { bool metal; bool opengl; } attempts[] = {
        { true, true },
        { true, false },
        { false, false },
    };
    OSStatus st = noErr;
    for (size_t i = 0; i < sizeof(attempts) / sizeof(attempts[0]); ++i) {
        CFDictionaryRef attributes = make_pixel_buffer_attributes(
            extent, pixelFormat, attempts[i].metal, attempts[i].opengl);
        if (!attributes) return;
        st = vt_set_pixel_attributes(state->output, attributes);
        CFRelease(attributes);
        if (st == noErr) return;
    }
    VT_LOG("GARNET_VT set pixel attributes status=%d\n", (int)st);
}

static CFDictionaryRef make_clean_aperture(VkExtent2D extent, int32_t left, int32_t right, int32_t top, int32_t bottom) {
    const int32_t values[] = { (int32_t)extent.width - 2 * (left + right), (int32_t)extent.height - 2 * (top + bottom),
        left - right, top - bottom };
    const void *keys[] = { kCVImageBufferCleanApertureWidthKey, kCVImageBufferCleanApertureHeightKey,
        kCVImageBufferCleanApertureHorizontalOffsetKey, kCVImageBufferCleanApertureVerticalOffsetKey };
    CFMutableDictionaryRef aperture = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!aperture) return NULL;
    for (size_t index = 0; index < sizeof(values) / sizeof(values[0]); ++index) {
        CFNumberRef value = CFNumberCreate(NULL, kCFNumberSInt32Type, &values[index]);
        if (!value) {
            CFRelease(aperture);
            return NULL;
        }
        CFDictionarySetValue(aperture, keys[index], value);
        CFRelease(value);
    }
    return aperture;
}

static uint64_t sample_frame_budget_ns(const struct decoder *state, CMSampleBufferRef sample) {
    if (sample) {
        const CMTime dur = CMSampleBufferGetDuration(sample);
        if (CMTIME_IS_NUMERIC(dur) && dur.value > 0 && dur.timescale > 0)
            return garnet_vt_frame_budget_ns(dur.value, dur.timescale);
    }
    return state->defaultFrameBudgetNs ? state->defaultFrameBudgetNs : GARNET_VT_DEFAULT_FRAME_DUR_NS;
}

static OSStatus start_decoder(VTVideoDecoderRef object, VTVideoDecoderSession output, CMVideoFormatDescriptionRef format) {
    VT_LOG("GARNET_VT start: enter\n");
    struct decoder **storage = decoder_storage(object);
    if (*storage || !output || !format) return kVTParameterErr;
    if (!garnet_vt_video_allowed_refresh()) return kVTVideoDecoderNotAvailableNowErr;
    struct decoder *state = calloc(1, sizeof(*state));
    if (!state) return kVTAllocationFailedErr;
    atomic_init(&state->refs, 1u);
    state->defaultFrameBudgetNs = GARNET_VT_DEFAULT_FRAME_DUR_NS;

    VkResult result = garnet_vt_acquire_device(&state->owner, NULL, NULL, VK_QUEUE_VIDEO_DECODE_BIT_KHR, true);
    VT_LOG("GARNET_VT start: acquire=%d\n", (int)result);
    OSStatus status = kVTVideoDecoderNotAvailableNowErr;
    if (result != VK_SUCCESS) goto failed;
    const struct garnet_video_device *device = &state->owner.handles;
    status = kVTVideoDecoderUnsupportedDataFormatErr;
    state->codec = CMFormatDescriptionGetMediaSubType(format);
    VkExtent2D extent;
    VkFormat pixel = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    uint32_t layers;
    bool fullRange;
    VkExtent2D initialVisible = {0};
    if (state->codec == kCMVideoCodecType_H264) {
        result = garnet_vt_create_h264_decode_session(device, format, &state->h264, &state->video);
        VT_LOG("GARNET_VT start: h264 session=%d\n", (int)result);
        if (result != VK_SUCCESS) goto failed;
        const uint32_t spsCount = state->h264.spsCount ? state->h264.spsCount : 1u;
        StdVideoH264ProfileIdc profileIdc = state->h264.spsList[0].profile_idc;
        extent = (VkExtent2D){0, 0};
        layers = 2u;
        const CMVideoDimensions dimensions = CMVideoFormatDescriptionGetDimensions(format);
        const StdVideoH264SequenceParameterSet *matchedSps = NULL;
        for (uint32_t i = 0; i < spsCount; ++i) {
            const StdVideoH264SequenceParameterSet *cur = &state->h264.spsList[i];
            if (cur->profile_idc > profileIdc) profileIdc = cur->profile_idc;
            const uint32_t cw = (cur->pic_width_in_mbs_minus1 + 1u) * 16u;
            const uint32_t ch = (cur->pic_height_in_map_units_minus1 + 1u) * 16u;
            if (cw > extent.width) extent.width = cw;
            if (ch > extent.height) extent.height = ch;
            const uint32_t dpbSlots = cur->max_num_ref_frames + 1u;
            if (dpbSlots > layers) layers = dpbSlots;
            const uint32_t vw = cw - 2u * (cur->frame_crop_left_offset + cur->frame_crop_right_offset);
            const uint32_t vh = ch - 2u * (cur->frame_crop_top_offset + cur->frame_crop_bottom_offset);
            if (!matchedSps && dimensions.width >= (int32_t)vw && dimensions.width <= (int32_t)cw &&
                dimensions.height >= (int32_t)vh && dimensions.height <= (int32_t)ch)
                matchedSps = cur;
        }
        if (layers > 17u) layers = 17u;
        if (!matchedSps) goto failed;
        result = garnet_vt_init_profile(&state->profile, 'avc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                       VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8, profileIdc, false);
        if (result != VK_SUCCESS) goto failed;
        const VkExtent2D matchedCoded = {
            (matchedSps->pic_width_in_mbs_minus1 + 1u) * 16u,
            (matchedSps->pic_height_in_map_units_minus1 + 1u) * 16u,
        };
        const uint32_t visibleWidth = matchedCoded.width - 2u * (matchedSps->frame_crop_left_offset + matchedSps->frame_crop_right_offset);
        const uint32_t visibleHeight = matchedCoded.height - 2u * (matchedSps->frame_crop_top_offset + matchedSps->frame_crop_bottom_offset);
        if (visibleWidth != matchedCoded.width || visibleHeight != matchedCoded.height) {
            state->aperture = make_clean_aperture(matchedCoded, matchedSps->frame_crop_left_offset, matchedSps->frame_crop_right_offset,
                                                  matchedSps->frame_crop_top_offset, matchedSps->frame_crop_bottom_offset);
            if (!state->aperture) {
                status = kVTAllocationFailedErr;
                goto failed;
            }
        } else if (matchedCoded.width != extent.width || matchedCoded.height != extent.height) {
            initialVisible = matchedCoded;
        }
        fullRange = state->h264.vui.flags.video_full_range_flag;
        if (state->h264.vui.flags.timing_info_present_flag &&
            state->h264.vui.num_units_in_tick && state->h264.vui.time_scale &&
            state->h264.vui.time_scale <= (uint32_t)INT32_MAX) {
            /* H.264 VUI time_scale runs at field rate (2 ticks per frame). */
            state->defaultFrameBudgetNs = garnet_vt_frame_budget_ns(
                (int64_t)state->h264.vui.num_units_in_tick * 2ll, (int32_t)state->h264.vui.time_scale);
        }
    } else if (state->codec == kCMVideoCodecType_HEVC) {
        result = garnet_vt_create_h265_decode_session(device, format, &state->h265, &state->video);
        if (result != VK_SUCCESS) goto failed;
        const uint32_t spsCount = state->h265.spsCount ? state->h265.spsCount : 1u;
        extent = (VkExtent2D){0, 0};
        layers = 2u;
        const CMVideoDimensions dimensions = CMVideoFormatDescriptionGetDimensions(format);
        const StdVideoH265SequenceParameterSet *matchedSps = NULL;
        for (uint32_t i = 0; i < spsCount; ++i) {
            const StdVideoH265SequenceParameterSet *cur = &state->h265.spsList[i];
            const uint32_t cw = cur->pic_width_in_luma_samples;
            const uint32_t ch = cur->pic_height_in_luma_samples;
            if (cw > extent.width) extent.width = cw;
            if (ch > extent.height) extent.height = ch;
            const uint32_t dpbSlots = 1u + state->h265.spsBufferings[i].max_dec_pic_buffering_minus1[cur->sps_max_sub_layers_minus1];
            if (dpbSlots > layers) layers = dpbSlots;
            const uint32_t vw = cw - 2u * (cur->conf_win_left_offset + cur->conf_win_right_offset);
            const uint32_t vh = ch - 2u * (cur->conf_win_top_offset + cur->conf_win_bottom_offset);
            if (!matchedSps && dimensions.width >= (int32_t)vw && dimensions.width <= (int32_t)cw &&
                dimensions.height >= (int32_t)vh && dimensions.height <= (int32_t)ch)
                matchedSps = cur;
        }
        if (layers > 17u) layers = 17u;
        if (!matchedSps) goto failed;
        result = garnet_vt_init_profile(&state->profile, 'hvc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR, VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR,
                                       state->video.bitDepth, STD_VIDEO_H264_PROFILE_IDC_INVALID, false);
        if (result != VK_SUCCESS) goto failed;
        const VkExtent2D matchedCoded = { matchedSps->pic_width_in_luma_samples, matchedSps->pic_height_in_luma_samples };
        const uint32_t visibleWidth = matchedCoded.width - 2u * (matchedSps->conf_win_left_offset + matchedSps->conf_win_right_offset);
        const uint32_t visibleHeight = matchedCoded.height - 2u * (matchedSps->conf_win_top_offset + matchedSps->conf_win_bottom_offset);
        if (visibleWidth != matchedCoded.width || visibleHeight != matchedCoded.height) {
            state->aperture = make_clean_aperture(matchedCoded, matchedSps->conf_win_left_offset, matchedSps->conf_win_right_offset,
                                                  matchedSps->conf_win_top_offset, matchedSps->conf_win_bottom_offset);
            if (!state->aperture) {
                status = kVTAllocationFailedErr;
                goto failed;
            }
        } else if (matchedCoded.width != extent.width || matchedCoded.height != extent.height) {
            initialVisible = matchedCoded;
        }
        if (state->video.bitDepth == 10) pixel = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
        fullRange = state->video.fullRange;
        if (state->h265.vuiNumUnitsInTick && state->h265.vuiTimeScale &&
            state->h265.vuiTimeScale <= (uint32_t)INT32_MAX) {
            state->defaultFrameBudgetNs = garnet_vt_frame_budget_ns(
                (int64_t)state->h265.vuiNumUnitsInTick, (int32_t)state->h265.vuiTimeScale);
        }
    } else if (state->codec == kCMVideoCodecType_AV1) {
        result = garnet_vt_create_av1_decode_session(device, format, &state->av1Parameters, &state->video);
        if (result != VK_SUCCESS) goto failed;
        const StdVideoAV1SequenceHeader *sequence = &state->av1Parameters.sequence;
        extent = (VkExtent2D){sequence->max_frame_width_minus_1 + 1u, sequence->max_frame_height_minus_1 + 1u};
        const CMVideoDimensions dimensions = CMVideoFormatDescriptionGetDimensions(format);
        if (dimensions.width <= 0 || dimensions.height <= 0 ||
            dimensions.width > (int32_t)extent.width || dimensions.height > (int32_t)extent.height) goto failed;
        initialVisible = (VkExtent2D){ (uint32_t)dimensions.width, (uint32_t)dimensions.height };
        result = garnet_vt_init_profile(&state->profile, 'av01', VK_QUEUE_VIDEO_DECODE_BIT_KHR, VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR,
                                       state->video.bitDepth, STD_VIDEO_H264_PROFILE_IDC_INVALID, false);
        if (result != VK_SUCCESS) goto failed;
        state->profile.codec.decodeAV1.filmGrainSupport = sequence->flags.film_grain_params_present;
        if (state->video.pictureFormat != VK_FORMAT_UNDEFINED)
            pixel = state->video.pictureFormat;
        else if (state->video.bitDepth == 10)
            pixel = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
        layers = STD_VIDEO_AV1_NUM_REF_FRAMES + 1;
        fullRange = state->video.fullRange;
    } else if (state->codec == kCMVideoCodecType_VP9) {
        result = garnet_vt_vp9_format(format, &state->profile, &extent, &fullRange);
        if (result != VK_SUCCESS) goto failed;
        if (state->profile.info.lumaBitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR)
            pixel = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
        layers = STD_VIDEO_VP9_NUM_REF_FRAMES + 1;
        const VkVideoSessionCreateInfoKHR session = { .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR,
            .queueFamilyIndex = device->videoFamily, .pVideoProfile = &state->profile.info, .maxCodedExtent = extent,
            .pictureFormat = pixel, .referencePictureFormat = pixel, .maxDpbSlots = layers,
            .maxActiveReferencePictures = VK_MAX_VIDEO_VP9_REFERENCES_PER_FRAME_KHR };
        result = garnet_vt_create_session(device, &session, NULL, &state->video);
        if (result != VK_SUCCESS) goto failed;
        state->video.bitDepth = pixel == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM ? 8 : 10;
        state->video.fullRange = fullRange;
    } else {
        goto failed;
    }
    state->coded = extent;
    state->pixelFormat = pixel;
    state->video.fullRange = fullRange;
    {
        VkVideoCapabilitiesKHR caps = {0};
        if (garnet_vt_query_video_capabilities(device, &state->profile.info, &caps) == VK_SUCCESS)
            state->maxCodedExtent = caps.maxCodedExtent;
        if (state->codec == kCMVideoCodecType_AV1) {
            struct garnet_vt_profile fgProfile = state->profile;
            fgProfile.codec.decodeAV1.filmGrainSupport = VK_TRUE;
            fgProfile.info.pNext = &fgProfile.codec.decodeAV1;
            VkVideoCapabilitiesKHR fgCaps = {0};
            state->av1FilmGrainHwSupported =
                (garnet_vt_query_video_capabilities(device, &fgProfile.info, &fgCaps) == VK_SUCCESS);
        }
    }
    VkExtent2D visible = initialVisible.width && initialVisible.height ? initialVisible : extent;
    if (state->aperture) {
        int32_t width = 0, height = 0;
        const CFNumberRef widthValue = CFDictionaryGetValue(state->aperture, kCVImageBufferCleanApertureWidthKey);
        const CFNumberRef heightValue = CFDictionaryGetValue(state->aperture, kCVImageBufferCleanApertureHeightKey);
        if (!widthValue || !heightValue || !CFNumberGetValue(widthValue, kCFNumberSInt32Type, &width) ||
            !CFNumberGetValue(heightValue, kCFNumberSInt32Type, &height) || width <= 0 || height <= 0) goto failed;
        visible = (VkExtent2D){ (uint32_t)width, (uint32_t)height };
    }

    PFN_vkGetPhysicalDeviceProperties2 query = (PFN_vkGetPhysicalDeviceProperties2)
        device->getInstanceProcAddr(device->instance, "vkGetPhysicalDeviceProperties2");
    if (!query) goto failed;
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT };
    VkPhysicalDeviceProperties2 properties = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &host };
    query(device->physicalDevice, &properties);
    VT_LOG("GARNET_VT start: host alignment=%llu\n", (unsigned long long)host.minImportedHostPointerAlignment);
    if (!garnet_vt_import_size(1, host.minImportedHostPointerAlignment)) goto failed;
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
    status = kVTAllocationFailedErr;
    if (pthread_mutex_init(&state->frameLock, NULL)) goto failed;
    state->initializedFrameLock = true;
    if (pthread_cond_init(&state->ringCond, NULL)) goto failed;
    state->initializedRingCond = true;
    if (pthread_mutex_init(&state->imports.lock, NULL)) goto failed;
    state->importLock = true;
    if (!garnet_vt_import_async_init(&state->imports)) goto failed;
    state->retireQueue = dispatch_queue_create("org.garnet.vt.decoder.retire", DISPATCH_QUEUE_SERIAL);
    if (!state->retireQueue) goto failed;
    result = garnet_vt_ring_init(device, false, NULL, &state->ring);
    VT_LOG("GARNET_VT start: ring=%d\n", (int)result);
    if (result == VK_SUCCESS) {
        garnet_vt_telemetry_init(&state->ring.telemetry, state->defaultFrameBudgetNs);
        if (state->codec == kCMVideoCodecType_AV1) {
            for (unsigned s = 0; result == VK_SUCCESS && s < STD_VIDEO_AV1_NUM_REF_FRAMES + 1; ++s)
                result = garnet_vt_create_optimal_image(device, &state->profile.info, extent, pixel, true, &state->slotImages[s]);
        } else {
            result = garnet_vt_create_dpb(device, &state->profile.info, extent, pixel, layers, false, &state->dpb);
        }
    }
    VT_LOG("GARNET_VT start: dpb=%d extent=%ux%u pixel=%d layers=%u\n", (int)result, extent.width, extent.height, (int)pixel, layers);
    if (result != VK_SUCCESS || !decoder_extent_valid(visible)) goto failed;
    state->pixelPoolExtent = visible;
    state->format = (CMVideoFormatDescriptionRef)CFRetain(format);
    state->output = output;
    pthread_once(&vt_session_spi_once, resolve_vt_session_spi);
    configure_session_pixel_attributes(state, visible);

    *storage = state;
    VT_LOG("GARNET_VT start: ok (vulkan-video)\n");
    return noErr;

failed:
    VT_LOG("GARNET_VT start: failed status=%d result=%d\n", (int)status, (int)result);
    destroy_decoder_now(state);
    return status;
}

static void apply_color_code_points(CVPixelBufferRef buffer, const bool hasAttachment[3],
                                    int32_t primariesCode, int32_t transferCode, int32_t matrixCode) {
    if (!hasAttachment[0] && primariesCode > 0 && primariesCode != 2) {
        CFStringRef primaries = CVColorPrimariesGetStringForIntegerCodePoint(primariesCode);
        if (primaries) CVBufferSetAttachment(buffer, kCVImageBufferColorPrimariesKey, primaries, kCVAttachmentMode_ShouldPropagate);
    }
    if (!hasAttachment[1] && transferCode > 0 && transferCode != 2) {
        CFStringRef transfer = CVTransferFunctionGetStringForIntegerCodePoint(transferCode);
        if (transfer) CVBufferSetAttachment(buffer, kCVImageBufferTransferFunctionKey, transfer, kCVAttachmentMode_ShouldPropagate);
    }
    if (!hasAttachment[2] && matrixCode > 0 && matrixCode != 2) {
        CFStringRef matrix = CVYCbCrMatrixGetStringForIntegerCodePoint(matrixCode);
        if (matrix) CVBufferSetAttachment(buffer, kCVImageBufferYCbCrMatrixKey, matrix, kCVAttachmentMode_ShouldPropagate);
    }
}

static void apply_color_attachments(const struct decoder *state, CMFormatDescriptionRef format, CVPixelBufferRef buffer) {
    const struct { CFStringRef source; CFStringRef target; } attachments[] = {
        { kCMFormatDescriptionExtension_ColorPrimaries, kCVImageBufferColorPrimariesKey },
        { kCMFormatDescriptionExtension_TransferFunction, kCVImageBufferTransferFunctionKey },
        { kCMFormatDescriptionExtension_YCbCrMatrix, kCVImageBufferYCbCrMatrixKey },
        { kCMFormatDescriptionExtension_PixelAspectRatio, kCVImageBufferPixelAspectRatioKey },
        { kCMFormatDescriptionExtension_ChromaLocationTopField, kCVImageBufferChromaLocationTopFieldKey },
        { kCMFormatDescriptionExtension_ChromaLocationBottomField, kCVImageBufferChromaLocationBottomFieldKey },
        { kCMFormatDescriptionExtension_MasteringDisplayColorVolume, kCVImageBufferMasteringDisplayColorVolumeKey },
        { kCMFormatDescriptionExtension_ContentLightLevelInfo, kCVImageBufferContentLightLevelInfoKey },
        { kCMFormatDescriptionExtension_GammaLevel, kCVImageBufferGammaLevelKey },
        { kCMFormatDescriptionExtension_CleanAperture, kCVImageBufferCleanApertureKey },
    };
    const CMVideoDimensions fmtDims = CMVideoFormatDescriptionGetDimensions(format);
    const bool sameDims =
        fmtDims.width == (int32_t)state->pixelPoolExtent.width &&
        fmtDims.height == (int32_t)state->pixelPoolExtent.height;
    bool hasAttachment[3] = { false, false, false };
    for (size_t index = 0; index < sizeof(attachments) / sizeof(attachments[0]); ++index) {
        if (!sameDims && attachments[index].source == kCMFormatDescriptionExtension_CleanAperture) {
            CVBufferRemoveAttachment(buffer, attachments[index].target);
            continue;
        }
        CFTypeRef value = CMFormatDescriptionGetExtension(format, attachments[index].source);
        if (!value && attachments[index].source != attachments[index].target)
            value = CMFormatDescriptionGetExtension(format, attachments[index].target);
        if (value) {
            CVBufferSetAttachment(buffer, attachments[index].target, value, kCVAttachmentMode_ShouldPropagate);
            if (index < 3) hasAttachment[index] = true;
        } else {
            CVBufferRemoveAttachment(buffer, attachments[index].target);
        }
    }
    if (state->codec == kCMVideoCodecType_AV1 && state->av1Parameters.color.flags.color_description_present_flag) {
        const StdVideoAV1ColorConfig *color = &state->av1Parameters.color;
        apply_color_code_points(buffer, hasAttachment, (int32_t)color->color_primaries,
                                (int32_t)color->transfer_characteristics, (int32_t)color->matrix_coefficients);
    } else if (state->codec == kCMVideoCodecType_HEVC && state->h265.colorDescriptionPresent) {
        apply_color_code_points(buffer, hasAttachment, (int32_t)state->h265.colourPrimaries,
                                (int32_t)state->h265.transferCharacteristics, (int32_t)state->h265.matrixCoeffs);
    } else if (state->codec == kCMVideoCodecType_H264 && state->h264.vui.flags.color_description_present_flag) {
        apply_color_code_points(buffer, hasAttachment, (int32_t)state->h264.vui.colour_primaries,
                                (int32_t)state->h264.vui.transfer_characteristics,
                                (int32_t)state->h264.vui.matrix_coefficients);
    } else if (state->codec == kCMVideoCodecType_VP9 && state->vp9.initialized) {
        const StdVideoVP9ColorSpace cs = state->vp9.previous.color.color_space;
        if (cs == STD_VIDEO_VP9_COLOR_SPACE_BT_709)
            apply_color_code_points(buffer, hasAttachment, 1, 1, 1);
        else if (cs == STD_VIDEO_VP9_COLOR_SPACE_BT_2020)
            apply_color_code_points(buffer, hasAttachment, 9, 14, 9);
        else if (cs == STD_VIDEO_VP9_COLOR_SPACE_BT_601)
            apply_color_code_points(buffer, hasAttachment, 6, 6, 6);
    }
}

static VkResult flush_video_step(void *context) {
    struct decoder *state = context;
    if (!state || !state->activeFlushSlot) return VK_ERROR_INITIALIZATION_FAILED;
    state->stepFlushed = true;
    const VkResult res = garnet_vt_ring_flush_video_step(&state->owner.handles, &state->imports, &state->ring,
                                                         state->activeFlushSlot, &state->pendingStep,
                                                         GARNET_VT_DEFAULT_TIMEOUT_NS);
    if (res != VK_SUCCESS) state->poisoned = true;
    return res;
}

static void invalidate_h26x_dpb_on_presubmit_failure(struct decoder *state, CMSampleBufferRef sample) {
    if (!state || !garnet_vt_h26x_sample_mutates_dpb(sample)) return;
    if (state->codec == kCMVideoCodecType_H264) state->references = (struct garnet_vt_h264_dpb){0};
    else state->hevc = (struct garnet_vt_h265_dpb){0};
}

static VkResult ensure_vp9_sample_buffer(struct decoder *state, size_t bytes) {
    if (!bytes || bytes > (32u << 20)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (bytes <= state->vp9SampleCapacity) return VK_SUCCESS;
    uint8_t *grown = realloc(state->vp9Sample, bytes);
    if (!grown) return VK_ERROR_OUT_OF_HOST_MEMORY;
    state->vp9Sample = grown;
    state->vp9SampleCapacity = bytes;
    return VK_SUCCESS;
}

static CVReturn ensure_pixel_pool(struct decoder *state, VkExtent2D extent) {
    if (!decoder_extent_valid(extent)) return kCVReturnInvalidSize;
    if (state->pixels && state->pixelPoolExtent.width == extent.width &&
        state->pixelPoolExtent.height == extent.height)
        return kCVReturnSuccess;
    const OSType pixelFormat = decoder_cv_pixel_format(state->pixelFormat, state->video.fullRange);
    CVPixelBufferPoolRef next = NULL;
    const CVReturn status = make_pixel_pool(extent, pixelFormat, &next);
    if (status != kCVReturnSuccess) return status;
    if (state->pixels) CVPixelBufferPoolRelease(state->pixels);
    state->pixels = next;
    state->pixelPoolExtent = extent;
    return kCVReturnSuccess;
}

struct pixel_alloc_ctx {
    struct decoder *state;
    VkExtent2D extent;
    OSType expectedFourcc;
    struct garnet_vt_surface *surface;
};

static int32_t alloc_via_session_pool(void *ctxPtr, void **outBuffer) {
    struct pixel_alloc_ctx *ctx = ctxPtr;
    if (!vt_get_pixel_pool || !ctx->state->output) return GARNET_VT_STATUS_ALLOC_FAILED;
    CVPixelBufferPoolRef pool = vt_get_pixel_pool(ctx->state->output);
    if (!pool) return GARNET_VT_STATUS_ALLOC_FAILED;
    CVPixelBufferRef buf = NULL;
    const CVReturn st = CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &buf);
    if (st != kCVReturnSuccess || !buf) {
        if (buf) CVPixelBufferRelease(buf);
        return GARNET_VT_STATUS_ALLOC_FAILED;
    }
    *outBuffer = buf;
    return GARNET_VT_STATUS_OK;
}

static int32_t alloc_via_fallback_pool(void *ctxPtr, void **outBuffer) {
    struct pixel_alloc_ctx *ctx = ctxPtr;
    if (ensure_pixel_pool(ctx->state, ctx->extent) != kCVReturnSuccess)
        return GARNET_VT_STATUS_ALLOC_FAILED;
    CVPixelBufferRef buf = NULL;
    const CVReturn st = CVPixelBufferPoolCreatePixelBuffer(NULL, ctx->state->pixels, &buf);
    if (st != kCVReturnSuccess || !buf) {
        if (buf) CVPixelBufferRelease(buf);
        return GARNET_VT_STATUS_ALLOC_FAILED;
    }
    *outBuffer = buf;
    return GARNET_VT_STATUS_OK;
}

static bool validate_output_pixel_buffer(void *ctxPtr, void *bufPtr) {
    struct pixel_alloc_ctx *ctx = ctxPtr;
    CVPixelBufferRef buf = (CVPixelBufferRef)bufPtr;
    if (!buf) return false;
    IOSurfaceRef io = CVPixelBufferGetIOSurface(buf);
    if (!io || !garnet_vt_describe_iosurface(io, ctx->surface)) return false;
    return garnet_vt_surface_matches_output(ctx->surface, ctx->state->pixelFormat,
                                            ctx->extent, ctx->state->coded,
                                            (uint32_t)CVPixelBufferGetPixelFormatType(buf),
                                            (uint32_t)ctx->expectedFourcc);
}

static void release_output_pixel_buffer(void *ctxPtr, void *bufPtr) {
    (void)ctxPtr;
    if (bufPtr) CVPixelBufferRelease((CVPixelBufferRef)bufPtr);
}

static OSStatus acquire_output_pixel_buffer(struct decoder *state, VkExtent2D extent,
                                            CVPixelBufferRef *bufferOut,
                                            struct garnet_vt_surface *surfaceOut) {
    *bufferOut = NULL;
    *surfaceOut = (struct garnet_vt_surface){0};
    if (!decoder_extent_valid(extent)) return kVTParameterErr;
    if (state->pixelPoolExtent.width != extent.width || state->pixelPoolExtent.height != extent.height) {
        if (state->pixels) {
            CVPixelBufferPoolRelease(state->pixels);
            state->pixels = NULL;
        }
        state->pixelPoolExtent = extent;
        state->pixelAlloc = (struct garnet_vt_pixel_alloc_state){0};
        configure_session_pixel_attributes(state, extent);
    }

    struct pixel_alloc_ctx ctx = {
        .state = state,
        .extent = extent,
        .expectedFourcc = decoder_cv_pixel_format(state->pixelFormat, state->video.fullRange),
        .surface = surfaceOut,
    };
    const struct garnet_vt_pixel_alloc_ops ops = {
        .sessionPoolCreate = vt_get_pixel_pool ? alloc_via_session_pool : NULL,
        .fallbackPoolCreate = alloc_via_fallback_pool,
        .validateBuffer = validate_output_pixel_buffer,
        .releaseBuffer = release_output_pixel_buffer,
    };
    void *selected = NULL;
    enum garnet_vt_pixel_source source = GARNET_VT_PIXEL_SOURCE_NONE;
    const int32_t st = garnet_vt_select_pixel_buffer(&ops, &ctx, &state->pixelAlloc, &selected, &source);
    if (st != GARNET_VT_STATUS_OK || !selected) {
        *surfaceOut = (struct garnet_vt_surface){0};
        return (OSStatus)st;
    }
    *bufferOut = (CVPixelBufferRef)selected;
    return noErr;
}

static bool has_inflight_av1_conflict(const struct decoder *state, const struct garnet_vt_av1_tu_result *summary) {
    const bool forceDrain = summary->requiresSessionResize || summary->sequenceBytes ||
                            summary->needsScratchOutput || summary->frameCount > 1u ||
                            (summary->decodeCount == 0u && summary->hasOutput) ||
                            garnet_vt_ring_has_inflight_staging(&state->ring);
    const uint32_t dpbConflictMask = garnet_vt_av1_conflict_dpb_mask(&state->av1, summary);
    return garnet_vt_ring_has_write_conflict(&state->ring, forceDrain, dpbConflictMask,
                                             state->slotImages, STD_VIDEO_AV1_NUM_REF_FRAMES + 1u) ||
           garnet_vt_ring_has_write_conflict(&state->ring, false, summary->mirrorWrittenMask,
                                             state->av1Mirrors, STD_VIDEO_AV1_NUM_REF_FRAMES);
}

static bool has_inflight_vp9_conflict(const struct decoder *state, const struct garnet_vt_vp9_tu_result *summary) {
    const bool forceDrain = summary->requiresSessionResize || summary->needsScratchOutput ||
                            summary->frameCount > 1u ||
                            (summary->decodeCount == 0u && summary->hasOutput) ||
                            garnet_vt_ring_has_inflight_staging(&state->ring);
    return garnet_vt_ring_has_write_conflict(&state->ring, forceDrain, summary->dpbWrittenMask,
                                             state->slotImages, STD_VIDEO_VP9_NUM_REF_FRAMES + 1u);
}

/* Finishes a submitted ring slot (either async dispatch or synchronous wait) and unlocks state->frameLock. */
static OSStatus finalize_submitted_decode(struct decoder *state, struct garnet_vt_ring_slot *slot,
                                          VTVideoDecoderFrame frame, CVPixelBufferRef buffer, bool drop,
                                          bool asyncMode, VTDecodeInfoFlags *info) {
    state->pendingFrames[slot->index] = (struct pending_decode_frame){
        .active = true,
        .frame = frame,
        .buffer = buffer,
        .drop = drop,
    };

    if (asyncMode) {
        ++state->pendingAsyncTasks;
        decoder_retain(state);
        pthread_mutex_unlock(&state->frameLock);
        if (info) *info = kVTDecodeInfo_Asynchronous;
        dispatch_async_f(state->retireQueue, state, retire_one_async);
        return noErr;
    }

    struct decode_emit_item item = {0};
    struct decode_retire_ctx ctx = { .state = state, .emit = &item };
    (void)garnet_vt_ring_retire_oldest(&state->ring, &state->imports, GARNET_VT_DEFAULT_TIMEOUT_NS,
                                       decoder_slot_complete, &ctx);
    const VTVideoDecoderSession output = state->output;
    pthread_mutex_unlock(&state->frameLock);

    const OSStatus status = item.valid ? item.status : kVTVideoDecoderMalfunctionErr;
    const VTDecodeInfoFlags emittedFlags = item.valid ? item.flags : 0;
    if (info) *info = emittedFlags;
    const OSStatus emitted = VTDecoderSessionEmitDecodedFrame(
        output, frame, status, emittedFlags, (status || item.drop) ? NULL : item.buffer);
    if (item.buffer && item.releaseBuffer) CVPixelBufferRelease(item.buffer);
    return emitted;
}

static OSStatus decode_vp9_frame(struct decoder *state, VTVideoDecoderFrame frame, CMSampleBufferRef sample,
                                 CMFormatDescriptionRef format, VTDecodeFrameFlags flags, VTDecodeInfoFlags *info) {
    const struct garnet_video_device *device = &state->owner.handles;
    const bool asyncMode = (flags & kVTDecodeFrame_EnableAsynchronousDecompression) != 0;
    const uint64_t budgetNs = sample_frame_budget_ns(state, sample);

    if (!wait_ring_slot_available_locked(state, !asyncMode)) {
        const VTVideoDecoderSession output = state->output;
        pthread_mutex_unlock(&state->frameLock);
        if (info) *info = 0;
        return VTDecoderSessionEmitDecodedFrame(output, frame, kVTVideoDecoderMalfunctionErr, 0, NULL);
    }

    const size_t rawLength = garnet_vt_sample_length(sample);
    size_t sampleBytes = 0;
    struct garnet_vt_vp9_tu_result summary = { .outputSlot = -1 };
    bool inspected = false;
    state->stepFlushed = false;
    VkResult result = ensure_vp9_sample_buffer(state, rawLength);
    if (result == VK_SUCCESS)
        result = garnet_vt_copy_vp9_sample(sample, state->vp9Sample, state->vp9SampleCapacity, &sampleBytes);
    if (result == VK_SUCCESS) {
        result = garnet_vt_inspect_vp9_tu(state->vp9Sample, sampleBytes, state->coded, state->video.bitDepth,
                                          state->video.fullRange, &state->vp9, &summary);
        if (result == VK_SUCCESS) inspected = true;
    }
    if (result == VK_SUCCESS && has_inflight_vp9_conflict(state, &summary)) {
        if (!wait_ring_slot_available_locked(state, true)) {
            const VTVideoDecoderSession output = state->output;
            pthread_mutex_unlock(&state->frameLock);
            if (info) *info = 0;
            return VTDecoderSessionEmitDecodedFrame(output, frame, kVTVideoDecoderMalfunctionErr, 0, NULL);
        }
    }
    if (result == VK_SUCCESS && summary.requiresSessionResize) {
        result = garnet_vt_vp9_resize_session(device, &state->profile, summary.maxFrameExtent,
                                              state->pixelFormat, &state->video, &state->dpb,
                                              state->slotImages, &state->outputPool, &state->vp9,
                                              &state->coded, &state->initializedDpb);
    }
    for (unsigned s = 0; result == VK_SUCCESS && s < STD_VIDEO_VP9_NUM_REF_FRAMES + 1; ++s) {
        if ((summary.slotAllocMask & (1u << s)) && !state->slotImages[s].image) {
            result = garnet_vt_create_optimal_image(device, &state->profile.info, state->coded,
                                                    state->pixelFormat, true, &state->slotImages[s]);
        }
    }
    struct garnet_vt_optimal_image *scratchOutput = NULL;
    if (result == VK_SUCCESS && summary.needsScratchOutput) {
        result = garnet_vt_output_pool_acquire(device, &state->outputPool, state->pixelFormat, state->coded,
                                               &state->profile.info, true, &scratchOutput);
    }

    CVPixelBufferRef buffer = NULL;
    struct garnet_vt_surface surface = {0};
    if (result == VK_SUCCESS && summary.hasOutput) {
        const VkExtent2D outExtent = summary.outputExtent.width && summary.outputExtent.height ? summary.outputExtent : state->coded;
        const OSStatus allocStatus = acquire_output_pixel_buffer(state, outExtent, &buffer, &surface);
        if (allocStatus != noErr) {
            if (garnet_vt_vp9_failure_mutates_dpb(&summary, inspected, false))
                garnet_vt_vp9_dpb_reset(&state->vp9);
            const VTVideoDecoderSession output = state->output;
            pthread_mutex_unlock(&state->frameLock);
            if (info) *info = 0;
            return VTDecoderSessionEmitDecodedFrame(output, frame, allocStatus, 0, NULL);
        }
    }

    struct garnet_vt_ring_slot *slot = NULL;
    if (result == VK_SUCCESS) {
        result = garnet_vt_ring_begin_free_slot(device, &state->ring, summary.decodeCount != 0, summary.hasOutput, &slot);
    }
    if (result == VK_SUCCESS && summary.decodeCount) {
        result = garnet_vt_ring_ensure_bitstream(device, &state->video, &state->profile.info, slot,
                                                 sampleBytes + state->video.bitstreamSizeAlignment, 32u << 20);
    }

    struct garnet_vt_vp9_dpb pendingVp9 = {0};
    struct garnet_vt_vp9_tu_result tuResult = { .outputSlot = -1 };
    struct garnet_vt_optimal_image *downloadImg = NULL;
    if (result == VK_SUCCESS && summary.decodeCount && !state->initializedDpb)
        result = garnet_vt_record_dpb(device, &state->dpb, slot->videoCmd);
    if (result == VK_SUCCESS) {
        state->activeFlushSlot = slot;
        state->stepFlushed = false;
        const VkCommandBuffer videoCmd = summary.decodeCount ? slot->videoCmd : VK_NULL_HANDLE;
        result = garnet_vt_record_vp9_tu(device, &state->video, videoCmd, &slot->bitstream, state->vp9Sample,
                                         sampleBytes, state->coded, scratchOutput, state->slotImages,
                                         state->dpb.pictures, &state->vp9, &pendingVp9, flush_video_step, state,
                                         &tuResult);
        state->activeFlushSlot = NULL;
    }
    if (result == VK_SUCCESS && tuResult.hasOutput) {
        downloadImg = tuResult.outputSlot >= 0 ? &state->slotImages[tuResult.outputSlot] : scratchOutput;
        result = garnet_vt_prepare_optimal_download(device, &state->imports, downloadImg, &surface,
                                                    slot->transferCmd, downloadImg->layout, &slot->picture);
        if (result == VK_SUCCESS) {
            slot->downloadImage = downloadImg->image;
            slot->usedStaging = slot->picture.frame.transfers.usesStaging;
        }
    }

    const bool hasWork = tuResult.decodeCount != 0 || (tuResult.hasOutput && slot && slot->picture.frame.transfers.count != 0);
    if (result == VK_SUCCESS && hasWork) {
        if (tuResult.decodeCount) state->initializedDpb = true;
        garnet_vt_vp9_dpb_copy(&state->vp9, &pendingVp9);
        if (buffer) apply_color_attachments(state, format, buffer);
        result = asyncMode
            ? garnet_vt_ring_submit_slot_deferred(device, &state->ring, slot, tuResult.decodeCount != 0,
                                                  tuResult.hasOutput, budgetNs, tuResult.outputSlot,
                                                  tuResult.dpbWrittenMask, NULL)
            : garnet_vt_ring_submit_slot(device, &state->ring, slot, tuResult.decodeCount != 0,
                                         tuResult.hasOutput, budgetNs, tuResult.outputSlot,
                                         tuResult.dpbWrittenMask, NULL);
        if (result == VK_SUCCESS) {
            if (downloadImg) downloadImg->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            const bool drop = !tuResult.hasOutput || (flags & kVTDecodeFrame_DoNotOutputFrame) != 0;
            return finalize_submitted_decode(state, slot, frame, buffer, drop, asyncMode, info);
        }
        state->poisoned = true;
        clear_decoder_dpb_slot(state, tuResult.outputSlot, tuResult.dpbWrittenMask);
        if (slot->state == GARNET_VT_SLOT_WEDGED) {
            quarantine_slot_pixel(state, slot->index, buffer);
            buffer = NULL;
        } else {
            garnet_vt_ring_abort_slot(&state->ring, &state->imports, slot);
        }
    } else if (slot) {
        garnet_vt_ring_abort_slot(&state->ring, &state->imports, slot);
    }
    if (result != VK_SUCCESS && !state->poisoned &&
        garnet_vt_vp9_failure_mutates_dpb(&summary, inspected, state->stepFlushed)) {
        garnet_vt_vp9_dpb_reset(&state->vp9);
    }

    OSStatus status = (OSStatus)garnet_vt_decode_error_status(result, VK_SUCCESS, false, state->poisoned);
    if (result == VK_SUCCESS && !hasWork) {
        garnet_vt_vp9_dpb_copy(&state->vp9, &pendingVp9);
        status = noErr;
    }
    const VTVideoDecoderSession output = state->output;
    pthread_mutex_unlock(&state->frameLock);
    const bool drop = !status && (!tuResult.hasOutput || (flags & kVTDecodeFrame_DoNotOutputFrame) != 0);
    const VTDecodeInfoFlags emittedFlags = drop ? kVTDecodeInfo_FrameDropped : 0;
    if (info) *info = emittedFlags;
    const OSStatus emitted = VTDecoderSessionEmitDecodedFrame(output, frame, status, emittedFlags,
                                                              status || drop ? NULL : buffer);
    if (buffer) CVPixelBufferRelease(buffer);
    return emitted;
}

static OSStatus decode_av1_frame(struct decoder *state, VTVideoDecoderFrame frame, CMSampleBufferRef sample,
                                 CMFormatDescriptionRef format, VTDecodeFrameFlags flags, VTDecodeInfoFlags *info) {
    const struct garnet_video_device *device = &state->owner.handles;
    const bool asyncMode = (flags & kVTDecodeFrame_EnableAsynchronousDecompression) != 0;
    const uint64_t budgetNs = sample_frame_budget_ns(state, sample);

    if (!wait_ring_slot_available_locked(state, !asyncMode)) {
        const VTVideoDecoderSession output = state->output;
        pthread_mutex_unlock(&state->frameLock);
        if (info) *info = 0;
        return VTDecoderSessionEmitDecodedFrame(output, frame, kVTVideoDecoderMalfunctionErr, 0, NULL);
    }

    const size_t rawLength = garnet_vt_sample_length(sample);
    size_t sampleBytes = 0;
    struct garnet_vt_av1_tu_result summary = { .outputMirrorIndex = -1, .outputDpbSlot = -1 };
    bool inspected = false;
    state->stepFlushed = false;
    VkResult result = ensure_vp9_sample_buffer(state, rawLength);
    if (result == VK_SUCCESS) {
        struct garnet_vt_bitstream stagingBs = {
            .mapping = state->vp9Sample,
            .bytes = state->vp9SampleCapacity,
        };
        result = garnet_vt_copy_av1_sample(sample, &stagingBs, &sampleBytes);
    }
    if (result == VK_SUCCESS) {
        result = garnet_vt_inspect_av1_tu(&state->av1Parameters, state->vp9Sample, sampleBytes,
                                          state->coded, &state->av1, &summary);
        if (result == VK_SUCCESS) inspected = true;
    }
    if (result == VK_SUCCESS && has_inflight_av1_conflict(state, &summary)) {
        if (!wait_ring_slot_available_locked(state, true)) {
            const VTVideoDecoderSession output = state->output;
            pthread_mutex_unlock(&state->frameLock);
            if (info) *info = 0;
            return VTDecoderSessionEmitDecodedFrame(output, frame, kVTVideoDecoderMalfunctionErr, 0, NULL);
        }
        /* Re-copy and re-inspect after frameLock was dropped during conflict drain. */
        inspected = false;
        result = ensure_vp9_sample_buffer(state, rawLength);
        if (result == VK_SUCCESS) {
            struct garnet_vt_bitstream stagingBs = {
                .mapping = state->vp9Sample,
                .bytes = state->vp9SampleCapacity,
            };
            result = garnet_vt_copy_av1_sample(sample, &stagingBs, &sampleBytes);
        }
        if (result == VK_SUCCESS) {
            summary = (struct garnet_vt_av1_tu_result){ .outputMirrorIndex = -1, .outputDpbSlot = -1 };
            result = garnet_vt_inspect_av1_tu(&state->av1Parameters, state->vp9Sample, sampleBytes,
                                              state->coded, &state->av1, &summary);
            if (result == VK_SUCCESS) inspected = true;
        }
    }
    if (result == VK_SUCCESS && summary.requiresSessionResize) {
        result = garnet_vt_av1_resize_session(device, &state->profile, summary.sequencePayload,
                                              summary.sequenceBytes, state->pixelFormat,
                                              &state->av1Parameters, &state->video, state->slotImages,
                                              state->av1Mirrors, &state->outputPool, &state->av1,
                                              &state->coded, &state->initializedDpb);
    } else if (result == VK_SUCCESS && summary.sequenceBytes) {
        result = garnet_vt_av1_replace_parameters(device, &state->video, &state->av1Parameters,
                                                  summary.sequencePayload, summary.sequenceBytes);
    }
    for (unsigned m = 0; result == VK_SUCCESS && m < STD_VIDEO_AV1_NUM_REF_FRAMES; ++m) {
        if ((summary.mirrorAllocMask & (1u << m)) && !state->av1Mirrors[m].image) {
            result = garnet_vt_create_optimal_image(device, &state->profile.info, state->coded,
                                                    state->pixelFormat, true, &state->av1Mirrors[m]);
        }
    }
    struct garnet_vt_optimal_image *scratchOutput = NULL;
    if (result == VK_SUCCESS && summary.needsScratchOutput) {
        result = garnet_vt_output_pool_acquire(device, &state->outputPool, state->pixelFormat, state->coded,
                                               &state->profile.info, true, &scratchOutput);
    }

    CVPixelBufferRef buffer = NULL;
    struct garnet_vt_surface surface = {0};
    if (result == VK_SUCCESS && summary.hasOutput) {
        const VkExtent2D outExtent = summary.outputExtent.width && summary.outputExtent.height ? summary.outputExtent : state->coded;
        const OSStatus allocStatus = acquire_output_pixel_buffer(state, outExtent, &buffer, &surface);
        if (allocStatus != noErr) {
            if (garnet_vt_av1_failure_mutates_dpb(&summary, inspected, false))
                garnet_vt_av1_dpb_reset(&state->av1);
            const VTVideoDecoderSession output = state->output;
            pthread_mutex_unlock(&state->frameLock);
            if (info) *info = 0;
            return VTDecoderSessionEmitDecodedFrame(output, frame, allocStatus, 0, NULL);
        }
    }

    struct garnet_vt_ring_slot *slot = NULL;
    struct garnet_vt_av1_dpb pendingAv1 = {0};
    struct garnet_vt_av1_tu_result tuResult = { .outputMirrorIndex = -1, .outputDpbSlot = -1 };
    struct garnet_vt_optimal_image *downloadImg = NULL;
    if (result == VK_SUCCESS && (summary.decodeCount || summary.hasOutput)) {
        result = garnet_vt_ring_begin_free_slot(device, &state->ring, summary.decodeCount != 0, summary.hasOutput, &slot);
        if (result == VK_SUCCESS)
            result = garnet_vt_ring_ensure_bitstream(device, &state->video, &state->profile.info, slot,
                                                     sampleBytes, 32u << 20);
        if (result == VK_SUCCESS && sampleBytes > 0)
            memcpy(slot->bitstream.mapping, state->vp9Sample, sampleBytes);
        if (result == VK_SUCCESS) {
            state->activeFlushSlot = slot;
            state->stepFlushed = false;
            const VkCommandBuffer videoCmd = summary.decodeCount ? slot->videoCmd : VK_NULL_HANDLE;
            result = garnet_vt_record_av1_tu(device, &state->video, &state->av1Parameters, videoCmd,
                                             &slot->bitstream, sampleBytes, state->coded, scratchOutput,
                                             state->av1Mirrors, state->slotImages, &state->av1,
                                             &pendingAv1, flush_video_step, state, &tuResult);
            state->activeFlushSlot = NULL;
        }
    } else if (result == VK_SUCCESS) {
        pendingAv1 = state->av1;
    }
    if (result == VK_SUCCESS && tuResult.hasOutput) {
        downloadImg = tuResult.outputIsMirror ? &state->av1Mirrors[tuResult.outputMirrorIndex]
                    : tuResult.outputDpbSlot >= 0 ? &state->slotImages[tuResult.outputDpbSlot]
                    : scratchOutput;
        result = garnet_vt_prepare_optimal_download(device, &state->imports, downloadImg, &surface,
                                                    slot->transferCmd, downloadImg->layout, &slot->picture);
        if (result == VK_SUCCESS) {
            slot->downloadImage = downloadImg->image;
            slot->usedStaging = slot->picture.frame.transfers.usesStaging;
        }
    }

    const bool hasWork = tuResult.decodeCount != 0 || (tuResult.hasOutput && slot && slot->picture.frame.transfers.count != 0);
    if (result == VK_SUCCESS && hasWork) {
        if (tuResult.decodeCount) state->initializedDpb = true;
        state->av1 = pendingAv1;
        if (buffer) {
            apply_color_attachments(state, format, buffer);
            if (tuResult.hasFilmGrain) {
                uint8_t grainMeta[GARNET_VT_AV1_FILM_GRAIN_META_BYTES];
                size_t grainBytes = 0;
                if (garnet_vt_av1_pack_film_grain_meta(&tuResult.filmGrain, grainMeta, &grainBytes)) {
                    CFDataRef grainData = CFDataCreate(NULL, grainMeta, (CFIndex)grainBytes);
                    if (grainData) {
                        CVBufferSetAttachment(buffer, CFSTR("GarnetAV1FilmGrainParams"),
                                              grainData, kCVAttachmentMode_ShouldPropagate);
                        CFRelease(grainData);
                    }
                }
            } else {
                CVBufferRemoveAttachment(buffer, CFSTR("GarnetAV1FilmGrainParams"));
            }
        }
        result = asyncMode
            ? garnet_vt_ring_submit_slot_deferred(device, &state->ring, slot, tuResult.decodeCount != 0,
                                                  tuResult.hasOutput, budgetNs, tuResult.outputDpbSlot,
                                                  tuResult.dpbWrittenMask, NULL)
            : garnet_vt_ring_submit_slot(device, &state->ring, slot, tuResult.decodeCount != 0,
                                         tuResult.hasOutput, budgetNs, tuResult.outputDpbSlot,
                                         tuResult.dpbWrittenMask, NULL);
        if (result == VK_SUCCESS) {
            if (downloadImg) downloadImg->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            const bool drop = !tuResult.hasOutput || (flags & kVTDecodeFrame_DoNotOutputFrame) != 0;
            return finalize_submitted_decode(state, slot, frame, buffer, drop, asyncMode, info);
        }
        state->poisoned = true;
        clear_decoder_dpb_slot(state, tuResult.outputDpbSlot, tuResult.dpbWrittenMask);
        if (slot->state == GARNET_VT_SLOT_WEDGED) {
            quarantine_slot_pixel(state, slot->index, buffer);
            buffer = NULL;
        } else {
            garnet_vt_ring_abort_slot(&state->ring, &state->imports, slot);
        }
    } else if (slot) {
        garnet_vt_ring_abort_slot(&state->ring, &state->imports, slot);
    }
    if (result != VK_SUCCESS && !state->poisoned &&
        garnet_vt_av1_failure_mutates_dpb(&summary, inspected, state->stepFlushed)) {
        garnet_vt_av1_dpb_reset(&state->av1);
    }

    OSStatus status = (OSStatus)garnet_vt_decode_error_status(result, VK_SUCCESS, false, state->poisoned);
    if (result == VK_SUCCESS && !hasWork) {
        state->av1 = pendingAv1;
        status = noErr;
    }
    const VTVideoDecoderSession output = state->output;
    pthread_mutex_unlock(&state->frameLock);
    const bool drop = !status && (!tuResult.hasOutput || (flags & kVTDecodeFrame_DoNotOutputFrame) != 0);
    const VTDecodeInfoFlags emittedFlags = drop ? kVTDecodeInfo_FrameDropped : 0;
    if (info) *info = emittedFlags;
    const OSStatus emitted = VTDecoderSessionEmitDecodedFrame(output, frame, status, emittedFlags,
                                                              status || drop ? NULL : buffer);
    if (buffer) CVPixelBufferRelease(buffer);
    return emitted;
}

static OSStatus apply_h264_resize_locked(struct decoder *state,
                                         const struct garnet_vt_h264_parameters *nextParams,
                                         const StdVideoH264SequenceParameterSet *matchedSps,
                                         CMFormatDescriptionRef newFormat) {
    if (!matchedSps) return kVTVideoDecoderUnsupportedDataFormatErr;
    const VkExtent2D matchedCoded = garnet_vt_h264_sps_coded_extent(matchedSps);
    const VkExtent2D matchedVisible = garnet_vt_h264_sps_visible_extent(matchedSps);
    if (!decoder_extent_valid(matchedVisible))
        return kVTVideoDecoderUnsupportedDataFormatErr;
    CFDictionaryRef nextAperture = NULL;
    if (matchedVisible.width != matchedCoded.width || matchedVisible.height != matchedCoded.height) {
        nextAperture = make_clean_aperture(matchedCoded, (int32_t)matchedSps->frame_crop_left_offset,
                                           (int32_t)matchedSps->frame_crop_right_offset,
                                           (int32_t)matchedSps->frame_crop_top_offset,
                                           (int32_t)matchedSps->frame_crop_bottom_offset);
        if (!nextAperture) return kVTAllocationFailedErr;
    }
    const StdVideoH264SequenceParameterSetVui *vui = matchedSps->pSequenceParameterSetVui;
    const bool prevFullRange = state->video.fullRange;
    const bool nextFullRange = vui && vui->flags.video_full_range_flag != 0;
    const VkResult resizeRes = garnet_vt_h264_resize_session(
        &state->owner.handles, &state->profile, nextParams, state->pixelFormat,
        &state->h264, &state->video, &state->dpb, &state->references,
        &state->coded, &state->initializedDpb);
    if (resizeRes != VK_SUCCESS) {
        if (nextAperture) CFRelease(nextAperture);
        return (OSStatus)garnet_vt_decode_error_status(resizeRes, VK_SUCCESS, false, state->poisoned);
    }
    if (newFormat) {
        if (state->format) CFRelease(state->format);
        state->format = (CMVideoFormatDescriptionRef)CFRetain(newFormat);
    }
    if (state->aperture) CFRelease(state->aperture);
    state->aperture = nextAperture;
    state->video.fullRange = nextFullRange;
    if (vui && vui->flags.timing_info_present_flag &&
        vui->num_units_in_tick && vui->time_scale &&
        vui->time_scale <= (uint32_t)INT32_MAX) {
        /* H.264 VUI time_scale runs at field rate (2 ticks per frame). */
        state->defaultFrameBudgetNs = garnet_vt_frame_budget_ns(
            (int64_t)vui->num_units_in_tick * 2ll, (int32_t)vui->time_scale);
    }
    if (state->pixelPoolExtent.width != matchedVisible.width ||
        state->pixelPoolExtent.height != matchedVisible.height ||
        prevFullRange != nextFullRange) {
        if (state->pixels) {
            CVPixelBufferPoolRelease(state->pixels);
            state->pixels = NULL;
        }
        state->pixelPoolExtent = matchedVisible;
        state->pixelAlloc = (struct garnet_vt_pixel_alloc_state){0};
        configure_session_pixel_attributes(state, matchedVisible);
    }
    return noErr;
}

static OSStatus handle_h264_format_change_locked(struct decoder *state, CMFormatDescriptionRef format) {
    if (!wait_ring_slot_available_locked(state, true))
        return kVTVideoDecoderMalfunctionErr;
    struct garnet_vt_h264_parameters *nextParams = calloc(1, sizeof(*nextParams));
    if (!nextParams) return kVTAllocationFailedErr;
    const VkResult parseRes = garnet_vt_parse_h264_format_parameters(format, nextParams);
    if (parseRes != VK_SUCCESS || nextParams->spsCount == 0u) {
        free(nextParams);
        return kVTVideoDecoderBadDataErr;
    }
    const CMVideoDimensions nextDims = CMVideoFormatDescriptionGetDimensions(format);
    const StdVideoH264SequenceParameterSet *matchedSps = NULL;
    for (uint32_t i = 0; i < nextParams->spsCount; ++i) {
        const StdVideoH264SequenceParameterSet *cur = &nextParams->spsList[i];
        const VkExtent2D cw = garnet_vt_h264_sps_coded_extent(cur);
        const VkExtent2D vw = garnet_vt_h264_sps_visible_extent(cur);
        if (vw.width && vw.height &&
            nextDims.width >= (int32_t)vw.width && nextDims.width <= (int32_t)cw.width &&
            nextDims.height >= (int32_t)vw.height && nextDims.height <= (int32_t)cw.height) {
            matchedSps = cur;
            break;
        }
    }
    const OSStatus status = apply_h264_resize_locked(state, nextParams, matchedSps, format);
    free(nextParams);
    return status;
}

static OSStatus handle_h264_inband_update_locked(struct decoder *state, CMSampleBufferRef sample) {
    struct garnet_vt_h264_inband_update inband;
    const VkResult inspectRes = garnet_vt_inspect_h264_sample(&state->h264, sample, &inband);
    if (inspectRes != VK_SUCCESS)
        return (OSStatus)garnet_vt_decode_error_status(inspectRes, VK_SUCCESS, false, state->poisoned);
    if (!inband.changed) return noErr;
    if (!inband.hasIdr || !inband.activeSpsValid) return kVTVideoDecoderBadDataErr;
    if (!wait_ring_slot_available_locked(state, true))
        return kVTVideoDecoderMalfunctionErr;
    const StdVideoH264SequenceParameterSet *matchedSps =
        garnet_vt_h264_find_sps(&inband.params, inband.activeSpsId);
    return apply_h264_resize_locked(state, &inband.params, matchedSps, NULL);
}

static OSStatus decode_frame(VTVideoDecoderRef object, VTVideoDecoderFrame frame, CMSampleBufferRef sample,
                             VTDecodeFrameFlags flags, VTDecodeInfoFlags *info) {
    VT_LOG("GARNET_VT decode: enter\n");
    struct decoder *state = *decoder_storage(object);
    CMFormatDescriptionRef format = sample ? CMSampleBufferGetFormatDescription(sample) : NULL;
    if (!state || !frame || !format)
        return kVTVideoDecoderBadDataErr;
    const FourCharCode sampleCodec = CMFormatDescriptionGetMediaSubType(format);
    const bool dynamicCodec =
        (state->codec == kCMVideoCodecType_HEVC && sampleCodec == kCMVideoCodecType_HEVC) ||
        (state->codec == kCMVideoCodecType_H264 && sampleCodec == kCMVideoCodecType_H264);
    if (!dynamicCodec && !CMFormatDescriptionEqual(state->format, format))
        return kVTVideoDecoderBadDataErr;
    if (!garnet_vt_video_allowed()) {
        if (info) *info = 0;
        return VTDecoderSessionEmitDecodedFrame(state->output, frame, kVTVideoDecoderNotAvailableNowErr, 0, NULL);
    }
    pthread_mutex_lock(&state->frameLock);
    if (state->poisoned || state->invalidated) {
        const VTVideoDecoderSession output = state->output;
        pthread_mutex_unlock(&state->frameLock);
        if (info) *info = 0;
        return VTDecoderSessionEmitDecodedFrame(output, frame, kVTVideoDecoderMalfunctionErr, 0, NULL);
    }
    if (state->codec == kCMVideoCodecType_H264) {
        OSStatus updateStatus = noErr;
        if (!CMFormatDescriptionEqual(state->format, format))
            updateStatus = handle_h264_format_change_locked(state, format);
        if (updateStatus == noErr)
            updateStatus = handle_h264_inband_update_locked(state, sample);
        if (updateStatus != noErr) {
            if (!state->poisoned)
                invalidate_h26x_dpb_on_presubmit_failure(state, sample);
            const VTVideoDecoderSession output = state->output;
            pthread_mutex_unlock(&state->frameLock);
            if (info) *info = 0;
            return VTDecoderSessionEmitDecodedFrame(output, frame, updateStatus, 0, NULL);
        }
    }
    if (state->codec == kCMVideoCodecType_HEVC && !CMFormatDescriptionEqual(state->format, format)) {
        if (!wait_ring_slot_available_locked(state, true)) {
            const VTVideoDecoderSession output = state->output;
            pthread_mutex_unlock(&state->frameLock);
            if (info) *info = 0;
            return VTDecoderSessionEmitDecodedFrame(output, frame, kVTVideoDecoderMalfunctionErr, 0, NULL);
        }
        struct garnet_vt_h265_parameters nextParams = {0};
        const VkResult parseRes = garnet_vt_parse_h265_format_parameters(format, &nextParams);
        if (parseRes != VK_SUCCESS || nextParams.spsCount == 0u) {
            const VTVideoDecoderSession output = state->output;
            pthread_mutex_unlock(&state->frameLock);
            if (info) *info = 0;
            return VTDecoderSessionEmitDecodedFrame(output, frame, kVTVideoDecoderBadDataErr, 0, NULL);
        }
        const uint32_t nextDepth = 8u + nextParams.spsList[0].bit_depth_luma_minus8;
        const CMVideoDimensions nextDims = CMVideoFormatDescriptionGetDimensions(format);
        const StdVideoH265SequenceParameterSet *matchedSps = NULL;
        for (uint32_t i = 0; i < nextParams.spsCount; ++i) {
            const StdVideoH265SequenceParameterSet *cur = &nextParams.spsList[i];
            const VkExtent2D cw = garnet_vt_h265_sps_coded_extent(cur);
            const VkExtent2D vw = garnet_vt_h265_sps_visible_extent(cur);
            if (vw.width && vw.height &&
                nextDims.width >= (int32_t)vw.width && nextDims.width <= (int32_t)cw.width &&
                nextDims.height >= (int32_t)vw.height && nextDims.height <= (int32_t)cw.height) {
                matchedSps = cur;
                break;
            }
        }
        if (nextDepth != state->video.bitDepth || !matchedSps) {
            const VTVideoDecoderSession output = state->output;
            pthread_mutex_unlock(&state->frameLock);
            if (info) *info = 0;
            return VTDecoderSessionEmitDecodedFrame(output, frame, kVTVideoDecoderUnsupportedDataFormatErr, 0, NULL);
        }
        const VkExtent2D matchedCoded = garnet_vt_h265_sps_coded_extent(matchedSps);
        const VkExtent2D matchedVisible = garnet_vt_h265_sps_visible_extent(matchedSps);
        if (!decoder_extent_valid(matchedVisible)) {
            const VTVideoDecoderSession output = state->output;
            pthread_mutex_unlock(&state->frameLock);
            if (info) *info = 0;
            return VTDecoderSessionEmitDecodedFrame(output, frame, kVTVideoDecoderUnsupportedDataFormatErr, 0, NULL);
        }
        CFDictionaryRef nextAperture = NULL;
        if (matchedVisible.width != matchedCoded.width || matchedVisible.height != matchedCoded.height) {
            nextAperture = make_clean_aperture(matchedCoded, matchedSps->conf_win_left_offset,
                                               matchedSps->conf_win_right_offset,
                                               matchedSps->conf_win_top_offset,
                                               matchedSps->conf_win_bottom_offset);
            if (!nextAperture) {
                const VTVideoDecoderSession output = state->output;
                pthread_mutex_unlock(&state->frameLock);
                if (info) *info = 0;
                return VTDecoderSessionEmitDecodedFrame(output, frame, kVTAllocationFailedErr, 0, NULL);
            }
        }
        const bool prevFullRange = state->video.fullRange;
        const VkResult resizeRes = garnet_vt_h265_resize_session(
            &state->owner.handles, &state->profile, &nextParams, state->pixelFormat,
            &state->h265, &state->video, &state->dpb, &state->hevc,
            &state->coded, &state->initializedDpb);
        if (resizeRes != VK_SUCCESS) {
            if (nextAperture) CFRelease(nextAperture);
            const OSStatus resizeStatus =
                (OSStatus)garnet_vt_decode_error_status(resizeRes, VK_SUCCESS, false, state->poisoned);
            const VTVideoDecoderSession output = state->output;
            pthread_mutex_unlock(&state->frameLock);
            if (info) *info = 0;
            return VTDecoderSessionEmitDecodedFrame(output, frame, resizeStatus, 0, NULL);
        }
        if (state->format) CFRelease(state->format);
        state->format = (CMVideoFormatDescriptionRef)CFRetain(format);
        if (state->aperture) CFRelease(state->aperture);
        state->aperture = nextAperture;
        const bool rangeChanged = prevFullRange != nextParams.fullRange;
        state->video.fullRange = nextParams.fullRange;
        if (rangeChanged ||
            state->pixelPoolExtent.width != matchedVisible.width ||
            state->pixelPoolExtent.height != matchedVisible.height) {
            if (state->pixels) {
                CVPixelBufferPoolRelease(state->pixels);
                state->pixels = NULL;
            }
            state->pixelPoolExtent = matchedVisible;
            state->pixelAlloc = (struct garnet_vt_pixel_alloc_state){0};
            configure_session_pixel_attributes(state, matchedVisible);
        }
    }
    if (state->codec == kCMVideoCodecType_AV1)
        return decode_av1_frame(state, frame, sample, format, flags, info);
    if (state->codec == kCMVideoCodecType_VP9)
        return decode_vp9_frame(state, frame, sample, format, flags, info);

    const struct garnet_video_device *device = &state->owner.handles;
    const bool asyncMode = (flags & kVTDecodeFrame_EnableAsynchronousDecompression) != 0;
    const uint64_t budgetNs = sample_frame_budget_ns(state, sample);
    const bool needEmpty = !asyncMode || garnet_vt_ring_has_inflight_staging(&state->ring);
    if (!wait_ring_slot_available_locked(state, needEmpty)) {
        const VTVideoDecoderSession output = state->output;
        pthread_mutex_unlock(&state->frameLock);
        if (info) *info = 0;
        return VTDecoderSessionEmitDecodedFrame(output, frame, kVTVideoDecoderMalfunctionErr, 0, NULL);
    }

    CVPixelBufferRef buffer = NULL;
    struct garnet_vt_surface surface = {0};
    const OSStatus allocStatus = acquire_output_pixel_buffer(state, state->pixelPoolExtent, &buffer, &surface);
    if (allocStatus != noErr) {
        invalidate_h26x_dpb_on_presubmit_failure(state, sample);
        const VTVideoDecoderSession output = state->output;
        pthread_mutex_unlock(&state->frameLock);
        if (info) *info = 0;
        return VTDecoderSessionEmitDecodedFrame(output, frame, allocStatus, 0, NULL);
    }
    struct garnet_vt_ring_slot *slot = NULL;
    VkResult result = garnet_vt_ring_begin_free_slot(device, &state->ring, true, true, &slot);
    if (result == VK_SUCCESS) {
        result = garnet_vt_ring_ensure_bitstream(
            device, &state->video, &state->profile.info, slot,
            garnet_vt_sample_bitstream_bytes(sample, state->video.bitstreamSizeAlignment), 32u << 20);
    }
    VT_LOG("GARNET_VT decode: describe/slot=%d\n", (int)result);
    if (result == VK_SUCCESS && !state->initializedDpb)
        result = garnet_vt_record_dpb(device, &state->dpb, slot->videoCmd);
    if (result == VK_SUCCESS)
        result = garnet_vt_ring_prepare_surface(device, &state->imports, slot, &surface, state->coded,
                                                &state->profile.info, true);
    struct garnet_vt_h264_dpb pending = {0};
    struct garnet_vt_h265_dpb pendingHevc = {0};
    int32_t targetDpbSlot = -1;
    if (result == VK_SUCCESS) {
        if (state->codec == kCMVideoCodecType_H264) {
            result = garnet_vt_record_h264_sample(device, &state->video, &state->h264, slot->videoCmd, &slot->bitstream,
                                                  sample, state->offsets, sizeof(state->offsets) / sizeof(state->offsets[0]),
                                                  &slot->picture.resource, state->dpb.pictures, &state->references, &pending);
            if (result == VK_SUCCESS && pending.hasLastSetupSlot) targetDpbSlot = (int32_t)pending.lastSetupSlot;
        } else {
            result = garnet_vt_record_h265_sample(device, &state->video, &state->h265, slot->videoCmd, &slot->bitstream,
                                                  sample, state->offsets, sizeof(state->offsets) / sizeof(state->offsets[0]),
                                                  &slot->picture.resource, state->dpb.pictures, &state->hevc, &pendingHevc);
            if (result == VK_SUCCESS && pendingHevc.hasLastSetupSlot) targetDpbSlot = (int32_t)pendingHevc.lastSetupSlot;
        }
    }

    if (result == VK_SUCCESS) {
        apply_color_attachments(state, format, buffer);
        result = asyncMode
            ? garnet_vt_ring_submit_slot_deferred(device, &state->ring, slot, true, true,
                                                  budgetNs, targetDpbSlot, 0, NULL)
            : garnet_vt_ring_submit_slot(device, &state->ring, slot, true, true,
                                         budgetNs, targetDpbSlot, 0, NULL);
        if (result == VK_SUCCESS) {
            state->initializedDpb = true;
            if (state->codec == kCMVideoCodecType_H264) state->references = pending;
            else state->hevc = pendingHevc;
            const bool drop = (flags & kVTDecodeFrame_DoNotOutputFrame) != 0 ||
                              (state->codec == kCMVideoCodecType_HEVC && pendingHevc.lastHidden);
            return finalize_submitted_decode(state, slot, frame, buffer, drop, asyncMode, info);
        }
        state->poisoned = true;
        clear_decoder_dpb_slot(state, targetDpbSlot, 0);
        if (slot->state == GARNET_VT_SLOT_WEDGED) {
            quarantine_slot_pixel(state, slot->index, buffer);
            buffer = NULL;
        } else {
            garnet_vt_ring_abort_slot(&state->ring, &state->imports, slot);
        }
    } else if (slot) {
        garnet_vt_ring_abort_slot(&state->ring, &state->imports, slot);
    }
    if (result != VK_SUCCESS && !state->poisoned) {
        invalidate_h26x_dpb_on_presubmit_failure(state, sample);
    }

    /* After a start or a seek to a CRA picture, its RASL pictures refer to frames that were never decoded.
     * Skipping them is normal, so report a dropped frame and not bad data. */
    const bool skipRasl = result == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR && !state->poisoned &&
                          state->codec == kCMVideoCodecType_HEVC && garnet_vt_hevc_sample_is_rasl(sample);
    const OSStatus status = skipRasl ? noErr
        : (OSStatus)garnet_vt_decode_error_status(result, VK_SUCCESS, false, state->poisoned);
    const VTDecodeInfoFlags emitFlags = skipRasl ? kVTDecodeInfo_FrameDropped : 0;
    const VTVideoDecoderSession output = state->output;
    pthread_mutex_unlock(&state->frameLock);
    if (info) *info = emitFlags;
    const OSStatus emitted = VTDecoderSessionEmitDecodedFrame(output, frame, status, emitFlags, NULL);
    if (buffer) CVPixelBufferRelease(buffer);
    return emitted;
}

static OSStatus finish_delayed_frames(VTVideoDecoderRef object) {
    struct decoder *state = *decoder_storage(object);
    if (!state) return kVTParameterErr;
    pthread_mutex_lock(&state->frameLock);
    const bool onEmitThread = state->emitActive && pthread_equal(state->emitThread, pthread_self());
    while (state->ring.inFlight > 0 || (!onEmitThread && state->pendingAsyncTasks > 0)) {
        if (!onEmitThread && state->pendingAsyncTasks > 0) {
            pthread_cond_wait(&state->ringCond, &state->frameLock);
            continue;
        }
        if (state->poisoned) {
            struct decode_emit_item item = {0};
            if (claim_pending_frame_for_fail_locked(state, &item)) {
                emit_decode_item_locked(state, &item, false);
                continue;
            }
            break;
        }
        if (state->ring.inFlight > 0) {
            struct garnet_vt_ring_slot *head = &state->ring.slots[state->ring.head];
            if (state->invalidated && head->transferPending)
                garnet_vt_ring_cancel_deferred_transfer(head);
            struct decode_emit_item item = {0};
            struct decode_retire_ctx ctx = { .state = state, .emit = &item };
            const uint64_t timeout = state->invalidated ? 1ull : GARNET_VT_DEFAULT_TIMEOUT_NS;
            const VkResult dr = garnet_vt_ring_retire_oldest(&state->ring, &state->imports, timeout,
                                                             decoder_slot_complete, &ctx);
            if (dr != VK_SUCCESS) state->poisoned = true;
            if (item.valid) emit_decode_item_locked(state, &item, false);
            continue;
        }
        break;
    }
    while (onEmitThread || state->pendingAsyncTasks == 0) {
        struct decode_emit_item stranded = {0};
        if (!claim_pending_frame_for_fail_locked(state, &stranded)) break;
        emit_decode_item_locked(state, &stranded, false);
    }
    const OSStatus status = state->poisoned ? kVTVideoDecoderMalfunctionErr : noErr;
    pthread_mutex_unlock(&state->frameLock);
    return status;
}

static OSStatus invalidate_decoder(CMBaseObjectRef object) {
    struct decoder *state = *decoder_storage((VTVideoDecoderRef)object);
    if (!state) return noErr;
    pthread_mutex_lock(&state->frameLock);
    state->invalidated = true;
    pthread_cond_broadcast(&state->ringCond);
    pthread_mutex_unlock(&state->frameLock);
    return noErr;
}

static void finalize_decoder(CMBaseObjectRef object) {
    struct decoder **storage = CMBaseObjectGetDerivedStorage(object);
    struct decoder *state = *storage;
    *storage = NULL;
    if (!state) return;
    pthread_mutex_lock(&state->frameLock);
    state->invalidated = true;
    state->finalized = true;
    pthread_cond_broadcast(&state->ringCond);
    pthread_mutex_unlock(&state->frameLock);
    decoder_release(state);
}

static OSStatus copy_decoder_property(CMBaseObjectRef object, CFStringRef key, CFAllocatorRef allocator, void *value) {
    (void)allocator;
    if (!key) return kVTParameterErr;
    struct decoder *state = *decoder_storage((VTVideoDecoderRef)object);
    if (!state) return kVTPropertyNotSupportedErr;
    if (CFEqual(key, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder)) {
        if (value) *(CFTypeRef *)value = CFRetain(kCFBooleanTrue);
        return noErr;
    }
    if (CFEqual(key, CFSTR("MaxPixelsPerSecond")) || CFEqual(key, CFSTR("SupportedMaxPixelsPerSecond"))) {
        const int64_t rate = (int64_t)garnet_vt_max_pixels_per_second(
            state->maxCodedExtent, (uint32_t)state->codec, false);
        if (rate <= 0) return kVTPropertyNotSupportedErr;
        if (value) {
            CFNumberRef num = CFNumberCreate(NULL, kCFNumberSInt64Type, &rate);
            if (!num) return kVTAllocationFailedErr;
            *(CFTypeRef *)value = num;
        }
        return noErr;
    }
    if (CFEqual(key, CFSTR("AV1FilmGrainSynthesis"))) {
        const CFBooleanRef supported =
            (state->codec == kCMVideoCodecType_AV1 && state->av1FilmGrainHwSupported)
                ? kCFBooleanTrue : kCFBooleanFalse;
        if (value) *(CFTypeRef *)value = CFRetain(supported);
        return noErr;
    }
    return kVTPropertyNotSupportedErr;
}

static OSStatus decoder_properties(VTVideoDecoderRef object, CFDictionaryRef *properties) {
    (void)object;
    if (!properties) return kVTParameterErr;
    const void *entryKeys[] = { kVTPropertyTypeKey, kVTPropertyReadWriteStatusKey };
    const void *boolValues[] = { kVTPropertyType_Boolean, kVTPropertyReadWriteStatus_ReadOnly };
    const void *numValues[] = { kVTPropertyType_Number, kVTPropertyReadWriteStatus_ReadOnly };
    CFDictionaryRef boolEntry = CFDictionaryCreate(NULL, entryKeys, boolValues, 2, &kCFTypeDictionaryKeyCallBacks,
                                                   &kCFTypeDictionaryValueCallBacks);
    CFDictionaryRef numEntry = CFDictionaryCreate(NULL, entryKeys, numValues, 2, &kCFTypeDictionaryKeyCallBacks,
                                                  &kCFTypeDictionaryValueCallBacks);
    if (!boolEntry || !numEntry) {
        if (boolEntry) CFRelease(boolEntry);
        if (numEntry) CFRelease(numEntry);
        return kVTAllocationFailedErr;
    }
    const void *keys[] = {
        kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
        CFSTR("MaxPixelsPerSecond"),
        CFSTR("SupportedMaxPixelsPerSecond"),
        CFSTR("AV1FilmGrainSynthesis"),
    };
    const void *values[] = { boolEntry, numEntry, numEntry, boolEntry };
    *properties = CFDictionaryCreate(NULL, keys, values, 4, &kCFTypeDictionaryKeyCallBacks,
                                     &kCFTypeDictionaryValueCallBacks);
    CFRelease(boolEntry);
    CFRelease(numEntry);
    return *properties ? noErr : kVTAllocationFailedErr;
}

_Alignas(8) static const struct {
#if !COREMEDIA_CMBASECLASS_VERSION_IS_POINTER_ALIGNED
    uint32_t padding;
#endif
    CMBaseClass value;
} baseClass = { .value = { .version = 1, .derivedStorageSize = sizeof(struct decoder *),
                          .invalidate = invalidate_decoder, .finalize = finalize_decoder,
                          .copyProperty = copy_decoder_property } };
_Alignas(8) static const struct {
#if !COREMEDIA_CMBASECLASS_VERSION_IS_POINTER_ALIGNED
    uint32_t padding;
#endif
    VTVideoDecoderClass value;
} decoderClass = { .value = { .version = 1, .startSession = start_decoder, .decodeFrame = decode_frame,
                             .copySupportedPropertyDictionary = decoder_properties,
                             .finishDelayedFrames = finish_delayed_frames } };
static const VTVideoDecoderVTable decoderTable = { .base.baseClass = &baseClass.value, .videoDecoderClass = &decoderClass.value };

static OSStatus create_decoder(FourCharCode codec, CFAllocatorRef allocator, VTVideoDecoderRef *object) {
    if (codec != kCMVideoCodecType_H264 && codec != kCMVideoCodecType_HEVC && codec != kCMVideoCodecType_VP9 && codec != kCMVideoCodecType_AV1)
        return kVTVideoDecoderUnsupportedDataFormatErr;
    if (!garnet_vt_video_allowed_refresh()) return kVTVideoDecoderNotAvailableNowErr;
    CMBaseObjectRef instance = NULL;
    const OSStatus status = CMDerivedObjectCreate(allocator, &decoderTable.base, VTVideoDecoderGetClassID(), &instance);
    if (!status) {
        *object = (VTVideoDecoderRef)instance;
        *decoder_storage(*object) = NULL;
    }
    return status;
}

static atomic_bool vt_add_image_installed;
static atomic_bool vt_decoders_registered;
static atomic_bool vt_dyld_pending;
static atomic_bool vt_dyld_inflight;

static void vt_register_async_work(void *context) {
    (void)context;
    for (;;) {
        atomic_store_explicit(&vt_dyld_pending, false, memory_order_release);
        if (garnet_vt_videotoolbox_loaded()) {
            garnet_vt_register_decoders_v1();
            garnet_vt_register_encoders_v1();
            if (atomic_load_explicit(&vt_decoders_registered, memory_order_acquire)) {
                atomic_store_explicit(&vt_dyld_inflight, false, memory_order_release);
                return;
            }
        }
        atomic_store_explicit(&vt_dyld_inflight, false, memory_order_release);
        if (!atomic_load_explicit(&vt_dyld_pending, memory_order_acquire)) return;
        if (atomic_exchange_explicit(&vt_dyld_inflight, true, memory_order_acq_rel)) return;
    }
}

/* Runs under dyld's image lock: only set atomic flags and dispatch off the lock. */
static void on_dyld_add_image(const struct mach_header *header, intptr_t slide) {
    (void)header;
    (void)slide;
    if (atomic_load_explicit(&vt_decoders_registered, memory_order_acquire)) return;
    atomic_store_explicit(&vt_dyld_pending, true, memory_order_release);
    if (!atomic_exchange_explicit(&vt_dyld_inflight, true, memory_order_acq_rel))
        dispatch_async_f(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), NULL, vt_register_async_work);
}

__attribute__((visibility("default")))
OSStatus garnet_vt_register_decoders_v1(void) {
    if (!garnet_vt_video_allowed_refresh()) return kVTVideoDecoderNotAvailableNowErr;
    if (!garnet_vt_videotoolbox_loaded()) {
        if (!atomic_exchange_explicit(&vt_add_image_installed, true, memory_order_acq_rel))
            _dyld_register_func_for_add_image(on_dyld_add_image);
        return noErr;
    }
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static bool registered[4];
    OSStatus status = noErr;
    pthread_mutex_lock(&lock);
    if (!registered[0] || !registered[1] || !registered[2] || !registered[3]) {
        OSStatus (*registerDecoder)(FourCharCode, CFDictionaryRef, VTVideoDecoderFunction_CreateInstance) =
            (OSStatus (*)(FourCharCode, CFDictionaryRef, VTVideoDecoderFunction_CreateInstance))
                dlsym(RTLD_DEFAULT, "VTRegisterVideoDecoderWithInfo");
        void (*registerSupplemental)(FourCharCode) =
            (void (*)(FourCharCode))dlsym(RTLD_DEFAULT, "VTRegisterSupplementalVideoDecoderIfAvailable");
        const CFStringRef *hardware = dlsym(RTLD_DEFAULT, "kVTVideoDecoder_IsHardwareAccelerated");
        const CFStringRef hardwareKey = (hardware && *hardware) ? *hardware : CFSTR("VTIsHardwareAccelerated");
        const CFStringRef *ratingSym = dlsym(RTLD_DEFAULT, "kVTVideoDecoder_Rating");
        const CFStringRef ratingKey = (ratingSym && *ratingSym) ? *ratingSym : CFSTR("VTRating");
        // VideoToolbox refuses 'vp09' with -12906 unless the supplemental decoder codec type is
        // unlocked first; registering Garnet afterwards with VTRating 1000 puts hardware decode ahead of it.
        if (registerSupplemental && !registered[2]) registerSupplemental(kCMVideoCodecType_VP9);
        // The built-in decoder otherwise wins for avc1/hvc1. VTRating 1000 was measured to put the
        // registered decoder ahead of it while the legacy registration API stayed ignored.
        const int score = 1000;
        CFNumberRef rating = CFNumberCreate(NULL, kCFNumberIntType, &score);
        const FourCharCode codecs[] = { kCMVideoCodecType_H264, kCMVideoCodecType_HEVC, kCMVideoCodecType_VP9, kCMVideoCodecType_AV1 };
        const CFStringRef ids[] = {
            CFSTR("org.garnet.vt.decoder.avc"),
            CFSTR("org.garnet.vt.decoder.hevc"),
            CFSTR("org.garnet.vt.decoder.vp9"),
            CFSTR("org.garnet.vt.decoder.av1"),
        };
        const CFStringRef names[] = { CFSTR("Garnet H.264"), CFSTR("Garnet HEVC"), CFSTR("Garnet VP9"), CFSTR("Garnet AV1") };
        for (size_t index = 0; index < sizeof(codecs) / sizeof(codecs[0]); ++index) {
            if (registered[index]) continue;
            CFDictionaryRef info = NULL;
            if (registerDecoder && rating) {
                const void *keys[] = { CFSTR("CMClassImplementationID"), CFSTR("CMClassImplementationName"), ratingKey, hardwareKey };
                const void *values[] = { ids[index], names[index], rating, kCFBooleanTrue };
                info = CFDictionaryCreate(NULL, keys, values, sizeof(keys) / sizeof(keys[0]),
                                          &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            }
            const OSStatus result = info ? registerDecoder(codecs[index], info, create_decoder)
                                         : VTRegisterVideoDecoder(codecs[index], create_decoder);
            if (info) CFRelease(info);
            registered[index] = result == noErr;
            if (!status) status = result;
        }
        if (rating) CFRelease(rating);
    }
    if (registered[0] && registered[1] && registered[2] && registered[3])
        atomic_store_explicit(&vt_decoders_registered, true, memory_order_release);
    pthread_mutex_unlock(&lock);
    return status;
}

__attribute__((constructor)) static void register_inserted_bridge(void) {
    const char *list = getenv("DYLD_INSERT_LIBRARIES");
    Dl_info ownImage;
    if (!list || !dladdr((const void *)&garnet_vt_register_decoders_v1, &ownImage) || !ownImage.dli_fname) return;
    const size_t bytes = strlen(ownImage.dli_fname);
    for (const char *entry = list; entry; ) {
        const char *next = strchr(entry, ':');
        const size_t length = next ? (size_t)(next - entry) : strlen(entry);
        if (length == bytes && !memcmp(entry, ownImage.dli_fname, bytes)) {
            garnet_vt_register_decoders_v1();
            garnet_vt_register_encoders_v1();
            return;
        }
        entry = next ? next + 1 : NULL;
    }
}
