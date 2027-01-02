/*
 * test-core-vk-device.c - Linux ASan+UBSan Mock-VkDevice suite for core/gm_vk_device.c:
 * Vulkan 1.3/1.4 & FSR 4.1 feature negotiation, Dual-BAR Small-BAR vs Full-BAR policy,
 * DEVICE_LOST quarantine latch, Seatbelt non-fatal fsync on VkPipelineCache save,
 * async coalesced save, T1 feedback telemetry, and WindowServer M4EX06 lock-out.
 */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "mock_vk_device.h"
#include "core/gm_vk_device.h"

static const char *g_last_service_class = NULL;
static uint32_t g_service_class_calls = 0u;
static void test_record_service_class(const char *cls) {
    g_last_service_class = cls;
    g_service_class_calls++;
}

static void test_feature_negotiation_and_ws_isolation(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    vk.radv_set_service_class = test_record_service_class;
    mock_vk_fill_platform(&mv, &plat);

    /* Ordinary app: Vulkan 1.4 + all 4 mandatory FSR 4.1 parity features enabled, GarnetAccelerator route. */
    g_last_service_class = NULL;
    g_service_class_calls = 0u;
    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(g_service_class_calls == 1u && g_last_service_class != NULL &&
           strcmp(g_last_service_class, "GarnetAccelerator") == 0);
    assert(dev.ok);
    assert(dev.vulkan14_paths != 0u);
    assert(dev.feats.vulkan_memory_model && dev.feats.vulkan_memory_model_device_scope);
    assert(dev.feats.shader_integer_dot_product);
    assert(dev.feats.synchronization2);
    assert(dev.feats.compute_derivatives_quads && dev.feats.compute_derivatives_linear);
    assert(dev.feats.pipeline_cache_control);
    assert(dev.feats.cooperative_matrix && dev.feats.garnet_swmmac);
    assert(dev.feats.cooperative_matrix_maintenance1);
    assert(dev.feats.shader_bfloat16 && dev.feats.shader_bfloat16_dot_product);
    assert(dev.feats.shader_replicated_composites);
    assert(dev.feats.ray_query && dev.feats.ray_tracing_pipeline);
    assert(dev.feats.ray_tracing_maintenance1 && dev.feats.ray_tracing_pipeline_trace_rays_indirect2);
    assert(mv.last_cm_maint1_enabled == 1u && mv.last_bf16_dot_enabled == 1u);
    assert(mv.last_rep_comp_enabled == 1u && mv.last_rt_maint1_enabled == 1u &&
           mv.last_rt_trace_indirect2_enabled == 1u);
    assert(dev.async_compute_on && dev.compute_qfi != dev.gfx_qfi);
    assert(dev.async_transfer_on && dev.transfer_qfi != dev.gfx_qfi);
    assert(dev.bar.full_bar && dev.bar.vram_surf_cap == (2048ull << 20));
    /* Default-ON non-WS paths: UIL, HIC (Full-BAR), DescBuf, ShaderObj, full EDS3 + VUID-086xx procs. */
    assert(!dev.is_ws);
    assert(dev.feats.unified_image_layouts);
    assert(dev.feats.host_image_copy);
    assert(dev.feats.descriptor_buffer);
    assert(dev.feats.shader_object);
    assert(dev.feats.extended_dynamic_state3);
    assert(dev.feats.depth_clip_enable && dev.feats.eds3_depth_clip_enable);
    assert(mv.last_depth_clip_enabled == 1u && mv.last_eds3_depth_clip_enabled == 1u);
    assert(dev.feats.eds3_sample_locations_enable);
    assert(dev.feats.depth_bounds);
    assert(dev.cmd_set_depth_bounds_test_enable != NULL);
    assert(dev.cmd_set_line_width != NULL);
    assert(dev.cmd_set_sample_locations_enable != NULL);
    assert(dev.cmd_resolve_image != NULL);
    assert(dev.vk.cmd_set_depth_clip_enable != NULL);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));

    /* WindowServer M4EX06: vulkan14_paths == 0, cooperative_matrix & swmmac disabled,
     * HIC / DescBuf / ShaderObj / full-EDS3 strictly OFF even if env overrides are set,
     * while preserving legacy EDS3 polygon-mode & depth-clamp and Mesa's GarnetDriver route. */
    mock_vk_set_env(&mv, "GARNET_HIC", "1");
    mock_vk_set_env(&mv, "GARNET_DESC_BUFFER", "1");
    mock_vk_set_env(&mv, "GARNET_SHADER_OBJECT", "1");
    mock_vk_set_env(&mv, "GARNET_UNIFIED_LAYOUT", "1");
    mock_vk_set_env(&mv, "GARNET_ASYNC_SDMA", "1");
    g_last_service_class = NULL;
    g_service_class_calls = 0u;
    gm_vk_device_t ws;
    assert(gm_vk_device_open(&ws, &vk, &plat, true) == VK_SUCCESS);
    assert(ws.is_ws);
    assert(!ws.async_transfer_on);
    assert(g_service_class_calls == 0u && g_last_service_class == NULL);
    assert(ws.vulkan14_paths == 0u);
    assert(!ws.feats.cooperative_matrix && !ws.feats.cooperative_matrix_maintenance1 && !ws.feats.garnet_swmmac);
    assert(!ws.feats.shader_bfloat16 && !ws.feats.shader_bfloat16_dot_product);
    assert(!ws.feats.shader_replicated_composites);
    assert(!ws.feats.ray_tracing_maintenance1 && !ws.feats.ray_tracing_pipeline_trace_rays_indirect2);
    assert(mv.last_cm_maint1_enabled == 0u && mv.last_bf16_dot_enabled == 0u);
    assert(mv.last_rep_comp_enabled == 0u && mv.last_rt_maint1_enabled == 0u &&
           mv.last_rt_trace_indirect2_enabled == 0u);
    assert(!ws.feats.mesh_shader && !ws.feats.accel_struct);
    assert(!ws.feats.unified_image_layouts);
    assert(!ws.feats.host_image_copy);
    assert(!ws.feats.descriptor_buffer);
    assert(!ws.feats.shader_object);
    assert(!ws.feats.extended_dynamic_state3);
    assert(!ws.feats.eds3_sample_locations_enable);
    assert(ws.feats.eds3_polygon_mode && ws.feats.eds3_depth_clamp_enable);
    assert(ws.feats.depth_clip_enable && ws.feats.eds3_depth_clip_enable);
    assert(ws.feats.logic_op && ws.feats.extended_dynamic_state2 && ws.feats.eds2_logic_op);
    assert(ws.feats.eds3_logic_op_enable && ws.feats.eds3_sample_mask &&
           ws.feats.eds3_provoking_vertex_mode);
    assert(ws.feats.provoking_vertex && ws.feats.provoking_vertex_last);
    assert(ws.feats.custom_border_colors && ws.feats.custom_border_color_without_format);
    assert(ws.vk.cmd_set_logic_op != NULL && ws.vk.cmd_set_provoking_vertex_mode != NULL);
    gm_vk_device_close(&ws);
    assert(mock_vk_assert_no_leaks(&mv));

    /* Small-BAR non-WS host must fail closed on HIC even with default/explicit env. */
    mv.bar0_bytes = 256ull << 20;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(!dev.bar.full_bar && !dev.feats.host_image_copy);
    gm_vk_device_close(&dev);
    mv.bar0_bytes = 16ull << 30;
    assert(mock_vk_assert_no_leaks(&mv));

    /* Explicit =0 / GARNET_NO_HIC=1 kill-switches disable HIC, DescBuf, ShaderObj, full EDS3. */
    mock_vk_set_env(&mv, "GARNET_HIC", "0");
    mock_vk_set_env(&mv, "GARNET_DESC_BUFFER", "0");
    mock_vk_set_env(&mv, "GARNET_SHADER_OBJECT", "0");
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(!dev.feats.host_image_copy);
    assert(!dev.feats.descriptor_buffer);
    assert(!dev.feats.shader_object);
    assert(!dev.feats.extended_dynamic_state3);
    assert(dev.feats.eds3_polygon_mode && dev.feats.eds3_depth_clamp_enable);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));

    mock_vk_set_env(&mv, "GARNET_HIC", "1");
    mock_vk_set_env(&mv, "GARNET_NO_HIC", "1");
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(!dev.feats.host_image_copy);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));

    /* Small-BAR fails closed to 512 MiB cap and refuses shared_vram_opt_in. */
    gm_bar_policy_t sb = gm_vk_derive_bar_policy(256ull << 20, 16ull << 30, true);
    assert(!sb.full_bar && sb.vram_surf_cap == (512ull << 20) && !sb.shared_vram_opt_in);
    gm_bar_policy_t sb1g = gm_vk_derive_bar_policy(1ull << 30, 8ull << 30, true);
    assert(!sb1g.full_bar);
    gm_bar_policy_t fb8 = gm_vk_derive_bar_policy(8ull << 30, 8ull << 30, true);
    assert(fb8.full_bar && fb8.vram_surf_cap == (1024ull << 20) && fb8.shared_vram_opt_in);
    /* Reserve-adjusted visible VRAM (~94% of physical, matching RADV >=90% rule) stays Full-BAR. */
    gm_bar_policy_t fb_res = gm_vk_derive_bar_policy(15384ull << 20, 16304ull << 20, false);
    assert(fb_res.full_bar && fb_res.shared_vram_mode == GM_SHARED_VRAM_AUTO);

    /* Sandboxed WebKit.GPU Seatbelt denial (query_bar0_bytes_fn fails -> bar0=0):
     * Full-BAR must be derived from Seatbelt-immune Vulkan mem_props host-visible VRAM. */
    mv.bar0_bytes = 0ull;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.bar.full_bar && dev.bar.shared_vram_mode == GM_SHARED_VRAM_AUTO);
    assert(dev.bar.bar0_bytes >= (1ull << 30));
    gm_vk_device_close(&dev);
    mv.bar0_bytes = 16ull << 30;
    assert(mock_vk_assert_no_leaks(&mv));

    mock_vk_destroy(&mv);
}

