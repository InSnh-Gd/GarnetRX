#define _POSIX_C_SOURCE 200809L
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <assert.h>
#include <vulkan/vulkan.h>

#include "mock_vulkan_log.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Realistic mock Vulkan 1.4 ICD shared library for offline OpenCL ICD verification.
 * Tracks live Vulkan resource counts and executes buffer/image/compute commands in host memory. */

#define MOCK_EXPORT __attribute__((visibility("default")))
#define MOCK_MAX_CMDS 64u
#define MOCK_MAX_BINDINGS 16u
#define MOCK_MAX_PUSH 256u

typedef struct mock_memory {
    uint8_t *data;
    uint64_t size;
} mock_memory;

typedef struct mock_buffer {
    uint64_t size;
    mock_memory *mem;
    uint64_t mem_offset;
} mock_buffer;

typedef struct mock_image {
    VkImageType type;
    VkFormat format;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t layers;
    uint32_t elem_size;
    mock_memory *mem;
    uint64_t mem_offset;
    bool general; /* moved from the undefined layout to GENERAL */
} mock_image;

typedef struct mock_image_view {
    mock_image *image;
} mock_image_view;

typedef struct mock_sampler {
    uint32_t magic;
    uint32_t created_as;
} mock_sampler;

typedef struct mock_shader_module {
    size_t code_size;
    uint32_t *code;
} mock_shader_module;

typedef struct mock_desc_layout {
    uint32_t binding_count;
} mock_desc_layout;

typedef struct mock_pipeline_layout {
    uint32_t push_size;
} mock_pipeline_layout;

typedef struct mock_pipeline {
    char entry_name[128];
    uint32_t spec_count;
    uint32_t spec_id[GARNET_MOCK_MAX_SPEC];
    uint32_t spec_value[GARNET_MOCK_MAX_SPEC];
} mock_pipeline;

typedef struct mock_desc_binding {
    bool bound;
    VkDescriptorType type;
    mock_buffer *buf;
    uint64_t offset;
    uint64_t range;
    mock_image_view *view;
    uint32_t sampler;
} mock_desc_binding;

typedef struct mock_desc_set {
    mock_desc_binding bindings[MOCK_MAX_BINDINGS];
} mock_desc_set;

typedef struct mock_query_pool {
    uint32_t count;
    uint64_t values[16];
} mock_query_pool;

typedef enum mock_cmd_op {
    MOCK_OP_COPY_BUF = 1,
    MOCK_OP_FILL_BUF = 2,
    MOCK_OP_COPY_BUF_TO_IMG = 3,
    MOCK_OP_COPY_IMG_TO_BUF = 4,
    MOCK_OP_COPY_IMG = 5,
    MOCK_OP_DISPATCH = 6,
    MOCK_OP_WRITE_TS = 7,
} mock_cmd_op;

typedef struct mock_cmd_entry {
    mock_cmd_op op;
    mock_buffer *src_buf;
    mock_buffer *dst_buf;
    mock_image *src_img;
    mock_image *dst_img;
    uint64_t src_off;
    uint64_t dst_off;
    uint64_t size;
    uint32_t fill_word;
    VkBufferImageCopy bic;
    VkImageCopy ic;
    mock_pipeline *pipeline;
    mock_desc_set *desc_sets[GARNET_MOCK_MAX_SETS];
    uint8_t push_data[MOCK_MAX_PUSH];
    uint32_t push_size;
    uint32_t gx, gy, gz;
    mock_query_pool *qpool;
    uint32_t query_idx;
} mock_cmd_entry;

typedef struct mock_cmd_buf {
    mock_cmd_entry cmds[MOCK_MAX_CMDS];
    uint32_t cmd_count;
    mock_pipeline *cur_pipeline;
    mock_desc_set *cur_desc_sets[GARNET_MOCK_MAX_SETS];
    uint8_t cur_push[MOCK_MAX_PUSH];
    uint32_t cur_push_size;
} mock_cmd_buf;

typedef struct mock_device {
    uint32_t magic;
    _Atomic uint64_t clock_ticks;
    _Atomic int live_objects;
} mock_device;

typedef struct mock_instance {
    uint32_t magic;
    char dev_name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    uint32_t compute_units;
    _Atomic int live_devices;
} mock_instance;

static mock_instance *g_inst_singleton = NULL;
static garnet_mock_dispatch g_dispatches[GARNET_MOCK_MAX_DISPATCHES];
static uint32_t g_dispatch_count = 0u;

static uint32_t g_buffer_copies; /* vkCmdCopyBuffer regions executed so far */
MOCK_EXPORT uint32_t garnet_mock_buffer_copies(void) { return g_buffer_copies; }

MOCK_EXPORT const garnet_mock_dispatch *garnet_mock_get_dispatches(uint32_t *count) {
    *count = g_dispatch_count;
    return g_dispatches;
}

MOCK_EXPORT void garnet_mock_reset_dispatches(void) {
    g_dispatch_count = 0u;
    memset(g_dispatches, 0, sizeof(g_dispatches));
}

static void log_dispatch(const mock_cmd_entry *e) {
    if (g_dispatch_count >= GARNET_MOCK_MAX_DISPATCHES || !e->pipeline) return;
    garnet_mock_dispatch *d = &g_dispatches[g_dispatch_count++];
    snprintf(d->entry, sizeof(d->entry), "%.31s", e->pipeline->entry_name);
    d->groups[0] = e->gx;
    d->groups[1] = e->gy;
    d->groups[2] = e->gz;
    d->spec_count = e->pipeline->spec_count;
    memcpy(d->spec_id, e->pipeline->spec_id, sizeof(d->spec_id));
    memcpy(d->spec_value, e->pipeline->spec_value, sizeof(d->spec_value));
    d->push_size = e->push_size;
    memcpy(d->push, e->push_data, e->push_size);
    if (e->desc_sets[0] && e->desc_sets[0]->bindings[0].bound && e->desc_sets[0]->bindings[0].buf) {
        d->binding0_range = e->desc_sets[0]->bindings[0].range;
    }
    for (uint32_t s = 0u; s < GARNET_MOCK_MAX_SETS; ++s) {
        for (uint32_t b = 0u; e->desc_sets[s] && b < MOCK_MAX_BINDINGS; ++b) {
            const mock_desc_binding *mb = &e->desc_sets[s]->bindings[b];
            if (!mb->bound || d->descriptor_count >= GARNET_MOCK_MAX_DESCRIPTORS) continue;
            garnet_mock_descriptor *out = &d->descriptors[d->descriptor_count++];
            out->set = s;
            out->binding = b;
            out->type = (uint32_t)mb->type;
            out->range = mb->buf ? mb->range : 0u;
            out->sampler = mb->sampler;
            if (mb->buf && mb->buf->mem && mb->buf->mem->data) {
                const uint64_t at = mb->buf->mem_offset + mb->offset;
                const uint64_t n = mb->range < sizeof(out->head) ? mb->range : sizeof(out->head);
                if (at <= mb->buf->mem->size && n <= mb->buf->mem->size - at) {
                    memcpy(out->head, mb->buf->mem->data + at, (size_t)n);
                }
            }
        }
    }
}

static uint32_t format_elem_size(VkFormat fmt) {
    switch (fmt) {
        case VK_FORMAT_R8_UNORM:
        case VK_FORMAT_R8_UINT:
        case VK_FORMAT_R8_SINT:
            return 1u;
        case VK_FORMAT_R16_SFLOAT:
        case VK_FORMAT_R8G8_UNORM:
            return 2u;
        case VK_FORMAT_R32_SFLOAT:
        case VK_FORMAT_R32_UINT:
        case VK_FORMAT_R32_SINT:
        case VK_FORMAT_R16G16_SFLOAT:
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_UINT:
        case VK_FORMAT_R8G8B8A8_SINT:
        case VK_FORMAT_B8G8R8A8_UNORM:
            return 4u;
        case VK_FORMAT_R32G32_SFLOAT:
        case VK_FORMAT_R16G16B16A16_SFLOAT:
            return 8u;
        case VK_FORMAT_R32G32B32A32_SFLOAT:
        case VK_FORMAT_R32G32B32A32_UINT:
        case VK_FORMAT_R32G32B32A32_SINT:
            return 16u;
        default:
            return 4u;
    }
}

