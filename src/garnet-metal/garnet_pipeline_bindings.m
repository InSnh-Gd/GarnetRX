/*
 * garnet_pipeline_bindings.m - Production ObjC ABI shell over core/gm_binding_encode
 * and core/gm_pipeline_core.
 * Manages real dummy buffer/texture/sampler/texel-view resources (matching native
 * garnet_arguments.m contracts), Set-0 push/bound descriptor set layouts & pipeline
 * layouts (with constexpr samplers), full Set-0 descriptor binding for all Vulkan
 * descriptor types (with non-push allocated fallback), combined VS+FS push-constant
 * + ArgumentTable spill packing, and the 7-binding ABI v4 Set-1 bindless heap.
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_pipelines_internal.h"
#include "garnet_rt_internal.h"
#include <string.h>
#ifdef __APPLE__
#import <os/log.h>
#endif

static RDNA4Buffer       *g_dummyBuf = nil;
static RDNA4Buffer       *g_privateArenaBuf = nil;
static RDNA4Texture      *g_dummyTexR = nil;
static RDNA4Texture      *g_dummyTexW = nil;
static RDNA4SamplerState *g_dummySmpState = nil;
static VkBufferView       g_dummyTexelViews[3] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
static VkDescriptorSetLayout g_bindlessLayout = VK_NULL_HANDLE;
static VkDescriptorSet       g_bindlessSet = VK_NULL_HANDLE;
static _Atomic uintptr_t     g_bindlessSetFast = 0u;
static rdna4x_v4_heap_caps_t g_bindlessCaps;
static gm_bindless_heap_t    g_levelRunHeap;
static RDNA4Buffer          *g_storageFormats;
static VkSampler             g_fallbackSampler = VK_NULL_HANDLE;
static VkImage               g_fallbackImg = VK_NULL_HANDLE;
static VkDeviceMemory        g_fallbackImgMem = VK_NULL_HANDLE;
static VkImageView           g_fallbackImgView = VK_NULL_HANDLE;
static BOOL                  g_fallbackImgTransitioned = NO;
static BOOL                  g_fallbackImgTransitioning = NO;
static BOOL                  g_fallbackCleanupRegistered = NO;
static BOOL                  g_levelRunReady = NO;
static pthread_mutex_t       g_bindMu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t        g_bindCond = PTHREAD_COND_INITIALIZER;

static void gm_bindless_fallback_cleanup_atexit(void) {
    if (!RDNA4R.ok || RDNA4R.dev == VK_NULL_HANDLE) return;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    pthread_mutex_lock(&g_bindMu);
    if (g_fallbackImgView != VK_NULL_HANDLE && vk->destroy_image_view) {
        vk->destroy_image_view(RDNA4R.dev, g_fallbackImgView, NULL);
        g_fallbackImgView = VK_NULL_HANDLE;
    }
    if (g_fallbackImg != VK_NULL_HANDLE && vk->destroy_image) {
        vk->destroy_image(RDNA4R.dev, g_fallbackImg, NULL);
        g_fallbackImg = VK_NULL_HANDLE;
    }
    if (g_fallbackImgMem != VK_NULL_HANDLE && vk->free_memory) {
        vk->free_memory(RDNA4R.dev, g_fallbackImgMem, NULL);
        g_fallbackImgMem = VK_NULL_HANDLE;
    }
    if (g_fallbackSampler != VK_NULL_HANDLE && vk->destroy_sampler) {
        vk->destroy_sampler(RDNA4R.dev, g_fallbackSampler, NULL);
        g_fallbackSampler = VK_NULL_HANDLE;
    }
    g_fallbackImgTransitioned = NO;
    g_fallbackImgTransitioning = NO;
    pthread_mutex_unlock(&g_bindMu);
}

static void gm_bindless_poll_azero_cb(void *ctx) {
    (void)ctx;
    rdna4_mem_zero_poll();
}

static bool gm_bindless_wait_serial_cb(void *ctx, uint64_t serial, uint64_t timeout_ns) {
    (void)ctx;
    return rdna4_fence_wait_serial(serial, timeout_ns) ? true : false;
}

GARNET_INTERNAL uint32_t rdna4_v4_bindless_alloc_slot(gm_bindless_heap_t *heap, const char *kind) {
    if (!heap) return 0u;
    uint32_t slot = gm_bindless_heap_alloc_with_retry(
        heap,
        &RDNA4P.core.submitted_serial,
        &RDNA4P.core.completed_serial,
        gm_bindless_poll_azero_cb,
        gm_bindless_wait_serial_cb,
        NULL,
        UINT64_C(2000000000));
    if (slot == 0u) {
        RDNA4LOG_WARN("rdna4_v4_bindless_alloc_slot(%s) exhausted: cap=%u nret=%zu sub=%llu comp=%llu",
                      kind ? kind : "unknown",
                      heap->alloc.limit,
                      heap->nretired,
                      (unsigned long long)atomic_load_explicit(&RDNA4P.core.submitted_serial, memory_order_relaxed),
                      (unsigned long long)atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_relaxed));
    }
    return slot;
}

/* Holder class for per-stage ABI v4 binding plans; pipeline layouts remain owned by the PSO. */
@implementation RDNA4ResourceBindings
@end

GARNET_INTERNAL RDNA4Buffer *rdna4_dummy_buffer(id dev) {
    pthread_mutex_lock(&g_bindMu);
    if (!g_dummyBuf && dev) {
        g_dummyBuf = [[RDNA4Buffer alloc] initWithDevice:dev length:4096
                                                 options:MTLResourceStorageModeShared
                                                   bytes:NULL noCopy:NO readOnly:NO heap:nil];
        if (g_dummyBuf && g_dummyBuf->_ptr) memset(g_dummyBuf->_ptr, 0, 4096);
    }
    RDNA4Buffer *r = g_dummyBuf;
    pthread_mutex_unlock(&g_bindMu);
    return r;
}

static GM_OBJC_EXT_RETAINED uint64_t gm_v4_private_arena_addr(RDNA4CommandBuffer *cb, id dev, uint32_t slotBytes) {
    if (!dev || slotBytes == 0u) return 0ull;
    uint64_t wantBytes = 0ull;
    if (!rdna4x_v4_private_arena_bytes(slotBytes, 16384ull, &wantBytes) || wantBytes == 0ull)
        return 0ull;
    if (wantBytes > (16ull << 20)) wantBytes = (16ull << 20);
    if (wantBytes < 65536ull) wantBytes = 65536ull;
    if (cb) {
        if (!cb->_privateArenaBuf || cb->_privateArenaBuf->_len < (NSUInteger)wantBytes) {
            if (cb->_privateArenaBuf) [cb rdna4Retain:cb->_privateArenaBuf];
            RDNA4Buffer *nb = [[RDNA4Buffer alloc] initWithDevice:dev length:(NSUInteger)wantBytes
                                                          options:MTLResourceStorageModePrivate
                                                            bytes:NULL noCopy:NO readOnly:NO heap:nil];
            if (nb) cb->_privateArenaBuf = nb;
        }
        return cb->_privateArenaBuf ? [cb->_privateArenaBuf rdna4InternalGpuAddress] : 0ull;
    }
    pthread_mutex_lock(&g_bindMu);
    if (!g_privateArenaBuf || g_privateArenaBuf->_len < (NSUInteger)wantBytes) {
        g_privateArenaBuf = [[RDNA4Buffer alloc] initWithDevice:dev length:(NSUInteger)wantBytes
                                                        options:MTLResourceStorageModePrivate
                                                          bytes:NULL noCopy:NO readOnly:NO heap:nil];
    }
    uint64_t addr = g_privateArenaBuf ? [g_privateArenaBuf rdna4InternalGpuAddress] : 0ull;
    pthread_mutex_unlock(&g_bindMu);
    return addr;
}

static void gm_clear_dummy_texture(RDNA4Texture *tex, BOOL writable) {
    if (!tex || tex->_img == VK_NULL_HANDLE || !RDNA4R.ok) return;
    RDNA4Buffer *zb = rdna4_dummy_buffer(tex->_dev);
    VkBuffer zbuf = zb ? [zb vkBuffer] : VK_NULL_HANDLE;
    (void)rdna4_oneshot(NULL, ^(VkCommandBuffer cmd) {
        VkImageLayout clrLay = rdna4_use_layout(tex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        rdna4_tex_to(cmd, tex, clrLay);
        if (zbuf != VK_NULL_HANDLE && RDNA4R.coreDev.vk.cmd_copy_buffer_to_image) {
            VkBufferImageCopy bic = {
                .bufferOffset = 0u,
                .imageSubresource = {
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .mipLevel = 0u, .baseArrayLayer = 0u, .layerCount = 1u,
                },
                .imageExtent = { 1u, 1u, 1u },
            };
            RDNA4R.coreDev.vk.cmd_copy_buffer_to_image(cmd, zbuf, tex->_img, clrLay, 1u, &bic);
        }
        rdna4_tex_mark_written(tex);
        VkImageLayout endLay = writable
            ? VK_IMAGE_LAYOUT_GENERAL
            : rdna4_use_layout(tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        rdna4_tex_to(cmd, tex, endLay);
    }, NULL);
}

GARNET_INTERNAL RDNA4Texture *rdna4_dummy_texture_read(id dev) {
    RDNA4Texture *fresh = nil;
    pthread_mutex_lock(&g_bindMu);
    if (!g_dummyTexR && dev) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                     width:1 height:1 mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead;
        d.storageMode = MTLStorageModePrivate;
        g_dummyTexR = [[RDNA4Texture alloc] initWithDevice:dev descriptor:d heap:nil error:NULL];
        fresh = g_dummyTexR;
    }
    RDNA4Texture *r = g_dummyTexR;
    pthread_mutex_unlock(&g_bindMu);
    if (fresh) gm_clear_dummy_texture(fresh, NO);
    return r;
}

GARNET_INTERNAL RDNA4Texture *rdna4_dummy_texture(id dev) {
    return rdna4_dummy_texture_read(dev);
}

GARNET_INTERNAL RDNA4Texture *rdna4_dummy_texture_write(id dev) {
    RDNA4Texture *fresh = nil;
    pthread_mutex_lock(&g_bindMu);
    if (!g_dummyTexW && dev) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                     width:1 height:1 mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        d.storageMode = MTLStorageModePrivate;
        g_dummyTexW = [[RDNA4Texture alloc] initWithDevice:dev descriptor:d heap:nil error:NULL];
        fresh = g_dummyTexW;
    }
    RDNA4Texture *r = g_dummyTexW;
    pthread_mutex_unlock(&g_bindMu);
    if (fresh) gm_clear_dummy_texture(fresh, YES);
    return r;
}

GARNET_INTERNAL RDNA4Texture *rdna4_dummy_null_texture(id dev, uint32_t shape) {
    (void)shape;
    return rdna4_dummy_texture_read(dev);
}

GARNET_INTERNAL RDNA4Texture *rdna4_dummy_null_image(id dev, const rdna4ns_shape *shape) {
    if (shape && shape->access == RDNA4NS_ACCESS_STORAGE) {
        return rdna4_dummy_texture_write(dev);
    }
    return rdna4_dummy_texture_read(dev);
}

GARNET_INTERNAL VkBufferView rdna4_dummy_null_texel(id dev, const rdna4ns_shape *shape, const char **whyOut) {
    if (whyOut) *whyOut = NULL;
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_buffer_view) {
        if (whyOut) *whyOut = "Vulkan device unavailable for dummy texel view";
        return VK_NULL_HANDLE;
    }
    uint32_t comp = (shape && shape->component <= 2u) ? shape->component : 0u;
    RDNA4Buffer *buf = rdna4_dummy_buffer(dev);
    if (!buf || [buf vkBuffer] == VK_NULL_HANDLE) {
        if (whyOut) *whyOut = "dummy buffer allocation failed";
        return VK_NULL_HANDLE;
    }
    pthread_mutex_lock(&g_bindMu);
    if (g_dummyTexelViews[comp] == VK_NULL_HANDLE) {
        static const VkFormat kFmts[3] = {
            VK_FORMAT_R32G32B32A32_SFLOAT,
            VK_FORMAT_R32G32B32A32_UINT,
            VK_FORMAT_R32G32B32A32_SINT,
        };
        VkBufferViewCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO,
            .buffer = [buf vkBuffer],
            .format = kFmts[comp],
            .offset = 0u,
            .range = 64u,
        };
        if (RDNA4R.coreDev.vk.create_buffer_view(RDNA4R.dev, &ci, NULL, &g_dummyTexelViews[comp]) != VK_SUCCESS) {
            g_dummyTexelViews[comp] = VK_NULL_HANDLE;
            if (whyOut) *whyOut = "vkCreateBufferView failed for dummy texel view";
        }
    }
    VkBufferView bv = g_dummyTexelViews[comp];
    pthread_mutex_unlock(&g_bindMu);
    return bv;
}

GARNET_INTERNAL RDNA4SamplerState *rdna4_dummy_sampler(id dev) {
    pthread_mutex_lock(&g_bindMu);
    if (!g_dummySmpState && dev) {
        MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
        g_dummySmpState = [[RDNA4SamplerState alloc] initWithDevice:dev descriptor:d];
    }
    RDNA4SamplerState *s = g_dummySmpState;
    pthread_mutex_unlock(&g_bindMu);
    return s;
}

static void gm_bindless_diag_log(const char *kind, VkResult vr,
                                 const rdna4x_v4_heap_caps_t *caps,
                                 uint64_t hostVisVram, BOOL isWs) {
#ifdef __APPLE__
    static _Atomic int g_bindlessLogged = 0;
    if (atomic_exchange_explicit(&g_bindlessLogged, 1, memory_order_acq_rel) != 0) return;
    static os_log_t s_log = NULL;
    static dispatch_once_t s_once;
    dispatch_once(&s_once, ^{ s_log = os_log_create("org.garnet.metal", "bindless"); });
    os_log_error(s_log,
                 "bindless %s vk=%d sampled=%u storage=%u samplers=%u hostVisMiB=%llu isWs=%d",
                 kind ? kind : "err", (int)vr,
                 caps ? caps->sampled_images : 0u,
                 caps ? caps->storage_images : 0u,
                 caps ? caps->samplers_per_array : 0u,
                 (unsigned long long)(hostVisVram >> 20), isWs ? 1 : 0);
#else
    (void)kind; (void)vr; (void)caps; (void)hostVisVram; (void)isWs;
#endif
}

