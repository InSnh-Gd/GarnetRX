#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../garnet-media-ext/garnet_gva_guard_pure.h"

/*
 * AppleGVA <-> vendor VADriver binary interface verified against macOS 26.7.2
 * (x86_64) AppleGVA.framework and AMDRadeonVADriver2.bundle.
 *
 * Every struct size and field offset below is asserted at compile time. Fields
 * whose sub-layouts were not fully observed in disassembly are kept opaque or
 * zero-reserved so the bridge fails closed instead of misinterpreting memory.
 */

#define GARNET_AVD_VERIFIED_OS_MINOR_MAX   7u
#define GARNET_AVD_API_VERSION             1ull
#define GARNET_AVD_DRIVER_NAME             "GarnetVADriver "

/* AppleGVA PluginConnect strictly whitelists legacy vendor renderer IDs. */
#define GARNET_AVD_RENDERER_ID_AMD         0x01020000u
#define GARNET_AVD_RENDERER_ID_AMD_ALT1    0x01020002u
#define GARNET_AVD_RENDERER_ID_AMD_ALT2    0x01020004u

#define GARNET_AVD_ACCELERATOR_BYTES       0x88u
#define GARNET_AVD_CREATE_INPUT_BYTES      0x28u
#define GARNET_AVD_DRIVER_CAP_BYTES        0x128u
#define GARNET_AVD_MEDIA_FUNC_CAP_BYTES    0x438u
#define GARNET_AVD_ENGINE_INFO_BYTES       0x98u

/* Observed AVD status codes shared by AppleGVA and AMDRadeonVADriver2. */
enum garnet_avd_status {
    GARNET_AVD_OK               = 0,
    GARNET_AVD_ERR_UNSUPPORTED  = 1,
    GARNET_AVD_ERR_BAD_FORMAT   = 3,
    GARNET_AVD_ERR_INVALID_ARG  = 5,
    GARNET_AVD_ERR_BAD_PARAM    = GARNET_AVD_ERR_INVALID_ARG,
    GARNET_AVD_ERR_ALLOC        = 7,
    GARNET_AVD_ERR_CONTEXT_FAIL = 10,
    GARNET_AVD_ERR_UNAVAILABLE  = 11,
};

/* Media domains (AVD_MediaFunctionCap.domain / AVD_ContextConfig.domain). */
enum garnet_avd_domain {
    GARNET_AVD_DOMAIN_DECODE       = 0x01u,
    GARNET_AVD_DOMAIN_GFX_POSTPROC = 0x02u,
    GARNET_AVD_DOMAIN_POSTPROC     = 0x10u,
    GARNET_AVD_DOMAIN_ENCODE       = 0x20u,
    GARNET_AVD_DOMAIN_CHAIN        = 0x80u,
    GARNET_AVD_DOMAIN_DRM          = 0x80u,
    GARNET_AVD_DOMAIN_AUX_200      = 0x200u,
    GARNET_AVD_DOMAIN_AUX_400      = 0x400u,
};

/* Codec / function bitmasks inside each domain. */
enum garnet_avd_decode_func {
    GARNET_AVD_DEC_MPEG2   = 0x00000002ull,
    GARNET_AVD_DEC_H264    = 0x00000008ull,
    GARNET_AVD_DEC_VC1     = 0x00000010ull,
    GARNET_AVD_DEC_MPEG2_B = 0x00000040ull,
    GARNET_AVD_DEC_JPEG    = 0x00000400ull,
    GARNET_AVD_DEC_HEVC    = 0x00000800ull,
    GARNET_AVD_DEC_VP9     = 0x01000000ull,
};

enum garnet_avd_encode_func {
    GARNET_AVD_ENC_H264 = 0x00000800ull,
    GARNET_AVD_ENC_HEVC = 0x00001000ull,
};

enum garnet_avd_postproc_func {
    GARNET_AVD_PP_OUTPUT      = 0x00000001ull,
    GARNET_AVD_GFX_PP_CONVERT = 0x00000010ull,
    GARNET_AVD_PP_CONVERT     = 0x00000020ull,
    GARNET_AVD_PP_COPY_EXT    = 0x80000000ull,
};

enum garnet_avd_chain_func {
    GARNET_AVD_CHAIN_CLEAR = 0x00000001ull,
};

#define GARNET_AVD_FOURCC_RAWB  0x72617762u /* 'rawb' */
#define GARNET_AVD_FOURCC_NV12  0x4e563132u /* 'NV12' */
#define GARNET_AVD_FOURCC_X420  0x78343230u /* 'x420' */
#define GARNET_AVD_FOURCC_420F  0x34323066u /* '420f' */
#define GARNET_AVD_FOURCC_XF20  0x78663230u /* 'xf20' */
#define GARNET_AVD_FOURCC_2VUY  0x32767579u /* '2vuy' */

#define GARNET_AVD_FORMAT_SLOTS 64u

/* Verified macOS 26.7.2 codecParams offsets (AMDRadeonVADriver2). */
#define GARNET_AVD_H264_DEC_PIC_PARAMS_OFF    0x260u
#define GARNET_AVD_H264_DEC_PPS_OFF           0x268u
#define GARNET_AVD_H264_PIC_WIDTH_MBS_OFF     0x828u
#define GARNET_AVD_H264_PIC_HEIGHT_MBS_OFF    0x82cu
#define GARNET_AVD_H264_PIC_FRAME_MBS_OFF     0x830u
#define GARNET_AVD_H264_DEC_POOL_TYPE_OFF     0x270u
#define GARNET_AVD_H264_DEC_POOL_INDEX_OFF    0x274u
#define GARNET_AVD_H264_DEC_SLICE_COUNT_OFF   0x278u
#define GARNET_AVD_H264_DEC_SLICE_PTRS_OFF    0x290u
#define GARNET_AVD_H264_SLICE_BYTES_OFF       0x000u
#define GARNET_AVD_H264_SLICE_OFFSET_OFF      0x004u
#define GARNET_AVD_H264_DEC_TILE_X_OFF        0x2a8u
#define GARNET_AVD_H264_DEC_TILE_Y_OFF        0x2acu
#define GARNET_AVD_PP_OUT_SURFACE_OFF         0x010u

