#include "garnet_va_gva_bridge.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__
#include <mach/mach.h>
#include <stdio.h>
#endif

#define GARNET_AVD_MAX_ENGINES       2u
#define GARNET_AVD_MAX_CAP_ENTRIES   8u
#define GARNET_AVD_MAX_POOLS         3u
#define GARNET_AVD_MAX_SURF_POOLS    2u
#define GARNET_AVD_MAX_CONTEXTS      32u
#define GARNET_AVD_MAX_TOKENS        64u
#define GARNET_AVD_CAP_BANDWIDTH_BPS 1000000000ull
#define GARNET_AVD_GFX_BANDWIDTH_BPS 0x500000000ull

struct garnet_avd_pool_slot {
    bool active;
    uint32_t poolType;
    uint32_t bufferSize;
    uint32_t bufferCount;
    void *buffers[GARNET_AVD_POOL_MAX_BUFFERS];
};

struct garnet_avd_surf_pool_slot {
    bool active;
    uint32_t poolType;
    uint32_t width;
    uint32_t height;
    uint32_t surfaceCount;
    size_t bufferBytes;
    void *buffers[GARNET_AVD_POOL_MAX_BUFFERS];
};

struct garnet_avd_media_ctx {
    bool active;
    enum garnet_avd_route route;
    uint32_t width;
    uint32_t height;
    uint32_t bitDepth;
    uint32_t srcFourCC;
    uint32_t dstFourCC;
    void *backendCtx;
    pthread_t ownerThread;
    bool hasOwnerThread;
    struct garnet_avd_pool_slot bufPools[GARNET_AVD_MAX_POOLS];
};

struct garnet_avd_cmd_token {
    bool active;
    bool querying;
    uint64_t fence;
    enum garnet_avd_route route;
};

struct garnet_avd_private {
    struct garnet_va_gva_backend backend;
    uint32_t service;
    uint32_t rendererId;
    bool allowEncode;
    pthread_mutex_t devLock;
    uint32_t activeDeviceRefs;
    void *backendDev;

    struct garnet_avd_engine_info engines[GARNET_AVD_MAX_ENGINES];
    const struct garnet_avd_engine_info *enginePtrs[GARNET_AVD_MAX_ENGINES];
    struct garnet_avd_media_function_cap funcCaps[GARNET_AVD_MAX_CAP_ENTRIES];
    const struct garnet_avd_media_function_cap *funcPtrs[GARNET_AVD_MAX_CAP_ENTRIES];
    struct garnet_avd_device_caps_table capsTable;
};

struct garnet_avd_data_path {
    struct garnet_avd_private *owner;
    pthread_mutex_t dpLock;
    pthread_cond_t dpCond;
    uint32_t activeSubmits;
    uint32_t activeSyncOps;
    struct garnet_avd_pool_slot sharedBufPools[GARNET_AVD_MAX_POOLS];
    struct garnet_avd_surf_pool_slot surfPools[GARNET_AVD_MAX_SURF_POOLS];
    struct garnet_avd_media_ctx contexts[GARNET_AVD_MAX_CONTEXTS];
    struct garnet_avd_cmd_token tokens[GARNET_AVD_MAX_TOKENS];
    uint32_t nextTokenSlot;
    bool destroying;
};

/* Wait until no unlocked backend submission or completion query is in flight. Caller holds dpLock. */
static void dp_wait_idle_locked(struct garnet_avd_data_path *dp) {
    while (dp->activeSubmits > 0u || dp->activeSyncOps > 0u) {
        pthread_cond_wait(&dp->dpCond, &dp->dpLock);
    }
}

static void dp_wait_submits_locked(struct garnet_avd_data_path *dp) {
    while (dp->activeSubmits > 0u) {
        pthread_cond_wait(&dp->dpCond, &dp->dpLock);
    }
}

static struct garnet_va_gva_backend g_override_backend;
static bool g_has_override_backend = false;
static garnet_avd_safe_read_fn g_safe_read_hook = NULL;
static void *g_safe_read_hook_ctx = NULL;
static garnet_avd_safe_write_fn g_safe_write_hook = NULL;
static void *g_safe_write_hook_ctx = NULL;

void garnet_va_gva_set_backend(const struct garnet_va_gva_backend *backend) {
    if (backend) {
        g_override_backend = *backend;
        g_has_override_backend = true;
    } else {
        memset(&g_override_backend, 0, sizeof(g_override_backend));
        g_has_override_backend = false;
    }
}

void garnet_va_gva_set_safe_read_hook(garnet_avd_safe_read_fn fn, void *userCtx) {
    g_safe_read_hook = fn;
    g_safe_read_hook_ctx = fn ? userCtx : NULL;
}

void garnet_va_gva_set_safe_write_hook(garnet_avd_safe_write_fn fn, void *userCtx) {
    g_safe_write_hook = fn;
    g_safe_write_hook_ctx = fn ? userCtx : NULL;
}

bool garnet_avd_safe_read(const void *src, void *dst, size_t len) {
    if (!dst) return false;
    if (len == 0u) return true;
    if (!src || len > GARNET_AVD_SAFE_READ_MAX_BYTES) {
        if (len <= GARNET_AVD_SAFE_READ_MAX_BYTES) memset(dst, 0, len);
        return false;
    }
    const uintptr_t addr = (uintptr_t)src;
    if (addr < 4096u || len > (size_t)(UINTPTR_MAX - addr)) {
        memset(dst, 0, len);
        return false;
    }
    if (g_safe_read_hook) {
        if (!g_safe_read_hook(g_safe_read_hook_ctx, src, dst, len)) {
            memset(dst, 0, len);
            return false;
        }
        return true;
    }
#ifdef __APPLE__
    vm_size_t outSize = 0;
    const kern_return_t kr = vm_read_overwrite(mach_task_self(),
                                               (vm_address_t)addr,
                                               (vm_size_t)len,
                                               (vm_address_t)(uintptr_t)dst,
                                               &outSize);
    if (kr != KERN_SUCCESS || outSize != (vm_size_t)len) {
        memset(dst, 0, len);
        return false;
    }
    return true;
#else
    memcpy(dst, src, len);
    return true;
#endif
}

bool garnet_avd_safe_write(void *dst, const void *src, size_t len) {
    if (!src) return false;
    if (len == 0u) return true;
    if (!dst || len > GARNET_AVD_SAFE_READ_MAX_BYTES) return false;
    const uintptr_t addr = (uintptr_t)dst;
    if (addr < 4096u || len > (size_t)(UINTPTR_MAX - addr)) return false;
    if (g_safe_write_hook) {
        return g_safe_write_hook(g_safe_write_hook_ctx, dst, src, len);
    }
#ifdef __APPLE__
    const kern_return_t kr = vm_write(mach_task_self(),
                                      (vm_address_t)addr,
                                      (vm_offset_t)(uintptr_t)src,
                                      (mach_msg_type_number_t)len);
    return (kr == KERN_SUCCESS);
#else
    memcpy(dst, src, len);
    return true;
#endif
}

bool garnet_avd_safe_read_at(const void *base, size_t offset, void *dst, size_t len) {
    if (!dst) return false;
    if (len == 0u) return true;
    if (!base) {
        if (len <= GARNET_AVD_SAFE_READ_MAX_BYTES) memset(dst, 0, len);
        return false;
    }
    const uintptr_t baseAddr = (uintptr_t)base;
    if (offset > (size_t)(UINTPTR_MAX - baseAddr)) {
        if (len <= GARNET_AVD_SAFE_READ_MAX_BYTES) memset(dst, 0, len);
        return false;
    }
    return garnet_avd_safe_read((const void *)(baseAddr + offset), dst, len);
}

int32_t garnet_avd_safe_read_slice_table(const void *tablePtr,
                                         uint32_t sliceCount,
                                         size_t entryBytes,
                                         void *outBuf,
                                         size_t outCapBytes) {
    if (!outBuf || entryBytes == 0u || entryBytes > 4096u) return GARNET_AVD_ERR_BAD_PARAM;
    if (sliceCount == 0u || sliceCount > GARNET_AVD_MAX_SLICES) return GARNET_AVD_ERR_BAD_PARAM;
    const uint64_t totalBytes = (uint64_t)sliceCount * (uint64_t)entryBytes;
    if (totalBytes == 0ull || totalBytes > (uint64_t)outCapBytes ||
        totalBytes > (uint64_t)GARNET_AVD_SAFE_READ_MAX_BYTES) {
        return GARNET_AVD_ERR_BAD_PARAM;
    }
    if (!garnet_avd_safe_read(tablePtr, outBuf, (size_t)totalBytes)) {
        return GARNET_AVD_ERR_BAD_PARAM;
    }
    return GARNET_AVD_OK;
}

static bool route_is_decode(enum garnet_avd_route route) {
    return route == GARNET_AVD_ROUTE_H264_DECODE || route == GARNET_AVD_ROUTE_HEVC_DECODE;
}

/* Default non-macOS backend fails closed unless tests attach a mock. */
#ifndef __APPLE__
static bool garnet_default_probe(void *userCtx,
                                 uint32_t service,
                                 struct garnet_gva_probe_state *outState,
                                 uint32_t *outRendererId,
                                 bool *outAllowEncode) {
    (void)userCtx;
    (void)service;
    if (outState) memset(outState, 0, sizeof(*outState));
    if (outRendererId) *outRendererId = 0u;
    if (outAllowEncode) *outAllowEncode = false;
    return false;
}

static struct garnet_va_gva_backend garnet_active_backend(void) {
    if (g_has_override_backend) return g_override_backend;
    struct garnet_va_gva_backend b;
    memset(&b, 0, sizeof(b));
    b.probe = garnet_default_probe;
    return b;
}
#else
static struct garnet_va_gva_backend garnet_active_backend(void) {
    if (g_has_override_backend) return g_override_backend;
    return garnet_va_gva_apple_backend();
}
#endif

static bool align_up_u32_checked(uint32_t value, uint32_t alignment, uint32_t *out) {
    if (alignment == 0u || (alignment & (alignment - 1u)) != 0u || !out) return false;
    const uint32_t rem = value & (alignment - 1u);
    if (rem == 0u) {
        *out = value;
        return true;
    }
    const uint32_t pad = alignment - rem;
    if (value > UINT32_MAX - pad) return false;
    *out = value + pad;
    return true;
}

static struct garnet_avd_media_ctx *lookup_ctx_slot(struct garnet_avd_data_path *dp, void *handle) {
    if (!dp || !handle) return NULL;
    const uintptr_t base = (uintptr_t)&dp->contexts[0];
    const uintptr_t addr = (uintptr_t)handle;
    if (addr < base) return NULL;
    const uintptr_t diff = addr - base;
    if (diff >= sizeof(dp->contexts) || (diff % sizeof(dp->contexts[0])) != 0u) return NULL;
    return &dp->contexts[diff / sizeof(dp->contexts[0])];
}

static struct garnet_avd_cmd_token *lookup_token_slot(struct garnet_avd_data_path *dp, void *handle) {
    if (!dp || !handle) return NULL;
    const uintptr_t base = (uintptr_t)&dp->tokens[0];
    const uintptr_t addr = (uintptr_t)handle;
    if (addr < base) return NULL;
    const uintptr_t diff = addr - base;
    if (diff >= sizeof(dp->tokens) || (diff % sizeof(dp->tokens[0])) != 0u) return NULL;
    return &dp->tokens[diff / sizeof(dp->tokens[0])];
}

static uint32_t count_free_token_slots(const struct garnet_avd_data_path *dp) {
    uint32_t freeSlots = 0u;
    for (uint32_t i = 0u; i < GARNET_AVD_MAX_TOKENS; ++i) {
        if (!dp->tokens[i].active) ++freeSlots;
    }
    return freeSlots;
}

static struct garnet_avd_cmd_token *alloc_token_slot(struct garnet_avd_data_path *dp) {
    for (uint32_t step = 0u; step < GARNET_AVD_MAX_TOKENS; ++step) {
        const uint32_t idx = (dp->nextTokenSlot + step) % GARNET_AVD_MAX_TOKENS;
        if (!dp->tokens[idx].active) {
            dp->nextTokenSlot = (idx + 1u) % GARNET_AVD_MAX_TOKENS;
            return &dp->tokens[idx];
        }
    }
    return NULL;
}

