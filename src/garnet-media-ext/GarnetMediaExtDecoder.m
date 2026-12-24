#import <CoreFoundation/CoreFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <MediaExtension/MediaExtension.h>
#import <VideoToolbox/VideoToolbox.h>

#include <dlfcn.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <limits.h>
#include <mach/mach.h>
#include <os/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "garnet_me_pure.h"
#include "../garnet-vt/garnet_vt_av1.h"
#include "../garnet-vt/garnet_vt_av1_decode.h"
#include "../garnet-vt/garnet_vt_device.h"
#include "../garnet-vt/garnet_vt_images.h"
#include "../garnet-vt/garnet_vt_import.h"
#include "../garnet-vt/garnet_vt_iosurface.h"
#include "../garnet-vt/garnet_vt_pipeline.h"
#include "../garnet-vt/garnet_vt_sample.h"
#include "../garnet-vt/garnet_vt_session.h"
#include "../garnet-vt/garnet_vt_vp9.h"

/* Satisfy unused registration references from shared garnet_vt_device.c without pulling
 * VideoToolbox SPI constructors into the ExtensionKit process. */
__attribute__((visibility("hidden"))) int32_t garnet_vt_register_decoders_v1(void) { return 0; }
__attribute__((visibility("hidden"))) int32_t garnet_vt_register_encoders_v1(void) { return 0; }

extern int NSExtensionMain(int argc, const char * _Nullable argv[]);

typedef void (^GarnetMECompletionBlock)(CVImageBufferRef _Nullable, MEDecodeFrameStatus, NSError * _Nullable);

static os_log_t garnet_me_log(void) {
    static os_log_t log;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        log = os_log_create("org.garnet.videodecoder", "decode");
    });
    return log;
}

/* Keep pure Vulkan status table and ring depth locked to shared core headers at compile time. */
_Static_assert(GARNET_ME_VK_ERR_LAYOUT_KHR == (int32_t)VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR,
               "GARNET_ME_VK_ERR_LAYOUT_KHR must match Vulkan");
_Static_assert(GARNET_ME_VK_ERR_PROFILE_FMT_KHR == (int32_t)VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR,
               "GARNET_ME_VK_ERR_PROFILE_FMT_KHR must match Vulkan");
_Static_assert(GARNET_ME_VK_ERR_INVALID_STD_KHR == (int32_t)VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR,
               "GARNET_ME_VK_ERR_INVALID_STD_KHR must match Vulkan");
_Static_assert(GARNET_ME_INFLIGHT_SLOTS == GARNET_VT_INFLIGHT_SLOTS,
               "GARNET_ME_INFLIGHT_SLOTS must match GARNET_VT_INFLIGHT_SLOTS");

struct pending_me_frame {
    bool active;
    CFTypeRef completionBlock; /* CFBridgingRetain(GarnetMECompletionBlock) */
    CVPixelBufferRef buffer;
    bool hasOutput;
    bool doNotOutput;
};

struct me_emit_item {
    bool valid;
    CFTypeRef completionBlock;
    CVPixelBufferRef buffer;
    int32_t meError;
    bool emitBuffer;
    bool dropped;
    bool releaseBuffer;
};

struct garnet_me_state {
    void *radvLib;
    struct garnet_vt_device owner;
    struct garnet_vt_session video;
    struct garnet_vt_profile profile;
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
    struct pending_me_frame pendingFrames[GARNET_VT_INFLIGHT_SLOTS];
    CVPixelBufferRef quarantinedPixels[GARNET_VT_INFLIGHT_SLOTS];
    uint8_t *vp9Sample;
    size_t vp9SampleCapacity;
    CMVideoFormatDescriptionRef format;
    struct garnet_me_format_key formatKey;
    VkExtent2D coded;
    VkExtent2D pixelBufferExtent;
    VkFormat pixelFormat;
    OSType cvPixelFormat;
    pthread_mutex_t frameLock;
    pthread_cond_t ringCond;
    atomic_uint refs;
    uint32_t pendingAsyncTasks;
    bool initializedFrameLock;
    bool initializedRingCond;
    bool importLock;
    bool initializedDpb;
    bool poisoned;
    bool invalidated;
};

struct me_retire_ctx {
    struct garnet_me_state *state;
    struct me_emit_item *emit;
};

static NSError *make_me_error(int32_t code, NSString *reason) {
    NSDictionary *info = reason ? @{ NSLocalizedDescriptionKey: reason } : nil;
    return [NSError errorWithDomain:MediaExtensionErrorDomain code:(NSInteger)code userInfo:info];
}

/* A pre-submission (parse/resize) rejection never reaches the GPU, so kernel logs stay silent and
 * VideoToolbox only surfaces the opaque -12909. Log error frames only, so normal playback is quiet. */
static void log_decode_failure(const char *codec, VkResult result, bool inspected,
                               VkExtent2D coded, VkExtent2D sample, size_t sampleBytes,
                               bool requiresResize, int32_t meError) {
    os_log_error(garnet_me_log(), "%{public}s decode failed: VkResult=%{public}d "
                 "inspected=%{public}d coded=%{public}ux%{public}u sample=%{public}ux%{public}u "
                 "bytes=%{public}zu resize=%{public}d meError=%{public}d",
                 codec, (int)result, (int)inspected, coded.width, coded.height,
                 sample.width, sample.height, sampleBytes,
                 (int)requiresResize, (int)meError);
}

static bool probe_kernel_gate(void) {
    struct stat st;
    const int primary = stat(GM_PATH_KILL_PRIMARY, &st), primaryErr = errno;
    const gm_kill_state_t killState = garnet_vt_kill_state(primary, primaryErr);
    const int killErr = primaryErr;

    bool haveProbe = false;
    uint32_t abiMinor = 0, infoFlags = 0, budgetFlags = 0;

    io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching(GARNET_VT_SVC_ACCEL));
    if (svc) {
        io_connect_t conn = 0;
        kern_return_t kr = KERN_FAILURE;
        for (int tries = 0;; ++tries) {
            kr = IOServiceOpen(svc, mach_task_self(), GM_GRNT_MAGIC, &conn);
            if (!garnet_vt_probe_retry((uint32_t)kr, tries)) break;
            usleep(10000);
        }
        IOObjectRelease(svc);
        if (kr == KERN_SUCCESS) {
            uint64_t in[2] = { (uint64_t)GARNET_NATIVE_ABI_VERSION, GM_GRNT_HELLO_MINOR_CAP }, out[4] = { 0 };
            uint32_t outCnt = 4;
            kern_return_t hk = IOConnectCallScalarMethod(conn, GM_GRNT_SEL_HELLO, in, 2, out, &outCnt);
            if (hk != KERN_SUCCESS && GARNET_NATIVE_ABI_VERSION > 1u) {
                in[0] = 1ull;
                outCnt = 4;
                memset(out, 0, sizeof(out));
                hk = IOConnectCallScalarMethod(conn, GM_GRNT_SEL_HELLO, in, 2, out, &outCnt);
            }
            if (hk == KERN_SUCCESS) {
                uint32_t abiMajor = (uint32_t)(out[0] & 0xFFFFu);
                abiMinor = (uint32_t)(out[0] >> 16);
                struct rdna4n_info info;
                size_t isz = sizeof(info);
                memset(&info, 0, sizeof(info));
                const kern_return_t ik = IOConnectCallStructMethod(conn, GM_GRNT_SEL_QUERYINFO, NULL, 0, &info, &isz);
                if (ik == KERN_SUCCESS && isz >= GM_GRNT_QUERYINFO_BYTES) {
                    infoFlags = info.flags;
                    budgetFlags = info.reserved[RDNA4N_INFO_R_BUDGET_FLAGS];
                    if (info.abi_version > abiMajor) abiMajor = info.abi_version;
                    const uint32_t infoMinor = info.reserved[2];
                    if (infoMinor > abiMinor) abiMinor = infoMinor;
                    abiMinor = garnet_vt_effective_abi_minor(abiMajor, abiMinor);
                    haveProbe = true;
                }
            }
            IOServiceClose(conn);
        }
    }

    return garnet_me_gate_allows(geteuid(), getenv("GARNET_NO_VT"), killState, killErr,
                                 haveProbe, abiMinor, infoFlags, budgetFlags);
}

