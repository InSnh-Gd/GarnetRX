#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#define VK_NO_PROTOTYPES
#include <vulkan/vk_layer.h>

#include "garnet_afmf_layer.h"
#include "garnet_afmf_shaders.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* External layer entrypoints linked directly into this test binary. */
extern VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *pVersionStruct);

typedef struct {
    void *dispatch_key;
    uint32_t tag;
} mock_handle_t;

typedef struct {
    uint32_t image_index;
    bool has_timing;
    uint64_t target_time;
    uint32_t wait_sem_count;
} mock_present_record_t;

typedef struct {
    VkAntiLagModeAMD mode;
    VkAntiLagStageAMD stage;
    uint64_t frame_index;
} mock_antilag_record_t;

typedef struct {
    VkDeviceMemory mem;
    garnet_afmf_gpu_stats_t *ptr;
} mock_mapping_t;

typedef struct {
    mock_handle_t inst_obj;
    mock_handle_t phys_obj;
    mock_handle_t dev_obj;
    mock_handle_t gfx_q;
    mock_handle_t compute_q;

    uint64_t next_id;
    uint64_t refresh_duration_ns;
    bool expose_timing_ext;
    bool expose_antilag_ext;

    int live_images;
    int live_image_views;
    int live_memories;
    int live_buffers;
    int live_samplers;
    int live_dsls;
    int live_pipe_layouts;
    int live_pipes;
    int live_shader_mods;
    int live_desc_pools;
    int live_cmd_pools;
    int live_fences;
    int live_sems;
    int live_swapchains;
    int live_mappings;

    int total_alloc_calls;
    int total_submit_calls;
    int total_dispatch_calls;

    mock_mapping_t mappings[16];
    garnet_afmf_gpu_stats_t next_stats;

    uint32_t next_acquire_idx;
    VkResult next_acquire_result;
    bool fail_augmented_swapchain_create;
    VkFormat last_storage_color_format;
    int fail_submit_countdown;
    bool fences_time_out;
    int app_sem_waits;
    mock_present_record_t presents[64];
    int present_count;

    mock_antilag_record_t antilags[64];
    int antilag_count;
} mock_vk_state_t;

static mock_vk_state_t g_mock;

static uint64_t g_mock_clock_ns = UINT64_C(1000000000);
static uint64_t mock_clock_now(void *ctx) {
    (void)ctx;
    return g_mock_clock_ns;
}

static void mock_reset(uint64_t refresh_duration_ns, bool expose_timing, bool expose_antilag) {
    memset(&g_mock, 0, sizeof(g_mock));
    g_mock.inst_obj.dispatch_key = &g_mock.inst_obj;
    g_mock.phys_obj.dispatch_key = &g_mock.inst_obj;
    g_mock.dev_obj.dispatch_key = &g_mock.dev_obj;
    g_mock.gfx_q.dispatch_key = &g_mock.dev_obj;
    g_mock.compute_q.dispatch_key = &g_mock.dev_obj;
    g_mock.next_id = 100u;
    g_mock.refresh_duration_ns = refresh_duration_ns;
    g_mock.expose_timing_ext = expose_timing;
    g_mock.expose_antilag_ext = expose_antilag;
    g_mock.next_acquire_idx = 1u;
    /* Calm default optical-flow stats: confidence=0.95, sad=0.04, high_vel=0.05 */
    g_mock.next_stats = (garnet_afmf_gpu_stats_t){
        .sum_sad_fixed = 41u * 100u,
        .sum_conf_fixed = 972u * 100u,
        .high_vel_blocks = 5u,
        .total_blocks = 100u,
        .scd_flag = 0u,
    };
}

static void mock_assert_zero_leaks(void) {
    assert(g_mock.live_images == 0);
    assert(g_mock.live_image_views == 0);
    assert(g_mock.live_memories == 0);
    assert(g_mock.live_buffers == 0);
    assert(g_mock.live_samplers == 0);
    assert(g_mock.live_dsls == 0);
    assert(g_mock.live_pipe_layouts == 0);
    assert(g_mock.live_pipes == 0);
    assert(g_mock.live_shader_mods == 0);
    assert(g_mock.live_desc_pools == 0);
    assert(g_mock.live_cmd_pools == 0);
    assert(g_mock.live_fences == 0);
    assert(g_mock.live_sems == 0);
    assert(g_mock.live_swapchains == 0);
    assert(g_mock.live_mappings == 0);
}

/* ---- Mock Vulkan driver functions ---- */

