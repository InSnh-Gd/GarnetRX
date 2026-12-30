/*
 * gm_vk_device.h - Vulkan 1.3/1.4 device lifecycle, FSR 4.1 feature negotiation,
 * Dual-BAR VRAM policy, Seatbelt-safe async VkPipelineCache persistence, T1 + feedback
 * telemetry, and device-lost quarantine.
 */
#ifndef GARNET_METAL_CORE_GM_VK_DEVICE_H
#define GARNET_METAL_CORE_GM_VK_DEVICE_H

#include "gm_common.h"
#include "gm_gate_policy.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Spec-exact Vulkan extension ABI fallbacks for older Vulkan-Headers (e.g. v1.4.328). */
#ifndef VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME
#define VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME "VK_KHR_unified_image_layouts"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFIED_IMAGE_LAYOUTS_FEATURES_KHR ((VkStructureType)1000527000)
typedef struct VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR {
    VkStructureType sType;
    void *pNext;
    VkBool32 unifiedImageLayouts;
    VkBool32 unifiedImageLayoutsVideo;
} VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR;
#endif

#ifndef VK_KHR_SHADER_BFLOAT16_EXTENSION_NAME
#define VK_KHR_SHADER_BFLOAT16_EXTENSION_NAME "VK_KHR_shader_bfloat16"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_BFLOAT16_FEATURES_KHR ((VkStructureType)1000141000)
typedef struct VkPhysicalDeviceShaderBfloat16FeaturesKHR {
    VkStructureType sType;
    void *pNext;
    VkBool32 shaderBFloat16Type;
    VkBool32 shaderBFloat16DotProduct;
    VkBool32 shaderBFloat16CooperativeMatrix;
} VkPhysicalDeviceShaderBfloat16FeaturesKHR;
#endif

#ifndef VK_EXT_SHADER_FLOAT8_EXTENSION_NAME
#define VK_EXT_SHADER_FLOAT8_EXTENSION_NAME "VK_EXT_shader_float8"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT ((VkStructureType)1000567000)
typedef struct VkPhysicalDeviceShaderFloat8FeaturesEXT {
    VkStructureType sType;
    void *pNext;
    VkBool32 shaderFloat8;
    VkBool32 shaderFloat8CooperativeMatrix;
} VkPhysicalDeviceShaderFloat8FeaturesEXT;
#endif

#ifndef VK_EXT_COOPERATIVE_MATRIX_MAINTENANCE_1_EXTENSION_NAME
#define VK_EXT_COOPERATIVE_MATRIX_MAINTENANCE_1_EXTENSION_NAME "VK_EXT_cooperative_matrix_maintenance1"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_MAINTENANCE_1_FEATURES_EXT ((VkStructureType)1000659000)
typedef struct VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT {
    VkStructureType sType;
    void *pNext;
    VkBool32 cooperativeMatrixProperties2;
    VkBool32 cooperativeMatrixReductions;
    VkBool32 cooperativeMatrixConversions;
    VkBool32 cooperativeMatrixPerElementOperations;
    VkBool32 cooperativeMatrixGetCoordinate;
} VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT;
#endif

#ifndef VK_KHR_MAINTENANCE_8_EXTENSION_NAME
#define VK_KHR_MAINTENANCE_8_EXTENSION_NAME "VK_KHR_maintenance8"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_8_FEATURES_KHR ((VkStructureType)1000574000)
typedef struct VkPhysicalDeviceMaintenance8FeaturesKHR {
    VkStructureType sType;
    void *pNext;
    VkBool32 maintenance8;
} VkPhysicalDeviceMaintenance8FeaturesKHR;
#endif

