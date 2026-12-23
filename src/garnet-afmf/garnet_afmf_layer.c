#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#define VK_NO_PROTOTYPES
#include <vulkan/vk_layer.h>

#include "garnet_afmf_layer.h"
#include "garnet_afmf_policy_pure.h"
#include "garnet_afmf_shaders.h"
#include "../garnet-fx/garnet_mlfg.h"
#include "../garnet-fx/garnet_fx_config_pure.h"
#include "../garnet-fx/garnet_plugin_host.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <dlfcn.h>
#include <mach-o/dyld.h>
#endif

#if defined(__GNUC__) || defined(__clang__)
#define GARNET_AFMF_EXPORT __attribute__((visibility("default")))
#else
#define GARNET_AFMF_EXPORT
#endif

typedef struct afmf_image_slot {
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
    VkFormat format;
    VkExtent2D extent;
} afmf_image_slot_t;

typedef struct afmf_swapchain {
    VkSwapchainKHR handle;
    struct afmf_device *dev;
    VkFormat format;
    VkExtent2D extent;
    uint32_t image_count;
    VkImage *images;

    bool resources_ready;
    bool has_prev_frame;
    bool prep_fence_pending;
    bool analysis_fence_pending; /* The last analysis submit outlived its wait. */
    float display_refresh_hz;

    garnet_afmf_guard_config guard_cfg;
    garnet_afmf_guard_state guard_state;

    afmf_image_slot_t prev_color;
    afmf_image_slot_t curr_color;
    afmf_image_slot_t prev_luma;
    afmf_image_slot_t curr_luma;
    afmf_image_slot_t flow_conf;
    afmf_image_slot_t interp_color;

    VkBuffer stats_buf;
    VkDeviceMemory stats_mem;
    garnet_afmf_gpu_stats_t *stats_mapped;

    VkDescriptorPool desc_pool;
    VkDescriptorSet ds_downscale_prev;
    VkDescriptorSet ds_downscale_curr;
    VkDescriptorSet ds_confidence;
    VkDescriptorSet ds_interp;

    VkCommandPool cmd_pool;
    VkCommandBuffer cmd_analysis;
    VkCommandBuffer cmd_prep;
    VkFence analysis_fence;
    VkFence prep_fence;
    VkSemaphore acquire_sem;
    VkSemaphore analysis_done_sem;
    VkSemaphore interp_done_sem;
    VkSemaphore real_done_sem;

    const garnet_afmf_ml_backend_t *ml_backend;
    void *ml_ctx;
    garnet_afmf_plugin_slot_t *ext_plugin_slot;
    garnet_afmf_ml_backend_t ext_plugin_backend;
    bool owns_fg_mutex;
    bool fx_framegen_disabled;

    uint32_t in_flight_presents;
    bool destroyed;

    struct afmf_swapchain *next;
} afmf_swapchain_t;

typedef struct afmf_device {
    void *key;
    VkInstance instance;
    VkDevice device;
    VkPhysicalDevice physical_device;
    PFN_vkGetInstanceProcAddr next_gipa;
    PFN_vkGetPhysicalDeviceFormatProperties next_get_format_props;
    bool active;
    bool strict;
    bool compute_ready;
    bool has_present_timing;
    bool has_anti_lag;
    uint64_t host_features;
    uint32_t vk_api_version;
    uint32_t subgroup_size;
    uint32_t min_subgroup_size;
    uint32_t max_subgroup_size;

    VkPhysicalDeviceMemoryProperties mem_props;
    uint32_t compute_queue_family;
    VkQueue compute_queue;

    PFN_vkGetDeviceProcAddr next_gdpa;
    PFN_vkDestroyDevice next_destroy_device;
    PFN_vkGetDeviceQueue next_get_device_queue;
    PFN_vkDeviceWaitIdle next_device_wait_idle;

    PFN_vkCreateSwapchainKHR next_create_swapchain;
    PFN_vkDestroySwapchainKHR next_destroy_swapchain;
    PFN_vkGetSwapchainImagesKHR next_get_swapchain_images;
    PFN_vkAcquireNextImageKHR next_acquire_next_image;
    PFN_vkQueuePresentKHR next_queue_present;
    PFN_vkGetSwapchainTimingPropertiesEXT next_get_swapchain_timing_props;
    PFN_vkAntiLagUpdateAMD next_antilag_update;

    PFN_vkCreateShaderModule next_create_shader_module;
    PFN_vkDestroyShaderModule next_destroy_shader_module;
    PFN_vkCreateDescriptorSetLayout next_create_ds_layout;
    PFN_vkDestroyDescriptorSetLayout next_destroy_ds_layout;
    PFN_vkCreatePipelineLayout next_create_pipe_layout;
    PFN_vkDestroyPipelineLayout next_destroy_pipe_layout;
    PFN_vkCreateComputePipelines next_create_compute_pipes;
    PFN_vkDestroyPipeline next_destroy_pipe;
    PFN_vkCreateSampler next_create_sampler;
    PFN_vkDestroySampler next_destroy_sampler;

    PFN_vkCreateImage next_create_image;
    PFN_vkDestroyImage next_destroy_image;
    PFN_vkGetImageMemoryRequirements next_get_image_mem_reqs;
    PFN_vkAllocateMemory next_alloc_mem;
    PFN_vkFreeMemory next_free_mem;
    PFN_vkBindImageMemory next_bind_image_mem;
    PFN_vkCreateImageView next_create_image_view;
    PFN_vkDestroyImageView next_destroy_image_view;

    PFN_vkCreateBuffer next_create_buffer;
    PFN_vkDestroyBuffer next_destroy_buffer;
    PFN_vkGetBufferMemoryRequirements next_get_buffer_mem_reqs;
    PFN_vkBindBufferMemory next_bind_buffer_mem;
    PFN_vkMapMemory next_map_mem;
    PFN_vkUnmapMemory next_unmap_mem;

    PFN_vkCreateDescriptorPool next_create_desc_pool;
    PFN_vkDestroyDescriptorPool next_destroy_desc_pool;
    PFN_vkAllocateDescriptorSets next_alloc_desc_sets;
    PFN_vkUpdateDescriptorSets next_update_desc_sets;

    PFN_vkCreateCommandPool next_create_cmd_pool;
    PFN_vkDestroyCommandPool next_destroy_cmd_pool;
    PFN_vkAllocateCommandBuffers next_alloc_cmd_bufs;
    PFN_vkBeginCommandBuffer next_begin_cmd_buf;
    PFN_vkEndCommandBuffer next_end_cmd_buf;
    PFN_vkResetCommandBuffer next_reset_cmd_buf;
    PFN_vkCmdBindPipeline next_cmd_bind_pipe;
    PFN_vkCmdBindDescriptorSets next_cmd_bind_ds;
    PFN_vkCmdPushConstants next_cmd_push_const;
    PFN_vkCmdDispatch next_cmd_dispatch;
    PFN_vkCmdPipelineBarrier next_cmd_barrier;
    PFN_vkCmdCopyImage next_cmd_copy_image;
    PFN_vkCmdFillBuffer next_cmd_fill_buffer;

    PFN_vkCreateFence next_create_fence;
    PFN_vkDestroyFence next_destroy_fence;
    PFN_vkWaitForFences next_wait_fences;
    PFN_vkResetFences next_reset_fences;
    PFN_vkCreateSemaphore next_create_sem;
    PFN_vkDestroySemaphore next_destroy_sem;
    PFN_vkQueueSubmit next_queue_submit;

    VkSampler linear_sampler;
    VkDescriptorSetLayout dsl_downscale;
    VkDescriptorSetLayout dsl_confidence;
    VkDescriptorSetLayout dsl_interp;
    VkPipelineLayout pl_downscale;
    VkPipelineLayout pl_confidence;
    VkPipelineLayout pl_interp;
    VkPipeline pipe_downscale;
    VkPipeline pipe_confidence;
    VkPipeline pipe_interp;

    struct afmf_device *next;
} afmf_device_t;

typedef struct afmf_instance {
    void *key;
    VkInstance instance;
    uint32_t api_version;
    garnet_afmf_policy_decision policy;
    PFN_vkGetInstanceProcAddr next_gipa;
    PFN_vkDestroyInstance next_destroy_instance;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties next_get_queue_props;
    PFN_vkGetPhysicalDeviceMemoryProperties next_get_mem_props;
    PFN_vkGetPhysicalDeviceFormatProperties next_get_format_props;
    PFN_vkGetPhysicalDeviceProperties next_get_props;
    PFN_vkGetPhysicalDeviceProperties2 next_get_props2;
    struct afmf_instance *next;
} afmf_instance_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_swapchain_cond = PTHREAD_COND_INITIALIZER;
static afmf_instance_t *g_instances = NULL;
static afmf_device_t *g_devices = NULL;
static afmf_swapchain_t *g_swapchains = NULL;
static garnet_afmf_runtime_overrides_t g_overrides = {0};

void garnet_afmf_set_runtime_overrides(const garnet_afmf_runtime_overrides_t *overrides) {
    pthread_mutex_lock(&g_lock);
    if (overrides) {
        g_overrides = *overrides;
    } else {
        memset(&g_overrides, 0, sizeof(g_overrides));
    }
    pthread_mutex_unlock(&g_lock);
}

static inline void *dispatch_key(const void *handle) {
    return handle ? *(void *const *)handle : NULL;
}

