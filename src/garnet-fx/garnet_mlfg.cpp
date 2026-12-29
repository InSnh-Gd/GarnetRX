#define _POSIX_C_SOURCE 200809L
#define VK_NO_PROTOTYPES

#include "garnet_mlfg.h"
#include "garnet_fx_loader.h"
#include "garnet_mlfg_spv.h"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <new>

namespace {

constexpr uint32_t kMinExtent = 16u;
constexpr uint32_t kMaxExtent = 16384u;
constexpr uint32_t kRingSlots = 4u;

constexpr uint32_t kExtractFlagHasEngineMv  = 1u << 0;
constexpr uint32_t kExtractFlagHasDepth     = 1u << 1;
constexpr uint32_t kExtractFlagRevDepth     = 1u << 2;

constexpr uint32_t kLayerFlagRelu           = 1u << 0;

constexpr uint32_t kFuseFlagReset           = 1u << 0;
constexpr uint32_t kFuseFlagHasUi           = 1u << 1;
constexpr uint32_t kFuseFlagIsHdr           = 1u << 2;
constexpr uint32_t kFuseFlagUseResidual     = 1u << 3;

struct ExtractPushConstants {
    uint32_t feat_w;
    uint32_t feat_h;
    uint32_t padded_pixels;
    uint32_t flags;
    float mv_scale_x;
    float mv_scale_y;
    float phase_t;
    float inv_delta_s;
};

struct WmmaPushConstants {
    uint32_t num_tiles;
    uint32_t weight_offset;
    uint32_t bias_offset;
    uint32_t layer_flags;
    float inv_act_scale;
    float dequant_scale;
    uint32_t pad0;
    uint32_t pad1;
};

struct FusePushConstants {
    uint32_t out_w;
    uint32_t out_h;
    uint32_t feat_w;
    uint32_t feat_h;
    uint32_t rect_x;
    uint32_t rect_y;
    uint32_t rect_w;
    uint32_t rect_h;
    float phase_t;
    uint32_t flags;
};

static_assert(sizeof(ExtractPushConstants) == 32u, "ExtractPushConstants layout mismatch");
static_assert(sizeof(WmmaPushConstants) == 32u, "WmmaPushConstants layout mismatch");
static_assert(sizeof(FusePushConstants) == 40u, "FusePushConstants layout mismatch");

/* Clamp measured frame delta to [1 ms, 250 ms] (4..1000 FPS); fall back to 1/60 s on non-finite or <= 0. */
static float sanitize_delta_time_seconds(float dt_s) {
    if (!std::isfinite(dt_s) || dt_s <= 0.0f) return 1.0f / 60.0f;
    if (dt_s < 1e-3f) return 1e-3f;
    if (dt_s > 0.25f) return 0.25f;
    return dt_s;
}

struct VkDispatch {
    PFN_vkGetPhysicalDeviceMemoryProperties get_mem_props = nullptr;
    PFN_vkCreateShaderModule create_shader = nullptr;
    PFN_vkDestroyShaderModule destroy_shader = nullptr;
    PFN_vkCreateDescriptorSetLayout create_dsl = nullptr;
    PFN_vkDestroyDescriptorSetLayout destroy_dsl = nullptr;
    PFN_vkCreatePipelineLayout create_pl = nullptr;
    PFN_vkDestroyPipelineLayout destroy_pl = nullptr;
    PFN_vkCreateComputePipelines create_pipelines = nullptr;
    PFN_vkDestroyPipeline destroy_pipeline = nullptr;
    PFN_vkCreateDescriptorPool create_pool = nullptr;
    PFN_vkDestroyDescriptorPool destroy_pool = nullptr;
    PFN_vkAllocateDescriptorSets alloc_sets = nullptr;
    PFN_vkUpdateDescriptorSets update_sets = nullptr;
    PFN_vkCreateSampler create_sampler = nullptr;
    PFN_vkDestroySampler destroy_sampler = nullptr;
    PFN_vkCreateBuffer create_buffer = nullptr;
    PFN_vkDestroyBuffer destroy_buffer = nullptr;
    PFN_vkGetBufferMemoryRequirements get_buf_reqs = nullptr;
    PFN_vkBindBufferMemory bind_buf_mem = nullptr;
    PFN_vkCreateImage create_image = nullptr;
    PFN_vkDestroyImage destroy_image = nullptr;
    PFN_vkGetImageMemoryRequirements get_img_reqs = nullptr;
    PFN_vkBindImageMemory bind_img_mem = nullptr;
    PFN_vkCreateImageView create_view = nullptr;
    PFN_vkDestroyImageView destroy_view = nullptr;
    PFN_vkAllocateMemory alloc_mem = nullptr;
    PFN_vkFreeMemory free_mem = nullptr;
    PFN_vkMapMemory map_mem = nullptr;
    PFN_vkUnmapMemory unmap_mem = nullptr;
    PFN_vkCmdBindPipeline cmd_bind_pipeline = nullptr;
    PFN_vkCmdBindDescriptorSets cmd_bind_sets = nullptr;
    PFN_vkCmdPushConstants cmd_push_constants = nullptr;
    PFN_vkCmdDispatch cmd_dispatch = nullptr;
    PFN_vkCmdFillBuffer cmd_fill_buffer = nullptr;
    PFN_vkCmdPipelineBarrier cmd_barrier = nullptr;
    PFN_vkCmdPipelineBarrier2 cmd_barrier2 = nullptr;