static void gm_ensure_bindless_locked(VkImage *outTransitionImg) {
    if (outTransitionImg) *outTransitionImg = VK_NULL_HANDLE;
    if (g_bindlessLayout != VK_NULL_HANDLE || !RDNA4R.ok) return;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->create_descriptor_set_layout || !vk->create_descriptor_pool || !vk->allocate_descriptor_sets)
        return;

    const VkPhysicalDeviceVulkan12Properties *dl = &RDNA4R.descriptorLimits;
    uint32_t maxSampled = dl->maxDescriptorSetUpdateAfterBindSampledImages ?: 4096u;
    uint32_t maxStorage = dl->maxDescriptorSetUpdateAfterBindStorageImages ?: 4096u;
    uint32_t maxSamps   = dl->maxDescriptorSetUpdateAfterBindSamplers      ?: 3072u;
    uint32_t maxUTexel  = dl->maxDescriptorSetUpdateAfterBindSampledImages ?: 4096u;
    uint32_t maxSTexel  = dl->maxDescriptorSetUpdateAfterBindStorageImages ?: 4096u;
    const uint64_t hostVisVram = gm_vk_host_visible_vram_bytes(&RDNA4R.coreDev);
    const BOOL isWs = rdna4_is_ws();
    rdna4x_v4_heap_caps_t caps = rdna4x_v4_clamp_heap_caps(
        maxSampled, maxStorage, maxSamps, maxUTexel, maxSTexel);
    caps = rdna4x_v4_scale_heap_caps_for_budget(caps, hostVisVram, isWs ? 1 : 0);

    _Static_assert(GM_A8_FORMAT_BINDING == RDNA4X_V4_HEAP_BINDING_COUNT, "private binding overlaps translator heap");
    const uint32_t count = RDNA4X_V4_HEAP_BINDING_COUNT + 1;

    RDNA4Buffer *formats = nil;
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    BOOL downgraded = NO;
    VkResult lastVr = VK_SUCCESS;

    for (;;) {
        VkDescriptorSetLayoutBinding bindings[RDNA4X_V4_HEAP_BINDING_COUNT + 1];
        VkDescriptorBindingFlags bflags[RDNA4X_V4_HEAP_BINDING_COUNT + 1] = {0};
        rdna4x_v4_heap_layout_bindings(&caps, bindings, bflags);
        bindings[GM_A8_FORMAT_BINDING] = (VkDescriptorSetLayoutBinding){
            .binding = GM_A8_FORMAT_BINDING, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_ALL,
        };
        VkDescriptorSetLayoutBindingFlagsCreateInfo bfci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
            .bindingCount = count,
            .pBindingFlags = bflags,
        };
        VkDescriptorSetLayoutCreateInfo dci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .pNext = &bfci,
            .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
            .bindingCount = count,
            .pBindings = bindings,
        };
        formats = [[RDNA4Buffer alloc] initWithDevice:nil length:caps.storage_images * sizeof(uint32_t)
            options:MTLResourceStorageModeShared error:NULL];
        if (!formats || !formats->_ptr) {
            lastVr = VK_ERROR_OUT_OF_HOST_MEMORY;
            formats = nil;
            break;
        }
        rdna4_buf_reg_remove(formats);
        lastVr = vk->create_descriptor_set_layout(RDNA4R.dev, &dci, NULL, &layout);
        if (lastVr != VK_SUCCESS) {
            layout = VK_NULL_HANDLE;
            formats = nil;
            break;
        }

        VkDescriptorPoolSize ps[RDNA4X_V4_HEAP_BINDING_COUNT + 1];
        for (uint32_t i = 0u; i < count; ++i) {
            ps[i] = (VkDescriptorPoolSize){
                .type = bindings[i].descriptorType,
                .descriptorCount = bindings[i].descriptorCount,
            };
        }
        VkDescriptorPoolCreateInfo pci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
            .maxSets = 1u,
            .poolSizeCount = count,
            .pPoolSizes = ps,
        };
        lastVr = vk->create_descriptor_pool(RDNA4R.dev, &pci, NULL, &pool);
        if (lastVr != VK_SUCCESS) {
            vk->destroy_descriptor_set_layout(RDNA4R.dev, layout, NULL);
            layout = VK_NULL_HANDLE;
            pool = VK_NULL_HANDLE;
            formats = nil;
            rdna4x_v4_heap_caps_t smaller;
            if (lastVr == VK_ERROR_OUT_OF_DEVICE_MEMORY && rdna4x_v4_halve_heap_caps(caps, &smaller)) {
                caps = smaller;
                downgraded = YES;
                continue;
            }
            break;
        }

        VkDescriptorSetAllocateInfo ai = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = pool,
            .descriptorSetCount = 1u,
            .pSetLayouts = &layout,
        };
        lastVr = vk->allocate_descriptor_sets(RDNA4R.dev, &ai, &set);
        if (lastVr != VK_SUCCESS) {
            vk->destroy_descriptor_pool(RDNA4R.dev, pool, NULL);
            vk->destroy_descriptor_set_layout(RDNA4R.dev, layout, NULL);
            layout = VK_NULL_HANDLE;
            pool = VK_NULL_HANDLE;
            set = VK_NULL_HANDLE;
            formats = nil;
            rdna4x_v4_heap_caps_t smaller;
            if (lastVr == VK_ERROR_OUT_OF_DEVICE_MEMORY && rdna4x_v4_halve_heap_caps(caps, &smaller)) {
                caps = smaller;
                downgraded = YES;
                continue;
            }
            break;
        }
        break;
    }

    if (layout == VK_NULL_HANDLE || set == VK_NULL_HANDLE || !formats) {
        gm_bindless_diag_log("alloc-failed", lastVr, &caps, hostVisVram, isWs);
        return;
    }
    g_bindlessCaps = caps;
    if (downgraded) {
        gm_bindless_heap_clamp_cap(&RDNA4R.bindlessHeap, g_bindlessCaps.tex_slots);
        gm_bindless_heap_clamp_cap(&RDNA4R.samplerBindlessHeap, g_bindlessCaps.samplers_per_array);
        gm_bindless_diag_log("oom-downgraded", VK_SUCCESS, &g_bindlessCaps, hostVisVram, isWs);
    }
    g_storageFormats = formats;
    g_bindlessLayout = layout;
    g_bindlessSet = set;
    VkDescriptorBufferInfo info = {g_storageFormats->_buf, g_storageFormats->_vkoff, g_storageFormats->_len};
    VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_bindlessSet,
        .dstBinding = GM_A8_FORMAT_BINDING, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1, .pBufferInfo = &info};
    vk->update_descriptor_sets(RDNA4R.dev, 1, &write, 0, NULL);
    /* Populate Set-1 slot 0 with a valid CLAMP_TO_EDGE/NEAREST/normalized sampler so any
     * fallback to slot 0 never reads an uninitialized all-zero REPEAT sampler descriptor. */
    if (g_bindlessCaps.samplers_per_array > 0u && vk->create_sampler) {
        if (g_fallbackSampler == VK_NULL_HANDLE) {
            VkSamplerCreateInfo fbSci = gm_sampler_fallback_ci();
            (void)vk->create_sampler(RDNA4R.dev, &fbSci, NULL, &g_fallbackSampler);
        }
        if (g_fallbackSampler != VK_NULL_HANDLE) {
            VkDescriptorImageInfo fbInfo = { .sampler = g_fallbackSampler };
            const uint32_t fbBnds[3] = {
                RDNA4X_V4_HEAP_BINDING_SAMPLERS_PLAIN,
                RDNA4X_V4_HEAP_BINDING_SAMPLERS_COMPARE,
                RDNA4X_V4_HEAP_BINDING_SAMPLERS_INTEGER,
            };
            VkWriteDescriptorSet fbWrites[3];
            for (uint32_t i = 0u; i < 3u; ++i) {
                fbWrites[i] = (VkWriteDescriptorSet){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = g_bindlessSet,
                    .dstBinding = fbBnds[i],
                    .dstArrayElement = 0u,
                    .descriptorCount = 1u,
                    .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
                    .pImageInfo = &fbInfo,
                };
            }
            vk->update_descriptor_sets(RDNA4R.dev, 3u, fbWrites, 0u, NULL);
        }
    }
    /* Populate Set-1 SAMPLED_IMAGES[0] with a valid 1x1 transparent-black image so any fallback
     * or unbound sampled/fetched-color read at slot 0 never touches an uninitialized descriptor. */
    if (g_bindlessCaps.sampled_images > 0u && vk->create_image && vk->get_image_memory_requirements &&
        vk->allocate_memory && vk->bind_image_memory && vk->create_image_view) {
        if (g_fallbackImgView == VK_NULL_HANDLE) {
            VkImageCreateInfo ici = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                .imageType = VK_IMAGE_TYPE_2D,
                .format = VK_FORMAT_R8G8B8A8_UNORM,
                .extent = { 1u, 1u, 1u },
                .mipLevels = 1u,
                .arrayLayers = 1u,
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .tiling = VK_IMAGE_TILING_LINEAR,
                .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                .initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
            };
            VkImage img = VK_NULL_HANDLE;
            VkDeviceMemory mem = VK_NULL_HANDLE;
            VkImageView view = VK_NULL_HANDLE;
            if (vk->create_image(RDNA4R.dev, &ici, NULL, &img) == VK_SUCCESS && img != VK_NULL_HANDLE) {
                VkMemoryRequirements mr;
                memset(&mr, 0, sizeof(mr));
                vk->get_image_memory_requirements(RDNA4R.dev, img, &mr);
                int mt = gm_vk_find_mem_type(&RDNA4R.mp, mr.memoryTypeBits,
                                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0u, 0u);
                if (mt >= 0 && mr.size > 0u) {
                    VkMemoryAllocateInfo mai = {
                        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                        .allocationSize = mr.size,
                        .memoryTypeIndex = (uint32_t)mt,
                    };
                    if (vk->allocate_memory(RDNA4R.dev, &mai, NULL, &mem) == VK_SUCCESS && mem != VK_NULL_HANDLE) {
                        if (vk->map_memory && vk->unmap_memory) {
                            void *p = NULL;
                            if (vk->map_memory(RDNA4R.dev, mem, 0u, mr.size, 0u, &p) == VK_SUCCESS && p) {
                                memset(p, 0, (size_t)mr.size);
                                vk->unmap_memory(RDNA4R.dev, mem);
                            }
                        }
                        if (vk->bind_image_memory(RDNA4R.dev, img, mem, 0u) == VK_SUCCESS) {
                            VkImageViewCreateInfo vci = {
                                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                .image = img,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                .format = VK_FORMAT_R8G8B8A8_UNORM,
                                .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u },
                            };
                            if (vk->create_image_view(RDNA4R.dev, &vci, NULL, &view) == VK_SUCCESS &&
                                view != VK_NULL_HANDLE) {
                                g_fallbackImg = img;
                                g_fallbackImgMem = mem;
                                g_fallbackImgView = view;
                            }
                        }
                    }
                }
                if (g_fallbackImgView == VK_NULL_HANDLE) {
                    if (view != VK_NULL_HANDLE && vk->destroy_image_view) vk->destroy_image_view(RDNA4R.dev, view, NULL);
                    if (img != VK_NULL_HANDLE && vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
                    if (mem != VK_NULL_HANDLE && vk->free_memory) vk->free_memory(RDNA4R.dev, mem, NULL);
                }
            }
        }
        if (g_fallbackImgView != VK_NULL_HANDLE && !g_fallbackImgTransitioned) {
            if (outTransitionImg) *outTransitionImg = g_fallbackImg;
        }
    }
    if (!g_fallbackCleanupRegistered &&
        (g_fallbackSampler != VK_NULL_HANDLE || g_fallbackImgView != VK_NULL_HANDLE)) {
        g_fallbackCleanupRegistered = YES;
        atexit(gm_bindless_fallback_cleanup_atexit);
    }
    if (!g_levelRunReady && g_bindlessCaps.level_run_count > 0u) {
        if (gm_bindless_heap_init(&g_levelRunHeap, g_bindlessCaps.level_run_count + 1u) == 0) {
            gm_bindless_heap_set_encode_gate(&g_levelRunHeap,
                                             &RDNA4P.core.submitted_serial,
                                             &RDNA4P.core.active_encode_cbs,
                                             &RDNA4P.core.abandoned_encode_watermark);
            g_levelRunReady = YES;
        }
    }
    if (!outTransitionImg || *outTransitionImg == VK_NULL_HANDLE) {
        atomic_store_explicit(&g_bindlessSetFast, (uintptr_t)set, memory_order_release);
    }
}

static void gm_transition_fallback_img(VkImage img) {
    if (img == VK_NULL_HANDLE || !RDNA4R.ok) return;
    (void)rdna4_oneshot(NULL, ^(VkCommandBuffer cmd) {
        if (!RDNA4R.coreDev.vk.cmd_pipeline_barrier) return;
        VkImageMemoryBarrier b = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = img,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u },
        };
        RDNA4R.coreDev.vk.cmd_pipeline_barrier(
            cmd, VK_PIPELINE_STAGE_HOST_BIT,
            VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            0u, 0u, NULL, 0u, NULL, 1u, &b);
    }, NULL);
}

static void gm_ensure_bindless_ready(void) {
    if (atomic_load_explicit(&g_bindlessSetFast, memory_order_acquire) != 0u) return;
    VkImage transitionImg = VK_NULL_HANDLE;
    pthread_mutex_lock(&g_bindMu);
    gm_ensure_bindless_locked(&transitionImg);
    while (g_fallbackImgTransitioning) {
        pthread_cond_wait(&g_bindCond, &g_bindMu);
    }
    if (g_bindlessSet != VK_NULL_HANDLE && g_fallbackImgView != VK_NULL_HANDLE &&
        !g_fallbackImgTransitioned) {
        g_fallbackImgTransitioning = YES;
        transitionImg = g_fallbackImg;
    } else {
        transitionImg = VK_NULL_HANDLE;
    }
    pthread_mutex_unlock(&g_bindMu);
    if (transitionImg != VK_NULL_HANDLE) {
        gm_transition_fallback_img(transitionImg);
        pthread_mutex_lock(&g_bindMu);
        if (g_bindlessSet != VK_NULL_HANDLE && g_fallbackImgView != VK_NULL_HANDLE &&
            !g_fallbackImgTransitioned && RDNA4R.coreDev.vk.update_descriptor_sets) {
            VkDescriptorImageInfo fbImgInfo = {
                .imageView = g_fallbackImgView,
                .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            };
            VkWriteDescriptorSet fbImgWrite = {
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = g_bindlessSet,
                .dstBinding = RDNA4X_V4_HEAP_BINDING_SAMPLED_IMAGES,
                .dstArrayElement = 0u,
                .descriptorCount = 1u,
                .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                .pImageInfo = &fbImgInfo,
            };
            RDNA4R.coreDev.vk.update_descriptor_sets(RDNA4R.dev, 1u, &fbImgWrite, 0u, NULL);
            g_fallbackImgTransitioned = YES;
        }
        g_fallbackImgTransitioning = NO;
        if (g_bindlessSet != VK_NULL_HANDLE) {
            atomic_store_explicit(&g_bindlessSetFast, (uintptr_t)g_bindlessSet, memory_order_release);
        }
        pthread_cond_broadcast(&g_bindCond);
        pthread_mutex_unlock(&g_bindMu);
    }
}

GARNET_INTERNAL VkDescriptorSetLayout rdna4_v4_bindless_layout(void) {
    gm_ensure_bindless_ready();
    pthread_mutex_lock(&g_bindMu);
    VkDescriptorSetLayout l = g_bindlessLayout;
    pthread_mutex_unlock(&g_bindMu);
    return l;
}

GARNET_INTERNAL VkDescriptorSet rdna4_v4_bindless_set(void) {
    uintptr_t fast = atomic_load_explicit(&g_bindlessSetFast, memory_order_acquire);
    if (fast) return (VkDescriptorSet)fast;
    gm_ensure_bindless_ready();
    pthread_mutex_lock(&g_bindMu);
    VkDescriptorSet s = g_bindlessSet;
    pthread_mutex_unlock(&g_bindMu);
    return s;
}

GARNET_INTERNAL void rdna4_v4_bindless_write_texture_ex(uint32_t slot, VkImageView sampledView,
                                                        VkImageLayout layout, VkImageView storageView, BOOL alphaInRed) {
    if (!RDNA4R.ok || (sampledView == VK_NULL_HANDLE && storageView == VK_NULL_HANDLE)) return;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->update_descriptor_sets) return;

    gm_ensure_bindless_ready();
    pthread_mutex_lock(&g_bindMu);
    if (g_bindlessSet != VK_NULL_HANDLE) {
        VkDescriptorImageInfo imgSampled = {
            .imageView = sampledView,
            .imageLayout = (layout != VK_IMAGE_LAYOUT_UNDEFINED) ? layout : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        };
        VkDescriptorImageInfo imgStorage = {
            .imageView = storageView,
            .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        };
        VkWriteDescriptorSet writes[2];
        uint32_t nw = 0u;
        if (sampledView != VK_NULL_HANDLE && slot < g_bindlessCaps.sampled_images) {
            writes[nw++] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = g_bindlessSet,
                .dstBinding = RDNA4X_V4_HEAP_BINDING_SAMPLED_IMAGES,
                .dstArrayElement = slot,
                .descriptorCount = 1u,
                .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                .pImageInfo = &imgSampled,
            };
        }
        if (storageView != VK_NULL_HANDLE && slot < g_bindlessCaps.storage_images) {
            ((uint32_t *)g_storageFormats->_ptr)[slot] = alphaInRed;
            writes[nw++] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = g_bindlessSet,
                .dstBinding = RDNA4X_V4_HEAP_BINDING_STORAGE_IMAGES,
                .dstArrayElement = slot,
                .descriptorCount = 1u,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                .pImageInfo = &imgStorage,
            };
        }
        if (nw > 0u) {
            vk->update_descriptor_sets(RDNA4R.dev, nw, writes, 0u, NULL);
        }
    }
    pthread_mutex_unlock(&g_bindMu);
}

GARNET_INTERNAL void rdna4_v4_bindless_write_texture(uint32_t slot, VkImageView view,
                                                     VkImageLayout layout, BOOL hasStorage) {
    rdna4_v4_bindless_write_texture_ex(slot, view, layout, hasStorage ? view : VK_NULL_HANDLE, NO);
}

GARNET_INTERNAL void rdna4_v4_bindless_write_storage_slot(uint32_t slot, VkImageView storageView) {
    rdna4_v4_bindless_write_texture_ex(slot, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL, storageView, NO);
}

