/*
 * gm_desc_buffer.c - VK_EXT_descriptor_buffer ring allocator and direct
 * vkGetDescriptorEXT writer with wraparound protection and automatic legacy fallback.
 *
 * SPDX-License-Identifier: MIT
 */
#include "gm_desc_buffer.h"

static pthread_once_t g_db_env_once = PTHREAD_ONCE_INIT;
static bool           g_db_env_killed_cached = false;

static void gm_db_init_env_once(void) {
    const char *v = getenv("GARNET_DESC_BUFFER");
    g_db_env_killed_cached = (v && strcmp(v, "0") == 0);
}

static bool gm_db_env_killed(const gm_vk_device_t *vkd) {
    if (vkd && vkd->plat.getenv_fn) {
        const char *v = vkd->plat.getenv_fn(vkd->plat.ctx, "GARNET_DESC_BUFFER");
        return v && strcmp(v, "0") == 0;
    }
    pthread_once(&g_db_env_once, gm_db_init_env_once);
    return g_db_env_killed_cached;
}

static VkDeviceSize gm_db_align_up(VkDeviceSize v, VkDeviceSize align) {
    if (align <= 1u) return v;
    VkDeviceSize rem = v % align;
    if (rem == 0u) return v;
    VkDeviceSize add = align - rem;
    if (v > UINT64_MAX - add) return UINT64_MAX;
    return v + add;
}

bool gm_db_is_enabled(const gm_vk_device_t *vkd) {
    if (!vkd || !vkd->ok || vkd->is_ws) return false;
    if (!vkd->feats.descriptor_buffer || !vkd->feats.buffer_device_address) return false;
    if (!vkd->vk.create_buffer || !vkd->vk.destroy_buffer ||
        !vkd->vk.allocate_memory || !vkd->vk.free_memory ||
        !vkd->vk.bind_buffer_memory || !vkd->vk.map_memory ||
        !vkd->vk.get_buffer_memory_requirements ||
        !vkd->vk.get_buffer_device_address ||
        !vkd->vk.get_descriptor ||
        !vkd->vk.cmd_bind_descriptor_buffers ||
        !vkd->vk.cmd_set_descriptor_buffer_offsets) {
        return false;
    }
    if (gm_db_env_killed(vkd)) return false;
    return true;
}

static void gm_db_ring_destroy(gm_vk_device_t *vkd, gm_db_ring_t *r) {
    if (!r) return;
    if (vkd) {
        if (r->mapped && r->memory != VK_NULL_HANDLE && vkd->vk.unmap_memory) {
            vkd->vk.unmap_memory(vkd->dev, r->memory);
        }
        if (r->buffer != VK_NULL_HANDLE && vkd->vk.destroy_buffer) {
            vkd->vk.destroy_buffer(vkd->dev, r->buffer, NULL);
        }
        if (r->memory != VK_NULL_HANDLE && vkd->vk.free_memory) {
            vkd->vk.free_memory(vkd->dev, r->memory, NULL);
        }
    }
    memset(r, 0, sizeof(*r));
}