    bool load(const garnet_fx_vk_host_t &host) {
        auto ip = [&](const char *name) { return host.get_instance_proc_addr(host.instance, name); };
        auto dp = [&](const char *name) { return host.get_device_proc_addr(host.device, name); };
        get_mem_props     = (PFN_vkGetPhysicalDeviceMemoryProperties)ip("vkGetPhysicalDeviceMemoryProperties");
        create_shader     = (PFN_vkCreateShaderModule)dp("vkCreateShaderModule");
        destroy_shader    = (PFN_vkDestroyShaderModule)dp("vkDestroyShaderModule");
        create_dsl        = (PFN_vkCreateDescriptorSetLayout)dp("vkCreateDescriptorSetLayout");
        destroy_dsl       = (PFN_vkDestroyDescriptorSetLayout)dp("vkDestroyDescriptorSetLayout");
        create_pl         = (PFN_vkCreatePipelineLayout)dp("vkCreatePipelineLayout");
        destroy_pl        = (PFN_vkDestroyPipelineLayout)dp("vkDestroyPipelineLayout");
        create_pipelines  = (PFN_vkCreateComputePipelines)dp("vkCreateComputePipelines");
        destroy_pipeline  = (PFN_vkDestroyPipeline)dp("vkDestroyPipeline");
        create_pool       = (PFN_vkCreateDescriptorPool)dp("vkCreateDescriptorPool");
        destroy_pool      = (PFN_vkDestroyDescriptorPool)dp("vkDestroyDescriptorPool");
        alloc_sets        = (PFN_vkAllocateDescriptorSets)dp("vkAllocateDescriptorSets");
        update_sets       = (PFN_vkUpdateDescriptorSets)dp("vkUpdateDescriptorSets");
        create_sampler    = (PFN_vkCreateSampler)dp("vkCreateSampler");
        destroy_sampler   = (PFN_vkDestroySampler)dp("vkDestroySampler");
        create_buffer     = (PFN_vkCreateBuffer)dp("vkCreateBuffer");
        destroy_buffer    = (PFN_vkDestroyBuffer)dp("vkDestroyBuffer");
        get_buf_reqs      = (PFN_vkGetBufferMemoryRequirements)dp("vkGetBufferMemoryRequirements");
        bind_buf_mem      = (PFN_vkBindBufferMemory)dp("vkBindBufferMemory");
        create_image      = (PFN_vkCreateImage)dp("vkCreateImage");
        destroy_image     = (PFN_vkDestroyImage)dp("vkDestroyImage");
        get_img_reqs      = (PFN_vkGetImageMemoryRequirements)dp("vkGetImageMemoryRequirements");
        bind_img_mem      = (PFN_vkBindImageMemory)dp("vkBindImageMemory");
        create_view       = (PFN_vkCreateImageView)dp("vkCreateImageView");
        destroy_view      = (PFN_vkDestroyImageView)dp("vkDestroyImageView");
        alloc_mem         = (PFN_vkAllocateMemory)dp("vkAllocateMemory");
        free_mem          = (PFN_vkFreeMemory)dp("vkFreeMemory");
        map_mem           = (PFN_vkMapMemory)dp("vkMapMemory");
        unmap_mem         = (PFN_vkUnmapMemory)dp("vkUnmapMemory");
        cmd_bind_pipeline = (PFN_vkCmdBindPipeline)dp("vkCmdBindPipeline");
        cmd_bind_sets     = (PFN_vkCmdBindDescriptorSets)dp("vkCmdBindDescriptorSets");
        cmd_push_constants = (PFN_vkCmdPushConstants)dp("vkCmdPushConstants");
        cmd_dispatch      = (PFN_vkCmdDispatch)dp("vkCmdDispatch");
        cmd_fill_buffer   = (PFN_vkCmdFillBuffer)dp("vkCmdFillBuffer");
        cmd_barrier       = (PFN_vkCmdPipelineBarrier)dp("vkCmdPipelineBarrier");
        if (host.host_features & GARNET_FX_HOST_FEAT_SYNCHRONIZATION2)
            cmd_barrier2  = (PFN_vkCmdPipelineBarrier2)dp("vkCmdPipelineBarrier2");

        return get_mem_props && create_shader && destroy_shader && create_dsl && destroy_dsl &&
               create_pl && destroy_pl && create_pipelines && destroy_pipeline && create_pool &&
               destroy_pool && alloc_sets && update_sets && create_sampler && destroy_sampler &&
               create_buffer && destroy_buffer && get_buf_reqs && bind_buf_mem && create_image &&
               destroy_image && get_img_reqs && bind_img_mem && create_view && destroy_view &&
               alloc_mem && free_mem && map_mem && unmap_mem && cmd_bind_pipeline &&
               cmd_bind_sets && cmd_push_constants && cmd_dispatch && cmd_fill_buffer &&
               (cmd_barrier || cmd_barrier2);
    }
};

struct BufferRes {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    void *mapped = nullptr;
};

uint32_t find_memory_type(const VkPhysicalDeviceMemoryProperties &props, uint32_t type_bits,
                          VkMemoryPropertyFlags preferred, VkMemoryPropertyFlags required) {
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((type_bits & (1u << i)) &&
            (props.memoryTypes[i].propertyFlags & (preferred | required)) == (preferred | required))
            return i;
    }
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((type_bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & required) == required)
            return i;
    }
    return UINT32_MAX;
}

bool create_buffer(const VkDispatch &vk, VkDevice device, const VkPhysicalDeviceMemoryProperties &mem_props,
                   VkDeviceSize size, VkBufferUsageFlags usage,
                   VkMemoryPropertyFlags preferred, VkMemoryPropertyFlags required,
                   bool keep_mapped, BufferRes &out) {
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vk.create_buffer(device, &bci, nullptr, &out.buffer) != VK_SUCCESS) return false;

    VkMemoryRequirements req{};
    vk.get_buf_reqs(device, out.buffer, &req);
    const uint32_t mem_idx = find_memory_type(mem_props, req.memoryTypeBits, preferred, required);
    if (mem_idx == UINT32_MAX) return false;

    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mem_idx;
    if (vk.alloc_mem(device, &mai, nullptr, &out.memory) != VK_SUCCESS) return false;
    if (vk.bind_buf_mem(device, out.buffer, out.memory, 0) != VK_SUCCESS) return false;
    out.size = size;

    if (keep_mapped) {
        if (vk.map_mem(device, out.memory, 0, size, 0, &out.mapped) != VK_SUCCESS) {
            out.mapped = nullptr;
            return false;
        }
    }
    return true;
}

void destroy_buffer(const VkDispatch &vk, VkDevice device, BufferRes &res) {
    if (res.mapped && res.memory) {
        vk.unmap_mem(device, res.memory);
        res.mapped = nullptr;
    }
    if (res.buffer) {
        vk.destroy_buffer(device, res.buffer, nullptr);
        res.buffer = VK_NULL_HANDLE;
    }
    if (res.memory) {
        vk.free_mem(device, res.memory, nullptr);
        res.memory = VK_NULL_HANDLE;
    }
    res.size = 0;
}

bool upload_buffer(const VkDispatch &vk, VkDevice device, const BufferRes &res, const void *src, size_t bytes) {
    if (!res.memory || bytes > res.size) return false;
    void *ptr = res.mapped;
    if (!ptr) {
        if (vk.map_mem(device, res.memory, 0, bytes, 0, &ptr) != VK_SUCCESS || !ptr) return false;
    }
    std::memcpy(ptr, src, bytes);
    if (!res.mapped) vk.unmap_mem(device, res.memory);
    return true;
}

bool create_compute_pipeline(const VkDispatch &vk, VkDevice device,
                             const uint32_t *spv, size_t spv_bytes,
                             VkPipelineLayout layout, bool force_wave32,
                             VkPipeline *pipeline_out) {
    VkShaderModuleCreateInfo smci{};
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = spv_bytes;
    smci.pCode = spv;
    VkShaderModule mod = VK_NULL_HANDLE;
    if (vk.create_shader(device, &smci, nullptr, &mod) != VK_SUCCESS) return false;

    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo sg_info{};
    sg_info.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO;
    sg_info.requiredSubgroupSize = 32u;

    VkComputePipelineCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pci.stage.module = mod;
    pci.stage.pName = "main";
    if (force_wave32) {
        pci.stage.flags = VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT;
        pci.stage.pNext = &sg_info;
    }
    pci.layout = layout;

    const VkResult res = vk.create_pipelines(device, VK_NULL_HANDLE, 1u, &pci, nullptr, pipeline_out);
    vk.destroy_shader(device, mod, nullptr);
    return res == VK_SUCCESS;
}

void emit_compute_barrier(const VkDispatch &vk, VkCommandBuffer cmd) {
    if (vk.cmd_barrier2) {
        VkMemoryBarrier2 mb{};
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        mb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        mb.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        mb.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
        VkDependencyInfo dep{};
        dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep.memoryBarrierCount = 1u;
        dep.pMemoryBarriers = &mb;
        vk.cmd_barrier2(cmd, &dep);
    } else {
        VkMemoryBarrier mb{};
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vk.cmd_barrier(cmd,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       0u, 1u, &mb, 0u, nullptr, 0u, nullptr);
    }
}