#ifndef VK_KHR_SHADER_MAXIMAL_RECONVERGENCE_EXTENSION_NAME
#define VK_KHR_SHADER_MAXIMAL_RECONVERGENCE_EXTENSION_NAME "VK_KHR_shader_maximal_reconvergence"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MAXIMAL_RECONVERGENCE_FEATURES_KHR ((VkStructureType)1000434000)
typedef struct VkPhysicalDeviceShaderMaximalReconvergenceFeaturesKHR {
    VkStructureType sType;
    void *pNext;
    VkBool32 shaderMaximalReconvergence;
} VkPhysicalDeviceShaderMaximalReconvergenceFeaturesKHR;
#endif

#ifndef VK_EXT_SHADER_SPLIT_BARRIER_EXTENSION_NAME
#define VK_EXT_SHADER_SPLIT_BARRIER_EXTENSION_NAME "VK_EXT_shader_split_barrier"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SPLIT_BARRIER_FEATURES_EXT ((VkStructureType)1000305000)
typedef struct VkPhysicalDeviceShaderSplitBarrierFeaturesEXT {
    VkStructureType sType;
    void *pNext;
    VkBool32 shaderSplitBarrier;
} VkPhysicalDeviceShaderSplitBarrierFeaturesEXT;
#endif

#ifndef VK_KHR_SHADER_SUBGROUP_UNIFORM_CONTROL_FLOW_EXTENSION_NAME
#define VK_KHR_SHADER_SUBGROUP_UNIFORM_CONTROL_FLOW_EXTENSION_NAME "VK_KHR_shader_subgroup_uniform_control_flow"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_UNIFORM_CONTROL_FLOW_FEATURES_KHR ((VkStructureType)1000323000)
typedef struct VkPhysicalDeviceShaderSubgroupUniformControlFlowFeaturesKHR {
    VkStructureType sType;
    void *pNext;
    VkBool32 shaderSubgroupUniformControlFlow;
} VkPhysicalDeviceShaderSubgroupUniformControlFlowFeaturesKHR;
#endif

#ifndef VK_KHR_SHADER_FMA_EXTENSION_NAME
#define VK_KHR_SHADER_FMA_EXTENSION_NAME "VK_KHR_shader_fma"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FMA_FEATURES_KHR ((VkStructureType)1000579000)
typedef struct VkPhysicalDeviceShaderFmaFeaturesKHR {
    VkStructureType sType;
    void *pNext;
    VkBool32 shaderFmaFloat16;
    VkBool32 shaderFmaFloat32;
    VkBool32 shaderFmaFloat64;
} VkPhysicalDeviceShaderFmaFeaturesKHR;
#endif

#ifndef VK_KHR_SHADER_SUBGROUP_ROTATE_EXTENSION_NAME
#define VK_KHR_SHADER_SUBGROUP_ROTATE_EXTENSION_NAME "VK_KHR_shader_subgroup_rotate"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_ROTATE_FEATURES_KHR ((VkStructureType)1000416000)
typedef struct VkPhysicalDeviceShaderSubgroupRotateFeaturesKHR {
    VkStructureType sType;
    void *pNext;
    VkBool32 shaderSubgroupRotate;
    VkBool32 shaderSubgroupRotateClustered;
} VkPhysicalDeviceShaderSubgroupRotateFeaturesKHR;
#endif

#ifndef VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME
#define VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME "VK_KHR_workgroup_memory_explicit_layout"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_FEATURES_KHR ((VkStructureType)1000336000)
typedef struct VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR {
    VkStructureType sType;
    void *pNext;
    VkBool32 workgroupMemoryExplicitLayout;
    VkBool32 workgroupMemoryExplicitLayoutScalarBlockLayout;
    VkBool32 workgroupMemoryExplicitLayout8BitAccess;
    VkBool32 workgroupMemoryExplicitLayout16BitAccess;
} VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR;
#endif

#ifndef VK_KHR_SHADER_QUAD_CONTROL_EXTENSION_NAME
#define VK_KHR_SHADER_QUAD_CONTROL_EXTENSION_NAME "VK_KHR_shader_quad_control"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_QUAD_CONTROL_FEATURES_KHR ((VkStructureType)1000235000)
typedef struct VkPhysicalDeviceShaderQuadControlFeaturesKHR {
    VkStructureType sType;
    void *pNext;
    VkBool32 shaderQuadControl;
} VkPhysicalDeviceShaderQuadControlFeaturesKHR;
#endif