static VkResult gm_db_ring_create(gm_vk_device_t *vkd,
                                  gm_db_ring_t *r,
                                  VkDeviceSize capacity,
                                  VkDeviceSize offset_align,
                                  VkDeviceSize hw_max_range,
                                  bool is_sampler_ring,
                                  bool allow_resources) {
    memset(r, 0, sizeof(*r));
    if (offset_align == 0u) offset_align = 64u;
    if (hw_max_range > 0u && capacity > hw_max_range)
        capacity = hw_max_range;
    /* Round capacity down to a whole multiple of offset_alignment so wrap math stays exact. */
    capacity = (capacity / offset_align) * offset_align;
    if (capacity < offset_align) return VK_ERROR_INITIALIZATION_FAILED;

    VkBufferUsageFlags usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    if (is_sampler_ring) usage |= VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT;
    if (allow_resources) usage |= VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT;

    const uint32_t qfis[2] = { vkd->gfx_qfi, vkd->compute_qfi };
    const bool concurrent_q = (vkd->async_compute_on && vkd->gfx_qfi != vkd->compute_qfi);
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = NULL,
        .flags = 0u,
        .size = capacity,
        .usage = usage,
        .sharingMode = concurrent_q ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = concurrent_q ? 2u : 0u,
        .pQueueFamilyIndices = concurrent_q ? qfis : NULL,
    };
    VkResult res = vkd->vk.create_buffer(vkd->dev, &bci, NULL, &r->buffer);
    if (res != VK_SUCCESS || r->buffer == VK_NULL_HANDLE) {
        r->buffer = VK_NULL_HANDLE;
        return (res != VK_SUCCESS) ? res : VK_ERROR_INITIALIZATION_FAILED;
    }

    VkMemoryRequirements reqs;
    memset(&reqs, 0, sizeof(reqs));
    vkd->vk.get_buffer_memory_requirements(vkd->dev, r->buffer, &reqs);
    if (reqs.size < capacity) reqs.size = capacity;

    const VkMemoryPropertyFlags host_flags =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const bool small_bar = !vkd->bar.full_bar;
    int mem_idx;
    if (small_bar) {
        /* Small-BAR: descriptor rings are tiny and must not consume the shared
         * visible-VRAM app cap, so prefer non-DEVICE_LOCAL host-visible GTT memory. */
        mem_idx = gm_vk_find_mem_type(
            &vkd->mem_props, reqs.memoryTypeBits,
            host_flags,
            0u,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mem_idx < 0) {
            mem_idx = gm_vk_find_mem_type(
                &vkd->mem_props, reqs.memoryTypeBits,
                host_flags,
                0u,
                0u);
        }
    } else {
        mem_idx = gm_vk_find_mem_type(
            &vkd->mem_props, reqs.memoryTypeBits,
            host_flags,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            0u);
    }
    if (mem_idx < 0) {
        gm_db_ring_destroy(vkd, r);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    VkMemoryAllocateFlagsInfo afi = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .pNext = NULL,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
        .deviceMask = 0u,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &afi,
        .allocationSize = reqs.size,
        .memoryTypeIndex = (uint32_t)mem_idx,
    };
    res = vkd->vk.allocate_memory(vkd->dev, &mai, NULL, &r->memory);
    if ((res != VK_SUCCESS || r->memory == VK_NULL_HANDLE) && !small_bar) {
        /* Full-BAR: if device-local host-visible VRAM allocation fails, retry once
         * with a non-DEVICE_LOCAL host-visible (GTT) type before failing. */
        r->memory = VK_NULL_HANDLE;
        int fb_idx = gm_vk_find_mem_type(
            &vkd->mem_props, reqs.memoryTypeBits,
            host_flags,
            0u,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (fb_idx < 0 || fb_idx == mem_idx) {
            fb_idx = gm_vk_find_mem_type(
                &vkd->mem_props, reqs.memoryTypeBits,
                host_flags,
                0u,
                0u);
        }
        if (fb_idx >= 0 && fb_idx != mem_idx) {
            mai.memoryTypeIndex = (uint32_t)fb_idx;
            res = vkd->vk.allocate_memory(vkd->dev, &mai, NULL, &r->memory);
        }
    }
    if (res != VK_SUCCESS || r->memory == VK_NULL_HANDLE) {
        r->memory = VK_NULL_HANDLE;
        gm_db_ring_destroy(vkd, r);
        return (res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    res = vkd->vk.bind_buffer_memory(vkd->dev, r->buffer, r->memory, 0u);
    if (res != VK_SUCCESS) {
        gm_db_ring_destroy(vkd, r);
        return res;
    }

    void *ptr = NULL;
    res = vkd->vk.map_memory(vkd->dev, r->memory, 0u, capacity, 0u, &ptr);
    if (res != VK_SUCCESS || !ptr) {
        gm_db_ring_destroy(vkd, r);
        return (res != VK_SUCCESS) ? res : VK_ERROR_MEMORY_MAP_FAILED;
    }

    VkBufferDeviceAddressInfo bdai = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
        .pNext = NULL,
        .buffer = r->buffer,
    };
    VkDeviceAddress va = vkd->vk.get_buffer_device_address(vkd->dev, &bdai);
    if (va == 0u) {
        gm_db_ring_destroy(vkd, r);
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    r->mapped = (uint8_t *)ptr;
    r->gpu_va = va;
    r->capacity = capacity;
    r->offset_alignment = offset_align;
    r->is_sampler_ring = is_sampler_ring;
    return VK_SUCCESS;
}

VkResult gm_db_mgr_init(gm_desc_buf_mgr_t *mgr,
                        gm_vk_device_t *vkd,
                        VkDeviceSize res_ring_bytes,
                        VkDeviceSize smp_ring_bytes) {
    if (!mgr) return VK_ERROR_INITIALIZATION_FAILED;
    memset(mgr, 0, sizeof(*mgr));
    mgr->vkd = vkd;
    gm_mutex_init(&mgr->mu, GM_LOCK_RANK_POOL, "desc_buffer_ring_mu");
    mgr->mode = GM_DB_MODE_LEGACY_FALLBACK;

    if (!gm_db_is_enabled(vkd)) {
        return VK_SUCCESS;
    }

    mgr->props = vkd->desc_buf_props;
    if (mgr->props.descriptorBufferOffsetAlignment == 0u)
        mgr->props.descriptorBufferOffsetAlignment = 64u;
    if (mgr->props.uniformBufferDescriptorSize == 0u)
        mgr->props.uniformBufferDescriptorSize = 16u;
    if (mgr->props.storageBufferDescriptorSize == 0u)
        mgr->props.storageBufferDescriptorSize = 16u;
    if (mgr->props.sampledImageDescriptorSize == 0u)
        mgr->props.sampledImageDescriptorSize = 32u;
    if (mgr->props.storageImageDescriptorSize == 0u)
        mgr->props.storageImageDescriptorSize = 32u;
    if (mgr->props.samplerDescriptorSize == 0u)
        mgr->props.samplerDescriptorSize = 16u;
    if (mgr->props.combinedImageSamplerDescriptorSize == 0u)
        mgr->props.combinedImageSamplerDescriptorSize = 48u;
    if (mgr->props.uniformTexelBufferDescriptorSize == 0u)
        mgr->props.uniformTexelBufferDescriptorSize = 16u;
    if (mgr->props.storageTexelBufferDescriptorSize == 0u)
        mgr->props.storageTexelBufferDescriptorSize = 16u;
    if (mgr->props.inputAttachmentDescriptorSize == 0u)
        mgr->props.inputAttachmentDescriptorSize = 32u;
    if (mgr->props.accelerationStructureDescriptorSize == 0u)
        mgr->props.accelerationStructureDescriptorSize = 16u;

    VkDeviceSize res_sz = res_ring_bytes ? res_ring_bytes : GM_DB_DEFAULT_RES_RING_BYTES;
    VkDeviceSize smp_sz = smp_ring_bytes ? smp_ring_bytes : GM_DB_DEFAULT_SMP_RING_BYTES;

    VkResult r = gm_db_ring_create(vkd, &mgr->res_ring, res_sz,
                                   mgr->props.descriptorBufferOffsetAlignment,
                                   mgr->props.maxResourceDescriptorBufferRange,
                                   false, true);
    if (r != VK_SUCCESS) {
        /* Fail closed into legacy Set-0/Set-1 fallback with zero leaks. */
        mgr->mode = GM_DB_MODE_LEGACY_FALLBACK;
        return VK_SUCCESS;
    }

    const bool smp_allow_res = (mgr->props.maxResourceDescriptorBufferBindings == 0u ||
                                mgr->props.maxResourceDescriptorBufferBindings >= 2u);
    VkDeviceSize smp_max_range = mgr->props.maxSamplerDescriptorBufferRange;
    if (smp_allow_res && mgr->props.maxResourceDescriptorBufferRange > 0u &&
        (smp_max_range == 0u || mgr->props.maxResourceDescriptorBufferRange < smp_max_range)) {
        smp_max_range = mgr->props.maxResourceDescriptorBufferRange;
    }
    r = gm_db_ring_create(vkd, &mgr->smp_ring, smp_sz,
                          mgr->props.descriptorBufferOffsetAlignment,
                          smp_max_range,
                          true, smp_allow_res);
    if (r != VK_SUCCESS) {
        gm_db_ring_destroy(vkd, &mgr->res_ring);
        mgr->mode = GM_DB_MODE_LEGACY_FALLBACK;
        return VK_SUCCESS;
    }

    mgr->smp_ring_allows_resources = smp_allow_res;
    mgr->mode = GM_DB_MODE_DESCRIPTOR_BUFFER;
    return VK_SUCCESS;
}

void gm_db_mgr_destroy(gm_desc_buf_mgr_t *mgr) {
    if (!mgr) return;
    gm_mutex_lock(&mgr->mu);
    gm_db_ring_destroy(mgr->vkd, &mgr->res_ring);
    gm_db_ring_destroy(mgr->vkd, &mgr->smp_ring);
    mgr->mode = GM_DB_MODE_LEGACY_FALLBACK;
    gm_mutex_unlock(&mgr->mu);
    gm_mutex_destroy(&mgr->mu);
}

size_t gm_db_descriptor_size(const gm_desc_buf_mgr_t *mgr, VkDescriptorType type) {
    if (!mgr) return 0u;
    switch (type) {
    case VK_DESCRIPTOR_TYPE_SAMPLER:
        return mgr->props.samplerDescriptorSize;
    case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
        return mgr->props.combinedImageSamplerDescriptorSize;
    case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        return mgr->props.sampledImageDescriptorSize;
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        return mgr->props.storageImageDescriptorSize;
    case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        return mgr->props.uniformTexelBufferDescriptorSize;
    case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
        return mgr->props.storageTexelBufferDescriptorSize;
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
        return mgr->props.uniformBufferDescriptorSize;
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
        return mgr->props.storageBufferDescriptorSize;
    case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
        return mgr->props.inputAttachmentDescriptorSize;
    case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR:
        return mgr->props.accelerationStructureDescriptorSize;
    default:
        return 0u;
    }
}

static bool gm_db_ring_alloc_locked(gm_db_ring_t *r,
                                    VkDeviceSize size_bytes,
                                    gm_db_slice_t *out) {
    if (!r || !out || !r->mapped || r->capacity == 0u || size_bytes == 0u) return false;

    const VkDeviceSize aligned_sz = gm_db_align_up(size_bytes, r->offset_alignment);
    if (aligned_sz == UINT64_MAX || aligned_sz > r->capacity) {
        r->overflow_fallbacks++;
        return false;
    }

    VkDeviceSize aligned_head = gm_db_align_up(r->head, r->offset_alignment);
    VkDeviceSize offset = 0u;
    VkDeviceSize consumed = 0u;
    VkDeviceSize next_head = 0u;

    if (aligned_head <= r->capacity && (r->capacity - aligned_head) >= aligned_sz) {
        /* Contiguous allocation without wraparound. */
        const VkDeviceSize gap = aligned_head - r->head;
        consumed = gap + aligned_sz;
        if (consumed > r->capacity - r->in_use) {
            r->overflow_fallbacks++;
            return false;
        }
        offset = aligned_head;
        next_head = aligned_head + aligned_sz;
        if (next_head == r->capacity) next_head = 0u;
    } else if (r->in_use == 0u) {
        /* Empty ring: wrap cleanly to offset 0 with zero tail-padding waste. */
        r->head = 0u;
        r->tail = 0u;
        consumed = aligned_sz;
        offset = 0u;
        next_head = aligned_sz;
        if (next_head == r->capacity) next_head = 0u;
        r->wrap_count++;
    } else {
        /* Wraparound to offset 0; guard against overlapping tail / live GPU descriptors. */
        const VkDeviceSize pad = r->capacity - r->head;
        if (pad > UINT64_MAX - aligned_sz) {
            r->overflow_fallbacks++;
            return false;
        }
        consumed = pad + aligned_sz;
        if (consumed > r->capacity - r->in_use) {
            r->overflow_fallbacks++;
            return false;
        }
        offset = 0u;
        next_head = aligned_sz;
        if (next_head == r->capacity) next_head = 0u;
        r->wrap_count++;
    }

    r->head = next_head;
    r->in_use += consumed;
    r->total_allocated += consumed;
    r->frame_bytes_accum += consumed;
    r->alloc_count++;

    out->offset = offset;
    out->size = aligned_sz;
    out->cpu_ptr = r->mapped + offset;
    out->gpu_va = r->gpu_va + offset;
    out->is_sampler = r->is_sampler_ring;
    out->allows_resources = !r->is_sampler_ring;
    return true;
}

gm_db_set_kind_t gm_db_classify_set_types(gm_desc_buf_mgr_t *mgr,
                                          const uint32_t *vk_types,
                                          uint32_t count,
                                          bool uses_bindless_heap) {
    if (!mgr || !vk_types || count == 0u || uses_bindless_heap)
        return GM_DB_SET_NONE;
    if (!gm_db_is_enabled(mgr->vkd))
        return GM_DB_SET_NONE;

    gm_mutex_lock(&mgr->mu);
    const bool ready = (mgr->mode == GM_DB_MODE_DESCRIPTOR_BUFFER);
    const bool smp_allows_res = mgr->smp_ring_allows_resources;
    gm_mutex_unlock(&mgr->mu);
    if (!ready) return GM_DB_SET_NONE;

    bool has_res = false;
    bool has_smp = false;
    for (uint32_t i = 0u; i < count; ++i) {
        switch ((VkDescriptorType)vk_types[i]) {
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
            has_res = true;
            break;
        case VK_DESCRIPTOR_TYPE_SAMPLER:
            has_smp = true;
            break;
        case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
            has_res = true;
            has_smp = true;
            break;
        default:
            /* Fail closed for acceleration structures or unknown descriptor types. */
            return GM_DB_SET_NONE;
        }
    }
    if (has_smp && has_res)
        return smp_allows_res ? GM_DB_SET_COMBINED : GM_DB_SET_NONE;
    if (has_smp)
        return GM_DB_SET_SAMPLER_ONLY;
    if (has_res)
        return GM_DB_SET_RESOURCE_ONLY;
    return GM_DB_SET_NONE;
}

bool gm_db_slice_va_matches_hi(const gm_db_slice_t *slice, uint32_t address32_hi) {
    if (!slice || slice->gpu_va == 0ull || slice->size == 0u) return false;
    if (slice->gpu_va > UINT64_MAX - (slice->size - 1u)) return false;
    const uint64_t end_va = slice->gpu_va + (slice->size - 1u);
    return ((uint32_t)(slice->gpu_va >> 32) == address32_hi) &&
           ((uint32_t)(end_va >> 32) == address32_hi);
}

bool gm_db_alloc_resource_slice(gm_desc_buf_mgr_t *mgr,
                                VkDeviceSize size_bytes,
                                gm_db_slice_t *out_slice) {
    if (!mgr || !out_slice) return false;
    memset(out_slice, 0, sizeof(*out_slice));
    gm_mutex_lock(&mgr->mu);
    if (mgr->mode != GM_DB_MODE_DESCRIPTOR_BUFFER) {
        gm_mutex_unlock(&mgr->mu);
        return false;
    }
    bool ok = gm_db_ring_alloc_locked(&mgr->res_ring, size_bytes, out_slice);
    gm_mutex_unlock(&mgr->mu);
    return ok;
}

bool gm_db_alloc_sampler_slice(gm_desc_buf_mgr_t *mgr,
                               VkDeviceSize size_bytes,
                               gm_db_slice_t *out_slice) {
    if (!mgr || !out_slice) return false;
    memset(out_slice, 0, sizeof(*out_slice));
    gm_mutex_lock(&mgr->mu);
    if (mgr->mode != GM_DB_MODE_DESCRIPTOR_BUFFER) {
        gm_mutex_unlock(&mgr->mu);
        return false;
    }
    bool ok = gm_db_ring_alloc_locked(&mgr->smp_ring, size_bytes, out_slice);
    gm_mutex_unlock(&mgr->mu);
    return ok;
}

bool gm_db_alloc_combined_slice(gm_desc_buf_mgr_t *mgr,
                                VkDeviceSize size_bytes,
                                gm_db_slice_t *out_slice) {
    if (!mgr || !out_slice) return false;
    memset(out_slice, 0, sizeof(*out_slice));
    gm_mutex_lock(&mgr->mu);
    if (mgr->mode != GM_DB_MODE_DESCRIPTOR_BUFFER || !mgr->smp_ring_allows_resources) {
        gm_mutex_unlock(&mgr->mu);
        return false;
    }
    bool ok = gm_db_ring_alloc_locked(&mgr->smp_ring, size_bytes, out_slice);
    if (ok) out_slice->allows_resources = true;
    gm_mutex_unlock(&mgr->mu);
    return ok;
}

static uint64_t gm_db_min_pin_locked(const gm_desc_buf_mgr_t *mgr, bool is_smp) {
    uint64_t min_pin = UINT64_MAX;
    for (uint32_t i = 0u; i < GM_DB_MAX_ACTIVE_RECORDERS; ++i) {
        if (!mgr->recorders[i].active) continue;
        uint64_t p = is_smp ? mgr->recorders[i].smp_pin : mgr->recorders[i].res_pin;
        if (p < min_pin) min_pin = p;
    }
    if (mgr->overflow_recorder_count > 0u) {
        uint64_t p = is_smp ? mgr->overflow_smp_pin : mgr->overflow_res_pin;
        if (p < min_pin) min_pin = p;
    }
    return min_pin;
}

static void gm_db_ring_advance_reclaim_locked(gm_db_ring_t *r, uint64_t min_pin) {
    uint64_t target = r->completed_pos;
    if (min_pin < target) {
        if (r->completed_pos > r->total_reclaimed) {
            r->recorder_pin_stalls++;
        }
        target = min_pin;
    }
    if (target > r->total_allocated) target = r->total_allocated;
    if (target <= r->total_reclaimed) return;

    const uint64_t freed = target - r->total_reclaimed;
    r->total_reclaimed = target;
    if (r->capacity > 0u) {
        r->tail = (r->tail + (VkDeviceSize)(freed % r->capacity)) % r->capacity;
    }
    r->in_use = (VkDeviceSize)(r->total_allocated - r->total_reclaimed);
}

static bool gm_db_ring_push_mark_locked(gm_db_ring_t *r,
                                        uint64_t serial,
                                        bool has_pin,
                                        uint64_t pin_pos) {
    if (has_pin) {
        /* If an earlier-committed CB already retired past this recorder's start pin
         * while this recorder was still open, clamp completed_pos back to pin_pos and
         * raise the serial on any in-flight marks past pin_pos so this CB's slices
         * remain live until submit_serial completes. */
        if (pin_pos < r->completed_pos) {
            r->completed_pos = pin_pos;
        }
        for (uint32_t i = 0u; i < r->mark_count; ++i) {
            uint32_t idx = (r->mark_head + i) % GM_DB_MAX_FRAMES_IN_FLIGHT;
            if (r->marks[idx].end_pos > pin_pos && serial > r->marks[idx].serial) {
                r->marks[idx].serial = serial;
            }
        }
    }

    const uint64_t end_pos = r->total_allocated;
    r->frame_bytes_accum = 0u;

    if (r->mark_count > 0u) {
        uint32_t last_idx = (r->mark_head + r->mark_count - 1u) % GM_DB_MAX_FRAMES_IN_FLIGHT;
        if (r->marks[last_idx].end_pos == end_pos && r->marks[last_idx].serial >= serial) {
            return true;
        }
        if (r->mark_count >= GM_DB_MAX_FRAMES_IN_FLIGHT) {
            if (serial > r->marks[last_idx].serial) {
                r->marks[last_idx].serial = serial;
            }
            if (end_pos > r->marks[last_idx].end_pos) {
                r->marks[last_idx].end_pos = end_pos;
            }
            return true;
        }
    }

    uint32_t idx = (r->mark_head + r->mark_count) % GM_DB_MAX_FRAMES_IN_FLIGHT;
    r->marks[idx].serial = serial;
    r->marks[idx].end_pos = end_pos;
    r->mark_count++;
    return true;
}

static void gm_db_ring_reclaim_locked(gm_db_ring_t *r,
                                      uint64_t completed_serial,
                                      uint64_t min_pin) {
    while (r->mark_count > 0u) {
        gm_db_frame_mark_t *m = &r->marks[r->mark_head];
        if (m->serial > completed_serial) break;
        if (m->end_pos > r->completed_pos) {
            r->completed_pos = m->end_pos;
        }
        r->mark_head = (r->mark_head + 1u) % GM_DB_MAX_FRAMES_IN_FLIGHT;
        r->mark_count--;
    }
    gm_db_ring_advance_reclaim_locked(r, min_pin);
}

static bool gm_db_pop_recorder_locked(gm_desc_buf_mgr_t *mgr,
                                      uint64_t recorder_id,
                                      uint64_t *out_res_pin,
                                      uint64_t *out_smp_pin) {
    if (recorder_id == 0ull) return false;
    for (uint32_t i = 0u; i < GM_DB_MAX_ACTIVE_RECORDERS; ++i) {
        if (mgr->recorders[i].active && mgr->recorders[i].id == recorder_id) {
            if (out_res_pin) *out_res_pin = mgr->recorders[i].res_pin;
            if (out_smp_pin) *out_smp_pin = mgr->recorders[i].smp_pin;
            mgr->recorders[i].active = false;
            mgr->recorders[i].id = 0ull;
            if (mgr->active_recorder_count > 0u) mgr->active_recorder_count--;
            return true;
        }
    }
    if (mgr->overflow_recorder_count > 0u) {
        if (out_res_pin) *out_res_pin = mgr->overflow_res_pin;
        if (out_smp_pin) *out_smp_pin = mgr->overflow_smp_pin;
        mgr->overflow_recorder_count--;
        if (mgr->overflow_recorder_count == 0u) {
            mgr->overflow_res_pin = 0ull;
            mgr->overflow_smp_pin = 0ull;
        }
        return true;
    }
    return false;
}

uint64_t gm_db_begin_recording(gm_desc_buf_mgr_t *mgr) {
    if (!mgr) return 0ull;
    gm_mutex_lock(&mgr->mu);
    if (mgr->mode != GM_DB_MODE_DESCRIPTOR_BUFFER) {
        gm_mutex_unlock(&mgr->mu);
        return 0ull;
    }
    uint64_t id = ++mgr->next_recorder_id;
    if (id == 0ull) id = ++mgr->next_recorder_id;

    bool placed = false;
    for (uint32_t i = 0u; i < GM_DB_MAX_ACTIVE_RECORDERS; ++i) {
        if (!mgr->recorders[i].active) {
            mgr->recorders[i].id = id;
            mgr->recorders[i].res_pin = mgr->res_ring.total_allocated;
            mgr->recorders[i].smp_pin = mgr->smp_ring.total_allocated;
            mgr->recorders[i].active = true;
            mgr->active_recorder_count++;
            placed = true;
            break;
        }
    }
    if (!placed) {
        if (mgr->overflow_recorder_count == 0u) {
            mgr->overflow_res_pin = mgr->res_ring.total_allocated;
            mgr->overflow_smp_pin = mgr->smp_ring.total_allocated;
        } else {
            if (mgr->res_ring.total_allocated < mgr->overflow_res_pin)
                mgr->overflow_res_pin = mgr->res_ring.total_allocated;
            if (mgr->smp_ring.total_allocated < mgr->overflow_smp_pin)
                mgr->overflow_smp_pin = mgr->smp_ring.total_allocated;
        }
        mgr->overflow_recorder_count++;
    }
    gm_mutex_unlock(&mgr->mu);
    return id;
}

bool gm_db_commit_recording(gm_desc_buf_mgr_t *mgr, uint64_t recorder_id, uint64_t submit_serial) {
    if (!mgr) return false;
    gm_mutex_lock(&mgr->mu);
    if (mgr->mode != GM_DB_MODE_DESCRIPTOR_BUFFER) {
        gm_mutex_unlock(&mgr->mu);
        return true;
    }
    uint64_t res_pin = 0ull, smp_pin = 0ull;
    const bool has_pin = gm_db_pop_recorder_locked(mgr, recorder_id, &res_pin, &smp_pin);
    (void)gm_db_ring_push_mark_locked(&mgr->res_ring, submit_serial, has_pin, res_pin);
    (void)gm_db_ring_push_mark_locked(&mgr->smp_ring, submit_serial, has_pin, smp_pin);
    /* Advance reclaim for any already-completed prefix that was previously held only by this recorder. */
    gm_db_ring_advance_reclaim_locked(&mgr->res_ring, gm_db_min_pin_locked(mgr, false));
    gm_db_ring_advance_reclaim_locked(&mgr->smp_ring, gm_db_min_pin_locked(mgr, true));
    gm_mutex_unlock(&mgr->mu);
    return true;
}

static void gm_db_ring_on_abort_locked(gm_db_ring_t *r, bool no_active_recorders, uint64_t min_pin) {
    if (no_active_recorders) {
        if (r->mark_count == 0u) {
            /* No GPU marks in flight and no active recorders: abandoned slices can be reclaimed now. */
            if (r->total_allocated > r->completed_pos) {
                r->completed_pos = r->total_allocated;
            }
            r->frame_bytes_accum = 0u;
        } else {
            /* Fold abandoned post-mark slices into the tail in-flight mark so they reclaim on its retirement. */
            uint32_t last_idx = (r->mark_head + r->mark_count - 1u) % GM_DB_MAX_FRAMES_IN_FLIGHT;
            if (r->total_allocated > r->marks[last_idx].end_pos) {
                r->marks[last_idx].end_pos = r->total_allocated;
            }
            r->frame_bytes_accum = 0u;
        }
    }
    gm_db_ring_advance_reclaim_locked(r, min_pin);
}

void gm_db_abort_recording(gm_desc_buf_mgr_t *mgr, uint64_t recorder_id) {
    if (!mgr || recorder_id == 0ull) return;
    gm_mutex_lock(&mgr->mu);
    if (mgr->mode == GM_DB_MODE_DESCRIPTOR_BUFFER) {
        (void)gm_db_pop_recorder_locked(mgr, recorder_id, NULL, NULL);
        const bool none_active =
            (mgr->active_recorder_count == 0u && mgr->overflow_recorder_count == 0u);
        gm_db_ring_on_abort_locked(&mgr->res_ring, none_active, gm_db_min_pin_locked(mgr, false));
        gm_db_ring_on_abort_locked(&mgr->smp_ring, none_active, gm_db_min_pin_locked(mgr, true));
    }
    gm_mutex_unlock(&mgr->mu);
}

bool gm_db_end_frame(gm_desc_buf_mgr_t *mgr, uint64_t submit_serial) {
    if (!mgr) return false;
    gm_mutex_lock(&mgr->mu);
    if (mgr->mode != GM_DB_MODE_DESCRIPTOR_BUFFER) {
        gm_mutex_unlock(&mgr->mu);
        return true;
    }
    (void)gm_db_ring_push_mark_locked(&mgr->res_ring, submit_serial, false, 0ull);
    (void)gm_db_ring_push_mark_locked(&mgr->smp_ring, submit_serial, false, 0ull);
    gm_mutex_unlock(&mgr->mu);
    return true;
}

void gm_db_reclaim(gm_desc_buf_mgr_t *mgr, uint64_t completed_serial) {
    if (!mgr) return;
    gm_mutex_lock(&mgr->mu);
    if (mgr->mode == GM_DB_MODE_DESCRIPTOR_BUFFER) {
        gm_db_ring_reclaim_locked(&mgr->res_ring, completed_serial, gm_db_min_pin_locked(mgr, false));
        gm_db_ring_reclaim_locked(&mgr->smp_ring, completed_serial, gm_db_min_pin_locked(mgr, true));
    }
    gm_mutex_unlock(&mgr->mu);
}

bool gm_db_write_buffer_desc(gm_desc_buf_mgr_t *mgr,
                             const gm_db_slice_t *slice,
                             VkDeviceSize binding_offset,
                             VkDescriptorType type,
                             VkDeviceAddress buf_va,
                             VkDeviceSize range,
                             VkFormat texel_format) {
    if (!mgr || !slice || !slice->cpu_ptr || !slice->allows_resources) return false;
    if (mgr->mode != GM_DB_MODE_DESCRIPTOR_BUFFER || !mgr->vkd || !mgr->vkd->vk.get_descriptor)
        return false;

    const size_t dsz = gm_db_descriptor_size(mgr, type);
    if (dsz == 0u || binding_offset > slice->size || (VkDeviceSize)dsz > slice->size - binding_offset)
        return false;

    VkDescriptorAddressInfoEXT addr = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT,
        .pNext = NULL,
        .address = buf_va,
        .range = range,
        .format = texel_format,
    };
    VkDescriptorGetInfoEXT info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
        .pNext = NULL,
        .type = type,
    };

    switch (type) {
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        info.data.pUniformBuffer = &addr;
        break;
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        info.data.pStorageBuffer = &addr;
        break;
    case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        info.data.pUniformTexelBuffer = &addr;
        break;
    case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
        info.data.pStorageTexelBuffer = &addr;
        break;
    case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR:
        info.data.accelerationStructure = buf_va;
        break;
    default:
        return false;
    }

    mgr->vkd->vk.get_descriptor(mgr->vkd->dev, &info, dsz, slice->cpu_ptr + binding_offset);
    gm_mutex_lock(&mgr->mu);
    if (slice->is_sampler) mgr->smp_ring.bytes_written += dsz;
    else mgr->res_ring.bytes_written += dsz;
    gm_mutex_unlock(&mgr->mu);
    return true;
}