void emit_image_transition(const VkDispatch &vk, VkCommandBuffer cmd, VkImage image,
                           VkImageLayout old_layout, VkImageLayout new_layout) {
    if (!image || old_layout == new_layout) return;
    if (vk.cmd_barrier2) {
        VkImageMemoryBarrier2 imb{};
        imb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        imb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        imb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT;
        imb.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        imb.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
        imb.oldLayout = old_layout;
        imb.newLayout = new_layout;
        imb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        imb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        imb.image = image;
        imb.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        VkDependencyInfo dep{};
        dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep.imageMemoryBarrierCount = 1u;
        dep.pImageMemoryBarriers = &imb;
        vk.cmd_barrier2(cmd, &dep);
    } else {
        VkImageMemoryBarrier imb{};
        imb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        imb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
        imb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        imb.oldLayout = old_layout;
        imb.newLayout = new_layout;
        imb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        imb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        imb.image = image;
        imb.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        vk.cmd_barrier(cmd,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       0u, 0u, nullptr, 0u, nullptr, 1u, &imb);
    }
}

bool valid_phase(float t) {
    return std::isfinite(t) && t > 0.0f && t < 1.0f;
}

bool is_hdr_format(VkFormat fmt) {
    return fmt == VK_FORMAT_R16G16B16A16_SFLOAT || fmt == VK_FORMAT_B10G11R11_UFLOAT_PACK32;
}

struct MlfgEffect {
    VkDevice device = VK_NULL_HANDLE;
    VkDispatch vk{};
    garnet_mlfg_weights_t weights{};
    uint32_t out_w = 0;
    uint32_t out_h = 0;
    uint32_t feat_w = 0;
    uint32_t feat_h = 0;
    uint32_t padded_pixels = 0;
    uint32_t num_tiles = 0;
    VkFormat color_format = VK_FORMAT_UNDEFINED;
    VkFormat output_format = VK_FORMAT_UNDEFINED;
    bool reversed_depth = false;
    bool hdr = false;
    bool use_fp8 = false;
    bool dummy_ready = false;
    float phase_t = 0.5f;
    uint32_t multiplier = 2u;
    uint32_t ring_cursor = 0u;

    VkSampler sampler = VK_NULL_HANDLE;
    VkImage dummy_img = VK_NULL_HANDLE;
    VkDeviceMemory dummy_mem = VK_NULL_HANDLE;
    VkImageView dummy_view = VK_NULL_HANDLE;

    BufferRes weight_buf{};
    BufferRes bias_buf{};
    BufferRes feat_buf[2]{};
    BufferRes stats_buf{};

    VkDescriptorSetLayout dsl_extract = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl_wmma = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl_fuse = VK_NULL_HANDLE;
    VkPipelineLayout pl_extract = VK_NULL_HANDLE;
    VkPipelineLayout pl_wmma = VK_NULL_HANDLE;
    VkPipelineLayout pl_fuse = VK_NULL_HANDLE;
    VkPipeline pipe_extract = VK_NULL_HANDLE;
    VkPipeline pipe_wmma = VK_NULL_HANDLE;
    VkPipeline pipe_fuse = VK_NULL_HANDLE;
    VkDescriptorPool desc_pool = VK_NULL_HANDLE;

    VkDescriptorSet set_extract[kRingSlots]{};
    VkDescriptorSet set_wmma[2]{};
    VkDescriptorSet set_fuse[kRingSlots]{};

    ~MlfgEffect() {
        if (!device) return;
        if (desc_pool) vk.destroy_pool(device, desc_pool, nullptr);
        if (pipe_extract) vk.destroy_pipeline(device, pipe_extract, nullptr);
        if (pipe_wmma) vk.destroy_pipeline(device, pipe_wmma, nullptr);
        if (pipe_fuse) vk.destroy_pipeline(device, pipe_fuse, nullptr);
        if (pl_extract) vk.destroy_pl(device, pl_extract, nullptr);
        if (pl_wmma) vk.destroy_pl(device, pl_wmma, nullptr);
        if (pl_fuse) vk.destroy_pl(device, pl_fuse, nullptr);
        if (dsl_extract) vk.destroy_dsl(device, dsl_extract, nullptr);
        if (dsl_wmma) vk.destroy_dsl(device, dsl_wmma, nullptr);
        if (dsl_fuse) vk.destroy_dsl(device, dsl_fuse, nullptr);
        destroy_buffer(vk, device, stats_buf);
        destroy_buffer(vk, device, feat_buf[1]);
        destroy_buffer(vk, device, feat_buf[0]);
        destroy_buffer(vk, device, bias_buf);
        destroy_buffer(vk, device, weight_buf);
        if (dummy_view) vk.destroy_view(device, dummy_view, nullptr);
        if (dummy_img) vk.destroy_image(device, dummy_img, nullptr);
        if (dummy_mem) vk.free_mem(device, dummy_mem, nullptr);
        if (sampler) vk.destroy_sampler(device, sampler, nullptr);
    }

    bool init(const garnet_fx_vk_host_t &host, const garnet_fx_effect_desc_t &desc) {
        bool has_fp8 = false;
        if (!garnet_mlfg_host_supports_wmma(&host, &has_fp8)) return false;
        if (!vk.load(host)) return false;
        if (desc.output_extent.width < kMinExtent || desc.output_extent.height < kMinExtent ||
            desc.output_extent.width > kMaxExtent || desc.output_extent.height > kMaxExtent)
            return false;
        if (!garnet_mlfg_format_supported(desc.color_format) ||
            !garnet_mlfg_format_supported(desc.output_format))
            return false;
        if (desc.ui_format != VK_FORMAT_UNDEFINED && !garnet_mlfg_format_supported(desc.ui_format))
            return false;

        device = host.device;
        out_w = desc.output_extent.width;
        out_h = desc.output_extent.height;
        feat_w = (out_w + 1u) / 2u;
        feat_h = (out_h + 1u) / 2u;
        const uint64_t total_px = (uint64_t)feat_w * (uint64_t)feat_h;
        if (total_px == 0ull || total_px > (64ull * 1024ull * 1024ull)) return false;
        padded_pixels = (uint32_t)(((total_px + 15ull) / 16ull) * 16ull);
        num_tiles = padded_pixels / 16u;
        color_format = desc.color_format;
        output_format = desc.output_format;
        reversed_depth = desc.reversed_depth != VK_FALSE;
        hdr = desc.hdr != VK_FALSE || is_hdr_format(desc.output_format);
        use_fp8 = has_fp8;

        if (!garnet_mlfg_weights_load_env(&weights))
            garnet_mlfg_weights_init_baseline(&weights);

        VkPhysicalDeviceMemoryProperties mem_props{};
        vk.get_mem_props(host.physical_device, &mem_props);

        VkSamplerCreateInfo sci{};
        sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        sci.magFilter = VK_FILTER_LINEAR;
        sci.minFilter = VK_FILTER_LINEAR;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vk.create_sampler(device, &sci, nullptr, &sampler) != VK_SUCCESS) return false;

