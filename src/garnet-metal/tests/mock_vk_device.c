/*
 * mock_vk_device.c - Deterministic in-process Mock VkDevice implementation.
 */
#include "mock_vk_device.h"
#include "core/gm_vk_device.h"

static mock_vk_state_t *g_mock = NULL;

enum {
    MOCK_OBJ_BUF    = 1u,
    MOCK_OBJ_MEM    = 2u,
    MOCK_OBJ_IMG    = 3u,
    MOCK_OBJ_PIPE   = 4u,
    MOCK_OBJ_SMP    = 5u,
    MOCK_OBJ_SEM    = 6u,
    MOCK_OBJ_PC     = 7u,
    MOCK_OBJ_SHADER = 8u,
    MOCK_OBJ_PBIN   = 9u,
};

void mock_vk_bind_current(mock_vk_state_t *st) { g_mock = st; }

void mock_vk_init(mock_vk_state_t *st) {
    memset(st, 0, sizeof(*st));
    pthread_mutex_init(&st->mu, NULL);
    st->next_handle = 0x10000u;
    st->vram_heap_bytes = 16ull << 30;
    st->gtt_heap_bytes  = 8ull << 30;
    st->bar0_bytes      = 16ull << 30;
    st->enable_all_v14_features = true;
    st->mock_clock_ns = UINT64_C(10000000000);
    g_mock = st;
}

void mock_vk_destroy(mock_vk_state_t *st) {
    if (!st) return;
    pthread_mutex_lock(&st->mu);
    for (uint32_t i = 0u; i < st->obj_count; ++i) {
        free(st->objs[i].host_backing);
        st->objs[i].host_backing = NULL;
    }
    pthread_mutex_unlock(&st->mu);
    pthread_mutex_destroy(&st->mu);
    if (g_mock == st) g_mock = NULL;
}

void mock_vk_unset_env(mock_vk_state_t *st, const char *key) {
    if (!st || !key) return;
    for (uint32_t i = 0u; i < st->env_count; ++i) {
        if (strcmp(st->env_keys[i], key) == 0) {
            for (uint32_t j = i + 1u; j < st->env_count; ++j) {
                memcpy(st->env_keys_buf[j - 1u], st->env_keys_buf[j], sizeof(st->env_keys_buf[0]));
                memcpy(st->env_vals_buf[j - 1u], st->env_vals_buf[j], sizeof(st->env_vals_buf[0]));
                st->env_keys[j - 1u] = st->env_keys_buf[j - 1u];
                st->env_vals[j - 1u] = st->env_vals_buf[j - 1u];
            }
            st->env_count--;
            st->env_keys[st->env_count] = NULL;
            st->env_vals[st->env_count] = NULL;
            return;
        }
    }
}

const char *mock_vk_get_env(const mock_vk_state_t *st, const char *key) {
    if (!st || !key) return NULL;
    for (uint32_t i = 0u; i < st->env_count; ++i) {
        if (strcmp(st->env_keys[i], key) == 0) return st->env_vals[i];
    }
    return NULL;
}

void mock_vk_set_env(mock_vk_state_t *st, const char *key, const char *val) {
    if (!st || !key) return;
    if (!val) {
        mock_vk_unset_env(st, key);
        return;
    }
    for (uint32_t i = 0u; i < st->env_count; ++i) {
        if (strcmp(st->env_keys[i], key) == 0) {
            snprintf(st->env_vals_buf[i], sizeof(st->env_vals_buf[i]), "%s", val);
            st->env_vals[i] = st->env_vals_buf[i];
            return;
        }
    }
    if (st->env_count < 16u) {
        uint32_t idx = st->env_count++;
        snprintf(st->env_keys_buf[idx], sizeof(st->env_keys_buf[idx]), "%s", key);
        snprintf(st->env_vals_buf[idx], sizeof(st->env_vals_buf[idx]), "%s", val);
        st->env_keys[idx] = st->env_keys_buf[idx];
        st->env_vals[idx] = st->env_vals_buf[idx];
    }
}

static uintptr_t mock_alloc_obj(uint32_t kind, uint64_t size, void *backing) {
    pthread_mutex_lock(&g_mock->mu);
    uintptr_t h = g_mock->next_handle;
    g_mock->next_handle += 0x100u;
    for (uint32_t i = 0u; i < g_mock->obj_count; ++i) {
        if (!g_mock->objs[i].live) {
            g_mock->objs[i] = (mock_vk_obj_t){ h, kind, size, backing, true };
            pthread_mutex_unlock(&g_mock->mu);
            return h;
        }
    }
    if (g_mock->obj_count < MOCK_VK_MAX_HANDLES) {
        g_mock->objs[g_mock->obj_count++] = (mock_vk_obj_t){ h, kind, size, backing, true };
    }
    pthread_mutex_unlock(&g_mock->mu);
    return h;
}

static void mock_free_obj(uintptr_t h, uint32_t kind) {
    if (!h || !g_mock) return;
    pthread_mutex_lock(&g_mock->mu);
    bool found = false;
    for (uint32_t i = 0u; i < g_mock->obj_count; ++i) {
        if (g_mock->objs[i].handle == h && g_mock->objs[i].kind == kind) {
            if (!g_mock->objs[i].live) {
                g_mock->double_free_errors++;
            } else {
                free(g_mock->objs[i].host_backing);
                g_mock->objs[i].host_backing = NULL;
                g_mock->objs[i].live = false;
            }
            found = true;
            break;
        }
    }
    if (!found) g_mock->double_free_errors++;
    pthread_mutex_unlock(&g_mock->mu);
}

static mock_vk_obj_t *mock_find_obj_locked(uintptr_t h, uint32_t kind) {
    for (uint32_t i = 0u; i < g_mock->obj_count; ++i) {
        if (g_mock->objs[i].live && g_mock->objs[i].handle == h && g_mock->objs[i].kind == kind)
            return &g_mock->objs[i];
    }
    return NULL;
}

uint32_t mock_vk_live_count(mock_vk_state_t *st, uint32_t kind) {
    uint32_t n = 0u;
    pthread_mutex_lock(&st->mu);
    for (uint32_t i = 0u; i < st->obj_count; ++i) {
        if (st->objs[i].live && (kind == 0u || st->objs[i].kind == kind)) n++;
    }
    pthread_mutex_unlock(&st->mu);
    return n;
}

bool mock_vk_assert_no_leaks(mock_vk_state_t *st) {
    return mock_vk_live_count(st, 0u) == 0u && st->double_free_errors == 0u;
}

/* ---- Mock Vulkan entry points ---- */