static uint64_t afmf_now_ns(void) {
    if (g_overrides.clock_fn) {
        return g_overrides.clock_fn(g_overrides.clock_ctx);
    }
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static void afmf_detect_process_identity(
    char *bundle_id, size_t bid_cap,
    char *exec_path, size_t exec_cap
) {
    bundle_id[0] = '\0';
    exec_path[0] = '\0';

    if (g_overrides.bundle_id) {
        snprintf(bundle_id, bid_cap, "%s", g_overrides.bundle_id);
    }
    if (g_overrides.exec_path) {
        snprintf(exec_path, exec_cap, "%s", g_overrides.exec_path);
        return;
    }

#if defined(__APPLE__)
    uint32_t sz = (uint32_t)exec_cap;
    if (_NSGetExecutablePath(exec_path, &sz) != 0) {
        exec_path[0] = '\0';
    }
    if (!bundle_id[0]) {
        typedef void *(*cf_main_bundle_fn)(void);
        typedef void *(*cf_bundle_id_fn)(void *);
        typedef unsigned char (*cf_str_cstr_fn)(void *, char *, long, uint32_t);
        cf_main_bundle_fn get_main = (cf_main_bundle_fn)dlsym(RTLD_DEFAULT, "CFBundleGetMainBundle");
        cf_bundle_id_fn get_id = (cf_bundle_id_fn)dlsym(RTLD_DEFAULT, "CFBundleGetIdentifier");
        cf_str_cstr_fn to_cstr = (cf_str_cstr_fn)dlsym(RTLD_DEFAULT, "CFStringGetCString");
        if (get_main && get_id && to_cstr) {
            void *mb = get_main();
            void *cfid = mb ? get_id(mb) : NULL;
            if (cfid) {
                /* kCFStringEncodingUTF8 == 0x08000100 */
                if (!to_cstr(cfid, bundle_id, (long)bid_cap, 0x08000100u)) {
                    bundle_id[0] = '\0';
                }
            }
        }
    }
#else
    ssize_t n = readlink("/proc/self/exe", exec_path, exec_cap - 1u);
    if (n > 0) {
        exec_path[(size_t)n] = '\0';
    }
#endif
}

/* Reads regular non-symlink app-profiles.json safely (fail-closed on symlink or oversize). */
static bool afmf_read_profiles_file(const char *full_path, char **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0u;
    if (!full_path || !full_path[0]) return false;

    const char *slash = strrchr(full_path, '/');
    if (!slash || slash == full_path || !slash[1]) return false;

    size_t dir_len = (size_t)(slash - full_path);
    char *dir_path = (char *)malloc(dir_len + 1u);
    if (!dir_path) return false;
    memcpy(dir_path, full_path, dir_len);
    dir_path[dir_len] = '\0';

    int dir_fd = open(dir_path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    free(dir_path);
    if (dir_fd < 0) return false;

    int fd = openat(dir_fd, slash + 1, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    close(dir_fd);
    if (fd < 0) return false;

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        (uint64_t)st.st_size > GARNET_AFMF_MAX_PROFILE_BYTES) {
        close(fd);
        return false;
    }

    size_t expected = (size_t)st.st_size;
    char *buf = (char *)malloc(expected + 1u);
    if (!buf) {
        close(fd);
        return false;
    }

    size_t total = 0u;
    while (total < expected) {
        ssize_t r = read(fd, buf + total, expected - total);
        if (r > 0) {
            total += (size_t)r;
        } else if (r == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            free(buf);
            close(fd);
            return false;
        }
    }
    close(fd);
    buf[total] = '\0';
    *out_buf = buf;
    *out_len = total;
    return true;
}

static garnet_afmf_policy_decision afmf_evaluate_current_process(void) {
    const char *env_afmf = g_overrides.env_afmf ? g_overrides.env_afmf : getenv("GARNET_AFMF");
    const char *env_strict = g_overrides.env_afmf_strict ? g_overrides.env_afmf_strict : getenv("GARNET_AFMF_STRICT");

    char bundle_id[512];
    char exec_path[1024];
    afmf_detect_process_identity(bundle_id, sizeof(bundle_id), exec_path, sizeof(exec_path));

    /* Short-circuit without touching disk when env or WindowServer already decides. */
    if (garnet_afmf_is_windowserver(bundle_id, exec_path) || (env_afmf && env_afmf[0] != '\0')) {
        return garnet_afmf_evaluate_policy_json(env_afmf, env_strict, NULL, 0u, bundle_id, exec_path);
    }

    char path_buf[1024];
    const char *profiles_path = NULL;
    if (g_overrides.profiles_path) {
        profiles_path = g_overrides.profiles_path;
    } else {
        const char *home = getenv("HOME");
        if (home && home[0]) {
            int n = snprintf(path_buf, sizeof(path_buf),
                             "%s/Library/Application Support/Garnet/app-profiles.json", home);
            if (n > 0 && (size_t)n < sizeof(path_buf)) {
                profiles_path = path_buf;
            }
        }
    }

    char *json_buf = NULL;
    size_t json_len = 0u;
    if (profiles_path) {
        (void)afmf_read_profiles_file(profiles_path, &json_buf, &json_len);
    }
    garnet_afmf_policy_decision dec = garnet_afmf_evaluate_policy_json(
        env_afmf, env_strict, json_buf, json_len, bundle_id, exec_path);
    free(json_buf);
    return dec;
}

static afmf_instance_t *find_instance_locked(void *key) {
    for (afmf_instance_t *it = g_instances; it; it = it->next) {
        if (it->key == key) return it;
    }
    return NULL;
}

static afmf_device_t *find_device_locked(void *key) {
    for (afmf_device_t *it = g_devices; it; it = it->next) {
        if (it->key == key) return it;
    }
    return NULL;
}

static afmf_swapchain_t *find_swapchain_locked(VkSwapchainKHR sc) {
    for (afmf_swapchain_t *it = g_swapchains; it; it = it->next) {
        if (it->handle == sc) return it;
    }
    return NULL;
}

static uint32_t afmf_find_memory_type(
    const VkPhysicalDeviceMemoryProperties *props,
    uint32_t type_bits,
    VkMemoryPropertyFlags required
) {
    for (uint32_t i = 0u; i < props->memoryTypeCount; ++i) {
        if ((type_bits & (1u << i)) &&
            (props->memoryTypes[i].propertyFlags & required) == required) {
            return i;
        }
    }
    for (uint32_t i = 0u; i < 32u; ++i) {
        if (type_bits & (1u << i)) return i;
    }
    return 0u;
}

static void afmf_destroy_image_slot(afmf_device_t *dev, afmf_image_slot_t *slot) {
    if (slot->view != VK_NULL_HANDLE && dev->next_destroy_image_view) {
        dev->next_destroy_image_view(dev->device, slot->view, NULL);
    }
    if (slot->image != VK_NULL_HANDLE && dev->next_destroy_image) {
        dev->next_destroy_image(dev->device, slot->image, NULL);
    }
    if (slot->memory != VK_NULL_HANDLE && dev->next_free_mem) {
        dev->next_free_mem(dev->device, slot->memory, NULL);
    }
    memset(slot, 0, sizeof(*slot));
}

static bool afmf_create_image_slot(
    afmf_device_t *dev,
    VkFormat format,
    VkExtent2D extent,
    VkImageUsageFlags usage,
    afmf_image_slot_t *out
) {
    memset(out, 0, sizeof(*out));
    VkImageCreateInfo ici = {0};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent.width = extent.width > 0u ? extent.width : 1u;
    ici.extent.height = extent.height > 0u ? extent.height : 1u;
    ici.extent.depth = 1u;
    ici.mipLevels = 1u;
    ici.arrayLayers = 1u;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    if (dev->next_create_image(dev->device, &ici, NULL, &out->image) != VK_SUCCESS) {
        return false;
    }

    VkMemoryRequirements req = {0};
    dev->next_get_image_mem_reqs(dev->device, out->image, &req);
    VkMemoryAllocateInfo mai = {0};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size > 0u ? req.size : 4096u;
    mai.memoryTypeIndex = afmf_find_memory_type(
        &dev->mem_props, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

    if (dev->next_alloc_mem(dev->device, &mai, NULL, &out->memory) != VK_SUCCESS ||
        dev->next_bind_image_mem(dev->device, out->image, out->memory, 0u) != VK_SUCCESS) {
        afmf_destroy_image_slot(dev, out);
        return false;
    }

    VkImageViewCreateInfo ivci = {0};
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = out->image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = format;
    ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ivci.subresourceRange.levelCount = 1u;
    ivci.subresourceRange.layerCount = 1u;

    if (dev->next_create_image_view(dev->device, &ivci, NULL, &out->view) != VK_SUCCESS) {
        afmf_destroy_image_slot(dev, out);
        return false;
    }

    out->format = format;
    out->extent = (VkExtent2D){ ici.extent.width, ici.extent.height };
    return true;
}

static bool afmf_create_compute_pipeline(
    afmf_device_t *dev,
    const uint32_t *code,
    size_t code_size,
    VkDescriptorSetLayout dsl,
    uint32_t push_size,
    VkPipelineLayout *out_layout,
    VkPipeline *out_pipe
) {
    VkShaderModuleCreateInfo smci = {0};
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = code_size;
    smci.pCode = code;
    VkShaderModule mod = VK_NULL_HANDLE;
    if (dev->next_create_shader_module(dev->device, &smci, NULL, &mod) != VK_SUCCESS) {
        return false;
    }

    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0u, push_size };
    VkPipelineLayoutCreateInfo plci = {0};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1u;
    plci.pSetLayouts = &dsl;
    plci.pushConstantRangeCount = 1u;
    plci.pPushConstantRanges = &pcr;

    VkResult r = dev->next_create_pipe_layout(dev->device, &plci, NULL, out_layout);
    if (r != VK_SUCCESS) {
        dev->next_destroy_shader_module(dev->device, mod, NULL);
        return false;
    }

    VkComputePipelineCreateInfo cpci = {0};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = mod;
    cpci.stage.pName = "main";
    cpci.layout = *out_layout;

    r = dev->next_create_compute_pipes(dev->device, VK_NULL_HANDLE, 1u, &cpci, NULL, out_pipe);
    dev->next_destroy_shader_module(dev->device, mod, NULL);
    return r == VK_SUCCESS;
}

static void afmf_destroy_device_pipelines(afmf_device_t *dev) {
    if (dev->pipe_downscale != VK_NULL_HANDLE && dev->next_destroy_pipe) {
        dev->next_destroy_pipe(dev->device, dev->pipe_downscale, NULL);
    }
    if (dev->pipe_confidence != VK_NULL_HANDLE && dev->next_destroy_pipe) {
        dev->next_destroy_pipe(dev->device, dev->pipe_confidence, NULL);
    }
    if (dev->pipe_interp != VK_NULL_HANDLE && dev->next_destroy_pipe) {
        dev->next_destroy_pipe(dev->device, dev->pipe_interp, NULL);
    }
    if (dev->pl_downscale != VK_NULL_HANDLE && dev->next_destroy_pipe_layout) {
        dev->next_destroy_pipe_layout(dev->device, dev->pl_downscale, NULL);
    }
    if (dev->pl_confidence != VK_NULL_HANDLE && dev->next_destroy_pipe_layout) {
        dev->next_destroy_pipe_layout(dev->device, dev->pl_confidence, NULL);
    }
    if (dev->pl_interp != VK_NULL_HANDLE && dev->next_destroy_pipe_layout) {
        dev->next_destroy_pipe_layout(dev->device, dev->pl_interp, NULL);
    }
    if (dev->dsl_downscale != VK_NULL_HANDLE && dev->next_destroy_ds_layout) {
        dev->next_destroy_ds_layout(dev->device, dev->dsl_downscale, NULL);
    }
    if (dev->dsl_confidence != VK_NULL_HANDLE && dev->next_destroy_ds_layout) {
        dev->next_destroy_ds_layout(dev->device, dev->dsl_confidence, NULL);
    }
    if (dev->dsl_interp != VK_NULL_HANDLE && dev->next_destroy_ds_layout) {
        dev->next_destroy_ds_layout(dev->device, dev->dsl_interp, NULL);
    }
    if (dev->linear_sampler != VK_NULL_HANDLE && dev->next_destroy_sampler) {
        dev->next_destroy_sampler(dev->device, dev->linear_sampler, NULL);
    }
    dev->pipe_downscale = VK_NULL_HANDLE;
    dev->pipe_confidence = VK_NULL_HANDLE;
    dev->pipe_interp = VK_NULL_HANDLE;
    dev->pl_downscale = VK_NULL_HANDLE;
    dev->pl_confidence = VK_NULL_HANDLE;
    dev->pl_interp = VK_NULL_HANDLE;
    dev->dsl_downscale = VK_NULL_HANDLE;
    dev->dsl_confidence = VK_NULL_HANDLE;
    dev->dsl_interp = VK_NULL_HANDLE;
    dev->linear_sampler = VK_NULL_HANDLE;
    dev->compute_ready = false;
}

static bool afmf_init_device_pipelines(afmf_device_t *dev) {
    if (!dev->next_create_shader_module || !dev->next_destroy_shader_module ||
        !dev->next_create_ds_layout || !dev->next_destroy_ds_layout ||
        !dev->next_create_pipe_layout || !dev->next_destroy_pipe_layout ||
        !dev->next_create_compute_pipes || !dev->next_destroy_pipe ||
        !dev->next_create_sampler || !dev->next_destroy_sampler ||
        !dev->next_create_image || !dev->next_destroy_image ||
        !dev->next_get_image_mem_reqs || !dev->next_alloc_mem || !dev->next_free_mem ||
        !dev->next_bind_image_mem || !dev->next_create_image_view || !dev->next_destroy_image_view ||
        !dev->next_create_buffer || !dev->next_destroy_buffer ||
        !dev->next_get_buffer_mem_reqs || !dev->next_bind_buffer_mem ||
        !dev->next_map_mem || !dev->next_unmap_mem ||
        !dev->next_create_desc_pool || !dev->next_destroy_desc_pool ||
        !dev->next_alloc_desc_sets || !dev->next_update_desc_sets ||
        !dev->next_create_cmd_pool || !dev->next_destroy_cmd_pool ||
        !dev->next_alloc_cmd_bufs || !dev->next_begin_cmd_buf || !dev->next_end_cmd_buf ||
        !dev->next_reset_cmd_buf || !dev->next_cmd_bind_pipe || !dev->next_cmd_bind_ds ||
        !dev->next_cmd_push_const || !dev->next_cmd_dispatch || !dev->next_cmd_barrier ||
        !dev->next_cmd_copy_image || !dev->next_cmd_fill_buffer ||
        !dev->next_create_fence || !dev->next_destroy_fence ||
        !dev->next_wait_fences || !dev->next_reset_fences ||
        !dev->next_create_sem || !dev->next_destroy_sem || !dev->next_queue_submit) {
        return false;
    }

    VkSamplerCreateInfo sci = {0};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (dev->next_create_sampler(dev->device, &sci, NULL, &dev->linear_sampler) != VK_SUCCESS) {
        goto fail;
    }

    VkDescriptorSetLayoutBinding b_down[2] = {
        { 0u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { 1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1u, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
    };
    VkDescriptorSetLayoutCreateInfo dlci = {0};
    dlci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dlci.bindingCount = 2u;
    dlci.pBindings = b_down;
    if (dev->next_create_ds_layout(dev->device, &dlci, NULL, &dev->dsl_downscale) != VK_SUCCESS) {
        goto fail;
    }

    VkDescriptorSetLayoutBinding b_conf[4] = {
        { 0u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { 2u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1u, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { 3u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         1u, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
    };
    dlci.bindingCount = 4u;
    dlci.pBindings = b_conf;
    if (dev->next_create_ds_layout(dev->device, &dlci, NULL, &dev->dsl_confidence) != VK_SUCCESS) {
        goto fail;
    }

    VkDescriptorSetLayoutBinding b_interp[4] = {
        { 0u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { 2u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { 3u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1u, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
    };
    dlci.bindingCount = 4u;
    dlci.pBindings = b_interp;
    if (dev->next_create_ds_layout(dev->device, &dlci, NULL, &dev->dsl_interp) != VK_SUCCESS) {
        goto fail;
    }

    if (!afmf_create_compute_pipeline(dev, garnet_afmf_downscale_spv, garnet_afmf_downscale_spv_size,
                                      dev->dsl_downscale, sizeof(garnet_afmf_downscale_pc_t),
                                      &dev->pl_downscale, &dev->pipe_downscale) ||
        !afmf_create_compute_pipeline(dev, garnet_afmf_confidence_sad_spv, garnet_afmf_confidence_sad_spv_size,
                                      dev->dsl_confidence, sizeof(garnet_afmf_confidence_pc_t),
                                      &dev->pl_confidence, &dev->pipe_confidence) ||
        !afmf_create_compute_pipeline(dev, garnet_afmf_interpolate_spv, garnet_afmf_interpolate_spv_size,
                                      dev->dsl_interp, sizeof(garnet_afmf_interp_pc_t),
                                      &dev->pl_interp, &dev->pipe_interp)) {
        goto fail;
    }

    dev->compute_ready = true;
    return true;

fail:
    afmf_destroy_device_pipelines(dev);
    return false;
}

static void afmf_destroy_swapchain_resources(afmf_swapchain_t *sc) {
    afmf_device_t *dev = sc->dev;
    if (!dev) return;

    if (dev->next_device_wait_idle) {
        dev->next_device_wait_idle(dev->device);
    }

    if (sc->analysis_fence != VK_NULL_HANDLE && dev->next_destroy_fence) {
        dev->next_destroy_fence(dev->device, sc->analysis_fence, NULL);
    }
    if (sc->prep_fence != VK_NULL_HANDLE && dev->next_destroy_fence) {
        dev->next_destroy_fence(dev->device, sc->prep_fence, NULL);
    }
    if (sc->acquire_sem != VK_NULL_HANDLE && dev->next_destroy_sem) {
        dev->next_destroy_sem(dev->device, sc->acquire_sem, NULL);
    }
    if (sc->analysis_done_sem != VK_NULL_HANDLE && dev->next_destroy_sem) {
        dev->next_destroy_sem(dev->device, sc->analysis_done_sem, NULL);
    }
    if (sc->interp_done_sem != VK_NULL_HANDLE && dev->next_destroy_sem) {
        dev->next_destroy_sem(dev->device, sc->interp_done_sem, NULL);
    }
    if (sc->real_done_sem != VK_NULL_HANDLE && dev->next_destroy_sem) {
        dev->next_destroy_sem(dev->device, sc->real_done_sem, NULL);
    }
    if (sc->cmd_pool != VK_NULL_HANDLE && dev->next_destroy_cmd_pool) {
        dev->next_destroy_cmd_pool(dev->device, sc->cmd_pool, NULL);
    }
    if (sc->desc_pool != VK_NULL_HANDLE && dev->next_destroy_desc_pool) {
        dev->next_destroy_desc_pool(dev->device, sc->desc_pool, NULL);
    }
    if (sc->stats_mapped && sc->stats_mem != VK_NULL_HANDLE && dev->next_unmap_mem) {
        dev->next_unmap_mem(dev->device, sc->stats_mem);
    }
    if (sc->stats_buf != VK_NULL_HANDLE && dev->next_destroy_buffer) {
        dev->next_destroy_buffer(dev->device, sc->stats_buf, NULL);
    }
    if (sc->stats_mem != VK_NULL_HANDLE && dev->next_free_mem) {
        dev->next_free_mem(dev->device, sc->stats_mem, NULL);
    }

    if (sc->ml_ctx && sc->ml_backend && sc->ml_backend->destroy) {
        sc->ml_backend->destroy(sc->ml_ctx);
    }
    sc->ml_ctx = NULL;
    sc->ml_backend = NULL;
    if (sc->ext_plugin_slot) {
        garnet_plugin_afmf_release_slot(sc->ext_plugin_slot);
        sc->ext_plugin_slot = NULL;
    }
    if (sc->owns_fg_mutex) {
        garnet_fg_owner_release(GARNET_FG_OWNER_AFMF);
        sc->owns_fg_mutex = false;
    }

    afmf_destroy_image_slot(dev, &sc->prev_color);
    afmf_destroy_image_slot(dev, &sc->curr_color);
    afmf_destroy_image_slot(dev, &sc->prev_luma);
    afmf_destroy_image_slot(dev, &sc->curr_luma);
    afmf_destroy_image_slot(dev, &sc->flow_conf);
    afmf_destroy_image_slot(dev, &sc->interp_color);

    free(sc->images);
    sc->images = NULL;
    sc->image_count = 0u;
    sc->stats_mapped = NULL;
    sc->stats_buf = VK_NULL_HANDLE;
    sc->stats_mem = VK_NULL_HANDLE;
    sc->desc_pool = VK_NULL_HANDLE;
    sc->cmd_pool = VK_NULL_HANDLE;
    sc->analysis_fence = VK_NULL_HANDLE;
    sc->analysis_fence_pending = false;
    sc->prep_fence = VK_NULL_HANDLE;
    sc->acquire_sem = VK_NULL_HANDLE;
    sc->analysis_done_sem = VK_NULL_HANDLE;
    sc->interp_done_sem = VK_NULL_HANDLE;
    sc->real_done_sem = VK_NULL_HANDLE;
    sc->resources_ready = false;
}

static VkFormat afmf_storage_format_for_swapchain(const afmf_device_t *dev, VkFormat swapchain_fmt) {
    VkFormat storage_fmt = VK_FORMAT_UNDEFINED;
    switch (swapchain_fmt) {
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
        storage_fmt = VK_FORMAT_R8G8B8A8_UNORM;
        break;
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
        storage_fmt = VK_FORMAT_B8G8R8A8_UNORM;
        break;
    default:
        return VK_FORMAT_UNDEFINED;
    }

    if (dev && dev->next_get_format_props && dev->physical_device != VK_NULL_HANDLE) {
        VkFormatProperties fp = {0};
        dev->next_get_format_props(dev->physical_device, storage_fmt, &fp);
        const VkFormatFeatureFlags required =
            VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
            VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
            VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        if ((fp.optimalTilingFeatures & required) != required) {
            return VK_FORMAT_UNDEFINED;
        }
    }
    return storage_fmt;
}

static bool afmf_init_swapchain_resources(afmf_swapchain_t *sc) {
    afmf_device_t *dev = sc->dev;
    if (!dev->compute_ready || sc->extent.width == 0u || sc->extent.height == 0u) {
        return false;
    }

    VkFormat color_fmt = afmf_storage_format_for_swapchain(dev, sc->format);
    if (color_fmt == VK_FORMAT_UNDEFINED) {
        return false;
    }

    VkExtent2D full = sc->extent;
    VkExtent2D luma = { full.width > 1u ? full.width / 2u : 1u,
                        full.height > 1u ? full.height / 2u : 1u };
    VkExtent2D grid = { (luma.width + 3u) / 4u, (luma.height + 3u) / 4u };
    if (grid.width == 0u) grid.width = 1u;
    if (grid.height == 0u) grid.height = 1u;

    VkImageUsageFlags color_usage =
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImageUsageFlags luma_usage =
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    VkImageUsageFlags interp_usage =
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

    if (!afmf_create_image_slot(dev, color_fmt, full, color_usage, &sc->prev_color) ||
        !afmf_create_image_slot(dev, color_fmt, full, color_usage, &sc->curr_color) ||
        !afmf_create_image_slot(dev, VK_FORMAT_R16_SFLOAT, luma, luma_usage, &sc->prev_luma) ||
        !afmf_create_image_slot(dev, VK_FORMAT_R16_SFLOAT, luma, luma_usage, &sc->curr_luma) ||
        !afmf_create_image_slot(dev, VK_FORMAT_R16G16B16A16_SFLOAT, grid, luma_usage, &sc->flow_conf) ||
        !afmf_create_image_slot(dev, color_fmt, full, interp_usage, &sc->interp_color)) {
        goto fail;
    }

    VkBufferCreateInfo bci = {0};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = sizeof(garnet_afmf_gpu_stats_t);
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (dev->next_create_buffer(dev->device, &bci, NULL, &sc->stats_buf) != VK_SUCCESS) {
        goto fail;
    }
    VkMemoryRequirements breq = {0};
    dev->next_get_buffer_mem_reqs(dev->device, sc->stats_buf, &breq);
    VkMemoryAllocateInfo bmai = {0};
    bmai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    bmai.allocationSize = breq.size > 0u ? breq.size : sizeof(garnet_afmf_gpu_stats_t);
    bmai.memoryTypeIndex = afmf_find_memory_type(
        &dev->mem_props, breq.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (dev->next_alloc_mem(dev->device, &bmai, NULL, &sc->stats_mem) != VK_SUCCESS ||
        dev->next_bind_buffer_mem(dev->device, sc->stats_buf, sc->stats_mem, 0u) != VK_SUCCESS) {
        goto fail;
    }
    void *mapped = NULL;
    if (dev->next_map_mem(dev->device, sc->stats_mem, 0u, sizeof(garnet_afmf_gpu_stats_t), 0u, &mapped) != VK_SUCCESS ||
        !mapped) {
        goto fail;
    }
    sc->stats_mapped = (garnet_afmf_gpu_stats_t *)mapped;
    memset(sc->stats_mapped, 0, sizeof(*sc->stats_mapped));

    VkDescriptorPoolSize sizes[3] = {
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 7u },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          4u },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         1u },
    };
    VkDescriptorPoolCreateInfo dpci = {0};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = 4u;
    dpci.poolSizeCount = 3u;
    dpci.pPoolSizes = sizes;
    if (dev->next_create_desc_pool(dev->device, &dpci, NULL, &sc->desc_pool) != VK_SUCCESS) {
        goto fail;
    }

    VkDescriptorSetLayout layouts[4] = {
        dev->dsl_downscale, dev->dsl_downscale, dev->dsl_confidence, dev->dsl_interp
    };
    VkDescriptorSet sets[4] = {0};
    VkDescriptorSetAllocateInfo dsai = {0};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = sc->desc_pool;
    dsai.descriptorSetCount = 4u;
    dsai.pSetLayouts = layouts;
    if (dev->next_alloc_desc_sets(dev->device, &dsai, sets) != VK_SUCCESS) {
        goto fail;
    }
    sc->ds_downscale_prev = sets[0];
    sc->ds_downscale_curr = sets[1];
    sc->ds_confidence = sets[2];
    sc->ds_interp = sets[3];

    VkDescriptorImageInfo img_prev_col = { dev->linear_sampler, sc->prev_color.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo img_curr_col = { dev->linear_sampler, sc->curr_color.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo img_prev_lum_w = { VK_NULL_HANDLE, sc->prev_luma.view, VK_IMAGE_LAYOUT_GENERAL };
    VkDescriptorImageInfo img_curr_lum_w = { VK_NULL_HANDLE, sc->curr_luma.view, VK_IMAGE_LAYOUT_GENERAL };
    VkDescriptorImageInfo img_prev_lum_r = { dev->linear_sampler, sc->prev_luma.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo img_curr_lum_r = { dev->linear_sampler, sc->curr_luma.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo img_flow_w = { VK_NULL_HANDLE, sc->flow_conf.view, VK_IMAGE_LAYOUT_GENERAL };
    VkDescriptorImageInfo img_flow_r = { dev->linear_sampler, sc->flow_conf.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo img_interp_w = { VK_NULL_HANDLE, sc->interp_color.view, VK_IMAGE_LAYOUT_GENERAL };
    VkDescriptorBufferInfo buf_stats = { sc->stats_buf, 0u, sizeof(garnet_afmf_gpu_stats_t) };

    VkWriteDescriptorSet writes[12];
    memset(writes, 0, sizeof(writes));
    for (uint32_t i = 0u; i < 12u; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].descriptorCount = 1u;
    }
    writes[0].dstSet = sc->ds_downscale_prev; writes[0].dstBinding = 0u; writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; writes[0].pImageInfo = &img_prev_col;
    writes[1].dstSet = sc->ds_downscale_prev; writes[1].dstBinding = 1u; writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;          writes[1].pImageInfo = &img_prev_lum_w;
    writes[2].dstSet = sc->ds_downscale_curr; writes[2].dstBinding = 0u; writes[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; writes[2].pImageInfo = &img_curr_col;
    writes[3].dstSet = sc->ds_downscale_curr; writes[3].dstBinding = 1u; writes[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;          writes[3].pImageInfo = &img_curr_lum_w;
    writes[4].dstSet = sc->ds_confidence;     writes[4].dstBinding = 0u; writes[4].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; writes[4].pImageInfo = &img_prev_lum_r;
    writes[5].dstSet = sc->ds_confidence;     writes[5].dstBinding = 1u; writes[5].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; writes[5].pImageInfo = &img_curr_lum_r;
    writes[6].dstSet = sc->ds_confidence;     writes[6].dstBinding = 2u; writes[6].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;          writes[6].pImageInfo = &img_flow_w;
    writes[7].dstSet = sc->ds_confidence;     writes[7].dstBinding = 3u; writes[7].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;         writes[7].pBufferInfo = &buf_stats;
    writes[8].dstSet = sc->ds_interp;         writes[8].dstBinding = 0u; writes[8].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; writes[8].pImageInfo = &img_prev_col;
    writes[9].dstSet = sc->ds_interp;         writes[9].dstBinding = 1u; writes[9].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; writes[9].pImageInfo = &img_curr_col;
    writes[10].dstSet = sc->ds_interp;        writes[10].dstBinding = 2u; writes[10].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; writes[10].pImageInfo = &img_flow_r;
    writes[11].dstSet = sc->ds_interp;        writes[11].dstBinding = 3u; writes[11].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;          writes[11].pImageInfo = &img_interp_w;
    dev->next_update_desc_sets(dev->device, 12u, writes, 0u, NULL);

    VkCommandPoolCreateInfo cpci = {0};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = dev->compute_queue_family;
    if (dev->next_create_cmd_pool(dev->device, &cpci, NULL, &sc->cmd_pool) != VK_SUCCESS) {
        goto fail;
    }

    VkCommandBuffer bufs[2] = {0};
    VkCommandBufferAllocateInfo cbai = {0};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = sc->cmd_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 2u;
    if (dev->next_alloc_cmd_bufs(dev->device, &cbai, bufs) != VK_SUCCESS) {
        goto fail;
    }
    sc->cmd_analysis = bufs[0];
    sc->cmd_prep = bufs[1];

    VkFenceCreateInfo fci = {0};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkSemaphoreCreateInfo smci = {0};
    smci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    if (dev->next_create_fence(dev->device, &fci, NULL, &sc->analysis_fence) != VK_SUCCESS ||
        dev->next_create_fence(dev->device, &fci, NULL, &sc->prep_fence) != VK_SUCCESS ||
        dev->next_create_sem(dev->device, &smci, NULL, &sc->acquire_sem) != VK_SUCCESS ||
        dev->next_create_sem(dev->device, &smci, NULL, &sc->analysis_done_sem) != VK_SUCCESS ||
        dev->next_create_sem(dev->device, &smci, NULL, &sc->interp_done_sem) != VK_SUCCESS ||
        dev->next_create_sem(dev->device, &smci, NULL, &sc->real_done_sem) != VK_SUCCESS) {
        goto fail;
    }

    char bundle_id[512];
    char exec_path[1024];
    afmf_detect_process_identity(bundle_id, sizeof(bundle_id), exec_path, sizeof(exec_path));
    garnet_fx_resolved_config_t fx_cfg;
    if (g_overrides.fx_config_path) {
        garnet_fx_env_inputs_t fx_env = {
            .metalfx_backend  = getenv("GARNET_METALFX_BACKEND"),
            .metalfx_upscaler = getenv("GARNET_METALFX_UPSCALER"),
            .metalfx_framegen = getenv("GARNET_METALFX_FRAMEGEN"),
            .plugin_id        = getenv("GARNET_FX_PLUGIN_ID"),
            .mlfg_enable      = getenv("GARNET_MLFG_ENABLE"),
        };
        fx_cfg = garnet_fx_config_load_from_paths(
            false, bundle_id, exec_path, &fx_env,
            g_overrides.fx_config_path, g_overrides.profiles_path, NULL, NULL);
    } else {
        fx_cfg = garnet_fx_config_load_for_process(false, bundle_id, exec_path);
    }
    sc->fx_framegen_disabled = (fx_cfg.framegen == GARNET_FX_FRAMEGEN_OFF);

    if (!sc->fx_framegen_disabled) {
        sc->owns_fg_mutex = garnet_fg_owner_acquire(GARNET_FG_OWNER_AFMF);
    } else {
        sc->owns_fg_mutex = false;
    }

    sc->ml_backend = g_overrides.ml_backend;
    if (!sc->ml_backend && sc->owns_fg_mutex &&
        fx_cfg.plugin_id[0] &&
        (fx_cfg.framegen == GARNET_FX_FRAMEGEN_PLUGIN || fx_cfg.framegen == GARNET_FX_FRAMEGEN_AUTO)) {
        garnet_plugin_load_opts_t popts = {0};
        popts.plugins_dir = g_overrides.plugins_dir;
        popts.host_features = dev->host_features;
        popts.required_capabilities = GARNET_FG_CAP_COLOR_ONLY;
        if (garnet_plugin_afmf_acquire_backend(
                fx_cfg.plugin_id, &popts, &sc->ext_plugin_backend, &sc->ext_plugin_slot) == GARNET_PLUGIN_LOAD_OK) {
            sc->ml_backend = &sc->ext_plugin_backend;
        }
    }
    if (!sc->fx_framegen_disabled && sc->ml_backend &&
        sc->ml_backend->create && sc->ml_backend->dispatch && sc->ml_backend->destroy) {
        garnet_fx_vk_host_t ml_host = {0};
        ml_host.abi_version = GARNET_FX_PROVIDER_ABI_VERSION;
        ml_host.struct_size = (uint32_t)sizeof(ml_host);
        ml_host.instance = dev->instance;
        ml_host.physical_device = dev->physical_device;
        ml_host.device = dev->device;
        ml_host.queue = dev->compute_queue;
        ml_host.queue_family = dev->compute_queue_family;
        ml_host.get_instance_proc_addr = dev->next_gipa;
        ml_host.get_device_proc_addr = dev->next_gdpa;
        ml_host.host_features = dev->host_features;
        ml_host.vk_api_version = dev->vk_api_version ? dev->vk_api_version : VK_API_VERSION_1_2;
        ml_host.subgroup_size = dev->subgroup_size ? dev->subgroup_size : 32u;
        ml_host.min_subgroup_size = dev->min_subgroup_size ? dev->min_subgroup_size : ml_host.subgroup_size;
        ml_host.max_subgroup_size = dev->max_subgroup_size ? dev->max_subgroup_size : ml_host.subgroup_size;
        sc->ml_ctx = sc->ml_backend->create(&ml_host, sc->extent.width, sc->extent.height, sc->format, 2u);
    }

    sc->resources_ready = true;
    return true;

fail:
    afmf_destroy_swapchain_resources(sc);
    return false;
}

static void afmf_cmd_transition(
    afmf_device_t *dev,
    VkCommandBuffer cmd,
    VkImage image,
    VkImageLayout old_layout,
    VkImageLayout new_layout,
    VkAccessFlags src_access,
    VkAccessFlags dst_access,
    VkPipelineStageFlags src_stage,
    VkPipelineStageFlags dst_stage
) {
    VkImageMemoryBarrier b = {0};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.oldLayout = old_layout;
    b.newLayout = new_layout;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1u;
    b.subresourceRange.layerCount = 1u;
    dev->next_cmd_barrier(cmd, src_stage, dst_stage, 0u, 0u, NULL, 0u, NULL, 1u, &b);
}

static void afmf_cmd_copy_full(
    afmf_device_t *dev,
    VkCommandBuffer cmd,
    VkImage src,
    VkImage dst,
    VkExtent2D extent
) {
    VkImageCopy region = {0};
    region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.srcSubresource.layerCount = 1u;
    region.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.dstSubresource.layerCount = 1u;
    region.extent = (VkExtent3D){ extent.width, extent.height, 1u };
    dev->next_cmd_copy_image(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &region);
}

static bool afmf_submit_history_seed(
    afmf_device_t *dev,
    afmf_swapchain_t *sc,
    VkQueue fallback_queue,
    VkImage curr_img,
    uint32_t wait_count,
    const VkSemaphore *wait_sems
) {
    VkQueue submit_q = dev->compute_queue ? dev->compute_queue : fallback_queue;
    if (!submit_q) return false;

    VkCommandBuffer cmd = sc->cmd_prep;
    dev->next_reset_cmd_buf(cmd, 0u);
    VkCommandBufferBeginInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (dev->next_begin_cmd_buf(cmd, &bi) != VK_SUCCESS) return false;

    afmf_cmd_transition(dev, cmd, curr_img, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                        VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    afmf_cmd_transition(dev, cmd, sc->prev_color.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        0u, VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    afmf_cmd_copy_full(dev, cmd, curr_img, sc->prev_color.image, sc->extent);
    afmf_cmd_transition(dev, cmd, sc->prev_color.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    afmf_cmd_transition(dev, cmd, curr_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                        VK_ACCESS_TRANSFER_READ_BIT, 0u,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    if (dev->next_end_cmd_buf(cmd) != VK_SUCCESS) return false;

    VkPipelineStageFlags stack_stages[8];
    VkPipelineStageFlags *wait_stages = stack_stages;
    if (wait_count > 8u) {
        wait_stages = (VkPipelineStageFlags *)malloc(wait_count * sizeof(*wait_stages));
        if (!wait_stages) return false;
    }
    for (uint32_t i = 0u; i < wait_count; ++i) {
        wait_stages[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    }

    dev->next_reset_fences(dev->device, 1u, &sc->prep_fence);
    VkSubmitInfo si = {0};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = wait_count;
    si.pWaitSemaphores = wait_sems;
    si.pWaitDstStageMask = wait_count ? wait_stages : NULL;
    si.commandBufferCount = 1u;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1u;
    si.pSignalSemaphores = &sc->real_done_sem;
    VkResult r = dev->next_queue_submit(submit_q, 1u, &si, sc->prep_fence);
    if (wait_stages != stack_stages) free(wait_stages);
    if (r != VK_SUCCESS) return false;

    dev->next_wait_fences(dev->device, 1u, &sc->prep_fence, VK_TRUE, UINT64_C(50000000));
    sc->has_prev_frame = true;
    return true;
}

static bool afmf_submit_analysis(
    afmf_device_t *dev,
    afmf_swapchain_t *sc,
    VkQueue fallback_queue,
    VkImage curr_img,
    uint32_t wait_count,
    const VkSemaphore *wait_sems,
    garnet_afmf_frame_metrics *out_metrics
) {
    VkQueue submit_q = dev->compute_queue ? dev->compute_queue : fallback_queue;
    if (!submit_q) return false;

    /* Do not reuse the command buffer and fence of an analysis that is still running. */
    if (sc->analysis_fence_pending) {
        if (dev->next_wait_fences(dev->device, 1u, &sc->analysis_fence, VK_TRUE, UINT64_C(50000000)) != VK_SUCCESS) {
            return false;
        }
        sc->analysis_fence_pending = false;
    }

    VkCommandBuffer cmd = sc->cmd_analysis;
    dev->next_reset_cmd_buf(cmd, 0u);
    VkCommandBufferBeginInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (dev->next_begin_cmd_buf(cmd, &bi) != VK_SUCCESS) return false;

    afmf_cmd_transition(dev, cmd, curr_img, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                        VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    afmf_cmd_transition(dev, cmd, sc->curr_color.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        0u, VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    afmf_cmd_copy_full(dev, cmd, curr_img, sc->curr_color.image, sc->extent);
    afmf_cmd_transition(dev, cmd, sc->curr_color.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    afmf_cmd_transition(dev, cmd, curr_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                        VK_ACCESS_TRANSFER_READ_BIT, 0u,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);

    afmf_cmd_transition(dev, cmd, sc->prev_luma.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                        0u, VK_ACCESS_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    afmf_cmd_transition(dev, cmd, sc->curr_luma.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                        0u, VK_ACCESS_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    garnet_afmf_downscale_pc_t dpc = {
        sc->curr_luma.extent.width,
        sc->curr_luma.extent.height,
        1u,
        0u
    };
    uint32_t dgx = (dpc.dst_w + 7u) / 8u;
    uint32_t dgy = (dpc.dst_h + 7u) / 8u;

    dev->next_cmd_bind_pipe(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dev->pipe_downscale);
    dev->next_cmd_push_const(cmd, dev->pl_downscale, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(dpc), &dpc);
    dev->next_cmd_bind_ds(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dev->pl_downscale, 0u, 1u, &sc->ds_downscale_prev, 0u, NULL);
    dev->next_cmd_dispatch(cmd, dgx, dgy, 1u);
    dev->next_cmd_bind_ds(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dev->pl_downscale, 0u, 1u, &sc->ds_downscale_curr, 0u, NULL);
    dev->next_cmd_dispatch(cmd, dgx, dgy, 1u);

    afmf_cmd_transition(dev, cmd, sc->prev_luma.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    afmf_cmd_transition(dev, cmd, sc->curr_luma.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    afmf_cmd_transition(dev, cmd, sc->flow_conf.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                        0u, VK_ACCESS_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    dev->next_cmd_fill_buffer(cmd, sc->stats_buf, 0u, sizeof(garnet_afmf_gpu_stats_t), 0u);
    VkMemoryBarrier mb = {
        VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT
    };
    dev->next_cmd_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          0u, 1u, &mb, 0u, NULL, 0u, NULL);

    garnet_afmf_confidence_pc_t cpc = {
        sc->flow_conf.extent.width,
        sc->flow_conf.extent.height,
        1.0f / (float)sc->curr_luma.extent.width,
        1.0f / (float)sc->curr_luma.extent.height,
        3.5f,
        sc->guard_cfg.max_sad_delta
    };
    dev->next_cmd_bind_pipe(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dev->pipe_confidence);
    dev->next_cmd_bind_ds(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dev->pl_confidence, 0u, 1u, &sc->ds_confidence, 0u, NULL);
    dev->next_cmd_push_const(cmd, dev->pl_confidence, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(cpc), &cpc);
    dev->next_cmd_dispatch(cmd, (cpc.grid_w + 7u) / 8u, (cpc.grid_h + 7u) / 8u, 1u);

    afmf_cmd_transition(dev, cmd, sc->flow_conf.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    if (dev->next_end_cmd_buf(cmd) != VK_SUCCESS) return false;

    VkPipelineStageFlags stack_stages[8];
    VkPipelineStageFlags *wait_stages = stack_stages;
    if (wait_count > 8u) {
        wait_stages = (VkPipelineStageFlags *)malloc(wait_count * sizeof(*wait_stages));
        if (!wait_stages) return false;
    }
    for (uint32_t i = 0u; i < wait_count; ++i) {
        wait_stages[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    }

    dev->next_reset_fences(dev->device, 1u, &sc->analysis_fence);
    VkSubmitInfo si = {0};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = wait_count;
    si.pWaitSemaphores = wait_sems;
    si.pWaitDstStageMask = wait_count ? wait_stages : NULL;
    si.commandBufferCount = 1u;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1u;
    si.pSignalSemaphores = &sc->analysis_done_sem;

    VkResult r = dev->next_queue_submit(submit_q, 1u, &si, sc->analysis_fence);
    if (wait_stages != stack_stages) free(wait_stages);
    if (r != VK_SUCCESS) return false;

    if (dev->next_wait_fences(dev->device, 1u, &sc->analysis_fence, VK_TRUE, UINT64_C(50000000)) != VK_SUCCESS) {
        /* The wait semaphores are consumed by the submit, so the caller must not wait on them again. The results
         * are not there yet: report a scene cut, which skips interpolation. */
        sc->analysis_fence_pending = true;
        out_metrics->flow_confidence = 0.0f;
        out_metrics->scd_triggered = true;
        return true;
    }

    garnet_afmf_gpu_stats_t s = *sc->stats_mapped;
    if (s.total_blocks > 0u) {
        float denom = 1024.0f * (float)s.total_blocks;
        out_metrics->sad_delta = (float)s.sum_sad_fixed / denom;
        out_metrics->flow_confidence = (float)s.sum_conf_fixed / denom;
        out_metrics->high_vel_ratio = (float)s.high_vel_blocks / (float)s.total_blocks;
        out_metrics->scd_triggered = (s.scd_flag != 0u);
    } else {
        out_metrics->flow_confidence = 1.0f;
        out_metrics->sad_delta = 0.0f;
        out_metrics->high_vel_ratio = 0.0f;
        out_metrics->scd_triggered = false;
    }
    return true;
}

static bool afmf_submit_finalize_frame(
    afmf_device_t *dev,
    afmf_swapchain_t *sc,
    VkQueue fallback_queue,
    bool do_interp,
    uint64_t dt_ns,
    VkImage interp_swap_img
) {
    VkQueue submit_q = dev->compute_queue ? dev->compute_queue : fallback_queue;
    if (!submit_q) return false;

    if (sc->prep_fence_pending) {
        dev->next_wait_fences(dev->device, 1u, &sc->prep_fence, VK_TRUE, UINT64_C(50000000));
        sc->prep_fence_pending = false;
    }

    VkCommandBuffer cmd = sc->cmd_prep;
    dev->next_reset_cmd_buf(cmd, 0u);
    VkCommandBufferBeginInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (dev->next_begin_cmd_buf(cmd, &bi) != VK_SUCCESS) return false;

    if (do_interp) {
        afmf_cmd_transition(dev, cmd, sc->interp_color.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                            0u, VK_ACCESS_SHADER_WRITE_BIT,
                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

        bool ml_dispatched = false;
        if (sc->ml_backend && sc->ml_ctx && sc->ml_backend->dispatch) {
            const garnet_fx_image_t prev_img = {
                sc->prev_color.image, sc->prev_color.view, sc->prev_color.format,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, sc->prev_color.extent
            };
            const garnet_fx_image_t curr_img = {
                sc->curr_color.image, sc->curr_color.view, sc->curr_color.format,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, sc->curr_color.extent
            };
            const garnet_fx_image_t out_img = {
                sc->interp_color.image, sc->interp_color.view, sc->interp_color.format,
                VK_IMAGE_LAYOUT_GENERAL, sc->interp_color.extent
            };
            const float delta_time_seconds = (float)((double)dt_ns * 1e-9);
            garnet_afmf_ml_confidence_t ml_conf = {0};
            if (sc->ml_backend->dispatch(sc->ml_ctx, cmd, &prev_img, &curr_img, &out_img,
                                         sc->extent.width, sc->extent.height,
                                         0.5f, delta_time_seconds, &ml_conf) == VK_SUCCESS) {
                ml_dispatched = true;
            }
        }
        if (!ml_dispatched) {
            garnet_afmf_interp_pc_t ipc = {
                sc->extent.width,
                sc->extent.height,
                1.0f / (float)sc->extent.width,
                1.0f / (float)sc->extent.height,
                sc->guard_cfg.min_flow_confidence,
                0.012f
            };
            dev->next_cmd_bind_pipe(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dev->pipe_interp);
            dev->next_cmd_bind_ds(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dev->pl_interp, 0u, 1u, &sc->ds_interp, 0u, NULL);
            dev->next_cmd_push_const(cmd, dev->pl_interp, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(ipc), &ipc);
            dev->next_cmd_dispatch(cmd, (sc->extent.width + 7u) / 8u, (sc->extent.height + 7u) / 8u, 1u);
        }

        afmf_cmd_transition(dev, cmd, sc->interp_color.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        afmf_cmd_transition(dev, cmd, interp_swap_img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            0u, VK_ACCESS_TRANSFER_WRITE_BIT,
                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        afmf_cmd_copy_full(dev, cmd, sc->interp_color.image, interp_swap_img, sc->extent);
        afmf_cmd_transition(dev, cmd, interp_swap_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                            VK_ACCESS_TRANSFER_WRITE_BIT, 0u,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    }

    /* Roll curr_color into prev_color for the next frame's optical-flow history. */
    afmf_cmd_transition(dev, cmd, sc->curr_color.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    afmf_cmd_transition(dev, cmd, sc->prev_color.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    afmf_cmd_copy_full(dev, cmd, sc->curr_color.image, sc->prev_color.image, sc->extent);
    afmf_cmd_transition(dev, cmd, sc->prev_color.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    if (dev->next_end_cmd_buf(cmd) != VK_SUCCESS) return false;

    VkSemaphore wait_sems[2] = { sc->analysis_done_sem, sc->acquire_sem };
    VkPipelineStageFlags wait_stages[2] = { VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT };
    VkSemaphore sig_sems[2] = { sc->real_done_sem, sc->interp_done_sem };

    dev->next_reset_fences(dev->device, 1u, &sc->prep_fence);
    VkSubmitInfo si = {0};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = do_interp ? 2u : 1u;
    si.pWaitSemaphores = wait_sems;
    si.pWaitDstStageMask = wait_stages;
    si.commandBufferCount = 1u;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = do_interp ? 2u : 1u;
    si.pSignalSemaphores = sig_sems;

    VkResult sr = dev->next_queue_submit(submit_q, 1u, &si, sc->prep_fence);
    if (sr == VK_SUCCESS) {
        sc->prep_fence_pending = true;
    }
    return sr == VK_SUCCESS;
}

static void afmf_refresh_swapchain_hz(afmf_device_t *dev, afmf_swapchain_t *sc) {
    if (!dev->has_present_timing || !dev->next_get_swapchain_timing_props) {
        return;
    }
    VkSwapchainTimingPropertiesEXT props = {0};
    props.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_TIMING_PROPERTIES_EXT;
    uint64_t counter = 0u;
    if (dev->next_get_swapchain_timing_props(dev->device, sc->handle, &props, &counter) == VK_SUCCESS &&
        props.refreshDuration > 0u) {
        sc->display_refresh_hz = (float)(1e9 / (double)props.refreshDuration);
    }
}

/* ---- Hooked Vulkan entrypoints ---- */

static VKAPI_ATTR VkResult VKAPI_CALL afmf_CreateSwapchainKHR(
    VkDevice device,
    const VkSwapchainCreateInfoKHR *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkSwapchainKHR *pSwapchain
) {
    pthread_mutex_lock(&g_lock);
    afmf_device_t *dev = find_device_locked(dispatch_key(device));
    pthread_mutex_unlock(&g_lock);

    if (!dev || !dev->next_create_swapchain) return VK_ERROR_INITIALIZATION_FAILED;
    if (!dev->active) {
        return dev->next_create_swapchain(device, pCreateInfo, pAllocator, pSwapchain);
    }

    VkSwapchainCreateInfoKHR ci = *pCreateInfo;
    bool augmented = false;
    bool fell_back_no_transfer = false;
    const VkImageUsageFlags required_transfer =
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const bool orig_has_transfer =
        (pCreateInfo->imageUsage & required_transfer) == required_transfer;
    const VkFormat storage_fmt = afmf_storage_format_for_swapchain(dev, pCreateInfo->imageFormat);
    if (dev->compute_ready && storage_fmt != VK_FORMAT_UNDEFINED) {
        ci.imageUsage |= required_transfer;
        if (ci.minImageCount < 3u) ci.minImageCount = 3u;
        augmented = true;
    }

    VkResult r = dev->next_create_swapchain(device, &ci, pAllocator, pSwapchain);
    if (r != VK_SUCCESS && augmented) {
        r = dev->next_create_swapchain(device, pCreateInfo, pAllocator, pSwapchain);
        if (!orig_has_transfer) {
            fell_back_no_transfer = true;
        }
    }
    if (r != VK_SUCCESS) return r;

    afmf_swapchain_t *sc = (afmf_swapchain_t *)calloc(1u, sizeof(*sc));
    if (!sc) return VK_SUCCESS; /* Fail-open: swapchain works without AFMF tracking. */

    sc->handle = *pSwapchain;
    sc->dev = dev;
    sc->format = pCreateInfo->imageFormat;
    sc->extent = pCreateInfo->imageExtent;
    sc->guard_cfg = garnet_afmf_guard_config_default(dev->strict);
    if (g_overrides.recover_stable_frames_override > 0u) {
        sc->guard_cfg.recover_stable_frames = g_overrides.recover_stable_frames_override;
    }
    garnet_afmf_guard_reset(&sc->guard_state);

    if (dev->next_get_swapchain_images) {
        uint32_t count = 0u;
        if (dev->next_get_swapchain_images(device, sc->handle, &count, NULL) == VK_SUCCESS && count > 0u) {
            sc->images = (VkImage *)calloc(count, sizeof(VkImage));
            if (sc->images &&
                dev->next_get_swapchain_images(device, sc->handle, &count, sc->images) == VK_SUCCESS) {
                sc->image_count = count;
            } else {
                free(sc->images);
                sc->images = NULL;
            }
        }
    }

    afmf_refresh_swapchain_hz(dev, sc);
    if (sc->image_count >= 2u && !fell_back_no_transfer && storage_fmt != VK_FORMAT_UNDEFINED) {
        (void)afmf_init_swapchain_resources(sc);
    }

    pthread_mutex_lock(&g_lock);
    sc->next = g_swapchains;
    g_swapchains = sc;
    pthread_mutex_unlock(&g_lock);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL afmf_DestroySwapchainKHR(
    VkDevice device,
    VkSwapchainKHR swapchain,
    const VkAllocationCallbacks *pAllocator
) {
    pthread_mutex_lock(&g_lock);
    afmf_device_t *dev = find_device_locked(dispatch_key(device));
    afmf_swapchain_t *found = NULL;
    afmf_swapchain_t **pp = &g_swapchains;
    while (*pp) {
        if ((*pp)->handle == swapchain) {
            found = *pp;
            *pp = found->next;
            found->destroyed = true;
            break;
        }
        pp = &(*pp)->next;
    }
    while (found && found->in_flight_presents > 0u) {
        pthread_cond_wait(&g_swapchain_cond, &g_lock);
    }
    pthread_mutex_unlock(&g_lock);

    if (found) {
        afmf_destroy_swapchain_resources(found);
        free(found);
    }
    if (dev && dev->next_destroy_swapchain) {
        dev->next_destroy_swapchain(device, swapchain, pAllocator);
    }
}

static void afmf_drain_acquire_semaphore(afmf_device_t *dev, afmf_swapchain_t *sc, VkQueue fallback_queue) {
    VkQueue submit_q = (dev && dev->compute_queue) ? dev->compute_queue : fallback_queue;
    if (!dev || !submit_q || !dev->next_queue_submit || sc->acquire_sem == VK_NULL_HANDLE) {
        return;
    }
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si = {0};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = 1u;
    si.pWaitSemaphores = &sc->acquire_sem;
    si.pWaitDstStageMask = &wait_stage;
    (void)dev->next_queue_submit(submit_q, 1u, &si, VK_NULL_HANDLE);
}

static VKAPI_ATTR VkResult VKAPI_CALL afmf_QueuePresentKHR(
    VkQueue queue,
    const VkPresentInfoKHR *pPresentInfo
) {
    pthread_mutex_lock(&g_lock);
    afmf_device_t *dev = find_device_locked(dispatch_key(queue));
    afmf_swapchain_t *sc = (dev && dev->active && pPresentInfo && pPresentInfo->swapchainCount == 1u)
        ? find_swapchain_locked(pPresentInfo->pSwapchains[0])
        : NULL;
    if (sc && sc->destroyed) {
        sc = NULL;
    }
    if (sc) {
        sc->in_flight_presents++;
    }
    pthread_mutex_unlock(&g_lock);

    VkResult present_result = VK_ERROR_DEVICE_LOST;
    if (!dev || !dev->next_queue_present) {
        goto done;
    }
    if (!dev->active || !sc) {
        present_result = dev->next_queue_present(queue, pPresentInfo);
        goto done;
    }

    uint32_t curr_idx = pPresentInfo->pImageIndices[0];
    if (curr_idx >= sc->image_count) {
        present_result = dev->next_queue_present(queue, pPresentInfo);
        goto done;
    }

    afmf_refresh_swapchain_hz(dev, sc);

    VkImage curr_img = sc->images[curr_idx];
    bool consumed_app_sems = false;
    bool analysis_ran = false;
    garnet_afmf_frame_metrics metrics = { 1.0f, 0.0f, 0.0f, false };

    if (sc->resources_ready) {
        if (!sc->has_prev_frame) {
            if (afmf_submit_history_seed(dev, sc, queue, curr_img,
                                         pPresentInfo->waitSemaphoreCount,
                                         pPresentInfo->pWaitSemaphores)) {
                consumed_app_sems = true;
            }
        } else {
            if (afmf_submit_analysis(dev, sc, queue, curr_img,
                                     pPresentInfo->waitSemaphoreCount,
                                     pPresentInfo->pWaitSemaphores, &metrics)) {
                consumed_app_sems = true;
                analysis_ran = true;
            }
        }
    }

    uint64_t now_ns = afmf_now_ns();
    garnet_afmf_guard_decision dec = garnet_afmf_guard_evaluate(
        &sc->guard_state, &sc->guard_cfg, now_ns, sc->display_refresh_hz, &metrics);

    if (dev->has_anti_lag && dev->next_antilag_update) {
        VkAntiLagPresentationInfoAMD pinfo = {0};
        pinfo.sType = VK_STRUCTURE_TYPE_ANTI_LAG_PRESENTATION_INFO_AMD;
        pinfo.stage = VK_ANTI_LAG_STAGE_PRESENT_AMD;
        pinfo.frameIndex = dec.antilag_frame_index;

        VkAntiLagDataAMD data = {0};
        data.sType = VK_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD;
        data.mode = VK_ANTI_LAG_MODE_ON_AMD;
        data.maxFPS = 0u;
        data.pPresentationInfo = &pinfo;
        dev->next_antilag_update(dev->device, &data);
    }

    /* Honor fx-config framegen=off and prevent double interpolation when MetalFX owns FG. */
    if (!sc->fx_framegen_disabled && !sc->owns_fg_mutex && dec.interpolate) {
        sc->owns_fg_mutex = garnet_fg_owner_acquire(GARNET_FG_OWNER_AFMF);
    }
    const bool fg_mutex_ok = !sc->fx_framegen_disabled &&
                             sc->owns_fg_mutex &&
                             (garnet_fg_owner_current() == GARNET_FG_OWNER_AFMF);
    if (dec.interpolate && fg_mutex_ok && analysis_ran && sc->resources_ready &&
        dev->next_acquire_next_image && sc->image_count >= 3u) {
        uint32_t interp_idx = UINT32_MAX;
        VkResult ar = dev->next_acquire_next_image(
            dev->device, sc->handle, UINT64_C(2000000), sc->acquire_sem, VK_NULL_HANDLE, &interp_idx);
        const bool acquired = (ar == VK_SUCCESS || ar == VK_SUBOPTIMAL_KHR);
        if (acquired) {
            if (interp_idx < sc->image_count && interp_idx != curr_idx &&
                afmf_submit_finalize_frame(dev, sc, queue, true, dec.dt_ns, sc->images[interp_idx])) {

                VkPresentTimingInfoEXT interp_ti = {0};
                interp_ti.sType = VK_STRUCTURE_TYPE_PRESENT_TIMING_INFO_EXT;
                interp_ti.targetTime = dec.t_interp_ns;
                interp_ti.targetTimeDomainPresentStage = VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT;

                VkPresentTimingsInfoEXT interp_tis = {0};
                interp_tis.sType = VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT;
                interp_tis.swapchainCount = 1u;
                interp_tis.pTimingInfos = &interp_ti;

                VkPresentInfoKHR interp_pi = {0};
                interp_pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
                interp_pi.pNext = dev->has_present_timing ? &interp_tis : NULL;
                interp_pi.waitSemaphoreCount = 1u;
                interp_pi.pWaitSemaphores = &sc->interp_done_sem;
                interp_pi.swapchainCount = 1u;
                interp_pi.pSwapchains = &sc->handle;
                interp_pi.pImageIndices = &interp_idx;
                (void)dev->next_queue_present(queue, &interp_pi);

                VkPresentTimingInfoEXT real_ti = {0};
                real_ti.sType = VK_STRUCTURE_TYPE_PRESENT_TIMING_INFO_EXT;
                real_ti.targetTime = dec.t_real_ns;
                real_ti.targetTimeDomainPresentStage = VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT;

                VkPresentTimingsInfoEXT real_tis = {0};
                real_tis.sType = VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT;
                real_tis.pNext = pPresentInfo->pNext;
                real_tis.swapchainCount = 1u;
                real_tis.pTimingInfos = &real_ti;

                VkPresentInfoKHR real_pi = *pPresentInfo;
                real_pi.pNext = dev->has_present_timing ? &real_tis : pPresentInfo->pNext;
                real_pi.waitSemaphoreCount = 1u;
                real_pi.pWaitSemaphores = &sc->real_done_sem;
                present_result = dev->next_queue_present(queue, &real_pi);
                if (present_result == VK_SUCCESS && ar == VK_SUBOPTIMAL_KHR) {
                    present_result = VK_SUBOPTIMAL_KHR;
                }
                goto done;
            }

            /* Acquired image/semaphore but could not submit interpolation: release image
             * and consume acquire_sem so subsequent acquires never deadlock. */
            if (interp_idx < sc->image_count && interp_idx != curr_idx) {
                VkPresentInfoKHR release_pi = {0};
                release_pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
                release_pi.waitSemaphoreCount = 1u;
                release_pi.pWaitSemaphores = &sc->acquire_sem;
                release_pi.swapchainCount = 1u;
                release_pi.pSwapchains = &sc->handle;
                release_pi.pImageIndices = &interp_idx;
                (void)dev->next_queue_present(queue, &release_pi);
            } else {
                afmf_drain_acquire_semaphore(dev, sc, queue);
            }
        }
    }

    if (analysis_ran && sc->resources_ready) {
        if (!afmf_submit_finalize_frame(dev, sc, queue, false, dec.dt_ns, VK_NULL_HANDLE)) {
            /* Analysis already consumed wait semaphores; fall back to unsignaled present. */
            VkPresentInfoKHR fallback_pi = *pPresentInfo;
            fallback_pi.waitSemaphoreCount = 0u;
            fallback_pi.pWaitSemaphores = NULL;
            present_result = dev->next_queue_present(queue, &fallback_pi);
            goto done;
        }
    }

    if (consumed_app_sems) {
        VkPresentInfoKHR real_pi = *pPresentInfo;
        real_pi.waitSemaphoreCount = 1u;
        real_pi.pWaitSemaphores = &sc->real_done_sem;
        present_result = dev->next_queue_present(queue, &real_pi);
        goto done;
    }
    present_result = dev->next_queue_present(queue, pPresentInfo);

done:
    if (sc) {
        pthread_mutex_lock(&g_lock);
        if (sc->in_flight_presents > 0u) {
            sc->in_flight_presents--;
        }
        if (sc->in_flight_presents == 0u && sc->destroyed) {
            pthread_cond_broadcast(&g_swapchain_cond);
        }
        pthread_mutex_unlock(&g_lock);
    }
    return present_result;
}

static VKAPI_ATTR VkResult VKAPI_CALL afmf_CreateInstance(
    const VkInstanceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkInstance *pInstance
) {
    VkLayerInstanceCreateInfo *layer_info = (VkLayerInstanceCreateInfo *)pCreateInfo->pNext;
    while (layer_info &&
           (layer_info->sType != VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO ||
            layer_info->function != VK_LAYER_LINK_INFO)) {
        layer_info = (VkLayerInstanceCreateInfo *)layer_info->pNext;
    }
    if (!layer_info || !layer_info->u.pLayerInfo || !layer_info->u.pLayerInfo->pfnNextGetInstanceProcAddr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    PFN_vkGetInstanceProcAddr next_gipa = layer_info->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    layer_info->u.pLayerInfo = layer_info->u.pLayerInfo->pNext;

    PFN_vkCreateInstance next_ci = (PFN_vkCreateInstance)next_gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (!next_ci) return VK_ERROR_INITIALIZATION_FAILED;

    VkResult r = next_ci(pCreateInfo, pAllocator, pInstance);
    if (r != VK_SUCCESS) return r;

    afmf_instance_t *inst = (afmf_instance_t *)calloc(1u, sizeof(*inst));
    if (!inst) return VK_SUCCESS;

    inst->key = dispatch_key(*pInstance);
    inst->instance = *pInstance;
    inst->api_version = (pCreateInfo && pCreateInfo->pApplicationInfo && pCreateInfo->pApplicationInfo->apiVersion)
                            ? pCreateInfo->pApplicationInfo->apiVersion
                            : VK_API_VERSION_1_0;
    inst->policy = afmf_evaluate_current_process();
    inst->next_gipa = next_gipa;
    inst->next_destroy_instance = (PFN_vkDestroyInstance)next_gipa(*pInstance, "vkDestroyInstance");
    if (inst->policy.mode == GARNET_AFMF_ACTIVE) {
        inst->next_get_queue_props = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)
            next_gipa(*pInstance, "vkGetPhysicalDeviceQueueFamilyProperties");
        inst->next_get_mem_props = (PFN_vkGetPhysicalDeviceMemoryProperties)
            next_gipa(*pInstance, "vkGetPhysicalDeviceMemoryProperties");
        inst->next_get_format_props = (PFN_vkGetPhysicalDeviceFormatProperties)
            next_gipa(*pInstance, "vkGetPhysicalDeviceFormatProperties");
        inst->next_get_props = (PFN_vkGetPhysicalDeviceProperties)
            next_gipa(*pInstance, "vkGetPhysicalDeviceProperties");
        inst->next_get_props2 = (PFN_vkGetPhysicalDeviceProperties2)
            next_gipa(*pInstance, "vkGetPhysicalDeviceProperties2");
    }

    pthread_mutex_lock(&g_lock);
    inst->next = g_instances;
    g_instances = inst;
    pthread_mutex_unlock(&g_lock);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL afmf_DestroyInstance(
    VkInstance instance,
    const VkAllocationCallbacks *pAllocator
) {
    if (instance == VK_NULL_HANDLE) return;

    pthread_mutex_lock(&g_lock);
    afmf_instance_t *found = NULL;
    afmf_instance_t **pp = &g_instances;
    void *key = dispatch_key(instance);
    while (*pp) {
        if ((*pp)->key == key) {
            found = *pp;
            *pp = found->next;
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_lock);

    if (found) {
        if (found->next_destroy_instance) {
            found->next_destroy_instance(instance, pAllocator);
        }
        free(found);
    }
}

static uint32_t afmf_select_compute_family(
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_queue_props,
    VkPhysicalDevice phys,
    const VkDeviceCreateInfo *ci
) {
    uint32_t fallback = (ci->queueCreateInfoCount > 0u) ? ci->pQueueCreateInfos[0].queueFamilyIndex : 0u;
    if (!get_queue_props || ci->queueCreateInfoCount == 0u) return fallback;

    uint32_t count = 0u;
    get_queue_props(phys, &count, NULL);
    if (count == 0u || count > 64u) return fallback;

    VkQueueFamilyProperties props[64];
    get_queue_props(phys, &count, props);

    uint32_t any_compute = UINT32_MAX;
    for (uint32_t i = 0u; i < ci->queueCreateInfoCount; ++i) {
        uint32_t qfi = ci->pQueueCreateInfos[i].queueFamilyIndex;
        if (qfi >= count) continue;
        VkQueueFlags f = props[qfi].queueFlags;
        if ((f & VK_QUEUE_COMPUTE_BIT) && !(f & VK_QUEUE_GRAPHICS_BIT)) {
            return qfi;
        }
        if ((f & VK_QUEUE_COMPUTE_BIT) && any_compute == UINT32_MAX) {
            any_compute = qfi;
        }
    }
    return any_compute != UINT32_MAX ? any_compute : fallback;
}

static VKAPI_ATTR VkResult VKAPI_CALL afmf_CreateDevice(
    VkPhysicalDevice physicalDevice,
    const VkDeviceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkDevice *pDevice
) {
    VkLayerDeviceCreateInfo *layer_info = (VkLayerDeviceCreateInfo *)pCreateInfo->pNext;
    while (layer_info &&
           (layer_info->sType != VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO ||
            layer_info->function != VK_LAYER_LINK_INFO)) {
        layer_info = (VkLayerDeviceCreateInfo *)layer_info->pNext;
    }
    if (!layer_info || !layer_info->u.pLayerInfo ||
        !layer_info->u.pLayerInfo->pfnNextGetInstanceProcAddr ||
        !layer_info->u.pLayerInfo->pfnNextGetDeviceProcAddr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    PFN_vkGetInstanceProcAddr next_gipa = layer_info->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr next_gdpa = layer_info->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    layer_info->u.pLayerInfo = layer_info->u.pLayerInfo->pNext;

    pthread_mutex_lock(&g_lock);
    afmf_instance_t *inst = find_instance_locked(dispatch_key(physicalDevice));
    bool inst_active = inst && (inst->policy.mode == GARNET_AFMF_ACTIVE);
    bool inst_strict = inst ? inst->policy.strict : true;
    VkInstance vk_inst = inst ? inst->instance : VK_NULL_HANDLE;
    uint32_t inst_api_ver = inst ? inst->api_version : VK_API_VERSION_1_0;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_queue_props = inst ? inst->next_get_queue_props : NULL;
    PFN_vkGetPhysicalDeviceMemoryProperties get_mem_props = inst ? inst->next_get_mem_props : NULL;
    PFN_vkGetPhysicalDeviceFormatProperties get_format_props = inst ? inst->next_get_format_props : NULL;
    PFN_vkGetPhysicalDeviceProperties get_props = inst ? inst->next_get_props : NULL;
    PFN_vkGetPhysicalDeviceProperties2 get_props2 = inst ? inst->next_get_props2 : NULL;
    pthread_mutex_unlock(&g_lock);

    PFN_vkCreateDevice next_cd = (PFN_vkCreateDevice)next_gipa(vk_inst, "vkCreateDevice");
    if (!next_cd) return VK_ERROR_INITIALIZATION_FAILED;

    VkResult r = next_cd(physicalDevice, pCreateInfo, pAllocator, pDevice);
    if (r != VK_SUCCESS) return r;

    afmf_device_t *dev = (afmf_device_t *)calloc(1u, sizeof(*dev));
    if (!dev) return VK_SUCCESS;

    dev->key = dispatch_key(*pDevice);
    dev->instance = vk_inst;
    dev->device = *pDevice;
    dev->physical_device = physicalDevice;
    dev->next_gipa = next_gipa;
    dev->next_get_format_props = get_format_props;
    dev->active = inst_active;
    dev->strict = inst_strict;
    dev->next_gdpa = next_gdpa;
    dev->next_destroy_device = (PFN_vkDestroyDevice)next_gdpa(*pDevice, "vkDestroyDevice");

    /* Non-allowlisted processes stop here: zero GPU allocations, zero swapchain hooks. */
    if (!dev->active) {
        pthread_mutex_lock(&g_lock);
        dev->next = g_devices;
        g_devices = dev;
        pthread_mutex_unlock(&g_lock);
        return VK_SUCCESS;
    }

    bool has_f16 = false, has_16bit_storage = false;
    bool has_i8 = false, has_8bit_storage = false;
    bool has_subgrp_ctrl = false, has_full_subgrp = false;
    uint64_t feats = 0ull;

    const VkPhysicalDeviceFeatures *core_feats = pCreateInfo->pEnabledFeatures;
    for (const VkBaseInStructure *node = (const VkBaseInStructure *)pCreateInfo->pNext;
         node != NULL; node = node->pNext) {
        switch (node->sType) {
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2: {
            const VkPhysicalDeviceFeatures2 *f2 = (const VkPhysicalDeviceFeatures2 *)node;
            core_feats = &f2->features;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES: {
            const VkPhysicalDeviceVulkan11Features *f11 = (const VkPhysicalDeviceVulkan11Features *)node;
            if (f11->storageBuffer16BitAccess) has_16bit_storage = true;
            if (f11->variablePointers && f11->variablePointersStorageBuffer)
                feats |= GARNET_FX_HOST_FEAT_VARIABLE_POINTERS;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES: {
            const VkPhysicalDeviceVulkan12Features *f12 = (const VkPhysicalDeviceVulkan12Features *)node;
            if (f12->storageBuffer8BitAccess) has_8bit_storage = true;
            if (f12->shaderFloat16) has_f16 = true;
            if (f12->shaderInt8) has_i8 = true;
            if (f12->vulkanMemoryModel) feats |= GARNET_FX_HOST_FEAT_VULKAN_MEMORY_MODEL;
            if (f12->vulkanMemoryModelDeviceScope) feats |= GARNET_FX_HOST_FEAT_VULKAN_MEMORY_MODEL_DEVICE_SCOPE;
            if (f12->scalarBlockLayout) feats |= GARNET_FX_HOST_FEAT_SCALAR_BLOCK_LAYOUT;
            if (f12->bufferDeviceAddress) feats |= GARNET_FX_HOST_FEAT_BUFFER_DEVICE_ADDRESS;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES: {
            const VkPhysicalDeviceVulkan13Features *f13 = (const VkPhysicalDeviceVulkan13Features *)node;
            if (f13->synchronization2) feats |= GARNET_FX_HOST_FEAT_SYNCHRONIZATION2;
            if (f13->maintenance4) feats |= GARNET_FX_HOST_FEAT_MAINTENANCE4;
            if (f13->shaderIntegerDotProduct) feats |= GARNET_FX_HOST_FEAT_SHADER_INT_DOT_PRODUCT;
            if (f13->subgroupSizeControl) has_subgrp_ctrl = true;
            if (f13->computeFullSubgroups) has_full_subgrp = true;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES: {
            const VkPhysicalDeviceShaderFloat16Int8Features *fi =
                (const VkPhysicalDeviceShaderFloat16Int8Features *)node;
            if (fi->shaderFloat16) has_f16 = true;
            if (fi->shaderInt8) has_i8 = true;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES: {
            const VkPhysicalDevice16BitStorageFeatures *s16 =
                (const VkPhysicalDevice16BitStorageFeatures *)node;
            if (s16->storageBuffer16BitAccess) has_16bit_storage = true;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES: {
            const VkPhysicalDevice8BitStorageFeatures *s8 =
                (const VkPhysicalDevice8BitStorageFeatures *)node;
            if (s8->storageBuffer8BitAccess) has_8bit_storage = true;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES: {
            const VkPhysicalDeviceSynchronization2Features *s2 =
                (const VkPhysicalDeviceSynchronization2Features *)node;
            if (s2->synchronization2) feats |= GARNET_FX_HOST_FEAT_SYNCHRONIZATION2;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES: {
            const VkPhysicalDeviceMaintenance4Features *m4 =
                (const VkPhysicalDeviceMaintenance4Features *)node;
            if (m4->maintenance4) feats |= GARNET_FX_HOST_FEAT_MAINTENANCE4;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES: {
            const VkPhysicalDeviceScalarBlockLayoutFeatures *sb =
                (const VkPhysicalDeviceScalarBlockLayoutFeatures *)node;
            if (sb->scalarBlockLayout) feats |= GARNET_FX_HOST_FEAT_SCALAR_BLOCK_LAYOUT;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES: {
            const VkPhysicalDeviceBufferDeviceAddressFeatures *bda =
                (const VkPhysicalDeviceBufferDeviceAddressFeatures *)node;
            if (bda->bufferDeviceAddress) feats |= GARNET_FX_HOST_FEAT_BUFFER_DEVICE_ADDRESS;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES: {
            const VkPhysicalDeviceSubgroupSizeControlFeatures *ssc =
                (const VkPhysicalDeviceSubgroupSizeControlFeatures *)node;
            if (ssc->subgroupSizeControl) has_subgrp_ctrl = true;
            if (ssc->computeFullSubgroups) has_full_subgrp = true;
            break;
        }
#ifdef VK_KHR_cooperative_matrix
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR: {
            const VkPhysicalDeviceCooperativeMatrixFeaturesKHR *cm =
                (const VkPhysicalDeviceCooperativeMatrixFeaturesKHR *)node;
            if (cm->cooperativeMatrix) feats |= GARNET_FX_HOST_FEAT_COOP_MATRIX;
            break;
        }
#endif
#ifdef VK_EXT_shader_float8
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT: {
            const VkPhysicalDeviceShaderFloat8FeaturesEXT *f8 =
                (const VkPhysicalDeviceShaderFloat8FeaturesEXT *)node;
            if (f8->shaderFloat8 && f8->shaderFloat8CooperativeMatrix)
                feats |= GARNET_FX_HOST_FEAT_FP8_COOP_MATRIX;
            break;
        }
#endif
        default:
            break;
        }
    }

    if (core_feats &&
        core_feats->shaderStorageImageExtendedFormats &&
        core_feats->shaderStorageImageReadWithoutFormat &&
        core_feats->shaderStorageImageWriteWithoutFormat) {
        feats |= GARNET_FX_HOST_FEAT_STORAGE_IMAGE_EXT_FORMATS;
    }

    for (uint32_t i = 0u; i < pCreateInfo->enabledExtensionCount; ++i) {
        const char *ext = pCreateInfo->ppEnabledExtensionNames[i];
        if (strcmp(ext, VK_EXT_PRESENT_TIMING_EXTENSION_NAME) == 0) {
            dev->has_present_timing = true;
        } else if (strcmp(ext, VK_AMD_ANTI_LAG_EXTENSION_NAME) == 0) {
            dev->has_anti_lag = true;
        } else if (strcmp(ext, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) == 0) {
            feats |= GARNET_FX_HOST_FEAT_PUSH_DESCRIPTOR;
        }
    }

    if (has_f16 && has_16bit_storage) feats |= GARNET_FX_HOST_FEAT_SHADER_FLOAT16;
    if (has_i8 && has_8bit_storage) feats |= GARNET_FX_HOST_FEAT_SHADER_INT8;
    if (has_subgrp_ctrl && has_full_subgrp) feats |= GARNET_FX_HOST_FEAT_SUBGROUP_SIZE_CONTROL;
    dev->host_features = feats;
    dev->vk_api_version = inst_api_ver;
    dev->subgroup_size = 32u;
    dev->min_subgroup_size = 32u;
    dev->max_subgroup_size = 32u;
    if (get_props2 && inst_api_ver >= VK_API_VERSION_1_1) {
        VkPhysicalDeviceSubgroupSizeControlProperties ssc_props = {0};
        ssc_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES;
        VkPhysicalDeviceSubgroupProperties sg_props = {0};
        sg_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;
        sg_props.pNext = (inst_api_ver >= VK_API_VERSION_1_3 || has_subgrp_ctrl) ? (void *)&ssc_props : NULL;
        VkPhysicalDeviceProperties2 props2 = {0};
        props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props2.pNext = &sg_props;
        get_props2(physicalDevice, &props2);
        if (props2.properties.apiVersion != 0u &&
            (dev->vk_api_version == 0u || props2.properties.apiVersion < dev->vk_api_version)) {
            dev->vk_api_version = props2.properties.apiVersion;
        }
        if (sg_props.subgroupSize > 0u) dev->subgroup_size = sg_props.subgroupSize;
        dev->min_subgroup_size = ssc_props.minSubgroupSize ? ssc_props.minSubgroupSize : dev->subgroup_size;
        dev->max_subgroup_size = ssc_props.maxSubgroupSize ? ssc_props.maxSubgroupSize : dev->subgroup_size;
    } else if (get_props) {
        VkPhysicalDeviceProperties props = {0};
        get_props(physicalDevice, &props);
        if (props.apiVersion != 0u &&
            (dev->vk_api_version == 0u || props.apiVersion < dev->vk_api_version)) {
            dev->vk_api_version = props.apiVersion;
        }
    }

    if (get_mem_props) {
        get_mem_props(physicalDevice, &dev->mem_props);
    }
    dev->compute_queue_family = afmf_select_compute_family(get_queue_props, physicalDevice, pCreateInfo);

#define LOAD_DEV_FN(field, name) dev->field = (PFN_##name)next_gdpa(*pDevice, #name)
    LOAD_DEV_FN(next_get_device_queue, vkGetDeviceQueue);
    LOAD_DEV_FN(next_device_wait_idle, vkDeviceWaitIdle);
    LOAD_DEV_FN(next_create_swapchain, vkCreateSwapchainKHR);
    LOAD_DEV_FN(next_destroy_swapchain, vkDestroySwapchainKHR);
    LOAD_DEV_FN(next_get_swapchain_images, vkGetSwapchainImagesKHR);
    LOAD_DEV_FN(next_acquire_next_image, vkAcquireNextImageKHR);
    LOAD_DEV_FN(next_queue_present, vkQueuePresentKHR);
    LOAD_DEV_FN(next_get_swapchain_timing_props, vkGetSwapchainTimingPropertiesEXT);
    LOAD_DEV_FN(next_antilag_update, vkAntiLagUpdateAMD);

    LOAD_DEV_FN(next_create_shader_module, vkCreateShaderModule);
    LOAD_DEV_FN(next_destroy_shader_module, vkDestroyShaderModule);
    LOAD_DEV_FN(next_create_ds_layout, vkCreateDescriptorSetLayout);
    LOAD_DEV_FN(next_destroy_ds_layout, vkDestroyDescriptorSetLayout);
    LOAD_DEV_FN(next_create_pipe_layout, vkCreatePipelineLayout);
    LOAD_DEV_FN(next_destroy_pipe_layout, vkDestroyPipelineLayout);
    LOAD_DEV_FN(next_create_compute_pipes, vkCreateComputePipelines);
    LOAD_DEV_FN(next_destroy_pipe, vkDestroyPipeline);
    LOAD_DEV_FN(next_create_sampler, vkCreateSampler);
    LOAD_DEV_FN(next_destroy_sampler, vkDestroySampler);

    LOAD_DEV_FN(next_create_image, vkCreateImage);
    LOAD_DEV_FN(next_destroy_image, vkDestroyImage);
    LOAD_DEV_FN(next_get_image_mem_reqs, vkGetImageMemoryRequirements);
    LOAD_DEV_FN(next_alloc_mem, vkAllocateMemory);
    LOAD_DEV_FN(next_free_mem, vkFreeMemory);
    LOAD_DEV_FN(next_bind_image_mem, vkBindImageMemory);
    LOAD_DEV_FN(next_create_image_view, vkCreateImageView);
    LOAD_DEV_FN(next_destroy_image_view, vkDestroyImageView);

    LOAD_DEV_FN(next_create_buffer, vkCreateBuffer);
    LOAD_DEV_FN(next_destroy_buffer, vkDestroyBuffer);
    LOAD_DEV_FN(next_get_buffer_mem_reqs, vkGetBufferMemoryRequirements);
    LOAD_DEV_FN(next_bind_buffer_mem, vkBindBufferMemory);
    LOAD_DEV_FN(next_map_mem, vkMapMemory);
    LOAD_DEV_FN(next_unmap_mem, vkUnmapMemory);

    LOAD_DEV_FN(next_create_desc_pool, vkCreateDescriptorPool);
    LOAD_DEV_FN(next_destroy_desc_pool, vkDestroyDescriptorPool);
    LOAD_DEV_FN(next_alloc_desc_sets, vkAllocateDescriptorSets);
    LOAD_DEV_FN(next_update_desc_sets, vkUpdateDescriptorSets);

    LOAD_DEV_FN(next_create_cmd_pool, vkCreateCommandPool);
    LOAD_DEV_FN(next_destroy_cmd_pool, vkDestroyCommandPool);
    LOAD_DEV_FN(next_alloc_cmd_bufs, vkAllocateCommandBuffers);
    LOAD_DEV_FN(next_begin_cmd_buf, vkBeginCommandBuffer);
    LOAD_DEV_FN(next_end_cmd_buf, vkEndCommandBuffer);
    LOAD_DEV_FN(next_reset_cmd_buf, vkResetCommandBuffer);
    LOAD_DEV_FN(next_cmd_bind_pipe, vkCmdBindPipeline);
    LOAD_DEV_FN(next_cmd_bind_ds, vkCmdBindDescriptorSets);
    LOAD_DEV_FN(next_cmd_push_const, vkCmdPushConstants);
    LOAD_DEV_FN(next_cmd_dispatch, vkCmdDispatch);
    LOAD_DEV_FN(next_cmd_barrier, vkCmdPipelineBarrier);
    LOAD_DEV_FN(next_cmd_copy_image, vkCmdCopyImage);
    LOAD_DEV_FN(next_cmd_fill_buffer, vkCmdFillBuffer);

    LOAD_DEV_FN(next_create_fence, vkCreateFence);
    LOAD_DEV_FN(next_destroy_fence, vkDestroyFence);
    LOAD_DEV_FN(next_wait_fences, vkWaitForFences);
    LOAD_DEV_FN(next_reset_fences, vkResetFences);
    LOAD_DEV_FN(next_create_sem, vkCreateSemaphore);
    LOAD_DEV_FN(next_destroy_sem, vkDestroySemaphore);
    LOAD_DEV_FN(next_queue_submit, vkQueueSubmit);
#undef LOAD_DEV_FN

    if (dev->next_get_device_queue) {
        dev->next_get_device_queue(*pDevice, dev->compute_queue_family, 0u, &dev->compute_queue);
    }
    (void)afmf_init_device_pipelines(dev);

    pthread_mutex_lock(&g_lock);
    dev->next = g_devices;
    g_devices = dev;
    pthread_mutex_unlock(&g_lock);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL afmf_DestroyDevice(
    VkDevice device,
    const VkAllocationCallbacks *pAllocator
) {
    if (device == VK_NULL_HANDLE) return;

    pthread_mutex_lock(&g_lock);
    afmf_device_t *found = NULL;
    afmf_device_t **dpp = &g_devices;
    void *key = dispatch_key(device);
    while (*dpp) {
        if ((*dpp)->key == key) {
            found = *dpp;
            *dpp = found->next;
            break;
        }
        dpp = &(*dpp)->next;
    }

    afmf_swapchain_t *orphans = NULL;
    afmf_swapchain_t **spp = &g_swapchains;
    while (*spp) {
        if ((*spp)->dev == found) {
            afmf_swapchain_t *sc = *spp;
            *spp = sc->next;
            sc->destroyed = true;
            sc->next = orphans;
            orphans = sc;
        } else {
            spp = &(*spp)->next;
        }
    }
    for (afmf_swapchain_t *sc = orphans; sc != NULL; sc = sc->next) {
        while (sc->in_flight_presents > 0u) {
            pthread_cond_wait(&g_swapchain_cond, &g_lock);
        }
    }
    pthread_mutex_unlock(&g_lock);

    while (orphans) {
        afmf_swapchain_t *sc = orphans;
        orphans = sc->next;
        afmf_destroy_swapchain_resources(sc);
        free(sc);
    }

    if (found) {
        if (found->active) {
            afmf_destroy_device_pipelines(found);
        }
        if (found->next_destroy_device) {
            found->next_destroy_device(device, pAllocator);
        }
        free(found);
    }
}

GARNET_AFMF_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceLayerProperties(
    uint32_t *pPropertyCount,
    VkLayerProperties *pProperties
) {
    if (!pProperties) {
        *pPropertyCount = 1u;
        return VK_SUCCESS;
    }
    if (*pPropertyCount == 0u) return VK_INCOMPLETE;

    memset(&pProperties[0], 0, sizeof(pProperties[0]));
    snprintf(pProperties[0].layerName, sizeof(pProperties[0].layerName), "%s", GARNET_AFMF_LAYER_NAME);
    pProperties[0].specVersion = VK_MAKE_API_VERSION(0, 1, 4, 0);
    pProperties[0].implementationVersion = 1u;
    snprintf(pProperties[0].description, sizeof(pProperties[0].description),
             "Garnet experimental optical-flow frame generation layer");
    *pPropertyCount = 1u;
    return VK_SUCCESS;
}

GARNET_AFMF_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceExtensionProperties(
    const char *pLayerName,
    uint32_t *pPropertyCount,
    VkExtensionProperties *pProperties
) {
    (void)pProperties;
    if (pLayerName && strcmp(pLayerName, GARNET_AFMF_LAYER_NAME) == 0) {
        *pPropertyCount = 0u;
        return VK_SUCCESS;
    }
    return VK_ERROR_LAYER_NOT_PRESENT;
}

GARNET_AFMF_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateDeviceLayerProperties(
    VkPhysicalDevice physicalDevice,
    uint32_t *pPropertyCount,
    VkLayerProperties *pProperties
) {
    (void)physicalDevice;
    return vkEnumerateInstanceLayerProperties(pPropertyCount, pProperties);
}

GARNET_AFMF_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateDeviceExtensionProperties(
    VkPhysicalDevice physicalDevice,
    const char *pLayerName,
    uint32_t *pPropertyCount,
    VkExtensionProperties *pProperties
) {
    if (pLayerName && strcmp(pLayerName, GARNET_AFMF_LAYER_NAME) == 0) {
        *pPropertyCount = 0u;
        return VK_SUCCESS;
    }
    pthread_mutex_lock(&g_lock);
    afmf_instance_t *inst = find_instance_locked(dispatch_key(physicalDevice));
    PFN_vkGetInstanceProcAddr next_gipa = inst ? inst->next_gipa : NULL;
    VkInstance vk_inst = inst ? inst->instance : VK_NULL_HANDLE;
    pthread_mutex_unlock(&g_lock);

    if (!next_gipa) return VK_ERROR_LAYER_NOT_PRESENT;
    PFN_vkEnumerateDeviceExtensionProperties next_fn =
        (PFN_vkEnumerateDeviceExtensionProperties)next_gipa(vk_inst, "vkEnumerateDeviceExtensionProperties");
    if (!next_fn) return VK_ERROR_LAYER_NOT_PRESENT;
    return next_fn(physicalDevice, pLayerName, pPropertyCount, pProperties);
}

GARNET_AFMF_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(
    VkDevice device,
    const char *pName
) {
    if (!pName) return NULL;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
    if (strcmp(pName, "vkDestroyDevice") == 0) return (PFN_vkVoidFunction)afmf_DestroyDevice;

    pthread_mutex_lock(&g_lock);
    afmf_device_t *dev = find_device_locked(dispatch_key(device));
    bool active = dev && dev->active;
    PFN_vkGetDeviceProcAddr next_gdpa = dev ? dev->next_gdpa : NULL;
    pthread_mutex_unlock(&g_lock);

    /* Non-allowlisted apps receive direct downstream pointers with zero swapchain hooks. */
    if (active) {
        if (strcmp(pName, "vkCreateSwapchainKHR") == 0) return (PFN_vkVoidFunction)afmf_CreateSwapchainKHR;
        if (strcmp(pName, "vkDestroySwapchainKHR") == 0) return (PFN_vkVoidFunction)afmf_DestroySwapchainKHR;
        if (strcmp(pName, "vkQueuePresentKHR") == 0) return (PFN_vkVoidFunction)afmf_QueuePresentKHR;
    }

    return next_gdpa ? next_gdpa(device, pName) : NULL;
}

GARNET_AFMF_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(
    VkInstance instance,
    const char *pName
) {
    if (!pName) return NULL;
    if (strcmp(pName, "vkGetInstanceProcAddr") == 0) return (PFN_vkVoidFunction)vkGetInstanceProcAddr;
    if (strcmp(pName, "vkCreateInstance") == 0) return (PFN_vkVoidFunction)afmf_CreateInstance;
    if (strcmp(pName, "vkDestroyInstance") == 0) return (PFN_vkVoidFunction)afmf_DestroyInstance;
    if (strcmp(pName, "vkCreateDevice") == 0) return (PFN_vkVoidFunction)afmf_CreateDevice;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
    if (strcmp(pName, "vkDestroyDevice") == 0) return (PFN_vkVoidFunction)afmf_DestroyDevice;
    if (strcmp(pName, "vkEnumerateInstanceLayerProperties") == 0) {
        return (PFN_vkVoidFunction)vkEnumerateInstanceLayerProperties;
    }
    if (strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0) {
        return (PFN_vkVoidFunction)vkEnumerateInstanceExtensionProperties;
    }
    if (strcmp(pName, "vkEnumerateDeviceLayerProperties") == 0) {
        return (PFN_vkVoidFunction)vkEnumerateDeviceLayerProperties;
    }
    if (strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0) {
        return (PFN_vkVoidFunction)vkEnumerateDeviceExtensionProperties;
    }

    pthread_mutex_lock(&g_lock);
    afmf_instance_t *inst = find_instance_locked(dispatch_key(instance));
    PFN_vkGetInstanceProcAddr next_gipa = inst ? inst->next_gipa : NULL;
    pthread_mutex_unlock(&g_lock);

    return next_gipa ? next_gipa(instance, pName) : NULL;
}

GARNET_AFMF_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(
    VkNegotiateLayerInterface *pVersionStruct
) {
    if (!pVersionStruct || pVersionStruct->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pVersionStruct->loaderLayerInterfaceVersion > CURRENT_LOADER_LAYER_INTERFACE_VERSION) {
        pVersionStruct->loaderLayerInterfaceVersion = CURRENT_LOADER_LAYER_INTERFACE_VERSION;
    }
    pVersionStruct->pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
    pVersionStruct->pfnGetDeviceProcAddr = vkGetDeviceProcAddr;
    pVersionStruct->pfnGetPhysicalDeviceProcAddr = NULL;
    return VK_SUCCESS;
}