#ifndef VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME
#define VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME "VK_EXT_attachment_feedback_loop_layout"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT ((VkStructureType)1000339000)
#define VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT ((VkImageLayout)1000339000)
#define VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT ((VkImageUsageFlags)0x00080000)
#define VK_PIPELINE_CREATE_COLOR_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT ((VkPipelineCreateFlags)0x02000000)
#define VK_DEPENDENCY_FEEDBACK_LOOP_BIT_EXT ((VkDependencyFlags)0x00000008)
typedef struct VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT {
    VkStructureType sType;
    void *pNext;
    VkBool32 attachmentFeedbackLoopLayout;
} VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT;
#endif

#ifndef VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME
#define VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME "VK_EXT_shader_stencil_export"
#endif

#ifndef VK_EXT_BORDER_COLOR_SWIZZLE_EXTENSION_NAME
#define VK_EXT_BORDER_COLOR_SWIZZLE_EXTENSION_NAME "VK_EXT_border_color_swizzle"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BORDER_COLOR_SWIZZLE_FEATURES_EXT ((VkStructureType)1000411000)
typedef struct VkPhysicalDeviceBorderColorSwizzleFeaturesEXT {
    VkStructureType sType;
    void *pNext;
    VkBool32 borderColorSwizzle;
    VkBool32 borderColorSwizzleFromImage;
} VkPhysicalDeviceBorderColorSwizzleFeaturesEXT;
#endif

#ifndef VK_EXT_DEPTH_CLAMP_CONTROL_EXTENSION_NAME
#define VK_EXT_DEPTH_CLAMP_CONTROL_EXTENSION_NAME "VK_EXT_depth_clamp_control"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLAMP_CONTROL_FEATURES_EXT ((VkStructureType)1000582000)
typedef struct VkPhysicalDeviceDepthClampControlFeaturesEXT {
    VkStructureType sType;
    void *pNext;
    VkBool32 depthClampControl;
} VkPhysicalDeviceDepthClampControlFeaturesEXT;
#endif

#ifndef VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME
#define VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME "VK_EXT_depth_clip_enable"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT ((VkStructureType)1000102000)
#define VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT ((VkStructureType)1000102001)
typedef VkFlags VkPipelineRasterizationDepthClipStateCreateFlagsEXT;
typedef struct VkPhysicalDeviceDepthClipEnableFeaturesEXT {
    VkStructureType sType;
    void *pNext;
    VkBool32 depthClipEnable;
} VkPhysicalDeviceDepthClipEnableFeaturesEXT;
typedef struct VkPipelineRasterizationDepthClipStateCreateInfoEXT {
    VkStructureType sType;
    const void *pNext;
    VkPipelineRasterizationDepthClipStateCreateFlagsEXT flags;
    VkBool32 depthClipEnable;
} VkPipelineRasterizationDepthClipStateCreateInfoEXT;
#endif

#ifndef VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME
#ifndef VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT
#define VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT ((VkDynamicState)1000455016)
#endif
typedef void (VKAPI_PTR *PFN_vkCmdSetDepthClipEnableEXT)(VkCommandBuffer commandBuffer,
                                                         VkBool32 depthClipEnable);
#endif

#ifndef VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME
#define VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME "VK_EXT_shader_image_atomic_int64"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT ((VkStructureType)1000234000)
typedef struct VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT {
    VkStructureType sType;
    void *pNext;
    VkBool32 shaderImageInt64Atomics;
    VkBool32 sparseImageInt64Atomics;
} VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT;
#endif

#ifndef VK_EXT_SHADER_REPLICATED_COMPOSITES_EXTENSION_NAME
#define VK_EXT_SHADER_REPLICATED_COMPOSITES_EXTENSION_NAME "VK_EXT_shader_replicated_composites"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_REPLICATED_COMPOSITES_FEATURES_EXT ((VkStructureType)1000564000)
typedef struct VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT {
    VkStructureType sType;
    void *pNext;
    VkBool32 shaderReplicatedComposites;
} VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT;
#endif

