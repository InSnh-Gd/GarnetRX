#define _POSIX_C_SOURCE 200809L
#include "garnet_cl_probe_pure.h"
#include "garnet_cl_vk.h"

#include <dlfcn.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#endif

#ifndef RTLD_LOCAL
#define RTLD_LOCAL 0
#endif
#ifndef RTLD_NODELETE
#define RTLD_NODELETE 0
#endif

uint64_t garnet_cl_monotonic_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static const char *vendor_name_from_id(uint32_t vendor_id) {
    switch (vendor_id) {
        case 0x1002u:
            return "Advanced Micro Devices, Inc.";
        case 0x10DEu:
            return "NVIDIA Corporation";
        case 0x8086u:
            return "Intel Corporation";
        case 0x106Bu:
            return "Apple Inc.";
        default:
            return "Garnet Vulkan Compute";
    }
}

static void append_ext(char *dst, size_t cap, const char *ext) {
    const size_t cur = strlen(dst);
    const size_t elen = strlen(ext);
    const size_t sep = (cur > 0u) ? 1u : 0u;
    if (cur + sep + elen + 1u > cap) return;
    if (sep) dst[cur] = ' ';
    memcpy(dst + cur + sep, ext, elen + 1u);
}

static bool has_vk_ext(const VkExtensionProperties *exts, uint32_t count, const char *name) {
    for (uint32_t i = 0u; i < count; ++i) {
        if (strcmp(exts[i].extensionName, name) == 0) return true;
    }
    return false;
}

static uint32_t find_memory_type(const VkPhysicalDeviceMemoryProperties *props, uint32_t type_bits,
                                 VkMemoryPropertyFlags required) {
    for (uint32_t i = 0u; i < props->memoryTypeCount; ++i) {
        if ((type_bits & (1u << i)) != 0u && (props->memoryTypes[i].propertyFlags & required) == required) {
            return i;
        }
    }
    return UINT32_MAX;
}

static void *open_vk_icd_library(void) {
#ifdef __APPLE__
    const bool is_apple = true;
#else
    const bool is_apple = false;
#endif
    char candidates[GARNET_CL_PROBE_MAX_CANDIDATES][GARNET_CL_PROBE_PATH_MAX];
    const size_t n = garnet_cl_vk_collect_icd_candidates(
        is_apple,
        getenv("GARNET_OPENCL_VK_ICD"),
        getenv("GARNET_VK_ICD"),
        getenv("VK_ICD_FILENAMES"),
        getenv("DYLD_LIBRARY_PATH"),
        candidates,
        GARNET_CL_PROBE_MAX_CANDIDATES);

    for (size_t i = 0u; i < n; ++i) {
        /* Pin Mesa/RADV in-process with RTLD_NODELETE so process exit never unloads its global state. */
        void *h = dlopen(candidates[i], RTLD_LAZY | RTLD_LOCAL | RTLD_NODELETE);
        if (h) return h;
    }
    return NULL;
}

#ifdef __APPLE__
static uint32_t read_cf_u32_clock(CFTypeRef ref) {
    if (!ref || CFGetTypeID(ref) != CFNumberGetTypeID()) return 0u;
    int64_t val = 0;
    if (!CFNumberGetValue((CFNumberRef)ref, kCFNumberSInt64Type, &val)) return 0u;
    if (val <= 0 || val > 100000) return 0u;
    return (uint32_t)val;
}

static uint32_t probe_macos_service_clock_mhz(const char *service_name) {
    CFMutableDictionaryRef match = IOServiceMatching(service_name);
    if (!match) return 0u;
    io_service_t svc = IOServiceGetMatchingService(0, match);
    if (!svc) return 0u;

    uint32_t mhz = 0u;
    static const CFStringRef direct_keys[] = {
        CFSTR("Garnet,MaxGfxClkMHz"),
        CFSTR("Garnet,GfxClkMaxMHz"),
    };
    for (size_t i = 0u; i < sizeof(direct_keys) / sizeof(direct_keys[0]) && mhz == 0u; ++i) {
        CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, direct_keys[i], kCFAllocatorDefault, 0);
        if (prop) {
            mhz = read_cf_u32_clock(prop);
            CFRelease(prop);
        }
    }
    if (mhz == 0u) {
        CFTypeRef perf = IORegistryEntryCreateCFProperty(svc, CFSTR("PerformanceStatistics"),
                                                         kCFAllocatorDefault, 0);
        if (perf) {
            if (CFGetTypeID(perf) == CFDictionaryGetTypeID()) {
                CFTypeRef max_clk = CFDictionaryGetValue((CFDictionaryRef)perf, CFSTR("Max Core Clock(MHz)"));
                mhz = read_cf_u32_clock(max_clk);
                if (mhz == 0u) {
                    /* Ignore 0/idle instantaneous clocks (e.g. GFXOFF) so max clock falls back cleanly. */
                    CFTypeRef clk = CFDictionaryGetValue((CFDictionaryRef)perf, CFSTR("Core Clock(MHz)"));
                    const uint32_t inst_mhz = read_cf_u32_clock(clk);
                    if (inst_mhz >= 500u) mhz = inst_mhz;
                }
            }
            CFRelease(perf);
        }
    }
    IOObjectRelease(svc);
    return mhz;
}
#endif

static uint32_t probe_platform_max_clock_mhz(const VkPhysicalDevicePCIBusInfoPropertiesEXT *pci_info,
                                             bool has_pci_info) {
#ifdef __linux__
    if (has_pci_info && pci_info) {
        char path[256];
        const int n = snprintf(path, sizeof(path),
                               "/sys/bus/pci/devices/%04x:%02x:%02x.%u/pp_dpm_sclk",
                               pci_info->pciDomain, pci_info->pciBus,
                               pci_info->pciDevice, pci_info->pciFunction);
        if (n > 0 && (size_t)n < sizeof(path)) {
            FILE *fp = fopen(path, "rb");
            if (fp) {
                char buf[1024];
                const size_t nr = fread(buf, 1u, sizeof(buf) - 1u, fp);
                fclose(fp);
                buf[nr] = '\0';
                const uint32_t mhz = garnet_cl_parse_dpm_sclk_mhz(buf);
                if (mhz > 0u) return mhz;
            }
        }
    }
#elif defined(__APPLE__)
    (void)pci_info;
    (void)has_pci_info;
    uint32_t mhz = probe_macos_service_clock_mhz("GarnetDriver");
    if (mhz > 0u) return mhz;
    mhz = probe_macos_service_clock_mhz("GarnetAccelerator");
    if (mhz > 0u) return mhz;
#else
    (void)pci_info;
    (void)has_pci_info;
#endif
    return 0u;
}

