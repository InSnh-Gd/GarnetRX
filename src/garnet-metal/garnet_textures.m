/*
 * garnet_textures.m - Production RDNA4Texture ObjC ABI shell over core/gm_texture_format,
 * core/gm_surface_display, and core/gm_memory_pool.
 * Supports 1D/2D/3D/Cube/Array/MS/TextureBuffer textures, depth/stencil/color/storage usages,
 * heap-backed textures, coherent multi-plane IOSurface textures (WindowServer OPTIMAL VRAM,
 * zero-copy host-pointer linear import, and staged initial pixel upload), buffer-backed
 * textures, texture views with swizzles, Set-1 bindless slot writes, and CPU replaceRegion:/getBytes:.
 */
#include "garnet_metal_internal.h"
#include "garnet_resources_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_async_compute.h"
#include "garnet_managed_dirty.h"
#include "garnet_fsr3_metal.h"
#include "garnet_swizzle.h"
#include "core/gm_ioaccel_vram_cache.h"
#include <IOSurface/IOSurface.h>
#include <string.h>

GARNET_INTERNAL_EXTERN BOOL rdna4_vs_cache_has_iosurface(uint32_t iosId);
GARNET_INTERNAL_EXTERN BOOL rdna4_ioaccel_linear_storage_supported(VkFormat vkFmt);

@interface GarnetSurfaceUpload : NSObject {
@public
    RDNA4Buffer *buffer;
    uint32_t seed;
    BOOL valid;
}
@end
@implementation GarnetSurfaceUpload
@end

@interface RDNA4Texture () {
@public
    BOOL _linearSubmitted;
    BOOL _bufCopyInitialDirty;
    _Atomic bool _iosInitialDirty;
    GarnetSurfaceUpload *_idleUpload;
    GarnetSurfaceUpload *_encodedUpload;
    uint32_t _bufSyncedGen;
    _Atomic uint64_t _bufLastUploadCbId;
    id _ioAccelAnchor;
    BOOL _ioAccelVramCached;
    uint64_t _ioAccelSyncedWriteGen;
    NSMutableDictionary<NSNumber *, NSNumber *> *_lvV4Slots;
}
- (instancetype)initGarnetStandinWithDevice:(id)dev;
- (instancetype)initGarnetStandinWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d
                                  iosurface:(IOSurfaceRef)iosurface plane:(NSUInteger)plane;
- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d
                          heap:(RDNA4Heap *)heap allowHIC:(BOOL)allowHIC
                      skipZero:(BOOL)skipZero error:(NSError **)err;
@end

static NSMapTable<NSNumber *, RDNA4Texture *> *g_v4Textures = nil;
static gm_fast_mutex_t g_texRegMu = GM_FAST_MUTEX_STATIC_INIT(GM_LOCK_RANK_CACHE, "tex_reg_mu");

static PFN_vkCreateBufferView g_vkCreateBufferView = NULL;
static PFN_vkDestroyBufferView g_vkDestroyBufferView = NULL;
static pthread_once_t g_bufViewOnce = PTHREAD_ONCE_INIT;

static void gm_resolve_bufview_procs(void) {
    if (!RDNA4R.ok || !vkGetDeviceProcAddr) return;
    g_vkCreateBufferView = (PFN_vkCreateBufferView)vkGetDeviceProcAddr(RDNA4R.dev, "vkCreateBufferView");
    g_vkDestroyBufferView = (PFN_vkDestroyBufferView)vkGetDeviceProcAddr(RDNA4R.dev, "vkDestroyBufferView");
}

static VkImageViewType gm_mtl_to_vk_view_type(MTLTextureType tt) {
    switch (tt) {
    case MTLTextureType1D:                 return VK_IMAGE_VIEW_TYPE_1D;
    case MTLTextureType1DArray:            return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    case MTLTextureType2DArray:            return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case MTLTextureType2DMultisampleArray: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case MTLTextureTypeCube:               return VK_IMAGE_VIEW_TYPE_CUBE;
    case MTLTextureTypeCubeArray:          return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    case MTLTextureType3D:                 return VK_IMAGE_VIEW_TYPE_3D;
    default:                               return VK_IMAGE_VIEW_TYPE_2D;
    }
}

static VkComponentSwizzle gm_mtl_swizzle_ch(MTLTextureSwizzle s) {
    switch (s) {
    case MTLTextureSwizzleZero:  return VK_COMPONENT_SWIZZLE_ZERO;
    case MTLTextureSwizzleOne:   return VK_COMPONENT_SWIZZLE_ONE;
    case MTLTextureSwizzleRed:   return VK_COMPONENT_SWIZZLE_R;
    case MTLTextureSwizzleGreen: return VK_COMPONENT_SWIZZLE_G;
    case MTLTextureSwizzleBlue:  return VK_COMPONENT_SWIZZLE_B;
    case MTLTextureSwizzleAlpha: return VK_COMPONENT_SWIZZLE_A;
    default:                     return VK_COMPONENT_SWIZZLE_IDENTITY;
    }
}

static uint32_t gm_pack_swizzle(MTLTextureSwizzleChannels swz) {
    return ((uint32_t)swz.red) | ((uint32_t)swz.green << 8) |
           ((uint32_t)swz.blue << 16) | ((uint32_t)swz.alpha << 24);
}

static RDNA4Fmt g_fmtBridge[128];
static uint32_t g_fmtBridgeCount = 0u;
static gm_fast_mutex_t g_fmtBridgeMu = GM_FAST_MUTEX_STATIC_INIT(GM_LOCK_RANK_POOL, "fmt_bridge_mu");

static const RDNA4Fmt *gm_fmt_bridge(const gm_fmt_info_t *info) {
    if (!info) return NULL;
    gm_fast_mutex_lock(&g_fmtBridgeMu);
    for (uint32_t i = 0u; i < g_fmtBridgeCount; ++i) {
        if (g_fmtBridge[i].mtl == info->mtl_fmt && g_fmtBridge[i].vk == info->vk_fmt) {
            const RDNA4Fmt *res = &g_fmtBridge[i];
            gm_fast_mutex_unlock(&g_fmtBridgeMu);
            return res;
        }
    }
    const RDNA4Fmt *res = NULL;
    if (g_fmtBridgeCount < 128u) {
        RDNA4Fmt *dst = &g_fmtBridge[g_fmtBridgeCount++];
        memset(dst, 0, sizeof(*dst));
        dst->mtl = info->mtl_fmt;
        dst->vk = info->vk_fmt;
        dst->srgb = info->srgb_partner;
        dst->storageVk = info->storage_vk_fmt;
        dst->bpp = info->bytes_per_block;
        dst->blockDim = info->block_dim;
        dst->channels = info->channels;
        dst->flags = (info->mtl_fmt == GM_PF_A8Unorm && info->vk_fmt == VK_FORMAT_R8_UNORM ? RDNA4F_A8 : 0u) |
                     (info->kind == GM_FMT_KIND_BC ? RDNA4F_BC : 0u);
        dst->viewAspect = info->view_aspect;
        dst->barrierAspect = info->barrier_aspect;
        dst->copyAspect = info->copy_aspect;
        res = dst;
    }
    gm_fast_mutex_unlock(&g_fmtBridgeMu);
    return res;
}

GARNET_INTERNAL const RDNA4Fmt *rdna4_fmt(NSUInteger pf) {
    return gm_fmt_bridge(gm_fmt_lookup((uint32_t)pf));
}

static const RDNA4Fmt *gm_fmt_for_desc(MTLTextureDescriptor *d) {
    /* Sampled A8 atlases share their storage with R8 views. Native A8 can store alpha directly. */
    const BOOL nativeA8 = RDNA4R.ok && RDNA4R.a8UnormNative &&
        (d.usage & MTLTextureUsageShaderWrite) && !(d.usage & MTLTextureUsageRenderTarget);
    return gm_fmt_bridge(gm_fmt_image_lookup((uint32_t)d.pixelFormat,
        nativeA8, (d.usage & MTLTextureUsagePixelFormatView) != 0u));
}

GARNET_INTERNAL const RDNA4Fmt *rdna4_fmt_ds(NSUInteger pf) {
    return gm_fmt_is_depth_stencil((uint32_t)pf) ? rdna4_fmt(pf) : NULL;
}

GARNET_INTERNAL VkFormatFeatureFlags rdna4_fmt_feats(const RDNA4Fmt *f) {
    if (!RDNA4R.ok || !f || !RDNA4R.coreDev.vk.get_pd_format_properties) return 0u;
    VkFormatProperties fp;
    memset(&fp, 0, sizeof(fp));
    RDNA4R.coreDev.vk.get_pd_format_properties(RDNA4R.pd, f->vk, &fp);
    return fp.optimalTilingFeatures;
}

GARNET_INTERNAL VkPrimitiveTopology rdna4_topo(NSUInteger mtlPrim) {
    switch (mtlPrim) {
    case 0: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    case 1: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case 2: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    case 3: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    case 4: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}

GARNET_INTERNAL uint32_t rdna4_ms_mask(void) {
    if (!RDNA4R.ok) return 0x1u;
    return (uint32_t)(RDNA4R.lim.framebufferColorSampleCounts &
                      RDNA4R.lim.framebufferDepthSampleCounts);
}

static RDNA4Texture *gm_tex_root(RDNA4Texture *t) {
    while (t && t->_parentTex) t = t->_parentTex;
    return t;
}

GARNET_INTERNAL RDNA4Texture *rdna4_tex_root(RDNA4Texture *tex) {
    return gm_tex_root(tex);
}

static rdna4swz_t gm_texture_swizzle(MTLTextureSwizzleChannels s) {
    return (rdna4swz_t){s.red, s.green, s.blue, s.alpha};
}

static MTLTextureSwizzleChannels gm_descriptor_swizzle(MTLTextureDescriptor *desc) {
    return [desc respondsToSelector:@selector(swizzle)] ? desc.swizzle : MTLTextureSwizzleChannelsDefault;
}

static BOOL gm_descriptor_swizzle_valid(MTLTextureDescriptor *desc) {
    BOOL writeSwz = [desc respondsToSelector:NSSelectorFromString(@"writeSwizzleEnabled")] &&
        ((BOOL (*)(id, SEL))objc_msgSend)(desc, NSSelectorFromString(@"writeSwizzleEnabled"));
    return rdna4swz_check(gm_texture_swizzle(gm_descriptor_swizzle(desc)), desc.usage,
                          desc.textureType == MTLTextureTypeTextureBuffer ? RDNA4SWZ_FMT_TEXEL : 0,
                          writeSwz ? 1 : 0, NULL);
}

GARNET_INTERNAL VkResult rdna4_create_image_view(const VkImageViewCreateInfo *ci,
                                                 VkImageUsageFlags usage,
                                                 VkImageCreateFlags flags,
                                                 const RDNA4Fmt *fmt,
                                                 VkImageView *out) {
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    *out = VK_NULL_HANDLE;
    if (!RDNA4R.ok || !ci || ci->image == VK_NULL_HANDLE || !RDNA4R.coreDev.vk.create_image_view)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkImageViewCreateInfo localCi = *ci;
    VkImageViewUsageCreateInfo uci;
#ifdef VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME
    usage &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT;
#endif
    if ((flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) &&
        (usage & VK_IMAGE_USAGE_STORAGE_BIT) &&
        fmt && !(rdna4_fmt_feats(fmt) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
        memset(&uci, 0, sizeof(uci));
        uci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO;
        uci.pNext = localCi.pNext;
        uci.usage = usage & ~(VkImageUsageFlags)VK_IMAGE_USAGE_STORAGE_BIT;
        localCi.pNext = &uci;
    }
    return RDNA4R.coreDev.vk.create_image_view(RDNA4R.dev, &localCi, NULL, out);
}

static void gm_ioaccel_vram_note_tex_layout(RDNA4Texture *root, VkImageLayout layout);

GARNET_INTERNAL void rdna4_tex_mark_written(RDNA4Texture *tex) {
    RDNA4Texture *root = gm_tex_root(tex);
    if (!root) return;
    root->_writtenDirty = YES;
    root->_gpuDirty = YES;
    root->_iosInitialDirty = NO;
    if (root->_ioAccelVramCached) {
        gm_ioaccel_vram_note_tex_written(root);
    }
    if (root->_vsOwned && root->_vsId) {
        rdna4_vs_note_write(root->_vsId, root->_lastWriterWasGfxAttachment);
    }
}

static gm_layout_use_t gm_layout_to_use(VkImageLayout layout) {
    switch (layout) {
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:         return GM_LAYOUT_USE_COLOR_ATT;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL: return GM_LAYOUT_USE_DEPTH_STENCIL;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:  return GM_LAYOUT_USE_DEPTH_STENCIL_RO;
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:         return GM_LAYOUT_USE_SHADER_READ;
    case VK_IMAGE_LAYOUT_GENERAL:                          return GM_LAYOUT_USE_STORAGE;
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:             return GM_LAYOUT_USE_TRANSFER_SRC;
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:             return GM_LAYOUT_USE_TRANSFER_DST;
    case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:                  return GM_LAYOUT_USE_PRESENT;
    default:                                               return GM_LAYOUT_USE_STORAGE;
    }
}

static void gm_texel_buffer_barrier(VkCommandBuffer cmd, RDNA4Texture *tex,
                                    VkImageLayout layout, BOOL computeOnly) {
    const VkImageLayout oldLayout = [tex layout];
    const BOOL writable = [tex rdna4TexelWritable];
    if (oldLayout == layout && !writable) return;
    RDNA4Buffer *buffer = [tex rdna4TexelBuffer];
    if (!buffer || !RDNA4R.coreDev.vk.cmd_pipeline_barrier) return;
    VkBuffer vkb = [buffer vkBuffer];
    if (vkb == VK_NULL_HANDLE) return;
    const RDNA4Fmt *tf = tex->_fmt ?: rdna4_fmt(tex->_pf);
    const VkDeviceSize bpp = (tf && tf->bpp) ? (VkDeviceSize)tf->bpp : 4u;
    const VkDeviceSize reqSz = (VkDeviceSize)(tex->_w ?: 1u) * bpp;
    const VkDeviceSize avail = (tex->_bufOff < buffer->_len) ? (VkDeviceSize)(buffer->_len - tex->_bufOff) : 0u;
    const VkDeviceSize sz = (reqSz && reqSz <= avail) ? reqSz : avail;
    if (sz == 0u) return;
    VkBufferMemoryBarrier barrier = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = writable ? (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT)
                                  : VK_ACCESS_SHADER_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = vkb,
        .offset = [buffer rdna4VkOffset] + (VkDeviceSize)tex->_bufOff,
        .size = sz,
    };
    const VkPipelineStageFlags srcStage = computeOnly
        ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT)
        : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkPipelineStageFlags dstStage = computeOnly
        ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT)
        : (VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT);
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd, srcStage, dstStage,
                                           0u, 0u, NULL, 1u, &barrier, 0u, NULL);
    [tex setLayout:layout];
}

GARNET_INTERNAL void rdna4_tex_to(VkCommandBuffer cmd, RDNA4Texture *tex, VkImageLayout layout) {
    if (!cmd || !tex) return;
    if ([tex rdna4IsTexel]) {
        gm_texel_buffer_barrier(cmd, tex, layout, NO);
        return;
    }
    if (tex->_img == VK_NULL_HANDLE) return;
    RDNA4Texture *root = gm_tex_root(tex);
    if (!root || root->_img == VK_NULL_HANDLE || [root rdna4IOSLinear]) return;
    const RDNA4Fmt *f = rdna4_fmt(root->_pf);
    const VkImageAspectFlags aspect = f ? f->barrierAspect : VK_IMAGE_ASPECT_COLOR_BIT;

    /* Linear buffer-backed aliases and IOAccelResource2 shared VRAM textures stay in
     * VK_IMAGE_LAYOUT_GENERAL and preserve PREINITIALIZED contents on first transition. */
    if (root->_bufLinear || root->_ioAccelSharedVram) {
        if (root->_ioAccelVramCached) {
            rdna4_ioaccel_vram_sync_tex_state(root);
        }
        const VkImageLayout targetLay =
            (layout == VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT &&
             RDNA4R.coreDev.feats.attachment_feedback_loop_layout &&
             (root->_vkUsage & VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT))
            ? VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT
            : VK_IMAGE_LAYOUT_GENERAL;
        const bool hicDirty = atomic_exchange_explicit(&root->_hicHostDirty, false, memory_order_acq_rel);
        if (root->_layout == targetLay && !root->_writtenDirty && !hicDirty) {
            tex->_layout = targetLay;
            return;
        }
        if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
            const BOOL fromPreinit = (root->_layout == VK_IMAGE_LAYOUT_PREINITIALIZED);
            const BOOL hostWrite = (fromPreinit || hicDirty) ? YES : NO;
            const BOOL flushGpuWrites = !fromPreinit || root->_ioAccelSharedVram;
            VkAccessFlags srcAccess = hostWrite ? VK_ACCESS_HOST_WRITE_BIT : 0u;
            if (flushGpuWrites) {
                srcAccess |= VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            }
            VkPipelineStageFlags srcStage = hostWrite ? VK_PIPELINE_STAGE_HOST_BIT : 0u;
            if (flushGpuWrites) {
                srcStage |= VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            }
            VkImageMemoryBarrier b = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = srcAccess,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .oldLayout = (root->_layout != VK_IMAGE_LAYOUT_UNDEFINED)
                    ? root->_layout : VK_IMAGE_LAYOUT_UNDEFINED,
                .newLayout = targetLay,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = root->_img,
                .subresourceRange = {
                    .aspectMask = aspect,
                    .baseMipLevel = 0u,
                    .levelCount = (uint32_t)(root->_mips ? root->_mips : 1u),
                    .baseArrayLayer = 0u,
                    .layerCount = (uint32_t)(root->_arr ? root->_arr : 1u),
                },
            };
            RDNA4R.coreDev.vk.cmd_pipeline_barrier(
                cmd,
                srcStage,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                0u, 0u, NULL, 0u, NULL, 1u, &b);
            if (hicDirty) {
                (void)gm_vk_cmd_emit_hic_gl2_barrier(&RDNA4R.coreDev, cmd, false);
            }
        }
        root->_layout = targetLay;
        root->_layoutTracker.current_layout = targetLay;
        if (root->_ioAccelVramCached) {
            gm_ioaccel_vram_note_tex_layout(root, targetLay);
        }
        root->_linearSubmitted = YES;
        root->_writtenDirty = NO;
        if (layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL &&
            layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
            layout != VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT) {
            root->_lastWriterWasGfxAttachment = NO;
        }
        tex->_layout = targetLay;
        return;
    }

    if (root->_vsOwned && root->_vsId) {
        rdna4_vs_sync_tex_state(root);
    }

    const bool unified = gm_dr_unified_layouts_enabled(&RDNA4R.coreDev);
    const bool hicDirty = atomic_exchange_explicit(&root->_hicHostDirty, false, memory_order_acq_rel);

    if (unified && layout != VK_IMAGE_LAYOUT_PRESENT_SRC_KHR &&
        layout != VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT &&
        root->_layout != VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT) {
        if (root->_layoutTracker.image != root->_img) {
            gm_dr_tracker_init(&root->_layoutTracker, root->_img, aspect, true);
            root->_layoutTracker.current_layout = root->_layout;
        }
        VkImageMemoryBarrier2 b2;
        memset(&b2, 0, sizeof(b2));
        bool needBarrier = gm_dr_plan_layout_transition(&root->_layoutTracker, gm_layout_to_use(layout),
                                                        (root->_writtenDirty || hicDirty) ? true : false, &b2);
        if (hicDirty) {
            if (!needBarrier) {
                b2.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
                b2.oldLayout = root->_layout;
                b2.newLayout = root->_layoutTracker.current_layout;
                b2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b2.image = root->_img;
                b2.subresourceRange.aspectMask = aspect;
                b2.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                b2.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
                needBarrier = true;
            }
            b2.srcStageMask |= VK_PIPELINE_STAGE_2_HOST_BIT;
            b2.srcAccessMask |= VK_ACCESS_2_HOST_WRITE_BIT;
        }
        if (needBarrier) {
            b2.subresourceRange.baseMipLevel = 0u;
            b2.subresourceRange.levelCount = (uint32_t)(root->_mips ? root->_mips : 1u);
            b2.subresourceRange.baseArrayLayer = 0u;
            b2.subresourceRange.layerCount = (uint32_t)(root->_arr ? root->_arr : 1u);
            if (RDNA4R.coreDev.vk.cmd_pipeline_barrier2) {
                VkDependencyInfo dep = {
                    .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                    .imageMemoryBarrierCount = 1u,
                    .pImageMemoryBarriers = &b2,
                };
                RDNA4R.coreDev.vk.cmd_pipeline_barrier2(cmd, &dep);
            } else if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
                gm_layout_barrier_t lb = gm_tex_layout_barrier(root->_layout, b2.newLayout, true);
                if (hicDirty) {
                    lb.src_stage |= VK_PIPELINE_STAGE_HOST_BIT;
                    lb.src_access |= VK_ACCESS_HOST_WRITE_BIT;
                }
                VkImageMemoryBarrier b = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .srcAccessMask = lb.src_access,
                    .dstAccessMask = lb.dst_access,
                    .oldLayout = b2.oldLayout,
                    .newLayout = b2.newLayout,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = root->_img,
                    .subresourceRange = b2.subresourceRange,
                };
                RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd, lb.src_stage, lb.dst_stage, 0u,
                                                       0u, NULL, 0u, NULL, 1u, &b);
            }
        }
        if (hicDirty) {
            (void)gm_vk_cmd_emit_hic_gl2_barrier(&RDNA4R.coreDev, cmd, false);
        }
        root->_layout = root->_layoutTracker.current_layout;
        const BOOL clearGfxAtt = (layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL &&
                                  layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
                                  layout != VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT) ? YES : NO;
        if (root->_vsOwned && root->_vsId) {
            if (needBarrier) rdna4_vs_note_barrier(root, root->_layout, clearGfxAtt);
            else rdna4_vs_set_layout(root->_vsId, root->_layout);
        }
        root->_writtenDirty = NO;
        if (clearGfxAtt) {
            root->_lastWriterWasGfxAttachment = NO;
        }
        tex->_layout = root->_layout;
        return;
    }

    const VkImageLayout semLayout = layout;
    layout = rdna4_use_layout(root, layout);
    if (root->_layout == layout && !root->_writtenDirty && !hicDirty) {
        tex->_layout = layout;
        return;
    }
    if (!RDNA4R.coreDev.vk.cmd_pipeline_barrier) return;
    gm_layout_barrier_t lb = gm_tex_layout_barrier(root->_layout, layout, RDNA4R.unifiedLayouts ? true : false);
    if (hicDirty) {
        lb.src_stage |= VK_PIPELINE_STAGE_HOST_BIT;
        lb.src_access |= VK_ACCESS_HOST_WRITE_BIT;
    }
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = lb.src_access,
        .dstAccessMask = lb.dst_access,
        .oldLayout = root->_layout,
        .newLayout = layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = root->_img,
        .subresourceRange = {
            .aspectMask = aspect,
            .baseMipLevel = 0u,
            .levelCount = (uint32_t)(root->_mips ? root->_mips : 1u),
            .baseArrayLayer = 0u,
            .layerCount = (uint32_t)(root->_arr ? root->_arr : 1u),
        },
    };
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd, lb.src_stage, lb.dst_stage, 0u,
                                           0u, NULL, 0u, NULL, 1u, &b);
    if (hicDirty) {
        (void)gm_vk_cmd_emit_hic_gl2_barrier(&RDNA4R.coreDev, cmd, false);
    }
    root->_layout = layout;
    root->_layoutTracker.current_layout = layout;
    const BOOL clearGfxAtt = (semLayout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL &&
                              semLayout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
                              semLayout != VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT) ? YES : NO;
    if (root->_vsOwned && root->_vsId) {
        rdna4_vs_note_barrier(root, layout, clearGfxAtt);
    }
    root->_writtenDirty = NO;
    if (clearGfxAtt) {
        root->_lastWriterWasGfxAttachment = NO;
    }
    tex->_layout = layout;
}

GARNET_INTERNAL BOOL rdna4_is_identity_map(const VkComponentMapping *cm) {
    if (!cm) return YES;
    BOOL rOk = (cm->r == VK_COMPONENT_SWIZZLE_IDENTITY || cm->r == VK_COMPONENT_SWIZZLE_R);
    BOOL gOk = (cm->g == VK_COMPONENT_SWIZZLE_IDENTITY || cm->g == VK_COMPONENT_SWIZZLE_G);
    BOOL bOk = (cm->b == VK_COMPONENT_SWIZZLE_IDENTITY || cm->b == VK_COMPONENT_SWIZZLE_B);
    BOOL aOk = (cm->a == VK_COMPONENT_SWIZZLE_IDENTITY || cm->a == VK_COMPONENT_SWIZZLE_A);
    return rOk && gOk && bOk && aOk;
}

static VkComponentSwizzle gm_a8_fallback_swizzle(MTLTextureSwizzle s, VkComponentSwizzle identityFallback) {
    switch (s) {
    case MTLTextureSwizzleZero:  return VK_COMPONENT_SWIZZLE_ZERO;
    case MTLTextureSwizzleOne:   return VK_COMPONENT_SWIZZLE_ONE;
    case MTLTextureSwizzleRed:   return VK_COMPONENT_SWIZZLE_ZERO;
    case MTLTextureSwizzleGreen: return VK_COMPONENT_SWIZZLE_ZERO;
    case MTLTextureSwizzleBlue:  return VK_COMPONENT_SWIZZLE_ZERO;
    case MTLTextureSwizzleAlpha: return VK_COMPONENT_SWIZZLE_R;
    default:                     return identityFallback;
    }
}

GARNET_INTERNAL VkComponentMapping rdna4_view_map(const RDNA4Fmt *f, MTLTextureSwizzleChannels swz) {
    if (f && (f->flags & RDNA4F_A8)) {
        return (VkComponentMapping){
            .r = gm_a8_fallback_swizzle(swz.red, VK_COMPONENT_SWIZZLE_ZERO),
            .g = gm_a8_fallback_swizzle(swz.green, VK_COMPONENT_SWIZZLE_ZERO),
            .b = gm_a8_fallback_swizzle(swz.blue, VK_COMPONENT_SWIZZLE_ZERO),
            .a = gm_a8_fallback_swizzle(swz.alpha, VK_COMPONENT_SWIZZLE_R),
        };
    }
    return (VkComponentMapping){
        .r = gm_mtl_swizzle_ch(swz.red),
        .g = gm_mtl_swizzle_ch(swz.green),
        .b = gm_mtl_swizzle_ch(swz.blue),
        .a = gm_mtl_swizzle_ch(swz.alpha),
    };
}

GARNET_INTERNAL VkImageLayout rdna4_use_layout(RDNA4Texture *tex, VkImageLayout wanted) {
    RDNA4Texture *root = gm_tex_root(tex);
    if (wanted == VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT &&
        RDNA4R.coreDev.feats.attachment_feedback_loop_layout &&
        (!root || (root->_vkUsage & VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT))) {
        return VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT;
    }
    if (RDNA4R.unifiedLayouts ||
        (root && (root->_bufLinear || root->_iosLinear || root->_ioAccelSharedVram)))
        return VK_IMAGE_LAYOUT_GENERAL;
    return wanted;
}

GARNET_INTERNAL void rdna4_tex_to_compute(VkCommandBuffer cmd, RDNA4Texture *tex, VkImageLayout layout) {
    if (!cmd || !tex) return;
    if ([tex rdna4IsTexel]) {
        gm_texel_buffer_barrier(cmd, tex, layout, YES);
        return;
    }
    if (tex->_img == VK_NULL_HANDLE) return;
    RDNA4Texture *root = gm_tex_root(tex);
    if (!root || root->_img == VK_NULL_HANDLE || [root rdna4IOSLinear]) return;
    if (root->_vsOwned && root->_vsId) {
        rdna4_vs_sync_tex_state(root);
    }
    if (root->_ioAccelVramCached) {
        rdna4_ioaccel_vram_sync_tex_state(root);
    }
    const gm_layout_use_t semUse = gm_layout_to_use(layout);
    const VkImageLayout targetLay = rdna4_use_layout(root, layout);
    const RDNA4Fmt *f = rdna4_fmt(root->_pf);
    const VkImageAspectFlags aspect = f ? f->barrierAspect : VK_IMAGE_ASPECT_COLOR_BIT;
    if (root->_layoutTracker.image != root->_img) {
        gm_dr_tracker_init(&root->_layoutTracker, root->_img, aspect,
                           gm_dr_unified_layouts_enabled(&RDNA4R.coreDev));
        root->_layoutTracker.current_layout = root->_layout;
    }
    const bool hicDirty = atomic_exchange_explicit(&root->_hicHostDirty, false, memory_order_acq_rel);
    if (root->_layout == targetLay && !root->_writtenDirty && !hicDirty &&
        !gm_dr_needs_memory_barrier(&root->_layoutTracker, semUse)) {
        tex->_layout = targetLay;
        return;
    }
    if (!RDNA4R.coreDev.vk.cmd_pipeline_barrier) return;
    const VkImageLayout oldLay = root->_layout;
    const BOOL isInit = (oldLay == VK_IMAGE_LAYOUT_UNDEFINED || oldLay == VK_IMAGE_LAYOUT_PREINITIALIZED);
    const BOOL flushSharedVram = (root->_ioAccelSharedVram && oldLay == VK_IMAGE_LAYOUT_PREINITIALIZED);
    /* Strictly compute/transfer/host stages and access flags so async compute queue
     * submissions never violate Vulkan queue-family stage legality while still
     * invalidating L2 for prior HIC host writes (root->_writtenDirty / _hicHostDirty). */
    VkPipelineStageFlags srcStage = (isInit && !flushSharedVram)
        ? ((oldLay == VK_IMAGE_LAYOUT_PREINITIALIZED || hicDirty)
               ? VK_PIPELINE_STAGE_HOST_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT)
        : (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT);
    VkAccessFlags srcAccess = (isInit && !flushSharedVram)
        ? ((oldLay == VK_IMAGE_LAYOUT_PREINITIALIZED || hicDirty) ? VK_ACCESS_HOST_WRITE_BIT : 0u)
        : (VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT);
    VkPipelineStageFlags dstStage = (semUse == GM_LAYOUT_USE_TRANSFER_SRC ||
                                     semUse == GM_LAYOUT_USE_TRANSFER_DST)
        ? VK_PIPELINE_STAGE_TRANSFER_BIT
        : (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkAccessFlags dstAccess = 0u;
    if (semUse == GM_LAYOUT_USE_TRANSFER_SRC) {
        dstAccess = VK_ACCESS_TRANSFER_READ_BIT;
    } else if (semUse == GM_LAYOUT_USE_TRANSFER_DST) {
        dstAccess = VK_ACCESS_TRANSFER_WRITE_BIT;
    } else if (semUse == GM_LAYOUT_USE_SHADER_READ) {
        dstAccess = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    } else {
        dstAccess = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                    VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    }
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = srcAccess,
        .dstAccessMask = dstAccess,
        .oldLayout = oldLay,
        .newLayout = targetLay,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = root->_img,
        .subresourceRange = {
            .aspectMask = aspect,
            .baseMipLevel = 0u,
            .levelCount = (uint32_t)(root->_mips ? root->_mips : 1u),
            .baseArrayLayer = 0u,
            .layerCount = (uint32_t)(root->_arr ? root->_arr : 1u),
        },
    };
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd, srcStage, dstStage, 0u,
                                           0u, NULL, 0u, NULL, 1u, &b);
    if (hicDirty) {
        (void)gm_vk_cmd_emit_hic_gl2_barrier(&RDNA4R.coreDev, cmd, true);
    }
    root->_layout = targetLay;
    if (root->_vsOwned && root->_vsId) rdna4_vs_note_barrier(root, targetLay, YES);
    root->_lastWriterWasGfxAttachment = NO;
    if ((root->_bufLinear || root->_ioAccelSharedVram) && targetLay == VK_IMAGE_LAYOUT_GENERAL) root->_linearSubmitted = YES;
    if (root->_ioAccelVramCached) {
        gm_ioaccel_vram_note_tex_layout(root, targetLay);
    }
    gm_dr_tracker_note_use(&root->_layoutTracker, targetLay, semUse);
    root->_writtenDirty = NO;
    tex->_layout = targetLay;
}

GARNET_INTERNAL BOOL rdna4_region_ok(RDNA4Texture *tex, MTLRegion r, NSUInteger mip,
                                     NSUInteger slice, const char *op) {
    (void)op;
    if (!tex || mip >= tex->_mips || slice >= tex->_arr) return NO;
    if (r.size.width == 0u || r.size.height == 0u || r.size.depth == 0u) return NO;
    NSUInteger mw = tex->_w >> mip; if (!mw) mw = 1;
    NSUInteger mh = tex->_h >> mip; if (!mh) mh = 1;
    NSUInteger md = tex->_d >> mip; if (!md) md = 1;
    if (r.size.width > mw || r.origin.x > mw - r.size.width ||
        r.size.height > mh || r.origin.y > mh - r.size.height ||
        r.size.depth > md || r.origin.z > md - r.size.depth) {
        return NO;
    }
    if ([tex isCompressed] &&
        ((r.origin.x & 3u) || (r.origin.y & 3u) ||
         ((r.size.width & 3u) && r.origin.x + r.size.width != mw) ||
         ((r.size.height & 3u) && r.origin.y + r.size.height != mh))) {
        return NO;
    }
    return YES;
}

GARNET_INTERNAL RDNA4Texture *rdna4_v4_lookup_texture(uint64_t resId, id dev) {
    uint32_t slot = (uint32_t)(resId & 0xFFFFFFFFull);
    if (!slot) return nil;
    gm_fast_mutex_lock(&g_texRegMu);
    RDNA4Texture *t = [g_v4Textures objectForKey:@((uint64_t)slot)];
    gm_fast_mutex_unlock(&g_texRegMu);
    if (t && dev && t->_dev && t->_dev != dev) return nil;
    return t;
}