bool gm_db_write_image_desc(gm_desc_buf_mgr_t *mgr,
                            const gm_db_slice_t *slice,
                            VkDeviceSize binding_offset,
                            VkDescriptorType type,
                            VkImageView view,
                            VkImageLayout layout,
                            VkSampler sampler) {
    if (!mgr || !slice || !slice->cpu_ptr || !slice->allows_resources) return false;
    if (type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && !slice->is_sampler) return false;
    if (mgr->mode != GM_DB_MODE_DESCRIPTOR_BUFFER || !mgr->vkd || !mgr->vkd->vk.get_descriptor)
        return false;

    const size_t dsz = gm_db_descriptor_size(mgr, type);
    if (dsz == 0u || binding_offset > slice->size || (VkDeviceSize)dsz > slice->size - binding_offset)
        return false;

    VkDescriptorImageInfo img = {
        .sampler = sampler,
        .imageView = view,
        .imageLayout = layout,
    };
    VkDescriptorGetInfoEXT info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
        .pNext = NULL,
        .type = type,
    };

    switch (type) {
    case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        info.data.pSampledImage = &img;
        break;
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        info.data.pStorageImage = &img;
        break;
    case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
        info.data.pCombinedImageSampler = &img;
        break;
    case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
        info.data.pInputAttachmentImage = &img;
        break;
    default:
        return false;
    }

    mgr->vkd->vk.get_descriptor(mgr->vkd->dev, &info, dsz, slice->cpu_ptr + binding_offset);
    gm_mutex_lock(&mgr->mu);
    if (slice->is_sampler) mgr->smp_ring.bytes_written += dsz;
    else mgr->res_ring.bytes_written += dsz;
    gm_mutex_unlock(&mgr->mu);
    return true;
}