static void test_pipecache_seatbelt_fsync_and_quarantine(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    /* Verify defer_pipecache_load skips initial VkPipelineCache creation cleanly. */
    {
        gm_platform_ops_t dplat = plat;
        dplat.defer_pipecache_load = true;
        gm_vk_device_t ddev;
        assert(gm_vk_device_open(&ddev, &vk, &dplat, false) == VK_SUCCESS);
        assert(ddev.pc == VK_NULL_HANDLE);
        gm_vk_device_close(&ddev);
    }

    char tmpl[] = "/tmp/gm-pipecache-XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != NULL);
    snprintf(dev.cache_path, sizeof(dev.cache_path), "%s/cache.bin", dir);

    /* Simulate Seatbelt EPERM / EACCES / ENOTSUP on fsync: MUST be non-fatal! */
    const int sb_errs[3] = { EPERM, EACCES, ENOTSUP };
    const uint8_t payload[64] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    for (int i = 0; i < 3; ++i) {
        mv.inject_fsync_errno = sb_errs[i];
        assert(gm_pipecache_save_blob(&dev, dev.cache_path, payload, sizeof(payload)) == 0);
        uint8_t *loaded = NULL;
        size_t len = 0u;
        assert(gm_pipecache_load_blob(&dev, dev.cache_path, &loaded, &len) == 0);
        assert(len == sizeof(payload) && memcmp(loaded, payload, sizeof(payload)) == 0);
        free(loaded);
    }
    mv.inject_fsync_errno = 0;

    /* Async save coalescing after 8 compiles or >= 500ms slow compile. */
    dev.disk_cache_enabled = true;
    for (int i = 0; i < 7; ++i) gm_pipecache_note_compile(&dev, 1000000ull);
    assert(atomic_load(&dev.compiles_since_save) == 7u);
    gm_pipecache_note_compile(&dev, 1000000ull); /* 8th triggers flush */
    assert(atomic_load(&dev.compiles_since_save) == 0u);

    /* T1 histogram & Vulkan 1.3 pipeline creation feedback counters. */
    VkPipelineCreationFeedback fb = {
        .flags = VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT |
                 VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT,
        .duration = 42000ull,
    };
    gm_t1_record(&dev.t1, 42000ull, &fb);
    assert(atomic_load(&dev.t1.total_count) == 1ull);
    assert(atomic_load(&dev.t1.fb_cache_hit) == 1ull);
    assert(atomic_load(&dev.t1.bucket_count[0]) == 1ull);

    /* Quarantine latch on VK_ERROR_DEVICE_LOST. */
    assert(!gm_vk_is_quarantined(&dev));
    gm_vk_quarantine(&dev, VK_ERROR_DEVICE_LOST);
    assert(gm_vk_is_quarantined(&dev));
    assert(gm_vk_fault_code(&dev) == VK_ERROR_DEVICE_LOST);

    (void)unlink(dev.cache_path);
    (void)rmdir(dir);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static gm_vk_dispatch_t g_icd_backing;

static PFN_vkVoidFunction VKAPI_CALL strict_icd_gdpa(VkDevice dev, const char *name) {
    if (dev == VK_NULL_HANDLE || !name) return NULL;
#define RET_IF(sym, field) if (strcmp(name, (sym)) == 0) return (PFN_vkVoidFunction)g_icd_backing.field
    RET_IF("vkDestroyDevice", destroy_device);
    RET_IF("vkGetDeviceQueue", get_device_queue);
    RET_IF("vkDeviceWaitIdle", device_wait_idle);
    RET_IF("vkQueueSubmit", queue_submit);
    RET_IF("vkQueueWaitIdle", queue_wait_idle);
    RET_IF("vkCreatePipelineCache", create_pipeline_cache);
    RET_IF("vkDestroyPipelineCache", destroy_pipeline_cache);
    RET_IF("vkGetPipelineCacheData", get_pipeline_cache_data);
    RET_IF("vkCreateBuffer", create_buffer);
    RET_IF("vkDestroyBuffer", destroy_buffer);
    RET_IF("vkGetBufferDeviceAddress", get_buffer_device_address);
    RET_IF("vkCmdPushDescriptorSetKHR", cmd_push_descriptor_set);
    RET_IF("vkCmdPipelineBarrier2", cmd_pipeline_barrier2);
    RET_IF("vkCmdSetDepthClipEnableEXT", cmd_set_depth_clip_enable);
    RET_IF("vkCmdDispatch", cmd_dispatch);
    RET_IF("vkCmdDraw", cmd_draw);
#undef RET_IF
    return NULL;
}

static PFN_vkVoidFunction VKAPI_CALL strict_icd_gipa(VkInstance inst, const char *name) {
    if (!name) return NULL;
    /* Stage 1 (pre-instance): Vulkan ICD spec ONLY exposes global entry points. */
    if (inst == VK_NULL_HANDLE) {
        if (strcmp(name, "vkCreateInstance") == 0)
            return (PFN_vkVoidFunction)g_icd_backing.create_instance;
        return NULL;
    }
    /* Stage 2 (post-vkCreateInstance): instance + physical-device procs + vkGetDeviceProcAddr. */
#define RET_IF(sym, field) if (strcmp(name, (sym)) == 0) return (PFN_vkVoidFunction)g_icd_backing.field
    RET_IF("vkDestroyInstance", destroy_instance);
    RET_IF("vkEnumeratePhysicalDevices", enumerate_physical_devices);
    RET_IF("vkGetPhysicalDeviceProperties", get_pd_properties);
    RET_IF("vkGetPhysicalDeviceProperties2", get_pd_properties2);
    RET_IF("vkGetPhysicalDeviceFeatures", get_pd_features);
    RET_IF("vkGetPhysicalDeviceFeatures2", get_pd_features2);
    RET_IF("vkGetPhysicalDeviceMemoryProperties", get_pd_memory_properties);
    RET_IF("vkGetPhysicalDeviceQueueFamilyProperties", get_pd_queue_family_properties);
    RET_IF("vkEnumerateDeviceExtensionProperties", enumerate_device_ext_properties);
    RET_IF("vkGetPhysicalDeviceFormatProperties", get_pd_format_properties);
    RET_IF("vkGetPhysicalDeviceImageFormatProperties", get_pd_image_format_properties);
    RET_IF("vkCreateDevice", create_device);
    RET_IF("vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR", get_pd_coop_matrix_props);
#undef RET_IF
    if (strcmp(name, "vkGetDeviceProcAddr") == 0)
        return (PFN_vkVoidFunction)strict_icd_gdpa;
    return NULL;
}

static void test_three_stage_icd_proc_resolution(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_fill_dispatch(&g_icd_backing);
    gm_platform_ops_t plat;
    mock_vk_fill_platform(&mv, &plat);

    /* Supply ONLY get_instance_proc_addr — every other slot starts NULL. */
    gm_vk_dispatch_t vk;
    memset(&vk, 0, sizeof(vk));
    vk.get_instance_proc_addr = strict_icd_gipa;

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.ok);
    assert(dev.inst != VK_NULL_HANDLE);
    assert(dev.pd != VK_NULL_HANDLE);
    assert(dev.dev != VK_NULL_HANDLE);
    assert(dev.gfx_q != VK_NULL_HANDLE);
    assert(dev.pc != VK_NULL_HANDLE);
    assert(dev.vk.get_device_proc_addr == strict_icd_gdpa);
    assert(dev.vk.cmd_dispatch == g_icd_backing.cmd_dispatch);
    assert(dev.vk.cmd_draw == g_icd_backing.cmd_draw);
    assert(dev.vk.cmd_push_descriptor_set == g_icd_backing.cmd_push_descriptor_set);
    assert(dev.vk.cmd_set_depth_clip_enable == g_icd_backing.cmd_set_depth_clip_enable);
    assert(dev.vk.get_buffer_device_address == g_icd_backing.get_buffer_device_address);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static VKAPI_ATTR void VKAPI_CALL test_multiheap_pd_mem_props(VkPhysicalDevice pd,
                                                              VkPhysicalDeviceMemoryProperties *mp) {
    (void)pd;
    memset(mp, 0, sizeof(*mp));
    mp->memoryHeapCount = 3u;
    mp->memoryHeaps[0] = (VkMemoryHeap){ 256ull << 20, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT };
    mp->memoryHeaps[1] = (VkMemoryHeap){ (16ull << 30) - (256ull << 20), VK_MEMORY_HEAP_DEVICE_LOCAL_BIT };
    mp->memoryHeaps[2] = (VkMemoryHeap){ 32ull << 30, 0u };
    mp->memoryTypeCount = 3u;
    mp->memoryTypes[0] = (VkMemoryType){ VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 1u };
    mp->memoryTypes[1] = (VkMemoryType){
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0u
    };
    mp->memoryTypes[2] = (VkMemoryType){
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 2u
    };
}

static void test_v021_features_subgroups_and_multiheap_vram(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    /* 1. Verify Vk1.0 pEnabledFeatures, Vk1.2/ext features, subgroup props, and video queues. */
    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(mv.last_create_dev_had_core10_feats == 1);
    assert(dev.feats.storage_buffer_8bit);
    assert(dev.feats.descriptor_indexing);
    assert(dev.feats.extended_dynamic_state3);
    assert(dev.feats.eds3_polygon_mode);
    assert(dev.feats.eds3_depth_clamp_enable);
    assert(dev.feats.fragment_shader_barycentric);
    assert(dev.feats.draw_indirect_count);
    assert(dev.feats.sampler_filter_minmax);
    assert(dev.feats.uniform_buffer_standard_layout);
    assert(dev.subgroup_size == 32u);
    assert(dev.min_subgroup_size == 32u);
    assert(dev.max_subgroup_size == 64u);
    gm_vk_device_close(&dev);

    /* 2. Small-BAR fallback sums ALL DEVICE_LOCAL heaps (256M BAR0 + 15.75G non-vis VRAM = 16 GiB). */
    vk.get_pd_memory_properties = test_multiheap_pd_mem_props;
    plat.query_bar0_bytes_fn = NULL;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.bar.vram_bytes == (16ull << 30));
    assert(!dev.bar.full_bar);
    gm_vk_device_close(&dev);

    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static bool mock_enabled_ext(const mock_vk_state_t *mv, const char *name) {
    for (uint32_t i = 0u; i < mv->last_enabled_ext_count; ++i) {
        if (strcmp(mv->last_enabled_exts[i], name) == 0) return true;
    }
    return false;
}

static void test_restored_extensions_and_spec_dependencies(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    /* Full device open enables mandatory deps + all 12 restored extensions with no duplicates. */
    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    static const char *const k_required[] = {
        VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
        VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME,
        VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME,
        VK_EXT_SHADER_ATOMIC_FLOAT_2_EXTENSION_NAME,
        VK_KHR_RAY_TRACING_POSITION_FETCH_EXTENSION_NAME,
        VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME,
        VK_EXT_SHADER_REPLICATED_COMPOSITES_EXTENSION_NAME,
        VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME,
        VK_EXT_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_EXTENSION_NAME,
        VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME,
        VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME,
        VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME,
        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
        VK_EXT_SHADER_SPLIT_BARRIER_EXTENSION_NAME,
        VK_EXT_MEMORY_BUDGET_EXTENSION_NAME,
        VK_KHR_MAINTENANCE_5_EXTENSION_NAME,
        VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME,
    };
    for (size_t i = 0u; i < sizeof(k_required) / sizeof(k_required[0]); ++i) {
        assert(mock_enabled_ext(&mv, k_required[i]));
    }
    for (uint32_t i = 0u; i < mv.last_enabled_ext_count; ++i) {
        for (uint32_t j = i + 1u; j < mv.last_enabled_ext_count; ++j) {
            assert(strcmp(mv.last_enabled_exts[i], mv.last_enabled_exts[j]) != 0);
        }
    }
    assert(dev.feats.deferred_host_ops && dev.feats.pipeline_library);
    assert(dev.feats.zero_init_workgroup_memory && dev.feats.shader_int16);
    assert(dev.feats.robust_buffer_access2 && dev.feats.robust_image_access2);
    assert(dev.feats.pipeline_robustness && dev.feats.shader_split_barrier);
    assert(dev.feats.atomic_float && dev.feats.atomic_float2);
    assert(dev.feats.atomic_int64_buffer && dev.feats.atomic_int64_shared);
    assert(dev.feats.frag_interlock && dev.feats.ordered_color_access);
    assert(dev.feats.ray_tracing_position_fetch && dev.feats.multi_level_ray_tracing);
    assert(dev.feats.dgc && dev.feats.dgc_compute_ies && dev.dgc_props.maxIndirectSequenceCount == 65536u);
    assert(dev.feats.gpu_argument_tables && dev.max_per_set_descriptors == 1000000u);
    assert(dev.feats.tessellation && dev.feats.dual_src_blend && dev.feats.multi_draw_indirect);
    assert(dev.feats.maintenance5 && dev.feats.a8_unorm_native);
    assert(dev.feats.depth_clip_enable && dev.feats.eds3_depth_clip_enable);
    gm_vk_device_close(&dev);

    /* Without VK_FORMAT_A8_UNORM_KHR optimal storage support, a8_unorm_native must stay false. */
    mv.omit_a8_storage = true;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.feats.maintenance5 && !dev.feats.a8_unorm_native);
    gm_vk_device_close(&dev);
    mv.omit_a8_storage = false;

    /* Omitting VK_KHR_deferred_host_operations must gate off accel_struct and ray tracing. */
    mv.omit_deferred_host_ops = true;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(!dev.feats.deferred_host_ops && !dev.feats.accel_struct);
    assert(!dev.feats.ray_query && !dev.feats.ray_tracing_pipeline);
    assert(!dev.feats.ray_tracing_maintenance1 && !dev.feats.ray_tracing_pipeline_trace_rays_indirect2);
    assert(mv.last_rt_maint1_enabled == 0u && mv.last_rt_trace_indirect2_enabled == 0u);
    assert(!mock_enabled_ext(&mv, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME));
    assert(!mock_enabled_ext(&mv, VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME));
    gm_vk_device_close(&dev);
    mv.omit_deferred_host_ops = false;

    /* Omitting VK_KHR_pipeline_library must gate off GPL, ray_tracing_pipeline, and
     * rayTracingPipelineTraceRaysIndirect2 while keeping ray_query + rayTracingMaintenance1 active. */
    mv.omit_pipeline_library = true;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(!dev.feats.pipeline_library && !dev.feats.gpl && !dev.feats.ray_tracing_pipeline);
    assert(dev.feats.ray_query && dev.feats.ray_tracing_maintenance1);
    assert(!dev.feats.ray_tracing_pipeline_trace_rays_indirect2);
    assert(mv.last_rt_maint1_enabled == 1u && mv.last_rt_trace_indirect2_enabled == 0u);
    assert(!mock_enabled_ext(&mv, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME));
    assert(!mock_enabled_ext(&mv, VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME));
    assert(mock_enabled_ext(&mv, VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME));
    gm_vk_device_close(&dev);
    mv.omit_pipeline_library = false;

    /* Omitting VK_EXT_cooperative_matrix_maintenance1 or shaderBFloat16DotProduct falls back cleanly. */
    mv.omit_coop_matrix_maint1 = true;
    mv.omit_bf16_dot_product = true;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.feats.cooperative_matrix && !dev.feats.cooperative_matrix_maintenance1);
    assert(dev.feats.shader_bfloat16 && !dev.feats.shader_bfloat16_dot_product);
    assert(mv.last_cm_maint1_enabled == 0u && mv.last_bf16_dot_enabled == 0u);
    assert(!mock_enabled_ext(&mv, VK_EXT_COOPERATIVE_MATRIX_MAINTENANCE_1_EXTENSION_NAME));
    gm_vk_device_close(&dev);
    mv.omit_coop_matrix_maint1 = false;
    mv.omit_bf16_dot_product = false;

    /* Omitting VK_EXT_shader_replicated_composites or VK_KHR_ray_tracing_maintenance1 rolls back cleanly. */
    mv.omit_replicated_composites = true;
    mv.omit_rt_maint1 = true;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.feats.cooperative_matrix && dev.feats.ray_query && dev.feats.ray_tracing_pipeline);
    assert(!dev.feats.shader_replicated_composites);
    assert(!dev.feats.ray_tracing_maintenance1 && !dev.feats.ray_tracing_pipeline_trace_rays_indirect2);
    assert(mv.last_rep_comp_enabled == 0u && mv.last_rt_maint1_enabled == 0u &&
           mv.last_rt_trace_indirect2_enabled == 0u);
    assert(!mock_enabled_ext(&mv, VK_EXT_SHADER_REPLICATED_COMPOSITES_EXTENSION_NAME));
    assert(!mock_enabled_ext(&mv, VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME));
    gm_vk_device_close(&dev);
    mv.omit_replicated_composites = false;
    mv.omit_rt_maint1 = false;

    /* Advertised extension with VK_FALSE feature bit must also fail closed without enabling the extension. */
    mv.disable_replicated_composites_feat = true;
    mv.disable_rt_maint1_feat = true;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(!dev.feats.shader_replicated_composites);
    assert(!dev.feats.ray_tracing_maintenance1 && !dev.feats.ray_tracing_pipeline_trace_rays_indirect2);
    assert(mv.last_rep_comp_enabled == 0u && mv.last_rt_maint1_enabled == 0u &&
           mv.last_rt_trace_indirect2_enabled == 0u);
    assert(!mock_enabled_ext(&mv, VK_EXT_SHADER_REPLICATED_COMPOSITES_EXTENSION_NAME));
    assert(!mock_enabled_ext(&mv, VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME));
    gm_vk_device_close(&dev);
    mv.disable_replicated_composites_feat = false;
    mv.disable_rt_maint1_feat = false;

    /* Hosts without VK_EXT_depth_clip_enable keep full EDS3 enabled and skip the dynamic clip state. */
    mv.omit_depth_clip_enable = true;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(!dev.feats.depth_clip_enable && !dev.feats.eds3_depth_clip_enable);
    assert(dev.feats.extended_dynamic_state3);
    assert(!mock_enabled_ext(&mv, VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME));
    gm_vk_device_close(&dev);
    mv.omit_depth_clip_enable = false;

    /* The static depth-clip feature can still exist when EDS3 dynamic depth clip is unavailable. */
    mv.omit_eds3_depth_clip_enable = true;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.feats.depth_clip_enable && !dev.feats.eds3_depth_clip_enable);
    assert(dev.feats.extended_dynamic_state3);
    gm_vk_device_close(&dev);
    mv.omit_eds3_depth_clip_enable = false;

    /* WindowServer and GARNET_NO_ASYNC_COMPUTE=1 must disable async_compute_on and pin compute_qfi == gfx_qfi. */
    assert(gm_vk_device_open(&dev, &vk, &plat, true) == VK_SUCCESS);
    assert(!dev.async_compute_on && dev.compute_qfi == dev.gfx_qfi);
    gm_vk_device_close(&dev);

    mock_vk_set_env(&mv, "GARNET_NO_ASYNC_COMPUTE", "1");
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(!dev.async_compute_on && dev.compute_qfi == dev.gfx_qfi);
    gm_vk_device_close(&dev);

    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_bar0_sample_resolution_prefers_rebar_property(void) {
    uint64_t bar0 = 0ull, vram = 0ull;

    /* GarnetAccelerator (lacking ReBAR,BAR0,CurrentMB, reporting reserve-adjusted MemoryCaps.visible
     * < physical) followed by GarnetDriver (publishing ReBAR,BAR0,CurrentMB = 16384 MiB):
     * explicit ReBAR,BAR0,CurrentMB must win so Full-BAR & GM_SHARED_VRAM_AUTO stay enabled. */
    const gm_bar0_probe_sample_t accel_first[2] = {
        { .rebar_bar0_bytes = 0ull, .vram_total_bytes = 0ull,
          .caps_visible = 15384ull << 20, .caps_physical = 16304ull << 20 },
        { .rebar_bar0_bytes = 16384ull << 20, .vram_total_bytes = 16384ull << 20,
          .caps_visible = 0ull, .caps_physical = 0ull },
    };
    assert(gm_vk_resolve_bar0_samples(accel_first, 2u, &bar0, &vram));
    assert(bar0 == (16384ull << 20) && vram == (16384ull << 20));
    gm_bar_policy_t fb = gm_vk_derive_bar_policy(bar0, vram, false);
    assert(fb.full_bar && fb.shared_vram_mode == GM_SHARED_VRAM_AUTO);

    /* GarnetDriver first with ReBAR,BAR0,CurrentMB and MemoryCaps.physical fallback. */
    const gm_bar0_probe_sample_t drv_first[1] = {
        { .rebar_bar0_bytes = 16384ull << 20, .vram_total_bytes = 0ull,
          .caps_visible = 15384ull << 20, .caps_physical = 16304ull << 20 },
    };
    assert(gm_vk_resolve_bar0_samples(drv_first, 1u, &bar0, &vram));
    assert(bar0 == (16384ull << 20) && vram == (16304ull << 20));
    fb = gm_vk_derive_bar_policy(bar0, vram, false);
    assert(fb.full_bar && fb.shared_vram_mode == GM_SHARED_VRAM_AUTO);

    /* Reserve-adjusted caps_visible (~94% of caps_physical, >=90% RADV threshold) stays Full-BAR,
     * while partial BAR (e.g. 8 GiB / 16 GiB) still fails closed to Small-BAR. */
    const gm_bar0_probe_sample_t caps_only[1] = {
        { .rebar_bar0_bytes = 0ull, .vram_total_bytes = 0ull,
          .caps_visible = 15384ull << 20, .caps_physical = 16304ull << 20 },
    };
    assert(gm_vk_resolve_bar0_samples(caps_only, 1u, &bar0, &vram));
    assert(bar0 == (15384ull << 20) && vram == (16304ull << 20));
    gm_bar_policy_t fb_caps = gm_vk_derive_bar_policy(bar0, vram, true);
    assert(fb_caps.full_bar && fb_caps.shared_vram_mode == GM_SHARED_VRAM_FORCE_ON && fb_caps.shared_vram_opt_in);
    gm_bar_policy_t sb = gm_vk_derive_bar_policy(8192ull << 20, 16304ull << 20, true);
    assert(!sb.full_bar && sb.shared_vram_mode == GM_SHARED_VRAM_FORCE_OFF && !sb.shared_vram_opt_in);

    /* True Small-BAR (256 MiB ReBAR) fails closed regardless of service order. */
    const gm_bar0_probe_sample_t small_bar[1] = {
        { .rebar_bar0_bytes = 256ull << 20, .vram_total_bytes = 16384ull << 20,
          .caps_visible = 256ull << 20, .caps_physical = 16304ull << 20 },
    };
    assert(gm_vk_resolve_bar0_samples(small_bar, 1u, &bar0, &vram));
    sb = gm_vk_derive_bar_policy(bar0, vram, true);
    assert(!sb.full_bar && sb.shared_vram_mode == GM_SHARED_VRAM_FORCE_OFF);

    assert(!gm_vk_resolve_bar0_samples(NULL, 0u, &bar0, &vram));
}