static VKAPI_ATTR VkResult VKAPI_CALL mv_create_instance(
    const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *ac, VkInstance *out) {
    (void)ci; (void)ac;
    *out = (VkInstance)(uintptr_t)0x1001u;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mv_destroy_instance(VkInstance i, const VkAllocationCallbacks *ac) {
    (void)i; (void)ac;
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_enum_pds(VkInstance i, uint32_t *cnt, VkPhysicalDevice *out) {
    (void)i;
    if (!out) { *cnt = 1u; return VK_SUCCESS; }
    if (*cnt >= 1u) { out[0] = (VkPhysicalDevice)(uintptr_t)0x2001u; *cnt = 1u; }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mv_pd_props(VkPhysicalDevice pd, VkPhysicalDeviceProperties *p) {
    (void)pd;
    memset(p, 0, sizeof(*p));
    p->apiVersion = VK_API_VERSION_1_4;
    p->vendorID = 0x1002u;
    p->deviceID = 0x7590u;
    snprintf(p->deviceName, sizeof(p->deviceName), "Mock RDNA4 GFX12");
    for (uint32_t i = 0u; i < VK_UUID_SIZE; ++i) p->pipelineCacheUUID[i] = (uint8_t)(0xA0u + i);
    p->limits.maxImageDimension2D = 16384u;
    p->limits.maxImageDimension3D = 2048u;
    p->limits.maxImageArrayLayers = 2048u;
    p->limits.minStorageBufferOffsetAlignment = 16u;
    p->limits.maxSamplerAllocationCount = 65536u;
    p->limits.maxComputeWorkGroupInvocations = 1024u;
    p->limits.maxBoundDescriptorSets = 8u;
    p->limits.maxTessellationGenerationLevel = 64u;
    p->limits.maxTessellationPatchSize = 32u;
    p->limits.timestampComputeAndGraphics = VK_TRUE;
    p->limits.timestampPeriod = 10.0f;
    p->limits.bufferImageGranularity = 1u;
}

static VKAPI_ATTR void VKAPI_CALL mv_pd_props2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *p2) {
    mv_pd_props(pd, &p2->properties);
    for (VkBaseOutStructure *n = (VkBaseOutStructure *)p2->pNext; n; n = n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES) {
            VkPhysicalDeviceVulkan11Properties *vp = (VkPhysicalDeviceVulkan11Properties *)n;
            vp->subgroupSize = 32u;
            vp->subgroupSupportedOperations = VK_SUBGROUP_FEATURE_BASIC_BIT |
                VK_SUBGROUP_FEATURE_ARITHMETIC_BIT | VK_SUBGROUP_FEATURE_QUAD_BIT;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES) {
            VkPhysicalDeviceVulkan13Properties *vp = (VkPhysicalDeviceVulkan13Properties *)n;
            vp->minSubgroupSize = 32u;
            vp->maxSubgroupSize = 64u;
            vp->maxComputeWorkgroupSubgroups = 32u;
            vp->requiredSubgroupSizeStages = VK_SHADER_STAGE_COMPUTE_BIT;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES) {
            VkPhysicalDeviceMaintenance3Properties *mp = (VkPhysicalDeviceMaintenance3Properties *)n;
            mp->maxPerSetDescriptors = 1000000u;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_GENERATED_COMMANDS_PROPERTIES_EXT) {
            VkPhysicalDeviceDeviceGeneratedCommandsPropertiesEXT *dp =
                (VkPhysicalDeviceDeviceGeneratedCommandsPropertiesEXT *)n;
            dp->maxIndirectPipelineCount = 1024u;
            dp->maxIndirectSequenceCount = 65536u;
            dp->maxIndirectCommandsTokenCount = 16u;
            dp->maxIndirectCommandsIndirectStride = 2048u;
            dp->maxIndirectCommandsTokenOffset = 2048u;
            dp->supportedIndirectCommandsShaderStagesPipelineBinding = VK_SHADER_STAGE_COMPUTE_BIT;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT) {
            VkPhysicalDeviceSampleLocationsPropertiesEXT *sp =
                (VkPhysicalDeviceSampleLocationsPropertiesEXT *)n;
            sp->sampleLocationSampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT) {
            VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT *vp =
                (VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT *)n;
            vp->maxVertexAttribDivisor = UINT32_MAX;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_PROPERTIES_KHR) {
            VkPhysicalDeviceCooperativeMatrixPropertiesKHR *cp =
                (VkPhysicalDeviceCooperativeMatrixPropertiesKHR *)n;
            cp->cooperativeMatrixSupportedStages = VK_SHADER_STAGE_COMPUTE_BIT;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_PROPERTIES_EXT) {
            VkPhysicalDeviceMeshShaderPropertiesEXT *mp =
                (VkPhysicalDeviceMeshShaderPropertiesEXT *)n;
            mp->maxTaskPayloadSize = 16384u;
            mp->maxMeshOutputVertices = 256u;
            mp->maxMeshOutputPrimitives = 512u;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR) {
            VkPhysicalDeviceAccelerationStructurePropertiesKHR *ap =
                (VkPhysicalDeviceAccelerationStructurePropertiesKHR *)n;
            ap->minAccelerationStructureScratchOffsetAlignment = 128u;
            ap->maxGeometryCount = 16777215u;
            ap->maxInstanceCount = 16777215u;
            ap->maxPrimitiveCount = 536870911u;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR) {
            VkPhysicalDeviceRayTracingPipelinePropertiesKHR *rp =
                (VkPhysicalDeviceRayTracingPipelinePropertiesKHR *)n;
            rp->maxRayRecursionDepth = 31u;
            rp->maxRayDispatchInvocationCount = 1073741824u;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT) {
            VkPhysicalDeviceDescriptorBufferPropertiesEXT *dbp =
                (VkPhysicalDeviceDescriptorBufferPropertiesEXT *)n;
            dbp->descriptorBufferOffsetAlignment = 64u;
            dbp->maxDescriptorBufferBindings = 32u;
            dbp->maxResourceDescriptorBufferBindings = 32u;
            dbp->maxSamplerDescriptorBufferBindings = 32u;
            dbp->samplerDescriptorSize = 16u;
            dbp->combinedImageSamplerDescriptorSize = 48u;
            dbp->sampledImageDescriptorSize = 32u;
            dbp->storageImageDescriptorSize = 32u;
            dbp->uniformTexelBufferDescriptorSize = 16u;
            dbp->storageTexelBufferDescriptorSize = 16u;
            dbp->uniformBufferDescriptorSize = 16u;
            dbp->storageBufferDescriptorSize = 16u;
            dbp->inputAttachmentDescriptorSize = 32u;
            dbp->accelerationStructureDescriptorSize = 16u;
            dbp->maxSamplerDescriptorBufferRange = 16ull << 20;
            dbp->maxResourceDescriptorBufferRange = 64ull << 20;
        }
    }
}

static VKAPI_ATTR void VKAPI_CALL mv_pd_mem_props(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties *mp) {
    (void)pd;
    memset(mp, 0, sizeof(*mp));
    mp->memoryHeapCount = 2u;
    mp->memoryHeaps[0] = (VkMemoryHeap){ g_mock->vram_heap_bytes, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT };
    mp->memoryHeaps[1] = (VkMemoryHeap){ g_mock->gtt_heap_bytes, 0u };
    mp->memoryTypeCount = 3u;
    mp->memoryTypes[0] = (VkMemoryType){ VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0u };
    mp->memoryTypes[1] = (VkMemoryType){
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0u
    };
    mp->memoryTypes[2] = (VkMemoryType){
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 1u
    };
    if (g_mock->expose_lazy_mem_type) {
        mp->memoryTypeCount = 4u;
        mp->memoryTypes[3] = (VkMemoryType){
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT, 0u
        };
    }
}

static VKAPI_ATTR void VKAPI_CALL mv_pd_qfs(VkPhysicalDevice pd, uint32_t *cnt, VkQueueFamilyProperties *out) {
    (void)pd;
    const uint32_t total = (g_mock && g_mock->expose_video_queues) ? 5u : 3u;
    if (!out) { *cnt = total; return; }
    if (*cnt >= 1u) out[0] = (VkQueueFamilyProperties){ VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT, 1u, 64u, {1,1,1} };
    if (*cnt >= 2u) out[1] = (VkQueueFamilyProperties){ VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT, 1u, 64u, {1,1,1} };
    if (*cnt >= 3u) out[2] = (VkQueueFamilyProperties){ VK_QUEUE_TRANSFER_BIT, 1u, 64u, {1,1,1} };
    if (total >= 5u) {
        if (*cnt >= 4u) out[3] = (VkQueueFamilyProperties){ VK_QUEUE_VIDEO_DECODE_BIT_KHR, 1u, 64u, {1,1,1} };
        if (*cnt >= 5u) out[4] = (VkQueueFamilyProperties){ VK_QUEUE_VIDEO_ENCODE_BIT_KHR, 1u, 64u, {1,1,1} };
    }
    if (*cnt > total) *cnt = total;
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_enum_exts(VkPhysicalDevice pd, const char *layer, uint32_t *cnt, VkExtensionProperties *out) {
    (void)pd; (void)layer;
    static const char *const k_exts[] = {
        VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
        VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME,
        VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME,
        VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME,
        VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME,
        VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME,
        VK_EXT_SHADER_OBJECT_EXTENSION_NAME,
        VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME,
        VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME,
        VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME,
#ifdef VK_KHR_PIPELINE_BINARY_EXTENSION_NAME
        VK_KHR_PIPELINE_BINARY_EXTENSION_NAME,
#endif
        VK_EXT_MESH_SHADER_EXTENSION_NAME,
        VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
        VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
        VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME,
        VK_KHR_RAY_QUERY_EXTENSION_NAME,
        VK_KHR_RAY_TRACING_POSITION_FETCH_EXTENSION_NAME,
        VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME,
        "VK_AMDX_multi_level_acceleration_structure",
        VK_KHR_MAINTENANCE_5_EXTENSION_NAME,
        VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME,
        VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME,
        VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME,
        VK_EXT_COOPERATIVE_MATRIX_MAINTENANCE_1_EXTENSION_NAME,
        VK_KHR_SHADER_BFLOAT16_EXTENSION_NAME,
        VK_EXT_SHADER_FLOAT8_EXTENSION_NAME,
        VK_EXT_SHADER_REPLICATED_COMPOSITES_EXTENSION_NAME,
        VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME,
        VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME,
        VK_EXT_ROBUSTNESS_2_EXTENSION_NAME,
        VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME,
        VK_EXT_SHADER_ATOMIC_FLOAT_2_EXTENSION_NAME,
        VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME,
        VK_EXT_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_EXTENSION_NAME,
        VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME,
        VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME,
        VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME,
        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
        VK_EXT_SHADER_SPLIT_BARRIER_EXTENSION_NAME,
        VK_EXT_MEMORY_BUDGET_EXTENSION_NAME,
        VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME,
        VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME,
        VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME,
    };
    const char *filtered[96];
    uint32_t total = 0u;
    for (uint32_t i = 0u; i < (uint32_t)(sizeof(k_exts) / sizeof(k_exts[0])); ++i) {
        if (g_mock && g_mock->omit_deferred_host_ops &&
            strcmp(k_exts[i], VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME) == 0)
            continue;
        if (g_mock && g_mock->omit_pipeline_library &&
            strcmp(k_exts[i], VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) == 0)
            continue;
        if (g_mock && g_mock->omit_coop_matrix_maint1 &&
            strcmp(k_exts[i], VK_EXT_COOPERATIVE_MATRIX_MAINTENANCE_1_EXTENSION_NAME) == 0)
            continue;
        if (g_mock && g_mock->omit_replicated_composites &&
            strcmp(k_exts[i], VK_EXT_SHADER_REPLICATED_COMPOSITES_EXTENSION_NAME) == 0)
            continue;
        if (g_mock && g_mock->omit_rt_maint1 &&
            strcmp(k_exts[i], VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME) == 0)
            continue;
        if (g_mock && g_mock->omit_depth_clip_enable &&
            strcmp(k_exts[i], VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME) == 0)
            continue;
        filtered[total++] = k_exts[i];
    }
    if (g_mock && g_mock->expose_video_queues) {
        static const char *const k_video_exts[] = {
            VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
            VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
            VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME,
            VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME,
            VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME,
        };
        for (uint32_t i = 0u; i < (uint32_t)(sizeof(k_video_exts) / sizeof(k_video_exts[0])); ++i) {
            filtered[total++] = k_video_exts[i];
        }
    }
    if (!out) { *cnt = total; return VK_SUCCESS; }
    uint32_t n = *cnt < total ? *cnt : total;
    for (uint32_t i = 0u; i < n; ++i) {
        memset(&out[i], 0, sizeof(out[i]));
        snprintf(out[i].extensionName, sizeof(out[i].extensionName), "%s", filtered[i]);
        out[i].specVersion = 1u;
    }
    *cnt = n;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mv_pd_feats2(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2 *f2) {
    (void)pd;
    VkBool32 v = g_mock->enable_all_v14_features ? VK_TRUE : VK_FALSE;
    f2->features.robustBufferAccess = v;
    f2->features.shaderInt64 = v;
    f2->features.shaderInt16 = v;
    f2->features.independentBlend = v;
    f2->features.dualSrcBlend = v;
    f2->features.logicOp = v;
    f2->features.depthClamp = v;
    f2->features.depthBounds = v;
    f2->features.alphaToOne = v;
    f2->features.fillModeNonSolid = v;
    f2->features.multiDrawIndirect = v;
    f2->features.drawIndirectFirstInstance = v;
    f2->features.sampleRateShading = v;
    f2->features.samplerAnisotropy = v;
    f2->features.shaderStorageImageExtendedFormats = v;
    f2->features.shaderStorageImageReadWithoutFormat = v;
    f2->features.shaderStorageImageWriteWithoutFormat = v;
    f2->features.fragmentStoresAndAtomics = v;
    f2->features.vertexPipelineStoresAndAtomics = v;
    f2->features.tessellationShader = v;
    f2->features.shaderResourceResidency = v;
    f2->features.sparseBinding = v;
    f2->features.sparseResidencyBuffer = v;
    f2->features.sparseResidencyImage2D = v;
    f2->features.sparseResidencyImage3D = v;
    for (VkBaseOutStructure *n = (VkBaseOutStructure *)f2->pNext; n; n = n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES) {
            VkPhysicalDeviceVulkan11Features *f = (VkPhysicalDeviceVulkan11Features *)n;
            f->storageBuffer16BitAccess = v;
            f->uniformAndStorageBuffer16BitAccess = v;
            f->variablePointers = v;
            f->variablePointersStorageBuffer = v;
            f->shaderDrawParameters = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
            VkPhysicalDeviceVulkan12Features *f = (VkPhysicalDeviceVulkan12Features *)n;
            f->samplerMirrorClampToEdge = v;
            f->bufferDeviceAddress = v;
            f->descriptorIndexing = v;
            f->runtimeDescriptorArray = v;
            f->descriptorBindingPartiallyBound = v;
            f->descriptorBindingVariableDescriptorCount = v;
            f->descriptorBindingSampledImageUpdateAfterBind = v;
            f->descriptorBindingStorageImageUpdateAfterBind = v;
            f->descriptorBindingStorageBufferUpdateAfterBind = v;
            f->descriptorBindingUniformTexelBufferUpdateAfterBind = v;
            f->descriptorBindingStorageTexelBufferUpdateAfterBind = v;
            f->descriptorBindingUpdateUnusedWhilePending = v;
            f->shaderUniformTexelBufferArrayDynamicIndexing = v;
            f->shaderStorageTexelBufferArrayDynamicIndexing = v;
            f->shaderUniformBufferArrayNonUniformIndexing = v;
            f->shaderSampledImageArrayNonUniformIndexing = v;
            f->shaderStorageBufferArrayNonUniformIndexing = v;
            f->shaderStorageImageArrayNonUniformIndexing = v;
            f->shaderUniformTexelBufferArrayNonUniformIndexing = v;
            f->shaderStorageTexelBufferArrayNonUniformIndexing = v;
            f->drawIndirectCount = v;
            f->samplerFilterMinmax = v;
            f->uniformBufferStandardLayout = v;
            f->timelineSemaphore = v;
            f->hostQueryReset = (g_mock && g_mock->expose_video_queues) ? v : f->hostQueryReset;
            f->scalarBlockLayout = v;
            f->shaderBufferInt64Atomics = v;
            f->shaderSharedInt64Atomics = v;
            f->shaderFloat16 = v;
            f->shaderInt8 = v;
            f->storageBuffer8BitAccess = v;
            f->uniformAndStorageBuffer8BitAccess = v;
            f->vulkanMemoryModel = v;
            f->vulkanMemoryModelDeviceScope = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES) {
            VkPhysicalDeviceVulkan13Features *f = (VkPhysicalDeviceVulkan13Features *)n;
            f->dynamicRendering = v;
            f->pipelineCreationCacheControl = v;
            f->synchronization2 = v;
            f->shaderZeroInitializeWorkgroupMemory = v;
            f->shaderIntegerDotProduct = v;
            f->maintenance4 = v;
            f->subgroupSizeControl = v;
            f->computeFullSubgroups = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR) {
            VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR *f =
                (VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR *)n;
            f->computeDerivativeGroupQuads = v;
            f->computeDerivativeGroupLinear = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFIED_IMAGE_LAYOUTS_FEATURES_KHR) {
            VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR *f =
                (VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR *)n;
            f->unifiedImageLayouts = g_mock->disable_unified_layout_feat ? VK_FALSE : v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR) {
            VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR *f =
                (VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR *)n;
            f->dynamicRenderingLocalRead = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_FEATURES_EXT) {
            VkPhysicalDeviceShaderObjectFeaturesEXT *f =
                (VkPhysicalDeviceShaderObjectFeaturesEXT *)n;
            f->shaderObject = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT) {
            VkPhysicalDeviceExtendedDynamicState3FeaturesEXT *f =
                (VkPhysicalDeviceExtendedDynamicState3FeaturesEXT *)n;
            f->extendedDynamicState3PolygonMode = v;
            f->extendedDynamicState3DepthClampEnable = v;
            f->extendedDynamicState3DepthClipEnable =
                g_mock->omit_eds3_depth_clip_enable ? VK_FALSE : v;
            f->extendedDynamicState3ColorBlendEnable = v;
            f->extendedDynamicState3ColorBlendEquation = v;
            f->extendedDynamicState3ColorWriteMask = v;
            f->extendedDynamicState3RasterizationSamples = v;
            f->extendedDynamicState3SampleMask = v;
            f->extendedDynamicState3AlphaToCoverageEnable = v;
            f->extendedDynamicState3AlphaToOneEnable = v;
            f->extendedDynamicState3LogicOpEnable = v;
            f->extendedDynamicState3ProvokingVertexMode = v;
            f->extendedDynamicState3SampleLocationsEnable =
                g_mock->omit_eds3_sample_locations ? VK_FALSE : v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT) {
            VkPhysicalDeviceDepthClipEnableFeaturesEXT *f =
                (VkPhysicalDeviceDepthClipEnableFeaturesEXT *)n;
            f->depthClipEnable = g_mock->omit_depth_clip_enable ? VK_FALSE : v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT) {
            VkPhysicalDeviceDescriptorBufferFeaturesEXT *f =
                (VkPhysicalDeviceDescriptorBufferFeaturesEXT *)n;
            f->descriptorBuffer = v;
            f->descriptorBufferImageLayoutIgnored = v;
#ifdef VK_KHR_PIPELINE_BINARY_EXTENSION_NAME
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_FEATURES_KHR) {
            VkPhysicalDevicePipelineBinaryFeaturesKHR *f =
                (VkPhysicalDevicePipelineBinaryFeaturesKHR *)n;
            f->pipelineBinaries = v;
#endif
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR) {
            VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR *f =
                (VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR *)n;
            f->fragmentShaderBarycentric = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT) {
            VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT *f =
                (VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT *)n;
            f->graphicsPipelineLibrary = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES_EXT) {
            VkPhysicalDeviceHostImageCopyFeaturesEXT *f =
                (VkPhysicalDeviceHostImageCopyFeaturesEXT *)n;
            f->hostImageCopy = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT) {
            VkPhysicalDeviceMeshShaderFeaturesEXT *f =
                (VkPhysicalDeviceMeshShaderFeaturesEXT *)n;
            f->taskShader = v;
            f->meshShader = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR) {
            VkPhysicalDeviceAccelerationStructureFeaturesKHR *f =
                (VkPhysicalDeviceAccelerationStructureFeaturesKHR *)n;
            f->accelerationStructure = v;
            f->accelerationStructureIndirectBuild = v;
            f->descriptorBindingAccelerationStructureUpdateAfterBind = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR) {
            VkPhysicalDeviceRayTracingPipelineFeaturesKHR *f =
                (VkPhysicalDeviceRayTracingPipelineFeaturesKHR *)n;
            f->rayTracingPipeline = v;
            f->rayTraversalPrimitiveCulling = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR) {
            VkPhysicalDeviceRayQueryFeaturesKHR *f =
                (VkPhysicalDeviceRayQueryFeaturesKHR *)n;
            f->rayQuery = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_POSITION_FETCH_FEATURES_KHR) {
            VkPhysicalDeviceRayTracingPositionFetchFeaturesKHR *f =
                (VkPhysicalDeviceRayTracingPositionFetchFeaturesKHR *)n;
            f->rayTracingPositionFetch = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MAINTENANCE_1_FEATURES_KHR) {
            VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR *f =
                (VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR *)n;
            f->rayTracingMaintenance1 = g_mock->disable_rt_maint1_feat ? VK_FALSE : v;
            f->rayTracingPipelineTraceRaysIndirect2 = g_mock->disable_rt_maint1_feat ? VK_FALSE : v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_GENERATED_COMMANDS_FEATURES_EXT) {
            VkPhysicalDeviceDeviceGeneratedCommandsFeaturesEXT *f =
                (VkPhysicalDeviceDeviceGeneratedCommandsFeaturesEXT *)n;
            f->deviceGeneratedCommands = v;
            f->dynamicGeneratedPipelineLayout = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR) {
            VkPhysicalDeviceCooperativeMatrixFeaturesKHR *f =
                (VkPhysicalDeviceCooperativeMatrixFeaturesKHR *)n;
            f->cooperativeMatrix = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_MAINTENANCE_1_FEATURES_EXT) {
            VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT *f =
                (VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT *)n;
            f->cooperativeMatrixProperties2 = v;
            f->cooperativeMatrixReductions = v;
            f->cooperativeMatrixConversions = v;
            f->cooperativeMatrixPerElementOperations = v;
            f->cooperativeMatrixGetCoordinate = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_BFLOAT16_FEATURES_KHR) {
            VkPhysicalDeviceShaderBfloat16FeaturesKHR *f =
                (VkPhysicalDeviceShaderBfloat16FeaturesKHR *)n;
            f->shaderBFloat16Type = v;
            f->shaderBFloat16DotProduct = g_mock->omit_bf16_dot_product ? VK_FALSE : v;
            f->shaderBFloat16CooperativeMatrix = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT) {
            VkPhysicalDeviceShaderFloat8FeaturesEXT *f =
                (VkPhysicalDeviceShaderFloat8FeaturesEXT *)n;
            f->shaderFloat8 = v;
            f->shaderFloat8CooperativeMatrix = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_REPLICATED_COMPOSITES_FEATURES_EXT) {
            VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT *f =
                (VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT *)n;
            f->shaderReplicatedComposites = g_mock->disable_replicated_composites_feat ? VK_FALSE : v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT) {
            VkPhysicalDeviceRobustness2FeaturesEXT *f =
                (VkPhysicalDeviceRobustness2FeaturesEXT *)n;
            f->robustBufferAccess2 = v;
            f->robustImageAccess2 = v;
            f->nullDescriptor = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_FEATURES_EXT) {
            VkPhysicalDeviceShaderAtomicFloatFeaturesEXT *f =
                (VkPhysicalDeviceShaderAtomicFloatFeaturesEXT *)n;
            f->shaderBufferFloat32Atomics = v;
            f->shaderBufferFloat32AtomicAdd = v;
            f->shaderSharedFloat32Atomics = v;
            f->shaderSharedFloat32AtomicAdd = v;
            f->shaderImageFloat32Atomics = v;
            f->shaderImageFloat32AtomicAdd = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_2_FEATURES_EXT) {
            VkPhysicalDeviceShaderAtomicFloat2FeaturesEXT *f =
                (VkPhysicalDeviceShaderAtomicFloat2FeaturesEXT *)n;
            f->shaderBufferFloat32AtomicMinMax = v;
            f->shaderSharedFloat32AtomicMinMax = v;
            f->shaderImageFloat32AtomicMinMax = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT) {
            VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT *f =
                (VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT *)n;
            f->fragmentShaderPixelInterlock = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_FEATURES_EXT) {
            VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT *f =
                (VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT *)n;
            f->rasterizationOrderColorAttachmentAccess = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES_EXT) {
            VkPhysicalDevicePipelineRobustnessFeaturesEXT *f =
                (VkPhysicalDevicePipelineRobustnessFeaturesEXT *)n;
            f->pipelineRobustness = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT) {
            VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT *f =
                (VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT *)n;
            f->vertexAttributeInstanceRateDivisor = v;
            f->vertexAttributeInstanceRateZeroDivisor = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SPLIT_BARRIER_FEATURES_EXT) {
            VkPhysicalDeviceShaderSplitBarrierFeaturesEXT *f =
                (VkPhysicalDeviceShaderSplitBarrierFeaturesEXT *)n;
            f->shaderSplitBarrier = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR) {
            VkPhysicalDeviceMaintenance5FeaturesKHR *f =
                (VkPhysicalDeviceMaintenance5FeaturesKHR *)n;
            f->maintenance5 = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT) {
            VkPhysicalDeviceExtendedDynamicState2FeaturesEXT *f =
                (VkPhysicalDeviceExtendedDynamicState2FeaturesEXT *)n;
            f->extendedDynamicState2 = v;
            f->extendedDynamicState2LogicOp = v;
            f->extendedDynamicState2PatchControlPoints = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT) {
            VkPhysicalDeviceProvokingVertexFeaturesEXT *f =
                (VkPhysicalDeviceProvokingVertexFeaturesEXT *)n;
            f->provokingVertexLast = v;
            f->transformFeedbackPreservesProvokingVertex = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT) {
            VkPhysicalDeviceCustomBorderColorFeaturesEXT *f =
                (VkPhysicalDeviceCustomBorderColorFeaturesEXT *)n;
            f->customBorderColors = v;
            f->customBorderColorWithoutFormat = v;
        } else if (n->sType == (VkStructureType)1000648000u) {
            struct {
                VkStructureType sType;
                void *pNext;
                VkBool32 multiLevelAccelerationStructure;
            } *f = (void *)n;
            f->multiLevelAccelerationStructure = v;
        }
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_create_dev(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci,
                                                    const VkAllocationCallbacks *ac, VkDevice *out) {
    (void)pd; (void)ac;
    g_mock->last_create_dev_had_core10_feats = (ci && ci->pEnabledFeatures != NULL) ? 1u : 0u;
    g_mock->last_bf16_dot_enabled = 0u;
    g_mock->last_cm_maint1_enabled = 0u;
    g_mock->last_rep_comp_enabled = 0u;
    g_mock->last_rt_maint1_enabled = 0u;
    g_mock->last_rt_trace_indirect2_enabled = 0u;
    g_mock->last_depth_clip_enabled = 0u;
    g_mock->last_eds3_depth_clip_enabled = 0u;
    if (ci) {
        for (const VkBaseInStructure *n = (const VkBaseInStructure *)ci->pNext; n; n = n->pNext) {
            if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_BFLOAT16_FEATURES_KHR) {
                const VkPhysicalDeviceShaderBfloat16FeaturesKHR *f =
                    (const VkPhysicalDeviceShaderBfloat16FeaturesKHR *)n;
                if (f->shaderBFloat16DotProduct != VK_FALSE) g_mock->last_bf16_dot_enabled = 1u;
            } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_MAINTENANCE_1_FEATURES_EXT) {
                const VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT *f =
                    (const VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT *)n;
                if (f->cooperativeMatrixProperties2 || f->cooperativeMatrixReductions ||
                    f->cooperativeMatrixConversions || f->cooperativeMatrixPerElementOperations ||
                    f->cooperativeMatrixGetCoordinate) {
                    g_mock->last_cm_maint1_enabled = 1u;
                }
            } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_REPLICATED_COMPOSITES_FEATURES_EXT) {
                const VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT *f =
                    (const VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT *)n;
                if (f->shaderReplicatedComposites != VK_FALSE) g_mock->last_rep_comp_enabled = 1u;
            } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MAINTENANCE_1_FEATURES_KHR) {
                const VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR *f =
                    (const VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR *)n;
                if (f->rayTracingMaintenance1 != VK_FALSE) g_mock->last_rt_maint1_enabled = 1u;
                if (f->rayTracingPipelineTraceRaysIndirect2 != VK_FALSE)
                    g_mock->last_rt_trace_indirect2_enabled = 1u;
            } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT) {
                const VkPhysicalDeviceDepthClipEnableFeaturesEXT *f =
                    (const VkPhysicalDeviceDepthClipEnableFeaturesEXT *)n;
                if (f->depthClipEnable != VK_FALSE) g_mock->last_depth_clip_enabled = 1u;
            } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT) {
                const VkPhysicalDeviceExtendedDynamicState3FeaturesEXT *f =
                    (const VkPhysicalDeviceExtendedDynamicState3FeaturesEXT *)n;
                if (f->extendedDynamicState3DepthClipEnable != VK_FALSE)
                    g_mock->last_eds3_depth_clip_enabled = 1u;
            }
        }
    }
    g_mock->last_enabled_ext_count = 0u;
    if (ci && ci->ppEnabledExtensionNames) {
        uint32_t n = ci->enabledExtensionCount < 96u ? ci->enabledExtensionCount : 96u;
        g_mock->last_enabled_ext_count = n;
        for (uint32_t i = 0u; i < n; ++i) {
            snprintf(g_mock->last_enabled_exts[i], sizeof(g_mock->last_enabled_exts[i]),
                     "%s", ci->ppEnabledExtensionNames[i] ? ci->ppEnabledExtensionNames[i] : "");
        }
    }
    *out = (VkDevice)(uintptr_t)0x3001u;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mv_destroy_dev(VkDevice d, const VkAllocationCallbacks *ac) {
    (void)d; (void)ac;
}