GARNET_INTERNAL uint32_t rdna4_v4_bindless_alloc_level_run(const VkImageView *views, uint32_t count, BOOL alphaInRed,
                                                           uint64_t completedSerial, uint32_t *outRunId) {
    if (outRunId) *outRunId = 0u;
    if (!RDNA4R.ok || !views || count == 0u) return 0u;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->update_descriptor_sets) return 0u;
    if (count > RDNA4X_V4_LEVEL_RUN) count = RDNA4X_V4_LEVEL_RUN;

    uint32_t base = 0u;
    gm_ensure_bindless_ready();
    pthread_mutex_lock(&g_bindMu);
    if (g_bindlessSet != VK_NULL_HANDLE && g_levelRunReady) {
        uint32_t runId = gm_bindless_heap_alloc(&g_levelRunHeap, completedSerial);
        if (runId > 0u && runId <= g_bindlessCaps.level_run_count) {
            base = g_bindlessCaps.level_run_base + (runId - 1u) * RDNA4X_V4_LEVEL_RUN;
            VkDescriptorImageInfo infos[RDNA4X_V4_LEVEL_RUN];
            VkWriteDescriptorSet writes[RDNA4X_V4_LEVEL_RUN];
            uint32_t nw = 0u;
            for (uint32_t lv = 0u; lv < count; ++lv) {
                if (views[lv] == VK_NULL_HANDLE || base + lv >= g_bindlessCaps.storage_images) continue;
                ((uint32_t *)g_storageFormats->_ptr)[base + lv] = alphaInRed;
                infos[nw] = (VkDescriptorImageInfo){
                    .imageView = views[lv],
                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                };
                writes[nw] = (VkWriteDescriptorSet){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = g_bindlessSet,
                    .dstBinding = RDNA4X_V4_HEAP_BINDING_STORAGE_IMAGES,
                    .dstArrayElement = base + lv,
                    .descriptorCount = 1u,
                    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                    .pImageInfo = &infos[nw],
                };
                nw++;
            }
            if (nw > 0u) {
                vk->update_descriptor_sets(RDNA4R.dev, nw, writes, 0u, NULL);
            }
            if (outRunId) *outRunId = runId;
        }
    }
    pthread_mutex_unlock(&g_bindMu);
    return base;
}

GARNET_INTERNAL void rdna4_v4_bindless_retire_level_run(uint32_t runId, uint64_t retireSerial) {
    if (!runId || !g_levelRunReady) return;
    gm_bindless_heap_retire(&g_levelRunHeap, runId, retireSerial);
}

GARNET_INTERNAL void rdna4_v4_bindless_write_texel(uint32_t slot, VkBufferView tv, BOOL writable) {
    if (!RDNA4R.ok || tv == VK_NULL_HANDLE) return;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->update_descriptor_sets) return;

    gm_ensure_bindless_ready();
    pthread_mutex_lock(&g_bindMu);
    if (g_bindlessSet != VK_NULL_HANDLE) {
        VkBufferView bvs[2] = { tv, tv };
        VkWriteDescriptorSet writes[2];
        uint32_t nw = 0u;
        if (slot < g_bindlessCaps.uniform_texel_bufs) {
            writes[nw++] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = g_bindlessSet,
                .dstBinding = RDNA4X_V4_HEAP_BINDING_UNIFORM_TEXEL_BUFS,
                .dstArrayElement = slot,
                .descriptorCount = 1u,
                .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,
                .pTexelBufferView = &bvs[0],
            };
        }
        if (writable && slot < g_bindlessCaps.storage_texel_bufs) {
            writes[nw++] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = g_bindlessSet,
                .dstBinding = RDNA4X_V4_HEAP_BINDING_STORAGE_TEXEL_BUFS,
                .dstArrayElement = slot,
                .descriptorCount = 1u,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
                .pTexelBufferView = &bvs[1],
            };
        }
        if (nw > 0u) {
            vk->update_descriptor_sets(RDNA4R.dev, nw, writes, 0u, NULL);
        }
    }
    pthread_mutex_unlock(&g_bindMu);
}

static void gm_bindless_write_sampler_target(uint32_t slot, VkSampler sampler, uint32_t targetBinding) {
    if (!RDNA4R.ok || sampler == VK_NULL_HANDLE) return;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->update_descriptor_sets) return;

    gm_ensure_bindless_ready();
    pthread_mutex_lock(&g_bindMu);
    if (g_bindlessSet != VK_NULL_HANDLE && slot < g_bindlessCaps.samplers_per_array) {
        VkDescriptorImageInfo si = { .sampler = sampler };
        if (targetBinding >= RDNA4X_V4_HEAP_BINDING_SAMPLERS_PLAIN &&
            targetBinding <= RDNA4X_V4_HEAP_BINDING_SAMPLERS_INTEGER) {
            VkWriteDescriptorSet w = {
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = g_bindlessSet,
                .dstBinding = targetBinding,
                .dstArrayElement = slot,
                .descriptorCount = 1u,
                .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
                .pImageInfo = &si,
            };
            vk->update_descriptor_sets(RDNA4R.dev, 1u, &w, 0u, NULL);
        } else {
            VkWriteDescriptorSet writes[3];
            const uint32_t bnds[3] = {
                RDNA4X_V4_HEAP_BINDING_SAMPLERS_PLAIN,
                RDNA4X_V4_HEAP_BINDING_SAMPLERS_COMPARE,
                RDNA4X_V4_HEAP_BINDING_SAMPLERS_INTEGER,
            };
            for (uint32_t i = 0u; i < 3u; ++i) {
                writes[i] = (VkWriteDescriptorSet){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = g_bindlessSet,
                    .dstBinding = bnds[i],
                    .dstArrayElement = slot,
                    .descriptorCount = 1u,
                    .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
                    .pImageInfo = &si,
                };
            }
            vk->update_descriptor_sets(RDNA4R.dev, 3u, writes, 0u, NULL);
        }
    }
    pthread_mutex_unlock(&g_bindMu);
}

GARNET_INTERNAL void rdna4_v4_bindless_write_sampler_triad(uint32_t slot, VkSampler plain,
                                                           VkSampler cmp, VkSampler intSmp) {
    if (!RDNA4R.ok || plain == VK_NULL_HANDLE) return;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->update_descriptor_sets) return;

    gm_ensure_bindless_ready();
    pthread_mutex_lock(&g_bindMu);
    if (g_bindlessSet != VK_NULL_HANDLE && slot < g_bindlessCaps.samplers_per_array) {
        VkDescriptorImageInfo si[3] = {
            { .sampler = plain },
            { .sampler = (cmp != VK_NULL_HANDLE) ? cmp : plain },
            { .sampler = (intSmp != VK_NULL_HANDLE) ? intSmp : plain },
        };
        const uint32_t bnds[3] = {
            RDNA4X_V4_HEAP_BINDING_SAMPLERS_PLAIN,
            RDNA4X_V4_HEAP_BINDING_SAMPLERS_COMPARE,
            RDNA4X_V4_HEAP_BINDING_SAMPLERS_INTEGER,
        };
        VkWriteDescriptorSet writes[3];
        for (uint32_t i = 0u; i < 3u; ++i) {
            writes[i] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = g_bindlessSet,
                .dstBinding = bnds[i],
                .dstArrayElement = slot,
                .descriptorCount = 1u,
                .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
                .pImageInfo = &si[i],
            };
        }
        vk->update_descriptor_sets(RDNA4R.dev, 3u, writes, 0u, NULL);
    }
    pthread_mutex_unlock(&g_bindMu);
}

GARNET_INTERNAL void rdna4_v4_bindless_write_sampler(uint32_t slot, VkSampler sampler) {
    gm_bindless_write_sampler_target(slot, sampler, UINT32_MAX);
}

GARNET_INTERNAL gm_db_set_kind_t gm_v4_plan_desc_buf_kind(const rdna4x_v4_bind_plan_t *plan) {
    if (!RDNA4R.ok || RDNA4R.descBufMgr.mode != GM_DB_MODE_DESCRIPTOR_BUFFER ||
        !plan || plan->nset0 == 0u || plan->nset0 > RDNA4X_V4_MAX_SET0) {
        return GM_DB_SET_NONE;
    }
    uint32_t types[RDNA4X_V4_MAX_SET0];
    for (uint32_t i = 0u; i < plan->nset0; ++i) {
        if (plan->set0[i].count > 1u) return GM_DB_SET_NONE;
        types[i] = plan->set0[i].vk_type;
    }
    return gm_db_classify_set_types(&RDNA4R.descBufMgr, types, plan->nset0,
                                    plan->uses_bindless_heap != 0u);
}

GARNET_INTERNAL BOOL gm_v4_plan_uses_desc_buf(const rdna4x_v4_bind_plan_t *plan) {
    return (gm_v4_plan_desc_buf_kind(plan) != GM_DB_SET_NONE) ? YES : NO;
}

#define GM_DB_LAYOUT_CACHE_SETS 32u
#define GM_DB_LAYOUT_CACHE_WAYS 4u

typedef struct {
    VkDescriptorSetLayout dsl;
    uint64_t              sig;
    uint32_t              nset0;
    VkDeviceSize          setSize;
    VkDeviceSize          bindOff[RDNA4X_V4_MAX_SET0];
} gm_db_layout_cache_entry_t;

static gm_db_layout_cache_entry_t g_dbLayoutCache[GM_DB_LAYOUT_CACHE_SETS][GM_DB_LAYOUT_CACHE_WAYS];
static uint8_t                    g_dbLayoutVictim[GM_DB_LAYOUT_CACHE_SETS];
static VkDescriptorSetLayout     *g_dbDslList = NULL;
static size_t                     g_dbDslCount = 0u;
static size_t                     g_dbDslCap = 0u;
static pthread_mutex_t            g_dbLayoutMu = PTHREAD_MUTEX_INITIALIZER;

static void gm_db_dsl_register(VkDescriptorSetLayout dsl) {
    if (dsl == VK_NULL_HANDLE) return;
    pthread_mutex_lock(&g_dbLayoutMu);
    for (size_t i = 0u; i < g_dbDslCount; ++i) {
        if (g_dbDslList[i] == dsl) {
            pthread_mutex_unlock(&g_dbLayoutMu);
            return;
        }
    }
    if (g_dbDslCount == g_dbDslCap) {
        size_t nextCap = g_dbDslCap ? (g_dbDslCap * 2u) : 64u;
        VkDescriptorSetLayout *nl = (VkDescriptorSetLayout *)realloc(
            g_dbDslList, nextCap * sizeof(VkDescriptorSetLayout));
        if (nl) {
            g_dbDslList = nl;
            g_dbDslCap = nextCap;
        }
    }
    if (g_dbDslCount < g_dbDslCap) {
        g_dbDslList[g_dbDslCount++] = dsl;
    }
    pthread_mutex_unlock(&g_dbLayoutMu);
}

static BOOL gm_db_dsl_is_registered(VkDescriptorSetLayout dsl) {
    if (dsl == VK_NULL_HANDLE) return NO;
    BOOL found = NO;
    pthread_mutex_lock(&g_dbLayoutMu);
    for (size_t i = 0u; i < g_dbDslCount; ++i) {
        if (g_dbDslList[i] == dsl) {
            found = YES;
            break;
        }
    }
    pthread_mutex_unlock(&g_dbLayoutMu);
    return found;
}

GARNET_INTERNAL void gm_v4_desc_buf_layout_forget(VkDescriptorSetLayout dsl) {
    if (dsl == VK_NULL_HANDLE) return;
    pthread_mutex_lock(&g_dbLayoutMu);
    for (size_t i = 0u; i < g_dbDslCount; ++i) {
        if (g_dbDslList[i] == dsl) {
            g_dbDslList[i] = g_dbDslList[g_dbDslCount - 1u];
            g_dbDslCount--;
            break;
        }
    }
    for (uint32_t s = 0u; s < GM_DB_LAYOUT_CACHE_SETS; ++s) {
        for (uint32_t w = 0u; w < GM_DB_LAYOUT_CACHE_WAYS; ++w) {
            if (g_dbLayoutCache[s][w].dsl == dsl) {
                memset(&g_dbLayoutCache[s][w], 0, sizeof(g_dbLayoutCache[s][w]));
            }
        }
    }
    pthread_mutex_unlock(&g_dbLayoutMu);
}

GARNET_INTERNAL BOOL gm_v4_dsl_uses_desc_buf(VkDescriptorSetLayout dsl, const rdna4x_v4_bind_plan_t *plan) {
    if (RDNA4R.descBufMgr.mode != GM_DB_MODE_DESCRIPTOR_BUFFER || dsl == VK_NULL_HANDLE) return NO;
    return (gm_v4_plan_uses_desc_buf(plan) && gm_db_dsl_is_registered(dsl)) ? YES : NO;
}

static uint64_t gm_db_plan_sig(const rdna4x_v4_bind_plan_t *plan) {
    uint64_t h = 14695981039346656037ull;
    h ^= (uint64_t)plan->nset0;
    h *= 1099511628211ull;
    for (uint32_t i = 0u; i < plan->nset0 && i < RDNA4X_V4_MAX_SET0; ++i) {
        const rdna4x_v4_set0_binding_t *b = &plan->set0[i];
        uint64_t v = ((uint64_t)b->binding) |
                     ((uint64_t)b->vk_type << 16) |
                     ((uint64_t)(b->count ? b->count : 1u) << 48);
        h ^= v;
        h *= 1099511628211ull;
    }
    return h;
}

static BOOL gm_v4_desc_buf_layout_query(VkDescriptorSetLayout dsl,
                                        const rdna4x_v4_bind_plan_t *plan,
                                        VkDeviceSize *setSizeOut,
                                        VkDeviceSize bindOffOut[RDNA4X_V4_MAX_SET0]) {
    if (!RDNA4R.ok || dsl == VK_NULL_HANDLE || !plan ||
        plan->nset0 == 0u || plan->nset0 > RDNA4X_V4_MAX_SET0) {
        return NO;
    }
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->get_descriptor_set_layout_size || !vk->get_descriptor_set_layout_binding_offset) {
        return NO;
    }

    const uint64_t sig = gm_db_plan_sig(plan);
    const uint32_t setIdx = (uint32_t)(((uintptr_t)dsl >> 4) ^ (uintptr_t)sig) & (GM_DB_LAYOUT_CACHE_SETS - 1u);

    pthread_mutex_lock(&g_dbLayoutMu);
    for (uint32_t w = 0u; w < GM_DB_LAYOUT_CACHE_WAYS; ++w) {
        const gm_db_layout_cache_entry_t *e = &g_dbLayoutCache[setIdx][w];
        if (e->dsl == dsl && e->sig == sig && e->nset0 == plan->nset0 && e->setSize > 0u) {
            if (setSizeOut) *setSizeOut = e->setSize;
            if (bindOffOut) memcpy(bindOffOut, e->bindOff, (size_t)plan->nset0 * sizeof(VkDeviceSize));
            pthread_mutex_unlock(&g_dbLayoutMu);
            return YES;
        }
    }
    pthread_mutex_unlock(&g_dbLayoutMu);

    VkDeviceSize setSize = 0u;
    vk->get_descriptor_set_layout_size(RDNA4R.dev, dsl, &setSize);
    if (setSize == 0u) return NO;

    VkDeviceSize offs[RDNA4X_V4_MAX_SET0];
    for (uint32_t i = 0u; i < plan->nset0; ++i) {
        VkDeviceSize bo = 0u;
        vk->get_descriptor_set_layout_binding_offset(RDNA4R.dev, dsl, plan->set0[i].binding, &bo);
        offs[i] = bo;
    }

    pthread_mutex_lock(&g_dbLayoutMu);
    uint32_t dstWay = GM_DB_LAYOUT_CACHE_WAYS;
    for (uint32_t w = 0u; w < GM_DB_LAYOUT_CACHE_WAYS; ++w) {
        if (g_dbLayoutCache[setIdx][w].dsl == VK_NULL_HANDLE ||
            g_dbLayoutCache[setIdx][w].dsl == dsl) {
            dstWay = w;
            break;
        }
    }
    if (dstWay >= GM_DB_LAYOUT_CACHE_WAYS) {
        dstWay = g_dbLayoutVictim[setIdx] & (GM_DB_LAYOUT_CACHE_WAYS - 1u);
        g_dbLayoutVictim[setIdx] = (uint8_t)((dstWay + 1u) & (GM_DB_LAYOUT_CACHE_WAYS - 1u));
    }
    gm_db_layout_cache_entry_t *dst = &g_dbLayoutCache[setIdx][dstWay];
    dst->dsl = dsl;
    dst->sig = sig;
    dst->nset0 = plan->nset0;
    dst->setSize = setSize;
    memcpy(dst->bindOff, offs, (size_t)plan->nset0 * sizeof(VkDeviceSize));
    pthread_mutex_unlock(&g_dbLayoutMu);

    if (setSizeOut) *setSizeOut = setSize;
    if (bindOffOut) memcpy(bindOffOut, offs, (size_t)plan->nset0 * sizeof(VkDeviceSize));
    return YES;
}