static void test_hic_host_write_gl2_sync_tracking(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.feats.host_image_copy && dev.feats.synchronization2);

    VkCommandBuffer gfx_cb1 = (VkCommandBuffer)(uintptr_t)0xC001u;
    VkCommandBuffer gfx_cb2 = (VkCommandBuffer)(uintptr_t)0xC002u;
    VkCommandBuffer cmp_cb1 = (VkCommandBuffer)(uintptr_t)0xC003u;
    uint64_t gen = 0ull;

    /* 1. Fast path: zero barriers when no HIC host writes have occurred. */
    assert(!gm_vk_cmd_sync_hic_host_writes(&dev, gfx_cb1, false, &gen));
    assert(gen == 0ull && mv.barrier2_calls == 0u && mv.barrier_calls == 0u);

    /* 2. Note HIC BAR0 host write -> graphics CB1 emits global HOST|TRANSFER -> ALL_COMMANDS barrier2. */
    assert(gm_vk_note_hic_host_write(&dev) == 1ull);
    assert(gm_vk_cmd_sync_hic_host_writes(&dev, gfx_cb1, false, &gen));
    assert(gen == 1ull && mv.barrier2_calls == 1u && mv.last_barrier2_mem_count == 1u);
    assert((mv.last_barrier2_src_stage & (VK_PIPELINE_STAGE_2_HOST_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT)) ==
           (VK_PIPELINE_STAGE_2_HOST_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT));
    assert((mv.last_barrier2_src_access & (VK_ACCESS_2_HOST_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT)) ==
           (VK_ACCESS_2_HOST_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT));
    assert(mv.last_barrier2_dst_stage == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);

    /* 3. Before CB1 completes on GPU, concurrent graphics CB2 MUST still emit its own barrier! */
    uint64_t gen2 = 0ull;
    assert(gm_vk_cmd_sync_hic_host_writes(&dev, gfx_cb2, false, &gen2));
    assert(gen2 == 1ull && mv.barrier2_calls == 2u);

    /* 4. Compute queue CB emits strictly compute/transfer-legal stages and tracks completion independently. */
    uint64_t cmp_gen = 0ull;
    assert(gm_vk_cmd_sync_hic_host_writes(&dev, cmp_cb1, true, &cmp_gen));
    assert(cmp_gen == 1ull && mv.barrier2_calls == 3u);
    assert(mv.last_barrier2_dst_stage == (VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT));

    /* Completing compute sync MUST NOT suppress graphics queue sync (per-queue L0 isolation). */
    gm_vk_complete_hic_host_sync(&dev, true, cmp_gen);
    assert(!gm_vk_cmd_sync_hic_host_writes(&dev, cmp_cb1, true, &cmp_gen));
    assert(mv.barrier2_calls == 3u);
    assert(gm_vk_cmd_sync_hic_host_writes(&dev, gfx_cb2, false, &gen2));
    assert(mv.barrier2_calls == 4u);

    /* Completing graphics sync suppresses redundant graphics barriers until next HIC host write. */
    gm_vk_complete_hic_host_sync(&dev, false, gen);
    assert(!gm_vk_cmd_sync_hic_host_writes(&dev, gfx_cb2, false, &gen2));
    assert(mv.barrier2_calls == 4u);

    /* 5. Subsequent HIC write + fallback to vkCmdPipelineBarrier when sync2 proc is absent. */
    assert(gm_vk_note_hic_host_write(&dev) == 2ull);
    PFN_vkCmdPipelineBarrier2 saved_b2 = dev.vk.cmd_pipeline_barrier2;
    dev.vk.cmd_pipeline_barrier2 = NULL;
    assert(gm_vk_cmd_sync_hic_host_writes(&dev, gfx_cb1, false, &gen));
    assert(gen == 2ull && mv.barrier_calls == 1u);
    assert(mv.last_barrier_dst_stage == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    assert(gm_vk_cmd_sync_hic_host_writes(&dev, cmp_cb1, true, &cmp_gen));
    assert(cmp_gen == 2ull && mv.barrier_calls == 2u);
    assert(mv.last_barrier_dst_stage == (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT));
    dev.vk.cmd_pipeline_barrier2 = saved_b2;

    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static int fake_sandbox_deny_var_tmp_seed(void *ctx, const char *op, const char *path) {
    (void)ctx;
    if (op && strcmp(op, "file-read-data") == 0 &&
        path && strcmp(path, "/private/var/tmp/garnet-pipecache.bin") == 0) {
        return 1;
    }
    return 0;
}

static void test_sandboxed_pipecache_seed_skip(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    /* Unsandboxed process retains read-only /private/var/tmp/garnet-pipecache.bin seed path. */
    gm_vk_device_t dev_open;
    assert(gm_vk_device_open(&dev_open, &vk, &plat, false) == VK_SUCCESS);
    assert(strcmp(dev_open.seed_path, "/private/var/tmp/garnet-pipecache.bin") == 0);
    gm_vk_device_close(&dev_open);

    /* Sandboxed process where Seatbelt denies file-read-data clears seed_path cleanly. */
    plat.sandbox_check_fn = fake_sandbox_deny_var_tmp_seed;
    gm_vk_device_t dev_sb;
    assert(gm_vk_device_open(&dev_sb, &vk, &plat, false) == VK_SUCCESS);
    assert(dev_sb.seed_path[0] == '\0');
    gm_vk_device_close(&dev_sb);

    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static mock_vk_state_t *g_env_obs_mv = NULL;
static PFN_vkCreateInstance g_env_obs_next_create_instance = NULL;
static char g_seen_mesa_disable[64];
static char g_seen_mesa_dir[256];
static bool g_env_obs_fail_instance = false;

static VKAPI_ATTR VkResult VKAPI_CALL observe_env_create_instance(
    const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *ac, VkInstance *out) {
    const char *dis = g_env_obs_mv ? mock_vk_get_env(g_env_obs_mv, "MESA_SHADER_CACHE_DISABLE") : NULL;
    const char *dir = g_env_obs_mv ? mock_vk_get_env(g_env_obs_mv, "MESA_SHADER_CACHE_DIR") : NULL;
    snprintf(g_seen_mesa_disable, sizeof(g_seen_mesa_disable), "%s", dis ? dis : "<unset>");
    snprintf(g_seen_mesa_dir, sizeof(g_seen_mesa_dir), "%s", dir ? dir : "<unset>");
    if (g_env_obs_fail_instance) return VK_ERROR_INITIALIZATION_FAILED;
    return g_env_obs_next_create_instance(ci, ac, out);
}

static int fake_user_cache_dir(void *ctx, char *buf, size_t cap) {
    (void)ctx;
    snprintf(buf, cap, "/tmp/garnet-test-cache");
    return 0;
}

static void test_mesa_shader_cache_env_restore(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);
    plat.user_cache_dir_fn = fake_user_cache_dir;

    g_env_obs_mv = &mv;
    g_env_obs_next_create_instance = vk.create_instance;
    vk.create_instance = observe_env_create_instance;

    /* 1. Garnet-set MESA_SHADER_CACHE_DIR is visible during vkCreateInstance and unset after open. */
    g_env_obs_fail_instance = false;
    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(strcmp(g_seen_mesa_dir, "/tmp/garnet-test-cache/org.garnet.radv-cache") == 0);
    assert(mock_vk_get_env(&mv, "MESA_SHADER_CACHE_DIR") == NULL);
    assert(mock_vk_get_env(&mv, "MESA_SHADER_CACHE_DISABLE") == NULL);
    gm_vk_device_close(&dev);

    /* 2. GARNET_NO_DISK_CACHE sets MESA_SHADER_CACHE_DISABLE=true during open and unsets on exit. */
    mock_vk_set_env(&mv, "GARNET_NO_DISK_CACHE", "1");
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(strcmp(g_seen_mesa_disable, "true") == 0);
    assert(mock_vk_get_env(&mv, "MESA_SHADER_CACHE_DISABLE") == NULL);
    gm_vk_device_close(&dev);

    /* 3. Error path during vkCreateInstance still restores prior user-supplied values. */
    mock_vk_set_env(&mv, "MESA_SHADER_CACHE_DISABLE", "false");
    mock_vk_set_env(&mv, "MESA_SHADER_CACHE_DIR", "/user/custom-radv");
    g_env_obs_fail_instance = true;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_ERROR_INITIALIZATION_FAILED);
    assert(strcmp(g_seen_mesa_disable, "true") == 0);
    assert(strcmp(mock_vk_get_env(&mv, "MESA_SHADER_CACHE_DISABLE"), "false") == 0);
    assert(strcmp(mock_vk_get_env(&mv, "MESA_SHADER_CACHE_DIR"), "/user/custom-radv") == 0);

    /* 4. Pre-existing user MESA_SHADER_CACHE_DIR is never clobbered on disk-cache open. */
    mock_vk_unset_env(&mv, "GARNET_NO_DISK_CACHE");
    g_env_obs_fail_instance = false;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(strcmp(g_seen_mesa_dir, "/user/custom-radv") == 0);
    assert(strcmp(mock_vk_get_env(&mv, "MESA_SHADER_CACHE_DIR"), "/user/custom-radv") == 0);
    assert(strcmp(mock_vk_get_env(&mv, "MESA_SHADER_CACHE_DISABLE"), "false") == 0);
    gm_vk_device_close(&dev);

    /* 5. Direct guard test covering all 3 vars: overwrite+restore user var, unset Garnet-only vars. */
    mock_vk_unset_env(&mv, "MESA_SHADER_CACHE_DISABLE");
    mock_vk_unset_env(&mv, "MESA_SHADER_CACHE_MAX_SIZE");
    mock_vk_set_env(&mv, "MESA_SHADER_CACHE_DIR", "/user/keep");
    gm_mesa_cache_env_guard_t guard;
    gm_mesa_cache_env_init(&guard);
    assert(gm_mesa_cache_env_set(&guard, &plat, "MESA_SHADER_CACHE_DISABLE", "false", 0) == 0);
    assert(gm_mesa_cache_env_set(&guard, &plat, "MESA_SHADER_CACHE_DIR", "/garnet/tmp", 1) == 0);
    assert(gm_mesa_cache_env_set(&guard, &plat, "MESA_SHADER_CACHE_MAX_SIZE", "512M", 0) == 0);
    assert(strcmp(mock_vk_get_env(&mv, "MESA_SHADER_CACHE_DISABLE"), "false") == 0);
    assert(strcmp(mock_vk_get_env(&mv, "MESA_SHADER_CACHE_DIR"), "/garnet/tmp") == 0);
    assert(strcmp(mock_vk_get_env(&mv, "MESA_SHADER_CACHE_MAX_SIZE"), "512M") == 0);
    gm_mesa_cache_env_restore(&guard, &plat);
    assert(mock_vk_get_env(&mv, "MESA_SHADER_CACHE_DISABLE") == NULL);
    assert(strcmp(mock_vk_get_env(&mv, "MESA_SHADER_CACHE_DIR"), "/user/keep") == 0);
    assert(mock_vk_get_env(&mv, "MESA_SHADER_CACHE_MAX_SIZE") == NULL);

    g_env_obs_mv = NULL;
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static bool mv_has_enabled_ext(const mock_vk_state_t *mv, const char *name) {
    for (uint32_t i = 0u; i < mv->last_enabled_ext_count; ++i) {
        if (strcmp(mv->last_enabled_exts[i], name) == 0) return true;
    }
    return false;
}

static void test_video_queue_gating_and_wine_optout(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mv.expose_video_queues = true;
    mv.proc_name = "Safari";
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    /* Ordinary non-WS app receives shared VCN decode/encode queues and VK_KHR_video_queue. */
    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.video_q[0] != VK_NULL_HANDLE && dev.video_qfi[0] != UINT32_MAX);
    assert(dev.video_q[1] != VK_NULL_HANDLE && dev.video_qfi[1] != UINT32_MAX);
    assert(mv_has_enabled_ext(&mv, VK_KHR_VIDEO_QUEUE_EXTENSION_NAME));
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));

    /* GARNET_NO_VT=1 disables VK_KHR_video_* extensions and VCN queue creation. */
    mock_vk_set_env(&mv, "GARNET_NO_VT", "1");
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.video_q[0] == VK_NULL_HANDLE && dev.video_q[1] == VK_NULL_HANDLE);
    assert(!mv_has_enabled_ext(&mv, VK_KHR_VIDEO_QUEUE_EXTENSION_NAME));
    gm_vk_device_close(&dev);
    mock_vk_unset_env(&mv, "GARNET_NO_VT");

    /* GARNET_VT=0 disables VK_KHR_video_* and VCN queues symmetrically with GARNET_NO_VT=1. */
    mock_vk_set_env(&mv, "GARNET_VT", "0");
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.video_q[0] == VK_NULL_HANDLE && dev.video_q[1] == VK_NULL_HANDLE);
    assert(!mv_has_enabled_ext(&mv, VK_KHR_VIDEO_QUEUE_EXTENSION_NAME));
    gm_vk_device_close(&dev);

    /* Wine/CrossOver host executables skip VCN queues and video bridge even with GARNET_VT=1. */
    mock_vk_set_env(&mv, "GARNET_VT", "1");
    static const char *const k_wine_procs[] = {
        "wineloader",
        "wineloader64",
        "wine64-preloader",
        "wine-preloader",
        "wine64",
        "wine",
        "wineserver",
        "/Applications/CrossOver.app/Contents/SharedSupport/CrossOver/bin/wineloader",
    };
    for (size_t i = 0u; i < sizeof(k_wine_procs) / sizeof(k_wine_procs[0]); ++i) {
        mv.proc_name = k_wine_procs[i];
        assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
        assert(dev.video_q[0] == VK_NULL_HANDLE && dev.video_q[1] == VK_NULL_HANDLE);
        assert(!mv_has_enabled_ext(&mv, VK_KHR_VIDEO_QUEUE_EXTENSION_NAME));
        gm_vk_device_close(&dev);
        assert(!gm_gate_video_bridge_allowed(false, 501u, k_wine_procs[i], "1", NULL));
    }

    /* Direct video-bridge policy checks for WS, root, GARNET_VT=0, GARNET_NO_VT=1, and normal app. */
    assert(!gm_gate_video_bridge_allowed(true, 501u, "WindowServer", "1", NULL));
    assert(!gm_gate_video_bridge_allowed(false, 0u, "Safari", "1", NULL));
    assert(!gm_gate_video_bridge_allowed(false, 501u, "Safari", "0", NULL));
    assert(!gm_gate_video_bridge_allowed(false, 501u, "Safari", "1", "1"));
    assert(gm_gate_video_bridge_allowed(false, 501u, "Safari", NULL, NULL));
    assert(gm_gate_video_bridge_allowed(false, 501u, "Safari", "1", NULL));

    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_host_visible_vram_bytes_helper(void) {
    gm_vk_device_t d;
    memset(&d, 0, sizeof(d));
    assert(gm_vk_host_visible_vram_bytes(NULL) == 0ull);

    /* Falls back to BAR0 bytes when Vulkan reports no DEVICE_LOCAL|HOST_VISIBLE heap. */
    d.bar.bar0_bytes = 256ull << 20;
    assert(gm_vk_host_visible_vram_bytes(&d) == (256ull << 20));

    /* Deduplicates multiple memory types referencing the same DEVICE_LOCAL|HOST_VISIBLE heap. */
    d.mem_props.memoryHeapCount = 3u;
    d.mem_props.memoryHeaps[0] = (VkMemoryHeap){ .size = 15ull << 30, .flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT };
    d.mem_props.memoryHeaps[1] = (VkMemoryHeap){ .size = 256ull << 20, .flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT };
    d.mem_props.memoryHeaps[2] = (VkMemoryHeap){ .size = 32ull << 30, .flags = 0u };
    d.mem_props.memoryTypeCount = 4u;
    d.mem_props.memoryTypes[0] = (VkMemoryType){ .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, .heapIndex = 0u };
    d.mem_props.memoryTypes[1] = (VkMemoryType){
        .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
        .heapIndex = 1u,
    };
    d.mem_props.memoryTypes[2] = (VkMemoryType){
        .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        .heapIndex = 1u,
    };
    d.mem_props.memoryTypes[3] = (VkMemoryType){ .propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, .heapIndex = 2u };
    assert(gm_vk_host_visible_vram_bytes(&d) == (256ull << 20));

    /* Full-BAR single unified DEVICE_LOCAL|HOST_VISIBLE heap reports full size. */
    d.mem_props.memoryHeaps[1].size = 16ull << 30;
    assert(gm_vk_host_visible_vram_bytes(&d) == (16ull << 30));
}