#ifndef VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME
#define VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME "VK_KHR_ray_tracing_maintenance1"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MAINTENANCE_1_FEATURES_KHR ((VkStructureType)1000386000)
typedef struct VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR {
    VkStructureType sType;
    void *pNext;
    VkBool32 rayTracingMaintenance1;
    VkBool32 rayTracingPipelineTraceRaysIndirect2;
} VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR;
#endif

#define GM_PIPECACHE_MAGIC        0x474D5043u /* 'GMPC' */
#define GM_PIPECACHE_VERSION      1u
#define GM_PIPECACHE_CAP_WS       (64u * 1024u * 1024u)
#define GM_PIPECACHE_CAP_APP      (256u * 1024u * 1024u)
#define GM_PIPECACHE_BATCH_TRIG   8u
#define GM_PIPECACHE_SLOW_NS      UINT64_C(500000000)
#define GM_PIPECACHE_DEBOUNCE_NS  UINT64_C(5000000000)

#define GM_BAR_SMALL_CAP_BYTES    (512ull << 20)
#define GM_BAR_FULL_MIN_BYTES     (512ull << 20)
#define GM_BAR_FULL_MAX_BYTES     (2048ull << 20)

#define GM_VK_RECOVERY_MAX_ATTEMPTS 3u
#define GM_VK_RECOVERY_WINDOW_NS    UINT64_C(300000000000) /* 5 min sliding window */

typedef struct {
    uint64_t stamps[GM_VK_RECOVERY_MAX_ATTEMPTS];
    uint32_t count;
} gm_vk_recovery_budget_t;

#define GM_VK_RECOVERY_PROBE_INTERVAL_NS UINT64_C(250000000) /* 250 ms between probes */

/* One fence per distinct queue. Only the holder of recovery_probe_busy touches this. */
typedef struct {
    VkFence  fence[3];
    uint32_t pending;    /* Bit i: fence[i] is submitted and not yet seen signaled. */
    uint32_t generation; /* quarantine_gen when the fences were submitted. */
    bool     complete;   /* Every distinct queue of that generation took its submission. */
    uint64_t last_ns;
} gm_vk_recovery_probe_t;

#define GM_T1_BUCKETS 8u

typedef struct {
    _Atomic uint64_t bucket_count[GM_T1_BUCKETS];
    _Atomic uint64_t total_count;
    _Atomic uint64_t total_ns;
    _Atomic uint64_t fb_valid;
    _Atomic uint64_t fb_cache_hit;
    _Atomic uint64_t fb_base_accel;
    _Atomic uint64_t fb_stage_ns;
} gm_t1_telemetry_t;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t vendor_id;
    uint32_t device_id;
    uint8_t  cache_uuid[VK_UUID_SIZE];
    uint32_t payload_len;
    uint32_t reserved;
    uint64_t fnv1a64;
} gm_pipecache_hdr_t;

typedef enum {
    GM_SHARED_VRAM_AUTO                = 0,
    GM_SHARED_VRAM_FORCE_OFF           = 1,
    GM_SHARED_VRAM_FORCE_ON            = 2,
    GM_SHARED_VRAM_GTT_PREFER_FALLBACK = 3,
    GM_SHARED_VRAM_GTT_ONLY            = 4,
} gm_shared_vram_mode_t;

typedef struct {
    bool                  full_bar;
    uint64_t              bar0_bytes;
    uint64_t              vram_bytes;
    uint64_t              vram_surf_cap;
    bool                  shared_vram_opt_in;
    gm_shared_vram_mode_t shared_vram_mode;
} gm_bar_policy_t;

