/*
 * gm_common.h - Shared C11 core infrastructure: acyclic lock-rank validator,
 * Vulkan dispatch table (VK_NO_PROTOTYPES), platform vtable, and pure-C SHA-256/FNV-1a.
 */
#ifndef GARNET_METAL_CORE_GM_COMMON_H
#define GARNET_METAL_CORE_GM_COMMON_H

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES 1
#endif

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#  include <os/lock.h>
#endif
#if !defined(GM_NO_VULKAN) && defined(__has_include)
#  if __has_include(<vulkan/vulkan.h>)
#    include <vulkan/vulkan.h>
#    define GM_HAS_VULKAN 1
#  endif
#elif !defined(GM_NO_VULKAN)
#  include <vulkan/vulkan.h>
#  define GM_HAS_VULKAN 1
#endif

#if defined(__GNUC__) || defined(__clang__)
#  define GM_HOT  __attribute__((hot))
#  define GM_COLD __attribute__((cold))
#else
#  define GM_HOT
#  define GM_COLD
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Flush x86_64 write-combining (WC) buffers before cross-core reads or GPU doorbells. */
static inline void gm_wc_sfence(void) {
#if defined(__x86_64__) || defined(__amd64__) || defined(_M_X64)
    __asm__ volatile("sfence" ::: "memory");
#else
    atomic_thread_fence(memory_order_release);
#endif
}

/* Chunk threshold strictly below macOS libsystem_platform's 512 KiB ERMS/NT threshold. */
#define GM_AMD_DARWIN_MEMCPY_CHUNK_BYTES (256u * 1024u)

static inline void *gm_wc_memcpy_chunked(void *dst, const void *src, size_t len,
                                         size_t chunk_bytes) {
    if (len == 0u) return dst;
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    size_t off = 0u;
    while (off < len) {
        const size_t rem = len - off;
        const size_t n = (chunk_bytes > 0u && rem > chunk_bytes) ? chunk_bytes : rem;
        memcpy(d + off, s + off, n);
        off += n;
    }
    return dst;
}

#if defined(__APPLE__) && (defined(__x86_64__) || defined(__amd64__))
static inline bool gm_is_amd_x86_64_cpu(void) {
    /* 0 = uninitialized, 1 = non-AMD (Intel/other), 2 = AuthenticAMD. */
    static _Atomic int s_vendor = 0;
    int v = atomic_load_explicit(&s_vendor, memory_order_relaxed);
    if (v == 0) {
        uint32_t eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
        __asm__ volatile("cpuid"
                         : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                         : "a"(0u), "c"(0u));
        /* "AuthenticAMD": ebx='Auth', edx='enti', ecx='cAMD'. */
        int detected = (ebx == 0x68747541u && edx == 0x69746e65u && ecx == 0x444d4163u) ? 2 : 1;
        atomic_store_explicit(&s_vendor, detected, memory_order_relaxed);
        v = detected;
    }
    return v == 2;
}

/* On macOS x86_64 AMD CPUs, libsystem_platform's >=512 KiB ERMS/NT memcpy path
 * stalls on uncached Write-Combining (WC) PCIe BAR0 VRAM writes. Slicing WC writes
 * >256 KiB into 256 KiB chunks stays below that threshold without affecting cached
 * RAM copies, Intel Macs, or non-Darwin platforms. */
static inline void *gm_wc_memcpy(void *dst, const void *src, size_t len) {
    if (len > GM_AMD_DARWIN_MEMCPY_CHUNK_BYTES && gm_is_amd_x86_64_cpu()) {
        return gm_wc_memcpy_chunked(dst, src, len, GM_AMD_DARWIN_MEMCPY_CHUNK_BYTES);
    }
    return memcpy(dst, src, len);
}
#else
static inline void *gm_wc_memcpy(void *dst, const void *src, size_t len) {
    return memcpy(dst, src, len);
}
#endif

/* Rate-limit predicate for default-visible failure/fallback diagnostics:
 * returns true for the first 8 hits (1..8) and every power-of-two hit thereafter
 * (16, 32, 64, ...). Thread-safe via relaxed atomic increment. */
static inline bool gm_diag_rate_limit_hit(_Atomic uint64_t *counter, uint64_t *out_count) {
    const uint64_t n = atomic_fetch_add_explicit(counter, 1ull, memory_order_relaxed) + 1ull;
    if (out_count) *out_count = n;
    return (n <= 8ull) || ((n & (n - 1ull)) == 0ull);
}