GARNET_INTERNAL BOOL rdna4_v4_create_set0_and_layout_ex(const rdna4x_v4_bind_plan_t *plan,
                                                         BOOL allowDescBuf,
                                                         VkDescriptorSetLayout *dslOut,
                                                         VkPipelineLayout *layoutOut,
                                                         VkSampler *constexprSamps,
                                                         uint32_t *constexprIdx,
                                                         BOOL *pushDescOut,
                                                         BOOL *useDescBufOut,
                                                         NSError **err) {
    if (dslOut) *dslOut = VK_NULL_HANDLE;
    if (layoutOut) *layoutOut = VK_NULL_HANDLE;
    if (pushDescOut) *pushDescOut = NO;
    if (useDescBufOut) *useDescBufOut = NO;
    if (!RDNA4R.ok || !plan || !RDNA4R.coreDev.vk.create_descriptor_set_layout ||
        !RDNA4R.coreDev.vk.create_pipeline_layout)
        return NO;

    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    const BOOL useDescBuf = (allowDescBuf && gm_v4_plan_uses_desc_buf(plan)) ? YES : NO;
    VkDescriptorSetLayout blLayout = useDescBuf ? VK_NULL_HANDLE : rdna4_v4_bindless_layout();
    if (plan->uses_bindless_heap && !blLayout) {
        if (err) *err = rdna4_err(86, @"bindless descriptor heap unavailable");
        return NO;
    }
    uint32_t maxPush = RDNA4R.maxPushDesc ? RDNA4R.maxPushDesc : 32u;
    BOOL usePush = (!useDescBuf && RDNA4R.pushDescExt && RDNA4R.cmdPushDescSet &&
                    rdna4x_v4_can_use_push_desc(1, maxPush, plan)) ? YES : NO;

    VkShaderStageFlags stages = 0u;
    for (uint32_t i = 0u; i < plan->nstages; ++i) {
        if (plan->stages[i].vk_stage) {
            stages |= (VkShaderStageFlags)plan->stages[i].vk_stage;
        } else if (plan->stages[i].stage == RDNA4X_V4_STAGE_KERNEL) {
            stages |= VK_SHADER_STAGE_COMPUTE_BIT;
        } else if (plan->stages[i].stage == RDNA4X_V4_STAGE_VERTEX) {
            stages |= VK_SHADER_STAGE_VERTEX_BIT;
        } else if (plan->stages[i].stage == RDNA4X_V4_STAGE_FRAGMENT) {
            stages |= VK_SHADER_STAGE_FRAGMENT_BIT;
        }
    }
    if (!stages) {
        stages = (plan->nstages == 1u && plan->stages[0].stage == RDNA4X_V4_STAGE_KERNEL)
            ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_ALL_GRAPHICS;
    }

    if (constexprSamps && constexprIdx) {
        for (uint32_t i = 0u; i < RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS; ++i) {
            constexprSamps[i] = VK_NULL_HANDLE;
            constexprIdx[i] = 0u;
        }
        if (plan->nconstexpr > 0u && vk->create_sampler) {
            for (uint32_t i = 0u; i < plan->nconstexpr && i < RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS; ++i) {
                const rdna4x_v4_constexpr_sampler_t *cs = &plan->constexpr_samplers[i];
                VkSamplerReductionModeCreateInfo red = { 0 };
                VkSamplerCreateInfo sci = rdna4x_v4_constexpr_sampler_ci(cs, &red);
                VkSampler samp = VK_NULL_HANDLE;
                if (gm_sampler_acquire_ci(&RDNA4R.samplerMgr, &sci, &samp) != VK_SUCCESS || samp == VK_NULL_HANDLE)
                    continue;
                uint32_t slot = rdna4_v4_bindless_alloc_slot(&RDNA4R.samplerBindlessHeap, "constexpr-sampler");
                if (slot == 0u || slot == UINT32_MAX) {
                    gm_sampler_release(&RDNA4R.samplerMgr, samp);
                    continue;
                }
                gm_bindless_write_sampler_target(slot, samp, cs->set1_binding);
                constexprSamps[i] = samp;
                constexprIdx[i] = slot;
            }
        }
    }

    VkDescriptorSetLayoutBinding bindings[RDNA4X_V4_MAX_SET0];
    uint32_t nb = 0u;
    for (uint32_t i = 0u; i < plan->nset0 && nb < RDNA4X_V4_MAX_SET0; ++i) {
        VkShaderStageFlags bStages = plan->set0[i].stage_mask
            ? (VkShaderStageFlags)plan->set0[i].stage_mask : stages;
        bindings[nb++] = (VkDescriptorSetLayoutBinding){
            .binding = plan->set0[i].binding,
            .descriptorType = (VkDescriptorType)plan->set0[i].vk_type,
            .descriptorCount = plan->set0[i].count ? plan->set0[i].count : 1u,
            .stageFlags = bStages,
        };
    }

    VkDescriptorSetLayoutCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = useDescBuf ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT
                            : (usePush ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0u),
        .bindingCount = nb,
        .pBindings = nb ? bindings : NULL,
    };
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    if (vk->create_descriptor_set_layout(RDNA4R.dev, &dci, NULL, &dsl) != VK_SUCCESS) {
        if (constexprSamps && constexprIdx) {
            for (uint32_t i = 0u; i < RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS; ++i) {
                if (constexprIdx[i] || constexprSamps[i] != VK_NULL_HANDLE) {
                    rdna4_v4_release_constexpr_sampler(constexprIdx[i], constexprSamps[i]);
                    constexprIdx[i] = 0u;
                    constexprSamps[i] = VK_NULL_HANDLE;
                }
            }
        }
        if (err) *err = rdna4_err(85, @"vkCreateDescriptorSetLayout(Set-0) failed");
        return NO;
    }

    VkDescriptorSetLayout setLayouts[2] = { dsl, blLayout };
    uint32_t nSetLayouts = (blLayout != VK_NULL_HANDLE) ? 2u : 1u;

    VkPushConstantRange pcr = {
        .stageFlags = plan->push_stage_mask ? (VkShaderStageFlags)plan->push_stage_mask : stages,
        .offset = plan->push_range_offset,
        .size = plan->push_range_size,
    };
    VkPipelineLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = nSetLayouts,
        .pSetLayouts = setLayouts,
        .pushConstantRangeCount = plan->push_range_size > 0u ? 1u : 0u,
        .pPushConstantRanges = plan->push_range_size > 0u ? &pcr : NULL,
    };
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (vk->create_pipeline_layout(RDNA4R.dev, &lci, NULL, &layout) != VK_SUCCESS) {
        vk->destroy_descriptor_set_layout(RDNA4R.dev, dsl, NULL);
        if (constexprSamps && constexprIdx) {
            for (uint32_t i = 0u; i < RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS; ++i) {
                if (constexprIdx[i] || constexprSamps[i] != VK_NULL_HANDLE) {
                    rdna4_v4_release_constexpr_sampler(constexprIdx[i], constexprSamps[i]);
                    constexprIdx[i] = 0u;
                    constexprSamps[i] = VK_NULL_HANDLE;
                }
            }
        }
        if (err) *err = rdna4_err(86, @"vkCreatePipelineLayout failed");
        return NO;
    }

    if (useDescBuf) {
        gm_db_dsl_register(dsl);
        (void)gm_v4_desc_buf_layout_query(dsl, plan, NULL, NULL);
    }

    if (dslOut) *dslOut = dsl;
    if (layoutOut) *layoutOut = layout;
    if (pushDescOut) *pushDescOut = usePush;
    if (useDescBufOut) *useDescBufOut = useDescBuf;
    return YES;
}

GARNET_INTERNAL BOOL rdna4_v4_create_set0_and_layout(const rdna4x_v4_bind_plan_t *plan,
                                                     VkDescriptorSetLayout *dslOut,
                                                     VkPipelineLayout *layoutOut,
                                                     VkSampler *constexprSamps,
                                                     uint32_t *constexprIdx,
                                                     BOOL *pushDescOut,
                                                     NSError **err) {
    return rdna4_v4_create_set0_and_layout_ex(plan, YES, dslOut, layoutOut,
                                              constexprSamps, constexprIdx,
                                              pushDescOut, NULL, err);
}

static GM_OBJC_EXT_RETAINED RDNA4Texture *gm_slots_lookup_tex(const gm_stage_slots_t *slots, uint32_t slotIdx, id dev) {
    if (!slots || slotIdx >= GM_STAGE_MAX_TEXS) return nil;
    uint64_t bit = (slotIdx < 64u) ? ((slots->tex_mask_lo >> slotIdx) & 1ull)
                                   : ((slots->tex_mask_hi >> (slotIdx - 64u)) & 1ull);
    if (!bit) return nil;
    uint64_t rid = slots->tex_res_ids[slotIdx];
    return rid ? rdna4_v4_lookup_texture(rid, dev) : nil;
}

static GM_OBJC_EXT_RETAINED RDNA4SamplerState *gm_slots_lookup_samp(const gm_stage_slots_t *slots, uint32_t slotIdx, id dev) {
    if (!slots || slotIdx >= GM_STAGE_MAX_SAMPS) return nil;
    if (!((slots->samp_mask >> slotIdx) & 1u)) return nil;
    uint64_t rid = slots->samp_res_ids[slotIdx];
    return rid ? rdna4_v4_lookup_sampler(rid, dev) : nil;
}