GARNET_INTERNAL uint64_t rdna4_v4_texture_resource_id(RDNA4Texture *tex) {
    if (!tex) return 0ull;
    uint64_t fast = atomic_load_explicit(&tex->_v4ResId, memory_order_acquire);
    if (fast) return fast;

    uint32_t slot = rdna4_v4_bindless_alloc_slot(&RDNA4R.bindlessHeap, "texture");
    if (slot == 0u || slot == UINT32_MAX) return 0ull;

    const rdna4x_v4_xlib *xl = rdna4x_v4_ensure_xlib(NULL);
    uint32_t word = 0u;
    if (xl && xl->texture_word) {
        (void)xl->texture_word((uint32_t)tex->_pf,
                               (uint32_t)tex->_swz.red, (uint32_t)tex->_swz.green,
                               (uint32_t)tex->_swz.blue, (uint32_t)tex->_swz.alpha, &word);
    }
    uint64_t encoded = rdna4x_v4_encode_resource_id(slot, word);

    /* Populate the private bindless descriptor slot BEFORE publishing _v4ResId so
     * lock-free acquire readers never observe an unpopulated descriptor entry. */
    if ([tex rdna4IsTexel]) {
        if (tex->_texelView != VK_NULL_HANDLE) {
            rdna4_v4_bindless_write_texel(slot, tex->_texelView, [tex rdna4TexelWritable]);
        }
    } else if (tex->_view != VK_NULL_HANDLE) {
        RDNA4Texture *root = gm_tex_root(tex);
        const VkImageUsageFlags effUsage = root ? root->_vkUsage : tex->_vkUsage;
        BOOL hasStorage = (((tex->_gmUsage & MTLTextureUsageShaderWrite) != 0 || tex->_hasStorageUsage) &&
                           !rdna4_fmt_ds(tex->_pf)) ? YES : NO;
        VkImageLayout wantedLay = (!RDNA4R.unifiedLayouts &&
                                   RDNA4R.coreDev.feats.attachment_feedback_loop_layout &&
                                   (effUsage & VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT))
            ? VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT
            : (rdna4_texture_shader_writable(tex)
                ? VK_IMAGE_LAYOUT_GENERAL
                : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        VkImageLayout lay = rdna4_use_layout(tex, wantedLay);
        VkImageView stv = hasStorage ? [tex rdna4StorageViewForMip:0u] : VK_NULL_HANDLE;
        rdna4_v4_bindless_write_texture_ex(slot, tex->_view, lay, stv, tex->_fmt && (tex->_fmt->flags & RDNA4F_A8));
    }

    gm_fast_mutex_lock(&g_texRegMu);
    uint64_t winner = atomic_load_explicit(&tex->_v4ResId, memory_order_relaxed);
    if (winner) {
        gm_fast_mutex_unlock(&g_texRegMu);
        gm_bindless_heap_retire(&RDNA4R.bindlessHeap, slot,
                                gm_memory_pool_retire_serial(&RDNA4P.core));
        return winner;
    }
    if (!g_v4Textures) g_v4Textures = [NSMapTable strongToWeakObjectsMapTable];
    [g_v4Textures setObject:tex forKey:@((uint64_t)slot)];
    atomic_store_explicit(&tex->_v4HeapIdx, slot, memory_order_release);
    atomic_store_explicit(&tex->_v4ResId, encoded, memory_order_release);
    gm_fast_mutex_unlock(&g_texRegMu);

    return encoded;
}

GARNET_INTERNAL uint32_t rdna4_v4_texture_level_base(RDNA4Texture *tex) {
    if (!tex || [tex rdna4IsTexel]) return 0u;
    uint64_t rid = rdna4_v4_texture_resource_id(tex);
    if (!rid) return 0u;
    uint32_t slot = (uint32_t)(rid & 0xFFFFFFFFull);
    NSUInteger levels = tex->_mips ?: 1u;
    BOOL writable = (((tex->_gmUsage & MTLTextureUsageShaderWrite) != 0 || tex->_hasStorageUsage) &&
                     !rdna4_fmt_ds(tex->_pf)) ? YES : NO;
    if (levels <= 1u || !writable) return slot;

    uint32_t cached = atomic_load_explicit(&tex->_v4LevelBase, memory_order_acquire);
    if (cached) return cached;

    uint32_t nlv = (levels > RDNA4X_V4_LEVEL_RUN) ? RDNA4X_V4_LEVEL_RUN : (uint32_t)levels;
    VkImageView mviews[RDNA4X_V4_LEVEL_RUN];
    for (uint32_t lv = 0u; lv < nlv; ++lv) {
        mviews[lv] = [tex rdna4StorageViewForMip:lv];
    }
    uint64_t compSer = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
    uint32_t runId = 0u;
    uint32_t base = rdna4_v4_bindless_alloc_level_run(mviews, nlv, tex->_fmt && (tex->_fmt->flags & RDNA4F_A8), compSer, &runId);
    if (!base || !runId) return slot;

    gm_fast_mutex_lock(&g_texRegMu);
    uint32_t winBase = atomic_load_explicit(&tex->_v4LevelBase, memory_order_relaxed);
    if (winBase) {
        gm_fast_mutex_unlock(&g_texRegMu);
        rdna4_v4_bindless_retire_level_run(
            runId, gm_memory_pool_retire_serial(&RDNA4P.core));
        return winBase;
    }
    tex->_v4LevelRunCount = runId;
    atomic_store_explicit(&tex->_v4LevelBase, base, memory_order_release);
    gm_fast_mutex_unlock(&g_texRegMu);
    return base;
}

GARNET_INTERNAL uint32_t rdna4_v4_texture_att_view_slot_ex(RDNA4Texture *tex, VkImageView attView,
                                                           NSUInteger level, NSUInteger slice,
                                                           NSUInteger layerCount) {
    if (!tex) return 0u;
    const NSUInteger layers = layerCount ?: 1u;
    const RDNA4Fmt *f = tex->_fmt;
    VkComponentMapping cm = rdna4_view_map(f, tex->_swz);
    const bool rootIsIdentity = rdna4_is_identity_map(&cm) ? true : false;
    const bool isSingle2DRoot =
        (level == 0u && slice == 0u && layers <= 1u &&
         (tex->_mips ?: 1u) <= 1u && (tex->_arr ?: 1u) <= 1u &&
         (tex->_tt == MTLTextureType2D || tex->_tt == MTLTextureType2DMultisample) &&
         f && f->viewAspect == f->barrierAspect && tex->_view != VK_NULL_HANDLE);
    const gm_att_fetch_view_mode_t mode = gm_select_att_fetch_view_mode(
        (attView == VK_NULL_HANDLE || attView == tex->_view),
        rootIsIdentity,
        isSingle2DRoot);
    if (mode == GM_ATT_FETCH_VIEW_ROOT_SAMPLED) {
        return (uint32_t)(rdna4_v4_texture_resource_id(tex) & 0xFFFFFFFFull);
    }

    RDNA4Texture *root = gm_tex_root(tex);
    const VkImageUsageFlags effUsage = root ? root->_vkUsage : tex->_vkUsage;
    const VkImageCreateFlags effFlags = root ? root->_imageFlags : tex->_imageFlags;

    @synchronized (tex) {
        VkImageView fetchView = attView;
        if (mode == GM_ATT_FETCH_VIEW_CREATE_SWIZZLED &&
            tex->_img != VK_NULL_HANDLE && f && RDNA4R.ok && RDNA4R.coreDev.vk.create_image_view &&
            (effUsage & VK_IMAGE_USAGE_SAMPLED_BIT)) {
            const uint32_t effLevel = (uint32_t)(tex->_parentLevel + level);
            const uint32_t effSlice = (uint32_t)(tex->_parentSlice + slice);
            const uint64_t sampledKey = (1ull << 63) |
                                        ((uint64_t)effLevel << 32) |
                                        ((uint64_t)effSlice << 12) |
                                        ((uint64_t)layers & 0xfffu);
            if (!tex->_lvViews) tex->_lvViews = [NSMutableDictionary dictionary];
            NSNumber *cachedView = tex->_lvViews[@(sampledKey)];
            if (cachedView) {
                fetchView = (VkImageView)(uintptr_t)[cachedView unsignedLongLongValue];
            } else {
                VkImageViewUsageCreateInfo uci = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
                    .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
                };
                VkImageViewCreateInfo vci = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                    .pNext = &uci,
                    .image = tex->_img,
                    .viewType = (layers > 1u) ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
                    .format = f->vk,
                    .components = cm,
                    .subresourceRange = {
                        .aspectMask = f->viewAspect,
                        .baseMipLevel = effLevel,
                        .levelCount = 1u,
                        .baseArrayLayer = effSlice,
                        .layerCount = (uint32_t)layers,
                    },
                };
                VkImageView sv = VK_NULL_HANDLE;
                if (rdna4_create_image_view(&vci, VK_IMAGE_USAGE_SAMPLED_BIT, effFlags, f, &sv) == VK_SUCCESS &&
                    sv != VK_NULL_HANDLE) {
                    tex->_lvViews[@(sampledKey)] = @((uint64_t)(uintptr_t)sv);
                    fetchView = sv;
                }
            }
        }

        NSNumber *key = @((uint64_t)(uintptr_t)fetchView);
        NSNumber *cached = tex->_lvV4Slots ? tex->_lvV4Slots[key] : nil;
        if (cached) return [cached unsignedIntValue];
        uint32_t slot = rdna4_v4_bindless_alloc_slot(&RDNA4R.bindlessHeap, "att-fetch");
        if (slot == 0u || slot == UINT32_MAX) {
            return (uint32_t)(rdna4_v4_texture_resource_id(tex) & 0xFFFFFFFFull);
        }
        VkImageLayout wantedLay = (!RDNA4R.unifiedLayouts &&
                                   RDNA4R.coreDev.feats.attachment_feedback_loop_layout &&
                                   (effUsage & VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT))
            ? VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT
            : VK_IMAGE_LAYOUT_GENERAL;
        VkImageLayout lay = rdna4_use_layout(tex, wantedLay);
        rdna4_v4_bindless_write_texture_ex(slot, fetchView, lay, VK_NULL_HANDLE,
                                           tex->_fmt && (tex->_fmt->flags & RDNA4F_A8));
        if (!tex->_lvV4Slots) tex->_lvV4Slots = [NSMutableDictionary dictionary];
        tex->_lvV4Slots[key] = @(slot);
        return slot;
    }
}

GARNET_INTERNAL uint32_t rdna4_v4_texture_att_view_slot(RDNA4Texture *tex, VkImageView attView) {
    return rdna4_v4_texture_att_view_slot_ex(tex, attView, 0u, 0u, 1u);
}

GARNET_INTERNAL uint64_t rdna4_v4_texture_release(RDNA4Texture *tex) {
    if (!tex) return 0ull;
    uint64_t prev = atomic_exchange_explicit(&tex->_v4ResId, 0ull, memory_order_acq_rel);
    uint32_t slot = (uint32_t)(prev & 0xFFFFFFFFull);
    gm_fast_mutex_lock(&g_texRegMu);
    uint32_t runId = tex->_v4LevelRunCount;
    tex->_v4LevelRunCount = 0u;
    atomic_store_explicit(&tex->_v4HeapIdx, 0u, memory_order_release);
    atomic_store_explicit(&tex->_v4LevelBase, 0u, memory_order_release);
    if (slot) [g_v4Textures removeObjectForKey:@((uint64_t)slot)];
    gm_fast_mutex_unlock(&g_texRegMu);
    NSArray<NSNumber *> *extraSlots = nil;
    @synchronized (tex) {
        if (tex->_lvV4Slots.count) {
            extraSlots = [tex->_lvV4Slots allValues];
            [tex->_lvV4Slots removeAllObjects];
        }
    }
    if (!slot && !runId && !extraSlots.count) return 0ull;
    uint64_t ser = gm_memory_pool_retire_serial(&RDNA4P.core);
    if (slot) gm_bindless_heap_retire(&RDNA4R.bindlessHeap, slot, ser);
    if (runId) rdna4_v4_bindless_retire_level_run(runId, ser);
    for (NSNumber *sNum in extraSlots) {
        uint32_t es = [sNum unsignedIntValue];
        if (es) gm_bindless_heap_retire(&RDNA4R.bindlessHeap, es, ser);
    }
    return ser;
}