        /* 1x1 dummy image for optional motion/depth/UI slots. */
        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_R8G8B8A8_UNORM;
        ici.extent = {1u, 1u, 1u};
        ici.mipLevels = 1u;
        ici.arrayLayers = 1u;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vk.create_image(device, &ici, nullptr, &dummy_img) != VK_SUCCESS) return false;

        VkMemoryRequirements img_req{};
        vk.get_img_reqs(device, dummy_img, &img_req);
        const uint32_t img_mem_idx = find_memory_type(mem_props, img_req.memoryTypeBits,
                                                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0u);
        if (img_mem_idx == UINT32_MAX) return false;
        VkMemoryAllocateInfo img_mai{};
        img_mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        img_mai.allocationSize = img_req.size;
        img_mai.memoryTypeIndex = img_mem_idx;
        if (vk.alloc_mem(device, &img_mai, nullptr, &dummy_mem) != VK_SUCCESS) return false;
        if (vk.bind_img_mem(device, dummy_img, dummy_mem, 0) != VK_SUCCESS) return false;

        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = dummy_img;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = VK_FORMAT_R8G8B8A8_UNORM;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        if (vk.create_view(device, &ivci, nullptr, &dummy_view) != VK_SUCCESS) return false;

        /* Weight, bias, feature ping-pong, and mapped stats buffers. */
        const VkDeviceSize w_bytes = use_fp8
            ? sizeof(weights.fp8_weights) : sizeof(weights.fp16_weights);
        const VkDeviceSize b_bytes = sizeof(weights.biases);
        const VkDeviceSize feat_bytes = (VkDeviceSize)padded_pixels * GARNET_MLFG_LAYER_DIM * sizeof(uint16_t);
        const VkDeviceSize stats_bytes = sizeof(garnet_mlfg_gpu_stats_t);

        if (!create_buffer(vk, device, mem_props, w_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                           false, weight_buf) ||
            !upload_buffer(vk, device, weight_buf,
                           use_fp8 ? (const void *)weights.fp8_weights : (const void *)weights.fp16_weights,
                           (size_t)w_bytes))
            return false;

        if (!create_buffer(vk, device, mem_props, b_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                           false, bias_buf) ||
            !upload_buffer(vk, device, bias_buf, weights.biases, (size_t)b_bytes))
            return false;

        for (int i = 0; i < 2; ++i) {
            if (!create_buffer(vk, device, mem_props, feat_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0u, false, feat_buf[i]))
                return false;
        }

        if (!create_buffer(vk, device, mem_props, stats_bytes,
                           VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                           true, stats_buf))
            return false;
        std::memset(stats_buf.mapped, 0, sizeof(garnet_mlfg_gpu_stats_t));

        /* Descriptor set layouts. */
        const VkDescriptorSetLayoutBinding b_extract[6] = {
            {0u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {4u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {5u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };
        const VkDescriptorSetLayoutBinding b_wmma[4] = {
            {0u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };
        const VkDescriptorSetLayoutBinding b_fuse[6] = {
            {0u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {4u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {5u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };

        auto mk_dsl = [&](const VkDescriptorSetLayoutBinding *binds, uint32_t count, VkDescriptorSetLayout *out_l) {
            VkDescriptorSetLayoutCreateInfo dci{};
            dci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            dci.bindingCount = count;
            dci.pBindings = binds;
            return vk.create_dsl(device, &dci, nullptr, out_l) == VK_SUCCESS;
        };
        if (!mk_dsl(b_extract, 6u, &dsl_extract) ||
            !mk_dsl(b_wmma, 4u, &dsl_wmma) ||
            !mk_dsl(b_fuse, 6u, &dsl_fuse))
            return false;

        auto mk_pl = [&](VkDescriptorSetLayout dsl, uint32_t pc_size, VkPipelineLayout *out_pl) {
            VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0u, pc_size};
            VkPipelineLayoutCreateInfo plci{};
            plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            plci.setLayoutCount = 1u;
            plci.pSetLayouts = &dsl;
            plci.pushConstantRangeCount = 1u;
            plci.pPushConstantRanges = &pcr;
            return vk.create_pl(device, &plci, nullptr, out_pl) == VK_SUCCESS;
        };
        if (!mk_pl(dsl_extract, sizeof(ExtractPushConstants), &pl_extract) ||
            !mk_pl(dsl_wmma, sizeof(WmmaPushConstants), &pl_wmma) ||
            !mk_pl(dsl_fuse, sizeof(FusePushConstants), &pl_fuse))
            return false;

        const bool force_wave32 = (host.host_features & GARNET_FX_HOST_FEAT_SUBGROUP_SIZE_CONTROL) != 0ull &&
                                  host.min_subgroup_size <= 32u && host.max_subgroup_size >= 32u;

        const uint32_t *wmma_spv = use_fp8 ? garnet_mlfg_wmma_block_fp8_spv : garnet_mlfg_wmma_block_f16_spv;
        const size_t wmma_bytes = use_fp8 ? sizeof(garnet_mlfg_wmma_block_fp8_spv) : sizeof(garnet_mlfg_wmma_block_f16_spv);

        if (!create_compute_pipeline(vk, device, garnet_mlfg_extract_spv, sizeof(garnet_mlfg_extract_spv),
                                     pl_extract, false, &pipe_extract) ||
            !create_compute_pipeline(vk, device, wmma_spv, wmma_bytes,
                                     pl_wmma, force_wave32, &pipe_wmma) ||
            !create_compute_pipeline(vk, device, garnet_mlfg_fuse_spv, sizeof(garnet_mlfg_fuse_spv),
                                     pl_fuse, false, &pipe_fuse))
            return false;

        /* Pre-allocate descriptor sets (ring for per-frame images, static pair for WMMA ping-pong). */
        const VkDescriptorPoolSize pool_sizes[3] = {
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kRingSlots * 7u},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         kRingSlots * 4u + 8u},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          kRingSlots},
        };
        VkDescriptorPoolCreateInfo dpci{};
        dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpci.maxSets = kRingSlots * 2u + 2u;
        dpci.poolSizeCount = 3u;
        dpci.pPoolSizes = pool_sizes;
        if (vk.create_pool(device, &dpci, nullptr, &desc_pool) != VK_SUCCESS) return false;

        VkDescriptorSetLayout extract_layouts[kRingSlots];
        VkDescriptorSetLayout fuse_layouts[kRingSlots];
        for (uint32_t i = 0; i < kRingSlots; ++i) {
            extract_layouts[i] = dsl_extract;
            fuse_layouts[i] = dsl_fuse;
        }
        VkDescriptorSetLayout wmma_layouts[2] = {dsl_wmma, dsl_wmma};

        VkDescriptorSetAllocateInfo dsai{};
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = desc_pool;
        dsai.descriptorSetCount = kRingSlots;
        dsai.pSetLayouts = extract_layouts;
        if (vk.alloc_sets(device, &dsai, set_extract) != VK_SUCCESS) return false;

        dsai.pSetLayouts = fuse_layouts;
        if (vk.alloc_sets(device, &dsai, set_fuse) != VK_SUCCESS) return false;

        dsai.descriptorSetCount = 2u;
        dsai.pSetLayouts = wmma_layouts;
        if (vk.alloc_sets(device, &dsai, set_wmma) != VK_SUCCESS) return false;

        /* Wire static WMMA ping-pong descriptor sets once: layer 0 (feat0->feat1), layer 1 (feat1->feat0). */
        for (int l = 0; l < 2; ++l) {
            const VkDescriptorBufferInfo in_info{feat_buf[l].buffer, 0u, feat_buf[l].size};
            const VkDescriptorBufferInfo w_info{weight_buf.buffer, 0u, weight_buf.size};
            const VkDescriptorBufferInfo b_info{bias_buf.buffer, 0u, bias_buf.size};
            const VkDescriptorBufferInfo out_info{feat_buf[1 - l].buffer, 0u, feat_buf[1 - l].size};
            VkWriteDescriptorSet writes[4]{};
            const VkDescriptorBufferInfo *infos[4] = {&in_info, &w_info, &b_info, &out_info};
            for (uint32_t b = 0; b < 4u; ++b) {
                writes[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[b].dstSet = set_wmma[l];
                writes[b].dstBinding = b;
                writes[b].descriptorCount = 1u;
                writes[b].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                writes[b].pBufferInfo = infos[b];
            }
            vk.update_sets(device, 4u, writes, 0u, nullptr);
        }

        return true;
    }

    VkResult configure(uint64_t key, uint64_t u64, const void *ptr) {
        if (key == GARNET_FX_CFG_KEY_INTERP_T_F32) {
            float t = 0.0f;
            if (ptr) {
                std::memcpy(&t, ptr, sizeof(t));
            } else {
                if ((u64 >> 32) != 0ull) return VK_ERROR_INITIALIZATION_FAILED;
                const uint32_t bits = (uint32_t)(u64 & 0xffffffffu);
                std::memcpy(&t, &bits, sizeof(t));
            }
            if (!valid_phase(t)) return VK_ERROR_INITIALIZATION_FAILED;
            phase_t = t;
            return VK_SUCCESS;
        }
        if (key == GARNET_FX_CFG_KEY_MULTIPLIER_U32) {
            if (u64 < 2ull || u64 > 4ull) return VK_ERROR_INITIALIZATION_FAILED;
            multiplier = (uint32_t)u64;
            return VK_SUCCESS;
        }
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }

    static float motion_scale(float scale) { return std::isfinite(scale) && scale != 0.0f ? scale : 1.0f; }

    VkResult encode(VkCommandBuffer cmd, const garnet_fx_frame_t &frame,
                    garnet_afmf_ml_confidence_t *confidence_out) {
        if (!cmd || !frame.color.image || !frame.color.view ||
            !frame.previous_color.image || !frame.previous_color.view ||
            !frame.output.image || !frame.output.view)
            return VK_ERROR_INITIALIZATION_FAILED;
        if (frame.output.extent.width != out_w || frame.output.extent.height != out_h ||
            frame.color.extent.width == 0u || frame.color.extent.height == 0u ||
            frame.previous_color.extent.width == 0u || frame.previous_color.extent.height == 0u)
            return VK_ERROR_INITIALIZATION_FAILED;
        if (!valid_phase(phase_t)) return VK_ERROR_INITIALIZATION_FAILED;

        /* Read back previous frame's stats before clearing for this dispatch (non-blocking). */
        if (confidence_out) {
            garnet_mlfg_gpu_stats_t prev_stats{};
            if (stats_buf.mapped)
                std::memcpy(&prev_stats, stats_buf.mapped, sizeof(prev_stats));
            garnet_mlfg_eval_confidence(&prev_stats, frame.reset != VK_FALSE, confidence_out);
        }

        if (!dummy_ready) {
            emit_image_transition(vk, cmd, dummy_img, VK_IMAGE_LAYOUT_UNDEFINED,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            dummy_ready = true;
        }

        /* Preserve caller image layouts at encode exit if any input/output needs a temporary transition. */
        auto sample_layout = [](VkImageLayout l) {
            return (l == VK_IMAGE_LAYOUT_GENERAL || l == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
                ? l : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        };
        const VkImageLayout prev_bind_layout = sample_layout(frame.previous_color.layout);
        const VkImageLayout curr_bind_layout = sample_layout(frame.color.layout);
        const bool has_mv = frame.motion.image != VK_NULL_HANDLE && frame.motion.view != VK_NULL_HANDLE;
        const bool has_depth = frame.depth.image != VK_NULL_HANDLE && frame.depth.view != VK_NULL_HANDLE;
        const bool has_ui = frame.ui.image != VK_NULL_HANDLE && frame.ui.view != VK_NULL_HANDLE &&
                            frame.ui_already_composited == VK_FALSE;
        const VkImageLayout mv_bind_layout = has_mv ? sample_layout(frame.motion.layout)
                                                    : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        const VkImageLayout depth_bind_layout = has_depth ? sample_layout(frame.depth.layout)
                                                          : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        const VkImageLayout ui_bind_layout = has_ui ? sample_layout(frame.ui.layout)
                                                    : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        if (prev_bind_layout != frame.previous_color.layout)
            emit_image_transition(vk, cmd, frame.previous_color.image, frame.previous_color.layout, prev_bind_layout);
        if (curr_bind_layout != frame.color.layout)
            emit_image_transition(vk, cmd, frame.color.image, frame.color.layout, curr_bind_layout);
        if (has_mv && mv_bind_layout != frame.motion.layout)
            emit_image_transition(vk, cmd, frame.motion.image, frame.motion.layout, mv_bind_layout);
        if (has_depth && depth_bind_layout != frame.depth.layout)
            emit_image_transition(vk, cmd, frame.depth.image, frame.depth.layout, depth_bind_layout);
        if (has_ui && ui_bind_layout != frame.ui.layout)
            emit_image_transition(vk, cmd, frame.ui.image, frame.ui.layout, ui_bind_layout);
        if (frame.output.layout != VK_IMAGE_LAYOUT_GENERAL)
            emit_image_transition(vk, cmd, frame.output.image, frame.output.layout, VK_IMAGE_LAYOUT_GENERAL);

        const uint32_t slot = ring_cursor++ % kRingSlots;

        /* Update extract & fuse descriptor sets for this ring slot. */
        const VkDescriptorImageInfo img_prev{sampler, frame.previous_color.view, prev_bind_layout};
        const VkDescriptorImageInfo img_curr{sampler, frame.color.view, curr_bind_layout};
        const VkDescriptorImageInfo img_mv{sampler, has_mv ? frame.motion.view : dummy_view, mv_bind_layout};
        const VkDescriptorImageInfo img_depth{sampler, has_depth ? frame.depth.view : dummy_view, depth_bind_layout};
        const VkDescriptorImageInfo img_ui{sampler, has_ui ? frame.ui.view : dummy_view, ui_bind_layout};
        const VkDescriptorImageInfo img_out{VK_NULL_HANDLE, frame.output.view, VK_IMAGE_LAYOUT_GENERAL};
        const VkDescriptorBufferInfo buf_feat0{feat_buf[0].buffer, 0u, feat_buf[0].size};
        const VkDescriptorBufferInfo buf_stats{stats_buf.buffer, 0u, stats_buf.size};

        VkWriteDescriptorSet w_ext[6]{};
        const VkDescriptorImageInfo *ext_imgs[4] = {&img_prev, &img_curr, &img_mv, &img_depth};
        for (uint32_t b = 0; b < 4u; ++b) {
            w_ext[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w_ext[b].dstSet = set_extract[slot];
            w_ext[b].dstBinding = b;
            w_ext[b].descriptorCount = 1u;
            w_ext[b].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w_ext[b].pImageInfo = ext_imgs[b];
        }
        w_ext[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set_extract[slot], 4u, 0u, 1u,
                    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buf_feat0, nullptr};
        w_ext[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set_extract[slot], 5u, 0u, 1u,
                    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buf_stats, nullptr};
        vk.update_sets(device, 6u, w_ext, 0u, nullptr);

        VkWriteDescriptorSet w_fuse[6]{};
        const VkDescriptorImageInfo *fuse_imgs[3] = {&img_prev, &img_curr, &img_ui};
        for (uint32_t b = 0; b < 3u; ++b) {
            w_fuse[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w_fuse[b].dstSet = set_fuse[slot];
            w_fuse[b].dstBinding = b;
            w_fuse[b].descriptorCount = 1u;
            w_fuse[b].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w_fuse[b].pImageInfo = fuse_imgs[b];
        }
        w_fuse[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set_fuse[slot], 3u, 0u, 1u,
                     VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buf_feat0, nullptr};
        w_fuse[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set_fuse[slot], 4u, 0u, 1u,
                     VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buf_stats, nullptr};
        w_fuse[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set_fuse[slot], 5u, 0u, 1u,
                     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &img_out, nullptr, nullptr};
        vk.update_sets(device, 6u, w_fuse, 0u, nullptr);

        /* Clear stats buffer before Pass 1. */
        vk.cmd_fill_buffer(cmd, stats_buf.buffer, 0u, sizeof(garnet_mlfg_gpu_stats_t), 0u);
        emit_compute_barrier(vk, cmd);

        /* Pass 1: half-res feature extraction & initial motion estimate. */
        ExtractPushConstants epc{};
        epc.feat_w = feat_w;
        epc.feat_h = feat_h;
        epc.padded_pixels = padded_pixels;
        if (has_mv) epc.flags |= kExtractFlagHasEngineMv;
        if (has_depth) epc.flags |= kExtractFlagHasDepth;
        if (reversed_depth) epc.flags |= kExtractFlagRevDepth;
        /* MetalFX, like FSR, gives prev = cur + motion * scale in pixels of the render resolution. The shader
         * wants the opposite, how far content moved since the previous frame, as a fraction of the image. */
        VkExtent2D render = frame.input_content_extent;
        if (!render.width || !render.height) render = frame.motion.extent;
        epc.mv_scale_x = -motion_scale(frame.motion_scale_x) / (float)(render.width ? render.width : out_w);
        epc.mv_scale_y = -motion_scale(frame.motion_scale_y) / (float)(render.height ? render.height : out_h);
        epc.phase_t = phase_t;
        epc.inv_delta_s = 1.0f / sanitize_delta_time_seconds(frame.delta_time_seconds);

        vk.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_extract);
        vk.cmd_bind_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_extract, 0u, 1u, &set_extract[slot], 0u, nullptr);
        vk.cmd_push_constants(cmd, pl_extract, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(epc), &epc);
        vk.cmd_dispatch(cmd, (feat_w + 7u) / 8u, (feat_h + 7u) / 8u, 1u);
        emit_compute_barrier(vk, cmd);

        /* Pass 2: 2-layer 16x16x16 WMMA refinement block (feat0 -> feat1 -> feat0). */
        vk.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_wmma);
        for (uint32_t l = 0; l < GARNET_MLFG_LAYER_COUNT; ++l) {
            WmmaPushConstants wpc{};
            wpc.num_tiles = num_tiles;
            wpc.weight_offset = l * GARNET_MLFG_LAYER_ELEMENTS;
            wpc.bias_offset = l * GARNET_MLFG_LAYER_DIM;
            wpc.layer_flags = (l == 0u) ? kLayerFlagRelu : 0u;
            wpc.inv_act_scale = 1.0f / weights.act_scale[l];
            wpc.dequant_scale = weights.act_scale[l] * weights.weight_scale[l];
            vk.cmd_bind_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_wmma, 0u, 1u, &set_wmma[l], 0u, nullptr);
            vk.cmd_push_constants(cmd, pl_wmma, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(wpc), &wpc);
            vk.cmd_dispatch(cmd, num_tiles, 1u, 1u);
            emit_compute_barrier(vk, cmd);
        }

        /* Pass 3: full-resolution bidirectional warp, disocclusion blend, and output store. */
        FusePushConstants fpc{};
        fpc.out_w = out_w;
        fpc.out_h = out_h;
        fpc.feat_w = feat_w;
        fpc.feat_h = feat_h;
        if (frame.struct_size >= sizeof(garnet_fx_frame_t) &&
            frame.interpolation_rect.extent.width > 0u && frame.interpolation_rect.extent.height > 0u &&
            frame.interpolation_rect.offset.x >= 0 && frame.interpolation_rect.offset.y >= 0) {
            fpc.rect_x = (uint32_t)frame.interpolation_rect.offset.x;
            fpc.rect_y = (uint32_t)frame.interpolation_rect.offset.y;
            fpc.rect_w = frame.interpolation_rect.extent.width;
            fpc.rect_h = frame.interpolation_rect.extent.height;
        } else {
            fpc.rect_x = 0u;
            fpc.rect_y = 0u;
            fpc.rect_w = out_w;
            fpc.rect_h = out_h;
        }
        fpc.phase_t = phase_t;
        if (frame.reset != VK_FALSE) fpc.flags |= kFuseFlagReset;
        if (has_ui) fpc.flags |= kFuseFlagHasUi;
        if (hdr) fpc.flags |= kFuseFlagIsHdr;
        if (weights.source == GARNET_MLFG_WEIGHT_SOURCE_TRAINED) fpc.flags |= kFuseFlagUseResidual;

        vk.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_fuse);
        vk.cmd_bind_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_fuse, 0u, 1u, &set_fuse[slot], 0u, nullptr);
        vk.cmd_push_constants(cmd, pl_fuse, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(fpc), &fpc);
        vk.cmd_dispatch(cmd, (out_w + 7u) / 8u, (out_h + 7u) / 8u, 1u);

        /* Restore caller image layouts per provider ABI contract. */
        if (frame.output.layout != VK_IMAGE_LAYOUT_GENERAL && frame.output.layout != VK_IMAGE_LAYOUT_UNDEFINED)
            emit_image_transition(vk, cmd, frame.output.image, VK_IMAGE_LAYOUT_GENERAL, frame.output.layout);
        if (has_ui && ui_bind_layout != frame.ui.layout)
            emit_image_transition(vk, cmd, frame.ui.image, ui_bind_layout, frame.ui.layout);
        if (has_depth && depth_bind_layout != frame.depth.layout)
            emit_image_transition(vk, cmd, frame.depth.image, depth_bind_layout, frame.depth.layout);
        if (has_mv && mv_bind_layout != frame.motion.layout)
            emit_image_transition(vk, cmd, frame.motion.image, mv_bind_layout, frame.motion.layout);
        if (curr_bind_layout != frame.color.layout)
            emit_image_transition(vk, cmd, frame.color.image, curr_bind_layout, frame.color.layout);
        if (prev_bind_layout != frame.previous_color.layout)
            emit_image_transition(vk, cmd, frame.previous_color.image, prev_bind_layout, frame.previous_color.layout);

        return VK_SUCCESS;
    }
};