static BOOL gm_v4_fill_set0_desc_buf_slice_ex(id dev,
                                              VkDescriptorSetLayout dsl,
                                              const rdna4x_v4_bind_plan_t *plan,
                                              const gm_stage_slots_t *vSlots,
                                              const gm_stage_slots_t *fSlots,
                                              const gm_stage_slots_t *cSlots,
                                              rdna4x_v4_stage_inputs_t *vIn,
                                              rdna4x_v4_stage_inputs_t *fIn,
                                              rdna4x_v4_stage_inputs_t *cIn,
                                              const VkImageView colorAttViews[8],
                                              gm_db_slice_t *outSlice,
                                              uint32_t *outBufIdx) {
    if (outSlice) memset(outSlice, 0, sizeof(*outSlice));
    if (outBufIdx) *outBufIdx = 0u;
    if (!RDNA4R.ok || !plan || dsl == VK_NULL_HANDLE || !outSlice) return NO;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->get_descriptor_set_layout_size || !vk->get_descriptor_set_layout_binding_offset)
        return NO;

    const gm_db_set_kind_t kind = gm_v4_plan_desc_buf_kind(plan);
    if (kind == GM_DB_SET_NONE) return NO;

    VkDeviceSize setSize = 0u;
    VkDeviceSize bindOffs[RDNA4X_V4_MAX_SET0];
    if (!gm_v4_desc_buf_layout_query(dsl, plan, &setSize, bindOffs) || setSize == 0u) return NO;

    gm_db_slice_t slice;
    memset(&slice, 0, sizeof(slice));
    uint32_t bufIdx = 0u;
    bool sliceOk = false;
    if (kind == GM_DB_SET_RESOURCE_ONLY) {
        sliceOk = gm_db_alloc_resource_slice(&RDNA4R.descBufMgr, setSize, &slice);
        bufIdx = 0u;
    } else if (kind == GM_DB_SET_SAMPLER_ONLY) {
        sliceOk = gm_db_alloc_sampler_slice(&RDNA4R.descBufMgr, setSize, &slice);
        bufIdx = 1u;
    } else if (kind == GM_DB_SET_COMBINED) {
        sliceOk = gm_db_alloc_combined_slice(&RDNA4R.descBufMgr, setSize, &slice);
        bufIdx = 1u;
    }
    if (!sliceOk) return NO;

    RDNA4Buffer *dummyBuf = rdna4_dummy_buffer(dev);
    uint64_t dummyVa = dummyBuf ? [dummyBuf rdna4InternalGpuAddress] : 0ull;
    VkDeviceSize dummyLen = dummyBuf ? (VkDeviceSize)dummyBuf->_len : 4096u;
    uint64_t minSsboAlign = RDNA4R.lim.minStorageBufferOffsetAlignment ?: 16ull;
    uint64_t minUboAlign  = RDNA4R.lim.minUniformBufferOffsetAlignment ?: 16ull;
    uint64_t maxSsboRange = RDNA4R.lim.maxStorageBufferRange ?: 0ull;
    uint64_t maxUboRange  = RDNA4R.lim.maxUniformBufferRange ?: 0ull;

    for (uint32_t i = 0u; i < plan->nset0; ++i) {
        const rdna4x_v4_set0_binding_t *b = &plan->set0[i];
        const gm_stage_slots_t *slots =
            (b->slot_stage == RDNA4X_V4_STAGE_VERTEX) ? vSlots :
            (b->slot_stage == RDNA4X_V4_STAGE_FRAGMENT) ? fSlots : cSlots;
        rdna4x_v4_stage_inputs_t *inForStage =
            (b->slot_stage == RDNA4X_V4_STAGE_VERTEX) ? vIn :
            (b->slot_stage == RDNA4X_V4_STAGE_FRAGMENT) ? fIn : cIn;
        const VkDeviceSize bindOff = bindOffs[i];

        const VkDescriptorType ty = (VkDescriptorType)b->vk_type;
        if (ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
            uint64_t bufVa = dummyVa;
            VkDeviceSize rng = dummyLen;
            uint32_t residual = 0u;
            if (slots && b->slot_index < GM_STAGE_MAX_BUFS &&
                ((slots->buf_mask >> b->slot_index) & 1u) &&
                slots->bufs[b->slot_index].gpu_va != 0ull) {
                const uint64_t align = (ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) ? minUboAlign : minSsboAlign;
                const uint64_t maxR  = (ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) ? maxUboRange : maxSsboRange;
                const uint64_t vkBase = slots->bufs[b->slot_index].vk_offset;
                gm_storage_buf_rebase_t reb;
                if (gm_storage_buf_rebase(vkBase,
                                          slots->bufs[b->slot_index].offset,
                                          slots->bufs[b->slot_index].length,
                                          align, maxR, &reb) && !reb.use_null_page) {
                    const uint64_t bufEnd = vkBase + slots->bufs[b->slot_index].length;
                    const uint64_t remLen = (reb.desc_vk_offset < bufEnd) ? (bufEnd - reb.desc_vk_offset) : 0ull;
                    const uint64_t effRng = reb.desc_range ? reb.desc_range : remLen;
                    if (effRng > 0ull) {
                        bufVa = (slots->bufs[b->slot_index].gpu_va - vkBase) + reb.desc_vk_offset;
                        rng = (VkDeviceSize)effRng;
                        residual = reb.bias_bytes;
                    }
                }
            }
            if (inForStage && b->slot_index < 31u) inForStage->buf_desc_residual[b->slot_index] = residual;
            if (bufVa == 0ull ||
                !gm_db_write_buffer_desc(&RDNA4R.descBufMgr, &slice, bindOff,
                                         ty, bufVa, rng, VK_FORMAT_UNDEFINED)) {
                return NO;
            }
        } else if (ty == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) {
            VkImageView iv = (colorAttViews && b->slot_index < 8u) ? colorAttViews[b->slot_index] : VK_NULL_HANDLE;
            if (iv == VK_NULL_HANDLE) {
                RDNA4Texture *dt = rdna4_dummy_texture_read(dev);
                iv = dt ? dt->_view : VK_NULL_HANDLE;
            }
            if (iv == VK_NULL_HANDLE) return NO;
            if (!gm_db_write_image_desc(&RDNA4R.descBufMgr, &slice, bindOff,
                                        ty, iv, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE)) {
                return NO;
            }
        } else if (ty == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                   ty == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
            RDNA4Texture *tex = gm_slots_lookup_tex(slots, b->slot_index, dev);
            if (!tex || tex->_view == VK_NULL_HANDLE) {
                tex = (ty == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
                    ? rdna4_dummy_texture_write(dev) : rdna4_dummy_texture_read(dev);
            }
            if (!tex || tex->_view == VK_NULL_HANDLE) return NO;
            VkImageView useView = (ty == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
                ? ([tex rdna4StorageViewForMip:0u] ?: tex->_view)
                : tex->_view;
            VkImageLayout lay = (ty == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
                ? VK_IMAGE_LAYOUT_GENERAL
                : ((tex->_layout == VK_IMAGE_LAYOUT_GENERAL)
                       ? VK_IMAGE_LAYOUT_GENERAL
                       : rdna4_use_layout(tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL));
            if (!gm_db_write_image_desc(&RDNA4R.descBufMgr, &slice, bindOff,
                                        ty, useView, lay, VK_NULL_HANDLE)) {
                return NO;
            }
        } else if (ty == VK_DESCRIPTOR_TYPE_SAMPLER) {
            RDNA4SamplerState *smp = gm_slots_lookup_samp(slots, b->slot_index, dev);
            if (!smp || [smp vkSampler] == VK_NULL_HANDLE) smp = rdna4_dummy_sampler(dev);
            if (!smp || [smp vkSampler] == VK_NULL_HANDLE) return NO;
            if (!gm_db_write_sampler_desc(&RDNA4R.descBufMgr, &slice, bindOff, [smp vkSampler])) {
                return NO;
            }
        } else if (ty == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
            RDNA4Texture *tex = gm_slots_lookup_tex(slots, b->slot_index, dev);
            if (!tex || tex->_view == VK_NULL_HANDLE) tex = rdna4_dummy_texture_read(dev);
            RDNA4SamplerState *smp = gm_slots_lookup_samp(
                slots, b->slot_index < GM_STAGE_MAX_SAMPS ? b->slot_index : 0u, dev);
            if (!smp || [smp vkSampler] == VK_NULL_HANDLE) smp = rdna4_dummy_sampler(dev);
            if (!tex || tex->_view == VK_NULL_HANDLE || !smp || [smp vkSampler] == VK_NULL_HANDLE)
                return NO;
            VkImageLayout lay = (tex->_layout == VK_IMAGE_LAYOUT_GENERAL)
                ? VK_IMAGE_LAYOUT_GENERAL
                : rdna4_use_layout(tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            if (!gm_db_write_image_desc(&RDNA4R.descBufMgr, &slice, bindOff,
                                        ty, tex->_view, lay, [smp vkSampler])) {
                return NO;
            }
        } else if (ty == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER ||
                   ty == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) {
            RDNA4Texture *tex = gm_slots_lookup_tex(slots, b->slot_index, dev);
            uint64_t tva = dummyVa;
            VkDeviceSize trng = dummyLen;
            VkFormat tfmt = VK_FORMAT_R32G32B32A32_SFLOAT;
            if (tex && [tex rdna4IsTexel] && tex->_parentBuf) {
                uint64_t baseVa = [tex->_parentBuf rdna4InternalGpuAddress];
                if (baseVa != 0ull && tex->_bufOff < tex->_parentBuf->_len) {
                    const RDNA4Fmt *fmt = tex->_fmt ?: rdna4_fmt(tex->_pf);
                    uint64_t bpp = (fmt && fmt->bpp) ? (uint64_t)fmt->bpp : 4ull;
                    uint64_t maxAvail = (uint64_t)(tex->_parentBuf->_len - tex->_bufOff);
                    uint64_t want = (uint64_t)(tex->_w ?: 1u) * bpp;
                    tva = baseVa + (uint64_t)tex->_bufOff;
                    trng = (VkDeviceSize)(want <= maxAvail ? want : maxAvail);
                    if (fmt && fmt->vk != VK_FORMAT_UNDEFINED) tfmt = fmt->vk;
                }
            }
            if (tva == 0ull || trng == 0u ||
                !gm_db_write_buffer_desc(&RDNA4R.descBufMgr, &slice, bindOff,
                                         ty, tva, trng, tfmt)) {
                return NO;
            }
        } else {
            return NO;
        }
    }

    *outSlice = slice;
    if (outBufIdx) *outBufIdx = bufIdx;
    return YES;
}

GARNET_INTERNAL BOOL gm_v4_fill_set0_desc_buf_slice(id dev,
                                                    VkDescriptorSetLayout dsl,
                                                    const rdna4x_v4_bind_plan_t *plan,
                                                    const gm_stage_slots_t *vSlots,
                                                    const gm_stage_slots_t *fSlots,
                                                    const gm_stage_slots_t *cSlots,
                                                    rdna4x_v4_stage_inputs_t *vIn,
                                                    rdna4x_v4_stage_inputs_t *fIn,
                                                    rdna4x_v4_stage_inputs_t *cIn,
                                                    gm_db_slice_t *outSlice,
                                                    uint32_t *outBufIdx) {
    return gm_v4_fill_set0_desc_buf_slice_ex(dev, dsl, plan, vSlots, fSlots, cSlots,
                                             vIn, fIn, cIn, NULL, outSlice, outBufIdx);
}

/* Fail closed when a dummy fallback descriptor resource cannot be allocated:
 * a silently skipped write would leave the shader reading an unbound descriptor. */
static BOOL gm_v4_stage_desc_oom(RDNA4CommandBuffer *cb, NSString *resource) {
    if (cb) {
        [cb rdna4Fail:rdna4_err(MTLCommandBufferErrorInternal,
                                [NSString stringWithFormat:@"Out of memory allocating stage descriptor dummy %@", resource])];
    }
    return NO;
}

GARNET_INTERNAL BOOL gm_v4_bind_set0_slice(RDNA4CommandBuffer *cb, VkCommandBuffer cmd, VkPipelineBindPoint bp,
                                           VkPipelineLayout layout, uint32_t bufIdx, VkDeviceSize offset) {
    if (!cb || !cb->_dbRingsBound) {
        if (!gm_db_cmd_bind_rings(&RDNA4R.descBufMgr, cmd)) {
            if (cb) [cb rdna4Fail:rdna4_err(88, @"vkCmdBindDescriptorBuffersEXT failed")];
            return NO;
        }
        if (cb) cb->_dbRingsBound = YES;
    }
    if (!gm_db_cmd_set_offsets(&RDNA4R.descBufMgr, cmd, bp, layout, 0u, 1u, &bufIdx, &offset)) {
        if (cb) [cb rdna4Fail:rdna4_err(88, @"vkCmdSetDescriptorBufferOffsetsEXT failed")];
        return NO;
    }
    return YES;
}

/* Populate Set-0 descriptors for all descriptor types and update buf_desc_residual in stage inputs. */
static GM_OBJC_EXT_RETAINED BOOL gm_v4_emit_set0_writes(RDNA4CommandBuffer *cb, id dev,
                                   VkCommandBuffer cmd, VkPipelineBindPoint bp,
                                   VkPipelineLayout layout, VkDescriptorSetLayout dsl,
                                   BOOL usePush, BOOL useDescBuf,
                                   const rdna4x_v4_bind_plan_t *plan,
                                   const gm_stage_slots_t *vSlots,
                                   const gm_stage_slots_t *fSlots,
                                   const gm_stage_slots_t *cSlots,
                                   rdna4x_v4_stage_inputs_t *vIn,
                                   rdna4x_v4_stage_inputs_t *fIn,
                                   rdna4x_v4_stage_inputs_t *cIn,
                                   const id __unsafe_unretained *vAccel,
                                   const id __unsafe_unretained *fAccel,
                                   const id __unsafe_unretained *cAccel,
                                   const VkImageView colorAttViews[8]) {
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!plan || !plan->nset0) return YES;

    /* VK_EXT_descriptor_buffer fast path: write raw descriptors directly into the GPU-VA
     * resource (index 0) or sampler/combined (index 1) ring.
     * Fail closed if the ring is exhausted or a descriptor write fails: NEVER run unbound. */
    if (useDescBuf && dsl != VK_NULL_HANDLE &&
        vk->get_descriptor_set_layout_size && vk->get_descriptor_set_layout_binding_offset) {
        gm_db_slice_t slice;
        uint32_t bufIdx = 0u;
        BOOL filled = gm_v4_fill_set0_desc_buf_slice_ex(dev, dsl, plan,
                                                        vSlots, fSlots, cSlots,
                                                        vIn, fIn, cIn, colorAttViews,
                                                        &slice, &bufIdx);
        if (gm_db_select_draw_path(&RDNA4R.descBufMgr, filled ? true : false) != GM_DB_MODE_DESCRIPTOR_BUFFER) {
            if (cb) {
                [cb rdna4Fail:rdna4_err(88, @"descriptor buffer ring exhausted or descriptor write failed")];
            }
            return NO;
        }

        return gm_v4_bind_set0_slice(cb, cmd, bp, layout, bufIdx, slice.offset);
    }

    RDNA4Buffer *dummyBuf = rdna4_dummy_buffer(dev);
    VkBuffer dummyVkBuf = dummyBuf ? [dummyBuf vkBuffer] : VK_NULL_HANDLE;
    uint64_t minSsboAlign = RDNA4R.lim.minStorageBufferOffsetAlignment ?: 16ull;
    uint64_t minUboAlign  = RDNA4R.lim.minUniformBufferOffsetAlignment ?: 16ull;
    uint64_t maxSsboRange = RDNA4R.lim.maxStorageBufferRange ?: 0ull;
    uint64_t maxUboRange  = RDNA4R.lim.maxUniformBufferRange ?: 0ull;

    VkWriteDescriptorSet writes[RDNA4X_V4_MAX_SET0];
    VkDescriptorBufferInfo bufInfos[RDNA4X_V4_MAX_SET0];
    VkDescriptorImageInfo imgInfos[RDNA4X_V4_MAX_SET0];
    VkBufferView texelViews[RDNA4X_V4_MAX_SET0];
    VkAccelerationStructureKHR asHandles[RDNA4X_V4_MAX_SET0];
    VkWriteDescriptorSetAccelerationStructureKHR asWrites[RDNA4X_V4_MAX_SET0];
    uint32_t nw = 0u;
    uint32_t asCursor = 0u;
    BOOL usedRT = NO;

    for (uint32_t i = 0u; i < plan->nset0 && nw < RDNA4X_V4_MAX_SET0; ++i) {
        const rdna4x_v4_set0_binding_t *b = &plan->set0[i];
        const gm_stage_slots_t *slots = NULL;
        rdna4x_v4_stage_inputs_t *inForStage = NULL;
        const id __unsafe_unretained *accelArr = NULL;

        if (b->slot_stage == RDNA4X_V4_STAGE_VERTEX) {
            slots = vSlots; inForStage = vIn; accelArr = vAccel;
        } else if (b->slot_stage == RDNA4X_V4_STAGE_FRAGMENT) {
            slots = fSlots; inForStage = fIn; accelArr = fAccel;
        } else {
            slots = cSlots; inForStage = cIn; accelArr = cAccel;
        }

        const VkDescriptorType ty = (VkDescriptorType)b->vk_type;
        if (ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
            VkBuffer vkb = dummyVkBuf;
            VkDeviceSize off = 0u;
            VkDeviceSize rng = dummyBuf ? (VkDeviceSize)dummyBuf->_len : VK_WHOLE_SIZE;
            uint32_t residual = 0u;
            if (slots && b->slot_index < GM_STAGE_MAX_BUFS &&
                ((slots->buf_mask >> b->slot_index) & 1u) &&
                slots->bufs[b->slot_index].vk_buf != VK_NULL_HANDLE) {
                const uint64_t align = (ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) ? minUboAlign : minSsboAlign;
                const uint64_t maxR  = (ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) ? maxUboRange : maxSsboRange;
                gm_storage_buf_rebase_t reb;
                if (gm_storage_buf_rebase(slots->bufs[b->slot_index].vk_offset,
                                          slots->bufs[b->slot_index].offset,
                                          slots->bufs[b->slot_index].length,
                                          align, maxR, &reb) && !reb.use_null_page) {
                    vkb = slots->bufs[b->slot_index].vk_buf;
                    off = (VkDeviceSize)reb.desc_vk_offset;
                    rng = reb.desc_range ? (VkDeviceSize)reb.desc_range : VK_WHOLE_SIZE;
                    residual = reb.bias_bytes;
                }
            }
            if (inForStage && b->slot_index < 31u) {
                inForStage->buf_desc_residual[b->slot_index] = residual;
            }
            if (vkb == VK_NULL_HANDLE) {
                return gm_v4_stage_desc_oom(cb, @"buffer");
            }
            bufInfos[nw] = (VkDescriptorBufferInfo){ .buffer = vkb, .offset = off, .range = rng };
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstBinding = b->binding,
                .descriptorCount = 1u,
                .descriptorType = ty,
                .pBufferInfo = &bufInfos[nw],
            };
            nw++;
        } else if (ty == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) {
            VkImageView iv = (colorAttViews && b->slot_index < 8u) ? colorAttViews[b->slot_index] : VK_NULL_HANDLE;
            if (iv == VK_NULL_HANDLE) {
                RDNA4Texture *dt = rdna4_dummy_texture_read(dev);
                iv = dt ? dt->_view : VK_NULL_HANDLE;
            }
            if (iv == VK_NULL_HANDLE) {
                return gm_v4_stage_desc_oom(cb, @"input attachment view");
            }
            imgInfos[nw] = (VkDescriptorImageInfo){ .imageView = iv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstBinding = b->binding,
                .descriptorCount = 1u,
                .descriptorType = ty,
                .pImageInfo = &imgInfos[nw],
            };
            nw++;
        } else if (ty == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                   ty == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
            RDNA4Texture *tex = gm_slots_lookup_tex(slots, b->slot_index, dev);
            if (!tex || tex->_view == VK_NULL_HANDLE) {
                tex = (ty == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
                    ? rdna4_dummy_texture_write(dev) : rdna4_dummy_texture_read(dev);
            }
            if (!tex || tex->_view == VK_NULL_HANDLE) {
                return gm_v4_stage_desc_oom(cb, @"texture view");
            }
            VkImageView useView = (ty == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
                ? ([tex rdna4StorageViewForMip:0u] ?: tex->_view)
                : tex->_view;
            VkImageLayout lay = (ty == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
                ? VK_IMAGE_LAYOUT_GENERAL
                : ((tex->_layout == VK_IMAGE_LAYOUT_GENERAL)
                       ? VK_IMAGE_LAYOUT_GENERAL
                       : rdna4_use_layout(tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL));
            imgInfos[nw] = (VkDescriptorImageInfo){ .imageView = useView, .imageLayout = lay };
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstBinding = b->binding,
                .descriptorCount = 1u,
                .descriptorType = ty,
                .pImageInfo = &imgInfos[nw],
            };
            nw++;
        } else if (ty == VK_DESCRIPTOR_TYPE_SAMPLER) {
            RDNA4SamplerState *smp = gm_slots_lookup_samp(slots, b->slot_index, dev);
            if (!smp || [smp vkSampler] == VK_NULL_HANDLE) smp = rdna4_dummy_sampler(dev);
            if (!smp || [smp vkSampler] == VK_NULL_HANDLE) {
                return gm_v4_stage_desc_oom(cb, @"sampler");
            }
            imgInfos[nw] = (VkDescriptorImageInfo){ .sampler = [smp vkSampler] };
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstBinding = b->binding,
                .descriptorCount = 1u,
                .descriptorType = ty,
                .pImageInfo = &imgInfos[nw],
            };
            nw++;
        } else if (ty == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
            RDNA4Texture *tex = gm_slots_lookup_tex(slots, b->slot_index, dev);
            if (!tex || tex->_view == VK_NULL_HANDLE) tex = rdna4_dummy_texture_read(dev);
            RDNA4SamplerState *smp = gm_slots_lookup_samp(slots, b->slot_index < GM_STAGE_MAX_SAMPS ? b->slot_index : 0u, dev);
            if (!smp || [smp vkSampler] == VK_NULL_HANDLE) smp = rdna4_dummy_sampler(dev);
            if (!tex || tex->_view == VK_NULL_HANDLE || !smp || [smp vkSampler] == VK_NULL_HANDLE) {
                return gm_v4_stage_desc_oom(cb, @"combined image sampler");
            }
            VkImageLayout lay = (tex->_layout == VK_IMAGE_LAYOUT_GENERAL)
                ? VK_IMAGE_LAYOUT_GENERAL : rdna4_use_layout(tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            imgInfos[nw] = (VkDescriptorImageInfo){
                .sampler = [smp vkSampler],
                .imageView = tex->_view,
                .imageLayout = lay,
            };
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstBinding = b->binding,
                .descriptorCount = 1u,
                .descriptorType = ty,
                .pImageInfo = &imgInfos[nw],
            };
            nw++;
        } else if (ty == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER ||
                   ty == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) {
            RDNA4Texture *tex = gm_slots_lookup_tex(slots, b->slot_index, dev);
            VkBufferView bv = tex ? [tex rdna4TexelView] : VK_NULL_HANDLE;
            if (bv == VK_NULL_HANDLE) bv = rdna4_dummy_null_texel(dev, NULL, NULL);
            if (bv == VK_NULL_HANDLE) {
                return gm_v4_stage_desc_oom(cb, @"texel buffer view");
            }
            texelViews[nw] = bv;
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstBinding = b->binding,
                .descriptorCount = 1u,
                .descriptorType = ty,
                .pTexelBufferView = &texelViews[nw],
            };
            nw++;
        } else if (ty == VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR) {
            const char *stageName = (b->slot_stage == RDNA4X_V4_STAGE_VERTEX) ? "vertex"
                                  : (b->slot_stage == RDNA4X_V4_STAGE_FRAGMENT) ? "fragment"
                                  : "compute";
            const rdna4rtr_stage_t rtStage = (b->slot_stage == RDNA4X_V4_STAGE_VERTEX) ? RDNA4RTR_STAGE_VERTEX
                                           : (b->slot_stage == RDNA4X_V4_STAGE_FRAGMENT) ? RDNA4RTR_STAGE_FRAGMENT
                                           : RDNA4RTR_STAGE_COMPUTE;
            if (!cb) return NO;
            if (b->slot_index >= RDNA4RTR_MAX_BUFFER_SLOTS) {
                [cb rdna4Fail:[NSString stringWithFormat:@"%s accelerationStructure(%u) slot out of range",
                               stageName, b->slot_index]];
                return NO;
            }
            id asObj = accelArr ? accelArr[b->slot_index] : nil;
            if (asObj && [asObj respondsToSelector:@selector(rdna4NestingDepth)]) {
                uint32_t depth = ((uint32_t (*)(id, SEL))objc_msgSend)(asObj, @selector(rdna4NestingDepth));
                if (depth > 1u && !plan->uses_multi_level_rt) {
                    [cb rdna4Fail:[NSString stringWithFormat:@"%s accelerationStructure(%u) uses multi-level nesting (depth=%u) without pipeline support",
                                   stageName, b->slot_index, depth]];
                    return NO;
                }
            }
            RDNA4RTStageSlots rtSlots;
            memset(&rtSlots, 0, sizeof(rtSlots));
            rtSlots.as[b->slot_index] = asObj;
            memset(&writes[nw], 0, sizeof(writes[nw]));
            if (!rdna4_rt_fill_accel_descriptor(cb, dev, stageName, rtStage,
                                                RDNA4RTR_BUFFER_BINDING_BASE + b->slot_index, 1u,
                                                &rtSlots, NULL,
                                                &writes[nw], &asWrites[nw],
                                                asHandles, &asCursor, RDNA4X_V4_MAX_SET0)) {
                return NO;
            }
            writes[nw].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[nw].dstBinding = b->binding;
            nw++;
            usedRT = YES;
        }
    }

    if (usedRT && cb) [cb rdna4MarkIndirectArgbufOrRT];
    if (nw == 0u) return YES;

    uint32_t maxPush = RDNA4R.maxPushDesc ? RDNA4R.maxPushDesc : 32u;
    BOOL canPush = usePush && vk->cmd_push_descriptor_set && RDNA4R.pushDescExt &&
                   rdna4x_v4_can_use_push_desc(1, maxPush, plan);
    if (canPush) {
        vk->cmd_push_descriptor_set(cmd, bp, layout, 0u, nw, writes);
    } else if (cb != nil && dsl != VK_NULL_HANDLE && vk->update_descriptor_sets && vk->cmd_bind_descriptor_sets) {
        VkDescriptorSet ds = [cb rdna4AllocSet:dsl];
        if (ds != VK_NULL_HANDLE) {
            for (uint32_t k = 0u; k < nw; ++k) writes[k].dstSet = ds;
            vk->update_descriptor_sets(RDNA4R.dev, nw, writes, 0u, NULL);
            vk->cmd_bind_descriptor_sets(cmd, bp, layout, 0u, 1u, &ds, 0u, NULL);
        }
    }
    return YES;
}

static GM_OBJC_EXT_RETAINED BOOL gm_v4_prepare_stage_arg_spill(RDNA4CommandBuffer *cb, id dev,
                                          const rdna4x_v4_bind_plan_t *plan,
                                          const rdna4x_v4_stage_plan_t *sp,
                                          rdna4x_v4_stage_inputs_t *inCopy,
                                          uint8_t **argPtrOut) {
    if (argPtrOut) *argPtrOut = NULL;
    if (!inCopy || !plan) return NO;
    if (inCopy->zero_addr == 0ull) {
        RDNA4Buffer *zb = rdna4_dummy_buffer(dev);
        if (zb) inCopy->zero_addr = [zb rdna4InternalGpuAddress];
    }
    if (inCopy->zero_addr == 0ull) {
        if (cb) {
            [cb rdna4Fail:rdna4_err(MTLCommandBufferErrorInternal,
                                    @"Out of memory allocating stage zero-fill dummy buffer")];
        }
        return NO;
    }
    if (plan->private_arena_slot_bytes > 0u && inCopy->private_arena_addr == 0ull) {
        inCopy->private_arena_addr = gm_v4_private_arena_addr(cb, dev, plan->private_arena_slot_bytes);
    }
    if (plan->private_arena_slot_bytes > 0u && inCopy->private_arena_addr == 0ull) {
        if (cb) {
            [cb rdna4Fail:rdna4_err(MTLCommandBufferErrorInternal,
                                    @"Out of memory allocating stage private arena")];
        }
        return NO;
    }
    if (sp && sp->argument_table_size > 0u && inCopy->arg_table_addr == 0ull && dev) {
        NSUInteger sz = (NSUInteger)((sp->argument_table_size + 15u) & ~15u);
        if (cb && cb->_bytesRing.pool && sz <= GM_BYTES_RING_INLINE_MAX) {
            static const uint8_t kArgZero[GM_BYTES_RING_INLINE_MAX];
            gm_bytes_slice_t sl;
            uint64_t doneSer = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
            if (gm_bytes_ring_alloc(&cb->_bytesRing, kArgZero, (uint64_t)sz, doneSer, &sl) &&
                sl.mapped && sl.gpu_va != 0ull) {
                inCopy->arg_table_addr = sl.gpu_va;
                if (argPtrOut) *argPtrOut = (uint8_t *)sl.mapped;
                return YES;
            }
        }
        RDNA4Buffer *ab = [[RDNA4Buffer alloc] initWithDevice:dev length:sz
                                                      options:MTLResourceStorageModeShared
                                                        bytes:NULL noCopy:NO readOnly:NO heap:nil];
        if (ab && ab->_ptr) {
            if (cb) [cb rdna4Retain:ab];
            inCopy->arg_table_addr = [ab rdna4InternalGpuAddress];
            if (argPtrOut) *argPtrOut = (uint8_t *)ab->_ptr;
        }
        if (inCopy->arg_table_addr == 0ull) {
            if (cb) {
                [cb rdna4Fail:rdna4_err(MTLCommandBufferErrorInternal,
                                        @"Out of memory allocating stage argument table")];
            }
            return NO;
        }
    }
    if (sp && sp->argument_table_size > 0u && inCopy->arg_table_addr == 0ull) {
        if (cb) {
            [cb rdna4Fail:rdna4_err(MTLCommandBufferErrorInternal,
                                    @"Stage argument table address unavailable")];
        }
        return NO;
    }
    return YES;
}

GARNET_INTERNAL BOOL gm_v4_bind_stage_set0_dirty(RDNA4CommandBuffer *cb, id dev,
                                                 VkCommandBuffer cmd, VkPipelineBindPoint bp,
                                                 uint32_t stageKind, VkPipelineLayout layout,
                                                 VkDescriptorSetLayout dsl, BOOL usePush,
                                                 const rdna4x_v4_bind_plan_t *plan,
                                                 const gm_stage_slots_t *slots,
                                                 const rdna4x_v4_stage_inputs_t *in,
                                                 const id __unsafe_unretained *accelSlots,
                                                 gm_draw_dirty_t *dd) {
    if (!cmd || !layout || !plan || !in || !RDNA4R.ok) return NO;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;

    const BOOL useDescBuf = gm_v4_dsl_uses_desc_buf(dsl, plan);
    rdna4x_v4_stage_inputs_t inCopy = *in;
    /* Emit Set-0 descriptors FIRST so buf_desc_residual is populated before push packing. */
    if (!gm_v4_emit_set0_writes(cb, dev, cmd, bp, layout, dsl, usePush, useDescBuf, plan,
                                (stageKind == RDNA4X_V4_STAGE_VERTEX) ? slots : NULL,
                                (stageKind == RDNA4X_V4_STAGE_FRAGMENT) ? slots : NULL,
                                (stageKind == RDNA4X_V4_STAGE_KERNEL) ? slots : NULL,
                                (stageKind == RDNA4X_V4_STAGE_VERTEX) ? &inCopy : NULL,
                                (stageKind == RDNA4X_V4_STAGE_FRAGMENT) ? &inCopy : NULL,
                                (stageKind == RDNA4X_V4_STAGE_KERNEL) ? &inCopy : NULL,
                                (stageKind == RDNA4X_V4_STAGE_VERTEX) ? accelSlots : NULL,
                                (stageKind == RDNA4X_V4_STAGE_FRAGMENT) ? accelSlots : NULL,
                                (stageKind == RDNA4X_V4_STAGE_KERNEL) ? accelSlots : NULL,
                                NULL)) {
        return NO;
    }

    /* Pack & push stage constants (+ ArgumentTable spill if needed). */
    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(plan, stageKind);
    if (sp && (sp->npush > 0u || sp->has_tail_word || sp->argument_table_size > 0u) &&
        plan->push_range_size > 0u && vk->cmd_push_constants) {
        uint8_t *argPtr = NULL;
        if (!gm_v4_prepare_stage_arg_spill(cb, dev, plan, sp, &inCopy, &argPtr)) return NO;
        uint8_t pbuf[RDNA4X_V4_MAX_PUSH_BYTES];
        memset(pbuf, 0, sizeof(pbuf));
        if (rdna4x_v4_pack_stage_push(sp, &inCopy, pbuf, sizeof(pbuf),
                                      argPtr, sp->argument_table_size) == 0) {
            VkShaderStageFlags sf = plan->push_stage_mask
                ? (VkShaderStageFlags)plan->push_stage_mask
                : ((bp == VK_PIPELINE_BIND_POINT_COMPUTE) ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_ALL_GRAPHICS);
            uint32_t off = plan->push_range_offset;
            uint32_t sz = plan->push_range_size;
            if (off + sz <= sizeof(pbuf)) {
                vk->cmd_push_constants(cmd, layout, sf, off, sz, pbuf + off);
            }
        }
    }

    /* Bind Set-1 bindless descriptor set once per (layout, set1) on this encoder
     * (never mixed with descriptor-buffer layouts). */
    if (!useDescBuf &&
        (plan->uses_bindless_heap || atomic_load_explicit(&g_bindlessSetFast, memory_order_acquire) != 0u)) {
        VkDescriptorSet blSet = rdna4_v4_bindless_set();
        if (blSet != VK_NULL_HANDLE) {
            (void)gm_draw_dirty_bind_set1(dd, vk, cmd, bp, layout, blSet);
        }
    }
    return YES;
}

GARNET_INTERNAL BOOL gm_v4_bind_stage_set0_ex(RDNA4CommandBuffer *cb, id dev,
                                              VkCommandBuffer cmd, VkPipelineBindPoint bp,
                                              uint32_t stageKind, VkPipelineLayout layout,
                                              VkDescriptorSetLayout dsl, BOOL usePush,
                                              const rdna4x_v4_bind_plan_t *plan,
                                              const gm_stage_slots_t *slots,
                                              const rdna4x_v4_stage_inputs_t *in,
                                              const id __unsafe_unretained *accelSlots) {
    return gm_v4_bind_stage_set0_dirty(cb, dev, cmd, bp, stageKind, layout, dsl, usePush,
                                       plan, slots, in, accelSlots, NULL);
}

GARNET_INTERNAL BOOL gm_v4_bind_stage_set0(VkCommandBuffer cmd, VkPipelineBindPoint bp,
                                           uint32_t stageKind, VkPipelineLayout layout,
                                           const rdna4x_v4_bind_plan_t *plan,
                                           const gm_stage_slots_t *slots,
                                           const rdna4x_v4_stage_inputs_t *in) {
    return gm_v4_bind_stage_set0_ex(nil, nil, cmd, bp, stageKind, layout, VK_NULL_HANDLE, YES,
                                    plan, slots, in, NULL);
}

/* Combined graphics Vertex+Fragment Set-0 + PushConstant + Set-1 binder so VS and FS
 * never clobber each other's push constants or allocated Set-0 descriptor set. */
GARNET_INTERNAL BOOL gm_v4_bind_render_set0_dirty_ex(RDNA4CommandBuffer *cb, id dev,
                                                     VkCommandBuffer cmd, VkPipelineLayout layout,
                                                     VkDescriptorSetLayout dsl, BOOL usePush,
                                                     const rdna4x_v4_bind_plan_t *plan,
                                                     const gm_stage_slots_t *vSlots,
                                                     const gm_stage_slots_t *fSlots,
                                                     const rdna4x_v4_stage_inputs_t *vIn,
                                                     const rdna4x_v4_stage_inputs_t *fIn,
                                                     const id __unsafe_unretained *vAccelSlots,
                                                     const id __unsafe_unretained *fAccelSlots,
                                                     const VkImageView colorAttViews[8],
                                                     gm_draw_dirty_t *dd,
                                                     gm_draw_cache_t *dc) {
    if (!cmd || !layout || !plan || !RDNA4R.ok) return NO;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;

    const BOOL useDescBuf = gm_v4_dsl_uses_desc_buf(dsl, plan);
    rdna4x_v4_stage_inputs_t vCopy = vIn ? *vIn : (rdna4x_v4_stage_inputs_t){ 0 };
    rdna4x_v4_stage_inputs_t fCopy = fIn ? *fIn : (rdna4x_v4_stage_inputs_t){ 0 };

    if (!gm_v4_emit_set0_writes(cb, dev, cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, dsl, usePush, useDescBuf, plan,
                                vSlots, fSlots, NULL,
                                vIn ? &vCopy : NULL, fIn ? &fCopy : NULL, NULL,
                                vAccelSlots, fAccelSlots, NULL, colorAttViews)) {
        return NO;
    }

    if (plan->push_range_size > 0u && vk->cmd_push_constants) {
        uint8_t pbuf[RDNA4X_V4_MAX_PUSH_BYTES];
        memset(pbuf, 0, sizeof(pbuf));
        BOOL packedAny = NO;

        const rdna4x_v4_stage_plan_t *spV = rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_VERTEX);
        if (spV && vIn && (spV->npush > 0u || spV->has_tail_word || spV->argument_table_size > 0u)) {
            uint8_t *vArg = NULL;
            if (!gm_v4_prepare_stage_arg_spill(cb, dev, plan, spV, &vCopy, &vArg)) return NO;
            if (rdna4x_v4_pack_stage_push(spV, &vCopy, pbuf, sizeof(pbuf),
                                          vArg, spV->argument_table_size) == 0) {
                packedAny = YES;
            }
        }
        const rdna4x_v4_stage_plan_t *spF = rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_FRAGMENT);
        if (spF && fIn && (spF->npush > 0u || spF->has_tail_word || spF->argument_table_size > 0u)) {
            uint8_t *fArg = NULL;
            if (!gm_v4_prepare_stage_arg_spill(cb, dev, plan, spF, &fCopy, &fArg)) return NO;
            if (rdna4x_v4_pack_stage_push(spF, &fCopy, pbuf, sizeof(pbuf),
                                          fArg, spF->argument_table_size) == 0) {
                packedAny = YES;
            }
        }
        if (packedAny) {
            VkShaderStageFlags sf = plan->push_stage_mask
                ? (VkShaderStageFlags)plan->push_stage_mask : VK_SHADER_STAGE_ALL_GRAPHICS;
            uint32_t off = plan->push_range_offset;
            uint32_t sz = plan->push_range_size;
            if (off + sz <= sizeof(pbuf) &&
                (!dc || gm_draw_cache_push_constants_changed(dc, sf, pbuf + off, sz))) {
                vk->cmd_push_constants(cmd, layout, sf, off, sz, pbuf + off);
            }
        }
    }

    if (!useDescBuf &&
        (plan->uses_bindless_heap || atomic_load_explicit(&g_bindlessSetFast, memory_order_acquire) != 0u)) {
        VkDescriptorSet blSet = rdna4_v4_bindless_set();
        if (blSet != VK_NULL_HANDLE) {
            (void)gm_draw_dirty_bind_set1(dd, vk, cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, blSet);
        }
    }
    return YES;
}

