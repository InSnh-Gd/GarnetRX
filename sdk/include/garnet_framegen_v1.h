/*
 * Garnet Plugin SDK - Frame Generation Interface v1 (MIT License)
 *
 * Interface ID: "garnet.framegen.v1"
 * Zero-copy in-process GPU command recording contract. Plugins borrow the host
 * VkDevice and record compute work directly into the active VkCommandBuffer
 * without creating a second device, submitting queues, or stalling on fences.
 */
#ifndef GARNET_FRAMEGEN_V1_H
#define GARNET_FRAMEGEN_V1_H

#include "garnet_plugin_v1.h"

#include <stddef.h>
#include <stdint.h>

#define GARNET_FRAMEGEN_INTERFACE_ID "garnet.framegen.v1"
#define GARNET_FRAMEGEN_ABI_V1       1u

#ifdef __cplusplus
extern "C" {
#endif

/* Frame generation plugin capability bits. */
enum garnet_fg_cap_bits {
    GARNET_FG_CAP_ENGINE_ASSISTED = 1u << 0, /* MetalFX frame interpolation (MV, depth, camera matrices) */
    GARNET_FG_CAP_COLOR_ONLY      = 1u << 1, /* Color-only interpolation (AFMF) with arbitrary phase t in (0, 1) */
    GARNET_FG_CAP_MULTI_FRAME     = 1u << 2, /* 3x / 4x multi-frame generation (generated_frame_index / count) */
    GARNET_FG_CAP_FP16_HDR        = 1u << 3, /* VK_FORMAT_R16G16B16A16_SFLOAT input/output */
    GARNET_FG_CAP_BGRA8_SDR       = 1u << 4, /* VK_FORMAT_B8G8R8A8_UNORM / R8G8B8A8_UNORM input/output */
    GARNET_FG_CAP_BGR10A2_HDR10   = 1u << 5, /* VK_FORMAT_A2R10G10B10_UNORM_PACK32 / A2B10G10R10_UNORM_PACK32 */
};

/* Host GPU feature bitmask (matches GARNET_FX_HOST_FEAT_* 1-to-1). */
enum garnet_fg_host_feature_bits {
    GARNET_FG_HOST_FEAT_COOP_MATRIX                      = 1ull << 0,
    GARNET_FG_HOST_FEAT_FP8_COOP_MATRIX                  = 1ull << 1,
    GARNET_FG_HOST_FEAT_BF16_COOP_MATRIX                 = 1ull << 2,
    GARNET_FG_HOST_FEAT_VULKAN_MEMORY_MODEL              = 1ull << 3,
    GARNET_FG_HOST_FEAT_VULKAN_MEMORY_MODEL_DEVICE_SCOPE = 1ull << 4,
    GARNET_FG_HOST_FEAT_VARIABLE_POINTERS                = 1ull << 5,
    GARNET_FG_HOST_FEAT_COMPUTE_DERIVATIVES_LINEAR       = 1ull << 6,
    GARNET_FG_HOST_FEAT_COMPUTE_DERIVATIVES_QUADS        = 1ull << 7,
    GARNET_FG_HOST_FEAT_SUBGROUP_SIZE_CONTROL            = 1ull << 8,
    GARNET_FG_HOST_FEAT_SHADER_FLOAT16                   = 1ull << 9,
    GARNET_FG_HOST_FEAT_SHADER_INT8                      = 1ull << 10,
    GARNET_FG_HOST_FEAT_SHADER_INT_DOT_PRODUCT           = 1ull << 11,
    GARNET_FG_HOST_FEAT_SYNCHRONIZATION2                 = 1ull << 12,
    GARNET_FG_HOST_FEAT_BUFFER_DEVICE_ADDRESS            = 1ull << 13,
    GARNET_FG_HOST_FEAT_PUSH_DESCRIPTOR                  = 1ull << 14,
    GARNET_FG_HOST_FEAT_STORAGE_IMAGE_EXT_FORMATS        = 1ull << 15,
    GARNET_FG_HOST_FEAT_SCALAR_BLOCK_LAYOUT              = 1ull << 16,
    GARNET_FG_HOST_FEAT_MAINTENANCE4                     = 1ull << 17,
};

typedef enum garnet_gpu_backend_kind {
    GARNET_GPU_BACKEND_UNKNOWN    = 0u,
    GARNET_GPU_BACKEND_VULKAN_1_4 = 1u,
} garnet_gpu_backend_kind_t;

typedef enum garnet_fg_log_level {
    GARNET_FG_LOG_ERROR = 0u,
    GARNET_FG_LOG_WARN  = 1u,
    GARNET_FG_LOG_INFO  = 2u,
    GARNET_FG_LOG_DEBUG = 3u,
} garnet_fg_log_level_t;

typedef void (*garnet_fg_log_fn)(void *context, uint32_t level, const char *message);

/* Borrowed Vulkan 1.4 device state; handles are native Vk* handles passed zero-copy. */
typedef struct garnet_vk_device_borrow_v1 {
    uint32_t struct_size;
    uint32_t vk_api_version;          /* Enabled VkApplicationInfo.apiVersion (e.g. VK_API_VERSION_1_4) */
    void *instance;                   /* VkInstance */
    void *physical_device;            /* VkPhysicalDevice */
    void *device;                     /* VkDevice */
    void *queue;                      /* VkQueue */
    uint32_t queue_family;
    uint32_t queue_index;
    void *get_instance_proc_addr;     /* PFN_vkGetInstanceProcAddr */
    void *get_device_proc_addr;       /* PFN_vkGetDeviceProcAddr */
    uint64_t host_features;           /* Bitmask of GARNET_FG_HOST_FEAT_* */
    uint32_t subgroup_size;
    uint32_t min_subgroup_size;
    uint32_t max_subgroup_size;
    uint32_t max_push_descriptors;
    uint32_t matrix_count;
    uint32_t reserved_u32;
    const void *matrix_rows;          /* Pointer to matrix_count VkCooperativeMatrixPropertiesKHR entries */
} garnet_vk_device_borrow_v1_t;

typedef struct garnet_fg_host_v1 {
    uint32_t struct_size;
    uint32_t backend_kind;            /* garnet_gpu_backend_kind_t (GARNET_GPU_BACKEND_VULKAN_1_4) */
    const garnet_vk_device_borrow_v1_t *vk;
    const char *bundle_resource_dir;  /* Read-only path to Contents/Resources inside the .garnetfx bundle */
    garnet_fg_log_fn log_message;     /* Optional host logger (nullable) */
    void *log_context;
} garnet_fg_host_v1_t;

enum garnet_fg_create_flags {
    GARNET_FG_CREATE_COLOR_ONLY          = 1u << 0,
    GARNET_FG_CREATE_HDR                 = 1u << 1,
    GARNET_FG_CREATE_REVERSED_DEPTH      = 1u << 2,
    GARNET_FG_CREATE_DEPTH_INFINITE      = 1u << 3,
    GARNET_FG_CREATE_DISPLAY_RES_MV      = 1u << 4,
    GARNET_FG_CREATE_METAL4_TIMELINE     = 1u << 5,
    GARNET_FG_CREATE_PAIRED_UPSCALER     = 1u << 6,
};

typedef struct garnet_fg_create_desc_v1 {
    uint32_t struct_size;
    uint32_t flags;                   /* Bitmask of GARNET_FG_CREATE_* */
    uint32_t input_width;
    uint32_t input_height;
    uint32_t output_width;
    uint32_t output_height;
    uint32_t color_vk_format;         /* VkFormat */
    uint32_t depth_vk_format;         /* VkFormat (0 / VK_FORMAT_UNDEFINED for COLOR_ONLY) */
    uint32_t motion_vk_format;        /* VkFormat (0 / VK_FORMAT_UNDEFINED for COLOR_ONLY) */
    uint32_t output_vk_format;        /* VkFormat */
    uint32_t reactive_vk_format;      /* VkFormat (optional) */
    uint32_t ui_vk_format;            /* VkFormat (optional) */
    uint32_t color_transfer;          /* 0=linear HDR, 1=sRGB, 2=PQ */
    uint32_t max_generated_frames;    /* 1 for 2x, 2 for 3x, 3 for 4x */
    /* Reserved handshake for future same-plugin upscaler+framegen shared pyramid/history. */
    void *paired_upscaler_handle;
    const char *paired_upscaler_plugin_id;
} garnet_fg_create_desc_v1_t;

typedef struct garnet_fg_image_v1 {
    uint64_t native_image;            /* VkImage as uint64_t (0 if absent) */
    uint64_t native_view;             /* VkImageView as uint64_t (0 if absent) */
    uint32_t vk_format;               /* VkFormat */
    uint32_t vk_layout;               /* VkImageLayout (compatible with VK_IMAGE_LAYOUT_GENERAL) */
    uint32_t width;
    uint32_t height;
} garnet_fg_image_v1_t;

typedef struct garnet_fg_rect_v1 {
    int32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
} garnet_fg_rect_v1_t;

enum garnet_fg_frame_flags {
    GARNET_FG_FRAME_RESET              = 1u << 0,
    GARNET_FG_FRAME_UI_COMPOSITED      = 1u << 1,
    GARNET_FG_FRAME_NON_LINEAR_SRGB    = 1u << 2,
    GARNET_FG_FRAME_NON_LINEAR_PQ      = 1u << 3,
    GARNET_FG_FRAME_DEBUG_VIEW         = 1u << 4,
};

/* Stack-allocated per-frame POD passed into encode() with zero heap allocations. */
typedef struct garnet_fg_frame_v1 {
    uint32_t struct_size;
    uint32_t flags;                   /* Bitmask of GARNET_FG_FRAME_* */
    uint64_t frame_id;                /* Monotonic frame counter */
    garnet_fg_image_v1_t prev_color;
    garnet_fg_image_v1_t curr_color;
    garnet_fg_image_v1_t depth;       /* Zeroed for COLOR_ONLY */
    garnet_fg_image_v1_t motion;      /* Zeroed for COLOR_ONLY */
    garnet_fg_image_v1_t reactive;    /* Optional */
    garnet_fg_image_v1_t ui;          /* Optional */
    garnet_fg_image_v1_t output;
    uint32_t input_content_width;
    uint32_t input_content_height;
    garnet_fg_rect_v1_t interpolation_rect;
    float interp_t;                   /* Interpolation phase in (0.0f, 1.0f); 0.5f for 2x */
    uint32_t generated_frame_index;   /* 0 .. (generated_frame_count - 1) */
    uint32_t generated_frame_count;   /* 1 for 2x, 2 for 3x, 3 for 4x */
    float delta_time_seconds;
    float jitter_x;
    float jitter_y;
    /* previous position = current position + motion * scale, in pixels of the input resolution,
     * x to the right and y down. */
    float motion_scale_x;
    float motion_scale_y;
    float pre_exposure;
    float near_plane;
    float far_plane;
    float vertical_fov_radians;
    float aspect_ratio;
    float view_space_to_meters;
    float view_to_clip[16];           /* Column-major 4x4 projection matrix */
    float world_to_view[16];          /* Column-major 4x4 view matrix */
} garnet_fg_frame_v1_t;

/* Async per-submission cleanup invoked by the host after GPU fence retirement. */
typedef struct garnet_fg_submission_v1 {
    void *context;
    void (*release)(void *context);
} garnet_fg_submission_v1_t;

enum garnet_fg_config_key {
    GARNET_FG_CFG_INTERP_T_F32    = 1u,
    GARNET_FG_CFG_MULTIPLIER_U32  = 2u,
    GARNET_FG_CFG_QUALITY_HINT    = 3u,
};

typedef struct garnet_framegen_v1 {
    uint32_t struct_size;
    uint32_t abi_version;             /* Must be GARNET_FRAMEGEN_ABI_V1 */
    uint32_t capabilities;            /* Bitmask of GARNET_FG_CAP_* */
    uint32_t reserved_u32;
    uint64_t required_host_features;  /* Bitmask of GARNET_FG_HOST_FEAT_* required on host */

    void *(*create)(const garnet_fg_host_v1_t *host, const garnet_fg_create_desc_v1_t *desc);

    /* Records compute work into native_cmd_buf (VkCommandBuffer). Must never submit or block. */
    int32_t (*encode)(void *instance,
                      void *native_cmd_buf,
                      const garnet_fg_frame_v1_t *frame,
                      garnet_fg_submission_v1_t *submission);

    void (*destroy)(void *instance);

    /* Optional runtime key/value hook (nullable). */
    int32_t (*configure)(void *instance, uint64_t key, uint64_t u64_value, const void *ptr_value);
} garnet_framegen_v1_t;

#ifdef VK_VERSION_1_0
static inline garnet_fg_image_v1_t garnet_fg_image_from_vk(
    VkImage image, VkImageView view, VkFormat format, VkImageLayout layout, VkExtent2D extent
) {
    garnet_fg_image_v1_t out;
    out.native_image = (uint64_t)(uintptr_t)image;
    out.native_view  = (uint64_t)(uintptr_t)view;
    out.vk_format    = (uint32_t)format;
    out.vk_layout    = (uint32_t)layout;
    out.width        = extent.width;
    out.height       = extent.height;
    return out;
}
#endif

#if defined(__LP64__) || defined(_WIN64)
#if defined(__cplusplus)
#define GARNET_FG_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define GARNET_FG_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif
#ifdef GARNET_FG_STATIC_ASSERT
GARNET_FG_STATIC_ASSERT(sizeof(garnet_vk_device_borrow_v1_t) == 104u,
                        "garnet_vk_device_borrow_v1_t ABI layout drifted");
GARNET_FG_STATIC_ASSERT(sizeof(garnet_fg_host_v1_t) == 40u,
                        "garnet_fg_host_v1_t ABI layout drifted");
GARNET_FG_STATIC_ASSERT(sizeof(garnet_fg_create_desc_v1_t) == 72u,
                        "garnet_fg_create_desc_v1_t ABI layout drifted");
GARNET_FG_STATIC_ASSERT(sizeof(garnet_fg_image_v1_t) == 32u,
                        "garnet_fg_image_v1_t ABI layout drifted");
GARNET_FG_STATIC_ASSERT(sizeof(garnet_fg_submission_v1_t) == 16u,
                        "garnet_fg_submission_v1_t ABI layout drifted");
GARNET_FG_STATIC_ASSERT(sizeof(garnet_framegen_v1_t) == 56u,
                        "garnet_framegen_v1_t ABI layout drifted");
#undef GARNET_FG_STATIC_ASSERT
#endif
#endif

#ifdef __cplusplus
}
#endif

#endif /* GARNET_FRAMEGEN_V1_H */