static PFN_vkGetInstanceProcAddr open_extension_radv(void **libOut) {
    *libOut = NULL;
    Dl_info own;
    char path[PATH_MAX];
    if (!dladdr((const void *)&open_extension_radv, &own) || !own.dli_fname ||
        !garnet_me_radv_path(own.dli_fname, path, sizeof(path))) {
        return NULL;
    }
    /* Keep RADV mapped for process lifetime so Mesa's atexit handlers never jump into unmapped text. */
    void *lib = dlopen(path, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST | RTLD_NODELETE);
    if (!lib) return NULL;
    PFN_vkGetInstanceProcAddr proc =
        (PFN_vkGetInstanceProcAddr)dlsym(lib, "radv_darwin_internal_get_instance_proc_addr");
    if (!proc) {
        proc = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
    }
    int (*setService)(const char *) = (int (*)(const char *))dlsym(lib, GARNET_VT_MESA_SETTER);
    if (!proc || !setService || setService(GARNET_VT_SVC_ACCEL) != 0)
        return NULL;
    *libOut = lib;
    return proc;
}

static void clear_me_dpb_slot(struct garnet_me_state *state, int32_t slot, uint16_t mask) {
    if (state->formatKey.codec == GARNET_ME_CODEC_AV1) {
        if (mask) garnet_vt_av1_dpb_clear_mask(&state->av1, mask);
        else if (slot >= 0) garnet_vt_av1_dpb_clear_slot(&state->av1, slot);
    } else {
        if (mask) garnet_vt_vp9_dpb_clear_mask(&state->vp9, mask);
        else if (slot >= 0) garnet_vt_vp9_dpb_clear_slot(&state->vp9, slot);
    }
}

static void quarantine_me_pixel(struct garnet_me_state *state, uint32_t slotIdx, CVPixelBufferRef buffer) {
    if (!buffer || slotIdx >= GARNET_VT_INFLIGHT_SLOTS) return;
    if (state->quarantinedPixels[slotIdx] && state->quarantinedPixels[slotIdx] != buffer)
        CVPixelBufferRelease(state->quarantinedPixels[slotIdx]);
    state->quarantinedPixels[slotIdx] = buffer;
}

static void release_me_completion(CFTypeRef blockPtr) {
    if (!blockPtr) return;
    GarnetMECompletionBlock cb = (GarnetMECompletionBlock)CFBridgingRelease(blockPtr);
    (void)cb;
}

static void me_slot_complete(void *ctxPtr, struct garnet_vt_ring_slot *slot, VkResult retired) {
    struct me_retire_ctx *ctx = ctxPtr;
    struct garnet_me_state *state = ctx->state;
    struct pending_me_frame *pf = &state->pendingFrames[slot->index];

    if (retired != VK_SUCCESS) {
        state->poisoned = true;
        clear_me_dpb_slot(state, slot->targetDpbSlot, slot->targetDpbMask);
        if (pf->active) {
            quarantine_me_pixel(state, slot->index, pf->buffer);
            if (ctx->emit) {
                *ctx->emit = (struct me_emit_item){
                    .valid = true,
                    .completionBlock = pf->completionBlock,
                    .buffer = NULL,
                    .meError = GARNET_ME_ERR_INTERNAL,
                    .emitBuffer = false,
                    .dropped = false,
                    .releaseBuffer = false,
                };
            } else {
                release_me_completion(pf->completionBlock);
            }
            *pf = (struct pending_me_frame){0};
        }
        return;
    }

    if (pf->active) {
        const struct garnet_me_frame_outcome outcome =
            garnet_me_decide_frame_outcome((int32_t)VK_SUCCESS, (int32_t)VK_SUCCESS,
                                           pf->hasOutput, pf->doNotOutput, state->poisoned);
        if (ctx->emit) {
            *ctx->emit = (struct me_emit_item){
                .valid = true,
                .completionBlock = pf->completionBlock,
                .buffer = pf->buffer,
                .meError = outcome.meError,
                .emitBuffer = outcome.emitBuffer,
                .dropped = outcome.dropped,
                .releaseBuffer = pf->buffer != NULL,
            };
        } else {
            release_me_completion(pf->completionBlock);
            if (pf->buffer) CVPixelBufferRelease(pf->buffer);
        }
        *pf = (struct pending_me_frame){0};
    }
}

static void destroy_me_state_now(void *session) {
    struct garnet_me_state *state = session;
    if (!state) return;
    const struct garnet_video_device *device = &state->owner.handles;
    for (uint32_t i = 0; i < GARNET_VT_INFLIGHT_SLOTS; ++i) {
        if (state->pendingFrames[i].active) {
            release_me_completion(state->pendingFrames[i].completionBlock);
            if (state->pendingFrames[i].buffer) CVPixelBufferRelease(state->pendingFrames[i].buffer);
            state->pendingFrames[i] = (struct pending_me_frame){0};
        }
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
        garnet_vt_import_purge(&state->imports);
        pthread_mutex_destroy(&state->imports.lock);
    }
    garnet_vt_release_device(&state->owner);
    if (state->format) CFRelease(state->format);
    if (state->initializedRingCond) pthread_cond_destroy(&state->ringCond);
    if (state->initializedFrameLock) pthread_mutex_destroy(&state->frameLock);
    free(state);
}

static bool me_poll_wedged(void *session) {
    struct garnet_me_state *state = session;
    if (state->pendingStep.frame.timeline &&
        garnet_vt_retire_surface_image(&state->imports, &state->pendingStep, 0) != VK_SUCCESS)
        return false;
    struct me_retire_ctx ctx = { .state = state, .emit = NULL };
    return garnet_vt_ring_try_retire_all(&state->ring, &state->imports, me_slot_complete, &ctx);
}

static void close_me_state_or_offload(struct garnet_me_state *state) {
    if (!state) return;
    if (me_poll_wedged(state)) {
        destroy_me_state_now(state);
        return;
    }
    /* Offload wedged/timed-out Vulkan session to async retirement queue so dealloc never deadlocks. */
    (void)garnet_vt_retire_queue_enqueue(garnet_vt_global_retire_queue(), state,
                                         me_poll_wedged, destroy_me_state_now);
}

static void me_state_retain(struct garnet_me_state *state) {
    atomic_fetch_add_explicit(&state->refs, 1u, memory_order_relaxed);
}

static void me_state_release(struct garnet_me_state *state) {
    if (!state) return;
    if (atomic_fetch_sub_explicit(&state->refs, 1u, memory_order_acq_rel) == 1u)
        close_me_state_or_offload(state);
}