GARNET_INTERNAL BOOL gm_v4_bind_render_set0_dirty(RDNA4CommandBuffer *cb, id dev,
                                                  VkCommandBuffer cmd, VkPipelineLayout layout,
                                                  VkDescriptorSetLayout dsl, BOOL usePush,
                                                  const rdna4x_v4_bind_plan_t *plan,
                                                  const gm_stage_slots_t *vSlots,
                                                  const gm_stage_slots_t *fSlots,
                                                  const rdna4x_v4_stage_inputs_t *vIn,
                                                  const rdna4x_v4_stage_inputs_t *fIn,
                                                  const id __unsafe_unretained *vAccelSlots,
                                                  const id __unsafe_unretained *fAccelSlots,
                                                  gm_draw_dirty_t *dd,
                                                  gm_draw_cache_t *dc) {
    return gm_v4_bind_render_set0_dirty_ex(cb, dev, cmd, layout, dsl, usePush, plan,
                                           vSlots, fSlots, vIn, fIn, vAccelSlots, fAccelSlots,
                                           NULL, dd, dc);
}

GARNET_INTERNAL BOOL gm_v4_bind_render_set0(RDNA4CommandBuffer *cb, id dev,
                                            VkCommandBuffer cmd, VkPipelineLayout layout,
                                            VkDescriptorSetLayout dsl, BOOL usePush,
                                            const rdna4x_v4_bind_plan_t *plan,
                                            const gm_stage_slots_t *vSlots,
                                            const gm_stage_slots_t *fSlots,
                                            const rdna4x_v4_stage_inputs_t *vIn,
                                            const rdna4x_v4_stage_inputs_t *fIn,
                                            const id __unsafe_unretained *vAccelSlots,
                                            const id __unsafe_unretained *fAccelSlots) {
    return gm_v4_bind_render_set0_dirty_ex(cb, dev, cmd, layout, dsl, usePush, plan,
                                           vSlots, fSlots, vIn, fIn, vAccelSlots, fAccelSlots,
                                           NULL, NULL, NULL);
}

