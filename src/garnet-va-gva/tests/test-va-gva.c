#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "garnet_va_gva_bridge.h"
#include "garnet_va_gva_parameters.h"
#include "garnet_vt_h264.h"
#include "garnet_vt_h265.h"
#include "amd/garnet_vcn_queue_pure.h"

struct mock_ctx_obj {
    enum garnet_avd_route route;
    uint32_t width;
    uint32_t height;
    uint32_t bitDepth;
};

struct mock_backend_state {
    pthread_mutex_t lock;
    struct garnet_gva_probe_state probe;
    uint32_t rendererId;
    bool allowEncode;
    bool probeOk;
    bool verifyTaggedPayload;
    int32_t openRc;
    int32_t createCtxFailAt; /* 1-based index to force create_context failure, 0 = none */
    int32_t submitRc;
    uint32_t queryStatus;

    int openCalls;
    int closeCalls;
    int createCtxCalls;
    int destroyCtxCalls;
    int submitCalls;
    int queryCalls;
    int notifyFailureCalls;
    enum garnet_avd_route lastRoute;
    enum garnet_avd_route lastNotifyRoute;
    const void *lastNotifyCodecParams;
    const struct garnet_avd_command *lastNotifyChainedOutputCmd;
    uint32_t lastNotifyWidth;
    uint32_t lastNotifyHeight;
    uint32_t lastNotifyDstFourCC;
    const void *lastBitstreamData;
    uint8_t lastBitstreamBuf[16384];
    uint32_t lastBitstreamBufBytes;
    uint32_t lastBitstreamOffset;
    uint32_t lastBitstreamBytes;
    uint32_t lastPoolType;
    uint32_t lastPoolIndex;
    bool lastHasPoolRef;
    void *lastOutputSurfaceRef;
    void *lastInputSurfaceRef;
    uint32_t lastTileOffsetX;
    uint32_t lastTileOffsetY;
    uint32_t lastPicWidth;
    uint32_t lastPicHeight;
    uint32_t lastSliceCount;
    uint32_t lastSliceOffsets[4];
    uint8_t *lastEncodeOutData;
    uint32_t lastEncodeOutCapacity;
    uint32_t *lastEncodeRingDst;
    bool lastForceKeyframe;
    uint32_t lastEncodeQp;
    uint32_t lastEncodeProfileIdc;
    uint32_t *lastEncodeFeedbackBitsDst;
    uint64_t nextFence;
};

static struct garnet_gva_probe_state make_valid_probe(void) {
    struct garnet_gva_probe_state st;
    memset(&st, 0, sizeof(st));
    st.os = garnet_gva_parse_os_version("26.7.2");
    st.abiMinor = 15u;
    st.infoFlags = GM_GRNT_INFO_FLAG_VIDEO | GM_GRNT_INFO_FLAG_READY;
    st.budgetFlags = GARNET_VT_BUDGET_APP;
    st.resolvedSymbols = GARNET_GVA_SYM_REQUIRED_DECODE;
    st.expectedStructBytes = GARNET_AVD_ACCELERATOR_BYTES;
    st.observedStructBytes = sizeof(struct garnet_avd_accelerator);
    st.bundleVerified = true;
    st.gvaOptIn = true;
    st.vtDisabled = false;
    return st;
}

static void init_mock_state(struct mock_backend_state *m) {
    memset(m, 0, sizeof(*m));
    pthread_mutex_init(&m->lock, NULL);
    m->probe = make_valid_probe();
    m->rendererId = GARNET_AVD_RENDERER_ID_AMD;
    m->allowEncode = false;
    m->probeOk = true;
    m->openRc = GARNET_AVD_OK;
    m->submitRc = GARNET_AVD_OK;
    m->queryStatus = GARNET_AVD_CMD_STATUS_COMPLETE;
    m->nextFence = 100ull;
}

static bool mock_probe(void *userCtx,
                       uint32_t service,
                       struct garnet_gva_probe_state *outState,
                       uint32_t *outRendererId,
                       bool *outAllowEncode) {
    (void)service;
    struct mock_backend_state *m = (struct mock_backend_state *)userCtx;
    if (!m->probeOk) return false;
    *outState = m->probe;
    *outRendererId = m->rendererId;
    *outAllowEncode = m->allowEncode;
    return true;
}

static int32_t mock_open_device(void *userCtx, uint32_t service, void **outDev) {
    (void)service;
    struct mock_backend_state *m = (struct mock_backend_state *)userCtx;
    pthread_mutex_lock(&m->lock);
    m->openCalls++;
    int32_t rc = m->openRc;
    pthread_mutex_unlock(&m->lock);
    if (rc != GARNET_AVD_OK) return rc;
    int *dev = (int *)calloc(1, sizeof(int));
    assert(dev != NULL);
    *dev = 42;
    *outDev = dev;
    return GARNET_AVD_OK;
}

static void mock_close_device(void *userCtx, void *dev) {
    struct mock_backend_state *m = (struct mock_backend_state *)userCtx;
    pthread_mutex_lock(&m->lock);
    m->closeCalls++;
    pthread_mutex_unlock(&m->lock);
    free(dev);
}

static int32_t mock_create_context(void *userCtx,
                                   void *dev,
                                   const struct garnet_va_gva_context_desc *desc,
                                   void **outCtx) {
    assert(dev != NULL);
    struct mock_backend_state *m = (struct mock_backend_state *)userCtx;
    pthread_mutex_lock(&m->lock);
    m->createCtxCalls++;
    bool fail = (m->createCtxFailAt > 0 && m->createCtxCalls == m->createCtxFailAt);
    pthread_mutex_unlock(&m->lock);
    if (fail) {
        return GARNET_AVD_ERR_CONTEXT_FAIL;
    }
    struct mock_ctx_obj *obj = (struct mock_ctx_obj *)calloc(1, sizeof(*obj));
    assert(obj != NULL);
    obj->route = desc->route;
    obj->width = desc->width;
    obj->height = desc->height;
    obj->bitDepth = desc->bitDepth;
    *outCtx = obj;
    return GARNET_AVD_OK;
}

static void mock_destroy_context(void *userCtx, void *dev, void *ctx) {
    assert(dev != NULL);
    struct mock_backend_state *m = (struct mock_backend_state *)userCtx;
    pthread_mutex_lock(&m->lock);
    m->destroyCtxCalls++;
    pthread_mutex_unlock(&m->lock);
    free(ctx);
}

static int32_t mock_submit_command(void *userCtx,
                                   void *dev,
                                   const struct garnet_va_gva_submit_desc *desc,
                                   uint64_t *outFence) {
    assert(dev != NULL);
    assert(desc != NULL);
    assert(desc->backendContext != NULL);
    struct mock_backend_state *m = (struct mock_backend_state *)userCtx;
    pthread_mutex_lock(&m->lock);
    m->submitCalls++;
    m->lastRoute = desc->route;
    m->lastBitstreamData = desc->bitstreamData;
    m->lastBitstreamBufBytes = desc->bitstreamBytes;
    if (desc->bitstreamData && desc->bitstreamBytes <= sizeof(m->lastBitstreamBuf)) {
        memcpy(m->lastBitstreamBuf, desc->bitstreamData, desc->bitstreamBytes);
    }
    m->lastBitstreamOffset = desc->bitstreamOffset;
    m->lastBitstreamBytes = desc->bitstreamBytes;
    m->lastPoolType = desc->poolType;
    m->lastPoolIndex = desc->poolIndex;
    m->lastHasPoolRef = desc->hasPoolRef;
    m->lastOutputSurfaceRef = desc->outputSurfaceRef;
    m->lastInputSurfaceRef = desc->inputSurfaceRef;
    m->lastTileOffsetX = desc->tileOffsetX;
    m->lastTileOffsetY = desc->tileOffsetY;
    m->lastPicWidth = desc->picWidth;
    m->lastPicHeight = desc->picHeight;
    m->lastSliceCount = desc->sliceCount;
    for (uint32_t s = 0u; s < 4u; ++s) {
        m->lastSliceOffsets[s] = (s < desc->sliceCount) ? desc->sliceOffsets[s] : 0u;
    }
    m->lastEncodeOutData = desc->encodeOutData;
    m->lastEncodeOutCapacity = desc->encodeOutCapacity;
    m->lastEncodeRingDst = desc->encodeRingDst;
    m->lastForceKeyframe = desc->forceKeyframe;
    m->lastEncodeQp = desc->encodeQp;
    m->lastEncodeProfileIdc = desc->encodeProfileIdc;
    m->lastEncodeFeedbackBitsDst = desc->encodeFeedbackBitsDst;
    const bool verifyPayload = m->verifyTaggedPayload;
    const int32_t submitRc = m->submitRc;
    uint64_t fence = 0ull;
    if (submitRc == GARNET_AVD_OK) {
        fence = ++m->nextFence;
    }
    pthread_mutex_unlock(&m->lock);

    if (verifyPayload) {
        const struct mock_ctx_obj *ctx = (const struct mock_ctx_obj *)desc->backendContext;
        const uint8_t expectedByte = (uint8_t)(0x30u + ((ctx->width - 1024u) / 16u));
        assert(desc->hasPoolRef);
        assert(desc->bitstreamData != NULL);
        assert(desc->bitstreamBytes == 512u);
        const uint8_t *bytes = (const uint8_t *)desc->bitstreamData;
        for (uint32_t i = 0u; i < desc->bitstreamBytes; ++i) {
            assert(bytes[i] == expectedByte);
        }
    }
    if (submitRc != GARNET_AVD_OK) return submitRc;
    *outFence = fence;
    return GARNET_AVD_OK;
}

static void mock_notify_decode_failure(void *userCtx,
                                       void *devPtr,
                                       enum garnet_avd_route route,
                                       const void *codecParams,
                                       const struct garnet_avd_command *chainedOutputCmd,
                                       uint32_t width,
                                       uint32_t height,
                                       uint32_t dstFourCC) {
    assert(devPtr != NULL);
    struct mock_backend_state *m = (struct mock_backend_state *)userCtx;
    assert(m != NULL);
    pthread_mutex_lock(&m->lock);
    m->notifyFailureCalls++;
    m->lastNotifyRoute = route;
    m->lastNotifyCodecParams = codecParams;
    m->lastNotifyChainedOutputCmd = chainedOutputCmd;
    m->lastNotifyWidth = width;
    m->lastNotifyHeight = height;
    m->lastNotifyDstFourCC = dstFourCC;
    pthread_mutex_unlock(&m->lock);
}

static int32_t mock_query_fence(void *userCtx,
                                void *dev,
                                uint64_t fence,
                                bool wait,
                                uint32_t *outStatus) {
    assert(dev != NULL);
    assert(fence > 100ull);
    (void)wait;
    struct mock_backend_state *m = (struct mock_backend_state *)userCtx;
    pthread_mutex_lock(&m->lock);
    m->queryCalls++;
    *outStatus = m->queryStatus;
    pthread_mutex_unlock(&m->lock);
    return GARNET_AVD_OK;
}

static struct garnet_va_gva_backend make_mock_backend(struct mock_backend_state *m) {
    struct garnet_va_gva_backend b;
    memset(&b, 0, sizeof(b));
    b.userCtx = m;
    b.probe = mock_probe;
    b.open_device = mock_open_device;
    b.close_device = mock_close_device;
    b.create_context = mock_create_context;
    b.destroy_context = mock_destroy_context;
    b.submit_command = mock_submit_command;
    b.query_fence = mock_query_fence;
    b.notify_decode_failure = mock_notify_decode_failure;
    return b;
}

struct test_h264_slice_entry {
    uint32_t sliceBytes;
    uint32_t sliceOffset;
};

struct test_h264_dec_fixture {
    uint8_t params[0x2b8];
    struct test_h264_slice_entry slices[4];
    const struct test_h264_slice_entry *slicePtrs[4];
};

static void init_h264_dec_fixture(struct test_h264_dec_fixture *f,
                                  uint32_t poolType,
                                  uint32_t poolIndex,
                                  uint32_t sliceOffset,
                                  uint32_t sliceBytes) {
    memset(f, 0, sizeof(*f));
    f->slices[0].sliceBytes = sliceBytes;
    f->slices[0].sliceOffset = sliceOffset;
    f->slicePtrs[0] = &f->slices[0];
    uint32_t sliceCount = 1u;
    const void *ptrsAddr = f->slicePtrs;
    memcpy(f->params + GARNET_AVD_H264_DEC_POOL_TYPE_OFF, &poolType, sizeof(poolType));
    memcpy(f->params + GARNET_AVD_H264_DEC_POOL_INDEX_OFF, &poolIndex, sizeof(poolIndex));
    memcpy(f->params + GARNET_AVD_H264_DEC_SLICE_COUNT_OFF, &sliceCount, sizeof(sliceCount));
    memcpy(f->params + GARNET_AVD_H264_DEC_SLICE_PTRS_OFF, &ptrsAddr, sizeof(ptrsAddr));
}

static void test_abi_layouts(void) {
    assert(sizeof(struct garnet_avd_create_input) == 0x28u);
    assert(sizeof(struct garnet_avd_engine_info) == 0x98u);
    assert(sizeof(struct garnet_avd_media_function_cap) == 0x438u);
    assert(sizeof(struct garnet_avd_device_caps_table) == 0x20u);
    assert(sizeof(struct garnet_avd_driver_capability) == 0x128u);
    assert(sizeof(struct garnet_avd_accelerator) == 0x88u);

    assert(offsetof(struct garnet_avd_accelerator, createDataPath) == 0x08u);
    assert(offsetof(struct garnet_avd_accelerator, scheduleCommands) == 0x58u);
    assert(offsetof(struct garnet_avd_accelerator, getDriverParameter) == 0x80u);
    assert(offsetof(struct garnet_avd_driver_capability, capsTable) == 0x08u);
    assert(offsetof(struct garnet_avd_driver_capability, apiVersion) == 0x10u);
    assert(offsetof(struct garnet_avd_driver_capability, driverName) == 0x1cu);
    assert(offsetof(struct garnet_avd_media_function_cap, inputs) == 0x2cu);
    assert(offsetof(struct garnet_avd_media_function_cap, outputFormatCount) == 0x22cu);
    assert(offsetof(struct garnet_avd_media_function_cap, outputs) == 0x230u);
    assert(offsetof(struct garnet_avd_media_function_cap, chainedNext) == 0x430u);
    assert(sizeof(struct garnet_avd_buffer_pool_info) == 0x34u);
    assert(offsetof(struct garnet_avd_buffer_pool_info, minBuffers) == 0x1cu);
    assert(offsetof(struct garnet_avd_buffer_pool_info, alignment) == 0x30u);
}

static void test_route_policy(void) {
    /* H.264 & HEVC decode always routed; VP9/AV1/MPEG2/VC1/JPEG rejected. */
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_DECODE, GARNET_AVD_DEC_H264, false) ==
           GARNET_AVD_ROUTE_H264_DECODE);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_DECODE, GARNET_AVD_DEC_HEVC, false) ==
           GARNET_AVD_ROUTE_HEVC_DECODE);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_DECODE, GARNET_AVD_DEC_VP9, true) ==
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_DECODE, 0x02000000ull, true) == /* AV1/unknown */
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_DECODE, GARNET_AVD_DEC_MPEG2, true) ==
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_DECODE, GARNET_AVD_DEC_VC1, true) ==
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_DECODE, GARNET_AVD_DEC_JPEG, true) ==
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route_ex(GARNET_AVD_DOMAIN_DECODE, GARNET_AVD_DEC_JPEG, false, false) ==
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route_ex(GARNET_AVD_DOMAIN_DECODE, GARNET_AVD_DEC_JPEG, false, true) ==
           GARNET_AVD_ROUTE_JPEG_DECODE);

    /* Encode (domain=0x20, H.264=0x800, HEVC=0x1000) gated strictly behind allowEncode. */
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_ENCODE, GARNET_AVD_ENC_H264, false) ==
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_ENCODE, GARNET_AVD_ENC_HEVC, false) ==
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_ENCODE, GARNET_AVD_ENC_H264, true) ==
           GARNET_AVD_ROUTE_H264_ENCODE);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_ENCODE, GARNET_AVD_ENC_HEVC, true) ==
           GARNET_AVD_ROUTE_HEVC_ENCODE);
    /* Legacy swapped domain=0x02 encode bitmasks must be rejected. */
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_GFX_POSTPROC, 0x20ull, true) ==
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_GFX_POSTPROC, 0x40000000ull, true) ==
           GARNET_AVD_ROUTE_REJECT);

    /* Postproc (0x10/1, 0x10/0x20) and graphics engine postproc (0x02/0x10) allowed. */
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_POSTPROC, GARNET_AVD_PP_OUTPUT, false) ==
           GARNET_AVD_ROUTE_NV12_POSTPROC);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_GFX_POSTPROC, GARNET_AVD_GFX_PP_CONVERT, false) ==
           GARNET_AVD_ROUTE_NV12_POSTPROC);

    /* Domain 0x80 is ALWAYS rejected for command routing; clear 0x80/1 -> decode allowed only in context discovery. */
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_CHAIN, GARNET_AVD_CHAIN_CLEAR, true) ==
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_DRM, GARNET_AVD_DEC_H264, true) ==
           GARNET_AVD_ROUTE_REJECT);

    struct garnet_avd_context_config decH264 = {
        .domain = GARNET_AVD_DOMAIN_DECODE, .functionBit = GARNET_AVD_DEC_H264,
    };
    struct garnet_avd_context_config decHevc = {
        .domain = GARNET_AVD_DOMAIN_DECODE, .functionBit = GARNET_AVD_DEC_HEVC,
    };
    struct garnet_avd_context_config decVp9 = {
        .domain = GARNET_AVD_DOMAIN_DECODE, .functionBit = GARNET_AVD_DEC_VP9,
    };
    struct garnet_avd_context_config clearChain = {
        .domain = GARNET_AVD_DOMAIN_CHAIN,
        .functionBit = GARNET_AVD_CHAIN_CLEAR,
        .param1 = 0u,
        .chainedNext = &decH264,
    };
    assert(garnet_avd_classify_context(&clearChain, false) == GARNET_AVD_ROUTE_CLEAR_CHAIN);
    clearChain.chainedNext = &decHevc;
    assert(garnet_avd_classify_context(&clearChain, false) == GARNET_AVD_ROUTE_CLEAR_CHAIN);
    /* Clear chains allow non-zero bandwidth weight in param1; DRM subtypes / non-decode fail closed. */
    clearChain.chainedNext = &decVp9;
    assert(garnet_avd_classify_context(&clearChain, true) == GARNET_AVD_ROUTE_REJECT);
    clearChain.chainedNext = NULL;
    assert(garnet_avd_classify_context(&clearChain, true) == GARNET_AVD_ROUTE_REJECT);
    clearChain.chainedNext = &decH264;
    clearChain.param1 = 0x59a6000u;
    decH264.param1 = 0x59a6000u;
    assert(garnet_avd_classify_context(&clearChain, true) == GARNET_AVD_ROUTE_CLEAR_CHAIN);
    clearChain.functionBit = 2ull; /* DRM subtype != CLEAR */
    assert(garnet_avd_classify_context(&clearChain, true) == GARNET_AVD_ROUTE_REJECT);
    clearChain.functionBit = GARNET_AVD_CHAIN_CLEAR;
    struct garnet_avd_context_config nested = {
        .domain = GARNET_AVD_DOMAIN_DECODE, .functionBit = GARNET_AVD_DEC_H264,
    };
    decH264.chainedNext = &nested; /* nested chain rejected */
    assert(garnet_avd_classify_context(&clearChain, true) == GARNET_AVD_ROUTE_REJECT);
}

static void test_fail_closed_guards(void) {
    uint32_t services[2] = { 0x1001u, 0x1002u };
    struct garnet_avd_create_input in;
    memset(&in, 0, sizeof(in));
    in.selectedIndex = 0;
    in.services = services;
    in.serviceMask = 1u;

    struct garnet_avd_accelerator *accel = NULL;
    struct garnet_avd_driver_capability cap;
    memset(&cap, 0, sizeof(cap));

    /* Default non-macOS backend without mock must fail closed. */
    garnet_va_gva_set_backend(NULL);
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);
    assert(accel == NULL);

    /* Argument validation failures. */
    assert(AVD_CreateAVDAccelerator(NULL, &in, &cap) == GARNET_AVD_ERR_INVALID_ARG);
    assert(AVD_CreateAVDAccelerator(&accel, NULL, &cap) == GARNET_AVD_ERR_INVALID_ARG);
    assert(AVD_CreateAVDAccelerator(&accel, &in, NULL) == GARNET_AVD_ERR_INVALID_ARG);

    struct garnet_avd_create_input badIn = in;
    badIn.selectedIndex = -1;
    assert(AVD_CreateAVDAccelerator(&accel, &badIn, &cap) == GARNET_AVD_ERR_INVALID_ARG);
    badIn = in;
    badIn.selectedIndex = 1; /* bit 1 not set in serviceMask */
    assert(AVD_CreateAVDAccelerator(&accel, &badIn, &cap) == GARNET_AVD_ERR_INVALID_ARG);
    uint32_t zeroSvc[1] = { 0u };
    badIn = in;
    badIn.services = zeroSvc;
    assert(AVD_CreateAVDAccelerator(&accel, &badIn, &cap) == GARNET_AVD_ERR_INVALID_ARG);

    /* Every single probe failure condition must refuse creation before open_device. */
    struct mock_backend_state m;
    struct garnet_va_gva_backend b = make_mock_backend(&m);
    garnet_va_gva_set_backend(&b);

    /* 1. gvaOptIn == false */
    init_mock_state(&m);
    m.probe.gvaOptIn = false;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);
    assert(m.openCalls == 0);

    /* 2. vtDisabled == true */
    init_mock_state(&m);
    m.probe.vtDisabled = true;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);
    assert(m.openCalls == 0);

    /* 3. OS major upgrade drift (27.0) and downgrade (25.9) and unverified minor (26.8) */
    init_mock_state(&m);
    m.probe.os = garnet_gva_parse_os_version("27.0.0");
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);
    init_mock_state(&m);
    m.probe.os = garnet_gva_parse_os_version("25.9.0");
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);
    init_mock_state(&m);
    m.probe.os = garnet_gva_parse_os_version("26.8.0");
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);
    assert(m.openCalls == 0);

    /* 4. Kernel ABI minor < 15 */
    init_mock_state(&m);
    m.probe.abiMinor = 14u;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);

    /* 5. Kernel HUNG / KILL_SWITCH / VT_DENIED / missing VIDEO / missing BUDGET_APP */
    const uint32_t badInfoFlags[] = {
        GM_GRNT_INFO_FLAG_VIDEO | GM_GRNT_INFO_FLAG_HUNG,
        GM_GRNT_INFO_FLAG_VIDEO | GARNET_VT_INFO_FLAG_KILL_SWITCH,
        GM_GRNT_INFO_FLAG_VIDEO | GARNET_VT_INFO_FLAG_VT_DENIED,
        0u,
    };
    for (size_t i = 0; i < sizeof(badInfoFlags) / sizeof(badInfoFlags[0]); ++i) {
        init_mock_state(&m);
        m.probe.infoFlags = badInfoFlags[i];
        assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);
    }
    init_mock_state(&m);
    m.probe.budgetFlags = 0u;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);

    /* 6. Missing symbol, struct-size mismatch, unverified bundle, non-whitelisted rendererID */
    init_mock_state(&m);
    m.probe.resolvedSymbols &= ~GARNET_GVA_SYM_DECODE_FRAME;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);

    init_mock_state(&m);
    m.probe.observedStructBytes = GARNET_AVD_ACCELERATOR_BYTES + 8u;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);

    init_mock_state(&m);
    m.probe.expectedStructBytes = 0x90u;
    m.probe.observedStructBytes = 0x90u;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);

    init_mock_state(&m);
    m.probe.bundleVerified = false;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);

    init_mock_state(&m);
    m.rendererId = 0x12345678u;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);
    assert(m.openCalls == 0);

    garnet_va_gva_set_backend(NULL);
}