typedef struct {
    bool buffer_device_address;
    bool descriptor_indexing;
    bool timeline_semaphore;
    bool scalar_block_layout;
    bool shader_int64;
    bool shader_float16;
    bool shader_int8;
    bool storage_buffer_16bit;
    bool storage_buffer_8bit;
    bool variable_pointers;
    bool maintenance4;
    bool subgroup_size_control;
    bool compute_full_subgroups;
    bool pipeline_cache_control;
    bool vulkan_memory_model;
    bool vulkan_memory_model_device_scope;
    bool shader_integer_dot_product;
    bool synchronization2;
    bool compute_derivatives_linear;
    bool compute_derivatives_quads;
    bool gpl;
    bool push_descriptor;
    bool external_memory_host;
    bool host_image_copy;
    bool unified_image_layouts;
    bool mesh_shader;
    bool accel_struct;
    bool ray_tracing_pipeline;
    bool ray_query;
    bool dgc_compute_ies;
    bool calibrated_timestamps;
    bool cooperative_matrix;
    bool cooperative_matrix_maintenance1;
    bool shader_bfloat16;
    bool shader_bfloat16_dot_product;
    bool shader_float8;
    bool shader_replicated_composites;
    bool garnet_swmmac;
    bool null_descriptor;
    bool extended_dynamic_state3;
    bool eds3_polygon_mode;
    bool eds3_depth_clamp_enable;
    bool eds3_depth_clip_enable;
    bool eds3_sample_locations_enable;
    bool eds3_logic_op_enable;
    bool eds3_sample_mask;
    bool eds3_provoking_vertex_mode;
    bool extended_dynamic_state2;
    bool eds2_logic_op;
    bool logic_op;
    bool provoking_vertex;
    bool provoking_vertex_last;
    bool custom_border_colors;
    bool custom_border_color_without_format;
    bool depth_bounds;
    bool fragment_shader_barycentric;
    bool draw_indirect_count;
    bool sampler_filter_minmax;
    bool uniform_buffer_standard_layout;
    bool dynamic_rendering;
    bool dynamic_rendering_local_read;
    bool shader_object;
    bool descriptor_buffer;
    bool pipeline_binary;
    bool shader_int16;
    bool zero_init_workgroup_memory;
    bool pipeline_robustness;
    bool robust_buffer_access2;
    bool robust_buffer_access_uab;
    bool robust_image_access2;
    bool atomic_int64_buffer;
    bool atomic_int64_shared;
    bool atomic_float;
    bool atomic_float_buffer;
    bool atomic_float_buffer_add;
    bool atomic_float_shared;
    bool atomic_float_shared_add;
    bool atomic_float_image;
    bool atomic_float_image_add;
    bool atomic_float2;
    bool atomic_float_buffer_minmax;
    bool atomic_float_shared_minmax;
    bool atomic_float_image_minmax;
    bool deferred_host_ops;
    bool pipeline_library;
    bool accel_indirect_build;
    bool accel_uab;
    bool ray_tracing_position_fetch;
    bool ray_tracing_maintenance1;
    bool ray_tracing_pipeline_trace_rays_indirect2;
    bool multi_level_ray_tracing;
    bool task_shader;
    bool frag_interlock;
    bool ordered_color_access;
    bool sample_locations;
    bool vertex_attribute_divisor;
    bool vertex_zero_divisor;
    bool image_drm_format_modifier;
    bool shader_split_barrier;
    bool memory_budget;
    bool maintenance5;
    bool a8_unorm_native;
    bool dgc;
    bool storage_image_ext_formats;
    bool storage_image_read_without_format;
    bool storage_image_write_without_format;
    bool fragment_stores_and_atomics;
    bool vertex_stores_and_atomics;
    bool tessellation;
    bool dual_src_blend;
    bool depth_clamp;
    bool fill_mode_non_solid;
    bool multi_draw_indirect;
    bool indirect_first_instance;
    bool sample_rate_shading;
    bool shader_resource_residency;
    bool sparse_binding;
    bool sparse_residency_buffer;
    bool sparse_residency_image_2d;
    bool sparse_residency_image_3d;
    bool sparse_residency_2_samples;
    bool sparse_residency_4_samples;
    bool sparse_residency_8_samples;
    bool sparse_residency_16_samples;
    bool sparse_residency_aliased;
    bool gpu_argument_tables;
    bool uniform_texel_buffers;
    bool storage_texel_buffers;
    bool non_uniform_sampled_images;
    bool non_uniform_storage_images;
    bool non_uniform_buffers;
    bool sampler_anisotropy;
    bool sampler_mirror_clamp;
    bool has_atomic_int64_ext;
    bool maintenance8;
    bool shader_maximal_reconvergence;
    bool shader_subgroup_uniform_control_flow;
    bool shader_fma_float32;
    bool shader_fma_float16;
    bool shader_subgroup_rotate;
    bool shader_subgroup_rotate_clustered;
    bool workgroup_memory_explicit_layout;
    bool shader_quad_control;
    bool attachment_feedback_loop_layout;
    bool shader_stencil_export;
    bool border_color_swizzle;
    bool border_color_swizzle_from_image;
    bool depth_clamp_control;
    bool depth_clip_enable;
    bool shader_float64;
    bool storage_io16;
    bool storage_push_constant16;
    bool storage_push_constant8;
    bool atomic_float16;
    bool image_int64_atomics;
} gm_vk_features_t;