/* Acyclic lock hierarchy (Ranks 1..5). Lower rank must always be acquired before higher rank. */
typedef enum {
    GM_LOCK_RANK_NONE     = 0,
    GM_LOCK_RANK_DEV_INIT = 1,
    GM_LOCK_RANK_QUEUE    = 2,
    GM_LOCK_RANK_SURFACE  = 3,
    GM_LOCK_RANK_CACHE    = 4,
    GM_LOCK_RANK_POOL     = 5,
} gm_lock_rank_t;

#define GM_LOCK_STACK_MAX 16u

typedef struct {
    pthread_mutex_t mu;
    gm_lock_rank_t  rank;
    const char     *name;
} gm_mutex_t;

/* Per-thread lock-rank stack (verified in every build; aborts immediately on inversion). */
typedef struct {
    gm_lock_rank_t ranks[GM_LOCK_STACK_MAX];
    const char    *names[GM_LOCK_STACK_MAX];
    uint32_t       depth;
} gm_lock_tls_t;

/* Single per-thread lock-rank stack defined in gm_vk_device.c so all TUs share one stack. */
gm_lock_tls_t *gm_lock_tls(void);

static inline void gm_mutex_init(gm_mutex_t *m, gm_lock_rank_t rank, const char *name) {
    pthread_mutex_init(&m->mu, NULL);
    m->rank = rank;
    m->name = name ? name : "gm_mutex";
}

static inline void gm_mutex_destroy(gm_mutex_t *m) {
    pthread_mutex_destroy(&m->mu);
}

/* Compile out acyclic lock-rank stack checks in RDNA4_RELEASE=1 unless
 * GARNET_LOCK_RANK_CHECK is defined. Outer gm_mutex_t locks still maintain
 * per-thread depth so gm_memory_pool defers retire callbacks while any ranked
 * mutex is held; leaf gm_fast_mutex_t skips TLS completely on the release path.
 * Installers and release checks recognise a development build by the abort
 * message below, so keep its "GARNET LOCK ORDER VIOLATION" prefix. */
#if defined(RDNA4_RELEASE) && RDNA4_RELEASE && !defined(GARNET_LOCK_RANK_CHECK)
#  define GM_LOCK_RANK_CHECK_ENABLED 0
#else
#  define GM_LOCK_RANK_CHECK_ENABLED 1
#endif

#if GM_LOCK_RANK_CHECK_ENABLED
static GM_COLD void gm_lock_order_abort(const char *acq_name, gm_lock_rank_t acq_rank,
                                        const char *held_name, gm_lock_rank_t held_rank) {
    fprintf(stderr,
            "GARNET LOCK ORDER VIOLATION: acquiring %s (rank %d) while holding %s (rank %d)\n",
            acq_name, (int)acq_rank, held_name, (int)held_rank);
    abort();
}

static inline void gm_lock_rank_enter(gm_lock_rank_t rank, const char *name) {
    if (rank == GM_LOCK_RANK_NONE) return;
    gm_lock_tls_t *tls = gm_lock_tls();
    if (tls->depth > 0u) {
        gm_lock_rank_t top = tls->ranks[tls->depth - 1u];
        if (rank <= top) {
            gm_lock_order_abort(name, rank, tls->names[tls->depth - 1u], top);
        }
    }
}

static inline void gm_lock_rank_push(gm_lock_rank_t rank, const char *name) {
    if (rank == GM_LOCK_RANK_NONE) return;
    gm_lock_tls_t *tls = gm_lock_tls();
    if (tls->depth < GM_LOCK_STACK_MAX) {
        tls->ranks[tls->depth] = rank;
        tls->names[tls->depth] = name;
        tls->depth++;
    }
}

static inline void gm_lock_rank_pop(gm_lock_rank_t rank) {
    if (rank == GM_LOCK_RANK_NONE) return;
    gm_lock_tls_t *tls = gm_lock_tls();
    if (tls->depth > 0u) {
        for (uint32_t i = tls->depth; i > 0u; --i) {
            if (tls->ranks[i - 1u] == rank) {
                for (uint32_t j = i; j < tls->depth; ++j) {
                    tls->ranks[j - 1u] = tls->ranks[j];
                    tls->names[j - 1u] = tls->names[j];
                }
                tls->depth--;
                break;
            }
        }
    }
}
#else
static inline void gm_lock_rank_enter(gm_lock_rank_t rank, const char *name) {
    (void)rank;
    (void)name;
}

static inline void gm_lock_rank_push(gm_lock_rank_t rank, const char *name) {
    (void)rank;
    (void)name;
}