static void test_mock_session_lifecycle(void) {
    struct mock_backend_state m;
    init_mock_state(&m);
    m.allowEncode = true;
    struct garnet_va_gva_backend b = make_mock_backend(&m);
    garnet_va_gva_set_backend(&b);

    uint32_t services[1] = { 0x2001u };
    struct garnet_avd_create_input in;
    memset(&in, 0, sizeof(in));
    in.selectedIndex = 0;
    in.services = services;
    in.serviceMask = 1u;

    struct garnet_avd_accelerator *accel = NULL;
    struct garnet_avd_driver_capability cap;
    memset(&cap, 0, sizeof(cap));

    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_OK);
    assert(accel != NULL);
    assert(m.openCalls == 0);
    assert(cap.rendererID == GARNET_AVD_RENDERER_ID_AMD);
    assert(cap.apiVersion == GARNET_AVD_API_VERSION);
    assert(strcmp(cap.driverName, GARNET_AVD_DRIVER_NAME) == 0);
    assert(cap.capsTable != NULL);
    /* Engines: vcn0 engine (id=4) + graphics engine (id=1). */
    assert(cap.capsTable->engineCount == 2u);
    assert(cap.capsTable->engines[0]->engineId == 4u &&
           strcmp(cap.capsTable->engines[0]->name, "vcn0 engine") == 0);
    assert(cap.capsTable->engines[1]->engineId == 1u &&
           strcmp(cap.capsTable->engines[1]->name, "graphics engine") == 0 &&
           cap.capsTable->engines[1]->bandwidth == 0x500000000ull);

    /* Functions: pp + gfxPp(0x02/0x10) + h264 dec + hevc dec + 2x 0x80/1 chains + h264/hevc enc (0x20). */
    assert(cap.capsTable->functionCount == 8u);
    assert(cap.capsTable->functions[1]->domain == GARNET_AVD_DOMAIN_GFX_POSTPROC &&
           cap.capsTable->functions[1]->functionBit == GARNET_AVD_GFX_PP_CONVERT &&
           cap.capsTable->functions[1]->engineId == 1u &&
           cap.capsTable->functions[1]->outputFormatCount == 1u &&
           cap.capsTable->functions[1]->outputs[0].fourcc == GARNET_AVD_FOURCC_NV12);
    assert(cap.capsTable->functions[2]->domain == GARNET_AVD_DOMAIN_DECODE &&
           cap.capsTable->functions[2]->functionBit == GARNET_AVD_DEC_H264 &&
           cap.capsTable->functions[2]->chainedNext == cap.capsTable->functions[0] &&
           cap.capsTable->functions[2]->outputFormatCount == 1u &&
           cap.capsTable->functions[2]->outputs[0].fourcc == GARNET_AVD_FOURCC_NV12);
    assert(cap.capsTable->functions[3]->domain == GARNET_AVD_DOMAIN_DECODE &&
           cap.capsTable->functions[3]->functionBit == GARNET_AVD_DEC_HEVC &&
           cap.capsTable->functions[3]->chainedNext == NULL &&
           cap.capsTable->functions[3]->outputFormatCount == 4u &&
           cap.capsTable->functions[3]->outputs[0].fourcc == GARNET_AVD_FOURCC_NV12 &&
           cap.capsTable->functions[3]->outputs[1].fourcc == GARNET_AVD_FOURCC_X420 &&
           cap.capsTable->functions[3]->outputs[2].fourcc == GARNET_AVD_FOURCC_420F &&
           cap.capsTable->functions[3]->outputs[3].fourcc == GARNET_AVD_FOURCC_XF20);
    assert(cap.capsTable->functions[4]->domain == GARNET_AVD_DOMAIN_CHAIN &&
           cap.capsTable->functions[4]->functionBit == GARNET_AVD_CHAIN_CLEAR &&
           cap.capsTable->functions[4]->inputs[0].fourcc == GARNET_AVD_FOURCC_RAWB &&
           cap.capsTable->functions[4]->outputs[0].fourcc == GARNET_AVD_FOURCC_RAWB &&
           cap.capsTable->functions[4]->chainedNext == cap.capsTable->functions[2]);
    assert(cap.capsTable->functions[5]->domain == GARNET_AVD_DOMAIN_CHAIN &&
           cap.capsTable->functions[5]->functionBit == GARNET_AVD_CHAIN_CLEAR &&
           cap.capsTable->functions[5]->chainedNext == cap.capsTable->functions[3]);
    assert(cap.capsTable->functions[6]->domain == GARNET_AVD_DOMAIN_ENCODE &&
           cap.capsTable->functions[6]->functionBit == GARNET_AVD_ENC_H264 &&
           cap.capsTable->functions[6]->inputs[0].fourcc == GARNET_AVD_FOURCC_NV12 &&
           cap.capsTable->functions[6]->outputs[0].fourcc == GARNET_AVD_FOURCC_RAWB);
    assert(cap.capsTable->functions[7]->domain == GARNET_AVD_DOMAIN_ENCODE &&
           cap.capsTable->functions[7]->functionBit == GARNET_AVD_ENC_HEVC &&
           cap.capsTable->functions[7]->outputs[0].fourcc == GARNET_AVD_FOURCC_RAWB);

    /* CreateDataPath */
    struct garnet_avd_data_path *dp = NULL;
    struct garnet_avd_data_path_create_input dpIn = { .flags = 0u, .accelerator = accel };
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);
    assert(dp != NULL);

    /* GetSurfaceAlignment: NV12/420f (8-bit) and x420/xf20 (10-bit) succeed; 2vuy fails. */
    uint32_t outW[2] = {0}, outH[2] = {0}, outS[2] = {0}, outA[2] = {0};
    struct garnet_avd_surface_alignment alignIo;
    memset(&alignIo, 0, sizeof(alignIo));
    alignIo.domain = GARNET_AVD_DOMAIN_DECODE;
    alignIo.functionBit = (uint32_t)GARNET_AVD_DEC_H264;
    alignIo.width = 1920u;
    alignIo.height = 1080u;
    alignIo.pixelFormat = GARNET_AVD_FOURCC_NV12;
    alignIo.planeCount = 2u;
    alignIo.outWidths = outW;
    alignIo.outHeights = outH;
    alignIo.outStrides = outS;
    alignIo.outAligns = outA;
    assert(accel->getSurfaceAlignment(dp, &alignIo) == GARNET_AVD_OK);
    assert(outW[0] == 1920u && outH[0] == 1088u && outS[0] == 2048u && outA[0] == 256u);
    assert(outW[1] == 960u && outH[1] == 544u && outS[1] == 2048u && outA[1] == 256u);

    alignIo.pixelFormat = GARNET_AVD_FOURCC_X420;
    assert(accel->getSurfaceAlignment(dp, &alignIo) == GARNET_AVD_OK);
    assert(outS[0] == 3840u && outS[1] == 3840u);

    alignIo.pixelFormat = GARNET_AVD_FOURCC_2VUY;
    assert(accel->getSurfaceAlignment(dp, &alignIo) == GARNET_AVD_ERR_BAD_FORMAT);
    alignIo.pixelFormat = GARNET_AVD_FOURCC_NV12;
    alignIo.functionBit = (uint32_t)GARNET_AVD_DEC_VP9;
    assert(accel->getSurfaceAlignment(dp, &alignIo) == GARNET_AVD_ERR_UNSUPPORTED);

    /* Buffer pool info: {0x40, 0x80, 0, 0, 0, 0x80} for decode/pp/chain; {8, 8, 0, 0, 0, 0} for encode; subMode==1 fails. */
    const uint32_t okDomains[] = {
        GARNET_AVD_DOMAIN_DECODE,
        GARNET_AVD_DOMAIN_GFX_POSTPROC,
        GARNET_AVD_DOMAIN_POSTPROC,
        GARNET_AVD_DOMAIN_ENCODE,
        GARNET_AVD_DOMAIN_CHAIN,
    };
    for (size_t d = 0; d < sizeof(okDomains) / sizeof(okDomains[0]); ++d) {
        struct garnet_avd_buffer_pool_info poolInfo;
        memset(&poolInfo, 0xAA, sizeof(poolInfo));
        poolInfo.domain = okDomains[d];
        poolInfo.subMode = 0u;
        assert(accel->getBufferPoolInfo(dp, &poolInfo) == GARNET_AVD_OK);
        if (okDomains[d] == GARNET_AVD_DOMAIN_ENCODE) {
            assert(poolInfo.minBuffers == 8u && poolInfo.maxBuffers == 8u &&
                   poolInfo.reserved2[0] == 0u && poolInfo.reserved2[1] == 0u &&
                   poolInfo.maxBufferBytes == 0u && poolInfo.alignment == 0u);
        } else {
            assert(poolInfo.minBuffers == 0x40u && poolInfo.maxBuffers == 0x80u &&
                   poolInfo.reserved2[0] == 0u && poolInfo.reserved2[1] == 0u &&
                   poolInfo.maxBufferBytes == 0u && poolInfo.alignment == 0x80u);
        }
        poolInfo.subMode = 1u;
        assert(accel->getBufferPoolInfo(dp, &poolInfo) == GARNET_AVD_ERR_UNSUPPORTED);
    }

    void *priBufPtrs[4] = {0};
    struct garnet_avd_buffer_pool_alloc poolAlloc;
    memset(&poolAlloc, 0, sizeof(poolAlloc));
    poolAlloc.poolType = GARNET_AVD_BUFPOOL_PRIMARY;
    poolAlloc.bufferSize = 4096u;
    poolAlloc.bufferCount = 0u;
    poolAlloc.outBufferPtrs = priBufPtrs;
    assert(accel->allocateBufferPool(dp, &poolAlloc) == GARNET_AVD_ERR_INVALID_ARG);
    poolAlloc.bufferCount = 33u;
    assert(accel->allocateBufferPool(dp, &poolAlloc) == GARNET_AVD_ERR_INVALID_ARG);
    poolAlloc.poolType = 99u;
    poolAlloc.bufferCount = 2u;
    assert(accel->allocateBufferPool(dp, &poolAlloc) == GARNET_AVD_ERR_INVALID_ARG);

    poolAlloc.poolType = GARNET_AVD_BUFPOOL_PRIMARY;
    poolAlloc.bufferCount = 2u;
    assert(accel->allocateBufferPool(dp, &poolAlloc) == GARNET_AVD_OK);
    assert(priBufPtrs[0] != NULL && priBufPtrs[1] != NULL);

    void *secBufPtrs[3] = {0};
    struct garnet_avd_buffer_pool_alloc secPoolAlloc = {
        .poolType = GARNET_AVD_BUFPOOL_SECONDARY,
        .bufferSize = 8192u,
        .bufferCount = 3u,
        .outBufferPtrs = secBufPtrs,
    };
    assert(accel->allocateBufferPool(dp, &secPoolAlloc) == GARNET_AVD_OK);
    assert(secBufPtrs[0] != NULL && secBufPtrs[1] != NULL && secBufPtrs[2] != NULL);

    /* Surface pool allocate/free: writes CPU pointers into *(void **)(entries[i] + 0x30) and validates slots. */
    uintptr_t surfEntries[7 * 2];
    memset(surfEntries, 0, sizeof(surfEntries));
    void *surfOutPtrs[2] = { NULL, NULL };
    struct garnet_avd_surface_pool_alloc surfAlloc = {
        .poolType = GARNET_AVD_SURFPOOL_MAIN,
        .width = 640u,
        .height = 360u,
        .surfaceCount = 2u,
        .entries = surfEntries,
    };
    /* NULL out-pointer slot at +0x30 must fail closed. */
    assert(accel->allocateSurfacePool(dp, &surfAlloc) == GARNET_AVD_ERR_INVALID_ARG);
    surfEntries[0 * 7 + 6] = (uintptr_t)&surfOutPtrs[0];
    surfEntries[1 * 7 + 6] = (uintptr_t)&surfOutPtrs[1];
    assert(accel->allocateSurfacePool(dp, &surfAlloc) == GARNET_AVD_OK);
    assert(surfOutPtrs[0] != NULL && surfOutPtrs[1] != NULL && surfOutPtrs[0] != surfOutPtrs[1]);
    memset(surfOutPtrs[0], 0x5A, 640u * 360u);
    memset(surfOutPtrs[1], 0xA5, 640u * 360u);
    assert(accel->freeSurfacePool(dp, GARNET_AVD_SURFPOOL_MAIN) == GARNET_AVD_OK);

    /* Mixed batch (valid H.264 + rejected VP9) must roll back with 0 leaked backend contexts! */
    struct garnet_avd_context_config h264Cfg = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .param0 = 8u,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    struct garnet_avd_context_config vp9Cfg = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_VP9,
        .width = 1920u,
        .height = 1080u,
    };
    const struct garnet_avd_context_config *mixedItems[2] = { &h264Cfg, &vp9Cfg };
    void *mixedHandles[2] = { (void *)0x1, (void *)0x2 };
    struct garnet_avd_context_config_array mixedArr = {
        .count = 2u,
        .items = mixedItems,
        .outHandles = mixedHandles,
    };
    struct garnet_avd_create_contexts_io mixedIo = { .configs = &mixedArr };
    assert(accel->createMediaContexts(dp, &mixedIo) == GARNET_AVD_ERR_CONTEXT_FAIL);
    assert(mixedHandles[0] == NULL && mixedHandles[1] == NULL);
    assert(mixedIo.outCapsTable == NULL);
    assert(m.openCalls == 0 && m.createCtxCalls == 0 && m.destroyCtxCalls == 0);

    /* Valid H.264 + HEVC decode + clear 0x80/1 chain + H.264 encode contexts succeed. */
    struct garnet_avd_context_config hevcCfg = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .param0 = 10u,
        .width = 3840u,
        .height = 2160u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    struct garnet_avd_context_config chainCfg = {
        .domain = GARNET_AVD_DOMAIN_CHAIN,
        .functionBit = GARNET_AVD_CHAIN_CLEAR,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_RAWB,
        .chainedNext = &h264Cfg,
    };
    struct garnet_avd_context_config h264EncCfg = {
        .domain = GARNET_AVD_DOMAIN_ENCODE,
        .functionBit = GARNET_AVD_ENC_H264,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_NV12,
        .dstFourCC = GARNET_AVD_FOURCC_RAWB,
    };
    const struct garnet_avd_context_config *validItems[4] = { &h264Cfg, &hevcCfg, &chainCfg, &h264EncCfg };
    void *ctxHandles[4] = {0};
    struct garnet_avd_context_config_array validArr = {
        .count = 4u,
        .items = validItems,
        .outHandles = ctxHandles,
    };
    struct garnet_avd_create_contexts_io validIo = { .configs = &validArr };
    assert(accel->createMediaContexts(dp, &validIo) == GARNET_AVD_OK);
    assert(ctxHandles[0] != NULL && ctxHandles[1] != NULL &&
           ctxHandles[2] != NULL && ctxHandles[3] != NULL);
    assert(validIo.outCapsTable == cap.capsTable);

    /* Parameter queries (slots 13..16): 0x0b tile alignment + 0x0e capsTable (0x02 DRM refused). */
    struct garnet_avd_tile_caps tileOut;
    memset(&tileOut, 0, sizeof(tileOut));
    struct garnet_avd_function_param fparam = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .mediaContext = ctxHandles[1],
        .paramTag = GARNET_AVD_FPARAM_CAPS,
        .paramData = &tileOut,
    };
    struct garnet_avd_function_param_list fplist = { .count = 1u, .items = &fparam };
    assert(accel->setFunctionParameter(dp, &fplist) == GARNET_AVD_OK);
    assert(accel->getFunctionParameter(dp, &fplist) == GARNET_AVD_OK);
    assert(tileOut.tileWidthAlignment == 32u && tileOut.tileHeightAlignment == 2u &&
           tileOut.maxCanvasRowBytes == 4096u && tileOut.minTileWidth == 64u &&
           tileOut.minTileHeight == 64u && tileOut.maxTileWidth == 4096u &&
           tileOut.maxTileHeight == 4320u);

    struct garnet_avd_driver_param dparam = { .tag = GARNET_AVD_DPARAM_CAPS_TABLE, .value = NULL };
    struct garnet_avd_driver_param_list dplist = { .count = 1u, .items = &dparam };
    assert(accel->getDriverParameter(dp, &dplist) == GARNET_AVD_OK);
    assert(dparam.value == cap.capsTable);

    dparam.tag = GARNET_AVD_DPARAM_DRM_STATUS;
    assert(accel->getDriverParameter(dp, &dplist) == GARNET_AVD_ERR_UNSUPPORTED);

    struct garnet_avd_driver_param setDp = { .tag = 7u, .value = NULL };
    struct garnet_avd_driver_param_list setDplist = { .count = 1u, .items = &setDp };
    assert(accel->setDriverParameter(dp, &setDplist) == GARNET_AVD_OK);
    setDp.tag = 42u;
    assert(accel->setDriverParameter(dp, &setDplist) == GARNET_AVD_ERR_UNSUPPORTED);

    /* ScheduleCommands: pool indexing from codecParams, OOB rejection, and 0x80 refusal. */
    struct test_h264_dec_fixture h264Fix;
    init_h264_dec_fixture(&h264Fix, GARNET_AVD_BUFPOOL_SECONDARY, 2u, 0u, 8192u);

    struct garnet_avd_command h264Cmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .mediaContext = ctxHandles[0],
        .codecParams = h264Fix.params,
    };
    struct garnet_avd_command badRouteCmd = {
        .domain = GARNET_AVD_DOMAIN_CHAIN,
        .functionBit = GARNET_AVD_CHAIN_CLEAR,
        .mediaContext = ctxHandles[2],
    };
    const struct garnet_avd_command *badBatch[2] = { &h264Cmd, &badRouteCmd };
    void *tokOut[2] = {0};
    struct garnet_avd_command_list cmdList = { .count = 2u, .items = badBatch };
    struct garnet_avd_command_token_list tokList = { .count = 1u, .tokens = tokOut };
    assert(accel->scheduleCommands(dp, &cmdList, &tokList) == GARNET_AVD_ERR_INVALID_ARG);
    tokList.count = 2u;
    assert(accel->scheduleCommands(dp, &cmdList, &tokList) == GARNET_AVD_ERR_UNSUPPORTED);
    assert(m.submitCalls == 0); /* Entire batch rejected before any submit! */

    /* OOB poolIndex and unallocated poolType must fail closed before submit. */
    uint32_t pType = GARNET_AVD_BUFPOOL_SECONDARY;
    uint32_t pIdx = 3u; /* secondary pool has 3 buffers (0..2) */
    memcpy(h264Fix.params + GARNET_AVD_H264_DEC_POOL_INDEX_OFF, &pIdx, sizeof(pIdx));
    const struct garnet_avd_command *oneH264[1] = { &h264Cmd };
    void *oneTok[1] = {0};
    struct garnet_avd_command_list oneList = { .count = 1u, .items = oneH264 };
    struct garnet_avd_command_token_list oneTokList = { .count = 1u, .tokens = oneTok };
    assert(accel->scheduleCommands(dp, &oneList, &oneTokList) == GARNET_AVD_ERR_INVALID_ARG);
    pType = GARNET_AVD_BUFPOOL_AUX; /* not allocated */
    pIdx = 0u;
    memcpy(h264Fix.params + GARNET_AVD_H264_DEC_POOL_TYPE_OFF, &pType, sizeof(pType));
    memcpy(h264Fix.params + GARNET_AVD_H264_DEC_POOL_INDEX_OFF, &pIdx, sizeof(pIdx));
    assert(accel->scheduleCommands(dp, &oneList, &oneTokList) == GARNET_AVD_ERR_INVALID_ARG);
    assert(m.submitCalls == 0);

    /* Valid H.264 decode selects SECONDARY[2] instead of hardcoded PRIMARY[0]. */
    pType = GARNET_AVD_BUFPOOL_SECONDARY;
    pIdx = 2u;
    memcpy(h264Fix.params + GARNET_AVD_H264_DEC_POOL_TYPE_OFF, &pType, sizeof(pType));
    memcpy(h264Fix.params + GARNET_AVD_H264_DEC_POOL_INDEX_OFF, &pIdx, sizeof(pIdx));
    assert(accel->scheduleCommands(dp, &oneList, &oneTokList) == GARNET_AVD_OK);
    assert(m.submitCalls == 1 && m.lastRoute == GARNET_AVD_ROUTE_H264_DECODE &&
           m.lastHasPoolRef && m.lastPoolType == GARNET_AVD_BUFPOOL_SECONDARY &&
           m.lastPoolIndex == 2u && m.lastBitstreamData == secBufPtrs[2] &&
           m.lastBitstreamBytes == 8192u && m.lastSliceCount == 1u);
    struct garnet_avd_command_query oneQ = { .token = oneTok[0], .waitMode = 1u };
    struct garnet_avd_command_query_list oneQList = { .count = 1u, .items = &oneQ };
    assert(accel->queryCommandCompletion(dp, &oneQList) == GARNET_AVD_OK);

    /* Valid H.264 encode selects PRIMARY[1] from codecParams +0x00/+0x04. */
    uint8_t encParams[0x340];
    memset(encParams, 0, sizeof(encParams));
    uint32_t encPoolType = GARNET_AVD_BUFPOOL_PRIMARY, encPoolIdx = 1u;
    memcpy(encParams + GARNET_AVD_H264_ENC_POOL_TYPE_OFF, &encPoolType, 4u);
    memcpy(encParams + GARNET_AVD_H264_ENC_POOL_INDEX_OFF, &encPoolIdx, 4u);
    struct garnet_avd_command encCmd = {
        .domain = GARNET_AVD_DOMAIN_ENCODE,
        .functionBit = GARNET_AVD_ENC_H264,
        .mediaContext = ctxHandles[3],
        .codecParams = encParams,
    };
    const struct garnet_avd_command *oneEnc[1] = { &encCmd };
    oneList.items = oneEnc;
    assert(accel->scheduleCommands(dp, &oneList, &oneTokList) == GARNET_AVD_OK);
    assert(m.submitCalls == 2 && m.lastRoute == GARNET_AVD_ROUTE_H264_ENCODE &&
           m.lastHasPoolRef && m.lastPoolType == GARNET_AVD_BUFPOOL_PRIMARY &&
           m.lastPoolIndex == 1u && m.lastBitstreamData == priBufPtrs[1] &&
           m.lastBitstreamBytes == 4096u && m.lastEncodeOutData == priBufPtrs[1] &&
           m.lastEncodeOutCapacity == 4096u &&
           m.lastEncodeRingDst == (uint32_t *)(encParams + GARNET_AVD_H264_ENC_RING_START_OFF));
    oneQ.token = oneTok[0];
    assert(accel->queryCommandCompletion(dp, &oneQList) == GARNET_AVD_OK);

    /* Valid H.264 + HEVC decode batch: HEVC decode without verified pool offset passes NULL/0. */
    struct garnet_avd_command hevcCmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .mediaContext = ctxHandles[1],
    };
    const struct garnet_avd_command *goodBatch[2] = { &h264Cmd, &hevcCmd };
    cmdList.items = goodBatch;
    assert(accel->scheduleCommands(dp, &cmdList, &tokList) == GARNET_AVD_OK);
    assert(m.submitCalls == 4);
    assert(m.lastRoute == GARNET_AVD_ROUTE_HEVC_DECODE);
    assert(!m.lastHasPoolRef && m.lastBitstreamData == NULL && m.lastBitstreamBytes == 0u);
    assert(tokOut[0] != NULL && tokOut[1] != NULL);

    struct garnet_avd_command_query queries[2] = {
        { .token = tokOut[0], .waitMode = 1u },
        { .token = tokOut[1], .waitMode = 1u },
    };
    struct garnet_avd_command_query_list qlist = { .count = 2u, .items = queries };
    assert(accel->queryCommandCompletion(dp, &qlist) == GARNET_AVD_OK);
    assert(queries[0].outStatus == GARNET_AVD_CMD_STATUS_COMPLETE && queries[0].outDetail == 0u);
    assert(queries[1].outStatus == GARNET_AVD_CMD_STATUS_COMPLETE && queries[1].outDetail == 0u);
    /* Re-querying a retired token must fail closed. */
    assert(accel->queryCommandCompletion(dp, &qlist) == GARNET_AVD_ERR_INVALID_ARG);

    /* Clean teardown: zero leaked buffers, contexts, or backend device handles. */
    assert(accel->freeBufferPool(dp, GARNET_AVD_BUFPOOL_PRIMARY) == GARNET_AVD_OK);
    assert(accel->freeBufferPool(dp, GARNET_AVD_BUFPOOL_SECONDARY) == GARNET_AVD_OK);
    struct garnet_avd_delete_contexts_in delIn = { .count = 4u, .handles = ctxHandles };
    assert(accel->deleteMediaContexts(dp, &delIn) == GARNET_AVD_OK);
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);

    assert(m.openCalls == 1 && m.closeCalls == 1);
    assert(m.createCtxCalls == m.destroyCtxCalls);

    /* Decode-only mode omits encode caps, rolls back backend create_context error, and cleans up pools on destroyDataPath. */
    init_mock_state(&m);
    m.allowEncode = false;
    accel = NULL;
    memset(&cap, 0, sizeof(cap));
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_OK);
    assert(cap.capsTable->engineCount == 2u);
    assert(cap.capsTable->functionCount == 6u);
    dp = NULL;
    dpIn.accelerator = accel;
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);

    const struct garnet_avd_context_config *decOnlyItems[2] = { &h264Cfg, &hevcCfg };
    void *decOnlyHandles[2] = {0};
    struct garnet_avd_context_config_array decOnlyArr = {
        .count = 2u,
        .items = decOnlyItems,
        .outHandles = decOnlyHandles,
    };
    struct garnet_avd_create_contexts_io decOnlyIo = { .configs = &decOnlyArr };

    m.createCtxFailAt = 2;
    assert(accel->createMediaContexts(dp, &decOnlyIo) == GARNET_AVD_ERR_CONTEXT_FAIL);
    assert(m.createCtxCalls == 2 && m.destroyCtxCalls == 1); /* 1st created ctx rolled back */
    assert(m.openCalls == 1 && m.closeCalls == 1); /* rolled back to 0 refs -> device closed */

    m.createCtxFailAt = 0;
    assert(accel->createMediaContexts(dp, &decOnlyIo) == GARNET_AVD_OK);
    assert(accel->allocateBufferPool(dp, &poolAlloc) == GARNET_AVD_OK);
    assert(accel->allocateSurfacePool(dp, &surfAlloc) == GARNET_AVD_OK);
    /* Destroy data path without explicitly deleting contexts or freeing buffer/surface pools: ASan/LSan verifies zero leaks. */
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    assert(m.openCalls == 2 && m.closeCalls == 2);
    assert(m.createCtxCalls == 4 && m.destroyCtxCalls == 3);
    garnet_va_gva_set_backend(NULL);
}