static VKAPI_ATTR VkResult VKAPI_CALL m_CreateInstance(
    const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *out
) {
    (void)ci; (void)a;
    *out = (VkInstance)&g_mock.inst_obj;
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_DestroyInstance(VkInstance i, const VkAllocationCallbacks *a) {
    (void)i; (void)a;
}
static VKAPI_ATTR void VKAPI_CALL m_GetPhysQueueProps(
    VkPhysicalDevice p, uint32_t *cnt, VkQueueFamilyProperties *props
) {
    (void)p;
    if (!props) { *cnt = 2u; return; }
    if (*cnt >= 1u) props[0] = (VkQueueFamilyProperties){ VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT, 1u, 64u, {1,1,1} };
    if (*cnt >= 2u) props[1] = (VkQueueFamilyProperties){ VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT, 1u, 64u, {1,1,1} };
}
static VKAPI_ATTR void VKAPI_CALL m_GetPhysMemProps(VkPhysicalDevice p, VkPhysicalDeviceMemoryProperties *props) {
    (void)p;
    memset(props, 0, sizeof(*props));
    props->memoryTypeCount = 2u;
    props->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    props->memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_CreateDevice(
    VkPhysicalDevice p, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *a, VkDevice *out
) {
    (void)p; (void)ci; (void)a;
    *out = (VkDevice)&g_mock.dev_obj;
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_DestroyDevice(VkDevice d, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
}
static VKAPI_ATTR void VKAPI_CALL m_GetDeviceQueue(VkDevice d, uint32_t qfi, uint32_t idx, VkQueue *q) {
    (void)d; (void)idx;
    *q = (qfi == 1u) ? (VkQueue)&g_mock.compute_q : (VkQueue)&g_mock.gfx_q;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_DeviceWaitIdle(VkDevice d) { (void)d; return VK_SUCCESS; }

static VKAPI_ATTR VkResult VKAPI_CALL m_CreateSwapchainKHR(
    VkDevice d, const VkSwapchainCreateInfoKHR *ci, const VkAllocationCallbacks *a, VkSwapchainKHR *out
) {
    (void)d; (void)a;
    if (g_mock.fail_augmented_swapchain_create &&
        (ci->imageUsage & (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) != 0u) {
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    g_mock.live_swapchains++;
    *out = (VkSwapchainKHR)(uintptr_t)(++g_mock.next_id);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_DestroySwapchainKHR(VkDevice d, VkSwapchainKHR sc, const VkAllocationCallbacks *a) {
    (void)d; (void)sc; (void)a;
    g_mock.live_swapchains--;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_GetSwapchainImagesKHR(
    VkDevice d, VkSwapchainKHR sc, uint32_t *cnt, VkImage *imgs
) {
    (void)d; (void)sc;
    if (!imgs) { *cnt = 3u; return VK_SUCCESS; }
    uint32_t n = *cnt < 3u ? *cnt : 3u;
    for (uint32_t i = 0u; i < n; ++i) imgs[i] = (VkImage)(uintptr_t)(0x1000u + i);
    *cnt = n;
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_AcquireNextImageKHR(
    VkDevice d, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore sem, VkFence f, uint32_t *idx
) {
    (void)d; (void)sc; (void)timeout; (void)sem; (void)f;
    *idx = g_mock.next_acquire_idx;
    return g_mock.next_acquire_result;
}
#define MOCK_APP_SEM ((VkSemaphore)(uintptr_t)0xA99u)

static void count_app_sem_waits(uint32_t count, const VkSemaphore *semaphores) {
    for (uint32_t i = 0; i < count; ++i)
        if (semaphores[i] == MOCK_APP_SEM) g_mock.app_sem_waits++;
}

static VKAPI_ATTR VkResult VKAPI_CALL m_QueuePresentKHR(VkQueue q, const VkPresentInfoKHR *pi) {
    (void)q;
    count_app_sem_waits(pi->waitSemaphoreCount, pi->pWaitSemaphores);
    assert(pi != NULL && pi->swapchainCount == 1u);
    assert(g_mock.present_count < 64);
    mock_present_record_t *rec = &g_mock.presents[g_mock.present_count++];
    memset(rec, 0, sizeof(*rec));
    rec->image_index = pi->pImageIndices[0];
    rec->wait_sem_count = pi->waitSemaphoreCount;

    const VkBaseInStructure *ext = (const VkBaseInStructure *)pi->pNext;
    while (ext) {
        if (ext->sType == VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT) {
            const VkPresentTimingsInfoEXT *tis = (const VkPresentTimingsInfoEXT *)ext;
            assert(tis->swapchainCount == 1u && tis->pTimingInfos != NULL);
            rec->has_timing = true;
            rec->target_time = tis->pTimingInfos[0].targetTime;
            break;
        }
        ext = ext->pNext;
    }
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_GetSwapchainTimingProps(
    VkDevice d, VkSwapchainKHR sc, VkSwapchainTimingPropertiesEXT *props, uint64_t *counter
) {
    (void)d; (void)sc;
    props->refreshDuration = g_mock.refresh_duration_ns;
    props->refreshInterval = g_mock.refresh_duration_ns;
    if (counter) *counter = 1u;
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_AntiLagUpdateAMD(VkDevice d, const VkAntiLagDataAMD *data) {
    (void)d;
    assert(data != NULL && data->pPresentationInfo != NULL);
    assert(g_mock.antilag_count < 64);
    mock_antilag_record_t *rec = &g_mock.antilags[g_mock.antilag_count++];
    rec->mode = data->mode;
    rec->stage = data->pPresentationInfo->stage;
    rec->frame_index = data->pPresentationInfo->frameIndex;
}

static VKAPI_ATTR VkResult VKAPI_CALL m_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *o) {
    (void)d; (void)a;
    assert(ci->codeSize >= 20u && ci->pCode[0] == 0x07230203u);
    g_mock.live_shader_mods++; g_mock.total_alloc_calls++;
    *o = (VkShaderModule)(uintptr_t)(++g_mock.next_id);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_DestroyShaderModule(VkDevice d, VkShaderModule m, const VkAllocationCallbacks *a) {
    (void)d; (void)m; (void)a; g_mock.live_shader_mods--;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_CreateDSL(VkDevice d, const VkDescriptorSetLayoutCreateInfo *ci, const VkAllocationCallbacks *a, VkDescriptorSetLayout *o) {
    (void)d; (void)ci; (void)a; g_mock.live_dsls++; g_mock.total_alloc_calls++;
    *o = (VkDescriptorSetLayout)(uintptr_t)(++g_mock.next_id); return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_DestroyDSL(VkDevice d, VkDescriptorSetLayout l, const VkAllocationCallbacks *a) {
    (void)d; (void)l; (void)a; g_mock.live_dsls--;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_CreatePL(VkDevice d, const VkPipelineLayoutCreateInfo *ci, const VkAllocationCallbacks *a, VkPipelineLayout *o) {
    (void)d; (void)ci; (void)a; g_mock.live_pipe_layouts++; g_mock.total_alloc_calls++;
    *o = (VkPipelineLayout)(uintptr_t)(++g_mock.next_id); return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_DestroyPL(VkDevice d, VkPipelineLayout l, const VkAllocationCallbacks *a) {
    (void)d; (void)l; (void)a; g_mock.live_pipe_layouts--;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_CreateComputePipes(VkDevice d, VkPipelineCache c, uint32_t cnt, const VkComputePipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *o) {
    (void)d; (void)c; (void)ci; (void)a;
    for (uint32_t i = 0; i < cnt; ++i) {
        g_mock.live_pipes++; g_mock.total_alloc_calls++;
        o[i] = (VkPipeline)(uintptr_t)(++g_mock.next_id);
    }
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_DestroyPipe(VkDevice d, VkPipeline p, const VkAllocationCallbacks *a) {
    (void)d; (void)p; (void)a; g_mock.live_pipes--;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_CreateSampler(VkDevice d, const VkSamplerCreateInfo *ci, const VkAllocationCallbacks *a, VkSampler *o) {
    (void)d; (void)ci; (void)a; g_mock.live_samplers++; g_mock.total_alloc_calls++;
    *o = (VkSampler)(uintptr_t)(++g_mock.next_id); return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_DestroySampler(VkDevice d, VkSampler s, const VkAllocationCallbacks *a) {
    (void)d; (void)s; (void)a; g_mock.live_samplers--;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *o) {
    (void)d; (void)a; g_mock.live_images++; g_mock.total_alloc_calls++;
    if (ci && (ci->usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0u &&
        (ci->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0u) {
        g_mock.last_storage_color_format = ci->format;
    }
    *o = (VkImage)(uintptr_t)(++g_mock.next_id); return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_DestroyImage(VkDevice d, VkImage i, const VkAllocationCallbacks *a) {
    (void)d; (void)i; (void)a; g_mock.live_images--;
}
static VKAPI_ATTR void VKAPI_CALL m_GetImageMemReqs(VkDevice d, VkImage i, VkMemoryRequirements *r) {
    (void)d; (void)i; *r = (VkMemoryRequirements){ 4096u, 256u, 0x3u };
}
static VKAPI_ATTR VkResult VKAPI_CALL m_AllocMem(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a, VkDeviceMemory *o) {
    (void)d; (void)ai; (void)a; g_mock.live_memories++; g_mock.total_alloc_calls++;
    *o = (VkDeviceMemory)(uintptr_t)(++g_mock.next_id); return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_FreeMem(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) {
    (void)d; (void)m; (void)a; g_mock.live_memories--;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_BindImageMem(VkDevice d, VkImage i, VkDeviceMemory m, VkDeviceSize off) {
    (void)d; (void)i; (void)m; (void)off; return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *o) {
    (void)d; (void)ci; (void)a; g_mock.live_image_views++; g_mock.total_alloc_calls++;
    *o = (VkImageView)(uintptr_t)(++g_mock.next_id); return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_DestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks *a) {
    (void)d; (void)v; (void)a; g_mock.live_image_views--;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_CreateBuffer(VkDevice d, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *a, VkBuffer *o) {
    (void)d; (void)ci; (void)a; g_mock.live_buffers++; g_mock.total_alloc_calls++;
    *o = (VkBuffer)(uintptr_t)(++g_mock.next_id); return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_DestroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a) {
    (void)d; (void)b; (void)a; g_mock.live_buffers--;
}
static VKAPI_ATTR void VKAPI_CALL m_GetBufferMemReqs(VkDevice d, VkBuffer b, VkMemoryRequirements *r) {
    (void)d; (void)b; *r = (VkMemoryRequirements){ sizeof(garnet_afmf_gpu_stats_t), 16u, 0x2u };
}
static VKAPI_ATTR VkResult VKAPI_CALL m_BindBufferMem(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize off) {
    (void)d; (void)b; (void)m; (void)off; return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_MapMem(VkDevice d, VkDeviceMemory m, VkDeviceSize o, VkDeviceSize sz, VkMemoryMapFlags fl, void **pp) {
    (void)d; (void)o; (void)fl;
    assert(sz == sizeof(garnet_afmf_gpu_stats_t));
    for (int i = 0; i < 16; ++i) {
        if (g_mock.mappings[i].ptr == NULL) {
            g_mock.mappings[i].mem = m;
            g_mock.mappings[i].ptr = (garnet_afmf_gpu_stats_t *)calloc(1u, sizeof(garnet_afmf_gpu_stats_t));
            g_mock.live_mappings++;
            *pp = g_mock.mappings[i].ptr;
            return VK_SUCCESS;
        }
    }
    return VK_ERROR_MEMORY_MAP_FAILED;
}
static VKAPI_ATTR void VKAPI_CALL m_UnmapMem(VkDevice d, VkDeviceMemory m) {
    (void)d;
    for (int i = 0; i < 16; ++i) {
        if (g_mock.mappings[i].ptr != NULL && g_mock.mappings[i].mem == m) {
            free(g_mock.mappings[i].ptr);
            g_mock.mappings[i].ptr = NULL;
            g_mock.mappings[i].mem = VK_NULL_HANDLE;
            g_mock.live_mappings--;
            return;
        }
    }
    assert(0 && "Unmap of unknown VkDeviceMemory");
}
static VKAPI_ATTR VkResult VKAPI_CALL m_CreateDescPool(VkDevice d, const VkDescriptorPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkDescriptorPool *o) {
    (void)d; (void)ci; (void)a; g_mock.live_desc_pools++; g_mock.total_alloc_calls++;
    *o = (VkDescriptorPool)(uintptr_t)(++g_mock.next_id); return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_DestroyDescPool(VkDevice d, VkDescriptorPool p, const VkAllocationCallbacks *a) {
    (void)d; (void)p; (void)a; g_mock.live_desc_pools--;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_AllocDescSets(VkDevice d, const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *o) {
    (void)d;
    for (uint32_t i = 0; i < ai->descriptorSetCount; ++i) o[i] = (VkDescriptorSet)(uintptr_t)(++g_mock.next_id);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_UpdateDescSets(VkDevice d, uint32_t wc, const VkWriteDescriptorSet *w, uint32_t cc, const VkCopyDescriptorSet *c) {
    (void)d; (void)wc; (void)w; (void)cc; (void)c;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_CreateCmdPool(VkDevice d, const VkCommandPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkCommandPool *o) {
    (void)d; (void)ci; (void)a; g_mock.live_cmd_pools++; g_mock.total_alloc_calls++;
    *o = (VkCommandPool)(uintptr_t)(++g_mock.next_id); return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_DestroyCmdPool(VkDevice d, VkCommandPool p, const VkAllocationCallbacks *a) {
    (void)d; (void)p; (void)a; g_mock.live_cmd_pools--;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_AllocCmdBufs(VkDevice d, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *o) {
    (void)d;
    for (uint32_t i = 0; i < ai->commandBufferCount; ++i) o[i] = (VkCommandBuffer)(uintptr_t)(++g_mock.next_id);
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_BeginCmdBuf(VkCommandBuffer c, const VkCommandBufferBeginInfo *bi) { (void)c; (void)bi; return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL m_EndCmdBuf(VkCommandBuffer c) { (void)c; return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL m_ResetCmdBuf(VkCommandBuffer c, VkCommandBufferResetFlags f) { (void)c; (void)f; return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL m_CmdBindPipe(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipeline p) { (void)c; (void)bp; (void)p; }
static VKAPI_ATTR void VKAPI_CALL m_CmdBindDS(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t fs, uint32_t dsc, const VkDescriptorSet *ds, uint32_t doc, const uint32_t *doff) {
    (void)c; (void)bp; (void)l; (void)fs; (void)dsc; (void)ds; (void)doc; (void)doff;
}
static VKAPI_ATTR void VKAPI_CALL m_CmdPushConst(VkCommandBuffer c, VkPipelineLayout l, VkShaderStageFlags sf, uint32_t off, uint32_t sz, const void *v) {
    (void)c; (void)l; (void)sf; (void)off; (void)sz; (void)v;
}
static VKAPI_ATTR void VKAPI_CALL m_CmdDispatch(VkCommandBuffer c, uint32_t x, uint32_t y, uint32_t z) {
    (void)c; (void)x; (void)y; (void)z; g_mock.total_dispatch_calls++;
}
static VKAPI_ATTR void VKAPI_CALL m_CmdBarrier(VkCommandBuffer c, VkPipelineStageFlags s1, VkPipelineStageFlags s2, VkDependencyFlags df, uint32_t mc, const VkMemoryBarrier *mb, uint32_t bc, const VkBufferMemoryBarrier *bb, uint32_t ic, const VkImageMemoryBarrier *ib) {
    (void)c; (void)s1; (void)s2; (void)df; (void)mc; (void)mb; (void)bc; (void)bb; (void)ic; (void)ib;
}
static VKAPI_ATTR void VKAPI_CALL m_CmdCopyImage(VkCommandBuffer c, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t rc, const VkImageCopy *r) {
    (void)c; (void)s; (void)sl; (void)d; (void)dl; (void)rc; (void)r;
}
static VKAPI_ATTR void VKAPI_CALL m_CmdFillBuffer(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, VkDeviceSize sz, uint32_t d) {
    (void)c; (void)b; (void)o; (void)sz; (void)d;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_CreateFence(VkDevice d, const VkFenceCreateInfo *ci, const VkAllocationCallbacks *a, VkFence *o) {
    (void)d; (void)ci; (void)a; g_mock.live_fences++; g_mock.total_alloc_calls++;
    *o = (VkFence)(uintptr_t)(++g_mock.next_id); return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_DestroyFence(VkDevice d, VkFence f, const VkAllocationCallbacks *a) {
    (void)d; (void)f; (void)a; g_mock.live_fences--;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_WaitFences(VkDevice d, uint32_t c, const VkFence *f, VkBool32 all, uint64_t t) {
    (void)d; (void)c; (void)f; (void)all; (void)t; return g_mock.fences_time_out ? VK_TIMEOUT : VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_ResetFences(VkDevice d, uint32_t c, const VkFence *f) {
    (void)d; (void)c; (void)f; return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_CreateSem(VkDevice d, const VkSemaphoreCreateInfo *ci, const VkAllocationCallbacks *a, VkSemaphore *o) {
    (void)d; (void)ci; (void)a; g_mock.live_sems++; g_mock.total_alloc_calls++;
    *o = (VkSemaphore)(uintptr_t)(++g_mock.next_id); return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_DestroySem(VkDevice d, VkSemaphore s, const VkAllocationCallbacks *a) {
    (void)d; (void)s; (void)a; g_mock.live_sems--;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_QueueSubmit(VkQueue q, uint32_t cnt, const VkSubmitInfo *si, VkFence f) {
    (void)q; (void)f;
    g_mock.total_submit_calls++;
    for (uint32_t i = 0; i < cnt; ++i) count_app_sem_waits(si[i].waitSemaphoreCount, si[i].pWaitSemaphores);
    for (int i = 0; i < 16; ++i) {
        if (g_mock.mappings[i].ptr != NULL) {
            *g_mock.mappings[i].ptr = g_mock.next_stats;
        }
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_gdpa(VkDevice d, const char *name) {
    (void)d;
#define MAP(fn, impl) if (strcmp(name, #fn) == 0) return (PFN_vkVoidFunction)(impl)
    MAP(vkDestroyDevice, m_DestroyDevice);
    MAP(vkGetDeviceQueue, m_GetDeviceQueue);
    MAP(vkDeviceWaitIdle, m_DeviceWaitIdle);
    MAP(vkCreateSwapchainKHR, m_CreateSwapchainKHR);
    MAP(vkDestroySwapchainKHR, m_DestroySwapchainKHR);
    MAP(vkGetSwapchainImagesKHR, m_GetSwapchainImagesKHR);
    MAP(vkAcquireNextImageKHR, m_AcquireNextImageKHR);
    MAP(vkQueuePresentKHR, m_QueuePresentKHR);
    if (g_mock.expose_timing_ext) MAP(vkGetSwapchainTimingPropertiesEXT, m_GetSwapchainTimingProps);
    if (g_mock.expose_antilag_ext) MAP(vkAntiLagUpdateAMD, m_AntiLagUpdateAMD);
    MAP(vkCreateShaderModule, m_CreateShaderModule);
    MAP(vkDestroyShaderModule, m_DestroyShaderModule);
    MAP(vkCreateDescriptorSetLayout, m_CreateDSL);
    MAP(vkDestroyDescriptorSetLayout, m_DestroyDSL);
    MAP(vkCreatePipelineLayout, m_CreatePL);
    MAP(vkDestroyPipelineLayout, m_DestroyPL);
    MAP(vkCreateComputePipelines, m_CreateComputePipes);
    MAP(vkDestroyPipeline, m_DestroyPipe);
    MAP(vkCreateSampler, m_CreateSampler);
    MAP(vkDestroySampler, m_DestroySampler);
    MAP(vkCreateImage, m_CreateImage);
    MAP(vkDestroyImage, m_DestroyImage);
    MAP(vkGetImageMemoryRequirements, m_GetImageMemReqs);
    MAP(vkAllocateMemory, m_AllocMem);
    MAP(vkFreeMemory, m_FreeMem);
    MAP(vkBindImageMemory, m_BindImageMem);
    MAP(vkCreateImageView, m_CreateImageView);
    MAP(vkDestroyImageView, m_DestroyImageView);
    MAP(vkCreateBuffer, m_CreateBuffer);
    MAP(vkDestroyBuffer, m_DestroyBuffer);
    MAP(vkGetBufferMemoryRequirements, m_GetBufferMemReqs);
    MAP(vkBindBufferMemory, m_BindBufferMem);
    MAP(vkMapMemory, m_MapMem);
    MAP(vkUnmapMemory, m_UnmapMem);
    MAP(vkCreateDescriptorPool, m_CreateDescPool);
    MAP(vkDestroyDescriptorPool, m_DestroyDescPool);
    MAP(vkAllocateDescriptorSets, m_AllocDescSets);
    MAP(vkUpdateDescriptorSets, m_UpdateDescSets);
    MAP(vkCreateCommandPool, m_CreateCmdPool);
    MAP(vkDestroyCommandPool, m_DestroyCmdPool);
    MAP(vkAllocateCommandBuffers, m_AllocCmdBufs);
    MAP(vkBeginCommandBuffer, m_BeginCmdBuf);
    MAP(vkEndCommandBuffer, m_EndCmdBuf);
    MAP(vkResetCommandBuffer, m_ResetCmdBuf);
    MAP(vkCmdBindPipeline, m_CmdBindPipe);
    MAP(vkCmdBindDescriptorSets, m_CmdBindDS);
    MAP(vkCmdPushConstants, m_CmdPushConst);
    MAP(vkCmdDispatch, m_CmdDispatch);
    MAP(vkCmdPipelineBarrier, m_CmdBarrier);
    MAP(vkCmdCopyImage, m_CmdCopyImage);
    MAP(vkCmdFillBuffer, m_CmdFillBuffer);
    MAP(vkCreateFence, m_CreateFence);
    MAP(vkDestroyFence, m_DestroyFence);
    MAP(vkWaitForFences, m_WaitFences);
    MAP(vkResetFences, m_ResetFences);
    MAP(vkCreateSemaphore, m_CreateSem);
    MAP(vkDestroySemaphore, m_DestroySem);
    MAP(vkQueueSubmit, m_QueueSubmit);
#undef MAP
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_gipa(VkInstance i, const char *name) {
    (void)i;
    if (strcmp(name, "vkCreateInstance") == 0) return (PFN_vkVoidFunction)m_CreateInstance;
    if (strcmp(name, "vkDestroyInstance") == 0) return (PFN_vkVoidFunction)m_DestroyInstance;
    if (strcmp(name, "vkCreateDevice") == 0) return (PFN_vkVoidFunction)m_CreateDevice;
    if (strcmp(name, "vkGetPhysicalDeviceQueueFamilyProperties") == 0) return (PFN_vkVoidFunction)m_GetPhysQueueProps;
    if (strcmp(name, "vkGetPhysicalDeviceMemoryProperties") == 0) return (PFN_vkVoidFunction)m_GetPhysMemProps;
    return NULL;
}

typedef struct {
    VkNegotiateLayerInterface iface;
    VkInstance inst;
    VkDevice dev;
    PFN_vkCreateSwapchainKHR create_sc;
    PFN_vkDestroySwapchainKHR destroy_sc;
    PFN_vkQueuePresentKHR present;
    PFN_vkDestroyDevice destroy_dev;
    PFN_vkDestroyInstance destroy_inst;
} test_session_t;

static void session_begin(test_session_t *s, bool enable_timing_ext, bool enable_antilag_ext) {
    memset(s, 0, sizeof(*s));
    s->iface.sType = LAYER_NEGOTIATE_INTERFACE_STRUCT;
    s->iface.loaderLayerInterfaceVersion = CURRENT_LOADER_LAYER_INTERFACE_VERSION;
    assert(vkNegotiateLoaderLayerInterfaceVersion(&s->iface) == VK_SUCCESS);

    PFN_vkCreateInstance ci_fn = (PFN_vkCreateInstance)s->iface.pfnGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance");
    assert(ci_fn != NULL);

    VkLayerInstanceLink ilink = { NULL, mock_gipa, NULL };
    VkLayerInstanceCreateInfo lici = {0};
    lici.sType = VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO;
    lici.function = VK_LAYER_LINK_INFO;
    lici.u.pLayerInfo = &ilink;
    VkInstanceCreateInfo ici = {0};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pNext = &lici;
    assert(ci_fn(&ici, NULL, &s->inst) == VK_SUCCESS);

    PFN_vkCreateDevice cd_fn = (PFN_vkCreateDevice)s->iface.pfnGetInstanceProcAddr(s->inst, "vkCreateDevice");
    assert(cd_fn != NULL);

    const char *exts[3];
    uint32_t ext_cnt = 0u;
    exts[ext_cnt++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    if (enable_timing_ext) exts[ext_cnt++] = VK_EXT_PRESENT_TIMING_EXTENSION_NAME;
    if (enable_antilag_ext) exts[ext_cnt++] = VK_AMD_ANTI_LAG_EXTENSION_NAME;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qcis[2] = {
        { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0u, 0u, 1u, &prio },
        { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0u, 1u, 1u, &prio },
    };
    VkPhysicalDeviceVulkan11Features f11 = {0};
    f11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    f11.storageBuffer16BitAccess = VK_TRUE;
    VkPhysicalDeviceVulkan12Features f12 = {0};
    f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    f12.pNext = &f11;
    f12.shaderFloat16 = VK_TRUE;
    f12.scalarBlockLayout = VK_TRUE;

    VkLayerDeviceLink dlink = { NULL, mock_gipa, mock_gdpa };
    VkLayerDeviceCreateInfo ldci = {0};
    ldci.sType = VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO;
    ldci.pNext = &f12;
    ldci.function = VK_LAYER_LINK_INFO;
    ldci.u.pLayerInfo = &dlink;
    VkDeviceCreateInfo dci = {0};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = &ldci;
    dci.queueCreateInfoCount = 2u;
    dci.pQueueCreateInfos = qcis;
    dci.enabledExtensionCount = ext_cnt;
    dci.ppEnabledExtensionNames = exts;
    assert(cd_fn((VkPhysicalDevice)&g_mock.phys_obj, &dci, NULL, &s->dev) == VK_SUCCESS);

    s->create_sc = (PFN_vkCreateSwapchainKHR)s->iface.pfnGetDeviceProcAddr(s->dev, "vkCreateSwapchainKHR");
    s->destroy_sc = (PFN_vkDestroySwapchainKHR)s->iface.pfnGetDeviceProcAddr(s->dev, "vkDestroySwapchainKHR");
    s->present = (PFN_vkQueuePresentKHR)s->iface.pfnGetDeviceProcAddr(s->dev, "vkQueuePresentKHR");
    s->destroy_dev = (PFN_vkDestroyDevice)s->iface.pfnGetDeviceProcAddr(s->dev, "vkDestroyDevice");
    s->destroy_inst = (PFN_vkDestroyInstance)s->iface.pfnGetInstanceProcAddr(s->inst, "vkDestroyInstance");
    assert(s->create_sc && s->destroy_sc && s->present && s->destroy_dev && s->destroy_inst);
}

static void session_end(test_session_t *s) {
    s->destroy_dev(s->dev, NULL);
    s->destroy_inst(s->inst, NULL);
}

static void write_file_str(const char *path, const char *text) {
    FILE *fp = fopen(path, "wb");
    assert(fp != NULL);
    size_t len = strlen(text);
    assert(fwrite(text, 1u, len, fp) == len);
    assert(fclose(fp) == 0);
}

static void test_unlisted_passthrough(const char *profiles_path) {
    mock_reset(UINT64_C(6250000), true, true);
    garnet_afmf_runtime_overrides_t ov = {
        .env_afmf = "",
        .profiles_path = profiles_path,
        .bundle_id = "com.example.UnlistedApp",
        .exec_path = "/Applications/UnlistedApp.app/Contents/MacOS/UnlistedApp",
        .clock_fn = mock_clock_now,
    };
    garnet_afmf_set_runtime_overrides(&ov);

    test_session_t s;
    session_begin(&s, true, true);

    /* Passthrough returns downstream pointers directly without interception. */
    assert(s.create_sc == m_CreateSwapchainKHR);
    assert(s.destroy_sc == m_DestroySwapchainKHR);
    assert(s.present == m_QueuePresentKHR);
    assert(g_mock.total_alloc_calls == 0);

    VkSwapchainCreateInfoKHR sci = {0};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.minImageCount = 3u;
    sci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
    sci.imageExtent = (VkExtent2D){ 1920u, 1080u };
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    assert(s.create_sc(s.dev, &sci, NULL, &sc) == VK_SUCCESS);

    uint32_t img_idx = 0u;
    VkPresentInfoKHR pi = {0};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.swapchainCount = 1u;
    pi.pSwapchains = &sc;
    pi.pImageIndices = &img_idx;
    assert(s.present((VkQueue)&g_mock.gfx_q, &pi) == VK_SUCCESS);

    assert(g_mock.present_count == 1);
    assert(g_mock.total_alloc_calls == 0);
    assert(g_mock.antilag_count == 0);
    assert(g_mock.total_dispatch_calls == 0);

    s.destroy_sc(s.dev, sc, NULL);
    session_end(&s);
    mock_assert_zero_leaks();
}

static void test_symlink_profiles_refused(const char *real_profiles_path, const char *sym_path) {
    unlink(sym_path);
    assert(symlink(real_profiles_path, sym_path) == 0);

    mock_reset(UINT64_C(6250000), true, true);
    garnet_afmf_runtime_overrides_t ov = {
        .env_afmf = "",
        .profiles_path = sym_path,
        .bundle_id = "com.example.AllowedGame",
        .exec_path = "/Applications/AllowedGame.app/Contents/MacOS/AllowedGame",
        .clock_fn = mock_clock_now,
    };
    garnet_afmf_set_runtime_overrides(&ov);

    test_session_t s;
    session_begin(&s, true, true);
    assert(s.present == m_QueuePresentKHR);
    assert(g_mock.total_alloc_calls == 0);
    session_end(&s);
    mock_assert_zero_leaks();
    unlink(sym_path);
}

static void test_allowlisted_steady_cut_and_resize(const char *profiles_path) {
    /* 160 Hz display (6.25 ms refresh), 80 FPS base (12.5 ms interval). */
    const uint64_t refresh_ns = UINT64_C(6250000);
    const uint64_t dt_ns = UINT64_C(12500000);
    mock_reset(refresh_ns, true, true);

    garnet_afmf_runtime_overrides_t ov = {
        .env_afmf = "",
        .profiles_path = profiles_path,
        .bundle_id = "com.example.AllowedGame",
        .exec_path = "/Applications/AllowedGame.app/Contents/MacOS/AllowedGame",
        .clock_fn = mock_clock_now,
        .recover_stable_frames_override = 3u,
    };
    garnet_afmf_set_runtime_overrides(&ov);

    test_session_t s;
    session_begin(&s, true, true);
    assert(s.present != m_QueuePresentKHR);

    VkSwapchainCreateInfoKHR sci = {0};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.minImageCount = 3u;
    sci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
    sci.imageExtent = (VkExtent2D){ 2560u, 1440u };
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    assert(s.create_sc(s.dev, &sci, NULL, &sc) == VK_SUCCESS);

    uint32_t img_idx = 0u;
    VkSemaphore app_sem = (VkSemaphore)(uintptr_t)0x9999u;
    VkPresentInfoKHR pi = {0};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1u;
    pi.pWaitSemaphores = &app_sem;
    pi.swapchainCount = 1u;
    pi.pSwapchains = &sc;
    pi.pImageIndices = &img_idx;

    g_mock_clock_ns = UINT64_C(1000000000);
    /* Frame 0 (warmup) + Frames 1..2 (hysteresis) -> 1 downstream present each. */
    for (int f = 0; f < 3; ++f) {
        g_mock.present_count = 0;
        assert(s.present((VkQueue)&g_mock.gfx_q, &pi) == VK_SUCCESS);
        assert(g_mock.present_count == 1);
        g_mock_clock_ns += dt_ns;
    }

    /* Frame 3 (steady 80 FPS @ 160 Hz) -> 2 paced presents with t_prev + dt/2 + AntiLag! */
    uint64_t t_prev = g_mock_clock_ns - dt_ns;
    g_mock.present_count = 0;
    g_mock.next_acquire_idx = 2u;
    assert(s.present((VkQueue)&g_mock.gfx_q, &pi) == VK_SUCCESS);
    assert(g_mock.present_count == 2);
    assert(g_mock.presents[0].image_index == 2u);
    assert(g_mock.presents[0].has_timing);
    assert(g_mock.presents[0].target_time == t_prev + dt_ns / 2u);
    assert(g_mock.presents[1].image_index == 0u);
    assert(g_mock.presents[1].has_timing);
    assert(g_mock.presents[1].target_time == g_mock_clock_ns);
    assert(g_mock.antilag_count == 4);
    assert(g_mock.antilags[3].mode == VK_ANTI_LAG_MODE_ON_AMD);
    assert(g_mock.antilags[3].stage == VK_ANTI_LAG_STAGE_PRESENT_AMD);
    assert(g_mock.antilags[3].frame_index == 4u);

    /* Scene cut on next frame -> instant bypass (1 downstream present). */
    g_mock_clock_ns += dt_ns;
    g_mock.next_stats.scd_flag = 1u;
    g_mock.next_stats.sum_sad_fixed = 600u * 100u;
    g_mock.present_count = 0;
    assert(s.present((VkQueue)&g_mock.gfx_q, &pi) == VK_SUCCESS);
    assert(g_mock.present_count == 1);
    assert(g_mock.presents[0].image_index == 0u);

    /* Restore calm stats: hysteresis holds bypass for 2 frames, then re-engages on frame 3. */
    g_mock.next_stats.scd_flag = 0u;
    g_mock.next_stats.sum_sad_fixed = 41u * 100u;
    for (int k = 0; k < 2; ++k) {
        g_mock_clock_ns += dt_ns;
        g_mock.present_count = 0;
        assert(s.present((VkQueue)&g_mock.gfx_q, &pi) == VK_SUCCESS);
        assert(g_mock.present_count == 1);
    }
    g_mock_clock_ns += dt_ns;
    g_mock.present_count = 0;
    assert(s.present((VkQueue)&g_mock.gfx_q, &pi) == VK_SUCCESS);
    assert(g_mock.present_count == 2);

    /* Swapchain resize: new swapchain resets warmup/guard and old swapchain cleans up with 0 leaks. */
    VkSwapchainCreateInfoKHR sci2 = sci;
    sci2.imageExtent = (VkExtent2D){ 3840u, 2160u };
    sci2.oldSwapchain = sc;
    VkSwapchainKHR sc2 = VK_NULL_HANDLE;
    assert(s.create_sc(s.dev, &sci2, NULL, &sc2) == VK_SUCCESS);
    s.destroy_sc(s.dev, sc, NULL);

    pi.pSwapchains = &sc2;
    g_mock_clock_ns += dt_ns;
    g_mock.present_count = 0;
    assert(s.present((VkQueue)&g_mock.gfx_q, &pi) == VK_SUCCESS);
    assert(g_mock.present_count == 1);

    s.destroy_sc(s.dev, sc2, NULL);
    session_end(&s);
    mock_assert_zero_leaks();
}

static void test_fallback_without_optional_extensions(const char *profiles_path) {
    const uint64_t dt_ns = UINT64_C(16666667); /* 60 FPS */
    mock_reset(0u, false, false);

    garnet_afmf_runtime_overrides_t ov = {
        .env_afmf = "",
        .profiles_path = profiles_path,
        .bundle_id = "com.example.AllowedGame",
        .exec_path = "/Applications/AllowedGame.app/Contents/MacOS/AllowedGame",
        .clock_fn = mock_clock_now,
        .recover_stable_frames_override = 2u,
    };
    garnet_afmf_set_runtime_overrides(&ov);

    test_session_t s;
    session_begin(&s, false, false);

    VkSwapchainCreateInfoKHR sci = {0};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.minImageCount = 3u;
    sci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
    sci.imageExtent = (VkExtent2D){ 1920u, 1080u };
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    assert(s.create_sc(s.dev, &sci, NULL, &sc) == VK_SUCCESS);

    uint32_t img_idx = 0u;
    VkPresentInfoKHR pi = {0};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.swapchainCount = 1u;
    pi.pSwapchains = &sc;
    pi.pImageIndices = &img_idx;

    g_mock_clock_ns = UINT64_C(2000000000);
    for (int f = 0; f < 3; ++f) {
        g_mock.present_count = 0;
        assert(s.present((VkQueue)&g_mock.gfx_q, &pi) == VK_SUCCESS);
        g_mock_clock_ns += dt_ns;
    }
    assert(g_mock.present_count == 2);
    assert(!g_mock.presents[0].has_timing);
    assert(!g_mock.presents[1].has_timing);
    assert(g_mock.antilag_count == 0);

    s.destroy_sc(s.dev, sc, NULL);
    session_end(&s);
    mock_assert_zero_leaks();
}

/* A binary semaphore may be waited once per signal, also when the 50 ms analysis wait times out. */
static void test_fence_timeout_waits_app_semaphore_once(const char *profiles_path) {
    mock_reset(0u, false, false);

    garnet_afmf_runtime_overrides_t ov = {
        .env_afmf = "",
        .profiles_path = profiles_path,
        .bundle_id = "com.example.AllowedGame",
        .exec_path = "/Applications/AllowedGame.app/Contents/MacOS/AllowedGame",
        .clock_fn = mock_clock_now,
        .recover_stable_frames_override = 1u,
    };
    garnet_afmf_set_runtime_overrides(&ov);

    test_session_t s;
    session_begin(&s, false, false);

    VkSwapchainCreateInfoKHR sci = {0};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.minImageCount = 3u;
    sci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
    sci.imageExtent = (VkExtent2D){ 1920u, 1080u };
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    assert(s.create_sc(s.dev, &sci, NULL, &sc) == VK_SUCCESS);

    uint32_t img_idx = 0u;
    const VkSemaphore app_sem = MOCK_APP_SEM;
    VkPresentInfoKHR pi = {0};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1u;
    pi.pWaitSemaphores = &app_sem;
    pi.swapchainCount = 1u;
    pi.pSwapchains = &sc;
    pi.pImageIndices = &img_idx;

    g_mock_clock_ns = UINT64_C(2000000000);
    /* Seed, one good frame, two frames with the GPU stuck, one recovered frame. */
    for (int f = 0; f < 5; ++f) {
        g_mock.fences_time_out = f == 2 || f == 3;
        g_mock.present_count = 0;
        g_mock.app_sem_waits = 0;
        assert(s.present((VkQueue)&g_mock.gfx_q, &pi) == VK_SUCCESS);
        assert(g_mock.app_sem_waits == 1);
        if (g_mock.fences_time_out) assert(g_mock.present_count == 1);
        g_mock_clock_ns += UINT64_C(16666667);
    }
    g_mock.fences_time_out = false;

    s.destroy_sc(s.dev, sc, NULL);
    session_end(&s);
    mock_assert_zero_leaks();
}

#include <math.h>
#include "../garnet-fx/garnet_mlfg.h"

typedef struct {
    int create_calls;
    int destroy_calls;
    int dispatch_calls;
    float last_dt_seconds;
    float last_phase_t;
} mock_ml_backend_state_t;

static mock_ml_backend_state_t g_mock_ml;

static void *mock_ml_create(const garnet_fx_vk_host_t *host, uint32_t w, uint32_t h,
                            VkFormat fmt, uint32_t mult) {
    assert(host && host->device && w > 0u && h > 0u && fmt != VK_FORMAT_UNDEFINED && mult >= 2u);
    g_mock_ml.create_calls++;
    return &g_mock_ml;
}

static void mock_ml_destroy(void *ctx) {
    assert(ctx == &g_mock_ml);
    g_mock_ml.destroy_calls++;
}

static VkResult mock_ml_dispatch(void *ctx, VkCommandBuffer cmd,
                                 const garnet_fx_image_t *prev_color,
                                 const garnet_fx_image_t *curr_color,
                                 const garnet_fx_image_t *out_color,
                                 uint32_t w, uint32_t h,
                                 float phase_t, float delta_time_seconds,
                                 garnet_afmf_ml_confidence_t *conf_out) {
    assert(ctx == &g_mock_ml && cmd && prev_color && curr_color && out_color && w > 0u && h > 0u);
    g_mock_ml.dispatch_calls++;
    g_mock_ml.last_phase_t = phase_t;
    g_mock_ml.last_dt_seconds = delta_time_seconds;
    if (conf_out) {
        conf_out->confidence = 1.0f;
        conf_out->mean_motion_px = 0.0f;
        conf_out->scene_cut_score = 0.0f;
        conf_out->scene_cut = 0u;
    }
    return VK_SUCCESS;
}

static void test_ml_backend_receives_measured_dt_seconds(const char *profiles_path) {
    const garnet_afmf_ml_backend_t ml_backend = {
        mock_ml_create, mock_ml_destroy, mock_ml_dispatch
    };
    const uint64_t rates_dt_ns[2] = { UINT64_C(8333333), UINT64_C(20833333) }; /* 120 Hz, 48 Hz */
    const float expected_dt_s[2] = { 8333333.0f * 1e-9f, 20833333.0f * 1e-9f };

    for (int r = 0; r < 2; ++r) {
        mock_reset(UINT64_C(4166667), true, false); /* 240 Hz display so both 120 & 48 Hz interpolate */
        memset(&g_mock_ml, 0, sizeof(g_mock_ml));

        garnet_afmf_runtime_overrides_t ov = {0};
        ov.env_afmf = "";
        ov.profiles_path = profiles_path;
        ov.bundle_id = "com.example.AllowedGame";
        ov.exec_path = "/Applications/AllowedGame.app/Contents/MacOS/AllowedGame";
        ov.clock_fn = mock_clock_now;
        ov.recover_stable_frames_override = 3u;
        ov.ml_backend = &ml_backend;
        garnet_afmf_set_runtime_overrides(&ov);

        test_session_t s;
        session_begin(&s, true, false);

        VkSwapchainCreateInfoKHR sci = {0};
        sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        sci.minImageCount = 3u;
        sci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
        sci.imageExtent = (VkExtent2D){ 1280u, 720u };
        VkSwapchainKHR sc = VK_NULL_HANDLE;
        assert(s.create_sc(s.dev, &sci, NULL, &sc) == VK_SUCCESS);

        uint32_t img_idx = 0u;
        VkPresentInfoKHR pi = {0};
        pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        pi.swapchainCount = 1u;
        pi.pSwapchains = &sc;
        pi.pImageIndices = &img_idx;

        g_mock_clock_ns = UINT64_C(3000000000);
        g_mock.next_acquire_idx = 2u;
        for (int f = 0; f < 4; ++f) {
            assert(s.present((VkQueue)&g_mock.gfx_q, &pi) == VK_SUCCESS);
            g_mock_clock_ns += rates_dt_ns[r];
        }
        assert(g_mock_ml.create_calls == 1);
        assert(g_mock_ml.dispatch_calls == 1);
        assert(fabsf(g_mock_ml.last_dt_seconds - expected_dt_s[r]) < 1e-6f);

        s.destroy_sc(s.dev, sc, NULL);
        assert(g_mock_ml.destroy_calls == 1);
        session_end(&s);
        mock_assert_zero_leaks();
    }
}

static void test_format_matching_suboptimal_and_fallback(const char *profiles_path) {
    /* 1. BGRA8 swapchain must create BGRA8 interp_color (no R/B strobe) and handle VK_SUBOPTIMAL_KHR. */
    mock_reset(UINT64_C(8333333), true, false);
    garnet_afmf_runtime_overrides_t ov = {0};
    ov.env_afmf = "";
    ov.profiles_path = profiles_path;
    ov.bundle_id = "com.example.AllowedGame";
    ov.exec_path = "/Applications/AllowedGame.app/Contents/MacOS/AllowedGame";
    ov.clock_fn = mock_clock_now;
    ov.recover_stable_frames_override = 2u;
    garnet_afmf_set_runtime_overrides(&ov);

    test_session_t s;
    session_begin(&s, true, false);

    VkSwapchainCreateInfoKHR sci = {0};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.minImageCount = 3u;
    sci.imageFormat = VK_FORMAT_B8G8R8A8_SRGB;
    sci.imageExtent = (VkExtent2D){ 1280u, 720u };
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    assert(s.create_sc(s.dev, &sci, NULL, &sc) == VK_SUCCESS);
    assert(g_mock.last_storage_color_format == VK_FORMAT_B8G8R8A8_UNORM);

    /* Prime history + steady frames, then return VK_SUBOPTIMAL_KHR from AcquireNextImageKHR:
     * must still interpolate & present both interp and real images (no leaked acquired image). */
    uint32_t img_idx = 0u;
    VkPresentInfoKHR pi = {0};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.swapchainCount = 1u;
    pi.pSwapchains = &sc;
    pi.pImageIndices = &img_idx;
    g_mock_clock_ns = UINT64_C(4000000000);
    g_mock.next_acquire_idx = 2u;
    g_mock.next_acquire_result = VK_SUBOPTIMAL_KHR;
    int prev_presents = 0;
    bool saw_suboptimal_interp = false;
    for (int f = 0; f < 4; ++f) {
        VkResult pr = s.present((VkQueue)&g_mock.gfx_q, &pi);
        if (pr == VK_SUBOPTIMAL_KHR && g_mock.present_count == prev_presents + 2) {
            saw_suboptimal_interp = true;
        }
        prev_presents = g_mock.present_count;
        g_mock_clock_ns += UINT64_C(16666667);
    }
    assert(saw_suboptimal_interp);
    s.destroy_sc(s.dev, sc, NULL);

    /* 2. Unsupported HDR RGBA16F format must disable AFMF cleanly (0 swapchain images created). */
    int imgs_before = g_mock.live_images;
    sci.imageFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
    sc = VK_NULL_HANDLE;
    assert(s.create_sc(s.dev, &sci, NULL, &sc) == VK_SUCCESS);
    assert(g_mock.live_images == imgs_before);
    g_mock.present_count = 0;
    assert(s.present((VkQueue)&g_mock.gfx_q, &pi) == VK_SUCCESS);
    assert(g_mock.present_count == 1);
    s.destroy_sc(s.dev, sc, NULL);

    /* 3. Transfer-usage fallback must skip AFMF resource init (0 swapchain images created). */
    g_mock.fail_augmented_swapchain_create = true;
    sci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sc = VK_NULL_HANDLE;
    assert(s.create_sc(s.dev, &sci, NULL, &sc) == VK_SUCCESS);
    assert(g_mock.live_images == imgs_before);
    g_mock.fail_augmented_swapchain_create = false;
    s.destroy_sc(s.dev, sc, NULL);

    session_end(&s);
    mock_assert_zero_leaks();
}

static uint64_t g_captured_afmf_host_features = 0ull;
static int g_captured_afmf_create_calls = 0;
static int g_captured_afmf_destroy_calls = 0;

static void *host_feat_ml_create(const garnet_fx_vk_host_t *host, uint32_t w, uint32_t h,
                                 VkFormat fmt, uint32_t mult) {
    (void)w; (void)h; (void)fmt; (void)mult;
    g_captured_afmf_host_features = host ? host->host_features : 0ull;
    g_captured_afmf_create_calls++;
    return malloc(16u);
}
static void host_feat_ml_destroy(void *ctx) {
    g_captured_afmf_destroy_calls++;
    free(ctx);
}
static VkResult host_feat_ml_dispatch(void *ctx, VkCommandBuffer cmd,
                                      const garnet_fx_image_t *p, const garnet_fx_image_t *c,
                                      const garnet_fx_image_t *o, uint32_t w, uint32_t h,
                                      float t, float dt, garnet_afmf_ml_confidence_t *conf) {
    (void)ctx; (void)cmd; (void)p; (void)c; (void)o; (void)w; (void)h; (void)t; (void)dt;
    if (conf) { conf->confidence = 1.0f; conf->scene_cut = 0u; }
    return VK_SUCCESS;
}

static void test_fx_host_features_framegen_off_and_multi_swapchain(
    const char *profiles_path, const char *dir_buf
) {
    char fx_off_path[640];
    snprintf(fx_off_path, sizeof(fx_off_path), "%s/fx-config-off.json", dir_buf);
    write_file_str(fx_off_path, "{ \"schemaVersion\": 1, \"framegen\": \"off\" }\n");

    const garnet_afmf_ml_backend_t feat_be = {
        .create = host_feat_ml_create,
        .destroy = host_feat_ml_destroy,
        .dispatch = host_feat_ml_dispatch,
    };

    /* 1. Verify enabled Vulkan 1.1/1.2 features propagate into ml_host.host_features,
     * and concurrent two-swapchain resize cleans up both cleanly with 0 leaks. */
    g_captured_afmf_host_features = 0ull;
    g_captured_afmf_create_calls = 0;
    g_captured_afmf_destroy_calls = 0;
    mock_reset(UINT64_C(6250000), true, true);
    garnet_afmf_runtime_overrides_t ov = {
        .env_afmf = "",
        .profiles_path = profiles_path,
        .bundle_id = "com.example.AllowedGame",
        .exec_path = "/Applications/AllowedGame.app/Contents/MacOS/AllowedGame",
        .clock_fn = mock_clock_now,
        .ml_backend = &feat_be,
    };
    garnet_afmf_set_runtime_overrides(&ov);

    test_session_t s;
    session_begin(&s, true, true);
    VkSwapchainCreateInfoKHR sci = {0};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.minImageCount = 3u;
    sci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
    sci.imageExtent = (VkExtent2D){ 1920u, 1080u };
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    VkSwapchainKHR sc1 = VK_NULL_HANDLE, sc2 = VK_NULL_HANDLE;
    assert(s.create_sc(s.dev, &sci, NULL, &sc1) == VK_SUCCESS);
    assert((g_captured_afmf_host_features & GARNET_FX_HOST_FEAT_SHADER_FLOAT16) != 0ull);
    assert((g_captured_afmf_host_features & GARNET_FX_HOST_FEAT_SCALAR_BLOCK_LAYOUT) != 0ull);

    /* Create second concurrent swapchain (resize), destroy first, present on second. */
    sci.imageExtent = (VkExtent2D){ 2560u, 1440u };
    assert(s.create_sc(s.dev, &sci, NULL, &sc2) == VK_SUCCESS);
    assert(g_captured_afmf_create_calls == 2);
    s.destroy_sc(s.dev, sc1, NULL);
    assert(g_captured_afmf_destroy_calls == 1);

    uint32_t img_idx = 0u;
    VkPresentInfoKHR pi = {0};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.swapchainCount = 1u;
    pi.pSwapchains = &sc2;
    pi.pImageIndices = &img_idx;
    g_mock_clock_ns = UINT64_C(100000000);
    for (int i = 0; i < 6; ++i) {
        assert(s.present((VkQueue)&g_mock.gfx_q, &pi) == VK_SUCCESS);
        g_mock_clock_ns += UINT64_C(12500000);
    }
    assert(g_mock.present_count > 6);
    s.destroy_sc(s.dev, sc2, NULL);
    assert(g_captured_afmf_destroy_calls == 2);
    session_end(&s);
    mock_assert_zero_leaks();

    /* 2. Verify fx-config.json framegen=off suppresses AFMF interpolation completely. */
    g_captured_afmf_create_calls = 0;
    mock_reset(UINT64_C(6250000), true, true);
    ov.fx_config_path = fx_off_path;
    garnet_afmf_set_runtime_overrides(&ov);

    session_begin(&s, true, true);
    VkSwapchainKHR sc_off = VK_NULL_HANDLE;
    assert(s.create_sc(s.dev, &sci, NULL, &sc_off) == VK_SUCCESS);
    assert(g_captured_afmf_create_calls == 0);
    pi.pSwapchains = &sc_off;
    g_mock_clock_ns = UINT64_C(100000000);
    for (int i = 0; i < 6; ++i) {
        assert(s.present((VkQueue)&g_mock.gfx_q, &pi) == VK_SUCCESS);
        g_mock_clock_ns += UINT64_C(12500000);
    }
    assert(g_mock.present_count == 6);
    s.destroy_sc(s.dev, sc_off, NULL);
    session_end(&s);
    mock_assert_zero_leaks();
    unlink(fx_off_path);
}

int main(void) {
    char tmp_dir[] = "/tmp/garnet-afmf-test-XXXXXX";
    const char *tmpdir_env = getenv("TMPDIR");
    char dir_buf[512];
    if (tmpdir_env && tmpdir_env[0]) {
        int n = snprintf(dir_buf, sizeof(dir_buf), "%s/afmf-layer-test-%ld", tmpdir_env, (long)getpid());
        assert(n > 0 && (size_t)n < sizeof(dir_buf));
        (void)mkdir(dir_buf, 0700);
    } else {
        assert(mkdtemp(tmp_dir) != NULL);
        snprintf(dir_buf, sizeof(dir_buf), "%s", tmp_dir);
    }

    char profiles_path[640];
    char sym_path[640];
    snprintf(profiles_path, sizeof(profiles_path), "%s/app-profiles.json", dir_buf);
    snprintf(sym_path, sizeof(sym_path), "%s/sym-profiles.json", dir_buf);

    write_file_str(
        profiles_path,
        "{\n"
        "  \"schemaVersion\": 1,\n"
        "  \"profiles\": [\n"
        "    {\n"
        "      \"id\": \"com.example.AllowedGame\",\n"
        "      \"bundleIdentifier\": \"com.example.AllowedGame\",\n"
        "      \"executableName\": \"AllowedGame\",\n"
        "      \"appPath\": \"/Applications/AllowedGame.app\",\n"
        "      \"experimentalAFMF\": true,\n"
        "      \"afmfStrict\": true\n"
        "    }\n"
        "  ]\n"
        "}\n"
    );

    test_unlisted_passthrough(profiles_path);
    test_symlink_profiles_refused(profiles_path, sym_path);
    test_allowlisted_steady_cut_and_resize(profiles_path);
    test_fallback_without_optional_extensions(profiles_path);
    test_fence_timeout_waits_app_semaphore_once(profiles_path);
    test_ml_backend_receives_measured_dt_seconds(profiles_path);
    test_format_matching_suboptimal_and_fallback(profiles_path);
    test_fx_host_features_framegen_off_and_multi_swapchain(profiles_path, dir_buf);

    garnet_afmf_set_runtime_overrides(NULL);
    unlink(profiles_path);
    rmdir(dir_buf);
    puts("PASS: VK_LAYER_GARNET_afmf mock-Vulkan integration tests (passthrough, allowlist, timing, AntiLag, scene cut, resize, 0 leaks)");
    return 0;
}