static void me_retire_one_async(struct garnet_me_state *state) {
    pthread_mutex_lock(&state->frameLock);
    if (state->ring.inFlight == 0) {
        if (state->pendingAsyncTasks > 0) --state->pendingAsyncTasks;
        pthread_cond_broadcast(&state->ringCond);
        pthread_mutex_unlock(&state->frameLock);
        me_state_release(state);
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
    pthread_mutex_unlock(&state->frameLock);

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

    pthread_mutex_lock(&state->frameLock);
    struct me_emit_item item = {0};
    struct me_retire_ctx ctx = { .state = state, .emit = &item };
    if (!alreadyWedged && state->ring.inFlight > 0) {
        const uint64_t retireTimeout = waitRes == VK_SUCCESS ? GARNET_VT_DEFAULT_TIMEOUT_NS : 1ull;
        (void)garnet_vt_ring_retire_oldest(&state->ring, &state->imports, retireTimeout,
                                           me_slot_complete, &ctx);
    }
    if (!item.valid && state->poisoned) {
        for (uint32_t step = 0; step < state->ring.inFlight; ++step) {
            const uint32_t idx = (state->ring.head + step) % GARNET_VT_INFLIGHT_SLOTS;
            struct pending_me_frame *pf = &state->pendingFrames[idx];
            if (pf->active) {
                clear_me_dpb_slot(state, state->ring.slots[idx].targetDpbSlot,
                                  state->ring.slots[idx].targetDpbMask);
                quarantine_me_pixel(state, idx, pf->buffer);
                item = (struct me_emit_item){
                    .valid = true,
                    .completionBlock = pf->completionBlock,
                    .buffer = NULL,
                    .meError = GARNET_ME_ERR_INTERNAL,
                    .emitBuffer = false,
                    .dropped = false,
                    .releaseBuffer = false,
                };
                *pf = (struct pending_me_frame){0};
                break;
            }
        }
    }

    const bool isAv1 = state->formatKey.codec == GARNET_ME_CODEC_AV1;
    pthread_cond_broadcast(&state->ringCond);
    pthread_mutex_unlock(&state->frameLock);

    if (item.valid && item.completionBlock) {
        GarnetMECompletionBlock cb = (GarnetMECompletionBlock)CFBridgingRelease(item.completionBlock);
        NSError *err = item.meError == GARNET_ME_OK
            ? nil : make_me_error(item.meError, isAv1 ? @"AV1 decode failed" : @"VP9 decode failed");
        const MEDecodeFrameStatus status = item.dropped ? MEDecodeFrameFrameDropped : MEDecodeFrameNoStatus;
        cb(item.emitBuffer ? item.buffer : NULL, status, err);
    }
    if (item.buffer && item.releaseBuffer) CVPixelBufferRelease(item.buffer);

    pthread_mutex_lock(&state->frameLock);
    if (state->pendingAsyncTasks > 0) --state->pendingAsyncTasks;
    pthread_cond_broadcast(&state->ringCond);
    pthread_mutex_unlock(&state->frameLock);

    me_state_release(state);
}

static bool wait_me_ring_slot_locked(struct garnet_me_state *state, bool requireEmpty) {
    while (!state->poisoned && !state->invalidated) {
        const bool ready = requireEmpty
            ? (state->ring.inFlight == 0 && state->pendingAsyncTasks == 0)
            : (state->ring.inFlight < GARNET_VT_INFLIGHT_SLOTS);
        if (ready) return true;
        if (state->pendingAsyncTasks == 0 && state->ring.inFlight > 0) {
            struct me_retire_ctx ctx = { .state = state, .emit = NULL };
            if (garnet_vt_ring_drain(&state->ring, &state->imports, GARNET_VT_DEFAULT_TIMEOUT_NS,
                                     me_slot_complete, &ctx) != VK_SUCCESS) {
                state->poisoned = true;
                return false;
            }
            continue;
        }
        pthread_cond_wait(&state->ringCond, &state->frameLock);
    }
    return false;
}

static uint64_t me_sample_budget_ns(CMSampleBufferRef sampleBuffer) {
    if (sampleBuffer) {
        const CMTime dur = CMSampleBufferGetDuration(sampleBuffer);
        if (CMTIME_IS_NUMERIC(dur) && dur.value > 0 && dur.timescale > 0)
            return garnet_me_frame_budget_ns(dur.value, dur.timescale);
    }
    return GARNET_ME_DEFAULT_FRAME_NS;
}

static VkResult ensure_vp9_sample_buffer(struct garnet_me_state *state, size_t bytes) {
    if (!bytes || bytes > GARNET_ME_MAX_SAMPLE_BYTES) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (bytes <= state->vp9SampleCapacity) return VK_SUCCESS;
    uint8_t *grown = realloc(state->vp9Sample, bytes);
    if (!grown) return VK_ERROR_OUT_OF_HOST_MEMORY;
    state->vp9Sample = grown;
    state->vp9SampleCapacity = bytes;
    return VK_SUCCESS;
}

static VkResult flush_video_step(void *context) {
    struct garnet_me_state *state = context;
    if (!state || !state->activeFlushSlot) return VK_ERROR_INITIALIZATION_FAILED;
    state->stepFlushed = true;
    const VkResult res = garnet_vt_ring_flush_video_step(&state->owner.handles, &state->imports, &state->ring,
                                                         state->activeFlushSlot, &state->pendingStep,
                                                         GARNET_VT_DEFAULT_TIMEOUT_NS);
    if (res != VK_SUCCESS) state->poisoned = true;
    return res;
}

static void apply_color_code_points(CVPixelBufferRef buffer, const bool hasColor[3],
                                    int32_t primariesCode, int32_t transferCode, int32_t matrixCode) {
    if (!hasColor[0] && primariesCode > 0 && primariesCode != 2) {
        CFStringRef p = CVColorPrimariesGetStringForIntegerCodePoint(primariesCode);
        if (p) CVBufferSetAttachment(buffer, kCVImageBufferColorPrimariesKey, p, kCVAttachmentMode_ShouldPropagate);
    }
    if (!hasColor[1] && transferCode > 0 && transferCode != 2) {
        CFStringRef t = CVTransferFunctionGetStringForIntegerCodePoint(transferCode);
        if (t) CVBufferSetAttachment(buffer, kCVImageBufferTransferFunctionKey, t, kCVAttachmentMode_ShouldPropagate);
    }
    if (!hasColor[2] && matrixCode > 0 && matrixCode != 2) {
        CFStringRef m = CVYCbCrMatrixGetStringForIntegerCodePoint(matrixCode);
        if (m) CVBufferSetAttachment(buffer, kCVImageBufferYCbCrMatrixKey, m, kCVAttachmentMode_ShouldPropagate);
    }
}

static void apply_color_attachments(const struct garnet_me_state *state, CMFormatDescriptionRef format,
                                    CVPixelBufferRef buffer) {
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
    bool hasColor[3] = { false, false, false };
    for (size_t i = 0; i < sizeof(attachments) / sizeof(attachments[0]); ++i) {
        CFTypeRef value = CMFormatDescriptionGetExtension(format, attachments[i].source);
        if (!value && attachments[i].source != attachments[i].target)
            value = CMFormatDescriptionGetExtension(format, attachments[i].target);
        if (value) {
            CVBufferSetAttachment(buffer, attachments[i].target, value, kCVAttachmentMode_ShouldPropagate);
            if (i < 3) hasColor[i] = true;
        } else {
            CVBufferRemoveAttachment(buffer, attachments[i].target);
        }
    }
    if (state->formatKey.codec == GARNET_ME_CODEC_AV1 &&
        state->av1Parameters.color.flags.color_description_present_flag) {
        const StdVideoAV1ColorConfig *color = &state->av1Parameters.color;
        apply_color_code_points(buffer, hasColor, (int32_t)color->color_primaries,
                                (int32_t)color->transfer_characteristics, (int32_t)color->matrix_coefficients);
    } else if (state->formatKey.codec == GARNET_ME_CODEC_VP9 && state->vp9.initialized) {
        const StdVideoVP9ColorSpace cs = state->vp9.previous.color.color_space;
        if (cs == STD_VIDEO_VP9_COLOR_SPACE_BT_709)
            apply_color_code_points(buffer, hasColor, 1, 1, 1);
        else if (cs == STD_VIDEO_VP9_COLOR_SPACE_BT_2020)
            apply_color_code_points(buffer, hasColor, 9, 14, 9);
        else if (cs == STD_VIDEO_VP9_COLOR_SPACE_BT_601)
            apply_color_code_points(buffer, hasColor, 6, 6, 6);
    }
}

static bool me_has_inflight_av1_conflict(const struct garnet_me_state *state,
                                         const struct garnet_vt_av1_tu_result *summary) {
    if (state->ring.inFlight == 0) return false;
    if (summary->requiresSessionResize || summary->sequenceBytes || summary->needsScratchOutput ||
        summary->frameCount > 1u || garnet_vt_ring_has_inflight_staging(&state->ring))
        return true;
    for (unsigned s = 0; s < STD_VIDEO_AV1_NUM_REF_FRAMES + 1; ++s) {
        if (!state->slotImages[s].image) continue;
        if (((summary->dpbWrittenMask & (1u << s)) || state->av1.slots[s].valid) &&
            garnet_vt_ring_has_inflight_image(&state->ring, state->slotImages[s].image))
            return true;
    }
    for (unsigned m = 0; m < STD_VIDEO_AV1_NUM_REF_FRAMES; ++m) {
        if (state->av1Mirrors[m].image && (summary->mirrorWrittenMask & (1u << m)) &&
            garnet_vt_ring_has_inflight_image(&state->ring, state->av1Mirrors[m].image))
            return true;
    }
    return false;
}

static bool me_has_inflight_vp9_conflict(const struct garnet_me_state *state,
                                         const struct garnet_vt_vp9_tu_result *summary) {
    if (state->ring.inFlight == 0) return false;
    if (summary->requiresSessionResize || summary->needsScratchOutput ||
        summary->frameCount > 1u || garnet_vt_ring_has_inflight_staging(&state->ring))
        return true;
    for (unsigned s = 0; s < STD_VIDEO_VP9_NUM_REF_FRAMES + 1; ++s) {
        if (!state->slotImages[s].image) continue;
        bool referenced = (summary->dpbWrittenMask & (1u << s)) != 0;
        for (unsigned r = 0; !referenced && r < STD_VIDEO_VP9_NUM_REF_FRAMES; ++r) {
            if (state->vp9.references[r].slot == (int32_t)s) referenced = true;
        }
        if (referenced && garnet_vt_ring_has_inflight_image(&state->ring, state->slotImages[s].image))
            return true;
    }
    return false;
}

@interface GarnetMediaExtDecoder : NSObject <MEVideoDecoder>
@property (nonatomic, strong, readonly) MEVideoDecoderPixelBufferManager *pixelBufferManager;
- (nullable instancetype)initWithCodecType:(CMVideoCodecType)codecType
                         formatDescription:(CMVideoFormatDescriptionRef)formatDescription
                        pixelBufferManager:(MEVideoDecoderPixelBufferManager *)pixelBufferManager
                                     error:(NSError *__autoreleasing _Nullable * _Nullable)error;
@end

@implementation GarnetMediaExtDecoder {
    struct garnet_me_state *_state;
    dispatch_queue_t _retireQueue;
}

- (nullable instancetype)initWithCodecType:(CMVideoCodecType)codecType
                         formatDescription:(CMVideoFormatDescriptionRef)formatDescription
                        pixelBufferManager:(MEVideoDecoderPixelBufferManager *)pixelBufferManager
                                     error:(NSError *__autoreleasing _Nullable * _Nullable)error {
    self = [super init];
    if (!self) return nil;

    if (!garnet_me_codec_supported(codecType) ||
        CMFormatDescriptionGetMediaSubType(formatDescription) != codecType) {
        if (error) *error = make_me_error(GARNET_ME_ERR_UNSUPPORTED, @"Unsupported codec type");
        return nil;
    }

    const CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(formatDescription);
    if (!garnet_me_dimensions_valid(dims.width, dims.height)) {
        if (error) *error = make_me_error(GARNET_ME_ERR_UNSUPPORTED, @"Video dimensions outside VCN5 limits");
        return nil;
    }

    if (!probe_kernel_gate()) {
        if (error) *error = make_me_error(GARNET_ME_ERR_UNSUPPORTED, @"Garnet VCN5 video gate unavailable");
        return nil;
    }

    struct garnet_me_state *state = calloc(1, sizeof(*state));
    if (!state) {
        if (error) *error = make_me_error(GARNET_ME_ERR_ALLOCATION, @"Out of host memory");
        return nil;
    }
    atomic_init(&state->refs, 1u);

    PFN_vkGetInstanceProcAddr proc = open_extension_radv(&state->radvLib);
    if (!proc) {
        destroy_me_state_now(state);
        if (error) *error = make_me_error(GARNET_ME_ERR_INTERNAL, @"Failed to open bundled RADV ICD");
        return nil;
    }

    VkResult result = garnet_vt_acquire_device(&state->owner, NULL, proc, VK_QUEUE_VIDEO_DECODE_BIT_KHR, true);
    if (result != VK_SUCCESS) {
        destroy_me_state_now(state);
        if (error) *error = make_me_error(garnet_me_map_vk_error((int32_t)result, false), @"Failed to acquire VCN5 Vulkan device");
        return nil;
    }

    const struct garnet_video_device *device = &state->owner.handles;
    VkExtent2D extent = {0};
    VkExtent2D initialVisible = {0};
    VkFormat pixel = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    uint32_t layers = STD_VIDEO_AV1_NUM_REF_FRAMES + 1;
    bool fullRange = false;

    if (codecType == kCMVideoCodecType_AV1) {
        result = garnet_vt_create_av1_decode_session(device, formatDescription, &state->av1Parameters, &state->video);
        if (result == VK_SUCCESS) {
            const StdVideoAV1SequenceHeader *seq = &state->av1Parameters.sequence;
            extent = (VkExtent2D){ seq->max_frame_width_minus_1 + 1u, seq->max_frame_height_minus_1 + 1u };
            if (!garnet_me_dimensions_valid((int32_t)extent.width, (int32_t)extent.height) ||
                dims.width > (int32_t)extent.width || dims.height > (int32_t)extent.height) {
                result = VK_ERROR_FORMAT_NOT_SUPPORTED;
            } else {
                initialVisible = (VkExtent2D){ (uint32_t)dims.width, (uint32_t)dims.height };
            }
        }
        if (result == VK_SUCCESS) {
            result = garnet_vt_init_profile(&state->profile, 'av01', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                            VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, state->video.bitDepth,
                                            STD_VIDEO_H264_PROFILE_IDC_INVALID, false);
        }
        if (result == VK_SUCCESS) {
            state->profile.codec.decodeAV1.filmGrainSupport = state->av1Parameters.sequence.flags.film_grain_params_present;
            if (state->video.pictureFormat != VK_FORMAT_UNDEFINED)
                pixel = state->video.pictureFormat;
            else if (state->video.bitDepth == 10u)
                pixel = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
            fullRange = state->video.fullRange;
        }
    } else {
        result = garnet_vt_vp9_format(formatDescription, &state->profile, &extent, &fullRange);
        if (result == VK_SUCCESS && !garnet_me_dimensions_valid((int32_t)extent.width, (int32_t)extent.height))
            result = VK_ERROR_FORMAT_NOT_SUPPORTED;
        if (result == VK_SUCCESS) {
            initialVisible = extent;
            if (state->profile.info.lumaBitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR)
                pixel = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
            const VkVideoSessionCreateInfoKHR sessionInfo = {
                .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR,
                .queueFamilyIndex = device->videoFamily,
                .pVideoProfile = &state->profile.info,
                .maxCodedExtent = extent,
                .pictureFormat = pixel,
                .referencePictureFormat = pixel,
                .maxDpbSlots = layers,
                .maxActiveReferencePictures = VK_MAX_VIDEO_VP9_REFERENCES_PER_FRAME_KHR,
            };
            result = garnet_vt_create_session(device, &sessionInfo, NULL, &state->video);
            if (result == VK_SUCCESS) {
                state->video.bitDepth = (pixel == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM) ? 8u : 10u;
                state->video.fullRange = fullRange;
            }
        }
    }

    const OSType cvPixelFormat = garnet_me_pixel_format(state->video.bitDepth, fullRange);
    if (result == VK_SUCCESS && cvPixelFormat == 0u) result = VK_ERROR_FORMAT_NOT_SUPPORTED;

    if (result == VK_SUCCESS) {
        PFN_vkGetPhysicalDeviceProperties2 query = (PFN_vkGetPhysicalDeviceProperties2)
            device->getInstanceProcAddr(device->instance, "vkGetPhysicalDeviceProperties2");
        if (!query) {
            result = VK_ERROR_INITIALIZATION_FAILED;
        } else {
            VkPhysicalDeviceExternalMemoryHostPropertiesEXT host = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT
            };
            VkPhysicalDeviceProperties2 props = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &host
            };
            query(device->physicalDevice, &props);
            if (!garnet_vt_import_size(1, host.minImportedHostPointerAlignment)) {
                result = VK_ERROR_FEATURE_NOT_PRESENT;
            } else {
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
            }
        }
    }

    if (result == VK_SUCCESS && pthread_mutex_init(&state->frameLock, NULL) == 0) state->initializedFrameLock = true;
    else if (result == VK_SUCCESS) result = VK_ERROR_OUT_OF_HOST_MEMORY;

    if (result == VK_SUCCESS && pthread_cond_init(&state->ringCond, NULL) == 0) state->initializedRingCond = true;
    else if (result == VK_SUCCESS) result = VK_ERROR_OUT_OF_HOST_MEMORY;

    if (result == VK_SUCCESS && pthread_mutex_init(&state->imports.lock, NULL) == 0) state->importLock = true;
    else if (result == VK_SUCCESS) result = VK_ERROR_OUT_OF_HOST_MEMORY;

    if (result == VK_SUCCESS) result = garnet_vt_ring_init(device, false, NULL, &state->ring);
    if (result == VK_SUCCESS) {
        if (codecType == kCMVideoCodecType_AV1) {
            for (unsigned s = 0; result == VK_SUCCESS && s < STD_VIDEO_AV1_NUM_REF_FRAMES + 1; ++s) {
                result = garnet_vt_create_optimal_image(device, &state->profile.info, extent, pixel, true,
                                                        &state->slotImages[s]);
            }
        } else {
            result = garnet_vt_create_dpb(device, &state->profile.info, extent, pixel, layers, false, &state->dpb);
        }
    }

    dispatch_queue_t retireQueue = result == VK_SUCCESS
        ? dispatch_queue_create("org.garnet.mediaext.retire", DISPATCH_QUEUE_SERIAL) : nil;
    if (result == VK_SUCCESS && !retireQueue) result = VK_ERROR_OUT_OF_HOST_MEMORY;

    if (result != VK_SUCCESS) {
        destroy_me_state_now(state);
        if (error) *error = make_me_error(garnet_me_map_vk_error((int32_t)result, false), @"Failed to initialize VCN5 decoder session");
        return nil;
    }

    state->coded = extent;
    state->pixelBufferExtent = initialVisible;
    state->pixelFormat = pixel;
    state->cvPixelFormat = cvPixelFormat;
    state->format = (CMVideoFormatDescriptionRef)CFRetain(formatDescription);
    state->formatKey = (struct garnet_me_format_key){
        .codec = codecType,
        .width = (uint32_t)dims.width,
        .height = (uint32_t)dims.height,
        .bitDepth = state->video.bitDepth,
        .fullRange = fullRange,
    };

    pixelBufferManager.pixelBufferAttributes = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(cvPixelFormat),
        (__bridge NSString *)kCVPixelBufferWidthKey: @(initialVisible.width),
        (__bridge NSString *)kCVPixelBufferHeightKey: @(initialVisible.height),
        (__bridge NSString *)kCVPixelBufferBytesPerRowAlignmentKey: @(GARNET_ME_ROW_ALIGNMENT),
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };

    _pixelBufferManager = pixelBufferManager;
    _retireQueue = retireQueue;
    _state = state;
    return self;
}

