/* Host ASan/UBSan test suite for garnet_mlfg:
 * - ABI v2 static_asserts (v1 prefix & v2 struct sizes unchanged)
 * - 'GMLF' weight container fail-closed parsing, SHA-256, O_NOFOLLOW file loading
 * - Deterministic baseline weights, FP16/FP8 host reference MLP, 2x/3x/4x schedules, scene-cut confidence
 * - Mock Vulkan lifecycle, FP8 vs FP16 shader selection, push constants, layout barriers, zero handle leaks
 * - Color-only AFMF external ABI v2 provider delegation & fail-closed fallback
 * - Optional SPIR-V header consistency verification when SPV dir is provided as argv[2]
 */
#define _POSIX_C_SOURCE 200809L
#define VK_NO_PROTOTYPES

#include "garnet_fx_provider.h"
#include "garnet_mlfg.h"
#include "garnet_mlfg_spv.h"
#include "garnet_mlfg_weights.h"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

/* Explicit C++ ABI v2 layout assertions. */
static_assert(GARNET_FX_PROVIDER_ABI_VERSION == 2u, "ABI version must stay 2");
static_assert(GARNET_FX_VK_HOST_V1_SIZE == 80u, "vk_host v1 size drifted");
static_assert(sizeof(garnet_fx_vk_host_t) == 128u, "vk_host v2 size drifted");
static_assert(GARNET_FX_EFFECT_DESC_V1_SIZE == 80u, "effect_desc v1 size drifted");
static_assert(sizeof(garnet_fx_effect_desc_t) == 120u, "effect_desc v2 size drifted");
static_assert(GARNET_FX_FRAME_V1_SIZE == 648u, "frame v1 size drifted");
static_assert(sizeof(garnet_fx_frame_t) == 712u, "frame v2 size drifted");
static_assert(GARNET_FX_PROVIDER_V1_SIZE == 64u, "provider v1 size drifted");
static_assert(sizeof(garnet_fx_provider_t) == 88u, "provider v2 size drifted");
static_assert(GARNET_FX_PROV_CAP_MULTI_FRAME_GEN == (1u << 5), "MULTI_FRAME_GEN cap bit mismatch");
static_assert(GARNET_FX_PROV_CAP_COLOR_ONLY_FG == (1u << 6), "COLOR_ONLY_FG cap bit mismatch");
static_assert(GARNET_FX_CFG_KEY_INTERP_T_F32 == 1u, "INTERP_T_F32 key mismatch");
static_assert(GARNET_FX_CFG_KEY_MULTIPLIER_U32 == 2u, "MULTIPLIER_U32 key mismatch");

namespace {

struct DispatchRecord {
    uint32_t x, y, z;
};

struct PushRecord {
    uint32_t size;
    uint8_t bytes[64];
};

struct MockVkState {
    uint64_t next_handle = 100u;
    int live_shaders = 0;
    int live_dsls = 0;
    int live_pls = 0;
    int live_pipelines = 0;
    int live_pools = 0;
    int live_samplers = 0;
    int live_buffers = 0;
    int live_images = 0;
    int live_views = 0;
    int live_mems = 0;
    int live_maps = 0;

    int fail_pipeline_at = -1;
    int pipeline_create_calls = 0;
    bool saw_fp8_shader = false;
    bool saw_f16_shader = false;
    bool saw_wave32_req = false;

    uint32_t fill_calls = 0;
    uint32_t update_set_calls = 0;
    uint32_t barrier_calls = 0;
    uint32_t barrier2_calls = 0;
    uint32_t image_transitions = 0;
    std::vector<DispatchRecord> dispatches;
    std::vector<PushRecord> pushes;

    /* Backed host memory allocations so map/unmap and stats readback are real. */
    struct MemBlock {
        VkDeviceMemory handle;
        std::vector<uint8_t> data;
        bool mapped;
    };
    std::vector<MemBlock> mems;
    VkDeviceMemory stats_mem = VK_NULL_HANDLE;

    void reset_recording() {
        fill_calls = 0;
        update_set_calls = 0;
        barrier_calls = 0;
        barrier2_calls = 0;
        image_transitions = 0;
        dispatches.clear();
        pushes.clear();
    }

    void reset_all() {
        *this = MockVkState{};
    }