#define GARNET_AVD_HEVC_DEC_OUT_SURFACE_OFF   0x010u
#define GARNET_AVD_HEVC_DEC_PIC_PARAMS_OFF    0x018u
#define GARNET_AVD_HEVC_PIC_PROFILE_OFF       0x014u
#define GARNET_AVD_HEVC_PIC_WIDTH_OFF         0xe10u
#define GARNET_AVD_HEVC_PIC_HEIGHT_OFF        0xe14u
#define GARNET_AVD_HEVC_PIC_BITDEPTH_LUMA_OFF 0xe2cu
#define GARNET_AVD_HEVC_PIC_BITDEPTH_CHR_OFF  0xe30u
#define GARNET_AVD_HEVC_DEC_PPS_OFF           0x020u
#define GARNET_AVD_HEVC_DEC_SLICE_COUNT_OFF   0x028u
#define GARNET_AVD_HEVC_DEC_SLICES_PTR_OFF    0x030u
#define GARNET_AVD_HEVC_SLICE_STRIDE          0x328u
#define GARNET_AVD_HEVC_SLICE_POOL_INDEX_OFF  0x008u
#define GARNET_AVD_HEVC_SLICE_BS_OFFSET_OFF   0x010u
#define GARNET_AVD_HEVC_SLICE_BS_BYTES_OFF    0x018u
#define GARNET_AVD_HEVC_DEC_TILE_X_OFF        0x058u
#define GARNET_AVD_HEVC_DEC_TILE_Y_OFF        0x05cu

#define GARNET_AVD_H264_ENC_POOL_TYPE_OFF     0x000u
#define GARNET_AVD_H264_ENC_POOL_INDEX_OFF    0x004u
/* The output buffer is a ring. +0x08 holds its size; the driver returns where the frame starts and ends. */
#define GARNET_AVD_H264_ENC_RING_START_OFF    0x00cu
#define GARNET_AVD_H264_ENC_RING_END_OFF      0x010u
#define GARNET_AVD_H264_ENC_IN_SURFACE_OFF    0x020u
#define GARNET_AVD_H264_ENC_SEQUENCE_PTR_OFF  0x2f0u
#define GARNET_AVD_H264_ENC_SEQ_PROFILE_OFF   0x004u
#define GARNET_AVD_H264_ENC_NAL_PTR_OFF       0x310u
#define GARNET_AVD_H264_ENC_NAL_TYPE_OFF      0x00cu
#define GARNET_AVD_H264_ENC_RATE_PTR_OFF      0x328u
#define GARNET_AVD_H264_ENC_RATE_QP_OFF       0x010u
#define GARNET_AVD_H264_NAL_IDR               5u
#define GARNET_AVD_H264_MAX_QP                51u
#define GARNET_AVD_H264_ENC_FEEDBACK_PTR_OFF  0x330u
#define GARNET_AVD_H264_ENC_FEEDBACK_BITS_OFF 0x06cu

#define GARNET_AVD_HEVC_ENC_IN_SURFACE_OFF    0x010u
#define GARNET_AVD_HEVC_ENC_POOL_TYPE_OFF     0x398u
#define GARNET_AVD_HEVC_ENC_POOL_INDEX_OFF    0x39cu
#define GARNET_AVD_HEVC_ENC_FEEDBACK_PTR_OFF  0x3b8u
#define GARNET_AVD_HEVC_ENC_FEEDBACK_BITS_OFF 0x068u

/* Tile/canvas alignment payload returned by GetFunctionParameter(0x0b). */
#define GARNET_AVD_TILE_ALIGN_WIDTH           32u
#define GARNET_AVD_TILE_ALIGN_HEIGHT          2u
#define GARNET_AVD_MAX_CANVAS_ROW_BYTES       4096u
#define GARNET_AVD_TILE_MIN_DIM               64u
#define GARNET_AVD_TILE_MAX_WIDTH             4096u
#define GARNET_AVD_H264_TILE_MAX_HEIGHT       2304u
#define GARNET_AVD_HEVC_TILE_MAX_HEIGHT       4320u

/* Calibrated VCN 5.0 codec limits (min/max dimensions, level, profiles). */
#define GARNET_AVD_DEC_MIN_WIDTH           64u
#define GARNET_AVD_DEC_MIN_HEIGHT          64u
#define GARNET_AVD_H264_DEC_MAX_WIDTH      4096u
#define GARNET_AVD_H264_DEC_MAX_HEIGHT     4096u
#define GARNET_AVD_HEVC_DEC_MAX_WIDTH      8192u
#define GARNET_AVD_HEVC_DEC_MAX_HEIGHT     4352u
#define GARNET_AVD_H264_ENC_MIN_WIDTH      128u
#define GARNET_AVD_H264_ENC_MIN_HEIGHT     128u
#define GARNET_AVD_H264_ENC_MAX_WIDTH      4096u
#define GARNET_AVD_H264_ENC_MAX_HEIGHT     2304u
#define GARNET_AVD_HEVC_ENC_MIN_WIDTH      384u
#define GARNET_AVD_HEVC_ENC_MIN_HEIGHT     128u
#define GARNET_AVD_HEVC_ENC_MAX_WIDTH      4096u
#define GARNET_AVD_HEVC_ENC_MAX_HEIGHT     2304u

#define GARNET_AVD_H264_MAX_LEVEL          52u  /* H.264 Level 5.2 */
#define GARNET_AVD_HEVC_MAX_LEVEL          183u /* HEVC Level 6.1 (6.1 * 30) */
#define GARNET_AVD_H264_PROFILE_BASELINE   (1u << 0)
#define GARNET_AVD_H264_PROFILE_MAIN       (1u << 1)
#define GARNET_AVD_H264_PROFILE_HIGH       (1u << 2)
#define GARNET_AVD_H264_PROFILE_MASK \
    (GARNET_AVD_H264_PROFILE_BASELINE | GARNET_AVD_H264_PROFILE_MAIN | GARNET_AVD_H264_PROFILE_HIGH)
#define GARNET_AVD_HEVC_PROFILE_MAIN       (1u << 0)
#define GARNET_AVD_HEVC_PROFILE_MAIN10     (1u << 1)
#define GARNET_AVD_HEVC_PROFILE_MASK \
    (GARNET_AVD_HEVC_PROFILE_MAIN | GARNET_AVD_HEVC_PROFILE_MAIN10)

/* Buffer pool info defaults returned by slot 5 (GetBufferPoolInfo). */
#define GARNET_AVD_POOL_INFO_DWORD0     0x40u
#define GARNET_AVD_POOL_INFO_DWORD1     0x80u
#define GARNET_AVD_POOL_INFO_DWORD5     0x80u
#define GARNET_AVD_ENC_POOL_INFO_DWORD0 8u
#define GARNET_AVD_ENC_POOL_INFO_DWORD1 8u