static void test_iosurface_handoff_and_caps(void) {
    struct garnet_avd_codec_caps caps;
    assert(garnet_avd_codec_caps_for_route(GARNET_AVD_ROUTE_H264_DECODE, &caps));
    assert(caps.maxWidth == 4096u && caps.maxHeight == 4096u && caps.maxBitDepth == 8u &&
           caps.maxLevel == GARNET_AVD_H264_MAX_LEVEL);
    assert(garnet_avd_codec_caps_for_route(GARNET_AVD_ROUTE_HEVC_DECODE, &caps));
    assert(caps.maxWidth == 8192u && caps.maxHeight == 4352u && caps.maxBitDepth == 10u &&
           caps.maxLevel == GARNET_AVD_HEVC_MAX_LEVEL);
    assert(garnet_avd_codec_caps_for_route(GARNET_AVD_ROUTE_HEVC_ENCODE, &caps));
    assert(caps.minWidth == 384u && caps.maxWidth == 4096u && caps.maxHeight == 2304u && caps.maxBitDepth == 10u);
    assert(!garnet_avd_codec_caps_for_route(GARNET_AVD_ROUTE_REJECT, &caps));

    /* Valid 4K 10-bit HEVC IOSurface handoff (x420). */
    struct garnet_avd_iosurface_handoff h = {
        .surfaceId = 0x101u,
        .pixelFormat = GARNET_AVD_FOURCC_X420,
        .width = 3840u,
        .height = 2160u,
        .planeCount = 2u,
        .planeOffset = { 0u, 7680u * 2160u },
        .planePitch = { 7680u, 7680u },
        .planeHeight = { 2160u, 1080u },
        .backingBytes = 7680ull * 2160ull + 7680ull * 1080ull,
    };
    assert(garnet_avd_validate_iosurface_handoff(&h, GARNET_AVD_ROUTE_HEVC_DECODE));
    /* H.264 decode rejects 10-bit x420 handoff. */
    assert(!garnet_avd_validate_iosurface_handoff(&h, GARNET_AVD_ROUTE_H264_DECODE));

    /* Valid 1080p 8-bit H.264 NV12 handoff. */
    struct garnet_avd_iosurface_handoff nv12 = {
        .surfaceId = 0x102u,
        .pixelFormat = GARNET_AVD_FOURCC_NV12,
        .width = 1920u,
        .height = 1080u,
        .planeCount = 2u,
        .planeOffset = { 0u, 2048u * 1088u },
        .planePitch = { 2048u, 2048u },
        .planeHeight = { 1088u, 544u },
        .backingBytes = 2048ull * 1088ull + 2048ull * 544ull,
    };
    assert(garnet_avd_validate_iosurface_handoff(&nv12, GARNET_AVD_ROUTE_H264_DECODE));

    /* Fail-closed cases: zero surfaceId, unaligned pitch, short pitch, overlapping planes, OOB backing, odd height. */
    struct garnet_avd_iosurface_handoff bad = nv12;
    bad.surfaceId = 0u;
    assert(!garnet_avd_validate_iosurface_handoff(&bad, GARNET_AVD_ROUTE_H264_DECODE));

    bad = nv12;
    bad.planePitch[0] = 1920u; /* not 256-byte aligned */
    assert(!garnet_avd_validate_iosurface_handoff(&bad, GARNET_AVD_ROUTE_H264_DECODE));

    bad = nv12;
    bad.planePitch[0] = 1792u; /* < width */
    assert(!garnet_avd_validate_iosurface_handoff(&bad, GARNET_AVD_ROUTE_H264_DECODE));

    bad = nv12;
    bad.planeOffset[1] = 2048u * 1087u; /* overlaps plane 0 */
    assert(!garnet_avd_validate_iosurface_handoff(&bad, GARNET_AVD_ROUTE_H264_DECODE));

    bad = nv12;
    bad.backingBytes -= 1u; /* truncated backing */
    assert(!garnet_avd_validate_iosurface_handoff(&bad, GARNET_AVD_ROUTE_H264_DECODE));

    bad = nv12;
    bad.height = 1081u; /* odd 4:2:0 height */
    assert(!garnet_avd_validate_iosurface_handoff(&bad, GARNET_AVD_ROUTE_H264_DECODE));

    /* Bitstream slice window bounds checks. */
    uint32_t effOff = 0u, effLen = 0u;
    assert(garnet_avd_validate_bitstream_window(0u, 0u, 8192u, &effOff, &effLen) &&
           effOff == 0u && effLen == 8192u);
    assert(garnet_avd_validate_bitstream_window(128u, 1024u, 8192u, &effOff, &effLen) &&
           effOff == 128u && effLen == 1024u);
    assert(!garnet_avd_validate_bitstream_window(128u, 0u, 8192u, &effOff, &effLen));
    assert(!garnet_avd_validate_bitstream_window(8192u, 1u, 8192u, &effOff, &effLen));
    assert(!garnet_avd_validate_bitstream_window(UINT32_MAX - 16u, 32u, 8192u, &effOff, &effLen));
}

static void test_pool_exhaustion_handles_and_lifecycle(void) {
    struct mock_backend_state m;
    init_mock_state(&m);
    m.allowEncode = true;
    struct garnet_va_gva_backend b = make_mock_backend(&m);
    garnet_va_gva_set_backend(&b);

    uint32_t services[1] = { 0x3001u };
    struct garnet_avd_create_input in = { .selectedIndex = 0, .services = services, .serviceMask = 1u };
    struct garnet_avd_accelerator *accel = NULL;
    struct garnet_avd_driver_capability cap;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_OK);

    struct garnet_avd_data_path *dp = NULL, *dp2 = NULL;
    struct garnet_avd_data_path_create_input dpIn = { .accelerator = accel };
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);
    assert(accel->createDataPath(&dp2, &dpIn) == GARNET_AVD_OK);

    /* Surface alignment overflow / max-dim / odd width bounds. */
    uint32_t outW[2] = {0}, outH[2] = {0}, outS[2] = {0}, outA[2] = {0};
    struct garnet_avd_surface_alignment alignIo = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = (uint32_t)GARNET_AVD_DEC_HEVC,
        .width = 8193u,
        .height = 1080u,
        .pixelFormat = GARNET_AVD_FOURCC_NV12,
        .planeCount = 2u,
        .outWidths = outW, .outHeights = outH, .outStrides = outS, .outAligns = outA,
    };
    assert(accel->getSurfaceAlignment(dp, &alignIo) == GARNET_AVD_ERR_BAD_FORMAT);
    alignIo.width = 1921u;
    alignIo.height = 1081u;
    assert(accel->getSurfaceAlignment(dp, &alignIo) == GARNET_AVD_OK);
    assert(outW[1] == 961u && outH[0] == 1088u && outH[1] == 544u);

    /* Aggregate buffer pool budget (>256 MiB rejected) and pool recycle on re-allocation. */
    void *bigPtrs[32] = {0};
    struct garnet_avd_buffer_pool_alloc bigAlloc = {
        .poolType = GARNET_AVD_BUFPOOL_PRIMARY,
        .bufferSize = GARNET_AVD_POOL_MAX_BYTES,
        .bufferCount = 5u, /* 5 * 64 MiB = 320 MiB > 256 MiB cap */
        .outBufferPtrs = bigPtrs,
    };
    assert(accel->allocateBufferPool(dp, &bigAlloc) == GARNET_AVD_ERR_INVALID_ARG);

    void *bufPtrs[4] = {0};
    struct garnet_avd_buffer_pool_alloc pAlloc = {
        .poolType = GARNET_AVD_BUFPOOL_PRIMARY,
        .bufferSize = 4096u,
        .bufferCount = 2u,
        .outBufferPtrs = bufPtrs,
    };
    assert(accel->allocateBufferPool(dp, &pAlloc) == GARNET_AVD_OK);
    /* Re-allocate larger pool in same slot without explicit free -> clean recycle, zero leaks. */
    pAlloc.bufferSize = 8192u;
    pAlloc.bufferCount = 4u;
    assert(accel->allocateBufferPool(dp, &pAlloc) == GARNET_AVD_OK);
    assert(bufPtrs[3] != NULL);

    /* Surface pool rejects misaligned and duplicate outCpuPtr descriptors and aggregate overflow. */
    uintptr_t surfEntries[7 * 2];
    memset(surfEntries, 0, sizeof(surfEntries));
    void *surfPtrs[2] = {0};
    struct garnet_avd_surface_pool_alloc sAlloc = {
        .poolType = GARNET_AVD_SURFPOOL_MAIN,
        .width = 320u,
        .height = 180u,
        .surfaceCount = 2u,
        .entries = surfEntries,
    };
    surfEntries[0 * 7 + 6] = (uintptr_t)&surfPtrs[0] + 1u; /* misaligned */
    surfEntries[1 * 7 + 6] = (uintptr_t)&surfPtrs[1];
    assert(accel->allocateSurfacePool(dp, &sAlloc) == GARNET_AVD_ERR_INVALID_ARG);

    surfEntries[0 * 7 + 6] = (uintptr_t)&surfPtrs[0];
    surfEntries[1 * 7 + 6] = (uintptr_t)&surfPtrs[0]; /* duplicate target */
    assert(accel->allocateSurfacePool(dp, &sAlloc) == GARNET_AVD_ERR_INVALID_ARG);

    surfEntries[1 * 7 + 6] = (uintptr_t)&surfPtrs[1];
    assert(accel->allocateSurfacePool(dp, &sAlloc) == GARNET_AVD_OK);
    /* Recycle surface pool via re-allocation. */
    sAlloc.width = 640u;
    sAlloc.height = 360u;
    assert(accel->allocateSurfacePool(dp, &sAlloc) == GARNET_AVD_OK);

    /* Context parameter validation: reject 10-bit H.264, oversized resolution, odd dims, bad fourcc. */
    struct garnet_avd_context_config badCtx = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .param0 = 10u,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    const struct garnet_avd_context_config *oneCfg[1] = { &badCtx };
    void *oneHandle[1] = {0};
    struct garnet_avd_context_config_array oneArr = { .count = 1u, .items = oneCfg, .outHandles = oneHandle };
    struct garnet_avd_create_contexts_io oneIo = { .configs = &oneArr };
    assert(accel->createMediaContexts(dp, &oneIo) == GARNET_AVD_ERR_CONTEXT_FAIL);

    badCtx.param0 = 8u;
    badCtx.width = 8192u; /* H.264 max is 4096 */
    assert(accel->createMediaContexts(dp, &oneIo) == GARNET_AVD_ERR_CONTEXT_FAIL);

    badCtx.width = 1920u;
    badCtx.dstFourCC = GARNET_AVD_FOURCC_2VUY;
    assert(accel->createMediaContexts(dp, &oneIo) == GARNET_AVD_ERR_CONTEXT_FAIL);

    /* Exhaust all 32 context slots, verify 33rd fails cleanly, then delete & recycle. */
    struct garnet_avd_context_config goodH264 = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .param0 = 8u,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    const struct garnet_avd_context_config *cfgs32[32];
    void *handles32[32] = {0};
    for (uint32_t i = 0u; i < 32u; ++i) cfgs32[i] = &goodH264;
    struct garnet_avd_context_config_array arr32 = { .count = 32u, .items = cfgs32, .outHandles = handles32 };
    struct garnet_avd_create_contexts_io io32 = { .configs = &arr32 };
    assert(accel->createMediaContexts(dp, &io32) == GARNET_AVD_OK);

    oneCfg[0] = &goodH264;
    assert(accel->createMediaContexts(dp, &oneIo) == GARNET_AVD_ERR_CONTEXT_FAIL);

    /* Atomic deleteMediaContexts: misaligned handle at index 1 must NOT delete handle 0. */
    void *badDelHandles[2] = { handles32[0], (uint8_t *)handles32[1] + 1u };
    struct garnet_avd_delete_contexts_in badDel = { .count = 2u, .handles = badDelHandles };
    assert(accel->deleteMediaContexts(dp, &badDel) == GARNET_AVD_ERR_INVALID_ARG);
    /* Foreign data path handle also rejected atomically. */
    void *dp2Handle[1] = {0};
    struct garnet_avd_context_config_array dp2Arr = { .count = 1u, .items = oneCfg, .outHandles = dp2Handle };
    struct garnet_avd_create_contexts_io dp2Io = { .configs = &dp2Arr };
    assert(accel->createMediaContexts(dp2, &dp2Io) == GARNET_AVD_OK);
    badDelHandles[1] = dp2Handle[0];
    assert(accel->deleteMediaContexts(dp, &badDel) == GARNET_AVD_ERR_INVALID_ARG);

    /* Now legitimately delete 30 slots and verify slots recycle for HEVC + postproc contexts. */
    struct garnet_avd_delete_contexts_in del30 = { .count = 30u, .handles = &handles32[2] };
    assert(accel->deleteMediaContexts(dp, &del30) == GARNET_AVD_OK);

    struct garnet_avd_context_config goodHevc = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .param0 = 10u,
        .width = 7680u,
        .height = 4320u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_X420,
    };
    struct garnet_avd_context_config goodPp = {
        .domain = GARNET_AVD_DOMAIN_POSTPROC,
        .functionBit = GARNET_AVD_PP_OUTPUT,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_NV12,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    const struct garnet_avd_context_config *recCfgs[2] = { &goodHevc, &goodPp };
    void *recHandles[2] = {0};
    struct garnet_avd_context_config_array recArr = { .count = 2u, .items = recCfgs, .outHandles = recHandles };
    struct garnet_avd_create_contexts_io recIo = { .configs = &recArr };
    assert(accel->createMediaContexts(dp, &recIo) == GARNET_AVD_OK);

    /* Function parameter 0x0b returns OK (no-op) for encode domain and rejects misaligned/mismatched mediaContext. */
    uint32_t encCaps[7] = { 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u };
    struct garnet_avd_function_param encFp = {
        .domain = GARNET_AVD_DOMAIN_ENCODE,
        .functionBit = GARNET_AVD_ENC_HEVC,
        .mediaContext = NULL,
        .paramTag = GARNET_AVD_FPARAM_CAPS,
        .paramData = encCaps,
    };
    struct garnet_avd_function_param_list encFpList = { .count = 1u, .items = &encFp };
    assert(accel->getFunctionParameter(dp, &encFpList) == GARNET_AVD_OK);
    encFp.mediaContext = (uint8_t *)handles32[0] + 1u; /* misaligned */
    assert(accel->getFunctionParameter(dp, &encFpList) == GARNET_AVD_ERR_INVALID_ARG);
    encFp.mediaContext = handles32[0]; /* route mismatch (H264 decode vs HEVC encode) */
    assert(accel->getFunctionParameter(dp, &encFpList) == GARNET_AVD_ERR_INVALID_ARG);

    /* Bitstream slice table in codecParams + chainedOutputCmd & dependency cycle validation. */
    struct test_h264_dec_fixture h264Fix;
    init_h264_dec_fixture(&h264Fix, GARNET_AVD_BUFPOOL_PRIMARY, 2u, 256u, 1024u);

    struct garnet_avd_command ppCmd = {
        .domain = GARNET_AVD_DOMAIN_POSTPROC,
        .functionBit = GARNET_AVD_PP_OUTPUT,
        .mediaContext = recHandles[1],
    };
    struct garnet_avd_command decCmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .mediaContext = handles32[0],
        .codecParams = h264Fix.params,
        .chainedOutputCmd = &ppCmd,
    };
    const struct garnet_avd_command *oneCmd[1] = { &decCmd };
    void *toks64[64] = {0};
    struct garnet_avd_command_list cList = { .count = 1u, .items = oneCmd };
    struct garnet_avd_command_token_list tList = { .count = 1u, .tokens = toks64 };

    /* Self-dependency rejected. */
    decCmd.dependencyCmd = &decCmd;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_INVALID_ARG);
    decCmd.dependencyCmd = NULL;

    /* Nested chain rejected. */
    ppCmd.chainedOutputCmd = &ppCmd;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_INVALID_ARG);
    ppCmd.chainedOutputCmd = NULL;

    /* OOB bitstream slice window rejected before submit. */
    h264Fix.slices[0].sliceOffset = 8000u;
    h264Fix.slices[0].sliceBytes = 512u; /* 8000 + 512 > 8192 */
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_INVALID_ARG);
    assert(m.submitCalls == 0);

    /* Valid slice window propagates offset & exact pointer into pool buffer. */
    h264Fix.slices[0].sliceOffset = 256u;
    h264Fix.slices[0].sliceBytes = 1024u;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
    assert(m.lastBitstreamOffset == 256u && m.lastBitstreamBytes == 1024u &&
           m.lastBitstreamData == (const uint8_t *)bufPtrs[2] + 256u);

    /* Exhaust remaining 63 token slots; 65th must fail closed with UNAVAILABLE (zero overwrite). */
    for (uint32_t i = 1u; i < 64u; ++i) {
        tList.tokens = &toks64[i];
        assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
    }
    void *overflowTok[1] = {0};
    tList.tokens = overflowTok;
    const int submitsBeforeFull = m.submitCalls;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_UNAVAILABLE);
    assert(m.submitCalls == submitsBeforeFull);

    /* Duplicate & misaligned query tokens rejected before retiring anything. */
    struct garnet_avd_command_query dupQ[2] = {
        { .token = toks64[0], .waitMode = 0u },
        { .token = toks64[0], .waitMode = 0u },
    };
    struct garnet_avd_command_query_list dupQList = { .count = 2u, .items = dupQ };
    assert(accel->queryCommandCompletion(dp, &dupQList) == GARNET_AVD_ERR_INVALID_ARG);

    struct garnet_avd_command_query badQ = { .token = (uint8_t *)toks64[0] + 1u, .waitMode = 0u };
    struct garnet_avd_command_query_list badQList = { .count = 1u, .items = &badQ };
    assert(accel->queryCommandCompletion(dp, &badQList) == GARNET_AVD_ERR_INVALID_ARG);

    /* PENDING query keeps slot active; token pool stays full. */
    m.queryStatus = GARNET_AVD_CMD_STATUS_PENDING;
    struct garnet_avd_command_query q0 = { .token = toks64[10], .waitMode = 0u };
    struct garnet_avd_command_query_list qList = { .count = 1u, .items = &q0 };
    assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);
    assert(q0.outStatus == GARNET_AVD_CMD_STATUS_PENDING);
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_UNAVAILABLE);

    /* FAILED status retires slot cleanly so a new HEVC decode command can reuse it. */
    m.queryStatus = GARNET_AVD_CMD_STATUS_FAILED;
    assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);
    assert(q0.outStatus == GARNET_AVD_CMD_STATUS_FAILED && q0.outDetail == 4u);

    struct garnet_avd_command hevcCmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .mediaContext = recHandles[0],
    };
    const struct garnet_avd_command *oneHevc[1] = { &hevcCmd };
    cList.items = oneHevc;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
    assert(overflowTok[0] == toks64[10]); /* recycled exact freed slot */
    m.queryStatus = GARNET_AVD_CMD_STATUS_COMPLETE;
    q0.token = overflowTok[0];
    assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);
    assert(q0.outStatus == GARNET_AVD_CMD_STATUS_COMPLETE && q0.outDetail == 0u);

    assert(accel->destroyDataPath(dp2) == GARNET_AVD_OK);
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    assert(m.openCalls == 1 && m.closeCalls == 1);
    assert(m.createCtxCalls == m.destroyCtxCalls);
    garnet_va_gva_set_backend(NULL);
}