- (BOOL)ensurePixelBufferExtent:(VkExtent2D)extent {
    if (!garnet_me_dimensions_valid((int32_t)extent.width, (int32_t)extent.height))
        return NO;
    if (_state->pixelBufferExtent.width == extent.width &&
        _state->pixelBufferExtent.height == extent.height)
        return YES;
    self.pixelBufferManager.pixelBufferAttributes = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(_state->cvPixelFormat),
        (__bridge NSString *)kCVPixelBufferWidthKey: @(extent.width),
        (__bridge NSString *)kCVPixelBufferHeightKey: @(extent.height),
        (__bridge NSString *)kCVPixelBufferBytesPerRowAlignmentKey: @(GARNET_ME_ROW_ALIGNMENT),
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    _state->pixelBufferExtent = extent;
    return YES;
}

- (void)dealloc {
    struct garnet_me_state *state = _state;
    _state = NULL;
    if (!state) return;
    pthread_mutex_lock(&state->frameLock);
    state->invalidated = true;
    pthread_cond_broadcast(&state->ringCond);
    pthread_mutex_unlock(&state->frameLock);
    me_state_release(state);
}

- (BOOL)isReadyForMoreMediaData {
    if (!_state) return NO;
    pthread_mutex_lock(&_state->frameLock);
    const BOOL ready = !_state->poisoned && !_state->invalidated;
    pthread_mutex_unlock(&_state->frameLock);
    return ready;
}

