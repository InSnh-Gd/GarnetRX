#include "garnet_afmf_shaders.h"

#include <assert.h>
#include <dlfcn.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <vulkan/vulkan.h>

static void dump_spv(const char *dir, const char *name, const uint32_t *words, size_t size_bytes) {
    assert(words != NULL);
    assert(size_bytes >= 20u && (size_bytes % 4u) == 0u);
    assert(words[0] == 0x07230203u);

    char path[1024];
    int n = snprintf(path, sizeof(path), "%s/%s.embedded.spv", dir, name);
    assert(n > 0 && (size_t)n < sizeof(path));

    FILE *fp = fopen(path, "wb");
    assert(fp != NULL);
    assert(fwrite(words, 1u, size_bytes, fp) == size_bytes);
    assert(fclose(fp) == 0);
}

/*
 * Runs the interpolation shader on a horizontal pan and compares with the true middle frame. The flow field is in
 * half-resolution luma pixels, as the confidence pass writes it. Needs a Vulkan loader and a device that can sample
 * linear images (lavapipe is enough); skipped otherwise.
 */
#define PAN_W 64
#define PAN_H 16

#define VK_FN(name) const PFN_##name name = (PFN_##name)gipa(instance, #name)

struct pan_image {
    VkImage image;
    VkImageView view;
    VkDeviceMemory memory;
    uint8_t *map;
    VkDeviceSize pitch;
};

static float pan_texel(int x) {
    return (float)((unsigned)(x + 64) * 97u % 256u);
}