/* 11-argument Set-0 binder matching untouched native garnet_compute_pipelines.m callers. */
GARNET_INTERNAL BOOL rdna4_v4_bind_set0(RDNA4CommandBuffer *cb, id dev, VkCommandBuffer cmd,
                                        VkPipelineBindPoint bp, VkPipelineLayout layout,
                                        VkDescriptorSetLayout dsl, BOOL pushDesc,
                                        const rdna4x_v4_bind_plan_t *plan,
                                        const RDNA4StageState *vSt, const RDNA4StageState *fSt,
                                        const RDNA4StageState *cSt) {
    if (!cmd || !layout || !plan || !RDNA4R.ok) return NO;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!plan->nset0) return YES;

    RDNA4Buffer *dummy = rdna4_dummy_buffer(dev);
    VkBuffer dummyVk = dummy ? [dummy vkBuffer] : VK_NULL_HANDLE;
    VkWriteDescriptorSet writes[RDNA4X_V4_MAX_SET0];
    VkDescriptorBufferInfo bufInfos[RDNA4X_V4_MAX_SET0];
    VkDescriptorImageInfo imgInfos[RDNA4X_V4_MAX_SET0];
    VkBufferView texelViews[RDNA4X_V4_MAX_SET0];
    uint32_t nw = 0u;

    for (uint32_t i = 0u; i < plan->nset0 && nw < RDNA4X_V4_MAX_SET0; ++i) {
        const rdna4x_v4_set0_binding_t *b = &plan->set0[i];
        const RDNA4StageState *st = (b->slot_stage == RDNA4X_V4_STAGE_VERTEX) ? vSt :
                                    (b->slot_stage == RDNA4X_V4_STAGE_FRAGMENT) ? fSt : cSt;
        const VkDescriptorType ty = (VkDescriptorType)b->vk_type;
        if (ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
            VkBuffer vkb = dummyVk;
            VkDeviceSize off = 0u;
            VkDeviceSize rng = dummy ? (VkDeviceSize)dummy->_len : VK_WHOLE_SIZE;
            if (st && b->slot_index < 31u && ((st->bufMask >> b->slot_index) & 1u)) {
                VkBuffer sb = st->buf[b->slot_index].vkBuf ? st->buf[b->slot_index].vkBuf : st->buf[b->slot_index].buf;
                if (sb != VK_NULL_HANDLE) {
                    const uint64_t vkBase = st->buf[b->slot_index].b
                        ? (uint64_t)[st->buf[b->slot_index].b rdna4VkOffset] : 0ull;
                    const uint64_t mOff = st->buf[b->slot_index].off;
                    const uint64_t len = st->buf[b->slot_index].len;
                    const uint64_t maxR = (ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)
                        ? (RDNA4R.lim.maxUniformBufferRange ?: 0ull)
                        : (RDNA4R.lim.maxStorageBufferRange ?: 0ull);
                    /* Legacy Set-0 binder has no residual push-constant channel: keep exact
                     * vkBase + mOff for valid in-bounds buffers and route empty/OOB to dummyVk. */
                    if (len > 0ull && mOff < len && mOff <= UINT64_MAX - vkBase) {
                        uint64_t rem = len - mOff;
                        if (maxR > 0ull && rem > maxR) rem = maxR;
                        vkb = sb;
                        off = (VkDeviceSize)(vkBase + mOff);
                        rng = rem ? (VkDeviceSize)rem : VK_WHOLE_SIZE;
                    }
                }
            }
            if (vkb == VK_NULL_HANDLE) {
                return gm_v4_stage_desc_oom(cb, @"buffer");
            }
            bufInfos[nw] = (VkDescriptorBufferInfo){ .buffer = vkb, .offset = off, .range = rng };
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstBinding = b->binding,
                .descriptorCount = 1u,
                .descriptorType = ty,
                .pBufferInfo = &bufInfos[nw],
            };
            nw++;
        } else if (ty == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                   ty == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
                   ty == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) {
            RDNA4Texture *tex = (st && b->slot_index < 128u) ? st->tex[b->slot_index] : nil;
            if (!tex || tex->_view == VK_NULL_HANDLE) {
                tex = (ty == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
                    ? rdna4_dummy_texture_write(dev) : rdna4_dummy_texture_read(dev);
            }
            if (!tex || tex->_view == VK_NULL_HANDLE) {
                return gm_v4_stage_desc_oom(cb, @"texture view");
            }
            VkImageLayout lay = (ty == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
                ? VK_IMAGE_LAYOUT_GENERAL : rdna4_use_layout(tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            imgInfos[nw] = (VkDescriptorImageInfo){ .imageView = tex->_view, .imageLayout = lay };
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstBinding = b->binding,
                .descriptorCount = 1u,
                .descriptorType = ty,
                .pImageInfo = &imgInfos[nw],
            };
            nw++;
        } else if (ty == VK_DESCRIPTOR_TYPE_SAMPLER) {
            RDNA4SamplerState *smp = (st && b->slot_index < 16u) ? st->smp[b->slot_index] : nil;
            if (!smp || [smp vkSampler] == VK_NULL_HANDLE) smp = rdna4_dummy_sampler(dev);
            if (!smp || [smp vkSampler] == VK_NULL_HANDLE) {
                return gm_v4_stage_desc_oom(cb, @"sampler");
            }
            imgInfos[nw] = (VkDescriptorImageInfo){ .sampler = [smp vkSampler] };
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstBinding = b->binding,
                .descriptorCount = 1u,
                .descriptorType = ty,
                .pImageInfo = &imgInfos[nw],
            };
            nw++;
        } else if (ty == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
            RDNA4Texture *tex = (st && b->slot_index < 128u) ? st->tex[b->slot_index] : nil;
            if (!tex || tex->_view == VK_NULL_HANDLE) tex = rdna4_dummy_texture_read(dev);
            RDNA4SamplerState *smp = (st && b->slot_index < 16u) ? st->smp[b->slot_index] : nil;
            if (!smp || [smp vkSampler] == VK_NULL_HANDLE) smp = rdna4_dummy_sampler(dev);
            if (!tex || tex->_view == VK_NULL_HANDLE || !smp || [smp vkSampler] == VK_NULL_HANDLE) {
                return gm_v4_stage_desc_oom(cb, @"combined image sampler");
            }
            imgInfos[nw] = (VkDescriptorImageInfo){
                .sampler = [smp vkSampler],
                .imageView = tex->_view,
                .imageLayout = rdna4_use_layout(tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL),
            };
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstBinding = b->binding,
                .descriptorCount = 1u,
                .descriptorType = ty,
                .pImageInfo = &imgInfos[nw],
            };
            nw++;
        } else if (ty == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER ||
                   ty == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) {
            RDNA4Texture *tex = (st && b->slot_index < 128u) ? st->tex[b->slot_index] : nil;
            VkBufferView bv = tex ? [tex rdna4TexelView] : VK_NULL_HANDLE;
            if (bv == VK_NULL_HANDLE) bv = rdna4_dummy_null_texel(dev, NULL, NULL);
            if (bv == VK_NULL_HANDLE) {
                return gm_v4_stage_desc_oom(cb, @"texel buffer view");
            }
            texelViews[nw] = bv;
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstBinding = b->binding,
                .descriptorCount = 1u,
                .descriptorType = ty,
                .pTexelBufferView = &texelViews[nw],
            };
            nw++;
        } else if (ty == VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR) {
            /* RDNA4StageState carries no AS slots; return NO so callers fall back to validated AS binding. */
            return NO;
        }
    }

    if (bp == VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR && cb) [cb rdna4MarkIndirectArgbufOrRT];
    if (nw == 0u) return YES;
    if (pushDesc && vk->cmd_push_descriptor_set) {
        vk->cmd_push_descriptor_set(cmd, bp, layout, 0u, nw, writes);
    } else if (cb != nil && dsl != VK_NULL_HANDLE && vk->update_descriptor_sets && vk->cmd_bind_descriptor_sets) {
        VkDescriptorSet ds = [cb rdna4AllocSet:dsl];
        if (ds == VK_NULL_HANDLE) return NO;
        for (uint32_t k = 0u; k < nw; ++k) writes[k].dstSet = ds;
        vk->update_descriptor_sets(RDNA4R.dev, nw, writes, 0u, NULL);
        vk->cmd_bind_descriptor_sets(cmd, bp, layout, 0u, 1u, &ds, 0u, NULL);
    }
    return YES;
}

GARNET_INTERNAL BOOL rdna4_stage_dsl(const void *refl, uint32_t set, VkShaderStageFlags stage,
                                     NSDictionary *meta, VkDescriptorSetLayout *dslOut,
                                     void *pbOut, uint32_t *npbOut,
                                     NSMutableArray *ownedSamplers, NSError **err) {
    (void)ownedSamplers;
    if (dslOut) *dslOut = VK_NULL_HANDLE;
    if (pbOut) *(void **)pbOut = NULL;
    if (npbOut) *npbOut = 0u;
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_descriptor_set_layout) {
        if (err) *err = rdna4_err(85, @"RADV device unavailable for stage descriptor set layout");
        return NO;
    }

    const RDNA4sRefl *r = (const RDNA4sRefl *)refl;
    VkDescriptorSetLayoutBinding *bnd = NULL;
    RDNA4PB *pb = NULL;
    uint32_t nb = 0u;
    if (r && set < 4u) {
        for (uint32_t i = 0u; i < RDNA4S_MAXBIND; ++i) {
            if (r->bind[set][i].used) nb++;
        }
        if (nb > 0u) {
            bnd = (VkDescriptorSetLayoutBinding *)calloc(nb, sizeof(*bnd));
            pb = (RDNA4PB *)calloc(nb, sizeof(*pb));
            if (!bnd || !pb) {
                free(bnd);
                free(pb);
                if (err) *err = rdna4_err(85, @"out of memory allocating stage descriptor bindings");
                return NO;
            }
            uint32_t k = 0u;
            for (uint32_t i = 0u; i < RDNA4S_MAXBIND; ++i) {
                const RDNA4sBind *sb = &r->bind[set][i];
                if (!sb->used) continue;
                const uint32_t cnt = sb->count ? sb->count : 1u;
                bnd[k] = (VkDescriptorSetLayoutBinding){
                    .binding = i,
                    .descriptorType = sb->type,
                    .descriptorCount = cnt,
                    .stageFlags = stage,
                };
                pb[k].binding = i;
                pb[k].type = sb->type;
                pb[k].count = cnt;
                k++;
            }
            NSArray *bindingMeta = [meta isKindOfClass:[NSDictionary class]] ? meta[@"bindings"] : nil;
            if ([bindingMeta isKindOfClass:[NSArray class]]) {
                for (id entry in bindingMeta) {
                    if (![entry isKindOfClass:[NSDictionary class]]) continue;
                    NSDictionary *bd = (NSDictionary *)entry;
                    NSString *kind = [bd[@"kind"] isKindOfClass:[NSString class]] ? bd[@"kind"] : nil;
                    NSDictionary *desc = [bd[@"descriptor"] isKindOfClass:[NSDictionary class]] ? bd[@"descriptor"] : nil;
                    if (!kind || !desc) continue;
                    uint32_t dset = desc[@"set"] ? [desc[@"set"] unsignedIntValue] : set;
                    if (dset != set) continue;
                    uint32_t dbind = [desc[@"binding"] unsignedIntValue];
                    for (uint32_t j = 0u; j < nb; ++j) {
                        if (pb[j].binding != dbind) continue;
                        if ([kind isEqualToString:@"BufferAddressTable"]) {
                            pb[j].addressTable = 1u;
                        } else if ([kind isEqualToString:@"StageResourceMetadata"] ||
                                   [kind isEqualToString:@"SamplerCoordinateFlags"]) {
                            pb[j].stageResourceMetadata = 1u;
                        }
                    }
                }
            }
        }
    }

    VkDescriptorSetLayoutCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = nb,
        .pBindings = bnd,
    };
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkResult vr = RDNA4R.coreDev.vk.create_descriptor_set_layout(RDNA4R.dev, &ci, NULL, &dsl);
    free(bnd);
    if (vr != VK_SUCCESS) {
        free(pb);
        if (err) *err = rdna4_err(85, [NSString stringWithFormat:@"vkCreateDescriptorSetLayout(stage) = %d", vr]);
        return NO;
    }
    if (dslOut) *dslOut = dsl;
    if (pbOut) *(RDNA4PB **)pbOut = pb;
    else free(pb);
    if (npbOut) *npbOut = nb;
    return YES;
}

GARNET_INTERNAL void rdna4_stage_set_buf(gm_stage_slots_t *st, uint32_t idx,
                                         RDNA4Buffer *buf, uint64_t off) {
    if (!st || idx >= GM_STAGE_MAX_BUFS) return;
    if (!buf) {
        memset(&st->bufs[idx], 0, sizeof(st->bufs[idx]));
        st->buf_mask &= ~(1u << idx);
        return;
    }
    gm_buf_slot_t *s = &st->bufs[idx];
    s->buf_id = (uintptr_t)(__bridge void *)buf;
    s->vk_buf = [buf vkBuffer];
    s->gpu_va = [buf rdna4InternalGpuAddress];
    s->vk_offset = (uint64_t)[buf rdna4VkOffset];
    s->offset = off;
    s->length = (uint64_t)buf->_len;
    s->backing_gen = [buf rdna4BackingGen];
    s->managed = buf->_hasManaged ? &buf->_managed : NULL;
    s->read_only = buf->_hostReadOnly ? true : false;
    s->writable_hint = true;
    st->buf_mask |= (1u << idx);
}

GARNET_INTERNAL rdna4_as_storage rdna4_argument_scan_storage(MTLStorageMode sm) {
    switch (sm) {
    case MTLStorageModeShared:     return RDNA4_AS_STORAGE_SHARED;
    case MTLStorageModeManaged:    return RDNA4_AS_STORAGE_MANAGED;
    case MTLStorageModePrivate:    return RDNA4_AS_STORAGE_PRIVATE;
    case MTLStorageModeMemoryless: return RDNA4_AS_STORAGE_MEMORYLESS;
    default:                       return RDNA4_AS_STORAGE_UNKNOWN;
    }
}

GARNET_INTERNAL const char *rdna4_argument_scan_status_name(rdna4_as_status st) {
    switch (st) {
    case RDNA4_AS_OK:            return "ok";
    case RDNA4_AS_INVALID:       return "invalid";
    case RDNA4_AS_CAPACITY:      return "capacity";
    case RDNA4_AS_OVERFLOW:      return "overflow";
    case RDNA4_AS_NOT_FINALIZED: return "not_finalized";
    default:                     return "error";
    }
}

GARNET_INTERNAL BOOL rdna4_argument_scan_writable(NSSet *writable, id res) {
    return (writable && res && [writable containsObject:res]) ? YES : NO;
}

GARNET_INTERNAL void rdna4_argument_scan_prepared_destroy(RDNA4ArgumentScanPrepared *scan) {
    if (!scan) return;
    for (size_t i = 0; i < scan->count; ++i) {
        free(scan->stages[i].works);
    }
    free(scan->stages);
    memset(scan, 0, sizeof(*scan));
}

typedef struct {
    uint32_t value[RDNA4_AS_ROOTS];
    size_t count;
    uint64_t dynamicMask;
} RDNA4ArgumentScanRoots;

static BOOL rdna4_argument_scan_root_add(RDNA4ArgumentScanRoots *roots,
                                         uint64_t value,
                                         NSError **error) {
    if (value >= RDNA4_AS_ROOTS) {
        if (error) {
            *error = rdna4_err(49, [NSString stringWithFormat:@"argument scan root %llu is outside 0..%u",
                                    (unsigned long long)value, RDNA4_AS_ROOTS - 1u]);
        }
        return NO;
    }
    for (size_t i = 0; i < roots->count; ++i) {
        if (roots->value[i] == (uint32_t)value) return YES;
    }
    roots->value[roots->count++] = (uint32_t)value;
    return YES;
}

static void rdna4_argument_scan_field_add(NSMutableData *fields,
                                          uint32_t root, uint32_t kind,
                                          uint64_t offset, uint64_t count,
                                          uint64_t stride, uint32_t known) {
    rdna4_argument_scan_reflection_field field = {
        .root = root,
        .kind = kind,
        .count_known = known,
        .writable = 1,
        .field_offset = offset,
        .count = count,
        .stride = stride ? stride : RDNA4_AS_TOKEN_BYTES,
    };
    [fields appendBytes:&field length:sizeof(field)];
}