struct heic_worker_args {
    struct garnet_avd_accelerator *accel;
    struct garnet_avd_data_path *dp;
    uint32_t workerId;
    uint32_t iterations;
};

static void *heic_worker_thread(void *arg) {
    struct heic_worker_args *w = (struct heic_worker_args *)arg;
    const uint8_t fillTag = (uint8_t)(0x30u + w->workerId);

    struct garnet_avd_context_config cfg = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .param0 = 8u,
        .width = 1024u + w->workerId * 16u,
        .height = 512u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };

    for (uint32_t it = 0u; it < w->iterations; ++it) {
        const struct garnet_avd_context_config *items[1] = { &cfg };
        void *handle[1] = { NULL };
        struct garnet_avd_context_config_array arr = { .count = 1u, .items = items, .outHandles = handle };
        struct garnet_avd_create_contexts_io cio = { .configs = &arr };
        assert(w->accel->createMediaContexts(w->dp, &cio) == GARNET_AVD_OK);
        assert(handle[0] != NULL);

        void *bufPtrs[2] = { NULL, NULL };
        const uint32_t bufSize = 4096u + w->workerId * 1024u;
        struct garnet_avd_buffer_pool_alloc pAlloc = {
            .poolType = GARNET_AVD_BUFPOOL_PRIMARY,
            .bufferSize = bufSize,
            .bufferCount = 2u,
            .outBufferPtrs = bufPtrs,
        };
        assert(w->accel->allocateBufferPool(w->dp, &pAlloc) == GARNET_AVD_OK);
        assert(bufPtrs[0] != NULL && bufPtrs[1] != NULL);
        memset(bufPtrs[0], fillTag, bufSize);

        struct test_h264_dec_fixture fix;
        init_h264_dec_fixture(&fix, GARNET_AVD_BUFPOOL_PRIMARY, 0u, 64u * w->workerId, 512u);

        struct garnet_avd_command cmd = {
            .domain = GARNET_AVD_DOMAIN_DECODE,
            .functionBit = GARNET_AVD_DEC_H264,
            .mediaContext = handle[0],
            .codecParams = fix.params,
        };
        const struct garnet_avd_command *cmdItems[1] = { &cmd };
        void *tok[1] = { NULL };
        struct garnet_avd_command_list cList = { .count = 1u, .items = cmdItems };
        struct garnet_avd_command_token_list tList = { .count = 1u, .tokens = tok };
        assert(w->accel->scheduleCommands(w->dp, &cList, &tList) == GARNET_AVD_OK);
        assert(tok[0] != NULL);

        struct garnet_avd_command_query q = { .token = tok[0], .waitMode = 1u };
        struct garnet_avd_command_query_list qList = { .count = 1u, .items = &q };
        assert(w->accel->queryCommandCompletion(w->dp, &qList) == GARNET_AVD_OK);
        assert(q.outStatus == GARNET_AVD_CMD_STATUS_COMPLETE);

        assert(w->accel->freeBufferPool(w->dp, GARNET_AVD_BUFPOOL_PRIMARY) == GARNET_AVD_OK);
        struct garnet_avd_delete_contexts_in delIn = { .count = 1u, .handles = handle };
        assert(w->accel->deleteMediaContexts(w->dp, &delIn) == GARNET_AVD_OK);
    }
    return NULL;
}

static void test_lazy_device_open_and_refcount(void) {
    struct mock_backend_state m;
    init_mock_state(&m);
    struct garnet_va_gva_backend b = make_mock_backend(&m);
    garnet_va_gva_set_backend(&b);

    uint32_t services[1] = { 0x4001u };
    struct garnet_avd_create_input in = { .selectedIndex = 0, .services = services, .serviceMask = 1u };
    struct garnet_avd_accelerator *accel = NULL;
    struct garnet_avd_driver_capability cap;
    memset(&cap, 0, sizeof(cap));

    /* Capability probe only (no media contexts) must hold zero backend sessions. */
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_OK);
    assert(m.openCalls == 0 && m.closeCalls == 0);

    struct garnet_avd_data_path *dp1 = NULL, *dp2 = NULL;
    struct garnet_avd_data_path_create_input dpIn = { .accelerator = accel };
    assert(accel->createDataPath(&dp1, &dpIn) == GARNET_AVD_OK);
    assert(accel->createDataPath(&dp2, &dpIn) == GARNET_AVD_OK);
    assert(m.openCalls == 0 && m.closeCalls == 0);

    uint32_t capOut[7] = {0};
    struct garnet_avd_function_param fp = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .paramTag = GARNET_AVD_FPARAM_CAPS,
        .paramData = capOut,
    };
    struct garnet_avd_function_param_list fpl = { .count = 1u, .items = &fp };
    assert(accel->getFunctionParameter(dp1, &fpl) == GARNET_AVD_OK);
    assert(m.openCalls == 0 && m.closeCalls == 0);

    /* First createMediaContexts acquires the device once; second datapath shares the ref. */
    struct garnet_avd_context_config hevcCfg = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .param0 = 8u,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    const struct garnet_avd_context_config *cfgs[1] = { &hevcCfg };
    void *h1[1] = { NULL }, *h2[1] = { NULL };
    struct garnet_avd_context_config_array arr1 = { .count = 1u, .items = cfgs, .outHandles = h1 };
    struct garnet_avd_create_contexts_io io1 = { .configs = &arr1 };
    assert(accel->createMediaContexts(dp1, &io1) == GARNET_AVD_OK);
    assert(m.openCalls == 1 && m.closeCalls == 0);

    struct garnet_avd_context_config_array arr2 = { .count = 1u, .items = cfgs, .outHandles = h2 };
    struct garnet_avd_create_contexts_io io2 = { .configs = &arr2 };
    assert(accel->createMediaContexts(dp2, &io2) == GARNET_AVD_OK);
    assert(m.openCalls == 1 && m.closeCalls == 0);

    /* Deleting first context keeps device open; deleting last closes it cleanly. */
    struct garnet_avd_delete_contexts_in del1 = { .count = 1u, .handles = h1 };
    struct garnet_avd_delete_contexts_in del2 = { .count = 1u, .handles = h2 };
    assert(accel->deleteMediaContexts(dp1, &del1) == GARNET_AVD_OK);
    assert(m.openCalls == 1 && m.closeCalls == 0);
    assert(accel->deleteMediaContexts(dp2, &del2) == GARNET_AVD_OK);
    assert(m.openCalls == 1 && m.closeCalls == 1);

    /* Re-creating a context lazily re-opens the device, and an active token pins it until retired. */
    assert(accel->createMediaContexts(dp1, &io1) == GARNET_AVD_OK);
    assert(m.openCalls == 2 && m.closeCalls == 1);
    struct garnet_avd_command cmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .mediaContext = h1[0],
    };
    const struct garnet_avd_command *cmdItems[1] = { &cmd };
    void *tok[1] = { NULL };
    struct garnet_avd_command_list cList = { .count = 1u, .items = cmdItems };
    struct garnet_avd_command_token_list tList = { .count = 1u, .tokens = tok };
    assert(accel->scheduleCommands(dp1, &cList, &tList) == GARNET_AVD_OK);
    assert(accel->deleteMediaContexts(dp1, &del1) == GARNET_AVD_OK);
    assert(m.closeCalls == 1); /* unretired fence token still pins device */
    struct garnet_avd_command_query q = { .token = tok[0], .waitMode = 1u };
    struct garnet_avd_command_query_list qList = { .count = 1u, .items = &q };
    assert(accel->queryCommandCompletion(dp1, &qList) == GARNET_AVD_OK);
    assert(m.closeCalls == 2); /* retiring last token closes device */

    assert(accel->destroyDataPath(dp2) == GARNET_AVD_OK);
    assert(accel->destroyDataPath(dp1) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    assert(m.openCalls == 2 && m.closeCalls == 2);
    garnet_va_gva_set_backend(NULL);
}

static void test_concurrent_heic_pool_isolation(void) {
    struct mock_backend_state m;
    init_mock_state(&m);
    m.verifyTaggedPayload = true;
    struct garnet_va_gva_backend b = make_mock_backend(&m);
    garnet_va_gva_set_backend(&b);

    uint32_t services[1] = { 0x4002u };
    struct garnet_avd_create_input in = { .selectedIndex = 0, .services = services, .serviceMask = 1u };
    struct garnet_avd_accelerator *accel = NULL;
    struct garnet_avd_driver_capability cap;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_OK);

    struct garnet_avd_data_path *dp = NULL;
    struct garnet_avd_data_path_create_input dpIn = { .accelerator = accel };
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);

    enum { WORKER_COUNT = 4, ITERATIONS = 25 };
    pthread_t threads[WORKER_COUNT];
    struct heic_worker_args args[WORKER_COUNT];
    for (uint32_t i = 0u; i < WORKER_COUNT; ++i) {
        args[i] = (struct heic_worker_args){
            .accel = accel,
            .dp = dp,
            .workerId = i,
            .iterations = ITERATIONS,
        };
        assert(pthread_create(&threads[i], NULL, heic_worker_thread, &args[i]) == 0);
    }
    for (uint32_t i = 0u; i < WORKER_COUNT; ++i) {
        assert(pthread_join(threads[i], NULL) == 0);
    }

    assert(m.submitCalls == WORKER_COUNT * ITERATIONS);
    assert(m.queryCalls == WORKER_COUNT * ITERATIONS);
    assert(m.createCtxCalls == WORKER_COUNT * ITERATIONS);
    assert(m.destroyCtxCalls == WORKER_COUNT * ITERATIONS);
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    assert(m.openCalls == m.closeCalls && m.openCalls >= 1);
    garnet_va_gva_set_backend(NULL);
}

struct safe_read_range_guard {
    uintptr_t validBase;
    size_t validLen;
    int reads;
};

static bool guarded_safe_read_hook(void *userCtx, const void *src, void *dst, size_t len) {
    struct safe_read_range_guard *g = (struct safe_read_range_guard *)userCtx;
    g->reads++;
    const uintptr_t addr = (uintptr_t)src;
    if (addr < g->validBase) return false;
    const size_t off = (size_t)(addr - g->validBase);
    if (off > g->validLen || len > g->validLen - off) return false;
    memcpy(dst, src, len);
    return true;
}

static void test_safe_read_bad_pointers(void) {
    /* Direct safe-read bounds checks. */
    uint8_t dst[64];
    memset(dst, 0xCC, sizeof(dst));
    assert(!garnet_avd_safe_read(NULL, dst, 4u));
    assert(dst[0] == 0u && dst[3] == 0u);
    assert(!garnet_avd_safe_read((const void *)0x270u, dst, 4u));
    assert(!garnet_avd_safe_read((const void *)(UINTPTR_MAX - 2u), dst, 8u));
    assert(!garnet_avd_safe_read(dst, dst, GARNET_AVD_SAFE_READ_MAX_BYTES + 1u));
    assert(!garnet_avd_safe_read_at((const void *)(UINTPTR_MAX - 16u), 32u, dst, 4u));

    /* Slice-table safe-read bounds & fault rejection. */
    uint32_t validSlices[4] = { 0u, 128u, 256u, 512u };
    uint32_t outSlices[4] = { 0u };
    struct safe_read_range_guard sliceGuard = {
        .validBase = (uintptr_t)validSlices,
        .validLen = sizeof(validSlices),
    };
    garnet_va_gva_set_safe_read_hook(guarded_safe_read_hook, &sliceGuard);
    assert(garnet_avd_safe_read_slice_table(validSlices, 4u, sizeof(uint32_t),
                                            outSlices, sizeof(outSlices)) == GARNET_AVD_OK);
    assert(outSlices[0] == 0u && outSlices[3] == 512u);
    /* Truncated slice table (only 3 entries mapped, 4 requested) fails cleanly with BAD_PARAM. */
    sliceGuard.validLen = 3u * sizeof(uint32_t);
    assert(garnet_avd_safe_read_slice_table(validSlices, 4u, sizeof(uint32_t),
                                            outSlices, sizeof(outSlices)) == GARNET_AVD_ERR_BAD_PARAM);
    /* Excessive slice count and bad/stale pointer rejected. */
    assert(garnet_avd_safe_read_slice_table(validSlices, GARNET_AVD_MAX_SLICES + 1u, sizeof(uint32_t),
                                            outSlices, sizeof(outSlices)) == GARNET_AVD_ERR_BAD_PARAM);
    assert(garnet_avd_safe_read_slice_table((const void *)0xdeadbeef0000ull, 2u, sizeof(uint32_t),
                                            outSlices, sizeof(outSlices)) == GARNET_AVD_ERR_BAD_PARAM);
    garnet_va_gva_set_safe_read_hook(NULL, NULL);

    /* ScheduleCommands must reject bad, stale, or truncated codecParams with BAD_PARAM (0 submits). */
    struct mock_backend_state m;
    init_mock_state(&m);
    struct garnet_va_gva_backend b = make_mock_backend(&m);
    garnet_va_gva_set_backend(&b);

    uint32_t services[1] = { 0x4003u };
    struct garnet_avd_create_input in = { .selectedIndex = 0, .services = services, .serviceMask = 1u };
    struct garnet_avd_accelerator *accel = NULL;
    struct garnet_avd_driver_capability cap;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_OK);

    struct garnet_avd_data_path *dp = NULL;
    struct garnet_avd_data_path_create_input dpIn = { .accelerator = accel };
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);

    struct garnet_avd_context_config h264Cfg = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .param0 = 8u,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    struct garnet_avd_context_config hevcCfg = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .param0 = 10u,
        .width = 3840u,
        .height = 2160u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_X420,
    };
    const struct garnet_avd_context_config *cfgs[2] = { &h264Cfg, &hevcCfg };
    void *h[2] = { NULL, NULL };
    struct garnet_avd_context_config_array arr = { .count = 2u, .items = cfgs, .outHandles = h };
    struct garnet_avd_create_contexts_io cio = { .configs = &arr };
    assert(accel->createMediaContexts(dp, &cio) == GARNET_AVD_OK);

    void *bufPtrs[1] = { NULL };
    struct garnet_avd_buffer_pool_alloc pAlloc = {
        .poolType = GARNET_AVD_BUFPOOL_PRIMARY,
        .bufferSize = 4096u,
        .bufferCount = 1u,
        .outBufferPtrs = bufPtrs,
    };
    assert(garnet_avd_allocate_context_buffer_pool(dp, h[0], &pAlloc) == GARNET_AVD_OK);

    /* 1. Low non-NULL pointer (NULL + offset) */
    struct garnet_avd_command badCmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .mediaContext = h[0],
        .codecParams = (const void *)0x100u,
    };
    const struct garnet_avd_command *items[1] = { &badCmd };
    void *tok[1] = { NULL };
    struct garnet_avd_command_list cList = { .count = 1u, .items = items };
    struct garnet_avd_command_token_list tList = { .count = 1u, .tokens = tok };
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_BAD_PARAM);
    assert(m.submitCalls == 0);

    /* 2. Stale / unmapped high pointer via injectable safe-read hook */
    struct test_h264_dec_fixture h264Fix;
    init_h264_dec_fixture(&h264Fix, GARNET_AVD_BUFPOOL_PRIMARY, 0u, 0u, 512u);

    struct safe_read_range_guard paramGuard = {
        .validBase = (uintptr_t)&h264Fix,
        .validLen = GARNET_AVD_H264_DEC_SLICE_PTRS_OFF, /* truncated right before slicePtrs! */
    };
    garnet_va_gva_set_safe_read_hook(guarded_safe_read_hook, &paramGuard);

    badCmd.codecParams = (const void *)0x7fff00001000ull; /* unmapped stale pointer */
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_BAD_PARAM);
    assert(m.submitCalls == 0);

    /* 3. Truncated H.264 codecParams fails cleanly at +0x290 without submitting. */
    badCmd.codecParams = h264Fix.params;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_BAD_PARAM);
    assert(m.submitCalls == 0 && paramGuard.reads > 0);

    /* 4. Unmapped non-NULL HEVC codecParams also fails cleanly with BAD_PARAM. */
    struct garnet_avd_command badHevc = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .mediaContext = h[1],
        .codecParams = (const void *)0x7fff00002000ull,
    };
    items[0] = &badHevc;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_BAD_PARAM);
    assert(m.submitCalls == 0);

    /* 5. Full valid range succeeds cleanly. */
    paramGuard.validLen = sizeof(h264Fix);
    items[0] = &badCmd;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
    assert(m.submitCalls == 1 && m.lastBitstreamBytes == 512u);

    struct garnet_avd_command_query q = { .token = tok[0], .waitMode = 1u };
    struct garnet_avd_command_query_list qList = { .count = 1u, .items = &q };
    assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);

    garnet_va_gva_set_safe_read_hook(NULL, NULL);
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    garnet_va_gva_set_backend(NULL);
}