static bool validate_context_params(const struct garnet_avd_context_config *cfg,
                                    enum garnet_avd_route route,
                                    uint32_t *outWidth,
                                    uint32_t *outHeight,
                                    uint32_t *outBitDepth) {
    const struct garnet_avd_context_config *eff = cfg;
    enum garnet_avd_route capsRoute = route;
    if (route == GARNET_AVD_ROUTE_CLEAR_CHAIN) {
        if (!cfg->chainedNext) return false;
        capsRoute = garnet_avd_classify_route(cfg->chainedNext->domain, cfg->chainedNext->functionBit, false);
        if (cfg->width == 0u && cfg->height == 0u) eff = cfg->chainedNext;
    }

    struct garnet_avd_codec_caps caps;
    if (!garnet_avd_codec_caps_for_route(capsRoute, &caps)) return false;

    const uint32_t width = eff->width;
    const uint32_t height = eff->height;
    if (width < caps.minWidth || height < caps.minHeight ||
        width > caps.maxWidth || height > caps.maxHeight) {
        return false;
    }
    if (((width | height) & 1u) != 0u) return false;

    /*
     * AppleGVA passes engineId / profile-mode enum in param0 (3 or 5 selects
     * 10-bit on AMD VCN; 0/1/2/4/8 select 8-bit). Explicit 10 or a 10-bit
     * pixel fourcc also selects 10-bit and is gated against caps.maxBitDepth.
     */
    uint32_t bitDepth = 8u;
    if (eff->param0 == 3u || eff->param0 == 5u || eff->param0 == 10u) {
        bitDepth = 10u;
    }
    if (route == GARNET_AVD_ROUTE_H264_DECODE || route == GARNET_AVD_ROUTE_HEVC_DECODE) {
        if (cfg->srcFourCC != 0u && cfg->srcFourCC != GARNET_AVD_FOURCC_RAWB) return false;
        if (cfg->dstFourCC != 0u) {
            uint32_t dstBits = 0u;
            if (!garnet_avd_pixel_format_bit_depth(cfg->dstFourCC, &dstBits) || dstBits > caps.maxBitDepth) {
                return false;
            }
            if (dstBits > bitDepth) bitDepth = dstBits;
        }
    } else if (route == GARNET_AVD_ROUTE_H264_ENCODE || route == GARNET_AVD_ROUTE_HEVC_ENCODE) {
        if (cfg->srcFourCC != 0u) {
            uint32_t srcBits = 0u;
            if (!garnet_avd_pixel_format_bit_depth(cfg->srcFourCC, &srcBits) || srcBits > caps.maxBitDepth) {
                return false;
            }
            if (srcBits > bitDepth) bitDepth = srcBits;
        }
        if (cfg->dstFourCC != 0u && cfg->dstFourCC != GARNET_AVD_FOURCC_RAWB) return false;
    } else if (route == GARNET_AVD_ROUTE_NV12_POSTPROC) {
        if (cfg->srcFourCC != 0u && !garnet_avd_pixel_format_bit_depth(cfg->srcFourCC, NULL)) return false;
        if (cfg->dstFourCC != 0u && !garnet_avd_pixel_format_bit_depth(cfg->dstFourCC, NULL)) return false;
    } else if (route == GARNET_AVD_ROUTE_CLEAR_CHAIN) {
        if (cfg->srcFourCC != 0u && cfg->srcFourCC != GARNET_AVD_FOURCC_RAWB) return false;
        if (cfg->dstFourCC != 0u && cfg->dstFourCC != GARNET_AVD_FOURCC_RAWB) return false;
    }
    if (bitDepth > caps.maxBitDepth) return false;

    if (outWidth) *outWidth = width;
    if (outHeight) *outHeight = height;
    if (outBitDepth) *outBitDepth = bitDepth;
    return true;
}

static void set_cap_formats(struct garnet_avd_media_function_cap *cap,
                            const uint32_t *inputs,
                            uint32_t inputCount,
                            const uint32_t *outputs,
                            uint32_t outputCount) {
    cap->inputFormatCount = inputCount;
    for (uint32_t i = 0u; i < inputCount && i < GARNET_AVD_FORMAT_SLOTS; ++i) {
        cap->inputs[i].fourcc = inputs[i];
        cap->inputs[i].flags = 1u;
    }
    cap->outputFormatCount = outputCount;
    for (uint32_t i = 0u; i < outputCount && i < GARNET_AVD_FORMAT_SLOTS; ++i) {
        cap->outputs[i].fourcc = outputs[i];
        cap->outputs[i].flags = 1u;
    }
}

static void init_caps_table(struct garnet_avd_private *priv) {
    /* VCN0 engine + graphics engine matching AMDRadeonVADriver2 discovery table. */
    priv->engines[0].engineId = 4u;
    memcpy(priv->engines[0].name, "vcn0 engine", 12u);
    priv->engines[0].bandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    priv->enginePtrs[0] = &priv->engines[0];

    priv->engines[1].engineId = 1u;
    memcpy(priv->engines[1].name, "graphics engine", 16u);
    priv->engines[1].bandwidth = GARNET_AVD_GFX_BANDWIDTH_BPS;
    priv->enginePtrs[1] = &priv->engines[1];

    const uint32_t fmtRawb[1] = { GARNET_AVD_FOURCC_RAWB };
    const uint32_t fmtNv12[1] = { GARNET_AVD_FOURCC_NV12 };
    const uint32_t fmtHevcOut[4] = {
        GARNET_AVD_FOURCC_NV12,
        GARNET_AVD_FOURCC_X420,
        GARNET_AVD_FOURCC_420F,
        GARNET_AVD_FOURCC_XF20,
    };

    uint32_t n = 0u;

    /* VCN post-processing output stage chained from decode entries. */
    struct garnet_avd_media_function_cap *pp = &priv->funcCaps[n];
    pp->domain = GARNET_AVD_DOMAIN_POSTPROC;
    pp->functionBit = GARNET_AVD_PP_OUTPUT;
    pp->engineId = 4u;
    pp->maxBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    pp->availBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    set_cap_formats(pp, fmtNv12, 1u, fmtNv12, 1u);
    pp->chainedNext = NULL;
    priv->funcPtrs[n++] = pp;

    /* Graphics engine post-proc entry (domain=0x02, subtype=0x10, engineId=1). */
    struct garnet_avd_media_function_cap *gfxPp = &priv->funcCaps[n];
    gfxPp->domain = GARNET_AVD_DOMAIN_GFX_POSTPROC;
    gfxPp->functionBit = GARNET_AVD_GFX_PP_CONVERT;
    gfxPp->engineId = 1u;
    gfxPp->maxBandwidth = GARNET_AVD_GFX_BANDWIDTH_BPS;
    gfxPp->availBandwidth = GARNET_AVD_GFX_BANDWIDTH_BPS;
    set_cap_formats(gfxPp, fmtNv12, 1u, fmtNv12, 1u);
    gfxPp->chainedNext = NULL;
    priv->funcPtrs[n++] = gfxPp;

    /* H.264 decode */
    struct garnet_avd_media_function_cap *h264Dec = &priv->funcCaps[n];
    h264Dec->domain = GARNET_AVD_DOMAIN_DECODE;
    h264Dec->functionBit = GARNET_AVD_DEC_H264;
    h264Dec->engineId = 4u;
    h264Dec->maxBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    h264Dec->availBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    set_cap_formats(h264Dec, fmtRawb, 1u, fmtNv12, 1u);
    h264Dec->chainedNext = pp;
    priv->funcPtrs[n++] = h264Dec;

    /* HEVC decode (AppleGVA expects NULL chainedNext; IOSurfaceRef lives on decode codecParams). */
    struct garnet_avd_media_function_cap *hevcDec = &priv->funcCaps[n];
    hevcDec->domain = GARNET_AVD_DOMAIN_DECODE;
    hevcDec->functionBit = GARNET_AVD_DEC_HEVC;
    hevcDec->engineId = 4u;
    hevcDec->maxBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    hevcDec->availBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    set_cap_formats(hevcDec, fmtRawb, 1u, fmtHevcOut, 4u);
    hevcDec->chainedNext = NULL;
    priv->funcPtrs[n++] = hevcDec;

    /* AppleGVA discovery chain records (domain=0x80, subtype=1, rawb -> rawb). */
    struct garnet_avd_media_function_cap *h264Chain = &priv->funcCaps[n];
    h264Chain->domain = GARNET_AVD_DOMAIN_CHAIN;
    h264Chain->functionBit = GARNET_AVD_CHAIN_CLEAR;
    h264Chain->engineId = 4u;
    h264Chain->maxBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    h264Chain->availBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    set_cap_formats(h264Chain, fmtRawb, 1u, fmtRawb, 1u);
    h264Chain->chainedNext = h264Dec;
    priv->funcPtrs[n++] = h264Chain;

    struct garnet_avd_media_function_cap *hevcChain = &priv->funcCaps[n];
    hevcChain->domain = GARNET_AVD_DOMAIN_CHAIN;
    hevcChain->functionBit = GARNET_AVD_CHAIN_CLEAR;
    hevcChain->engineId = 4u;
    hevcChain->maxBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    hevcChain->availBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    set_cap_formats(hevcChain, fmtRawb, 1u, fmtRawb, 1u);
    hevcChain->chainedNext = hevcDec;
    priv->funcPtrs[n++] = hevcChain;

    if (priv->allowEncode) {
        const uint32_t fmtH264EncIn[2] = {
            GARNET_AVD_FOURCC_NV12,
            GARNET_AVD_FOURCC_420F,
        };
        const uint32_t fmtHevcEncIn[4] = {
            GARNET_AVD_FOURCC_NV12,
            GARNET_AVD_FOURCC_420F,
            GARNET_AVD_FOURCC_X420,
            GARNET_AVD_FOURCC_XF20,
        };
        struct garnet_avd_media_function_cap *h264Enc = &priv->funcCaps[n];
        h264Enc->domain = GARNET_AVD_DOMAIN_ENCODE;
        h264Enc->functionBit = GARNET_AVD_ENC_H264;
        h264Enc->engineId = 4u;
        h264Enc->maxBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
        h264Enc->availBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
        set_cap_formats(h264Enc, fmtH264EncIn, 2u, fmtRawb, 1u);
        h264Enc->chainedNext = NULL;
        priv->funcPtrs[n++] = h264Enc;

        struct garnet_avd_media_function_cap *hevcEnc = &priv->funcCaps[n];
        hevcEnc->domain = GARNET_AVD_DOMAIN_ENCODE;
        hevcEnc->functionBit = GARNET_AVD_ENC_HEVC;
        hevcEnc->engineId = 4u;
        hevcEnc->maxBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
        hevcEnc->availBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
        set_cap_formats(hevcEnc, fmtHevcEncIn, 4u, fmtRawb, 1u);
        hevcEnc->chainedNext = NULL;
        priv->funcPtrs[n++] = hevcEnc;
    }

    priv->capsTable.engineCount = GARNET_AVD_MAX_ENGINES;
    priv->capsTable.engines = priv->enginePtrs;
    priv->capsTable.functionCount = n;
    priv->capsTable.functions = priv->funcPtrs;
}

static int pool_index_for_type(uint32_t poolType) {
    if (poolType == GARNET_AVD_BUFPOOL_PRIMARY) return 0;
    if (poolType == GARNET_AVD_BUFPOOL_SECONDARY) return 1;
    if (poolType == GARNET_AVD_BUFPOOL_AUX) return 2;
    return -1;
}

static int surf_pool_index_for_type(uint32_t poolType) {
    if (poolType == GARNET_AVD_SURFPOOL_MAIN) return 0;
    if (poolType == GARNET_AVD_SURFPOOL_ALT) return 1;
    return -1;
}

static void release_buffer_pool_slot(struct garnet_avd_pool_slot *slot) {
    for (uint32_t i = 0u; i < slot->bufferCount && i < GARNET_AVD_POOL_MAX_BUFFERS; ++i) {
        free(slot->buffers[i]);
        slot->buffers[i] = NULL;
    }
    slot->active = false;
    slot->bufferSize = 0u;
    slot->bufferCount = 0u;
}

static void release_surf_pool_slot(struct garnet_avd_surf_pool_slot *slot) {
    for (uint32_t i = 0u; i < slot->surfaceCount && i < GARNET_AVD_POOL_MAX_BUFFERS; ++i) {
        free(slot->buffers[i]);
        slot->buffers[i] = NULL;
    }
    slot->active = false;
    slot->width = 0u;
    slot->height = 0u;
    slot->surfaceCount = 0u;
    slot->bufferBytes = 0u;
}