static inline void gm_lock_rank_pop(gm_lock_rank_t rank) {
    (void)rank;
}
#endif

static inline void gm_mutex_lock(gm_mutex_t *m) {
    gm_lock_rank_enter(m->rank, m->name);
    pthread_mutex_lock(&m->mu);
#if GM_LOCK_RANK_CHECK_ENABLED
    gm_lock_rank_push(m->rank, m->name);
#else
    if (m->rank != GM_LOCK_RANK_NONE) {
        gm_lock_tls()->depth++;
    }
#endif
}

static inline void gm_mutex_unlock(gm_mutex_t *m) {
#if GM_LOCK_RANK_CHECK_ENABLED
    gm_lock_rank_pop(m->rank);
#else
    if (m->rank != GM_LOCK_RANK_NONE) {
        gm_lock_tls_t *tls = gm_lock_tls();
        if (tls->depth > 0u) tls->depth--;
    }
#endif
    pthread_mutex_unlock(&m->mu);
}

/*
 * Fast 4-byte unfair lock for short pure-memory critical sections (caches, bindless
 * slot allocators). NEVER pair with pthread_cond_t or hold across vkQueueSubmit / IOKit
 * syscalls. Preserves acyclic lock-rank checking on every platform and falls back to
 * pthread_mutex_t on non-Apple hosts.
 */
typedef struct {
#ifdef __APPLE__
    os_unfair_lock  mu;
#else
    pthread_mutex_t mu;
#endif
    gm_lock_rank_t  rank;
    const char     *name;
} gm_fast_mutex_t;

#ifdef __APPLE__
#  define GM_FAST_MUTEX_STATIC_INIT(r, n) { OS_UNFAIR_LOCK_INIT, (r), (n) }
#else
#  define GM_FAST_MUTEX_STATIC_INIT(r, n) { PTHREAD_MUTEX_INITIALIZER, (r), (n) }
#endif

static inline void gm_fast_mutex_init(gm_fast_mutex_t *m, gm_lock_rank_t rank, const char *name) {
#ifdef __APPLE__
    m->mu = OS_UNFAIR_LOCK_INIT;
#else
    pthread_mutex_init(&m->mu, NULL);
#endif
    m->rank = rank;
    m->name = name ? name : "gm_fast_mutex";
}

static inline void gm_fast_mutex_destroy(gm_fast_mutex_t *m) {
#ifdef __APPLE__
    (void)m;
#else
    pthread_mutex_destroy(&m->mu);
#endif
}

static inline GM_HOT void gm_fast_mutex_lock(gm_fast_mutex_t *m) {
    gm_lock_rank_enter(m->rank, m->name);
#ifdef __APPLE__
    os_unfair_lock_lock(&m->mu);
#else
    pthread_mutex_lock(&m->mu);
#endif
    gm_lock_rank_push(m->rank, m->name);
}

static inline GM_HOT void gm_fast_mutex_unlock(gm_fast_mutex_t *m) {
    gm_lock_rank_pop(m->rank);
#ifdef __APPLE__
    os_unfair_lock_unlock(&m->mu);
#else
    pthread_mutex_unlock(&m->mu);
#endif
}

static inline void gm_fast_mutex_scope_unlock(gm_fast_mutex_t **mp) {
    if (mp && *mp) gm_fast_mutex_unlock(*mp);
}

#define GM_FAST_MUTEX_GUARD(var, mu_ptr) \
    gm_fast_mutex_t *var __attribute__((cleanup(gm_fast_mutex_scope_unlock), unused)) = (mu_ptr); \
    if (var) gm_fast_mutex_lock(var)