/* Buffer/surface pool types validated by AMDRadeonVADriver2 slots 6/7/9/10. */
enum garnet_avd_pool_type {
    GARNET_AVD_BUFPOOL_PRIMARY   = 0x00u,
    GARNET_AVD_BUFPOOL_SECONDARY = 0x05u,
    GARNET_AVD_BUFPOOL_AUX       = 0x16u,
    GARNET_AVD_SURFPOOL_MAIN     = 0x0eu,
    GARNET_AVD_SURFPOOL_ALT      = 0x1bu,
};

#define GARNET_AVD_POOL_MAX_BUFFERS     32u
#define GARNET_AVD_POOL_MAX_BYTES       (64u * 1024u * 1024u)
#define GARNET_AVD_POOL_MAX_TOTAL_BYTES (256u * 1024u * 1024u)
#define GARNET_AVD_SAFE_READ_MAX_BYTES  (16u * 1024u * 1024u)
#define GARNET_AVD_MAX_SLICES           256u
#define GARNET_AVD_SURFACE_MAX_DIM      8192u
#define GARNET_AVD_SURFACE_ROW_ALIGN    256u
#define GARNET_AVD_SURFACE_HEIGHT_ALIGN 16u

/* Command completion states returned by QueryCommandCompletion (slot 12). */
enum garnet_avd_cmd_status {
    GARNET_AVD_CMD_STATUS_COMPLETE = 1u,
    GARNET_AVD_CMD_STATUS_PENDING  = 2u,
    GARNET_AVD_CMD_STATUS_FAILED   = 3u,
};

/* Driver/function parameter tags observed in slots 13-16. */
enum garnet_avd_param_tag {
    GARNET_AVD_FPARAM_CAPS        = 0x0bu,
    GARNET_AVD_DPARAM_ENGINE_INFO = 0x01u,
    GARNET_AVD_DPARAM_DRM_STATUS  = 0x02u,
    GARNET_AVD_DPARAM_BANDWIDTH   = 0x03u,
    GARNET_AVD_DPARAM_CAPS_TABLE  = 0x0eu,
};

struct garnet_avd_tile_caps {
    uint32_t tileWidthAlignment;
    uint32_t tileHeightAlignment;
    uint32_t maxCanvasRowBytes;
    uint32_t minTileWidth;
    uint32_t minTileHeight;
    uint32_t maxTileWidth;
    uint32_t maxTileHeight;
};
_Static_assert(sizeof(struct garnet_avd_tile_caps) == 0x1cu,
               "AVD_TileCaps size must equal 0x1c");

/* Clean routing classification for Garnet's VCN5 Vulkan Video backend. */
enum garnet_avd_route {
    GARNET_AVD_ROUTE_REJECT = 0,
    GARNET_AVD_ROUTE_H264_DECODE,
    GARNET_AVD_ROUTE_HEVC_DECODE,
    GARNET_AVD_ROUTE_H264_ENCODE,
    GARNET_AVD_ROUTE_HEVC_ENCODE,
    GARNET_AVD_ROUTE_NV12_POSTPROC,
    GARNET_AVD_ROUTE_CLEAR_CHAIN,
    GARNET_AVD_ROUTE_JPEG_DECODE,
};

struct garnet_avd_accelerator;
struct garnet_avd_data_path;

struct garnet_avd_create_input {
    int32_t selectedIndex;
    uint32_t reserved0;
    const uint32_t *services; /* io_service_t array */
    uint32_t serviceMask;
    uint32_t reserved1;
    uint8_t reserved2[16];
};

struct garnet_avd_engine_info {
    uint32_t engineId;
    char name[132];
    uint64_t bandwidth;
    uint32_t flags;
    uint32_t reserved0;
};

struct garnet_avd_format_entry {
    uint32_t fourcc;
    uint32_t flags;
};

struct garnet_avd_media_function_cap {
    uint32_t domain;
    uint32_t reserved0;
    uint64_t functionBit;
    uint32_t engineId;
    uint32_t reserved1;
    uint64_t maxBandwidth;
    uint64_t availBandwidth;
    uint32_t inputFormatCount;
    struct garnet_avd_format_entry inputs[GARNET_AVD_FORMAT_SLOTS];
    uint32_t outputFormatCount;
    struct garnet_avd_format_entry outputs[GARNET_AVD_FORMAT_SLOTS];
    const struct garnet_avd_media_function_cap *chainedNext;
};

struct garnet_avd_device_caps_table {
    uint32_t engineCount;
    uint32_t reserved0;
    const struct garnet_avd_engine_info *const *engines;
    uint32_t functionCount;
    uint32_t reserved1;
    const struct garnet_avd_media_function_cap *const *functions;
};

struct garnet_avd_driver_capability {
    uint32_t rendererID;
    uint32_t flags;
    const struct garnet_avd_device_caps_table *capsTable;
    uint64_t apiVersion;
    uint32_t reserved0;
    char driverName[16];
    uint8_t reservedTail[0xfc];
};

struct garnet_avd_data_path_create_input {
    uint32_t flags;
    uint32_t reserved0;
    struct garnet_avd_accelerator *accelerator;
};

struct garnet_avd_context_config {
    uint32_t domain;
    uint32_t reserved0;
    uint64_t functionBit;
    uint32_t param0;
    uint32_t reserved1;
    uint32_t param1;
    uint32_t reserved2;
    uint32_t width;
    uint32_t height;
    uint32_t srcFourCC;
    uint32_t reserved3;
    uint32_t dstFourCC;
    uint32_t reserved4;
    const struct garnet_avd_context_config *chainedNext;
};

struct garnet_avd_context_config_array {
    uint32_t count;
    uint32_t reserved0;
    const struct garnet_avd_context_config *const *items;
    void **outHandles;
};

struct garnet_avd_create_contexts_io {
    struct garnet_avd_context_config_array *configs;
    const struct garnet_avd_device_caps_table *outCapsTable;
};

struct garnet_avd_delete_contexts_in {
    uint32_t count;
    uint32_t reserved0;
    void *const *handles;
};

struct garnet_avd_buffer_pool_info {
    uint32_t domain;
    uint32_t reserved0[2];
    uint32_t subMode;
    uint32_t reserved1[3];
    uint32_t minBuffers;
    uint32_t maxBuffers;
    uint32_t reserved2[2];
    uint32_t maxBufferBytes;
    uint32_t alignment;
};