static void test_explicit_per_context_buffer_pools(void) {
    struct mock_backend_state m;
    init_mock_state(&m);
    struct garnet_va_gva_backend b = make_mock_backend(&m);
    garnet_va_gva_set_backend(&b);

    uint32_t services[1] = { 0x4004u };
    struct garnet_avd_create_input in = { .selectedIndex = 0, .services = services, .serviceMask = 1u };
    struct garnet_avd_accelerator *accel = NULL;
    struct garnet_avd_driver_capability cap;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_OK);

    struct garnet_avd_data_path *dp = NULL;
    struct garnet_avd_data_path_create_input dpIn = { .accelerator = accel };
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);

    struct garnet_avd_context_config cfg = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .param0 = 8u,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    const struct garnet_avd_context_config *cfgs[2] = { &cfg, &cfg };
    void *h[2] = { NULL, NULL };
    struct garnet_avd_context_config_array arr = { .count = 2u, .items = cfgs, .outHandles = h };
    struct garnet_avd_create_contexts_io cio = { .configs = &arr };
    assert(accel->createMediaContexts(dp, &cio) == GARNET_AVD_OK);

    /* Allocate PRIMARY pool independently for h[0] and h[1] on the same dp and thread. */
    void *ptrA[1] = { NULL }, *ptrB[1] = { NULL };
    struct garnet_avd_buffer_pool_alloc allocA = {
        .poolType = GARNET_AVD_BUFPOOL_PRIMARY,
        .bufferSize = 4096u,
        .bufferCount = 1u,
        .outBufferPtrs = ptrA,
    };
    struct garnet_avd_buffer_pool_alloc allocB = {
        .poolType = GARNET_AVD_BUFPOOL_PRIMARY,
        .bufferSize = 8192u,
        .bufferCount = 1u,
        .outBufferPtrs = ptrB,
    };
    assert(garnet_avd_allocate_context_buffer_pool(dp, h[0], &allocA) == GARNET_AVD_OK);
    assert(garnet_avd_allocate_context_buffer_pool(dp, h[1], &allocB) == GARNET_AVD_OK);
    assert(ptrA[0] != NULL && ptrB[0] != NULL && ptrA[0] != ptrB[0]);
    memset(ptrA[0], 0xAA, 4096u);
    memset(ptrB[0], 0xBB, 8192u);

    /* Freeing h[0]'s pool must NOT disturb h[1]'s active pool. */
    assert(garnet_avd_free_context_buffer_pool(dp, h[0], GARNET_AVD_BUFPOOL_PRIMARY) == GARNET_AVD_OK);

    struct test_h264_dec_fixture fix;
    init_h264_dec_fixture(&fix, GARNET_AVD_BUFPOOL_PRIMARY, 0u, 0u, 1024u);

    struct garnet_avd_command cmd0 = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .mediaContext = h[0],
        .codecParams = fix.params,
    };
    struct garnet_avd_command cmd1 = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .mediaContext = h[1],
        .codecParams = fix.params,
    };
    const struct garnet_avd_command *one[1] = { &cmd0 };
    void *tok[1] = { NULL };
    struct garnet_avd_command_list cList = { .count = 1u, .items = one };
    struct garnet_avd_command_token_list tList = { .count = 1u, .tokens = tok };
    /* h[0] has no pool anymore -> fails closed; h[1] still resolves its exact ptrB[0]. */
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_BAD_PARAM);
    one[0] = &cmd1;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
    assert(m.lastBitstreamData == ptrB[0] && m.lastBitstreamBytes == 1024u);
    assert(((const uint8_t *)m.lastBitstreamData)[0] == 0xBBu);

    struct garnet_avd_command_query q = { .token = tok[0], .waitMode = 1u };
    struct garnet_avd_command_query_list qList = { .count = 1u, .items = &q };
    assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);

    /* Deleting h[1] automatically releases its context-owned pool (LSan verifies 0 leaks). */
    struct garnet_avd_delete_contexts_in delIn = { .count = 2u, .handles = h };
    assert(accel->deleteMediaContexts(dp, &delIn) == GARNET_AVD_OK);
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    assert(m.openCalls == 1 && m.closeCalls == 1);
    garnet_va_gva_set_backend(NULL);
}

static void test_macos26_abi_and_live_roundtrip(void) {
    /* Zero-copy HEIC tile sub-rect plane offset math (8-bit NV12 and 10-bit P010). */
    const uint64_t nv12Base[2] = { 0ull, 2048ull * 1088ull };
    const uint32_t nv12Pitch[2] = { 2048u, 2048u };
    const uint64_t nv12Total = 2048ull * 1088ull + 2048ull * 544ull;
    uint64_t tileOff[2] = { 0ull, 0ull };
    assert(garnet_avd_compute_tile_plane_offsets(1920u, 1080u, nv12Total, nv12Base, nv12Pitch,
                                                 false, 512u, 512u, 512u, 512u, tileOff));
    assert(tileOff[0] == 512ull * 2048ull + 512ull);
    assert(tileOff[1] == nv12Base[1] + 256ull * 2048ull + 512ull);

    const uint64_t p010Base[2] = { 0ull, 4096ull * 2160ull };
    const uint32_t p010Pitch[2] = { 4096u, 4096u };
    const uint64_t p010Total = 4096ull * 2160ull + 4096ull * 1080ull;
    assert(garnet_avd_compute_tile_plane_offsets(2048u, 2160u, p010Total, p010Base, p010Pitch,
                                                 true, 512u, 512u, 512u, 512u, tileOff));
    assert(tileOff[0] == 512ull * 4096ull + 1024ull);
    assert(tileOff[1] == p010Base[1] + 256ull * 4096ull + 1024ull);

    /* Fail-closed tile checks: odd coord, OOB right/bottom, unaligned x (not 4-byte aligned). */
    assert(!garnet_avd_compute_tile_plane_offsets(1920u, 1080u, nv12Total, nv12Base, nv12Pitch,
                                                  false, 513u, 512u, 512u, 512u, tileOff));
    assert(!garnet_avd_compute_tile_plane_offsets(1920u, 1080u, nv12Total, nv12Base, nv12Pitch,
                                                  false, 512u, 513u, 512u, 512u, tileOff));
    assert(!garnet_avd_compute_tile_plane_offsets(1920u, 1080u, nv12Total, nv12Base, nv12Pitch,
                                                  false, 1536u, 512u, 512u, 512u, tileOff));
    assert(!garnet_avd_compute_tile_plane_offsets(1920u, 1080u, nv12Total, nv12Base, nv12Pitch,
                                                  false, 2u, 0u, 512u, 512u, tileOff));

    /* Odd-dimension HEIC edge tiles (513x513, odd tileW only, odd tileH only) on NV12 & P010. */
    const uint64_t oddNv12Base[2] = { 0ull, 1088ull * 1026ull };
    const uint32_t oddNv12Pitch[2] = { 1088u, 1088u };
    const uint64_t oddNv12Total = 1088ull * 1026ull + 1088ull * 513ull;
    assert(garnet_avd_compute_tile_plane_offsets(1025u, 1025u, oddNv12Total, oddNv12Base,
                                                 oddNv12Pitch, false, 512u, 512u, 513u, 513u,
                                                 tileOff));
    assert(tileOff[0] == 512ull * 1088ull + 512ull);
    assert(tileOff[1] == oddNv12Base[1] + 256ull * 1088ull + 512ull);
    assert(garnet_avd_compute_tile_plane_offsets(1025u, 1024u, oddNv12Total, oddNv12Base,
                                                 oddNv12Pitch, false, 512u, 512u, 513u, 512u,
                                                 tileOff));
    assert(garnet_avd_compute_tile_plane_offsets(1024u, 1025u, oddNv12Total, oddNv12Base,
                                                 oddNv12Pitch, false, 512u, 512u, 512u, 513u,
                                                 tileOff));

    /* tileH == 1 edge case: chromaH == 1 must not underflow (chromaH - 1u). */
    assert(garnet_avd_compute_tile_plane_offsets(1025u, 513u, oddNv12Total, oddNv12Base,
                                                 oddNv12Pitch, false, 512u, 512u, 513u, 1u,
                                                 tileOff));
    assert(tileOff[0] == 512ull * 1088ull + 512ull);
    assert(tileOff[1] == oddNv12Base[1] + 256ull * 1088ull + 512ull);
    const uint64_t oneRowBase[2] = { 0ull, 516ull };
    const uint32_t oneRowPitch[2] = { 516u, 516u };
    assert(garnet_avd_compute_tile_plane_offsets(513u, 1u, 1032ull, oneRowBase, oneRowPitch,
                                                 false, 0u, 0u, 513u, 1u, tileOff));
    assert(tileOff[0] == 0ull && tileOff[1] == 516ull);
    /* Tight backing on tileH == 1: 513 bytes in chroma plane fails (needs 514), 514 passes. */
    assert(!garnet_avd_compute_tile_plane_offsets(513u, 1u, 516ull + 513ull, oneRowBase,
                                                  oneRowPitch, false, 0u, 0u, 513u, 1u, tileOff));
    assert(garnet_avd_compute_tile_plane_offsets(513u, 1u, 516ull + 514ull, oneRowBase,
                                                 oneRowPitch, false, 0u, 0u, 513u, 1u, tileOff));

    /* Odd tileW == 513 tight chroma pitch: NV12 chromaRowBytes is 514 (> luma 513). */
    const uint64_t tightNv12Base[2] = { 0ull, 516ull * 513ull };
    const uint32_t tightBadPitch[2] = { 513u, 513u };
    const uint32_t tight514Pitch[2] = { 513u, 514u };
    const uint32_t tight516Pitch[2] = { 516u, 516u };
    const uint64_t tight514Total = tightNv12Base[1] + 514ull * 257ull;
    const uint64_t tight516Total = tightNv12Base[1] + 516ull * 257ull;
    assert(!garnet_avd_compute_tile_plane_offsets(513u, 513u, tight516Total, tightNv12Base,
                                                  tightBadPitch, false, 0u, 0u, 513u, 513u,
                                                  tileOff));
    assert(garnet_avd_compute_tile_plane_offsets(513u, 513u, tight514Total, tightNv12Base,
                                                 tight514Pitch, false, 0u, 0u, 513u, 513u,
                                                 tileOff));
    assert(garnet_avd_compute_tile_plane_offsets(513u, 513u, tight516Total, tightNv12Base,
                                                 tight516Pitch, false, 0u, 0u, 513u, 513u,
                                                 tileOff));
    /* Backing 1 byte short of span1 (514-byte last chroma row) must fail. */
    assert(!garnet_avd_compute_tile_plane_offsets(513u, 513u, tight514Total - 1ull, tightNv12Base,
                                                  tight514Pitch, false, 0u, 0u, 513u, 513u,
                                                  tileOff));

    /* 10-bit P010 odd tileW == 513: luma rowBytes = 1026, chromaRowBytes = 1028. */
    const uint64_t oddP010Base[2] = { 0ull, 1028ull * 513ull };
    const uint32_t oddP010BadPitch[2] = { 1026u, 1026u };
    const uint32_t oddP010OkPitch[2] = { 1028u, 1028u };
    const uint64_t oddP010Total = oddP010Base[1] + 1028ull * 257ull;
    assert(!garnet_avd_compute_tile_plane_offsets(513u, 513u, oddP010Total, oddP010Base,
                                                  oddP010BadPitch, true, 0u, 0u, 513u, 513u,
                                                  tileOff));
    assert(garnet_avd_compute_tile_plane_offsets(513u, 513u, oddP010Total, oddP010Base,
                                                 oddP010OkPitch, true, 0u, 0u, 513u, 513u,
                                                 tileOff));
    assert(garnet_avd_compute_tile_plane_offsets(513u, 1u, oddP010Total, oddP010Base,
                                                 oddP010OkPitch, true, 0u, 0u, 513u, 1u,
                                                 tileOff));
    /* Odd tileX / tileY remain rejected even when tileW / tileH are odd. */
    assert(!garnet_avd_compute_tile_plane_offsets(1025u, 1025u, oddNv12Total, oddNv12Base,
                                                  oddNv12Pitch, false, 513u, 512u, 511u, 513u,
                                                  tileOff));
    assert(!garnet_avd_compute_tile_plane_offsets(1025u, 1025u, oddNv12Total, oddNv12Base,
                                                  oddNv12Pitch, false, 512u, 513u, 513u, 511u,
                                                  tileOff));

    struct mock_backend_state m;
    init_mock_state(&m);
    m.allowEncode = true;
    struct garnet_va_gva_backend b = make_mock_backend(&m);
    garnet_va_gva_set_backend(&b);

    uint32_t services[1] = { 0x4005u };
    struct garnet_avd_create_input in = { .selectedIndex = 0, .services = services, .serviceMask = 1u };
    struct garnet_avd_accelerator *accel = NULL;
    struct garnet_avd_driver_capability cap;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_OK);

    struct garnet_avd_data_path *dp = NULL;
    struct garnet_avd_data_path_create_input dpIn = { .accelerator = accel };
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);

    /* CreateContexts param0 (engineId/profile mode): 1/2/4 => 8-bit; 3/5 => 10-bit (HEVC ok, H.264 rejected). */
    struct garnet_avd_context_config h264Mode4 = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .param0 = 4u, /* vcn0 engineId */
        .param1 = 0x59a6000u,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    struct garnet_avd_context_config hevcMode3 = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .param0 = 3u, /* 10-bit profile mode */
        .param1 = 0x59a6000u,
        .width = 3840u,
        .height = 2160u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_X420,
    };
    struct garnet_avd_context_config h264Mode3Bad = h264Mode4;
    h264Mode3Bad.param0 = 3u; /* 10-bit not supported on H.264 */
    const struct garnet_avd_context_config *oneBad[1] = { &h264Mode3Bad };
    void *badH[1] = { NULL };
    struct garnet_avd_context_config_array badArr = { .count = 1u, .items = oneBad, .outHandles = badH };
    struct garnet_avd_create_contexts_io badIo = { .configs = &badArr };
    assert(accel->createMediaContexts(dp, &badIo) == GARNET_AVD_ERR_CONTEXT_FAIL);

    /* Strict codec/DRM allowlist on createMediaContexts: MPEG-2, VC-1, JPEG, VP9, DRM 0x80 rejected. */
    const uint64_t disallowedDec[] = {
        GARNET_AVD_DEC_MPEG2,
        GARNET_AVD_DEC_VC1,
        GARNET_AVD_DEC_JPEG,
        GARNET_AVD_DEC_VP9,
    };
    for (size_t i = 0; i < sizeof(disallowedDec) / sizeof(disallowedDec[0]); ++i) {
        struct garnet_avd_context_config rej = h264Mode4;
        rej.functionBit = disallowedDec[i];
        oneBad[0] = &rej;
        assert(accel->createMediaContexts(dp, &badIo) == GARNET_AVD_ERR_CONTEXT_FAIL);
    }
    struct garnet_avd_context_config drmBad = {
        .domain = GARNET_AVD_DOMAIN_DRM,
        .functionBit = 2ull,
        .width = 1920u,
        .height = 1080u,
    };
    oneBad[0] = &drmBad;
    assert(accel->createMediaContexts(dp, &badIo) == GARNET_AVD_ERR_CONTEXT_FAIL);

    struct garnet_avd_context_config ppCfg = {
        .domain = GARNET_AVD_DOMAIN_POSTPROC,
        .functionBit = GARNET_AVD_PP_OUTPUT,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_NV12,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    struct garnet_avd_context_config h264EncCfg = {
        .domain = GARNET_AVD_DOMAIN_ENCODE,
        .functionBit = GARNET_AVD_ENC_H264,
        .param0 = 4u,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_NV12,
        .dstFourCC = GARNET_AVD_FOURCC_RAWB,
    };
    struct garnet_avd_context_config hevcEncCfg = {
        .domain = GARNET_AVD_DOMAIN_ENCODE,
        .functionBit = GARNET_AVD_ENC_HEVC,
        .param0 = 5u, /* 10-bit encode mode */
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_X420,
        .dstFourCC = GARNET_AVD_FOURCC_RAWB,
    };
    const struct garnet_avd_context_config *cfgs[5] = {
        &h264Mode4, &hevcMode3, &ppCfg, &h264EncCfg, &hevcEncCfg,
    };
    void *handles[5] = {0};
    struct garnet_avd_context_config_array arr = { .count = 5u, .items = cfgs, .outHandles = handles };
    struct garnet_avd_create_contexts_io cio = { .configs = &arr };
    assert(accel->createMediaContexts(dp, &cio) == GARNET_AVD_OK);

    /* GetFunctionParameter(0x0b) returns exact Navi tile alignment for H.264 and HEVC decode. */
    struct garnet_avd_tile_caps h264Tile;
    memset(&h264Tile, 0, sizeof(h264Tile));
    struct garnet_avd_function_param fp = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .mediaContext = handles[0],
        .paramTag = GARNET_AVD_FPARAM_CAPS,
        .paramData = &h264Tile,
    };
    struct garnet_avd_function_param_list fpl = { .count = 1u, .items = &fp };
    assert(accel->getFunctionParameter(dp, &fpl) == GARNET_AVD_OK);
    assert(h264Tile.tileWidthAlignment == 32u && h264Tile.tileHeightAlignment == 2u &&
           h264Tile.maxCanvasRowBytes == 4096u && h264Tile.minTileWidth == 64u &&
           h264Tile.minTileHeight == 64u && h264Tile.maxTileWidth == 4096u &&
           h264Tile.maxTileHeight == 2304u);

    /* Allocate PRIMARY buffer pool (4 x 16 KiB) for decode/encode round-trips. */
    void *poolPtrs[4] = {0};
    struct garnet_avd_buffer_pool_alloc pAlloc = {
        .poolType = GARNET_AVD_BUFPOOL_PRIMARY,
        .bufferSize = 16384u,
        .bufferCount = 4u,
        .outBufferPtrs = poolPtrs,
    };
    assert(accel->allocateBufferPool(dp, &pAlloc) == GARNET_AVD_OK);

    /* 1. H.264 multi-slice decode round-trip with chainedOutput IOSurfaceRef and picParams. */
    uint8_t h264PicParams[0x840];
    memset(h264PicParams, 0, sizeof(h264PicParams));
    uint32_t wMbsM1 = 119u, hMbsM1 = 67u, frameMbsOnly = 1u;
    memcpy(h264PicParams + GARNET_AVD_H264_PIC_WIDTH_MBS_OFF, &wMbsM1, 4u);
    memcpy(h264PicParams + GARNET_AVD_H264_PIC_HEIGHT_MBS_OFF, &hMbsM1, 4u);
    memcpy(h264PicParams + GARNET_AVD_H264_PIC_FRAME_MBS_OFF, &frameMbsOnly, 4u);

    struct test_h264_dec_fixture h264Fix;
    init_h264_dec_fixture(&h264Fix, GARNET_AVD_BUFPOOL_PRIMARY, 1u, 128u, 400u);
    h264Fix.slices[1].sliceOffset = 528u;
    h264Fix.slices[1].sliceBytes = 600u;
    h264Fix.slicePtrs[1] = &h264Fix.slices[1];
    uint32_t h264Slices = 2u;
    uint32_t h264TileX = 64u, h264TileY = 32u;
    const void *h264PicPtr = h264PicParams;
    memcpy(h264Fix.params + GARNET_AVD_H264_DEC_PIC_PARAMS_OFF, &h264PicPtr, sizeof(h264PicPtr));
    memcpy(h264Fix.params + GARNET_AVD_H264_DEC_SLICE_COUNT_OFF, &h264Slices, 4u);
    memcpy(h264Fix.params + GARNET_AVD_H264_DEC_TILE_X_OFF, &h264TileX, 4u);
    memcpy(h264Fix.params + GARNET_AVD_H264_DEC_TILE_Y_OFF, &h264TileY, 4u);

    uint8_t ppParams[0x20];
    memset(ppParams, 0, sizeof(ppParams));
    void *fakeH264Surf = (void *)(uintptr_t)0x12340000ull;
    memcpy(ppParams + GARNET_AVD_PP_OUT_SURFACE_OFF, &fakeH264Surf, sizeof(fakeH264Surf));
    struct garnet_avd_command ppCmd = {
        .domain = GARNET_AVD_DOMAIN_POSTPROC,
        .functionBit = GARNET_AVD_PP_OUTPUT,
        .mediaContext = handles[0],
        .codecParams = ppParams,
    };
    struct garnet_avd_command h264Cmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .mediaContext = handles[0],
        .codecParams = h264Fix.params,
        .chainedOutputCmd = &ppCmd,
    };
    const struct garnet_avd_command *oneCmd[1] = { &h264Cmd };
    void *tok[1] = { NULL };
    struct garnet_avd_command_list cList = { .count = 1u, .items = oneCmd };
    struct garnet_avd_command_token_list tList = { .count = 1u, .tokens = tok };
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
    assert(m.lastRoute == GARNET_AVD_ROUTE_H264_DECODE && m.lastHasPoolRef &&
           m.lastPoolType == GARNET_AVD_BUFPOOL_PRIMARY && m.lastPoolIndex == 1u &&
           m.lastBitstreamOffset == 128u && m.lastBitstreamBytes == 1000u &&
           m.lastBitstreamData == (const uint8_t *)poolPtrs[1] + 128u &&
           m.lastSliceCount == 2u && m.lastSliceOffsets[0] == 0u && m.lastSliceOffsets[1] == 400u &&
           m.lastOutputSurfaceRef == fakeH264Surf && m.lastTileOffsetX == 64u && m.lastTileOffsetY == 32u &&
           m.lastPicWidth == 1920u && m.lastPicHeight == 1088u);

    struct garnet_avd_command_query q = { .token = tok[0], .waitMode = 1u };
    struct garnet_avd_command_query_list qList = { .count = 1u, .items = &q };
    assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);
    assert(q.outStatus == GARNET_AVD_CMD_STATUS_COMPLETE);

    /* Bad slicePtrs pointer fails safely with GARNET_AVD_ERR_BAD_PARAM. */
    const void *badPtr = (const void *)0x200u;
    memcpy(h264Fix.params + GARNET_AVD_H264_DEC_SLICE_PTRS_OFF, &badPtr, sizeof(badPtr));
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_BAD_PARAM);

    /* 2. HEVC 10-bit HEIC tile decode round-trip (contiguous 0x328-stride slice array on implicit PRIMARY). */
    uint8_t hevcPicParams[0xe40];
    memset(hevcPicParams, 0, sizeof(hevcPicParams));
    uint32_t hevcW = 512u, hevcH = 512u, hevcBd = 2u;
    memcpy(hevcPicParams + GARNET_AVD_HEVC_PIC_WIDTH_OFF, &hevcW, 4u);
    memcpy(hevcPicParams + GARNET_AVD_HEVC_PIC_HEIGHT_OFF, &hevcH, 4u);
    memcpy(hevcPicParams + GARNET_AVD_HEVC_PIC_BITDEPTH_LUMA_OFF, &hevcBd, 4u);

    uint8_t hevcSlicesBuf[2u * GARNET_AVD_HEVC_SLICE_STRIDE];
    memset(hevcSlicesBuf, 0, sizeof(hevcSlicesBuf));
    uint32_t hevcPoolIdx = 2u;
    uint64_t s0Off = 256ull, s1Off = 768ull;
    uint32_t s0Len = 512u, s1Len = 1024u;
    memcpy(hevcSlicesBuf + GARNET_AVD_HEVC_SLICE_POOL_INDEX_OFF, &hevcPoolIdx, 4u);
    memcpy(hevcSlicesBuf + GARNET_AVD_HEVC_SLICE_BS_OFFSET_OFF, &s0Off, 8u);
    memcpy(hevcSlicesBuf + GARNET_AVD_HEVC_SLICE_BS_BYTES_OFF, &s0Len, 4u);
    memcpy(hevcSlicesBuf + GARNET_AVD_HEVC_SLICE_STRIDE + GARNET_AVD_HEVC_SLICE_POOL_INDEX_OFF, &hevcPoolIdx, 4u);
    memcpy(hevcSlicesBuf + GARNET_AVD_HEVC_SLICE_STRIDE + GARNET_AVD_HEVC_SLICE_BS_OFFSET_OFF, &s1Off, 8u);
    memcpy(hevcSlicesBuf + GARNET_AVD_HEVC_SLICE_STRIDE + GARNET_AVD_HEVC_SLICE_BS_BYTES_OFF, &s1Len, 4u);

    uint8_t hevcParams[0x70];
    memset(hevcParams, 0, sizeof(hevcParams));
    void *fakeHevcSurf = (void *)(uintptr_t)0x56780000ull;
    const void *hevcPicPtr = hevcPicParams;
    const void *hevcSlicesPtr = hevcSlicesBuf;
    uint32_t hevcSliceCount = 2u, heicX = 512u, heicY = 1024u;
    memcpy(hevcParams + GARNET_AVD_HEVC_DEC_OUT_SURFACE_OFF, &fakeHevcSurf, sizeof(fakeHevcSurf));
    memcpy(hevcParams + GARNET_AVD_HEVC_DEC_PIC_PARAMS_OFF, &hevcPicPtr, sizeof(hevcPicPtr));
    memcpy(hevcParams + GARNET_AVD_HEVC_DEC_SLICE_COUNT_OFF, &hevcSliceCount, 4u);
    memcpy(hevcParams + GARNET_AVD_HEVC_DEC_SLICES_PTR_OFF, &hevcSlicesPtr, sizeof(hevcSlicesPtr));
    memcpy(hevcParams + GARNET_AVD_HEVC_DEC_TILE_X_OFF, &heicX, 4u);
    memcpy(hevcParams + GARNET_AVD_HEVC_DEC_TILE_Y_OFF, &heicY, 4u);

    struct garnet_avd_command hevcCmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .mediaContext = handles[1],
        .codecParams = hevcParams,
    };
    oneCmd[0] = &hevcCmd;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
    assert(m.lastRoute == GARNET_AVD_ROUTE_HEVC_DECODE && m.lastHasPoolRef &&
           m.lastPoolType == GARNET_AVD_BUFPOOL_PRIMARY && m.lastPoolIndex == 2u &&
           m.lastBitstreamOffset == 256u && m.lastBitstreamBytes == 1536u &&
           m.lastBitstreamData == (const uint8_t *)poolPtrs[2] + 256u &&
           m.lastSliceCount == 2u && m.lastSliceOffsets[0] == 0u && m.lastSliceOffsets[1] == 512u &&
           m.lastOutputSurfaceRef == fakeHevcSurf && m.lastTileOffsetX == 512u && m.lastTileOffsetY == 1024u &&
           m.lastPicWidth == 512u && m.lastPicHeight == 512u);
    q.token = tok[0];
    assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);

    /* Mixed poolIndex across HEVC slices is normalized into a contiguous owned AU. */
    {
        uint32_t mismatchIdx = 1u;
        uint8_t expected[1536];
        memcpy(expected, (uint8_t *)poolPtrs[2] + 256u, 512u);
        memcpy(expected + 512u, (uint8_t *)poolPtrs[1] + 768u, 1024u);
        memcpy(hevcSlicesBuf + GARNET_AVD_HEVC_SLICE_STRIDE + GARNET_AVD_HEVC_SLICE_POOL_INDEX_OFF, &mismatchIdx, 4u);
        assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
        assert(m.lastPoolIndex == 2u && m.lastBitstreamOffset == 0u &&
               m.lastBitstreamBytes == 1536u && m.lastSliceCount == 2u &&
               m.lastSliceOffsets[0] == 0u && m.lastSliceOffsets[1] == 512u &&
               m.lastBitstreamData != (const uint8_t *)poolPtrs[2] + 256u &&
               m.lastBitstreamBufBytes == sizeof(expected) &&
               memcmp(m.lastBitstreamBuf, expected, sizeof(expected)) == 0);
        q.token = tok[0];
        assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);
        /* Restore original pool index for subsequent tests. */
        memcpy(hevcSlicesBuf + GARNET_AVD_HEVC_SLICE_STRIDE + GARNET_AVD_HEVC_SLICE_POOL_INDEX_OFF,
               &hevcPoolIdx, 4u);
    }

    /* 3. H.264 encode (+0x00/+0x04/+0x20/+0x330) and HEVC encode (+0x10/+0x398/+0x39c/+0x3b8) round-trips. */
    uint8_t h264EncParams[0x340];
    uint8_t h264Feedback[0x80];
    memset(h264EncParams, 0, sizeof(h264EncParams));
    memset(h264Feedback, 0, sizeof(h264Feedback));
    uint32_t encPoolType = GARNET_AVD_BUFPOOL_PRIMARY, encPoolIdx = 0u;
    void *fakeEncInSurf = (void *)(uintptr_t)0x9abc0000ull;
    void *fbPtr = h264Feedback;
    memcpy(h264EncParams + GARNET_AVD_H264_ENC_POOL_TYPE_OFF, &encPoolType, 4u);
    memcpy(h264EncParams + GARNET_AVD_H264_ENC_POOL_INDEX_OFF, &encPoolIdx, 4u);
    memcpy(h264EncParams + GARNET_AVD_H264_ENC_IN_SURFACE_OFF, &fakeEncInSurf, sizeof(fakeEncInSurf));
    memcpy(h264EncParams + GARNET_AVD_H264_ENC_FEEDBACK_PTR_OFF, &fbPtr, sizeof(fbPtr));
    struct garnet_avd_command h264EncCmd = {
        .domain = GARNET_AVD_DOMAIN_ENCODE,
        .functionBit = GARNET_AVD_ENC_H264,
        .mediaContext = handles[3],
        .codecParams = h264EncParams,
    };
    oneCmd[0] = &h264EncCmd;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
    assert(m.lastRoute == GARNET_AVD_ROUTE_H264_ENCODE &&
           m.lastInputSurfaceRef == fakeEncInSurf &&
           m.lastEncodeOutData == poolPtrs[0] && m.lastEncodeOutCapacity == 16384u &&
           m.lastEncodeRingDst == (uint32_t *)(h264EncParams + GARNET_AVD_H264_ENC_RING_START_OFF) &&
           m.lastEncodeFeedbackBitsDst == (uint32_t *)(h264Feedback + GARNET_AVD_H264_ENC_FEEDBACK_BITS_OFF));
    q.token = tok[0];
    assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);

    /* Records the client leaves out keep the defaults; the ones it fills in decide keyframes, QP and profile. */
    assert(!m.lastForceKeyframe && m.lastEncodeQp == 0u && m.lastEncodeProfileIdc == 0u);
    uint32_t sequence[8] = {0u}, nalRecord[4] = {0u}, rateRecord[8] = {0u};
    const void *sequencePtr = sequence, *nalPtr = nalRecord, *ratePtr = rateRecord;
    sequence[GARNET_AVD_H264_ENC_SEQ_PROFILE_OFF / 4u] = 77u;
    memcpy(h264EncParams + GARNET_AVD_H264_ENC_SEQUENCE_PTR_OFF, &sequencePtr, sizeof(sequencePtr));
    memcpy(h264EncParams + GARNET_AVD_H264_ENC_NAL_PTR_OFF, &nalPtr, sizeof(nalPtr));
    memcpy(h264EncParams + GARNET_AVD_H264_ENC_RATE_PTR_OFF, &ratePtr, sizeof(ratePtr));
    const struct { uint32_t nal, qp, wantQp; bool key; } frames[] = {
        { 5u, 35u, 35u, true }, { 1u, 12u, 12u, false }, { 5u, 51u, 51u, true }, { 1u, 52u, 0u, false },
    };
    for (size_t f = 0; f < sizeof(frames) / sizeof(frames[0]); ++f) {
        nalRecord[GARNET_AVD_H264_ENC_NAL_TYPE_OFF / 4u] = frames[f].nal;
        rateRecord[GARNET_AVD_H264_ENC_RATE_QP_OFF / 4u] = frames[f].qp;
        assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
        assert(m.lastForceKeyframe == frames[f].key && m.lastEncodeQp == frames[f].wantQp &&
               m.lastEncodeProfileIdc == 77u);
        q.token = tok[0];
        assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);
    }

    uint8_t hevcEncParams[0x3c8];
    uint8_t hevcFeedback[0x80];
    memset(hevcEncParams, 0, sizeof(hevcEncParams));
    memset(hevcFeedback, 0, sizeof(hevcFeedback));
    encPoolIdx = 3u;
    void *hevcFbPtr = hevcFeedback;
    memcpy(hevcEncParams + GARNET_AVD_HEVC_ENC_IN_SURFACE_OFF, &fakeEncInSurf, sizeof(fakeEncInSurf));
    memcpy(hevcEncParams + GARNET_AVD_HEVC_ENC_POOL_TYPE_OFF, &encPoolType, 4u);
    memcpy(hevcEncParams + GARNET_AVD_HEVC_ENC_POOL_INDEX_OFF, &encPoolIdx, 4u);
    memcpy(hevcEncParams + GARNET_AVD_HEVC_ENC_FEEDBACK_PTR_OFF, &hevcFbPtr, sizeof(hevcFbPtr));
    struct garnet_avd_command hevcEncCmd = {
        .domain = GARNET_AVD_DOMAIN_ENCODE,
        .functionBit = GARNET_AVD_ENC_HEVC,
        .mediaContext = handles[4],
        .codecParams = hevcEncParams,
    };
    oneCmd[0] = &hevcEncCmd;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
    assert(m.lastRoute == GARNET_AVD_ROUTE_HEVC_ENCODE &&
           m.lastInputSurfaceRef == fakeEncInSurf &&
           m.lastPoolType == GARNET_AVD_BUFPOOL_PRIMARY && m.lastPoolIndex == 3u &&
           m.lastEncodeOutData == poolPtrs[3] && m.lastEncodeOutCapacity == 16384u &&
           m.lastEncodeFeedbackBitsDst == (uint32_t *)(hevcFeedback + GARNET_AVD_HEVC_ENC_FEEDBACK_BITS_OFF));
    q.token = tok[0];
    assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);

    /* Bad feedbackOut pointer on encode fails safely with GARNET_AVD_ERR_BAD_PARAM. */
    memcpy(hevcEncParams + GARNET_AVD_HEVC_ENC_FEEDBACK_PTR_OFF, &badPtr, sizeof(badPtr));
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_BAD_PARAM);

    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    assert(m.openCalls == 1 && m.closeCalls == 1);
    garnet_va_gva_set_backend(NULL);
}