#ifdef GM_HAS_VULKAN
#include "gm_radv_darwin_abi.h"
/* Complete Vulkan dispatch table injected from either libvulkan_radeon or Mock VkDevice. */
typedef struct gm_vk_dispatch {
    PFN_vkGetInstanceProcAddr                        get_instance_proc_addr;
    PFN_vkGetDeviceProcAddr                          get_device_proc_addr;
    PFN_vkCreateInstance                             create_instance;
    PFN_vkDestroyInstance                            destroy_instance;
    PFN_vkEnumeratePhysicalDevices                   enumerate_physical_devices;
    PFN_vkGetPhysicalDeviceProperties                get_pd_properties;
    PFN_vkGetPhysicalDeviceProperties2               get_pd_properties2;
    PFN_vkGetPhysicalDeviceFeatures                  get_pd_features;
    PFN_vkGetPhysicalDeviceFeatures2                 get_pd_features2;
    PFN_vkGetPhysicalDeviceMemoryProperties          get_pd_memory_properties;
    PFN_vkGetPhysicalDeviceMemoryProperties2         get_pd_memory_properties2;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties     get_pd_queue_family_properties;
    PFN_vkEnumerateDeviceExtensionProperties         enumerate_device_ext_properties;
    PFN_vkGetPhysicalDeviceFormatProperties          get_pd_format_properties;
    PFN_vkGetPhysicalDeviceFormatProperties2         get_pd_format_properties2;
    PFN_vkGetPhysicalDeviceImageFormatProperties     get_pd_image_format_properties;
    PFN_vkGetPhysicalDeviceImageFormatProperties2    get_pd_image_format_properties2;
    PFN_vkCreateDevice                               create_device;
    PFN_vkDestroyDevice                              destroy_device;
    PFN_vkGetDeviceQueue                             get_device_queue;
    PFN_vkDeviceWaitIdle                             device_wait_idle;
    PFN_vkQueueSubmit                                queue_submit;
    PFN_vkQueueWaitIdle                              queue_wait_idle;
    PFN_vkQueueBindSparse                            queue_bind_sparse;
    PFN_vkAllocateMemory                             allocate_memory;
    PFN_vkFreeMemory                                 free_memory;
    PFN_vkMapMemory                                  map_memory;
    PFN_vkUnmapMemory                                unmap_memory;
    PFN_vkFlushMappedMemoryRanges                    flush_mapped_memory_ranges;
    PFN_vkInvalidateMappedMemoryRanges               invalidate_mapped_memory_ranges;
    PFN_vkCreateBuffer                               create_buffer;
    PFN_vkDestroyBuffer                              destroy_buffer;
    PFN_vkBindBufferMemory                           bind_buffer_memory;
    PFN_vkGetBufferMemoryRequirements                get_buffer_memory_requirements;
    PFN_vkGetBufferMemoryRequirements2               get_buffer_memory_requirements2;
    PFN_vkGetBufferDeviceAddress                     get_buffer_device_address;
    PFN_vkCreateBufferView                           create_buffer_view;
    PFN_vkDestroyBufferView                          destroy_buffer_view;
    PFN_vkCreateImage                                create_image;
    PFN_vkDestroyImage                               destroy_image;
    PFN_vkBindImageMemory                            bind_image_memory;
    PFN_vkGetImageMemoryRequirements                 get_image_memory_requirements;
    PFN_vkGetImageMemoryRequirements2                get_image_memory_requirements2;
    PFN_vkGetImageSubresourceLayout                  get_image_subresource_layout;
    PFN_vkCreateImageView                            create_image_view;
    PFN_vkDestroyImageView                           destroy_image_view;
    PFN_vkCreateSampler                              create_sampler;
    PFN_vkDestroySampler                             destroy_sampler;
    PFN_vkCreateShaderModule                         create_shader_module;
    PFN_vkDestroyShaderModule                        destroy_shader_module;
    PFN_vkCreatePipelineCache                        create_pipeline_cache;
    PFN_vkDestroyPipelineCache                       destroy_pipeline_cache;
    PFN_vkGetPipelineCacheData                       get_pipeline_cache_data;
    PFN_vkMergePipelineCaches                        merge_pipeline_caches;
    PFN_vkCreateDescriptorSetLayout                  create_descriptor_set_layout;
    PFN_vkDestroyDescriptorSetLayout                 destroy_descriptor_set_layout;
    PFN_vkCreatePipelineLayout                       create_pipeline_layout;
    PFN_vkDestroyPipelineLayout                      destroy_pipeline_layout;
    PFN_vkCreateRenderPass                           create_render_pass;
    PFN_vkDestroyRenderPass                          destroy_render_pass;
    PFN_vkCreateFramebuffer                          create_framebuffer;
    PFN_vkDestroyFramebuffer                         destroy_framebuffer;
    PFN_vkCreateGraphicsPipelines                    create_graphics_pipelines;
    PFN_vkCreateComputePipelines                     create_compute_pipelines;
    PFN_vkDestroyPipeline                            destroy_pipeline;
    PFN_vkCreateDescriptorPool                       create_descriptor_pool;
    PFN_vkResetDescriptorPool                        reset_descriptor_pool;
    PFN_vkDestroyDescriptorPool                      destroy_descriptor_pool;
    PFN_vkAllocateDescriptorSets                     allocate_descriptor_sets;
    PFN_vkUpdateDescriptorSets                       update_descriptor_sets;
    PFN_vkCreateCommandPool                          create_command_pool;
    PFN_vkDestroyCommandPool                         destroy_command_pool;
    PFN_vkAllocateCommandBuffers                     allocate_command_buffers;
    PFN_vkFreeCommandBuffers                         free_command_buffers;
    PFN_vkResetCommandBuffer                         reset_command_buffer;
    PFN_vkBeginCommandBuffer                         begin_command_buffer;
    PFN_vkEndCommandBuffer                           end_command_buffer;
    PFN_vkCreateFence                                create_fence;
    PFN_vkDestroyFence                               destroy_fence;
    PFN_vkWaitForFences                              wait_for_fences;
    PFN_vkResetFences                                reset_fences;
    PFN_vkGetFenceStatus                             get_fence_status;
    PFN_vkCreateSemaphore                            create_semaphore;
    PFN_vkDestroySemaphore                           destroy_semaphore;
    PFN_vkWaitSemaphores                             wait_semaphores;
    PFN_vkSignalSemaphore                            signal_semaphore;
    PFN_vkGetSemaphoreCounterValue                   get_semaphore_counter_value;
    PFN_vkCreateQueryPool                            create_query_pool;
    PFN_vkDestroyQueryPool                           destroy_query_pool;
    PFN_vkGetQueryPoolResults                        get_query_pool_results;
    PFN_vkCmdBindPipeline                            cmd_bind_pipeline;
    PFN_vkCmdBindDescriptorSets                      cmd_bind_descriptor_sets;
    PFN_vkCmdPushConstants                           cmd_push_constants;
    PFN_vkCmdPushDescriptorSetKHR                    cmd_push_descriptor_set;
    PFN_vkCmdPipelineBarrier                         cmd_pipeline_barrier;
    PFN_vkCmdPipelineBarrier2                        cmd_pipeline_barrier2;
    PFN_vkCmdCopyBuffer                              cmd_copy_buffer;
    PFN_vkCmdCopyImage                               cmd_copy_image;
    PFN_vkCmdCopyBufferToImage                       cmd_copy_buffer_to_image;
    PFN_vkCmdCopyImageToBuffer                       cmd_copy_image_to_buffer;
    PFN_vkCmdFillBuffer                              cmd_fill_buffer;
    PFN_vkCmdBlitImage                               cmd_blit_image;
    PFN_vkCmdBeginRenderPass                         cmd_begin_render_pass;
    PFN_vkCmdEndRenderPass                           cmd_end_render_pass;
    PFN_vkCmdBeginRendering                          cmd_begin_rendering;
    PFN_vkCmdEndRendering                            cmd_end_rendering;
    PFN_vkCmdSetViewport                             cmd_set_viewport;
    PFN_vkCmdSetScissor                              cmd_set_scissor;
    PFN_vkCmdSetViewportWithCount                    cmd_set_viewport_with_count;
    PFN_vkCmdSetScissorWithCount                     cmd_set_scissor_with_count;
    PFN_vkCmdSetCullMode                             cmd_set_cull_mode;
    PFN_vkCmdSetFrontFace                            cmd_set_front_face;
    PFN_vkCmdSetRasterizerDiscardEnable              cmd_set_rasterizer_discard_enable;
    PFN_vkCmdSetDepthBiasEnable                      cmd_set_depth_bias_enable;
    PFN_vkCmdSetDepthBias                            cmd_set_depth_bias;
    PFN_vkCmdSetStencilCompareMask                   cmd_set_stencil_compare_mask;
    PFN_vkCmdSetStencilWriteMask                     cmd_set_stencil_write_mask;
    PFN_vkCmdSetStencilReference                     cmd_set_stencil_reference;
    PFN_vkCmdSetBlendConstants                       cmd_set_blend_constants;
    PFN_vkCmdBindVertexBuffers                       cmd_bind_vertex_buffers;
    PFN_vkCmdBindIndexBuffer                         cmd_bind_index_buffer;
    PFN_vkCmdDraw                                    cmd_draw;
    PFN_vkCmdDrawIndexed                             cmd_draw_indexed;
    PFN_vkCmdDrawIndirect                            cmd_draw_indirect;
    PFN_vkCmdDrawIndexedIndirect                     cmd_draw_indexed_indirect;
    PFN_vkCmdDispatch                                cmd_dispatch;
    PFN_vkCmdDispatchIndirect                        cmd_dispatch_indirect;
    PFN_vkCmdResetQueryPool                          cmd_reset_query_pool;
    PFN_vkCmdBeginQuery                              cmd_begin_query;
    PFN_vkCmdEndQuery                                cmd_end_query;
    PFN_vkCmdCopyQueryPoolResults                    cmd_copy_query_pool_results;
    PFN_vkCmdWriteTimestamp                          cmd_write_timestamp;
    PFN_vkCmdWriteTimestamp2                         cmd_write_timestamp2;
    PFN_vkGetMemoryHostPointerPropertiesEXT          get_mem_host_ptr_props;
    PFN_vkCopyMemoryToImageEXT                       copy_memory_to_image;
    PFN_vkCopyImageToMemoryEXT                       copy_image_to_memory;
    PFN_vkTransitionImageLayoutEXT                   transition_image_layout;
    PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR get_pd_coop_matrix_props;
    /* VK_KHR_dynamic_rendering_local_read */
    PFN_vkCmdSetRenderingAttachmentLocationsKHR      cmd_set_rendering_attachment_locations;
    PFN_vkCmdSetRenderingInputAttachmentIndicesKHR   cmd_set_rendering_input_attachment_indices;
    /* VK_EXT_shader_object */
    PFN_vkCreateShadersEXT                           create_shaders;
    PFN_vkDestroyShaderEXT                           destroy_shader;
    PFN_vkGetShaderBinaryDataEXT                     get_shader_binary_data;
    PFN_vkCmdBindShadersEXT                          cmd_bind_shaders;
    PFN_vkCmdSetVertexInputEXT                       cmd_set_vertex_input;
    /* VK_EXT_extended_dynamic_state3 */
    PFN_vkCmdSetPolygonModeEXT                       cmd_set_polygon_mode;
    PFN_vkCmdSetDepthClampEnableEXT                  cmd_set_depth_clamp_enable;
    PFN_vkCmdSetDepthClipEnableEXT                   cmd_set_depth_clip_enable;
    PFN_vkCmdSetColorBlendEnableEXT                  cmd_set_color_blend_enable;
    PFN_vkCmdSetColorBlendEquationEXT                cmd_set_color_blend_equation;
    PFN_vkCmdSetColorWriteMaskEXT                    cmd_set_color_write_mask;
    PFN_vkCmdSetRasterizationSamplesEXT              cmd_set_rasterization_samples;
    PFN_vkCmdSetSampleMaskEXT                        cmd_set_sample_mask;
    PFN_vkCmdSetAlphaToCoverageEnableEXT             cmd_set_alpha_to_coverage_enable;
    PFN_vkCmdSetAlphaToOneEnableEXT                  cmd_set_alpha_to_one_enable;
    PFN_vkCmdSetLogicOpEnableEXT                     cmd_set_logic_op_enable;
    PFN_vkCmdSetProvokingVertexModeEXT               cmd_set_provoking_vertex_mode;
    /* VK_EXT_extended_dynamic_state2 */
    PFN_vkCmdSetLogicOpEXT                           cmd_set_logic_op;
    /* VK_EXT_descriptor_buffer */
    PFN_vkGetDescriptorSetLayoutSizeEXT              get_descriptor_set_layout_size;
    PFN_vkGetDescriptorSetLayoutBindingOffsetEXT     get_descriptor_set_layout_binding_offset;
    PFN_vkGetDescriptorEXT                           get_descriptor;
    PFN_vkCmdBindDescriptorBuffersEXT                cmd_bind_descriptor_buffers;
    PFN_vkCmdSetDescriptorBufferOffsetsEXT           cmd_set_descriptor_buffer_offsets;
#ifdef VK_KHR_PIPELINE_BINARY_EXTENSION_NAME
    /* VK_KHR_pipeline_binary */
    PFN_vkCreatePipelineBinariesKHR                  create_pipeline_binaries;
    PFN_vkDestroyPipelineBinaryKHR                   destroy_pipeline_binary;
    PFN_vkGetPipelineBinaryDataKHR                   get_pipeline_binary_data;
    PFN_vkReleaseCapturedPipelineDataKHR             release_captured_pipeline_data;
#endif
    void (*radv_set_service_class)(const char *service_class);
    gm_radv_export_compute_pm4_v1_fn       radv_export_compute_pm4_v1;
    gm_radv_export_timeline_syncobj_v1_fn  radv_export_timeline_syncobj_v1;
    gm_radv_import_timeline_syncobj_v1_fn  radv_import_timeline_syncobj_v1;
    gm_radv_submit_compute_pm4_v1_fn       radv_submit_compute_pm4_v1;
    gm_radv_wait_seqno_v1_fn               radv_wait_seqno_v1;
    gm_radv_cmd_begin_dispatch_overflow_v1_fn radv_cmd_begin_dispatch_overflow_v1;
    gm_radv_cmd_end_dispatch_overflow_v1_fn   radv_cmd_end_dispatch_overflow_v1;
} gm_vk_dispatch_t;