static bool load_device_functions(garnet_vk_instance *vk, garnet_vk_device *dev) {
    PFN_vkGetDeviceProcAddr gda = vk->disp.get_device_proc_addr;
    if (!gda || !dev->device) return false;

#define LOAD_DEV(field, sym)                                                     \
    do {                                                                         \
        dev->fn.field = (PFN_##sym)gda(dev->device, #sym);                       \
        if (!dev->fn.field) return false;                                        \
    } while (0)

#define LOAD_DEV_OPT(field, sym)                                                 \
    do {                                                                         \
        dev->fn.field = (PFN_##sym)gda(dev->device, #sym);                       \
    } while (0)

    LOAD_DEV(destroy_device, vkDestroyDevice);
    LOAD_DEV(get_device_queue, vkGetDeviceQueue);
    LOAD_DEV(queue_submit, vkQueueSubmit);
    LOAD_DEV(queue_wait_idle, vkQueueWaitIdle);
    LOAD_DEV(device_wait_idle, vkDeviceWaitIdle);
    LOAD_DEV(create_command_pool, vkCreateCommandPool);
    LOAD_DEV(destroy_command_pool, vkDestroyCommandPool);
    LOAD_DEV(allocate_command_buffers, vkAllocateCommandBuffers);
    LOAD_DEV(free_command_buffers, vkFreeCommandBuffers);
    LOAD_DEV(begin_command_buffer, vkBeginCommandBuffer);
    LOAD_DEV(end_command_buffer, vkEndCommandBuffer);
    LOAD_DEV(create_fence, vkCreateFence);
    LOAD_DEV(destroy_fence, vkDestroyFence);
    LOAD_DEV(wait_for_fences, vkWaitForFences);
    LOAD_DEV(create_buffer, vkCreateBuffer);
    LOAD_DEV(destroy_buffer, vkDestroyBuffer);
    LOAD_DEV(get_buffer_memory_requirements, vkGetBufferMemoryRequirements);
    LOAD_DEV(bind_buffer_memory, vkBindBufferMemory);
    LOAD_DEV(create_image, vkCreateImage);
    LOAD_DEV(destroy_image, vkDestroyImage);
    LOAD_DEV(get_image_memory_requirements, vkGetImageMemoryRequirements);
    LOAD_DEV(bind_image_memory, vkBindImageMemory);
    LOAD_DEV(create_image_view, vkCreateImageView);
    LOAD_DEV(destroy_image_view, vkDestroyImageView);
    LOAD_DEV(create_sampler, vkCreateSampler);
    LOAD_DEV(destroy_sampler, vkDestroySampler);
    LOAD_DEV(allocate_memory, vkAllocateMemory);
    LOAD_DEV(free_memory, vkFreeMemory);
    LOAD_DEV(map_memory, vkMapMemory);
    LOAD_DEV(unmap_memory, vkUnmapMemory);
    LOAD_DEV(create_shader_module, vkCreateShaderModule);
    LOAD_DEV(destroy_shader_module, vkDestroyShaderModule);
    LOAD_DEV(create_descriptor_set_layout, vkCreateDescriptorSetLayout);
    LOAD_DEV(destroy_descriptor_set_layout, vkDestroyDescriptorSetLayout);
    LOAD_DEV(create_pipeline_layout, vkCreatePipelineLayout);
    LOAD_DEV(destroy_pipeline_layout, vkDestroyPipelineLayout);
    LOAD_DEV(create_descriptor_pool, vkCreateDescriptorPool);
    LOAD_DEV(destroy_descriptor_pool, vkDestroyDescriptorPool);
    LOAD_DEV(allocate_descriptor_sets, vkAllocateDescriptorSets);
    LOAD_DEV(free_descriptor_sets, vkFreeDescriptorSets);
    LOAD_DEV(update_descriptor_sets, vkUpdateDescriptorSets);
    LOAD_DEV(create_compute_pipelines, vkCreateComputePipelines);
    LOAD_DEV(destroy_pipeline, vkDestroyPipeline);
    LOAD_DEV(cmd_bind_pipeline, vkCmdBindPipeline);
    LOAD_DEV(cmd_bind_descriptor_sets, vkCmdBindDescriptorSets);
    LOAD_DEV(cmd_push_constants, vkCmdPushConstants);
    LOAD_DEV(cmd_dispatch, vkCmdDispatch);
    LOAD_DEV(cmd_copy_buffer, vkCmdCopyBuffer);
    LOAD_DEV(cmd_fill_buffer, vkCmdFillBuffer);
    LOAD_DEV(cmd_copy_buffer_to_image, vkCmdCopyBufferToImage);
    LOAD_DEV(cmd_copy_image_to_buffer, vkCmdCopyImageToBuffer);
    LOAD_DEV(cmd_copy_image, vkCmdCopyImage);
    LOAD_DEV(cmd_pipeline_barrier, vkCmdPipelineBarrier);

    LOAD_DEV_OPT(create_query_pool, vkCreateQueryPool);
    LOAD_DEV_OPT(destroy_query_pool, vkDestroyQueryPool);
    LOAD_DEV_OPT(get_query_pool_results, vkGetQueryPoolResults);
    LOAD_DEV_OPT(cmd_reset_query_pool, vkCmdResetQueryPool);
    LOAD_DEV_OPT(cmd_write_timestamp, vkCmdWriteTimestamp);

#undef LOAD_DEV
#undef LOAD_DEV_OPT
    return true;
}

static void allow_capability(garnet_vk_device *dev, VkBool32 have, uint32_t capability) {
    const uint32_t max = (uint32_t)(sizeof(dev->spirv_caps) / sizeof(dev->spirv_caps[0]));
    if (have && dev->spirv_cap_count < max) dev->spirv_caps[dev->spirv_cap_count++] = capability;
}

static bool init_physical_device(garnet_vk_instance *vk, VkPhysicalDevice phys, garnet_vk_device *dev) {
    memset(dev, 0, sizeof(*dev));
    dev->physical = phys;

    uint32_t qf_count = 0u;
    vk->disp.get_physical_device_queue_family_properties(phys, &qf_count, NULL);
    if (qf_count == 0u) return false;
    VkQueueFamilyProperties *qfs = (VkQueueFamilyProperties *)calloc(qf_count, sizeof(*qfs));
    if (!qfs) return false;
    vk->disp.get_physical_device_queue_family_properties(phys, &qf_count, qfs);

    uint32_t compute_family = UINT32_MAX;
    /* Prefer dedicated compute queue, fallback to any compute-capable queue */
    for (uint32_t i = 0u; i < qf_count; ++i) {
        if (qfs[i].queueCount > 0u && (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0u &&
            (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0u) {
            compute_family = i;
            break;
        }
    }
    if (compute_family == UINT32_MAX) {
        for (uint32_t i = 0u; i < qf_count; ++i) {
            if (qfs[i].queueCount > 0u && (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0u) {
                compute_family = i;
                break;
            }
        }
    }
    if (compute_family == UINT32_MAX) {
        free(qfs);
        return false;
    }
    dev->compute_family = compute_family;
    dev->timestamp_valid_bits = qfs[compute_family].timestampValidBits;
    free(qfs);

    uint32_t ext_count = 0u;
    VkExtensionProperties *exts = NULL;
    if (vk->disp.enumerate_device_extension_properties &&
        vk->disp.enumerate_device_extension_properties(phys, NULL, &ext_count, NULL) == VK_SUCCESS && ext_count > 0u) {
        exts = (VkExtensionProperties *)calloc(ext_count, sizeof(*exts));
        if (exts) {
            if (vk->disp.enumerate_device_extension_properties(phys, NULL, &ext_count, exts) != VK_SUCCESS) {
                free(exts);
                exts = NULL;
                ext_count = 0u;
            }
        }
    }

    const bool has_amd_core_props =
        exts && has_vk_ext(exts, ext_count, VK_AMD_SHADER_CORE_PROPERTIES_EXTENSION_NAME);
    const bool has_amd_core_props2 =
        exts && has_vk_ext(exts, ext_count, VK_AMD_SHADER_CORE_PROPERTIES_2_EXTENSION_NAME);
    const bool has_pci_bus_info =
        exts && has_vk_ext(exts, ext_count, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME);

    VkPhysicalDeviceProperties base_props;
    memset(&base_props, 0, sizeof(base_props));
    VkPhysicalDeviceSubgroupProperties subgroup_props;
    memset(&subgroup_props, 0, sizeof(subgroup_props));
    subgroup_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;

    VkPhysicalDeviceMaintenance3Properties maint3_props;
    memset(&maint3_props, 0, sizeof(maint3_props));
    maint3_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES;
    subgroup_props.pNext = &maint3_props;

    VkPhysicalDeviceShaderCorePropertiesAMD amd_core_props;
    memset(&amd_core_props, 0, sizeof(amd_core_props));
    amd_core_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CORE_PROPERTIES_AMD;

    VkPhysicalDeviceShaderCoreProperties2AMD amd_core_props2;
    memset(&amd_core_props2, 0, sizeof(amd_core_props2));
    amd_core_props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CORE_PROPERTIES_2_AMD;

    VkPhysicalDevicePCIBusInfoPropertiesEXT pci_bus_props;
    memset(&pci_bus_props, 0, sizeof(pci_bus_props));
    pci_bus_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT;

    void **tail_next = &maint3_props.pNext;
    if (has_amd_core_props) {
        *tail_next = &amd_core_props;
        tail_next = &amd_core_props.pNext;
    }
    if (has_amd_core_props2) {
        *tail_next = &amd_core_props2;
        tail_next = &amd_core_props2.pNext;
    }
    if (has_pci_bus_info) {
        *tail_next = &pci_bus_props;
    }

    if (vk->disp.get_physical_device_properties2) {
        VkPhysicalDeviceProperties2 props2;
        memset(&props2, 0, sizeof(props2));
        props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props2.pNext = &subgroup_props;
        vk->disp.get_physical_device_properties2(phys, &props2);
        base_props = props2.properties;
    } else {
        vk->disp.get_physical_device_properties(phys, &base_props);
    }

    VkPhysicalDeviceFeatures base_feats;
    memset(&base_feats, 0, sizeof(base_feats));
    VkPhysicalDeviceVulkan12Features feat12;
    memset(&feat12, 0, sizeof(feat12));
    feat12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    VkPhysicalDeviceVulkan11Features feat11;
    memset(&feat11, 0, sizeof(feat11));
    feat11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    VkPhysicalDeviceShaderAtomicInt64Features atomic64;
    memset(&atomic64, 0, sizeof(atomic64));
    atomic64.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES;

    if (vk->disp.get_physical_device_features2) {
        VkPhysicalDeviceFeatures2 feats2;
        memset(&feats2, 0, sizeof(feats2));
        feats2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        if (base_props.apiVersion >= VK_API_VERSION_1_2) {
            feats2.pNext = &feat12;
            feat12.pNext = &feat11; /* the 1.1 feature block exists from 1.2 on */
        } else {
            feats2.pNext = &atomic64;
        }
        vk->disp.get_physical_device_features2(phys, &feats2);
        base_feats = feats2.features;
    } else if (vk->disp.get_physical_device_features) {
        vk->disp.get_physical_device_features(phys, &base_feats);
    }

    vk->disp.get_physical_device_memory_properties(phys, &dev->mem_props);
    free(exts);

    snprintf(dev->device_name, sizeof(dev->device_name), "%s",
             base_props.deviceName[0] ? base_props.deviceName : "Garnet Vulkan Compute Device");
    dev->vendor_id = base_props.vendorID;
    snprintf(dev->vendor_name, sizeof(dev->vendor_name), "%s", vendor_name_from_id(base_props.vendorID));
    dev->api_version = base_props.apiVersion;
    snprintf(dev->driver_version, sizeof(dev->driver_version), "Garnet OpenCL 3.0 (Vulkan %u.%u.%u)",
             VK_API_VERSION_MAJOR(base_props.apiVersion), VK_API_VERSION_MINOR(base_props.apiVersion),
             VK_API_VERSION_PATCH(base_props.apiVersion));

    dev->timestamp_period_ns = base_props.limits.timestampPeriod > 0.0f ? base_props.limits.timestampPeriod : 1.0f;
    dev->subgroup_size = subgroup_props.subgroupSize > 0u ? subgroup_props.subgroupSize : 32u;
    dev->has_subgroups = (subgroup_props.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT) != 0u &&
                         subgroup_props.subgroupSize > 0u;

    /* Prefer activeComputeUnitCount from shader_core_properties2 (accurate on harvested SKUs). */
    if (has_amd_core_props2 && amd_core_props2.activeComputeUnitCount > 0u) {
        dev->compute_units = amd_core_props2.activeComputeUnitCount;
    } else if (has_amd_core_props && amd_core_props.shaderEngineCount > 0u &&
               amd_core_props.shaderArraysPerEngineCount > 0u &&
               amd_core_props.computeUnitsPerShaderArray > 0u) {
        dev->compute_units = amd_core_props.shaderEngineCount * amd_core_props.shaderArraysPerEngineCount *
                             amd_core_props.computeUnitsPerShaderArray;
    } else {
        const uint32_t inv = base_props.limits.maxComputeWorkGroupInvocations;
        const uint32_t est = (inv >= dev->subgroup_size && dev->subgroup_size > 0u) ? (inv / dev->subgroup_size) : 16u;
        dev->compute_units = est > 0u ? est : 1u;
    }
    const uint32_t platform_mhz = probe_platform_max_clock_mhz(&pci_bus_props, has_pci_bus_info);
    dev->max_clock_mhz = garnet_cl_derive_max_clock_mhz(
        getenv("GARNET_OPENCL_MAX_CLOCK_MHZ"), platform_mhz, dev->timestamp_period_ns);

    dev->max_work_group_size =
        base_props.limits.maxComputeWorkGroupInvocations > 0u ? base_props.limits.maxComputeWorkGroupInvocations : 256u;
    for (int i = 0; i < 3; ++i) {
        dev->max_work_group_count[i] = base_props.limits.maxComputeWorkGroupCount[i] > 0u
                                           ? base_props.limits.maxComputeWorkGroupCount[i]
                                           : 65535u;
        dev->max_work_item_sizes[i] =
            base_props.limits.maxComputeWorkGroupSize[i] > 0u ? base_props.limits.maxComputeWorkGroupSize[i] : 256u;
    }
    dev->local_mem_size =
        base_props.limits.maxComputeSharedMemorySize > 0u ? base_props.limits.maxComputeSharedMemorySize : 32768u;
    dev->max_push_constant_size =
        base_props.limits.maxPushConstantsSize > 0u ? base_props.limits.maxPushConstantsSize : 128u;
    dev->max_constant_buf_size =
        base_props.limits.maxUniformBufferRange > 0u ? base_props.limits.maxUniformBufferRange : 65536u;

    uint64_t device_local_bytes = 0u;
    uint64_t total_heap_bytes = 0u;
    bool all_host_visible = (dev->mem_props.memoryTypeCount > 0u);
    for (uint32_t i = 0u; i < dev->mem_props.memoryHeapCount; ++i) {
        total_heap_bytes += dev->mem_props.memoryHeaps[i].size;
        if ((dev->mem_props.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0u) {
            device_local_bytes += dev->mem_props.memoryHeaps[i].size;
        }
    }
    for (uint32_t i = 0u; i < dev->mem_props.memoryTypeCount; ++i) {
        if ((dev->mem_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0u &&
            (dev->mem_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == 0u) {
            all_host_visible = false;
        }
    }
    dev->global_mem_size = device_local_bytes > 0u ? device_local_bytes : total_heap_bytes;
    if (dev->global_mem_size == 0u) dev->global_mem_size = 256ull * 1024ull * 1024ull;

    uint64_t max_alloc = maint3_props.maxMemoryAllocationSize;
    if (max_alloc == 0u || max_alloc > dev->global_mem_size) {
        max_alloc = dev->global_mem_size;
    }
    if (base_props.limits.maxStorageBufferRange > 0u && base_props.limits.maxStorageBufferRange < max_alloc &&
        maint3_props.maxMemoryAllocationSize == 0u) {
        max_alloc = base_props.limits.maxStorageBufferRange;
    }
    /* a buffer has to be addressable with the 32-bit size_t of the compiled kernels */
    dev->max_mem_alloc_size = max_alloc > UINT32_MAX ? UINT32_MAX : max_alloc;
    dev->unified_memory = all_host_visible;

    uint64_t align_bytes = base_props.limits.minStorageBufferOffsetAlignment;
    if (align_bytes < 128u) align_bytes = 128u;
    dev->mem_base_addr_align_bits = (uint32_t)(align_bytes * 8u);
    dev->max_image2d_dim =
        base_props.limits.maxImageDimension2D > 0u ? base_props.limits.maxImageDimension2D : 8192u;
    dev->max_image3d_dim =
        base_props.limits.maxImageDimension3D > 0u ? base_props.limits.maxImageDimension3D : 2048u;
    dev->max_image_array_layers =
        base_props.limits.maxImageArrayLayers > 0u ? base_props.limits.maxImageArrayLayers : 256u;

    dev->has_fp16 = (feat12.shaderFloat16 == VK_TRUE);
    dev->has_fp64 = (base_feats.shaderFloat64 == VK_TRUE);
    dev->has_int64 = (base_feats.shaderInt64 == VK_TRUE);
    dev->has_int64_atomics =
        dev->has_int64 && (feat12.shaderBufferInt64Atomics == VK_TRUE || atomic64.shaderBufferInt64Atomics == VK_TRUE);

    dev->extensions_str[0] = '\0';
    append_ext(dev->extensions_str, sizeof(dev->extensions_str), "cl_khr_icd");
    append_ext(dev->extensions_str, sizeof(dev->extensions_str), "cl_khr_il_program");
    append_ext(dev->extensions_str, sizeof(dev->extensions_str), "cl_khr_byte_addressable_store");
    append_ext(dev->extensions_str, sizeof(dev->extensions_str), "cl_khr_global_int32_base_atomics");
    append_ext(dev->extensions_str, sizeof(dev->extensions_str), "cl_khr_global_int32_extended_atomics");
    append_ext(dev->extensions_str, sizeof(dev->extensions_str), "cl_khr_local_int32_base_atomics");
    append_ext(dev->extensions_str, sizeof(dev->extensions_str), "cl_khr_local_int32_extended_atomics");
    if (dev->has_fp16) append_ext(dev->extensions_str, sizeof(dev->extensions_str), "cl_khr_fp16");
    if (dev->has_fp64) append_ext(dev->extensions_str, sizeof(dev->extensions_str), "cl_khr_fp64");
    if (dev->has_int64_atomics) {
        append_ext(dev->extensions_str, sizeof(dev->extensions_str), "cl_khr_int64_base_atomics");
        append_ext(dev->extensions_str, sizeof(dev->extensions_str), "cl_khr_int64_extended_atomics");
    }
    if (dev->has_subgroups) append_ext(dev->extensions_str, sizeof(dev->extensions_str), "cl_khr_subgroups");

    /* Create logical Vulkan compute device */
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci;
    memset(&qci, 0, sizeof(qci));
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = dev->compute_family;
    qci.queueCount = 1u;
    qci.pQueuePriorities = &priority;

    VkPhysicalDeviceFeatures enabled_base;
    memset(&enabled_base, 0, sizeof(enabled_base));
    enabled_base.shaderInt64 = base_feats.shaderInt64;
    enabled_base.shaderFloat64 = base_feats.shaderFloat64;

    VkPhysicalDeviceVulkan12Features enabled12;
    memset(&enabled12, 0, sizeof(enabled12));
    enabled12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    enabled12.shaderFloat16 = feat12.shaderFloat16;
    enabled12.shaderBufferInt64Atomics = feat12.shaderBufferInt64Atomics;
    enabled12.shaderSharedInt64Atomics = feat12.shaderSharedInt64Atomics;
    /* What clspv output needs for char/short data, pointer selection, images and its memory model. */
    enabled_base.shaderInt16 = base_feats.shaderInt16;
    enabled_base.shaderStorageImageReadWithoutFormat = base_feats.shaderStorageImageReadWithoutFormat;
    enabled_base.shaderStorageImageWriteWithoutFormat = base_feats.shaderStorageImageWriteWithoutFormat;
    enabled_base.shaderStorageImageExtendedFormats = base_feats.shaderStorageImageExtendedFormats;
    enabled12.shaderInt8 = feat12.shaderInt8;
    enabled12.storageBuffer8BitAccess = feat12.storageBuffer8BitAccess;
    enabled12.uniformAndStorageBuffer8BitAccess = feat12.uniformAndStorageBuffer8BitAccess;
    enabled12.storagePushConstant8 = feat12.storagePushConstant8;
    enabled12.vulkanMemoryModel = feat12.vulkanMemoryModel;
    enabled12.vulkanMemoryModelDeviceScope = feat12.vulkanMemoryModelDeviceScope;
    enabled12.descriptorIndexing = feat12.descriptorIndexing;
    enabled12.shaderUniformBufferArrayNonUniformIndexing = feat12.shaderUniformBufferArrayNonUniformIndexing;
    enabled12.shaderSampledImageArrayNonUniformIndexing = feat12.shaderSampledImageArrayNonUniformIndexing;
    enabled12.shaderStorageBufferArrayNonUniformIndexing = feat12.shaderStorageBufferArrayNonUniformIndexing;
    enabled12.shaderStorageImageArrayNonUniformIndexing = feat12.shaderStorageImageArrayNonUniformIndexing;
    VkPhysicalDeviceVulkan11Features enabled11;
    memset(&enabled11, 0, sizeof(enabled11));
    enabled11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    enabled11.storageBuffer16BitAccess = feat11.storageBuffer16BitAccess;
    enabled11.uniformAndStorageBuffer16BitAccess = feat11.uniformAndStorageBuffer16BitAccess;
    enabled11.storagePushConstant16 = feat11.storagePushConstant16;
    enabled11.variablePointers = feat11.variablePointers;
    enabled11.variablePointersStorageBuffer = feat11.variablePointersStorageBuffer;
    enabled12.pNext = &enabled11;

    /* SPIR-V capability numbers. Anything not listed here is refused at build time. */
    const uint32_t always[] = {
        0u /* Matrix */,         1u /* Shader */,         43u /* Sampled1D */,     44u /* Image1D */,
        46u /* SampledBuffer */, 47u /* ImageBuffer */,   50u /* ImageQuery */,
        /* float controls are device properties, not features; they are not checked per width */
        4464u, 4465u, 4466u, 4467u, 4468u,
    };
    for (size_t i = 0u; i < sizeof(always) / sizeof(always[0]); ++i) allow_capability(dev, VK_TRUE, always[i]);
    allow_capability(dev, enabled12.shaderFloat16, 9u);
    allow_capability(dev, enabled_base.shaderFloat64, 10u);
    allow_capability(dev, enabled_base.shaderInt64, 11u);
    allow_capability(dev, enabled12.shaderBufferInt64Atomics || enabled12.shaderSharedInt64Atomics, 12u);
    allow_capability(dev, enabled_base.shaderInt16, 22u);
    allow_capability(dev, enabled12.shaderInt8, 39u);
    allow_capability(dev, enabled_base.shaderStorageImageExtendedFormats, 49u);
    allow_capability(dev, enabled_base.shaderStorageImageReadWithoutFormat, 55u);
    allow_capability(dev, enabled_base.shaderStorageImageWriteWithoutFormat, 56u);
    const VkSubgroupFeatureFlags subgroup_ops =
        (subgroup_props.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT) != 0u ? subgroup_props.supportedOperations : 0u;
    static const VkSubgroupFeatureFlagBits subgroup_bits[] = {
        VK_SUBGROUP_FEATURE_BASIC_BIT,     VK_SUBGROUP_FEATURE_VOTE_BIT,
        VK_SUBGROUP_FEATURE_ARITHMETIC_BIT, VK_SUBGROUP_FEATURE_BALLOT_BIT,
        VK_SUBGROUP_FEATURE_SHUFFLE_BIT,   VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT,
        VK_SUBGROUP_FEATURE_CLUSTERED_BIT, VK_SUBGROUP_FEATURE_QUAD_BIT,
    };
    for (uint32_t i = 0u; i < 8u; ++i) { /* GroupNonUniform* are 61..68 in the same order */
        allow_capability(dev, (subgroup_ops & (VkSubgroupFeatureFlags)subgroup_bits[i]) != 0u, 61u + i);
    }
    if (base_props.apiVersion >= VK_API_VERSION_1_2) { /* without it none of these was enabled */
        allow_capability(dev, enabled11.storageBuffer16BitAccess, 4433u);
        allow_capability(dev, enabled11.uniformAndStorageBuffer16BitAccess, 4434u);
        allow_capability(dev, enabled11.storagePushConstant16, 4435u);
        allow_capability(dev, enabled11.variablePointersStorageBuffer, 4441u);
        allow_capability(dev, enabled11.variablePointers, 4442u);
        allow_capability(dev, enabled12.storageBuffer8BitAccess, 4448u);
        allow_capability(dev, enabled12.uniformAndStorageBuffer8BitAccess, 4449u);
        allow_capability(dev, enabled12.storagePushConstant8, 4450u);
        allow_capability(dev, enabled12.descriptorIndexing, 5301u);
        allow_capability(dev, enabled12.vulkanMemoryModel, 5345u);
        allow_capability(dev, enabled12.vulkanMemoryModelDeviceScope, 5346u);
    }

    VkDeviceCreateInfo dci;
    memset(&dci, 0, sizeof(dci));
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1u;
    dci.pQueueCreateInfos = &qci;
    dci.pEnabledFeatures = &enabled_base;
    if (base_props.apiVersion >= VK_API_VERSION_1_2) {
        dci.pNext = &enabled12;
    }

    if (vk->disp.create_device(phys, &dci, NULL, &dev->device) != VK_SUCCESS) {
        return false;
    }
    if (!load_device_functions(vk, dev)) {
        if (dev->fn.destroy_device) dev->fn.destroy_device(dev->device, NULL);
        dev->device = VK_NULL_HANDLE;
        return false;
    }

    dev->fn.get_device_queue(dev->device, dev->compute_family, 0u, &dev->compute_queue);

    VkCommandPoolCreateInfo cpci;
    memset(&cpci, 0, sizeof(cpci));
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    cpci.queueFamilyIndex = dev->compute_family;
    if (dev->fn.create_command_pool(dev->device, &cpci, NULL, &dev->command_pool) != VK_SUCCESS) {
        dev->fn.destroy_device(dev->device, NULL);
        dev->device = VK_NULL_HANDLE;
        return false;
    }

    VkDescriptorPoolSize pool_sizes[5] = {
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 256u },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 64u },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 64u },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 64u },
        { VK_DESCRIPTOR_TYPE_SAMPLER, 64u },
    };
    VkDescriptorPoolCreateInfo dpci;
    memset(&dpci, 0, sizeof(dpci));
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dpci.maxSets = 256u;
    dpci.poolSizeCount = 5u;
    dpci.pPoolSizes = pool_sizes;
    if (dev->fn.create_descriptor_pool(dev->device, &dpci, NULL, &dev->descriptor_pool) != VK_SUCCESS) {
        dev->fn.destroy_command_pool(dev->device, dev->command_pool, NULL);
        dev->fn.destroy_device(dev->device, NULL);
        dev->device = VK_NULL_HANDLE;
        return false;
    }

    pthread_mutex_init(&dev->queue_lock, NULL);
    /* On failure a dispatch with a NULL argument is refused; nothing else needs it. */
    (void)garnet_vk_buffer_create(dev, 64u, false, &dev->null_buffer);
    return true;
}

bool garnet_vk_init(garnet_vk_instance *vk) {
    if (!vk) return false;
    memset(vk, 0, sizeof(*vk));

    vk->icd_handle = open_vk_icd_library();
    if (!vk->icd_handle) return false;

    PFN_vkGetInstanceProcAddr gipa =
        (PFN_vkGetInstanceProcAddr)dlsym(vk->icd_handle, "radv_darwin_internal_get_instance_proc_addr");
    if (!gipa) {
        gipa = (PFN_vkGetInstanceProcAddr)dlsym(vk->icd_handle, "vk_icdGetInstanceProcAddr");
    }
    if (!gipa) {
        gipa = (PFN_vkGetInstanceProcAddr)dlsym(vk->icd_handle, "vkGetInstanceProcAddr");
    }
    if (!gipa) {
        /* Opened with RTLD_NODELETE to keep Mesa/RADV resident; never dlclose. */
        vk->icd_handle = NULL;
        return false;
    }

    vk->disp.get_instance_proc_addr = gipa;
    vk->disp.create_instance = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (!vk->disp.create_instance) {
        vk->icd_handle = NULL;
        return false;
    }

    static const uint32_t api_versions[] = { VK_API_VERSION_1_4, VK_API_VERSION_1_3, VK_API_VERSION_1_2,
                                             VK_API_VERSION_1_1 };
    VkResult res = VK_ERROR_INCOMPATIBLE_DRIVER;
    for (size_t i = 0u; i < sizeof(api_versions) / sizeof(api_versions[0]); ++i) {
        VkApplicationInfo app;
        memset(&app, 0, sizeof(app));
        app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app.pApplicationName = "Garnet OpenCL 3.0 ICD";
        app.applicationVersion = VK_MAKE_VERSION(0, 2, 5);
        app.pEngineName = "Garnet";
        app.engineVersion = VK_MAKE_VERSION(0, 2, 5);
        app.apiVersion = api_versions[i];

        VkInstanceCreateInfo ici;
        memset(&ici, 0, sizeof(ici));
        ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ici.pApplicationInfo = &app;

        res = vk->disp.create_instance(&ici, NULL, &vk->instance);
        if (res == VK_SUCCESS) break;
    }
    if (res != VK_SUCCESS || !vk->instance) {
        vk->icd_handle = NULL;
        return false;
    }

#define LOAD_INST(field, sym) vk->disp.field = (PFN_##sym)gipa(vk->instance, #sym)
    LOAD_INST(destroy_instance, vkDestroyInstance);
    LOAD_INST(enumerate_physical_devices, vkEnumeratePhysicalDevices);
    LOAD_INST(get_physical_device_properties, vkGetPhysicalDeviceProperties);
    LOAD_INST(get_physical_device_properties2, vkGetPhysicalDeviceProperties2);
    LOAD_INST(get_physical_device_features, vkGetPhysicalDeviceFeatures);
    LOAD_INST(get_physical_device_features2, vkGetPhysicalDeviceFeatures2);
    LOAD_INST(get_physical_device_memory_properties, vkGetPhysicalDeviceMemoryProperties);
    LOAD_INST(get_physical_device_queue_family_properties, vkGetPhysicalDeviceQueueFamilyProperties);
    LOAD_INST(enumerate_device_extension_properties, vkEnumerateDeviceExtensionProperties);
    LOAD_INST(create_device, vkCreateDevice);
    LOAD_INST(get_device_proc_addr, vkGetDeviceProcAddr);
#undef LOAD_INST

    if (!vk->disp.enumerate_physical_devices || !vk->disp.get_physical_device_properties ||
        !vk->disp.get_physical_device_memory_properties || !vk->disp.get_physical_device_queue_family_properties ||
        !vk->disp.create_device || !vk->disp.get_device_proc_addr) {
        garnet_vk_shutdown(vk);
        return false;
    }

    uint32_t phys_count = 0u;
    if (vk->disp.enumerate_physical_devices(vk->instance, &phys_count, NULL) != VK_SUCCESS || phys_count == 0u) {
        garnet_vk_shutdown(vk);
        return false;
    }
    if (phys_count > GARNET_CL_MAX_DEVICES) phys_count = GARNET_CL_MAX_DEVICES;

    VkPhysicalDevice phys[GARNET_CL_MAX_DEVICES];
    if (vk->disp.enumerate_physical_devices(vk->instance, &phys_count, phys) != VK_SUCCESS) {
        garnet_vk_shutdown(vk);
        return false;
    }

    for (uint32_t i = 0u; i < phys_count && vk->device_count < GARNET_CL_MAX_DEVICES; ++i) {
        if (init_physical_device(vk, phys[i], &vk->devices[vk->device_count])) {
            vk->device_count++;
        }
    }
    if (vk->device_count == 0u) {
        garnet_vk_shutdown(vk);
        return false;
    }

    vk->initialized = true;
    return true;
}

void garnet_vk_shutdown(garnet_vk_instance *vk) {
    if (!vk) return;
    for (uint32_t i = 0u; i < vk->device_count; ++i) {
        garnet_vk_device *dev = &vk->devices[i];
        if (dev->device) {
            if (dev->fn.device_wait_idle) dev->fn.device_wait_idle(dev->device);
            garnet_vk_buffer_destroy(dev, &dev->null_buffer);
            if (dev->descriptor_pool && dev->fn.destroy_descriptor_pool) {
                dev->fn.destroy_descriptor_pool(dev->device, dev->descriptor_pool, NULL);
            }
            if (dev->command_pool && dev->fn.destroy_command_pool) {
                dev->fn.destroy_command_pool(dev->device, dev->command_pool, NULL);
            }
            if (dev->fn.destroy_device) dev->fn.destroy_device(dev->device, NULL);
            pthread_mutex_destroy(&dev->queue_lock);
        }
    }
    if (vk->instance && vk->disp.destroy_instance) {
        vk->disp.destroy_instance(vk->instance, NULL);
    }
    /* Do not dlclose the Vulkan ICD (opened with RTLD_NODELETE to keep Mesa/RADV resident). */
    vk->icd_handle = NULL;
    memset(vk, 0, sizeof(*vk));
}

bool garnet_vk_buffer_create(garnet_vk_device *dev, uint64_t size, bool host_visible, garnet_vk_buffer *out) {
    if (!dev || !dev->device || !out || size == 0u) return false;
    memset(out, 0, sizeof(*out));

    VkBufferCreateInfo bci;
    memset(&bci, 0, sizeof(bci));
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    if (dev->fn.create_buffer(dev->device, &bci, NULL, &out->buffer) != VK_SUCCESS) {
        return false;
    }

    VkMemoryRequirements req;
    memset(&req, 0, sizeof(req));
    dev->fn.get_buffer_memory_requirements(dev->device, out->buffer, &req);

    uint32_t mem_idx = UINT32_MAX;
    if (host_visible) {
        /* A staging buffer is read back too, and only cached memory is fast to read. */
        mem_idx = find_memory_type(&dev->mem_props, req.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                       VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (mem_idx == UINT32_MAX) {
            mem_idx = find_memory_type(&dev->mem_props, req.memoryTypeBits,
                                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        }
        if (mem_idx == UINT32_MAX) {
            mem_idx = find_memory_type(&dev->mem_props, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        }
    } else {
        /* Prefer device-local + host-visible (ReBAR) when available, else host-visible, else device-local */
        mem_idx = find_memory_type(&dev->mem_props, req.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mem_idx == UINT32_MAX) {
            mem_idx = find_memory_type(&dev->mem_props, req.memoryTypeBits,
                                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        }
        if (mem_idx == UINT32_MAX) {
            mem_idx = find_memory_type(&dev->mem_props, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        }
    }
    if (mem_idx == UINT32_MAX) {
        dev->fn.destroy_buffer(dev->device, out->buffer, NULL);
        memset(out, 0, sizeof(*out));
        return false;
    }

    VkMemoryAllocateInfo mai;
    memset(&mai, 0, sizeof(mai));
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size > size ? req.size : size;
    mai.memoryTypeIndex = mem_idx;

    if (dev->fn.allocate_memory(dev->device, &mai, NULL, &out->memory) != VK_SUCCESS) {
        dev->fn.destroy_buffer(dev->device, out->buffer, NULL);
        memset(out, 0, sizeof(*out));
        return false;
    }

    if (dev->fn.bind_buffer_memory(dev->device, out->buffer, out->memory, 0u) != VK_SUCCESS) {
        dev->fn.free_memory(dev->device, out->memory, NULL);
        dev->fn.destroy_buffer(dev->device, out->buffer, NULL);
        memset(out, 0, sizeof(*out));
        return false;
    }

    out->size = size;
    const VkMemoryPropertyFlags mem_flags = dev->mem_props.memoryTypes[mem_idx].propertyFlags;
    out->host_visible = (mem_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0u;
    out->host_cached = (mem_flags & (VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                       (VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (out->host_visible) {
        if (dev->fn.map_memory(dev->device, out->memory, 0u, size, 0u, &out->mapped_ptr) != VK_SUCCESS) {
            out->mapped_ptr = NULL;
        }
    }
    return true;
}

void garnet_vk_buffer_destroy(garnet_vk_device *dev, garnet_vk_buffer *buf) {
    if (!dev || !dev->device || !buf) return;
    if (buf->mapped_ptr && buf->memory) {
        dev->fn.unmap_memory(dev->device, buf->memory);
        buf->mapped_ptr = NULL;
    }
    if (buf->buffer) dev->fn.destroy_buffer(dev->device, buf->buffer, NULL);
    if (buf->memory) dev->fn.free_memory(dev->device, buf->memory, NULL);
    memset(buf, 0, sizeof(*buf));
}

typedef bool (*garnet_vk_record_fn)(garnet_vk_device *dev, VkCommandBuffer cmd, void *ctx);

static bool submit_one_shot(garnet_vk_device *dev, garnet_vk_record_fn record, void *ctx, bool profile,
                            garnet_vk_dispatch_timestamps *ts) {
    if (ts) memset(ts, 0, sizeof(*ts));
    if (!dev || !dev->device || !record) return false;

    pthread_mutex_lock(&dev->queue_lock);

    VkCommandBufferAllocateInfo cbai;
    memset(&cbai, 0, sizeof(cbai));
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = dev->command_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1u;

    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (dev->fn.allocate_command_buffers(dev->device, &cbai, &cmd) != VK_SUCCESS) {
        pthread_mutex_unlock(&dev->queue_lock);
        return false;
    }

    const bool use_ts = profile && dev->timestamp_valid_bits > 0u && dev->fn.create_query_pool &&
                        dev->fn.destroy_query_pool && dev->fn.get_query_pool_results &&
                        dev->fn.cmd_reset_query_pool && dev->fn.cmd_write_timestamp;
    VkQueryPool qpool = VK_NULL_HANDLE;
    if (use_ts) {
        VkQueryPoolCreateInfo qpci;
        memset(&qpci, 0, sizeof(qpci));
        qpci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qpci.queryCount = 2u;
        if (dev->fn.create_query_pool(dev->device, &qpci, NULL, &qpool) != VK_SUCCESS) {
            qpool = VK_NULL_HANDLE;
        }
    }

    VkCommandBufferBeginInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

    bool ok = (dev->fn.begin_command_buffer(cmd, &bi) == VK_SUCCESS);
    if (ok && qpool) {
        dev->fn.cmd_reset_query_pool(cmd, qpool, 0u, 2u);
        dev->fn.cmd_write_timestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qpool, 0u);
    }
    if (ok) ok = record(dev, cmd, ctx);
    if (ok && qpool) {
        dev->fn.cmd_write_timestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qpool, 1u);
    }
    if (ok) ok = (dev->fn.end_command_buffer(cmd) == VK_SUCCESS);

    VkFence fence = VK_NULL_HANDLE;
    if (ok) {
        VkFenceCreateInfo fci;
        memset(&fci, 0, sizeof(fci));
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        ok = (dev->fn.create_fence(dev->device, &fci, NULL, &fence) == VK_SUCCESS);
    }

    const uint64_t host_start_ns = garnet_cl_monotonic_ns();
    if (ok) {
        VkSubmitInfo si;
        memset(&si, 0, sizeof(si));
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1u;
        si.pCommandBuffers = &cmd;
        ok = (dev->fn.queue_submit(dev->compute_queue, 1u, &si, fence) == VK_SUCCESS);
    }
    if (ok) {
        ok = (dev->fn.wait_for_fences(dev->device, 1u, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS);
    }
    const uint64_t host_end_ns = garnet_cl_monotonic_ns();

    if (ok && ts) {
        uint64_t ticks[2] = { 0u, 0u };
        if (qpool && dev->fn.get_query_pool_results(dev->device, qpool, 0u, 2u, sizeof(ticks), ticks, sizeof(uint64_t),
                                                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS &&
            ticks[1] >= ticks[0]) {
            /* The queued and submit times of an event come from the host clock, and so must these. The GPU
             * counter gives the length; the fence that has just signalled gives the end. */
            const uint64_t gpu_ns = (uint64_t)((double)(ticks[1] - ticks[0]) * (double)dev->timestamp_period_ns);
            ts->end_ns = host_end_ns >= host_start_ns ? host_end_ns : host_start_ns;
            ts->start_ns = gpu_ns < ts->end_ns - host_start_ns ? ts->end_ns - gpu_ns : host_start_ns;
            ts->valid = true;
        } else {
            ts->start_ns = host_start_ns;
            ts->end_ns = host_end_ns >= host_start_ns ? host_end_ns : host_start_ns;
            ts->valid = true;
        }
    }

    if (fence) dev->fn.destroy_fence(dev->device, fence, NULL);
    if (qpool) dev->fn.destroy_query_pool(dev->device, qpool, NULL);
    dev->fn.free_command_buffers(dev->device, dev->command_pool, 1u, &cmd);
    pthread_mutex_unlock(&dev->queue_lock);
    return ok;
}

typedef struct copy_buf_ctx {
    VkBuffer src;
    uint64_t src_off;
    VkBuffer dst;
    uint64_t dst_off;
    uint64_t size;
} copy_buf_ctx;

static bool record_copy_buf(garnet_vk_device *dev, VkCommandBuffer cmd, void *raw) {
    const copy_buf_ctx *c = (const copy_buf_ctx *)raw;
    VkBufferCopy region;
    region.srcOffset = c->src_off;
    region.dstOffset = c->dst_off;
    region.size = c->size;
    dev->fn.cmd_copy_buffer(cmd, c->src, c->dst, 1u, &region);
    return true;
}

/* The CPU reads uncached memory at tens of MB/s, so from this size on a GPU copy to cached memory is faster. */
#define GARNET_VK_STAGED_READ_MIN 16384u

static bool staged_reads_enabled(void) {
    const char *value = getenv("GARNET_CL_STAGED_READ");
    return !value || strcmp(value, "0") != 0;
}

bool garnet_vk_buffer_read(garnet_vk_device *dev, garnet_vk_buffer *buf, uint64_t offset, uint64_t size, void *dst,
                           bool profile, garnet_vk_dispatch_timestamps *ts) {
    if (!dev || !buf || !dst || size == 0u || offset > buf->size || size > buf->size - offset) return false;
    if (buf->mapped_ptr && !buf->host_cached && size >= GARNET_VK_STAGED_READ_MIN && staged_reads_enabled()) {
        garnet_vk_buffer cached;
        bool copied = false;
        if (garnet_vk_buffer_create(dev, size, true, &cached)) {
            if (cached.mapped_ptr && cached.host_cached) {
                copy_buf_ctx ctx = { buf->buffer, offset, cached.buffer, 0u, size };
                copied = submit_one_shot(dev, record_copy_buf, &ctx, profile, ts);
                if (copied) memcpy(dst, cached.mapped_ptr, (size_t)size);
            }
            garnet_vk_buffer_destroy(dev, &cached);
        }
        if (copied) return true;
    }
    if (buf->mapped_ptr) {
        const uint64_t t0 = garnet_cl_monotonic_ns();
        memcpy(dst, (const uint8_t *)buf->mapped_ptr + offset, (size_t)size);
        const uint64_t t1 = garnet_cl_monotonic_ns();
        if (ts) {
            ts->valid = true;
            ts->start_ns = t0;
            ts->end_ns = t1 >= t0 ? t1 : t0;
        }
        return true;
    }

    garnet_vk_buffer staging;
    if (!garnet_vk_buffer_create(dev, size, true, &staging) || !staging.mapped_ptr) {
        garnet_vk_buffer_destroy(dev, &staging);
        return false;
    }
    copy_buf_ctx ctx = { buf->buffer, offset, staging.buffer, 0u, size };
    const bool ok = submit_one_shot(dev, record_copy_buf, &ctx, profile, ts);
    if (ok) memcpy(dst, staging.mapped_ptr, (size_t)size);
    garnet_vk_buffer_destroy(dev, &staging);
    return ok;
}

bool garnet_vk_buffer_write(garnet_vk_device *dev, garnet_vk_buffer *buf, uint64_t offset, uint64_t size,
                            const void *src, bool profile, garnet_vk_dispatch_timestamps *ts) {
    if (!dev || !buf || !src || size == 0u || offset > buf->size || size > buf->size - offset) return false;
    if (buf->mapped_ptr) {
        const uint64_t t0 = garnet_cl_monotonic_ns();
        memcpy((uint8_t *)buf->mapped_ptr + offset, src, (size_t)size);
        const uint64_t t1 = garnet_cl_monotonic_ns();
        if (ts) {
            ts->valid = true;
            ts->start_ns = t0;
            ts->end_ns = t1 >= t0 ? t1 : t0;
        }
        return true;
    }

    garnet_vk_buffer staging;
    if (!garnet_vk_buffer_create(dev, size, true, &staging) || !staging.mapped_ptr) {
        garnet_vk_buffer_destroy(dev, &staging);
        return false;
    }
    memcpy(staging.mapped_ptr, src, (size_t)size);
    copy_buf_ctx ctx = { staging.buffer, 0u, buf->buffer, offset, size };
    const bool ok = submit_one_shot(dev, record_copy_buf, &ctx, profile, ts);
    garnet_vk_buffer_destroy(dev, &staging);
    return ok;
}

bool garnet_vk_buffer_copy(garnet_vk_device *dev, garnet_vk_buffer *src, uint64_t src_off, garnet_vk_buffer *dst,
                           uint64_t dst_off, uint64_t size, bool profile, garnet_vk_dispatch_timestamps *ts) {
    if (!dev || !src || !dst || size == 0u) return false;
    if (src_off > src->size || size > src->size - src_off) return false;
    if (dst_off > dst->size || size > dst->size - dst_off) return false;
    copy_buf_ctx ctx = { src->buffer, src_off, dst->buffer, dst_off, size };
    return submit_one_shot(dev, record_copy_buf, &ctx, profile, ts);
}

typedef struct fill_buf_ctx {
    VkBuffer dst;
    uint64_t offset;
    uint64_t size;
    uint32_t data;
} fill_buf_ctx;

static bool record_fill_buf(garnet_vk_device *dev, VkCommandBuffer cmd, void *raw) {
    const fill_buf_ctx *c = (const fill_buf_ctx *)raw;
    dev->fn.cmd_fill_buffer(cmd, c->dst, c->offset, c->size, c->data);
    return true;
}

bool garnet_vk_buffer_fill(garnet_vk_device *dev, garnet_vk_buffer *dst, uint64_t offset, uint64_t size,
                           const void *pattern, size_t pattern_size, bool profile, garnet_vk_dispatch_timestamps *ts) {
    if (!dev || !dst || !pattern || size == 0u || pattern_size == 0u) return false;
    if (offset > dst->size || size > dst->size - offset) return false;
    if ((offset % pattern_size) != 0u || (size % pattern_size) != 0u) return false;

    /* Fast path: vkCmdFillBuffer for 4-byte aligned 1/2/4-byte patterns */
    if ((offset & 3u) == 0u && (size & 3u) == 0u && (pattern_size == 1u || pattern_size == 2u || pattern_size == 4u)) {
        uint32_t word = 0u;
        const uint8_t *p = (const uint8_t *)pattern;
        if (pattern_size == 1u) {
            word = (uint32_t)p[0] * 0x01010101u;
        } else if (pattern_size == 2u) {
            uint16_t half = 0u;
            memcpy(&half, p, 2u);
            word = ((uint32_t)half) | ((uint32_t)half << 16u);
        } else {
            memcpy(&word, p, 4u);
        }
        fill_buf_ctx ctx = { dst->buffer, offset, size, word };
        return submit_one_shot(dev, record_fill_buf, &ctx, profile, ts);
    }

    if (dst->mapped_ptr) {
        const uint64_t t0 = garnet_cl_monotonic_ns();
        uint8_t *out = (uint8_t *)dst->mapped_ptr + offset;
        for (uint64_t i = 0u; i < size; i += pattern_size) {
            memcpy(out + i, pattern, pattern_size);
        }
        const uint64_t t1 = garnet_cl_monotonic_ns();
        if (ts) {
            ts->valid = true;
            ts->start_ns = t0;
            ts->end_ns = t1 >= t0 ? t1 : t0;
        }
        return true;
    }

    uint8_t *tmp = (uint8_t *)malloc((size_t)size);
    if (!tmp) return false;
    for (uint64_t i = 0u; i < size; i += pattern_size) {
        memcpy(tmp + i, pattern, pattern_size);
    }
    const bool ok = garnet_vk_buffer_write(dev, dst, offset, size, tmp, profile, ts);
    free(tmp);
    return ok;
}

/* Images stay in the GENERAL layout for their whole life. */
static bool record_img_init(garnet_vk_device *dev, VkCommandBuffer cmd, void *raw) {
    const garnet_vk_image *img = (const garnet_vk_image *)raw;
    VkImageMemoryBarrier b;
    memset(&b, 0, sizeof(b));
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img->image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1u;
    b.subresourceRange.layerCount = img->array_layers;
    dev->fn.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0u, 0u,
                                 NULL, 0u, NULL, 1u, &b);
    return true;
}

bool garnet_vk_image_create(garnet_vk_device *dev, VkImageType type, VkFormat format, uint32_t width, uint32_t height,
                            uint32_t depth, uint32_t layers, bool is_array, uint32_t elem_size, garnet_vk_image *out) {
    if (!dev || !dev->device || !out || width == 0u || height == 0u || depth == 0u || layers == 0u) return false;
    memset(out, 0, sizeof(*out));

    VkImageCreateInfo ici;
    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = type;
    ici.format = format;
    ici.extent.width = width;
    ici.extent.height = height;
    ici.extent.depth = depth;
    ici.mipLevels = 1u;
    ici.arrayLayers = layers;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    if (dev->fn.create_image(dev->device, &ici, NULL, &out->image) != VK_SUCCESS) {
        return false;
    }

    VkMemoryRequirements req;
    memset(&req, 0, sizeof(req));
    dev->fn.get_image_memory_requirements(dev->device, out->image, &req);

    uint32_t mem_idx = find_memory_type(&dev->mem_props, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mem_idx == UINT32_MAX) {
        mem_idx = find_memory_type(&dev->mem_props, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    }
    if (mem_idx == UINT32_MAX) {
        dev->fn.destroy_image(dev->device, out->image, NULL);
        memset(out, 0, sizeof(*out));
        return false;
    }

    VkMemoryAllocateInfo mai;
    memset(&mai, 0, sizeof(mai));
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size > 0u ? req.size : (uint64_t)width * height * depth * layers * elem_size;
    mai.memoryTypeIndex = mem_idx;

    if (dev->fn.allocate_memory(dev->device, &mai, NULL, &out->memory) != VK_SUCCESS) {
        dev->fn.destroy_image(dev->device, out->image, NULL);
        memset(out, 0, sizeof(*out));
        return false;
    }

    if (dev->fn.bind_image_memory(dev->device, out->image, out->memory, 0u) != VK_SUCCESS) {
        dev->fn.free_memory(dev->device, out->memory, NULL);
        dev->fn.destroy_image(dev->device, out->image, NULL);
        memset(out, 0, sizeof(*out));
        return false;
    }

    VkImageViewCreateInfo ivci;
    memset(&ivci, 0, sizeof(ivci));
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = out->image;
    if (type == VK_IMAGE_TYPE_1D) {
        ivci.viewType = is_array ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D;
    } else if (type == VK_IMAGE_TYPE_2D) {
        ivci.viewType = is_array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    } else {
        ivci.viewType = VK_IMAGE_VIEW_TYPE_3D;
    }
    ivci.format = format;
    ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ivci.subresourceRange.levelCount = 1u;
    ivci.subresourceRange.layerCount = layers;

    if (dev->fn.create_image_view(dev->device, &ivci, NULL, &out->view) != VK_SUCCESS) {
        dev->fn.free_memory(dev->device, out->memory, NULL);
        dev->fn.destroy_image(dev->device, out->image, NULL);
        memset(out, 0, sizeof(*out));
        return false;
    }

    out->format = format;
    out->image_type = type;
    out->width = width;
    out->height = height;
    out->depth = depth;
    out->array_layers = layers;
    out->is_array = is_array;
    out->element_size = elem_size;
    if (!submit_one_shot(dev, record_img_init, out, false, NULL)) {
        garnet_vk_image_destroy(dev, out);
        return false;
    }
    return true;
}

void garnet_vk_image_destroy(garnet_vk_device *dev, garnet_vk_image *img) {
    if (!dev || !dev->device || !img) return;
    if (img->view) dev->fn.destroy_image_view(dev->device, img->view, NULL);
    if (img->image) dev->fn.destroy_image(dev->device, img->image, NULL);
    if (img->memory) dev->fn.free_memory(dev->device, img->memory, NULL);
    memset(img, 0, sizeof(*img));
}

/* Splits a copy position into layers and texel offset; returns the depth of the region on this image. */
static uint32_t image_region(const garnet_vk_image *img, const size_t origin[3], const size_t region[3],
                             VkImageSubresourceLayers *sub, VkOffset3D *offset) {
    sub->aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    sub->baseArrayLayer = img->is_array ? (uint32_t)origin[2] : 0u;
    sub->layerCount = img->is_array ? (uint32_t)region[2] : 1u;
    offset->x = (int32_t)origin[0];
    offset->y = (int32_t)origin[1];
    offset->z = img->is_array ? 0 : (int32_t)origin[2];
    return img->is_array ? 1u : (uint32_t)region[2];
}

typedef struct img_xfer_ctx {
    garnet_vk_image *img;
    VkBuffer staging;
    uint64_t offset;
    size_t origin[3];
    size_t region[3];
    bool is_write;
} img_xfer_ctx;

static bool record_img_xfer(garnet_vk_device *dev, VkCommandBuffer cmd, void *raw) {
    const img_xfer_ctx *c = (const img_xfer_ctx *)raw;
    VkBufferImageCopy bic;
    memset(&bic, 0, sizeof(bic));
    bic.bufferOffset = c->offset;
    bic.imageExtent.width = (uint32_t)c->region[0];
    bic.imageExtent.height = (uint32_t)c->region[1];
    bic.imageExtent.depth = image_region(c->img, c->origin, c->region, &bic.imageSubresource, &bic.imageOffset);
    if (c->is_write) {
        dev->fn.cmd_copy_buffer_to_image(cmd, c->staging, c->img->image, VK_IMAGE_LAYOUT_GENERAL, 1u, &bic);
    } else {
        dev->fn.cmd_copy_image_to_buffer(cmd, c->img->image, VK_IMAGE_LAYOUT_GENERAL, c->staging, 1u, &bic);
    }
    return true;
}

bool garnet_vk_image_transfer(garnet_vk_device *dev, garnet_vk_image *img, const size_t origin[3],
                              const size_t region[3], size_t row_pitch, size_t slice_pitch, void *host_ptr,
                              bool is_write, bool profile, garnet_vk_dispatch_timestamps *ts) {
    if (!dev || !img || !origin || !region || !host_ptr) return false;
    if (region[0] == 0u || region[1] == 0u || region[2] == 0u) return false;
    if (region[0] > SIZE_MAX / img->element_size) return false;
    const size_t tight_row = region[0] * img->element_size;
    const size_t eff_row = row_pitch ? row_pitch : tight_row;
    if (eff_row < tight_row) return false;
    if (region[1] > SIZE_MAX / eff_row) return false;
    const size_t tight_slice = tight_row * region[1];
    const size_t eff_slice = slice_pitch ? slice_pitch : (eff_row * region[1]);
    if (eff_slice < eff_row * region[1]) return false;
    if (region[2] > SIZE_MAX / tight_slice) return false;
    const uint64_t total_bytes = (uint64_t)tight_slice * (uint64_t)region[2];

    garnet_vk_buffer staging;
    if (!garnet_vk_buffer_create(dev, total_bytes, true, &staging) || !staging.mapped_ptr) {
        garnet_vk_buffer_destroy(dev, &staging);
        return false;
    }

    if (is_write) {
        for (size_t z = 0u; z < region[2]; ++z) {
            for (size_t y = 0u; y < region[1]; ++y) {
                const uint8_t *src = (const uint8_t *)host_ptr + z * eff_slice + y * eff_row;
                uint8_t *dst = (uint8_t *)staging.mapped_ptr + (z * region[1] + y) * tight_row;
                memcpy(dst, src, tight_row);
            }
        }
    }

    img_xfer_ctx ctx;
    ctx.img = img;
    ctx.staging = staging.buffer;
    ctx.offset = 0u;
    memcpy(ctx.origin, origin, sizeof(ctx.origin));
    memcpy(ctx.region, region, sizeof(ctx.region));
    ctx.is_write = is_write;

    const bool ok = submit_one_shot(dev, record_img_xfer, &ctx, profile, ts);
    if (ok && !is_write) {
        for (size_t z = 0u; z < region[2]; ++z) {
            for (size_t y = 0u; y < region[1]; ++y) {
                const uint8_t *src = (const uint8_t *)staging.mapped_ptr + (z * region[1] + y) * tight_row;
                uint8_t *dst = (uint8_t *)host_ptr + z * eff_slice + y * eff_row;
                memcpy(dst, src, tight_row);
            }
        }
    }

    garnet_vk_buffer_destroy(dev, &staging);
    return ok;
}

bool garnet_vk_image_buffer_copy(garnet_vk_device *dev, garnet_vk_image *img, const size_t origin[3],
                                 const size_t region[3], garnet_vk_buffer *buf, uint64_t offset, bool to_image,
                                 bool profile, garnet_vk_dispatch_timestamps *ts) {
    img_xfer_ctx ctx;
    ctx.img = img;
    ctx.staging = buf->buffer;
    ctx.offset = offset;
    memcpy(ctx.origin, origin, sizeof(ctx.origin));
    memcpy(ctx.region, region, sizeof(ctx.region));
    ctx.is_write = to_image;
    return submit_one_shot(dev, record_img_xfer, &ctx, profile, ts);
}

typedef struct img_copy_ctx {
    garnet_vk_image *src;
    garnet_vk_image *dst;
    size_t src_origin[3];
    size_t dst_origin[3];
    size_t region[3];
} img_copy_ctx;

static bool record_img_copy(garnet_vk_device *dev, VkCommandBuffer cmd, void *raw) {
    const img_copy_ctx *c = (const img_copy_ctx *)raw;
    VkImageCopy ic;
    memset(&ic, 0, sizeof(ic));
    const uint32_t src_depth = image_region(c->src, c->src_origin, c->region, &ic.srcSubresource, &ic.srcOffset);
    const uint32_t dst_depth = image_region(c->dst, c->dst_origin, c->region, &ic.dstSubresource, &ic.dstOffset);
    ic.extent.width = (uint32_t)c->region[0];
    ic.extent.height = (uint32_t)c->region[1];
    ic.extent.depth = src_depth > dst_depth ? src_depth : dst_depth; /* layers pair with 3D slices */
    dev->fn.cmd_copy_image(cmd, c->src->image, VK_IMAGE_LAYOUT_GENERAL, c->dst->image, VK_IMAGE_LAYOUT_GENERAL, 1u,
                           &ic);
    return true;
}

bool garnet_vk_image_copy(garnet_vk_device *dev, garnet_vk_image *src, const size_t src_origin[3],
                          garnet_vk_image *dst, const size_t dst_origin[3], const size_t region[3], bool profile,
                          garnet_vk_dispatch_timestamps *ts) {
    if (!dev || !src || !dst || !src_origin || !dst_origin || !region) return false;
    img_copy_ctx ctx;
    ctx.src = src;
    ctx.dst = dst;
    memcpy(ctx.src_origin, src_origin, sizeof(ctx.src_origin));
    memcpy(ctx.dst_origin, dst_origin, sizeof(ctx.dst_origin));
    memcpy(ctx.region, region, sizeof(ctx.region));
    return submit_one_shot(dev, record_img_copy, &ctx, profile, ts);
}

typedef struct compute_dispatch_ctx {
    VkPipeline pipeline;
    VkPipelineLayout pipeline_layout;
    const VkDescriptorSet *desc_sets;
    uint32_t set_count;
    const void *push_data;
    uint32_t push_size;
    const garnet_vk_ndrange *range;
} compute_dispatch_ctx;

static bool record_compute_dispatch(garnet_vk_device *dev, VkCommandBuffer cmd, void *raw) {
    const compute_dispatch_ctx *c = (const compute_dispatch_ctx *)raw;
    dev->fn.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c->pipeline);
    if (c->set_count > 0u) {
        dev->fn.cmd_bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c->pipeline_layout, 0u, c->set_count,
                                         c->desc_sets, 0u, NULL);
    }
    uint8_t push[256];
    const uint32_t push_size = c->push_data && c->push_size <= sizeof(push) ? c->push_size : 0u;
    if (push_size > 0u) memcpy(push, c->push_data, push_size);

    /* Work-groups do not synchronise with each other, so the parts need no barriers. */
    const garnet_vk_ndrange *r = c->range;
    const uint32_t *limit = dev->max_work_group_count;
    for (uint64_t z = 0u; z < r->groups[2]; z += limit[2]) {
        for (uint64_t y = 0u; y < r->groups[1]; y += limit[1]) {
            for (uint64_t x = 0u; x < r->groups[0]; x += limit[0]) {
                const uint64_t base[3] = { x, y, z };
                uint32_t count[3];
                size_t group_offset[3], item_offset[3];
                for (uint32_t d = 0u; d < 3u; ++d) {
                    const uint64_t left = r->groups[d] - base[d];
                    count[d] = left < limit[d] ? (uint32_t)left : limit[d];
                    group_offset[d] = (size_t)base[d];
                    item_offset[d] = r->offset[d] + (size_t)base[d] * r->local[d];
                }
                if (push_size > 0u) {
                    garnet_spv_put_ndrange(r->layout, GARNET_SPV_PUSH_REGION_OFFSET, item_offset, push);
                    garnet_spv_put_ndrange(r->layout, GARNET_SPV_PUSH_REGION_GROUP_OFFSET, group_offset, push);
                    dev->fn.cmd_push_constants(cmd, c->pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, push_size,
                                               push);
                }
                dev->fn.cmd_dispatch(cmd, count[0], count[1], count[2]);
            }
        }
    }

    VkMemoryBarrier mb;
    memset(&mb, 0, sizeof(mb));
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    dev->fn.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                     VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0u, 1u, &mb, 0u, NULL, 0u, NULL);
    return true;
}

bool garnet_vk_compute_dispatch(garnet_vk_device *dev, VkPipeline pipeline, VkPipelineLayout pipeline_layout,
                                const VkDescriptorSetLayout *set_layouts, uint32_t set_count,
                                const garnet_vk_desc_binding *bindings, uint32_t binding_count, const void *push_data, uint32_t push_size,
                                const garnet_vk_ndrange *range, bool profile, garnet_vk_dispatch_timestamps *ts) {
    if (!dev || !dev->device || !pipeline || !pipeline_layout || !range || !range->layout || range->groups[0] == 0u ||
        range->groups[1] == 0u || range->groups[2] == 0u || set_count > GARNET_SPV_MAX_SETS || binding_count > GARNET_SPV_MAX_ARGS) {
        return false;
    }

    VkDescriptorSet desc_sets[GARNET_SPV_MAX_SETS] = { VK_NULL_HANDLE };
    if (set_count > 0u) {
        pthread_mutex_lock(&dev->queue_lock);
        VkDescriptorSetAllocateInfo dsai;
        memset(&dsai, 0, sizeof(dsai));
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = dev->descriptor_pool;
        dsai.descriptorSetCount = set_count;
        dsai.pSetLayouts = set_layouts;
        const VkResult ares = dev->fn.allocate_descriptor_sets(dev->device, &dsai, desc_sets);
        pthread_mutex_unlock(&dev->queue_lock);
        if (ares != VK_SUCCESS) return false;

        VkWriteDescriptorSet writes[GARNET_SPV_MAX_ARGS];
        VkDescriptorBufferInfo buf_infos[GARNET_SPV_MAX_ARGS];
        VkDescriptorImageInfo img_infos[GARNET_SPV_MAX_ARGS];
        for (uint32_t i = 0u; i < binding_count; ++i) {
            memset(&writes[i], 0, sizeof(writes[i]));
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = desc_sets[bindings[i].set];
            writes[i].dstBinding = bindings[i].binding;
            writes[i].descriptorCount = 1u;
            writes[i].descriptorType = bindings[i].type;
            if (bindings[i].type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
                bindings[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
                buf_infos[i].buffer = bindings[i].buffer;
                buf_infos[i].offset = bindings[i].offset;
                buf_infos[i].range = bindings[i].range;
                writes[i].pBufferInfo = &buf_infos[i];
            } else {
                img_infos[i].sampler = bindings[i].sampler;
                img_infos[i].imageView = bindings[i].image_view;
                img_infos[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                writes[i].pImageInfo = &img_infos[i];
            }
        }
        dev->fn.update_descriptor_sets(dev->device, binding_count, writes, 0u, NULL);
    }

    compute_dispatch_ctx ctx = { pipeline, pipeline_layout, desc_sets, set_count, push_data, push_size, range };
    const bool ok = submit_one_shot(dev, record_compute_dispatch, &ctx, profile, ts);

    if (set_count > 0u) {
        pthread_mutex_lock(&dev->queue_lock);
        dev->fn.free_descriptor_sets(dev->device, dev->descriptor_pool, set_count, desc_sets);
        pthread_mutex_unlock(&dev->queue_lock);
    }
    return ok;
}