static bool route_is_primary_codec(enum garnet_avd_route route) {
    return route == GARNET_AVD_ROUTE_H264_DECODE ||
           route == GARNET_AVD_ROUTE_HEVC_DECODE ||
           route == GARNET_AVD_ROUTE_H264_ENCODE ||
           route == GARNET_AVD_ROUTE_HEVC_ENCODE;
}

static void release_context_pools(struct garnet_avd_media_ctx *ctx) {
    for (uint32_t i = 0u; i < GARNET_AVD_MAX_POOLS; ++i) {
        release_buffer_pool_slot(&ctx->bufPools[i]);
    }
}

/*
 * When a thread owns a single active primary codec context on a shared data
 * path (such as concurrent HEIC tile decodes), isolate its buffer pool inside
 * that context so sibling contexts never overwrite or free it.
 */
static struct garnet_avd_media_ctx *find_thread_pool_owner_locked(struct garnet_avd_data_path *dp) {
    struct garnet_avd_media_ctx *match = NULL;
    const pthread_t self = pthread_self();
    for (uint32_t i = 0u; i < GARNET_AVD_MAX_CONTEXTS; ++i) {
        struct garnet_avd_media_ctx *ctx = &dp->contexts[i];
        if (!ctx->active || !ctx->hasOwnerThread || !route_is_primary_codec(ctx->route)) continue;
        if (!pthread_equal(ctx->ownerThread, self)) continue;
        if (match) return NULL;
        match = ctx;
    }
    return match;
}

static struct garnet_avd_pool_slot *resolve_pool_for_context_locked(
    struct garnet_avd_data_path *dp,
    struct garnet_avd_media_ctx *ctx,
    int poolSlotIdx) {
    if (poolSlotIdx < 0 || (uint32_t)poolSlotIdx >= GARNET_AVD_MAX_POOLS) return NULL;
    if (ctx && ctx->bufPools[poolSlotIdx].active) return &ctx->bufPools[poolSlotIdx];
    if (dp->sharedBufPools[poolSlotIdx].active) return &dp->sharedBufPools[poolSlotIdx];
    return NULL;
}

/* Reads a word of a record that codecParams points to. A NULL record leaves *out at 0. */
static bool read_param_record_u32(const void *cp, size_t ptrOff, size_t fieldOff, uint32_t *out) {
    const void *record = NULL;
    *out = 0u;
    if (!garnet_avd_safe_read_at(cp, ptrOff, &record, sizeof(record))) return false;
    return !record || garnet_avd_safe_read_at(record, fieldOff, out, sizeof(*out));
}