struct garnet_avd_buffer_pool_alloc {
    uint32_t poolType;
    uint32_t reserved0;
    uint32_t bufferSize;
    uint32_t reserved1[2];
    uint32_t bufferCount;
    void **outBufferPtrs;
};

struct garnet_avd_surface_alignment {
    uint32_t domain;
    uint32_t functionBit;
    uint32_t reserved0;
    uint32_t direction;
    uint32_t width;
    uint32_t height;
    uint32_t pixelFormat;
    uint32_t reserved1;
    uint32_t planeCount;
    uint32_t reserved2;
    uint32_t *outWidths;
    uint32_t *outHeights;
    uint32_t *outStrides;
    uint32_t *outAligns;
};

struct garnet_avd_surface_pool_alloc {
    uint32_t poolType;
    uint32_t reserved0;
    uint32_t width;
    uint32_t height;
    uint32_t surfaceCount;
    uint32_t reserved1;
    void *entries; /* 7-qword (0x38 B) per-surface descriptors in AppleGVA */
};

struct garnet_avd_command {
    uint32_t domain;
    uint32_t reserved0;
    uint64_t functionBit;
    uint64_t reserved1;
    void *mediaContext;
    const void *codecParams;
    const struct garnet_avd_command *dependencyCmd;
    const struct garnet_avd_command *chainedOutputCmd;
};

struct garnet_avd_command_list {
    uint32_t count;
    uint32_t reserved0;
    const struct garnet_avd_command *const *items;
};

struct garnet_avd_command_token_list {
    uint32_t count;
    uint32_t reserved0;
    void **tokens;
};

struct garnet_avd_command_query {
    void *token;
    uint32_t reserved0;
    uint32_t waitMode;
    uint32_t outStatus;
    uint32_t outDetail;
};

struct garnet_avd_command_query_list {
    uint32_t count;
    uint32_t reserved0;
    struct garnet_avd_command_query *items;
};

struct garnet_avd_function_param {
    uint32_t domain;
    uint32_t reserved0;
    uint64_t functionBit;
    uint64_t reserved1;
    void *mediaContext;
    uint32_t paramTag;
    uint32_t reserved2;
    void *paramData;
};

struct garnet_avd_function_param_list {
    uint32_t count;
    uint32_t reserved0;
    struct garnet_avd_function_param *items;
};

struct garnet_avd_driver_param {
    uint32_t tag;
    uint32_t reserved0;
    void *value;
};

struct garnet_avd_driver_param_list {
    uint32_t count;
    uint32_t reserved0;
    struct garnet_avd_driver_param *items;
};

/* 16-slot AVD_Accelerator vtable populated by AVD_CreateAVDAccelerator. */
struct garnet_avd_accelerator {
    void *driverPrivate;
    int32_t (*createDataPath)(struct garnet_avd_data_path **outDp,
                              const struct garnet_avd_data_path_create_input *in);
    int32_t (*destroyDataPath)(struct garnet_avd_data_path *dp);
    int32_t (*createMediaContexts)(struct garnet_avd_data_path *dp,
                                   struct garnet_avd_create_contexts_io *io);
    int32_t (*deleteMediaContexts)(struct garnet_avd_data_path *dp,
                                   const struct garnet_avd_delete_contexts_in *in);
    int32_t (*getBufferPoolInfo)(struct garnet_avd_data_path *dp,
                                 struct garnet_avd_buffer_pool_info *io);
    int32_t (*allocateBufferPool)(struct garnet_avd_data_path *dp,
                                  struct garnet_avd_buffer_pool_alloc *io);
    int32_t (*freeBufferPool)(struct garnet_avd_data_path *dp, uint32_t poolType);
    int32_t (*getSurfaceAlignment)(struct garnet_avd_data_path *dp,
                                   struct garnet_avd_surface_alignment *io);
    int32_t (*allocateSurfacePool)(struct garnet_avd_data_path *dp,
                                   struct garnet_avd_surface_pool_alloc *io);
    int32_t (*freeSurfacePool)(struct garnet_avd_data_path *dp, uint32_t poolType);
    int32_t (*scheduleCommands)(struct garnet_avd_data_path *dp,
                                const struct garnet_avd_command_list *cmds,
                                struct garnet_avd_command_token_list *outTokens);
    int32_t (*queryCommandCompletion)(struct garnet_avd_data_path *dp,
                                      struct garnet_avd_command_query_list *io);
    int32_t (*setFunctionParameter)(struct garnet_avd_data_path *dp,
                                    const struct garnet_avd_function_param_list *in);
    int32_t (*getFunctionParameter)(struct garnet_avd_data_path *dp,
                                    struct garnet_avd_function_param_list *io);
    int32_t (*setDriverParameter)(struct garnet_avd_data_path *dp,
                                  const struct garnet_avd_driver_param_list *in);
    int32_t (*getDriverParameter)(struct garnet_avd_data_path *dp,
                                  struct garnet_avd_driver_param_list *io);
};

/* Compile-time layout assertions locked to macOS 26.7.2 x86_64 binaries. */
_Static_assert(sizeof(struct garnet_avd_create_input) == GARNET_AVD_CREATE_INPUT_BYTES,
               "AVD_CreateInput size must equal 0x28");
_Static_assert(offsetof(struct garnet_avd_create_input, services) == 0x08u,
               "AVD_CreateInput.services offset");
_Static_assert(offsetof(struct garnet_avd_create_input, serviceMask) == 0x10u,
               "AVD_CreateInput.serviceMask offset");
_Static_assert(offsetof(struct garnet_avd_create_input, reserved2) == 0x18u,
               "AVD_CreateInput.reserved2 offset");

_Static_assert(sizeof(struct garnet_avd_engine_info) == GARNET_AVD_ENGINE_INFO_BYTES,
               "AVD_EngineInfo size must equal 0x98");
_Static_assert(offsetof(struct garnet_avd_engine_info, bandwidth) == 0x88u,
               "AVD_EngineInfo.bandwidth offset");

_Static_assert(sizeof(struct garnet_avd_format_entry) == 0x08u,
               "AVD_FormatEntry size must equal 8");
_Static_assert(sizeof(struct garnet_avd_media_function_cap) == GARNET_AVD_MEDIA_FUNC_CAP_BYTES,
               "AVD_MediaFunctionCap size must equal 0x438");
_Static_assert(offsetof(struct garnet_avd_media_function_cap, functionBit) == 0x08u,
               "AVD_MediaFunctionCap.functionBit offset");