GARNET_INTERNAL BOOL rdna4_heap_image_plan_make(MTLTextureDescriptor *d, BOOL forHeap,
                                                RDNA4HeapImagePlan *plan, NSError **err) {
    if (!d || !plan) return NO;
    memset(plan, 0, sizeof(*plan));
    if (!gm_descriptor_swizzle_valid(d)) {
        if (err) *err = rdna4_err(40, @"unsupported texture descriptor swizzle");
        return NO;
    }
    const RDNA4Fmt *f = gm_fmt_for_desc(d);
    if (!f) {
        if (err) *err = rdna4_err(40, @"unsupported texture pixel format");
        return NO;
    }
    BOOL isDS = (rdna4_fmt_ds(d.pixelFormat) != NULL);
    BOOL isBC = ((f->flags & RDNA4F_BC) != 0u);
    BOOL isCube = (d.textureType == MTLTextureTypeCube || d.textureType == MTLTextureTypeCubeArray);
    BOOL is1D = (d.textureType == MTLTextureType1D || d.textureType == MTLTextureType1DArray);
    BOOL is3D = (d.textureType == MTLTextureType3D);
    if (d.width == 0 || d.height == 0 || d.depth == 0 || d.arrayLength == 0 ||
        (is1D && (d.height != 1 || d.depth != 1)) ||
        (!is3D && d.depth != 1) ||
        (isCube && d.width != d.height)) {
        if (err) *err = rdna4_err(40, @"invalid texture dimensions");
        return NO;
    }
    uint32_t layers = (uint32_t)(d.arrayLength ? d.arrayLength : 1u);
    if (isCube) layers *= 6u;
    uint32_t samples = (uint32_t)(d.sampleCount ?: 1u);
    if (RDNA4R.ok) {
        const VkPhysicalDeviceLimits *lim = &RDNA4R.lim;
        const uint32_t max1D = (lim->maxImageDimension1D && lim->maxImageDimension1D < 16384u) ? lim->maxImageDimension1D : 16384u;
        const uint32_t max2D = (lim->maxImageDimension2D && lim->maxImageDimension2D < 16384u) ? lim->maxImageDimension2D : 16384u;
        const uint32_t max3D = (lim->maxImageDimension3D && lim->maxImageDimension3D < 2048u) ? lim->maxImageDimension3D : 2048u;
        const uint32_t maxCube = (lim->maxImageDimensionCube && lim->maxImageDimensionCube < 16384u) ? lim->maxImageDimensionCube : 16384u;
        const uint32_t maxArr = (lim->maxImageArrayLayers && lim->maxImageArrayLayers < 2048u) ? lim->maxImageArrayLayers : 2048u;
        if (layers > maxArr ||
            (is1D && d.width > max1D) ||
            (is3D && (d.width > max3D || d.height > max3D || d.depth > max3D)) ||
            (isCube && d.width > maxCube) ||
            (!is1D && !is3D && !isCube && (d.width > max2D || d.height > max2D))) {
            if (err) *err = rdna4_err(40, @"texture dimensions exceed device limits");
            return NO;
        }
    }

    VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    MTLTextureUsage mu = d.usage;
    if (mu == MTLTextureUsageUnknown || (mu & MTLTextureUsageShaderRead)) usage |= VK_IMAGE_USAGE_SAMPLED_BIT;

    VkFormat stVk = (f->storageVk != VK_FORMAT_UNDEFINED) ? f->storageVk : f->vk;
    BOOL baseHasSt = ((rdna4_fmt_feats(f) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0u);
    BOOL twinHasSt = baseHasSt;
    if (!baseHasSt && stVk != f->vk && RDNA4R.ok && RDNA4R.coreDev.vk.get_pd_format_properties) {
        VkFormatProperties sfp;
        memset(&sfp, 0, sizeof(sfp));
        RDNA4R.coreDev.vk.get_pd_format_properties(RDNA4R.pd, stVk, &sfp);
        twinHasSt = ((sfp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0u);
    }
    const BOOL descNonIdentitySwizzle = !rdna4swz_is_identity(gm_texture_swizzle(gm_descriptor_swizzle(d)));
    if (!isDS && !isBC && samples <= 1u) {
        if ((mu & MTLTextureUsageShaderWrite) && (baseHasSt || twinHasSt)) {
            usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        } else if (mu == MTLTextureUsageUnknown && !descNonIdentitySwizzle && baseHasSt) {
            usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        }
    }
    if (!isBC) {
        if (mu & MTLTextureUsageRenderTarget) {
            usage |= isDS ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                          : (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT);
        } else if (mu == MTLTextureUsageUnknown && !descNonIdentitySwizzle) {
            const VkFormatFeatureFlags ff = rdna4_fmt_feats(f);
            if (isDS && (ff & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
                usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
            } else if (!isDS && !is3D && !is1D && (ff & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
                usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
            }
        }
        if (!isDS && d.storageMode != MTLStorageModeMemoryless &&
            (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) &&
            RDNA4R.coreDev.feats.attachment_feedback_loop_layout &&
            (rdna4_fmt_feats(f) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
            usage |= VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
        }
    }

    if (d.storageMode == MTLStorageModeMemoryless) {
        const bool allowInput = gm_dr_local_read_enabled(&RDNA4R.coreDev);
        const bool allowFeedback = (!isDS &&
                                    RDNA4R.coreDev.feats.attachment_feedback_loop_layout &&
                                    (rdna4_fmt_feats(f) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0u);
        VkImageUsageFlags memlessReq = 0u;
        if (mu & MTLTextureUsageShaderWrite) {
            memlessReq |= VK_IMAGE_USAGE_STORAGE_BIT;
        }
        if ((mu & MTLTextureUsageRenderTarget) || mu == MTLTextureUsageUnknown) {
            memlessReq |= isDS ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                               : (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                  (allowInput ? VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT : 0u) |
                                  (allowFeedback ? (VK_IMAGE_USAGE_SAMPLED_BIT |
                                                    VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT) : 0u));
        }
        if (mu & MTLTextureUsageShaderRead) {
            /* With dynamic_rendering_local_read or attachment_feedback_loop_layout, ShaderRead maps
             * to INPUT_ATTACHMENT_BIT / SAMPLED_BIT; without either, fail closed in gm_memoryless_plan. */
            memlessReq |= allowInput ? VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT
                                     : VK_IMAGE_USAGE_SAMPLED_BIT;
            if (allowFeedback) {
                memlessReq |= VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
            }
        }
        gm_memoryless_req_t mreq = {
            .storage_mode = GM_MTL_STORAGE_MEMORYLESS,
            .requested_usage = memlessReq,
            .memory_type_bits = 0xFFFFFFFFu,
            .sample_count = (uint32_t)(d.sampleCount ?: 1u),
            .is_depth_stencil = isDS ? true : false,
            .allow_input_attachment = allowInput,
            .allow_feedback_loop = allowFeedback,
        };
        gm_memoryless_plan_t mplan;
        if (!gm_memoryless_plan(RDNA4R.ok ? &RDNA4R.mp : NULL, &mreq, &mplan)) {
            if (err) {
                *err = rdna4_err(41, [NSString stringWithFormat:@"memoryless texture rejected: %s",
                                      mplan.reject_reason ? mplan.reject_reason : "invalid usage"]);
            }
            return NO;
        }
        usage = mplan.effective_usage;
    }

    VkImageCreateFlags flags = 0u;
    if (forHeap) flags |= VK_IMAGE_CREATE_ALIAS_BIT;
    if (isCube) flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (mu & MTLTextureUsagePixelFormatView) flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    if ((usage & VK_IMAGE_USAGE_STORAGE_BIT) && !baseHasSt && twinHasSt) {
        flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    } else if (!isDS && f->srgb != VK_FORMAT_UNDEFINED && mu == MTLTextureUsageUnknown) {
        flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    }

    plan->fmt = f;
    plan->isDS = isDS;
    plan->canRT = (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) != 0;
    plan->wantSt = (usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
    plan->is1D = (d.textureType == MTLTextureType1D || d.textureType == MTLTextureType1DArray);
    plan->arr1D = (d.textureType == MTLTextureType1DArray);
    plan->is3D = (d.textureType == MTLTextureType3D);
    plan->levels = d.mipmapLevelCount ?: 1u;
    plan->depth = d.depth ?: 1u;
    plan->samples = samples;
    plan->aspects = f->viewAspect;
    plan->td.kind = (uint32_t)d.textureType;
    plan->td.layers = layers;
    plan->td.layersIvar = (uint32_t)(d.arrayLength ? d.arrayLength : 1u);
    plan->td.samples = samples;
    switch (d.textureType) {
        case MTLTextureType1D:             plan->td.viewType = VK_IMAGE_VIEW_TYPE_1D; break;
        case MTLTextureType1DArray:        plan->td.viewType = VK_IMAGE_VIEW_TYPE_1D_ARRAY; break;
        case MTLTextureType2DArray:
        case MTLTextureType2DMultisampleArray:
                                           plan->td.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY; break;
        case MTLTextureTypeCube:           plan->td.viewType = VK_IMAGE_VIEW_TYPE_CUBE; break;
        case MTLTextureTypeCubeArray:      plan->td.viewType = VK_IMAGE_VIEW_TYPE_CUBE_ARRAY; break;
        case MTLTextureType3D:             plan->td.viewType = VK_IMAGE_VIEW_TYPE_3D; break;
        default:                           plan->td.viewType = VK_IMAGE_VIEW_TYPE_2D; break;
    }
    static uint32_t g_concurrentImgQfis[2] = { 0u, 0u };
    const BOOL concurrentImg = garnet_async_compute_use_concurrent_image(
        RDNA4R.asyncComputeOn ? 1 : 0, RDNA4R.qfi, RDNA4R.computeQfi, isDS ? 1 : 0) ? YES : NO;
    if (concurrentImg) {
        g_concurrentImgQfis[0] = RDNA4R.qfi;
        g_concurrentImgQfis[1] = RDNA4R.computeQfi;
    }
    plan->create = (VkImageCreateInfo){
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = flags,
        .imageType = plan->is3D ? VK_IMAGE_TYPE_3D : (plan->is1D ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D),
        .format = f->vk,
        .extent = { (uint32_t)(d.width ?: 1), (uint32_t)(d.height ?: 1), (uint32_t)(d.depth ?: 1) },
        .mipLevels = (uint32_t)(d.mipmapLevelCount ?: 1),
        .arrayLayers = layers,
        .samples = (VkSampleCountFlagBits)samples,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
        .sharingMode = concurrentImg ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = concurrentImg ? 2u : 0u,
        .pQueueFamilyIndices = concurrentImg ? g_concurrentImgQfis : NULL,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (RDNA4R.ok && RDNA4R.coreDev.vk.get_pd_image_format_properties) {
        VkImageFormatProperties ifp;
        memset(&ifp, 0, sizeof(ifp));
        /* With EXTENDED_USAGE_BIT (e.g. sRGB base + linear storage twin), v1
         * vkGetPhysicalDeviceImageFormatProperties validates the base format without the twin usage. */
        const VkImageUsageFlags queryUsage =
            (flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT)
                ? (usage & ~VK_IMAGE_USAGE_STORAGE_BIT)
                : usage;
        VkResult ifr = RDNA4R.coreDev.vk.get_pd_image_format_properties(
            RDNA4R.pd, f->vk, plan->create.imageType, VK_IMAGE_TILING_OPTIMAL, queryUsage, flags, &ifp);
        if (ifr != VK_SUCCESS ||
            plan->create.extent.width > ifp.maxExtent.width ||
            plan->create.extent.height > ifp.maxExtent.height ||
            plan->create.extent.depth > ifp.maxExtent.depth ||
            plan->create.arrayLayers > ifp.maxArrayLayers ||
            plan->create.mipLevels > ifp.maxMipLevels ||
            ((ifp.sampleCounts & (VkSampleCountFlags)samples) == 0u)) {
            if (err) *err = rdna4_err(40, @"texture descriptor unsupported by device format limits");
            return NO;
        }
    }
    /* Supply VkImageFormatListCreateInfo for sRGB/linear mutable pairs so RADV keeps GFX12 DCC enabled. */
    if ((flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) && f->srgb != VK_FORMAT_UNDEFINED &&
        !(mu & MTLTextureUsagePixelFormatView)) {
        plan->fmtListVals[0] = f->vk;
        plan->fmtListVals[1] = f->srgb;
        plan->fmtList = (VkImageFormatListCreateInfo){
            .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
            .viewFormatCount = 2u,
            .pViewFormats = plan->fmtListVals,
        };
        plan->create.pNext = &plan->fmtList;
    }
    return YES;
}

static void gm_ios_plane_geometry(IOSurfaceRef surf, NSUInteger plane,
                                  size_t *wOut, size_t *hOut, size_t *bprOut,
                                  size_t *bpeOut, void **baseOut) {
    const size_t nplanes = IOSurfaceGetPlaneCount(surf);
    const BOOL multi = (nplanes > 0u && plane < nplanes);
    if (wOut) *wOut = multi ? IOSurfaceGetWidthOfPlane(surf, plane) : IOSurfaceGetWidth(surf);
    if (hOut) *hOut = multi ? IOSurfaceGetHeightOfPlane(surf, plane) : IOSurfaceGetHeight(surf);
    if (bprOut) *bprOut = multi ? IOSurfaceGetBytesPerRowOfPlane(surf, plane) : IOSurfaceGetBytesPerRow(surf);
    if (bpeOut) *bpeOut = multi ? IOSurfaceGetBytesPerElementOfPlane(surf, plane) : IOSurfaceGetBytesPerElement(surf);
    if (baseOut) *baseOut = multi ? IOSurfaceGetBaseAddressOfPlane(surf, plane) : IOSurfaceGetBaseAddress(surf);
}

GARNET_INTERNAL RDNA4Buffer *rdna4_ios_new_writeback(RDNA4Texture *tex) {
    if (!tex->_iosStaging || tex->_img == VK_NULL_HANDLE) return nil;
    const NSUInteger len = tex->_iosStaging->_len;
    const MTLResourceOptions gttOnlyOpts =
        MTLResourceStorageModeShared | RDNA4_OPT_NOZERO | RDNA4_OPT_HOST_CACHED | RDNA4_OPT_GTT_ONLY;
    /* Keep CPU-readback staging strictly in host-cached GTT so readback never silently
     * spills into Write-Combined BAR0 VRAM (50-150 MB/s CPU readback stall). */
    RDNA4Buffer *staging = [[RDNA4Buffer alloc] initWithDevice:tex->_dev length:len
        options:gttOnlyOpts bytes:NULL noCopy:NO readOnly:NO heap:nil];
    if (!staging || !staging->_ptr || staging->_buf == VK_NULL_HANDLE) {
        (void)rdna4_ios_staging_evict_all_sync();
        if (RDNA4P.on) {
            const uint64_t doneSer = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
            gm_memory_pool_reap(&RDNA4P.core, doneSer, rdna4_now() + GM_POOL_IDLE_RELEASE_NS + 1ull);
        }
        staging = [[RDNA4Buffer alloc] initWithDevice:tex->_dev length:len
            options:gttOnlyOpts bytes:NULL noCopy:NO readOnly:NO heap:nil];
    }
    if (!staging || !staging->_ptr || staging->_buf == VK_NULL_HANDLE) {
        /* GTT genuinely exhausted even after synchronous evict+reap: allow emergency BAR0
         * spill for correctness, emit a rate-limited diagnostic, and use WC streaming reads. */
        staging = [[RDNA4Buffer alloc] initWithDevice:tex->_dev length:len
            options:MTLResourceStorageModeShared | RDNA4_OPT_NOZERO | RDNA4_OPT_HOST_CACHED
              bytes:NULL noCopy:NO readOnly:NO heap:nil];
        if (staging && staging->_ptr && staging->_buf != VK_NULL_HANDLE) {
            if (staging->_mem.devLocal) {
                RDNA4LOG_DIAG_RL("ios-writeback: GTT exhausted after evict+reap; spilled to WC BAR0 VRAM iosId=%u len=%lu",
                                 tex->_iosId, (unsigned long)len);
            }
        } else {
            RDNA4LOG_DIAG_RL("ios-writeback: staging alloc failed after evict+reap iosId=%u len=%lu",
                             tex->_iosId, (unsigned long)len);
            return nil;
        }
    }
    return staging && staging->_ptr && staging->_buf != VK_NULL_HANDLE ? staging : nil;
}

GARNET_INTERNAL BOOL rdna4_ios_publish_staging_gen(RDNA4Texture *tex, RDNA4Buffer *staging,
                                                   uint64_t entryGen, BOOL forceSyncPublish) {
    if (!tex || !staging) return NO;
    const uint64_t latestGen = atomic_load_explicit(&tex->_iosWritebackLatestGen, memory_order_acquire);
    if (gm_ios_writeback_should_skip_publish(entryGen, latestGen, forceSyncPublish ? true : false)) {
        return YES;
    }
    if (IOSurfaceLock(tex->_ios, 0, NULL) != kIOReturnSuccess) return NO;
    void *plane = NULL;
    gm_ios_plane_geometry(tex->_ios, tex->_iosPlane, NULL, NULL, NULL, NULL, &plane);
    if (plane && (!staging->_isImported || plane != staging->_ptr)) {
        if (staging->_mem.devLocal) {
            RDNA4LOG_DIAG_RL("ios-publish: WC BAR0 devLocal readback iosId=%u %lux%lu bpr=%lu imported=%d",
                             tex->_iosId, (unsigned long)tex->_w, (unsigned long)tex->_h,
                             (unsigned long)tex->_iosBpr, staging->_isImported ? 1 : 0);
            gm_plane_copy_rows_wc(plane, staging->_ptr, tex->_w * tex->_fmt->bpp, tex->_iosBpr, tex->_h);
        } else {
            if (!staging->_isImported) {
                RDNA4LOG_DIAG_RL("ios-publish: non-imported CPU row copy iosId=%u %lux%lu bpr=%lu",
                                 tex->_iosId, (unsigned long)tex->_w, (unsigned long)tex->_h,
                                 (unsigned long)tex->_iosBpr);
            }
            gm_plane_copy_rows(plane, staging->_ptr, tex->_w * tex->_fmt->bpp, tex->_iosBpr, tex->_h);
        }
    }
    uint32_t seed = 0u;
    if (IOSurfaceUnlock(tex->_ios, 0, &seed) != kIOReturnSuccess || !plane) return NO;
    tex->_iosLastSeed = seed;
    tex->_gpuDirty = NO;
    return YES;
}

GARNET_INTERNAL BOOL rdna4_ios_publish_staging(RDNA4Texture *tex, RDNA4Buffer *staging) {
    return rdna4_ios_publish_staging_gen(tex, staging, 0ull, YES);
}

static void gm_record_buffer_to_2d_image_ex(VkCommandBuffer cmd, RDNA4Texture *tex,
                                            VkBuffer srcBuf, VkDeviceSize srcOff, NSUInteger bpr,
                                            BOOL isComputeQueue) {
    if (!cmd || !tex || tex->_img == VK_NULL_HANDLE || srcBuf == VK_NULL_HANDLE || !RDNA4R.ok) return;
    const RDNA4Fmt *f = rdna4_fmt(tex->_pf);
    if (!f || !RDNA4R.coreDev.vk.cmd_copy_buffer_to_image) return;
    const NSUInteger bpp = f->bpp ? (NSUInteger)f->bpp : 4u;
    const NSUInteger bd = f->blockDim ? (NSUInteger)f->blockDim : 1u;
    const NSUInteger blockCols = (tex->_w + bd - 1u) / bd;
    const uint32_t rowPixels = (bpr >= blockCols * bpp)
        ? (uint32_t)((bpr / bpp) * bd) : (uint32_t)(blockCols * bd);
    if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
        VkMemoryBarrier preMb = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = isComputeQueue
                ? (VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT)
                : (VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                   VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT),
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        };
        const VkPipelineStageFlags preSrc = isComputeQueue
            ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT)
            : (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT |
               VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT);
        RDNA4R.coreDev.vk.cmd_pipeline_barrier(
            cmd, preSrc, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0u, 1u, &preMb, 0u, NULL, 0u, NULL);
    }
    VkImageLayout dstLay = rdna4_use_layout(tex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    if (isComputeQueue) rdna4_tex_to_compute(cmd, tex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    else rdna4_tex_to(cmd, tex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy bic = {
        .bufferOffset = srcOff,
        .bufferRowLength = rowPixels,
        .bufferImageHeight = (uint32_t)(tex->_h ?: 1u),
        .imageSubresource = {
            .aspectMask = f->barrierAspect,
            .mipLevel = 0u,
            .baseArrayLayer = 0u,
            .layerCount = 1u,
        },
        .imageOffset = { 0, 0, 0 },
        .imageExtent = { (uint32_t)(tex->_w ?: 1u), (uint32_t)(tex->_h ?: 1u), 1u },
    };
    RDNA4R.coreDev.vk.cmd_copy_buffer_to_image(cmd, srcBuf, tex->_img, dstLay, 1u, &bic);
    RDNA4Texture *root = gm_tex_root(tex);
    if (root) root->_writtenDirty = YES;
}

static RDNA4Texture *gm_waited_staged_texture(RDNA4CommandBuffer *cb, RDNA4Texture *tex) {
    if (!cb || !cb->_followsSharedWait || !cb->_curSegment) return nil;
    RDNA4Texture *root = gm_tex_root(tex);
    return root && root->_ios && !root->_iosLinear && !root->_vsOwned && root->_iosStaging ? root : nil;
}

GARNET_INTERNAL void rdna4_cb_mark_texture_written(RDNA4CommandBuffer *cb, RDNA4Texture *tex) {
    rdna4_tex_mark_written(tex);
    RDNA4Texture *root = gm_waited_staged_texture(cb, tex);
    if (!root) return;
    RDNA4CommandSegment *seg = cb->_curSegment;
    if (!seg->iosWritten) seg->iosWritten = [NSMutableSet set];
    [seg->iosWritten addObject:root];
}

static BOOL gm_ios_standin_alias_pair_ok(RDNA4Texture *root, RDNA4Texture *writer) {
    if (!root || !writer || root == writer) return NO;
    return gm_ios_standin_alias_copy_compatible(
        root->_ios != NULL, root->_iosId, (uint32_t)root->_iosPlane,
        (__bridge const void *)root, root->_img != VK_NULL_HANDLE,
        root->_ioAccelSharedVram ? true : false,
        root->_vsOwned ? true : false,
        root->_iosLinear ? true : false,
        (uint64_t)root->_w, (uint64_t)root->_h, (uint32_t)root->_pf,
        writer->_ios != NULL, writer->_iosId, (uint32_t)writer->_iosPlane,
        (__bridge const void *)writer, writer->_img != VK_NULL_HANDLE,
        writer->_ioAccelSharedVram ? true : false,
        writer->_vsOwned ? true : false,
        writer->_iosLinear ? true : false,
        (uint64_t)writer->_w, (uint64_t)writer->_h, (uint32_t)writer->_pf) ? YES : NO;
}

static BOOL gm_ios_emit_standin_alias_copy(RDNA4CommandBuffer *cb, VkCommandBuffer cmd,
                                           RDNA4Texture *root, RDNA4Texture *writer, BOOL compute) {
    if (!cb || !cmd || !root || !writer || root == writer) return NO;
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.cmd_copy_image || !RDNA4R.coreDev.vk.cmd_pipeline_barrier)
        return NO;
    if (root->_img == VK_NULL_HANDLE || writer->_img == VK_NULL_HANDLE || root->_img == writer->_img)
        return NO;
    if (!gm_ios_standin_alias_pair_ok(root, writer)) return NO;
    if (compute) {
        rdna4_tex_to_compute(cmd, writer, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        rdna4_tex_to_compute(cmd, root, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    } else {
        rdna4_tex_to(cmd, writer, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        rdna4_tex_to(cmd, root, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    }
    const VkImageLayout srcLay = rdna4_use_layout(writer, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    const VkImageLayout dstLay = rdna4_use_layout(root, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const RDNA4Fmt *f = root->_fmt ?: rdna4_fmt(root->_pf);
    const VkImageAspectFlags aspect = f ? f->barrierAspect : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageCopy reg = {
        .srcSubresource = { aspect, 0u, 0u, 1u },
        .srcOffset = { 0, 0, 0 },
        .dstSubresource = { aspect, 0u, 0u, 1u },
        .dstOffset = { 0, 0, 0 },
        .extent = { (uint32_t)(root->_w ?: 1u), (uint32_t)(root->_h ?: 1u), 1u },
    };
    RDNA4R.coreDev.vk.cmd_copy_image(cmd, writer->_img, srcLay, root->_img, dstLay, 1u, &reg);
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                         VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
    };
    const VkPipelineStageFlags dstStage = compute
        ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT)
        : (VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
           VK_PIPELINE_STAGE_TRANSFER_BIT);
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, dstStage,
                                           0u, 1u, &mb, 0u, NULL, 0u, NULL);
    [cb rdna4RetainEncoded:writer];
    root->_iosInitialDirty = NO;
    root->_iosLastSeed = writer->_iosLastSeed;
    root->_bufLastUploadCbId = cb->_core.cb_id;
    root->_writtenDirty = YES;
    [cb rdna4MarkIOSPlaneAliasCopiedFor:root];
    return YES;
}

GARNET_INTERNAL BOOL rdna4_cb_needs_texture_upload(RDNA4CommandBuffer *cb, RDNA4Texture *tex, uint64_t cbId) {
    RDNA4Texture *root = gm_waited_staged_texture(cb, tex);
    if (!root) {
        if (cb) {
            RDNA4Texture *r = gm_tex_root(tex);
            RDNA4Texture *writer = [cb rdna4IOSPlaneWriterFor:r];
            if (writer != nil && gm_ios_standin_alias_pair_ok(r, writer)) {
                return [cb rdna4IOSPlaneAliasSeqPendingFor:r];
            }
        }
        return rdna4_tex_needs_host_upload_for_cb(tex, cbId);
    }
    if (cb) {
        RDNA4Texture *writer = [cb rdna4IOSPlaneWriterFor:root];
        if (writer != nil && gm_ios_standin_alias_pair_ok(root, writer)) {
            return [cb rdna4IOSPlaneAliasSeqPendingFor:root];
        }
    }
    RDNA4CommandSegment *seg = cb->_curSegment;
    return ![seg->iosWritten containsObject:root] && ![seg->iosUploads objectForKey:root];
}

static BOOL gm_capture_surface(RDNA4Texture *tex, GarnetSurfaceUpload *upload);

GARNET_INTERNAL void rdna4_cb_sync_texture_upload(RDNA4CommandBuffer *cb, VkCommandBuffer cmd, RDNA4Texture *tex,
                                                  BOOL compute, uint64_t cbId) {
    RDNA4Texture *root = gm_waited_staged_texture(cb, tex);
    if (!root) {
        root = gm_tex_root(tex);
        if (!cb || !root || !root->_iosStaging || root->_vsOwned || root->_iosLinear) {
            rdna4_tex_sync_host_upload_for_cb(cmd, tex, compute, cbId);
            return;
        }
        RDNA4Texture *writer = [cb rdna4IOSPlaneWriterFor:root];
        if (writer != nil && gm_ios_standin_alias_pair_ok(root, writer)) {
            if (![cb rdna4IOSPlaneAliasSeqPendingFor:root]) return;
            if (gm_ios_emit_standin_alias_copy(cb, cmd, root, writer, compute)) return;
        }
        if (!rdna4_tex_needs_host_upload_for_cb(root, cb->_core.cb_id)) return;
        rdna4_ios_wait_pending_publish(root->_iosId);
        @synchronized (root) {
            GarnetSurfaceUpload *upload = root->_encodedUpload;
            const uint32_t curSeed = IOSurfaceGetSeed(root->_ios);
            const BOOL needCapture = (!upload || curSeed != upload->seed ||
                                      (curSeed == 0u && !upload->buffer->_isImported && root->_bufLastUploadCbId != cb->_core.cb_id));
            if (needCapture) {
                upload = [GarnetSurfaceUpload new];
                upload->buffer = root->_iosStaging->_isImported ? root->_iosStaging : rdna4_ios_new_writeback(root);
                if (!upload->buffer || !gm_capture_surface(root, upload)) {
                    [cb rdna4Fail:rdna4_err(51, @"IOSurface upload capture failed")];
                    return;
                }
                root->_encodedUpload = upload;
            }
            [cb rdna4RetainEncoded:upload->buffer];
            cb->_hasIOSUploads = YES;
            gm_record_buffer_to_2d_image_ex(cmd, root, upload->buffer->_buf, [upload->buffer rdna4VkOffset], root->_iosBpr, compute);
            root->_bufLastUploadCbId = cb->_core.cb_id;
            root->_iosLastSeed = upload->seed;
            root->_iosInitialDirty = NO;
        }
        return;
    }
    RDNA4CommandSegment *seg = cb->_curSegment;
    RDNA4Texture *writer = [cb rdna4IOSPlaneWriterFor:root];
    if (writer != nil && gm_ios_standin_alias_pair_ok(root, writer)) {
        if (![cb rdna4IOSPlaneAliasSeqPendingFor:root]) return;
        if (gm_ios_emit_standin_alias_copy(cb, cmd, root, writer, compute)) {
            if (!seg->iosWritten) seg->iosWritten = [NSMutableSet set];
            [seg->iosWritten addObject:root];
            return;
        }
    }
    if ([seg->iosWritten containsObject:root] || [seg->iosUploads objectForKey:root]) return;
    GarnetSurfaceUpload *upload;
    @synchronized (root) {
        upload = root->_idleUpload;
        root->_idleUpload = nil;
    }
    if (!upload) {
        upload = [GarnetSurfaceUpload new];
        upload->buffer = root->_iosStaging->_isImported ? root->_iosStaging : rdna4_ios_new_writeback(root);
    }
    if (!upload->buffer) {
        [cb rdna4Fail:rdna4_err(51, @"IOSurface upload allocation failed")];
        return;
    }
    if (!seg->iosUploads) seg->iosUploads = [NSMapTable strongToStrongObjectsMapTable];
    [seg->iosUploads setObject:upload forKey:root];
    cb->_hasIOSUploads = YES;
    gm_record_buffer_to_2d_image_ex(cmd, root, upload->buffer->_buf, [upload->buffer rdna4VkOffset], root->_iosBpr, compute);
}

static BOOL gm_capture_surface(RDNA4Texture *tex, GarnetSurfaceUpload *upload) {
    uint32_t seed;
    if (IOSurfaceLock(tex->_ios, kIOSurfaceLockReadOnly, &seed) != kIOReturnSuccess) return NO;
    BOOL ok = YES;
    if (!gm_ios_capture_can_skip_cpu_copy(upload->buffer->_isImported ? true : false,
                                          upload->valid ? true : false,
                                          upload->seed, seed)) {
        void *plane = NULL;
        gm_ios_plane_geometry(tex->_ios, tex->_iosPlane, NULL, NULL, NULL, NULL, &plane);
        ok = plane != NULL;
        if (ok) gm_plane_copy_rows(upload->buffer->_ptr, plane, tex->_w * tex->_fmt->bpp, tex->_iosBpr, tex->_h);
    }
    if (IOSurfaceUnlock(tex->_ios, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess || !ok) return NO;
    upload->seed = seed;
    upload->valid = YES;
    return YES;
}

GARNET_INTERNAL BOOL rdna4_ios_capture_uploads(RDNA4CommandSegment *segment) {
    for (RDNA4Texture *tex in segment->iosUploads.keyEnumerator) {
        if (tex && tex->_ios && !tex->_vsOwned && tex->_iosId) {
            rdna4_ios_wait_pending_publish(tex->_iosId);
        }
        if (!gm_capture_surface(tex, [segment->iosUploads objectForKey:tex])) return NO;
    }
    return YES;
}

GARNET_INTERNAL void rdna4_ios_retire_uploads(RDNA4CommandSegment *segment) {
    for (RDNA4Texture *tex in segment->iosUploads.keyEnumerator) {
        GarnetSurfaceUpload *upload = [segment->iosUploads objectForKey:tex];
        @synchronized (tex) {
            tex->_idleUpload = upload;
            if (!tex->_gpuDirty && ![segment->iosWritten containsObject:tex]) {
                tex->_iosLastSeed = upload->seed;
                tex->_iosInitialDirty = NO;
            }
        }
    }
    segment->iosUploads = nil;
}

GARNET_INTERNAL BOOL rdna4_tex_needs_host_upload_for_cb(RDNA4Texture *tex, uint64_t cbId) {
    if (!tex) return NO;
    tex = gm_tex_root(tex);
    if (!tex || tex->_img == VK_NULL_HANDLE || tex->_gpuDirty) return NO;
    if (tex->_iosLinear) {
        if (cbId == 0ull || tex->_bufLastUploadCbId != cbId) return YES;
        return (tex->_ios && IOSurfaceGetSeed(tex->_ios) != tex->_iosLastSeed) ? YES : NO;
    }
    if (tex->_bufLinear) {
        return (!tex->_hostReadOnly && (cbId == 0ull || tex->_bufLastUploadCbId != cbId)) ? YES : NO;
    }
    if (tex->_ios && !tex->_iosLinear && !tex->_vsOwned &&
        tex->_iosStaging && tex->_iosStaging->_ptr && tex->_iosStaging->_buf != VK_NULL_HANDLE) {
        const uint32_t curSeed = IOSurfaceGetSeed(tex->_ios);
        if (tex->_iosInitialDirty || curSeed != tex->_iosLastSeed) return YES;
        /* Only unseeded (seed==0) IOSurfaces (e.g. HW decoders skipping IOSurfaceLock(0)) need per-CB refresh;
         * seeded surfaces track updates via IOSurfaceGetSeed so static layers avoid 160 Hz uploads/pass splits. */
        return (curSeed == 0u && (cbId == 0ull || tex->_bufLastUploadCbId != cbId)) ? YES : NO;
    }
    if (tex->_parentBuf && ![tex rdna4IsTexel] && [tex->_parentBuf vkBuffer] != VK_NULL_HANDLE &&
        tex->_bufOff < tex->_parentBuf->_len) {
        if (tex->_bufCopyInitialDirty || [tex->_parentBuf rdna4ManagedHasDirty]) return YES;
        /* Writable host/Shared buffer-backed textures can be updated in-place by CPU
         * between command buffers (e.g. CoreAnimation CABackingStore tiles); re-upload
         * once per command buffer while keeping read-only mappings one-shot. */
        if (!tex->_hostReadOnly && (cbId == 0ull || tex->_bufLastUploadCbId != cbId)) return YES;
        const uint32_t curGen = [tex->_parentBuf rdna4BackingGen] ^ [tex->_parentBuf rdna4WriteGen];
        return tex->_bufSyncedGen != curGen;
    }
    return NO;
}

GARNET_INTERNAL BOOL rdna4_tex_needs_host_upload(RDNA4Texture *tex) {
    return rdna4_tex_needs_host_upload_for_cb(tex, 0ull);
}

GARNET_INTERNAL void rdna4_tex_sync_linear_in_pass_for_cb(RDNA4Texture *tex, uint64_t cbId) {
    if (!tex || !RDNA4R.ok) return;
    tex = gm_tex_root(tex);
    if (!tex || tex->_img == VK_NULL_HANDLE || tex->_gpuDirty) return;
    if (tex->_ios && !tex->_vsOwned && tex->_iosId) {
        rdna4_ios_wait_pending_publish(tex->_iosId);
    }
    if (tex->_iosLinear) {
        uint32_t curSeed = tex->_ios ? IOSurfaceGetSeed(tex->_ios) : tex->_iosLastSeed;
        const BOOL seedChanged = (tex->_ios != NULL && curSeed != tex->_iosLastSeed);
        if (seedChanged) {
            uint32_t lockedSeed = curSeed;
            if (IOSurfaceLock(tex->_ios, kIOSurfaceLockReadOnly, &lockedSeed) == kIOReturnSuccess) {
                IOSurfaceUnlock(tex->_ios, kIOSurfaceLockReadOnly, NULL);
                tex->_iosLastSeed = lockedSeed;
            }
        }
        tex->_bufLastUploadCbId = cbId;
        return;
    }
    if (tex->_bufLinear && !tex->_hostReadOnly) {
        tex->_bufLastUploadCbId = cbId;
    }
}

GARNET_INTERNAL void rdna4_tex_sync_host_upload_for_cb(VkCommandBuffer cmd, RDNA4Texture *tex, BOOL isComputeQueue, uint64_t cbId) {
    if (!cmd || !tex || !RDNA4R.ok) return;
    tex = gm_tex_root(tex);
    if (!tex || tex->_img == VK_NULL_HANDLE || tex->_gpuDirty) return;
    if (tex->_ios && !tex->_vsOwned && tex->_iosId) {
        rdna4_ios_wait_pending_publish(tex->_iosId);
    }
    if (tex->_iosLinear) {
        uint32_t curSeed = tex->_ios ? IOSurfaceGetSeed(tex->_ios) : tex->_iosLastSeed;
        const BOOL seedChanged = (tex->_ios != NULL && curSeed != tex->_iosLastSeed);
        if (cbId == 0ull || tex->_bufLastUploadCbId != cbId || seedChanged) {
            BOOL seedSynced = !seedChanged;
            if (seedChanged) {
                uint32_t lockedSeed = curSeed;
                if (IOSurfaceLock(tex->_ios, kIOSurfaceLockReadOnly, &lockedSeed) == kIOReturnSuccess) {
                    IOSurfaceUnlock(tex->_ios, kIOSurfaceLockReadOnly, NULL);
                    curSeed = lockedSeed;
                    seedSynced = YES;
                }
            }
            if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
                VkMemoryBarrier mb = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
                };
                const VkPipelineStageFlags dstStage = isComputeQueue
                    ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT)
                    : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
                RDNA4R.coreDev.vk.cmd_pipeline_barrier(
                    cmd, VK_PIPELINE_STAGE_HOST_BIT, dstStage,
                    0u, 1u, &mb, 0u, NULL, 0u, NULL);
            }
            if (seedSynced) tex->_iosLastSeed = curSeed;
            tex->_bufLastUploadCbId = cbId;
        }
        return;
    }
    if (tex->_bufLinear) {
        if (!tex->_hostReadOnly && (cbId == 0ull || tex->_bufLastUploadCbId != cbId)) {
            if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
                VkMemoryBarrier mb = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
                };
                const VkPipelineStageFlags dstStage = isComputeQueue
                    ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT)
                    : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
                RDNA4R.coreDev.vk.cmd_pipeline_barrier(
                    cmd, VK_PIPELINE_STAGE_HOST_BIT, dstStage,
                    0u, 1u, &mb, 0u, NULL, 0u, NULL);
            }
            tex->_bufLastUploadCbId = cbId;
        }
        return;
    }
    if (tex->_ios && !tex->_iosLinear && !tex->_vsOwned &&
        tex->_iosStaging && tex->_iosStaging->_ptr && tex->_iosStaging->_buf != VK_NULL_HANDLE) {
        uint32_t curSeed = IOSurfaceGetSeed(tex->_ios);
        if (tex->_iosInitialDirty || curSeed != tex->_iosLastSeed ||
            (curSeed == 0u && (cbId == 0ull || tex->_bufLastUploadCbId != cbId))) {
            if (IOSurfaceLock(tex->_ios, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess) {
                void *src = NULL;
                gm_ios_plane_geometry(tex->_ios, tex->_iosPlane, NULL, NULL, NULL, NULL, &src);
                if (src && !tex->_iosStaging->_isImported) {
                    gm_plane_copy_rows(tex->_iosStaging->_ptr, src, tex->_w * tex->_fmt->bpp, tex->_iosBpr, tex->_h);
                    if (tex->_iosStaging->_mem.devLocal) gm_wc_sfence();
                }
                IOSurfaceUnlock(tex->_ios, kIOSurfaceLockReadOnly, NULL);
                if (src) {
                    gm_record_buffer_to_2d_image_ex(cmd, tex, tex->_iosStaging->_buf, [tex->_iosStaging rdna4VkOffset],
                                                   tex->_iosBpr, isComputeQueue);
                    tex->_iosLastSeed = curSeed;
                    tex->_iosInitialDirty = NO;
                    tex->_bufLastUploadCbId = cbId;
                }
            }
        }
        return;
    }
    if (tex->_parentBuf && ![tex rdna4IsTexel] && [tex->_parentBuf vkBuffer] != VK_NULL_HANDLE &&
        tex->_bufOff < tex->_parentBuf->_len) {
        const uint32_t curGen = [tex->_parentBuf rdna4BackingGen] ^ [tex->_parentBuf rdna4WriteGen];
        const BOOL needCpuRefresh = (!tex->_hostReadOnly && (cbId == 0ull || tex->_bufLastUploadCbId != cbId));
        if (!tex->_bufCopyInitialDirty && ![tex->_parentBuf rdna4ManagedHasDirty] &&
            !needCpuRefresh && tex->_bufSyncedGen == curGen) {
            return;
        }
        const VkDeviceSize srcOff = [tex->_parentBuf rdna4VkOffset] + (VkDeviceSize)tex->_bufOff;
        gm_record_buffer_to_2d_image_ex(cmd, tex, [tex->_parentBuf vkBuffer], srcOff, tex->_bufBpr, isComputeQueue);
        tex->_bufCopyInitialDirty = NO;
        tex->_bufSyncedGen = curGen;
        tex->_bufLastUploadCbId = cbId;
    }
}

GARNET_INTERNAL void rdna4_tex_sync_host_upload_for_queue(VkCommandBuffer cmd, RDNA4Texture *tex, BOOL isComputeQueue) {
    rdna4_tex_sync_host_upload_for_cb(cmd, tex, isComputeQueue, 0ull);
}

GARNET_INTERNAL void rdna4_tex_sync_host_upload(VkCommandBuffer cmd, RDNA4Texture *tex) {
    rdna4_tex_sync_host_upload_for_cb(cmd, tex, NO, 0ull);
}

/* Runtime-discovered MTLIOAccelTexture superclass scalar ivar offsets.
 * Avoids linking against unexported private OBJC_IVAR_$_MTLIOAccelTexture.* symbols
 * while keeping Metal.framework / SkyLight / CoreAnimation SPI ivars synchronized. */
typedef struct {
    ptrdiff_t width;
    ptrdiff_t height;
    ptrdiff_t pixelFormat;
    ptrdiff_t textureType;
    ptrdiff_t usage;
    ptrdiff_t framebufferOnly;
    ptrdiff_t isDrawable;
    ptrdiff_t shareable;
    ptrdiff_t iosurface;
    ptrdiff_t iosurfacePlane;
} gm_ioaccel_tex_ivar_offs_t;

static gm_ioaccel_tex_ivar_offs_t g_ioAccelTexOffs = {
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1
};
static pthread_once_t g_ioAccelTexOffsOnce = PTHREAD_ONCE_INIT;

static ptrdiff_t gm_lookup_ioaccel_ivar_off(Class cls, const char *name, size_t expectedSize) {
    if (!cls || !name) return -1;
    Ivar iv = class_getInstanceVariable(cls, name);
    if (!iv) return -1;
    const char *enc = ivar_getTypeEncoding(iv);
    if (enc && enc[0]) {
        NSUInteger sz = 0u, al = 0u;
        @try {
            NSGetSizeAndAlignment(enc, &sz, &al);
            if (sz != expectedSize) return -1;
        } @catch (NSException *ex) {
            (void)ex;
            return -1;
        }
    }
    return ivar_getOffset(iv);
}

static void gm_ioaccel_tex_ivar_offs_init(void) {
    Class cls = objc_getClass("MTLIOAccelTexture");
    if (!cls) return;
    g_ioAccelTexOffs.width           = gm_lookup_ioaccel_ivar_off(cls, "_width", sizeof(NSUInteger));
    g_ioAccelTexOffs.height          = gm_lookup_ioaccel_ivar_off(cls, "_height", sizeof(NSUInteger));
    g_ioAccelTexOffs.pixelFormat     = gm_lookup_ioaccel_ivar_off(cls, "_pixelFormat", sizeof(MTLPixelFormat));
    g_ioAccelTexOffs.textureType     = gm_lookup_ioaccel_ivar_off(cls, "_textureType", sizeof(MTLTextureType));
    g_ioAccelTexOffs.usage           = gm_lookup_ioaccel_ivar_off(cls, "_usage", sizeof(MTLTextureUsage));
    g_ioAccelTexOffs.framebufferOnly = gm_lookup_ioaccel_ivar_off(cls, "_framebufferOnly", sizeof(BOOL));
    g_ioAccelTexOffs.isDrawable      = gm_lookup_ioaccel_ivar_off(cls, "_isDrawable", sizeof(BOOL));
    g_ioAccelTexOffs.shareable       = gm_lookup_ioaccel_ivar_off(cls, "_shareable", sizeof(BOOL));
    g_ioAccelTexOffs.iosurface       = gm_lookup_ioaccel_ivar_off(cls, "_iosurface", sizeof(IOSurfaceRef));
    g_ioAccelTexOffs.iosurfacePlane  = gm_lookup_ioaccel_ivar_off(cls, "_iosurfacePlane", sizeof(NSUInteger));
}

static void gm_sync_ioaccel_super_ivars(RDNA4Texture *tex) {
    if (!tex) return;
    pthread_once(&g_ioAccelTexOffsOnce, gm_ioaccel_tex_ivar_offs_init);
    uint8_t *base = (uint8_t *)(__bridge void *)tex;
    if (g_ioAccelTexOffs.width >= 0) {
        NSUInteger v = tex->_w;
        memcpy(base + g_ioAccelTexOffs.width, &v, sizeof(v));
    }
    if (g_ioAccelTexOffs.height >= 0) {
        NSUInteger v = tex->_h;
        memcpy(base + g_ioAccelTexOffs.height, &v, sizeof(v));
    }
    if (g_ioAccelTexOffs.pixelFormat >= 0) {
        MTLPixelFormat v = tex->_pf;
        memcpy(base + g_ioAccelTexOffs.pixelFormat, &v, sizeof(v));
    }
    if (g_ioAccelTexOffs.textureType >= 0) {
        MTLTextureType v = tex->_tt;
        memcpy(base + g_ioAccelTexOffs.textureType, &v, sizeof(v));
    }
    if (g_ioAccelTexOffs.usage >= 0) {
        MTLTextureUsage v = (MTLTextureUsage)tex->_gmUsage;
        memcpy(base + g_ioAccelTexOffs.usage, &v, sizeof(v));
    }
    if (g_ioAccelTexOffs.framebufferOnly >= 0) {
        BOOL v = tex->_gmFramebufferOnly;
        memcpy(base + g_ioAccelTexOffs.framebufferOnly, &v, sizeof(v));
    }
    if (g_ioAccelTexOffs.shareable >= 0) {
        BOOL v = (tex->_ios != NULL) ? YES : NO;
        memcpy(base + g_ioAccelTexOffs.shareable, &v, sizeof(v));
    }
    if (g_ioAccelTexOffs.iosurface >= 0 && (!tex->_ioAccelSharedVram || tex->_ioAccelAnchor != nil)) {
        /* Mirror tex->_ios into super->_iosurface on standin textures as a non-owning view;
         * gm_clear_ioaccel_super_iosurface zeroes it before [super dealloc] to prevent over-release. */
        IOSurfaceRef cur = NULL;
        memcpy(&cur, base + g_ioAccelTexOffs.iosurface, sizeof(cur));
        if (cur == NULL || tex->_superIosMirrored) {
            IOSurfaceRef v = tex->_ios;
            memcpy(base + g_ioAccelTexOffs.iosurface, &v, sizeof(v));
            tex->_superIosMirrored = (v != NULL) ? YES : NO;
        }
    }
    if (g_ioAccelTexOffs.iosurfacePlane >= 0) {
        NSUInteger v = tex->_iosPlane;
        memcpy(base + g_ioAccelTexOffs.iosurfacePlane, &v, sizeof(v));
    }
    if ((!tex->_ioAccelSharedVram || tex->_ioAccelAnchor != nil) && g_ioAccelTexOffs.isDrawable >= 0) {
        BOOL v = NO;
        memcpy(base + g_ioAccelTexOffs.isDrawable, &v, sizeof(v));
    }
}

static void gm_clear_ioaccel_super_iosurface(RDNA4Texture *tex) {
    if (!tex || !tex->_superIosMirrored) return;
    pthread_once(&g_ioAccelTexOffsOnce, gm_ioaccel_tex_ivar_offs_init);
    if (g_ioAccelTexOffs.iosurface >= 0) {
        uint8_t *base = (uint8_t *)(__bridge void *)tex;
        IOSurfaceRef zero = NULL;
        memcpy(base + g_ioAccelTexOffs.iosurface, &zero, sizeof(zero));
    }
    tex->_superIosMirrored = NO;
}

static pthread_once_t g_ioAccelResEnvOnce = PTHREAD_ONCE_INIT;
static BOOL           g_ioAccelResEnabled = YES;

static void gm_ioaccel_res_env_init(void) {
    const char *e = garnet_getenv("GARNET_NO_IOACCEL_RES");
    g_ioAccelResEnabled = (e && strcmp(e, "1") == 0) ? NO : YES;
}

static BOOL gm_ioaccel_res_enabled(void) {
    pthread_once(&g_ioAccelResEnvOnce, gm_ioaccel_res_env_init);
    return g_ioAccelResEnabled;
}

static pthread_once_t              g_ioAccelVramCachesOnce = PTHREAD_ONCE_INIT;
static _Atomic bool                g_ioAccelVramCachesInited = false;
static BOOL                        g_ioAccelVramCacheEnabled = YES;
static BOOL                        g_iosStagingCacheEnabled = YES;
static BOOL                        g_ioAccelTiledScanoutEnabled = YES;
static BOOL                        g_ioAccelDccScanoutEnabled = YES;
static gm_ioaccel_vram_cache_t     g_ioAccelVramCache;
static gm_ioaccel_vram_neg_cache_t g_ioAccelVramNegCache;
static gm_ios_staging_cache_t      g_iosStagingCache;
static dispatch_queue_t            g_ioAccelReclaimQ = nil;
static _Atomic bool                g_ioAccelReclaimShuttingDown = false;
static _Atomic uint32_t            g_ioAccelReclaimPending = 0u;
static const void *const           kIOAccelReclaimQKey = &kIOAccelReclaimQKey;

static uint32_t gm_ioaccel_vram_pressure_level(void) {
    return RDNA4R.vramPressure.supported ? RDNA4R.vramPressure.level : 0u;
}

static BOOL gm_ioaccel_vram_cache_has_surface(uint32_t iosId, uint32_t plane,
                                              uint32_t width, uint32_t height,
                                              uint32_t bpr, uint64_t allocSz,
                                              uintptr_t hostBase, uint64_t nowNs) {
    if (iosId == 0u || !atomic_load_explicit(&g_ioAccelVramCachesInited, memory_order_acquire)) {
        return NO;
    }
    const gm_ioaccel_vram_key_t probe = {
        .iosurface_id = iosId,
        .width = width,
        .height = height,
        .bytes_per_row = bpr,
        .plane = plane,
        .alloc_size = allocSz,
        .host_base = hostBase,
    };
    BOOL found = NO;
    gm_mutex_lock(&g_ioAccelVramCache.mu);
    if (g_ioAccelVramCache.entries) {
        for (uint32_t i = 0u; i < g_ioAccelVramCache.cap; ++i) {
            const gm_ioaccel_vram_entry_t *e = &g_ioAccelVramCache.entries[i];
            if (e->occupied && !e->stale && e->key.iosurface_id == iosId &&
                gm_ioaccel_vram_surface_identity_eq(&e->key, &probe)) {
                found = YES;
                break;
            }
        }
    }
    if (!found) {
        for (uint32_t i = 0u; i < GM_IOACCEL_VRAM_ADMIT_RING_CAP; ++i) {
            const gm_ioaccel_vram_admit_slot_t *a = &g_ioAccelVramCache.admit_ring[i];
            if (a->occupied && a->key.iosurface_id == iosId &&
                nowNs >= a->seen_ns && (nowNs - a->seen_ns) <= GM_IOACCEL_VRAM_ADMIT_WINDOW_NS &&
                gm_ioaccel_vram_surface_identity_eq(&a->key, &probe)) {
                found = YES;
                break;
            }
        }
    }
    gm_mutex_unlock(&g_ioAccelVramCache.mu);
    return found;
}

static void gm_ioaccel_vram_entry_destroy_cb(void *ctx, const gm_ioaccel_vram_val_t *val) {
    (void)ctx;
    if (!val) return;
    if (RDNA4R.ok && RDNA4R.dev != VK_NULL_HANDLE && !gm_vk_is_quarantined(&RDNA4R.coreDev)) {
        const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
        if (val->view != VK_NULL_HANDLE && vk->destroy_image_view) {
            vk->destroy_image_view(RDNA4R.dev, val->view, NULL);
        }
        if (val->img != VK_NULL_HANDLE && vk->destroy_image) {
            vk->destroy_image(RDNA4R.dev, val->img, NULL);
        }
        if (val->vram_mem != VK_NULL_HANDLE && vk->free_memory) {
            vk->free_memory(RDNA4R.dev, val->vram_mem, NULL);
        }
    }
    if (val->anchor) CFRelease((CFTypeRef)val->anchor);
    if (val->iosurface) CFRelease((CFTypeRef)val->iosurface);
}

/* Dispatch evicted IOAccel VRAM batches off Chromium's GPU main thread and
 * WindowServer's compositing thread while preserving strict Vulkan -> anchor ->
 * IOSurface teardown order. Falls back inline during shutdown or OOM. */
static void gm_ioaccel_vram_destroy_batch_async_cb(void *ctx,
                                                   const gm_ioaccel_vram_val_t *vals,
                                                   uint32_t count) {
    (void)ctx;
    if (!vals || count == 0u) return;
    if (!g_ioAccelReclaimQ ||
        atomic_load_explicit(&g_ioAccelReclaimShuttingDown, memory_order_acquire) ||
        dispatch_get_specific(kIOAccelReclaimQKey) != NULL) {
        for (uint32_t i = 0u; i < count; ++i) {
            gm_ioaccel_vram_entry_destroy_cb(NULL, &vals[i]);
        }
        return;
    }
    gm_ioaccel_vram_val_t *copy = (gm_ioaccel_vram_val_t *)malloc((size_t)count * sizeof(*copy));
    if (!copy) {
        for (uint32_t i = 0u; i < count; ++i) {
            gm_ioaccel_vram_entry_destroy_cb(NULL, &vals[i]);
        }
        return;
    }
    memcpy(copy, vals, (size_t)count * sizeof(*copy));
    atomic_fetch_add_explicit(&g_ioAccelReclaimPending, count, memory_order_acq_rel);
    dispatch_async(g_ioAccelReclaimQ, ^{
        @autoreleasepool {
            for (uint32_t i = 0u; i < count; ++i) {
                gm_ioaccel_vram_entry_destroy_cb(NULL, &copy[i]);
            }
        }
        free(copy);
        atomic_fetch_sub_explicit(&g_ioAccelReclaimPending, count, memory_order_acq_rel);
    });
}

static void gm_ioaccel_vram_cache_retire_cb(void *arg) {
    VkDeviceMemory mem = (VkDeviceMemory)(uintptr_t)arg;
    if (mem == VK_NULL_HANDLE) return;
    gm_ioaccel_vram_cache_unref(&g_ioAccelVramCache, mem, rdna4_now(), gm_ioaccel_vram_pressure_level());
}

static void *gm_ios_staging_retain_cb(void *ref) {
    return ref ? (void *)CFRetain((CFTypeRef)ref) : NULL;
}

static void gm_ios_staging_release_cb(void *ref) {
    if (ref) CFRelease((CFTypeRef)ref);
}

static void gm_ios_staging_release_batch_async_cb(void *ctx,
                                                  void *const *refs,
                                                  uint32_t count) {
    (void)ctx;
    if (!refs || count == 0u) return;
    if (!g_ioAccelReclaimQ ||
        atomic_load_explicit(&g_ioAccelReclaimShuttingDown, memory_order_acquire) ||
        dispatch_get_specific(kIOAccelReclaimQKey) != NULL) {
        for (uint32_t i = 0u; i < count; ++i) {
            gm_ios_staging_release_cb(refs[i]);
        }
        return;
    }
    void **copy = (void **)malloc((size_t)count * sizeof(*copy));
    if (!copy) {
        for (uint32_t i = 0u; i < count; ++i) {
            gm_ios_staging_release_cb(refs[i]);
        }
        return;
    }
    memcpy(copy, refs, (size_t)count * sizeof(*copy));
    atomic_fetch_add_explicit(&g_ioAccelReclaimPending, count, memory_order_acq_rel);
    dispatch_async(g_ioAccelReclaimQ, ^{
        @autoreleasepool {
            for (uint32_t i = 0u; i < count; ++i) {
                gm_ios_staging_release_cb(copy[i]);
            }
        }
        free(copy);
        atomic_fetch_sub_explicit(&g_ioAccelReclaimPending, count, memory_order_acq_rel);
    });
}

GARNET_INTERNAL void rdna4_ioaccel_vram_caches_drain(void) {
    atomic_store_explicit(&g_ioAccelReclaimShuttingDown, true, memory_order_release);
    if (g_ioAccelReclaimQ && dispatch_get_specific(kIOAccelReclaimQKey) == NULL) {
        dispatch_sync(g_ioAccelReclaimQ, ^{});
    }
}

static void gm_ioaccel_vram_caches_atexit(void) {
    rdna4_ioaccel_vram_caches_drain();
}

static void gm_ioaccel_vram_caches_init_once(void) {
    g_ioAccelVramCacheEnabled = gm_ioaccel_vram_cache_env_enabled(garnet_getenv("GARNET_NO_IOACCEL_VRAM_CACHE")) ? YES : NO;
    g_iosStagingCacheEnabled = gm_ioaccel_vram_cache_env_enabled(garnet_getenv("GARNET_NO_IOS_STAGING_CACHE")) ? YES : NO;
    g_ioAccelTiledScanoutEnabled = gm_ioaccel_tiled_scanout_env_enabled(garnet_getenv("GARNET_TILED_SCANOUT")) ? YES : NO;
    g_ioAccelDccScanoutEnabled = (g_ioAccelTiledScanoutEnabled &&
                                  gm_ioaccel_dcc_scanout_env_enabled(garnet_getenv("GARNET_DCC_SCANOUT"))) ? YES : NO;
    dispatch_queue_attr_t rattr = dispatch_queue_attr_make_with_qos_class(
        DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
    g_ioAccelReclaimQ = dispatch_queue_create("org.garnet.metal.ioaccel-reclaim", rattr);
    if (g_ioAccelReclaimQ) {
        dispatch_queue_set_specific(g_ioAccelReclaimQ, kIOAccelReclaimQKey, (void *)kIOAccelReclaimQKey, NULL);
        atexit(gm_ioaccel_vram_caches_atexit);
    }
    const bool isWs = rdna4_is_ws() ? true : false;
    gm_ioaccel_vram_cache_init(&g_ioAccelVramCache, RDNA4R.coreDev.bar.vram_bytes, isWs,
                               gm_ioaccel_vram_entry_destroy_cb, NULL);
    gm_ioaccel_vram_cache_set_batch_destroy(&g_ioAccelVramCache,
                                            gm_ioaccel_vram_destroy_batch_async_cb, NULL);
    gm_ioaccel_vram_neg_cache_init(&g_ioAccelVramNegCache);
    gm_ios_staging_cache_init(&g_iosStagingCache, isWs,
                              gm_ios_staging_retain_cb, gm_ios_staging_release_cb);
    gm_ios_staging_cache_set_batch_release(&g_iosStagingCache,
                                           gm_ios_staging_release_batch_async_cb, NULL);
    atomic_store_explicit(&g_ioAccelVramCachesInited, true, memory_order_release);
}

static void gm_ioaccel_vram_caches_ensure_init(void) {
    pthread_once(&g_ioAccelVramCachesOnce, gm_ioaccel_vram_caches_init_once);
}

GARNET_INTERNAL void gm_ioaccel_vram_note_tex_written(RDNA4Texture *root) {
    if (!root || !root->_ioAccelVramCached || root->_mem.mem == VK_NULL_HANDLE) return;
    if (!atomic_load_explicit(&g_ioAccelVramCachesInited, memory_order_acquire)) return;
    (void)gm_ioaccel_vram_cache_note_write(&g_ioAccelVramCache, root->_mem.mem);
}

static void gm_ioaccel_vram_note_tex_layout(RDNA4Texture *root, VkImageLayout layout) {
    if (!root || !root->_ioAccelVramCached || root->_mem.mem == VK_NULL_HANDLE) return;
    if (!atomic_load_explicit(&g_ioAccelVramCachesInited, memory_order_acquire)) return;
    gm_ioaccel_vram_cache_set_layout(&g_ioAccelVramCache, root->_mem.mem, layout);
    uint64_t liveWriteGen = 0ull;
    if (gm_ioaccel_vram_cache_sync_state(&g_ioAccelVramCache, root->_mem.mem, NULL, &liveWriteGen)) {
        root->_ioAccelSyncedWriteGen = liveWriteGen;
    }
}

GARNET_INTERNAL void rdna4_ioaccel_vram_sync_tex_state(RDNA4Texture *tex) {
    RDNA4Texture *root = gm_tex_root(tex);
    if (!root || !root->_ioAccelVramCached || root->_mem.mem == VK_NULL_HANDLE) return;
    if (!atomic_load_explicit(&g_ioAccelVramCachesInited, memory_order_acquire)) return;
    VkImageLayout liveLay = VK_IMAGE_LAYOUT_UNDEFINED;
    uint64_t liveWriteGen = 0ull;
    if (!gm_ioaccel_vram_cache_sync_state(&g_ioAccelVramCache, root->_mem.mem,
                                          &liveLay, &liveWriteGen)) {
        return;
    }
    if (liveLay != VK_IMAGE_LAYOUT_UNDEFINED &&
        liveLay != VK_IMAGE_LAYOUT_PREINITIALIZED &&
        root->_layout != liveLay) {
        root->_layout = liveLay;
        root->_layoutTracker.current_layout = liveLay;
        root->_linearSubmitted = YES;
    }
    if (liveWriteGen != root->_ioAccelSyncedWriteGen) {
        root->_writtenDirty = YES;
    }
}

GARNET_INTERNAL uint32_t rdna4_ioaccel_vram_evict_idle(uint64_t nowNs, uint32_t pressureLevel) {
    if (!atomic_load_explicit(&g_ioAccelVramCachesInited, memory_order_acquire)) return 0u;
    uint32_t evicted = 0u;
    if (g_ioAccelVramCacheEnabled) {
        evicted += gm_ioaccel_vram_cache_evict_idle(&g_ioAccelVramCache, nowNs, pressureLevel);
    }
    if (g_iosStagingCacheEnabled) {
        evicted += gm_ios_staging_cache_evict_idle(&g_iosStagingCache, nowNs,
                                                   pressureLevel >= RDNA4N_VRAM_PRESSURE_CRITICAL);
    }
    return evicted;
}

GARNET_INTERNAL uint32_t rdna4_ioaccel_vram_evict_all_sync(void) {
    if (!atomic_load_explicit(&g_ioAccelVramCachesInited, memory_order_acquire)) return 0u;
    const uint32_t pendingBefore = atomic_load_explicit(&g_ioAccelReclaimPending, memory_order_acquire);
    const uint32_t evicted = rdna4_ioaccel_vram_evict_idle(UINT64_MAX, RDNA4N_VRAM_PRESSURE_CRITICAL);
    /* Complete both newly evicted and previously queued async releases before OOM retry. */
    if ((evicted > 0u || pendingBefore > 0u) && g_ioAccelReclaimQ &&
        dispatch_get_specific(kIOAccelReclaimQKey) == NULL) {
        dispatch_sync(g_ioAccelReclaimQ, ^{});
    }
    return evicted + pendingBefore;
}

GARNET_INTERNAL uint32_t rdna4_ios_staging_evict_all_sync(void) {
    if (!atomic_load_explicit(&g_ioAccelVramCachesInited, memory_order_acquire)) return 0u;
    if (!g_iosStagingCacheEnabled) return 0u;
    const uint32_t pendingBefore = atomic_load_explicit(&g_ioAccelReclaimPending, memory_order_acquire);
    const uint32_t evicted = gm_ios_staging_cache_evict_idle(&g_iosStagingCache, UINT64_MAX, true);
    /* Complete queued CFRelease -> vkFreeMemory -> kernel n1c_bo_free synchronously before OOM retry. */
    if ((evicted > 0u || pendingBefore > 0u) && g_ioAccelReclaimQ &&
        dispatch_get_specific(kIOAccelReclaimQKey) == NULL) {
        dispatch_sync(g_ioAccelReclaimQ, ^{});
    }
    return evicted + pendingBefore;
}

static BOOL gm_ioaccel_vram_import_vk_resources(MTLTextureDescriptor *d,
                                                const RDNA4Fmt *fmt,
                                                NSUInteger texW,
                                                NSUInteger texH,
                                                size_t pbpr,
                                                uint32_t iosId,
                                                uint32_t curSeed,
                                                uint32_t resId,
                                                BOOL wantStorageLin,
                                                gm_ioaccel_vram_val_t *outVal,
                                                BOOL *outImportIoctlFailed,
                                                uint32_t *outImportStatus) {
    if (outImportIoctlFailed) *outImportIoctlFailed = NO;
    if (outImportStatus) *outImportStatus = RDNA4N_IOACCEL_RES_OK;
    if (!outVal || !d || !fmt || resId == 0u) return NO;
    memset(outVal, 0, sizeof(*outVal));

    const BOOL writable = gm_ioaccel_vram_import_kernel_writable((uint32_t)d.usage) ? YES : NO;
    const BOOL gpuWritable = gm_ioaccel_vram_import_gpu_writable((uint32_t)d.usage) ? YES : NO;
    const BOOL expectCpu = (curSeed != 0u) || ((d.usage & MTLTextureUsageRenderTarget) == 0u);
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;

    VkImageUsageFlags linUsage = gm_ioaccel_vram_image_usage(
        writable ? true : false, wantStorageLin ? true : false);
    if (writable && RDNA4R.coreDev.feats.attachment_feedback_loop_layout) {
        linUsage |= VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
    }

    VkImageCreateFlags linFlags = 0u;
    if (d.usage & MTLTextureUsagePixelFormatView) {
        linFlags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    } else if (fmt->srgb != VK_FORMAT_UNDEFINED && d.usage == MTLTextureUsageUnknown) {
        linFlags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    }

    /* Chain VkImageFormatListCreateInfo for mutable sRGB/linear pairs (e.g. BGRA8/BGRA8_sRGB,
     * RGBA8/RGBA8_sRGB) so RADV keeps GFX12 DCC enabled across PixelFormatView clients and
     * WindowServer (avoiding cross-process existingDcc && !clientAllowsDcc rejections). */
    const gm_ioaccel_format_list_plan_t fmtListPlan =
        gm_ioaccel_format_list_plan(fmt->vk, fmt->srgb, linFlags, linUsage);
    VkImageFormatListCreateInfo fmtListCi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
        .viewFormatCount = fmtListPlan.format_count,
        .pViewFormats = fmtListPlan.formats,
    };

    static uint32_t g_ioAccelQfis[2] = { 0u, 0u };
    const BOOL concurrentImg = garnet_async_compute_use_concurrent_image(
        RDNA4R.asyncComputeOn ? 1 : 0, RDNA4R.qfi, RDNA4R.computeQfi, 0) ? YES : NO;
    if (concurrentImg) {
        g_ioAccelQfis[0] = RDNA4R.qfi;
        g_ioAccelQfis[1] = RDNA4R.computeQfi;
    }

    VkImageCreateInfo lic = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = (fmtListPlan.attach_format_list && (linFlags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT))
            ? &fmtListCi : NULL,
        .flags = linFlags,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt->vk,
        .extent = { (uint32_t)texW, (uint32_t)texH, 1u },
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = linUsage,
        .sharingMode = concurrentImg ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = concurrentImg ? 2u : 0u,
        .pQueueFamilyIndices = concurrentImg ? g_ioAccelQfis : NULL,
        .initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
    };

    /* Probe GFX12 SW_64KB_2D (and Inline DCC when radv_darwin_import_vram_bo_v2 is available)
     * before advertising ALLOW_TILED_64K_2D / ALLOW_DCC_64K_2D to the kernel so RADV never
     * rejects a format/usage combination on a kernel-tiled or DCC-compressed BO. */
    const uint32_t bpe = fmt->bpp ? (uint32_t)fmt->bpp : 4u;
    BOOL allowTiled = NO;
    BOOL allowDcc = NO;
    BOOL allowDcc256B = NO;
    BOOL allowDcc128B = NO;
    BOOL preferDcc128B = NO;
    VkImageCreateFlags tiledFlags = lic.flags;
    VkImageCreateFlags dcc256Flags = lic.flags;
    VkImageCreateFlags dcc128Flags = lic.flags;
    uint64_t tiledMinBytes = 0ull;
    if (g_ioAccelTiledScanoutEnabled && RDNA4R.drmModExt && vk->get_pd_image_format_properties2 &&
        gm_gfx12_64k_2d_layout((uint32_t)texW, (uint32_t)texH, bpe, NULL, NULL, &tiledMinBytes)) {
        VkPhysicalDeviceImageDrmFormatModifierInfoEXT tModQuery = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
            .pNext = (fmtListPlan.attach_format_list && (tiledFlags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT))
                ? &fmtListCi : NULL,
            .drmFormatModifier = GM_DRM_MOD_AMD_GFX12_64K_2D,
            .sharingMode = lic.sharingMode,
            .queueFamilyIndexCount = lic.queueFamilyIndexCount,
            .pQueueFamilyIndices = lic.pQueueFamilyIndices,
        };
        VkPhysicalDeviceImageFormatInfo2 tFmtQuery = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
            .pNext = &tModQuery,
            .format = lic.format,
            .type = lic.imageType,
            .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
            .usage = lic.usage,
            .flags = tiledFlags,
        };
        VkImageFormatProperties2 tFmtProps = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
        };
        VkResult tqr = vk->get_pd_image_format_properties2(RDNA4R.pd, &tFmtQuery, &tFmtProps);
        if (tqr != VK_SUCCESS && !(d.usage & MTLTextureUsagePixelFormatView) &&
            (tiledFlags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) {
            tiledFlags &= ~(VkImageCreateFlags)VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            tModQuery.pNext = NULL;
            tFmtQuery.flags = tiledFlags;
            tqr = vk->get_pd_image_format_properties2(RDNA4R.pd, &tFmtQuery, &tFmtProps);
        }
        if (tqr == VK_SUCCESS) {
            allowTiled = YES;
        }
        if (allowTiled && g_ioAccelDccScanoutEnabled && RDNA4R.radvImportVramBoV2 != NULL &&
            tiledMinBytes <= (UINT64_C(128) << 20)) {
            /* Prefer 128B max compressed block for GFX12 scanout DCC, matching RADV/DCN 4.01
             * scanout defaults; fall back to 256B if the format only advertises 256B. */
            dcc128Flags = tiledFlags;
            tModQuery.drmFormatModifier = GM_DRM_MOD_AMD_GFX12_64K_2D_DCC_128B;
            tModQuery.pNext = (fmtListPlan.attach_format_list && (dcc128Flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT))
                ? &fmtListCi : NULL;
            tFmtQuery.flags = dcc128Flags;
            VkResult dqr128 = vk->get_pd_image_format_properties2(RDNA4R.pd, &tFmtQuery, &tFmtProps);
            if (dqr128 != VK_SUCCESS && !(d.usage & MTLTextureUsagePixelFormatView) &&
                (dcc128Flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) {
                dcc128Flags &= ~(VkImageCreateFlags)VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
                tModQuery.pNext = NULL;
                tFmtQuery.flags = dcc128Flags;
                dqr128 = vk->get_pd_image_format_properties2(RDNA4R.pd, &tFmtQuery, &tFmtProps);
            }
            if (dqr128 == VK_SUCCESS) {
                allowDcc128B = YES;
                allowDcc = YES;
                preferDcc128B = YES;
            }
            if (!allowDcc128B) {
                dcc256Flags = tiledFlags;
                tModQuery.drmFormatModifier = GM_DRM_MOD_AMD_GFX12_64K_2D_DCC_256B;
                tModQuery.pNext = (fmtListPlan.attach_format_list && (dcc256Flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT))
                    ? &fmtListCi : NULL;
                tFmtQuery.flags = dcc256Flags;
                VkResult dqr = vk->get_pd_image_format_properties2(RDNA4R.pd, &tFmtQuery, &tFmtProps);
                if (dqr != VK_SUCCESS && !(d.usage & MTLTextureUsagePixelFormatView) &&
                    (dcc256Flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) {
                    dcc256Flags &= ~(VkImageCreateFlags)VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
                    tModQuery.pNext = NULL;
                    tFmtQuery.flags = dcc256Flags;
                    dqr = vk->get_pd_image_format_properties2(RDNA4R.pd, &tFmtQuery, &tFmtProps);
                }
                if (dqr == VK_SUCCESS) {
                    allowDcc256B = YES;
                    allowDcc = YES;
                }
            }
        }
    }

    struct rdna4n_ioaccel_res_import_in impIn;
    memset(&impIn, 0, sizeof(impIn));
    impIn.iosurface_id = iosId;
    impIn.ioaccel_resource_id = resId;
    impIn.cur_seed = curSeed;
    impIn.flags = (writable ? RDNA4N_IOACCEL_IMPORT_F_WRITABLE : 0u) |
                  (expectCpu ? RDNA4N_IOACCEL_IMPORT_F_EXPECT_CPU_CONTENTS : 0u) |
                  (allowTiled ? RDNA4N_IOACCEL_IMPORT_F_ALLOW_TILED_64K_2D : 0u) |
                  (allowDcc ? RDNA4N_IOACCEL_IMPORT_F_ALLOW_DCC_64K_2D : 0u) |
                  ((allowDcc && preferDcc128B) ? RDNA4N_IOACCEL_IMPORT_F_ALLOW_DCC_128B : 0u);
    impIn.width = (uint32_t)texW;
    impIn.height = (uint32_t)texH;
    impIn.bpr = (uint32_t)pbpr;

    struct rdna4n_ioaccel_res_import_out impOut;
    memset(&impOut, 0, sizeof(impOut));
    size_t impOutSz = sizeof(impOut);
    int rc = RDNA4R.radvRdna4nCall(RDNA4R.dev, RDNA4N_SEL_IOACCEL_RES_IMPORT,
                                   NULL, 0u, &impIn, sizeof(impIn),
                                   NULL, NULL, &impOut, &impOutSz);
    uint32_t swizzleMode = GM_IOACCEL_SWIZZLE_LINEAR;
    bool dccEnabled = false;
    uint32_t dccMaxBlk = GM_IOACCEL_DCC_BLK_256B;
    uint64_t drmModifier = GM_DRM_MOD_LINEAR;
    if (rc != 0 || impOutSz != sizeof(impOut) ||
        impOut.bo_handle == 0u ||
        !gm_ioaccel_import_select_modifier_ex(impOut.status, allowTiled ? true : false,
                                              allowDcc ? true : false,
                                              (uint32_t)texW, (uint32_t)texH, bpe,
                                              impOut.vram_pitch, impOut.bo_size,
                                              &swizzleMode, &dccEnabled, &dccMaxBlk, &drmModifier)) {
        if (outImportIoctlFailed) *outImportIoctlFailed = YES;
        if (outImportStatus && impOutSz == sizeof(impOut)) *outImportStatus = impOut.status;
        return NO;
    }

    /* Transfer bo_handle ownership immediately into RADV VkDeviceMemory so any
     * subsequent error cleans up via vkFreeMemory (zero session BO leaks). */
    VkDeviceMemory vramMem = VK_NULL_HANDLE;
    VkResult ir = VK_ERROR_FEATURE_NOT_PRESENT;
    if (dccEnabled) {
        if (RDNA4R.radvImportVramBoV2 != NULL) {
            ir = RDNA4R.radvImportVramBoV2(RDNA4R.dev, impOut.bo_handle, impOut.bo_size,
                                           gpuWritable ? true : false, true, &vramMem);
        }
    } else {
        ir = RDNA4R.radvImportVramBo(RDNA4R.dev, impOut.bo_handle, impOut.bo_size,
                                     gpuWritable ? true : false, &vramMem);
    }
    if (ir != VK_SUCCESS || vramMem == VK_NULL_HANDLE) return NO;

    VkImage img = VK_NULL_HANDLE;
    VkSubresourceLayout sl;
    memset(&sl, 0, sizeof(sl));
    VkMemoryRequirements mr;
    memset(&mr, 0, sizeof(mr));

    /* Create VkImage directly with the kernel-selected DRM format modifier (SW_64KB_2D + DCC,
     * SW_64KB_2D, or DRM_FORMAT_MOD_LINEAR) + kernel vram_pitch when supported. */
    if (RDNA4R.drmModExt && vk->get_pd_image_format_properties2) {
        BOOL modSupported = NO;
        if (swizzleMode == GM_IOACCEL_SWIZZLE_64KB_2D && dccEnabled) {
            if (dccMaxBlk == GM_IOACCEL_DCC_BLK_256B && allowDcc256B) {
                lic.flags = dcc256Flags;
                modSupported = YES;
            } else if (dccMaxBlk == GM_IOACCEL_DCC_BLK_128B && allowDcc128B) {
                lic.flags = dcc128Flags;
                modSupported = YES;
            } else {
                /* Cross-process existing DCC BO used the alternate block size (128B vs 256B); probe live. */
                VkImageCreateFlags altFlags = tiledFlags;
                VkPhysicalDeviceImageDrmFormatModifierInfoEXT dModQuery = {
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
                    .pNext = (fmtListPlan.attach_format_list && (altFlags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT))
                        ? &fmtListCi : NULL,
                    .drmFormatModifier = drmModifier,
                    .sharingMode = lic.sharingMode,
                    .queueFamilyIndexCount = lic.queueFamilyIndexCount,
                    .pQueueFamilyIndices = lic.pQueueFamilyIndices,
                };
                VkPhysicalDeviceImageFormatInfo2 dFmtQuery = {
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
                    .pNext = &dModQuery,
                    .format = lic.format,
                    .type = lic.imageType,
                    .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
                    .usage = lic.usage,
                    .flags = altFlags,
                };
                VkImageFormatProperties2 dFmtProps = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
                };
                VkResult dqr = vk->get_pd_image_format_properties2(RDNA4R.pd, &dFmtQuery, &dFmtProps);
                if (dqr != VK_SUCCESS && !(d.usage & MTLTextureUsagePixelFormatView) &&
                    (altFlags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) {
                    altFlags &= ~(VkImageCreateFlags)VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
                    dModQuery.pNext = NULL;
                    dFmtQuery.flags = altFlags;
                    dqr = vk->get_pd_image_format_properties2(RDNA4R.pd, &dFmtQuery, &dFmtProps);
                }
                if (dqr == VK_SUCCESS) {
                    lic.flags = altFlags;
                    modSupported = YES;
                }
            }
        } else if (swizzleMode == GM_IOACCEL_SWIZZLE_64KB_2D) {
            lic.flags = tiledFlags;
            modSupported = allowTiled;
        } else {
            VkPhysicalDeviceImageDrmFormatModifierInfoEXT modQuery = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
                .pNext = (fmtListPlan.attach_format_list && (lic.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT))
                    ? &fmtListCi : NULL,
                .drmFormatModifier = drmModifier,
                .sharingMode = lic.sharingMode,
                .queueFamilyIndexCount = lic.queueFamilyIndexCount,
                .pQueueFamilyIndices = lic.pQueueFamilyIndices,
            };
            VkPhysicalDeviceImageFormatInfo2 fmtQuery = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
                .pNext = &modQuery,
                .format = lic.format,
                .type = lic.imageType,
                .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
                .usage = lic.usage,
                .flags = lic.flags,
            };
            VkImageFormatProperties2 fmtProps = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
            };
            VkResult mqr = vk->get_pd_image_format_properties2(RDNA4R.pd, &fmtQuery, &fmtProps);
            if (mqr != VK_SUCCESS && !(d.usage & MTLTextureUsagePixelFormatView) &&
                (lic.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) {
                lic.flags &= ~(VkImageCreateFlags)VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
                modQuery.pNext = NULL;
                fmtQuery.flags = lic.flags;
                mqr = vk->get_pd_image_format_properties2(RDNA4R.pd, &fmtQuery, &fmtProps);
            }
            modSupported = (mqr == VK_SUCCESS) ? YES : NO;
        }
        if (modSupported) {
            VkSubresourceLayout planeLayout = {
                .offset = 0u,
                .size = 0u,
                .rowPitch = (VkDeviceSize)impOut.vram_pitch,
            };
            VkImageDrmFormatModifierExplicitCreateInfoEXT modInfo = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
                .pNext = (fmtListPlan.attach_format_list && (lic.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT))
                    ? &fmtListCi : NULL,
                .drmFormatModifier = drmModifier,
                .drmFormatModifierPlaneCount = 1u,
                .pPlaneLayouts = &planeLayout,
            };
            VkImageCreateInfo explicitIc = lic;
            explicitIc.pNext = &modInfo;
            explicitIc.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
            if (vk->create_image(RDNA4R.dev, &explicitIc, NULL, &img) == VK_SUCCESS &&
                img != VK_NULL_HANDLE) {
                VkImageSubresource explicitSr = { VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0u, 0u };
                vk->get_image_subresource_layout(RDNA4R.dev, img, &explicitSr, &sl);
                rdna4_requirements2(VK_NULL_HANDLE, img, &mr, NULL, NULL, YES);
            }
        }
    }

    /* RADV VK_EXT_image_drm_format_modifier is unconditional on 0.3.0; fail closed without
     * legacy VK_IMAGE_TILING_LINEAR fallback if explicit DRM modifier creation did not succeed. */

    if (img != VK_NULL_HANDLE && sl.offset == 0u &&
        sl.rowPitch == (VkDeviceSize)impOut.vram_pitch &&
        mr.size > 0u && mr.size <= impOut.bo_size &&
        vk->bind_image_memory(RDNA4R.dev, img, vramMem, 0u) == VK_SUCCESS) {
        MTLTextureSwizzleChannels swz = gm_descriptor_swizzle(d);
        VkComponentMapping cm = rdna4_view_map(fmt, swz);
        VkImageView view = VK_NULL_HANDLE;
        VkImageViewCreateInfo vci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = img,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = fmt->vk,
            .components = cm,
            .subresourceRange = {
                .aspectMask = fmt->viewAspect,
                .baseMipLevel = 0u,
                .levelCount = 1u,
                .baseArrayLayer = 0u,
                .layerCount = 1u,
            },
        };
        if (rdna4_create_image_view(&vci, linUsage, lic.flags, fmt, &view) == VK_SUCCESS &&
            view != VK_NULL_HANDLE) {
            outVal->vram_mem = vramMem;
            outVal->img = img;
            outVal->view = view;
            outVal->ioaccel_resource_id = resId;
            outVal->bo_handle = impOut.bo_handle;
            outVal->bo_size = impOut.bo_size;
            outVal->vram_pitch = impOut.vram_pitch;
            outVal->swizzle_mode = swizzleMode;
            outVal->drm_modifier = drmModifier;
            outVal->vk_usage = linUsage;
            outVal->image_flags = lic.flags;
            outVal->view_swz = !rdna4_is_identity_map(&cm);
            outVal->pageon_done = gm_ioaccel_import_status_pageon_done(impOut.status);
            outVal->layout = VK_IMAGE_LAYOUT_PREINITIALIZED;
            outVal->synced_seed = impOut.synced_seed;
            outVal->sync_fence_token = impOut.fence_export_token;
            outVal->sync_fence_val = impOut.fence_value;
            return YES;
        }
    }

    if (img != VK_NULL_HANDLE) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
    } else {
        RDNA4LOG_DIAG_RL("ioaccel-import: DRM_FORMAT_MODIFIER create_image failed iosId=%u %lux%lu mod=0x%llx flags=0x%x fmtList=%d usage=0x%x",
                         iosId, (unsigned long)texW, (unsigned long)texH,
                         (unsigned long long)drmModifier, (unsigned)lic.flags,
                         fmtListPlan.attach_format_list ? 1 : 0, (unsigned)linUsage);
    }
    if (vk->free_memory) {
        vk->free_memory(RDNA4R.dev, vramMem, NULL);
    }
    return NO;
}