typedef struct {
    gm_vk_dispatch_t     vk;
    gm_platform_ops_t    plat;
    gm_mutex_t           init_mu;       /* Rank 1 */
    gm_mutex_t           queue_mu;      /* Rank 2 */
    gm_mutex_t           compute_q_mu;  /* Rank 2 (independent compute queue) */
    gm_mutex_t           transfer_q_mu; /* Rank 2 (independent SDMA transfer queue) */

    bool                 ok;
    bool                 is_ws;
    unsigned             vulkan14_paths;
    uint32_t             vk_api_version;
    uint32_t             subgroup_size;
    uint32_t             min_subgroup_size;
    uint32_t             max_subgroup_size;

    VkInstance           inst;
    VkPhysicalDevice     pd;
    VkDevice             dev;
    VkQueue              gfx_q;
    uint32_t             gfx_qfi;
    VkQueue              compute_q;
    uint32_t             compute_qfi;
    bool                 async_compute_on;
    VkQueue              transfer_q;
    uint32_t             transfer_qfi;
    bool                 async_transfer_on;
    VkQueue              video_q[2];
    uint32_t             video_qfi[2];
    bool                 video_encode_rgb;
    VkPipelineCache      pc;

    VkPhysicalDeviceProperties        props;
    VkPhysicalDeviceMemoryProperties  mem_props;
    VkPhysicalDeviceDescriptorBufferPropertiesEXT desc_buf_props;
    VkPhysicalDeviceMeshShaderPropertiesEXT                 mesh_props;
    VkPhysicalDeviceAccelerationStructurePropertiesKHR      accel_props;
    VkPhysicalDeviceRayTracingPipelinePropertiesKHR         rt_pipeline_props;
    VkPhysicalDeviceDeviceGeneratedCommandsPropertiesEXT    dgc_props;
    uint32_t             gfx_timestamp_valid_bits;
    bool                 gfx_sparse_queue;
    uint32_t             max_compute_workgroup_subgroups;
    VkShaderStageFlags   required_subgroup_size_stages;
    VkSubgroupFeatureFlags subgroup_supported_ops;
    VkShaderStageFlags   coop_matrix_stages;
    uint32_t             max_per_set_descriptors;
    uint32_t             max_vertex_divisor;
    VkSampleCountFlags   sample_location_counts;
    gm_vk_features_t     feats;
    gm_bar_policy_t      bar;
    gm_t1_telemetry_t    t1;

    /* Additional dynamic-state & resolve procs (VUID-vkCmdDraw-None-086xx + late MSAA resolve). */
    PFN_vkCmdSetDepthBoundsTestEnable    cmd_set_depth_bounds_test_enable;
    PFN_vkCmdSetLineWidth                cmd_set_line_width;
    PFN_vkCmdSetSampleLocationsEnableEXT cmd_set_sample_locations_enable;
    PFN_vkCmdResolveImage                cmd_resolve_image;

    /* Device-level BAR0 host-image-copy write generation & per-queue GPU sync completion
     * (index 0 = graphics queue, index 1 = compute queue). */
    _Atomic uint64_t     hic_host_write_gen;
    _Atomic uint64_t     hic_host_synced_gen[2];

    /* Device-lost quarantine latch & bounded 5-minute sliding-window recovery gate (Rank infinity: atomic only). */
    _Atomic int             submit_fault; /* VkResult stored as int */
    _Atomic uint32_t        recovery_lock;
    gm_vk_recovery_budget_t recovery_budget;
    _Atomic uint32_t        quarantine_gen; /* Counts gm_vk_quarantine() calls. */
    _Atomic uint32_t        recovery_probe_busy;
    gm_vk_recovery_probe_t  recovery_probe;

    /* Async VkPipelineCache save coalescing state. */
    _Atomic int          save_pending;
    _Atomic uint32_t     compiles_since_save;
    _Atomic uint64_t     last_save_ns;
    char                 cache_path[512];
    char                 seed_path[512];
    bool                 disk_cache_enabled;
    uint32_t             cache_max_bytes;
} gm_vk_device_t;