_Static_assert(offsetof(struct garnet_avd_media_function_cap, maxBandwidth) == 0x18u,
               "AVD_MediaFunctionCap.maxBandwidth offset");
_Static_assert(offsetof(struct garnet_avd_media_function_cap, inputs) == 0x2cu,
               "AVD_MediaFunctionCap.inputs offset");
_Static_assert(offsetof(struct garnet_avd_media_function_cap, outputFormatCount) == 0x22cu,
               "AVD_MediaFunctionCap.outputFormatCount offset");
_Static_assert(offsetof(struct garnet_avd_media_function_cap, outputs) == 0x230u,
               "AVD_MediaFunctionCap.outputs offset");
_Static_assert(offsetof(struct garnet_avd_media_function_cap, chainedNext) == 0x430u,
               "AVD_MediaFunctionCap.chainedNext offset");

_Static_assert(sizeof(struct garnet_avd_device_caps_table) == 0x20u,
               "AVD_DeviceCapsTable size must equal 0x20");
_Static_assert(offsetof(struct garnet_avd_device_caps_table, functionCount) == 0x10u,
               "AVD_DeviceCapsTable.functionCount offset");
_Static_assert(offsetof(struct garnet_avd_device_caps_table, functions) == 0x18u,
               "AVD_DeviceCapsTable.functions offset");

_Static_assert(sizeof(struct garnet_avd_driver_capability) == GARNET_AVD_DRIVER_CAP_BYTES,
               "AVD_DriverCapability size must equal 0x128");
_Static_assert(offsetof(struct garnet_avd_driver_capability, capsTable) == 0x08u,
               "AVD_DriverCapability.capsTable offset");
_Static_assert(offsetof(struct garnet_avd_driver_capability, apiVersion) == 0x10u,
               "AVD_DriverCapability.apiVersion offset");
_Static_assert(offsetof(struct garnet_avd_driver_capability, driverName) == 0x1cu,
               "AVD_DriverCapability.driverName offset");
_Static_assert(sizeof(GARNET_AVD_DRIVER_NAME) == 16u,
               "GARNET_AVD_DRIVER_NAME must match 16-byte driverName field");

_Static_assert(sizeof(struct garnet_avd_accelerator) == GARNET_AVD_ACCELERATOR_BYTES,
               "AVD_Accelerator size must equal 0x88");
_Static_assert(offsetof(struct garnet_avd_accelerator, createDataPath) == 0x08u, "slot 1");
_Static_assert(offsetof(struct garnet_avd_accelerator, destroyDataPath) == 0x10u, "slot 2");
_Static_assert(offsetof(struct garnet_avd_accelerator, createMediaContexts) == 0x18u, "slot 3");
_Static_assert(offsetof(struct garnet_avd_accelerator, deleteMediaContexts) == 0x20u, "slot 4");
_Static_assert(offsetof(struct garnet_avd_accelerator, getBufferPoolInfo) == 0x28u, "slot 5");
_Static_assert(offsetof(struct garnet_avd_accelerator, allocateBufferPool) == 0x30u, "slot 6");
_Static_assert(offsetof(struct garnet_avd_accelerator, freeBufferPool) == 0x38u, "slot 7");
_Static_assert(offsetof(struct garnet_avd_accelerator, getSurfaceAlignment) == 0x40u, "slot 8");
_Static_assert(offsetof(struct garnet_avd_accelerator, allocateSurfacePool) == 0x48u, "slot 9");
_Static_assert(offsetof(struct garnet_avd_accelerator, freeSurfacePool) == 0x50u, "slot 10");
_Static_assert(offsetof(struct garnet_avd_accelerator, scheduleCommands) == 0x58u, "slot 11");
_Static_assert(offsetof(struct garnet_avd_accelerator, queryCommandCompletion) == 0x60u, "slot 12");
_Static_assert(offsetof(struct garnet_avd_accelerator, setFunctionParameter) == 0x68u, "slot 13");
_Static_assert(offsetof(struct garnet_avd_accelerator, getFunctionParameter) == 0x70u, "slot 14");
_Static_assert(offsetof(struct garnet_avd_accelerator, setDriverParameter) == 0x78u, "slot 15");
_Static_assert(offsetof(struct garnet_avd_accelerator, getDriverParameter) == 0x80u, "slot 16");

_Static_assert(offsetof(struct garnet_avd_context_config, width) == 0x20u,
               "AVD_ContextConfig.width offset");
_Static_assert(offsetof(struct garnet_avd_context_config, height) == 0x24u,
               "AVD_ContextConfig.height offset");
_Static_assert(offsetof(struct garnet_avd_context_config, chainedNext) == 0x38u,
               "AVD_ContextConfig.chainedNext offset");
_Static_assert(sizeof(struct garnet_avd_buffer_pool_info) == 0x34u,
               "AVD_BufferPoolInfo size must equal 0x34");
_Static_assert(offsetof(struct garnet_avd_buffer_pool_info, subMode) == 0x0cu,
               "AVD_BufferPoolInfo.subMode offset");
_Static_assert(offsetof(struct garnet_avd_buffer_pool_info, minBuffers) == 0x1cu,
               "AVD_BufferPoolInfo.minBuffers offset");
_Static_assert(offsetof(struct garnet_avd_buffer_pool_info, maxBuffers) == 0x20u,
               "AVD_BufferPoolInfo.maxBuffers offset");
_Static_assert(offsetof(struct garnet_avd_buffer_pool_info, maxBufferBytes) == 0x2cu,
               "AVD_BufferPoolInfo.maxBufferBytes offset");
_Static_assert(offsetof(struct garnet_avd_buffer_pool_info, alignment) == 0x30u,
               "AVD_BufferPoolInfo.alignment offset");
_Static_assert(offsetof(struct garnet_avd_buffer_pool_alloc, bufferCount) == 0x14u,
               "AVD_BufferPoolAlloc.bufferCount offset");
_Static_assert(offsetof(struct garnet_avd_buffer_pool_alloc, outBufferPtrs) == 0x18u,
               "AVD_BufferPoolAlloc.outBufferPtrs offset");
_Static_assert(offsetof(struct garnet_avd_surface_alignment, outAligns) == 0x40u,
               "AVD_SurfaceAlignment.outAligns offset");
_Static_assert(offsetof(struct garnet_avd_command, codecParams) == 0x20u,
               "AVD_Command.codecParams offset");
_Static_assert(offsetof(struct garnet_avd_command, chainedOutputCmd) == 0x30u,
               "AVD_Command.chainedOutputCmd offset");