/* Informal descriptor contract for macOS 26 MTLTextureViewDescriptor so
 * min_darwin_kernel=24 builds never hard-link OBJC_CLASS_$_MTLTextureViewDescriptor. */
@protocol GarnetMTLTextureViewDescriptor <NSObject>
@optional
@property (readonly, nonatomic) MTLPixelFormat pixelFormat;
@property (readonly, nonatomic) MTLTextureType textureType;
@property (readonly, nonatomic) NSRange levelRange;
@property (readonly, nonatomic) NSRange sliceRange;
@property (readonly, nonatomic) NSRange levels;
@property (readonly, nonatomic) NSRange slices;
@property (readonly, nonatomic) MTLTextureSwizzleChannels swizzle;
@end

@implementation RDNA4Texture

+ (void)load {
    const char *n[] = { "MTLTexture", "MTLTextureSPI", "MTLResource", "MTLResourceSPI", "MTLAllocation" };
    rdna4_add_protocols(self, n, sizeof(n) / sizeof(n[0]), "RDNA4Texture");
}

- (instancetype)initGarnetStandinWithDevice:(id)dev {
    if (dev != nil && [MTLIOAccelResource instancesRespondToSelector:@selector(initStandinWithDevice:)]) {
        self = [super initStandinWithDevice:dev];
    } else {
        self = [super init];
    }
    return self;
}

- (instancetype)init {
    return [self initGarnetStandinWithDevice:nil];
}

- (void)gmPopulateDescFields:(MTLTextureDescriptor *)d heap:(RDNA4Heap *)heap {
    _tt = d.textureType;
    _pf = d.pixelFormat;
    _fmt = gm_fmt_for_desc(d);
    _w = d.width ?: 1u;
    _h = d.height ?: 1u;
    _d = d.depth ?: 1u;
    _mips = d.mipmapLevelCount ?: 1u;
    _arr = d.arrayLength ?: 1u;
    if (_tt == MTLTextureTypeCube || _tt == MTLTextureTypeCubeArray) _arr *= 6u;
    _layers = (uint32_t)_arr;
    _levels = _mips;
    _depth = _d;
    _samples = d.sampleCount ?: 1u;
    _gmUsage = d.usage;
    _sm = d.storageMode;
    _opts = d.resourceOptions;
    _swz = gm_descriptor_swizzle(d);
    _swizzlePacked = gm_pack_swizzle(_swz);
    _allowGpuOpt = [d respondsToSelector:@selector(allowGPUOptimizedContents)] ? d.allowGPUOptimizedContents : YES;
    _aspects = _fmt ? _fmt->viewAspect : VK_IMAGE_ASPECT_COLOR_BIT;
    _hpHeap = heap;
    _resUid = rdna4_resource_uid(NULL);
    _purgeState = GM_PURGEABLE_NON_VOLATILE;
    _layout = VK_IMAGE_LAYOUT_UNDEFINED;
    gm_sync_ioaccel_super_ivars(self);
}

#ifdef VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME
static pthread_once_t g_hicEnvOnce = PTHREAD_ONCE_INIT;
static const char    *g_hicNoEnv = NULL;
static const char    *g_hicEnv = NULL;
static uint64_t       g_hicReadMaxBytes = GARNET_HIC_DEFAULT_READ_MAX_BYTES;

static void gm_hic_env_init_once(void) {
    g_hicNoEnv = getenv("GARNET_NO_HIC");
    g_hicEnv = getenv("GARNET_HIC");
    g_hicReadMaxBytes = garnet_radv_v021_hic_read_max_bytes(getenv("GARNET_HIC_READ_MAX_KB"));
}

static BOOL gm_hic_runtime_enabled(void) {
    if (rdna4_is_ws() || RDNA4R.coreDev.is_ws) return NO;
    if (!RDNA4R.ok || !RDNA4R.coreDev.feats.host_image_copy) return NO;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->get_pd_format_properties2 || !vk->copy_memory_to_image ||
        !vk->copy_image_to_memory || !vk->transition_image_layout) {
        return NO;
    }
    pthread_once(&g_hicEnvOnce, gm_hic_env_init_once);
    return garnet_radv_v021_hic_runtime_allowed(0, 1, RDNA4R.coreDev.bar.full_bar ? 1 : 0,
                                                g_hicNoEnv, g_hicEnv) ? YES : NO;
}

static uint64_t gm_hic_read_max_bytes(void) {
    pthread_once(&g_hicEnvOnce, gm_hic_env_init_once);
    return g_hicReadMaxBytes;
}

static BOOL gm_tex_hic_enabled(RDNA4Texture *tex) {
    if (!tex) return NO;
    RDNA4Texture *root = gm_tex_root(tex);
    if (!root || root->_img == VK_NULL_HANDLE) return NO;
    if (root->_ios || root->_parentBuf || root->_hpHeap || [tex rdna4IsTexel]) return NO;
    if ((root->_vkUsage & VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT) == 0u) return NO;
    return (tex->_fmt && root->_fmt && tex->_fmt->vk == root->_fmt->vk) ? YES : NO;
}

static BOOL gm_hic_prepare_image(RDNA4Texture *tex, BOOL isWrite, VkImageLayout *outLay) {
    if (!tex || !outLay || !gm_hic_runtime_enabled()) return NO;
    RDNA4Texture *root = gm_tex_root(tex);
    if (!root || root->_img == VK_NULL_HANDLE) return NO;
    const bool gpuDirty = atomic_load_explicit(&root->_gpuDirty, memory_order_acquire);
    /* Fall back to GPU staging readback when the GPU recently wrote the image so
     * UMQ submissions without a kernel HDP read-cache invalidate never observe stale BAR0 lines. */
    if (!isWrite && gpuDirty) return NO;

    const VkImageLayout cur = root->_layout;
    VkImageLayout targetLay = cur;
    const garnet_hic_layout_action_t act = garnet_radv_v021_hic_layout_action(
        cur, isWrite ? 1 : 0, RDNA4R.unifiedLayouts ? 1 : 0, &targetLay);
    if (act == GARNET_HIC_LAY_FALLBACK) return NO;

    /* Always drain pending async recycled-VRAM zero-fills before CPU host image transitions or copies. */
    rdna4_mem_zero_drain();
    /* Drain in-flight GPU work before host transition/transfer when the image may be in use. */
    if (cur != VK_IMAGE_LAYOUT_UNDEFINED || gpuDirty || root->_writtenDirty || !isWrite) {
        const uint64_t subSer = atomic_load_explicit(&RDNA4P.core.submitted_serial, memory_order_acquire);
        const uint64_t compSer = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
        if (subSer > compSer && !rdna4_fence_wait_serial(subSer, 5000000000ULL)) {
            return NO;
        }
    }

    if (act == GARNET_HIC_LAY_TRANSITION) {
        const RDNA4Fmt *rf = rdna4_fmt(root->_pf);
        const VkImageAspectFlags asp = rf ? rf->barrierAspect : VK_IMAGE_ASPECT_COLOR_BIT;
        const VkHostImageLayoutTransitionInfoEXT ti = {
            .sType = VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO_EXT,
            .image = root->_img,
            .oldLayout = cur,
            .newLayout = targetLay,
            .subresourceRange = {
                .aspectMask = asp,
                .baseMipLevel = 0u,
                .levelCount = (uint32_t)(root->_mips ? root->_mips : 1u),
                .baseArrayLayer = 0u,
                .layerCount = (uint32_t)(root->_arr ? root->_arr : 1u),
            },
        };
        if (RDNA4R.coreDev.vk.transition_image_layout(RDNA4R.dev, 1u, &ti) != VK_SUCCESS) {
            return NO;
        }
        root->_layout = targetLay;
        tex->_layout = targetLay;
        if (root->_layoutTracker.image != root->_img) {
            gm_dr_tracker_init(&root->_layoutTracker, root->_img, asp,
                               gm_dr_unified_layouts_enabled(&RDNA4R.coreDev));
        }
        gm_dr_tracker_note_use(&root->_layoutTracker, targetLay,
                               isWrite ? GM_LAYOUT_USE_HOST_WRITE : GM_LAYOUT_USE_TRANSFER_SRC);
        if (isWrite) root->_writtenDirty = YES;
    }
    *outLay = targetLay;
    return YES;
}
#endif

- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d
                          heap:(RDNA4Heap *)heap allowHIC:(BOOL)allowHIC
                      skipZero:(BOOL)skipZero error:(NSError **)err {
    self = [self initGarnetStandinWithDevice:dev];
    if (!self || !d) return nil;
    _dev = dev;
    [self gmPopulateDescFields:d heap:heap];

    RDNA4HeapImagePlan plan;
    if (!rdna4_heap_image_plan_make(d, heap != nil, &plan, err)) return nil;
    _vkUsage = plan.create.usage;
    _imageFlags = plan.create.flags;
    _hasStorageUsage = plan.wantSt;
    if (!RDNA4R.ok) (void)rdna4_radv_open(NULL);
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_image) {
        if (err) *err = rdna4_err(50, @"RADV Vulkan backend unavailable for texture");
        return nil;
    }
    {
        const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
        VkImage image = VK_NULL_HANDLE;
        BOOL hicAllocated = NO;
#ifdef VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME
        if (allowHIC && !heap && gm_hic_runtime_enabled()) {
            VkFormatProperties3 fp3 = { .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3 };
            VkFormatProperties2 fp2 = { .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &fp3 };
            vk->get_pd_format_properties2(RDNA4R.pd, plan.fmt->vk, &fp2);
            const int fmtHic = (fp3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT_EXT) != 0 ? 1 : 0;
            const garnet_hic_tex_caps_t hicCaps = {
                .hic_enabled = 1,
                .full_bar = RDNA4R.coreDev.bar.full_bar ? 1 : 0,
                .storage_mode_shared_or_managed = (_sm == MTLStorageModeShared || _sm == MTLStorageModeManaged) ? 1 : 0,
                .sample_count = (int)(plan.samples ? plan.samples : 1u),
                .is_depth_stencil = plan.isDS ? 1 : 0,
                .is_iosurface = 0,
                .is_buf_linear = 0,
                .is_sparse = 0,
                .is_heap_backed = 0,
                .is_texel_buf = (_tt == MTLTextureTypeTextureBuffer) ? 1 : 0,
                .fmt_supports_host_transfer = fmtHic,
            };
            if (garnet_radv_v021_hic_tex_eligible(&hicCaps)) {
                VkImageCreateInfo hicCi = plan.create;
                hicCi.usage |= VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT;
                VkImageFormatProperties ifp;
                memset(&ifp, 0, sizeof(ifp));
                const BOOL fmtOk = !vk->get_pd_image_format_properties ||
                    vk->get_pd_image_format_properties(RDNA4R.pd, hicCi.format, hicCi.imageType,
                                                       hicCi.tiling, hicCi.usage, hicCi.flags, &ifp) == VK_SUCCESS;
                VkImage hicImg = VK_NULL_HANDLE;
                if (fmtOk && vk->create_image(RDNA4R.dev, &hicCi, NULL, &hicImg) == VK_SUCCESS) {
                    VkMemoryRequirements hicMr;
                    memset(&hicMr, 0, sizeof(hicMr));
                    BOOL hicPrefDed = NO, hicReqDed = NO;
                    rdna4_requirements2(VK_NULL_HANDLE, hicImg, &hicMr, &hicPrefDed, &hicReqDed, YES);
                    int hicMt = rdna4_find_mem(hicMr.memoryTypeBits,
                                               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
                    BOOL hicDed = hicReqDed || (hicPrefDed && hicMr.size > GM_POOL_SUBALLOC_MAX_BYTES);
                    BOOL hicAcq = (hicMt >= 0 && rdna4_mem_alloc((uint32_t)hicMt, hicMr, YES, hicDed,
                                                                 VK_NULL_HANDLE, hicImg, &_mem) == VK_SUCCESS);
                    if (!hicAcq && hicDed && !hicReqDed) {
                        hicAcq = (hicMt >= 0 && rdna4_mem_alloc((uint32_t)hicMt, hicMr, YES, NO,
                                                                VK_NULL_HANDLE, hicImg, &_mem) == VK_SUCCESS);
                    }
                    const BOOL hicReused = hicAcq && (_mem.core.reused ? YES : NO);
                    BOOL hicZeroGpu = NO;
                    if (hicAcq && rdna4_mem_zero_reused_ex(&_mem, YES, &hicZeroGpu) &&
                        vk->bind_image_memory(RDNA4R.dev, hicImg, _mem.mem, _mem.off) == VK_SUCCESS) {
                        image = hicImg;
                        plan.create.usage = hicCi.usage;
                        _vkUsage = hicCi.usage;
                        hicAllocated = YES;
                        if (hicReused) {
                            if (hicZeroGpu) {
                                /* GPU vkCmdFillBuffer wrote VRAM directly: mark _gpuDirty so
                                 * immediate HIC readbacks use GPU staging instead of stale BAR0 HDP lines. */
                                atomic_store_explicit(&_gpuDirty, true, memory_order_release);
                            } else {
                                if (_mem.map && _mem.size >= sizeof(uint32_t)) {
                                    volatile uint32_t *bar0 = (volatile uint32_t *)_mem.map;
                                    uint32_t bar0Flush = *bar0;
                                    (void)bar0Flush;
                                }
                                atomic_thread_fence(memory_order_seq_cst);
                                atomic_store_explicit(&_hicHostDirty, true, memory_order_release);
                                (void)gm_vk_note_hic_host_write(&RDNA4R.coreDev);
                            }
                        }
                    } else {
                        rdna4_mem_free(&_mem);
                        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, hicImg, NULL);
                    }
                }
            }
        }
#else
        (void)allowHIC;
#endif
        if (!hicAllocated) {
            if (vk->create_image(RDNA4R.dev, &plan.create, NULL, &image) != VK_SUCCESS) return nil;
            VkMemoryRequirements mr;
            BOOL prefersDedicated = NO, requiresDedicated = NO;
            rdna4_requirements2(VK_NULL_HANDLE, image, &mr, &prefersDedicated, &requiresDedicated, YES);

            if (heap) {
                if (![heap rdna4EnsureBackingReady]) {
                    vk->destroy_image(RDNA4R.dev, image, NULL);
                    return nil;
                }
                const BOOL autoHeap = (heap->_type == MTLHeapTypeAutomatic);
                uint64_t off = 0, aid = 0;
                bool reused = false;
                uint64_t align = (uint64_t)(mr.alignment ?: 4096u);
                uint64_t gran = RDNA4R.ok ? (uint64_t)RDNA4R.lim.bufferImageGranularity : 1ull;
                if (gran > align && gm_is_pow2_u64(gran)) align = gran;
                uint64_t allocSz = (uint64_t)mr.size;
                if (autoHeap) {
                    const uint64_t fillAlign = rdna4_private_fill_align();
                    if (fillAlign > align && gm_is_pow2_u64(fillAlign)) align = fillAlign;
                    if (fillAlign > 1ull) {
                        uint64_t padded = gm_align_up_u64(allocSz, fillAlign);
                        if (padded >= allocSz && padded <= (uint64_t)heap->_size) allocSz = padded;
                    }
                }
                RDNA4Mem slice;
                memset(&slice, 0, sizeof(slice));
                pthread_mutex_lock(&heap->_allocMu);
                bool allocOk = (heap->_backing.mem != VK_NULL_HANDLE) &&
                               gm_heap_alloc_ext_ex(&heap->_alloc, (uint64_t)mr.size, allocSz,
                                                    align, &off, &aid, &reused);
                if (allocOk) slice = heap->_backing;
                pthread_mutex_unlock(&heap->_allocMu);
                if (!allocOk) {
                    gm_memory_pool_reap(&RDNA4P.core,
                                        atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire),
                                        rdna4_now());
                    pthread_mutex_lock(&heap->_allocMu);
                    allocOk = (heap->_backing.mem != VK_NULL_HANDLE) &&
                              gm_heap_alloc_ext_ex(&heap->_alloc, (uint64_t)mr.size, allocSz,
                                                   align, &off, &aid, &reused);
                    if (allocOk) slice = heap->_backing;
                    pthread_mutex_unlock(&heap->_allocMu);
                }
                if (allocOk && autoHeap && reused && slice.mem != VK_NULL_HANDLE) {
                    slice.off += (VkDeviceSize)off;
                    slice.size = (VkDeviceSize)allocSz;
                    slice.map = slice.map ? ((uint8_t *)slice.map + off) : NULL;
                    slice.core.offset = slice.off;
                    slice.core.size = slice.size;
                    slice.core.reused = true;
                    BOOL usedGpu = NO;
                    if (!rdna4_mem_zero_reused_ex(&slice, NO, &usedGpu)) {
                        allocOk = false;
                    } else if (!usedGpu && slice.devLocal && slice.map) {
                        atomic_store_explicit(&_hicHostDirty, true, memory_order_release);
                    }
                } else if (allocOk) {
                    slice.off += (VkDeviceSize)off;
                }
                if (!allocOk ||
                    vk->bind_image_memory(RDNA4R.dev, image, slice.mem, slice.off) != VK_SUCCESS) {
                    if (aid) {
                        pthread_mutex_lock(&heap->_allocMu);
                        gm_heap_alloc_free(&heap->_alloc, aid);
                        pthread_mutex_unlock(&heap->_allocMu);
                    }
                    vk->destroy_image(RDNA4R.dev, image, NULL);
                    return nil;
                }
                _hpOff = (NSUInteger)off;
                _hpSize = (NSUInteger)mr.size;
                _heapAllocId = aid;
                [heap rdna4TrackResource:self];
                _trackedHeapTex = YES;
            } else {
                int mt = -1;
                BOOL usesLazyMem = NO;
                if (_sm == MTLStorageModeMemoryless) {
                    gm_memoryless_req_t mreq = {
                        .storage_mode = GM_MTL_STORAGE_MEMORYLESS,
                        .requested_usage = plan.create.usage,
                        .memory_type_bits = mr.memoryTypeBits,
                        .sample_count = (uint32_t)(_samples ?: 1u),
                        .is_depth_stencil = plan.isDS ? true : false,
                        .allow_input_attachment = gm_dr_local_read_enabled(&RDNA4R.coreDev),
                        .allow_feedback_loop = (!plan.isDS && RDNA4R.coreDev.feats.attachment_feedback_loop_layout),
                    };
                    gm_memoryless_plan_t mplan;
                    if (gm_memoryless_plan(&RDNA4R.mp, &mreq, &mplan) && mplan.valid) {
                        mt = mplan.memory_type_index;
                        _memoryless = YES;
                        usesLazyMem = mplan.uses_lazy_memory ? YES : NO;
                    }
                }
                if (mt < 0) {
                    mt = rdna4_find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                }
                BOOL dedicated = requiresDedicated || (prefersDedicated && mr.size > GM_POOL_SUBALLOC_MAX_BYTES);
                BOOL acquired = (mt >= 0 && rdna4_mem_alloc((uint32_t)mt, mr, NO, dedicated, VK_NULL_HANDLE, image, &_mem) == VK_SUCCESS);
                if (!acquired && dedicated && !requiresDedicated) {
                    acquired = (mt >= 0 && rdna4_mem_alloc((uint32_t)mt, mr, NO, NO, VK_NULL_HANDLE, image, &_mem) == VK_SUCCESS);
                }
                const BOOL shouldZero = gm_texture_should_zero_reused(skipZero ? true : false,
                                                                      usesLazyMem ? true : false) ? YES : NO;
                BOOL zeroUsedGpu = NO;
                if (!acquired || (shouldZero && !rdna4_mem_zero_reused_ex(&_mem, NO, &zeroUsedGpu)) ||
                    vk->bind_image_memory(RDNA4R.dev, image, _mem.mem, _mem.off) != VK_SUCCESS) {
                    rdna4_mem_free(&_mem);
                    vk->destroy_image(RDNA4R.dev, image, NULL);
                    return nil;
                }
                if (shouldZero && _mem.core.reused && !zeroUsedGpu && _mem.devLocal && _mem.map) {
                    atomic_store_explicit(&_hicHostDirty, true, memory_order_release);
                }
            }
        }
        {
            VkImageViewCreateInfo vci = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .image = image,
                .viewType = gm_mtl_to_vk_view_type(_tt),
                .format = plan.fmt->vk,
                .components = rdna4_view_map(plan.fmt, _swz),
                .subresourceRange = {
                    .aspectMask = plan.fmt->viewAspect,
                    .baseMipLevel = 0u,
                    .levelCount = (uint32_t)(_mips ? _mips : 1u),
                    .baseArrayLayer = 0u,
                    .layerCount = (uint32_t)(_arr ? _arr : 1u),
                },
            };
            VkImageView view = VK_NULL_HANDLE;
            const VkResult vr = rdna4_create_image_view(&vci, plan.create.usage, plan.create.flags, plan.fmt, &view);
            if (!gm_render_image_view_ready(vr, view)) {
                if (heap) {
                    if (_trackedHeapTex) {
                        [(RDNA4Heap *)heap rdna4UntrackTexture];
                        _trackedHeapTex = NO;
                    }
                    uint64_t aid = __atomic_exchange_n(&_heapAllocId, 0ull, __ATOMIC_ACQ_REL);
                    if (aid) {
                        pthread_mutex_lock(&heap->_allocMu);
                        gm_heap_alloc_free(&heap->_alloc, aid);
                        pthread_mutex_unlock(&heap->_allocMu);
                    }
                } else {
                    rdna4_mem_free(&_mem);
                }
                if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, image, NULL);
                if (err) *err = rdna4_err(36, @"vkCreateImageView failed");
                return nil;
            }
            _img = image;
            _view = view;
            gm_dr_tracker_init(&_layoutTracker, _img, _aspects,
                               gm_dr_unified_layouts_enabled(&RDNA4R.coreDev));
        }
    }
    return self;
}

- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d heap:(RDNA4Heap *)heap error:(NSError **)err {
    return [self initWithDevice:dev descriptor:d heap:heap allowHIC:(heap == nil) skipZero:NO error:err];
}

- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d heap:(RDNA4Heap *)heap
               placementOffset:(NSUInteger)offset error:(NSError **)err {
    self = [self initGarnetStandinWithDevice:dev];
    if (!self || !heap || !d) return nil;
    _dev = dev;
    [self gmPopulateDescFields:d heap:heap];

    RDNA4HeapImagePlan plan;
    if (!rdna4_heap_image_plan_make(d, YES, &plan, err)) return nil;
    _vkUsage = plan.create.usage;
    _imageFlags = plan.create.flags;
    _hasStorageUsage = plan.wantSt;
    if (!RDNA4R.ok) (void)rdna4_radv_open(NULL);
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_image || heap->_backing.mem == VK_NULL_HANDLE)
        return nil;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    VkImage image = VK_NULL_HANDLE;
    if (vk->create_image(RDNA4R.dev, &plan.create, NULL, &image) != VK_SUCCESS) return nil;
    VkMemoryRequirements mr;
    BOOL requiresDedicated = NO;
    rdna4_requirements2(VK_NULL_HANDLE, image, &mr, NULL, &requiresDedicated, YES);
    uint64_t align = mr.alignment ? (uint64_t)mr.alignment : 4096ull;
    uint64_t gran = (RDNA4R.ok && RDNA4R.lim.bufferImageGranularity)
        ? (uint64_t)RDNA4R.lim.bufferImageGranularity : 1ull;
    if (requiresDedicated ||
        !gm_heap_validate_placement_range((uint64_t)heap->_size, (uint64_t)offset,
                                          (uint64_t)mr.size, align, gran) ||
        heap->_backing.mt >= 32u || (mr.memoryTypeBits & (1u << heap->_backing.mt)) == 0u) {
        vk->destroy_image(RDNA4R.dev, image, NULL);
        return nil;
    }
    if (vk->bind_image_memory(RDNA4R.dev, image, heap->_backing.mem,
                              heap->_backing.off + (VkDeviceSize)offset) != VK_SUCCESS) {
        vk->destroy_image(RDNA4R.dev, image, NULL);
        return nil;
    }
    {
        VkImageViewCreateInfo vci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = image,
            .viewType = gm_mtl_to_vk_view_type(_tt),
            .format = plan.fmt->vk,
            .components = rdna4_view_map(plan.fmt, _swz),
            .subresourceRange = {
                .aspectMask = plan.fmt->viewAspect,
                .baseMipLevel = 0u,
                .levelCount = (uint32_t)(_mips ? _mips : 1u),
                .baseArrayLayer = 0u,
                .layerCount = (uint32_t)(_arr ? _arr : 1u),
            },
        };
        VkImageView view = VK_NULL_HANDLE;
        const VkResult vr = rdna4_create_image_view(&vci, plan.create.usage, plan.create.flags, plan.fmt, &view);
        if (!gm_render_image_view_ready(vr, view)) {
            if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, image, NULL);
            if (err) *err = rdna4_err(36, @"vkCreateImageView failed");
            return nil;
        }
        _hpOff = offset;
        _hpSize = (NSUInteger)mr.size;
        _heapAllocId = [heap rdna4TrackPlacementOffset:(uint64_t)offset extent:(uint64_t)mr.size reqSize:(uint64_t)mr.size];
        [heap rdna4TrackResource:self];
        _trackedHeapTex = YES;
        _img = image;
        _view = view;
    }
    return self;
}