typedef struct {
    uint64_t rebar_bar0_bytes; /* Explicit ReBAR,BAR0,CurrentMB << 20 (0 if absent) */
    uint64_t vram_total_bytes; /* Explicit VRAM,totalMB / VRAM,totalsize (0 if absent) */
    uint64_t caps_visible;     /* Garnet,MemoryCaps.visible fallback (0 if absent) */
    uint64_t caps_physical;    /* Garnet,MemoryCaps.physical fallback (0 if absent) */
} gm_bar0_probe_sample_t;

/* Resolve BAR0/VRAM sizes across service samples so explicit ReBAR,BAR0,CurrentMB always
 * beats a reserve-adjusted Garnet,MemoryCaps.visible fallback from another service. */
bool gm_vk_resolve_bar0_samples(const gm_bar0_probe_sample_t *samples,
                                size_t count,
                                uint64_t *out_bar0,
                                uint64_t *out_vram);

/* Derive Dual-BAR policy from IORegistry BAR0/VRAM discovery (fails closed to Small-BAR). */
gm_bar_policy_t gm_vk_derive_bar_policy(uint64_t bar0_bytes,
                                        uint64_t vram_bytes,
                                        bool shared_vram_env);

/* Compute CPU-visible device-local VRAM aperture bytes from Vulkan memory properties,
 * falling back to IORegistry BAR0 discovery when Vulkan exposes no split heap. */
uint64_t gm_vk_host_visible_vram_bytes(const gm_vk_device_t *d);

/* Scoped save/restore guard for MESA_SHADER_CACHE_* env vars set during VkDevice open
 * so loginwindow/WindowServer never leak Garnet-injected cache vars into child processes
 * while preserving any pre-existing user-supplied values. */
typedef struct {
    bool  modified[3];
    bool  had_prior[3];
    char *prior_val[3];
} gm_mesa_cache_env_guard_t;

void gm_mesa_cache_env_init(gm_mesa_cache_env_guard_t *g);
int  gm_mesa_cache_env_set(gm_mesa_cache_env_guard_t *g,
                           const gm_platform_ops_t *plat,
                           const char *key,
                           const char *val,
                           int overwrite);
void gm_mesa_cache_env_restore(gm_mesa_cache_env_guard_t *g,
                               const gm_platform_ops_t *plat);

/* Initialize Vulkan 1.3/1.4 device through injected dispatch table (RADV or Mock VkDevice). */
VkResult gm_vk_device_open(gm_vk_device_t *d,
                           const gm_vk_dispatch_t *vk_in,
                           const gm_platform_ops_t *plat_in,
                           bool is_ws);