/* Instance / PhysicalDevice functions */

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateInstance(const VkInstanceCreateInfo *pCreateInfo,
                                                            const VkAllocationCallbacks *pAllocator,
                                                            VkInstance *pInstance) {
    (void)pCreateInfo;
    (void)pAllocator;
    if (!pInstance) return VK_ERROR_INITIALIZATION_FAILED;
    mock_instance *inst = (mock_instance *)calloc(1u, sizeof(*inst));
    if (!inst) return VK_ERROR_OUT_OF_HOST_MEMORY;
    inst->magic = 0x4D564B49u;
    const char *name_env = getenv("GARNET_MOCK_VK_NAME");
    snprintf(inst->dev_name, sizeof(inst->dev_name), "%s",
             (name_env && name_env[0]) ? name_env : "Garnet Mock Vulkan 1.4 Compute GPU");
    const char *cu_env = getenv("GARNET_MOCK_VK_CUS");
    int cu = cu_env ? atoi(cu_env) : 32;
    inst->compute_units = (cu > 0 && cu <= 256) ? (uint32_t)cu : 32u;
    g_inst_singleton = inst;
    *pInstance = (VkInstance)inst;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyInstance(VkInstance instance, const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    mock_instance *inst = (mock_instance *)instance;
    if (!inst) return;
    if (atomic_load(&inst->live_devices) != 0) {
        fprintf(stderr, "mock_vulkan_icd: LEAKED %d VkDevice(s) at vkDestroyInstance!\n",
                atomic_load(&inst->live_devices));
        abort();
    }
    if (g_inst_singleton == inst) g_inst_singleton = NULL;
    free(inst);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkEnumeratePhysicalDevices(VkInstance instance, uint32_t *pCount,
                                                                      VkPhysicalDevice *pDevices) {
    if (!instance || !pCount) return VK_ERROR_INITIALIZATION_FAILED;
    if (!pDevices) {
        *pCount = 1u;
        return VK_SUCCESS;
    }
    if (*pCount >= 1u) {
        pDevices[0] = (VkPhysicalDevice)instance;
        *pCount = 1u;
    }
    return VK_SUCCESS;
}

static void fill_phys_props(mock_instance *inst, VkPhysicalDeviceProperties *p) {
    memset(p, 0, sizeof(*p));
    p->apiVersion = VK_API_VERSION_1_4;
    p->driverVersion = VK_MAKE_VERSION(25, 1, 0);
    p->vendorID = 0x1002u;
    p->deviceID = 0x7590u;
    p->deviceType = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    snprintf(p->deviceName, sizeof(p->deviceName), "%s", inst ? inst->dev_name : "Mock GPU");
    p->limits.maxImageDimension1D = 16384u;
    p->limits.maxImageDimension2D = 16384u;
    p->limits.maxImageDimension3D = 2048u;
    p->limits.maxImageArrayLayers = 2048u;
    p->limits.maxUniformBufferRange = 65536u;
    p->limits.maxStorageBufferRange = 0xFFFFFFFFu;
    p->limits.maxPushConstantsSize = 256u;
    p->limits.maxComputeSharedMemorySize = 65536u;
    p->limits.maxComputeWorkGroupCount[0] = 65535u;
    p->limits.maxComputeWorkGroupCount[1] = 65535u;
    p->limits.maxComputeWorkGroupCount[2] = 65535u;
    p->limits.maxComputeWorkGroupInvocations = 1024u;
    p->limits.maxComputeWorkGroupSize[0] = 1024u;
    p->limits.maxComputeWorkGroupSize[1] = 1024u;
    p->limits.maxComputeWorkGroupSize[2] = 1024u;
    p->limits.minStorageBufferOffsetAlignment = 256u;
    const char *ts_env = getenv("GARNET_MOCK_VK_TIMESTAMP_PERIOD_NS");
    float ts_period = 10.0f;
    if (ts_env && ts_env[0] != '\0') {
        const float parsed = strtof(ts_env, NULL);
        if (parsed > 0.0f) ts_period = parsed;
    }
    p->limits.timestampPeriod = ts_period;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkGetPhysicalDeviceProperties(VkPhysicalDevice phys,
                                                                     VkPhysicalDeviceProperties *pProps) {
    fill_phys_props((mock_instance *)phys, pProps);
}

static VKAPI_ATTR void VKAPI_CALL mock_vkGetPhysicalDeviceProperties2(VkPhysicalDevice phys,
                                                                      VkPhysicalDeviceProperties2 *pProps2) {
    mock_instance *inst = (mock_instance *)phys;
    fill_phys_props(inst, &pProps2->properties);
    for (VkBaseOutStructure *next = (VkBaseOutStructure *)pProps2->pNext; next; next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES) {
            VkPhysicalDeviceSubgroupProperties *sg = (VkPhysicalDeviceSubgroupProperties *)next;
            sg->subgroupSize = 32u;
            sg->supportedStages = VK_SHADER_STAGE_COMPUTE_BIT;
            sg->supportedOperations = VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_BALLOT_BIT |
                                      VK_SUBGROUP_FEATURE_SHUFFLE_BIT | VK_SUBGROUP_FEATURE_ARITHMETIC_BIT;
        } else if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES) {
            VkPhysicalDeviceMaintenance3Properties *m3 = (VkPhysicalDeviceMaintenance3Properties *)next;
            m3->maxPerSetDescriptors = 1024u;
            m3->maxMemoryAllocationSize = 8ull * 1024ull * 1024ull * 1024ull;
        } else if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CORE_PROPERTIES_AMD) {
            VkPhysicalDeviceShaderCorePropertiesAMD *sc = (VkPhysicalDeviceShaderCorePropertiesAMD *)next;
            /* Simulate a harvested die (e.g. 64 raw SE*SA*CU, fewer active CUs via properties2). */
            sc->shaderEngineCount = 4u;
            sc->shaderArraysPerEngineCount = 2u;
            sc->computeUnitsPerShaderArray = 8u;
            sc->simdPerComputeUnit = 2u;
            sc->wavefrontsPerSimd = 16u;
            sc->wavefrontSize = 32u;
        } else if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CORE_PROPERTIES_2_AMD) {
            VkPhysicalDeviceShaderCoreProperties2AMD *sc2 = (VkPhysicalDeviceShaderCoreProperties2AMD *)next;
            sc2->shaderCoreFeatures = 0u;
            sc2->activeComputeUnitCount = inst ? inst->compute_units : 56u;
        }
    }
}