void *mlfg_prov_create_fg(const garnet_fx_vk_host_t *host, const garnet_fx_effect_desc_t *desc) {
    if (!host || !desc) return nullptr;
    MlfgEffect *effect = new (std::nothrow) MlfgEffect();
    if (!effect) return nullptr;
    if (!effect->init(*host, *desc)) {
        delete effect;
        return nullptr;
    }
    return effect;
}

VkResult mlfg_prov_encode_fg(void *opaque, VkCommandBuffer cmd,
                             const garnet_fx_frame_t *frame, garnet_fx_submission_t *submission) {
    if (!opaque || !frame) return VK_ERROR_INITIALIZATION_FAILED;
    if (submission) {
        submission->context = nullptr;
        submission->release = nullptr;
    }
    return static_cast<MlfgEffect *>(opaque)->encode(cmd, *frame, nullptr);
}

void mlfg_prov_destroy(void *opaque) {
    delete static_cast<MlfgEffect *>(opaque);
}

VkResult mlfg_prov_configure(void *opaque, uint64_t key, uint64_t u64, const void *ptr) {
    if (!opaque) return VK_ERROR_INITIALIZATION_FAILED;
    return static_cast<MlfgEffect *>(opaque)->configure(key, u64, ptr);
}

struct AfmfBackendCtx {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t multiplier = 2u;
    uint64_t frame_id = 0u;
    garnet_fx_loaded_provider_t ext_provider{};
    void *ext_effect = nullptr;
    garnet_fx_submission_t pending_subs[kRingSlots]{};
    uint32_t sub_cursor = 0u;
    MlfgEffect *builtin = nullptr;