bool gm_db_write_sampler_desc(gm_desc_buf_mgr_t *mgr,
                              const gm_db_slice_t *slice,
                              VkDeviceSize binding_offset,
                              VkSampler sampler) {
    if (!mgr || !slice || !slice->cpu_ptr || !slice->is_sampler) return false;
    if (mgr->mode != GM_DB_MODE_DESCRIPTOR_BUFFER || !mgr->vkd || !mgr->vkd->vk.get_descriptor)
        return false;

    const size_t dsz = gm_db_descriptor_size(mgr, VK_DESCRIPTOR_TYPE_SAMPLER);
    if (dsz == 0u || binding_offset > slice->size || (VkDeviceSize)dsz > slice->size - binding_offset)
        return false;

    VkDescriptorGetInfoEXT info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
        .pNext = NULL,
        .type = VK_DESCRIPTOR_TYPE_SAMPLER,
        .data.pSampler = &sampler,
    };

    mgr->vkd->vk.get_descriptor(mgr->vkd->dev, &info, dsz, slice->cpu_ptr + binding_offset);
    gm_mutex_lock(&mgr->mu);
    mgr->smp_ring.bytes_written += dsz;
    gm_mutex_unlock(&mgr->mu);
    return true;
}

bool gm_db_cmd_bind_rings(gm_desc_buf_mgr_t *mgr, VkCommandBuffer cmd) {
    if (!mgr || cmd == VK_NULL_HANDLE || mgr->mode != GM_DB_MODE_DESCRIPTOR_BUFFER)
        return false;
    if (!mgr->vkd || !mgr->vkd->vk.cmd_bind_descriptor_buffers)
        return false;

    const VkDescriptorBufferBindingInfoEXT bindings[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT,
            .pNext = NULL,
            .address = mgr->res_ring.gpu_va,
            .usage = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT,
        },
        {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT,
            .pNext = NULL,
            .address = mgr->smp_ring.gpu_va,
            .usage = VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT |
                     (mgr->smp_ring_allows_resources
                          ? VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT
                          : 0u),
        },
    };
    mgr->vkd->vk.cmd_bind_descriptor_buffers(cmd, 2u, bindings);
    gm_mutex_lock(&mgr->mu);
    mgr->bind_ring_calls++;
    gm_mutex_unlock(&mgr->mu);
    return true;
}