static int32_t parse_command_params_locked(struct garnet_avd_data_path *dp,
                                           struct garnet_avd_media_ctx *ctx,
                                           enum garnet_avd_route route,
                                           const struct garnet_avd_command *cmd,
                                           struct garnet_va_gva_submit_desc *out) {
    if (out) {
        memset(out, 0, sizeof(*out));
        out->route = route;
        out->backendContext = ctx->backendCtx;
        out->codecParams = cmd->codecParams;
        out->chainedOutput = cmd->chainedOutputCmd;
        out->nalLengthSize = 0u; /* AppleGVA converts AVCC/HVCC to Annex-B in-place. */
    }
    if (!cmd->codecParams) return GARNET_AVD_OK;

    const void *cp = cmd->codecParams;
    if (route == GARNET_AVD_ROUTE_H264_DECODE) {
        const void *picParams = NULL;
        uint32_t poolType = 0u, poolIdx = 0u, sliceCount = 0u;
        const void *slicePtrs = NULL;
        uint32_t tileX = 0u, tileY = 0u;
        if (!garnet_avd_safe_read_at(cp, GARNET_AVD_H264_DEC_PIC_PARAMS_OFF, &picParams, sizeof(picParams)) ||
            !garnet_avd_safe_read_at(cp, GARNET_AVD_H264_DEC_POOL_TYPE_OFF, &poolType, sizeof(poolType)) ||
            !garnet_avd_safe_read_at(cp, GARNET_AVD_H264_DEC_POOL_INDEX_OFF, &poolIdx, sizeof(poolIdx)) ||
            !garnet_avd_safe_read_at(cp, GARNET_AVD_H264_DEC_SLICE_COUNT_OFF, &sliceCount, sizeof(sliceCount)) ||
            !garnet_avd_safe_read_at(cp, GARNET_AVD_H264_DEC_SLICE_PTRS_OFF, &slicePtrs, sizeof(slicePtrs)) ||
            !garnet_avd_safe_read_at(cp, GARNET_AVD_H264_DEC_TILE_X_OFF, &tileX, sizeof(tileX)) ||
            !garnet_avd_safe_read_at(cp, GARNET_AVD_H264_DEC_TILE_Y_OFF, &tileY, sizeof(tileY))) {
            return GARNET_AVD_ERR_BAD_PARAM;
        }
        uint32_t picW = 0u, picH = 0u;
        if (picParams) {
            uint32_t wMbsM1 = 0u, hMbsM1 = 0u, frameMbsOnly = 0u;
            if (!garnet_avd_safe_read_at(picParams, GARNET_AVD_H264_PIC_WIDTH_MBS_OFF, &wMbsM1, sizeof(wMbsM1)) ||
                !garnet_avd_safe_read_at(picParams, GARNET_AVD_H264_PIC_HEIGHT_MBS_OFF, &hMbsM1, sizeof(hMbsM1)) ||
                !garnet_avd_safe_read_at(picParams, GARNET_AVD_H264_PIC_FRAME_MBS_OFF, &frameMbsOnly, sizeof(frameMbsOnly))) {
                return GARNET_AVD_ERR_BAD_PARAM;
            }
            const uint64_t w64 = ((uint64_t)wMbsM1 + 1ull) * 16ull;
            const uint64_t h64 = ((uint64_t)hMbsM1 + 1ull) * 16ull * (frameMbsOnly ? 1ull : 2ull);
            if (w64 > GARNET_AVD_SURFACE_MAX_DIM || h64 > GARNET_AVD_SURFACE_MAX_DIM) {
                return GARNET_AVD_ERR_BAD_PARAM;
            }
            picW = (uint32_t)w64;
            picH = (uint32_t)h64;
        }

        const int pSlot = pool_index_for_type(poolType);
        struct garnet_avd_pool_slot *pool = resolve_pool_for_context_locked(dp, ctx, pSlot);
        if (!pool || poolIdx >= pool->bufferCount) return GARNET_AVD_ERR_BAD_PARAM;

        const void *ptrs[GARNET_AVD_MAX_SLICES];
        if (garnet_avd_safe_read_slice_table(slicePtrs, sliceCount, sizeof(ptrs[0]),
                                             ptrs, sizeof(ptrs)) != GARNET_AVD_OK) {
            return GARNET_AVD_ERR_BAD_PARAM;
        }

        uint32_t sliceOffsets[GARNET_AVD_MAX_SLICES];
        uint32_t sliceSizes[GARNET_AVD_MAX_SLICES];
        uint32_t relOffsets[GARNET_AVD_MAX_SLICES];
        uint32_t baseOff = 0u;
        bool monotonic = true;
        uint64_t totalBytes = 0ull;
        for (uint32_t s = 0u; s < sliceCount; ++s) {
            uint32_t sBytes = 0u, sOff = 0u;
            if (!garnet_avd_safe_read_at(ptrs[s], GARNET_AVD_H264_SLICE_BYTES_OFF, &sBytes, sizeof(sBytes)) ||
                !garnet_avd_safe_read_at(ptrs[s], GARNET_AVD_H264_SLICE_OFFSET_OFF, &sOff, sizeof(sOff))) {
                return GARNET_AVD_ERR_BAD_PARAM;
            }
            if (sBytes == 0u || (uint64_t)sOff >= pool->bufferSize ||
                (uint64_t)sBytes > (uint64_t)pool->bufferSize - (uint64_t)sOff) {
                return GARNET_AVD_ERR_BAD_PARAM;
            }
            if (s == 0u) baseOff = sOff;
            if (sOff < baseOff) monotonic = false;
            sliceOffsets[s] = sOff;
            sliceSizes[s] = sBytes;
            if (sOff >= baseOff) relOffsets[s] = sOff - baseOff;
            totalBytes += (uint64_t)sBytes;
        }
        if (totalBytes == 0ull || totalBytes > (uint64_t)pool->bufferSize ||
            totalBytes > (uint64_t)UINT32_MAX) {
            return GARNET_AVD_ERR_BAD_PARAM;
        }

        void *outSurfRef = NULL;
        if (cmd->chainedOutputCmd && cmd->chainedOutputCmd->codecParams) {
            if (!garnet_avd_safe_read_at(cmd->chainedOutputCmd->codecParams,
                                         GARNET_AVD_PP_OUT_SURFACE_OFF,
                                         &outSurfRef,
                                         sizeof(outSurfRef))) {
                return GARNET_AVD_ERR_BAD_PARAM;
            }
        }

        if (out) {
            out->hasPoolRef = true;
            out->poolType = poolType;
            out->poolIndex = poolIdx;
            out->outputSurfaceRef = outSurfRef;
            out->tileOffsetX = tileX;
            out->tileOffsetY = tileY;
            out->picWidth = picW;
            out->picHeight = picH;
            out->sliceCount = sliceCount;
            if (monotonic) {
                uint64_t maxEnd = 0ull;
                for (uint32_t s = 0u; s < sliceCount; ++s) {
                    const uint64_t end = (uint64_t)sliceOffsets[s] + (uint64_t)sliceSizes[s];
                    if (end > maxEnd) maxEnd = end;
                }
                if (maxEnd <= (uint64_t)baseOff) return GARNET_AVD_ERR_BAD_PARAM;
                out->bitstreamOffset = baseOff;
                out->bitstreamBytes = (uint32_t)(maxEnd - (uint64_t)baseOff);
                out->bitstreamData = (const uint8_t *)pool->buffers[poolIdx] + baseOff;
                memcpy(out->sliceOffsets, relOffsets, sliceCount * sizeof(relOffsets[0]));
            } else {
                uint8_t *owned = (uint8_t *)malloc((size_t)totalBytes);
                if (!owned) return GARNET_AVD_ERR_ALLOC;
                uint32_t cursor = 0u;
                for (uint32_t s = 0u; s < sliceCount; ++s) {
                    memcpy(owned + cursor,
                           (const uint8_t *)pool->buffers[poolIdx] + sliceOffsets[s],
                           sliceSizes[s]);
                    out->sliceOffsets[s] = cursor;
                    cursor += sliceSizes[s];
                }
                out->ownedBitstream = owned;
                out->bitstreamOffset = 0u;
                out->bitstreamBytes = cursor;
                out->bitstreamData = owned;
            }
        }
        return GARNET_AVD_OK;
    }

    if (route == GARNET_AVD_ROUTE_HEVC_DECODE) {
        void *outSurfRef = NULL;
        const void *picParams = NULL;
        uint32_t sliceCount = 0u;
        const void *slicesPtr = NULL;
        uint32_t tileX = 0u, tileY = 0u;
        if (!garnet_avd_safe_read_at(cp, GARNET_AVD_HEVC_DEC_OUT_SURFACE_OFF, &outSurfRef, sizeof(outSurfRef)) ||
            !garnet_avd_safe_read_at(cp, GARNET_AVD_HEVC_DEC_PIC_PARAMS_OFF, &picParams, sizeof(picParams)) ||
            !garnet_avd_safe_read_at(cp, GARNET_AVD_HEVC_DEC_SLICE_COUNT_OFF, &sliceCount, sizeof(sliceCount)) ||
            !garnet_avd_safe_read_at(cp, GARNET_AVD_HEVC_DEC_SLICES_PTR_OFF, &slicesPtr, sizeof(slicesPtr)) ||
            !garnet_avd_safe_read_at(cp, GARNET_AVD_HEVC_DEC_TILE_X_OFF, &tileX, sizeof(tileX)) ||
            !garnet_avd_safe_read_at(cp, GARNET_AVD_HEVC_DEC_TILE_Y_OFF, &tileY, sizeof(tileY))) {
            return GARNET_AVD_ERR_BAD_PARAM;
        }

        uint32_t picW = 0u, picH = 0u;
        if (picParams) {
            uint32_t bdLuma = 0u, bdChroma = 0u;
            if (!garnet_avd_safe_read_at(picParams, GARNET_AVD_HEVC_PIC_WIDTH_OFF, &picW, sizeof(picW)) ||
                !garnet_avd_safe_read_at(picParams, GARNET_AVD_HEVC_PIC_HEIGHT_OFF, &picH, sizeof(picH)) ||
                !garnet_avd_safe_read_at(picParams, GARNET_AVD_HEVC_PIC_BITDEPTH_LUMA_OFF, &bdLuma, sizeof(bdLuma)) ||
                !garnet_avd_safe_read_at(picParams, GARNET_AVD_HEVC_PIC_BITDEPTH_CHR_OFF, &bdChroma, sizeof(bdChroma))) {
                return GARNET_AVD_ERR_BAD_PARAM;
            }
            if (picW > GARNET_AVD_HEVC_DEC_MAX_WIDTH || picH > GARNET_AVD_HEVC_DEC_MAX_HEIGHT ||
                bdLuma > 2u || bdChroma > 2u) {
                return GARNET_AVD_ERR_BAD_PARAM;
            }
        }

        if (sliceCount == 0u || sliceCount > GARNET_AVD_MAX_SLICES || !slicesPtr) {
            return GARNET_AVD_ERR_BAD_PARAM;
        }
        /* HEVC decode implicitly indexes GARNET_AVD_BUFPOOL_PRIMARY (0). */
        const uint32_t poolType = GARNET_AVD_BUFPOOL_PRIMARY;
        const int pSlot = pool_index_for_type(poolType);
        struct garnet_avd_pool_slot *pool = resolve_pool_for_context_locked(dp, ctx, pSlot);
        if (!pool) return GARNET_AVD_ERR_BAD_PARAM;

        uint32_t slicePool[GARNET_AVD_MAX_SLICES];
        uint64_t sliceOffs[GARNET_AVD_MAX_SLICES];
        uint32_t sliceSizes[GARNET_AVD_MAX_SLICES];
        uint32_t firstPoolIdx = 0u;
        bool contiguous = true;
        bool ringWrap = false;
        uint64_t baseOff = 0ull;
        uint64_t maxEnd = 0ull;
        uint64_t totalBytes = 0ull;
        for (uint32_t s = 0u; s < sliceCount; ++s) {
            const size_t entryOff = (size_t)s * (size_t)GARNET_AVD_HEVC_SLICE_STRIDE;
            uint32_t sPoolIdx = 0u, sBytes = 0u;
            uint64_t sOff = 0ull;
            if (!garnet_avd_safe_read_at(slicesPtr, entryOff + GARNET_AVD_HEVC_SLICE_POOL_INDEX_OFF,
                                         &sPoolIdx, sizeof(sPoolIdx)) ||
                !garnet_avd_safe_read_at(slicesPtr, entryOff + GARNET_AVD_HEVC_SLICE_BS_OFFSET_OFF,
                                         &sOff, sizeof(sOff)) ||
                !garnet_avd_safe_read_at(slicesPtr, entryOff + GARNET_AVD_HEVC_SLICE_BS_BYTES_OFF,
                                         &sBytes, sizeof(sBytes))) {
                return GARNET_AVD_ERR_BAD_PARAM;
            }
            if (sPoolIdx >= pool->bufferCount) return GARNET_AVD_ERR_BAD_PARAM;
            if (s == 0u) {
                firstPoolIdx = sPoolIdx;
                baseOff = sOff;
            } else {
                if (sPoolIdx != firstPoolIdx) contiguous = false;
                if (sOff < baseOff) ringWrap = true;
            }
            if (sBytes == 0u || sOff >= (uint64_t)pool->bufferSize ||
                (uint64_t)sBytes > (uint64_t)pool->bufferSize - sOff) {
                return GARNET_AVD_ERR_BAD_PARAM;
            }
            slicePool[s] = sPoolIdx;
            sliceOffs[s] = sOff;
            sliceSizes[s] = sBytes;
            totalBytes += (uint64_t)sBytes;
            const uint64_t end = sOff + (uint64_t)sBytes;
            if (end > maxEnd) maxEnd = end;
        }
        if (maxEnd <= baseOff || maxEnd - baseOff > (uint64_t)pool->bufferSize ||
            totalBytes == 0ull || totalBytes > (uint64_t)UINT32_MAX) {
            return GARNET_AVD_ERR_BAD_PARAM;
        }

        if (out) {
            out->hasPoolRef = true;
            out->poolType = poolType;
            out->poolIndex = firstPoolIdx;
            out->outputSurfaceRef = outSurfRef;
            out->tileOffsetX = tileX;
            out->tileOffsetY = tileY;
            out->picWidth = picW;
            out->picHeight = picH;
            out->sliceCount = sliceCount;
            if (contiguous && !ringWrap) {
                uint8_t *dst = NULL;
                if (totalBytes != maxEnd - baseOff) {
                    dst = (uint8_t *)malloc((size_t)totalBytes);
                    if (!dst) return GARNET_AVD_ERR_ALLOC;
                }
                uint32_t cursor = 0u;
                for (uint32_t s = 0u; s < sliceCount; ++s) {
                    out->sliceOffsets[s] = (uint32_t)(sliceOffs[s] - baseOff);
                    if (dst) {
                        memcpy(dst + cursor,
                               (const uint8_t *)pool->buffers[firstPoolIdx] + sliceOffs[s],
                               sliceSizes[s]);
                        cursor += sliceSizes[s];
                    }
                }
                out->ownedBitstream = dst;
                out->bitstreamOffset = (uint32_t)baseOff;
                out->bitstreamBytes = (uint32_t)(maxEnd - baseOff);
                out->bitstreamData = dst ? (const uint8_t *)dst
                                         : (const uint8_t *)pool->buffers[firstPoolIdx] + baseOff;
            } else {
                uint8_t *owned = (uint8_t *)malloc((size_t)totalBytes);
                if (!owned) return GARNET_AVD_ERR_ALLOC;
                uint32_t cursor = 0u;
                for (uint32_t s = 0u; s < sliceCount; ++s) {
                    memcpy(owned + cursor,
                           (const uint8_t *)pool->buffers[slicePool[s]] + sliceOffs[s],
                           sliceSizes[s]);
                    out->sliceOffsets[s] = cursor;
                    cursor += sliceSizes[s];
                }
                out->ownedBitstream = owned;
                out->bitstreamOffset = 0u;
                out->bitstreamBytes = cursor;
                out->bitstreamData = owned;
            }
        }
        return GARNET_AVD_OK;
    }

    if (route == GARNET_AVD_ROUTE_H264_ENCODE || route == GARNET_AVD_ROUTE_HEVC_ENCODE) {
        const bool isHevc = (route == GARNET_AVD_ROUTE_HEVC_ENCODE);
        const size_t typeOff = isHevc ? GARNET_AVD_HEVC_ENC_POOL_TYPE_OFF : GARNET_AVD_H264_ENC_POOL_TYPE_OFF;
        const size_t idxOff = isHevc ? GARNET_AVD_HEVC_ENC_POOL_INDEX_OFF : GARNET_AVD_H264_ENC_POOL_INDEX_OFF;
        const size_t surfOff = isHevc ? GARNET_AVD_HEVC_ENC_IN_SURFACE_OFF : GARNET_AVD_H264_ENC_IN_SURFACE_OFF;
        const size_t fbPtrOff = isHevc ? GARNET_AVD_HEVC_ENC_FEEDBACK_PTR_OFF : GARNET_AVD_H264_ENC_FEEDBACK_PTR_OFF;
        const size_t fbBitsOff = isHevc ? GARNET_AVD_HEVC_ENC_FEEDBACK_BITS_OFF : GARNET_AVD_H264_ENC_FEEDBACK_BITS_OFF;

        uint32_t poolType = 0u, poolIdx = 0u;
        void *inSurfRef = NULL;
        void *feedbackPtr = NULL;
        if (!garnet_avd_safe_read_at(cp, typeOff, &poolType, sizeof(poolType)) ||
            !garnet_avd_safe_read_at(cp, idxOff, &poolIdx, sizeof(poolIdx)) ||
            !garnet_avd_safe_read_at(cp, surfOff, &inSurfRef, sizeof(inSurfRef)) ||
            !garnet_avd_safe_read_at(cp, fbPtrOff, &feedbackPtr, sizeof(feedbackPtr))) {
            return GARNET_AVD_ERR_BAD_PARAM;
        }
        uint32_t *ringDst = NULL;
        uint32_t nalType = 0u, qp = 0u, profileIdc = 0u;
        if (!isHevc) {
            /* AppleGVA picks the keyframes, the profile and, from its own rate control, the QP of every frame. */
            if (!read_param_record_u32(cp, GARNET_AVD_H264_ENC_NAL_PTR_OFF, GARNET_AVD_H264_ENC_NAL_TYPE_OFF, &nalType) ||
                !read_param_record_u32(cp, GARNET_AVD_H264_ENC_RATE_PTR_OFF, GARNET_AVD_H264_ENC_RATE_QP_OFF, &qp) ||
                !read_param_record_u32(cp, GARNET_AVD_H264_ENC_SEQUENCE_PTR_OFF, GARNET_AVD_H264_ENC_SEQ_PROFILE_OFF,
                                       &profileIdc)) {
                return GARNET_AVD_ERR_BAD_PARAM;
            }
            uint32_t probeRing[2] = {0u, 0u};
            if (!garnet_avd_safe_read_at(cp, GARNET_AVD_H264_ENC_RING_START_OFF, probeRing, sizeof(probeRing))) {
                return GARNET_AVD_ERR_BAD_PARAM;
            }
            ringDst = (uint32_t *)((uint8_t *)(uintptr_t)cp + GARNET_AVD_H264_ENC_RING_START_OFF);
        }
        uint32_t *fbBitsDst = NULL;
        if (feedbackPtr) {
            uint32_t probeBits = 0u;
            if (!garnet_avd_safe_read_at(feedbackPtr, fbBitsOff, &probeBits, sizeof(probeBits))) {
                return GARNET_AVD_ERR_BAD_PARAM;
            }
            fbBitsDst = (uint32_t *)((uint8_t *)feedbackPtr + fbBitsOff);
        }

        const int pSlot = pool_index_for_type(poolType);
        struct garnet_avd_pool_slot *pool = resolve_pool_for_context_locked(dp, ctx, pSlot);
        if (!pool || poolIdx >= pool->bufferCount) return GARNET_AVD_ERR_BAD_PARAM;

        if (out) {
            out->hasPoolRef = true;
            out->poolType = poolType;
            out->poolIndex = poolIdx;
            out->bitstreamOffset = 0u;
            out->bitstreamBytes = pool->bufferSize;
            out->bitstreamData = pool->buffers[poolIdx];
            out->inputSurfaceRef = inSurfRef;
            out->encodeOutData = (uint8_t *)pool->buffers[poolIdx];
            out->encodeOutCapacity = pool->bufferSize;
            out->forceKeyframe = nalType == GARNET_AVD_H264_NAL_IDR;
            out->encodeQp = qp <= GARNET_AVD_H264_MAX_QP ? qp : 0u;
            out->encodeProfileIdc = profileIdc;
            out->encodeRingDst = ringDst;
            out->encodeFeedbackBitsDst = fbBitsDst;
        }
        return GARNET_AVD_OK;
    }

    uint32_t probeWord = 0u;
    if (!garnet_avd_safe_read_at(cp, 0u, &probeWord, sizeof(probeWord))) {
        return GARNET_AVD_ERR_BAD_PARAM;
    }
    return GARNET_AVD_OK;
}

static int32_t alloc_into_pool_slot(struct garnet_avd_pool_slot *slot,
                                    struct garnet_avd_buffer_pool_alloc *io) {
    if (slot->active) release_buffer_pool_slot(slot);

    slot->poolType = io->poolType;
    slot->bufferSize = io->bufferSize;
    slot->bufferCount = io->bufferCount;
    for (uint32_t i = 0u; i < io->bufferCount; ++i) {
        void *mem = calloc(1, io->bufferSize);
        if (!mem) {
            release_buffer_pool_slot(slot);
            for (uint32_t j = 0u; j < i; ++j) io->outBufferPtrs[j] = NULL;
            return GARNET_AVD_ERR_ALLOC;
        }
        slot->buffers[i] = mem;
        io->outBufferPtrs[i] = mem;
    }
    slot->active = true;
    return GARNET_AVD_OK;
}