    void release_slot(uint32_t idx) {
        if (pending_subs[idx].release) {
            pending_subs[idx].release(pending_subs[idx].context);
            pending_subs[idx] = {nullptr, nullptr};
        }
    }

    ~AfmfBackendCtx() {
        for (uint32_t i = 0; i < kRingSlots; ++i) release_slot(i);
        if (ext_effect && ext_provider.ops.destroy) {
            ext_provider.ops.destroy(ext_effect);
            ext_effect = nullptr;
        }
        garnet_fx_provider_unload(&ext_provider);
        delete builtin;
        builtin = nullptr;
    }
};

bool try_load_external_afmf_provider(const garnet_fx_vk_host_t *host,
                                     const garnet_fx_effect_desc_t &desc,
                                     uint32_t multiplier,
                                     AfmfBackendCtx &ctx) {
    const char *candidates[2] = {
        std::getenv("GARNET_AFMF_PROVIDER_PATH"),
        std::getenv("GARNET_FSR4_PROVIDER_PATH"),
    };
    for (const char *path : candidates) {
        if (!path || !path[0]) continue;
        garnet_fx_loaded_provider_t loaded{};
        if (!garnet_fx_provider_load_path(host, path, &loaded)) continue;

        const uint32_t caps = loaded.ops.provider_capabilities;
        const bool color_only_ok = (loaded.ops.abi_version >= GARNET_FX_PROVIDER_ABI_VERSION_2) &&
                                   ((caps & GARNET_FX_PROV_CAP_COLOR_ONLY_FG) != 0u) &&
                                   loaded.ops.create_frame_interpolator &&
                                   loaded.ops.encode_frame_interpolator;
        const bool mfg_ok = (multiplier == 2u) || ((caps & GARNET_FX_PROV_CAP_MULTI_FRAME_GEN) != 0u);
        if (!color_only_ok || !mfg_ok) {
            garnet_fx_provider_unload(&loaded);
            continue;
        }

        void *effect = loaded.ops.create_frame_interpolator(host, &desc);
        if (!effect) {
            garnet_fx_provider_unload(&loaded);
            continue;
        }
        if (loaded.ops.configure) {
            const VkResult r = loaded.ops.configure(effect, GARNET_FX_CFG_KEY_MULTIPLIER_U32, multiplier, nullptr);
            if (r != VK_SUCCESS && r != VK_ERROR_FEATURE_NOT_PRESENT) {
                loaded.ops.destroy(effect);
                garnet_fx_provider_unload(&loaded);
                continue;
            }
        }
        ctx.ext_provider = loaded;
        ctx.ext_effect = effect;
        return true;
    }
    return false;
}