bool gm_db_cmd_set_offsets(gm_desc_buf_mgr_t *mgr,
                           VkCommandBuffer cmd,
                           VkPipelineBindPoint bind_point,
                           VkPipelineLayout layout,
                           uint32_t first_set,
                           uint32_t set_count,
                           const uint32_t *buf_indices,
                           const VkDeviceSize *offsets) {
    if (!mgr || cmd == VK_NULL_HANDLE || set_count == 0u || !buf_indices || !offsets)
        return false;
    if (mgr->mode != GM_DB_MODE_DESCRIPTOR_BUFFER ||
        !mgr->vkd || !mgr->vkd->vk.cmd_set_descriptor_buffer_offsets) {
        return false;
    }

    for (uint32_t i = 0u; i < set_count; ++i) {
        if (buf_indices[i] > 1u) return false;
        const gm_db_ring_t *r = (buf_indices[i] == 0u) ? &mgr->res_ring : &mgr->smp_ring;
        if (offsets[i] >= r->capacity || (offsets[i] % r->offset_alignment) != 0u)
            return false;
    }

    mgr->vkd->vk.cmd_set_descriptor_buffer_offsets(cmd, bind_point, layout,
                                                   first_set, set_count,
                                                   buf_indices, offsets);
    gm_mutex_lock(&mgr->mu);
    mgr->set_offset_calls++;
    gm_mutex_unlock(&mgr->mu);
    return true;
}

gm_db_mode_t gm_db_get_mode(gm_desc_buf_mgr_t *mgr) {
    if (!mgr) return GM_DB_MODE_LEGACY_FALLBACK;
    gm_mutex_lock(&mgr->mu);
    gm_db_mode_t m = mgr->mode;
    gm_mutex_unlock(&mgr->mu);
    return m;
}

gm_db_mode_t gm_db_select_draw_path(gm_desc_buf_mgr_t *mgr, bool slice_ok) {
    if (!mgr) return GM_DB_MODE_LEGACY_FALLBACK;
    gm_mutex_lock(&mgr->mu);
    gm_db_mode_t chosen = (mgr->mode == GM_DB_MODE_DESCRIPTOR_BUFFER && slice_ok)
                              ? GM_DB_MODE_DESCRIPTOR_BUFFER
                              : GM_DB_MODE_LEGACY_FALLBACK;
    if (chosen == GM_DB_MODE_DESCRIPTOR_BUFFER) {
        mgr->desc_buf_draws++;
    } else {
        mgr->legacy_fallback_draws++;
    }
    gm_mutex_unlock(&mgr->mu);
    return chosen;
}