- (instancetype)initGarnetStandinWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d
                                  iosurface:(IOSurfaceRef)iosurface plane:(NSUInteger)plane {
    if (!d || !iosurface || !gm_descriptor_swizzle_valid(d)) return nil;
    const size_t planeCount = IOSurfaceGetPlaneCount(iosurface);
    if (plane >= (planeCount ?: 1u) || d.textureType != MTLTextureType2D ||
        d.depth != 1u || d.arrayLength != 1u || d.mipmapLevelCount != 1u || d.sampleCount != 1u)
        return nil;
    size_t pw = 0u, ph = 0u, pbpr = 0u, pbpe = 0u;
    gm_ios_plane_geometry(iosurface, plane, &pw, &ph, &pbpr, &pbpe, NULL);
    const size_t allocSz = IOSurfaceGetAllocSize(iosurface);
    size_t initPlaneOffset = 0u;
    if (IOSurfaceLock(iosurface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess) {
        const uintptr_t lockedSurfBase = (uintptr_t)IOSurfaceGetBaseAddress(iosurface);
        const uintptr_t lockedPlaneBase = (uintptr_t)((planeCount > 0u)
            ? IOSurfaceGetBaseAddressOfPlane(iosurface, plane)
            : (void *)lockedSurfBase);
        (void)IOSurfaceUnlock(iosurface, kIOSurfaceLockReadOnly, NULL);
        if (lockedPlaneBase && (!lockedSurfBase || lockedPlaneBase < lockedSurfBase)) {
            RDNA4LOG_WARN("ios-standin: invalid plane base iosId=%u plane=%lu base=%p pbase=%p %lux%lu pf=%lu",
                          IOSurfaceGetID(iosurface), (unsigned long)plane,
                          (void *)lockedSurfBase, (void *)lockedPlaneBase,
                          (unsigned long)d.width, (unsigned long)d.height, (unsigned long)d.pixelFormat);
            return nil;
        }
        if (lockedPlaneBase && lockedSurfBase) {
            initPlaneOffset = (size_t)(lockedPlaneBase - lockedSurfBase);
        }
    }
    if (pw > UINT32_MAX || ph > UINT32_MAX ||
        d.width > UINT32_MAX || d.height > UINT32_MAX || pbpe > UINT32_MAX) {
        RDNA4LOG_WARN("ios-standin: plane dims out of range iosId=%u plane=%lu %zux%zu tex=%lux%lu bpe=%zu",
                      IOSurfaceGetID(iosurface), (unsigned long)plane, pw, ph,
                      (unsigned long)d.width, (unsigned long)d.height, pbpe);
        return nil;
    }

    /* Prepare metadata first so WindowServer OPTIMAL VRAM or linear host-import can bind cleanly. */
    self = [self initGarnetStandinWithDevice:dev];
    if (!self) return nil;
    _dev = dev;
    [self gmPopulateDescFields:d heap:nil];
    const gm_plane_geom_t geom = {
        .width = (uint32_t)pw, .height = (uint32_t)ph,
        .bytes_per_row = pbpr, .offset = initPlaneOffset,
        .total_bytes = allocSz, .bytes_per_element = (uint32_t)pbpe,
        .texture_width = (uint32_t)d.width, .texture_height = (uint32_t)d.height,
    };
    uint64_t stageSz = 0u;
    if (!_fmt || (_fmt->flags & RDNA4F_BC) || rdna4_fmt_ds(_pf) ||
        !gm_plane_validate(&geom, _fmt->bpp, &stageSz)) {
        RDNA4LOG_WARN("ios-standin: validate failed iosId=%u plane=%lu %lux%lu pf=%lu bpr=%zu bpe=%zu off=%zu alloc=%zu",
                      IOSurfaceGetID(iosurface), (unsigned long)plane,
                      (unsigned long)d.width, (unsigned long)d.height,
                      (unsigned long)_pf, pbpr, pbpe, initPlaneOffset, allocSz);
        return nil;
    }
    CFRetain(iosurface);
    _ios = iosurface;
    _iosId = IOSurfaceGetID(iosurface);
    _iosPlane = plane;
    _iosBpr = pbpr;
    _disp = rdna4_classify_disp_surface(iosurface, _gmUsage, _w, _h, plane);
    gm_sync_ioaccel_super_ivars(self);

    BOOL boundSpecial = NO;
    /* Cached IOSurface images are keyed by Metal format and use its default Vulkan format. */
    const BOOL cacheFmt = _pf != MTLPixelFormatA8Unorm || _fmt == rdna4_fmt(_pf);

    /* 1. WindowServer Class-2 OPTIMAL VRAM pool (non-_disp intermediates only; _disp uses
     * unified ioaccel_vram or falls back directly to generic host_import CPU staging). */
    if (!RDNA4R.ok) (void)rdna4_radv_open(NULL);
    if (cacheFmt && !_disp && rdna4_is_ws() && RDNA4R.ok && rdna4_vs_try_bind(self, NULL)) {
        _vsOwned = YES;
        boundSpecial = YES;
    }

    /* 2. Zero-copy linear host-pointer import when page-aligned and format supports linear tiling.
     * Compute-writable (MTLTextureUsageShaderWrite) and RenderTarget IOSurfaces take host_import
     * (OPTIMAL VRAM + staging + writeback) so shader writes don't fail or miss host publication. */
    if (!boundSpecial && cacheFmt && RDNA4R.ok && RDNA4R.coreDev.feats.external_memory_host &&
        _fmt && !(_fmt->flags & RDNA4F_BC) && !rdna4_fmt_ds(_pf) &&
        !_disp && !gm_mtl_usage_allows_write((uint32_t)_gmUsage) &&
        IOSurfaceLock(iosurface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess) {
        void *lockedSurfBase = IOSurfaceGetBaseAddress(iosurface);
        void *lockedPlaneBase = (planeCount > 0u)
            ? IOSurfaceGetBaseAddressOfPlane(iosurface, plane)
            : lockedSurfBase;
        size_t lockedPlaneOffset = 0u;
        if (gm_ios_standin_locked_import_ok((uintptr_t)lockedSurfBase, (uintptr_t)lockedPlaneBase,
                                            stageSz, allocSz, &lockedPlaneOffset)) {
            const size_t importBytes = allocSz - lockedPlaneOffset;
            if (importBytes >= 4096u) {
                VkImage linImg = VK_NULL_HANDLE;
                VkDeviceMemory linMem = VK_NULL_HANDLE;
                BOOL linInited = NO;
                if (rdna4_linimg_acquire_hostptr_ex(iosurface, (uint32_t)plane, lockedPlaneBase, importBytes,
                                                    (uint32_t)_w, (uint32_t)_h, (uint32_t)_pf,
                                                    (uint32_t)_iosBpr, &linImg, &linMem, &linInited) &&
                    linImg != VK_NULL_HANDLE && linMem != VK_NULL_HANDLE) {
                    VkImageViewCreateInfo vci = {
                        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                        .image = linImg,
                        .viewType = VK_IMAGE_VIEW_TYPE_2D,
                        .format = _fmt->vk,
                        .components = rdna4_view_map(_fmt, _swz),
                        .subresourceRange = {
                            .aspectMask = _fmt->viewAspect,
                            .baseMipLevel = 0u,
                            .levelCount = 1u,
                            .baseArrayLayer = 0u,
                            .layerCount = 1u,
                        },
                    };
                    VkImageView linView = VK_NULL_HANDLE;
                    const VkResult vr = rdna4_create_image_view(&vci, 0u, 0u, _fmt, &linView);
                    if (gm_render_image_view_ready(vr, linView)) {
                        _img = linImg;
                        _view = linView;
                        _iosLinearMem = linMem;
                        _iosLinear = YES;
                        _iosLinearCached = YES;
                        _linearSubmitted = linInited;
                        _layout = linInited ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_PREINITIALIZED;
                        _iosInitialDirty = YES;
                        _iosLastSeed = IOSurfaceGetSeed(iosurface);
                        gm_dr_tracker_init(&_layoutTracker, _img, _aspects, true);
                        _layoutTracker.current_layout = _layout;
                        boundSpecial = YES;
                    } else {
                        rdna4_linimg_release(linMem);
                    }
                }
            }
        }
        (void)IOSurfaceUnlock(iosurface, kIOSurfaceLockReadOnly, NULL);
    }

    /* 3. Standard OPTIMAL VRAM backing with staging buffer + immediate initial IOSurface pixel upload. */
    if (!boundSpecial) {
        RDNA4HeapImagePlan plan;
        if (!rdna4_heap_image_plan_make(d, NO, &plan, NULL)) {
            RDNA4LOG_WARN("ios-standin: image plan failed iosId=%u %lux%lu pf=%lu usage=0x%lx",
                          _iosId, (unsigned long)_w, (unsigned long)_h, (unsigned long)_pf, (unsigned long)_gmUsage);
            return nil;
        }
        _vkUsage = plan.create.usage;
        _imageFlags = plan.create.flags;
        _hasStorageUsage = plan.wantSt;
        if (!RDNA4R.ok) (void)rdna4_radv_open(NULL);
        if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_image) {
            RDNA4LOG_WARN("ios-standin: radv not ready iosId=%u %lux%lu pf=%lu",
                          _iosId, (unsigned long)_w, (unsigned long)_h, (unsigned long)_pf);
            return nil;
        }
        {
            const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
            VkImage image = VK_NULL_HANDLE;
            const VkResult ciRes = vk->create_image(RDNA4R.dev, &plan.create, NULL, &image);
            if (ciRes != VK_SUCCESS) {
                RDNA4LOG_WARN("ios-standin: vkCreateImage failed r=%d iosId=%u %lux%lu pf=%lu usage=0x%lx",
                              (int)ciRes, _iosId, (unsigned long)_w, (unsigned long)_h,
                              (unsigned long)_pf, (unsigned long)_gmUsage);
                return nil;
            }
            VkMemoryRequirements mr;
            BOOL prefersDedicated = NO, requiresDedicated = NO;
            rdna4_requirements2(VK_NULL_HANDLE, image, &mr, &prefersDedicated, &requiresDedicated, YES);
            int mt = -1;
            BOOL usesLazyMem = NO;
            if (_sm == MTLStorageModeMemoryless) {
                gm_memoryless_req_t mreq = {
                    .storage_mode = GM_MTL_STORAGE_MEMORYLESS,
                    .requested_usage = plan.create.usage,
                    .memory_type_bits = mr.memoryTypeBits,
                    .sample_count = (uint32_t)(_samples ?: 1u),
                    .is_depth_stencil = plan.isDS ? true : false,
                    .allow_input_attachment = gm_dr_local_read_enabled(&RDNA4R.coreDev),
                    .allow_feedback_loop = (!plan.isDS && RDNA4R.coreDev.feats.attachment_feedback_loop_layout),
                };
                gm_memoryless_plan_t mplan;
                if (gm_memoryless_plan(&RDNA4R.mp, &mreq, &mplan) && mplan.valid) {
                    mt = mplan.memory_type_index;
                    _memoryless = YES;
                    usesLazyMem = mplan.uses_lazy_memory ? YES : NO;
                }
            }
            if (mt < 0) {
                mt = rdna4_find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            }
            BOOL dedicated = requiresDedicated || (prefersDedicated && mr.size > GM_POOL_SUBALLOC_MAX_BYTES);
            BOOL acquired = (mt >= 0 && rdna4_mem_alloc((uint32_t)mt, mr, NO, dedicated, VK_NULL_HANDLE, image, &_mem) == VK_SUCCESS);
            if (!acquired && dedicated && !requiresDedicated) {
                acquired = (mt >= 0 && rdna4_mem_alloc((uint32_t)mt, mr, NO, NO, VK_NULL_HANDLE, image, &_mem) == VK_SUCCESS);
            }
            const BOOL shouldZero = gm_texture_should_zero_reused(false, usesLazyMem ? true : false) ? YES : NO;
            BOOL zeroUsedGpu = NO;
            if (!acquired || (shouldZero && !rdna4_mem_zero_reused_ex(&_mem, NO, &zeroUsedGpu)) ||
                vk->bind_image_memory(RDNA4R.dev, image, _mem.mem, _mem.off) != VK_SUCCESS) {
                RDNA4LOG_WARN("ios-standin: vram alloc/bind failed acq=%d mt=%d ded=%d size=%llu iosId=%u %lux%lu pf=%lu",
                              acquired ? 1 : 0, mt, dedicated ? 1 : 0, (unsigned long long)mr.size,
                              _iosId, (unsigned long)_w, (unsigned long)_h, (unsigned long)_pf);
                rdna4_mem_free(&_mem);
                vk->destroy_image(RDNA4R.dev, image, NULL);
                return nil;
            }
            if (shouldZero && _mem.core.reused && !zeroUsedGpu && _mem.devLocal && _mem.map) {
                atomic_store_explicit(&_hicHostDirty, true, memory_order_release);
            }
            VkImageViewCreateInfo vci = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .image = image,
                .viewType = gm_mtl_to_vk_view_type(_tt),
                .format = plan.fmt->vk,
                .components = rdna4_view_map(plan.fmt, _swz),
                .subresourceRange = {
                    .aspectMask = plan.fmt->viewAspect,
                    .baseMipLevel = 0u,
                    .levelCount = 1u,
                    .baseArrayLayer = 0u,
                    .layerCount = 1u,
                },
            };
            VkImageView view = VK_NULL_HANDLE;
            const VkResult vr = rdna4_create_image_view(&vci, plan.create.usage, plan.create.flags, plan.fmt, &view);
            if (!gm_render_image_view_ready(vr, view)) {
                RDNA4LOG_WARN("ios-standin: vkCreateImageView failed r=%d iosId=%u %lux%lu pf=%lu",
                              (int)vr, _iosId, (unsigned long)_w, (unsigned long)_h, (unsigned long)_pf);
                rdna4_mem_free(&_mem);
                if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, image, NULL);
                return nil;
            }
            _img = image;
            _view = view;
            gm_dr_tracker_init(&_layoutTracker, _img, _aspects,
                               gm_dr_unified_layouts_enabled(&RDNA4R.coreDev));
        }
    }

    /* Allocate coherent staging buffer and defer initial IOSurface pixel upload to first
     * GPU read/load so wrapping surfaces during WindowServer compositing or resize never
     * stalls on a synchronous oneshot submit and Clear-only render targets skip the copy. */
    if (!_iosLinear && !_vsOwned && stageSz && _dev) {
        /* Lock first before reading IOSurface base addresses: IOSurfaceGetBaseAddress may be
         * NULL prior to first lock or change upon lock; read lockedSurfBase / lockedPlaneBase
         * while locked and always unlock cleanly on every exit path. */
        if (RDNA4R.coreDev.feats.external_memory_host &&
            IOSurfaceLock(iosurface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess) {
            void *lockedSurfBase = IOSurfaceGetBaseAddress(iosurface);
            void *lockedPlaneBase = (planeCount > 0u)
                ? IOSurfaceGetBaseAddressOfPlane(iosurface, plane)
                : lockedSurfBase;
            size_t lockedPlaneOffset = 0u;
            if (gm_ios_standin_locked_import_ok((uintptr_t)lockedSurfBase, (uintptr_t)lockedPlaneBase,
                                                stageSz, allocSz, &lockedPlaneOffset)) {
                gm_ioaccel_vram_caches_ensure_init();
                const uint32_t iosId = IOSurfaceGetID(iosurface);
                const gm_ios_staging_key_t stKey = {
                    .iosurface_id = iosId,
                    .plane = (uint32_t)plane,
                    .host_ptr = (uintptr_t)lockedPlaneBase,
                    .stage_len = stageSz,
                    .alloc_size = (uint64_t)allocSz,
                };
                const uint64_t nowNs = rdna4_now();
                BOOL admitStaging = NO;
                if (g_iosStagingCacheEnabled && iosId != 0u) {
                    void *cachedRef = gm_ios_staging_cache_lookup(&g_iosStagingCache, &stKey, nowNs);
                    if (cachedRef) {
                        _iosStaging = (__bridge_transfer RDNA4Buffer *)cachedRef;
                    } else {
                        admitStaging = gm_ios_staging_cache_observe_miss(&g_iosStagingCache, &stKey, nowNs) ? YES : NO;
                    }
                }
                if (!_iosStaging) {
                    _iosStaging = [[RDNA4Buffer alloc] initWithDevice:_dev bytesNoCopy:lockedPlaneBase length:stageSz
                        options:MTLResourceStorageModeShared | RDNA4_OPT_HOST_CACHED | RDNA4_OPT_TRUSTED_IOSURFACE_LOCK
                    deallocator:nil error:NULL];
                    if (_iosStaging) {
                        _iosStaging->_ios = (IOSurfaceRef)CFRetain(iosurface);
                        if (g_iosStagingCacheEnabled && admitStaging && iosId != 0u) {
                            void *ownedRef = (void *)CFBridgingRetain(_iosStaging);
                            if (!gm_ios_staging_cache_insert(&g_iosStagingCache, &stKey, ownedRef, nowNs)) {
                                CFRelease((CFTypeRef)ownedRef);
                            }
                        }
                    }
                }
            }
            if (IOSurfaceUnlock(iosurface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) {
                RDNA4LOG_WARN("ios-standin: IOSurfaceUnlock failed iosId=%u %lux%lu pf=%lu",
                              _iosId, (unsigned long)_w, (unsigned long)_h, (unsigned long)_pf);
                return nil;
            }
        }
        if (!_iosStaging) {
            const MTLResourceOptions stageOpts =
                MTLResourceStorageModeShared | RDNA4_OPT_NOZERO | RDNA4_OPT_HOST_CACHED;
            _iosStaging = [[RDNA4Buffer alloc] initWithDevice:_dev length:stageSz
                options:stageOpts bytes:NULL noCopy:NO readOnly:NO heap:nil];
            if (RDNA4R.ok && (!_iosStaging || !_iosStaging->_ptr || !_iosStaging->_buf)) {
                (void)rdna4_ioaccel_vram_evict_all_sync();
                (void)rdna4_linimg_flush_idle();
                if (RDNA4P.on) {
                    const uint64_t doneSer = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
                    gm_memory_pool_reap(&RDNA4P.core, doneSer, rdna4_now() + GM_POOL_IDLE_RELEASE_NS + 1ull);
                }
                _iosStaging = [[RDNA4Buffer alloc] initWithDevice:_dev length:stageSz
                    options:stageOpts bytes:NULL noCopy:NO readOnly:NO heap:nil];
            }
        }
        if (RDNA4R.ok && (!_iosStaging || !_iosStaging->_ptr || !_iosStaging->_buf)) {
            RDNA4LOG_WARN("ios-standin: staging alloc failed iosId=%u plane=%lu %lux%lu pf=%lu stageSz=%llu allocSz=%zu",
                          _iosId, (unsigned long)plane, (unsigned long)_w, (unsigned long)_h,
                          (unsigned long)_pf, (unsigned long long)stageSz, allocSz);
            return nil;
        }
        if (_iosStaging && !_iosStaging->_isImported) {
            RDNA4LOG_DIAG_RL("ios-standin: staging non-imported fallback iosId=%u plane=%lu %lux%lu stageSz=%llu allocSz=%zu devLocal=%d",
                             _iosId, (unsigned long)plane, (unsigned long)_w, (unsigned long)_h,
                             (unsigned long long)stageSz, allocSz, _iosStaging->_mem.devLocal ? 1 : 0);
        }
        if (_iosStaging && _iosStaging->_ptr && _iosStaging->_buf != VK_NULL_HANDLE &&
            _img != VK_NULL_HANDLE) {
            _iosInitialDirty = YES;
        }
    }

    rdna4_baseless_note(self);
    return self;
}

static void gm_populate_ioaccel_vram_tex(RDNA4Texture *tex,
                                         id dev,
                                         MTLTextureDescriptor *d,
                                         IOSurfaceRef iosurface,
                                         uint32_t iosId,
                                         NSUInteger plane,
                                         size_t pbpr,
                                         const gm_ioaccel_vram_val_t *val,
                                         id anchorObj,
                                         BOOL cached,
                                         BOOL cacheHit) {
    tex->_dev = dev;
    [tex gmPopulateDescFields:d heap:nil];
    CFRetain(iosurface);
    tex->_ios = iosurface;
    tex->_iosId = iosId;
    tex->_iosPlane = plane;
    tex->_iosBpr = pbpr;
    tex->_disp = NO;
    tex->_captureSurface = (d.usage == MTLTextureUsageUnknown ||
                            (d.usage & MTLTextureUsageRenderTarget) != 0u) &&
                          rdna4_is_capture_surface_caller();
    tex->_img = val->img;
    tex->_view = val->view;
    tex->_vkUsage = val->vk_usage;
    tex->_imageFlags = val->image_flags;
    tex->_hasStorageUsage = (val->vk_usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0u;
    tex->_viewSwz = val->view_swz ? YES : NO;
    tex->_mem.mem = val->vram_mem;
    tex->_mem.off = 0u;
    tex->_mem.size = val->bo_size;
    tex->_mem.devLocal = YES;
    tex->_mem.pooled = NO;
    tex->_ioAccelSharedVram = YES;
    tex->_ioAccelVramCached = cached;
    tex->_ioAccelAnchor = anchorObj;
    tex->_ioAccelResId = val->ioaccel_resource_id;
    tex->_ioAccelBoHandle = val->bo_handle;
    tex->_ioAccelPitch = val->vram_pitch;
    tex->_ioAccelSwizzleMode = val->swizzle_mode;
    tex->_ioAccelBoSize = val->bo_size;
    tex->_ioAccelSyncFenceToken = val->sync_fence_token;
    tex->_ioAccelSyncFenceVal = val->sync_fence_val;
    atomic_store_explicit(&tex->_iosLastSeed, val->synced_seed, memory_order_release);
    tex->_layout = val->layout;
    tex->_linearSubmitted = (val->layout == VK_IMAGE_LAYOUT_GENERAL) ? YES : NO;
    /* Cache hits share an existing VkImage with prior wrappers and import-time SDMA
     * pageon writes VRAM outside GFX GL2: force a full GFX12 memory/GL2 barrier on
     * first access so prior CB/DB/L1/GL2/SDMA writes are always coherent. */
    tex->_writtenDirty = (cacheHit || val->pageon_done) ? YES : NO;
    if (val->pageon_done) {
        atomic_store_explicit(&tex->_hicHostDirty, true, memory_order_release);
    }
    tex->_ioAccelSyncedWriteGen = cacheHit ? 0ull : val->write_gen;
    gm_dr_tracker_init(&tex->_layoutTracker, tex->_img, tex->_aspects, true);
    tex->_layoutTracker.current_layout = val->layout;
    gm_sync_ioaccel_super_ivars(tex);
    rdna4_baseless_note(tex);
}

- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d
                     iosurface:(IOSurfaceRef)iosurface plane:(NSUInteger)plane {
    if (!d || !iosurface || !gm_descriptor_swizzle_valid(d)) return nil;
    const size_t planeCount = IOSurfaceGetPlaneCount(iosurface);
    if (plane >= (planeCount ?: 1u) || d.textureType != MTLTextureType2D ||
        d.depth != 1u || d.arrayLength != 1u || d.mipmapLevelCount != 1u || d.sampleCount != 1u)
        return nil;

    size_t pw = 0u, ph = 0u, pbpr = 0u, pbpe = 0u;
    gm_ios_plane_geometry(iosurface, plane, &pw, &ph, &pbpr, &pbpe, NULL);
    const size_t allocSz = IOSurfaceGetAllocSize(iosurface);
    uintptr_t base = 0u;
    size_t initPlaneOffset = 0u;
    if (IOSurfaceLock(iosurface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess) {
        const uintptr_t lockedSurfBase = (uintptr_t)IOSurfaceGetBaseAddress(iosurface);
        const uintptr_t lockedPlaneBase = (uintptr_t)((planeCount > 0u)
            ? IOSurfaceGetBaseAddressOfPlane(iosurface, plane)
            : (void *)lockedSurfBase);
        (void)IOSurfaceUnlock(iosurface, kIOSurfaceLockReadOnly, NULL);
        if (lockedPlaneBase && (!lockedSurfBase || lockedPlaneBase < lockedSurfBase)) {
            RDNA4LOG_WARN("ios-tex: invalid plane base iosId=%u plane=%lu base=%p pbase=%p %lux%lu pf=%lu",
                          IOSurfaceGetID(iosurface), (unsigned long)plane,
                          (void *)lockedSurfBase, (void *)lockedPlaneBase,
                          (unsigned long)d.width, (unsigned long)d.height, (unsigned long)d.pixelFormat);
            return nil;
        }
        base = lockedSurfBase;
        if (lockedPlaneBase && lockedSurfBase) {
            initPlaneOffset = (size_t)(lockedPlaneBase - lockedSurfBase);
        }
    } else {
        base = (uintptr_t)IOSurfaceGetBaseAddress(iosurface);
    }
    if (pw > UINT32_MAX || ph > UINT32_MAX ||
        d.width > UINT32_MAX || d.height > UINT32_MAX || pbpe > UINT32_MAX) {
        RDNA4LOG_WARN("ios-tex: plane dims out of range iosId=%u plane=%lu %zux%zu tex=%lux%lu bpe=%zu",
                      IOSurfaceGetID(iosurface), (unsigned long)plane, pw, ph,
                      (unsigned long)d.width, (unsigned long)d.height, pbpe);
        return nil;
    }

    const RDNA4Fmt *fmt = gm_fmt_for_desc(d);
    const gm_plane_geom_t geom = {
        .width = (uint32_t)pw, .height = (uint32_t)ph,
        .bytes_per_row = pbpr, .offset = initPlaneOffset,
        .total_bytes = allocSz, .bytes_per_element = (uint32_t)pbpe,
        .texture_width = (uint32_t)d.width, .texture_height = (uint32_t)d.height,
    };
    uint64_t stageSz = 0u;
    if (!fmt || (fmt->flags & RDNA4F_BC) || rdna4_fmt_ds(d.pixelFormat) ||
        !gm_plane_validate(&geom, fmt->bpp, &stageSz)) {
        RDNA4LOG_WARN("ios-tex: validate failed iosId=%u plane=%lu %lux%lu pf=%lu bpr=%zu bpe=%zu off=%zu alloc=%zu",
                      IOSurfaceGetID(iosurface), (unsigned long)plane,
                      (unsigned long)d.width, (unsigned long)d.height,
                      (unsigned long)d.pixelFormat, pbpr, pbpe, initPlaneOffset, allocSz);
        return nil;
    }

    const NSUInteger texW = d.width ?: 1u;
    const NSUInteger texH = d.height ?: 1u;
    const BOOL cacheFmt = (d.pixelFormat != MTLPixelFormatA8Unorm) || (fmt == rdna4_fmt(d.pixelFormat));

    /* Shared-VRAM IOAccelResource2 / GarnetVidMemory path for cross-process App and
     * DisplayPipe-native WindowServer DisplaySurfaces ('BGRA'/'l10r'/'AB30'/'w30r'/'RGhA').
     * Preserve cache affinity across g_vsCache and g_ioAccelVramCache so a single IOSurfaceID
     * never split-brains across separate GPU allocations. */
    BOOL tryIoAccelVram = NO;
    BOOL wantStorageLin = NO;
    const uint32_t iosId = IOSurfaceGetID(iosurface);
    const BOOL inVsCache = (iosId != 0u && rdna4_is_ws()) ? rdna4_vs_cache_has_iosurface(iosId) : NO;
    const BOOL inIoAccelVramCache = (iosId != 0u && gm_ioaccel_res_enabled())
        ? gm_ioaccel_vram_cache_has_surface(iosId, (uint32_t)plane, (uint32_t)texW, (uint32_t)texH,
                                            (uint32_t)pbpr, (uint64_t)allocSz, (uintptr_t)base, rdna4_now())
        : NO;
    const BOOL preferIoAccelVram = gm_iosurface_prefer_ioaccel_vram(
        inVsCache ? true : false, inIoAccelVramCache ? true : false) ? YES : NO;
    const SEL iosAlignSel = (d.usage == MTLTextureUsageShaderRead)
        ? @selector(iosurfaceReadOnlyTextureAlignmentBytes)
        : @selector(iosurfaceTextureAlignmentBytes);
    const NSUInteger linearAlign = (dev != nil && [dev respondsToSelector:iosAlignSel])
        ? ((NSUInteger (*)(id, SEL))objc_msgSend)(dev, iosAlignSel)
        : 0u;
    const uint32_t max2D = (RDNA4R.ok && RDNA4R.lim.maxImageDimension2D > 0u &&
                            RDNA4R.lim.maxImageDimension2D < 16384u)
        ? RDNA4R.lim.maxImageDimension2D
        : 16384u;
    const gm_ioaccel_tex_preflight_t pathAPreflight = {
        .texture_type = (uint32_t)d.textureType,
        .storage_mode = (uint32_t)d.storageMode,
        .width = (uint32_t)texW,
        .height = (uint32_t)texH,
        .depth = (uint32_t)d.depth,
        .mipmap_level_count = (uint32_t)d.mipmapLevelCount,
        .array_length = (uint32_t)d.arrayLength,
        .sample_count = (uint32_t)d.sampleCount,
        .plane = (uint32_t)plane,
        .plane_count = (uint32_t)planeCount,
        .plane_width = (uint32_t)pw,
        .plane_height = (uint32_t)ph,
        .bytes_per_block = (uint32_t)fmt->bpp,
        .block_dim = fmt->blockDim ? (uint32_t)fmt->blockDim : 1u,
        .is_compressed = (fmt->flags & RDNA4F_BC) != 0u,
        .is_depth_stencil = rdna4_fmt_ds(d.pixelFormat) != NULL,
        .bytes_per_row = (uint64_t)pbpr,
        .plane_offset = (uint64_t)geom.offset,
        .alloc_size = (uint64_t)allocSz,
        .linear_align = (uint64_t)linearAlign,
        .max_dim_2d = max2D,
    };
    if (preferIoAccelVram && cacheFmt &&
        geom.offset == 0u &&
        gm_ioaccel_tex_preflight_ok(&pathAPreflight) &&
        gm_ioaccel_tex_import_preflight_ok(iosId, &pathAPreflight) &&
        gm_ioaccel_res_enabled() &&
        dev != nil) {
        /* Ensure MTLIOAccelDevice lazyInitialize (which creates _sharedRef) and RADV init
         * have completed before checking RDNA4R.ok / [dev sharedRef] != NULL. */
        if ([dev respondsToSelector:@selector(lazyInitialize)]) {
            ((void (*)(id, SEL))objc_msgSend)(dev, @selector(lazyInitialize));
        }
        if (RDNA4R.ok && RDNA4R.radvRdna4nCall != NULL && RDNA4R.radvImportVramBo != NULL &&
            RDNA4R.grntProbe.ok && (RDNA4R.grntProbe.info_flags & RDNA4N_CAP_IOACCEL_RES) != 0u &&
            rdna4_ioaccel_linear_fmt_supported(fmt->vk) &&
            RDNA4R.coreDev.vk.create_image && RDNA4R.coreDev.vk.get_image_subresource_layout &&
            RDNA4R.coreDev.vk.bind_image_memory &&
            [dev respondsToSelector:@selector(sharedRef)] &&
            ((void *(*)(id, SEL))objc_msgSend)(dev, @selector(sharedRef)) != NULL &&
            [MTLIOAccelTexture instancesRespondToSelector:@selector(initWithDevice:descriptor:iosurface:plane:field:args:argsSize:)]) {
            tryIoAccelVram = YES;
            const BOOL explicitShaderWrite = ((d.usage & MTLTextureUsageShaderWrite) != 0u);
            const BOOL unknownUsage = (d.usage == MTLTextureUsageUnknown);
            if (explicitShaderWrite || unknownUsage) {
                if (rdna4_ioaccel_linear_storage_supported(fmt->vk)) {
                    wantStorageLin = YES;
                } else if (explicitShaderWrite) {
                    /* Linear storage image unsupported for this format: fall back to standin. */
                    tryIoAccelVram = NO;
                }
            }
        }
    }

    if (tryIoAccelVram) {
        gm_ioaccel_vram_caches_ensure_init();
        const uint64_t nowNs = rdna4_now();
        const uint32_t negUsageKey = gm_ioaccel_vram_neg_usage_key((uint32_t)d.usage, wantStorageLin ? true : false);
        if (gm_ioaccel_vram_neg_cache_contains_ex(&g_ioAccelVramNegCache, iosId, (uint32_t)texW,
                                                  (uint32_t)texH, (uint32_t)pbpr, negUsageKey, nowNs)) {
            RDNA4LOG_DIAG_RL("ios-tex: ioaccel_vram neg-cache -> standin iosId=%u %lux%lu pf=%lu usage=0x%lx negKey=0x%x",
                             iosId, (unsigned long)texW, (unsigned long)texH,
                             (unsigned long)d.pixelFormat, (unsigned long)d.usage, (unsigned)negUsageKey);
            return [self initGarnetStandinWithDevice:dev descriptor:d iosurface:iosurface plane:plane];
        }

        if (g_ioAccelVramCacheEnabled) {
            const uint32_t pressure = gm_ioaccel_vram_pressure_level();
            const gm_ioaccel_vram_key_t vramKey = {
                .iosurface_id = iosId,
                .pixel_format = (uint32_t)d.pixelFormat,
                .width = (uint32_t)texW,
                .height = (uint32_t)texH,
                .bytes_per_row = (uint32_t)pbpr,
                .usage = (uint32_t)d.usage,
                .plane = (uint32_t)plane,
                .swizzle_packed = gm_pack_swizzle(gm_descriptor_swizzle(d)),
                .alloc_size = (uint64_t)allocSz,
                .host_base = (uintptr_t)base,
            };
            gm_ioaccel_vram_val_t hitVal;
            if (gm_ioaccel_vram_cache_lookup(&g_ioAccelVramCache, &vramKey, nowNs, pressure, &hitVal)) {
                self = [self initGarnetStandinWithDevice:dev];
                if (!self) {
                    gm_ioaccel_vram_cache_unref(&g_ioAccelVramCache, hitVal.vram_mem, nowNs, pressure);
                    return nil;
                }
                gm_populate_ioaccel_vram_tex(self, dev, d, iosurface, iosId, plane, pbpr,
                                             &hitVal, (__bridge id)hitVal.anchor, YES, YES);
                return self;
            }

            /* 2-hit admission filter: 1-shot resize surfaces skip cache admission and run
             * direct uncached super-init below so rapid resize never pins dead VRAM/anchors
             * or triggers iokit_map eviction storms; steady-state swapchains promote on 2nd sight. */
            if (gm_ioaccel_vram_cache_observe_miss(&g_ioAccelVramCache, &vramKey, nowNs)) {
                uint8_t args[256];
                memset(args, 0, sizeof(args));
                MTLIOAccelTexture *anchor = [[MTLIOAccelTexture alloc] initWithDevice:dev
                                                                           descriptor:d
                                                                            iosurface:iosurface
                                                                                plane:plane
                                                                                field:0u
                                                                                 args:args
                                                                             argsSize:(unsigned long long)sizeof(args)];
                if (anchor) {
                    const uint32_t resId = [MTLIOAccelResource instancesRespondToSelector:@selector(resourceID)]
                        ? [anchor resourceID] : 0u;
                    const uint32_t curSeed = IOSurfaceGetSeed(iosurface);
                    gm_ioaccel_vram_val_t missVal;
                    BOOL importIoctlFailed = NO;
                    uint32_t importStatus = RDNA4N_IOACCEL_RES_OK;
                    if (gm_ioaccel_vram_import_vk_resources(d, fmt, texW, texH, pbpr, iosId, curSeed,
                                                            resId, wantStorageLin, &missVal,
                                                            &importIoctlFailed, &importStatus)) {
                        missVal.anchor = (void *)CFBridgingRetain(anchor);
                        missVal.iosurface = (void *)CFRetain(iosurface);
                        if (gm_ioaccel_vram_cache_insert(&g_ioAccelVramCache, &vramKey, &missVal, nowNs, pressure, NULL)) {
                            self = [self initGarnetStandinWithDevice:dev];
                            if (!self) {
                                gm_ioaccel_vram_cache_unref(&g_ioAccelVramCache, missVal.vram_mem, nowNs, pressure);
                                return nil;
                            }
                            gm_populate_ioaccel_vram_tex(self, dev, d, iosurface, iosId, plane, pbpr,
                                                         &missVal, anchor, YES, NO);
                            return self;
                        }
                        /* Concurrent miss race: reuse sibling thread's newly cached entry if present. */
                        if (gm_ioaccel_vram_cache_lookup(&g_ioAccelVramCache, &vramKey, nowNs, pressure, &hitVal)) {
                            if (missVal.pageon_done) hitVal.pageon_done = true;
                            gm_ioaccel_vram_destroy_batch_async_cb(NULL, &missVal, 1u);
                            self = [self initGarnetStandinWithDevice:dev];
                            if (!self) {
                                gm_ioaccel_vram_cache_unref(&g_ioAccelVramCache, hitVal.vram_mem, nowNs, pressure);
                                return nil;
                            }
                            gm_populate_ioaccel_vram_tex(self, dev, d, iosurface, iosId, plane, pbpr,
                                                         &hitVal, (__bridge id)hitVal.anchor, YES, YES);
                            return self;
                        }
                        /* Cache full/pressured: keep this import directly on an uncached standin wrapper. */
                        CFRelease((CFTypeRef)missVal.anchor);
                        CFRelease((CFTypeRef)missVal.iosurface);
                        missVal.anchor = NULL;
                        missVal.iosurface = NULL;
                        self = [self initGarnetStandinWithDevice:dev];
                        if (!self) {
                            gm_ioaccel_vram_destroy_batch_async_cb(NULL, &missVal, 1u);
                            return nil;
                        }
                        gm_populate_ioaccel_vram_tex(self, dev, d, iosurface, iosId, plane, pbpr,
                                                     &missVal, anchor, NO, NO);
                        return self;
                    }
                    if (importIoctlFailed && resId != 0u) {
                        const BOOL isUnsupported = ((importStatus & 0xFFFFu) == RDNA4N_IOACCEL_RES_ERR_UNSUPPORTED);
                        gm_ioaccel_vram_neg_cache_record_ex(
                            &g_ioAccelVramNegCache, iosId, (uint32_t)texW,
                            (uint32_t)texH, (uint32_t)pbpr,
                            isUnsupported ? negUsageKey : 0u,
                            isUnsupported ? GM_IOACCEL_VRAM_NEG_UNSUPPORTED_TTL_NS : GM_IOACCEL_VRAM_NEG_TTL_NS,
                            nowNs);
                    }
                    RDNA4LOG_DIAG_RL("ios-tex: ioaccel_vram cached import failed -> standin iosId=%u %lux%lu pf=%lu usage=0x%lx status=0x%x",
                                     iosId, (unsigned long)texW, (unsigned long)texH,
                                     (unsigned long)d.pixelFormat, (unsigned long)d.usage, (unsigned)importStatus);
                } else {
                    RDNA4LOG_DIAG_RL("ios-tex: ioaccel_vram cached anchor init failed -> standin iosId=%u %lux%lu pf=%lu usage=0x%lx",
                                     iosId, (unsigned long)texW, (unsigned long)texH,
                                     (unsigned long)d.pixelFormat, (unsigned long)d.usage);
                }
                return [self initGarnetStandinWithDevice:dev descriptor:d iosurface:iosurface plane:plane];
            }
        }

        /* Direct uncached super-init import (1st-sighting admission filter or GARNET_NO_IOACCEL_VRAM_CACHE=1). */
        uint8_t args[256];
        memset(args, 0, sizeof(args));
        self = [super initWithDevice:dev
                          descriptor:d
                           iosurface:iosurface
                               plane:plane
                               field:0u
                                args:args
                            argsSize:(unsigned long long)sizeof(args)];
        uint32_t uncachedStatus = RDNA4N_IOACCEL_RES_OK;
        if (self) {
            const uint32_t resId = [MTLIOAccelResource instancesRespondToSelector:@selector(resourceID)]
                ? [super resourceID] : 0u;
            const uint32_t curSeed = IOSurfaceGetSeed(iosurface);
            gm_ioaccel_vram_val_t val;
            BOOL importIoctlFailed = NO;
            if (gm_ioaccel_vram_import_vk_resources(d, fmt, texW, texH, pbpr, iosId, curSeed,
                                                    resId, wantStorageLin, &val,
                                                    &importIoctlFailed, &uncachedStatus)) {
                gm_populate_ioaccel_vram_tex(self, dev, d, iosurface, iosId, plane, pbpr,
                                             &val, nil, NO, NO);
                return self;
            }
            if (importIoctlFailed && resId != 0u) {
                const BOOL isUnsupported = ((uncachedStatus & 0xFFFFu) == RDNA4N_IOACCEL_RES_ERR_UNSUPPORTED);
                gm_ioaccel_vram_neg_cache_record_ex(
                    &g_ioAccelVramNegCache, iosId, (uint32_t)texW,
                    (uint32_t)texH, (uint32_t)pbpr,
                    isUnsupported ? negUsageKey : 0u,
                    isUnsupported ? GM_IOACCEL_VRAM_NEG_UNSUPPORTED_TTL_NS : GM_IOACCEL_VRAM_NEG_TTL_NS,
                    nowNs);
            }
        }
        /* Clean fallback: release the super-init object (ARC tears down IOAccelResource)
         * and return a fresh standin-initialized RDNA4Texture. */
        RDNA4LOG_DIAG_RL("ios-tex: ioaccel_vram uncached import failed -> standin iosId=%u %lux%lu pf=%lu usage=0x%lx status=0x%x",
                         iosId, (unsigned long)texW, (unsigned long)texH,
                         (unsigned long)d.pixelFormat, (unsigned long)d.usage, (unsigned)uncachedStatus);
        return [[RDNA4Texture alloc] initGarnetStandinWithDevice:dev descriptor:d
                                                       iosurface:iosurface plane:plane];
    }

    if (!inVsCache) {
        RDNA4LOG_DIAG_RL("ios-tex: ioaccel_vram ineligible -> standin iosId=%u %lux%lu pf=%lu usage=0x%lx bpr=%zu off=%llu",
                         iosId, (unsigned long)texW, (unsigned long)texH,
                         (unsigned long)d.pixelFormat, (unsigned long)d.usage,
                         pbpr, (unsigned long long)geom.offset);
    }
    return [self initGarnetStandinWithDevice:dev descriptor:d iosurface:iosurface plane:plane];
}

- (instancetype)initIOAccelSurfaceBufferWithDevice:(id)dev
                                           surface:(id)surface
                                            buffer:(NSUInteger)buffer {
    if (!dev || !surface) return nil;
    IOSurfaceRef ios = NULL;
    if ([surface respondsToSelector:@selector(lookupIOSurfaceAtIndex:)]) {
        ios = ((IOSurfaceRef (*)(id, SEL, unsigned long long))objc_msgSend)(
            surface, @selector(lookupIOSurfaceAtIndex:), (unsigned long long)buffer);
    } else if (buffer == 0u &&
               CFGetTypeID((__bridge CFTypeRef)surface) == IOSurfaceGetTypeID()) {
        ios = (IOSurfaceRef)CFRetain((__bridge CFTypeRef)surface);
    }
    if (!ios) return nil;

    size_t pw = 0u, ph = 0u, pbpr = 0u, pbpe = 0u;
    gm_ios_plane_geometry(ios, 0u, &pw, &ph, &pbpr, &pbpe, NULL);
    const uint32_t fourcc = (uint32_t)IOSurfaceGetPixelFormat(ios);
    const uint32_t mtlFmt = gm_mtl_fmt_for_iosurface_fourcc(fourcc, (uint32_t)pbpe);
    if (!pw || !ph || pw > UINT32_MAX || ph > UINT32_MAX || mtlFmt == GM_PF_INVALID) {
        CFRelease(ios);
        return nil;
    }

    MTLTextureDescriptor *desc =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)mtlFmt
                                                           width:(NSUInteger)pw
                                                          height:(NSUInteger)ph
                                                       mipmapped:NO];
    if (!desc) {
        CFRelease(ios);
        return nil;
    }
    desc.storageMode = MTLStorageModeManaged;
    MTLTextureUsage usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    const RDNA4Fmt *fmt = rdna4_fmt((MTLPixelFormat)mtlFmt);
    if (fmt && RDNA4R.ok && RDNA4R.coreDev.vk.get_pd_format_properties) {
        VkFormatProperties lfp;
        memset(&lfp, 0, sizeof(lfp));
        RDNA4R.coreDev.vk.get_pd_format_properties(RDNA4R.pd, fmt->vk, &lfp);
        if ((lfp.linearTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0u) {
            usage |= MTLTextureUsageShaderWrite;
        }
    }
    desc.usage = usage;

    self = [self initWithDevice:dev descriptor:desc iosurface:ios plane:0u];
    CFRelease(ios);
    return self;
}

static pthread_once_t g_bufTexLinOnce = PTHREAD_ONCE_INIT;
static BOOL           g_bufTexLinEnabled = YES;
static BOOL           g_bufTexLinImported = YES;

static void gm_buf_tex_lin_env_init(void) {
    const char *e1 = getenv("GARNET_NO_BUF_TEX_LINEAR");
    g_bufTexLinEnabled = (e1 && e1[0] == '1' && e1[1] == '\0') ? NO : YES;
    const char *e2 = getenv("GARNET_NO_BUF_TEX_LINEAR_IMPORTED");
    if (e2 && e2[0] == '1' && e2[1] == '\0') {
        g_bufTexLinImported = NO;
    } else {
        const char *e3 = getenv("GARNET_BUF_TEX_LINEAR_IMPORTED");
        g_bufTexLinImported = (e3 && e3[0] == '0' && e3[1] == '\0') ? NO : YES;
    }
}

static BOOL gm_buf_tex_linear_enabled(void) {
    pthread_once(&g_bufTexLinOnce, gm_buf_tex_lin_env_init);
    return g_bufTexLinEnabled;
}

static BOOL gm_buf_tex_linear_imported_enabled(void) {
    pthread_once(&g_bufTexLinOnce, gm_buf_tex_lin_env_init);
    return g_bufTexLinImported;
}

- (instancetype)initWithBuffer:(RDNA4Buffer *)buf descriptor:(MTLTextureDescriptor *)d
                        offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr {
    if (!buf || !d || !gm_descriptor_swizzle_valid(d)) {
        RDNA4LOG_DIAG_RL("tex-from-buf: invalid buffer/descriptor/swizzle buf=%p desc=%p pf=%lu",
                         (__bridge void *)buf, (__bridge void *)d,
                         (unsigned long)(d ? d.pixelFormat : 0u));
        return nil;
    }
    if (!RDNA4R.ok) (void)rdna4_radv_open(NULL);
    if (!RDNA4R.ok) {
        RDNA4LOG_DIAG_RL("tex-from-buf: RADV unavailable bufLen=%lu %lux%lu pf=%lu",
                         (unsigned long)buf->_len, (unsigned long)d.width,
                         (unsigned long)d.height, (unsigned long)d.pixelFormat);
        return nil;
    }
    if (d.textureType == MTLTextureTypeTextureBuffer) {
        self = [self initGarnetStandinWithDevice:buf->_dev];
        if (!self) return nil;
        _dev = buf->_dev;
        [self gmPopulateDescFields:d heap:nil];
        _parentBuf = buf;
        _bufOff = offset;
        _bufBpr = bpr;
        _hostReadOnly = buf->_hostReadOnly;
        if (buf->_hasManaged) {
            /* Pin Managed backing before binding a permanent VkBufferView so backing never migrates. */
            (void)gm_managed_pin_bda(&RDNA4R.managedMgr, &buf->_managed, GM_BDA_PIN_TEXEL_BUFFER);
        }
        VkBuffer parentVk = [buf vkBuffer];
        if (_fmt && RDNA4R.ok && parentVk != VK_NULL_HANDLE) {
            pthread_once(&g_bufViewOnce, gm_resolve_bufview_procs);
            if (g_vkCreateBufferView && offset < buf->_len) {
                NSUInteger bpp = _fmt->bpp ? (NSUInteger)_fmt->bpp : 4u;
                VkDeviceSize wantRange = (VkDeviceSize)(_w * bpp);
                VkDeviceSize avail = (VkDeviceSize)(buf->_len - offset);
                VkBufferViewCreateInfo bvci = {
                    .sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO,
                    .buffer = parentVk,
                    .format = _fmt->vk,
                    .offset = [buf rdna4VkOffset] + (VkDeviceSize)offset,
                    .range = (wantRange && wantRange <= avail) ? wantRange : avail,
                };
                (void)g_vkCreateBufferView(RDNA4R.dev, &bvci, NULL, &_texelView);
            }
        }
        return self;
    }

    /* Try zero-copy VK_IMAGE_TILING_LINEAR / DRM_FORMAT_MOD_LINEAR aliasing over parent
     * buffer VkDeviceMemory (default ON; GARNET_NO_BUF_TEX_LINEAR=1 disables,
     * GARNET_BUF_TEX_LINEAR_IMPORTED=1 opts in imported host buffers). */
    if (!RDNA4R.coreDev.vk.create_image) return nil;
    const RDNA4Fmt *fmt = gm_fmt_for_desc(d);
    const BOOL isDS = (rdna4_fmt_ds(d.pixelFormat) != NULL);
    const BOOL isBC = (fmt && (fmt->flags & RDNA4F_BC) != 0u);
    if (RDNA4R.ok && fmt && !isDS && !isBC && offset < buf->_len && gm_buf_tex_linear_enabled() &&
        d.textureType == MTLTextureType2D && (d.mipmapLevelCount ?: 1u) == 1u &&
        (d.arrayLength ?: 1u) == 1u && (d.sampleCount ?: 1u) == 1u &&
        RDNA4R.coreDev.vk.create_image && RDNA4R.coreDev.vk.get_image_subresource_layout &&
        RDNA4R.coreDev.vk.bind_image_memory) {
        if (buf->_hasManaged) {
            /* Promote Managed parent buffer to VRAM eagerly before evaluating linear alias. */
            [buf rdna4NotePreEncodeWrite:NO optimalTex:YES];
        }
        const BOOL isManagedDual = (buf->_hasManaged && buf->_managed.managed_dual &&
                                    buf->_managed.vram_mem.mem != VK_NULL_HANDLE);
        const BOOL isImported = (!buf->_hasManaged && buf->_isImported && buf->_mem.mem != VK_NULL_HANDLE);
        const int backingOk = garnet_buf_tex_linear_backing_ok(
            isManagedDual ? 1 : 0, isImported ? 1 : 0,
            buf->_hostReadOnly ? 1 : 0, gm_buf_tex_linear_imported_enabled() ? 1 : 0);
        if (backingOk) {
            RDNA4HeapImagePlan plan;
            if (rdna4_heap_image_plan_make(d, NO, &plan, NULL)) {
                const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
                VkDeviceMemory bMem = isManagedDual ? buf->_managed.vram_mem.mem : buf->_mem.mem;
                uint64_t bMemOff = isManagedDual ? (uint64_t)buf->_managed.vram_mem.offset : (uint64_t)buf->_mem.off;
                uint64_t bMemCap = isManagedDual ? (uint64_t)buf->_managed.vram_mem.size : (uint64_t)buf->_mem.size;
                int bBackingMt = isManagedDual ? (int)buf->_managed.vram_mem.mem_type : (int)buf->_mem.mt;
                int noCpuAccess = 0;
                if (bBackingMt >= 0 && (uint32_t)bBackingMt < RDNA4R.mp.memoryTypeCount) {
                    noCpuAccess = ((RDNA4R.mp.memoryTypes[bBackingMt].propertyFlags &
                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == 0u) ? 1 : 0;
                }

                VkExternalMemoryImageCreateInfo emi = {
                    .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
                    .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                };
                VkImageCreateInfo lic = plan.create;
                lic.pNext = isImported ? &emi : NULL;
                lic.tiling = VK_IMAGE_TILING_LINEAR;
                lic.initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;

                /* Require ALL requested usage bits in linearTilingFeatures and valid 256B-aligned
                 * bytesPerRow >= minRowBytes; never silently strip usage flags — fall back cleanly
                 * to the OPTIMAL copy path instead. */
                VkFormatProperties lfp;
                memset(&lfp, 0, sizeof(lfp));
                if (vk->get_pd_format_properties) {
                    vk->get_pd_format_properties(RDNA4R.pd, lic.format, &lfp);
                }
                const NSUInteger bppLin = fmt->bpp ? (NSUInteger)fmt->bpp : 4u;
                const NSUInteger minRowBytes = (d.width ?: 1u) * bppLin;
                BOOL linearFeatsOk = (bpr >= minRowBytes && (bpr & 255u) == 0u) ? YES : NO;
                if ((lic.usage & VK_IMAGE_USAGE_SAMPLED_BIT) &&
                    !(lfp.linearTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
                    linearFeatsOk = NO;
                }
                if ((lic.usage & VK_IMAGE_USAGE_STORAGE_BIT) &&
                    !(lfp.linearTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
                    linearFeatsOk = NO;
                }
                if ((lic.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) &&
                    !(lfp.linearTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
                    linearFeatsOk = NO;
                }
                if ((lic.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
                    !(lfp.linearTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT)) {
                    linearFeatsOk = NO;
                }
                if ((lic.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
                    !(lfp.linearTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) {
                    linearFeatsOk = NO;
                }

                VkImage li = VK_NULL_HANDLE;
                VkSubresourceLayout sl;
                memset(&sl, 0, sizeof(sl));
                VkMemoryRequirements mr;
                memset(&mr, 0, sizeof(mr));
                if (linearFeatsOk &&
                    vk->create_image(RDNA4R.dev, &lic, NULL, &li) == VK_SUCCESS && li != VK_NULL_HANDLE) {
                    VkImageSubresource sr = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u };
                    vk->get_image_subresource_layout(RDNA4R.dev, li, &sr, &sl);
                    rdna4_requirements2(VK_NULL_HANDLE, li, &mr, NULL, NULL, YES);

                    /* If default linear pitch differs from caller's 256B-aligned bytesPerRow,
                     * try explicit DRM_FORMAT_MOD_LINEAR (modifier = 0) with exact rowPitch = bpr. */
                    if (bpr != 0u && (bpr & 255u) == 0u && sl.rowPitch != (VkDeviceSize)bpr && RDNA4R.drmModExt &&
                        vk->get_pd_image_format_properties2) {
                        VkPhysicalDeviceImageDrmFormatModifierInfoEXT modQuery = {
                            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
                            .drmFormatModifier = 0ull,
                            .sharingMode = lic.sharingMode,
                            .queueFamilyIndexCount = lic.queueFamilyIndexCount,
                            .pQueueFamilyIndices = lic.pQueueFamilyIndices,
                        };
                        VkPhysicalDeviceImageFormatInfo2 fmtQuery = {
                            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
                            .pNext = &modQuery,
                            .format = lic.format,
                            .type = lic.imageType,
                            .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
                            .usage = lic.usage,
                            .flags = lic.flags,
                        };
                        VkImageFormatProperties2 fmtProps = {
                            .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
                        };
                        VkResult mqr = vk->get_pd_image_format_properties2(RDNA4R.pd, &fmtQuery, &fmtProps);
                        if (mqr != VK_SUCCESS && !(d.usage & MTLTextureUsagePixelFormatView) &&
                            !(lic.flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) &&
                            (lic.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) {
                            lic.flags &= ~(VkImageCreateFlags)VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
                            fmtQuery.flags = lic.flags;
                            mqr = vk->get_pd_image_format_properties2(RDNA4R.pd, &fmtQuery, &fmtProps);
                        }
                        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, li, NULL);
                        li = VK_NULL_HANDLE;
                        if (mqr == VK_SUCCESS) {
                            VkSubresourceLayout planeLayout = { .offset = 0u, .size = 0u, .rowPitch = (VkDeviceSize)bpr };
                            VkImageDrmFormatModifierExplicitCreateInfoEXT modInfo = {
                                .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
                                .pNext = isImported ? &emi : NULL,
                                .drmFormatModifier = 0ull,
                                .drmFormatModifierPlaneCount = 1u,
                                .pPlaneLayouts = &planeLayout,
                            };
                            VkImageCreateInfo explicitIc = lic;
                            explicitIc.pNext = &modInfo;
                            explicitIc.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
                            if (vk->create_image(RDNA4R.dev, &explicitIc, NULL, &li) == VK_SUCCESS &&
                                li != VK_NULL_HANDLE) {
                                VkImageSubresource explicitSr = { VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0u, 0u };
                                vk->get_image_subresource_layout(RDNA4R.dev, li, &explicitSr, &sl);
                                rdna4_requirements2(VK_NULL_HANDLE, li, &mr, NULL, NULL, YES);
                            }
                        }
                    }

                    const uint64_t linearOff = (uint64_t)[buf rdna4VkOffset] + (uint64_t)offset;
                    const BOOL hostBaseAligned = !isImported || mr.alignment <= 1ull ||
                        ((((uintptr_t)[buf contents] - (uintptr_t)[buf rdna4VkOffset]) % (uintptr_t)mr.alignment) == 0u);
                    if (li != VK_NULL_HANDLE && hostBaseAligned &&
                        garnet_buf_tex_linear_eligible_ex(
                            1, noCpuAccess, 0, isBC ? 1 : 0, isDS ? 1 : 0, 1,
                            lic.mipLevels, lic.arrayLayers, (uint32_t)lic.samples,
                            (uint64_t)bpr, (uint64_t)sl.rowPitch, (uint64_t)sl.offset,
                            bBackingMt, mr.memoryTypeBits, bMemOff, bMemCap, linearOff,
                            (uint64_t)mr.alignment, (uint64_t)RDNA4R.lim.bufferImageGranularity,
                            (uint64_t)mr.size)) {
                        if (isManagedDual) {
                            /* Pin Managed backing permanently so VRAM is never demoted under the alias. */
                            (void)gm_managed_pin_bda(&RDNA4R.managedMgr, &buf->_managed, GM_BDA_PIN_TEXEL_BUFFER);
                        }
                        if (vk->bind_image_memory(RDNA4R.dev, li, bMem,
                                                  (VkDeviceSize)(bMemOff + linearOff)) == VK_SUCCESS) {
                            const MTLTextureSwizzleChannels swz = gm_descriptor_swizzle(d);
                            VkComponentMapping bcm = rdna4_view_map(fmt, swz);
                            VkImageViewCreateInfo vci = {
                                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                .image = li,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                .format = fmt->vk,
                                .components = bcm,
                                .subresourceRange = {
                                    .aspectMask = fmt->viewAspect,
                                    .baseMipLevel = 0u,
                                    .levelCount = 1u,
                                    .baseArrayLayer = 0u,
                                    .layerCount = 1u,
                                },
                            };
                            VkImageView linView = VK_NULL_HANDLE;
                            const VkResult vr = rdna4_create_image_view(&vci, lic.usage, lic.flags, fmt, &linView);
                            if (gm_render_image_view_ready(vr, linView)) {
                                self = [self initGarnetStandinWithDevice:buf->_dev];
                                if (!self) {
                                    if (vk->destroy_image_view) vk->destroy_image_view(RDNA4R.dev, linView, NULL);
                                    if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, li, NULL);
                                    return nil;
                                }
                                _dev = buf->_dev;
                                [self gmPopulateDescFields:d heap:nil];
                                _parentBuf = buf;
                                _bufOff = offset;
                                _bufBpr = bpr;
                                _hostReadOnly = buf->_hostReadOnly;
                                _img = li;
                                _view = linView;
                                _bufLinear = YES;
                                _linearSubmitted = NO;
                                _layout = VK_IMAGE_LAYOUT_PREINITIALIZED;
                                _imageFlags = lic.flags;
                                _vkUsage = lic.usage;
                                _hasStorageUsage = (lic.usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
                                gm_dr_tracker_init(&_layoutTracker, _img, _aspects, true);
                                _layoutTracker.current_layout = VK_IMAGE_LAYOUT_PREINITIALIZED;
                                _viewSwz = !rdna4_is_identity_map(&bcm);
                                return self;
                            }
                        }
                    }
                    if (li != VK_NULL_HANDLE && vk->destroy_image) {
                        vk->destroy_image(RDNA4R.dev, li, NULL);
                    }
                }
            }
        }
    }

    /* Fallback non-linear copy path: allocate OPTIMAL VkImage and defer initial upload
     * to first GPU use via _bufCopyInitialDirty instead of blocking synchronously here.
     * Single-level 2D buffer-backed textures are 100% overwritten by gm_record_buffer_to_2d_image_ex
     * on first use, so skip synchronous rdna4_mem_zero_reused() on recycled VRAM blocks. */
    const BOOL skipZero = gm_buf_tex_fallback_skip_zero_ok(
        (uint32_t)d.textureType,
        (uint32_t)(d.mipmapLevelCount ?: 1u),
        (uint32_t)(d.arrayLength ?: 1u),
        (uint32_t)(d.depth ?: 1u),
        (uint32_t)(d.sampleCount ?: 1u)) ? YES : NO;
    self = [self initWithDevice:buf->_dev descriptor:d heap:nil allowHIC:NO skipZero:skipZero error:NULL];
    if (!self) {
        RDNA4LOG_DIAG_RL("tex-from-buf: OPTIMAL fallback alloc failed %lux%lu pf=%lu bpr=%lu off=%lu bufLen=%lu",
                         (unsigned long)d.width, (unsigned long)d.height,
                         (unsigned long)d.pixelFormat, (unsigned long)bpr,
                         (unsigned long)offset, (unsigned long)buf->_len);
        return nil;
    }
    _parentBuf = buf;
    _bufOff = offset;
    _bufBpr = bpr;
    _hostReadOnly = buf->_hostReadOnly;
    _bufLinear = NO;
    _bufCopyInitialDirty = YES;
    _bufSyncedGen = 0u;
    return self;
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pf {
    return [self newTextureViewWithPixelFormat:pf textureType:_tt
                                        levels:NSMakeRange(0, _mips)
                                        slices:NSMakeRange(0, _arr)
                                       swizzle:MTLTextureSwizzleChannelsDefault];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pf textureType:(MTLTextureType)tt
                                         levels:(NSRange)levelRange slices:(NSRange)sliceRange {
    return [self newTextureViewWithPixelFormat:pf textureType:tt levels:levelRange slices:sliceRange
                                       swizzle:MTLTextureSwizzleChannelsDefault];
}

/* macOS 26 MTLTextureViewDescriptor initializes pixelFormat=RGBA8Unorm(70),
 * textureType=2D, levelRange={0,1}, sliceRange={0,1}, swizzle=Default (no 0-inherit sentinels).
 * Accepts id to avoid hard-linking MTLTextureViewDescriptor on macOS 15; ARC new* family
 * returns +1 retained, non-autoreleased ownership matching newTextureViewWithPixelFormat:. */
- (id<MTLTexture>)newTextureViewWithDescriptor:(id)descriptor {
    if (!descriptor || ![descriptor respondsToSelector:@selector(pixelFormat)]) {
        return nil;
    }
    id<GarnetMTLTextureViewDescriptor> vd = (id<GarnetMTLTextureViewDescriptor>)descriptor;
    const MTLPixelFormat pf = [vd pixelFormat];
    const MTLTextureType tt = [vd respondsToSelector:@selector(textureType)]
        ? [vd textureType] : _tt;
    const NSRange levelRange = [vd respondsToSelector:@selector(levelRange)]
        ? [vd levelRange]
        : ([vd respondsToSelector:@selector(levels)] ? [vd levels] : NSMakeRange(0u, _mips));
    const NSRange sliceRange = [vd respondsToSelector:@selector(sliceRange)]
        ? [vd sliceRange]
        : ([vd respondsToSelector:@selector(slices)] ? [vd slices] : NSMakeRange(0u, _arr));
    const MTLTextureSwizzleChannels swizzle = [vd respondsToSelector:@selector(swizzle)]
        ? [vd swizzle] : MTLTextureSwizzleChannelsDefault;
    return [self newTextureViewWithPixelFormat:pf
                                   textureType:tt
                                        levels:levelRange
                                        slices:sliceRange
                                       swizzle:swizzle];
}

static VkImageAspectFlags gm_tex_single_copy_aspect(RDNA4Texture *tex, const RDNA4Fmt *f) {
    if (tex && (tex->_pf == MTLPixelFormatX32_Stencil8 ||
                tex->_pf == MTLPixelFormatStencil8 ||
                tex->_aspects == VK_IMAGE_ASPECT_STENCIL_BIT)) {
        return VK_IMAGE_ASPECT_STENCIL_BIT;
    }
    if (!f) return VK_IMAGE_ASPECT_COLOR_BIT;
    if (f->copyAspect == VK_IMAGE_ASPECT_COLOR_BIT ||
        f->copyAspect == VK_IMAGE_ASPECT_DEPTH_BIT ||
        f->copyAspect == VK_IMAGE_ASPECT_STENCIL_BIT) {
        return f->copyAspect;
    }
    if (f->barrierAspect & VK_IMAGE_ASPECT_DEPTH_BIT) return VK_IMAGE_ASPECT_DEPTH_BIT;
    if (f->barrierAspect & VK_IMAGE_ASPECT_STENCIL_BIT) return VK_IMAGE_ASPECT_STENCIL_BIT;
    return VK_IMAGE_ASPECT_COLOR_BIT;
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pf textureType:(MTLTextureType)tt
                                         levels:(NSRange)levelRange slices:(NSRange)sliceRange
                                        swizzle:(MTLTextureSwizzleChannels)swizzle {
    if (_img == VK_NULL_HANDLE || [self rdna4IsTexel]) return nil;
    if (levelRange.length == 0u || levelRange.location >= _mips ||
        levelRange.length > _mips - levelRange.location) {
        return nil;
    }
    if (sliceRange.length == 0u || sliceRange.location >= _arr ||
        sliceRange.length > _arr - sliceRange.location) {
        return nil;
    }
    if ((tt == MTLTextureType1D || tt == MTLTextureType2D || tt == MTLTextureType2DMultisample) &&
        sliceRange.length != 1u) {
        return nil;
    }
    if (tt == MTLTextureTypeCube && sliceRange.length != 6u) return nil;
    if (tt == MTLTextureTypeCubeArray && (sliceRange.length == 0u || (sliceRange.length % 6u) != 0u)) return nil;
    if (tt == MTLTextureType3D && _tt != MTLTextureType3D) return nil;

    RDNA4Texture *root = gm_tex_root(self);
    if (!root) root = self;
    if ((tt == MTLTextureTypeCube || tt == MTLTextureTypeCubeArray) &&
        !(root->_imageFlags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT)) {
        return nil;
    }

    const RDNA4Fmt *f = NULL;
    VkImageAspectFlags viewAspect = VK_IMAGE_ASPECT_COLOR_BIT;
    MTLTextureUsage viewUsage = _gmUsage;
    BOOL isStencilView = NO;

    if (rdna4_fmt_ds(root->_pf) != NULL) {
        if (root->_pf == MTLPixelFormatDepth32Float_Stencil8 && pf == MTLPixelFormatX32_Stencil8) {
            f = root->_fmt ?: rdna4_fmt(root->_pf);
            viewAspect = VK_IMAGE_ASPECT_STENCIL_BIT;
            viewUsage &= ~(MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite);
            isStencilView = YES;
        } else if (pf != root->_pf) {
            return nil;
        } else {
            f = root->_fmt ?: rdna4_fmt(pf);
            viewAspect = f ? f->viewAspect : VK_IMAGE_ASPECT_DEPTH_BIT;
        }
    } else {
        const RDNA4Fmt *rootFmt = root->_fmt ?: rdna4_fmt(root->_pf);
        if (!rootFmt) return nil;
        f = gm_fmt_bridge(gm_fmt_color_view_lookup((uint32_t)root->_pf, rootFmt->vk, (uint32_t)pf));
        if (!f) return nil;
        if (f->vk != rootFmt->vk && (pf == MTLPixelFormatA8Unorm || root->_pf == MTLPixelFormatA8Unorm) &&
            !(root->_gmUsage & MTLTextureUsagePixelFormatView)) {
            return nil;
        }
        viewAspect = f->viewAspect;
    }
    if (!f) return nil;

    BOOL storageOk = NO;
    if (root->_hasStorageUsage && !isStencilView && rdna4_fmt_ds(pf) == NULL &&
        !(f->flags & RDNA4F_BC) && _samples <= 1u && f->storageVk != VK_FORMAT_UNDEFINED) {
        const VkFormatFeatureFlags ff = rdna4_fmt_feats(f);
        if ((ff & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0u) {
            storageOk = YES;
        } else if (f->srgb != VK_FORMAT_UNDEFINED &&
                   (root->_imageFlags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT)) {
            storageOk = YES;
        }
    }
    rdna4swz_t composed;
    if (!rdna4swz_compose(gm_texture_swizzle(_swz), gm_texture_swizzle(swizzle), &composed) ||
        !rdna4swz_check(composed, root->_gmUsage, 0, true, NULL)) return nil;
    const BOOL nonIdentitySwizzle = !rdna4swz_is_identity(composed);
    if (nonIdentitySwizzle) {
        /* Swizzled views are sampled-only; strip storage/RT usage so ShaderWrite parents (e.g. GL) stay valid. */
        storageOk = NO;
        viewUsage &= ~(MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget);
    }
    if (!storageOk) {
        viewUsage &= ~MTLTextureUsageShaderWrite;
    }

    MTLTextureSwizzleChannels effSwz = MTLTextureSwizzleChannelsMake(composed.r, composed.g, composed.b, composed.a);
    RDNA4Texture *v = [[RDNA4Texture alloc] initGarnetStandinWithDevice:_dev];
    if (!v) return nil;
    v->_dev = _dev;
    v->_tt = tt;
    v->_pf = pf;
    v->_fmt = f;
    v->_w = (_w >> levelRange.location) ?: 1;
    v->_h = (_h >> levelRange.location) ?: 1;
    v->_d = (_d >> levelRange.location) ?: 1;
    v->_mips = levelRange.length;
    v->_arr = sliceRange.length;
    v->_layers = (uint32_t)v->_arr;
    v->_levels = v->_mips;
    v->_depth = v->_d;
    v->_samples = _samples;
    v->_gmUsage = viewUsage;
    VkImageUsageFlags viewVkUsage = storageOk
        ? root->_vkUsage
        : (root->_vkUsage & ~(VkImageUsageFlags)VK_IMAGE_USAGE_STORAGE_BIT);
    if (nonIdentitySwizzle) {
        viewVkUsage &= ~(VkImageUsageFlags)(VK_IMAGE_USAGE_STORAGE_BIT |
                                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                            VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT);
        if (!viewVkUsage) viewVkUsage = VK_IMAGE_USAGE_SAMPLED_BIT;
    }
    v->_vkUsage = viewVkUsage;
    v->_imageFlags = root->_imageFlags;
    v->_hasStorageUsage = storageOk;
    v->_sm = _sm;
    v->_opts = _opts;
    v->_swz = effSwz;
    v->_allowGpuOpt = _allowGpuOpt;
    v->_aspects = viewAspect;
    v->_img = _img;
    v->_layout = root->_layout;
    v->_isView = YES;
    v->_parentTex = self;
    v->_parentLevel = _parentLevel + levelRange.location;
    v->_parentSlice = _parentSlice + sliceRange.location;
    v->_hpHeap = root->_hpHeap;
    v->_hpOff = root->_hpOff;
    v->_hpSize = root->_hpSize;
    v->_resUid = rdna4_resource_uid(NULL);
    v->_swizzlePacked = gm_pack_swizzle(effSwz);
    gm_sync_ioaccel_super_ivars(v);
    if (RDNA4R.ok && RDNA4R.coreDev.vk.create_image_view) {
        VkImageViewCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = _img,
            .viewType = gm_mtl_to_vk_view_type(tt),
            .format = f->vk,
            .components = rdna4_view_map(f, effSwz),
            .subresourceRange = {
                .aspectMask = viewAspect,
                .baseMipLevel = (uint32_t)v->_parentLevel,
                .levelCount = (uint32_t)levelRange.length,
                .baseArrayLayer = (uint32_t)v->_parentSlice,
                .layerCount = (uint32_t)sliceRange.length,
            },
        };
        VkImageViewUsageCreateInfo swzUci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
            .usage = v->_vkUsage,
        };
#ifdef VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME
        swzUci.usage &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT;
#endif
        if (nonIdentitySwizzle) {
            if (!swzUci.usage) swzUci.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
            ci.pNext = &swzUci;
        }
        if (rdna4_create_image_view(&ci, v->_vkUsage, v->_imageFlags, f, &v->_view) != VK_SUCCESS ||
            v->_view == VK_NULL_HANDLE) {
            return nil;
        }
    }
    return (id<MTLTexture>)v;
}

- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
            withBytes:(const void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow
        bytesPerImage:(NSUInteger)bytesPerImage {
    if (!pixelBytes || _img == VK_NULL_HANDLE || !RDNA4R.ok || !rdna4_region_ok(self, region, level, slice, "replaceRegion"))
        return;
    const RDNA4Fmt *f = _fmt ?: rdna4_fmt(_pf);
    if (!f) return;
    const VkImageAspectFlags copyAspect = gm_tex_single_copy_aspect(self, f);
    const NSUInteger bpp = (NSUInteger)gm_tex_copy_bpp(f->vk, f->bpp, copyAspect);
    const NSUInteger bd = f->blockDim ? (NSUInteger)f->blockDim : 1u;
    const NSUInteger blockCols = (region.size.width + bd - 1u) / bd;
    const NSUInteger blockRows = (region.size.height + bd - 1u) / bd;
    const NSUInteger depth = region.size.depth ?: 1u;
    const NSUInteger tightRow = blockCols * bpp;
    const NSUInteger tightImg = tightRow * blockRows;
    const NSUInteger packedTotal = tightImg * depth;
    if (!packedTotal) return;
    const uint32_t effLevel = (uint32_t)(level + _parentLevel);
    const uint32_t effSlice = (uint32_t)(slice + _parentSlice);
    RDNA4Texture *rootTex = gm_tex_root(self);
    const BOOL fullLevel0Overwrite = (rootTex != nil && effLevel == 0u && effSlice == 0u &&
                                      region.origin.x == 0u && region.origin.y == 0u &&
                                      region.size.width == rootTex->_w && region.size.height == rootTex->_h);
    const BOOL needInitialSync = (rootTex &&
                                  (rootTex->_iosInitialDirty || rootTex->_bufCopyInitialDirty ||
                                   rdna4_tex_needs_host_upload(rootTex)) &&
                                  !fullLevel0Overwrite);
#ifdef VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME
    if (!_hostReadOnly && !needInitialSync && copyAspect != 0u &&
        garnet_radv_v021_hic_should_use_write(gm_tex_hic_enabled(self) ? 1 : 0,
                                              gm_hic_runtime_enabled() ? 1 : 0,
                                              (uint64_t)packedTotal)) {
        uint32_t memRowLen = 0u, memImgH = 0u;
        uint64_t hicPacked = 0ull;
        if (garnet_radv_v021_hic_compute_memory_strides(
                (uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)depth,
                (uint32_t)bpp, (f->flags & RDNA4F_BC) ? 1 : 0,
                (uint64_t)bytesPerRow, (uint64_t)bytesPerImage,
                &memRowLen, &memImgH, &hicPacked)) {
            VkImageLayout curLay = VK_IMAGE_LAYOUT_UNDEFINED;
            if (gm_hic_prepare_image(self, YES, &curLay)) {
                const VkMemoryToImageCopyEXT hicReg = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY_EXT,
                    .pHostPointer = pixelBytes,
                    .memoryRowLength = memRowLen,
                    .memoryImageHeight = memImgH,
                    .imageSubresource = {
                        .aspectMask = copyAspect,
                        .mipLevel = effLevel,
                        .baseArrayLayer = effSlice,
                        .layerCount = 1u,
                    },
                    .imageOffset = { (int32_t)region.origin.x, (int32_t)region.origin.y, (int32_t)region.origin.z },
                    .imageExtent = { (uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)depth },
                };
                const VkCopyMemoryToImageInfoEXT hicInfo = {
                    .sType = VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO_EXT,
                    .dstImage = _img,
                    .dstImageLayout = curLay,
                    .regionCount = 1u,
                    .pRegions = &hicReg,
                };
                if (RDNA4R.coreDev.vk.copy_memory_to_image(RDNA4R.dev, &hicInfo) == VK_SUCCESS) {
                    gm_wc_sfence();
                    if (rootTex && rootTex->_mem.map && rootTex->_mem.size >= sizeof(uint32_t)) {
                        /* Non-posted PCIe BAR0 readback drains WC posted writes and GPU HDP write
                         * FIFO into VRAM before subsequent UMQ or KIQ GPU reads. */
                        volatile uint32_t *bar0 = (volatile uint32_t *)rootTex->_mem.map;
                        uint32_t bar0Flush = *bar0;
                        (void)bar0Flush;
                    }
                    atomic_thread_fence(memory_order_seq_cst);
                    if (rootTex) {
                        const RDNA4Fmt *rf = rdna4_fmt(rootTex->_pf);
                        const VkImageAspectFlags asp = rf ? rf->barrierAspect : VK_IMAGE_ASPECT_COLOR_BIT;
                        if (rootTex->_layoutTracker.image != rootTex->_img) {
                            gm_dr_tracker_init(&rootTex->_layoutTracker, rootTex->_img, asp,
                                               gm_dr_unified_layouts_enabled(&RDNA4R.coreDev));
                        }
                        gm_dr_tracker_note_use(&rootTex->_layoutTracker, curLay, GM_LAYOUT_USE_HOST_WRITE);
                        rootTex->_layout = curLay;
                        self->_layout = curLay;
                        rootTex->_writtenDirty = YES;
                        atomic_store_explicit(&rootTex->_hicHostDirty, true, memory_order_release);
                        /* Only clear _gpuDirty when the HIC write overwrites the entire texture;
                         * partial/sub-mip/sub-slice writes leave untouched GPU-written regions
                         * that must still drain via the staging path before subsequent getBytes:. */
                        const BOOL fullTextureOverwrite =
                            (fullLevel0Overwrite && region.origin.z == 0u &&
                             depth == (rootTex->_d ?: 1u) &&
                             rootTex->_mips <= 1u && rootTex->_arr <= 1u);
                        if (fullTextureOverwrite) {
                            atomic_store_explicit(&rootTex->_gpuDirty, false, memory_order_release);
                        }
                        rootTex->_iosInitialDirty = NO;
                        rootTex->_lastWriterWasGfxAttachment = NO;
                    }
                    (void)gm_vk_note_hic_host_write(&RDNA4R.coreDev);
                    return;
                }
            }
        }
    }
#endif
    RDNA4Buffer *writeback = nil;
    if (rootTex && rootTex->_ios && !rootTex->_iosLinear && !rootTex->_vsOwned &&
        !rootTex->_ioAccelSharedVram) {
        writeback = rdna4_ios_new_writeback(rootTex);
        if (!writeback) return;
    }
    const NSUInteger srcRowStride = bytesPerRow ? bytesPerRow : tightRow;
    const NSUInteger srcImgStride = bytesPerImage ? bytesPerImage : (srcRowStride * blockRows);
    RDNA4Buffer *stg = [[RDNA4Buffer alloc] initWithDevice:_dev length:packedTotal
                                                   options:MTLResourceStorageModeShared | RDNA4_OPT_HOST_CACHED
                                                     bytes:NULL noCopy:NO readOnly:NO heap:nil];
    if (!stg || stg->_buf == VK_NULL_HANDLE || !stg->_ptr) return;
    /* Pack rows tightly so Vulkan never reads past tightRow on caller's last row or misaligns odd strides. */
    if (srcRowStride == tightRow && (depth == 1u || srcImgStride == tightImg)) {
        if (stg->_mem.devLocal &&
            gm_vk_mem_type_is_wc_bar0(&RDNA4R.coreDev.mem_props, stg->_mem.mt)) {
            gm_wc_memcpy(stg->_ptr, pixelBytes, packedTotal);
        } else {
            memcpy(stg->_ptr, pixelBytes, packedTotal);
        }
    } else {
        const uint8_t *src = (const uint8_t *)pixelBytes;
        uint8_t *dst = (uint8_t *)stg->_ptr;
        for (NSUInteger z = 0u; z < depth; ++z) {
            const uint8_t *srcSlice = src + z * srcImgStride;
            uint8_t *dstSlice = dst + z * tightImg;
            for (NSUInteger r = 0u; r < blockRows; ++r) {
                memcpy(dstSlice + r * tightRow, srcSlice + r * srcRowStride, tightRow);
            }
        }
    }
    if (stg->_mem.devLocal) gm_wc_sfence();
    const BOOL lockManaged = (rootTex && rootTex->_parentBuf && rootTex->_parentBuf->_hasManaged &&
                              rootTex->_parentBuf->_managed.managed_dual &&
                              [rootTex->_parentBuf rdna4ManagedHasDirty]);
    if (lockManaged) {
        atomic_fetch_add_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
        pthread_mutex_lock(&RDNA4R.managedMgr.submit_mu);
    }
    __block BOOL recordedWriteback = NO;
    BOOL unresolved = NO;
    const BOOL copied = rdna4_oneshot(NULL, ^(VkCommandBuffer cmd) {
        /* Flush pending Managed parent buffer shadow writes before partial overwrites or linear writes. */
        if (lockManaged && RDNA4R.coreDev.vk.cmd_copy_buffer) {
            garnet_managed_range_t ranges[GARNET_MANAGED_MAX_RANGES];
            uint32_t nr = 0u;
            while ((nr = gm_managed_drain_buf_dirty(&RDNA4R.managedMgr, &rootTex->_parentBuf->_managed,
                                                    ranges, GARNET_MANAGED_MAX_RANGES)) > 0u) {
                VkBufferCopy copies[GARNET_MANAGED_MAX_RANGES];
                for (uint32_t ci = 0u; ci < nr; ++ci) {
                    copies[ci] = (VkBufferCopy){ ranges[ci].offset, ranges[ci].offset, ranges[ci].length };
                }
                RDNA4R.coreDev.vk.cmd_copy_buffer(cmd, rootTex->_parentBuf->_managed.shadow_buf,
                                                  rootTex->_parentBuf->_managed.vram_buf, nr, copies);
            }
            if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
                VkMemoryBarrier mb = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                };
                RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                                       0u, 1u, &mb, 0u, NULL, 0u, NULL);
            }
        }
        if (needInitialSync) rdna4_tex_sync_host_upload(cmd, self);
        VkImageLayout dstLay = rdna4_use_layout(self, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        if (rootTex && rootTex->_iosLinear) {
            if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
                const VkImageLayout oldL = (rootTex->_layout == VK_IMAGE_LAYOUT_PREINITIALIZED)
                    ? VK_IMAGE_LAYOUT_PREINITIALIZED : VK_IMAGE_LAYOUT_GENERAL;
                VkImageMemoryBarrier lb = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                    .oldLayout = oldL,
                    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = rootTex->_img,
                    .subresourceRange = { copyAspect, 0u, (uint32_t)(rootTex->_mips ?: 1u), 0u, (uint32_t)(rootTex->_arr ?: 1u) },
                };
                RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                                       VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                       0u, 0u, NULL, 0u, NULL, 1u, &lb);
            }
            [rootTex rdna4LinearDidSubmit];
            dstLay = VK_IMAGE_LAYOUT_GENERAL;
        } else {
            rdna4_tex_to(cmd, self, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        }
        VkBufferImageCopy bic = {
            .bufferOffset = 0u,
            .bufferRowLength = 0u,
            .bufferImageHeight = 0u,
            .imageSubresource = {
                .aspectMask = copyAspect,
                .mipLevel = effLevel,
                .baseArrayLayer = effSlice,
                .layerCount = 1u,
            },
            .imageOffset = { (int32_t)region.origin.x, (int32_t)region.origin.y, (int32_t)region.origin.z },
            .imageExtent = { (uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)depth },
        };
        if (RDNA4R.coreDev.vk.cmd_copy_buffer_to_image) {
            RDNA4R.coreDev.vk.cmd_copy_buffer_to_image(cmd, stg->_buf, _img, dstLay, 1u, &bic);
        }
        rdna4_tex_mark_written(self);
        if (rootTex) {
            if (fullLevel0Overwrite || needInitialSync) rootTex->_bufCopyInitialDirty = NO;
            if (rootTex->_bufLinear && rootTex->_parentBuf) {
                [rootTex->_parentBuf rdna4NotePreEncodeWrite:YES optimalTex:NO];
                if (rootTex->_parentBuf->_hasManaged && rootTex->_parentBuf->_managed.managed_dual &&
                    RDNA4R.coreDev.vk.cmd_copy_buffer &&
                    rootTex->_parentBuf->_managed.vram_buf != VK_NULL_HANDLE &&
                    rootTex->_parentBuf->_managed.shadow_buf != VK_NULL_HANDLE) {
                    if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
                        VkMemoryBarrier mb = {
                            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                        };
                        RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                               VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                               0u, 1u, &mb, 0u, NULL, 0u, NULL);
                    }
                    VkBufferCopy sc = { 0u, 0u, rootTex->_parentBuf->_managed.length };
                    RDNA4R.coreDev.vk.cmd_copy_buffer(cmd, rootTex->_parentBuf->_managed.vram_buf,
                                                      rootTex->_parentBuf->_managed.shadow_buf, 1u, &sc);
                    rdna4_host_visibility_barrier(cmd);
                    rootTex->_parentBuf->_managed.vram_dirty_for_host = false;
                }
            } else if (rootTex->_parentBuf && ![rootTex rdna4IsTexel] && !rootTex->_hostReadOnly) {
                (void)rdna4_ios_writeback_ex(cmd, rootTex, YES);
            } else if (writeback) {
                recordedWriteback = rdna4_ios_record_writeback(cmd, rootTex, writeback, NO);
            }
        }
        if (rootTex && rootTex->_iosLinear) {
            rdna4_host_visibility_barrier(cmd);
        } else {
            rdna4_tex_to(cmd, self, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
    }, &unresolved);
    if (copied && recordedWriteback) {
        (void)rdna4_ios_publish_staging(rootTex, writeback);
    } else if (copied && rootTex && rootTex->_ioAccelSharedVram) {
        (void)rdna4_ioaccel_res_publish_write(rootTex, 0u, 0ull);
    } else if (unresolved && writeback) {
        rdna4_quarantine(@[self, stg, writeback], VK_ERROR_DEVICE_LOST);
    }
    if (lockManaged) {
        pthread_mutex_unlock(&RDNA4R.managedMgr.submit_mu);
        atomic_fetch_sub_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
    }
}

- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level
            withBytes:(const void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow {
    [self replaceRegion:region mipmapLevel:level slice:0 withBytes:pixelBytes
            bytesPerRow:bytesPerRow bytesPerImage:0];
}

- (void)getBytes:(void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow
   bytesPerImage:(NSUInteger)bytesPerImage fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice {
    if (!pixelBytes || _img == VK_NULL_HANDLE || !RDNA4R.ok || !rdna4_region_ok(self, region, level, slice, "getBytes"))
        return;
    const RDNA4Fmt *f = _fmt ?: rdna4_fmt(_pf);
    if (!f) return;
    const VkImageAspectFlags copyAspect = gm_tex_single_copy_aspect(self, f);
    const NSUInteger bpp = (NSUInteger)gm_tex_copy_bpp(f->vk, f->bpp, copyAspect);
    const NSUInteger bd = f->blockDim ? (NSUInteger)f->blockDim : 1u;
    const NSUInteger blockCols = (region.size.width + bd - 1u) / bd;
    const NSUInteger blockRows = (region.size.height + bd - 1u) / bd;
    const NSUInteger depth = region.size.depth ?: 1u;
    const NSUInteger tightRow = blockCols * bpp;
    const NSUInteger tightImg = tightRow * blockRows;
    const NSUInteger packedTotal = tightImg * depth;
    if (!packedTotal) return;
    const uint32_t effLevel = (uint32_t)(level + _parentLevel);
    const uint32_t effSlice = (uint32_t)(slice + _parentSlice);
    RDNA4Texture *rootTex = gm_tex_root(self);
    const BOOL needInitialSync = (rootTex && !rootTex->_gpuDirty &&
                                  (rootTex->_iosInitialDirty || rootTex->_bufCopyInitialDirty ||
                                   rdna4_tex_needs_host_upload(rootTex)));
#ifdef VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME
    if (!needInitialSync && copyAspect != 0u &&
        garnet_radv_v021_hic_should_use_read(gm_tex_hic_enabled(self) ? 1 : 0,
                                             gm_hic_runtime_enabled() ? 1 : 0,
                                             (uint64_t)packedTotal,
                                             gm_hic_read_max_bytes())) {
        uint32_t memRowLen = 0u, memImgH = 0u;
        uint64_t hicPacked = 0ull;
        if (garnet_radv_v021_hic_compute_memory_strides(
                (uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)depth,
                (uint32_t)bpp, (f->flags & RDNA4F_BC) ? 1 : 0,
                (uint64_t)bytesPerRow, (uint64_t)bytesPerImage,
                &memRowLen, &memImgH, &hicPacked)) {
            VkImageLayout curLay = VK_IMAGE_LAYOUT_UNDEFINED;
            if (gm_hic_prepare_image(self, NO, &curLay)) {
                const VkImageToMemoryCopyEXT hicReg = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_TO_MEMORY_COPY_EXT,
                    .pHostPointer = pixelBytes,
                    .memoryRowLength = memRowLen,
                    .memoryImageHeight = memImgH,
                    .imageSubresource = {
                        .aspectMask = copyAspect,
                        .mipLevel = effLevel,
                        .baseArrayLayer = effSlice,
                        .layerCount = 1u,
                    },
                    .imageOffset = { (int32_t)region.origin.x, (int32_t)region.origin.y, (int32_t)region.origin.z },
                    .imageExtent = { (uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)depth },
                };
                const VkCopyImageToMemoryInfoEXT hicInfo = {
                    .sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_MEMORY_INFO_EXT,
                    .srcImage = _img,
                    .srcImageLayout = curLay,
                    .regionCount = 1u,
                    .pRegions = &hicReg,
                };
                if (RDNA4R.coreDev.vk.copy_image_to_memory(RDNA4R.dev, &hicInfo) == VK_SUCCESS) {
                    if (rootTex) {
                        rootTex->_gpuDirty = NO;
                        rootTex->_lastWriterWasGfxAttachment = NO;
                    }
                    return;
                }
            }
        }
    }
#endif
    const NSUInteger dstRowStride = bytesPerRow ? bytesPerRow : tightRow;
    const NSUInteger dstImgStride = bytesPerImage ? bytesPerImage : (dstRowStride * blockRows);
    if (rootTex && rootTex->_ioAccelSharedVram) {
        VkSemaphore waitSem = VK_NULL_HANDLE;
        uint64_t waitVal = 0ull;
        if (rdna4_ioaccel_res_sync_seed(rootTex, &waitSem, &waitVal) &&
            waitSem != VK_NULL_HANDLE && waitVal > 0ull &&
            RDNA4R.coreDev.vk.wait_semaphores) {
            VkSemaphoreWaitInfo wi = {
                .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
                .semaphoreCount = 1u,
                .pSemaphores = &waitSem,
                .pValues = &waitVal,
            };
            (void)RDNA4R.coreDev.vk.wait_semaphores(RDNA4R.dev, &wi, RDNA4N_WAIT_CAP_NS);
        }
    }
    RDNA4Buffer *stg = [[RDNA4Buffer alloc] initWithDevice:_dev length:packedTotal
                                                   options:MTLResourceStorageModeShared | RDNA4_OPT_HOST_CACHED
                                                     bytes:NULL noCopy:NO readOnly:NO heap:nil];
    if (!stg || stg->_buf == VK_NULL_HANDLE || !stg->_ptr) return;
    const BOOL lockManaged = (rootTex && rootTex->_parentBuf && rootTex->_parentBuf->_hasManaged &&
                              rootTex->_parentBuf->_managed.managed_dual &&
                              [rootTex->_parentBuf rdna4ManagedHasDirty]);
    if (lockManaged) {
        atomic_fetch_add_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
        pthread_mutex_lock(&RDNA4R.managedMgr.submit_mu);
    }
    BOOL ok = rdna4_oneshot(NULL, ^(VkCommandBuffer cmd) {
        if (lockManaged && RDNA4R.coreDev.vk.cmd_copy_buffer) {
            garnet_managed_range_t ranges[GARNET_MANAGED_MAX_RANGES];
            uint32_t nr = 0u;
            while ((nr = gm_managed_drain_buf_dirty(&RDNA4R.managedMgr, &rootTex->_parentBuf->_managed,
                                                    ranges, GARNET_MANAGED_MAX_RANGES)) > 0u) {
                VkBufferCopy copies[GARNET_MANAGED_MAX_RANGES];
                for (uint32_t ci = 0u; ci < nr; ++ci) {
                    copies[ci] = (VkBufferCopy){ ranges[ci].offset, ranges[ci].offset, ranges[ci].length };
                }
                RDNA4R.coreDev.vk.cmd_copy_buffer(cmd, rootTex->_parentBuf->_managed.shadow_buf,
                                                  rootTex->_parentBuf->_managed.vram_buf, nr, copies);
            }
            if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
                VkMemoryBarrier mb = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                };
                RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                                       0u, 1u, &mb, 0u, NULL, 0u, NULL);
            }
        }
        if (needInitialSync) rdna4_tex_sync_host_upload(cmd, self);
        VkImageLayout prev = rootTex ? rootTex->_layout : _layout;
        VkImageLayout srcLay = rdna4_use_layout(self, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        if (rootTex && rootTex->_iosLinear) {
            if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
                const VkImageLayout oldL = (rootTex->_layout == VK_IMAGE_LAYOUT_PREINITIALIZED)
                    ? VK_IMAGE_LAYOUT_PREINITIALIZED : VK_IMAGE_LAYOUT_GENERAL;
                VkImageMemoryBarrier lb = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                    .oldLayout = oldL,
                    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = rootTex->_img,
                    .subresourceRange = { copyAspect, 0u, (uint32_t)(rootTex->_mips ?: 1u), 0u, (uint32_t)(rootTex->_arr ?: 1u) },
                };
                RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                                       VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                       0u, 0u, NULL, 0u, NULL, 1u, &lb);
            }
            [rootTex rdna4LinearDidSubmit];
            srcLay = VK_IMAGE_LAYOUT_GENERAL;
        } else {
            rdna4_tex_to(cmd, self, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        }
        VkBufferImageCopy bic = {
            .bufferOffset = 0u,
            .bufferRowLength = 0u,
            .bufferImageHeight = 0u,
            .imageSubresource = {
                .aspectMask = copyAspect,
                .mipLevel = effLevel,
                .baseArrayLayer = effSlice,
                .layerCount = 1u,
            },
            .imageOffset = { (int32_t)region.origin.x, (int32_t)region.origin.y, (int32_t)region.origin.z },
            .imageExtent = { (uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)depth },
        };
        if (RDNA4R.coreDev.vk.cmd_copy_image_to_buffer) {
            RDNA4R.coreDev.vk.cmd_copy_image_to_buffer(cmd, _img, srcLay, stg->_buf, 1u, &bic);
        }
        rdna4_host_visibility_barrier(cmd);
        if (!(rootTex && rootTex->_iosLinear) &&
            prev != VK_IMAGE_LAYOUT_UNDEFINED && prev != VK_IMAGE_LAYOUT_PREINITIALIZED && prev != srcLay) {
            rdna4_tex_to(cmd, self, prev);
        }
    }, NULL);
    if (lockManaged) {
        pthread_mutex_unlock(&RDNA4R.managedMgr.submit_mu);
        atomic_fetch_sub_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
    }
    if (!ok) return;
    /* Write only tightRow bytes per row so callers with larger bytesPerRow (e.g. 1x1 readback) never suffer overrun. */
    if (dstRowStride == tightRow && (depth == 1u || dstImgStride == tightImg)) {
        memcpy(pixelBytes, stg->_ptr, packedTotal);
    } else {
        const uint8_t *src = (const uint8_t *)stg->_ptr;
        uint8_t *dst = (uint8_t *)pixelBytes;
        for (NSUInteger z = 0u; z < depth; ++z) {
            const uint8_t *srcSlice = src + z * tightImg;
            uint8_t *dstSlice = dst + z * dstImgStride;
            for (NSUInteger r = 0u; r < blockRows; ++r) {
                memcpy(dstSlice + r * dstRowStride, srcSlice + r * tightRow, tightRow);
            }
        }
    }
}

- (void)getBytes:(void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow
      fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level {
    [self getBytes:pixelBytes bytesPerRow:bytesPerRow bytesPerImage:0
        fromRegion:region mipmapLevel:level slice:0];
}

static void gm_texel_view_retire_cb(void *arg) {
    VkBufferView bv = (VkBufferView)(uintptr_t)arg;
    if (bv != VK_NULL_HANDLE && RDNA4R.ok && g_vkDestroyBufferView) {
        g_vkDestroyBufferView(RDNA4R.dev, bv, NULL);
    }
}

static void gm_linimg_retire_cb(void *arg) {
    VkDeviceMemory mem = (VkDeviceMemory)(uintptr_t)arg;
    if (mem != VK_NULL_HANDLE) rdna4_linimg_release(mem);
}

static void gm_ioaccel_vram_mem_retire_cb(void *arg) {
    VkDeviceMemory mem = (VkDeviceMemory)(uintptr_t)arg;
    if (mem != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.free_memory) {
        RDNA4R.coreDev.vk.free_memory(RDNA4R.dev, mem, NULL);
    }
}

- (void)dealloc {
    rdna4_v4_texture_release(self);
    if (_shadowFenceHeld && _shadowFenceToken) {
        rdna4_shadow_fence_release(_shadowFenceToken);
        _shadowFenceHeld = NO;
    }
    uint64_t ser = gm_memory_pool_retire_serial(&RDNA4P.core);
    if (_ioAccelSharedVram) {
        if (_vsId) { rdna4_vs_put(_vsId); _vsId = 0ull; }
        /* Defer RADV VkImageView(s), VkImage, and VkDeviceMemory (unmap VA + RDNA4N_SEL_BOFREE)
         * at submitted_serial so in-flight GPU work (including commandBufferWithUnretainedReferences
         * and deferred bindless lifetimes) never UAFs. GarnetSharedVramBo is independently
         * refcounted by RADV's Session BO handle, so VRAM stays alive safely across
         * -[MTLIOAccelTexture dealloc] -> IOAccelResourceRelease(). Because
         * gm_memory_pool_defer_callback is strictly FIFO behind defer_image items, all views
         * and VkImage are destroyed before vkFreeMemory runs. */
        if (RDNA4R.ok) {
            if (_lvViews) {
                for (NSNumber *vnum in _lvViews.allValues) {
                    VkImageView lv = (VkImageView)(uintptr_t)[vnum unsignedLongLongValue];
                    if (lv != VK_NULL_HANDLE) {
                        gm_memory_pool_defer_image(&RDNA4P.core, VK_NULL_HANDLE, lv,
                                                   VK_NULL_HANDLE, 0ull, 0u, false, ser);
                    }
                }
                [_lvViews removeAllObjects];
            }
            if (_stViews) {
                for (NSNumber *vnum in _stViews.allValues) {
                    VkImageView sv = (VkImageView)(uintptr_t)[vnum unsignedLongLongValue];
                    if (sv != VK_NULL_HANDLE) {
                        gm_memory_pool_defer_image(&RDNA4P.core, VK_NULL_HANDLE, sv,
                                                   VK_NULL_HANDLE, 0ull, 0u, false, ser);
                    }
                }
                [_stViews removeAllObjects];
            }
            VkImage deferImg = _img;
            VkImageView deferView = _view;
            VkDeviceMemory deferMem = _mem.mem;
            _img = VK_NULL_HANDLE;
            _view = VK_NULL_HANDLE;
            _mem.mem = VK_NULL_HANDLE;
            if (_ioAccelVramCached) {
                if (deferMem != VK_NULL_HANDLE) {
                    gm_memory_pool_defer_callback(&RDNA4P.core, gm_ioaccel_vram_cache_retire_cb,
                                                  (void *)(uintptr_t)deferMem, ser);
                }
            } else {
                if (deferImg != VK_NULL_HANDLE || deferView != VK_NULL_HANDLE) {
                    gm_memory_pool_defer_image(&RDNA4P.core, deferImg, deferView,
                                               VK_NULL_HANDLE, 0ull, 0u, false, ser);
                }
                if (deferMem != VK_NULL_HANDLE) {
                    gm_memory_pool_defer_callback(&RDNA4P.core, gm_ioaccel_vram_mem_retire_cb,
                                                  (void *)(uintptr_t)deferMem, ser);
                }
            }
        } else {
            VkDeviceMemory deferMem = _mem.mem;
            _img = VK_NULL_HANDLE;
            _view = VK_NULL_HANDLE;
            _mem.mem = VK_NULL_HANDLE;
            if (_ioAccelVramCached && deferMem != VK_NULL_HANDLE) {
                gm_ioaccel_vram_cache_unref(&g_ioAccelVramCache, deferMem, rdna4_now(), gm_ioaccel_vram_pressure_level());
            }
        }
        _ioAccelVramCached = NO;
        _ioAccelAnchor = nil;
        _ioAccelBoHandle = 0u;
        _ioAccelSyncFenceToken = 0ull;
        _ioAccelSyncFenceVal = 0ull;
        gm_clear_ioaccel_super_iosurface(self);
        if (_ios) {
            CFRelease(_ios);
            _ios = NULL;
        }
        return;
    }
    if (_texelView != VK_NULL_HANDLE && RDNA4R.ok && g_vkDestroyBufferView) {
        gm_memory_pool_defer_callback(&RDNA4P.core, gm_texel_view_retire_cb,
                                      (void *)(uintptr_t)_texelView, ser);
        _texelView = VK_NULL_HANDLE;
    }
    if (_lvViews && RDNA4R.ok) {
        for (NSNumber *vnum in _lvViews.allValues) {
            VkImageView lv = (VkImageView)(uintptr_t)[vnum unsignedLongLongValue];
            if (lv != VK_NULL_HANDLE) {
                gm_memory_pool_defer_image(&RDNA4P.core, VK_NULL_HANDLE, lv,
                                           VK_NULL_HANDLE, 0ull, 0u, false, ser);
            }
        }
        [_lvViews removeAllObjects];
    }
    if (_stViews && RDNA4R.ok) {
        for (NSNumber *vnum in _stViews.allValues) {
            VkImageView sv = (VkImageView)(uintptr_t)[vnum unsignedLongLongValue];
            if (sv != VK_NULL_HANDLE) {
                gm_memory_pool_defer_image(&RDNA4P.core, VK_NULL_HANDLE, sv,
                                           VK_NULL_HANDLE, 0ull, 0u, false, ser);
            }
        }
        [_stViews removeAllObjects];
    }
    VkImageView deferView = _view;
    _view = VK_NULL_HANDLE;
    if (_iosLinearCached && _iosLinearMem != VK_NULL_HANDLE) {
        VkDeviceMemory deferLinMem = _iosLinearMem;
        _iosLinearMem = VK_NULL_HANDLE;
        if (RDNA4R.ok) {
            if (deferView != VK_NULL_HANDLE) {
                gm_memory_pool_defer_image(&RDNA4P.core, VK_NULL_HANDLE, deferView,
                                           VK_NULL_HANDLE, 0ull, 0u, false, ser);
            }
            gm_memory_pool_defer_callback(&RDNA4P.core, gm_linimg_retire_cb,
                                          (void *)(uintptr_t)deferLinMem, ser);
        } else {
            rdna4_linimg_release(deferLinMem);
        }
    } else if (!_isView && !_vsOwned) {
        VkImage deferImg = _img;
        _img = VK_NULL_HANDLE;
        if ((deferImg != VK_NULL_HANDLE || deferView != VK_NULL_HANDLE) && RDNA4R.ok) {
            gm_memory_pool_defer_image(&RDNA4P.core, deferImg, deferView,
                                       VK_NULL_HANDLE, 0ull, 0u, false, ser);
        }
        if (_trackedHeapTex && _hpHeap) {
            [(RDNA4Heap *)_hpHeap rdna4UntrackTexture];
            _trackedHeapTex = NO;
        }
        if (_hpHeap && _heapAllocId) {
            uint64_t aid = __atomic_exchange_n(&_heapAllocId, 0ull, __ATOMIC_ACQ_REL);
            if (aid) [(RDNA4Heap *)_hpHeap rdna4ReleaseAliasSpan:aid immediateIfIdle:NO];
        } else if (!_hpHeap && _mem.mem != VK_NULL_HANDLE) {
            rdna4_mem_free(&_mem);
        }
    } else if (deferView != VK_NULL_HANDLE && RDNA4R.ok) {
        gm_memory_pool_defer_image(&RDNA4P.core, VK_NULL_HANDLE, deferView,
                                   VK_NULL_HANDLE, 0ull, 0u, false, ser);
    }
    /* Release g_vsCache ref AFTER deferring VkImageView so FIFO retirement always destroys
     * the view before any concurrent eviction can destroy the cache-owned VkImage. */
    if (_vsId) {
        rdna4_vs_put(_vsId);
        _vsId = 0ull;
    }
    gm_clear_ioaccel_super_iosurface(self);
    if (_ios) CFRelease(_ios);
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (MTLTextureType)textureType { return _tt; }
- (MTLPixelFormat)pixelFormat { return _pf; }
- (NSUInteger)width { return _w; }
- (NSUInteger)height { return _h; }
- (NSUInteger)depth { return _d; }
- (NSUInteger)mipmapLevelCount { return _mips; }
- (NSUInteger)arrayLength { return _arr; }
- (NSUInteger)sampleCount { return _samples; }
- (MTLTextureUsage)usage { return _gmUsage; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)_sm; }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)(_opts & 0xfu); }
- (MTLHazardTrackingMode)hazardTrackingMode { return (MTLHazardTrackingMode)((_opts >> 8) & 0x3u); }
- (MTLResourceOptions)resourceOptions { return (_sm << 4) | (_opts & 0xfu) | (_opts & 0x300u); }
- (NSUInteger)allocatedSize {
    if (_mem.size) return (NSUInteger)_mem.size;
    if (_hpSize) return _hpSize;
    if (_parentBuf) return _parentBuf->_len;
    const RDNA4Fmt *f = rdna4_fmt(_pf);
    return _w * _h * _d * _arr * (f && f->bpp ? (NSUInteger)f->bpp : 4u);
}
- (BOOL)isShareable { return _ios != NULL; }
- (MTLTextureSwizzleChannels)swizzle { return _swz; }
- (id<MTLResource>)rootResource { return _parentTex ? [_parentTex rootResource] : (id<MTLResource>)(_parentBuf ?: (id)self); }
- (BOOL)allowGPUOptimizedContents { return _allowGpuOpt; }
- (id<MTLTexture>)parentTexture { return (id<MTLTexture>)_parentTex; }
- (NSUInteger)parentRelativeLevel { return _parentLevel; }
- (NSUInteger)parentRelativeSlice { return _parentSlice; }
- (id<MTLBuffer>)buffer { return (id<MTLBuffer>)_parentBuf; }
- (NSUInteger)bufferOffset { return _bufOff; }
- (NSUInteger)bufferBytesPerRow { return _bufBpr; }
- (IOSurfaceRef)iosurface { return _ios; }
- (NSUInteger)iosurfacePlane { return _iosPlane; }
- (BOOL)isFramebufferOnly { return _gmFramebufferOnly; }
- (VkImage)vkImage { return _img; }
- (VkImageView)vkView { return _view; }
- (VkImageView)rdna4AttachmentViewLevel:(NSUInteger)level slice:(NSUInteger)slice layerCount:(NSUInteger)layerCount {
    if (_pf == MTLPixelFormatA8Unorm && !(_vkUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
        return VK_NULL_HANDLE;
    const NSUInteger layers = layerCount ?: 1u;
    const RDNA4Fmt *f = _fmt;
    VkComponentMapping cm = rdna4_view_map(f, _swz);
    if (level == 0u && slice == 0u && layers <= 1u &&
        _mips <= 1u && _arr <= 1u && _tt != MTLTextureType3D && _tt != MTLTextureTypeCube &&
        _tt != MTLTextureTypeCubeArray && _tt != MTLTextureType2DArray && _tt != MTLTextureType1DArray &&
        f && f->viewAspect == f->barrierAspect && rdna4_is_identity_map(&cm) &&
        _view != VK_NULL_HANDLE) {
        return _view;
    }
    if (_img == VK_NULL_HANDLE || !f || !RDNA4R.ok || !RDNA4R.coreDev.vk.create_image_view) return VK_NULL_HANDLE;
    RDNA4Texture *root = gm_tex_root(self);
    const uint32_t effLevel = (uint32_t)(_parentLevel + level);
    const uint32_t effSlice = (uint32_t)(_parentSlice + slice);
    const uint64_t key = ((uint64_t)effLevel << 32) | ((uint64_t)effSlice << 12) | ((uint64_t)layers & 0xfffu);
    @synchronized (self) {
        if (!_lvViews) _lvViews = [NSMutableDictionary dictionary];
        NSNumber *cached = _lvViews[@(key)];
        if (cached) return (VkImageView)(uintptr_t)[cached unsignedLongLongValue];
        VkImageViewCreateInfo vci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = _img,
            .viewType = (layers > 1u) ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
            .format = f->vk,
            .components = {
                VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
            },
            .subresourceRange = {
                .aspectMask = f->barrierAspect,
                .baseMipLevel = effLevel,
                .levelCount = 1u,
                .baseArrayLayer = effSlice,
                .layerCount = (uint32_t)layers,
            },
        };
        VkImageView av = VK_NULL_HANDLE;
        VkImageUsageFlags u = root ? root->_vkUsage : _vkUsage;
        VkImageCreateFlags fl = root ? root->_imageFlags : _imageFlags;
        if (rdna4_create_image_view(&vci, u, fl, f, &av) == VK_SUCCESS && av != VK_NULL_HANDLE) {
            _lvViews[@(key)] = @((uint64_t)(uintptr_t)av);
            return av;
        }
    }
    return VK_NULL_HANDLE;
}

- (VkImageView)rdna4StorageViewForMip:(uint32_t)lv {
    if (_img == VK_NULL_HANDLE || !RDNA4R.ok || !RDNA4R.coreDev.vk.create_image_view) return VK_NULL_HANDLE;
    const RDNA4Fmt *f = _pf == MTLPixelFormatA8Unorm ? _fmt : rdna4_fmt(_pf);
    if (!f || (f->flags & RDNA4F_BC) || rdna4_fmt_ds(_pf) || gm_fmt_is_422((uint32_t)_pf) ||
        _samples > 1u || lv >= (_mips ?: 1u)) {
        return VK_NULL_HANDLE;
    }
    VkFormat stVk = (f->storageVk != VK_FORMAT_UNDEFINED) ? f->storageVk : f->vk;
    VkComponentMapping cm = rdna4_view_map(f, _swz);
    if (lv == 0u && (_mips ?: 1u) <= 1u && stVk == f->vk && rdna4_is_identity_map(&cm) &&
        _tt != MTLTextureTypeCube && _tt != MTLTextureTypeCubeArray && _view != VK_NULL_HANDLE) {
        return _view;
    }
    const uint32_t effLevel = (uint32_t)(_parentLevel + lv);
    const uint32_t effSlice = (uint32_t)_parentSlice;
    const uint32_t layers = (_tt == MTLTextureType3D) ? 1u : (uint32_t)(_arr ?: 1u);
    const VkImageViewType vt = (_tt == MTLTextureTypeCube || _tt == MTLTextureTypeCubeArray)
        ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : gm_mtl_to_vk_view_type(_tt);
    @synchronized (self) {
        if (!_stViews) _stViews = [NSMutableDictionary dictionary];
        NSNumber *cached = _stViews[@(lv)];
        if (cached) return (VkImageView)(uintptr_t)[cached unsignedLongLongValue];
        VkImageViewCreateInfo vci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = _img,
            .viewType = vt,
            .format = stVk,
            .components = {
                VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
            },
            .subresourceRange = {
                .aspectMask = f->viewAspect,
                .baseMipLevel = effLevel,
                .levelCount = 1u,
                .baseArrayLayer = effSlice,
                .layerCount = layers,
            },
        };
        VkImageView sv = VK_NULL_HANDLE;
        if (RDNA4R.coreDev.vk.create_image_view(RDNA4R.dev, &vci, NULL, &sv) == VK_SUCCESS && sv != VK_NULL_HANDLE) {
            _stViews[@(lv)] = @((uint64_t)(uintptr_t)sv);
            return sv;
        }
    }
    return VK_NULL_HANDLE;
}
- (BOOL)rdna4IsIOS {
    RDNA4Texture *root = gm_tex_root(self);
    return root != nil && root->_ios != NULL;
}
- (BOOL)rdna4IOSLinear {
    RDNA4Texture *root = gm_tex_root(self);
    return root ? root->_iosLinear : _iosLinear;
}
- (BOOL)rdna4HostReadOnly { return _hostReadOnly; }
- (BOOL)rdna4IsDS { return rdna4_fmt_ds(_pf) != NULL; }
- (BOOL)rdna4IsUInt { const gm_fmt_info_t *fi = gm_fmt_lookup((uint32_t)_pf); return fi && fi->kind == GM_FMT_KIND_UINT; }
- (BOOL)rdna4IsSInt { const gm_fmt_info_t *fi = gm_fmt_lookup((uint32_t)_pf); return fi && fi->kind == GM_FMT_KIND_SINT; }
- (BOOL)rdna4IsTexel { return _tt == MTLTextureTypeTextureBuffer && _parentBuf != nil; }
- (BOOL)rdna4TexelWritable { return [self rdna4IsTexel] && ((_gmUsage & MTLTextureUsageShaderWrite) != 0); }
- (RDNA4Buffer *)rdna4TexelBuffer { return [self rdna4IsTexel] ? _parentBuf : nil; }
- (VkBufferView)rdna4TexelView { return _texelView; }
- (uint32_t)rdna4Samples { return _samples ? (uint32_t)_samples : 1u; }
- (uint32_t)rdna4Layers { return _layers ? _layers : (_arr ? (uint32_t)_arr : 1u); }
- (BOOL)isCompressed { const RDNA4Fmt *f = rdna4_fmt(_pf); return f && (f->flags & RDNA4F_BC) != 0; }
- (NSUInteger)bytesPerPixel { const RDNA4Fmt *f = rdna4_fmt(_pf); return f ? (NSUInteger)f->bpp : 4u; }
- (VkImageAspectFlags)rdna4Aspects { return _aspects ? _aspects : VK_IMAGE_ASPECT_COLOR_BIT; }
- (VkImageAspectFlags)rdna4CopyAspect { return gm_tex_single_copy_aspect(self, _fmt ?: rdna4_fmt(_pf)); }
- (void *)rdna4IBase {
    RDNA4Texture *root = gm_tex_root(self);
    if (root && root->_ios) {
        return IOSurfaceGetPlaneCount(root->_ios) > 0
            ? IOSurfaceGetBaseAddressOfPlane(root->_ios, root->_iosPlane)
            : IOSurfaceGetBaseAddress(root->_ios);
    }
    if (root && root->_parentBuf && root->_parentBuf->_ptr && root->_bufOff < root->_parentBuf->_len) {
        return (uint8_t *)root->_parentBuf->_ptr + root->_bufOff;
    }
    return NULL;
}
- (NSUInteger)rdna4IOSBytesPerRow {
    RDNA4Texture *root = gm_tex_root(self);
    if (!root || !root->_ios) return root ? root->_bufBpr : _bufBpr;
    return IOSurfaceGetPlaneCount(root->_ios) > 0
        ? IOSurfaceGetBytesPerRowOfPlane(root->_ios, root->_iosPlane)
        : IOSurfaceGetBytesPerRow(root->_ios);
}
- (NSUInteger)rdna4MipLevel:(NSUInteger)l { return _parentLevel + l; }
- (NSUInteger)rdna4Slice:(NSUInteger)s { return _parentSlice + s; }
- (VkImageLayout)layout {
    RDNA4Texture *root = gm_tex_root(self);
    return root ? root->_layout : _layout;
}
- (void)setLayout:(VkImageLayout)layout {
    RDNA4Texture *root = gm_tex_root(self);
    if (root) {
        root->_layout = layout;
        root->_layoutTracker.current_layout = layout;
        if (root->_vsOwned && root->_vsId) rdna4_vs_set_layout(root->_vsId, layout);
        if (root->_ioAccelVramCached && root->_mem.mem != VK_NULL_HANDLE) {
            gm_ioaccel_vram_cache_set_layout(&g_ioAccelVramCache, root->_mem.mem, layout);
        }
    }
    _layout = layout;
}
- (BOOL)rdna4LastWriterWasGfxAttachment { return _lastWriterWasGfxAttachment; }
- (void)rdna4SetLastWriterWasGfxAttachment:(BOOL)v {
    _lastWriterWasGfxAttachment = v;
    RDNA4Texture *root = gm_tex_root(self);
    if (root && root->_vsOwned && root->_vsId) {
        rdna4_vs_set_last_writer_gfx_att(root->_vsId, v);
    }
}
- (BOOL)rdna4IsDisp {
    RDNA4Texture *root = gm_tex_root(self);
    return root && (root->_disp || root->_dispImgOnly);
}
- (BOOL)rdna4DispImgOnly { return _dispImgOnly; }
- (IOSurfaceRef)rdna4UCSurface {
    RDNA4Texture *root = gm_tex_root(self);
    return root ? root->_ios : _ios;
}
- (BOOL)rdna4BufLinear {
    RDNA4Texture *root = gm_tex_root(self);
    return root ? root->_bufLinear : _bufLinear;
}
- (BOOL)rdna4LinearNeedsInit {
    RDNA4Texture *root = gm_tex_root(self);
    if (!root || root->_img == VK_NULL_HANDLE) return NO;
    if (!root->_bufLinear && !root->_iosLinear) return NO;
    if (gm_buf_tex_linear_needs_host_barrier(root->_bufLinear ? true : false,
                                             root->_hostReadOnly ? true : false,
                                             root->_linearSubmitted ? true : false,
                                             root->_layout)) {
        return YES;
    }
    if (!root->_linearSubmitted && root->_layout == VK_IMAGE_LAYOUT_PREINITIALIZED) return YES;
    if (root->_iosLinear && root->_ios &&
        (root->_iosInitialDirty || IOSurfaceGetSeed(root->_ios) != root->_iosLastSeed)) {
        return YES;
    }
    return NO;
}
- (void)rdna4LinearDidSubmit {
    RDNA4Texture *root = gm_tex_root(self);
    if (!root) return;
    root->_linearSubmitted = YES;
    if (root->_layout == VK_IMAGE_LAYOUT_PREINITIALIZED) {
        root->_layout = VK_IMAGE_LAYOUT_GENERAL;
        root->_layoutTracker.current_layout = VK_IMAGE_LAYOUT_GENERAL;
        if (root->_ioAccelVramCached && root->_mem.mem != VK_NULL_HANDLE) {
            gm_ioaccel_vram_cache_set_layout(&g_ioAccelVramCache, root->_mem.mem, VK_IMAGE_LAYOUT_GENERAL);
        }
    }
    if (root->_iosLinear) {
        if (root->_iosLinearCached && root->_iosLinearMem != VK_NULL_HANDLE) {
            rdna4_linimg_mark_inited(root->_iosLinearMem);
        }
        root->_iosInitialDirty = NO;
        if (root->_ios) root->_iosLastSeed = IOSurfaceGetSeed(root->_ios);
    }
    _layout = root->_layout;
}
- (BOOL)rdna4FXImage:(garnet_fx_image_t *)image writable:(BOOL)writable {
    if (!image) return NO;
    RDNA4Texture *root = gm_tex_root(self);
    VkImage vkImage = root ? root->_img : VK_NULL_HANDLE;
    if (!vkImage || !_view || !_fmt || _tt != MTLTextureType2D || [root rdna4Samples] != 1u ||
        [root isSparse] || [root isAliasable] || [root storageMode] == MTLStorageModeMemoryless ||
        !_w || !_h || _w > UINT32_MAX || _h > UINT32_MAX) {
        return NO;
    }
    if (writable && (!(root->_gmUsage & MTLTextureUsageShaderWrite) || _levels > 1u || _viewSwz ||
                     [self rdna4IsDS] || [self rdna4HostReadOnly] ||
                     !(rdna4_fmt_feats(_fmt) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))) {
        return NO;
    }
    if ([self rdna4IsDS]) {
        if (!(rdna4_fmt_feats(_fmt) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) return NO;
    }
    *image = (garnet_fx_image_t){
        .image = vkImage,
        .view = _view,
        .format = _fmt->vk,
        .layout = [root layout],
        .extent = { (uint32_t)_w, (uint32_t)_h },
    };
    return YES;
}
- (BOOL)rdna4IsWritableUsage { return (_gmUsage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) != 0; }
- (BOOL)rdna4IsIOAccelSharedVram {
    RDNA4Texture *root = gm_tex_root(self);
    return root ? root->_ioAccelSharedVram : _ioAccelSharedVram;
}
- (id)newSharedTextureHandle {
    RDNA4Texture *root = gm_tex_root(self);
    if (root && root->_ioAccelSharedVram) {
        if (root->_ioAccelAnchor) {
            return [(MTLIOAccelTexture *)root->_ioAccelAnchor newSharedTextureHandle];
        }
        if (root == self && [MTLIOAccelTexture instancesRespondToSelector:@selector(newSharedTextureHandle)]) {
            return [super newSharedTextureHandle];
        }
        if (root != self) {
            return [root newSharedTextureHandle];
        }
    }
    return nil;
}
- (void *)resourceRef {
    RDNA4Texture *root = gm_tex_root(self);
    if (root && root->_ioAccelSharedVram) {
        if (root->_ioAccelAnchor) {
            return [(MTLIOAccelResource *)root->_ioAccelAnchor resourceRef];
        }
        if (root == self && [MTLIOAccelResource instancesRespondToSelector:@selector(resourceRef)]) {
            return [super resourceRef];
        }
        if (root != self) {
            return [root resourceRef];
        }
    }
    return NULL;
}
- (unsigned int)resourceID {
    RDNA4Texture *root = gm_tex_root(self);
    if (root && root->_ioAccelSharedVram) {
        if (root->_ioAccelResId) return root->_ioAccelResId;
        if (root->_ioAccelAnchor) {
            return [(MTLIOAccelResource *)root->_ioAccelAnchor resourceID];
        }
        if (root == self && [MTLIOAccelResource instancesRespondToSelector:@selector(resourceID)]) {
            return [super resourceID];
        }
    }
    return 0u;
}
- (uint64_t)gpuAddress {
    RDNA4Texture *root = gm_tex_root(self);
    if (root && root->_ioAccelSharedVram) {
        if (root->_ioAccelAnchor) {
            return [(MTLIOAccelResource *)root->_ioAccelAnchor gpuAddress];
        }
        if (root == self && [MTLIOAccelResource instancesRespondToSelector:@selector(gpuAddress)]) {
            return [super gpuAddress];
        }
        if (root != self) {
            return [root gpuAddress];
        }
    }
    return 0ull;
}
- (id)remoteStorageTexture { return nil; }
- (id)newRemoteTextureViewForDevice:(id)dev { (void)dev; return nil; }
- (BOOL)isDrawable {
    RDNA4Texture *root = gm_tex_root(self);
    if (root && root->_ioAccelSharedVram) {
        if (root->_ioAccelAnchor) {
            return [(MTLIOAccelTexture *)root->_ioAccelAnchor isDrawable];
        }
        if (root == self && [MTLIOAccelTexture instancesRespondToSelector:@selector(isDrawable)]) {
            return [super isDrawable];
        }
    }
    return NO;
}
- (BOOL)isSparse { return NO; }
- (NSUInteger)firstMipmapInTail { return 0u; }
- (NSUInteger)tailSizeInBytes { return 0u; }
- (void)didModifyData {
    RDNA4Texture *root = self;
    while (root->_parentTex) root = root->_parentTex;
    if (root->_mem.devLocal || (root->_parentBuf && root->_parentBuf->_mem.devLocal)) {
        gm_wc_sfence();
    }
    atomic_store_explicit(&root->_hicHostDirty, true, memory_order_release);
    (void)gm_vk_note_hic_host_write(&RDNA4R.coreDev);
    if ([root rdna4BufLinear] && root->_parentBuf && root->_parentBuf->_len > 0u) {
        [root->_parentBuf didModifyRange:NSMakeRange(0u, root->_parentBuf->_len)];
    }
}
- (BOOL)canGenerateMipmapLevels { return NO; }
- (void)generateMipmapLevel:(NSUInteger)level slice:(NSUInteger)slice { (void)level; (void)slice; }
- (uint32_t)swizzleKey { return _swizzlePacked; }
- (NSUInteger)numFaces { return (_tt == MTLTextureTypeCube || _tt == MTLTextureTypeCubeArray) ? 6u : 1u; }
- (NSUInteger)resourceIndex { return 0u; }
- (void *)virtualAddress { return ([self rdna4IsIOS] || [self rdna4BufLinear]) ? [self rdna4IBase] : NULL; }
- (void)rdna4ResourceMakeAliasable {
    __atomic_store_n(&_hpAl, YES, __ATOMIC_RELEASE);
    if (_hpHeap && __atomic_load_n(&_hpEncodeRefs, __ATOMIC_SEQ_CST) == 0u) {
        uint64_t aid = __atomic_exchange_n(&_heapAllocId, 0ull, __ATOMIC_ACQ_REL);
        if (aid) {
            BOOL immediate = ([(RDNA4Heap *)_hpHeap type] == MTLHeapTypePlacement);
            [(RDNA4Heap *)_hpHeap rdna4ReleaseAliasSpan:aid immediateIfIdle:immediate];
        }
    }
}
- (gm_res_sync_t *)rdna4RootResSync {
    RDNA4Texture *root = self;
    while (root->_parentTex) root = root->_parentTex;
    return &root->_resSync;
}
RDNA4_RESOURCE_SPI_CUSTOM(rdna4_v4_texture_resource_id(self), [self rdna4RootResSync])
@end