static void test_bounded_non_sticky_device_lost_recovery_gate(void) {
    gm_vk_device_t d;
    memset(&d, 0, sizeof(d));
    atomic_init(&d.submit_fault, (int)VK_SUCCESS);
    atomic_init(&d.recovery_lock, 0u);

    const uint64_t w = GM_VK_RECOVERY_WINDOW_NS;
    const uint64_t t0 = UINT64_C(1000000000);

    /* Null/unquarantined/non-DEVICE_LOST states fail closed. */
    assert(gm_vk_recovery_budget_used(NULL, t0) == GM_VK_RECOVERY_MAX_ATTEMPTS);
    assert(!gm_vk_recovery_allowed(NULL, true, true, t0));
    assert(!gm_vk_try_clear_quarantine(NULL, true, true, t0));
    assert(!gm_vk_recovery_allowed(&d, true, true, t0));
    assert(!gm_vk_try_clear_quarantine(&d, true, true, t0));

    gm_vk_quarantine(&d, VK_ERROR_OUT_OF_DEVICE_MEMORY);
    assert(gm_vk_is_quarantined(&d));
    assert(!gm_vk_recovery_allowed(&d, true, true, t0));
    assert(!gm_vk_try_clear_quarantine(&d, true, true, t0));
    assert(gm_vk_is_quarantined(&d));

    /* Reset to VK_ERROR_DEVICE_LOST quarantine and verify health/probe gates fail closed. */
    atomic_store(&d.submit_fault, (int)VK_ERROR_DEVICE_LOST);
    assert(!gm_vk_recovery_allowed(&d, false, true, t0));
    assert(!gm_vk_recovery_allowed(&d, true, false, t0));
    assert(!gm_vk_try_clear_quarantine(&d, false, true, t0));
    assert(!gm_vk_try_clear_quarantine(&d, true, false, t0));
    assert(gm_vk_is_quarantined(&d) && gm_vk_recovery_budget_used(&d, t0) == 0u);

    /* Sliding-window recovery: 3 recoveries at t0, t0+0.6W, t0+0.9W succeed and exhaust budget. */
    const uint64_t t1 = t0;
    const uint64_t t2 = t0 + (w * 6ull) / 10ull;
    const uint64_t t3 = t0 + (w * 9ull) / 10ull;

    assert(gm_vk_recovery_allowed(&d, true, true, t1));
    assert(gm_vk_try_clear_quarantine(&d, true, true, t1));
    assert(!gm_vk_is_quarantined(&d) && gm_vk_fault_code(&d) == VK_SUCCESS);
    assert(gm_vk_recovery_budget_used(&d, t1) == 1u);

    /* Clock regression behind recorded stamp fails closed even with budget remaining. */
    gm_vk_quarantine(&d, VK_ERROR_DEVICE_LOST);
    assert(!gm_vk_recovery_allowed(&d, true, true, t1 - 1ull));
    assert(!gm_vk_try_clear_quarantine(&d, true, true, t1 - 1ull));
    assert(gm_vk_is_quarantined(&d));

    assert(gm_vk_recovery_allowed(&d, true, true, t2));
    assert(gm_vk_try_clear_quarantine(&d, true, true, t2));
    assert(!gm_vk_is_quarantined(&d) && gm_vk_recovery_budget_used(&d, t2) == 2u);

    gm_vk_quarantine(&d, VK_ERROR_DEVICE_LOST);
    assert(gm_vk_recovery_allowed(&d, true, true, t3));
    assert(gm_vk_try_clear_quarantine(&d, true, true, t3));
    assert(!gm_vk_is_quarantined(&d) && gm_vk_recovery_budget_used(&d, t3) == 3u);

    /* 4th DEVICE_LOST within window stays fail-closed quarantined until oldest stamp expires at t1+W. */
    gm_vk_quarantine(&d, VK_ERROR_DEVICE_LOST);
    assert(!gm_vk_recovery_allowed(&d, true, true, t1 + w - 1ull));
    assert(!gm_vk_try_clear_quarantine(&d, true, true, t1 + w - 1ull));
    assert(gm_vk_is_quarantined(&d));

    /* At t1+W, stamp 1 expires independently even though t3 was only 0.1W ago. */
    assert(gm_vk_recovery_budget_used(&d, t1 + w) == 2u);
    assert(gm_vk_recovery_allowed(&d, true, true, t1 + w));
    assert(gm_vk_try_clear_quarantine(&d, true, true, t1 + w));
    assert(!gm_vk_is_quarantined(&d) && gm_vk_recovery_budget_used(&d, t1 + w) == 3u);

    /* After t1+2W, all stamps expire back to 0 used. */
    assert(gm_vk_recovery_budget_used(&d, t1 + 2ull * w) == 0u);
}