/* Return true iff Vulkan memory type index `mem_type` represents an uncached
 * Write-Combining (WC) PCIe BAR0 mapping: DEVICE_LOCAL | HOST_VISIBLE without HOST_CACHED. */
static inline bool gm_vk_mem_type_is_wc_bar0(const VkPhysicalDeviceMemoryProperties *mp,
                                             uint32_t mem_type) {
    if (!mp || mem_type >= mp->memoryTypeCount) return false;
    const VkMemoryPropertyFlags f = mp->memoryTypes[mem_type].propertyFlags;
    const VkMemoryPropertyFlags req =
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    return ((f & req) == req) && ((f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) == 0u);
}
#endif /* GM_HAS_VULKAN */

/* Platform callbacks injected by Darwin ObjC shell or Linux test harness. */
typedef struct gm_platform_ops {
    void        *ctx;
    const char *(*getenv_fn)(void *ctx, const char *key);
    int         (*setenv_fn)(void *ctx, const char *key, const char *val, int overwrite);
    int         (*unsetenv_fn)(void *ctx, const char *key);
    uint64_t    (*now_ns_fn)(void *ctx);
    int         (*sandbox_check_fn)(void *ctx, const char *op, const char *path);
    int         (*user_cache_dir_fn)(void *ctx, char *buf, size_t cap);
    int         (*temp_dir_fn)(void *ctx, char *buf, size_t cap);
    int         (*bundle_res_dir_fn)(void *ctx, char *buf, size_t cap);
    int         (*query_bar0_bytes_fn)(void *ctx, uint64_t *out_bar0_bytes, uint64_t *out_vram_bytes);
    int         (*grnt_call_fn)(void *ctx, uint32_t selector,
                                const uint64_t *in_scalar, uint32_t in_cnt,
                                uint64_t *out_scalar, uint32_t *out_cnt,
                                void *out_struct, size_t *out_struct_sz);
    int         (*fsync_fn)(void *ctx, int fd);
    void        (*dispatch_bg_fn)(void *ctx, void (*fn)(void *), void *arg);
    void        (*log_fn)(void *ctx, int level, const char *msg);
    const char *(*proc_name_fn)(void *ctx);
    bool        defer_pipecache_load;
} gm_platform_ops_t;