static VKAPI_ATTR void VKAPI_CALL mock_vkGetPhysicalDeviceFeatures(VkPhysicalDevice phys,
                                                                   VkPhysicalDeviceFeatures *pFeatures) {
    (void)phys;
    memset(pFeatures, 0, sizeof(*pFeatures));
    pFeatures->shaderInt64 = VK_TRUE;
    pFeatures->shaderFloat64 = VK_TRUE;
    pFeatures->shaderInt16 = VK_TRUE;
    pFeatures->shaderStorageImageReadWithoutFormat = VK_TRUE;
    pFeatures->shaderStorageImageWriteWithoutFormat = VK_TRUE;
    pFeatures->shaderStorageImageExtendedFormats = VK_TRUE;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkGetPhysicalDeviceFeatures2(VkPhysicalDevice phys,
                                                                    VkPhysicalDeviceFeatures2 *pFeatures2) {
    mock_vkGetPhysicalDeviceFeatures(phys, &pFeatures2->features);
    for (VkBaseOutStructure *next = (VkBaseOutStructure *)pFeatures2->pNext; next; next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
            VkPhysicalDeviceVulkan12Features *f12 = (VkPhysicalDeviceVulkan12Features *)next;
            f12->shaderFloat16 = VK_TRUE;
            f12->shaderBufferInt64Atomics = VK_TRUE;
            f12->shaderSharedInt64Atomics = VK_TRUE;
            f12->timelineSemaphore = VK_TRUE;
            f12->shaderInt8 = VK_TRUE;
            f12->storageBuffer8BitAccess = VK_TRUE;
            f12->uniformAndStorageBuffer8BitAccess = VK_TRUE;
            f12->vulkanMemoryModel = VK_TRUE;
            f12->vulkanMemoryModelDeviceScope = VK_TRUE;
            f12->descriptorIndexing = VK_TRUE;
            f12->shaderStorageBufferArrayNonUniformIndexing = VK_TRUE;
        } else if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES) {
            VkPhysicalDeviceVulkan11Features *f11 = (VkPhysicalDeviceVulkan11Features *)next;
            f11->storageBuffer16BitAccess = VK_TRUE;
            f11->uniformAndStorageBuffer16BitAccess = VK_TRUE;
            f11->storagePushConstant16 = VK_TRUE;
            f11->variablePointers = VK_TRUE;
            f11->variablePointersStorageBuffer = VK_TRUE;
        } else if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES) {
            VkPhysicalDeviceShaderAtomicInt64Features *a64 = (VkPhysicalDeviceShaderAtomicInt64Features *)next;
            a64->shaderBufferInt64Atomics = VK_TRUE;
            a64->shaderSharedInt64Atomics = VK_TRUE;
        }
    }
}