struct safe_write_hook_state {
    const void *blockedDst;
    int calls;
};

static bool test_safe_write_hook(void *userCtx, void *dst, const void *src, size_t len) {
    struct safe_write_hook_state *st = (struct safe_write_hook_state *)userCtx;
    st->calls++;
    if (dst == st->blockedDst) return false;
    memcpy(dst, src, len);
    return true;
}

static void test_safe_write_bad_pointers(void) {
    uint32_t out = 0u;
    const uint32_t val = 0x12345678u;

    assert(garnet_avd_safe_write(&out, &val, sizeof(val)));
    assert(out == val);
    assert(garnet_avd_safe_write(&out, &val, 0u));

    /* Reject null, low-page, address-wrap, and oversized writes cleanly. */
    assert(!garnet_avd_safe_write(NULL, &val, sizeof(val)));
    assert(!garnet_avd_safe_write(&out, NULL, sizeof(val)));
    assert(!garnet_avd_safe_write((void *)(uintptr_t)0x100u, &val, sizeof(val)));
    assert(!garnet_avd_safe_write((void *)(uintptr_t)(UINTPTR_MAX - 1u), &val, sizeof(val)));
    assert(!garnet_avd_safe_write(&out, &val, (size_t)GARNET_AVD_SAFE_READ_MAX_BYTES + 1u));

    /* Simulated dropped encode completion buffer: hook rejects write without corrupting memory. */
    uint32_t staleTarget = 0xDEADBEEFu;
    uint32_t liveTarget = 0u;
    struct safe_write_hook_state hookState = { .blockedDst = &staleTarget, .calls = 0 };
    garnet_va_gva_set_safe_write_hook(test_safe_write_hook, &hookState);
    assert(!garnet_avd_safe_write(&staleTarget, &val, sizeof(val)));
    assert(staleTarget == 0xDEADBEEFu);
    assert(garnet_avd_safe_write(&liveTarget, &val, sizeof(val)));
    assert(liveTarget == val);
    assert(hookState.calls == 2);
    garnet_va_gva_set_safe_write_hook(NULL, NULL);
}

struct rollback_mock_state {
    int openCalls;
    int closeCalls;
    int submitCalls;
    int failOnSubmitCall;
    int releaseFenceCalls;
    uint64_t releasedFences[16];
    uint64_t nextFence;
};

static bool rb_probe(void *u, uint32_t svc, struct garnet_gva_probe_state *st, uint32_t *rid, bool *enc) {
    (void)u; (void)svc;
    *st = make_valid_probe();
    *rid = GARNET_AVD_RENDERER_ID_AMD;
    *enc = true;
    return true;
}
static int32_t rb_open(void *u, uint32_t svc, void **outDev) {
    (void)svc;
    struct rollback_mock_state *m = (struct rollback_mock_state *)u;
    m->openCalls++;
    *outDev = m;
    return GARNET_AVD_OK;
}
static void rb_close(void *u, void *dev) {
    (void)dev;
    struct rollback_mock_state *m = (struct rollback_mock_state *)u;
    m->closeCalls++;
}
static int32_t rb_create_ctx(void *u, void *dev, const struct garnet_va_gva_context_desc *d, void **outCtx) {
    (void)u; (void)dev; (void)d;
    *outCtx = (void *)(uintptr_t)0x5555u;
    return GARNET_AVD_OK;
}
static void rb_destroy_ctx(void *u, void *dev, void *ctx) { (void)u; (void)dev; (void)ctx; }
static int32_t rb_submit(void *u, void *dev, const struct garnet_va_gva_submit_desc *d, uint64_t *outFence) {
    (void)dev; (void)d;
    struct rollback_mock_state *m = (struct rollback_mock_state *)u;
    m->submitCalls++;
    if (m->failOnSubmitCall > 0 && m->submitCalls == m->failOnSubmitCall) {
        return GARNET_AVD_ERR_CONTEXT_FAIL;
    }
    *outFence = ++m->nextFence;
    return GARNET_AVD_OK;
}
static int32_t rb_query(void *u, void *dev, uint64_t f, bool w, uint32_t *st) {
    (void)u; (void)dev; (void)f; (void)w;
    *st = GARNET_AVD_CMD_STATUS_COMPLETE;
    return GARNET_AVD_OK;
}
static void rb_release_fence(void *u, void *dev, uint64_t f) {
    (void)dev;
    struct rollback_mock_state *m = (struct rollback_mock_state *)u;
    if (m->releaseFenceCalls < 16) {
        m->releasedFences[m->releaseFenceCalls] = f;
    }
    m->releaseFenceCalls++;
}

static void test_batch_rollback_release_fence_and_encode_formats(void) {
    struct rollback_mock_state m;
    memset(&m, 0, sizeof(m));
    m.failOnSubmitCall = 2;

    struct garnet_va_gva_backend b = {
        .userCtx = &m,
        .probe = rb_probe,
        .open_device = rb_open,
        .close_device = rb_close,
        .create_context = rb_create_ctx,
        .destroy_context = rb_destroy_ctx,
        .submit_command = rb_submit,
        .query_fence = rb_query,
        .release_fence = rb_release_fence,
    };
    garnet_va_gva_set_backend(&b);

    struct garnet_avd_accelerator *accel = NULL;
    const uint32_t svcs[1] = { 1u };
    struct garnet_avd_create_input cin;
    memset(&cin, 0, sizeof(cin));
    cin.selectedIndex = 0;
    cin.services = svcs;
    cin.serviceMask = 1u;
    struct garnet_avd_driver_capability cap;
    memset(&cap, 0, sizeof(cap));
    assert(AVD_CreateAVDAccelerator(&accel, &cin, &cap) == GARNET_AVD_OK);

    struct garnet_avd_data_path *dp = NULL;
    struct garnet_avd_data_path_create_input dpIn = { .flags = 0u, .accelerator = accel };
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);

    struct garnet_avd_context_config ppCfg = {
        .domain = GARNET_AVD_DOMAIN_POSTPROC,
        .functionBit = GARNET_AVD_PP_OUTPUT,
        .width = 640u,
        .height = 360u,
        .srcFourCC = GARNET_AVD_FOURCC_NV12,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    const struct garnet_avd_context_config *cfgs[1] = { &ppCfg };
    void *handles[1] = { NULL };
    struct garnet_avd_context_config_array arr = { .count = 1u, .items = cfgs, .outHandles = handles };
    struct garnet_avd_create_contexts_io cio = { .configs = &arr, .outCapsTable = NULL };
    assert(accel->createMediaContexts(dp, &cio) == GARNET_AVD_OK);
    assert(cio.outCapsTable != NULL);

    /* Verify AppleGVA encode caps advertise 420f and 10-bit x420/xf20 alongside 420v. */
    bool foundH264Enc = false, foundHevcEnc = false;
    for (uint32_t i = 0u; i < cio.outCapsTable->functionCount; ++i) {
        const struct garnet_avd_media_function_cap *fc = cio.outCapsTable->functions[i];
        if (fc->domain == GARNET_AVD_DOMAIN_ENCODE && fc->functionBit == GARNET_AVD_ENC_H264) {
            foundH264Enc = true;
            assert(fc->inputFormatCount == 2u);
            assert(fc->inputs[0].fourcc == GARNET_AVD_FOURCC_NV12);
            assert(fc->inputs[1].fourcc == GARNET_AVD_FOURCC_420F);
        } else if (fc->domain == GARNET_AVD_DOMAIN_ENCODE && fc->functionBit == GARNET_AVD_ENC_HEVC) {
            foundHevcEnc = true;
            assert(fc->inputFormatCount == 4u);
            assert(fc->inputs[0].fourcc == GARNET_AVD_FOURCC_NV12);
            assert(fc->inputs[1].fourcc == GARNET_AVD_FOURCC_420F);
            assert(fc->inputs[2].fourcc == GARNET_AVD_FOURCC_X420);
            assert(fc->inputs[3].fourcc == GARNET_AVD_FOURCC_XF20);
        }
    }
    assert(foundH264Enc && foundHevcEnc);

    /* Mid-batch failure on command 1 must roll back command 0's token, release its backend fence, and unpin device. */
    struct garnet_avd_command cmd0 = { .domain = GARNET_AVD_DOMAIN_POSTPROC, .functionBit = GARNET_AVD_PP_OUTPUT, .mediaContext = handles[0] };
    struct garnet_avd_command cmd1 = { .domain = GARNET_AVD_DOMAIN_POSTPROC, .functionBit = GARNET_AVD_PP_OUTPUT, .mediaContext = handles[0] };
    const struct garnet_avd_command *items[2] = { &cmd0, &cmd1 };
    void *toks[2] = { (void *)0x1, (void *)0x2 };
    struct garnet_avd_command_list cl = { .count = 2u, .items = items };
    struct garnet_avd_command_token_list tl = { .count = 2u, .tokens = toks };
    assert(accel->scheduleCommands(dp, &cl, &tl) == GARNET_AVD_ERR_CONTEXT_FAIL);
    assert(toks[0] == NULL && toks[1] == NULL);
    assert(m.releaseFenceCalls == 1 && m.releasedFences[0] == 1ull);

    /* Unqueried active tokens must invoke release_fence during avd_destroy_data_path. */
    m.failOnSubmitCall = 0;
    assert(accel->scheduleCommands(dp, &cl, &tl) == GARNET_AVD_OK);
    assert(toks[0] != NULL && toks[1] != NULL);
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(m.releaseFenceCalls == 3);
    assert(m.releasedFences[1] == 2ull && m.releasedFences[2] == 3ull);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    assert(m.openCalls == 1 && m.closeCalls == 1);
    garnet_va_gva_set_backend(NULL);
}