/* Monotonic clock fallback using POSIX CLOCK_MONOTONIC. */
static inline uint64_t gm_posix_now_ns(void *ctx) {
    (void)ctx;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static inline const char *gm_posix_getenv(void *ctx, const char *key) {
    (void)ctx;
    return key ? getenv(key) : NULL;
}

static inline int gm_posix_setenv(void *ctx, const char *key, const char *val, int overwrite) {
    (void)ctx;
#if (defined(_POSIX_C_SOURCE) && _POSIX_C_SOURCE >= 200112L) || defined(_GNU_SOURCE) || defined(__APPLE__)
    return (key && val) ? setenv(key, val, overwrite) : -1;
#else
    (void)key; (void)val; (void)overwrite;
    return -1;
#endif
}

static inline int gm_posix_unsetenv(void *ctx, const char *key) {
    (void)ctx;
#if (defined(_POSIX_C_SOURCE) && _POSIX_C_SOURCE >= 200112L) || defined(_GNU_SOURCE) || defined(__APPLE__)
    return key ? unsetenv(key) : -1;
#else
    (void)key;
    return -1;
#endif
}

static inline int gm_posix_fsync(void *ctx, int fd) {
    (void)ctx;
    return fsync(fd);
}

static inline gm_platform_ops_t gm_platform_posix_default(void) {
    gm_platform_ops_t ops;
    memset(&ops, 0, sizeof(ops));
    /* Leave getenv_fn NULL for POSIX getenv() so hot-path callers can distinguish
     * real process env (safe to cache via pthread_once) from test-injected mocks. */
    ops.getenv_fn   = NULL;
    ops.setenv_fn   = gm_posix_setenv;
    ops.unsetenv_fn = gm_posix_unsetenv;
    ops.now_ns_fn   = gm_posix_now_ns;
    ops.fsync_fn    = gm_posix_fsync;
    return ops;
}

/* 64-bit FNV-1a hash (offset basis 14695981039346656037, prime 1099511628211). */
static inline GM_HOT uint64_t gm_fnv1a64_update(uint64_t h, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0u; i < len; ++i) {
        h ^= (uint64_t)p[i];
        h *= UINT64_C(0x100000001b3);
    }
    return h;
}