_Static_assert(sizeof(struct garnet_avd_command_query) == 0x18u,
               "AVD_CommandQuery stride must equal 0x18");
_Static_assert(sizeof(struct garnet_avd_function_param) == 0x30u,
               "AVD_FunctionParam stride must equal 0x30");
_Static_assert(sizeof(struct garnet_avd_driver_param) == 0x10u,
               "AVD_DriverParam stride must equal 0x10");

/* Matches AppleGVA PluginConnect AMD renderer whitelist (0x01020000/2/4). */
static inline bool garnet_avd_renderer_id_ok(uint32_t rendererId) {
    return rendererId == GARNET_AVD_RENDERER_ID_AMD ||
           rendererId == GARNET_AVD_RENDERER_ID_AMD_ALT1 ||
           rendererId == GARNET_AVD_RENDERER_ID_AMD_ALT2;
}

static inline bool garnet_avd_pool_type_valid(uint32_t poolType) {
    return poolType == GARNET_AVD_BUFPOOL_PRIMARY ||
           poolType == GARNET_AVD_BUFPOOL_SECONDARY ||
           poolType == GARNET_AVD_BUFPOOL_AUX;
}

static inline bool garnet_avd_surface_pool_type_valid(uint32_t poolType) {
    return poolType == GARNET_AVD_SURFPOOL_MAIN ||
           poolType == GARNET_AVD_SURFPOOL_ALT;
}

/*
 * Route only H.264/HEVC decode (and encode when enabled) plus NV12 postproc.
 * VP9, AV1, DRM (0x80), MPEG-2, VC-1, JPEG, and unknown codes are refused on
 * command submission so AV1/VP9 remain on MediaExtension + libgarnetvt and
 * DRM paths fail closed.
 */
static inline enum garnet_avd_route garnet_avd_classify_route_ex(uint32_t domain,
                                                                 uint64_t funcBit,
                                                                 bool allowEncode,
                                                                 bool allowJpeg) {
    switch (domain) {
    case GARNET_AVD_DOMAIN_DECODE:
        if (funcBit == GARNET_AVD_DEC_H264) return GARNET_AVD_ROUTE_H264_DECODE;
        if (funcBit == GARNET_AVD_DEC_HEVC) return GARNET_AVD_ROUTE_HEVC_DECODE;
        if (allowJpeg && funcBit == GARNET_AVD_DEC_JPEG) return GARNET_AVD_ROUTE_JPEG_DECODE;
        return GARNET_AVD_ROUTE_REJECT;
    case GARNET_AVD_DOMAIN_GFX_POSTPROC:
        if (funcBit == GARNET_AVD_GFX_PP_CONVERT) {
            return GARNET_AVD_ROUTE_NV12_POSTPROC;
        }
        return GARNET_AVD_ROUTE_REJECT;
    case GARNET_AVD_DOMAIN_POSTPROC:
        if (funcBit == GARNET_AVD_PP_OUTPUT || funcBit == GARNET_AVD_PP_CONVERT) {
            return GARNET_AVD_ROUTE_NV12_POSTPROC;
        }
        return GARNET_AVD_ROUTE_REJECT;
    case GARNET_AVD_DOMAIN_ENCODE:
        if (!allowEncode) return GARNET_AVD_ROUTE_REJECT;
        if (funcBit == GARNET_AVD_ENC_H264) return GARNET_AVD_ROUTE_H264_ENCODE;
        if (funcBit == GARNET_AVD_ENC_HEVC) return GARNET_AVD_ROUTE_HEVC_ENCODE;
        return GARNET_AVD_ROUTE_REJECT;
    default:
        return GARNET_AVD_ROUTE_REJECT;
    }
}

static inline enum garnet_avd_route garnet_avd_classify_route(uint32_t domain,
                                                              uint64_t funcBit,
                                                              bool allowEncode) {
    return garnet_avd_classify_route_ex(domain, funcBit, allowEncode, false);
}

/*
 * Context creation additionally admits AppleGVA's clear discovery chain record
 * (domain=0x80, functionBit=1) only when chained directly to clear H.264 or
 * HEVC decode. param1 carries a non-zero bandwidth weight on macOS 26.7.2;
 * DRM subtypes (functionBit != 1), nested chains, or non-decode targets fail closed.
 */
static inline enum garnet_avd_route garnet_avd_classify_context(const struct garnet_avd_context_config *cfg,
                                                                bool allowEncode) {
    if (!cfg) return GARNET_AVD_ROUTE_REJECT;
    if (cfg->domain == GARNET_AVD_DOMAIN_CHAIN) {
        if (cfg->functionBit != GARNET_AVD_CHAIN_CLEAR) {
            return GARNET_AVD_ROUTE_REJECT;
        }
        const struct garnet_avd_context_config *next = cfg->chainedNext;
        if (!next || next->domain != GARNET_AVD_DOMAIN_DECODE ||
            next->chainedNext != NULL) {
            return GARNET_AVD_ROUTE_REJECT;
        }
        const enum garnet_avd_route nextRoute =
            garnet_avd_classify_route(next->domain, next->functionBit, false);
        if (nextRoute == GARNET_AVD_ROUTE_H264_DECODE ||
            nextRoute == GARNET_AVD_ROUTE_HEVC_DECODE) {
            return GARNET_AVD_ROUTE_CLEAR_CHAIN;
        }
        return GARNET_AVD_ROUTE_REJECT;
    }
    return garnet_avd_classify_route(cfg->domain, cfg->functionBit, allowEncode);
}

static inline bool garnet_avd_validate_create_input(const struct garnet_avd_create_input *in,
                                                    uint32_t *outService) {
    if (!in || !in->services || in->selectedIndex < 0 || in->selectedIndex >= 32) return false;
    const uint32_t bit = 1u << (uint32_t)in->selectedIndex;
    if ((in->serviceMask & bit) == 0u) return false;
    const uint32_t svc = in->services[in->selectedIndex];
    if (svc == 0u) return false;
    if (outService) *outService = svc;
    return true;
}

static inline bool garnet_avd_probe_ready(const struct garnet_gva_probe_state *st,
                                          uint32_t rendererId,
                                          uint32_t verifiedMinorMax) {
    if (!st || !garnet_avd_renderer_id_ok(rendererId)) return false;
    if (st->expectedStructBytes != GARNET_AVD_ACCELERATOR_BYTES) return false;
    return garnet_gva_abi_ready(st, verifiedMinorMax);
}