static void test_avc_parsed_parameters(void) {
    const uint32_t sequence[0x850 / 4] = {
        [4 / 4] = 100, [0x24 / 4] = 41, [0x28 / 4] = 2, [0x2c / 4] = 1,
        [0x820 / 4] = 3, [0x828 / 4] = 119, [0x82c / 4] = 67,
        [0x830 / 4] = 1, [0x83c / 4] = 1, [0x84c / 4] = 4,
    };
    const uint32_t picture[0x484 / 4] = { [4 / 4] = 7, [8 / 4] = 2, [0xc / 4] = 1 };
    const void *command[GARNET_AVD_H264_DEC_PPS_OFF / sizeof(void *) + 1] = {
        [GARNET_AVD_H264_DEC_PIC_PARAMS_OFF / sizeof(void *)] = sequence,
        [GARNET_AVD_H264_DEC_PPS_OFF / sizeof(void *)] = picture,
    };
    struct garnet_avd_headers headers;
    assert(garnet_avd_avc_headers(command, 1920, 1080, &headers));
    struct garnet_vt_h264_parameters decoded;
    assert(garnet_vt_h264_parameters_init(&decoded, headers.bytes + 4, headers.length[0] - 4,
        headers.bytes + headers.length[0] + 4, headers.length[1] - 4) == VK_SUCCESS);
    assert(decoded.sps.profile_idc == STD_VIDEO_H264_PROFILE_IDC_HIGH && decoded.sps.max_num_ref_frames == 3);
    assert(decoded.sps.pic_width_in_mbs_minus1 == 119 && decoded.sps.frame_crop_bottom_offset == 4);
    assert(decoded.pps.pic_parameter_set_id == 7 && decoded.pps.seq_parameter_set_id == 2);
    assert(decoded.pps.flags.entropy_coding_mode_flag);

    /* Scaling lists: one in full with a jump of more than 127, one that ends early, one default, the rest inherited. */
    uint32_t scalingSequence[0x850 / 4], scalingPicture[0x484 / 4];
    memcpy(scalingSequence, sequence, sizeof(sequence));
    memcpy(scalingPicture, picture, sizeof(picture));
    uint32_t *const spsLists = scalingSequence + 0x64 / 4, *const ppsLists = scalingPicture + 0xe0 / 4;
    scalingSequence[0x40 / 4] = 1;
    scalingSequence[0x44 / 4] = 1;
    for (unsigned i = 0; i < 16; ++i) spsLists[i] = i & 1 ? 255 : 1 + i;
    scalingSequence[0x44 / 4 + 1] = 1;
    spsLists[16] = 9;
    spsLists[17] = 40;
    scalingSequence[0x44 / 4 + 7] = 1;
    for (unsigned i = 0; i < 64; ++i) spsLists[96 + 64 + i] = 10 + i;
    scalingPicture[0xb8 / 4] = 1;
    scalingPicture[0xbc / 4] = 1;
    scalingPicture[0xc0 / 4 + 3] = 1;
    scalingPicture[0x460 / 4 + 3] = 1;
    scalingPicture[0xc0 / 4 + 6] = 1;
    for (unsigned i = 0; i < 64; ++i) ppsLists[96 + i] = 200 - i;
    scalingPicture[0x480 / 4] = (uint32_t)-2;
    command[GARNET_AVD_H264_DEC_PIC_PARAMS_OFF / sizeof(void *)] = scalingSequence;
    command[GARNET_AVD_H264_DEC_PPS_OFF / sizeof(void *)] = scalingPicture;
    assert(garnet_avd_avc_headers(command, 1920, 1080, &headers));
    assert(garnet_vt_h264_parameters_init(&decoded, headers.bytes + 4, headers.length[0] - 4,
        headers.bytes + headers.length[0] + 4, headers.length[1] - 4) == VK_SUCCESS);
    const StdVideoH264ScalingLists *lists = decoded.sps.pScalingLists;
    assert(lists && lists->scaling_list_present_mask == 0x83 && !lists->use_default_scaling_matrix_mask);
    for (unsigned i = 0; i < 16; ++i) {
        assert(lists->ScalingList4x4[0][i] == (i & 1 ? 255 : 1 + i));
        assert(lists->ScalingList4x4[1][i] == (i ? 40 : 9));
    }
    for (unsigned i = 0; i < 64; ++i) assert(lists->ScalingList8x8[1][i] == 10 + i);
    lists = decoded.pps.pScalingLists;
    assert(lists && lists->scaling_list_present_mask == 0x48 && lists->use_default_scaling_matrix_mask == 0x8);
    for (unsigned i = 0; i < 64; ++i) assert(lists->ScalingList8x8[0][i] == 200 - i);
    assert(decoded.pps.second_chroma_qp_index_offset == -2);
    /* The 8x8 lists are only there with the 8x8 transform. */
    scalingPicture[0xb8 / 4] = 0;
    assert(garnet_avd_avc_headers(command, 1920, 1080, &headers));
    assert(garnet_vt_h264_parameters_init(&decoded, headers.bytes + 4, headers.length[0] - 4,
        headers.bytes + headers.length[0] + 4, headers.length[1] - 4) == VK_SUCCESS);
    assert(decoded.pps.pScalingLists->scaling_list_present_mask == 0x8 && decoded.pps.second_chroma_qp_index_offset == -2);
    spsLists[3] = 256;
    assert(!garnet_avd_avc_headers(command, 1920, 1080, &headers));
}

static void test_hevc_parsed_parameters(void) {
    uint32_t sequence[(0x8e82 + 3) / 4] = {
        [0] = 3, [8 / 4] = 1, [0x14 / 4] = 2, [0x40 / 4] = 153,
        [0xe04 / 4] = 1, [0xe08 / 4] = 1, [0xe10 / 4] = 3840, [0xe14 / 4] = 2160,
        [0xe2c / 4] = 2, [0xe30 / 4] = 2, [0xe3c / 4] = 4,
        [0x2a4c / 4] = 1, /* One set with reference pictures at POC -2 and +4. */
        [0x2b2c / 4] = 1, [0x2b30 / 4] = 1, [0x2b34 / 4] = 2,
        [0x2b38 / 4] = 1, [0x2b58 / 4] = (uint32_t)-2, [0x2b98 / 4] = 4,
    };
    const uint32_t picture[(0x19e5 + 3) / 4] = { [0] = 6, [1] = 1 };
    const void *command[GARNET_AVD_HEVC_DEC_PPS_OFF / sizeof(void *) + 1] = {
        [GARNET_AVD_HEVC_DEC_PIC_PARAMS_OFF / sizeof(void *)] = sequence,
        [GARNET_AVD_HEVC_DEC_PPS_OFF / sizeof(void *)] = picture,
    };
    struct garnet_avd_headers headers;
    assert(garnet_avd_hevc_headers(command, 3840, 2160, 10, &headers));
    const uint8_t *nals[3];
    size_t sizes[3], offset = 0;
    for (unsigned i = 0; i < 3; ++i) {
        nals[i] = headers.bytes + offset + 4;
        sizes[i] = headers.length[i] - 4;
        offset += headers.length[i];
    }
    struct garnet_vt_h265_parameters decoded;
    assert(garnet_vt_h265_parameters_init(&decoded, nals, sizes) == VK_SUCCESS);
    assert(decoded.sps.pic_width_in_luma_samples == 3840 && decoded.sps.bit_depth_luma_minus8 == 2);
    assert(decoded.sps.sps_video_parameter_set_id == 3 && decoded.pps.pps_pic_parameter_set_id == 6);
    assert(decoded.shortTermCount == 1 && decoded.shortTerm[0].used_by_curr_pic_s0_flag == 1);
    assert(decoded.shortTerm[0].delta_poc_s0_minus1[0] == 1 && decoded.shortTerm[0].delta_poc_s1_minus1[0] == 3);
    assert(!decoded.sps.flags.long_term_ref_pics_present_flag && decoded.sps.num_long_term_ref_pics_sps == 0);

    /* Valid SPS long-term reference pictures (bits = log2_max_poc_lsb_minus4 + 4 = 8). */
    uint8_t *seqBytes = (uint8_t *)sequence;
    sequence[0xe34 / 4] = 4u; /* 8-bit POC LSB (range 0..255) */
    seqBytes[0x8dd8] = 1u;    /* long_term_ref_pics_present_flag */
    sequence[0x8ddc / 4] = 3u;
    sequence[0x8de0 / 4 + 0] = 0u;
    sequence[0x8de0 / 4 + 1] = 17u;
    sequence[0x8de0 / 4 + 2] = 255u;
    seqBytes[0x8e60 + 0] = 1u;
    seqBytes[0x8e60 + 1] = 0u;
    seqBytes[0x8e60 + 2] = 1u;
    seqBytes[0x8e80] = 1u;    /* sps_temporal_mvp_enabled_flag */
    seqBytes[0x8e81] = 1u;    /* strong_intra_smoothing_enabled_flag */
    assert(garnet_avd_hevc_headers(command, 3840, 2160, 10, &headers));
    offset = 0;
    for (unsigned i = 0; i < 3; ++i) {
        nals[i] = headers.bytes + offset + 4;
        sizes[i] = headers.length[i] - 4;
        offset += headers.length[i];
    }
    assert(garnet_vt_h265_parameters_init(&decoded, nals, sizes) == VK_SUCCESS);
    assert(decoded.sps.flags.long_term_ref_pics_present_flag == 1);
    assert(decoded.sps.num_long_term_ref_pics_sps == 3);
    assert(decoded.sps.pLongTermRefPicsSps != NULL);
    assert(decoded.sps.pLongTermRefPicsSps->lt_ref_pic_poc_lsb_sps[0] == 0u &&
           decoded.sps.pLongTermRefPicsSps->lt_ref_pic_poc_lsb_sps[1] == 17u &&
           decoded.sps.pLongTermRefPicsSps->lt_ref_pic_poc_lsb_sps[2] == 255u);
    assert(decoded.sps.pLongTermRefPicsSps->used_by_curr_pic_lt_sps_flag == (1u | (1u << 2)));
    assert(decoded.sps.flags.sps_temporal_mvp_enabled_flag == 1 &&
           decoded.sps.flags.strong_intra_smoothing_enabled_flag == 1);

    /* Present flag with 0 SPS LTR entries (inline slice LTRs only) is legal. */
    sequence[0x8ddc / 4] = 0u;
    assert(garnet_avd_hevc_headers(command, 3840, 2160, 10, &headers));
    offset = 0;
    for (unsigned i = 0; i < 3; ++i) {
        nals[i] = headers.bytes + offset + 4;
        sizes[i] = headers.length[i] - 4;
        offset += headers.length[i];
    }
    assert(garnet_vt_h265_parameters_init(&decoded, nals, sizes) == VK_SUCCESS);
    assert(decoded.sps.flags.long_term_ref_pics_present_flag == 1 &&
           decoded.sps.num_long_term_ref_pics_sps == 0);

    /* Max 32 LTR entries with 16-bit POC LSB (log2_max_poc_lsb_minus4 == 12). */
    sequence[0xe34 / 4] = 12u;
    sequence[0x8ddc / 4] = 32u;
    for (unsigned i = 0; i < 32u; ++i) {
        sequence[0x8de0 / 4 + i] = (i == 31u) ? 65535u : (i * 100u);
        seqBytes[0x8e60 + i] = (uint8_t)(i & 1u);
    }
    assert(garnet_avd_hevc_headers(command, 3840, 2160, 10, &headers));
    offset = 0;
    for (unsigned i = 0; i < 3; ++i) {
        nals[i] = headers.bytes + offset + 4;
        sizes[i] = headers.length[i] - 4;
        offset += headers.length[i];
    }
    assert(garnet_vt_h265_parameters_init(&decoded, nals, sizes) == VK_SUCCESS);
    assert(decoded.sps.num_long_term_ref_pics_sps == 32 &&
           decoded.sps.pLongTermRefPicsSps->lt_ref_pic_poc_lsb_sps[31] == 65535u &&
           decoded.sps.pLongTermRefPicsSps->used_by_curr_pic_lt_sps_flag == 0xAAAAAAAAu);

    /* Fail closed: count > 32. */
    sequence[0x8ddc / 4] = 33u;
    assert(!garnet_avd_hevc_headers(command, 3840, 2160, 10, &headers));

    /* Fail closed: POC LSB >= (1u << bits). */
    sequence[0xe34 / 4] = 4u; /* bits = 8, limit = 256 */
    sequence[0x8ddc / 4] = 2u;
    sequence[0x8de0 / 4 + 0] = 42u;
    sequence[0x8de0 / 4 + 1] = 256u;
    seqBytes[0x8e60 + 0] = 0u;
    seqBytes[0x8e60 + 1] = 1u;
    assert(!garnet_avd_hevc_headers(command, 3840, 2160, 10, &headers));

    /* Fail closed: log2_max_pic_order_cnt_lsb_minus4 > 12 and non-boolean LTR flags. */
    sequence[0x8de0 / 4 + 1] = 255u;
    sequence[0xe34 / 4] = 13u;
    assert(!garnet_avd_hevc_headers(command, 3840, 2160, 10, &headers));
    sequence[0xe34 / 4] = 4u;
    seqBytes[0x8e60 + 1] = 2u;
    assert(!garnet_avd_hevc_headers(command, 3840, 2160, 10, &headers));
    seqBytes[0x8e60 + 1] = 1u;
    seqBytes[0x8dd8] = 2u;
    assert(!garnet_avd_hevc_headers(command, 3840, 2160, 10, &headers));

    /* Fail closed: inconsistent ST-RPS count. */
    seqBytes[0x8dd8] = 0u;
    sequence[0x2b34 / 4] = 3;
    assert(!garnet_avd_hevc_headers(command, 3840, 2160, 10, &headers));

    /* HEIC Main Still Picture (profile_idc = 3) with default scaling lists (0x1154=1, 0x1155=0). */
    uint32_t stillSeq[(0x8e82 + 3) / 4] = {
        [0] = 0, [8 / 4] = 1, [0x14 / 4] = 3, [0x40 / 4] = 63,
        [0xe04 / 4] = 0, [0xe08 / 4] = 1, [0xe10 / 4] = 368, [0xe14 / 4] = 368,
        [0xe2c / 4] = 0, [0xe30 / 4] = 0, [0xe34 / 4] = 7,
    };
    uint8_t *stillSeqBytes = (uint8_t *)stillSeq;
    stillSeqBytes[0xe18] = 1u; /* conformance_window_flag -> 356x356 */
    stillSeq[0xe20 / 4] = 6u;
    stillSeq[0xe28 / 4] = 6u;
    stillSeqBytes[0x1154] = 1u; /* scaling_list_enabled_flag */
    stillSeqBytes[0x1155] = 0u; /* sps_scaling_list_data_present_flag (default Table 7-6 lists) */
    stillSeqBytes[0x2a35] = 1u; /* sample_adaptive_offset_enabled_flag */
    uint32_t stillPic[(0x19e5 + 3) / 4] = { [0] = 0, [1] = 0 };
    uint8_t *stillPicBytes = (uint8_t *)stillPic;
    const void *stillCmd[GARNET_AVD_HEVC_DEC_PPS_OFF / sizeof(void *) + 1] = {
        [GARNET_AVD_HEVC_DEC_PIC_PARAMS_OFF / sizeof(void *)] = stillSeq,
        [GARNET_AVD_HEVC_DEC_PPS_OFF / sizeof(void *)] = stillPic,
    };
    assert(garnet_avd_hevc_headers(stillCmd, 368, 368, 8, &headers));
    offset = 0;
    for (unsigned i = 0; i < 3; ++i) {
        nals[i] = headers.bytes + offset + 4;
        sizes[i] = headers.length[i] - 4;
        offset += headers.length[i];
    }
    assert(garnet_vt_h265_parameters_init(&decoded, nals, sizes) == VK_SUCCESS);
    assert(decoded.spsProfiles[0].general_profile_idc == STD_VIDEO_H265_PROFILE_IDC_MAIN_STILL_PICTURE);
    assert(decoded.sps.flags.scaling_list_enabled_flag == 1 &&
           decoded.sps.flags.sps_scaling_list_data_present_flag == 0 &&
           decoded.sps.pScalingLists == NULL);
    assert(decoded.sps.pic_width_in_luma_samples == 368 && decoded.sps.pic_height_in_luma_samples == 368);

    /* PCM blocks: flag at 0x2a36, sizes behind it. */
    stillSeqBytes[0x2a36] = 1u;
    stillSeq[0x2a38 / 4] = 7u;
    stillSeq[0x2a3c / 4] = 6u;
    stillSeq[0x2a44 / 4] = 1u;
    stillSeqBytes[0x2a48] = 1u;
    assert(garnet_avd_hevc_headers(stillCmd, 368, 368, 8, &headers));
    nals[1] = headers.bytes + headers.length[0] + 4;
    sizes[1] = headers.length[1] - 4;
    nals[2] = headers.bytes + headers.length[0] + headers.length[1] + 4;
    sizes[2] = headers.length[2] - 4;
    assert(garnet_vt_h265_parameters_init(&decoded, nals, sizes) == VK_SUCCESS);
    assert(decoded.sps.flags.pcm_enabled_flag && decoded.sps.pcm_sample_bit_depth_luma_minus1 == 7u &&
           decoded.sps.pcm_sample_bit_depth_chroma_minus1 == 6u &&
           decoded.sps.log2_min_pcm_luma_coding_block_size_minus3 == 0u &&
           decoded.sps.log2_diff_max_min_pcm_luma_coding_block_size == 1u &&
           decoded.sps.flags.pcm_loop_filter_disabled_flag);
    stillSeq[0x2a38 / 4] = 8u; /* deeper than the picture */
    assert(!garnet_avd_hevc_headers(stillCmd, 368, 368, 8, &headers));
    stillSeqBytes[0x2a36] = 0u;

    /* PPS scaling_list_data (copy/default mode, matching macOS 26 Big Sur / Catalina HEIC thumbnails). */
    stillPicBytes[0x00fc] = 1u; /* pps_scaling_list_data_present_flag */
    /* Zeroed pred_mode_flag (0) + pred_matrix_id_delta (0) requests default Table 7-6 lists;
     * also exercise non-zero pred_matrix_id_delta copy on sizeId=1 idx=1 and sizeId=3 idx=1. */
    stillPic[(0x0100 + 0x18 + (1u * 6u + 1u) * 4u) / 4] = 1u;
    stillPic[(0x0100 + 0x18 + (3u * 6u + 1u) * 4u) / 4] = 1u;
    assert(garnet_avd_hevc_headers(stillCmd, 368, 368, 8, &headers));
    offset = 0;
    for (unsigned i = 0; i < 3; ++i) {
        nals[i] = headers.bytes + offset + 4;
        sizes[i] = headers.length[i] - 4;
        offset += headers.length[i];
    }
    assert(garnet_vt_h265_parameters_init(&decoded, nals, sizes) == VK_SUCCESS);
    assert(decoded.pps.flags.pps_scaling_list_data_present_flag == 1 && decoded.pps.pScalingLists != NULL);
    assert(decoded.pps.pScalingLists->ScalingList4x4[0][0] == 16u &&
           decoded.pps.pScalingLists->ScalingList4x4[5][15] == 16u);
    assert(decoded.pps.pScalingLists->ScalingList8x8[0][63] == 115u &&
           decoded.pps.pScalingLists->ScalingList8x8[1][63] == 115u &&
           decoded.pps.pScalingLists->ScalingList8x8[3][63] == 91u);
    assert(decoded.pps.pScalingLists->ScalingListDCCoef16x16[0] == 16u &&
           decoded.pps.pScalingLists->ScalingListDCCoef32x32[0] == 16u &&
           decoded.pps.pScalingLists->ScalingListDCCoef32x32[1] == 16u &&
           decoded.pps.pScalingLists->ScalingList32x32[1][63] == 115u); /* copied from intra idx=0 */

    /* Explicit custom SPS scaling_list_data (raster -> diagonal scan + modular delta wrap-around)
     * active simultaneously alongside PPS scaling_list_data. */
    static const uint8_t scan4x4[16] = {
        0, 4, 1, 8, 5, 2, 12, 9, 6, 3, 13, 10, 7, 14, 11, 15,
    };
    static const uint8_t scan8x8[64] = {
        0, 8, 1, 16, 9, 2, 24, 17, 10, 3, 32, 25, 18, 11, 4, 40,
        33, 26, 19, 12, 5, 48, 41, 34, 27, 20, 13, 6, 56, 49, 42, 35,
        28, 21, 14, 7, 57, 50, 43, 36, 29, 22, 15, 58, 51, 44, 37, 30,
        23, 59, 52, 45, 38, 31, 60, 53, 46, 39, 61, 54, 47, 62, 55, 63,
    };
    stillSeqBytes[0x1155] = 1u; /* sps_scaling_list_data_present_flag */
    uint8_t *spsSl = stillSeqBytes + 0x1158;
    /* sizeId=0 idx=0 explicit 4x4 with wrap-around deltas (8 -> 250 -> 12 -> 136 -> 1 -> 255). */
    spsSl[0] = 1u;
    const uint8_t custom4[16] = { 250, 12, 136, 1, 255, 16, 17, 240, 2, 129, 64, 192, 33, 161, 9, 254 };
    for (unsigned i = 0; i < 16u; ++i) {
        uint32_t v = custom4[i];
        memcpy(spsSl + 0x00ac + (size_t)scan4x4[i] * 4u, &v, sizeof(v));
    }
    /* sizeId=2 idx=0 explicit 16x16 with dc_coef_minus8 = -7 (DC = 1); idx=1 with dc = 247 (DC = 255). */
    spsSl[2u * 6u + 0u] = 1u;
    spsSl[2u * 6u + 1u] = 1u;
    int32_t dcMin = -7, dcMax = 247;
    memcpy(spsSl + 0x0078 + 0u * 4u, &dcMin, sizeof(dcMin));
    memcpy(spsSl + 0x0078 + 1u * 4u, &dcMax, sizeof(dcMax));
    for (unsigned i = 0; i < 64u; ++i) {
        uint32_t v0 = (uint32_t)((i * 7u) % 255u) + 1u;
        uint32_t v1 = (uint32_t)(255u - ((i * 3u) % 254u));
        memcpy(spsSl + 0x00ac + 2u * 0x600u + 0u * 0x100u + (size_t)scan8x8[i] * 4u, &v0, sizeof(v0));
        memcpy(spsSl + 0x00ac + 2u * 0x600u + 1u * 0x100u + (size_t)scan8x8[i] * 4u, &v1, sizeof(v1));
    }
    /* sizeId=3 idx=0 explicit 32x32 (dc=40 -> DC=48), idx=1 copies idx=0 (pred_mode=0, delta=1). */
    spsSl[3u * 6u + 0u] = 1u;
    spsSl[3u * 6u + 1u] = 0u;
    int32_t dc32 = 40;
    uint32_t copyOne = 1u;
    memcpy(spsSl + 0x0078 + 24u + 0u * 4u, &dc32, sizeof(dc32));
    memcpy(spsSl + 0x0018 + (3u * 6u + 1u) * 4u, &copyOne, sizeof(copyOne));
    for (unsigned i = 0; i < 64u; ++i) {
        uint32_t v = (uint32_t)(10u + i * 3u);
        memcpy(spsSl + 0x00ac + 3u * 0x600u + 0u * 0x100u + (size_t)scan8x8[i] * 4u, &v, sizeof(v));
    }
    assert(garnet_avd_hevc_headers(stillCmd, 368, 368, 8, &headers));
    offset = 0;
    for (unsigned i = 0; i < 3; ++i) {
        nals[i] = headers.bytes + offset + 4;
        sizes[i] = headers.length[i] - 4;
        offset += headers.length[i];
    }
    assert(garnet_vt_h265_parameters_init(&decoded, nals, sizes) == VK_SUCCESS);
    assert(decoded.sps.flags.sps_scaling_list_data_present_flag == 1 && decoded.sps.pScalingLists != NULL);
    assert(decoded.pps.flags.pps_scaling_list_data_present_flag == 1 && decoded.pps.pScalingLists != NULL);
    assert(memcmp(decoded.sps.pScalingLists->ScalingList4x4[0], custom4, 16) == 0);
    assert(decoded.sps.pScalingLists->ScalingListDCCoef16x16[0] == 1u &&
           decoded.sps.pScalingLists->ScalingListDCCoef16x16[1] == 255u);
    for (unsigned i = 0; i < 64u; ++i) {
        assert(decoded.sps.pScalingLists->ScalingList16x16[0][i] == (uint8_t)(((i * 7u) % 255u) + 1u));
        assert(decoded.sps.pScalingLists->ScalingList16x16[1][i] == (uint8_t)(255u - ((i * 3u) % 254u)));
        assert(decoded.sps.pScalingLists->ScalingList32x32[0][i] == (uint8_t)(10u + i * 3u));
        assert(decoded.sps.pScalingLists->ScalingList32x32[1][i] == (uint8_t)(10u + i * 3u));
    }
    assert(decoded.sps.pScalingLists->ScalingListDCCoef32x32[0] == 48u &&
           decoded.sps.pScalingLists->ScalingListDCCoef32x32[1] == 48u);

    /* Fail closed on invalid scaling_list_data fields:
     * 1) pred_matrix_id_delta > idx (sizeId=3 idx=1 delta=2)
     * 2) dc_coef_minus8 out of [-7, 247]
     * 3) explicit matrix coefficient == 0 or > 255
     * 4) pred_mode_flag > 1
     * 5) pps_scaling_list_data_present_flag == 1 while scaling_list_enabled_flag == 0 */
    uint32_t badDelta = 2u;
    memcpy(spsSl + 0x0018 + (3u * 6u + 1u) * 4u, &badDelta, sizeof(badDelta));
    assert(!garnet_avd_hevc_headers(stillCmd, 368, 368, 8, &headers));
    memcpy(spsSl + 0x0018 + (3u * 6u + 1u) * 4u, &copyOne, sizeof(copyOne));

    int32_t badDc = -8;
    memcpy(spsSl + 0x0078, &badDc, sizeof(badDc));
    assert(!garnet_avd_hevc_headers(stillCmd, 368, 368, 8, &headers));
    badDc = 248;
    memcpy(spsSl + 0x0078, &badDc, sizeof(badDc));
    assert(!garnet_avd_hevc_headers(stillCmd, 368, 368, 8, &headers));
    memcpy(spsSl + 0x0078, &dcMin, sizeof(dcMin));

    uint32_t badCoef = 0u, origCoef = custom4[0];
    memcpy(spsSl + 0x00ac, &badCoef, sizeof(badCoef));
    assert(!garnet_avd_hevc_headers(stillCmd, 368, 368, 8, &headers));
    badCoef = 256u;
    memcpy(spsSl + 0x00ac, &badCoef, sizeof(badCoef));
    assert(!garnet_avd_hevc_headers(stillCmd, 368, 368, 8, &headers));
    memcpy(spsSl + 0x00ac, &origCoef, sizeof(origCoef));

    spsSl[0] = 2u;
    assert(!garnet_avd_hevc_headers(stillCmd, 368, 368, 8, &headers));
    spsSl[0] = 1u;

    stillSeqBytes[0x1154] = 0u; /* PPS scaling list present without SPS scaling_list_enabled_flag */
    assert(!garnet_avd_hevc_headers(stillCmd, 368, 368, 8, &headers));

    /* Unwritten 0x1155 byte is ignored when scaling_list_enabled_flag == 0 and PPS scaling list is absent. */
    stillPicBytes[0x00fc] = 0u;
    stillSeqBytes[0x1155] = 0x5au;
    assert(garnet_avd_hevc_headers(stillCmd, 368, 368, 8, &headers));

    /* Fail closed: non-boolean scaling_list flags and 10-bit Main/Still. */
    stillSeqBytes[0x1154] = 1u;
    stillSeqBytes[0x1155] = 2u;
    assert(!garnet_avd_hevc_headers(stillCmd, 368, 368, 8, &headers));
    stillSeqBytes[0x1154] = 2u;
    stillSeqBytes[0x1155] = 0u;
    assert(!garnet_avd_hevc_headers(stillCmd, 368, 368, 8, &headers));
    stillSeqBytes[0x1154] = 1u;
    stillPicBytes[0x00fc] = 2u;
    assert(!garnet_avd_hevc_headers(stillCmd, 368, 368, 8, &headers));
    stillPicBytes[0x00fc] = 0u;
    stillSeq[0xe2c / 4] = 2u;
    stillSeq[0xe30 / 4] = 2u;
    assert(!garnet_avd_hevc_headers(stillCmd, 368, 368, 10, &headers));
    stillSeq[0x14 / 4] = 1u;
    assert(!garnet_avd_hevc_headers(stillCmd, 368, 368, 10, &headers));
}