/* Tear down device cleanly (flushing final synchronous pipeline cache save if enabled). */
void gm_vk_device_close(gm_vk_device_t *d);

/* Latch VK_ERROR_DEVICE_LOST quarantine; returns true if device is currently quarantined. */
GM_COLD void gm_vk_quarantine(gm_vk_device_t *d, VkResult fault);
bool gm_vk_is_quarantined(const gm_vk_device_t *d);
VkResult gm_vk_fault_code(const gm_vk_device_t *d);

/* Bounded non-sticky VK_ERROR_DEVICE_LOST recovery gate (5-minute sliding window).
 * Fails closed whenever kernel_healthy or clean_probe_ok is false, when the sliding-window
 * budget is exhausted, or on clock regression (now_ns < any recorded stamp). */
uint32_t gm_vk_recovery_budget_used(gm_vk_device_t *d, uint64_t now_ns);
bool gm_vk_recovery_allowed(gm_vk_device_t *d,
                            bool kernel_healthy,
                            bool clean_probe_ok,
                            uint64_t now_ns);
bool gm_vk_try_clear_quarantine(gm_vk_device_t *d,
                                bool kernel_healthy,
                                bool clean_probe_ok,
                                uint64_t now_ns);

/* Lift a DEVICE_LOST quarantine once the GPU has provably finished: an empty submission on every
 * queue must signal its fence, so nothing submitted before still runs. A VkDevice that the driver
 * itself reports lost fails the probe and stays quarantined, as does an unhealthy kernel. Waits up
 * to wait_ns, so call it off the render thread; a fence that times out is kept and polled again by
 * the next call. Returns true when the device accepts work again. */
bool gm_vk_try_recover(gm_vk_device_t *d, bool kernel_healthy, uint64_t now_ns, uint64_t wait_ns);

/* Pipeline cache framing: load/validate and Seatbelt-safe atomic save (non-fatal fsync). */
int gm_pipecache_load_blob(const gm_vk_device_t *d,
                           const char *path,
                           uint8_t **out_data,
                           size_t *out_len);

int gm_pipecache_save_blob(const gm_vk_device_t *d,
                           const char *path,
                           const uint8_t *data,
                           size_t len);

/* Request debounced async pipeline cache save after compile batch or slow compile. */
void gm_pipecache_note_compile(gm_vk_device_t *d, uint64_t elapsed_ns);
int  gm_pipecache_flush_sync(gm_vk_device_t *d);

/* T1 latency histogram & Vulkan 1.3 pipeline feedback recording. */
void gm_t1_record(gm_t1_telemetry_t *t1, uint64_t duration_ns,
                  const VkPipelineCreationFeedback *fb);
uint32_t gm_t1_bucket_for_ns(uint64_t duration_ns);

/* Helper: select Vulkan memory type index matching type_bits and required/preferred/avoid flags. */
int gm_vk_find_mem_type(const VkPhysicalDeviceMemoryProperties *mp,
                        uint32_t type_bits,
                        VkMemoryPropertyFlags required,
                        VkMemoryPropertyFlags preferred,
                        VkMemoryPropertyFlags avoid);

/* Host-image-copy BAR0 host-write -> GPU GL2/VMEM coherency helpers. */
uint64_t gm_vk_note_hic_host_write(gm_vk_device_t *d);
bool gm_vk_cmd_emit_hic_gl2_barrier(const gm_vk_device_t *d,
                                    VkCommandBuffer cmd,
                                    bool is_compute_queue);
bool gm_vk_cmd_sync_hic_host_writes(gm_vk_device_t *d,
                                    VkCommandBuffer cmd,
                                    bool is_compute_queue,
                                    uint64_t *out_synced_gen);
void gm_vk_complete_hic_host_sync(gm_vk_device_t *d,
                                  bool is_compute_queue,
                                  uint64_t synced_gen);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_VK_DEVICE_H */