static VKAPI_ATTR void VKAPI_CALL mv_get_queue(VkDevice d, uint32_t qfi, uint32_t qi, VkQueue *out) {
    (void)d;
    *out = (VkQueue)(uintptr_t)(0x4000u + qfi * 16u + qi + 1u);
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_alloc_mem(VkDevice d, const VkMemoryAllocateInfo *ai,
                                                   const VkAllocationCallbacks *ac, VkDeviceMemory *out) {
    (void)d; (void)ac;
    if (g_mock->inject_oom_countdown > 0) {
        g_mock->inject_oom_countdown--;
        if (g_mock->inject_oom_countdown == 0) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    g_mock->last_alloc_had_bda_flag = 0u;
    for (const VkBaseInStructure *n = (const VkBaseInStructure *)ai->pNext; n; n = n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO) {
            const VkMemoryAllocateFlagsInfo *fi = (const VkMemoryAllocateFlagsInfo *)n;
            if (fi->flags & VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT)
                g_mock->last_alloc_had_bda_flag = 1u;
        }
    }
    void *backing = NULL;
    if (ai->allocationSize <= (160ull << 20))
        backing = calloc(1u, (size_t)ai->allocationSize);
    *out = (VkDeviceMemory)mock_alloc_obj(MOCK_OBJ_MEM, ai->allocationSize, backing);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mv_free_mem(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *ac) {
    (void)d; (void)ac;
    mock_free_obj((uintptr_t)m, MOCK_OBJ_MEM);
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_map_mem(VkDevice d, VkDeviceMemory m, VkDeviceSize off,
                                                 VkDeviceSize sz, VkMemoryMapFlags fl, void **pp) {
    (void)d; (void)sz; (void)fl;
    pthread_mutex_lock(&g_mock->mu);
    mock_vk_obj_t *o = mock_find_obj_locked((uintptr_t)m, MOCK_OBJ_MEM);
    *pp = (o && o->host_backing) ? ((uint8_t *)o->host_backing + off) : NULL;
    pthread_mutex_unlock(&g_mock->mu);
    return *pp ? VK_SUCCESS : VK_ERROR_MEMORY_MAP_FAILED;
}

static VKAPI_ATTR void VKAPI_CALL mv_unmap_mem(VkDevice d, VkDeviceMemory m) { (void)d; (void)m; }

static VKAPI_ATTR VkResult VKAPI_CALL mv_create_buf(VkDevice d, const VkBufferCreateInfo *ci,
                                                    const VkAllocationCallbacks *ac, VkBuffer *out) {
    (void)d; (void)ac;
    g_mock->last_buf_usage = ci->usage;
    *out = (VkBuffer)mock_alloc_obj(MOCK_OBJ_BUF, ci->size, NULL);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mv_destroy_buf(VkDevice d, VkBuffer b, const VkAllocationCallbacks *ac) {
    (void)d; (void)ac;
    mock_free_obj((uintptr_t)b, MOCK_OBJ_BUF);
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_bind_buf(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize o) {
    (void)d; (void)b; (void)m; (void)o;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mv_buf_reqs(VkDevice d, VkBuffer b, VkMemoryRequirements *mr) {
    (void)d;
    pthread_mutex_lock(&g_mock->mu);
    mock_vk_obj_t *o = mock_find_obj_locked((uintptr_t)b, MOCK_OBJ_BUF);
    mr->size = o ? o->size : 4096u;
    pthread_mutex_unlock(&g_mock->mu);
    mr->alignment = 256u;
    mr->memoryTypeBits = 0x7u;
}

static VKAPI_ATTR VkDeviceAddress VKAPI_CALL mv_buf_bda(VkDevice d, const VkBufferDeviceAddressInfo *ai) {
    (void)d;
    return UINT64_C(0x100000000) + (uint64_t)(uintptr_t)ai->buffer;
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_create_img(VkDevice d, const VkImageCreateInfo *ci,
                                                    const VkAllocationCallbacks *ac, VkImage *out) {
    (void)d; (void)ac;
    bool has_fl = false;
    for (const VkBaseInStructure *n = (const VkBaseInStructure *)ci->pNext; n; n = n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) has_fl = true;
    }
    if ((ci->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) && has_fl)
        g_mock->last_image_had_mutable_fmt_list = 1u;
    g_mock->last_image_usage = ci->usage;
    g_mock->last_image_flags = ci->flags;
    uint64_t bpp = 4ull;
    if (ci->format == VK_FORMAT_R16G16B16A16_SFLOAT || ci->format == VK_FORMAT_R16G16B16A16_UNORM ||
        ci->format == VK_FORMAT_R16G16B16A16_SNORM || ci->format == VK_FORMAT_R16G16B16A16_UINT ||
        ci->format == VK_FORMAT_R16G16B16A16_SINT) {
        bpp = 8ull;
    } else if (ci->format == VK_FORMAT_R32G32B32A32_SFLOAT || ci->format == VK_FORMAT_R32G32B32A32_UINT ||
               ci->format == VK_FORMAT_R32G32B32A32_SINT) {
        bpp = 16ull;
    }
    uint64_t sz = (uint64_t)ci->extent.width * ci->extent.height * bpp;
    *out = (VkImage)mock_alloc_obj(MOCK_OBJ_IMG, sz ? sz : 4096ull, NULL);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mv_destroy_img(VkDevice d, VkImage img, const VkAllocationCallbacks *ac) {
    (void)d; (void)ac;
    mock_free_obj((uintptr_t)img, MOCK_OBJ_IMG);
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_bind_img(VkDevice d, VkImage i, VkDeviceMemory m, VkDeviceSize o) {
    (void)d; (void)i; (void)m; (void)o;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mv_img_reqs(VkDevice d, VkImage img, VkMemoryRequirements *mr) {
    (void)d;
    pthread_mutex_lock(&g_mock->mu);
    mock_vk_obj_t *o = mock_find_obj_locked((uintptr_t)img, MOCK_OBJ_IMG);
    mr->size = o ? o->size : 65536u;
    pthread_mutex_unlock(&g_mock->mu);
    mr->alignment = 65536u;
    mr->memoryTypeBits = 0x7u;
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_create_pc(VkDevice d, const VkPipelineCacheCreateInfo *ci,
                                                   const VkAllocationCallbacks *ac, VkPipelineCache *out) {
    (void)d; (void)ci; (void)ac;
    *out = (VkPipelineCache)mock_alloc_obj(MOCK_OBJ_PC, 64u, NULL);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mv_destroy_pc(VkDevice d, VkPipelineCache pc, const VkAllocationCallbacks *ac) {
    (void)d; (void)ac;
    mock_free_obj((uintptr_t)pc, MOCK_OBJ_PC);
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_get_pc_data(VkDevice d, VkPipelineCache pc, size_t *sz, void *data) {
    (void)d; (void)pc;
    static const uint8_t blob[32] = { 0x20, 0, 0, 0, 1, 0, 0, 0, 0x02, 0x10, 0, 0, 0x90, 0x75, 0, 0 };
    if (!data) { *sz = sizeof(blob); return VK_SUCCESS; }
    size_t n = *sz < sizeof(blob) ? *sz : sizeof(blob);
    memcpy(data, blob, n);
    *sz = n;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_merge_pc(VkDevice d, VkPipelineCache dst, uint32_t cnt, const VkPipelineCache *srcs) {
    (void)d; (void)dst; (void)cnt; (void)srcs;
    g_mock->merge_cache_calls++;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_create_gfx_pipes(VkDevice d, VkPipelineCache pc, uint32_t cnt,
                                                          const VkGraphicsPipelineCreateInfo *cis,
                                                          const VkAllocationCallbacks *ac, VkPipeline *out) {
    (void)d; (void)pc; (void)ac;
    for (uint32_t i = 0u; i < cnt; ++i) {
        if ((cis[i].flags & VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT) &&
            g_mock->inject_compile_required) {
            out[i] = VK_NULL_HANDLE;
            return VK_PIPELINE_COMPILE_REQUIRED;
        }
        out[i] = (VkPipeline)mock_alloc_obj(MOCK_OBJ_PIPE, 1u, NULL);
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_create_comp_pipes(VkDevice d, VkPipelineCache pc, uint32_t cnt,
                                                           const VkComputePipelineCreateInfo *cis,
                                                           const VkAllocationCallbacks *ac, VkPipeline *out) {
    (void)d; (void)pc; (void)cis; (void)ac;
    for (uint32_t i = 0u; i < cnt; ++i)
        out[i] = (VkPipeline)mock_alloc_obj(MOCK_OBJ_PIPE, 1u, NULL);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mv_destroy_pipe(VkDevice d, VkPipeline p, const VkAllocationCallbacks *ac) {
    (void)d; (void)ac;
    mock_free_obj((uintptr_t)p, MOCK_OBJ_PIPE);
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_create_smp(VkDevice d, const VkSamplerCreateInfo *ci,
                                                    const VkAllocationCallbacks *ac, VkSampler *out) {
    (void)d; (void)ac;
    if (ci && g_mock) {
        g_mock->last_sampler_ci = *ci;
        g_mock->last_sampler_ci.pNext = NULL;
        g_mock->last_sampler_has_custom_border = false;
        memset(&g_mock->last_sampler_custom_border, 0, sizeof(g_mock->last_sampler_custom_border));
        for (const VkBaseInStructure *n = (const VkBaseInStructure *)ci->pNext; n; n = n->pNext) {
            if (n->sType == VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT) {
                g_mock->last_sampler_has_custom_border = true;
                g_mock->last_sampler_custom_border =
                    *(const VkSamplerCustomBorderColorCreateInfoEXT *)n;
                g_mock->last_sampler_custom_border.pNext = NULL;
                break;
            }
        }
    }
    *out = (VkSampler)mock_alloc_obj(MOCK_OBJ_SMP, 1u, NULL);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mv_destroy_smp(VkDevice d, VkSampler s, const VkAllocationCallbacks *ac) {
    (void)d; (void)ac;
    mock_free_obj((uintptr_t)s, MOCK_OBJ_SMP);
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_create_sem(VkDevice d, const VkSemaphoreCreateInfo *ci,
                                                    const VkAllocationCallbacks *ac, VkSemaphore *out) {
    (void)d; (void)ci; (void)ac;
    *out = (VkSemaphore)mock_alloc_obj(MOCK_OBJ_SEM, 1u, NULL);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mv_destroy_sem(VkDevice d, VkSemaphore s, const VkAllocationCallbacks *ac) {
    (void)d; (void)ac;
    mock_free_obj((uintptr_t)s, MOCK_OBJ_SEM);
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_queue_submit(VkQueue q, uint32_t cnt, const VkSubmitInfo *sis, VkFence f) {
    (void)q; (void)cnt; (void)sis; (void)f;
    g_mock->submit_calls++;
    if (g_mock->inject_device_lost) return VK_ERROR_DEVICE_LOST;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mv_cmd_bind_pipe(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipeline p) {
    (void)c; (void)bp;
    if (p == VK_NULL_HANDLE) abort();
    if (g_mock) g_mock->bind_pipe_calls++;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_push_desc(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout l,
                                                   uint32_t set, uint32_t cnt, const VkWriteDescriptorSet *ws) {
    (void)c; (void)bp; (void)l; (void)set; (void)cnt; (void)ws;
    g_mock->push_desc_calls++;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_push_const(VkCommandBuffer c, VkPipelineLayout l, VkShaderStageFlags sf,
                                                    uint32_t off, uint32_t sz, const void *v) {
    (void)c; (void)l; (void)sf; (void)off; (void)sz; (void)v;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_barrier(VkCommandBuffer c, VkPipelineStageFlags s, VkPipelineStageFlags d,
                                                 VkDependencyFlags fl, uint32_t mbc, const VkMemoryBarrier *mb,
                                                 uint32_t bbc, const VkBufferMemoryBarrier *bb,
                                                 uint32_t ibc, const VkImageMemoryBarrier *ib) {
    (void)c; (void)s; (void)fl; (void)mbc; (void)mb; (void)bbc; (void)bb; (void)ibc; (void)ib;
    g_mock->barrier_calls++;
    g_mock->last_barrier_dst_stage = d;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_barrier2(VkCommandBuffer c, const VkDependencyInfo *dep) {
    (void)c;
    g_mock->barrier2_calls++;
    g_mock->last_barrier2_mem_count = dep ? dep->memoryBarrierCount : 0u;
    g_mock->last_barrier2_buf_count = dep ? dep->bufferMemoryBarrierCount : 0u;
    if (dep && dep->memoryBarrierCount > 0u && dep->pMemoryBarriers) {
        g_mock->last_barrier2_src_stage = dep->pMemoryBarriers[0].srcStageMask;
        g_mock->last_barrier2_src_access = dep->pMemoryBarriers[0].srcAccessMask;
        g_mock->last_barrier2_dst_stage = dep->pMemoryBarriers[0].dstStageMask;
        g_mock->last_barrier2_dst_access = dep->pMemoryBarriers[0].dstAccessMask;
    } else {
        g_mock->last_barrier2_src_stage = 0u;
        g_mock->last_barrier2_src_access = 0u;
        g_mock->last_barrier2_dst_stage = 0u;
        g_mock->last_barrier2_dst_access = 0u;
    }
    if (dep && dep->bufferMemoryBarrierCount > 0u && dep->pBufferMemoryBarriers) {
        g_mock->last_barrier2_buf = dep->pBufferMemoryBarriers[0].buffer;
        g_mock->last_barrier2_buf_offset = dep->pBufferMemoryBarriers[0].offset;
        g_mock->last_barrier2_buf_size = dep->pBufferMemoryBarriers[0].size;
        g_mock->last_barrier2_buf_src_stage = dep->pBufferMemoryBarriers[0].srcStageMask;
        g_mock->last_barrier2_buf_src_access = dep->pBufferMemoryBarriers[0].srcAccessMask;
        g_mock->last_barrier2_buf_dst_stage = dep->pBufferMemoryBarriers[0].dstStageMask;
        g_mock->last_barrier2_buf_dst_access = dep->pBufferMemoryBarriers[0].dstAccessMask;
    } else {
        g_mock->last_barrier2_buf = VK_NULL_HANDLE;
        g_mock->last_barrier2_buf_offset = 0u;
        g_mock->last_barrier2_buf_size = 0u;
        g_mock->last_barrier2_buf_src_stage = 0u;
        g_mock->last_barrier2_buf_src_access = 0u;
        g_mock->last_barrier2_buf_dst_stage = 0u;
        g_mock->last_barrier2_buf_dst_access = 0u;
    }
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_copy_buf(VkCommandBuffer c, VkBuffer s, VkBuffer d, uint32_t rc, const VkBufferCopy *r) {
    (void)c; (void)s; (void)d; (void)r;
    g_mock->copy_buf_calls += rc;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_fill_buf(VkCommandBuffer c, VkBuffer d, VkDeviceSize o, VkDeviceSize sz, uint32_t data) {
    (void)c; (void)d; (void)data;
    if ((o & 3u) != 0u || (sz != VK_WHOLE_SIZE && (sz & 3u) != 0u))
        g_mock->unaligned_fill_errors++;
    g_mock->fill_buf_calls++;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_draw(VkCommandBuffer c, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) {
    (void)c; (void)vc; (void)ic; (void)fv; (void)fi;
    g_mock->draw_calls++;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_dispatch(VkCommandBuffer c, uint32_t x, uint32_t y, uint32_t z) {
    (void)c;
    g_mock->dispatch_calls++;
    g_mock->last_dispatch_grid[0] = x;
    g_mock->last_dispatch_grid[1] = y;
    g_mock->last_dispatch_grid[2] = z;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_dispatch_ind(VkCommandBuffer c, VkBuffer b, VkDeviceSize o) {
    (void)c; (void)b; (void)o;
    g_mock->dispatch_indirect_calls++;
}

static VKAPI_ATTR void VKAPI_CALL mv_cmd_begin_rendering(VkCommandBuffer c, const VkRenderingInfo *ri) {
    (void)c; (void)ri;
    g_mock->begin_rendering_calls++;
}

static VKAPI_ATTR void VKAPI_CALL mv_cmd_end_rendering(VkCommandBuffer c) {
    (void)c;
    g_mock->end_rendering_calls++;
}

static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_render_att_locs(
    VkCommandBuffer c, const VkRenderingAttachmentLocationInfo *info) {
    (void)c;
    g_mock->local_read_loc_calls++;
    if (info) {
        g_mock->last_local_read_color_cnt = info->colorAttachmentCount;
        for (uint32_t i = 0u; i < info->colorAttachmentCount && i < 8u; ++i) {
            g_mock->last_local_read_locs[i] =
                info->pColorAttachmentLocations ? info->pColorAttachmentLocations[i] : i;
        }
    }
}

static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_render_inp_indices(
    VkCommandBuffer c, const VkRenderingInputAttachmentIndexInfo *info) {
    (void)c;
    g_mock->local_read_inp_calls++;
    if (info) {
        for (uint32_t i = 0u; i < info->colorAttachmentCount && i < 8u; ++i) {
            g_mock->last_local_read_inps[i] =
                info->pColorAttachmentInputIndices ? info->pColorAttachmentInputIndices[i] : i;
        }
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_create_shaders(
    VkDevice d, uint32_t cnt, const VkShaderCreateInfoEXT *cis,
    const VkAllocationCallbacks *ac, VkShaderEXT *out) {
    (void)d; (void)ac;
    bool linked = false;
    for (uint32_t i = 0u; i < cnt; ++i) {
        if (cis[i].flags & VK_SHADER_CREATE_LINK_STAGE_BIT_EXT) linked = true;
        if (cis[i].codeType == VK_SHADER_CODE_TYPE_BINARY_EXT) {
            g_mock->create_shader_binary_calls++;
            if (g_mock->inject_incompatible_shader_binary) {
                for (uint32_t j = 0u; j < i; ++j)
                    mock_free_obj((uintptr_t)out[j], MOCK_OBJ_SHADER);
                for (uint32_t j = 0u; j < cnt; ++j) out[j] = VK_NULL_HANDLE;
                return VK_INCOMPATIBLE_SHADER_BINARY_EXT;
            }
        } else {
            g_mock->create_shader_spirv_calls++;
        }
        out[i] = (VkShaderEXT)mock_alloc_obj(MOCK_OBJ_SHADER, cis[i].codeSize, NULL);
    }
    if (linked) g_mock->create_shader_linked_calls++;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mv_destroy_shader(
    VkDevice d, VkShaderEXT sh, const VkAllocationCallbacks *ac) {
    (void)d; (void)ac;
    mock_free_obj((uintptr_t)sh, MOCK_OBJ_SHADER);
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_get_shader_binary(
    VkDevice d, VkShaderEXT sh, size_t *sz, void *data) {
    (void)d;
    static const uint8_t k_bin[32] = {
        'R', 'A', 'D', 'V', 0x12, 0x00, 0x01, 0x00,
        0xDE, 0xAD, 0xBE, 0xEF, 0xCA, 0xFE, 0xBA, 0xBE,
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
        0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x01,
    };
    if (!sz) return VK_ERROR_INITIALIZATION_FAILED;
    if (!data) { *sz = sizeof(k_bin); return VK_SUCCESS; }
    size_t n = *sz < sizeof(k_bin) ? *sz : sizeof(k_bin);
    memcpy(data, k_bin, n);
    if (n >= 8u) {
        uint32_t tag = (uint32_t)(uintptr_t)sh;
        memcpy((uint8_t *)data + 4u, &tag, sizeof(tag));
    }
    *sz = n;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mv_cmd_bind_shaders(
    VkCommandBuffer c, uint32_t cnt, const VkShaderStageFlagBits *stages,
    const VkShaderEXT *shaders) {
    (void)c; (void)stages;
    g_mock->bind_shaders_calls++;
    g_mock->last_bind_shader_count = cnt;
    bool all_null = (cnt > 0u);
    if (shaders) {
        for (uint32_t i = 0u; i < cnt; ++i) {
            if (shaders[i] != VK_NULL_HANDLE) { all_null = false; break; }
        }
    }
    if (all_null) g_mock->unbind_shaders_calls++;
}

static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_viewport_with_count(
    VkCommandBuffer c, uint32_t cnt, const VkViewport *vps) {
    (void)c; (void)cnt; (void)vps;
    g_mock->so_viewport_count_calls++;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_scissor_with_count(
    VkCommandBuffer c, uint32_t cnt, const VkRect2D *scs) {
    (void)c; (void)cnt; (void)scs;
    g_mock->so_scissor_count_calls++;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_vertex_input(
    VkCommandBuffer c, uint32_t nb, const VkVertexInputBindingDescription2EXT *b,
    uint32_t na, const VkVertexInputAttributeDescription2EXT *a) {
    (void)c;
    g_mock->so_vertex_input_calls++;
    g_mock->last_so_vtx_binding_count = nb;
    g_mock->last_so_vtx_attr_count = na;
    memset(g_mock->last_so_vtx_bindings, 0, sizeof(g_mock->last_so_vtx_bindings));
    memset(g_mock->last_so_vtx_attrs, 0, sizeof(g_mock->last_so_vtx_attrs));
    if (b) {
        for (uint32_t i = 0u; i < nb && i < 8u; ++i) g_mock->last_so_vtx_bindings[i] = b[i];
    }
    if (a) {
        for (uint32_t i = 0u; i < na && i < 8u; ++i) g_mock->last_so_vtx_attrs[i] = a[i];
    }
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_rast_discard(VkCommandBuffer c, VkBool32 e) {
    (void)c; (void)e;
    g_mock->so_rasterizer_discard_calls++;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_depth_bias_en(VkCommandBuffer c, VkBool32 e) {
    (void)c; (void)e;
    g_mock->so_depth_bias_enable_calls++;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_depth_bias(
    VkCommandBuffer c, float cfac, float clamp, float sfac) {
    (void)c; (void)cfac; (void)clamp; (void)sfac;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_blend_constants(
    VkCommandBuffer c, const float bc[4]) {
    (void)c; (void)bc;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_stencil_compare_mask(
    VkCommandBuffer c, VkStencilFaceFlags f, uint32_t m) {
    (void)c; (void)f; (void)m;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_stencil_write_mask(
    VkCommandBuffer c, VkStencilFaceFlags f, uint32_t m) {
    (void)c; (void)f; (void)m;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_stencil_reference(
    VkCommandBuffer c, VkStencilFaceFlags f, uint32_t r) {
    (void)c; (void)f; (void)r;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_alpha_to_one(VkCommandBuffer c, VkBool32 e) {
    (void)c; (void)e;
    g_mock->so_alpha_to_one_calls++;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_logic_op_en(VkCommandBuffer c, VkBool32 e) {
    (void)c; (void)e;
    g_mock->so_logic_op_enable_calls++;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_logic_op(VkCommandBuffer c, VkLogicOp op) {
    (void)c;
    g_mock->eds2_logic_op_calls++;
    g_mock->last_eds2_logic_op = op;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_provoking_vertex_mode(
    VkCommandBuffer c, VkProvokingVertexModeEXT m) {
    (void)c;
    g_mock->eds3_provoking_vertex_calls++;
    g_mock->last_eds3_provoking_vertex_mode = m;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_depth_bounds_test_en(VkCommandBuffer c, VkBool32 e) {
    (void)c;
    g_mock->so_depth_bounds_test_enable_calls++;
    g_mock->last_so_depth_bounds_test_enable = e;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_line_width(VkCommandBuffer c, float w) {
    (void)c;
    g_mock->so_line_width_calls++;
    g_mock->last_so_line_width = w;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_sample_locations_en(VkCommandBuffer c, VkBool32 e) {
    (void)c;
    g_mock->so_sample_locations_enable_calls++;
    g_mock->last_so_sample_locations_enable = e;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_resolve_image(
    VkCommandBuffer c, VkImage src, VkImageLayout srcLay, VkImage dst, VkImageLayout dstLay,
    uint32_t regionCount, const VkImageResolve *regions) {
    (void)c; (void)src; (void)srcLay; (void)dst; (void)dstLay; (void)regionCount; (void)regions;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_cull_mode(VkCommandBuffer c, VkCullModeFlags m) {
    (void)c; (void)m;
    g_mock->so_cull_mode_calls++;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_front_face(VkCommandBuffer c, VkFrontFace f) {
    (void)c; (void)f;
    g_mock->so_front_face_calls++;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_depth_clip(VkCommandBuffer c, VkBool32 e);
static PFN_vkVoidFunction VKAPI_CALL mv_get_dev_proc_addr(VkDevice d, const char *name) {
    if (d == VK_NULL_HANDLE || !name) return NULL;
    if (strcmp(name, "vkCmdSetDepthBoundsTestEnable") == 0)
        return (PFN_vkVoidFunction)mv_cmd_set_depth_bounds_test_en;
    if (strcmp(name, "vkCmdSetLineWidth") == 0)
        return (PFN_vkVoidFunction)mv_cmd_set_line_width;
    if (strcmp(name, "vkCmdSetSampleLocationsEnableEXT") == 0)
        return (PFN_vkVoidFunction)mv_cmd_set_sample_locations_en;
    if (strcmp(name, "vkCmdResolveImage") == 0)
        return (PFN_vkVoidFunction)mv_cmd_resolve_image;
    if (strcmp(name, "vkCmdSetDepthBias") == 0)
        return (PFN_vkVoidFunction)mv_cmd_set_depth_bias;
    if (strcmp(name, "vkCmdSetBlendConstants") == 0)
        return (PFN_vkVoidFunction)mv_cmd_set_blend_constants;
    if (strcmp(name, "vkCmdSetStencilCompareMask") == 0)
        return (PFN_vkVoidFunction)mv_cmd_set_stencil_compare_mask;
    if (strcmp(name, "vkCmdSetStencilWriteMask") == 0)
        return (PFN_vkVoidFunction)mv_cmd_set_stencil_write_mask;
    if (strcmp(name, "vkCmdSetStencilReference") == 0)
        return (PFN_vkVoidFunction)mv_cmd_set_stencil_reference;
    if (strcmp(name, "vkCmdSetCullMode") == 0)
        return (PFN_vkVoidFunction)mv_cmd_set_cull_mode;
    if (strcmp(name, "vkCmdSetFrontFace") == 0)
        return (PFN_vkVoidFunction)mv_cmd_set_front_face;
    if (strcmp(name, "vkCmdSetLogicOpEXT") == 0 || strcmp(name, "vkCmdSetLogicOp") == 0)
        return (PFN_vkVoidFunction)mv_cmd_set_logic_op;
    if (strcmp(name, "vkCmdSetProvokingVertexModeEXT") == 0)
        return (PFN_vkVoidFunction)mv_cmd_set_provoking_vertex_mode;
    if (strcmp(name, "vkCmdSetDepthClipEnableEXT") == 0)
        return (PFN_vkVoidFunction)mv_cmd_set_depth_clip;
    if (strcmp(name, "vkCmdPipelineBarrier2") == 0)
        return (PFN_vkVoidFunction)mv_cmd_barrier2;
    return NULL;
}

static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_polygon_mode(VkCommandBuffer c, VkPolygonMode m) {
    (void)c; (void)m;
    g_mock->eds3_polygon_mode_calls++;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_depth_clamp(VkCommandBuffer c, VkBool32 e) {
    (void)c; (void)e;
    g_mock->eds3_depth_clamp_calls++;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_depth_clip(VkCommandBuffer c, VkBool32 e) {
    (void)c;
    g_mock->eds3_depth_clip_calls++;
    g_mock->last_eds3_depth_clip_enable = e;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_blend_en(
    VkCommandBuffer c, uint32_t first, uint32_t cnt, const VkBool32 *en) {
    (void)c; (void)first; (void)cnt; (void)en;
    g_mock->eds3_blend_en_calls++;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_blend_eq(
    VkCommandBuffer c, uint32_t first, uint32_t cnt, const VkColorBlendEquationEXT *eq) {
    (void)c; (void)first; (void)cnt; (void)eq;
    g_mock->eds3_blend_eq_calls++;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_write_mask(
    VkCommandBuffer c, uint32_t first, uint32_t cnt, const VkColorComponentFlags *m) {
    (void)c; (void)first; (void)cnt; (void)m;
    g_mock->eds3_write_mask_calls++;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_rast_samples(
    VkCommandBuffer c, VkSampleCountFlagBits s) {
    (void)c; (void)s;
    g_mock->eds3_rast_samples_calls++;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_sample_mask(
    VkCommandBuffer c, VkSampleCountFlagBits s, const VkSampleMask *m) {
    (void)c; (void)s; (void)m;
    g_mock->eds3_sample_mask_calls++;
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_alpha_to_cov(VkCommandBuffer c, VkBool32 e) {
    (void)c; (void)e;
    g_mock->eds3_alpha_to_cov_calls++;
}

static VKAPI_ATTR void VKAPI_CALL mv_get_desc_layout_size(
    VkDevice d, VkDescriptorSetLayout l, VkDeviceSize *sz) {
    (void)d; (void)l;
    if (sz) *sz = 256u;
}
static VKAPI_ATTR void VKAPI_CALL mv_get_desc_layout_offset(
    VkDevice d, VkDescriptorSetLayout l, uint32_t b, VkDeviceSize *off) {
    (void)d; (void)l;
    if (off) *off = (VkDeviceSize)b * 32u;
}
static VKAPI_ATTR void VKAPI_CALL mv_get_descriptor(
    VkDevice d, const VkDescriptorGetInfoEXT *info, size_t sz, void *dst) {
    (void)d;
    g_mock->get_desc_calls++;
    if (!dst || sz == 0u) return;
    memset(dst, 0, sz);
    uint8_t *out = (uint8_t *)dst;
    out[0] = (uint8_t)info->type;
    out[1] = 0xD8u;
    if (info->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && info->data.pStorageBuffer && sz >= 16u) {
        memcpy(out + 4u, &info->data.pStorageBuffer->address, 8u);
        uint32_t r32 = (uint32_t)info->data.pStorageBuffer->range;
        memcpy(out + 12u, &r32, 4u);
    } else if (info->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && info->data.pUniformBuffer && sz >= 16u) {
        memcpy(out + 4u, &info->data.pUniformBuffer->address, 8u);
    } else if (info->type == VK_DESCRIPTOR_TYPE_SAMPLER && info->data.pSampler && sz >= 16u) {
        uint64_t sh = (uint64_t)(uintptr_t)(*info->data.pSampler);
        memcpy(out + 4u, &sh, 8u);
    } else if (info->type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE && info->data.pSampledImage && sz >= 16u) {
        uint64_t vh = (uint64_t)(uintptr_t)info->data.pSampledImage->imageView;
        memcpy(out + 4u, &vh, 8u);
    } else if (info->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && info->data.pCombinedImageSampler && sz >= 24u) {
        uint64_t vh = (uint64_t)(uintptr_t)info->data.pCombinedImageSampler->imageView;
        uint64_t sh = (uint64_t)(uintptr_t)info->data.pCombinedImageSampler->sampler;
        memcpy(out + 4u, &vh, 8u);
        memcpy(out + 12u, &sh, 8u);
    }
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_bind_desc_bufs(
    VkCommandBuffer c, uint32_t cnt, const VkDescriptorBufferBindingInfoEXT *infos) {
    (void)c;
    g_mock->bind_desc_buf_calls++;
    for (uint32_t i = 0u; i < cnt && i < 2u; ++i) {
        g_mock->last_desc_buf_addrs[i] = infos[i].address;
        g_mock->last_desc_buf_usages[i] = infos[i].usage;
    }
}
static VKAPI_ATTR void VKAPI_CALL mv_cmd_set_desc_offsets(
    VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout l,
    uint32_t first_set, uint32_t cnt, const uint32_t *indices, const VkDeviceSize *offsets) {
    (void)c; (void)bp; (void)l; (void)first_set;
    g_mock->set_desc_offset_calls++;
    g_mock->last_desc_set_count = cnt;
    for (uint32_t i = 0u; i < cnt && i < 4u; ++i) {
        g_mock->last_desc_buf_indices[i] = indices[i];
        g_mock->last_desc_offsets[i] = offsets[i];
    }
}

#ifdef VK_KHR_PIPELINE_BINARY_EXTENSION_NAME
static VKAPI_ATTR VkResult VKAPI_CALL mv_create_pipeline_binaries(
    VkDevice d, const VkPipelineBinaryCreateInfoKHR *ci,
    const VkAllocationCallbacks *ac, VkPipelineBinaryHandlesInfoKHR *out) {
    (void)d; (void)ci; (void)ac;
    g_mock->pipeline_binary_calls++;
    if (g_mock->inject_pipeline_binary_fail || !g_mock->mock_pipeline_binary ||
        g_mock->mock_pipeline_binary_len == 0u) {
        if (out) out->pipelineBinaryCount = 0u;
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    if (!out->pPipelineBinaries) {
        out->pipelineBinaryCount = 1u;
        return VK_SUCCESS;
    }
    if (out->pipelineBinaryCount >= 1u) {
        out->pPipelineBinaries[0] = (VkPipelineBinaryKHR)mock_alloc_obj(
            MOCK_OBJ_PBIN, g_mock->mock_pipeline_binary_len, NULL);
        out->pipelineBinaryCount = 1u;
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mv_destroy_pipeline_binary(
    VkDevice d, VkPipelineBinaryKHR bin, const VkAllocationCallbacks *ac) {
    (void)d; (void)ac;
    mock_free_obj((uintptr_t)bin, MOCK_OBJ_PBIN);
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_get_pipeline_binary_data(
    VkDevice d, const VkPipelineBinaryDataInfoKHR *info,
    VkPipelineBinaryKeyKHR *key, size_t *sz, void *data) {
    (void)d; (void)info;
    if (key) {
        key->keySize = 16u;
        memset(key->key, 0x5Au, 16u);
    }
    if (!sz) return VK_ERROR_INITIALIZATION_FAILED;
    if (!g_mock->mock_pipeline_binary || g_mock->mock_pipeline_binary_len == 0u)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (!data) {
        *sz = g_mock->mock_pipeline_binary_len;
        return VK_SUCCESS;
    }
    size_t n = (*sz < g_mock->mock_pipeline_binary_len) ? *sz : g_mock->mock_pipeline_binary_len;
    memcpy(data, g_mock->mock_pipeline_binary, n);
    *sz = n;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_release_captured_pipeline_data(
    VkDevice d, const VkReleaseCapturedPipelineDataInfoKHR *info,
    const VkAllocationCallbacks *ac) {
    (void)d; (void)info; (void)ac;
    return VK_SUCCESS;
}
#endif

static VKAPI_ATTR void VKAPI_CALL mv_pd_fmt_props(VkPhysicalDevice pd, VkFormat fmt, VkFormatProperties *p) {
    (void)pd;
    memset(p, 0, sizeof(*p));
    p->optimalTilingFeatures =
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
        VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
    if (fmt == (VkFormat)1000470001) {
        if (!(g_mock && g_mock->omit_a8_storage))
            p->optimalTilingFeatures |= VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    } else if (fmt != VK_FORMAT_B8G8R8A8_SRGB && fmt != VK_FORMAT_R8G8B8A8_SRGB &&
               fmt != VK_FORMAT_R8_SRGB && fmt != VK_FORMAT_R8G8_SRGB &&
               !(g_mock && g_mock->omit_storage_image_support)) {
        p->optimalTilingFeatures |= VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL mv_pd_img_fmt_props(VkPhysicalDevice pd, VkFormat fmt,
                                                         VkImageType type, VkImageTiling tiling,
                                                         VkImageUsageFlags usage, VkImageCreateFlags flags,
                                                         VkImageFormatProperties *p) {
    (void)pd; (void)type; (void)tiling;
    memset(p, 0, sizeof(*p));
    const bool is_srgb = (fmt == VK_FORMAT_B8G8R8A8_SRGB || fmt == VK_FORMAT_R8G8B8A8_SRGB ||
                          fmt == VK_FORMAT_R8_SRGB || fmt == VK_FORMAT_R8G8_SRGB);
    if ((usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0u) {
        if (fmt == (VkFormat)1000470001 && g_mock && g_mock->omit_a8_storage)
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        if (g_mock && g_mock->omit_storage_image_support)
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        if (is_srgb && !(flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT))
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    p->maxExtent = (VkExtent3D){ 16384u, 16384u, 2048u };
    p->maxMipLevels = 15u;
    p->maxArrayLayers = 2048u;
    p->sampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
    p->maxResourceSize = UINT32_MAX;
    return VK_SUCCESS;
}

void mock_vk_fill_dispatch(gm_vk_dispatch_t *vk) {
    memset(vk, 0, sizeof(*vk));
    vk->create_instance                = mv_create_instance;
    vk->destroy_instance               = mv_destroy_instance;
    vk->enumerate_physical_devices     = mv_enum_pds;
    vk->get_pd_properties              = mv_pd_props;
    vk->get_pd_properties2             = mv_pd_props2;
    vk->get_pd_format_properties       = mv_pd_fmt_props;
    vk->get_pd_image_format_properties = mv_pd_img_fmt_props;
    vk->get_pd_memory_properties       = mv_pd_mem_props;
    vk->get_pd_queue_family_properties = mv_pd_qfs;
    vk->enumerate_device_ext_properties = mv_enum_exts;
    vk->get_pd_features2               = mv_pd_feats2;
    vk->create_device                  = mv_create_dev;
    vk->destroy_device                 = mv_destroy_dev;
    vk->get_device_queue               = mv_get_queue;
    vk->allocate_memory                = mv_alloc_mem;
    vk->free_memory                    = mv_free_mem;
    vk->map_memory                     = mv_map_mem;
    vk->unmap_memory                   = mv_unmap_mem;
    vk->create_buffer                  = mv_create_buf;
    vk->destroy_buffer                 = mv_destroy_buf;
    vk->bind_buffer_memory             = mv_bind_buf;
    vk->get_buffer_memory_requirements = mv_buf_reqs;
    vk->get_buffer_device_address      = mv_buf_bda;
    vk->create_image                   = mv_create_img;
    vk->destroy_image                  = mv_destroy_img;
    vk->bind_image_memory              = mv_bind_img;
    vk->get_image_memory_requirements  = mv_img_reqs;
    vk->create_pipeline_cache          = mv_create_pc;
    vk->destroy_pipeline_cache         = mv_destroy_pc;
    vk->get_pipeline_cache_data        = mv_get_pc_data;
    vk->merge_pipeline_caches          = mv_merge_pc;
    vk->create_graphics_pipelines      = mv_create_gfx_pipes;
    vk->create_compute_pipelines       = mv_create_comp_pipes;
    vk->destroy_pipeline               = mv_destroy_pipe;
    vk->create_sampler                 = mv_create_smp;
    vk->destroy_sampler                = mv_destroy_smp;
    vk->create_semaphore               = mv_create_sem;
    vk->destroy_semaphore              = mv_destroy_sem;
    vk->queue_submit                   = mv_queue_submit;
    vk->cmd_bind_pipeline              = mv_cmd_bind_pipe;
    vk->cmd_push_descriptor_set        = mv_cmd_push_desc;
    vk->cmd_push_constants             = mv_cmd_push_const;
    vk->cmd_pipeline_barrier           = mv_cmd_barrier;
    vk->cmd_pipeline_barrier2          = mv_cmd_barrier2;
    vk->cmd_copy_buffer                = mv_cmd_copy_buf;
    vk->cmd_fill_buffer                = mv_cmd_fill_buf;
    vk->cmd_begin_rendering            = mv_cmd_begin_rendering;
    vk->cmd_end_rendering              = mv_cmd_end_rendering;
    vk->cmd_draw                       = mv_cmd_draw;
    vk->cmd_dispatch                   = mv_cmd_dispatch;
    vk->cmd_dispatch_indirect          = mv_cmd_dispatch_ind;
    vk->cmd_set_rendering_attachment_locations   = mv_cmd_set_render_att_locs;
    vk->cmd_set_rendering_input_attachment_indices = mv_cmd_set_render_inp_indices;
    vk->create_shaders                 = mv_create_shaders;
    vk->destroy_shader                 = mv_destroy_shader;
    vk->get_shader_binary_data         = mv_get_shader_binary;
    vk->cmd_bind_shaders               = mv_cmd_bind_shaders;
    vk->cmd_set_viewport_with_count    = mv_cmd_set_viewport_with_count;
    vk->cmd_set_scissor_with_count     = mv_cmd_set_scissor_with_count;
    vk->cmd_set_cull_mode              = mv_cmd_set_cull_mode;
    vk->cmd_set_front_face             = mv_cmd_set_front_face;
    vk->cmd_set_vertex_input           = mv_cmd_set_vertex_input;
    vk->get_device_proc_addr           = mv_get_dev_proc_addr;
    vk->cmd_set_rasterizer_discard_enable = mv_cmd_set_rast_discard;
    vk->cmd_set_depth_bias_enable      = mv_cmd_set_depth_bias_en;
    vk->cmd_set_depth_bias             = mv_cmd_set_depth_bias;
    vk->cmd_set_blend_constants        = mv_cmd_set_blend_constants;
    vk->cmd_set_stencil_compare_mask   = mv_cmd_set_stencil_compare_mask;
    vk->cmd_set_stencil_write_mask     = mv_cmd_set_stencil_write_mask;
    vk->cmd_set_stencil_reference      = mv_cmd_set_stencil_reference;
    vk->cmd_set_polygon_mode           = mv_cmd_set_polygon_mode;
    vk->cmd_set_depth_clamp_enable     = mv_cmd_set_depth_clamp;
    vk->cmd_set_depth_clip_enable      = mv_cmd_set_depth_clip;
    vk->cmd_set_color_blend_enable     = mv_cmd_set_blend_en;
    vk->cmd_set_color_blend_equation   = mv_cmd_set_blend_eq;
    vk->cmd_set_color_write_mask       = mv_cmd_set_write_mask;
    vk->cmd_set_rasterization_samples  = mv_cmd_set_rast_samples;
    vk->cmd_set_sample_mask            = mv_cmd_set_sample_mask;
    vk->cmd_set_alpha_to_coverage_enable = mv_cmd_set_alpha_to_cov;
    vk->cmd_set_alpha_to_one_enable    = mv_cmd_set_alpha_to_one;
    vk->cmd_set_logic_op_enable        = mv_cmd_set_logic_op_en;
    vk->cmd_set_logic_op               = mv_cmd_set_logic_op;
    vk->cmd_set_provoking_vertex_mode  = mv_cmd_set_provoking_vertex_mode;
    vk->get_descriptor_set_layout_size = mv_get_desc_layout_size;
    vk->get_descriptor_set_layout_binding_offset = mv_get_desc_layout_offset;
    vk->get_descriptor                 = mv_get_descriptor;
    vk->cmd_bind_descriptor_buffers    = mv_cmd_bind_desc_bufs;
    vk->cmd_set_descriptor_buffer_offsets = mv_cmd_set_desc_offsets;
#ifdef VK_KHR_PIPELINE_BINARY_EXTENSION_NAME
    vk->create_pipeline_binaries       = mv_create_pipeline_binaries;
    vk->destroy_pipeline_binary        = mv_destroy_pipeline_binary;
    vk->get_pipeline_binary_data       = mv_get_pipeline_binary_data;
    vk->release_captured_pipeline_data = mv_release_captured_pipeline_data;
#endif
}

static const char *mv_plat_getenv(void *ctx, const char *key) {
    return mock_vk_get_env((const mock_vk_state_t *)ctx, key);
}

static int mv_plat_setenv(void *ctx, const char *key, const char *val, int overwrite) {
    mock_vk_state_t *st = (mock_vk_state_t *)ctx;
    if (!st || !key || !val) return -1;
    if (!overwrite && mock_vk_get_env(st, key) != NULL) return 0;
    mock_vk_set_env(st, key, val);
    return 0;
}

static int mv_plat_unsetenv(void *ctx, const char *key) {
    mock_vk_state_t *st = (mock_vk_state_t *)ctx;
    if (!st || !key) return -1;
    mock_vk_unset_env(st, key);
    return 0;
}

static uint64_t mv_plat_now(void *ctx) {
    mock_vk_state_t *st = (mock_vk_state_t *)ctx;
    return st->mock_clock_ns;
}

static int mv_plat_bar0(void *ctx, uint64_t *out_bar0, uint64_t *out_vram) {
    mock_vk_state_t *st = (mock_vk_state_t *)ctx;
    *out_bar0 = st->bar0_bytes;
    *out_vram = st->vram_heap_bytes;
    return 0;
}

static int mv_plat_fsync(void *ctx, int fd) {
    mock_vk_state_t *st = (mock_vk_state_t *)ctx;
    if (st->inject_fsync_errno) {
        errno = st->inject_fsync_errno;
        return -1;
    }
    return fsync(fd);
}

static const char *mv_plat_proc_name(void *ctx) {
    const mock_vk_state_t *st = (const mock_vk_state_t *)ctx;
    return st ? st->proc_name : NULL;
}

void mock_vk_fill_platform(mock_vk_state_t *st, gm_platform_ops_t *plat) {
    *plat = gm_platform_posix_default();
    plat->ctx = st;
    plat->getenv_fn = mv_plat_getenv;
    plat->setenv_fn = mv_plat_setenv;
    plat->unsetenv_fn = mv_plat_unsetenv;
    plat->now_ns_fn = mv_plat_now;
    plat->query_bar0_bytes_fn = mv_plat_bar0;
    plat->fsync_fn = mv_plat_fsync;
    plat->proc_name_fn = mv_plat_proc_name;
}