void *afmf_backend_create(const garnet_fx_vk_host_t *host,
                          uint32_t width, uint32_t height,
                          VkFormat color_format, uint32_t multiplier) {
    if (!host || width < kMinExtent || height < kMinExtent || width > kMaxExtent || height > kMaxExtent)
        return nullptr;
    if (multiplier < 2u || multiplier > 4u || !garnet_mlfg_format_supported(color_format))
        return nullptr;

    AfmfBackendCtx *ctx = new (std::nothrow) AfmfBackendCtx();
    if (!ctx) return nullptr;
    ctx->width = width;
    ctx->height = height;
    ctx->multiplier = multiplier;

    garnet_fx_effect_desc_t desc{};
    desc.input_extent = {width, height};
    desc.output_extent = {width, height};
    desc.color_format = color_format;
    desc.depth_format = VK_FORMAT_UNDEFINED;
    desc.motion_format = VK_FORMAT_UNDEFINED;
    desc.output_format = color_format;
    desc.hdr = is_hdr_format(color_format) ? VK_TRUE : VK_FALSE;
    desc.struct_size = (uint32_t)sizeof(desc);
    desc.color_transfer = desc.hdr ? GARNET_FX_TRANSFER_LINEAR_HDR : GARNET_FX_TRANSFER_SRGB;
    desc.quality_hint = GARNET_FX_QUALITY_NATIVE_AA;
    desc.min_input_scale = 1.0f;
    desc.max_input_scale = 1.0f;

    (void)try_load_external_afmf_provider(host, desc, multiplier, *ctx);

    if (garnet_mlfg_host_supports_wmma(host, nullptr)) {
        MlfgEffect *builtin = new (std::nothrow) MlfgEffect();
        if (builtin) {
            if (builtin->init(*host, desc)) {
                builtin->multiplier = multiplier;
                ctx->builtin = builtin;
            } else {
                delete builtin;
            }
        }
    }

    if (!ctx->ext_effect && !ctx->builtin) {
        delete ctx;
        return nullptr;
    }
    return ctx;
}

void afmf_backend_destroy(void *opaque) {
    delete static_cast<AfmfBackendCtx *>(opaque);
}