struct garnet_avd_codec_caps {
    uint32_t minWidth;
    uint32_t minHeight;
    uint32_t maxWidth;
    uint32_t maxHeight;
    uint32_t maxBitDepth;
    uint32_t maxLevel;
    uint32_t profileMask;
};

static inline bool garnet_avd_codec_caps_for_route(enum garnet_avd_route route,
                                                   struct garnet_avd_codec_caps *out) {
    if (!out) return false;
    switch (route) {
    case GARNET_AVD_ROUTE_H264_DECODE:
        *out = (struct garnet_avd_codec_caps){
            .minWidth = GARNET_AVD_DEC_MIN_WIDTH,
            .minHeight = GARNET_AVD_DEC_MIN_HEIGHT,
            .maxWidth = GARNET_AVD_H264_DEC_MAX_WIDTH,
            .maxHeight = GARNET_AVD_H264_DEC_MAX_HEIGHT,
            .maxBitDepth = 8u,
            .maxLevel = GARNET_AVD_H264_MAX_LEVEL,
            .profileMask = GARNET_AVD_H264_PROFILE_MASK,
        };
        return true;
    case GARNET_AVD_ROUTE_HEVC_DECODE:
        *out = (struct garnet_avd_codec_caps){
            .minWidth = GARNET_AVD_DEC_MIN_WIDTH,
            .minHeight = GARNET_AVD_DEC_MIN_HEIGHT,
            .maxWidth = GARNET_AVD_HEVC_DEC_MAX_WIDTH,
            .maxHeight = GARNET_AVD_HEVC_DEC_MAX_HEIGHT,
            .maxBitDepth = 10u,
            .maxLevel = GARNET_AVD_HEVC_MAX_LEVEL,
            .profileMask = GARNET_AVD_HEVC_PROFILE_MASK,
        };
        return true;
    case GARNET_AVD_ROUTE_H264_ENCODE:
        *out = (struct garnet_avd_codec_caps){
            .minWidth = GARNET_AVD_H264_ENC_MIN_WIDTH,
            .minHeight = GARNET_AVD_H264_ENC_MIN_HEIGHT,
            .maxWidth = GARNET_AVD_H264_ENC_MAX_WIDTH,
            .maxHeight = GARNET_AVD_H264_ENC_MAX_HEIGHT,
            .maxBitDepth = 8u,
            .maxLevel = GARNET_AVD_H264_MAX_LEVEL,
            .profileMask = GARNET_AVD_H264_PROFILE_MASK,
        };
        return true;
    case GARNET_AVD_ROUTE_HEVC_ENCODE:
        *out = (struct garnet_avd_codec_caps){
            .minWidth = GARNET_AVD_HEVC_ENC_MIN_WIDTH,
            .minHeight = GARNET_AVD_HEVC_ENC_MIN_HEIGHT,
            .maxWidth = GARNET_AVD_HEVC_ENC_MAX_WIDTH,
            .maxHeight = GARNET_AVD_HEVC_ENC_MAX_HEIGHT,
            .maxBitDepth = 10u,
            .maxLevel = GARNET_AVD_HEVC_MAX_LEVEL,
            .profileMask = GARNET_AVD_HEVC_PROFILE_MASK,
        };
        return true;
    case GARNET_AVD_ROUTE_NV12_POSTPROC:
        *out = (struct garnet_avd_codec_caps){
            .minWidth = 16u,
            .minHeight = 16u,
            .maxWidth = GARNET_AVD_SURFACE_MAX_DIM,
            .maxHeight = GARNET_AVD_SURFACE_MAX_DIM,
            .maxBitDepth = 10u,
            .maxLevel = 0u,
            .profileMask = 0u,
        };
        return true;
    default:
        return false;
    }
}

static inline bool garnet_avd_pixel_format_bit_depth(uint32_t fourcc, uint32_t *outBits) {
    if (fourcc == GARNET_AVD_FOURCC_NV12 || fourcc == GARNET_AVD_FOURCC_420F) {
        if (outBits) *outBits = 8u;
        return true;
    }
    if (fourcc == GARNET_AVD_FOURCC_X420 || fourcc == GARNET_AVD_FOURCC_XF20) {
        if (outBits) *outBits = 10u;
        return true;
    }
    return false;
}

/*
 * Zero-copy IOSurface / XPC surface handoff descriptor validated fail-closed
 * before importing or binding backing memory across process boundaries.
 */
struct garnet_avd_iosurface_handoff {
    uint32_t surfaceId;
    uint32_t pixelFormat;
    uint32_t width;
    uint32_t height;
    uint32_t planeCount;
    uint32_t planeOffset[2];
    uint32_t planePitch[2];
    uint32_t planeHeight[2];
    uint64_t backingBytes;
};

static inline bool garnet_avd_validate_iosurface_handoff(const struct garnet_avd_iosurface_handoff *h,
                                                         enum garnet_avd_route route) {
    if (!h || h->surfaceId == 0u || h->backingBytes == 0ull || h->backingBytes > GARNET_AVD_POOL_MAX_BYTES) {
        return false;
    }
    uint32_t fmtBits = 0u;
    if (!garnet_avd_pixel_format_bit_depth(h->pixelFormat, &fmtBits)) return false;
    if (h->planeCount != 2u) return false;

    struct garnet_avd_codec_caps caps;
    if (!garnet_avd_codec_caps_for_route(route, &caps)) return false;
    if (fmtBits > caps.maxBitDepth) return false;
    if (h->width < caps.minWidth || h->height < caps.minHeight ||
        h->width > caps.maxWidth || h->height > caps.maxHeight) {
        return false;
    }
    if (((h->width | h->height) & 1u) != 0u) return false;

    const uint64_t sampleBytes = (fmtBits == 10u) ? 2ull : 1ull;
    const uint64_t minRowBytes0 = (uint64_t)h->width * sampleBytes;
    const uint64_t minRowBytes1 = (uint64_t)h->width * sampleBytes; /* semi-planar UV interleaved */
    const uint32_t minH0 = h->height;
    const uint32_t minH1 = h->height >> 1;

    if ((uint64_t)h->planePitch[0] < minRowBytes0 || (uint64_t)h->planePitch[1] < minRowBytes1) {
        return false;
    }
    if ((h->planePitch[0] & (GARNET_AVD_SURFACE_ROW_ALIGN - 1u)) != 0u ||
        (h->planePitch[1] & (GARNET_AVD_SURFACE_ROW_ALIGN - 1u)) != 0u) {
        return false;
    }
    if (h->planeHeight[0] < minH0 || h->planeHeight[1] < minH1) return false;

    const uint64_t p0Size = (uint64_t)h->planePitch[0] * (uint64_t)h->planeHeight[0];
    const uint64_t p1Size = (uint64_t)h->planePitch[1] * (uint64_t)h->planeHeight[1];
    if (p0Size == 0ull || p1Size == 0ull) return false;

    const uint64_t p0Start = (uint64_t)h->planeOffset[0];
    const uint64_t p1Start = (uint64_t)h->planeOffset[1];
    if (p0Start > h->backingBytes || p0Size > h->backingBytes - p0Start) return false;
    if (p1Start > h->backingBytes || p1Size > h->backingBytes - p1Start) return false;

    const uint64_t p0End = p0Start + p0Size;
    const uint64_t p1End = p1Start + p1Size;
    if (!(p0End <= p1Start || p1End <= p0Start)) return false;
    return true;
}