static BOOL rdna4_argument_scan_optional_u64(id value, uint64_t *out) {
    return value && value != [NSNull null] && rdna4_number_u64((__bridge CFTypeRef)value, out);
}

static BOOL rdna4_argument_scan_optional_stride(id descriptor, id source, uint64_t *stride) {
    uint64_t candidate = 0;
    BOOL present = NO;
    if ([descriptor isKindOfClass:[NSDictionary class]]) {
        present = rdna4_argument_scan_optional_u64(
            descriptor[@"array_stride"] ?: descriptor[@"element_stride"] ?: descriptor[@"stride"],
            &candidate);
    }
    if (!present && [source isKindOfClass:[NSDictionary class]]) {
        present = rdna4_argument_scan_optional_u64(
            source[@"array_stride"] ?: source[@"element_stride"] ?: source[@"record_stride"] ?: source[@"stride"],
            &candidate);
    }
    if (!present) return YES;
    if (candidate < RDNA4_AS_TOKEN_BYTES || (candidate % RDNA4_AS_TOKEN_BYTES) != 0u) return NO;
    *stride = candidate;
    return YES;
}

static BOOL rdna4_argument_scan_collect_metadata(NSDictionary *metadata,
                                                 NSMutableData *fields,
                                                 RDNA4ArgumentScanRoots *roots,
                                                 BOOL includeFields,
                                                 NSError **error) {
    if (!metadata) return YES;
    if (![metadata isKindOfClass:[NSDictionary class]]) {
        if (error) *error = rdna4_err(49, @"argument scan metadata is not an object");
        return NO;
    }
    id bindings = metadata[@"bindings"];
    if (bindings && ![bindings isKindOfClass:[NSArray class]]) {
        if (error) *error = rdna4_err(49, @"argument scan bindings are not an array");
        return NO;
    }
    id declaredRoots = metadata[@"argument_buffer_roots"];
    if (declaredRoots) {
        uint64_t version = 0, previous = 0;
        if (![declaredRoots isKindOfClass:[NSArray class]] ||
            !rdna4_number_u64((__bridge CFTypeRef)metadata[@"trimmed_from_reflection_version"], &version) ||
            version != 66) {
            if (error) *error = rdna4_err(49, @"invalid declared argument-buffer roots");
            return NO;
        }
        BOOL first = YES;
        for (id value in declaredRoots) {
            uint64_t root = 0;
            BOOL matched = NO;
            if (!rdna4_number_u64((__bridge CFTypeRef)value, &root) ||
                root >= RDNA4_AS_ROOTS || (!first && root <= previous)) {
                if (error) *error = rdna4_err(49, @"invalid declared argument-buffer root index");
                return NO;
            }
            for (id row in bindings) {
                uint64_t index = 0, param = 0, set = 0, binding = 0, count = 0;
                if (![row isKindOfClass:[NSDictionary class]] ||
                    ![row[@"descriptor"] isKindOfClass:[NSDictionary class]]) continue;
                id descriptor = row[@"descriptor"];
                matched |= [row[@"kind"] isEqual:@"Buffer"] &&
                    rdna4_number_u64((__bridge CFTypeRef)row[@"metal_index"], &index) && index == root &&
                    rdna4_number_u64((__bridge CFTypeRef)row[@"param_index"], &param) &&
                    rdna4_number_u64((__bridge CFTypeRef)descriptor[@"set"], &set) && set == 0 &&
                    rdna4_number_u64((__bridge CFTypeRef)descriptor[@"binding"], &binding) && binding == root &&
                    rdna4_number_u64((__bridge CFTypeRef)descriptor[@"count"], &count) && count == 1;
            }
            if (!matched || !rdna4_argument_scan_root_add(roots, root, error)) {
                if (error) *error = rdna4_err(49, @"declared argument-buffer root has no matching buffer");
                return NO;
            }
            first = NO;
            previous = root;
        }
    }
    for (id binding in bindings) {
        if (![binding isKindOfClass:[NSDictionary class]]) {
            if (error) *error = rdna4_err(49, @"argument scan contains a non-object binding");
            return NO;
        }
        NSString *bindingKind = binding[@"kind"];
        if (![bindingKind isKindOfClass:[NSString class]]) continue;
        uint32_t kind = RDNA4_AS_KIND_UNKNOWN;
        if ([bindingKind isEqual:@"EmbeddedArgBufferTexture"])
            kind = RDNA4_AS_KIND_TEXTURE;
        else if ([bindingKind isEqual:@"EmbeddedArgBufferSampler"])
            kind = RDNA4_AS_KIND_SAMPLER;
        else if ([bindingKind isEqual:@"EmbeddedArgBufferBuffer"])
            kind = RDNA4_AS_KIND_BUFFER;
        else
            continue;

        id source = binding[@"embedded_source"];
        uint64_t root = 0, offset = 0;
        if (![source isKindOfClass:[NSDictionary class]] ||
            !rdna4_number_u64((__bridge CFTypeRef)source[@"buffer_index"], &root) ||
            !rdna4_argument_scan_root_add(roots, root, error)) {
            if (error) {
                *error = rdna4_err(49, [NSString stringWithFormat:@"%@ has no valid argument-buffer root",
                                        bindingKind]);
            }
            return NO;
        }
        BOOL validOffset = rdna4_number_u64((__bridge CFTypeRef)source[@"field_offset"], &offset) &&
                           !(offset & (RDNA4_AS_TOKEN_BYTES - 1u));
        if (!includeFields) continue;

        id descriptor = binding[@"descriptor"];
        uint64_t count = 0, stride = RDNA4_AS_TOKEN_BYTES;
        BOOL countKnown = NO;
        if (kind == RDNA4_AS_KIND_BUFFER &&
            (![descriptor isKindOfClass:[NSDictionary class]] ||
             !rdna4_number_u64((__bridge CFTypeRef)descriptor[@"count"], &count))) {
            count = 1;
            countKnown = YES;
        } else if ([descriptor isKindOfClass:[NSDictionary class]] &&
                   rdna4_number_u64((__bridge CFTypeRef)descriptor[@"count"], &count) && count) {
            countKnown = YES;
        }
        if (!rdna4_argument_scan_optional_stride(descriptor, source, &stride)) countKnown = NO;
        if (validOffset && countKnown) {
            rdna4_argument_scan_field_add(fields, (uint32_t)root, kind, offset, count, stride, 1);
        } else {
            rdna4_argument_scan_field_add(fields, (uint32_t)root, kind, 0, 0, stride, 0);
        }
    }

    id reflectedFields = metadata[@"argument_buffer_fields"];
    if (reflectedFields && ![reflectedFields isKindOfClass:[NSArray class]]) {
        if (error) *error = rdna4_err(49, @"argument_buffer_fields is not an array");
        return NO;
    }
    for (id row in reflectedFields) {
        uint64_t root = 0, offset = 0;
        if (![row isKindOfClass:[NSDictionary class]] ||
            !rdna4_number_u64((__bridge CFTypeRef)row[@"buffer_index"], &root) ||
            !rdna4_argument_scan_root_add(roots, root, error)) {
            if (error) *error = rdna4_err(49, @"argument_buffer_fields contains an invalid root");
            return NO;
        }
        if (!includeFields) continue;
        id resourceBufferIndex = row[@"resource_buffer_index"];
        uint64_t resourceBuffer = 0;
        BOOL bufferField = resourceBufferIndex && resourceBufferIndex != [NSNull null] &&
                           rdna4_number_u64((__bridge CFTypeRef)resourceBufferIndex, &resourceBuffer);
        (void)resourceBuffer;
        if (!bufferField) continue;
        id countValue = row[@"array_count"] ?: row[@"element_count"];
        id strideValue = row[@"array_stride"] ?: row[@"element_stride"] ?:
                         row[@"record_stride"] ?: row[@"stride"];
        uint64_t count = 1, stride = RDNA4_AS_TOKEN_BYTES;
        BOOL countKnown = YES;
        if (countValue && (!rdna4_argument_scan_optional_u64(countValue, &count) || !count))
            countKnown = NO;
        if (strideValue && (!rdna4_argument_scan_optional_u64(strideValue, &stride) ||
                            stride < RDNA4_AS_TOKEN_BYTES || (stride % RDNA4_AS_TOKEN_BYTES) != 0u))
            countKnown = NO;
        if (rdna4_number_u64((__bridge CFTypeRef)row[@"field_offset"], &offset) &&
            !(offset & (RDNA4_AS_TOKEN_BYTES - 1u)) && countKnown) {
            rdna4_argument_scan_field_add(fields, (uint32_t)root, RDNA4_AS_KIND_BUFFER,
                                          offset, count, stride, 1);
        } else {
            rdna4_argument_scan_field_add(fields, (uint32_t)root, RDNA4_AS_KIND_UNKNOWN,
                                          0, 0, stride, 0);
        }
    }

    id table = metadata[@"argument_resource_tables"];
    if (table && ![table isKindOfClass:[NSDictionary class]]) {
        if (error) *error = rdna4_err(49, @"argument_resource_tables is not an object");
        return NO;
    }
    id tableRoots = [table isKindOfClass:[NSDictionary class]] ? table[@"roots"] : nil;
    if (tableRoots && ![tableRoots isKindOfClass:[NSArray class]]) {
        if (error) *error = rdna4_err(49, @"argument_resource_tables.roots is not an array");
        return NO;
    }
    for (id row in tableRoots) {
        uint64_t root = 0;
        if (![row isKindOfClass:[NSDictionary class]] ||
            !rdna4_number_u64((__bridge CFTypeRef)row[@"buffer_index"], &root) ||
            !rdna4_argument_scan_root_add(roots, root, error)) {
            if (error) *error = rdna4_err(49, @"argument_resource_tables contains an invalid root");
            return NO;
        }
        roots->dynamicMask |= UINT64_C(1) << (uint32_t)root;
    }
    return YES;
}

GARNET_INTERNAL BOOL rdna4_argument_scan_plan_build(rdna4_argument_scan_reflection_plan *out,
                                                    NSDictionary *pre, NSDictionary *meta,
                                                    const char *stageLabel, NSError **err) {
    if (!out) {
        if (err) *err = rdna4_err(49, @"null argument scan plan output");
        return NO;
    }
    memset(out, 0, sizeof(*out));
    NSMutableData *fields = [NSMutableData data];
    RDNA4ArgumentScanRoots roots = { 0 };
    if (!rdna4_argument_scan_collect_metadata(pre, fields, &roots, YES, err) ||
        !rdna4_argument_scan_collect_metadata(meta, fields, &roots, NO, err)) {
        return NO;
    }
    for (uint32_t root = 0; root < RDNA4_AS_ROOTS; ++root) {
        if (roots.dynamicMask & (UINT64_C(1) << root)) {
            rdna4_argument_scan_field_add(fields, root, RDNA4_AS_KIND_UNKNOWN,
                                          0, 0, RDNA4_AS_TOKEN_BYTES, 0);
        }
    }
    size_t fieldCount = fields.length / sizeof(rdna4_argument_scan_reflection_field);
    if (fieldCount * sizeof(rdna4_argument_scan_reflection_field) != fields.length) {
        if (err) *err = rdna4_err(49, @"argument scan field storage is misaligned");
        return NO;
    }
    rdna4_as_status st = rdna4_argument_scan_reflection_plan_build(
        out, fields.length ? fields.bytes : NULL, fieldCount,
        roots.count ? roots.value : NULL, roots.count);
    if (st != RDNA4_AS_OK) {
        if (err) {
            *err = rdna4_err(49, [NSString stringWithFormat:@"%s argument scan plan: %s",
                                  stageLabel ? stageLabel : "stage",
                                  rdna4_argument_scan_status_name(st)]);
        }
        return NO;
    }
    return YES;
}

GARNET_INTERNAL BOOL rdna4_argument_scan_prepare(RDNA4ArgumentScanPrepared *out,
                                                 const RDNA4StageState *const *stages,
                                                 size_t stageCount, NSSet *writable,
                                                 id dev, NSString **why) {
    (void)dev;
    if (!out) {
        if (why) *why = @"null argument scan output";
        return NO;
    }
    memset(out, 0, sizeof(*out));
    if (!stages || !stageCount) return YES;

    out->stages = (RDNA4ArgumentScanStage *)calloc(stageCount, sizeof(*out->stages));
    if (!out->stages) {
        if (why) *why = @"out of memory allocating argument scan stages";
        return NO;
    }

    for (size_t si = 0; si < stageCount; ++si) {
        const RDNA4StageState *s = stages[si];
        if (!s) continue;
        RDNA4ArgumentScanStage *dst = &out->stages[out->count];
        dst->state = s;
        dst->works = NULL;
        dst->count = 0u;
        if (s->scanPlan && s->scanPlan->plan.finalized && s->scanPlan->plan.count > 0u) {
            rdna4_as_bound roots[RDNA4_AS_ROOTS];
            memset(roots, 0, sizeof(roots));
            for (uint32_t r = 0u; r < RDNA4_AS_ROOTS; ++r) {
                RDNA4Buffer *b = s->buf[r].b;
                if (!b) continue;
                roots[r].present = true;
                roots[r].mapped = ([b contents] != NULL);
                roots[r].writable = rdna4_argument_scan_writable(writable, b) ? true : false;
                roots[r].storage = (uint8_t)rdna4_argument_scan_storage([b storageMode]);
                roots[r].length = (uint64_t)[b length];
                roots[r].binding_offset = s->buf[r].off;
            }
            size_t cap = s->scanPlan->plan.count * 2u;
            if (cap < 16u) cap = 16u;
            rdna4_as_work *works = (rdna4_as_work *)calloc(cap, sizeof(*works));
            if (!works) {
                rdna4_argument_scan_prepared_destroy(out);
                if (why) *why = @"out of memory allocating argument scan work items";
                return NO;
            }
            size_t wc = 0u;
            rdna4_as_work_stats mstats;
            memset(&mstats, 0, sizeof(mstats));
            rdna4_as_status st = rdna4_argument_scan_reflection_plan_materialize(
                s->scanPlan, roots, NULL, 0u, works, cap, &wc, &mstats);
            if (st != RDNA4_AS_OK) {
                free(works);
                rdna4_argument_scan_prepared_destroy(out);
                if (why) *why = [NSString stringWithFormat:@"argument scan materialize failed: %s",
                                 rdna4_argument_scan_status_name(st)];
                return NO;
            }
            dst->works = works;
            dst->count = wc;
        }
        out->count++;
    }
    return YES;
}

GARNET_INTERNAL NSArray *rdna4nc_stage_arguments(id reflection, unsigned stage) {
    if (!reflection) return nil;
    if (stage == RDNA4NC_VERTEX)   return rdna4x_prop(reflection, "vertexArguments");
    if (stage == RDNA4NC_FRAGMENT) return rdna4x_prop(reflection, "fragmentArguments");
    return rdna4x_prop(reflection, "arguments");
}

GARNET_INTERNAL void rdna4_each_tex(const void *pb, uint32_t npb, const RDNA4StageState *st, id dev,
                                    void (^cb)(RDNA4Texture *, VkImageLayout, BOOL)) {
    (void)pb; (void)npb; (void)dev;
    if (!st || !cb) return;
    for (uint32_t i = 0u; i < 128u; ++i) {
        uint64_t bit = (i < 64u) ? ((st->texMaskLo >> i) & 1ull) : ((st->texMaskHi >> (i - 64u)) & 1ull);
        if (!bit) continue;
        RDNA4Texture *t = st->tex[i];
        if (!t) continue;
        BOOL writable = rdna4_texture_shader_writable(t);
        VkImageLayout lay = writable ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        cb(t, lay, writable);
    }
}

GARNET_INTERNAL void rdna4_argument_stage_resources(NSMutableSet *resources, NSMutableSet *writable,
                                                    const void *pb, uint32_t npb,
                                                    const RDNA4StageState *st, id extra) {
    (void)pb; (void)npb;
    if (!st) return;
    for (uint32_t i = 0u; i < 31u; ++i) {
        if (!((st->bufMask >> i) & 1u)) continue;
        RDNA4Buffer *b = st->buf[i].b;
        if (b && resources) [resources addObject:b];
        if (b && writable && !b->_hostReadOnly) [writable addObject:b];
    }
    for (uint32_t i = 0u; i < 128u; ++i) {
        uint64_t bit = (i < 64u) ? ((st->texMaskLo >> i) & 1ull) : ((st->texMaskHi >> (i - 64u)) & 1ull);
        if (!bit) continue;
        RDNA4Texture *t = st->tex[i];
        if (t && resources) [resources addObject:t];
        if (t && writable && rdna4_texture_shader_writable(t)) [writable addObject:t];
    }
    if ([extra isKindOfClass:NSSet.class] && resources) [resources unionSet:(NSSet *)extra];
}