VkResult afmf_backend_dispatch(void *opaque,
                               VkCommandBuffer command_buffer,
                               const garnet_fx_image_t *prev_color,
                               const garnet_fx_image_t *curr_color,
                               const garnet_fx_image_t *out_color,
                               uint32_t width, uint32_t height,
                               float phase_t,
                               float delta_time_seconds,
                               garnet_afmf_ml_confidence_t *confidence_out) {
    if (!opaque || !command_buffer || !prev_color || !curr_color || !out_color || !valid_phase(phase_t))
        return VK_ERROR_INITIALIZATION_FAILED;
    AfmfBackendCtx *ctx = static_cast<AfmfBackendCtx *>(opaque);
    if (width != ctx->width || height != ctx->height) return VK_ERROR_INITIALIZATION_FAILED;

    garnet_fx_frame_t frame{};
    frame.color = *curr_color;
    frame.previous_color = *prev_color;
    frame.output = *out_color;
    frame.input_content_extent = {width, height};
    frame.motion_scale_x = 1.0f;
    frame.motion_scale_y = 1.0f;
    frame.pre_exposure = 1.0f;
    frame.delta_time_seconds = sanitize_delta_time_seconds(delta_time_seconds);
    frame.view_to_clip[0] = frame.view_to_clip[5] = frame.view_to_clip[10] = frame.view_to_clip[15] = 1.0f;
    frame.world_to_view[0] = frame.world_to_view[5] = frame.world_to_view[10] = frame.world_to_view[15] = 1.0f;
    frame.struct_size = (uint32_t)sizeof(frame);
    frame.frame_id = ctx->frame_id++;
    frame.near_plane = 0.1f;
    frame.far_plane = 1000.0f;
    frame.vertical_fov_radians = 1.0472f;
    frame.aspect_ratio = (float)width / (float)height;
    frame.view_space_to_meters = 1.0f;
    frame.interpolation_rect = {{0, 0}, {width, height}};

    if (ctx->ext_effect) {
        VkResult ext_rc = VK_SUCCESS;
        if (ctx->ext_provider.ops.configure) {
            uint32_t bits = 0;
            std::memcpy(&bits, &phase_t, sizeof(bits));
            ext_rc = ctx->ext_provider.ops.configure(
                ctx->ext_effect, GARNET_FX_CFG_KEY_INTERP_T_F32, (uint64_t)bits, &phase_t);
        }
        garnet_fx_submission_t sub{nullptr, nullptr};
        if (ext_rc == VK_SUCCESS)
            ext_rc = ctx->ext_provider.ops.encode_frame_interpolator(ctx->ext_effect, command_buffer, &frame, &sub);
        if (ext_rc == VK_SUCCESS) {
            const uint32_t slot = ctx->sub_cursor++ % kRingSlots;
            ctx->release_slot(slot);
            ctx->pending_subs[slot] = sub;
            if (confidence_out) {
                confidence_out->confidence = 1.0f;
                confidence_out->mean_motion_px = 0.0f;
                confidence_out->scene_cut_score = 0.0f;
                confidence_out->scene_cut = 0u;
            }
            return VK_SUCCESS;
        }
        if (sub.release) sub.release(sub.context);
        /* External provider failed on this frame: fall through cleanly to built-in WMMA ML-FG. */
        if (!ctx->builtin) return ext_rc;
    }

    if (!ctx->builtin) return VK_ERROR_INITIALIZATION_FAILED;
    ctx->builtin->phase_t = phase_t;
    return ctx->builtin->encode(command_buffer, frame, confidence_out);
}

const garnet_afmf_ml_backend_t kAfmfBackend = {
    afmf_backend_create,
    afmf_backend_destroy,
    afmf_backend_dispatch,
};

} // namespace

bool garnet_mlfg_host_supports_wmma(const garnet_fx_vk_host_t *host, bool *has_fp8_out) {
    if (has_fp8_out) *has_fp8_out = false;
    if (!host || !host->instance || !host->physical_device || !host->device ||
        !host->get_instance_proc_addr || !host->get_device_proc_addr ||
        !host->matrix_count || !host->matrix_rows)
        return false;

    const uint64_t required_f16 = GARNET_FX_HOST_FEAT_COOP_MATRIX |
                                  GARNET_FX_HOST_FEAT_SHADER_FLOAT16 |
                                  GARNET_FX_HOST_FEAT_VULKAN_MEMORY_MODEL |
                                  GARNET_FX_HOST_FEAT_STORAGE_IMAGE_EXT_FORMATS;
    if ((host->host_features & required_f16) != required_f16) return false;

    bool found_f16 = false;
    bool found_fp8 = false;
    for (uint32_t i = 0; i < host->matrix_count; ++i) {
        const VkCooperativeMatrixPropertiesKHR &r = host->matrix_rows[i];
        if (r.scope != VK_SCOPE_SUBGROUP_KHR || r.saturatingAccumulation ||
            r.MSize != 16u || r.NSize != 16u || r.KSize != 16u ||
            r.CType != VK_COMPONENT_TYPE_FLOAT32_KHR || r.ResultType != VK_COMPONENT_TYPE_FLOAT32_KHR)
            continue;
        if (r.AType == VK_COMPONENT_TYPE_FLOAT16_KHR && r.BType == VK_COMPONENT_TYPE_FLOAT16_KHR)
            found_f16 = true;
        if (r.AType == VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT && r.BType == VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT)
            found_fp8 = true;
    }

    if (!found_f16) return false;
    if (has_fp8_out && found_fp8 &&
        (host->host_features & GARNET_FX_HOST_FEAT_FP8_COOP_MATRIX) &&
        (host->host_features & GARNET_FX_HOST_FEAT_SHADER_INT8)) {
        *has_fp8_out = true;
    }
    return true;
}

bool garnet_mlfg_format_supported(VkFormat format) {
    switch (format) {
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        return true;
    default:
        return false;
    }
}

VkResult garnet_mlfg_provider_init(const garnet_fx_vk_host_t *host, garnet_fx_provider_t *out) {
    if (!host || !out) return VK_ERROR_INITIALIZATION_FAILED;
    if (host->abi_version != GARNET_FX_PROVIDER_ABI_VERSION_2 || host->struct_size != sizeof(*host))
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    if (out->abi_version != GARNET_FX_PROVIDER_ABI_VERSION_2 || out->struct_size != sizeof(*out))
        return VK_ERROR_INCOMPATIBLE_DRIVER;

    bool has_fp8 = false;
    if (!garnet_mlfg_host_supports_wmma(host, &has_fp8))
        return VK_ERROR_FEATURE_NOT_PRESENT;

    std::memset(out, 0, sizeof(*out));
    out->abi_version = GARNET_FX_PROVIDER_ABI_VERSION_2;
    out->struct_size = (uint32_t)sizeof(*out);
    out->create_frame_interpolator = mlfg_prov_create_fg;
    out->encode_frame_interpolator = mlfg_prov_encode_fg;
    out->destroy = mlfg_prov_destroy;
    out->provider_capabilities = GARNET_FX_PROV_CAP_MULTI_FRAME_GEN |
                                 GARNET_FX_PROV_CAP_COLOR_ONLY_FG |
                                 GARNET_FX_PROV_CAP_METAL4_FX |
                                 (has_fp8 ? GARNET_FX_PROV_CAP_FP8_WMMA : 0u);
    out->provider_version_id = 0x00000207u; /* built-in 0.2.7 */
    out->provider_name = "garnet-mlfg-wmma";
    out->configure = mlfg_prov_configure;
    return VK_SUCCESS;
}

const garnet_afmf_ml_backend_t *garnet_mlfg_afmf_backend(void) {
    return &kAfmfBackend;
}

bool garnet_mlfg_afmf_using_external(const void *ctx) {
    return ctx && static_cast<const AfmfBackendCtx *>(ctx)->ext_effect != nullptr;
}

bool garnet_mlfg_afmf_using_fp8(const void *ctx) {
    if (!ctx) return false;
    const AfmfBackendCtx *c = static_cast<const AfmfBackendCtx *>(ctx);
    return !c->ext_effect && c->builtin && c->builtin->use_fp8;
}