static int32_t avd_create_data_path(struct garnet_avd_data_path **outDp,
                                    const struct garnet_avd_data_path_create_input *in) {
    if (!outDp || !in || !in->accelerator || !in->accelerator->driverPrivate) {
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    *outDp = NULL;
    struct garnet_avd_data_path *dp = (struct garnet_avd_data_path *)calloc(1, sizeof(*dp));
    if (!dp) return GARNET_AVD_ERR_ALLOC;
    if (pthread_mutex_init(&dp->dpLock, NULL) != 0) {
        free(dp);
        return GARNET_AVD_ERR_ALLOC;
    }
    if (pthread_cond_init(&dp->dpCond, NULL) != 0) {
        pthread_mutex_destroy(&dp->dpLock);
        free(dp);
        return GARNET_AVD_ERR_ALLOC;
    }
    dp->owner = (struct garnet_avd_private *)in->accelerator->driverPrivate;
    *outDp = dp;
    return GARNET_AVD_OK;
}

static int32_t priv_acquire_device(struct garnet_avd_private *priv, void **outDev) {
    pthread_mutex_lock(&priv->devLock);
    if (priv->activeDeviceRefs == 0u && priv->backend.open_device && !priv->backendDev) {
        void *dev = NULL;
        const int32_t rc = priv->backend.open_device(priv->backend.userCtx, priv->service, &dev);
        if (rc != GARNET_AVD_OK) {
            pthread_mutex_unlock(&priv->devLock);
            return rc;
        }
        priv->backendDev = dev;
    }
    priv->activeDeviceRefs++;
    if (outDev) *outDev = priv->backendDev;
    pthread_mutex_unlock(&priv->devLock);
    return GARNET_AVD_OK;
}

static bool priv_pin_active_device(struct garnet_avd_private *priv, void **outDev) {
    pthread_mutex_lock(&priv->devLock);
    if (priv->activeDeviceRefs == 0u) {
        pthread_mutex_unlock(&priv->devLock);
        return false;
    }
    priv->activeDeviceRefs++;
    if (outDev) *outDev = priv->backendDev;
    pthread_mutex_unlock(&priv->devLock);
    return true;
}

static void priv_release_device(struct garnet_avd_private *priv) {
    pthread_mutex_lock(&priv->devLock);
    if (priv->activeDeviceRefs > 0u) {
        priv->activeDeviceRefs--;
        if (priv->activeDeviceRefs == 0u && priv->backendDev) {
            void *dev = priv->backendDev;
            priv->backendDev = NULL;
            if (priv->backend.close_device) {
                priv->backend.close_device(priv->backend.userCtx, dev);
            }
        }
    }
    pthread_mutex_unlock(&priv->devLock);
}

static int32_t avd_destroy_data_path(struct garnet_avd_data_path *dp) {
    if (!dp) return GARNET_AVD_ERR_INVALID_ARG;
    pthread_mutex_lock(&dp->dpLock);
    dp_wait_idle_locked(dp);
    dp->destroying = true;
    dp->activeSubmits = 1u;

    struct garnet_avd_private *priv = dp->owner;
    for (uint32_t i = 0u; i < GARNET_AVD_MAX_CONTEXTS; ++i) {
        if (dp->contexts[i].active) {
            void *backendDev = NULL;
            if (priv && priv_pin_active_device(priv, &backendDev)) {
                if (priv->backend.destroy_context) {
                    priv->backend.destroy_context(priv->backend.userCtx,
                                                  backendDev,
                                                  dp->contexts[i].backendCtx);
                }
                priv_release_device(priv);
            }
            release_context_pools(&dp->contexts[i]);
            dp->contexts[i].active = false;
            dp->contexts[i].hasOwnerThread = false;
            dp->contexts[i].backendCtx = NULL;
            if (priv) priv_release_device(priv);
        }
    }
    for (uint32_t i = 0u; i < GARNET_AVD_MAX_TOKENS; ++i) {
        if (dp->tokens[i].active) {
            void *backendDev = NULL;
            if (priv && priv->backend.release_fence && priv_pin_active_device(priv, &backendDev)) {
                priv->backend.release_fence(priv->backend.userCtx, backendDev, dp->tokens[i].fence);
                priv_release_device(priv);
            }
            dp->tokens[i].active = false;
            dp->tokens[i].querying = false;
            dp->tokens[i].fence = 0ull;
            if (priv) priv_release_device(priv);
        }
    }
    for (uint32_t i = 0u; i < GARNET_AVD_MAX_POOLS; ++i) {
        release_buffer_pool_slot(&dp->sharedBufPools[i]);
    }
    for (uint32_t i = 0u; i < GARNET_AVD_MAX_SURF_POOLS; ++i) {
        release_surf_pool_slot(&dp->surfPools[i]);
    }
    dp->activeSubmits = 0u;
    pthread_cond_broadcast(&dp->dpCond);
    pthread_mutex_unlock(&dp->dpLock);
    pthread_cond_destroy(&dp->dpCond);
    pthread_mutex_destroy(&dp->dpLock);
    free(dp);
    return GARNET_AVD_OK;
}

static int32_t avd_create_media_contexts(struct garnet_avd_data_path *dp,
                                         struct garnet_avd_create_contexts_io *io) {
    if (!dp || !io || !io->configs || !dp->owner) return GARNET_AVD_ERR_INVALID_ARG;
    struct garnet_avd_context_config_array *arr = io->configs;
    if (arr->count > 0u && (!arr->items || !arr->outHandles)) return GARNET_AVD_ERR_INVALID_ARG;
    if (arr->count > GARNET_AVD_MAX_CONTEXTS) return GARNET_AVD_ERR_INVALID_ARG;

    for (uint32_t i = 0u; i < arr->count; ++i) {
        arr->outHandles[i] = NULL;
    }

    struct garnet_avd_private *priv = dp->owner;
    if (arr->count == 0u) {
        io->outCapsTable = &priv->capsTable;
        return GARNET_AVD_OK;
    }

    enum garnet_avd_route routes[GARNET_AVD_MAX_CONTEXTS];
    uint32_t widths[GARNET_AVD_MAX_CONTEXTS];
    uint32_t heights[GARNET_AVD_MAX_CONTEXTS];
    uint32_t bitDepths[GARNET_AVD_MAX_CONTEXTS];
    for (uint32_t i = 0u; i < arr->count; ++i) {
        const struct garnet_avd_context_config *cfg = arr->items[i];
        if (!cfg) {
            io->outCapsTable = NULL;
            return GARNET_AVD_ERR_CONTEXT_FAIL;
        }
        routes[i] = garnet_avd_classify_context(cfg, priv->allowEncode);
        if (routes[i] == GARNET_AVD_ROUTE_REJECT ||
            !validate_context_params(cfg, routes[i], &widths[i], &heights[i], &bitDepths[i])) {
            io->outCapsTable = NULL;
            return GARNET_AVD_ERR_CONTEXT_FAIL;
        }
    }

    pthread_mutex_lock(&dp->dpLock);
    dp_wait_idle_locked(dp);
    if (dp->destroying) {
        pthread_mutex_unlock(&dp->dpLock);
        io->outCapsTable = NULL;
        return GARNET_AVD_ERR_CONTEXT_FAIL;
    }

    uint32_t freeCtxSlots = 0u;
    for (uint32_t k = 0u; k < GARNET_AVD_MAX_CONTEXTS; ++k) {
        if (!dp->contexts[k].active) ++freeCtxSlots;
    }
    if (arr->count > freeCtxSlots) {
        pthread_mutex_unlock(&dp->dpLock);
        io->outCapsTable = NULL;
        return GARNET_AVD_ERR_CONTEXT_FAIL;
    }

    /* Lazily acquire the backend RADV/Vulkan device on first active context. */
    void *backendDev = NULL;
    const int32_t openRc = priv_acquire_device(priv, &backendDev);
    if (openRc != GARNET_AVD_OK) {
        pthread_mutex_unlock(&dp->dpLock);
        io->outCapsTable = NULL;
        return openRc;
    }

    const pthread_t creatorThread = pthread_self();
    for (uint32_t i = 0u; i < arr->count; ++i) {
        const struct garnet_avd_context_config *cfg = arr->items[i];
        struct garnet_avd_media_ctx *slot = NULL;
        for (uint32_t k = 0u; k < GARNET_AVD_MAX_CONTEXTS; ++k) {
            if (!dp->contexts[k].active) {
                slot = &dp->contexts[k];
                break;
            }
        }
        if (!slot) goto fail;

        void *backendCtx = NULL;
        if (priv->backend.create_context) {
            struct garnet_va_gva_context_desc desc = {
                .route = routes[i],
                .width = widths[i],
                .height = heights[i],
                .bitDepth = bitDepths[i],
                .srcFourCC = cfg->srcFourCC,
                .dstFourCC = cfg->dstFourCC,
            };
            if (priv->backend.create_context(priv->backend.userCtx,
                                             backendDev,
                                             &desc,
                                             &backendCtx) != GARNET_AVD_OK ||
                !backendCtx) {
                goto fail;
            }
        }

        memset(slot->bufPools, 0, sizeof(slot->bufPools));
        slot->active = true;
        slot->route = routes[i];
        slot->width = widths[i];
        slot->height = heights[i];
        slot->bitDepth = bitDepths[i];
        slot->srcFourCC = cfg->srcFourCC;
        slot->dstFourCC = cfg->dstFourCC;
        slot->backendCtx = backendCtx;
        slot->ownerThread = creatorThread;
        slot->hasOwnerThread = true;
        priv_pin_active_device(priv, NULL);
        arr->outHandles[i] = slot;
    }

    priv_release_device(priv);
    pthread_mutex_unlock(&dp->dpLock);
    io->outCapsTable = &priv->capsTable;
    return GARNET_AVD_OK;

fail:
    for (uint32_t i = 0u; i < arr->count; ++i) {
        struct garnet_avd_media_ctx *ctx = (struct garnet_avd_media_ctx *)arr->outHandles[i];
        if (ctx && ctx->active) {
            if (priv->backend.destroy_context) {
                priv->backend.destroy_context(priv->backend.userCtx,
                                              backendDev,
                                              ctx->backendCtx);
            }
            release_context_pools(ctx);
            ctx->active = false;
            ctx->hasOwnerThread = false;
            ctx->backendCtx = NULL;
            priv_release_device(priv);
        }
        arr->outHandles[i] = NULL;
    }
    priv_release_device(priv);
    pthread_mutex_unlock(&dp->dpLock);
    io->outCapsTable = NULL;
    return GARNET_AVD_ERR_CONTEXT_FAIL;
}

static int32_t avd_delete_media_contexts(struct garnet_avd_data_path *dp,
                                         const struct garnet_avd_delete_contexts_in *in) {
    if (!dp || !in || !dp->owner) return GARNET_AVD_ERR_INVALID_ARG;
    if (in->count > GARNET_AVD_MAX_CONTEXTS) return GARNET_AVD_ERR_INVALID_ARG;
    if (in->count > 0u && !in->handles) return GARNET_AVD_ERR_INVALID_ARG;

    pthread_mutex_lock(&dp->dpLock);
    dp_wait_idle_locked(dp);
    if (dp->destroying) {
        pthread_mutex_unlock(&dp->dpLock);
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    /* Validate every handle before destroying any context to prevent partial teardown. */
    for (uint32_t i = 0u; i < in->count; ++i) {
        if (!in->handles[i]) continue;
        if (!lookup_ctx_slot(dp, in->handles[i])) {
            pthread_mutex_unlock(&dp->dpLock);
            return GARNET_AVD_ERR_INVALID_ARG;
        }
    }

    struct garnet_avd_private *priv = dp->owner;
    for (uint32_t i = 0u; i < in->count; ++i) {
        struct garnet_avd_media_ctx *ctx = lookup_ctx_slot(dp, in->handles[i]);
        if (!ctx) continue;
        if (ctx->active) {
            void *backendDev = NULL;
            if (priv_pin_active_device(priv, &backendDev)) {
                if (priv->backend.destroy_context) {
                    priv->backend.destroy_context(priv->backend.userCtx,
                                                  backendDev,
                                                  ctx->backendCtx);
                }
                priv_release_device(priv);
            }
            release_context_pools(ctx);
            ctx->active = false;
            ctx->hasOwnerThread = false;
            ctx->backendCtx = NULL;
            priv_release_device(priv);
        }
    }
    pthread_mutex_unlock(&dp->dpLock);
    return GARNET_AVD_OK;
}

static int32_t avd_get_buffer_pool_info(struct garnet_avd_data_path *dp,
                                        struct garnet_avd_buffer_pool_info *io) {
    if (!dp || !io) return GARNET_AVD_ERR_INVALID_ARG;
    if (io->domain != GARNET_AVD_DOMAIN_DECODE &&
        io->domain != GARNET_AVD_DOMAIN_GFX_POSTPROC &&
        io->domain != GARNET_AVD_DOMAIN_POSTPROC &&
        io->domain != GARNET_AVD_DOMAIN_ENCODE &&
        io->domain != GARNET_AVD_DOMAIN_CHAIN) {
        return GARNET_AVD_ERR_UNSUPPORTED;
    }
    if (io->subMode == 1u) return GARNET_AVD_ERR_UNSUPPORTED;
    /* 6 output dwords at +0x1c..+0x33 matching AMDRadeonVADriver2 slot 5. */
    if (io->domain == GARNET_AVD_DOMAIN_ENCODE) {
        io->minBuffers = GARNET_AVD_ENC_POOL_INFO_DWORD0;
        io->maxBuffers = GARNET_AVD_ENC_POOL_INFO_DWORD1;
        io->reserved2[0] = 0u;
        io->reserved2[1] = 0u;
        io->maxBufferBytes = 0u;
        io->alignment = 0u;
    } else {
        io->minBuffers = GARNET_AVD_POOL_INFO_DWORD0;
        io->maxBuffers = GARNET_AVD_POOL_INFO_DWORD1;
        io->reserved2[0] = 0u;
        io->reserved2[1] = 0u;
        io->maxBufferBytes = 0u;
        io->alignment = GARNET_AVD_POOL_INFO_DWORD5;
    }
    return GARNET_AVD_OK;
}

static int32_t validate_buf_pool_alloc(const struct garnet_avd_buffer_pool_alloc *io, int *outIdx) {
    if (!io || !io->outBufferPtrs) return GARNET_AVD_ERR_INVALID_ARG;
    const int idx = pool_index_for_type(io->poolType);
    if (idx < 0) return GARNET_AVD_ERR_INVALID_ARG;
    if (io->bufferCount == 0u || io->bufferCount > GARNET_AVD_POOL_MAX_BUFFERS) {
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    if (io->bufferSize == 0u || io->bufferSize > GARNET_AVD_POOL_MAX_BYTES) {
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    if ((uint64_t)io->bufferCount * (uint64_t)io->bufferSize > GARNET_AVD_POOL_MAX_TOTAL_BYTES) {
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    *outIdx = idx;
    return GARNET_AVD_OK;
}

int32_t garnet_avd_allocate_context_buffer_pool(struct garnet_avd_data_path *dp,
                                                void *mediaContext,
                                                struct garnet_avd_buffer_pool_alloc *io) {
    if (!dp || !mediaContext) return GARNET_AVD_ERR_INVALID_ARG;
    int idx = -1;
    const int32_t vrc = validate_buf_pool_alloc(io, &idx);
    if (vrc != GARNET_AVD_OK) return vrc;

    pthread_mutex_lock(&dp->dpLock);
    const bool closing = dp->destroying;
    dp_wait_idle_locked(dp);
    if (dp->destroying) {
        pthread_mutex_unlock(&dp->dpLock);
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    struct garnet_avd_media_ctx *ctx = lookup_ctx_slot(dp, mediaContext);
    if (!ctx || !ctx->active || closing) {
        pthread_mutex_unlock(&dp->dpLock);
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    const int32_t rc = alloc_into_pool_slot(&ctx->bufPools[idx], io);
    pthread_mutex_unlock(&dp->dpLock);
    return rc;
}

int32_t garnet_avd_free_context_buffer_pool(struct garnet_avd_data_path *dp,
                                            void *mediaContext,
                                            uint32_t poolType) {
    if (!dp || !mediaContext) return GARNET_AVD_ERR_INVALID_ARG;
    const int idx = pool_index_for_type(poolType);
    if (idx < 0) return GARNET_AVD_ERR_INVALID_ARG;

    pthread_mutex_lock(&dp->dpLock);
    dp_wait_idle_locked(dp);
    if (dp->destroying) {
        pthread_mutex_unlock(&dp->dpLock);
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    struct garnet_avd_media_ctx *ctx = lookup_ctx_slot(dp, mediaContext);
    if (!ctx || !ctx->active) {
        pthread_mutex_unlock(&dp->dpLock);
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    release_buffer_pool_slot(&ctx->bufPools[idx]);
    pthread_mutex_unlock(&dp->dpLock);
    return GARNET_AVD_OK;
}

static int32_t avd_allocate_buffer_pool(struct garnet_avd_data_path *dp,
                                        struct garnet_avd_buffer_pool_alloc *io) {
    if (!dp) return GARNET_AVD_ERR_INVALID_ARG;
    int idx = -1;
    const int32_t vrc = validate_buf_pool_alloc(io, &idx);
    if (vrc != GARNET_AVD_OK) return vrc;

    pthread_mutex_lock(&dp->dpLock);
    dp_wait_idle_locked(dp);
    if (dp->destroying) {
        pthread_mutex_unlock(&dp->dpLock);
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    struct garnet_avd_media_ctx *ownerCtx = find_thread_pool_owner_locked(dp);
    struct garnet_avd_pool_slot *slot =
        ownerCtx ? &ownerCtx->bufPools[idx] : &dp->sharedBufPools[idx];
    const int32_t rc = alloc_into_pool_slot(slot, io);
    pthread_mutex_unlock(&dp->dpLock);
    return rc;
}

static int32_t avd_free_buffer_pool(struct garnet_avd_data_path *dp, uint32_t poolType) {
    if (!dp) return GARNET_AVD_ERR_INVALID_ARG;
    const int idx = pool_index_for_type(poolType);
    if (idx < 0) return GARNET_AVD_ERR_INVALID_ARG;

    pthread_mutex_lock(&dp->dpLock);
    dp_wait_idle_locked(dp);
    if (dp->destroying) {
        pthread_mutex_unlock(&dp->dpLock);
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    struct garnet_avd_media_ctx *ownerCtx = find_thread_pool_owner_locked(dp);
    if (ownerCtx) {
        if (ownerCtx->bufPools[idx].active) {
            release_buffer_pool_slot(&ownerCtx->bufPools[idx]);
        } else {
            release_buffer_pool_slot(&dp->sharedBufPools[idx]);
        }
    } else if (dp->sharedBufPools[idx].active) {
        release_buffer_pool_slot(&dp->sharedBufPools[idx]);
    } else {
        /* If this thread owns exactly one active context holding this pool type, release it. */
        struct garnet_avd_media_ctx *match = NULL;
        const pthread_t self = pthread_self();
        for (uint32_t i = 0u; i < GARNET_AVD_MAX_CONTEXTS; ++i) {
            struct garnet_avd_media_ctx *ctx = &dp->contexts[i];
            if (ctx->active && ctx->hasOwnerThread && pthread_equal(ctx->ownerThread, self) &&
                ctx->bufPools[idx].active) {
                if (match) {
                    match = NULL;
                    break;
                }
                match = ctx;
            }
        }
        if (match) release_buffer_pool_slot(&match->bufPools[idx]);
    }
    pthread_mutex_unlock(&dp->dpLock);
    return GARNET_AVD_OK;
}

static int32_t avd_get_surface_alignment(struct garnet_avd_data_path *dp,
                                         struct garnet_avd_surface_alignment *io) {
    if (!dp || !io || !dp->owner) return GARNET_AVD_ERR_INVALID_ARG;
    const enum garnet_avd_route route =
        garnet_avd_classify_route(io->domain, io->functionBit, dp->owner->allowEncode);
    if (route == GARNET_AVD_ROUTE_REJECT) {
        return GARNET_AVD_ERR_UNSUPPORTED;
    }
    uint32_t fmtBits = 0u;
    if (!garnet_avd_pixel_format_bit_depth(io->pixelFormat, &fmtBits)) return GARNET_AVD_ERR_BAD_FORMAT;
    const bool is10Bit = (fmtBits == 10u);
    if (io->planeCount != 2u || io->width == 0u || io->height == 0u ||
        io->width > GARNET_AVD_SURFACE_MAX_DIM || io->height > GARNET_AVD_SURFACE_MAX_DIM) {
        return GARNET_AVD_ERR_BAD_FORMAT;
    }
    if (!io->outWidths || !io->outHeights || !io->outStrides || !io->outAligns) {
        return GARNET_AVD_ERR_INVALID_ARG;
    }

    uint32_t alignedH = 0u, alignedStride = 0u;
    const uint32_t rowBytes = is10Bit ? (io->width * 2u) : io->width;
    if (!align_up_u32_checked(io->height, GARNET_AVD_SURFACE_HEIGHT_ALIGN, &alignedH) ||
        !align_up_u32_checked(rowBytes, GARNET_AVD_SURFACE_ROW_ALIGN, &alignedStride)) {
        return GARNET_AVD_ERR_BAD_FORMAT;
    }
    io->outWidths[0] = io->width;
    io->outHeights[0] = alignedH;
    io->outStrides[0] = alignedStride;
    io->outAligns[0] = GARNET_AVD_SURFACE_ROW_ALIGN;

    io->outWidths[1] = (io->width + 1u) >> 1;
    io->outHeights[1] = (alignedH + 1u) >> 1;
    io->outStrides[1] = alignedStride;
    io->outAligns[1] = GARNET_AVD_SURFACE_ROW_ALIGN;
    return GARNET_AVD_OK;
}

static int32_t avd_allocate_surface_pool(struct garnet_avd_data_path *dp,
                                         struct garnet_avd_surface_pool_alloc *io) {
    if (!dp || !io || !io->entries) return GARNET_AVD_ERR_INVALID_ARG;
    const int idx = surf_pool_index_for_type(io->poolType);
    if (idx < 0) return GARNET_AVD_ERR_INVALID_ARG;
    if (io->surfaceCount == 0u || io->surfaceCount > GARNET_AVD_POOL_MAX_BUFFERS) {
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    if (io->width == 0u || io->height == 0u ||
        io->width > GARNET_AVD_SURFACE_MAX_DIM || io->height > GARNET_AVD_SURFACE_MAX_DIM) {
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    const uint64_t bytes64 = (uint64_t)io->width * (uint64_t)io->height;
    if (bytes64 == 0ull || bytes64 > GARNET_AVD_POOL_MAX_BYTES ||
        bytes64 * (uint64_t)io->surfaceCount > GARNET_AVD_POOL_MAX_TOTAL_BYTES) {
        return GARNET_AVD_ERR_INVALID_ARG;
    }

    /* AppleGVA passes 7-qword (0x38 B) surface descriptors; qword[6] (+0x30) holds void **outCpuPtr. */
    const uintptr_t *entries = (const uintptr_t *)io->entries;
    for (uint32_t i = 0u; i < io->surfaceCount; ++i) {
        const uintptr_t dst = entries[i * 7u + 6u];
        if (dst == 0u || (dst & (sizeof(void *) - 1u)) != 0u) return GARNET_AVD_ERR_INVALID_ARG;
        for (uint32_t j = 0u; j < i; ++j) {
            if (entries[j * 7u + 6u] == dst) return GARNET_AVD_ERR_INVALID_ARG;
        }
    }

    pthread_mutex_lock(&dp->dpLock);
    dp_wait_idle_locked(dp);
    if (dp->destroying) {
        pthread_mutex_unlock(&dp->dpLock);
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    struct garnet_avd_surf_pool_slot *slot = &dp->surfPools[idx];
    if (slot->active) release_surf_pool_slot(slot);

    slot->poolType = io->poolType;
    slot->width = io->width;
    slot->height = io->height;
    slot->surfaceCount = io->surfaceCount;
    slot->bufferBytes = (size_t)bytes64;
    for (uint32_t i = 0u; i < io->surfaceCount; ++i) {
        void *mem = calloc(1u, slot->bufferBytes);
        if (!mem) {
            for (uint32_t j = 0u; j < i; ++j) {
                void **dstPtr = (void **)entries[j * 7u + 6u];
                *dstPtr = NULL;
            }
            release_surf_pool_slot(slot);
            pthread_mutex_unlock(&dp->dpLock);
            return GARNET_AVD_ERR_ALLOC;
        }
        slot->buffers[i] = mem;
        void **dstPtr = (void **)entries[i * 7u + 6u];
        *dstPtr = mem;
    }
    slot->active = true;
    pthread_mutex_unlock(&dp->dpLock);
    return GARNET_AVD_OK;
}

static int32_t avd_free_surface_pool(struct garnet_avd_data_path *dp, uint32_t poolType) {
    if (!dp) return GARNET_AVD_ERR_INVALID_ARG;
    const int idx = surf_pool_index_for_type(poolType);
    if (idx < 0) return GARNET_AVD_ERR_INVALID_ARG;
    pthread_mutex_lock(&dp->dpLock);
    dp_wait_idle_locked(dp);
    if (dp->destroying) {
        pthread_mutex_unlock(&dp->dpLock);
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    release_surf_pool_slot(&dp->surfPools[idx]);
    pthread_mutex_unlock(&dp->dpLock);
    return GARNET_AVD_OK;
}

static int32_t avd_schedule_commands(struct garnet_avd_data_path *dp,
                                     const struct garnet_avd_command_list *cmds,
                                     struct garnet_avd_command_token_list *outTokens) {
    if (!dp || !cmds || !outTokens || !dp->owner) return GARNET_AVD_ERR_INVALID_ARG;
    if (cmds->count != outTokens->count) return GARNET_AVD_ERR_INVALID_ARG;
    if (cmds->count > GARNET_AVD_MAX_TOKENS) return GARNET_AVD_ERR_INVALID_ARG;
    if (cmds->count > 0u && (!cmds->items || !outTokens->tokens)) {
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    if (cmds->count == 0u) return GARNET_AVD_OK;

    for (uint32_t i = 0u; i < cmds->count; ++i) outTokens->tokens[i] = NULL;

    struct garnet_avd_private *priv = dp->owner;
    struct garnet_va_gva_submit_desc *descs =
        (struct garnet_va_gva_submit_desc *)calloc(cmds->count, sizeof(*descs));
    if (!descs) return GARNET_AVD_ERR_ALLOC;

    struct {
        enum garnet_avd_route route;
        const void *codecParams;
        const struct garnet_avd_command *chainedOutputCmd;
        uint32_t width;
        uint32_t height;
        uint32_t dstFourCC;
    } failures[GARNET_AVD_MAX_TOKENS];
    uint32_t failureCount = 0u;
    struct garnet_avd_cmd_token *tokens[GARNET_AVD_MAX_TOKENS];
    uint32_t allocatedTokens = 0u;
    uint64_t fences[GARNET_AVD_MAX_TOKENS];

    pthread_mutex_lock(&dp->dpLock);
    dp_wait_submits_locked(dp);
    if (dp->destroying) {
        pthread_mutex_unlock(&dp->dpLock);
        for (uint32_t i = 0u; i < cmds->count; ++i) free(descs[i].ownedBitstream);
        free(descs);
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    dp->activeSubmits = 1u;

    int32_t failRc = GARNET_AVD_OK;

    /* Validate the entire batch (handles, chains, codecParams pool refs, and token capacity) before dispatching. */
    for (uint32_t i = 0u; i < cmds->count; ++i) {
        const struct garnet_avd_command *cmd = cmds->items[i];
        if (!cmd || !cmd->mediaContext) {
            failRc = GARNET_AVD_ERR_INVALID_ARG;
            goto fail_pre_submit;
        }
        if (cmd->dependencyCmd == cmd) {
            failRc = GARNET_AVD_ERR_INVALID_ARG;
            goto fail_pre_submit;
        }
        const enum garnet_avd_route route =
            garnet_avd_classify_route(cmd->domain, cmd->functionBit, priv->allowEncode);
        if (route == GARNET_AVD_ROUTE_REJECT) {
            failRc = GARNET_AVD_ERR_UNSUPPORTED;
            goto fail_pre_submit;
        }
        struct garnet_avd_media_ctx *ctx = lookup_ctx_slot(dp, cmd->mediaContext);
        if (!ctx || !ctx->active || ctx->route != route) {
            failRc = GARNET_AVD_ERR_INVALID_ARG;
            goto fail_pre_submit;
        }

        if (cmd->chainedOutputCmd) {
            const struct garnet_avd_command *ch = cmd->chainedOutputCmd;
            if (ch == cmd || ch->chainedOutputCmd != NULL || !ch->mediaContext) {
                failRc = GARNET_AVD_ERR_INVALID_ARG;
                goto fail_pre_submit;
            }
            const enum garnet_avd_route chRoute =
                garnet_avd_classify_route(ch->domain, ch->functionBit, false);
            if (chRoute != GARNET_AVD_ROUTE_NV12_POSTPROC) {
                failRc = GARNET_AVD_ERR_UNSUPPORTED;
                goto fail_pre_submit;
            }
            struct garnet_avd_media_ctx *chCtx = lookup_ctx_slot(dp, ch->mediaContext);
            const bool fusedOutput = chCtx == ctx && route == GARNET_AVD_ROUTE_H264_DECODE &&
                                     ch->domain == GARNET_AVD_DOMAIN_POSTPROC && ch->functionBit == GARNET_AVD_PP_OUTPUT;
            if (!chCtx || !chCtx->active || (!fusedOutput && chCtx->route != GARNET_AVD_ROUTE_NV12_POSTPROC)) {
                failRc = GARNET_AVD_ERR_INVALID_ARG;
                goto fail_pre_submit;
            }
        }

        const int32_t parseRc = parse_command_params_locked(dp, ctx, route, cmd, &descs[i]);
        if (parseRc != GARNET_AVD_OK) {
            free(descs[i].ownedBitstream);
            descs[i].ownedBitstream = NULL;
#ifdef __APPLE__
            const char *probeLog = getenv("GARNET_GVA_PROBE_LOG");
            if (probeLog && strcmp(probeLog, "1") == 0) {
                fprintf(stderr, "garnet-va-gva: invalid codecParams route=%u rc=%d\n",
                        (unsigned)route, parseRc);
            }
#endif
            if (route_is_decode(route) && priv->backend.notify_decode_failure) {
                failures[failureCount].route = route;
                failures[failureCount].codecParams = cmd->codecParams;
                failures[failureCount].chainedOutputCmd = cmd->chainedOutputCmd;
                failures[failureCount].width = ctx->width;
                failures[failureCount].height = ctx->height;
                failures[failureCount].dstFourCC = ctx->dstFourCC;
                ++failureCount;
            }
            failRc = parseRc;
            goto fail_pre_submit;
        }
    }

    if (cmds->count > count_free_token_slots(dp)) {
        failRc = GARNET_AVD_ERR_UNAVAILABLE;
        goto fail_pre_submit;
    }
    if (!priv->backend.submit_command) {
        failRc = GARNET_AVD_ERR_UNSUPPORTED;
        goto fail_pre_submit;
    }

    void *backendDev = NULL;
    if (!priv_pin_active_device(priv, &backendDev)) {
        failRc = GARNET_AVD_ERR_CONTEXT_FAIL;
        goto fail_pre_submit;
    }

    for (uint32_t i = 0u; i < cmds->count; ++i) {
        struct garnet_avd_cmd_token *tok = alloc_token_slot(dp);
        if (!tok) {
            for (uint32_t k = 0u; k < allocatedTokens; ++k) {
                tokens[k]->active = false;
                tokens[k]->querying = false;
                tokens[k]->fence = 0ull;
                priv_release_device(priv);
            }
            priv_release_device(priv);
            failRc = GARNET_AVD_ERR_UNAVAILABLE;
            goto fail_pre_submit;
        }
        tok->active = true;
        tok->querying = false;
        tok->fence = 0ull;
        tok->route = descs[i].route;
        priv_pin_active_device(priv, NULL);
        tokens[i] = tok;
        fences[i] = 0ull;
        allocatedTokens = i + 1u;
    }

    /* Release dpLock for backend submission so sibling contexts are not serialized behind the device. */
    pthread_mutex_unlock(&dp->dpLock);

    uint32_t committed = 0u;
    for (uint32_t i = 0u; i < cmds->count; ++i) {
        uint64_t fence = 0ull;
        int32_t rc = priv->backend.submit_command(priv->backend.userCtx,
                                                  backendDev,
                                                  &descs[i],
                                                  &fence);
        if (rc == GARNET_AVD_OK && (fence == 0ull || fence == UINT64_MAX)) {
            rc = GARNET_AVD_ERR_CONTEXT_FAIL;
        }
        if (rc != GARNET_AVD_OK) {
            failRc = rc;
            break;
        }
        fences[i] = fence;
        committed = i + 1u;
    }

    if (failRc != GARNET_AVD_OK) {
        if (priv->backend.release_fence) {
            for (uint32_t k = 0u; k < committed; ++k) {
                priv->backend.release_fence(priv->backend.userCtx, backendDev, fences[k]);
            }
        }
        pthread_mutex_lock(&dp->dpLock);
        for (uint32_t k = 0u; k < allocatedTokens; ++k) {
            tokens[k]->active = false;
            tokens[k]->querying = false;
            tokens[k]->fence = 0ull;
            priv_release_device(priv);
        }
        priv_release_device(priv);
        dp->activeSubmits = 0u;
        pthread_cond_broadcast(&dp->dpCond);
        pthread_mutex_unlock(&dp->dpLock);
        for (uint32_t k = 0u; k < cmds->count; ++k) free(descs[k].ownedBitstream);
        free(descs);
        return failRc;
    }

    pthread_mutex_lock(&dp->dpLock);
    for (uint32_t i = 0u; i < cmds->count; ++i) {
        tokens[i]->fence = fences[i];
        outTokens->tokens[i] = tokens[i];
    }
    priv_release_device(priv);
    dp->activeSubmits = 0u;
    pthread_cond_broadcast(&dp->dpCond);
    pthread_mutex_unlock(&dp->dpLock);
    for (uint32_t i = 0u; i < cmds->count; ++i) free(descs[i].ownedBitstream);
    free(descs);
    return GARNET_AVD_OK;

fail_pre_submit:
    {
        void *dev = NULL;
        bool pinned = false;
        if (failureCount > 0u && priv->backend.notify_decode_failure) {
            pinned = priv_pin_active_device(priv, &dev);
        }
        pthread_mutex_unlock(&dp->dpLock);
        /* Notify decode failure outside dpLock so the backend can safely lock surfaces. */
        if (pinned) {
            for (uint32_t k = 0u; k < failureCount; ++k) {
                priv->backend.notify_decode_failure(priv->backend.userCtx,
                                                    dev,
                                                    failures[k].route,
                                                    failures[k].codecParams,
                                                    failures[k].chainedOutputCmd,
                                                    failures[k].width,
                                                    failures[k].height,
                                                    failures[k].dstFourCC);
            }
            priv_release_device(priv);
        }
    }
    pthread_mutex_lock(&dp->dpLock);
    dp->activeSubmits = 0u;
    pthread_cond_broadcast(&dp->dpCond);
    pthread_mutex_unlock(&dp->dpLock);
    for (uint32_t i = 0u; i < cmds->count; ++i) free(descs[i].ownedBitstream);
    free(descs);
    return failRc;
}

static int32_t avd_query_command_completion(struct garnet_avd_data_path *dp,
                                            struct garnet_avd_command_query_list *io) {
    if (!dp || !io || !dp->owner) return GARNET_AVD_ERR_INVALID_ARG;
    if (io->count > GARNET_AVD_MAX_TOKENS) return GARNET_AVD_ERR_INVALID_ARG;
    if (io->count > 0u && !io->items) return GARNET_AVD_ERR_INVALID_ARG;
    if (io->count == 0u) return GARNET_AVD_OK;

    struct garnet_avd_private *priv = dp->owner;
    struct {
        struct garnet_avd_cmd_token *tok;
        uint64_t fence;
        bool wait;
        uint32_t status;
        uint32_t detail;
    } pending[GARNET_AVD_MAX_TOKENS];

    pthread_mutex_lock(&dp->dpLock);
    /* Validate all tokens and reject duplicate or concurrently-queried entries before dispatching. */
    for (uint32_t i = 0u; i < io->count; ++i) {
        struct garnet_avd_cmd_token *tok = lookup_token_slot(dp, io->items[i].token);
        if (!tok || !tok->active || tok->querying) {
            pthread_mutex_unlock(&dp->dpLock);
            return GARNET_AVD_ERR_INVALID_ARG;
        }
        for (uint32_t j = 0u; j < i; ++j) {
            if (io->items[j].token == io->items[i].token) {
                pthread_mutex_unlock(&dp->dpLock);
                return GARNET_AVD_ERR_INVALID_ARG;
            }
        }
        pending[i].tok = tok;
        pending[i].fence = tok->fence;
        pending[i].wait = (io->items[i].waitMode != 0u);
        pending[i].status = GARNET_AVD_CMD_STATUS_FAILED;
        pending[i].detail = 4u;
    }

    if (!priv->backend.query_fence) {
        io->items[0].outStatus = GARNET_AVD_CMD_STATUS_FAILED;
        io->items[0].outDetail = 4u;
        pthread_mutex_unlock(&dp->dpLock);
        return GARNET_AVD_ERR_UNSUPPORTED;
    }

    void *backendDev = NULL;
    if (!priv_pin_active_device(priv, &backendDev)) {
        pthread_mutex_unlock(&dp->dpLock);
        return GARNET_AVD_ERR_CONTEXT_FAIL;
    }

    for (uint32_t i = 0u; i < io->count; ++i) {
        pending[i].tok->querying = true;
    }
    dp->activeSyncOps++;
    /* Release dpLock while waiting on GPU fences so sibling contexts proceed concurrently. */
    pthread_mutex_unlock(&dp->dpLock);

    for (uint32_t i = 0u; i < io->count; ++i) {
        uint32_t status = GARNET_AVD_CMD_STATUS_FAILED;
        const int32_t rc = priv->backend.query_fence(priv->backend.userCtx,
                                                     backendDev,
                                                     pending[i].fence,
                                                     pending[i].wait,
                                                     &status);
        pending[i].status = (rc == GARNET_AVD_OK) ? status : GARNET_AVD_CMD_STATUS_FAILED;
        pending[i].detail = (pending[i].status == GARNET_AVD_CMD_STATUS_COMPLETE) ? 0u : 4u;
    }

    pthread_mutex_lock(&dp->dpLock);
    for (uint32_t i = 0u; i < io->count; ++i) {
        io->items[i].outStatus = pending[i].status;
        io->items[i].outDetail = pending[i].detail;
        pending[i].tok->querying = false;
        if ((pending[i].status == GARNET_AVD_CMD_STATUS_COMPLETE ||
             pending[i].status == GARNET_AVD_CMD_STATUS_FAILED) &&
            pending[i].tok->active) {
            pending[i].tok->active = false;
            priv_release_device(priv);
        }
    }
    priv_release_device(priv);
    if (dp->activeSyncOps > 0u) dp->activeSyncOps--;
    pthread_cond_broadcast(&dp->dpCond);
    pthread_mutex_unlock(&dp->dpLock);
    return GARNET_AVD_OK;
}

static int32_t avd_set_function_parameter(struct garnet_avd_data_path *dp,
                                          const struct garnet_avd_function_param_list *in) {
    if (!dp || !in || !dp->owner) return GARNET_AVD_ERR_INVALID_ARG;
    if (in->count > 0u && !in->items) return GARNET_AVD_ERR_INVALID_ARG;
    pthread_mutex_lock(&dp->dpLock);
    for (uint32_t i = 0u; i < in->count; ++i) {
        const struct garnet_avd_function_param *p = &in->items[i];
        const enum garnet_avd_route route =
            garnet_avd_classify_route(p->domain, p->functionBit, dp->owner->allowEncode);
        if (route == GARNET_AVD_ROUTE_REJECT) {
            pthread_mutex_unlock(&dp->dpLock);
            return GARNET_AVD_ERR_UNSUPPORTED;
        }
        if (p->mediaContext) {
            struct garnet_avd_media_ctx *ctx = lookup_ctx_slot(dp, p->mediaContext);
            if (!ctx || !ctx->active || ctx->route != route) {
                pthread_mutex_unlock(&dp->dpLock);
                return GARNET_AVD_ERR_INVALID_ARG;
            }
        }
    }
    pthread_mutex_unlock(&dp->dpLock);
    return GARNET_AVD_OK;
}

static int32_t avd_get_function_parameter(struct garnet_avd_data_path *dp,
                                          struct garnet_avd_function_param_list *io) {
    if (!dp || !io || !dp->owner) return GARNET_AVD_ERR_INVALID_ARG;
    if (io->count > 0u && !io->items) return GARNET_AVD_ERR_INVALID_ARG;
    pthread_mutex_lock(&dp->dpLock);
    for (uint32_t i = 0u; i < io->count; ++i) {
        struct garnet_avd_function_param *p = &io->items[i];
        const enum garnet_avd_route route =
            garnet_avd_classify_route(p->domain, p->functionBit, dp->owner->allowEncode);
        if (route == GARNET_AVD_ROUTE_REJECT) {
            pthread_mutex_unlock(&dp->dpLock);
            return GARNET_AVD_ERR_UNSUPPORTED;
        }
        if (p->mediaContext) {
            struct garnet_avd_media_ctx *ctx = lookup_ctx_slot(dp, p->mediaContext);
            if (!ctx || !ctx->active || ctx->route != route) {
                pthread_mutex_unlock(&dp->dpLock);
                return GARNET_AVD_ERR_INVALID_ARG;
            }
        }
        /* AMDRadeonVADriver2 slot 14 populates 0x1c-byte tile/canvas alignment only for decode + tag 0x0b. */
        if (p->domain == GARNET_AVD_DOMAIN_DECODE && p->paramTag == GARNET_AVD_FPARAM_CAPS) {
            if (!p->paramData) {
                pthread_mutex_unlock(&dp->dpLock);
                return GARNET_AVD_ERR_INVALID_ARG;
            }
            struct garnet_avd_tile_caps tileCaps;
            if (!garnet_avd_tile_caps_for_route(route, &tileCaps)) {
                pthread_mutex_unlock(&dp->dpLock);
                return GARNET_AVD_ERR_UNSUPPORTED;
            }
            memcpy(p->paramData, &tileCaps, sizeof(tileCaps));
        }
    }
    pthread_mutex_unlock(&dp->dpLock);
    return GARNET_AVD_OK;
}

static int32_t avd_set_driver_parameter(struct garnet_avd_data_path *dp,
                                        const struct garnet_avd_driver_param_list *in) {
    if (!dp || !in) return GARNET_AVD_ERR_INVALID_ARG;
    if (in->count > 0u && !in->items) return GARNET_AVD_ERR_INVALID_ARG;
    for (uint32_t i = 0u; i < in->count; ++i) {
        const uint32_t tag = in->items[i].tag;
        if (tag != 1u && tag != 7u && tag != 13u && tag != 0xffu) {
            return GARNET_AVD_ERR_UNSUPPORTED;
        }
    }
    return GARNET_AVD_OK;
}

static int32_t avd_get_driver_parameter(struct garnet_avd_data_path *dp,
                                        struct garnet_avd_driver_param_list *io) {
    if (!dp || !io || !dp->owner) return GARNET_AVD_ERR_INVALID_ARG;
    if (io->count > 0u && !io->items) return GARNET_AVD_ERR_INVALID_ARG;
    for (uint32_t i = 0u; i < io->count; ++i) {
        struct garnet_avd_driver_param *p = &io->items[i];
        switch (p->tag) {
        case GARNET_AVD_DPARAM_CAPS_TABLE:
            p->value = &dp->owner->capsTable;
            break;
        default:
            /* Fail closed on driver parameter tags whose output layouts are not yet verified. */
            return GARNET_AVD_ERR_UNSUPPORTED;
        }
    }
    return GARNET_AVD_OK;
}

__attribute__((visibility("default")))
int32_t AVD_CreateAVDAccelerator(struct garnet_avd_accelerator **outAccelerator,
                                 const struct garnet_avd_create_input *createInput,
                                 struct garnet_avd_driver_capability *outCapability) {
    if (!outAccelerator) return GARNET_AVD_ERR_INVALID_ARG;
    *outAccelerator = NULL;
    if (!createInput || !outCapability) return GARNET_AVD_ERR_INVALID_ARG;

    uint32_t service = 0u;
    if (!garnet_avd_validate_create_input(createInput, &service)) {
        return GARNET_AVD_ERR_INVALID_ARG;
    }

    struct garnet_va_gva_backend backend = garnet_active_backend();
    if (!backend.probe) return GARNET_AVD_ERR_UNSUPPORTED;

    struct garnet_gva_probe_state probeState;
    memset(&probeState, 0, sizeof(probeState));
    uint32_t rendererId = 0u;
    bool allowEncode = false;
    if (!backend.probe(backend.userCtx, service, &probeState, &rendererId, &allowEncode)) {
        return GARNET_AVD_ERR_UNSUPPORTED;
    }
    if (!garnet_avd_probe_ready(&probeState, rendererId, GARNET_AVD_VERIFIED_OS_MINOR_MAX)) {
        return GARNET_AVD_ERR_UNSUPPORTED;
    }

    struct garnet_avd_accelerator *accel =
        (struct garnet_avd_accelerator *)calloc(1, sizeof(*accel));
    struct garnet_avd_private *priv =
        (struct garnet_avd_private *)calloc(1, sizeof(*priv));
    if (!accel || !priv) {
        free(accel);
        free(priv);
        return GARNET_AVD_ERR_ALLOC;
    }

    if (pthread_mutex_init(&priv->devLock, NULL) != 0) {
        free(accel);
        free(priv);
        return GARNET_AVD_ERR_ALLOC;
    }

    priv->backend = backend;
    priv->service = service;
    priv->rendererId = rendererId;
    priv->allowEncode = allowEncode;
    priv->activeDeviceRefs = 0u;
    priv->backendDev = NULL;
    init_caps_table(priv);

    accel->driverPrivate = priv;
    accel->createDataPath = avd_create_data_path;
    accel->destroyDataPath = avd_destroy_data_path;
    accel->createMediaContexts = avd_create_media_contexts;
    accel->deleteMediaContexts = avd_delete_media_contexts;
    accel->getBufferPoolInfo = avd_get_buffer_pool_info;
    accel->allocateBufferPool = avd_allocate_buffer_pool;
    accel->freeBufferPool = avd_free_buffer_pool;
    accel->getSurfaceAlignment = avd_get_surface_alignment;
    accel->allocateSurfacePool = avd_allocate_surface_pool;
    accel->freeSurfacePool = avd_free_surface_pool;
    accel->scheduleCommands = avd_schedule_commands;
    accel->queryCommandCompletion = avd_query_command_completion;
    accel->setFunctionParameter = avd_set_function_parameter;
    accel->getFunctionParameter = avd_get_function_parameter;
    accel->setDriverParameter = avd_set_driver_parameter;
    accel->getDriverParameter = avd_get_driver_parameter;

    memset(outCapability, 0, sizeof(*outCapability));
    outCapability->rendererID = rendererId;
    outCapability->flags = 0u;
    outCapability->capsTable = &priv->capsTable;
    outCapability->apiVersion = GARNET_AVD_API_VERSION;
    memcpy(outCapability->driverName, GARNET_AVD_DRIVER_NAME, sizeof(outCapability->driverName));

    *outAccelerator = accel;
    return GARNET_AVD_OK;
}

__attribute__((visibility("default")))
int32_t AVD_DestroyAVDAccelerator(struct garnet_avd_accelerator *accelerator) {
    if (!accelerator) return GARNET_AVD_OK;
    struct garnet_avd_private *priv = (struct garnet_avd_private *)accelerator->driverPrivate;
    if (priv) {
        pthread_mutex_lock(&priv->devLock);
        void *dev = priv->backendDev;
        priv->backendDev = NULL;
        priv->activeDeviceRefs = 0u;
        pthread_mutex_unlock(&priv->devLock);
        if (priv->backend.close_device && dev) {
            priv->backend.close_device(priv->backend.userCtx, dev);
        }
        pthread_mutex_destroy(&priv->devLock);
        free(priv);
    }
    free(accelerator);
    return GARNET_AVD_OK;
}