static struct {
    uint32_t created, destroyed, submits, waits;
    uint32_t fail_submit; /* Number of the submission that runs out of memory; 0 for none. */
    VkResult submit_result, wait_result;
    gm_vk_device_t *fault_during_wait;
} g_probe;

static VKAPI_ATTR VkResult VKAPI_CALL probe_create_fence(VkDevice d, const VkFenceCreateInfo *ci,
                                                         const VkAllocationCallbacks *ac, VkFence *out) {
    (void)d; (void)ci; (void)ac;
    *out = (VkFence)(uintptr_t)(0x1000u + ++g_probe.created);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL probe_destroy_fence(VkDevice d, VkFence f, const VkAllocationCallbacks *ac) {
    (void)d; (void)f; (void)ac;
    g_probe.destroyed++;
}
static VKAPI_ATTR VkResult VKAPI_CALL probe_reset_fences(VkDevice d, uint32_t n, const VkFence *f) {
    (void)d; (void)n; (void)f;
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL probe_submit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f) {
    (void)q; (void)si;
    assert(n == 0u && f != VK_NULL_HANDLE);
    if (++g_probe.submits == g_probe.fail_submit) return VK_ERROR_OUT_OF_HOST_MEMORY;
    return g_probe.submit_result;
}
static VKAPI_ATTR VkResult VKAPI_CALL probe_wait(VkDevice d, uint32_t n, const VkFence *f, VkBool32 all, uint64_t ns) {
    (void)d; (void)n; (void)f; (void)all; (void)ns;
    g_probe.waits++;
    if (g_probe.fault_during_wait) {
        gm_vk_quarantine(g_probe.fault_during_wait, VK_ERROR_DEVICE_LOST);
        g_probe.fault_during_wait = NULL;
    }
    return g_probe.wait_result;
}

/* A quarantine set because a wait timed out ends once every queue has drained; a lost VkDevice and
 * an unhealthy kernel keep it. */
static void test_recovery_probe_requires_drained_queues(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);
    gm_vk_device_t d;
    assert(gm_vk_device_open(&d, &vk, &plat, false) == VK_SUCCESS);
    d.vk.create_fence = probe_create_fence;
    d.vk.destroy_fence = probe_destroy_fence;
    d.vk.reset_fences = probe_reset_fences;
    d.vk.queue_submit = probe_submit;
    d.vk.wait_for_fences = probe_wait;
    d.gfx_q = (VkQueue)(uintptr_t)0x11u;
    d.compute_q = (VkQueue)(uintptr_t)0x12u;
    d.transfer_q = d.gfx_q; /* An alias needs no fence of its own. */

    const uint64_t step = GM_VK_RECOVERY_PROBE_INTERVAL_NS;
    uint64_t t = UINT64_C(1000000000);
    assert(!gm_vk_try_recover(&d, true, t, 1u) && g_probe.submits == 0u);

    gm_vk_quarantine(&d, VK_ERROR_DEVICE_LOST);
    assert(!gm_vk_try_recover(&d, false, t, 1u) && g_probe.submits == 0u);

    /* The GPU still runs: the fences stay pending and are polled again, not submitted again. */
    g_probe.wait_result = VK_TIMEOUT;
    assert(!gm_vk_try_recover(&d, true, t, 1u));
    assert(gm_vk_is_quarantined(&d) && g_probe.submits == 2u);
    assert(!gm_vk_try_recover(&d, true, t + step - 1u, 1u) && g_probe.waits == 1u);
    assert(!gm_vk_try_recover(&d, true, t += step, 1u) && g_probe.submits == 2u);
    assert(gm_vk_recovery_budget_used(&d, t) == 0u);

    /* It finishes: the same fences prove it. */
    g_probe.wait_result = VK_SUCCESS;
    assert(gm_vk_try_recover(&d, true, t += step, 1u));
    assert(!gm_vk_is_quarantined(&d) && g_probe.submits == 2u && g_probe.created == 2u);
    assert(gm_vk_recovery_budget_used(&d, t) == 1u);

    /* A fault that arrives during the probe is not covered by its fences. */
    gm_vk_quarantine(&d, VK_ERROR_DEVICE_LOST);
    g_probe.fault_during_wait = &d;
    assert(!gm_vk_try_recover(&d, true, t += step, 1u) && gm_vk_is_quarantined(&d));

    /* The second queue does not take its submission: the fence of the first one proves nothing
     * about it, so the next probe submits to both again. */
    const uint32_t before = g_probe.submits;
    g_probe.fail_submit = before + 2u;
    assert(!gm_vk_try_recover(&d, true, t += step, 1u) && g_probe.submits == before + 2u);
    g_probe.fail_submit = 0u;
    g_probe.wait_result = VK_TIMEOUT;
    assert(!gm_vk_try_recover(&d, true, t += step, 1u) && g_probe.submits == before + 2u);
    assert(gm_vk_is_quarantined(&d));

    /* A clock that runs backwards does not lift the probe interval. */
    const uint32_t waits = g_probe.waits;
    assert(!gm_vk_try_recover(&d, true, t - 1u, 1u) && g_probe.waits == waits);

    g_probe.wait_result = VK_SUCCESS;
    assert(gm_vk_try_recover(&d, true, t += step, 1u) && g_probe.submits == before + 4u);
    gm_vk_quarantine(&d, VK_ERROR_DEVICE_LOST);

    /* A lost VkDevice rejects the submission and stays quarantined. */
    g_probe.submit_result = VK_ERROR_DEVICE_LOST;
    assert(!gm_vk_try_recover(&d, true, t += step, 1u) && gm_vk_is_quarantined(&d));

    gm_vk_device_close(&d);
    assert(g_probe.destroyed == g_probe.created);
    mock_vk_destroy(&mv);
}

int main(void) {
    test_feature_negotiation_and_ws_isolation();
    test_pipecache_seatbelt_fsync_and_quarantine();
    test_three_stage_icd_proc_resolution();
    test_v021_features_subgroups_and_multiheap_vram();
    test_restored_extensions_and_spec_dependencies();
    test_bar0_sample_resolution_prefers_rebar_property();
    test_hic_host_write_gl2_sync_tracking();
    test_sandboxed_pipecache_seed_skip();
    test_mesa_shader_cache_env_restore();
    test_video_queue_gating_and_wine_optout();
    test_host_visible_vram_bytes_helper();
    test_bounded_non_sticky_device_lost_recovery_gate();
    test_recovery_probe_requires_drained_queues();
    puts("PASS test-core-vk-device");
    return 0;
}