static void test_interpolate_pan(void) {
    void *loader = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!loader) {
        puts("SKIP: no Vulkan loader, interpolation pan not run");
        return;
    }
    const PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(loader, "vkGetInstanceProcAddr");
    VkInstance instance = VK_NULL_HANDLE;
    const PFN_vkCreateInstance vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
    const VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    if (vkCreateInstance(&ici, NULL, &instance) != VK_SUCCESS) {
        puts("SKIP: no Vulkan driver, interpolation pan not run");
        return;
    }
    VK_FN(vkEnumeratePhysicalDevices);
    VK_FN(vkGetPhysicalDeviceFormatProperties);
    VK_FN(vkGetPhysicalDeviceMemoryProperties);
    VK_FN(vkCreateDevice);
    uint32_t count = 1;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    vkEnumeratePhysicalDevices(instance, &count, &gpu);
    VkFormatProperties rgba8 = {0}, rgba32 = {0};
    if (gpu) {
        vkGetPhysicalDeviceFormatProperties(gpu, VK_FORMAT_R8G8B8A8_UNORM, &rgba8);
        vkGetPhysicalDeviceFormatProperties(gpu, VK_FORMAT_R32G32B32A32_SFLOAT, &rgba32);
    }
    const VkFormatFeatureFlags sampled = VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if (!(rgba8.linearTilingFeatures & sampled) || !(rgba8.linearTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) ||
        !(rgba32.linearTilingFeatures & sampled)) {
        puts("SKIP: no suitable Vulkan device, interpolation pan not run");
        return;
    }
    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1,
                                         .pQueuePriorities = &priority};
    const VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
                                    .pQueueCreateInfos = &qci};
    VkDevice device = VK_NULL_HANDLE;
    assert(vkCreateDevice(gpu, &dci, NULL, &device) == VK_SUCCESS);
    VK_FN(vkGetDeviceQueue);
    VK_FN(vkCreateImage);
    VK_FN(vkGetImageMemoryRequirements);
    VK_FN(vkAllocateMemory);
    VK_FN(vkBindImageMemory);
    VK_FN(vkMapMemory);
    VK_FN(vkGetImageSubresourceLayout);
    VK_FN(vkCreateImageView);
    VK_FN(vkCreateSampler);
    VK_FN(vkCreateDescriptorSetLayout);
    VK_FN(vkCreatePipelineLayout);
    VK_FN(vkCreateShaderModule);
    VK_FN(vkCreateComputePipelines);
    VK_FN(vkCreateDescriptorPool);
    VK_FN(vkAllocateDescriptorSets);
    VK_FN(vkUpdateDescriptorSets);
    VK_FN(vkCreateCommandPool);
    VK_FN(vkAllocateCommandBuffers);
    VK_FN(vkBeginCommandBuffer);
    VK_FN(vkCmdPipelineBarrier);
    VK_FN(vkCmdBindPipeline);
    VK_FN(vkCmdBindDescriptorSets);
    VK_FN(vkCmdPushConstants);
    VK_FN(vkCmdDispatch);
    VK_FN(vkEndCommandBuffer);
    VK_FN(vkQueueSubmit);
    VK_FN(vkQueueWaitIdle);
    VK_FN(vkDestroyDevice);
    VK_FN(vkDestroyInstance);
    VK_FN(vkDestroyImage);
    VK_FN(vkDestroyImageView);
    VK_FN(vkFreeMemory);
    VK_FN(vkDestroySampler);
    VK_FN(vkDestroyDescriptorSetLayout);
    VK_FN(vkDestroyPipelineLayout);
    VK_FN(vkDestroyShaderModule);
    VK_FN(vkDestroyPipeline);
    VK_FN(vkDestroyDescriptorPool);
    VK_FN(vkDestroyCommandPool);
    VkQueue queue;
    vkGetDeviceQueue(device, 0, 0, &queue);
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(gpu, &memory);

    /* prev, curr, flow, out */
    struct pan_image images[4];
    for (int i = 0; i < 4; ++i) {
        const VkFormat format = i == 2 ? VK_FORMAT_R32G32B32A32_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
        const VkImageCreateInfo info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = format,
            .extent = {i == 2 ? PAN_W / 8 : PAN_W, i == 2 ? PAN_H / 8 : PAN_H, 1}, .mipLevels = 1, .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_LINEAR,
            .usage = i == 3 ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT,
            .initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
        };
        assert(vkCreateImage(device, &info, NULL, &images[i].image) == VK_SUCCESS);
        VkMemoryRequirements need;
        vkGetImageMemoryRequirements(device, images[i].image, &need);
        const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        uint32_t type = 0;
        while (type < memory.memoryTypeCount && (!(need.memoryTypeBits & (1u << type)) ||
                                                 (memory.memoryTypes[type].propertyFlags & host) != host))
            ++type;
        assert(type < memory.memoryTypeCount);
        const VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                               .allocationSize = need.size, .memoryTypeIndex = type};
        assert(vkAllocateMemory(device, &allocate, NULL, &images[i].memory) == VK_SUCCESS);
        assert(vkBindImageMemory(device, images[i].image, images[i].memory, 0) == VK_SUCCESS);
        void *map = NULL;
        assert(vkMapMemory(device, images[i].memory, 0, VK_WHOLE_SIZE, 0, &map) == VK_SUCCESS);
        const VkImageSubresource subresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT};
        VkSubresourceLayout layout;
        vkGetImageSubresourceLayout(device, images[i].image, &subresource, &layout);
        images[i].map = (uint8_t *)map + layout.offset;
        images[i].pitch = layout.rowPitch;
        const VkImageViewCreateInfo view = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = images[i].image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        assert(vkCreateImageView(device, &view, NULL, &images[i].view) == VK_SUCCESS);
    }

    const VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    };
    VkSampler sampler;
    assert(vkCreateSampler(device, &sci, NULL, &sampler) == VK_SUCCESS);
    VkDescriptorSetLayoutBinding bindings[4];
    for (uint32_t i = 0; i < 4; ++i)
        bindings[i] = (VkDescriptorSetLayoutBinding){
            .binding = i, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
            .descriptorType = i == 3 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        };
    const VkDescriptorSetLayoutCreateInfo slci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                  .bindingCount = 4, .pBindings = bindings};
    VkDescriptorSetLayout setLayout;
    assert(vkCreateDescriptorSetLayout(device, &slci, NULL, &setLayout) == VK_SUCCESS);
    const VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(garnet_afmf_interp_pc_t)};
    const VkPipelineLayoutCreateInfo plci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                             .setLayoutCount = 1, .pSetLayouts = &setLayout,
                                             .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
    VkPipelineLayout pipelineLayout;
    assert(vkCreatePipelineLayout(device, &plci, NULL, &pipelineLayout) == VK_SUCCESS);
    const VkShaderModuleCreateInfo mci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                          .codeSize = garnet_afmf_interpolate_spv_size,
                                          .pCode = garnet_afmf_interpolate_spv};
    VkShaderModule module;
    assert(vkCreateShaderModule(device, &mci, NULL, &module) == VK_SUCCESS);
    const VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = pipelineLayout,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .module = module, .pName = "main"},
    };
    VkPipeline pipeline;
    assert(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, NULL, &pipeline) == VK_SUCCESS);
    const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3},
                                          {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
    const VkDescriptorPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1,
                                            .poolSizeCount = 2, .pPoolSizes = sizes};
    VkDescriptorPool pool;
    assert(vkCreateDescriptorPool(device, &pci, NULL, &pool) == VK_SUCCESS);
    const VkDescriptorSetAllocateInfo sai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                             .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &setLayout};
    VkDescriptorSet set;
    assert(vkAllocateDescriptorSets(device, &sai, &set) == VK_SUCCESS);
    for (uint32_t i = 0; i < 4; ++i) {
        const VkDescriptorImageInfo image = {sampler, images[i].view, VK_IMAGE_LAYOUT_GENERAL};
        const VkWriteDescriptorSet write = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = i, .descriptorCount = 1,
            .descriptorType = bindings[i].descriptorType, .pImageInfo = &image,
        };
        vkUpdateDescriptorSets(device, 1, &write, 0, NULL);
    }
    const VkCommandPoolCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                         .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    VkCommandPool commandPool;
    assert(vkCreateCommandPool(device, &cpi, NULL, &commandPool) == VK_SUCCESS);
    const VkCommandBufferAllocateInfo cbai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                              .commandPool = commandPool, .commandBufferCount = 1};
    VkCommandBuffer commands;
    assert(vkAllocateCommandBuffers(device, &cbai, &commands) == VK_SUCCESS);

    bool initialized = false;
    for (int pan = 4; pan <= 8; pan += 4) {
        /* The content moves left by pan output pixels: curr(x) = prev(x + pan), so the luma vector is pan / 2. */
        for (int y = 0; y < PAN_H; ++y) {
            for (int x = 0; x < PAN_W; ++x) {
                for (int c = 0; c < 4; ++c) {
                    images[0].map[y * images[0].pitch + x * 4 + c] = (uint8_t)pan_texel(x);
                    images[1].map[y * images[1].pitch + x * 4 + c] = (uint8_t)pan_texel(x + pan);
                }
            }
        }
        for (int y = 0; y < PAN_H / 8; ++y) {
            float *row = (float *)(void *)(images[2].map + y * images[2].pitch);
            for (int x = 0; x < PAN_W / 8; ++x) {
                row[x * 4] = (float)pan / 2.0f;
                row[x * 4 + 1] = 0.0f;
                row[x * 4 + 2] = 1.0f;
                row[x * 4 + 3] = 0.0f;
            }
        }
        const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        assert(vkBeginCommandBuffer(commands, &begin) == VK_SUCCESS);
        VkImageMemoryBarrier barriers[4];
        for (int i = 0; i < 4; ++i)
            barriers[i] = (VkImageMemoryBarrier){
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                .oldLayout = initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_PREINITIALIZED,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = images[i].image,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
            };
        vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0,
                             NULL, 4, barriers);
        const garnet_afmf_interp_pc_t push = {PAN_W, PAN_H, 1.0f / PAN_W, 1.0f / PAN_H, 0.3f, 0.0f};
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &set, 0, NULL);
        vkCmdPushConstants(commands, pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
        vkCmdDispatch(commands, PAN_W / 8, PAN_H / 8, 1);
        const VkMemoryBarrier readback = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                          .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                                          .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                             &readback, 0, NULL, 0, NULL);
        assert(vkEndCommandBuffer(commands) == VK_SUCCESS);
        const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                                     .pCommandBuffers = &commands};
        assert(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS);
        assert(vkQueueWaitIdle(queue) == VK_SUCCESS);
        initialized = true;

        float worst = 0.0f;
        for (int y = 0; y < PAN_H; ++y) {
            for (int x = 8; x < PAN_W - 8; ++x) {
                const float error = fabsf((float)images[3].map[y * images[3].pitch + x * 4] - pan_texel(x + pan / 2));
                if (error > worst) worst = error;
            }
        }
        printf("interpolation pan %d px: worst error %.0f/255\n", pan, worst);
        assert(worst <= 1.0f);
    }

    vkDestroyCommandPool(device, commandPool, NULL);
    vkDestroyDescriptorPool(device, pool, NULL);
    vkDestroyPipeline(device, pipeline, NULL);
    vkDestroyShaderModule(device, module, NULL);
    vkDestroyPipelineLayout(device, pipelineLayout, NULL);
    vkDestroyDescriptorSetLayout(device, setLayout, NULL);
    vkDestroySampler(device, sampler, NULL);
    for (int i = 0; i < 4; ++i) {
        vkDestroyImageView(device, images[i].view, NULL);
        vkDestroyImage(device, images[i].image, NULL);
        vkFreeMemory(device, images[i].memory, NULL);
    }
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    puts("PASS: interpolated pan matches the middle frame");
}

int main(int argc, char **argv) {
    assert(argc == 2);
    assert(sizeof(garnet_afmf_gpu_stats_t) == 20u);
    assert(sizeof(garnet_afmf_downscale_pc_t) == 16u);
    assert(sizeof(garnet_afmf_confidence_pc_t) == 24u);
    assert(sizeof(garnet_afmf_interp_pc_t) == 24u);

    dump_spv(argv[1], "afmf_downscale", garnet_afmf_downscale_spv, garnet_afmf_downscale_spv_size);
    dump_spv(argv[1], "afmf_confidence_sad", garnet_afmf_confidence_sad_spv, garnet_afmf_confidence_sad_spv_size);
    dump_spv(argv[1], "afmf_interpolate", garnet_afmf_interpolate_spv, garnet_afmf_interpolate_spv_size);
    puts("PASS: AFMF embedded SPIR-V headers verified and exported for spirv-val");
    test_interpolate_pan();
    return 0;
}