static inline bool garnet_avd_tile_caps_for_route(enum garnet_avd_route route,
                                                  struct garnet_avd_tile_caps *out) {
    if (!out) return false;
    if (route == GARNET_AVD_ROUTE_H264_DECODE) {
        *out = (struct garnet_avd_tile_caps){
            .tileWidthAlignment = GARNET_AVD_TILE_ALIGN_WIDTH,
            .tileHeightAlignment = GARNET_AVD_TILE_ALIGN_HEIGHT,
            .maxCanvasRowBytes = GARNET_AVD_MAX_CANVAS_ROW_BYTES,
            .minTileWidth = GARNET_AVD_TILE_MIN_DIM,
            .minTileHeight = GARNET_AVD_TILE_MIN_DIM,
            .maxTileWidth = GARNET_AVD_TILE_MAX_WIDTH,
            .maxTileHeight = GARNET_AVD_H264_TILE_MAX_HEIGHT,
        };
        return true;
    }
    if (route == GARNET_AVD_ROUTE_HEVC_DECODE) {
        *out = (struct garnet_avd_tile_caps){
            .tileWidthAlignment = GARNET_AVD_TILE_ALIGN_WIDTH,
            .tileHeightAlignment = GARNET_AVD_TILE_ALIGN_HEIGHT,
            .maxCanvasRowBytes = GARNET_AVD_MAX_CANVAS_ROW_BYTES,
            .minTileWidth = GARNET_AVD_TILE_MIN_DIM,
            .minTileHeight = GARNET_AVD_TILE_MIN_DIM,
            .maxTileWidth = GARNET_AVD_TILE_MAX_WIDTH,
            .maxTileHeight = GARNET_AVD_HEVC_TILE_MAX_HEIGHT,
        };
        return true;
    }
    return false;
}

/*
 * Compute zero-copy sub-rectangle plane offsets for HEIC tile decode into a
 * multi-tile NV12/P010 canvas surface. Fails closed on unaligned or OOB rects.
 * Odd tileX/tileY are rejected (4:2:0 chroma origin must stay 2x2 aligned),
 * while odd tileW/tileH are permitted for right/bottom edge tiles.
 */
static inline bool garnet_avd_compute_tile_plane_offsets(uint32_t canvasWidth,
                                                         uint32_t canvasHeight,
                                                         uint64_t backingBytes,
                                                         const uint64_t baseOffset[2],
                                                         const uint32_t pitch[2],
                                                         bool is10Bit,
                                                         uint32_t tileX,
                                                         uint32_t tileY,
                                                         uint32_t tileW,
                                                         uint32_t tileH,
                                                         uint64_t outOffset[2]) {
    if (!baseOffset || !pitch || !outOffset || tileW == 0u || tileH == 0u) return false;
    if (((tileX | tileY) & 1u) != 0u) return false;
    if (tileX > canvasWidth || tileW > canvasWidth - tileX) return false;
    if (tileY > canvasHeight || tileH > canvasHeight - tileY) return false;

    const uint64_t sampleBytes = is10Bit ? 2ull : 1ull;
    const uint64_t xBytes = (uint64_t)tileX * sampleBytes;
    const uint64_t rowBytes = (uint64_t)tileW * sampleBytes;
    const uint64_t chromaRowBytes = (((uint64_t)tileW + 1ull) >> 1) * 2ull * sampleBytes;
    const uint64_t chromaH = ((uint64_t)tileH + 1ull) >> 1;
    if ((uint64_t)pitch[0] < rowBytes || (uint64_t)pitch[1] < chromaRowBytes) return false;
    if ((uint64_t)pitch[0] - rowBytes < xBytes ||
        (uint64_t)pitch[1] - chromaRowBytes < xBytes) return false;

    const uint64_t subY = (uint64_t)tileY * (uint64_t)pitch[0] + xBytes;
    const uint64_t subUV = (uint64_t)(tileY >> 1) * (uint64_t)pitch[1] + xBytes;
    if (subY > UINT64_MAX - baseOffset[0] || subUV > UINT64_MAX - baseOffset[1]) return false;

    const uint64_t off0 = baseOffset[0] + subY;
    const uint64_t off1 = baseOffset[1] + subUV;
    if ((off0 & 3ull) != 0ull || (off1 & 3ull) != 0ull) return false;

    const uint64_t span0 = (uint64_t)(tileH - 1u) * (uint64_t)pitch[0] + rowBytes;
    const uint64_t span1 = (chromaH - 1ull) * (uint64_t)pitch[1] + chromaRowBytes;
    if (off0 > backingBytes || span0 > backingBytes - off0) return false;
    if (off1 > backingBytes || span1 > backingBytes - off1) return false;
    if (off0 + span0 > off1) return false;

    outOffset[0] = off0;
    outOffset[1] = off1;
    return true;
}

static inline bool garnet_avd_validate_bitstream_window(uint32_t offset,
                                                        uint32_t length,
                                                        uint32_t poolBufferBytes,
                                                        uint32_t *outEffectiveOffset,
                                                        uint32_t *outEffectiveLength) {
    if (poolBufferBytes == 0u) return false;
    if (offset == 0u && length == 0u) {
        if (outEffectiveOffset) *outEffectiveOffset = 0u;
        if (outEffectiveLength) *outEffectiveLength = poolBufferBytes;
        return true;
    }
    if (length == 0u || offset >= poolBufferBytes || length > poolBufferBytes - offset) {
        return false;
    }
    if (outEffectiveOffset) *outEffectiveOffset = offset;
    if (outEffectiveLength) *outEffectiveLength = length;
    return true;
}