static void test_slice_normalization_black_fill_and_failure_callback(void) {
    /* 10-bit neutral black fill layout: luma 64<<6=0x1000, chroma 512<<6=0x8000. */
    uint8_t p010[32 * 16 + 32 * 8];
    memset(p010, 0xCC, sizeof(p010));
    struct garnet_avd_black_fill_geometry g10 = {
        .width = 16u,
        .height = 8u,
        .planeOffset = { 0ull, 32ull * 8ull },
        .planePitch = { 32u, 32u },
        .backingBytes = sizeof(p010),
        .is10Bit = true,
        .fullRange = false,
    };
    assert(garnet_avd_fill_neutral_black(p010, &g10));
    for (uint32_t i = 0u; i < 16u * 8u; ++i) {
        assert(p010[i * 2u] == 0x00u && p010[i * 2u + 1u] == 0x10u);
    }
    for (uint32_t i = 0u; i < 16u * 4u; ++i) {
        const size_t off = 32u * 8u + i * 2u;
        assert(p010[off] == 0x00u && p010[off + 1u] == 0x80u);
    }
    for (uint32_t i = 16u * 2u; i < 32u; ++i) assert(p010[i] == 0xCCu);

    uint8_t p010Full[32 * 8 + 32 * 4];
    memset(p010Full, 0xCC, sizeof(p010Full));
    g10.backingBytes = sizeof(p010Full);
    g10.fullRange = true;
    assert(garnet_avd_fill_neutral_black(p010Full, &g10));
    for (uint32_t i = 0u; i < 16u * 8u; ++i) {
        assert(p010Full[i * 2u] == 0x00u && p010Full[i * 2u + 1u] == 0x00u);
    }
    for (uint32_t i = 0u; i < 16u * 4u; ++i) {
        const size_t off = 32u * 8u + i * 2u;
        assert(p010Full[off] == 0x00u && p010Full[off + 1u] == 0x80u);
    }

    /* 8-bit limited/full NV12 and failing bounds/overlap checks. */
    uint8_t nv12[16 * 8 + 16 * 4];
    memset(nv12, 0xAA, sizeof(nv12));
    struct garnet_avd_black_fill_geometry g8 = {
        .width = 16u,
        .height = 8u,
        .planeOffset = { 0ull, 16ull * 8ull },
        .planePitch = { 16u, 16u },
        .backingBytes = sizeof(nv12),
        .is10Bit = false,
        .fullRange = false,
    };
    assert(garnet_avd_fill_neutral_black(nv12, &g8));
    for (uint32_t i = 0u; i < 16u * 8u; ++i) assert(nv12[i] == 0x10u);
    for (uint32_t i = 0u; i < 16u * 4u; ++i) assert(nv12[16u * 8u + i] == 0x80u);
    g8.fullRange = true;
    assert(garnet_avd_fill_neutral_black(nv12, &g8));
    for (uint32_t i = 0u; i < 16u * 8u; ++i) assert(nv12[i] == 0x00u);
    struct garnet_avd_black_fill_geometry bad = g8;
    bad.backingBytes = 16u;
    assert(!garnet_avd_fill_neutral_black(nv12, &bad));
    bad = g8;
    bad.planeOffset[1] = 8u;
    assert(!garnet_avd_fill_neutral_black(nv12, &bad));

    /* Odd-dimension neutral-black fill (NV12 5x3 & 5x1, P010 5x1) with chroma ceil(W/2)*2. */
    uint8_t oddNv12Fill[8 * 3 + 8 * 2];
    memset(oddNv12Fill, 0xAA, sizeof(oddNv12Fill));
    struct garnet_avd_black_fill_geometry gOdd8 = {
        .width = 5u,
        .height = 3u,
        .planeOffset = { 0ull, 8ull * 3ull },
        .planePitch = { 8u, 8u },
        .backingBytes = sizeof(oddNv12Fill),
        .is10Bit = false,
        .fullRange = false,
    };
    assert(garnet_avd_fill_neutral_black(oddNv12Fill, &gOdd8));
    for (uint32_t r = 0u; r < 3u; ++r) {
        for (uint32_t x = 0u; x < 5u; ++x) assert(oddNv12Fill[r * 8u + x] == 0x10u);
        assert(oddNv12Fill[r * 8u + 5u] == 0xAAu);
    }
    for (uint32_t r = 0u; r < 2u; ++r) {
        for (uint32_t x = 0u; x < 6u; ++x) assert(oddNv12Fill[24u + r * 8u + x] == 0x80u);
        assert(oddNv12Fill[24u + r * 8u + 6u] == 0xAAu);
    }
    gOdd8.planePitch[1] = 5u; /* < chromaRowBytes (6) must fail */
    assert(!garnet_avd_fill_neutral_black(oddNv12Fill, &gOdd8));
    gOdd8.planePitch[1] = 6u;
    gOdd8.height = 1u;
    assert(garnet_avd_fill_neutral_black(oddNv12Fill, &gOdd8));

    uint8_t oddP010Fill[16 * 1 + 16 * 1];
    memset(oddP010Fill, 0xCC, sizeof(oddP010Fill));
    struct garnet_avd_black_fill_geometry gOdd10 = {
        .width = 5u,
        .height = 1u,
        .planeOffset = { 0ull, 16ull },
        .planePitch = { 16u, 16u },
        .backingBytes = sizeof(oddP010Fill),
        .is10Bit = true,
        .fullRange = false,
    };
    assert(garnet_avd_fill_neutral_black(oddP010Fill, &gOdd10));
    for (uint32_t x = 0u; x < 5u; ++x) {
        assert(oddP010Fill[x * 2u] == 0x00u && oddP010Fill[x * 2u + 1u] == 0x10u);
    }
    assert(oddP010Fill[10u] == 0xCCu);
    for (uint32_t x = 0u; x < 6u; ++x) {
        assert(oddP010Fill[16u + x * 2u] == 0x00u && oddP010Fill[16u + x * 2u + 1u] == 0x80u);
    }
    assert(oddP010Fill[16u + 12u] == 0xCCu);

    /* Bridge parse normalization + decode failure callback. */
    struct mock_backend_state m;
    init_mock_state(&m);
    struct garnet_va_gva_backend b = make_mock_backend(&m);
    garnet_va_gva_set_backend(&b);

    uint32_t services[1] = { 0x3001u };
    struct garnet_avd_create_input in = { .selectedIndex = 0, .services = services, .serviceMask = 1u };
    struct garnet_avd_accelerator *accel = NULL;
    struct garnet_avd_driver_capability cap;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_OK);
    struct garnet_avd_data_path *dp = NULL;
    struct garnet_avd_data_path_create_input dpIn = { .accelerator = accel };
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);

    struct garnet_avd_context_config h264Cfg = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    struct garnet_avd_context_config hevcCfg = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .param0 = 3u,
        .width = 3840u,
        .height = 2160u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_X420,
    };
    const struct garnet_avd_context_config *cfgs[2] = { &h264Cfg, &hevcCfg };
    void *handles[2] = { NULL, NULL };
    struct garnet_avd_context_config_array arr = { .count = 2u, .items = cfgs, .outHandles = handles };
    struct garnet_avd_create_contexts_io cio = { .configs = &arr };
    assert(accel->createMediaContexts(dp, &cio) == GARNET_AVD_OK);

    void *poolPtrs[4] = { NULL, NULL, NULL, NULL };
    struct garnet_avd_buffer_pool_alloc pAlloc = {
        .poolType = GARNET_AVD_BUFPOOL_PRIMARY,
        .bufferSize = 8192u,
        .bufferCount = 4u,
        .outBufferPtrs = poolPtrs,
    };
    assert(accel->allocateBufferPool(dp, &pAlloc) == GARNET_AVD_OK);
    for (uint32_t i = 0u; i < 4u; ++i) memset(poolPtrs[i], (int)(0x10u + i), 8192u);

    /* H.264 non-monotonic slice offsets are reordered into a sequential owned AU. */
    struct test_h264_dec_fixture fix;
    memset(&fix, 0, sizeof(fix));
    fix.slices[0].sliceBytes = 256u;
    fix.slices[0].sliceOffset = 1024u;
    fix.slices[1].sliceBytes = 512u;
    fix.slices[1].sliceOffset = 256u;
    fix.slicePtrs[0] = &fix.slices[0];
    fix.slicePtrs[1] = &fix.slices[1];
    uint32_t poolType = GARNET_AVD_BUFPOOL_PRIMARY, poolIdx = 1u, sliceCount = 2u;
    const void *slicePtrs = fix.slicePtrs;
    memcpy(fix.params + GARNET_AVD_H264_DEC_POOL_TYPE_OFF, &poolType, 4u);
    memcpy(fix.params + GARNET_AVD_H264_DEC_POOL_INDEX_OFF, &poolIdx, 4u);
    memcpy(fix.params + GARNET_AVD_H264_DEC_SLICE_COUNT_OFF, &sliceCount, 4u);
    memcpy(fix.params + GARNET_AVD_H264_DEC_SLICE_PTRS_OFF, &slicePtrs, sizeof(slicePtrs));

    struct garnet_avd_command h264Cmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .mediaContext = handles[0],
        .codecParams = fix.params,
    };
    const struct garnet_avd_command *items[1] = { &h264Cmd };
    void *tok[1] = { NULL };
    struct garnet_avd_command_list cList = { .count = 1u, .items = items };
    struct garnet_avd_command_token_list tList = { .count = 1u, .tokens = tok };
    printf("non-monotonic path\n");
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
    assert(m.lastBitstreamOffset == 0u && m.lastBitstreamBytes == 768u &&
           m.lastSliceCount == 2u && m.lastSliceOffsets[0] == 0u && m.lastSliceOffsets[1] == 256u &&
           m.lastBitstreamData != (const uint8_t *)poolPtrs[1] + 1024u);
    uint8_t expected[768];
    memcpy(expected, (uint8_t *)poolPtrs[1] + 1024u, 256u);
    memcpy(expected + 256u, (uint8_t *)poolPtrs[1] + 256u, 512u);
    assert(memcmp(m.lastBitstreamBuf, expected, sizeof(expected)) == 0);
    struct garnet_avd_command_query q = { .token = tok[0], .waitMode = 1u };
    struct garnet_avd_command_query_list qList = { .count = 1u, .items = &q };
    assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);

    /* HEVC ring-wrapped slices (offset drops) normalize into one owned AU. */
    uint8_t hevcPic[0xe40];
    memset(hevcPic, 0, sizeof(hevcPic));
    uint32_t hw = 512u, hh = 512u, hbd = 2u;
    memcpy(hevcPic + GARNET_AVD_HEVC_PIC_WIDTH_OFF, &hw, 4u);
    memcpy(hevcPic + GARNET_AVD_HEVC_PIC_HEIGHT_OFF, &hh, 4u);
    memcpy(hevcPic + GARNET_AVD_HEVC_PIC_BITDEPTH_LUMA_OFF, &hbd, 4u);
    uint8_t slices[2u * GARNET_AVD_HEVC_SLICE_STRIDE];
    memset(slices, 0, sizeof(slices));
    uint32_t sp0 = 2u, sp1 = 0u, sb0 = 128u, sb1 = 64u;
    uint64_t so0 = 128ull, so1 = 256ull;
    memcpy(slices + GARNET_AVD_HEVC_SLICE_POOL_INDEX_OFF, &sp0, 4u);
    memcpy(slices + GARNET_AVD_HEVC_SLICE_BS_OFFSET_OFF, &so0, 8u);
    memcpy(slices + GARNET_AVD_HEVC_SLICE_BS_BYTES_OFF, &sb0, 4u);
    memcpy(slices + GARNET_AVD_HEVC_SLICE_STRIDE + GARNET_AVD_HEVC_SLICE_POOL_INDEX_OFF, &sp1, 4u);
    memcpy(slices + GARNET_AVD_HEVC_SLICE_STRIDE + GARNET_AVD_HEVC_SLICE_BS_OFFSET_OFF, &so1, 8u);
    memcpy(slices + GARNET_AVD_HEVC_SLICE_STRIDE + GARNET_AVD_HEVC_SLICE_BS_BYTES_OFF, &sb1, 4u);
    uint8_t hevcParams[0x70];
    memset(hevcParams, 0, sizeof(hevcParams));
    const void *picPtr = hevcPic, *slicesPtr = slices;
    uint32_t count = 2u, tileX = 0u, tileY = 0u;
    memcpy(hevcParams + GARNET_AVD_HEVC_DEC_PIC_PARAMS_OFF, &picPtr, sizeof(picPtr));
    memcpy(hevcParams + GARNET_AVD_HEVC_DEC_SLICE_COUNT_OFF, &count, 4u);
    memcpy(hevcParams + GARNET_AVD_HEVC_DEC_SLICES_PTR_OFF, &slicesPtr, sizeof(slicesPtr));
    memcpy(hevcParams + GARNET_AVD_HEVC_DEC_TILE_X_OFF, &tileX, 4u);
    memcpy(hevcParams + GARNET_AVD_HEVC_DEC_TILE_Y_OFF, &tileY, 4u);
    struct garnet_avd_command hevcCmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .mediaContext = handles[1],
        .codecParams = hevcParams,
    };
    items[0] = &hevcCmd;
    printf("hevc ring wrap path\n");
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
    assert(m.lastPoolIndex == 2u && m.lastBitstreamOffset == 0u && m.lastBitstreamBytes == 192u &&
           m.lastSliceCount == 2u && m.lastSliceOffsets[0] == 0u && m.lastSliceOffsets[1] == 128u);
    uint8_t hevcExpected[192];
    memcpy(hevcExpected, (uint8_t *)poolPtrs[2] + 128u, 128u);
    memcpy(hevcExpected + 128u, (uint8_t *)poolPtrs[0] + 256u, 64u);
    assert(memcmp(m.lastBitstreamBuf, hevcExpected, sizeof(hevcExpected)) == 0);
    q.token = tok[0];
    assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);

    /* Bad codecParams triggers notify_decode_failure without submitting. */
    struct garnet_avd_command ppCmd = {
        .domain = GARNET_AVD_DOMAIN_POSTPROC,
        .functionBit = GARNET_AVD_PP_OUTPUT,
        .mediaContext = handles[0],
        .codecParams = hevcParams,
    };
    struct garnet_avd_command badCmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .mediaContext = handles[0],
        .codecParams = (const void *)0x200u,
        .chainedOutputCmd = &ppCmd,
    };
    items[0] = &badCmd;
    const int before = m.submitCalls;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_BAD_PARAM);
    assert(m.submitCalls == before && m.notifyFailureCalls == 1 &&
           m.lastNotifyRoute == GARNET_AVD_ROUTE_H264_DECODE &&
           m.lastNotifyWidth == 1920u && m.lastNotifyHeight == 1080u &&
           m.lastNotifyDstFourCC == GARNET_AVD_FOURCC_NV12 &&
           m.lastNotifyChainedOutputCmd == &ppCmd && m.lastNotifyCodecParams == (const void *)0x200u);

    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    garnet_va_gva_set_backend(NULL);
}

int main(void) {
    test_avc_parsed_parameters();
    test_hevc_parsed_parameters();
    test_abi_layouts();
    test_route_policy();
    test_fail_closed_guards();
    test_lazy_device_open_and_refcount();
    test_concurrent_heic_pool_isolation();
    test_explicit_per_context_buffer_pools();
    test_safe_read_bad_pointers();
    test_safe_write_bad_pointers();
    test_batch_rollback_release_fence_and_encode_formats();
    test_macos26_abi_and_live_roundtrip();
    test_mock_session_lifecycle();
    test_slice_normalization_black_fill_and_failure_callback();
    test_iosurface_handoff_and_caps();
    test_pool_exhaustion_handles_and_lifecycle();
    puts("PASS test-va-gva");
    return 0;
}
