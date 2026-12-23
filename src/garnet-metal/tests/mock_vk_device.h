/*
 * mock_vk_device.h - Deterministic in-process Mock VkDevice harness for Linux
 * ASan+UBSan testing of GarnetMetal C core modules.
 *
 * Tracks every allocated and destroyed Vulkan handle to assert zero handle leaks
 * and zero double-frees/UAF on teardown, simulates DEVICE_LOCAL VRAM vs cached GTT
 * memory types, and provides fault injection for OOM, DEVICE_LOST, and
 * VK_PIPELINE_COMPILE_REQUIRED.
 */
#ifndef GARNET_METAL_TESTS_MOCK_VK_DEVICE_H
#define GARNET_METAL_TESTS_MOCK_VK_DEVICE_H

#include "core/gm_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MOCK_VK_MAX_HANDLES 4096u

typedef struct {
    uintptr_t handle;
    uint32_t  kind; /* 1=buf, 2=mem, 3=img, 4=pipe, 5=smp, 6=sem, 7=pc */
    uint64_t  size;
    void     *host_backing;
    bool      live;
} mock_vk_obj_t;

typedef struct {
    pthread_mutex_t mu;
    uintptr_t       next_handle;
    mock_vk_obj_t   objs[MOCK_VK_MAX_HANDLES];
    uint32_t        obj_count;

    /* Configurable hardware simulation & fault injection. */
    uint64_t        vram_heap_bytes;
    uint64_t        gtt_heap_bytes;
    uint64_t        bar0_bytes;
    bool            enable_all_v14_features;
    bool            disable_unified_layout_feat;
    bool            omit_deferred_host_ops;
    bool            omit_pipeline_library;
    bool            omit_a8_storage;
    bool            omit_storage_image_support;
    bool            omit_coop_matrix_maint1;
    bool            omit_bf16_dot_product;
    bool            omit_replicated_composites;
    bool            disable_replicated_composites_feat;
    bool            omit_rt_maint1;
    bool            disable_rt_maint1_feat;
    bool            omit_eds3_sample_locations;
    bool            omit_depth_clip_enable;
    bool            omit_eds3_depth_clip_enable;
    bool            expose_lazy_mem_type;
    bool            expose_video_queues;
    const char     *proc_name;
    bool            inject_device_lost;
    bool            inject_compile_required;
    bool            inject_incompatible_shader_binary;
    int             inject_oom_countdown; /* >0: fail allocateMemory when countdown hits 0 */
    int             inject_fsync_errno;   /* non-zero: mock fsync returns -1 with this errno */
    uint64_t        mock_clock_ns;

    /* Recorded telemetry for behavioral assertions. */
    uint32_t        submit_calls;
    uint32_t        copy_buf_calls;
    uint32_t        fill_buf_calls;
    uint32_t        barrier_calls;
    uint32_t        barrier2_calls;
    VkPipelineStageFlags2 last_barrier2_src_stage;
    VkAccessFlags2  last_barrier2_src_access;
    VkPipelineStageFlags2 last_barrier2_dst_stage;
    VkAccessFlags2  last_barrier2_dst_access;
    uint32_t        last_barrier2_mem_count;
    uint32_t        last_barrier2_buf_count;
    VkBuffer        last_barrier2_buf;
    VkDeviceSize    last_barrier2_buf_offset;
    VkDeviceSize    last_barrier2_buf_size;
    VkPipelineStageFlags2 last_barrier2_buf_src_stage;
    VkAccessFlags2  last_barrier2_buf_src_access;
    VkPipelineStageFlags2 last_barrier2_buf_dst_stage;
    VkAccessFlags2  last_barrier2_buf_dst_access;
    uint32_t        draw_calls;
    uint32_t        dispatch_calls;
    uint32_t        dispatch_indirect_calls;
    uint32_t        push_desc_calls;
    uint32_t        merge_cache_calls;
    uint32_t        last_image_had_mutable_fmt_list;
    VkImageUsageFlags  last_image_usage;
    VkImageCreateFlags last_image_flags;
    uint32_t        last_alloc_had_bda_flag;
    uint32_t        last_create_dev_had_core10_feats;
    uint32_t        last_bf16_dot_enabled;
    uint32_t        last_cm_maint1_enabled;
    uint32_t        last_rep_comp_enabled;
    uint32_t        last_rt_maint1_enabled;
    uint32_t        last_rt_trace_indirect2_enabled;
    uint32_t        last_depth_clip_enabled;
    uint32_t        last_eds3_depth_clip_enabled;
    uint32_t        last_enabled_ext_count;
    char            last_enabled_exts[96][64];
    uint32_t        unaligned_fill_errors;
    VkPipelineStageFlags last_barrier_dst_stage;
    VkSamplerCreateInfo  last_sampler_ci;
    bool                 last_sampler_has_custom_border;
    VkSamplerCustomBorderColorCreateInfoEXT last_sampler_custom_border;
    uint32_t        last_dispatch_grid[3];
    uint32_t        double_free_errors;
    uint32_t        bind_pipe_calls;

    /* Modern GFX12 extension call telemetry. */
    uint32_t        begin_rendering_calls;
    uint32_t        end_rendering_calls;
    uint32_t        local_read_loc_calls;
    uint32_t        local_read_inp_calls;
    uint32_t        last_local_read_color_cnt;
    uint32_t        last_local_read_locs[8];
    uint32_t        last_local_read_inps[8];
    uint32_t        create_shader_spirv_calls;
    uint32_t        create_shader_binary_calls;
    uint32_t        create_shader_linked_calls;
    uint32_t        bind_shaders_calls;
    uint32_t        last_bind_shader_count;
    uint32_t        eds3_polygon_mode_calls;
    uint32_t        eds3_depth_clamp_calls;
    uint32_t        eds3_depth_clip_calls;
    VkBool32        last_eds3_depth_clip_enable;
    uint32_t        eds3_blend_en_calls;
    uint32_t        eds3_blend_eq_calls;
    uint32_t        eds3_write_mask_calls;
    uint32_t        eds3_rast_samples_calls;
    uint32_t        eds3_sample_mask_calls;
    uint32_t        eds3_alpha_to_cov_calls;
    uint32_t        so_viewport_count_calls;
    uint32_t        so_scissor_count_calls;
    uint32_t        so_vertex_input_calls;
    uint32_t        last_so_vtx_binding_count;
    uint32_t        last_so_vtx_attr_count;
    VkVertexInputBindingDescription2EXT   last_so_vtx_bindings[8];
    VkVertexInputAttributeDescription2EXT last_so_vtx_attrs[8];
    uint32_t        so_rasterizer_discard_calls;
    uint32_t        so_depth_bias_enable_calls;
    uint32_t        so_depth_bounds_test_enable_calls;
    VkBool32        last_so_depth_bounds_test_enable;
    uint32_t        so_line_width_calls;
    float           last_so_line_width;
    uint32_t        so_sample_locations_enable_calls;
    VkBool32        last_so_sample_locations_enable;
    uint32_t        so_cull_mode_calls;
    uint32_t        so_front_face_calls;
    uint32_t        so_alpha_to_one_calls;
    uint32_t        so_logic_op_enable_calls;
    uint32_t        eds2_logic_op_calls;
    VkLogicOp       last_eds2_logic_op;
    uint32_t        eds3_provoking_vertex_calls;
    VkProvokingVertexModeEXT last_eds3_provoking_vertex_mode;
    uint32_t        unbind_shaders_calls;
    uint32_t        get_desc_calls;
    uint32_t        bind_desc_buf_calls;
    uint32_t        set_desc_offset_calls;
    VkDeviceAddress last_desc_buf_addrs[2];
    VkBufferUsageFlags last_desc_buf_usages[2];
    VkDeviceSize    last_desc_offsets[4];
    uint32_t        last_desc_buf_indices[4];
    uint32_t        last_desc_set_count;
    VkBufferUsageFlags last_buf_usage;
    const uint8_t  *mock_pipeline_binary;
    size_t          mock_pipeline_binary_len;
    bool            inject_pipeline_binary_fail;
    uint32_t        pipeline_binary_calls;

    /* Simulated environment overrides (key=value pairs). */
    char            env_keys_buf[16][64];
    char            env_vals_buf[16][512];
    const char     *env_keys[16];
    const char     *env_vals[16];
    uint32_t        env_count;
} mock_vk_state_t;

void mock_vk_init(mock_vk_state_t *st);
void mock_vk_destroy(mock_vk_state_t *st);
void mock_vk_set_env(mock_vk_state_t *st, const char *key, const char *val);
void mock_vk_unset_env(mock_vk_state_t *st, const char *key);
const char *mock_vk_get_env(const mock_vk_state_t *st, const char *key);
void mock_vk_fill_dispatch(gm_vk_dispatch_t *vk);
void mock_vk_fill_platform(mock_vk_state_t *st, gm_platform_ops_t *plat);
void mock_vk_bind_current(mock_vk_state_t *st);

uint32_t mock_vk_live_count(mock_vk_state_t *st, uint32_t kind); /* kind=0 -> all */
bool     mock_vk_assert_no_leaks(mock_vk_state_t *st);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_TESTS_MOCK_VK_DEVICE_H */