    bool all_clean() const {
        return live_shaders == 0 && live_dsls == 0 && live_pls == 0 &&
               live_pipelines == 0 && live_pools == 0 && live_samplers == 0 &&
               live_buffers == 0 && live_images == 0 && live_views == 0 &&
               live_mems == 0 && live_maps == 0 && mems.empty();
    }
};

MockVkState g_vk;

template <typename T>
T alloc_handle() { return (T)(uintptr_t)(g_vk.next_handle++); }

VKAPI_ATTR void VKAPI_CALL mock_get_mem_props(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties *out) {
    std::memset(out, 0, sizeof(*out));
    out->memoryTypeCount = 2u;
    out->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    out->memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    out->memoryHeapCount = 1u;
    out->memoryHeaps[0].size = 1024ull * 1024ull * 1024ull;
}

VKAPI_ATTR VkResult VKAPI_CALL mock_create_shader(VkDevice, const VkShaderModuleCreateInfo *ci,
                                                  const VkAllocationCallbacks *, VkShaderModule *out) {
    assert(ci && ci->codeSize >= 20 && (ci->codeSize & 3u) == 0u && ci->pCode[0] == 0x07230203u);
    if (ci->codeSize == sizeof(garnet_mlfg_wmma_block_fp8_spv) &&
        std::memcmp(ci->pCode, garnet_mlfg_wmma_block_fp8_spv, ci->codeSize) == 0)
        g_vk.saw_fp8_shader = true;
    if (ci->codeSize == sizeof(garnet_mlfg_wmma_block_f16_spv) &&
        std::memcmp(ci->pCode, garnet_mlfg_wmma_block_f16_spv, ci->codeSize) == 0)
        g_vk.saw_f16_shader = true;
    ++g_vk.live_shaders;
    *out = alloc_handle<VkShaderModule>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mock_destroy_shader(VkDevice, VkShaderModule m, const VkAllocationCallbacks *) {
    if (m) --g_vk.live_shaders;
}
VKAPI_ATTR VkResult VKAPI_CALL mock_create_dsl(VkDevice, const VkDescriptorSetLayoutCreateInfo *,
                                               const VkAllocationCallbacks *, VkDescriptorSetLayout *out) {
    ++g_vk.live_dsls;
    *out = alloc_handle<VkDescriptorSetLayout>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mock_destroy_dsl(VkDevice, VkDescriptorSetLayout l, const VkAllocationCallbacks *) {
    if (l) --g_vk.live_dsls;
}
VKAPI_ATTR VkResult VKAPI_CALL mock_create_pl(VkDevice, const VkPipelineLayoutCreateInfo *,
                                              const VkAllocationCallbacks *, VkPipelineLayout *out) {
    ++g_vk.live_pls;
    *out = alloc_handle<VkPipelineLayout>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mock_destroy_pl(VkDevice, VkPipelineLayout l, const VkAllocationCallbacks *) {
    if (l) --g_vk.live_pls;
}
VKAPI_ATTR VkResult VKAPI_CALL mock_create_pipelines(VkDevice, VkPipelineCache, uint32_t count,
                                                     const VkComputePipelineCreateInfo *cis,
                                                     const VkAllocationCallbacks *, VkPipeline *outs) {
    const int idx = g_vk.pipeline_create_calls++;
    if (g_vk.fail_pipeline_at >= 0 && idx == g_vk.fail_pipeline_at) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    for (uint32_t i = 0; i < count; ++i) {
        if (cis[i].stage.pNext) {
            const auto *sg = (const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo *)cis[i].stage.pNext;
            if (sg->sType == VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO &&
                sg->requiredSubgroupSize == 32u)
                g_vk.saw_wave32_req = true;
        }
        ++g_vk.live_pipelines;
        outs[i] = alloc_handle<VkPipeline>();
    }
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mock_destroy_pipeline(VkDevice, VkPipeline p, const VkAllocationCallbacks *) {
    if (p) --g_vk.live_pipelines;
}
VKAPI_ATTR VkResult VKAPI_CALL mock_create_pool(VkDevice, const VkDescriptorPoolCreateInfo *,
                                                const VkAllocationCallbacks *, VkDescriptorPool *out) {
    ++g_vk.live_pools;
    *out = alloc_handle<VkDescriptorPool>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mock_destroy_pool(VkDevice, VkDescriptorPool p, const VkAllocationCallbacks *) {
    if (p) --g_vk.live_pools;
}
VKAPI_ATTR VkResult VKAPI_CALL mock_alloc_sets(VkDevice, const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *outs) {
    for (uint32_t i = 0; i < ai->descriptorSetCount; ++i) outs[i] = alloc_handle<VkDescriptorSet>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mock_update_sets(VkDevice, uint32_t count, const VkWriteDescriptorSet *,
                                            uint32_t, const VkCopyDescriptorSet *) {
    g_vk.update_set_calls += count;
}
VKAPI_ATTR VkResult VKAPI_CALL mock_create_sampler(VkDevice, const VkSamplerCreateInfo *,
                                                   const VkAllocationCallbacks *, VkSampler *out) {
    ++g_vk.live_samplers;
    *out = alloc_handle<VkSampler>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mock_destroy_sampler(VkDevice, VkSampler s, const VkAllocationCallbacks *) {
    if (s) --g_vk.live_samplers;
}
VKAPI_ATTR VkResult VKAPI_CALL mock_create_buffer(VkDevice, const VkBufferCreateInfo *ci,
                                                  const VkAllocationCallbacks *, VkBuffer *out) {
    assert(ci && ci->size > 0);
    ++g_vk.live_buffers;
    *out = (VkBuffer)(uintptr_t)(ci->size | (g_vk.next_handle++ << 32));
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mock_destroy_buffer(VkDevice, VkBuffer b, const VkAllocationCallbacks *) {
    if (b) --g_vk.live_buffers;
}
VKAPI_ATTR void VKAPI_CALL mock_get_buf_reqs(VkDevice, VkBuffer b, VkMemoryRequirements *req) {
    req->size = (VkDeviceSize)((uint64_t)(uintptr_t)b & 0xffffffffull);
    req->alignment = 256u;
    req->memoryTypeBits = 0x3u;
}
VKAPI_ATTR VkResult VKAPI_CALL mock_bind_buf_mem(VkDevice, VkBuffer b, VkDeviceMemory m, VkDeviceSize) {
    const uint64_t sz = (uint64_t)(uintptr_t)b & 0xffffffffull;
    if (sz == sizeof(garnet_mlfg_gpu_stats_t)) g_vk.stats_mem = m;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL mock_create_image(VkDevice, const VkImageCreateInfo *,
                                                 const VkAllocationCallbacks *, VkImage *out) {
    ++g_vk.live_images;
    *out = alloc_handle<VkImage>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mock_destroy_image(VkDevice, VkImage img, const VkAllocationCallbacks *) {
    if (img) --g_vk.live_images;
}
VKAPI_ATTR void VKAPI_CALL mock_get_img_reqs(VkDevice, VkImage, VkMemoryRequirements *req) {
    req->size = 4096u;
    req->alignment = 256u;
    req->memoryTypeBits = 0x3u;
}
VKAPI_ATTR VkResult VKAPI_CALL mock_bind_img_mem(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) {
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL mock_create_view(VkDevice, const VkImageViewCreateInfo *,
                                                const VkAllocationCallbacks *, VkImageView *out) {
    ++g_vk.live_views;
    *out = alloc_handle<VkImageView>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mock_destroy_view(VkDevice, VkImageView v, const VkAllocationCallbacks *) {
    if (v) --g_vk.live_views;
}
VKAPI_ATTR VkResult VKAPI_CALL mock_alloc_mem(VkDevice, const VkMemoryAllocateInfo *ai,
                                              const VkAllocationCallbacks *, VkDeviceMemory *out) {
    ++g_vk.live_mems;
    VkDeviceMemory h = alloc_handle<VkDeviceMemory>();
    g_vk.mems.push_back({h, std::vector<uint8_t>((size_t)ai->allocationSize, 0u), false});
    *out = h;
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL mock_free_mem(VkDevice, VkDeviceMemory m, const VkAllocationCallbacks *) {
    if (!m) return;
    --g_vk.live_mems;
    for (auto it = g_vk.mems.begin(); it != g_vk.mems.end(); ++it) {
        if (it->handle == m) {
            assert(!it->mapped);
            g_vk.mems.erase(it);
            return;
        }
    }
    assert(false && "free of unknown VkDeviceMemory");
}
VKAPI_ATTR VkResult VKAPI_CALL mock_map_mem(VkDevice, VkDeviceMemory m, VkDeviceSize off, VkDeviceSize,
                                            VkMemoryMapFlags, void **out) {
    for (auto &blk : g_vk.mems) {
        if (blk.handle == m) {
            assert(!blk.mapped);
            blk.mapped = true;
            ++g_vk.live_maps;
            *out = blk.data.data() + off;
            return VK_SUCCESS;
        }
    }
    return VK_ERROR_MEMORY_MAP_FAILED;
}
VKAPI_ATTR void VKAPI_CALL mock_unmap_mem(VkDevice, VkDeviceMemory m) {
    for (auto &blk : g_vk.mems) {
        if (blk.handle == m) {
            assert(blk.mapped);
            blk.mapped = false;
            --g_vk.live_maps;
            return;
        }
    }
    assert(false && "unmap of unknown VkDeviceMemory");
}
VKAPI_ATTR void VKAPI_CALL mock_cmd_bind_pipeline(VkCommandBuffer, VkPipelineBindPoint, VkPipeline) {}
VKAPI_ATTR void VKAPI_CALL mock_cmd_bind_sets(VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout,
                                              uint32_t, uint32_t, const VkDescriptorSet *, uint32_t, const uint32_t *) {}
VKAPI_ATTR void VKAPI_CALL mock_cmd_push_constants(VkCommandBuffer, VkPipelineLayout, VkShaderStageFlags,
                                                   uint32_t offset, uint32_t size, const void *values) {
    assert(offset == 0u && size <= sizeof(PushRecord::bytes));
    PushRecord rec{};
    rec.size = size;
    std::memcpy(rec.bytes, values, size);
    g_vk.pushes.push_back(rec);
}
VKAPI_ATTR void VKAPI_CALL mock_cmd_dispatch(VkCommandBuffer, uint32_t x, uint32_t y, uint32_t z) {
    g_vk.dispatches.push_back({x, y, z});
}
VKAPI_ATTR void VKAPI_CALL mock_cmd_fill_buffer(VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize, uint32_t) {
    ++g_vk.fill_calls;
}
VKAPI_ATTR void VKAPI_CALL mock_cmd_barrier(VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags,
                                            VkDependencyFlags, uint32_t, const VkMemoryBarrier *,
                                            uint32_t, const VkBufferMemoryBarrier *,
                                            uint32_t img_cnt, const VkImageMemoryBarrier *) {
    ++g_vk.barrier_calls;
    g_vk.image_transitions += img_cnt;
}
VKAPI_ATTR void VKAPI_CALL mock_cmd_barrier2(VkCommandBuffer, const VkDependencyInfo *dep) {
    ++g_vk.barrier2_calls;
    if (dep) g_vk.image_transitions += dep->imageMemoryBarrierCount;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_gipa(VkInstance, const char *name) {
    if (std::strcmp(name, "vkGetPhysicalDeviceMemoryProperties") == 0)
        return (PFN_vkVoidFunction)mock_get_mem_props;
    return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_gdpa(VkDevice, const char *name) {
#define RET(fn, impl) if (std::strcmp(name, #fn) == 0) return (PFN_vkVoidFunction)(impl)
    RET(vkCreateShaderModule, mock_create_shader);
    RET(vkDestroyShaderModule, mock_destroy_shader);
    RET(vkCreateDescriptorSetLayout, mock_create_dsl);
    RET(vkDestroyDescriptorSetLayout, mock_destroy_dsl);
    RET(vkCreatePipelineLayout, mock_create_pl);
    RET(vkDestroyPipelineLayout, mock_destroy_pl);
    RET(vkCreateComputePipelines, mock_create_pipelines);
    RET(vkDestroyPipeline, mock_destroy_pipeline);
    RET(vkCreateDescriptorPool, mock_create_pool);
    RET(vkDestroyDescriptorPool, mock_destroy_pool);
    RET(vkAllocateDescriptorSets, mock_alloc_sets);
    RET(vkUpdateDescriptorSets, mock_update_sets);
    RET(vkCreateSampler, mock_create_sampler);
    RET(vkDestroySampler, mock_destroy_sampler);
    RET(vkCreateBuffer, mock_create_buffer);
    RET(vkDestroyBuffer, mock_destroy_buffer);
    RET(vkGetBufferMemoryRequirements, mock_get_buf_reqs);
    RET(vkBindBufferMemory, mock_bind_buf_mem);
    RET(vkCreateImage, mock_create_image);
    RET(vkDestroyImage, mock_destroy_image);
    RET(vkGetImageMemoryRequirements, mock_get_img_reqs);
    RET(vkBindImageMemory, mock_bind_img_mem);
    RET(vkCreateImageView, mock_create_view);
    RET(vkDestroyImageView, mock_destroy_view);
    RET(vkAllocateMemory, mock_alloc_mem);
    RET(vkFreeMemory, mock_free_mem);
    RET(vkMapMemory, mock_map_mem);
    RET(vkUnmapMemory, mock_unmap_mem);
    RET(vkCmdBindPipeline, mock_cmd_bind_pipeline);
    RET(vkCmdBindDescriptorSets, mock_cmd_bind_sets);
    RET(vkCmdPushConstants, mock_cmd_push_constants);
    RET(vkCmdDispatch, mock_cmd_dispatch);
    RET(vkCmdFillBuffer, mock_cmd_fill_buffer);
    RET(vkCmdPipelineBarrier, mock_cmd_barrier);
    RET(vkCmdPipelineBarrier2, mock_cmd_barrier2);
#undef RET
    return nullptr;
}

garnet_fx_vk_host_t make_host(const VkCooperativeMatrixPropertiesKHR *rows, uint32_t row_count, bool with_fp8) {
    garnet_fx_vk_host_t h{};
    h.abi_version = GARNET_FX_PROVIDER_ABI_VERSION_2;
    h.struct_size = (uint32_t)sizeof(h);
    h.instance = (VkInstance)(uintptr_t)1;
    h.physical_device = (VkPhysicalDevice)(uintptr_t)2;
    h.device = (VkDevice)(uintptr_t)3;
    h.queue = (VkQueue)(uintptr_t)4;
    h.queue_family = 0u;
    h.get_instance_proc_addr = mock_gipa;
    h.get_device_proc_addr = mock_gdpa;
    h.matrix_count = row_count;
    h.matrix_rows = rows;
    h.vk_api_version = VK_API_VERSION_1_4;
    h.subgroup_size = 32u;
    h.min_subgroup_size = 32u;
    h.max_subgroup_size = 64u;
    h.host_features = GARNET_FX_HOST_FEAT_COOP_MATRIX |
                      GARNET_FX_HOST_FEAT_SHADER_FLOAT16 |
                      GARNET_FX_HOST_FEAT_VULKAN_MEMORY_MODEL |
                      GARNET_FX_HOST_FEAT_VULKAN_MEMORY_MODEL_DEVICE_SCOPE |
                      GARNET_FX_HOST_FEAT_SUBGROUP_SIZE_CONTROL |
                      GARNET_FX_HOST_FEAT_SYNCHRONIZATION2 |
                      GARNET_FX_HOST_FEAT_STORAGE_IMAGE_EXT_FORMATS |
                      GARNET_FX_HOST_FEAT_SCALAR_BLOCK_LAYOUT |
                      GARNET_FX_HOST_FEAT_MAINTENANCE4;
    if (with_fp8) {
        h.host_features |= GARNET_FX_HOST_FEAT_FP8_COOP_MATRIX |
                           GARNET_FX_HOST_FEAT_SHADER_INT8 |
                           GARNET_FX_HOST_FEAT_VARIABLE_POINTERS |
                           GARNET_FX_HOST_FEAT_COMPUTE_DERIVATIVES_LINEAR;
    }
    return h;
}

void write_file_bytes(const char *path, const uint8_t *data, size_t n) {
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    assert(write(fd, data, n) == (ssize_t)n);
    close(fd);
}

void test_weight_container(const char *work_dir) {
    /* 1. Baseline init & FP16/FP8 container round-trip with SHA-256 verification. */
    garnet_mlfg_weights_t base{};
    garnet_mlfg_weights_init_baseline(&base);
    assert(base.source == GARNET_MLFG_WEIGHT_SOURCE_BASELINE);

    uint8_t blob_f16[4096];
    const size_t n_f16 = garnet_mlfg_weights_serialize(&base, GARNET_MLFG_DTYPE_FP16, blob_f16, sizeof(blob_f16));
    assert(n_f16 > GARNET_MLFG_WEIGHTS_HDR_BYTES);
    assert(garnet_mlfg_weights_serialize(&base, GARNET_MLFG_DTYPE_FP16, blob_f16, n_f16 - 1u) == 0u);

    garnet_mlfg_weights_t parsed{};
    assert(garnet_mlfg_weights_parse(blob_f16, n_f16, &parsed));
    assert(parsed.source == GARNET_MLFG_WEIGHT_SOURCE_BASELINE);
    assert(std::memcmp(parsed.fp16_weights, base.fp16_weights, sizeof(base.fp16_weights)) == 0);
    assert(std::memcmp(parsed.biases, base.biases, sizeof(base.biases)) == 0);

    /* FP8 E4M3 trained round-trip. */
    garnet_mlfg_weights_t trained = base;
    trained.flags = GARNET_MLFG_WEIGHT_FLAG_TRAINED;
    uint8_t blob_fp8[4096];
    const size_t n_fp8 = garnet_mlfg_weights_serialize(&trained, GARNET_MLFG_DTYPE_FP8_E4M3, blob_fp8, sizeof(blob_fp8));
    assert(n_fp8 > GARNET_MLFG_WEIGHTS_HDR_BYTES);
    assert(garnet_mlfg_weights_parse(blob_fp8, n_fp8, &parsed));
    assert(parsed.source == GARNET_MLFG_WEIGHT_SOURCE_TRAINED);
    assert(std::memcmp(parsed.fp8_weights, base.fp8_weights, sizeof(base.fp8_weights)) == 0);

    /* 2. Fail-closed container corruption checks. */
    assert(!garnet_mlfg_weights_parse(blob_f16, 16u, &parsed));          /* truncated header */
    assert(!garnet_mlfg_weights_parse(blob_f16, n_f16 - 1u, &parsed));   /* truncated payload */

    std::vector<uint8_t> bad(blob_f16, blob_f16 + n_f16);
    bad[0] ^= 0xffu;                                                     /* bad magic */
    assert(!garnet_mlfg_weights_parse(bad.data(), bad.size(), &parsed));

    bad.assign(blob_f16, blob_f16 + n_f16);
    bad[n_f16 - 1u] ^= 0x01u;                                            /* 1-bit payload flip -> SHA-256 mismatch */
    assert(!garnet_mlfg_weights_parse(bad.data(), bad.size(), &parsed));

    bad.assign(blob_f16, blob_f16 + n_f16);
    bad[20] = 0x80u;                                                     /* unknown flag bit, re-sealed hash */
    garnet_mlfg_sha256_2(bad.data(), 32u, bad.data() + 64u, bad.size() - 64u, bad.data() + 32u);
    assert(!garnet_mlfg_weights_parse(bad.data(), bad.size(), &parsed));

    /* OOB layer weight offset with valid re-sealed SHA-256. */
    bad.assign(blob_f16, blob_f16 + n_f16);
    bad[64 + 16] = 0xfcu; bad[64 + 17] = 0xffu; bad[64 + 18] = 0x00u; bad[64 + 19] = 0x00u;
    garnet_mlfg_sha256_2(bad.data(), 32u, bad.data() + 64u, bad.size() - 64u, bad.data() + 32u);
    assert(!garnet_mlfg_weights_parse(bad.data(), bad.size(), &parsed));

    /* Unaligned layer offset with valid re-sealed SHA-256. */
    bad.assign(blob_f16, blob_f16 + n_f16);
    bad[64 + 16] |= 1u;
    garnet_mlfg_sha256_2(bad.data(), 32u, bad.data() + 64u, bad.size() - 64u, bad.data() + 32u);
    assert(!garnet_mlfg_weights_parse(bad.data(), bad.size(), &parsed));

    /* NaN weight in FP8 E4M3 container (0x7F) with valid re-sealed SHA-256. */
    bad.assign(blob_fp8, blob_fp8 + n_fp8);
    const uint32_t w0_off = (uint32_t)bad[64 + 16] | ((uint32_t)bad[64 + 17] << 8);
    bad[w0_off] = 0x7fu;
    garnet_mlfg_sha256_2(bad.data(), 32u, bad.data() + 64u, bad.size() - 64u, bad.data() + 32u);
    assert(!garnet_mlfg_weights_parse(bad.data(), bad.size(), &parsed));

    /* 3. File loader path safety (relative path & symlink rejected; regular absolute accepted). */
    char good_path[4096], sym_path[4096], base_path[4096];
    std::snprintf(good_path, sizeof(good_path), "%s/mlfg-trained.gmlf", work_dir);
    std::snprintf(sym_path, sizeof(sym_path), "%s/mlfg-link.gmlf", work_dir);
    std::snprintf(base_path, sizeof(base_path), "%s/mlfg-base.gmlf", work_dir);
    write_file_bytes(good_path, blob_fp8, n_fp8);
    write_file_bytes(base_path, blob_f16, n_f16);
    unlink(sym_path);
    assert(symlink(good_path, sym_path) == 0);

    assert(!garnet_mlfg_weights_load_file("mlfg-trained.gmlf", &parsed)); /* relative path rejected */
    assert(!garnet_mlfg_weights_load_file(sym_path, &parsed));            /* symlink rejected (O_NOFOLLOW) */
    assert(!garnet_mlfg_weights_load_file(work_dir, &parsed));            /* directory rejected */
    assert(garnet_mlfg_weights_load_file(good_path, &parsed));
    assert(parsed.source == GARNET_MLFG_WEIGHT_SOURCE_TRAINED);
    assert(garnet_mlfg_path_has_trained_weights(good_path));
    assert(!garnet_mlfg_path_has_trained_weights(base_path));
    assert(!garnet_mlfg_path_has_trained_weights(sym_path));

    unlink(sym_path);
    unlink(good_path);
    unlink(base_path);
}

void test_reference_mlp_and_confidence() {
    garnet_mlfg_weights_t base{};
    garnet_mlfg_weights_init_baseline(&base);

    /* Validate 2x, 3x, 4x MFG phase schedules and invalid multipliers. */
    float phases[3]{};
    assert(garnet_mlfg_phase_schedule(0u, phases) == 0u);
    assert(garnet_mlfg_phase_schedule(1u, phases) == 0u);
    assert(garnet_mlfg_phase_schedule(5u, phases) == 0u);

    assert(garnet_mlfg_phase_schedule(2u, phases) == 1u);
    assert(std::fabs(phases[0] - 0.5f) < 1e-6f);

    assert(garnet_mlfg_phase_schedule(3u, phases) == 2u);
    assert(std::fabs(phases[0] - (1.0f / 3.0f)) < 1e-6f);
    assert(std::fabs(phases[1] - (2.0f / 3.0f)) < 1e-6f);

    assert(garnet_mlfg_phase_schedule(4u, phases) == 3u);
    assert(std::fabs(phases[0] - 0.25f) < 1e-6f);
    assert(std::fabs(phases[1] - 0.50f) < 1e-6f);
    assert(std::fabs(phases[2] - 0.75f) < 1e-6f);

    /* Run both FP16 and FP8 reference passes across positive/negative flow & 4x phases. */
    const float test_flows[2][2] = {{0.125f, -0.0625f}, {-0.09375f, 0.03125f}};
    for (int fidx = 0; fidx < 2; ++fidx) {
        for (uint32_t pi = 0; pi < 3u; ++pi) {
            float in_feat[16] = {
                0.4f, 0.5f, 0.6f,
                0.45f, 0.52f, 0.58f,
                0.05f, 0.02f, -0.02f,
                0.1f, -0.05f,
                test_flows[fidx][0], test_flows[fidx][1],
                0.125f, phases[pi], 0.0625f
            };
            for (int mode = 0; mode < 2; ++mode) {
                float pred[16]{};
                assert(garnet_mlfg_reference_mlp(&base, mode == 1, in_feat, pred));
                for (int c = 0; c < 16; ++c) assert(std::isfinite(pred[c]));
                /* Exact signed flow preservation via ReLU(f) - ReLU(-f). */
                assert(std::fabs(pred[0] - test_flows[fidx][0]) < 0.01f);
                assert(std::fabs(pred[1] - test_flows[fidx][1]) < 0.01f);
                assert(std::fabs(pred[2] - test_flows[fidx][0]) < 0.01f);
                assert(std::fabs(pred[3] - test_flows[fidx][1]) < 0.01f);
                /* Phase-ordered mask logit: positive for t < 0.5, ~0 for t == 0.5, negative for t > 0.5. */
                const float expected_logit = 2.0f * (1.0f - 2.0f * phases[pi]);
                assert(std::fabs(pred[4] - expected_logit) < 0.1f);
                /* Zero hallucinated RGB residual on baseline analytical weights. */
                assert(pred[5] == 0.0f && pred[6] == 0.0f && pred[7] == 0.0f);
                /* Positive confidence logit in smooth scene. */
                assert(pred[8] > 1.0f);
            }
        }
    }

    /* Scene-cut confidence detector checks. */
    garnet_afmf_ml_confidence_t conf{};
    const garnet_mlfg_gpu_stats_t smooth = {50u * 100u, 128u * 100u, 2u, 100u};
    garnet_mlfg_eval_confidence(&smooth, false, &conf);
    assert(conf.scene_cut == 0u && conf.confidence > 0.8f && std::fabs(conf.mean_motion_px - 2.0f) < 0.01f);

    const garnet_mlfg_gpu_stats_t cut = {400u * 100u, 256u * 100u, 50u, 100u};
    garnet_mlfg_eval_confidence(&cut, false, &conf);
    assert(conf.scene_cut == 1u && conf.confidence == 0.0f && conf.scene_cut_score >= 1.0f);

    garnet_mlfg_eval_confidence(&smooth, true, &conf);
    assert(conf.scene_cut == 1u && conf.confidence == 0.0f);
}

void test_mock_vulkan_metalfx_lifecycle() {
    assert(unsetenv("GARNET_MLFG_WEIGHTS_PATH") == 0);
    const VkCooperativeMatrixPropertiesKHR rows[2] = {
        {VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR, nullptr, 16, 16, 16,
         VK_COMPONENT_TYPE_FLOAT16_KHR, VK_COMPONENT_TYPE_FLOAT16_KHR,
         VK_COMPONENT_TYPE_FLOAT32_KHR, VK_COMPONENT_TYPE_FLOAT32_KHR, VK_FALSE, VK_SCOPE_SUBGROUP_KHR},
        {VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR, nullptr, 16, 16, 16,
         VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT, VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT,
         VK_COMPONENT_TYPE_FLOAT32_KHR, VK_COMPONENT_TYPE_FLOAT32_KHR, VK_FALSE, VK_SCOPE_SUBGROUP_KHR},
    };

    /* 1. FP16-only host (no VK_EXT_shader_float8) selects FP16 WMMA shader. */
    g_vk.reset_all();
    const garnet_fx_vk_host_t host_f16 = make_host(rows, 1u, false);
    garnet_fx_provider_t prov{};
    prov.abi_version = GARNET_FX_PROVIDER_ABI_VERSION_2;
    prov.struct_size = (uint32_t)sizeof(prov);
    assert(garnet_mlfg_provider_init(&host_f16, &prov) == VK_SUCCESS);
    assert((prov.provider_capabilities & GARNET_FX_PROV_CAP_FP8_WMMA) == 0u);
    assert((prov.provider_capabilities & GARNET_FX_PROV_CAP_MULTI_FRAME_GEN) != 0u);
    assert((prov.provider_capabilities & GARNET_FX_PROV_CAP_COLOR_ONLY_FG) != 0u);

    garnet_fx_effect_desc_t desc{};
    desc.input_extent = {640, 360};
    desc.output_extent = {640, 360};
    desc.color_format = VK_FORMAT_B8G8R8A8_UNORM;
    desc.output_format = VK_FORMAT_B8G8R8A8_UNORM;
    desc.motion_format = VK_FORMAT_R16G16_SFLOAT;
    desc.depth_format = VK_FORMAT_D32_SFLOAT;
    desc.struct_size = (uint32_t)sizeof(desc);

    void *fx = prov.create_frame_interpolator(&host_f16, &desc);
    assert(fx && g_vk.saw_f16_shader && !g_vk.saw_fp8_shader && g_vk.saw_wave32_req);
    prov.destroy(fx);
    assert(g_vk.all_clean());

    /* 2. RDNA 4 FP8 host selects FP8 WMMA shader and supports BGRA8/BGR10A2/RGBA16F. */
    g_vk.reset_all();
    const garnet_fx_vk_host_t host_fp8 = make_host(rows, 2u, true);
    prov = garnet_fx_provider_t{};
    prov.abi_version = GARNET_FX_PROVIDER_ABI_VERSION_2;
    prov.struct_size = (uint32_t)sizeof(prov);
    assert(garnet_mlfg_provider_init(&host_fp8, &prov) == VK_SUCCESS);
    assert((prov.provider_capabilities & GARNET_FX_PROV_CAP_FP8_WMMA) != 0u);

    const VkFormat formats[3] = {
        VK_FORMAT_B8G8R8A8_UNORM,
        VK_FORMAT_A2R10G10B10_UNORM_PACK32,
        VK_FORMAT_R16G16B16A16_SFLOAT,
    };
    for (VkFormat fmt : formats) {
        g_vk.reset_all();
        desc.color_format = fmt;
        desc.output_format = fmt;
        fx = prov.create_frame_interpolator(&host_fp8, &desc);
        assert(fx && g_vk.saw_fp8_shader && !g_vk.saw_f16_shader);

        /* Configure validation: bits in u64, pointer form, and out-of-range rejection. */
        const float t_ok = 0.25f;
        uint32_t t_bits = 0;
        std::memcpy(&t_bits, &t_ok, 4);
        assert(prov.configure(fx, GARNET_FX_CFG_KEY_INTERP_T_F32, t_bits, nullptr) == VK_SUCCESS);
        const float t_ptr = 0.75f;
        assert(prov.configure(fx, GARNET_FX_CFG_KEY_INTERP_T_F32, 0u, &t_ptr) == VK_SUCCESS);
        const float t_zero = 0.0f, t_one = 1.0f, t_nan = std::nanf("");
        assert(prov.configure(fx, GARNET_FX_CFG_KEY_INTERP_T_F32, 0u, &t_zero) != VK_SUCCESS);
        assert(prov.configure(fx, GARNET_FX_CFG_KEY_INTERP_T_F32, 0u, &t_one) != VK_SUCCESS);
        assert(prov.configure(fx, GARNET_FX_CFG_KEY_INTERP_T_F32, 0u, &t_nan) != VK_SUCCESS);
        assert(prov.configure(fx, GARNET_FX_CFG_KEY_INTERP_T_F32, (1ull << 32) | t_bits, nullptr) != VK_SUCCESS);
        assert(prov.configure(fx, GARNET_FX_CFG_KEY_MULTIPLIER_U32, 4u, nullptr) == VK_SUCCESS);
        assert(prov.configure(fx, GARNET_FX_CFG_KEY_MULTIPLIER_U32, 5u, nullptr) != VK_SUCCESS);
        assert(prov.configure(fx, 999u, 0u, nullptr) == VK_ERROR_FEATURE_NOT_PRESENT);

        /* Encode engine-assisted frame with layout preservation check. */
        garnet_fx_frame_t frame{};
        frame.color = {(VkImage)(uintptr_t)11, (VkImageView)(uintptr_t)21, fmt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, {640, 360}};
        frame.previous_color = {(VkImage)(uintptr_t)12, (VkImageView)(uintptr_t)22, fmt, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, {640, 360}};
        frame.motion = {(VkImage)(uintptr_t)13, (VkImageView)(uintptr_t)23, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, {640, 360}};
        frame.depth = {(VkImage)(uintptr_t)14, (VkImageView)(uintptr_t)24, VK_FORMAT_D32_SFLOAT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, {640, 360}};
        frame.output = {(VkImage)(uintptr_t)15, (VkImageView)(uintptr_t)25, fmt, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, {640, 360}};
        frame.delta_time_seconds = 1.0f / 60.0f;
        frame.struct_size = (uint32_t)sizeof(frame);
        frame.interpolation_rect = {{0, 0}, {640, 360}};
        /* Motion in render pixels, 2x upscaling: prev = cur + mv * scale, and the shader takes cur - prev. */
        frame.input_content_extent = {320, 180};
        frame.motion_scale_x = 320.0f;
        frame.motion_scale_y = -90.0f;

        garnet_fx_submission_t sub{};
        assert(prov.encode_frame_interpolator(fx, (VkCommandBuffer)(uintptr_t)99, &frame, &sub) == VK_SUCCESS);
        assert(g_vk.fill_calls == 1u);
        assert(g_vk.dispatches.size() == 4u); /* extract + WMMA L0 + WMMA L1 + fuse */
        assert(g_vk.pushes.size() == 4u);
        float mv_scale[2];
        std::memcpy(mv_scale, g_vk.pushes[0].bytes + 16, sizeof(mv_scale)); /* after four uint fields */
        assert(mv_scale[0] == -1.0f && mv_scale[1] == 0.5f);
        assert(g_vk.barrier2_calls >= 4u);
        assert(g_vk.image_transitions >= 5u); /* dummy init + prev_color & output round-trip transitions */
        prov.destroy(fx);
        assert(g_vk.all_clean());
    }

    /* 3. Unsupported format & partial pipeline creation failure leave zero leaks. */
    g_vk.reset_all();
    desc.color_format = VK_FORMAT_R32_UINT;
    assert(prov.create_frame_interpolator(&host_fp8, &desc) == nullptr);
    assert(g_vk.all_clean());

    desc.color_format = VK_FORMAT_B8G8R8A8_UNORM;
    desc.output_format = VK_FORMAT_B8G8R8A8_UNORM;
    g_vk.fail_pipeline_at = 1;
    assert(prov.create_frame_interpolator(&host_fp8, &desc) == nullptr);
    assert(g_vk.all_clean());
}

void test_afmf_external_provider_and_fallback(const char *build_dir) {
    const VkCooperativeMatrixPropertiesKHR rows[2] = {
        {VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR, nullptr, 16, 16, 16,
         VK_COMPONENT_TYPE_FLOAT16_KHR, VK_COMPONENT_TYPE_FLOAT16_KHR,
         VK_COMPONENT_TYPE_FLOAT32_KHR, VK_COMPONENT_TYPE_FLOAT32_KHR, VK_FALSE, VK_SCOPE_SUBGROUP_KHR},
        {VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR, nullptr, 16, 16, 16,
         VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT, VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT,
         VK_COMPONENT_TYPE_FLOAT32_KHR, VK_COMPONENT_TYPE_FLOAT32_KHR, VK_FALSE, VK_SCOPE_SUBGROUP_KHR},
    };
    const garnet_fx_vk_host_t host = make_host(rows, 2u, true);
    const garnet_afmf_ml_backend_t *backend = garnet_mlfg_afmf_backend();
    assert(backend && backend->create && backend->destroy && backend->dispatch);

    char ext_path[4096], non_afmf_path[4096];
    std::snprintf(ext_path, sizeof(ext_path), "%s/afmf-ext-mock.provider", build_dir);
    std::snprintf(non_afmf_path, sizeof(non_afmf_path), "%s/valid.provider", build_dir);

    const garnet_fx_image_t prev_img = {(VkImage)(uintptr_t)31, (VkImageView)(uintptr_t)41, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, {320, 180}};
    const garnet_fx_image_t curr_img = {(VkImage)(uintptr_t)32, (VkImageView)(uintptr_t)42, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, {320, 180}};
    const garnet_fx_image_t out_img  = {(VkImage)(uintptr_t)33, (VkImageView)(uintptr_t)43, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_LAYOUT_GENERAL, {320, 180}};

    /* 1. External ABI v2 provider discovered via GARNET_AFMF_PROVIDER_PATH and invoked across 4x MFG phases. */
    g_vk.reset_all();
    assert(setenv("GARNET_AFMF_PROVIDER_PATH", ext_path, 1) == 0);
    assert(unsetenv("GARNET_FSR4_PROVIDER_PATH") == 0);
    assert(unsetenv("GARNET_MOCK_EXT_FAIL_ENCODE") == 0);
    assert(unsetenv("GARNET_MOCK_EXT_FAIL_CREATE") == 0);

    void *ctx = backend->create(&host, 320, 180, VK_FORMAT_B8G8R8A8_UNORM, 4u);
    assert(ctx && garnet_mlfg_afmf_using_external(ctx));

    float phases[3]{};
    assert(garnet_mlfg_phase_schedule(4u, phases) == 3u);
    for (uint32_t i = 0; i < 3u; ++i) {
        g_vk.reset_recording();
        garnet_afmf_ml_confidence_t conf{};
        assert(backend->dispatch(ctx, (VkCommandBuffer)(uintptr_t)55,
                                 &prev_img, &curr_img, &out_img, 320, 180, phases[i], 1.0f / 120.0f, &conf) == VK_SUCCESS);
        assert(g_vk.dispatches.size() == 1u);
        assert(g_vk.dispatches[0].x == 777u && g_vk.dispatches[0].y == 4u);
        assert(g_vk.dispatches[0].z == (uint32_t)(phases[i] * 1000.0f + 0.5f));
        assert(conf.scene_cut == 0u && conf.confidence == 1.0f);
    }

    /* 2. External encode error fails closed into built-in WMMA ML-FG with zero leaks! */
    assert(setenv("GARNET_MOCK_EXT_FAIL_ENCODE", "1", 1) == 0);
    g_vk.reset_recording();
    garnet_afmf_ml_confidence_t conf{};
    assert(backend->dispatch(ctx, (VkCommandBuffer)(uintptr_t)55,
                             &prev_img, &curr_img, &out_img, 320, 180, 0.5f, 1.0f / 60.0f, &conf) == VK_SUCCESS);
    assert(g_vk.dispatches.size() == 4u); /* fell back to built-in 4-pass WMMA ML-FG */
    assert(unsetenv("GARNET_MOCK_EXT_FAIL_ENCODE") == 0);

    backend->destroy(ctx);
    assert(g_vk.all_clean());

    /* 3. Secondary discovery via GARNET_FSR4_PROVIDER_PATH when GARNET_AFMF_PROVIDER_PATH is unset. */
    g_vk.reset_all();
    assert(unsetenv("GARNET_AFMF_PROVIDER_PATH") == 0);
    assert(setenv("GARNET_FSR4_PROVIDER_PATH", ext_path, 1) == 0);
    ctx = backend->create(&host, 320, 180, VK_FORMAT_A2R10G10B10_UNORM_PACK32, 3u);
    assert(ctx && garnet_mlfg_afmf_using_external(ctx));
    backend->destroy(ctx);
    assert(g_vk.all_clean());

    /* 4. External provider lacking GARNET_FX_PROV_CAP_COLOR_ONLY_FG is ignored -> built-in WMMA active.
     *    Verify measured non-60 Hz delta_time_seconds (120 Hz, 48 Hz) and safe clamping propagate to inv_delta_s. */
    g_vk.reset_all();
    assert(setenv("GARNET_AFMF_PROVIDER_PATH", non_afmf_path, 1) == 0);
    assert(unsetenv("GARNET_FSR4_PROVIDER_PATH") == 0);
    ctx = backend->create(&host, 320, 180, VK_FORMAT_R16G16B16A16_SFLOAT, 2u);
    assert(ctx && !garnet_mlfg_afmf_using_external(ctx) && garnet_mlfg_afmf_using_fp8(ctx));
    assert(backend->dispatch(ctx, (VkCommandBuffer)(uintptr_t)55,
                             &prev_img, &curr_img, &out_img, 320, 180, 0.0f, 1.0f / 60.0f, &conf) != VK_SUCCESS);

    auto read_inv_delta_s = [&]() -> float {
        assert(!g_vk.pushes.empty() && g_vk.pushes[0].size >= 32u);
        float inv_dt = 0.0f;
        std::memcpy(&inv_dt, g_vk.pushes[0].bytes + 28u, sizeof(inv_dt));
        return inv_dt;
    };

    g_vk.reset_recording();
    assert(backend->dispatch(ctx, (VkCommandBuffer)(uintptr_t)55,
                             &prev_img, &curr_img, &out_img, 320, 180, 0.5f, 1.0f / 120.0f, &conf) == VK_SUCCESS);
    assert(g_vk.dispatches.size() == 4u);
    assert(std::fabs(read_inv_delta_s() - 120.0f) < 1e-2f);

    g_vk.reset_recording();
    assert(backend->dispatch(ctx, (VkCommandBuffer)(uintptr_t)55,
                             &prev_img, &curr_img, &out_img, 320, 180, 0.5f, 1.0f / 48.0f, &conf) == VK_SUCCESS);
    assert(std::fabs(read_inv_delta_s() - 48.0f) < 1e-2f);

    /* Degenerate <= 0 / NaN falls back to 60 Hz; huge stall clamps to 0.25 s (4 Hz); tiny dt clamps to 1 ms (1000 Hz). */
    g_vk.reset_recording();
    assert(backend->dispatch(ctx, (VkCommandBuffer)(uintptr_t)55,
                             &prev_img, &curr_img, &out_img, 320, 180, 0.5f, 0.0f, &conf) == VK_SUCCESS);
    assert(std::fabs(read_inv_delta_s() - 60.0f) < 1e-2f);

    g_vk.reset_recording();
    assert(backend->dispatch(ctx, (VkCommandBuffer)(uintptr_t)55,
                             &prev_img, &curr_img, &out_img, 320, 180, 0.5f, -0.02f, &conf) == VK_SUCCESS);
    assert(std::fabs(read_inv_delta_s() - 60.0f) < 1e-2f);

    g_vk.reset_recording();
    assert(backend->dispatch(ctx, (VkCommandBuffer)(uintptr_t)55,
                             &prev_img, &curr_img, &out_img, 320, 180, 0.5f, std::nanf(""), &conf) == VK_SUCCESS);
    assert(std::fabs(read_inv_delta_s() - 60.0f) < 1e-2f);

    g_vk.reset_recording();
    assert(backend->dispatch(ctx, (VkCommandBuffer)(uintptr_t)55,
                             &prev_img, &curr_img, &out_img, 320, 180, 0.5f, 5.0f, &conf) == VK_SUCCESS);
    assert(std::fabs(read_inv_delta_s() - 4.0f) < 1e-2f);

    g_vk.reset_recording();
    assert(backend->dispatch(ctx, (VkCommandBuffer)(uintptr_t)55,
                             &prev_img, &curr_img, &out_img, 320, 180, 0.5f, 1e-6f, &conf) == VK_SUCCESS);
    assert(std::fabs(read_inv_delta_s() - 1000.0f) < 1e-1f);

    backend->destroy(ctx);
    assert(g_vk.all_clean());

    /* 5. No WMMA + failing/absent external provider -> fail-closed NULL create / error dispatch. */
    g_vk.reset_all();
    garnet_fx_vk_host_t no_wmma = host;
    no_wmma.host_features &= ~GARNET_FX_HOST_FEAT_COOP_MATRIX;
    assert(unsetenv("GARNET_AFMF_PROVIDER_PATH") == 0);
    assert(backend->create(&no_wmma, 320, 180, VK_FORMAT_B8G8R8A8_UNORM, 2u) == nullptr);
    assert(g_vk.all_clean());

    assert(setenv("GARNET_AFMF_PROVIDER_PATH", ext_path, 1) == 0);
    assert(setenv("GARNET_MOCK_EXT_FAIL_ENCODE", "1", 1) == 0);
    ctx = backend->create(&no_wmma, 320, 180, VK_FORMAT_B8G8R8A8_UNORM, 2u);
    assert(ctx && garnet_mlfg_afmf_using_external(ctx));
    assert(backend->dispatch(ctx, (VkCommandBuffer)(uintptr_t)55,
                             &prev_img, &curr_img, &out_img, 320, 180, 0.5f, 1.0f / 60.0f, &conf) == VK_ERROR_DEVICE_LOST);
    backend->destroy(ctx);
    assert(unsetenv("GARNET_MOCK_EXT_FAIL_ENCODE") == 0);
    assert(unsetenv("GARNET_AFMF_PROVIDER_PATH") == 0);
    assert(g_vk.all_clean());
}

void verify_embedded_spv(const char *spv_dir) {
    struct Entry {
        const char *name;
        const uint32_t *words;
        size_t bytes;
    };
    const Entry entries[4] = {
        {"mlfg_extract", garnet_mlfg_extract_spv, sizeof(garnet_mlfg_extract_spv)},
        {"mlfg_wmma_block_f16", garnet_mlfg_wmma_block_f16_spv, sizeof(garnet_mlfg_wmma_block_f16_spv)},
        {"mlfg_wmma_block_fp8", garnet_mlfg_wmma_block_fp8_spv, sizeof(garnet_mlfg_wmma_block_fp8_spv)},
        {"mlfg_fuse", garnet_mlfg_fuse_spv, sizeof(garnet_mlfg_fuse_spv)},
    };
    for (const auto &e : entries) {
        char path[4096];
        std::snprintf(path, sizeof(path), "%s/%s.spv", spv_dir, e.name);
        FILE *f = std::fopen(path, "rb");
        assert(f != nullptr);
        std::fseek(f, 0, SEEK_END);
        const long sz = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        assert(sz > 0 && (size_t)sz == e.bytes);
        std::vector<uint8_t> disk((size_t)sz);
        assert(std::fread(disk.data(), 1, (size_t)sz, f) == (size_t)sz);
        std::fclose(f);
        assert(std::memcmp(disk.data(), e.words, e.bytes) == 0);
    }
}

} // namespace

int main(int argc, char **argv) {
    assert(argc >= 2 && argc <= 3);
    test_weight_container(argv[1]);
    test_reference_mlp_and_confidence();
    test_mock_vulkan_metalfx_lifecycle();
    test_afmf_external_provider_and_fallback(argv[1]);
    if (argc == 3) verify_embedded_spv(argv[2]);
    std::puts("garnet_mlfg ABI v2, weights, WMMA reference, mock Vulkan, and external AFMF delegation passed");
    return 0;
}