- (BOOL)contentHasInterframeDependencies {
    return YES;
}

- (BOOL)canAcceptFormatDescription:(CMFormatDescriptionRef)formatDescription {
    if (!_state || !formatDescription) return NO;
    const CMVideoCodecType codec = CMFormatDescriptionGetMediaSubType(formatDescription);
    const CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(formatDescription);
    if (!garnet_me_dimensions_valid(dims.width, dims.height)) return NO;
    const struct garnet_me_format_key incoming = {
        .codec = codec,
        .width = (uint32_t)dims.width,
        .height = (uint32_t)dims.height,
        .bitDepth = _state->formatKey.bitDepth,
        .fullRange = _state->formatKey.fullRange,
    };
    return garnet_me_can_accept_format(&_state->formatKey, &incoming) &&
           CMFormatDescriptionEqual(_state->format, formatDescription);
}

- (void)decodeAV1Sample:(CMSampleBufferRef)sampleBuffer
                 format:(CMFormatDescriptionRef)format
            doNotOutput:(BOOL)doNotOutput
      completionHandler:(GarnetMECompletionBlock)completionHandler {
    struct garnet_me_state *state = _state;
    const struct garnet_video_device *device = &state->owner.handles;
    const uint64_t budgetNs = me_sample_budget_ns(sampleBuffer);

    if (!wait_me_ring_slot_locked(state, false)) {
        pthread_mutex_unlock(&state->frameLock);
        completionHandler(NULL, MEDecodeFrameNoStatus, make_me_error(GARNET_ME_ERR_INTERNAL, @"Decoder session poisoned"));
        return;
    }

    const size_t rawLength = garnet_vt_sample_length(sampleBuffer);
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
        result = garnet_vt_copy_av1_sample(sampleBuffer, &stagingBs, &sampleBytes);
    }
    if (result == VK_SUCCESS) {
        result = garnet_vt_inspect_av1_tu(&state->av1Parameters, state->vp9Sample, sampleBytes,
                                          state->coded, &state->av1, &summary);
        if (result == VK_SUCCESS) inspected = true;
    }
    if (result == VK_SUCCESS && me_has_inflight_av1_conflict(state, &summary)) {
        if (!wait_me_ring_slot_locked(state, true)) {
            pthread_mutex_unlock(&state->frameLock);
            completionHandler(NULL, MEDecodeFrameNoStatus, make_me_error(GARNET_ME_ERR_INTERNAL, @"Decoder session poisoned"));
            return;
        }
        /* Re-copy and re-inspect after frameLock was dropped during conflict drain. */
        inspected = false;
        result = ensure_vp9_sample_buffer(state, rawLength);
        if (result == VK_SUCCESS) {
            struct garnet_vt_bitstream stagingBs = {
                .mapping = state->vp9Sample,
                .bytes = state->vp9SampleCapacity,
            };
            result = garnet_vt_copy_av1_sample(sampleBuffer, &stagingBs, &sampleBytes);
        }
        if (result == VK_SUCCESS) {
            summary = (struct garnet_vt_av1_tu_result){ .outputMirrorIndex = -1, .outputDpbSlot = -1 };
            result = garnet_vt_inspect_av1_tu(&state->av1Parameters, state->vp9Sample, sampleBytes,
                                              state->coded, &state->av1, &summary);
            if (result == VK_SUCCESS) inspected = true;
        }
    }
    if (result == VK_SUCCESS && summary.requiresSessionResize) {
        if (!garnet_me_dimensions_valid((int32_t)summary.sequenceExtent.width,
                                        (int32_t)summary.sequenceExtent.height)) {
            result = VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        } else {
            result = garnet_vt_av1_resize_session(device, &state->profile, summary.sequencePayload,
                                                  summary.sequenceBytes, state->pixelFormat,
                                                  &state->av1Parameters, &state->video, state->slotImages,
                                                  state->av1Mirrors, &state->outputPool, &state->av1,
                                                  &state->coded, &state->initializedDpb);
        }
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

    const bool needOutputBuffer = summary.hasOutput && !doNotOutput;
    CVPixelBufferRef buffer = NULL;
    struct garnet_vt_surface surface = {0};
    if (result == VK_SUCCESS && needOutputBuffer) {
        VkExtent2D outExtent = {0};
        if (!garnet_me_resolve_output_extent(summary.outputExtent.width, summary.outputExtent.height,
                                             state->coded.width, state->coded.height,
                                             &outExtent.width, &outExtent.height) ||
            ![self ensurePixelBufferExtent:outExtent]) {
            result = VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        } else {
            NSError *allocErr = nil;
            buffer = [self.pixelBufferManager createPixelBufferAndReturnError:&allocErr];
            if (!buffer) {
                if (garnet_vt_av1_failure_mutates_dpb(&summary, inspected, false))
                    garnet_vt_av1_dpb_reset(&state->av1);
                pthread_mutex_unlock(&state->frameLock);
                completionHandler(NULL, MEDecodeFrameNoStatus,
                                  allocErr ?: make_me_error(GARNET_ME_ERR_ALLOCATION, @"Pixel buffer allocation failed"));
                return;
            }
            if (!garnet_vt_describe_iosurface(CVPixelBufferGetIOSurface(buffer), &surface) ||
                surface.layout.width != outExtent.width || surface.layout.height != outExtent.height)
                result = VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
    }

    struct garnet_vt_ring_slot *slot = NULL;
    struct garnet_vt_av1_dpb pendingAv1 = {0};
    struct garnet_vt_av1_tu_result tuResult = { .outputMirrorIndex = -1, .outputDpbSlot = -1 };
    struct garnet_vt_optimal_image *downloadImg = NULL;

    if (result == VK_SUCCESS && (summary.decodeCount || needOutputBuffer)) {
        result = garnet_vt_ring_begin_free_slot(device, &state->ring, summary.decodeCount != 0, needOutputBuffer, &slot);
        if (result == VK_SUCCESS) {
            result = garnet_vt_ring_ensure_bitstream(device, &state->video, &state->profile.info, slot,
                                                     sampleBytes, GARNET_ME_MAX_SAMPLE_BYTES);
        }
        if (result == VK_SUCCESS && sampleBytes > 0) {
            memcpy(slot->bitstream.mapping, state->vp9Sample, sampleBytes);
        }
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
        if (result == VK_SUCCESS && needOutputBuffer && tuResult.hasOutput) {
            VkExtent2D recordedExtent = {0};
            if (!garnet_me_resolve_output_extent(tuResult.outputExtent.width, tuResult.outputExtent.height,
                                                 state->coded.width, state->coded.height,
                                                 &recordedExtent.width, &recordedExtent.height) ||
                surface.layout.width != recordedExtent.width || surface.layout.height != recordedExtent.height) {
                result = VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
            } else {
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
        }
        const bool hasTransfer = (slot != NULL) && slot->picture.frame.transfers.count != 0;
        if (result == VK_SUCCESS && (tuResult.decodeCount || hasTransfer)) {
            if (tuResult.decodeCount) state->initializedDpb = true;
            state->av1 = pendingAv1;
            if (buffer) apply_color_attachments(state, format, buffer);
            result = garnet_vt_ring_submit_slot(device, &state->ring, slot, tuResult.decodeCount != 0,
                                                hasTransfer, budgetNs, tuResult.outputDpbSlot,
                                                tuResult.dpbWrittenMask, NULL);
            if (result == VK_SUCCESS) {
                if (downloadImg) downloadImg->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                state->pendingFrames[slot->index] = (struct pending_me_frame){
                    .active = true,
                    .completionBlock = CFBridgingRetain([completionHandler copy]),
                    .buffer = buffer,
                    .hasOutput = tuResult.hasOutput,
                    .doNotOutput = doNotOutput ? true : false,
                };
                ++state->pendingAsyncTasks;
                me_state_retain(state);
                dispatch_queue_t q = _retireQueue;
                pthread_mutex_unlock(&state->frameLock);
                dispatch_async(q, ^{ me_retire_one_async(state); });
                return;
            }
            state->poisoned = true;
            clear_me_dpb_slot(state, tuResult.outputDpbSlot, tuResult.dpbWrittenMask);
            if (slot->state == GARNET_VT_SLOT_WEDGED) {
                quarantine_me_pixel(state, slot->index, buffer);
                buffer = NULL;
            } else {
                garnet_vt_ring_abort_slot(&state->ring, &state->imports, slot);
            }
        } else if (slot) {
            garnet_vt_ring_abort_slot(&state->ring, &state->imports, slot);
        }
    } else if (result == VK_SUCCESS) {
        pendingAv1 = state->av1;
        tuResult = summary;
    } else if (slot) {
        garnet_vt_ring_abort_slot(&state->ring, &state->imports, slot);
    }
    if (result != VK_SUCCESS && !state->poisoned &&
        garnet_vt_av1_failure_mutates_dpb(&summary, inspected, state->stepFlushed)) {
        garnet_vt_av1_dpb_reset(&state->av1);
    }

    const struct garnet_me_frame_outcome outcome =
        garnet_me_decide_frame_outcome((int32_t)result, (int32_t)VK_SUCCESS, tuResult.hasOutput,
                                       doNotOutput ? true : false, state->poisoned);
    if (outcome.meError == GARNET_ME_OK) state->av1 = pendingAv1;

    const VkExtent2D codedSnapshot = state->coded;
    pthread_mutex_unlock(&state->frameLock);
    NSError *err = outcome.meError == GARNET_ME_OK ? nil : make_me_error(outcome.meError, @"AV1 decode failed");
    if (outcome.meError != GARNET_ME_OK)
        log_decode_failure("av01", result, inspected, codedSnapshot, summary.sequenceExtent, sampleBytes,
                           summary.requiresSessionResize, outcome.meError);
    const MEDecodeFrameStatus status = outcome.dropped ? MEDecodeFrameFrameDropped : MEDecodeFrameNoStatus;
    completionHandler(outcome.emitBuffer ? buffer : NULL, status, err);
    if (buffer) CVPixelBufferRelease(buffer);
}

- (void)decodeVP9Sample:(CMSampleBufferRef)sampleBuffer
                 format:(CMFormatDescriptionRef)format
            doNotOutput:(BOOL)doNotOutput
      completionHandler:(GarnetMECompletionBlock)completionHandler {
    struct garnet_me_state *state = _state;
    const struct garnet_video_device *device = &state->owner.handles;
    const uint64_t budgetNs = me_sample_budget_ns(sampleBuffer);

    if (!wait_me_ring_slot_locked(state, false)) {
        pthread_mutex_unlock(&state->frameLock);
        completionHandler(NULL, MEDecodeFrameNoStatus, make_me_error(GARNET_ME_ERR_INTERNAL, @"Decoder session poisoned"));
        return;
    }

    const size_t rawLength = garnet_vt_sample_length(sampleBuffer);
    size_t sampleBytes = 0;
    struct garnet_vt_vp9_tu_result summary = { .outputSlot = -1 };
    bool inspected = false;
    state->stepFlushed = false;
    VkResult result = ensure_vp9_sample_buffer(state, rawLength);
    if (result == VK_SUCCESS)
        result = garnet_vt_copy_vp9_sample(sampleBuffer, state->vp9Sample, state->vp9SampleCapacity, &sampleBytes);
    if (result == VK_SUCCESS) {
        result = garnet_vt_inspect_vp9_tu(state->vp9Sample, sampleBytes, state->coded, state->video.bitDepth,
                                          state->video.fullRange, &state->vp9, &summary);
        if (result == VK_SUCCESS) inspected = true;
    }
    if (result == VK_SUCCESS && me_has_inflight_vp9_conflict(state, &summary)) {
        if (!wait_me_ring_slot_locked(state, true)) {
            pthread_mutex_unlock(&state->frameLock);
            completionHandler(NULL, MEDecodeFrameNoStatus, make_me_error(GARNET_ME_ERR_INTERNAL, @"Decoder session poisoned"));
            return;
        }
    }
    if (result == VK_SUCCESS && summary.requiresSessionResize) {
        if (!garnet_me_dimensions_valid((int32_t)summary.maxFrameExtent.width,
                                        (int32_t)summary.maxFrameExtent.height)) {
            result = VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        } else {
            result = garnet_vt_vp9_resize_session(device, &state->profile, summary.maxFrameExtent,
                                                  state->pixelFormat, &state->video, &state->dpb,
                                                  state->slotImages, &state->outputPool, &state->vp9,
                                                  &state->coded, &state->initializedDpb);
        }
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

    const bool needOutputBuffer = summary.hasOutput && !doNotOutput;
    CVPixelBufferRef buffer = NULL;
    struct garnet_vt_surface surface = {0};
    if (result == VK_SUCCESS && needOutputBuffer) {
        VkExtent2D outExtent = {0};
        if (!garnet_me_resolve_output_extent(summary.outputExtent.width, summary.outputExtent.height,
                                             state->coded.width, state->coded.height,
                                             &outExtent.width, &outExtent.height) ||
            ![self ensurePixelBufferExtent:outExtent]) {
            result = VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        } else {
            NSError *allocErr = nil;
            buffer = [self.pixelBufferManager createPixelBufferAndReturnError:&allocErr];
            if (!buffer) {
                if (garnet_vt_vp9_failure_mutates_dpb(&summary, inspected, false))
                    garnet_vt_vp9_dpb_reset(&state->vp9);
                pthread_mutex_unlock(&state->frameLock);
                completionHandler(NULL, MEDecodeFrameNoStatus,
                                  allocErr ?: make_me_error(GARNET_ME_ERR_ALLOCATION, @"Pixel buffer allocation failed"));
                return;
            }
            if (!garnet_vt_describe_iosurface(CVPixelBufferGetIOSurface(buffer), &surface) ||
                surface.layout.width != outExtent.width || surface.layout.height != outExtent.height)
                result = VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
    }

    struct garnet_vt_ring_slot *slot = NULL;
    struct garnet_vt_vp9_dpb pendingVp9 = {0};
    struct garnet_vt_vp9_tu_result tuResult = { .outputSlot = -1 };
    struct garnet_vt_optimal_image *downloadImg = NULL;

    if (result == VK_SUCCESS && (summary.decodeCount || needOutputBuffer)) {
        result = garnet_vt_ring_begin_free_slot(device, &state->ring, summary.decodeCount != 0, needOutputBuffer, &slot);
        if (result == VK_SUCCESS && summary.decodeCount) {
            result = garnet_vt_ring_ensure_bitstream(device, &state->video, &state->profile.info, slot,
                                                     sampleBytes + state->video.bitstreamSizeAlignment,
                                                     GARNET_ME_MAX_SAMPLE_BYTES);
        }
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
        if (result == VK_SUCCESS && needOutputBuffer && tuResult.hasOutput) {
            VkExtent2D recordedExtent = {0};
            if (!garnet_me_resolve_output_extent(tuResult.outputExtent.width, tuResult.outputExtent.height,
                                                 state->coded.width, state->coded.height,
                                                 &recordedExtent.width, &recordedExtent.height) ||
                surface.layout.width != recordedExtent.width || surface.layout.height != recordedExtent.height) {
                result = VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
            } else {
                downloadImg = tuResult.outputSlot >= 0 ? &state->slotImages[tuResult.outputSlot] : scratchOutput;
                result = garnet_vt_prepare_optimal_download(device, &state->imports, downloadImg, &surface,
                                                            slot->transferCmd, downloadImg->layout, &slot->picture);
                if (result == VK_SUCCESS) {
                    slot->downloadImage = downloadImg->image;
                    slot->usedStaging = slot->picture.frame.transfers.usesStaging;
                }
            }
        }
        const bool hasTransfer = slot && slot->picture.frame.transfers.count != 0;
        if (result == VK_SUCCESS && (tuResult.decodeCount || hasTransfer)) {
            if (tuResult.decodeCount) state->initializedDpb = true;
            garnet_vt_vp9_dpb_copy(&state->vp9, &pendingVp9);
            if (buffer) apply_color_attachments(state, format, buffer);
            result = garnet_vt_ring_submit_slot(device, &state->ring, slot, tuResult.decodeCount != 0,
                                                hasTransfer, budgetNs, tuResult.outputSlot,
                                                tuResult.dpbWrittenMask, NULL);
            if (result == VK_SUCCESS) {
                if (downloadImg) downloadImg->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                state->pendingFrames[slot->index] = (struct pending_me_frame){
                    .active = true,
                    .completionBlock = CFBridgingRetain([completionHandler copy]),
                    .buffer = buffer,
                    .hasOutput = tuResult.hasOutput,
                    .doNotOutput = doNotOutput ? true : false,
                };
                ++state->pendingAsyncTasks;
                me_state_retain(state);
                dispatch_queue_t q = _retireQueue;
                pthread_mutex_unlock(&state->frameLock);
                dispatch_async(q, ^{ me_retire_one_async(state); });
                return;
            }
            state->poisoned = true;
            clear_me_dpb_slot(state, tuResult.outputSlot, tuResult.dpbWrittenMask);
            if (slot->state == GARNET_VT_SLOT_WEDGED) {
                quarantine_me_pixel(state, slot->index, buffer);
                buffer = NULL;
            } else {
                garnet_vt_ring_abort_slot(&state->ring, &state->imports, slot);
            }
        } else if (slot) {
            garnet_vt_ring_abort_slot(&state->ring, &state->imports, slot);
        }
    } else if (result == VK_SUCCESS) {
        garnet_vt_vp9_dpb_copy(&pendingVp9, &state->vp9);
        tuResult = summary;
    }
    if (result != VK_SUCCESS && !state->poisoned &&
        garnet_vt_vp9_failure_mutates_dpb(&summary, inspected, state->stepFlushed)) {
        garnet_vt_vp9_dpb_reset(&state->vp9);
    }

    const struct garnet_me_frame_outcome outcome =
        garnet_me_decide_frame_outcome((int32_t)result, (int32_t)VK_SUCCESS, tuResult.hasOutput,
                                       doNotOutput ? true : false, state->poisoned);
    if (outcome.meError == GARNET_ME_OK) garnet_vt_vp9_dpb_copy(&state->vp9, &pendingVp9);

    const VkExtent2D codedSnapshot = state->coded;
    pthread_mutex_unlock(&state->frameLock);
    NSError *err = outcome.meError == GARNET_ME_OK ? nil : make_me_error(outcome.meError, @"VP9 decode failed");
    if (outcome.meError != GARNET_ME_OK)
        log_decode_failure("vp09", result, inspected, codedSnapshot, summary.maxFrameExtent, sampleBytes,
                           summary.requiresSessionResize, outcome.meError);
    const MEDecodeFrameStatus status = outcome.dropped ? MEDecodeFrameFrameDropped : MEDecodeFrameNoStatus;
    completionHandler(outcome.emitBuffer ? buffer : NULL, status, err);
    if (buffer) CVPixelBufferRelease(buffer);
}

- (void)decodeFrameFromSampleBuffer:(CMSampleBufferRef)sampleBuffer
                            options:(MEDecodeFrameOptions *)options
                  completionHandler:(void (^)(CVImageBufferRef _Nullable imageBuffer,
                                              MEDecodeFrameStatus decodeStatus,
                                              NSError * _Nullable error))completionHandler {
    if (!completionHandler) return;
    CMFormatDescriptionRef format = sampleBuffer ? CMSampleBufferGetFormatDescription(sampleBuffer) : NULL;
    if (!_state || !sampleBuffer || !format || !CMFormatDescriptionEqual(_state->format, format)) {
        completionHandler(NULL, MEDecodeFrameNoStatus, make_me_error(GARNET_ME_ERR_INVALID_PARAM, @"Invalid sample buffer or format"));
        return;
    }

    const char *disabled = getenv("GARNET_NO_VT");
    if (disabled && strcmp(disabled, "1") == 0) {
        completionHandler(NULL, MEDecodeFrameNoStatus, make_me_error(GARNET_ME_ERR_INTERNAL, @"Garnet video disabled"));
        return;
    }

    pthread_mutex_lock(&_state->frameLock);
    if (_state->poisoned || _state->invalidated) {
        pthread_mutex_unlock(&_state->frameLock);
        completionHandler(NULL, MEDecodeFrameNoStatus, make_me_error(GARNET_ME_ERR_INTERNAL, @"Decoder session poisoned after GPU fault"));
        return;
    }

    const BOOL doNotOutput = options ? options.doNotOutputFrame : NO;
    if (_state->formatKey.codec == GARNET_ME_CODEC_AV1) {
        [self decodeAV1Sample:sampleBuffer format:format doNotOutput:doNotOutput completionHandler:completionHandler];
    } else {
        [self decodeVP9Sample:sampleBuffer format:format doNotOutput:doNotOutput completionHandler:completionHandler];
    }
}

@end

@interface GarnetMediaExtFactory : NSObject <MEVideoDecoderExtension>
@end

@implementation GarnetMediaExtFactory

- (instancetype)init {
    return [super init];
}

- (id<MEVideoDecoder> _Nullable)videoDecoderWithCodecType:(CMVideoCodecType)codecType
                                   videoFormatDescription:(CMVideoFormatDescriptionRef)videoFormatDescription
                               videoDecoderSpecifications:(NSDictionary<NSString *, id> *)videoDecoderSpecifications
                       extensionDecoderPixelBufferManager:(MEVideoDecoderPixelBufferManager *)extensionDecoderPixelBufferManager
                                                    error:(NSError *__autoreleasing _Nullable * _Nullable)error {
    (void)videoDecoderSpecifications;
    if (!videoFormatDescription || !extensionDecoderPixelBufferManager) {
        if (error) *error = make_me_error(GARNET_ME_ERR_INVALID_PARAM, @"Missing format description or pixel buffer manager");
        return nil;
    }
    return [[GarnetMediaExtDecoder alloc] initWithCodecType:codecType
                                          formatDescription:videoFormatDescription
                                         pixelBufferManager:extensionDecoderPixelBufferManager
                                                      error:error];
}

@end

int main(int argc, const char *argv[]) {
    return NSExtensionMain(argc, argv);
}