static VKAPI_ATTR void VKAPI_CALL mock_vkGetPhysicalDeviceMemoryProperties(
    VkPhysicalDevice phys, VkPhysicalDeviceMemoryProperties *pMemProps) {
    (void)phys;
    memset(pMemProps, 0, sizeof(*pMemProps));
    pMemProps->memoryHeapCount = 2u;
    pMemProps->memoryHeaps[0].size = 16ull * 1024ull * 1024ull * 1024ull;
    pMemProps->memoryHeaps[0].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
    pMemProps->memoryHeaps[1].size = 8ull * 1024ull * 1024ull * 1024ull;
    pMemProps->memoryHeaps[1].flags = 0u;
    const char *noncoh = getenv("GARNET_MOCK_VK_NONCOHERENT_CACHED");
    if (noncoh && strcmp(noncoh, "1") == 0) {
        /* Type 0 is cached without HOST_COHERENT; type 1 is uncached device-local + host-visible. */
        pMemProps->memoryTypeCount = 2u;
        pMemProps->memoryTypes[0].heapIndex = 1u;
        pMemProps->memoryTypes[0].propertyFlags =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        pMemProps->memoryTypes[1].heapIndex = 0u;
        pMemProps->memoryTypes[1].propertyFlags =
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        return;
    }
    pMemProps->memoryTypeCount = 3u;
    pMemProps->memoryTypes[0].heapIndex = 0u;
    pMemProps->memoryTypes[0].propertyFlags =
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    pMemProps->memoryTypes[1].heapIndex = 1u;
    pMemProps->memoryTypes[1].propertyFlags =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    pMemProps->memoryTypes[2].heapIndex = 1u;
    pMemProps->memoryTypes[2].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                              VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkGetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice phys,
                                                                                uint32_t *pCount,
                                                                                VkQueueFamilyProperties *pProps) {
    (void)phys;
    if (!pCount) return;
    if (!pProps) {
        *pCount = 2u;
        return;
    }
    if (*pCount >= 1u) {
        memset(&pProps[0], 0, sizeof(pProps[0]));
        pProps[0].queueFlags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
        pProps[0].queueCount = 1u;
        pProps[0].timestampValidBits = 64u;
    }
    if (*pCount >= 2u) {
        memset(&pProps[1], 0, sizeof(pProps[1]));
        pProps[1].queueFlags = VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
        pProps[1].queueCount = 4u;
        pProps[1].timestampValidBits = 64u;
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkEnumerateDeviceExtensionProperties(VkPhysicalDevice phys,
                                                                               const char *pLayerName,
                                                                               uint32_t *pCount,
                                                                               VkExtensionProperties *pProps) {
    (void)phys;
    (void)pLayerName;
    static const char *const exts[] = {
        VK_AMD_SHADER_CORE_PROPERTIES_EXTENSION_NAME,
        VK_AMD_SHADER_CORE_PROPERTIES_2_EXTENSION_NAME,
        VK_KHR_SHADER_ATOMIC_INT64_EXTENSION_NAME,
    };
    const uint32_t total = (uint32_t)(sizeof(exts) / sizeof(exts[0]));
    if (!pProps) {
        *pCount = total;
        return VK_SUCCESS;
    }
    const uint32_t n = *pCount < total ? *pCount : total;
    for (uint32_t i = 0u; i < n; ++i) {
        memset(&pProps[i], 0, sizeof(pProps[i]));
        snprintf(pProps[i].extensionName, sizeof(pProps[i].extensionName), "%s", exts[i]);
        pProps[i].specVersion = 1u;
    }
    *pCount = n;
    return VK_SUCCESS;
}

static uint32_t g_enabled_features = 0u;

MOCK_EXPORT uint32_t garnet_mock_enabled_features(void) {
    return g_enabled_features;
}

static void record_enabled_features(const VkDeviceCreateInfo *info) {
    uint32_t bits = 0u;
    const VkPhysicalDeviceFeatures *base = info->pEnabledFeatures;
    if (base && base->shaderInt16) bits |= GARNET_MOCK_FEATURE_INT16;
    if (base && base->shaderStorageImageReadWithoutFormat && base->shaderStorageImageWriteWithoutFormat) {
        bits |= GARNET_MOCK_FEATURE_IMAGE_WITHOUT_FORMAT;
    }
    for (const VkBaseInStructure *next = (const VkBaseInStructure *)info->pNext; next; next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
            const VkPhysicalDeviceVulkan12Features *f = (const VkPhysicalDeviceVulkan12Features *)next;
            if (f->shaderInt8) bits |= GARNET_MOCK_FEATURE_INT8;
            if (f->storageBuffer8BitAccess) bits |= GARNET_MOCK_FEATURE_STORAGE8;
            if (f->vulkanMemoryModel) bits |= GARNET_MOCK_FEATURE_MEMORY_MODEL;
        } else if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES) {
            const VkPhysicalDeviceVulkan11Features *f = (const VkPhysicalDeviceVulkan11Features *)next;
            if (f->storageBuffer16BitAccess) bits |= GARNET_MOCK_FEATURE_STORAGE16;
            if (f->variablePointers && f->variablePointersStorageBuffer) bits |= GARNET_MOCK_FEATURE_VARIABLE_POINTERS;
        }
    }
    g_enabled_features = bits;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo *pCreateInfo,
                                                          const VkAllocationCallbacks *pAllocator, VkDevice *pDevice) {
    record_enabled_features(pCreateInfo);
    (void)pAllocator;
    mock_instance *inst = (mock_instance *)phys;
    mock_device *dev = (mock_device *)calloc(1u, sizeof(*dev));
    if (!dev) return VK_ERROR_OUT_OF_HOST_MEMORY;
    dev->magic = 0x4D564B44u;
    atomic_init(&dev->clock_ticks, 100000ull);
    atomic_init(&dev->live_objects, 0);
    if (inst) atomic_fetch_add(&inst->live_devices, 1);
    *pDevice = (VkDevice)dev;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyDevice(VkDevice device, const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    mock_device *dev = (mock_device *)device;
    if (!dev) return;
    if (atomic_load(&dev->live_objects) != 0) {
        fprintf(stderr, "mock_vulkan_icd: LEAKED %d child Vulkan object(s) at vkDestroyDevice!\n",
                atomic_load(&dev->live_objects));
        abort();
    }
    if (g_inst_singleton) atomic_fetch_sub(&g_inst_singleton->live_devices, 1);
    free(dev);
}

/* Device functions */

static VKAPI_ATTR void VKAPI_CALL mock_vkGetDeviceQueue(VkDevice device, uint32_t qf, uint32_t idx, VkQueue *pQueue) {
    (void)qf;
    (void)idx;
    *pQueue = (VkQueue)device;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkQueueWaitIdle(VkQueue queue) {
    (void)queue;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkDeviceWaitIdle(VkDevice device) {
    (void)device;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo *pInfo,
                                                               const VkAllocationCallbacks *pAlloc,
                                                               VkCommandPool *pPool) {
    (void)pInfo;
    (void)pAlloc;
    mock_device *dev = (mock_device *)device;
    atomic_fetch_add(&dev->live_objects, 1);
    *pPool = (VkCommandPool)calloc(1u, 16u);
    return *pPool ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyCommandPool(VkDevice device, VkCommandPool pool,
                                                            const VkAllocationCallbacks *pAlloc) {
    (void)pAlloc;
    if (!pool) return;
    atomic_fetch_sub(&((mock_device *)device)->live_objects, 1);
    free((void *)pool);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkAllocateCommandBuffers(VkDevice device,
                                                                    const VkCommandBufferAllocateInfo *pInfo,
                                                                    VkCommandBuffer *pCmds) {
    mock_device *dev = (mock_device *)device;
    for (uint32_t i = 0u; i < pInfo->commandBufferCount; ++i) {
        pCmds[i] = (VkCommandBuffer)calloc(1u, sizeof(mock_cmd_buf));
        if (!pCmds[i]) return VK_ERROR_OUT_OF_HOST_MEMORY;
        atomic_fetch_add(&dev->live_objects, 1);
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkFreeCommandBuffers(VkDevice device, VkCommandPool pool, uint32_t count,
                                                            const VkCommandBuffer *pCmds) {
    (void)pool;
    mock_device *dev = (mock_device *)device;
    for (uint32_t i = 0u; i < count; ++i) {
        if (pCmds[i]) {
            atomic_fetch_sub(&dev->live_objects, 1);
            free((void *)pCmds[i]);
        }
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkBeginCommandBuffer(VkCommandBuffer cmd,
                                                                const VkCommandBufferBeginInfo *pInfo) {
    (void)pInfo;
    mock_cmd_buf *cb = (mock_cmd_buf *)cmd;
    memset(cb, 0, sizeof(*cb));
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkEndCommandBuffer(VkCommandBuffer cmd) {
    (void)cmd;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateFence(VkDevice device, const VkFenceCreateInfo *pInfo,
                                                         const VkAllocationCallbacks *pAlloc, VkFence *pFence) {
    (void)pInfo;
    (void)pAlloc;
    atomic_fetch_add(&((mock_device *)device)->live_objects, 1);
    *pFence = (VkFence)calloc(1u, 16u);
    return *pFence ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyFence(VkDevice device, VkFence fence,
                                                      const VkAllocationCallbacks *pAlloc) {
    (void)pAlloc;
    if (!fence) return;
    atomic_fetch_sub(&((mock_device *)device)->live_objects, 1);
    free((void *)fence);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkWaitForFences(VkDevice device, uint32_t count, const VkFence *pFences,
                                                           VkBool32 waitAll, uint64_t timeout) {
    (void)device;
    (void)count;
    (void)pFences;
    (void)waitAll;
    (void)timeout;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateBuffer(VkDevice device, const VkBufferCreateInfo *pInfo,
                                                          const VkAllocationCallbacks *pAlloc, VkBuffer *pBuf) {
    (void)pAlloc;
    mock_buffer *b = (mock_buffer *)calloc(1u, sizeof(*b));
    if (!b) return VK_ERROR_OUT_OF_HOST_MEMORY;
    b->size = pInfo->size;
    atomic_fetch_add(&((mock_device *)device)->live_objects, 1);
    *pBuf = (VkBuffer)b;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyBuffer(VkDevice device, VkBuffer buffer,
                                                       const VkAllocationCallbacks *pAlloc) {
    (void)pAlloc;
    if (!buffer) return;
    atomic_fetch_sub(&((mock_device *)device)->live_objects, 1);
    free((void *)buffer);
}

static VKAPI_ATTR void VKAPI_CALL mock_vkGetBufferMemoryRequirements(VkDevice device, VkBuffer buffer,
                                                                     VkMemoryRequirements *pReq) {
    (void)device;
    mock_buffer *b = (mock_buffer *)buffer;
    pReq->size = b->size;
    pReq->alignment = 256u;
    pReq->memoryTypeBits = 0x7u;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkBindBufferMemory(VkDevice device, VkBuffer buffer, VkDeviceMemory memory,
                                                              VkDeviceSize offset) {
    (void)device;
    mock_buffer *b = (mock_buffer *)buffer;
    b->mem = (mock_memory *)memory;
    b->mem_offset = offset;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateImage(VkDevice device, const VkImageCreateInfo *pInfo,
                                                         const VkAllocationCallbacks *pAlloc, VkImage *pImg) {
    (void)pAlloc;
    mock_image *img = (mock_image *)calloc(1u, sizeof(*img));
    if (!img) return VK_ERROR_OUT_OF_HOST_MEMORY;
    img->type = pInfo->imageType;
    img->format = pInfo->format;
    img->width = pInfo->extent.width;
    img->height = pInfo->extent.height;
    img->depth = pInfo->extent.depth;
    img->layers = pInfo->arrayLayers;
    img->elem_size = format_elem_size(pInfo->format);
    atomic_fetch_add(&((mock_device *)device)->live_objects, 1);
    *pImg = (VkImage)img;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyImage(VkDevice device, VkImage image,
                                                      const VkAllocationCallbacks *pAlloc) {
    (void)pAlloc;
    if (!image) return;
    atomic_fetch_sub(&((mock_device *)device)->live_objects, 1);
    free((void *)image);
}

static VKAPI_ATTR void VKAPI_CALL mock_vkGetImageMemoryRequirements(VkDevice device, VkImage image,
                                                                    VkMemoryRequirements *pReq) {
    (void)device;
    mock_image *img = (mock_image *)image;
    pReq->size = (uint64_t)img->width * img->height * img->depth * img->layers * img->elem_size;
    pReq->alignment = 256u;
    pReq->memoryTypeBits = 0x7u;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkBindImageMemory(VkDevice device, VkImage image, VkDeviceMemory memory,
                                                             VkDeviceSize offset) {
    (void)device;
    mock_image *img = (mock_image *)image;
    img->mem = (mock_memory *)memory;
    img->mem_offset = offset;
    return VK_SUCCESS;
}

static _Atomic int g_last_view_type = -1;

MOCK_EXPORT int garnet_mock_last_view_type(void) {
    return atomic_load(&g_last_view_type);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateImageView(VkDevice device, const VkImageViewCreateInfo *pInfo,
                                                             const VkAllocationCallbacks *pAlloc, VkImageView *pView) {
    (void)pAlloc;
    mock_image_view *v = (mock_image_view *)calloc(1u, sizeof(*v));
    if (!v) return VK_ERROR_OUT_OF_HOST_MEMORY;
    v->image = (mock_image *)pInfo->image;
    atomic_store(&g_last_view_type, (int)pInfo->viewType);
    atomic_fetch_add(&((mock_device *)device)->live_objects, 1);
    *pView = (VkImageView)v;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyImageView(VkDevice device, VkImageView view,
                                                          const VkAllocationCallbacks *pAlloc) {
    (void)pAlloc;
    if (!view) return;
    atomic_fetch_sub(&((mock_device *)device)->live_objects, 1);
    free((void *)view);
}

static _Atomic int g_live_samplers = 0;

MOCK_EXPORT int garnet_mock_live_samplers(void) {
    return atomic_load(&g_live_samplers);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateSampler(VkDevice device, const VkSamplerCreateInfo *pInfo,
                                                           const VkAllocationCallbacks *pAlloc, VkSampler *pSampler) {
    (void)pAlloc;
    mock_sampler *s = (mock_sampler *)calloc(1u, sizeof(*s));
    if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->magic = 0x534D504Cu;
    s->created_as = GARNET_MOCK_SAMPLER(pInfo->magFilter == VK_FILTER_LINEAR, pInfo->addressModeU,
                                        pInfo->unnormalizedCoordinates);
    atomic_fetch_add(&g_live_samplers, 1);
    atomic_fetch_add(&((mock_device *)device)->live_objects, 1);
    *pSampler = (VkSampler)s;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroySampler(VkDevice device, VkSampler sampler,
                                                        const VkAllocationCallbacks *pAlloc) {
    (void)pAlloc;
    if (!sampler) return;
    atomic_fetch_sub(&g_live_samplers, 1);
    atomic_fetch_sub(&((mock_device *)device)->live_objects, 1);
    free((void *)sampler);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo *pInfo,
                                                            const VkAllocationCallbacks *pAlloc,
                                                            VkDeviceMemory *pMem) {
    (void)pAlloc;
    mock_memory *m = (mock_memory *)calloc(1u, sizeof(*m));
    if (!m) return VK_ERROR_OUT_OF_HOST_MEMORY;
    m->size = pInfo->allocationSize;
    m->data = (uint8_t *)calloc(1u, (size_t)m->size);
    if (!m->data) {
        free(m);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    atomic_fetch_add(&((mock_device *)device)->live_objects, 1);
    *pMem = (VkDeviceMemory)m;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkFreeMemory(VkDevice device, VkDeviceMemory mem,
                                                    const VkAllocationCallbacks *pAlloc) {
    (void)pAlloc;
    if (!mem) return;
    mock_memory *m = (mock_memory *)mem;
    free(m->data);
    free(m);
    atomic_fetch_sub(&((mock_device *)device)->live_objects, 1);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkMapMemory(VkDevice device, VkDeviceMemory mem, VkDeviceSize offset,
                                                       VkDeviceSize size, VkMemoryMapFlags flags, void **ppData) {
    (void)device;
    (void)size;
    (void)flags;
    mock_memory *m = (mock_memory *)mem;
    if (!m || offset > m->size) return VK_ERROR_MEMORY_MAP_FAILED;
    *ppData = m->data + offset;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkUnmapMemory(VkDevice device, VkDeviceMemory mem) {
    (void)device;
    (void)mem;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo *pInfo,
                                                                const VkAllocationCallbacks *pAlloc,
                                                                VkShaderModule *pMod) {
    (void)pAlloc;
    if (!pInfo || pInfo->codeSize < 20u || (pInfo->codeSize & 3u) != 0u || !pInfo->pCode ||
        pInfo->pCode[0] != 0x07230203u) {
        return VK_ERROR_INVALID_SHADER_NV;
    }
    mock_shader_module *sm = (mock_shader_module *)calloc(1u, sizeof(*sm));
    if (!sm) return VK_ERROR_OUT_OF_HOST_MEMORY;
    sm->code_size = pInfo->codeSize;
    sm->code = (uint32_t *)malloc(pInfo->codeSize);
    if (!sm->code) {
        free(sm);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    memcpy(sm->code, pInfo->pCode, pInfo->codeSize);
    atomic_fetch_add(&((mock_device *)device)->live_objects, 1);
    *pMod = (VkShaderModule)sm;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyShaderModule(VkDevice device, VkShaderModule mod,
                                                             const VkAllocationCallbacks *pAlloc) {
    (void)pAlloc;
    if (!mod) return;
    mock_shader_module *sm = (mock_shader_module *)mod;
    free(sm->code);
    free(sm);
    atomic_fetch_sub(&((mock_device *)device)->live_objects, 1);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateDescriptorSetLayout(VkDevice device,
                                                                       const VkDescriptorSetLayoutCreateInfo *pInfo,
                                                                       const VkAllocationCallbacks *pAlloc,
                                                                       VkDescriptorSetLayout *pLayout) {
    (void)pAlloc;
    mock_desc_layout *dl = (mock_desc_layout *)calloc(1u, sizeof(*dl));
    if (!dl) return VK_ERROR_OUT_OF_HOST_MEMORY;
    dl->binding_count = pInfo->bindingCount;
    atomic_fetch_add(&((mock_device *)device)->live_objects, 1);
    *pLayout = (VkDescriptorSetLayout)dl;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyDescriptorSetLayout(VkDevice device, VkDescriptorSetLayout layout,
                                                                    const VkAllocationCallbacks *pAlloc) {
    (void)pAlloc;
    if (!layout) return;
    atomic_fetch_sub(&((mock_device *)device)->live_objects, 1);
    free((void *)layout);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreatePipelineLayout(VkDevice device,
                                                                  const VkPipelineLayoutCreateInfo *pInfo,
                                                                  const VkAllocationCallbacks *pAlloc,
                                                                  VkPipelineLayout *pLayout) {
    (void)pAlloc;
    mock_pipeline_layout *pl = (mock_pipeline_layout *)calloc(1u, sizeof(*pl));
    if (!pl) return VK_ERROR_OUT_OF_HOST_MEMORY;
    if (pInfo->pushConstantRangeCount > 0u && pInfo->pPushConstantRanges) {
        pl->push_size = pInfo->pPushConstantRanges[0].size;
    }
    atomic_fetch_add(&((mock_device *)device)->live_objects, 1);
    *pLayout = (VkPipelineLayout)pl;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyPipelineLayout(VkDevice device, VkPipelineLayout layout,
                                                               const VkAllocationCallbacks *pAlloc) {
    (void)pAlloc;
    if (!layout) return;
    atomic_fetch_sub(&((mock_device *)device)->live_objects, 1);
    free((void *)layout);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateDescriptorPool(VkDevice device,
                                                                  const VkDescriptorPoolCreateInfo *pInfo,
                                                                  const VkAllocationCallbacks *pAlloc,
                                                                  VkDescriptorPool *pPool) {
    (void)pInfo;
    (void)pAlloc;
    atomic_fetch_add(&((mock_device *)device)->live_objects, 1);
    *pPool = (VkDescriptorPool)calloc(1u, 16u);
    return *pPool ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyDescriptorPool(VkDevice device, VkDescriptorPool pool,
                                                               const VkAllocationCallbacks *pAlloc) {
    (void)pAlloc;
    if (!pool) return;
    atomic_fetch_sub(&((mock_device *)device)->live_objects, 1);
    free((void *)pool);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkAllocateDescriptorSets(VkDevice device,
                                                                    const VkDescriptorSetAllocateInfo *pInfo,
                                                                    VkDescriptorSet *pSets) {
    mock_device *dev = (mock_device *)device;
    for (uint32_t i = 0u; i < pInfo->descriptorSetCount; ++i) {
        pSets[i] = (VkDescriptorSet)calloc(1u, sizeof(mock_desc_set));
        if (!pSets[i]) return VK_ERROR_OUT_OF_HOST_MEMORY;
        atomic_fetch_add(&dev->live_objects, 1);
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkFreeDescriptorSets(VkDevice device, VkDescriptorPool pool, uint32_t count,
                                                                const VkDescriptorSet *pSets) {
    (void)pool;
    mock_device *dev = (mock_device *)device;
    for (uint32_t i = 0u; i < count; ++i) {
        if (pSets[i]) {
            atomic_fetch_sub(&dev->live_objects, 1);
            free((void *)pSets[i]);
        }
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkUpdateDescriptorSets(VkDevice device, uint32_t writeCount,
                                                              const VkWriteDescriptorSet *pWrites, uint32_t copyCount,
                                                              const VkCopyDescriptorSet *pCopies) {
    (void)device;
    (void)copyCount;
    (void)pCopies;
    for (uint32_t i = 0u; i < writeCount; ++i) {
        mock_desc_set *ds = (mock_desc_set *)pWrites[i].dstSet;
        const uint32_t b = pWrites[i].dstBinding;
        if (!ds || b >= MOCK_MAX_BINDINGS) continue;
        ds->bindings[b].bound = true;
        ds->bindings[b].type = pWrites[i].descriptorType;
        if (pWrites[i].pBufferInfo) {
            ds->bindings[b].buf = (mock_buffer *)pWrites[i].pBufferInfo[0].buffer;
            ds->bindings[b].offset = pWrites[i].pBufferInfo[0].offset;
            ds->bindings[b].range = pWrites[i].pBufferInfo[0].range;
        }
        if (pWrites[i].pImageInfo) {
            ds->bindings[b].view = (mock_image_view *)pWrites[i].pImageInfo[0].imageView;
            const mock_sampler *ms = (const mock_sampler *)pWrites[i].pImageInfo[0].sampler;
            ds->bindings[b].sampler = ms ? ms->created_as : 0u;
        }
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateComputePipelines(VkDevice device, VkPipelineCache cache,
                                                                    uint32_t count,
                                                                    const VkComputePipelineCreateInfo *pInfos,
                                                                    const VkAllocationCallbacks *pAlloc,
                                                                    VkPipeline *pPipelines) {
    (void)cache;
    (void)pAlloc;
    mock_device *dev = (mock_device *)device;
    for (uint32_t i = 0u; i < count; ++i) {
        mock_pipeline *p = (mock_pipeline *)calloc(1u, sizeof(*p));
        if (!p) return VK_ERROR_OUT_OF_HOST_MEMORY;
        snprintf(p->entry_name, sizeof(p->entry_name), "%s", pInfos[i].stage.pName ? pInfos[i].stage.pName : "");
        const VkSpecializationInfo *si = pInfos[i].stage.pSpecializationInfo;
        if (si) {
            p->spec_count = si->mapEntryCount;
            for (uint32_t k = 0u; k < si->mapEntryCount && k < GARNET_MOCK_MAX_SPEC; ++k) {
                const VkSpecializationMapEntry *me = &si->pMapEntries[k];
                p->spec_id[k] = me->constantID;
                memcpy(&p->spec_value[k], (const uint8_t *)si->pData + me->offset,
                       me->size < sizeof(uint32_t) ? me->size : sizeof(uint32_t));
            }
        }
        atomic_fetch_add(&dev->live_objects, 1);
        pPipelines[i] = (VkPipeline)p;
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyPipeline(VkDevice device, VkPipeline pipeline,
                                                         const VkAllocationCallbacks *pAlloc) {
    (void)pAlloc;
    if (!pipeline) return;
    atomic_fetch_sub(&((mock_device *)device)->live_objects, 1);
    free((void *)pipeline);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateQueryPool(VkDevice device, const VkQueryPoolCreateInfo *pInfo,
                                                             const VkAllocationCallbacks *pAlloc,
                                                             VkQueryPool *pPool) {
    (void)pAlloc;
    mock_query_pool *qp = (mock_query_pool *)calloc(1u, sizeof(*qp));
    if (!qp) return VK_ERROR_OUT_OF_HOST_MEMORY;
    qp->count = pInfo->queryCount;
    atomic_fetch_add(&((mock_device *)device)->live_objects, 1);
    *pPool = (VkQueryPool)qp;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyQueryPool(VkDevice device, VkQueryPool pool,
                                                          const VkAllocationCallbacks *pAlloc) {
    (void)pAlloc;
    if (!pool) return;
    atomic_fetch_sub(&((mock_device *)device)->live_objects, 1);
    free((void *)pool);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkGetQueryPoolResults(VkDevice device, VkQueryPool pool, uint32_t first,
                                                                 uint32_t count, size_t dataSize, void *pData,
                                                                 VkDeviceSize stride, VkQueryResultFlags flags) {
    (void)device;
    (void)flags;
    mock_query_pool *qp = (mock_query_pool *)pool;
    if (!qp || !pData || first + count > 16u || dataSize < count * stride) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    for (uint32_t i = 0u; i < count; ++i) {
        memcpy((uint8_t *)pData + i * stride, &qp->values[first + i], sizeof(uint64_t));
    }
    return VK_SUCCESS;
}

/* Command recording */

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdBindPipeline(VkCommandBuffer cmd, VkPipelineBindPoint bp, VkPipeline p) {
    (void)bp;
    ((mock_cmd_buf *)cmd)->cur_pipeline = (mock_pipeline *)p;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdBindDescriptorSets(VkCommandBuffer cmd, VkPipelineBindPoint bp,
                                                               VkPipelineLayout layout, uint32_t firstSet,
                                                               uint32_t setCount, const VkDescriptorSet *pSets,
                                                               uint32_t dynCount, const uint32_t *pDynOffsets) {
    (void)bp;
    (void)layout;
    (void)dynCount;
    (void)pDynOffsets;
    for (uint32_t i = 0u; pSets && i < setCount && firstSet + i < GARNET_MOCK_MAX_SETS; ++i) {
        ((mock_cmd_buf *)cmd)->cur_desc_sets[firstSet + i] = (mock_desc_set *)pSets[i];
    }
}

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdPushConstants(VkCommandBuffer cmd, VkPipelineLayout layout,
                                                          VkShaderStageFlags stages, uint32_t offset, uint32_t size,
                                                          const void *pValues) {
    (void)layout;
    (void)stages;
    mock_cmd_buf *cb = (mock_cmd_buf *)cmd;
    if (offset + size <= MOCK_MAX_PUSH && pValues) {
        memcpy(cb->cur_push + offset, pValues, size);
        if (offset + size > cb->cur_push_size) cb->cur_push_size = offset + size;
    }
}

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdDispatch(VkCommandBuffer cmd, uint32_t gx, uint32_t gy, uint32_t gz) {
    mock_cmd_buf *cb = (mock_cmd_buf *)cmd;
    if (cb->cmd_count >= MOCK_MAX_CMDS) return;
    mock_cmd_entry *e = &cb->cmds[cb->cmd_count++];
    memset(e, 0, sizeof(*e));
    e->op = MOCK_OP_DISPATCH;
    e->pipeline = cb->cur_pipeline;
    memcpy(e->desc_sets, cb->cur_desc_sets, sizeof(e->desc_sets));
    e->push_size = cb->cur_push_size;
    if (e->push_size > 0u) memcpy(e->push_data, cb->cur_push, e->push_size);
    e->gx = gx;
    e->gy = gy;
    e->gz = gz;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdCopyBuffer(VkCommandBuffer cmd, VkBuffer src, VkBuffer dst,
                                                       uint32_t regionCount, const VkBufferCopy *pRegions) {
    mock_cmd_buf *cb = (mock_cmd_buf *)cmd;
    for (uint32_t i = 0u; i < regionCount && cb->cmd_count < MOCK_MAX_CMDS; ++i) {
        mock_cmd_entry *e = &cb->cmds[cb->cmd_count++];
        memset(e, 0, sizeof(*e));
        e->op = MOCK_OP_COPY_BUF;
        e->src_buf = (mock_buffer *)src;
        e->dst_buf = (mock_buffer *)dst;
        e->src_off = pRegions[i].srcOffset;
        e->dst_off = pRegions[i].dstOffset;
        e->size = pRegions[i].size;
    }
}

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdFillBuffer(VkCommandBuffer cmd, VkBuffer dst, VkDeviceSize offset,
                                                       VkDeviceSize size, uint32_t data) {
    mock_cmd_buf *cb = (mock_cmd_buf *)cmd;
    if (cb->cmd_count >= MOCK_MAX_CMDS) return;
    mock_cmd_entry *e = &cb->cmds[cb->cmd_count++];
    memset(e, 0, sizeof(*e));
    e->op = MOCK_OP_FILL_BUF;
    e->dst_buf = (mock_buffer *)dst;
    e->dst_off = offset;
    e->size = size;
    e->fill_word = data;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdCopyBufferToImage(VkCommandBuffer cmd, VkBuffer src, VkImage dst,
                                                              VkImageLayout layout, uint32_t regionCount,
                                                              const VkBufferImageCopy *pRegions) {
    (void)layout;
    mock_cmd_buf *cb = (mock_cmd_buf *)cmd;
    for (uint32_t i = 0u; i < regionCount && cb->cmd_count < MOCK_MAX_CMDS; ++i) {
        mock_cmd_entry *e = &cb->cmds[cb->cmd_count++];
        memset(e, 0, sizeof(*e));
        e->op = MOCK_OP_COPY_BUF_TO_IMG;
        e->src_buf = (mock_buffer *)src;
        e->dst_img = (mock_image *)dst;
        e->bic = pRegions[i];
    }
}

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdCopyImageToBuffer(VkCommandBuffer cmd, VkImage src, VkImageLayout layout,
                                                              VkBuffer dst, uint32_t regionCount,
                                                              const VkBufferImageCopy *pRegions) {
    (void)layout;
    mock_cmd_buf *cb = (mock_cmd_buf *)cmd;
    for (uint32_t i = 0u; i < regionCount && cb->cmd_count < MOCK_MAX_CMDS; ++i) {
        mock_cmd_entry *e = &cb->cmds[cb->cmd_count++];
        memset(e, 0, sizeof(*e));
        e->op = MOCK_OP_COPY_IMG_TO_BUF;
        e->src_img = (mock_image *)src;
        e->dst_buf = (mock_buffer *)dst;
        e->bic = pRegions[i];
    }
}

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdCopyImage(VkCommandBuffer cmd, VkImage src, VkImageLayout srcLayout,
                                                      VkImage dst, VkImageLayout dstLayout, uint32_t regionCount,
                                                      const VkImageCopy *pRegions) {
    (void)srcLayout;
    (void)dstLayout;
    mock_cmd_buf *cb = (mock_cmd_buf *)cmd;
    for (uint32_t i = 0u; i < regionCount && cb->cmd_count < MOCK_MAX_CMDS; ++i) {
        mock_cmd_entry *e = &cb->cmds[cb->cmd_count++];
        memset(e, 0, sizeof(*e));
        e->op = MOCK_OP_COPY_IMG;
        e->src_img = (mock_image *)src;
        e->dst_img = (mock_image *)dst;
        e->ic = pRegions[i];
    }
}

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdPipelineBarrier(
    VkCommandBuffer cmd, VkPipelineStageFlags s1, VkPipelineStageFlags s2, VkDependencyFlags df, uint32_t mc,
    const VkMemoryBarrier *mb, uint32_t bmc, const VkBufferMemoryBarrier *bmb, uint32_t imc,
    const VkImageMemoryBarrier *imb) {
    (void)cmd;
    (void)s1;
    (void)s2;
    (void)df;
    (void)mc;
    (void)mb;
    (void)bmc;
    (void)bmb;
    for (uint32_t i = 0u; i < imc; ++i) {
        mock_image *img = (mock_image *)imb[i].image;
        if (imb[i].newLayout == VK_IMAGE_LAYOUT_GENERAL && imb[i].subresourceRange.layerCount == img->layers) img->general = true;
    }
}

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdResetQueryPool(VkCommandBuffer cmd, VkQueryPool pool, uint32_t first,
                                                           uint32_t count) {
    (void)cmd;
    mock_query_pool *qp = (mock_query_pool *)pool;
    for (uint32_t i = 0u; i < count && first + i < 16u; ++i) qp->values[first + i] = 0u;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdWriteTimestamp(VkCommandBuffer cmd, VkPipelineStageFlagBits stage,
                                                           VkQueryPool pool, uint32_t query) {
    (void)stage;
    mock_cmd_buf *cb = (mock_cmd_buf *)cmd;
    if (cb->cmd_count >= MOCK_MAX_CMDS) return;
    mock_cmd_entry *e = &cb->cmds[cb->cmd_count++];
    memset(e, 0, sizeof(*e));
    e->op = MOCK_OP_WRITE_TS;
    e->qpool = (mock_query_pool *)pool;
    e->query_idx = query;
}

/* Command execution on submit */

/* Row y of slice z of a copy region; NULL where Vulkan does not allow the copy. */
static uint8_t *image_row(const mock_image *img, const VkImageSubresourceLayers *sub, VkOffset3D at, VkExtent3D x,
                          uint32_t z, uint32_t y) {
    if (!img || !img->mem || !img->general) return NULL;
    if (sub->layerCount == 0u || sub->baseArrayLayer + sub->layerCount > img->layers) return NULL;
    if (img->type != VK_IMAGE_TYPE_3D && (at.z != 0 || x.depth != 1u)) return NULL;
    if (img->type == VK_IMAGE_TYPE_1D && (at.y != 0 || x.height != 1u)) return NULL;
    if ((uint32_t)at.x + x.width > img->width || (uint32_t)at.y + x.height > img->height ||
        (uint32_t)at.z + x.depth > img->depth) {
        return NULL;
    }
    const uint32_t slice = (uint32_t)at.z + sub->baseArrayLayer + z;
    return img->mem->data + img->mem_offset +
           ((size_t)(slice * img->height + (uint32_t)at.y + y) * img->width + (uint32_t)at.x) * img->elem_size;
}

static void exec_cmd_entry(mock_device *dev, const mock_cmd_entry *e) {
    switch (e->op) {
        case MOCK_OP_WRITE_TS:
            if (e->qpool && e->query_idx < 16u) {
                e->qpool->values[e->query_idx] = atomic_fetch_add(&dev->clock_ticks, 250ull);
            }
            break;
        case MOCK_OP_COPY_BUF:
            g_buffer_copies++;
            if (e->src_buf && e->dst_buf && e->src_buf->mem && e->dst_buf->mem) {
                memcpy(e->dst_buf->mem->data + e->dst_buf->mem_offset + e->dst_off,
                       e->src_buf->mem->data + e->src_buf->mem_offset + e->src_off, (size_t)e->size);
            }
            atomic_fetch_add(&dev->clock_ticks, 500ull);
            break;
        case MOCK_OP_FILL_BUF:
            if (e->dst_buf && e->dst_buf->mem) {
                uint8_t *p = e->dst_buf->mem->data + e->dst_buf->mem_offset + e->dst_off;
                for (uint64_t off = 0u; off + 4u <= e->size; off += 4u) {
                    memcpy(p + off, &e->fill_word, 4u);
                }
            }
            atomic_fetch_add(&dev->clock_ticks, 500ull);
            break;
        case MOCK_OP_COPY_BUF_TO_IMG:
        case MOCK_OP_COPY_IMG_TO_BUF: {
            const bool to_image = e->op == MOCK_OP_COPY_BUF_TO_IMG;
            mock_image *img = to_image ? e->dst_img : e->src_img;
            mock_buffer *buf = to_image ? e->src_buf : e->dst_buf;
            const VkImageSubresourceLayers *sub = &e->bic.imageSubresource;
            const VkExtent3D x = e->bic.imageExtent;
            assert(e->bic.bufferOffset % img->elem_size == 0u); /* Vulkan requires a whole number of texels */
            uint8_t *linear = buf && buf->mem ? buf->mem->data + buf->mem_offset + e->bic.bufferOffset : NULL;
            for (uint32_t z = 0u; linear && z < x.depth * sub->layerCount; ++z) {
                for (uint32_t y = 0u; y < x.height; ++y) {
                    uint8_t *texels = image_row(img, sub, e->bic.imageOffset, x, z, y);
                    uint8_t *row = linear + (size_t)(z * x.height + y) * x.width * img->elem_size;
                    if (texels) memcpy(to_image ? texels : row, to_image ? row : texels, (size_t)x.width * img->elem_size);
                }
            }
            atomic_fetch_add(&dev->clock_ticks, 600ull);
            break;
        }
        case MOCK_OP_COPY_IMG: {
            const VkExtent3D x = e->ic.extent;
            const uint32_t src_layers = e->ic.srcSubresource.layerCount, dst_layers = e->ic.dstSubresource.layerCount;
            const uint32_t slices = x.depth > src_layers ? x.depth : src_layers;
            for (uint32_t z = 0u; z < slices; ++z) {
                for (uint32_t y = 0u; y < x.height; ++y) {
                    VkExtent3D sx = x, dx = x;
                    if (src_layers > 1u) sx.depth = 1u; /* layers on one side may pair with depth on the other */
                    if (dst_layers > 1u) dx.depth = 1u;
                    const uint8_t *from = image_row(e->src_img, &e->ic.srcSubresource, e->ic.srcOffset, sx, z, y);
                    uint8_t *to = image_row(e->dst_img, &e->ic.dstSubresource, e->ic.dstOffset, dx, z, y);
                    if (from && to) memcpy(to, from, (size_t)x.width * e->src_img->elem_size);
                }
            }
            atomic_fetch_add(&dev->clock_ticks, 600ull);
            break;
        }
        case MOCK_OP_DISPATCH:
            log_dispatch(e);
            if (e->pipeline && strcmp(e->pipeline->entry_name, "vec_add_scale") == 0 && e->desc_sets[0] &&
                e->desc_sets[0]->bindings[0].bound && e->desc_sets[0]->bindings[1].bound && e->desc_sets[0]->bindings[2].bound &&
                e->push_size >= 8u) {
                uint32_t count = 0u;
                float scale = 1.0f;
                memcpy(&count, e->push_data + 0u, 4u);
                memcpy(&scale, e->push_data + 4u, 4u);
                const mock_desc_binding *ba = &e->desc_sets[0]->bindings[0];
                const mock_desc_binding *bb = &e->desc_sets[0]->bindings[1];
                const mock_desc_binding *bc = &e->desc_sets[0]->bindings[2];
                if (ba->buf && bb->buf && bc->buf && ba->buf->mem && bb->buf->mem && bc->buf->mem) {
                    const float *fa = (const float *)(ba->buf->mem->data + ba->buf->mem_offset + ba->offset);
                    const float *fb = (const float *)(bb->buf->mem->data + bb->buf->mem_offset + bb->offset);
                    float *fc = (float *)(bc->buf->mem->data + bc->buf->mem_offset + bc->offset);
                    const uint64_t max_n = bc->range / sizeof(float);
                    const uint64_t n = (uint64_t)count < max_n ? (uint64_t)count : max_n;
                    for (uint64_t i = 0u; i < n; ++i) {
                        fc[i] = (fa[i] + fb[i]) * scale;
                    }
                }
            }
            atomic_fetch_add(&dev->clock_ticks, 1200ull);
            break;
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkQueueSubmit(VkQueue queue, uint32_t submitCount,
                                                        const VkSubmitInfo *pSubmits, VkFence fence) {
    (void)fence;
    mock_device *dev = (mock_device *)queue;
    for (uint32_t s = 0u; s < submitCount; ++s) {
        for (uint32_t c = 0u; c < pSubmits[s].commandBufferCount; ++c) {
            mock_cmd_buf *cb = (mock_cmd_buf *)pSubmits[s].pCommandBuffers[c];
            for (uint32_t k = 0u; k < cb->cmd_count; ++k) {
                exec_cmd_entry(dev, &cb->cmds[k]);
            }
        }
    }
    return VK_SUCCESS;
}

/* Dispatch resolvers */

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_vkGetDeviceProcAddr(VkDevice device, const char *pName) {
    (void)device;
    if (!pName) return NULL;
#define MAP(fn) \
    if (strcmp(pName, #fn) == 0) return (PFN_vkVoidFunction)&mock_##fn
    MAP(vkDestroyDevice);
    MAP(vkGetDeviceQueue);
    MAP(vkQueueSubmit);
    MAP(vkQueueWaitIdle);
    MAP(vkDeviceWaitIdle);
    MAP(vkCreateCommandPool);
    MAP(vkDestroyCommandPool);
    MAP(vkAllocateCommandBuffers);
    MAP(vkFreeCommandBuffers);
    MAP(vkBeginCommandBuffer);
    MAP(vkEndCommandBuffer);
    MAP(vkCreateFence);
    MAP(vkDestroyFence);
    MAP(vkWaitForFences);
    MAP(vkCreateBuffer);
    MAP(vkDestroyBuffer);
    MAP(vkGetBufferMemoryRequirements);
    MAP(vkBindBufferMemory);
    MAP(vkCreateImage);
    MAP(vkDestroyImage);
    MAP(vkGetImageMemoryRequirements);
    MAP(vkBindImageMemory);
    MAP(vkCreateImageView);
    MAP(vkDestroyImageView);
    MAP(vkCreateSampler);
    MAP(vkDestroySampler);
    MAP(vkAllocateMemory);
    MAP(vkFreeMemory);
    MAP(vkMapMemory);
    MAP(vkUnmapMemory);
    MAP(vkCreateShaderModule);
    MAP(vkDestroyShaderModule);
    MAP(vkCreateDescriptorSetLayout);
    MAP(vkDestroyDescriptorSetLayout);
    MAP(vkCreatePipelineLayout);
    MAP(vkDestroyPipelineLayout);
    MAP(vkCreateDescriptorPool);
    MAP(vkDestroyDescriptorPool);
    MAP(vkAllocateDescriptorSets);
    MAP(vkFreeDescriptorSets);
    MAP(vkUpdateDescriptorSets);
    MAP(vkCreateComputePipelines);
    MAP(vkDestroyPipeline);
    MAP(vkCreateQueryPool);
    MAP(vkDestroyQueryPool);
    MAP(vkGetQueryPoolResults);
    MAP(vkCmdBindPipeline);
    MAP(vkCmdBindDescriptorSets);
    MAP(vkCmdPushConstants);
    MAP(vkCmdDispatch);
    MAP(vkCmdCopyBuffer);
    MAP(vkCmdFillBuffer);
    MAP(vkCmdCopyBufferToImage);
    MAP(vkCmdCopyImageToBuffer);
    MAP(vkCmdCopyImage);
    MAP(vkCmdPipelineBarrier);
    MAP(vkCmdResetQueryPool);
    MAP(vkCmdWriteTimestamp);
#undef MAP
    return NULL;
}

MOCK_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName) {
    (void)instance;
    if (!pName) return NULL;
#define MAP(fn) \
    if (strcmp(pName, #fn) == 0) return (PFN_vkVoidFunction)&mock_##fn
    MAP(vkCreateInstance);
    MAP(vkDestroyInstance);
    MAP(vkEnumeratePhysicalDevices);
    MAP(vkGetPhysicalDeviceProperties);
    MAP(vkGetPhysicalDeviceProperties2);
    MAP(vkGetPhysicalDeviceFeatures);
    MAP(vkGetPhysicalDeviceFeatures2);
    MAP(vkGetPhysicalDeviceMemoryProperties);
    MAP(vkGetPhysicalDeviceQueueFamilyProperties);
    MAP(vkEnumerateDeviceExtensionProperties);
    MAP(vkCreateDevice);
    MAP(vkGetDeviceProcAddr);
#undef MAP
    return NULL;
}

MOCK_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *pName) {
    return vk_icdGetInstanceProcAddr(instance, pName);
}