static inline uint64_t gm_fnv1a64(const void *data, size_t len) {
    return gm_fnv1a64_update(UINT64_C(0xcbf29ce484222325), data, len);
}

/* FIPS 180-4 SHA-256 (zero external crypto dependencies). */
typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  buf[64];
    size_t   buf_used;
} gm_sha256_ctx_t;

static inline uint32_t gm_rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

static inline void gm_sha256_compress(gm_sha256_ctx_t *ctx, const uint8_t block[64]) {
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    uint32_t w[64];
    for (uint32_t i = 0u; i < 16u; ++i) {
        w[i] = ((uint32_t)block[i * 4u] << 24u) |
               ((uint32_t)block[i * 4u + 1u] << 16u) |
               ((uint32_t)block[i * 4u + 2u] << 8u) |
               (uint32_t)block[i * 4u + 3u];
    }
    for (uint32_t i = 16u; i < 64u; ++i) {
        uint32_t s0 = gm_rotr32(w[i - 15u], 7u) ^ gm_rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
        uint32_t s1 = gm_rotr32(w[i - 2u], 17u) ^ gm_rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (uint32_t i = 0u; i < 64u; ++i) {
        uint32_t s1 = gm_rotr32(e, 6u) ^ gm_rotr32(e, 11u) ^ gm_rotr32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + s1 + ch + k[i] + w[i];
        uint32_t s0 = gm_rotr32(a, 2u) ^ gm_rotr32(a, 13u) ^ gm_rotr32(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static inline void gm_sha256_init(gm_sha256_ctx_t *ctx) {
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
    ctx->bitlen = 0ull;
    ctx->buf_used = 0u;
}

static inline void gm_sha256_update(gm_sha256_ctx_t *ctx, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    while (len > 0u) {
        size_t take = 64u - ctx->buf_used;
        if (take > len) take = len;
        memcpy(ctx->buf + ctx->buf_used, p, take);
        ctx->buf_used += take;
        p += take;
        len -= take;
        if (ctx->buf_used == 64u) {
            gm_sha256_compress(ctx, ctx->buf);
            ctx->bitlen += 512ull;
            ctx->buf_used = 0u;
        }
    }
}

static inline void gm_sha256_final(gm_sha256_ctx_t *ctx, uint8_t out[32]) {
    uint64_t total_bits = ctx->bitlen + (uint64_t)ctx->buf_used * 8ull;
    ctx->buf[ctx->buf_used++] = 0x80u;
    if (ctx->buf_used > 56u) {
        memset(ctx->buf + ctx->buf_used, 0, 64u - ctx->buf_used);
        gm_sha256_compress(ctx, ctx->buf);
        ctx->buf_used = 0u;
    }
    memset(ctx->buf + ctx->buf_used, 0, 56u - ctx->buf_used);
    for (int i = 0; i < 8; ++i)
        ctx->buf[56 + i] = (uint8_t)(total_bits >> ((7 - i) * 8));
    gm_sha256_compress(ctx, ctx->buf);
    for (uint32_t i = 0u; i < 8u; ++i) {
        out[i * 4u]      = (uint8_t)(ctx->state[i] >> 24u);
        out[i * 4u + 1u] = (uint8_t)(ctx->state[i] >> 16u);
        out[i * 4u + 2u] = (uint8_t)(ctx->state[i] >> 8u);
        out[i * 4u + 3u] = (uint8_t)(ctx->state[i]);
    }
}

static inline void gm_sha256_bytes(const void *data, size_t len, uint8_t out[32]) {
    gm_sha256_ctx_t ctx;
    gm_sha256_init(&ctx);
    gm_sha256_update(&ctx, data, len);
    gm_sha256_final(&ctx, out);
}

static inline void gm_hex_encode(const uint8_t *in, size_t nbytes, char *out_hex) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0u; i < nbytes; ++i) {
        out_hex[i * 2u]      = hex[in[i] >> 4u];
        out_hex[i * 2u + 1u] = hex[in[i] & 0xfu];
    }
    out_hex[nbytes * 2u] = '\0';
}

static inline void gm_sha256_hex(const void *data, size_t len, char out_hex[65]) {
    uint8_t digest[32];
    gm_sha256_bytes(data, len, digest);
    gm_hex_encode(digest, 32u, out_hex);
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_COMMON_H */
